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

#include "ops/internal.h"
#include "table/domain.h"   /* sym-domain resolution (Phase 2) */
#include "ops/glob.h"
#include "ops/rowsel.h"
#include "core/pool.h"
#include "ops/hash.h"      /* ray_hash_bytes: the batch intern of substr results */
#include "lang/format.h"   /* ray_type_name (error context) */
#include "lang/env.h"
#include "lang/internal.h" /* ray_like_fn (list-of-strings delegate) */
#include "store/colrange.h"  /* a scanned column bound without decoding (#1645) */
#include "store/enccol.h"
#include "store/encfmt.h"
#include "core/termesc.h"   /* ray_esc_fprintf: RAY_SYM_TRACE of a batch */

/* ============================================================================
 * OP_LIKE: glob pattern matching on STR / SYM columns.  See ops/glob.[ch].
 * Syntax: * (any), ? (one char), [abc] / [a-z] / [!abc] (character class).
 * ============================================================================ */

/* Parallelism crossover thresholds.  Below these row counts the
 * pool dispatch + per-task setup cost outweighs the parallel speedup.
 * Determined empirically against wide analytical workloads.  STR
 * scans set their threshold higher because the pattern is matched
 * per row (no dict-shared prefix); SYM is per-dict-entry so the work
 * scales with cardinality, not row count, and parallelises well at
 * lower row counts. */
#define LIKE_PAR_MIN_ROWS_STR  200000
#define LIKE_PAR_MIN_ROWS_SYM  100000
/* The dictionary sweep's rows: fewer name at most as many entries, which
 * cost no more read in row order, so the residency probe is not paid. */
#define LIKE_SWEEP_MIN_ROWS    65536

/* SYM-LIKE row worker: one pass over the rows.  lut[sid] is 0 while the
 * symbol is unresolved, 1 for "no match", 2 for "match".  A worker that
 * meets an unresolved sid runs the matcher and publishes the answer, so the
 * pattern runs once per distinct symbol the rows actually name — no seen
 * pass, no sweep of the dictionary (which is the whole runtime symbol table,
 * usually far larger than the column's vocabulary).  Two workers may resolve
 * the same sid at the same moment: they store the same value, the stores
 * are relaxed atomics, and the duplicate work is bounded by the worker
 * count.  Serially this is the two-load-one-store loop the direct builtin
 * always ran; the fused predicate (fused_pred.c) keeps its LUT the same way.
 * Width-specialised on the SYM dictionary width. */
typedef struct {
    const void* base;
    uint8_t*    dst;
    uint8_t*    lut;                        /* [dict_n], zeroed: 0 unresolved, 1 no, 2 yes */
    uint64_t    dict_n;
    int         sym_w;
    ray_t**     sym_strings;                /* runtime-domain snapshot, or NULL */
    /* sym_strings == NULL ⇒ FILE-domain column: resolve each sid through
     * `dom`; when pinned, `raw` reads the file prefix straight from the
     * mapping (no atom materialisation, no lock). */
    struct ray_sym_domain_s*   dom;
    ray_sym_domain_raw_t       raw;
    bool                       raw_ok;
    const ray_glob_compiled_t* pc;
    bool                       use_simple;
    const char*                pat_str;
    size_t                     pat_len;
    /* What an unknown symbol answers — an id past the dictionary, or one
     * with no string — is the pattern matched against "", as for an atom
     * whose string cannot be resolved. */
    uint8_t                    empty_match;
    /* Optional rowsel — when non-NULL, rows filtered out earlier are left
     * untouched (rowsel_refine reads pred[r] for surviving rows only). */
    const uint8_t*  sel_flg;
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    uint32_t        sel_n_segs;
    /* Dictionary sweep, pass 1: the rows only mark the codes they name
     * (lut 0 -> 3) and resolve nothing; see like_sweep_fn. */
    bool            mark;
    /* Dictionary sweep, pass 2: walk the dictionary from its end. */
    bool            sweep_rev;
} like_rows_ctx_t;

static inline uint8_t like_rows_resolve(const like_rows_ctx_t* x, uint64_t sid) {
    uint8_t st = __atomic_load_n(&x->lut[sid], __ATOMIC_RELAXED);
    if (x->mark) {
        /* only the file's entries are swept; one appended past them stays
         * unresolved and is resolved in the row pass */
        if (!st && (int64_t)sid < x->raw.count)
            __atomic_store_n(&x->lut[sid], (uint8_t)3, __ATOMIC_RELAXED);
        return 0;
    }
    if (st) return (uint8_t)(st - 1);
    const char* sp = NULL;
    size_t sl = 0;
    if (x->raw_ok && (int64_t)sid < x->raw.count) {
        sp = ray_sym_domain_raw_str(&x->raw, (int64_t)sid, &sl);
    } else {
        ray_t* str = x->sym_strings ? x->sym_strings[sid]
                                    : ray_sym_domain_str(x->dom, (int64_t)sid);
        if (str) { sp = ray_str_ptr(str); sl = ray_str_len(str); }
    }
    uint8_t m = x->empty_match;
    if (sp)
        m = (x->use_simple ? ray_glob_match_compiled(x->pc, sp, sl)
                           : ray_glob_match(sp, sl, x->pat_str, x->pat_len)) ? 1 : 0;
    __atomic_store_n(&x->lut[sid], (uint8_t)(m + 1), __ATOMIC_RELAXED);
    return m;
}

#define LIKE_ROW(LOAD) do {                                            \
        uint64_t sid = (uint64_t)(LOAD);                                \
        dst[r] = (sid < dict_n) ? like_rows_resolve(x, sid) : x->empty_match; \
    } while (0)
#define LIKE_ROW_W(W) do {                                               \
        if ((W) == RAY_SYM_W8)       LIKE_ROW(((const uint8_t*)x->base)[r]);  \
        else if ((W) == RAY_SYM_W16) LIKE_ROW(((const uint16_t*)x->base)[r]); \
        else if ((W) == RAY_SYM_W32) LIKE_ROW(((const uint32_t*)x->base)[r]); \
        else                         LIKE_ROW(((const int64_t*)x->base)[r]);  \
    } while (0)

static void like_rows_fn(void* vctx, uint32_t worker_id,
                         int64_t start, int64_t end) {
    (void)worker_id;
    like_rows_ctx_t* x = (like_rows_ctx_t*)vctx;
    uint8_t* dst = x->dst;
    const uint64_t dict_n = x->dict_n;
    const int sym_w = x->sym_w;

    if (x->sel_flg) {
        const uint8_t*  flg  = x->sel_flg;
        const uint32_t* offs = x->sel_offs;
        const uint16_t* lidx = x->sel_idx;
        uint32_t seg_lo = (uint32_t)(start / RAY_MORSEL_ELEMS);
        uint32_t seg_hi = (uint32_t)((end + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS);
        if (seg_hi > x->sel_n_segs) seg_hi = x->sel_n_segs;
        for (uint32_t seg = seg_lo; seg < seg_hi; seg++) {
            int64_t s_lo = (int64_t)seg * RAY_MORSEL_ELEMS;
            int64_t s_hi = s_lo + RAY_MORSEL_ELEMS;
            if (s_lo < start) s_lo = start;
            if (s_hi > end)   s_hi = end;
            uint8_t f = flg[seg];
            if (f == RAY_SEL_NONE) continue;
            if (f == RAY_SEL_ALL) {
                for (int64_t r = s_lo; r < s_hi; r++) LIKE_ROW_W(sym_w);
                continue;
            }
            uint8_t in_seg[RAY_MORSEL_ELEMS / 8] = {0};
            uint32_t off = offs[seg];
            uint32_t cnt = offs[seg + 1] - off;
            for (uint32_t i = 0; i < cnt; i++) {
                uint16_t loc = lidx[off + i];
                in_seg[loc >> 3] |= (uint8_t)(1u << (loc & 7));
            }
            int64_t base = (int64_t)seg * RAY_MORSEL_ELEMS;
            for (int64_t r = s_lo; r < s_hi; r++) {
                uint16_t loc = (uint16_t)(r - base);
                if (!(in_seg[loc >> 3] & (1u << (loc & 7)))) continue;
                LIKE_ROW_W(sym_w);
            }
        }
        return;
    }

    switch (sym_w) {
    case RAY_SYM_W8: {
        const uint8_t* d = (const uint8_t*)x->base;
        for (int64_t r = start; r < end; r++) LIKE_ROW(d[r]);
        break;
    }
    case RAY_SYM_W16: {
        const uint16_t* d = (const uint16_t*)x->base;
        for (int64_t r = start; r < end; r++) LIKE_ROW(d[r]);
        break;
    }
    case RAY_SYM_W32: {
        const uint32_t* d = (const uint32_t*)x->base;
        for (int64_t r = start; r < end; r++) LIKE_ROW(d[r]);
        break;
    }
    case RAY_SYM_W64:
    default: {
        const int64_t* d = (const int64_t*)x->base;
        for (int64_t r = start; r < end; r++) LIKE_ROW(d[r]);
        break;
    }
    }
}
#undef LIKE_ROW_W
#undef LIKE_ROW

/* Dictionary sweep, pass 2 (FILE domain, pinned raw view): resolves every
 * code pass 1 marked, in ascending code order.  The codes of a task are a
 * contiguous run of the symfile, so the kernel reads it ahead (MADV_WILLNEED
 * for the run) instead of faulting it in row order, and a page is read once
 * however many rows name its strings.  [start, end) is a code range. */
static void like_sweep_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    like_rows_ctx_t* x = (like_rows_ctx_t*)vctx;
    uint8_t* lut = x->lut;
    if (end > (int64_t)x->dict_n) end = (int64_t)x->dict_n;
    if (x->sweep_rev) {   /* the task ranges tile [0, dict_n); mirror them */
        int64_t lo = (int64_t)x->dict_n - end, hi = (int64_t)x->dict_n - start;
        start = lo; end = hi;
    }
    if (end > x->raw.count) end = x->raw.count;
    if (start >= end) return;
    /* Marked codes, estimated from every 16th: the run is asked for ahead
     * when they are dense enough that most of its pages are read anyway.
     * The last block has no next offset; its tail is left to read-ahead. */
    int64_t need = 0;
    for (int64_t i = start; i < end; i += 16) need += (lut[i] == 3);
    need *= 16;
    int64_t kl = start / RAY_SYM_INDEX_STRIDE;
    int64_t kh = (end - 1) / RAY_SYM_INDEX_STRIDE + 1;
    if (need * 32 >= end - start && x->raw.ib && kh * RAY_SYM_INDEX_STRIDE < x->raw.count)
        ray_vm_advise_willneed((void*)(x->raw.map + x->raw.ib[kl].off),
                               (size_t)(x->raw.ib[kh].off - x->raw.ib[kl].off));
    for (int64_t sid = start; sid < end; sid++) {
        if (lut[sid] != 3) continue;
        size_t sl = 0;
        const char* sp = ray_sym_domain_raw_str(&x->raw, sid, &sl);
        uint8_t m = x->empty_match;
        if (sp)
            m = (x->use_simple ? ray_glob_match_compiled(x->pc, sp, sl)
                               : ray_glob_match(sp, sl, x->pat_str, x->pat_len)) ? 1 : 0;
        lut[sid] = (uint8_t)(m + 1);
    }
}

/* Worker for the RAY_STR-LIKE parallel path.  Each task scans its
 * row range against the (pre-compiled) glob pattern; rows are
 * independent so no synchronisation needed. */
typedef struct {
    const ray_str_t*           elems;
    const char*                pool_data;
    uint8_t*                   dst;
    const ray_glob_compiled_t* pc;
    bool                       use_simple;
    const char*                pat_str;
    size_t                     pat_len;
} str_like_par_ctx_t;

static void str_like_par_fn(void* vctx, uint32_t worker_id,
                            int64_t start, int64_t end) {
    (void)worker_id;
    str_like_par_ctx_t* x = (str_like_par_ctx_t*)vctx;
    for (int64_t i = start; i < end; i++) {
        const char* sp = ray_str_t_ptr(&x->elems[i], x->pool_data);
        size_t sl = x->elems[i].len;
        x->dst[i] = (x->use_simple
                     ? ray_glob_match_compiled(x->pc, sp, sl)
                     : ray_glob_match(sp, sl, x->pat_str, x->pat_len)) ? 1 : 0;
    }
}

static int64_t parted_row_count(ray_t* input) {
    ray_t** segs = (ray_t**)ray_data(input);
    int64_t total = 0;
    for (int64_t s = 0; s < input->len; s++)
        if (segs[s]) total += segs[s]->len;
    return total;
}

/* False when a cancel skipped a task: its rows' booleans are unwritten
 * (#2210).  So for exec_like_parted_sym. */
static bool exec_like_parted_str(ray_t* input, uint8_t* dst,
                                 const ray_glob_compiled_t* pc,
                                 bool use_simple,
                                 const char* pat_str, size_t pat_len) {
    ray_t** segs = (ray_t**)ray_data(input);
    ray_pool_t* pool = ray_pool_get();
    uint64_t skips = ray_pool_skips(pool);
    int64_t out_off = 0;

    for (int64_t s = 0; s < input->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int64_t seg_len = seg->len;
        const ray_str_t* elems;
        const char* pool_data;
        str_resolve(seg, &elems, &pool_data);

        str_like_par_ctx_t lctx = {
            .elems      = elems,
            .pool_data  = pool_data,
            .dst        = dst + out_off,
            .pc         = pc,
            .use_simple = use_simple,
            .pat_str    = pat_str,
            .pat_len    = pat_len,
        };
        if (ray_pool_par_dispatch_ok(pool, seg_len, LIKE_PAR_MIN_ROWS_STR)) {
            ray_pool_dispatch(pool, str_like_par_fn, &lctx, seg_len);
        } else {
            str_like_par_fn(&lctx, 0, 0, seg_len);
        }
        out_off += seg_len;
    }
    return !ray_pool_skipped(pool, skips);
}

static bool exec_like_parted_sym(ray_t* input, uint8_t* dst,
                                 const ray_glob_compiled_t* pc,
                                 bool use_simple,
                                 const char* pat_str, size_t pat_len,
                                 uint8_t empty_match, int64_t total_len) {
    ray_t** segs = (ray_t**)ray_data(input);
    /* Cell ids are positions in the COLUMN's domain (sym-domain
     * Phase 2).  All partitions of a parted SYM column share ONE
     * domain by construction (the root symfile) — take it from the
     * first SYM segment.  Runtime domain: borrow the global string
     * snapshot (lock-free per sid).  FILE domain: size the LUT by the
     * domain's count and resolve via ray_sym_domain_str (fused_group
     * precedent).  Pre-flip this is always the runtime branch. */
    struct ray_sym_domain_s* dom = NULL;
    for (int64_t s = 0; s < input->len; s++)
        if (segs[s] && segs[s]->type == RAY_SYM) {
            dom = ray_sym_vec_domain(segs[s]);
            break;
        }
    ray_t** sym_strings = NULL;
    uint32_t dict_n = 0;
    if (!dom || dom == ray_sym_runtime_domain()) {
        dom = NULL;
        ray_sym_strings_borrow(&sym_strings, &dict_n);
    } else {
        int64_t dn = ray_sym_domain_count(dom);
        dict_n = (dn > 0 && dn <= (int64_t)UINT32_MAX) ? (uint32_t)dn : 0;
    }
    ray_t* lut_hdr = NULL;
    uint8_t* lut = dict_n > 0 ? (uint8_t*)scratch_calloc(&lut_hdr, (size_t)dict_n) : NULL;

    ray_pool_t* pool = ray_pool_get();
    uint64_t skips = ray_pool_skips(pool);
    if (lut) {
        /* One LUT for every segment: the partitions share the domain, so a
         * symbol resolved in one segment is known in the next. */
        ray_sym_domain_raw_t raw;
        bool raw_ok = dom ? ray_sym_domain_raw_pin(dom, &raw) : false;
        if (raw_ok) {
            int64_t rows = 0;
            for (int64_t s = 0; s < input->len; s++) if (segs[s]) rows += segs[s]->len;
            ray_sym_domain_raw_want(&raw, rows);
        }
        int64_t out_off = 0;
        for (int64_t s = 0; s < input->len; s++) {
            ray_t* seg = segs[s];
            if (!seg) continue;
            int64_t seg_len = seg->len;
            like_rows_ctx_t rctx = {
                .base = ray_data(seg), .dst = dst + out_off, .lut = lut,
                .dict_n = (uint64_t)dict_n,
                .sym_w = (int)(seg->attrs & RAY_SYM_W_MASK),
                .sym_strings = sym_strings, .dom = dom, .raw = raw, .raw_ok = raw_ok,
                .pc = pc, .use_simple = use_simple,
                .pat_str = pat_str, .pat_len = pat_len,
                .empty_match = empty_match,
            };
            if (ray_pool_par_dispatch_ok(pool, seg_len, LIKE_PAR_MIN_ROWS_SYM)) {
                ray_pool_dispatch(pool, like_rows_fn, &rctx, seg_len);
            } else {
                like_rows_fn(&rctx, 0, 0, seg_len);
            }
            out_off += seg_len;
        }
        if (raw_ok) ray_sym_domain_raw_unpin(dom);
        scratch_free(lut_hdr);
        return !ray_pool_skipped(pool, skips);
    }

    if (lut_hdr) scratch_free(lut_hdr);

    int64_t out_off = 0;
    for (int64_t s = 0; s < input->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        const void* base = ray_data(seg);
        for (int64_t i = 0; i < seg->len; i++) {
            int64_t sym_id = ray_read_sym(base, i, seg->type, seg->attrs);
            ray_t* str = dom ? ray_sym_domain_str(dom, sym_id)
                       : (sym_strings && (uint64_t)sym_id < (uint64_t)dict_n)
                       ? sym_strings[sym_id] : NULL;
            if (!str) { dst[out_off + i] = empty_match; continue; }
            const char* sp = ray_str_ptr(str);
            size_t sl = ray_str_len(str);
            dst[out_off + i] = (use_simple
                                ? ray_glob_match_compiled(pc, sp, sl)
                                : ray_glob_match(sp, sl, pat_str, pat_len))
                               ? 1 : 0;
        }
        out_off += seg->len;
    }
    if (out_off < total_len)
        memset(dst + out_off, 0, (size_t)(total_len - out_off));
    return true;
}

static ray_t* exec_like_input(ray_graph_t* g, ray_op_t* input_op) {
    if (!input_op || input_op->opcode != OP_SCAN)
        return exec_node(g, input_op);

    ray_op_ext_t* ext = find_ext(g, input_op->id);
    if (!ext) return exec_node(g, input_op);

    uint16_t stored_table_id = 0;
    memcpy(&stored_table_id, ext->base.pad, sizeof(uint16_t));
    ray_t* scan_tbl = NULL;
    if (stored_table_id > 0 && g->tables && (stored_table_id - 1) < g->n_tables)
        scan_tbl = g->tables[stored_table_id - 1];
    else
        scan_tbl = g->table;
    if (!scan_tbl) return exec_node(g, input_op);

    ray_col_meta_t cm;
    if (!ray_table_col_meta(scan_tbl, ext->sym, &cm) || !RAY_IS_PARTED(cm.type))
        return exec_node(g, input_op);
    ray_t* col = ray_table_col(scan_tbl, ext->sym);
    if (col && RAY_IS_ERR(col)) return col;
    if (!col) return exec_node(g, input_op);
    {
        int8_t base = (int8_t)RAY_PARTED_BASETYPE(cm.type);
        if (base == RAY_STR || RAY_IS_SYM(base)) {
            ray_retain(col);
            return col;
        }
    }
    return exec_node(g, input_op);
}

/* A text cursor over a STR or SYM vector, flat or parted (a parted one's
 * missing segments hold no rows), or a STR/SYM atom repeated: row by row,
 * the text of each cell (a SYM cell through its vector's domain). */
typedef struct {
    ray_t*  atom;                /* a STR or SYM atom, the same text every row */
    ray_t*  held;                /* a SYM atom's text, owned */
    ray_t** segs;                /* the vectors: one, or a parted column's segments */
    int64_t n_segs, seg, row;
    const ray_str_t* elems;      /* the current STR segment */
    const char* pool;
} like_text_cur_t;

static bool like_text_kind(ray_t* v, bool atom_ok) {
    if (!v) return false;
    if (v->type == -RAY_STR || v->type == -RAY_SYM) return atom_ok;
    int8_t t = RAY_IS_PARTED(v->type) ? (int8_t)RAY_PARTED_BASETYPE(v->type) : v->type;
    return t == RAY_STR || RAY_IS_SYM(t);
}

static int64_t like_text_rows(ray_t* v) {
    if (v->type < 0) return -1;
    return RAY_IS_PARTED(v->type) ? parted_row_count(v) : v->len;
}

static void like_text_open(like_text_cur_t* c, ray_t** one) {
    ray_t* v = *one;
    memset(c, 0, sizeof *c);
    if (v->type < 0) { c->atom = v; return; }
    if (RAY_IS_PARTED(v->type)) { c->segs = (ray_t**)ray_data(v); c->n_segs = v->len; }
    else { c->segs = one; c->n_segs = 1; }
}

static void like_text_close(like_text_cur_t* c) {
    if (c->held) ray_release(c->held);
    c->held = NULL;
}

/* The text of the next row; false past the last. */
static bool like_text_next(like_text_cur_t* c, const char** sp, size_t* sl) {
    if (c->atom) {
        if (c->atom->type == -RAY_SYM) {
            if (!c->held) c->held = ray_sym_str(c->atom->i64);   /* released by like_text_close */
            *sp = c->held ? ray_str_ptr(c->held) : ""; *sl = c->held ? ray_str_len(c->held) : 0;
        } else {
            *sp = ray_str_ptr(c->atom); *sl = ray_str_len(c->atom);
        }
        return true;
    }
    while (c->seg < c->n_segs && (!c->segs[c->seg] || c->row >= c->segs[c->seg]->len)) {
        c->seg++; c->row = 0; c->elems = NULL;
    }
    if (c->seg >= c->n_segs) return false;
    ray_t* seg = c->segs[c->seg];
    if (seg->type == RAY_STR) {
        if (!c->elems) str_resolve(seg, &c->elems, &c->pool);
        *sp = ray_str_t_ptr(&c->elems[c->row], c->pool);
        *sl = c->elems[c->row].len;
    } else {
        ray_t* t = ray_sym_vec_cell(seg, c->row);              /* borrowed */
        *sp = t ? ray_str_ptr(t) : ""; *sl = t ? ray_str_len(t) : 0;
    }
    c->row++;
    return true;
}

/* (like x p) with p a STR vector (a column): row i of x matched against
 * pattern i, x a STR or SYM vector of as many rows (flat or parted) or a
 * STR/SYM atom matched against every pattern (#1615).  `ci`: ilike.
 * Borrows both; returns an owned BOOL vector or an error. */
ray_t* ray_like_rows(ray_t* x, ray_t* pat, bool ci) {
    const char* fn = ci ? "ilike" : "like";
    if (!like_text_kind(x, true))
        return ray_error("type", "%s: expected a string or symbol, or a vector of them, got %s",
                         fn, ray_type_name(x->type));
    int64_t n = like_text_rows(pat);
    int64_t xn = like_text_rows(x);
    if (xn >= 0 && xn != n)
        return ray_error("length", "%s: %lld values against %lld patterns", fn, (long long)xn, (long long)n);
    ray_t* out = ray_vec_new(RAY_BOOL, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    uint8_t* dst = (uint8_t*)ray_data(out);
    like_text_cur_t cx, cp;
    ray_t* xs[1] = { x };
    ray_t* ps[1] = { pat };
    like_text_open(&cx, xs);
    like_text_open(&cp, ps);
    for (int64_t i = 0; i < n; i++) {
        const char *s = "", *p = "";
        size_t sl = 0, pl = 0;
        if (!like_text_next(&cx, &s, &sl) || !like_text_next(&cp, &p, &pl)) {
            like_text_close(&cx);
            ray_release(out);
            return ray_error("length", "%s: the values and the patterns have different lengths", fn);
        }
        dst[i] = (ci ? ray_glob_match_ci(s, sl, p, pl) : ray_glob_match(s, sl, p, pl)) ? 1 : 0;
    }
    like_text_close(&cx);
    return out;
}

/* Is `pat` a pattern column: a STR vector, flat or parted? */
bool ray_like_pat_rows(ray_t* pat) {
    if (!pat || pat->type < 0) return false;
    int8_t t = RAY_IS_PARTED(pat->type) ? (int8_t)RAY_PARTED_BASETYPE(pat->type) : pat->type;
    return t == RAY_STR;
}

/* LIKE over a whole STR / SYM column (flat or parted): the parallel kernel
 * shared by the DAG executor (exec_like) and the direct builtin (ray_like_fn),
 * so `(like col pat)` and `where: (like col pat)` run the same code — one
 * pattern resolve per distinct symbol, the row passes spread over the worker
 * pool.  `selection` is the executor's rowsel, or NULL for every row.
 * `pat_v` is a string atom (both callers check it; a string column takes
 * ray_like_rows, #1615).
 * Borrows `input` and `pat_v`; returns an owned BOOL vector. */
ray_t* ray_like_vec(ray_t* input, ray_t* pat_v, ray_t* selection) {
    int8_t in_type = input->type;
    bool in_parted = RAY_IS_PARTED(in_type);
    int8_t base_type = in_parted ? (int8_t)RAY_PARTED_BASETYPE(in_type) : in_type;
    /* a pass below that dispatches: its pool and the tasks skipped before
     * it, and whether every task of a parted pass ran (#2210) */
    ray_pool_t* dpool = NULL;
    uint64_t skips = 0;
    bool all = true;

    /* Get pattern string */
    const char* pat_str = ray_str_ptr(pat_v);
    size_t pat_len = ray_str_len(pat_v);

    /* Pre-compile pattern into the simple-shape form when possible — the
     * substring/prefix/suffix branches drive memmem/memcmp directly,
     * roughly an order of magnitude faster than the iterative matcher
     * for the very common `*literal*` shape. */
    ray_glob_compiled_t pc = ray_glob_compile(pat_str, pat_len);
    bool use_simple = pc.shape != RAY_GLOB_SHAPE_NONE;
    uint8_t empty_match = (use_simple ? ray_glob_match_compiled(&pc, "", 0)
                                      : ray_glob_match("", 0, pat_str, pat_len)) ? 1 : 0;

    int64_t len = in_parted ? parted_row_count(input) : input->len;
    ray_t* result = ray_vec_new(RAY_BOOL, len);
    if (!result || RAY_IS_ERR(result)) return result;   /* input/pat_v are borrowed */
    result->len = len;
    uint8_t* dst = (uint8_t*)ray_data(result);

    if (in_parted && base_type == RAY_STR) {
        all = exec_like_parted_str(input, dst, &pc, use_simple, pat_str, pat_len);
    } else if (in_parted && RAY_IS_SYM(base_type)) {
        all = exec_like_parted_sym(input, dst, &pc, use_simple, pat_str, pat_len, empty_match, len);
    } else if (in_type == RAY_STR) {
        /* Parallel substring/glob match over RAY_STR.  Wide text scans
         * over URL/title-like columns are memory-bandwidth bound; the
         * worker pool gives a 5-10× speedup
         * since glob_match is independent per row. */
        const ray_str_t* elems; const char* pool_data;
        str_resolve(input, &elems, &pool_data);

        str_like_par_ctx_t lctx = {
            .elems      = elems,
            .pool_data  = pool_data,
            .dst        = dst,
            .pc         = &pc,
            .use_simple = use_simple,
            .pat_str    = pat_str,
            .pat_len    = pat_len,
        };
        ray_pool_t* str_pool = ray_pool_get();
        if (ray_pool_par_dispatch_ok(str_pool, len, LIKE_PAR_MIN_ROWS_STR)) {
            dpool = str_pool; skips = ray_pool_skips(str_pool);
            ray_pool_dispatch(str_pool, str_like_par_fn, &lctx, len);
        } else {
            str_like_par_fn(&lctx, 0, 0, len);
        }
    } else if (RAY_IS_SYM(in_type)) {
        /* Dictionary-cached path: the pattern runs once per distinct symbol
         * the rows name, in the same parallel pass that writes the rows
         * (like_rows_fn).  Cell ids are positions in the COLUMN's domain.
         * Runtime domain: borrow the global string snapshot (lock-free per
         * sid).  FILE domain: LUT sized by the domain's count, strings from
         * the pinned mapping. */
        const void* base = ray_data(input);
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(input);
        ray_t** sym_strings = NULL;
        uint32_t dict_n = 0;
        if (dom == ray_sym_runtime_domain()) {
            dom = NULL;
            ray_sym_strings_borrow(&sym_strings, &dict_n);
        } else {
            int64_t dn = ray_sym_domain_count(dom);
            dict_n = (dn > 0 && dn <= (int64_t)UINT32_MAX) ? (uint32_t)dn : 0;
        }
        ray_t* lut_hdr = NULL;
        uint8_t* lut = dict_n > 0 ? (uint8_t*)scratch_calloc(&lut_hdr, (size_t)dict_n) : NULL;
        if (lut) {
            like_rows_ctx_t rctx = {
                .base = base, .dst = dst, .lut = lut, .dict_n = (uint64_t)dict_n,
                .sym_w = (int)(input->attrs & RAY_SYM_W_MASK),
                .sym_strings = sym_strings, .dom = dom,
                .pc = &pc, .use_simple = use_simple,
                .pat_str = pat_str, .pat_len = pat_len,
                .empty_match = empty_match,
            };
            if (selection) {
                ray_rowsel_t* sm = ray_rowsel_meta(selection);
                rctx.sel_flg    = ray_rowsel_flags(selection);
                rctx.sel_offs   = ray_rowsel_offsets(selection);
                rctx.sel_idx    = ray_rowsel_idx(selection);
                rctx.sel_n_segs = sm->n_segs;
            }
            int64_t work = len;
            if (selection) work = ray_rowsel_meta(selection)->total_pass;
            rctx.raw_ok = dom ? ray_sym_domain_raw_pin(dom, &rctx.raw) : false;
            ray_pool_t* pool = ray_pool_get();
            bool par = ray_pool_par_dispatch_ok(pool, len, LIKE_PAR_MIN_ROWS_SYM);
            if (par) { dpool = pool; skips = ray_pool_skips(pool); }
            /* A big FILE dictionary: mark the codes the rows name, read
             * their entries ahead, resolve them in dictionary order, then
             * fill the rows from the table. */
            bool sweep = rctx.raw_ok && dict_n >= 65536 && work >= LIKE_SWEEP_MIN_ROWS &&
                         ray_sym_domain_raw_cold_rows(&rctx.raw, input, NULL, len);
            if (rctx.raw_ok && !sweep) ray_sym_domain_raw_want_blind(&rctx.raw, work);
            if (sweep) {
                rctx.mark = true;
                if (par) ray_pool_dispatch(pool, like_rows_fn, &rctx, len);
                else like_rows_fn(&rctx, 0, 0, len);
                rctx.mark = false;
                ray_sym_domain_raw_want_lut(&rctx.raw, lut, 3, (int64_t)dict_n);
                /* Successive sweeps of one dictionary alternate direction: when
                 * the dictionary is larger than the page cache, the pages the
                 * last sweep read last are still cached when the next one
                 * starts there, instead of every pass evicting what the next
                 * needs first. */
                {
                    static _Atomic(uintptr_t) last_dom;
                    static _Atomic int last_rev;
                    uintptr_t d = (uintptr_t)dom;
                    rctx.sweep_rev = (atomic_exchange(&last_dom, d) == d) && !atomic_load(&last_rev);
                    atomic_store(&last_rev, rctx.sweep_rev ? 1 : 0);
                }
                if (par) ray_pool_dispatch_grain(pool, like_sweep_fn, &rctx, dict_n, 8 * RAY_MORSEL_ELEMS);
                else like_sweep_fn(&rctx, 0, 0, dict_n);
            }
            if (par) {
                ray_pool_dispatch(pool, like_rows_fn, &rctx, len);
            } else {
                like_rows_fn(&rctx, 0, 0, len);
            }
            if (rctx.raw_ok) ray_sym_domain_raw_unpin(dom);
            scratch_free(lut_hdr);
        } else {
            /* OOM building the LUT: fall back to per-row scan. */
            if (lut_hdr) scratch_free(lut_hdr);
            for (int64_t i = 0; i < len; i++) {
                int64_t sym_id = ray_read_sym(base, i, in_type, input->attrs);
                ray_t* s = dom ? ray_sym_domain_str(dom, sym_id)
                         : (sym_strings && (uint64_t)sym_id < (uint64_t)dict_n)
                           ? sym_strings[sym_id] : NULL;
                if (!s) { dst[i] = empty_match; continue; }
                const char* sp = ray_str_ptr(s);
                size_t sl = ray_str_len(s);
                dst[i] = (use_simple
                          ? ray_glob_match_compiled(&pc, sp, sl)
                          : ray_glob_match(sp, sl, pat_str, pat_len)) ? 1 : 0;
            }
        }
    }

    /* A cancel skips rows of the passes above: their booleans are unwritten
     * (#2210).  The query answers cancel. */
    if (!all || (dpool && ray_pool_skipped(dpool, skips))) {
        ray_release(result);
        return ray_error("cancel", NULL);
    }
    return result;
}

/* ---- LIKE over a SYM column straight into a row selection ----
 *
 * A `where:` conjunct (like col pat), or (not (like col pat)), over a flat
 * SYM column: the rows a selection keeps (or every row) are tested and
 * the passing ones written into the selection's builders by the workers,
 * morsel by morsel, so neither a BOOL of the table's rows nor a second
 * pass over it (ray_rowsel_from_pred / ray_rowsel_refine, serial) is made.
 * A MIX morsel is walked by its index list.  Each morsel's codes not yet
 * resolved are resolved together: their index blocks, then their records,
 * are asked for ahead of the matching, so the misses of a batch overlap
 * instead of one dependent chain a code.  The selection is the one the
 * BOOL path builds from the same answers, byte for byte. */

/* Selections ray_like_sym_sel built ((.sys.mem)'s like-sel-runs), and the
 * route's switch: RAY_LIKE_SEL=0 (tests) leaves every like to the BOOL
 * path. */
static _Atomic(int64_t) ray_like_sel_runs_ctr = 0;
int64_t ray_string_like_sel_runs(void) {
    return atomic_load_explicit(&ray_like_sel_runs_ctr, memory_order_relaxed);
}

#define LIKE_LUT_PENDING 4      /* lut: in a batch of a worker, not yet published */
#define LIKE_BATCH       32     /* entries located, then matched, together */

/* Entry sid's answer, read now, published in the LUT. */
static uint8_t like_entry_match(const like_rows_ctx_t* x, uint64_t sid) {
    const char* sp = NULL;
    size_t sl = 0;
    if (x->raw_ok && (int64_t)sid < x->raw.count) {
        sp = ray_sym_domain_raw_str(&x->raw, (int64_t)sid, &sl);
    } else {
        ray_t* str = x->sym_strings ? x->sym_strings[sid]
                                    : ray_sym_domain_str(x->dom, (int64_t)sid);
        if (str) { sp = ray_str_ptr(str); sl = ray_str_len(str); }
    }
    uint8_t m = x->empty_match;
    if (sp)
        m = (x->use_simple ? ray_glob_match_compiled(x->pc, sp, sl)
                           : ray_glob_match(sp, sl, x->pat_str, x->pat_len)) ? 1 : 0;
    __atomic_store_n(&x->lut[sid], (uint8_t)(m + 1), __ATOMIC_RELAXED);
    return m;
}

/* Whether a string of sl bytes is answered by its length alone. */
static inline bool like_len_decides(const like_rows_ctx_t* x, size_t sl) {
    if (!x->use_simple) return false;
    switch (x->pc->shape) {
    case RAY_GLOB_SHAPE_ANY:   return true;
    case RAY_GLOB_SHAPE_EXACT: return sl != x->pc->lit_len;
    default:                   return sl < x->pc->lit_len;
    }
}

/* Resolves the entries sids[0, k) (all below dict_n, each once), and
 * publishes their answers: from a plain FILE dictionary a batch at a time
 * (index blocks asked for, then the records the lengths do not decide,
 * then matched); any other entry one by one. */
static void like_sel_resolve(const like_rows_ctx_t* x, const uint32_t* sids, uint32_t k) {
    if (!x->raw_ok || x->raw.z || !x->raw.ib) {
        for (uint32_t j = 0; j < k; j++) like_entry_match(x, sids[j]);
        return;
    }
    const ray_sym_domain_raw_t* r = &x->raw;
    const char* sp[LIKE_BATCH];
    uint32_t sl[LIKE_BATCH];
    for (uint32_t b0 = 0; b0 < k; b0 += LIKE_BATCH) {
        const uint32_t bn = k - b0 < LIKE_BATCH ? k - b0 : LIKE_BATCH;
        const uint32_t* q = sids + b0;
        for (uint32_t j = 0; j < bn; j++)
            if ((int64_t)q[j] < r->count) __builtin_prefetch(&r->ib[q[j] / RAY_SYM_INDEX_STRIDE]);
        for (uint32_t j = 0; j < bn; j++) {
            sp[j] = NULL;
            if ((int64_t)q[j] >= r->count) continue;
            sp[j] = ray_sym_domain_raw_loc(r, q[j], &sl[j]);
            if (sl[j] == 65535 || !like_len_decides(x, sl[j])) {
                __builtin_prefetch(sp[j] - 4);
                if (sl[j] > 60) __builtin_prefetch(sp[j] + 60);
            }
        }
        for (uint32_t j = 0; j < bn; j++) {
            if (!sp[j]) { like_entry_match(x, q[j]); continue; }
            uint32_t l = sl[j];
            if (l == 65535) memcpy(&l, sp[j] - 4, 4);
            uint8_t m = (x->use_simple ? ray_glob_match_compiled(x->pc, sp[j], l)
                                       : ray_glob_match(sp[j], l, x->pat_str, x->pat_len)) ? 1 : 0;
            __atomic_store_n(&x->lut[q[j]], (uint8_t)(m + 1), __ATOMIC_RELAXED);
        }
    }
}

typedef struct {
    like_rows_ctx_t   x;            /* the LUT, the dictionary, the pattern */
    const uint8_t*    sflg;         /* the selection refined, or NULL: every row */
    const uint32_t*   soffs;
    const uint16_t*   sidx;
    rowsel_builder_t* b;            /* one a task, over its segments */
    uint32_t          nb;
    int64_t           nrows, n_segs;
    uint8_t           neg;          /* (not (like ...)) */
    uint8_t           mark;         /* sweep pass 1: only mark the codes named */
} like_sel_ctx_t;

static void like_sel_task(const like_sel_ctx_t* c, uint32_t t) {
    const like_rows_ctx_t* x = &c->x;
    const int64_t s0 = c->n_segs * t / c->nb, s1 = c->n_segs * (t + 1) / c->nb;
    rowsel_builder_t* sb = c->mark ? NULL : &c->b[t];
    const uint64_t dict_n = x->dict_n;
    uint8_t* lut = x->lut;
    uint32_t codes[RAY_MORSEL_ELEMS], pend[RAY_MORSEL_ELEMS];
    uint16_t keep[RAY_MORSEL_ELEMS];
    uint8_t ans[RAY_MORSEL_ELEMS];
    for (int64_t seg = s0; seg < s1; seg++) {
        const uint32_t ls = (uint32_t)(seg - s0);
        const int64_t lo = seg * RAY_MORSEL_ELEMS;
        const int64_t n = c->nrows - lo < RAY_MORSEL_ELEMS ? c->nrows - lo : RAY_MORSEL_ELEMS;
        const uint8_t f = c->sflg ? c->sflg[seg] : RAY_SEL_ALL;
        if (f == RAY_SEL_NONE) { if (sb) rowsel_emit_uniform(sb, ls, 0, n); continue; }
        const uint16_t* lix = NULL;
        uint32_t cnt = (uint32_t)n;
        if (f == RAY_SEL_MIX) {
            lix = c->sidx + c->soffs[seg];
            cnt = c->soffs[seg + 1] - c->soffs[seg];
        }
        /* the codes of the rows tested; one past the dictionary for an
         * unknown one */
#define LIKE_SEL_CODES(T) do {                                                  \
            const T* d = (const T*)x->base + lo;                                  \
            for (uint32_t i = 0; i < cnt; i++) {                                  \
                uint64_t v = (uint64_t)d[lix ? lix[i] : i];                       \
                codes[i] = v < dict_n ? (uint32_t)v : (uint32_t)dict_n;           \
            }                                                                     \
        } while (0)
        switch (x->sym_w) {
        case RAY_SYM_W8:  LIKE_SEL_CODES(uint8_t);  break;
        case RAY_SYM_W16: LIKE_SEL_CODES(uint16_t); break;
        case RAY_SYM_W32: LIKE_SEL_CODES(uint32_t); break;
        default:          LIKE_SEL_CODES(int64_t);  break;
        }
#undef LIKE_SEL_CODES
        if (c->mark) {
            /* as like_rows_resolve's mark: the file's entries only */
            for (uint32_t i = 0; i < cnt; i++) {
                const uint32_t sid = codes[i];
                if ((int64_t)sid < x->raw.count && __atomic_load_n(&lut[sid], __ATOMIC_RELAXED) == 0)
                    __atomic_store_n(&lut[sid], (uint8_t)3, __ATOMIC_RELAXED);
            }
            continue;
        }
        /* each row's answer from the LUT, one load a row; a row whose
         * entry is not resolved waits (2), and its entry, if no one has
         * it yet, joins the batch */
        uint32_t k = 0, nw = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            const uint32_t sid = codes[i];
            if (sid >= dict_n) { ans[i] = x->empty_match; continue; }
            const uint8_t st = __atomic_load_n(&lut[sid], __ATOMIC_RELAXED);
            if (st == 1 || st == 2) { ans[i] = (uint8_t)(st - 1); continue; }
            if (st == 0) {
                __atomic_store_n(&lut[sid], (uint8_t)LIKE_LUT_PENDING, __ATOMIC_RELAXED);
                pend[k++] = sid;
            }
            ans[i] = 2;
            nw++;
        }
        if (k) like_sel_resolve(x, pend, k);
        /* the rows that waited; an entry another worker has pending is
         * resolved here too (the same answer) */
        for (uint32_t i = 0; nw && i < cnt; i++) {
            if (ans[i] != 2) continue;
            const uint8_t st = __atomic_load_n(&lut[codes[i]], __ATOMIC_RELAXED);
            ans[i] = (st == 1 || st == 2) ? (uint8_t)(st - 1) : like_entry_match(x, codes[i]);
            nw--;
        }
        /* the rows that pass */
        uint32_t kp = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            keep[kp] = lix ? lix[i] : (uint16_t)i;
            kp += (uint32_t)(ans[i] ^ c->neg);
        }
        rowsel_emit_list(sb, ls, keep, kp, n);
    }
}

static void like_sel_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    for (int64_t t = start; t < end; t++) like_sel_task((const like_sel_ctx_t*)vctx, (uint32_t)t);
}

/* (like input pat_v), or its negation when `neg`, over a flat SYM vector,
 * as the selection of the rows `sel` keeps (NULL: every row) that pass:
 * the selection ray_rowsel_refine (ray_rowsel_from_pred without `sel`)
 * builds from ray_like_vec's answer.  Returns it; NULL with *all_pass set
 * when every row passes; NULL without: not this kernel's input (the
 * caller's BOOL path runs); or an owned error (oom, cancel).  Borrows
 * every argument: input a SYM column of the table's rows (nrows > 0),
 * pat_v a string and sel a selection over the rows (exec_like_selection,
 * its one caller, checks); `par`: the pool runs the tasks. */
static ray_t* ray_like_sym_sel(ray_t* input, ray_t* pat_v, ray_t* sel, bool neg, bool par,
                               bool* all_pass) {
    *all_pass = false;
    const int64_t nrows = input->len;

    const char* pat_str = ray_str_ptr(pat_v);
    size_t pat_len = ray_str_len(pat_v);
    ray_glob_compiled_t pc = ray_glob_compile(pat_str, pat_len);
    bool use_simple = pc.shape != RAY_GLOB_SHAPE_NONE;
    uint8_t empty_match = (use_simple ? ray_glob_match_compiled(&pc, "", 0)
                                      : ray_glob_match("", 0, pat_str, pat_len)) ? 1 : 0;

    struct ray_sym_domain_s* dom = ray_sym_vec_domain(input);
    ray_t** sym_strings = NULL;
    uint32_t dict_n = 0;
    if (dom == ray_sym_runtime_domain()) {
        dom = NULL;
        ray_sym_strings_borrow(&sym_strings, &dict_n);
    } else {
        int64_t dn = ray_sym_domain_count(dom);
        dict_n = (dn > 0 && dn <= (int64_t)UINT32_MAX) ? (uint32_t)dn : 0;
    }
    if (dict_n == 0) return NULL;
    ray_t* lut_hdr = NULL;
    uint8_t* lut = (uint8_t*)scratch_calloc(&lut_hdr, (size_t)dict_n);
    if (!lut) return NULL;

    like_sel_ctx_t c = {
        .x = {
            .base = ray_data(input), .lut = lut, .dict_n = (uint64_t)dict_n,
            .sym_w = (int)(input->attrs & RAY_SYM_W_MASK),
            .sym_strings = sym_strings, .dom = dom,
            .pc = &pc, .use_simple = use_simple,
            .pat_str = pat_str, .pat_len = pat_len,
            .empty_match = empty_match,
        },
        .nrows = nrows,
        .n_segs = (nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS,
        .neg = neg ? 1 : 0,
    };
    if (sel) {
        c.sflg  = ray_rowsel_flags(sel);
        c.soffs = ray_rowsel_offsets(sel);
        c.sidx  = ray_rowsel_idx(sel);
        c.x.sel_flg = c.sflg; c.x.sel_offs = c.soffs; c.x.sel_idx = c.sidx;
        c.x.sel_n_segs = ray_rowsel_meta(sel)->n_segs;
    }
    const int64_t work = sel ? ray_rowsel_meta(sel)->total_pass : nrows;
    c.x.raw_ok = dom ? ray_sym_domain_raw_pin(dom, &c.x.raw) : false;
    ray_pool_t* pool = ray_pool_get();
    const uint64_t skips = ray_pool_skips(pool);
    /* A cold FILE dictionary: as ray_like_vec, the codes the rows name
     * are marked and resolved in dictionary order first. */
    bool sweep = c.x.raw_ok && dict_n >= 65536 && work >= LIKE_SWEEP_MIN_ROWS &&
                 ray_sym_domain_raw_cold_rows(&c.x.raw, input, NULL, nrows);
    if (c.x.raw_ok && !sweep) ray_sym_domain_raw_want_blind(&c.x.raw, work);
    /* tasks over contiguous segment ranges, one builder each: eight a
     * worker, as the first-seen entries cost far more than the rest */
    int64_t ntask = par ? (int64_t)ray_pool_total_workers(pool) * 8 : 1;
    if (ntask > c.n_segs) ntask = c.n_segs;
    c.nb = (uint32_t)(ntask > 0 ? ntask : 1);
    if (sweep) {
        c.mark = 1;
        if (par) ray_pool_dispatch_n(pool, like_sel_fn, &c, c.nb);
        else like_sel_fn(&c, 0, 0, c.nb);
        c.mark = 0;
        ray_sym_domain_raw_want_lut(&c.x.raw, lut, 3, (int64_t)dict_n);
        if (par) ray_pool_dispatch_grain(pool, like_sweep_fn, &c.x, dict_n, 8 * RAY_MORSEL_ELEMS);
        else like_sweep_fn(&c.x, 0, 0, dict_n);
    }
    ray_t* out = NULL;
    c.b = (rowsel_builder_t*)ray_alloc_raw((size_t)c.nb * sizeof(rowsel_builder_t));
    if (!c.b) { out = ray_error("oom", NULL); goto done; }
    rowsel_builders_init(c.b, c.nb, c.n_segs, 0);
    atomic_fetch_add_explicit(&ray_like_sel_runs_ctr, 1, memory_order_relaxed);
    if (par) ray_pool_dispatch_n(pool, like_sel_fn, &c, c.nb);
    else like_sel_fn(&c, 0, 0, c.nb);
    out = rowsel_builder_finish(c.b, c.nb, nrows);
    ray_free_raw(c.b);
    if (ray_pool_skipped(pool, skips)) {
        if (out) ray_rowsel_release(out);
        out = ray_error("cancel", NULL);
    } else if (!out) {
        out = ray_error("oom", NULL);
    } else if (ray_rowsel_meta(out)->total_pass == nrows) {
        ray_rowsel_release(out);
        out = NULL;
        *all_pass = true;
    }
done:
    if (c.x.raw_ok) ray_sym_domain_raw_unpin(dom);
    scratch_free(lut_hdr);
    return out;
}

static ray_t* exec_like_with(ray_graph_t* g, ray_t* input, ray_t* pat_v);

/* ---- LIKE over a generation-2 STR column, a vector at a time (#1645) ----
 *
 * A scanned STR column whose segments (one, or a parted column's) are
 * generation-2 files not yet materialized is read where it is mapped
 * instead of decoded whole: a STR_DICT vector's codes are mapped through
 * the dictionary, each entry matched once per query (a byte per entry:
 * 0 unknown, else match + 1); any other vector is decoded alone into the
 * task's buffer and matched cell by cell.  Every encoded segment's vectors
 * are one dispatch, spread over the worker pool.  A plain (or already
 * materialized) segment takes the plain kernel.  The answer is the plain
 * kernel's: the same text, row for row.
 *
 * Which segments are read by vector: one whose vectors are all STR_DICT
 * (or CONST) always, as that is cheaper than any decode.  The others (FSST
 * and RAW vectors, which a repeated query would decode again) are
 * materialized as before when their whole decode fits the decode cache's
 * budget (ray_enccol_cache_trim keeps an eighth of the anonymous
 * watermark), so a repeat reads them cached; only when it does not fit are
 * they read by vector, and nothing is decoded whole. */
typedef struct {
    ray_enccol_t*           e;
    int64_t                 row0;       /* the segment's first row in the output */
    const ray_enc_sdict_t*  sd;         /* its STR dictionary, or NULL */
    _Atomic(uint8_t)*       lut;        /* sd->n entries, or NULL */
} like_enc_seg_t;

typedef struct {
    like_enc_seg_t*            segs;
    int64_t                    n_segs;
    const int64_t*             vbase;     /* n_segs + 1: each segment's first task (vector) */
    uint8_t*                   dst;
    const ray_glob_compiled_t* pc;
    bool                       use_simple;
    const char*                pat_str;
    size_t                     pat_len;
    ray_scan_fail_t            fail;
} like_enc_ctx_t;

static inline uint8_t like_enc_match(const like_enc_ctx_t* x, const char* sp, size_t sl) {
    return (x->use_simple ? ray_glob_match_compiled(x->pc, sp, sl)
                          : ray_glob_match(sp, sl, x->pat_str, x->pat_len)) ? 1 : 0;
}

static void like_enc_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    like_enc_ctx_t* x = (like_enc_ctx_t*)vctx;
    ray_str_t cells[RAY_ENC_VEC];
    char* pool = NULL;
    uint64_t pool_cap = 0;
    int64_t s = 0;
    while (s + 1 < x->n_segs && x->vbase[s + 1] <= start) s++;
    for (int64_t g = start; g < end; g++) {
        if (ray_scan_fail_skip(&x->fail, g)) break;
        while (x->vbase[s + 1] <= g) s++;
        like_enc_seg_t* sg = &x->segs[s];
        int64_t v = g - x->vbase[s];
        int n = ray_enc_vec_len(sg->e->len, v);
        uint8_t* o = x->dst + sg->row0 + v * RAY_ENC_VEC;
        ray_t* err = NULL;
        if (sg->lut) {
            ray_enc_vview_t vv;
            int r = ray_enccol_vview(sg->e, v, &vv, &err);
            if (r < 0) { ray_scan_fail_note(&x->fail, g, err); break; }
            if (r == 1 && vv.enc == RAY_ENC_STR_DICT) {
                for (int i = 0; i < n; i++) {
                    uint32_t c = vv.codes[i];
                    uint8_t m = atomic_load_explicit(&sg->lut[c], memory_order_relaxed);
                    if (!m) {
                        const char* sp; uint32_t sl;
                        ray_enc_sdict_entry(sg->sd, c, &sp, &sl);
                        m = (uint8_t)(like_enc_match(x, sp, sl) + 1);
                        atomic_store_explicit(&sg->lut[c], m, memory_order_relaxed);
                    }
                    o[i] = (uint8_t)(m - 1);
                }
                continue;
            }
        }
        uint64_t pb = 0;
        err = ray_enccol_vec_pool_bytes(sg->e, v, &pb);
        if (!err && pb > pool_cap) {
            char* np = (char*)ray_alloc_raw((size_t)pb);
            if (!np) err = ray_error("oom", NULL);
            else { if (pool) ray_free_raw(pool); pool = np; pool_cap = pb; }
        }
        if (!err) err = ray_enccol_decode_vec(sg->e, v, cells, pool, 0);
        if (err) { ray_scan_fail_note(&x->fail, g, err); break; }
        for (int i = 0; i < n; i++)
            o[i] = like_enc_match(x, ray_str_t_ptr(&cells[i], pool), cells[i].len);
    }
    if (pool) ray_free_raw(pool);
}

/* The plain kernel over one plain STR vector, into dst. */
static void like_plain_str(ray_t* v, uint8_t* dst, const ray_glob_compiled_t* pc, bool use_simple,
                           const char* pat_str, size_t pat_len) {
    const ray_str_t* elems; const char* pool_data;
    str_resolve(v, &elems, &pool_data);
    str_like_par_ctx_t lctx = {
        .elems = elems, .pool_data = pool_data, .dst = dst, .pc = pc,
        .use_simple = use_simple, .pat_str = pat_str, .pat_len = pat_len,
    };
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, v->len, LIKE_PAR_MIN_ROWS_STR))
        ray_pool_dispatch(pool, str_like_par_fn, &lctx, v->len);
    else
        str_like_par_fn(&lctx, 0, 0, v->len);
}

/* Every vector of the single-file column e is STR_DICT or CONST: reading
 * it by vector decodes no string. */
static bool like_enc_dict_only(const ray_enccol_t* e) {
    for (int64_t c = 0; c < e->n_chunks; c++) {
        int64_t rows = e->len - c * RAY_ENC_CHUNK;
        if (rows > RAY_ENC_CHUNK) rows = RAY_ENC_CHUNK;
        int nv = (int)((rows + RAY_ENC_VEC - 1) / RAY_ENC_VEC);
        const ray_enc_desc_t* d = ray_enccol_descs(e, c);
        if (!d) return false;                       /* the vector read reports it */
        for (int j = 0; j < nv; j++)
            if (d[j].encoding != RAY_ENC_STR_DICT && d[j].encoding != RAY_ENC_CONST) return false;
    }
    return true;
}

/* The bytes a whole decode of e holds: its cells and its string pool. */
static int64_t like_enc_decode_bytes(const ray_enccol_t* e) {
    return e->len * (int64_t)sizeof(ray_str_t) + (int64_t)e->hdr.str_pool_bytes;
}

/* Test hook: the segments like_encoded_str read by vector, since process
 * start. */
static _Atomic(uint64_t) g_like_enc_by_vector;
uint64_t ray_like_test_by_vector(void) { return atomic_load(&g_like_enc_by_vector); }

/* (like col pat) with col a scanned STR column holding a generation-2
 * segment not yet materialized and pat a STR atom: 1 with *out the BOOL
 * answer (or an owned error), 0 when the column is not such a column (the
 * caller reads it as before).  Decodes nothing whole. */
static int like_encoded_str(ray_t* tbl, int64_t sym, ray_t* pat_v, ray_t** out) {
    *out = NULL;
    ray_col_src_t src;
    memset(&src, 0, sizeof src);
    ray_t* err = ray_table_col_src(tbl, sym, &src);
    if (err) { ray_error_free(err); return 0; }
    int rc = 0;
    ray_t** segv = NULL; int64_t ns = 0; const int64_t* off = NULL;
    int64_t one_off[2];
    ray_t* one[1];
    like_enc_seg_t* es = NULL;
    int64_t* vbase = NULL;
    if (!src.obj || src.type != RAY_STR) goto done;
    if (src.parted) {
        if (!ray_col_src_parted_segs(&src, &ns, &segv, &off, &err)) {
            if (err) { *out = err; rc = 1; }
            goto done;
        }
    } else {
        one[0] = src.obj; segv = one; ns = 1;
        one_off[0] = 0; one_off[1] = src.len; off = one_off;
    }
    /* every segment a plain STR vector or a single-file generation-2 one of
     * its rows; at least one of those not materialized */
    int64_t n_enc = 0;
    for (int64_t i = 0; i < ns; i++) {
        int64_t sl = off[i + 1] - off[i];
        ray_t* sg = segv[i];
        if (!sg) { if (sl) goto done; continue; }
        if (sg->type == RAY_ENCCOL) {
            ray_enccol_t* e = ray_enccol_of(sg);
            if (!e || e->kind != RAY_ENCCOL_SINGLE || e->type != RAY_STR || e->len != sl) goto done;
            if (!ray_enccol_decoded_peek(sg)) n_enc++;
        } else if (sg->type != RAY_STR || sg->len != sl) {
            goto done;
        }
    }
    if (n_enc == 0) goto done;
    rc = 1;
    es = (like_enc_seg_t*)ray_calloc_raw((size_t)n_enc * sizeof *es);
    vbase = (int64_t*)ray_alloc_raw((size_t)(n_enc + 1) * sizeof *vbase);
    ray_t* res = ray_vec_new(RAY_BOOL, src.len);
    if (!es || !vbase || !res || RAY_IS_ERR(res)) {
        *out = (res && RAY_IS_ERR(res)) ? res : ray_error("oom", NULL);
        if (res && !RAY_IS_ERR(res)) ray_release(res);
        goto done;
    }
    res->len = src.len;
    uint8_t* dst = (uint8_t*)ray_data(res);
    const char* pat_str = ray_str_ptr(pat_v);
    size_t pat_len = ray_str_len(pat_v);
    ray_glob_compiled_t pc = ray_glob_compile(pat_str, pat_len);
    bool use_simple = pc.shape != RAY_GLOB_SHAPE_NONE;
    /* the segments a repeat would decode again: whole, as before, when
     * their decodes fit the cache's budget */
    int64_t need = 0;
    for (int64_t i = 0; i < ns; i++) {
        ray_t* sg = segv[i];
        if (!sg || off[i + 1] == off[i] || sg->type != RAY_ENCCOL || ray_enccol_decoded_peek(sg)) continue;
        if (!like_enc_dict_only(ray_enccol_of(sg))) need += like_enc_decode_bytes(ray_enccol_of(sg));
    }
    int64_t wm = ray_heap_anon_watermark();
    bool whole = need > 0 && (wm <= 0 || ray_enccol_cache_bytes() + need <= wm / 4);
    int64_t k = 0, nv = 0;
    for (int64_t i = 0; i < ns && !err; i++) {
        ray_t* sg = segv[i];
        if (!sg || off[i + 1] == off[i]) continue;
        ray_t* plain = sg->type == RAY_ENCCOL ? ray_enccol_decoded_peek(sg) : sg;
        if (!plain && whole && !like_enc_dict_only(ray_enccol_of(sg))) {
            plain = ray_enccol_materialize(sg);          /* borrowed, cached */
            if (plain && RAY_IS_ERR(plain)) { err = plain; break; }
        }
        if (plain) { like_plain_str(plain, dst + off[i], &pc, use_simple, pat_str, pat_len); continue; }
        atomic_fetch_add_explicit(&g_like_enc_by_vector, 1, memory_order_relaxed);
        like_enc_seg_t* t = &es[k];
        t->e = ray_enccol_of(sg);
        t->row0 = off[i];
        err = ray_enccol_strdict(t->e, &t->sd);
        if (!err && t->sd && t->sd->n > 0) {
            /* 2n: a view's codes are below 2n (ray_enccol_vview) */
            t->lut = (_Atomic uint8_t*)ray_calloc_raw(2 * (size_t)t->sd->n);
            if (!t->lut) err = ray_error("oom", NULL);
        }
        vbase[k] = nv;
        nv += ray_enc_nvecs(t->e->len);
        k++;
    }
    vbase[k] = nv;
    if (!err) {
        like_enc_ctx_t x = {
            .segs = es, .n_segs = k, .vbase = vbase, .dst = dst, .pc = &pc,
            .use_simple = use_simple, .pat_str = pat_str, .pat_len = pat_len,
        };
        ray_scan_fail_init(&x.fail);
        ray_pool_t* pool = ray_pool_get();
        if (nv >= 2 && nv <= (int64_t)UINT32_MAX && ray_pool_par_dispatch_ok(pool, src.len, LIKE_PAR_MIN_ROWS_STR))
            ray_pool_dispatch_n(pool, like_enc_fn, &x, (uint32_t)nv);
        else
            like_enc_fn(&x, 0, 0, nv);
        err = ray_scan_fail_finish(&x.fail, pool);
    }
    for (int64_t i = 0; i < k; i++) if (es[i].lut) ray_free_raw((void*)es[i].lut);
    if (err) { ray_release(res); *out = err; }
    else *out = res;
done:
    if (es) ray_free_raw(es);
    if (vbase) ray_free_raw(vbase);
    ray_col_src_release(&src);
    return rc;
}

/* The table and column a SCAN reads, without reading it: 1 when found. */
static int like_scan_col(ray_graph_t* g, ray_op_t* input_op, ray_t** tbl, int64_t* sym) {
    if (!input_op || input_op->opcode != OP_SCAN) return 0;
    ray_op_ext_t* ext = find_ext(g, input_op->id);
    if (!ext) return 0;
    uint16_t stored_table_id = 0;
    memcpy(&stored_table_id, ext->base.pad, sizeof(uint16_t));
    ray_t* t = NULL;
    if (stored_table_id > 0 && g->tables && (stored_table_id - 1) < g->n_tables)
        t = g->tables[stored_table_id - 1];
    else
        t = g->table;
    if (!t) return 0;
    *tbl = t; *sym = ext->sym;
    return 1;
}

ray_t* exec_like(ray_graph_t* g, ray_op_t* op) {
    {
        /* a generation-2 STR column is matched where it is mapped (#1645) */
        ray_t* st = NULL; int64_t ssym = 0;
        if (like_scan_col(g, op_child(g, op, 0), &st, &ssym)) {
            ray_col_meta_t cm;
            int8_t bt = 0;
            if (ray_table_col_meta(st, ssym, &cm))
                bt = RAY_IS_PARTED(cm.type) ? (int8_t)RAY_PARTED_BASETYPE(cm.type) : cm.type;
            if (bt == RAY_STR) {
                ray_t* pat = exec_node(g, op_child(g, op, 1));
                if (!pat || RAY_IS_ERR(pat)) return pat;
                if (pat->type == -RAY_STR) {
                    ray_t* r = NULL;
                    if (like_encoded_str(st, ssym, pat, &r)) { ray_release(pat); return r; }
                }
                ray_t* input = exec_like_input(g, op_child(g, op, 0));
                return exec_like_with(g, input, pat);
            }
        }
    }
    ray_t* input = exec_like_input(g, op_child(g, op, 0));
    ray_t* pat_v = exec_node(g, op_child(g, op, 1));
    return exec_like_with(g, input, pat_v);
}

ray_t* exec_like_selection(ray_graph_t* g, ray_op_t* op, ray_t* sel, bool* all_pass) {
    *all_pass = false;
    bool neg = false;
    while (op && op->opcode == OP_ALIAS && op->arity == 1) op = op_child(g, op, 0);
    if (op && op->opcode == OP_NOT && op->arity == 1) {
        neg = true;
        op = op_child(g, op, 0);
        while (op && op->opcode == OP_ALIAS && op->arity == 1) op = op_child(g, op, 0);
    }
    if (!op || op->opcode != OP_LIKE) return NULL;
    ray_t* st = NULL;
    int64_t ssym = 0;
    ray_op_t* pop = op_child(g, op, 1);
    if (op->arity != 2 || !pop || pop->opcode != OP_CONST ||
        !like_scan_col(g, op_child(g, op, 0), &st, &ssym) || st != g->table)
        return NULL;
    ray_col_meta_t cm;
    if (!ray_table_col_meta(st, ssym, &cm) || !RAY_IS_SYM(cm.type)) return NULL;
    {
        const char* e = getenv("RAY_LIKE_SEL");
        if (e && e[0] == '0') return NULL;
    }
    /* With no worker and no selection to walk, the BOOL path's pass and
     * count cost less than building the selection (a count over 20M rows
     * of 1M distinct symbols: 84 against 90 ms). */
    const int64_t nrows = ray_table_nrows(g->table);
    const bool par = ray_pool_par_dispatch_ok(ray_pool_get(), nrows, LIKE_PAR_MIN_ROWS_SYM);
    if (nrows <= 0 || (!par && !sel)) return NULL;
    /* the declines that need no column come first: a decline leaves the
     * caller to evaluate the predicate, the column again */
    ray_t* pat = exec_node(g, pop);
    if (!pat || RAY_IS_ERR(pat)) return pat;
    if (pat->type != -RAY_STR) { ray_release(pat); return NULL; }
    ray_t* input = exec_like_input(g, op_child(g, op, 0));
    if (!input || RAY_IS_ERR(input)) { ray_release(pat); return input; }
    ray_t* r = NULL;
    if (input->len == nrows)
        r = ray_like_sym_sel(input, pat, sel, neg, par, all_pass);
    ray_release(input);
    ray_release(pat);
    return r;
}

/* exec_like over its evaluated operands; consumes both. */
static ray_t* exec_like_with(ray_graph_t* g, ray_t* input, ray_t* pat_v) {
    if (!input || RAY_IS_ERR(input)) { if (pat_v && !RAY_IS_ERR(pat_v)) ray_release(pat_v); return input; }
    if (!pat_v || RAY_IS_ERR(pat_v)) { ray_release(input); return pat_v; }
    /* A query compiles any expression into the pattern slot.  A string
     * column is matched row by row; a string atom takes the kernels below;
     * anything else (a symbol, a number, a SYM column) is the builtin's
     * type error.  Reading it as a string crashed or matched nothing
     * (#1615). */
    if (ray_like_pat_rows(pat_v)) {
        ray_t* r = ray_like_rows(input, pat_v, false);
        ray_release(input); ray_release(pat_v);
        return r;
    }
    if (pat_v->type != -RAY_STR) {
        int8_t pt = pat_v->type;
        ray_release(input); ray_release(pat_v);
        return ray_error("type", "like: pattern must be a STR atom or a STR vector, got %s", ray_type_name(pt));
    }

    int8_t in_type = input->type;
    bool in_parted = RAY_IS_PARTED(in_type);
    int8_t base_type = in_parted ? (int8_t)RAY_PARTED_BASETYPE(in_type) : in_type;

    /* Shapes this executor doesn't own — scalar subjects, list-of-atom
     * columns (the legacy STRL splayed-load shape), unsupported types —
     * delegate to the direct builtin BEFORE reading input->len or
     * allocating: an atom's SSO bytes alias ->len, so the result alloc
     * below would request a garbage capacity, and the old fallthrough
     * memset made unsupported predicates silently match nothing. */
    bool vec_shape = in_parted ? (base_type == RAY_STR || RAY_IS_SYM(base_type))
                               : (in_type == RAY_STR || RAY_IS_SYM(in_type));
    if (!vec_shape) {
        ray_t* r = ray_like_fn(input, pat_v);
        ray_release(input); ray_release(pat_v);
        return r;
    }

    ray_t* result = ray_like_vec(input, pat_v, g->selection);
    ray_release(input); ray_release(pat_v);
    return result;
}

/* Case-insensitive LIKE — same syntax as `like`, ASCII-fold both sides. */

/* ILIKE over the shapes exec_ilike's vector loops don't own — scalar
 * subjects, list-of-atom columns (the legacy STRL splayed-load shape) —
 * plus the type error for everything else.  ilike has no direct builtin
 * to delegate to, so this mirrors ray_like_fn's atom and list branches
 * with the case-folded matcher. */
static ray_t* ilike_non_vec(ray_t* input, const char* pat_str, size_t pat_len) {
    if (input->type == -RAY_STR || input->type == -RAY_SYM) {
        ray_t* sym_str = NULL;
        const char* s; size_t sl;
        if (input->type == -RAY_SYM) {
            sym_str = ray_sym_str(input->i64);
            s  = sym_str ? ray_str_ptr(sym_str) : "";
            sl = sym_str ? ray_str_len(sym_str) : 0;
        } else {
            s  = ray_str_ptr(input);
            sl = ray_str_len(input);
        }
        bool m = ray_glob_match_ci(s, sl, pat_str, pat_len);
        if (sym_str) ray_release(sym_str);
        return ray_bool(m);
    }
    if (input->type == RAY_LIST) {
        int64_t n = input->len;
        ray_t* result = ray_vec_new(RAY_BOOL, n);
        if (!result || RAY_IS_ERR(result)) return result;
        result->len = n;
        uint8_t* out = (uint8_t*)ray_data(result);
        ray_t** items = (ray_t**)ray_data(input);
        for (int64_t i = 0; i < n; i++) {
            ray_t* it = items[i];
            ray_t* sym_str = NULL;
            const char* s; size_t sl;
            if (it && it->type == -RAY_STR) {
                s  = ray_str_ptr(it);
                sl = ray_str_len(it);
            } else if (it && it->type == -RAY_SYM) {
                sym_str = ray_sym_str(it->i64);
                s  = sym_str ? ray_str_ptr(sym_str) : "";
                sl = sym_str ? ray_str_len(sym_str) : 0;
            } else {
                ray_release(result);
                return ray_error("type", "ilike: list items must be string or symbol atoms");
            }
            out[i] = ray_glob_match_ci(s, sl, pat_str, pat_len) ? 1 : 0;
            if (sym_str) ray_release(sym_str);
        }
        return result;
    }
    return ray_error("type", "ilike: expects string or symbol");
}

/* ILIKE over values: the kernel of the planned OP_ILIKE and the function a
 * query's evaluator calls for a clause the planner declines (#1970), so the
 * two routes answer alike.  Borrows both arguments. */
ray_t* ray_ilike_fn(ray_t* input, ray_t* pat_v) {
    /* As for like (#1615): a string column row by row, else a string atom. */
    if (ray_like_pat_rows(pat_v))
        return ray_like_rows(input, pat_v, true);
    if (pat_v->type != -RAY_STR)
        return ray_error("type", "ilike: pattern must be a STR atom or a STR vector, got %s",
                         ray_type_name(pat_v->type));

    const char* pat_str = ray_str_ptr(pat_v);
    size_t pat_len = ray_str_len(pat_v);

    int8_t in_type = input->type;
    /* Dispatch before reading input->len or allocating — an atom's SSO
     * bytes alias ->len, and the old fallthrough memset made ilike over
     * an unsupported column type silently match nothing. */
    if (in_type != RAY_STR && !RAY_IS_SYM(in_type))
        return ilike_non_vec(input, pat_str, pat_len);

    int64_t len = input->len;
    ray_t* result = ray_vec_new(RAY_BOOL, len);
    if (!result || RAY_IS_ERR(result)) return result;
    result->len = len;
    uint8_t* dst = (uint8_t*)ray_data(result);

    if (in_type == RAY_STR) {
        const ray_str_t* elems; const char* pool;
        str_resolve(input, &elems, &pool);
        for (int64_t i = 0; i < len; i++) {
            const char* sp = ray_str_t_ptr(&elems[i], pool);
            size_t sl = elems[i].len;
            dst[i] = ray_glob_match_ci(sp, sl, pat_str, pat_len) ? 1 : 0;
        }
    } else if (RAY_IS_SYM(in_type)) {
        /* Dictionary-cached fast path — see exec_like.  Cell ids are
         * positions in the COLUMN's domain (sym-domain Phase 2); the
         * LUT is sized by that domain's count and resolved through it
         * (the runtime singleton delegates to ray_sym_count/_str —
         * exact no-op pre-flip). */
        const void* base = ray_data(input);
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(input);
        int64_t dn = ray_sym_domain_count(dom);
        uint32_t dict_n = (dn > 0 && dn <= (int64_t)UINT32_MAX) ? (uint32_t)dn : 0;
        ray_t* lut_hdr = NULL;
        ray_t* seen_hdr = NULL;
        uint8_t* lut = NULL;
        uint8_t* seen = NULL;
        if (dict_n > 0) {
            lut  = (uint8_t*)scratch_alloc (&lut_hdr,  (size_t)dict_n);
            seen = (uint8_t*)scratch_calloc(&seen_hdr, (size_t)dict_n);
        }
        if (lut && seen) {
            ray_sym_domain_raw_t raw;
            bool raw_ok = ray_sym_domain_raw_pin(dom, &raw);
            if (raw_ok) ray_sym_domain_raw_want_vec(&raw, input);
            for (int64_t i = 0; i < len; i++) {
                int64_t sid = ray_read_sym(base, i, in_type, input->attrs);
                if ((uint64_t)sid >= (uint64_t)dict_n) { dst[i] = 0; continue; }
                if (!seen[sid]) {
                    const char* sp = NULL;
                    size_t sl = 0;
                    if (raw_ok && sid < raw.count) {
                        sp = ray_sym_domain_raw_str(&raw, sid, &sl);
                    } else {
                        ray_t* s = ray_sym_domain_str(dom, sid);
                        if (s) { sp = ray_str_ptr(s); sl = ray_str_len(s); }
                    }
                    lut[sid] = sp ? (ray_glob_match_ci(sp, sl, pat_str, pat_len) ? 1 : 0) : 0;
                    seen[sid] = 1;
                }
                dst[i] = lut[sid];
            }
            if (raw_ok) ray_sym_domain_raw_unpin(dom);
            scratch_free(lut_hdr);
            scratch_free(seen_hdr);
        } else {
            if (lut_hdr) scratch_free(lut_hdr);
            if (seen_hdr) scratch_free(seen_hdr);
            for (int64_t i = 0; i < len; i++) {
                int64_t sym_id = ray_read_sym(base, i, in_type, input->attrs);
                ray_t* s = ray_sym_domain_str(dom, sym_id);
                if (!s) { dst[i] = 0; continue; }
                dst[i] = ray_glob_match_ci(ray_str_ptr(s), ray_str_len(s), pat_str, pat_len) ? 1 : 0;
            }
        }
    }
    return result;
}

ray_t* exec_ilike(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    ray_t* pat_v = exec_node(g, op_child(g, op, 1));
    if (!input || RAY_IS_ERR(input)) { if (pat_v && !RAY_IS_ERR(pat_v)) ray_release(pat_v); return input; }
    if (!pat_v || RAY_IS_ERR(pat_v)) { ray_release(input); return pat_v; }
    ray_t* r = ray_ilike_fn(input, pat_v);
    ray_release(input); ray_release(pat_v);
    return r;
}

/* ============================================================================
 * String functions: UPPER, LOWER, TRIM, STRLEN, SUBSTR, REPLACE, CONCAT
 *
 * Over a SYM column, UPPER / LOWER / TRIM, SUBSTR at scalar bounds, REPLACE
 * and CONCAT with constants run once per distinct code (sym_map_by_code);
 * the STR paths and the per-row-argument shapes run their row loops.
 * ============================================================================ */

/* UPPER / LOWER / TRIM: exec_string_unary, after the SYM reader and the
 * per-code machinery it uses (sym_reader_t, sym_map_by_code, below). */

/* LENGTH — SYM → I64 */
typedef struct {
    ray_t*                   input;
    int64_t*                 dst;
    struct ray_sym_domain_s* dom;
    ray_sym_domain_raw_t     raw;
    bool                     raw_ok;
    _Atomic(int)             any_null;
} strlen_sym_ctx_t;
static void strlen_sym_task(void* vctx, uint32_t worker_id, int64_t lo, int64_t hi) {
    (void)worker_id;
    strlen_sym_ctx_t* c = (strlen_sym_ctx_t*)vctx;
    ray_t* input = c->input;
    const void* base = ray_data(input);
    bool any_null = false;
    /* the last entry of 65535 bytes or longer and its length: its record
     * is read through once, not once a row */
    int64_t long_sid = -1, long_len = 0;
    for (int64_t i = lo; i < hi; i++) {
        /* a SYM cell is null when its id is 0 (ray_vec_is_null) */
        int64_t sid = ray_read_sym(base, i, input->type, input->attrs);
        if (sid == 0) { c->dst[i] = NULL_I64; any_null = true; continue; }
        if (c->raw_ok && sid > 0 && sid < c->raw.count) {
            uint16_t e = c->raw.ib[sid / RAY_SYM_INDEX_STRIDE].len[sid % RAY_SYM_INDEX_STRIDE];
            if (e < 65535) { c->dst[i] = e; continue; }
            if (sid != long_sid) {
                int64_t sl = ray_sym_domain_raw_len(&c->raw, sid);
                long_sid = sid;
                long_len = sl < 0 ? 0 : sl;
            }
            c->dst[i] = long_len;
        } else {
            const char* sp; size_t sl;
            sym_elem(input, i, &sp, &sl);
            c->dst[i] = (int64_t)sl;
        }
    }
    if (any_null) atomic_store_explicit(&c->any_null, 1, memory_order_relaxed);
}
/* Lengths of a SYM vector into a pre-sized I64 vector.  A FILE domain's
 * entries' lengths are read from its record index (two bytes an entry, no
 * string, no atom, no lock), in parallel, an entry of 65535 bytes or
 * longer from its record (ray_sym_domain_raw_len), once while a task's
 * rows repeat it; anything else (runtime domain, appended positions)
 * resolves the way it always did.  A null cell (the empty symbol) is a
 * null length, as the vector op returns. */
bool ray_sym_strlen_to(ray_t* input, int64_t* dst) {
    int64_t len = input->len;
    strlen_sym_ctx_t c = { .input = input, .dst = dst, .raw_ok = false };
    c.dom = ray_sym_vec_domain(input);
    c.raw_ok = c.dom ? ray_sym_domain_raw_pin(c.dom, &c.raw) : false;
    atomic_store_explicit(&c.any_null, 0, memory_order_relaxed);
    ray_pool_t* pool = ray_pool_get();
    if (pool && len >= RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, strlen_sym_task, &c, len);
    else
        strlen_sym_task(&c, 0, 0, len);
    if (c.raw_ok) ray_sym_domain_raw_unpin(c.dom);
    return atomic_load_explicit(&c.any_null, memory_order_relaxed) != 0;
}
void ray_sym_strlen_into(ray_t* input, ray_t* result) {
    if (ray_sym_strlen_to(input, (int64_t*)ray_data(result)))
        result->attrs |= RAY_ATTR_HAS_NULLS;
}
/* A vector that is neither STR nor SYM: the row loops of the unary string
 * ops would read its cells as symbol ids, so the builtin answers instead,
 * an empty one too, so a table with no rows answers as the builtin does. */
static inline bool not_text_vec(const ray_t* v) {
    return v->type != RAY_STR && v->type != RAY_SYM;
}

ray_t* exec_strlen(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    if (!input || RAY_IS_ERR(input)) return input;
    /* An atom's len aliases its payload, and a vector that is neither STR
     * nor SYM is no text; see exec_string_unary. */
    if (input->type < 0 || not_text_vec(input)) {
        ray_t* r = ray_strlen_fn(input);
        ray_release(input);
        return r;
    }

    int64_t len = input->len;
    ray_t* result = ray_vec_new(RAY_I64, len);
    if (!result || RAY_IS_ERR(result)) { ray_release(input); return result; }
    result->len = len;
    int64_t* dst = (int64_t*)ray_data(result);

    if (input->type == RAY_STR) {
        const ray_str_t* elems; const char* pool;
        str_resolve(input, &elems, &pool);
        for (int64_t i = 0; i < len; i++) {
            if (ray_vec_is_null(input, i)) {
                dst[i] = NULL_I64;
                result->attrs |= RAY_ATTR_HAS_NULLS;
            } else {
                dst[i] = (int64_t)elems[i].len;
            }
        }
    } else {
        ray_sym_strlen_into(input, result);
    }
    ray_release(input);
    return result;
}

typedef struct {
    const ray_str_t* elems;
    const char* pool_data;
    const char* needle;
    size_t needle_len;
    int64_t* dst;
    ray_pool_t* pool;
    _Atomic(int) any_null;
} str_find_parts_ctx_t;

static void str_find_parts_task(void* vctx, uint32_t worker_id,
                                int64_t lo, int64_t hi) {
    (void)worker_id;
    str_find_parts_ctx_t* c = (str_find_parts_ctx_t*)vctx;
    bool any_null = false;
    for (int64_t i = lo; i < hi; i++) {
        if (((i - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 &&
            pool_cancelled(c->pool))
            return;
        const char* sp = ray_str_t_ptr(&c->elems[i], c->pool_data);
        size_t sl = c->elems[i].len;
        size_t pos = 0;
        bool found = ray_str_find_literal(sp, sl, c->needle, c->needle_len, &pos);
        c->dst[i] = found ? (int64_t)pos : NULL_I64;
        if (!found) any_null = true;
    }
    if (any_null)
        atomic_store_explicit(&c->any_null, 1, memory_order_relaxed);
}

/* ---- a SYM vector's strings, read by pool workers ----------------------
 * A FILE domain's entries come from the pinned mapping (a compressed one
 * through the calling thread's ring, good for the one read); any other
 * domain's through its atoms, under the table's lock. */
typedef struct {
    ray_t*                   v;
    struct ray_sym_domain_s* dom;
    ray_sym_domain_raw_t     raw;
    bool                     raw_ok;
    bool                     runtime;  /* the global table: its atoms are read in blocks, under one lock */
} sym_reader_t;

/* want: the entries the rows name are read ahead
 * (ray_sym_domain_raw_want_vec); false: the caller marks them and asks
 * for those itself (ray_sym_domain_raw_want_marked). */
static void sym_reader_init(sym_reader_t* r, ray_t* v, bool want) {
    r->v = v;
    r->dom = ray_sym_vec_domain(v);
    r->raw_ok = r->dom ? ray_sym_domain_raw_pin(r->dom, &r->raw) : false;
    if (r->raw_ok && want) ray_sym_domain_raw_want_vec(&r->raw, v);
    r->runtime = !r->dom || r->dom == ray_sym_runtime_domain();
}

/* The strings at positions pos[0..n) (n <= SYM_READ_BLOCK). */
#define SYM_READ_BLOCK 256
static void sym_reader_at(const sym_reader_t* r, int64_t pos, const char** sp, size_t* sl);
static void sym_reader_block(const sym_reader_t* r, const int64_t* pos, int n,
                             const char** sp, size_t* sl) {
    if (r->runtime) {
        ray_t* atoms[SYM_READ_BLOCK];
        ray_sym_str_batch(pos, n, atoms);
        for (int i = 0; i < n; i++) {
            if (!atoms[i]) { sp[i] = ""; sl[i] = 0; continue; }
            sp[i] = ray_str_ptr(atoms[i]);
            sl[i] = ray_str_len(atoms[i]);
        }
        return;
    }
    /* a file's entries: plain ones only (a compressed entry's bytes live in
     * the thread's ring until its next few reads — callers with such a
     * domain read one at a time) */
    for (int i = 0; i < n; i++) sym_reader_at(r, pos[i], &sp[i], &sl[i]);
}

static void sym_reader_done(sym_reader_t* r) {
    if (r->raw_ok) ray_sym_domain_raw_unpin(r->dom);
}

/* The string at position `pos` of the vector's domain ("" when absent). */
static void sym_reader_at(const sym_reader_t* r, int64_t pos,
                          const char** sp, size_t* sl) {
    if (r->raw_ok && pos >= 0 && pos < r->raw.count) {
        const char* p = ray_sym_domain_raw_str(&r->raw, pos, sl);
        if (p) { *sp = p; return; }
    }
    ray_t* atom = ray_sym_domain_str(r->dom, pos);
    if (!atom) { *sp = ""; *sl = 0; return; }
    *sp = ray_str_ptr(atom);
    *sl = ray_str_len(atom);
}

/* ---- a string function of a SYM column, once per distinct code ----------
 * UPPER / LOWER / TRIM, SUBSTR at scalar bounds, REPLACE (constant pattern
 * and replacement) and CONCAT of one SYM column with constants are
 * functions of the cell's string alone, so the rows only say WHICH entries
 * of the input's domain take part: a parallel pass marks the codes the rows
 * name (a bit per domain position), the marked entries are transformed in
 * rank order (parallel, in chunks of bounded bytes) and interned as a batch
 * into a domain of the result's own (ray_sym_domain_new; the batch dedupes,
 * so entries that map to one string — "ABC" and "abc" under lower — share
 * one position), and a last parallel pass maps each row through rank →
 * position.  The global table never grows by a derived value (the
 * derived-key path of group-by, query.c, keeps its keys the same way), and
 * the function runs K times for K distinct codes, not once per row.
 * Width: the narrowest that holds the result's dictionary.
 * A few distinct results (SYM_MAP_GLOBAL_MAX: a country or language
 * column, a substring that few share) are then interned into the global
 * table, as the row loop did, and the result is in the runtime domain: the
 * growth is bounded by the constant, and what reads the result next — a
 * compare with another such column, a group — takes its same-domain path.
 *
 * What keeps the passes no costlier than the work they save:
 *  - a domain of more than 64 positions per row (a few rows of a column
 *    over a large global table): the bitmap and the passes over it would
 *    cost more than the rows, so the ROWS are the entries — no mark, no
 *    rank, no domain-sized memory (sym-map-row-runs);
 *  - each task remembers the last results it made (and, over rows, the
 *    codes it read) by hash slot, so a result many entries share — a short
 *    prefix of a many-valued column — is interned once per task, not once
 *    per entry; the batch then carries only the first of each;
 *  - SUBSTR of at most SYM_MAP_FIXED_MAX bytes gives every entry that much
 *    room: no pass reads the lengths first;
 *  - when every entry maps to its own string (trim of trimmed text, lower
 *    of lowercase) the column itself is the result: nothing is interned
 *    (sym-map-same-runs).  Chunks are interned only once an entry has
 *    changed; one that changes after unchanged chunks cuts them again.
 * 1 when served, 0 when not (a code outside the domain, no memory: the
 * caller runs its row loop, as before), -1 cancelled. */
#define SYM_MAP_MIN_ROWS   4096                    /* below: the row loop (bounded interns, no bitmap of the domain) */
#define SYM_MAP_GLOBAL_MAX 256                     /* distinct results interned globally, not into a domain of their own */
#define SYM_MAP_CHUNK      ((int64_t)1 << 20)      /* ranks per intern batch */
#define SYM_MAP_CHUNK_BYTES ((int64_t)64 << 20)    /* output bytes per intern batch */
#define SYM_MAP_FIXED_MAX  64                      /* SUBSTR of at most this many bytes: each entry's room is its length */
#define SYM_MAP_SEEN       512                     /* per task: results (and codes) remembered, by hash slot */

/* The function: its opcode and constant arguments. */
typedef struct {
    uint16_t    opc;          /* OP_UPPER, OP_LOWER, OP_TRIM, OP_SUBSTR, OP_REPLACE, OP_CONCAT */
    int64_t     st, ln;       /* SUBSTR: 0-based start; ln < 0: to the end */
    const char* from; size_t from_len;   /* REPLACE */
    const char* to;   size_t to_len;
    const char* pre;  size_t pre_len;    /* CONCAT: the constants before and after the column */
    const char* post; size_t post_len;
} sym_map_op_t;

/* A bound on the output's bytes from the input's length: the length pass
 * sizes the chunk buffer by it without reading the strings. */
static inline uint64_t sym_map_bound(const sym_map_op_t* m, uint64_t sl) {
    switch (m->opc) {
        case OP_CONCAT:  return sl + m->pre_len + m->post_len;
        case OP_REPLACE:
            /* every from_len bytes a match replaced by to_len (the row loop's worst) */
            if (m->from_len > 0 && m->to_len > m->from_len)
                return (sl / m->from_len) * m->to_len + sl % m->from_len;
            return sl;
        case OP_SUBSTR: {
            /* exact: what sym_map_apply cuts */
            if ((uint64_t)m->st >= sl) return 0;
            uint64_t rest = sl - (uint64_t)m->st;
            return m->ln < 0 || (uint64_t)m->ln > rest ? rest : (uint64_t)m->ln;
        }
        default:         return sl;
    }
}

/* The function of one string, written into `out` (at least
 * sym_map_bound(sl) bytes); its length. */
static inline size_t sym_map_apply(const sym_map_op_t* m, const char* sp, size_t sl, char* out) {
    switch (m->opc) {
        case OP_UPPER:
            for (size_t j = 0; j < sl; j++) out[j] = (char)toupper((unsigned char)sp[j]);
            return sl;
        case OP_LOWER:
            for (size_t j = 0; j < sl; j++) out[j] = (char)tolower((unsigned char)sp[j]);
            return sl;
        case OP_TRIM: {
            size_t start = 0, end = sl;
            while (start < sl && isspace((unsigned char)sp[start])) start++;
            while (end > start && isspace((unsigned char)sp[end - 1])) end--;
            memcpy(out, sp + start, end - start);
            return end - start;
        }
        case OP_SUBSTR: {
            if ((uint64_t)m->st >= sl) return 0;
            int64_t ln = m->ln;
            if (ln < 0 || ln > (int64_t)(sl - (size_t)m->st)) ln = (int64_t)sl - m->st;
            memcpy(out, sp + m->st, (size_t)ln);
            return (size_t)ln;
        }
        case OP_REPLACE: {
            size_t bi = 0;
            for (size_t j = 0; j < sl; ) {
                if (m->from_len > 0 && j + m->from_len <= sl && memcmp(sp + j, m->from, m->from_len) == 0) {
                    memcpy(out + bi, m->to, m->to_len); bi += m->to_len;
                    j += m->from_len;
                } else {
                    out[bi++] = sp[j++];
                }
            }
            return bi;
        }
        default: {   /* OP_CONCAT */
            memcpy(out, m->pre, m->pre_len);
            memcpy(out + m->pre_len, sp, sl);
            memcpy(out + m->pre_len + sl, m->post, m->post_len);
            return m->pre_len + sl + m->post_len;
        }
    }
}

typedef struct {
    sym_reader_t   rd;
    const sym_map_op_t* m;
    bool           by_row;    /* the entries are the rows, not the marked codes */
    bool           serial;    /* the mark runs on this thread alone: plain stores */
    bool           slice;     /* SUBSTR / TRIM over strings that stay put: the result is a slice of the entry's own bytes, nothing copied */
    int64_t        fixed;     /* >= 0: every entry's room (SUBSTR of a short length); no olen, no off */
    uint64_t*      bm;        /* codes present, a bit per domain position */
    int64_t        words;
    int64_t        dn;
    ray_pool_t*    pool;
    _Atomic(int)   bad;       /* a code outside the domain */
    const int32_t* base;      /* rank of each word's first set bit */
    uint32_t*      olen;      /* [K] the bound on the entry's output, by rank */
    /* the chunk of ranks [r0, r0 + n) over words [w0, w1) (rows: ranks are rows) */
    int64_t        w0, r0;
    const uint64_t* off;      /* [n + 1] byte offset of each rank's output in `bytes` */
    char*          bytes;
    const char**   strs;
    size_t*        lens;
    uint32_t*      hashes;
    int32_t*       rep;       /* [n] the earlier entry of the chunk whose result this one repeats, or itself */
    _Atomic(int64_t) dups;    /* entries of the chunk that repeat an earlier one */
    _Atomic(int)   changed;   /* an entry's result differs from its own string */
    const int32_t* ids;       /* result position by rank */
    const int32_t* gmap;      /* NULL, or the global id of each result position */
    void*          dst;
    uint8_t        dst_attrs;
} sym_map_ctx_t;

/* What one task remembers: a result by its hash slot, a code by its own. */
typedef struct { uint32_t h; int32_t k; } sym_map_seen_t;
typedef struct { int64_t code; int32_t k; } sym_map_seen_code_t;

static void sym_map_mark(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    const void* base = ray_data(c->rd.v);
    uint8_t attrs = c->rd.v->attrs;
    uint64_t* bm = c->bm;
    for (int64_t i = lo; i < hi; i++) {
        if (((i - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 && pool_cancelled(c->pool)) return;
        int64_t pos = ray_read_sym(base, i, RAY_SYM, attrs);
        if (pos < 0 || pos >= c->dn) { atomic_store_explicit(&c->bad, 1, memory_order_relaxed); return; }
        uint64_t bit = (uint64_t)1 << (pos & 63);
        if (c->serial) bm[pos >> 6] |= bit;
        else if (!(__atomic_load_n(&bm[pos >> 6], __ATOMIC_RELAXED) & bit))
            __atomic_fetch_or(&bm[pos >> 6], bit, __ATOMIC_RELAXED);
    }
}

static inline uint32_t sym_map_olen(const sym_map_op_t* m, uint64_t sl) {
    uint64_t b = sym_map_bound(m, sl);
    return b > UINT32_MAX ? UINT32_MAX : (uint32_t)b;
}

/* The passes over the marked entries are dispatched in UNITS of eight
 * positions (a byte of the bitmap), so a vocabulary of a million codes
 * splits into tasks of RAY_MORSEL_ELEMS units (8192 entries), not two
 * tasks of half the words each.  A task's range is a whole number of
 * grains, each a multiple of eight units (ray_pool_dispatch_grain's
 * contract), and the unit count a multiple of eight: the words a range
 * covers are whole, [lo / 8, hi / 8). */
#define SYM_MAP_UNIT_LOG 3

static void sym_map_run_units(ray_pool_t* pool, void (*fn)(void*, uint32_t, int64_t, int64_t),
                              sym_map_ctx_t* c, int64_t n_units) {
    if (ray_pool_par_dispatch_ok(pool, n_units << SYM_MAP_UNIT_LOG, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch_grain(pool, fn, c, n_units, RAY_MORSEL_ELEMS);
    else
        fn(c, 0, 0, n_units);
}

/* The strings at positions ids[0..n) (n <= 64): a file's from its mapping,
 * the global table's in a block under its lock, any other's one by one. */
static inline void sym_map_read(const sym_map_ctx_t* c, const int64_t* ids, int n,
                                const char** sp, size_t* sl) {
    if (c->rd.runtime) sym_reader_block(&c->rd, ids, n, sp, sl);
    else for (int j = 0; j < n; j++) sym_reader_at(&c->rd, ids[j], &sp[j], &sl[j]);
}

/* The bound on each marked entry's output, by rank: a file's lengths from
 * its index (no string read), any other's from its atom.  Over units. */
static void sym_map_len(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    int64_t w0 = lo >> SYM_MAP_UNIT_LOG, w1 = (hi + 7) >> SYM_MAP_UNIT_LOG;
    for (int64_t w = w0; w < w1; w++) {
        if (((w - w0) & 63) == 0 && pool_cancelled(c->pool)) return;
        uint64_t bits = c->bm[w];
        if (!bits) continue;
        int64_t k = c->base[w];
        int64_t ids[64]; const char* sp[64]; size_t sl[64];
        int n = 0;
        while (bits) { ids[n++] = w * 64 + __builtin_ctzll(bits); bits &= bits - 1; }
        if (c->rd.raw_ok && ids[n - 1] < c->rd.raw.count) {
            for (int j = 0; j < n; j++, k++) {
                int64_t l = ray_sym_domain_raw_len(&c->rd.raw, ids[j]);
                c->olen[k] = sym_map_olen(c->m, l < 0 ? 0 : (uint64_t)l);
            }
            continue;
        }
        // cppcheck-suppress uninitvar // bits is nonzero here, so the loop above fills ids[0, n)
        sym_map_read(c, ids, n, sp, sl);
        for (int j = 0; j < n; j++, k++) c->olen[k] = sym_map_olen(c->m, sl[j]);
    }
}

/* The same over rows: entry k is row k, its code checked against the
 * domain here (no mark pass did). */
static void sym_map_len_rows(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    const void* base = ray_data(c->rd.v);
    uint8_t attrs = c->rd.v->attrs;
    for (int64_t b0 = lo; b0 < hi; b0 += 64) {
        if (((b0 - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 && pool_cancelled(c->pool)) return;
        int n = (int)(hi - b0 < 64 ? hi - b0 : 64);
        int64_t ids[64]; const char* sp[64]; size_t sl[64];
        /* b0 < hi, so n >= 1: the fill runs at least once (written so,
         * the read below takes ids[0, n) all filled) */
        int j = 0;
        do {
            ids[j] = ray_read_sym(base, b0 + j, RAY_SYM, attrs);
            if (ids[j] < 0 || ids[j] >= c->dn) { atomic_store_explicit(&c->bad, 1, memory_order_relaxed); return; }
        } while (++j < n);
        sym_map_read(c, ids, n, sp, sl);
        for (int j = 0; j < n; j++) c->olen[b0 + j] = sym_map_olen(c->m, sl[j]);
    }
}

/* Chunk entry k (from the chunk's first rank) of string sp[0..sl): the
 * result at its offset in `bytes`, the batch's pointer, length and hash,
 * and `rep` — an earlier entry of this task with the same result (its
 * slot in `seen`), or k itself.  An entry whose output would not fit its
 * room (the bound is exact or larger; only a 4 GB string is clipped) is
 * cut at it. */
static inline bool sym_map_eq(const char* a, const char* b, size_t n) {
    if (n > 16) return memcmp(a, b, n) == 0;
    for (size_t j = 0; j < n; j++) if (a[j] != b[j]) return false;
    return true;
}

static inline void sym_map_one(sym_map_ctx_t* c, int64_t k, const char* sp, size_t sl,
                               sym_map_seen_t* seen, int64_t* dups, bool* changed) {
    const char* res;
    size_t ol;
    if (c->slice) {
        /* the cut of the entry's own bytes, as sym_map_apply takes it */
        size_t from = 0, end = sl;
        if (c->m->opc == OP_TRIM) {
            while (from < sl && isspace((unsigned char)sp[from])) from++;
            while (end > from && isspace((unsigned char)sp[end - 1])) end--;
        } else {
            from = (uint64_t)c->m->st >= sl ? sl : (size_t)c->m->st;
            end = from + (size_t)sym_map_bound(c->m, sl);
        }
        res = sp + from;
        ol = end - from;
        if (!*changed && ol != sl) *changed = true;
    } else {
        char* out;
        size_t room;
        if (c->fixed >= 0) {
            out = c->bytes + k * c->fixed;
            room = (size_t)c->fixed;
        } else {
            out = c->bytes + c->off[k];
            room = (size_t)(c->off[k + 1] - c->off[k]);
        }
        size_t l = sl;
        while (l > 0 && sym_map_bound(c->m, l) > room) l--;
        ol = sym_map_apply(c->m, sp, l, out);
        res = out;
        if (!*changed && (ol != sl || !sym_map_eq(out, sp, ol))) *changed = true;
    }
    uint32_t h = (uint32_t)ray_hash_bytes(res, ol);
    c->strs[k] = res;
    c->lens[k] = ol;
    c->hashes[k] = h;
    sym_map_seen_t* s = &seen[h & (SYM_MAP_SEEN - 1)];
    int32_t q = s->k;
    if (q >= 0 && s->h == h && c->lens[q] == ol && sym_map_eq(c->strs[q], res, ol)) {
        c->rep[k] = q;
        (*dups)++;
    } else {
        s->h = h;
        s->k = (int32_t)k;
        c->rep[k] = (int32_t)k;
    }
}

static inline void sym_map_task_done(sym_map_ctx_t* c, int64_t dups, bool changed) {
    if (dups) atomic_fetch_add_explicit(&c->dups, dups, memory_order_relaxed);
    if (changed) atomic_store_explicit(&c->changed, 1, memory_order_relaxed);
}

/* The chunk's marked entries transformed.  A compressed file's entries are
 * decoded one at a time (the thread's ring holds few), any other's read in
 * blocks.  Over the chunk's units, from the chunk's first word. */
static void sym_map_cut(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    bool one_at_a_time = c->rd.raw_ok && c->rd.raw.z;
    sym_map_seen_t seen[SYM_MAP_SEEN];
    for (int i = 0; i < SYM_MAP_SEEN; i++) seen[i].k = -1;
    int64_t dups = 0;
    bool changed = false;
    int64_t w0 = c->w0 + (lo >> SYM_MAP_UNIT_LOG), w1 = c->w0 + ((hi + 7) >> SYM_MAP_UNIT_LOG);
    for (int64_t w = w0; w < w1; w++) {
        if (((w - w0) & 63) == 0 && pool_cancelled(c->pool)) return;
        uint64_t bits = c->bm[w];
        if (!bits) continue;
        int64_t k = (int64_t)c->base[w] - c->r0;
        int64_t ids[64]; const char* sp[64]; size_t sl[64];
        int n = 0;
        while (bits) { ids[n++] = w * 64 + __builtin_ctzll(bits); bits &= bits - 1; }
        if (!one_at_a_time) {
            // cppcheck-suppress uninitvar // bits is nonzero here, so the loop above fills ids[0, n)
            sym_reader_block(&c->rd, ids, n, sp, sl);
        }
        for (int j = 0; j < n; j++, k++) {
            if (one_at_a_time) sym_reader_at(&c->rd, ids[j], &sp[j], &sl[j]);
            sym_map_one(c, k, sp[j], sl[j], seen, &dups, &changed);
        }
    }
    sym_map_task_done(c, dups, changed);
}

/* The same over the chunk's rows.  A code the task read before takes that
 * entry's result without reading the string again. */
static void sym_map_cut_rows(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    const void* base = ray_data(c->rd.v);
    uint8_t attrs = c->rd.v->attrs;
    bool one_at_a_time = c->rd.raw_ok && c->rd.raw.z;
    sym_map_seen_t seen[SYM_MAP_SEEN];
    sym_map_seen_code_t codes[SYM_MAP_SEEN];
    for (int i = 0; i < SYM_MAP_SEEN; i++) { seen[i].k = -1; codes[i].k = -1; }
    int64_t dups = 0;
    bool changed = false;
    for (int64_t b0 = lo; b0 < hi; b0 += 64) {
        if (((b0 - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 && pool_cancelled(c->pool)) return;
        int64_t b1 = hi - b0 < 64 ? hi : b0 + 64;
        int64_t ids[64], ks[64]; const char* sp[64]; size_t sl[64];
        int n = 0;
        for (int64_t k = b0; k < b1; k++) {
            int64_t pos = ray_read_sym(base, c->r0 + k, RAY_SYM, attrs);
            if (pos < 0 || pos >= c->dn) { atomic_store_explicit(&c->bad, 1, memory_order_relaxed); return; }
            sym_map_seen_code_t* s = &codes[(uint64_t)pos & (SYM_MAP_SEEN - 1)];
            if (s->k >= 0 && s->code == pos) {
                int32_t q = c->rep[s->k];
                c->rep[k] = q;
                c->strs[k] = c->strs[q];
                c->lens[k] = c->lens[q];
                c->hashes[k] = c->hashes[q];
                dups++;
                continue;
            }
            ids[n] = pos;
            ks[n++] = k;
        }
        if (n == 0) continue;
        if (!one_at_a_time) sym_map_read(c, ids, n, sp, sl);
        for (int j = 0; j < n; j++) {
            if (one_at_a_time) sym_reader_at(&c->rd, ids[j], &sp[j], &sl[j]);
            sym_map_one(c, ks[j], sp[j], sl[j], seen, &dups, &changed);
            sym_map_seen_code_t* s = &codes[(uint64_t)ids[j] & (SYM_MAP_SEEN - 1)];
            s->code = ids[j];
            s->k = (int32_t)ks[j];
        }
    }
    sym_map_task_done(c, dups, changed);
}

static void sym_map_fill(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sym_map_ctx_t* c = (sym_map_ctx_t*)vctx;
    const void* base = ray_data(c->rd.v);
    uint8_t attrs = c->rd.v->attrs;
    const uint64_t* bm = c->bm;
    const int32_t* rank0 = c->base;
    const int32_t* ids = c->ids;
    uint8_t w = (uint8_t)(c->dst_attrs & RAY_SYM_W_MASK);
#define SYM_MAP_FILL_LOOP(T)                                                          \
    do {                                                                              \
        T* d = (T*)c->dst;                                                            \
        if (c->by_row) {                                                              \
            if (c->gmap) for (int64_t i = lo; i < hi; i++) d[i] = (T)c->gmap[ids[i]];  \
            else         for (int64_t i = lo; i < hi; i++) d[i] = (T)ids[i];          \
            break;                                                                    \
        }                                                                             \
        for (int64_t i = lo; i < hi; i++) {                                           \
            if (((i - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 && pool_cancelled(c->pool)) return; \
            int64_t pos = ray_read_sym(base, i, RAY_SYM, attrs);                      \
            int64_t wd = pos >> 6;                                                    \
            uint64_t below = bm[wd] & (((uint64_t)1 << (pos & 63)) - 1);              \
            int32_t v = ids[rank0[wd] + __builtin_popcountll(below)];                 \
            d[i] = (T)(c->gmap ? c->gmap[v] : v);                                      \
        }                                                                             \
    } while (0)
    if (w == RAY_SYM_W8)       SYM_MAP_FILL_LOOP(uint8_t);
    else if (w == RAY_SYM_W16) SYM_MAP_FILL_LOOP(uint16_t);
    else if (w == RAY_SYM_W32) SYM_MAP_FILL_LOOP(uint32_t);
    else                       SYM_MAP_FILL_LOOP(int64_t);
#undef SYM_MAP_FILL_LOOP
}

static void sym_map_run(ray_pool_t* pool, void (*fn)(void*, uint32_t, int64_t, int64_t),
                        sym_map_ctx_t* c, int64_t n) {
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, fn, c, n);
    else                                                           fn(c, 0, 0, n);
}

/* Runs of the per-code path that served (O(1)); (.sys.mem)'s sym-map-runs,
 * so a test can assert how many times a query transformed a column; of
 * them, the runs over rows (sym-map-row-runs) and the runs that returned
 * the column itself (sym-map-same-runs). */
static _Atomic(int64_t) ray_string_sym_map_runs_ctr = 0;
static _Atomic(int64_t) ray_string_sym_map_row_runs_ctr = 0;
static _Atomic(int64_t) ray_string_sym_map_same_runs_ctr = 0;
int64_t ray_string_sym_map_runs(void) {
    return atomic_load_explicit(&ray_string_sym_map_runs_ctr, memory_order_relaxed);
}
int64_t ray_string_sym_map_row_runs(void) {
    return atomic_load_explicit(&ray_string_sym_map_row_runs_ctr, memory_order_relaxed);
}
int64_t ray_string_sym_map_same_runs(void) {
    return atomic_load_explicit(&ray_string_sym_map_same_runs_ctr, memory_order_relaxed);
}

/* The rank of unit u's first entry (K past the last unit). */
static inline int64_t sym_map_rank(const sym_map_ctx_t* c, int64_t u, int64_t units, int64_t K) {
    if (u >= units) return K;
    return c->by_row ? u : (int64_t)c->base[u];
}

static int sym_map_by_code(ray_t* input, const sym_map_op_t* m, ray_t** out) {
    int64_t nrows = input->len;
    ray_pool_t* pool = ray_pool_get();
    sym_map_ctx_t c;
    memset(&c, 0, sizeof c);
    sym_reader_init(&c.rd, input, false);
    c.m = m;
    int rc = 0;
    ray_t *bm_hdr = NULL, *base_hdr = NULL, *olen_hdr = NULL, *ids_hdr = NULL,
          *chunk_hdr = NULL, *off_hdr = NULL, *bytes_hdr = NULL;
    struct ray_sym_domain_s* kdom = NULL;
    c.dn = ray_sym_domain_count(c.rd.dom);
    if (c.dn <= 0 || c.dn > ((int64_t)1 << 31)) goto out;
    c.words = (c.dn + 63) >> 6;
    c.pool  = pool;
    /* a cut of the entry's own bytes needs no room of its own while those
     * bytes stay put (not a compressed file's, decoded into a ring) */
    c.slice = (m->opc == OP_SUBSTR || m->opc == OP_TRIM) && !(c.rd.raw_ok && c.rd.raw.z);
    c.fixed = c.slice ? 0
            : m->opc == OP_SUBSTR && m->ln >= 0 && m->ln <= SYM_MAP_FIXED_MAX ? m->ln : -1;
    atomic_init(&c.bad, 0);
    atomic_init(&c.dups, 0);
    atomic_init(&c.changed, 0);
    /* a domain of more than 64 positions per row: its bitmap and the
     * passes over it would outweigh the rows, which are then the entries */
    c.by_row = c.words > nrows;
    int64_t K, units;
    if (c.by_row) {
        K = units = nrows;
        if (K > INT32_MAX) goto out;
        if (c.rd.raw_ok) ray_sym_domain_raw_want_vec(&c.rd.raw, input);
    } else {
        c.bm = (uint64_t*)scratch_calloc(&bm_hdr, (size_t)c.words * sizeof(uint64_t));
        if (!c.bm) goto out;
        c.serial = !ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD);
        sym_map_run(pool, sym_map_mark, &c, nrows);
        ray_profile_tick("sym map: codes marked");
        if (pool_cancelled(pool)) { rc = -1; goto out; }
        if (atomic_load_explicit(&c.bad, memory_order_relaxed)) goto out;
        /* the entries the passes below read, before they read them */
        if (c.rd.raw_ok) ray_sym_domain_raw_want_marked(&c.rd.raw, c.bm, c.dn);
        int32_t* base = (int32_t*)scratch_alloc(&base_hdr, (size_t)c.words * sizeof(int32_t));
        if (!base) goto out;
        K = 0;
        for (int64_t w = 0; w < c.words; w++) { base[w] = (int32_t)K; K += __builtin_popcountll(c.bm[w]); }
        if (K <= 0 || K > INT32_MAX) goto out;
        c.base = base;
        units = c.words;
    }
    if (c.fixed < 0) {
        c.olen = (uint32_t*)scratch_alloc(&olen_hdr, (size_t)K * sizeof(uint32_t));
        if (!c.olen) goto out;
        if (c.by_row) sym_map_run(pool, sym_map_len_rows, &c, nrows);
        else          sym_map_run_units(pool, sym_map_len, &c, c.words << SYM_MAP_UNIT_LOG);
        ray_profile_tick("sym map: lengths read");
        if (pool_cancelled(pool)) { rc = -1; goto out; }
        if (atomic_load_explicit(&c.bad, memory_order_relaxed)) goto out;
    }
    int32_t* ids = (int32_t*)scratch_alloc(&ids_hdr, (size_t)K * sizeof(int32_t));
    if (!ids) goto out;
    int64_t cap = K < SYM_MAP_CHUNK ? K : SYM_MAP_CHUNK;    /* ranks a chunk holds at most */
    /* the 8-byte arrays first, so each stays aligned whatever `cap` is */
    size_t per = sizeof(const char*) + sizeof(int64_t) + sizeof(size_t) + sizeof(uint32_t) + sizeof(int32_t);
    char* chunk = (char*)scratch_alloc(&chunk_hdr, (size_t)cap * per);
    if (!chunk) goto out;
    c.strs   = (const char**)chunk;
    int64_t* pos = (int64_t*)(c.strs + cap);
    c.lens   = (size_t*)(pos + cap);
    c.hashes = (uint32_t*)(c.lens + cap);
    c.rep    = (int32_t*)(c.hashes + cap);
    uint64_t* off = NULL;
    if (c.fixed < 0) {
        off = (uint64_t*)scratch_alloc(&off_hdr, (size_t)(cap + 1) * sizeof(uint64_t));
        if (!off) goto out;
    }
    c.off = off;
    kdom = ray_sym_domain_new();
    if (!kdom) goto out;
    /* chunks of whole units: at most SYM_MAP_CHUNK ranks and about
     * SYM_MAP_CHUNK_BYTES of output each (one word may exceed either).
     * While every entry so far maps to its own string, nothing is
     * interned: `same` ends either with the column as the result or at
     * the first change, which cuts the chunks before it again. */
    bool same = true;
    int64_t u0 = 0;
    size_t bytes_cap = 0;
    while (u0 < units) {
        int64_t r0 = sym_map_rank(&c, u0, units, K), u1 = u0;
        uint64_t nb = 0;
        int64_t n = 0;
        if (c.by_row && c.fixed >= 0) {
            n = K - r0 < SYM_MAP_CHUNK ? K - r0 : SYM_MAP_CHUNK;
            u1 = u0 + n;
            nb = (uint64_t)n * (uint64_t)c.fixed;
        } else {
            for (;;) {
                int64_t ra = sym_map_rank(&c, u1, units, K), r1 = sym_map_rank(&c, u1 + 1, units, K);
                uint64_t wb = 0;
                if (c.fixed >= 0) wb = (uint64_t)(r1 - ra) * (uint64_t)c.fixed;
                else for (int64_t r = ra; r < r1; r++) wb += c.olen[r];
                if (u1 > u0 && (r1 - r0 > SYM_MAP_CHUNK || nb + wb > (uint64_t)SYM_MAP_CHUNK_BYTES)) break;
                nb += wb; n = r1 - r0; u1++;
                if (u1 >= units || n >= SYM_MAP_CHUNK || nb >= (uint64_t)SYM_MAP_CHUNK_BYTES) break;
            }
        }
        if (n > 0) {
            if (nb + 1 > bytes_cap) {
                if (bytes_hdr) scratch_free(bytes_hdr);
                bytes_hdr = NULL;
                bytes_cap = (size_t)nb + 1;
                c.bytes = (char*)scratch_alloc(&bytes_hdr, bytes_cap);
                if (!c.bytes) goto out;
            }
            if (off) {
                off[0] = 0;
                for (int64_t r = 0; r < n; r++) off[r + 1] = off[r] + c.olen[r0 + r];
            }
            c.w0 = u0; c.r0 = r0;
            atomic_store_explicit(&c.dups, 0, memory_order_relaxed);
            if (c.by_row) sym_map_run(pool, sym_map_cut_rows, &c, n);
            else          sym_map_run_units(pool, sym_map_cut, &c, (u1 - u0) << SYM_MAP_UNIT_LOG);
            ray_profile_tick("sym map: chunk transformed");
            if (pool_cancelled(pool)) { rc = -1; goto out; }
            if (atomic_load_explicit(&c.bad, memory_order_relaxed)) goto out;
            if (same) {
                if (!atomic_load_explicit(&c.changed, memory_order_relaxed)) { u0 = u1; continue; }
                same = false;
                if (u0 > 0) { u0 = 0; continue; }   /* the unchanged chunks before: cut again, to intern */
            }
            /* the first entry of each result only, when repeats are many:
             * rep becomes each entry's index among them */
            int64_t dups = atomic_load_explicit(&c.dups, memory_order_relaxed);
            bool compact = dups > 0 && dups >= n / 8;
            int64_t nu = n;
            if (compact) {
                nu = 0;
                for (int64_t k = 0; k < n; k++) {
                    int32_t q = c.rep[k];
                    if (q == k) {
                        c.strs[nu] = c.strs[k]; c.lens[nu] = c.lens[k]; c.hashes[nu] = c.hashes[k];
                        c.rep[k] = (int32_t)nu++;
                    } else {
                        c.rep[k] = c.rep[q];
                    }
                }
            }
            if (!ray_sym_domain_intern_batch(kdom, nu, c.strs, c.lens, c.hashes, pos)) {
                rc = pool_cancelled(pool) ? -1 : 0;
                goto out;
            }
            ray_profile_tick("sym map: chunk interned");
            for (int64_t j = 0; j < nu; j++)
                if (pos[j] < 0 || pos[j] > INT32_MAX) goto out;
            if (compact) for (int64_t j = 0; j < n; j++) ids[r0 + j] = (int32_t)pos[c.rep[j]];
            else         for (int64_t j = 0; j < n; j++) ids[r0 + j] = (int32_t)pos[j];
        }
        u0 = u1;
    }
    if (same) {
        /* every entry maps to its own string: the column is the result */
        atomic_fetch_add_explicit(&ray_string_sym_map_runs_ctr, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&ray_string_sym_map_same_runs_ctr, 1, memory_order_relaxed);
        if (c.by_row) atomic_fetch_add_explicit(&ray_string_sym_map_row_runs_ctr, 1, memory_order_relaxed);
        ray_retain(input);
        *out = input;
        rc = 1;
        goto out;
    }
    c.ids = ids;
    /* few distinct results: runtime ids as the row loop wrote them (position
     * 0 is the seeded "", used or not) */
    int64_t kc = ray_sym_domain_count(kdom);
    bool global = kc <= SYM_MAP_GLOBAL_MAX + 1;
    int32_t gmap[SYM_MAP_GLOBAL_MAX + 1];
    if (global) {
        for (int64_t q = 0; q < kc; q++) {
            ray_t* str = ray_sym_domain_str(kdom, q);
            int64_t id = str ? ray_sym_intern(ray_str_ptr(str), ray_str_len(str)) : -1;
            if (id < 0 || id > INT32_MAX) goto out;
            gmap[q] = (int32_t)id;
        }
        c.gmap = gmap;   /* the fill writes each row's global id */
    }
    {
        /* W64 for runtime ids, as the row loop wrote them; a domain of the
         * result's own at the narrowest width that holds it */
        uint8_t w = global ? RAY_SYM_W64 : ray_sym_dict_width(kc);
        ray_t* res = ray_sym_vec_new(w, nrows);
        if (!res || RAY_IS_ERR(res)) { if (res) ray_error_free(res); goto out; }
        res->len = nrows;
        if (!global) {
            /* the result owns the dictionary (the ref ray_sym_domain_new gave) */
            ray_sym_domain_release(res->sym_domain);
            res->sym_domain = kdom;
            kdom = NULL;
        }
        c.dst = ray_data(res);
        c.dst_attrs = res->attrs;
        sym_map_run(pool, sym_map_fill, &c, nrows);
        ray_profile_tick("sym map: rows filled");
        if (pool_cancelled(pool)) { ray_release(res); rc = -1; goto out; }
        atomic_fetch_add_explicit(&ray_string_sym_map_runs_ctr, 1, memory_order_relaxed);
        if (c.by_row) atomic_fetch_add_explicit(&ray_string_sym_map_row_runs_ctr, 1, memory_order_relaxed);
        *out = res;
        rc = 1;
    }
out:
    if (kdom) ray_sym_domain_release(kdom);
    sym_reader_done(&c.rd);
    if (bytes_hdr) scratch_free(bytes_hdr);
    if (off_hdr) scratch_free(off_hdr);
    if (chunk_hdr) scratch_free(chunk_hdr);
    if (ids_hdr) scratch_free(ids_hdr);
    if (olen_hdr) scratch_free(olen_hdr);
    if (base_hdr) scratch_free(base_hdr);
    if (bm_hdr) scratch_free(bm_hdr);
    return rc;
}

/* The by-code path for a SYM column of enough rows: *res set and 1 when it
 * served, -1 cancelled, 0 when the caller runs its row loop. */
static int sym_map_column(ray_t* input, const sym_map_op_t* m, ray_t** res) {
    if (input->type != RAY_SYM || input->len < SYM_MAP_MIN_ROWS) return 0;
    return sym_map_by_code(input, m, res);
}

/* UPPER / LOWER / TRIM — unary SYM/STR → SYM/STR */
ray_t* exec_string_unary(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    if (!input || RAY_IS_ERR(input)) return input;
    /* A literal (`(trim " ab")`) arrives as an atom, whose len field
     * aliases its payload: the loop below read that many rows past it.
     * The builtin answers an atom as one value.  A vector that is neither
     * STR nor SYM (a LIST or numeric column) goes to the builtin too: the
     * loop below would read its cells as symbol ids, where the builtin
     * gives the type error. */
    if (RAY_UNLIKELY(input->type < 0 || not_text_vec(input))) {
        ray_t* r = op->opcode == OP_UPPER ? ray_upper_fn(input)
                 : op->opcode == OP_LOWER ? ray_lower_fn(input)
                 :                          ray_trim_fn(input);
        ray_release(input);
        return r;
    }

    int64_t len = input->len;
    bool is_str = (input->type == RAY_STR);

    /* A SYM column: once per distinct code, into the result's own domain
     * (above).  A small one keeps the row loop: its interns are few, and
     * the bitmap of the domain is not paid. */
    {
        sym_map_op_t m = { .opc = op->opcode };
        ray_t* res = NULL;
        int rc = sym_map_column(input, &m, &res);
        if (rc != 0) {
            ray_release(input);
            return rc < 0 ? ray_error("cancel", NULL) : res;
        }
    }

    ray_t* result;
    if (is_str) {
        result = ray_vec_new(RAY_STR, len);
    } else {
        result = ray_vec_new(RAY_SYM, len);
    }
    if (!result || RAY_IS_ERR(result)) { ray_release(input); return result; }
    if (!is_str) result->len = len;
    int64_t* sym_dst = is_str ? NULL : (int64_t*)ray_data(result);

    const ray_str_t* str_elems = NULL;
    const char* str_pool = NULL;
    if (is_str) str_resolve(input, &str_elems, &str_pool);

    uint16_t opc = op->opcode;
    /* STR/SYM have no null — every row is a value. */
    for (int64_t i = 0; i < len; i++) {
        const char* sp; size_t sl;
        if (is_str) {
            sp = ray_str_t_ptr(&str_elems[i], str_pool);
            sl = str_elems[i].len;
        } else {
            sym_elem(input, i, &sp, &sl);
        }

        char sbuf[8192];
        char* buf = sbuf;
        ray_t* dyn_hdr = NULL;
        if (sl >= sizeof(sbuf)) {
            buf = (char*)scratch_alloc(&dyn_hdr, sl + 1);
            if (!buf) {
                ray_release(result);
                ray_release(input);
                return ray_error("oom", NULL);
            }
        }
        size_t out_len = sl;
        if (opc == OP_UPPER) {
            for (size_t j = 0; j < out_len; j++) buf[j] = (char)toupper((unsigned char)sp[j]);
        } else if (opc == OP_LOWER) {
            for (size_t j = 0; j < out_len; j++) buf[j] = (char)tolower((unsigned char)sp[j]);
        } else { /* OP_TRIM */
            size_t start = 0, end = sl;
            while (start < sl && isspace((unsigned char)sp[start])) start++;
            while (end > start && isspace((unsigned char)sp[end - 1])) end--;
            out_len = end - start;
            memcpy(buf, sp + start, out_len);
        }

        if (is_str) {
            ray_t* prev = result;
            result = ray_str_vec_append(result, buf, out_len);   /* plain: keeps the input for its own failure path (#1864) */
            if (RAY_IS_ERR(result)) { ray_release(prev); scratch_free(dyn_hdr); break; }
        } else {
            buf[out_len] = '\0';
            sym_dst[i] = ray_sym_intern(buf, out_len);
            if (sym_dst[i] < 0) {
                ray_release(result);
                result = ray_sym_intern_error(buf, out_len);
                scratch_free(dyn_hdr);
                break;
            }
        }
        scratch_free(dyn_hdr);
    }
    ray_release(input);
    return result;
}

typedef struct {
    sym_reader_t         rd;
    const char*          needle;
    size_t               needle_len;
    int64_t*             dst;
    ray_pool_t*          pool;
    _Atomic(int)         any_null;
} str_find_sym_ctx_t;

static void str_find_sym_task(void* vctx, uint32_t worker_id, int64_t lo, int64_t hi) {
    (void)worker_id;
    str_find_sym_ctx_t* c = (str_find_sym_ctx_t*)vctx;
    const void* base = ray_data(c->rd.v);
    uint8_t attrs = c->rd.v->attrs;
    bool any_null = false;
    if (!c->rd.runtime) {
        /* A file's strings one at a time: a compressed entry is decoded
         * into the thread's ring, good until the next few reads. */
        for (int64_t i = lo; i < hi; i++) {
            if (((i - lo) & (RAY_MORSEL_ELEMS - 1)) == 0 && pool_cancelled(c->pool)) return;
            const char* sp; size_t sl;
            sym_reader_at(&c->rd, ray_read_sym(base, i, RAY_SYM, attrs), &sp, &sl);
            size_t pos = 0;
            bool found = ray_str_find_literal(sp, sl, c->needle, c->needle_len, &pos);
            c->dst[i] = found ? (int64_t)pos : NULL_I64;
            if (!found) any_null = true;
        }
        if (any_null) atomic_store_explicit(&c->any_null, 1, memory_order_relaxed);
        return;
    }
    int64_t ids[SYM_READ_BLOCK];
    const char* sp[SYM_READ_BLOCK];
    size_t sl[SYM_READ_BLOCK];
    for (int64_t b = lo; b < hi; b += SYM_READ_BLOCK) {
        if (pool_cancelled(c->pool)) return;
        int n = (int)(hi - b < SYM_READ_BLOCK ? hi - b : SYM_READ_BLOCK);
        for (int j = 0; j < n; j++) ids[j] = ray_read_sym(base, b + j, RAY_SYM, attrs);
        sym_reader_block(&c->rd, ids, n, sp, sl);
        for (int j = 0; j < n; j++) {
            size_t pos = 0;
            bool found = ray_str_find_literal(sp[j], sl[j], c->needle, c->needle_len, &pos);
            c->dst[b + j] = found ? (int64_t)pos : NULL_I64;
            if (!found) any_null = true;
        }
    }
    if (any_null)
        atomic_store_explicit(&c->any_null, 1, memory_order_relaxed);
}

static bool exec_string_atom_arg(ray_t* x, const char** out, size_t* out_len) {
    if (x->type == -RAY_STR) {
        *out = ray_str_ptr(x);
        *out_len = ray_str_len(x);
        return true;
    }
    if (x->type == -RAY_SYM) {
        ray_t* s = ray_sym_str(x->i64);
        *out = s ? ray_str_ptr(s) : "";
        *out_len = s ? ray_str_len(s) : 0;
        return true;
    }
    return false;
}

ray_t* exec_str_find(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    ray_t* pat_v = exec_node(g, op_child(g, op, 1));
    if (!input || RAY_IS_ERR(input)) { if (pat_v && !RAY_IS_ERR(pat_v)) ray_release(pat_v); return input; }
    if (!pat_v || RAY_IS_ERR(pat_v)) { ray_release(input); return pat_v; }

    const char* pattern = NULL;
    size_t pattern_len = 0;
    if (!exec_string_atom_arg(pat_v, &pattern, &pattern_len)) {
        ray_release(input);
        ray_release(pat_v);
        return ray_error("type", "str-find: pattern must be string or symbol atom");
    }

    if (input->type != RAY_STR && input->type != RAY_SYM) {
        ray_release(input);
        ray_release(pat_v);
        return ray_error("type", "str-find: expected string or symbol vector");
    }

    int64_t nrows = input->len;
    ray_t* result = ray_vec_new(RAY_I64, nrows);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(input);
        ray_release(pat_v);
        return result ? result : ray_error("oom", NULL);
    }
    result->len = nrows;
    int64_t* dst = (int64_t*)ray_data(result);

    if (input->type == RAY_STR) {
        const ray_str_t* elems = NULL;
        const char* pool_data = NULL;
        str_resolve(input, &elems, &pool_data);
        ray_pool_t* pool = nrows >= RAY_PARALLEL_THRESHOLD ? ray_pool_get() : NULL;
        str_find_parts_ctx_t ctx = {
            .elems = elems,
            .pool_data = pool_data,
            .needle = pattern,
            .needle_len = pattern_len,
            .dst = dst,
            .pool = pool
        };
        atomic_init(&ctx.any_null, 0);

        if (pool && ray_pool_total_workers(pool) >= 2)
            ray_pool_dispatch(pool, str_find_parts_task, &ctx, nrows);
        else
            str_find_parts_task(&ctx, 0, 0, nrows);

        if (pool_cancelled(pool)) {
            ray_release(result);
            ray_release(input);
            ray_release(pat_v);
            return ray_error("cancel", NULL);
        }
        if (atomic_load_explicit(&ctx.any_null, memory_order_relaxed))
            result->attrs |= RAY_ATTR_HAS_NULLS;
        ray_release(input);
        ray_release(pat_v);
        return result;
    }

    /* SYM: the rows in parallel, each string read from its domain. */
    {
        ray_pool_t* pool = nrows >= RAY_PARALLEL_THRESHOLD ? ray_pool_get() : NULL;
        str_find_sym_ctx_t ctx = { .needle = pattern, .needle_len = pattern_len,
                                   .dst = dst, .pool = pool };
        sym_reader_init(&ctx.rd, input, true);
        atomic_init(&ctx.any_null, 0);
        if (pool && ray_pool_total_workers(pool) >= 2)
            ray_pool_dispatch(pool, str_find_sym_task, &ctx, nrows);
        else
            str_find_sym_task(&ctx, 0, 0, nrows);
        sym_reader_done(&ctx.rd);
        if (pool_cancelled(pool)) {
            ray_release(result);
            ray_release(input);
            ray_release(pat_v);
            return ray_error("cancel", NULL);
        }
        if (atomic_load_explicit(&ctx.any_null, memory_order_relaxed))
            result->attrs |= RAY_ATTR_HAS_NULLS;
    }
    ray_release(input);
    ray_release(pat_v);
    return result;
}


/* ============================================================================
 * A predicate or an integer of ONE SYM column's string, once per code
 *
 * `(if (like (lower URL) "*.htm*") 1 (like URL "*.php*") 2 3)`, `(strlen
 * URL)`, `(not (nil? (str-find URL "?")))`, `(- (strlen URL) (strlen
 * (replace URL "&" "")))`: a BOOL or I64 value computed from the string of
 * one SYM column alone (the rest constants) is a function of the cell's
 * code.  The rows mark the codes they name in a bitmap of the column's
 * domain (under a where:, the selected rows only), the marked entries are
 * evaluated in dictionary order — a parallel sweep over the bitmap, each
 * entry's string read once from the mapping (its length alone, from the
 * index, where the expression reads no byte), the whole expression run on
 * it at once: an `if` or `and` stops at its first answer, `lower`, `upper`,
 * `trim` and `replace` write into a buffer of the task, and nothing is
 * interned — and every row takes its entry's value by rank, read from a
 * byte or two a code where the values span few.  The values, and the
 * nulls, are the row-wise operators' own: the same glob matcher, string
 * search and transforms (sym_map_apply), an empty text is a null one (code
 * 0 of a domain, the seeded ""), and the I64 operators keep the null truth
 * table of expr_exec_binary.
 *
 * The per-code values are sized by the codes the rows USE, never by the
 * domain beyond its bitmap (a bit and half a byte an entry): past the
 * memory the query may plan for, the sweep and the row pass run over
 * ranges of codes in turn.
 *
 * Taken where it saves the work: a bare `like`, `==` or `!=` of the column
 * keeps its own kernel, already one per code (a byte a code, no rank).
 * Anything else — another column, a type the operators below do not cover,
 * a flag that changes an operator's meaning — runs as before. */

#define SC_MAX_NODES 256
#define SC_CHAIN_MAX 254      /* an if chain's conditions (its index a byte) */
#define SC_BAD_FLAGS (OP_FLAG_DEAD | OP_FLAG_INVALID_SCAN | OP_FLAG_TEMPORAL_INT | \
                      OP_FLAG_XBAR | OP_FLAG_NARROW_AS | OP_FLAG_RUN_TYPE)

enum { SC_TEXT = 1, SC_BOOL, SC_INT };
enum {
    SCK_BASE, SCK_MAP, SCK_CONST, SCK_LIKE, SCK_TEQ, SCK_STRLEN, SCK_FIND,
    SCK_ARITH, SCK_CMP, SCK_AND, SCK_OR, SCK_NOT, SCK_INULL, SCK_IF
};

typedef struct {
    uint8_t     kind, cls;
    uint16_t    opc;           /* ARITH, CMP: the opcode; TEQ: OP_EQ or OP_NE */
    int16_t     a, b, c;       /* children (IF: condition, then, else) */
    int64_t     k;             /* CONST */
    const char* s;             /* LIKE: the pattern; FIND: the needle; TEQ: the literal */
    size_t      sl;
    ray_glob_compiled_t pc;
    bool        simple;
    sym_map_op_t m;            /* MAP */
} sc_node_t;

typedef struct {
    sc_node_t n[SC_MAX_NODES];
    uint32_t  dag[SC_MAX_NODES];   /* the plan node each came from: a shared one compiles once */
    int       nn;
    int16_t   roots[SC_CHAIN_MAX];
    int       nroots;
    bool      have_col;
    int64_t   col_sym;
    uint16_t  tbl_id;
    uint32_t  scan_id;
    bool      reads_bytes;     /* a node reads the base string's bytes, not its length alone */
    bool      chain;           /* the value: the index of the first root that holds */
    const uint8_t* chain_map;  /* ...or this byte of it */
    bool      small;           /* an I64 value of constants a byte spans: smin + a byte */
    int64_t   smin, smax;
} sc_prog_t;

static int sc_add(sc_prog_t* p, ray_graph_t* g, ray_op_t* op, int depth);

/* A text literal: a STR atom (and for `str_ok == false` a SYM atom too,
 * read as its text, as exec_string_atom_arg reads the operands of
 * str-find and replace). */
static bool sc_lit(ray_graph_t* g, ray_op_t* op, bool str_only, const char** s, size_t* l) {
    if (!op || op->opcode != OP_CONST || (op->flags & SC_BAD_FLAGS)) return false;
    ray_op_ext_t* ext = find_ext(g, op->id);
    ray_t* L = ext ? ext->literal : NULL;
    if (!L || (L->type != -RAY_STR && (str_only || L->type != -RAY_SYM))) return false;
    return exec_string_atom_arg(L, s, l);
}

static int sc_child(sc_prog_t* p, ray_graph_t* g, ray_op_t* op, int i, int cls, int depth) {
    int a = sc_add(p, g, op_child(g, op, i), depth + 1);
    return a >= 0 && p->n[a].cls == cls ? a : -1;
}

static int sc_push(sc_prog_t* p, uint32_t id, const sc_node_t* t) {
    if (p->nn >= SC_MAX_NODES) return -1;
    p->n[p->nn] = *t;
    p->dag[p->nn] = id;
    return p->nn++;
}

static int sc_add(sc_prog_t* p, ray_graph_t* g, ray_op_t* op, int depth) {
    if (!op || depth > 64 || (op->flags & SC_BAD_FLAGS)) return -1;
    for (int i = 0; i < p->nn; i++) if (p->dag[i] == op->id) return i;
    sc_node_t t;
    memset(&t, 0, sizeof t);
    t.a = t.b = t.c = -1;
    t.opc = op->opcode;
    switch (op->opcode) {
    case OP_SCAN: {
        if (op->out_type != RAY_SYM) return -1;
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext) return -1;
        uint16_t tid = 0;
        memcpy(&tid, ext->base.pad, sizeof tid);
        if (p->have_col && (p->col_sym != ext->sym || p->tbl_id != tid)) return -1;
        if (!p->have_col) { p->have_col = true; p->col_sym = ext->sym; p->tbl_id = tid; p->scan_id = op->id; }
        t.kind = SCK_BASE; t.cls = SC_TEXT;
        break;
    }
    case OP_CONST: {
        ray_op_ext_t* ext = find_ext(g, op->id);
        ray_t* L = ext ? ext->literal : NULL;
        if (!L) return -1;
        if (L->type == -RAY_I64)       { t.cls = SC_INT;  t.k = RAY_ATOM_IS_NULL(L) ? NULL_I64 : L->i64; }
        else if (L->type == -RAY_BOOL) { t.cls = SC_BOOL; t.k = L->b8 ? 1 : 0; }
        else return -1;
        t.kind = SCK_CONST;
        break;
    }
    case OP_LOWER: case OP_UPPER: case OP_TRIM: case OP_REPLACE: {
        if (op->out_type != RAY_SYM) return -1;
        t.m.opc = op->opcode;
        if (op->opcode == OP_REPLACE) {
            ray_op_ext_t* ext = find_ext(g, op->id);
            if (!ext || !sc_lit(g, op_child(g, op, 1), false, &t.m.from, &t.m.from_len) ||
                !sc_lit(g, op_node(g, ext->third_in), false, &t.m.to, &t.m.to_len) || t.m.from_len == 0)
                return -1;
        }
        if ((t.a = (int16_t)sc_child(p, g, op, 0, SC_TEXT, depth)) < 0) return -1;
        t.kind = SCK_MAP; t.cls = SC_TEXT;
        p->reads_bytes = true;
        break;
    }
    case OP_LIKE: {
        if (op->out_type != RAY_BOOL || !sc_lit(g, op_child(g, op, 1), true, &t.s, &t.sl)) return -1;
        if ((t.a = (int16_t)sc_child(p, g, op, 0, SC_TEXT, depth)) < 0) return -1;
        t.pc = ray_glob_compile(t.s, t.sl);
        t.simple = t.pc.shape != RAY_GLOB_SHAPE_NONE;
        t.kind = SCK_LIKE; t.cls = SC_BOOL;
        p->reads_bytes = true;
        break;
    }
    case OP_STRLEN:
        if (op->out_type != RAY_I64 || (t.a = (int16_t)sc_child(p, g, op, 0, SC_TEXT, depth)) < 0) return -1;
        t.kind = SCK_STRLEN; t.cls = SC_INT;
        break;
    case OP_STR_FIND:
        if (op->out_type != RAY_I64 || !sc_lit(g, op_child(g, op, 1), false, &t.s, &t.sl)) return -1;
        if ((t.a = (int16_t)sc_child(p, g, op, 0, SC_TEXT, depth)) < 0) return -1;
        t.kind = SCK_FIND; t.cls = SC_INT;
        p->reads_bytes = true;
        break;
    case OP_ISNULL:
        if (op->out_type != RAY_BOOL || (t.a = (int16_t)sc_child(p, g, op, 0, SC_INT, depth)) < 0) return -1;
        t.kind = SCK_INULL; t.cls = SC_BOOL;
        break;
    case OP_NOT:
        if (op->out_type != RAY_BOOL || (t.a = (int16_t)sc_child(p, g, op, 0, SC_BOOL, depth)) < 0) return -1;
        t.kind = SCK_NOT; t.cls = SC_BOOL;
        break;
    case OP_AND: case OP_OR:
        if (op->out_type != RAY_BOOL || (t.a = (int16_t)sc_child(p, g, op, 0, SC_BOOL, depth)) < 0 ||
            (t.b = (int16_t)sc_child(p, g, op, 1, SC_BOOL, depth)) < 0) return -1;
        t.kind = op->opcode == OP_AND ? SCK_AND : SCK_OR; t.cls = SC_BOOL;
        break;
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
        if (op->out_type != RAY_BOOL) return -1;
        t.cls = SC_BOOL;
        if (op->opcode == OP_EQ || op->opcode == OP_NE) {
            /* a text against a string literal, either side */
            for (int side = 0; side < 2; side++) {
                if (!sc_lit(g, op_child(g, op, 1 - side), true, &t.s, &t.sl)) continue;
                if ((t.a = (int16_t)sc_child(p, g, op, side, SC_TEXT, depth)) < 0) return -1;
                t.kind = SCK_TEQ;
                p->reads_bytes = true;
                return sc_push(p, op->id, &t);
            }
        }
        if ((t.a = (int16_t)sc_child(p, g, op, 0, SC_INT, depth)) < 0 ||
            (t.b = (int16_t)sc_child(p, g, op, 1, SC_INT, depth)) < 0) return -1;
        t.kind = SCK_CMP;
        break;
    }
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_IDIV: case OP_MIN2: case OP_MAX2:
        if (op->out_type != RAY_I64 || (t.a = (int16_t)sc_child(p, g, op, 0, SC_INT, depth)) < 0 ||
            (t.b = (int16_t)sc_child(p, g, op, 1, SC_INT, depth)) < 0) return -1;
        t.kind = SCK_ARITH; t.cls = SC_INT;
        break;
    case OP_IF: {
        int cls = op->out_type == RAY_I64 ? SC_INT : op->out_type == RAY_BOOL ? SC_BOOL : 0;
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!cls || !ext) return -1;
        if ((t.a = (int16_t)sc_child(p, g, op, 0, SC_BOOL, depth)) < 0 ||
            (t.b = (int16_t)sc_child(p, g, op, 1, cls, depth)) < 0) return -1;
        int c = sc_add(p, g, op_node(g, ext->third_in), depth + 1);
        if (c < 0 || p->n[c].cls != cls) return -1;
        t.c = (int16_t)c;
        t.kind = SCK_IF; t.cls = (uint8_t)cls;
        break;
    }
    default:
        return -1;
    }
    return sc_push(p, op->id, &t);
}

/* A program with no node yet (the nodes are written as they are added). */
static void sc_reset(sc_prog_t* p) {
    p->nn = 0; p->nroots = 0;
    p->have_col = false; p->col_sym = 0; p->tbl_id = 0; p->scan_id = RAY_OP_NONE;
    p->reads_bytes = false; p->chain = false; p->chain_map = NULL;
    p->small = false; p->smin = 0; p->smax = 0;
}

/* The values an I64 node can take when they are its constants' (an `if`
 * of constant arms): their least and greatest, or false. */
static bool sc_const_range(const sc_prog_t* p, int i, int64_t* lo, int64_t* hi, int* left) {
    const sc_node_t* t = &p->n[i];
    if (--*left < 0) return false;   /* a plan of shared nodes: its tree is not walked whole */
    if (t->kind == SCK_CONST) {
        if (t->k == NULL_I64) return false;
        *lo = *hi = t->k;
        return true;
    }
    if (t->kind != SCK_IF) return false;
    int64_t l1, h1, l2, h2;
    if (!sc_const_range(p, t->b, &l1, &h1, left) || !sc_const_range(p, t->c, &l2, &h2, left)) return false;
    *lo = l1 < l2 ? l1 : l2;
    *hi = h1 > h2 ? h1 : h2;
    return true;
}

/* Whether `op` reads a SYM column at all: the plan hook's first test, made
 * with nothing allocated.  A plan shares its nodes, so the walk is bounded
 * by the nodes it visits (*left), not by its depth: one that runs out
 * answers yes and leaves the question to the compile, which visits each
 * node once. */
static bool sc_reads_sym(ray_graph_t* g, ray_op_t* op, int* left) {
    if (!op) return false;
    if (--*left < 0) return true;
    if (op->opcode == OP_SCAN) return op->out_type == RAY_SYM;
    if (op->arity >= 1 && sc_reads_sym(g, op_child(g, op, 0), left)) return true;
    if (op->arity >= 2 && sc_reads_sym(g, op_child(g, op, 1), left)) return true;
    if (op->opcode == OP_IF || op->opcode == OP_REPLACE) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (ext && sc_reads_sym(g, op_node(g, ext->third_in), left)) return true;
    }
    return false;
}

/* `op` compiled, or false: a BOOL or I64 value of one SYM column, the
 * column read by more than the bare match or comparison its own kernel
 * answers per code already. */
static bool sc_compile_value(sc_prog_t* p, ray_graph_t* g, ray_op_t* op) {
    sc_reset(p);
    if (op->out_type != RAY_BOOL && op->out_type != RAY_I64) return false;
    int r = sc_add(p, g, op, 0);
    if (r < 0 || !p->have_col || p->n[r].cls == SC_TEXT) return false;
    const sc_node_t* t = &p->n[r];
    if ((t->kind == SCK_LIKE || t->kind == SCK_TEQ) && p->n[t->a].kind == SCK_BASE) return false;
    p->roots[0] = (int16_t)r;
    p->nroots = 1;
    int64_t lo, hi;
    if (t->cls == SC_INT && sc_const_range(p, r, &lo, &hi, &(int){ SC_MAX_NODES }) && (uint64_t)hi - (uint64_t)lo < 255) {
        p->small = true;
        p->smin = lo;
        p->smax = hi;
    }
    return true;
}

/* ---- the evaluation of one entry ---- */
typedef struct {
    const sc_prog_t*         p;
    const ray_sym_domain_raw_t* raw;
    bool                     raw_ok;
    ray_t* const*            rt;          /* the runtime domain's strings, or NULL */
    uint32_t                 rt_n;
    struct ray_sym_domain_s* dom;
    int64_t                  code;
    bool                     have;        /* the base string read for this entry */
    const char*              bp;
    size_t                   bl;
    uint32_t                 epoch;
    char*                    buf[SC_MAX_NODES];   /* a MAP node's output, the task's */
    size_t                   cap[SC_MAX_NODES];
    size_t                   ml[SC_MAX_NODES];
    uint32_t                 mep[SC_MAX_NODES];
    /* a node's BOOL or I64 value for this entry (vep == epoch): a node the
     * plan shares (a let, an inlined helper) is evaluated once an entry,
     * as its operator runs once, however many nodes read it */
    int64_t                  v[SC_MAX_NODES];
    uint32_t                 vep[SC_MAX_NODES];
    bool                     oom;
    const uint8_t*           fold;        /* [2][256]: tolower, toupper of each byte */
    /* a plain file's record cursor: the sweep reads its codes in ascending
     * order, so the next record of a block is found from the last one */
    int64_t                  ck, ci;      /* the block and the entry it is at (ck -1: none) */
    const unsigned char*     cp;
} sc_eval_t;

static void sc_base(sc_eval_t* e, const char** sp, size_t* sl) {
    if (!e->have) {
        const char* s = NULL;
        size_t l = 0;
        if (e->raw_ok && e->code < e->raw->count) {
            if (!e->raw->z && e->raw->ib) {
                /* ray_sym_domain_raw_str's walk over the block's lengths,
                 * from the cursor when it is behind in the same block */
                const ray_sym_ixblk_t* ib = e->raw->ib;
                int64_t pos = e->code, k = pos / RAY_SYM_INDEX_STRIDE, i;
                const unsigned char* q;
                if (k == e->ck && pos >= e->ci) { q = e->cp; i = e->ci; }
                else { q = e->raw->map + ib[k].off; i = k * RAY_SYM_INDEX_STRIDE; }
                for (; i < pos; i++) {
                    uint32_t rl = ib[k].len[i - k * RAY_SYM_INDEX_STRIDE];
                    if (rl == 65535) memcpy(&rl, q, 4);
                    q += 4 + (size_t)rl;
                }
                uint32_t rl;
                memcpy(&rl, q, 4);
                e->ck = k; e->ci = pos; e->cp = q;
                s = (const char*)q + 4;
                l = rl;
            } else {
                s = ray_sym_domain_raw_str(e->raw, e->code, &l);
            }
        }
        if (!s) {
            ray_t* a = e->rt ? ((uint64_t)e->code < e->rt_n ? e->rt[e->code] : NULL)
                             : ray_sym_domain_str(e->dom, e->code);
            if (a) { s = ray_str_ptr(a); l = ray_str_len(a); }
            else   { s = ""; l = 0; }
        }
        e->bp = s; e->bl = l; e->have = true;
    }
    *sp = e->bp; *sl = e->bl;
}

/* sym_map_apply's REPLACE (each leftmost match, left to right, the scan
 * going on past it), from match to match by memchr instead of a compare
 * at every byte. */
static size_t sc_replace(const sym_map_op_t* m, const char* sp, size_t sl, char* out) {
    size_t bi = 0, j = 0;
    const size_t fl = m->from_len;
    while (j < sl) {
        const char* hit = NULL;
        for (const char* q = sp + j; (size_t)(sp + sl - q) >= fl; q++) {
            q = (const char*)memchr(q, m->from[0], (size_t)(sp + sl - q) - fl + 1);
            if (!q) break;
            if (fl == 1 || memcmp(q + 1, m->from + 1, fl - 1) == 0) { hit = q; break; }
        }
        size_t h = hit ? (size_t)(hit - sp) : sl;
        memcpy(out + bi, sp + j, h - j);
        bi += h - j;
        if (!hit) break;
        memcpy(out + bi, m->to, m->to_len);
        bi += m->to_len;
        j = h + m->from_len;
    }
    return bi;
}

static void sc_text(sc_eval_t* e, int i, const char** sp, size_t* sl) {
    const sc_node_t* t = &e->p->n[i];
    if (t->kind == SCK_BASE) { sc_base(e, sp, sl); return; }
    if (e->mep[i] != e->epoch) {
        const char* cs; size_t cl;
        sc_text(e, t->a, &cs, &cl);
        uint64_t need = sym_map_bound(&t->m, cl) + 1;
        if (need > e->cap[i]) {
            size_t nc = need < 256 ? 256 : (size_t)need * 2;
            char* nb = (char*)ray_alloc_raw(nc);
            if (!nb) { e->oom = true; *sp = ""; *sl = 0; return; }
            if (e->buf[i]) ray_free_raw(e->buf[i]);
            e->buf[i] = nb; e->cap[i] = nc;
        }
        if (t->m.opc == OP_LOWER || t->m.opc == OP_UPPER) {
            /* sym_map_apply's tolower / toupper, a byte at a time from a table */
            const uint8_t* f = e->fold + (t->m.opc == OP_UPPER ? 256 : 0);
            uint8_t* o = (uint8_t*)e->buf[i];
            for (size_t j = 0; j < cl; j++) o[j] = f[(uint8_t)cs[j]];
            e->ml[i] = cl;
        } else if (t->m.opc == OP_REPLACE) {
            e->ml[i] = sc_replace(&t->m, cs, cl, e->buf[i]);
        } else {
            e->ml[i] = sym_map_apply(&t->m, cs, cl, e->buf[i]);
        }
        e->mep[i] = e->epoch;
    }
    *sp = e->buf[i]; *sl = e->ml[i];
}

static bool sc_bool(sc_eval_t* e, int i);

static int64_t sc_int_of(sc_eval_t* e, int i);
static bool sc_bool_of(sc_eval_t* e, int i);

static int64_t sc_int(sc_eval_t* e, int i) {
    const sc_node_t* t = &e->p->n[i];
    if (t->kind == SCK_CONST) return t->k;
    if (e->vep[i] != e->epoch) { e->v[i] = sc_int_of(e, i); e->vep[i] = e->epoch; }
    return e->v[i];
}

static bool sc_bool(sc_eval_t* e, int i) {
    const sc_node_t* t = &e->p->n[i];
    if (t->kind == SCK_CONST) return t->k != 0;
    if (e->vep[i] != e->epoch) { e->v[i] = sc_bool_of(e, i); e->vep[i] = e->epoch; }
    return e->v[i] != 0;
}

static int64_t sc_int_of(sc_eval_t* e, int i) {
    const sc_node_t* t = &e->p->n[i];
    switch (t->kind) {
    case SCK_CONST: return t->k;
    case SCK_STRLEN: {
        /* exec_strlen: a null cell (an empty text) a null length */
        if (e->p->n[t->a].kind == SCK_BASE) {
            if (e->code == 0) return NULL_I64;
            if (e->raw_ok && e->code < e->raw->count) {
                int64_t l = ray_sym_domain_raw_len(e->raw, e->code);
                return l < 0 ? 0 : l;
            }
        }
        const char* s; size_t l;
        sc_text(e, t->a, &s, &l);
        if (l == 0) return e->p->n[t->a].kind == SCK_BASE ? 0 : NULL_I64;
        return (int64_t)l;
    }
    case SCK_FIND: {
        const char* s; size_t l; size_t pos = 0;
        sc_text(e, t->a, &s, &l);
        return ray_str_find_literal(s, l, t->s, t->sl, &pos) ? (int64_t)pos : NULL_I64;
    }
    case SCK_IF:
        return sc_bool(e, t->a) ? sc_int(e, t->b) : sc_int(e, t->c);
    default: {   /* SCK_ARITH */
        int64_t a = sc_int(e, t->a), b = sc_int(e, t->b);
        if (a == NULL_I64 || b == NULL_I64) return NULL_I64;
        switch (t->opc) {
        case OP_ADD: return (int64_t)((uint64_t)a + (uint64_t)b);
        case OP_SUB: return (int64_t)((uint64_t)a - (uint64_t)b);
        case OP_MUL: return (int64_t)((uint64_t)a * (uint64_t)b);
        case OP_MIN2: return a < b ? a : b;
        case OP_MAX2: return a > b ? a : b;
        default: {   /* OP_DIV, OP_IDIV: floor; a zero divisor or the overflow a null */
            if (b == 0 || (b == -1 && a == INT64_MIN)) return NULL_I64;
            int64_t q = a / b;
            if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
            return q;
        }
        }
    }
    }
}

/* `*lit*` over one short text: its first byte by memchr, the rest compared
 * there — the answer of ray_glob_match_compiled's memmem, without the
 * search's set-up for every entry. */
static inline bool sc_contains(const char* s, size_t n, const char* lit, size_t ll) {
    if (ll == 0) return true;
    if (n < ll) return false;
    const char* end = s + (n - ll) + 1;
    for (const char* p = s; p < end; p++) {
        p = (const char*)memchr(p, lit[0], (size_t)(end - p));
        if (!p) return false;
        if (memcmp(p + 1, lit + 1, ll - 1) == 0) return true;
    }
    return false;
}

static bool sc_bool_of(sc_eval_t* e, int i) {
    const sc_node_t* t = &e->p->n[i];
    switch (t->kind) {
    case SCK_CONST: return t->k != 0;
    case SCK_LIKE: {
        const char* s; size_t l;
        sc_text(e, t->a, &s, &l);
        if (t->simple && t->pc.shape == RAY_GLOB_SHAPE_CONTAINS) return sc_contains(s, l, t->pc.lit, t->pc.lit_len);
        return t->simple ? ray_glob_match_compiled(&t->pc, s, l) : ray_glob_match(s, l, t->s, t->sl);
    }
    case SCK_TEQ: {
        const char* s; size_t l;
        sc_text(e, t->a, &s, &l);
        bool eq = l == t->sl && memcmp(s, t->s, l) == 0;
        return t->opc == OP_EQ ? eq : !eq;
    }
    case SCK_CMP: {
        /* expr_exec_binary's I64 truth table: a null is below every value */
        int64_t a = sc_int(e, t->a), b = sc_int(e, t->b);
        bool an = a == NULL_I64, bn = b == NULL_I64;
        switch (t->opc) {
        case OP_EQ: return (an && bn) ? true : (an || bn) ? false : a == b;
        case OP_NE: return (an && bn) ? false : (an || bn) ? true : a != b;
        case OP_LT: return (an && bn) ? false : an ? true : bn ? false : a < b;
        case OP_LE: return (an && bn) ? true : an ? true : bn ? false : a <= b;
        case OP_GT: return (an && bn) ? false : bn ? true : an ? false : a > b;
        default:    return (an && bn) ? true : bn ? true : an ? false : a >= b;   /* OP_GE */
        }
    }
    case SCK_AND: return sc_bool(e, t->a) && sc_bool(e, t->b);
    case SCK_OR:  return sc_bool(e, t->a) || sc_bool(e, t->b);
    case SCK_NOT: return !sc_bool(e, t->a);
    case SCK_INULL: return sc_int(e, t->a) == NULL_I64;
    default:   /* SCK_IF */
        return sc_bool(e, t->a) ? sc_bool(e, t->b) : sc_bool(e, t->c);
    }
}

/* ---- the column, its rows and its codes ---- */
typedef struct {
    const void* base;
    uint8_t     attrs;
    int64_t     len;
    int64_t     row0;          /* its first row in the output */
} sc_seg_t;

typedef struct {
    const sc_prog_t* p;
    sc_seg_t*      seg;        /* the segment a row pass runs over */
    int64_t        dn;
    uint64_t*      bits;       /* [words] the codes the rows name */
    uint32_t*      prefix;     /* [words + 1] the rank of each word's first code */
    ray_pool_t*    pool;
    _Atomic(int)   bad;        /* a code outside the domain */
    uint8_t        fold[512];  /* tolower, toupper of each byte */
    /* the selection's rows (a flat column only), or none */
    const uint8_t*  sel_flg;
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    uint32_t        sel_n_segs;
    /* the sweep */
    ray_sym_domain_raw_t raw;
    bool           raw_ok;
    ray_t**        rt;
    uint32_t       rt_n;
    struct ray_sym_domain_s* dom;
    int64_t        w0, w1;     /* the codes of this round: words [w0, w1) */
    int64_t        r0;         /* the rank of word w0's first code */
    int            vw;         /* the value's bytes: 1 (BOOL, a chain's index) or 8 */
    void*          vals;       /* [ranks of the round] */
    _Atomic(int64_t) vmin, vmax;
    _Atomic(int)   vnull, voom;
    /* the row pass */
    const void*    cvals;      /* the values the rows read: u8, u16 or i64 */
    int            cw;         /* their width: 1, 2 or 8 */
    int64_t        cmin;       /* a narrowed value's base */
    uint64_t       cnull;      /* the narrowed null */
    int8_t         out_type;
    void*          out;
    bool           ranged;     /* several rounds: a row outside the round is left */
    /* a batch sweep (ray_str_code_batch_build): the values of several
     * programs' roots (p their nodes joined), one slot each */
    int            nb;
    struct sc_bslot_s* bs;
    /* a streamed select's memo of the program (ray_str_code_memo_open):
     * its value of each code [0, mdn) some chunk evaluated (mdone), a byte
     * as vals keeps it or an I64 as an I16 or I32 (mw bytes, the type's
     * least value its null); a value an I16 cannot hold that an I32 can
     * asks for the wider form (mwide) */
    uint64_t*      mdone;
    void*          mvals;
    int64_t        mdn;
    int            mw;
    _Atomic(int)   mwide;
} sc_run_t;

/* One program of a batch sweep: its root in the joined nodes, how its value
 * is kept (sc_sweep_fn's single-program forms), its values by rank. */
typedef struct sc_bslot_s {
    int16_t        root;
    uint8_t        vw;         /* 1: a BOOL or a small I64 (smin + a byte); 8: an I64 */
    bool           small;
    int64_t        smin;
    void*          vals;
    _Atomic(int64_t) vmin, vmax;
    _Atomic(int)   vnull;
} sc_bslot_t;

/* The rows [lo, hi) of the current segment the selection keeps, in order,
 * as calls of BODY(r) with r the segment's row. */
#define SC_ROWS(c, lo, hi, BODY) do {                                              \
        if (!(c)->sel_flg) { for (int64_t r_ = (lo); r_ < (hi); r_++) BODY(r_); break; } \
        uint32_t s0_ = (uint32_t)((lo) / RAY_MORSEL_ELEMS);                        \
        uint32_t s1_ = (uint32_t)(((hi) + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS); \
        if (s1_ > (c)->sel_n_segs) s1_ = (c)->sel_n_segs;                          \
        for (uint32_t s_ = s0_; s_ < s1_; s_++) {                                  \
            int64_t a_ = (int64_t)s_ * RAY_MORSEL_ELEMS, b_ = a_ + RAY_MORSEL_ELEMS; \
            if (a_ < (lo)) a_ = (lo);                                              \
            if (b_ > (hi)) b_ = (hi);                                              \
            uint8_t f_ = (c)->sel_flg[s_];                                         \
            if (f_ == RAY_SEL_NONE) continue;                                      \
            if (f_ == RAY_SEL_ALL) { for (int64_t r_ = a_; r_ < b_; r_++) BODY(r_); continue; } \
            for (uint32_t i_ = (c)->sel_offs[s_]; i_ < (c)->sel_offs[s_ + 1]; i_++) { \
                int64_t r_ = (int64_t)s_ * RAY_MORSEL_ELEMS + (c)->sel_idx[i_];     \
                if (r_ >= a_ && r_ < b_) BODY(r_);                                 \
            }                                                                      \
        }                                                                          \
    } while (0)

static void sc_mark_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sc_run_t* c = (sc_run_t*)vctx;
    const void* base = c->seg->base;
    uint8_t attrs = c->seg->attrs;
    uint64_t* bm = c->bits;
    int64_t dn = c->dn;
    bool bad = false;
    if (pool_cancelled(c->pool)) return;
#define SC_MARK(r) do {                                                         \
        int64_t pos_ = ray_read_sym(base, (r), RAY_SYM, attrs);                 \
        if (pos_ < 0 || pos_ >= dn) { bad = true; break; }                      \
        uint64_t bit_ = (uint64_t)1 << (pos_ & 63);                             \
        if (!(__atomic_load_n(&bm[pos_ >> 6], __ATOMIC_RELAXED) & bit_))        \
            __atomic_fetch_or(&bm[pos_ >> 6], bit_, __ATOMIC_RELAXED);          \
    } while (0)
    SC_ROWS(c, lo, hi, SC_MARK);
#undef SC_MARK
    if (bad) atomic_store_explicit(&c->bad, 1, memory_order_relaxed);
}

#define SC_BATCH_MAX 16
/* An I64 value v as a streamed select's memo keeps it in mw (2 or 4)
 * bytes, the type's least value its null: whether it can. */
static inline bool sc_memo_fits(int64_t v, int mw) {
    return v == NULL_I64 || (mw == 2 ? v > INT16_MIN && v <= INT16_MAX : v > INT32_MIN && v <= INT32_MAX);
}

/* the entries evaluated (a program's value of one code), and the values a
 * streamed select's memo gave instead */
static _Atomic(int64_t) ray_string_str_code_evals_ctr = 0;
static _Atomic(int64_t) ray_string_str_code_memo_hits_ctr = 0;
static void sc_count(int64_t evals, int64_t hits) {
    if (evals) atomic_fetch_add_explicit(&ray_string_str_code_evals_ctr, evals, memory_order_relaxed);
    if (hits) atomic_fetch_add_explicit(&ray_string_str_code_memo_hits_ctr, hits, memory_order_relaxed);
}

/* The marked codes of words [w_lo, w_hi) the memo holds no value of. */
static int64_t sc_memo_new(const sc_run_t* c, int64_t w_lo, int64_t w_hi) {
    int64_t n = 0, mw = (c->mdn + 63) >> 6;
    for (int64_t w = w_lo; w < w_hi; w++)
        n += __builtin_popcountll(c->bits[w] & ~(w < mw ? c->mdone[w] : 0));
    return n;
}

/* sc_sweep_fn of a batch: each marked entry read once, every program's
 * value of it written to its slot, kept as sc_sweep_fn keeps a single
 * program's. */
static void sc_bsweep(sc_run_t* c, sc_eval_t* e, int64_t w_lo, int64_t w_hi) {
    const int nb = c->nb;
    int64_t mn[SC_BATCH_MAX], mx[SC_BATCH_MAX];
    bool nul[SC_BATCH_MAX];
    int64_t evals = 0;
    for (int j = 0; j < nb; j++) { mn[j] = INT64_MAX; mx[j] = INT64_MIN; nul[j] = false; }
    for (int64_t w = w_lo; w < w_hi; w++) {
        if (((w - w_lo) & 63) == 0 && pool_cancelled(c->pool)) break;
        uint64_t bits = c->bits[w];
        if (!bits) continue;
        int64_t k = (int64_t)c->prefix[w] - c->r0;
        for (; bits; bits &= bits - 1, k++) {
            e->code = w * 64 + __builtin_ctzll(bits);
            e->have = false;
            e->epoch++;
            evals += nb;
            for (int j = 0; j < nb; j++) {
                const sc_bslot_t* b = &c->bs[j];
                if (b->vw == 1) {
                    ((uint8_t*)b->vals)[k] = b->small ? (uint8_t)(sc_int(e, b->root) - b->smin)
                                                      : (uint8_t)(sc_bool(e, b->root) ? 1 : 0);
                } else {
                    int64_t v = sc_int(e, b->root);
                    ((int64_t*)b->vals)[k] = v;
                    if (v == NULL_I64) nul[j] = true;
                    else { if (v < mn[j]) mn[j] = v; if (v > mx[j]) mx[j] = v; }
                }
            }
        }
        if (e->oom) break;
    }
    sc_count(evals, 0);
    for (int j = 0; j < nb; j++) {
        sc_bslot_t* b = &c->bs[j];
        if (nul[j]) atomic_store_explicit(&b->vnull, 1, memory_order_relaxed);
        if (mn[j] == INT64_MAX) continue;
        int64_t cur = atomic_load_explicit(&b->vmin, memory_order_relaxed);
        while (mn[j] < cur && !atomic_compare_exchange_weak_explicit(&b->vmin, &cur, mn[j], memory_order_relaxed, memory_order_relaxed)) {}
        cur = atomic_load_explicit(&b->vmax, memory_order_relaxed);
        while (mx[j] > cur && !atomic_compare_exchange_weak_explicit(&b->vmax, &cur, mx[j], memory_order_relaxed, memory_order_relaxed)) {}
    }
    if (e->oom) atomic_store_explicit(&c->voom, 1, memory_order_relaxed);
}

/* The marked entries of the round, over its words [w0 + lo, w0 + hi). */
static void sc_sweep_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sc_run_t* c = (sc_run_t*)vctx;
    ray_t* e_hdr = NULL;
    sc_eval_t* e = (sc_eval_t*)scratch_calloc(&e_hdr, sizeof *e);
    if (!e) { atomic_store_explicit(&c->voom, 1, memory_order_relaxed); return; }
    e->p = c->p;
    e->raw = &c->raw; e->raw_ok = c->raw_ok;
    e->rt = c->rt; e->rt_n = c->rt_n; e->dom = c->dom;
    e->fold = c->fold;
    e->ck = -1;
    const sc_prog_t* p = c->p;
    int64_t w_lo = c->w0 + lo, w_hi = c->w0 + hi;
    if (w_hi > c->w1) w_hi = c->w1;
    /* the task's run of the file read ahead, as like_sweep_fn does, when
     * its marked entries are dense enough that most of its pages are read
     * anyway (a length-only expression reads no record) */
    if (c->raw_ok && p->reads_bytes && c->raw.ib && w_lo < w_hi) {
        int64_t first = w_lo * 64, last = w_hi * 64;
        if (last > c->raw.count) last = c->raw.count;
        int64_t need = (int64_t)c->prefix[w_hi] - (int64_t)c->prefix[w_lo];
        if (c->mdone) need = sc_memo_new(c, w_lo, w_hi);
        int64_t kl = first / RAY_SYM_INDEX_STRIDE, kh = last > first ? (last - 1) / RAY_SYM_INDEX_STRIDE + 1 : kl;
        if (last > first && need * 32 >= last - first && kh * RAY_SYM_INDEX_STRIDE < c->raw.count)
            ray_vm_advise_willneed((void*)(c->raw.map + c->raw.ib[kl].off),
                                   (size_t)(c->raw.ib[kh].off - c->raw.ib[kl].off));
    }
    int64_t mn = INT64_MAX, mx = INT64_MIN;
    bool any_null = false;
    if (c->nb > 0) {
        sc_bsweep(c, e, w_lo, w_hi);
        goto swept;
    }
    int64_t evals = 0, hits = 0;
    for (int64_t w = w_lo; w < w_hi; w++) {
        if (((w - w_lo) & 63) == 0 && pool_cancelled(c->pool)) break;
        uint64_t bits = c->bits[w];
        if (!bits) continue;
        int64_t k = (int64_t)c->prefix[w] - c->r0;
        /* the codes of the word a memo holds: their values from there (the
         * task's words are its own, in the memo's done bits too) */
        uint64_t held = c->mdone && w * 64 < c->mdn ? c->mdone[w] & bits : 0;
        for (; bits; bits &= bits - 1, k++) {
            int b = __builtin_ctzll(bits);
            e->code = w * 64 + b;
            if (held >> b & 1) {
                hits++;
                if (c->vw == 1) { ((uint8_t*)c->vals)[k] = ((const uint8_t*)c->mvals)[e->code]; continue; }
                int64_t v;
                if (c->mw == 2) { int16_t x = ((const int16_t*)c->mvals)[e->code]; v = x == INT16_MIN ? NULL_I64 : x; }
                else            { int32_t x = ((const int32_t*)c->mvals)[e->code]; v = x == INT32_MIN ? NULL_I64 : x; }
                ((int64_t*)c->vals)[k] = v;
                if (v == NULL_I64) any_null = true;
                else { if (v < mn) mn = v; if (v > mx) mx = v; }
                continue;
            }
            e->have = false;
            e->epoch++;
            evals++;
            if (c->vw == 1) {
                uint8_t v;
                if (p->chain) {
                    int j = 0;
                    while (j < p->nroots && !sc_bool(e, p->roots[j])) j++;
                    v = p->chain_map ? p->chain_map[j] : (uint8_t)j;
                } else if (p->small) {
                    v = (uint8_t)(sc_int(e, p->roots[0]) - p->smin);
                } else {
                    v = sc_bool(e, p->roots[0]) ? 1 : 0;
                }
                ((uint8_t*)c->vals)[k] = v;
                if (c->mdone && e->code < c->mdn && !e->oom) {
                    ((uint8_t*)c->mvals)[e->code] = v;
                    c->mdone[w] |= (uint64_t)1 << b;
                }
            } else {
                int64_t v = sc_int(e, p->roots[0]);
                ((int64_t*)c->vals)[k] = v;
                if (v == NULL_I64) any_null = true;
                else { if (v < mn) mn = v; if (v > mx) mx = v; }
                /* a value the memo's form cannot hold is evaluated again
                 * in each chunk (one an I32 holds: until it is widened) */
                if (c->mdone && e->code < c->mdn && !e->oom) {
                    if (sc_memo_fits(v, c->mw)) {
                        if (c->mw == 2) ((int16_t*)c->mvals)[e->code] = v == NULL_I64 ? INT16_MIN : (int16_t)v;
                        else            ((int32_t*)c->mvals)[e->code] = v == NULL_I64 ? INT32_MIN : (int32_t)v;
                        c->mdone[w] |= (uint64_t)1 << b;
                    } else if (c->mw == 2 && sc_memo_fits(v, 4)) {
                        atomic_store_explicit(&c->mwide, 1, memory_order_relaxed);
                    }
                }
            }
        }
        if (e->oom) break;
    }
    sc_count(evals, hits);
    if (e->oom) atomic_store_explicit(&c->voom, 1, memory_order_relaxed);
    if (any_null) atomic_store_explicit(&c->vnull, 1, memory_order_relaxed);
    if (mn != INT64_MAX) {
        int64_t cur = atomic_load_explicit(&c->vmin, memory_order_relaxed);
        while (mn < cur && !atomic_compare_exchange_weak_explicit(&c->vmin, &cur, mn, memory_order_relaxed, memory_order_relaxed)) {}
        cur = atomic_load_explicit(&c->vmax, memory_order_relaxed);
        while (mx > cur && !atomic_compare_exchange_weak_explicit(&c->vmax, &cur, mx, memory_order_relaxed, memory_order_relaxed)) {}
    }
swept:
    for (int i = 0; i < p->nn; i++) if (e->buf[i]) ray_free_raw(e->buf[i]);
    scratch_free(e_hdr);
}

/* The round's I64 values narrowed to base + an unsigned offset. */
static void sc_narrow_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sc_run_t* c = (sc_run_t*)vctx;
    const int64_t* v = (const int64_t*)c->vals;
    if (c->cw == 1) {
        uint8_t* d = (uint8_t*)c->cvals;
        for (int64_t i = lo; i < hi; i++) d[i] = v[i] == NULL_I64 ? (uint8_t)c->cnull : (uint8_t)(v[i] - c->cmin);
    } else {
        uint16_t* d = (uint16_t*)c->cvals;
        for (int64_t i = lo; i < hi; i++) d[i] = v[i] == NULL_I64 ? (uint16_t)c->cnull : (uint16_t)(v[i] - c->cmin);
    }
}

static void sc_fold_init(uint8_t* f) {
    for (int b = 0; b < 256; b++) {
        f[b] = (uint8_t)tolower(b);
        f[256 + b] = (uint8_t)toupper(b);
    }
}

static inline int64_t sc_rank(const sc_run_t* c, int64_t pos) {
    return (int64_t)c->prefix[pos >> 6] + __builtin_popcountll(c->bits[pos >> 6] & (((uint64_t)1 << (pos & 63)) - 1)) - c->r0;
}

/* The rows of the current segment take their code's value (a row the
 * selection drops a zero; over several rounds, a row of another round is
 * left as it is). */
static void sc_fill_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    sc_run_t* c = (sc_run_t*)vctx;
    if (pool_cancelled(c->pool)) return;
    const void* base = c->seg->base;
    uint8_t attrs = c->seg->attrs;
    int64_t o = c->seg->row0;
    int64_t p0 = c->w0 * 64, p1 = c->w1 * 64;
    bool i64 = c->out_type == RAY_I64;
    /* a U8 (ray_str_code_narrow_set): a small value's byte is its offset
     * from smin */
    const uint8_t add = c->out_type == RAY_U8 ? (uint8_t)c->cmin : 0;
    if (c->sel_flg && !c->ranged) {
        if (i64) memset((int64_t*)c->out + o + lo, 0, (size_t)(hi - lo) * sizeof(int64_t));
        else     memset((uint8_t*)c->out + o + lo, 0, (size_t)(hi - lo));
    }
#define SC_FILL(r) do {                                                              \
        int64_t pos_ = ray_read_sym(base, (r), RAY_SYM, attrs);                      \
        if (c->ranged && (pos_ < p0 || pos_ >= p1)) break;                           \
        int64_t k_ = sc_rank(c, pos_);                                               \
        if (!i64) { ((uint8_t*)c->out)[o + (r)] = (uint8_t)(((const uint8_t*)c->cvals)[k_] + add); break; } \
        int64_t v_;                                                                  \
        if (c->cw == 8) v_ = ((const int64_t*)c->cvals)[k_];                         \
        else {                                                                       \
            uint64_t x_ = c->cw == 1 ? ((const uint8_t*)c->cvals)[k_] : ((const uint16_t*)c->cvals)[k_]; \
            v_ = x_ == c->cnull ? NULL_I64 : c->cmin + (int64_t)x_;                  \
        }                                                                            \
        ((int64_t*)c->out)[o + (r)] = v_;                                            \
    } while (0)
    SC_ROWS(c, lo, hi, SC_FILL);
#undef SC_FILL
}

static void sc_run_rows(sc_run_t* c, sc_seg_t* segs, int nseg, ray_pool_fn fn) {
    for (int s = 0; s < nseg && !pool_cancelled(c->pool); s++) {
        c->seg = &segs[s];
        if (ray_pool_par_dispatch_ok(c->pool, segs[s].len, RAY_PARALLEL_THRESHOLD))
            ray_pool_dispatch(c->pool, fn, c, segs[s].len);
        else
            fn(c, 0, 0, segs[s].len);
    }
}

static void sc_run_words(sc_run_t* c, int64_t words, ray_pool_fn fn) {
    if (ray_pool_par_dispatch_ok(c->pool, words * 64, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch_grain(c->pool, fn, c, words, RAY_MORSEL_ELEMS);
    else
        fn(c, 0, 0, words);
}

static _Atomic(int64_t) ray_string_str_code_runs_ctr = 0;
static _Atomic(int64_t) ray_string_str_code_rounds_ctr = 0;
int64_t ray_string_str_code_runs(void) {
    return atomic_load_explicit(&ray_string_str_code_runs_ctr, memory_order_relaxed);
}
int64_t ray_string_str_code_rounds(void) {
    return atomic_load_explicit(&ray_string_str_code_rounds_ctr, memory_order_relaxed);
}

#ifdef DEBUG
static bool    g_str_code_off_test = false;
static int64_t g_str_code_round_ranks_test = 0;
/* Test seams: the per-code path off until reset (the row-wise operators
 * answer, the oracle a test compares with), and a positive cap on the
 * codes a round evaluates (0: the memory budget's). */
void ray_str_code_off_for_test(bool off) { g_str_code_off_test = off; }
void ray_str_code_round_ranks_set_for_test(int64_t ranks) { g_str_code_round_ranks_test = ranks > 0 ? ranks : 0; }
#endif

/* The codes a round may evaluate: its values (and their narrowing) within
 * an eighth of the memory the query may plan for. */
static int64_t sc_round_ranks(int vw) {
#ifdef DEBUG
    if (g_str_code_round_ranks_test) return g_str_code_round_ranks_test;
#endif
    int64_t b = ray_heap_mem_budget();
    if (b <= 0) return INT64_MAX;
    int64_t r = b / 8 / (vw + 2);
    return r < 65536 ? 65536 : r;
}

/* The column a program reads: its segments (one, or a parted column's —
 * every one SYM over one domain), the domain, and the rows. */
static int sc_column(ray_graph_t* g, const sc_prog_t* p, ray_t** colp, sc_seg_t** segs, int* nseg,
                     ray_t** seg_hdr, struct ray_sym_domain_s** domp, int64_t* nrows) {
    ray_t* tbl = NULL; int64_t sym = 0;
    if (!like_scan_col(g, op_node(g, p->scan_id), &tbl, &sym)) return 0;
    ray_col_meta_t cm;
    if (!ray_table_col_meta(tbl, sym, &cm)) return 0;
    bool parted = RAY_IS_PARTED(cm.type);
    if (parted ? RAY_PARTED_BASETYPE(cm.type) != RAY_SYM : cm.type != RAY_SYM) return 0;
    ray_t* col = ray_table_col(tbl, sym);
    if (!col || RAY_IS_ERR(col)) { if (col) ray_error_free(col); return 0; }
    int n = parted ? (int)col->len : 1;
    if (n <= 0) return 0;
    sc_seg_t* s = (sc_seg_t*)scratch_alloc(seg_hdr, (size_t)n * sizeof *s);
    if (!s) return 0;
    ray_t** sv = parted ? (ray_t**)ray_data(col) : &col;
    struct ray_sym_domain_s* dom = NULL;
    int64_t at = 0;
    for (int i = 0; i < n; i++) {
        ray_t* v = sv[i];
        if (!v || v->type != RAY_SYM || !ray_is_vec(v)) { scratch_free(*seg_hdr); *seg_hdr = NULL; return 0; }
        struct ray_sym_domain_s* d = ray_sym_vec_domain(v);
        if (i > 0 && d != dom) { scratch_free(*seg_hdr); *seg_hdr = NULL; return 0; }
        dom = d;
        s[i].base = ray_data(v); s[i].attrs = v->attrs; s[i].len = v->len; s[i].row0 = at;
        at += v->len;
    }
    *colp = col; *segs = s; *nseg = n; *domp = dom; *nrows = at;
    return 1;
}

/* ---- a select's batch: several programs of one column, one sweep ----
 *
 * A select keyed by an `if` over two `like`s of URL and by whether URL holds
 * a "?" (str-find), summing an `if` of a `like` of (lower URL): three
 * programs of one column, each run on its own (sc_run) sweeps
 * the dictionary once — three reads of a dictionary larger than the page
 * cache leaves it, three decodes of every entry.  A select names its values
 * before it evaluates them (ray_str_code_batch_build): those that read the
 * bytes of one SYM column are compiled together, the codes its rows use
 * marked once and the dictionary swept once, each entry read and decoded
 * once and every program's value of it kept by rank.  The value each
 * program then runs for finds its own (sc_run): the rows take it, nothing
 * is swept again.  Only within the select that built it
 * (ray_str_code_batch_open / _close): no value outlives the query. */
typedef struct {
    uint8_t* key;              /* the program and its output type (sc_prog_key) */
    int64_t  key_len;
    ray_t*   key_hdr;
    int8_t   out_type;
    uint8_t  vw;
    void*    vals;             /* [K]: as sc_sweep_fn keeps one program's */
    ray_t*   v_hdr;
    int64_t  vmin, vmax;
    bool     vnull;
} sc_bent_t;

typedef struct {
    ray_t*    hdr;             /* its own allocation */
    ray_t*    col;             /* retained: the column the codes were marked from */
    int64_t   n, dn, K;
    uint64_t* bits;
    uint32_t* prefix;
    ray_t*    bm_hdr;
    int       ne;
    sc_bent_t e[SC_BATCH_MAX];
} sc_batch_t;

/* the open select's batch (the thread that runs the select) */
static _Thread_local sc_batch_t* g_sc_batch;
static _Thread_local int g_sc_batch_open;   /* a select's scope is open */
static _Atomic(int64_t) ray_string_str_code_batch_hits_ctr = 0;
int64_t ray_string_str_code_batch_hits(void) {
    return atomic_load_explicit(&ray_string_str_code_batch_hits_ctr, memory_order_relaxed);
}

static void sc_batch_free(sc_batch_t* b) {
    if (!b) return;
    for (int i = 0; i < b->ne; i++) {
        if (b->e[i].v_hdr) scratch_free(b->e[i].v_hdr);
        if (b->e[i].key_hdr) scratch_free(b->e[i].key_hdr);
    }
    if (b->bm_hdr) scratch_free(b->bm_hdr);
    if (b->col) ray_release(b->col);
    scratch_free(b->hdr);
}

void* ray_str_code_batch_open(void) {
    sc_batch_t* prev = g_sc_batch;
    void* tok = (void*)((uintptr_t)prev | (uintptr_t)(g_sc_batch_open ? 1 : 0));
    g_sc_batch = NULL;
    g_sc_batch_open = 1;
    return tok;
}

void ray_str_code_batch_close(void* tok) {
    sc_batch_free(g_sc_batch);
    g_sc_batch = (sc_batch_t*)((uintptr_t)tok & ~(uintptr_t)1);
    g_sc_batch_open = (int)((uintptr_t)tok & 1);
}

/* A program's identity, the same bytes for the same program however its
 * plan was built: its nodes (child indices, constants, the bytes of its
 * literals) and roots, and the output type.  -1 past cap. */
static int64_t sc_prog_key(const sc_prog_t* p, int8_t out_type, uint8_t* out, int64_t cap) {
    int64_t at = 0;
#define SC_PUT(src, len) do { size_t l_ = (size_t)(len);                          \
        if (at + (int64_t)l_ > cap) return -1;                                   \
        if (l_) memcpy(out + at, (src), l_);                                      \
        at += (int64_t)l_; } while (0)
#define SC_PUTV(v) do { __typeof__(v) v_ = (v); SC_PUT(&v_, sizeof v_); } while (0)
    SC_PUTV(out_type);
    SC_PUTV(p->nn); SC_PUTV(p->nroots); SC_PUTV(p->chain);
    SC_PUTV(p->small); SC_PUTV(p->smin);
    for (int i = 0; i < p->nroots; i++) SC_PUTV(p->roots[i]);
    for (int i = 0; i < p->nn; i++) {
        const sc_node_t* t = &p->n[i];
        SC_PUTV(t->kind); SC_PUTV(t->cls); SC_PUTV(t->opc);
        SC_PUTV(t->a); SC_PUTV(t->b); SC_PUTV(t->c); SC_PUTV(t->k);
        SC_PUTV(t->sl); SC_PUT(t->s, t->s ? t->sl : 0);
        SC_PUTV(t->m.opc); SC_PUTV(t->m.st); SC_PUTV(t->m.ln);
        SC_PUTV(t->m.from_len); SC_PUT(t->m.from, t->m.from ? t->m.from_len : 0);
        SC_PUTV(t->m.to_len); SC_PUT(t->m.to, t->m.to ? t->m.to_len : 0);
    }
#undef SC_PUTV
#undef SC_PUT
    return at;
}

/* The open batch's values of program p over column col (n rows), or NULL. */
static const sc_bent_t* sc_batch_find(const sc_prog_t* p, int8_t out_type, const ray_t* col, int64_t n,
                                      int64_t dn) {
    sc_batch_t* b = g_sc_batch;
    if (!b || b->col != col || b->n != n || b->dn != dn) return NULL;
    uint8_t kb[4096];
    int64_t kl = sc_prog_key(p, out_type, kb, (int64_t)sizeof kb);
    if (kl < 0) return NULL;
    for (int i = 0; i < b->ne; i++)
        if (b->e[i].key_len == kl && memcmp(b->e[i].key, kb, (size_t)kl) == 0) return &b->e[i];
    return NULL;
}

/* Whether `op` is such a value (ray_str_code_ok) by its plan alone: its
 * column is not read, nor decoded. */
bool ray_str_code_batch_candidate(ray_graph_t* g, ray_op_t* op) {
#ifdef DEBUG
    if (g_str_code_off_test) return false;
#endif
    if (!op || (op->out_type != RAY_BOOL && op->out_type != RAY_I64) || !sc_reads_sym(g, op, &(int){ 64 }))
        return false;
    ray_t* hdr = NULL;
    sc_prog_t* p = (sc_prog_t*)scratch_alloc(&hdr, sizeof *p);
    if (!p) return false;
    bool ok = sc_compile_value(p, g, op);
    scratch_free(hdr);
    return ok;
}

/* Programs ops[i] (of plans gs[i], each over the select's table, no
 * selection): those that read the bytes of the same SYM column — the
 * column most of them read, two or more — swept together and kept in the
 * open batch.  The column is read (a stored one decoded, as the programs'
 * own runs would) only once two programs read its bytes.  The plans must live until it returns (the literals are
 * theirs); what it keeps is its own.  Nothing when no select is open, when
 * the values would pass the memory a round of sc_run may take, or on any
 * failure: each program then runs on its own. */
void ray_str_code_batch_build(ray_graph_t* const* gs, ray_op_t* const* ops, int n) {
#ifdef DEBUG
    if (g_str_code_off_test) return;
#endif
    if (!g_sc_batch_open || n < 2) return;
    if (n > SC_BATCH_MAX) n = SC_BATCH_MAX;
    ray_t* ph_hdr = NULL;
    sc_prog_t* ps = (sc_prog_t*)scratch_alloc(&ph_hdr, (size_t)(n + 1) * sizeof(sc_prog_t));
    if (!ps) return;
    sc_prog_t* jp = &ps[n];               /* the joined program */
    int ok[SC_BATCH_MAX];
    sc_seg_t* segs = NULL; int nseg = 0; ray_t* seg_hdr = NULL;
    struct ray_sym_domain_s* dom = NULL;
    int64_t rows = 0;
    for (int i = 0; i < n; i++) {
        ray_op_t* op = ops[i];
        ok[i] = op && (op->out_type == RAY_BOOL || op->out_type == RAY_I64) &&
                sc_reads_sym(gs[i], op, &(int){ 64 }) && sc_compile_value(&ps[i], gs[i], op) &&
                ps[i].reads_bytes;
    }
    /* the column most programs read (its name in the select's table) */
#define SC_SAMECOL(a, b) (ps[a].col_sym == ps[b].col_sym && ps[a].tbl_id == ps[b].tbl_id)
    int best = -1, best_n = 0;
    for (int i = 0; i < n; i++) {
        if (!ok[i]) continue;
        int m = 0;
        for (int j = 0; j < n; j++) m += ok[j] && SC_SAMECOL(i, j);
        if (m > best_n) { best_n = m; best = i; }
    }
    sc_batch_t* b = NULL;
    sc_run_t c;
    memset(&c, 0, sizeof c);
    if (best_n < 2) goto out;
    /* the programs of that column, each once, joined */
    {
        ray_t* bh = NULL;
        b = (sc_batch_t*)scratch_calloc(&bh, sizeof *b);
        if (!b) goto out;
        b->hdr = bh;
    }
    sc_bslot_t slots[SC_BATCH_MAX];
    memset(slots, 0, sizeof slots);
    sc_reset(jp);
    int first = -1;
    for (int i = 0; i < n; i++) {
        if (!ok[i] || !SC_SAMECOL(i, best)) continue;
        uint8_t kb[4096];
        int64_t kl = sc_prog_key(&ps[i], ops[i]->out_type, kb, (int64_t)sizeof kb);
        if (kl < 0) continue;
        bool dup = false;
        for (int j = 0; j < b->ne && !dup; j++)
            dup = b->e[j].key_len == kl && memcmp(b->e[j].key, kb, (size_t)kl) == 0;
        if (dup || jp->nn + ps[i].nn > SC_MAX_NODES) continue;
        sc_bent_t* be = &b->e[b->ne];
        be->key = (uint8_t*)scratch_alloc(&be->key_hdr, (size_t)kl);
        if (!be->key) goto fail;
        memcpy(be->key, kb, (size_t)kl);
        be->key_len = kl;
        be->out_type = ops[i]->out_type;
        be->vw = ops[i]->out_type == RAY_I64 && !ps[i].small ? 8 : 1;
        /* the program's nodes after those joined so far */
        int off = jp->nn;
        for (int k = 0; k < ps[i].nn; k++) {
            sc_node_t t = ps[i].n[k];
            if (t.a >= 0) t.a = (int16_t)(t.a + off);
            if (t.b >= 0) t.b = (int16_t)(t.b + off);
            if (t.c >= 0) t.c = (int16_t)(t.c + off);
            jp->n[off + k] = t;
            jp->dag[off + k] = RAY_OP_NONE;
        }
        jp->nn += ps[i].nn;
        sc_bslot_t* sl = &slots[b->ne];
        sl->root = (int16_t)(ps[i].roots[0] + off);
        sl->vw = be->vw;
        sl->small = ps[i].small;
        sl->smin = ps[i].smin;
        if (first < 0) first = i;
        b->ne++;
    }
    if (b->ne < 2) goto fail;
    jp->have_col = true; jp->col_sym = ps[first].col_sym; jp->tbl_id = ps[first].tbl_id;
    jp->scan_id = ps[first].scan_id; jp->reads_bytes = true;
    jp->nroots = 1; jp->roots[0] = slots[0].root;

#undef SC_SAMECOL
    ray_t* col = NULL;
    if (!sc_column(gs[first], &ps[first], &col, &segs, &nseg, &seg_hdr, &dom, &rows)) goto fail;
    c.p = jp;
    sc_fold_init(c.fold);
    c.pool = ray_pool_get();
    c.dn = ray_sym_domain_count(dom);
    if (c.dn <= 0 || c.dn > ((int64_t)1 << 40) || rows <= 0) goto fail;
    int64_t words = (c.dn + 63) >> 6;
    if (words > rows) goto fail;   /* as sc_run: a few rows of a large dictionary */
    char* mem = (char*)scratch_calloc(&b->bm_hdr, (size_t)words * sizeof(uint64_t) + (size_t)(words + 1) * sizeof(uint32_t));
    if (!mem) goto fail;
    c.bits = (uint64_t*)mem;
    c.prefix = (uint32_t*)(mem + (size_t)words * sizeof(uint64_t));
    atomic_init(&c.bad, 0);
    sc_run_rows(&c, segs, nseg, sc_mark_fn);
    if (pool_cancelled(c.pool) || atomic_load_explicit(&c.bad, memory_order_relaxed)) goto fail;
    uint64_t K = 0;
    for (int64_t w = 0; w < words; w++) { c.prefix[w] = (uint32_t)K; K += (uint64_t)__builtin_popcountll(c.bits[w]); }
    if (K > UINT32_MAX || K == 0) goto fail;
    c.prefix[words] = (uint32_t)K;
    /* all the values at once, within what one round of sc_run may take */
    int64_t vb = 0;
    for (int j = 0; j < b->ne; j++) vb += b->e[j].vw;
    if ((int64_t)K > sc_round_ranks((int)vb)) goto fail;
    for (int j = 0; j < b->ne; j++) {
        b->e[j].vals = scratch_alloc(&b->e[j].v_hdr, (size_t)K * b->e[j].vw);
        if (!b->e[j].vals) goto fail;
        slots[j].vals = b->e[j].vals;
        atomic_init(&slots[j].vmin, INT64_MAX);
        atomic_init(&slots[j].vmax, INT64_MIN);
        atomic_init(&slots[j].vnull, 0);
    }
    c.nb = b->ne;
    c.bs = slots;
    c.vw = 1;
    if (dom == ray_sym_runtime_domain()) ray_sym_strings_borrow(&c.rt, &c.rt_n);
    if (!c.rt) c.dom = dom;
    c.raw_ok = c.dom && dom != ray_sym_runtime_domain() ? ray_sym_domain_raw_pin(c.dom, &c.raw) : false;
    if (c.raw_ok) ray_sym_domain_raw_want(&c.raw, (int64_t)K);
    c.w0 = 0; c.w1 = words; c.r0 = 0;
    atomic_init(&c.voom, 0);
    sc_run_words(&c, words, sc_sweep_fn);
    ray_profile_tick("str code: batch evaluated");
    if (pool_cancelled(c.pool) || atomic_load_explicit(&c.voom, memory_order_relaxed)) goto fail;
    for (int j = 0; j < b->ne; j++) {
        b->e[j].vmin = atomic_load_explicit(&slots[j].vmin, memory_order_relaxed);
        b->e[j].vmax = atomic_load_explicit(&slots[j].vmax, memory_order_relaxed);
        b->e[j].vnull = atomic_load_explicit(&slots[j].vnull, memory_order_relaxed) != 0;
    }
    ray_retain(col);
    b->col = col; b->n = rows; b->dn = c.dn; b->K = (int64_t)K;
    b->bits = c.bits; b->prefix = c.prefix;
    sc_batch_free(g_sc_batch);
    g_sc_batch = b;
    b = NULL;
    if (ray_env_flag("RAY_SYM_TRACE"))
        ray_esc_fprintf(stderr, "str code batch: %d programs, %llu codes, one sweep\n",
                        g_sc_batch->ne, (unsigned long long)K);
    goto out;
fail:
    sc_batch_free(b);
out:
    if (c.raw_ok) ray_sym_domain_raw_unpin(c.dom);
    if (seg_hdr) scratch_free(seg_hdr);
    scratch_free(ph_hdr);
}

/* ---- a streamed select's memo: each program's values by code ----
 *
 * A streamed group-by (select_stream_group) runs its inner select chunk by
 * chunk, and each chunk's run of a program marks the codes its rows use
 * and sweeps them: a code its rows share with earlier chunks — a popular
 * string — is read and evaluated again in every chunk.  The stream opens a
 * memo before its first chunk (ray_str_code_memo_open): a program's run
 * keeps there the value of each code it evaluated, by code, with a bit a
 * code evaluated, and evaluates only the codes no earlier chunk did — the
 * rest take their values from the memo, the rows as before.  A value
 * depends on its code's string alone, so it is kept by the program and the
 * domain, whatever column or plan named them.  At most the room the
 * stream gives (a program's entry: a byte a code of its domain, or for an
 * I64 value two, an I16, widened to an I32 once a value needs it and the
 * room allows; a value its form cannot hold is evaluated again in each
 * chunk), and a bit a code; a program past it runs chunk by chunk as
 * before.
 * Only within the stream: the close frees it, nothing outlives the query. */
#define SC_MEMO_MAX 16

typedef struct {
    uint8_t*  key;             /* the program and its output type (sc_prog_key) */
    int64_t   key_len;
    ray_t*    key_hdr;
    struct ray_sym_domain_s* dom;   /* retained */
    int64_t   dn;              /* the codes it covers, [0, dn) */
    uint8_t   vw;              /* the program's value: 1 (a byte) or 8 (an I64) */
    uint8_t   mw;              /* its form here: a byte, or an I64 as an I16 (2) or I32 (4) */
    uint64_t* done;            /* [(dn + 63) / 64] the codes evaluated */
    ray_t*    d_hdr;
    void*     vals;            /* [dn] their values */
    ray_t*    v_hdr;
    int64_t   bytes;
} sc_ment_t;

typedef struct {
    ray_t*    hdr;
    int64_t   room, used;
    int       ne;
    sc_ment_t e[SC_MEMO_MAX];
} sc_memo_t;

static _Thread_local sc_memo_t* g_sc_memo;   /* the open stream's (the thread that runs it) */
static _Atomic(int64_t) ray_string_str_code_memo_bytes_ctr = 0;

int64_t ray_string_str_code_evals(void) {
    return atomic_load_explicit(&ray_string_str_code_evals_ctr, memory_order_relaxed);
}
int64_t ray_string_str_code_memo_hits(void) {
    return atomic_load_explicit(&ray_string_str_code_memo_hits_ctr, memory_order_relaxed);
}
int64_t ray_string_str_code_memo_bytes(void) {
    return atomic_load_explicit(&ray_string_str_code_memo_bytes_ctr, memory_order_relaxed);
}

static void sc_ment_free(sc_ment_t* m) {
    if (m->v_hdr) scratch_free(m->v_hdr);
    if (m->d_hdr) scratch_free(m->d_hdr);
    if (m->key_hdr) scratch_free(m->key_hdr);
    if (m->dom) ray_sym_domain_release(m->dom);
    memset(m, 0, sizeof *m);
}

void* ray_str_code_memo_open(int64_t room) {
    void* tok = g_sc_memo;
    ray_t* hdr = NULL;
    sc_memo_t* m = room > 0 ? (sc_memo_t*)scratch_calloc(&hdr, sizeof *m) : NULL;
    if (m) { m->hdr = hdr; m->room = room; }
    g_sc_memo = m;
    return tok;
}

void ray_str_code_memo_close(void* tok) {
    sc_memo_t* m = g_sc_memo;
    if (m) {
        if (m->ne && ray_env_flag("RAY_SYM_TRACE"))
            ray_esc_fprintf(stderr, "str code memo: %d programs, %lld bytes of %lld\n", m->ne,
                            (long long)m->used, (long long)m->room);
        for (int i = 0; i < m->ne; i++) sc_ment_free(&m->e[i]);
        atomic_fetch_sub_explicit(&ray_string_str_code_memo_bytes_ctr, m->used, memory_order_relaxed);
        scratch_free(m->hdr);
    }
    g_sc_memo = (sc_memo_t*)tok;
}

/* The open memo's entry of program p (values `vw` bytes wide) over domain
 * dom of dn codes: the one kept, or a new one within the room; NULL when
 * no memo is open or it has no room for one. */
static sc_ment_t* sc_memo_entry(const sc_prog_t* p, int8_t out_type, int vw, struct ray_sym_domain_s* dom,
                                int64_t dn) {
    sc_memo_t* M = g_sc_memo;
    if (!M) return NULL;
    uint8_t kb[4096];
    int64_t kl = sc_prog_key(p, out_type, kb, (int64_t)sizeof kb);
    if (kl < 0) return NULL;
    for (int i = 0; i < M->ne; i++) {
        sc_ment_t* m = &M->e[i];
        if (m->dom == dom && m->vw == vw && m->key_len == kl && memcmp(m->key, kb, (size_t)kl) == 0) return m;
    }
    int64_t words = (dn + 63) >> 6, mw = vw == 1 ? 1 : 2;
    int64_t bytes = words * 8 + dn * mw + kl;
    if (M->ne >= SC_MEMO_MAX || bytes > M->room - M->used) return NULL;
    sc_ment_t* m = &M->e[M->ne];
    m->key = (uint8_t*)scratch_alloc(&m->key_hdr, (size_t)kl);
    m->done = m->key ? (uint64_t*)scratch_calloc(&m->d_hdr, (size_t)words * 8) : NULL;
    m->vals = m->done ? scratch_alloc(&m->v_hdr, (size_t)(dn * mw)) : NULL;
    if (!m->vals) { sc_ment_free(m); return NULL; }
    memcpy(m->key, kb, (size_t)kl);
    m->key_len = kl;
    ray_sym_domain_retain(dom);
    m->dom = dom;
    m->dn = dn;
    m->vw = (uint8_t)vw;
    m->mw = (uint8_t)mw;
    m->bytes = bytes;
    M->used += bytes;
    M->ne++;
    atomic_fetch_add_explicit(&ray_string_str_code_memo_bytes_ctr, bytes, memory_order_relaxed);
    return m;
}

/* Entry m's I64 values as I32s, within the open memo's room (a value an
 * I16 could not hold asked for it): the values kept so far carried over.
 * As they were when there is no room. */
static void sc_memo_widen(sc_ment_t* m) {
    sc_memo_t* M = g_sc_memo;
    if (!M || m->mw != 2 || m->dn * 2 > M->room - M->used) return;
    ray_t* hdr = NULL;
    int32_t* v = (int32_t*)scratch_alloc(&hdr, (size_t)(m->dn * 4));
    if (!v) return;
    const int16_t* o = (const int16_t*)m->vals;
    for (int64_t w = 0, words = (m->dn + 63) >> 6; w < words; w++)
        for (uint64_t bits = m->done[w]; bits; bits &= bits - 1) {
            int64_t i = w * 64 + __builtin_ctzll(bits);
            v[i] = o[i] == INT16_MIN ? INT32_MIN : o[i];
        }
    scratch_free(m->v_hdr);
    m->v_hdr = hdr;
    m->vals = v;
    m->mw = 4;
    m->bytes += m->dn * 2;
    M->used += m->dn * 2;
    atomic_fetch_add_explicit(&ray_string_str_code_memo_bytes_ctr, m->dn * 2, memory_order_relaxed);
}

/* Program p over the column it reads: the codes the rows name marked and
 * swept, and the rows filled, a BOOL or I64 vector of them.  NULL when not
 * served (the caller runs its operators), else the vector or an error. */
static ray_t* sc_run(ray_graph_t* g, const sc_prog_t* p, int8_t out_type) {
    ray_t* col = NULL;
    sc_seg_t* segs = NULL; int nseg = 0; ray_t* seg_hdr = NULL;
    struct ray_sym_domain_s* dom = NULL;
    int64_t n = 0;
    if (!sc_column(g, p, &col, &segs, &nseg, &seg_hdr, &dom, &n)) return NULL;
    ray_t* res = NULL;
    ray_t *bm_hdr = NULL, *v_hdr = NULL, *c_hdr = NULL;
    sc_run_t c;
    memset(&c, 0, sizeof c);
    c.p = p;
    sc_fold_init(c.fold);
    c.pool = ray_pool_get();
    c.dn = ray_sym_domain_count(dom);
    if (c.dn <= 0 || c.dn > ((int64_t)1 << 40) || n <= 0) goto out;
    int64_t words = (c.dn + 63) >> 6;
    /* the selection's rows of a flat column (a parted one: every row) */
    ray_t* sel = g->selection;
    if (sel && nseg == 1) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        if (sm && sm->nrows == n) {
            c.sel_flg = ray_rowsel_flags(sel);
            c.sel_offs = ray_rowsel_offsets(sel);
            c.sel_idx = ray_rowsel_idx(sel);
            c.sel_n_segs = sm->n_segs;
        }
    }
    /* swept already by the select's batch: its codes and values */
    const sc_bent_t* hit = sel ? NULL : sc_batch_find(p, out_type == RAY_U8 ? RAY_I64 : out_type, col, n, c.dn);
    c.vw = out_type == RAY_I64 && !p->small ? 8 : 1;
    /* a domain of more than 64 positions a row read (a few rows of a large
     * dictionary): its bitmap and the passes over it would outweigh the
     * rows, which their operators read as before — or, a streamed
     * select's memo sparing the sweep all but the entries no earlier chunk
     * evaluated, more than 512 */
    int64_t rows_read = c.sel_flg ? ray_rowsel_meta(sel)->total_pass : n;
    if (words > rows_read * 8) goto out;
    sc_ment_t* memo = hit ? NULL : sc_memo_entry(p, out_type == RAY_U8 ? RAY_I64 : out_type, c.vw, dom, c.dn);
    if (words > rows_read && !memo) goto out;
    uint64_t K = 0;
    if (hit) {
        c.bits = g_sc_batch->bits;
        c.prefix = g_sc_batch->prefix;
        K = (uint64_t)g_sc_batch->K;
        atomic_fetch_add_explicit(&ray_string_str_code_batch_hits_ctr, 1, memory_order_relaxed);
    } else {
        char* mem = (char*)scratch_calloc(&bm_hdr, (size_t)words * sizeof(uint64_t) + (size_t)(words + 1) * sizeof(uint32_t));
        if (!mem) goto out;
        c.bits = (uint64_t*)mem;
        c.prefix = (uint32_t*)(mem + (size_t)words * sizeof(uint64_t));
        atomic_init(&c.bad, 0);
        sc_run_rows(&c, segs, nseg, sc_mark_fn);
        ray_profile_tick("str code: codes marked");
        if (pool_cancelled(c.pool)) { res = ray_error("cancel", NULL); goto out; }
        if (atomic_load_explicit(&c.bad, memory_order_relaxed)) goto out;
        for (int64_t w = 0; w < words; w++) { c.prefix[w] = (uint32_t)K; K += (uint64_t)__builtin_popcountll(c.bits[w]); }
        if (K > UINT32_MAX) goto out;
        c.prefix[words] = (uint32_t)K;
    }

    res = ray_vec_new(out_type, n);
    if (!res || RAY_IS_ERR(res)) goto out;
    res->len = n;
    c.out = ray_data(res);
    c.out_type = out_type;
    if (memo) { c.mdone = memo->done; c.mvals = memo->vals; c.mdn = memo->dn; c.mw = memo->mw; }
    atomic_init(&c.mwide, 0);
    if (dom == ray_sym_runtime_domain()) ray_sym_strings_borrow(&c.rt, &c.rt_n);
    if (!c.rt) c.dom = dom;
    c.raw_ok = !hit && c.dom && dom != ray_sym_runtime_domain() ? ray_sym_domain_raw_pin(c.dom, &c.raw) : false;
    if (c.raw_ok && p->reads_bytes) ray_sym_domain_raw_want(&c.raw, memo ? sc_memo_new(&c, 0, words) : (int64_t)K);

    /* rounds of codes: words [w0, w1) holding at most `cap` used codes (a
     * batch's values: all of them, one round) */
    int64_t cap = hit ? INT64_MAX : sc_round_ranks(c.vw);
    c.ranged = (int64_t)K > cap;
    if (c.ranged) {
        /* each round fills its rows only: the rest start zero */
        if (out_type == RAY_I64) memset(c.out, 0, (size_t)n * sizeof(int64_t));
        else memset(c.out, 0, (size_t)n);
    }
    bool any_null = false;
    int64_t vcap = (int64_t)K < cap ? (int64_t)K : cap;
    void* vals = hit ? hit->vals : vcap > 0 ? scratch_alloc(&v_hdr, (size_t)vcap * (size_t)c.vw) : NULL;
    if (vcap > 0 && !vals) { ray_release(res); res = NULL; goto out; }
    c.vals = vals;
    int64_t w0 = 0;
    while (w0 < words) {
        int64_t w1 = w0 + 1;
        while (w1 < words && (int64_t)c.prefix[w1 + 1] - (int64_t)c.prefix[w0] <= cap) w1++;
        int64_t nk = (int64_t)c.prefix[w1] - (int64_t)c.prefix[w0];
        c.w0 = w0; c.w1 = w1; c.r0 = c.prefix[w0];
        if (nk == 0) { w0 = w1; continue; }
        atomic_init(&c.vmin, hit ? hit->vmin : INT64_MAX);
        atomic_init(&c.vmax, hit ? hit->vmax : INT64_MIN);
        atomic_init(&c.vnull, hit ? (int)hit->vnull : 0);
        atomic_init(&c.voom, 0);
        if (!hit) {
            sc_run_words(&c, w1 - w0, sc_sweep_fn);
            ray_profile_tick("str code: entries evaluated");
        }
        if (pool_cancelled(c.pool)) { ray_release(res); res = ray_error("cancel", NULL); goto out; }
        if (atomic_load_explicit(&c.voom, memory_order_relaxed)) { ray_release(res); res = ray_error("oom", NULL); goto out; }
        c.cvals = vals; c.cw = c.vw;
        if (p->small) {
            c.cmin = p->smin;
            c.cnull = 255;   /* never written: the constants are not null */
        } else if (c.vw == 8) {
            int64_t mn = atomic_load_explicit(&c.vmin, memory_order_relaxed);
            int64_t mx = atomic_load_explicit(&c.vmax, memory_order_relaxed);
            if (atomic_load_explicit(&c.vnull, memory_order_relaxed)) any_null = true;
            /* few values: a byte or two a code (the null their top) */
            uint64_t span = mn == INT64_MAX ? 0 : (uint64_t)mx - (uint64_t)mn;
            int cw = span < 255 ? 1 : span < 65535 ? 2 : 8;
            if (cw < 8) {
                if (c_hdr) { scratch_free(c_hdr); c_hdr = NULL; }
                void* cv = scratch_alloc(&c_hdr, (size_t)nk * (size_t)cw);
                if (cv) {
                    c.cvals = cv; c.cw = cw;
                    c.cmin = mn == INT64_MAX ? 0 : mn;
                    c.cnull = cw == 1 ? 255 : 65535;
                    if (ray_pool_par_dispatch_ok(c.pool, nk, RAY_PARALLEL_THRESHOLD))
                        ray_pool_dispatch(c.pool, sc_narrow_fn, &c, nk);
                    else
                        sc_narrow_fn(&c, 0, 0, nk);
                } else {
                    c.cvals = vals; c.cw = 8;
                }
            }
        }
        sc_run_rows(&c, segs, nseg, sc_fill_fn);
        ray_profile_tick("str code: rows filled");
        if (pool_cancelled(c.pool)) { ray_release(res); res = ray_error("cancel", NULL); goto out; }
        atomic_fetch_add_explicit(&ray_string_str_code_rounds_ctr, 1, memory_order_relaxed);
        w0 = w1;
    }
    if (any_null) res->attrs |= RAY_ATTR_HAS_NULLS;
    /* values an I16 could not hold: the later chunks keep them as I32s */
    if (memo && atomic_load_explicit(&c.mwide, memory_order_relaxed)) sc_memo_widen(memo);
    atomic_fetch_add_explicit(&ray_string_str_code_runs_ctr, 1, memory_order_relaxed);
out:
    if (c.raw_ok) ray_sym_domain_raw_unpin(c.dom);
    if (c_hdr) scratch_free(c_hdr);
    if (v_hdr) scratch_free(v_hdr);
    if (bm_hdr) scratch_free(bm_hdr);
    if (seg_hdr) scratch_free(seg_hdr);
    (void)col;
    return res;
}

/* The value the caller takes as a U8 when it is a small one within a byte
 * (ray_str_code_narrow_set), and whether one was. */
static _Thread_local const ray_op_t* g_sc_narrow_op;
static _Thread_local bool g_sc_narrowed;
static _Atomic(int64_t) ray_string_str_code_narrowed_ctr = 0;
int64_t ray_string_str_code_narrowed(void) {
    return atomic_load_explicit(&ray_string_str_code_narrowed_ctr, memory_order_relaxed);
}
void ray_str_code_narrow_set(const ray_op_t* op) { g_sc_narrow_op = op; g_sc_narrowed = false; }
bool ray_str_code_narrowed(void) { return g_sc_narrowed; }

/* The plan hook (exec_node_inner): `op` per code when it is such a value
 * of one SYM column; NULL when not (its operators run). */
ray_t* ray_str_code_exec(ray_graph_t* g, ray_op_t* op) {
#ifdef DEBUG
    if (g_str_code_off_test) return NULL;
#endif
    if ((op->out_type != RAY_BOOL && op->out_type != RAY_I64) || !sc_reads_sym(g, op, &(int){ 64 })) return NULL;
    ray_t* hdr = NULL;
    sc_prog_t* p = (sc_prog_t*)scratch_alloc(&hdr, sizeof *p);
    if (!p) return NULL;
    ray_t* r = NULL;
    if (sc_compile_value(p, g, op)) {
        bool narrow = op == g_sc_narrow_op && op->out_type == RAY_I64 && p->small &&
                      p->smin >= 0 && p->smax <= 255;
        r = sc_run(g, p, narrow ? RAY_U8 : op->out_type);
        if (narrow && r && !RAY_IS_ERR(r)) {
            g_sc_narrowed = true;
            atomic_fetch_add_explicit(&ray_string_str_code_narrowed_ctr, 1, memory_order_relaxed);
        }
    }
    scratch_free(hdr);
    return r;
}

/* Whether `op` is such a value (nothing runs). */
bool ray_str_code_ok(ray_graph_t* g, ray_op_t* op) {
#ifdef DEBUG
    if (g_str_code_off_test) return false;
#endif
    if (!sc_reads_sym(g, op, &(int){ 64 })) return false;
    ray_t* hdr = NULL;
    sc_prog_t* p = (sc_prog_t*)scratch_alloc(&hdr, sizeof *p);
    if (!p) return false;
    bool ok = sc_compile_value(p, g, op);
    if (ok) {
        /* the column read, and not a few rows of a large dictionary (sc_run
         * leaves those to the operators) */
        ray_t* col = NULL; sc_seg_t* segs = NULL; int nseg = 0; ray_t* seg_hdr = NULL;
        struct ray_sym_domain_s* dom = NULL;
        int64_t n = 0;
        ok = sc_column(g, p, &col, &segs, &nseg, &seg_hdr, &dom, &n) &&
             ((ray_sym_domain_count(dom) + 63) >> 6) <= n;
        if (seg_hdr) scratch_free(seg_hdr);
    }
    scratch_free(hdr);
    return ok;
}

/* The conditions conds[0..k) of an if chain (select_if_coded), each a
 * predicate of the one SYM column `col` (named col_sym in the table the
 * plan reads), over the codes bits/prefix mark (`used` of them, over the
 * dn positions of the domain they were sized by):
 * for each, by rank, the index of the first condition that holds (k when
 * none) into out[used].  1 when served, 0 when not (the caller evaluates
 * the conditions as before), -1 cancelled. */
int ray_str_code_chain(ray_graph_t* g, ray_op_t* const* conds, int k, int64_t col_sym, ray_t* col,
                       int64_t dn, const uint64_t* bits, const uint32_t* prefix, int64_t used,
                       const uint8_t* map, uint8_t* out) {
#ifdef DEBUG
    if (g_str_code_off_test) return 0;
#endif
    ray_t* hdr = NULL;
    sc_prog_t* p = (sc_prog_t*)scratch_alloc(&hdr, sizeof *p);
    if (!p) return 0;
    sc_reset(p);
    int rc = 0;
    for (int i = 0; i < k; i++) {
        if (!conds[i] || conds[i]->out_type != RAY_BOOL) goto done;
        int r = sc_add(p, g, conds[i], 0);
        if (r < 0 || p->n[r].cls != SC_BOOL) goto done;
        p->roots[i] = (int16_t)r;
    }
    p->nroots = k;
    p->chain = true;
    p->chain_map = map;
    if (!p->have_col || p->col_sym != col_sym) goto done;
    {
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
        sc_run_t c;
        memset(&c, 0, sizeof c);
        c.p = p;
        sc_fold_init(c.fold);
        c.pool = ray_pool_get();
        c.dn = dn;   /* what bits and prefix were sized by (the domain may have grown since) */
        c.bits = (uint64_t*)bits;
        c.prefix = (uint32_t*)prefix;
        c.vw = 1;
        c.vals = out;
        if (dom == ray_sym_runtime_domain()) ray_sym_strings_borrow(&c.rt, &c.rt_n);
        if (!c.rt) c.dom = dom;
        c.raw_ok = c.dom && dom != ray_sym_runtime_domain() ? ray_sym_domain_raw_pin(c.dom, &c.raw) : false;
        if (c.raw_ok && p->reads_bytes) ray_sym_domain_raw_want(&c.raw, used);
        int64_t words = (c.dn + 63) >> 6;
        c.w0 = 0; c.w1 = words; c.r0 = 0;
        atomic_init(&c.voom, 0);
        sc_run_words(&c, words, sc_sweep_fn);
        ray_profile_tick("str code: chain evaluated");
        if (c.raw_ok) ray_sym_domain_raw_unpin(c.dom);
        if (pool_cancelled(c.pool)) rc = -1;
        else if (!atomic_load_explicit(&c.voom, memory_order_relaxed)) {
            rc = 1;
            atomic_fetch_add_explicit(&ray_string_str_code_runs_ctr, 1, memory_order_relaxed);
        }
    }
done:
    scratch_free(hdr);
    return rc;
}
/* SUBSTR(str, start, len) — 1-based start */
static bool substr_scalar_arg(ray_t* v, int64_t* out) {
    if (!v || RAY_IS_ERR(v)) return false;
    if (ray_is_atom(v)) {
        if (RAY_ATOM_IS_NULL(v)) return false;
        switch (v->type) {
        case -RAY_I64:  *out = v->i64; return true;
        case -RAY_I32:  *out = (int64_t)v->i32; return true;
        case -RAY_I16:  *out = (int64_t)v->i16; return true;
        case -RAY_U8:
        case -RAY_BOOL: *out = (int64_t)v->u8; return true;
        case -RAY_F64:  return substr_f64_count(v->f64, out);   /* NaN: null */
        default: return false;
        }
    }
    if (!ray_is_vec(v) || v->len != 1 || ray_vec_may_have_nulls(v))
        return false;
    switch (v->type) {
    case RAY_I64:  *out = ((int64_t*)ray_data(v))[0]; return true;
    case RAY_I32:  *out = (int64_t)((int32_t*)ray_data(v))[0]; return true;
    case RAY_I16:  *out = (int64_t)((int16_t*)ray_data(v))[0]; return true;
    case RAY_U8:
    case RAY_BOOL: *out = (int64_t)((uint8_t*)ray_data(v))[0]; return true;
    case RAY_F64:  return substr_f64_count(((double*)ray_data(v))[0], out);   /* NaN: null */
    default: return false;
    }
}

/* True when a whole-column (scalar) start/length argument is null.  Such an
 * argument applies to every row, so the entire result is null — and a null
 * integer scalar is INT64_MIN, which must never reach the `scalar - 1`
 * subtraction in the row loop (signed-overflow UB).  Only scalars are tested
 * here; the per-row vector case is handled inline via ray_vec_is_null. */
static bool substr_scalar_is_null(ray_t* v) {
    if (!v) return false;
    if (ray_is_atom(v))
        return RAY_ATOM_IS_NULL(v) || (v->type == -RAY_F64 && v->f64 != v->f64);
    if (ray_is_vec(v) && v->len == 1 && v->type == RAY_F64) {
        double d = ((double*)ray_data(v))[0];
        if (d != d) return true;
    }
    if (ray_is_vec(v) && v->len == 1 && ray_vec_may_have_nulls(v))
        return ray_vec_is_null(v, 0);
    return false;
}

/* Per-row start / length argument of substr: an atom, a 1-element vector
 * (scalar), or a vector with one value per row (I64 / I32 / F64).  `ok` is
 * false for a null. */
typedef struct {
    int64_t        scalar;
    const int64_t* i64;
    const int32_t* i32;
    const double*  f64;
    ray_t*         v;          /* the vector, for null checks; NULL for scalars */
    bool           all_null;
} substr_arg_t;

static bool substr_arg_init(ray_t* v, int64_t nrows, substr_arg_t* a) {
    memset(a, 0, sizeof(*a));
    int64_t sc;
    if (substr_scalar_arg(v, &sc)) { a->scalar = sc; return true; }
    if (substr_scalar_is_null(v)) { a->all_null = true; return true; }
    if (!ray_is_vec(v) || v->len != nrows) return false;
    a->v = v;
    switch (v->type) {
    case RAY_I64: a->i64 = (const int64_t*)ray_data(v); return true;
    case RAY_I32: a->i32 = (const int32_t*)ray_data(v); return true;
    case RAY_F64: a->f64 = (const double*)ray_data(v);  return true;
    default: return false;
    }
}

static inline bool substr_arg_at(const substr_arg_t* a, int64_t r, int64_t* out) {
    if (a->all_null) return false;
    if (!a->v) { *out = a->scalar; return true; }
    if (a->i64) { int64_t x = a->i64[r]; if (x == NULL_I64) return false; *out = x; return true; }
    if (a->i32) { int32_t x = a->i32[r]; if (x == NULL_I32) return false; *out = (int64_t)x; return true; }
    return substr_f64_count(a->f64[r], out);
}

/* substr's start or length `v`, the value of the op tree `id`, as the
 * builtin takes it, into *a: an integer or F64 atom, or an I64, I32 or
 * F64 vector of one value or one per row (a float read as its integer,
 * NaN as null).  An op tree of one value (an atom
 * constant, an expression over atoms, a reduction) is that atom, though
 * the query may hand it over as a vector of it ((as 'I16 1) is an I16
 * vector of the column's length).  Anything else is the builtin's type
 * error, and a vector of another length a length error, so no value is
 * read as a type it is not.  NULL when *a is set. */
static ray_t* substr_arg_check(ray_graph_t* g, uint32_t id, ray_t* v, int64_t nrows,
                               const char* which, substr_arg_t* a) {
    memset(a, 0, sizeof(*a));
    if (ray_is_vec(v) && v->len >= 1 && op_tree_is_atom(g, id)) {
        if (ray_vec_may_have_nulls(v) && ray_vec_is_null(v, 0)) { a->all_null = true; return NULL; }
        const void* d = ray_data(v);
        switch (v->type) {
        case RAY_I64:  a->scalar = ((const int64_t*)d)[0]; return NULL;
        case RAY_I32:  a->scalar = ((const int32_t*)d)[0]; return NULL;
        case RAY_I16:  a->scalar = ((const int16_t*)d)[0]; return NULL;
        case RAY_U8:
        case RAY_BOOL: a->scalar = ((const uint8_t*)d)[0]; return NULL;
        case RAY_F64:
            if (!substr_f64_count(((const double*)d)[0], &a->scalar)) a->all_null = true;
            return NULL;
        default: break;
        }
    } else if (ray_is_atom(v)) {
        switch (v->type) {
        case -RAY_I64: case -RAY_I32: case -RAY_I16: case -RAY_U8: case -RAY_BOOL: case -RAY_F64:
            if (substr_arg_init(v, nrows, a)) return NULL;
            break;
        default: break;
        }
    } else if (ray_is_vec(v) && (v->type == RAY_I64 || v->type == RAY_I32 || v->type == RAY_F64)) {
        if (v->len != 1 && v->len != nrows)
            return ray_error("length", "substr: %s has %lld values for %lld rows",
                             which, (long long)v->len, (long long)nrows);
        if (substr_arg_init(v, nrows, a)) return NULL;
    }
    return ray_error("type", "substr: %s must be a number atom or an I64, I32 or F64 vector", which);
}

/* Substring of a STR column as descriptors over the column's own pool:
 * an inline result copies its bytes, a longer one points into the parent
 * pool at the shifted offset.  No bytes are copied and no pool is built,
 * so the pass is descriptor-bound and runs on the worker pool.  A null
 * start or length gives a null (empty) row; the empty result of a start
 * past the end is an empty row.  Returns NULL for shapes it does not take
 * (the caller keeps the general loop). */
typedef struct {
    const ray_str_t* src;
    const char*      pool;
    ray_str_t*       dst;
    substr_arg_t     start;
    substr_arg_t     len;
    _Atomic(uint32_t) any_null;
    _Atomic(uint32_t) range_err;
    _Atomic(uint64_t) pooled_bytes;   /* bytes the pooled results point at */
} substr_view_ctx_t;

static void substr_view_fn(void* vctx, uint32_t worker_id, int64_t lo, int64_t hi) {
    (void)worker_id;
    substr_view_ctx_t* c = (substr_view_ctx_t*)vctx;
    bool null_seen = false, range_seen = false;
    uint64_t pooled = 0;
    /* scalar bounds are read once, not per row */
    bool scalar = !c->start.v && !c->len.v && !c->start.all_null && !c->len.all_null;
    for (int64_t i = lo; i < hi; i++) {
        ray_str_t* d = &c->dst[i];
        memset(d, 0, sizeof(*d));
        int64_t st, ln;
        if (scalar) {
            st = c->start.scalar;
            ln = c->len.scalar;
        } else if (!substr_arg_at(&c->start, i, &st) || !substr_arg_at(&c->len, i, &ln)) {
            null_seen = true;
            continue;
        }
        const ray_str_t* s = &c->src[i];
        int64_t sl = (int64_t)s->len;
        st -= 1;                       /* 1-based → 0-based */
        if (st < 0) st = 0;
        if (st >= sl) continue;
        if (ln < 0 || ln > sl - st) ln = sl - st;
        if (ln <= 0) continue;
        const char* sp = ray_str_t_ptr(s, c->pool) + st;
        d->len = (uint32_t)ln;
        if (ln <= RAY_STR_INLINE_MAX) {
            memcpy(d->data, sp, (size_t)ln);
        } else {
            /* a pooled result needs a pooled source (an inline source is at
             * most 12 bytes, so a longer result never comes from one) */
            if ((uint64_t)s->pool_off + (uint64_t)st > UINT32_MAX) { range_seen = true; d->len = 0; continue; }
            memcpy(d->prefix, sp, 4);
            d->pool_off = s->pool_off + (uint32_t)st;
            pooled += (uint64_t)ln;
            /* hash32 stays 0: a consumer that needs it computes it once
             * (ray_str_t_hash32); hashing every substring here paid a pass
             * over the bytes that most consumers never used. */
        }
    }
    if (null_seen)  atomic_store_explicit(&c->any_null, 1, memory_order_relaxed);
    if (range_seen) atomic_store_explicit(&c->range_err, 1, memory_order_relaxed);
    if (pooled) atomic_fetch_add_explicit(&c->pooled_bytes, pooled, memory_order_relaxed);
}

/* A view whose bytes are a small share (under an eighth) of the pool it
 * points into is worth rebuilding over its own bytes: the copy costs the
 * few bytes it keeps, the pool it would otherwise pin costs the rest.  A
 * larger share stays a view — the parent pool is usually alive anyway (a
 * column, a sibling intermediate), and copying most of it would only add
 * a second copy for the view's lifetime. */
bool ray_str_view_should_compact(uint64_t pooled_bytes, int64_t pool_len) {
    return pool_len > 0 && pooled_bytes * 8 < (uint64_t)pool_len;
}

static ray_t* substr_str_view(ray_t* input, const substr_arg_t* start, const substr_arg_t* len) {
    if (!input || input->type != RAY_STR) return NULL;
    int64_t nrows = input->len;
    substr_view_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.start = *start;
    ctx.len = *len;

    ray_t* result = ray_vec_new(RAY_STR, nrows);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    result->len = nrows;
    str_resolve(input, &ctx.src, &ctx.pool);
    ray_t* owner = (input->attrs & RAY_ATTR_SLICE) ? input->slice_parent : input;
    ray_t* pool_obj = owner ? owner->str_pool : NULL;
    if (pool_obj && !RAY_IS_ERR(pool_obj)) {
        ray_retain(pool_obj);
        result->str_pool = pool_obj;
    }
    ctx.dst = (ray_str_t*)ray_data(result);
    atomic_store_explicit(&ctx.any_null, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.range_err, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.pooled_bytes, 0, memory_order_relaxed);

    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, substr_view_fn, &ctx, nrows);
    else
        substr_view_fn(&ctx, 0, 0, nrows);
    if (atomic_load_explicit(&ctx.range_err, memory_order_relaxed)) {
        ray_release(result);
        return ray_error("range", "substr: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
    }
    if (atomic_load_explicit(&ctx.any_null, memory_order_relaxed))
        result->attrs |= RAY_ATTR_HAS_NULLS;
    /* A result with no pooled descriptor (every substring fits inline)
     * has nothing in the parent pool to keep alive.  A view that does
     * point into it stays a view: the column is alive anyway, and a
     * sibling `if` over two such views can pick either side without
     * copying (a compacted view would give it two different pools). */
    if (result->str_pool &&
        atomic_load_explicit(&ctx.pooled_bytes, memory_order_relaxed) == 0) {
        ray_release(result->str_pool);
        result->str_pool = NULL;
    }
    return result;
}

/* `v`, the value of the op tree `id`, as an atom when the tree is one value
 * (an atom constant, an expression over atoms, a reduction), which the
 * query may hand over as a vector of it ((as 'I32 2) is an I32 vector of
 * the column's length), as substr_arg_check reads it beside a vector text.
 * Owned; `v` itself (retained) when it is not such a vector. */
static ray_t* substr_tree_atom(ray_graph_t* g, uint32_t id, ray_t* v) {
    if (!ray_is_vec(v) || v->len < 1 || !op_tree_is_atom(g, id)) { ray_retain(v); return v; }
    if (ray_vec_may_have_nulls(v) && ray_vec_is_null(v, 0)) return ray_typed_null((int8_t)-v->type);
    const void* d = ray_data(v);
    switch (v->type) {
    case RAY_I64:  return ray_i64(((const int64_t*)d)[0]);
    case RAY_I32:  return ray_i32(((const int32_t*)d)[0]);
    case RAY_I16:  return ray_i16(((const int16_t*)d)[0]);
    case RAY_U8:   return ray_u8(((const uint8_t*)d)[0]);
    case RAY_BOOL: return ray_bool(((const uint8_t*)d)[0] != 0);
    case RAY_F64:  return ray_f64(((const double*)d)[0]);
    default: ray_retain(v); return v;
    }
}

/* An atom text (or a value that is no text) is the builtin's call, its
 * start and length read as substr_arg_check reads them: a tree of one value
 * is that atom, so (as 'I32 2) in a select is 2, as in update and the
 * direct call (#2084).  An atom result beside a start or length vector of
 * the table's rows (a null length beside (+ x 0)) is that value in every
 * row, as update spreads it, not one row.  Consumes the three values. */
static __attribute__((noinline, cold))
ray_t* exec_substr_atom(ray_graph_t* g, ray_op_t* op, ray_op_ext_t* ext,
                        ray_t* input, ray_t* start_v, ray_t* len_v) {
    ray_t* st = substr_tree_atom(g, op_child(g, op, 1)->id, start_v);
    ray_t* ln = st && !RAY_IS_ERR(st) ? substr_tree_atom(g, ext->third_in, len_v) : NULL;
    ray_release(start_v); ray_release(len_v);
    if (!st || RAY_IS_ERR(st) || !ln || RAY_IS_ERR(ln)) {
        ray_t* err = (!st || RAY_IS_ERR(st)) ? st : ln;
        if (st && !RAY_IS_ERR(st)) ray_release(st);
        ray_release(input);
        return err ? err : ray_error("oom", NULL);
    }
    ray_t* args[3] = { input, st, ln };
    ray_t* r = ray_substr_fn(args, 3);
    int64_t rows = g->table ? ray_table_nrows(g->table) : -1;
    if (r && !RAY_IS_ERR(r) && ray_is_atom(r) && ray_is_atom(input) && rows >= 0 &&
        ((ray_is_vec(st) && st->len == rows) || (ray_is_vec(ln) && ln->len == rows))) {
        ray_t* spread = ray_vec_new(-r->type, rows);
        if (spread && !RAY_IS_ERR(spread)) {
            for (int64_t i = 0; i < rows && spread && !RAY_IS_ERR(spread); i++)
                spread = r->type == -RAY_STR ? ray_str_vec_append(spread, ray_str_ptr(r), ray_str_len(r))
                                             : ray_vec_append(spread, &r->i64);
        }
        ray_release(r);
        r = spread ? spread : ray_error("oom", NULL);
    }
    ray_release(input); ray_release(st); ray_release(ln);
    return r;
}

ray_t* exec_substr(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    ray_t* start_v = exec_node(g, op_child(g, op, 1));
    if (!input || RAY_IS_ERR(input)) { if (start_v && !RAY_IS_ERR(start_v)) ray_release(start_v); return input; }
    if (!start_v || RAY_IS_ERR(start_v)) { ray_release(input); return start_v; }

    /* Get len arg from ext node's third input id */
    ray_op_ext_t* ext = find_ext(g, op->id);
    ray_t* len_v = exec_node(g, op_node(g, ext->third_in));
    if (!len_v || RAY_IS_ERR(len_v)) { ray_release(input); ray_release(start_v); return len_v; }

    /* An atom's len aliases its payload, and a vector that is neither STR
     * nor SYM is no text; see exec_string_unary. */
    if (RAY_UNLIKELY(input->type < 0 || not_text_vec(input)))
        return exec_substr_atom(g, op, ext, input, start_v, len_v);

    int64_t nrows = input->len;
    bool is_str = (input->type == RAY_STR);

    /* start and length as the builtin takes them (substr_arg_check) */
    substr_arg_t sa, la;
    ray_t* bad = substr_arg_check(g, op_child(g, op, 1)->id, start_v, nrows, "start", &sa);
    if (!bad) bad = substr_arg_check(g, ext->third_in, len_v, nrows, "length", &la);
    if (RAY_UNLIKELY(bad)) {
        ray_release(input); ray_release(start_v); ray_release(len_v);
        return bad;
    }

    if (is_str) {
        /* Descriptors over the column's own pool, for every scalar / per-row
         * combination of start and length that reads as an integer. */
        ray_t* view = substr_str_view(input, &sa, &la);
        if (view) {
            ray_release(input);
            ray_release(start_v);
            ray_release(len_v);
            return view;
        }
    }

    ray_t* result;
    if (is_str) {
        result = ray_vec_new(RAY_STR, nrows);
    } else {
        result = ray_vec_new(RAY_SYM, nrows);
    }
    if (!result || RAY_IS_ERR(result)) { ray_release(input); ray_release(start_v); ray_release(len_v); return result; }
    if (!is_str) result->len = nrows;
    int64_t* sym_dst = is_str ? NULL : (int64_t*)ray_data(result);

    const ray_str_t* str_elems = NULL;
    const char* str_pool = NULL;
    if (is_str) str_resolve(input, &str_elems, &str_pool);

    /* A SYM column cut at scalar bounds: once per code (sym_map_by_code). */
    if (!is_str && !sa.all_null && !la.all_null && !sa.v && !la.v) {
        sym_map_op_t m = { .opc = OP_SUBSTR, .st = sa.scalar - 1 < 0 ? 0 : sa.scalar - 1, .ln = la.scalar };
        ray_t* res = NULL;
        int rc = sym_map_column(input, &m, &res);
        if (rc != 0) {
            ray_release(result);
            ray_release(input); ray_release(start_v); ray_release(len_v);
            return rc < 0 ? ray_error("cancel", NULL) : res;
        }
    }

    for (int64_t i = 0; i < nrows; i++) {
        /* Propagate null — from input, start, or length */
        /* STR input has no null; start/len are I64 and can be null. */
        int64_t st, ln;
        if (!substr_arg_at(&sa, i, &st) || !substr_arg_at(&la, i, &ln)) {
            if (is_str) {
                result = ray_str_vec_append_take(result, "", 0);
                if (RAY_IS_ERR(result)) break;
                ray_vec_set_null(result, result->len - 1, true);
            } else {
                sym_dst[i] = 0;
                ray_vec_set_null(result, i, true);
            }
            continue;
        }
        const char* sp; size_t sl;
        if (is_str) {
            sp = ray_str_t_ptr(&str_elems[i], str_pool);
            sl = str_elems[i].len;
        } else {
            sym_elem(input, i, &sp, &sl);
        }
        st -= 1; /* 1-based → 0-based */
        if (st < 0) st = 0;
        if ((size_t)st >= sl) {
            if (is_str) {
                result = ray_str_vec_append_take(result, "", 0);
                if (RAY_IS_ERR(result)) break;
            }
            else { sym_dst[i] = ray_sym_intern("", 0); }
            continue;
        }
        if (ln < 0 || ln > (int64_t)(sl - (size_t)st)) ln = (int64_t)sl - st;
        if (is_str) {
            result = ray_str_vec_append_take(result, sp + st, (size_t)ln);
            if (RAY_IS_ERR(result)) break;
        } else {
            sym_dst[i] = ray_sym_intern(sp + st, (size_t)ln);
            if (sym_dst[i] < 0) {
                ray_release(result);
                result = ray_sym_intern_error(sp + st, (size_t)ln);
                break;
            }
        }
    }
    ray_release(input); ray_release(start_v); ray_release(len_v);
    return result;
}

/* REPLACE(str, from, to) */
ray_t* exec_replace(ray_graph_t* g, ray_op_t* op) {
    ray_t* input = exec_node(g, op_child(g, op, 0));
    ray_t* from_v = exec_node(g, op_child(g, op, 1));
    if (!input || RAY_IS_ERR(input)) { if (from_v && !RAY_IS_ERR(from_v)) ray_release(from_v); return input; }
    if (!from_v || RAY_IS_ERR(from_v)) { ray_release(input); return from_v; }

    ray_op_ext_t* ext = find_ext(g, op->id);
    ray_t* to_v = exec_node(g, op_node(g, ext->third_in));
    if (!to_v || RAY_IS_ERR(to_v)) { ray_release(input); ray_release(from_v); return to_v; }

    /* An atom's len aliases its payload; see exec_string_unary. */
    if (input->type < 0) {
        ray_t* args[3] = { input, from_v, to_v };
        ray_t* r = ray_replace_fn(args, 3);
        ray_release(input); ray_release(from_v); ray_release(to_v);
        return r;
    }

    /* from and to are string or symbol atoms, as for an atom input
     * (replace_atom): a symbol is its text, never a string header.  A query
     * compiles any expression into these slots, so a column, a vector or
     * another type is refused here, as is an input that is not text. */
    const char* from_str = NULL;
    const char* to_str = NULL;
    size_t from_len = 0, to_len = 0;
    bool from_ok = exec_string_atom_arg(from_v, &from_str, &from_len);
    if (!from_ok || !exec_string_atom_arg(to_v, &to_str, &to_len)) {
        ray_release(input); ray_release(from_v); ray_release(to_v);
        return ray_error("type", "replace: %s must be string or symbol atom",
                         from_ok ? "to" : "from");
    }
    if (input->type != RAY_STR && input->type != RAY_SYM) {
        int8_t t = input->type;
        ray_release(input); ray_release(from_v); ray_release(to_v);
        return ray_error("type", "replace: expected string or symbol, got %s", ray_type_name(t));
    }

    int64_t nrows = input->len;
    bool is_str = (input->type == RAY_STR);

    /* A SYM column: once per distinct code (sym_map_by_code). */
    {
        sym_map_op_t m = { .opc = OP_REPLACE, .from = from_str, .from_len = from_len, .to = to_str, .to_len = to_len };
        ray_t* res = NULL;
        int rc = sym_map_column(input, &m, &res);
        if (rc != 0) {
            ray_release(input); ray_release(from_v); ray_release(to_v);
            return rc < 0 ? ray_error("cancel", NULL) : res;
        }
    }

    ray_t* result;
    if (is_str) {
        result = ray_vec_new(RAY_STR, nrows);
    } else {
        result = ray_vec_new(RAY_SYM, nrows);
    }
    if (!result || RAY_IS_ERR(result)) { ray_release(input); ray_release(from_v); ray_release(to_v); return result; }
    if (!is_str) result->len = nrows;
    int64_t* sym_dst = is_str ? NULL : (int64_t*)ray_data(result);

    const ray_str_t* str_elems = NULL;
    const char* str_pool = NULL;
    if (is_str) str_resolve(input, &str_elems, &str_pool);

    /* STR/SYM have no null — every row is a value. */
    for (int64_t i = 0; i < nrows; i++) {
        const char* sp; size_t sl;
        if (is_str) {
            sp = ray_str_t_ptr(&str_elems[i], str_pool);
            sl = str_elems[i].len;
        } else {
            sym_elem(input, i, &sp, &sl);
        }
        /* Simple find-and-replace-all */
        /* Worst case: every char is a match, each replaced by to_len bytes.
         * Guard against size_t overflow when to_len >> from_len. */
        size_t n_matches = (from_len > 0) ? sl / from_len : 0;
        size_t worst;
        if (from_len > 0 && to_len > from_len && n_matches > SIZE_MAX / to_len) {
            worst = SIZE_MAX; /* overflow → cap at max; scratch_alloc will OOM */
        } else if (from_len > 0 && to_len >= from_len) {
            /* Expanding or same-size: max output when every chunk matches */
            worst = n_matches * to_len + (sl % from_len) + 1;
        } else {
            /* Shrinking or from_len==0: max output when nothing matches → sl */
            worst = sl + 1;
        }
        char sbuf[8192];
        char* buf = sbuf;
        ray_t* dyn_hdr = NULL;
        if (worst > sizeof(sbuf)) {
            buf = (char*)scratch_alloc(&dyn_hdr, worst);
            if (!buf) {
                ray_release(result);
                ray_release(input); ray_release(from_v); ray_release(to_v);
                return ray_error("oom", NULL);
            }
        }
        size_t buf_cap = dyn_hdr ? worst : sizeof(sbuf);
        size_t bi = 0;
        for (size_t j = 0; j < sl; ) {
            if (from_len > 0 && j + from_len <= sl && memcmp(sp + j, from_str, from_len) == 0) {
                if (bi + to_len < buf_cap) { memcpy(buf + bi, to_str, to_len); bi += to_len; }
                j += from_len;
            } else {
                if (bi < buf_cap - 1) buf[bi++] = sp[j];
                j++;
            }
        }
        if (is_str) {
            ray_t* prev = result;
            result = ray_str_vec_append(result, buf, bi);   /* plain: keeps the input for its own failure path (#1864) */
            if (RAY_IS_ERR(result)) { ray_release(prev); scratch_free(dyn_hdr); break; }
        } else {
            buf[bi] = '\0';
            sym_dst[i] = ray_sym_intern(buf, bi);
            if (sym_dst[i] < 0) {
                ray_release(result);
                result = ray_sym_intern_error(buf, bi);
                scratch_free(dyn_hdr);
                break;
            }
        }
        scratch_free(dyn_hdr);
    }
    ray_release(input); ray_release(from_v); ray_release(to_v);
    return result;
}

/* Shared text kernel. Consumes one reference to each argument.  A STR
 * vector makes the result STR; `str_out` says a STR atom does too (a cell
 * of a STR column read row by row).  The STR null "" and the SYM null are
 * empty text wherever they come from (a column's cell, a reduced cell or a
 * literal), as the eager (concat "" "a") is "a" (#1584): no operand nulls
 * the row. */
static ray_t* concat_text_values(ray_t** args, int n_args, bool str_out) {
    /* Only atoms broadcast. A one-row vector is still a vector, and an
     * empty vector must never be indexed as if it contained row zero. */
    int64_t nrows = 1;
    bool out_str = str_out, has_vector = false;
    for (int a = 0; a < n_args; a++) {
        if (args[a]->type == RAY_STR) out_str = true;
        if (ray_is_atom(args[a])) continue;
        if (has_vector && args[a]->len != nrows) {
            for (int i = 0; i < n_args; i++) ray_release(args[i]);
            return ray_error("length", "concat: text columns must have equal lengths");
        }
        nrows = args[a]->len;
        has_vector = true;
    }
    /* One SYM column among constants: once per distinct code
     * (sym_map_by_code), the constants' bytes gathered before and after
     * it.  A null constant is empty text, as the row loop has it. */
    if (!out_str && has_vector) {
        int col = -1;
        bool fits = true;
        size_t pre_len = 0, post_len = 0;
        for (int a = 0; a < n_args && fits; a++) {
            if (args[a]->type == RAY_SYM) { fits = col < 0; col = a; continue; }
            if (args[a]->type != -RAY_STR && args[a]->type != -RAY_SYM) { fits = false; break; }
            size_t l = 0;
            if (args[a]->type == -RAY_STR) l = ray_str_len(args[a]);
            else { ray_t* st = ray_sym_str(args[a]->i64); if (st) l = ray_str_len(st); }
            if (col < 0) pre_len += l; else post_len += l;
        }
        if (fits && col >= 0 && args[col]->len >= SYM_MAP_MIN_ROWS) {
            ray_t* khdr = NULL;
            char* kb = (char*)scratch_alloc(&khdr, pre_len + post_len + 1);
            if (kb) {
                size_t bi = 0;
                for (int a = 0; a < n_args; a++) {
                    if (a == col) continue;
                    const char* sp = NULL; size_t l = 0;
                    if (args[a]->type == -RAY_STR) { sp = ray_str_ptr(args[a]); l = ray_str_len(args[a]); }
                    else { ray_t* st = ray_sym_str(args[a]->i64); if (st) { sp = ray_str_ptr(st); l = ray_str_len(st); } }
                    if (sp && l) { memcpy(kb + bi, sp, l); bi += l; }
                }
                sym_map_op_t m = { .opc = OP_CONCAT, .pre = kb, .pre_len = pre_len,
                                   .post = kb + pre_len, .post_len = post_len };
                ray_t* res = NULL;
                int rc = sym_map_column(args[col], &m, &res);
                scratch_free(khdr);
                if (rc != 0) {
                    for (int i = 0; i < n_args; i++) ray_release(args[i]);
                    return rc < 0 ? ray_error("cancel", NULL) : res;
                }
            }
        }
    }

    ray_t* result = ray_vec_new(out_str ? RAY_STR : RAY_SYM, nrows);
    if (!result || RAY_IS_ERR(result)) {
        for (int i = 0; i < n_args; i++) ray_release(args[i]);
        return result;
    }
    if (!out_str) result->len = nrows;
    int64_t* dst = out_str ? NULL : (int64_t*)ray_data(result);

    for (int64_t r = 0; r < nrows; r++) {
        /* Pre-scan to compute total concat length for this row */
        size_t total = 0;
        for (int a = 0; a < n_args; a++) {
            int8_t t = args[a]->type;
            if (t == RAY_STR) {
                const ray_str_t* elems; const char* p;
                str_resolve(args[a], &elems, &p);
                int64_t ar = r;
                total += elems[ar].len;
            } else if (RAY_IS_SYM(t)) {
                const char* sp; size_t sl;
                int64_t ar = r;
                sym_elem(args[a], ar, &sp, &sl);
                total += sl;
            } else if (t == -RAY_STR) {
                total += ray_str_len(args[a]);
            } else if (t == -RAY_SYM) {
                /* A symbol literal or a scalar such as (first s): RAY_IS_SYM
                 * matches SYM vectors only, so its text was left out and
                 * (concat 'ab 'cd) came back null. */
                ray_t* st = ray_sym_str(args[a]->i64);
                if (st) total += ray_str_len(st);
            }
        }
        char sbuf[8192];
        char* buf = sbuf;
        ray_t* dyn_hdr = NULL;
        size_t buf_cap = sizeof(sbuf);
        if (total >= sizeof(sbuf)) {
            buf = (char*)scratch_alloc(&dyn_hdr, total + 1);
            if (!buf) {
                ray_release(result);
                for (int i = 0; i < n_args; i++) ray_release(args[i]);
                return ray_error("oom", NULL);
            }
            buf_cap = total + 1;
        }
        size_t bi = 0;
        for (int a = 0; a < n_args; a++) {
            int8_t t = args[a]->type;
            if (t == RAY_STR) {
                const ray_str_t* elems; const char* pool;
                str_resolve(args[a], &elems, &pool);
                int64_t ar = r;
                const char* sp = ray_str_t_ptr(&elems[ar], pool);
                size_t sl = elems[ar].len;
                if (bi + sl < buf_cap) { memcpy(buf + bi, sp, sl); bi += sl; }
            } else if (RAY_IS_SYM(t)) {
                const char* sp; size_t sl;
                int64_t ar = r;
                sym_elem(args[a], ar, &sp, &sl);
                if (bi + sl < buf_cap) { memcpy(buf + bi, sp, sl); bi += sl; }
            } else if (t == -RAY_STR) {
                const char* sp = ray_str_ptr(args[a]);
                size_t sl = ray_str_len(args[a]);
                if (sp && bi + sl < buf_cap) { memcpy(buf + bi, sp, sl); bi += sl; }
            } else if (t == -RAY_SYM) {
                ray_t* st = ray_sym_str(args[a]->i64);
                const char* sp = st ? ray_str_ptr(st) : NULL;
                size_t sl = st ? ray_str_len(st) : 0;
                if (sp && bi + sl < buf_cap) { memcpy(buf + bi, sp, sl); bi += sl; }
            }
        }
        if (out_str) {
            ray_t* prev = result;
            result = ray_str_vec_append(result, buf, bi);   /* plain: keeps the input for its own failure path (#1864) */
            if (RAY_IS_ERR(result)) { ray_release(prev); scratch_free(dyn_hdr); break; }
        } else {
            buf[bi] = '\0';
            dst[r] = ray_sym_intern(buf, bi);
            if (dst[r] < 0) {
                ray_release(result);
                result = ray_sym_intern_error(buf, bi);
                scratch_free(dyn_hdr);
                break;
            }
        }
        scratch_free(dyn_hdr);
    }
    for (int i = 0; i < n_args; i++) ray_release(args[i]);
    return result;
}

/* CONCAT(a, b, ...) */
ray_t* exec_concat(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "concat: the plan node has no extension");
    int64_t raw_nargs = ext->sym;
    if (raw_nargs < 2 || raw_nargs > 255) return ray_error("arity", "concat: expected 2 to 255 arguments, got %lld", (long long)raw_nargs);
    int n_args = (int)raw_nargs;

    /* Evaluate all inputs */
    ray_t* args_stack[16];
    ray_t** args = args_stack;
    ray_t* args_hdr = NULL;
    if (n_args > 16) {
        args = (ray_t**)scratch_calloc(&args_hdr, (size_t)n_args * sizeof(ray_t*));
        if (!args) return ray_error("oom", NULL);
    }

    args[0] = exec_node(g, op_child(g, op, 0));
    args[1] = exec_node(g, op_child(g, op, 1));
    uint32_t* trail = (uint32_t*)((char*)(ext + 1));
    for (int i = 2; i < n_args; i++) {
        args[i] = exec_node(g, &g->nodes[trail[i - 2]]);
    }
    /* Error check */
    for (int i = 0; i < n_args; i++) {
        if (!args[i] || RAY_IS_ERR(args[i])) {
            ray_t* err = args[i];
            for (int j = 0; j < n_args; j++) {
                if (j != i && args[j] && !RAY_IS_ERR(args[j])) ray_release(args[j]);
            }
            scratch_free(args_hdr);
            return err;
        }
    }

    /* An operand that reduces a text column to one value (first, last, min,
     * max) is a cell of the rows: a cell of a STR column makes the result
     * STR, as a STR column itself does, at every operand position. */
    bool str_out = false;
    for (int i = 0; i < n_args; i++) {
        ray_op_t* child = i < 2 ? op_child(g, op, i) : &g->nodes[trail[i - 2]];
        if (child && (child->opcode == OP_FIRST || child->opcode == OP_LAST ||
                      child->opcode == OP_MIN || child->opcode == OP_MAX) &&
            child->out_type == RAY_STR)
            str_out = true;
    }
    ray_t* result = concat_text_values(args, n_args, str_out);
    scratch_free(args_hdr);
    return result;
}

/* Query fallback uses the same text kernel after checking argument syntax.
 * Ordinary builtin calls retain collection semantics. */
ray_t* ray_concat_text_fn(ray_t* a, ray_t* b, bool str_out) {
    bool atoms = ray_is_atom(a) && ray_is_atom(b);
    /* A null operand, cell or literal, is empty text (#1584). */
    bool a_null = RAY_ATOM_IS_NULL(a), b_null = RAY_ATOM_IS_NULL(b);
    /* Two STR atoms join as strings, as the planner folds them. */
    if (a->type == -RAY_STR && b->type == -RAY_STR)
        return ray_concat_fn(a, b);
    if (atoms && (a->type == -RAY_SYM || a->type == -RAY_STR) &&
        (b->type == -RAY_SYM || b->type == -RAY_STR)) {
        /* Two cells, the row-by-row case: build the atom directly rather
         * than a one-row vector that is unpacked again. */
        ray_t* sa = a->type == -RAY_SYM && !a_null ? ray_sym_str(a->i64) : NULL;
        ray_t* sb = b->type == -RAY_SYM && !b_null ? ray_sym_str(b->i64) : NULL;
        if ((a->type == -RAY_SYM && !a_null && !sa) || (b->type == -RAY_SYM && !b_null && !sb)) {
            if (sa) ray_release(sa);
            if (sb) ray_release(sb);
            return ray_error("oom", NULL);
        }
        const char* pa = a_null ? "" : sa ? ray_str_ptr(sa) : ray_str_ptr(a);
        const char* pb = b_null ? "" : sb ? ray_str_ptr(sb) : ray_str_ptr(b);
        size_t la = a_null ? 0 : sa ? ray_str_len(sa) : ray_str_len(a);
        size_t lb = b_null ? 0 : sb ? ray_str_len(sb) : ray_str_len(b);
        char small[256];
        ray_t* hdr = NULL;
        char* buf = la + lb <= sizeof small ? small : (char*)scratch_calloc(&hdr, la + lb + 1);
        ray_t* out;
        if (!buf) out = ray_error("oom", NULL);
        else {
            memcpy(buf, pa, la);
            memcpy(buf + la, pb, lb);
            int64_t id = str_out ? 0 : ray_sym_intern(buf, la + lb);
            out = str_out ? ray_str(buf, la + lb)
                : id < 0  ? ray_sym_intern_error(buf, la + lb)
                :           ray_sym(id);
        }
        if (hdr) scratch_free(hdr);
        if (sa) ray_release(sa);
        if (sb) ray_release(sb);
        return out;
    }
    ray_t* args[2] = { a, b };
    ray_retain(a);
    ray_retain(b);
    ray_t* result = concat_text_values(args, 2, str_out);
    if (!atoms || !result || RAY_IS_ERR(result)) return result;
    int allocated = 0;
    ray_t* atom = collection_elem(result, 0, &allocated);
    if (atom && !allocated) ray_retain(atom);
    ray_release(result);
    return atom;
}
