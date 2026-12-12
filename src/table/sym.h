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

#ifndef RAY_SYM_H
#define RAY_SYM_H

/*
 * sym.h -- Global symbol intern table.
 *
 * One table for the process, interned into and read from any thread without
 * a lock (sym.c, the top of the file).  wyhash (truncated to 32-bit), open
 * addressing with linear probing; ids are dense, from 0.
 */

#include <rayforce.h>
#include "core/types.h"
#include <stdbool.h>
#include <string.h>

/* Symbol width encoding (lower 2 bits of attrs when type == RAY_SYM).
 * RAY_SYM_W{8,16,32,64} are now declared in <rayforce.h> for embedders. */
#define RAY_SYM_W_MASK   0x03
#ifndef RAY_SYM_W8
#define RAY_SYM_W8       0x00
#define RAY_SYM_W16      0x01
#define RAY_SYM_W32      0x02
#define RAY_SYM_W64      0x03
#endif

/* Helper macros */
#define RAY_IS_SYM(t)         ((t) == RAY_SYM)
#define RAY_SYM_ELEM(attrs)   (1u << ((attrs) & RAY_SYM_W_MASK))  /* 1,2,4,8 */

/* Private ids: names of a query's private columns (the free vectors an
 * aggregate reads as rows, #1462).  The symbol table never issues one: its
 * ids stay below RAY_SYM_PRIVATE_LO (the interning paths refuse past it),
 * so no string a user writes, casts, evals or receives over the wire can
 * name one, and ray_sym_str has no string for one.  ray_sym_is_private is
 * the only test for one. */
#define RAY_SYM_PRIVATE_LO  ((int64_t)0x80000000)
#define RAY_SYM_PRIVATE_HI  ((int64_t)0xFFFFFFFE)
static inline bool ray_sym_is_private(int64_t id) {
    return id >= RAY_SYM_PRIVATE_LO && id <= RAY_SYM_PRIVATE_HI;
}
/* The private id of slot k of a query (k from 0). */
static inline int64_t ray_sym_private(int64_t k) { return RAY_SYM_PRIVATE_HI - k; }

/* Determine optimal SYM width for a given dictionary size */
static inline uint8_t ray_sym_dict_width(int64_t dict_size) {
    if (dict_size <= 255)        return RAY_SYM_W8;
    if (dict_size <= 65535)      return RAY_SYM_W16;
    if (dict_size <= 4294967295) return RAY_SYM_W32;
    return RAY_SYM_W64;
}

/* SYM-aware element size: returns adaptive width for RAY_SYM columns */
static inline uint8_t ray_sym_elem_size(int8_t type, uint8_t attrs) {
    if (type == RAY_SYM) return (uint8_t)RAY_SYM_ELEM(attrs);
    return ray_elem_size(type);
}

/* Read a dictionary index from a RAY_SYM column (adaptive width) */
static inline int64_t ray_read_sym(const void* data, int64_t row, int8_t type, uint8_t attrs) {
    (void)type; /* only RAY_SYM now */
    switch (attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  return ((const uint8_t*)data)[row];
        case RAY_SYM_W16: return ((const uint16_t*)data)[row];
        case RAY_SYM_W32: return ((const uint32_t*)data)[row];
        case RAY_SYM_W64: return ((const int64_t*)data)[row];
    }
    return 0;
}

/* Does id fit a RAY_SYM column of this width?  A narrow column cannot hold
 * a symbol past its width; a write of one would keep its low bytes only,
 * another symbol. */
static inline bool ray_sym_fits(uint8_t attrs, int64_t id) {
    uint8_t w = attrs & RAY_SYM_W_MASK;
    return w == RAY_SYM_W64 || (uint64_t)id <= ((1ull << (8u << w)) - 1ull);
}

/* Write a dictionary index into a RAY_SYM column (adaptive width) */
static inline void ray_write_sym(void* data, int64_t row, uint64_t val, int8_t type, uint8_t attrs) {
    (void)type; /* only RAY_SYM now */
    switch (attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  ((uint8_t*)data)[row]  = (uint8_t)val;  break;
        case RAY_SYM_W16: ((uint16_t*)data)[row] = (uint16_t)val; break;
        case RAY_SYM_W32: ((uint32_t*)data)[row] = (uint32_t)val; break;
        case RAY_SYM_W64: ((int64_t*)data)[row]  = (int64_t)val;  break;
    }
}

/* ---- Domain-aware cell resolution (sym-domain architecture, Phase 2) ----
 * A SYM cell id is a position in the COLUMN'S domain (ray_sym_vec_domain),
 * not necessarily the global intern table — exact no-ops while every
 * domain is the runtime singleton.  Use these for ids read from vector
 * cell data; name-ids / SYM-atom i64s / config lookups stay on the global
 * ray_sym_str / ray_sym_find.  ray_sym_domain_str/find are declared in
 * <rayforce.h> next to ray_sym_vec_domain. */

/* RAY_SYM_AUDIT=1 (cached once at ray_sym_init): cross-check every cell
 * resolution and abort with full context on an invariant violation
 * (unresolvable atom / position outside the domain).  Definitions in
 * src/table/domain.c; OFF by default — one predictable branch. */
extern uint8_t ray_g_sym_audit;
void ray_sym_audit_cell(ray_t* vec, int64_t row, int64_t pos, ray_t* resolved);

/* Resolve one cell of a SYM vector through ITS domain.  Borrowed atom
 * (valid for the domain's lifetime; do not release). */
static inline ray_t* ray_sym_vec_cell(ray_t* vec, int64_t row) {
    int64_t pos = ray_read_sym(ray_data(vec), row, RAY_SYM, vec->attrs);
    ray_t* s = ray_sym_domain_str(ray_sym_vec_domain(vec), pos);
    if (__builtin_expect(ray_g_sym_audit != 0, 0))
        ray_sym_audit_cell(vec, row, pos, s);
    return s;
}

/* Position of `s` in the vector's domain, -1 if absent (literal lookup
 * for filters: absent literal matches nothing — correct). */
static inline int64_t ray_sym_vec_lookup(ray_t* vec, const char* s, size_t n) {
    return ray_sym_domain_find(ray_sym_vec_domain(vec), s, n);
}

/* Intern with pre-computed wyhash.  Any thread, as ray_sym_intern. */
int64_t ray_sym_intern_prehashed(uint32_t hash, const char* str, size_t len);

/* Intern n pre-hashed, already-deduplicated strings.
 * Semantically identical to n ray_sym_intern calls (same ids, same dotted-
 * segment caching), for decoders that intern a whole column at once and
 * have the hashes.  Returns 0, or -1 if
 * any intern failed, in which case out_ids is only partially filled. */
int64_t ray_sym_intern_batch(const uint32_t* hashes, const char* const* strs,
                             const size_t* lens, int64_t n, int64_t* out_ids);
/* The same for VALUES: no dotted-segment caching (see sym.c). */
int64_t ray_sym_intern_batch_no_split(const uint32_t* hashes, const char* const* strs,
                                      const size_t* lens, int64_t n, int64_t* out_ids);

/* The atoms of n runtime ids (NULL where unknown); borrowed. */
void ray_sym_str_batch(const int64_t* ids, int64_t n, ray_t** out);

/* Monotonic counter bumped by ray_sym_init and ray_sym_destroy.  A cache
 * keyed on sym ids is valid only while this is unchanged: ids are stable
 * for the table's lifetime, but a teardown frees the atoms they point at. */
uint64_t ray_sym_epoch(void);

/* While on, on the calling thread, an intern of a name the table does not
 * hold fails (-1, as when out of memory) and adds no symbol; a name it holds
 * interns as ever.  For a trial run whose result is dropped: a new symbol
 * may change what a later query answers.  Returns the previous setting. */
bool ray_sym_freeze(bool on);

/* A symbol is a name: an intern refuses a NEW name holding a NUL byte and
 * fails as when out of memory.  The wire format (ser, IPC, the journal) ends
 * a name at NUL, so such a symbol would not survive it; binary text belongs
 * in a STR.  A name the table already holds interns as ever, and a name read
 * back from storage (ray_sym_intern_stored) enters as written: symbol and
 * column files are length-prefixed and may hold one written before the
 * rule.  The serializer refuses such a name.  After a failed intern,
 * ray_sym_has_nul tells the refusal from OOM. */
static inline bool ray_sym_has_nul(const char* s, size_t len) {
    return len && memchr(s, 0, len) != NULL;
}
#define RAY_SYM_NUL_MSG "symbol contains a NUL byte (binary text belongs in a STR)"
/* The error of a failed intern of `s`: domain for a NUL byte, else oom. */
ray_t* ray_sym_intern_error(const char* s, size_t len);
/* ray_sym_intern for the text of a name storage already holds (a symbol
 * file's vocabulary, a column file's cells): one with a NUL byte enters as
 * written.  -1 on OOM only. */
int64_t ray_sym_intern_stored(const char* str, size_t len);
/* True once the runtime table has held a name with a NUL byte (until the
 * table is torn down and re-initialized).
 * The flag is set before such a name's atom is published, so a caller that
 * resolved ids and then reads false met no such name. */
bool ray_sym_nul_seen(void);


/* ---- Dotted name resolution (namespace paths) ---------------------------
 * A symbol whose name contains one or more '.' is a *dotted* sym.  At intern
 * time we memchr once, split the name on '.', intern each segment, and cache
 * the resulting segment sym_ids.  `ray_sym_is_dotted` is cheap (one bitmap
 * load) and gates the slow path in env lookup/set. */
bool ray_sym_is_dotted(int64_t sym_id);

/* Returns segment count (>=2 if dotted, 0 otherwise).  *out_segs is set to
 * an interned sym_id array of length `nsegs` (valid for the lifetime of the
 * sym table). */
int ray_sym_segs(int64_t sym_id, const int64_t** out_segs);

/* Bulk-intern variant that does NOT sub-intern segments.  Used only by
 * the snapshot-restore path (ray_sym_load) where the disk-position==sym_id
 * invariant would be broken by segment sub-interning appending entries
 * mid-sequence.  Callers MUST follow a batch of these with
 * ray_sym_rebuild_segments to populate the dotted cache. */
int64_t ray_sym_intern_no_split(const char* str, size_t len);
int64_t ray_sym_intern_no_split_unlocked(const char* str, size_t len);
int64_t ray_sym_intern_runtime(const char* str, size_t len);

/* Walk the intern table and cache segment sym_ids for any dotted name
 * that hasn't been cached yet.  Idempotent — safe to call multiple times.
 * Needed after bulk loads that used ray_sym_intern_no_split.  Returns
 * RAY_ERR_OOM on the first allocation/sub-intern failure so persistence
 * paths can abort instead of leaving dotted names silently un-cached. */
ray_err_t ray_sym_rebuild_segments(void);

/* Upper bound on the arena bytes that sym_str_arena consumes for a name
 * of the given length.  Used by the three-phase atomic intern to pre-
 * reserve arena capacity, so the commit phase cannot fail partway.
 *
 * Short path (<7 bytes): ray_arena_alloc(_, 0) charges ARENA_ALIGN_UP(32)
 * = 32 bytes.  Long path: sym_str_arena computes chars_block =
 * ALIGN(32 + len + 1) and calls ray_arena_alloc(_, chars_block), which
 * charges ARENA_ALIGN_UP(32 + chars_block) = 32 + chars_block because
 * chars_block is 32-aligned.  The +32 term is the crucial one — omitting
 * it under-reserves by exactly 32 bytes per long sym.
 *
 * Exposed as inline so tests can verify the bound against actual arena
 * consumption for every length in a range. */
static inline size_t ray_sym_bytes_upper(size_t len) {
    if (len < 7) return 32;
    size_t chars_block = ((size_t)32 + len + 1 + 31) & ~(size_t)31;
    return 32 + chars_block;
}

/* Test hooks: addresses and size of the lock, g_sym and g_sym_inited. */
uintptr_t ray_sym_test_lock_addr(void);
uintptr_t ray_sym_test_table_addr(void);
size_t    ray_sym_test_table_size(void);
size_t    ray_sym_test_arena_chunks(void);
uintptr_t ray_sym_test_inited_addr(void);
void      ray_sym_test_set_lazy_min_bytes(size_t bytes);
/* While on, no further hash table is made, as when out of memory. */
void      ray_sym_test_refuse_tables(bool on);
/* fn is called by a thread interning a new name at the last moment before it
 * publishes the name's id: whatever the id answers for must be in place by
 * then.  NULL takes it away. */
void      ray_sym_test_assign_gap(void (*fn)(uint32_t id));

typedef struct ray_read_budget ray_read_budget_t;
/* Loads any names a mapped symbol file still backs only by the mapping, so a
 * publication can inspect the whole table.  Adds no name and changes no id. */
bool ray_sym_materialize_lazy(void);
/* Publish value symbols and their dotted-name segments all-or-nothing.
 * Inputs are copied before locking; outputs remain unchanged on failure.
 * Every new name, including dotted segments, counts against the host's
 * max_symbols total-count cap, checked under the commit lock.
 * Caller must prebuild all fallible result/fixup work before publication. */
bool ray_sym_publish_values(ray_read_budget_t* budget,
                            const char* const* strings, const size_t* lengths,
                            size_t count, uint32_t max_symbols, int64_t* out_ids);

#endif /* RAY_SYM_H */
