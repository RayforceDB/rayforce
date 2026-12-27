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
#define _DARWIN_C_SOURCE
#elif !defined(RAY_OS_WINDOWS)
#define _GNU_SOURCE
#endif
#include "core/termesc.h"   /* paths in traces printed escaped (#1935) */
#include "part.h"
#include "core/platform.h"   /* ray_env_flag */
#include "table/table.h"
#include "store/enccol.h"
#include "store/encw.h"      /* ray_encw_null_image */
#include "core/runtime.h"
#include "mem/sys.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/hash.h"     /* ray_hash_bytes — the partition cache's key index */
#include "store/splay.h"
#include "store/col.h"
#include "vec/str.h"
#include "table/sym.h"
#include "table/domain.h"
#include "lang/cal.h"   /* MONTHDAYS, date_leap_year — calendar-date validation */
#include "core/numparse.h"  /* ray_parse_i64 — overflow-checked integer names */
#include "lang/format.h"     /* ray_type_name */
#include "core/profile.h"    /* ray_profile_now_ns: the bound of a lock's retries */
#include <string.h>
#include <errno.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include <unistd.h>      /* getpid: the staging directory of an append */
#include <stdatomic.h>
#include <stdarg.h>

/* "parted <db_root>: <reason>" (#3137).  An error message holds 255 bytes and
 * the root is the caller's, so the reason is formatted first and the root
 * gets the room it leaves: whole, up to RAY_ERR_PATH_MAX bytes, when the
 * message fits, otherwise "..." and its tail (ray_err_path_n).  A reason of
 * the reader's own stays readable under any root; one that quotes another
 * error (.db.parted.fill quotes the table loader, which names its own path)
 * can still be cut.  Error paths only. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static ray_t* parted_error(const char* code, const char* db_root, const char* fmt, ...) {
    char why[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    if (n < 0) why[0] = '\0';
    size_t fixed = sizeof "parted : " - 1 + strlen(why);
    size_t room = fixed < sizeof why - 1 ? sizeof why - 1 - fixed : 0;
    char rb[RAY_ERR_PATH_MAX + 1];
    return ray_error(code, "parted %s: %s", ray_err_path_n(db_root, rb, room), why);
}

/* Validate YYYY.MM.DD format: exactly 10 chars, dots at pos 4/7, and a real
 * calendar date.  A blanket day 01-31 check let calendar-impossible names like
 * 2024.02.31 through; parse_date_dir then silently normalised them into a
 * different real day (2024.03.02) — a mislabelled partition key.  Validate the
 * day against the leap-aware length of its month instead. */
static bool is_date_text(const char* name) {
    if (name[4] != '.' || name[7] != '.') return false;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (name[i] < '0' || name[i] > '9') return false;
    }
    int year  = (name[0]-'0')*1000 + (name[1]-'0')*100 +
                (name[2]-'0')*10   + (name[3]-'0');
    int month = (name[5] - '0') * 10 + (name[6] - '0');
    int day   = (name[8] - '0') * 10 + (name[9] - '0');
    if (month < 1 || month > 12 || day < 1) return false;
    int leap = date_leap_year(year);
    int dim  = (int)(MONTHDAYS[leap][month] - MONTHDAYS[leap][month - 1]);
    return day <= dim;
}

static bool is_date_dir(const char* name) {
    return strlen(name) == 10 && is_date_text(name);
}

static int32_t parse_date_dir(const char* name);

/* Parse "YYYY.MM.DD.HH.MM.SS" → nanoseconds since 2000-01-01; false when
 * the value does not fit int64 (years outside about 1708-2292). */
static bool parse_ts_dir(const char* name, int64_t* out) {
    int64_t secs = ((name[11]-'0')*10 + (name[12]-'0')) * 3600
                 + ((name[14]-'0')*10 + (name[15]-'0')) * 60
                 +  (name[17]-'0')*10 + (name[18]-'0');
    int64_t v;
    return !__builtin_add_overflow((int64_t)parse_date_dir(name) * 86400, secs, &v) &&
           !__builtin_mul_overflow(v, 1000000000LL, out);
}

/* Validate YYYY.MM.DD.HH.MM.SS: exactly 19 chars, a real calendar date, a
 * time of day and a value that fits a TIMESTAMP.  Fixed width, so string
 * order is chronological. */
static bool is_ts_dir(const char* name) {
    if (strlen(name) != 19) return false;
    if (name[10] != '.' || name[13] != '.' || name[16] != '.') return false;
    for (int i = 11; i < 19; i++) {
        if (i == 13 || i == 16) continue;
        if (name[i] < '0' || name[i] > '9') return false;
    }
    if (!is_date_text(name)) return false;
    int hour = (name[11] - '0') * 10 + (name[12] - '0');
    int min  = (name[14] - '0') * 10 + (name[15] - '0');
    int sec  = (name[17] - '0') * 10 + (name[18] - '0');
    int64_t ns;
    return hour <= 23 && min <= 59 && sec <= 59 && parse_ts_dir(name, &ns);
}

/* Digit-only name: integer-shaped.  Names get here through the digit/dot
 * filter in collect_part_dirs, so a sign never occurs. */
static bool is_digits(const char* s) {
    if (!*s) return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9') return false;
    return true;
}

/* Parse a digit-only partition name into *out; false when its value does not
 * fit int64_t.  ray_parse_i64 is the overflow-checked parser the tokenizer
 * and the CSV reader use — a 20-digit name used to be accumulated straight
 * past INT64_MAX here, signed-overflow UB that wrapped the partition key to
 * an unrelated number in release and aborts under UBSan. */
static bool parse_int_dir(const char* s, int64_t* out) {
    size_t n = strlen(s);
    return n > 0 && ray_parse_i64(s, n, out) == n;
}

/* Classify a partition set by its directory names into the MAPCOMMON key
 * type: all YYYY.MM.DD → DATE; all YYYY.MM.DD.HH.MM.SS → TIMESTAMP; all
 * digit-only and within int64 → I64; anything else → SYM (opaque names in
 * string order).
 *
 * A digit-only name past int64 in an otherwise all-integer set is
 * RAY_ERR_CORRUPT with *out_bad = its index rather than a fall-back to SYM:
 * its intent is unambiguous, and silently retyping the whole set would make
 * `(== part 2)` match nothing while `(>= part 2)` returned partition 1 too.
 * In a mixed set every name is an opaque SYM key, so a long digit-only one
 * is as valid there as any other. */
static ray_err_t infer_mc_type(char** part_dirs, int64_t part_count,
                               uint8_t* out_type, int64_t* out_bad) {
    bool all_date = true, all_ts = true, all_digits = true;
    int64_t unfit = -1;                  /* first digit-only name past int64 */
    for (int64_t i = 0; i < part_count && (all_date || all_ts || all_digits); i++) {
        const char* name = part_dirs[i];
        if (all_date && !is_date_dir(name)) all_date = false;
        if (all_ts && !is_ts_dir(name)) all_ts = false;
        if (all_digits && !is_digits(name)) all_digits = false;
        int64_t v;
        if (all_digits && unfit < 0 && !parse_int_dir(name, &v)) unfit = i;
    }
    if (all_date) { *out_type = RAY_MC_DATE; return RAY_OK; }
    if (all_ts) { *out_type = RAY_MC_TIMESTAMP; return RAY_OK; }
    if (!all_digits) { *out_type = RAY_MC_SYM; return RAY_OK; }
    if (unfit >= 0) { *out_bad = unfit; return RAY_ERR_CORRUPT; }
    *out_type = RAY_MC_I64;
    return RAY_OK;
}

/* Parse "YYYY.MM.DD" → days since 2000-01-01 (Rayforce epoch).
 * Uses inverse of Hinnant's civil_from_days algorithm (same as exec.c). */
static int32_t parse_date_dir(const char* name) {
    int64_t y = (name[0]-'0')*1000 + (name[1]-'0')*100 +
                (name[2]-'0')*10   + (name[3]-'0');
    int64_t m = (name[5]-'0')*10 + (name[6]-'0');
    int64_t d = (name[8]-'0')*10 + (name[9]-'0');
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint64_t yoe = (uint64_t)(y - era * 400);
    uint64_t doy = (153 * (m > 2 ? (uint64_t)m-3 : (uint64_t)m+9) + 2)/5 + (uint64_t)d - 1;
    uint64_t doe = yoe*365 + yoe/4 - yoe/100 + doy;
    return (int32_t)(era * 146097 + (int64_t)doe - 719468 - 10957);
}

/* --------------------------------------------------------------------------
 * Partitioned table: date-partitioned directory of splayed tables
 *
 * Format:
 *   db_root/.sym             — global symbol intern table (dotfile so it
 *                              never collides with a splayed table dir)
 *   db_root/YYYY.MM.DD/      — partition directories
 *   db_root/YYYY.MM.DD/table — splayed table per partition
 *
 * No symlink check: local-trust file format; path traversal checks
 * cover main attack vector.
 * -------------------------------------------------------------------------- */

/* qsort comparators for partition names.  Date names (fixed-width
 * YYYY.MM.DD) and opaque names sort as strings; an all-integer set sorts by
 * value, with the name as tie-break so two spellings of one value ("01" and
 * "1") keep a filesystem-independent order — they load as equal keys, which
 * the insert validator then reports as corrupt.  Every name of an integer
 * set passed infer_mc_type's fit check, so the parse here cannot fail. */
static int name_cmp(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static int int_name_cmp(const void* a, const void* b) {
    const char* sa = *(const char* const*)a;
    const char* sb = *(const char* const*)b;
    int64_t va = 0, vb = 0;
    parse_int_dir(sa, &va);
    parse_int_dir(sb, &vb);
    if (va != vb) return va < vb ? -1 : 1;
    return strcmp(sa, sb);
}

/* --------------------------------------------------------------------------
 * collect_part_dirs — scan db_root for partition directories
 *
 * Collects directory names that match digit/dot pattern, classifies the set
 * (*out_mc_type: RAY_MC_DATE / TIMESTAMP / I64 / SYM) and sorts it into partition-key
 * order — by value for an integer set, else by name.  Every consumer relies
 * on that order: ray_read_parted emits the MAPCOMMON keys in it (and query
 * paths take DATE keys as ascending), ray_parted_tables and ray_parted_fill
 * read the "most recent" partition as the LAST one.  By name, 10 sorted
 * before 2 and the last of 1..12 was "9": I64 keys came out unordered and a
 * table first added in partition 12 was invisible to .db.parted.tables.
 * The symfile (".sym") and its lock are dotfiles, and partition names are
 * digit/dot-only, so neither is ever picked up here.
 * A readdir that fails part way ends the listing as its end would for a
 * reader, which mounts what it could list; `strict` (an append, which must
 * not take a cut-short listing for the root's partitions) makes it an "io"
 * error instead.
 * Returns NULL on success (count may be 0: an empty or non-parted root),
 * else the error object to hand back to the caller.
 * Caller must free each entry with ray_sys_free and the array itself.
 * -------------------------------------------------------------------------- */

/* test hook: ray_parted_test_fault (part.h), a mask of RAY_PA_FAULT_* */
static _Atomic unsigned g_pa_fault;

void ray_parted_test_fault(unsigned mask) { atomic_store(&g_pa_fault, mask); }

static bool pa_fault(unsigned bit) { return (atomic_load(&g_pa_fault) & bit) != 0; }

static ray_t* collect_part_dirs(const char* db_root, char*** out_dirs,
                                int64_t* out_count, uint8_t* out_mc_type,
                                bool strict) {
    if (out_mc_type) *out_mc_type = RAY_MC_SYM;
    DIR* d = opendir(db_root);
    if (!d)
        return parted_error("io", db_root, "cannot enumerate partition directories");

    char** part_dirs = NULL;
    int64_t part_count = 0;
    int64_t part_cap = 0;
    ray_err_t err = RAY_OK;

    struct dirent* ent;
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (strict && ent && pa_fault(RAY_PA_FAULT_ROOT_LIST)) { ent = NULL; errno = EIO; }
        if (!ent) {
            if (strict && errno != 0) err = RAY_ERR_IO;   /* a listing cut short */
            break;
        }
        if (ent->d_name[0] == '.') continue;

        /* Partition directory name format validation is intentionally loose:
         * accepts any sequence of digits and dots (e.g. "2024.01.15").
         * Invalid entries fail during splay load and are caught there. */
        bool valid = (ent->d_name[0] != '\0');
        for (const char* c = ent->d_name; *c; c++) {
            if (*c == '.' || (*c >= '0' && *c <= '9')) continue;
            valid = false; break;
        }
        if (!valid) continue;

        if (part_count >= part_cap) {
            part_cap = part_cap == 0 ? 16 : part_cap * 2;
            char** tmp = (char**)ray_realloc_raw(part_dirs, (size_t)part_cap * sizeof(char*));
            if (!tmp) { err = RAY_ERR_OOM; break; }
            part_dirs = tmp;
        }
        size_t len = strlen(ent->d_name);
        char* dup = (char*)ray_alloc_raw(len + 1);
        if (!dup) { err = RAY_ERR_OOM; break; }
        memcpy(dup, ent->d_name, len + 1);
        part_dirs[part_count++] = dup;
    }
    closedir(d);

    if (err != RAY_OK) {
        for (int64_t i = 0; i < part_count; i++) ray_free_raw(part_dirs[i]);
        ray_free_raw(part_dirs);
        return parted_error(ray_err_code_str(err), db_root,
            "cannot enumerate partition directories");
    }

    if (part_count == 0) {
        /* Directory opened fine but holds no partition directories — an
         * EMPTY (or non-parted) db, not an I/O failure.  Report success
         * with a zero count and let each caller decide what "empty" means
         * (tables/fill → empty result; get → error, nothing to read). */
        ray_free_raw(part_dirs);
        *out_dirs = NULL;
        *out_count = 0;
        return NULL;
    }

    /* Classify, then sort into key order (see above).  A digit-only name
     * past int64 in an otherwise integer set is a key of no type: fail
     * naming it rather than hand every consumer a silently retyped set. */
    uint8_t mc_type = RAY_MC_SYM;
    int64_t bad = 0;
    if (infer_mc_type(part_dirs, part_count, &mc_type, &bad) != RAY_OK) {
        ray_t* e = parted_error("corrupt", db_root,
            "partition directory %s: integer name does not fit int64",
            part_dirs[bad]);
        for (int64_t i = 0; i < part_count; i++) ray_free_raw(part_dirs[i]);
        ray_free_raw(part_dirs);
        return e;
    }
    qsort(part_dirs, (size_t)part_count, sizeof(char*),
          mc_type == RAY_MC_I64 ? int_name_cmp : name_cmp);

    *out_dirs = part_dirs;
    *out_count = part_count;
    if (out_mc_type) *out_mc_type = mc_type;
    return NULL;
}

/* --------------------------------------------------------------------------
 * ray_null_fill — `rows` cells of `type`'s null on the heap (part.h).  It is
 * the segment of a column a ragged partition lacks only where generation 2
 * cannot hold the type (LIST, or a big-endian host); otherwise it is the
 * fill one chunk of the lazy segment is encoded from (missing_seg), and the
 * group's plain stand-in for that segment (group.c, grp_synth_plain).
 * -------------------------------------------------------------------------- */
ray_t* ray_null_fill(int8_t type, int64_t rows, struct ray_sym_domain_s* dom) {
    if (type == RAY_LIST) {
        ray_t* l = ray_list_new(rows);
        if (!l || RAY_IS_ERR(l)) return l ? l : ray_error("oom", NULL);
        ray_t** e = (ray_t**)ray_data(l);
        for (int64_t i = 0; i < rows; i++) e[i] = RAY_NULL_OBJ;   /* arena object: no ref */
        l->len = rows;
        return l;
    }
    ray_t* v = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W8, rows) : ray_vec_new(type, rows);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    v->len = rows;
    void* p = ray_data(v);
    switch (type) {
        case RAY_F64:
            for (int64_t i = 0; i < rows; i++) ((double*)p)[i] = NULL_F64;
            break;
        case RAY_F32:
            for (int64_t i = 0; i < rows; i++) ((float*)p)[i] = NULL_F32;
            break;
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
            for (int64_t i = 0; i < rows; i++) ((int64_t*)p)[i] = NULL_I64;
            break;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            for (int64_t i = 0; i < rows; i++) ((int32_t*)p)[i] = NULL_I32;
            break;
        case RAY_I16:
            for (int64_t i = 0; i < rows; i++) ((int16_t*)p)[i] = NULL_I16;
            break;
        case RAY_SYM: case RAY_STR: case RAY_GUID:     /* id 0, the empty string, the zero GUID */
        case RAY_BOOL: case RAY_U8:
            memset(p, 0, (size_t)rows * ray_sym_elem_size(type, v->attrs));
            break;
        default:
            ray_release(v);
            return ray_error("nyi", "parted: a partition lacks a column of type %s", ray_type_name(type));
    }
    if (type != RAY_BOOL && type != RAY_U8 && rows > 0) v->attrs |= RAY_ATTR_HAS_NULLS;
    if (type == RAY_SYM && dom) {
        ray_sym_domain_retain(dom);
        v->sym_domain = dom;          /* the fresh vector holds the immortal runtime domain: no release */
    }
    return v;
}

/* --------------------------------------------------------------------------
 * missing_seg — the segment of a column a ragged partition lacks: `rows`
 * rows of the column's null, so every column of a parted table has the
 * table's row count, segment by segment, and a consumer never meets a
 * missing segment (#724).
 *
 * Every type generation 2 stores gets a lazy all-null segment: a
 * generation-2 RAY_ENCCOL over an in-memory image (ray_encw_null_image, an
 * anonymous mapping the enccol owns and unmaps), so opening costs about
 * n_chunks x (64 B + one chunk body) of mapped memory — 11.5 KiB per 65536
 * rows of I64, ~18 MB per 100M rows where a heap fill held 800 MB — and the
 * rows decode only when a query reads them, like any encoded segment (its
 * directory answers null presence without a decode).  The image is the file
 * the generation-2 writer writes for ray_null_fill's vector, so its
 * materialization is that vector: the same nulls and attrs (HAS_NULLS on
 * every nullable type), SYM over `dom`.  The segment is marked synthetic:
 * generation inheritance treats it as the plain fill it stands for (a save
 * without a compress option over a generation-0 or fresh destination writes
 * generation 0, as the heap fill did).  The image is never a file: a save
 * re-encodes it through the writers.  LIST (and every type on a
 * host without generation 2) keeps the heap fill: rows x element size,
 * held for the table's lifetime.  `what` names the segment in errors.
 * -------------------------------------------------------------------------- */
static ray_t* missing_seg(int8_t type, int64_t rows, struct ray_sym_domain_s* dom, const char* what) {
    if (!ray_enc_gen2_supported() || !ray_encw_type_supported(type))
        return ray_null_fill(type, rows, dom);
    ray_t* fill = ray_null_fill(type, rows < RAY_ENC_CHUNK ? rows : RAY_ENC_CHUNK, dom);
    if (!fill || RAY_IS_ERR(fill)) return fill ? fill : ray_error("oom", NULL);
    void* img = NULL; size_t size = 0;
    ray_err_t e = ray_encw_null_image(type, fill->attrs, rows, 0, ray_data(fill), &img, &size);
    ray_release(fill);
    if (e != RAY_OK) return ray_error(ray_err_code_str(e), "%s: null segment", what);
    ray_t* v = ray_enccol_open(img, size, what, type == RAY_SYM ? dom : NULL, false);
    if (v && !RAY_IS_ERR(v)) ray_enccol_set_synthetic(v);   /* inherits as plain (colwrite.c) */
    return v;
}

/* --------------------------------------------------------------------------
 * Partition reuse across mounts
 *
 * ray_read_parted used to open every partition of the table from scratch
 * on every call.  A process that follows a database another process
 * appends to has to call it again to see a new or replaced partition, and
 * at a few microseconds per column file an unchanged root of twenty
 * thousand files cost a tenth of a second per call before any row was
 * read.  Loaded partition tables are therefore kept here, keyed by the
 * partition's table path, and reused while the directory they were read
 * from is the one on disk.
 *
 * A table behind .current was read from a published generation, which no
 * writer of the engine changes once .current names it: a save or an append
 * writes a new generation and moves .current.  Its identity is the resolved
 * generation path plus the device, inode, size, mtime and ctime of the
 * generation directory and of its .d, two stats however many columns it
 * has.  A copy relinked under the same path has another directory inode, and
 * a name a prune freed and a later writer took again is another directory
 * with another .d.  A file edited in place inside a published generation by
 * something other than the engine is not noticed until .current moves; the
 * storage guide says not to do that.  A table without .current (written in
 * place by its first write) keeps the signature of .d and of every column
 * file, since the next in-place write may rewrite any of them.
 *
 * Symbol columns must also use the domain opened for this mount (in
 * particular, a missing .sym must not be hidden by reuse).
 *
 * Ownership is thread-local: ray_t reference counts are not atomic on
 * ordinary callers.  Each thread keeps at most RAY_PART_CACHE_MAX tables
 * (1024; RAY_PART_CACHE_MAX in the environment, read once, sets another
 * count, and 0 sets none); the least recently mounted are evicted first.
 * GC, symbol-domain opens and the next mount discard entries whose columns
 * have no users outside the cache.  Heap abandon/destroy releases the rest
 * before the heap changes owner or is unmapped.
 *
 * A mount looks up, replaces and evicts one entry per partition, so none of
 * these walks the cache: entries are chained by key hash, and a recency
 * list runs from the newest (a hit moves its entry there) to the oldest
 * (the eviction's).  A cyclic pass over more partitions than the cap holds
 * hits nothing, but then costs the loads and no more.
 * -------------------------------------------------------------------------- */

typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t  mtime_s;
    int64_t  mtime_ns;
    int64_t  ctime_s;
    int64_t  ctime_ns;
} part_file_sig_t;

typedef struct part_cache_entry_s {
    char*            key;       /* "<root>/<partition>/<table>" as mounted */
    char*            resolved;  /* generation directory the table came from */
    ray_t*           tbl;       /* the loaded splayed table; one ref held here */
    part_file_sig_t* sigs;      /* see part_sig_path */
    int64_t          nsigs;
    bool             gen;       /* resolved through .current */
    uint64_t         seq;       /* the last mount that touched this entry */
    uint64_t         hash;      /* ray_hash_bytes of key */
    struct part_cache_entry_s* chain;   /* next in the same bucket */
    struct part_cache_entry_s* newer;   /* recency list, toward g_part_newest */
    struct part_cache_entry_s* older;   /* toward g_part_oldest */
} part_cache_entry_t;

#define RAY_PART_CACHE_MAX 1024
static RAY_TLS part_cache_entry_t** g_part_buckets;   /* g_part_nbuckets chains */
static RAY_TLS size_t g_part_nbuckets;                /* a power of two; 0 when empty */
static RAY_TLS part_cache_entry_t* g_part_newest;
static RAY_TLS part_cache_entry_t* g_part_oldest;
static RAY_TLS uint64_t g_part_seq;
static RAY_TLS size_t g_part_count;

/* The cap is per thread but one setting for the process: -1 until the
 * environment is read. */
static _Atomic(int64_t) g_part_cap = -1;

static int64_t part_cache_cap(void) {
    int64_t cap = atomic_load_explicit(&g_part_cap, memory_order_relaxed);
    if (cap >= 0) return cap;
    cap = RAY_PART_CACHE_MAX;
    const char* e = getenv("RAY_PART_CACHE_MAX");
    if (e && *e >= '0' && *e <= '9') {   /* a decimal count; anything else keeps the default */
        char* end = NULL;
        unsigned long long v = strtoull(e, &end, 10);
        if (end && *end == '\0' && v <= (unsigned long long)INT64_MAX) cap = (int64_t)v;
    }
    int64_t unread = -1;   /* a setter that ran meanwhile wins */
    atomic_compare_exchange_strong(&g_part_cap, &unread, cap);
    return atomic_load_explicit(&g_part_cap, memory_order_relaxed);
}

int64_t ray_parted_cache_set_max(int64_t max) {
    int64_t was = part_cache_cap();
    atomic_store_explicit(&g_part_cap, max < 0 ? -1 : max, memory_order_relaxed);
    return was;
}

static bool part_file_sig(const char* path, part_file_sig_t* out) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    out->dev  = (uint64_t)st.st_dev;
    out->ino  = (uint64_t)st.st_ino;
    out->size = (uint64_t)st.st_size;
#if defined(__APPLE__)
    out->mtime_s  = (int64_t)st.st_mtimespec.tv_sec;
    out->mtime_ns = (int64_t)st.st_mtimespec.tv_nsec;
    out->ctime_s = (int64_t)st.st_ctimespec.tv_sec;
    out->ctime_ns = (int64_t)st.st_ctimespec.tv_nsec;
#elif defined(RAY_OS_WINDOWS)
    out->mtime_s  = (int64_t)st.st_mtime;
    out->mtime_ns = 0;
    out->ctime_s = (int64_t)st.st_ctime;
    out->ctime_ns = 0;
#else
    out->mtime_s  = (int64_t)st.st_mtim.tv_sec;
    out->mtime_ns = (int64_t)st.st_mtim.tv_nsec;
    out->ctime_s = (int64_t)st.st_ctim.tv_sec;
    out->ctime_ns = (int64_t)st.st_ctim.tv_nsec;
#endif
    return true;
}

static bool part_sig_eq(const part_file_sig_t* a, const part_file_sig_t* b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->mtime_s == b->mtime_s && a->mtime_ns == b->mtime_ns &&
           a->ctime_s == b->ctime_s && a->ctime_ns == b->ctime_ns;
}

/* Path of signature slot i.  A published generation: the generation
 * directory, then its schema file.  A table written in place: the schema
 * file, then the table's columns. */
static bool part_sig_path(const char* resolved, ray_t* tbl, bool gen, int64_t i,
                          char* out, size_t out_sz) {
    int n;
    if (gen && i == 0) {
        n = snprintf(out, out_sz, "%s", resolved);
    } else if (gen ? i == 1 : i == 0) {
        n = snprintf(out, out_sz, "%s/.d", resolved);
    } else {
        ray_t* name = ray_sym_str(ray_table_col_name(tbl, i - 1));
        if (!name || RAY_IS_ERR(name)) return false;
        n = snprintf(out, out_sz, "%s/%.*s", resolved,
                     (int)ray_str_len(name), ray_str_ptr(name));
    }
    return n > 0 && (size_t)n < out_sz;
}

static int64_t part_nsigs(ray_t* tbl, bool gen) {
    return gen ? 2 : 1 + ray_table_ncols(tbl);
}

static bool part_sigs_take(const char* resolved, ray_t* tbl, bool gen,
                           part_file_sig_t* sigs, int64_t n) {
    char path[1100];
    for (int64_t i = 0; i < n; i++) {
        if (!part_sig_path(resolved, tbl, gen, i, path, sizeof(path))) return false;
        if (!part_file_sig(path, &sigs[i])) return false;
    }
    return true;
}

/* Every file the entry was taken from is still the same file. */
static bool part_entry_current(const part_cache_entry_t* e) {
    char path[1100];
    part_file_sig_t now;
    for (int64_t i = 0; i < e->nsigs; i++) {
        if (!part_sig_path(e->resolved, e->tbl, e->gen, i, path, sizeof(path))) return false;
        if (!part_file_sig(path, &now)) return false;
        if (!part_sig_eq(&now, &e->sigs[i])) return false;
    }
    return true;
}

/* key, resolved and sigs live in the entry's own block. */
static void part_entry_free(part_cache_entry_t* e) {
    if (!e) return;
    if (e->tbl) ray_release(e->tbl);
    ray_free_raw(e);
}

/* Describe a freshly loaded partition.  NULL when it cannot be described
 * (a path too long, a file already gone): the load is still returned to
 * the caller, it just is not kept.  One block from the thread's heap (the
 * cache is cleared before the heap goes): past the cap every mount of a
 * partition loads it and evicts another, and a mapping per entry and per
 * string made each miss cost more than the load. */
static part_cache_entry_t* part_entry_new(const char* key, const char* resolved,
                                          ray_t* tbl, bool gen) {
    int64_t n = part_nsigs(tbl, gen);
    size_t kl = strlen(key) + 1, rl = strlen(resolved) + 1;
    size_t sz = sizeof(part_cache_entry_t) + (size_t)n * sizeof(part_file_sig_t);
    part_cache_entry_t* e = (part_cache_entry_t*)ray_calloc_raw(sz + kl + rl);
    if (!e) return NULL;
    e->sigs     = (part_file_sig_t*)(e + 1);
    e->nsigs    = n;
    e->gen      = gen;
    e->key      = (char*)e + sz;
    e->resolved = e->key + kl;
    memcpy(e->key, key, kl);
    memcpy(e->resolved, resolved, rl);
    if (!part_sigs_take(resolved, tbl, gen, e->sigs, n)) {
        part_entry_free(e);
        return NULL;
    }
    e->tbl = tbl;
    ray_retain(tbl);
    return e;
}

static part_cache_entry_t* part_cache_find(const char* key, uint64_t hash) {
    if (!g_part_nbuckets) return NULL;
    for (part_cache_entry_t* e = g_part_buckets[hash & (g_part_nbuckets - 1)]; e; e = e->chain)
        if (e->hash == hash && strcmp(e->key, key) == 0) return e;
    return NULL;
}

/* Room for one more entry at no more than one per bucket.  False only when
 * there is no table at all; a table that cannot grow serves, chains longer. */
static bool part_cache_reserve(void) {
    if (g_part_count < g_part_nbuckets) return true;
    size_t n = g_part_nbuckets ? g_part_nbuckets * 2 : 64;
    part_cache_entry_t** b = (part_cache_entry_t**)ray_calloc_raw(n * sizeof(*b));
    if (!b) return g_part_nbuckets != 0;
    for (size_t i = 0; i < g_part_nbuckets; i++) {
        for (part_cache_entry_t* e = g_part_buckets[i], *next; e; e = next) {
            next = e->chain;
            e->chain = b[e->hash & (n - 1)];
            b[e->hash & (n - 1)] = e;
        }
    }
    ray_free_raw(g_part_buckets);
    g_part_buckets = b;
    g_part_nbuckets = n;
    return true;
}

static void part_cache_push_newest(part_cache_entry_t* e) {
    e->newer = NULL;
    e->older = g_part_newest;
    if (g_part_newest) g_part_newest->newer = e; else g_part_oldest = e;
    g_part_newest = e;
}

static void part_cache_unlink_recency(part_cache_entry_t* e) {
    if (e->newer) e->newer->older = e->older; else g_part_newest = e->older;
    if (e->older) e->older->newer = e->newer; else g_part_oldest = e->newer;
    e->newer = e->older = NULL;
}

/* After part_cache_reserve. */
static void part_cache_insert(part_cache_entry_t* e) {
    part_cache_entry_t** b = &g_part_buckets[e->hash & (g_part_nbuckets - 1)];
    e->chain = *b;
    *b = e;
    part_cache_push_newest(e);
    g_part_count++;
}

static void part_cache_remove(part_cache_entry_t* e) {
    for (part_cache_entry_t** pp = &g_part_buckets[e->hash & (g_part_nbuckets - 1)];
         *pp; pp = &(*pp)->chain) {
        if (*pp == e) { *pp = e->chain; break; }
    }
    part_cache_unlink_recency(e);
    g_part_count--;
    part_entry_free(e);
}

/* Only the owning thread visits or releases its cached objects.  An empty
 * cache gives its table back too. */
static void part_cache_drop(bool (*keep)(const part_cache_entry_t*, const void*),
                            const void* ctx) {
    for (part_cache_entry_t* e = g_part_newest, *older; e; e = older) {
        older = e->older;
        if (!keep(e, ctx)) part_cache_remove(e);
    }
    if (g_part_count == 0 && g_part_buckets) {
        ray_free_raw(g_part_buckets);
        g_part_buckets = NULL;
        g_part_nbuckets = 0;
    }
}

static bool part_keep_used(const part_cache_entry_t* e, const void* ctx) {
    (void)ctx;
    if (ray_atomic_load(&e->tbl->rc) > 1) return true;
    for (int64_t i = 0; i < ray_table_ncols(e->tbl); i++) {
        ray_t* col = ray_table_slot_idx(e->tbl, i);   /* the slot itself: never decoded */
        if (col && ray_atomic_load(&col->rc) > 1) return true;
    }
    return false;
}

void ray_parted_cache_prune(void) {
    part_cache_drop(part_keep_used, NULL);
}

static bool part_domain_matches(ray_t* tbl, struct ray_sym_domain_s* dom) {
    for (int64_t i = 0; i < ray_table_ncols(tbl); i++) {
        ray_t* col = ray_table_slot_idx(tbl, i);   /* the slot itself: never decoded */
        if (!col) continue;
        if (col->type == RAY_ENCCOL) {
            ray_enccol_t* e = ray_enccol_of(col);
            if (e && e->type == RAY_SYM && e->dom != dom) return false;
        } else if (col->type == RAY_SYM && ray_sym_vec_domain(col) != dom) {
            return false;
        }
    }
    return true;
}

#ifdef DEBUG
static RAY_TLS void (*g_part_after_load)(const char*, void*);
static RAY_TLS void* g_part_after_load_ctx;

void ray_parted_test_after_load(void (*fn)(const char* path, void* ctx), void* ctx) {
    g_part_after_load = fn;
    g_part_after_load_ctx = ctx;
}
#endif

/* Open one partition's table for mount `seq`: the kept table when the
 * partition is unchanged, otherwise a fresh load that replaces whatever
 * was kept for this path.  Errors come back exactly as from
 * ray_read_splayed_dom. */
static ray_t* part_open(const char* path, struct ray_sym_domain_s* dom,
                        uint64_t seq, bool* reused) {
    *reused = false;
    char resolved[1024];
    if (ray_splay_resolve_dir(path, resolved, sizeof(resolved)) != RAY_OK)
        return ray_read_splayed_dom(path, dom);   /* the loader reports it */
    /* Resolved elsewhere than the table directory: through .current. */
    bool gen = strcmp(resolved, path) != 0;

    uint64_t hash = ray_hash_bytes(path, strlen(path));
    part_cache_entry_t* e = part_cache_find(path, hash);
    if (e && strcmp(e->resolved, resolved) == 0 &&
        part_domain_matches(e->tbl, dom) && part_entry_current(e)) {
        e->seq = seq;
        part_cache_unlink_recency(e);
        part_cache_push_newest(e);
        ray_t* tbl = e->tbl;
        ray_retain(tbl);
        *reused = true;
        return tbl;
    }
    /* changed, if kept: replaced below once the fresh load succeeds */

    /* A generation's signature does not depend on the table: taken before
     * the load too, so that the kept one describes the directory read. */
    part_file_sig_t before[2];
    bool described = gen && part_sigs_take(resolved, NULL, true, before, 2);

    ray_t* tbl = ray_read_splayed_dom(path, dom);
    if (!tbl || RAY_IS_ERR(tbl)) return tbl;
#ifdef DEBUG
    if (g_part_after_load) g_part_after_load(path, g_part_after_load_ctx);
#endif
    if (gen && !described) return tbl;

    /* Keep it only if the generation did not move during the load; the
     * table and the signature must describe the same directory. */
    char now[1024];
    if (ray_splay_resolve_dir(path, now, sizeof(now)) != RAY_OK ||
        strcmp(now, resolved) != 0)
        return tbl;
    part_cache_entry_t* fresh = part_entry_new(path, resolved, tbl, gen);
    if (!fresh) return tbl;
    if (gen && !(part_sig_eq(&fresh->sigs[0], &before[0]) &&
                 part_sig_eq(&fresh->sigs[1], &before[1]))) {
        part_entry_free(fresh);
        return tbl;
    }

    /* Looked up again: the load may have pruned the entry found above. */
    part_cache_entry_t* old = part_cache_find(path, hash);
    if (old) part_cache_remove(old);
    if (!part_cache_reserve()) {
        part_entry_free(fresh);
        return tbl;
    }
    fresh->seq = seq;
    fresh->hash = hash;
    part_cache_insert(fresh);
    /* Never the fresh entry: it is the newest of at least two.  The count
     * widens rather than the cap narrowing: where size_t is 32 bits, a cap
     * of 2^32 would otherwise read as 0 and evict the fresh entry too. */
    int64_t cap = part_cache_cap();
    while (cap > 0 && (uint64_t)g_part_count > (uint64_t)cap)
        part_cache_remove(g_part_oldest);
    return tbl;
}

/* After a complete mount of <db_root>/<table_name>: drop the entries of
 * that table the mount did not touch — partitions that are gone. */
typedef struct { const char* root; const char* table; uint64_t seq; } part_sweep_t;
static bool part_keep_touched(const part_cache_entry_t* e, const void* ctx) {
    const part_sweep_t* s = (const part_sweep_t*)ctx;
    size_t rl = strlen(s->root), tl = strlen(s->table), kl = strlen(e->key);
    /* "<db_root>/<one directory>/<table_name>" */
    bool ours = kl > rl + tl + 2 &&
                strncmp(e->key, s->root, rl) == 0 && e->key[rl] == '/' &&
                strcmp(e->key + kl - tl, s->table) == 0 &&
                e->key[kl - tl - 1] == '/' &&
                memchr(e->key + rl + 1, '/', kl - tl - rl - 2) == NULL;
    return !ours || e->seq == s->seq;
}
static void part_cache_sweep(const char* db_root, const char* table_name,
                             uint64_t seq) {
    part_sweep_t s = { db_root, table_name, seq };
    part_cache_drop(part_keep_touched, &s);
}

static bool part_keep_none(const part_cache_entry_t* e, const void* ctx) {
    (void)e; (void)ctx;
    return false;
}

void ray_parted_cache_clear(void) {
    part_cache_drop(part_keep_none, NULL);
}

/* Does the .d schema of `dir` name column `name`?  Read only after a
 * column file the loaded schema left out was found in `dir`.  1: it names
 * it; 0: it does not; -1: that cannot be told (the .d path does not fit the
 * platform's PATH_MAX, or the .d cannot be read as a name list). */
static int part_schema_names(const char* dir, const char* name, size_t len) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/.d", dir);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    ray_t* schema = ray_col_load(path);
    if (!schema || RAY_IS_ERR(schema)) {
        if (schema) ray_error_free(schema);
        return -1;
    }
    int named = -1;
    if (schema->type == RAY_STR) {
        named = 0;
        for (int64_t c = 0; !named && c < schema->len; c++) {
            size_t l = 0;
            const char* s = ray_str_vec_get(schema, c, &l);
            named = s && l == len && memcmp(s, name, len) == 0;
        }
    }
    ray_release(schema);
    return named;
}

/* Partition `path` (a table directory) loaded with fewer columns than the
 * first partition, `first`: columns [have, want) of `first` read as nulls.
 * That is a table written with fewer columns, whose directory holds none of
 * those columns, or a schema that lost columns the directory still holds (a
 * .d replaced by a narrower one: its rows would vanish from the mount).  The
 * second is refused as corrupt.  Nothing is written.  NULL: consistent.
 *
 * `first` is the reference: each partition is checked against its columns,
 * not against the others.  So a root whose partitions were all narrowed the
 * same way (every .d naming the same columns, every directory still holding
 * the rest) is not detected; only a partition that lacks columns the first
 * one has is examined.
 *
 * Only the missing columns' own names are looked up, in the directory the
 * loader resolves (the generation .current names, or the table directory):
 * column names never start with '.', so locks, schemas, symfiles and
 * generations never match, and a directory is not a column file.  A file is
 * confirmed against that directory's .d before the refusal, so a generation
 * published between the load and this check (its .d names the column) is not
 * taken for corruption.
 *
 * Absence and uncheckability are kept apart, and neither is inferred from a
 * failed step.  The partition's selected generation is resolved into a
 * 1024-byte directory buffer, and each column file path is then built in full
 * from it in a buffer PATH_MAX bytes long, the platform's own limit: a
 * directory that cannot be resolved into its buffer, a file path that does not
 * fit, a column name that cannot be read, a .d that cannot
 * be read, and any stat failure other than ENOENT/ENOTDIR (a link loop, EIO,
 * EACCES) are io errors, because whether rows were lost cannot be told.  A name
 * that is absent (ENOENT, ENOTDIR, a dangling link) is a column not written.  A
 * file that is there, regular, and not named by the .d, is the product's own
 * refusal: corrupt, however long its path is. */
static ray_t* part_ragged_check(const char* db_root, const char* part_dir,
                                const char* table_name, const char* path,
                                ray_t* first, const char* first_dir,
                                int64_t have, int64_t want) {
    char dir[1024];
    if (ray_splay_resolve_dir(path, dir, sizeof(dir)) != RAY_OK)
        return parted_error("io", db_root,
            "partition %s/%s lacks columns of %s, and its selected "
            "generation cannot be resolved to check them",
            part_dir, table_name, first_dir);
    for (int64_t c = have; c < want; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(first, c));
        if (!na)
            return parted_error("io", db_root,
                "partition %s/%s lacks column %lld of %s, whose "
                "name cannot be read",
                part_dir, table_name, (long long)c, first_dir);
        const char* name = ray_str_ptr(na);
        size_t len = ray_str_len(na);
        char file[PATH_MAX];
        int n = snprintf(file, sizeof(file), "%s/%.*s", dir, (int)len, name);
        if (n < 0 || (size_t)n >= sizeof(file))
            return parted_error("io", db_root,
                "partition %s/%s lacks column %lld ('%.*s') of %s, "
                "and its file path is longer than the platform allows (%d "
                "bytes): cannot be examined",
                part_dir, table_name, (long long)c, (int)len, name,
                first_dir, (int)sizeof(file));
        struct stat st;
        if (stat(file, &st) != 0) {
            /* Absent (a dangling link too): the column was not written. */
            if (errno == ENOENT || errno == ENOTDIR) continue;
            /* Anything else leaves it unknown whether rows are lost. */
            return parted_error("io", db_root,
                "partition %s/%s lacks column %lld ('%.*s') of %s, "
                "and its file there cannot be examined: %s",
                part_dir, table_name, (long long)c, (int)len, name,
                first_dir, strerror(errno));
        }
        if (!S_ISREG(st.st_mode)) continue;
        int named = part_schema_names(dir, name, len);
        if (named < 0)
            return parted_error("io", db_root,
                "partition %s/%s lacks column %lld ('%.*s') of %s, "
                "and its .d cannot be read to tell whether the file there is "
                "a column: cannot be examined",
                part_dir, table_name, (long long)c, (int)len, name,
                first_dir);
        if (named) continue;
        return parted_error("corrupt", db_root,
            "partition %s/%s has %lld columns, but holds the file of "
            "column %lld ('%.*s') of %s, which its .d schema does not name",
            part_dir, table_name, (long long)have, (long long)c,
            (int)len, name, first_dir);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * ray_read_parted — zero-copy open of a partitioned table
 *
 * Builds parted columns (RAY_PARTED_BASE + base_type) where each segment
 * is an mmap'd vector from ray_read_splayed. Also builds a MAPCOMMON column
 * with partition key names and row counts.  No segment is missing: a
 * partition lacking a tail column gets a segment of nulls of its row count
 * (missing_seg: a lazy all-null encoded segment, O(chunks) bytes at open;
 * BOOL and U8, which have no null, read as false and 0), so every column's
 * segment p has MAPCOMMON row count p.  That fill is reached only after
 * part_ragged_check has found every missing column absent from the
 * partition's selected generation: a regular file for one that the .d omits
 * refuses the mount as corrupt, and a lookup that cannot be completed
 * refuses it as io.  The first partition is the schema reference, so a root
 * narrowed the same way in every partition mounts with the narrower schema.
 * -------------------------------------------------------------------------- */

ray_t* ray_read_parted(const char* db_root, const char* table_name) {
    if (!db_root || !table_name) return ray_error("io", "parted load: no root or table name");
    bool trace = ray_env_flag("RAY_CSV_TRACE");
    if (trace)
        ray_esc_fprintf(stderr, "parted.get: root=%s table=%s\n", db_root, table_name);

    /* Validate table_name: no path separators or traversal */
    if (strchr(table_name, '/') || strchr(table_name, '\\') ||
        strstr(table_name, "..") || table_name[0] == '.')
        return ray_error("io", "parted load: table name '%s' must be a plain name (no '/', '..' or leading '.')", EPATH(table_name));

    /* Release unused domains before opening a possibly rebuilt root. */
    ray_parted_cache_prune();

    /* Build sym_path. */
    char sym_path[1024];
    int sn = snprintf(sym_path, sizeof(sym_path), "%s/.sym", db_root);
    if (sn < 0 || (size_t)sn >= sizeof(sym_path))
        return ray_error("io", "parted load \"%s\": the symfile path is too long", EPATH(db_root));

    /* Open root/sym ONCE as the shared FILE domain for every partition's
     * SYM columns (sym-domain spec: partitions have no own symfiles; the
     * parted view is index-coherent by construction).  Tables without
     * RAY_SYM columns never produce a symfile, so a missing root-level
     * symfile is normal — the loud "sym" error fires only if a SYM
     * column is actually encountered (store/col.c). */
    uint64_t seq = ++g_part_seq;
    struct ray_sym_domain_s* dom = NULL;
    struct stat sym_st;
    if (stat(sym_path, &sym_st) == 0) {
        dom = ray_sym_domain_open(sym_path);
        if (!dom) {
            part_cache_sweep(db_root, table_name, seq);
            return ray_error("corrupt",
                "symfile %s: unreadable or not a symfile", EPATH(sym_path));
        }
    }

    /* Scan db_root for partition directories (the ".sym" dotfile is skipped);
     * the set comes back in key order together with its MAPCOMMON key type. */
    char** part_dirs = NULL;
    int64_t part_count = 0;
    uint8_t mc_type = RAY_MC_SYM;
    ray_t* collect_err = collect_part_dirs(db_root, &part_dirs, &part_count, &mc_type, false);
    if (collect_err) {
        if (trace)
            fprintf(stderr, "parted.get: collect dirs failed err=%s\n",
                    ray_err_code(collect_err));
        if (dom) ray_sym_domain_release(dom);
        part_cache_sweep(db_root, table_name, seq);
        return collect_err;
    }
    int64_t reused_n = 0;

    /* No partitions: there is no named table to read.  Unlike
     * .db.parted.tables (which lists nothing), reading data from an empty
     * or non-parted root is a genuine error. */
    if (part_count <= 0) {
        part_cache_sweep(db_root, table_name, seq);
        if (dom) ray_sym_domain_release(dom);
        return parted_error("io", db_root, "no partition directories");
    }

    /* Open each partition via ray_read_splayed */
    ray_t* part_err = NULL;
    ray_t** part_tables = (ray_t**)ray_sys_alloc((size_t)part_count * sizeof(ray_t*));
    if (!part_tables) goto fail_dirs;
    memset(part_tables, 0, (size_t)part_count * sizeof(ray_t*));

    char path[1024];
    for (int64_t p = 0; p < part_count; p++) {
        /* Cancellation checkpoint (per partition — each loads a whole splayed
         * table).  part_tables[p] is still NULL; the fail_tables ladder
         * releases already-loaded partitions, part_dirs and the sym domain. */
        if (ray_interrupted()) {
            part_err = ray_error("cancel", "interrupted");
            goto fail_tables;
        }
        int pn = snprintf(path, sizeof(path), "%s/%s/%s", db_root, part_dirs[p], table_name);
        if (pn < 0 || (size_t)pn >= sizeof(path)) {
            part_tables[p] = NULL;
            part_err = parted_error("range", db_root, "partition path %s/%s too long",
                                    part_dirs[p], table_name);
            goto fail_tables;
        }
        /* Resolve the generation before refreshing the shared symbol domain.
         * ray_read_splayed_dom reopens the cached domain by path, so symbols
         * appended by a concurrent publisher are visible before columns load.
         * An unchanged partition comes back from the previous mount. */
        bool reused = false;
        part_tables[p] = part_open(path, dom, seq, &reused);
        if (reused) reused_n++;
        if (!part_tables[p] || RAY_IS_ERR(part_tables[p])) {
            if (trace)
                ray_esc_fprintf(stderr, "parted.get: splayed load failed part=%" PRId64 " path=%s err=%s\n",
                        p, path,
                        part_tables[p] && RAY_IS_ERR(part_tables[p])
                            ? ray_err_code(part_tables[p]) : "io");
            /* Propagate the partition's error verbatim — the loud "sym"
             * error (SYM columns + no root/sym) must not degrade to a
             * generic "io". */
            part_err = part_tables[p]; /* error objects survive release */
            part_tables[p] = NULL;
            goto fail_tables;
        }
    }

    /* Every partition is open: forget the ones this root no longer has. */
    part_cache_sweep(db_root, table_name, seq);
    if (trace)
        fprintf(stderr, "parted.get: parts=%" PRId64 " reused=%" PRId64 "\n",
                part_count, reused_n);

    /* Get schema from first partition */
    int64_t ncols = ray_table_ncols(part_tables[0]);
    if (ncols <= 0) {
        if (trace)
            fprintf(stderr, "parted.get: empty first partition\n");
        part_err = parted_error("corrupt", db_root,
            "first partition %s/%s has no columns",
            part_dirs[0], table_name);
        goto fail_tables;
    }
    if (trace)
        fprintf(stderr, "parted.get: ncols=%" PRId64 "\n", ncols);

    /* Cross-partition schema validation: column association is by INDEX
     * (see the data-column loop below), so every column a partition has
     * must match the first partition's name and type at the same index.
     * A partition MAY have fewer columns — a prefix of the first one's —
     * but never more, and never a renamed/retyped column (silent
     * mis-association otherwise).  The prefix is not accepted on its
     * names and types alone: part_ragged_check below looks for each
     * missing column in the partition's selected generation (.current's
     * target, or the table directory).  Only when none is there as a
     * regular file the .d omits, and every lookup completes, does the
     * missing tail read as segments of nulls (supported ragged mode,
     * missing_seg; false for BOOL, 0 for U8).  Such a file is corrupt (a
     * .d that lost columns); a lookup that fails other than as absent
     * (ENOENT/ENOTDIR, a dangling link) is io.  The first partition is
     * the reference, so it must hold the full schema: narrowing every
     * partition the same way is not detected.  SYM
     * index width (attrs) may legally differ per partition — partitions
     * written at different dictionary sizes carry different index
     * widths; compare types only. */
    for (int64_t p = 1; p < part_count; p++) {
        int64_t ncols_p = ray_table_ncols(part_tables[p]);
        if (ncols_p > ncols) {
            part_err = parted_error("corrupt", db_root,
                "partition %s/%s has %lld columns, "
                "expected at most %lld (from %s)",
                part_dirs[p], table_name,
                (long long)ncols_p, (long long)ncols, part_dirs[0]);
            goto fail_tables;
        }
        for (int64_t c = 0; c < ncols_p; c++) {
            int64_t n0 = ray_table_col_name(part_tables[0], c);
            int64_t np = ray_table_col_name(part_tables[p], c);
            ray_col_meta_t m0, mp;
            bool h0 = ray_table_col_meta_idx(part_tables[0], c, &m0);
            bool hp = ray_table_col_meta_idx(part_tables[p], c, &mp);
            if (n0 != np || !h0 || !hp || m0.type != mp.type) {
                ray_t* na = ray_sym_str(np);
                part_err = parted_error("corrupt", db_root,
                    "partition %s/%s column %lld ('%.*s') "
                    "does not match partition %s (name/type mismatch)",
                    part_dirs[p], table_name, (long long)c,
                    na ? (int)ray_str_len(na) : 1,
                    na ? ray_str_ptr(na) : "?", part_dirs[0]);
                goto fail_tables;
            }
        }
        /* Fewer columns: written so, or a schema that lost columns whose
         * files are still there (refused).  Full partitions are not looked
         * at. */
        if (ncols_p < ncols) {
            int pn = snprintf(path, sizeof(path), "%s/%s/%s", db_root, part_dirs[p], table_name);
            if (pn < 0 || (size_t)pn >= sizeof(path)) {
                /* Unreachable after the load loop built the same path; a
                 * failure is an error, never a skipped check. */
                part_err = parted_error("range", db_root, "partition path %s/%s too long",
                                        part_dirs[p], table_name);
                goto fail_tables;
            }
            part_err = part_ragged_check(db_root, part_dirs[p], table_name, path,
                                         part_tables[0], part_dirs[0], ncols_p, ncols);
            if (part_err) goto fail_tables;
        }
    }

    /* Build result table: 1 MAPCOMMON + ncols data columns */
    ray_t* result = ray_table_new(ncols + 2);
    if (!result || RAY_IS_ERR(result)) goto fail_tables;

    /* ---- MAPCOMMON column (first) ---- */
    {
        /* key_values type matches inferred partition key type */
        int8_t kv_type = (mc_type == RAY_MC_DATE)      ? RAY_DATE
                       : (mc_type == RAY_MC_TIMESTAMP) ? RAY_TIMESTAMP
                       : (mc_type == RAY_MC_I64)       ? RAY_I64
                       :                                RAY_SYM;
        ray_t* key_values = ray_vec_new(kv_type, part_count);
        ray_t* row_counts = ray_vec_new(RAY_I64, part_count);
        if (!key_values || RAY_IS_ERR(key_values) ||
            !row_counts || RAY_IS_ERR(row_counts)) {
            if (key_values && !RAY_IS_ERR(key_values)) ray_release(key_values);
            if (row_counts && !RAY_IS_ERR(row_counts)) ray_release(row_counts);
            ray_release(result);
            goto fail_tables;
        }

        int64_t* rc_data = (int64_t*)ray_data(row_counts);
        if (mc_type == RAY_MC_DATE) {
            int32_t* kv_data = (int32_t*)ray_data(key_values);
            for (int64_t p = 0; p < part_count; p++) {
                kv_data[p] = parse_date_dir(part_dirs[p]);
                rc_data[p] = ray_table_nrows(part_tables[p]);
            }
        } else if (mc_type == RAY_MC_TIMESTAMP) {
            int64_t* kv_data = (int64_t*)ray_data(key_values);
            for (int64_t p = 0; p < part_count; p++) {
                parse_ts_dir(part_dirs[p], &kv_data[p]);   /* fit checked by is_ts_dir */
                rc_data[p] = ray_table_nrows(part_tables[p]);
            }
        } else if (mc_type == RAY_MC_I64) {
            int64_t* kv_data = (int64_t*)ray_data(key_values);
            for (int64_t p = 0; p < part_count; p++) {
                parse_int_dir(part_dirs[p], &kv_data[p]);
                rc_data[p] = ray_table_nrows(part_tables[p]);
            }
        } else {
            int64_t* kv_data = (int64_t*)ray_data(key_values);
            for (int64_t p = 0; p < part_count; p++) {
                kv_data[p] = ray_sym_intern(part_dirs[p], strlen(part_dirs[p]));
                rc_data[p] = ray_table_nrows(part_tables[p]);
            }
        }
        key_values->len = part_count;
        row_counts->len = part_count;

        ray_t* mapcommon = ray_alloc(2 * sizeof(ray_t*));
        if (!mapcommon || RAY_IS_ERR(mapcommon)) {
            ray_release(key_values);
            ray_release(row_counts);
            ray_release(result);
            goto fail_tables;
        }
        mapcommon->type = RAY_MAPCOMMON;
        mapcommon->len = 2;
        mapcommon->attrs = mc_type;
        memset(mapcommon->aux, 0, 16);

        ray_t** mc_ptrs = (ray_t**)ray_data(mapcommon);
        mc_ptrs[0] = key_values;  ray_retain(key_values);
        mc_ptrs[1] = row_counts;  ray_retain(row_counts);

        const char* mc_name = (mc_type == RAY_MC_DATE) ? "date" : "part";
        int64_t part_name_id = ray_sym_intern(mc_name, strlen(mc_name));
        result = ray_table_add_col(result, part_name_id, mapcommon);
        if (!result || RAY_IS_ERR(result)) {
            ray_release(mapcommon);
            ray_release(key_values);
            ray_release(row_counts);
            goto fail_tables;
        }

        ray_release(mapcommon);
        ray_release(key_values);
        ray_release(row_counts);
    }

    /* ---- Data columns (after MAPCOMMON) ---- */
    for (int64_t c = 0; c < ncols; c++) {
        int64_t name_id = ray_table_col_name(part_tables[0], c);
        ray_col_meta_t m0;
        if (!ray_table_col_meta_idx(part_tables[0], c, &m0)) continue;

        ray_t* parted = ray_alloc((size_t)part_count * sizeof(ray_t*));
        if (!parted || RAY_IS_ERR(parted)) {
            if (trace)
                fprintf(stderr, "parted.get: alloc failed col=%" PRId64 "\n", c);
            ray_release(result);
            goto fail_tables;
        }
        parted->type = RAY_PARTED_BASE + m0.type;
        parted->len = part_count;
        parted->attrs = 0;
        memset(parted->aux, 0, 16);

        /* Segments are the slot objects themselves, encoded or plain, never
         * decoded here: a decode failure surfaces on materialization. */
        bool any_enc = false;
        ray_t** segs = (ray_t**)ray_data(parted);
        memset(segs, 0, (size_t)part_count * sizeof(ray_t*));
        for (int64_t p = 0; p < part_count; p++) {
            ray_t* seg = ray_table_get_col_enc_idx(part_tables[p], c);
            if (seg) any_enc = true;
            else seg = ray_table_col_idx(part_tables[p], c);   /* plain slot: a lookup */
            if (seg && !RAY_IS_ERR(seg)) {
                ray_retain(seg);
                segs[p] = seg;
                continue;
            }
            /* Ragged: partition p lacks this tail column, and
             * part_ragged_check found no regular file of it in the
             * selected generation that the .d omits.  Its rows read as the
             * column's nulls (false for BOOL, 0 for U8), so the column has
             * the MAPCOMMON row count of every partition. */
            if (!seg) {
                char what[1200];
                ray_t* na = ray_sym_str(name_id);
                snprintf(what, sizeof what, "%s/%s/%s/%.*s (absent: nulls)", db_root, part_dirs[p],
                         table_name, na ? (int)ray_str_len(na) : 1, na ? ray_str_ptr(na) : "?");
                seg = missing_seg(m0.type, ray_table_nrows(part_tables[p]), dom, what);
                if (seg && !RAY_IS_ERR(seg) && seg->type == RAY_ENCCOL) any_enc = true;
            }
            if (!seg || RAY_IS_ERR(seg)) {
                ray_release(parted);                           /* releases the filled segs */
                ray_release(result);
                part_err = seg ? seg : ray_error("oom", NULL);
                goto fail_tables;
            }
            segs[p] = seg;
        }
        ray_t* slot = parted;
        if (any_enc) {
            slot = ray_enccol_parted_new(parted);
            ray_release(parted);
            if (!slot || RAY_IS_ERR(slot)) {
                ray_release(result);
                part_err = slot ? slot : ray_error("oom", NULL);
                goto fail_tables;
            }
        }
        result = ray_table_add_col(result, name_id, slot);
        ray_release(slot);
        if (!result || RAY_IS_ERR(result)) goto fail_tables;
    }

    /* Release partition sub-tables (segment vectors survive via retain) */
    for (int64_t p = 0; p < part_count; p++) {
        if (part_tables[p]) ray_release(part_tables[p]);
        ray_free_raw(part_dirs[p]);
    }
    ray_sys_free(part_tables);
    ray_free_raw(part_dirs);
    if (dom) ray_sym_domain_release(dom); /* columns hold their own refs */

    return result;

fail_tables:
    if (trace)
        fprintf(stderr, "parted.get: failed\n");
    for (int64_t p = 0; p < part_count; p++) {
        if (part_tables[p] && !RAY_IS_ERR(part_tables[p]))
            ray_release(part_tables[p]);
    }
    ray_sys_free(part_tables);

fail_dirs:
    for (int64_t p = 0; p < part_count; p++)
        ray_free_raw(part_dirs[p]);
    ray_free_raw(part_dirs);
    if (dom) ray_sym_domain_release(dom);

    return part_err ? part_err : ray_error("io", "parted load \"%s\": no partition of table '%s' could be read", EPATH(db_root), table_name);
}

/* --------------------------------------------------------------------------
 * collect_table_dirs — list the splayed-table subdirectories (those carrying
 * a `.d` schema) of ONE partition directory `pdir`, as a sorted array of
 * malloc'd names.  Caller frees each name and the array.  Returns RAY_OK
 * (count may be 0), RAY_ERR_IO if pdir can't be opened, or RAY_ERR_OOM.
 * An entry that is not a readable table is skipped, unless `strict`, for a
 * caller (an append) that must see every sibling: then only an entry that is
 * not a directory, or a directory with neither a manifest nor a schema (see
 * ray_splay_probe_schema), is skipped; a path that does not fit is
 * RAY_ERR_RANGE, and an entry it cannot classify, or a failed listing, is
 * that error.
 * -------------------------------------------------------------------------- */
static _Atomic bool g_fail_list;   /* test hook: ray_parted_test_fail_list */

void ray_parted_test_fail_list(bool on) { atomic_store(&g_fail_list, on); }

/* strict: is pdir's entry `tdir` a table?  RAY_OK with *has, or the error;
 * RAY_ERR_RANGE when the system refuses the path for its length */
static ray_err_t strict_table_entry(const char* tdir, bool* has) {
    *has = false;
    struct stat st;
    int sr;
    if (pa_fault(RAY_PA_FAULT_NAME_LONG)) { errno = ENAMETOOLONG; sr = -1; }
    else sr = stat(tdir, &st);
    if (sr != 0) {
        int e = errno;
        /* a path the system will not resolve for its length: macOS counts
         * the target of a link in it (/tmp, /var are /private/...) against
         * its 1024-byte limit, so a path that fits here can still be too
         * long there.  Not absent, not an I/O fault: a path that does not
         * fit, as the length checks answer it */
        if (e == ENAMETOOLONG) return RAY_ERR_RANGE;
#ifndef RAY_OS_WINDOWS
        struct stat lst;
        /* removed since it was listed: gone, not unreadable */
        if (e == ENOENT && lstat(tdir, &lst) != 0 && errno == ENOENT) return RAY_OK;
#else
        if (e == ENOENT) return RAY_OK;
#endif
        return RAY_ERR_IO;                     /* e.g. a dangling link */
    }
    if (!S_ISDIR(st.st_mode)) return RAY_OK;  /* a file: not a table */
    return ray_splay_probe_schema(tdir, has);
}

static ray_err_t collect_table_dirs(const char* pdir, char*** out_names,
                                    int64_t* out_count, bool strict) {
    *out_names = NULL;
    *out_count = 0;
    DIR* d = opendir(pdir);
    if (!d) return RAY_ERR_IO;

    char** names = NULL;
    int64_t count = 0, cap = 0;
    ray_err_t oom = RAY_OK;
    struct dirent* ent;
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (strict && ent && atomic_load(&g_fail_list)) { ent = NULL; errno = EIO; }
        if (!ent) {
            if (strict && errno != 0) oom = RAY_ERR_IO;   /* a listing cut short */
            break;
        }
        if (ent->d_name[0] == '.') continue;   /* ".", "..", and the ".sym" dotfile */
        char tdir[1024];
        int dn = snprintf(tdir, sizeof(tdir), "%s/%s", pdir, ent->d_name);
        if (dn < 0 || (size_t)dn >= sizeof(tdir)) {
            if (strict) { oom = RAY_ERR_RANGE; break; }
            continue;
        }
        if (strict) {
            bool has;
            ray_err_t pe = strict_table_entry(tdir, &has);
            if (pe != RAY_OK) { oom = pe; break; }
            if (!has) continue;
        } else if (!ray_splay_has_schema(tdir)) {
            continue; /* not a table */
        }
        if (count >= cap) {
            int64_t ncap = cap == 0 ? 16 : cap * 2;
            char** tmp = (char**)ray_realloc_raw(names, (size_t)ncap * sizeof(char*));
            if (!tmp) { oom = RAY_ERR_OOM; break; }
            names = tmp; cap = ncap;
        }
        size_t len = strlen(ent->d_name);
        char* dup = (char*)ray_alloc_raw(len + 1);
        if (!dup) { oom = RAY_ERR_OOM; break; }
        memcpy(dup, ent->d_name, len + 1);
        names[count++] = dup;
    }
    closedir(d);

    if (oom != RAY_OK) {
        for (int64_t i = 0; i < count; i++) ray_free_raw(names[i]);
        ray_free_raw(names);
        return oom;
    }

    /* Deterministic order. */
    for (int64_t i = 0; i + 1 < count; i++)
        for (int64_t j = i + 1; j < count; j++)
            if (strcmp(names[i], names[j]) > 0) {
                char* t = names[i]; names[i] = names[j]; names[j] = t;
            }

    *out_names = names;
    *out_count = count;
    return RAY_OK;
}

/* Does partition `part` contain splayed table `tname` (i.e. a `.d` schema)? */
static bool partition_has_table(const char* db_root, const char* part,
                                const char* tname) {
    char tdir[1024];
    int n = snprintf(tdir, sizeof(tdir), "%s/%s/%s", db_root, part, tname);
    if (n < 0 || (size_t)n >= sizeof(tdir)) return false;
    return ray_splay_has_schema(tdir);
}

/* Build a 0-row table with the same column names and types as `tmpl`. */
static ray_t* empty_table_like(ray_t* tmpl) {
    int64_t ncols = ray_table_ncols(tmpl);
    ray_t* out = ray_table_new(ncols);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;
        if (!ray_table_col_meta_idx(tmpl, c, &m)) { ray_release(out); return ray_error("type", "empty_table_like: null column"); }
        ray_t* ecol = NULL;
        if (m.type == RAY_LIST) {
            ecol = ray_list_new(0);
        } else if (m.type == RAY_TABLE || m.type == RAY_DICT) {
            int64_t name_id = ray_table_col_name(tmpl, c);
            ray_t* name = ray_sym_str(name_id);
            const char* name_ptr = name ? ray_str_ptr(name) : "?";
            int name_len = name ? (int)ray_str_len(name) : 1;
            const char* type_name = m.type == RAY_TABLE ? "TABLE" : "DICT";
            ray_release(out);
            return ray_error("nyi", "empty_table_like: column '%.*s' has unsupported nested type %s",
                             name_len, name_ptr, type_name);
        } else {
            ecol = ray_vec_new(m.type, 0);
        }
        if (!ecol || RAY_IS_ERR(ecol)) { ray_release(out); return ecol ? ecol : ray_error("oom", NULL); }
        ray_t* nout = ray_table_add_col(out, ray_table_col_name(tmpl, c), ecol);
        ray_release(ecol);
        if (!nout || RAY_IS_ERR(nout)) return nout ? nout : ray_error("oom", NULL);   /* out consumed by add_col (#1864) */
        out = nout;
    }
    return out;
}

/* --------------------------------------------------------------------------
 * ray_parted_tables — list the table names under a parted db root
 *
 * Table names are the splayed-table subdirectories of a partition (those
 * carrying a `.d` schema).  We read them from the LAST (sorted) partition:
 * partition dirs sort ascending (e.g. by date), so the last is the most
 * recent and reflects the current table set — a table added in a later
 * partition would be invisible if we only looked at the first/oldest.
 * Returns a sorted RAY_SYM vector suitable for ray_read_parted, or an error.
 * -------------------------------------------------------------------------- */
ray_t* ray_parted_tables(const char* db_root) {
    if (!db_root || !*db_root) return ray_error("io", "parted tables: no root");

    char** part_dirs = NULL;
    int64_t part_count = 0;
    ray_t* e = collect_part_dirs(db_root, &part_dirs, &part_count, NULL, false);
    if (e) return e;
    if (part_count <= 0) {
        /* Existing-but-empty (or non-parted) root → no tables.  Return an
         * empty SYM vector rather than an error: a freshly-created db root
         * has zero tables, and that's a friendlier answer than failing. */
        ray_free_raw(part_dirs);
        ray_t* empty = ray_vec_new(RAY_SYM, 0);
        return empty ? empty : ray_error("oom", NULL);
    }

    /* Only the last (most recent) partition is needed; release the rest. */
    char pdir[1024];
    int pn = snprintf(pdir, sizeof(pdir), "%s/%s", db_root, part_dirs[part_count - 1]);
    for (int64_t p = 0; p < part_count; p++) ray_free_raw(part_dirs[p]);
    ray_free_raw(part_dirs);
    if (pn < 0 || (size_t)pn >= sizeof(pdir))
        return parted_error("range", db_root, "partition path too long");

    char** names = NULL;
    int64_t count = 0;
    ray_err_t te = collect_table_dirs(pdir, &names, &count, false);
    if (te != RAY_OK)
        return parted_error(ray_err_code_str(te), db_root,
            "cannot read partition %s", pdir + strlen(db_root) + 1);

    ray_t* result = ray_vec_new(RAY_SYM, count);
    if (!result || RAY_IS_ERR(result)) {
        for (int64_t i = 0; i < count; i++) ray_free_raw(names[i]);
        ray_free_raw(names);
        return result ? result : ray_error("oom", NULL);
    }
    result->len = count;
    int64_t* out = (int64_t*)ray_data(result);
    for (int64_t i = 0; i < count; i++) {
        out[i] = ray_sym_intern(names[i], strlen(names[i]));
        ray_free_raw(names[i]);
    }
    ray_free_raw(names);
    return result;
}

/* --------------------------------------------------------------------------
 * ray_parted_fill — fill missing tables across a parted db's partitions.
 *
 * For every table that appears in ANY partition, ensure every partition has
 * it: a partition missing the table gets an EMPTY copy whose schema is taken
 * from the most recent partition that does have it (the same canonical-schema
 * convention ray_parted_tables / ray_read_parted use).  This keeps queries
 * that span partitions from failing on a partition where a table is absent.
 *
 * Returns a sorted RAY_SYM vector of the partition names that were filled
 * (empty vector when nothing needed fixing), or an error.
 * -------------------------------------------------------------------------- */
ray_t* ray_parted_fill(const char* db_root) {
    if (!db_root || !*db_root) return ray_error("io", "parted fill: no root");

    char** part_dirs = NULL;
    int64_t part_count = 0;
    ray_t* e = collect_part_dirs(db_root, &part_dirs, &part_count, NULL, false);
    if (e) return e;
    if (part_count <= 0) {
        /* Empty (or non-parted) root → nothing to fill.  Matches the
         * "empty vector when nothing needed fixing" contract, so a fill on
         * a fresh db root is a friendly no-op rather than an error. */
        ray_free_raw(part_dirs);
        ray_t* empty = ray_vec_new(RAY_SYM, 0);
        return empty ? empty : ray_error("oom", NULL);
    }

    /* Shared root symfile — pass to load/save so SYM columns intern against
     * the one vocabulary.  NULL when the DB is symbol-free (no <root>/.sym). */
    char sym_buf[1024];
    const char* sym_path = NULL;
    int sn = snprintf(sym_buf, sizeof(sym_buf), "%s/.sym", db_root);
    if (sn > 0 && (size_t)sn < sizeof(sym_buf)) {
        struct stat sst;
        if (stat(sym_buf, &sst) == 0) sym_path = sym_buf;
    }

    /* Union of table names across all partitions. */
    char** all = NULL;
    int64_t all_count = 0, all_cap = 0;
    uint8_t* fixed = (uint8_t*)ray_calloc_raw((size_t)((size_t)part_count) * (1));
    ray_err_t err = fixed ? RAY_OK : RAY_ERR_OOM;
    char cause[256] = {0};

    for (int64_t p = 0; p < part_count && err == RAY_OK; p++) {
        char pdir[1024];
        int pn = snprintf(pdir, sizeof(pdir), "%s/%s", db_root, part_dirs[p]);
        if (pn < 0 || (size_t)pn >= sizeof(pdir)) { err = RAY_ERR_RANGE; break; }
        char** names = NULL;
        int64_t cnt = 0;
        ray_err_t te = collect_table_dirs(pdir, &names, &cnt, false);
        if (te != RAY_OK) { err = te; break; }
        for (int64_t i = 0; i < cnt; i++) {
            bool seen = false;
            for (int64_t k = 0; k < all_count; k++)
                if (strcmp(all[k], names[i]) == 0) { seen = true; break; }
            if (seen) { ray_free_raw(names[i]); continue; }
            if (all_count >= all_cap) {
                int64_t nc = all_cap == 0 ? 16 : all_cap * 2;
                char** tmp = (char**)ray_realloc_raw(all, (size_t)nc * sizeof(char*));
                if (!tmp) { err = RAY_ERR_OOM; ray_free_raw(names[i]); continue; }
                all = tmp; all_cap = nc;
            }
            all[all_count++] = names[i];   /* transfer ownership */
        }
        ray_free_raw(names);
    }

    /* For each table: template = last partition with it; fill the rest. */
    for (int64_t t = 0; t < all_count && err == RAY_OK; t++) {
        const char* tname = all[t];
        int64_t templ = -1;
        for (int64_t p = part_count - 1; p >= 0; p--)
            if (partition_has_table(db_root, part_dirs[p], tname)) { templ = p; break; }
        if (templ < 0) continue;            /* unreachable (it's in the union) */

        ray_t* empty_tbl = NULL;            /* built lazily on first miss */
        for (int64_t p = 0; p < part_count && err == RAY_OK; p++) {
            if (partition_has_table(db_root, part_dirs[p], tname)) continue;

            if (!empty_tbl) {
                char tdir[1024];
                int tn = snprintf(tdir, sizeof(tdir), "%s/%s/%s",
                                  db_root, part_dirs[templ], tname);
                if (tn < 0 || (size_t)tn >= sizeof(tdir)) { err = RAY_ERR_RANGE; break; }
                ray_t* full = ray_read_splayed(tdir, sym_path);
                if (!full || RAY_IS_ERR(full)) {
                    err = full ? ray_err_from_obj(full) : RAY_ERR_OOM;
                    const char* detail = ray_err_msg(full);
                    snprintf(cause, sizeof(cause), "table %s (partition %s): %s",
                             tname, part_dirs[templ],
                             detail && *detail ? detail : "template read failed");
                    if (full) ray_error_free(full);
                    break;
                }
                empty_tbl = empty_table_like(full);
                ray_release(full);
                if (!empty_tbl || RAY_IS_ERR(empty_tbl)) {
                    err = empty_tbl ? ray_err_from_obj(empty_tbl) : RAY_ERR_OOM;
                    const char* detail = ray_err_msg(empty_tbl);
                    snprintf(cause, sizeof(cause), "table %s: %s", tname,
                             detail && *detail ? detail : "empty table construction failed");
                    if (empty_tbl) ray_error_free(empty_tbl);
                    empty_tbl = NULL;
                    break;
                }
            }

            char ptdir[1024];
            int ptn = snprintf(ptdir, sizeof(ptdir), "%s/%s/%s",
                               db_root, part_dirs[p], tname);
            if (ptn < 0 || (size_t)ptn >= sizeof(ptdir)) { err = RAY_ERR_RANGE; break; }
            ray_err_t se = ray_splay_save(empty_tbl, ptdir, sym_path);
            if (se != RAY_OK) {
                err = se;
                snprintf(cause, sizeof(cause), "table %s (partition %s): save failed",
                         tname, part_dirs[p]);
                break;
            }
            fixed[p] = 1;
        }
        if (empty_tbl) ray_release(empty_tbl);
    }

    /* Build the sorted SYM result of fixed partition names. */
    ray_t* result = NULL;
    if (err == RAY_OK) {
        int64_t nfixed = 0;
        for (int64_t p = 0; p < part_count; p++) if (fixed[p]) nfixed++;
        result = ray_vec_new(RAY_SYM, nfixed);
        if (!result || RAY_IS_ERR(result)) { err = RAY_ERR_OOM; }
        else {
            result->len = nfixed;
            int64_t* out = (int64_t*)ray_data(result);
            int64_t w = 0;
            for (int64_t p = 0; p < part_count; p++)
                if (fixed[p]) out[w++] = ray_sym_intern(part_dirs[p], strlen(part_dirs[p]));
        }
    }

    for (int64_t i = 0; i < all_count; i++) ray_free_raw(all[i]);
    ray_free_raw(all);
    for (int64_t p = 0; p < part_count; p++) ray_free_raw(part_dirs[p]);
    ray_free_raw(part_dirs);
    ray_free_raw(fixed);

    if (err != RAY_OK) {
        if (result && !RAY_IS_ERR(result)) ray_release(result);
        if (cause[0])
            return parted_error(ray_err_code_str(err), db_root, "fill failed: %s", cause);
        return parted_error(ray_err_code_str(err), db_root, "fill failed");
    }
    return result;
}

/* --------------------------------------------------------------------------
 * ray_parted_append — append rows to one partition of a parted table on disk
 * (#2797).
 *
 * The partition key is spelled as the root's directories spell it, and the
 * root keeps its key type: a date as YYYY.MM.DD, a whole-second timestamp as
 * YYYY.MM.DD.HH.MM.SS, a non-negative integer in decimal, a symbol as its
 * own (digit and dot) text.  The key equals the last partition's (its
 * directory, however that spells the value, grows) or is strictly later (a
 * new partition); an earlier one is refused, as a parted insert refuses it.
 *
 * Everything is checked before anything is written, under the root's
 * `.parted.lock`, which every call holds from its first read of the root to
 * its publication, so two appends to one root never interleave.  Writers
 * that do not take it (.db.splayed.set on a partition, a copy) are not
 * serialized with it.  That includes the table's columns: the first
 * partition's .d defines them, and every other partition (each earlier one
 * by its .d alone, the last as loaded) must have them in that order or a
 * leading run of them, as .db.parted.get mounts them (pa_schema_fits).
 *
 * Publication is one rename or one `.current` switch:
 *   - the last partition, holding the table: .db.splayed.append on it (a new
 *     generation, published by its `.current`);
 *   - a later key: the partition is built in a dot directory of the root
 *     (no reader lists it) — the rows, and an empty copy of every other
 *     table of the last partition, so those still mount — and renamed to its
 *     name without replacing anything;
 *   - the last partition, without the table (the root holds no such table
 *     yet): the table is built in the dot directory and renamed into it.
 * A table the root does not hold yet also gets an empty copy in every
 * earlier partition, each renamed in before the rows are published, so it
 * mounts across the root; they are removed again if the call fails before
 * publication.  A failure after publication (syncing the directory that
 * gained the name) answers with a message that says the rows were
 * published.
 * -------------------------------------------------------------------------- */

static _Atomic unsigned long g_append_stage_seq;
static _Atomic bool g_race_root;   /* test hook: ray_parted_test_race_root */

void ray_parted_test_race_root(bool on) { atomic_store(&g_race_root, on); }
unsigned long ray_parted_test_stage_seq(void) { return atomic_load(&g_append_stage_seq); }

/* Every path an append reads or writes is at most PA_PATH_CAP - 1 bytes, the
 * bound the splay layer's own path buffers have.  The lengths are checked
 * before anything is written (a path that does not fit is refused, not
 * truncated); pa_path composes one and says whether it fit. */
#define PA_PATH_CAP 1024
/* a table or partition name: one directory entry */
#define PA_NAME_MAX 255

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static bool pa_path(char out[PA_PATH_CAP], const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, PA_PATH_CAP, fmt, ap);
    va_end(ap);
    if (n >= 0 && n < PA_PATH_CAP) return true;
    out[0] = '\0';
    return false;
}

/* <root>/<part>/<name> fits */
static bool pa_fits(size_t rl, const char* part, const char* name) {
    return rl + 1 + strlen(part) + 1 + strlen(name) < PA_PATH_CAP;
}

/* the root's key type a partition-key atom asks for (RAY_MC_SYM is 0),
 * 0xff for none */
#define PA_MC_NONE 0xff
static uint8_t pa_key_mc(int8_t t) {
    switch (t) {
    case -RAY_DATE:      return RAY_MC_DATE;
    case -RAY_TIMESTAMP: return RAY_MC_TIMESTAMP;
    case -RAY_I64:       return RAY_MC_I64;
    case -RAY_SYM:       return RAY_MC_SYM;
    default:             return PA_MC_NONE;
    }
}

static const char* pa_mc_name(uint8_t mc) {
    switch (mc) {
    case RAY_MC_DATE:      return "date";
    case RAY_MC_TIMESTAMP: return "timestamp";
    case RAY_MC_I64:       return "i64";
    default:               return "sym";
    }
}

/* The directory name of a partition key, as the loader reads it back. */
static ray_t* pa_key_name(ray_t* key, char* out, size_t cap) {
    int n = -1;
    if (key->type == -RAY_DATE) {
        int y, m, d;
        date_to_ymd(key->i32, &y, &m, &d);
        if (y >= 0 && y <= 9999) n = snprintf(out, cap, "%04d.%02d.%02d", y, m, d);
        if (n < 0 || !is_date_dir(out))
            return ray_error("domain", ".db.parted.append: the date key has no YYYY.MM.DD directory name (years 0000 to 9999)");
    } else if (key->type == -RAY_TIMESTAMP) {
        int64_t ns = key->i64, secs = ns / 1000000000LL;
        if (ns % 1000000000LL != 0)
            return ray_error("domain", ".db.parted.append: a timestamp key names a directory to the second; it has a fraction of a second");
        int64_t days = secs / 86400, tod = secs % 86400;
        if (tod < 0) { tod += 86400; days--; }
        int y, m, d;
        date_to_ymd((int32_t)days, &y, &m, &d);
        if (y >= 0 && y <= 9999)
            n = snprintf(out, cap, "%04d.%02d.%02d.%02d.%02d.%02d", y, m, d,
                         (int)(tod / 3600), (int)(tod / 60 % 60), (int)(tod % 60));
        int64_t back;
        if (n < 0 || !is_ts_dir(out) || !parse_ts_dir(out, &back) || back != ns)
            return ray_error("domain", ".db.parted.append: the timestamp key has no YYYY.MM.DD.HH.MM.SS directory name");
    } else if (key->type == -RAY_I64) {
        if (key->i64 < 0)
            return ray_error("domain", ".db.parted.append: an integer key names a directory of digits; it is negative");
        n = snprintf(out, cap, "%lld", (long long)key->i64);
    } else {
        ray_t* s = ray_sym_str(key->i64);
        size_t len = s ? ray_str_len(s) : 0;
        const char* p = s ? ray_str_ptr(s) : "";
        bool ok = len > 0 && len < cap && len < 256 && p[0] != '.';
        for (size_t i = 0; ok && i < len; i++)
            if (p[i] != '.' && (p[i] < '0' || p[i] > '9')) ok = false;
#ifdef RAY_OS_WINDOWS
        /* Windows drops a trailing dot from a directory name: "5." would be
         * made as "5", and read back as another key (an integer one) */
        if (ok && p[len - 1] == '.')
            return ray_error("domain", ".db.parted.append: a symbol key ending in a dot names another directory on Windows, got '%.*s'",
                             (int)(len < 64 ? len : 64), p);
#endif
        if (!ok)
            return ray_error("domain", ".db.parted.append: a symbol key names a directory of digits and dots, not starting with a dot, got '%.*s'",
                             (int)(len < 64 ? len : 64), p);
        memcpy(out, p, len);
        out[len] = '\0';
        n = (int)len;
    }
    if (n <= 0 || (size_t)n >= cap)
        return ray_error("domain", ".db.parted.append: the key's directory name is too long");
    return NULL;
}

/* key name vs a partition name of the same key type: <0, 0, >0 */
static int pa_name_cmp(uint8_t mc, const char* a, const char* b) {
    if (mc == RAY_MC_DATE) {
        int32_t x = parse_date_dir(a), y = parse_date_dir(b);
        return (x > y) - (x < y);
    }
    if (mc == RAY_MC_TIMESTAMP || mc == RAY_MC_I64) {
        int64_t x = 0, y = 0;
        if (mc == RAY_MC_I64) { parse_int_dir(a, &x); parse_int_dir(b, &y); }
        else { parse_ts_dir(a, &x); parse_ts_dir(b, &y); }
        return (x > y) - (x < y);
    }
    int c = strcmp(a, b);
    return (c > 0) - (c < 0);
}

/* The root's lock, created with the root when there is none: held from the
 * first read of the partitions to the publication.  A failed first append
 * removes a root it made, lock file included; a waiter then holds a lock on
 * a file nobody can find, and takes it again, as ray_splay_write_begin does.
 *
 * Only that is retried: the root or its lock file gone (ENOENT) between the
 * look and the open, or the lock taken on a file the path no longer names.
 * Each is another writer's call ending, not a fault of this one, so a count
 * of them is no bound (many failed first appends can each remove the root a
 * waiter was about to lock); the wait is.  It stops when interrupted
 * (cancel), or once the lock has kept being replaced for PA_LOCK_WAIT_NS
 * after at least PA_LOCK_ATTEMPTS attempts (io, saying so).  Anything else
 * (a root that is not a directory, a stat, mkdir, open, lock or fstat that
 * fails other than with ENOENT) is a genuine error, answered at once.  The
 * lock is the file's: it is never taken over, only taken again on the file
 * the path names. */
#define PA_LOCK_ATTEMPTS 8
#define PA_LOCK_WAIT_NS  (INT64_C(60) * 1000000000)

/* test hooks: ray_parted_test_lock_churn (part.h) */
static _Atomic int64_t g_lock_churn;      /* replacements still to inject */
static _Atomic int64_t g_lock_wait_ns;    /* > 0: the wait in place of PA_LOCK_WAIT_NS */
static _Atomic int64_t g_lock_attempts;   /* attempts the last pa_lock made */

void ray_parted_test_lock_churn(int64_t replacements, int64_t wait_ns) {
    atomic_store(&g_lock_churn, replacements);
    atomic_store(&g_lock_wait_ns, wait_ns);
}
int64_t ray_parted_test_lock_attempts(void) { return atomic_load(&g_lock_attempts); }

static ray_err_t pa_lock(const char* root, ray_fd_t* fd, bool* created, bool* churned) {
    *churned = false;
    char path[1100];
    int n = snprintf(path, sizeof(path), "%s/.parted.lock", root);
    if (n < 0 || (size_t)n >= sizeof(path)) return RAY_ERR_RANGE;
    int64_t wait = atomic_load(&g_lock_wait_ns);
    if (wait <= 0) wait = PA_LOCK_WAIT_NS;
    int64_t t0 = ray_profile_now_ns();
    for (int64_t attempt = 1;; attempt++) {
        atomic_store(&g_lock_attempts, attempt);
        if (attempt > 1) {
            /* the last attempt met a replacement: try again, within bounds */
            if (ray_interrupted()) return RAY_ERR_CANCEL;
            if (attempt > PA_LOCK_ATTEMPTS && ray_profile_now_ns() - t0 >= wait) {
                *churned = true;
                return RAY_ERR_IO;
            }
        }
        struct stat st;
        bool existed = stat(root, &st) == 0;
        if (!existed && errno != ENOENT) return RAY_ERR_IO;
        if (existed && !S_ISDIR(st.st_mode)) return RAY_ERR_IO;
        if (!existed && ray_mkdir_p(root) != RAY_OK) {
            /* made and removed again by another writer meanwhile: a
             * replacement; a root that cannot be made: an error */
            if (errno == ENOENT) continue;
            return RAY_ERR_IO;
        }
        if (!existed && atomic_load(&g_race_root)) {
            /* test hook: another writer commits to the root between our
             * first look at it and the lock */
            char keep[PA_PATH_CAP];
            if (pa_path(keep, "%s/keep", root)) (void)ray_mkdir(keep);
        }
        ray_fd_t f = ray_file_open(path, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
        if (f == RAY_FD_INVALID) {
            int e = errno;
            if (e == ENOENT) continue;       /* the root went since the look */
            if (!existed) (void)rmdir(root); /* one this call made: empty, it goes */
            errno = e;
            return RAY_ERR_IO;
        }
        if (ray_file_lock_ex(f) != RAY_OK && ray_file_trylock_ex(f) != RAY_OK) {
            ray_file_close(f);
            return RAY_ERR_IO;
        }
        if (atomic_load(&g_lock_churn) > 0) {
            /* test hook: a failed first append that held the lock before us
             * removed it (and the root) as it released it */
            atomic_fetch_sub(&g_lock_churn, 1);
            (void)unlink(path);
            (void)rmdir(root);
        }
#ifndef RAY_OS_WINDOWS
        struct stat held, named;
        if (fstat(f, &held) != 0) {
            int e = errno;
            (void)ray_file_unlock(f);
            ray_file_close(f);
            errno = e;
            return RAY_ERR_IO;
        }
        if (stat(path, &named) != 0) {
            int e = errno;
            (void)ray_file_unlock(f);
            ray_file_close(f);
            if (e == ENOENT) continue;       /* removed: lock the one made next */
            errno = e;
            return RAY_ERR_IO;
        }
        if (held.st_ino != named.st_ino || held.st_dev != named.st_dev) {
            (void)ray_file_unlock(f);
            ray_file_close(f);
            continue;                        /* replaced: lock the one named now */
        }
#endif
        *fd = f;
        *created = !existed;
        return RAY_OK;
    }
}

static void pa_unlock(ray_fd_t fd) {
    (void)ray_file_unlock(fd);
    ray_file_close(fd);
}

/* Is the root's .sym there?  Absent only when stat says ENOENT: any other
 * failure is not taken for absence (an append that took it so would read
 * without it, or drop a .sym it did not write), but answered as an error. */
static ray_err_t pa_sym_there(const char* sym_path, bool* there) {
    struct stat st;
    *there = false;
    if (pa_fault(RAY_PA_FAULT_SYM_STAT)) { errno = EIO; return RAY_ERR_IO; }
    if (stat(sym_path, &st) == 0) { *there = true; return RAY_OK; }
    return errno == ENOENT ? RAY_OK : RAY_ERR_IO;
}

/* The longest prefix of root (its first rl bytes, no trailing slash) that is
 * an existing directory, 0 if none: the directories below it are the ones a
 * lock's mkdir creates. */
static size_t pa_existing_prefix(const char* root, size_t rl) {
    for (size_t j = rl; j > 0; j--) {
        if (j != rl && root[j] != '/') continue;
        char p[PA_PATH_CAP];
        if (!pa_path(p, "%.*s", (int)j, root)) continue;
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) return j;
    }
    return 0;
}

/* Sync the entry of each directory made below `from` (the root and its
 * ancestors up to rl), so a durable publication survives a crash with the
 * directories it needs. */
static ray_err_t pa_sync_new_dirs(const char* root, size_t from, size_t rl) {
    for (size_t j = from + 1; j <= rl; j++) {
        if (j != rl && root[j] != '/') continue;
        char p[PA_PATH_CAP];
        if (!pa_path(p, "%.*s", (int)j, root)) return RAY_ERR_RANGE;
        ray_err_t e = ray_file_sync_dir(p);
        if (e != RAY_OK) return e;
    }
    return RAY_OK;
}

/* Removes the root a failed first append made, but only when nothing else is
 * in it, checked under the root's lock (held by the caller).  The lock file
 * and, when this call wrote it (remove_sym), the .sym are this call's; any
 * other entry is another writer's commit that happened after the root was
 * first seen missing, so the root is kept.  Never a recursive removal: the
 * staging directory and the empty copies are removed before this runs.
 * A scan that fails (open, or a readdir cut short) has not shown the root to
 * be empty: everything in it is kept, the .sym and the lock file included. */
static void pa_drop_empty_root(const char* root, const char* sym_path, bool remove_sym) {
    DIR* d = opendir(root);
    if (!d) return;
    bool other = false;
    struct dirent* ent;
    for (;;) {
        errno = 0;
        ent = readdir(d);
        if (ent && pa_fault(RAY_PA_FAULT_DROP_SCAN)) { ent = NULL; errno = EIO; }
        if (!ent) {
            if (errno != 0) other = true;   /* not seen to be empty: kept */
            break;
        }
        const char* n = ent->d_name;
        if (strcmp(n, ".") == 0 || strcmp(n, "..") == 0 || strcmp(n, ".parted.lock") == 0) continue;
        if (remove_sym && strcmp(n, ".sym") == 0) continue;
        other = true;
        break;
    }
    closedir(d);
    if (other) return;
    if (remove_sym) (void)unlink(sym_path);
    char lock[PA_PATH_CAP];
    if (pa_path(lock, "%s/.parted.lock", root)) (void)unlink(lock);
    (void)rmdir(root);   /* empty: removed; anything that arrived since: kept */
}

/* The sync of the directory that gained a published name (ray_file_sync_dir
 * syncs the parent of its argument); the splay test hook fails it too. */
static ray_err_t pa_sync_published(const char* dst) {
    return ray_splay_test_publish_sync_fails() ? RAY_ERR_IO : ray_file_sync_dir(dst);
}

/* `rows` in the order of `tmpl`'s columns, checked against it: the same
 * names, each once, each of the type it has there.  NULL tmpl: the rows'
 * own order, checked for what a mount needs.  Owned table or owned error. */
static ray_t* pa_rows_like(ray_t* rows, ray_t* tmpl, const char* key_col) {
    int64_t rn = ray_table_ncols(rows);
    if (rn <= 0)
        return ray_error("domain", ".db.parted.append: the rows have no columns");
    for (int64_t i = 0; i < rn; i++) {
        ray_col_meta_t m;
        if (!ray_table_col_meta_idx(rows, i, &m) || RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON)
            return ray_error("nyi", ".db.parted.append: the rows are a parted table; append its partitions one at a time");
    }
    for (int64_t i = 0; i < rn; i++) {
        int64_t id = ray_table_col_name(rows, i);
        ray_t* na = ray_sym_str(id);
        if (na && ray_str_len(na) == strlen(key_col) &&
            memcmp(ray_str_ptr(na), key_col, ray_str_len(na)) == 0)
            return ray_error("domain", ".db.parted.append: the rows have a column '%s', the root's virtual key; leave it out",
                             key_col);
        for (int64_t j = i + 1; j < rn; j++)
            if (ray_table_col_name(rows, j) == id)
                return ray_error("domain", ".db.parted.append: the rows name a column twice");
    }
    if (!tmpl) { ray_retain(rows); return rows; }
    int64_t tn = ray_table_ncols(tmpl);
    if (tn != rn)
        return ray_error("domain", ".db.parted.append: the rows have %lld columns, the table %lld",
                         (long long)rn, (long long)tn);
    ray_t* out = ray_table_new(tn);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t c = 0; c < tn; c++) {
        int64_t id = ray_table_col_name(tmpl, c);
        ray_t* na = ray_sym_str(id);
        int nl = na ? (int)ray_str_len(na) : 1;
        const char* np = na ? ray_str_ptr(na) : "?";
        int64_t j = 0;
        while (j < rn && ray_table_col_name(rows, j) != id) j++;
        if (j == rn) {
            ray_release(out);
            return ray_error("domain", ".db.parted.append: the rows have no column '%.*s'", nl, np);
        }
        ray_col_meta_t mt, mr;
        if (!ray_table_col_meta_idx(tmpl, c, &mt) || !ray_table_col_meta_idx(rows, j, &mr) ||
            mt.type != mr.type) {
            ray_release(out);
            return ray_error("type", ".db.parted.append: column '%.*s' is %s in the rows, %s in the table",
                             nl, np, ray_type_name(mr.type), ray_type_name(mt.type));
        }
        ray_t* col = ray_table_col_idx(rows, j);
        if (!col || RAY_IS_ERR(col)) {
            ray_release(out);
            return col ? col : ray_error("io", ".db.parted.append: column '%.*s' of the rows cannot be read", nl, np);
        }
        out = ray_table_add_col(out, id, col);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    }
    return out;
}

/* NAME_MAX belongs to the directory containing the file. Windows limits
 * components in native characters, not bytes. Leave indeterminate limits
 * to the filesystem too, rather than imposing a guessed byte ceiling. */
static long pa_name_limit(const char* dir) {
#if !defined(RAY_OS_WINDOWS) && defined(_PC_NAME_MAX)
    return pathconf(dir, _PC_NAME_MAX);
#else
    (void)dir;
    return -1;
#endif
}

/* splay_feed passes a flat STR pool through, but splay_feed_ranges
 * repacks a slice. Only long strings in the slice need a pool. */
static bool pa_stream_pool(ray_t* col) {
    if (!col->len) return false;
    if (!(col->attrs & RAY_ATTR_SLICE)) return col->str_pool && col->str_pool->len;
    const ray_str_t* cells = ray_data(col);
    for (int64_t i = 0; i < col->len; i++)
        if (!ray_str_is_inline(&cells[i])) return true;
    return false;
}

/* A fresh save writes flat columns. Only a grow streams the old and new
 * segments together, retaining each old column's encoding. Count names
 * actually opened, not every scratch path formatted into a buffer. */
static ray_t* pa_column_names(ray_t* rows, ray_t* old, ray_index_opt_t index, long limit) {
    if (limit < 0) return NULL;
    int64_t nc = ray_table_ncols(rows);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(rows, c));
        if (!na) continue;
        size_t len = ray_str_len(na);
        /* Even the longest suffix fits. Avoid inspecting string data. */
        if (len + sizeof(".stream-.col.codes") - 1 <= (size_t)limit) continue;
        const char* prefix = old ? ".stream-" : "";
        const char* suffix = old ? ".col" : ".tmp";
        ray_t* col = ray_table_slot_idx(rows, c);
        if (!old) {
            if (col && !RAY_IS_ERR(col) && (col->type == RAY_I32 || col->type == RAY_I64) &&
                (col->attrs & RAY_ATTR_HAS_LINK)) suffix = ".link.tmp";
        } else {
            bool encoded = ray_table_get_col_enc_idx(old, c) != NULL;
            if (encoded) suffix = ".col.g2";
            if (col && !RAY_IS_ERR(col) && col->type == RAY_STR) {
                int64_t n = ray_table_nrows(old);
                if (index != RAY_INDEX_OFF && (!encoded || (col->len <= INT64_MAX - n &&
                    ray_col_dict_wanted(RAY_STR, n + col->len))))
                    suffix = ".col.codes";
                else if (!encoded && len + sizeof(".stream-.pool") - 1 > (size_t)limit &&
                         (pa_stream_pool(ray_table_slot_idx(old, c)) || pa_stream_pool(col)))
                    suffix = ".pool";
            }
        }
        size_t need = strlen(prefix) + len + strlen(suffix);
        if (need > (size_t)limit)
            return ray_error("domain", ".db.parted.append: filename %s<column>%s needs %zu bytes "
                             "(filesystem limit %ld bytes); shorten column %.*s",
                             prefix, suffix, need, limit, (int)len, ray_str_ptr(na));
    }
    return NULL;
}

/* Does a partition's column list fit the one partition `p0` gives the
 * table, as .db.parted.get requires: no more columns, and each column the
 * partition has named as p0 names the column at its index (a partition may
 * lack a tail of p0's columns; they mount as nulls).  `first` is p0's .d;
 * a partition's names come from its .d (`sch`) or, for the last partition,
 * from the table loaded from it (`tbl`).  Owned error, or NULL. */
static ray_t* pa_schema_fits(ray_t* first, const char* p0, ray_t* sch, ray_t* tbl,
                             const char* part, const char* tname) {
    int64_t n0 = first->len;
    int64_t n = sch ? sch->len : ray_table_ncols(tbl);
    if (n > n0)
        return ray_error("corrupt", ".db.parted.append: table %s in partition %s has %lld columns, more than the %lld "
                         "of partition %s, the first, which defines the table's columns; nothing was written",
                         EPATH(tname), part, (long long)n, (long long)n0, p0);
    for (int64_t c = 0; c < n; c++) {
        size_t l0 = 0, l = 0;
        const char* a = ray_str_vec_get(first, c, &l0);
        const char* b = NULL;
        if (sch) {
            b = ray_str_vec_get(sch, c, &l);
        } else {
            ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
            if (na) { b = ray_str_ptr(na); l = ray_str_len(na); }
        }
        if (a && b && l0 == l && memcmp(a, b, l) == 0) continue;
        return ray_error("corrupt", ".db.parted.append: column %lld of table %s in partition %s is '%.*s', "
                         "partition %s (the first, which defines the table's columns) has '%.*s' there "
                         "(a renamed or reordered column); nothing was written",
                         (long long)c, EPATH(tname), part, b ? (int)(l > 64 ? 64 : l) : 1, b ? b : "?",
                         p0, a ? (int)(l0 > 64 ? 64 : l0) : 1, a ? a : "?");
    }
    return NULL;
}

/* Write tbl into the fresh directory dir, as a first save writes it. */
static ray_err_t pa_write(ray_t* tbl, const char* dir, const char* sym_path,
                          ray_index_opt_t index, bool durable) {
    return ray_splay_save_layout(tbl, dir, sym_path, RAY_COMPRESS_ABSENT,
                                 RAY_SYMFILE_SHARED, index, durable);
}

/* An empty table shaped like the one in src: RAY_OK with *out owned, or the
 * error reading src (its own code: io, corrupt, ...) or making the copy. */
static ray_err_t pa_empty_of(const char* src, const char* sym_path, ray_t** out) {
    *out = NULL;
    ray_t* full = ray_read_splayed(src, sym_path);
    if (!full || RAY_IS_ERR(full)) {
        ray_err_t e = full ? ray_err_from_obj(full) : RAY_ERR_IO;
        if (full) ray_error_free(full);
        return e;
    }
    ray_t* empty = empty_table_like(full);
    ray_release(full);
    if (!empty || RAY_IS_ERR(empty)) {
        ray_err_t e = empty ? ray_err_from_obj(empty) : RAY_ERR_OOM;
        if (empty) ray_error_free(empty);
        return e;
    }
    *out = empty;
    return RAY_OK;
}

/* An empty table shaped like the one in src, written into dir. */
static ray_err_t pa_write_empty_of(const char* src, const char* dir, const char* sym_path,
                                   ray_index_opt_t index, bool durable) {
    ray_t* empty = NULL;
    ray_err_t e = pa_empty_of(src, sym_path, &empty);
    if (e != RAY_OK) return e;
    e = pa_write(empty, dir, sym_path, index, durable);
    ray_release(empty);
    return e;
}

/* Does a first save of tbl (as pa_write saves it) into <stage><sub>/<name>
 * fit, every file it writes there included: the directory, its /.write.lock
 * and /.d.tmp, and each column's longest file (#2588's limits)?  RAY_OK with
 * *fits, or the error resolving a column. */
static ray_err_t pa_stage_fits(ray_t* tbl, const char* stage, const char* sub,
                               const char* name, bool* fits) {
    *fits = false;
    char dir[PA_PATH_CAP];
    if (!pa_path(dir, "%s%s/%s", stage, sub, name)) return RAY_OK;
    int64_t over = 0;
    ray_err_t e = ray_splay_fresh_path_over(tbl, dir, RAY_COMPRESS_ABSENT, false, &over);
    if (e == RAY_OK) *fits = over <= 0;
    return e;
}

/* Is tbl, published by a rename at <root>/<part>/<name>, readable there:
 * does that directory with the longest name a reader opens in it fit (see
 * ray_splay_read_path_over)?  The table is written under a staging
 * directory, whose length is checked by pa_stage_fits, and renamed: the
 * final name can be the longer one (a long partition key), and a table
 * published where its /.current does not fit is never read again. */
static bool pa_read_fits(ray_t* tbl, const char* root, const char* part, const char* name) {
    char dir[PA_PATH_CAP];
    return pa_path(dir, "%s/%s/%s", root, part, name) && ray_splay_read_path_over(tbl, dir) <= 0;
}

static ray_t* pa_read_too_long(const char* part, const char* name) {
    /* the cause first: a long partition name is cut at the message's end */
    return ray_error("domain", ".db.parted.append: with the files a reader opens in it, longer than %d "
                     "bytes (shorten the root, the key or the table names): table %s in partition %s",
                     PA_PATH_CAP - 1, EPATH(name), part);
}

/* An append's look at table `tname` in partition `part` (see
 * strict_table_entry): RAY_OK with *has, false only where nothing is there,
 * or a directory with neither a manifest nor a schema.  A table that is there
 * but cannot be read (an unreadable or broken manifest or schema) is that
 * error, never "no table": taken for missing, it would turn an unreadable
 * table into the advice to run .db.parted.fill, or into an empty copy
 * written beside it.  Fill keeps its own, yes/no look (partition_has_table).
 * FOLD_CASE (test hook) looks the name up lower-cased, as a case-insensitive
 * filesystem finds it. */
static ray_err_t pa_probe_table(const char* root, const char* part,
                                const char* tname, bool* has) {
    *has = false;
    char tdir[PA_PATH_CAP];
    if (!pa_path(tdir, "%s/%s/%s", root, part, tname)) return RAY_ERR_RANGE;
    if (pa_fault(RAY_PA_FAULT_FOLD_CASE)) {
        size_t off = strlen(tdir) - strlen(tname);
        for (size_t i = off; tdir[i]; i++)
            if (tdir[i] >= 'A' && tdir[i] <= 'Z') tdir[i] = (char)(tdir[i] - 'A' + 'a');
    }
    return strict_table_entry(tdir, has);
}

/* Is `name` an entry of directory `dir` under exactly that spelling?  The
 * listing, not a lookup, says so: a case-insensitive filesystem (macOS and
 * Windows by default, a casefolded Linux directory) finds "trades" for
 * "Trades", and Windows drops a trailing dot or space; where the filesystem
 * tells the names apart the two agree.  RAY_OK with *listed, or the
 * listing's error. */
static ray_err_t pa_entry_listed(const char* dir, const char* name, bool* listed) {
    *listed = false;
    DIR* d = opendir(dir);
    if (!d) return RAY_ERR_IO;
    ray_err_t e = RAY_OK;
    for (;;) {
        errno = 0;
        struct dirent* ent = readdir(d);
        if (!ent) {
            if (errno != 0) e = RAY_ERR_IO;
            break;
        }
        if (strcmp(ent->d_name, name) == 0) { *listed = true; break; }
    }
    closedir(d);
    return e;
}

ray_t* ray_parted_append(const char* db_root, const char* table_name, ray_t* key,
                         ray_t* rows, ray_index_opt_t index, bool durable) {
    if (!db_root || !*db_root || !table_name)
        return ray_error("io", ".db.parted.append: no root or table name");
    if (strchr(table_name, '/') || strchr(table_name, '\\') ||
        strstr(table_name, "..") || table_name[0] == '.' || !table_name[0])
        return ray_error("domain", ".db.parted.append: table name '%s' must be a plain name (no '/', '..' or leading '.')",
                         EPATH(table_name));
#ifdef RAY_OS_WINDOWS
    {
        /* Windows drops a trailing dot or space from a name: the table would
         * be made, and listed, under another name */
        char last = table_name[strlen(table_name) - 1];
        if (last == '.' || last == ' ')
            return ray_error("domain", ".db.parted.append: table name '%s' ends in a dot or space, which Windows drops",
                             EPATH(table_name));
    }
#endif
    uint8_t want = key && !RAY_IS_ERR(key) ? pa_key_mc(key->type) : PA_MC_NONE;
    if (want == PA_MC_NONE || RAY_ATOM_IS_NULL(key))
        return ray_error("type", ".db.parted.append: the partition key must be a non-null date, timestamp, i64 or sym atom, got %s",
                         key ? ray_type_name(key->type) : "null");
    if (!rows || RAY_IS_ERR(rows) || rows->type != RAY_TABLE)
        return ray_error("type", ".db.parted.append: the rows must be a table, got %s",
                         rows ? ray_type_name(rows->type) : "null");
    char name[256];
    ray_t* e = pa_key_name(key, name, sizeof(name));
    if (e) return e;

    /* paths: <root>/.sym, <root>/<partition>/<table> */
    char root[1024];
    size_t rl = strlen(db_root);
    while (rl > 1 && db_root[rl - 1] == '/') rl--;
    if (rl >= sizeof(root)) return ray_error("domain", ".db.parted.append: the root path is too long");
    memcpy(root, db_root, rl);
    root[rl] = '\0';
    /* Lengths first, before the root is locked or made: the table's path in
     * the key's partition (the staged ones are checked when staging). */
    if (strlen(table_name) > PA_NAME_MAX || !pa_fits(rl, name, table_name))
        return ray_error("domain", ".db.parted.append: the path of table %s in partition %s is longer than %d bytes",
                         EPATH(table_name), name, PA_PATH_CAP - 1);
    char sym_path[PA_PATH_CAP];
    if (!pa_path(sym_path, "%s/.sym", root))
        return ray_error("domain", ".db.parted.append: the root path is too long");
    /* ... and read there: unless they grow a table already there, the rows
     * are published as a table at that path, which must take the files a
     * reader opens in it (/.current, /.d, each column).  Checked for every
     * batch: a table already there was written with longer names than these
     * (/.write.lock, each column's .tmp), so it is never refused by this.
     * Checked again with the partition's own spelling once the partitions
     * are read. */
    if (!pa_read_fits(rows, root, name, table_name))
        return pa_read_too_long(name, table_name);

    /* The root's virtual key column is named by the key's type (a date root
     * mounts it as `date`, any other as `part`), the type the root must have:
     * not by what an empty or missing root lists, which reads as a sym root
     * and let a first date append publish rows with their own `date`.  The
     * rows' own shape (columns, no key column, no name twice) is checked
     * here, before the root is locked or made: rows refused for it never
     * create a root that a failed call then removes under other writers. */
    const char* key_col = want == RAY_MC_DATE ? "date" : "part";
    {
        ray_t* own = pa_rows_like(rows, NULL, key_col);
        if (!own || RAY_IS_ERR(own)) return own ? own : ray_error("oom", NULL);
        ray_release(own);
    }

    /* A batch without rows is checked as one with rows (when the root is
     * there to check it against) and writes nothing: no lock, no root. */
    bool empty_rows = ray_table_nrows(rows) == 0;
    ray_fd_t lock = RAY_FD_INVALID;
    bool created = false;      /* the root was missing at the first look: a hint, the lock decides */
    bool sym_before = true;    /* the root's .sym was there under the lock */
    size_t had = rl;           /* the longest ancestor of the root that existed before the lock */
    ray_err_t sym_e = RAY_OK;  /* the look at the .sym under the lock */
    if (!empty_rows) {
        had = pa_existing_prefix(root, rl);
        /* A missing root can only receive a fresh save. Check before
         * pa_lock creates it or any missing parents. */
        if (had < rl) {
            char parent[PA_PATH_CAP];
            if (had) snprintf(parent, sizeof(parent), "%.*s", (int)had, root);
            else strcpy(parent, root[0] == '/' ? "/" : ".");
            e = pa_column_names(rows, NULL, index, pa_name_limit(parent));
            if (e) return e;
        }
        bool churn = false;
        ray_err_t le = pa_lock(root, &lock, &created, &churn);
        if (le != RAY_OK) {
            return ray_error(ray_err_code_str(le), ".db.parted.append \"%s\": cannot lock the root (%s)",
                             EPATH(root), churn ? "its lock kept being replaced by other writers" : ray_err_code_str(le));
        }
        /* a .sym that cannot be stat-ed is not taken for absent: the call
         * fails below, and a cleanup keeps it (sym_before stays true) */
        bool sb = true;
        sym_e = pa_sym_there(sym_path, &sb);
        if (sym_e == RAY_OK) sym_before = sb;
    }

    char** parts = NULL;
    int64_t np = 0;
    uint8_t mc = RAY_MC_SYM;
    bool* has = NULL;
    char** placed = NULL;          /* empty copies renamed into earlier partitions */
    int64_t nplaced = 0;
    char** others = NULL;          /* the other tables of the last partition */
    int64_t nothers = 0;
    ray_t** oempty = NULL;         /* their empty copies, measured before staging */
    ray_t* newempty = NULL;        /* the empty copy of a table new to the root */
    ray_t* tmpl = NULL;
    ray_t* first = NULL;           /* the first partition's .d: the table's columns */
    ray_t* ordered = NULL;
    ray_t* err = NULL;
    bool published = false;
    char stage[PA_PATH_CAP] = {0};
    char path[PA_PATH_CAP], dst[PA_PATH_CAP], tdir[PA_PATH_CAP];
    struct stat st;

    if (sym_e != RAY_OK) {
        err = ray_error(ray_err_code_str(sym_e), ".db.parted.append \"%s\": cannot stat the root's .sym (%s)",
                        EPATH(root), ray_err_code_str(sym_e));
        goto done;
    }
    if (!empty_rows || stat(root, &st) == 0) {
        err = collect_part_dirs(root, &parts, &np, &mc, true);
        if (err) goto done;
    }

    /* The key: of the root's type, a name read back as that type, and not
     * before the last partition. */
    if (np > 0 && mc != want) {
        err = ray_error("type", ".db.parted.append: the root's partition keys are %s, the key is %s",
                        pa_mc_name(mc), ray_type_name(key->type));
        goto done;
    }
    {
        char** all = (char**)ray_alloc_raw((size_t)(np + 1) * sizeof(char*));
        if (!all) { err = ray_error("oom", NULL); goto done; }
        for (int64_t p = 0; p < np; p++) all[p] = parts[p];
        all[np] = name;
        uint8_t after = RAY_MC_SYM;
        int64_t bad = 0;
        ray_err_t ie = infer_mc_type(all, np + 1, &after, &bad);
        ray_free_raw(all);
        if (ie != RAY_OK || after != want) {
            err = ray_error("type", ".db.parted.append: the key's directory name '%s' would read back as a %s key, not %s",
                            name, ie != RAY_OK ? "corrupt" : pa_mc_name(after), pa_mc_name(want));
            goto done;
        }
    }
    int cmp = np > 0 ? pa_name_cmp(mc, name, parts[np - 1]) : 1;
    if (cmp < 0) {
        err = ray_error("domain", ".db.parted.append: partition key %s is before the last partition %s; "
                        "only the last or a later partition may grow", name, parts[np - 1]);
        goto done;
    }
    if (np > 1 && pa_name_cmp(mc, parts[np - 2], parts[np - 1]) == 0) {
        err = ray_error("corrupt", ".db.parted.append: partitions %s and %s are one key",
                        parts[np - 2], parts[np - 1]);
        goto done;
    }
    const char* target = cmp == 0 ? parts[np - 1] : name;   /* the spelling on disk */

    /* A later key is always staged (in the root's dot directory, the table
     * under "/p/"): its staged path is checked here, before any partition
     * is probed for the table.  The sequence number only grows, so a name
     * made with the current one is the shortest the staging can use; the
     * exact check (other tables included) is made when staging. */
    if (cmp > 0) {
        char probe[PA_PATH_CAP];
        bool fits = false;
        ray_err_t fe = RAY_OK;
        if (pa_path(probe, "%s/.parted-append-%lu-%lu", root, (unsigned long)getpid(),
                    (unsigned long)atomic_load(&g_append_stage_seq)))
            fe = pa_stage_fits(rows, probe, "/p", table_name, &fits);   /* rows: ordered's columns */
        if (fe != RAY_OK) {
            err = ray_error(ray_err_code_str(fe), ".db.parted.append: cannot measure the staged path of table %s (%s)",
                            EPATH(table_name), ray_err_code_str(fe));
            goto done;
        }
        if (!fits) {
            err = ray_error("domain", ".db.parted.append: the staged path of table %s, with the files written in it, is longer than %d bytes; shorten the root or the table names",
                            EPATH(table_name), PA_PATH_CAP - 1);
            goto done;
        }
    }

    /* The table: in every partition, or in none (it is new to the root). */
    int64_t nhas = 0;
    for (int64_t p = 0; p < np; p++)
        if (!pa_fits(rl, parts[p], table_name)) {
            err = ray_error("domain", ".db.parted.append: the path of table %s in partition %s is longer than %d bytes",
                            EPATH(table_name), parts[p], PA_PATH_CAP - 1);
            goto done;
        }
    if (np > 0) {
        has = (bool*)ray_calloc_raw((size_t)np * sizeof(bool));
        if (!has) { err = ray_error("oom", NULL); goto done; }
        for (int64_t p = 0; p < np; p++) {
            ray_err_t pe = pa_probe_table(root, parts[p], table_name, &has[p]);
            if (pe == RAY_ERR_RANGE) {
                /* its length fits the checks above, but not what the system
                 * resolves (a link in the root counts its target on macOS):
                 * no table there can be read or written; refused as a path
                 * too long, before anything is written */
                err = ray_error("domain", ".db.parted.append: the path of table %s in partition %s is longer than the system resolves "
                                "(a symbolic link in the root counts its target); shorten the root or the table name",
                                EPATH(table_name), parts[p]);
                goto done;
            }
            if (pe != RAY_OK) {
                err = ray_error(ray_err_code_str(pe), ".db.parted.append: cannot read table %s in partition %s (%s)",
                                EPATH(table_name), parts[p], ray_err_code_str(pe));
                goto done;
            }
            if (has[p]) nhas++;
        }
    }
    if (nhas > 0 && nhas < np) {
        int64_t miss = 0;
        while (has[miss]) miss++;
        err = ray_error("corrupt", ".db.parted.append: partition %s has no table %s, which other partitions have; "
                        ".db.parted.fill adds it", parts[miss], table_name);
        goto done;
    }
    if (nhas > 0) {
        /* The rows go into the last partition's table, or beside empty
         * copies of its other tables: it must be listed under this very
         * name.  Found under another spelling (a case-insensitive or
         * name-normalizing filesystem), the append would grow that table
         * under a name readers do not list, or stage an empty copy of it
         * over the rows; refused, before anything is staged. */
        char ldir[PA_PATH_CAP];
        bool listed = false;
        ray_err_t le = pa_path(ldir, "%s/%s", root, parts[np - 1]) ? RAY_OK : RAY_ERR_RANGE;
        if (le == RAY_OK) le = pa_entry_listed(ldir, table_name, &listed);
        if (le != RAY_OK) {
            err = ray_error(ray_err_code_str(le), ".db.parted.append: cannot list the tables of partition %s (%s)",
                            parts[np - 1], ray_err_code_str(le));
            goto done;
        }
        if (!listed) {
            err = ray_error("domain", ".db.parted.append: partition %s holds table %s under another spelling "
                            "(this filesystem does not tell the names apart); append under the name it is listed as",
                            parts[np - 1], EPATH(table_name));
            goto done;
        }
        /* The last table is loaded below. Check earlier schemas before
         * publication without loading their column data: each .d (of the
         * generation its .current selects) is read once, must be readable,
         * and must fit the first partition's, which defines the table's
         * columns as a mount takes them (pa_schema_fits).  Column types are
         * not compared here: that would read every earlier column file;
         * the last partition's types are checked against the rows. */
        for (int64_t p = 0; p + 1 < np; p++) {
            if (!pa_path(path, "%s/%s/%s", root, parts[p], table_name)) {   /* checked above */
                err = ray_error("domain", ".db.parted.append: a table path is too long");
                goto done;
            }
            ray_t* sch = NULL;
            ray_t* se = ray_splay_check_schema(path, &sch);
            if (!se && !sch) se = ray_error("io", NULL);
            if (!se) {
                if (p == 0) { first = sch; continue; }
                err = pa_schema_fits(first, parts[0], sch, NULL, parts[p], table_name);
                ray_release(sch);
                if (err) goto done;
                continue;
            }
            {
                const char* code = ray_err_code(se);
                const char* detail = ray_err_msg(se);
                char why[256];  /* ray_error reuses the thread's message buffer */
                snprintf(why, sizeof(why), "%s", detail && *detail ? detail : code);
                ray_error_free(se);
                err = ray_error(code, ".db.parted.append: cannot read the schema of table %s in partition %s; "
                                "nothing was written (%s)", EPATH(table_name), parts[p], why);
                goto done;
            }
        }
    }
    bool sym_there = false;
    {
        ray_err_t se = pa_sym_there(sym_path, &sym_there);
        if (se != RAY_OK) {
            err = ray_error(ray_err_code_str(se), ".db.parted.append \"%s\": cannot stat the root's .sym (%s)",
                            EPATH(root), ray_err_code_str(se));
            goto done;
        }
    }
    if (nhas > 0) {
        if (!pa_path(path, "%s/%s/%s", root, parts[np - 1], table_name)) {   /* checked above */
            err = ray_error("domain", ".db.parted.append: a table path is too long");
            goto done;
        }
        tmpl = ray_read_splayed(path, sym_there ? sym_path : NULL);
        if (!tmpl || RAY_IS_ERR(tmpl)) {
            err = tmpl ? tmpl : ray_error("io", NULL);
            tmpl = NULL;
            goto done;
        }
        /* the last partition, as loaded, against the first's .d */
        if (first) {
            err = pa_schema_fits(first, parts[0], NULL, tmpl, parts[np - 1], table_name);
            if (err) goto done;
        }
        /* a column file its active .d does not list (a .d shortened by
         * hand): growing it would drop that column, and a later key would
         * copy the short schema.  The writer checks again under the
         * table's .write.lock; this one names the partition, for either key. */
        {
            char cur[PA_PATH_CAP];
            ray_err_t re = ray_splay_resolve_dir(path, cur, sizeof(cur));
            if (re != RAY_OK) {
                err = ray_error(ray_err_code_str(re), ".db.parted.append: cannot resolve table %s in partition %s (%s)",
                                EPATH(table_name), parts[np - 1], ray_err_code_str(re));
                goto done;
            }
            char what[128];
            snprintf(what, sizeof what, ".db.parted.append: table %.40s in partition %.40s",
                     table_name, parts[np - 1]);
            err = ray_splay_check_unlisted(tmpl, cur, what);
            if (err) goto done;
        }
    }
    ordered = pa_rows_like(rows, tmpl, key_col);   /* np > 0: mc == want */
    if (!ordered || RAY_IS_ERR(ordered)) {
        err = ordered ? ordered : ray_error("oom", NULL);
        ordered = NULL;
        goto done;
    }
    if (empty_rows) goto done;     /* checked; nothing to write */

    /* The last partition holding the table: a new generation of it. */
    if (cmp == 0 && nhas > 0) {
        if (!pa_path(path, "%s/%s/%s", root, target, table_name)) {   /* checked above */
            err = ray_error("domain", ".db.parted.append: a table path is too long");
            goto done;
        }
        char gens[PA_PATH_CAP];
        long limit = pa_path(gens, "%s/.generations", path) ? pa_name_limit(gens) : -1;
        if (limit < 0) limit = pa_name_limit(path);
        err = pa_column_names(ordered, tmpl, index, limit);
        if (err) goto done;
        err = ray_splay_append_ex(ordered, path, sym_path, false, index, durable, &published);
        if (err && published) {
            ray_error_free(err);
            err = ray_error("io", ".db.parted.append: the rows were published to partition %s, "
                            "but making the publication durable failed; reopen the table "
                            "before appending them again", target);
        }
        goto done;
    }

    /* A new partition also gets an empty copy of every other table of the
     * last partition: their names, read before anything is staged. */
    if (cmp > 0 && np > 0) {
        char ldir[PA_PATH_CAP];
        ray_err_t ce = pa_path(ldir, "%s/%s", root, parts[np - 1]) ? RAY_OK : RAY_ERR_RANGE;
        if (ce == RAY_OK) ce = collect_table_dirs(ldir, &others, &nothers, true);
        if (ce == RAY_ERR_RANGE) {
            /* a table of the last partition whose path does not fit (here,
             * or as the system resolves it): it cannot be copied */
            err = ray_error("domain", ".db.parted.append: a table path in partition %s is longer than the system resolves; "
                            "shorten the root or the table names", parts[np - 1]);
            goto done;
        }
        if (ce != RAY_OK) {
            err = ray_error(ray_err_code_str(ce), ".db.parted.append: cannot list the tables of partition %s (%s)",
                            parts[np - 1], ray_err_code_str(ce));
            goto done;
        }
    }
    /* Every source path fits, and (below, once the staging directory is
     * named) every staged one, with the files a save writes in it: checked
     * before anything is staged, so a name too long writes nothing.  The
     * empty copies to be written are made here to be measured: one of a
     * table new to the root, and one of each other table of the last
     * partition (a table that cannot be read is its error, io or corrupt,
     * before anything is staged; it is read again when copied). */
    for (int64_t i = 0; i < nothers; i++) {
        if (strcmp(others[i], table_name) == 0) continue;
        if (!pa_fits(rl, parts[np - 1], others[i]) || strlen(others[i]) > PA_NAME_MAX) {
            err = ray_error("domain", ".db.parted.append: the path of table %s in partition %s is longer than %d bytes",
                            EPATH(others[i]), parts[np - 1], PA_PATH_CAP - 1);
            goto done;
        }
    }
    if (nothers > 0) {
        oempty = (ray_t**)ray_calloc_raw((size_t)nothers * sizeof(ray_t*));
        if (!oempty) { err = ray_error("oom", NULL); goto done; }
        for (int64_t i = 0; i < nothers; i++) {
            if (strcmp(others[i], table_name) == 0) continue;
            char src[PA_PATH_CAP];
            ray_err_t oe = pa_path(src, "%s/%s/%s", root, parts[np - 1], others[i])
                               ? pa_empty_of(src, sym_there ? sym_path : NULL, &oempty[i])
                               : RAY_ERR_RANGE;
            if (oe != RAY_OK) {
                err = ray_error(ray_err_code_str(oe), ".db.parted.append: cannot read table %s in partition %s (%s)",
                                EPATH(others[i]), parts[np - 1], ray_err_code_str(oe));
                goto done;
            }
        }
    }
    /* the last empty copy of a table new to the root goes to "/e<index>",
     * the longest such name: index np - 1, or np - 2 when the rows go to
     * the last partition (it gets no empty copy) */
    int64_t elast = cmp > 0 ? np - 1 : np - 2;
    char esub[32] = {0};
    if (nhas == 0 && elast >= 0) {
        newempty = empty_table_like(ordered);
        if (!newempty || RAY_IS_ERR(newempty)) {
            err = newempty ? newempty : ray_error("oom", NULL);
            newempty = NULL;
            goto done;
        }
        snprintf(esub, sizeof(esub), "/e%lld", (long long)elast);
    }

    /* Every table this call publishes by a rename is read at its final
     * path: the rows, a new partition's empty copies of the other tables,
     * and the empty copies of a table new to the root in the earlier
     * partitions.  Each such path, with the files a reader opens in it, is
     * checked here, before anything is staged or renamed. */
    if (!pa_read_fits(ordered, root, target, table_name)) {
        err = pa_read_too_long(target, table_name);
        goto done;
    }
    for (int64_t i = 0; cmp > 0 && i < nothers; i++)
        if (oempty[i] && !pa_read_fits(oempty[i], root, name, others[i])) {
            err = pa_read_too_long(name, others[i]);
            goto done;
        }
    for (int64_t p = 0; newempty && p < np; p++) {
        if (cmp == 0 && p == np - 1) break;      /* the rows go there */
        if (!pa_read_fits(newempty, root, parts[p], table_name)) {
            err = pa_read_too_long(parts[p], table_name);
            goto done;
        }
    }

    long limit = pa_name_limit(root);
    err = pa_column_names(ordered, NULL, index, limit);
    for (int64_t i = 0; !err && i < nothers; i++)
        if (oempty[i]) err = pa_column_names(oempty[i], NULL, index, limit);
    if (!err && newempty) err = pa_column_names(newempty, NULL, index, limit);
    if (err) goto done;

    /* Everything else is built in a dot directory of the root, which no
     * reader lists, and renamed into place. */
    for (;;) {
        unsigned long seq = atomic_fetch_add(&g_append_stage_seq, 1);
        bool fits = pa_path(stage, "%s/.parted-append-%lu-%lu", root, (unsigned long)getpid(), seq);
        ray_err_t fe = RAY_OK;
        if (fits) fe = pa_stage_fits(ordered, stage, cmp > 0 ? "/p" : "/t", table_name, &fits);
        for (int64_t i = 0; fe == RAY_OK && fits && i < nothers; i++)
            if (oempty[i]) fe = pa_stage_fits(oempty[i], stage, "/p", others[i], &fits);
        if (fe == RAY_OK && fits && newempty)
            fe = pa_stage_fits(newempty, stage, esub, table_name, &fits);
        if (fe != RAY_OK || !fits) {
            stage[0] = '\0';               /* not made */
            err = fe != RAY_OK
                ? ray_error(ray_err_code_str(fe), ".db.parted.append: cannot measure the staged path of table %s (%s)",
                            EPATH(table_name), ray_err_code_str(fe))
                : ray_error("domain", ".db.parted.append: the staged path of table %s, with the files written in it, is longer than %d bytes; shorten the root or the table names",
                            EPATH(table_name), PA_PATH_CAP - 1);
            goto done;
        }
#ifdef RAY_OS_WINDOWS
        if (CreateDirectoryA(stage, NULL)) break;
        if (GetLastError() != ERROR_ALREADY_EXISTS)
#else
        if (mkdir(stage, 0755) == 0) break;
        if (errno != EEXIST)
#endif
        {
            stage[0] = '\0';
            err = ray_error("io", ".db.parted.append \"%s\": cannot make a staging directory", EPATH(root));
            goto done;
        }
    }

    /* A table new to the root: an empty copy in every partition before the
     * one the rows go to, so it mounts across the root. */
    if (newempty) {
        ray_t* empty = newempty;
        placed = (char**)ray_calloc_raw((size_t)np * sizeof(char*));
        if (!placed) { err = ray_error("oom", NULL); goto done; }
        for (int64_t p = 0; p < np && !err; p++) {
            if (cmp == 0 && p == np - 1) break;      /* the rows go there */
            ray_err_t we = pa_path(path, "%s/e%lld", stage, (long long)p) &&
                           pa_path(dst, "%s/%s/%s", root, parts[p], table_name) &&
                           pa_path(tdir, "%s/%s", path, table_name) ? RAY_OK : RAY_ERR_RANGE;
            if (we == RAY_OK) we = pa_write(empty, tdir, sym_path, index, durable);
            if (we == RAY_OK) we = ray_file_rename_new(tdir, dst);
            if (we == RAY_OK) {
                size_t dl = strlen(dst);
                placed[nplaced] = (char*)ray_alloc_raw(dl + 1);
                if (placed[nplaced]) {
                    memcpy(placed[nplaced], dst, dl + 1);
                    nplaced++;
                    if (durable) we = ray_file_sync_dir(dst);
                } else {
                    ray_splay_remove_tree(dst);   /* not tracked: not kept */
                    we = RAY_ERR_OOM;
                }
            }
            if (we != RAY_OK)
                err = ray_error(ray_err_code_str(we), ".db.parted.append: cannot add an empty %s to partition %s (%s)",
                                table_name, parts[p], ray_err_code_str(we));
        }
        if (err) goto done;
    }

    if (cmp == 0) {
        /* the last partition, which has no such table yet */
        ray_err_t we = pa_path(tdir, "%s/t/%s", stage, table_name) &&
                       pa_path(dst, "%s/%s/%s", root, target, table_name) ? RAY_OK : RAY_ERR_RANGE;
        if (we == RAY_OK) we = pa_write(ordered, tdir, sym_path, index, durable);
        if (we == RAY_OK) we = ray_file_rename_new(tdir, dst);
        if (we == RAY_OK) {
            published = true;
            if (durable) we = pa_sync_published(dst);
        }
        if (we != RAY_OK)
            err = ray_error(ray_err_code_str(we), published
                ? ".db.parted.append: the rows were published to partition %s, but making the publication durable failed (%s); reopen the table before appending them again"
                : ".db.parted.append: cannot write partition %s (%s)", target, ray_err_code_str(we));
        goto done;
    }

    /* A new partition: the rows, and an empty copy of every other table of
     * the last partition, then one rename publishes it. */
    {
        ray_err_t we = pa_path(path, "%s/p", stage) &&
                       pa_path(tdir, "%s/%s", path, table_name) &&
                       pa_path(dst, "%s/%s", root, name) ? RAY_OK : RAY_ERR_RANGE;
        if (we == RAY_OK) we = pa_write(ordered, tdir, sym_path, index, durable);
        if (we == RAY_OK) {
            for (int64_t i = 0; we == RAY_OK && i < nothers; i++) {
                if (strcmp(others[i], table_name) == 0) continue;
                char src[PA_PATH_CAP], odir[PA_PATH_CAP];
                if (!pa_path(src, "%s/%s/%s", root, parts[np - 1], others[i]) ||
                    !pa_path(odir, "%s/%s", path, others[i])) {
                    we = RAY_ERR_RANGE;
                    break;
                }
                bool sy = false;
                we = pa_sym_there(sym_path, &sy);
                if (we == RAY_OK)
                    we = pa_write_empty_of(src, odir, sy ? sym_path : NULL, index, durable);
            }
        }
        /* the staged partition's own entries, then the rename */
        if (we == RAY_OK && (durable || pa_fault(RAY_PA_FAULT_STAGE_SYNC)))
            we = pa_fault(RAY_PA_FAULT_STAGE_SYNC) ? RAY_ERR_IO : ray_file_sync_dir(tdir);
        if (we == RAY_OK) we = ray_file_rename_new(path, dst);
        if (we == RAY_OK) {
            published = true;
            if (durable) we = pa_sync_published(dst);
        }
        if (we != RAY_OK)
            err = ray_error(ray_err_code_str(we), published
                ? ".db.parted.append: the rows were published to partition %s, but making the publication durable failed (%s); reopen the table before appending them again"
                : ".db.parted.append: cannot write partition %s (%s)", name, ray_err_code_str(we));
    }

done:
    if (stage[0]) ray_splay_remove_tree(stage);
    if (err && !published) {
        /* nothing published: the empty copies of a table the root did not
         * hold go again; a root this call made goes only if it is still
         * empty under the lock (see pa_drop_empty_root) */
        for (int64_t i = 0; i < nplaced; i++) ray_splay_remove_tree(placed[i]);
        if (created && lock != RAY_FD_INVALID) pa_drop_empty_root(root, sym_path, !sym_before);
    }
    if (durable && published && had < rl) {
        /* the directories this call made above the root, and the root: their
         * entries are synced after the publication, which is what they are for */
        ray_err_t se = pa_sync_new_dirs(root, had, rl);
        if (se != RAY_OK && !err)
            err = ray_error(ray_err_code_str(se), ".db.parted.append: the rows were published, "
                            "but making the new directories of root \"%s\" durable failed (%s); "
                            "reopen the table before appending them again", EPATH(root), ray_err_code_str(se));
    }
    for (int64_t i = 0; i < nplaced; i++) ray_free_raw(placed[i]);
    ray_free_raw(placed);
    for (int64_t i = 0; oempty && i < nothers; i++)
        if (oempty[i]) ray_release(oempty[i]);
    ray_free_raw(oempty);
    if (newempty) ray_release(newempty);
    for (int64_t i = 0; i < nothers; i++) ray_free_raw(others[i]);
    ray_free_raw(others);
    ray_free_raw(has);
    for (int64_t p = 0; p < np; p++) ray_free_raw(parts[p]);
    ray_free_raw(parts);
    if (tmpl) ray_release(tmpl);
    if (first) ray_release(first);
    if (ordered) ray_release(ordered);
    if (lock != RAY_FD_INVALID) pa_unlock(lock);
    return err;
}
