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
#ifndef RAY_RUNTIME_H
#define RAY_RUNTIME_H

#include <rayforce.h>

/* ===== Scope Frame ===== */

#define RAY_SCOPE_CAP  64
#define RAY_FRAME_CAP  64
#define RAY_FRAME_SHADOWS 4   /* names a frame's `let`s hide, kept inline (#2038) */
#define RAY_SCOPE_LEXICAL 0
#define RAY_SCOPE_QUERY   1
#define RAY_SCOPE_CALL    2  /* interpreted named call: stop at globals */

/* One lexical or synthetic query scope frame.  keys/vals start out pointing
 * at the inline arrays and move to heap blocks if the frame grows past
 * RAY_FRAME_CAP (see env.c).  Self-referential, so a frame must not be
 * relocated while live. */
typedef struct {
    int64_t  keys_inline[RAY_FRAME_CAP];
    ray_t*   vals_inline[RAY_FRAME_CAP];
    uint8_t  rows_inline[RAY_FRAME_CAP];
    int64_t* keys;     /* -> keys_inline, or heap once grown */
    ray_t**  vals;     /* -> vals_inline, or heap once grown */
    /* Row provenance of each binding while a query runs: 1 derived from
     * the query's rows (a column, its cell or its group slice, a value
     * computed from one), 0 not, 2 unknown. */
    uint8_t* rows;
    int32_t  cap;
    int32_t  count;
    uint8_t  kind;
    /* A lambda call's frame: a closure made inside the body captures the
     * bindings down to here and no further.  A caller's locals are not
     * the body's, whether the body runs compiled or interpreted. */
    uint8_t  lexical;
    /* A compiled frame's window around `eval` or `resolve`: it binds the
     * frame's locals for the text being evaluated, and for nothing that
     * text calls.  A lookup made by compiled code, or from inside a lambda
     * called under the window, passes it by. */
    uint8_t  eval_window;
    /* A dynamic-eval window mirrors these bytecode locals. The slots remain
     * owning refs; named mutation may discount only the matching mirror. */
    ray_t** slot_values;
    const int64_t* slot_names;
    uint8_t* slot_rows;
    int32_t slot_count;
    /* A narrow window's whole set of names (slot i <-> slot_full[i]), the
     * slots slot_names leaves out (-1) still unbound: bound when a builtin
     * that reaches a name given at run time runs (ray_env_widen_windows,
     * #2757).  NULL once bound, and for any other frame. */
    const int64_t* slot_full;
    /* RAY_SCOPE_CALL only: the call was made by name, so the body's text
     * was written outside the query and its literal symbols are literals. */
    uint8_t  named;
    /* RAY_SCOPE_CALL only: a column's cell bound here carries the marks
     * of a per-row cell, which go when the frame does (#2043). */
    uint8_t  cells_marked;
    /* RAY_SCOPE_CALL only: the query's source table (borrowed, may be
     * NULL).  Lookups that reach this frame still see its columns before
     * falling to the globals, as a helper body compiled in a query does;
     * the query's aliases and locals below the frame stay hidden. */
    ray_t*   table;
    /* RAY_SCOPE_CALL only: bindings at this index and above are source
     * columns bound on demand; earlier ones are a closure's captured
     * values or the call's parameters. */
    int32_t  table_from;
    /* RAY_SCOPE_QUERY only: a serial unique to this frame instance.  A
     * closure made while it was the innermost query records it with its
     * captures' row flags; those flags apply only while a frame with this
     * serial is the innermost query again. */
    uint32_t serial;
    /* The names a `let` bound in this frame, dotted ones by their first
     * segment, each counted once in the process-wide count compiled call
     * sites consult (ray_env_shadowed) until the frame is popped. */
    int64_t  shadows_inline[RAY_FRAME_SHADOWS];
    int64_t* shadows;  /* -> shadows_inline, or heap once grown */
    int32_t  n_shadows;
    int32_t  shadows_cap;
    /* Bit i: keys[i] is among the names above, so a `let` run again on it
     * has nothing to record.  Cleared when a key is removed (the keys
     * shift); a name recorded twice is harmless, as each count is undone
     * at the pop. */
    uint64_t noted;
    /* Query frame only: bits for user let bindings rather than
     * column setup. Beyond 64, use the extra bytes after heap rows. */
    uint64_t query_user_lets;
    /* Bit i: keys[i] is a closure's capture of a query's column, its cell
     * or its group's rows (a capture flag's RAY_CAP_COLUMN), which a
     * builtin of its name wins over in head position (#2072). */
    uint64_t colcap;
    /* Bit i: keys[i] is a compiled closure's capture of a query's column
     * that its window binds (ray_env_scope_bind): that column, never a
     * caller's local hiding a column of its name from a query nested in
     * the closure's body (#3164). */
    uint64_t wincap;
    /* A compiled scope's spill frame only (#2081), the one lexical frame
     * with a serial (its spill id), and unset on any other: the slots of
     * the bytecode frame whose windows spill into it.  A `return` the tree
     * walker runs in a compiled callee pops the callee's frames, not those
     * of a caller (ray_env_unwind_return). */
    ray_t**  spill_owner;
    /* The names bound in this frame and in every frame under it, one bit
     * each (the id's low six bits): a push starts from the frame under it,
     * a binding adds its name.  Every bit from a helper's call frame with
     * a table on, since it binds a source column on its first read.  Never
     * cleared before the pop, so it may hold more: a clear bit says no
     * frame binds the name (ray_env_get_query_head). */
    uint64_t names;
} ray_scope_frame_t;

/* ===== Per-thread VM =====
 *
 * THE per-thread state object — one per thread, stable for the thread's
 * lifetime, published through `__VM`.  Process-wide state lives on
 * ray_runtime_t; everything thread-scoped lives here.  Bytecode
 * execution state is NOT here: the interpreter allocates a private
 * ray_exec_t (lang/eval.h) per invocation and never touches __VM.
 *
 * Always initialize through ray_vm_init() — plain memset(0) leaves
 * ipc_handle at 0, which is a VALID connection handle; the sentinel
 * for "no dispatch on this stack" is -1. */
typedef struct {
    /* ── hot: touched on every eval step / scope lookup.  Keep this
     * block within the first 32 bytes — ray_sys_alloc data starts at
     * page+32, so offsets 0..31 share one cache line. */
    int32_t          eval_depth;
    /* Bumped when a conditional tests a vector condition derived from the
     * active query's rows: the expression needed row-by-row evaluation. */
    int32_t          rows_cond;
    int32_t          scope_depth;
    bool             restricted; /* -U connection on this stack */
    /* scope_depth when the restricted request began: frames at or below
     * it belong to the code it was dispatched from, not to the request */
    int32_t          restricted_base;
    int32_t          id;
    ray_t           *nfo;        /* source-info of the eval in progress (borrowed) */
    void            *heap;
    /* The lowest scope frame lookups and bindings reach.  Frames below it
     * belong to the caller of a lambda run in isolation (a trusted lambda
     * under -U, see ray_env_isolate_begin) and are invisible to it.  Read
     * by the scope walks only, so it stays out of the hot block above. */
    int32_t          scope_base;
    /* ── warm: per-dispatch context (core/ipc.c saves/restores) */
    int64_t          ipc_handle; /* connection handle of the hook/eval on this stack; -1 = none */
    uint64_t         ipc_serial; /* that connection's serial: the handle may be another's by now */
    void            *ipc_poll;   /* opaque ray_poll_t* that dispatched it; NULL = none */
    /* `access` errors made while restricted, in the request being served
     * (#1962): ray_eval_restrict_enter zeroes it per request and _leave
     * restores the enclosing one's; ipc.c logs it, ray_eval_refused reads
     * it.  Counted where the error is made, so a refusal a `try`
     * catches is counted like one that escapes. */
    int64_t          refused;
    /* ── projection-pushdown hint (query eval): a consuming select publishes the
     * column syms it references before evaluating its `from:`; the first nested
     * `select {by:}` distinct consumes them and drops the rest.  Consume-once;
     * NULL/0/false defaults (memset) mean inactive. */
    const int64_t   *proj_keep;
    int              proj_keep_n;
    int32_t          proj_depth;  /* eval_depth at publish; consumed only at +1 */
    /* Compiled bodies running on this stack, each a vm_exec_rows frame on the
     * C stack (a builtin that calls a lambda back re-enters it): capped at
     * RAY_VM_REENTRY_MAX, a backstop to the stack reserve where the
     * platform gives no bound (ulimit -s unlimited). */
    int32_t          vm_reentry;
    /* The ray_exec_t of the outermost compiled call on this stack, and
     * whether a call is running in it; a call nested through a builtin
     * takes a heap block while it is.  A runtime's VM sys-allocates it on
     * first use and frees it with the VM; a VM bound for one pmap task or
     * one hook dispatch takes it from the thread's heap. */
    void            *exec_area;
    bool             exec_busy;
    bool             proj_active;
    bool             lib_clean;
    ray_t           *proj_dict;   /* the publisher's query dict (borrowed): a join
                                   * judges its clauses against the joined columns */
    ray_t           *proj_query;  /* the publisher's query dict (borrowed), for any
                                   * from:: an inner select reads how its outputs are
                                   * used (select_text_projection_ok) */
    /* ── filter-compaction keep-set: a select about to execute its WHERE-filter
     * DAG publishes the column syms its (provably keys-only distinct) downstream
     * will read, so the top-level filter finalization (ray_execute_inner) gathers
     * only those columns instead of the whole table.  Scoped to one ray_execute
     * call via save/restore; consumed only at the publishing eval_depth.
     * NULL/0 (memset) = carry all columns (unchanged behaviour). */
    const int64_t   *filt_keep;
    int              filt_keep_n;
    int32_t          filt_depth;  /* eval_depth at publish; consumed only at == */
    /* ── group-by DA-eligibility hint: exec_group publishes each group key's
     * KNOWN cardinality (dict n_distinct today; extensible to other key types
     * with a cheaply-known TIGHT slot-span bound) so exec_group_v2's direct-
     * array check can reject an infeasible composite without a min/max prescan.
     * Consume-once per group; cleared at exec_group entry. memset-zero = none. */
    int64_t          grp_card_sym[8];
    int64_t          grp_card_val[8];
    uint8_t          grp_card_n;
    /* ── cold: error paths only */
    ray_t           *trace;      /* error trace list (owned) */
    ray_t           *raise_val;  /* pending (raise x) value (owned) */
    ray_t           *return_val; /* pending (return x) value (owned) */
    int32_t          lambda_depth; /* lambda bodies running on this thread
                                    * (tree-walked calls and VM runs); a
                                    * `return` outside any is its value */
    /* ── big: lexical scope stack, own cache lines */
    ray_scope_frame_t scope_stack[RAY_SCOPE_CAP];
} ray_vm_t;

/* Zero the VM and set the non-zero defaults (ipc_handle = -1). */
void ray_vm_init(ray_vm_t* vm, int32_t id);

/* ===== Runtime ===== */

typedef struct ray_runtime_s {
    ray_vm_t       **vms;
    int32_t          n_vms;
    int64_t          total_ram;    /* total physical RAM, bytes */
    int64_t          ram_limit;    /* min(total_ram, cgroup limit) — default anon watermark */
    char             mem_cg[512];  /* limiting cgroup's directory; "" = the machine */
    void            *poll;         /* opaque ray_poll_t* — see ray_runtime_(set|get)_poll */
    void            *sys_args;     /* opaque ray_t* dict — see ray_runtime_(set|get)_sys_args */
} ray_runtime_t;

/* Global runtime + per-thread VM */
extern ray_runtime_t *__RUNTIME;
extern _Thread_local ray_vm_t *__VM;

/* Lifecycle */
ray_runtime_t* ray_runtime_create(int argc, char** argv);
void           ray_runtime_destroy(ray_runtime_t* rt);

/* Flush the statistics of the cgroup that limits the process
 * (ray_os_cgroup_stat_flush); nothing outside a limiting cgroup. */
void ray_sys_mem_flush(void);

/* Main event-loop accessors.  The host (main.c) registers the poll it
 * created; runtime-level builtins read it back through these to avoid
 * pulling poll.h into runtime.h. */
void  ray_runtime_set_poll(void* poll);
void* ray_runtime_get_poll(void);

/* Application arguments.  The host (main.c) builds a dict from argv via
 * ray_build_sys_args and registers it here; the `.sys.args` builtin reads
 * it back.  set takes ownership (released in ray_runtime_destroy). */
void   ray_runtime_set_sys_args(void* dict);
void*  ray_runtime_get_sys_args(void);
ray_t* ray_build_sys_args(int argc, char** argv);

/* The full build version string, as (.sys.build) reports it and
 * `rayforce --version` prints it (packaged suffix included). */
const char* ray_build_version(void);

/* Persistent-consumer lifecycle: load the sym table from `sym_path` (if
 * present) before builtins register, so user-interned IDs keep the same
 * slots across process restarts.  The _err variant surfaces the load
 * result via `out_sym_err` (RAY_OK / RAY_ERR_CORRUPT / I/O errors) so
 * callers can decide recovery policy; the plain variant discards it. */
ray_runtime_t* ray_runtime_create_with_sym(const char* sym_path);
ray_runtime_t* ray_runtime_create_with_sym_err(const char* sym_path,
                                               ray_err_t* out_sym_err);

/* Error API — allocates ray_t with type=RAY_ERROR holding its own message */
ray_t* ray_error(const char* code, const char* fmt, ...);
/* Read error code from a RAY_ERROR object (returns pointer to sdata) */
const char* ray_err_code(ray_t* err);
/* ray_error_free() is published in include/rayforce.h */

/* ray_error_msg / ray_error_clear: public, include/rayforce.h */

/* The thread's last-error state (ray_error_msg, ray_error_usage): saved
 * before an evaluation whose error the caller may drop, and restored when
 * it does, so the dropped error leaves no trace in it. */
typedef struct { char msg[256]; const char* usage; } ray_error_state_t;
void ray_error_state_save(ray_error_state_t* s);
void ray_error_state_restore(const ray_error_state_t* s);

#endif /* RAY_RUNTIME_H */
