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

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE
#elif !defined(_WIN32)
#  define _GNU_SOURCE       /* ftruncate, fileno */
#endif

#include "col.h"
#include "ops/walkmemo.h"   /* RAY_DUP_BUDGET */
#include "vec/esum.h"
#include "vec/bits.h"     /* a Bits column saves as plain bytes */
#include "vec/fill.h"     /* a Range / Const / Packed / Dict column saves as plain rows */
#include "core/platform.h"
#include "core/block.h"    /* ray_block_size — a file's payload extent */
#include "core/pool.h"     /* ray_pool_want — large scattered-row requests */
#include "mem/heap.h"
#include "mem/sys.h"   /* ray_sys_alloc — the shared-mapping descriptor */
#include "store/serde.h"
#include "store/fileio.h"
#include "store/encfmt.h"
#include "store/enccol.h"
#include "table/sym.h"
#include "table/domain.h"
#include "table/dict.h"
#include "ops/idxop.h"
#include "vec/str.h"
#include "lang/format.h"
#include <string.h>
#include <errno.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})
/* why a map failed: POSIX's map leaves the failing call's errno, or 0 for an
 * empty file (platform.c); Windows' sets none */
#if defined(RAY_OS_WINDOWS)
#define COL_MAP_REASON "the file cannot be mapped"
#else
#define COL_MAP_REASON (errno ? strerror(errno) : "the file is empty")
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

#ifdef RAY_OS_WINDOWS
#include <io.h>
#else
#include <unistd.h>
#endif
#if defined(RAY_OS_LINUX)
#include <fcntl.h>      /* fallocate: the in-place hash region */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>    /* fstatfs: the filesystems it is built in place on */
#endif

/* --------------------------------------------------------------------------
 * validate_sym_bounds -- check all indices in a RAY_SYM column are < sym_count
 *
 * Width-dispatched scan for maximum index. Returns RAY_ERR_CORRUPT if any
 * index >= sym_count. Skipped when sym_count == 0 (allows raw column loads
 * in tests without a sym file).
 * -------------------------------------------------------------------------- */

static ray_err_t validate_sym_bounds(const void* data, int64_t len,
                                     uint8_t sym_w, uint32_t sym_count) {
    if (len == 0) return RAY_OK;
    /* No bound to check against: still never a query's private id
     * (table/sym.h), which only a W32 or W64 cell can hold. */
    if (sym_count == 0) {
        int w = sym_w & RAY_SYM_W_MASK;
        for (int64_t i = 0; (w == RAY_SYM_W32 || w == RAY_SYM_W64) && i < len; i++)
            if (ray_sym_is_private(ray_read_sym(data, i, RAY_SYM, sym_w))) return RAY_ERR_CORRUPT;
        return RAY_OK;
    }

    uint64_t max_id = 0;
    switch (sym_w & RAY_SYM_W_MASK) {
    case RAY_SYM_W8: {
        const uint8_t* p = (const uint8_t*)data;
        for (int64_t i = 0; i < len; i++)
            if (p[i] > max_id) max_id = p[i];
        break;
    }
    case RAY_SYM_W16: {
        const uint16_t* p = (const uint16_t*)data;
        for (int64_t i = 0; i < len; i++)
            if (p[i] > max_id) max_id = p[i];
        break;
    }
    case RAY_SYM_W32: {
        const uint32_t* p = (const uint32_t*)data;
        for (int64_t i = 0; i < len; i++)
            if (p[i] > max_id) max_id = p[i];
        break;
    }
    case RAY_SYM_W64: {
        const int64_t* p = (const int64_t*)data;
        for (int64_t i = 0; i < len; i++) {
            if (p[i] < 0) return RAY_ERR_CORRUPT;
            if ((uint64_t)p[i] > max_id) max_id = (uint64_t)p[i];
        }
        break;
    }
    default:
        return RAY_ERR_CORRUPT;
    }

    if (max_id >= sym_count) return RAY_ERR_CORRUPT;
    return RAY_OK;
}

/* Magic numbers for extended column formats */
#define STR_LIST_MAGIC  0x4C525453U  /* "STRL" */
#define STR_VEC_MAGIC   0x56525453U  /* "STRV" */
#define LIST_MAGIC      0x4754534CU  /* "LSTG" */
#define TABLE_MAGIC     0x4C425454U  /* "TTBL" */

static size_t col_str_pool_payload_len(const ray_t* vec);

/* A file in one of the magic-prefixed formats above (no ray_t header; may
 * be shorter than 32 bytes): always generation 0. */
bool ray_col_header_is_ext(const void* head, size_t n) {
    if (n < 4) return false;
    uint32_t magic;
    memcpy(&magic, head, 4);
    return magic == STR_LIST_MAGIC || magic == STR_VEC_MAGIC ||
           magic == LIST_MAGIC     || magic == TABLE_MAGIC;
}

/* --------------------------------------------------------------------------
 * Column file format:
 *   Bytes 0-15:  aux — RESERVED for postponed on-disk index persistence
 *                (min/max zone map); written ZERO today, NOT the version.
 *   Bytes 16-31: mmod=0, order=<format major version>, type, attrs, rc, len
 *   Bytes 32+:   raw element data
 *
 * On-disk format IS the in-memory format (zero deserialization on load):
 * file-offset 0 maps directly as the in-memory `ray_t`, payload at offset
 * 32.  The first 32 bytes ARE the allocator's object header; there is NO
 * separate envelope.  Of the header bytes, only mmod(16) and order(17) are
 * on-disk-free (written and recomputed on load).  The format MAJOR version
 * is a single byte carried in `order` (col.h); there is NO magic.  The
 * loaders validate the version, then reset the runtime `order` to its
 * correct value and reconstruct runtime aux in place (zero for plain
 * columns, symfile-domain attach for RAY_SYM via the COW header-page patch).
 *
 * Null state lives in the payload as a type-correct sentinel
 * (NULL_F64/NULL_I64/...).  There is no separate bitmap region.
 * -------------------------------------------------------------------------- */

/* The format-version constant and the stamp/check helpers
 * (ray_col_stamp_format / ray_col_check_format) live in col.h so the CSV
 * streaming splayed-column writer (src/io/csv.c) shares the exact same
 * on-disk identity. */

/* Attr bits the writers persist: COL_DISK_ATTRS_MASK (col.h).  Writers
 * strip everything else (HAS_LINK / ARENA are runtime state) and zero the
 * header's pointer words, the sidecar (`side`) among them; loaders take the
 * header as written — disk is trusted.  A SYM's width is the header enc
 * (RAY_VENC_CODES*), not an attr.  Link sidecar reattach
 * (try_load_link_sidecar) sets HAS_LINK, and the index-region attach gives
 * the loaded column its sidecar. */

/* "Index present" marker written to the on-disk header's reserved aux[0..3]
 * (see col.h: aux is reserved for index persistence).  Existing files leave
 * aux=0, so the marker is absent → those files load through the exact current
 * path.  Only a file carrying this marker has an inline index region appended
 * at its 32-aligned tail. */
#define COL_IDX_AUX_MAGIC ((uint32_t)0x58444958)  /* "XIDX" */

/* Explicit allowlist of types that are safe to serialize as raw bytes.
 * Fixed-size scalar types plus RAY_STR.  RAY_STR has a pointer-bearing pool
 * in memory, but the column format stores the fixed 16-byte descriptors and
 * the byte pool as adjacent raw regions so mmap can restore the pointer
 * without deserializing string contents. */
static bool is_serializable_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8:   case RAY_I16:
    case RAY_I32:  case RAY_I64:  case RAY_F32: case RAY_F64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESPAN: case RAY_TIMESTAMP: case RAY_GUID:
    case RAY_SYM:  case RAY_STR:
        return true;
    default:
        return false;
    }
}

/* Mirror col_write_recursive without touching a FILE.  This is deliberately
 * structural rather than size-estimating: the save path can still report I/O
 * or OOM later, but deterministic unsupported/corrupt object graphs are
 * rejected before a splayed overwrite replaces any live column. */
/* The nested-list writer, its preflight and its reader recurse once per
 * level of nesting, and a value can be nested arbitrarily deep at run time
 * (#1591): the writer and its preflight stop past COL_MAX_NEST levels, the
 * depth ser and de take, or at the thread's stack reserve, with a limit
 * error; the reader stops at the stack reserve. */
#define COL_MAX_NEST 512
static _Thread_local int g_col_nest;
static _Thread_local const char* g_col_limit_msg;   /* why a save refused (ray_col_limit_msg) */
static bool col_nest_enter(void) {
    if (g_col_nest >= COL_MAX_NEST) {
        g_col_limit_msg = "save: list column nested deeper than 512 levels";
        return false;
    }
    if (ray_stack_short()) {
        g_col_limit_msg = "save: list column nested too deep for this thread's stack";
        return false;
    }
    g_col_nest++;
    return true;
}

/* A list or table column is written out in full, a shared part again each
 * time it is met (#1627, ops/walkmemo.h).  col_dup_size gives the bytes
 * col_write_rec writes for obj, exactly (a type byte; an atom's 8 bytes, a
 * GUID's 16, a symbol's or string's 4-byte length and its text; a vector's
 * length, cells and string pool; a symbol vector's texts; a list's count,
 * a table's shape and column names, and their parts).  A shared part's
 * size is kept the first time; a later visit is charged it and not walked
 * again.  A column whose repeats would add more than RAY_DUP_BUDGET bytes
 * is refused before anything is written. */
typedef struct { ray_walk_memo_t m; uint64_t dup; bool over; } col_dup_t;
static inline uint64_t col_dup_add(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}
static uint64_t col_dup_size(ray_t* obj, col_dup_t* t, int depth) {
    if (!obj || RAY_IS_ERR(obj) || t->over) return 0;
    if (depth > COL_MAX_NEST || ray_stack_short()) return 0;   /* the preflight refuses it */
    bool tracked = obj->rc != 1 && (obj->type >= 0 ? obj->type < RAY_LAMBDA : obj->type == -RAY_STR);
    uint64_t v;
    if (tracked && ray_wm_get(&t->m, obj, NULL, 0, &v)) {
        t->dup = col_dup_add(t->dup, v);
        if (t->dup > RAY_DUP_BUDGET) t->over = true;
        return v;
    }
    int8_t type = obj->type;
    uint64_t n = 1;   /* the type byte */
    if (type < 0) {
        if (type == -RAY_STR || type == -RAY_SYM) {
            ray_t* s = type == -RAY_SYM ? ray_sym_str(obj->i64) : obj;
            n += 4 + (s ? (uint64_t)ray_str_len(s) : 0);
        } else {
            n += type == -RAY_GUID ? 16 : 8;
        }
    } else if (type == RAY_SYM) {
        n += 8;
        for (int64_t i = 0; i < obj->len; i++) {
            ray_t* s = ray_sym_vec_cell(obj, i);
            n = col_dup_add(n, 4 + (s ? (uint64_t)ray_str_len(s) : 0));
        }
    } else if (is_serializable_type(type)) {
        ray_t* pool_owner = ray_is_view(obj) ? obj->slice_parent : obj;
        n += 8 + (type == RAY_STR ? 1 : 0);
        n = col_dup_add(n, (uint64_t)(obj->len > 0 ? obj->len : 0) * ray_sym_elem_size(type, ray_sym_w(obj)));
        if (type == RAY_STR) n = col_dup_add(n, 8 + (uint64_t)col_str_pool_payload_len(pool_owner));
    } else if (type == RAY_LIST) {
        n += 8;
        ray_t** slots = (ray_t**)ray_data(obj);
        for (int64_t i = 0; i < obj->len && !t->over; i++)
            n = col_dup_add(n, col_dup_size(slots[i], t, depth + 1));
    } else if (type == RAY_TABLE) {
        n += 16;
        for (int64_t c = 0; c < ray_table_ncols(obj) && !t->over; c++) {
            n += 8;
            ray_t* col = ray_table_col_idx(obj, c);
            if (col && RAY_IS_ERR(col)) { ray_error_free(col); continue; }   /* the writer reports it */
            n = col_dup_add(n, col_dup_size(col, t, depth + 1));
        }
    } else if (type == RAY_DICT) {
        n = col_dup_add(n, col_dup_size(ray_dict_keys(obj), t, depth + 1));
        n = col_dup_add(n, col_dup_size(ray_dict_vals(obj), t, depth + 1));
    }
    if (tracked && !t->over) ray_wm_put(&t->m, obj, NULL, 0, n);
    return n;
}
static bool col_repeats(ray_t* vec) {
    col_dup_t t = { .dup = 0, .over = false };
    memset(&t.m, 0, sizeof t.m);
    t.m.active = true;
    (void)col_dup_size(vec, &t, 0);
    ray_wm_end(&t.m);
    if (!t.over) return false;
    g_col_limit_msg = "save: list column repeats shared parts beyond 1 GiB of extra output";
    return true;
}

const char* ray_col_limit_msg(void) {
    const char* m = g_col_limit_msg;
    g_col_limit_msg = NULL;
    return m;
}
static inline void col_nest_leave(void) { g_col_nest--; }

static ray_err_t col_preflight_rec(ray_t* obj);
static ray_err_t col_preflight_recursive(ray_t* obj) {
    if (!col_nest_enter()) return RAY_ERR_LIMIT;
    ray_err_t e = col_preflight_rec(obj);
    col_nest_leave();
    return e;
}
static ray_err_t col_preflight_rec(ray_t* obj) {
    if (!obj || RAY_IS_ERR(obj)) return RAY_ERR_TYPE;
    int8_t type = obj->type;
    if (ray_is_stored(obj)) return RAY_OK;
    if (type < 0 || is_serializable_type(type)) return RAY_OK;

    if (type == RAY_LIST) {
        ray_t** slots = (ray_t**)ray_data(obj);
        for (int64_t i = 0; i < obj->len; i++) {
            ray_err_t err = col_preflight_recursive(slots[i]);
            if (err != RAY_OK) return err;
        }
        return RAY_OK;
    }

    if (type == RAY_TABLE) {
        int64_t ncols = ray_table_ncols(obj);
        for (int64_t c = 0; c < ncols; c++) {
            ray_t* sc = ray_table_get_col_enc_idx(obj, c);
            if (!sc) sc = ray_table_col_idx(obj, c);
            ray_err_t err = col_preflight_recursive(sc);
            if (sc && RAY_IS_ERR(sc)) ray_error_free(sc);
            if (err != RAY_OK) return err;
        }
        return RAY_OK;
    }

    if (type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(obj);
        ray_t* vals = ray_dict_vals(obj);
        ray_err_t err = col_preflight_recursive(keys);
        return err == RAY_OK ? col_preflight_recursive(vals) : err;
    }

    return RAY_ERR_NYI;
}

ray_err_t ray_col_save_preflight(ray_t* vec) {
    if (!vec || RAY_IS_ERR(vec)) return RAY_ERR_TYPE;
    /* An encoded column's logical type is always storable; a parted one
     * (like a plain parted wrapper) has no single-file form. */
    if (ray_is_stored(vec)) return ray_enccol_is_parted(vec) ? RAY_ERR_NYI : RAY_OK;
    if (is_serializable_type(vec->type)) return RAY_OK;
    if (vec->type == RAY_LIST || vec->type == RAY_TABLE)
        return col_repeats(vec) ? RAY_ERR_LIMIT : col_preflight_recursive(vec);
    return RAY_ERR_NYI;
}

/* --------------------------------------------------------------------------
 * String list detection: RAY_LIST whose elements are all -RAY_STR
 * -------------------------------------------------------------------------- */

static bool is_str_list(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return false;
    if (v->type != RAY_LIST) return false;
    ray_t** slots = (ray_t**)ray_data(v);
    for (int64_t i = 0; i < v->len; i++) {
        ray_t* elem = slots[i];
        if (!elem || RAY_IS_ERR(elem)) return false;
        if (elem->type != -RAY_STR) return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * col_save_str_list -- serialize a list of string atoms
 *
 * Format: [4B magic "STRL"][8B count][for each: 4B len + data bytes]
 * -------------------------------------------------------------------------- */

static ray_err_t col_save_str_list(ray_t* list, FILE* f) {
    uint32_t magic = STR_LIST_MAGIC;
    if (fwrite(&magic, 4, 1, f) != 1) return RAY_ERR_IO;

    int64_t count = list->len;
    if (fwrite(&count, 8, 1, f) != 1) return RAY_ERR_IO;

    ray_t** slots = (ray_t**)ray_data(list);
    for (int64_t i = 0; i < count; i++) {
        ray_t* s = slots[i];
        const char* sp = ray_str_ptr(s);
        size_t slen = ray_str_len(s);
        uint32_t len32 = (uint32_t)slen;
        if (fwrite(&len32, 4, 1, f) != 1) return RAY_ERR_IO;
        if (slen > 0 && fwrite(sp, 1, slen, f) != slen) return RAY_ERR_IO;
    }
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * col_load_str_list -- deserialize a string list from mapped data
 *
 * ptr points past the 4B magic. remaining = bytes available.
 * -------------------------------------------------------------------------- */

static ray_t* col_load_str_list(const uint8_t* ptr, size_t remaining) {
    if (remaining < 8) return ray_error("corrupt", "column file: the string list header is truncated");
    int64_t count;
    memcpy(&count, ptr, 8);
    ptr += 8; remaining -= 8;

    if (count < 0 || (uint64_t)count > remaining / 4)
        return ray_error("corrupt", "column file: string list count %lld exceeds the file", (long long)count);

    ray_t* list = ray_list_new(count);
    if (!list || RAY_IS_ERR(list)) return list;

    for (int64_t i = 0; i < count; i++) {
        if (remaining < 4) { ray_release(list); return ray_error("corrupt", "column file: the string list is truncated at entry %lld", (long long)i); }
        uint32_t slen;
        memcpy(&slen, ptr, 4);
        ptr += 4; remaining -= 4;

        if (slen > remaining) { ray_release(list); return ray_error("corrupt", "column file: string %lld runs past the end of the file", (long long)i); }
        ray_t* s = ray_str((const char*)ptr, (size_t)slen);
        if (!s || RAY_IS_ERR(s)) { ray_release(list); return s; }
        ptr += slen; remaining -= slen;

        list = ray_list_append_take(list, s);
        ray_release(s);  /* list_append retains */
        if (!list || RAY_IS_ERR(list)) return list;
    }
    return list;
}

static ray_t* col_load_str_vec(const uint8_t* ptr, size_t remaining) {
    if (remaining > (size_t)INT64_MAX) return ray_error("range", "col load str-vec: payload size exceeds int64 max, got %zu bytes", remaining);
    int64_t len = (int64_t)remaining;
    ray_t* result = ray_de_raw((uint8_t*)ptr, &len);
    if (!result || RAY_IS_ERR(result)) return result;
    if (result->type != RAY_STR) {
        const char* rt = ray_type_name(result->type);
        ray_release(result);
        return ray_error("type", "col load str-vec: decoded payload is not a str vector, got %s", rt);
    }
    return result;
}

/* --------------------------------------------------------------------------
 * Recursive element serialization for generic lists and tables
 *
 * Recursive element format:
 *   [1B type]
 *   atoms (type < 0):
 *     -RAY_STR: [4B len][data bytes]
 *     -RAY_SYM: [4B len][data bytes]   (resolved string; load re-interns)
 *     -RAY_GUID: [16B value]
 *     other:       [8B raw value]
 *   RAY_SYM vector: [8B len][per cell: 4B len + data bytes]
 *   other vectors with is_serializable_type: [8B len][raw data]
 *   RAY_LIST: [8B count][recursive elements...]
 *   RAY_TABLE: [8B ncols][8B nrows][for each col: 8B name_sym + recursive col]
 *
 * SYM data inside recursive payloads (list columns, nested tables) is
 * serialized as STRINGS, not ids (the flip, Task 7b): nested sym data
 * has no symfile of its own, and raw ids — global or positional — only
 * resolve against incidental process state.  Loads intern into the
 * global table, so nested SYM data is always runtime-domain.  Tables
 * with ONLY nested sym data therefore need no symfile at all. */

static ray_err_t col_write_rec(ray_t* obj, FILE* f);
static ray_err_t col_write_recursive(ray_t* obj, FILE* f) {
    if (!col_nest_enter()) return RAY_ERR_LIMIT;
    ray_err_t e = col_write_rec(obj, f);
    col_nest_leave();
    return e;
}

static ray_err_t col_write_rec(ray_t* obj, FILE* f) {
    if (!obj || RAY_IS_ERR(obj)) return RAY_ERR_TYPE;

    int8_t type = obj->type;
    if (fwrite(&type, 1, 1, f) != 1) return RAY_ERR_IO;

    if (type < 0) {
        /* Atom */
        if (type == -RAY_STR || type == -RAY_SYM) {
            /* SYM atoms serialize as their resolved string (atoms are
             * runtime-domain by design; ids never reach disk). */
            ray_t* s = (type == -RAY_SYM) ? ray_sym_str(obj->i64) : obj;
            if (!s) return RAY_ERR_CORRUPT;
            const char* sp = ray_str_ptr(s);
            size_t slen = ray_str_len(s);
            uint32_t len32 = (uint32_t)slen;
            if (fwrite(&len32, 4, 1, f) != 1) return RAY_ERR_IO;
            if (slen > 0 && fwrite(sp, 1, slen, f) != slen) return RAY_ERR_IO;
        } else if (type == -RAY_GUID) {
            /* GUID atoms hold their 16 bytes behind obj: write the value,
             * never the pointer (a NULL obj is the null GUID). */
            static const uint8_t null_guid[16] = {0};
            const uint8_t* b = obj->obj ? (const uint8_t*)ray_data(obj->obj) : null_guid;
            if (fwrite(b, 1, 16, f) != 16) return RAY_ERR_IO;
        } else {
            /* Fixed-size atom: write 8 bytes of the value union */
            if (fwrite(&obj->i64, 8, 1, f) != 1) return RAY_ERR_IO;
        }
        return RAY_OK;
    }

    if (type == RAY_SYM) {
        /* SYM vector nested in a recursive payload: per-cell strings,
         * resolved through the VEC's domain. */
        int64_t len = obj->len;
        if (fwrite(&len, 8, 1, f) != 1) return RAY_ERR_IO;
        for (int64_t i = 0; i < len; i++) {
            ray_t* s = ray_sym_vec_cell(obj, i);
            if (!s) return RAY_ERR_CORRUPT;
            const char* sp = ray_str_ptr(s);
            size_t slen = ray_str_len(s);
            uint32_t len32 = (uint32_t)slen;
            if (fwrite(&len32, 4, 1, f) != 1) return RAY_ERR_IO;
            if (slen > 0 && fwrite(sp, 1, slen, f) != slen) return RAY_ERR_IO;
        }
        return RAY_OK;
    }

    if (is_serializable_type(type)) {
        /* Fixed-size vector: write len + raw data.
         * RAY_STR: also write attrs byte and the adjacent byte pool. */
        int64_t len = obj->len;
        if (fwrite(&len, 8, 1, f) != 1) return RAY_ERR_IO;
        /* A slice has no pool of its own (its header words are slice_parent and
         * slice_offset) and its SLICE bit means nothing in a file: the pool is
         * the owner's, and only the attrs that may live on disk are written. */
        ray_t* pool_owner = ray_is_view(obj) ? obj->slice_parent : obj;
        if (type == RAY_STR) {
            uint8_t attrs = obj->attrs & COL_DISK_ATTRS_MASK;
            if (fwrite(&attrs, 1, 1, f) != 1) return RAY_ERR_IO;
        }
        uint8_t esz = ray_sym_elem_size(type, ray_sym_w(obj));
        size_t data_size = (size_t)len * esz;
        if (data_size > 0 && fwrite(ray_data(obj), 1, data_size, f) != data_size)
            return RAY_ERR_IO;
        if (type == RAY_STR) {
            uint64_t pool_size = (uint64_t)col_str_pool_payload_len(pool_owner);
            if (fwrite(&pool_size, 8, 1, f) != 1) return RAY_ERR_IO;
            if (pool_size > 0 &&
                fwrite(ray_data(pool_owner->str_pool), 1, (size_t)pool_size, f) != pool_size)
                return RAY_ERR_IO;
        }
        return RAY_OK;
    }

    if (type == RAY_LIST) {
        int64_t count = obj->len;
        if (fwrite(&count, 8, 1, f) != 1) return RAY_ERR_IO;
        ray_t** slots = (ray_t**)ray_data(obj);
        for (int64_t i = 0; i < count; i++) {
            ray_err_t err = col_write_recursive(slots[i], f);
            if (err != RAY_OK) return err;
        }
        return RAY_OK;
    }

    if (type == RAY_TABLE) {
        int64_t ncols = ray_table_ncols(obj);
        int64_t nrows = ray_table_nrows(obj);
        if (fwrite(&ncols, 8, 1, f) != 1) return RAY_ERR_IO;
        if (fwrite(&nrows, 8, 1, f) != 1) return RAY_ERR_IO;
        for (int64_t c = 0; c < ncols; c++) {
            int64_t name_sym = ray_table_col_name(obj, c);
            if (fwrite(&name_sym, 8, 1, f) != 1) return RAY_ERR_IO;
            ray_t* col = ray_table_col_idx(obj, c);
            if (col && RAY_IS_ERR(col)) {
                ray_err_t ce = ray_err_from_obj(col);
                ray_error_free(col);
                return ce;
            }
            ray_err_t err = col_write_recursive(col, f);
            if (err != RAY_OK) return err;
        }
        return RAY_OK;
    }

    if (type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(obj);
        ray_t* vals = ray_dict_vals(obj);
        ray_err_t err = col_write_recursive(keys, f);
        return err == RAY_OK ? col_write_recursive(vals, f) : err;
    }

    return RAY_ERR_NYI;
}

/* Read recursive element from mapped buffer */
static ray_t* col_read_rec(const uint8_t** pp, size_t* remaining);
/* The reader takes the file as written (an earlier writer had no depth
 * bound): only the stack stops it. */
static ray_t* col_read_recursive(const uint8_t** pp, size_t* remaining) {
    if (ray_stack_short()) return ray_error("limit", "column: nesting too deep for this thread's stack");
    return col_read_rec(pp, remaining);
}

static ray_t* col_read_rec(const uint8_t** pp, size_t* remaining) {
    if (*remaining < 1) return ray_error("corrupt", "column file: a value is truncated before its type byte");
    int8_t type;
    memcpy(&type, *pp, 1);
    *pp += 1; *remaining -= 1;

    if (type < 0) {
        /* Atom */
        if (type == -RAY_STR || type == -RAY_SYM) {
            if (*remaining < 4) return ray_error("corrupt", "column file: a string atom is truncated");
            uint32_t slen;
            memcpy(&slen, *pp, 4);
            *pp += 4; *remaining -= 4;
            if (slen > *remaining) return ray_error("corrupt", "column file: a string atom runs past the end of the file");
            if (type == -RAY_SYM) {
                /* Stored as a string; re-intern → runtime-domain atom. */
                int64_t id = ray_sym_intern((const char*)*pp, (size_t)slen);
                *pp += slen; *remaining -= slen;
                if (id < 0) return ray_error("oom", NULL);
                return ray_sym(id);
            }
            ray_t* s = ray_str((const char*)*pp, (size_t)slen);
            *pp += slen; *remaining -= slen;
            return s;
        } else if (type == -RAY_GUID) {
            /* GUID atom: its 16-byte value.  Files written before this
             * held a process pointer here and were never readable. */
            if (*remaining < 16) return ray_error("corrupt", "column file: a guid atom is truncated");
            uint8_t gb[16];
            memcpy(gb, *pp, 16);
            *pp += 16; *remaining -= 16;
            return ray_guid(gb);
        } else {
            /* Fixed atom: 8 bytes */
            if (*remaining < 8) return ray_error("corrupt", "column file: an atom is truncated");
            int64_t val;
            memcpy(&val, *pp, 8);
            *pp += 8; *remaining -= 8;

            ray_t* atom = ray_alloc(0);
            if (!atom || RAY_IS_ERR(atom)) return atom;
            atom->type = type;
            atom->i64 = val;
            return atom;
        }
    }

    if (type == RAY_SYM) {
        /* SYM vector stored as per-cell strings: intern each into the
         * global table — runtime-domain output by construction. */
        if (*remaining < 8) return ray_error("corrupt", "column file: the SYM vector header is truncated");
        int64_t len;
        memcpy(&len, *pp, 8);
        *pp += 8; *remaining -= 8;
        if (len < 0 || (uint64_t)len > *remaining / 4)
            return ray_error("corrupt", "column file: SYM vector length %lld exceeds the file", (long long)len);

        ray_t* vec = ray_sym_vec_new(RAY_SYM_W64, len);
        if (!vec || RAY_IS_ERR(vec)) return vec;
        vec->len = len;
        int64_t* out = (int64_t*)ray_data(vec);
        for (int64_t i = 0; i < len; i++) {
            if (*remaining < 4) { ray_release(vec); return ray_error("corrupt", "column file: the SYM vector is truncated at cell %lld", (long long)i); }
            uint32_t slen;
            memcpy(&slen, *pp, 4);
            *pp += 4; *remaining -= 4;
            if (slen > *remaining) { ray_release(vec); return ray_error("corrupt", "column file: SYM cell %lld runs past the end of the file", (long long)i); }
            int64_t id = ray_sym_intern((const char*)*pp, (size_t)slen);
            *pp += slen; *remaining -= slen;
            if (id < 0) { ray_release(vec); return ray_error("oom", NULL); }
            out[i] = id;
        }
        return vec;
    }

    if (is_serializable_type(type)) {
        /* Fixed-size vector */
        if (*remaining < 8) return ray_error("corrupt", "column file: the vector header is truncated");
        int64_t len;
        memcpy(&len, *pp, 8);
        *pp += 8; *remaining -= 8;
        if (len < 0) return ray_error("corrupt", "column file: negative vector length %lld", (long long)len);

        /* RAY_STR: read attrs byte for nulls/pool layout */
        uint8_t attrs = 0;
        if (type == RAY_STR) {
            if (*remaining < 1) return ray_error("corrupt", "column file: the STR vector header is truncated");
            memcpy(&attrs, *pp, 1);
            *pp += 1; *remaining -= 1;
        }

        uint8_t esz = ray_elem_size(type);     /* SYM is written as strings above */
        if (esz > 0 && (uint64_t)len > SIZE_MAX / esz)
            return ray_error("corrupt", "column file: vector length %lld overflows the address space", (long long)len);
        size_t data_size = (size_t)len * esz;
        if (data_size > *remaining) return ray_error("corrupt", "column file: the vector data is truncated (%zu bytes needed, %zu left)", data_size, *remaining);

        /* The nested format carries no attrs for fixed-width vectors, so
         * their HAS_NULLS is rebuilt from the sentinels — the source of
         * truth — by ray_vec_from_raw's construction scan.  Without it a
         * null cell loaded as plain data (`[0N 2]` read back as
         * `[-9223372036854775808 2]`). */
        ray_t* vec;
        if (type == RAY_STR) {
            vec = ray_vec_new(type, len);
            if (!vec || RAY_IS_ERR(vec)) return vec;
            vec->len = len;
            if (data_size > 0)
                memcpy(ray_data(vec), *pp, data_size);
        } else {
            vec = ray_vec_from_raw(type, *pp, len);
            if (!vec) return ray_error("oom", NULL);
            if (RAY_IS_ERR(vec)) return vec;
        }
        *pp += data_size; *remaining -= data_size;

        if (type == RAY_STR) {
            /* The nested format carries no hash mark, and files from before
             * the hash cache hold padding in the descriptor's last four
             * bytes.  Drop whatever was copied: a zero hash32 is the lazy
             * state every consumer computes from (ray_str_t_hash32). */
            ray_str_t* elems = (ray_str_t*)ray_data(vec);
            for (int64_t i = 0; i < len; i++)
                if (!ray_str_is_inline(&elems[i])) elems[i].hash32 = 0;
            if (*remaining < 8) { ray_release(vec); return ray_error("corrupt", "column file: the STR pool header is truncated"); }
            uint64_t pool_size;
            memcpy(&pool_size, *pp, 8);
            *pp += 8; *remaining -= 8;
            if (pool_size > *remaining || pool_size > (uint64_t)INT64_MAX) {
                ray_release(vec);
                return ray_error("corrupt", "column file: STR pool size %llu exceeds the file", (unsigned long long)pool_size);
            }
            if (pool_size > 0) {
                vec->str_pool = ray_alloc((size_t)pool_size);
                if (!vec->str_pool || RAY_IS_ERR(vec->str_pool)) {
                    ray_t* err = vec->str_pool ? vec->str_pool : ray_error("oom", NULL);
                    vec->str_pool = NULL;
                    ray_release(vec);
                    return err;
                }
                vec->str_pool->type = RAY_U8;
                vec->str_pool->len = (int64_t)pool_size;
                memcpy(ray_data(vec->str_pool), *pp, (size_t)pool_size);
            }
            *pp += pool_size; *remaining -= (size_t)pool_size;
            /* The stream's attrs byte is taken as written (disk is trusted). */
            vec->attrs = attrs;
        }

        return vec;
    }

    if (type == RAY_LIST) {
        if (*remaining < 8) return ray_error("corrupt", "column file: the list header is truncated");
        int64_t count;
        memcpy(&count, *pp, 8);
        *pp += 8; *remaining -= 8;
        if (count < 0) return ray_error("corrupt", "column file: negative list count %lld", (long long)count);

        ray_t* list = ray_list_new(count);
        if (!list || RAY_IS_ERR(list)) return list;
        for (int64_t i = 0; i < count; i++) {
            ray_t* elem = col_read_recursive(pp, remaining);
            if (!elem || RAY_IS_ERR(elem)) { ray_release(list); return elem; }
            list = ray_list_append_take(list, elem);
            ray_release(elem);
            if (!list || RAY_IS_ERR(list)) return list;
        }
        return list;
    }

    if (type == RAY_TABLE) {
        if (*remaining < 16) return ray_error("corrupt", "column file: the table header is truncated");
        int64_t ncols, nrows;
        memcpy(&ncols, *pp, 8);
        *pp += 8; *remaining -= 8;
        memcpy(&nrows, *pp, 8);
        *pp += 8; *remaining -= 8;
        (void)nrows;  /* nrows is reconstructed from columns */

        if (ncols < 0) return ray_error("corrupt", "column file: negative column count %lld", (long long)ncols);
        ray_t* tbl = ray_table_new(ncols);
        if (!tbl || RAY_IS_ERR(tbl)) return tbl;

        for (int64_t c = 0; c < ncols; c++) {
            if (*remaining < 8) { ray_release(tbl); return ray_error("corrupt", "column file: the table is truncated at column %lld", (long long)c); }
            int64_t name_sym;
            memcpy(&name_sym, *pp, 8);
            *pp += 8; *remaining -= 8;

            ray_t* col = col_read_recursive(pp, remaining);
            if (!col || RAY_IS_ERR(col)) { ray_release(tbl); return col; }
            tbl = ray_table_add_col(tbl, name_sym, col);
            ray_release(col);  /* table_add_col retains */
            if (!tbl || RAY_IS_ERR(tbl)) return tbl;
        }
        ray_t* shape_err = ray_table_validate_rectangular(tbl, "col load table");
        if (shape_err) {
            ray_release(tbl);
            return shape_err;
        }
        return tbl;
    }

    if (type == RAY_DICT) {
        ray_t* keys = col_read_recursive(pp, remaining);
        if (!keys || RAY_IS_ERR(keys)) return keys;
        ray_t* vals = col_read_recursive(pp, remaining);
        if (!vals || RAY_IS_ERR(vals)) {
            ray_release(keys);
            return vals;
        }
        return ray_dict_new(keys, vals); /* consumes keys + vals */
    }

    return ray_error("nyi", NULL);
}

/* --------------------------------------------------------------------------
 * col_save_list -- serialize a generic RAY_LIST
 * -------------------------------------------------------------------------- */

static ray_err_t col_save_list(ray_t* list, FILE* f) {
    uint32_t magic = LIST_MAGIC;
    if (col_repeats(list)) return RAY_ERR_LIMIT;
    if (fwrite(&magic, 4, 1, f) != 1) return RAY_ERR_IO;
    return col_write_recursive(list, f);
}

/* --------------------------------------------------------------------------
 * col_save_table -- serialize a RAY_TABLE
 * -------------------------------------------------------------------------- */

static ray_err_t col_save_table(ray_t* tbl, FILE* f) {
    uint32_t magic = TABLE_MAGIC;
    if (col_repeats(tbl)) return RAY_ERR_LIMIT;
    if (fwrite(&magic, 4, 1, f) != 1) return RAY_ERR_IO;
    return col_write_recursive(tbl, f);
}

/* --------------------------------------------------------------------------
 * try_load_link_sidecar -- attach HAS_LINK to vec from `<path>.link`
 *
 * Best-effort: missing sidecar, unreadable file, or empty contents leave
 * vec as a plain int column.  Only RAY_I32 / RAY_I64 columns are eligible.
 * The sidecar holds the target table sym name in plain text; we intern it
 * into the local sym table and write the resulting sym ID + HAS_LINK bit.
 * Used by both ray_col_load (buddy-copy path) and ray_col_mmap (zero-copy
 * path) so linked columns survive both load styles.
 * -------------------------------------------------------------------------- */
static void try_load_link_sidecar(ray_t* vec, const char* path) {
    if (!vec || (vec->type != RAY_I32 && vec->type != RAY_I64)) return;
    char link_path[1024];
    size_t plen = strlen(path);
    if (plen + 6 >= sizeof(link_path)) return;
    memcpy(link_path, path, plen);
    memcpy(link_path + plen, ".link", 6);
    FILE* lf = fopen(link_path, "rb");
    if (!lf) return;
    /* Read the whole sidecar.  The target sym name can be longer than any fixed
     * buffer, and a truncated read would intern a DIFFERENT symbol — silently
     * linking the column to the wrong table.  Size to the file, capped so a
     * corrupt/oversized sidecar can't force a huge allocation. */
    if (fseek(lf, 0, SEEK_END) != 0) { fclose(lf); return; }
    long fsz = ftell(lf);
    if (fsz <= 0 || fsz > (1L << 20)) { fclose(lf); return; }
    rewind(lf);
    char* buf = (char*)ray_alloc_raw((size_t)fsz);
    if (!buf) { fclose(lf); return; }
    size_t n = fread(buf, 1, (size_t)fsz, lf);
    fclose(lf);
    /* Reject a short read (I/O error, or the sidecar shrank after the size
     * check above): interning a partial name would link the WRONG symbol —
     * the very failure this reader guards against. */
    if (n != (size_t)fsz) { ray_free_raw(buf); return; }
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r'
                  || buf[n-1] == ' '  || buf[n-1] == '\t'
                  || buf[n-1] == '\0')) n--;
    if (n == 0) { ray_free_raw(buf); return; }
    int64_t target_sym = ray_sym_intern(buf, n);
    ray_free_raw(buf);
    if (target_sym < 0) return;
    vec->link_target = target_sym;
    vec->attrs |= RAY_ATTR_HAS_LINK;
}

/* --------------------------------------------------------------------------
 * ray_col_save -- write a vector to a column file
 * -------------------------------------------------------------------------- */

/* Rationale: the region goes at the real payload end (STR includes its pool,
 * so never recompute from len*esz); the marker is stamped LAST so a torn
 * append never looks indexed; the flush is not an fsync because the index is
 * a rebuildable accelerator.
 * Append an inline index region to an EXISTING column file (no data rewrite):
 * pad the payload to 32, write the region, then stamp the aux[0..3] marker.
 * Used by the streaming .csv.splayed builder, which writes raw columns first.
 * `col_len`/`col_type` describe the on-disk column (payload = 32 + len*esz). */
/* Cut a column file back to `len` bytes: undoes a partial index append. */
bool ray_col_truncate(FILE* f, int64_t len) {
    if (fflush(f) != 0) return false;
#ifdef RAY_OS_WINDOWS
    return _chsize_s(_fileno(f), len) == 0;
#else
    return ftruncate(fileno(f), (off_t)len) == 0;
#endif
}

ray_err_t ray_col_write_index_region(FILE* f, const void* ix_v, int64_t* payload_end_out) {
    const ray_index_t* ix = (const ray_index_t*)ix_v;
    if (!f || !ix) return RAY_ERR_DOMAIN;
    if (fseek(f, 0, SEEK_END) != 0) return RAY_ERR_IO;
#ifdef RAY_OS_WINDOWS
    int64_t fsz = (int64_t)_ftelli64(f);
#else
    int64_t fsz = (int64_t)ftello(f);
#endif
    if (fsz < RAY_HDR_SIZE) return RAY_ERR_CORRUPT;
    int64_t payload_end = fsz;
    if (payload_end_out) *payload_end_out = payload_end;
    int64_t region_off = (payload_end + 31) & ~(int64_t)31;
    int64_t pad = region_off - payload_end;
    static const uint8_t zeros[32] = {0};
    if (pad > 0 && fwrite(zeros, 1, (size_t)pad, f) != (size_t)pad) return RAY_ERR_IO;
    /* Streamed block by block from the index itself: no region-sized
     * staging buffer to fault in and copy (4.5 GB for a 100 M-row hash). */
    if (!ray_index_inline_write_file(f, ix)) return RAY_ERR_IO;
    /* The region must be on the file before any marker claims it. */
    return fflush(f) == 0 ? RAY_OK : RAY_ERR_IO;
}

ray_err_t ray_col_write_dict_region(FILE* f, void* acc, int64_t len, int64_t* payload_end_out) {
    ray_dict_acc_t* a = (ray_dict_acc_t*)acc;
    if (!f || !a) return RAY_ERR_DOMAIN;
    if (!ray_dict_acc_wanted(a, len)) return RAY_ERR_DOMAIN;
    if (fseek(f, 0, SEEK_END) != 0) return RAY_ERR_IO;
#ifdef RAY_OS_WINDOWS
    int64_t fsz = (int64_t)_ftelli64(f);
#else
    int64_t fsz = (int64_t)ftello(f);
#endif
    if (fsz < 32) return RAY_ERR_CORRUPT;
    if (payload_end_out) *payload_end_out = fsz;
    int64_t pad = ((fsz + 31) & ~(int64_t)31) - fsz;
    static const uint8_t zeros[32] = {0};
    if (pad > 0 && fwrite(zeros, 1, (size_t)pad, f) != (size_t)pad) return RAY_ERR_IO;
    ray_err_t err = ray_dict_acc_write_region(f, a, len);
    if (err != RAY_OK) return err;
    return fflush(f) == 0 ? RAY_OK : RAY_ERR_IO;
}

void ray_col_stamp_index(ray_t* hdr) {
    uint32_t mg = COL_IDX_AUX_MAGIC;
    memcpy((uint8_t*)hdr + ray_col_idx_mark_off(hdr->enc), &mg, 4);
}

ray_err_t ray_col_append_index(const char* path, const void* ix_v,
                               int64_t col_len, int8_t col_type) {
    if (!path || !ix_v) return RAY_ERR_DOMAIN;
    (void)col_len; (void)col_type;
    FILE* f = fopen(path, "r+b");
    if (!f) return RAY_ERR_IO;
    uint8_t h32[RAY_HDR_SIZE];
    if (fread(h32, 1, RAY_HDR_SIZE, f) != RAY_HDR_SIZE) { fclose(f); return RAY_ERR_CORRUPT; }
    int gen = ray_col_gen_of(h32);
    if (gen != 0) { fclose(f); return gen == RAY_ENC_GEN_CORRUPT ? RAY_ERR_CORRUPT : RAY_ERR_VERSION; }
    long mark_off = (long)ray_col_idx_mark_off(((const ray_t*)(const void*)h32)->enc);
    uint32_t cur_mg; memcpy(&cur_mg, h32 + mark_off, 4);
    if (cur_mg == COL_IDX_AUX_MAGIC) { fclose(f); return RAY_ERR_CORRUPT; }
    int64_t payload_end = 0;
    ray_err_t err = ray_col_write_index_region(f, ix_v, &payload_end);
    if (err == RAY_OK) {
        if (fseek(f, mark_off, SEEK_SET) != 0) err = RAY_ERR_IO;
        else {
            uint32_t mg = COL_IDX_AUX_MAGIC;
            if (fwrite(&mg, 1, 4, f) != 4) err = RAY_ERR_IO;
        }
    }
    if (err == RAY_OK) return fclose(f) == 0 ? RAY_OK : RAY_ERR_IO;
    /* Without the marker the loader requires the exact payload length, hence
     * the rollback. Best effort: the marker was never written, so restoring the length is
     * all it takes; a payload_end of 0 means the region never started. */
    if (payload_end) (void)ray_col_truncate(f, payload_end);
    fclose(f);
    return err;
}

#if defined(RAY_OS_LINUX)
/* Debug builds: RAY_HASH_INJECT names a step of the in-place build to fail
 * there, for the tests — "fs": the filesystem is not one it trusts;
 * "fs:<hex>": the filesystem's type is taken to be <hex> (a magic number
 * as fstatfs reports it), so filesystems the tests cannot mount are
 * classified too; "grow", "map": the region cannot be allocated, or
 * mapped; "build": an interrupt as soon as it is mapped; "premarker": the
 * process ends with the region written, before the marker. */
static bool col_hash_inject(const char* step) {
#if defined(DEBUG)
    const char* e = getenv("RAY_HASH_INJECT");
    return e && strcmp(e, step) == 0;
#else
    (void)step;
    return false;
#endif
}
static bool col_hash_inject_fs_type(unsigned long* type) {
#if defined(DEBUG)
    const char* e = getenv("RAY_HASH_INJECT");
    if (!e || strncmp(e, "fs:", 3) != 0) return false;
    char* end = NULL;
    unsigned long t = strtoul(e + 3, &end, 16);
    if (end == e + 3 || *end) return false;
    *type = t;
    return true;
#else
    (void)type;
    return false;
#endif
}

/* Writing the region through a shared mapping is safe only where the
 * blocks it lands on are held before the first write: a write fault that
 * needs a block on a full disk is a SIGBUS, and a writeback that fails is
 * lost without a word (the fwrite append gets ENOSPC instead).  So the
 * filesystems whose fallocate reserves what the writes use — not
 * copy-on-write ones (ZFS, btrfs, bcachefs: an overwrite takes new space),
 * nor network or user ones (NFS, SMB, Ceph, FUSE: the server decides).
 * Nor overlayfs: it hands the mapping and the fallocate to its upper layer,
 * which can be any of those, and fstatfs reports the overlay — its upper
 * directory, named in the mount options, is often not even reachable from
 * where the overlay is used (a container). */
static bool col_fs_reserves(int fd) {
    if (col_hash_inject("fs")) return false;
    unsigned long type = 0;
    if (!col_hash_inject_fs_type(&type)) {
        struct statfs sf;
        if (fstatfs(fd, &sf) != 0) return false;
        type = (unsigned long)sf.f_type;
    }
    switch (type) {
    case 0xEF53UL:       /* ext4 (an ext2/3 one has no fallocate: refused there) */
    case 0x58465342UL:   /* xfs */
    case 0x01021994UL:   /* tmpfs */
        return true;
    default:
        return false;
    }
}

/* A column file's index region, mapped writable for a build in place. */
typedef struct {
    int      fd;
    int64_t  payload_end;   /* the file's length before: the column payload */
    int64_t  region_off;    /* where the region starts: the payload, 32-aligned */
    uint8_t* map;           /* the mapping, from the page holding region_off */
    size_t   map_len;
    bool     refused;       /* the region could not be allocated or mapped */
} col_region_t;

/* ray_index_region_fn: `bytes` of region at region_off, zero-filled, its
 * blocks allocated first — a full disk fails here, not as a fault on a write
 * through the mapping.  NULL (refused) when either cannot be done. */
static uint8_t* col_region_map(void* raw, int64_t bytes) {
    col_region_t* r = (col_region_t*)raw;
    if (r->map || bytes <= 0) return NULL;
    int64_t end = r->region_off + bytes;
    if (col_hash_inject("grow") ||
        fallocate(r->fd, 0, (off_t)r->payload_end, (off_t)(end - r->payload_end)) != 0) {
        r->refused = true;
        return NULL;
    }
    long ps = sysconf(_SC_PAGESIZE);
    int64_t pg = ps > 0 ? (int64_t)ps : 4096;
    int64_t moff = r->region_off & ~(pg - 1);
    void* p = col_hash_inject("map") ? MAP_FAILED
            : mmap(NULL, (size_t)(end - moff), PROT_READ | PROT_WRITE, MAP_SHARED,
                   r->fd, (off_t)moff);
    if (p == MAP_FAILED) { r->refused = true; return NULL; }
    r->map = (uint8_t*)p;
    r->map_len = (size_t)(end - moff);
    if (col_hash_inject("build")) ray_request_interrupt();
    return r->map + (r->region_off - moff);
}
#endif

ray_err_t ray_col_build_hash_index(const char* path, ray_t* col, void* trace) {
#if !defined(RAY_OS_LINUX)
    /* Elsewhere the blocks a mapped write lands on cannot be held up front
     * (macOS: APFS is copy-on-write) — the caller builds in memory. */
    (void)path; (void)col; (void)trace;
    return RAY_ERR_NYI;
#else
    if (!path || !col || RAY_IS_ERR(col)) return RAY_ERR_DOMAIN;
    if (col->type == RAY_STR) return RAY_ERR_NYI;
    ray_hash_trace_t* tr = (ray_hash_trace_t*)trace;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return RAY_ERR_IO;
    uint32_t mg = 0;
    struct stat st;
    uint8_t enc = 0;
    if (pread(fd, &enc, 1, offsetof(ray_t, enc)) != 1) { close(fd); return RAY_ERR_IO; }
    off_t mark_off = (off_t)ray_col_idx_mark_off(enc);
    if (pread(fd, &mg, 4, mark_off) != 4 || fstat(fd, &st) != 0 || st.st_size < RAY_HDR_SIZE) {
        close(fd);
        return RAY_ERR_IO;
    }
    if (mg == COL_IDX_AUX_MAGIC) { close(fd); return RAY_ERR_CORRUPT; }   /* indexed already */
    if (!col_fs_reserves(fd)) { close(fd); return RAY_ERR_NYI; }
    col_region_t r = { .fd = fd, .payload_end = (int64_t)st.st_size,
                       .region_off = ((int64_t)st.st_size + 31) & ~(int64_t)31 };
    ray_err_t err = ray_index_hash_build_region(col, col_region_map, &r, tr);
    ray_hash_mark_t tm = tr ? ray_hash_trace_mark() : (ray_hash_mark_t){0};
    /* the pages stay in the page cache, dirty: the writeback is the kernel's */
    if (r.map) munmap(r.map, r.map_len);
    if (err == RAY_OK) {
        if (col_hash_inject("premarker")) _exit(86);
        /* the region is in the file before the marker claims it */
        mg = COL_IDX_AUX_MAGIC;
        if (pwrite(fd, &mg, 4, mark_off) != 4) err = RAY_ERR_IO;
    }
    /* Without the marker the loader requires the exact payload length.
     * Best effort, as in ray_col_append_index. */
    if (err != RAY_OK) (void)!ftruncate(fd, (off_t)r.payload_end);
    /* A region that could not be allocated or mapped is no reason to go
     * without the index: the caller builds it in memory and appends it,
     * where a full disk is an ENOSPC like any other write. */
    if (err == RAY_ERR_IO && r.refused) err = RAY_ERR_NYI;
    if (close(fd) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    if (tr) ray_hash_trace_add(tr, RAY_HXT_APPEND, tm, 0);
    return err;
#endif
}

/* Does the payload hold the type's null sentinel anywhere?  Sequential
 * read with an early return on the first hit; resolves a slice through
 * its parent like every other reader.  Types without a sentinel (BOOL,
 * U8, SYM, STR, GUID, LIST) answer false — their null state is in-band
 * or absent, and the bit means nothing to them on disk. */
static bool col_payload_has_nulls(ray_t* vec) {
    int64_t n = vec->len;
    if (n <= 0 || vec->type == RAY_BOOL) return false;   /* BOOL has no null (and Bits no bytes) */
    if (ray_is_gen(vec) || ray_is_delta(vec) || ray_is_runs(vec)) return (vec->attrs & RAY_ATTR_HAS_NULLS) != 0;   /* exact for Range / Const / Delta / Runs */
    if (ray_is_vdictb(vec)) {                        /* the null code is the dictionary's size */
        if (!(vec->attrs & RAY_ATTR_HAS_NULLS)) return false;
        uint32_t m = (uint32_t)ray_vdict_n(vec);
        for (int64_t i = 0; i < n; i++) if (ray_vdictb_code(vec, i) >= m) return true;
        return false;
    }
    if (ray_is_lanes(vec)) {                         /* the null lanes / codes */
        if (!(vec->attrs & RAY_ATTR_HAS_NULLS)) return false;
        for (int64_t i = 0; i < n; i++) if (ray_packed_is_null(vec, i)) return true;
        return false;
    }
    const void* p = ray_data(vec);
    switch (vec->type) {
        case RAY_F64: {
            const double* d = (const double*)p;
            for (int64_t i = 0; i < n; i++) if (d[i] != d[i]) return true;
            return false;
        }
        case RAY_F32: {
            const float* d = (const float*)p;
            for (int64_t i = 0; i < n; i++) if (d[i] != d[i]) return true;
            return false;
        }
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: {
            const int64_t* d = (const int64_t*)p;
            for (int64_t i = 0; i < n; i++) if (d[i] == NULL_I64) return true;
            return false;
        }
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            const int32_t* d = (const int32_t*)p;
            for (int64_t i = 0; i < n; i++) if (d[i] == NULL_I32) return true;
            return false;
        }
        case RAY_I16: {
            const int16_t* d = (const int16_t*)p;
            for (int64_t i = 0; i < n; i++) if (d[i] == NULL_I16) return true;
            return false;
        }
        default: return false;
    }
}

/* --------------------------------------------------------------------------
 * Column file layouts (major 6): a fixed-width column file is the 64-byte
 * header followed by the payload in the header's encoding, exactly the
 * in-memory layout.  Plain rows (enc PLAIN / a SYM's Codes width) keep bytes
 * 0-31 zero; Bits, Range, Const and Packed persist their stats (0-15) and
 * operands (16-31: Range start / step, Const value, Packed base) and their
 * payload (Bits words and summaries, Packed lanes, none for Range / Const).
 * Bytes 32-47 (ctx, side) are pointers and go to disk zero, but for the
 * index marker in the side word.  Loading maps the file and rebuilds the
 * pointers only: the column arrives encoded, nothing decoded.
 * -------------------------------------------------------------------------- */

/* Bytes of the payload a header describes (rows, bits, lanes; 0 for a
 * Range / Const); the STR pool region is not part of it. */
static size_t col_payload_bytes(const ray_t* h) {
    return ray_block_size((ray_t*)h) - RAY_HDR_SIZE;
}

/* A Dict file (vec/vdict.h): the codes, then the dictionary's values from
 * the next 8-byte boundary (a SYM's: 8-byte positions in the table's
 * symfile); opB on disk holds the dictionary's size, opA (a pointer) zero.
 * One file per column keeps a splayed table's file set as it is (no sidecar
 * name to rename, sweep or list), and the dictionary is small: the loader
 * copies it to the heap and maps the codes in place. */
static inline uint8_t col_dict_esz(int8_t t) { return t == RAY_SYM ? 8 : ray_elem_size(t); }
static inline size_t col_dict_off(const ray_t* h) {
    return (col_payload_bytes(h) + 7) & ~(size_t)7;          /* from the payload's start */
}
/* Bytes after the header the file holds for its payload: the payload, and
 * for a Dict its dictionary. */
static size_t col_file_payload_bytes(const ray_t* h) {
    if (!ray_is_dict_any(h)) return col_payload_bytes(h);
    return col_dict_off(h) + (size_t)h->enc_dict_pad * col_dict_esz(h->type);
}

/* A Dict file's sum stat (vec/esum.h), kept in ctx on disk; read before
 * the pointer words are cleared. */
static inline int64_t col_disk_dict_sum(const ray_t* h) {
    int64_t s = 0;
    if (ray_is_dict_any(h)) memcpy(&s, (const uint8_t*)h + 32, 8);
    return s;
}

/* Rebuild a loaded header's runtime words: an encoding keeps its stats and
 * operands (bytes 0-31) and zeroes ctx and side (where its index marker
 * sits); plain rows zero all of 0-47 (b16 held the marker). */
static inline void col_hdr_clear_ptrs(ray_t* h) {
    if (h->enc & RAY_VENC_NONRESIDENT) memset((uint8_t*)h + 32, 0, 16);
    else ray_hdr_clear_ext(h);
}

/* Bits / Range / Const / Packed / Dict: written as the payload itself (a
 * Gather never: its rows are decoded and encoded afresh). */
static bool col_layout_encoded(const ray_t* v) {
    return (ray_is_bits(v) || ray_is_fill(v)) && !ray_is_gather(v) &&
           !(ray_is_delta(v) && ray_delta_is_win(v));   /* a window saves compacted */
}

/* Distinct values a column's dictionary may hold when its codes are 4 bytes
 * (the writer's hash stays bounded). */
#define COL_DICT_MAX ((int64_t)1 << 20)

/* rows d (n of type t) as a Dict whose codes are narrower than row_w bytes
 * and whose codes and dictionary are smaller than n * row_w; NULL when none
 * is (an owned error on oom). */
/* Bytes a Dict (byte or sub-byte codes) takes on disk: codes, dictionary, pad. */
static uint64_t col_dict_bytes(const ray_t* o) {
    uint64_t codes = ray_is_vdictb(o) ? ray_vdictb_bytes(o->len, ray_vdictb_bits(o))
                                      : (uint64_t)o->len * ray_vdict_cw(o);
    return codes + (uint64_t)ray_vdict_n(o) * col_dict_esz(o->type) + 8;
}

static ray_t* col_layout_dict(int8_t t, const uint8_t* d, int64_t n, uint8_t row_w) {
    if (row_w <= 1 || !ray_vdict_type_ok(t)) return NULL;
    int64_t maxd = row_w == 2 ? 255 : row_w == 4 ? 65535 : COL_DICT_MAX;
    ray_t* o = ray_vdict_build(t, d, n, maxd);
    if (!o || RAY_IS_ERR(o)) return o;
    ray_t* b = ray_vdictb_narrow(o);                 /* at most 16 values: sub-byte codes */
    if (b && RAY_IS_ERR(b)) { ray_release(o); return b; }
    if (b) { ray_release(o); o = b; }
    if (col_dict_bytes(o) >= (uint64_t)n * row_w) { ray_release(o); return NULL; }
    return o;
}

/* Bytes a Runs file of nr runs of type t takes past its header. */
static inline uint64_t col_runs_bytes(int8_t t, int64_t nr) { return ray_runs_bytes(t, nr); }

/* rows d (n of type t) as Runs when its runs take fewer than `best` bytes;
 * NULL otherwise.  The count stops as soon as it passes the budget. */
static ray_t* col_layout_runs(int8_t t, const uint8_t* d, int64_t n, uint64_t best) {
    if (!ray_runs_type_ok(t) || n < 2) return NULL;
    int64_t max = (int64_t)(best / (8u + (uint64_t)ray_runs_esz(t)));
    if (max < 1) return NULL;
    int64_t nr = ray_runs_count(t, d, n, max);
    if (nr > max || col_runs_bytes(t, nr) >= best) return NULL;
    return ray_runs_build(t, d, n, nr, NULL);
}

/* A plain fixed-width column in the narrowest encoding its rows admit, or
 * NULL (written as rows): BOOL as Bits; one value as Const; an integer
 * arithmetic sequence as Range; an integer column whose bounds fit a
 * narrower lane as Packed; few distinct values as Dict when its codes and
 * dictionary are smaller than the rows (or the Packed lanes); an I32 / I64
 * / temporal column whose neighbouring rows lie close (a sorted time
 * column) as Delta when its blocks are smaller than all of those and than
 * three quarters of the rows (vec/delta.h).  One pass finds the bounds, the
 * null rows and whether the rows are one value or one sequence; the Packed
 * lanes are a second; a Dict a bounded hash pass and its codes; a Delta a
 * block scan (across the pool) and its lanes.  An owned error on oom. */
static ray_t* col_layout_encode(ray_t* vec) {
    int64_t n = vec->len;
    int8_t t = vec->type;
    if (n <= 0 || ((vec->enc & RAY_VENC_NONRESIDENT) && !ray_is_view(vec))) return NULL;
    if (vec->attrs & RAY_ATTR_HAS_LINK) return NULL;   /* a linked column keeps its row ids as rows */
    if (t == RAY_BOOL) return ray_bits_from_bool(vec);
    if (t == RAY_SYM || t == RAY_STR || !ray_const_type_ok(t)) return NULL;
    const uint8_t* d = (const uint8_t*)ray_data(vec);
    if (!d) return ray_error("oom", NULL);
    uint8_t esz = ray_elem_size(t);
    bool ints = t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || t == RAY_DATE ||
                t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
    if (!ints) {                                     /* floats, GUID: one value, Runs, a Dict or rows */
        bool one = true;
        for (int64_t i = 1; i < n && one; i++) one = memcmp(d + (size_t)i * esz, d, esz) == 0;
        if (one) return ray_const_new(t, d, n);
        ray_t* dv = col_layout_dict(t, d, n, esz);
        if (dv && RAY_IS_ERR(dv)) return dv;
        ray_t* rv = col_layout_runs(t, d, n, dv ? col_dict_bytes(dv) : (uint64_t)n * esz);
        if (rv && RAY_IS_ERR(rv)) { if (dv) ray_release(dv); return rv; }
        if (rv) { if (dv) ray_release(dv); return rv; }
        return dv;
    }
    #define COL_ROW(i) (esz == 1 ? (int64_t)d[i] : esz == 2 ? (int64_t)((const int16_t*)(const void*)d)[i] : \
                        esz == 4 ? (int64_t)((const int32_t*)(const void*)d)[i] : ((const int64_t*)(const void*)d)[i])
    int64_t nullv = esz == 1 ? INT64_MIN : esz == 2 ? NULL_I16 : esz == 4 ? NULL_I32 : NULL_I64;
    int64_t r0 = COL_ROW(0), lo = INT64_MAX, hi = INT64_MIN, prev = r0;
    bool nulls = false, same = true, seq = n >= 2;
    int64_t step = 0;
    if (seq) {
        int64_t r1 = COL_ROW(1);
        __int128 st = (__int128)r1 - r0;
        seq = st != 0 && st >= INT64_MIN && st <= INT64_MAX;
        step = (int64_t)st;
    }
    for (int64_t i = 0; i < n; i++) {
        int64_t r = COL_ROW(i);
        same &= r == r0;
        if (i) seq &= (__int128)r - prev == step;
        prev = r;
        if (r == nullv) { nulls = true; continue; }
        if (r < lo) lo = r;
        if (r > hi) hi = r;
    }
    if (same) return ray_const_new(t, d, n);
    if (seq && !nulls && ray_range_type_ok(t)) {
        ray_t* r = ray_range_try(t, r0, step, n);
        if (r) return r;
    }
    uint8_t lw = ray_packed_type_ok(t) ? ray_packed_width(t, lo > hi ? 0 : lo, lo > hi ? 0 : hi) : 0;
    ray_t* dv = col_layout_dict(t, d, n, lw ? lw : esz);   /* codes narrower than the lanes / rows */
    if (dv && RAY_IS_ERR(dv)) return dv;
    /* Runs when its runs beat the Dict, the lanes and the rows */
    size_t best = dv ? (size_t)col_dict_bytes(dv) : (size_t)n * (lw ? lw : esz);
    ray_t* rv = col_layout_runs(t, d, n, best);
    if (rv && RAY_IS_ERR(rv)) { if (dv) ray_release(dv); return rv; }
    if (rv) best = (size_t)col_runs_bytes(t, ray_runs_n(rv));
    if (ray_delta_type_ok(t) && n >= RAY_DELTA_MIN_ROWS) {
        /* Delta when its blocks beat all of those */
        size_t cap = ray_delta_want_bytes(t, n);
        if (best - 1 < cap) cap = best - 1;
        ray_t* dl = ray_delta_from_plain(t, d, n, cap);
        if (dl && RAY_IS_ERR(dl)) { if (dv) ray_release(dv); if (rv) ray_release(rv); return dl; }
        if (dl) { if (dv) ray_release(dv); if (rv) ray_release(rv); return dl; }
    }
    if (rv) { if (dv) ray_release(dv); return rv; }
    if (dv) return dv;
    if (!lw) return NULL;
    if (lo > hi) lo = hi = 0;
    ray_t* o = ray_packed_new(t, lw, lo, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint32_t nl = ray_packed_null_lane(lw);
    int64_t sum = 0;
    bool sok = true;
    for (int64_t i = 0; i < n; i++) {
        int64_t r = COL_ROW(i);
        if (r != nullv) ray_esum_add(&sum, &sok, r);
        uint32_t lane = r == nullv ? nl : (uint32_t)((uint64_t)r - (uint64_t)lo);
        switch (lw) {
        case 1:  ((uint8_t*)(void*)o->data)[i]  = (uint8_t)lane; break;
        case 2:  ((uint16_t*)(void*)o->data)[i] = (uint16_t)lane; break;
        default: ((uint32_t*)(void*)o->data)[i] = lane; break;
        }
    }
    #undef COL_ROW
    ray_packed_set_stats(o, lo, hi, nulls);
    ray_enc_sum_set(o, sum, sok);                    /* the exact total, free in this pass (vec/esum.h) */
    return o;
}

static ray_err_t col_save_impl(ray_t* vec, const char* path, bool durable,
                               uint8_t layout) {
    if (!vec || RAY_IS_ERR(vec)) return RAY_ERR_TYPE;
    if (!path) return RAY_ERR_IO;
    if (RAY_UNLIKELY(ray_is_delta(vec) && ray_delta_is_win(vec))) {
        /* a Delta window: its rows with blocks of their own */
        ray_t* d = ray_delta_compact(vec);
        if (!d || RAY_IS_ERR(d)) { if (d) ray_error_free(d); return RAY_ERR_OOM; }
        ray_err_t e = col_save_impl(d, path, durable, layout);
        ray_release(d);
        return e;
    }
    if (RAY_UNLIKELY(ray_is_gather(vec))) {
        /* the gathered rows, in the encoding the writer picks for them */
        ray_t* d = ray_gather_decode(vec);
        if (!d || RAY_IS_ERR(d)) { if (d) ray_error_free(d); return RAY_ERR_OOM; }
        ray_err_t e = col_save_impl(d, path, durable,
                                    layout == RAY_COL_LAYOUT_KEEP ? RAY_COL_LAYOUT_ENCODE : layout);
        ray_release(d);
        return e;
    }

    /* Build temp path for crash-safe write: write tmp, fsync, atomic rename */
    char tmp_path[1024];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path))
        return RAY_ERR_IO;

    /* String list: RAY_LIST of -RAY_STR atoms */
    if (is_str_list(vec)) {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) return RAY_ERR_IO;
        ray_err_t err = col_save_str_list(vec, f);
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
        if (err != RAY_OK) { remove(tmp_path); return err; }
        goto fsync_and_rename;
    }

    /* Generic list */
    if (vec->type == RAY_LIST) {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) return RAY_ERR_IO;
        ray_err_t err = col_save_list(vec, f);
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
        if (err != RAY_OK) { remove(tmp_path); return err; }
        goto fsync_and_rename;
    }

    /* Table */
    if (vec->type == RAY_TABLE) {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) return RAY_ERR_IO;
        ray_err_t err = col_save_table(vec, f);
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
        if (err != RAY_OK) { remove(tmp_path); return err; }
        goto fsync_and_rename;
    }

    /* Explicit allowlist of serializable types */
    if (!is_serializable_type(vec->type))
        return RAY_ERR_NYI;

    /* Bare column files keep PROCESS-LOCAL semantics for RAY_SYM: cells
     * are runtime intern ids (header rc = global count for the fast
     * reject).  A FILE-domain vec (a loaded splayed column saved through
     * this entry point) stores positions in ITS symfile — re-express
     * them as runtime ids via the domain LUT so the written file means
     * the same thing every bare-save file means.  Splayed table saves
     * never come here for SYM columns (ray_col_save_sym_encoded). */
    void*   sym_xlate = NULL;
    uint8_t sym_xlate_w = 0;
    if (vec->type == RAY_SYM &&
        ray_sym_vec_domain(vec) != ray_sym_runtime_domain()) {
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
        const int64_t* lut = ray_sym_domain_runtime_lut(dom);
        if (!lut) return RAY_ERR_OOM;
        int64_t dcount = ray_sym_domain_count(dom);
        uint8_t w = ray_sym_dict_width((int64_t)ray_sym_count());
        uint8_t wesz = (uint8_t)(1u << w);
        if (vec->len > 0 && (uint64_t)vec->len > SIZE_MAX / wesz)
            return RAY_ERR_IO;
        sym_xlate = ray_alloc_raw(vec->len > 0 ? (size_t)vec->len * wesz : 1);
        if (!sym_xlate) return RAY_ERR_OOM;
        const void* src = ray_data(vec); /* slice-safe */
        for (int64_t i = 0; i < vec->len; i++) {
            int64_t pos = ray_read_sym(src, i, RAY_SYM, ray_sym_w(vec));
            if (pos < 0 || pos >= dcount) {
                ray_free_raw(sym_xlate);
                return RAY_ERR_CORRUPT;
            }
            ray_write_sym(sym_xlate, i, (uint64_t)lut[pos], RAY_SYM, w);
        }
        /* Translation reorders ids — SORTED no longer holds. */
        sym_xlate_w = w;
    }

    /* The layout: an encoded column as itself, a plain one encoded when
     * the save asks for it (col_layout_encode), else rows. */
    ray_t* enc_tmp = NULL;
    if (layout == RAY_COL_LAYOUT_ENCODE && !sym_xlate) {
        enc_tmp = col_layout_encode(vec);
        if (enc_tmp && RAY_IS_ERR(enc_tmp)) {
            ray_err_t e = ray_err_from_obj(enc_tmp);
            ray_error_free(enc_tmp);
            return e;
        }
    }
    ray_t* const src_vec = vec;
    if (enc_tmp) vec = enc_tmp;
    /* a SYM (a Const of runtime ids) is always rows: the loaders bound-check
     * a SYM file's cells */
    const bool as_is = layout != RAY_COL_LAYOUT_ROWS && col_layout_encoded(vec) && vec->type != RAY_SYM;

    {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) { ray_free_raw(sym_xlate); if (enc_tmp) ray_release(enc_tmp); return RAY_ERR_IO; }

        /* Write a clean header (mmod=0, rc=0) */
        ray_t header;
        memcpy(&header, vec, RAY_HDR_SIZE);
        header.mmod = 0;
        /* Stamp the format major version into `order` (replaces the prior
         * `header.order = 0`); see col.h.  The runtime bytes are cleared
         * below. */
        ray_col_stamp_format(&header);
        /* For RAY_SYM: store sym count in rc field (always 0 on disk otherwise).
         * This serves as O(1) fast-reject metadata on load. */
        header.rc = (vec->type == RAY_SYM) ? ray_sym_count() : 0;
        /* STR: every pooled descriptor goes to disk with its content hash
         * (filled in below; col.h). */

        /* Bytes 0-47 (statistics, operands, ctx, side) are runtime state:
         * the index pointer, link target (sym IDs are process-local; the
         * `.link` sidecar written below carries the target by name), slice
         * parent/offset, SYM domain and STR pool pointers never reach disk.
         * b16[0..3] is the generation discriminator: only the index marker
         * stamped below lives there. */
        /* STR indexes (dict, hash) are appended after the pool by the
         * splayed builder (ray_col_append_index), which stamps the marker
         * itself and refuses a file already carrying one — so a STR save
         * must not stamp it here. */
        bool persist_index = ray_vec_index(src_vec) != NULL && vec->type != RAY_STR;
        /* Only the persisted bits reach disk (HAS_LINK, ARENA are runtime
         * state; the sidecar pointer is zeroed below); loaders take the
         * header as written. */
        header.attrs &= COL_DISK_ATTRS_MASK;
        if (as_is) {
            /* the encoding's stats and operands (bytes 0-31) are its data;
             * a verified order the source carried stays */
            header.attrs |= (uint8_t)(src_vec->attrs & RAY_ATTR_SORTED);
            memset((uint8_t*)&header + 32, 0, 16);
            if (ray_is_dict_any(vec)) {              /* the dictionary's size, not its pointer; */
                int64_t es = vec->enc_dict_pad;      /* the sum stat (vec/esum.h) rides in ctx */
                header.enc_dict = NULL;
                header.enc_dict_pad = vec->enc_dict->len;
                memcpy((uint8_t*)&header + 32, &es, 8);
            }
        } else {
            /* A view is written as its elements; a SYM's width is its Codes enc. */
            header.enc = RAY_VENC_PLAIN;
            if (vec->type == RAY_SYM) ray_sym_set_w(&header, sym_xlate ? sym_xlate_w : ray_sym_w(vec));
            ray_hdr_clear_ext(&header);
        }
        /* The persisted HAS_NULLS bit is load-bearing for every reader
         * (nothing rescans on load), so derive it from the payload rather
         * than trust the producer: a column that holds a sentinel is
         * written with the bit set whatever the in-memory header said
         * (#495).  Only ever sets — a spurious set costs a slow path, a
         * missing one costs the answer. */
        if (!(header.attrs & RAY_ATTR_HAS_NULLS) && col_payload_has_nulls(vec))
            header.attrs |= RAY_ATTR_HAS_NULLS;
        /* FILE-domain SYM re-expressed to runtime ids: width follows the
         * global table, SORTED dropped (id order changed). */
        if (sym_xlate)
            header.attrs &= (uint8_t)~RAY_ATTR_SORTED;

        /* Stamp the "index present" marker into the reserved aux (after all
         * other aux manipulation). */
        if (persist_index) {
            ray_col_stamp_index(&header);
        }

        size_t written = fwrite(&header, 1, RAY_HDR_SIZE, f);
        if (written != RAY_HDR_SIZE) { fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); if (enc_tmp) ray_release(enc_tmp); return RAY_ERR_IO; }

        if (as_is) {
            /* the payload as it is in memory: Bits words and summaries,
             * Packed lanes, nothing for a Range / Const */
            size_t pb = col_payload_bytes(vec);
            if (pb && fwrite(vec->data, 1, pb, f) != pb) {
                fclose(f); remove(tmp_path); if (enc_tmp) ray_release(enc_tmp); return RAY_ERR_IO;
            }
            if (ray_is_dict_any(vec)) {              /* the dictionary after the codes */
                static const uint8_t z8[8] = {0};
                size_t pad = col_dict_off(vec) - pb, db = (size_t)vec->enc_dict->len * col_dict_esz(vec->type);
                if ((pad && fwrite(z8, 1, pad, f) != pad) ||
                    (db && fwrite(vec->enc_dict->data, 1, db, f) != db)) {
                    fclose(f); remove(tmp_path); if (enc_tmp) ray_release(enc_tmp); return RAY_ERR_IO;
                }
                pb = col_dict_off(vec) + db;
            }
            ray_err_t ie = RAY_OK;
            if (persist_index) {
                int64_t pend = RAY_HDR_SIZE + (int64_t)pb;
                int64_t pad = ((pend + 31) & ~(int64_t)31) - pend;
                static const uint8_t z32[32] = {0};
                if (pad > 0 && fwrite(z32, 1, (size_t)pad, f) != (size_t)pad) ie = RAY_ERR_IO;
                ray_index_t* ix = ray_index_payload(ray_vec_index(src_vec));
                if (ie == RAY_OK && !ray_index_inline_write_file(f, ix)) ie = RAY_ERR_IO;
            }
            if (enc_tmp) ray_release(enc_tmp);
            vec = src_vec;
            if (fclose(f) != 0 && ie == RAY_OK) ie = RAY_ERR_IO;
            if (ie != RAY_OK) { remove(tmp_path); return ie; }
            goto fsync_and_rename;
        }

        /* Write data */
        if (vec->len < 0) { fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); return RAY_ERR_CORRUPT; }
        uint8_t esz = ray_sym_elem_size(vec->type,
                                        sym_xlate ? sym_xlate_w : ray_sym_w(vec));
        if (esz == 0 && vec->len > 0) { fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); return RAY_ERR_TYPE; }
        /* Overflow check: ensure len*esz fits in size_t with header room */
        if ((uint64_t)vec->len > (SIZE_MAX - RAY_HDR_SIZE) / (esz ? esz : 1)) {
            fclose(f);
            remove(tmp_path);
            ray_free_raw(sym_xlate);
            return RAY_ERR_IO;
        }
        size_t data_size = (size_t)vec->len * esz;

        void* data;
        if (sym_xlate) {
            data = sym_xlate;
        } else if (ray_is_view(vec)) {
            /* Validate slice bounds before computing data pointer */
            ray_t* parent = vec->slice_parent;
            if (!parent || vec->slice_offset < 0 ||
                vec->slice_offset + vec->len > parent->len) {
                fclose(f);
                remove(tmp_path);
                return RAY_ERR_IO;
            }
            data = (char*)ray_data(parent) + vec->slice_offset * esz;
        } else if (ray_is_bits(vec) || ray_is_fill(vec)) {
            data = NULL;                  /* Bits / Range / Const / Packed: generated block by block below */
        } else {
            data = ray_data(vec);
        }

        /* A slice uses this union arm for slice_offset, not str_pool. */
        ray_t* str_pool_owner = ray_is_view(vec) ? vec->slice_parent : vec;
        size_t str_pool_start = SIZE_MAX, str_pool_end = 0;
        if (data_size > 0 && vec->type == RAY_STR) {
            /* Pooled descriptors are written with their content hash filled
             * in (col.h).  They are staged through a bounded
             * buffer: the source may be a mapped or shared column, and a
             * save must not write into it.  A hash the column already
             * caches is reused; a missing one (lazy, 0) is computed here. */
            const ray_str_t* src = (const ray_str_t*)data;
            const char* pool_base = NULL;
            size_t pool_len = 0;
            if (str_pool_owner->str_pool && !RAY_IS_ERR(str_pool_owner->str_pool) &&
                str_pool_owner->str_pool->len > 0) {
                pool_base = (const char*)ray_data(str_pool_owner->str_pool);
                pool_len  = (size_t)str_pool_owner->str_pool->len;
            }
            /* Find the exact pool span used by this column before streaming
             * descriptors: their offsets must be rebased by its first byte. */
            for (int64_t i = 0; i < vec->len; i++) {
                if (ray_str_is_inline(&src[i])) continue;
                if (!pool_base || src[i].pool_off > pool_len ||
                    src[i].len > pool_len - src[i].pool_off) {
                    fclose(f); remove(tmp_path); return RAY_ERR_CORRUPT;
                }
                if ((size_t)src[i].pool_off < str_pool_start)
                    str_pool_start = (size_t)src[i].pool_off;
                size_t end = (size_t)src[i].pool_off + (size_t)src[i].len;
                if (end > str_pool_end) str_pool_end = end;
            }
            ray_str_t buf[1024];
            for (int64_t off = 0; off < vec->len; ) {
                int64_t cnt = vec->len - off < 1024 ? vec->len - off : 1024;
                memcpy(buf, src + off, (size_t)cnt * sizeof(ray_str_t));
                for (int64_t i = 0; i < cnt; i++) {
                    if (ray_str_is_inline(&buf[i])) continue;
                    buf[i].hash32 = ray_str_t_hash32(&buf[i], pool_base);
                    buf[i].pool_off -= str_pool_start;
                }
                written = fwrite(buf, 1, (size_t)cnt * sizeof(ray_str_t), f);
                if (written != (size_t)cnt * sizeof(ray_str_t)) {
                    fclose(f); remove(tmp_path); return RAY_ERR_IO;
                }
                off += cnt;
            }
        } else if (data_size > 0 && ray_is_bits(vec)) {
            /* the file holds plain bytes: a Bits column unpacks a block at a
             * time into the write, never through its pinned decode */
            uint8_t bbuf[8192];
            for (int64_t off = 0; off < vec->len; off += (int64_t)sizeof bbuf) {
                int64_t cnt = vec->len - off < (int64_t)sizeof bbuf ? vec->len - off : (int64_t)sizeof bbuf;
                ray_bits_decode_range(vec, off, cnt, bbuf);
                if (fwrite(bbuf, 1, (size_t)cnt, f) != (size_t)cnt) {
                    fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); return RAY_ERR_IO;
                }
            }
        } else if (data_size > 0 && ray_is_fill(vec)) {
            /* the file holds plain rows: a Range / Const / Packed generates
             * a block at a time into the write, never through a pinned decode */
            _Alignas(8) uint8_t gbuf[8192];
            int64_t per = (int64_t)(sizeof gbuf / esz);
            for (int64_t off = 0; off < vec->len; off += per) {
                int64_t cnt = vec->len - off < per ? vec->len - off : per;
                ray_fill_rows(vec, off, cnt, gbuf);
                if (fwrite(gbuf, esz, (size_t)cnt, f) != (size_t)cnt) {
                    fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); return RAY_ERR_IO;
                }
            }
        } else if (data_size > 0) {
            written = fwrite(data, 1, data_size, f);
            if (written != data_size) { fclose(f); remove(tmp_path); ray_free_raw(sym_xlate); return RAY_ERR_IO; }
        }
        ray_free_raw(sym_xlate);
        sym_xlate = NULL;

        if (vec->type == RAY_STR) {
            /* Persist just the span referenced by this column.  A sliced
             * STR vector may share both an unused prefix and an unused tail
             * of its parent's pool. */
            size_t pool_size = str_pool_start == SIZE_MAX ? 0 : str_pool_end - str_pool_start;
            if (str_pool_end > col_str_pool_payload_len(str_pool_owner)) {
                fclose(f); remove(tmp_path); return RAY_ERR_CORRUPT;
            }
            ray_t pool_header;
            memset(&pool_header, 0, sizeof(pool_header));
            if (str_pool_owner->str_pool && !RAY_IS_ERR(str_pool_owner->str_pool)) {
                memcpy(&pool_header, str_pool_owner->str_pool, RAY_HDR_SIZE);
                /* aux is runtime-only state and one of its arms is a live
                 * heap pointer — the shared-mapping descriptor a mapped pool
                 * carries.  Only bytes 16-31 were being scrubbed, so that
                 * address went to disk verbatim and survived into the next
                 * generation of the file. */
                ray_hdr_clear_ext(&pool_header);
            }
            pool_header.mmod = 0;
            pool_header.order = 0;
            pool_header.type = RAY_U8;
            pool_header.attrs = 0;
            pool_header.rc = 0;
            pool_header.len = (int64_t)pool_size;
            written = fwrite(&pool_header, 1, RAY_HDR_SIZE, f);
            if (written != RAY_HDR_SIZE) { fclose(f); remove(tmp_path); return RAY_ERR_IO; }
            if (pool_size > 0) {
                if (!str_pool_owner->str_pool || RAY_IS_ERR(str_pool_owner->str_pool)) {
                    fclose(f);
                    remove(tmp_path);
                    return RAY_ERR_CORRUPT;
                }
                written = fwrite((const char*)ray_data(str_pool_owner->str_pool) + str_pool_start,
                                 1, pool_size, f);
                if (written != pool_size) { fclose(f); remove(tmp_path); return RAY_ERR_IO; }
            }
        }

        /* Inline index region (numeric and SYM columns; STR routes through dict
         * instead).  SYM carries RAY_IDX_HASH when the grouped attr is set;
         * the existing `persist_index && vec->type != RAY_STR` guard already
         * admits it.  Pad the payload to a 32-byte boundary, then append the
         * raw 32-aligned ray_t blocks (RAY_INDEX object + child vecs) the
         * loader mmaps in place.  Payload end here is RAY_HDR_SIZE + data_size (no
         * str_pool on an indexed numeric/SYM column). */
        if (persist_index && vec->type != RAY_STR) {
            int64_t payload_end = RAY_HDR_SIZE + (int64_t)data_size;
            int64_t region_off  = (payload_end + 31) & ~(int64_t)31;
            int64_t pad         = region_off - payload_end;
            static const uint8_t zeros[32] = {0};
            if (pad > 0 && fwrite(zeros, 1, (size_t)pad, f) != (size_t)pad) {
                fclose(f); remove(tmp_path); return RAY_ERR_IO;
            }
            ray_index_t* ix = ray_index_payload(ray_vec_index(vec));
            /* A file holds no delta (#595): a hash carrying one is
             * written with it folded in. */
            ray_t* full = NULL;
            if (ray_index_hash_has_delta(vec)) {
                full = ray_index_hash_rebuild(vec);
                if (!full) { fclose(f); remove(tmp_path); return RAY_ERR_OOM; }
                ix = ray_index_payload(full);
            }
            int64_t rsize = ray_index_inline_size(ix);
            uint8_t* rbuf = (uint8_t*)ray_calloc_raw((size_t)(1) * ((size_t)rsize));
            if (!rbuf) {
                if (full) ray_release(full);
                fclose(f); remove(tmp_path); return RAY_ERR_OOM;
            }
            ray_index_inline_write(rbuf, ix);
            if (full) ray_release(full);
            size_t rw = fwrite(rbuf, 1, (size_t)rsize, f);
            ray_free_raw(rbuf);
            if (rw != (size_t)rsize) { fclose(f); remove(tmp_path); return RAY_ERR_IO; }
        }

        if (fclose(f) != 0) { remove(tmp_path); return RAY_ERR_IO; }
    }

fsync_and_rename:;
    ray_err_t err = RAY_OK;
    if (durable) {
        /* Fsync temp file for durability */
        ray_fd_t tmp_fd = ray_file_open(tmp_path, RAY_OPEN_READ | RAY_OPEN_WRITE);
        if (tmp_fd == RAY_FD_INVALID) { remove(tmp_path); return RAY_ERR_IO; }
        err = ray_file_sync(tmp_fd);
        ray_file_close(tmp_fd);
        if (err != RAY_OK) { remove(tmp_path); return err; }
    }

    /* Atomic rename: tmp -> final path */
    err = ray_file_rename(tmp_path, path);
    if (err != RAY_OK) { remove(tmp_path); return err; }
    /* Durable: fsync the parent dir so the rename (the new dir entry) is
     * persisted, not just the file contents. */
    if (durable) {
        err = ray_file_sync_dir(path);
        if (err != RAY_OK) return err;
    }

    /* Linked-column sidecar: write `<path>.link` containing the target
     * table's sym name (text form) so it survives the per-process
     * sym-ID re-assignment.  Remove any stale `.link` from a previous
     * save when the current vec is unlinked. */
    {
        char link_path[1024];
        size_t plen = strlen(path);
        if (plen + 6 < sizeof(link_path)) {
            memcpy(link_path, path, plen);
            memcpy(link_path + plen, ".link", 6);
            if (vec->attrs & RAY_ATTR_HAS_LINK) {
                ray_t* sym_str = ray_sym_str(vec->link_target);
                const char* sp = sym_str ? ray_str_ptr(sym_str) : NULL;
                size_t slen = sym_str ? ray_str_len(sym_str) : 0;
                if (sp && slen > 0) {
                    char tmp_link[1024];
                    memcpy(tmp_link, link_path, plen + 6);
                    if (plen + 10 < sizeof(tmp_link)) {
                        memcpy(tmp_link + plen + 5, ".tmp", 5);
                        FILE* lf = fopen(tmp_link, "wb");
                        if (lf) {
                            size_t wrote = fwrite(sp, 1, slen, lf);
                            fclose(lf);
                            if (wrote == slen) {
                                if (ray_file_rename(tmp_link, link_path) == RAY_OK
                                    && durable)
                                    (void)ray_file_sync_dir(link_path);
                            } else {
                                remove(tmp_link);
                            }
                        }
                    }
                }
            } else {
                /* No link on this column — clean stale sidecar if any. */
                remove(link_path);
            }
        }
    }

    return RAY_OK;
}

ray_err_t ray_col_save(ray_t* vec, const char* path) {
    return col_save_impl(vec, path, true, RAY_COL_LAYOUT_KEEP);
}

ray_err_t ray_col_save_bulk(ray_t* vec, const char* path) {
    return col_save_impl(vec, path, false, RAY_COL_LAYOUT_KEEP);
}

ray_err_t ray_col_save_layout(ray_t* vec, const char* path, bool durable, uint8_t layout) {
    return col_save_impl(vec, path, durable, layout);
}

/* --------------------------------------------------------------------------
 * ray_col_save_sym_encoded -- write a RAY_SYM column as positions in the
 * table's symfile domain (the flip, Task 7b).
 *
 * Width = ray_sym_dict_width(|domain|) — the table's vocabulary, not the
 * process dictionary.  Header rc = domain count at save time (the O(1)
 * fast-reject the loader checks against the FILE domain's count).
 * Caller contract: every distinct symbol of the column was interned into
 * `target`. Live-table writes must FLUSH the domain before this call (crash
 * ordering: sym → columns → .d). An import into a private staging directory
 * may defer that flush until all workers join, but must persist the complete
 * domain before publishing the root. An absent symbol is RAY_ERR_CORRUPT.
 * -------------------------------------------------------------------------- */

/* Row ids of a SYM column, a block at a time, in its own domain: a Const /
 * Dict's (runtime ids) generated, never its pinned decode. */
static void col_sym_rows(ray_t* vec, const void* sdata, int64_t off, int64_t cnt, int64_t* out) {
    if (RAY_UNLIKELY(ray_is_fill(vec))) { ray_fill_rows(vec, off, cnt, out); return; }
    uint8_t w = ray_sym_w(vec);
    for (int64_t i = 0; i < cnt; i++) out[i] = ray_read_sym(sdata, off + i, RAY_SYM, w);
}

/* A row's position in the target domain (the source's id when they are one
 * domain), through a small cache of the source ids met; -1 when absent. */
typedef struct { int64_t* key; int64_t* val; uint64_t mask; int64_t n; } col_symmap_t;

static int64_t col_sym_tpos(col_symmap_t* m, struct ray_sym_domain_s* src,
                            struct ray_sym_domain_s* target, int64_t pos) {
    if (src == target) return pos;
    uint64_t h = ((uint64_t)pos * 0x9E3779B97F4A7C15ull) >> 20;
    for (;;) {
        h &= m->mask;
        if (m->key[h] == pos) return m->val[h];
        if (m->key[h] == INT64_MIN) break;
        h++;
    }
    ray_t* s = ray_sym_domain_str(src, pos);
    int64_t t = s ? ray_sym_domain_find(target, ray_str_ptr(s), ray_str_len(s)) : -1;
    if ((uint64_t)m->n * 2 < m->mask) { m->key[h] = pos; m->val[h] = t; m->n++; }   /* full: uncached */
    return t;
}

typedef struct { int64_t pos; const char* p; size_t l; } col_sym_ent_t;
static int col_sym_ent_cmp(const void* a, const void* b) {
    const col_sym_ent_t* l = (const col_sym_ent_t*)a;
    const col_sym_ent_t* r = (const col_sym_ent_t*)b;
    size_t n = l->l < r->l ? l->l : r->l;
    int c = n ? memcmp(l->p, r->p, n) : 0;
    return c ? c : (l->l > r->l) - (l->l < r->l);
}


ray_err_t ray_col_save_sym_encoded(ray_t* vec, const char* path,
                                   struct ray_sym_domain_s* target,
                                   bool durable) {
    return ray_col_save_sym_layout_n(vec, path, target, durable, RAY_COL_LAYOUT_ROWS, 0);
}
ray_err_t ray_col_save_sym_encoded_n(ray_t* vec, const char* path,
                                     struct ray_sym_domain_s* target,
                                     bool durable, int64_t count) {
    return ray_col_save_sym_layout_n(vec, path, target, durable, RAY_COL_LAYOUT_ROWS, count);
}
ray_err_t ray_col_save_sym_layout(ray_t* vec, const char* path,
                                  struct ray_sym_domain_s* target,
                                  bool durable, uint8_t layout) {
    return ray_col_save_sym_layout_n(vec, path, target, durable, layout, 0);
}

/* Domains this large keep their positions as rows (the code table is
 * indexed by position). */
#define COL_SYM_ENC_MAX_DOMAIN ((int64_t)1 << 26)

/* The one writer: `layout` as ray_col_save_sym_layout, `count` as
 * ray_col_save_sym_encoded_n (0: the domain's count now). */
ray_err_t ray_col_save_sym_layout_n(ray_t* vec, const char* path,
                                    struct ray_sym_domain_s* target,
                                    bool durable, uint8_t layout, int64_t count) {
    if (!vec || RAY_IS_ERR(vec) || vec->type != RAY_SYM) return RAY_ERR_TYPE;
    if (!path || !target) return RAY_ERR_IO;
    if (vec->len < 0) return RAY_ERR_CORRUPT;

    struct ray_sym_domain_s* src = ray_sym_vec_domain(vec);
    int64_t dcount = ray_sym_domain_count(target);
    if (count > 0 && count < dcount) dcount = count;
    if (dcount > UINT32_MAX) return RAY_ERR_RANGE;
    uint8_t w = ray_sym_dict_width(dcount);
    uint8_t esz = (uint8_t)(1u << w);
    int64_t n = vec->len;
    const void* sdata = ray_is_fill(vec) ? NULL : ray_data(vec); /* slice-safe */

    ray_err_t err = RAY_OK;
    col_symmap_t mp = { 0 };
    if (src != target) {
        mp.mask = 4095;
        mp.key = (int64_t*)ray_alloc_raw(4096 * 8);
        mp.val = (int64_t*)ray_alloc_raw(4096 * 8);
        if (!mp.key || !mp.val) { ray_free_raw(mp.key); ray_free_raw(mp.val); return RAY_ERR_OOM; }
        for (int i = 0; i < 4096; i++) mp.key[i] = INT64_MIN;
    }
    int64_t rbuf[1024];

    /* The encoding: one symbol a Const, few a Dict (codes narrower than
     * the domain width's; at most 16 symbols sub-byte codes), runs of one
     * symbol (a table sorted by it) Runs, whichever is smallest, else the
     * positions. */
    uint8_t kind = 0;                                /* 0 rows, 1 Const, 2 Dict, 3 sub-byte Dict, 4 Runs */
    uint8_t cw = 0, cb = 0;
    int64_t cpos = 0, nd = 0;
    bool nulls = false;
    uint32_t* code_of = NULL;                        /* position -> code + 1 */
    int64_t* dpos = NULL;                            /* the dictionary: positions by string */
    int64_t nr = 0, rcap = 0, prevt = -1;            /* runs: count, buffer size, the last row's position */
    int64_t* rend = NULL;                            /* run ends, then (rval) their positions */
    int64_t* rval = NULL;
    /* a run budget: Runs must beat the positions by 4x to be worth a search per row */
    int64_t rmax = (int64_t)((uint64_t)n * esz / 16 / 4);
    bool want = n > 0 && !ray_vec_index(vec) && dcount <= COL_SYM_ENC_MAX_DOMAIN &&
                (layout == RAY_COL_LAYOUT_ENCODE ||
                 (layout == RAY_COL_LAYOUT_KEEP && (ray_is_dict_any(vec) || ray_is_const(vec) || ray_is_runs(vec))));
    if (want) {
        code_of = (uint32_t*)ray_calloc_raw((size_t)(dcount ? dcount : 1) * 4);
        dpos = (int64_t*)ray_alloc_raw(65536 * 8);
        if (!code_of || !dpos) err = RAY_ERR_OOM;
        bool many = false, runs = rmax > 0;
        for (int64_t off = 0; err == RAY_OK && (!many || runs) && off < n; off += 1024) {
            int64_t cnt = n - off < 1024 ? n - off : 1024;
            col_sym_rows(vec, sdata, off, cnt, rbuf);
            for (int64_t i = 0; i < cnt; i++) {
                int64_t t = col_sym_tpos(&mp, src, target, rbuf[i]);
                if (t < 0 || t >= dcount) { err = RAY_ERR_CORRUPT; break; }
                if (off + i == 0) cpos = t;
                if (runs && t != prevt) {             /* a new run */
                    if (nr == rmax) { runs = false; if (many) break; }
                    else {
                        if (nr == rcap) {
                            int64_t nc = rcap ? rcap * 2 : 256;
                            if (nc > rmax) nc = rmax;
                            int64_t* ne = (int64_t*)ray_alloc_raw((size_t)nc * 16);
                            if (!ne) { err = RAY_ERR_OOM; break; }
                            if (nr) { memcpy(ne, rend, (size_t)nr * 8); memcpy(ne + nc, rval, (size_t)nr * 8); }
                            ray_free_raw(rend);
                            rend = ne; rval = ne + nc; rcap = nc;
                        }
                        if (nr) rend[nr - 1] = off + i;
                        rval[nr++] = t;
                        prevt = t;
                    }
                }
                if (t == 0) { nulls = true; continue; }
                if (many || code_of[t]) continue;
                if (nd == 65535) { many = true; if (!runs) break; continue; }
                dpos[nd++] = t;
                code_of[t] = (uint32_t)nd;
            }
        }
        if (err == RAY_OK && runs && nr) rend[nr - 1] = n;
        if (err == RAY_OK) {
            uint64_t best = (uint64_t)n * esz;       /* the positions */
            if (!many && nd + (nulls ? 1 : 0) == 1) kind = 1;     /* one symbol (or every row null) */
            else {
                if (!many && (cb = ray_vdictb_width(nd, nulls)) != 0 &&
                    ray_vdictb_bytes(n, cb) + (uint64_t)nd * 8 + 8 < best) {
                    kind = 3; best = ray_vdictb_bytes(n, cb) + (uint64_t)nd * 8 + 8;
                } else if (!many && (cw = ray_vdict_width(RAY_SYM, nd)) != 0 && cw < esz &&
                           (uint64_t)n * cw + (uint64_t)nd * 8 + 8 < best) {
                    kind = 2; best = (uint64_t)n * cw + (uint64_t)nd * 8 + 8;
                }
                if (runs && nr && ray_runs_bytes(RAY_SYM, nr) * 4 < best) kind = 4;   /* a search per row: 4x smaller */
            }
        }
        if (err == RAY_OK && (kind == 2 || kind == 3)) {   /* the dictionary by string, codes by rank */
            col_sym_ent_t* e = (col_sym_ent_t*)ray_alloc_raw((size_t)nd * sizeof(*e));
            if (!e) err = RAY_ERR_OOM;
            for (int64_t k = 0; e && k < nd; k++) {
                ray_t* s = ray_sym_domain_str(target, dpos[k]);
                if (!s) { err = RAY_ERR_CORRUPT; break; }
                e[k] = (col_sym_ent_t){ dpos[k], ray_str_ptr(s), ray_str_len(s) };
            }
            if (err == RAY_OK) {
                qsort(e, (size_t)nd, sizeof(*e), col_sym_ent_cmp);
                for (int64_t k = 0; k < nd; k++) { dpos[k] = e[k].pos; code_of[e[k].pos] = (uint32_t)k + 1; }
            }
            ray_free_raw(e);
        }
    }

    char tmp_path[1024];
    if (err == RAY_OK && snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path))
        err = RAY_ERR_IO;
    FILE* f = err == RAY_OK ? fopen(tmp_path, "wb") : NULL;
    if (err == RAY_OK && !f) err = RAY_ERR_IO;
    if (err != RAY_OK) {
        ray_free_raw(code_of); ray_free_raw(dpos); ray_free_raw(mp.key); ray_free_raw(mp.val); ray_free_raw(rend);
        return err;
    }

    {
        ray_t header;
        memcpy(&header, vec, RAY_HDR_SIZE);
        header.mmod = 0;
        /* Stamp the format major version into `order` (replaces the prior
         * `header.order = 0`); see col.h. */
        ray_col_stamp_format(&header);
        header.rc = (uint32_t)dcount;
        /* Same-domain saves preserve positions, hence order; re-encoding
         * from another domain reorders ids — drop SORTED then. */
        uint8_t keep_sorted = (src == target && kind == 0) ? (vec->attrs & RAY_ATTR_SORTED) : 0;
        /* attrs is REBUILT here rather than inherited.  Every persisted bit
         * has to be carried across explicitly: HAS_NULLS is one, and
         * forgetting it silently dropped canonical sym-0 nulls on every
         * splayed SYM column (issue #416) — an all-empty SYM column
         * round-tripped as attrs 0.  Re-encoding cannot change WHETHER a
         * null is present: position 0 of any domain is the empty symbol, so
         * a sym-0 cell stays sym-0.  The width follows the target domain's
         * size and is the header enc (a view is written as its elements). */
        header.attrs = (uint8_t)(keep_sorted | (vec->attrs & RAY_ATTR_HAS_NULLS));
        ray_hdr_clear_ext(&header); /* domain ptr is runtime-only state */
        if (kind == 0) ray_sym_set_w(&header, w);
        else if (kind == 1) {                         /* the position in opA */
            header.enc = RAY_VENC_CONST;
            header.enc_a = cpos;
            header.attrs = (uint8_t)(cpos == 0 ? RAY_ATTR_HAS_NULLS : 0);
        } else if (kind == 4) {                       /* the runs' count and order in opA */
            bool asc = true;
            for (int64_t k = 1; k < nr && asc; k++) {
                ray_t* a = ray_sym_domain_str(target, rval[k - 1]);
                ray_t* b = ray_sym_domain_str(target, rval[k]);
                if (!a || !b) { asc = false; break; }
                size_t la = ray_str_len(a), lb = ray_str_len(b), m = la < lb ? la : lb;
                int c = m ? memcmp(ray_str_ptr(a), ray_str_ptr(b), m) : 0;
                asc = c ? c < 0 : la < lb;
            }
            header.enc = RAY_VENC_RUNS;
            header.enc_a = nr | (asc ? RAY_RUNS_ASC : 0);
            header.attrs = (uint8_t)((nulls ? RAY_ATTR_HAS_NULLS : 0) | (src == target ? (vec->attrs & RAY_ATTR_SORTED) : 0));
        } else {                                      /* the dictionary's size in opB */
            header.enc = kind == 3 ? (uint8_t)(RAY_VENC_DICTB | (cb == 1 ? 0 : cb == 2 ? 1 : 2))
                                   : (uint8_t)(RAY_VENC_DICT | (cw == 1 ? 0 : cw == 2 ? 1 : 2));
            header.enc_dict_pad = nd;
            header.attrs = (uint8_t)(nulls ? RAY_ATTR_HAS_NULLS : 0);
        }
        if (fwrite(&header, 1, RAY_HDR_SIZE, f) != RAY_HDR_SIZE) err = RAY_ERR_IO;
    }

    if (err == RAY_OK && kind == 4) {               /* the run ends, then their positions */
        if ((nr && fwrite(rend, 8, (size_t)nr, f) != (size_t)nr) ||
            (nr && fwrite(rval, 8, (size_t)nr, f) != (size_t)nr)) err = RAY_ERR_IO;
    }
    if (err == RAY_OK && kind == 3) {               /* sub-byte codes, a word at a time; the null code is nd */
        uint64_t wbuf[1024];
        int64_t per = (int64_t)(64 / cb) * 1024;     /* rows per buffer: whole words */
        for (int64_t off = 0; err == RAY_OK && off < n; off += per) {
            int64_t cnt = n - off < per ? n - off : per;
            memset(wbuf, 0, sizeof(wbuf));
            for (int64_t s = 0; err == RAY_OK && s < cnt; s += 1024) {
                int64_t c2 = cnt - s < 1024 ? cnt - s : 1024;
                col_sym_rows(vec, sdata, off + s, c2, rbuf);
                for (int64_t i = 0; i < c2; i++) {
                    int64_t tpos = col_sym_tpos(&mp, src, target, rbuf[i]);
                    if (tpos < 0 || tpos >= dcount) { err = RAY_ERR_CORRUPT; break; }
                    uint64_t c = tpos == 0 ? (uint64_t)nd : (uint64_t)(code_of[tpos] - 1);
                    uint64_t bit = (uint64_t)(s + i) * cb;
                    wbuf[bit >> 6] |= c << (bit & 63u);
                }
            }
            size_t nw = ((size_t)cnt * cb + 63) / 64;
            if (err == RAY_OK && fwrite(wbuf, 8, nw, f) != nw) err = RAY_ERR_IO;
        }
        if (err == RAY_OK && nd && fwrite(dpos, 8, (size_t)nd, f) != (size_t)nd) err = RAY_ERR_IO;   /* the dictionary: codes end on a word */
    }
    if (err == RAY_OK && (kind == 0 || kind == 2)) {
        uint8_t buf[8192];
        uint8_t ow = kind == 2 ? cw : esz;
        uint32_t nc = kind == 2 ? ray_vdict_null_code(cw) : 0;
        int64_t per = (int64_t)(sizeof(buf) / ow);
        if (per > 1024) per = 1024;
        for (int64_t off = 0; err == RAY_OK && off < n; off += per) {
            int64_t cnt = n - off;
            if (cnt > per) cnt = per;
            col_sym_rows(vec, sdata, off, cnt, rbuf);
            for (int64_t i = 0; i < cnt; i++) {
                int64_t tpos = col_sym_tpos(&mp, src, target, rbuf[i]);
                if (tpos < 0 || tpos >= dcount) { err = RAY_ERR_CORRUPT; break; }
                if (kind == 2) {
                    uint32_t c = tpos == 0 ? nc : code_of[tpos] - 1;
                    switch (cw) {
                    case 1:  buf[i] = (uint8_t)c; break;
                    case 2:  ((uint16_t*)(void*)buf)[i] = (uint16_t)c; break;
                    default: ((uint32_t*)(void*)buf)[i] = c; break;
                    }
                } else ray_write_sym(buf, i, (uint64_t)tpos, RAY_SYM, w);
            }
            if (err == RAY_OK && cnt > 0 &&
                fwrite(buf, ow, (size_t)cnt, f) != (size_t)cnt)
                err = RAY_ERR_IO;
        }
        if (err == RAY_OK && kind == 2) {             /* the dictionary after the codes, 8-aligned */
            static const uint8_t z8[8] = {0};
            size_t cb = (size_t)n * cw, pad = ((cb + 7) & ~(size_t)7) - cb;
            if ((pad && fwrite(z8, 1, pad, f) != pad) ||
                (nd && fwrite(dpos, 8, (size_t)nd, f) != (size_t)nd)) err = RAY_ERR_IO;
        }
    }
    ray_free_raw(code_of); ray_free_raw(dpos); ray_free_raw(mp.key); ray_free_raw(mp.val); ray_free_raw(rend);

    if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    if (err != RAY_OK) { remove(tmp_path); return err; }

    if (durable) {
        ray_fd_t tmp_fd = ray_file_open(tmp_path, RAY_OPEN_READ | RAY_OPEN_WRITE);
        if (tmp_fd == RAY_FD_INVALID) { remove(tmp_path); return RAY_ERR_IO; }
        err = ray_file_sync(tmp_fd);
        ray_file_close(tmp_fd);
        if (err != RAY_OK) { remove(tmp_path); return err; }
    }

    err = ray_file_rename(tmp_path, path);
    if (err != RAY_OK) { remove(tmp_path); return err; }
    /* Durable: persist the new dir entry created by the rename. */
    if (durable) {
        err = ray_file_sync_dir(path);
        if (err != RAY_OK) return err;
    }

    /* SYM columns never carry links — clean any stale sidecar. */
    {
        char link_path[1024];
        size_t plen = strlen(path);
        if (plen + 6 < sizeof(link_path)) {
            memcpy(link_path, path, plen);
            memcpy(link_path + plen, ".link", 6);
            remove(link_path);
        }
    }
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * col_validate_mapped -- shared validation for ray_col_load / ray_col_mmap
 *
 * Maps the file, validates header/type/bounds, and returns parsed metadata.
 * On success, the mapping remains open (caller must unmap on error paths).
 * Returns NULL on success, or an error ray_t* on failure (mapping already
 * cleaned up in that case).
 * -------------------------------------------------------------------------- */

typedef struct {
    void*   mapped;
    size_t  mapped_size;
    ray_t*  header;       /* pointer into mapped region */
    uint8_t esz;
    size_t  data_size;
    bool    has_str_pool;
    size_t  str_pool_offset;
    size_t  str_pool_size;
    size_t  tail_offset;       /* end of payload — file size must match (unless has_index) */
    uint32_t saved_sym_count;
    bool    has_index;         /* aux marker present → inline index region at tail */
    size_t  index_offset;      /* 32-aligned start of the index region (has_index) */
    bool    gen2;              /* generation-2 file: only mapped/header are set */
} col_mapped_t;

static size_t col_str_pool_payload_len(const ray_t* vec) {
    if (!vec || vec->type != RAY_STR || !vec->str_pool || RAY_IS_ERR(vec->str_pool))
        return 0;
    return vec->str_pool->len > 0 ? (size_t)vec->str_pool->len : 0;
}

static ray_t* col_copy_str_pool(const col_mapped_t* cm) {
    if (!cm->has_str_pool) return NULL;

    const ray_t* src = (const ray_t*)((const char*)cm->mapped + cm->str_pool_offset);
    if (cm->str_pool_size == 0) return NULL;

    ray_t* pool = ray_alloc(cm->str_pool_size);
    if (!pool || RAY_IS_ERR(pool)) return pool ? pool : ray_error("oom", NULL);

    uint8_t saved_order = pool->order;
    uint8_t saved_mmod = pool->mmod;
    memcpy(pool, src, RAY_HDR_SIZE + cm->str_pool_size);
    pool->order = saved_order;
    pool->mmod = saved_mmod;
    ray_atomic_store(&pool->rc, 1);
    return pool;
}

static ray_err_t col_validate_str_region(ray_t* hdr, const void* ptr,
                                         size_t mapped_size, col_mapped_t* out) {
    size_t offset = RAY_HDR_SIZE + out->data_size;
    if (offset > mapped_size || mapped_size - offset < RAY_HDR_SIZE)
        return RAY_ERR_CORRUPT;

    ray_t* pool = (ray_t*)((char*)ptr + offset);
    if (pool->type != RAY_U8 || pool->len < 0)
        return RAY_ERR_CORRUPT;

    size_t pool_size = (size_t)pool->len;
    if (pool_size > mapped_size - offset - RAY_HDR_SIZE)
        return RAY_ERR_CORRUPT;

    /* the region's extents only: the descriptors are taken as written,
     * every writer stores the content hash (col.h) */
    out->has_str_pool = true;
    out->str_pool_offset = offset;
    out->str_pool_size = pool_size;
    out->tail_offset = offset + RAY_HDR_SIZE + pool_size;
    return RAY_OK;
}

static ray_t* col_validate_mapped(const char* path, col_mapped_t* out) {
    size_t mapped_size = 0;
    void* ptr = ray_vm_map_file(path, &mapped_size);
    if (!ptr) return ray_error("io", "column \"%s\": cannot map the file: %s", EPATH(path), COL_MAP_REASON);

    /* Reject extended-format files early.  STRV / STRL / LIST / TABLE
     * encode their payload and cannot satisfy the raw ray_t
     * header contract that the rest of this validator assumes;
     * ray_col_load handles them via the magic-dispatch fast path
     * higher up.  Returning "nyi" here lets ray_col_mmap callers
     * fall back to ray_col_load (see splay_load_impl).  This must
     * come before the mapped_size < RAY_HDR_SIZE check: 0-row STRV files are
     * 14 bytes, 1-row STRV files with content < 10 bytes also fall
     * under 32, and either would otherwise be rejected as "corrupt"
     * with no fallback path. */
    if (mapped_size >= 4) {
        uint32_t magic;
        memcpy(&magic, ptr, 4);
        if (magic == STR_LIST_MAGIC || magic == STR_VEC_MAGIC ||
            magic == LIST_MAGIC     || magic == TABLE_MAGIC) {
            ray_vm_unmap_file(ptr, mapped_size);
            return ray_error("nyi", NULL);
        }
    }

    if (mapped_size < RAY_HDR_SIZE) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("corrupt", "column \"%s\": the file is shorter than its %d-byte header", EPATH(path), RAY_HDR_SIZE);
    }

    ray_t* hdr = (ray_t*)ptr;

    /* Generation discriminator (spec "Generation discriminator"): the pair
     * (order, aux[0..3]) is validated BEFORE type/len are interpreted or
     * either parser runs.  FRESH SWAP, NO LEGACY: an unknown major is
     * rejected, and a cross pair is corrupt, never a fallback to the other
     * layout.  The loaders below reset the runtime `order`, so reading the
     * version out of `order` here does not leak into the live block order. */
    int gen = ray_col_gen_of(ptr);
    if (gen == RAY_ENC_GEN_VERSION) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("version", "column %s: bad format version", EPATH(path));
    }
    if (gen == RAY_ENC_GEN_CORRUPT) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("corrupt", "column %s: format byte and generation marker disagree", EPATH(path));
    }
    if (gen == 2) {
        out->gen2        = true;
        out->mapped      = ptr;
        out->mapped_size = mapped_size;
        out->header      = hdr;
        return NULL;          /* the generation-2 parser validates the rest */
    }
    out->gen2 = false;

    /* Validate type from untrusted file data -- allowlist only */
    if (!is_serializable_type(hdr->type)) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("nyi", NULL);
    }
    if (hdr->len < 0) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("corrupt", "column \"%s\": negative length %lld", EPATH(path), (long long)hdr->len);
    }

    uint8_t esz = ray_sym_elem_size(hdr->type, ray_sym_w(hdr));
    if (esz == 0 && hdr->len > 0) {
        const char* ht = ray_type_name(hdr->type);
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("type", "col mmap %s: on-disk type %s has no fixed element size for %lld rows",
                         path, ht, (long long)hdr->len);
    }
    /* Overflow check: ensure len*esz fits in size_t with header room */
    if ((uint64_t)hdr->len > (SIZE_MAX - RAY_HDR_SIZE) / (esz ? esz : 1)) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("io", "column \"%s\": length %lld overflows the address space", EPATH(path), (long long)hdr->len);
    }
    /* the payload in the header's encoding: rows, Bits words and
     * summaries, Packed lanes, nothing for a Range / Const */
    size_t data_size = col_layout_encoded(hdr) ? col_file_payload_bytes(hdr) : (size_t)hdr->len * esz;
    if (RAY_HDR_SIZE + data_size > mapped_size) {
        ray_vm_unmap_file(ptr, mapped_size);
        return ray_error("corrupt", "column \"%s\": the file is shorter than its data", EPATH(path));
    }

    out->data_size = data_size;
    if (hdr->type == RAY_STR) {
        ray_err_t se = col_validate_str_region(hdr, ptr, mapped_size, out);
        if (se != RAY_OK) {
            ray_vm_unmap_file(ptr, mapped_size);
            return ray_error(ray_err_code_str(se), "column \"%s\": the string pool region is %s", EPATH(path), se == RAY_ERR_CORRUPT ? "corrupt" : ray_err_code_str(se));
        }
    } else {
        out->has_str_pool = false;
        out->str_pool_offset = 0;
        out->str_pool_size = 0;
        out->tail_offset = RAY_HDR_SIZE + data_size;
    }

    /* RAY_SYM: record the saved dictionary count from the header rc
     * field (runtime-domain files: global count at save; domain-encoded
     * splayed columns: the symfile's count at save).  The fast-reject
     * against the live dictionary happens in the loaders, which know
     * which dictionary applies.  Use memcpy (not atomic_load) since
     * file data is not atomic storage. */
    if (hdr->type == RAY_SYM) {
        uint32_t saved_sc;
        memcpy(&saved_sc, (const char*)ptr + offsetof(ray_t, rc), sizeof(saved_sc));
        out->saved_sym_count = saved_sc;
    }

    /* Inline index region: the reserved aux[0..3] marker (read from the header's
     * first 4 bytes) distinguishes a file with an appended index from a plain,
     * current-format column.  Absent (the default, all existing data) → strict
     * payload-only layout; present → a 32-aligned index region follows. */
    out->has_index = false;
    out->index_offset = 0;
    {
        /* The marker lives in the header's aux[0..3] (first 4 file bytes) for
         * every column type — numeric and STR alike.  tail_offset already
         * accounts for the str_pool on STR, so region_off lands after it. */
        uint32_t idxmg;
        memcpy(&idxmg, (const uint8_t*)ptr + ray_col_idx_mark_off(hdr->enc), 4);
        if (idxmg == COL_IDX_AUX_MAGIC) {
            size_t region_off = (out->tail_offset + 31) & ~(size_t)31;
            /* Need at least one RAY_INDEX block (RAY_HDR_SIZE hdr + sizeof payload). */
            if (region_off + RAY_HDR_SIZE + sizeof(ray_index_t) <= mapped_size) {
                out->has_index = true;
                out->index_offset = region_off;
            }
        }
    }

    out->mapped          = ptr;
    out->mapped_size     = mapped_size;
    out->header          = hdr;
    out->esz             = esz;
    out->data_size       = data_size;
    return NULL;  /* success */
}

ray_err_t ray_col_set_index_order(const char* path, int64_t code) {
    col_mapped_t cm;
    memset(&cm, 0, sizeof cm);
    ray_t* verr = col_validate_mapped(path, &cm);
    if (verr) { ray_error_free(verr); return RAY_ERR_DOMAIN; }
    bool ok = !cm.gen2 && cm.has_index;
    size_t at = 0;
    if (ok) {
        const ray_t* blk = (const ray_t*)((const char*)cm.mapped + cm.index_offset);
        ray_index_t ix;
        memcpy(&ix, (const char*)blk + RAY_HDR_SIZE, sizeof ix);
        ok = blk->type == RAY_INDEX && blk->len == (int64_t)sizeof(ray_index_t) &&
             (ix.kind == RAY_IDX_HASH || ix.kind == RAY_IDX_PART);
        if (ok) at = cm.index_offset + RAY_HDR_SIZE +
                     (ix.kind == RAY_IDX_HASH ? offsetof(ray_index_t, u.hash.order_sym)
                                              : offsetof(ray_index_t, u.part.order_sym));
    }
    ray_vm_unmap_file(cm.mapped, cm.mapped_size);
    if (!ok) return RAY_ERR_DOMAIN;
    FILE* f = fopen(path, "r+b");
    if (!f) return RAY_ERR_IO;
    ray_err_t err = RAY_OK;
#ifdef RAY_OS_WINDOWS
    if (_fseeki64(f, (int64_t)at, SEEK_SET) != 0) err = RAY_ERR_IO;
#else
    if (fseeko(f, (off_t)at, SEEK_SET) != 0) err = RAY_ERR_IO;
#endif
    if (err == RAY_OK && fwrite(&code, sizeof code, 1, f) != 1) err = RAY_ERR_IO;
    if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    return err;
}

/* The runtime words of a loaded encoding that names values: a Dict's
 * dictionary, copied from the file bytes after its codes (`file` is the
 * file's header) to the heap; a SYM Dict / Const keeps its symfile
 * positions as cells over the table's domain, as a plain column's (one
 * symfile serves every column and partition, and its positions are
 * permanent: the file survives a reload of the domain).  NULL, or an owned
 * error. */
static ray_t* col_enc_attach(ray_t* vec, const uint8_t* file, struct ray_sym_domain_s* dom, int64_t dsum) {
    int8_t t = vec->type;
    if (ray_is_dict_any(vec)) {
        int64_t m = vec->enc_dict_pad;
        uint8_t esz = col_dict_esz(t);
        vec->enc_dict = NULL;                        /* opA held nothing on disk: no dictionary yet */
        ray_t* dict = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, m) : ray_vec_new(t, m);
        if (!dict || RAY_IS_ERR(dict)) return dict ? dict : ray_error("oom", NULL);
        dict->len = m;
        if (m) memcpy(dict->data, file + RAY_HDR_SIZE + col_dict_off(vec), (size_t)m * esz);
        vec->enc_dict = dict;
        vec->enc_dict_pad = dsum;                    /* the sum stat the file kept in ctx */
        if (t == RAY_SYM) {                          /* positions in the symfile, as a plain column's cells */
            if (dom) { dict->sym_domain = dom; ray_sym_domain_retain(dom); }
            vec->sym_domain = ray_sym_vec_domain(dict);
            ray_sym_domain_retain(vec->sym_domain);
        }
        return NULL;
    }
    if ((ray_is_const(vec) || ray_is_runs(vec)) && t == RAY_SYM) {   /* positions, cells of the symfile's domain */
        vec->sym_domain = dom ? dom : ray_sym_runtime_domain();
        if (dom) ray_sym_domain_retain(dom);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * ray_col_load -- load a column file via mmap (zero deserialization)
 * -------------------------------------------------------------------------- */

static ray_t* col_load_impl(const char* path, struct ray_sym_domain_s* dom,
                            bool require_dom) {
    if (!path) return ray_error("io", "column load: no path");

    /* Read file into temp mmap for validation, then copy to buddy block.
     * This avoids the mmap lifecycle problem (mmod=1 blocks are never freed). */
    size_t mapped_size = 0;
    void* ptr = ray_vm_map_file(path, &mapped_size);
    if (!ptr) return ray_error("io", "column \"%s\": cannot map the file: %s", EPATH(path), COL_MAP_REASON);

    /* Check for extended format magic numbers (first 4 bytes) */
    if (mapped_size >= 4) {
        uint32_t magic;
        memcpy(&magic, ptr, 4);

        if (magic == STR_LIST_MAGIC) {
            ray_t* result = col_load_str_list((const uint8_t*)ptr + 4, mapped_size - 4);
            ray_vm_unmap_file(ptr, mapped_size);
            return result;
        }
        if (magic == STR_VEC_MAGIC) {
            ray_t* result = col_load_str_vec((const uint8_t*)ptr + 4, mapped_size - 4);
            ray_vm_unmap_file(ptr, mapped_size);
            return result;
        }
        if (magic == LIST_MAGIC || magic == TABLE_MAGIC) {
            const uint8_t* p = (const uint8_t*)ptr + 4;
            size_t rem = mapped_size - 4;
            ray_t* result = col_read_recursive(&p, &rem);
            ray_vm_unmap_file(ptr, mapped_size);
            return result;
        }
    }
    /* Unmap the initial mapping; col_validate_mapped will re-map for validation */
    ray_vm_unmap_file(ptr, mapped_size);

    col_mapped_t cm = {0};
    ray_t* err = col_validate_mapped(path, &cm);
    if (err) return err;
    if (cm.gen2) {
        ray_t* enc = ray_enccol_open(cm.mapped, cm.mapped_size, path, dom, require_dom);
        if (!enc || RAY_IS_ERR(enc)) return enc;
        ray_t* v = ray_enccol_materialize(enc);
        if (!RAY_IS_ERR(v)) ray_retain(v);     /* outlives the object */
        ray_release(enc);
        return v;
    }

    /* Allocate buddy block and copy file data */
    ray_t* vec = ray_alloc(cm.data_size);
    if (!vec || RAY_IS_ERR(vec)) {
        ray_vm_unmap_file(cm.mapped, cm.mapped_size);
        return vec ? vec : ray_error("oom", NULL);
    }
    uint8_t saved_order = vec->order;  /* preserve buddy order */
    memcpy(vec, cm.mapped, RAY_HDR_SIZE + cm.data_size);
    int64_t dsum = col_disk_dict_sum(vec);
    /* Bytes 0-31 are values as written (an encoding's stats and operands,
     * zero for plain rows); the pointer words (ctx, side: the index marker)
     * are rebuilt, zeroed BEFORE attaching str_pool / sym_domain.  The
     * on-disk `order` held the format version; it is reset to saved_order
     * below. */
    col_hdr_clear_ptrs(vec);

    if (vec->type == RAY_STR) {
        ray_t* pool = col_copy_str_pool(&cm);
        if (pool && RAY_IS_ERR(pool)) {
            ray_vm_unmap_file(cm.mapped, cm.mapped_size);
            ray_free(vec);
            return pool;
        }
        vec->str_pool = pool;
    }

    ray_vm_unmap_file(cm.mapped, cm.mapped_size);

    /* Fix up header for buddy-allocated block.  The attrs and enc are
     * taken as written (disk is trusted). */
    vec->mmod = 0;
    vec->order = saved_order;
    ray_atomic_store(&vec->rc, 1);

    /* A Dict's dictionary, a SYM Const's id (runtime words of an encoding
     * naming values).  A SYM one needs the symfile its positions are in. */
    if (RAY_UNLIKELY(ray_is_dict_any(vec) || ((ray_is_const(vec) || ray_is_runs(vec)) && vec->type == RAY_SYM))) {
        if (vec->type == RAY_SYM && !dom && require_dom) {
            vec->sym_domain = ray_sym_runtime_domain();
            ray_release(vec);
            return ray_error("sym",
                "column %s: SYM data but no symfile resolved "
                "(missing <dir>/.sym -- a file named \"sym\" is not read -- or explicit sym argument)", path);
        }
        ray_t* ae = col_enc_attach(vec, (const uint8_t*)vec, dom, dsum);
        if (ae) { if (vec->type == RAY_SYM) vec->sym_domain = ray_sym_runtime_domain(); ray_release(vec); return ae; }
    } else
    /* RAY_SYM: attach the resolution domain + bounds check.  The zeroed
     * aux above means no release path can run owned-ref handling over a
     * garbage pointer; attach the domain now. */
    if (vec->type == RAY_SYM) {
        if (dom) {
            /* Splayed/parted load: on-disk cells are positions in the
             * table's symfile — attach ITS domain (one ref per column).
             * The symfile the caller named must hold every id the column
             * was saved over (its saved count; a column without one is
             * scanned), as the mmap load checks it. */
            vec->sym_domain = dom;
            ray_sym_domain_retain(dom);
            int64_t dcount = ray_sym_domain_count(dom);
            if (cm.saved_sym_count > 0 && (int64_t)cm.saved_sym_count > dcount) {
                ray_release(vec);
                return ray_error("corrupt",
                    "column %s: saved sym count %u exceeds symfile count %lld",
                    EPATH(path), cm.saved_sym_count, (long long)dcount);
            }
            if (cm.saved_sym_count == 0) {
                uint32_t bound = dcount > UINT32_MAX ? UINT32_MAX : (uint32_t)dcount;
                ray_err_t sym_err = validate_sym_bounds(ray_data(vec), vec->len,
                                                        ray_sym_w(vec), bound);
                if (sym_err != RAY_OK) {
                    ray_release(vec);
                    return ray_error(ray_err_code_str(sym_err), "column \"%s\": a SYM cell is outside the symfile's %u symbols", EPATH(path), bound);
                }
            }
        } else if (require_dom) {
            /* A stored SYM column without a resolvable symfile must
             * never silently resolve against incidental state. */
            vec->sym_domain = ray_sym_runtime_domain();
            ray_release(vec);
            return ray_error("sym",
                "column %s: SYM data but no symfile resolved "
                "(missing <dir>/.sym -- a file named \"sym\" is not read -- or explicit sym argument)", EPATH(path));
        } else {
            /* Bare load: process-local runtime-id semantics. */
            vec->sym_domain = ray_sym_runtime_domain();
            uint32_t cur_sc = ray_sym_count();
            if (cm.saved_sym_count > 0 && cur_sc > 0 && cur_sc < cm.saved_sym_count) {
                ray_release(vec);
                return ray_error("corrupt", "column \"%s\": saved with %u symbols, the runtime table holds %u", EPATH(path), cm.saved_sym_count, cur_sc);
            }
            ray_err_t sym_err = validate_sym_bounds(ray_data(vec), vec->len,
                                                    ray_sym_w(vec), cur_sc);
            if (sym_err != RAY_OK) {
                ray_release(vec);
                return ray_error(ray_err_code_str(sym_err), "column \"%s\": a SYM cell is outside the runtime table's %u symbols", EPATH(path), cur_sc);
            }
        }
    }

    try_load_link_sidecar(vec, path);

    return vec;
}

ray_t* ray_col_load(const char* path) {
    return col_load_impl(path, NULL, false);
}

ray_t* ray_col_load_dom(const char* path, struct ray_sym_domain_s* dom) {
    return col_load_impl(path, dom, true);
}

/* --------------------------------------------------------------------------
 * ray_col_mmap -- zero-copy column load via mmap (mmod=1)
 *
 * Returns a ray_t* backed directly by the file's mmap region.
 * MAP_PRIVATE gives COW semantics -- only the header page gets a private
 * copy when we write mmod/rc. All data pages stay shared with page cache.
 * ray_release -> ray_free -> munmap.
 * -------------------------------------------------------------------------- */

static ray_t* col_mmap_impl(const char* path, struct ray_sym_domain_s* dom,
                            bool require_dom) {
    if (!path) return ray_error("io", "column map: no path");

    col_mapped_t cm = {0};
    ray_t* err = col_validate_mapped(path, &cm);
    if (err) return err;
    if (cm.gen2)
        return ray_enccol_open(cm.mapped, cm.mapped_size, path, dom, require_dom);

    ray_t* vec = cm.header;

    /* RAY_SYM: generic mmap validates indices by scanning the data.  Splayed
     * reads are the trusted local table format, so opening them must only map
     * files and validate headers; walking every symbol column would turn mmap
     * open into an eager cold-disk scan.  Files carry a saved dictionary
     * count for an O(1) reject — post-flip that is the SYMFILE's count at
     * save time, checked against the attached FILE domain.  A SYM Dict /
     * Const names its symbols in its header and dictionary (below). */
    if (vec->type == RAY_SYM && !(vec->enc & RAY_VENC_NONRESIDENT)) {
        if (dom) {
            int64_t dcount = ray_sym_domain_count(dom);
            if (cm.saved_sym_count > 0 && (int64_t)cm.saved_sym_count > dcount) {
                ray_vm_unmap_file(cm.mapped, cm.mapped_size);
                return ray_error("corrupt",
                    "column %s: saved sym count %u exceeds symfile count %lld",
                    EPATH(path), cm.saved_sym_count, (long long)dcount);
            }
            if (cm.saved_sym_count == 0) {
                uint32_t bound = dcount > UINT32_MAX ? UINT32_MAX
                                                     : (uint32_t)dcount;
                ray_err_t sym_err = validate_sym_bounds(
                    (const char*)cm.mapped + RAY_HDR_SIZE, vec->len, ray_sym_w(vec), bound);
                if (sym_err != RAY_OK) {
                    ray_vm_unmap_file(cm.mapped, cm.mapped_size);
                    return ray_error(ray_err_code_str(sym_err), "column \"%s\": a SYM cell is outside the symfile's %u symbols", EPATH(path), bound);
                }
            }
        } else if (require_dom) {
            ray_vm_unmap_file(cm.mapped, cm.mapped_size);
            return ray_error("sym",
                "column %s: SYM data but no symfile resolved "
                "(missing <dir>/.sym -- a file named \"sym\" is not read -- or explicit sym argument)", EPATH(path));
        } else {
            /* Bare load: process-local runtime-id semantics.  Fast-reject a
             * file whose saved dictionary count exceeds the live table — it
             * cannot have been written by this process lineage. */
            uint32_t cur_sc = ray_sym_count();
            if (cm.saved_sym_count > 0 && cur_sc > 0 &&
                cur_sc < cm.saved_sym_count) {
                ray_vm_unmap_file(cm.mapped, cm.mapped_size);
                return ray_error("corrupt", "column \"%s\": saved with %u symbols, the runtime table holds %u", EPATH(path), cm.saved_sym_count, cur_sc);
            }
            ray_err_t sym_err = validate_sym_bounds(
                (const char*)cm.mapped + RAY_HDR_SIZE, vec->len, ray_sym_w(vec), cur_sc);
            if (sym_err != RAY_OK) {
                ray_vm_unmap_file(cm.mapped, cm.mapped_size);
                return ray_error(ray_err_code_str(sym_err), "column \"%s\": a SYM cell is outside the runtime table's %u symbols", EPATH(path), cur_sc);
            }
        }
    }

    /* Patch header -- MAP_PRIVATE COW: only the header page gets copied.
     * The attrs and enc are taken as written (disk is trusted). */
    vec->mmod = 1;
    vec->order = 0;  /* on-disk `order` held the format version; the mmap
                      * free path uses mapped_size, not order — reset it to
                      * the prior runtime value (0) so nothing reads the
                      * version as a live block order. */
    ray_atomic_store(&vec->rc, 1);
    /* COW header page: bytes 0-31 are values as written (an encoding's
     * stats and operands); the pointer words (ctx, side: the index marker)
     * are rebuilt.  The str_pool / RAY_SYM domain patches below set ctx. */
    int64_t dsum = col_disk_dict_sum(vec);
    col_hdr_clear_ptrs(vec);

    if (vec->type == RAY_STR) {
        ray_t* pool = (ray_t*)((char*)cm.mapped + cm.str_pool_offset);
        pool->order = 0;
        ray_atomic_store(&pool->rc, 1);

        /* The column and its pool are one mapping, and a gathered result
         * shares the pool by reference — so the region must outlive
         * whichever of them is freed first.  The pool owns it; the column
         * holds an ordinary reference to the pool and unmaps nothing.
         * Without this the column's free took the pool's bytes with it and
         * every selection over a mapped string column read freed memory. */
        /* Two references: one for the pool, one for the column.  The column
         * needs its own because its pool pointer is not permanent —
         * str_pool_cow swaps in a heap copy before mutating a mapped
         * column, and that release must not be the one that unmaps the
         * region the column is standing in.  Until such a swap the column
         * reaches the descriptor through the pool, so nothing is
         * registered here; str_pool_cow registers the column when it takes
         * that path away. */
        ray_file_map_t* m = (ray_file_map_t*)ray_sys_alloc(sizeof(*m));
        if (!m) {
            ray_vm_unmap_file(cm.mapped, cm.mapped_size);
            return ray_error("oom", NULL);
        }
        m->base = cm.mapped;
        m->len  = cm.mapped_size;
        m->rc   = 2;
        m->next = NULL;
        /* Two references: one for the pool, one for the column.  The
         * column needs its own because its pool pointer is not permanent
         * — str_pool_cow swaps in a heap copy before mutating a mapped
         * column, and that release must not be the one that unmaps the
         * region the column is standing in. */
        pool->mmod = 3;
        pool->file_map = m;
        vec->str_pool = pool;
    }

    /* A Dict's dictionary (copied to the heap; the codes stay mapped), a
     * SYM Const's id. */
    if (RAY_UNLIKELY(ray_is_dict_any(vec) || ((ray_is_const(vec) || ray_is_runs(vec)) && vec->type == RAY_SYM))) {
        if (vec->type == RAY_SYM && !dom && require_dom) {
            ray_vm_unmap_file(cm.mapped, cm.mapped_size);
            return ray_error("sym",
                "column %s: SYM data but no symfile resolved "
                "(missing <dir>/.sym -- a file named \"sym\" is not read -- or explicit sym argument)", path);
        }
        ray_t* ae = col_enc_attach(vec, (const uint8_t*)cm.mapped, dom, dsum);
        if (ae) { ray_vm_unmap_file(cm.mapped, cm.mapped_size); return ae; }
        /* the mapping runs past the codes by the dictionary: its true
         * length for the free (as for an inline index, below) */
        if (ray_is_dict_any(vec) && !cm.has_index) {
            ray_file_map_t* m = (ray_file_map_t*)ray_sys_alloc(sizeof(*m));
            if (m) {
                m->base = cm.mapped;
                m->len  = cm.mapped_size;
                m->rc   = 1;
                m->next = NULL;
                ray_file_map_register(vec, m);
            }
        }
    } else
    /* RAY_SYM: attach the resolution domain (header page is MAP_PRIVATE
     * COW, same mechanism as the str_pool patch above).  Splayed loads
     * attach the table's symfile domain (cells are positions in it);
     * bare loads attach the runtime singleton (cells are runtime ids). */
    if (vec->type == RAY_SYM) {
        if (dom) {
            vec->sym_domain = dom;
            ray_sym_domain_retain(dom);
        } else {
            vec->sym_domain = ray_sym_runtime_domain();
        }
    }

    /* Reattach link sidecar if present.  Without this, linked columns
     * round-tripped through splay-mmap (splay.c:184) lose HAS_LINK
     * even though ray_col_load restores it. */
    try_load_link_sidecar(vec, path);

    /* Attach the inline index region: mapped in place (zero-copy), patched to
     * absolute child pointers, and flagged RAY_MARK_MMAP so it rides the
     * column's single mapping, held by the column's sidecar.  ray_free sizes
     * the munmap of the whole region (payload + index) from the descriptor
     * registered below, or else from that index. */
    if (cm.has_index) {
        ray_t* idx = ray_index_inline_map((uint8_t*)cm.mapped + cm.index_offset,
                                          (int64_t)cm.mapped_size - (int64_t)cm.index_offset);
        if (idx) {   /* NULL = stale index layout generation: load unindexed */
            ray_t* r = ray_index_attach_built(&vec, idx);
            if (r && !RAY_IS_ERR(r)) vec = r;
        }
        /* Attach failure → column loads unindexed; correctness unaffected. */
        /* The mapping is longer than the payload by the index region, and
         * ray_free can only size it from the attached index.  Once the
         * column drops that index — an in-place edit of the loaded column's
         * only reference detaches a mapped index without releasing it — or
         * when ray_index_inline_map discarded a child that is still in the
         * file, the tail would stay mapped for the life of the process.  So
         * a mapped column that carries an index registers its region under
         * its own address with the true length, exactly as str_pool_cow does
         * for a string column whose pool pointer stops leading to it; a
         * string column already reaches the region through its pool. */
        if (vec->type != RAY_STR && (ray_vec_index(vec) || ray_is_dict_any(vec))) {
            ray_file_map_t* m = (ray_file_map_t*)ray_sys_alloc(sizeof(*m));
            if (m) {
                m->base = cm.mapped;
                m->len  = cm.mapped_size;
                m->rc   = 1;
                m->next = NULL;
                ray_file_map_register(vec, m);
            }
            /* No descriptor (oom): the free falls back to sizing from the
             * index, the behaviour before this registration existed. */
        }
    }

    return vec;
}

ray_t* ray_col_mmap(const char* path) {
    return col_mmap_impl(path, NULL, false);
}

bool ray_col_rows_mem(ray_t* col, const uint8_t** base, size_t* esz) {
    if (!col || col->mmod != 1 || col->type <= 0 || RAY_IS_PARTED(col->type) ||
        col->type == RAY_MAPCOMMON || col->type == RAY_LIST || col->type == RAY_STR ||
        col->len <= 0) return false;
    if (RAY_UNLIKELY(col->enc & RAY_VENC_NONRESIDENT)) {
        /* a mapped column is never a View; Packed rows are its lanes, a
         * Dict's its codes, Bits and Range / Const rows have no page of
         * their own (never ray_data: that would decode the column) */
        if (!ray_is_lanes(col)) return false;
        *base = col->data;
        *esz = ray_packed_lw(col);
        return true;
    }
    *base = (const uint8_t*)col->data;
    *esz = ray_sym_elem_size(col->type, ray_sym_w(col));
    return *esz != 0;
}

bool ray_col_cold(ray_t* col) {
    const uint8_t* base;
    size_t esz;
    return ray_col_rows_mem(col, &base, &esz) && !ray_vm_resident(base, (size_t)col->len * esz);
}

void ray_col_want_row(ray_t* col, int64_t row) {
    if (!ray_pool_scan_on()) return;
    const uint8_t* base;
    size_t esz;
    if (!ray_col_rows_mem(col, &base, &esz)) return;
    ray_vm_advise_willneed((uint8_t*)base + (size_t)row * esz, esz);
}

/* A run of pages to request, and the pool task that requests a range of
 * such runs (col_want_runs_fn). */
typedef struct { uintptr_t a; size_t bytes; } col_want_run_t;
typedef struct { const col_want_run_t* runs; size_t nr, per; } col_want_ctx_t;

/* Task `start` of a dispatch_n: runs [start * per, (start + 1) * per). */
static void col_want_runs_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    const col_want_ctx_t* c = raw;
    size_t a = (size_t)start * c->per, b = a + c->per < c->nr ? a + c->per : c->nr;
    for (size_t i = a; i < b; i++) ray_vm_advise_willneed((void*)c->runs[i].a, c->runs[i].bytes);
}

void ray_col_want_rows(ray_t* col, const int64_t* idx, int64_t n) {
    const uint8_t* base;
    size_t esz;
    if (n <= 0 || !ray_col_rows_mem(col, &base, &esz) || !ray_pool_scan_on()) return;
    /* A few rows: the first one's page stands for the column (one probe);
     * more: a sample of the column's pages. */
    if (n <= 64 ? (idx[0] >= 0 && idx[0] < col->len &&
                   ray_vm_resident(base + (size_t)idx[0] * esz, esz))
                : !ray_col_cold(col)) return;
    size_t bytes = (size_t)col->len * esz;
    /* As many rows as the column holds: about every page of it. */
    if (n >= col->len) { ray_pool_want(base, bytes); return; }
    /* More than a few: mark the pages the rows fall on, then request each
     * run of marked pages as one range.  The rows may come in any order (a
     * grouping lists one group's after another's); each page is asked for
     * once, and only the pages they touch. */
    uintptr_t p0 = UINTPTR_MAX, p1 = 0;
    size_t pages = 0;
    uint64_t* mark = NULL;
    if (n > 64) {
        /* the bitmap spans the pages the rows touch, not the column */
        for (int64_t i = 0; i < n; i++) {
            if (idx[i] < 0 || idx[i] >= col->len) continue;
            uintptr_t pg = ((uintptr_t)base + (size_t)idx[i] * esz) >> 12;
            if (pg < p0) p0 = pg;
            if (pg > p1) p1 = pg;
        }
        if (p0 > p1) return;
        pages = p1 - p0 + 1;
        mark = ray_calloc_raw((pages + 63) / 64 * sizeof(uint64_t));
    }
    uintptr_t last = UINTPTR_MAX;
    for (int64_t i = 0; i < n; i++) {
        if (idx[i] < 0 || idx[i] >= col->len) continue;
        const uint8_t* p = base + (size_t)idx[i] * esz;
        if (((uintptr_t)p >> 12) == last) continue;
        last = (uintptr_t)p >> 12;
        if (mark) mark[(last - p0) >> 6] |= UINT64_C(1) << ((last - p0) & 63);
        else ray_vm_advise_willneed((void*)p, esz);
    }
    if (!mark) return;
    /* The runs of marked pages, listed: a run starts at each page marked
     * whose lower neighbour is not. */
    const size_t words = (pages + 63) / 64;
    size_t n_runs = 0;
    for (size_t w = 0; w < words; w++) {
        uint64_t m = mark[w], below = (m << 1) | (w ? mark[w - 1] >> 63 : 0);
        n_runs += (size_t)__builtin_popcountll(m & ~below);
    }
    col_want_run_t* runs = n_runs ? ray_alloc_raw(n_runs * sizeof *runs) : NULL;
    size_t run = 0, nr = 0;
    bool open = false;
    for (size_t w = 0; runs && w < words; w++) {
        uint64_t m = mark[w];
        if (m == (open ? ~UINT64_C(0) : 0)) continue;
        for (unsigned b = 0; b < 64; b++) {
            bool on = (m >> b) & 1;
            if (on == open) continue;
            size_t pg = w * 64 + b;
            if (on) run = pg;
            else runs[nr++] = (col_want_run_t){ (p0 + run) << 12, (pg - run) << 12 };
            open = on;
        }
    }
    if (open && runs) runs[nr++] = (col_want_run_t){ (p0 + run) << 12, (pages - run) << 12 };
    ray_free_raw(mark);
    if (!runs) return;
    /* Many short runs — a sparse sample of a large column, a page apiece —
     * are requested over the pool's threads, a task per 256 of them
     * (ray_pool_dispatch_n: the plain dispatch cuts at 8,192 elements, and
     * thousands of runs would stay on one task): one request costs a few
     * microseconds of the kernel's, and 30,000 of them on this thread
     * 100 ms.  Few, or long, each through ray_pool_want, which splits a
     * long range over the threads itself. */
    enum { RUNS_PER_TASK = 256 };
    ray_pool_t* pool = ray_pool_get();
    if (nr >= 2 * RUNS_PER_TASK && ray_pool_par_dispatch_ok(pool, (int64_t)nr, 2 * RUNS_PER_TASK)) {
        size_t tasks = (nr + RUNS_PER_TASK - 1) / RUNS_PER_TASK;
        if (tasks > RAY_POOL_INIT_TASKS) tasks = RAY_POOL_INIT_TASKS;
        col_want_ctx_t ctx = { runs, nr, (nr + tasks - 1) / tasks };
        ray_pool_dispatch_n(pool, col_want_runs_fn, &ctx, (uint32_t)tasks);
    } else {
        for (size_t i = 0; i < nr; i++) ray_pool_want((void*)runs[i].a, runs[i].bytes);
    }
    ray_free_raw(runs);
}

ray_t* ray_col_mmap_splayed_dom(const char* path, struct ray_sym_domain_s* dom) {
    return col_mmap_impl(path, dom, true);
}
