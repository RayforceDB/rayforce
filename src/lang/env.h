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

#ifndef RAY_ENV_H
#define RAY_ENV_H

#include <rayforce.h>
#include "lang/eval.h"

/* Create function objects. Name stored inline in aux[0..15].
 * The function pointer is in the i64 field. */
ray_t* ray_fn_unary(const char* name, uint8_t fn_attrs, ray_unary_fn fn);
ray_t* ray_fn_binary(const char* name, uint8_t fn_attrs, ray_binary_fn fn);
ray_t* ray_fn_vary(const char* name, uint8_t fn_attrs, ray_vary_fn fn);

/* Read builtin name from aux[2..15] (null-terminated, max 13 chars).
 * Bytes 0-1 reserved for DAG opcode on all function types. */
static inline const char* ray_fn_name(const ray_t* fn) {
    return (const char*)fn->aux + 2;
}

/* A builtin's own registered name, interned once where it is registered
 * (reg_bind) and kept in the first word of the block's data, which the
 * smallest block has past the header; -1 for a function object no
 * registration named.  A load, where reading the name back interned it. */
static inline int64_t ray_fn_own_sym(const ray_t* fn) {
    return ((const int64_t*)(const void*)fn->data)[0];
}
static inline void ray_fn_set_own_sym(ray_t* fn, int64_t sym) {
    ((int64_t*)(void*)fn->data)[0] = sym;
}

/* A function object the core makes for its own use outside registration
 * (a query's rewrite, a compiled form's step): ray_fn_unary,
 * ray_fn_binary or ray_fn_vary with `name` as its own name, so it is the
 * core's object.  One the public constructors make for an embedder has
 * none, whatever name it carries (#2580), and a query judges it as having
 * an effect (#2585). */
ray_t* ray_fn_core_unary(const char* name, uint8_t fn_attrs, ray_unary_fn fn);
ray_t* ray_fn_core_binary(const char* name, uint8_t fn_attrs, ray_binary_fn fn);
ray_t* ray_fn_core_vary(const char* name, uint8_t fn_attrs, ray_vary_fn fn);

/* The name a builtin is known by when the core decides what it is: the
 * name it carries for an object with an own name (one the core
 * registered or made, ray_fn_core_*), and "" for any other, which names
 * no builtin.
 * The text an object carries is a label (errors, spans, format) and
 * says what it is only through this. */
static inline const char* ray_fn_core_name(const ray_t* fn) {
    return ray_fn_own_sym(fn) >= 0 ? ray_fn_name(fn) : "";
}

/* aux[15] of a builtin: its query flags, set where the builtins are
 * registered.  The byte also ends a name of RAY_FN_NAME_INLINE bytes, so
 * only a builtin whose name is shorter carries one (registration checks).
 * RAY_FNQ_ROWWISE: the planner lowers the builtin row by row, so its
 * result over a column's rows is the rows' (ray_query_rowwise_builtin). */
#define RAY_FNQ_ROWWISE 0x01
/* RAY_FNQ_LOWER: the builtin's place in the planner's lowering tables, 0
 * when it is not lowered to a DAG node; registration gives it
 * (RAY_REG_LOWER in eval.c, #2140). */
#define RAY_FNQ_LOWER 0x7e
#define RAY_FNQ_LOWER_SHIFT 1
/* RAY_FNQ_LOWER_UNARY: a variadic builtin's place is in the unary table,
 * read for a call of one argument only; a call of any other arity goes to
 * the evaluator (RAY_REG_LOWER_UNARY in eval.c). */
#define RAY_FNQ_LOWER_UNARY 0x80
/* The places in the lowering tables: a binary (or variadic) builtin's in
 * the binary table, a unary builtin's, or a variadic one's marked
 * RAY_FNQ_LOWER_UNARY, in the unary table.  Registration
 * gives each lowered builtin its place (RAY_REG_LOWER). */
enum {
    RAY_DAGB_ADD = 1, RAY_DAGB_SUB, RAY_DAGB_MUL, RAY_DAGB_DIV, RAY_DAGB_MOD,
    RAY_DAGB_GT, RAY_DAGB_LT, RAY_DAGB_GE, RAY_DAGB_LE, RAY_DAGB_EQ,
    RAY_DAGB_NE, RAY_DAGB_OR, RAY_DAGB_IN, RAY_DAGB_AND, RAY_DAGB_IDIV,
    RAY_DAGB_POW, RAY_DAGB_LIKE, RAY_DAGB_ILIKE, RAY_DAGB_NOT_IN,
    RAY_DAGB_STR_FIND,
    RAY_DAGB_N
};
enum {
    RAY_DAGU_LAG = 1, RAY_DAGU_NEG, RAY_DAGU_NOT, RAY_DAGU_ABS, RAY_DAGU_EXP,
    RAY_DAGU_LOG, RAY_DAGU_SIN, RAY_DAGU_COS, RAY_DAGU_TAN, RAY_DAGU_LEAD,
    RAY_DAGU_SUMS, RAY_DAGU_AVGS, RAY_DAGU_MINS, RAY_DAGU_MAXS,
    RAY_DAGU_PRDS, RAY_DAGU_ASIN, RAY_DAGU_ACOS, RAY_DAGU_ATAN,
    RAY_DAGU_CEIL, RAY_DAGU_SQRT, RAY_DAGU_TRIM, RAY_DAGU_ISNULL,
    RAY_DAGU_FILLS, RAY_DAGU_FLOOR, RAY_DAGU_ROUND, RAY_DAGU_UPPER,
    RAY_DAGU_LOWER, RAY_DAGU_DELTAS, RAY_DAGU_RATIOS, RAY_DAGU_DIFFER,
    RAY_DAGU_STRLEN, RAY_DAGU_SIGNUM, RAY_DAGU_RECIPROCAL,
    RAY_DAGU_N
};
static inline bool ray_fn_query_rowwise(const ray_t* fn) {
    return fn && fn->type >= RAY_UNARY && fn->type <= RAY_VARY && (fn->aux[15] & RAY_FNQ_ROWWISE);
}

/* Global environment: symbol -> function object dict */
ray_err_t ray_env_init(void);
void     ray_env_destroy(void);
ray_t*    ray_env_get(int64_t sym_id);
/* Borrowed flat lookup just below the current (topmost) query frame. */
ray_t*    ray_env_get_before_query(int64_t sym_id);
/* Borrowed flat global binding, ignoring local/query frames. */
ray_t*    ray_env_get_global(int64_t sym_id);
/* Borrowed raw global binding, ignoring __VM->lib_clean builtin override. */
ray_t*    ray_env_get_global_raw(int64_t sym_id);
bool      ray_env_query_only_rowwise(int64_t sym_id);
/* The query-only builtin bound to `sym_id` (ray_env_bind_query_only), or
 * NULL.  Borrowed. */
ray_t*    ray_env_query_only_fn(int64_t sym_id);
ray_t*    ray_env_path_get(ray_t* head, int64_t sym_id);
ray_t*    ray_env_path_get_if(ray_t* head, int64_t sym_id, bool (*admit)(ray_t*));
ray_t*    ray_env_path_get_bound(ray_t* head, int64_t sym_id, const int64_t* bidx, ray_t* const* bval, int nb);
ray_t*    ray_env_resolve_bound(int64_t sym_id, uint8_t* rows, const int64_t* bidx, ray_t* const* bval, int nb);
ray_t*    ray_env_get_local(int64_t sym_id);
/* A dotted name's leaf sits under a global chain of dicts held only once. */
bool      ray_env_dotted_sole(int64_t sym_id, ray_t* leaf);

/* A quoted mutator resolves once, then publishes into that same binding.
 * scope is a frame index, or -1 for a global; dotted means dict traversal. */
typedef struct {
    int64_t name;
    int64_t root;
    int32_t scope;
    bool dotted;
} ray_env_target_t;
ray_err_t ray_env_target_resolve(int64_t name, ray_env_target_t* target,
                                 ray_t** value);
/* A mutator reached through a head other than the literal insert or alter,
 * or a global alias of one, is an ordinary callee: its quoted target names
 * no binding of the function making the call.  `via_callee` resolves the
 * name past that function's own frames (up to the frame that bounds it:
 * its parameters, lets and captures), as compiled code does, where those
 * frames are not in scope.  The tree walker arms the flag just before it
 * calls such a mutator; insert and alter take it on entry. */
ray_err_t ray_env_target_resolve_via(int64_t name, bool via_callee,
                                     ray_env_target_t* target, ray_t** value);
void ray_env_mutator_callee_arm(void);
bool ray_env_mutator_callee_take(void);
ray_err_t ray_env_target_set(const ray_env_target_t* target, ray_t* value);
/* refs counts the mutator's owning refs, excluding binding/VM mirror refs. */
bool ray_env_target_sole(const ray_env_target_t* target, ray_t* value,
                          uint32_t refs);

/* User-facing binder.  Refuses any name starting with `.` — that root is
 * reserved for system namespaces (.sys, .os, .io, .ipc, …) populated by
 * builtin registration.  Returns RAY_ERR_RESERVED in that case. */
ray_err_t ray_env_set(int64_t sym_id, ray_t* val);

/* Internal binder used by builtin registration.  Identical to ray_env_set
 * but WITHOUT the reserved-namespace guard.  Do NOT call this from user-
 * exposed paths; it is the intended way to populate `.sys` / `.os` etc.
 * during ray_lang_init. */
ray_err_t ray_env_bind(int64_t sym_id, ray_t* val);

/* Flat variant of ray_env_bind: writes the binding directly into the
 * global env hash without traversing dotted-segment dict upserts.
 * Used to register every fully-qualified builtin name (`.sys.gc`,
 * `.os.getenv`, …) alongside the root namespace dict, so prefix
 * lookup (REPL completion + highlighter) enumerates them all. */
ray_err_t ray_env_bind_flat(int64_t sym_id, ray_t* val);

/* True if a symbol's interned name starts with `.` — i.e. it belongs to
 * the reserved namespace populated at startup by builtin registration.
 * User-level binders (ray_env_set, ray_env_set_local, lambda parameter
 * installer) refuse such names so system bindings can't be shadowed. */
bool ray_sym_is_reserved(int64_t sym_id);

/* True if a symbol is one of the five user-settable IPC connection-hook
 * names: `.ipc.on.open`, `.ipc.on.close`, `.ipc.on.sync`, `.ipc.on.async`,
 * `.ipc.on.auth`.  These are the narrow carve-out from the reserved-name
 * reject in `ray_env_set` / `ray_env_set_local` and the compile-time `let`
 * guard; everything else under `.ipc.*` stays unsettable.  Lazy-interned
 * on first probe — idempotent within one sym-table lifetime; the cache
 * is invalidated in `ray_env_destroy` so it survives runtime cycles. */
bool ray_sym_is_ipc_hook(int64_t sym_id);

/* Stable index → sym-id accessor for the five IPC hook names.  Used by
 * `src/core/ipc.c` to look up hook bindings from `g_env` without having
 * to maintain its own duplicate cache (and its own stale-cache bug
 * across runtime cycles).  `idx` must be one of:
 *   0 = .ipc.on.open
 *   1 = .ipc.on.close
 *   2 = .ipc.on.sync
 *   3 = .ipc.on.async
 *   4 = .ipc.on.auth
 * Out-of-range returns -1. */
int64_t ray_sym_ipc_hook(int idx);

/* Resolve a name for a Rayfall expression (tree-walking eval or bytecode
 * op_resolve): returns an OWNED ref (rc >= 1) that the caller must
 * release, or NULL if undefined.  Unlike ray_env_get which returns a
 * borrowed ref and leaves refcount management to the caller, env_resolve
 * retains before returning — so name-resolution sites can drop their
 * manual ray_retain and still participate in the dotted-sym temporal
 * extraction path (e.g. `trades.Time.dd`), which allocates fresh values
 * mid-walk. */
ray_t*    ray_env_resolve(int64_t sym_id);

/* Prefix lookup: scan global env + keywords for names starting with prefix.
 * Fills results[] with pointers to interned name strings (valid until next
 * sym table mutation).  Returns count of matches (up to max_results).
 * Results are sorted alphabetically. */
int64_t ray_env_lookup_prefix(const char* prefix, int64_t len,
                              const char** results, int64_t max_results);

/* True iff `name[0..len)` is an exact-match global env binding or
 * keyword.  Does NOT intern the probed string (unlike ray_env_get which
 * would need a sym_id).  Used by the REPL highlighter to decide whether
 * to paint the current word green — the prefix-lookup API returns only
 * the first-matching entry, which would misclassify `de` as non-builtin
 * when an alphabetically-earlier `desc`/`del` hits the same prefix. */
bool ray_env_has_name(const char* name, int64_t len);

/* Iterate global environment entries.
 * Fills sym_ids[] and vals[] with up to max_entries items.
 * Returns count of entries written. */
int32_t ray_env_list(int64_t* sym_ids, ray_t** vals, int32_t max_entries);

/* Iterate ONLY user-defined bindings (slots last written via ray_env_set,
 * not ray_env_bind).  Powers the journal snapshot — the .qdb file would
 * otherwise carry every builtin, which is wasteful and breaks on reload
 * because builtin function objects hold absolute pointers from the prior
 * process.  A user `(set + 42)` over a builtin flips the slot to user-
 * defined, so explicit overrides are preserved. */
int32_t ray_env_list_user(int64_t* sym_ids, ray_t** vals, int32_t max_entries);

/* Total number of bindings currently in the global env (builtins +
 * user).  Useful for sizing buffers before ray_env_list. */
int32_t ray_env_global_count(void);

/* Reverse-map a builtin function object to the sym_id it is bound under in the
 * global env (the first global holding it), or -1 if no global holds it.  A
 * builtin's full name, which the object only inlines to 13 bytes
 * (ray_fn_name), is its own registered one (ray_env_builtin_own_sym);
 * serialization uses ray_env_fn_wire_sym. */
int64_t ray_env_builtin_sym(const ray_t* fn);

/* A builtin's own registered name, read from the function object: after
 * (set first raise) the object `first` holds reports `raise`, where
 * ray_env_builtin_sym answers the first global holding it.  It is the id
 * registration stored (ray_fn_own_sym), or ray_fn_core_*'s for an object
 * the core made; -1 when `fn` is no builtin or an object the core did not
 * name, as an embedder's native is, whatever name it carries (#2580). */
#define RAY_FN_NAME_INLINE 13
int64_t ray_env_builtin_own_sym(const ray_t* fn);

/* The builtin registered under `sym_id` (borrowed): the object builtin
 * registration bound to the name it registered it as, whatever a global of
 * that name holds now; NULL when no builtin was registered under it.  It
 * is what a serialized builtin names (#3043). */
ray_t* ray_env_registered_builtin(int64_t sym_id);

/* The name a function object is serialized under, or -1 when it has none
 * a receiver can resolve to it.  A builtin (or a copy of one with the same
 * function) goes by its registered name, however it is bound.  Any other
 * function goes by a global holding it whose name is no builtin's and has
 * no NUL byte, else by the name it carries when that name, no builtin's,
 * reaches it among the globals (a native at a dotted path).  Locals never
 * count.  An unbound or local-only native, one bound only under a
 * builtin's name or a name with a NUL byte, or an object the core made for
 * its own use labelled as a builtin whose function it does not have, even
 * under a global alias, has none. */
int64_t ray_env_fn_wire_sym(ray_t* fn);

#ifdef DEBUG
/* Test seam: every growth of the registered-builtin table fails as out of
 * memory while on (builtin registration then aborts). */
void ray_env_reg_fail_for_test(bool on);
/* Test seam (#3200): the comparisons binds made against frame keys and
 * against the names `let`s hide, and the bulk column binds, since the last
 * call; the counts restart at zero. */
typedef struct { uint64_t key_cmps, shadow_cmps, binds; } ray_env_bind_stats_t;
void ray_env_bind_stats_for_test(ray_env_bind_stats_t* out);
/* Fail the next required query-frame key allocation. */
extern _Thread_local bool ray_env_query_keys_fail_for_test;
#endif

/* Local scope stack for lexical binding (let, do, lambda).  A push fails
 * only when the RAY_SCOPE_CAP scopes are in use: RAY_ERR_LIMIT, raised as
 * ray_env_scope_limit(). */
ray_err_t ray_env_push_scope(void);
ray_t*    ray_env_scope_limit(void);
void      ray_env_mark_lexical_scope(int32_t below);
/* A named-call boundary: lookups below it see only `table`'s columns
 * (NULL for none) and then the globals. */
ray_err_t ray_env_push_call_scope(ray_t* table, bool named);
/* Turn the top frame into a call boundary (its current bindings stay
 * ordinary locals; source columns bind above them). */
void      ray_env_mark_call_scope(ray_t* table, bool named);
/* True inside a helper called from a query (a call frame above the
 * query's frames); `named` reports whether it was called by name. */
bool      ray_env_in_query_helper(bool* named);
/* Bind a query-only builtin (ilike, #1826): no global holds it.  The head
 * of a call in query text (a query's clause, or a helper it calls) whose
 * name is bound nowhere, neither a local, a column nor a global, calls
 * this function; anywhere else, and read as a value, the name stays
 * undefined.  Retains `fn`. */
void      ray_env_bind_query_only(int64_t sym_id, ray_t* fn);
/* The query-only builtin a call head names (owned), or NULL. */
ray_t*    ray_env_query_only_head(int64_t sym_id);
ray_t*    ray_env_head_builtin(int64_t sym_id, bool in_callee);
ray_t*    ray_env_get_head(int64_t sym_id);
/* ray_env_get_head for the planner's lowering of a call head, the same
 * answer; `*framed` is false when no frame the lookup reads binds the name,
 * so no lexical local does either (ray_env_has_lexical_local is false). */
ray_t*    ray_env_get_query_head(int64_t sym_id, bool* framed);
/* The name's global holds the builtin of its name, judged by the object
 * (its own registered name), whether or not a user wrote it back there. */
bool      ray_env_global_builtin(int64_t sym_id);
/* That builtin, owned, or NULL when the global holds another value. */
ray_t*    ray_env_builtin_global(int64_t sym_id);

/* The global names bound directly to the in or not-in builtin (#2008),
 * for the query gates that look for a membership call without resolving
 * every head: a bit per name, its id modulo 64, set while some such name
 * has it.  Kept where a global is bound, as the globals themselves are. */
extern uint64_t g_env_member_mask;
/* The bits of the names among them other than in and not-in themselves. */
extern uint64_t g_env_member_alias_mask;
/* The same for the global names bound to a lambda whose body has
 * statements before its value or whose one statement is a call (#2074),
 * and by the next six bits of their ids: a name is one of them only when
 * both its bits are set. */
extern uint64_t g_env_leads_mask, g_env_leads_mask2;
/* Moved each time a global is bound to a lambda or stops being bound to one,
 * or a name of in, not-in or apply moves: what is known of the global
 * lambdas holds while it stays. */
extern uint64_t g_env_lambda_gen;
/* The global names bound to a lambda or to the apply builtin, kept the same
 * way: a call through one may reach in or not-in (#2062). */
extern uint64_t g_env_callee_mask;
/* The same names by the next six bits of their ids: a name is one only
 * when it has its bit in both. */
extern uint64_t g_env_callee_hi_mask;
/* g_env_member_mask | g_env_callee_mask: a head either may be. */
extern uint64_t g_env_head_mask;
/* Bind a local with a row-provenance flag (0 no, 1 rows, 2 unknown) and the
 * marks of a grouped update's row pass (#3041), which only
 * ray_env_resolve_rows reports: RAY_ROWS_IF, a value a row-dependent `if`
 * selected; RAY_ROWS_FREE, a value made of no row's data; RAY_ROWS_OWN, a
 * value taken out of one a row holds. */
#define RAY_ROWS_IF    0x40
#define RAY_ROWS_FREE  0x20
#define RAY_ROWS_OWN   0x10
/* Lookup only: a global or a binding below the innermost query. Unlike
 * FREE this describes the name, not the value a parameter or let keeps. */
#define RAY_ROWS_OUTER 0x08
#define RAY_ROWS_MARKS (RAY_ROWS_IF | RAY_ROWS_FREE | RAY_ROWS_OWN | RAY_ROWS_OUTER)
ray_err_t ray_env_set_local_rows(int64_t sym_id, ray_t* val, uint8_t rows);
/* Provenance flag of the binding `sym_id` resolves to, or -1 if unbound. */
int       ray_env_binding_rows(int64_t sym_id);

/* While ray_env_row_track_frame is a frame's index on the scope stack (-1
 * otherwise), each name the evaluator reads (ray_env_resolve and kin, or
 * ray_env_get_read) from one of that frame's bindings adds one to
 * ray_env_row_reads: what a query's evaluation actually read of the columns
 * it bound there (#3164).  A lookup that only judges a name, ray_env_get,
 * counts nothing. */
extern _Thread_local int32_t ray_env_row_track_frame;
extern _Thread_local uint64_t ray_env_row_reads;
/* Of those reads, the ones of a name a `let` the query ran bound in that
 * frame: no column (#3298). */
extern _Thread_local uint64_t ray_env_row_let_reads;
/* The frames of the counts that enclose the current one (a query nested in
 * a counted argument counting its own), innermost last, and how many of the
 * reads made since were of them: ray_env_row_reads of the enclosing count
 * once the nested one ends.  Past RAY_ENV_ROW_OUTER_MAX levels a frame is
 * not listed, and a read of it is not counted. */
#define RAY_ENV_ROW_OUTER_MAX 8
extern _Thread_local int32_t ray_env_row_outer[RAY_ENV_ROW_OUTER_MAX];
extern _Thread_local int32_t ray_env_row_outer_n;
extern _Thread_local uint64_t ray_env_row_outer_reads;
/* ray_env_get, or ray_env_get_compiled when `in_callee`, for a value the
 * planner takes as data: counted as a read, not a probe. */
ray_t*    ray_env_get_read(int64_t sym_id, bool in_callee);

/* ray_env_resolve, also reporting through `rows` whether the value is a
 * query source column (or its cell) read through a helper's call frame. */
ray_t*    ray_env_resolve_rows(int64_t sym_id, uint8_t* rows);
/* ray_env_resolve_rows for a name compiled code resolves at run time: an
 * `eval` window on the scope stack belongs to a caller and is passed by. */
ray_t*    ray_env_resolve_compiled(int64_t sym_id, uint8_t* rows);
/* ray_env_resolve_compiled's per-thread answers, valid while this thread's
 * frame epoch and the global epoch are those they were cached under; the
 * VM reads them inline before calling it. */
#define RAY_RESOLVE_CACHE_BITS 8
typedef struct { int64_t sym; uint64_t fe, ge; ray_t* val; uint8_t rows; } ray_resolve_cache_t;
extern _Thread_local uint64_t g_frame_epoch;
extern _Atomic uint64_t g_global_epoch;
/* Moves when a writer may change a bound value where it lies (insert,
 * alter and a dotted write once ray_env_target_sole says so; upsert, update
 * and delete of a named table by their own check), which moves no epoch
 * above: what a query kept from an `eval` that read it is stale (#3175). */
extern _Atomic uint64_t g_inplace_epoch;
/* Moves when a `let` binds a name, while g_let_watch is set, to a value
 * other than the one the name held (unbound before included): what a
 * query kept from an `eval` that may read the name is stale (#3175). */
extern _Thread_local uint64_t g_let_epoch;
/* Deepest scope whose bindings can invalidate a kept value. Zero
 * disables tracking, INT32_MAX watches every scope. A grouped count
 * can exclude temporary scopes discarded before eval returns. */
extern _Thread_local int g_let_watch;
/* Moves when a global that held a builtin (or a dictionary that may hold
 * one) is rebound or deleted: a compiled call site that loads the builtin
 * its name held when the body compiled (OP_LOADB) checks the name again. */
extern _Atomic uint64_t g_builtin_epoch;
/* The global `sym_id` names, dotted names walked through the global's
 * dictionaries, scope frames passed by; borrowed, NULL when none. */
ray_t*    ray_env_global_path(int64_t sym_id);
/* ray_env_set_local_rows for a `let` (a times index, a query local): in a
 * scope frame the name is also one the frame hides, so until the frame is
 * popped compiled call sites naming it resolve it on every run (#2038). */
ray_err_t ray_env_let_local_rows(int64_t sym_id, ray_t* val, uint8_t rows);
bool ray_env_query_let(int64_t name);
/* Whether a `let` in a frame still on a stack may bind `sym` (a dotted
 * name by its first segment): false only when none does. */
bool      ray_env_shadowed(int64_t sym);
extern _Thread_local ray_resolve_cache_t g_resolve_cache[1 << RAY_RESOLVE_CACHE_BITS];
static inline uint32_t ray_resolve_cache_slot(int64_t sym_id) {
    return (uint32_t)(((uint64_t)sym_id * UINT64_C(0x9E3779B97F4A7C15)) >> (64 - RAY_RESOLVE_CACHE_BITS));
}
/* ray_env_get for the compiler: an `eval` window on the scope stack belongs
 * to a caller of the body being compiled and is passed by. */
ray_t*    ray_env_get_compiled(int64_t sym_id);
/* Mark the top scope frame as a compiled frame's `eval`/`resolve` window. */
void      ray_env_mark_eval_window(void);
/* A narrow window (#2757): link the window just bound to every slot's
 * name; bind the names such windows left out, before a builtin reaches a
 * binding by a name it is given at run time. */
void      ray_env_window_link(const int64_t* full);
void      ray_env_widen_windows(void);
bool      ray_env_narrow_window_open(void);
ray_t*    ray_env_capture_narrow(ray_t* closure, ray_t** caprows);
ray_err_t ray_env_push_query_scope(void);
void ray_env_pop_scope(void);
/* Run code in isolation from the frames now on the stack: until the
 * matching end it sees only frames pushed after the begin, then the
 * globals.  Pass the end what the begin returned. */
int32_t   ray_env_isolate_begin(void);
void      ray_env_isolate_end(int32_t saved);
int32_t   ray_env_scope_depth(void);
/* True when a query scope frame sits at index >= depth: a nested query has
 * bound its own columns since the frame that was at depth-1 was pushed. */
bool      ray_env_query_scope_above(int32_t depth);
/* The value bound to a name in the frame at depth d itself, borrowed. */
ray_t*    ray_env_frame_value(int32_t d, int64_t sym_id);
/* Whether the frame at depth d itself binds a name to a value that is no
 * query's column: not a capture of a column of the source table, nor one
 * a helper's call frame binds as it is read.  A captured alias or local
 * of the query is bound. */
bool      ray_env_frame_binds_local(int32_t d, int64_t sym_id);
ray_err_t ray_env_set_local(int64_t sym_id, ray_t* val);
ray_t*    ray_env_get_lexical_local(int64_t sym_id);
/* A read of the lazy handle `lazy` a lookup found bound to `sym_id`: forced
 * at that binding, as any read of the name forces it (#1860).  The concrete
 * value, owned; the value's own error, owned; or `lazy` retained when no
 * frame binds that very object. */
ray_t*    ray_env_read_bound(int64_t sym_id, ray_t* lazy);
/* The same for a body an `eval` window's text calls: every window is
 * passed by (see ray_scope_frame_t.eval_window). */
ray_t*    ray_env_get_lexical_local_callee(int64_t sym_id);
/* Borrowed lexical binding for plan inspection, without forcing a lazy value. */
ray_t*    ray_env_peek_lexical_local(int64_t sym_id);
bool      ray_env_has_lexical_local(int64_t sym_id);
bool      ray_env_any_lexical_local(void);
bool      ray_env_frames_bind_any(const int64_t* syms, int n);
int32_t   ray_env_lexical_scope_depth(int64_t sym_id);
ray_err_t ray_env_set_query_local(int64_t sym_id, ray_t* val);
/* One pass binding non-null columns in the current query frame. The
 * temporary key and shadow indexes are allocated only as bindings accrue. */
typedef struct {
    ray_t* storage;
    uint32_t mask;
    int shift;
    bool enabled, lexical;
} ray_query_bind_t;
ray_query_bind_t ray_env_query_bind_begin(void);
ray_err_t ray_env_query_bind_column(ray_query_bind_t* index, int64_t sym, ray_t* val);
void      ray_env_query_bind_end(ray_query_bind_t* index);
ray_t*    ray_env_capture_locals(void);
/* The same, also returning the captures' row flags (RAY_U8, owned, NULL
 * when none is set) and the serial of the innermost query frame (0 if
 * none): the flags are meaningful only under that frame. */
/* A capture flag's bit for a query's column (its row flag is 1 besides):
 * read as row provenance, the flag is taken without it. */
#define RAY_CAP_COLUMN 0x80
ray_t*    ray_env_capture_locals_rows(ray_t** flags, uint32_t* serial, ray_t** body, int64_t nbody);
ray_err_t ray_env_push_capture(ray_t* capture, ray_t* flags, uint32_t serial);
#ifdef DEBUG
/* Test seam: this thread's closure captures and replays, the names each
 * compared to find a repeated one, the tables captures allocated for that,
 * and the growths of any scope frame past its inline slots (#3204). */
typedef struct {
    uint64_t captures, capture_probes, index_allocs;
    uint64_t private_visits;   /* literal nodes examined for aggregate-local captures */
    uint64_t replays, replay_probes, frame_grows;
} ray_env_closure_stats_t;
extern _Thread_local ray_env_closure_stats_t ray_env_closure_stats_for_test;
#endif
/* Serial of the innermost query frame, 0 outside queries. */
uint32_t  ray_env_query_serial(void);

/* Compiled-lambda local materialization (OP_SCOPE_BEGIN / OP_SCOPE_END).
 * bind: push a fresh frame and bind syms[i] -> slots[i] (NULL slots —
 * let-locals whose initializer hasn't run yet — are skipped) plus
 * `self` -> self_obj, so a dynamic tree-walk eval inside bytecode
 * resolves the same names the tree-walk fallback would. Negative syms
 * are private compiler slots: skip them in bind/sync without compacting
 * the slot-indexed symbol array.
 * sync: write the frame's (possibly let-updated) values back into the
 * slots, then pop the frame; NULL, or the error (owned) when the names a
 * window bound could not be kept (out of memory, the scope depth). */
ray_err_t ray_env_scope_bind(const int64_t* syms, int32_t n, ray_t** slots,
                             uint8_t* rows, ray_t* self_obj);
ray_t*    ray_env_scope_sync(const int64_t* syms, int32_t n, ray_t** slots);
/* Pop the scope frames of the compiled frame at `slots` that a `return`
 * run by the tree walker ends, down to `base`, keeping its callers' spill
 * frames. */
void      ray_env_unwind_return(ray_t** slots, int32_t base);

/* In a window's syms: the private slot of each open scope that holds the
 * frame a `let` in a window binds into when no slot of the scope can hold
 * the binding (#2081), RAY_WINDOW_SPILL for a `do`'s, RAY_WINDOW_SPILL_FN
 * for the compiled function's.  The sync moves into the innermost one's,
 * the last so marked, a name with no slot, and, when that is a `do`'s, a
 * name whose slots are all outside the `do`: the binding is the `do`'s
 * and the outer slot keeps its value.  Code after the window reads the
 * name there (OP_LOADENVC, ray_env_spill_get), a later window's bind
 * leaves it to that frame, and a closure made in a window captures it;
 * ray_env_spill_end pops the frame when the scope ends. */
#define RAY_WINDOW_SPILL    INT64_MIN
#define RAY_WINDOW_SPILL_FN (INT64_MIN + 1)
#define RAY_WINDOW_IS_SPILL(s) ((s) <= RAY_WINDOW_SPILL_FN)
/* The last of a window's syms when it holds a `do`'s spill slot, past
 * the slots, naming the outermost such slot p: its bind then looks for
 * those `do`s' spill frames, out of line, from p on, and a window with
 * none pays nothing for it. */
#define RAY_WINDOW_DO_TAG(p) (INT64_MIN + 3 + (int64_t)(p))
void      ray_env_spill_end(ray_t** slot);
/* The binding of `name` in the spill frame a spill slot records (`rec`):
 * 1 with *out (retained, a lazy one forced) and *rows; 0 when the frame
 * is gone or binds no such name; -1 with *out an owned error. */
int       ray_env_spill_get(ray_t* rec, int64_t name, ray_t** out, uint8_t* rows);

#endif /* RAY_ENV_H */
