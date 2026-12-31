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

#include "lang/env.h"
#include "core/runtime.h"
#include "core/platform.h"   /* RAY_CPU_RELAX */
#include "table/sym.h"
#include "table/dict.h"
#include "ops/temporal.h"
#include "ops/linkop.h"
#include "ops/ops.h"       /* ray_is_lazy, ray_lazy_materialize — lazy captures */
#include "lang/eval.h"     /* ray_in_eval_fn, ray_not_in_fn: the member names */
#include "lang/internal.h" /* call_fn1, ray_fn_refused: an accessor segment's call */
#include "mem/sys.h"
#include "table/table.h"   /* ray_table_slot: a helper frame's columns */
#include "mem/heap.h"   /* the cell marks: RAY_ATTR_STR_CELL and its kin */
#include "mem/cow.h"     /* ray_rc_sync: a dotted write goes in place only single-threaded */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* ---- Function constructors ---- */

/* Builtin name stored inline in aux[2..15] (max 13 chars + null).
 * Bytes 0-1 reserved for DAG opcode (any type, not just binary). */
static void fn_set_name(ray_t* obj, const char* name) {
    memset(obj->aux, 0, 16);
    size_t len = strlen(name);
    if (len > RAY_FN_NAME_INLINE) len = RAY_FN_NAME_INLINE;
    memcpy(obj->aux + 2, name, len);
}

ray_t* ray_fn_unary(const char* name, uint8_t fn_attrs, ray_unary_fn fn) {
    ray_t* obj = ray_alloc(sizeof(int64_t));   /* the registered name's id */
    if (!obj) return ray_error("oom", NULL);
    obj->type = RAY_UNARY;
    obj->attrs = fn_attrs;
    obj->i64 = (int64_t)(uintptr_t)fn;
    fn_set_name(obj, name);
    ray_fn_set_own_sym(obj, -1);
    return obj;
}

ray_t* ray_fn_binary(const char* name, uint8_t fn_attrs, ray_binary_fn fn) {
    ray_t* obj = ray_alloc(sizeof(int64_t));   /* the registered name's id */
    if (!obj) return ray_error("oom", NULL);
    obj->type = RAY_BINARY;
    obj->attrs = fn_attrs;
    obj->i64 = (int64_t)(uintptr_t)fn;
    fn_set_name(obj, name);
    ray_fn_set_own_sym(obj, -1);
    return obj;
}

ray_t* ray_fn_vary(const char* name, uint8_t fn_attrs, ray_vary_fn fn) {
    ray_t* obj = ray_alloc(sizeof(int64_t));   /* the registered name's id */
    if (!obj) return ray_error("oom", NULL);
    obj->type = RAY_VARY;
    obj->attrs = fn_attrs;
    obj->i64 = (int64_t)(uintptr_t)fn;
    fn_set_name(obj, name);
    ray_fn_set_own_sym(obj, -1);
    return obj;
}

/* ---- Global environment ---- */

/* Spinlock protecting g_env mutations in ray_env_set */
static _Atomic(int) g_env_lock = 0;
static inline void env_lock(void) {
    while (atomic_exchange_explicit(&g_env_lock, 1, memory_order_acquire)) {
        RAY_CPU_RELAX();
    }
}
static inline void env_unlock(void) {
    atomic_store_explicit(&g_env_lock, 0, memory_order_release);
}

/* The global bindings.
 *
 * Ordered slots (keys/vals/user): the order names were bound in, which the
 * listings ((env 0), the snapshot, the prefix search) show.  They start in
 * g_env_inline and double when full; a delete compacts them.  Only writers
 * (under env_lock) and the listings read them.
 *
 * Cells: what a read uses.  Every name has one cell, found by its symbol
 * id alone: the ids are issued in sequence from 0, so the cells are pages
 * of ENV_PAGE_CELLS under a directory indexed by the id's high bits, and a
 * read is the directory, the page and the cell, on any thread with no lock
 * and no search.  A cell holds the value bound to the name, or NULL.  A
 * binding, a rebinding and a delete each store one pointer in the name's
 * cell and touch no other; a page, once in the directory, stays there and
 * never moves, so a cell's address is the name's for as long as the runtime
 * lives.  Names bound together have ids, and so cells, next to each other.
 *
 * A page is allocated when the first name in its id range is bound, and
 * is kept when that name is deleted.  It costs about 16 KB, so globals
 * bound while many other symbols are interned between them can open a
 * page each: at worst about 16 bytes per interned symbol, the order of the
 * symbol table itself.  The directory doubles until it spans the id; the
 * pages are shared with the one it replaces.  A reader takes no lock, so
 * what a growth replaces (slot arrays, directory) is never freed while the
 * runtime lives: a reader that loaded the old pointer still reads memory
 * that holds what it held.  The sizes double, so what is kept is less than
 * what is in use; ray_env_destroy frees it with the pages. */
#define ENV_INLINE_CAP 1024
#define ENV_RETIRED_MAX 32          /* doublings of 32-bit counts */
#define ENV_PAGE_BITS 10
#define ENV_PAGE_CELLS (1 << ENV_PAGE_BITS)
#define ENV_DIR_MAX (UINT64_C(1) << (32 - ENV_PAGE_BITS))   /* symbol ids are 32-bit */

typedef struct {
    _Atomic(ray_t*) val[ENV_PAGE_CELLS];    /* NULL: the name is not bound */
    uint32_t slot[ENV_PAGE_CELLS];          /* writers only: its slot + 1, 0 when not bound */
} env_page_t;

typedef struct {
    uint64_t n;                             /* pages spanned */
    _Atomic(env_page_t*) page[];            /* NULL: no name bound in its range yet */
} env_dir_t;

static struct {
    int64_t  keys[ENV_INLINE_CAP];
    ray_t*   vals[ENV_INLINE_CAP];
    uint8_t  user[ENV_INLINE_CAP];
    env_page_t page;                        /* the first ids: the builtins */
} g_env_inline;

/* The first directory: env_dir_t with room for the inline page. */
static struct {
    uint64_t n;
    _Atomic(env_page_t*) page[1];
} g_env_dir_inline = { .n = 1, .page = { &g_env_inline.page } };
#define ENV_DIR_INLINE ((env_dir_t*)(void*)&g_env_dir_inline)

static struct {
    int64_t* keys;
    ray_t**  vals;
    /* Per-slot flag: 1 iff this binding was last written by user code
     * (ray_env_set / ray_env_set_local-promoted-to-global), 0 if the
     * latest writer was builtin registration (ray_env_bind / _flat).
     * Powers ray_env_list_user, which the journal snapshot uses to
     * pick which globals to dump to <base>.qdb.  A user `(set + 42)`
     * over a builtin flips the slot to user=1 so the override is
     * preserved across snapshot/restore. */
    uint8_t* user;
    int32_t  count;
    int32_t  cap;
    env_dir_t* dir;
    /* What a growth replaced: the three slot arrays or the directory,
     * freed by ray_env_destroy. */
    void*    retired[ENV_RETIRED_MAX * 4];
    int32_t  n_retired;
} g_env = {
    .keys = g_env_inline.keys, .vals = g_env_inline.vals, .user = g_env_inline.user,
    .cap = ENV_INLINE_CAP,
    .dir = ENV_DIR_INLINE,
};

static void env_use_inline(void) {
    memset(&g_env_inline, 0, sizeof(g_env_inline));
    g_env.keys = g_env_inline.keys;
    g_env.vals = g_env_inline.vals;
    g_env.user = g_env_inline.user;
    g_env.cap = ENV_INLINE_CAP;
    g_env.dir = ENV_DIR_INLINE;
    g_env.dir->n = 1;
    atomic_store_explicit(&g_env.dir->page[0], &g_env_inline.page, memory_order_relaxed);
}

/* What a name compiled code resolves stays the same while neither moves:
 * the frame epoch (this thread's scope frames: a push, a pop, a binding,
 * a frame's kind or flags) and the global epoch (any global written).
 * ray_env_resolve_compiled caches its answers under the pair. */
_Thread_local uint64_t g_frame_epoch = 1;
_Atomic uint64_t g_global_epoch = 1;
_Atomic uint64_t g_inplace_epoch = 1;
_Thread_local uint64_t g_let_epoch = 1;
_Thread_local int g_let_watch;
_Thread_local ray_resolve_cache_t g_resolve_cache[1 << RAY_RESOLVE_CACHE_BITS];
static inline void env_frames_moved(void) { g_frame_epoch++; }
static inline void env_globals_moved(void) { atomic_fetch_add_explicit(&g_global_epoch, 1, memory_order_relaxed); }

/* What a compiled call site that loads a builtin (OP_LOADB) checks: it
 * moves only when a global whose value could be such a builtin is written
 * or deleted, so the rest of the program's writes leave the sites alone.
 * Its own cache line: g_global_epoch moves on every global write. */
_Alignas(64) _Atomic uint64_t g_builtin_epoch = 1;

/* The value a global held before a write or a delete: a builtin, or a
 * dictionary whose boxed values may hold one at any depth (a dotted call
 * head reads through it).  A large one is not searched. */
static bool env_dict_may_hold_builtin(ray_t* v) {
    ray_t* vals = ray_dict_slots(v)[1];
    if (!vals || vals->type != RAY_LIST) return false;
    if (vals->len > 64) return true;
    ray_t** es = (ray_t**)ray_data(vals);
    for (int64_t i = 0; i < vals->len; i++) {
        ray_t* e = es[i];
        if (e && !RAY_IS_ERR(e) && (e->type == RAY_UNARY || e->type == RAY_BINARY ||
                                    e->type == RAY_VARY || e->type == RAY_DICT))
            return true;
    }
    return false;
}
static inline bool env_value_may_hold_builtin(ray_t* v) {
    if ((uintptr_t)v <= 31) return false;   /* none, or a sentinel */
    int8_t t = v->type;
    if ((uint8_t)(t - RAY_UNARY) <= RAY_VARY - RAY_UNARY) return true;   /* RAY_UNARY .. RAY_VARY */
    return t == RAY_DICT && env_dict_may_hold_builtin(v);
}

/* Called after the new value is in place: a site that reads the new epoch
 * then finds the new value. */
static inline void env_builtin_moved(void) {
    atomic_fetch_add_explicit(&g_builtin_epoch, 1, memory_order_release);
}

/* The names a `let` has bound in a scope frame that is still on some
 * thread's stack (#2038).  Such a binding hides the global from compiled
 * code called under the frame, yet writes no global, and the frame is the
 * thread's own while the bytecode is shared: so a site whose name may be
 * here is never restamped (ray_env_shadowed), and every run of it resolves
 * the name, on whichever thread.  A count per hash of the name: two names
 * sharing one only keep each other's sites resolving, and a `let` takes no
 * lock and allocates nothing.  Sequentially consistent, as the lock it
 * replaces: a site that stamps after a `let` was counted sees the count. */
enum { SHADOW_BITS = 12 };
static _Atomic uint32_t g_shadow_n[1u << SHADOW_BITS];
static _Atomic bool     g_shadow_all;   /* a frame could not keep a name:
                                         * every name counts as shadowed */

static inline uint32_t shadow_slot(int64_t sym) {
    return (uint32_t)(((uint64_t)sym * UINT64_C(0x9E3779B97F4A7C15)) >> (64 - SHADOW_BITS));
}

static void shadow_reset(void) {
    for (uint32_t i = 0; i < (1u << SHADOW_BITS); i++)
        atomic_store_explicit(&g_shadow_n[i], 0, memory_order_relaxed);
    atomic_store_explicit(&g_shadow_all, false, memory_order_relaxed);
}

static inline int64_t shadow_head(int64_t sym) {
    if (!ray_sym_is_dotted(sym)) return sym;
    const int64_t* segs;
    return ray_sym_segs(sym, &segs) >= 1 ? segs[0] : sym;
}

bool ray_env_shadowed(int64_t sym) {
    if (atomic_load_explicit(&g_shadow_all, memory_order_relaxed)) return true;
    return atomic_load(&g_shadow_n[shadow_slot(shadow_head(sym))]) != 0;
}

/* The frame's names leave the count as it is popped. */
static void env_frame_unshadow(ray_scope_frame_t* f) {
    for (int32_t i = 0; i < f->n_shadows; i++)
        atomic_fetch_sub(&g_shadow_n[shadow_slot(f->shadows[i])], 1);
    if (f->shadows != f->shadows_inline) ray_sys_free(f->shadows);
    f->shadows = f->shadows_inline;
    f->n_shadows = 0;
    f->shadows_cap = RAY_FRAME_SHADOWS;
}

static inline ray_t* env_global_lookup(int64_t sym_id);
static bool env_global_is_builtin_registration(int64_t sym_id);

/* The builtin the global `sym_id` holds when it is the builtin of that
 * name, judged by the object: a builtin whose own registered name
 * (ray_env_builtin_own_sym, a load from the object) is `sym_id`.  So `if`
 * set back to its own object, (set if2 if) (set if if2), is still the
 * builtin, and wins over a column of its name in head position as an
 * untouched one does (#2072, #2225), while a user's alias of it, (set gif
 * if), holds a builtin of another name and stays hidden by a column of
 * its own (#2070).  Borrowed; NULL for anything else. */
static ray_t* env_global_own_builtin(int64_t sym_id) {
    ray_t* v = env_global_lookup(sym_id);
    if (!v || (v->type != RAY_UNARY && v->type != RAY_BINARY && v->type != RAY_VARY)) return NULL;
    return ray_env_builtin_own_sym(v) == sym_id ? v : NULL;
}

#ifdef DEBUG
/* Comparisons a binding makes against the frame's keys and the names its
 * `let`s hide, and the bulk column binds (ray_env_query_bind_begin):
 * what the test of #3200 counts to see binding a wide table stay linear. */
static _Thread_local ray_env_bind_stats_t g_env_bind_stats;
_Thread_local bool ray_env_query_keys_fail_for_test;
void ray_env_bind_stats_for_test(ray_env_bind_stats_t* out) {
    if (out) *out = g_env_bind_stats;
    memset(&g_env_bind_stats, 0, sizeof(g_env_bind_stats));
}
#define ENV_BIND_COUNT(field, n) (g_env_bind_stats.field += (uint64_t)(n))
#else
#define ENV_BIND_COUNT(field, n) ((void)0)
#endif

/* `head` is one of the names frame `f`'s `let`s hide, until it is popped. */
static void env_frame_note(ray_scope_frame_t* f, int64_t head) {
    if (RAY_UNLIKELY(f->n_shadows == f->shadows_cap)) {
        int32_t cap = f->shadows_cap * 2;
        int64_t* t = ray_sys_alloc((size_t)cap * sizeof(int64_t));
        if (!t) {
            atomic_store_explicit(&g_shadow_all, true, memory_order_relaxed);
            env_builtin_moved();
            return;
        }
        memcpy(t, f->shadows, (size_t)f->n_shadows * sizeof(int64_t));
        if (f->shadows != f->shadows_inline) ray_sys_free(f->shadows);
        f->shadows = t;
        f->shadows_cap = cap;
    }
    f->shadows[f->n_shadows++] = head;
    atomic_fetch_add(&g_shadow_n[shadow_slot(head)], 1);
    /* A site stamped while the global held the builtin it baked checks
     * again; one stamped after this reads the count above first. */
    if (RAY_UNLIKELY(env_value_may_hold_builtin(env_global_lookup(head))))
        env_builtin_moved();
}

static void env_note_let(int64_t sym) {
    if (!__VM || __VM->scope_depth <= __VM->scope_base) return;   /* a global write */
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    int64_t head = shadow_head(sym);
    for (int32_t i = 0; i < f->n_shadows; i++) {   /* already recorded */
        ENV_BIND_COUNT(shadow_cmps, 1);
        if (f->shadows[i] == sym || f->shadows[i] == head) return;
    }
    env_frame_note(f, head);
}

/* A frame's value at `i` holding a lazy handle, forced on this, its first
 * read (#1860).  A compiled frame's window (OP_SCOPE_EVAL, OP_IFTREE) binds
 * the frame's slots as they are, and a lazy handle is single-use: read in
 * the window as it stands, a call would extend that very object and the
 * window's result consume it, so the slot would hold a dead handle for the
 * next read.  Forced here, the read gets the concrete value, which replaces
 * the handle in the frame and in each VM slot the frame mirrors, as
 * OP_LOADENV replaces it in its slot.  Nothing is forced unless read, and a
 * read inside timeit or .mem.ts is measured there.  On a failure the
 * bindings are cleared and the error returned (an owned error object). */
static __attribute__((noinline, cold)) ray_t* env_frame_force(ray_scope_frame_t* f, int32_t i) {
    ray_t* lazy = f->vals[i];
    int64_t key = f->keys[i];
    bool shared = lazy->rc > 1;
    ray_t* concrete = ray_lazy_materialize(lazy);   /* consumes the frame's ref */
    bool ok = concrete && !RAY_IS_ERR(concrete);
    env_frames_moved();
    if (!ok && shared) {
        /* The handle failed for every owner and keeps its error
         * (RAY_LAZY_G_FAILED): the bindings keep it too, so a later read
         * raises the value's own error again, not an undefined name. */
        ray_retain(lazy);
        return concrete ? concrete : ray_error("type", "lazy local: materializing answered no value");
    }
    f->vals[i] = ok ? concrete : NULL;
    if (f->slot_values)
        for (int32_t j = 0; j < f->slot_count; j++) {
            int64_t sk = f->slot_names[j] < -1 && !RAY_WINDOW_IS_SPILL(f->slot_names[j])
                ? -2 - f->slot_names[j] : f->slot_names[j];
            if (sk != key || f->slot_values[j] != lazy) continue;
            ray_release(lazy);                       /* the slot's ref */
            if (ok) ray_retain(concrete);
            f->slot_values[j] = ok ? concrete : NULL;
        }
    return ok ? concrete : (concrete ? concrete : ray_error("type", "lazy local: materializing answered no value"));
}

/* A frame's value at `i`, as a read sees it: a lazy handle forced. */
static inline ray_t* env_frame_read(ray_scope_frame_t* f, int32_t i) {
    ray_t* v = f->vals[i];
    return v && ray_is_lazy(v) ? env_frame_force(f, i) : v;
}

/* A read that found the lazy handle `lazy` bound to `sym`: force it at the
 * binding that holds it (env_frame_force), the nearest frame binding that
 * very object to the name.  The lookups themselves stay as they are, so a
 * read of a concrete value costs nothing more; only a lazy one comes here.
 * A lazy value held anywhere else (none is: globals, lets, captures and
 * call frames bind concrete values) is returned as found. */
static __attribute__((noinline, cold)) ray_t* env_force_binding(int64_t sym, ray_t* lazy) {
    for (int32_t d = __VM ? __VM->scope_depth - 1 : -1; d >= 0; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        for (int32_t i = 0; i < f->count; i++)
            if (f->keys[i] == sym && f->vals[i] == lazy) return env_frame_force(f, i);
    }
    return lazy;
}

/* ---- Local scope stack ---- */

/* The scope stack lives on the per-thread VM (core/runtime.h) — one
 * per thread, stable across bytecode invocations.  ray_scope_frame_t
 * and the caps (RAY_SCOPE_CAP / RAY_FRAME_CAP) are defined there.
 * Callers reach env state through eval, whose entry guard rejects
 * threads with no bound VM, so plain __VM derefs are safe below. */

int32_t ray_env_scope_depth(void) { return __VM ? __VM->scope_depth : 0; }

bool ray_env_query_scope_above(int32_t depth) {
    if (!__VM) return false;
    for (int32_t d = depth < __VM->scope_base ? __VM->scope_base : depth; d < __VM->scope_depth; d++)
        if (__VM->scope_stack[d].kind == RAY_SCOPE_QUERY) return true;
    return false;
}
int32_t ray_env_global_count(void) { return g_env.count; }

/* Reverse-map a builtin function object to the symbol it is bound under in the
 * global environment: the first global holding it.  Every builtin, dotted
 * reserved names included, is also bound flat in g_env (see reg_bind's
 * ray_env_bind_flat call), so a pointer scan finds a full name.  Returns the
 * sym_id, or -1 if no global holds `fn`.  Serialization does not use it: the
 * first global holding a builtin may be a user's alias (#3043). */
int64_t ray_env_builtin_sym(const ray_t* fn) {
    if (!fn) return -1;
    for (int32_t i = 0; i < g_env.count; i++)
        if (g_env.vals[i] == fn) return g_env.keys[i];
    return -1;
}

int64_t ray_env_builtin_own_sym(const ray_t* fn) {
    if (!fn || (fn->type != RAY_UNARY && fn->type != RAY_BINARY && fn->type != RAY_VARY))
        return -1;
    return ray_fn_own_sym(fn);
}

/* ---- Registered builtins (#3043) ----
 *
 * Each builtin registration bound under its own registered name, by that
 * name's symbol id, holding a reference: the object a serialized builtin
 * names, whatever any global of that name holds now.  Registration binds
 * every builtin through env_bind_global_impl with the user flag clear,
 * which records it here the first time a name is bound to the object
 * whose own name it is (ray_fn_own_sym); a later binding of the name never
 * replaces it, so a user's (set max min) changes what the text `max`
 * means but not which function a serialized `max` is.  Written while the
 * builtins are registered, read-only afterwards; emptied by
 * ray_env_destroy, as the symbol ids it is indexed by end there too. */
static ray_t** g_env_reg;
static int64_t g_env_reg_cap;

#ifdef DEBUG
static int g_env_reg_fail_test;
void ray_env_reg_fail_for_test(bool on) { g_env_reg_fail_test = on; }
#endif

/* Records a builtin registration; RAY_ERR_OOM when the registry cannot
 * grow to hold it, before anything is bound, so builtin registration's
 * reg_check stops the runtime instead of leaving a builtin out: an
 * unrecorded builtin would go out under the first global holding it,
 * which is the bug this registry fixes. */
static ray_err_t env_reg_note(int64_t sym_id, ray_t* val) {
    if (!val || (val->type != RAY_UNARY && val->type != RAY_BINARY && val->type != RAY_VARY))
        return RAY_OK;
    if (sym_id < 0 || sym_id > INT32_MAX || ray_fn_own_sym(val) != sym_id) return RAY_OK;
    if (sym_id >= g_env_reg_cap) {
#ifdef DEBUG
        if (g_env_reg_fail_test) return RAY_ERR_OOM;
#endif
        int64_t cap = g_env_reg_cap ? g_env_reg_cap : 1024;
        while (cap <= sym_id) cap *= 2;
        ray_t** grown = (ray_t**)ray_sys_realloc(g_env_reg, (size_t)cap * sizeof(ray_t*));
        if (!grown) return RAY_ERR_OOM;
        memset(grown + g_env_reg_cap, 0, (size_t)(cap - g_env_reg_cap) * sizeof(ray_t*));
        g_env_reg = grown;
        g_env_reg_cap = cap;
    }
    if (g_env_reg[sym_id]) return RAY_OK;
    ray_retain(val);
    g_env_reg[sym_id] = val;
    return RAY_OK;
}

/* A name a receiver can read back: the wire carries a NUL-terminated
 * name, so a stored symbol with an embedded NUL byte would arrive cut
 * short (ray_sym_intern_stored admits such legacy names). */
static bool env_sym_wire_ok(int64_t sym_id) {
    ray_t* s = ray_sym_str(sym_id);
    if (!s || RAY_IS_ERR(s)) return false;
    const char* p = ray_str_ptr(s);
    size_t n = ray_str_len(s);
    return p && memchr(p, 0, n) == NULL;
}

static void env_reg_reset(void) {
    for (int64_t i = 0; i < g_env_reg_cap; i++)
        if (g_env_reg[i]) ray_release(g_env_reg[i]);
    ray_sys_free(g_env_reg);
    g_env_reg = NULL;
    g_env_reg_cap = 0;
}

ray_t* ray_env_registered_builtin(int64_t sym_id) {
    return sym_id >= 0 && sym_id < g_env_reg_cap ? g_env_reg[sym_id] : NULL;
}

int64_t ray_env_fn_wire_sym(ray_t* fn) {
    if (!fn || (fn->type != RAY_UNARY && fn->type != RAY_BINARY && fn->type != RAY_VARY))
        return -1;
    /* A builtin, or a copy the core made of one (the same function): its
     * registered name. */
    int64_t own = ray_fn_own_sym(fn);
    ray_t* reg = ray_env_registered_builtin(own);
    if (reg && (reg == fn || (reg->type == fn->type && reg->i64 == fn->i64)))
        return own;
    /* An object the core made for its own use, labelled as a builtin whose
     * function it does not have: no name, not even a global alias holding
     * it, as it would arrive as whatever the receiver binds there. */
    if (reg) return -1;
    /* Anything else (an embedder's native, which has no own name, or a core
     * object of a name no builtin has) goes by a global holding it whose
     * name is no builtin's: the receiver resolves such a name among its own
     * globals, and a builtin's name would resolve to the builtin. */
    for (int32_t i = 0; i < g_env.count; i++)
        if (g_env.vals[i] == fn && !ray_env_registered_builtin(g_env.keys[i]) &&
            env_sym_wire_ok(g_env.keys[i]))
            return g_env.keys[i];
    /* or by the name it carries, when that reaches it (a native bound at a
     * dotted path such as `ns.g`, which no flat global holds).  Globals
     * only, as the receiver resolves it: a local binding is not on the
     * wire, and a local shadowing the name does not stand for it. */
    const char* label = ray_fn_name(fn);
    const char* end = memchr(label, 0, RAY_FN_NAME_INLINE);
    int64_t sym = ray_sym_find(label, end ? (size_t)(end - label) : RAY_FN_NAME_INLINE);
    if (sym >= 0 && !ray_env_registered_builtin(sym) && ray_env_global_path(sym) == fn) return sym;
    return -1;
}

static ray_t* fn_core_own(ray_t* obj, const char* name) {
    if (obj && !RAY_IS_ERR(obj)) ray_fn_set_own_sym(obj, ray_sym_intern(name, strlen(name)));
    return obj;
}
ray_t* ray_fn_core_unary(const char* name, uint8_t fn_attrs, ray_unary_fn fn) {
    return fn_core_own(ray_fn_unary(name, fn_attrs, fn), name);
}
ray_t* ray_fn_core_binary(const char* name, uint8_t fn_attrs, ray_binary_fn fn) {
    return fn_core_own(ray_fn_binary(name, fn_attrs, fn), name);
}
ray_t* ray_fn_core_vary(const char* name, uint8_t fn_attrs, ray_vary_fn fn) {
    return fn_core_own(ray_fn_vary(name, fn_attrs, fn), name);
}

/* Query scopes are synthetic and must not eclipse a caller's lexical
 * parameter/let binding.  Other query frames are deliberately ignored so
 * an inner query can bind a same-named column over an outer query column.
 * Query-local callers push a query frame before probing, so scanning every
 * frame still excludes the binding currently being installed. */
/* A query helper's call frame binds source columns on demand above
 * `table_from`; those are the query's columns, not lexical locals. */
static int32_t env_frame_lexical_count(const ray_scope_frame_t* f) {
    return f->kind == RAY_SCOPE_CALL && f->table ? f->table_from : f->count;
}

/* `in_callee`: the name is looked up for code a compiled frame's text
 * calls (a helper body the planner inlines), so no eval window is its
 * scope; otherwise the nearest window is, and none below it. */
static bool env_tracked_capture(const ray_scope_frame_t* f, int32_t i);
static ray_t* env_lexical_local_impl(int64_t sym_id, bool in_callee, bool force) {
    if (!__VM) return NULL;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) continue;
        if (f->lexical) in_callee = true;
        if (f->eval_window && in_callee) continue;
        int32_t n = env_frame_lexical_count(f);
        for (int32_t i = 0; i < n; i++) {
            if (f->keys[i] != sym_id) continue;
            /* While an aggregate's argument runs once over the query's
             * whole columns, its reads counted (ray_env_row_track_frame,
             * #3164), a closure it calls that captured one of those
             * columns (colcap, or wincap in a compiled closure's window)
             * holds that column, no caller's local: as the query frame it
             * came from, it never eclipses a column of a query nested in
             * the closure's body, (fn [] (select {y: v from: u})) reads
             * u's v.  A row's cell captured, or a closure called anywhere
             * else, keeps hiding it, as before. */
            if (RAY_UNLIKELY(ray_env_row_track_frame >= 0) && d > ray_env_row_track_frame &&
                f->vals[i] && !ray_is_atom(f->vals[i]) && env_tracked_capture(f, i))
                return NULL;
            ray_t* v = f->vals[i];
            if (force && v && ray_is_lazy(v) && RAY_LAZY_GRAPH(v) != RAY_LAZY_G_FAILED) {
                /* The planner takes the value a local holds to decide a plan
                 * and to compile it: a lazy one is settled to its concrete
                 * value here, so the query reads it as it reads that value
                 * (#1868).  A failure keeps the handle bound with its error
                 * (RAY_LAZY_G_FAILED), raised only by a read that happens. */
                ray_t* r = env_frame_force(f, i);
                if (RAY_IS_ERR(r)) { ray_error_free(r); return f->vals[i]; }
                return r;
            }
            return v;
        }
        if (f->eval_window) in_callee = true;
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return NULL;
}

ray_t* ray_env_read_bound(int64_t sym_id, ray_t* lazy) {
    ray_t* v = env_force_binding(sym_id, lazy);
    if (v && !RAY_IS_ERR(v)) ray_retain(v);
    return v;
}

ray_t* ray_env_get_lexical_local(int64_t sym_id) {
    return env_lexical_local_impl(sym_id, false, true);
}

ray_t* ray_env_get_lexical_local_callee(int64_t sym_id) {
    return env_lexical_local_impl(sym_id, true, true);
}

int32_t ray_env_lexical_scope_depth(int64_t sym_id) {
    if (!__VM) return -1;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) continue;
        int32_t n = env_frame_lexical_count(f);
        for (int32_t i = 0; i < n; i++)
            if (f->keys[i] == sym_id) return d + 1;
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return -1;
}

ray_t* ray_env_peek_lexical_local(int64_t sym_id) {
    return env_lexical_local_impl(sym_id, false, false);
}

bool ray_env_has_lexical_local(int64_t sym_id) {
    return ray_env_peek_lexical_local(sym_id) != NULL;   /* a test, no read */
}

/* Is any name bound where ray_env_has_lexical_local looks?  The same frames,
 * so false means it is false for every name. */
bool ray_env_any_lexical_local(void) {
    if (!__VM) return false;
    bool in_callee = false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) continue;
        if (f->lexical) in_callee = true;
        if (f->eval_window && in_callee) continue;
        if (env_frame_lexical_count(f) > 0) return true;
        if (f->eval_window) in_callee = true;
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return false;
}

/* Does a frame a call's head is looked up through (ray_env_get_head, and
 * the planner's agg_head_fn) bind one of the `n` names `syms`, or is a
 * helper's call frame over a table among them (it binds columns as they
 * are read)?  No: each of those names, as a head, is its global. */
bool ray_env_frames_bind_any(const int64_t* syms, int n) {
    if (!__VM) return false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_CALL && f->table) return true;
        for (int32_t i = 0; i < f->count; i++)
            for (int k = 0; k < n; k++)
                if (f->keys[i] == syms[k]) return true;
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return false;
}

static ray_err_t env_let_rows(int64_t, ray_t*, uint8_t, bool);

ray_err_t ray_env_set_query_local(int64_t sym_id, ray_t* val) {
    if (ray_env_has_lexical_local(sym_id)) return RAY_OK;
    return env_let_rows(sym_id, val, 1, true);
}

static _Thread_local uint32_t g_query_serial;

uint32_t ray_env_query_serial(void) {
    if (!__VM) return 0;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--)
        if (__VM->scope_stack[d].kind == RAY_SCOPE_QUERY) return __VM->scope_stack[d].serial;
    return 0;
}

ray_t* ray_env_capture_locals(void) {
    return ray_env_capture_locals_rows(NULL, NULL, NULL, 0);
}

/* Cached `self` sym id for ray_env_scope_bind and the capture below —
 * interned once per sym table generation; invalidated alongside the hook
 * syms (env_reset_cached_syms). */
static int64_t g_self_sym = -1;

static ray_scope_frame_t* env_spill_frame(ray_t* rec);

#ifdef DEBUG
_Thread_local ray_env_closure_stats_t ray_env_closure_stats_for_test;
static _Thread_local uint64_t g_bind_probes;   /* keys env_frame_bind_at compared */
#define ENV_CLOSURE_STAT(field) ((void)ray_env_closure_stats_for_test.field++)
#define ENV_BIND_PROBE() ((void)g_bind_probes++)
#else
#define ENV_CLOSURE_STAT(field) ((void)0)
#define ENV_BIND_PROBE() ((void)0)
#endif

/* The names a capture took from the frames it has walked, the first keys
 * when it enters a frame.  A frame binds a name once (env_frame_bind_at),
 * so only these can repeat a name of the frame being walked, never the
 * frame's own.  A small capture, or one whose lookups in the frame cost
 * little to scan, scans them, with no bookkeeping; otherwise `slots` is an
 * open-addressed table of key index + 1 (0: empty), at most half full, in
 * a pooled block (ray_sys_alloc would map one, a syscall pair per
 * closure). */
typedef struct {
    int64_t   indexed;   /* keys[0 .. indexed) are in the table */
    ray_t*    storage;   /* the table's block; NULL: none was needed, or memory is short */
    uint32_t* slots;
    uint64_t  mask;
} env_captured_t;
#define ENV_CAPTURE_SCAN_KEYS  64     /* so a small capture allocates nothing */
#define ENV_CAPTURE_SCAN_NAMES 8
#define ENV_CAPTURE_SCAN_WORK  4096   /* keys x names a frame scans at most */

static inline uint64_t env_captured_slot(int64_t sym, uint64_t mask) {
    return (((uint64_t)sym * UINT64_C(0x9E3779B97F4A7C15)) >> 32) & mask;
}

static inline void env_captured_free(env_captured_t* c) {
    if (c->storage) ray_free(c->storage);
}

/* The walk enters a frame of `names` names with more than
 * ENV_CAPTURE_SCAN_KEYS keys captured, the first `n`: true to scan them,
 * false to look them up in the table, indexed now.  Memory short for the
 * table: scanned, slower, as complete. */
static __attribute__((noinline)) bool env_captured_index(env_captured_t* c, const int64_t* key_ids, int64_t n,
                                                         int32_t names) {
    if (names <= ENV_CAPTURE_SCAN_NAMES || (uint64_t)n * (uint64_t)names <= ENV_CAPTURE_SCAN_WORK) return true;
    if (!c->storage || (uint64_t)n * 2 > c->mask + 1) {
        uint64_t size = 256;
        while (size < (uint64_t)n * 2) size *= 2;
        env_captured_free(c);
        c->indexed = 0;
        c->storage = ray_alloc((size_t)size * sizeof(uint32_t));
        ENV_CLOSURE_STAT(index_allocs);
        if (!c->storage || RAY_IS_ERR(c->storage)) {
            c->storage = NULL;
            return true;
        }
        c->slots = (uint32_t*)ray_data(c->storage);
        memset(c->slots, 0, (size_t)size * sizeof(uint32_t));
        c->mask = size - 1;
    }
    for (int64_t k = c->indexed; k < n; k++) {
        uint64_t s = env_captured_slot(key_ids[k], c->mask);
        while (c->slots[s]) { ENV_CLOSURE_STAT(capture_probes); s = (s + 1) & c->mask; }
        c->slots[s] = (uint32_t)(k + 1);
    }
    c->indexed = n;
    return false;
}

/* The walk enters a frame of `names` names, `n` keys captured so far:
 * true to scan them, false to look them up in the table.  One compare
 * inline; the frame's loop keeps `n` and the answer in locals. */
static inline bool env_captured_scan(env_captured_t* c, const int64_t* key_ids, int64_t n, int32_t names) {
    return RAY_LIKELY(n <= ENV_CAPTURE_SCAN_KEYS) || env_captured_index(c, key_ids, n, names);
}

/* Whether `sym` is among keys[0 .. n), scanned or looked up. */
static inline bool env_captured_has(const env_captured_t* c, const int64_t* key_ids, int64_t n, bool scan,
                                    int64_t sym) {
    if (RAY_LIKELY(scan)) {
        for (int64_t k = 0; k < n; k++) {
            ENV_CLOSURE_STAT(capture_probes);
            if (key_ids[k] == sym) return true;
        }
        return false;
    }
    for (uint64_t s = env_captured_slot(sym, c->mask); c->slots[s]; s = (s + 1) & c->mask) {
        ENV_CLOSURE_STAT(capture_probes);
        if (key_ids[c->slots[s] - 1] == sym) return true;
    }
    return false;
}

/* The first slot from `i` of frame `f` a closure may capture, or f->count:
 * a bound name, not `self` (inside the closure it is the closure itself)
 * nor a private query name unless an aggregate-local binding was explicitly
 * substituted into the literal body.  A loop of its own, so the slots a
 * query frame mostly holds are passed over without the capture's work. */
static inline int32_t env_capturable_from(const ray_scope_frame_t* f, int32_t i, int64_t self,
                                          ray_query_capture_t* reads, ray_t** body, int64_t nbody) {
    for (; i < f->count; i++)
        if (f->vals[i] && f->keys[i] != self &&
            (!ray_sym_is_private(f->keys[i]) || (body && ray_query_captures_agg_local(reads, body, nbody, f->keys[i])))) break;
    return i;
}

/* A compiled window's frame `f`: the names its scopes' spill frames hold
 * (#2081), innermost first, are captured after the window's own, as the
 * tree walker's closure captures the frames around it.  Appends to keys,
 * *vals and the flags; NULL, or an error (owned), *vals then released or
 * NULL. */
static __attribute__((noinline, cold)) ray_t* env_capture_spills(ray_scope_frame_t* f, ray_t* keys, ray_t** vals,
                                                                 env_captured_t* seen, uint8_t* fl, int64_t* nflags,
                                                                 bool outer, bool* any_flag) {
    int64_t* key_ids = (int64_t*)ray_data(keys);
    for (int32_t s = f->slot_count - 1; s >= 0; s--) {
        if (!RAY_WINDOW_IS_SPILL(f->slot_names[s])) continue;
        ray_scope_frame_t* sf = env_spill_frame(f->slot_values[s]);
        if (!sf) continue;
        int64_t before = keys->len;
        bool scan = env_captured_scan(seen, key_ids, before, sf->count);
        for (int32_t i = 0; (i = env_capturable_from(sf, i, g_self_sym, NULL, NULL, 0)) < sf->count; i++) {
            if (env_captured_has(seen, key_ids, before, scan, sf->keys[i])) continue;
            if (ray_is_lazy(sf->vals[i])) {
                ray_t* concrete = env_frame_force(sf, i);
                if (RAY_IS_ERR(concrete)) { ray_release(*vals); *vals = NULL; return concrete; }
            }
            key_ids[keys->len++] = sf->keys[i];
            uint8_t r = outer ? 0 : sf->rows[i];
            fl[(*nflags)++] = r;
            if (r) *any_flag = true;
            *vals = ray_list_append_take(*vals, sf->vals[i]);
            if (!*vals || RAY_IS_ERR(*vals)) {
                ray_t* e = *vals ? *vals : ray_error("oom", NULL);
                *vals = NULL;
                return e;
            }
        }
    }
    return NULL;
}

/* The frames a closure made now captures, walked top to bottom: appends
 * to keys, *vals and the flags (fl, *nflags, *any_flag).  `wide` (a
 * constant): the capture may take more than ENV_CAPTURE_SCAN_KEYS names,
 * so a frame entered past them may look them up in `seen`'s table; a
 * narrow walk compiles to the scan alone.  NULL, or an error (owned),
 * *vals then released or NULL. */
static inline __attribute__((always_inline)) ray_t* env_capture_walk(ray_t* keys, ray_t** vals_out, uint8_t* fl,
                                                                     int64_t* nflags_out, bool* any_flag_out,
                                                                     env_captured_t* seen, const bool wide,
                                                                     ray_t** body, int64_t nbody) {
    int64_t* key_ids = (int64_t*)ray_data(keys);
    ray_t* vals = *vals_out;
    ray_t* err = NULL;
    int64_t nflags = 0;
    bool any_flag = false, outer = false;
    ray_query_capture_t reads = { 0 };
    const int64_t self = g_self_sym;
    /* Top-to-bottom flattening preserves ordinary lexical lookup: the first
     * occurrence of a name is the value visible at closure creation.  `self`
     * is never captured: inside the closure it is the closure itself. */
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        int64_t before = keys->len;   /* only these can repeat a name of f */
        bool scan = true;
        if (wide && RAY_UNLIKELY(before > ENV_CAPTURE_SCAN_KEYS))
            scan = env_captured_index(seen, key_ids, before, f->count);
        for (int32_t i = 0; (i = env_capturable_from(f, i, self, &reads, body, nbody)) < f->count; i++) {
            if (before && env_captured_has(seen, key_ids, before, scan, f->keys[i])) continue;
            key_ids[keys->len++] = f->keys[i];
            uint8_t r = outer ? 0 : f->rows[i];
            /* a column of the innermost query (#2072): marked on a flag
             * already set, so a closure keeps its flags as before */
            if ((r & (uint8_t)~RAY_ROWS_MARKS) == 1 && (f->kind == RAY_SCOPE_QUERY ||
                           (f->kind == RAY_SCOPE_CALL && f->table && i >= f->table_from) ||
                           (i < 64 && ((f->colcap >> i) & 1))))
                r |= RAY_CAP_COLUMN;
            fl[nflags++] = r;
            if (r) any_flag = true;
            if (ray_is_lazy(f->vals[i])) {
                /* A lazy handle is single-use: capture (and keep bound) the
                 * concrete value, or the closure's second call would read a
                 * handle its first call consumed; a VM slot the frame
                 * mirrors keeps it too (env_frame_force). */
                ray_t* concrete = env_frame_force(f, i);
                if (RAY_IS_ERR(concrete)) { err = concrete; goto out; }
            }
            vals = ray_list_append_take(vals, f->vals[i]);
            if (!vals || RAY_IS_ERR(vals)) {
                err = vals ? vals : ray_error("oom", NULL);
                vals = NULL;
                goto out;
            }
        }
        if (RAY_UNLIKELY(f->slot_names != NULL)) {
            err = env_capture_spills(f, keys, &vals, seen, fl, &nflags, outer, &any_flag);
            if (err) goto out;
        }
        if (f->kind == RAY_SCOPE_QUERY) outer = true;
        /* An eval window is the evaluated text's scope: what lies below it
         * belongs to the caller of the code that evaluated the text. */
        if (f->kind == RAY_SCOPE_CALL || f->lexical || f->eval_window) break;
    }
out:
    if (RAY_UNLIKELY(reads.storage != NULL)) ray_free(reads.storage);
    *vals_out = vals;
    *nflags_out = nflags;
    *any_flag_out = any_flag;
    return err;
}

ray_t* ray_env_capture_locals_rows(ray_t** flags_out, uint32_t* serial_out, ray_t** body, int64_t nbody) {
    if (flags_out) *flags_out = NULL;
    if (serial_out) *serial_out = 0;
    if (!__VM || __VM->scope_depth == 0) return NULL;
    int64_t capacity = 0;
    for (int32_t d = 0; d < __VM->scope_depth; d++)
        capacity += __VM->scope_stack[d].count;
    if (capacity == 0) return NULL;

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, capacity);
    ray_t* vals = ray_list_new(capacity);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else if (keys) ray_release(keys);
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else if (vals) ray_release(vals);
        return ray_error("oom", NULL);
    }

    /* The captures' row provenance, relative to the innermost query: a
     * binding below that query's frame is plain data for it.  Most
     * closures are made outside any query, so the flags are gathered in
     * a small local buffer and become a vector only when one is set. */
    uint8_t fbuf[256];
    ray_t* flags = NULL;
    uint8_t* fl = fbuf;
    if (capacity > (int64_t)sizeof fbuf) {
        flags = ray_vec_new(RAY_U8, capacity);
        if (!flags || RAY_IS_ERR(flags)) { ray_release(keys); ray_release(vals); return flags ? flags : ray_error("oom", NULL); }
        fl = (uint8_t*)ray_data(flags);
    }
    int64_t nflags = 0;
    bool any_flag = false;
    env_captured_t seen;
    seen.storage = NULL;   /* the rest is set when a table is made */
    ENV_CLOSURE_STAT(captures);
    if (g_self_sym < 0) g_self_sym = ray_sym_intern("self", 4);
    /* No more keys than names bound (a name is taken once): a capture of
     * at most ENV_CAPTURE_SCAN_KEYS scans, with no table nor code for one. */
    ray_t* err = capacity <= ENV_CAPTURE_SCAN_KEYS
               ? env_capture_walk(keys, &vals, fl, &nflags, &any_flag, &seen, false, body, nbody)
               : env_capture_walk(keys, &vals, fl, &nflags, &any_flag, &seen, true, body, nbody);
    if (RAY_UNLIKELY(seen.storage != NULL)) ray_free(seen.storage);
    if (RAY_UNLIKELY(err != NULL)) {
        ray_release(keys); if (vals) ray_release(vals); if (flags) ray_release(flags);
        return err;
    }
    if (keys->len == 0) {
        ray_release(keys);
        ray_release(vals);
        if (flags) ray_release(flags);
        return NULL;
    }
    if (any_flag && flags_out && !flags) {
        flags = ray_vec_new(RAY_U8, nflags);
        if (!flags || RAY_IS_ERR(flags)) { ray_release(keys); ray_release(vals); return flags ? flags : ray_error("oom", NULL); }
        memcpy(ray_data(flags), fbuf, (size_t)nflags);
    }
    if (flags) flags->len = nflags;
    ray_t* capture = ray_dict_new(keys, vals);
    if (capture && !RAY_IS_ERR(capture) && any_flag && flags_out) {
        *flags_out = flags;
        if (serial_out) *serial_out = ray_env_query_serial();
    } else if (flags) ray_release(flags);
    return capture;
}

static ray_err_t env_frame_reserve(ray_scope_frame_t* f, int64_t need);
static void env_frame_append(ray_scope_frame_t* f, int64_t sym_id, ray_t* val, uint8_t rows);

/* A dict's keys are distinct, a capture's by construction and a received
 * closure's as checked (ray_dict_keys_check), so each binds in the fresh
 * frame without a search, until a received dotted name binds its root,
 * which a later key may name again. A captured column stays flat.  The frame is
 * the one just pushed, so a restricted request opened it and may bind in
 * it: ray_env_set_local_rows' access check cannot fail here. */
ray_err_t ray_env_push_capture(ray_t* capture, ray_t* flags, uint32_t serial) {
    ray_err_t pushed = ray_env_push_scope();
    if (pushed != RAY_OK) return pushed;
    if (!capture) return RAY_OK;
    if (capture->type != RAY_DICT) {
        ray_env_pop_scope();
        return RAY_ERR_TYPE;
    }
    ray_t* keys = ray_dict_keys(capture);
    ray_t* vals = ray_dict_vals(capture);
    if (!keys || keys->type != RAY_SYM || !vals || vals->type != RAY_LIST ||
        keys->len != vals->len) {
        ray_env_pop_scope();
        return RAY_ERR_TYPE;
    }
    ray_t** value_items = (ray_t**)ray_data(vals);
    /* The captures' row flags apply only while the query frame the closure
     * was made under is the innermost query; anywhere else they are data. */
    const uint8_t* captured = flags && flags->type == RAY_U8 && flags->len == keys->len
                            ? (const uint8_t*)ray_data(flags) : NULL;
    const uint8_t* fl = captured && serial && serial == ray_env_query_serial() ? captured : NULL;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    ENV_CLOSURE_STAT(replays);
#ifdef DEBUG
    uint64_t probes = g_bind_probes;
#endif
    env_frames_moved();
    ray_err_t err = env_frame_reserve(f, keys->len);
    bool distinct = true;
    for (int64_t i = 0; i < keys->len && err == RAY_OK; i++) {
        int64_t sym = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        uint8_t r = fl ? fl[i] : 0;
        /* A column's name stays flat even after its row provenance expires. */
        if (ray_sym_is_dotted(sym) && !(captured && (captured[i] & RAY_CAP_COLUMN))) distinct = false;
        if (RAY_UNLIKELY(!distinct))
            err = ray_env_set_local_rows(sym, value_items[i], r & (uint8_t)~RAY_CAP_COLUMN);
        else if (RAY_UNLIKELY(ray_sym_is_reserved(sym) && !ray_sym_is_ipc_hook(sym)))
            err = RAY_ERR_RESERVED;
        else if (value_items[i])
            env_frame_append(f, sym, value_items[i], r & (uint8_t)~RAY_CAP_COLUMN);
        if (r & RAY_CAP_COLUMN) {
            int32_t at = f->count - 1;
            if (at >= 0 && at < 64 && f->keys[at] == sym) f->colcap |= UINT64_C(1) << at;
        }
    }
#ifdef DEBUG
    ray_env_closure_stats_for_test.replay_probes += g_bind_probes - probes;
#endif
    if (err != RAY_OK) ray_env_pop_scope();
    return err;
}

/* The five connection-hook sym ids carved out of the reserved-name reject.
 * Populated lazily on first probe; idempotent — ray_sym_intern is content-
 * keyed, so repeated calls return the same id.  The carve-out applies ONLY
 * to these five names; everything else under `.ipc.*` (open/send/close/
 * handle) stays unsettable, as do all `.sys.*` / `.os.*` / etc.
 * Lambda parameters with these names remain forbidden — that's pure
 * shadowing with no legitimate use. */
static int64_t g_ipc_hook_syms[5] = {0};
static bool    g_ipc_hook_syms_ready = false;

/* g_self_sym: see its declaration above ray_env_capture_locals_rows. */

static void ipc_hook_syms_ensure(void) {
    if (g_ipc_hook_syms_ready) return;
    g_ipc_hook_syms[0] = ray_sym_intern(".ipc.on.open",  strlen(".ipc.on.open"));
    g_ipc_hook_syms[1] = ray_sym_intern(".ipc.on.close", strlen(".ipc.on.close"));
    g_ipc_hook_syms[2] = ray_sym_intern(".ipc.on.sync",  strlen(".ipc.on.sync"));
    g_ipc_hook_syms[3] = ray_sym_intern(".ipc.on.async", strlen(".ipc.on.async"));
    g_ipc_hook_syms[4] = ray_sym_intern(".ipc.on.auth",  strlen(".ipc.on.auth"));
    g_ipc_hook_syms_ready = true;
}

bool ray_sym_is_ipc_hook(int64_t sym_id) {
    ipc_hook_syms_ensure();
    for (int i = 0; i < 5; i++)
        if (g_ipc_hook_syms[i] == sym_id) return true;
    return false;
}

int64_t ray_sym_ipc_hook(int idx) {
    if (idx < 0 || idx >= 5) return -1;
    ipc_hook_syms_ensure();
    return g_ipc_hook_syms[idx];
}

static void env_member_reset(void);
ray_err_t ray_env_init(void) {
    env_globals_moved();
    env_member_reset();
    memset(&g_env, 0, sizeof(g_env));
    env_use_inline();
    __VM->scope_depth = 0;
    /* The IPC hook sym IDs are interned lazily on first probe via
     * `ipc_hook_syms_ensure`.  We deliberately do NOT pre-intern here:
     * single-char operator names (`+`, `-`, `*`, …) are registered just
     * after `ray_env_init` returns, and they need the low sym-ID slots.
     * Several call sites (notably `resolve` on tables of small ints)
     * depend on those low IDs corresponding to operator chars so the
     * "slen < 2 / operator-char" guard rejects them.  Stealing IDs 1-5
     * for long dotted names would silently promote `[1 2 3]` columns to
     * SYM.  Lazy interning runs after all builtin registration, so the
     * hook syms land safely past the operator block. */
    return RAY_OK;
}

/* Query-only builtins (ray_env_bind_query_only): set while the builtins are
 * registered, read-only afterwards. */
#define ENV_QUERY_ONLY_CAP 4
static struct { int64_t sym; ray_t* fn; } g_query_only[ENV_QUERY_ONLY_CAP];
static int32_t g_query_only_n;

void ray_env_bind_query_only(int64_t sym_id, ray_t* fn) {
    assert(g_query_only_n < ENV_QUERY_ONLY_CAP && "ray_env_bind_query_only: table full");
    if (g_query_only_n >= ENV_QUERY_ONLY_CAP || !fn) return;
    ray_retain(fn);
    g_query_only[g_query_only_n].sym = sym_id;
    g_query_only[g_query_only_n].fn = fn;
    g_query_only_n++;
}

/* Is `sym_id` a query-only builtin the planner lowers row by row (its
 * RAY_FNQ_ROWWISE flag)?  For a head nothing binds. */
bool ray_env_query_only_rowwise(int64_t sym_id) {
    for (int32_t i = 0; i < g_query_only_n; i++)
        if (g_query_only[i].sym == sym_id) return ray_fn_query_rowwise(g_query_only[i].fn);
    return false;
}

ray_t* ray_env_query_only_fn(int64_t sym_id) {
    for (int32_t i = 0; i < g_query_only_n; i++)
        if (g_query_only[i].sym == sym_id) return g_query_only[i].fn;
    return NULL;
}

/* Query text is being evaluated: a query's frame is met before any call
 * frame, or the call frame met first is a helper's a query called (its
 * source columns visible through its table, ray_env_in_query_helper).  A
 * lambda called outside a query, or isolated from it, is not query text. */
static bool env_in_query_text(void) {
    if (!__VM) return false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) return true;
        if (f->kind == RAY_SCOPE_CALL) return f->table != NULL;
    }
    return false;
}

/* The query-only builtin `sym_id` names, owned, when the name is the head
 * of a call in query text and nothing binds it; NULL otherwise.  A local,
 * a column or a global of that name is what the name means.  The function
 * is handed only to the call that applies it: read as a value (assigned,
 * passed, returned, listed, captured, resolved) the name stays undefined,
 * so the object never reaches a binding, a closure or the serializer. */
static ray_t* env_lookup_flat_impl(int64_t sym_id, uint8_t* rows, bool in_callee);
static ray_t* env_get_impl(int64_t sym_id, bool in_callee);
static ray_t* env_call_frame_value(ray_scope_frame_t* f, int64_t sym_id);
ray_t* ray_env_query_only_head(int64_t sym_id) {
    for (int32_t i = 0; i < g_query_only_n; i++) {
        if (g_query_only[i].sym != sym_id) continue;
        if (!env_in_query_text() || env_lookup_flat_impl(sym_id, NULL, false)) return NULL;
        ray_retain(g_query_only[i].fn);
        return g_query_only[i].fn;
    }
    return NULL;
}

/* A call head whose name binds a value a query gave it, a column, its
 * cell or its group's rows, an output or a local of the query's text,
 * while the name's global holds the builtin of its name (env_global_own_builtin):
 * the builtin, owned, which wins over the column in head position on every
 * route, as an aggregate's name does on the planned one (#2072).  NULL
 * when the name is a function's parameter, a `let` of a lambda's body or a
 * value a closure captured outside a query's columns (a lexical local keeps
 * what it means), a global, or a
 * user's global (which a column hides, #2070).  `in_callee` as for the
 * lookup the head made.  Asked only once the head was found not callable,
 * so a call whose head is callable pays nothing. */
bool ray_query_group_names(int64_t sym);   /* ops/query.c */
static ray_t* env_head_builtin(int64_t sym_id, bool in_callee, bool unbound);
ray_t* ray_env_head_builtin(int64_t sym_id, bool in_callee) {
    return env_head_builtin(sym_id, in_callee, true);
}
/* `unbound`: a name the frames do not bind may still be a column eval's
 * text reads (ray_query_group_names), and a helper's frame is asked; else
 * NULL for either, and for a name no frame binds. */
static ray_t* env_head_builtin(int64_t sym_id, bool in_callee, bool unbound) {
    if (!__VM || ray_sym_is_dotted(sym_id)) return NULL;
    bool column = false, outer = false, compiled = in_callee;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->lexical) in_callee = true;
        if (f->eval_window && in_callee) continue;
        int32_t i = 0;
        while (i < f->count && f->keys[i] != sym_id) i++;
        if (i < f->count) {
            column = f->kind == RAY_SCOPE_QUERY ||
                     (f->kind == RAY_SCOPE_CALL && f->table && i >= f->table_from) ||
                     (i < 64 && ((f->colcap >> i) & 1));
            break;
        }
        if (f->eval_window) in_callee = true;
        if (f->kind == RAY_SCOPE_QUERY) {
            /* the column eval's text reads unbound (env_lookup_flat_walk, #3184) */
            if (unbound && !outer && !compiled && d < ray_eval_text_depth && ray_query_group_names(sym_id)) {
                column = true;
                break;
            }
            outer = true;
        }
        if (f->kind == RAY_SCOPE_CALL) {
            if (!unbound) return NULL;   /* the helper's frame reads it (env_call_frame_value) */
            column = f->table && f->table->type == RAY_TABLE && ray_table_slot(f->table, sym_id);
            break;
        }
    }
    if (!column) return NULL;
    ray_t* fn = env_global_own_builtin(sym_id);
    if (fn) ray_retain(fn);
    return fn;
}

/* ray_env_get for a call's head: what the name is bound to, or, when
 * that is a query's column (no function), the builtin of that name that
 * wins over it in head position (ray_env_head_builtin).  Borrowed. */
ray_t* ray_env_get_head(int64_t sym_id) {
    /* The walk of env_lookup_flat_impl, which a head found outside the
     * frames, or found callable, leaves at that: only a value no function
     * that a frame holds asks whether it is a column (#2072). */
    if (__VM) {
        bool in_callee = false;
        for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
            ray_scope_frame_t* f = &__VM->scope_stack[d];
            if (f->lexical) in_callee = true;
            if (f->eval_window && in_callee) continue;
            ray_t* v = NULL;
            for (int32_t i = 0; i < f->count; i++)
                if (f->keys[i] == sym_id) { v = f->vals[i]; goto found; }
            if (f->eval_window) in_callee = true;
            if (f->kind == RAY_SCOPE_CALL) {
                v = env_call_frame_value(f, sym_id);
                if (v) goto found;
                break;
            }
            continue;
        found:
            if (RAY_UNLIKELY(v && (uint8_t)(v->type - RAY_LAMBDA) > RAY_VARY - RAY_LAMBDA)) {
                ray_t* fn = ray_env_head_builtin(sym_id, false);
                if (fn) { ray_release(fn); return fn; }   /* the global keeps it alive */
            }
            return v;
        }
    }
    ray_t* g = env_global_lookup(sym_id);
    if (g || !ray_sym_is_dotted(sym_id)) return g;
    return env_get_impl(sym_id, false);   /* a dotted path */
}

/* ray_env_get_head as the planner asks it for a call head.  A name whose
 * bit the top frame's `names` lacks is bound in no frame, so it is its
 * global's and `*framed` is false (no lexical local binds it either): one
 * bit test where the walk compared every frame's keys.  Otherwise the full
 * lookup answers and `*framed` is true. */
ray_t* ray_env_get_query_head(int64_t sym_id, bool* framed) {
    ray_vm_t* vm = __VM;
    if (vm && vm->scope_depth > 0 &&
        RAY_UNLIKELY((vm->scope_stack[vm->scope_depth - 1].names >> ((uint64_t)sym_id & 63)) & 1)) {
        *framed = true;
        return ray_env_get_head(sym_id);
    }
    *framed = false;
    ray_t* g = env_global_lookup(sym_id);
    if (RAY_LIKELY(g != NULL) || !ray_sym_is_dotted(sym_id)) return g;
    return env_get_impl(sym_id, false);   /* a dotted path */
}

bool ray_env_global_builtin(int64_t sym_id) {
    return env_global_own_builtin(sym_id) != NULL;
}

ray_t* ray_env_builtin_global(int64_t sym_id) {
    ray_t* fn = env_global_own_builtin(sym_id);
    if (fn) ray_retain(fn);
    return fn;
}

void ray_env_destroy(void) {
    ray_env_set_first_head(NULL);
    env_globals_moved();
    /* Pop any remaining scopes */
    while (__VM->scope_depth > 0) ray_env_pop_scope();
    for (int32_t i = 0; i < g_env.count; i++) {
        if (g_env.vals[i]) ray_release(g_env.vals[i]);
    }
    for (int32_t i = 0; i < g_env.n_retired; i++) ray_sys_free(g_env.retired[i]);
    if (g_env.keys != g_env_inline.keys) {
        ray_sys_free(g_env.keys);
        ray_sys_free(g_env.vals);
        ray_sys_free(g_env.user);
    }
    for (uint64_t i = 0; i < g_env.dir->n; i++) {
        env_page_t* p = atomic_load_explicit(&g_env.dir->page[i], memory_order_relaxed);
        if (p && p != &g_env_inline.page) ray_sys_free(p);
    }
    if (g_env.dir != ENV_DIR_INLINE) ray_sys_free(g_env.dir);
    env_member_reset();
    memset(&g_env, 0, sizeof(g_env));
    env_use_inline();
    env_reg_reset();
    for (int32_t i = 0; i < g_query_only_n; i++) ray_release(g_query_only[i].fn);
    memset(g_query_only, 0, sizeof(g_query_only));
    g_query_only_n = 0;
    /* Invalidate the IPC hook sym cache: the runtime destroy path tears
     * down the sym table too, so the cached sym IDs in `g_ipc_hook_syms`
     * are stale by the time the next runtime spins up.  Reset the flag
     * so the next ray_env_init re-interns fresh IDs from the new sym
     * table. */
    g_ipc_hook_syms_ready = false;
    g_self_sym = -1;
    shadow_reset();
}

/* Flat (non-dotted) lookup — scope stack top-down, then global env.
 * Returns NULL if not bound.  Always used as the head-segment resolver
 * for dotted paths, and as the fast path for plain names. */
static ray_err_t env_frame_bind(ray_scope_frame_t* f, int64_t sym_id, ray_t* val);
static ray_err_t env_frame_bind_rows(ray_scope_frame_t* f, int64_t sym_id, ray_t* val, uint8_t rows);
ray_t* ray_query_helper_value(int64_t sym);   /* ops/query.c */
ray_t* ray_query_group_read(int64_t sym);     /* owned group slice, or NULL */
void ray_query_eval_bound_read(int32_t frame);

/* A lookup that reaches a query helper's call frame: a free name that is
 * a source column binds, on first use, to what the query's own expressions
 * see for it (the column, or the current row's cell); the frame owns that
 * binding for the call, so a source column shadows a global of the same
 * name here as it does in a body the planner inlines.  Any other name
 * falls through to the globals.  The frame grows past RAY_FRAME_CAP on
 * demand; only an allocation failure leaves the name unbound. */
static ray_t* env_call_frame_value(ray_scope_frame_t* f, int64_t sym_id) {
    if (!f->table) return NULL;
    /* The query decides what the column means here: the row's cell, the
     * group's rows or the whole column.  Nothing below the frame is read,
     * so a caller's locals stay hidden. */
    ray_t* v = ray_query_helper_value(sym_id);
    if (!v) return NULL;
    if (RAY_IS_ERR(v)) { ray_error_free(v); return NULL; }
    ray_err_t err = env_frame_bind_rows(f, sym_id, v, 1);
    /* a marked string or symbol cell; a number's attrs are clear, so it
     * is one test */
    if (__builtin_expect(v->attrs & (RAY_ATTR_STR_CELL | RAY_ATTR_STR_COLCELL | RAY_ATTR_SYM_COLCELL), 0) &&
        (unsigned)(v->type + RAY_STR) <= 1u)
        f->cells_marked = 1;
    ray_release(v);
    return err == RAY_OK ? f->vals[f->count - 1] : NULL;
}

/* A global by name, on any thread, with no lock: the name's cell (see
 * g_env).  An id past the directory, or in a range with no page, was never
 * bound. */
/* first's private name (RAY_FIRST_HEAD_ID), answered with no binding: no
 * cell, listing, count or snapshot holds it, and no program can bind it
 * (#2718).  Set once at startup (ray_env_set_first_head). */
static ray_t* g_first_head;
void ray_env_set_first_head(ray_t* fn) {
    if (fn) ray_retain(fn);
    if (g_first_head) ray_release(g_first_head);
    g_first_head = fn;
}

static inline ray_t* env_global_lookup(int64_t sym_id) {
    env_dir_t* d = __atomic_load_n(&g_env.dir, __ATOMIC_ACQUIRE);
    uint64_t hi = (uint64_t)sym_id >> ENV_PAGE_BITS;
    /* past the directory: never bound, but for first's private name */
    if (__builtin_expect(hi >= d->n, 0)) return sym_id == RAY_FIRST_HEAD_ID ? g_first_head : NULL;
    env_page_t* p = atomic_load_explicit(&d->page[hi], memory_order_acquire);
    if (__builtin_expect(!p, 0)) return NULL;
    return atomic_load_explicit(&p->val[sym_id & (ENV_PAGE_CELLS - 1)], memory_order_acquire);
}

/* The frame whose bindings' reads are counted, -1 for none, and their
 * count: a keyless select's aggregate learns whether its argument's run
 * read the query's columns (src/ops/query.c, #3164). */
_Thread_local int32_t ray_env_row_track_frame = -1;
_Thread_local uint64_t ray_env_row_reads;
_Thread_local uint64_t ray_env_row_let_reads;
/* The frames of the enclosing counts, a query nested in an argument whose
 * reads are counted counting its own (ray_env_row_track_frame), and the
 * reads made of them meanwhile: still reads of the enclosing argument. */
_Thread_local int32_t ray_env_row_outer[RAY_ENV_ROW_OUTER_MAX];
_Thread_local int32_t ray_env_row_outer_n;
_Thread_local uint64_t ray_env_row_outer_reads;

/* Is binding `i` of `f`, a frame above the counted one, a closure's capture
 * of one of the counted frame's columns?  Marked so (colcap, wincap) in the
 * 64 slots the masks hold; past them, the very value the counted frame
 * binds under that name, which a capture of the column holds (#3164). */
static bool env_tracked_capture(const ray_scope_frame_t* f, int32_t i) {
    if (i < 64) return ((f->colcap | f->wincap) >> i) & 1;
    ray_t* v = f->vals[i];
    int32_t t = ray_env_row_track_frame;
    if (!v || ray_is_atom(v) || t < __VM->scope_base || t >= __VM->scope_depth) return false;
    const ray_scope_frame_t* q = &__VM->scope_stack[t];
    for (int32_t j = 0; j < q->count; j++)
        if (q->keys[j] == f->keys[i]) return q->vals[j] == v;
    return false;
}

/* A helper binds a free column in its own call frame. Count it only
 * inside eval of the tracked query, never for a nested query (#3527). */
static __attribute__((noinline)) void env_count_helper_read(int32_t t) {
    if (ray_eval_text_depth > t && !ray_env_query_scope_above(t + 1)) ray_env_row_reads++;
}

/* A value read of binding `i` of frame `d`, `f`, while reads are counted:
 * one of the counted frame's, or of a capture of its column; or one of an
 * enclosing count's frame (ray_env_row_outer). */
static inline bool query_user_let(const ray_scope_frame_t* f, int32_t i);
static __attribute__((noinline)) void env_count_read(const ray_scope_frame_t* f, int32_t d, int32_t i) {
    int32_t t = ray_env_row_track_frame;
    if (d == t || (d > t && env_tracked_capture(f, i))) {
        ray_env_row_reads++;
        if (d == t && f->kind == RAY_SCOPE_QUERY && query_user_let(f, i)) ray_env_row_let_reads++;
        return;
    }
    if (d > t && f->kind == RAY_SCOPE_CALL && f->table && i >= f->table_from)
        env_count_helper_read(t);
    for (int32_t k = 0; d < t && k < ray_env_row_outer_n; k++)
        if (ray_env_row_outer[k] == d) {
            ray_env_row_outer_reads++;
            return;
        }
}

/* `rows`, when given, is set when the value is a query source column (or
 * its cell) read through a helper's call frame.  `in_callee`: the lookup
 * is made by compiled code, whose own names are slots, so an `eval`
 * window on the stack belongs to a caller; the tree walker gets there
 * once it passes a lambda call's frame (`lexical`). */
RAY_INLINE ray_t* env_lookup_flat_walk(int64_t sym_id, uint8_t* rows, bool in_callee, int32_t skip, ray_t** owned,
                                        bool counted) {
    /* FFI/embedding callers reach this on threads that never bound a VM
     * (cf. ray_env_get_local, already guarded). Such a thread has no
     * local scopes; global bindings must still resolve. */
    if (__VM) {
        /* Provenance is relative to the innermost query: a binding below
         * that query's frame belongs to an outer context and is plain data
         * for the inner one. */
        bool outer = false;
        for (int32_t d = __VM->scope_depth - 1 - skip; d >= __VM->scope_base; d--) {
            ray_scope_frame_t* f = &__VM->scope_stack[d];
            if (f->lexical) in_callee = true;
            if (f->eval_window && in_callee) continue;
            for (int32_t i = 0; i < f->count; i++) {
                if (f->keys[i] != sym_id) continue;
                if (rows) *rows = outer ? RAY_ROWS_OUTER : f->rows[i];
                if (owned && f->kind == RAY_SCOPE_QUERY && f->rows[i] == 1) ray_query_eval_bound_read(d);
                /* a value read, not a planner's probe of the name, of the
                 * counted frame, of a capture of its column a closure
                 * called since binds, or of an enclosing count's frame
                 * (env_count_read, #3164) */
                if (counted && RAY_UNLIKELY(ray_env_row_track_frame >= 0)) env_count_read(f, d, i);
                return f->vals[i];
            }
            /* The text's own window is the one nearest it; a window below
             * belongs to whoever called the code that evaluated it. */
            if (f->eval_window) in_callee = true;
            if (f->kind == RAY_SCOPE_QUERY) {
                /* A value read that missed the visible bindings can name
                 * a column only inside eval (#3184). Never load one for
                 * a planner probe, or through an inner query's frame. */
                if (owned && !outer && d < ray_eval_text_depth && (*owned = ray_query_group_read(sym_id))) {
                    *rows = 1;
                    return NULL;
                }
                outer = true;
            }
            if (f->kind == RAY_SCOPE_CALL) {
                ray_t* v = env_call_frame_value(f, sym_id);
                if (v) {
                    if (rows) *rows = outer ? RAY_ROWS_OUTER : 1;
                    /* First read just appended the binding. Later reads
                     * find it in the loop above. */
                    if (counted && RAY_UNLIKELY(ray_env_row_track_frame >= 0))
                        env_count_helper_read(ray_env_row_track_frame);
                    return v;
                }
                break;
            }
        }
    }
    return env_global_lookup(sym_id);
}

/* The ordinary walk: `owned` is a constant NULL, so the group read below
 * folds away and plain lookups keep their cost (#3184). */
static ray_t* env_lookup_flat_from(int64_t sym_id, uint8_t* rows, bool in_callee, int32_t skip) {
    return env_lookup_flat_walk(sym_id, rows, in_callee, skip, NULL, false);
}

/* The same walk for the evaluator's read of a name's value (env_resolve_impl,
 * ray_env_resolve_bound): only such a read counts in ray_env_row_reads, never
 * a lookup the planner makes to judge a name (ray_env_get), so a nested
 * query's probe of a name the outer query binds reads nothing (#3164). */
static ray_t* env_lookup_flat_read(int64_t sym_id, uint8_t* rows, bool in_callee) {
    return env_lookup_flat_walk(sym_id, rows, in_callee, 0, NULL, true);
}

/* The same walk for a value read inside `eval` text that a grouped query
 * runs: a column the text names may load from the query's group (#3184).
 * Kept out of line so only that case pays for it. */
static __attribute__((noinline, cold)) ray_t* env_lookup_flat_eval(int64_t sym_id, uint8_t* rows, bool in_callee, ray_t** owned) {
    return env_lookup_flat_walk(sym_id, rows, in_callee, 0, owned, true);
}

static ray_t* env_lookup_flat_impl(int64_t sym_id, uint8_t* rows, bool in_callee) {
    return env_lookup_flat_from(sym_id, rows, in_callee, 0);
}

ray_t* ray_env_get_before_query(int64_t sym_id) {
    return env_lookup_flat_from(sym_id, NULL, false, 1);
}

ray_t* ray_env_get_local(int64_t sym_id) {
    if (!__VM) return NULL;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        for (int32_t i = 0; i < f->count; i++)
            if (f->keys[i] == sym_id) return f->vals[i];
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return NULL;
}

/* Borrowed lookup.  A NULL for a dotted path into a table may also mean the
 * column failed to load (the detail is in ray_error_msg()); ray_env_resolve
 * returns that failure as an error instead. */
static ray_t* env_get_impl(int64_t sym_id, bool in_callee);
ray_t* ray_env_get(int64_t sym_id) {
    return env_get_impl(sym_id, false);
}

/* ray_env_get for a body being compiled: it is a callee of whatever is on
 * the scope stack, so an `eval` window there is not its scope. */
ray_t* ray_env_get_compiled(int64_t sym_id) {
    return env_get_impl(sym_id, true);
}

/* ray_env_get (ray_env_get_compiled when `in_callee`) of a name whose value
 * the planner takes as data, a const node of a query's free name: a read,
 * counted as the evaluator's is (env_lookup_flat_read), so a nested query
 * reading a column the outer query binds reads it (#3164). */
ray_t* ray_env_get_read(int64_t sym_id, bool in_callee) {
    if (RAY_UNLIKELY(ray_env_row_track_frame >= 0) && !ray_sym_is_dotted(sym_id)) {
        ray_t* flat = env_lookup_flat_read(sym_id, NULL, in_callee);
        if (flat) return flat;
    }
    return env_get_impl(sym_id, in_callee);
}

static ray_t* env_get_impl(int64_t sym_id, bool in_callee) {
    /* Flat lookup first — covers every non-dotted name AND every
     * reserved builtin like `.sys.gc` which is bound both flat (for
     * O(1) resolution + prefix enumeration) and inside the `.sys`
     * namespace dict (for REPL introspection). */
    ray_t* flat = env_lookup_flat_impl(sym_id, NULL, in_callee);
    if (flat) return flat;
    if (!ray_sym_is_dotted(sym_id)) return NULL;

    /* Dotted walk: head resolves via scope+global, rest are sym-keyed
     * container probes — dicts probe the keys SYM vec and read the
     * matching slot from the vals LIST, tables look up by schema sym
     * id, anything else is surfaced as "undefined" (NULL).  Missing
     * intermediate keys also return NULL so the evaluator's name-error
     * reporting stays consistent with plain names.  Returning env-owned
     * pointers (never fresh allocations) keeps the caller's retain/release
     * balance correct. */
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2) return NULL;  /* defensive — dotted bit without segments */

    ray_t* v = env_lookup_flat_impl(segs[0], NULL, in_callee);
    for (int i = 1; v && i < n; i++) {
        v = ray_container_probe_sym(v, segs[i]);
        if (v && RAY_IS_ERR(v)) {
            /* A borrowed-ref API has no channel for the owned error: report
             * "undefined"; ray_env_resolve (the evaluator's path) surfaces it. */
            ray_error_free(v);
            return NULL;
        }
    }
    return v;
}

/* Owned-ref variant.  Always returns rc>=1 on success; caller must
 * release.  Additionally handles temporal field extraction in the dotted
 * walk (e.g. `date.dd`, `ts.hh`) — when the next container-probe step
 * would fail and the current value is a RAY_DATE / RAY_TIME /
 * RAY_TIMESTAMP vector or atom, we try mapping the segment sym to a
 * RAY_EXTRACT_* field and call ray_temporal_extract, which allocates a
 * fresh result.  Those fresh allocations are exactly why this function
 * has a different retain contract from ray_env_get. */
ray_t* ray_env_resolve(int64_t sym_id) {
    return ray_env_resolve_rows(sym_id, NULL);
}

static ray_t* env_resolve_impl(int64_t sym_id, uint8_t* rows, bool in_callee);
RAY_INLINE ray_t* env_walk_path(ray_t* v, const int64_t* segs, int n, bool (*admit)(ray_t*),
                                 const int64_t* bidx, ray_t* const* bval, int nb);
ray_t* ray_env_resolve_rows(int64_t sym_id, uint8_t* rows) {
    return env_resolve_impl(sym_id, rows, false);
}

/* A name compiled code resolves at run time (OP_RESOLVE): never a binding
 * of an `eval` window, which belongs to a caller. */
ray_t* ray_env_resolve_compiled(int64_t sym_id, uint8_t* rows) {
    /* A name resolved under the same frame and global epochs resolves to
     * the same binding: the frames and globals it was read from have not
     * moved, so the value is still the one they hold (and alive). */
    ray_resolve_cache_t* rc = g_resolve_cache;
    uint32_t h = ray_resolve_cache_slot(sym_id);
    uint64_t ge = atomic_load_explicit(&g_global_epoch, memory_order_relaxed);
    if (rc[h].sym == sym_id && rc[h].fe == g_frame_epoch && rc[h].ge == ge && rc[h].val) {
        if (rows) *rows = rc[h].rows;
        ray_retain(rc[h].val);
        return rc[h].val;
    }
    /* Only plain frames to look through (a body called outside any query,
     * from the top level or interpreted code): their bindings, eval windows
     * passed by, then the global, without the general walk's query and
     * call-frame cases.  Anything else takes the general walk. */
    if (__VM) {
        bool plain = true;
        for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base && plain; d--) {
            ray_scope_frame_t* f = &__VM->scope_stack[d];
            if (f->kind != RAY_SCOPE_LEXICAL) { plain = false; break; }
            if (f->eval_window) continue;
            for (int32_t i = 0; i < f->count; i++) {
                if (f->keys[i] != sym_id) continue;
                uint8_t r = f->rows[i] & (uint8_t)~RAY_ROWS_MARKS;
                if (rows) *rows = r;
                if (f->vals[i]) {
                    ray_retain(f->vals[i]);
                    rc[h].sym = sym_id; rc[h].fe = g_frame_epoch; rc[h].ge = ge;
                    rc[h].val = f->vals[i]; rc[h].rows = r;
                }
                return f->vals[i];
            }
        }
        if (plain) {
            ray_t* v = env_global_lookup(sym_id);
            if (v) {
                if (rows) *rows = 0;
                ray_retain(v);
                rc[h].sym = sym_id; rc[h].fe = g_frame_epoch; rc[h].ge = ge; rc[h].val = v; rc[h].rows = 0;
                return v;
            }
        }
    }
    ray_t* v = env_resolve_impl(sym_id, rows, true);
    if (rows) *rows &= (uint8_t)~RAY_ROWS_MARKS;
    return v;
}

static ray_t* env_resolve_impl(int64_t sym_id, uint8_t* rows, bool in_callee) {
    /* A global unless the flat binding (or a dotted path's root) says
     * otherwise. Compiled lookups discard the marks as usual. */
    if (rows) *rows = RAY_ROWS_OUTER;
    /* Flat lookup first — short-circuits dotted reserved builtins
     * (`.sys.gc`, `.os.getenv`, …) that are additionally bound flat
     * alongside their namespace dict.  Non-dotted names take the
     * same path. */
    ray_t* flat;
    if (__builtin_expect(ray_eval_text_depth > 0, 0) && rows && !in_callee) {
        ray_t* owned = NULL;
        /* A head naming its own builtin keeps it over a column of that
         * name (ray_env_head_builtin): the column is never loaded, nor
         * one the frames bind forced. */
        bool head = ray_eval_head_sym == sym_id && env_global_own_builtin(sym_id);
        ray_eval_head_sym = -1;   /* this lookup's only: none the walk makes */
        if (head && (flat = env_head_builtin(sym_id, in_callee, false))) return flat;
        flat = env_lookup_flat_eval(sym_id, rows, in_callee, head ? NULL : &owned);
        if (owned) return owned;
    } else {
        flat = env_lookup_flat_read(sym_id, rows, in_callee);
    }
    if (flat) { ray_retain(flat); return flat; }
    if (!ray_sym_is_dotted(sym_id)) return NULL;

    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2) return NULL;

    ray_t* root = env_lookup_flat_read(segs[0], rows, in_callee);
    if (__builtin_expect(root && ray_is_lazy(root), 0)) {
        root = env_force_binding(segs[0], root);
        if (RAY_IS_ERR(root)) return root;       /* owned: the root's forcing failed */
    }
    return env_walk_path(root, segs, n, NULL, NULL, NULL, 0);
}

/* Is `fn` an accessor a dotted name calls: a unary builtin, or a variadic
 * one whose call of one argument is in the unary table (lag, lead)? */
RAY_INLINE bool env_fn_takes_one(const ray_t* fn) {
    return fn->type == RAY_UNARY || (fn->type == RAY_VARY && (fn->aux[15] & RAY_FNQ_LOWER_UNARY));
}

/* A segment's call that raised `r` or answered nothing: a refusal is the
 * answer, the segment's own or one a lambda's body met (#2559), as in its
 * direct call; any other error leaves the segment undefined (NULL). */
static __attribute__((noinline, cold)) ray_t* env_seg_error(ray_t* fn, ray_t* r) {
    if (r && (ray_fn_refused(fn) || strcmp(ray_err_code(r), "access") == 0)) return r;
    if (r) ray_error_free(r);
    return NULL;
}
/* What a binding of a segment's name handed to the walk calls: the
 * function it holds, or NULL, the segment undefined (#2559). */
static inline ray_t* env_bound_fn(ray_t* v) {
    return v && v->type >= RAY_LAMBDA && v->type <= RAY_VARY ? v : NULL;
}
/* The segment `seg`'s function when a frame binds its name to something
 * other than a function of one argument: innermost first, a lambda's
 * parameter or a `let` decides it, the function it holds or NULL (the
 * segment undefined), as in (seg v); a query's frame and the columns a call
 * binds keep to functions of one argument, so a column named like an
 * accessor does not hide it.  When no frame decides, a global function of
 * one argument, as the walk takes it. */
static __attribute__((noinline, cold)) ray_t* env_seg_bound_fn(int64_t seg) {
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        for (int32_t k = 0; k < f->count; k++) {
            if (f->keys[k] != seg || !f->vals[k]) continue;
            if (env_fn_takes_one(f->vals[k])) return f->vals[k];
            if (f->kind == RAY_SCOPE_LEXICAL || (f->kind == RAY_SCOPE_CALL && k < f->table_from))
                return env_bound_fn(f->vals[k]);
        }
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    ray_t* g = env_global_lookup(seg);
    return g && env_fn_takes_one(g) ? g : NULL;
}
/* The walk's segment `seg` applied to `v` (borrowed) when a frame not a
 * query's binds its name to something other than a function of one
 * argument: an owned result, NULL (undefined) or the refusal its call
 * answers, as in (seg v). */
static __attribute__((noinline, cold)) ray_t* env_seg_other(int64_t seg, ray_t* v, bool (*admit)(ray_t*)) {
    ray_t* fn = env_seg_bound_fn(seg);
    if (!fn || (admit && !admit(fn))) return NULL;   /* undefined, or an accessor the caller does not call */
    ray_t* r = call_fn1(fn, v);
    return !r || RAY_IS_ERR(r) ? env_seg_error(fn, r) : r;
}

/* The dotted walk below a resolved head `v` (borrowed): segs[1..n-1] as
 * linked-column derefs, container probes or unary accessors, in that
 * order.  An owned result, NULL when a segment names nothing, or the error
 * a column load raised.  Inlined: as a call of its own it cost a resolve
 * of a global dotted name about 4% in a loop of such reads. */
RAY_INLINE ray_t* env_walk_path(ray_t* v, const int64_t* segs, int n, bool (*admit)(ray_t*),
                                 const int64_t* bidx, ray_t* const* bval, int nb) {
    /* `v` is either a borrowed env/container pointer (fresh=false) or a
     * fresh temporal-extract result (fresh=true).  When switching between
     * the two we must release the previous fresh value to avoid leaks. */
    bool   fresh = false;

    for (int i = 1; v && i < n; i++) {
        ray_t* next = NULL;
        bool   next_fresh = false;
        /* Linked column: deref segs[i] as a target field name (returns
         * a fresh owning result, columns the same length as v).  Errors
         * from ray_link_deref (e.g. "nyi: target table has a parted
         * column") must be surfaced to the caller — silently downgrading
         * to NULL would convert a real wrong-answer-bug guard into a
         * confusing "name undefined" message. */
        if (ray_link_has(v)) {
            next = ray_link_deref(v, segs[i]);
            if (next && RAY_IS_ERR(next)) {
                if (fresh) ray_release(v);
                return next;
            }
            next_fresh = (next != NULL);
        }
        if (!next) {
            next = ray_container_probe_sym(v, segs[i]);
            if (next && RAY_IS_ERR(next)) {   /* a column that failed to load */
                if (fresh) ray_release(v);
                return next;
            }
        }
        if (next) {
            if (fresh) ray_release(v);
            v = next;
            fresh = next_fresh;
            continue;
        }

        /* Container probe miss — try method dispatch: look up the
         * segment as a callable in env, and if it's a unary function,
         * apply it to the current value.  This makes `ts.ss`, `d.dd`,
         * or any future `x.some_fn` work the same way, with the
         * segment resolution going through the normal function
         * registration path instead of a bespoke table.
         *
         * Walk both scope and global env looking for such a
         * binding — a local non-callable (e.g. a column named `ss`
         * pushed into scope by the select fallback) must not shadow
         * the globally-registered accessor function. */
        ray_t* fn = NULL;
        for (int b = 0; b < nb; b++)
            if (bidx[b] == i) { fn = env_bound_fn(bval[b]); goto bound; }
        for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base && !fn; d--) {
            ray_scope_frame_t* f = &__VM->scope_stack[d];
            for (int32_t k = 0; k < f->count; k++) {
                if (f->keys[k] == segs[i] && f->vals[k]) {
                    if (env_fn_takes_one(f->vals[k])) { fn = f->vals[k]; break; }
                    if (RAY_UNLIKELY(f->kind != RAY_SCOPE_QUERY)) goto other;
                }
            }
            if (f->kind == RAY_SCOPE_CALL) break;
        }
        if (!fn) {
            ray_t* g = env_global_lookup(segs[i]);
            if (g && env_fn_takes_one(g)) fn = g;
        }
    bound:
        if (fn && admit && !admit(fn)) {   /* an accessor the caller does not call */
            if (fresh) ray_release(v);
            return NULL;
        }
        if (fn) {
            /* The evaluator's call path: a builtin a restricted session may
             * not call is refused here as it is in (f v), a lazy value is
             * materialised for a builtin that does not take one, and an
             * atomic builtin maps over a collection.  A unary builtin with
             * none of those to do is the plain call call_fn1 itself makes,
             * made here without its setup (it runs once per row in a
             * select).  The refusal is the answer; any other error leaves
             * the segment undefined, as before. */
            ray_t* r;
            if (fn->type == RAY_UNARY && !(fn->attrs & RAY_FN_RESTRICTED) &&
                (v->type < 0 ||   /* an atom: neither lazy nor a collection */
                 (!ray_is_lazy(v) && !((fn->attrs & RAY_FN_ATOMIC) && is_collection(v)))))
                r = ((ray_unary_fn)(uintptr_t)fn->i64)(v);   /* what call_fn1 calls for these */
            else
                r = call_fn1(fn, v);
            if (fresh) ray_release(v);
            /* a refusal is the answer, the segment's own or one a lambda's
             * body met (#2559), as in its direct call */
            if (RAY_UNLIKELY(!r || RAY_IS_ERR(r))) return env_seg_error(fn, r);
            v = r;
            fresh = true;
            continue;
        }

        /* Nothing matched — propagate "undefined". */
        if (fresh) ray_release(v);
        return NULL;

    other: {
            /* a frame not a query's binds the name to something else: a
             * lambda's parameter or a `let` decides the segment (#2559) */
            ray_t* r = env_seg_other(segs[i], v, admit);
            if (fresh) ray_release(v);
            if (!r || RAY_IS_ERR(r)) return r;
            v = r;
            fresh = true;
        }
    }

    if (!v) return NULL;
    if (!fresh) ray_retain(v);   /* hand back an owned ref */
    return v;
}

/* A dotted name read below an already loaded head (compiled code that holds
 * the head in a local slot): the walk ray_env_resolve applies past the
 * head.  An owned result, NULL when undefined, or an error. */
ray_t* ray_env_path_get(ray_t* head, int64_t sym_id) {
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2 || !head) return NULL;
    return env_walk_path(head, segs, n, NULL, NULL, NULL, 0);
}

/* ray_env_path_get calling only the accessors `admit` admits: NULL, and
 * nothing called, at the first segment whose accessor it does not. */
ray_t* ray_env_path_get_if(ray_t* head, int64_t sym_id, bool (*admit)(ray_t*)) {
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2 || !head) return NULL;
    return env_walk_path(head, segs, n, admit, NULL, NULL, 0);
}

/* A dotted name compiled code resolves (OP_RESOLVE's ray_env_resolve_compiled)
 * with the bindings of some segments' names handed in, as
 * ray_env_path_get_bound takes them (#2559); *rows is the head's row flag,
 * as OP_RESOLVE's. */
ray_t* ray_env_resolve_bound(int64_t sym_id, uint8_t* rows, const int64_t* bidx, ray_t* const* bval, int nb) {
    if (rows) *rows = 0;
    ray_t* flat = env_lookup_flat_read(sym_id, rows, true);
    if (rows) *rows &= (uint8_t)~RAY_ROWS_MARKS;
    if (flat) { ray_retain(flat); return flat; }
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2) return NULL;
    ray_t* root = env_lookup_flat_read(segs[0], rows, true);
    if (rows) *rows &= (uint8_t)~RAY_ROWS_MARKS;
    if (__builtin_expect(root && ray_is_lazy(root), 0)) {
        root = env_force_binding(segs[0], root);
        if (RAY_IS_ERR(root)) return root;
    }
    return env_walk_path(root, segs, n, NULL, bidx, bval, nb);
}

/* ray_env_path_get with the bindings of some segments' names handed in:
 * segment bidx[k] (1 and up) takes bval[k] as a lambda's parameter or a
 * `let` of its name would be taken (#2559).  Compiled code passes the
 * locals its segments name, which no frame holds. */
ray_t* ray_env_path_get_bound(ray_t* head, int64_t sym_id, const int64_t* bidx, ray_t* const* bval, int nb) {
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2 || !head) return NULL;
    return env_walk_path(head, segs, n, NULL, bidx, bval, nb);
}

/* Flat-binding helpers: mutate a specific scope (global or top frame) by
 * sym_id.  Used by both the simple and dotted set paths.  Passing val=NULL
 * means "delete" — if a slot exists, release its value and compact the
 * slot out of the array (no-op if the slot doesn't exist).  This matches
 * ray_del_fn's contract via ray_env_set(sym, NULL) and also covers the
 * cascade-up case in env_set_dotted where every dict in a dotted path was
 * emptied by the delete. */
/* The page holding the cell of `sym_id`, under env_lock.  With `create`,
 * the directory grows to span the id and the page is allocated; NULL then
 * means no memory (or an id no symbol has).  Without, NULL means no name
 * in the page's range was ever bound. */
static env_page_t* env_page_of(int64_t sym_id, bool create) {
    env_dir_t* d = g_env.dir;
    uint64_t hi = (uint64_t)sym_id >> ENV_PAGE_BITS;
    if (hi >= d->n) {
        if (!create || hi >= ENV_DIR_MAX ||
            g_env.n_retired + 1 > (int32_t)(sizeof g_env.retired / sizeof g_env.retired[0]))
            return NULL;
        uint64_t n = d->n;
        while (n <= hi) n *= 2;
        env_dir_t* nd = (env_dir_t*)ray_sys_alloc(sizeof(env_dir_t) + n * sizeof(nd->page[0]));
        if (!nd) return NULL;
        nd->n = n;
        for (uint64_t i = 0; i < d->n; i++)
            atomic_store_explicit(&nd->page[i], atomic_load_explicit(&d->page[i], memory_order_relaxed),
                                  memory_order_relaxed);
        if (d != ENV_DIR_INLINE) g_env.retired[g_env.n_retired++] = d;
        __atomic_store_n(&g_env.dir, nd, __ATOMIC_RELEASE);
        d = nd;
    }
    env_page_t* p = atomic_load_explicit(&d->page[hi], memory_order_relaxed);
    if (!p && create) {
        p = (env_page_t*)ray_sys_alloc(sizeof(env_page_t));   /* zero-filled: nothing bound */
        if (p) atomic_store_explicit(&d->page[hi], p, memory_order_release);
    }
    return p;
}

/* Twice the slots, under env_lock.  The slots are copied before the new
 * arrays are published (release), and the count a listing loads passes
 * the old capacity only after that, in env_bind_global_impl. */
static ray_err_t env_grow(void) {
    if (g_env.cap > INT32_MAX / 2 || g_env.n_retired + 3 > (int32_t)(sizeof g_env.retired / sizeof g_env.retired[0]))
        return RAY_ERR_OOM;
    int32_t ncap = g_env.cap * 2;
    int64_t*  nk = (int64_t*)ray_sys_alloc(sizeof(int64_t) * (size_t)ncap);
    ray_t**   nv = (ray_t**)ray_sys_alloc(sizeof(ray_t*) * (size_t)ncap);
    uint8_t*  nu = (uint8_t*)ray_sys_alloc((size_t)ncap);
    if (!nk || !nv || !nu) {
        if (nk) ray_sys_free(nk);
        if (nv) ray_sys_free(nv);
        if (nu) ray_sys_free(nu);
        return RAY_ERR_OOM;
    }
    memcpy(nk, g_env.keys, sizeof(int64_t) * (size_t)g_env.count);
    memcpy(nv, g_env.vals, sizeof(ray_t*) * (size_t)g_env.count);
    memcpy(nu, g_env.user, (size_t)g_env.count);
    if (g_env.keys != g_env_inline.keys) {
        g_env.retired[g_env.n_retired++] = g_env.keys;
        g_env.retired[g_env.n_retired++] = g_env.vals;
        g_env.retired[g_env.n_retired++] = g_env.user;
    }
    __atomic_store_n(&g_env.keys, nk, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env.vals, nv, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env.user, nu, __ATOMIC_RELEASE);
    g_env.cap = ncap;
    return RAY_OK;
}

/* The globals bound to a lambda whose body has statements before its
 * value, or whose one statement is a call, counted the same way (#2074):
 * g_env_leads_mask by the low six bits of their ids, g_env_leads_mask2 by
 * the next six. */
static uint32_t g_env_leads_cnt[64], g_env_leads_cnt2[64];
uint64_t g_env_leads_mask, g_env_leads_mask2;
/* Moved each time a global is bound to a lambda or stops being bound to one */
uint64_t g_env_lambda_gen;

static inline bool env_is_leads_fn(ray_t* v) {
    if (!v || v->type != RAY_LAMBDA) return false;
    ray_t* b = LAMBDA_BODY(v);
    /* or a value that is a call: it may call such a lambda */
    return b && b->type == RAY_LIST &&
           (b->len > 1 || (b->len == 1 && ((ray_t**)ray_data(b))[0] && ((ray_t**)ray_data(b))[0]->type == RAY_LIST));
}

/* The globals bound directly to the in or not-in builtin, counted by the
 * low six bits of their ids: g_env_member_mask has a bit set while its
 * count is above zero.  Kept by env_member_move where a global changes,
 * from the value it held and the value it holds now, under the env lock. */
static uint32_t g_env_member_cnt[64];
uint64_t g_env_member_mask;
/* The same for the aliases among them, the names other than the builtin's
 * own (in, not-in), which a column of the same name hides in a query. */
static uint32_t g_env_alias_cnt[64];
uint64_t g_env_member_alias_mask;

static inline bool env_is_member_fn(ray_t* v) {
    if (!v || v->type != RAY_BINARY) return false;
    const void* f = (const void*)(uintptr_t)v->i64;
    return f == (const void*)ray_in_eval_fn || f == (const void*)ray_not_in_fn;
}

static void env_mask_count(uint32_t* cnt, uint64_t* mask, uint32_t b, int d) {
    cnt[b] = (uint32_t)((int64_t)cnt[b] + d);
    uint64_t m = __atomic_load_n(mask, __ATOMIC_RELAXED);
    m = cnt[b] ? (m | UINT64_C(1) << b) : (m & ~(UINT64_C(1) << b));
    __atomic_store_n(mask, m, __ATOMIC_RELEASE);
}

/* Is `v`, a member builtin, bound under a name other than its own?  The
 * names are compared as text: nothing is interned under the env lock. */
static bool env_member_alias(int64_t sym_id, ray_t* v) {
    const char* own = ray_fn_core_name(v);
    ray_t* nm = ray_sym_str(sym_id);
    if (!own || !nm) return true;
    size_t n = strlen(own);
    return ray_str_len(nm) != n || memcmp(ray_str_ptr(nm), own, n) != 0;
}

__attribute__((noinline))
static void env_member_count(int64_t sym_id, ray_t* old, ray_t* val, bool nv, bool no) {
    uint32_t b = (uint32_t)((uint64_t)sym_id & 63);
    int d = (int)nv - (int)no;
    if (d) env_mask_count(g_env_member_cnt, &g_env_member_mask, b, d);
    int a = (int)(nv && env_member_alias(sym_id, val)) - (int)(no && env_member_alias(sym_id, old));
    if (a) env_mask_count(g_env_alias_cnt, &g_env_member_alias_mask, b, a);
}

/* The globals bound to a lambda or to the apply builtin, counted the same
 * way in g_env_callee_cnt: g_env_callee_mask (#2062), by the low six bits
 * of the name's id, and g_env_callee_hi_mask by the next six, so a name
 * passes only when both its bits are set.  g_env_head_mask is the first
 * and g_env_member_mask together: the heads a query's scan looks at. */
static uint32_t g_env_callee_cnt[64];
static uint32_t g_env_callee_hi_cnt[64];
uint64_t g_env_callee_mask;
uint64_t g_env_callee_hi_mask;
uint64_t g_env_head_mask;

static inline bool env_is_callee(ray_t* v) {
    return v && (v->type == RAY_LAMBDA ||
                 (v->type == RAY_VARY && (const void*)(uintptr_t)v->i64 == (const void*)ray_apply_fn));
}

/* A function object: a lambda or a builtin. */
static inline bool env_is_fn_obj(ray_t* v) {
    return v && (uint8_t)(v->type - RAY_LAMBDA) <= (uint8_t)(RAY_VARY - RAY_LAMBDA);
}

/* True when `val` is a special form: a query plans a global holding one as
 * the form (query.c qfa), so the caller moves g_builtin_epoch once `val` is
 * in place (#2148). */
__attribute__((noinline))
static bool env_fn_move(int64_t sym_id, ray_t* old, ray_t* val) {
    bool nv = env_is_member_fn(val), no = env_is_member_fn(old);
    if (nv || no) env_member_count(sym_id, old, val, nv, no);
    if ((val && val->type == RAY_LAMBDA) || (old && old->type == RAY_LAMBDA)) {
        __atomic_add_fetch(&g_env_lambda_gen, 1, __ATOMIC_RELEASE);
        int d = (int)env_is_leads_fn(val) - (int)env_is_leads_fn(old);
        if (d) {
            env_mask_count(g_env_leads_cnt, &g_env_leads_mask, (uint32_t)((uint64_t)sym_id & 63), d);
            env_mask_count(g_env_leads_cnt2, &g_env_leads_mask2, (uint32_t)(((uint64_t)sym_id >> 6) & 63), d);
        }
    }
    int c = (int)env_is_callee(val) - (int)env_is_callee(old);
    if (c) {
        env_mask_count(g_env_callee_cnt, &g_env_callee_mask, (uint32_t)((uint64_t)sym_id & 63), c);
        env_mask_count(g_env_callee_hi_cnt, &g_env_callee_hi_mask, (uint32_t)(((uint64_t)sym_id >> 6) & 63), c);
    }
    if (nv || no || c) {
        __atomic_store_n(&g_env_head_mask, __atomic_load_n(&g_env_member_mask, __ATOMIC_RELAXED) |
                                           __atomic_load_n(&g_env_callee_mask, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
        /* a name of in, not-in or apply moved: what a lambda's body reaches
         * through it moves too (#2160) */
        __atomic_add_fetch(&g_env_lambda_gen, 1, __ATOMIC_RELEASE);
    }
    return env_is_fn_obj(val) && val->type != RAY_LAMBDA && (val->attrs & RAY_FN_SPECIAL_FORM);
}

/* The global `sym_id` held `old` and now holds `val` (either NULL:
 * unbound).  Two type tests unless one of them is a function.  True when
 * `val` is a special form (env_fn_move). */
static inline __attribute__((always_inline)) bool env_member_move(int64_t sym_id, ray_t* old, ray_t* val) {
    return __builtin_expect(env_is_fn_obj(old) || env_is_fn_obj(val), 0) && env_fn_move(sym_id, old, val);
}

static void env_member_reset(void) {
    memset(g_env_member_cnt, 0, sizeof g_env_member_cnt);
    memset(g_env_leads_cnt, 0, sizeof g_env_leads_cnt);
    memset(g_env_leads_cnt2, 0, sizeof g_env_leads_cnt2);
    __atomic_store_n(&g_env_leads_mask, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env_leads_mask2, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_env_lambda_gen, 1, __ATOMIC_RELEASE);
    memset(g_env_alias_cnt, 0, sizeof g_env_alias_cnt);
    __atomic_store_n(&g_env_member_mask, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env_member_alias_mask, 0, __ATOMIC_RELEASE);
    memset(g_env_callee_cnt, 0, sizeof g_env_callee_cnt);
    memset(g_env_callee_hi_cnt, 0, sizeof g_env_callee_hi_cnt);
    __atomic_store_n(&g_env_callee_mask, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env_callee_hi_mask, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_env_head_mask, 0, __ATOMIC_RELEASE);
}

static ray_err_t env_bind_global_impl(int64_t sym_id, ray_t* val, int is_user) {
    enum { LO = ENV_PAGE_CELLS - 1 };
    env_globals_moved();
    env_lock();
    env_page_t* page = env_page_of(sym_id, val != NULL);
    if (!page) {         /* deleting a name never bound: no-op */
        env_unlock();
        return val ? RAY_ERR_OOM : RAY_OK;
    }
    int32_t i = (int32_t)page->slot[sym_id & LO] - 1;
    if (i >= 0) {
        if (val == NULL) {
            /* The cell is emptied; the slots after the name's move down
             * one, and their cells are told. */
            atomic_store_explicit(&page->val[sym_id & LO], NULL, memory_order_release);
            page->slot[sym_id & LO] = 0;
            env_member_move(sym_id, g_env.vals[i], NULL);
            if (RAY_UNLIKELY(env_value_may_hold_builtin(g_env.vals[i]))) env_builtin_moved();
            if (g_env.vals[i]) ray_release(g_env.vals[i]);
            for (int32_t j = i; j + 1 < g_env.count; j++) {
                g_env.keys[j] = g_env.keys[j + 1];
                g_env.vals[j] = g_env.vals[j + 1];
                g_env.user[j] = g_env.user[j + 1];
                env_page_of(g_env.keys[j], false)->slot[g_env.keys[j] & LO] = (uint32_t)(j + 1);
            }
            g_env.count--;
            env_unlock();
            return RAY_OK;
        }
        /* The new value is retained before the old one is released (#1946):
         * the old one's release may end the new one, when the binding holds
         * the only reference to it (the same value bound again) or to a value
         * that holds it.  The same value is a no-op. */
        if (!is_user && env_reg_note(sym_id, val) != RAY_OK) {
            env_unlock();
            return RAY_ERR_OOM;
        }
        ray_t* old = g_env.vals[i];
        if (old != val) {
            bool form = env_member_move(sym_id, old, val);
            ray_retain(val);
            g_env.vals[i] = val;
            atomic_store_explicit(&page->val[sym_id & LO], val, memory_order_release);
            if (RAY_UNLIKELY(env_value_may_hold_builtin(old) || form)) env_builtin_moved();
            if (old) ray_release(old);
        } else if (RAY_UNLIKELY(env_value_may_hold_builtin(old))) {
            /* the same dictionary bound again may have changed in place */
            env_builtin_moved();
        }
        /* User write upgrades a builtin slot to user-defined, so a
         * (set + 42) override survives snapshot/restore.  A builtin
         * re-bind (e.g. theoretical hot reload) leaves the existing
         * flag alone — once user, always user, until the slot is
         * deleted. */
        if (is_user) g_env.user[i] = 1;
        env_unlock();
        return RAY_OK;
    }
    if (val == NULL) {   /* deleting an absent binding: no-op */
        env_unlock();
        return RAY_OK;
    }
    if (g_env.count >= g_env.cap && env_grow() != RAY_OK) {
        env_unlock();
        return RAY_ERR_OOM;
    }
    if (!is_user && env_reg_note(sym_id, val) != RAY_OK) {
        env_unlock();
        return RAY_ERR_OOM;
    }
    g_env.keys[g_env.count] = sym_id;
    ray_retain(val);
    g_env.vals[g_env.count] = val;
    g_env.user[g_env.count] = is_user ? 1 : 0;
    atomic_store_explicit(&page->val[sym_id & LO], val, memory_order_release);
    page->slot[sym_id & LO] = (uint32_t)(g_env.count + 1);
    bool form = env_member_move(sym_id, NULL, val);
    /* The slot, and the arrays it is in, before the count that reaches it. */
    __atomic_store_n(&g_env.count, g_env.count + 1, __ATOMIC_RELEASE);
    if (RAY_UNLIKELY(form)) env_builtin_moved();
    env_unlock();
    return RAY_OK;
}

/* Function-pointer-shaped wrapper used by env_set_dotted's bind_fn
 * indirection — preserves the existing signature. */
static ray_err_t env_bind_global(int64_t sym_id, ray_t* val) {
    return env_bind_global_impl(sym_id, val, 0);
}

/* User-flagged sibling: identical except the slot is marked user=1.
 * Used by ray_env_set and the dotted-set path it drives. */
static ray_err_t env_bind_global_user(int64_t sym_id, ray_t* val) {
    return env_bind_global_impl(sym_id, val, 1);
}

static inline bool query_user_let(const ray_scope_frame_t* f, int32_t i) {
    return i < 64 ? (f->query_user_lets >> i) & 1 : f->rows[f->cap + i - 64];
}

static inline void mark_query_user_let(ray_scope_frame_t* f, int32_t i, bool user_let) {
    if (i < 64) {
        uint64_t bit = UINT64_C(1) << i;
        if (user_let) f->query_user_lets |= bit;
        else f->query_user_lets &= ~bit;
    } else f->rows[f->cap + i - 64] = user_let;
}

/* Room for `need` bindings in frame `f`: its arrays, doubled until they
 * hold that many (a query frame's rows carry the user-let bytes past 64). */
static ray_err_t env_frame_reserve(ray_scope_frame_t* f, int64_t need) {
    if (need <= f->cap) return RAY_OK;
    if (need > INT32_MAX / 2) return RAY_ERR_OOM;
    int32_t new_cap = f->cap;
    while (new_cap < need) new_cap *= 2;
    int64_t* nk;
#ifdef DEBUG
    if (f->kind == RAY_SCOPE_QUERY && ray_env_query_keys_fail_for_test) {
        ray_env_query_keys_fail_for_test = false;
        nk = NULL;
    } else
#endif
    nk = (int64_t*)ray_sys_alloc(sizeof(int64_t) * (size_t)new_cap);
    ray_t**  nv = (ray_t**)ray_sys_alloc(sizeof(ray_t*)  * (size_t)new_cap);
    uint8_t* nr = (uint8_t*)ray_sys_alloc((size_t)new_cap * (f->kind == RAY_SCOPE_QUERY ? 2 : 1));
    if (!nk || !nv || !nr) {
        if (nk) ray_sys_free(nk);
        if (nv) ray_sys_free(nv);
        if (nr) ray_sys_free(nr);
        return RAY_ERR_OOM;
    }
    ENV_CLOSURE_STAT(frame_grows);
    memcpy(nk, f->keys, sizeof(int64_t) * (size_t)f->count);
    memcpy(nv, f->vals, sizeof(ray_t*)  * (size_t)f->count);
    memcpy(nr, f->rows, (size_t)f->count);
    if (f->kind == RAY_SCOPE_QUERY && f->count > 64)
        memcpy(nr + new_cap, f->rows + f->cap, (size_t)f->count - 64);
    if (f->keys != f->keys_inline) ray_sys_free(f->keys);
    if (f->vals != f->vals_inline) ray_sys_free(f->vals);
    if (f->rows != f->rows_inline) ray_sys_free(f->rows);
    f->keys = nk;
    f->vals = nv;
    f->rows = nr;
    f->cap = new_cap;
    return RAY_OK;
}

/* Binds a name the frame does not bind, in room reserved for it. */
static inline void env_frame_append(ray_scope_frame_t* f, int64_t sym_id, ray_t* val, uint8_t rows) {
    f->names |= UINT64_C(1) << ((uint64_t)sym_id & 63);
    f->keys[f->count] = sym_id;
    ray_retain(val);
    f->vals[f->count] = val;
    f->rows[f->count] = rows;
    f->count++;
}

/* Bind at a known position (f->count to append). */
static inline ray_err_t env_frame_put(ray_scope_frame_t* f, int64_t sym_id, ray_t* val,
                                      uint8_t rows, int32_t* at, int32_t i) {
    env_frames_moved();
    if (i < f->count) {
        if (at) *at = val ? i : -1;
        if (val == NULL) {
            f->noted = 0;   /* the keys after it shift */
            f->colcap = 0;
            f->wincap = 0;
            if (f->vals[i]) ray_release(f->vals[i]);
            for (int32_t j = i; j + 1 < f->count; j++) {
                f->keys[j] = f->keys[j + 1];
                f->vals[j] = f->vals[j + 1];
                f->rows[j] = f->rows[j + 1];
                if (f->kind == RAY_SCOPE_QUERY) mark_query_user_let(f, j, query_user_let(f, j + 1));
            }
            f->count--;
            return RAY_OK;
        }
        /* Retain before release, as the global binder (#1946). */
        ray_t* old = f->vals[i];
        if (old != val) {
            f->vals[i] = val;
            ray_retain(val);
            if (old) ray_release(old);
        }
        if (f->kind == RAY_SCOPE_QUERY) mark_query_user_let(f, i, false);
        f->rows[i] = rows;
        return RAY_OK;
    }
    if (val == NULL) return RAY_OK;
    if (f->count >= f->cap && env_frame_reserve(f, f->count + 1) != RAY_OK) return RAY_ERR_OOM;
    if (at) *at = f->count;
    if (f->kind == RAY_SCOPE_QUERY) mark_query_user_let(f, f->count, false);
    env_frame_append(f, sym_id, val, rows);
    return RAY_OK;
}

/* `*at`, when given, is set to the key's index (-1 when it was removed). */
static inline __attribute__((always_inline))
ray_err_t env_frame_bind_at(ray_scope_frame_t* f, int64_t sym_id, ray_t* val, uint8_t rows, int32_t* at) {
    int32_t i = 0;
    for (; i < f->count; i++) {
        ENV_BIND_COUNT(key_cmps, 1);
        ENV_BIND_PROBE();
        if (f->keys[i] == sym_id) break;
    }
    return env_frame_put(f, sym_id, val, rows, at, i);
}

static ray_err_t env_frame_bind_rows(ray_scope_frame_t* f, int64_t sym_id, ray_t* val, uint8_t rows) {
    return env_frame_bind_at(f, sym_id, val, rows, NULL);
}

static ray_err_t env_frame_bind(ray_scope_frame_t* f, int64_t sym_id, ray_t* val) {
    return env_frame_bind_rows(f, sym_id, val, 0);
}

/* A name bound in the frame at depth `d`, which may be under the top one:
 * the frames above it hold the name's bit too (ray_scope_frame_t.names). */
static void env_names_raise(int32_t d, int64_t sym_id) {
    for (int32_t i = d + 1; i < __VM->scope_depth; i++)
        __VM->scope_stack[i].names |= UINT64_C(1) << ((uint64_t)sym_id & 63);
}


static ray_err_t env_bind_local(int64_t sym_id, ray_t* val) {
    return env_frame_bind(&__VM->scope_stack[__VM->scope_depth - 1], sym_id, val);
}

ray_err_t ray_env_set_local_rows(int64_t sym_id, ray_t* val, uint8_t rows) {
    if (!__VM || ray_sym_is_dotted(sym_id) || __VM->scope_depth <= __VM->scope_base) return ray_env_set_local(sym_id, val);
    if (ray_sym_is_reserved(sym_id) && !ray_sym_is_ipc_hook(sym_id)) return RAY_ERR_RESERVED;
    /* Not a frame the restricted request opened (see ray_env_set_local). */
    if (__VM->restricted && __VM->scope_depth <= __VM->restricted_base) return RAY_ERR_ACCESS;
    return env_frame_bind_rows(&__VM->scope_stack[__VM->scope_depth - 1], sym_id, val, rows);
}

/* ray_env_set_local_rows for a `let` (a times index, a query local): the
 * name is also recorded as one the frame hides (#2038).  A key the frame
 * records by its index (`noted`) costs a bit test when bound again. */
ray_err_t ray_env_let_local_rows(int64_t sym_id, ray_t* val, uint8_t rows) {
    return env_let_rows(sym_id, val, rows, false);
}

static ray_err_t env_let_rows(int64_t sym_id, ray_t* val, uint8_t rows, bool column) {
    /* Columns bind by their whole name. Only a dotted let writes a
     * member of a local dictionary (#3522). */
    if (!__VM || (!column && ray_sym_is_dotted(sym_id)) || __VM->scope_depth <= __VM->scope_base) {
        ray_err_t err = ray_env_set_local(sym_id, val);
        if (err == RAY_OK) {
            env_note_let(sym_id);
            if (!column && __VM && __VM->scope_depth > __VM->scope_base) {
                ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
                /* A dotted let still builds its dictionary. Shadow a flat
                 * column of the same name in the let's own frame too. */
                if (ray_env_binding_rows(sym_id) >= 0) {
                    int32_t at = -1;
                    err = env_frame_bind_at(f, sym_id, val, rows, &at);
                    if (err != RAY_OK) return err;
                    if (f->kind == RAY_SCOPE_QUERY && at >= 0) mark_query_user_let(f, at, true);
                }
                if (f->kind == RAY_SCOPE_QUERY) {
                    int64_t root = shadow_head(sym_id);
                    for (int32_t i = 0; i < f->count; i++)
                        if (f->keys[i] == root) { mark_query_user_let(f, i, true); break; }
                }
            }
        }
        return err;
    }
    if (ray_sym_is_reserved(sym_id) && !ray_sym_is_ipc_hook(sym_id)) return RAY_ERR_RESERVED;
    if (__VM->restricted && __VM->scope_depth <= __VM->restricted_base) return RAY_ERR_ACCESS;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    int32_t at = -1;
    ray_err_t err = env_frame_bind_at(f, sym_id, val, rows, &at);
    if (err != RAY_OK || at < 0) return err;
    if (!column && f->kind == RAY_SCOPE_QUERY) mark_query_user_let(f, at, true);
    if (at < 64) {
        uint64_t bit = UINT64_C(1) << at;
        if (f->noted & bit) return RAY_OK;
        f->noted |= bit;
        env_frame_note(f, shadow_head(sym_id));
    } else {
        env_note_let(sym_id);
    }
    return RAY_OK;
}

/* The provenance flag of the binding a plain name resolves to (query and
 * call frames included, globals excluded), or -1 when it is not bound. */
int ray_env_binding_rows(int64_t sym_id) {
    if (!__VM) return -1;
    bool outer = false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        for (int32_t i = 0; i < f->count; i++)
            if (f->keys[i] == sym_id) return outer ? 0 : f->rows[i] & ~RAY_ROWS_MARKS;
        if (f->kind == RAY_SCOPE_QUERY) outer = true;
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return -1;
}

/* Inside a helper called from a query: a call frame is met before any
 * query frame.  A nested query's own frame ends the helper's reach. */
bool ray_env_in_query_helper(bool* named) {
    if (!__VM) return false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) return false;
        if (f->kind == RAY_SCOPE_CALL && f->table) {
            if (named) *named = f->named != 0;
            return true;
        }
    }
    return false;
}

/* True when the global slot for `sym_id` still holds the function builtin
 * registration put there (user flag clear).  A user write to the name, even
 * of the same function, sets the flag and makes this false. */
static bool env_global_is_builtin_registration(int64_t sym_id) {
    env_lock();
    env_page_t* page = env_page_of(sym_id, false);
    int32_t i = page ? (int32_t)page->slot[sym_id & (ENV_PAGE_CELLS - 1)] - 1 : -1;
    bool r = i >= 0 && g_env.keys[i] == sym_id && !g_env.user[i] &&
             g_env.vals[i] &&
             (g_env.vals[i]->type == RAY_UNARY || g_env.vals[i]->type == RAY_BINARY ||
              g_env.vals[i]->type == RAY_VARY);
    env_unlock();
    return r;
}

/* Dotted-path write.  base_lookup(head_sym) returns the current binding in
 * the scope we are writing to (global or local frame), or NULL.  bind_fn
 * rebinds the new top-level dict in that same scope.  Walks the existing
 * chain (if any) for intermediate dicts, then COW-rebuilds bottom-up using
 * dict_upsert. Auto-creates missing intermediates as empty dicts. */
static ray_err_t env_set_dotted(int64_t sym_id, ray_t* val,
                                ray_t* (*base_lookup)(int64_t),
                                ray_err_t (*bind_fn)(int64_t, ray_t*),
                                int32_t scope) {
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2) return RAY_ERR_TYPE;   /* dotted flag without segments */

    /* Walk existing chain to the deepest parent that still exists.  Record
     * each level's dict pointer (borrowed) so we can rebuild upward.  Any
     * non-dict intermediate is an error. */
    ray_t* parents[256];
    parents[0] = NULL;
    int32_t known = 0;
    if (scope >= 0) {
        ray_scope_frame_t* f = &__VM->scope_stack[scope];
        for (; known < f->count; known++)
            if (f->keys[known] == segs[0]) break;
        if (known < f->count) parents[0] = f->vals[known];
    } else {
        parents[0] = base_lookup(segs[0]);
        /* A builtin registration is not a value the user bound: a plain
         * (set rc 7) shadows it, so (set rc.x 1) creates the namespace the same
         * way instead of failing on the function it would shadow.  Only an
         * untouched registration counts: a function the user bound themselves
         * ((set held count), (set rc count)) is a user binding like any other
         * non-dict value and stays refused, and so does any local binding, since
         * a local frame holds no registrations. */
        /* Value kind first: a DICT head (every ordinary namespace update) can
         * never be a registration, so it skips the lock and slot lookup. */
        if (parents[0] && parents[0]->type != RAY_DICT &&
            base_lookup == ray_env_get_global &&
            env_global_is_builtin_registration(segs[0]))
            parents[0] = NULL;
    }
    if (parents[0] && parents[0]->type != RAY_DICT)
        return RAY_ERR_TYPE;

    /* parents[i] is the dict at path prefix segs[0..i].  If an intermediate
     * key is missing, parents[i+1..n-2] are NULL and ray_dict_upsert will
     * create fresh dicts on the way back up. */
    for (int i = 1; i < n - 1; i++) {
        if (!parents[i - 1]) { parents[i] = NULL; continue; }
        ray_t* child = ray_dict_probe_sym_borrowed(parents[i - 1], segs[i]);
        if (child && child->type != RAY_DICT)
            return RAY_ERR_TYPE;
        parents[i] = child;
    }

    /* Delete path: (del ns.x) lowers to ray_env_set(sym_id, NULL).  The
     * non-dotted path removes the env slot; the dotted path must actually
     * remove the key from the leaf dict and rebuild the chain — otherwise
     * the user would see a zombie entry like {:x NULL} instead of the
     * key being gone.  No-op cleanly if any part of the path is missing.
     * If the leaf-removal empties the containing dict, we must not rebind
     * {} upward — that would leave a stale empty namespace.  Instead
     * cascade up: at each level, if `cur` is empty, delete that key from
     * its parent instead of upserting it.  If the cascade reaches the
     * head with an empty dict, we rebind the head to NULL (env_bind_*
     * treats NULL as "remove the slot"). */
    int start_i;
    ray_t* cur;
    bool deleting = (val == NULL);
    if (deleting) {
        ray_t* leaf_parent = parents[n - 2];
        if (!leaf_parent) return RAY_OK;
        if (!ray_dict_probe_sym_borrowed(leaf_parent, segs[n - 1])) return RAY_OK;
        ray_retain(leaf_parent);
        ray_t* k = ray_sym(segs[n - 1]);
        cur = ray_dict_remove(leaf_parent, k);
        ray_release(k);
        if (!cur || RAY_IS_ERR(cur)) return RAY_ERR_OOM;
        start_i = n - 2;   /* rebuild from the parent of the deleted key up */
    } else {
        /* Every dict on the path held once (the head by its binding alone,
         * each lower one by its parent's vals list, each list on the way by
         * its dict): nothing else can see the leaf's dict change, so the
         * value is written into it where it lies and the chain stays as it
         * is.  Rebuilding copied every dict on the way up, the leaf's whole
         * dict included, on each write.  The leaf's own vals may be shared
         * or typed: the write copies or promotes them.  Not under shared
         * counts. */
        bool sole = !ray_rc_sync;
        for (int i = 0; sole && i <= n - 2; i++) {
            ray_t* p = parents[i];
            sole = p && ray_atomic_load(&p->rc) == 1 && p->mmod == 0 &&
                   !(p->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA));
            if (sole && i < n - 2) {
                ray_t* pv = ray_dict_slots(p)[1];
                sole = pv && pv->type == RAY_LIST && ray_atomic_load(&pv->rc) == 1 &&
                       pv->mmod == 0 && !(pv->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA));
            }
        }
        if (sole) {
            ray_t* k = ray_sym(segs[n - 1]);
            if (!k || RAY_IS_ERR(k)) { ray_error_free(k); return RAY_ERR_OOM; }
            ray_t* werr = ray_dict_upsert_sole(parents[n - 2], k, val);
            ray_release(k);
            if (werr) { ray_error_free(werr); return RAY_ERR_OOM; }
            /* The head binds again as itself: no copy, and a user write
             * marks a global binding user-defined as the rebuild did. */
            return scope >= 0
                ? env_frame_put(&__VM->scope_stack[scope], segs[0], parents[0], 0, NULL, known)
                : bind_fn(segs[0], parents[0]);
        }
        ray_retain(val);
        cur = val;
        start_i = n - 1;
    }

    /* Build new chain bottom-up.  ray_dict_upsert consumes its `dict` arg,
     * so we retain parents before passing.  Missing-parent levels are
     * created from a fresh empty dict.  On failure we release cur and bail
     * — parents are env-owned borrowed refs. */
    for (int i = start_i; i >= 1; i--) {
        ray_t* parent = parents[i - 1];

        if (deleting && cur && cur->type == RAY_DICT && ray_dict_len(cur) == 0) {
            /* Cascade: the rebuilt child became empty, so remove the key
             * at this level rather than storing {}.  If parent is absent
             * too, nothing more to do. */
            ray_release(cur);
            if (!parent) { cur = NULL; break; }
            ray_retain(parent);
            ray_t* k = ray_sym(segs[i]);
            cur = ray_dict_remove(parent, k);
            ray_release(k);
            if (!cur || RAY_IS_ERR(cur)) return RAY_ERR_OOM;
            continue;
        }

        ray_t* dict_in;
        if (parent) {
            ray_retain(parent);
            dict_in = parent;
        } else {
            ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 1);
            ray_t* vals = ray_list_new(1);
            dict_in = ray_dict_new(keys, vals);
            if (!dict_in || RAY_IS_ERR(dict_in)) { ray_release(cur); return RAY_ERR_OOM; }
        }
        ray_t* k = ray_sym(segs[i]);
        ray_t* next = ray_dict_upsert(dict_in, k, cur);
        ray_release(k);
        ray_release(cur);
        if (!next || RAY_IS_ERR(next)) return RAY_ERR_OOM;
        cur = next;
    }

    /* If cascade reduced the head-level dict to empty (or propagated up
     * past a missing parent), rebind the head as NULL so the stale empty
     * namespace disappears from introspection and from future lookups. */
    ray_t* to_bind = cur;
    if (deleting && cur && cur->type == RAY_DICT && ray_dict_len(cur) == 0) {
        to_bind = NULL;
    }
    ray_err_t err = scope >= 0
        ? env_frame_put(&__VM->scope_stack[scope], segs[0], to_bind, 0, NULL, known)
        : bind_fn(segs[0], to_bind);
    if (scope >= 0) env_names_raise(scope, segs[0]);
    if (cur) ray_release(cur);
    return err;
}

/* One pass over a query's columns only adds or replaces bindings. Index
 * both growing searches (#3200) by position + 1 (zero is empty), so moving
 * the arrays cannot invalidate an entry. Neither index survives the pass. */
static int32_t* env_bind_slot(ray_query_bind_t* ix, const int64_t* names, int64_t sym, bool shadow) {
    int32_t* slots = (int32_t*)ray_data(ix->storage) + (shadow ? ix->mask + 1 : 0);
    uint32_t h = (uint32_t)(((uint64_t)sym * UINT64_C(0x9E3779B97F4A7C15)) >> ix->shift);
    for (;; h = (h + 1) & ix->mask) {
        if (shadow) ENV_BIND_COUNT(shadow_cmps, 1);
        else ENV_BIND_COUNT(key_cmps, 1);
        if (!slots[h] || names[slots[h] - 1] == sym) return slots + h;
    }
}

ray_query_bind_t ray_env_query_bind_begin(void) {
    ENV_BIND_COUNT(binds, 1);
    bool enabled = __VM && __VM->scope_depth > __VM->scope_base &&
                   (!__VM->restricted || __VM->scope_depth > __VM->restricted_base) &&
                   __VM->scope_stack[__VM->scope_depth - 1].kind == RAY_SCOPE_QUERY;
    return (ray_query_bind_t){ .enabled = enabled, .lexical = enabled && ray_env_any_lexical_local() };
}

/* Allow one new key and shadow at half load. Rebuild from the frame, never
 * the schema: unreferenced encoded columns may vastly outnumber bindings. */
static bool env_bind_grow(ray_query_bind_t* ix, ray_scope_frame_t* f, int32_t used) {
    if (used >= INT32_MAX / 16) return false;
    int bits = 1;
    while ((1 << bits) <= 2 * used) bits++;
    size_t bytes = ((size_t)2 << bits) * sizeof(int32_t);
    ray_t* storage = ray_alloc(bytes);
    if (!storage || RAY_IS_ERR(storage)) return false;
    memset(ray_data(storage), 0, bytes);
    if (ix->storage) ray_free(ix->storage);
    ix->storage = storage;
    ix->mask = (1u << bits) - 1;
    ix->shift = 64 - bits;
    for (int32_t i = 0; i < f->count; i++) {
        int32_t* key = env_bind_slot(ix, f->keys, f->keys[i], false);
        if (!*key) *key = i + 1;
    }
    for (int32_t i = 0; i < f->n_shadows; i++)
        *env_bind_slot(ix, f->shadows, f->shadows[i], true) = i + 1;
    return true;
}

ray_err_t ray_env_query_bind_column(ray_query_bind_t* ix, int64_t sym, ray_t* val) {
    if (!ix->enabled) return ray_env_set_query_local(sym, val);
    if (ix->lexical && ray_env_has_lexical_local(sym)) return RAY_OK;
    if (ray_sym_is_reserved(sym) && !ray_sym_is_ipc_hook(sym)) return RAY_OK;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    int32_t used = f->count > f->n_shadows ? f->count : f->n_shadows;
    if (used < 32) return env_let_rows(sym, val, 1, true);
    if ((uint32_t)used > ix->mask / 2 && !env_bind_grow(ix, f, used)) {
        /* After an unindexed write the old slots can no longer be used. */
        ix->enabled = false;
        return ray_env_set_query_local(sym, val);
    }
    int32_t* key = env_bind_slot(ix, f->keys, sym, false);
    int32_t at = *key ? *key - 1 : f->count;
    ray_err_t err = env_frame_put(f, sym, val, 1, NULL, at);
    if (err != RAY_OK) return err;
    *key = at + 1;
    /* Only the shadow index uses the head, as ray_env_shadowed does. */
    int64_t head = shadow_head(sym);
    int32_t* shadow = env_bind_slot(ix, f->shadows, head, true);
    if (at < 64) {
        uint64_t bit = UINT64_C(1) << at;
        if (f->noted & bit) return RAY_OK;
        f->noted |= bit;
    } else if (*shadow) return RAY_OK;
    int32_t before = f->n_shadows;
    env_frame_note(f, head);
    if (f->n_shadows > before) *shadow = before + 1;
    return RAY_OK;
}

void ray_env_query_bind_end(ray_query_bind_t* ix) {
    if (ix->storage) ray_free(ix->storage);
}

/* Scope-specific base lookups used by env_set_dotted. */
ray_t* ray_env_get_global(int64_t sym_id) {
    return env_global_lookup(sym_id);
}

ray_t* ray_env_global_path(int64_t sym_id) {
    ray_t* v = env_global_lookup(sym_id);
    if (v || !ray_sym_is_dotted(sym_id)) return v;
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2) return NULL;
    v = env_global_lookup(segs[0]);
    for (int i = 1; v && i < n; i++) {
        v = ray_container_probe_sym(v, segs[i]);
        if (v && RAY_IS_ERR(v)) { ray_error_free(v); return NULL; }
    }
    return v;
}

/* True when `leaf` (what ray_env_get returned for the dotted `sym_id`) is
 * reached through a chain of dicts that nothing else references: the global
 * head and every dict below it held once, each dict's vals list held once.
 * A write into the leaf is then seen through this name only, so it needs no
 * copy and no rebuild of the chain.  The leaf's own count is the caller's to
 * check.  A flat binding of the dotted name, a local shadowing the head, a
 * table on the way or any shared level says no. */
bool ray_env_dotted_sole(int64_t sym_id, ray_t* leaf) {
    const int64_t* segs;
    int n = ray_sym_segs(sym_id, &segs);
    if (n < 2 || !leaf) return false;
    if (env_lookup_flat_impl(sym_id, NULL, false)) return false;

    ray_t* v = env_global_lookup(segs[0]);
    for (int i = 1; i < n; i++) {
        if (!v || v->type != RAY_DICT || v->rc != 1 || v->mmod != 0 ||
            (v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA)))
            return false;
        ray_t* vals = ray_dict_slots(v)[1];
        if (!vals || vals->type != RAY_LIST || vals->rc != 1 || vals->mmod != 0 ||
            (vals->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA)))
            return false;
        v = ray_dict_probe_sym_borrowed(v, segs[i]);
    }
    return v == leaf;
}

static ray_t* lookup_top_frame(int64_t sym_id) {
    if (__VM->scope_depth <= 0) return NULL;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    for (int32_t i = 0; i < f->count; i++) {
        if (f->keys[i] == sym_id) return f->vals[i];
    }
    return NULL;
}

/* A sym belongs to the reserved system namespace if its name starts with
 * a dot (e.g. `.sys.gc`, `.os.getenv`).  The leading segment is the
 * category tag; builtin registration populates these via ray_env_bind
 * and every user-level binder refuses such names so the system
 * bindings can't be shadowed in any scope. */
bool ray_sym_is_reserved(int64_t sym_id) {
    ray_t* s = ray_sym_str(sym_id);
    if (!s) return false;
    const char* p = ray_str_ptr(s);
    size_t n = ray_str_len(s);
    return n > 0 && p && p[0] == '.';
}

ray_err_t ray_env_bind(int64_t sym_id, ray_t* val) {
    if (ray_sym_is_dotted(sym_id)) {
        return env_set_dotted(sym_id, val, ray_env_get_global, env_bind_global, -1);
    }
    return env_bind_global(sym_id, val);
}

ray_err_t ray_env_bind_flat(int64_t sym_id, ray_t* val) {
    return env_bind_global(sym_id, val);
}

ray_err_t ray_env_set(int64_t sym_id, ray_t* val) {
    /* Reserved-namespace gate, with a narrow carve-out for the five IPC
     * connection hooks.  Everything else under `.ipc.*` and all other
     * dotted system namespaces remain unsettable. */
    if (ray_sym_is_reserved(sym_id) && !ray_sym_is_ipc_hook(sym_id))
        return RAY_ERR_RESERVED;
    /* Same machinery as ray_env_bind, but routes through the user-flagged
     * binder so the journal snapshot can pick this slot.  Without this
     * flip, env_bind_global would also be reached via ray_env_bind below
     * and the slot would carry user=0 — leaving it out of <base>.qdb. */
    if (ray_sym_is_dotted(sym_id))
        return env_set_dotted(sym_id, val, ray_env_get_global, env_bind_global_user, -1);
    return env_bind_global_user(sym_id, val);
}

/* Resolve like a read, but never turn query columns or dotted accessors into
 * writable globals. A call boundary hides its caller's locals. */
static ray_err_t target_flat(int64_t name, bool via_callee, int32_t* scope, ray_t** value) {
    bool in_callee = false;
    int32_t d = __VM ? __VM->scope_depth - 1 : -1;
    int32_t base = __VM ? __VM->scope_base : 0;
    if (via_callee) {
        /* Past the frames of the function making the call: down to and
         * including the one that bounds it. */
        while (d >= 0) {
            bool bound = __VM->scope_stack[d].lexical;
            d--;
            if (bound) break;
        }
        in_callee = true;
    }
    for (; d >= base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->lexical) in_callee = true;
        if (f->eval_window && in_callee) continue;
        for (int32_t i = 0; i < f->count; i++) {
            if (f->keys[i] != name) continue;
            if (f->kind == RAY_SCOPE_QUERY ||
                (f->kind == RAY_SCOPE_CALL && f->table && i >= f->table_from))
                return RAY_ERR_DOMAIN;
            *scope = d;
            *value = env_frame_read(f, i);
            if (*value && RAY_IS_ERR(*value)) { ray_error_free(*value); *value = NULL; return RAY_ERR_DOMAIN; }
            return *value ? RAY_OK : RAY_ERR_NAME;
        }
        if (f->eval_window) in_callee = true;
        if (f->kind == RAY_SCOPE_CALL) {
            /* A source column that has not yet been cached is still not a
             * global target. Probe names only, without loading the column. */
            if (f->table) for (int64_t c = 0; c < ray_table_ncols(f->table); c++)
                if (ray_table_col_name(f->table, c) == name) return RAY_ERR_DOMAIN;
            break;
        }
    }
    *scope = -1;
    *value = env_global_lookup(name);
    return *value ? RAY_OK : RAY_ERR_NAME;
}

static ray_t* target_root(const ray_env_target_t* target) {
    if (target->scope < 0) return env_global_lookup(target->root);
    if (!__VM || target->scope >= __VM->scope_depth) return NULL;
    ray_scope_frame_t* f = &__VM->scope_stack[target->scope];
    for (int32_t i = 0; i < f->count; i++)
        if (f->keys[i] == target->root) return f->vals[i];
    return NULL;
}

static _Thread_local bool g_mutator_callee;
void ray_env_mutator_callee_arm(void) { g_mutator_callee = true; }
bool ray_env_mutator_callee_take(void) {
    bool armed = g_mutator_callee;
    g_mutator_callee = false;
    return armed;
}

ray_err_t ray_env_target_resolve(int64_t name, ray_env_target_t* target,
                                 ray_t** value) {
    return ray_env_target_resolve_via(name, false, target, value);
}

ray_err_t ray_env_target_resolve_via(int64_t name, bool via_callee,
                                     ray_env_target_t* target, ray_t** value) {
    *target = (ray_env_target_t){ .name = name, .root = name, .scope = -1 };
    *value = NULL;
    if (ray_sym_is_reserved(name) && !ray_sym_is_ipc_hook(name))
        return RAY_ERR_RESERVED;
    ray_err_t err = target_flat(name, via_callee, &target->scope, value);
    if (err != RAY_ERR_NAME || !ray_sym_is_dotted(name)) return err;
    const int64_t* segs;
    int n = ray_sym_segs(name, &segs);
    if (n < 2) return RAY_ERR_NAME;
    target->root = segs[0];
    target->dotted = true;
    err = target_flat(target->root, via_callee, &target->scope, value);
    if (err != RAY_OK) return err;
    for (int i = 1; i < n; i++) {
        if ((*value)->type != RAY_DICT) return RAY_ERR_TYPE;
        *value = ray_dict_probe_sym_borrowed(*value, segs[i]);
        if (!*value) return RAY_ERR_NAME;
    }
    return RAY_OK;
}

/* Whether a `let` in frame `f` bound `name`, its key at k (-1: look it
 * up): the frame's `noted` bit below 64 keys, else the names its `let`s
 * are recorded to hide (env_note_let). */
static bool env_frame_let(const ray_scope_frame_t* f, int32_t k, int64_t name) {
    if (k < 0)
        for (int32_t j = 0; j < f->count && k < 0; j++)
            if (f->keys[j] == name) k = j;
    if (k < 0) return false;
    if (k < 64) return (f->noted >> k) & 1;
    for (int32_t j = 0; j < f->n_shadows; j++)
        if (f->shadows[j] == name) return true;
    return false;
}

bool ray_env_query_let(int64_t name) {
    if (!__VM) return false;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->kind == RAY_SCOPE_QUERY) {
            for (int32_t i = 0; i < f->count; i++)
                if (f->keys[i] == name) return query_user_let(f, i);
            return false;
        }
        if (f->kind == RAY_SCOPE_CALL) break;
    }
    return false;
}

/* env_window_slot past an unbound innermost slot: that slot when a `let`
 * in the window bound the name, else the innermost bound slot a nested
 * `do` hides (-2 - name, #2060), as the window's bind took the value
 * from it, else the innermost (-1: none). */
static __attribute__((noinline, cold)) int32_t env_window_slot_hidden(const ray_scope_frame_t* f,
                                                                      int64_t name) {
    int32_t last = -1;
    for (int32_t i = f->slot_count - 1; i >= 0; i--) {
        int64_t s = f->slot_names[i];
        if (s < -1) s = -2 - s;
        if (s != name) continue;
        if (f->slot_values[i]) return i;
        if (last < 0) {
            last = i;
            if (env_frame_let(f, -1, name)) return i;
        }
    }
    return last;
}

/* The slot of a window's frame `f` that the binding of `name` in it
 * stands for, where a write by name goes as a read finds it: the
 * innermost slot of the name, the only one outside a nested `do` that
 * hides it, when it is bound; else env_window_slot_hidden. */
static inline int32_t env_window_slot(const ray_scope_frame_t* f, int64_t name) {
    int32_t n = f->slot_count;
    while (n > 0 && f->slot_names[n - 1] != name) n--;
    if (n == 0) return -1;
    return RAY_LIKELY(f->slot_values[n - 1] != NULL) ? n - 1 : env_window_slot_hidden(f, name);
}

/* A write by name whose innermost slot i in frame f is unbound, published
 * to the slot env_window_slot_hidden picks. */
static __attribute__((noinline, cold)) void env_publish_hidden(ray_scope_frame_t* f, int32_t i, ray_t* root) {
    i = env_window_slot_hidden(f, f->slot_names[i]);
    if (f->slot_values[i] != root) {
        ray_retain(root);
        if (f->slot_values[i]) ray_release(f->slot_values[i]);
        f->slot_values[i] = root;
    }
    if (f->slot_rows) f->slot_rows[i] = 2;
}

static int target_mirror(const ray_env_target_t* target, ray_t* root) {
    if (target->scope < 0) return -1;
    ray_scope_frame_t* f = &__VM->scope_stack[target->scope];
    int32_t i = env_window_slot(f, target->root);
    return i >= 0 && f->slot_values[i] == root ? i : -1;
}

ray_err_t ray_env_target_set(const ray_env_target_t* target, ray_t* value) {
    if (target->scope < 0) return ray_env_set(target->name, value);
    if (!__VM || target->scope >= __VM->scope_depth) return RAY_ERR_NAME;
    ray_err_t err = target->dotted
        ? env_set_dotted(target->name, value, NULL, NULL, target->scope)
        : env_frame_bind(&__VM->scope_stack[target->scope], target->root, value);
    if (err != RAY_OK) return err;
    if (!target->dotted) env_names_raise(target->scope, target->root);
    /* Publish to the VM slot now too: a later exception may skip SCOPE_END. */
    ray_scope_frame_t* f = &__VM->scope_stack[target->scope];
    ray_t* root = target_root(target);
    for (int32_t i = f->slot_count - 1; i >= 0; i--) {   /* env_window_slot */
        if (f->slot_names[i] != target->root) continue;
        if (f->slot_values[i] != root) {
            if (RAY_UNLIKELY(!f->slot_values[i])) {   /* root is bound: never NULL */
                env_publish_hidden(f, i, root);
                break;
            }
            ray_retain(root);
            ray_release(f->slot_values[i]);
            f->slot_values[i] = root;
        }
        if (f->slot_rows) f->slot_rows[i] = 2;
        break;
    }
    return RAY_OK;
}

static bool target_writable(ray_t* v, uint32_t refs) {
    return v && !RAY_IS_ERR(v) && ray_atomic_load(&v->rc) == refs &&
           v->mmod == 0 && !(v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA));
}

bool ray_env_target_sole(const ray_env_target_t* target, ray_t* value,
                          uint32_t refs) {
    ray_t* root = target_root(target);
    uint32_t mirror = target_mirror(target, root) >= 0 ? 1 : 0;
    if (!target->dotted) {
        bool sole = root == value && target_writable(value, 1 + mirror + refs);
        /* the caller may now write the value where it lies */
        if (sole) atomic_fetch_add_explicit(&g_inplace_epoch, 1, memory_order_relaxed);
        return sole;
    }
    const int64_t* segs;
    int n = ray_sym_segs(target->name, &segs);
    ray_t* v = root;
    for (int i = 1; i < n; i++) {
        if (!v || v->type != RAY_DICT ||
            !target_writable(v, i == 1 ? 1 + mirror : 1)) return false;
        ray_t* vals = ray_dict_slots(v)[1];
        if (!vals || vals->type != RAY_LIST || !target_writable(vals, 1)) return false;
        v = ray_dict_probe_sym_borrowed(v, segs[i]);
    }
    bool sole = v == value && target_writable(value, 1 + refs);
    if (sole) atomic_fetch_add_explicit(&g_inplace_epoch, 1, memory_order_relaxed);
    return sole;
}

/* The error a scope push that fails answers: the scopes are full, memory
 * is not short (#2385). */
ray_t* ray_env_scope_limit(void) {
    return ray_error("limit", "scopes: nested deeper than %d", RAY_SCOPE_CAP);
}

/* How many narrow windows this thread has open (ray_env_window_link), so a
 * builtin that widens them pays one test while there are none (#2757).  A
 * frame dropped without ray_env_pop_scope leaves it high: a scan that
 * finds nothing, never a window left narrow. */
static _Thread_local int32_t g_narrow_open;
static inline void env_narrow_close(void) { if (g_narrow_open > 0) g_narrow_open--; }

static ray_err_t env_push_scope(uint8_t kind) {
    if (__VM->scope_depth >= RAY_SCOPE_CAP) return RAY_ERR_LIMIT;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth];
    f->keys = f->keys_inline;
    f->vals = f->vals_inline;
    f->cap = RAY_FRAME_CAP;
    f->count = 0;
    f->kind = kind;
    if (kind == RAY_SCOPE_QUERY) f->query_user_lets = 0;
    f->lexical = 0;
    f->eval_window = 0;
    f->slot_values = NULL;
    f->slot_names = NULL;
    f->slot_rows = NULL;
    f->slot_count = 0;
    f->slot_full = NULL;
    f->rows = f->rows_inline;
    f->named = 0;
    f->cells_marked = 0;
    f->table = NULL;
    f->table_from = 0;
    f->serial = 0;
    f->shadows = f->shadows_inline;
    f->n_shadows = 0;
    f->shadows_cap = RAY_FRAME_SHADOWS;
    f->noted = 0;
    f->colcap = 0;
    f->wincap = 0;
    f->names = __VM->scope_depth > 0 ? f[-1].names : 0;
    if (kind == RAY_SCOPE_QUERY) {
        if (++g_query_serial == 0) ++g_query_serial;   /* never 0 */
        f->serial = g_query_serial;
    }
    __VM->scope_depth++;
    return RAY_OK;
}

ray_err_t ray_env_push_call_scope(ray_t* table, bool named) {
    ray_err_t err = env_push_scope(RAY_SCOPE_CALL);
    if (err != RAY_OK) return err;
    ray_env_mark_call_scope(table, named);
    return RAY_OK;
}

void ray_env_mark_call_scope(ray_t* table, bool named) {
    env_frames_moved();
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    f->kind = RAY_SCOPE_CALL;
    f->named = named;
    f->table = table;
    f->table_from = f->count;
    if (table) f->names = ~UINT64_C(0);   /* binds columns as read */
}


/* Mark the frame `below` levels under the top one as a lexical boundary
 * for closure capture (see ray_scope_frame_t.lexical). */
void ray_env_mark_lexical_scope(int32_t below) {
    if (!__VM) return;
    env_frames_moved();
    int32_t d = __VM->scope_depth - 1 - below;
    if (d >= __VM->scope_base) __VM->scope_stack[d].lexical = 1;
}

ray_err_t ray_env_push_scope(void) {
    return env_push_scope(RAY_SCOPE_LEXICAL);
}

ray_err_t ray_env_push_query_scope(void) {
    return env_push_scope(RAY_SCOPE_QUERY);
}

/* A query helper's frame ends (cells_marked): the cells of the row it
 * bound for the columns it read (env_call_frame_value) lose the marks
 * ray_query_helper_value gave them, so one the call kept or returned is a
 * plain string or symbol (#2043). */
static __attribute__((noinline, cold)) void env_frame_unmark_cells(ray_scope_frame_t* f) {
    /* only the columns bound on demand: a parameter may be the caller's
     * own cell, whose mark is its pass's */
    for (int32_t i = f->table_from; i < f->count; i++) {
        ray_t* v = f->vals[i];
        if (f->rows[i] && v && (v->type == -RAY_STR || v->type == -RAY_SYM))
            v->attrs &= (uint8_t)~(RAY_ATTR_STR_CELL | RAY_ATTR_STR_COLCELL | RAY_ATTR_SYM_COLCELL);
    }
}

/* The value bound to sym_id in the frame at depth d itself, borrowed; NULL
 * when there is none. */
ray_t* ray_env_frame_value(int32_t d, int64_t sym_id) {
    if (!__VM || d < __VM->scope_base || d >= __VM->scope_depth) return NULL;
    ray_scope_frame_t* f = &__VM->scope_stack[d];
    for (int32_t i = 0; i < f->count; i++)
        if (f->keys[i] == sym_id) return f->vals[i];
    return NULL;
}

bool ray_env_frame_binds_local(int32_t d, int64_t sym_id) {
    if (!__VM || d < __VM->scope_base || d >= __VM->scope_depth) return false;
    ray_scope_frame_t* f = &__VM->scope_stack[d];
    for (int32_t i = 0; i < f->count; i++)
        if (f->keys[i] == sym_id) {
            if (!f->vals[i] || (f->kind == RAY_SCOPE_CALL && f->table && i >= f->table_from)) return false;
            /* a capture of a query's binding is a column of the query
             * only when the source table has one of that name and the
             * capture holds it: the column itself, or a group's or a
             * row's part of it.  An alias or a local of the query, as
             * long as the table, is a caller's local. */
            if (i < 64 && ((f->colcap >> i) & 1)) {
                ray_t* v = f->vals[i];
                ray_t* col = f->table && f->table->type == RAY_TABLE ? ray_table_slot(f->table, sym_id) : NULL;
                return !(col && (v == col || v->type < 0 || (ray_is_vec(v) && (v->attrs & RAY_ATTR_SLICE) && v->slice_parent == col) ||
                                 ray_len(v) != ray_len(col)));
            }
            return true;
        }
    return false;
}

void ray_env_pop_scope(void) {
    if (__VM->scope_depth <= 0) return;
    env_frames_moved();
    __VM->scope_depth--;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth];
    if (__builtin_expect(f->slot_full != NULL, 0)) { f->slot_full = NULL; env_narrow_close(); }
    if (__builtin_expect(f->cells_marked, 0)) env_frame_unmark_cells(f);
    for (int32_t i = 0; i < f->count; i++) {
        if (f->vals[i]) ray_release(f->vals[i]);
    }
    if (f->keys != f->keys_inline) ray_sys_free(f->keys);
    if (f->vals != f->vals_inline) ray_sys_free(f->vals);
    if (f->rows != f->rows_inline) ray_sys_free(f->rows);
    if (f->n_shadows) env_frame_unshadow(f);
    f->serial = 0;
    f->keys = f->keys_inline;
    f->vals = f->vals_inline;
    f->rows = f->rows_inline;
    f->cap = RAY_FRAME_CAP;
    f->count = 0;
    f->kind = RAY_SCOPE_LEXICAL;
    f->named = 0;
    f->cells_marked = 0;
    f->table = NULL;
    f->table_from = 0;
}

/* Hide every frame now on the stack until the matching
 * ray_env_isolate_end: lookups, bindings, mutation targets and closure
 * captures see only the frames pushed after this point, then the
 * globals, as at the top level.  Returns the base to hand back. */
int32_t ray_env_isolate_begin(void) {
    int32_t saved = __VM->scope_base;
    __VM->scope_base = __VM->scope_depth;
    env_frames_moved();   /* a cached resolve may name a hidden binding */
    return saved;
}

void ray_env_isolate_end(int32_t saved) {
    while (__VM->scope_depth > __VM->scope_base) ray_env_pop_scope();
    __VM->scope_base = saved;
    env_frames_moved();
}

/* The top frame is a compiled frame's window around `eval` or `resolve`
 * (see ray_scope_frame_t.eval_window). */
void ray_env_mark_eval_window(void) {
    env_frames_moved();
    if (__VM && __VM->scope_depth > __VM->scope_base)
        __VM->scope_stack[__VM->scope_depth - 1].eval_window = 1;
}

/* The binding of `name` in spill frame f, its key's index, or -1. */
static int32_t env_spill_key(const ray_scope_frame_t* f, int64_t name) {
    for (int32_t k = 0; k < f->count; k++)
        if (f->keys[k] == name && f->vals[k]) return k;
    return -1;
}

/* A window's frame `w` bound from its slots, where a `do`'s spill frame is
 * pushed (#2081): a name that frame binds, with no bound slot of the name
 * inside the `do`, is the `do`'s binding there, and the outer slot's value
 * the window bound would hide it.  The window leaves the name to the spill
 * frame, below it, where a read in the text and a write by name find it.
 * Ends the bind as ray_env_scope_bind does, which met the window's
 * RAY_WINDOW_DO_TAG(first), its last sym: the `do`s' spill slots are at
 * first and after. */
static __attribute__((noinline, cold)) ray_err_t env_bind_do_window(const int64_t* syms, int32_t n,
                                                                    ray_t** slots, uint8_t* rows,
                                                                    int32_t first) {
    ray_scope_frame_t* w = &__VM->scope_stack[__VM->scope_depth - 1];
    w->slot_values = slots;
    w->slot_names = syms;
    w->slot_rows = rows;
    w->slot_count = n;
    bool pushed = false;
    for (int32_t j = first; j < n && !pushed; j++) pushed = syms[j] == RAY_WINDOW_SPILL && slots[j];
    for (int32_t k = pushed ? w->count - 1 : -1; k >= 0; k--) {
        int64_t key = w->keys[k];
        for (int32_t j = n - 1; j >= 0; j--) {
            int64_t s = syms[j];
            if (s == RAY_WINDOW_SPILL) {
                ray_scope_frame_t* sf = env_spill_frame(slots[j]);
                if (sf && env_spill_key(sf, key) >= 0) {
                    (void)env_frame_bind_rows(w, key, NULL, 0);
                    break;
                }
                continue;
            }
            if (s < -1 && !RAY_WINDOW_IS_SPILL(s)) s = -2 - s;
            if (s == key && slots[j]) break;   /* a slot inside the `do`, bound: the window's */
        }
    }
    w->table_from = w->count;
    return RAY_OK;
}

/* A compiled closure's window `f` (ray_env_scope_bind) binds its slots: a
 * slot still holding a capture of a query's column (RAY_CAP_COLUMN, while
 * that query is the innermost one) is marked wincap, so a query nested in
 * the code the window runs reads its own table's column of that name, and
 * a read of the capture counts as one of the column (#3164). */
static void env_window_colcap(ray_scope_frame_t* f, ray_t* lam) {
    ray_t* cap = LAMBDA_CLOSURE(lam);
    ray_t* flags = LAMBDA_CAPROWS(lam);
    ray_t* keys = cap && cap->type == RAY_DICT ? ray_dict_keys(cap) : NULL;
    ray_t* vals = keys ? ray_dict_vals(cap) : NULL;
    if (!keys || keys->type != RAY_SYM || !vals || vals->type != RAY_LIST || keys->len != vals->len ||
        !flags || flags->type != RAY_U8 || flags->len != keys->len ||
        !LAMBDA_CAPQ(lam) || LAMBDA_CAPQ(lam) != ray_env_query_serial())
        return;
    const uint8_t* fl = (const uint8_t*)ray_data(flags);
    for (int64_t k = 0; k < keys->len; k++) {
        if (!(fl[k] & RAY_CAP_COLUMN)) continue;
        int64_t sym = ray_read_sym(ray_data(keys), k, RAY_SYM, keys->attrs);
        ray_t* v = ((ray_t**)ray_data(vals))[k];
        for (int32_t j = 0; j < f->count && j < 64; j++)
            if (f->keys[j] == sym) {
                if (f->vals[j] == v) f->wincap |= UINT64_C(1) << j;   /* not rebound since */
                break;
            }
    }
}

/* Materialize compiled-lambda locals into a fresh scope frame — the
 * compiled counterpart of call_lambda's tree-walk frame.  A runtime
 * special form re-evaluates its argument ASTs via ray_eval, which
 * resolves names through scope frames + globals and cannot see the
 * caller's bytecode slots; this bridges the two.  NULL slots are
 * let-locals whose initializer hasn't executed yet: in the tree walker
 * they wouldn't be bound at this point either, so they're skipped. */
ray_err_t ray_env_scope_bind(const int64_t* syms, int32_t n, ray_t** slots,
                             uint8_t* rows, ray_t* self_obj) {
    ray_err_t err = ray_env_push_scope();
    if (err != RAY_OK) return err;
    if (self_obj) {
        if (g_self_sym < 0) g_self_sym = ray_sym_intern("self", 4);
        (void)ray_env_set_local(g_self_sym, self_obj);
    }
    for (int32_t i = 0; i < n; i++) {
        /* Keep slot positions, but never name private compiler spills.  A
         * slot a nested `do` hides comes as -2 - name (#2060): bound, then
         * replaced by the hiding slot's value when that one is bound. */
        int64_t sym = syms[i];
        if (sym < 0) {
            /* RAY_WINDOW_SPILL, _SPILL_FN or _DO_TAG(0 to 255): INT64_MIN
             * + 0 to 258 */
            uint64_t marker = (uint64_t)sym ^ ((uint64_t)1 << 63);
            if (RAY_UNLIKELY(marker <= 258)) {
                if (marker >= 3)   /* the last: a `do`'s window */
                    return env_bind_do_window(syms, n, slots, rows, (int32_t)(marker - 3));
                continue;
            }
            sym = sym == -1 ? -1 : -2 - sym;
        }
        if (sym < 0 || !slots[i]) continue;
        ray_err_t e = ray_env_set_local_rows(sym, slots[i], rows ? rows[i] : 0);
        if (e != RAY_OK && e != RAY_ERR_RESERVED) {
            ray_env_pop_scope();
            return e;
        }
    }
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    f->slot_values = slots;
    f->slot_names = syms;
    f->slot_rows = rows;
    f->slot_count = n;
    f->table_from = f->count;   /* a lexical frame's: the count bound (env_spill_window) */
    if (RAY_UNLIKELY(self_obj && self_obj->type == RAY_LAMBDA && LAMBDA_CAPROWS(self_obj)))
        env_window_colcap(f, self_obj);
    return RAY_OK;
}

/* The window just bound (ray_env_scope_bind) is a narrow one: `full` holds
 * every slot's name, the ones its names leave out (-1) unbound until a
 * builtin that reaches a name given at run time widens it (#2757). */
void ray_env_window_link(const int64_t* full) {
    if (!__VM || __VM->scope_depth == 0) return;
    ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
    if (!f->slot_full) g_narrow_open++;
    f->slot_full = full;
}

/* A builtin that reaches a binding by a name it is given when it runs
 * (eval, resolve, env, alter, insert, update, delete, upsert, a call
 * through a symbol) is about to: every narrow window open binds the
 * locals it left out, from their slots as they are now, and is a whole
 * window from here, as if it had bound them all when it opened.  A name a
 * window bound since (a `let` in it) keeps its binding. */
bool ray_env_narrow_window_open(void) {
    if (RAY_LIKELY(g_narrow_open == 0) || !__VM) return false;
    for (int32_t d = __VM->scope_depth - 1; d >= 0; d--)
        if (__VM->scope_stack[d].slot_full) return true;
    return false;
}

/* A lambda made in a query captures every local it can see (it keeps its
 * captures, ray_fn): `closure` (a dict, or NULL) with the locals the open
 * narrow windows it can see leave unbound added, each name no capture has,
 * from its slot as it is now, the window itself left narrow (#2757).  The
 * capture row flags `*caprows`, when kept, grow with them (0).  Returns the
 * dict, `closure` itself when nothing is added, or oom (owned, `closure`
 * released): a capture short of a local is never made. */
ray_t* ray_env_capture_narrow(ray_t* closure, ray_t** caprows) {
    if (RAY_LIKELY(g_narrow_open == 0) || !__VM) return closure;
    /* room for every slot of the frames walked: no bound runs out */
    int64_t cap = 0;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (f->slot_full) cap += f->slot_count;
        if (f->kind == RAY_SCOPE_CALL || f->lexical || f->eval_window) break;
    }
    if (cap == 0) return closure;
    int64_t keys_buf[64];
    ray_t* vals_buf[64];
    void* heap = NULL;
    int64_t* keys_in = keys_buf;
    ray_t** vals_in = vals_buf;
    if (cap > 64) {
        heap = ray_sys_alloc((size_t)cap * (sizeof(int64_t) + sizeof(ray_t*)));
        if (!heap) {
            if (closure) ray_release(closure);
            return ray_error("oom", NULL);
        }
        keys_in = heap;
        vals_in = (ray_t**)(keys_in + cap);
    }
    int64_t nk = 0;
    ray_t* ck = closure ? ray_dict_keys(closure) : NULL;
    for (int32_t d = __VM->scope_depth - 1; d >= __VM->scope_base; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        for (int32_t i = 0; f->slot_full && i < f->slot_count && nk < cap; i++) {
            int64_t sym = f->slot_full[i];
            ray_t* val = f->slot_values[i];
            if (f->slot_names[i] != -1 || sym < 0 || !val || ray_is_lazy(val)) continue;
            bool seen = false;
            for (int64_t k = 0; k < nk && !seen; k++) seen = keys_in[k] == sym;
            for (int64_t k = 0; ck && k < ck->len && !seen; k++)
                seen = ray_read_sym(ray_data(ck), k, RAY_SYM, ck->attrs) == sym;
            for (int32_t e = __VM->scope_depth - 1; e >= d && !seen; e--) {
                ray_scope_frame_t* g = &__VM->scope_stack[e];
                for (int32_t k = 0; k < g->count && !seen; k++) seen = g->keys[k] == sym;
            }
            if (seen) continue;
            keys_in[nk] = sym;
            vals_in[nk++] = val;
        }
        if (f->kind == RAY_SCOPE_CALL || f->lexical || f->eval_window) break;
    }
    ray_t* out = NULL;
    if (nk == 0) { if (heap) ray_sys_free(heap); return closure; }
    int64_t base = closure ? ray_dict_len(closure) : 0;
    ray_t* hk = ray_sym_vec_new(RAY_SYM_W64, base + nk);
    ray_t* hv = ray_list_new((int32_t)(base + nk));
    ray_t* fl = *caprows ? ray_vec_new(RAY_U8, base + nk) : NULL;
    if (!hk || RAY_IS_ERR(hk) || !hv || RAY_IS_ERR(hv) || (*caprows && (!fl || RAY_IS_ERR(fl)))) {
        if (hk && !RAY_IS_ERR(hk)) ray_release(hk); else if (hk) ray_error_free(hk);
        if (hv && !RAY_IS_ERR(hv)) ray_release(hv); else if (hv) ray_error_free(hv);
        if (fl && !RAY_IS_ERR(fl)) ray_release(fl); else if (fl) ray_error_free(fl);
        goto oom;
    }
    hk->len = 0;
    for (int64_t i = 0; i < base; i++) {
        ((int64_t*)ray_data(hk))[hk->len++] = ray_read_sym(ray_data(ck), i, RAY_SYM, ck->attrs);
        hv = ray_list_append(hv, ((ray_t**)ray_data(ray_dict_vals(closure)))[i]);
        if (!hv || RAY_IS_ERR(hv)) { ray_release(hk); if (fl) ray_release(fl); if (hv) ray_error_free(hv); goto oom; }
    }
    for (int64_t k = 0; k < nk; k++) {
        ((int64_t*)ray_data(hk))[hk->len++] = keys_in[k];
        hv = ray_list_append(hv, vals_in[k]);
        if (!hv || RAY_IS_ERR(hv)) { ray_release(hk); if (fl) ray_release(fl); if (hv) ray_error_free(hv); goto oom; }
    }
    if (fl) {
        memcpy(ray_data(fl), ray_data(*caprows), (size_t)base);
        memset((uint8_t*)ray_data(fl) + base, 0, (size_t)nk);
        fl->len = base + nk;
    }
    out = ray_dict_new(hk, hv);   /* consumes both */
    if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); if (fl) ray_release(fl); goto oom; }
    if (heap) ray_sys_free(heap);
    if (closure) ray_release(closure);
    if (fl) { ray_release(*caprows); *caprows = fl; }
    return out;
oom:
    /* never a capture short of a local: the lambda is not made */
    if (heap) ray_sys_free(heap);
    if (closure) ray_release(closure);
    return ray_error("oom", NULL);
}

void ray_env_widen_windows(void) {
    if (RAY_LIKELY(g_narrow_open == 0) || !__VM) return;
    /* every open window, a call's (a lambda the form called) below its
     * base too: the name may be resolved from inside it */
    for (int32_t d = __VM->scope_depth - 1; d >= 0; d--) {
        ray_scope_frame_t* f = &__VM->scope_stack[d];
        if (RAY_LIKELY(!f->slot_full)) continue;
        const int64_t* full = f->slot_full;
        f->slot_full = NULL;
        env_narrow_close();
        for (int32_t i = 0; i < f->slot_count; i++) {
            int64_t sym = full[i];
            if (f->slot_names[i] != -1 || sym < 0 || !f->slot_values[i]) continue;
            bool bound = false;
            for (int32_t k = 0; k < f->count && !bound; k++) bound = f->keys[k] == sym;
            if (bound) continue;
            if (env_frame_bind_rows(f, sym, f->slot_values[i], f->slot_rows ? f->slot_rows[i] : 0) == RAY_OK)
                env_names_raise(d, sym);
        }
        f->slot_names = full;
    }
}

/* Whether a slot before i that a nested `do` hides, of slot i's name, is
 * bound (#2060). */
static bool env_hidden_bound(const int64_t* syms, int32_t i, ray_t** slots) {
    for (int32_t j = i - 1; j >= 0; j--)
        if (syms[j] == -2 - syms[i] && slots[j]) return true;
    return false;
}

/* Whether a `do`'s spill slot follows slot i among the n (#2081). */
static bool env_do_spill_after(const int64_t* syms, int32_t i, int32_t n) {
    for (int32_t j = i + 1; j < n; j++)
        if (syms[j] == RAY_WINDOW_SPILL) return true;
    return false;
}

/* The window's binding at k of slot i's name differs from the slot: the
 * slot takes it.  Unless slot i is unbound, a slot the `do` hides is bound
 * and no `let` in the window bound the name (env_frame_let): then the
 * binding is the one the window's bind took from the hidden slot (#2060),
 * and a write to it by name went to that slot (ray_env_target_set), so
 * slot i stays unbound and a later read or write still reaches it.  And
 * unless a `let` in the window bound the name and slot i is outside an
 * open `do` that may bind it (a RAY_WINDOW_SPILL slot follows): then the
 * binding is the `do`'s, which the spill frame keeps: the frame's
 * table_from is set to -1, so the sync calls env_spill_window. */
static __attribute__((noinline)) void env_sync_slot(ray_scope_frame_t* f, int32_t k, const int64_t* syms,
                                                    int32_t i, ray_t** slots) {
    if (!slots[i] && env_hidden_bound(syms, i, slots) && !env_frame_let(f, k, syms[i])) return;
    if (env_frame_let(f, k, syms[i]) && env_do_spill_after(syms, i, f->slot_count)) {
        f->table_from = -1;
        return;
    }
    ray_retain(f->vals[k]);
    if (slots[i]) ray_release(slots[i]);
    slots[i] = f->vals[k];
}

/* Sync the materialized frame back into the slots and pop it.  Only
 * syms from the compiler's table sync.  A `let` inside the window of a
 * name the compiler gave no slot is kept, when the window's syms carry a
 * RAY_WINDOW_SPILL slot, in that scope's spill frame (env_spill_window,
 * #2081); in a scope with no window that can bind such a name the window
 * has none and the name goes with this frame. */
static ray_t* env_spill_window(const int64_t* syms, int32_t n, ray_t** slots);
ray_t* ray_env_scope_sync(const int64_t* syms, int32_t n, ray_t** slots) {
    if (__VM->scope_depth > 0) {
        ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
        for (int32_t i = 0; i < n; i++) {
            if (syms[i] < 0) continue;
            for (int32_t k = 0; k < f->count; k++) {
                if (f->keys[k] != syms[i]) continue;
                if (f->vals[k] != slots[i]) env_sync_slot(f, k, syms, i, slots);
                break;
            }
        }
        /* a name bound in the window beyond those bound for it, or a `do`'s
         * binding (env_sync_slot) */
        if (f->count > f->table_from) return env_spill_window(syms, n, slots);
    }
    ray_env_pop_scope();
    return NULL;
}

/* A `return` the tree walker ran in the compiled frame whose slots are
 * `slots` ends it: pop the scope frames it and the windows in it pushed,
 * down to `base` or to a spill frame of a calling frame (whose slots lie
 * below), which its caller still reads. */
void ray_env_unwind_return(ray_t** slots, int32_t base) {
    while (__VM->scope_depth > base) {
        const ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
        /* a spill frame is the one lexical frame with a serial, its id */
        if (f->kind == RAY_SCOPE_LEXICAL && f->serial && f->spill_owner < slots) break;
        ray_env_pop_scope();
    }
}

/* The frame a compiled scope's windows spill into: slots[spill] holds its
 * depth and spill id, the frame's serial (an I64 pair), NULL before the
 * first spill. */
static ray_scope_frame_t* env_spill_frame(ray_t* rec) {
    if (!rec || rec->type != RAY_I64 || rec->len != 2) return NULL;
    const int64_t* r = (const int64_t*)ray_data(rec);
    if (r[0] < __VM->scope_base || r[0] >= __VM->scope_depth) return NULL;
    ray_scope_frame_t* f = &__VM->scope_stack[r[0]];
    return f->kind == RAY_SCOPE_LEXICAL && f->serial == (uint32_t)r[1] ? f : NULL;
}

/* A window of a scope with a spill slot ends (#2081): a name a `let` in it
 * bound that no slot of the scope holds stays bound, as the tree walker's
 * frame keeps it, in the scope's spill frame, pushed on the first such
 * name.  Code compiled after the window resolves it there, through the
 * frames, as later windows and the functions it calls do.  However many
 * names the window bound, each is kept; NULL, or the error (owned) when
 * memory or the scope depth runs out, the window's frame popped either
 * way. */
static __attribute__((noinline, cold)) ray_t* env_spill_window(const int64_t* syms, int32_t n, ray_t** slots) {
    ray_scope_frame_t* w = &__VM->scope_stack[__VM->scope_depth - 1];
    int32_t spill = -1;
    for (int32_t i = 0; i < n; i++)
        if (RAY_WINDOW_IS_SPILL(syms[i])) spill = i;
    if (spill < 0) { ray_env_pop_scope(); return NULL; }   /* the name goes with the frame */
    bool in_do = syms[spill] == RAY_WINDOW_SPILL;
    if (g_self_sym < 0) g_self_sym = ray_sym_intern("self", 4);
    /* the names kept, at most all the frame's: in place below 64 */
    int64_t keys_in[64];
    ray_t* vals_in[64];
    uint8_t rows_in[64];
    int64_t* keys = keys_in;
    ray_t** vals = vals_in;
    uint8_t* rows = rows_in;
    void* heap = NULL;
    if (w->count > 64) {
        heap = ray_sys_alloc((size_t)w->count * (sizeof(int64_t) + sizeof(ray_t*) + 1));
        if (!heap) { ray_env_pop_scope(); return ray_error("oom", NULL); }
        keys = heap;
        vals = (ray_t**)(keys + w->count);
        rows = (uint8_t*)(vals + w->count);
    }
    int32_t nk = 0;
    for (int32_t k = 0; k < w->count; k++) {
        int64_t key = w->keys[k];
        if (key == g_self_sym || !w->vals[k] || ray_sym_is_private(key)) continue;
        /* a name with a slot keeps it, unless all its slots are outside
         * the `do` and a `let` in the window bound it (env_sync_slot) */
        int32_t slot = -1;
        for (int32_t i = n - 1; i >= 0 && slot < 0; i--) {
            int64_t s = syms[i];
            if (s < -1 && !RAY_WINDOW_IS_SPILL(s)) s = -2 - s;
            if (s == key) slot = i;
        }
        if (slot >= 0 && !(in_do && slot < spill && env_frame_let(w, k, key))) continue;
        keys[nk] = key;
        vals[nk] = w->vals[k];
        rows[nk] = w->rows[k];
        ray_retain(vals[nk]);
        nk++;
    }
    ray_env_pop_scope();
    ray_t* err = NULL;
    int32_t k = 0;
    if (nk > 0) {
        ray_scope_frame_t* f = env_spill_frame(slots[spill]);
        if (!f || f != &__VM->scope_stack[__VM->scope_depth - 1]) {
            static _Atomic(uint32_t) g_spill_ids;   /* unique across threads */
            ray_t* rec = ray_vec_new(RAY_I64, 2);
            ray_err_t pe = rec && !RAY_IS_ERR(rec) ? ray_env_push_scope() : RAY_ERR_OOM;
            if (pe != RAY_OK) {
                if (rec && !RAY_IS_ERR(rec)) ray_release(rec); else if (rec) ray_error_free(rec);
                err = pe == RAY_ERR_OOM ? ray_error("oom", NULL) : ray_env_scope_limit();
                k = nk;   /* nothing bound */
            } else {
                uint32_t next_id = atomic_fetch_add_explicit(&g_spill_ids, 1, memory_order_relaxed) + 1;
                if (next_id == 0) next_id = 1;
                f = &__VM->scope_stack[__VM->scope_depth - 1];
                f->serial = next_id;   /* a lexical frame's: its spill id */
                f->spill_owner = slots;
                rec->len = 2;
                ((int64_t*)ray_data(rec))[0] = __VM->scope_depth - 1;
                ((int64_t*)ray_data(rec))[1] = next_id;
                if (slots[spill]) ray_release(slots[spill]);
                slots[spill] = rec;
            }
        }
        for (; k < nk && !err; k++) {
            ray_err_t le = ray_env_let_local_rows(keys[k], vals[k], rows[k]);
            if (le != RAY_OK) err = ray_error(ray_err_code_str(le), NULL);
        }
    }
    for (int32_t j = 0; j < nk; j++) ray_release(vals[j]);
    if (heap) ray_sys_free(heap);
    return err;
}

/* OP_CLEARENV of count 0: the scope whose spill slot is *slot
 * ends, or starts again in a loop; its spill frame, and any left above it,
 * are popped. */
__attribute__((noinline)) void ray_env_spill_end(ray_t** slot) {
    if (!*slot) return;
    ray_scope_frame_t* f = env_spill_frame(*slot);
    if (f) {
        int32_t d = (int32_t)(f - __VM->scope_stack);
        while (__VM->scope_depth > d) ray_env_pop_scope();
    }
    ray_release(*slot);
    *slot = NULL;
}

int ray_env_spill_get(ray_t* rec, int64_t name, ray_t** out, uint8_t* rows) {
    ray_scope_frame_t* f = rec ? env_spill_frame(rec) : NULL;
    int32_t k = f ? env_spill_key(f, name) : -1;
    if (k < 0) return 0;
    ray_t* v = env_frame_read(f, k);
    if (RAY_IS_ERR(v)) { *out = v; return -1; }
    ray_retain(v);
    *out = v;
    *rows = f->rows[k] & (uint8_t)~RAY_ROWS_MARKS;
    return 1;
}

/* ---- Iteration ---- */

int32_t ray_env_list(int64_t* sym_ids, ray_t** vals, int32_t max_entries) {
    int32_t n = g_env.count < max_entries ? g_env.count : max_entries;
    for (int32_t i = 0; i < n; i++) {
        sym_ids[i] = g_env.keys[i];
        vals[i] = g_env.vals[i];
    }
    return n;
}

int32_t ray_env_list_user(int64_t* sym_ids, ray_t** vals, int32_t max_entries) {
    int32_t out = 0;
    for (int32_t i = 0; i < g_env.count && out < max_entries; i++) {
        if (!g_env.user[i]) continue;
        sym_ids[out] = g_env.keys[i];
        vals[out]    = g_env.vals[i];
        out++;
    }
    return out;
}

/* ---- Prefix lookup ---- */

static const char* s_keywords[] = {
    "do", "false", "fn", "if", "let", "set", "times", "true", "while", NULL
};

/* Compare helper for qsort on const char* */
static int cmp_str_ptr(const void* a, const void* b) {
    return strcmp(*(const char**)a, *(const char**)b);
}

bool ray_env_has_name(const char* name, int64_t len) {
    if (!name || len <= 0) return false;
    for (int32_t i = 0; i < g_env.count; i++) {
        ray_t* s = ray_sym_str(g_env.keys[i]);
        if (!s) continue;
        const char* n = ray_str_ptr(s);
        if (!n) continue;
        if ((int64_t)strlen(n) == len && memcmp(n, name, (size_t)len) == 0)
            return true;
    }
    for (const char** kw = s_keywords; *kw; kw++) {
        if ((int64_t)strlen(*kw) == len && memcmp(*kw, name, (size_t)len) == 0)
            return true;
    }
    return false;
}

int64_t ray_env_lookup_prefix(const char* prefix, int64_t len,
                              const char** results, int64_t max_results) {
    int64_t count = 0;

    /* Scan global env keys */
    for (int32_t i = 0; i < g_env.count && count < max_results; i++) {
        ray_t* s = ray_sym_str(g_env.keys[i]);
        if (!s) continue;
        const char* name = ray_str_ptr(s);
        if (!name) continue;
        int64_t nlen = (int64_t)strlen(name);
        if (nlen >= len && strncmp(name, prefix, (size_t)len) == 0) {
            /* Deduplicate against what we already have */
            int dup = 0;
            for (int64_t j = 0; j < count; j++) {
                if (strcmp(results[j], name) == 0) { dup = 1; break; }
            }
            if (!dup) results[count++] = name;
        }
    }

    /* Scan static keyword list */
    for (const char** kw = s_keywords; *kw && count < max_results; kw++) {
        int64_t klen = (int64_t)strlen(*kw);
        if (klen >= len && strncmp(*kw, prefix, (size_t)len) == 0) {
            int dup = 0;
            for (int64_t j = 0; j < count; j++) {
                if (strcmp(results[j], *kw) == 0) { dup = 1; break; }
            }
            if (!dup) results[count++] = *kw;
        }
    }

    /* Sort alphabetically */
    if (count > 1) {
        qsort((void*)results, (size_t)count, sizeof(const char*), cmp_str_ptr);
    }
    return count;
}

ray_err_t ray_env_set_local(int64_t sym_id, ray_t* val) {
    /* Reserved names (.sys.*, .os.*, .csv.*, .ipc.*) can only be
     * populated by builtin registration (ray_env_bind).  Refuse at
     * every user-reachable binding path so `(let .sys.gc 99)` or a
     * lambda parameter named `.sys.gc` cannot shadow the builtin.
     * Narrow carve-out: the five `.ipc.on.*` connection-hook syms are
     * user-settable here too, matching the global `ray_env_set` path. */
    if (ray_sym_is_reserved(sym_id) && !ray_sym_is_ipc_hook(sym_id))
        return RAY_ERR_RESERVED;
    /* A restricted request binds only in frames it opened itself.  With
     * none open the binding would go to the global frame (`set` is refused
     * for the same reason), or, for a request evaluated while server code
     * waits inside a frame, into that code's frame: either way it would
     * rebind a name other code reads.  restricted_base is the depth the
     * request began at (ray_eval_restrict_enter).  A `let` inside a lambda
     * or `do` of the request's own stays allowed. */
    if (__VM->restricted && __VM->scope_depth <= __VM->restricted_base)
        return RAY_ERR_ACCESS;
    if (__VM->scope_depth <= __VM->scope_base) return ray_env_set(sym_id, val);
    if (ray_sym_is_dotted(sym_id)) {
        return env_set_dotted(sym_id, val, lookup_top_frame, env_bind_local, -1);
    }
    return env_bind_local(sym_id, val);
}
