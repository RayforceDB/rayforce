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

#include "sym.h"
#include "domain.h"   /* ray_sym_domain_index_remove */
#include "core/platform.h"
#include "store/fileio.h"
#include "mem/heap.h"
#include "mem/sys.h"
#include "mem/arena.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <assert.h>
#include "mem/read_budget.h"
#include <errno.h>
#include "ops/hash.h"
#if defined(RAY_OS_WINDOWS)
#  define SYM_YIELD() SwitchToThread()
#else
#  include <sched.h>
#  define SYM_YIELD() sched_yield()
#endif

/* --------------------------------------------------------------------------
 * Symbol table structure (static global).
 *
 * Any thread may intern, look a name up and read a symbol's string at any
 * time: a pool worker (a pure pmap body that makes symbols), the evaluating
 * thread, an embedder's or an IPC server's thread.  None of that takes a
 * lock, and nothing a reader can hold is moved or freed before
 * ray_sym_destroy, so readers mark nothing and no rule about who may be
 * reading is needed.
 *
 * Names.  A name's string atom is built whole, in a chunk no other thread
 * writes, before anything points at it.  Its own header carries what the
 * table knows about it (the atom's aux bytes, which nothing else uses on a
 * string atom but bit 0 of byte 0): the id word in bytes 4-7 and the
 * segments word in bytes 8-15.
 *
 * Hash.  Open addressing with linear probing over 8-byte words,
 * hash32 << 32 | (ref + 2), where ref names the atom (sym_ref); 0 is an
 * empty slot and 1 a sealed one.  Words are only ever added: a slot goes
 * from empty to a word, or from empty to sealed, once.  An insert CASes
 * its word into the first empty slot of the name's chain.  A table past
 * 5/8 full gets a twice larger one linked behind it (`next`), and inserters
 * then move the old table over 256 slots at a time: each empty slot is
 * sealed, each word copied (sym_migrate_chunk).  A search that meets a
 * sealed slot goes on in the next table, so a name is found in the one
 * table of the chain where its chain first ended, by every thread alike,
 * and no insert waits for the copy.  When every slot of the root table is
 * sealed or copied the root moves on.  A replaced table is kept: a thread
 * may be probing it.  Tables double, so the kept ones are less in all than
 * the live one.
 *
 * Ids.  The thread whose CAS put a new name into the hash then takes the
 * next id (a fetch-add on the count), stores the atom in strings[id], sets
 * the dotted bit and last stores the id into the atom with its final flag.
 * Ids are dense: one is taken only for a name already in the hash, and its
 * slot is filled by the taker.  A thread that finds a name whose id is not
 * final yet (another thread is interning the same new name right now) waits
 * for those three stores; threads interning different names never wait for
 * one another.  For the same span an id below the count has no string yet;
 * ray_sym_strings_borrow and ray_sym_save wait it out.
 *
 * Per-id arrays.  strings[] is a set of generations: generation k is a flat
 * array for ids below 256 << k, made once, never moved.  An id lives in
 * the first generation that covers it (its upper half, but for generation
 * 0), so strings[id] is one directory load and one slot load.  The lower
 * half of a generation is a copy of the earlier ones that
 * ray_sym_strings_borrow fills, so a kernel still gets one flat array, and
 * the array it got stays valid while other threads intern.  Each generation
 * carries the dotted bitmap of its ids behind its slots.
 *
 * Blocking remains where it always was rare: the symbol lock (sym_lock)
 * serialises the loading of names a mapped file still backs
 * (ray_sym_load's lazy slots), ray_sym_publish_values, and the making of a
 * shared atom chunk.
 * -------------------------------------------------------------------------- */

#define SYM_INIT_CAP     256
#define SYM_STRL_MAGIC   0x4C525453U  /* "STRL" */
#define SYM_LAZY_LOAD_MIN_BYTES (64u * 1024u * 1024u)
static size_t g_lazy_load_min_bytes = SYM_LAZY_LOAD_MIN_BYTES;   /* a test seam moves it */

#define SYM_NGEN         24                              /* 256 << 23 ids */
#define SYM_ID_LIMIT     ((uint32_t)RAY_SYM_PRIVATE_LO)  /* ids stay below the private range */
_Static_assert(((uint64_t)256 << (SYM_NGEN - 1)) == (uint64_t)RAY_SYM_PRIVATE_LO,
               "the generations cover exactly the ids below the private range");
/* Generations are made this many ids ahead of the count, so that an id is
 * never taken before its slot exists (sym_ids_room). */
#define SYM_SLACK        4096u

#define SYM_W_EMPTY      ((uint64_t)0)
#define SYM_W_SEALED     ((uint64_t)1)
#define SYM_MIG_CHUNK    256u

/* The id word of an atom: 0 while the name is in the hash without an id,
 * SYM_ID_FINAL | id once strings[id] holds it, SYM_ID_DEAD when no id was
 * left for it. */
#define SYM_ID_FINAL     0x80000000u
#define SYM_ID_DEAD      0x7FFFFFFFu
/* The segments word: 0 = not looked at yet (ray_sym_intern_no_split, a lazy
 * slot), SYM_SEG_PLAIN = not a dotted name, else the address of the name's
 * segment block: its count in the first 8 bytes, the ids from byte 32. */
#define SYM_SEG_PLAIN    ((uint64_t)1)

static inline uint32_t* sym_idw(ray_t* a)  { return (uint32_t*)(void*)&a->aux[4]; }
static inline uint64_t* sym_segw(ray_t* a) { return (uint64_t*)(void*)&a->aux[8]; }

/* One hash table of the chain. */
typedef struct sym_tab {
    uint32_t cap, mask;       /* cap is a power of 2 */
    uint32_t nchunks;         /* cap / SYM_MIG_CHUNK, rounded up */
    uint32_t growing;         /* a thread is making `next` */
    struct sym_tab* next;     /* the table this one is moved into */
    uint8_t* moved;           /* one byte per chunk: copied whole */
    uint32_t claim;           /* chunks handed out to movers */
    uint32_t done;            /* chunks copied whole */
    uint64_t slots[];
} sym_tab_t;

/* Atom storage.  A chunk is one ray_sys_alloc block the table keeps until
 * ray_sym_destroy.  A thread bumps atoms out of a chunk of its own (its
 * first few come from a shared one, so a thread that interns a handful of
 * names and ends strands no chunk).  A chunk is addressed in 1 MiB windows:
 * ref = window << 15 | offset in the window / 32, and a chunk larger than a
 * window takes consecutive ones.  SYM_MAX_WIN windows bound the atoms of
 * one table just under 128 GiB; past it an intern fails as it does out of
 * memory.  The last window of the 2^17 a 32-bit ref could name is left
 * out: its highest refs plus the word's tag would carry into the hash
 * half of the word. */
typedef struct sym_chunk {
    struct sym_chunk* next;   /* every chunk of the table */
    size_t bytes;             /* the whole block, this header included */
    size_t used;              /* bumped by its owner (the shared one by fetch-add) */
    uint32_t win0;            /* its first window */
    uint32_t pad;
} sym_chunk_t;
_Static_assert(sizeof(sym_chunk_t) == 32, "atoms stay 32-byte aligned behind the chunk header");
#define SYM_WIN_SHIFT    20
#define SYM_WIN_BYTES    ((size_t)1 << SYM_WIN_SHIFT)
#define SYM_MAX_WIN      ((1u << 17) - 1)
#define SYM_CHUNK_MAX    ((size_t)16 << 20)   /* a thread's chunks double up to this (arena.c) */
#define SYM_SHARED_FIRST 64u                  /* atoms a thread takes from the shared chunk first */
#define SYM_SHARED_MAXSZ 1024u
static char* g_sym_win[SYM_MAX_WIN];

typedef struct {
    sym_tab_t*   root;            /* where a search starts */
    sym_tab_t*   first;           /* the oldest table: every other hangs on its chain */
    ray_t**      gen[SYM_NGEN];   /* strings, by generation */
    uint32_t     gen_cap;         /* ids the generations made so far cover */
    uint32_t     gen_growing;     /* a thread is making the next generation */
    uint32_t     mirrored[SYM_NGEN]; /* ids of a generation's lower half copied in, all set */
    uint32_t     filled;          /* no id below this is still being stored by its taker */
    uint32_t     nwin;            /* windows handed out */
    uint32_t     side_lock;       /* making a shared chunk, filling a lower half */
    sym_chunk_t* chunks;          /* every chunk */
    sym_chunk_t* shared;          /* the shared one */

    /* Large on-disk dictionaries stay mapped and are materialized by id.
     * lazy_count = number of records in the mapped file; ids in
     * [lazy_next_id, lazy_count) are still backed only by the mapping.
     * Under the lock, but lazy_count and lazy_pending, which readers load. */
    uint8_t*       lazy_map;
    size_t         lazy_size;
    uint32_t       lazy_count;
    uint32_t       lazy_next_id;
    uint32_t       lazy_pending;  /* some id below lazy_count is not loaded yet */
    const uint8_t* lazy_ptr;
    size_t         lazy_remaining;

    /* The number of ids taken, on a line of its own: every new name writes
     * it, every lookup reads the fields above. */
    _Alignas(64) uint32_t count;
} sym_table_t;

static sym_table_t g_sym;
static _Atomic(bool) g_sym_inited = false;

/* Spinlock for the blocking paths (the top of the file).  On its own
 * 64-byte line (Ruling 8-2: a lock sharing a line with g_sym or
 * g_sym_inited turns every acquire into an invalidation of the line every
 * reader needs). */
static struct {
    _Alignas(64) _Atomic(int) v;
    char pad[64 - sizeof(_Atomic(int))];
} g_sym_lock_line;
_Static_assert(sizeof(g_sym_lock_line) == 64, "the symbol lock fills its line");
static inline void sym_lock(void) {
    while (atomic_exchange_explicit(&g_sym_lock_line.v, 1, memory_order_acquire)) {
        RAY_CPU_RELAX();
    }
}
static inline void sym_unlock(void) {
    atomic_store_explicit(&g_sym_lock_line.v, 0, memory_order_release);
}

/* Set on this thread by ray_sym_freeze: an intern of a name not in the
 * table fails (-1) and adds nothing. */
static _Thread_local bool g_sym_frozen;

/* Set once the table holds a name with a NUL byte (one read back from
 * storage, sym.h); cleared only by ray_sym_init.  Stored before such a
 * name is published (sym_intern_new, sym_lazy_materialize_to_locked): every
 * way to reach an atom (a hash word, a strings[] slot, an id word) is an
 * acquire load of a store made after it.  See ray_sym_nul_seen. */
static _Atomic(bool) g_sym_nul_seen;

bool ray_sym_nul_seen(void) {
    return atomic_load_explicit(&g_sym_nul_seen, memory_order_acquire);
}

static _Atomic uint64_t g_sym_epoch_ctr = 0;
/* Counts the tables made: a thread's chunk belongs to one of them. */
static _Atomic uint64_t g_sym_life = 0;

uint64_t ray_sym_epoch(void) {
    return atomic_load_explicit(&g_sym_epoch_ctr, memory_order_acquire);
}

#define SYM_LOAD(p)        __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define SYM_STORE(p, v)    __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define SYM_CAS(p, e, v)   __atomic_compare_exchange_n((p), (e), (v), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

uintptr_t ray_sym_test_lock_addr(void)   { return (uintptr_t)&g_sym_lock_line.v; }
uintptr_t ray_sym_test_table_addr(void)  { return (uintptr_t)&g_sym; }
size_t    ray_sym_test_table_size(void)  { return sizeof g_sym; }
size_t    ray_sym_test_arena_chunks(void) {
    size_t n = 0;
    for (sym_chunk_t* c = SYM_LOAD(&g_sym.chunks); c; c = c->next) n++;
    return n;
}
uintptr_t ray_sym_test_inited_addr(void) { return (uintptr_t)&g_sym_inited; }
/* Sets the file size from which ray_sym_load maps lazily; 0 restores the default. */
void      ray_sym_test_set_lazy_min_bytes(size_t bytes) { g_lazy_load_min_bytes = bytes ? bytes : SYM_LAZY_LOAD_MIN_BYTES; }

/* --------------------------------------------------------------------------
 * Atom chunks
 * -------------------------------------------------------------------------- */

/* This thread's chunk.  `epoch` ties it to the table it was made for: after
 * ray_sym_destroy the chunk is gone. */
static _Thread_local struct {
    sym_chunk_t* c;
    uint64_t     epoch;
    size_t       next_bytes;
    uint32_t     nshared;
} tl_sym;

static inline uint32_t sym_ref(const sym_chunk_t* c, const void* atom) {
    size_t off = (size_t)((const char*)atom - (const char*)c);
    return ((c->win0 + (uint32_t)(off >> SYM_WIN_SHIFT)) << 15) |
           (uint32_t)((off & (SYM_WIN_BYTES - 1)) >> 5);
}
static inline uint64_t sym_word(const sym_chunk_t* c, const void* atom, uint32_t hash) {
    return ((uint64_t)hash << 32) | ((uint64_t)sym_ref(c, atom) + 2);
}
static inline ray_t* sym_word_atom(uint64_t w) {
    uint32_t ref = (uint32_t)w - 2;
    return (ray_t*)(void*)(__atomic_load_n(&g_sym_win[ref >> 15], __ATOMIC_RELAXED) +
                           ((size_t)(ref & 0x7FFF) << 5));
}

static inline void sym_side_lock(void) {
    while (__atomic_exchange_n(&g_sym.side_lock, 1, __ATOMIC_ACQUIRE)) RAY_CPU_RELAX();
}
static inline void sym_side_unlock(void) { __atomic_store_n(&g_sym.side_lock, 0, __ATOMIC_RELEASE); }

/* Make `storage` (a ray_sys_alloc block of `bytes`) a chunk of the table:
 * give it its windows and link it.  false when no window is left. */
static bool sym_chunk_adopt(void* storage, size_t bytes) {
    sym_chunk_t* c = storage;
    uint32_t nw = (uint32_t)((bytes + SYM_WIN_BYTES - 1) >> SYM_WIN_SHIFT);
    uint32_t w0 = __atomic_fetch_add(&g_sym.nwin, nw, __ATOMIC_SEQ_CST);
    if (w0 > SYM_MAX_WIN || nw > SYM_MAX_WIN - w0) {
        __atomic_fetch_sub(&g_sym.nwin, nw, __ATOMIC_SEQ_CST);
        return false;
    }
    c->bytes = bytes;
    c->used = sizeof(sym_chunk_t);
    c->win0 = w0;
    for (uint32_t i = 0; i < nw; i++)
        SYM_STORE(&g_sym_win[w0 + i], (char*)storage + ((size_t)i << SYM_WIN_SHIFT));
    sym_chunk_t* head = SYM_LOAD(&g_sym.chunks);
    do { c->next = head; } while (!SYM_CAS(&g_sym.chunks, &head, c));
    return true;
}

static sym_chunk_t* sym_chunk_new(size_t bytes) {
    if (bytes > (size_t)SYM_MAX_WIN << SYM_WIN_SHIFT) return NULL;
    void* p = ray_sys_alloc(bytes);
    if (!p) return NULL;
    if (!sym_chunk_adopt(p, bytes)) { ray_sys_free(p); return NULL; }
    return p;
}

static inline void sym_tl_check(void) {
    uint64_t ep = atomic_load_explicit(&g_sym_life, memory_order_relaxed);
    if (RAY_UNLIKELY(tl_sym.epoch != ep)) {
        tl_sym.c = NULL;
        tl_sym.epoch = ep;
        tl_sym.next_bytes = SYM_WIN_BYTES;
        tl_sym.nshared = 0;
    }
}

/* Bytes the next chunk of this thread takes to hold `need` (arena.c's rule:
 * room for the request and a default chunk's worth after it). */
static size_t sym_chunk_bytes_for(size_t need) {
    sym_tl_check();
    size_t cap = tl_sym.next_bytes;
    if (need > cap / 2) {
        size_t want = (need + 31) & ~(size_t)31;
        if (want > SIZE_MAX - cap) return 0;
        cap = want + cap;
    }
    return cap;
}
static void sym_chunk_take(sym_chunk_t* c) {
    tl_sym.c = c;
    if (tl_sym.next_bytes < SYM_CHUNK_MAX) tl_sym.next_bytes *= 2;
}

/* The calling thread gets a chunk of its own now: the thread that makes the
 * table, whose names then fit "this thread's chunk" from the start
 * (ray_sym_publish_values charges a reader only for a chunk it has to add). */
static bool sym_chunk_own(void) {
    sym_tl_check();
    if (tl_sym.c) return true;
    sym_chunk_t* c = sym_chunk_new(tl_sym.next_bytes);
    if (!c) return false;
    sym_chunk_take(c);
    return true;
}

/* `sz` bytes (a multiple of 32) for an atom or a segment block, and the
 * chunk they are in.  NULL when out of memory or of windows. */
static void* sym_alloc(size_t sz, sym_chunk_t** out) {
    sym_tl_check();
    sym_chunk_t* c = tl_sym.c;
    if (c && c->bytes - c->used >= sz) {
        void* p = (char*)c + c->used;
        __atomic_store_n(&c->used, c->used + sz, __ATOMIC_RELAXED);
        *out = c;
        return p;
    }
    if (!c && tl_sym.nshared < SYM_SHARED_FIRST && sz <= SYM_SHARED_MAXSZ) {
        for (;;) {
            sym_chunk_t* s = SYM_LOAD(&g_sym.shared);
            if (s) {
                size_t off = __atomic_fetch_add(&s->used, sz, __ATOMIC_SEQ_CST);
                if (off <= s->bytes && s->bytes - off >= sz) {
                    tl_sym.nshared++;
                    *out = s;
                    return (char*)s + off;
                }
            }
            /* full, or none yet: one thread makes the next */
            sym_side_lock();
            if (SYM_LOAD(&g_sym.shared) == s) {
                sym_chunk_t* ns = sym_chunk_new(SYM_WIN_BYTES);
                if (!ns) { sym_side_unlock(); return NULL; }
                SYM_STORE(&g_sym.shared, ns);
            }
            sym_side_unlock();
        }
    }
    size_t bytes = sym_chunk_bytes_for(sz + sizeof(sym_chunk_t));
    if (!bytes) return NULL;
    c = sym_chunk_new(bytes);
    if (!c) return NULL;
    sym_chunk_take(c);
    void* p = (char*)c + c->used;
    __atomic_store_n(&c->used, c->used + sz, __ATOMIC_RELAXED);
    *out = c;
    return p;
}
/* Give back the last allocation, if it is still this thread's last. */
static void sym_alloc_undo(sym_chunk_t* c, void* p, size_t sz) {
    if (c && c == tl_sym.c && (char*)c + c->used == (char*)p + sz)
        __atomic_store_n(&c->used, c->used - sz, __ATOMIC_RELAXED);
}
/* Free bytes of this thread's chunk. */
static size_t sym_alloc_room(void) {
    sym_tl_check();
    return tl_sym.c ? tl_sym.c->bytes - tl_sym.c->used : 0;
}

/* --------------------------------------------------------------------------
 * Generations of strings[]
 * -------------------------------------------------------------------------- */

static inline uint32_t sym_gen_of(uint32_t id) {
    return 31u - (uint32_t)__builtin_clz((id >> 7) | 1u);
}
static inline uint32_t sym_gen_ids(uint32_t k) { return (uint32_t)256 << k; }
static inline size_t sym_gen_bytes(uint32_t k) {
    size_t ids = (size_t)256 << k;
    return ids * sizeof(ray_t*) + ids / 8;     /* slots, then the dotted bitmap */
}
/* The slot of an id in its own generation, NULL when that is not made. */
static inline ray_t** sym_slot(uint32_t id) {
    ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of(id)]);
    return g ? g + id : NULL;
}
static inline uint64_t* sym_dot_word(ray_t** g, uint32_t k, uint32_t id) {
    return (uint64_t*)(void*)(g + ((size_t)256 << k)) + (id >> 6);
}

/* Generation k, made by the caller, becomes the table's unless another
 * thread's already is (the caller's is then returned: true = installed). */
static bool sym_gen_install(uint32_t k, ray_t** p) {
    ray_t** none = NULL;
    bool mine = SYM_CAS(&g_sym.gen[k], &none, p);
    uint32_t cap = SYM_LOAD(&g_sym.gen_cap);
    while (cap < sym_gen_ids(k) && !SYM_CAS(&g_sym.gen_cap, &cap, sym_gen_ids(k))) {}
    return mine;
}
/* The generations cover every id below `upto`.  false = out of memory. */
static bool sym_ids_reserve(uint64_t upto) {
    if (upto > SYM_ID_LIMIT) upto = SYM_ID_LIMIT;
    for (;;) {
        uint32_t cap = SYM_LOAD(&g_sym.gen_cap);
        if (upto <= cap) return true;
        uint32_t k = cap ? sym_gen_of(cap) : 0;
        ray_t** p = (ray_t**)ray_sys_alloc(sym_gen_bytes(k));
        if (!p) {
            /* another thread may have made it meanwhile */
            if (SYM_LOAD(&g_sym.gen_cap) > cap) continue;
            return false;
        }
        if (!sym_gen_install(k, p)) ray_sys_free(p);
    }
}
/* Room for `need` more ids after count `c`, SYM_SLACK ahead.  One thread
 * makes the next generation; the others go on while half the slack is
 * left, so two seldom map the same generation at once, and when they do
 * the install keeps one and the other is freed. */
static bool sym_ids_room(uint32_t c, uint32_t need) {
    uint64_t want = (uint64_t)c + need + SYM_SLACK;
    if (RAY_LIKELY(want <= SYM_LOAD(&g_sym.gen_cap))) return true;
    if (want > SYM_ID_LIMIT) {
        if ((uint64_t)c + need > SYM_ID_LIMIT) return false;
        want = SYM_ID_LIMIT;
        if (want <= SYM_LOAD(&g_sym.gen_cap)) return true;
    }
    if (__atomic_exchange_n(&g_sym.gen_growing, 1, __ATOMIC_ACQ_REL) != 0 &&
        (uint64_t)c + need + SYM_SLACK / 2 <= SYM_LOAD(&g_sym.gen_cap))
        return true;
    bool ok = sym_ids_reserve(want);
    SYM_STORE(&g_sym.gen_growing, 0);
    return ok;
}

/* --------------------------------------------------------------------------
 * Hash tables
 * -------------------------------------------------------------------------- */

static size_t sym_tab_bytes(uint32_t cap) {
    uint32_t nch = (cap + SYM_MIG_CHUNK - 1) / SYM_MIG_CHUNK;
    return sizeof(sym_tab_t) + (size_t)cap * sizeof(uint64_t) + nch;
}
/* `t`: a zeroed block of sym_tab_bytes(cap). */
static sym_tab_t* sym_tab_init(void* block, uint32_t cap) {
    sym_tab_t* t = block;
    t->cap = cap;
    t->mask = cap - 1;
    t->nchunks = (cap + SYM_MIG_CHUNK - 1) / SYM_MIG_CHUNK;
    t->moved = (uint8_t*)block + sizeof(sym_tab_t) + (size_t)cap * sizeof(uint64_t);
    return t;
}
static bool g_sym_test_no_tables;
void ray_sym_test_refuse_tables(bool on) { g_sym_test_no_tables = on; }
static sym_tab_t* sym_tab_new(uint32_t cap) {
    if (RAY_UNLIKELY(g_sym_test_no_tables)) return NULL;
    void* p = ray_sys_alloc(sym_tab_bytes(cap));   /* a fresh mapping reads as zero */
    return p ? sym_tab_init(p, cap) : NULL;
}
static sym_tab_t* sym_tab_newest(void) {
    sym_tab_t* t = SYM_LOAD(&g_sym.root);
    for (sym_tab_t* n; (n = SYM_LOAD(&t->next)); ) t = n;
    return t;
}
/* The table after t, made with `cap` slots if there is none.  NULL = out
 * of memory with none made by anyone. */
static sym_tab_t* sym_tab_link(sym_tab_t* t, uint32_t cap) {
    sym_tab_t* n = SYM_LOAD(&t->next);
    if (n) return n;
    sym_tab_t* nt = sym_tab_new(cap);
    if (!nt) return SYM_LOAD(&t->next);
    if (SYM_CAS(&t->next, &n, nt)) return nt;
    ray_sys_free(nt);
    return n;
}
static sym_tab_t* sym_tab_next_forced(sym_tab_t* t) {
    sym_tab_t* n = SYM_LOAD(&t->next);
    if (n) return n;
    if (t->cap >= 0x80000000u) return NULL;
    return sym_tab_link(t, t->cap * 2);
}

static inline bool sym_atom_is(ray_t* e, const char* str, size_t len) {
    return ray_str_len(e) == len && memcmp(ray_str_ptr(e), str, len) == 0;
}

/* The atom of `str` in the chain from t, or, when there is none: NULL
 * (word == 0), or `mine` after its `word` was put into the first empty slot
 * of the chain (NULL then means out of memory: the table was full and no
 * next one could be made).
 *
 * A sealed slot ends a table for this chain: the search goes on in the
 * next.  So does a chain that wraps the whole table without an empty or
 * sealed slot: words never change, so every search for this name comes to
 * that same end. */
static ray_t* sym_probe(sym_tab_t* t, uint32_t hash, const char* str, size_t len,
                        ray_t* mine, uint64_t word) {
    for (;;) {
        uint32_t home = hash & t->mask, i = home;
        for (;;) {
            uint64_t w = SYM_LOAD(&t->slots[i]);
            if (w == SYM_W_EMPTY) {
                if (!word) return NULL;
                if (SYM_CAS(&t->slots[i], &w, word)) return mine;
            }
            if (w == SYM_W_SEALED) break;
            if ((uint32_t)(w >> 32) == hash) {
                ray_t* e = sym_word_atom(w);
                if (sym_atom_is(e, str, len)) return e;
            }
            i = (i + 1) & t->mask;
            if (RAY_UNLIKELY(i == home)) {
                if (word) { if (!sym_tab_next_forced(t)) return NULL; }
                else if (!SYM_LOAD(&t->next)) return NULL;
                break;
            }
        }
        t = SYM_LOAD(&t->next);
    }
}
static inline ray_t* sym_lookup(uint32_t hash, const char* str, size_t len) {
    return sym_probe(SYM_LOAD(&g_sym.root), hash, str, len, NULL, 0);
}

/* Put a word into the chain from t unless it is there: the copy of a
 * moved slot (any number of threads may copy the same one), and the entry
 * of a name loaded from a mapped file.  false = out of memory (full table,
 * no next). */
static bool sym_insert_word(sym_tab_t* t, uint64_t word) {
    uint32_t hash = (uint32_t)(word >> 32);
    for (;;) {
        uint32_t home = hash & t->mask, i = home;
        for (;;) {
            uint64_t w = SYM_LOAD(&t->slots[i]);
            if (w == SYM_W_EMPTY && SYM_CAS(&t->slots[i], &w, word)) return true;
            if (w == word) return true;
            if (w == SYM_W_SEALED) break;
            i = (i + 1) & t->mask;
            if (RAY_UNLIKELY(i == home)) { if (!sym_tab_next_forced(t)) return false; break; }
        }
        t = SYM_LOAD(&t->next);
    }
}

/* Move chunk `ci` of t into nt: seal its empty slots, copy its words. */
static void sym_migrate_chunk(sym_tab_t* t, sym_tab_t* nt, uint32_t ci) {
    uint64_t words[SYM_MIG_CHUNK];
    uint32_t n = 0, base = ci * SYM_MIG_CHUNK, end = base + SYM_MIG_CHUNK;
    if (end > t->cap) end = t->cap;
    for (uint32_t i = base; i < end; i++) {
        uint64_t w = SYM_LOAD(&t->slots[i]);
        if (w == SYM_W_EMPTY && SYM_CAS(&t->slots[i], &w, SYM_W_SEALED)) continue;
        if (w == SYM_W_SEALED) continue;
        words[n++] = w;
    }
    for (uint32_t j = 0; j < n; j++)
        if (!sym_insert_word(nt, words[j])) return;   /* out of memory: not moved, tried again */
    if (__atomic_exchange_n(&t->moved[ci], 1, __ATOMIC_ACQ_REL) == 0)
        __atomic_fetch_add(&t->done, 1, __ATOMIC_SEQ_CST);
}
/* One step of moving the root table on: a chunk no thread has taken, or,
 * when all are taken, one not finished (its mover may have stalled; the
 * copy can be made twice).  The root moves when all are done. */
static void sym_help(void) {
    sym_tab_t* t = SYM_LOAD(&g_sym.root);
    sym_tab_t* nt = SYM_LOAD(&t->next);
    if (!nt) return;
    uint32_t ci = __atomic_load_n(&t->claim, __ATOMIC_RELAXED);
    if (ci < t->nchunks) ci = __atomic_fetch_add(&t->claim, 1, __ATOMIC_SEQ_CST);
    if (ci < t->nchunks) {
        sym_migrate_chunk(t, nt, ci);
    } else if (SYM_LOAD(&t->done) < t->nchunks) {
        for (uint32_t j = 0; j < t->nchunks; j++)
            if (!__atomic_load_n(&t->moved[j], __ATOMIC_RELAXED)) { sym_migrate_chunk(t, nt, j); break; }
    }
    if (SYM_LOAD(&t->done) >= t->nchunks) (void)SYM_CAS(&g_sym.root, &t, nt);
}
/* The newest table gets a next one when `c` names fill 5/8 of it.  One
 * thread makes it; the others go on inserting and make one themselves only
 * when the table is nearly full. */
static void sym_maybe_grow(uint64_t c) {
    sym_tab_t* t = sym_tab_newest();
    if (RAY_LIKELY(c * 8 < (uint64_t)t->cap * 5)) return;
    if (t->cap >= 0x80000000u) return;
    if (__atomic_exchange_n(&t->growing, 1, __ATOMIC_ACQ_REL) != 0 &&
        c * 16 < (uint64_t)t->cap * 15)
        return;
    (void)sym_tab_link(t, t->cap * 2);
}
/* The hash holds `target` names below 5/8 full, moved over whole.  false =
 * out of memory. */
static bool sym_hash_reserve(uint64_t target) {
    for (;;) {
        sym_tab_t* t = sym_tab_newest();
        if (target * 8 < (uint64_t)t->cap * 5) break;
        uint32_t cap = t->cap;
        while (target * 8 >= (uint64_t)cap * 5) {
            if (cap >= 0x80000000u) return false;
            cap *= 2;
        }
        if (!sym_tab_link(t, cap)) return false;
    }
    while (SYM_LOAD(&SYM_LOAD(&g_sym.root)->next)) sym_help();
    return true;
}

/* --------------------------------------------------------------------------
 * Ids
 * -------------------------------------------------------------------------- */

static inline uint32_t sym_count_now(void) {
    uint32_t c = SYM_LOAD(&g_sym.count);
    return c > SYM_ID_LIMIT ? SYM_ID_LIMIT : c;
}

/* The id of a name this thread's CAS just put into the hash: taken, its
 * slot filled, its dotted bit set, then published in the atom (the top of
 * the file).  -1 when no id is left. */
static void (*g_sym_test_assign_gap)(uint32_t id);
void ray_sym_test_assign_gap(void (*fn)(uint32_t id)) { g_sym_test_assign_gap = fn; }
static int64_t sym_assign(ray_t* e, bool dotted) {
    uint32_t n = __atomic_fetch_add(&g_sym.count, 1, __ATOMIC_SEQ_CST);
    if (RAY_UNLIKELY(n >= SYM_ID_LIMIT)) {
        SYM_STORE(sym_idw(e), SYM_ID_DEAD);
        return -1;
    }
    uint32_t k = sym_gen_of(n);
    ray_t** g;
    /* sym_ids_room made the generation ahead of the count; only more than
     * SYM_SLACK ids taken since by other threads leave it to be made here */
    while (RAY_UNLIKELY(!(g = SYM_LOAD(&g_sym.gen[k]))))
        if (!sym_ids_reserve((uint64_t)n + 1)) SYM_YIELD();
    SYM_STORE(&g[n], e);
    if (dotted) __atomic_fetch_or(sym_dot_word(g, k, n), (uint64_t)1 << (n & 63), __ATOMIC_SEQ_CST);
    if (RAY_UNLIKELY(g_sym_test_assign_gap != NULL)) g_sym_test_assign_gap(n);
    SYM_STORE(sym_idw(e), n | SYM_ID_FINAL);
    return (int64_t)n;
}
/* The id of a name found in the hash; one another thread is giving its id
 * right now is waited for. */
static int64_t sym_entry_wait(ray_t* e) {
    for (uint32_t spins = 0;; spins++) {
        uint32_t v = SYM_LOAD(sym_idw(e));
        if (v & SYM_ID_FINAL) return (int64_t)(v & ~SYM_ID_FINAL);
        if (v == SYM_ID_DEAD) return -1;
        if ((spins & 255) == 255) SYM_YIELD(); else RAY_CPU_RELAX();
    }
}
static inline int64_t sym_entry_id(ray_t* e) {
    uint32_t v = SYM_LOAD(sym_idw(e));
    if (RAY_LIKELY(v & SYM_ID_FINAL)) return (int64_t)(v & ~SYM_ID_FINAL);
    return sym_entry_wait(e);
}

/* --------------------------------------------------------------------------
 * ray_sym_init
 * -------------------------------------------------------------------------- */

static bool sym_lazy_materialize_to_locked(uint32_t target_id);
static int64_t sym_intern_h(uint32_t hash, const char* str, size_t len, int flags);
#define SYM_F_LAZY 1   /* a name not found is looked for in the mapped file's names */
#define SYM_F_SEGS 2   /* the name's dotted data is made */
#define SYM_F_FILE 4   /* a name a symbol file holds: one with a NUL byte enters (sym.h) */
#define SYM_F_NUL  8   /* the new name holds a NUL byte, admitted (sym_intern_new) */

/* Free everything the table holds and zero it. */
static void sym_free_all(void) {
    if (g_sym.lazy_map) ray_vm_unmap_file(g_sym.lazy_map, g_sym.lazy_size);
    for (sym_tab_t* t = g_sym.first; t; ) {
        sym_tab_t* n = t->next;
        ray_sys_free(t);
        t = n;
    }
    for (uint32_t k = 0; k < SYM_NGEN; k++)
        if (g_sym.gen[k]) ray_sys_free(g_sym.gen[k]);
    for (sym_chunk_t* c = g_sym.chunks; c; ) {
        sym_chunk_t* n = c->next;
        ray_sys_free(c);
        c = n;
    }
    memset(&g_sym, 0, sizeof(g_sym));
}

ray_err_t ray_sym_init(void) {
    atomic_fetch_add_explicit(&g_sym_epoch_ctr, 1, memory_order_release);
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&g_sym_inited, &expected, true,
            memory_order_acq_rel, memory_order_acquire))
        return RAY_OK; /* already initialized by another thread */
    atomic_store_explicit(&g_sym_nul_seen, false, memory_order_relaxed);   /* a new table */

    /* RAY_SYM_AUDIT: cache the env check once (the hot ray_sym_vec_cell
     * inline branches on the cached byte, never on getenv). */
    ray_g_sym_audit = ray_env_flag("RAY_SYM_AUDIT") ? 1 : 0;
    atomic_fetch_add_explicit(&g_sym_life, 1, memory_order_release);

    g_sym.first = sym_tab_new(SYM_INIT_CAP);
    SYM_STORE(&g_sym.root, g_sym.first);
    /* Reserve sym ID 0 as the empty string.  This makes the empty
     * symbol the canonical "no value" representation for SYM columns:
     * a missing CSV cell, a null-marked SYM atom, and an explicit ""
     * literal all collapse to ID 0.  SYM columns therefore never need
     * a parallel null bitmap or HAS_NULLS flag to identify null cells.  Done before
     * returning so every subsequent intern observes ID 0 as taken. */
    if (!g_sym.first || !sym_ids_reserve(SYM_SLACK) || !sym_chunk_own() ||
        sym_intern_h((uint32_t)ray_hash_bytes("", 0), "", 0, SYM_F_LAZY | SYM_F_SEGS) != 0) {
        sym_free_all();
        atomic_store_explicit(&g_sym_inited, false, memory_order_release);
        return RAY_ERR_OOM;
    }

    /* g_sym_inited already set to true by CAS above */
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * ray_sym_destroy
 * -------------------------------------------------------------------------- */

void ray_sym_destroy(void) {
    atomic_fetch_add_explicit(&g_sym_epoch_ctr, 1, memory_order_release);
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return;
    /* the next table assigns ids afresh: no translation into or out of
     * this one may survive it (a FILE domain its holders keep does) */
    ray_sym_domain_xlat_reset();

    /* Every atom, segment block, generation and table goes: nothing the
     * table gave out is valid after this (include/rayforce.h). */
    sym_free_all();
    atomic_store_explicit(&g_sym_inited, false, memory_order_release);
}

/* --------------------------------------------------------------------------
 * Dotted names
 * -------------------------------------------------------------------------- */

static bool sym_split_dotted(const char* str, size_t len, uint8_t* nsegs,
                             size_t* offs, size_t* lens);

/* The segments of one dotted name on their way into the table. */
typedef struct {
    uint8_t      n;
    size_t       off[255], len[255];
    uint32_t     hash[255];
    ray_t*       e[255];      /* the segment's atom: found, or built here */
    sym_chunk_t* ch[255];     /* the chunk of one built here, NULL for one found */
    void*        block;       /* the name's segment block */
    sym_chunk_t* block_ch;
    size_t       block_bytes;
} sym_segplan_t;

static void sym_segs_undo(sym_segplan_t* p, const char* str, int built) {
    if (p->block) sym_alloc_undo(p->block_ch, p->block, p->block_bytes);
    for (int k = built - 1; k >= 0; k--) {
        if (!p->ch[k]) continue;
        size_t bytes = ray_arena_str_bytes(p->len[k]);
        /* a long name's atom sits at the end of its bytes */
        void* at = (char*)p->e[k] + 32 - bytes;
        (void)str;
        sym_alloc_undo(p->ch[k], at, bytes);
    }
}
/* Look every segment up, build the atoms of those not in the table, and the
 * segment block.  Nothing is in the table yet.  false = out of memory, or a
 * segment would be a new name on a thread that may add none
 * (ray_sym_freeze); what was built is given back. */
static bool sym_segs_prepare(sym_segplan_t* p, const char* str) {
    p->block = NULL;
    for (int k = 0; k < p->n; k++) {
        p->hash[k] = (uint32_t)ray_hash_bytes(str + p->off[k], p->len[k]);
        p->e[k] = sym_lookup(p->hash[k], str + p->off[k], p->len[k]);
        p->ch[k] = NULL;
    }
    for (int k = 0; k < p->n; k++) {
        if (p->e[k]) continue;
        void* at = g_sym_frozen ? NULL : sym_alloc(ray_arena_str_bytes(p->len[k]), &p->ch[k]);
        if (!at) { p->ch[k] = NULL; sym_segs_undo(p, str, k); return false; }
        p->e[k] = ray_arena_str_at(at, str + p->off[k], p->len[k]);
        *sym_segw(p->e[k]) = SYM_SEG_PLAIN;    /* a segment has no dot in it */
    }
    p->block_bytes = ((size_t)32 + (size_t)p->n * sizeof(int64_t) + 31) & ~(size_t)31;
    p->block = sym_alloc(p->block_bytes, &p->block_ch);
    if (!p->block) { sym_segs_undo(p, str, p->n); return false; }
    memset(p->block, 0, 32);
    *(int64_t*)p->block = p->n;
    return true;
}
/* Put the built segments into the table and write every segment's id into
 * the block.  false = out of memory or of ids. */
static bool sym_segs_commit(sym_segplan_t* p, const char* str) {
    int64_t* ids = (int64_t*)(void*)((char*)p->block + 32);
    for (int k = 0; k < p->n; k++) {
        ray_t* e = p->e[k];
        int64_t id;
        if (p->ch[k]) {
            e = sym_probe(SYM_LOAD(&g_sym.root), p->hash[k], str + p->off[k], p->len[k],
                          p->e[k], sym_word(p->ch[k], p->e[k], p->hash[k]));
            if (!e) return false;
            if (e == p->e[k]) {
                id = sym_assign(e, false);
                if (id >= 0) { sym_maybe_grow((uint64_t)id); sym_help(); }
            } else {
                id = sym_entry_id(e);      /* another thread, or an earlier segment of this name */
            }
        } else {
            id = sym_entry_id(e);
        }
        if (id < 0) return false;
        ids[k] = id;
    }
    return true;
}

/* Make the dotted data of a name already in the table (interned by
 * ray_sym_intern_no_split, or loaded from a file): its segments are
 * interned, its block made, and the segments word of its atom set once, by
 * whichever thread gets there first.  false only when out of memory or
 * frozen; the word then stays 0 and a later intern tries again.  A
 * segment's NUL byte is its name's, which marked the table (g_sym_nul_seen)
 * before that name entered.  Out of line, as sym_intern_new: its plan is
 * 9 KB of stack, which inlined would be reserved by every sym_intern_h, a
 * lookup that finds its name included (#3489). */
static __attribute__((noinline)) bool sym_cache_segments(ray_t* e, uint32_t id, const char* str, size_t len) {
    if (SYM_LOAD(sym_segw(e)) != 0) return true;
    sym_segplan_t p;
    uint64_t none = 0;
    if (!len || !memchr(str, '.', len) || !sym_split_dotted(str, len, &p.n, p.off, p.len)) {
        (void)SYM_CAS(sym_segw(e), &none, SYM_SEG_PLAIN);
        return true;
    }
    uint32_t c = sym_count_now();
    if (!sym_segs_prepare(&p, str)) return false;
    if (!sym_ids_room(c, p.n)) { sym_segs_undo(&p, str, p.n); return false; }
    if (!sym_segs_commit(&p, str)) return false;
    if (!SYM_CAS(sym_segw(e), &none, (uint64_t)(uintptr_t)p.block)) {
        sym_alloc_undo(p.block_ch, p.block, p.block_bytes);   /* another thread's block is in */
        return true;
    }
    ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of(id)]);
    __atomic_fetch_or(sym_dot_word(g, sym_gen_of(id), id), (uint64_t)1 << (id & 63), __ATOMIC_SEQ_CST);
    return true;
}

/* --------------------------------------------------------------------------
 * Interning
 *
 * A new name is built before it is shown: its atom, and for a dotted name
 * the atoms of its new segments and its segment block, are allocated first,
 * and the generations are made to cover the ids, so a failure so far leaves
 * the table as it was.  Then the segments go in (lower ids, as ever), the
 * block is attached to the name's atom, and the name goes in last: a name
 * found in the table has its dotted data.
 * -------------------------------------------------------------------------- */

/* A dotted name's own frame holds its plan (sym_segplan_t, 9 KB), out of
 * line so sym_intern_new, and so every new name without a dot, reserves
 * none of it: on a small thread that frame is the whole margin left to the
 * caller's stack check (#3645).  *plain = the name does not split (a
 * trailing or empty segment, more than 255) and is interned whole. */
static __attribute__((noinline)) int64_t sym_intern_new_dotted(uint32_t hash, const char* str,
                                                               size_t len, bool* plain) {
    sym_segplan_t plan, *p = &plan;
    if (!sym_split_dotted(str, len, &p->n, p->off, p->len)) { *plain = true; return -1; }
    uint32_t c = sym_count_now();
    sym_chunk_t* mc;
    size_t mbytes = ray_arena_str_bytes(len);
    void* at = sym_alloc(mbytes, &mc);
    if (!at) return -1;
    ray_t* me = ray_arena_str_at(at, str, len);
    if (!sym_segs_prepare(p, str)) { sym_alloc_undo(mc, at, mbytes); return -1; }
    if (!sym_ids_room(c, (uint32_t)p->n + 1)) {
        sym_segs_undo(p, str, p->n);
        sym_alloc_undo(mc, at, mbytes);
        return -1;
    }
    if (!sym_segs_commit(p, str)) return -1;
    *sym_segw(me) = (uint64_t)(uintptr_t)p->block;
    ray_t* e = sym_probe(SYM_LOAD(&g_sym.root), hash, str, len, me, sym_word(mc, me, hash));
    if (!e) return -1;
    if (e != me) {                        /* another thread interned it meanwhile */
        int64_t id = sym_entry_id(e);
        if (id >= 0) (void)sym_cache_segments(e, (uint32_t)id, str, len);
        return id;
    }
    int64_t id = sym_assign(me, true);
    if (id >= 0) { sym_maybe_grow((uint64_t)id); sym_help(); }
    return id;
}

/* Out of line: a new name's work stays off sym_intern_h's frame, so a
 * lookup that finds its name takes little of a small thread's stack
 * (#3489); a dotted name's plan is in sym_intern_new_dotted's (#3645). */
static __attribute__((noinline)) int64_t sym_intern_new(uint32_t hash, const char* str, size_t len, int flags) {
    uint32_t c = SYM_LOAD(&g_sym.count);
    if (RAY_UNLIKELY(c >= SYM_ID_LIMIT)) return -1;   /* never a private id (sym.h) */
    /* A name with a NUL byte (admitted by sym_intern_h) marks the table
     * before anything of it, its segments included, is put in the hash. */
    if (RAY_UNLIKELY(flags & SYM_F_NUL))
        atomic_store_explicit(&g_sym_nul_seen, true, memory_order_release);
    if ((flags & SYM_F_SEGS) && len && memchr(str, '.', len)) {
        bool plain = false;
        int64_t id = sym_intern_new_dotted(hash, str, len, &plain);
        if (!plain) return id;
    }
    if (!sym_ids_room(c, 1)) return -1;
    sym_chunk_t* mc;
    size_t mbytes = ray_arena_str_bytes(len);
    void* at = sym_alloc(mbytes, &mc);
    if (!at) return -1;
    ray_t* me = ray_arena_str_at(at, str, len);
    *sym_segw(me) = (flags & SYM_F_SEGS) ? SYM_SEG_PLAIN : 0;
    ray_t* e = sym_probe(SYM_LOAD(&g_sym.root), hash, str, len, me, sym_word(mc, me, hash));
    if (e != me) {
        sym_alloc_undo(mc, at, mbytes);   /* never shown: the bytes go back */
        if (!e) return -1;
        int64_t id = sym_entry_id(e);     /* another thread interned it meanwhile */
        if (id >= 0 && (flags & SYM_F_SEGS)) (void)sym_cache_segments(e, (uint32_t)id, str, len);
        return id;
    }
    int64_t id = sym_assign(me, false);
    if (id >= 0) { sym_maybe_grow((uint64_t)id); sym_help(); }
    return id;
}

/* Load every name the mapped file still backs.  false: a name could not be
 * loaded. */
static bool sym_lazy_load_all(void) {
    sym_lock();
    bool ok = !g_sym.lazy_map || g_sym.lazy_next_id >= g_sym.lazy_count ||
              sym_lazy_materialize_to_locked(g_sym.lazy_count - 1);
    sym_unlock();
    return ok;
}

static int64_t sym_intern_h(uint32_t hash, const char* str, size_t len, int flags) {
    ray_t* e = sym_lookup(hash, str, len);
    if (!e && (flags & SYM_F_LAZY) && RAY_UNLIKELY(SYM_LOAD(&g_sym.lazy_pending))) {
        if (!sym_lazy_load_all()) return -1;
        e = sym_lookup(hash, str, len);
    }
    if (e) {
        int64_t id = sym_entry_id(e);
        /* a name interned without its dotted data gets it here; out of
         * memory is tolerated (the word stays 0, a later intern retries) */
        if ((flags & SYM_F_SEGS) && id >= 0 && RAY_UNLIKELY(SYM_LOAD(sym_segw(e)) == 0))
            (void)sym_cache_segments(e, (uint32_t)id, str, len);
        return id;
    }
    if (g_sym_frozen) return -1;
    /* no new name with a NUL byte (sym.h); a symbol file's names load as
     * written, so one saved before the rule still opens */
    if (RAY_UNLIKELY(ray_sym_has_nul(str, len))) {
        if (!(flags & SYM_F_FILE)) return -1;
        flags |= SYM_F_NUL;
    }
    return sym_intern_new(hash, str, len, flags);
}

int64_t ray_sym_intern(const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    return sym_intern_h((uint32_t)ray_hash_bytes(str, len), str, len, SYM_F_LAZY | SYM_F_SEGS);
}

int64_t ray_sym_intern_runtime(const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    return sym_intern_h((uint32_t)ray_hash_bytes(str, len), str, len, SYM_F_SEGS);
}

ray_t* ray_sym_intern_error(const char* s, size_t len) {
    return ray_sym_has_nul(s, len) ? ray_error("domain", RAY_SYM_NUL_MSG)
                                   : ray_error("oom", NULL);
}

/* A NUL name takes the snapshot-restore intern, which admits it; the
 * segments of such a name with a dot are cached by a later intern's hit. */
int64_t ray_sym_intern_stored(const char* str, size_t len) {
    return ray_sym_has_nul(str, len) ? ray_sym_intern_no_split(str, len)
                                     : ray_sym_intern(str, len);
}

/* Intern with a pre-computed hash.  The caller once had to be the only
 * interning thread (the name says so); no interning path needs that any
 * more. */
int64_t ray_sym_intern_prehashed(uint32_t hash, const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    return sym_intern_h(hash, str, len, SYM_F_LAZY | SYM_F_SEGS);
}

/* --------------------------------------------------------------------------
 * ray_sym_intern_batch -- intern n pre-hashed strings.
 *
 * For decoders that have already deduplicated their input.  The per-string
 * work is exactly ray_sym_intern's, so ids and dotted-segment caching are
 * identical.
 * Returns 0, or -1 if any intern failed (out_ids then partially filled).
 * -------------------------------------------------------------------------- */

int64_t ray_sym_intern_batch(const uint32_t* hashes, const char* const* strs,
                             const size_t* lens, int64_t n, int64_t* out_ids) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = sym_intern_h(hashes[i], strs[i], lens[i], SYM_F_LAZY | SYM_F_SEGS);
        if (id < 0) return -1;
        out_ids[i] = id;
    }
    return 0;
}

/* Intern n pre-hashed, already-deduplicated strings without caching dotted
 * segments: for VALUES (a derived group key's strings — hosts, URLs), which
 * are not namespace paths.  Such a symbol is not dotted until the same
 * string is interned as a name (the found branch of sym_intern_h caches the
 * segments then) or ray_sym_rebuild_segments runs — the contract of
 * ray_sym_intern_no_split.  Same ids as ray_sym_intern_batch. */
int64_t ray_sym_intern_batch_no_split(const uint32_t* hashes, const char* const* strs,
                                      const size_t* lens, int64_t n, int64_t* out_ids) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = sym_intern_h(hashes[i], strs[i], lens[i], SYM_F_LAZY);
        if (id < 0) return -1;
        out_ids[i] = id;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * ray_sym_intern_no_split — persistence-only bulk intern: no segment
 * interning, which during a load would append ids mid-sequence and break
 * the disk-position == id invariant.  ray_sym_rebuild_segments follows.
 * -------------------------------------------------------------------------- */

int64_t ray_sym_intern_no_split(const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    return sym_intern_h((uint32_t)ray_hash_bytes(str, len), str, len, SYM_F_LAZY | SYM_F_FILE);
}

/* ray_sym_intern_no_split for names that are not a symbol file's (csv
 * cells): a new one with a NUL byte is refused. */
int64_t ray_sym_intern_no_split_unlocked(const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    return sym_intern_h((uint32_t)ray_hash_bytes(str, len), str, len, SYM_F_LAZY);
}

/* --------------------------------------------------------------------------
 * ray_sym_rebuild_segments — populate dotted cache for any not-yet-cached
 * entries.  Must follow a batch of ray_sym_intern_no_split calls.
 *
 * Propagates the first allocation/sub-intern failure as RAY_ERR_OOM so
 * persistence callers (ray_sym_load) can abort cleanly rather than
 * silently leaving dotted names un-cached — that
 * would degrade them to flat-sym semantics and break env lookup for any
 * name the user wrote with a '.' in it.
 * -------------------------------------------------------------------------- */

ray_err_t ray_sym_rebuild_segments(void) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return RAY_ERR_IO;
    /* Snapshot upper bound — sym_cache_segments may append segment entries
     * beyond the original range, but those new entries themselves are
     * non-dotted segment names and so produce no further work. */
    uint32_t count = sym_count_now();
    for (uint32_t i = 0; i < count; i++) {
        ray_t** slot = sym_slot(i);
        ray_t* s = slot ? SYM_LOAD(slot) : NULL;
        if (!s || SYM_LOAD(sym_segw(s)) != 0) continue;
        if (!sym_cache_segments(s, i, ray_str_ptr(s), ray_str_len(s))) return RAY_ERR_OOM;
    }
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * Dotted-name accessors
 * -------------------------------------------------------------------------- */

bool ray_sym_is_dotted(int64_t sym_id) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return false;
    if ((uint64_t)sym_id >= SYM_ID_LIMIT) return false;
    uint32_t id = (uint32_t)sym_id, k = sym_gen_of(id);
    ray_t** g = SYM_LOAD(&g_sym.gen[k]);
    if (!g) return false;
    return (SYM_LOAD(sym_dot_word(g, k, id)) >> (id & 63)) & 1;
}

int ray_sym_segs(int64_t sym_id, const int64_t** out_segs) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return 0;
    if ((uint64_t)sym_id >= SYM_ID_LIMIT) return 0;
    ray_t** slot = sym_slot((uint32_t)sym_id);
    ray_t* s = slot ? SYM_LOAD(slot) : NULL;
    if (!s) return 0;
    uint64_t w = SYM_LOAD(sym_segw(s));
    if (w <= SYM_SEG_PLAIN) return 0;
    const int64_t* block = (const int64_t*)(uintptr_t)w;
    if (out_segs) *out_segs = block + 4;
    return (int)block[0];
}

/* --------------------------------------------------------------------------
 * ray_sym_find
 * -------------------------------------------------------------------------- */

int64_t ray_sym_find(const char* str, size_t len) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return -1;
    uint32_t hash = (uint32_t)ray_hash_bytes(str, len);
    ray_t* e = sym_lookup(hash, str, len);
    if (!e && RAY_UNLIKELY(SYM_LOAD(&g_sym.lazy_pending))) {
        if (!sym_lazy_load_all()) return -1;
        e = sym_lookup(hash, str, len);
    }
    return e ? sym_entry_id(e) : -1;
}

/* --------------------------------------------------------------------------
 * ray_sym_str
 * -------------------------------------------------------------------------- */

/* The table's own string atom, borrowed (include/rayforce.h): it lives in
 * one of the table's chunks, so ray_release is a no-op on it and the caller
 * releases nothing.  It stays valid until ray_sym_destroy, as does the slot
 * it is read from: two loads, on any thread, whatever other threads intern.
 * Only an id a mapped file still backs takes the lock, to load its name. */
ray_t* ray_sym_str(int64_t id) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return NULL;
    if ((uint64_t)id >= SYM_ID_LIMIT) return NULL;
    ray_t** slot = sym_slot((uint32_t)id);
    if (!slot) return NULL;
    ray_t* s = SYM_LOAD(slot);
    if (RAY_LIKELY(s != NULL)) return s;
    if ((uint32_t)id >= SYM_LOAD(&g_sym.lazy_count)) return NULL;
    sym_lock();
    if (sym_lazy_materialize_to_locked((uint32_t)id)) s = SYM_LOAD(slot);
    sym_unlock();
    return s;
}

/* The atoms of n ids, NULL where an id is unknown. */
void ray_sym_str_batch(const int64_t* ids, int64_t n, ray_t** out) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) {
        for (int64_t i = 0; i < n; i++) out[i] = NULL;
        return;
    }
    uint32_t lazy = SYM_LOAD(&g_sym.lazy_count);
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ids[i];
        ray_t** slot = (uint64_t)id < SYM_ID_LIMIT ? sym_slot((uint32_t)id) : NULL;
        ray_t* s = slot ? SYM_LOAD(slot) : NULL;
        out[i] = s || !slot || (uint32_t)id >= lazy ? s : ray_sym_str(id);
    }
}

/* --------------------------------------------------------------------------
 * ray_sym_count
 * -------------------------------------------------------------------------- */

bool ray_sym_freeze(bool on) {
    bool was = g_sym_frozen;
    g_sym_frozen = on;
    return was;
}

uint32_t ray_sym_count(void) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return 0;
    return sym_count_now();
}

/* Bytes the table's chunks hold (every interned name's atom, every dotted
 * name's segment block). */
size_t ray_sym_bytes(void) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return 0;
    size_t bytes = 0;
    for (sym_chunk_t* c = SYM_LOAD(&g_sym.chunks); c; c = c->next) {
        size_t used = __atomic_load_n(&c->used, __ATOMIC_RELAXED);
        if (used > c->bytes) used = c->bytes;      /* the shared chunk's last, refused bump */
        bytes += used - sizeof(sym_chunk_t);
    }
    return bytes;
}

/* --------------------------------------------------------------------------
 * ray_sym_strings_borrow
 *
 * One flat array of the table's string atoms for hot read-only scanners
 * (LIKE, dictionary projection, …), indexed by id below the count handed
 * out with it: the newest generation of strings[] in use.  Its upper half
 * is where those ids live; its lower half is brought up to date here, a
 * copy of the earlier generations.  Nothing is moved by later interning, so
 * the array and every index below the count stay valid until
 * ray_sym_destroy, whatever other threads intern meanwhile.
 *
 * An id another thread took a moment ago and has not stored yet is waited
 * for (a store away), so no index below the count reads NULL but one whose
 * name a mapped file could not give.
 * -------------------------------------------------------------------------- */
static inline ray_t* sym_slot_settled(ray_t** slot, uint32_t id, uint32_t lazy) {
    ray_t* s;
    for (uint32_t spins = 0; !(s = SYM_LOAD(slot)) && id >= lazy; spins++)
        if ((spins & 255) == 255) SYM_YIELD(); else RAY_CPU_RELAX();
    return s;
}
/* Every id below n that some thread took has its string stored. */
static void sym_settle(uint32_t n) {
    uint32_t lazy = SYM_LOAD(&g_sym.lazy_count);
    uint32_t f = SYM_LOAD(&g_sym.filled);
    if (f >= n) return;
    for (uint32_t i = f > lazy ? f : lazy; i < n; ) {
        /* generation by generation: the ids of one are a run of its slots */
        uint32_t k = sym_gen_of(i), end = sym_gen_ids(k) < n ? sym_gen_ids(k) : n;
        ray_t** g;
        while (!(g = SYM_LOAD(&g_sym.gen[k]))) SYM_YIELD();   /* being made */
        for (; i < end; i++)
            if (RAY_UNLIKELY(!SYM_LOAD(&g[i]))) (void)sym_slot_settled(&g[i], i, lazy);
    }
    while (f < n && !SYM_CAS(&g_sym.filled, &f, n)) {}
}

void ray_sym_strings_borrow(ray_t*** out_strings, uint32_t* out_count) {
    if (out_strings) *out_strings = NULL;
    if (out_count)   *out_count   = 0;
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return;
    if (RAY_UNLIKELY(SYM_LOAD(&g_sym.lazy_pending))) (void)sym_lazy_load_all();
    uint32_t n = sym_count_now();
    uint32_t k = n ? sym_gen_of(n - 1) : 0;
    sym_settle(n);
    ray_t** g = SYM_LOAD(&g_sym.gen[k]);
    uint32_t half = k ? sym_gen_ids(k) / 2 : 0;
    if (SYM_LOAD(&g_sym.mirrored[k]) < half) {
        /* One thread at a time, so that an array handed out is not written
         * again.  A NULL below (a name its file could not give) is copied
         * as it is and looked at again by the next borrow. */
        sym_side_lock();
        uint32_t m = SYM_LOAD(&g_sym.mirrored[k]), upto = m;
        for (uint32_t i = m; i < half; ) {
            uint32_t j = sym_gen_of(i), end = sym_gen_ids(j);
            ray_t** from = SYM_LOAD(&g_sym.gen[j]);
            for (; i < end; i++) {
                ray_t* s = SYM_LOAD(&from[i]);
                if (SYM_LOAD(&g[i]) != s) SYM_STORE(&g[i], s);
                if (s && upto == i) upto = i + 1;
            }
        }
        SYM_STORE(&g_sym.mirrored[k], upto);
        sym_side_unlock();
    }
    if (out_strings) *out_strings = g;
    if (out_count)   *out_count   = n;
}

/* --------------------------------------------------------------------------
 * ray_sym_ensure_cap -- make room for `needed` symbols in all
 *
 * Call before bulk interning (e.g., CSV merge): the generations and a hash
 * table for that many names are made at once, so the bulk does not grow
 * the table step by step and cannot run out of memory in the middle.
 * -------------------------------------------------------------------------- */

bool ray_sym_ensure_cap(uint32_t needed) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return false;
    if (needed > SYM_ID_LIMIT) return false;
    return sym_ids_reserve(needed) && sym_hash_reserve(needed);
}

/* --------------------------------------------------------------------------
 * Names a mapped file backs (ray_sym_load of a large file)
 * -------------------------------------------------------------------------- */

static void sym_lazy_unmap_locked(void) {
    if (!g_sym.lazy_map) return;
    ray_vm_unmap_file(g_sym.lazy_map, g_sym.lazy_size);
    g_sym.lazy_map = NULL;
    g_sym.lazy_size = 0;
    SYM_STORE(&g_sym.lazy_pending, 0);
    SYM_STORE(&g_sym.lazy_count, 0);
    g_sym.lazy_next_id = 0;
    g_sym.lazy_ptr = NULL;
    g_sym.lazy_remaining = 0;
}

/* Load the file's names up to target_id, in file order: each gets its atom,
 * its slot (strings[id], the file position) and its hash entry.  A slot
 * that already holds a name (one interned before the load, or by a thread
 * that interned during it) must hold the file's.  Under the lock. */
static bool sym_lazy_materialize_to_locked(uint32_t target_id) {
    if (!g_sym.lazy_map) return false;
    if (target_id >= g_sym.lazy_count) return false;
    if (target_id < g_sym.lazy_next_id) return SYM_LOAD(sym_slot(target_id)) != NULL;

    while (g_sym.lazy_next_id <= target_id) {
        if (g_sym.lazy_remaining < 4) return false;
        uint32_t slen;
        memcpy(&slen, g_sym.lazy_ptr, 4);
        if ((size_t)slen > g_sym.lazy_remaining - 4) return false;

        uint32_t id = g_sym.lazy_next_id;
        const char* sp = (const char*)g_sym.lazy_ptr + 4;
        ray_t** slot = sym_slot(id);
        ray_t* existing = SYM_LOAD(slot);
        if (!existing) {
            sym_chunk_t* c;
            size_t bytes = ray_arena_str_bytes((size_t)slen);
            void* at = sym_alloc(bytes, &c);
            if (!at) return false;
            ray_t* s = ray_arena_str_at(at, sp, (size_t)slen);
            *sym_idw(s) = id | SYM_ID_FINAL;
            /* the file's name as written; one with a NUL byte marks the
             * table before the slot shows it */
            if (RAY_UNLIKELY(ray_sym_has_nul(sp, (size_t)slen)))
                atomic_store_explicit(&g_sym_nul_seen, true, memory_order_release);
            if (SYM_CAS(slot, &existing, s)) {
                /* No look for the name first: one interned meanwhile by
                 * ray_sym_intern_runtime keeps its own id, as it always did. */
                if (!sym_insert_word(SYM_LOAD(&g_sym.root),
                                     sym_word(c, s, (uint32_t)ray_hash_bytes(sp, (size_t)slen))))
                    return false;
                sym_help();
            } else {
                sym_alloc_undo(c, at, bytes);
            }
        }
        if (existing && !sym_atom_is(existing, sp, (size_t)slen)) return false;

        g_sym.lazy_ptr += 4 + (size_t)slen;
        g_sym.lazy_remaining -= 4 + (size_t)slen;
        g_sym.lazy_next_id++;
    }
    if (g_sym.lazy_next_id >= g_sym.lazy_count) SYM_STORE(&g_sym.lazy_pending, 0);
    return true;
}

/* --------------------------------------------------------------------------
 * ray_sym_save -- snapshot the RUNTIME dictionary to a STRL file
 *
 * This persists the process-global intern table (the runtime domain) so an
 * embedder session can be resumed via ray_runtime_create_with_sym /
 * ray_sym_load.  It is NOT a table symfile: stored tables carry their own
 * per-vocabulary symfiles, owned by the FILE domain layer (table/domain.c).
 *
 * Snapshot semantics: the current table is written whole via tmp file +
 * fsync + atomic rename; whatever was at `path` is replaced (single-writer
 * contract — there is no merge with other writers' contents).
 * -------------------------------------------------------------------------- */

ray_err_t ray_sym_save(const char* path) {
    if (!path) return RAY_ERR_IO;
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return RAY_ERR_IO;

    /* Build lock and temp paths */
    char lock_path[1024];
    char tmp_path[1024];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lk", path) >= (int)sizeof(lock_path))
        return RAY_ERR_IO;
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path))
        return RAY_ERR_IO;

    /* Acquire cross-process exclusive lock */
    ray_fd_t lock_fd = ray_file_open(lock_path, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
    if (lock_fd == RAY_FD_INVALID) return RAY_ERR_IO;
    ray_err_t err = ray_file_lock_ex(lock_fd);
    if (err != RAY_OK) { ray_file_close(lock_fd); return err; }

    /* A lazily-mapped dictionary must be fully materialized first — the
     * snapshot loop below needs a real string atom in every slot.  Atoms
     * are never freed or moved, so their pointers are copied without the
     * lock; an id another thread is storing right now is waited for. */
    if (!sym_lazy_load_all()) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;
    }
    uint32_t count = sym_count_now();
    size_t snap_sz = count * sizeof(ray_t*);
    ray_t* snap_block = ray_alloc(snap_sz);
    if (!snap_block || RAY_IS_ERR(snap_block)) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_OOM;
    }
    ray_t** snap = (ray_t**)ray_data(snap_block);
    sym_settle(count);
    for (uint32_t i = 0; i < count; i++) snap[i] = SYM_LOAD(sym_slot(i));

    /* Save STRL directly instead of first materializing a giant RAY_LIST. */
    {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) {
            ray_free(snap_block);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_IO;
        }
        uint32_t magic = SYM_STRL_MAGIC;
        int64_t n64 = (int64_t)count;
        err = RAY_OK;
        if (fwrite(&magic, 4, 1, f) != 1 ||
            fwrite(&n64, 8, 1, f) != 1) {
            err = RAY_ERR_IO;
        } else {
            for (uint32_t i = 0; i < count; i++) {
                ray_t* s = snap[i];
                if (!s || s->type != -RAY_STR) { err = RAY_ERR_CORRUPT; break; }
                const char* sp = ray_str_ptr(s);
                size_t slen = ray_str_len(s);
                if (slen > UINT32_MAX) { err = RAY_ERR_RANGE; break; }
                uint32_t len32 = (uint32_t)slen;
                if (fwrite(&len32, 4, 1, f) != 1 ||
                    (slen > 0 && fwrite(sp, 1, slen, f) != slen)) {
                    err = RAY_ERR_IO;
                    break;
                }
            }
        }
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    }
    ray_free(snap_block);
    if (err != RAY_OK) {
        remove(tmp_path);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return err;
    }

    /* Fsync temp file for durability */
    ray_fd_t tmp_fd = ray_file_open(tmp_path, RAY_OPEN_READ | RAY_OPEN_WRITE);
    if (tmp_fd == RAY_FD_INVALID) {
        remove(tmp_path);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_IO;
    }
    err = ray_file_sync(tmp_fd);
    ray_file_close(tmp_fd);
    if (err != RAY_OK) {
        remove(tmp_path);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return err;
    }

    /* Atomic rename: tmp -> final path.  Whatever was there goes, and
     * with it the record index of a symfile of that name (domain.h): this
     * writer keeps none, and the new file need not extend the old one. */
    ray_sym_domain_index_remove(path);
    err = ray_file_rename(tmp_path, path);
    if (err != RAY_OK) {
        remove(tmp_path);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return err;
    }

    /* Fsync parent directory so the new directory entry is durable.
     * Without this, a crash after rename can lose the new file. */
    err = ray_file_sync_dir(path);
    if (err != RAY_OK) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return err;
    }

    ray_file_unlock(lock_fd);
    ray_file_close(lock_fd);
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * ray_sym_load -- restore a RUNTIME dictionary snapshot (STRL format)
 *
 * Counterpart of ray_sym_save: every disk entry must land at the in-memory
 * id equal to its file position, so symbol ids persisted by an earlier
 * session (env bindings, bare-saved SYM vectors) stay valid.  An entry that
 * cannot take its slot (a different symbol already interned there) is a
 * divergence -> RAY_ERR_CORRUPT.  File locking prevents reading a partial
 * write.  NOT a table symfile loader — that is ray_sym_domain_open.
 * -------------------------------------------------------------------------- */

ray_err_t ray_sym_load(const char* path) {
    if (!path) return RAY_ERR_IO;
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return RAY_ERR_IO;

    /* Acquire cross-process shared lock.
     * Try read-only open first so that read-only users (snapshots, read-only
     * mounts) can load without write permission on the directory.  Fall back
     * to read-write+create if the lock file doesn't exist yet.  If both fail,
     * only proceed without locking on read-only filesystem (EROFS) — other
     * errors (EMFILE, ENFILE, EACCES on writable fs, etc.) are real failures
     * that would silently drop the shared-lock guarantee. */
    char lock_path[1024];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lk", path) >= (int)sizeof(lock_path))
        return RAY_ERR_IO;
    ray_fd_t lock_fd = ray_file_open(lock_path, RAY_OPEN_READ);
    if (lock_fd == RAY_FD_INVALID) {
        int saved_errno = errno;
        lock_fd = ray_file_open(lock_path, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
        if (lock_fd == RAY_FD_INVALID) {
            /* Only proceed unlocked on read-only filesystem (EROFS) where
             * concurrent writes are impossible.  All other failures are
             * real errors that should not be silently ignored. */
            if (saved_errno != EROFS && errno != EROFS)
                return RAY_ERR_IO;
        }
    }
    if (lock_fd != RAY_FD_INVALID) {
        ray_err_t err = ray_file_lock_sh(lock_fd);
        if (err != RAY_OK) { ray_file_close(lock_fd); return err; }
    }

    size_t mapped_size = 0;
    uint8_t* mapped = (uint8_t*)ray_vm_map_file(path, &mapped_size);
    if (!mapped) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_IO;
    }
    if (mapped_size < 12) {
        ray_vm_unmap_file(mapped, mapped_size);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;
    }
    uint32_t magic;
    memcpy(&magic, mapped, 4);
    if (magic != SYM_STRL_MAGIC) {
        ray_vm_unmap_file(mapped, mapped_size);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;
    }

    int64_t disk_count;
    memcpy(&disk_count, mapped + 4, 8);
    if (disk_count < 0 || disk_count > UINT32_MAX || disk_count >= RAY_SYM_PRIVATE_LO) {
        ray_vm_unmap_file(mapped, mapped_size);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;
    }

    if (mapped_size >= g_lazy_load_min_bytes) {
        sym_lock();
        uint32_t current = sym_count_now();
        uint32_t disk_u = (uint32_t)disk_count;
        uint32_t target_count = current > disk_u ? current : disk_u;
        /* slots for every file position, and a hash that takes the names */
        if (target_count > current &&
            !(sym_ids_reserve((uint64_t)target_count + SYM_SLACK) && sym_hash_reserve(target_count))) {
            sym_unlock();
            ray_vm_unmap_file(mapped, mapped_size);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_OOM;
        }

        sym_lazy_unmap_locked();
        g_sym.lazy_map = mapped;
        g_sym.lazy_size = mapped_size;
        g_sym.lazy_next_id = 0;
        g_sym.lazy_ptr = mapped + 12;
        g_sym.lazy_remaining = mapped_size - 12;
        SYM_STORE(&g_sym.lazy_count, disk_u);
        SYM_STORE(&g_sym.lazy_pending, disk_u > 0);

        /* The ids already in memory must be the file's first names. */
        uint32_t validate_count = current < disk_u ? current : disk_u;
        bool ok = validate_count == 0 ||
                  sym_lazy_materialize_to_locked(validate_count - 1);
        if (!ok) {
            sym_lazy_unmap_locked();
            sym_unlock();
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_CORRUPT;
        }
        /* Only a file that matched gives its positions as ids: the count is
         * raised over them.  An id a thread takes before that is one of the
         * file's positions, which the loading of that position then checks. */
        while (current < disk_u && !SYM_CAS(&g_sym.count, &current, disk_u)) {}
        sym_unlock();

        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_OK;
    }

    /* Intern every disk entry at its file position.  Entries already in
     * memory at the right id are a no-op (probe hit); a position conflict
     * (a different symbol holds the slot) is a divergence.  A file with
     * FEWER entries than memory is fine: it is an older snapshot of the
     * same dictionary, and the prefix check below still validates it. */
    const uint8_t* ptr = mapped + 12;
    size_t remaining = mapped_size - 12;
    for (int64_t i = 0; i < disk_count; i++) {
        if (remaining < 4) {
            ray_vm_unmap_file(mapped, mapped_size);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_CORRUPT;
        }
        uint32_t slen;
        memcpy(&slen, ptr, 4);
        ptr += 4;
        remaining -= 4;
        if ((size_t)slen > remaining) {
            ray_vm_unmap_file(mapped, mapped_size);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_CORRUPT;
        }

        const char* sp = (const char*)ptr;
        /* Bulk load uses no-split interning so dotted names cannot append
         * segment symbols mid-stream and shift disk-position IDs. */
        int64_t id = ray_sym_intern_no_split(sp, (size_t)slen);
        if (id < 0) {
            ray_vm_unmap_file(mapped, mapped_size);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_OOM;
        }
        if (id != i) {
            ray_vm_unmap_file(mapped, mapped_size);
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_CORRUPT;
        }
        ptr += slen;
        remaining -= slen;
    }
    if (remaining != 0) {
        ray_vm_unmap_file(mapped, mapped_size);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;
    }

    /* Populate dotted cache for every loaded (and previously-loaded) sym.
     * Idempotent — already-cached entries are skipped.  Runs once per load.
     * An OOM here must surface: leaving dotted names un-cached would make
     * env lookup silently resolve them as flat syms, quietly losing
     * namespace semantics on anything the user stored with a '.' in it. */
    ray_err_t rebuild_err = ray_sym_rebuild_segments();
    if (rebuild_err != RAY_OK) {
        ray_vm_unmap_file(mapped, mapped_size);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return rebuild_err;
    }

    ray_vm_unmap_file(mapped, mapped_size);
    ray_file_unlock(lock_fd);
    ray_file_close(lock_fd);
    return RAY_OK;
}

/* The segments of a dotted name, by the rules sym_cache_segments and the
 * intern path apply: a trailing dot, or a leading dot with no other, makes a
 * plain name, as does an empty segment; segment 0 of `.a.b` keeps its leading
 * dot. Returns false for a plain name. offs and lens may be NULL to count. */
static bool sym_split_dotted(const char* str, size_t len, uint8_t* nsegs,
                             size_t* offs, size_t* lens) {
    if (!len || !memchr(str, '.', len) || str[len - 1] == '.') return false;
    bool leading = str[0] == '.';
    if (leading && !memchr(str + 1, '.', len - 1)) return false;
    size_t sep = 0;
    for (size_t i = leading ? 1 : 0; i < len; i++)
        if (str[i] == '.') sep++;
    if (sep + 1 > 255) return false;
    size_t at = 0;
    for (size_t k = 0; k <= sep; k++) {
        size_t skip = (k == 0 && leading) ? 1 : 0;
        const char* dot = at + skip < len
            ? (const char*)memchr(str + at + skip, '.', len - at - skip) : NULL;
        size_t seg = dot ? (size_t)(dot - (str + at)) : len - at;
        if (!seg) return false;
        if (offs) { offs[k] = at; lens[k] = seg; }
        at += seg + 1;
    }
    *nsegs = (uint8_t)(sep + 1);
    return true;
}

/* One name a published document asks for, or a segment of one. */
typedef struct {
    const char* text;
    size_t length, canonical;   /* canonical: first candidate with this text */
    uint32_t hash;
    int64_t id;
    ray_t* atom;                /* its atom in the table, once it has one */
    bool cache;                 /* new, or not yet scanned: needs its dotted data */
} sym_candidate_t;

/* The slot of `seen` holding the candidate with this text, or the empty slot
 * it would take. */
static size_t sym_candidate_slot(const sym_candidate_t* plan, const size_t* seen,
                                 size_t slots, uint32_t hash, const char* text,
                                 size_t length) {
    size_t slot = hash & (slots - 1);
    while (seen[slot]) {
        const sym_candidate_t* c = &plan[seen[slot] - 1];
        if (c->hash == hash && c->length == length && !memcmp(c->text, text, length)) break;
        slot = (slot + 1) & (slots - 1);
    }
    return slot;
}

static void sym_candidate_add(sym_candidate_t* plan, size_t* seen, size_t slots,
                              size_t i, const char* text, size_t length) {
    plan[i].text = text;
    plan[i].length = length;
    plan[i].hash = (uint32_t)ray_hash_bytes(text, length);
    size_t slot = sym_candidate_slot(plan, seen, slots, plan[i].hash, text, length);
    plan[i].canonical = seen[slot] ? seen[slot] - 1 : i;
    if (!seen[slot]) seen[slot] = i + 1;
}

/* Whole-document value publication proof. Existing partial batch entry points
 * keep their semantics. Reader state never becomes the active global table.
 * A dotted name is published with its segments and its dotted data, exactly as
 * the ordinary intern path leaves it, so resolving it does not depend on which
 * path interned it first. The segments count against max_symbols.
 *
 * Everything that can fail is done first, against the reader's budget: the
 * next hash table, the generations and the atom chunk the new names need
 * are allocated but not shown.  Then they are installed and the names go in
 * one by one, the ordinary way.  With no other thread interning meanwhile
 * (the reader's case) nothing in that second part can fail; a name another
 * thread interns at the same moment simply keeps the id that thread gave it. */
bool ray_sym_publish_values(ray_read_budget_t* b,
                            const char* const* strings, const size_t* lengths,
                            size_t count, uint32_t max_symbols, int64_t* out_ids) {
    sym_candidate_t* plan = NULL;
    size_t* seen = NULL;
    char* text = NULL;
    void* new_chunk = NULL;
    size_t new_chunk_bytes = 0;
    void* tab_block = NULL;
    uint32_t tab_cap = 0;
    void* gens[SYM_NGEN] = {0};
    bool locked = false, ok = false;
    size_t text_bytes = 0, slots = 1, total = count;
    size_t offs[255], lens[255];
    uint8_t nsegs;
    if (b->closed || b->status != RAY_READ_OK) return false;
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire) ||
        (count && (!strings || !lengths || !out_ids)) || count > UINT32_MAX / 2) {
        b->status = RAY_READ_INVALID; return false;
    }
    if (!count) return true;
    for (size_t i = 0; i < count; i++) {
        if ((!strings[i] && lengths[i]) || lengths[i] > INT64_MAX ||
            lengths[i] > SIZE_MAX - 128 || lengths[i] > SIZE_MAX - text_bytes) {
            b->status = RAY_READ_INVALID; return false;
        }
        text_bytes += lengths[i];
        if (sym_split_dotted(strings[i], lengths[i], &nsegs, NULL, NULL)) total += nsegs;
        if (total > UINT32_MAX / 2) { b->status = RAY_READ_LIMIT; return false; }
    }
    while (slots < total * 2) {
        if (slots > SIZE_MAX / 2) { b->status = RAY_READ_LIMIT; return false; }
        slots *= 2;
    }
    if (total > SIZE_MAX / sizeof(*plan) || slots > SIZE_MAX / sizeof(*seen)) {
        b->status = RAY_READ_LIMIT; return false;
    }
    plan = ray_read_sys_alloc(b, total * sizeof(*plan));
    seen = ray_read_sys_alloc(b, slots * sizeof(*seen));
    text = ray_read_sys_alloc(b, text_bytes);
    if (!plan || !seen || !text) goto done;
    size_t offset = 0, next = count;
    for (size_t i = 0; i < count; i++) {
        if (lengths[i]) memcpy(text + offset, strings[i], lengths[i]);
        sym_candidate_add(plan, seen, slots, i, text + offset, lengths[i]);
        offset += lengths[i];
    }
    /* The segments follow the names, so a name keeps the first candidate. */
    for (size_t i = 0; i < count; i++) {
        if (!sym_split_dotted(plan[i].text, plan[i].length, &nsegs, offs, lens)) continue;
        for (uint8_t k = 0; k < nsegs; k++)
            sym_candidate_add(plan, seen, slots, next++, plan[i].text + offs[k], lens[k]);
    }
    sym_lock();
    locked = true;
    /* Lazy materialization itself allocates/interns. Do not hide it in an
     * allegedly side-effect-free inspection phase. This proof rejects it. */
    if (SYM_LOAD(&g_sym.lazy_pending)) {
        b->status = RAY_READ_SYM_LAZY; goto done;
    }
    uint32_t target_count = sym_count_now();
    size_t arena_bytes = 0;
    for (size_t i = 0; i < total; i++) {
        if (plan[i].canonical != i) continue;
        plan[i].atom = sym_lookup(plan[i].hash, plan[i].text, plan[i].length);
        if (plan[i].atom) {
            plan[i].id = sym_entry_id(plan[i].atom);
            if (plan[i].id < 0) { b->status = RAY_READ_LIMIT; goto done; }
            plan[i].cache = SYM_LOAD(sym_segw(plan[i].atom)) == 0;
        } else {
            /* no new name with a NUL byte (sym.h), before anything commits */
            if (ray_sym_has_nul(plan[i].text, plan[i].length)) {
                b->status = RAY_READ_SYM_NUL; goto done;
            }
            if (target_count == UINT32_MAX || target_count >= max_symbols ||
                target_count >= SYM_ID_LIMIT) {
                b->status = RAY_READ_LIMIT; goto done;
            }
            plan[i].id = -1;            /* given when the name goes in */
            target_count++;
            plan[i].cache = true;
            size_t bytes = ray_arena_str_bytes(plan[i].length);
            if (bytes > SIZE_MAX - arena_bytes) { b->status = RAY_READ_LIMIT; goto done; }
            arena_bytes += bytes;
        }
        if (plan[i].cache &&
            sym_split_dotted(plan[i].text, plan[i].length, &nsegs, NULL, NULL)) {
            /* The segment block of the name, as the intern path makes it. */
            size_t bytes = ((size_t)32 + (size_t)nsegs * sizeof(int64_t) + 31) & ~(size_t)31;
            if (bytes > SIZE_MAX - arena_bytes) { b->status = RAY_READ_LIMIT; goto done; }
            arena_bytes += bytes;
        }
    }
    sym_tab_t* newest = sym_tab_newest();
    if ((uint64_t)target_count * 8 >= (uint64_t)newest->cap * 5) {
        tab_cap = newest->cap;
        while ((uint64_t)target_count * 8 >= (uint64_t)tab_cap * 5) {
            if (tab_cap >= 0x80000000u) { b->status = RAY_READ_LIMIT; goto done; }
            tab_cap *= 2;
        }
        tab_block = ray_read_sys_alloc(b, sym_tab_bytes(tab_cap));
        if (!tab_block) goto done;
    }
    for (uint32_t cap = SYM_LOAD(&g_sym.gen_cap); cap < target_count; ) {
        uint32_t k = cap ? sym_gen_of(cap) : 0;
        gens[k] = ray_read_sys_alloc(b, sym_gen_bytes(k));
        if (!gens[k]) goto done;
        cap = sym_gen_ids(k);
    }
    if (arena_bytes && sym_alloc_room() < arena_bytes) {
        /* This thread's chunk cannot take the new names.  Prepare its next
         * chunk here, where its charge and its failure are still allowed; it
         * is adopted empty, so later interns keep bump-allocating from it. */
        if (arena_bytes > SIZE_MAX - sizeof(sym_chunk_t)) { b->status = RAY_READ_LIMIT; goto done; }
        new_chunk_bytes = sym_chunk_bytes_for(arena_bytes + sizeof(sym_chunk_t));
        uint64_t nw = ((uint64_t)new_chunk_bytes + SYM_WIN_BYTES - 1) >> SYM_WIN_SHIFT;
        if (!new_chunk_bytes || nw > SYM_MAX_WIN - (uint64_t)SYM_LOAD(&g_sym.nwin)) {
            b->status = RAY_READ_LIMIT; goto done;
        }
        new_chunk = ray_read_sys_alloc(b, new_chunk_bytes);
        if (!new_chunk) goto done;
    }
    /* All allocation, validation and host admission is complete. Neither the
     * existing IDs nor any table pointer has changed yet. */
    if (new_chunk) {
        if (!sym_chunk_adopt(new_chunk, new_chunk_bytes)) { b->status = RAY_READ_LIMIT; goto done; }
        sym_chunk_take(new_chunk);
        ray_read_sys_transfer(b, new_chunk); new_chunk = NULL;
    }
    if (tab_block) {
        sym_tab_t* nt = sym_tab_init(tab_block, tab_cap);
        sym_tab_t* none = NULL;
        if (SYM_CAS(&newest->next, &none, nt)) { ray_read_sys_transfer(b, tab_block); tab_block = NULL; }
    }
    for (uint32_t k = 0; k < SYM_NGEN; k++) {
        if (!gens[k]) continue;
        if (sym_gen_install(k, gens[k])) { ray_read_sys_transfer(b, gens[k]); gens[k] = NULL; }
    }
    /* This thread's chunk now has room for every new name (checked above),
     * the hash and the generations for every id. */
    for (size_t i = 0; i < total; i++) {
        if (plan[i].canonical != i || plan[i].atom) continue;
        sym_chunk_t* c;
        void* at = sym_alloc(ray_arena_str_bytes(plan[i].length), &c);
        ray_t* me = at ? ray_arena_str_at(at, plan[i].text, plan[i].length) : NULL;
        ray_t* e = me ? sym_probe(SYM_LOAD(&g_sym.root), plan[i].hash, plan[i].text, plan[i].length,
                                  me, sym_word(c, me, plan[i].hash)) : NULL;
        int64_t id = !e ? -1 : e == me ? sym_assign(me, false) : sym_entry_id(e);
        if (id < 0) {
            /* reached only with other threads interning at the same moment
             * and no memory left for the room they took */
            b->status = RAY_READ_OOM; goto done;
        }
        sym_help();
        plan[i].atom = e;
        plan[i].id = id;
    }
    /* Every segment is a candidate, so its id is known: settle the dotted data
     * of each name that has none yet, which is what the intern path does. */
    for (size_t i = 0; i < total; i++) {
        if (plan[i].canonical != i || !plan[i].cache) continue;
        uint32_t id = (uint32_t)plan[i].id;
        uint64_t none = 0;
        if (sym_split_dotted(plan[i].text, plan[i].length, &nsegs, offs, lens)) {
            sym_chunk_t* c;
            size_t bytes = ((size_t)32 + (size_t)nsegs * sizeof(int64_t) + 31) & ~(size_t)31;
            void* block = sym_alloc(bytes, &c);
            if (!block) { b->status = RAY_READ_OOM; goto done; }
            memset(block, 0, 32);
            *(int64_t*)block = nsegs;
            int64_t* segs = (int64_t*)(void*)((char*)block + 32);
            for (uint8_t k = 0; k < nsegs; k++) {
                const char* seg = plan[i].text + offs[k];
                uint32_t h = (uint32_t)ray_hash_bytes(seg, lens[k]);
                size_t slot = sym_candidate_slot(plan, seen, slots, h, seg, lens[k]);
                segs[k] = plan[plan[seen[slot] - 1].canonical].id;
            }
            if (SYM_CAS(sym_segw(plan[i].atom), &none, (uint64_t)(uintptr_t)block)) {
                ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of(id)]);
                __atomic_fetch_or(sym_dot_word(g, sym_gen_of(id), id), (uint64_t)1 << (id & 63),
                                  __ATOMIC_SEQ_CST);
            } else {
                sym_alloc_undo(c, block, bytes);
            }
        } else {
            (void)SYM_CAS(sym_segw(plan[i].atom), &none, SYM_SEG_PLAIN);
        }
    }
    for (size_t i = 0; i < count; i++) out_ids[i] = plan[plan[i].canonical].id;
    ok = true;
done:
    if (locked) sym_unlock();
    ray_read_sys_free(b, new_chunk);
    ray_read_sys_free(b, tab_block);
    for (uint32_t k = 0; k < SYM_NGEN; k++) ray_read_sys_free(b, gens[k]);
    ray_read_sys_free(b, text); ray_read_sys_free(b, seen); ray_read_sys_free(b, plan);
    return ok;
}

/* Names a mapped symbol file still backs only by the mapping are already part
 * of the table: loading them changes no id and adds no name, so it is not a
 * speculative intern.  ray_sym_publish_values refuses to inspect a table in
 * that state; a reader calls this first. */
bool ray_sym_materialize_lazy(void) {
    if (!atomic_load_explicit(&g_sym_inited, memory_order_acquire)) return false;
    return sym_lazy_load_all();
}
