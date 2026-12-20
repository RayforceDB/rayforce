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

/* The group-by sink of a streamed select (stream_sink.h).
 *
 * A push maps each row to its group in two parallel passes and a serial
 * merge: each task (a run of rows) numbers the key tuples it meets in a
 * small map of its own, writing a local id a row; the main thread then
 * takes every task's tuples in task order, local id order — so in the
 * order of their first rows — into the sink's map, and a second pass turns
 * the local ids into group ids.  The aggregates then update per-worker
 * state slabs over the rows (agg_vtable_t.update_batch), merged into the
 * sink's states; a count distinct adds the (group, value) pairs to its
 * resumable sets. */

#include <stdatomic.h>
#include <string.h>
#include "rayforce.h"
#include "core/pool.h"
#include "mem/heap.h"
#include "ops/internal.h"
#include "ops/agg_acc.h"
#include "ops/agg_registry.h"
#include "ops/cdfuse.h"
#include "ops/hash.h"
#include "ops/stream_sink.h"
#include "table/sym.h"
#include "table/domain.h"
#include "vec/vec.h"
#include "vec/str.h"

#define SS_TASK_ROWS   65536            /* rows a task of a push (a multiple of RAY_MORSEL_ELEMS) */
#define SS_SMALL_DOM   65536            /* SYM domains read through their runtime lookup */
#define SS_LMAP_MIN    64               /* first slots of a task's map */

static int64_t g_ss_chunk_rows;         /* ray_stream_test_chunk_rows */
static _Atomic(uint64_t) g_ss_runs;

void ray_stream_test_chunk_rows(int64_t rows) { g_ss_chunk_rows = rows > 0 ? rows : 0; }
int64_t ray_stream_test_chunk_rows_get(void) { return g_ss_chunk_rows; }
uint64_t ray_stream_test_runs(void) { return atomic_load_explicit(&g_ss_runs, memory_order_relaxed); }
void ray_stream_test_note_run(void) { atomic_fetch_add_explicit(&g_ss_runs, 1, memory_order_relaxed); }

/* The id space of a SYM column across pushes: the runtime table (dom NULL),
 * which a small domain reaches through its lookup, or one large domain's
 * own ids. */
typedef struct {
    bool              set;
    ray_sym_domain_t* dom;   /* retained */
} ss_space_t;

typedef struct {
    int64_t    name;
    int8_t     type;          /* 0 before the first push */
    ss_space_t sp;
    ray_t*     strs;          /* STR: each group's string, in group order */
} ss_key_t;

typedef struct {
    uint16_t            op;
    int64_t             name;
    int8_t              type;  /* 0 before the first push */
    const agg_vtable_t* vt;    /* the streaming aggregates */
    char*               st;    /* [cap_g * vt->state_size] */
    ray_cd_stream_t*    cd;    /* count distinct */
    ss_space_t          sp;
} ss_agg_t;

struct ray_stream_sink_s {
    int       nk, na;
    ss_key_t  keys[RAY_STREAM_MAX_KEYS];
    ss_agg_t  aggs[RAY_STREAM_MAX_AGGS];
    int64_t*  kv;              /* [cap_g * nk] each group's key cells */
    uint64_t* kh;              /* [cap_g] each group's tuple hash */
    uint32_t* slot;            /* [mcap] group + 1 */
    uint64_t  mcap;
    int64_t   G, cap_g, max_groups, budget;
};

static inline uint64_t ss_mix(uint64_t h) {
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static inline uint64_t ss_hash(const int64_t* k, int nk) {
    uint64_t h = 0x9E3779B97F4A7C15ULL;
    for (int j = 0; j < nk; j++) h = ss_mix(h ^ ((uint64_t)k[j] * 0xC2B2AE3D27D4EB4FULL));
    return h;
}

/* A column's cells as the sink keys them: integers widened with their
 * sign (BOOL/U8 and SYM ids without), a SYM id through its lookup, a
 * string by the hash of its bytes (its equality by the bytes). */
typedef struct {
    const void*    data;
    int8_t         type;
    uint8_t        attrs;
    const int64_t* lut;
    const char*    pool;      /* STR */
} ss_col_t;

static inline int64_t ss_cell(const ss_col_t* c, int64_t r) {
    if (c->type == RAY_STR) {
        const ray_str_t* e = (const ray_str_t*)c->data + r;
        return (int64_t)ray_hash_bytes(ray_str_t_ptr(e, c->pool), e->len);
    }
    int64_t v = read_col_i64(c->data, r, c->type, c->attrs);
    return c->lut ? c->lut[v] : v;
}

/* The string pool of a STR vector (its owner's, for a slice). */
static const char* ss_str_pool(ray_t* v) {
    while ((v->attrs & RAY_ATTR_SLICE) && v->slice_parent) v = v->slice_parent;
    return v->str_pool && !RAY_IS_ERR(v->str_pool) ? (const char*)ray_data(v->str_pool) : NULL;
}

static bool ss_key_type_ok(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_SYM:
        return true;
    default:
        return false;
    }
}

/* The id space of the SYM column `col` against the space the earlier pushes
 * fixed: *lut the lookup to the runtime table (NULL when the ids are read as
 * they are).  False when the column's ids are of another space. */
static bool ss_sym_space(ss_space_t* sp, ray_t* col, const int64_t** lut) {
    ray_sym_domain_t* d = ray_sym_vec_domain(col);
    ray_sym_domain_t* rt = ray_sym_runtime_domain();
    *lut = NULL;
    if (!sp->set) {
        sp->set = true;
        if (d != rt && ray_sym_domain_count(d) > SS_SMALL_DOM) {
            ray_sym_domain_retain(d);
            sp->dom = d;
        }
    }
    if (sp->dom) return d == sp->dom;
    if (d == rt) return true;
    if (ray_sym_domain_count(d) > SS_SMALL_DOM) return false;
    *lut = ray_sym_domain_runtime_lut(d);
    return *lut != NULL;
}

ray_stream_sink_t* ray_stream_sink_open(int nk, const int64_t* key_names, int na, const uint16_t* ops,
                                        const int64_t* in_names, int64_t max_groups, int64_t budget) {
    if (nk < 1 || nk > RAY_STREAM_MAX_KEYS || na < 0 || na > RAY_STREAM_MAX_AGGS) return NULL;
    ray_stream_sink_t* s = (ray_stream_sink_t*)ray_calloc_raw(sizeof(*s));
    if (!s) return NULL;
    s->nk = nk;
    s->na = na;
    for (int j = 0; j < nk; j++) s->keys[j].name = key_names[j];
    for (int i = 0; i < na; i++) { s->aggs[i].op = ops[i]; s->aggs[i].name = in_names[i]; }
    s->max_groups = max_groups;
    s->budget = budget;
    s->mcap = 64;
    s->slot = (uint32_t*)ray_calloc_raw(s->mcap * sizeof(uint32_t));
    if (!s->slot) { ray_stream_sink_free(s); return NULL; }
    return s;
}

void ray_stream_sink_free(ray_stream_sink_t* s) {
    if (!s) return;
    for (int j = 0; j < s->nk; j++) {
        if (s->keys[j].sp.dom) ray_sym_domain_release(s->keys[j].sp.dom);
        if (s->keys[j].strs) ray_release(s->keys[j].strs);
    }
    for (int i = 0; i < s->na; i++) {
        ss_agg_t* a = &s->aggs[i];
        if (a->sp.dom) ray_sym_domain_release(a->sp.dom);
        ray_free_raw(a->st);
        ray_cd_stream_close(a->cd);
    }
    ray_free_raw(s->kv);
    ray_free_raw(s->kh);
    ray_free_raw(s->slot);
    ray_free_raw(s);
}

int64_t ray_stream_sink_groups(const ray_stream_sink_t* s) { return s ? s->G : 0; }

/* Room for `want` groups: key cells, hashes and every aggregate's states
 * (the new ones initialised). */
static bool ss_reserve(ray_stream_sink_t* s, int64_t want) {
    if (want <= s->cap_g) return true;
    int64_t cap = s->cap_g ? s->cap_g : 64;
    while (cap < want) cap *= 2;
    int64_t* kv = (int64_t*)ray_alloc_raw((size_t)cap * (size_t)s->nk * sizeof(int64_t));
    uint64_t* kh = (uint64_t*)ray_alloc_raw((size_t)cap * sizeof(uint64_t));
    if (!kv || !kh) { ray_free_raw(kv); ray_free_raw(kh); return false; }
    if (s->G) {
        memcpy(kv, s->kv, (size_t)s->G * (size_t)s->nk * sizeof(int64_t));
        memcpy(kh, s->kh, (size_t)s->G * sizeof(uint64_t));
    }
    ray_free_raw(s->kv); ray_free_raw(s->kh);
    s->kv = kv; s->kh = kh;
    for (int i = 0; i < s->na; i++) {
        ss_agg_t* a = &s->aggs[i];
        if (!a->vt) continue;
        size_t sz = a->vt->state_size;
        char* st = (char*)ray_alloc_raw((size_t)cap * sz);
        if (!st) return false;
        if (s->G) memcpy(st, a->st, (size_t)s->G * sz);
        for (int64_t g = s->G; g < cap; g++) a->vt->init(st + (size_t)g * sz);
        ray_free_raw(a->st);
        a->st = st;
    }
    s->cap_g = cap;
    return true;
}

/* ---- the row -> group passes ---- */

typedef struct {
    uint32_t* tag;      /* [cap] local id + 1 */
    uint64_t* lh;       /* [SS_TASK_ROWS] each local tuple's hash */
    uint64_t  cap;      /* slots in use this task */
    uint64_t  tcap;     /* slots allocated */
} ss_lmap_t;

typedef struct {
    int             nk;
    ss_col_t        kc[RAY_STREAM_MAX_KEYS];
    int64_t         n, ntask;
    uint32_t*       gid;     /* [n] local id, then group id */
    int64_t*        gid64;   /* [n] group id (count distinct), or NULL */
    int32_t*        first;   /* [n] task t's local ids at t*SS_TASK_ROWS: first row, then group */
    int64_t*        nloc;    /* [ntask] */
    ss_lmap_t*      maps;    /* [W] */
    bool            has_str; /* a STR key: equal cells are equal hashes */
    _Atomic(bool)   oom;
} ss_gid_ctx_t;

/* Rows a and b of the chunk hold the same tuple (cells k of row a). */
static inline bool ss_rows_eq(const ss_gid_ctx_t* c, int64_t a, int64_t b, const int64_t* k) {
    for (int j = 0; j < c->nk; j++) {
        const ss_col_t* kc = &c->kc[j];
        if (kc->type == RAY_STR) {
            if (!ray_str_t_eq((const ray_str_t*)kc->data + a, kc->pool, (const ray_str_t*)kc->data + b, kc->pool))
                return false;
        } else if (ss_cell(kc, b) != k[j]) return false;
    }
    return true;
}

/* The sink's group of the tuple of row r of the chunk (cells k, hash h),
 * added when new: its id, -1 when memory ran out, -2 past max_groups. */
static int64_t ss_group(ray_stream_sink_t* s, const ss_gid_ctx_t* c, int64_t r, const int64_t* k, uint64_t h) {
    const int nk = s->nk;
    uint64_t mask = s->mcap - 1;
    uint64_t i = h & mask;
    for (;;) {
        uint32_t t = s->slot[i];
        if (!t) break;
        int64_t g = (int64_t)t - 1;
        if (s->kh[g] == h && !memcmp(s->kv + g * nk, k, (size_t)nk * sizeof(int64_t))) {
            bool eq = true;
            for (int j = 0; eq && j < nk; j++) {
                const ss_col_t* kc = &c->kc[j];
                if (kc->type != RAY_STR) continue;
                ray_t* sv = s->keys[j].strs;
                eq = ray_str_t_eq((const ray_str_t*)kc->data + r, kc->pool,
                                  (const ray_str_t*)ray_data(sv) + g, ss_str_pool(sv));
            }
            if (eq) return g;
        }
        i = (i + 1) & mask;
    }
    if (s->G >= s->max_groups) return -2;
    if (!ss_reserve(s, s->G + 1)) return -1;
    for (int j = 0; j < nk; j++) {
        const ss_col_t* kc = &c->kc[j];
        if (kc->type != RAY_STR) continue;
        const ray_str_t* e = (const ray_str_t*)kc->data + r;
        ray_t* sv = s->keys[j].strs;
        if (!sv) {
            sv = ray_vec_new(RAY_STR, 16);
            if (!sv || RAY_IS_ERR(sv)) { if (sv) ray_error_free(sv); return -1; }
        }
        ray_t* nv = ray_str_vec_append(sv, ray_str_t_ptr(e, kc->pool), e->len);
        if (!nv || RAY_IS_ERR(nv)) { if (nv) ray_error_free(nv); s->keys[j].strs = sv; return -1; }
        s->keys[j].strs = nv;
    }
    int64_t g = s->G++;
    memcpy(s->kv + g * nk, k, (size_t)nk * sizeof(int64_t));
    s->kh[g] = h;
    s->slot[i] = (uint32_t)(g + 1);
    if ((uint64_t)s->G * 2 > s->mcap) {
        uint64_t nc = s->mcap * 2;
        uint32_t* ns = (uint32_t*)ray_calloc_raw(nc * sizeof(uint32_t));
        if (!ns) return -1;
        for (int64_t q = 0; q < s->G; q++) {
            uint64_t j = s->kh[q] & (nc - 1);
            while (ns[j]) j = (j + 1) & (nc - 1);
            ns[j] = (uint32_t)(q + 1);
        }
        ray_free_raw(s->slot);
        s->slot = ns;
        s->mcap = nc;
    }
    return g;
}

static bool ss_lmap_grow(ss_lmap_t* m, int64_t nl) {
    uint64_t nc = m->cap * 2;
    if (nc > m->tcap) {
        uint32_t* t = (uint32_t*)ray_alloc_raw((size_t)nc * sizeof(uint32_t));
        if (!t) return false;
        ray_free_raw(m->tag);
        m->tag = t;
        m->tcap = nc;
    }
    memset(m->tag, 0, (size_t)nc * sizeof(uint32_t));
    for (int64_t l = 0; l < nl; l++) {
        uint64_t j = m->lh[l] & (nc - 1);
        while (m->tag[j]) j = (j + 1) & (nc - 1);
        m->tag[j] = (uint32_t)(l + 1);
    }
    m->cap = nc;
    return true;
}

static void ss_local_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    ss_gid_ctx_t* c = (ss_gid_ctx_t*)raw;
    ss_lmap_t* m = &c->maps[wid];
    const int nk = c->nk;
    int64_t k[RAY_STREAM_MAX_KEYS], last[RAY_STREAM_MAX_KEYS];
    int64_t lastrow = 0;
    for (int64_t t = start; t < end; t++) {
        if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;
        int64_t r0 = t * SS_TASK_ROWS;
        int64_t r1 = r0 + SS_TASK_ROWS < c->n ? r0 + SS_TASK_ROWS : c->n;
        int32_t* fr = c->first + r0;
        m->cap = SS_LMAP_MIN;
        memset(m->tag, 0, (size_t)m->cap * sizeof(uint32_t));
        int64_t nl = 0;
        uint32_t lastid = 0;
        bool have_last = false;
        for (int64_t r = r0; r < r1; r++) {
            for (int j = 0; j < nk; j++) k[j] = ss_cell(&c->kc[j], r);
            if (have_last && !memcmp(k, last, (size_t)nk * sizeof(int64_t)) &&
                (!c->has_str || ss_rows_eq(c, r, lastrow, k))) { c->gid[r] = lastid; continue; }
            uint64_t h = ss_hash(k, nk);
            uint64_t mask = m->cap - 1;
            uint64_t i = h & mask;
            uint32_t id = 0;
            for (;;) {
                uint32_t tg = m->tag[i];
                if (!tg) break;
                uint32_t l = tg - 1;
                if (m->lh[l] == h && ss_rows_eq(c, r, r0 + fr[l], k)) { id = tg; break; }
                i = (i + 1) & mask;
            }
            if (!id) {
                id = (uint32_t)(nl + 1);
                m->lh[nl] = h;
                fr[nl] = (int32_t)(r - r0);
                m->tag[i] = id;
                nl++;
                if ((uint64_t)nl * 2 > m->cap && !ss_lmap_grow(m, nl)) {
                    atomic_store_explicit(&c->oom, true, memory_order_relaxed);
                    return;
                }
            }
            lastid = id - 1;
            c->gid[r] = lastid;
            memcpy(last, k, (size_t)nk * sizeof(int64_t));
            lastrow = r;
            have_last = true;
        }
        c->nloc[t] = nl;
    }
}

static void ss_remap_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    ss_gid_ctx_t* c = (ss_gid_ctx_t*)raw;
    for (int64_t t = start; t < end; t++) {
        int64_t r0 = t * SS_TASK_ROWS;
        int64_t r1 = r0 + SS_TASK_ROWS < c->n ? r0 + SS_TASK_ROWS : c->n;
        const int32_t* fr = c->first + r0;
        for (int64_t r = r0; r < r1; r++) {
            uint32_t g = (uint32_t)fr[c->gid[r]];
            c->gid[r] = g;
            if (c->gid64) c->gid64[r] = (int64_t)g;
        }
    }
}

/* ---- the aggregates' update ---- */

typedef struct {
    ray_stream_sink_t* s;
    int64_t            n, ntask, G;
    const uint32_t*    gid;
    const void*        vals[RAY_STREAM_MAX_AGGS];
    uint8_t            esz[RAY_STREAM_MAX_AGGS];
    bool               nulls[RAY_STREAM_MAX_AGGS];
    char*              ws[RAY_STREAM_MAX_AGGS];   /* [W * G * state] */
} ss_upd_ctx_t;

static void ss_update_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    ss_upd_ctx_t* c = (ss_upd_ctx_t*)raw;
    for (int64_t t = start; t < end; t++) {
        int64_t r0 = t * SS_TASK_ROWS;
        int64_t r1 = r0 + SS_TASK_ROWS < c->n ? r0 + SS_TASK_ROWS : c->n;
        for (int i = 0; i < c->s->na; i++) {
            const agg_vtable_t* vt = c->s->aggs[i].vt;
            if (!vt) continue;
            size_t sz = vt->state_size;
            const char* v = c->vals[i] ? (const char*)c->vals[i] + (size_t)r0 * c->esz[i] : NULL;
            ray_valid_t valid = { .base = v, .type = c->s->aggs[i].type, .has_nulls = c->nulls[i] };
            vt->update_batch(c->ws[i] + (size_t)wid * (size_t)c->G * sz, sz, c->gid + r0, v, &valid,
                             r1 - r0, NULL);
        }
    }
}

/* The column `name` of a pushed table, a flat vector, or NULL. */
static ray_t* ss_col(ray_t* tbl, int64_t name) {
    ray_t* col = ray_table_col(tbl, name);
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || col->type <= 0 || RAY_IS_PARTED(col->type)) return NULL;
    return col;
}

int ray_stream_sink_push(ray_stream_sink_t* s, ray_t* tbl, ray_t** err) {
    *err = NULL;
    if (!tbl || tbl->type != RAY_TABLE) return 0;
    int64_t n = ray_table_nrows(tbl);
    const int nk = s->nk, na = s->na;
    ss_gid_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.nk = nk;
    for (int j = 0; j < nk; j++) {
        ss_key_t* key = &s->keys[j];
        ray_t* col = ss_col(tbl, key->name);
        if (!col || col->len != n || !(ss_key_type_ok(col->type) || col->type == RAY_STR)) return 0;
        if (key->type && key->type != col->type) return 0;
        key->type = col->type;
        c.kc[j] = (ss_col_t){ .data = n > 0 ? ray_data(col) : NULL, .type = col->type, .attrs = col->attrs };
        if (col->type == RAY_STR) { c.kc[j].pool = ss_str_pool(col); c.has_str = true; }
        if (col->type == RAY_SYM && !ss_sym_space(&key->sp, col, &c.kc[j].lut)) return 0;
    }
    ray_t* cdv[RAY_STREAM_MAX_AGGS] = {0};   /* each count distinct's values, owned when translated */
    bool cdown[RAY_STREAM_MAX_AGGS] = {0};
    ss_upd_ctx_t u;
    memset(&u, 0, sizeof(u));
    u.s = s;
    bool any_cd = false, any_vt = false;
    int rc = 0;
    ray_pool_t* pool = NULL;
    uint32_t W = 1;
    bool par = false;
    for (int i = 0; i < na; i++) {
        ss_agg_t* a = &s->aggs[i];
        ray_t* col = ss_col(tbl, a->name);
        if (!col || col->len != n) goto out;
        if (a->type && a->type != col->type) goto out;
        if (!a->type) {
            if (a->op == RAY_STREAM_CD) {
                if (!ss_key_type_ok(col->type)) goto out;
                a->cd = ray_cd_stream_open(col->type, s->budget);
                if (!a->cd) goto out;
            } else {
                /* floats: the merge order would change the sums; min/max
                 * would pick between the zeros by order */
                if (col->type == RAY_F64 || col->type == RAY_F32) goto out;
                const agg_vtable_t* vt = agg_resolve(a->op, col->type);
                if (!vt || vt->kind != ACC_STREAMING || !vt->finalize_value) goto out;
                if (a->op != OP_COUNT && col->type == RAY_SYM) goto out;
                a->vt = vt;
                if (s->cap_g) {   /* states for the groups an earlier push made */
                    a->st = (char*)ray_alloc_raw((size_t)s->cap_g * vt->state_size);
                    if (!a->st) { *err = ray_error("oom", NULL); rc = -1; goto out; }
                    for (int64_t g = 0; g < s->cap_g; g++) vt->init(a->st + (size_t)g * vt->state_size);
                }
            }
            a->type = col->type;
        }
        if (a->op == RAY_STREAM_CD) {
            any_cd = true;
            cdv[i] = col;
            if (col->type == RAY_SYM) {
                const int64_t* lut = NULL;
                if (!ss_sym_space(&a->sp, col, &lut)) goto out;
                if (lut && n > 0) {
                    ray_t* tv = ray_vec_new(RAY_I64, n);
                    if (!tv || RAY_IS_ERR(tv)) { *err = tv ? tv : ray_error("oom", NULL); rc = -1; goto out; }
                    tv->len = n;
                    int64_t* d = (int64_t*)ray_data(tv);
                    const void* src = ray_data(col);
                    for (int64_t r = 0; r < n; r++) d[r] = lut[read_col_i64(src, r, RAY_SYM, col->attrs)];
                    cdv[i] = tv;
                    cdown[i] = true;
                }
            }
        } else {
            any_vt = true;
            u.vals[i] = n > 0 && a->op != OP_COUNT ? ray_data(col) : NULL;
            u.esz[i] = ray_sym_elem_size(col->type, col->attrs);
            u.nulls[i] = ray_vec_may_have_nulls(col);
        }
    }
    if (n == 0) { rc = 1; goto out; }

    pool = ray_pool_get();
    W = pool ? ray_pool_total_workers(pool) : 1;
    c.n = n;
    c.ntask = (n + SS_TASK_ROWS - 1) / SS_TASK_ROWS;
    par = pool && c.ntask > 1 && ray_pool_par_dispatch_ok(pool, n, SS_TASK_ROWS);
    if (!par) W = 1;
    c.gid = (uint32_t*)ray_alloc_raw((size_t)n * sizeof(uint32_t));
    c.first = (int32_t*)ray_alloc_raw((size_t)n * sizeof(int32_t));
    c.nloc = (int64_t*)ray_alloc_raw((size_t)c.ntask * sizeof(int64_t));
    c.maps = (ss_lmap_t*)ray_calloc_raw((size_t)W * sizeof(ss_lmap_t));
    if (any_cd) c.gid64 = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
    bool ok = c.gid && c.first && c.nloc && c.maps && (!any_cd || c.gid64);
    for (uint32_t w = 0; ok && w < W; w++) {
        c.maps[w].lh = (uint64_t*)ray_alloc_raw((size_t)SS_TASK_ROWS * sizeof(uint64_t));
        c.maps[w].tcap = 1024;
        c.maps[w].tag = (uint32_t*)ray_alloc_raw((size_t)c.maps[w].tcap * sizeof(uint32_t));
        ok = c.maps[w].lh && c.maps[w].tag;
    }
    if (!ok) { *err = ray_error("oom", NULL); rc = -1; goto done; }
    if (par) ray_pool_dispatch_n(pool, ss_local_fn, &c, (uint32_t)c.ntask);
    else ss_local_fn(&c, 0, 0, c.ntask);
    if (atomic_load_explicit(&c.oom, memory_order_relaxed)) { *err = ray_error("oom", NULL); rc = -1; goto done; }
    if (ray_interrupted() || (pool && pool_cancelled(pool))) { *err = ray_error("cancel", "interrupted"); rc = -1; goto done; }
    /* the tasks' tuples, in the order of their first rows, into the map */
    {
        int64_t k[RAY_STREAM_MAX_KEYS];
        for (int64_t t = 0; t < c.ntask; t++) {
            int64_t r0 = t * SS_TASK_ROWS;
            int32_t* fr = c.first + r0;
            for (int64_t l = 0; l < c.nloc[t]; l++) {
                int64_t r = r0 + fr[l];
                for (int j = 0; j < nk; j++) k[j] = ss_cell(&c.kc[j], r);
                int64_t g = ss_group(s, &c, r, k, ss_hash(k, nk));
                if (g == -2) { rc = 0; goto done; }
                if (g < 0) { *err = ray_error("oom", NULL); rc = -1; goto done; }
                fr[l] = (int32_t)g;
            }
        }
    }
    if (par) ray_pool_dispatch_n(pool, ss_remap_fn, &c, (uint32_t)c.ntask);
    else ss_remap_fn(&c, 0, 0, c.ntask);
    if (ray_interrupted() || (pool && pool_cancelled(pool))) { *err = ray_error("cancel", "interrupted"); rc = -1; goto done; }

    if (any_vt) {
        u.n = n;
        u.ntask = c.ntask;
        u.G = s->G;
        u.gid = c.gid;
        for (int i = 0; i < na; i++) {
            const agg_vtable_t* vt = s->aggs[i].vt;
            if (!vt) continue;
            size_t sz = vt->state_size;
            size_t cnt = (size_t)W * (size_t)s->G;
            u.ws[i] = (char*)ray_alloc_raw(cnt * sz);
            if (!u.ws[i]) { *err = ray_error("oom", NULL); rc = -1; goto done; }
            for (size_t q = 0; q < cnt; q++) vt->init(u.ws[i] + q * sz);
        }
        if (par) ray_pool_dispatch_n(pool, ss_update_fn, &u, (uint32_t)c.ntask);
        else ss_update_fn(&u, 0, 0, c.ntask);
        if (ray_interrupted() || (pool && pool_cancelled(pool))) { *err = ray_error("cancel", "interrupted"); rc = -1; goto done; }
        for (int i = 0; i < na; i++) {
            ss_agg_t* a = &s->aggs[i];
            if (!a->vt) continue;
            size_t sz = a->vt->state_size;
            for (uint32_t w = 0; w < W; w++) {
                const char* ws = u.ws[i] + (size_t)w * (size_t)s->G * sz;
                for (int64_t g = 0; g < s->G; g++) a->vt->merge(a->st + (size_t)g * sz, ws + (size_t)g * sz, NULL);
            }
        }
    }
    for (int i = 0; i < na; i++) {
        ss_agg_t* a = &s->aggs[i];
        if (a->op != RAY_STREAM_CD) continue;
        ray_t* e = ray_cd_stream_push(a->cd, c.gid64, s->G, cdv[i]);
        if (e) { *err = e; rc = -1; goto done; }
    }
    rc = 1;
done:
    for (int i = 0; i < na; i++) ray_free_raw(u.ws[i]);
    if (c.maps) for (uint32_t w = 0; w < W; w++) { ray_free_raw(c.maps[w].lh); ray_free_raw(c.maps[w].tag); }
    ray_free_raw(c.maps);
    ray_free_raw(c.nloc);
    ray_free_raw(c.first);
    ray_free_raw(c.gid);
    ray_free_raw(c.gid64);
out:
    for (int i = 0; i < na; i++) if (cdown[i]) ray_release(cdv[i]);
    return rc;
}

/* The key column j of the groups, of the pushed type: a SYM one in the
 * space its ids were kept in. */
static ray_t* ss_key_col(ray_stream_sink_t* s, int j) {
    ss_key_t* key = &s->keys[j];
    int64_t G = s->G;
    ray_t* v;
    if (key->type == RAY_STR) {
        v = key->strs;   /* the sink's, handed over */
        if (!v) return ray_error("type", "stream: no strings");
        key->strs = NULL;
        for (int64_t g = 0; g < G; g++)
            if (((const ray_str_t*)ray_data(v))[g].len == 0) ray_vec_set_null(v, g, true);
        return v;
    }
    if (key->type == RAY_SYM) {
        uint8_t w = key->sp.dom ? ray_sym_dict_width(ray_sym_domain_count(key->sp.dom)) : RAY_SYM_W64;
        v = ray_sym_vec_new(w, G);
        if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
        if (key->sp.dom && v->sym_domain != key->sp.dom) {
            ray_sym_domain_retain(key->sp.dom);
            ray_sym_domain_release(v->sym_domain);
            v->sym_domain = key->sp.dom;
        }
    } else {
        v = ray_vec_new(key->type, G);
        if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    }
    v->len = G;
    void* d = ray_data(v);
    for (int64_t g = 0; g < G; g++) {
        int64_t x = s->kv[g * s->nk + j];
        switch (key->type) {
        case RAY_SYM:
            ray_write_sym(d, g, (uint64_t)x, RAY_SYM, v->attrs);
            if (x == 0) ray_vec_set_null(v, g, true);
            break;
        case RAY_BOOL: case RAY_U8: ((uint8_t*)d)[g] = (uint8_t)x; break;
        case RAY_I16:
            ((int16_t*)d)[g] = (int16_t)x;
            if (x == NULL_I16) ray_vec_set_null(v, g, true);
            break;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            ((int32_t*)d)[g] = (int32_t)x;
            if (x == NULL_I32) ray_vec_set_null(v, g, true);
            break;
        default:
            ((int64_t*)d)[g] = x;
            if (x == NULL_I64) ray_vec_set_null(v, g, true);
            break;
        }
    }
    return v;
}

ray_t* ray_stream_sink_finish(ray_stream_sink_t* s, const int64_t* out_names) {
    int64_t G = s->G;
    ray_t* tbl = ray_table_new(s->nk + s->na);
    if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : ray_error("oom", NULL);
    for (int j = 0; j < s->nk; j++) {
        ray_t* v = ss_key_col(s, j);
        if (!v || RAY_IS_ERR(v)) { ray_release(tbl); return v; }
        tbl = ray_table_add_col(tbl, out_names[j], v);
        ray_release(v);
        if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : ray_error("oom", NULL);
    }
    for (int i = 0; i < s->na; i++) {
        ss_agg_t* a = &s->aggs[i];
        ray_t* v;
        if (a->op == RAY_STREAM_CD) {
            v = a->cd ? ray_cd_stream_finish(a->cd, G) : ray_error("type", "count distinct: no values");
        } else {
            v = ray_vec_new(a->vt->out_type, G);
            if (v && !RAY_IS_ERR(v)) {
                v->len = G;
                uint8_t esz = ray_sym_elem_size(a->vt->out_type, v->attrs);
                char* d = (char*)ray_data(v);
                size_t sz = a->vt->state_size;
                for (int64_t g = 0; g < G; g++)
                    if (a->vt->finalize_value(a->st + (size_t)g * sz, d + (size_t)g * esz))
                        ray_vec_set_null(v, g, true);
            }
        }
        if (!v || RAY_IS_ERR(v)) { ray_release(tbl); return v ? v : ray_error("oom", NULL); }
        tbl = ray_table_add_col(tbl, out_names[s->nk + i], v);
        ray_release(v);
        if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : ray_error("oom", NULL);
    }
    return tbl;
}
