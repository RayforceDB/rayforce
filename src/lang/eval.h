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

#ifndef RAY_EVAL_H
#define RAY_EVAL_H

#include <rayforce.h>
#include <stdio.h>
#include "lang/nfo.h"

/* ===== Function Attribute Flags (stored in attrs byte) ===== */

#define RAY_FN_NONE          0x00
#define RAY_FN_LEFT_ATOMIC   0x01  /* auto-map left arg over vectors */
#define RAY_FN_RIGHT_ATOMIC  0x02  /* auto-map right arg over vectors */
#define RAY_FN_ATOMIC        0x04  /* auto-map all args over vectors */
#define RAY_FN_AGGR          0x08  /* aggregation function */
#define RAY_FN_SPECIAL_FORM  0x10  /* receives unevaluated args */
#define RAY_FN_RESTRICTED    0x20  /* forbidden during -U restricted IPC evals */
/* A builtin (never a lambda: there the bit is RAY_FN_COMPILED) that is
 * element-wise in a query: called inside a query with an argument that is
 * a column's rows, it is applied once per row, on every route, as the
 * per-row projection applies it.  Outside a query it takes its arguments
 * whole.  The text renderers format, repr and .json.format (#1594). */
#define RAY_FN_ROWWISE       0x40
#define RAY_FN_LAZY_AWARE    0x80  /* fn extends or starts lazy chains;
                                      dispatcher must NOT materialise its
                                      args. Without this flag, dispatcher
                                      forces concrete args. */

/* AST name flag (distinguishes symbol literal from variable reference) */
#define ATTR_QUOTED  0x20  /* -RAY_SYM atom with this flag SET = quoted/literal symbol;
                              CLEAR (default) = name reference, resolved at eval. */

/* Head of the list the parser makes from the [name count] binding of an
 * indexed `times`: (RAY_TIMES_BIND name count).  The space keeps any
 * source token from spelling it. */
#define RAY_TIMES_BIND "times bind"

/* Internal eval flag for RAY_LIST values carried as nested IPC arguments.
 * The evaluator still runs callable lists normally; this only makes a
 * non-callable list head fall back to returning the list as data. */
#define RAY_EVAL_LITERAL_FALLBACK 0x04

/* Function type signatures */
typedef ray_t* (*ray_unary_fn)(ray_t*);
typedef ray_t* (*ray_binary_fn)(ray_t*, ray_t*);
typedef ray_t* (*ray_vary_fn)(ray_t**, int64_t);

/* DAG opcode stored in aux[0..1] for binary builtins with DAG-exec paths.
 * Eliminates dispatch table lookups in atomic_map_binary — just read the opcode. */
#define RAY_FN_OPCODE(fn)        (*(uint16_t*)(fn)->aux)
#define RAY_FN_SET_OPCODE(fn,op) (*(uint16_t*)(fn)->aux = (uint16_t)(op))

/* ===== VM Bytecode Opcodes ===== */

enum {
    OP_RET = 0,       /* return top of stack */
    OP_JMP,           /* unconditional jump (2-byte signed offset) */
    OP_JMPF,          /* jump if false (2-byte signed offset) */
    OP_LOADCONST,     /* push constant pool[operand] (1-byte index) */
    OP_LOADENV,       /* push local variable (1-byte slot index) */
    OP_STOREENV,      /* pop and store into local (1-byte slot index) */
    OP_POP,           /* discard top of stack */
    OP_RESOLVE,       /* resolve global name: constant pool[operand] is sym_id */
    OP_CALL1,         /* call unary: pop fn + 1 arg, push result */
    OP_CALL2,         /* call binary: pop fn + 2 args, push result */
    OP_CALLN,         /* call variadic: operand = argc, pop fn + N args */
    OP_CALLF,         /* call compiled lambda: push frame, jump to callee */
    OP_CALLS,         /* tail call: reuse frame */
    OP_CALLD,         /* dynamic dispatch: fallback to ray_eval() */
    OP_DUP,           /* duplicate top of stack */
    OP_LOADCONST_W,   /* push constant pool[operand] (2-byte index) */
    OP_RESOLVE_W,     /* resolve global name: 2-byte constant pool index */
    OP_TRAP,          /* push trap frame, 2-byte handler offset */
    OP_TRAP_END,      /* pop trap frame (success path) */
    OP_STOREGLOBAL,   /* bind global: cpool[operand] is sym_id; value stays on stack (1-byte index) */
    OP_STOREGLOBAL_W, /* bind global: 2-byte constant pool index */
    OP_SCOPE_BEGIN,   /* pop sym-id vec; push scope frame binding the live
                       * locals (+ self) so a following OP_CALLD's tree-walk
                       * eval can resolve them */
    OP_SCOPE_END,     /* pop sym-id vec; sync frame values back into the
                       * local slots, pop the frame (leaves the CALLD result
                       * on the stack) */
    OP_TRYH,          /* try-handler dispatch: pop err_val + handler; if
                       * handler is callable, call it with err_val, else
                       * push handler as a fallback value */
    OP_FORCE,         /* materialize TOS if it is a lazy handle (so a
                       * let-bound local holds a concrete, reusable value) */
    OP_BINDCAPS,      /* bind the closure's captures to local slots:
                       * cpool[operand] is an I64 vector of (name, slot)
                       * pairs; each name is looked up in the closure dict
                       * and its value stored into the slot (a name the dict
                       * lacks leaves the slot empty).  The prologue of every
                       * compiled closure */
    OP_LOADSELF,      /* push the running lambda (bare `self` as a value) */
    OP_MKCLOSURE,     /* pop slots (I64), names (SYM), template (LAMBDA):
                       * push a closure sharing the template's bytecode,
                       * capturing the current frame's named slots.  The
                       * template may be a LIST [template, every name,
                       * every slot, heads, the template binding every
                       * name, made on first use]: when a head holds eval or
                       * resolve, every local is captured (#2785; heads
                       * as RAY_CLO_HEAD_* describes) */
    OP_LOADENVG,      /* push local slot (1 byte) or, when the slot is still
                       * empty (a `let` that has not run), the global named
                       * by cpool[2-byte index], as the tree walker would */
    OP_SCOPE_EVAL,    /* OP_SCOPE_BEGIN for the windows compiled code opens
                       * around text it hands to the tree walker (eval, a
                       * dynamic special form, a fn literal): the frame
                       * binds the locals for that text only, not for what
                       * it calls, and ends its scope */
    OP_CALL1R,        /* OP_CALL1 / OP_CALL2 / OP_CALLN, each with an argc   */
    OP_CALL2R,        /* operand, for a builtin a closure body resolves when */
    OP_CALLNR,        /* it runs: the fast call while the name holds a builtin
                       * of that kind, OP_CALLF's general call otherwise */
    OP_PATHGET,       /* pop a head value; push the dotted name cpool[2-byte
                       * index] read below it, by the walk the tree walker
                       * applies past a dotted name's head (ray_env_path_get);
                       * a name error when it is undefined */
    OP_TRAPV,         /* OP_TRAP for a handler that is a plain value: the
                       * trap pushes no error value, which it never reads */
    OP_JMPFV,         /* OP_JMPF for an `if` condition (two 2-byte signed
                       * offsets: false, vector).  A boolean vector stays on
                       * the stack and jumps by the second offset (the form
                       * chooses per row); any other value is popped and
                       * tested as OP_JMPF does */
    OP_IFTREE,        /* operands: 2-byte site index k, 1-byte start, 2-byte
                       * signed jump.  The last constant of the lambda is a
                       * list whose entries 2k and 2k+1 are the `if` form's
                       * AST and the I64 vector of locals to bind; `start` is
                       * the element of the AST where the chain (condition
                       * included) begins.  Pop the evaluated condition (a
                       * boolean vector), run the tree walker's `if` on it
                       * and the rest of the chain with the locals bound as
                       * an OP_SCOPE_EVAL window does, push the result and
                       * jump past the chain */
    OP_RESOLVEH,      /* OP_RESOLVE_W for the head of a call: a name bound
                       * nowhere may name a query-only builtin
                       * (ray_env_query_only_head), which only a call
                       * head reaches */
    OP_LOADB,         /* push the builtin a call head's name held when the
                       * body compiled: cpool[1-byte index] is an I64 vector
                       * {stamp, builtin, name}.  While the stamp is
                       * g_builtin_epoch the builtin is pushed; otherwise the
                       * name's global is read again: the same builtin
                       * restamps the site, anything else is pushed in its
                       * place, resolved as OP_RESOLVEH resolves.  OP_CALL1,
                       * OP_CALL2 and OP_CALLN check the head's kind and
                       * take OP_CALLF's general call for any other value */
    OP_LOADB_W,       /* OP_LOADB with a 2-byte constant pool index */
    OP_SYMHEAD,       /* after a call head that is not a name (#2026):
                       * operands 2-byte constant index of the call's AST,
                       * 2-byte constant index of the I64 vector of locals
                       * to bind, 2-byte signed jump.  Any head but a symbol
                       * stays and the call goes on.  A symbol is popped and
                       * the call, with the symbol as a literal head and its
                       * arguments as written, runs on the tree walker with
                       * the locals bound as an OP_SCOPE_EVAL window does;
                       * the result is pushed and the code jumps past the
                       * compiled arguments and call */
    OP_CLEARENV,      /* a scoped `do`'s slots (#2060): operands first slot,
                       * count (1 byte each, 1 to 255); each is released and
                       * emptied.  With count 0 the slot is a scope's spill
                       * slot: its frame is popped and the slot emptied
                       * (#2081) */
    OP_LOADENVC,      /* a name with more than one visible slot, a nested
                       * `do`'s `let` hiding an outer one (#2060), or with
                       * a slot outside a `do` whose window may bind it
                       * (#2081): operand 2-byte constant index of an I64
                       * vector, the name then its slots, innermost first,
                       * and as 256 + its slot each such `do`'s spill
                       * slot, whose frame may bind the name.  Pushes the first
                       * bound slot, else resolves as OP_LOADENVG does; with
                       * the name given as -1 - name (a closure's capture),
                       * else pushes NULL for an OP_STOREENV */
    OP_PATHGETB,      /* a dotted name a segment of which, past the first,
                       * names a local (#2559): operand 2-byte constant
                       * index of an I64 vector {name, head, segment...}.
                       * Pops one value per segment listed, the last on
                       * top, each the first bound slot of that segment's
                       * name or NULL (compile_shadowed_load's capture
                       * form), and below them, when head is 1, the head
                       * loaded as the name alone loads; when head is 0 the
                       * name resolves as OP_RESOLVE resolves it.  Each
                       * bound value is its segment's binding in the walk
                       * (ray_env_path_get_bound); pushes the value, or a
                       * name error when it is undefined */
    OP__COUNT
};
/* The most segments one OP_PATHGETB binds; a name with more takes a window. */
enum { PATHGETB_MAX = 16 };


/* ===== Compiled Lambda Layout =====
 *
 * A RAY_LAMBDA object with attrs & RAY_FN_COMPILED stores compiled
 * bytecode in its data area:
 *
 *   data[0] = ray_t* params_list   (same as interpreted)
 *   data[1] = ray_t* body          (parsed body, same as interpreted)
 *   data[2] = ray_t* bytecode      (RAY_U8 vector of opcodes)
 *   data[3] = ray_t* constants     (RAY_LIST of constant pool entries)
 *              Uncompiled query text owns its optional callback copy here.
 *   data[4] = int32_t n_locals    (number of local slots needed)
 *   data[5] = ray_t* nfo          (source location info, NULL if absent)
 *   data[6] = ray_t* dbg          (debug metadata, NULL if absent)
 *   data[7] = ray_t* closure      (captured lexical locals, NULL if empty)
 *   data[8] = ray_t* caprows      (RAY_U8 row flag per capture, or NULL)
 *   data[9] = uint32_t capq       (serial of the query frame the closure was
 *                                  made under, 0 if none; never serialized)
 *   data[10] = uint64_t trusted   (0, or the identity .sys.trust gave the
 *                                  lambda: a restricted caller may run the
 *                                  body unrestricted.  Bit 0 says it was
 *                                  trusted by name.  Kept only through a
 *                                  journal snapshot, never given to a
 *                                  closure; see ray_eval_lambda_trust)
 */
#define LAMBDA_SLOTS 11

/* The slots that hold no reference, and the last one that does.  The free
 * walk in mem/heap.c drops slots 0 .. LAMBDA_SLOT_CAPROWS but n_locals. */
#define LAMBDA_SLOT_NLOCALS   4
#define LAMBDA_SLOT_CAPROWS   8
#define LAMBDA_SLOT_CAPQ      9
#define LAMBDA_SLOT_TRUSTED   10

#define RAY_FN_COMPILED  0x40   /* lambda has been compiled to bytecode */
/* A closure that keeps every local it could see where it was made, not only
 * those its body names: a name its body calls held eval or resolve then
 * (#2785).  Its compiled body binds every capture, as a body that calls
 * eval by its own name does. */
#define RAY_FN_CAPALL    0x01
/* A lambda created inside an export-based library file: unshadowed free
 * names resolve to registered builtins before globals, without materializing
 * builtins into closure captures. */
#define RAY_FN_LIB_CLEAN 0x02

#define LAMBDA_PARAMS(lam)    (((ray_t**)ray_data(lam))[0])
#define LAMBDA_BODY(lam)      (((ray_t**)ray_data(lam))[1])   /* not-a-table */
#define LAMBDA_BC(lam)        (((ray_t**)ray_data(lam))[2])
#define LAMBDA_CONSTS(lam)    (((ray_t**)ray_data(lam))[3])
#define LAMBDA_NLOCALS(lam)   (*((int32_t*)&((ray_t**)ray_data(lam))[LAMBDA_SLOT_NLOCALS]))
#define LAMBDA_NFO(lam)       (((ray_t**)ray_data(lam))[5])
#define LAMBDA_DBG(lam)       (((ray_t**)ray_data(lam))[6])
#define LAMBDA_CLOSURE(lam)   (((ray_t**)ray_data(lam))[7])
#define LAMBDA_CAPROWS(lam)   (((ray_t**)ray_data(lam))[LAMBDA_SLOT_CAPROWS])
#define LAMBDA_CAPQ(lam)      (*((uint32_t*)&((ray_t**)ray_data(lam))[LAMBDA_SLOT_CAPQ]))
/* The other half of the capq slot: call_lambda's cached answer to whether
 * the body names only its parameters and first-order builtins (#1762), with
 * the global epoch it holds for; 0 when not known.  Never serialized. */
#define LAMBDA_QPLAIN(lam)    (*((uint32_t*)&((ray_t**)ray_data(lam))[LAMBDA_SLOT_CAPQ] + 1))
/* The other half of the n_locals slot: the tag of the query table the body's
 * names were last checked against for LAMBDA_QPLAIN, and the answer; 0 when
 * not known.  Never serialized. */
#define LAMBDA_QTBL(lam)      (*((uint32_t*)&((ray_t**)ray_data(lam))[LAMBDA_SLOT_NLOCALS] + 1))
#define LAMBDA_TRUSTED(lam)   (*((uint64_t*)&((ray_t**)ray_data(lam))[LAMBDA_SLOT_TRUSTED]))

/* Set once the process has made a closure (a lambda with LAMBDA_CLOSURE) or
 * a function whose text may make one, and never cleared: until then a query
 * looks for no call of one (#2202). */
extern int32_t g_closures_made;
static inline bool ray_closures_made(void) { return __atomic_load_n(&g_closures_made, __ATOMIC_RELAXED) != 0; }
static inline void ray_closure_note(void) {
    if (!ray_closures_made()) __atomic_store_n(&g_closures_made, 1, __ATOMIC_RELAXED);
}
/* Notes one when `e`, a function's text, writes a lambda or calls eval. */
void ray_closure_note_text(ray_t* e);

#define LAMBDA_IS_COMPILED(lam) ((lam)->attrs & RAY_FN_COMPILED)

/* ===== Bytecode execution state =====
 *
 * Per-invocation interpreter state, allocated by the executor for each
 * compiled-lambda call and freed on return.  This is NOT the per-thread
 * VM — that is ray_vm_t in core/runtime.h, which stays stable for the
 * thread's lifetime while any number of ray_exec_t frames come and go. */

#define VM_STACK_SIZE 1024

typedef struct {
    ray_t   *fn;     /* lambda being executed */
    int32_t fp;     /* frame pointer */
    int32_t ip;     /* instruction pointer */
} vm_ctx_t;

typedef struct {
    int32_t  rp;        /* return stack depth at trap point */
    int32_t  sp;        /* stack depth at trap point */
    int32_t  handler_ip;/* IP of handler code */
    ray_t    *fn;        /* function containing handler code */
    int32_t  fp;        /* frame pointer at trap point */
    int32_t  n_locals;  /* n_locals at trap point */
    int32_t  scope_depth; /* env scope depth at trap point — an error inside
                           * an OP_SCOPE_BEGIN..END window must unwind the
                           * materialized frame(s) before the handler runs */
    bool     value;     /* armed by OP_TRAPV: push no error value */
    uint64_t row_reads; /* ray_env_row_reads and the global epoch at the
                         * trap point, 32 low bits each (vm_trap_mark):
                         * what a failed body read (#3164) */
} vm_trap_t;

#define VM_TRAP_SIZE 16

typedef struct {
    int32_t  sp;                    /* stack pointer */
    int32_t  fp;                    /* frame pointer */
    int32_t  rp;                    /* return stack pointer */
    ray_t    *fn;                    /* current lambda */
    int32_t  tp;                    /* trap stack pointer */
    ray_t    *ps[VM_STACK_SIZE];     /* program stack */
    uint8_t  rows[VM_STACK_SIZE];    /* ps[i] is derived from query rows */
    vm_ctx_t rs[VM_STACK_SIZE];     /* return stack */
    vm_trap_t ts[VM_TRAP_SIZE];     /* trap frames */
} ray_exec_t;

/* ===== Public API ===== */

/* Initialize the Rayfall runtime: symbols, environment, builtins. */
ray_err_t ray_lang_init(void);
void     ray_lang_destroy(void);

/* Evaluate a parsed ray_t object tree. */
ray_t* ray_eval(ray_t* obj);

/* Parse + eval convenience. */
ray_t* ray_eval_str(const char* source);
/* As ray_eval_str, and *source_out (when given) is a reference to the
 * source object made for `source` (its nfo's text), owned by the caller,
 * or NULL: the object every frame recorded from this text holds, so a
 * caller can tell those frames by identity (ray_error_reply_trace). */
ray_t* ray_eval_str_source(const char* source, ray_t** source_out);

/* Compile a lambda's body to bytecode. Called lazily on first invocation. */
void ray_compile(ray_t* lambda);
bool ray_compile_special_name(int64_t id);
/* Iterator setup only. True when a private compiled copy is ready. */
enum { QUERY_CALLBACK_MIN_CALLS = 8 };
bool ray_prepare_query_callback(ray_t* lambda, int64_t calls);
/* ray_compile for a lambda with nothing captured, also handing back the
 * bindings its code depends on (see compile.c). */
bool ray_compile_definition(ray_t* lambda, ray_t** deps);
/* The most bytes a literal's text may hold for the template table to keep
 * it (eval.c), and where the compiler's weight count may stop. */
#define RAY_CLOSURE_TMPL_MAX_BYTES ((int64_t)64 * 1024)
/* The capture names a closure's body can reach (its dict keys the body
 * mentions; all of them under eval/resolve), as a SYM vector or NULL. */
ray_t* ray_closure_capture_names(ray_t* lambda);
ray_t* ray_closure_mentioned_syms(ray_t* body, bool* dynamic, int64_t* weight);
ray_t* ray_closure_mentioned_heads(ray_t* body, bool* dynamic, int64_t* weight, ray_t** heads);
/* A closure's call heads (#2785) are kept as I64 tables [g_builtin_epoch,
 * count, (slot or -1, name, flags)...]: flags mark a dotted name, and a
 * plain name whose global was a builtin other than eval or resolve
 * (ray_closure_head_stable) when the table was made, which need not be
 * looked at again while the epoch stands; count is how many heads are not
 * so marked alone. */
#define RAY_CLO_HEAD_DOTTED 1
#define RAY_CLO_HEAD_STABLE 2
bool   ray_closure_head_stable(int64_t sym);
ray_t* ray_closure_names_from(ray_t* closure, ray_t* mentioned, bool dynamic);
/* The closure dict shape the compiled capture binding assumes: NULL, or SYM
 * keys with a LIST of values of the same length. */
bool   ray_closure_shape_ok(ray_t* closure);
/* Compile `lambda` with `capnames` bound as locals ahead of the body; false
 * when the body cannot be compiled. */
bool   ray_compile_with_captures(ray_t* lambda, ray_t* capnames, bool closure_body);

/* Reset compiler cached state (call from ray_lang_destroy). */
void ray_compile_reset(void);

/* Look up the source span for a bytecode IP from a lambda's debug vector.
 * Returns a span with id==0 if not found. */
ray_span_t ray_bc_dbg_get(ray_t* dbg, int32_t ip);
/* The name a call's head was, for the call opcode at ip, or 0 (#2012). */
int64_t ray_bc_head_name(ray_t* bc, int32_t ip);
/* What a call head's name was to the compiled body (ray_bc_head): bound
 * nowhere in it, a parameter or a `let`, or a closure's capture. */
#define RAY_BC_HEAD_NAME    0
#define RAY_BC_HEAD_LOCAL   1
#define RAY_BC_HEAD_CAPTURE 2
int64_t ray_bc_head(ray_t* bc, int32_t ip, int* kind);
/* The window constant the call at ip opens when it calls eval or resolve
 * through an alias (#2785), or -1. */
int32_t ray_bc_window(ray_t* bc, int32_t ip);

/* Print a ray_t value to a FILE stream. */
void ray_lang_print(FILE* fp, ray_t* val);

/* Interrupt support: allow external code (REPL signal handler) to request
 * that the evaluator abort early.  ray_eval() and the bytecode VM check
 * this flag at function-call and loop boundaries. */
void ray_eval_request_interrupt(void);
void ray_eval_clear_interrupt(void);
int  ray_eval_is_interrupted(void);
/* Depth of the evaluation in progress on this thread: 0 between statements. */
int  ray_eval_depth(void);
/* Scope depth at entry to the innermost eval builtin, or 0 when no query
 * was running then (lookups keep the ordinary walk). A query opened
 * inside that text binds its own columns, as usual. */
extern _Thread_local int32_t ray_eval_text_depth;
/* The name of the call head the tree walker is looking up in that text,
 * or -1. */
extern _Thread_local int64_t ray_eval_head_sym;
/* From `on` to off nothing is evaluated on this thread: each evaluation and
 * call raises limit.  For a query that is to raise limit and must not run
 * what is left of it. */
void ray_eval_refuse(bool on);

/* One evaluation of a text whose forms are shared (#2729): a helper written
 * in place holds its argument at every read of its parameter, one form, so
 * nested helpers evaluated it once per read, at every level.  Between
 * ray_eval_share_begin and ray_eval_share_end the forms given to
 * ray_eval_share_form are evaluated once each: a second read answers the
 * value, and the row provenance, of the first.  The caller gives only forms
 * whose value hangs on nothing that may change under the evaluation (no
 * effect is in the text it evaluates, and no name is bound again in it).
 * A form is answered from the first read only at the scope depth of the
 * begin, and only while no profiler counts calls; an error and a lazy value
 * are not kept.  The values are released at the end. */
typedef struct ray_eval_share_s ray_eval_share_t;
ray_eval_share_t* ray_eval_share_begin(void);
/* True when the form was not given before (and is now kept). */
bool ray_eval_share_form(ray_eval_share_t* s, ray_t* form);
void ray_eval_share_end(ray_eval_share_t* s);
#ifdef DEBUG
/* Test seam: the lists ray_eval evaluated on this thread since the test
 * last set it to 0; a form a share answers is not counted (#2729). */
extern _Thread_local uint64_t ray_eval_lists_for_test;
#endif

/* Return the current eval context's nfo (source location) object, or NULL. */
/* A top-level request has ended and released its parsed text: sweep the
 * closure templates its literals made (a no-op inside an evaluation, or
 * when the request made none).  Every entry point that parses and
 * evaluates text, or evaluates a received object, calls it. */
void   ray_eval_request_end(void);
/* Evaluate a flat RAY_LIST of top-level forms parsed from a file.  When any
 * top-level form is (export ...), the file runs as an isolated library whose
 * top-level lets stay private and whose unshadowed builtins resolve to their
 * registered definitions, returning an export dict.  Otherwise it runs as a
 * plain script file.  When trim_between_forms is true, the decode cache is
 * trimmed between top-level forms (as for CLI script execution). */
ray_t* ray_eval_file_forms(ray_t* forms, bool trim_between_forms);
/* End a request's --query-mem scope (ray_query_mem_begin).  When the request
 * crossed the limit, the interrupt that stopped it is cleared and its result,
 * whatever it is, is released and a limit error returned; else `result`. */
ray_t* ray_query_mem_result(ray_t* result);
ray_t* ray_eval_get_nfo(void);
void   ray_eval_set_nfo(ray_t* nfo);

/* Error trace: list of [span_i64, filename, fn_name, source] frames built when
 * a VM error propagates without a trap.  Cleared at the start of ray_eval_str. */
ray_t* ray_get_error_trace(void);
void   ray_clear_error_trace(void);
/* Drop the keys vector a caught error's frame dicts share (one per thread,
 * see try_frame_keys): before the thread's heap is handed on or torn down. */
void   ray_try_trace_keys_clear(void);
/* The frames a server sends back with the error its request raised: from
 * the error trace, as a `try` handler gets them; under restricted only
 * those whose source is `own` (the object ray_eval_str_source made for the
 * request's text, compared by identity; NULL when it was no text), the
 * rest one {hidden: n}.  Owned, or NULL when there is no frame. */
ray_t* ray_error_reply_trace(ray_t* own, bool restricted);

/* Pending uncaught (raise x) value.  ray_raise_clear drops it — call at each
 * top-level evaluation boundary (ray_eval_str does).  ray_raise_render
 * writes a bounded rendering into buf for an error printer; false when no
 * raise is pending. */
void   ray_raise_clear(void);
bool   ray_raise_render(char* buf, size_t cap);

/* Restricted mode: when true, builtins with RAY_FN_RESTRICTED are blocked. */
void ray_eval_set_restricted(bool on);
/* update, delete, insert, upsert: under -U refused only when the target
 * names a binding; the value spelling runs (#1878). */
bool ray_fn_restricted_named(const ray_t* fn);
bool ray_eval_get_restricted(void);
/* counted: enter saved and zeroed the refusal count (#1962), so leave
 * restores `refused`; neither side restricted leaves it alone. */
typedef struct { bool restricted; bool counted; int32_t base; int64_t refused; } ray_restrict_save_t;
void ray_eval_restrict_enter(bool on, ray_restrict_save_t* s);
void ray_eval_restrict_leave(const ray_restrict_save_t* s);

/* Mark `lambda` trusted (#787).  Its identity, kept in LAMBDA_TRUSTED, is
 * a hash of the global name it is trusted under (`name`, -1 when trusted
 * as a value), its parameters, its body and its captures: computed once
 * here, the same in every process, and different for two verbs of the
 * same text or two closures of one factory.  False, leaving the lambda
 * untrusted, when a part of it cannot be serialized. */
bool ray_eval_lambda_trust(ray_t* lambda, int64_t name);

/* The trusted calls of one journaled restricted request (#787), so that
 * replay lifts exactly the calls that ran lifted live.  The IPC path
 * records into a log around a request it journals: each call that runs
 * lifted appends the identity of its lambda.  Replay checks against the
 * identities the request's journal note holds: a call runs lifted only if
 * its lambda is the next one recorded, so a call refused live (its trust
 * revoked after the snapshot replay restores) stays refused.  Logs nest;
 * each begin is paired with ray_eval_lift_done on the same thread. */
typedef struct ray_lift_log {
    bool     check;             /* replay: match, else record */
    bool     failed;            /* record: an identity could not be kept */
    int64_t* ids;               /* record: owned when ids != inline_ids */
    int64_t  n, cap, next;
    int64_t  inline_ids[8];
    struct ray_lift_log* prev;
} ray_lift_log_t;
void    ray_eval_lift_record(ray_lift_log_t* log);
void    ray_eval_lift_check(ray_lift_log_t* log, const int64_t* ids, int64_t n);
void    ray_eval_lift_done(ray_lift_log_t* log);

/* ===== Rayfall Builtin Functions ===== */

/* Arithmetic */
ray_t* ray_add_fn(ray_t* a, ray_t* b);
ray_t* ray_sub_fn(ray_t* a, ray_t* b);
ray_t* ray_mul_fn(ray_t* a, ray_t* b);
ray_t* ray_div_fn(ray_t* a, ray_t* b);
ray_t* ray_idiv_fn(ray_t* a, ray_t* b);
ray_t* ray_mod_fn(ray_t* a, ray_t* b);

/* Comparison */
ray_t* ray_gt_fn(ray_t* a, ray_t* b);
ray_t* ray_lt_fn(ray_t* a, ray_t* b);
ray_t* ray_gte_fn(ray_t* a, ray_t* b);
ray_t* ray_lte_fn(ray_t* a, ray_t* b);
ray_t* ray_min2_fn(ray_t* a, ray_t* b);
ray_t* ray_max2_fn(ray_t* a, ray_t* b);
ray_t* ray_eq_fn(ray_t* a, ray_t* b);
ray_t* ray_identical_fn(ray_t* a, ray_t* b);
ray_t* ray_neq_fn(ray_t* a, ray_t* b);
/* In a query, a SYM against a string atom by the symbol it spells (#1936); NULL otherwise */
ray_t* ray_cmp_sym_text(uint16_t op, ray_t* a, ray_t* b);

/* Logic */
ray_t* ray_and_fn(ray_t* a, ray_t* b);
ray_t* ray_or_fn(ray_t* a, ray_t* b);
ray_t* ray_and_vary_fn(ray_t** args, int64_t n);
ray_t* ray_or_vary_fn(ray_t** args, int64_t n);
ray_t* ray_not_fn(ray_t* x);
ray_t* ray_neg_fn(ray_t* x);

/* Aggregation */
ray_t* ray_sum_fn(ray_t* x);
ray_t* ray_prod_fn(ray_t* x);
ray_t* ray_all_fn(ray_t* x);
ray_t* ray_any_fn(ray_t* x);
ray_t* ray_count_fn(ray_t* x);
ray_t* ray_avg_fn(ray_t* x);
ray_t* ray_min_fn(ray_t* x);
ray_t* ray_max_fn(ray_t* x);
ray_t* ray_first_fn(ray_t* x);
ray_t* ray_last_fn(ray_t* x);
ray_t* ray_med_fn(ray_t* x);
ray_t* ray_mode_fn(ray_t* x);
ray_t* ray_quantile_fn(ray_t* x, ray_t* q);
ray_t* ray_percentile_fn(ray_t* x, ray_t* p);
ray_t* ray_quantile_prob_arg(ray_t* q_obj, double scale, const char* name,
                             double* out_q);
ray_t* ray_dev_fn(ray_t* x);
ray_t* ray_stddev_fn(ray_t* x);
ray_t* ray_var_fn(ray_t* x);
ray_t* ray_var_pop_fn(ray_t* x);
ray_t* ray_cov_fn(ray_t* x, ray_t* y);
ray_t* ray_scov_fn(ray_t* x, ray_t* y);
ray_t* ray_wsum_fn(ray_t* x, ray_t* y);
ray_t* ray_wavg_fn(ray_t* x, ray_t* y);

/* Higher-order */
ray_t* ray_map_fn(ray_t** args, int64_t n);
ray_t* ray_pmap_fn(ray_t** args, int64_t n);
ray_t* ray_fold_fn(ray_t** args, int64_t n);
ray_t* ray_scan_fn(ray_t** args, int64_t n);
ray_t* ray_converge_fn(ray_t** args, int64_t n);
ray_t* ray_prior_fn(ray_t** args, int64_t n);
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask);
ray_t* ray_apply_fn(ray_t** args, int64_t n);

/* Collection */
ray_t* ray_distinct_fn(ray_t* x);
ray_t* ray_in_fn(ray_t* val, ray_t* vec);
#ifdef DEBUG
void   ray_in_guid_test_fail_alloc(int64_t nth);   /* tests: fail the nth guid `in` or `find` scratch allocation (0 = off) */
#endif
ray_t* ray_in_eval_fn(ray_t* val, ray_t* vec);
/* Query text concat; str_out: a STR atom operand is a STR column's cell.
 * rows_mask bit 0 / bit 1: a / b is a column's cell, so a null one is the
 * empty text the vector kernel sees, not the null literal that nulls the
 * result. */
ray_t* ray_concat_text_fn(ray_t* a, ray_t* b, bool str_out);
ray_t* ray_not_in_fn(ray_t* val, ray_t* vec);
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_drop_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_rotate_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_cut_fn(ray_t* vec, ray_t* idxs);
ray_t* ray_cross_fn(ray_t* a, ray_t* b);
ray_t* ray_at_fn(ray_t* vec, ray_t* idx);
/* The registered `at` builtin's object (borrowed), whatever the global
 * `at` holds now; NULL before the builtins are registered. */
ray_t* ray_at_builtin(void);

/* Builtins a planner rewrite calls by their registered object, whatever a
 * global of that name is later bound to (#2553). */
typedef enum {
    RAY_BI_ENLIST, RAY_BI_COUNT, RAY_BI_TAKE, RAY_BI_FIRST, RAY_BI_LAST, RAY_BI_ADD,
    RAY_BI_DO, RAY_BI_LET,   /* a helper's statements written in place (#2753) */
    RAY_BI_N
} ray_builtin_id_t;
/* The registered builtin's object (borrowed); NULL before the builtins are
 * registered. */
ray_t* ray_registered_builtin(ray_builtin_id_t id);
ray_t* ray_find_fn(ray_t* vec, ray_t* val);
ray_t* ray_fill_fn(ray_t* replacement, ray_t* value);
ray_t* ray_til_fn(ray_t* x);
ray_t* ray_reverse_fn(ray_t* x);
ray_t* ray_lag_fn(ray_t** args, int64_t n);
ray_t* ray_lead_fn(ray_t** args, int64_t n);
ray_t* ray_deltas_fn(ray_t* x);
ray_t* ray_ratios_fn(ray_t* x);
ray_t* ray_fills_fn(ray_t* x);
ray_t* ray_sums_fn(ray_t* x);
ray_t* ray_avgs_fn(ray_t* x);
ray_t* ray_mins_fn(ray_t* x);
ray_t* ray_maxs_fn(ray_t* x);
ray_t* ray_prds_fn(ray_t* x);
ray_t* ray_differ_fn(ray_t* x);
ray_t* ray_msum_fn(ray_t* n, ray_t* x);
ray_t* ray_mavg_fn(ray_t* n, ray_t* x);
ray_t* ray_mmin_fn(ray_t* n, ray_t* x);
ray_t* ray_mmax_fn(ray_t* n, ray_t* x);
ray_t* ray_mcount_fn(ray_t* n, ray_t* x);
ray_t* ray_mvar_fn(ray_t* n, ray_t* x);
ray_t* ray_mdev_fn(ray_t* n, ray_t* x);

/* Table construction */
ray_t* ray_list_fn(ray_t** args, int64_t n);
ray_t* ray_table_fn(ray_t* names, ray_t* cols);
ray_t* ray_hconcat_fn(ray_t* a, ray_t* b);
ray_t* ray_key_fn(ray_t* x);
ray_t* ray_value_fn(ray_t* x);

/* Query */
ray_t* ray_select_fn(ray_t** args, int64_t n);
ray_t* ray_window_fn(ray_t** args, int64_t n);
ray_t* ray_update_fn(ray_t** args, int64_t n);
ray_t* ray_insert_fn(ray_t** args, int64_t n);
ray_t* ray_upsert_fn(ray_t** args, int64_t n);
ray_t* ray_xbar_fn(ray_t* col, ray_t* bucket);

/* Joins */
ray_t* ray_left_join_fn(ray_t** args, int64_t n);
ray_t* ray_inner_join_fn(ray_t** args, int64_t n);
ray_t* ray_full_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join1_fn(ray_t** args, int64_t n);

/* I/O */
ray_t* ray_println_fn(ray_t** args, int64_t n);
ray_t* ray_read_csv_fn(ray_t** args, int64_t n);
ray_t* ray_write_csv_fn(ray_t** args, int64_t n);
ray_t* ray_read_file_fn(ray_t* path_obj);
ray_t* ray_read_bytes_fn(ray_t* path_obj);
ray_t* ray_write_file_fn(ray_t* path_obj, ray_t* content);
ray_t* ray_write_bytes_fn(ray_t* path_obj, ray_t* content);

/* Vector similarity / embeddings / HNSW.
 * .emb.cos-dist and .emb.l2-dist return distance (lower = closer); .emb.inner-prod is
 * the raw mathematical dot product. */
ray_t* ray_cos_dist_fn(ray_t* a, ray_t* b);
ray_t* ray_inner_prod_fn(ray_t* a, ray_t* b);
ray_t* ray_mmu_fn(ray_t* a, ray_t* b);
ray_t* ray_lsq_fn(ray_t* b, ray_t* a);
ray_t* ray_inv_fn(ray_t* x);
ray_t* ray_flip_mat_fn(ray_t* x);
ray_t* ray_gram_fn(ray_t* x);
/* The matrix product's F32 kernel (ops/linalg.c): columns [j0, j1) of
 * c[m rows, cs apart] += a[m x k, rows `as` apart] * b, where b is k rows of
 * n, or with `sideways` n rows of k, `bs` apart.  One thread; a caller that
 * shares the columns out splits them at multiples of RAY_LIN_STRIP_F32. */
#define RAY_LIN_STRIP_F32 24
void ray_lin_mul_acc_f32(const float* a, int64_t as, int64_t m, int64_t k,
                         const float* b, int64_t bs, bool sideways,
                         float* c, int64_t cs, int64_t j0, int64_t j1);
ray_t* ray_l2_dist_fn(ray_t* a, ray_t* b);
ray_t* ray_norm_fn(ray_t* x);
ray_t* ray_knn_fn(ray_t** args, int64_t n);
ray_t* ray_hnsw_build_fn(ray_t** args, int64_t n);
ray_t* ray_ann_fn(ray_t** args, int64_t n);
ray_t* ray_hnsw_free_fn(ray_t* h);
ray_t* ray_hnsw_save_fn(ray_t* path, ray_t* h);
ray_t* ray_hnsw_load_fn(ray_t* path);
ray_t* ray_hnsw_info_fn(ray_t* h);
/* The exact nearest-neighbour search (ops/embedding.c), shared by .emb.knn
 * and by the query's nearest: operator: the k nearest of the rows of `col`
 * (a list of vectors, or a parted column of such lists, its rows numbered
 * through the partitions; all of them, or the n listed in `only`) to `query`, into ids and dists, nearest
 * first, lower being closer (an inner product comes negated).  Returns how
 * many, or a code below; on RAY_EMB_KNN_BAD_ROW *bad_row is the row that is
 * no numeric vector of length dim.  `metric` is a ray_hnsw_metric_t.
 * For a parted column, part_rows[0, n_parts) are its table's rows a
 * partition (parted_table_counts): a partition that lacks the column keeps
 * its rows' numbers, and a search that reaches one of them reports it as a
 * bad row.  NULL for a list. */
#define RAY_EMB_KNN_OOM       (-1)
#define RAY_EMB_KNN_BAD_ROW   (-2)
#define RAY_EMB_KNN_CANCELLED (-3)
int64_t ray_emb_knn_scan(ray_t* col, const int64_t* part_rows, int64_t n_parts, const int64_t* only, int64_t n,
                         const float* query, int32_t dim, int metric, int64_t k, int64_t* ids, double* dists, int64_t* bad_row);
ray_t* ray_emb_model_get_fn(ray_t* path);
ray_t* ray_emb_model_info_fn(ray_t* h);
ray_t* ray_emb_tokens_fn(ray_t* h, ray_t* x);
ray_t* ray_emb_encode_fn(ray_t** args, int64_t n);

/* Cast and type */
ray_t* ray_cast_fn(ray_t* type_sym, ray_t* val);
ray_t* ray_type_fn(ray_t* val);

/* Special forms */
ray_t* ray_set_fn(ray_t* name_obj, ray_t* val_expr);
ray_t* ray_let_fn(ray_t* name_obj, ray_t* val_expr);
ray_t* ray_cond_fn(ray_t** args, int64_t n);
/* fn is the `if` builtin's function, ray_cond_fn or its entry while a
 * per-row pass checks arms (ray_cond_rowif_hook). */
bool ray_is_cond_fn(const void* fn);
/* on: the `if` builtin asks ray_query_rowif_check on the thread whose
 * per-row pass set ray_rowif_active, until the matching off (#1991). */
void ray_cond_rowif_hook(bool on);
/* The elementwise `if`: the boolean vector `mask` picks per row between two
 * evaluated, materialized arms; none is consumed. */
ray_t* ray_cond_rows(ray_t* mask, ray_t* then_v, ray_t* else_v);

/* Does the builtin `fn`, called with `nargs` arguments as the evaluator
 * dispatches it, map argument `pos` (from 1, any position) element by
 * element: one value per element, element j from element j alone?  The
 * single source of a query's row shape (#1462). */
bool ray_fn_row_arg(ray_t* fn, int64_t nargs, int64_t pos);

/* The argument count the row-shape record above describes a builtin at:
 * 1 for a unary builtin, 2 for a binary one, 2 for and / or / if (their
 * two-operand form), a declared variadic builtin's own count (substr 3);
 * 0 for a variadic builtin the record does not cover, and for anything
 * that is not a builtin.  .repl.signature's `elementwise` (#1744). */
int64_t ray_fn_row_arity(ray_t* fn);
/* Does it map argument `pos` element by element although a query reads it
 * whole by decision (lookups, raze, concat)?  The reason in *why. */
bool ray_fn_row_arg_whole(ray_t* fn, int64_t nargs, int64_t pos, const char** why);
ray_t* ray_do_fn(ray_t** args, int64_t n);
ray_t* ray_while_fn(ray_t** args, int64_t n);
ray_t* ray_times_fn(ray_t** args, int64_t n);
ray_t* ray_times_norm_fn(ray_t* x);
ray_t* ray_times_dec_fn(ray_t* x);
ray_t* ray_times_idx_fn(ray_t* lim, ray_t* ctr);
bool   ray_times_binding(ray_t* ast, int64_t* name, ray_t** count);
ray_t* ray_fn(ray_t** args, int64_t n);
ray_t* ray_raise_fn(ray_t* val);
ray_t* ray_try_fn(ray_t* expr, ray_t* handler_expr);
ray_t* ray_try_finish(ray_t* result, ray_t* handler_expr);
/* ray_try_finish of a failed body that read `drop` of the counted frame
 * (ray_try_body_reads of the count and global epoch at its start): dropped
 * when the handler does not see the error (#3164). */
ray_t* ray_try_finish_reads(ray_t* result, ray_t* handler_expr, uint64_t drop);
uint64_t ray_try_body_reads(uint64_t reads, uint64_t ge);
uint8_t ray_eval_last_rows(void);
int8_t ray_eval_rows(void);
void ray_eval_set_rows(int8_t rows);
bool   ray_try_handler_is_value(ray_t* handler_expr);


bool ray_eval_query_helper_active(void);
bool ray_eval_query_helper_literals(void);

#endif /* RAY_EVAL_H */
