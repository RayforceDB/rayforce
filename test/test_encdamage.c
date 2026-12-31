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

/* #3507: a compressed column damaged inside a vector's payload (its
 * position inside the chunk valid) answers `corrupt` or wrong values on
 * every read -- the vector decode, a filter scan's view, point reads, the
 * widened decode, STR cells, the materialization -- and never ends the
 * process.  The columns cover every encoding; the damages are the ones the
 * issue names, then random bytes in descriptors, payload headers and
 * payloads.  The descriptor's payload_off / payload_bytes are left alone:
 * a payload placed outside its chunk is #3504. */

#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include <rayforce.h>
#include "core/pool.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "table/sym.h"
#include "store/col.h"
#include "store/encfmt.h"
#include "store/enc.h"
#include "store/enccol.h"
#include "store/enceval.h"
#include "store/encw.h"
#include "vec/str.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ED_TMP "/tmp/rayforce_encdamage"
#define ED_ROWS 2100                   /* two full vectors and a 52-row one */

static void ed_setup(void) {
    ray_heap_init(); (void)ray_sym_init(); (void)ray_test_mkdir_p(ray_test_tmp(ED_TMP));
    for (int i = 0; i < 256; i++) { char b[8]; int n = snprintf(b, sizeof b, "s%d", i); (void)ray_sym_intern(b, (size_t)n); }
}
static void ed_teardown(void) {
    ray_encw_test_force(-1); ray_encw_test_force_float(-1); ray_encw_test_force_str(-1);
    ray_test_hooks_off(); ray_sym_destroy(); ray_heap_destroy(); (void)ray_test_rm_rf(ray_test_tmp(ED_TMP));
}

static uint64_t g_ed_seed = 0x3507;
static uint64_t ed_rng(void) { uint64_t x = g_ed_seed; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return g_ed_seed = x; }

/* ---- the columns: one per encoding (and shape), forced where selection
 * would pick another ---- */
typedef enum {
    C_I64_FOR, C_I64_FOR_NULLS, C_I64_DELTA, C_I64_RLE_FEW, C_I64_RLE_MANY, C_I64_RLE_NULLS,
    C_I64_DICT, C_I64_DICT_NULLS, C_I64_CONST, C_I64_RAW, C_I32_FOR, C_I16_RLE, C_I16_DELTA, C_U8_FOR,
    C_SYM_RLE, C_SYM_FOR, C_TS_DELTA,
    C_F64_RAW, C_F64_CONST, C_F64_RLE, C_F64_DICT, C_F64_DICT_RLE, C_F64_ALP, C_F64_ALP_NULLS,
    C_F64_ALPRD, C_F64_TRAILER, C_F32_ALP, C_F32_ALPRD,
    C_STR_RAW, C_STR_CONST, C_STR_DICT, C_STR_FSST, C_STR_NULLS,
    C_N
} ed_col_id;

typedef struct { const char* name; int8_t type; int force, force_float, force_str; uint8_t enc0; } ed_col_t;
static const ed_col_t g_cols[C_N] = {
    [C_I64_FOR]        = { "i64 FOR_BP",        RAY_I64,  RAY_ENC_FOR_BP,  -1, -1, RAY_ENC_FOR_BP },
    [C_I64_FOR_NULLS]  = { "i64 FOR_BP nulls",  RAY_I64,  RAY_ENC_FOR_BP,  -1, -1, RAY_ENC_FOR_BP },
    [C_I64_DELTA]      = { "i64 DELTA_BP",      RAY_I64,  RAY_ENC_DELTA_BP,-1, -1, RAY_ENC_DELTA_BP },
    [C_I64_RLE_FEW]    = { "i64 RLE few runs",  RAY_I64,  RAY_ENC_RLE,     -1, -1, RAY_ENC_RLE },
    [C_I64_RLE_MANY]   = { "i64 RLE many runs", RAY_I64,  RAY_ENC_RLE,     -1, -1, RAY_ENC_RLE },
    [C_I64_RLE_NULLS]  = { "i64 RLE nulls",     RAY_I64,  RAY_ENC_RLE,     -1, -1, RAY_ENC_RLE },
    [C_I64_DICT]       = { "i64 DICT",          RAY_I64,  RAY_ENC_DICT,    -1, -1, RAY_ENC_DICT },
    [C_I64_DICT_NULLS] = { "i64 DICT nulls",    RAY_I64,  RAY_ENC_DICT,    -1, -1, RAY_ENC_DICT },
    [C_I64_CONST]      = { "i64 CONST",         RAY_I64,  RAY_ENC_CONST,   -1, -1, RAY_ENC_CONST },
    [C_I64_RAW]        = { "i64 RAW",           RAY_I64,  RAY_ENC_RAW,     -1, -1, RAY_ENC_RAW },
    [C_I32_FOR]        = { "i32 FOR_BP",        RAY_I32,  RAY_ENC_FOR_BP,  -1, -1, RAY_ENC_FOR_BP },
    [C_I16_RLE]        = { "i16 RLE",           RAY_I16,  RAY_ENC_RLE,     -1, -1, RAY_ENC_RLE },
    [C_I16_DELTA]      = { "i16 DELTA_BP",      RAY_I16,  RAY_ENC_DELTA_BP,-1, -1, RAY_ENC_DELTA_BP },
    [C_U8_FOR]         = { "u8 FOR_BP",         RAY_U8,   RAY_ENC_FOR_BP,  -1, -1, RAY_ENC_FOR_BP },
    [C_SYM_RLE]        = { "sym RLE",           RAY_SYM,  RAY_ENC_RLE,     -1, -1, RAY_ENC_RLE },
    [C_SYM_FOR]        = { "sym FOR_BP",        RAY_SYM,  RAY_ENC_FOR_BP,  -1, -1, RAY_ENC_FOR_BP },
    [C_TS_DELTA]       = { "timestamp DELTA_BP",RAY_TIMESTAMP, RAY_ENC_DELTA_BP, -1, -1, RAY_ENC_DELTA_BP },
    [C_F64_RAW]        = { "f64 RAW",           RAY_F64,  -1, RAY_ENC_RAW,     -1, RAY_ENC_RAW },
    [C_F64_CONST]      = { "f64 CONST",         RAY_F64,  -1, RAY_ENC_CONST,   -1, RAY_ENC_CONST },
    [C_F64_RLE]        = { "f64 RLE",           RAY_F64,  -1, RAY_ENC_RLE,     -1, RAY_ENC_RLE },
    [C_F64_DICT]       = { "f64 DICT",          RAY_F64,  -1, RAY_ENC_DICT,    -1, RAY_ENC_DICT },
    [C_F64_DICT_RLE]   = { "f64 DICT RLE codes",RAY_F64,  -1, RAY_ENC_DICT,    -1, RAY_ENC_DICT },
    [C_F64_ALP]        = { "f64 ALP",           RAY_F64,  -1, RAY_ENC_ALP,     -1, RAY_ENC_ALP },
    [C_F64_ALP_NULLS]  = { "f64 ALP nulls",     RAY_F64,  -1, RAY_ENC_ALP,     -1, RAY_ENC_ALP },
    [C_F64_ALPRD]      = { "f64 ALP_RD",        RAY_F64,  -1, RAY_ENC_ALP_RD,  -1, RAY_ENC_ALP_RD },
    [C_F64_TRAILER]    = { "f64 trailer",       RAY_F64,  -1, RAY_ENC_ALP,     -1, RAY_ENC_ALP },
    [C_F32_ALP]        = { "f32 ALP",           RAY_F32,  -1, RAY_ENC_ALP,     -1, RAY_ENC_ALP },
    [C_F32_ALPRD]      = { "f32 ALP_RD",        RAY_F32,  -1, RAY_ENC_ALP_RD,  -1, RAY_ENC_ALP_RD },
    [C_STR_RAW]        = { "str RAW",           RAY_STR,  -1, -1, RAY_ENC_RAW,      RAY_ENC_RAW },
    [C_STR_CONST]      = { "str CONST",         RAY_STR,  -1, -1, RAY_ENC_CONST,    RAY_ENC_CONST },
    [C_STR_DICT]       = { "str STR_DICT",      RAY_STR,  -1, -1, RAY_ENC_STR_DICT, RAY_ENC_STR_DICT },
    [C_STR_FSST]       = { "str FSST",          RAY_STR,  -1, -1, RAY_ENC_FSST,     RAY_ENC_FSST },
    [C_STR_NULLS]      = { "str STR_DICT nulls",RAY_STR,  -1, -1, RAY_ENC_STR_DICT, RAY_ENC_STR_DICT },
};

static ray_t* ed_values(ed_col_id id) {
    const ed_col_t* c = &g_cols[id];
    const int64_t n = ED_ROWS;
    if (c->type == RAY_STR) {
        ray_t* v = ray_vec_new(RAY_STR, n);
        char buf[96];
        for (int64_t i = 0; i < n; i++) {
            int len;
            if (id == C_STR_CONST) len = snprintf(buf, sizeof buf, "one constant string, pooled");
            else if (id == C_STR_NULLS && i % 5 == 0) len = 0;
            else if (id == C_STR_DICT || id == C_STR_NULLS)
                len = snprintf(buf, sizeof buf, "%s entry %llu", i % 3 ? "long dictionary" : "d", (unsigned long long)(ed_rng() % 37));
            else
                len = snprintf(buf, sizeof buf, "http://example.com/path/%llu?q=%llu", (unsigned long long)(ed_rng() % 1000),
                               (unsigned long long)(i % 3 ? ed_rng() % 100 : 7));
            v = ray_str_vec_append(v, buf, (size_t)len);
        }
        if (id == C_STR_NULLS) v->attrs |= RAY_ATTR_HAS_NULLS;
        return v;
    }
    ray_t* v = c->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W16, n) : ray_vec_new(c->type, n);
    v->len = n;
    uint8_t* d = ray_data(v);
    bool nulls = false;
    for (int64_t i = 0; i < n; i++) {
        int64_t x; double f = 0;
        switch (id) {
        case C_I64_FOR: case C_I32_FOR: case C_U8_FOR: case C_SYM_FOR: x = (int64_t)(ed_rng() % 200) + 1; break;
        case C_I64_FOR_NULLS: x = (int64_t)(ed_rng() % 5000); break;
        case C_I64_DELTA: case C_I16_DELTA: case C_TS_DELTA: x = i * 3 + (int64_t)(ed_rng() % 3); break;
        case C_I64_RLE_FEW: case C_I64_RLE_NULLS: case C_I16_RLE: case C_SYM_RLE: x = (i / 300) * 7 + 1; break;
        case C_I64_RLE_MANY: x = (i / 3) % 50; break;
        case C_I64_DICT: case C_I64_DICT_NULLS: x = (int64_t)(ed_rng() % 6) * 1000003; break;
        case C_I64_CONST: x = 424242; break;
        case C_I64_RAW: x = (int64_t)(ed_rng() >> 1); break;
        case C_F64_RAW: case C_F64_ALPRD: case C_F32_ALPRD: x = 0; f = (double)(ed_rng() >> 11) / 9007199254740992.0 + 1.0; break;
        case C_F64_CONST: x = 0; f = 2.5; break;
        case C_F64_RLE: x = 0; f = (double)(i / 200) * 0.5; break;
        case C_F64_DICT: x = 0; f = (double)(ed_rng() % 5) * 1.25 + 0.1; break;
        case C_F64_DICT_RLE: x = 0; f = (double)((i / 128) % 5) * 1.25 + 0.1; break;
        case C_F64_ALP: case C_F64_ALP_NULLS: case C_F32_ALP: case C_F64_TRAILER:
            x = 0; f = (double)(int64_t)(ed_rng() % 100000) / 100.0;
            if (i % 97 == 5) f = 1.0 / 3.0;                               /* an exception */
            break;
        default: x = 0; break;
        }
        bool null = (id == C_I64_FOR_NULLS || id == C_I64_RLE_NULLS || id == C_I64_DICT_NULLS || id == C_F64_ALP_NULLS) && i % 11 == 3;
        nulls |= null;
        switch (c->type) {
        case RAY_U8:   d[i] = (uint8_t)x; break;
        case RAY_I16:  { int16_t y = null ? NULL_I16 : (int16_t)x; memcpy(d + i * 2, &y, 2); break; }
        case RAY_I32:  { int32_t y = null ? NULL_I32 : (int32_t)x; memcpy(d + i * 4, &y, 4); break; }
        case RAY_I64: case RAY_TIMESTAMP: { int64_t y = null ? NULL_I64 : x; memcpy(d + i * 8, &y, 8); break; }
        case RAY_SYM:  ray_write_sym(d, i, (int64_t)(x % 250) + 1, RAY_SYM, v->attrs); break;
        case RAY_F32:  { float y = null ? NULL_F32 : (float)f; memcpy(d + i * 4, &y, 4); break; }
        default: {
            double y = null ? NULL_F64 : f;
            uint64_t b; memcpy(&b, &y, 8);
            if (id == C_F64_TRAILER && i % 13 == 2) b = 0x7FF8000000000000ull | (uint64_t)(i + 1);   /* a NaN payload */
            memcpy(d + i * 8, &b, 8);
            break;
        }
        }
    }
    if (nulls) v->attrs |= RAY_ATTR_HAS_NULLS;
    return v;
}

typedef struct {
    char     path[256];
    uint8_t* bytes;          /* the pristine file */
    size_t   size;
    uint64_t chunk;          /* chunk 0's offset: its descriptors */
    int      nvec;
} ed_file_t;

static ed_file_t g_files[C_N];
static uint8_t* g_dmg;                   /* the damaged copy */
static size_t   g_dmg_cap;

static void ed_files_free(void) {
    for (int i = 0; i < C_N; i++) { free(g_files[i].bytes); g_files[i].bytes = NULL; }
    free(g_dmg); g_dmg = NULL; g_dmg_cap = 0;
}

static bool ed_write(const char* path, const uint8_t* b, size_t n) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(b, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

static ray_t* ed_save(ed_col_id id, ray_t** vout) {
    const ed_col_t* c = &g_cols[id];
    ed_file_t* f = &g_files[id];
    snprintf(f->path, sizeof f->path, "%s/c%d", ray_test_tmp(ED_TMP), (int)id);
    g_ed_seed = 0x3507 + (uint64_t)id * 77;
    ray_t* v = ed_values(id);
    ray_encw_test_force(c->force); ray_encw_test_force_float(c->force_float); ray_encw_test_force_str(c->force_str);
    ray_err_t rc = ray_col_save_gen(v, f->path, 2);
    ray_encw_test_force(-1); ray_encw_test_force_float(-1); ray_encw_test_force_str(-1);
    if (rc != RAY_OK) { ray_release(v); return ray_error("fail", "%s: save %d", c->name, (int)rc); }
    FILE* fp = fopen(f->path, "rb");
    if (!fp) { ray_release(v); return ray_error("fail", "%s: reopen", c->name); }
    fseek(fp, 0, SEEK_END); f->size = (size_t)ftell(fp); fseek(fp, 0, SEEK_SET);
    free(f->bytes);
    f->bytes = malloc(f->size);
    bool ok = f->bytes && fread(f->bytes, 1, f->size, fp) == f->size;
    fclose(fp);
    if (!ok) { ray_release(v); return ray_error("fail", "%s: read", c->name); }
    ray_enc_dirent_t de; memcpy(&de, f->bytes + RAY_ENC_DIR_OFF, sizeof de);
    f->chunk = de.offset;
    f->nvec = (int)ray_enc_nvecs(ED_ROWS);
    if (vout) *vout = v; else ray_release(v);
    return NULL;
}

static ray_enc_desc_t ed_desc(const ed_file_t* f, int j) {
    ray_enc_desc_t d; memcpy(&d, f->bytes + f->chunk + (size_t)j * sizeof d, sizeof d); return d;
}
/* File offset of vector j's body (past its bitmap). */
static uint64_t ed_body(const ed_file_t* f, ed_col_id id, int j) {
    ray_enc_desc_t d = ed_desc(f, j);
    uint64_t o = f->chunk + d.payload_off;
    if (d.n_nulls && ray_enc_has_bitmap(g_cols[id].type)) o += 128;
    return o;
}

/* ---- every read of a column file: errors other than `corrupt` fail,
 * and the views' contracts (codes below dict_n, run ends rising to n)
 * hold for every view served ---- */
typedef struct { int corrupt; char bad[200]; } ed_res_t;

static void ed_note(ed_res_t* r, ray_t* err, const char* where) {
    if (!err) return;
    if (RAY_IS_ERR(err) && strcmp(ray_err_code(err), "corrupt") == 0) r->corrupt++;
    else if (!r->bad[0])
        snprintf(r->bad, sizeof r->bad, "%s: %.16s %.120s", where, RAY_IS_ERR(err) ? ray_err_code(err) : "?",
                 ray_error_msg() ? ray_error_msg() : "");
    if (RAY_IS_ERR(err)) ray_error_free(err);
}

static void ed_view(ed_res_t* r, ray_enccol_t* e, int64_t vec) {
    static ray_enc_vview_t v;
    static uint8_t bits[RAY_ENC_VEC];
    ray_t* err = NULL;
    int k = ray_enccol_vview(e, vec, &v, &err);
    if (k < 0) { ed_note(r, err, "vview"); return; }
    if (k == 0) return;
    /* a view's codes are below 2 x dict_n (its header's bound, no row
     * checked), where the padded tables end: each read there, so ASan sees
     * a code past them */
    if ((v.enc == RAY_ENC_DICT || v.enc == RAY_ENC_STR_DICT)) {
        const ray_enc_sdict_t* sd = NULL;
        if (v.enc == RAY_ENC_STR_DICT) {
            ray_t* serr = ray_enccol_strdict(e, &sd);
            if (serr) { ed_note(r, serr, "strdict"); return; }
        }
        uint64_t acc = 0;
        for (int i = 0; i < v.n; i++) {
            if (v.codes[i] >= 2 * (uint64_t)v.dict_n) {
                snprintf(r->bad, sizeof r->bad, "vview: code %u of 2 x %u", v.codes[i], v.dict_n);
                return;
            }
            if (sd) { const char* sp; uint32_t sl; ray_enc_sdict_entry(sd, v.codes[i], &sp, &sl); acc += sl + (uint8_t)(sl ? sp[sl - 1] : 0); }
            else acc += v.dict[v.codes[i]];
        }
        static _Atomic(uint64_t) sink;
        atomic_fetch_xor_explicit(&sink, acc, memory_order_relaxed);
    }
    if (v.enc == RAY_ENC_RLE || v.enc == RAY_ENC_CONST) {
        if (v.n_runs < 1 || v.n_runs > (uint32_t)v.n || v.run_ends.h[v.n_runs - 1] != v.n) {
            snprintf(r->bad, sizeof r->bad, "vview: %u runs ending at %u of %d", v.n_runs, v.n_runs ? v.run_ends.h[v.n_runs - 1] : 0, v.n);
            return;
        }
        for (uint32_t i = 1; i < v.n_runs; i++)
            if (v.run_ends.h[i] <= v.run_ends.h[i - 1]) { snprintf(r->bad, sizeof r->bad, "vview: run ends fall"); return; }
    }
    if (v.enc == RAY_ENC_STR_DICT) return;
    if (v.k.is_float) (void)ray_enc_eval_cmp_f64(&v, OP_LT, 1.5, 0, bits);
    else {
        (void)ray_enc_eval_cmp(&v, OP_GE, 3, 0, bits);
        const int64_t set[3] = { 0, 1, 1000003 };
        (void)ray_enc_eval_in(&v, set, 3, 0, bits);
    }
}

/* ---- views by several workers at once: every task views every vector of
 * one open column, so the workers check (and mark, vec_ok) the same
 * vectors together.  Each view is held to ed_view's contracts. ---- */
typedef struct { ray_enccol_t* e; _Atomic(int) corrupt, bad; char msg[160]; } ed_par_t;

static void ed_par_task(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    ed_par_t* p = ctx;
    (void)worker_id;
    for (int64_t t = start; t < end; t++)
        for (int64_t vec = 0; vec < ray_enc_nvecs(p->e->len); vec++) {
            ray_enc_vview_t v;                              /* a scan task's: on its stack */
            ray_t* err = NULL;
            const char* bad = NULL;
            int k = ray_enccol_vview(p->e, vec, &v, &err);
            if (k < 0) {
                if (err && RAY_IS_ERR(err) && strcmp(ray_err_code(err), "corrupt") == 0) atomic_fetch_add(&p->corrupt, 1);
                else bad = "an error other than corrupt";
                if (err && RAY_IS_ERR(err)) ray_error_free(err);
            } else if (k && (v.enc == RAY_ENC_RLE || v.enc == RAY_ENC_CONST)) {
                bool ok = v.n_runs >= 1 && v.n_runs <= (uint32_t)v.n && v.run_ends.h[v.n_runs - 1] == v.n;
                for (uint32_t i = 1; ok && i < v.n_runs; i++) ok = v.run_ends.h[i] > v.run_ends.h[i - 1];
                if (!ok) bad = "run ends that do not rise to n";
            } else if (k && (v.enc == RAY_ENC_DICT || v.enc == RAY_ENC_STR_DICT)) {
                for (int i = 0; i < v.n && !bad; i++) if (v.codes[i] >= 2 * (uint64_t)v.dict_n) bad = "a code past the padded dictionary";
            }
            if (bad && atomic_fetch_add(&p->bad, 1) == 0)
                snprintf(p->msg, sizeof p->msg, "worker vview, vector %lld: %s", (long long)vec, bad);
        }
}

static void ed_par(ed_res_t* r, ray_enccol_t* e) {
    enum { TASKS = 8 };
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, TASKS, 0)) return;   /* no worker: the serial reads only */
    static ed_par_t p;
    p.e = e; atomic_store(&p.corrupt, 0); atomic_store(&p.bad, 0); p.msg[0] = 0;
    ray_pool_dispatch_n(pool, ed_par_task, &p, TASKS);
    r->corrupt += atomic_load(&p.corrupt);
    if (atomic_load(&p.bad) && !r->bad[0]) snprintf(r->bad, sizeof r->bad, "%s", p.msg);
}

static ed_res_t ed_probe(const char* path) {
    ed_res_t r = { 0, "" };
    ray_t* col = ray_col_mmap(path);
    if (!col || RAY_IS_ERR(col)) { ed_note(&r, col ? col : ray_error("null", NULL), "open"); return r; }
    ray_enccol_t* e = ray_enccol_of(col);
    const int8_t t = e->type;
    const bool str = t == RAY_STR, fl = t == RAY_F32 || t == RAY_F64;
    static _Alignas(64) uint8_t out[RAY_ENC_VEC * 16 + 64];
    const ray_enc_desc_t* descs = ray_enccol_descs(e, 0);
    ed_par(&r, e);                      /* first: workers check the vectors together */
    for (int64_t it = 0; it < 2 * ray_enc_nvecs(e->len); it++) {
        const int64_t vec = it >> 1;    /* each vector through every entry twice: checked, then by its bit or checked again */
        const int vn = ray_enc_vec_len(e->len, vec);
        const int64_t vs = vec * RAY_ENC_VEC;
        char* pool = NULL;
        bool decode = true;
        if (str) {
            uint64_t pb = 0;
            ray_t* err = ray_enccol_vec_pool_bytes(e, vec, &pb);
            if (err) { ed_note(&r, err, "pool bytes"); decode = false; }
            else if (pb > ((uint64_t)64 << 20)) decode = false;      /* no sane vector pools 64 MB: corrupt elsewhere */
            else pool = malloc((size_t)pb + 64);
        }
        if (decode) ed_note(&r, ray_enccol_decode_vec(e, vec, out, pool, 0), "decode");
        free(pool);
        ed_view(&r, e, vec);
        ed_view(&r, e, vec);            /* read again: a vector checked once (vec_ok) or declined again */
        if (str) {
            static const int rows[] = { 0, 1, 511, 1023 };
            for (size_t q = 0; q < sizeof rows / sizeof rows[0]; q++) {
                if (rows[q] >= vn) continue;
                uint8_t stack[64];
                ray_enc_cellbuf_t b = { .p = stack, .cap = sizeof stack, .heap = false };
                const char* p; uint32_t len;
                ed_note(&r, ray_enccol_str_cell(e, vs + rows[q], &b, &p, &len), "str cell");
                if (b.heap) ray_free_raw(b.p);
                bool eq;
                ed_note(&r, ray_enccol_str_cell_eq(e, vs + rows[q], "d entry 1", 9, &eq), "str cell eq");
            }
        } else if (!fl && t != RAY_GUID) {
            int64_t rows[16], vals[16]; uint8_t nul[16];
            int nr = 0;
            for (int q = 0; q < 16 && q * 64 < vn; q++) rows[nr++] = vs + q * 64;
            for (int q = 0; q < nr; q++) {
                int64_t x; ray_t* err = NULL;
                if (ray_enccol_point_i64(e, rows[q], &x, &err) < 0) ed_note(&r, err, "point");
            }
            ray_t* err = NULL;
            if (ray_enccol_points_i64(e, rows, nr, 0, vals, &err) < 0) ed_note(&r, err, "points");
            err = NULL;
            if (ray_enccol_gather_points(e, rows, nr, 0, vals, nul, &err) < 0) ed_note(&r, err, "gather points");
            if (descs && ray_enccol_esz(e) < 8 && t != RAY_SYM) {
                uint64_t produced;
                (void)ray_enccol_decode_wide(e, 0, (int)vec, &descs[vec], RAY_I64, out, &produced);
                (void)ray_enccol_decode_wide(e, 0, (int)vec, &descs[vec], RAY_F64, out, &produced);
            }
        }
    }
    ed_par(&r, e);                      /* and after: workers read the vectors the serial reads checked */
    ray_t* m = ray_enccol_materialize(col);
    if (m && RAY_IS_ERR(m)) ed_note(&r, m, "materialize");          /* borrowed when it succeeds */
    ray_release(col);
    return r;
}

/* The damaged copy of file f: bytes b[0, n) at offset off. */
static const char* ed_damaged(const ed_file_t* f, const uint64_t* offs, const uint8_t* vals, int n) {
    static char path[300];
    if (g_dmg_cap < f->size) { free(g_dmg); g_dmg = malloc(f->size); g_dmg_cap = g_dmg ? f->size : 0; }
    if (!g_dmg) return NULL;
    memcpy(g_dmg, f->bytes, f->size);
    for (int i = 0; i < n; i++) if (offs[i] < f->size) g_dmg[offs[i]] = vals[i];
    snprintf(path, sizeof path, "%s.dmg", f->path);
    return ed_write(path, g_dmg, f->size) ? path : NULL;
}

/* Damage `len` bytes at off with the little-endian x; the probe must give
 * no error but `corrupt`, and `corrupt` when must is set. */
static test_result_t ed_case(ed_col_id id, uint64_t off, uint64_t x, int len, bool must, const char* what) {
    const ed_file_t* f = &g_files[id];
    uint64_t offs[8]; uint8_t vals[8];
    for (int i = 0; i < len; i++) { offs[i] = off + (uint64_t)i; vals[i] = (uint8_t)(x >> (8 * i)); }
    const char* p = ed_damaged(f, offs, vals, len);
    TEST_ASSERT_FMT(p != NULL, "%s / %s: write", g_cols[id].name, what);
    ed_res_t r = ed_probe(p);
    TEST_ASSERT_FMT(!r.bad[0], "%s / %s: %s", g_cols[id].name, what, r.bad);
    TEST_ASSERT_FMT(!must || r.corrupt > 0, "%s / %s: no read answered corrupt", g_cols[id].name, what);
    PASS();
}

#define ED_CASE(id, off, x, len, must, what) do { \
        test_result_t r_ = ed_case((id), (off), (x), (len), (must), (what)); \
        if (r_.status != TEST_PASS) { ed_files_free(); return r_; } } while (0)

/* Save every column; each decodes to its values, in the encoding asked
 * for (vector 0). */
static test_result_t ed_save_all(void) {
    for (int id = 0; id < C_N; id++) {
        ray_t* v = NULL;
        ray_t* err = ed_save((ed_col_id)id, &v);
        if (err) { ed_files_free(); TEST_ASSERT_FMT(false, "%s", ray_error_msg() ? ray_error_msg() : "save"); }
        ray_enc_desc_t d = ed_desc(&g_files[id], 0);
        ray_t* col = ray_col_mmap(g_files[id].path);
        bool same = col && !RAY_IS_ERR(col);
        ray_t* m = same ? ray_enccol_materialize(col) : NULL;
        same = same && m && !RAY_IS_ERR(m) && m->len == v->len;
        if (same && v->type == RAY_STR) {
            const char* pa = v->str_pool ? (const char*)ray_data(v->str_pool) : NULL;
            const char* pb = m->str_pool ? (const char*)ray_data(m->str_pool) : NULL;
            for (int64_t i = 0; same && i < v->len; i++) {
                const ray_str_t* a = (const ray_str_t*)ray_data(v) + i;
                const ray_str_t* b = (const ray_str_t*)ray_data(m) + i;
                same = a->len == b->len && memcmp(ray_str_t_ptr(a, pa), ray_str_t_ptr(b, pb), a->len) == 0;
            }
        } else if (same) {
            same = memcmp(ray_data(v), ray_data(m), (size_t)v->len * ray_sym_elem_size(v->type, v->attrs)) == 0;
        }
        if (m && RAY_IS_ERR(m)) ray_error_free(m);
        if (col && !RAY_IS_ERR(col)) ray_release(col); else if (col) ray_error_free(col);
        ray_release(v);
        if (!same) { ed_files_free(); TEST_ASSERT_FMT(false, "%s: does not decode to its values", g_cols[id].name); }
        ed_res_t r = ed_probe(g_files[id].path);
        if (r.bad[0] || r.corrupt) { ed_files_free(); TEST_ASSERT_FMT(false, "%s: undamaged: %s", g_cols[id].name, r.bad); }
        if (d.encoding != g_cols[id].enc0) {
            ed_files_free();
            TEST_ASSERT_FMT(false, "%s: vector 0 encoding %u, want %u", g_cols[id].name, d.encoding, g_cols[id].enc0);
        }
    }
    if (ed_desc(&g_files[C_F64_TRAILER], 0).flags & RAY_ENC_DESC_TRAILER) PASS();
    ed_files_free();
    TEST_ASSERT_FMT(false, "f64 trailer: vector 0 has no trailer");
}

#define D_OFF(f, j, field) ((f)->chunk + (uint64_t)(j) * sizeof(ray_enc_desc_t) + offsetof(ray_enc_desc_t, field))

/* The descriptor's own fields: every other encoding code, widths 64, 65
 * and 255, n_nulls toggled, the trailer flag set on a float vector. */
static test_result_t test_damage_descriptor(void) {
    test_result_t s = ed_save_all();
    if (s.status != TEST_PASS) return s;
    char what[96];
    for (int id = 0; id < C_N; id++) {
        const ed_file_t* f = &g_files[id];
        for (int j = 0; j < f->nvec; j += f->nvec - 1) {              /* a full vector and the short one */
            ray_enc_desc_t d = ed_desc(f, j);
            for (int code = 0; code <= RAY_ENC_N_CODES; code++) {
                if (code == d.encoding) continue;
                snprintf(what, sizeof what, "vector %d encoding %u -> %d", j, d.encoding, code);
                ED_CASE((ed_col_id)id, D_OFF(f, j, encoding), (uint64_t)code, 1, code >= RAY_ENC_N_CODES, what);
            }
            ED_CASE((ed_col_id)id, D_OFF(f, j, encoding), 255, 1, true, "encoding 255");
            static const uint8_t widths[] = { 64, 65, 255 };
            for (size_t w = 0; w < sizeof widths; w++) {
                snprintf(what, sizeof what, "vector %d width %u", j, widths[w]);
                /* above T, or a width on an encoding that has none */
                bool must = widths[w] > 64 || d.encoding != RAY_ENC_FOR_BP || g_cols[id].type != RAY_I64;
                if (g_cols[id].type == RAY_GUID) must = false;
                if (d.encoding == RAY_ENC_DELTA_BP && g_cols[id].type == RAY_I64 && widths[w] == 64) must = false;
                ED_CASE((ed_col_id)id, D_OFF(f, j, width), widths[w], 1, must, what);
            }
            snprintf(what, sizeof what, "vector %d n_nulls %u toggled", j, d.n_nulls);
            ED_CASE((ed_col_id)id, D_OFF(f, j, n_nulls), d.n_nulls ? 0 : 5, 2, false, what);
            if (g_cols[id].type == RAY_F64 || g_cols[id].type == RAY_F32) {
                snprintf(what, sizeof what, "vector %d trailer flag", j);
                ED_CASE((ed_col_id)id, D_OFF(f, j, flags), d.flags | RAY_ENC_DESC_TRAILER, 2, false, what);
            }
        }
    }
    ed_files_free();
    PASS();
}

/* The bodies' own fields: RLE run counts and children, DICT / STR_DICT
 * codes, FSST lengths, ALP and ALP_RD headers and children, STR CONST's
 * length, an FSST vector relabelled. */
static test_result_t test_damage_body(void) {
    test_result_t s = ed_save_all();
    if (s.status != TEST_PASS) return s;
    char what[96];
    /* RLE: u32 runs, u32 0, values child, ends child */
    static const ed_col_id rle[] = { C_I64_RLE_FEW, C_I64_RLE_MANY, C_I64_RLE_NULLS, C_I16_RLE, C_SYM_RLE, C_F64_RLE };
    for (size_t i = 0; i < sizeof rle / sizeof rle[0]; i++) {
        const ed_file_t* f = &g_files[rle[i]];
        const uint64_t b = ed_body(f, rle[i], 0);
        ED_CASE(rle[i], b, 1025, 4, true, "run count 1025");
        ED_CASE(rle[i], b, 0xFFFFFFFFull, 4, true, "run count 2^32-1");
        ED_CASE(rle[i], b, 0, 4, true, "run count 0");
        uint32_t vbb; memcpy(&vbb, f->bytes + b + 12, 4);
        const uint64_t ends = b + 8 + 8 + vbb;
        const uint64_t child[2] = { b + 8, ends };
        for (int c = 0; c < 2; c++) {
            const char* nm = c ? "ends" : "values";
            for (int enc = 0; enc <= RAY_ENC_N_CODES; enc++) {
                snprintf(what, sizeof what, "%s child encoding %d", nm, enc);
                ED_CASE(rle[i], child[c], (uint64_t)enc, 1, false, what);
            }
            static const uint8_t widths[] = { 17, 33, 64, 65, 255 };
            for (size_t w = 0; w < sizeof widths; w++) {
                snprintf(what, sizeof what, "%s child width %u", nm, widths[w]);
                ED_CASE(rle[i], child[c] + 1, widths[w], 1, false, what);
            }
            static const uint32_t bbs[] = { 0, 8, 0x7FFFFFF8u, 0xFFFFFFFFu };
            for (size_t k = 0; k < sizeof bbs / sizeof bbs[0]; k++) {
                snprintf(what, sizeof what, "%s child body bytes %u", nm, bbs[k]);
                ED_CASE(rle[i], child[c] + 4, bbs[k], 4, false, what);
            }
            snprintf(what, sizeof what, "%s child FOR base", nm);
            ED_CASE(rle[i], child[c] + 8, 0xFFFF0123ull, 8, false, what);
            snprintf(what, sizeof what, "%s child first value", nm);
            ED_CASE(rle[i], child[c] + 8, 0xFFFF, 2, false, what);
        }
    }
    /* DICT and STR_DICT: the code child (header, base, packed codes) */
    static const ed_col_id dict[] = { C_I64_DICT, C_I64_DICT_NULLS, C_F64_DICT, C_F64_DICT_RLE, C_STR_DICT, C_STR_NULLS };
    for (size_t i = 0; i < sizeof dict / sizeof dict[0]; i++) {
        const ed_file_t* f = &g_files[dict[i]];
        for (int j = 0; j < f->nvec; j += f->nvec - 1) {
            const uint64_t b = ed_body(f, dict[i], j);
            for (int enc = 0; enc <= RAY_ENC_N_CODES; enc++) {
                snprintf(what, sizeof what, "vector %d code child encoding %d", j, enc);
                ED_CASE(dict[i], b, (uint64_t)enc, 1, false, what);
            }
            static const uint8_t widths[] = { 16, 31, 32, 33, 255 };
            for (size_t w = 0; w < sizeof widths; w++) {
                snprintf(what, sizeof what, "vector %d code width %u", j, widths[w]);
                ED_CASE(dict[i], b + 1, widths[w], 1, f->bytes[b] == RAY_ENC_FOR_BP, what);
            }
            ED_CASE(dict[i], b + 4, 0xFFFFFFFFull, 4, true, "code child body bytes 2^32-1");
            ED_CASE(dict[i], b + 8, 1000, 8, f->bytes[b] == RAY_ENC_FOR_BP, "code base past the dictionary");
            ED_CASE(dict[i], b + 8, 0xFFFFFFFFull, 4, f->bytes[b] == RAY_ENC_FOR_BP, "code base 2^32-1");
            ED_CASE(dict[i], b + 16, 0xFFFFFFFFFFFFFFFFull, 8, false, "packed codes all ones");
        }
    }
    /* FSST: the lengths child, the total */
    {
        const ed_file_t* f = &g_files[C_STR_FSST];
        const uint64_t b = ed_body(f, C_STR_FSST, 0);
        for (int enc = 0; enc <= RAY_ENC_N_CODES; enc++) {
            snprintf(what, sizeof what, "lengths child encoding %d", enc);
            ED_CASE(C_STR_FSST, b, (uint64_t)enc, 1, false, what);
        }
        ED_CASE(C_STR_FSST, b + 1, 33, 1, true, "lengths width 33");
        ED_CASE(C_STR_FSST, b + 4, 0xFFFFFFF8ull, 4, true, "lengths body bytes");
        ED_CASE(C_STR_FSST, b + 8, 0xFFFFFFFull, 8, false, "lengths base");
        ED_CASE(C_STR_FSST, b + 16, 0xFFFFFFFFFFFFFFFFull, 8, false, "packed lengths all ones");
        uint32_t lbb; memcpy(&lbb, f->bytes + b + 4, 4);
        ED_CASE(C_STR_FSST, b + 8 + lbb, 0xFFFFFFFFFFull, 8, true, "total past the body");
        static const uint8_t relabel[] = { RAY_ENC_RAW, RAY_ENC_CONST, RAY_ENC_STR_DICT };
        for (size_t k = 0; k < sizeof relabel; k++) {
            snprintf(what, sizeof what, "FSST relabelled %u", relabel[k]);
            ED_CASE(C_STR_FSST, D_OFF(f, 0, encoding), relabel[k], 1, relabel[k] == RAY_ENC_STR_DICT, what);
        }
    }
    /* ALP: e, f, the exception count and first position, the ints child */
    static const ed_col_id alp[] = { C_F64_ALP, C_F64_ALP_NULLS, C_F64_TRAILER, C_F32_ALP };
    for (size_t i = 0; i < sizeof alp / sizeof alp[0]; i++) {
        const ed_file_t* f = &g_files[alp[i]];
        const uint64_t b = ed_body(f, alp[i], 0);
        ED_CASE(alp[i], b, 19, 1, true, "ALP e 19");
        ED_CASE(alp[i], b, 255, 1, true, "ALP e 255");
        ED_CASE(alp[i], b + 1, 19, 1, true, "ALP f 19");
        ED_CASE(alp[i], b + 1, 255, 1, true, "ALP f 255");
        ED_CASE(alp[i], b + 2, 1025, 2, true, "ALP exceptions 1025");
        ED_CASE(alp[i], b + 2, 65535, 2, true, "ALP exceptions 65535");
        uint16_t ne; memcpy(&ne, f->bytes + b + 2, 2);
        uint32_t ibb; memcpy(&ibb, f->bytes + b + 8 + 4, 4);
        TEST_ASSERT_FMT(ne > 0, "%s: no exception", g_cols[alp[i]].name);
        ED_CASE(alp[i], b + 16 + ibb, 65535, 2, true, "ALP first exception at 65535");
        for (int enc = 0; enc <= RAY_ENC_N_CODES; enc++) {
            snprintf(what, sizeof what, "ALP ints child encoding %d", enc);
            ED_CASE(alp[i], b + 8, (uint64_t)enc, 1, false, what);
        }
        ED_CASE(alp[i], b + 9, 65, 1, true, "ALP ints width 65");
        ED_CASE(alp[i], b + 12, 0xFFFFFFF0ull, 4, true, "ALP ints body bytes");
        ED_CASE(alp[i], b + 16, 0x7FFFFFFFFFFFFFFFull, 8, false, "ALP ints base");
    }
    /* ALP_RD: rb, dn, the exception count, the left child */
    static const ed_col_id rd[] = { C_F64_ALPRD, C_F32_ALPRD };
    for (size_t i = 0; i < sizeof rd / sizeof rd[0]; i++) {
        const ed_file_t* f = &g_files[rd[i]];
        const uint64_t b = ed_body(f, rd[i], 0);
        ED_CASE(rd[i], b, 64, 1, true, "ALP_RD rb 64");
        ED_CASE(rd[i], b, 255, 1, true, "ALP_RD rb 255");
        ED_CASE(rd[i], b + 1, 9, 1, true, "ALP_RD dn 9");
        ED_CASE(rd[i], b + 1, 255, 1, true, "ALP_RD dn 255");
        ED_CASE(rd[i], b + 2, 1025, 2, true, "ALP_RD exceptions 1025");
        ED_CASE(rd[i], b + 2, 65535, 2, true, "ALP_RD exceptions 65535");
        const uint64_t lc = b + 8 + (uint64_t)ray_enc_pad8(2ull * f->bytes[b + 1]);
        for (int enc = 0; enc <= RAY_ENC_N_CODES; enc++) {
            snprintf(what, sizeof what, "ALP_RD left child encoding %d", enc);
            ED_CASE(rd[i], lc, (uint64_t)enc, 1, false, what);
        }
        ED_CASE(rd[i], lc + 1, 9, 1, true, "ALP_RD left width 9");
        ED_CASE(rd[i], lc + 4, 0xFFFFFFF0ull, 4, true, "ALP_RD left body bytes");
        ED_CASE(rd[i], lc + 8, 0xFFFFFFFFFFFFFFFFull, 8, false, "ALP_RD left codes");
    }
    /* STR CONST: the length */
    {
        const uint64_t b = ed_body(&g_files[C_STR_CONST], C_STR_CONST, 0);
        ED_CASE(C_STR_CONST, b, 0xFFFFFFFFull, 4, true, "STR CONST length 2^32-1");
        ED_CASE(C_STR_CONST, b, 4096, 4, true, "STR CONST length 4096");
    }
    /* STR RAW: a pooled row's length, the pooled count */
    {
        const ed_file_t* f = &g_files[C_STR_RAW];
        const uint64_t b = ed_body(f, C_STR_RAW, 0);
        ED_CASE(C_STR_RAW, b, 0xFFFFFFFFull, 4, true, "STR RAW row length 2^32-1");
        ED_CASE(C_STR_RAW, b + 16 * 5, 100000, 4, true, "STR RAW row length 100000");
        ED_CASE(C_STR_RAW, b + 16 * RAY_ENC_VEC, 0xFFFFFFFFFFull, 8, true, "STR RAW pooled count");
    }
    ed_files_free();
    PASS();
}

/* A STR column whose vectors claim more pool bytes than the header's
 * str_pool_bytes fails `corrupt` at materialization (it would decode past
 * the pool). */
static test_result_t test_damage_str_pool(void) {
    static const ed_col_id ids[] = { C_STR_RAW, C_STR_CONST, C_STR_FSST, C_STR_DICT };
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        ray_t* err = ed_save(ids[i], NULL);
        if (err) { ed_files_free(); TEST_ASSERT_FMT(false, "save"); }
        const ed_file_t* f = &g_files[ids[i]];
        uint64_t pb; memcpy(&pb, f->bytes + RAY_ENC_HDR_OFF + offsetof(ray_enc_hdr_t, str_pool_bytes), 8);
        if (!pb) { ed_files_free(); TEST_ASSERT_FMT(false, "%s: no pool", g_cols[ids[i]].name); }
        const uint64_t at = RAY_ENC_HDR_OFF + offsetof(ray_enc_hdr_t, str_pool_bytes);
        const uint64_t less[] = { pb - 1, pb / 2, 0 };
        for (size_t k = 0; k < sizeof less / sizeof less[0]; k++) {
            uint64_t offs[8]; uint8_t vals[8];
            for (int b = 0; b < 8; b++) { offs[b] = at + (uint64_t)b; vals[b] = (uint8_t)(less[k] >> (8 * b)); }
            const char* p = ed_damaged(f, offs, vals, 8);
            ray_t* col = p ? ray_col_mmap(p) : NULL;
            bool opened = col && !RAY_IS_ERR(col);
            ray_t* m = opened ? ray_enccol_materialize(col) : NULL;
            bool corrupt = m && RAY_IS_ERR(m) && strcmp(ray_err_code(m), "corrupt") == 0;
            if (m && RAY_IS_ERR(m)) ray_error_free(m);
            if (opened) ray_release(col); else if (col && RAY_IS_ERR(col)) ray_error_free(col);
            if (!opened || !corrupt) {
                ed_files_free();
                TEST_ASSERT_FMT(false, "%s: pool %llu of %llu: %s", g_cols[ids[i]].name, (unsigned long long)less[k],
                                (unsigned long long)pb, opened ? "materialized" : "did not open");
            }
        }
    }
    ed_files_free();
    PASS();
}

/* Random damage: 1 to 4 bytes in a vector's descriptor (not its payload
 * position), its payload's first 64 bytes (the headers) or anywhere in its
 * payload, over the columns [lo, hi); n damages in all. */
static test_result_t ed_fuzz(int lo, int hi, int n, uint64_t seed) {
    for (int id = lo; id < hi; id++) {
        ray_t* err = ed_save((ed_col_id)id, NULL);
        if (err) { ed_files_free(); TEST_ASSERT_FMT(false, "save %s", g_cols[id].name); }
    }
    g_ed_seed = seed;
    for (int k = 0; k < n; k++) {
        const ed_col_id id = (ed_col_id)(lo + (int)(ed_rng() % (uint64_t)(hi - lo)));
        const ed_file_t* f = &g_files[id];
        const int j = (int)(ed_rng() % (uint64_t)f->nvec);
        const ray_enc_desc_t d = ed_desc(f, j);
        const uint64_t pay = f->chunk + d.payload_off;
        uint64_t offs[4]; uint8_t vals[4];
        const int nb = 1 + (int)(ed_rng() % 4);
        const int where = (int)(ed_rng() % 3);
        for (int b = 0; b < nb; b++) {
            uint64_t o;
            if (where == 0) {
                /* descriptor bytes 0..7 and 24..47: not payload_off / payload_bytes */
                uint64_t fo = ed_rng() % 32;
                o = f->chunk + (uint64_t)j * sizeof(ray_enc_desc_t) + (fo < 8 ? fo : fo - 8 + 24);
            } else if (where == 1) {
                o = pay + ed_rng() % (d.payload_bytes < 64 ? d.payload_bytes : 64);
            } else {
                o = pay + ed_rng() % d.payload_bytes;
            }
            offs[b] = o;
            const uint64_t r = ed_rng();
            vals[b] = (uint8_t)((r & 3) == 0 ? 0xFF : (r & 3) == 1 ? 0 : (r & 3) == 2 ? (f->bytes[o] ^ (1u << (r >> 2) % 8)) : (r >> 8));
        }
        const char* p = ed_damaged(f, offs, vals, nb);
        TEST_ASSERT_FMT(p != NULL, "damage %d: write", k);
        ed_res_t r = ed_probe(p);
        if (r.bad[0]) {
            ed_files_free();
            TEST_ASSERT_FMT(false, "damage %d (%s, vector %d, %d bytes at %llu): %s", k, g_cols[id].name, j, nb,
                            (unsigned long long)offs[0], r.bad);
        }
    }
    ed_files_free();
    PASS();
}

/* 4600 random damages over the columns of every encoding, in four runs. */
static test_result_t test_fuzz_ints(void)   { return ed_fuzz(C_I64_FOR, C_TS_DELTA + 1, 1600, 0x9e3779b97f4a7c15ull); }
static test_result_t test_fuzz_floats(void) { return ed_fuzz(C_F64_RAW, C_F32_ALPRD + 1, 1500, 0xd1b54a32d192ed03ull); }
static test_result_t test_fuzz_strs(void)   { return ed_fuzz(C_STR_RAW, C_STR_NULLS + 1, 1000, 0x2545f4914f6cdd1dull); }
static test_result_t test_fuzz_all(void)    { return ed_fuzz(0, C_N, 500, 0x94d049bb133111ebull); }

/* Every read entry checks a vector's structure once per open column
 * (vec_check) and sets its bit (vec_ok): nothing is allocated at open, a
 * vector that checked whole has its bit after its first read through any
 * entry, and a damaged one keeps it clear, `corrupt` on every read (serial
 * and by workers). */
static bool ed_bit(ray_enccol_t* e, int64_t vec) {
    _Atomic(uint64_t)* b = atomic_load(&e->vec_ok);
    return b && ((atomic_load(&b[vec >> 6]) >> (vec & 63)) & 1);
}

/* A decoded integer element at row i of out, widened as the point read
 * widens it. */
static int64_t ed_wide(int8_t t, uint8_t esz, const uint8_t* out, int i) {
    switch (esz) {
    case 1: return t == RAY_U8 || t == RAY_BOOL ? (int64_t)out[i] : (int64_t)(int8_t)out[i];
    case 2: { int16_t x; memcpy(&x, out + 2 * i, 2); return x; }
    case 4: { int32_t x; memcpy(&x, out + 4 * i, 4); return x; }
    default: { int64_t x; memcpy(&x, out + 8 * i, 8); return x; }
    }
}

/* A view's answer: its encoding, then each row's bit of a comparison (or
 * the STR_DICT codes), so two reads of one vector compare whole. */
typedef struct { int k; uint8_t enc; uint8_t bits[RAY_ENC_VEC]; uint32_t codes[RAY_ENC_VEC]; } ed_ans_t;

static void ed_answer(ray_enccol_t* e, int64_t vec, ed_ans_t* a, ray_t** err) {
    static ray_enc_vview_t v;
    memset(a, 0, sizeof *a);
    *err = NULL;
    a->k = ray_enccol_vview(e, vec, &v, err);
    if (a->k != 1) return;
    a->enc = v.enc;
    if (v.enc == RAY_ENC_STR_DICT) memcpy(a->codes, v.codes, sizeof(uint32_t) * (size_t)v.n);
    else if (v.k.is_float) (void)ray_enc_eval_cmp_f64(&v, OP_LT, 1.5, 0, a->bits);
    else (void)ray_enc_eval_cmp(&v, OP_GE, 3, 0, a->bits);
}

/* One read of vector j by the column's point entry (integers: point_i64,
 * strings: str_cell), held against the decode `ref` (with pool `rp`) where
 * the entry serves.  -1: an error (owned, in *err). */
static int ed_point_vec(ray_enccol_t* e, int64_t j, const uint8_t* ref, const char* rp, ray_t** err, int* served) {
    const int8_t t = e->type;
    const int vn = ray_enc_vec_len(e->len, j);
    *err = NULL; *served = 0;
    for (int i = 0; i < vn; i++) {
        const int64_t row = j * RAY_ENC_VEC + i;
        if (t == RAY_STR) {
            uint8_t stack[64];
            ray_enc_cellbuf_t b = { .p = stack, .cap = sizeof stack, .heap = false };
            const char* p; uint32_t len;
            *err = ray_enccol_str_cell(e, row, &b, &p, &len);
            if (*err) return -1;
            bool same = true;
            if (ref) {
                const ray_str_t* s = (const ray_str_t*)ref + i;
                same = s->len == len && memcmp(ray_str_t_ptr(s, rp), p, len) == 0;
            }
            if (b.heap) ray_free_raw(b.p);
            if (!same) return -2;
            (*served)++;
        } else {
            int64_t x;
            int k = ray_enccol_point_i64(e, row, &x, err);
            if (k < 0) return -1;
            if (k == 0) return 0;                    /* declined: nulls, SYM, DELTA_BP */
            if (ref && x != ed_wide(t, ray_enccol_esz(e), ref, i)) return -2;
            (*served)++;
        }
    }
    return 0;
}

/* Vector j decoded into out (and its pool, for strings, into *pool). */
static ray_t* ed_decode(ray_enccol_t* e, int64_t j, uint8_t* out, char** pool) {
    *pool = NULL;
    if (e->type == RAY_STR) {
        uint64_t pb = 0;
        ray_t* err = ray_enccol_vec_pool_bytes(e, j, &pb);
        if (err) return err;
        *pool = malloc((size_t)pb + 64);
    }
    return ray_enccol_decode_vec(e, j, out, *pool, 0);
}

typedef struct { ed_col_id id; int64_t at; uint64_t x; int len; } ed_dmg_t;

/* Undamaged: (1) a point read, then a view, then a decode, each twice,
 * the bit set after the first read and every read the same values; (2)
 * reopened, a view first, then a decode, the same answers again; (3) a
 * damage inside vector 0's payload that its structure cannot hold:
 * `corrupt` from every read of every entry, twice, between them by
 * workers, its bit never set, the other vectors still read and marked. */
static test_result_t ed_once(const ed_dmg_t* dm) {
    const ed_col_id id = dm->id;
    const char* name = g_cols[id].name;
    ray_t* err = ed_save(id, NULL);
    TEST_ASSERT_FMT(!err, "%s: save", name);
    const ed_file_t* f = &g_files[id];
    static _Alignas(64) uint8_t ref[RAY_ENC_VEC * 16], out[RAY_ENC_VEC * 16];
    static ed_ans_t ans[64], a2;
    TEST_ASSERT_FMT(f->nvec <= 64, "%s: %d vectors", name, f->nvec);
    ray_t* col = ray_col_mmap(f->path);
    TEST_ASSERT_FMT(col && !RAY_IS_ERR(col), "%s: open", name);
    ray_enccol_t* e = ray_enccol_of(col);
    TEST_ASSERT_FMT(atomic_load(&e->vec_ok) == NULL, "%s: bits before any read", name);
    const bool str = e->type == RAY_STR, fl = e->type == RAY_F32 || e->type == RAY_F64;
    int points = 0;
    for (int j = 0; j < f->nvec; j++) {
        const size_t nb = (size_t)ray_enc_vec_len(e->len, j) * (str ? sizeof(ray_str_t) : ray_enccol_esz(e));
        int served = 0;
        if (!fl) {
            for (int rep = 0; rep < 2; rep++) {
                int k = ed_point_vec(e, j, NULL, NULL, &err, &served);
                TEST_ASSERT_FMT(k == 0 && !err, "%s: vector %d point read %d", name, j, rep);
                TEST_ASSERT_FMT(!served || ed_bit(e, j) || ed_desc(f, j).encoding == RAY_ENC_RAW,   /* RAW: read in place, unchecked */
                                "%s: vector %d bit after point read %d", name, j, rep);
            }
            points += served > 0;
        }
        for (int rep = 0; rep < 2; rep++) {
            ed_answer(e, j, rep ? &a2 : &ans[j], &err);
            TEST_ASSERT_FMT(!err && (rep ? &a2 : &ans[j])->k >= 0, "%s: vector %d view %d", name, j, rep);
            TEST_ASSERT_FMT(!ans[j].k || ed_bit(e, j), "%s: vector %d bit after view %d", name, j, rep);
        }
        TEST_ASSERT_FMT(memcmp(&ans[j], &a2, sizeof a2) == 0, "%s: vector %d views differ", name, j);
        char* rp = NULL; char* op = NULL;
        err = ed_decode(e, j, ref, &rp);
        TEST_ASSERT_FMT(!err, "%s: vector %d decode", name, j);
        TEST_ASSERT_FMT(ed_bit(e, j), "%s: vector %d bit after decode", name, j);
        err = ed_decode(e, j, out, &op);
        bool same = !err;
        if (same && str) {
            for (size_t i = 0; same && i < nb / sizeof(ray_str_t); i++) {
                const ray_str_t* x = (const ray_str_t*)ref + i; const ray_str_t* y = (const ray_str_t*)out + i;
                same = x->len == y->len && memcmp(ray_str_t_ptr(x, rp), ray_str_t_ptr(y, op), x->len) == 0;
            }
        } else if (same) same = memcmp(ref, out, nb) == 0;
        free(op);
        TEST_ASSERT_FMT(same, "%s: vector %d decodes differ", name, j);
        if (!fl) {                                   /* the point reads, checked, against the decode */
            int k = ed_point_vec(e, j, ref, rp, &err, &served);
            TEST_ASSERT_FMT(k == 0 && !err, "%s: vector %d point read differs from its decode", name, j);
        }
        free(rp);
    }
    ray_release(col);
    /* reopened: a view first (the checking read), then a decode */
    col = ray_col_mmap(f->path);
    TEST_ASSERT_FMT(col && !RAY_IS_ERR(col), "%s: reopen", name);
    e = ray_enccol_of(col);
    for (int j = 0; j < f->nvec; j++) {
        ed_answer(e, j, &a2, &err);
        TEST_ASSERT_FMT(!err && memcmp(&ans[j], &a2, sizeof a2) == 0, "%s: vector %d view first differs", name, j);
        char* rp = NULL;
        err = ed_decode(e, j, out, &rp);
        free(rp);
        TEST_ASSERT_FMT(!err && ed_bit(e, j), "%s: vector %d decode after a view", name, j);
    }
    ray_release(col);
    (void)points;
    if (dm->len == 0) PASS();
    /* vector 0 damaged */
    const uint64_t off = ed_body(f, id, 0) + (uint64_t)dm->at;
    uint64_t offs[8]; uint8_t x[8];
    for (int i = 0; i < dm->len; i++) { offs[i] = off + (uint64_t)i; x[i] = (uint8_t)(dm->x >> (8 * i)); }
    const char* p = ed_damaged(f, offs, x, dm->len);
    TEST_ASSERT_FMT(p != NULL, "%s: write", name);
    col = ray_col_mmap(p);
    TEST_ASSERT_FMT(col && !RAY_IS_ERR(col), "%s: open damaged", name);
    e = ray_enccol_of(col);
    const uint8_t enc0 = ed_desc(f, 0).encoding;
    const bool viewed = enc0 == RAY_ENC_RLE || enc0 == RAY_ENC_DICT || enc0 == RAY_ENC_STR_DICT;
    ed_res_t r = { 0, "" };
    for (int rep = 0; rep < 2; rep++) {
        if (rep == 1) ed_par(&r, e);                         /* and by workers, between the serial reads */
        ed_answer(e, 0, &a2, &err);
        bool corrupt = a2.k < 0 && err && RAY_IS_ERR(err) && strcmp(ray_err_code(err), "corrupt") == 0;
        if (err && RAY_IS_ERR(err)) ray_error_free(err);
        TEST_ASSERT_FMT(viewed ? corrupt : (a2.k == 0 || corrupt), "%s: damaged view %d (%d)", name, rep, a2.k);
        char* rp = NULL;
        ray_t* d = ed_decode(e, 0, out, &rp);
        free(rp);
        corrupt = d && RAY_IS_ERR(d) && strcmp(ray_err_code(d), "corrupt") == 0;
        if (d && RAY_IS_ERR(d)) ray_error_free(d);
        TEST_ASSERT_FMT(corrupt, "%s: damaged decode %d", name, rep);
        if (!fl) {
            int served;
            int k = ed_point_vec(e, 0, NULL, NULL, &err, &served);
            corrupt = k < 0 && err && RAY_IS_ERR(err) && strcmp(ray_err_code(err), "corrupt") == 0;
            if (err && RAY_IS_ERR(err)) ray_error_free(err);
            TEST_ASSERT_FMT(corrupt || (k == 0 && !served), "%s: damaged point read %d served", name, rep);
        }
        TEST_ASSERT_FMT(!ed_bit(e, 0), "%s: damaged vector's bit set", name);
    }
    TEST_ASSERT_FMT(!r.bad[0], "%s: %s", name, r.bad);
    TEST_ASSERT_FMT(r.corrupt > 0 || !viewed, "%s: no worker's view answered corrupt", name);
    for (int j = 1; j < f->nvec; j++) {                      /* the others still check and mark */
        ed_answer(e, j, &a2, &err);
        TEST_ASSERT_FMT(!err && memcmp(&ans[j], &a2, sizeof a2) == 0, "%s: vector %d beside the damaged one", name, j);
        char* rp = NULL;
        err = ed_decode(e, j, out, &rp);
        free(rp);
        TEST_ASSERT_FMT(!err && ed_bit(e, j), "%s: vector %d bit beside the damaged one", name, j);
    }
    TEST_ASSERT_FMT(!ed_bit(e, 0), "%s: damaged vector's bit set at the end", name);
    ray_release(col);
    PASS();
}

/* Each column, with a payload damage its structure cannot hold (len 0:
 * none, every payload byte pattern decodes: FOR_BP, DELTA_BP, CONST, RAW
 * integers and floats, whose damage gives wrong values). */
static test_result_t test_checked_once(void) {
    static const ed_dmg_t cases[] = {
        { C_I64_FOR, 0, 0, 0 },            { C_I64_DELTA, 0, 0, 0 },
        { C_I64_RLE_FEW, 0, 1025, 4 },     { C_I64_RLE_MANY, 0, 1025, 4 },
        { C_I64_RLE_NULLS, 0, 1025, 4 },   { C_I64_DICT, 4, 0xFFFFFFFFull, 4 },
        { C_I64_DICT_NULLS, 4, 0xFFFFFFFFull, 4 },
        { C_I64_CONST, 0, 0, 0 },          { C_I64_RAW, 0, 0, 0 },
        { C_I32_FOR, 0, 0, 0 },            { C_I16_RLE, 0, 1025, 4 },
        { C_I16_DELTA, 0, 0, 0 },          { C_U8_FOR, 0, 0, 0 },
        { C_SYM_RLE, 0, 1025, 4 },         { C_SYM_FOR, 0, 0, 0 },
        { C_TS_DELTA, 0, 0, 0 },           { C_F64_RAW, 0, 0, 0 },
        { C_F64_CONST, 0, 0, 0 },          { C_F64_RLE, 0, 1025, 4 },
        { C_F64_DICT, 4, 0xFFFFFFFFull, 4 },{ C_F64_DICT_RLE, 4, 0xFFFFFFFFull, 4 },
        { C_F64_ALP, 0, 19, 1 },           { C_F64_ALP_NULLS, 0, 19, 1 },
        { C_F64_ALPRD, 1, 9, 1 },          { C_F64_TRAILER, 0, 19, 1 },
        { C_F32_ALP, 0, 19, 1 },           { C_F32_ALPRD, 1, 9, 1 },
        { C_STR_RAW, 0, 0xFFFFFFFFull, 4 },{ C_STR_CONST, 0, 0xFFFFFFFFull, 4 },
        { C_STR_DICT, 4, 0xFFFFFFFFull, 4 },{ C_STR_FSST, 1, 33, 1 },
        { C_STR_NULLS, 4, 0xFFFFFFFFull, 4 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        test_result_t r = ed_once(&cases[i]);
        if (r.status != TEST_PASS) { ed_files_free(); return r; }
    }
    ed_files_free();
    PASS();
}

const test_entry_t encdamage_entries[] = {
    { "encdamage/descriptor",  test_damage_descriptor, ed_setup, ed_teardown },
    { "encdamage/body",        test_damage_body,       ed_setup, ed_teardown },
    { "encdamage/str_pool",    test_damage_str_pool,   ed_setup, ed_teardown },
    { "encdamage/fuzz_ints",   test_fuzz_ints,         ed_setup, ed_teardown },
    { "encdamage/fuzz_floats", test_fuzz_floats,       ed_setup, ed_teardown },
    { "encdamage/fuzz_strs",   test_fuzz_strs,         ed_setup, ed_teardown },
    { "encdamage/fuzz_all",    test_fuzz_all,          ed_setup, ed_teardown },
    { "encdamage/checked_once", test_checked_once, ed_setup, ed_teardown },
    { NULL, NULL, NULL, NULL },
};
