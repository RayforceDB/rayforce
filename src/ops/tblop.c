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

/*  Table builtins — extracted from eval.c  */

#include <stdatomic.h>
#include "lang/format.h"
#include "table/dict.h"
#include "lang/internal.h"
#include "lang/env.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "ops/hash.h"
#include "ops/idxop.h"
#include "ops/linkop.h"
#include "table/sym.h"
#include "table/dict.h"        /* ray_dict_upsert_sole: alter set on a sole dict */
#include "mem/heap.h"
#include "mem/cow.h"         /* ray_rc_sync: alter writes a sole target in place only single-threaded */
#include <stdio.h>
#include <inttypes.h>

/* ══════════════════════════════════════════
 * pivot_fn_to_agg_op
 * ══════════════════════════════════════════ */

/* Map a RAY_UNARY agg function pointer to a DAG opcode.
 * Returns 0 if the function is not a known aggregation builtin. */
uint16_t pivot_fn_to_agg_op(ray_t* fn) {
    if (fn->type != RAY_UNARY) return 0;
    ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
    if (f == ray_sum_fn)   return OP_SUM;
    if (f == ray_avg_fn)   return OP_AVG;
    if (f == ray_min_fn)      return OP_MIN;
    if (f == ray_max_fn)      return OP_MAX;
    if (f == ray_count_fn) return OP_COUNT;
    if (f == ray_first_fn) return OP_FIRST;
    if (f == ray_last_fn)  return OP_LAST;
    return 0;
}

/* ══════════════════════════════════════════
 * pivot
 * ══════════════════════════════════════════ */

/* Build a shallow copy of `tbl` whose F64 pivot-key column has -0.0 collapsed
 * to +0.0, so 0.0/-0.0 form one pivot group/column.  Done ONCE here (a cold
 * pivot path) over the key column, never per-row in the group-by key-build, so
 * the -fno-signed-zeros vectorization of the hot group-by path stays intact.
 * Returns NULL when the column has no -0.0 (caller uses the original table),
 * or RAY_ERR on allocation failure. */
static ray_t* pivot_normalize_f64_key(ray_t* tbl, int64_t pcol_name) {
    ray_t* pcol = ray_table_col(tbl, pcol_name);
    if (pcol && RAY_IS_ERR(pcol)) return pcol;
    if (!pcol || pcol->type != RAY_F64) return NULL;
    int64_t nr = pcol->len;
    const double* src = (const double*)ray_data(pcol);
    bool any_neg0 = false;
    for (int64_t i = 0; i < nr; i++) {
        double nz = clear_neg_zero(src[i]);
        if (memcmp(&nz, &src[i], sizeof(double)) != 0) { any_neg0 = true; break; }
    }
    if (!any_neg0) return NULL;
    ray_t* norm = ray_vec_new(RAY_F64, nr);
    if (!norm || RAY_IS_ERR(norm)) return norm ? norm : ray_error("oom", NULL);
    norm->len = nr;
    double* dst = (double*)ray_data(norm);
    for (int64_t i = 0; i < nr; i++) dst[i] = clear_neg_zero(src[i]);
    /* keep the null flag: without it the group took each NaN null for a
     * value of its own (#1397) */
    if (ray_vec_may_have_nulls(pcol)) norm->attrs |= RAY_ATTR_HAS_NULLS;
    int64_t ncols = ray_table_ncols(tbl);
    ray_t* wt = ray_table_new(ncols);
    if (!wt || RAY_IS_ERR(wt)) { ray_release(norm); return wt ? wt : ray_error("oom", NULL); }
    for (int64_t c = 0; c < ncols && !RAY_IS_ERR(wt); c++) {
        int64_t cn = ray_table_col_name(tbl, c);
        ray_t* cv = norm;
        if (cn != pcol_name) {
            cv = ray_table_slot_idx(tbl, c);
        }
        wt = ray_table_add_col(wt, cn, cv);
    }
    ray_release(norm);
    return wt;
}

/* A key column OP_PIVOT groups by its fixed-width cells: STR and LIST keys
 * take the generic route, which compares cells as atom_eq does. */
static bool pivot_dag_key_ok(int8_t t) {
    switch (t) {
        case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_F32: case RAY_F64: case RAY_DATE: case RAY_TIME:
        case RAY_TIMESTAMP: case RAY_TIMESPAN: case RAY_SYM: case RAY_GUID:
            return true;
        default: return false;
    }
}

/* OP_PIVOT gives `op` over the value column `v` exactly as the builtin gives
 * it over a plain vector.  Every other pair takes the generic route, which
 * calls the builtin per cell: its result type, or its own error (sum over
 * SYM, DATE, GUID or LIST is a `type` error).
 *
 * OP_PIVOT's first/last skip nulls; the builtin is positional for every
 * type (#1420), so a column that may hold a null takes the generic route
 * (the HAS_NULLS flag for the fixed-width types, a scan for SYM, whose null
 * is id 0 and carries no flag). */
static bool pivot_dag_agg_ok(uint16_t op, ray_t* v) {
    int8_t t = v->type;
    if ((op == OP_FIRST || op == OP_LAST) &&
        (t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64 ||
         t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_TIMESPAN || t == RAY_SYM) &&
        (t == RAY_SYM ? ray_vec_has_nulls(v) : ray_vec_may_have_nulls(v)))
        return false;
    switch (t) {
        case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_F32: case RAY_F64: case RAY_TIME:
            return true;
        case RAY_DATE: case RAY_TIMESTAMP:
            return op != OP_SUM;                    /* (sum dates) is a type error */
        case RAY_TIMESPAN:
            return op != OP_AVG;                    /* (avg spans) is a span */
        case RAY_SYM:                               /* min/max order by text */
            return op != OP_SUM && op != OP_AVG;
        case RAY_GUID: case RAY_LIST:
            return op == OP_COUNT;
        default: return false;
    }
}

/* One value column of the generic route from its per-cell aggregate
 * results (cells[r] NULL = no source row).  As select's by: does with
 * per-group results, cells that are atoms of one type make that type's
 * vector, a missing cell its typed null (BOOL and U8 vectors hold none: 0);
 * any other mix is boxed, a missing cell null. */
static ray_t* pivot_cells_col(ray_t** cells, int64_t n) {
    int8_t ct = 0;
    bool any = false, one = true;
    for (int64_t r = 0; r < n && one; r++) {
        if (!cells[r]) continue;
        if (!any) { ct = cells[r]->type; any = true; }
        else if (cells[r]->type != ct) one = false;
    }
    if (any && one && ct < 0 && ray_is_vector_type((int8_t)-ct)) {
        int8_t t = (int8_t)-ct;
        ray_t* v = ray_vec_new(t, n);
        if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
        v->len = n;
        if (t == RAY_STR) {
            memset(ray_data(v), 0, (size_t)n * sizeof(ray_str_t));
            for (int64_t r = 0; r < n; r++) {
                if (!cells[r] || RAY_ATOM_IS_NULL(cells[r])) {
                    v->attrs |= RAY_ATTR_HAS_NULLS;     /* the empty string */
                    continue;
                }
                ray_t* nv = ray_str_vec_set(v, r, ray_str_ptr(cells[r]), ray_str_len(cells[r]));
                if (!nv || RAY_IS_ERR(nv)) { ray_release(v); return nv ? nv : ray_error("oom", NULL); }
                v = nv;
            }
            return v;
        }
        memset(ray_data(v), 0, (size_t)n * ray_sym_elem_size(t, v->attrs));
        for (int64_t r = 0; r < n; r++) {
            if (cells[r]) store_typed_elem(v, r, cells[r]);
            else ray_vec_set_null(v, r, true);
        }
        return v;
    }
    ray_t* l = ray_list_new(n);
    if (!l || RAY_IS_ERR(l)) return l ? l : ray_error("oom", NULL);
    ray_t** d = (ray_t**)ray_data(l);
    for (int64_t r = 0; r < n; r++) {
        ray_t* e = cells[r] ? cells[r] : RAY_NULL_OBJ;
        ray_retain(e);
        d[r] = e;
        l->len = r + 1;
    }
    return l;
}

/* The generic route's row hash for a cell whose payload is not its value:
 * a STR cell by its text, a GUID by its 16 bytes, a LIST cell by
 * ray_key_hash, so equal cells hash alike as atom_eq compares them. */
static uint64_t fb_wide_hash(ray_t* c, int64_t r, int spans) {
    if (c->type == RAY_LIST) return ray_key_hash(((ray_t**)ray_data(c))[r], spans);
    if (c->type == RAY_GUID) return ray_hash_bytes((const char*)ray_data(c) + r * 16, 16);
    size_t n = 0;
    const char* s = ray_str_vec_get(c, r, &n);
    return n ? ray_hash_bytes(s, n) : 0;
}

/* A pivot value's first source row, for the generic route's column order. */
typedef struct { int64_t row, p; } pv_order_t;
static int pv_order_cmp(const void* a, const void* b) {
    int64_t x = ((const pv_order_t*)a)->row, y = ((const pv_order_t*)b)->row;
    return (x > y) - (x < y);
}

/* Open-addressed set of name ids for pivot_col_names (a zero flag is an
 * empty slot): PCN_BASE marks a value column's own text, PCN_TWICE one two
 * values share, PCN_TAKEN a name some column already holds. */
#define PCN_BASE  1
#define PCN_TAKEN 2
#define PCN_TWICE 4
static uint8_t* pcn_slot(int64_t* keys, uint8_t* fl, uint64_t mask, int64_t id) {
    uint64_t h = ray_hash_i64(id) & mask;
    while (fl[h] && keys[h] != id) h = (h + 1) & mask;
    keys[h] = id;
    return &fl[h];
}

/* The names of pivot's value columns, the same code on both routes.
 * Column j holds the pivot value at source row rows[j] of `pcol`; `tbl` is
 * the result so far (its index columns).  An I64 vector of name ids, or an
 * error.
 *  - A value is named what (format "%" v) gives (ray_fmt_pct): dates and
 *    times as such, every integer width in decimal, U8 as 0x.., BOOL as
 *    true/false, F64 as %g, F32 with its e, a null as its literal (0Nl,
 *    0Nd, ...), the null symbol as '.
 *  - F64/F32 values whose texts coincide (%g keeps 6 digits) take their
 *    shortest round-trip text, as repr writes it.
 *  - A name an index column or an earlier value column already holds takes
 *    the smallest suffix _1, _2, ... that no column's name has. */
ray_t* pivot_col_names(ray_t* pcol, int64_t* rows, int64_t n, ray_t* tbl) {
    ray_t* vals = gather_by_idx(pcol, rows, n);
    if (!vals || RAY_IS_ERR(vals)) return vals ? vals : ray_error("oom", NULL);
    int64_t ni = ray_table_ncols(tbl);
    ray_t* out = ray_vec_new(RAY_I64, n);
    if (!out || RAY_IS_ERR(out)) { ray_release(vals); return out ? out : ray_error("oom", NULL); }
    out->len = n;
    int64_t* ids = (int64_t*)ray_data(out);
    uint64_t cap = 16;
    while (cap < 4 * (uint64_t)(n + ni)) cap <<= 1;
    ray_t* set_hdr = NULL;
    int64_t* keys = (int64_t*)scratch_alloc(&set_hdr, (size_t)cap * (sizeof(int64_t) + 1));
    if (!keys) { ray_release(vals); ray_release(out); return ray_error("oom", NULL); }
    uint8_t* fl = (uint8_t*)(keys + cap);
    uint64_t mask = cap - 1;
    ray_t* err = NULL;
    bool fp = vals->type == RAY_F64 || vals->type == RAY_F32;

    for (int64_t j = 0; j < n && !err; j++) {
        int al = 0;
        ray_t* a = collection_elem(vals, j, &al);
        if (al && (!a || RAY_IS_ERR(a))) { err = a ? a : ray_error("oom", NULL); break; }   /* boxed here: owned, the answer (#1854) */
        char buf[64];
        const char* t; size_t tl = 0;
        ray_t* own = ray_fmt_pct(a, buf, sizeof buf, &t, &tl);
        if (own && RAY_IS_ERR(own)) err = own;
        else {
            ids[j] = ray_sym_intern(t, tl);
            if (ids[j] < 0) err = ray_sym_intern_error(t, tl);
            if (own) ray_release(own);
        }
        if (al) ray_release(a);
    }

    /* floats that read alike: their round-trip digits tell them apart */
    if (fp && !err) {
        memset(fl, 0, (size_t)cap);
        for (int64_t j = 0; j < n; j++) {
            uint8_t* f = pcn_slot(keys, fl, mask, ids[j]);
            *f |= (*f & PCN_BASE) ? PCN_TWICE : PCN_BASE;
        }
        for (int64_t j = 0; j < n && !err; j++) {
            if (!(*pcn_slot(keys, fl, mask, ids[j]) & PCN_TWICE) || ray_vec_is_null(vals, j)) continue;
            int al = 0;
            ray_t* a = collection_elem(vals, j, &al);
            if (al && (!a || RAY_IS_ERR(a))) { err = a ? a : ray_error("oom", NULL); break; }   /* boxed here: owned, the answer (#1854) */
            ray_t* s = ray_fmt(a, RAY_FMT_ROUNDTRIP);
            if (al) ray_release(a);
            if (s && !RAY_IS_ERR(s)) {
                int64_t id = ray_sym_intern(ray_str_ptr(s), ray_str_len(s));
                if (id >= 0) ids[j] = id; else err = ray_error("oom", NULL);
            }
            /* non-finite: keep its text.  s is owned here; an error is freed
             * (ray_release leaves it) */
            if (s && RAY_IS_ERR(s)) ray_error_free(s); else if (s) ray_release(s);
        }
    }

    /* unique: index names and earlier columns keep theirs */
    if (!err) {
        memset(fl, 0, (size_t)cap);
        for (int64_t j = 0; j < n; j++) *pcn_slot(keys, fl, mask, ids[j]) |= PCN_BASE;
        for (int64_t c = 0; c < ni; c++) *pcn_slot(keys, fl, mask, ray_table_col_name(tbl, c)) |= PCN_TAKEN;
        for (int64_t j = 0; j < n && !err; j++) {
            uint8_t* f = pcn_slot(keys, fl, mask, ids[j]);
            if (!(*f & PCN_TAKEN)) { *f |= PCN_TAKEN; continue; }
            ray_t* bs = ray_sym_str(ids[j]);
            if (!bs) { err = ray_error("oom", NULL); break; }
            size_t bl = ray_str_len(bs);
            ray_t* nb_hdr = NULL;
            char* nb = (char*)scratch_alloc(&nb_hdr, bl + 24);
            if (!nb) { ray_release(bs); err = ray_error("oom", NULL); break; }
            memcpy(nb, ray_str_ptr(bs), bl);
            ray_release(bs);
            for (int64_t k = 1;; k++) {
                int sl = snprintf(nb + bl, 24, "_%" PRId64, k);
                int64_t id = ray_sym_intern(nb, bl + (size_t)sl);
                if (id < 0) { err = ray_error("oom", NULL); break; }
                uint8_t* g = pcn_slot(keys, fl, mask, id);
                if (*g) continue;
                *g = PCN_TAKEN;
                ids[j] = id;
                break;
            }
            scratch_free(nb_hdr);
        }
    }
    scratch_free(set_hdr);
    ray_release(vals);
    if (err) { ray_release(out); return err; }
    return out;
}

/* atom_eq of cell ia of a and cell ib of b, boxing each as collection_elem
 * does.  A cell that fails to box sets *fail and compares unequal; its
 * error, and each box, is owned and freed here (#1854). */
static bool pivot_cells_eq(ray_t* a, int64_t ia, ray_t* b, int64_t ib, bool* fail) {
    int a1 = 0, a2 = 0;
    ray_t* v1 = a ? collection_elem(a, ia, &a1) : NULL;
    ray_t* v2 = collection_elem(b, ib, &a2);
    bool bad = (a1 && (!v1 || RAY_IS_ERR(v1))) || (a2 && (!v2 || RAY_IS_ERR(v2)));
    bool eq = !bad && atom_eq(v1, v2);
    if (a1) { if (!v1 || RAY_IS_ERR(v1)) ray_error_free(v1); else ray_release(v1); }
    if (a2) { if (!v2 || RAY_IS_ERR(v2)) ray_error_free(v2); else ray_release(v2); }
    if (bad) *fail = true;
    return eq;
}

/* The generic route's pivot value number per group of `g_pcol` (the
 * grouped table's pivot column), in group order: an I64 vector of n_grps,
 * *n_pv the count.  Equal cells share a number as atom_eq compares them,
 * hashed as FB_CELL_HASH does (every null alike).  NULL on oom. */
static __attribute__((noinline)) ray_t* pivot_fb_number_values(ray_t* g_pcol, int64_t n_grps, int64_t* n_pv) {
    ray_t* out = ray_vec_new(RAY_I64, n_grps);
    if (!out || RAY_IS_ERR(out)) return out;
    out->len = n_grps;
    int64_t* num = (int64_t*)ray_data(out);
    uint64_t cap = 16;
    while (cap < 2 * (uint64_t)n_grps) cap <<= 1;
    ray_t* ht_hdr = NULL;
    int64_t* ht = (int64_t*)scratch_alloc(&ht_hdr, (size_t)cap * sizeof(int64_t));
    if (!ht) { ray_release(out); return NULL; }
    memset(ht, 0xFF, (size_t)cap * sizeof(int64_t));
    uint64_t mask = cap - 1;
    bool nullable = (g_pcol->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SLICE)) != 0;
    int64_t n = 0;
    for (int64_t gi = 0; gi < n_grps; gi++) {
        uint64_t h;
        if (g_pcol->type == RAY_STR || g_pcol->type == RAY_GUID)
            h = fb_wide_hash(g_pcol, gi, 0);
        else if (nullable && ray_vec_is_null(g_pcol, gi))
            h = 0x9E3779B97F4A7C15ULL;
        else if (g_pcol->type == RAY_F64) {
            double d = ((const double*)ray_data(g_pcol))[gi];
            h = d != d ? 0x9E3779B97F4A7C15ULL : ray_hash_f64(d);   /* NaN is the F64 null */
        } else
            h = ray_hash_i64(read_col_i64(ray_data(g_pcol), gi, g_pcol->type, g_pcol->attrs));
        uint64_t slot = h & mask;
        int a1 = 0;
        ray_t* v = collection_elem(g_pcol, gi, &a1);
        if (a1 && (!v || RAY_IS_ERR(v))) {   /* never compared (#1854): NULL is this function's oom */
            ray_error_free(v);               /* boxed here, owned here */
            scratch_free(ht_hdr); ray_release(out);
            return NULL;
        }
        num[gi] = -1;
        while (ht[slot] >= 0) {
            int a2 = 0;
            ray_t* w = collection_elem(g_pcol, ht[slot], &a2);
            if (a2 && (!w || RAY_IS_ERR(w))) {   /* never compared (#1854) */
                ray_error_free(w);
                if (a1) ray_release(v);          /* both boxed here, owned here */
                scratch_free(ht_hdr); ray_release(out);
                return NULL;
            }
            bool eq = atom_eq(v, w);
            if (a2) ray_release(w);
            if (eq) { num[gi] = num[ht[slot]]; break; }
            slot = (slot + 1) & mask;
        }
        if (a1) ray_release(v);
        if (num[gi] < 0) { ht[slot] = gi; num[gi] = n++; }
    }
    scratch_free(ht_hdr);
    *n_pv = n;
    return out;
}

/* The generic route's index rows in the order of their first source row:
 * ix_row[r] (a source row of index row r) becomes its first one, the
 * least gm_row (each group's first source row) of its groups, and the
 * rows and gm_ix (group -> index row) are renumbered in that order.
 * Out of line, so the per-row loops of pivot_fn_impl keep their code.
 * false: out of memory. */
static __attribute__((noinline)) bool pivot_fb_order_rows(int64_t* ix_row, int64_t n_ix, int64_t* gm_ix,
                                                          const int64_t* gm_row, int64_t n_grps) {
    for (int64_t gi = 0; gi < n_grps; gi++)
        if (gm_row[gi] >= 0 && gm_row[gi] < ix_row[gm_ix[gi]]) ix_row[gm_ix[gi]] = gm_row[gi];
    ray_t* ord_hdr = NULL;
    pv_order_t* ord = (pv_order_t*)scratch_alloc(&ord_hdr,
        (size_t)n_ix * (sizeof(pv_order_t) + sizeof(int64_t)) + 1);
    if (!ord) return false;
    int64_t* rank = (int64_t*)(ord + n_ix);
    for (int64_t r = 0; r < n_ix; r++) { ord[r].row = ix_row[r]; ord[r].p = r; }
    qsort(ord, (size_t)n_ix, sizeof(pv_order_t), pv_order_cmp);
    for (int64_t r = 0; r < n_ix; r++) { ix_row[r] = ord[r].row; rank[ord[r].p] = r; }
    for (int64_t gi = 0; gi < n_grps; gi++) gm_ix[gi] = rank[gm_ix[gi]];
    scratch_free(ord_hdr);
    return true;
}

/* The generic route's value columns, added to `result` (consumed; the
 * result or an error comes back): one per pivot value p (gm_pv), in the
 * order of its first source row (gm_row per group), as OP_PIVOT orders
 * them (distinct would sort numbers), named by pivot_col_names from
 * that row; cell (r, p) is the result ar[gi] of the group gi at index row
 * gm_ix[gi].  Out of line, as pivot_fb_order_rows. */
static __attribute__((noinline)) ray_t* pivot_fb_value_cols(ray_t* result, ray_t* pcol, int64_t n_ix, int64_t n_pv,
                                  int64_t n_grps, const int64_t* gm_ix, const int64_t* gm_pv,
                                  const int64_t* gm_row, ray_t** ar) {
    ray_t* cells_hdr = NULL;
    ray_t** cells = (ray_t**)scratch_alloc(&cells_hdr,
        (size_t)n_ix * sizeof(ray_t*) + (size_t)n_pv * 3 * sizeof(int64_t) + 1);
    if (!cells) { ray_release(result); return ray_error("oom", NULL); }
    pv_order_t* pord = (pv_order_t*)(cells + n_ix);
    for (int64_t p = 0; p < n_pv; p++) { pord[p].row = INT64_MAX; pord[p].p = p; }
    for (int64_t gi = 0; gi < n_grps; gi++) {
        int64_t p = gm_pv[gi];
        if (p >= 0 && gm_row[gi] >= 0 && gm_row[gi] < pord[p].row) pord[p].row = gm_row[gi];
    }
    qsort(pord, (size_t)n_pv, sizeof(pv_order_t), pv_order_cmp);
    int64_t* prow = (int64_t*)(pord + n_pv);
    for (int64_t q = 0; q < n_pv; q++) {
        if (pord[q].row == INT64_MAX) {
            scratch_free(cells_hdr); ray_release(result);
            return ray_error("domain", "pivot: pivot value without a source row");
        }
        prow[q] = pord[q].row;
    }
    ray_t* names = pivot_col_names(pcol, prow, n_pv, result);
    if (!names || RAY_IS_ERR(names)) {
        scratch_free(cells_hdr); ray_release(result);
        return names ? names : ray_error("oom", NULL);
    }
    for (int64_t q = 0; q < n_pv; q++) {
        int64_t p = pord[q].p;
        memset(cells, 0, (size_t)n_ix * sizeof(ray_t*));
        for (int64_t gi = 0; gi < n_grps; gi++)
            if (gm_pv[gi] == p) cells[gm_ix[gi]] = ar[gi];
        ray_t* agg_vec = pivot_cells_col(cells, n_ix);
        if (!agg_vec || RAY_IS_ERR(agg_vec)) {
            ray_release(result); result = agg_vec ? agg_vec : ray_error("oom", NULL);
            break;
        }
        result = ray_table_add_col(result, ((const int64_t*)ray_data(names))[q], agg_vec);
        ray_release(agg_vec);
        if (RAY_IS_ERR(result)) break;
    }
    ray_release(names);
    scratch_free(cells_hdr);
    return result;
}

/* (pivot table index_col pivot_col value_col agg_fn) — pivot table */
static ray_t* pivot_fn_impl(ray_t* tbl, ray_t* index_arg, ray_t* pivot_col_name,
                            ray_t* value_col_name, ray_t* agg_fn);

/* pivot's first / last of a value column that may hold a null are positional
 * (#1420): each cell's first (last) row, a null included.  OP_PIVOT's own
 * first / last skip nulls, so it is run over a hidden row-number column,
 * which holds none, and each cell then reads the value column at its row.
 * Flat tables only; NULL leaves the pivot to the generic route. */
static _Atomic(int64_t) g_pivot_by_row;   /* test hook: pivots answered by pivot_edge_by_row */
int64_t ray_pivot_test_by_row(void) { return atomic_load_explicit(&g_pivot_by_row, memory_order_relaxed); }

static ray_t* pivot_edge_by_row(ray_t* tbl, ray_t* index_arg, int64_t n_idx, ray_t* pivot_col_name,
                                ray_t* vcol, ray_t* agg_fn) {
    if (!ray_is_vec(vcol) || vcol->type == RAY_LIST || RAY_IS_PARTED(vcol->type)) return NULL;
    int64_t nc = ray_table_ncols(tbl), nrows = ray_table_nrows(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_col_idx(tbl, c);
        if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || RAY_IS_PARTED(col->type)) return NULL;
    }
    int64_t row_sym = ray_sym_intern(" pivot row", 10);         /* no column name a user writes */
    ray_t* rows = ray_vec_new(RAY_I64, nrows);
    if (!rows || RAY_IS_ERR(rows)) return rows ? rows : ray_error("oom", NULL);
    rows->len = nrows;
    for (int64_t r = 0; r < nrows; r++) ((int64_t*)ray_data(rows))[r] = r;
    ray_t* t2 = ray_table_new(nc + 1);
    for (int64_t c = 0; c < nc && t2 && !RAY_IS_ERR(t2); c++)
        t2 = ray_table_add_col(t2, ray_table_col_name(tbl, c), ray_table_col_idx(tbl, c));
    if (t2 && !RAY_IS_ERR(t2)) t2 = ray_table_add_col(t2, row_sym, rows);
    ray_release(rows);
    if (!t2 || RAY_IS_ERR(t2)) return t2 ? t2 : ray_error("oom", NULL);
    ray_t* rs = ray_sym(row_sym);
    ray_t* piv = rs && !RAY_IS_ERR(rs) ? pivot_fn_impl(t2, index_arg, pivot_col_name, rs, agg_fn) : rs;
    if (rs && !RAY_IS_ERR(rs)) ray_release(rs);
    ray_release(t2);
    if (!piv || RAY_IS_ERR(piv)) return piv ? piv : ray_error("oom", NULL);
    int64_t pn = ray_table_ncols(piv), np = ray_table_nrows(piv);
    ray_t* out = ray_table_new(pn);
    ray_t** cells = np > 0 ? (ray_t**)calloc((size_t)np, sizeof(ray_t*)) : NULL;
    if (np > 0 && !cells) { ray_release(piv); ray_release(out); return ray_error("oom", NULL); }
    for (int64_t c = 0; c < pn && out && !RAY_IS_ERR(out); c++) {
        ray_t* col = ray_table_col_idx(piv, c);
        if (c < n_idx) { out = ray_table_add_col(out, ray_table_col_name(piv, c), col); continue; }
        const int64_t* ix = (const int64_t*)ray_data(col);
        bool cell_fail = false;
        for (int64_t r = 0; r < np; r++) {
            int alloc = 0;
            cells[r] = ray_vec_is_null(col, r) ? NULL : collection_elem(vcol, ix[r], &alloc);
            if (alloc && (!cells[r] || RAY_IS_ERR(cells[r]))) {   /* never a null cell (#1854) */
                ray_error_free(cells[r]);                         /* boxed here, owned here */
                cells[r] = NULL; cell_fail = true; break;
            }
            if (cells[r] && !alloc) ray_retain(cells[r]);
        }
        if (cell_fail) {
            for (int64_t r = 0; r < np; r++) if (cells[r]) { ray_release(cells[r]); cells[r] = NULL; }   /* the cells made */
            ray_release(out); out = ray_error("oom", NULL); break;
        }
        ray_t* vc = pivot_cells_col(cells, np);
        for (int64_t r = 0; r < np; r++) if (cells[r]) { ray_release(cells[r]); cells[r] = NULL; }
        if (!vc || RAY_IS_ERR(vc)) { ray_release(out); out = vc ? vc : ray_error("oom", NULL); break; }
        out = ray_table_add_col(out, ray_table_col_name(piv, c), vc);
        ray_release(vc);
    }
    free(cells);
    ray_release(piv);
    if (out && !RAY_IS_ERR(out)) atomic_fetch_add_explicit(&g_pivot_by_row, 1, memory_order_relaxed);
    return out ? out : ray_error("oom", NULL);
}

static ray_t* pivot_fn_impl(ray_t* tbl, ray_t* index_arg, ray_t* pivot_col_name,
                            ray_t* value_col_name, ray_t* agg_fn) {

    if (tbl->type != RAY_TABLE)
        return ray_error("type", "pivot: first argument must be a table, got %s", ray_type_name(tbl->type));
    if (pivot_col_name->type != -RAY_SYM)
        return ray_error("type", "pivot: pivot-col must be a symbol, got %s", ray_type_name(pivot_col_name->type));
    if (value_col_name->type != -RAY_SYM)
        return ray_error("type", "pivot: value-col must be a symbol, got %s", ray_type_name(value_col_name->type));
    if (agg_fn->type != RAY_UNARY && agg_fn->type != RAY_LAMBDA &&
        agg_fn->type != RAY_VARY)
        return ray_error("type", "pivot: agg-fn must be a function, got %s", ray_type_name(agg_fn->type));

    /* Determine index columns.  idx_syms are column NAME ids: atoms are
     * runtime-domain by design and collection_elem re-expresses SYM vec
     * cells into runtime atoms (the Task-3 chokepoint), so the
     * ray_sym_str / ray_table_col calls below stay global.
     *
     * No count cap: pivot's index-column bound used to mirror exec_pivot's
     * ght layout's fixed [8]-slot key array (pivot.c: n_keys = n_idx + 1 >
     * 8 -> error), a documented spec deviation from cut 3's otherwise-
     * unbounded join/group/distinct key caps.  The cut-4 ght rework widens
     * that layout to spill past 8 keys (same mechanism group.c's
     * exec_group_run relies on), so both this caller-side check and
     * exec_pivot's own gate are gone — n_idx is sized from the real column
     * count below, not compared against a cap. */
    int64_t n_idx;
    if (index_arg->type == -RAY_SYM) {
        n_idx = 1;
    } else if (index_arg->type == RAY_LIST || ray_is_vec(index_arg)) {
        n_idx = ray_len(index_arg);
    } else {
        return ray_error("type", "pivot: index must be a symbol or list of symbols, got %s", ray_type_name(index_arg->type));
    }

    /* n_idx is a USER-SUPPLIED RUNTIME value — the index-arg's length, not
     * an AST-bounded count (unlike group.c's exec_group_run driver arrays,
     * whose element count is capped by query text) — so a caller can pass
     * a multi-million-element index vector.  A stack VLA at that size is a
     * stack-clash SIGSEGV where the old code returned a clean limit error;
     * heap-carve instead.  One consolidated block holds idx_syms (column
     * NAME ids) and icols (the resolved column pointers) — both survive to
     * the very end of this function (the fb_cleanup result-building code
     * below reads both) — so every one of this function's many return
     * points must scratch_free(ic_hdr) exactly once.  Floored at 1 to
     * sidestep zero-size alloc UB (an empty index list is legal: pivot
     * grouped by the pivot column alone). */
    int64_t vla_idx = n_idx > 0 ? n_idx : 1;
    ray_t* ic_hdr = NULL;
    int64_t* idx_syms = (int64_t*)scratch_alloc(&ic_hdr,
            (size_t)vla_idx * (sizeof(int64_t) + sizeof(ray_t*)));
    if (!idx_syms) return ray_error("oom", NULL);
    ray_t** icols = (ray_t**)(idx_syms + vla_idx);
    if (index_arg->type == -RAY_SYM) {
        idx_syms[0] = index_arg->i64;
    } else {
        for (int64_t i = 0; i < n_idx; i++) {
            int alloc = 0;
            ray_t* elem = collection_elem(index_arg, i, &alloc);
            if (RAY_IS_ERR(elem)) { scratch_free(ic_hdr); return elem; }
            if (elem->type != -RAY_SYM) {
                int8_t et = elem->type;
                if (alloc) ray_release(elem);
                scratch_free(ic_hdr);
                return ray_error("type", "pivot: index columns must be symbols, got %s", ray_type_name(et));
            }
            idx_syms[i] = elem->i64;
            if (alloc) ray_release(elem);
        }
    }

    /* Get pivot column, value column */
    ray_t* pcol = ray_table_col(tbl, pivot_col_name->i64);
    if (pcol && RAY_IS_ERR(pcol)) { scratch_free(ic_hdr); return pcol; }
    if (!pcol) { scratch_free(ic_hdr); return ray_error("domain", "pivot: pivot column not found"); }
    ray_t* vcol = ray_table_col(tbl, value_col_name->i64);
    if (vcol && RAY_IS_ERR(vcol)) { scratch_free(ic_hdr); return vcol; }
    if (!vcol) { scratch_free(ic_hdr); return ray_error("domain", "pivot: value column not found"); }

    /* The pivot column's distinct values become output column NAMES (syms);
     * a STR pivot column cannot supply names.  (STR *index* columns ARE now
     * supported — they group via the wide-key path; this restriction is
     * specific to the pivot column, whose values name the unstacked columns.) */
    /* A LIST pivot column's cells are not scalars either: naming columns from
     * them read pointers as numbers (#1375). */
    /* A parted column carries its base type offset (RAY_PARTED_BASE + t). */
    int8_t pct = RAY_IS_PARTED(pcol->type) ? (int8_t)RAY_PARTED_BASETYPE(pcol->type) : pcol->type;
    if (pct == RAY_STR || pct == RAY_LIST) {
        scratch_free(ic_hdr);
        return ray_error("nyi", "pivot: %s pivot column not supported as column names",
                         pct == RAY_STR ? "STR" : "LIST");
    }

    /* Get index columns (icols carved together with idx_syms above) */
    for (int64_t i = 0; i < n_idx; i++) {
        icols[i] = ray_table_col(tbl, idx_syms[i]);
        if (icols[i] && RAY_IS_ERR(icols[i])) { ray_t* e = icols[i]; scratch_free(ic_hdr); return e; }
        if (!icols[i]) { scratch_free(ic_hdr); return ray_error("domain", "pivot: index column not found"); }
    }

    int64_t nrows = ray_table_nrows(tbl);
    if (nrows == 0) { scratch_free(ic_hdr); return ray_table_new(0); }

    /* DAG fast path: known agg builtins on hashable columns → OP_PIVOT */
    uint16_t agg_op = pivot_fn_to_agg_op(agg_fn);
    bool dag_ok = agg_op != 0 && pivot_dag_key_ok(pcol->type) &&
                  pivot_dag_agg_ok(agg_op, vcol);
    for (int64_t i = 0; i < n_idx && dag_ok; i++)
        if (!pivot_dag_key_ok(icols[i]->type)) dag_ok = false;
    if (!dag_ok && (agg_op == OP_FIRST || agg_op == OP_LAST) && pivot_dag_key_ok(pcol->type)) {
        bool keys_ok = true;
        for (int64_t i = 0; i < n_idx && keys_ok; i++)
            if (!pivot_dag_key_ok(icols[i]->type)) keys_ok = false;
        ray_t* by_row = keys_ok ? pivot_edge_by_row(tbl, index_arg, n_idx, pivot_col_name, vcol, agg_fn) : NULL;
        if (by_row) { scratch_free(ic_hdr); return by_row; }
    }

    if (dag_ok) {
        ray_graph_t* g = ray_graph_new(tbl);
        if (!g) { scratch_free(ic_hdr); return ray_error("oom", NULL); }
        /* Same user-length hazard as idx_syms/icols above: heap-carve. */
        ray_t* iids_hdr = NULL;
        ray_op_t** idx_ops = (ray_op_t**)scratch_alloc(&iids_hdr,
                (size_t)vla_idx * (sizeof(ray_op_t*) + sizeof(uint32_t)));
        if (!idx_ops) { ray_graph_free(g); scratch_free(ic_hdr); return ray_error("oom", NULL); }
        uint32_t* idx_ids = (uint32_t*)(idx_ops + vla_idx);
        bool ok = true;
        for (int64_t i = 0; i < n_idx && ok; i++) {
            ray_t* s = ray_sym_str(idx_syms[i]);
            ray_op_t* op = s ? ray_scan(g, ray_str_ptr(s)) : NULL;
            if (!op) { ok = false; break; }
            idx_ids[i] = op->id;
        }
        ray_t* ps = ray_sym_str(pivot_col_name->i64);
        ray_op_t* p_scan = (ps && ok) ? ray_scan(g, ray_str_ptr(ps)) : NULL;
        uint32_t p_id = p_scan ? p_scan->id : RAY_OP_NONE;
        ray_t* vs = ray_sym_str(value_col_name->i64);
        ray_op_t* v_op = (vs && p_scan) ? ray_scan(g, ray_str_ptr(vs)) : NULL;
        if (v_op) {
            for (int64_t i = 0; i < n_idx; i++) idx_ops[i] = op_node(g, idx_ids[i]);
            ray_op_t* p_op = op_node(g, p_id);
            ray_op_t* root = ray_pivot_op(g, idx_ops, (uint32_t)n_idx, p_op, v_op, agg_op);
            scratch_free(iids_hdr);
            if (root) {
                ray_t* result = ray_execute(g, root);
                ray_graph_free(g);
                scratch_free(ic_hdr);
                return result;
            }
        } else {
            scratch_free(iids_hdr);
        }
        ray_graph_free(g);
    }

    /* Generic fallback: use OP_GROUP DAG to group by (index_cols, pivot_col),
     * then apply agg_fn per group and unstack.  Single O(n) hash pass. */

    /* Build GROUP BY (idx0, ..., idxN-1, pivot_col) with COUNT agg via DAG */
    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) { scratch_free(ic_hdr); return ray_error("oom", NULL); }

    uint32_t n_keys = (uint32_t)n_idx + 1;
    /* user-length, as idx_syms above: heap-carve */
    ray_t* kids_hdr = NULL;
    ray_op_t** key_ops = (ray_op_t**)scratch_alloc(&kids_hdr,
            (size_t)n_keys * (sizeof(ray_op_t*) + sizeof(uint32_t)));
    if (!key_ops) { ray_graph_free(g); scratch_free(ic_hdr); return ray_error("oom", NULL); }
    uint32_t* key_ids = (uint32_t*)(key_ops + n_keys);
    bool ok = true;
    for (int64_t i = 0; i < n_idx && ok; i++) {
        ray_t* s = ray_sym_str(idx_syms[i]);
        ray_op_t* op = s ? ray_scan(g, ray_str_ptr(s)) : NULL;
        if (!op) { ok = false; break; }
        key_ids[i] = op->id;
    }
    {
        ray_t* ps = ray_sym_str(pivot_col_name->i64);
        ray_op_t* op = (ps && ok) ? ray_scan(g, ray_str_ptr(ps)) : NULL;
        if (op) key_ids[n_idx] = op->id; else ok = false;
    }
    /* Value column scan for COUNT (just need a column ref for group) */
    ray_t* vs = ray_sym_str(value_col_name->i64);
    ray_op_t* val_scan = (vs && ok) ? ray_scan(g, ray_str_ptr(vs)) : NULL;
    if (!val_scan) { scratch_free(kids_hdr); scratch_free(ic_hdr); return ray_graph_free_err(g, "domain", "pivot: failed to build DAG"); }
    for (uint32_t i = 0; i < n_keys; i++) key_ops[i] = op_node(g, key_ids[i]);

    uint16_t grp_agg_ops[1] = { OP_COUNT };
    ray_op_t* grp_agg_ins[1] = { val_scan };
    ray_op_t* grp_root = ray_group(g, key_ops, n_keys, grp_agg_ops, grp_agg_ins, 1);
    scratch_free(kids_hdr);
    if (!grp_root) { scratch_free(ic_hdr); return ray_graph_free_err(g, "oom", NULL); }

    ray_t* grouped = ray_execute(g, grp_root);
    ray_graph_free(g);
    if (!grouped || RAY_IS_ERR(grouped)) { scratch_free(ic_hdr); return grouped; }

    /* `grouped` is a table: (idx0, ..., idxN-1, pivot_col, _count).
     * Each row is one (index, pivot) combination.
     * Now for each group, gather the value column subset and apply agg_fn. */
    int64_t n_grps = ray_table_nrows(grouped);

    /* Same user-length hazard as idx_syms/icols: heap-carve.  Lives until
     * the unstack loop below finishes using it (last read is inside the
     * "Find or insert index key" loop over ix_list), then freed there —
     * every return between here and that point must also free it. */
    ray_t* g_icols_hdr = NULL;
    ray_t** g_icols = (ray_t**)scratch_alloc(&g_icols_hdr, (size_t)vla_idx * sizeof(ray_t*));
    if (!g_icols) { ray_release(grouped); scratch_free(ic_hdr); return ray_error("oom", NULL); }
    for (int64_t i = 0; i < n_idx; i++) {
        g_icols[i] = ray_table_col(grouped, idx_syms[i]);
        if (g_icols[i] && RAY_IS_ERR(g_icols[i])) {
            ray_t* e = g_icols[i];
            scratch_free(g_icols_hdr); ray_release(grouped); scratch_free(ic_hdr);
            return e;
        }
    }
    ray_t* g_pcol = ray_table_col(grouped, pivot_col_name->i64);
    if (g_pcol && RAY_IS_ERR(g_pcol)) {
        scratch_free(g_icols_hdr); ray_release(grouped); scratch_free(ic_hdr);
        return g_pcol;
    }

    /* Number the pivot values from the groups themselves: dvals[gi] is
     * group gi's pivot value number (distinct over g_pcol could disagree
     * with the groups, as when it counted two NaN nulls apart). */
    int64_t n_pv = 0;
    ray_t* dvals = pivot_fb_number_values(g_pcol, n_grps, &n_pv);
    if (!dvals || RAY_IS_ERR(dvals)) {
        scratch_free(g_icols_hdr); ray_release(grouped); scratch_free(ic_hdr);
        return dvals ? dvals : ray_error("oom", NULL);
    }

    /* Re-scan original table to assign a grouped-row index to each
     * input row.  Previously this was an O(nrows * n_grps) nested loop
     * that hung on any large pivot that took the generic fallback.
     * Replaced with an open-addressed hash table keyed by a cheap row
     * hash of (idx_cols..., pivot_col), giving O(nrows + n_grps) in the
     * common case.  Hash collisions re-verify via atom_eq.
     *
     * Hash helper: equal cells hash alike, as atom_eq compares them.  STR,
     * GUID and LIST cells go through fb_wide_hash (the empty string and the
     * zero GUID are their nulls); every other null is one hash, asked of
     * ray_vec_is_null only for a column that can hold one (HAS_NULLS, or a
     * slice); a SYM null is id 0, hashed as such.  fb_spans covers every
     * LIST index column (the pivot column is never a LIST). */
    int fb_spans = 0;
    for (int64_t i = 0; i < n_idx; i++)
        if (icols[i]->type == RAY_LIST) fb_spans |= ray_key_spans(icols[i]);
    #define FB_CELL_HASH(c, rid)                                              \
        ({                                                                    \
            ray_t* _cc = (c);                                                 \
            int64_t _r = (rid);                                               \
            uint64_t _ch;                                                     \
            if (RAY_UNLIKELY(_cc->type == RAY_STR || _cc->type == RAY_GUID || \
                             _cc->type == RAY_LIST))                          \
                _ch = fb_wide_hash(_cc, _r, fb_spans);                        \
            else if (RAY_UNLIKELY(_cc->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SLICE)) && \
                     ray_vec_is_null(_cc, _r))                                \
                _ch = 0x9E3779B97F4A7C15ULL;                                  \
            else if (_cc->type == RAY_F64)                                    \
                _ch = ray_hash_f64(((double*)ray_data(_cc))[_r]);             \
            else                                                              \
                _ch = ray_hash_i64(read_col_i64(ray_data(_cc), _r,            \
                                                _cc->type, _cc->attrs));      \
            _ch;                                                              \
        })
    #define FB_ROW_HASH(cols, ncols, pv, rid)                                \
        ({                                                                    \
            uint64_t _h = 0;                                                  \
            for (int64_t _k = 0; _k < (ncols); _k++) {                        \
                uint64_t _kh = FB_CELL_HASH((cols)[_k], (rid));               \
                _h = (_k == 0) ? _kh : ray_hash_combine(_h, _kh);             \
            }                                                                  \
            ray_hash_combine(_h, FB_CELL_HASH((pv), (rid)));                   \
        })

    uint32_t gid_cap = 256;
    while (gid_cap < (uint32_t)n_grps * 2 && gid_cap < (1u << 30)) gid_cap <<= 1;
    ray_t* gid_ht_hdr = ray_alloc((size_t)gid_cap * sizeof(uint32_t));
    if (!gid_ht_hdr) {
        scratch_free(g_icols_hdr); ray_release(dvals); ray_release(grouped); scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    uint32_t* gid_ht = (uint32_t*)ray_data(gid_ht_hdr);
    memset(gid_ht, 0xFF, gid_cap * sizeof(uint32_t));
    uint32_t gid_mask = gid_cap - 1;

    /* Insert each grouped row into the HT (grouped rows are already
     * distinct by construction — no equality check needed on insert). */
    for (int64_t gi = 0; gi < n_grps; gi++) {
        uint64_t h = FB_ROW_HASH(g_icols, n_idx, g_pcol, gi);
        uint32_t slot = (uint32_t)(h & gid_mask);
        while (gid_ht[slot] != UINT32_MAX) slot = (slot + 1) & gid_mask;
        gid_ht[slot] = (uint32_t)gi;
    }

    ray_t* gid_vec = ray_vec_new(RAY_I64, nrows);
    if (!gid_vec || RAY_IS_ERR(gid_vec)) {
        ray_free(gid_ht_hdr); scratch_free(g_icols_hdr); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    gid_vec->len = nrows;
    int64_t* gids = (int64_t*)ray_data(gid_vec);

    /* Probe HT for each input row; on collision fall through to atom_eq. */
    bool box_fail = false;
    for (int64_t r = 0; r < nrows && !box_fail; r++) {
        uint64_t h = FB_ROW_HASH(icols, n_idx, pcol, r);
        uint32_t slot = (uint32_t)(h & gid_mask);
        int64_t found = -1;
        while (gid_ht[slot] != UINT32_MAX) {
            int64_t gi = gid_ht[slot];
            bool match = true;
            for (int64_t ci = 0; ci < n_idx && match; ci++)
                if (!pivot_cells_eq(icols[ci], r, g_icols[ci], gi, &box_fail)) match = false;
            if (match && !pivot_cells_eq(pcol, r, g_pcol, gi, &box_fail)) match = false;
            if (box_fail) break;
            if (match) { found = gi; break; }
            slot = (slot + 1) & gid_mask;
        }
        gids[r] = found;
    }
    ray_free(gid_ht_hdr);
    if (box_fail) {   /* a cell failed to box: never a row in the wrong group (#1854) */
        scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }

    /* For each group, gather the value column subset and apply agg_fn.
     * agg_results owns the per-group results as a RAY_LIST, so ray_free
     * on it releases each child exactly once via ray_release_owned_refs.
     * Slots are NULL-initialised so error paths can free agg_results even
     * before all slots are populated. */
    ray_t* agg_results = ray_alloc(n_grps * sizeof(ray_t*));
    if (!agg_results) {
        scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    agg_results->type = RAY_LIST;
    agg_results->len = n_grps;
    ray_t** ar = (ray_t**)ray_data(agg_results);
    memset(ar, 0, (size_t)n_grps * sizeof(ray_t*));

    /* Counting-sort rows by gid: O(nrows + n_grps) vs the previous
     * O(nrows * n_grps) double-scan per group. */
    ray_t* off_hdr = ray_alloc((size_t)(n_grps + 1) * sizeof(int64_t));
    if (!off_hdr) {
        ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    int64_t* offs = (int64_t*)ray_data(off_hdr);
    memset(offs, 0, (size_t)(n_grps + 1) * sizeof(int64_t));
    for (int64_t r = 0; r < nrows; r++) {
        int64_t g = gids[r];
        if (g >= 0) offs[g + 1]++;
    }
    for (int64_t gi = 0; gi < n_grps; gi++) offs[gi + 1] += offs[gi];

    ray_t* sorted_hdr = ray_alloc((size_t)nrows * sizeof(int64_t));
    if (!sorted_hdr) {
        ray_free(off_hdr);
        ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    int64_t* sorted = (int64_t*)ray_data(sorted_hdr);
    /* Write-cursor array derived from offs. */
    ray_t* wcur_hdr = ray_alloc((size_t)n_grps * sizeof(int64_t));
    if (!wcur_hdr) {
        ray_free(sorted_hdr); ray_free(off_hdr);
        ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    int64_t* wcur = (int64_t*)ray_data(wcur_hdr);
    memcpy(wcur, offs, (size_t)n_grps * sizeof(int64_t));
    for (int64_t r = 0; r < nrows; r++) {
        int64_t g = gids[r];
        if (g >= 0) sorted[wcur[g]++] = r;
    }
    ray_free(wcur_hdr);

    /* group -> (index row, pivot value), each group's first source row, and
     * each index row's first source row (the index columns gather it). */
    ray_t* gmap = ray_alloc((size_t)n_grps * 4 * sizeof(int64_t));
    if (!gmap) {
        ray_free(sorted_hdr); ray_free(off_hdr);
        ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
        scratch_free(ic_hdr);
        return ray_error("oom", NULL);
    }
    int64_t* gm_ix  = (int64_t*)ray_data(gmap);
    int64_t* gm_pv  = gm_ix + n_grps;
    int64_t* gm_row = gm_pv + n_grps;
    int64_t* ix_row = gm_row + n_grps;

    for (int64_t gi = 0; gi < n_grps; gi++) {
        int64_t cnt = offs[gi + 1] - offs[gi];
        gm_row[gi] = cnt > 0 ? sorted[offs[gi]] : -1;
        ray_t* subset = gather_by_idx(vcol, sorted + offs[gi], cnt);
        if (RAY_IS_ERR(subset)) {
            ray_free(gmap);
            ray_free(sorted_hdr); ray_free(off_hdr);
            ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
            scratch_free(ic_hdr);
            return subset;
        }
        ray_t* agg_val = call_fn1(agg_fn, subset);
        ray_release(subset);
        /* The lambda result may be lazy (e.g. (fn [xs] (sum xs)) returns a
         * lazy chain).  Materialise before storing into agg_results so
         * list_to_typed_vec sees a concrete scalar. */
        if (ray_is_lazy(agg_val))
            agg_val = ray_lazy_materialize(agg_val);
        if (RAY_IS_ERR(agg_val)) {
            ray_free(gmap);
            ray_free(sorted_hdr); ray_free(off_hdr);
            ray_free(agg_results); scratch_free(g_icols_hdr); ray_release(gid_vec); ray_release(dvals); ray_release(grouped);
            scratch_free(ic_hdr);
            return agg_val;
        }
        ar[gi] = agg_val;
    }
    ray_free(sorted_hdr);
    ray_free(off_hdr);
    ray_release(gid_vec);

    /* Unstack: collect distinct index keys, build wide result.
     * Map each group to (ix_idx, pv_idx). */
    ray_t* ix_list = ray_list_new(16);

    bool ix_fail = false;
    for (int64_t gi = 0; gi < n_grps && !ix_fail; gi++) {
        gm_pv[gi] = ((const int64_t*)ray_data(dvals))[gi];

        /* Find or insert index key */
        gm_ix[gi] = -1;
        int64_t n_ix = ray_len(ix_list);
        ray_t** ix_items = (ray_t**)ray_data(ix_list);
        for (int64_t j = 0; j < n_ix; j++) {
            ray_t** ex = (ray_t**)ray_data(ix_items[j]);
            bool match = true;
            for (int64_t ci = 0; ci < n_idx && match; ci++) {
                int a2 = 0;
                ray_t* v = collection_elem(g_icols[ci], gi, &a2);
                if (a2 && (!v || RAY_IS_ERR(v))) {   /* never compared (#1854) */
                    ray_error_free(v); ix_fail = true; match = false; break;   /* boxed here, owned here */
                }
                if (!atom_eq(ex[ci], v)) match = false;
                if (a2) ray_release(v);
            }
            if (ix_fail) break;
            if (match) { gm_ix[gi] = j; break; }
        }
        if (ix_fail) break;
        if (gm_ix[gi] < 0) {
            gm_ix[gi] = ray_len(ix_list);
            ix_row[gm_ix[gi]] = gm_row[gi];
            ray_t* tup = ray_list_new((int32_t)n_idx);
            for (int64_t ci = 0; ci < n_idx; ci++) {
                int a2 = 0;
                ray_t* v = collection_elem(g_icols[ci], gi, &a2);
                if (a2 && (!v || RAY_IS_ERR(v))) {   /* never a NULL key part (#1854) */
                    ray_error_free(v); ix_fail = true; break;   /* boxed here, owned here */
                }
                if (!a2) ray_retain(v);
                tup = ray_list_append_take(tup, v);
                ray_release(v);
            }
            if (ix_fail) { ray_release(tup); break; }   /* owned here, with the parts made */
            ix_list = ray_list_append_take(ix_list, tup);
            ray_release(tup);
            if (RAY_IS_ERR(ix_list)) { ix_fail = true; break; }   /* the list is gone with its error (#1864) */
        }
    }
    scratch_free(g_icols_hdr); /* last use of g_icols was inside this loop */

    int64_t n_ix = ray_len(ix_list);

    /* Build result table */
    ray_t* result = ix_fail ? ray_error("oom", NULL) : ray_table_new(n_idx + n_pv);
    if (RAY_IS_ERR(result)) goto fb_cleanup;

    /* Index columns: each index row's first source row, gathered from the
     * source column, so the column keeps its type (a SYM, STR, GUID or LIST
     * index came back boxed or as a type error). */
    for (int64_t r = 0; r < n_ix; r++)
        if (ix_row[r] < 0) { ray_release(result); result = ray_error("domain", "pivot: index row without a source row"); goto fb_cleanup; }
    /* Index rows in the order of their first source row, as OP_PIVOT gives
     * them (the group's own order sorts small integer keys). */
    if (!pivot_fb_order_rows(ix_row, n_ix, gm_ix, gm_row, n_grps)) {
        ray_release(result); result = ray_error("oom", NULL); goto fb_cleanup;
    }
    for (int64_t ci = 0; ci < n_idx; ci++) {
        ray_t* col_vec = gather_by_idx(icols[ci], ix_row, n_ix);
        if (!col_vec || RAY_IS_ERR(col_vec)) { ray_release(result); result = col_vec ? col_vec : ray_error("oom", NULL); goto fb_cleanup; }
        /* -0.0 keys group with 0.0; the row that names the group may hold
         * either, so the key reads 0.0, as OP_PIVOT and the pivot column give */
        if (col_vec->type == RAY_F64) {
            double* d = (double*)ray_data(col_vec);
            for (int64_t r = 0; r < n_ix; r++) d[r] = clear_neg_zero(d[r]);
        } else if (col_vec->type == RAY_F32) {
            /* by bits, as clear_neg_zero: -fno-signed-zeros may fold x == 0 */
            uint32_t* d = (uint32_t*)ray_data(col_vec);
            for (int64_t r = 0; r < n_ix; r++) if (d[r] == UINT32_C(0x80000000)) d[r] = 0;
        }
        result = ray_table_add_col(result, idx_syms[ci], col_vec);
        ray_release(col_vec);
        if (RAY_IS_ERR(result)) goto fb_cleanup;
    }

    /* Value columns, in the order of each pivot value's first source row,
     * as OP_PIVOT orders them, named by pivot_col_names. */
    result = pivot_fb_value_cols(result, pcol, n_ix, n_pv, n_grps, gm_ix, gm_pv, gm_row, ar);

fb_cleanup:
    ray_free(gmap);
    if (ix_list && RAY_IS_ERR(ix_list)) ray_error_free(ix_list); else ray_release(ix_list);   /* ours (#1864) */
    /* agg_results is a RAY_LIST that owns each ar[gi]; ray_free walks
     * its children via ray_release_owned_refs, so a manual loop here
     * would double-release every slot and corrupt the slab freelist. */
    ray_free(agg_results);
    ray_release(dvals);
    ray_release(grouped);
    scratch_free(ic_hdr); /* idx_syms/icols consolidated carve — last read
                            * just above (icols[ci]->type / idx_syms[ci]) */
    return result;
}

/* (pivot table index_col pivot_col value_col agg_fn) — pivot table.
 * Thin wrapper: flatten a parted table (both routes and their column-type
 * gates then see base types: a parted STR index grouped as raw words, and
 * the generic route could not read a parted column at all), collapse -0.0
 * -> +0.0 in an F64 pivot key ONCE up front (so the DAG fast path and the
 * generic fallback both group 0.0/-0.0 together), then run the pivot. */
ray_t* ray_pivot_fn(ray_t** args, int64_t n) {
    if (n != 5) return ray_error("arity", "pivot expects 5 arguments: table, index, pivot-col, value-col, agg-fn");
    ray_t* tbl            = args[0];
    ray_t* pivot_col_name = args[2];
    ray_t* flat = tbl->type == RAY_TABLE ? pivot_flatten_parted(tbl) : NULL;
    if (flat) {
        if (RAY_IS_ERR(flat)) return flat;
        tbl = flat;
    }
    ray_t* res;
    ray_t* wt = (tbl->type == RAY_TABLE && pivot_col_name->type == -RAY_SYM)
              ? pivot_normalize_f64_key(tbl, pivot_col_name->i64) : NULL;
    if (wt && RAY_IS_ERR(wt)) res = wt;
    else {
        res = pivot_fn_impl(wt ? wt : tbl, args[1], pivot_col_name, args[3], args[4]);
        if (wt) ray_release(wt);
    }
    if (flat) ray_release(flat);
    return res;
}

/* ══════════════════════════════════════════
 * table schema utilities
 * ══════════════════════════════════════════ */

ray_t* ray_table_read_symbols(ray_t* arg, const char* fn, int64_t* syms) {
    int64_t n = arg->type == -RAY_SYM ? 1 : arg->len;
    if (arg->type == RAY_SYM) {
        int64_t bad;
        if (!ray_sym_domain_runtime_ids(ray_sym_vec_domain(arg), ray_data(arg),
                                        arg->attrs, n, syms, &bad))
            return ray_error("oom", NULL);
        if (bad >= 0)
            return ray_error("domain", "%s: invalid symbol at index %lld", fn, (long long)bad);
    } else if (arg->type == -RAY_SYM) {
        syms[0] = arg->i64;
    } else {
        ray_t* const* elems = ray_data(arg);
        for (int64_t i = 0; i < n; i++) {
            ray_t* e = elems[i];
            if (!e || e->type != -RAY_SYM)
                return ray_error("type", "%s: expected symbol at index %lld, got %s",
                                 fn, (long long)i, ray_type_name(e ? e->type : 0));
            syms[i] = e->i64;
        }
    }
    uint32_t count = ray_sym_count();
    for (int64_t i = 0; i < n; i++)
        if ((uint64_t)syms[i] >= count)
            return ray_error("domain", "%s: invalid symbol at index %lld", fn, (long long)i);
    return NULL;
}

static ray_t* table_sym_arg(ray_t* arg, const char* fn,
                            int64_t** out_syms, int64_t* out_n) {
    *out_syms = NULL;
    *out_n = 0;
    if (!arg || RAY_IS_ERR(arg))
        return arg ? arg : ray_error("type", "%s: symbol list is null", fn);

    int64_t n = 0;
    if (arg->type == -RAY_SYM) {
        n = 1;
    } else if (arg->type == RAY_SYM || arg->type == RAY_LIST) {
        n = arg->len;
    } else {
        return ray_error("type", "%s: expected a symbol or symbol list, got %s",
                         fn, ray_type_name(arg->type));
    }

    int64_t* syms = (int64_t*)ray_alloc_raw((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    if (!syms) return ray_error("oom", NULL);

    ray_t* err = ray_table_read_symbols(arg, fn, syms);
    if (err) {
        ray_free_raw(syms);
        return err;
    }

    *out_syms = syms;
    *out_n = n;
    return NULL;
}

static bool table_sym_in_list(const int64_t* xs, int64_t n, int64_t sym) {
    for (int64_t i = 0; i < n; i++)
        if (xs[i] == sym) return true;
    return false;
}

static ray_t* table_row_key(ray_t** key_cols, int64_t nkeys, int64_t row) {
    if (nkeys == 1) {
        int alloc = 0;
        ray_t* k = collection_elem(key_cols[0], row, &alloc);
        if (!k || RAY_IS_ERR(k)) return k ? k : ray_error("type", "xkey: invalid key cell");
        if (!alloc) ray_retain(k);
        return k;
    }

    ray_t* k = ray_list_new(nkeys);
    if (!k || RAY_IS_ERR(k)) return k ? k : ray_error("oom", NULL);
    for (int64_t c = 0; c < nkeys; c++) {
        int alloc = 0;
        ray_t* cell = collection_elem(key_cols[c], row, &alloc);
        if (!cell || RAY_IS_ERR(cell)) {
            ray_release(k);
            return cell ? cell : ray_error("type", "xkey: invalid key cell");
        }
        ray_t* nk = ray_list_append(k, cell);
        if (alloc) ray_release(cell);
        if (!nk || RAY_IS_ERR(nk)) {
            ray_release(k);
            return nk ? nk : ray_error("oom", NULL);
        }
        k = nk;
    }
    return k;
}

static ray_t* table_row_value_dict(ray_t* tbl, const int64_t* key_syms,
                                   int64_t nkeys, int64_t row) {
    int64_t ncols = ray_table_ncols(tbl);
    int64_t nvals = 0;
    for (int64_t c = 0; c < ncols; c++)
        if (!table_sym_in_list(key_syms, nkeys, ray_table_col_name(tbl, c)))
            nvals++;

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, nvals);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : ray_error("oom", NULL);
    ray_t* vals = ray_list_new(nvals);
    if (!vals || RAY_IS_ERR(vals)) { ray_release(keys); return vals ? vals : ray_error("oom", NULL); }

    for (int64_t c = 0; c < ncols; c++) {
        int64_t name = ray_table_col_name(tbl, c);
        if (table_sym_in_list(key_syms, nkeys, name)) continue;
        ray_t* nkeys_obj = ray_vec_append(keys, &name);
        if (!nkeys_obj || RAY_IS_ERR(nkeys_obj)) {
            ray_release(keys);
            ray_release(vals);
            return nkeys_obj ? nkeys_obj : ray_error("oom", NULL);
        }
        keys = nkeys_obj;
        ray_t* col = ray_table_col_idx(tbl, c);
        if (col && RAY_IS_ERR(col)) {
            ray_release(keys);
            ray_release(vals);
            return col;
        }
        int alloc = 0;
        ray_t* cell = collection_elem(col, row, &alloc);
        if (!cell || RAY_IS_ERR(cell)) {
            ray_release(keys);
            ray_release(vals);
            return cell ? cell : ray_error("type", "xkey: invalid value cell");
        }
        ray_t* nvals_obj = ray_list_append(vals, cell);
        if (alloc) ray_release(cell);
        if (!nvals_obj || RAY_IS_ERR(nvals_obj)) {
            ray_release(keys);
            ray_release(vals);
            return nvals_obj ? nvals_obj : ray_error("oom", NULL);
        }
        vals = nvals_obj;
    }
    return ray_dict_new(keys, vals);
}

/* (cols table) — return column names. */
ray_t* ray_cols_fn(ray_t* tbl) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "cols expects a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    return ray_key_fn(tbl);
}

/* (xcol table names) — rename all columns by symbol vector, or rename
 * selected columns by {old: new} dict, preserving order and data. */
ray_t* ray_xcol_fn(ray_t* tbl, ray_t* names) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "xcol: first arg must be a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    int64_t ncols = ray_table_ncols(tbl);
    if (names && names->type == RAY_DICT) {
        ray_t* dk = ray_dict_keys(names);
        ray_t* dv = ray_dict_vals(names);
        int64_t dn = dk ? dk->len : 0;
        if (dn == 0) { ray_retain(tbl); return tbl; }
        if (dk->type != RAY_SYM || !dv ||
            (dv->type != RAY_SYM && dv->type != RAY_LIST))
            return ray_error("type", "xcol: rename dict keys and values must be symbols");

        int64_t inline_ids[2 * RAY_SYMPOS_SCAN];
        int64_t* ids = dn <= RAY_SYMPOS_SCAN ? inline_ids
                       : ray_alloc_raw((size_t)dn * 2 * sizeof(*ids));
        if (!ids) return ray_error("oom", NULL);
        int64_t* new_ids = ids + dn;
        ray_t* err = ray_table_read_symbols(dk, "xcol", ids);
        if (!err) err = ray_table_read_symbols(dv, "xcol", new_ids);
        int64_t* syms = NULL;
        if (err) goto rename_done;

        syms = ray_alloc_raw((size_t)(ncols > 0 ? ncols : 1) * sizeof(*syms));
        if (!syms) { err = ray_error("oom", NULL); goto rename_done; }
        for (int64_t c = 0; c < ncols; c++) syms[c] = ray_table_col_name(tbl, c);
        bool use_map = (dn > 4 && ncols > RAY_SYMPOS_SCAN);
        ray_sympos_t col_map;
        if (use_map) {
            if (!ray_sympos_init(&col_map, ncols)) {
                err = ray_error("oom", NULL);
                goto rename_done;
            }
            for (int64_t c = 0; c < ncols; c++)
                ray_sympos_add(&col_map, syms[c], c);
        }
        for (int64_t i = 0; i < dn; i++) {
            int64_t old_id = ids[i];
            int64_t idx = -1;
            if (use_map) {
                idx = ray_sympos_find(&col_map, old_id, NULL);
            } else {
                for (int64_t c = 0; c < ncols; c++) {
                    if (ray_table_col_name(tbl, c) == old_id) { idx = c; break; }
                }
            }
            if (idx < 0) {
                err = ray_error("domain", "xcol: unknown table column");
                break;
            }
            syms[idx] = new_ids[i];
        }
        if (use_map) ray_sympos_free(&col_map);
        if (!err) err = ray_names_check(syms, ncols, "xcol");
rename_done:
        if (ids != inline_ids) ray_free_raw(ids);
        if (err) { if (syms) ray_free_raw(syms); return err; }
        ray_t* out = ray_table_new(ncols);
        if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
        for (int64_t c = 0; c < ncols; c++) {
            ray_t* col = ray_table_slot_idx(tbl, c);
            out = ray_table_add_col(out, syms[c], col);
            if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
        }
        ray_free_raw(syms);
        ray_table_carry_order_notes(out, tbl);
        return out;
    }

    int64_t* syms = NULL;
    int64_t n = 0;
    ray_t* err = table_sym_arg(names, "xcol", &syms, &n);
    if (err) return err;

    if (n != ncols) {
        ray_free_raw(syms);
        return ray_error("length", "xcol: expected %lld names, got %lld",
                         (long long)ncols, (long long)n);
    }
    err = ray_names_check(syms, n, "xcol");
    if (err) { ray_free_raw(syms); return err; }

    ray_t* out = ray_table_new(ncols);
    if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = ray_table_slot_idx(tbl, c);
        out = ray_table_add_col(out, syms[c], col);
        if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    }
    ray_free_raw(syms);
    /* An order note names its column by symbol: after a rename it would name
     * whatever column now has that name, so the result keeps the source's
     * mark only when no name moved (ray_table_carry_order_notes). */
    ray_table_carry_order_notes(out, tbl);
    return out;
}

static bool tbl_has_parted_col(ray_t* t) {
    int64_t n = ray_table_ncols(t);
    for (int64_t c = 0; c < n; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(t, c, &m) &&
            (m.type == RAY_MAPCOMMON || RAY_IS_PARTED(m.type)))
            return true;
    }
    return false;
}

/* (hconcat left right) — combine two equal-height tables side by side. */
ray_t* ray_hconcat_fn(ray_t* a, ray_t* b) {
    if (!a || !b || a->type != RAY_TABLE || b->type != RAY_TABLE)
        return ray_error("type", "hconcat: expects two tables, got %s and %s",
                         a ? ray_type_name(a->type) : "null",
                         b ? ray_type_name(b->type) : "null");
    if (tbl_has_parted_col(a) || tbl_has_parted_col(b))
        return ray_error("type", "hconcat: parted tables are not supported");
    int64_t na = ray_table_ncols(a);
    int64_t nb = ray_table_ncols(b);
    if (na == 0) { ray_retain(b); return b; }
    if (nb == 0) { ray_retain(a); return a; }
    int64_t ra = ray_table_nrows(a);
    int64_t rb = ray_table_nrows(b);
    if (ra != rb)
        return ray_error("length", "hconcat: table row counts must match, got %lld and %lld",
                         (long long)ra, (long long)rb);
    int64_t total = na + nb;
    int64_t* syms = (int64_t*)ray_alloc_raw((size_t)total * sizeof(int64_t));
    if (!syms) return ray_error("oom", NULL);
    for (int64_t c = 0; c < na; c++) syms[c] = ray_table_col_name(a, c);
    for (int64_t c = 0; c < nb; c++) syms[na + c] = ray_table_col_name(b, c);
    ray_t* err = ray_names_check(syms, total, "hconcat");
    if (err) { ray_free_raw(syms); return err; }
    ray_t* out = ray_table_new(total);
    if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    for (int64_t c = 0; c < na; c++) {
        out = ray_table_add_col(out, syms[c], ray_table_slot_idx(a, c));
        if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    }
    for (int64_t c = 0; c < nb; c++) {
        out = ray_table_add_col(out, syms[na + c], ray_table_slot_idx(b, c));
        if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    }
    ray_free_raw(syms);
    return out;
}

/* (xcols table cols) — project/reorder columns exactly as requested. */
ray_t* ray_xcols_fn(ray_t* tbl, ray_t* cols) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "xcols: first arg must be a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    int64_t* syms = NULL;
    int64_t n = 0;
    ray_t* err = table_sym_arg(cols, "xcols", &syms, &n);
    if (err) return err;
    err = ray_names_check(syms, n, "xcols");
    if (err) { ray_free_raw(syms); return err; }

    ray_t* out = ray_table_new(n);
    if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    for (int64_t i = 0; i < n; i++) {
        ray_t* col = ray_table_slot(tbl, syms[i]);
        if (!col) {
            ray_release(out);
            ray_free_raw(syms);
            return ray_error("domain", "xcols: unknown table column");
        }
        out = ray_table_add_col(out, syms[i], col);
        if (!out || RAY_IS_ERR(out)) { ray_free_raw(syms); return out ? out : ray_error("oom", NULL); }
    }
    ray_free_raw(syms);
    ray_table_carry_order_notes(out, tbl);   /* same columns, same names */
    return out;
}

/* (xkey table keys) — dictionary projection keyed by one or more columns. */
ray_t* ray_xkey_fn(ray_t* tbl, ray_t* keys_arg) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "xkey: first arg must be a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    int64_t* key_syms = NULL;
    int64_t nkeys = 0;
    ray_t* err = table_sym_arg(keys_arg, "xkey", &key_syms, &nkeys);
    if (err) return err;
    if (nkeys <= 0) { ray_free_raw(key_syms); return ray_error("domain", "xkey: at least one key column is required"); }
    err = ray_names_check(key_syms, nkeys, "xkey");
    if (err) { ray_free_raw(key_syms); return err; }

    ray_t** key_cols = (ray_t**)ray_alloc_raw((size_t)nkeys * sizeof(ray_t*));
    if (!key_cols) { ray_free_raw(key_syms); return ray_error("oom", NULL); }
    for (int64_t k = 0; k < nkeys; k++) {
        key_cols[k] = ray_table_col(tbl, key_syms[k]);
        if (key_cols[k] && RAY_IS_ERR(key_cols[k])) {
            ray_t* e = key_cols[k];
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return e;
        }
        if (!key_cols[k]) {
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return ray_error("domain", "xkey: unknown key column");
        }
    }

    int64_t nrows = ray_table_nrows(tbl);
    ray_t* keys = ray_list_new(nrows);
    ray_t* vals = ray_list_new(nrows);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        ray_free_raw(key_cols);
        ray_free_raw(key_syms);
        return keys && RAY_IS_ERR(keys) ? keys : (vals && RAY_IS_ERR(vals) ? vals : ray_error("oom", NULL));
    }

    /* Duplicate detection is an open-addressed set of indices into `keys`.
     * The old all-prior-keys scan made construction quadratic. */
    size_t ht_cap = 16;
    if ((uint64_t)nrows > SIZE_MAX / 2) {
        ray_release(keys); ray_release(vals);
        ray_free_raw(key_cols); ray_free_raw(key_syms);
        return ray_error("limit", "xkey: table is too large");
    }
    while (nrows > 0 && ht_cap < (size_t)nrows * 2) {
        if (ht_cap > SIZE_MAX / 2) {
            ray_release(keys); ray_release(vals);
            ray_free_raw(key_cols); ray_free_raw(key_syms);
            return ray_error("limit", "xkey: table is too large");
        }
        ht_cap *= 2;
    }
    int64_t* ht = (int64_t*)ray_alloc_raw(ht_cap * sizeof(int64_t));
    if (!ht) {
        ray_release(keys); ray_release(vals);
        ray_free_raw(key_cols); ray_free_raw(key_syms);
        return ray_error("oom", NULL);
    }
    for (size_t i = 0; i < ht_cap; i++) ht[i] = -1;

    /* The check is atom_eq, so hash with ray_key_hash; its TIMESPAN
     * normalization must be known before the first key is hashed.  A typed
     * column's cells are atoms; any other column kind takes both bits. */
    int spans = 0;
    for (int64_t k = 0; k < nkeys; k++) {
        ray_t* col = key_cols[k];
        if (col->type == RAY_LIST) spans |= ray_key_spans(col);
        else if (ray_has_timespan(col)) spans |= RAY_KEY_SPAN_ATOM;
        else if (col->type <= RAY_LIST || col->type > RAY_STR) spans |= RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC;
    }

    for (int64_t r = 0; r < nrows; r++) {
        ray_t* k = table_row_key(key_cols, nkeys, r);
        if (!k || RAY_IS_ERR(k)) { ray_free_raw(ht); ray_release(keys); ray_release(vals); ray_free_raw(key_cols); ray_free_raw(key_syms); return k ? k : ray_error("oom", NULL); }
        ray_t** key_items = (ray_t**)ray_data(keys);
        size_t slot = (size_t)ray_key_hash(k, spans) & (ht_cap - 1);
        while (ht[slot] >= 0) {
            if (atom_eq(key_items[ht[slot]], k)) {
                ray_release(k);
                ray_free_raw(ht);
                ray_release(keys);
                ray_release(vals);
                ray_free_raw(key_cols);
                ray_free_raw(key_syms);
                return ray_error("domain", "xkey: duplicate key at row %lld", (long long)r);
            }
            slot = (slot + 1) & (ht_cap - 1);
        }
        ray_t* v = table_row_value_dict(tbl, key_syms, nkeys, r);
        if (!v || RAY_IS_ERR(v)) { ray_release(k); ray_free_raw(ht); ray_release(keys); ray_release(vals); ray_free_raw(key_cols); ray_free_raw(key_syms); return v ? v : ray_error("oom", NULL); }
        ray_t* nkeys_obj = ray_list_append(keys, k);
        if (!nkeys_obj || RAY_IS_ERR(nkeys_obj)) {
            ray_release(k);
            ray_release(v);
            ray_free_raw(ht);
            ray_release(keys);
            ray_release(vals);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return nkeys_obj ? nkeys_obj : ray_error("oom", NULL);
        }
        keys = nkeys_obj;
        ht[slot] = keys->len - 1;

        ray_t* nvals_obj = ray_list_append(vals, v);
        if (!nvals_obj || RAY_IS_ERR(nvals_obj)) {
            ray_release(k);
            ray_release(v);
            ray_free_raw(ht);
            ray_release(keys);
            ray_release(vals);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return nvals_obj ? nvals_obj : ray_error("oom", NULL);
        }
        vals = nvals_obj;
        ray_release(k);
        ray_release(v);
    }

    ray_free_raw(ht);

    /* One plain typed key column is the dict's keys as it is, a typed
     * vector: a scalar lookup compares values of one type (or probes an
     * index the column carries), and `at` with a vector of keys resolves
     * them in one `find`.  A LIST of boxed cells was searched by atom_eq
     * over every key per lookup.  A SYM column over a symbol file gives its
     * keys as the runtime ids the boxed cells above carry, the ids a
     * lookup's symbols have.  Composite and LIST keys stay boxed. */
    if (nkeys == 1 && ray_is_vec(key_cols[0])) {
        ray_t* kc = key_cols[0];
        ray_t* tk;
        if (kc->type == RAY_SYM && ray_sym_vec_domain(kc) != ray_sym_runtime_domain()) {
            tk = ray_sym_vec_new(RAY_SYM_W64, nrows);
            if (!tk || RAY_IS_ERR(tk)) {
                ray_release(keys); ray_release(vals);
                ray_free_raw(key_cols); ray_free_raw(key_syms);
                return tk ? tk : ray_error("oom", NULL);
            }
            tk->len = nrows;
            ray_t** cells = (ray_t**)ray_data(keys);
            int64_t* ids = (int64_t*)ray_data(tk);
            for (int64_t r = 0; r < nrows; r++)
                ids[r] = RAY_ATOM_IS_NULL(cells[r]) ? 0 : cells[r]->i64;
        } else {
            ray_retain(kc);
            tk = kc;
        }
        ray_release(keys);
        keys = tk;
    }

    ray_free_raw(key_cols);
    ray_free_raw(key_syms);
    return ray_dict_new(keys, vals);
}

/* (xgroup table keys) — dict from key value/tuple to the matching table slice. */
ray_t* ray_xgroup_fn(ray_t* tbl, ray_t* keys_arg) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "xgroup: first arg must be a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    int64_t* key_syms = NULL;
    int64_t nkeys = 0;
    ray_t* err = table_sym_arg(keys_arg, "xgroup", &key_syms, &nkeys);
    if (err) return err;
    if (nkeys <= 0) { ray_free_raw(key_syms); return ray_error("domain", "xgroup: at least one key column is required"); }

    ray_t** key_cols = (ray_t**)ray_alloc_raw((size_t)nkeys * sizeof(ray_t*));
    if (!key_cols) { ray_free_raw(key_syms); return ray_error("oom", NULL); }
    for (int64_t k = 0; k < nkeys; k++) {
        key_cols[k] = ray_table_col(tbl, key_syms[k]);
        if (key_cols[k] && RAY_IS_ERR(key_cols[k])) {
            ray_t* e = key_cols[k];
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return e;
        }
        if (!key_cols[k]) {
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return ray_error("domain", "xgroup: unknown key column");
        }
    }

    int64_t nrows = ray_table_nrows(tbl);
    ray_t* keys = ray_list_new(16);
    if (!keys || RAY_IS_ERR(keys)) {
        ray_free_raw(key_cols);
        ray_free_raw(key_syms);
        return keys ? keys : ray_error("oom", NULL);
    }

    int64_t* gids = NULL;
    int64_t* counts = NULL;
    if (nrows > 0) {
        gids = (int64_t*)ray_alloc_raw((size_t)nrows * sizeof(int64_t));
        counts = (int64_t*)ray_alloc_raw((size_t)nrows * sizeof(int64_t));
        if (!gids || !counts) {
            ray_release(keys);
            ray_free_raw(gids);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return ray_error("oom", NULL);
        }
    }

    /* Each row finds its group through a hash table, as xkey's duplicate
     * check does: ray_key_hash agrees with atom_eq, and its TIMESPAN bits
     * come from the key columns before the first row is hashed.  A linear
     * scan over the groups so far was quadratic, even for atom keys
     * (#1315).  Groups keep first-seen order. */
    int spans = 0;
    for (int64_t k = 0; k < nkeys; k++) {
        ray_t* col = key_cols[k];
        if (col->type == RAY_LIST) spans |= ray_key_spans(col);
        else if (ray_has_timespan(col)) spans |= RAY_KEY_SPAN_ATOM;
        else if (col->type <= RAY_LIST || col->type > RAY_STR) spans |= RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC;
    }
    size_t ht_cap = 16;
    while (nrows > 0 && ht_cap < (size_t)nrows * 2) {
        if (ht_cap > SIZE_MAX / 2) {
            ray_release(keys); ray_free_raw(gids); ray_free_raw(counts);
            ray_free_raw(key_cols); ray_free_raw(key_syms);
            return ray_error("limit", "xgroup: table is too large");
        }
        ht_cap *= 2;
    }
    int64_t* ht = (int64_t*)ray_alloc_raw(ht_cap * sizeof(int64_t));
    if (!ht) {
        ray_release(keys); ray_free_raw(gids); ray_free_raw(counts);
        ray_free_raw(key_cols); ray_free_raw(key_syms);
        return ray_error("oom", NULL);
    }
    for (size_t i = 0; i < ht_cap; i++) ht[i] = -1;

    int64_t ngroups = 0;
    for (int64_t r = 0; r < nrows; r++) {
        ray_t* k = table_row_key(key_cols, nkeys, r);
        if (!k || RAY_IS_ERR(k)) {
            ray_free_raw(ht);
            ray_release(keys);
            ray_free_raw(gids);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return k ? k : ray_error("oom", NULL);
        }

        int64_t gi = -1;
        ray_t** key_items = (ray_t**)ray_data(keys);
        size_t slot = (size_t)ray_key_hash(k, spans) & (ht_cap - 1);
        while (ht[slot] >= 0) {
            if (atom_eq(key_items[ht[slot]], k)) { gi = ht[slot]; break; }
            slot = (slot + 1) & (ht_cap - 1);
        }

        if (gi < 0) {
            gi = ngroups++;
            ray_t* nkeys_obj = ray_list_append(keys, k);
            if (!nkeys_obj || RAY_IS_ERR(nkeys_obj)) {
                ray_release(k);
                ray_free_raw(ht);
                ray_release(keys);
                ray_free_raw(gids);
                ray_free_raw(counts);
                ray_free_raw(key_cols);
                ray_free_raw(key_syms);
                return nkeys_obj ? nkeys_obj : ray_error("oom", NULL);
            }
            keys = nkeys_obj;
            ht[slot] = gi;
            counts[gi] = 0;
        }

        gids[r] = gi;
        counts[gi]++;
        ray_release(k);
    }

    ray_free_raw(ht);

    /* Row ids by group in one counting pass: `counts` becomes each group's
     * start in `order`, the rows are scattered in table order, and each
     * group's ids are then one contiguous run.  Scanning every row once per
     * group made this rows × groups. */
    int64_t* order = NULL;
    if (nrows > 0) {
        order = (int64_t*)ray_alloc_raw((size_t)nrows * sizeof(int64_t));
        if (!order) {
            ray_release(keys);
            ray_free_raw(gids);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return ray_error("oom", NULL);
        }
        int64_t run = 0;
        for (int64_t i = 0; i < ngroups; i++) {
            int64_t c = counts[i];
            counts[i] = run;
            run += c;
        }
        for (int64_t r = 0; r < nrows; r++)
            order[counts[gids[r]]++] = r;
    }
    ray_free_raw(gids);
    gids = NULL;

    ray_t* vals = ray_list_new(ngroups);
    if (!vals || RAY_IS_ERR(vals)) {
        ray_release(keys);
        ray_free_raw(order);
        ray_free_raw(counts);
        ray_free_raw(key_cols);
        ray_free_raw(key_syms);
        return vals ? vals : ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < ngroups; i++) {
        int64_t start = i > 0 ? counts[i - 1] : 0;
        int64_t len = counts[i] - start;
        ray_t* ridx = ray_vec_new(RAY_I64, len);
        if (!ridx || RAY_IS_ERR(ridx)) {
            ray_release(keys);
            ray_release(vals);
            ray_free_raw(order);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return ridx ? ridx : ray_error("oom", NULL);
        }
        memcpy(ray_data(ridx), order + start, (size_t)len * sizeof(int64_t));
        ridx->len = len;

        ray_t* slice = ray_at_fn(tbl, ridx);
        ray_release(ridx);
        if (!slice || RAY_IS_ERR(slice)) {
            ray_release(keys);
            ray_release(vals);
            ray_free_raw(order);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return slice ? slice : ray_error("oom", NULL);
        }
        ray_t* nvals_obj = ray_list_append(vals, slice);
        ray_release(slice);
        if (!nvals_obj || RAY_IS_ERR(nvals_obj)) {
            ray_release(keys);
            ray_release(vals);
            ray_free_raw(order);
            ray_free_raw(counts);
            ray_free_raw(key_cols);
            ray_free_raw(key_syms);
            return nvals_obj ? nvals_obj : ray_error("oom", NULL);
        }
        vals = nvals_obj;
    }

    ray_free_raw(order);
    ray_free_raw(counts);
    ray_free_raw(key_cols);
    ray_free_raw(key_syms);
    return ray_dict_new(keys, vals);
}

/* The plain column at `c` when it carries a link, else NULL.  A generation-2
 * column is never linked (metadata answers without decoding); a generation-0
 * slot is plain, so the fetch cannot fail. */
static ray_t* fkeys_linked_col(ray_t* tbl, int64_t c) {
    ray_col_meta_t m;
    if (!ray_table_col_meta_idx(tbl, c, &m) || m.enc) return NULL;
    ray_t* col = ray_table_col_idx(tbl, c);
    return ray_link_has(col) ? col : NULL;
}

/* (fkeys table) — linked-column metadata as col->target dict. */
ray_t* ray_fkeys_fn(ray_t* tbl) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "fkeys expects a table, got %s",
                         tbl ? ray_type_name(tbl->type) : "null");
    int64_t ncols = ray_table_ncols(tbl);
    int64_t count = 0;
    for (int64_t c = 0; c < ncols; c++) {
        if (fkeys_linked_col(tbl, c)) count++;
    }

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, count);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : ray_error("oom", NULL);
    ray_t* vals = ray_list_new(count);
    if (!vals || RAY_IS_ERR(vals)) { ray_release(keys); return vals ? vals : ray_error("oom", NULL); }

    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = fkeys_linked_col(tbl, c);
        if (!col) continue;
        int64_t name = ray_table_col_name(tbl, c);
        int64_t target = ray_link_target_id(col);
        ray_t* nkeys_obj = ray_vec_append(keys, &name);
        if (!nkeys_obj || RAY_IS_ERR(nkeys_obj)) {
            ray_release(keys);
            ray_release(vals);
            return nkeys_obj ? nkeys_obj : ray_error("oom", NULL);
        }
        keys = nkeys_obj;
        ray_t* target_sym = ray_sym(target);
        if (!target_sym || RAY_IS_ERR(target_sym)) {
            ray_release(keys);
            ray_release(vals);
            return target_sym ? target_sym : ray_error("oom", NULL);
        }
        ray_t* nvals_obj = ray_list_append(vals, target_sym);
        ray_release(target_sym);
        if (!nvals_obj || RAY_IS_ERR(nvals_obj)) {
            ray_release(keys);
            ray_release(vals);
            return nvals_obj ? nvals_obj : ray_error("oom", NULL);
        }
        vals = nvals_obj;
    }
    return ray_dict_new(keys, vals);
}

/* ══════════════════════════════════════════
 * modify
 * ══════════════════════════════════════════ */

static ray_t* modify_value(ray_t* fn, ray_t* value, ray_t* extra) {
    ray_t* result = extra ? call_fn2_strict(fn, value, extra) : call_fn1(fn, value);
    return ray_is_lazy(result) ? ray_lazy_materialize(result) : result;
}

/* (modify target key fn [arg]) — apply fn (optionally with arg) to a table
 * column or dict entry/entries, returning a new table or dict. */
ray_t* ray_modify_fn(ray_t** args, int64_t n) {
    if (n < 3 || n > 4)
        return ray_error("arity", "modify expects 3 or 4 arguments: target, col-or-key, function [, arg], got %lld", (long long)n);
    ray_t* tbl = args[0];
    ray_t* col_name = args[1];
    ray_t* fn = args[2];
    ray_t* extra = (n == 4) ? args[3] : NULL;

    if (tbl->type != RAY_TABLE && tbl->type != RAY_DICT)
        return ray_error("type", "modify: first arg must be a table or dict, got %s", ray_type_name(tbl->type));
    ray_t* callback_err = ray_check_value_callback(fn);
    if (callback_err) return callback_err;

    if (tbl->type == RAY_DICT) {
        if (ray_is_vec(col_name)) {
            int64_t kn = col_name->len;
            if (kn == 0) {
                ray_retain(tbl);
                return tbl;
            }
            ray_t* idxs = ray_dict_find_vector(tbl, col_name);
            if (RAY_IS_ERR(idxs)) return idxs;
            const int64_t* ip = idxs ? ray_data(idxs) : NULL;
            ray_retain(tbl);
            ray_t* out = tbl;
            for (int64_t i = 0; i < kn; i++) {
                int64_t idx;
                if (ip) {
                    idx = ip[i];
                } else {
                    int alloc = 0;
                    ray_t* key = collection_elem(col_name, i, &alloc);
                    if (!key || RAY_IS_ERR(key)) {
                        ray_release(out);
                        return key ? key : ray_error("oom", NULL);
                    }
                    idx = ray_dict_find_idx(out, key);
                    if (alloc) ray_release(key);
                }
                ray_t* vals = ray_dict_vals(out);
                if (idx == NULL_I64 || idx < 0 || idx >= vals->len) {
                    ray_release(idxs);
                    ray_release(out);
                    return ray_error("domain", "modify: key not found");
                }
                int alloc = 0;
                ray_t* old = collection_elem(vals, idx, &alloc);
                if (!old || RAY_IS_ERR(old)) {
                    ray_release(idxs);
                    ray_release(out);
                    return old ? old : ray_error("oom", NULL);
                }
                ray_t* nv = modify_value(fn, old, extra);
                if (alloc) ray_release(old);
                if (!nv || RAY_IS_ERR(nv)) {
                    ray_release(idxs);
                    ray_release(out);
                    return nv ? nv : ray_error("oom", NULL);
                }
                out = ray_dict_set_at(out, idx, nv);
                ray_release(nv);
                if (!out || RAY_IS_ERR(out)) {
                    ray_release(idxs);
                    return out ? out : ray_error("oom", NULL);
                }
            }
            ray_release(idxs);
            return out;
        }
        int64_t idx = ray_dict_find_idx(tbl, col_name);
        if (idx < 0)
            return ray_error("domain", "modify: key not found");
        int alloc = 0;
        ray_t* old = collection_elem(ray_dict_vals(tbl), idx, &alloc);
        if (!old || RAY_IS_ERR(old))
            return old ? old : ray_error("oom", NULL);
        ray_t* nv = modify_value(fn, old, extra);
        if (alloc) ray_release(old);
        if (!nv || RAY_IS_ERR(nv)) return nv ? nv : ray_error("oom", NULL);
        ray_retain(tbl);
        ray_t* out = ray_dict_set_at(tbl, idx, nv);
        ray_release(nv);
        return out;
    }

    if (col_name->type != -RAY_SYM)
        return ray_error("type", "modify: second arg must be a symbol, got %s", ray_type_name(col_name->type));

    int64_t target_sym = col_name->i64;
    ray_t* col = ray_table_col(tbl, target_sym);
    if (col && RAY_IS_ERR(col)) return col;
    if (!col) return ray_error("domain", "modify: column not found");

    /* Apply fn to the entire column vector (atomic fns will map element-wise) */
    ray_t* new_col = modify_value(fn, col, extra);
    if (!new_col || RAY_IS_ERR(new_col)) return new_col ? new_col : ray_error("oom", NULL);

    if (!ray_table_col_is_valid(new_col)) {
        int8_t nt = new_col->type;
        ray_release(new_col);
        return ray_error("type", "modify: column callback must return a valid table column, got %s",
                         ray_type_name(nt));
    }
    int64_t ncols = ray_table_ncols(tbl);
    int64_t nrows = ray_table_nrows(tbl);
    int64_t got = ray_table_col_nrows(new_col);
    if (ncols > 1 && got != nrows) {
        ray_release(new_col);
        return ray_error("domain", "modify: column callback returned %lld rows, expected %lld",
                         (long long)got, (long long)nrows);
    }

    /* Build new table: copy all columns, replacing the target */
    ray_t* result = ray_table_new(ncols);
    if (RAY_IS_ERR(result)) { ray_release(new_col); return result; }

    for (int64_t i = 0; i < ncols; i++) {
        int64_t cname = ray_table_col_name(tbl, i);
        ray_t* cvec = new_col;
        if (cname != target_sym) {
            cvec = ray_table_slot_idx(tbl, i);
        }
        result = ray_table_add_col(result, cname, cvec);
        if (RAY_IS_ERR(result)) { ray_release(new_col); return result; }
    }
    ray_release(new_col);
    return result;
}

/* ══════════════════════════════════════════
 * alter
 * ══════════════════════════════════════════ */

/* Cleanup helper for alter set's ray_cow failure paths.  Releases the
 * caller's retain on the original vec plus the eval'd args, then returns
 * an owning RAY_ERROR — substituting "oom" when ray_cow itself returned
 * NULL (RAY_IS_ERR(NULL) is false, but the caller still owes us a
 * structured error to propagate).
 *
 * Exposed (non-static) so test code can pin the contract directly:
 * NULL cow_result must produce an "oom" error, RAY_ERROR cow_result
 * passes through, and `original_var` is released exactly once. */
ray_t* ray_alter_set_cow_fail(ray_t* original_var, ray_t* cow_result,
                              ray_t* idx, ray_t* val, ray_t* name_sym) {
    ray_release(original_var);
    if (idx)      ray_release(idx);
    if (val)      ray_release(val);
    if (name_sym) ray_release(name_sym);
    return cow_result ? cow_result : ray_error("oom", NULL);
}

/* A FILE-domain SYM vector re-expressed in the runtime domain: a new W64
 * vector of runtime ids (they do not fit a narrow file width), nulls kept
 * (ray_sym_vec_runtime_copy: the vector's own strings interned, or the
 * vocabulary's LUT when the vector covers most of it); the file itself is
 * never written.  Borrows `v`. */
static ray_t* alter_sym_to_runtime(ray_t* v) {
    return ray_sym_vec_runtime_copy(v);
}

/* Store one cell for `alter ... set`.  A STR vector holds pool-backed cells
 * that store_typed_elem cannot write (it returns -1, which the caller used to
 * drop, so the write was a silent no-op); route it through ray_str_vec_set,
 * which may hand back a new block.
 *
 * Ownership contract: `var` is the caller's OWNING reference and is always
 * consumed.  On success the result is the vector to keep writing into (an
 * owning reference, possibly a new block); on failure `var` has been released
 * and an error is returned, so the caller must not release it again.
 *
 * ray_str_vec_set copies a shared vector itself and, when that copy has
 * happened, a later failure releases the copy and leaves the input reference
 * already given up -- while a failure before the copy leaves it with the
 * caller.  The two cases cannot be told apart from outside, so make the vector
 * unshared first: ray_cow consumes `var` only on success (a failed copy leaves
 * it ours), and the block it returns has a single owner, so the cow inside
 * ray_str_vec_set is then a no-op and every failure leaves that block with us
 * to release exactly once. */
static ray_t* alter_store_cell(ray_t* var, int64_t i, ray_t* elem) {
    if (var->type != RAY_STR) {
        if (store_typed_elem(var, i, elem) == 0) return var;
        /* store_typed_elem declines a symbol that a FILE-domain SYM vector's
         * file does not hold (or whose position does not fit the vector's
         * width); dropping that -1 lost the write without an error (#1494).
         * Move the vector to the runtime domain, as a dict upsert does for
         * its keys, and write the symbol there.  A narrow runtime vector
         * declines a symbol past its width: widened the same way. */
        if (var->type == RAY_SYM && elem && elem->type == -RAY_SYM) {
            ray_t* rv = ray_sym_vec_domain(var) != ray_sym_runtime_domain()
                      ? alter_sym_to_runtime(var) : ray_sym_vec_runtime_copy(var);
            ray_release(var);
            if (!rv || RAY_IS_ERR(rv)) return rv ? rv : ray_error("oom", NULL);
            if (store_typed_elem(rv, i, elem) == 0) return rv;
            var = rv;
        }
        const char* vn = ray_type_name(var->type);
        const char* tn = elem ? ray_type_name(elem->type) : "null";
        ray_t* err = ray_error("type", "alter set: cannot store %s in a %s vector", tn, vn);
        ray_release(var);
        return err;
    }
    if (!elem || elem->type != -RAY_STR) {
        const char* tn = elem ? ray_type_name(elem->type) : "null";
        ray_t* err = ray_error("type", "alter set: str vector requires str values, got %s", tn);
        ray_release(var);
        return err;
    }
    ray_t* own = ray_cow(var);
    if (!own || RAY_IS_ERR(own)) {
        ray_release(var);
        return own ? own : ray_error("oom", NULL);
    }
    ray_t* r = ray_str_vec_set(own, i, ray_str_ptr(elem), ray_str_len(elem));
    if (!r || RAY_IS_ERR(r)) {
        ray_release(own);
        return r ? r : ray_error("oom", NULL);
    }
    return r;
}

/* The kind of value a vector type holds: every numeric type (BOOL, U8, I16,
 * I32, I64, F32, F64) is one kind, any other type is its own. */
static int8_t alter_value_kind(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32: case RAY_F64:
        return RAY_F64;
    default:
        return t;
    }
}

/* The value `alter ... set` is about to write into the typed vector `var`,
 * checked before any cell, the sorted flag or an attached index is touched:
 * NULL when it may be written, the type error otherwise.  `pairwise` says
 * `val` is a vector whose cells go one per index; otherwise `val` itself is
 * written at every index and must be an atom.
 *
 * store_typed_elem converts a cell by the vector's type and does not look at
 * the value's: a symbol written into an I64 vector became its interned id, an
 * integer into a SYM vector an id that may not exist, an F64 into a SYM
 * vector a cell that crashed the printer (#1513).  A value must be of the
 * vector's kind: a number into a numeric vector (converted by the vector's
 * type, as before), otherwise the vector's own type.  A null of any type,
 * or a value vector of nulls only, writes the vector's null.  A STR vector keeps its own check in
 * alter_store_cell.  Checking up front keeps the vector unchanged on an
 * error, where a failure on a later index would leave the earlier cells
 * written. */
static ray_t* alter_set_check(ray_t* var, ray_t* val, bool pairwise, int64_t nidx) {
    int8_t vt = var->type;
    if (vt == RAY_STR) return NULL;
    if (!pairwise && (ray_is_vec(val) || val->type == RAY_LIST)) {
        if (nidx < 0)
            return ray_error("type", "alter set: an atom index takes an atom value, got a %s",
                             ray_type_name(val->type));
        if (ray_is_vec(val))
            return ray_error("type", "alter set: %lld values for %lld indices; a value vector needs one value per index",
                             (long long)val->len, (long long)nidx);
        return ray_error("type", "alter set: cannot store a %s in a %s vector",
                         ray_type_name(val->type), ray_type_name(vt));
    }
    if (!pairwise && RAY_ATOM_IS_NULL(val)) return NULL;
    int8_t et = pairwise ? val->type : (val->type < 0 ? (int8_t)-val->type : val->type);
    if (alter_value_kind(et) == alter_value_kind(vt)) return NULL;
    /* A value vector whose every cell is null writes the vector's nulls,
     * as each of its null atoms would. */
    if (pairwise) {
        int64_t k = 0;
        while (k < val->len && ray_vec_is_null(val, k)) k++;
        if (k == val->len) return NULL;
    }
    return ray_error("type", "alter set: cannot store %s in a %s vector",
                     ray_type_name(val->type), ray_type_name(vt));
}

static ray_t* alter_target(ray_t** args, int64_t n,
                           const ray_env_target_t* target, ray_t* var,
                           ray_t* name_sym);

ray_t* ray_alter_fn(ray_t** args, int64_t n) {
    bool via_callee = ray_env_mutator_callee_take();   /* before anything else runs */
    if (n < 3) return ray_error("domain", "alter: expects at least 3 arguments (var, op, ...), got %lld", (long long)n);
    /* its target is a name given at run time: a narrow window binds every
     * local first (#2757) */
    ray_env_widen_windows();
    /* First arg: evaluate to get the symbol */
    ray_t* name_sym = ray_eval(args[0]);
    if (!name_sym || RAY_IS_ERR(name_sym)) return name_sym ? name_sym : ray_error("type", "alter: variable name argument evaluated to null");
    if (name_sym->type != -RAY_SYM) { int8_t nt = name_sym->type; ray_release(name_sym); return ray_error("type", "alter: variable name must be a symbol, got %s", ray_type_name(nt)); }

    ray_env_target_t target;
    ray_t* var = NULL;
    ray_err_t err = ray_env_target_resolve_via(name_sym->i64, via_callee, &target, &var);
    if (err != RAY_OK) {
        ray_release(name_sym);
        return ray_error(ray_err_code_str(err), "alter: cannot resolve target binding");
    }
    /* Argument evaluation can rebind the target or grow a scope frame. Keep
     * the original value alive and publish through the resolved scope. */
    ray_retain(var);
    ray_t* result = alter_target(args, n, &target, var, name_sym);
    ray_release(var);
    return result;
}

static ray_t* alter_target(ray_t** args, int64_t n,
                           const ray_env_target_t* target, ray_t* var,
                           ray_t* name_sym) {
    /* Second arg: operation name (unevaluated, must be a name) */
    ray_t* op = args[1];
    if (!op || op->type != -RAY_SYM) { ray_release(name_sym); return ray_error("type", "alter: op must be a symbol (set, concat, or remove), got %s", op ? ray_type_name(op->type) : "null"); }
    ray_t* op_name = ray_sym_str(op->i64);
    if (!op_name) { ray_release(name_sym); return ray_error("domain", "alter: unknown op symbol"); }
    const char* oname = ray_str_ptr(op_name);
    size_t olen = ray_str_len(op_name);

    if (olen == 3 && memcmp(oname, "set", 3) == 0) {
        /* (alter 'v set idx val) — idx can be scalar or vector of indices */
        ray_release(op_name);
        if (n < 4) { ray_release(name_sym); return ray_error("domain", "alter set: expects 4 arguments (var, set, idx, val), got %lld", (long long)n); }
        /* a deferred operand (an aggregate of the target, say) is used as
         * the value it stands for */
        ray_t* idx = ray_eval(args[2]);
        if (ray_is_lazy(idx)) idx = ray_lazy_materialize(idx);
        if (!idx || RAY_IS_ERR(idx)) { ray_release(name_sym); return idx ? idx : ray_error("type", "alter set: index argument evaluated to null"); }
        ray_t* val = ray_eval(args[3]);
        if (ray_is_lazy(val)) val = ray_lazy_materialize(val);
        if (!val || RAY_IS_ERR(val)) { ray_release(idx); ray_release(name_sym); return val ? val : ray_error("type", "alter set: value argument evaluated to null"); }
        /* A dict is addressed by key, not position: `idx` is a key atom or
         * a vector/list of keys, each written with ray_dict_upsert (an
         * existing key is replaced, a missing one is added).  A value
         * vector or list as long as the keys is assigned pairwise;
         * anything else is written to every key, as for vectors. */
        if (var->type == RAY_DICT) {
            bool many = ray_is_vec(idx) || idx->type == RAY_LIST;
            int64_t nkeys = many ? ray_len(idx) : 1;
            bool pairwise = many && (ray_is_vec(val) || val->type == RAY_LIST) &&
                            ray_len(val) == nkeys;
            /* One key into a dict held only by its binding (and the
             * wrapper's pin): written into the dict itself.  Copying it
             * made a loop of writes quadratic in the dict's size.  Decided
             * after the operands ran; never under shared counts. */
            if (!many && ray_is_atom(idx) && !ray_rc_sync &&
                ray_env_target_sole(target, var, 1)) {
                ray_t* err = ray_dict_upsert_sole(var, idx, val);
                ray_release(idx); ray_release(val);
                if (err) { ray_release(name_sym); return err; }
                /* A dotted leaf written where it lies needs no rebind. */
                ray_err_t bind_err = target->dotted ? RAY_OK
                                   : ray_env_target_set(target, var);
                if (bind_err != RAY_OK) {
                    ray_release(name_sym);
                    return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
                }
                return name_sym;
            }
            /* ray_dict_upsert consumes its dict and copies anything shared
             * before writing; the caller keeps its own reference to var. */
            ray_retain(var);
            ray_t* d = var;
            for (int64_t k = 0; k < nkeys; k++) {
                int ka = 0, va = 0;
                ray_t* key = many ? collection_elem(idx, k, &ka) : idx;
                /* Extraction errors are owned, even when the helper's
                 * allocated flag is zero. Transfer them, not a new type
                 * error; do not extract a value after a failed key. */
                if (!key || RAY_IS_ERR(key)) {
                    ray_release(d); ray_release(idx); ray_release(val); ray_release(name_sym);
                    return key ? key : ray_error("oom", NULL);
                }
                if (!ray_is_atom(key)) {
                    ray_t* err = ray_error("type", "alter set: dict key must be an atom, got %s", ray_type_name(key->type));
                    if (ka) ray_release(key);
                    ray_release(d); ray_release(idx); ray_release(val); ray_release(name_sym);
                    return err;
                }
                ray_t* v = pairwise ? collection_elem(val, k, &va) : val;
                if (!v || RAY_IS_ERR(v)) {
                    if (ka) ray_release(key);
                    ray_release(d); ray_release(idx); ray_release(val); ray_release(name_sym);
                    return v ? v : ray_error("oom", NULL);
                }
                ray_t* nd = ray_dict_upsert(d, key, v);
                if (ka) ray_release(key);
                if (va) ray_release(v);
                /* Upsert consumes d on every answer: the dict, or an owned
                 * error (a failed copy included). */
                if (!nd) nd = ray_error("oom", NULL);
                if (RAY_IS_ERR(nd)) { ray_release(idx); ray_release(val); ray_release(name_sym); return nd; }
                d = nd;
            }
            ray_release(idx); ray_release(val);
            ray_err_t bind_err = ray_env_target_set(target, d);
            ray_release(d);
            if (bind_err != RAY_OK) {
                ray_release(name_sym);
                return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
            }
            /* In-place amend returns the symbol, not the altered value. */
            return name_sym;
        }
        if (!ray_is_vec(var) && var->type != RAY_LIST) { int8_t vt = var->type; ray_release(idx); ray_release(val); ray_release(name_sym); return ray_error("type", "alter set: target must be a vector, list or dict, got %s", ray_type_name(vt)); }

        /* For LIST types, build a new list with replaced elements */
        if (var->type == RAY_LIST) {
            int64_t vlen = ray_len(var);
            ray_t** elems = (ray_t**)ray_data(var);
            /* A list held only by its binding (and the wrapper's pin) has
             * its cells replaced where they lie: building a new list made a
             * loop of writes quadratic in the list's length. */
            if (!ray_rc_sync && ray_env_target_sole(target, var, 1)) {
                if (!ray_int_key(idx) && !(ray_is_vec(idx) && ray_int_key_type(idx->type))) {
                    int8_t it = idx->type;
                    ray_release(idx); ray_release(val); ray_release(name_sym);
                    return ray_error("type", "alter set: index must be an integer atom or an integer vector, got %s", ray_type_name(it));
                }
                int64_t nidx = ray_is_atom(idx) ? 1 : idx->len;
                for (int64_t k = 0; k < nidx; k++) {
                    int64_t i = ray_is_atom(idx) ? as_i64(idx)
                              : read_col_i64(ray_data(idx), k, idx->type, idx->attrs);
                    if (i < 0 || i >= vlen) continue;
                    ray_retain(val);   /* before the cell's release, which may hold it */
                    ray_release(elems[i]);
                    elems[i] = val;
                }
                ray_release(idx); ray_release(val);
                ray_err_t bind_err = target->dotted ? RAY_OK
                                   : ray_env_target_set(target, var);
                if (bind_err != RAY_OK) {
                    ray_release(name_sym);
                    return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
                }
                return name_sym;
            }
            ray_t* new_list = ray_alloc(vlen * sizeof(ray_t*));
            if (!new_list) { ray_release(idx); ray_release(val); ray_release(name_sym); return ray_error("oom", NULL); }
            new_list->type = RAY_LIST;
            new_list->len = vlen;
            ray_t** out = (ray_t**)ray_data(new_list);
            for (int64_t i = 0; i < vlen; i++) { ray_retain(elems[i]); out[i] = elems[i]; }

            /* the key rule of `at` (ray_int_key): a float, boolean or
             * symbol index is a type error, not a position read from its
             * payload or a silent no-op (#1796) */
            if (!ray_int_key(idx) && !(ray_is_vec(idx) && ray_int_key_type(idx->type))) {
                int8_t it = idx->type;
                ray_release(new_list);
                ray_release(idx); ray_release(val); ray_release(name_sym);
                return ray_error("type", "alter set: index must be an integer atom or an integer vector, got %s", ray_type_name(it));
            }
            if (ray_is_atom(idx)) {
                int64_t i = as_i64(idx);
                if (i >= 0 && i < vlen) { ray_release(out[i]); ray_retain(val); out[i] = val; }
            } else if (ray_is_vec(idx)) {
                int64_t nidx = idx->len;
                for (int64_t k = 0; k < nidx; k++) {
                    /* an integer index vector (checked above), read in
                     * place: no box that could fail (#1854) */
                    int64_t i = read_col_i64(ray_data(idx), k, idx->type, idx->attrs);
                    if (i >= 0 && i < vlen) { ray_release(out[i]); ray_retain(val); out[i] = val; }
                }
            }
            ray_release(idx); ray_release(val);
            ray_err_t bind_err = ray_env_target_set(target, new_list);
            ray_release(new_list);
            if (bind_err != RAY_OK) {
                ray_release(name_sym);
                return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
            }
            /* In-place amend returns the symbol, not the altered value. */
            return name_sym;
        }

        /* The wrapper pins the original across argument evaluation. This
         * retain is the owning input consumed by ray_cow. The binding plus
         * these two refs (and a known compiled-slot mirror, if any) are not
         * aliases. Every other owner, including a slice's parent reference,
         * forces a copy. For dotted targets the entire dict/values chain
         * must also be private before any leaf is written. */
        ray_t* original_var = var;
        ray_retain(var);
        bool dotted = ray_sym_is_dotted(name_sym->i64);
        /* The wrapper's pin and this branch's retain are our two refs. */
        bool sole = ray_env_target_sole(target, var, 2);
        ray_t* cow_result = sole ? var : ray_cow(var);
        /* ray_cow returns NULL when ray_alloc_copy returned NULL (heap
         * exhaustion past RAY_HEAP_MAX_ORDER) and a RAY_ERROR pointer
         * when alloc_copy hit its own len-overflow guard.  Both leave
         * the input ref untouched, so the cleanup helper releases
         * `original_var` and either propagates the error pointer or
         * synthesizes an "oom" RAY_ERROR for the NULL case (test code
         * pins both branches). */
        if (!cow_result || RAY_IS_ERR(cow_result)) {
            return ray_alter_set_cow_fail(original_var, cow_result, idx, val, name_sym);
        }
        var = cow_result;
        /* Validate idx shape + (for the atom case) bounds BEFORE we
         * touch any state.  The accelerator-index drop below would
         * otherwise outlive a failed write. */
        bool idx_is_atom_num = ray_int_key(idx);
        bool idx_is_vec      = ray_is_vec(idx) && ray_int_key_type(idx->type);
        if (!idx_is_atom_num && !idx_is_vec) {
            int8_t it = idx->type;
            ray_release(var);
            ray_release(idx); ray_release(val); ray_release(name_sym);
            return ray_error("type", "alter set: index must be an integer atom or an integer vector, got %s", ray_type_name(it));
        }
        if (idx_is_atom_num) {
            int64_t i_check = as_i64(idx);
            if (i_check < 0 || i_check >= var->len) {
                int64_t vlen = var->len;   /* read before the release (#1886) */
                ray_release(var);
                ray_release(idx); ray_release(val); ray_release(name_sym);
                return ray_error("index", "alter: index %lld is out of range for length %lld", (long long)i_check, (long long)vlen);
            }
        }

        {
            bool pairwise = idx_is_vec && ray_is_vec(val) && val->len == idx->len;
            ray_t* terr = alter_set_check(var, val, pairwise, idx_is_vec ? idx->len : -1);
            if (terr) {
                ray_release(var);
                ray_release(idx); ray_release(val); ray_release(name_sym);
                return terr;
            }
        }

        /* Only a validated write invalidates the physical-order promise. */
        var->attrs &= (uint8_t)~RAY_ATTR_SORTED;

        /* alter's set path writes via store_typed_elem, which bypasses
         * ray_vec_set's mutation guard.  Now that we know the write
         * will reach the data array, drop any attached accelerator
         * index so it can't outlive the mutation. */
        if (var->attrs & RAY_ATTR_HAS_INDEX) {
            ray_t* drop_r = ray_index_drop(&var);
            if (RAY_IS_ERR(drop_r)) {
                ray_release(var);
                ray_release(idx); ray_release(val); ray_release(name_sym);
                return drop_r;
            }
        }

        if (idx_is_atom_num) {
            /* Single index — bounds already validated above. */
            int64_t i = as_i64(idx);
            ray_release(idx);
            ray_t* nv = alter_store_cell(var, i, val);
            if (RAY_IS_ERR(nv)) { ray_release(val); ray_release(name_sym); return nv; }
            var = nv;
        } else {
            /* Vector of indices — set each to val.
             * If val is a vector of same length, set pairwise.
             * If val is scalar or shorter, broadcast. */
            int64_t nidx = idx->len;
            int val_is_vec = ray_is_vec(val) && val->len == nidx;
            for (int64_t k = 0; k < nidx; k++) {
                /* an integer index vector (idx_is_vec), read in place: no
                 * box that could fail (#1854) */
                int64_t i = read_col_i64(ray_data(idx), k, idx->type, idx->attrs);
                if (i < 0 || i >= var->len) continue;
                ray_t* nv;
                if (val_is_vec) {
                    int va = 0;
                    ray_t* ve = collection_elem(val, k, &va);
                    if (va && (!ve || RAY_IS_ERR(ve))) {   /* never a cell stored from an error (#1854) */
                        ray_error_free(ve);                /* boxed here, owned here */
                        ray_release(var);                  /* owned here; alter_store_cell would consume it */
                        ray_release(idx); ray_release(val); ray_release(name_sym);
                        return ray_error("oom", NULL);
                    }
                    nv = alter_store_cell(var, i, ve);
                    if (va) ray_release(ve);
                } else {
                    nv = alter_store_cell(var, i, val);
                }
                if (RAY_IS_ERR(nv)) { ray_release(idx); ray_release(val); ray_release(name_sym); return nv; }
                var = nv;
            }
            ray_release(idx);
        }
        ray_release(val);
        /* A dotted leaf written in place is already where the chain points;
         * rebinding it would only copy each dict on the way up.  The index
         * drop above may still have copied it, and that copy must be bound. */
        ray_err_t bind_err = RAY_OK;
        if (!(dotted && sole && var == original_var))
            bind_err = ray_env_target_set(target, var);
        /* The retain-first at the top of the set path gave us an owning
         * ref to var; target_set retained its own for the binding, so
         * drop ours.  In-place amend returns the symbol, not the value. */
        ray_release(var);
        if (bind_err != RAY_OK) {
            ray_release(name_sym);
            return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
        }
        return name_sym;
    }
    if (olen == 6 && memcmp(oname, "concat", 6) == 0) {
        /* (alter 'v concat val) */
        ray_release(op_name);
        if (n < 3) { ray_release(name_sym); return ray_error("arity", "alter concat: expects 3 arguments (var, concat, val), got %lld", (long long)n); }
        ray_t* val = ray_eval(args[2]);
        if (ray_is_lazy(val)) val = ray_lazy_materialize(val);   /* the value it stands for */
        if (!val || RAY_IS_ERR(val)) { ray_release(name_sym); return val ? val : ray_error("type", "alter concat: value argument evaluated to null"); }
        /* A target held only by its binding (and the wrapper's pin) takes
         * the append in place; ray_append_sole answers holding the
         * reference retained here, so the wrapper's pin stays its own. */
        ray_t* new_vec = NULL;
        if (ray_env_target_sole(target, var, 1)) {
            ray_retain(var);
            new_vec = ray_append_sole(var, val, true);
            if (!new_vec || RAY_IS_ERR(new_vec)) ray_release(var);
        }
        bool in_place = new_vec == var;
        if (!new_vec) new_vec = ray_concat_fn(var, val);
        ray_release(val);
        if (!new_vec || RAY_IS_ERR(new_vec)) { ray_release(name_sym); return new_vec ? new_vec : ray_error("oom", NULL); }
        /* A dotted leaf written where it lies needs no rebind (as for set). */
        ray_err_t bind_err = in_place && target->dotted ? RAY_OK
                           : ray_env_target_set(target, new_vec);
        ray_release(new_vec);
        if (bind_err != RAY_OK) {
            ray_release(name_sym);
            return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
        }
        /* In-place amend returns the symbol, not the altered value. */
        return name_sym;
    }
    if (olen == 6 && memcmp(oname, "remove", 6) == 0) {
        /* (alter 'v remove idx) — remove element(s) at index/indices */
        ray_release(op_name);
        if (n < 3) { ray_release(name_sym); return ray_error("arity", "alter remove: expects 3 arguments (var, remove, idx), got %lld", (long long)n); }
        ray_t* idx = ray_eval(args[2]);
        if (ray_is_lazy(idx)) idx = ray_lazy_materialize(idx);   /* the value it stands for */
        if (!idx || RAY_IS_ERR(idx)) { ray_release(name_sym); return idx ? idx : ray_error("type", "alter remove: index argument evaluated to null"); }

        if (!var || var->type != RAY_LIST) {
            ray_release(idx); ray_release(name_sym);
            return ray_error("type", "alter remove: target must be a list, got %s", var ? ray_type_name(var->type) : "null");
        }

        int64_t vlen = ray_len(var);
        ray_t** elems = (ray_t**)ray_data(var);

        /* Build a set of indices to remove */
        int64_t remove_idx[256];
        int64_t nremove = 0;
        if (ray_int_key(idx)) {
            remove_idx[0] = as_i64(idx);
            nremove = 1;
        } else if (ray_is_vec(idx) && ray_int_key_type(idx->type)) {
            nremove = idx->len;
            if (nremove > 256) { ray_release(idx); ray_release(name_sym); return ray_error("limit", "alter: more than 256 indices to remove, got %lld", (long long)nremove); }
            for (int64_t i = 0; i < nremove; i++)   /* an integer index vector, read in place (#1854) */
                remove_idx[i] = read_col_i64(ray_data(idx), i, idx->type, idx->attrs);
        } else {
            int8_t it = idx->type;
            ray_release(idx); ray_release(name_sym);
            return ray_error("type", "alter remove: index must be an integer atom or an integer vector, got %s", ray_type_name(it));
        }
        ray_release(idx);

        /* Build new list without the removed indices.  Size it by the
         * distinct in-range indices, not by every index given: a repeated
         * index removes its position once, so subtracting per index made the
         * list too small (the copy then wrote past it) or even negative in
         * size (#3474).  Out-of-range and negative indices match no position. */
        int64_t new_len = vlen;
        for (int64_t k = 0; k < nremove; k++) {
            if (remove_idx[k] < 0 || remove_idx[k] >= vlen) continue;
            int seen = 0;
            for (int64_t p = 0; p < k; p++)
                if (remove_idx[p] == remove_idx[k]) { seen = 1; break; }
            if (!seen) new_len--;
        }

        ray_t* new_list = ray_alloc(new_len * sizeof(ray_t*));
        if (!new_list) { ray_release(name_sym); return ray_error("oom", NULL); }
        new_list->type = RAY_LIST;
        new_list->len = new_len;
        ray_t** out = (ray_t**)ray_data(new_list);
        int64_t j = 0;
        for (int64_t i = 0; i < vlen; i++) {
            int skip = 0;
            for (int64_t k = 0; k < nremove; k++)
                if (remove_idx[k] == i) { skip = 1; break; }
            if (!skip) {
                ray_retain(elems[i]);
                out[j++] = elems[i];
            }
        }
        ray_err_t bind_err = ray_env_target_set(target, new_list);
        ray_release(new_list);
        if (bind_err != RAY_OK) {
            ray_release(name_sym);
            return ray_error(ray_err_code_str(bind_err), "alter: cannot publish target");
        }
        /* In-place amend returns the symbol, not the altered value. */
        return name_sym;
    }
    ray_release(op_name);
    ray_release(name_sym);
    return ray_error("domain", "alter: unknown op, expected set, concat, or remove");
}

/* ══════════════════════════════════════════
 * del
 * ══════════════════════════════════════════ */

/* (del name) — delete variable from environment (special form, unevaluated arg) */
ray_t* ray_del_fn(ray_t** args, int64_t n) {
    /* Exactly one argument.  Surplus arguments used to be discarded, so
     * `(del trades 'col)` — which reads as dropping a table column — unbound
     * `trades` and silently ignored 'col.  Refuse rather than half-apply. */
    if (n != 1) return ray_error("arity", "del expects 1 argument, got %lld", (long long)n);
    ray_t* name = args[0];
    if (name->type != -RAY_SYM)
        return ray_error("type", "del expects a symbol, got %s", ray_type_name(name->type));
    /* Propagate ray_env_set's failure: silently ignoring the return
     * value would let `(del .sys.gc)` appear to succeed while leaving
     * the builtin intact — a confusing lie.  Emit a precise message
     * per error code rather than blaming every failure on the
     * reserved-namespace guard (OOM on dotted-path upsert, for
     * example, is not a reserve error). */
    ray_err_t err = ray_env_set(name->i64, NULL);
    if (err == RAY_OK) return ray_i64(0);
    const char* nm = ray_str_ptr(ray_sym_str(name->i64));
    if (err == RAY_ERR_RESERVED)
        return ray_error("reserve",
                         "cannot delete reserved binding '%s'", nm);
    return ray_error(ray_err_code_str(err),
                     "del '%s' failed", nm);
}

/* ══════════════════════════════════════════
 * row
 * ══════════════════════════════════════════ */

/* (row table idx) — extract a single row from a table as a dict */
ray_t* ray_row_fn(ray_t* tbl, ray_t* idx) {
    if (tbl->type != RAY_TABLE) return ray_error("type", "row expects a table, got %s", ray_type_name(tbl->type));
    if (!is_numeric(idx)) return ray_error("type", "row index must be a numeric atom, got %s", ray_type_name(idx->type));
    /* Delegate to at — it already handles table integer indexing */
    return ray_at_fn(tbl, idx);
}

/* ══════════════════════════════════════════
 * union-all
 * ══════════════════════════════════════════ */

/* (union-all t1 t2) — concatenate two tables row-wise (same schema) */
/* A table read with .db.parted.get keeps one segment per partition in each column and
 * has a virtual partition column: none of them can be concatenated as vectors. */
static bool table_is_parted(ray_t* t) {
    int64_t n = ray_table_ncols(t);
    for (int64_t c = 0; c < n; c++) {
        ray_t* col = ray_table_col_idx(t, c);
        if (col && !RAY_IS_ERR(col) && (RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON))
            return true;
    }
    return false;
}

/* A parted table (.db.parted.get) read into memory: one flat column per column of
 * t, the partition-key column written out once per row, as (at t c) answers it. */
static ray_t* table_materialise(ray_t* t) {
    int64_t n = ray_table_ncols(t);
    ray_t* out = ray_table_new(n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t c = 0; c < n; c++) {
        int64_t name_id = ray_table_col_name(t, c);
        ray_t* key = ray_sym(name_id);
        ray_t* col = ray_at_fn(t, key);
        ray_release(key);
        /* a compressed partition answers a lazy column: it is read here, once */
        if (col && !RAY_IS_ERR(col) && ray_is_lazy(col)) col = ray_lazy_materialize(col);
        if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : ray_error("oom", NULL); }
        out = ray_table_add_col(out, name_id, col);
        ray_release(col);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    }
    return out;
}

static ray_t* union_all_flat(ray_t* t1, ray_t* t2);

/* (union-all t1 t2): the rows of t1 then those of t2.  A parted table is read into
 * memory first, as a table of its own columns, and the result is a plain table. */
ray_t* ray_union_all_fn(ray_t* t1, ray_t* t2) {
    if (t1->type != RAY_TABLE)
        return ray_error("type", "union-all: first arg must be a table, got %s", ray_type_name(t1->type));
    if (t2->type != RAY_TABLE)
        return ray_error("type", "union-all: second arg must be a table, got %s", ray_type_name(t2->type));
    ray_t* m1 = NULL;
    ray_t* m2 = NULL;
    if (table_is_parted(t1)) {
        m1 = table_materialise(t1);
        if (!m1 || RAY_IS_ERR(m1)) return m1 ? m1 : ray_error("oom", NULL);
        t1 = m1;
    }
    if (table_is_parted(t2)) {
        m2 = table_materialise(t2);
        if (!m2 || RAY_IS_ERR(m2)) { if (m1) ray_release(m1); return m2 ? m2 : ray_error("oom", NULL); }
        t2 = m2;
    }
    ray_t* r = union_all_flat(t1, t2);
    if (m1) ray_release(m1);
    if (m2) ray_release(m2);
    return r;
}

static ray_t* union_all_flat(ray_t* t1, ray_t* t2) {
    int64_t ncols = ray_table_ncols(t1);
    if (ncols != ray_table_ncols(t2))
        return ray_error("type", "union-all: tables must have same number of columns, got %lld and %lld", (long long)ncols, (long long)ray_table_ncols(t2));

    /* Validate matching column names */
    for (int64_t c = 0; c < ncols; c++) {
        if (ray_table_col_name(t1, c) != ray_table_col_name(t2, c))
            return ray_error("type", "union-all: column names must match at column %lld", (long long)c);
    }

    ray_t* result = ray_table_new(ncols);
    if (!result || RAY_IS_ERR(result)) return result;

    for (int64_t c = 0; c < ncols; c++) {
        int64_t name_id = ray_table_col_name(t1, c);
        ray_t* col1 = ray_table_col_idx(t1, c);
        ray_t* col2 = ray_table_col_idx(t2, c);
        if ((col1 && RAY_IS_ERR(col1)) || (col2 && RAY_IS_ERR(col2))) {
            ray_t* e = (col1 && RAY_IS_ERR(col1)) ? col1 : col2;
            if (e == col1 && col2 && RAY_IS_ERR(col2)) ray_error_free(col2);
            ray_release(result);
            return e;
        }

        if (!col1 || !col2) {
            ray_release(result);
            return ray_error("domain", "union-all: missing column at index %lld", (long long)c);
        }

        ray_t* combined = ray_vec_concat(col1, col2);
        if (!combined || RAY_IS_ERR(combined)) {
            ray_release(result);
            return combined ? combined : ray_error("oom", NULL);
        }

        result = ray_table_add_col(result, name_id, combined);
        ray_release(combined);
        if (!result || RAY_IS_ERR(result)) return result;
    }

    return result;
}

/* ══════════════════════════════════════════
 * table-distinct
 * ══════════════════════════════════════════ */

/* (table-distinct t) — remove duplicate rows via DAG group-by */
ray_t* ray_table_distinct_fn(ray_t* tbl) {
    if (tbl->type != RAY_TABLE)
        return ray_error("type", "table-distinct expects a table, got %s", ray_type_name(tbl->type));

    int64_t ncols = ray_table_ncols(tbl);
    if (ncols == 0) { ray_retain(tbl); return tbl; }

    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return ray_error("oom", NULL);

    /* Exact-size carve (cut-3): ray_distinct's n_keys parameter is uint32_t
     * (already widened, so ncols itself is the only limit), and v2's 0-agg
     * GROUP now serves this shape at any width (agg_v2_can_handle no longer
     * declines n_aggs == 0 — see agg_engine.c) — the old fixed keys[255] plus
     * its ncols > 255 range error retire with it. */
    ray_t* keys_hdr;
    ray_op_t** keys = (ray_op_t**)scratch_alloc(&keys_hdr, (size_t)ncols * sizeof(ray_op_t*));
    if (!keys) { ray_graph_free(g); return ray_error("oom", NULL); }

    for (int64_t c = 0; c < ncols; c++) {
        int64_t name_id = ray_table_col_name(tbl, c);
        ray_t* name_str = ray_sym_str(name_id);
        if (!name_str) { scratch_free(keys_hdr); ray_graph_free(g); return ray_error("domain", "table-distinct: column name symbol not found at index %lld", (long long)c); }
        keys[c] = ray_scan(g, ray_str_ptr(name_str));
        if (!keys[c]) { scratch_free(keys_hdr); return ray_graph_free_err(g, "oom", NULL); }
    }

    ray_op_t* root = ray_distinct(g, keys, (uint32_t)ncols);
    scratch_free(keys_hdr);
    if (!root) return ray_graph_free_err(g, "oom", NULL);

    ray_t* result = ray_execute(g, root);
    ray_graph_free(g);
    return result;
}

/* ══════════════════════════════════════════
 * unify
 * ══════════════════════════════════════════ */

/* (unify a b) — return a 2-element list holding a and b.  Same-type inputs and
 * atoms are wrapped as-is; different vector types are wrapped WITHOUT coercion
 * to a common type (callers that need a shared type convert the operands
 * themselves).  See test/rfl/table/tblop.rfl for the covered branches. */
ray_t* ray_unify_fn(ray_t* a, ray_t* b) {
    /* Build a 2-element list containing both values */
    ray_t* result = ray_list_new(2);
    if (RAY_IS_ERR(result)) return result;

    if (a->type == b->type || ray_is_atom(a) || ray_is_atom(b)) {
        /* Same type or atoms: return as-is */
        ray_retain(a); ray_retain(b);
        result = ray_list_append_take(result, a); ray_release(a);
        result = ray_list_append_take(result, b); ray_release(b);
        return result;
    }

    /* Different vector types: wrapped as-is, no coercion to a common type. */
    ray_retain(a); ray_retain(b);
    result = ray_list_append_take(result, a); ray_release(a);
    result = ray_list_append_take(result, b); ray_release(b);
    return result;
}
