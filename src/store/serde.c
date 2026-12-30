/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#ifndef RAY_OS_WINDOWS
#  define _GNU_SOURCE   /* fileno() for fsync-after-fwrite below */
#endif

#include "serde.h"
#include "store/col.h"
#include "store/fileio.h"
#include "store/enccol.h"   /* ray_enccol_is_parted */
#include "core/types.h"
#include "mem/heap.h"
#include "core/platform.h"   /* ray_stack_short: the depth guard */
#include "ops/walkmemo.h"    /* RAY_DUP_BUDGET */

static int64_t ser_size(ray_t* obj);   /* the size pass, below */
#include "table/table.h"
#include "table/dict.h"   /* ray_dict_find_sym: an error trace record */
#include "vec/str.h"
#include "vec/vec.h"
#include "ops/ops.h"
#include "ops/hash.h"

#ifndef RAY_OS_WINDOWS
#  include <unistd.h>
#endif
#include "table/sym.h"
#include "table/domain.h"
#include "lang/env.h"
#include "lang/eval.h"
#include "lang/format.h"
#include <string.h>
#include <errno.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})
#include <stdio.h>

/* --------------------------------------------------------------------------
 * Wire format:
 *
 *   byte 0:   type tag (int8_t — negative = atom, positive = vector/compound)
 *
 *   Atoms (type < 0):
 *     BOOL/U8:        1 byte value
 *     I16:            2 bytes
 *     I32/DATE/TIME:  4 bytes
 *     F32:            4 bytes
 *     I64/TIMESTAMP:  8 bytes
 *     F64:            8 bytes
 *     SYM:            null-terminated string (interned on deserialize)
 *     GUID:           16 bytes
 *     STR:            i64 length + raw bytes (no null terminator)
 *
 *   Vectors (type > 0):
 *     attrs byte + i64 length + element data
 *     SYM vector: each element as null-terminated string
 *     STR vector: each element as i64 length + raw bytes
 *     LIST: each element recursively serialized
 *
 *   TABLE/DICT: attrs byte + keys(recursive) + values(recursive)
 *   LAMBDA:     attrs byte + params(recursive) + body(recursive)
 *   UNARY/BINARY/VARY: function name as null-terminated string
 *   ERROR:      8-byte sdata (packed error code)
 *   NULL (type=0 with len=0): just the type byte
 *
 *   A SYM's text ends at its NUL, so a name holding one has no wire form:
 *   interning refuses a new such name (table/sym.h), and one a symbol file
 *   written before that rule holds is refused by the size pass with a domain
 *   error naming it (ser_sym_nul), before any byte is written.  Binary text
 *   is a STR, which carries its length.
 * -------------------------------------------------------------------------- */

/* Attribute bits that may cross the wire and be reconstructed verbatim on
 * an object built by the deserializer.  Every OTHER attr bit — SLICE,
 * HAS_INDEX, HAS_LINK, GRAPH, HNSW, ARENA — implies a backing pointer or
 * an allocation arena that a freshly-deserialized object does not own.
 * Trusting those from an untrusted frame is a memory-safety hole: e.g. a
 * LIST payload with SLICE set makes ray_data() follow an uninitialised
 * slice_parent and segfault (a remotely reachable crash over IPC, and a
 * corrupt-journal crash on replay).  The scalar-vector paths already mask
 * down to HAS_NULLS; this covers the aggregate types (LIST/TABLE/DICT/
 * LAMBDA) which historically copied the raw byte.  SORTED is a pure,
 * self-describing marker and is safe to carry.  Applied on BOTH ends so
 * we never emit a dangerous bit and never trust one on input. */
#define RAY_SERDE_ATTR_WIRE_MASK ((uint8_t)(RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED))
/* Lambdas reuse the attr byte for function-internal flags: 0x40 is
 * RAY_FN_COMPILED, not "has nulls".  Only params/body cross the wire, so
 * compiled metadata must be stripped and rebuilt by the receiving runtime. */
#define RAY_SERDE_LAMBDA_HAS_CLOSURE ((uint8_t)0x01)
/* The lambda is trusted (.sys.trust).  Written and read only while
 * ray_serde_keep_marks is on; a reader that predates it ignores the bit. */
#define RAY_SERDE_LAMBDA_TRUSTED     ((uint8_t)0x02)
/* ... and was trusted by name: its identity includes the global name it
 * is bound to, which the journal supplies when it binds the snapshot. */
#define RAY_SERDE_LAMBDA_TRUSTED_NAMED ((uint8_t)0x04)
/* The lambda was defined inside an `(export ...)` library (RAY_FN_LIB_CLEAN). */
#define RAY_SERDE_LAMBDA_LIB_CLEAN     ((uint8_t)0x08)
#define RAY_SERDE_LAMBDA_ATTR_WIRE_MASK (RAY_SERDE_LAMBDA_HAS_CLOSURE | RAY_SERDE_LAMBDA_LIB_CLEAN)
/* A LIST's attr byte carries the literal-fallback mark (the same bit as in
 * memory, RAY_EVAL_LITERAL_FALLBACK) only while ray_serde_keep_marks is on:
 * a stored request argument keeps evaluating to itself after a snapshot
 * loads.  Outside RAY_SERDE_ATTR_WIRE_MASK, so a reader that predates it, and
 * any frame read with the marks off, drops the bit. */
#define RAY_SERDE_LIST_LITERAL ((uint8_t)RAY_EVAL_LITERAL_FALLBACK)
_Static_assert((RAY_SERDE_LIST_LITERAL & RAY_SERDE_ATTR_WIRE_MASK) == 0,
               "the literal mark must not overlap a wire attr bit");

static _Thread_local bool g_serde_keep_marks;

bool ray_serde_keep_marks(bool on) {
    bool prev = g_serde_keep_marks;
    g_serde_keep_marks = on;
    return prev;
}

/* Helper: strlen with bounds */
static size_t safe_strlen(const uint8_t* buf, int64_t max) {
    for (int64_t i = 0; i < max; i++)
        if (buf[i] == 0) return (size_t)i;
    return (size_t)max;
}

static int64_t ser_note_col_failure(ray_t* err);

/* The size pass's refusal of a symbol name holding a NUL byte (the wire
 * format note above): a domain error naming it, each NUL shown as \000. */
static __attribute__((noinline, cold)) int64_t ser_sym_nul(const char* p, size_t n) {
    char esc[32 * 4 + 1];
    size_t o = 0;
    for (size_t i = 0; i < n && i < 32; i++) {
        if (p[i]) esc[o++] = p[i];
        else { memcpy(esc + o, "\\000", 4); o += 4; }
    }
    esc[o] = '\0';
    return ser_note_col_failure(ray_error("domain", "serialize: symbol '%s%s' contains a NUL "
                                          "byte, which the wire format cannot carry",
                                          esc, n > 32 ? "..." : ""));
}

/* Table schema slot: an I64 vector of column NAME ids — name-ids live in
 * the global table (sym-domain Phase 2: global resolution is correct). */
static int64_t schema_names_serde_size(ray_t* schema) {
    if (!schema || schema->type != RAY_I64) return 0;
    int64_t size = 1 + 1 + 8;
    int64_t* ids = (int64_t*)ray_data(schema);
    for (int64_t i = 0; i < schema->len; i++) {
        ray_t* s = ray_sym_str(ids[i]);
        if (s && RAY_UNLIKELY(ray_sym_has_nul(ray_str_ptr(s), ray_str_len(s))))
            return ser_sym_nul(ray_str_ptr(s), ray_str_len(s));
        size += (s ? (int64_t)ray_str_len(s) : 0) + 1;
    }
    return size;
}

static int64_t ser_schema_names(uint8_t* buf, ray_t* schema) {
    if (!schema || schema->type != RAY_I64) return 0;
    buf[0] = (uint8_t)RAY_SYM;
    buf[1] = RAY_SYM_W64;
    memcpy(buf + 2, &schema->len, 8);
    int64_t c = 10;
    int64_t* ids = (int64_t*)ray_data(schema);
    for (int64_t i = 0; i < schema->len; i++) {
        ray_t* s = ray_sym_str(ids[i]);
        if (s) {
            size_t slen = ray_str_len(s);
            memcpy(buf + c, ray_str_ptr(s), slen);
            c += (int64_t)slen;
        }
        buf[c++] = '\0';
    }
    return c;
}

/* The name a function object is serialized under (ray_env_fn_wire_sym): a
 * builtin's registered name, whatever globals hold it, so after (set sum
 * max) `max` still goes out as `max` (#3043); any other function the name
 * of a global holding it that is no builtin's.  Builtins inline only the
 * first 13 bytes of their name (ray_fn_name), so the full name comes from
 * the sym table; the returned pointer is borrowed from it (stable through
 * the read-only serialization phase — no release).  Sets *nlen to the byte
 * length and returns the bytes, or NULL for a function with no name the
 * receiver resolves to it: an unbound native, one bound only under a
 * builtin's name, or an object the core made for its own use. */
static const char* serde_builtin_name(ray_t* obj, size_t* nlen) {
    int64_t sym = ray_env_fn_wire_sym(obj);
    if (sym < 0) return NULL;
    ray_t* s = ray_sym_str(sym);
    if (!s || RAY_IS_ERR(s)) return NULL;
    *nlen = ray_str_len(s);
    return ray_str_ptr(s);
}

/* The size pass's refusal of such a function: a domain error naming it by
 * the name it carries. */
static __attribute__((noinline, cold)) int64_t ser_fn_unnamed(ray_t* obj) {
    const char* label = ray_fn_name(obj);
    const char* end = memchr(label, 0, RAY_FN_NAME_INLINE);
    int n = end ? (int)(end - label) : RAY_FN_NAME_INLINE;
    return ser_note_col_failure(ray_error("domain",
        "serialize: function '%.*s' is neither a builtin nor bound to a global "
        "of a name no builtin has, so a receiver cannot resolve it", n, label));
}


/* ---- SYM encode: a per-thread id -> (bytes, len) cache -------------------
 *
 * ray_sym_str takes the global sym spinlock around a single array read, so
 * walking a SYM column cost one atomic exchange per cell — and both
 * ray_serde_size and ray_ser_raw walk it, so a frame paid 2 * rows * cols
 * lock round-trips for a handful of distinct strings (#561).  On a
 * single-threaded tickerplant that spinning is entirely uncontended.
 * ray_str_len and ray_str_ptr are out-of-line calls made per cell on top of
 * that, and profiled at 30% of encode on their own.
 *
 * A hit avoids all three.  Sym ids are stable positions for the lifetime of
 * the table, so the cache persists across calls and needs no per-column
 * setup; ray_sym_epoch changes when the table is torn down and re-inited,
 * which is the only event that can invalidate it.
 *
 * Direct-mapped, and a collision simply re-resolves: nothing is ever
 * dropped, so the size is a speed/space tradeoff rather than a limit.  It
 * lives in thread-local storage, so encode allocates nothing — the path it
 * replaces allocated nothing either.
 *
 * A column with far more distinct symbols than slots would otherwise pay
 * the probe and the store on top of a resolve it still has to do, which
 * measured 15% SLOWER than not caching at all.  So the first
 * SYM_ENC_SAMPLE cells are sampled and the cache is switched off for the
 * rest of the column if fewer than a quarter of them hit.  Both numbers
 * are a heuristic, not a limit: either way every cell resolves correctly,
 * and the worst case is the probe on a bounded prefix. */
#define SYM_ENC_CACHE_BITS 10
#define SYM_ENC_CACHE_N    (1u << SYM_ENC_CACHE_BITS)

#define SYM_ENC_SAMPLE     256u

typedef struct {
    const char* ptr;          /* NULL = empty slot */
    uint32_t    len;
    int64_t     id;
} sym_enc_ent;


static _Thread_local sym_enc_ent g_sym_enc_cache[SYM_ENC_CACHE_N];
static _Thread_local uint64_t    g_sym_enc_epoch;

/* True when cells may be resolved through the cache: the runtime domain
 * (others already resolve lock-free) and no audit hook (which is a
 * per-cell contract). */
static inline bool sym_enc_cacheable(ray_t* obj) {
    if (ray_g_sym_audit) return false;
    if (ray_sym_vec_domain(obj) != ray_sym_runtime_domain()) return false;
    uint64_t ep = ray_sym_epoch();
    if (ep != g_sym_enc_epoch) {
        memset(g_sym_enc_cache, 0, sizeof(g_sym_enc_cache));
        g_sym_enc_epoch = ep;
    }
    return true;
}


/* ---- Vector cell payloads ------------------------------------------------
 * The bytes after a vector's type/attrs/len header.  Shared by the flat
 * vector cases and the parted-column writer below, which streams each
 * partition segment's cells through the same code so a parted column goes
 * out byte-identical to its flat equivalent. */

/* Bytes per cell of a fixed-width vector type; 0 for a variable-width one. */
static int64_t serde_fixed_esz(int8_t type) {
    switch (type) {
    case RAY_BOOL: case RAY_U8:                         return 1;
    case RAY_I16:                                       return 2;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
    case RAY_F32:                                       return 4;
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: case RAY_F64:     return 8;
    case RAY_GUID:                                      return 16;
    default:                                            return 0;
    }
}

/* SYM VECTOR cells are positions in THE VEC's domain — resolve each
 * through ray_sym_vec_cell, not the global table (sym-domain Phase 2;
 * identical strings while the domain is the runtime singleton).  Also
 * honors narrow W8/16/32 index widths.  sym_cells_size and
 * sym_cells_write must stay in lockstep.  The size is -1 for a name with a
 * NUL byte (ser_sym_nul): the write pass then never runs. */
static __attribute__((noinline, cold)) int64_t sym_cells_nul(ray_t* obj, int64_t size);
static int64_t sym_cells_size(ray_t* obj) {
    int64_t size = 0;
    int64_t i = 0;
    /* A name with a NUL byte marks its table before its atom is published
     * (ray_sym_domain_nul_seen): with the mark clear here, a cell resolved
     * below holds one only if the mark is set meanwhile (checked last). */
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(obj);
    bool nul = ray_sym_domain_nul_seen(dom);
    if (sym_enc_cacheable(obj)) {
        const void* data = ray_data(obj);
        uint8_t attrs = obj->attrs;
        uint32_t seen = 0, hits = 0;
        for (; i < obj->len; i++) {
            int64_t id = ray_read_sym(data, i, RAY_SYM, attrs);
            sym_enc_ent* e = &g_sym_enc_cache[(uint64_t)id & (SYM_ENC_CACHE_N - 1)];
            if (e->ptr && e->id == id) { size += (int64_t)e->len + 1; hits++; }
            else {
                ray_t* a = ray_sym_str(id);
                uint32_t l = a ? (uint32_t)ray_str_len(a) : 0u;
                const char* pp = a ? ray_str_ptr(a) : NULL;
                /* checked before it is cached: a hit is a name without one */
                if (pp && RAY_UNLIKELY(ray_sym_has_nul(pp, l))) return ser_sym_nul(pp, l);
                if (pp) { e->ptr = pp; e->len = l; e->id = id; }
                size += (int64_t)l + 1;
            }
            /* Thrashing column: leave the rest to the plain loop below,
             * which is what this path costs without a cache. */
            if (++seen == SYM_ENC_SAMPLE && hits * 4u < seen) { i++; break; }
        }
    }
    if (RAY_UNLIKELY(nul)) {
        for (; i < obj->len; i++) {
            ray_t* a = ray_sym_vec_cell(obj, i);
            const char* p = a ? ray_str_ptr(a) : NULL;
            size_t n = a ? ray_str_len(a) : 0;
            if (p && RAY_UNLIKELY(ray_sym_has_nul(p, n))) return ser_sym_nul(p, n);
            size += (int64_t)n + 1;
        }
        return size;
    }
    for (; i < obj->len; i++) {
        ray_t* a = ray_sym_vec_cell(obj, i);
        size += (a ? (int64_t)ray_str_len(a) : 0) + 1;
    }
    if (RAY_UNLIKELY(ray_sym_domain_nul_seen(dom))) return sym_cells_nul(obj, size);
    return size;
}

/* The cells of a vector whose table was marked as holding a name with a NUL
 * byte while they were resolved: the size, or the refusal of the first such
 * name the vector holds. */
static int64_t sym_cells_nul(ray_t* obj, int64_t size) {
    for (int64_t i = 0; i < obj->len; i++) {
        ray_t* a = ray_sym_vec_cell(obj, i);
        const char* p = a ? ray_str_ptr(a) : NULL;
        size_t n = a ? ray_str_len(a) : 0;
        if (p && ray_sym_has_nul(p, n)) return ser_sym_nul(p, n);
    }
    return size;
}

/* Each cell as its NUL-terminated string; returns the bytes written. */
static int64_t sym_cells_write(uint8_t* buf, ray_t* obj) {
    int64_t c = 0;
    int64_t i = 0;
    if (sym_enc_cacheable(obj)) {
        const void* data = ray_data(obj);
        uint8_t attrs = obj->attrs;
        uint32_t seen = 0, hits = 0;
        for (; i < obj->len; i++) {
            int64_t id = ray_read_sym(data, i, RAY_SYM, attrs);
            sym_enc_ent* e = &g_sym_enc_cache[(uint64_t)id & (SYM_ENC_CACHE_N - 1)];
            const char* pp; uint32_t slen;
            if (e->ptr && e->id == id) { pp = e->ptr; slen = e->len; hits++; }
            else {
                ray_t* a = ray_sym_str(id);
                slen = a ? (uint32_t)ray_str_len(a) : 0u;
                pp   = a ? ray_str_ptr(a) : NULL;
                if (pp) { e->ptr = pp; e->len = slen; e->id = id; }
            }
            if (slen) { memcpy(buf + c, pp, slen); c += (int64_t)slen; }
            buf[c++] = '\0';
            if (++seen == SYM_ENC_SAMPLE && hits * 4u < seen) { i++; break; }
        }
    }
    for (; i < obj->len; i++) {
        ray_t* a = ray_sym_vec_cell(obj, i);
        if (a) {
            size_t slen = ray_str_len(a);
            memcpy(buf + c, ray_str_ptr(a), slen);
            c += (int64_t)slen;
        }
        buf[c++] = '\0';
    }
    return c;
}

/* STR cells: each as i64 length + raw bytes. */
static int64_t str_cells_size(ray_t* obj) {
    int64_t size = 0;
    ray_str_t* elems = (ray_str_t*)ray_data(obj);
    for (int64_t i = 0; i < obj->len; i++)
        size += 8 + elems[i].len;
    return size;
}

static int64_t str_cells_write(uint8_t* buf, ray_t* obj) {
    ray_str_t* elems = (ray_str_t*)ray_data(obj);
    /* A slice (a segment of split, a take or drop of a vector) has no pool of its
     * own: its header words hold slice_parent and slice_offset, and str_pool read
     * from it is the offset taken for a pointer.  The pool is the owner's. */
    ray_t* own = (obj->attrs & RAY_ATTR_SLICE) ? obj->slice_parent : obj;
    const char* pool = own->str_pool ? (const char*)ray_data(own->str_pool) : NULL;
    int64_t c = 0;
    for (int64_t i = 0; i < obj->len; i++) {
        int64_t slen = (int64_t)elems[i].len;
        memcpy(buf + c, &slen, 8);
        c += 8;
        const char* p = ray_str_t_ptr(&elems[i], pool);
        memcpy(buf + c, p, (size_t)slen);
        c += slen;
    }
    return c;
}

/* ---- Parted tables -------------------------------------------------------
 * A parted table (.db.parted.get) holds per-partition storage views, not
 * vectors: a parted column (RAY_PARTED_BASE + type) is an array of one
 * segment per partition, and the partition-key column (RAY_MAPCOMMON) a key
 * and a row count per partition.  On the wire it is the flat table it
 * stands for, written without building it: each column goes out as the
 * flat vector of its type, its cells streamed segment by segment in
 * partition order.  The partition-key column writes each key once per row
 * of its partition.  A NULL segment — a partition without the column
 * (ragged mode, see store/part.c) — writes that partition's rows as
 * typed nulls; its row count comes from the partition-key counts, the
 * table's authoritative row numbering. */

static bool serde_col_is_parted(ray_t* col) {
    return col && !RAY_IS_ERR(col) &&
           (RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON);
}

/* A table slot is parted: a plain parted wrapper or MAPCOMMON, or an
 * encoded column over a parted wrapper (generation-2 segments). */
static bool serde_table_is_parted(ray_t* tbl) {
    ray_t* cols = ((ray_t**)ray_data(tbl))[1];   /* plain-table */
    if (!cols || RAY_IS_ERR(cols) || cols->type != RAY_LIST) return false;
    for (int64_t c = 0; c < cols->len; c++) {
        ray_t* slot = ray_table_slot_idx(tbl, c);
        if (serde_col_is_parted(slot)) return true;
        if (slot && slot->type == RAY_ENCCOL && ray_enccol_is_parted(slot)) return true;
    }
    return false;
}

typedef struct {
    ray_t*         tbl;     /* the table; columns read through ray_table_col_idx */
    int64_t        ncols;
    const int64_t* counts;  /* partition-key row counts, NULL if none */
    int64_t        nparts;
} serde_parted_t;

/* Column c as plain (an encoded slot's cached materialization; borrowed),
 * NULL when absent or when it fails to load: the size pass
 * (serde_parted_cols_size) reports a failure first, so a write meets the
 * cached column. */
static ray_t* serde_pcol(const serde_parted_t* x, int64_t c) {
    ray_t* col = ray_table_col_idx(x->tbl, c);
    if (col && RAY_IS_ERR(col)) { ray_error_free(col); return NULL; }
    return col;
}

static void serde_parted_init(serde_parted_t* x, ray_t* tbl) {
    ray_t* cols = ((ray_t**)ray_data(tbl))[1];   /* plain-table */
    x->tbl    = tbl;
    x->ncols  = cols->len;
    x->counts = NULL;
    x->nparts = 0;
    for (int64_t c = 0; c < x->ncols; c++) {
        ray_t* col = serde_pcol(x, c);
        if (!col || RAY_IS_ERR(col) || col->type != RAY_MAPCOMMON) continue;
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        if (rc && !RAY_IS_ERR(rc)) {
            x->counts = (const int64_t*)ray_data(rc);
            x->nparts = rc->len;
        }
        break;
    }
}

/* Rows of partition p: the partition-key count; without a key column, the
 * longest segment any parted column holds for that partition. */
static int64_t serde_part_rows(const serde_parted_t* x, int64_t p) {
    if (x->counts) return p < x->nparts ? x->counts[p] : 0;
    int64_t n = 0;
    for (int64_t c = 0; c < x->ncols; c++) {
        ray_t* col = serde_pcol(x, c);
        if (!col || RAY_IS_ERR(col) || !RAY_IS_PARTED(col->type) || p >= col->len)
            continue;
        ray_t* seg = ((ray_t**)ray_data(col))[p];
        if (seg && !RAY_IS_ERR(seg) && seg->len > n) n = seg->len;
    }
    return n;
}

/* Rows a segment slot contributes: its own length, or for a NULL segment
 * the partition's row count (written as nulls). */
static int64_t serde_seg_rows(const serde_parted_t* x, ray_t* seg, int64_t p) {
    if (seg && !RAY_IS_ERR(seg)) return seg->len;
    return serde_part_rows(x, p);
}

/* Type, attrs and length of the flat vector a parted column stands for.
 * HAS_NULLS is the OR over the segments (as the flattened column carries
 * it), set too when a NULL segment fills rows with nulls of a nullable
 * type.  BOOL/U8 have no null: their missing rows are written as 0. */
static int64_t serde_parted_header(const serde_parted_t* x, ray_t* col,
                                   int8_t* type, uint8_t* attrs) {
    int64_t total = 0;
    uint8_t a = 0;
    if (col->type == RAY_MAPCOMMON) {
        ray_t* kv = ((ray_t**)ray_data(col))[0];
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        *type = kv ? kv->type : 0;
        if (rc) {
            const int64_t* cnt = (const int64_t*)ray_data(rc);
            for (int64_t p = 0; p < rc->len; p++) total += cnt[p];
        }
    } else {
        int8_t base = (int8_t)RAY_PARTED_BASETYPE(col->type);
        ray_t** segs = (ray_t**)ray_data(col);
        *type = base;
        for (int64_t p = 0; p < col->len; p++) {
            ray_t* seg = segs[p];
            int64_t n = serde_seg_rows(x, seg, p);
            total += n;
            if (seg && !RAY_IS_ERR(seg)) a |= seg->attrs & RAY_ATTR_HAS_NULLS;
            else if (n > 0 && base != RAY_BOOL && base != RAY_U8 && base != RAY_LIST)
                a |= RAY_ATTR_HAS_NULLS;
        }
    }
    *attrs = a;
    return total;
}

static int64_t serde_parted_col_size(const serde_parted_t* x, ray_t* col) {
    int8_t type; uint8_t attrs;
    int64_t total = serde_parted_header(x, col, &type, &attrs);
    if (total < 0 || total > (INT64_MAX - 32) / 16) return -1;
    int64_t esz = serde_fixed_esz(type);
    if (esz) return 1 + 1 + 8 + total * esz;

    int64_t size = 1 + 1 + 8;
    if (col->type == RAY_MAPCOMMON) {
        /* keys: DATE / I64 are fixed-width (above); SYM keys repeat */
        ray_t* kv = ((ray_t**)ray_data(col))[0];
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        if (type != RAY_SYM || !kv || !rc) return 0;
        const int64_t* cnt = (const int64_t*)ray_data(rc);
        for (int64_t p = 0; p < rc->len && p < kv->len; p++) {
            ray_t* a = ray_sym_vec_cell(kv, p);
            size += cnt[p] * ((a ? (int64_t)ray_str_len(a) : 0) + 1);
        }
        return size;
    }
    ray_t** segs = (ray_t**)ray_data(col);
    for (int64_t p = 0; p < col->len; p++) {
        ray_t* seg = segs[p];
        if (!seg || RAY_IS_ERR(seg)) {
            /* null rows: SYM "" + NUL, STR length 0, LIST the null marker */
            int64_t n = serde_part_rows(x, p);
            if (type == RAY_SYM || type == RAY_LIST) size += n;
            else if (type == RAY_STR)                size += n * 8;
            else return 0;
            continue;
        }
        if (type == RAY_SYM) {
            int64_t cells = sym_cells_size(seg);
            if (cells < 0) return cells;
            size += cells;
        }
        else if (type == RAY_STR) size += str_cells_size(seg);
        else if (type == RAY_LIST) {
            ray_t** elems = (ray_t**)ray_data(seg);
            for (int64_t i = 0; i < seg->len; i++) {
                int64_t child = ser_size(elems[i]);
                if (child <= 0) return child;
                size += child;
            }
        } else return 0;
    }
    return size;
}

/* Typed null cells of a fixed-width type (the NULL_* sentinels; GUID all
 * zero bytes; BOOL/U8, which have none, 0). */
static void serde_fill_nulls(uint8_t* buf, int8_t type, int64_t n) {
    switch (type) {
    case RAY_F64: {
        double v = NULL_F64;
        for (int64_t i = 0; i < n; i++) memcpy(buf + i * 8, &v, 8);
        return;
    }
    case RAY_F32: {
        float v = NULL_F32;
        for (int64_t i = 0; i < n; i++) memcpy(buf + i * 4, &v, 4);
        return;
    }
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: {
        int64_t v = NULL_I64;
        for (int64_t i = 0; i < n; i++) memcpy(buf + i * 8, &v, 8);
        return;
    }
    case RAY_I32: case RAY_DATE: case RAY_TIME: {
        int32_t v = NULL_I32;
        for (int64_t i = 0; i < n; i++) memcpy(buf + i * 4, &v, 4);
        return;
    }
    case RAY_I16: {
        int16_t v = NULL_I16;
        for (int64_t i = 0; i < n; i++) memcpy(buf + i * 2, &v, 2);
        return;
    }
    default:
        memset(buf, 0, (size_t)(n * serde_fixed_esz(type)));
        return;
    }
}

static int64_t serde_parted_col_write(uint8_t* buf, const serde_parted_t* x,
                                      ray_t* col) {
    int8_t type; uint8_t attrs;
    int64_t total = serde_parted_header(x, col, &type, &attrs);
    buf[0] = (uint8_t)type;
    buf[1] = attrs;
    memcpy(buf + 2, &total, 8);
    int64_t c = 1 + 1 + 8;
    int64_t esz = serde_fixed_esz(type);

    if (col->type == RAY_MAPCOMMON) {
        ray_t* kv = ((ray_t**)ray_data(col))[0];
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        if (!kv || !rc) return 0;
        const int64_t* cnt = (const int64_t*)ray_data(rc);
        for (int64_t p = 0; p < rc->len && p < kv->len; p++) {
            if (esz) {
                const uint8_t* key = (const uint8_t*)ray_data(kv) + p * esz;
                for (int64_t r = 0; r < cnt[p]; r++, c += esz)
                    memcpy(buf + c, key, (size_t)esz);
            } else if (type == RAY_SYM) {
                ray_t* a = ray_sym_vec_cell(kv, p);
                size_t slen = a ? ray_str_len(a) : 0;
                const char* sp = a ? ray_str_ptr(a) : NULL;
                for (int64_t r = 0; r < cnt[p]; r++) {
                    if (slen) { memcpy(buf + c, sp, slen); c += (int64_t)slen; }
                    buf[c++] = '\0';
                }
            } else return 0;
        }
        return c;
    }

    ray_t** segs = (ray_t**)ray_data(col);
    for (int64_t p = 0; p < col->len; p++) {
        ray_t* seg = segs[p];
        if (!seg || RAY_IS_ERR(seg)) {
            int64_t n = serde_part_rows(x, p);
            if (esz) {
                serde_fill_nulls(buf + c, type, n);
                c += n * esz;
            } else if (type == RAY_SYM) {
                memset(buf + c, 0, (size_t)n);
                c += n;
            } else if (type == RAY_STR) {
                memset(buf + c, 0, (size_t)(n * 8));
                c += n * 8;
            } else if (type == RAY_LIST) {
                memset(buf + c, RAY_SERDE_NULL, (size_t)n);
                c += n;
            } else return 0;
            continue;
        }
        if (esz) {
            memcpy(buf + c, ray_data(seg), (size_t)(seg->len * esz));
            c += seg->len * esz;
        } else if (type == RAY_SYM) {
            c += sym_cells_write(buf + c, seg);
        } else if (type == RAY_STR) {
            c += str_cells_write(buf + c, seg);
        } else if (type == RAY_LIST) {
            ray_t** elems = (ray_t**)ray_data(seg);
            for (int64_t i = 0; i < seg->len; i++) {
                int64_t child = ray_ser_raw(buf + c, elems[i]);
                if (child <= 0) return child;
                c += child;
            }
        } else return 0;
    }
    return c;
}

/* The column list of a parted table, laid out as ray_ser_raw lays out the
 * RAY_LIST of a flat table's columns. */
static int64_t ser_note_col_failure(ray_t* err);
static int64_t serde_parted_cols_size(ray_t* tbl) {
    ray_t* cl = ((ray_t**)ray_data(tbl))[1];   /* plain-table */
    for (int64_t c = 0; c < cl->len; c++) {   /* a column that fails to load fails the size */
        ray_t* col = ray_table_col_idx(tbl, c);
        if (col && RAY_IS_ERR(col)) return ser_note_col_failure(col);
    }
    serde_parted_t x;
    serde_parted_init(&x, tbl);
    int64_t size = 1 + 1 + 8;
    for (int64_t c = 0; c < x.ncols; c++) {
        ray_t* col = serde_pcol(&x, c);
        int64_t child = serde_col_is_parted(col) ? serde_parted_col_size(&x, col)
                                                 : ser_size(col);
        if (child <= 0) return child;
        size += child;
    }
    return size;
}

static int64_t serde_parted_cols_write(uint8_t* buf, ray_t* tbl) {
    serde_parted_t x;
    serde_parted_init(&x, tbl);
    ray_t* cols = ((ray_t**)ray_data(tbl))[1];   /* plain-table */
    buf[0] = (uint8_t)RAY_LIST;
    buf[1] = cols->attrs & RAY_SERDE_ATTR_WIRE_MASK;
    memcpy(buf + 2, &cols->len, 8);
    int64_t c = 1 + 1 + 8;
    for (int64_t i = 0; i < x.ncols; i++) {
        ray_t* col = serde_pcol(&x, i);
        int64_t child = serde_col_is_parted(col) ? serde_parted_col_write(buf + c, &x, col)
                                                 : ray_ser_raw(buf + c, col);
        if (child <= 0) return child;
        c += child;
    }
    return c;
}

/* --------------------------------------------------------------------------
 * ray_serde_size — calculate serialized size (excluding IPC header)
 * -------------------------------------------------------------------------- */

/* A column whose decode failed during the size phase: its code is kept here
 * (the message stays in the error slot) so ray_ser reports it as itself. */
static _Thread_local char g_ser_fail_code[8];

void ray_serde_fail_clear(void) { g_ser_fail_code[0] = '\0'; }
const char* ray_serde_fail_code(void) { return g_ser_fail_code[0] ? g_ser_fail_code : NULL; }
ray_t* ray_serde_fail_error(void) {
    if (!g_ser_fail_code[0]) return NULL;
    char code[8], msg[256];
    snprintf(code, sizeof code, "%s", g_ser_fail_code);
    snprintf(msg, sizeof msg, "%s", ray_error_msg() ? ray_error_msg() : "");
    return ray_error(code, "%s", msg);
}

/* Set when the size pass meets a process-local handle (an I64 atom with
 * any of RAY_HANDLE_ATTRS): its .i64 slot is a pointer into this process,
 * so it has no wire form. */
static _Thread_local bool g_ser_handle_hit = false;

static int64_t ser_note_handle(void) {
    g_ser_handle_hit = true;
    return 0;
}

/* The probe is a size pass of its own (ray_serde_size: its own memo, its
 * own budget), in probe mode: a shared part met again is not charged, so
 * the budget never stops the walk before a handle, and nothing carries
 * over to the next probe or the next size pass (#1627). */
static _Thread_local bool g_ser_uncharged;
bool ray_serde_charge_repeats(bool on) {
    bool was = !g_ser_uncharged;
    g_ser_uncharged = !on;
    return was;
}
bool ray_serde_holds_handle(ray_t* obj) {
    g_ser_handle_hit = false;
    bool was = ray_serde_charge_repeats(false);
    (void)ray_serde_size(obj);
    (void)ray_serde_charge_repeats(was);
    bool hit = g_ser_handle_hit;
    g_ser_handle_hit = false;
    g_ser_fail_code[0] = '\0';
    return hit;
}

static int64_t ser_note_col_failure(ray_t* err) {
    const char* code = ray_err_code(err);
    snprintf(g_ser_fail_code, sizeof g_ser_fail_code, "%s", code ? code : "domain");
    ray_error_free(err);
    return -1;
}

/* Wire size of a table's cols LIST, framed by hand: each column is read
 * through ray_table_col_idx, so an encoded column is serialized from its
 * cached materialization and no scratch table is built. */
static int64_t ser_table_cols_size(ray_t* tbl, ray_t* cols_list) {
    int64_t nc = cols_list ? cols_list->len : 0;
    int64_t size = 1 + 1 + 8;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_col_idx(tbl, c);
        if (col && RAY_IS_ERR(col)) return ser_note_col_failure(col);
        int64_t child = ser_size(col);
        if (child <= 0) return child;
        size += child;
    }
    return size;
}

/* The message an error record carries: the error's own (ray_err_msg), at
 * most UINT8_MAX bytes (the record's length byte).  It is fixed when the
 * error is made, so the size pass and the write pass read the same text
 * whatever is raised between them. */
static size_t ser_error_msg(ray_t* err, const char** out) {
    const char* msg = ray_err_msg(err);
    size_t len = msg ? strlen(msg) : 0;
    *out = msg;
    return len > UINT8_MAX ? UINT8_MAX : len;
}

/* ===== The trace record of an error (#1789) =====
 *
 * An error answered over IPC to a client that asked for them (the
 * handshake's RAY_IPC_CAP_ETRACE) carries the server's frames.  The record
 * follows the message: byte 7 of the code field, zero otherwise, is
 * RAY_SERDE_ERR_TRACE, and then
 *   count(1)                          entries, at most RAY_SERDE_TRACE_MAX
 *   per entry: kind(1), then
 *     kind 0, a frame: file_len(2) file(file_len) line(4) col(4)
 *     kind 1, {more: n}: n(4)         frames past the cap
 *     kind 2, {hidden: n}: n(4)       server-side frames a restricted
 *                                     server leaves out
 * Lengths and numbers are in the frame's byte order, as everything else.
 * Only a writer with the gate on (ray_serde_error_trace) writes it: an IPC
 * reply to such a client.  .ser, saved objects and the journal never do,
 * so a reader that does not know the record never meets one. */
#define RAY_SERDE_ERR_TRACE      0x01
#define RAY_SERDE_TRACE_MAX      18      /* 16 frames, a {hidden} and a {more} */
#define RAY_SERDE_TRACE_FILE_MAX 4096
enum { TRACE_FRAME = 0, TRACE_MORE = 1, TRACE_HIDDEN = 2 };

static _Thread_local bool g_ser_err_trace;

bool ray_serde_error_trace(bool on) {
    bool prev = g_ser_err_trace;
    g_ser_err_trace = on;
    return prev;
}

static int64_t trace_key(const char* name) { return ray_sym_intern(name, strlen(name)); }

/* The value of `key` in the dict `d`, borrowed, or NULL. */
static ray_t* trace_dict_at(ray_t* d, int64_t key) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT || key < 0) return NULL;
    int64_t i = ray_dict_find_sym(d, key);
    if (i < 0) return NULL;
    ray_t* vals = ray_dict_vals(d);
    if (!vals || vals->type != RAY_LIST || i >= vals->len) return NULL;
    return ((ray_t**)ray_data(vals))[i];
}

static uint32_t trace_u32(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || v->type != -RAY_I64 || v->i64 < 0) return 0;
    return v->i64 > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)v->i64;
}

/* Size of the trace record of `err` (0: none to write), and, with buf,
 * the record written there.  The entries come from the {file line col},
 * {more: n} and {hidden: n} dicts hung on the error; anything else in the
 * list is left out. */
static int64_t ser_error_trace(uint8_t* buf, ray_t* err) {
    ray_t* t = g_ser_err_trace ? ray_err_trace(err) : NULL;
    if (!t || t->type != RAY_LIST || t->len == 0) return 0;
    int64_t kfile = trace_key("file"), kline = trace_key("line"), kcol = trace_key("col");
    int64_t kmore = trace_key("more"), khidden = trace_key("hidden");
    int64_t at = 1, n = 0;
    ray_t** es = (ray_t**)ray_data(t);
    for (int64_t i = 0; i < t->len && n < RAY_SERDE_TRACE_MAX; i++) {
        ray_t* f = trace_dict_at(es[i], kfile);
        ray_t* m = trace_dict_at(es[i], kmore);
        ray_t* h = trace_dict_at(es[i], khidden);
        if (f && f->type == -RAY_STR) {
            size_t fl = ray_str_len(f);
            if (fl > RAY_SERDE_TRACE_FILE_MAX) fl = RAY_SERDE_TRACE_FILE_MAX;
            if (buf) {
                uint16_t l16 = (uint16_t)fl;
                uint32_t line = trace_u32(trace_dict_at(es[i], kline));
                uint32_t col = trace_u32(trace_dict_at(es[i], kcol));
                buf[at] = TRACE_FRAME;
                memcpy(buf + at + 1, &l16, 2);
                memcpy(buf + at + 3, ray_str_ptr(f), fl);
                memcpy(buf + at + 3 + fl, &line, 4);
                memcpy(buf + at + 7 + fl, &col, 4);
            }
            at += 1 + 2 + (int64_t)fl + 4 + 4;
        } else if (m || h) {
            if (buf) {
                uint32_t c = trace_u32(m ? m : h);
                buf[at] = m ? TRACE_MORE : TRACE_HIDDEN;
                memcpy(buf + at + 1, &c, 4);
            }
            at += 1 + 4;
        } else continue;
        n++;
    }
    if (n == 0) return 0;
    if (buf) buf[0] = (uint8_t)n;
    return at;
}

/* An error record: type(1) code(8) msg_len(1) msg, then the trace record
 * when there is one to write.  Its size, and with buf, the record. */
static int64_t ser_error(uint8_t* buf, ray_t* obj) {
    const char* msg = NULL;
    size_t msg_len = ser_error_msg(obj, &msg);
    int64_t head = 1 + 8 + 1 + (int64_t)msg_len;
    int64_t tr = ser_error_trace(buf ? buf + head : NULL, obj);
    if (buf) {
        buf[0] = (uint8_t)RAY_ERROR;
        memcpy(buf + 1, obj->sdata, 7);
        buf[8] = tr ? RAY_SERDE_ERR_TRACE : 0;
        buf[9] = (uint8_t)msg_len;
        if (msg_len) memcpy(buf + 10, msg, msg_len);
    }
    return head + tr;
}

/* A dict of `n` symbol keys and values (taken over); NULL on a failure,
 * everything released. */
static ray_t* trace_dict(const int64_t* keys, ray_t** vals, int n) {
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, n);
    ray_t* v = ray_list_new(n);
    bool ok = !RAY_IS_ERR(k) && !RAY_IS_ERR(v);
    for (int i = 0; i < n; i++) ok = ok && vals[i] && !RAY_IS_ERR(vals[i]) && keys[i] >= 0;
    if (!ok) {
        for (int i = 0; i < n; i++) {
            if (vals[i] && RAY_IS_ERR(vals[i])) ray_error_free(vals[i]);
            else if (vals[i]) ray_release(vals[i]);
        }
        if (RAY_IS_ERR(k)) ray_error_free(k); else ray_release(k);
        if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v);
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        ((int64_t*)ray_data(k))[i] = keys[i];
        ((ray_t**)ray_data(v))[i] = vals[i];
    }
    k->len = n;
    v->len = n;
    ray_t* d = ray_dict_new(k, v);   /* consumes both, failing too */
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }
    return d;
}

/* Read a trace record at buf (*len bytes left): the list of its entries
 * as dicts, owned, in *out (NULL when memory ran out: the error goes
 * without it).  An error for a record that is cut short or out of bounds:
 * every count and length is checked against the bounds and the bytes left
 * before anything is read or allocated. */
static ray_t* de_error_trace(uint8_t* buf, int64_t* len, ray_t** out) {
    *out = NULL;
    if (*len < 1) return ray_error("domain", "deserialize error: truncated trace record");
    int n = buf[0];
    if (n == 0 || n > RAY_SERDE_TRACE_MAX)
        return ray_error("domain", "deserialize error: trace record of %d entries, at most %d",
                         n, RAY_SERDE_TRACE_MAX);
    int64_t at = 1;
    /* The record is checked whole first, so a bad one allocates nothing. */
    for (int i = 0; i < n; i++) {
        if (*len - at < 1) return ray_error("domain", "deserialize error: truncated trace record");
        uint8_t kind = buf[at];
        if (kind == TRACE_FRAME) {
            if (*len - at < 3) return ray_error("domain", "deserialize error: truncated trace frame");
            uint16_t fl;
            memcpy(&fl, buf + at + 1, 2);
            if (fl > RAY_SERDE_TRACE_FILE_MAX)
                return ray_error("domain", "deserialize error: trace file name of %u bytes, at most %d",
                                 (unsigned)fl, RAY_SERDE_TRACE_FILE_MAX);
            if (*len - at < 3 + (int64_t)fl + 8)
                return ray_error("domain", "deserialize error: truncated trace frame");
            at += 3 + (int64_t)fl + 8;
        } else if (kind == TRACE_MORE || kind == TRACE_HIDDEN) {
            if (*len - at < 5) return ray_error("domain", "deserialize error: truncated trace marker");
            at += 5;
        } else {
            return ray_error("domain", "deserialize error: unknown trace entry kind %u", (unsigned)kind);
        }
    }
    int64_t kf[3] = { trace_key("file"), trace_key("line"), trace_key("col") };
    int64_t km = trace_key("more"), kh = trace_key("hidden");
    ray_t* list = ray_list_new(n);
    bool ok = !RAY_IS_ERR(list);
    int64_t p = 1;
    for (int i = 0; i < n; i++) {
        uint8_t kind = buf[p];
        ray_t* d = NULL;
        if (kind == TRACE_FRAME) {
            uint16_t fl;
            uint32_t line, col;
            memcpy(&fl, buf + p + 1, 2);
            memcpy(&line, buf + p + 3 + fl, 4);
            memcpy(&col, buf + p + 7 + fl, 4);
            if (ok) {
                ray_t* v[3] = { ray_str((const char*)buf + p + 3, fl),
                                ray_i64((int64_t)line), ray_i64((int64_t)col) };
                d = trace_dict(kf, v, 3);
            }
            p += 3 + (int64_t)fl + 8;
        } else {
            uint32_t c;
            memcpy(&c, buf + p + 1, 4);
            if (ok) {
                ray_t* v[1] = { ray_i64((int64_t)c) };
                d = trace_dict(kind == TRACE_MORE ? &km : &kh, v, 1);
            }
            p += 5;
        }
        if (ok && !d) ok = false;
        if (ok) { ((ray_t**)ray_data(list))[i] = d; list->len = i + 1; }
    }
    *len -= at;
    if (!ok) {
        if (RAY_IS_ERR(list)) ray_error_free(list); else ray_release(list);
        return NULL;
    }
    *out = list;
    return NULL;
}

/* What ser writes, de reads (#1591): ray_de_raw counts one level per
 * object it reads and refuses past RAY_DE_MAX_DEPTH, so the size and write
 * phases count the same way and refuse a value nested deeper, with a limit
 * error, instead of writing a frame no reader takes.  The walk also stops
 * at the thread's stack reserve, as de does: before this, a value nested
 * deeply enough at run time crashed every caller of ser, an IPC reply
 * included. */
#define RAY_DE_MAX_DEPTH 512
static _Thread_local int g_ser_depth = 0;
static int64_t serde_size_impl(ray_t* obj);
static int64_t ser_raw_impl(uint8_t* buf, ray_t* obj);
static int64_t ser_note_col_failure(ray_t* err);

/* Only a container recurses, so only a container is counted: de refuses
 * an object at nesting level 512 or deeper (the root is level 0), so a
 * container at level d is refused when d >= 512, or when it has children
 * (at level d + 1) and d >= 511.  An atom or vector costs nothing here.  A
 * level of ser costs little stack, so the stack is read every eighth. */
static inline bool ser_container(const ray_t* obj) {
    return obj && !RAY_IS_ERR(obj) && (obj->type == RAY_LIST || obj->type == RAY_DICT ||
                                        obj->type == RAY_TABLE || obj->type == RAY_LAMBDA);
}
static inline int ser_depth_limit(const ray_t* obj) {
    return (obj->type == RAY_LIST && obj->len == 0) ? RAY_DE_MAX_DEPTH : RAY_DE_MAX_DEPTH - 1;
}
/* The common case, inline: under the count and not a level that reads the stack. */
static inline bool ser_depth_fine(const ray_t* obj) {
    int d = g_ser_depth;
    return RAY_LIKELY(d < RAY_DE_MAX_DEPTH - 1 && (d & 7) != 7) || (d < ser_depth_limit(obj) && (d & 7) != 7);
}
static bool ser_too_deep(const ray_t* obj) {
    int limit = ser_depth_limit(obj);
    if (g_ser_depth < limit && ((g_ser_depth & 7) != 7 || !ray_stack_short()))
        return false;
    ray_t* e = g_ser_depth >= limit
        ? ray_error("limit", "serialize: value nested deeper than %d levels", RAY_DE_MAX_DEPTH)
        : ray_error("limit", "serialize: value nested too deep for this thread's stack");
    (void)ser_note_col_failure(e);
    return true;
}

static int64_t ser_size_body(ray_t* obj) {
    if (!ser_container(obj)) return serde_size_impl(obj);
    if (!ser_depth_fine(obj) && ser_too_deep(obj)) return -1;
    g_ser_depth++;
    int64_t r = serde_size_impl(obj);
    g_ser_depth--;
    return r;
}

/* The wire format writes a value out in full, a shared part again each
 * time it is met (#1627, ops/walkmemo.h).  The size pass, which is exact,
 * keeps each shared part's size the first time; a later visit is charged
 * that size, the bytes the write pass will write for it again, and is not
 * walked again, so the size pass stays linear in the distinct parts.  Past
 * RAY_DUP_BUDGET of such bytes the value is refused before any is written. */
static _Thread_local ray_walk_memo_t g_ser_memo;
static _Thread_local uint64_t g_ser_dup;
__attribute__((noinline)) static int64_t ser_size_shared(ray_t* obj) {
    /* only inside a size pass that ray_serde_size opened */
    RAY_WM_ASSERT(g_ser_memo.active && "ser_size outside ray_serde_size");
    uint64_t v;
    if (ray_wm_get(&g_ser_memo, obj, NULL, 0, &v)) {
        if (g_ser_uncharged) return (int64_t)v;   /* the probe, or a trusted save */
        g_ser_dup = g_ser_dup > UINT64_MAX - v ? UINT64_MAX : g_ser_dup + v;
        if (g_ser_dup > RAY_DUP_BUDGET)
            return ser_note_col_failure(ray_error("limit",
                "serialize: value repeats shared parts beyond 1 GiB of extra output"));
        return (int64_t)v;
    }
    int64_t r = ser_size_body(obj);
    if (r > 0) ray_wm_put(&g_ser_memo, obj, NULL, 0, (uint64_t)r);
    return r;
}

static int64_t ser_size(ray_t* obj) {
    if (obj && RAY_UNLIKELY(obj->rc != 1) && !RAY_IS_ERR(obj) &&
        (obj->type >= 0 ? obj->type < RAY_LAMBDA : obj->type == -RAY_STR))
        return ser_size_shared(obj);
    return ser_size_body(obj);
}

int64_t ray_serde_size(ray_t* obj) {
    if (RAY_UNLIKELY(!g_ser_memo.active)) {   /* the outermost size pass */
        ray_wm_begin(&g_ser_memo);
        g_ser_dup = 0;
        int64_t r = ser_size(obj);
        ray_wm_end(&g_ser_memo);
        return r;
    }
    return ser_size(obj);   /* inside a size pass (the size of a part): the same walk */
}

int64_t ray_ser_raw(uint8_t* buf, ray_t* obj) {
    if (!ser_container(obj)) return ser_raw_impl(buf, obj);
    if (!ser_depth_fine(obj) && ser_too_deep(obj)) return -1;
    g_ser_depth++;
    int64_t r = ser_raw_impl(buf, obj);
    g_ser_depth--;
    return r;
}

static int64_t serde_size_impl(ray_t* obj) {
    if (!obj) return 1; /* RAY_SERDE_NULL marker */
    if (RAY_IS_ERR(obj)) return ser_error(NULL, obj);
    if (RAY_IS_NULL(obj)) return 1; /* just the null type byte */

    int8_t type = obj->type;

    /* Atoms (negative type).  Format: type(1) + flags(1) + value-bytes.
     * `flags` carries the typed-null bit so a deserialize round-trip
     * restores 0Nl/0Nf/0Nd/0Nt etc. instead of decoding the zero-value
     * payload as a plain atom (see ray_typed_null / RAY_ATOM_IS_NULL). */
    if (type < 0) {
        int8_t base = -type;
        switch (base) {
        case RAY_BOOL:
        case RAY_U8:        return 1 + 1 + 1;
        case RAY_I16:       return 1 + 1 + 2;
        case RAY_I32:
        case RAY_DATE:
        case RAY_TIME:
        case RAY_F32:       return 1 + 1 + 4;
        case RAY_I64:
            if (obj->attrs & RAY_HANDLE_ATTRS) return ser_note_handle();
            return 1 + 1 + 8;
        case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_F64:       return 1 + 1 + 8;
        case RAY_GUID:      return 1 + 1 + 16;
        case RAY_SYM: {
            /* SYM ATOM: atoms are runtime-domain by design — global
             * resolution is correct (sym-domain Phase 2). */
            ray_t* s = ray_sym_str(obj->i64);
            if (s && RAY_UNLIKELY(ray_sym_has_nul(ray_str_ptr(s), ray_str_len(s))))
                return ser_sym_nul(ray_str_ptr(s), ray_str_len(s));
            return 1 + 1 + (s ? (int64_t)ray_str_len(s) : 0) + 1; /* +1 for null terminator */
        }
        case RAY_STR: {
            return 1 + 1 + 8 + (int64_t)ray_str_len(obj);
        }
        default: return 0;
        }
    }

    /* NULL object: type=LIST with len=0, but we check for actual NULL semantics */

    /* Vectors — format: type(1) + attrs(1) + len(8) + data.
     * Null state is sentinel-encoded in the payload — no bitmap region. */

    /* Overflow guard: worst case is GUID at 16 bytes/elem */
    if (obj->len > (INT64_MAX - 32) / 16) return -1;

    switch (type) {
    case RAY_BOOL:
    case RAY_U8:        return 1 + 1 + 8 + obj->len;
    case RAY_I16:       return 1 + 1 + 8 + obj->len * 2;
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:
    case RAY_F32:       return 1 + 1 + 8 + obj->len * 4;
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP:
    case RAY_F64:       return 1 + 1 + 8 + obj->len * 8;
    case RAY_GUID:      return 1 + 1 + 8 + obj->len * 16;
    case RAY_SYM: {
        int64_t cells = sym_cells_size(obj);
        return cells < 0 ? cells : 1 + 1 + 8 + cells;
    }
    case RAY_STR:       return 1 + 1 + 8 + str_cells_size(obj);
    case RAY_LIST: {
        int64_t size = 1 + 1 + 8;
        ray_t** elems = (ray_t**)ray_data(obj);
        for (int64_t i = 0; i < obj->len; i++) {
            int64_t child = ser_size(elems[i]);
            if (child <= 0) return child;
            size += child;
        }
        return size;
    }
    case RAY_TABLE: {
        /* type + attrs + schema(recursive) + cols(recursive RAY_LIST) */
        ray_t** slots = (ray_t**)ray_data(obj);
        int64_t schema = schema_names_serde_size(slots[0]);
        if (schema <= 0) return schema;
        int64_t cols = serde_table_is_parted(obj) ? serde_parted_cols_size(obj)
                                                  : ser_table_cols_size(obj, slots[1]);   /* plain-table */
        if (cols <= 0) return cols;
        return 1 + 1 + schema + cols;
    }
    case RAY_DICT: {
        /* type + attrs + keys(recursive) + vals(recursive) */
        ray_t** slots = (ray_t**)ray_data(obj);
        int64_t keys = ser_size(slots[0]);
        if (keys <= 0) return keys;
        int64_t vals = ser_size(slots[1]);   /* not-a-table */
        if (vals <= 0) return vals;
        return 1 + 1 + keys + vals;
    }
    case RAY_LAMBDA: {
        ray_t** slots = (ray_t**)ray_data(obj);
        int64_t params = ser_size(slots[0]);
        if (params <= 0) return params;
        int64_t body = ser_size(slots[1]);   /* not-a-table */
        if (body <= 0) return body;
        int64_t size = 1 + 1 + params + body;
        if (LAMBDA_CLOSURE(obj)) {
            int64_t closure = ser_size(LAMBDA_CLOSURE(obj));
            if (closure <= 0) return closure;
            size += closure;
        }
        return size;
    }
    case RAY_UNARY:
    case RAY_BINARY:
    case RAY_VARY: {
        /* Serialize by name: type + full NUL-terminated name.  The name is
         * the registered one, or a global's (serde_builtin_name), not the
         * object's 13-byte inline copy, so a long builtin name round-trips
         * instead of resolving to a truncated, non-existent name on decode. */
        size_t nlen;
        if (!serde_builtin_name(obj, &nlen)) return ser_fn_unnamed(obj);
        return 1 + (int64_t)nlen + 1; /* type + name + null terminator */
    }
    case RAY_ERROR:
        return ser_error(NULL, obj);   /* type + code + message (+ trace) */
    default:
        return 0;
    }
}

/* --------------------------------------------------------------------------
 * ray_ser_raw — serialize into buffer, returns bytes written
 * -------------------------------------------------------------------------- */

static int64_t ser_raw_impl(uint8_t* buf, ray_t* obj) {
    if (!obj) {
        buf[0] = RAY_SERDE_NULL;
        return 1;
    }
    if (RAY_IS_ERR(obj)) return ser_error(buf, obj);
    /* RAY_NULL_OBJ — ray_serde_size mirrors this with `return 1`.
     * Without this branch, ser_raw fell through to the vec path,
     * wrote `obj->type` (= 126 = RAY_SERDE_NULL on the wire) plus
     * vector-shape garbage, corrupting any frame that contained a
     * null result (e.g. a list response from a `(println ...)`
     * eval whose second element is the bare null sentinel). */
    if (RAY_IS_NULL(obj)) {
        buf[0] = RAY_SERDE_NULL;
        return 1;
    }

    int8_t type = obj->type;

    /* Atoms — format: type(1) + flags(1) + value-bytes.  `flags` bit 0
     * carries the typed-null marker (aux[0] & 1 on the source atom)
     * so (de (ser 0Nl)) roundtrips instead of decoding as plain 0. */
    if (type < 0) {
        if (ray_is_handle_atom(obj)) return 0;
        buf[0] = (uint8_t)type;
        buf++;
        uint8_t aflags = (uint8_t)(obj->aux[0] & 1);
        if (type == -RAY_SYM && (obj->attrs & ATTR_QUOTED))
            aflags |= ATTR_QUOTED;
        buf[0] = aflags;
        buf++;
        int8_t base = -type;
        switch (base) {
        case RAY_BOOL:
        case RAY_U8:
            buf[0] = obj->u8;
            return 1 + 1 + 1;
        case RAY_I16:
            memcpy(buf, &obj->i16, 2);
            return 1 + 1 + 2;
        case RAY_I32:
        case RAY_DATE:
        case RAY_TIME:
            memcpy(buf, &obj->i32, 4);
            return 1 + 1 + 4;
        case RAY_F32: {
            /* F32 atoms store the value in obj->f64 (see ray_f32 in
             * src/vec/atom.c).  Earlier code read &obj->i32 hoping
             * those bytes aliased the float — but f64 is 8 bytes, so
             * the low half is just the lsb of the double bit pattern,
             * not the float value.  Narrow explicitly. */
            float f = (float)obj->f64;
            memcpy(buf, &f, 4);
            return 1 + 1 + 4;
        }
        case RAY_I64:
        case RAY_TIMESPAN: case RAY_TIMESTAMP:
            memcpy(buf, &obj->i64, 8);
            return 1 + 1 + 8;
        case RAY_F64:
            memcpy(buf, &obj->f64, 8);
            return 1 + 1 + 8;
        case RAY_GUID: {
            /* GUID atom stored via obj pointer to 16-byte data */
            ray_t* gv = obj->obj;
            if (gv) memcpy(buf, ray_data(gv), 16);
            else    memset(buf, 0, 16);
            return 1 + 1 + 16;
        }
        case RAY_SYM: {
            /* SYM ATOM — runtime-domain by design, global resolution. */
            ray_t* s = ray_sym_str(obj->i64);
            if (s) {
                size_t slen = ray_str_len(s);
                memcpy(buf, ray_str_ptr(s), slen);
                buf[slen] = '\0';
                return 1 + 1 + (int64_t)slen + 1;
            }
            buf[0] = '\0';
            return 1 + 1 + 1;
        }
        case RAY_STR: {
            size_t slen = ray_str_len(obj);
            const char* p = ray_str_ptr(obj);
            if (!p) { p = ""; slen = 0; }
            int64_t n = (int64_t)slen;
            memcpy(buf, &n, 8);
            memcpy(buf + 8, p, slen);
            return 1 + 1 + 8 + (int64_t)slen;
        }
        default: return 0;
        }
    }

    /* Vectors and compound types */
    int64_t c;
    buf[0] = (uint8_t)type;
    buf++;

    /* Attrs byte: preserve HAS_NULLS; clear SLICE / ARENA (internal flags). */
    uint8_t wire_attrs = obj->attrs & (RAY_ATTR_HAS_NULLS);

    switch (type) {
    case RAY_BOOL:
    case RAY_U8: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        memcpy(buf, ray_data(obj), obj->len);
        c = 1 + 1 + 8 + obj->len;
        return c;
    }
    case RAY_I16: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        int64_t dsz = obj->len * 2;
        memcpy(buf, ray_data(obj), dsz);
        c = 1 + 1 + 8 + dsz;
        return c;
    }
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:
    case RAY_F32: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        int64_t dsz = obj->len * 4;
        memcpy(buf, ray_data(obj), dsz);
        c = 1 + 1 + 8 + dsz;
        return c;
    }
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP:
    case RAY_F64: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        int64_t dsz = obj->len * 8;
        memcpy(buf, ray_data(obj), dsz);
        c = 1 + 1 + 8 + dsz;
        return c;
    }
    case RAY_GUID: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        int64_t dsz = obj->len * 16;
        memcpy(buf, ray_data(obj), dsz);
        c = 1 + 1 + 8 + dsz;
        return c;
    }
    case RAY_SYM: {
        /* Cells resolve through THE VEC's domain (sym-domain Phase 2);
         * the wire format is unchanged — only the resolution source. */
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        return 1 + 1 + 8 + sym_cells_write(buf, obj);
    }

    case RAY_STR: {
        buf[0] = wire_attrs; buf++;
        memcpy(buf, &obj->len, 8); buf += 8;
        return 1 + 1 + 8 + str_cells_write(buf, obj);
    }

    case RAY_LIST: {
        buf[0] = (obj->attrs & RAY_SERDE_ATTR_WIRE_MASK) |
                 (g_serde_keep_marks ? (obj->attrs & RAY_SERDE_LIST_LITERAL) : 0);
        buf++;
        memcpy(buf, &obj->len, 8);
        buf += 8;
        ray_t** elems = (ray_t**)ray_data(obj);
        c = 0;
        for (int64_t i = 0; i < obj->len; i++) {
            int64_t child = ray_ser_raw(buf + c, elems[i]);
            if (child <= 0) return child;
            c += child;
        }
        return 1 + 1 + 8 + c;
    }

    case RAY_TABLE: {
        /* Layout: type + attrs + schema(recursive) + cols(recursive RAY_LIST) */
        buf[0] = obj->attrs & RAY_SERDE_ATTR_WIRE_MASK;
        buf++;
        ray_t** slots = (ray_t**)ray_data(obj);
        c = ser_schema_names(buf, slots[0]);     /* schema names as RAY_SYM vector */
        if (c <= 0) return c;
        int64_t cols;
        if (serde_table_is_parted(obj)) {                    /* cols (RAY_LIST) */
            cols = serde_parted_cols_write(buf + c, obj);
            if (cols <= 0) return cols;
        } else {
            /* cols LIST framed by hand, each column through ray_table_col_idx */
            ray_t* cl = slots[1];   /* plain-table */
            int64_t ncl = cl ? cl->len : 0;          /* NULL cols: 0 columns, as the size arm */
            uint8_t* lp = buf + c;
            lp[0] = (uint8_t)RAY_LIST;
            lp[1] = cl ? cl->attrs & RAY_SERDE_ATTR_WIRE_MASK : 0;
            memcpy(lp + 2, &ncl, 8);
            cols = 1 + 1 + 8;
            for (int64_t i = 0; i < ncl; i++) {
                ray_t* col = ray_table_col_idx(obj, i);
                if (col && RAY_IS_ERR(col)) { ray_error_free(col); return -1; }
                int64_t child = ray_ser_raw(lp + cols, col);
                if (child <= 0) return child;
                cols += child;
            }
        }
        c += cols;
        return 1 + 1 + c;
    }

    case RAY_DICT: {
        buf[0] = obj->attrs & RAY_SERDE_ATTR_WIRE_MASK;
        buf++;
        ray_t** slots = (ray_t**)ray_data(obj);
        c = ray_ser_raw(buf, slots[0]);
        if (c <= 0) return c;
        int64_t vals = ray_ser_raw(buf + c, slots[1]);   /* not-a-table */
        if (vals <= 0) return vals;
        c += vals;
        return 1 + 1 + c;
    }

    case RAY_LAMBDA: {
        buf[0] = (LAMBDA_CLOSURE(obj) ? RAY_SERDE_LAMBDA_HAS_CLOSURE : 0) |
                 ((obj->attrs & RAY_FN_LIB_CLEAN) ? RAY_SERDE_LAMBDA_LIB_CLEAN : 0) |
                 (g_serde_keep_marks && LAMBDA_TRUSTED(obj) ? RAY_SERDE_LAMBDA_TRUSTED : 0) |
                 (g_serde_keep_marks && (LAMBDA_TRUSTED(obj) & 1) ? RAY_SERDE_LAMBDA_TRUSTED_NAMED : 0);
        buf++;
        ray_t** slots = (ray_t**)ray_data(obj);
        c = ray_ser_raw(buf, slots[0]);     /* params */
        if (c <= 0) return c;
        int64_t body = ray_ser_raw(buf + c, slots[1]);   /* not-a-table */ /* body */
        if (body <= 0) return body;
        c += body;
        if (LAMBDA_CLOSURE(obj)) {
            int64_t closure = ray_ser_raw(buf + c, LAMBDA_CLOSURE(obj));
            if (closure <= 0) return closure;
            c += closure;
        }
        return 1 + 1 + c;
    }

    case RAY_UNARY:
    case RAY_BINARY:
    case RAY_VARY: {
        /* Serialize builtin by its full NUL-terminated name (the object only
         * inlines 13 bytes).  ray_serde_size reserves 1 + nlen + 1 the same
         * way, and refuses a function with no such name; the decoder
         * resolves a builtin's name to the registered builtin. */
        size_t nlen;
        const char* name = serde_builtin_name(obj, &nlen);
        if (!name) return -1;
        memcpy(buf, name, nlen);
        buf[nlen] = 0;
        return 1 + (int64_t)nlen + 1;
    }

    case RAY_ERROR:
        return ser_error(buf - 1, obj);   /* the record from its type byte */

    default:
        return 0;
    }
}

/* --------------------------------------------------------------------------
 * ray_de_raw — deserialize from buffer
 * -------------------------------------------------------------------------- */

/* Bound the recursion depth so a corrupted record encoding pathologically
 * deep nesting returns an error instead of overflowing the C stack.  Mirrors
 * the eval-depth ceiling (RAY_EVAL_MAX_DEPTH), and stops as it does at the
 * thread's stack reserve (ray_stack_short), whatever a level costs in this
 * build.  Thread-local: ray_de_raw may run on worker-pool threads.
 * (RAY_DE_MAX_DEPTH is defined above, beside ser's matching bound.) */
/* The scratch the decode of a sym vector of n cells dedupes in: the slot
 * count in *cap (a power of two at least 2n) and the bytes in *bytes, both
 * computed in 64 bits.  False when the bytes exceed `limit`, what the target
 * can address (SIZE_MAX), so on a 32-bit target a count whose size would wrap
 * is refused instead of sized short (#2647).  A wire count is at most 1e9; a
 * count past 2^40 is refused before it is sized. */
bool ray_serde_sym_scratch(uint64_t n, uint64_t limit, uint64_t* cap, uint64_t* bytes) {
    *cap = 16;
    *bytes = UINT64_MAX;
    if (n > ((uint64_t)1 << 40)) return false;
    while (*cap < n * 2) *cap <<= 1;
    uint64_t per = sizeof(uint32_t) + sizeof(const char*) + sizeof(size_t) + sizeof(int64_t);
    *bytes = *cap * sizeof(uint32_t) + n * per;
    return *bytes <= limit;
}

static _Thread_local int g_de_depth = 0;
static _Thread_local uint8_t g_de_wire_version = RAY_SERDE_WIRE_VERSION;
static _Thread_local uint64_t g_de_errors;   /* ray_serde_errors_read */
uint64_t ray_serde_errors_read(void) { return g_de_errors; }

static ray_t* de_raw_inner(uint8_t* buf, int64_t* len);

/* One part of a container: a list's element, a table's schema or columns,
 * a dict's keys or values, a lambda's parameters, body or closure.  The
 * null marker decodes to RAY_NULL_OBJ, so a C NULL here means the payload
 * ended before the part began: a frame cut short or a count that lies,
 * which is refused, not read as a null (#2649). */
static ray_t* de_part(uint8_t* buf, int64_t* len, const char* kind) {
    ray_t* r = ray_de_raw(buf, len);
    return r ? r : ray_error("domain", "deserialize %s: payload ends inside a %s", kind, kind);
}

ray_t* ray_de_raw(uint8_t* buf, int64_t* len) {
    if (g_de_depth >= RAY_DE_MAX_DEPTH)
        return ray_error("domain", "deserialize: nesting exceeds max depth %lld", (long long)RAY_DE_MAX_DEPTH);
    if (ray_stack_short())
        return ray_error("domain", "deserialize: nesting too deep for this thread's stack");
    g_de_depth++;
    ray_t* r = de_raw_inner(buf, len);
    g_de_depth--;
    return r;
}

ray_t* ray_de_raw_version(uint8_t* buf, int64_t* len, uint8_t version) {
    if (!ray_serde_wire_version_supported(version))
        return ray_error("version", "serde wire version %u is unsupported", (unsigned)version);
    uint8_t previous = g_de_wire_version;
    g_de_wire_version = version;
    ray_t* r = ray_de_raw(buf, len);
    g_de_wire_version = previous;
    return r;
}

static ray_t* de_raw_inner(uint8_t* buf, int64_t* len) {
    if (*len < 1) return NULL;

    int8_t type = (int8_t)buf[0];
    buf++;
    (*len)--;

    /* Null */
    if ((uint8_t)type == RAY_SERDE_NULL) return RAY_NULL_OBJ;

    /* Atoms — read 1-byte flags (typed-null bit) before the value.  If
     * the null bit is set we always return ray_typed_null(type) regardless
     * of the value bytes, which are still read/skipped to keep the buffer
     * position in sync with the serialized length. */
    if (type < 0) {
        if (*len < 1) return ray_error("domain", "deserialize atom: truncated buffer reading flags byte for %s", ray_type_name(type));
        uint8_t aflags = buf[0];
        buf++; (*len)--;
        bool is_null = (aflags & 1) != 0;
        int8_t base = -type;
        switch (base) {
        case RAY_BOOL:
            if (*len < 1) return ray_error("domain", "deserialize atom: truncated bool, need 1 byte");
            (*len)--;
            return is_null ? ray_typed_null(type) : ray_bool(buf[0]);
        case RAY_U8:
            if (*len < 1) return ray_error("domain", "deserialize atom: truncated u8, need 1 byte");
            (*len)--;
            return is_null ? ray_typed_null(type) : ray_u8(buf[0]);
        case RAY_I16:
            if (*len < 2) return ray_error("domain", "deserialize atom: truncated i16, need 2 bytes");
            { int16_t v; memcpy(&v, buf, 2); *len -= 2;
              return is_null ? ray_typed_null(type) : ray_i16(v); }
        case RAY_I32:
            if (*len < 4) return ray_error("domain", "deserialize atom: truncated i32, need 4 bytes");
            { int32_t v; memcpy(&v, buf, 4); *len -= 4;
              return is_null ? ray_typed_null(type) : ray_i32(v); }
        case RAY_DATE:
            if (*len < 4) return ray_error("domain", "deserialize atom: truncated date, need 4 bytes");
            { int32_t v; memcpy(&v, buf, 4); *len -= 4;
              return is_null ? ray_typed_null(type) : ray_date((int64_t)v); }
        case RAY_TIME:
            if (*len < 4) return ray_error("domain", "deserialize atom: truncated time, need 4 bytes");
            { int32_t v; memcpy(&v, buf, 4); *len -= 4;
              return is_null ? ray_typed_null(type) : ray_time((int64_t)v); }
        case RAY_F32:
            if (*len < 4) return ray_error("domain", "deserialize atom: truncated f32, need 4 bytes");
            { float v; memcpy(&v, buf, 4); *len -= 4;
              /* a raw infinity is the float null (#1769) */
              return is_null || __builtin_isinf(v) ? ray_typed_null(-RAY_F32)
                             : ray_f32(v); }
        case RAY_I64:
            if (*len < 8) return ray_error("domain", "deserialize atom: truncated i64, need 8 bytes");
            { int64_t v; memcpy(&v, buf, 8); *len -= 8;
              return is_null ? ray_typed_null(type) : ray_i64(v); }
        case RAY_TIMESPAN: case RAY_TIMESTAMP:
            if (*len < 8) return ray_error("domain", "deserialize atom: truncated timestamp, need 8 bytes");
            { int64_t v; memcpy(&v, buf, 8); *len -= 8;
              return is_null ? ray_typed_null(type) : (type == -RAY_TIMESPAN ? ray_timespan(v) : ray_timestamp(v)); }
        case RAY_F64:
            if (*len < 8) return ray_error("domain", "deserialize atom: truncated f64, need 8 bytes");
            { double v; memcpy(&v, buf, 8); *len -= 8;
              /* a raw infinity is the float null (#1769) */
              return is_null || __builtin_isinf(v) ? ray_typed_null(type) : ray_f64(v); }
        case RAY_GUID:
            if (*len < 16) return ray_error("domain", "deserialize atom: truncated guid, need 16 bytes");
            *len -= 16;
            return is_null ? ray_typed_null(type) : ray_guid(buf);
        case RAY_SYM: {
            size_t slen = safe_strlen(buf, *len);
            if ((int64_t)slen >= *len) return ray_error("domain", "deserialize atom: unterminated sym, no NUL within %lld bytes", (long long)*len);
            *len -= (int64_t)slen + 1;
            if (is_null) return ray_typed_null(type);
            /* Decode interns into the GLOBAL table: atoms are
             * runtime-domain by design (sym-domain Phase 2 — correct). */
            int64_t id = ray_sym_intern((const char*)buf, slen);
            ray_t* s = ray_sym(id);
            if (s && !RAY_IS_ERR(s) && (aflags & ATTR_QUOTED))
                s->attrs |= ATTR_QUOTED;
            return s;
        }
        case RAY_STR: {
            if (*len < 8) return ray_error("domain", "deserialize atom: truncated str length prefix, need 8 bytes");
            int64_t slen; memcpy(&slen, buf, 8);
            buf += 8; *len -= 8;
            if (*len < slen || slen < 0) return ray_error("domain", "deserialize atom: str length %lld out of range for %lld remaining bytes", (long long)slen, (long long)*len);
            *len -= slen;
            if (is_null) return ray_typed_null(type);
            return ray_str((const char*)buf, (size_t)slen);
        }
        default:
            return ray_error("type", "deserialize atom: unknown atom type %lld", (long long)type);
        }
    }

    /* Vectors and compounds */
    int64_t l;

    switch (type) {
    case RAY_BOOL:
    case RAY_U8:
    case RAY_I16:
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:
    case RAY_F32:
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP:
    case RAY_F64:
    case RAY_GUID: {
        if (*len < 9) return ray_error("domain", "deserialize vector: truncated %s header, need 9 bytes (attr+len)", ray_type_name(type));
        uint8_t attrs = buf[0];
        buf++;
        memcpy(&l, buf, 8);
        buf += 8;
        *len -= 9;

        if (l < 0 || l > 1000000000) return ray_error("domain", "deserialize vector: %s length %lld out of range", ray_type_name(type), (long long)l);

        uint8_t esz = ray_type_sizes[type];
        int64_t data_bytes = l * esz;
        if (*len < data_bytes) return ray_error("domain", "deserialize vector: truncated %s data, need %lld bytes, have %lld", ray_type_name(type), (long long)data_bytes, (long long)*len);

        ray_t* vec = ray_vec_from_raw(type, buf, l);
        if (!vec || RAY_IS_ERR(vec)) return vec;
        buf += data_bytes;
        *len -= data_bytes;

        if (attrs & RAY_ATTR_HAS_NULLS) vec->attrs |= RAY_ATTR_HAS_NULLS;
        /* a raw infinity from the wire or a file is the float null (#1769) */
        if (type == RAY_F64 || type == RAY_F32) ray_vec_float_noinf(vec, 0, l);
        return vec;
    }

    case RAY_SYM: {
        if (*len < 9) return ray_error("domain", "deserialize sym vector: truncated header, need 9 bytes (attr+len)");
        uint8_t attrs = buf[0];
        buf++;
        memcpy(&l, buf, 8);
        buf += 8;
        *len -= 9;

        if (l < 0 || l > 1000000000) return ray_error("domain", "deserialize sym vector: length %lld out of range", (long long)l);
        /* Every element occupies at least one wire byte (its NUL), so a
         * declared count larger than the bytes left cannot be real — reject
         * it BEFORE allocating so a tiny frame can't force a huge alloc. */
        if (l > *len) return ray_error("domain", "deserialize sym vector: length %lld exceeds %lld remaining bytes", (long long)l, (long long)*len);
        uint64_t cap64, work64;
        if (!ray_serde_sym_scratch((uint64_t)l, SIZE_MAX, &cap64, &work64))
            return ray_error("limit", "deserialize sym vector: %lld cells need %llu bytes of scratch, more than this target addresses", (long long)l, (unsigned long long)work64);

        /* Decode interns each string into the GLOBAL table and builds a
         * W64 runtime-domain vec — correct: a freshly materialized wire
         * object lives in the runtime's id space (sym-domain Phase 2). */
        ray_t* vec = ray_vec_new(RAY_SYM, l);
        if (!vec || RAY_IS_ERR(vec)) return vec;
        vec->len = l;
        int64_t* ids = (int64_t*)ray_data(vec);
        if (l > 0) {
            /* Interning cell by cell takes the global sym lock once per row,
             * so a column of two distinct values still pays l full interns.
             * Instead: dedupe lock-free, then intern the distinct strings
             * once, under a single lock. */
            size_t cap = (size_t)cap64;      /* both fit: checked above */
            size_t nd_max = (size_t)l;
            size_t work_sz = (size_t)work64;
            uint8_t* work = (uint8_t*)ray_alloc_raw(work_sz);
            if (!work) {
                vec->len = 0;
                ray_release(vec);
                return ray_error("oom", "deserialize sym vector: scratch alloc failed");
            }
            /* slots holds distinct-index + 1, so 0 means "empty bucket".
             * nd <= l <= 1e9 (range-checked above), so 32 bits suffice, and
             * only this region needs zeroing — the d_* arrays are written
             * before they are read.  cap is a power of two, so the 8-byte
             * arrays that follow stay 8-byte aligned; the 4-byte hashes go
             * last so alignment holds whatever nd_max is. */
            memset(work, 0, cap * sizeof(uint32_t));
            uint32_t*    slots  = (uint32_t*)work;
            uint8_t*     cur    = work + cap * sizeof(uint32_t);
            const char** d_str  = (const char**)cur; cur += nd_max * sizeof(const char*);
            size_t*      d_len  = (size_t*)cur;      cur += nd_max * sizeof(size_t);
            int64_t*     d_id   = (int64_t*)cur;     cur += nd_max * sizeof(int64_t);
            uint32_t*    d_hash = (uint32_t*)cur;
            int64_t      nd     = 0;

            /* Pass 1, lock-free: delimit and hash every cell, dedupe into a
             * local open-addressing table.  ids[i] temporarily holds the
             * cell's distinct index. */
            for (int64_t i = 0; i < l; i++) {
                size_t slen = safe_strlen(buf, *len);
                if ((int64_t)slen >= *len) {
                    ray_free_raw(work);
                    vec->len = 0;
                    ray_release(vec);
                    return ray_error("domain", "deserialize sym vector: unterminated sym at index %lld, no NUL within %lld bytes", (long long)i, (long long)*len);
                }
                uint32_t h = (uint32_t)ray_hash_bytes((const char*)buf, slen);
                size_t   s = h & (cap - 1);
                int64_t  e;
                for (;;) {
                    uint32_t v = slots[s];
                    if (v == 0) {
                        e = nd++;
                        d_hash[e] = h;
                        d_str[e]  = (const char*)buf;
                        d_len[e]  = slen;
                        slots[s]  = (uint32_t)(e + 1);
                        break;
                    }
                    e = (int64_t)v - 1;
                    if (d_hash[e] == h && d_len[e] == slen &&
                        memcmp(d_str[e], buf, slen) == 0) break;
                    s = (s + 1) & (cap - 1);
                }
                ids[i] = e;
                buf += slen + 1;
                *len -= (int64_t)slen + 1;
            }

            /* Pass 2: one lock, one probe per distinct string. */
            if (ray_sym_intern_batch(d_hash, d_str, d_len, nd, d_id) < 0) {
                ray_free_raw(work);
                vec->len = 0;
                ray_release(vec);
                return ray_error("oom", "deserialize sym vector: intern failed");
            }

            /* Pass 3: distinct index -> sym id. */
            for (int64_t i = 0; i < l; i++) ids[i] = d_id[ids[i]];
            ray_free_raw(work);
        }

        if (attrs & RAY_ATTR_HAS_NULLS) vec->attrs |= RAY_ATTR_HAS_NULLS;
        return vec;
    }

    case RAY_STR: {
        if (*len < 9) return ray_error("domain", "deserialize str vector: truncated header, need 9 bytes (attr+len)");
        uint8_t attrs = buf[0];
        buf++;
        memcpy(&l, buf, 8);
        buf += 8;
        *len -= 9;

        if (l < 0 || l > 1000000000) return ray_error("domain", "deserialize str vector: length %lld out of range", (long long)l);
        /* Each element carries at least an 8-byte length prefix, so more
         * elements than remaining bytes is impossible — bound the up-front
         * allocation to the actual input size. */
        if (l > *len) return ray_error("domain", "deserialize str vector: length %lld exceeds %lld remaining bytes", (long long)l, (long long)*len);

        /* Build STR vector by appending each string via ray_str_vec_append */
        ray_t* vec = ray_vec_new(RAY_STR, l);
        if (!vec || RAY_IS_ERR(vec)) return vec;
        vec->len = 0;
        for (int64_t i = 0; i < l; i++) {
            if (*len < 8) { ray_release(vec); return ray_error("domain", "deserialize str vector: truncated element length prefix at index %lld, need 8 bytes", (long long)i); }
            int64_t slen; memcpy(&slen, buf, 8);
            buf += 8; *len -= 8;
            if (*len < slen || slen < 0) { ray_release(vec); return ray_error("domain", "deserialize str vector: element length %lld at index %lld out of range for %lld remaining bytes", (long long)slen, (long long)i, (long long)*len); }
            ray_t* nv = ray_str_vec_append(vec, (const char*)buf, (size_t)slen);
            if (!nv || RAY_IS_ERR(nv)) { ray_release(vec); return nv ? nv : ray_error("oom", NULL); }
            vec = nv;
            buf += slen;
            *len -= slen;
        }

        if (attrs & RAY_ATTR_HAS_NULLS) vec->attrs |= RAY_ATTR_HAS_NULLS;
        return vec;
    }

    case RAY_LIST: {
        if (*len < 9) return ray_error("domain", "deserialize list: truncated header, need 9 bytes (attr+len)");
        uint8_t list_attrs = buf[0];
        buf++;
        memcpy(&l, buf, 8);
        buf += 8;
        *len -= 9;

        if (l < 0 || l > 1000000000) return ray_error("domain", "deserialize list: length %lld out of range", (long long)l);
        /* Each element serializes to at least one wire byte (its type tag),
         * so a declared count above the remaining byte count is impossible —
         * reject before allocating l pointers. */
        if (l > *len) return ray_error("domain", "deserialize list: length %lld exceeds %lld remaining bytes", (long long)l, (long long)*len);

        if ((uint64_t)l > SIZE_MAX / sizeof(ray_t*))
            return ray_error("limit", "deserialize list: %lld elements need more memory than this target addresses", (long long)l);
        ray_t* list = ray_alloc((size_t)l * sizeof(ray_t*));
        /* a failed allocation is oom: a C NULL from here would read as a
         * payload that ends inside the container around it (#2649) */
        if (!list || RAY_IS_ERR(list)) return list ? list : ray_error("oom", NULL);
        list->type = RAY_LIST;
        list->attrs = (list_attrs & RAY_SERDE_ATTR_WIRE_MASK) |
                      (g_serde_keep_marks ? (list_attrs & RAY_SERDE_LIST_LITERAL) : 0);
        list->len = l;
        ray_t** elems = (ray_t**)ray_data(list);

        int64_t saved = *len;
        for (int64_t i = 0; i < l; i++) {
            /* A null element, as the result of a (println ...) in an IPC
             * VERBOSE reply [captured_str, result], arrives as the null
             * marker and decodes to RAY_NULL_OBJ; only a payload that ends
             * before the element is an error (#2649). */
            elems[i] = ray_de_raw(buf + (saved - *len), len);
            if (!elems[i])
                elems[i] = ray_error("domain", "deserialize list: payload ends inside a list, at element %lld of %lld", (long long)i, (long long)l);
            if (RAY_IS_ERR(elems[i])) {
                /* Clean up already-deserialized elements */
                for (int64_t j = 0; j < i; j++) ray_release(elems[j]);
                list->len = 0;
                ray_release(list);
                return elems[i];
            }
        }
        return list;
    }

    case RAY_TABLE: {
        if (*len < 1) return ray_error("domain", "deserialize table: truncated buffer reading attr byte");
        /* uint8_t tbl_attrs = buf[0]; — tables rebuild attrs via ray_table_add_col */
        buf++;
        *len -= 1;

        int64_t saved = *len;
        /* Deserialize schema (I64 vector of sym IDs) */
        ray_t* schema = de_part(buf, len, "table");
        if (!schema || RAY_IS_ERR(schema)) return schema;

        /* Deserialize columns (as LIST) */
        ray_t* cols = de_part(buf + (saved - *len), len, "table");
        if (!cols || RAY_IS_ERR(cols)) {
            ray_release(schema);
            return cols;
        }

        /* Reconstruct table */
        if (cols->type != RAY_LIST ||
            (schema->type != RAY_I64 && schema->type != RAY_SYM)) {
            ray_t* e = ray_error("domain", "deserialize table: expected list columns and i64/sym schema, got cols %s schema %s", ray_type_name(cols->type), ray_type_name(schema->type));
            ray_release(schema);
            ray_release(cols);
            return e;
        }

        /* Schema names and columns must be 1:1.  The build loop below is
         * bounded by min(cols->len, schema->len), so a crafted frame with a
         * shorter schema (or more columns) would otherwise be accepted as a
         * silently truncated table instead of being rejected. */
        if (schema->len != cols->len) {
            ray_t* e = ray_error("domain", "deserialize table: schema/column count mismatch (%lld names, %lld columns)", (long long)schema->len, (long long)cols->len);
            ray_release(schema);
            ray_release(cols);
            return e;
        }

        int64_t ncols = cols->len;
        ray_t* tbl = ray_table_new(ncols);
        if (!tbl || RAY_IS_ERR(tbl)) {
            ray_release(schema);
            ray_release(cols);
            return tbl;
        }

        void* name_data = ray_data(schema);
        ray_t** col_ptrs = (ray_t**)ray_data(cols);
        for (int64_t i = 0; i < ncols; i++) {   /* ncols == schema->len (guarded above) */
            int64_t name_id = (schema->type == RAY_I64)
                ? ((int64_t*)name_data)[i]
                : ray_read_sym(name_data, i, RAY_SYM, schema->attrs);
            /* A legacy numeric schema carries raw ids: each must be a name
             * of the sym table (#2648), and none may be a query's private
             * column id (table/sym.h), which no name can reach. */
            if (schema->type == RAY_I64 &&
                (name_id < 0 || name_id >= (int64_t)ray_sym_count() ||
                 ray_sym_is_private(name_id))) {
                ray_release(tbl);
                ray_release(schema);
                ray_release(cols);
                return ray_error("domain", "deserialize table: column name %lld is not a symbol",
                                 (long long)name_id);
            }
            ray_t* new_tbl = ray_table_add_col(tbl, name_id, col_ptrs[i]);
            if (!new_tbl || RAY_IS_ERR(new_tbl)) {
                ray_release(schema);
                ray_release(cols);
                return new_tbl;
            }
            tbl = new_tbl;
        }

        ray_t* shape_err = ray_table_validate_rectangular(tbl, "deserialize table");
        if (!shape_err) shape_err = ray_table_names_check(tbl, "deserialize table");
        if (shape_err) {
            ray_release(tbl);
            ray_release(schema);
            ray_release(cols);
            return shape_err;
        }

        ray_release(schema);
        ray_release(cols);
        return tbl;
    }

    case RAY_DICT: {
        if (*len < 1) return ray_error("domain", "deserialize dict: truncated buffer reading attr byte");
        uint8_t dict_attrs = buf[0];
        buf++;
        *len -= 1;

        int64_t saved = *len;
        ray_t* keys = de_part(buf, len, "dict");
        if (!keys || RAY_IS_ERR(keys)) return keys;

        ray_t* vals = de_part(buf + (saved - *len), len, "dict");
        if (!vals || RAY_IS_ERR(vals)) {
            ray_release(keys);
            return vals;
        }

        /* One value per key: a dict probe finds a key index in [0, keys->len)
         * and reads the value at that index, so a crafted dict with more keys
         * than values would index the value block out of bounds (OOB
         * read/release).  vals may be a LIST of column vectors or a flat value
         * vector — either way its length must equal keys->len. */
        if (keys->len != vals->len) {
            ray_t* e = ray_error("domain", "deserialize dict: key/value count mismatch (%lld keys, %lld values)", (long long)keys->len, (long long)vals->len);
            ray_release(keys);
            ray_release(vals);
            return e;
        }
        ray_t* key_err = ray_dict_keys_check(keys, "deserialize dict");
        if (key_err) {
            ray_release(keys);
            ray_release(vals);
            return key_err;
        }

        /* Build dict: alloc with 2 slots */
        ray_t* dict = ray_alloc(2 * sizeof(ray_t*));
        if (!dict || RAY_IS_ERR(dict)) {
            ray_release(keys);
            ray_release(vals);
            return dict ? dict : ray_error("oom", NULL);
        }
        dict->type = RAY_DICT;
        dict->attrs = dict_attrs & RAY_SERDE_ATTR_WIRE_MASK;
        dict->len = 2;
        ((ray_t**)ray_data(dict))[0] = keys;
        ((ray_t**)ray_data(dict))[1] = vals;   /* not-a-table */
        return dict;
    }

    case RAY_LAMBDA: {
        if (*len < 1) return ray_error("domain", "deserialize lambda: truncated buffer reading attr byte");
        uint8_t lam_attrs = buf[0];
        buf++;
        *len -= 1;

        int64_t saved = *len;
        ray_t* params = de_part(buf, len, "lambda");
        if (!params || RAY_IS_ERR(params)) return params;

        ray_t* body = de_part(buf + (saved - *len), len, "lambda");
        if (!body || RAY_IS_ERR(body)) {
            ray_release(params);
            return body;
        }

        ray_t* closure = NULL;
        if (lam_attrs & RAY_SERDE_LAMBDA_HAS_CLOSURE) {
            closure = de_part(buf + (saved - *len), len, "lambda");
            if (!closure || RAY_IS_ERR(closure)) {
                ray_release(params);
                ray_release(body);
                return closure;
            }
            ray_t* ck = closure->type == RAY_DICT ? ray_dict_keys(closure) : NULL;
            ray_t* cv = closure->type == RAY_DICT ? ray_dict_vals(closure) : NULL;
            if (!ck || !cv || ck->type != RAY_SYM || cv->type != RAY_LIST || ck->len != cv->len) {
                ray_release(params);
                ray_release(body);
                ray_release(closure);
                return ray_error("type", "deserialize lambda: closure must be a dict of SYM keys to a LIST of values");
            }
        }

        /* Build lambda with the layout eval.c uses; the row-provenance
         * slots stay empty, they never travel. */
        ray_t* lambda = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
        if (!lambda || RAY_IS_ERR(lambda)) {
            ray_release(params);
            ray_release(body);
            ray_release(closure);
            return lambda ? lambda : ray_error("oom", NULL);
        }
        lambda->type = RAY_LAMBDA;
        lambda->attrs = 0;
        lambda->len = 0;
        memset(ray_data(lambda), 0, LAMBDA_SLOTS * sizeof(ray_t*));
        ((ray_t**)ray_data(lambda))[0] = params;
        ((ray_t**)ray_data(lambda))[1] = body;   /* not-a-table */
        LAMBDA_CLOSURE(lambda) = closure;
        /* The sender kept only the captures the closure can reach, every
         * one when it may read names at run time (#2785): its body binds
         * every capture it brings. */
        if (closure) lambda->attrs |= RAY_FN_CAPALL;
        if (lam_attrs & RAY_SERDE_LAMBDA_LIB_CLEAN) lambda->attrs |= RAY_FN_LIB_CLEAN;
        if (closure) ray_closure_note();
        else ray_closure_note_text(body);
        if (g_serde_keep_marks && (lam_attrs & RAY_SERDE_LAMBDA_TRUSTED)) {
            if (ray_eval_lambda_trust(lambda, -1) && (lam_attrs & RAY_SERDE_LAMBDA_TRUSTED_NAMED))
                LAMBDA_TRUSTED(lambda) |= 1;
        }
        return lambda;
    }

    case RAY_UNARY:
    case RAY_BINARY:
    case RAY_VARY: {
        /* Deserialize builtin by name: read null-terminated string.  A
         * builtin's registered name is that builtin, however the receiver
         * has rebound it (#3043); any other name is looked up among the
         * globals only, as the sender chose it (a local of the same name
         * does not stand for it). */
        size_t nlen = safe_strlen(buf, *len);
        if ((int64_t)nlen >= *len) return ray_error("domain", "deserialize builtin: unterminated name, no NUL within %lld bytes", (long long)*len);
        int64_t sym = ray_sym_intern((const char*)buf, nlen);
        ray_t* fn = ray_env_registered_builtin(sym);
        if (!fn) fn = ray_env_global_path(sym);
        if (!fn) return ray_error("name", "deserialize builtin: '%s' not in global environment", (const char*)buf);
        *len -= (int64_t)nlen + 1;
        ray_retain(fn);
        return fn;
    }

    case RAY_ERROR: {
        if (g_de_wire_version < RAY_SERDE_ERROR_MESSAGE_VERSION) {
            if (*len < 8)
                return ray_error("domain", "deserialize error: truncated error code, need 8 bytes");
            char code[9];
            memcpy(code, buf, 8);
            code[8] = '\0';
            *len -= 8;
            return ray_error(code, NULL);
        }
        if (*len < 9) return ray_error("domain", "deserialize error: truncated error record, need at least 9 bytes");
        /* A well-formed writer NUL-terminates the 8-byte code field (byte
         * 7 == 0), but a corrupt or hostile frame may fill all 8 bytes.
         * Copy into a bounded, always-terminated buffer so ray_error's
         * strlen cannot read past the field. */
        char code[9];
        memcpy(code, buf, 8);
        uint8_t eflags = (uint8_t)code[7];   /* RAY_SERDE_ERR_TRACE, or 0 */
        code[7] = '\0';
        code[8] = '\0';
        if (eflags & ~RAY_SERDE_ERR_TRACE)
            return ray_error("domain", "deserialize error: unknown error record flags 0x%02x", (unsigned)eflags);
        uint8_t msg_len = buf[8];
        if (*len - 9 < (int64_t)msg_len)
            return ray_error("domain", "deserialize error: truncated message, need %u bytes", (unsigned)msg_len);
        int64_t rest = *len - 9 - (int64_t)msg_len;
        ray_t* trace = NULL;
        if (eflags & RAY_SERDE_ERR_TRACE) {
            ray_t* bad = de_error_trace(buf + 9 + msg_len, &rest, &trace);
            if (bad) return bad;
        }
        ray_t* err = msg_len
            ? ray_error(code, "%.*s", (int)msg_len, (const char*)buf + 9)
            : ray_error(code, NULL);
        ray_err_set_trace(err, trace);   /* RAY_OOM_OBJ releases it */
        g_de_errors++;
        *len = rest;
        return err;
    }

    default:
        return ray_error("type", "deserialize: unknown wire type %lld", (long long)type);
    }
}

/* --------------------------------------------------------------------------
 * ray_ser — top-level: serialize with IPC header
 * -------------------------------------------------------------------------- */

ray_t* ray_ser(ray_t* obj) {
    bool owned = false;
    if (ray_is_lazy(obj)) {
        ray_retain(obj);
        obj = ray_lazy_materialize(obj); /* consumes the retain */
        if (RAY_IS_ERR(obj)) return obj;
        owned = true;
    }

    g_ser_fail_code[0] = '\0';
    int64_t payload = ray_serde_size(obj);
    if (payload < 0 && g_ser_fail_code[0]) {      /* an encoded column failed to decode */
        char code[8], msg[256];
        snprintf(code, sizeof code, "%s", g_ser_fail_code);
        snprintf(msg, sizeof msg, "%s", ray_error_msg() ? ray_error_msg() : "");
        if (owned) ray_release(obj);
        return ray_error(code, "%s", msg);
    }
    if (payload <= 0) {
        ray_t* e = ray_error("domain", payload < 0
            ? "serialize: payload size overflow"
            : "serialize: zero serialized size for %s", ray_type_name(obj->type));
        if (owned) ray_release(obj);
        return e;
    }

    int64_t total = (int64_t)sizeof(ray_ipc_header_t) + payload;
    ray_t* buf = ray_vec_new(RAY_U8, total);
    if (!buf || RAY_IS_ERR(buf)) {
        if (owned) ray_release(obj);
        return buf;
    }
    buf->len = total;

    ray_ipc_header_t* hdr = (ray_ipc_header_t*)ray_data(buf);
    hdr->prefix  = RAY_SERDE_PREFIX;
    hdr->version = RAY_SERDE_WIRE_VERSION;
    hdr->flags   = 0;
    hdr->endian  = RAY_SERDE_ENDIAN;
    hdr->msgtype = 0;
    hdr->size    = payload;

    int64_t written = ray_ser_raw((uint8_t*)ray_data(buf) + sizeof(ray_ipc_header_t), obj);
    if (written != payload) {
        ray_t* e = ray_error("domain", "serialize: ray_ser_raw wrote %lld of %lld bytes for %s",
                             (long long)written, (long long)payload, ray_type_name(obj->type));
        ray_release(buf);
        if (owned) ray_release(obj);
        return e;
    }

    if (owned) ray_release(obj);
    return buf;
}

/* --------------------------------------------------------------------------
 * ray_de — top-level: deserialize from U8 vector
 * -------------------------------------------------------------------------- */

ray_t* ray_de(ray_t* bytes) {
    if (!bytes || RAY_IS_ERR(bytes)) return ray_error("type", "deserialize: input must be a u8 byte buffer, got %s", bytes ? ray_type_name(bytes->type) : "null");
    if (bytes->type != RAY_U8 && bytes->type != -RAY_U8)
        return ray_error("type", "deserialize: input must be a u8 byte buffer, got %s", ray_type_name(bytes->type));

    int64_t total = bytes->len;
    uint8_t* buf = (uint8_t*)ray_data(bytes);

    if (total < (int64_t)sizeof(ray_ipc_header_t))
        return ray_error("domain", "deserialize: buffer too small for ipc header, got %lld bytes", (long long)total);

    ray_ipc_header_t* hdr = (ray_ipc_header_t*)buf;
    if (hdr->prefix != RAY_SERDE_PREFIX)
        return ray_error("domain", "deserialize: bad ipc header magic prefix");
    if (!ray_serde_wire_version_supported(hdr->version))
        return ray_error("version", "serde wire version mismatch");
    if (hdr->endian != RAY_SERDE_ENDIAN)
        return ray_error("domain", "deserialize: byte-order mismatch (frame endian %d, host %d)",
                         (int)hdr->endian, (int)RAY_SERDE_ENDIAN);
    if (hdr->size < 0 || hdr->size > 1000000000)
        return ray_error("domain", "deserialize: ipc header payload size %lld out of range", (long long)hdr->size);
    if (hdr->size + (int64_t)sizeof(ray_ipc_header_t) != total)
        return ray_error("domain", "deserialize: ipc header size %lld + header != buffer length %lld", (long long)hdr->size, (long long)total);

    int64_t len = hdr->size;
    ray_t* result = ray_de_raw_version(buf + sizeof(ray_ipc_header_t), &len,
                                      hdr->version);
    if (!result || RAY_IS_ERR(result)) return result;
    if (len != 0) {
        ray_release(result);
        return ray_error("domain", "deserialize: %lld trailing payload bytes", (long long)len);
    }
    return result;
}

/* --------------------------------------------------------------------------
 * File I/O: save/load any object in binary format
 * -------------------------------------------------------------------------- */

ray_err_t ray_obj_save(ray_t* obj, const char* path) {
    return ray_obj_save_ex(obj, path, NULL);
}

ray_err_t ray_obj_save_ex(ray_t* obj, const char* path, ray_t** err) {
    if (err) *err = NULL;
    bool owned = false;
    if (ray_is_lazy(obj)) {
        ray_retain(obj);
        obj = ray_lazy_materialize(obj); /* consumes the retain */
        if (RAY_IS_ERR(obj)) {
            ray_err_t code = ray_err_from_obj(obj);
            ray_error_free(obj);
            return code;
        }
        owned = true;
    }

    ray_t* bytes = ray_ser(obj);
    if (!bytes || RAY_IS_ERR(bytes)) {
        ray_err_t code = RAY_ERR_DOMAIN;
        if (bytes && RAY_IS_ERR(bytes)) {
            code = ray_err_from_obj(bytes);
            if (code == RAY_OK) code = RAY_ERR_DOMAIN;
            if (err) *err = bytes;   /* its code and message, to the caller */
            else ray_error_free(bytes);
        }
        if (owned) ray_release(obj);
        return code;
    }

    FILE* f = fopen(path, "wb");
    if (!f) { ray_release(bytes); if (owned) ray_release(obj); return RAY_ERR_IO; }

    size_t total = (size_t)bytes->len;
    size_t n = fwrite(ray_data(bytes), 1, total, f);
    if (n != total) {
        fclose(f); ray_release(bytes);
        if (owned) ray_release(obj);
        return RAY_ERR_IO;
    }

    /* Durability: fflush + fsync BEFORE fclose so a buffered write
     * hitting ENOSPC inside fclose doesn't slip through silently.
     * Callers (esp. ray_journal_snapshot) write to a .tmp then rename
     * — without this fsync the .tmp may be empty/partial on disk
     * when the rename atomically swaps it in. */
    if (fflush(f) != 0) {
        fclose(f); ray_release(bytes);
        if (owned) ray_release(obj);
        return RAY_ERR_IO;
    }
#ifndef RAY_OS_WINDOWS
    if (ray_fsync_fd(fileno(f)) != 0) {
        fclose(f); ray_release(bytes);
        if (owned) ray_release(obj);
        return RAY_ERR_IO;
    }
#endif
    /* fclose itself can fail (final flush of any platform-level
     * buffer).  Check it. */
    int close_rc = fclose(f);
    ray_release(bytes);
    if (owned) ray_release(obj);
    return close_rc == 0 ? RAY_OK : RAY_ERR_IO;
}

ray_t* ray_obj_load(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { int e = errno; return ray_error("io", "load \"%s\": %s", EPATH(path), strerror(e)); }

    /* Check fseek/ftell return values — silent failures here let a
     * truncated read through as "valid empty file" or worse. */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return ray_error("io", "fseek end"); }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return ray_error("io", "ftell"); }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return ray_error("io", "fseek set"); }

    if (sz == 0) { fclose(f); return ray_error("io", "empty file"); }

    ray_t* buf = ray_vec_new(RAY_U8, sz);
    if (!buf || RAY_IS_ERR(buf)) { fclose(f); return buf; }
    buf->len = sz;

    size_t n = fread(ray_data(buf), 1, (size_t)sz, f);
    fclose(f);

    if ((long)n != sz) { ray_release(buf); return ray_error("io", "short read"); }

    ray_t* result = ray_de(buf);
    ray_release(buf);
    return result;
}
