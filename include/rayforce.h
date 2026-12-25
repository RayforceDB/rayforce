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

#ifndef RAY_H
#define RAY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===== Ownership conventions =====
 *
 * Values are reference-counted ray_t blocks.  Unless the comment on a
 * function says otherwise:
 *   - A ray_t* argument is borrowed: the function neither keeps nor releases
 *     the caller's reference.  A function that stores it (a list item, a
 *     table column, an env binding) takes a reference of its own, so the
 *     caller still releases its own.  "consumes" marks an argument whose
 *     reference the function takes: the caller does not use or release it
 *     afterwards.  The growing writes take theirs on success only (see the
 *     Vector API).
 *   - A ray_t* result is owned: the caller holds one reference and ends it
 *     with ray_release.  "borrowed" marks a result that points into a value
 *     the caller already holds, or into process state: it is not released,
 *     it is valid while what it points into lives and is not changed, and
 *     ray_retain keeps it longer.  Each such comment says what it points into.
 *   - An error result (RAY_IS_ERR) is owned too, but is freed with
 *     ray_error_free: ray_release is a no-op on errors.  RAY_OOM_OBJ, the
 *     error made when there is no memory for one, needs no freeing, and
 *     ray_error_free ignores it.  Given an error where they expect a value,
 *     the writes and the functions that answer an owned value built from
 *     their argument (ray_vec_slice, ray_vec_concat, the inserts,
 *     ray_table_add_col, ray_dict_new, ray_dict_upsert, ray_dict_remove)
 *     answer that same error, not a copy: free it once.  The getters
 *     (ray_vec_get, ray_list_get, ray_table_col, ray_table_get_col,
 *     ray_table_schema, ray_dict_keys, ray_dict_vals, ray_dict_get) answer
 *     NULL.  Functions marked otherwise (ray_table_validate_rectangular,
 *     ray_fmt, ray_ser, the IPC sends) treat it as their comment says.  In
 *     every case the caller still frees its own error once.
 *   - A const char* result points into the value it was read from (valid
 *     while that lives and is unchanged), or into static or thread-local
 *     storage, as each comment says.  It is never freed, and it is not
 *     NUL-terminated unless the comment says so.
 *   - A const char* or byte argument is read during the call, or copied,
 *     unless the comment says it is kept.
 * Functions that take and return no ray_t* and no pointer to keep say
 * nothing. */

/* ===== Semantic Versioning ===== */

/* The real version is injected at build time via -D from the git tag (the
 * single source of truth — see the Makefile and RELEASE.md). These are only
 * fallbacks: 0.0.0 marks an untagged/dev build, and they give downstream code
 * that includes this header without our -D flags a defined value. They are
 * #ifndef-guarded so the injected -D wins without a -Wmacro-redefined error
 * under -Werror. Do NOT hand-edit these to cut a release — tag instead. */
#ifndef RAY_VERSION_MAJOR
#define RAY_VERSION_MAJOR 0
#endif
#ifndef RAY_VERSION_MINOR
#define RAY_VERSION_MINOR 0
#endif
#ifndef RAY_VERSION_PATCH
#define RAY_VERSION_PATCH 0
#endif

/* Packed version number: 0xMMmmpp (MM=major, mm=minor, pp=patch) */
#define RAY_VERSION_NUMBER \
    ((RAY_VERSION_MAJOR * 10000) + (RAY_VERSION_MINOR * 100) + RAY_VERSION_PATCH)

/* Compile-time version check: true if lib version >= (major, minor, patch) */
#define RAY_VERSION_AT_LEAST(major, minor, patch) \
    (RAY_VERSION_NUMBER >= ((major) * 10000 + (minor) * 100 + (patch)))

/* Runtime version query */
int  ray_version_major(void);
int  ray_version_minor(void);
int  ray_version_patch(void);
const char* ray_version_string(void);   /* static, NUL-terminated */
/* The commit this library was built from, as its build saw it ("unknown"
 * outside a git checkout).  A compile-time constant: safe to call before
 * any runtime exists.  Static, NUL-terminated. */
const char* ray_git_commit(void);

/* ===== Type Constants ===== */

#define RAY_LIST       0
#define RAY_BOOL       1
#define RAY_U8         2
#define RAY_I16        3
#define RAY_I32        4
#define RAY_I64        5
#define RAY_F32        6
#define RAY_F64        7
#define RAY_DATE       8
#define RAY_TIME       9
#define RAY_TIMESTAMP 10
#define RAY_GUID      11
/* Unified dictionary-encoded string column (adaptive width) */
#define RAY_SYM       12
/* Variable-length string column (inline + pool) */
#define RAY_STR       13
/* Signed nanosecond duration; 14/15 belong to internal selection/encoded columns. */
#define RAY_TIMESPAN  16

/* Compound types */
#define RAY_INDEX     97   /* Accelerator index attached to a vector (see ops/idxop.h) */
#define RAY_TABLE     98
#define RAY_DICT      99

/* Function types (Rayforce-compatible) */
#define RAY_LAMBDA    100   /* User-defined function (compiled body + env) */
#define RAY_UNARY     101   /* Unary builtin: ray_t* (*)(ray_t*) */
#define RAY_BINARY    102   /* Binary builtin: ray_t* (*)(ray_t*, ray_t*) */
#define RAY_VARY      103   /* Variadic builtin: ray_t* (*)(ray_t**, int64_t) */
#define RAY_ERROR     127   /* Error object: code in sdata, its own message in data[] */
#define RAY_NULL      126   /* Null / void — singleton static object */

/* ===== Error Handling ===== */

typedef enum {
    RAY_OK = 0,
    RAY_ERR_OOM,
    RAY_ERR_TYPE,
    RAY_ERR_RANGE,
    RAY_ERR_LENGTH,
    RAY_ERR_RANK,
    RAY_ERR_DOMAIN,
    RAY_ERR_NYI,
    RAY_ERR_IO,
    RAY_ERR_SCHEMA,
    RAY_ERR_CORRUPT,
    RAY_ERR_CANCEL,
    RAY_ERR_PARSE,
    RAY_ERR_NAME,
    RAY_ERR_LIMIT,
    RAY_ERR_RESERVED,
    RAY_ERR_VERSION,
    RAY_ERR_FPENV,                /* unsupported floating-point controls */
    RAY_ERR_ACCESS                /* refused in restricted mode */
} ray_err_t;

#define RAY_IS_ERR(p)    ((p) != NULL && (uintptr_t)(p) > 31 && ((ray_t*)(p))->type == RAY_ERROR)

/* ===== Core Type: ray_t (32-byte block/object header) ===== */

/* Symbol-resolution domain (src/table/domain.h): every RAY_SYM vector
 * carries a non-NULL pointer to one — either the immortal runtime
 * singleton (global intern table) or a refcounted mmapped symfile. */
struct ray_sym_domain_s;

/* One file mapping shared by more than one block (src/mem/heap.h): a mapped
 * string column and its pool live in the same region, so neither can end it
 * alone.  Held by the pool at aux[8..15] under mmod 3. */
struct ray_file_map_s;

typedef union ray_t {
    /* Allocated: object header */
    struct {
        /* Bytes 0-15: slice / str_pool / index / link arm.  Null state is
         * sentinel-encoded in the payload (see src/vec/vec.c); this 16-byte
         * slot carries no bitmap bits.  `aux` is the raw-byte view used by
         * atoms (aux[0]&1 typed-null bit), envs (builtin name @ aux[2..15]),
         * functions (DAG opcode @ aux[0..1]), str-pools (dead-bytes @
         * aux[0..3]), tables/dicts/lists (zero-init), and the on-disk col
         * header. */
        union {
            uint8_t  aux[16];
            struct { union ray_t* slice_parent;  int64_t slice_offset; };
            struct { uint8_t _aux_str_lo[8];     union ray_t* str_pool; };
            /* RAY_SYM (vectors): bytes 8-15 hold the symbol-domain
             * pointer (see src/table/domain.h) — every non-slice SYM vec
             * carries a non-NULL domain; runtime-created vecs point at
             * the immortal singleton wrapping the global intern table.
             * Layout audit (updated 2026-07): bytes 8-15 hold the domain;
             * bytes 0-7 are free for a SYM vec to carry an index —
             *   - str_pool uses 8-15 but only for RAY_STR;
             *   - HAS_INDEX CAN be set on a SYM vec (as of the SYM hash
             *     index): the index pointer occupies bytes 0-7 while
             *     sym_domain stays at bytes 8-15.  attach_finalize
             *     (ops/idxop.c) preserves _idx_pad (8-15) for RAY_SYM,
             *     exactly as it does for RAY_STR's str_pool.  That guard is
             *     the MANDATORY backstop — do NOT restore the _idx_pad
             *     clearing for SYM or it nulls the domain pointer;
             *   - HAS_LINK's link_target (8-15) is RAY_I32/RAY_I64 only;
             *   - slices use both 0-7 and 8-15, but slice headers do not
             *     store a domain — ray_sym_vec_domain follows
             *     slice_parent, mirroring ray_data_fn's slice walk.
             * The pointer is runtime-only state: serde strips aux, and
             * col_save zeroes the SYM header aux slot on disk. */
            struct { uint8_t _aux_sym_lo[8];     struct ray_sym_domain_s* sym_domain; };
            /* RAY_ATTR_HAS_INDEX (vectors): ray_t* of type RAY_INDEX
             * carrying the accelerator payload and the saved aux
             * bytes.  _idx_pad (8-15) is NULL for numeric columns, but
             * holds str_pool for RAY_STR and sym_domain for RAY_SYM
             * (attach_finalize preserves it there).  See ops/idxop.h. */
            struct { union ray_t* index;         union ray_t* _idx_pad; };
            /* RAY_ATTR_HAS_LINK (vectors, RAY_I32/RAY_I64 only): bytes
             * 8-15 hold an int64 sym ID naming the target table.
             * link_lo[8] aliases bytes 0-7.  See ops/linkop.h. */
            struct { uint8_t link_lo[8];         int64_t link_target; };
            /* mmod 3 (string pools only): the shared mapping this block
             * lives in.  Typed rather than reached by offset, so it moves
             * with the union if the layout is ever reshuffled. */
            struct { uint8_t _aux_map_lo[8];     struct ray_file_map_s* file_map; };
            /* RAY_ERROR: the length of the error's own message, which is
             * stored NUL-terminated in data[] right after the header; 0 is
             * no message (the block then has no data).  Read it with
             * ray_err_msg.  Bytes 8-15: the frames that travel with the
             * error over IPC (ray_err_trace), owned, NULL for a local
             * error. */
            struct { uint16_t err_msg_len;       uint8_t _err_aux[6];
                     union ray_t* err_trace; };
        };
        /* Bytes 16-31: metadata + value */
        /* Where this block's memory came from, and who ends it:
         *   0  heap — the buddy allocator owns it
         *   1  file-mmap — this block's own free munmaps the region, whose
         *      size it derives from its type and length
         *   2  borrowed — somebody else owns the memory and ends it on its
         *      own schedule; free does nothing at all
         *   3  file-mmap, shared — the region is described by a heap-side
         *      ray_file_map_t held in aux[8..15] and ends when the last
         *      block referencing it is freed.  A string column and its pool
         *      live in one mapping, and a selection may keep the pool after
         *      the column is gone, so the pool carries this and the column
         *      merely holds a reference to it. */
        uint8_t  mmod;
        uint8_t  order;      /* block order (block size = 2^order) */
        int8_t   type;       /* negative=atom, positive=vector, 0=LIST */
        uint8_t  attrs;      /* attribute flags */
        uint32_t rc;         /* reference count (0=free) */
        union {
            uint8_t  b8;     /* BOOL atom */
            uint8_t  u8;     /* U8 atom */
            int16_t  i16;    /* I16 atom */
            int32_t  i32;    /* I32 atom */
            uint32_t u32;
            int64_t  i64;    /* I64/SYMBOL/DATE/TIME/TIMESTAMP atom */
            double   f64;    /* F64 atom */
            union ray_t* obj; /* pointer to child (long strings, GUID) */
            struct { uint8_t slen; char sdata[7]; }; /* SSO string (<=7 bytes) */
            int64_t  len;    /* vector element count */
        };
        uint8_t  data[];     /* element data (flexible array member) */
    };
    /* Free: buddy allocator block (fl_prev/fl_next overlay bytes 0-15) */
    struct {
        union ray_t* fl_prev;
        union ray_t* fl_next;
    };
} ray_t;

/* Global null singleton — always valid, retain/release are no-ops (ARENA flag) */
extern ray_t __ray_null;
#define RAY_NULL_OBJ  (&__ray_null)
#define RAY_IS_NULL(p) ((p) == RAY_NULL_OBJ)
/* A value position (an eval'd / builtin-returned ray_t*) is never a bare C NULL —
 * value-null is always RAY_NULL_OBJ. Assert that invariant in debug/ASan builds;
 * compile to nothing in release. Placed BEFORE any null test that may deref,
 * because RAY_ATOM_IS_NULL/ray_atom_is_null_fn deref x->type on non-singleton input. */
/* Kept live in the hardened cloud tier too (not just DEBUG): the check is a
 * single pointer compare, and a stray C NULL in a value position is exactly
 * the class of corruption that must fail fast — routed through the crash
 * handler's SIGABRT backtrace — rather than segfault deep in a kernel. */
#if defined(DEBUG) || defined(RAY_HARDENED)
#define RAY_ASSERT_VALUE(x) assert((x) != NULL && "value-null must be RAY_NULL_OBJ, not C NULL")
#else
#define RAY_ASSERT_VALUE(x) ((void)0)
#endif

/* Global last-resort OOM error sentinel — returned by ray_error when its
 * own ray_alloc fails (deep OOM, e.g. heap can't even satisfy the 32-byte
 * error header).  ARENA-flagged like RAY_NULL_OBJ so retain/release are
 * no-ops; slen=3 / sdata="oom" so RAY_IS_ERR() and ray_err_code() both
 * work without touching the heap.  Carries no per-VM message — we have
 * no heap to format one into.  Without this fallback, hard OOM would
 * silently bypass every `if (RAY_IS_ERR(x)) return x;` guard upstream. */
extern ray_t __ray_oom;
#define RAY_OOM_OBJ   (&__ray_oom)

/* Error object creation (defined in core/runtime.c).  The error owns its
 * message: the formatted text (at most 255 bytes) is copied into the
 * object's own block, so it lives and is freed with the error, on whichever
 * thread frees it.  With fmt == NULL the error has no message, except that
 * "fpenv" supplies a default explanatory one.  The message is also left as
 * the thread's last message (ray_error_msg). */
ray_t* ray_error(const char* code, const char* fmt, ...);   /* owned error */
const char* ray_err_code_str(ray_err_t e);   /* static, NUL-terminated */
ray_err_t ray_err_from_obj(ray_t* err);      /* borrows err */
/* The error's code, NUL-terminated, or NULL when `err` is not an error.
 * Borrows err.  The text is static: one copy per distinct code, never freed
 * and valid for the life of the process, after the error is freed and on
 * any thread; two answers can be held at once, and equal codes answer the
 * same pointer.  There is no limit on the number of codes (a peer can send
 * any over IPC; each costs 32 to 64 bytes, kept); only when no memory is
 * left to keep a new code does it answer the static "error". */
const char* ray_err_code(ray_t* err);
/* The message `err` was raised with, NUL-terminated, owned by `err` and valid
 * while it is; NULL when it has none, when `err` is not an error, and for
 * RAY_OOM_OBJ (made when there was no memory for a message). */
const char* ray_err_msg(ray_t* err);
/* The frames that travel with an error over IPC (#1789), borrowed: on a
 * server, its own frames, hung on the error it answers a request with; on
 * the client, the server's frames received with it, which `try` hands a
 * handler as `remote`.  A RAY_LIST of {file line col} dicts and markers,
 * or NULL (a local error, not an error, RAY_OOM_OBJ). */
ray_t* ray_err_trace(ray_t* err);
/* Hang `trace` (owned, taken over; NULL to drop) on `err`, releasing what
 * it held.  On anything but a heap error object the trace is released. */
void   ray_err_set_trace(ray_t* err, ray_t* trace);
/* Free a RAY_ERROR object.  ray_release() is a deliberate no-op for
 * error ray_t* (see src/mem/cow.c), so callers that hold the sole
 * reference and want the block reclaimed must use this helper instead —
 * otherwise the error leaks until heap teardown.  NULL, a value that is not
 * an error, and RAY_OOM_OBJ are ignored. */
void ray_error_free(ray_t* err);
/* Thread-local message of the last error made on this thread (NULL when
 * empty), and clearing it.  NUL-terminated, valid until the next error is
 * made or the message cleared on this thread.  For an error object at hand,
 * ray_err_msg(err) is its own message, whatever was raised since.  Both
 * hold at most 255 bytes: a longer message is cut there, or before a UTF-8
 * character the cut would split, so valid UTF-8 stays valid. */
const char* ray_error_msg(void);
/* The call shape of the builtin the thread's last error was raised against, NULL when
 * it was not a bad call of a builtin.  A separate field of the error, next to the message:
 * the message is not changed to carry it.  Set by the caller that knows the builtin,
 * cleared by the next error.  `usage` must be static text: only the pointer is kept, so
 * that noting an error allocates and copies nothing. */
const char* ray_error_usage(void);
void        ray_error_usage_set(const char* usage);
void        ray_error_clear(void);

/* ===== Accessor Macros ===== */

#define RAY_ATTR_SLICE  0x10

#define ray_type(v)       ((v)->type)
#define ray_is_atom(v)    ((v)->type < 0 || (v)->type >= RAY_LAMBDA)
static inline bool ray_is_vector_type(int8_t type) {
    return (type >= RAY_BOOL && type <= RAY_STR) || type == RAY_TIMESPAN;
}
#define ray_is_vec(v)     ray_is_vector_type((v)->type)
#define ray_len(v)        ((v)->len)

/* Element type sizes indexed by type tag — covers all uint8_t values.
 * Only concrete vector types and LIST have non-zero entries. */
extern const uint8_t ray_type_sizes[256];

/* Out-of-line slice deref: keeps the hot path of ray_data_fn (a single
 * load + return) trivially inlinable while the rare slice arm lives in
 * one TU (vec.c) — avoids N inline instantiations of the slice branch
 * across every translation unit that includes this header. */
void* ray_data_slice_path(ray_t* v);   /* borrowed: v's payload, through its parent */

/* Borrowed: v's payload (a slice's through its parent), valid while v
 * lives and is not grown. */
static inline void* ray_data_fn(ray_t* v) {
    if (__builtin_expect(!!(v->attrs & RAY_ATTR_SLICE), 0))
        return ray_data_slice_path(v);
    return (void*)v->data;
}
#define ray_slice_data(v) ray_data_fn(v)  /* alias — ray_data is always slice-safe */
#define ray_data(v)       ray_data_fn(v)

/* ===== Symbol domain access (RAY_SYM vectors) ===== */

/* The immortal runtime domain singleton wrapping the global intern table:
 * borrowed, never released.  Full domain API lives in src/table/domain.h. */
struct ray_sym_domain_s* ray_sym_runtime_domain(void);

/* Resolution domain of a RAY_SYM vector.  Slices don't carry a domain of
 * their own — follow slice_parent, the same walk ray_data_fn performs.
 * Defensively returns the runtime singleton if the field is zero (e.g. a
 * producer that builds SYM headers by hand); uniform non-NULL guarantee
 * for consumers.  Borrowed: the vector's own reference, valid while v lives. */
static inline struct ray_sym_domain_s* ray_sym_vec_domain(ray_t* v) {
    if (v->attrs & RAY_ATTR_SLICE) v = v->slice_parent;
    struct ray_sym_domain_s* d = v->sym_domain;
    return d ? d : ray_sym_runtime_domain();
}

/* Domain resolution primitives (full API + docs: src/table/domain.h).
 * Declared here so the inline cell-resolution helpers next to
 * ray_read_sym (src/table/sym.h) compile without internal headers.
 *   str:  borrowed string atom for position `pos` (NULL if out of range),
 *         held by the domain and valid while it lives (for the runtime
 *         domain, ray_sym_str's rule); not released;
 *   find: position of the bytes in the domain, -1 if absent. */
ray_t*  ray_sym_domain_str(struct ray_sym_domain_s* dom, int64_t pos);
int64_t ray_sym_domain_find(struct ray_sym_domain_s* dom, const char* str, size_t len);

/* Entry count, and the position → runtime-intern-id LUT (NULL for the
 * runtime domain — ids pass through; for FILE domains the FIRST request
 * interns the vocabulary sequentially: obtain the LUT BEFORE handing
 * cell ids to ray_pool_dispatch workers).  The LUT is borrowed: held by the
 * domain, valid while it lives.  Docs: src/table/domain.h. */
int64_t ray_sym_domain_count(struct ray_sym_domain_s* dom);
const int64_t* ray_sym_domain_runtime_lut(struct ray_sym_domain_s* dom);

/* An output SYM vector built by COPYING cell ids from `in` (group keys,
 * filtered selections) must resolve over the same dictionary: release
 * out's previous non-singleton domain ref, copy the pointer, retain the
 * new non-singleton.  No-op unless both are RAY_SYM vectors (and never
 * touches slice headers — their aux bytes are parent/offset).  Defined
 * in src/vec/vec.c. */
void ray_sym_vec_adopt_domain(ray_t* out, ray_t* in);

/* ===== Introspection helpers (FFI-safe access for foreign consumers) =====
 * All borrow their argument; NULL or an index out of range reads as 0. */

int8_t   ray_obj_type(ray_t* v);
uint8_t  ray_obj_attrs(ray_t* v);
int64_t  ray_vec_get_i64(ray_t* vec, int64_t idx);
double   ray_vec_get_f64(ray_t* vec, int64_t idx);
int64_t  ray_vec_get_sym_id(ray_t* vec, int64_t idx);

/* ===== Memory Allocator API ===== */

/* Owned block (rc 1) of at least data_size payload bytes, header fields for
 * the caller to set; NULL (not an error) when out of memory. */
ray_t*    ray_alloc(size_t data_size);
/* Ends v and what it owns whatever its reference count: only for a block
 * whose one reference the caller holds; ray_release otherwise.  NULL, errors
 * and arena or static values are ignored.
 * NOTE: ray_free supports cross-thread free via foreign_blocks list.
 * Blocks freed from a non-owning thread are deferred and coalesced
 * when the owning heap flushes foreign blocks. */
void     ray_free(ray_t* v);

/* ===== Raw buffer allocator (buddy-backed, no libc malloc) =====
 * malloc/calloc/realloc/free replacements for plain byte/scalar buffers that
 * are NOT ray_t values — backed by the tuned slab/buddy heap (fast for the many
 * small per-partition allocations the agg engine makes), thread-safe, with
 * cross-thread free.  ray_alloc_raw returns uninitialised memory; ray_calloc_raw
 * zeroes it.  Free with ray_free_raw, grow with ray_realloc_raw.  Each
 * answers an owned buffer, or NULL when out of memory; ray_free_raw ignores
 * NULL.  ray_realloc_raw is realloc: a NULL p allocates, p is answered
 * itself when n fits, and when a new buffer is answered p is freed (on NULL
 * p is kept and still the caller's). */
void*    ray_alloc_raw(size_t n);
void*    ray_calloc_raw(size_t n);
void*    ray_realloc_raw(void* p, size_t n);
void     ray_free_raw(void* p);

/* ===== System memory ===== */

int64_t  ray_sys_total_ram(void);   /* total physical RAM in bytes (informational) */
int64_t  ray_sys_ram_limit(void);   /* RAM this process may use: min(physical RAM,
                                     * container/cgroup limit); the default anon watermark */

/* The anon watermark: the spill threshold for the anonymous memory the
 * heap maps itself (pools, direct and sys blocks).  A new mapping that
 * would cross it is backed by a spill file under RAY_HEAP_SWAP (else
 * TMPDIR) instead, or stays in RAM where no spill file can be made.  Not a
 * cap on the process's RAM: mapped inputs, the page cache and the host's
 * own allocations are outside it.  The default is ray_sys_ram_limit() less
 * a quarter of it, at least 3 GiB and at most half, left to the page cache.
 * ray_heap_set_anon_watermark sets the threshold, as the engine's -m/--mem
 * does; 0 restores the default.  ray_heap_anon_watermark is the threshold
 * in force (0 resolved to the default), and ray_heap_anon_peak the
 * high-water mark since process start of the heap's anonymous mappings at
 * their mapped size (not RSS; spill excluded), as .sys.mem reports them.
 * On Linux the threshold also bounds, with half the RAM limit, new locks
 * of heap memory against swap-out, on fault and best effort; lowering it
 * leaves live blocks locked until freed (RAY_HEAP_MLOCK=0 turns locking
 * off). */
void     ray_heap_set_anon_watermark(int64_t bytes);
int64_t  ray_heap_anon_watermark(void);
int64_t  ray_heap_anon_peak(void);

/* ===== Interrupt API =====
 * Long-running queries poll ray_interrupted() at morsel granularity
 * and bail out with a "cancel" error. The REPL's SIGINT handler wires
 * Ctrl-C to ray_request_interrupt(); embedders can call it from their
 * own signal handlers or cancellation threads.  ray_interrupted() answers
 * for the calling thread: in a process that serves IPC on one thread
 * while another waits on a sync send, an interrupt requested meanwhile is
 * the waiting send's (it forwards it to its server), and a client's cancel
 * of a served request stops only that request.  That pair is within the
 * rule of one evaluating thread (ray_runtime_create) only as far as the
 * wait goes: the waiting thread does not evaluate meanwhile.  It would
 * evaluate a message the server it waits for sends besides the reply, and
 * an .ipc.on.close hook if the connection ends.  So the server it waits for
 * must send it nothing but the reply, no such hook may be set, the value
 * sent must be materialised, and the two threads must use different polls. */

void     ray_request_interrupt(void);
void     ray_clear_interrupt(void);
bool     ray_interrupted(void);

/* ===== Request time limit (--query-time) =====
 * The longest one request may evaluate, in milliseconds; 0 (the default)
 * is no limit.  A request is a REPL line or an IPC message, sync or async,
 * a string or an expression; the startup script, timers, ray_eval_str and
 * journaled requests (as --query-mem) are not limited.  Its clock starts
 * when it starts evaluating, not when it arrived, and is the monotonic
 * clock.  Past it, the request stops at its next cancel checkpoint, on the
 * pool's workers too, as at a cancel, and answers a "limit" error naming
 * the time it had run and the limit, as --query-mem's does; a sync send
 * it waits in forwards a cancel to its server.  A request that met no
 * checkpoint after its deadline answers limit all the same, and keeps
 * what it bound (it is not a rollback).  A request served while another
 * waits in a sync send gets a fresh budget; the outer one's keeps running
 * and, if it passed meanwhile, stops that request at its first
 * checkpoint back.  The limit is set for the process, may be changed at
 * any time from the evaluating thread, and applies from the next request.
 * With no limit no checkpoint reads a clock; with one, interpreter
 * checkpoints read it every 64th visit and row-block and worker ones at
 * each.  The engine's --query-time MS sets it. */
void     ray_query_time_set_limit(int64_t ms);   /* < 0 is 0 */
int64_t  ray_query_time_limit(void);

/* Stop a sync IPC request whose client hung up (#2505): off by default,
 * and back to off in a new runtime; Rayfall's .ipc.hangup sets it too.
 * On, a sync request served by ray_poll_run (string or expression, its
 * .ipc.on.sync hook included) whose client has closed its connection,
 * reset it, or only shut down its sending side (a half-close: the client
 * may still be reading, and is taken as gone all the same) stops at its
 * next cancel checkpoint and answers a "cancel" error, "the client of
 * this request hung up", which the query log records.  A sync send it
 * waits in forwards a cancel to its server.  Only the thread evaluating
 * the request looks, at most once every 10 ms and with a peek that reads
 * nothing off the socket; pool workers never do, and stop through the
 * request cancel.  An async request, a REPL line, the startup script,
 * timers, ray_eval_str and a journaled request are never stopped by it.
 * A request served while another waits in a sync send is watched on its
 * own; the outer one's watch comes back after it.  It applies from the
 * next request.  Off, .time.sleep still ends when the client of the sync
 * request it runs in hangs up, as it always has. */
void     ray_ipc_hangup_cancel_set(bool on);
bool     ray_ipc_hangup_cancel(void);

/* ===== Progress API =====
 * Pull-based, main-thread only. Worker threads never touch progress
 * state. The executor calls ray_progress_update() at natural sync
 * points (between ops, after pool dispatches, at pivot phase
 * boundaries); the update only fires the user callback once the
 * query has been running for at least min_ms and at most once per
 * tick_interval_ms. Embedders register a callback to visualize
 * long-running queries; leaving it unset has zero runtime cost. */

typedef struct {
    const char* op_name;      /* coarse: scan, group, pivot, join, ... */
    const char* phase;        /* optional finer label, e.g. "pivot: dedupe" */
    /* Units follow the op: normally rows, but while a byte-metered span is
     * active (see ray_progress_span_begin) these two carry BYTES — the same
     * values as bytes_done/bytes_total below — so that the percentage a
     * callback derives from them is the span's, not some inner dispatch's. */
    uint64_t    rows_done;
    uint64_t    rows_total;   /* 0 = indeterminate */
    double      elapsed_sec;
    int64_t     mem_used;     /* bytes: live object footprint (buddy + direct mmap) */
    int64_t     mem_total;    /* bytes: total physical RAM (the disk-spill threshold) */
    bool        final;        /* true on the last tick of a query — renderers
                                 use this to clear the line */
    /* Byte-metered ops (currently .csv.read) publish their real progress on a
     * byte axis as well as the row counters, so a renderer can show
     * "3.2G/8.1G" instead of a row count nobody can size.  bytes_total == 0
     * means the op is not byte-metered and these two must be ignored. */
    uint64_t    bytes_done;
    uint64_t    bytes_total;
} ray_progress_t;

typedef void (*ray_progress_cb)(const ray_progress_t* snapshot, void* user);

/* Register a progress callback. Set cb=NULL to disable. min_ms is the
 * show-after threshold: queries finishing under it fire
 * zero callbacks. tick_interval_ms throttles updates once active.  cb and
 * user are kept until the next call replaces them; user is passed back to
 * cb as it is, never read or freed. */
void ray_progress_set_callback(ray_progress_cb cb, void* user,
                                uint64_t min_ms, uint64_t tick_interval_ms);

/* Update progress state. Safe to call from the main thread only.
 * phase/op_name may be NULL to keep the previous value.  The pointers are
 * kept, not copied, and handed to the callback until replaced or until
 * ray_progress_end: pass static strings (here, to ray_progress_label and to
 * the span calls alike). Counters
 * always overwrite — 0 is a valid "starting fresh" value. Fires the
 * registered callback if the show-after and tick-interval gates pass. */
void ray_progress_update(const char* op_name, const char* phase,
                         uint64_t rows_done, uint64_t rows_total);

/* Relabel without touching the counters — for wrappers like exec_node
 * that only know which operator is about to run but not its rows. A
 * subsequent ray_progress_update from inside the op will advance the
 * counters; until then the renderer shows an indeterminate bar. */
void ray_progress_label(const char* op_name, const char* phase);

/* Mark the end of the current query. Clears state and fires a final
 * "100%" tick if the query ran long enough to have shown the bar. */
void ray_progress_end(void);

/* True iff a progress callback is registered. The executor gates arming the
 * qstats PROGRESS bit on this, so all progress plumbing stays zero-cost when
 * nothing is listening. */
bool ray_progress_active(void);

/* Pool-dispatch pump (main-thread only). ray_progress_dispatch_begin records a
 * parallel dispatch's element total and baselines the shared qstats row
 * counter; ray_progress_pump samples it and fires the throttled callback. The
 * pool calls these from its claim-loop / spin-wait so every morsel-parallel op
 * reports progress with no per-kernel changes. Both are no-ops with no callback. */
void ray_progress_dispatch_begin(uint64_t phase_rows_total);
void ray_progress_pump(void);

/* ===== Byte-metered span (main-thread only) =====
 *
 * An op made of several internal phases — each of which may run its own pool
 * dispatch over a different element count — cannot report honest progress
 * through the per-dispatch pump: every dispatch restarts at 0%, so the bar
 * saws.  A SPAN gives such an op one monotone axis (bytes of input) that all
 * of its phases share.
 *
 * ray_progress_span_begin declares the axis (bytes_total, e.g. the file size).
 * ray_progress_span_phase declares that whatever runs next occupies
 * [base, base+len) of that axis: the dispatch pump maps its own 0..100% into
 * that window instead of publishing raw row counts, and a serial phase can
 * drive the same window directly with ray_progress_span_set.  The published
 * value never decreases.  All are no-ops with no callback registered. */
void ray_progress_span_begin(const char* op_name, uint64_t bytes_total);
void ray_progress_span_phase(const char* phase, uint64_t base, uint64_t len);
void ray_progress_span_set(uint64_t bytes_done);
void ray_progress_span_end(void);

/* ===== COW / Ref Counting API ===== */

/* Take or end one reference.  NULL, errors (freed with ray_error_free) and
 * arena or static values (RAY_NULL_OBJ, interned symbol strings) are
 * ignored.  The last release ends the value and releases what it owns. */
void     ray_retain(ray_t* v);
void     ray_release(ray_t* v);

/* ===== Native footprint (foreign-runtime GC accounting) =====
 *
 * How many bytes of native memory a value stands for, in two well-defined
 * senses, so an embedding runtime can charge its garbage collector for a
 * wrapper that keeps a Rayforce value alive.  Both are O(size of the value
 * graph walked) and never allocate on the Rayforce heap.
 *
 * ray_shallow_bytes — what this value's own release gives back: the block
 * the allocator committed for it (header + capacity — a buddy block is a
 * power of two, a large "direct" block its exact page-rounded mapping) PLUS
 * the private storage no public API hands out on its own and that only
 * this value releases: a long string atom's payload, a GUID atom's payload,
 * a string vector's pool, an attached accelerator index with its tables.
 * A file-mapped column reports the length of its mapping (a splayed string
 * column's region is charged to the column; the pool block inside it
 * reports 0).  Slices report only their own header block.  Children that
 * are values in their own right — list elements, table and dict slots,
 * lambda parts, a slice's parent — are NOT included, so a table and its
 * separately wrapped columns are never charged twice.  Non-owning values
 * report 0: the null and OOM singletons, arena-allocated values, borrowed
 * blocks, an index that is a passenger in a column's mapping.  A string
 * pool shared by copy-on-write copies of one vector is charged to each
 * copy.  Symbol domains, lazy DAGs and opaque native handles (HNSW, graph)
 * are outside the accounting.
 *
 * ray_retained_bytes — the shallow bytes of this value and of every value
 * reachable from it through ownership edges (list elements, table and dict
 * slots, lambda parts, slice parents, parted segments), each distinct block
 * counted once.  Sharing between the walked values is therefore not double
 * counted, but two calls on two values that share children both report the
 * shared part.  Meant for diagnostics; drive GC pressure with the shallow
 * figure.
 *
 * Errors are ordinary blocks (a RAY_ERROR reports its block).  NULL → 0.
 * Both borrow v. */
size_t   ray_shallow_bytes(const ray_t* v);
size_t   ray_retained_bytes(const ray_t* v);

/* ===== Atom Constructors =====
 * Each answers an owned atom, or an owned error when out of memory.
 * ray_str copies its len bytes (and NUL-terminates its own copy); ray_guid
 * copies 16 bytes.  ray_typed_null answers a "type" error for a type tag
 * that is not an atom's (not negative). */

ray_t* ray_bool(bool val);
ray_t* ray_u8(uint8_t val);
ray_t* ray_i16(int16_t val);
ray_t* ray_i32(int32_t val);
ray_t* ray_i64(int64_t val);
ray_t* ray_f32(float val);
ray_t* ray_f64(double val);
ray_t* ray_str(const char* s, size_t len);
ray_t* ray_sym(int64_t id);
ray_t* ray_date(int64_t val);
ray_t* ray_time(int64_t val);
ray_t* ray_timestamp(int64_t val);
ray_t* ray_timespan(int64_t nanoseconds);
/* Current UTC wall-clock time as a RAY_TIMESTAMP value (ns since 2000-01-01).
 * Shared "now as a timestamp" primitive — the single owner of the epoch
 * conversion; callers must not re-derive it. */
int64_t ray_timestamp_now_ns(void);
ray_t* ray_guid(const uint8_t* bytes);
ray_t* ray_typed_null(int8_t type);

/* ===== Nullability and Null Sentinel Values =====
 *
 * Public nullability matrix:
 *
 *   type family       atom encoding             vector encoding
 *   ----------------  ------------------------  ------------------------
 *   I16/I32/I64       width-correct NULL_*      width-correct NULL_*
 *   DATE/TIME/TS      width-correct NULL_*      width-correct NULL_*
 *   F32/F64           NaN                       NaN
 *   GUID              16 all-zero bytes         16 all-zero bytes
 *   BOOL/U8           ray_typed_null aux bit    non-nullable
 *   SYM/STR           canonical empty value     canonical empty value
 *
 * Empty SYM/STR values are their canonical in-band nulls.  A requested typed
 * or input null for either type collapses to that empty representation; the
 * public null predicate recognizes it and vectors containing it acquire
 * HAS_NULLS.  Callers compare sentinel-backed payloads directly (for example
 * `x == NULL_I64` or `x != x` for NaN).  Temporal types reuse NULL_I32 or
 * NULL_I64 according to storage width. */
#define NULL_I16  ((int16_t)INT16_MIN)
#define NULL_I32  ((int32_t)INT32_MIN)
#define NULL_I64  ((int64_t)INT64_MIN)
#define NULL_F32  ((float)__builtin_nanf(""))
#define NULL_F64  (__builtin_nan(""))

/* Atom null check.  RAY_NULL_OBJ is the untyped null singleton.
 * Sentinel-backed atoms use payload comparison.  BOOL/U8 typed-null atoms
 * use the aux[0]&1 bit written by ray_typed_null.  SYM/STR use their
 * canonical in-band empty values (sym 0 / "") as null. */
static inline bool ray_atom_is_null_fn(const union ray_t* x) {
    if (RAY_IS_NULL(x)) return true;
    if (x->type >= 0) return false;
    switch (-x->type) {
        case RAY_F64:       return x->f64 != x->f64;
        case RAY_F32: {
            /* F32 atoms reuse the f64 union slot — see ray_f32 / atom.c. */
            float f = (float)x->f64;
            return f != f;
        }
        case RAY_I64:
        case RAY_TIMESTAMP:
        case RAY_TIMESPAN:  return x->i64 == NULL_I64;
        case RAY_I32:
        case RAY_DATE:
        case RAY_TIME:      return x->i32 == NULL_I32;
        case RAY_I16:       return x->i16 == NULL_I16;
        case RAY_SYM:
            return x->i64 == 0;
        case RAY_STR:
            /* Empty SSO is the only STR atom whose value union is all zero;
             * non-empty SSO and long-string pointers are both non-NULL. */
            return x->obj == NULL;
        case RAY_GUID: {
            /* GUID null = 16 all-zero bytes in obj's U8 buffer.
             * obj is always populated by ray_guid / ray_typed_null —
             * a NULL obj indicates corruption; treat as null
             * defensively. */
            if (!x->obj) return true;
            const uint8_t* b = (const uint8_t*)((char*)x->obj + sizeof(union ray_t));
            for (int i = 0; i < 16; i++) if (b[i]) return false;
            return true;
        }
        default:            return (x->aux[0] & 1) != 0;
    }
}
#define RAY_ATOM_IS_NULL(x) ray_atom_is_null_fn(x)

/* ===== Vector API ===== */

ray_t* ray_vec_new(int8_t type, int64_t capacity);   /* owned, length 0, or owned error */

/* RAY_SYM index width — encoded in the lower 2 bits of the vector's
 * `attrs` byte.  Pick the smallest width that fits the destination
 * symbol-table size; W64 is the safe default when growing globally. */
#define RAY_SYM_W8    0  /* uint8_t  indices, ≤255 entries */
#define RAY_SYM_W16   1  /* uint16_t indices, ≤65,535 */
#define RAY_SYM_W32   2  /* uint32_t indices, ≤4,294,967,295 */
#define RAY_SYM_W64   3  /* int64_t  indices, unbounded */

ray_t* ray_sym_vec_new(uint8_t sym_width, int64_t capacity);  /* RAY_SYM with adaptive width; owned */

/* The growing writes: ray_vec_append, ray_vec_append_raw, ray_vec_reserve,
 * ray_vec_set, ray_vec_insert_at, ray_str_vec_append, ray_str_vec_set,
 * ray_str_vec_insert_at, ray_str_vec_compact, ray_list_append,
 * ray_list_set and ray_list_insert_at.
 *   On success they take the caller's reference to `vec` (or `list`) and
 *   answer an owned vector: the same block, or a copy or a grown block when
 *   it was shared or full.
 *   On failure they answer an owned error and leave `vec` untouched: still
 *   the caller's, with its reference, to release or keep using.  A shared
 *   input that was copied gets back the reference the copy took (#1857).
 *   So keep the input until the answer is checked:
 *       ray_t* nv = ray_vec_append(v, &x);
 *       if (RAY_IS_ERR(nv)) { ray_release(v); return nv; }
 *       v = nv;
 *   `v = ray_vec_append(v, &x)` would lose `v` on a failure: for that form
 *   use the consuming `_take` writes below (#1864).
 *
 * The consuming writes take the input on every answer: on success as above,
 * and on failure they release it and answer the error.  So
 *       v = ray_vec_append_take(v, &x);
 *       if (RAY_IS_ERR(v)) return v;
 * loses nothing.  They are ray_vec_append_take, ray_vec_append_raw_take,
 * ray_vec_insert_at_take, ray_str_vec_append_take, ray_str_vec_set_take,
 * ray_str_vec_insert_at_take, ray_list_append_take and
 * ray_list_insert_at_take; ray_table_add_col,
 * ray_dict_upsert and ray_dict_remove consume their input the same way.
 *
 * A consuming write is right only where `v` holds the only live reference
 * to the input on the failure path: a failure releases it, so any other
 * name that reaches the same block (a table or list slot, a struct field,
 * an out-parameter, a value the cleanup reads again) is left pointing at
 * a freed block.  Where the input is reachable another way, keep the plain
 * write and its untouched input, marked `plain:` (ray_insert's in-place
 * loop, whose column is also the table's slot, is one).  The check used to
 * convert the sites (#1864) proves this by rule for a `v` that is a local,
 * not a parameter, never has its address taken, is never copied into
 * another name and is assigned only from calls.  It cannot see a borrowed
 * pointer: a `v` taken from a getter (ray_table_col_idx, ray_list_get,
 * ray_dict_vals and the like) passes those rules but is not the caller's
 * to release.  Read such a site by hand; it keeps the plain write, or
 * retains first. */
ray_t* ray_vec_append(ray_t* vec, const void* elem);   /* growing write; elem copied */
/* One reserve and one copy of `count` raw cells; a growing write.  The
 * cells are copied verbatim, and a null sentinel among them is a null from
 * then on: the vector's null flag is raised when one is copied in, as
 * ray_vec_from_raw does, so the caller need not raise it (#2594). */
ray_t* ray_vec_append_raw(ray_t* vec, const void* src, int64_t count);
/* Room in the payload block for `additional` more cells of a fixed-width
 * (non-STR) vector, so that appends totalling that many cells do not
 * regrow the cells; nothing more is promised (an attached hash index still
 * allocates as an append extends it).  A growing write with
 * ray_vec_append_raw's contract (a shared vector copied, a slice detached,
 * the input untouched on failure).  Only the capacity changes: length,
 * cells, index and attributes stay.  An index on a column file's mapping,
 * of any kind, becomes the answer's own copy, also for an `additional` of
 * 0; with no memory for it the reserve fails.  It may reserve more than
 * asked (appends' amortized growth), and answers the caller's own vector
 * also for an `additional` of 0.  Errors: type (not a vector, or STR),
 * range (additional < 0), oom (too large, or no memory). */
ray_t* ray_vec_reserve(ray_t* vec, int64_t additional);
/* Growing write (it takes vec on success: release the answer, not vec);
 * elem copied.  A failure (type, range, oom) answers an owned error, vec
 * untouched and still the caller's. */
ray_t* ray_vec_set(ray_t* vec, int64_t idx, const void* elem);
/* Borrowed: element idx in vec's payload, valid until vec is written,
 * grown or released; NULL for RAY_STR (use ray_str_vec_get) or out of range. */
void* ray_vec_get(ray_t* vec, int64_t idx);
/* Owned view of len elements from offset; borrows vec (the view retains
 * the vector it reads, so vec may be released first). */
ray_t* ray_vec_slice(ray_t* vec, int64_t offset, int64_t len);
ray_t* ray_vec_concat(ray_t* a, ray_t* b);   /* borrows both; owned new vector */
ray_t* ray_vec_from_raw(int8_t type, const void* data, int64_t count);   /* copies data; owned */
ray_t* ray_vec_insert_at(ray_t* vec, int64_t idx, const void* elem);   /* growing write; elem copied */
/* Borrow all their arguments and answer an owned new vector (for
 * insert_many, vec itself retained when there is nothing to insert): the
 * caller still releases vec. */
ray_t* ray_vec_insert_vec_at(ray_t* vec, int64_t idx, ray_t* src);
ray_t* ray_vec_insert_many(ray_t* vec, ray_t* idxs, ray_t* vals);

/* Null operations.  The setters below write vec in place, without a copy: the
 * caller holds its only reference.  A slice is refused: the checked form
 * answers RAY_ERR_TYPE, the void form does nothing.
 * For a shared vector or a slice, use ray_vec_set(v, i, &cell) with the
 * vector type's null sentinel, or ray_str_vec_set(v, i, "", 0) for STR.
 * Both follow the growing write ownership rules above. */
void     ray_vec_set_null(ray_t* vec, int64_t idx, bool is_null);
ray_err_t ray_vec_set_null_checked(ray_t* vec, int64_t idx, bool is_null);
bool     ray_vec_is_null(ray_t* vec, int64_t idx);   /* borrows vec */

/* ===== String Vector API ===== */

ray_t* ray_str_vec_append(ray_t* vec, const char* s, size_t len);   /* growing write; s copied */
ray_t* ray_str_vec_from_parts(const char* const* ptrs, const uint32_t* lens, const uint8_t* nulls, int64_t n);   /* copies; owned */
/* Borrowed: the bytes of string idx in vec's payload or pool, *out_len of
 * them, not NUL-terminated; valid until vec is written or released.  NULL
 * for a non-STR vector or an index out of range. */
const char* ray_str_vec_get(ray_t* vec, int64_t idx, size_t* out_len);
ray_t* ray_str_vec_set(ray_t* vec, int64_t idx, const char* s, size_t len);   /* growing write; s copied */
/* Growing write (#1942), as ray_vec_insert_at: on success it takes vec
 * (release the answer, not vec); on failure an owned error, vec untouched
 * and still the caller's.  s copied.  It borrowed vec before. */
ray_t* ray_str_vec_insert_at(ray_t* vec, int64_t idx, const char* s, size_t len);
ray_t* ray_str_vec_compact(ray_t* vec);   /* growing write */

/* ===== String API ===== */

/* Borrowed: the bytes of string atom s, ray_str_len(s) of them, valid while
 * s lives; read ray_str_len rather than rely on a NUL (one made by ray_str
 * has it).  NULL for NULL or an error. */
const char* ray_str_ptr(ray_t* s);
size_t      ray_str_len(ray_t* s);              /* borrows s */
int         ray_str_cmp(ray_t* a, ray_t* b);    /* borrows both */

/* ===== List API ===== */

ray_t* ray_list_new(int64_t capacity);   /* owned, length 0, or owned error */
/* Growing write for `list`; `item` is retained (the list takes a reference
 * of its own, the caller keeps and releases its own). */
ray_t* ray_list_append(ray_t* list, ray_t* item);
/* Borrowed: the list's own reference to item idx, valid while the list holds
 * it (until that slot is set or the list released); NULL out of range. */
ray_t* ray_list_get(ray_t* list, int64_t idx);
/* As ray_vec_set for `list`; `item` is retained before the slot's old item
 * is released, so an item the slot or the old item holds is kept (#1941);
 * setting a slot to the item it holds changes nothing. */
ray_t* ray_list_set(ray_t* list, int64_t idx, ray_t* item);
ray_t* ray_list_insert_at(ray_t* list, int64_t idx, ray_t* item);   /* growing write; item retained */
/* Borrows all three; owned new list, each inserted item retained (list
 * itself, retained, when nothing is inserted). */
ray_t* ray_list_insert_many(ray_t* list, ray_t* idxs, ray_t* vals);

/* The consuming forms of the growing writes (see above, #1864): on a
 * failure the input, the caller's, is released.  An error given as the
 * input is answered as it is, as the plain writes answer it. */
#define RAY_TAKE_FAILED_(in, out) \
    (__builtin_expect((out) != (in), 0) && (!(out) || RAY_IS_ERR(out)) && (in) && !RAY_IS_ERR(in))
static inline ray_t* ray_vec_append_take(ray_t* v, const void* e) {
    ray_t* r = ray_vec_append(v, e);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_vec_append_raw_take(ray_t* v, const void* src, int64_t n) {
    ray_t* r = ray_vec_append_raw(v, src, n);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_vec_insert_at_take(ray_t* v, int64_t idx, const void* e) {
    ray_t* r = ray_vec_insert_at(v, idx, e);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_str_vec_append_take(ray_t* v, const char* s, size_t len) {
    ray_t* r = ray_str_vec_append(v, s, len);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_str_vec_set_take(ray_t* v, int64_t idx, const char* s, size_t len) {
    ray_t* r = ray_str_vec_set(v, idx, s, len);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_str_vec_insert_at_take(ray_t* v, int64_t idx, const char* s, size_t len) {
    ray_t* r = ray_str_vec_insert_at(v, idx, s, len);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_list_append_take(ray_t* l, ray_t* item) {
    ray_t* r = ray_list_append(l, item);
    if (RAY_TAKE_FAILED_(l, r)) ray_release(l);
    return r ? r : ray_error("oom", NULL);
}
static inline ray_t* ray_list_insert_at_take(ray_t* l, int64_t idx, ray_t* item) {
    ray_t* r = ray_list_insert_at(l, idx, item);
    if (RAY_TAKE_FAILED_(l, r)) ray_release(l);
    return r ? r : ray_error("oom", NULL);
}


/* ===== Symbol Intern Table API ===== */

ray_err_t ray_sym_init(void);
void     ray_sym_destroy(void);
int64_t  ray_sym_intern(const char* str, size_t len);
int64_t  ray_sym_intern_runtime(const char* str, size_t len);
int64_t  ray_sym_find(const char* str, size_t len);
/* Borrowed: the symbol table's own string atom for id; NULL for an id not
 * interned, before ray_sym_init, or when a loaded symbol's string cannot be
 * made (out of memory).  Never released (it lives in the table's arena, where
 * ray_release is a no-op).  Valid until ray_sym_destroy or
 * ray_runtime_destroy: later interning grows the table but never moves an
 * atom, so it may be called and kept while other threads intern. */
ray_t*    ray_sym_str(int64_t id);
uint32_t ray_sym_count(void);
/* Bytes of string storage the global symbol table holds (its arena). */
size_t   ray_sym_bytes(void);

/* Borrow the sym → string array: a flat ray_t** indexed by symbol id,
 * along with its length.  The array and every index below that length stay
 * valid until ray_sym_destroy or ray_runtime_destroy, whatever is interned
 * meanwhile, on any thread: interning never moves the array handed out,
 * nor the atoms it points to.  Symbols interned later are not in it; borrow
 * again for them.  Both *out_strings and *out_count must be non-NULL. */
void ray_sym_strings_borrow(ray_t*** out_strings, uint32_t* out_count);
bool     ray_sym_ensure_cap(uint32_t needed);

/* Runtime dictionary snapshot — NOT table symfiles.  ray_sym_save writes
 * the whole process-global intern table to `path` (tmp + fsync + atomic
 * rename, replacing whatever was there; single-writer contract);
 * ray_sym_load restores it, requiring every entry to land at the id equal
 * to its file position so ids from the saved session stay valid in a
 * runtime created from that file (ray_runtime_create_with_sym); in any
 * other later runtime they are not (ray_runtime_destroy).  Stored tables
 * do not use these: their symbols live in per-table symfiles managed by
 * the storage layer. */
ray_err_t ray_sym_save(const char* path);
ray_err_t ray_sym_load(const char* path);

/* ===== Environment API =====
 *
 * Thread-safety: the environment is shared global state.  Concurrent calls
 * to ray_env_get() and ray_env_set() require external synchronization by
 * the caller. */

/* Borrowed: the binding's own value, NULL when the name is unbound.  Valid
 * until the name is rebound or removed (a later ray_env_set, or Rayfall
 * that sets it), and for a dotted name (`a.b`) also until its head `a` is
 * rebound or written; retain it to keep it past that, never past
 * ray_runtime_destroy. */
ray_t*    ray_env_get(int64_t sym_id);
/* Binds sym_id to val, retained (the caller keeps and releases its own
 * reference), releasing the value bound before.  Either way the caller
 * still releases val; on an error code (RAY_ERR_RESERVED for a reserved
 * name) the binding is unchanged. */
ray_err_t ray_env_set(int64_t sym_id, ray_t* val);

/* ===== Table API =====
 *
 * Every function here that takes a `ray_t* tbl` is total over ray_t: handed a
 * value whose type is not RAY_TABLE — an atom, a vector, a dict, an error,
 * NULL — none of them reads the argument's payload as table storage.  An
 * embedder holding one opaque ray_t* can call any of them without first
 * establishing the type.  What a wrong tag yields differs by return contract:
 *
 *   ray_table_ncols / ray_table_nrows          -> 0
 *   ray_table_col_name                         -> -1
 *   ray_table_schema / ray_table_get_col*      -> NULL
 *   ray_table_col / ray_table_col_idx          -> NULL
 *   ray_table_set_col_name / ray_table_set_col_idx -> no-op, RAY_OK
 *   ray_table_add_col                          -> typed "type" error
 *   ray_table_validate_rectangular             -> typed "type" error
 *
 * except that NULL or an error given as tbl is not answered as a wrong tag by
 * those two.  ray_table_add_col answers that same pointer: NULL, or the same
 * error, freed once by the caller, so test its result for NULL as well as
 * RAY_IS_ERR.  ray_table_validate_rectangular answers a "type" error for
 * NULL, and for an error a new error carrying that error's code: free both.
 *
 * ray_table_add_col consumes its `tbl` ref on every path, the error path
 * included, so a wrong tag other than NULL or an error releases the argument
 * exactly as a bad column does, and so does a failed copy: it is a consuming
 * write, as the `_take` writes are (#1864).  Its `col_vec` is retained: the
 * caller keeps and releases its own reference.
 *
 * ray_table_set_col_name and ray_table_set_col_idx write in place, without
 * copying the table: the caller holds its only reference.  set_col_idx
 * retains col_vec and releases the column it replaces.  They
 * answer RAY_OK, or RAY_ERR_OOM when their copy of the schema or the column
 * list fails, the table then left as it was.  The caller tests it: a column
 * not replaced is a wrong answer, not an error, if the failure is ignored.
 *
 * The two that return a typed error are the ones to reach for when the
 * distinction matters: the accessors answer 0/NULL indistinguishably from a
 * genuinely empty table, so they cannot tell you *why* the answer was empty.
 */

ray_t*       ray_table_new(int64_t ncols);   /* owned, no columns, or owned error */
ray_t*       ray_table_add_col(ray_t* tbl, int64_t name_id, ray_t* col_vec);   /* consumes tbl; owned, or tbl itself when it is NULL or an error */
/* Borrows tbl: NULL when it is a well-formed table (every column list- or
 * vector-like, as many names as columns, equal row counts), else a new owned
 * error whose message starts with `context`.  It does not check column
 * names: duplicate and empty names pass.  When memory runs short the error
 * may be RAY_OOM_OBJ or an error with no message (ray_err_msg answers NULL;
 * ray_err_code still answers its code).  For an error given as tbl the
 * answer is a new error with its code, not tbl: free both. */
ray_t*       ray_table_validate_rectangular(ray_t* tbl, const char* context);
/* Borrowed column (valid while the table lives and that column is not
 * replaced), or NULL.  NULL also covers an encoded column that fails
 * to decode (corruption, OOM, cancel, fpenv): these two getters have no error
 * channel, so a failed load reads as "no such column".  Use ray_table_col /
 * ray_table_col_idx below when the reason matters. */
ray_t*       ray_table_get_col(ray_t* tbl, int64_t name_id);
ray_t*       ray_table_get_col_idx(ray_t* tbl, int64_t idx);
/* Plain column (borrowed: valid while the table lives and that column is
 * not replaced; retain to keep it longer), NULL when absent or `tbl` is not
 * a table, or an owned RAY_ERROR when an encoded column fails to materialize
 * (corruption, OOM, cancel, fpenv).
 * Compressed float access requires the FP controls documented below under
 * Runtime + Rayfall Eval API, including when a decoded cache exists. */
ray_t*       ray_table_col(ray_t* tbl, int64_t name_id);
ray_t*       ray_table_col_idx(ray_t* tbl, int64_t idx);
int64_t     ray_table_col_name(ray_t* tbl, int64_t idx);
ray_err_t   ray_table_set_col_name(ray_t* tbl, int64_t idx, int64_t name_id);
ray_err_t   ray_table_set_col_idx(ray_t* tbl, int64_t idx, ray_t* col_vec);
int64_t     ray_table_ncols(ray_t* tbl);
int64_t     ray_table_nrows(ray_t* tbl);
ray_t*       ray_table_schema(ray_t* tbl);   /* borrowed I64 vector of name ids, valid while tbl lives */

/* ===== Dict API =====
 *
 * A dict is a 2-pointer block (type=RAY_DICT, len=2) holding [keys, vals].
 * Pair count is keys->len.
 *
 * keys:  Either a typed vector (RAY_SYM / RAY_I64 / RAY_F64 / RAY_STR /
 *        RAY_GUID / RAY_DATE / RAY_TIME / RAY_TIMESTAMP / RAY_I32 /
 *        RAY_I16 / RAY_BOOL / RAY_U8 / RAY_F32) when every key shares
 *        one atom type, or a RAY_LIST of boxed atoms when keys are
 *        heterogeneous.  Typed-vec lookup honors the keys' null bitmap
 *        so a null key never collides with a legitimate zero/sentinel.
 * vals:  Either a typed vector when every value shares one atom type,
 *        or a RAY_LIST otherwise (the form parsed from {…} literals,
 *        which keep value expressions unevaluated until probed).
 *
 * Layout matches RAY_TABLE; only the type tag and the contract on
 * `vals` (a RAY_LIST of column vectors for tables) differ.
 */

ray_t*  ray_dict_new(ray_t* keys, ray_t* vals);          /* consumes both */
ray_t*  ray_dict_keys(ray_t* d);                         /* borrowed */
ray_t*  ray_dict_vals(ray_t* d);                         /* borrowed */
int64_t ray_dict_len(ray_t* d);                          /* keys->len */
ray_t*  ray_dict_get(ray_t* d, ray_t* key_atom);         /* owned, NULL if missing */
ray_t*  ray_dict_upsert(ray_t* d, ray_t* key_atom, ray_t* val); /* COW; consumes d; val retained */
ray_t*  ray_dict_remove(ray_t* d, ray_t* key_atom);             /* COW; consumes d */
/* In both, key_atom is borrowed.  An error given as d, or as upsert's val,
 * is answered as it is (upsert then releases d). */

/* ===== Runtime + Rayfall Eval API =====
 *
 * Embedders build a runtime, optionally restoring a persisted symbol
 * table, then evaluate Rayfall source strings against the global env.
 *
 * Tables and other ray_t* values can be exposed to Rayfall by interning
 * a symbol name and binding via ray_env_set, then queried with
 * ray_eval_str:
 *
 *   ray_runtime_t* rt = ray_runtime_create_with_sym(".sym");
 *   int64_t name_id = ray_sym_intern("t", 1);
 *   ray_env_set(name_id, my_table);            // rayforce retains
 *   ray_t* result = ray_eval_str("select count from t");
 *   if (RAY_IS_ERR(result)) { ...; ray_error_free(result); }
 *   else { ...; ray_release(result); }
 *   ray_runtime_destroy(rt);
 *
 * Floating-point controls: generation-2 compressed F32/F64 I/O requires
 * default FP controls on every calling/executing thread: round-to-nearest
 * (FE_TONEAREST), masked FP exceptions, and gradual underflow (no FTZ/DAZ).
 * Embedders must maintain these controls during calls; Rayforce never
 * silently normalizes them. Sticky exception status flags need not be clear
 * and computations may set them. Detected unsupported controls return
 * RAY_ERR_FPENV ("fpenv"), not file corruption; retry is allowed after the
 * controls are restored. Checks cover standard rounding, plus SSE rounding,
 * FTZ/DAZ and exception masks on supported x86 SSE builds. They are not a
 * complete portable FP-environment validator (notably, x87 trap masks are
 * not checked). Elsewhere only standard rounding is checked; WebAssembly
 * has fixed nearest rounding. Other controls remain the embedder's
 * responsibility. This applies to compressed float writes and whole-column
 * materialization even if a particular file uses a non-ALP encoding or has
 * already been decoded; ALP range decoding also checks executing threads.
 *
 * Single-runtime: only one ray_runtime_t may be live at a time in the
 * same process. Creating a second without destroying the first is
 * undefined.  Symbols, env, and builtins are process-global; the
 * runtime owns their lifetime.
 *
 * What a builtin set ends with the runtime too: .ipc.txlimit,
 * .ipc.transport, .ipc.rxtime, .ipc.hangup, .log.posts, .sys.join.par.min, .idx.uses, the
 * query log and the profiler start from their defaults in the next runtime, which has
 * no journal open, no .repl.connect session and no interrupt pending.  These
 * belong to the process and carry over: rand's stream, guid's state and the
 * random state HNSW indexes are built with, ray_heap_set_anon_watermark, the
 * worker pool, ray_progress_set_callback, the environment variables
 * .os.setenv sets, and the counters .sys.mem reports since process
 * start. */

typedef struct ray_runtime_s ray_runtime_t;

/* Create a runtime with an empty symbol table. argc/argv are forwarded
 * so embedders can hand off CLI flags; pass 0/NULL when not applicable.
 *
 * One thread evaluates in a runtime at a time.  Evaluating is ray_eval_str,
 * ray_select and the like, and also whatever runs Rayfall code for a
 * caller: ray_poll_run and ray_poll_run_for (requests, hooks, timers);
 * ray_poll_destroy, ray_ipc_close and ray_runtime_destroy with a poll still
 * attached (close hooks); ray_ipc_connect and a sync send, which evaluate
 * what the server sends meanwhile, and the close hook if the connection
 * ends; and sending or serializing a lazy value, which evaluates it.  The
 * engine's own worker threads are its affair.  Another thread may stop an
 * evaluation with ray_request_interrupt. */
ray_runtime_t* ray_runtime_create(int argc, char** argv);

/* Create a runtime and pre-load the persisted symbol table at sym_path.
 * Missing file or NULL is fine (symbols start empty). I/O or corrupt-
 * file conditions are non-fatal: the runtime starts up and the caller
 * can detect the issue via ray_runtime_create_with_sym_err if needed. */
ray_runtime_t* ray_runtime_create_with_sym(const char* sym_path);

/* As ray_runtime_create_with_sym, but writes the sym-load status to
 * *out_sym_err. RAY_OK on success or absent file; non-zero on I/O,
 * corrupt-file, or OOM during sym load.  Pass NULL to ignore. */
ray_runtime_t* ray_runtime_create_with_sym_err(const char* sym_path,
                                                ray_err_t*  out_sym_err);

/* Tear down the runtime: lang state, env, VMs, heap.  Always pair with
 * exactly one ray_runtime_create* call.
 *
 * What a runtime gave out is valid until this call.  Release everything
 * before making it; afterwards these are invalid, whatever their reference
 * counts and whichever thread made or holds them, a copy kept in static or
 * thread-local storage included:
 *   - every ray_t*, owned or borrowed: values, results of ray_fmt, error
 *     objects, tables mapped from disk, what ray_sym_str and ray_env_get
 *     answer.  No function may be given one, ray_retain, ray_release,
 *     ray_free and ray_error_free included;
 *   - every pointer borrowed from one: ray_data, ray_data_slice_path,
 *     ray_vec_get, ray_str_ptr, ray_str_vec_get, ray_err_msg,
 *     ray_sym_vec_domain;
 *   - buffers of ray_alloc_raw, ray_calloc_raw and ray_realloc_raw, which
 *     may not be given to ray_free_raw or ray_realloc_raw either;
 *   - the array of ray_sym_strings_borrow;
 *   - symbol ids, unless the next runtime is created from this one's symbol
 *     table, saved with ray_sym_save (ray_runtime_create_with_sym): the
 *     saved ids are kept then.
 * A poll, and the connection handles that live in it, inbound or outbound,
 * end earlier: destroy the poll first.  Detach it, ray_poll_destroy, then
 * this call (Host-Driven Event Loop API, below).
 * A poll still attached at this call is emptied by it: its connections and
 * listeners are closed, which runs the close hooks, and its timers and
 * multicast subscriptions are dropped, as ray_poll_destroy does it.
 * ray_poll_destroy may then follow.
 * A poll detached but not destroyed is not known here: destroy it before.
 *
 * Still valid afterwards: the static RAY_NULL_OBJ and RAY_OOM_OBJ; the
 * static texts of ray_err_code, ray_err_code_str, ray_error_usage,
 * ray_version_string and ray_git_commit; and ray_error_msg under its own
 * rule.  A callback given to ray_progress_set_callback stays registered, in
 * the next runtime too, until it is replaced: keep its `user` valid as long.
 * Append-only logs (ray_aof_*) do not depend on a runtime. */
void ray_runtime_destroy(ray_runtime_t* rt);

/* ===== Host-Driven Event Loop API =====
 *
 * Embedders that own the runtime thread can attach a poll to the runtime,
 * create listeners from Rayfall (for example `(.sys.listen 7701)`), and
 * service IPC and Rayfall timers in bounded slices.  The runtime borrows
 * the poll: detach and destroy it before destroying the runtime. */

typedef struct ray_poll ray_poll_t;

ray_poll_t* ray_poll_create(void);
/* Closes the poll's connections and listeners, running the close hooks, and
 * drops its timers.  A connection a close hook opens meanwhile is closed
 * too, without a close hook of its own.  The order is: detach the poll
 * (ray_runtime_set_poll(NULL)), ray_poll_destroy, then
 * ray_runtime_destroy. */
void        ray_poll_destroy(ray_poll_t* poll);

/* Mark IPC evaluations on connections subsequently created by poll as
 * restricted (read-only). Existing connections keep their original mode.
 * Call from the thread that owns poll before servicing the listener.
 * A NULL poll is ignored. */
void ray_poll_set_restricted(ray_poll_t* poll, bool restricted);

/* Embedders can require this API before starting a password-protected
 * listener on an older core. */
#define RAY_POLL_AUTH_API 1
/* The longest password a server can be given and a client can send: the
 * native handshake carries the credentials in one length byte, NUL
 * included, as "user:password" (at least ":password"), so 253 bytes. */
#define RAY_POLL_PASSWORD_MAX 253
/* Configure the poll default. Native IPC listeners without an override
 * use it, as does an embedder-provided wire protocol that checks its
 * logins with ray_poll_auth_check. A NULL/empty password disables default
 * authentication. A password longer than RAY_POLL_PASSWORD_MAX can never be
 * sent, so it is not cut to a prefix: the poll then refuses every login
 * (it fails closed), and the server's -u / -U refuse to start with one.
 * A NULL password with restricted=true still selects the restricted role. */
void ray_poll_auth_set(ray_poll_t* poll, const char* password, bool restricted);
/* Check "user:password" (or a bare password) against the poll's secret in
 * constant time. With no configured password, any credentials are accepted.
 * The password is everything after the first ':' (a user holds none; the
 * password may). A single trailing NUL (as on a q or native login) is
 * ignored. The whole password is compared: a longer one than
 * RAY_POLL_PASSWORD_MAX never matches, and none is matched by a prefix.
 * No secret is returned. */
bool ray_poll_auth_check(const ray_poll_t* poll, const uint8_t* credentials, size_t len);
/* The evaluation role selected by the poll's password option. Embedders
 * should snapshot it on accepted connections, as ray_poll_set_restricted. */
bool ray_poll_auth_restricted(const ray_poll_t* poll);

/* Listen for native IPC clients on poll: host is an IPv4 or IPv6 literal
 * ("127.0.0.1", "::1"; an IPv6 address listens on IPv6 only, "::" too), or
 * NULL/empty for every IPv4 interface.  Port 0 takes a free port from the
 * kernel (ray_poll_listener_port tells which).  Returns the listener's id,
 * or -1 with errno set (EINVAL for a host that is not an address). */
int64_t ray_ipc_listen_at(ray_poll_t* poll, const char* host, uint16_t port);
/* The port the listener id is bound to (from getsockname), or -1 when id is
 * not a TCP listener of poll.  A listener here is one ray_ipc_listen_at
 * opened (as -p and .sys.listen do): that call marks the selector it
 * registers.  This header has no call that registers a socket of an
 * embedder's own wire protocol as a listener; a selector registered
 * through internal headers counts only if it carries that same mark. */
int  ray_poll_listener_port(ray_poll_t* poll, int64_t id);
/* Stop listening: the listener id is closed and its port is free again.
 * The connections it accepted stay open; connections the kernel had queued
 * but not yet handed over are reset.  An id that is not a TCP listener of
 * poll is left as it is.  Ids are reused: an id kept after its listener was
 * closed may name a later listener. */
void ray_poll_listener_close(ray_poll_t* poll, int64_t id);

/* ----- Per-listener password and role -----
 *
 * One poll can serve, say, a read-only port with one password and a
 * read-write port with another.  A listener here is what
 * ray_poll_listener_port answers for: one ray_ipc_listen_at opened.  A
 * socket an embedder registers for its own wire protocol is not one unless
 * it carries the listener mark ray_ipc_listen_at sets, which this header
 * gives no way to set.
 *
 * A listener with no setting of its own uses the poll's (ray_poll_auth_set,
 * ray_poll_set_restricted), as before.  Outbound connections
 * (ray_ipc_connect) never take a listener's role: they keep the poll's.
 *
 * Lifetime: the setting belongs to the listener and goes with it.  Closing
 * the listener (ray_poll_listener_close, ray_poll_destroy) drops it (the
 * password is wiped once no login pending on that listener still needs it);
 * an id is then refused by these calls until a later listener takes it,
 * and that listener starts with no setting of its own.  Ids are reused, so
 * do not keep one past its listener's close.  A new setting applies to
 * connections accepted from then on: native IPC reads it at accept, so a
 * login already pending, or a connection already open, keeps the password
 * and role it was accepted under even when the listener is closed meanwhile.
 * An embedder wire that applies a listener's setting should do the same,
 * passing an id these calls recognize (one ray_ipc_listen_at returned and
 * not yet closed): read ray_poll_listener_auth_required and
 * ray_poll_listener_restricted at accept, and check the login with
 * ray_poll_listener_auth_check while the listener still exists.  Any other
 * id fails closed.  Call from the thread that owns poll.
 *
 * Embedders can require this API with RAY_POLL_LISTENER_AUTH_API. */
#define RAY_POLL_LISTENER_AUTH_API 1

/* Give listener `listener_id` its own password and role, replacing any it
 * had.  A NULL or empty password: no login is asked for on it, whatever the
 * poll's.  Returns:
 *   RAY_OK          set.
 *   RAY_ERR_LIMIT   the password is longer than RAY_POLL_PASSWORD_MAX: it is
 *                   set all the same, and like ray_poll_auth_set's it can
 *                   never be matched, so the listener refuses every login
 *                   (it fails closed) until a new setting.
 *   RAY_ERR_OOM     no memory for the setting: the listener now refuses every
 *                   login and its connections are restricted (it fails
 *                   closed) until a setting succeeds.
 *   RAY_ERR_DOMAIN  poll is NULL or listener_id is not one of its listeners:
 *                   nothing changes.
 * The password is copied; the caller may wipe its own copy at once.  It is
 * never logged or returned. */
ray_err_t ray_poll_listener_auth_set(ray_poll_t* poll, int64_t listener_id,
                                     const char* password, bool restricted);
/* Whether a connection to the listener must log in: its own setting, else
 * the poll's (as ray_poll_auth_required).  True for an id that is not a
 * listener of poll (fails closed). */
bool ray_poll_listener_auth_required(const ray_poll_t* poll, int64_t listener_id);
/* Check "user:password" against the listener's password, else the poll's,
 * by the same rules and in constant time as ray_poll_auth_check.  False for
 * an id that is not a listener of poll (fails closed). */
bool ray_poll_listener_auth_check(const ray_poll_t* poll, int64_t listener_id,
                                  const uint8_t* credentials, size_t len);
/* The evaluation role of connections the listener accepts: its own, else
 * the poll's.  True (restricted) for an id that is not a listener of poll. */
bool ray_poll_listener_restricted(const ray_poll_t* poll, int64_t listener_id);

/* Run until ray_poll_exit is called. */
int64_t ray_poll_run(ray_poll_t* poll);

/* Serve events and timers for at most timeout_ms milliseconds.
 * A negative timeout preserves ray_poll_run's blocking behavior; zero
 * performs one non-blocking drain: each connection with input is read until
 * it is found empty once.  Connections take turns of 64 messages.  With a
 * timeout above zero a connection gets one turn in a call (two are possible
 * on shared memory), and what it has left waits for the next call; messages
 * that run long can still take the call past its timeout.  Returns 0 (or an exit code) normally
 * and -1 when poll is NULL or the platform event queue fails. */
int64_t ray_poll_run_for(ray_poll_t* poll, int timeout_ms);

void ray_poll_exit(ray_poll_t* poll, int64_t code);

/* The runtime borrows this pointer; pass NULL to detach it. */
void  ray_runtime_set_poll(void* poll);
void* ray_runtime_get_poll(void);

/* Parse and evaluate a Rayfall source string against the global env.
 * Returns RAY_NULL_OBJ for successful void / null results, an error ray_t*
 * on failure (test with RAY_IS_ERR and inspect with ray_err_code), or the
 * result value otherwise.  Caller owns the returned reference: release a
 * value with ray_release, free an error with ray_error_free. */
ray_t* ray_eval_str(const char* source);

/* The refusals of the IPC request being served on this thread (#1962): the
 * `access` errors made while it ran restricted (-U), counted when each is
 * made, so one a `try` caught counts as one that escaped.  Zeroed as each
 * request begins and written to its query-log row (.sys.querylog.refusals);
 * a hook that evaluates the request itself reads it inside the hook, after
 * its evaluation: leaving the request restores the enclosing count (0 at top
 * level), so a read after the request ends no longer sees this one's.
 * 0 outside a request, and on a thread with no runtime. */
int64_t ray_eval_refused(void);

/* The special forms behind Rayfall's select, update, insert, upsert and
 * delete, for a live runtime: args are the call's n unevaluated forms (for
 * select, a query dict such as `(quote {s: (sum x) from: t})` evaluates to),
 * borrowed, as the evaluator passes them.  Owned result, or owned error. */
ray_t* ray_select(ray_t** args, int64_t n);
ray_t* ray_update(ray_t** args, int64_t n);
ray_t* ray_insert(ray_t** args, int64_t n);
ray_t* ray_upsert(ray_t** args, int64_t n);
ray_t* ray_delete(ray_t** args, int64_t n);
/* Text of obj as an owned string atom (borrows obj), or an owned error.
 * An error given as obj is formatted like any value, not answered.
 * mode 0: compact, on one line, as Rayfall's value comparisons read it;
 * mode 1: the REPL's display, long vectors, lists and tables cut short;
 * mode 2: the same display without row or column limits;
 * mode 3: round-trip, parseable and type-preserving (`7i`, `(as 'SYM ...)`),
 *         an error for a value it cannot write that way.
 * Other values are not defined. */
ray_t* ray_fmt(ray_t* obj, int mode);

/* Serialize borrowed obj (including NULL or an error) as a complete ser
 * frame.  A lazy input is materialized once per call, reusing any cached
 * result or failure.  The caller keeps its input on every path.
 * Release the owned RAY_U8 vector with ray_release.  On failure inspect
 * the owned error with ray_err_code and ray_err_msg (its message survives
 * ray_error_clear and later errors), then free it with ray_error_free.
 * Frame compatibility across revisions is not guaranteed. */
ray_t* ray_ser(ray_t* obj);

/* ===== IPC Client API =====
 *
 * Blocking client API for talking to a Rayforce IPC server. Handles are
 * process-local integer slots returned by ray_ipc_connect and released by
 * ray_ipc_close. ray_ipc_send performs a synchronous request/response
 * exchange; ray_ipc_send_async sends a fire-and-forget frame. */

/* ray_ipc_connect opens a connection and returns its handle (>= 0).  The
 * connection lives in the poll attached to the runtime (or the poll of
 * the hook or request running on this thread): an embedder creates one
 * and attaches it before connecting, and keeps it attached while the
 * handle is in use:
 *
 *     ray_poll_t* poll = ray_poll_create();
 *     ray_runtime_set_poll(poll);
 *     int64_t h = ray_ipc_connect("127.0.0.1", 5000, NULL, NULL, 0);
 *
 * timeout_ms > 0 bounds the TCP connect and the handshake; <= 0 takes the
 * default (5 s).  A failure is one of these negative codes (each keeps its
 * value from one release to the next; new causes get new codes):
 *
 *   -1  RAY_IPC_ERR_REFUSED     the server refused the connection
 *                               (nothing listens on the port)
 *   -2  RAY_IPC_ERR_AUTH_NEEDED the server requires a password; none given
 *   -3  RAY_IPC_ERR_AUTH_FAILED the server rejected the credentials (it
 *                               answered with a rejection)
 *   -4  RAY_IPC_ERR_WIRE        the server speaks another wire version
 *   -5  RAY_IPC_ERR_TIMEOUT     no connection or no handshake within the
 *                               timeout (a server busy evaluating, or a
 *                               host that does not answer), the auth
 *                               result included
 *   -6  RAY_IPC_ERR_SOCKET      any other socket error; errno holds it
 *   -7  RAY_IPC_ERR_TRANSPORT   the transport policy (.ipc.transport, or
 *                               a connection's own) names a transport the
 *                               link cannot take; the connection is closed
 *   -8  RAY_IPC_ERR_NO_POLL     no poll is attached: create one with
 *                               ray_poll_create and attach it with
 *                               ray_runtime_set_poll before connecting
 *   -9  RAY_IPC_ERR_HANDSHAKE   the handshake was cut short: the server
 *                               closed the connection before it finished
 *                               (errno ECONNRESET), or its reply is not one
 *                               this client knows (errno 0)
 *   -10 RAY_IPC_ERR_CREDENTIALS "user:password" is longer than the
 *                               handshake carries: 254 bytes (so a
 *                               password of RAY_POLL_PASSWORD_MAX, 253
 *                               bytes, with no user)
 *   -11 RAY_IPC_ERR_RESOURCES   out of memory, or the poll took no more
 *                               connections
 *   -12 RAY_IPC_ERR_UPGRADE     moving the connection off TCP failed
 *                               midway; the connection is closed */
#define RAY_IPC_ERR_REFUSED      (-1)
#define RAY_IPC_ERR_AUTH_NEEDED  (-2)
#define RAY_IPC_ERR_AUTH_FAILED  (-3)
#define RAY_IPC_ERR_WIRE         (-4)
#define RAY_IPC_ERR_TIMEOUT      (-5)
#define RAY_IPC_ERR_SOCKET       (-6)
#define RAY_IPC_ERR_TRANSPORT    (-7)
#define RAY_IPC_ERR_NO_POLL      (-8)
#define RAY_IPC_ERR_HANDSHAKE    (-9)
#define RAY_IPC_ERR_CREDENTIALS  (-10)
#define RAY_IPC_ERR_RESOURCES    (-11)
#define RAY_IPC_ERR_UPGRADE      (-12)
int64_t   ray_ipc_connect(const char* host, uint16_t port,
                          const char* user, const char* password,
                          int timeout_ms);
void      ray_ipc_close(int64_t handle);
/* A handle is a slot number: once its connection is closed, by either side
 * or by an expired deadline, the next connection opened or accepted may take
 * the same number.  A handle kept for later is told from that newer
 * connection by its serial:
 *
 *     uint64_t s = ray_ipc_handle_serial(h);   // while h is open
 *     ...
 *     ray_ipc_close_serial(h, s);              // closes h only if still s
 *
 * ray_ipc_handle_serial answers the serial of the open IPC connection at
 * handle, inbound or outbound, looked up in the same poll as ray_ipc_send
 * (the hook's or request's poll on this thread, otherwise the runtime's
 * attached poll).  It is never 0 for a connection, stays the same for the
 * connection's whole life and is not given to another connection in this
 * process.  It answers 0 when handle names no open IPC connection there: a
 * closed or unused handle, a listener, no poll attached.  A serial is a plain
 * number: nothing to free, and keeping it does not keep the connection open.
 *
 * ray_ipc_close_serial closes handle as ray_ipc_close does (the close hook
 * runs), but only when ray_ipc_handle_serial(handle) is serial at the time of
 * the call.  Otherwise, and always for serial 0, it does nothing: a serial
 * kept from a closed connection never closes a newer one on the same handle.
 * Call both on the thread that runs the handle's poll, as ray_ipc_close. */
uint64_t  ray_ipc_handle_serial(int64_t handle);
void      ray_ipc_close_serial(int64_t handle, uint64_t serial);
/* Every send borrows msg (a lazy value is materialised on a copy): the
 * caller releases it after the call, whatever the answer.  An error given
 * as msg is sent or refused like any value, never answered: free it too.  The synchronous
 * sends answer an owned reply, or an owned error (a closed connection, a
 * timeout, or the server's error, its frames in ray_err_trace).  In the
 * close hook of a connection this side is closing (ray_ipc_close), and on
 * any connection of a poll being torn down (ray_poll_destroy,
 * ray_runtime_destroy), a send without a time limit answers an `io` error,
 * `connection closing`, with nothing written: a peer that never answered
 * would hold the close forever.  One with a limit still waits up to it. */
ray_t*    ray_ipc_send(int64_t handle, ray_t* msg);
/* As ray_ipc_send, with a deadline: timeout_ms > 0 bounds writing the
 * request (after bytes already queued on the connection), cut off at the
 * deadline, and waiting for the reply, checked only after a receive turn
 * finds the connection empty.  A message from the peer being evaluated
 * meanwhile is not interrupted, so the call can return later than timeout_ms
 * (with the reply, if it arrived meanwhile); a peer that keeps every turn
 * full, reaching the turn's bound each time, leaves no wall-clock bound at
 * all.  On expiry the peer is sent a best-effort cancel, the connection is
 * closed (on.close fires) and an `io` error is returned; timeout_ms <= 0
 * waits indefinitely, like ray_ipc_send. */
ray_t*    ray_ipc_send_timeout(int64_t handle, ray_t* msg, int64_t timeout_ms);
/* Fire-and-forget: borrows msg, nothing to free.  RAY_ERR_IO when the handle
 * names no open connection, the message cannot be framed, or the write fails
 * (a lazy msg that fails to materialise answers its own code).  It has no
 * deadline: after the bytes already queued on the connection, it blocks until
 * the socket (or ring) takes the message, however long the peer takes to
 * read.  Only in the close hook of a connection closed by anything other than
 * ray_ipc_close or runtime shutdown (the peer, a full queue, or a local
 * failure such as an expired deadline, a refused cancel or a failed write)
 * does it return RAY_ERR_IO instead of waiting, when bytes are still queued
 * or the message cannot go out at once. */
ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg);
/* As ray_ipc_send; the owned reply is a two-element list: the text the
 * server's evaluation printed, and its result (an error object when the
 * evaluation failed).  A server out of memory for the list answers the bare
 * result instead: check the reply's type. */
ray_t*    ray_ipc_send_verbose(int64_t handle, ray_t* msg);

/* ----- Connect options -----
 *
 * ray_ipc_connect_with is ray_ipc_connect with every option .ipc.open
 * takes, in a ray_ipc_open_opts_t.  Start from RAY_IPC_OPEN_OPTS_DEFAULT
 * and set the fields wanted: a zeroed struct is not the default, since a
 * compress_threshold of 0 compresses every frame.
 *
 *     ray_ipc_open_opts_t o = RAY_IPC_OPEN_OPTS_DEFAULT;
 *     o.keepalive_ms = 10000;
 *     int64_t h = ray_ipc_connect_with("10.0.0.5", 5000, NULL, NULL, &o);
 *
 * timeout_ms          as ray_ipc_connect's: > 0 bounds the TCP connect,
 *                     the handshake and a transport upgrade; <= 0 takes
 *                     the default (5 s).
 * compress_threshold  a frame whose payload is larger than this many bytes
 *                     is sent compressed when that makes it smaller: 0
 *                     compresses every frame, RAY_IPC_COMPRESS_NEVER none,
 *                     RAY_IPC_COMPRESS_AUTO decides from the peer (a
 *                     loopback or UNIX-domain peer never, any other above
 *                     2000 bytes).  Only what this side sends.
 * keepalive_ms        dead-peer detection, for a peer that vanishes
 *                     without closing (a suspended host, a NAT or firewall
 *                     that drops the flow): the connection is closed, and
 *                     its close hook runs, instead of hanging.
 *                       RAY_IPC_KEEPALIVE_AUTO  kernel keepalive with a
 *                         budget of RAY_IPC_KEEPALIVE_DEFAULT_MS (60 s)
 *                       RAY_IPC_KEEPALIVE_OFF (any value < 0)  none
 *                       n > 0  kernel keepalive with a budget of n ms (the
 *                         first probe after n/2 ms idle, then 3 probes n/6
 *                         ms apart; each at least 1 s and at most 32767 s),
 *                         plus a bound on data left unacknowledged
 *                         (TCP_USER_TIMEOUT where the system has it), so a
 *                         peer that stops reading for n ms counts as dead.
 *                     Best effort: an option the system refuses is left
 *                     unset, and the connection opens without it.
 * transport           RAY_IPC_XPORT_AUTO takes the process policy
 *                     (ray_ipc_xport_policy_set); RAY_IPC_XPORT_TCP stays on
 *                     TCP; RAY_IPC_XPORT_SHM / RAY_IPC_XPORT_RDMA move the
 *                     connection to shared memory / RDMA, or return
 *                     RAY_IPC_ERR_TRANSPORT (the peer refused it, or it is
 *                     not available here) with the connection closed
 *                     rather than left on TCP.
 *
 * opts NULL is RAY_IPC_OPEN_OPTS_DEFAULT: the connection
 * ray_ipc_connect(host, port, user, password, 0) opens.  A transport that
 * is not one of RAY_IPC_XPORT_* returns RAY_IPC_ERR_TRANSPORT before any
 * socket is opened.  Otherwise the answers are ray_ipc_connect's: the
 * handle, or a RAY_IPC_ERR_* code.  opts is read during the call only. */
#define RAY_IPC_COMPRESS_NEVER       ((size_t)-1)
#define RAY_IPC_COMPRESS_AUTO        ((size_t)-2)

#define RAY_IPC_KEEPALIVE_DEFAULT_MS 60000
#define RAY_IPC_KEEPALIVE_AUTO       0
#define RAY_IPC_KEEPALIVE_OFF        (-1)

#define RAY_IPC_XPORT_AUTO           0
#define RAY_IPC_XPORT_TCP            1
#define RAY_IPC_XPORT_SHM            2
#define RAY_IPC_XPORT_RDMA           3

typedef struct {
    int    timeout_ms;
    size_t compress_threshold;
    int    keepalive_ms;
    int    transport;
} ray_ipc_open_opts_t;

/* Positional, in field order, so C++ before C++20 can use it too. */
#define RAY_IPC_OPEN_OPTS_DEFAULT                                   \
    { 0, RAY_IPC_COMPRESS_AUTO, RAY_IPC_KEEPALIVE_AUTO, RAY_IPC_XPORT_AUTO }

int64_t   ray_ipc_connect_with(const char* host, uint16_t port,
                               const char* user, const char* password,
                               const ray_ipc_open_opts_t* opts);

/* The process transport policy (.ipc.transport), one of RAY_IPC_XPORT_*:
 * what a connection opened with RAY_IPC_XPORT_AUTO asks for, and what the
 * listeners of this process offer their clients.  set returns false, and
 * changes nothing, for a value that is not one of them.
 * ray_runtime_destroy puts it back to RAY_IPC_XPORT_AUTO. */
int       ray_ipc_xport_policy_get(void);
bool      ray_ipc_xport_policy_set(int policy);

/* ===== Append-Only Log (AOF) API =====
 *
 * Embeddable durable event log for host applications: opaque payloads,
 * monotonic contiguous LSNs, explicit commit barriers, segment rotation,
 * crash recovery.  Independent of the ray_runtime_t lifecycle — usable
 * before ray_runtime_create and after ray_runtime_destroy.
 *
 * Durability model: ray_aof_append() buffers and returns the reserved
 * LSN; ray_aof_commit() writes a commit frame into the stream and
 * fsyncs — every append issued before it is durable and becomes
 * observable once it returns RAY_OK.  Scans deliver only records that
 * precede the last commit frame, so uncommitted appends are invisible
 * BY CONSTRUCTION (not as an accident of buffering), no matter how
 * large the append or what reached the page cache.  A crash discards
 * only the un-committed suffix: on the next open, bytes after the last
 * commit frame are truncated and the LSN sequence continues from the
 * last committed record — LSNs of truncated records are reused, but
 * only ever for records no scan could have observed.  A CRC failure
 * BEFORE the last commit frame is damage to acknowledged data and
 * fails ray_aof_open with RAY_ERR_CORRUPT rather than truncating.
 * (The torn-tail tolerance is deliberate and differs from the
 * transaction journal, where a torn tail is fatal: AOF payloads are
 * opaque data the writer was never acknowledged for, not replayable
 * commands.)
 *
 * Threading: one writer handle per directory, no internal locking.
 * Concurrent ray_aof_scan() calls are safe, including against a live
 * writer — a scan observes the committed prefix and stops cleanly at
 * the first incomplete tail record.
 *
 * Errors: RAY_ERR_DOMAIN on bad arguments, RAY_ERR_IO on filesystem
 * failure, RAY_ERR_LIMIT on payload >= 2^32-1 bytes, RAY_ERR_CORRUPT
 * from open or scan when acknowledged (committed) data fails its CRC.
 */

typedef struct ray_aof_s ray_aof_t;

#define RAY_AOF_DEFAULT_SEGMENT_LIMIT ((int64_t)256 * 1024 * 1024)

/* Open (creating the directory if needed) and recover the log at `dir`.
 * `segment_limit` <= 0 selects RAY_AOF_DEFAULT_SEGMENT_LIMIT.  On
 * failure returns NULL and sets *out_err (out_err may be NULL). */
ray_aof_t* ray_aof_open(const char* dir, int64_t segment_limit,
                        ray_err_t* out_err);

/* Buffered append of `len` bytes (copied); returns the reserved LSN (>= 0),
 * or -1 with *out_err set.  Durable only after ray_aof_commit(). */
int64_t    ray_aof_append(ray_aof_t* log, const void* payload,
                          int64_t len, ray_err_t* out_err);

/* Durability barrier: flush + fsync the active segment. */
ray_err_t  ray_aof_commit(ray_aof_t* log);

/* The LSN the next append will receive. */
int64_t    ray_aof_next_lsn(const ray_aof_t* log);

/* Scan callback: return true to continue, false to stop the scan.  The
 * payload is the scan's buffer, valid only during the call: copy it to keep. */
typedef bool (*ray_aof_scan_cb_t)(int64_t lsn, const void* payload,
                                  int64_t len, void* ctx);

/* Scan committed records with lsn >= from_lsn in LSN order, invoking
 * `cb` per record.  Needs no ray_aof_t handle — reads directly from
 * `dir`, concurrently with a live writer.  Returns the number of
 * records delivered, or -1 with *out_err set. */
int64_t    ray_aof_scan(const char* dir, int64_t from_lsn,
                        ray_aof_scan_cb_t cb, void* ctx,
                        ray_err_t* out_err);

/* Flush, fsync and close; frees the handle.  Returns the commit error
 * if the final flush fails (the handle is freed either way). */
ray_err_t  ray_aof_close(ray_aof_t* log);

#ifdef __cplusplus
}
#endif

#endif /* RAY_H */
