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

#include "lang/eval.h"
#include "lang/internal.h"   /* quoted mutator entry points */
#include "lang/env.h"
#include "lang/nfo.h"
#include "table/sym.h"   /* ray_read_sym — capture names */
#include "table/dict.h"  /* ray_dict_probe_sym_borrowed — captured heads */
#include "core/block.h"  /* ray_block_size — a literal's weight */
#include "core/platform.h"  /* ray_stack_short — the depth guard */
#include "vec/vec.h"       /* ray_vec_append_raw_unmarked */
#include <stdbool.h>
#include <string.h>

/* ── Compiler state ──
 * Internal buffers are ray_t objects whose data area holds the raw
 * bytes / pointers. This avoids calling malloc/free. */
typedef struct {
    ray_t    *code_obj;   /* RAY_U8 vector used as growable byte buffer */
    uint8_t *code;       /* == ray_data(code_obj) */
    int32_t  code_len;
    int32_t  code_cap;

    ray_t    *consts_obj; /* RAY_LIST used as growable pointer array */
    ray_t   **consts;     /* == ray_data(consts_obj) */
    int32_t  n_consts;
    int32_t  consts_cap;
    ray_t    *cindex_obj; /* open-addressing index of the pool (see add_constant) */
    int32_t  *cindex;     /* == ray_data(cindex_obj): constant index + 1, 0 empty */
    int32_t  cindex_cap;  /* a power of two, at least twice n_consts */
    bool     cindex_off;  /* the index could not be built: the pool is scanned */

    struct { int64_t sym_id; int32_t slot; } locals[256];
    int32_t  n_locals;
    int32_t  n_fixed;    /* params: the slots that are always bound */
    /* A nested `do` scopes its `let`s, as the tree walker's frame does
     * (#2060): the locals from scope_base on are the innermost scoped
     * `do`'s own, hidden (sym_id -1) when it ends.  loop_depth counts the
     * loops around the code being compiled; tail_dos are the `do` forms in
     * the lambda's tail position, compiled inline since nothing in the
     * frame runs after them. */
    int32_t  scope_base;
    int32_t  loop_depth;
    ray_t   *tail_dos[16];
    int32_t  n_tail_dos;
    int32_t  n_shadows;   /* `let`s that took a slot hiding an outer one */
    int32_t  n_caps_end; /* a closure's captures: slots n_fixed to this */
    uint64_t let_slots[4];   /* the slots a `let` wrote so far */
    /* The spill slots of the scopes being compiled whose windows may bind
     * a name (#2081), innermost last: the function's, then each `do`'s. */
    int32_t  spill_slots[16];
    int32_t  n_spill;
    bool     spill_fn;   /* spill_slots[0] is the function's */
    bool     dynamic_globals;  /* a closure body: free names resolve at call
                                * time (OP_RESOLVE), never a builtin baked at
                                * compile time, since the template outlives
                                * any rebinding and any caller's frame */
    int32_t  max_locals;
    bool     error;
    ray_t   *lambda;     /* the lambda being compiled (for 'self' resolution) */

    ray_t    *dbg_obj;   /* I64 vector: pairs of [offset, span.id] */
    int32_t  trap_depth;  /* open OP_TRAP frames in current lambda */
    int32_t  depth;       /* expression nesting; past the guard the lambda is
                           * left to the tree walker rather than the C stack */
    ray_t   *if_sites;    /* RAY_LIST of (if AST, locals vector) pairs, one per `if` site,
                           * appended to the pool last (OP_IFTREE) */
    ray_t   *if_syms;     /* the locals vector the last site used: shared by the sites
                           * that see the same locals */
    /* The calls whose head is a name: the call opcode's offset and the name,
     * kept after the code in the bytecode block (ray_bc_head_name).  The
     * first ones inline; more in heads_obj (I64 pairs). */
    struct { int32_t ip; int64_t sym; } heads[16];
    int32_t  n_heads;
    ray_t   *heads_obj;
    /* The calls eval or resolve may be reached through (any call of one
     * argument or more whose head the compiler did not see is eval or
     * resolve): the call opcode's offset and the window that call opens
     * when it is one of them, kept after the call-head table
     * (ray_bc_window, #2785).  I64 pairs. */
    ray_t   *wins_obj;
    ray_t   *win_syms;    /* the last such window, and its constant: shared */
    int32_t  win_idx;     /* by the sites that see the same locals */
    ray_t   *deps;        /* when set (an I64 vector): every call head looked
                           * up at compile time and the builtin it named (0
                           * for anything else), the bindings the bytecode
                           * depends on (ray_compile_definition) */
} compiler_t;

/* One entry of the call-head table after the code: offset, then name. */
#define BC_HEAD_SZ (sizeof(int32_t) + sizeof(int64_t))

static void compile_expr(compiler_t *c, ray_t *ast);
static bool compile_fn_template(compiler_t *c, ray_t *ast);
static bool compile_lambda(ray_t *lambda, ray_t *capnames, bool dynamic_globals);

static bool compiler_init(compiler_t *c) {
    memset(c, 0, sizeof(*c));
    c->code_cap = 256;
    c->code_obj = ray_alloc(c->code_cap);
    if (!c->code_obj) return false;
    c->code_obj->type = RAY_U8;
    c->code_obj->len = 0;
    c->code = (uint8_t *)ray_data(c->code_obj);

    c->consts_cap = 16;
    c->consts_obj = ray_alloc(c->consts_cap * sizeof(ray_t *));
    if (!c->consts_obj) { ray_release(c->code_obj); return false; }
    c->consts_obj->type = RAY_LIST;
    c->consts_obj->len = 0;
    c->consts = (ray_t **)ray_data(c->consts_obj);
    memset(c->consts, 0, c->consts_cap * sizeof(ray_t *));
    return true;
}

static void compiler_destroy(compiler_t *c) {
    for (int32_t i = 0; i < c->n_consts; i++)
        if (c->consts[i]) ray_release(c->consts[i]);
    ray_release(c->consts_obj);
    if (c->if_sites) ray_release(c->if_sites);
    if (c->if_syms) ray_release(c->if_syms);
    if (c->cindex_obj) ray_release(c->cindex_obj);
    ray_release(c->code_obj);
    if (c->deps) { ray_release(c->deps); c->deps = NULL; }
    if (c->heads_obj) ray_release(c->heads_obj);
    if (c->wins_obj) ray_release(c->wins_obj);
    if (c->win_syms) ray_release(c->win_syms);
}

/* A call whose head is a name: the name against the call opcode at ip, for
 * the error when the name holds a symbol (#2012).  Optional, as the spans
 * are: one that cannot be kept is dropped. */
static void head_append(compiler_t *c, int32_t ip, int64_t sym) {
    int32_t inl = (int32_t)(sizeof(c->heads) / sizeof(c->heads[0]));
    if (c->n_heads < inl) {
        c->heads[c->n_heads].ip = ip;
        c->heads[c->n_heads].sym = sym;
        c->n_heads++;
        return;
    }
    if (!c->heads_obj) {
        ray_t *v = ray_vec_new(RAY_I64, 0);
        if (!v || RAY_IS_ERR(v)) { ray_error_free(v); return; }
        c->heads_obj = v;
    }
    int64_t pair[2] = { (int64_t)ip, sym };
    ray_t *nv = ray_vec_append_raw_unmarked(c->heads_obj, pair, 2);   /* an offset and a symbol id, never a sentinel */
    if (!nv || RAY_IS_ERR(nv)) { ray_error_free(nv); return; }
    c->heads_obj = nv;
    c->n_heads++;
}

static int64_t window_sym(compiler_t *c, int32_t i);
static int32_t window_len(compiler_t *c, int32_t nsyms);
static int32_t add_constant(compiler_t *c, ray_t *val);
/* The call opcode at ip may call eval or resolve through a name that holds
 * it when the body runs (#2785): record the window of this frame's locals
 * that call opens then, as eval by its own name opens it (OP_SCOPE_EVAL).
 * Optional, as the spans are: one that cannot be kept is dropped, and the
 * call then sees no local, as before. */
static void win_append(compiler_t *c, int32_t ip) {
    if (c->n_locals <= 0) return;   /* no local to bind */
    int32_t nsyms = window_len(c, c->n_locals);
    bool same = c->win_syms && c->win_syms->len == nsyms;
    for (int32_t i = 0; same && i < nsyms; i++) same = ((int64_t*)ray_data(c->win_syms))[i] == window_sym(c, i);
    if (!same) {
        ray_t *syms = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
        if (!syms || RAY_IS_ERR(syms)) { if (syms) ray_error_free(syms); return; }
        syms->type = RAY_I64;
        syms->len = nsyms;
        for (int32_t i = 0; i < nsyms; i++) ((int64_t*)ray_data(syms))[i] = window_sym(c, i);
        int32_t idx = add_constant(c, syms);
        if (c->error) { ray_release(syms); return; }
        if (c->win_syms) ray_release(c->win_syms);
        c->win_syms = syms;   /* the reference add_constant took is the pool's */
        c->win_idx = idx;
    }
    if (!c->wins_obj) {
        ray_t *v = ray_vec_new(RAY_I64, 0);
        if (!v || RAY_IS_ERR(v)) { ray_error_free(v); return; }
        c->wins_obj = v;
    }
    int64_t pair[2] = { (int64_t)ip, (int64_t)c->win_idx };
    ray_t *nv = ray_vec_append_raw_unmarked(c->wins_obj, pair, 2);   /* an offset and an index, never a sentinel */
    if (!nv || RAY_IS_ERR(nv)) { ray_error_free(nv); return; }
    c->wins_obj = nv;
}

/* ── Debug info helpers ── */
/* Debug spans are optional: one that fails to allocate drops them all (the
 * vector, the compiler's, released; the error freed), never an error object
 * kept as the spans (#1865).  A failed append leaves its input (#1857). */
static void dbg_append(compiler_t* c, int32_t offset, int64_t span_id) {
    if (!c->dbg_obj) {
        ray_t* v = ray_vec_new(RAY_I64, 0);
        if (!v || RAY_IS_ERR(v)) { ray_error_free(v); return; }
        c->dbg_obj = v;
    }
    int64_t pair[2] = { (int64_t)offset, span_id };
    ray_t* nv = ray_vec_append_raw_unmarked(c->dbg_obj, pair, 2);   /* an offset and a span id, never a sentinel */
    if (!nv || RAY_IS_ERR(nv)) {
        ray_error_free(nv);
        ray_release(c->dbg_obj);
        c->dbg_obj = NULL;
        return;
    }
    c->dbg_obj = nv;
}

#define EMIT_DBG(c, ast) do { \
    if ((c)->lambda && LAMBDA_NFO((c)->lambda)) { \
        ray_span_t _sp = ray_nfo_get(LAMBDA_NFO((c)->lambda), (ast)); \
        if (_sp.id != 0) dbg_append(c, (c)->code_len, _sp.id); \
    } \
} while(0)

/* ── Emit helpers ── */
static void emit(compiler_t *c, uint8_t byte) {
    if (c->code_len >= c->code_cap) {
        int32_t new_cap = c->code_cap * 2;
        ray_t *new_obj = ray_alloc(new_cap);
        if (!new_obj) { c->error = true; return; }
        new_obj->type = RAY_U8;
        new_obj->len = 0;
        memcpy(ray_data(new_obj), c->code, c->code_len);
        ray_release(c->code_obj);
        c->code_obj = new_obj;
        c->code = (uint8_t *)ray_data(new_obj);
        c->code_cap = new_cap;
    }
    c->code[c->code_len++] = byte;
}

static void emit_const(compiler_t *c, int32_t idx) {
    if (idx < 256) {
        emit(c, OP_LOADCONST);
        emit(c, (uint8_t)idx);
    } else {
        emit(c, OP_LOADCONST_W);
        emit(c, (uint8_t)(idx >> 8));
        emit(c, (uint8_t)(idx & 0xFF));
    }
}

/* ── Constant pool ── */
/* The constants add_constant shares: the same object, or an atom of one of
 * four types holding the same value. */
static bool const_same(const ray_t *v, const ray_t *value) {
    if (v == value) return true;
    if (v->type == value->type && ray_is_atom(v)) {
        if (v->type == -RAY_I64) return v->i64 == value->i64;
        if (v->type == -RAY_F64) return memcmp(&v->f64, &value->f64, sizeof v->f64) == 0;
        if (v->type == -RAY_BOOL) return v->b8 == value->b8;
        if (v->type == -RAY_SYM) return v->i64 == value->i64 && v->attrs == value->attrs;
    }
    return false;
}

/* A hash that agrees with const_same: the value for those four atom types,
 * the address for anything else. */
static uint64_t const_hash(const ray_t *v) {
    uint64_t k;
    if (v->type == -RAY_I64 || v->type == -RAY_SYM) k = (uint64_t)v->i64;
    else if (v->type == -RAY_F64) memcpy(&k, &v->f64, sizeof k);
    else if (v->type == -RAY_BOOL) k = v->b8;
    else k = (uint64_t)(uintptr_t)v;
    k = (k ^ ((uint64_t)(uint8_t)v->type << 56)) * UINT64_C(0x9E3779B97F4A7C15);
    return k ^ (k >> 32);
}

/* Adding N distinct constants one by one scans the pool each time: N^2/2
 * comparisons, 2 billion for a pool of 65536.  Past CINDEX_MIN constants an
 * index finds the match instead.  It finds the same constant as the scan
 * (const_same, the first one added), and any failure to build it leaves the
 * scan. */
enum { CINDEX_MIN = 64 };

static void const_index_put(compiler_t *c, int32_t idx) {
    uint32_t mask = (uint32_t)c->cindex_cap - 1;
    uint32_t h = (uint32_t)const_hash(c->consts[idx]) & mask;
    while (c->cindex[h]) h = (h + 1) & mask;
    c->cindex[h] = idx + 1;
}

/* Build the index for the constants now in the pool, with room to double. */
static void const_index_build(compiler_t *c) {
    int32_t cap = 256;
    while (cap < (c->n_consts + 1) * 2) cap *= 2;
    ray_t *obj = ray_alloc((size_t)cap * sizeof(int32_t));
    if (!obj || RAY_IS_ERR(obj)) { c->cindex_off = true; return; }
    obj->type = RAY_I32;
    obj->len = 0;
    if (c->cindex_obj) ray_release(c->cindex_obj);
    c->cindex_obj = obj;
    c->cindex = (int32_t *)ray_data(obj);
    c->cindex_cap = cap;
    memset(c->cindex, 0, (size_t)cap * sizeof(int32_t));
    for (int32_t i = 0; i < c->n_consts; i++) const_index_put(c, i);
}

static int32_t const_find(compiler_t *c, ray_t *value) {
    if (c->cindex) {
        uint32_t mask = (uint32_t)c->cindex_cap - 1;
        for (uint32_t h = (uint32_t)const_hash(value) & mask; c->cindex[h]; h = (h + 1) & mask)
            if (const_same(c->consts[c->cindex[h] - 1], value)) return c->cindex[h] - 1;
        return -1;
    }
    for (int32_t i = 0; i < c->n_consts; i++)
        if (const_same(c->consts[i], value)) return i;
    return -1;
}

static int32_t add_constant(compiler_t *c, ray_t *value) {
    int32_t found = const_find(c, value);
    if (found >= 0) return found;
    /* A constant index is written as one byte (OP_LOADCONST), or as two
     * (OP_LOADCONST_W, and the operand of OP_PATHGET).  An index past
     * 0xFFFF would read as the constant of its low 16 bits, silently:
     * refuse it, and the function stays on the tree walker. */
    if (c->n_consts > 0xFFFF) { c->error = true; return c->n_consts; }
    if (c->n_consts >= c->consts_cap) {
        int32_t new_cap = c->consts_cap * 2;
        ray_t *new_obj = ray_alloc(new_cap * sizeof(ray_t *));
        if (!new_obj || RAY_IS_ERR(new_obj)) { c->error = true; return c->n_consts; }
        new_obj->type = RAY_LIST;
        new_obj->len = 0;
        ray_t **new_arr = (ray_t **)ray_data(new_obj);
        memcpy(new_arr, c->consts, c->n_consts * sizeof(ray_t *));
        memset(new_arr + c->n_consts, 0, (new_cap - c->n_consts) * sizeof(ray_t *));
        ray_release(c->consts_obj);
        c->consts_obj = new_obj;
        c->consts = new_arr;
        c->consts_cap = new_cap;
    }
    ray_retain(value);
    c->consts[c->n_consts] = value;
    int32_t idx = c->n_consts++;
    if (c->cindex) {
        if (c->n_consts * 2 > c->cindex_cap) { c->cindex = NULL; const_index_build(c); }
        else const_index_put(c, idx);
    } else if (!c->cindex_off && c->n_consts >= CINDEX_MIN) {
        const_index_build(c);
    }
    return idx;
}

/* ── Local variable tracking ── */
static int32_t find_local(compiler_t *c, int64_t sym_id) {
    for (int32_t i = c->n_locals - 1; i >= 0; i--)
        if (c->locals[i].sym_id == sym_id) return c->locals[i].slot;
    return -1;
}

/* The slot a `let` of sym_id binds: the innermost scope's own local of
 * that name, else a new one, which in a nested `do` hides an outer local
 * of the name until the `do` ends (#2060). */
static int32_t add_local(compiler_t *c, int64_t sym_id);
static int32_t let_slot(compiler_t *c, int64_t sym_id) {
    for (int32_t i = c->n_locals - 1; i >= c->scope_base; i--)
        if (c->locals[i].sym_id == sym_id) return c->locals[i].slot;
    if (c->scope_base > 0 && find_local(c, sym_id) >= 0) c->n_shadows++;
    return add_local(c, sym_id);
}

/* The name a window binds slot i under: its local's, or, for a slot that
 * a later visible slot of the name hides (#2060), -2 - name, which the
 * window binds only when the hiding slot is empty and never writes back
 * (ray_env_scope_bind, ray_env_scope_sync).  Decided here, so a function
 * that hides no name pays nothing at run time. */
static int64_t window_sym(compiler_t *c, int32_t i) {
    if (i >= c->n_locals)   /* past the slots (window_len) */
        return RAY_WINDOW_DO_TAG(c->spill_slots[c->spill_fn ? 1 : 0]);
    for (int32_t k = 0; k < c->n_spill; k++)
        if (i == c->spill_slots[k]) return k == 0 && c->spill_fn ? RAY_WINDOW_SPILL_FN : RAY_WINDOW_SPILL;
    int64_t id = c->locals[i].sym_id;
    if (id < 0 || c->n_shadows == 0) return id;
    for (int32_t j = i + 1; j < c->n_locals; j++)
        if (c->locals[j].sym_id == id) return -2 - id;
    return id;
}

/* The length of a window's syms over its first nsyms slots: one more,
 * for RAY_WINDOW_DO_TAG, when they hold an open `do`'s spill slot, so its
 * bind looks for that `do`'s spill frame (#2081). */
static int32_t window_len(compiler_t *c, int32_t nsyms) {
    int32_t first_do = c->spill_fn ? 1 : 0;
    return c->n_spill > first_do && nsyms > c->spill_slots[c->n_spill - 1] ? nsyms + 1 : nsyms;
}

static int32_t add_local(compiler_t *c, int64_t sym_id) {
    if (c->n_locals >= 256) return -1;
    int32_t slot = c->n_locals;
    c->locals[c->n_locals].sym_id = sym_id;
    c->locals[c->n_locals].slot = slot;
    c->n_locals++;
    if (c->n_locals > c->max_locals) c->max_locals = c->n_locals;
    return slot;
}

/* ── Jump helpers ── */
static int32_t emit_jump(compiler_t *c, uint8_t opcode) {
    emit(c, opcode);
    int32_t patch_pos = c->code_len;
    emit(c, 0);
    emit(c, 0);
    return patch_pos;
}

/* Write a jump displacement into the 2-byte operand at `pos`, which is
 * relative to the instruction's end (pos + 2).  Out of int16_t range sets
 * c->error, aborting bytecode emission so the lambda falls back to the
 * tree-walking interpreter — the same graceful degradation as the other
 * compile-time bailouts. */
static void write_jump_offset(compiler_t *c, int32_t pos, int32_t target) {
    int32_t raw = target - pos - 2;
    if (raw > 32767 || raw < -32768) { c->error = true; return; }
    int16_t offset = (int16_t)raw;
    c->code[pos]     = (uint8_t)((uint16_t)offset >> 8);
    c->code[pos + 1] = (uint8_t)(offset & 0xFF);
}

/* The same for an operand whose displacement counts from `base`, the end of
 * its instruction (OP_JMPFV carries two offsets). */
static void write_jump_offset_from(compiler_t *c, int32_t pos, int32_t base, int32_t target) {
    int32_t raw = target - base;
    if (raw > 32767 || raw < -32768) { c->error = true; return; }
    int16_t offset = (int16_t)raw;
    c->code[pos]     = (uint8_t)((uint16_t)offset >> 8);
    c->code[pos + 1] = (uint8_t)(offset & 0xFF);
}

/* Resolve a forward jump emitted earlier, now that its target is here. */
static void patch_jump(compiler_t *c, int32_t pos) {
    write_jump_offset(c, pos, c->code_len);
}

/* Emit an unconditional jump BACKWARD to an already-emitted address — the
 * mirror of patch_jump, where the target is known up front and the
 * displacement comes out negative.  The VM's op_jmp checks for a pending
 * interrupt whenever the offset is negative, so a runaway loop built from
 * this stays Ctrl-C-able. */
static void emit_jump_back(compiler_t *c, int32_t target) {
    emit(c, OP_JMP);
    int32_t pos = c->code_len;
    emit(c, 0);
    emit(c, 0);
    write_jump_offset(c, pos, target);
}

/* Cached sym IDs for special forms */
static _Thread_local int64_t sf_set = -1, sf_let = -1, sf_if = -1, sf_do = -1, sf_while = -1, sf_times = -1, sf_fn = -1, sf_self = -1, sf_try = -1, sf_return = -1, sf_null = -1;
static _Thread_local int64_t sf_eval = -1, sf_resolve = -1, sf_select = -1;
static _Thread_local int64_t sf_alter = -1, sf_insert = -1, sf_quote = -1;

static void init_sf_syms(void) {
    if (sf_set >= 0) return;
    sf_set  = ray_sym_intern("set", 3);
    sf_let  = ray_sym_intern("let", 3);
    sf_if   = ray_sym_intern("if",  2);
    sf_do   = ray_sym_intern("do",  2);
    sf_while= ray_sym_intern("while", 5);
    sf_times= ray_sym_intern("times", 5);
    sf_fn   = ray_sym_intern("fn",  2);
    sf_quote= ray_sym_intern("quote", 5);
    sf_self = ray_sym_intern("self", 4);
    sf_try  = ray_sym_intern("try",  3);
    sf_return = ray_sym_intern("return", 6);
    sf_null   = ray_sym_intern("null", 4);
    sf_eval    = ray_sym_intern("eval", 4);
    sf_resolve = ray_sym_intern("resolve", 7);
    sf_select  = ray_sym_intern("select", 6);
    sf_alter = ray_sym_intern("alter", 5);
    sf_insert = ray_sym_intern("insert", 6);
}

/* The compiler recognizes these names independently of their current
 * binding. A callback proved plain by value must also avoid these names. */
bool ray_compile_special_name(int64_t id) {
    init_sf_syms();
    return id == sf_set || id == sf_let || id == sf_if || id == sf_do ||
           id == sf_while || id == sf_times || id == sf_fn || id == sf_try ||
           id == sf_return || id == sf_self || id == sf_null || id == sf_quote ||
           id == sf_eval || id == sf_resolve || id == sf_select ||
           id == sf_alter || id == sf_insert;
}

/* Does `ast` mention any of the current locals — or `self`, or a
 * dynamic resolver (`eval` / `resolve`) that could reach them by a
 * constructed name?  Decides whether a special-form call needs its
 * locals materialized into a scope frame around the dynamic eval.
 * Quoted syms count: forms like (alter 'v ...) resolve them through
 * the env, where a tree-walk local would shadow a global.  Conservative
 * by construction — descends lists, dicts, and sym vectors. */
static bool ast_refs_locals(compiler_t *c, ray_t *ast);
static bool sym_is_local_ref(compiler_t *c, int64_t id) {
    if (id == sf_self || id == sf_eval || id == sf_resolve) return true;
    const int64_t* segs = NULL;
    int nseg = ray_sym_is_dotted(id) ? ray_sym_segs(id, &segs) : 0;
    for (int32_t i = c->n_locals - 1; i >= 0; i--) {
        if (c->locals[i].sym_id == id) return true;   /* params, lets, captures */
        /* a dotted name below a local, or one whose segment a local names:
         * that segment calls what the local holds (#2559) */
        for (int k = 0; k < nseg; k++)
            if (c->locals[i].sym_id == segs[k]) return true;
    }
    return false;
}
/* Mark in `named` the local slots whose names `ast` names, quoted or not,
 * in a symbol vector, or as a segment of a dotted name; `*dyn` is set when
 * it names eval or resolve, which read names at run time. */
static void mark_local_id(compiler_t *c, int64_t id, uint8_t *named, bool *dyn) {
    if (id == sf_eval || id == sf_resolve) *dyn = true;
    for (int32_t i = 0; i < c->n_locals && i < 256; i++)
        if (c->locals[i].sym_id == id) named[i] = 1;
}
static void ast_mark_locals(compiler_t *c, ray_t *ast, uint8_t *named, bool *dyn) {
    if (!ast) return;
    if (ast->type == -RAY_SYM) {
        mark_local_id(c, ast->i64, named, dyn);
        const int64_t* segs = NULL;
        int nseg = ray_sym_is_dotted(ast->i64) ? ray_sym_segs(ast->i64, &segs) : 0;
        for (int k = 0; k < nseg; k++) mark_local_id(c, segs[k], named, dyn);
        return;
    }
    if (ast->type == RAY_SYM) {
        const int64_t *ids = (const int64_t*)ray_data(ast);
        for (int64_t i = 0; i < ast->len; i++) mark_local_id(c, ids[i], named, dyn);
        return;
    }
    if (ast->type == RAY_LIST) {
        ray_t **elems = (ray_t**)ray_data(ast);
        for (int64_t i = 0; i < ast->len; i++) ast_mark_locals(c, elems[i], named, dyn);
        return;
    }
    if (ast->type == RAY_DICT) {  /* slot[0]=keys, slot[1]=vals */
        ray_t **slots = (ray_t**)ray_data(ast);
        ast_mark_locals(c, slots[0], named, dyn);
        ast_mark_locals(c, slots[1], named, dyn);   /* not-a-table */
    }
}
static bool ast_refs_locals(compiler_t *c, ray_t *ast) {
    if (!ast) return false;
    if (ast->type == -RAY_SYM)
        return sym_is_local_ref(c, ast->i64);
    if (ast->type == RAY_SYM) {  /* sym vector */
        const int64_t *ids = (const int64_t*)ray_data(ast);
        for (int64_t i = 0; i < ast->len; i++)
            if (sym_is_local_ref(c, ids[i])) return true;
        return false;
    }
    if (ast->type == RAY_LIST) {
        ray_t **elems = (ray_t**)ray_data(ast);
        for (int64_t i = 0; i < ast->len; i++)
            if (ast_refs_locals(c, elems[i])) return true;
        return false;
    }
    if (ast->type == RAY_DICT) {  /* slot[0]=keys, slot[1]=vals */
        ray_t **slots = (ray_t**)ray_data(ast);
        return ast_refs_locals(c, slots[0]) || ast_refs_locals(c, slots[1]);   /* not-a-table */
    }
    return false;
}


/* Lower (if c1 r1 c2 r2 ... else?) — args are the forms after `if`, nargs
 * >= 2.  Each condition jumps past its result when false; the result
 * jumps to the end of the chain.  Recursing per pair keeps every end jump
 * local to its own frame.  No fallback: the chain yields 0, matching
 * ray_cond_fn. */
static void compile_if_chain(compiler_t *c, ray_t *ast, ray_t **args, int64_t nargs) {
    if (nargs == 1) { compile_expr(c, args[0]); return; }
    if (nargs == 0) {
        ray_t *zero = ray_alloc(0);
        zero->type = -RAY_I64;
        zero->i64 = 0;
        int32_t idx = add_constant(c, zero);
        ray_release(zero);
        emit_const(c, idx);
        return;
    }
    compile_expr(c, args[0]);
    /* Match ray_cond_fn: truthiness belongs to the materialized value,
     * not to the non-NULL lazy handle that happens to contain it. */
    emit(c, OP_FORCE);
    /* A boolean-vector condition chooses per row, which needs every arm
     * evaluated.  It leaves for the tree walker's `if` (OP_IFTREE) with the
     * chain as the AST holds it, so both engines share one implementation
     * and no arm is compiled twice.  Any other condition takes the lazy
     * jumps.  The site records the AST node and the locals to bind; both
     * are shared or already at hand, so the scalar path pays one jump. */
    int64_t start = args - (ray_t **)ray_data(ast);
    if (start > 255) { c->error = true; return; }
    int64_t k = c->if_sites ? c->if_sites->len / 2 : 0;
    if (k > 0xFFFF) { c->error = true; return; }
    int32_t nsyms = window_len(c, c->n_locals);
    ray_t *syms = c->if_syms;
    bool same = syms && syms->len == nsyms;
    for (int32_t i = 0; same && i < nsyms; i++)
        same = ((int64_t *)ray_data(syms))[i] == window_sym(c, i);
    if (!same) {
        syms = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
        if (!syms || RAY_IS_ERR(syms)) { c->error = true; return; }
        syms->type = RAY_I64;
        syms->len = nsyms;
        for (int32_t i = 0; i < nsyms; i++)
            ((int64_t *)ray_data(syms))[i] = window_sym(c, i);
        if (c->if_syms) ray_release(c->if_syms);
        c->if_syms = syms;   /* the compiler's reference; the table retains its own */
    }
    if (!c->if_sites) {
        c->if_sites = ray_list_new(8);
        if (!c->if_sites || RAY_IS_ERR(c->if_sites)) { ray_error_free(c->if_sites); c->if_sites = NULL; c->error = true; return; }   /* its error, ours (#1865) */
    }
    ray_t *grown = ray_list_append(c->if_sites, ast);
    if (grown && !RAY_IS_ERR(grown)) { c->if_sites = grown; grown = ray_list_append(c->if_sites, syms); }
    if (!grown || RAY_IS_ERR(grown)) { c->error = true; return; }
    c->if_sites = grown;

    emit(c, OP_JMPFV);
    int32_t jmpf_pos = c->code_len;
    emit(c, 0); emit(c, 0); emit(c, 0); emit(c, 0);
    compile_expr(c, args[1]);
    int32_t jmp_pos = emit_jump(c, OP_JMP);
    write_jump_offset_from(c, jmpf_pos + 2, jmpf_pos + 4, c->code_len);   /* the vector branch is next */
    emit(c, OP_IFTREE);
    emit(c, (uint8_t)((k >> 8) & 0xFF));
    emit(c, (uint8_t)(k & 0xFF));
    emit(c, (uint8_t)start);
    int32_t iftree_pos = c->code_len;
    emit(c, 0);
    emit(c, 0);
    write_jump_offset_from(c, jmpf_pos, jmpf_pos + 4, c->code_len);       /* false: the rest of the chain */
    compile_if_chain(c, ast, args + 2, nargs - 2);
    patch_jump(c, jmp_pos);
    write_jump_offset(c, iftree_pos, c->code_len);
}

/* (set name value) — bind in the global env.  Compile the value
 * expression (so parameter/local slot references resolve in the
 * current frame), then emit OP_STOREGLOBAL to bind the result by
 * name.  The value is left on the stack as the form's result.
 *
 * This previously emitted OP_CALLD on the whole form, which
 * tree-walked the value against the global env and so could not
 * see a compiled lambda's slot-bound parameters: `(fn [a] (set b a))`
 * raised `name: 'a' undefined`.  A non-symbol name aborts bytecode
 * emission and falls back to the interpreter, which raises the
 * proper `type` error via ray_set_fn. */
static void compile_sf_set(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    ray_t *name_obj = elems[1];
    if (name_obj->type != -RAY_SYM) { c->error = true; return; }
    compile_expr(c, elems[2]);
    /* Match ray_set_fn: globals must never retain a single-use lazy
     * DAG handle.  Materializing one alias consumes its graph and
     * would leave every other global read pointing at a spent handle. */
    emit(c, OP_FORCE);
    int32_t idx = add_constant(c, name_obj);
    if (idx < 256) {
        emit(c, OP_STOREGLOBAL);
        emit(c, (uint8_t)idx);
    } else {
        emit(c, OP_STOREGLOBAL_W);
        emit(c, (uint8_t)(idx >> 8));
        emit(c, (uint8_t)(idx & 0xFF));
    }
}

/* (let name value) — compile value, store in local slot.
 * Reserved names (`.sys.*`, `.os.*`, `.csv.*`, `.ipc.*`) are
 * refused here so a compiled lambda can't shadow a builtin
 * through its local-slot table — the same guard
 * ray_env_set_local enforces on the tree-walking path.
 * Setting c->error aborts bytecode emission; call_lambda
 * then falls back to the tree-walking interpreter which
 * raises the proper `reserve` error via ray_let_fn.
 * The five `.ipc.on.*` connection-hook names are exempt —
 * they're user-settable, so a `let .ipc.on.open ...` in a
 * compiled body must emit the same OP_STOREENV as any other
 * local binding.  Without this, the bytecode path would
 * abort and silently fall back to the interpreter on every
 * such write. */
static void compile_sf_let(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    ray_t *name_obj = elems[1];
    if (name_obj->type != -RAY_SYM ||
        (ray_sym_is_reserved(name_obj->i64) &&
         !ray_sym_is_ipc_hook(name_obj->i64))) {
        c->error = true;
        return;
    }
    compile_expr(c, elems[2]);
    /* Materialize a lazy value before binding — the interpreter's
     * ray_let_fn does the same.  A lazy handle is single-use
     * (materialization consumes its deferred graph), so a local
     * that aliased one would break on its SECOND read (e.g.
     * `(let v (first xs)) (if (> v 0) v 0)`: the compare consumes
     * the lazy, the branch then reloads a dead handle). */
    emit(c, OP_FORCE);
    emit(c, OP_DUP);
    int32_t slot = let_slot(c, name_obj->i64);
    if (slot < 0) { c->error = true; return; }
    c->let_slots[slot >> 6] |= UINT64_C(1) << (slot & 63);
    emit(c, OP_STOREENV);
    emit(c, (uint8_t)slot);
}

/* Whether evaluating e binds a name in the frame it runs in: a `let`, or
 * a `times` index, outside any `fn` literal, nested `do` or quoted form,
 * each of which has a frame (or no evaluation) of its own. */
static bool binds_in_frame(ray_t *e, int depth) {
    if (!e || e->type != RAY_LIST || e->len == 0 || depth > 256) return false;
    ray_t **es = (ray_t **)ray_data(e);
    ray_t *h = es[0];
    if (h && h->type == -RAY_SYM && !(h->attrs & ATTR_QUOTED)) {
        if (h->i64 == sf_let) return true;
        if (h->i64 == sf_fn || h->i64 == sf_do || h->i64 == sf_quote) return false;
        int64_t iname;
        ray_t *cexpr;
        if (h->i64 == sf_times && e->len >= 2 && ray_times_binding(es[1], &iname, &cexpr))
            return true;
    }
    for (int64_t i = 0; i < e->len; i++)
        if (binds_in_frame(es[i], depth + 1)) return true;
    return false;
}

/* Whether e holds a window that can bind a name the compiler does not
 * see (#2081): an `eval` call, or a call with a quoted `let` or `times`
 * head, which runs on the tree walker (#2026).  Not inside a `fn` literal
 * or a quoted form, nor a nested `do` unless into_do and the `do` is in
 * the lambda's tail position, so inline: any other `do` that holds one is
 * scoped, with a spill slot of its own. */
static bool is_tail_do(compiler_t *c, ray_t *ast);
static bool binder_window(compiler_t *c, ray_t *e, bool into_do, int depth) {
    if (!e || e->type != RAY_LIST || e->len == 0 || (e->attrs & ATTR_QUOTED) || depth > 256) return false;
    if (ray_stack_short()) { c->error = true; return false; }   /* the tree walker runs it */
    ray_t **es = (ray_t **)ray_data(e);
    ray_t *h = es[0];
    if (h && h->type == -RAY_SYM) {
        if (h->attrs & ATTR_QUOTED) {
            if (h->i64 == sf_let || h->i64 == sf_times) return true;
        } else {
            if (h->i64 == sf_fn || h->i64 == sf_quote) return false;
            if (h->i64 == sf_do && !(into_do && is_tail_do(c, e))) return false;
            if (h->i64 == sf_eval && find_local(c, sf_eval) < 0) return true;
        }
    } else if (h && h->type == RAY_LIST && h->len == 2) {
        ray_t **hs = (ray_t **)ray_data(h);
        if (hs[0] && hs[0]->type == -RAY_SYM && hs[0]->i64 == sf_quote && hs[1] &&
            hs[1]->type == -RAY_SYM && (hs[1]->i64 == sf_let || hs[1]->i64 == sf_times))
            return true;
    }
    for (int64_t i = 0; i < e->len; i++)
        if (binder_window(c, es[i], into_do, depth + 1)) return true;
    return false;
}

/* Whether e, the lambda's last body form, holds a window outside its tail
 * position (#2081).  A window in tail position, as the last form itself,
 * a tail `do`'s last form or an `if`'s result, is the last code the frame
 * runs, so a name its `let` introduces is seen by nothing after it: the
 * lambda needs no spill slot for it, and pays nothing. */
static bool binder_window_nontail(compiler_t *c, ray_t *e, int depth) {
    if (ray_stack_short()) { c->error = true; return false; }   /* the tree walker runs it */
    if (!e || e->type != RAY_LIST || e->len == 0 || (e->attrs & ATTR_QUOTED) || depth > 64)
        return binder_window(c, e, true, 0);
    ray_t **es = (ray_t **)ray_data(e);
    ray_t *h = es[0];
    bool binder = false;
    if (h && h->type == -RAY_SYM && !(h->attrs & ATTR_QUOTED)) {
        if (h->i64 == sf_do) {
            for (int64_t i = 1; i < e->len - 1; i++)
                if (binder_window(c, es[i], true, 0)) return true;
            return binder_window_nontail(c, es[e->len - 1], depth + 1);
        }
        if (h->i64 == sf_if && e->len >= 3) {   /* (if c1 r1 c2 r2 ... else?) */
            for (int64_t i = 1; i < e->len; i += 2) {
                if (i == e->len - 1) return binder_window_nontail(c, es[i], depth + 1);
                if (binder_window(c, es[i], true, 0) || binder_window_nontail(c, es[i + 1], depth + 1))
                    return true;
            }
            return false;
        }
        binder = h->i64 == sf_eval && find_local(c, sf_eval) < 0;
    } else if (h && h->type == -RAY_SYM) {
        binder = h->i64 == sf_let || h->i64 == sf_times;
    } else if (h && h->type == RAY_LIST && h->len == 2) {
        ray_t **hs = (ray_t **)ray_data(h);
        binder = hs[0] && hs[0]->type == -RAY_SYM && hs[0]->i64 == sf_quote && hs[1] &&
                 hs[1]->type == -RAY_SYM && (hs[1]->i64 == sf_let || hs[1]->i64 == sf_times);
    }
    if (!binder) return binder_window(c, e, true, 0);
    for (int64_t i = 1; i < e->len; i++)   /* its arguments run before it */
        if (binder_window(c, es[i], true, 0)) return true;
    return false;
}

/* Before a return: each open scope's spill frame is popped, innermost
 * first. */
static void emit_spill_end(compiler_t *c, int32_t slot);
static void emit_spill_ends(compiler_t *c) {
    for (int32_t k = c->n_spill - 1; k >= 0; k--) emit_spill_end(c, c->spill_slots[k]);
}

/* The `do` forms in the lambda's tail position, from a body form that
 * is its last: a `do`'s last form and an `if`'s results are in tail
 * position too. */
static void collect_tail_dos(compiler_t *c, ray_t *e, int depth) {
    if (ray_stack_short()) { c->error = true; return; }   /* the tree walker runs it */
    while (e && e->type == RAY_LIST && e->len > 0 && depth < 64) {
        ray_t **es = (ray_t **)ray_data(e);
        ray_t *h = es[0];
        if (!h || h->type != -RAY_SYM || (h->attrs & ATTR_QUOTED)) return;
        if (h->i64 == sf_do && e->len >= 2) {
            if (c->n_tail_dos < (int32_t)(sizeof(c->tail_dos) / sizeof(c->tail_dos[0])))
                c->tail_dos[c->n_tail_dos++] = e;
            e = es[e->len - 1];
            depth++;
            continue;
        }
        if (h->i64 == sf_if && e->len >= 3) {
            int64_t items = e->len - 1;   /* (if c1 r1 c2 r2 ... else?) */
            for (int64_t i = 2; i < e->len; i += 2) collect_tail_dos(c, es[i], depth + 1);
            if (items % 2 == 1) collect_tail_dos(c, es[e->len - 1], depth + 1);
        }
        return;
    }
}

static bool is_tail_do(compiler_t *c, ray_t *ast) {
    for (int32_t i = 0; i < c->n_tail_dos; i++) if (c->tail_dos[i] == ast) return true;
    return false;
}

/* OP_CLEARENV over the slots [first, first + count). */
static void emit_clearenv(compiler_t *c, int32_t first, int32_t count) {
    /* a count is 1 to 255: 0 is a spill end's (emit_spill_end), and a
     * scope of more slots compiles no lambda, which runs on the tree
     * walker */
    if (count < 1 || count > 255) { c->error = true; return; }
    emit(c, OP_CLEARENV);
    emit(c, (uint8_t)first);
    emit(c, (uint8_t)count);
}

/* OP_CLEARENV of count 0: the scope whose spill slot is `slot` ends, or
 * starts again in a loop; its spill frame is popped and the slot emptied
 * (#2081). */
static void emit_spill_end(compiler_t *c, int32_t slot) {
    emit(c, OP_CLEARENV);
    emit(c, (uint8_t)slot);
    emit(c, 0);
}

/* (do expr1 expr2 ...).  A `do` that binds a name in its frame scopes it,
 * as the tree walker's `do` pushes a frame (#2060): a `let` there of a
 * name bound outside it takes a slot of its own, which hides the outer
 * one until the `do` ends; then its names are hidden in turn and their
 * slots released (cleared on entry too inside a loop, where the `do` runs
 * again).  A `do` that binds nothing, or that is in the lambda's tail
 * position, where no code of the frame runs after it, is inline. */
static void compile_sf_do(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    bool scoped = false, window = false;
    if (!is_tail_do(c, ast)) {
        for (int64_t i = 1; i < n && !scoped; i++) scoped = binds_in_frame(elems[i], 0);
        for (int64_t i = 1; i < n && !window; i++) window = binder_window(c, elems[i], false, 0);
        scoped |= window;
    }
    if (!scoped) {
        for (int64_t i = 1; i < n; i++) {
            if (i > 1) emit(c, OP_POP);
            compile_expr(c, elems[i]);
        }
        return;
    }
    int32_t base = c->n_locals, saved_base = c->scope_base;
    if (base >= 256) { c->error = true; return; }
    c->scope_base = base;
    int32_t entry = -1;
    if (c->loop_depth > 0) {
        if (window) emit_spill_end(c, base);   /* the spill slot, allocated below */
        entry = c->code_len;                   /* its count is patched at the end */
        emit_clearenv(c, base, 1);
    }
    int32_t spill = -1;
    if (window) {
        /* A window here may `let` any name in scope (#2081): the `do`'s
         * first slot is its spill slot, recording the frame that keeps
         * what the window's `let`s bound, the `do`'s bindings, for a name
         * with no slot inside the `do`.  A read here of a name with a slot
         * outside the `do` looks in that frame first (OP_LOADENVC). */
        spill = add_local(c, -1);
        if (spill < 0 || c->n_spill >= (int32_t)(sizeof(c->spill_slots) / sizeof(c->spill_slots[0]))) {
            c->error = true;
            return;
        }
        c->spill_slots[c->n_spill++] = spill;
    }
    for (int64_t i = 1; i < n; i++) {
        if (i > 1) emit(c, OP_POP);
        compile_expr(c, elems[i]);
    }
    int32_t count = c->n_locals - base;
    if (spill >= 0) {
        c->n_spill--;
        emit_spill_end(c, spill);
    }
    for (int32_t i = base; i < c->n_locals; i++) c->locals[i].sym_id = -1;   /* out of scope */
    if (count > 0) emit_clearenv(c, base, count);
    if (entry >= 0 && !c->error) {
        if (count > 0) {
            c->code[entry + 2] = (uint8_t)count;
        } else {   /* nothing to clear: a jump to the next instruction */
            c->code[entry] = OP_JMP;
            c->code[entry + 1] = 0;
            c->code[entry + 2] = 0;
        }
    }
    c->scope_base = saved_base;
}

/* (while cond body...) — the only backward branch the compiler
 * emits.  Body values are discarded (OP_POP each), and the form
 * yields null however many times it iterated, matching
 * ray_while_fn.  No scope is pushed: `let` in the body writes this
 * frame's local slot, so loop-carried state survives the pass
 * exactly as it does on the tree-walking path.
 *
 * Compiling the body inline — rather than letting this fall through
 * to the generic special-form path below — is what keeps `return`
 * working inside a loop: it reaches the sf_return case and unwinds
 * the lambda, instead of degrading to the tree walker's identity
 * `return` (issue 588). */
static void compile_sf_while(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    int32_t top = c->code_len;
    compile_expr(c, elems[1]);
    /* Truthiness belongs to the materialized value, not to the
     * non-NULL lazy handle containing it — same rule as sf_if. */
    emit(c, OP_FORCE);
    int32_t jmpf_pos = emit_jump(c, OP_JMPF);
    c->loop_depth++;
    for (int64_t i = 2; i < n; i++) {
        compile_expr(c, elems[i]);
        emit(c, OP_POP);
    }
    c->loop_depth--;
    emit_jump_back(c, top);
    patch_jump(c, jmpf_pos);
    int32_t idx = add_constant(c, RAY_NULL_OBJ);
    emit_const(c, idx);
}

/* (times n body...) — a counted loop, desugared onto the same
 * backward branch `while` uses.
 *
 * The count is evaluated ONCE into a hidden local slot, so the
 * bound is fixed on entry however the body mutates its source.
 * ray_times_norm_fn type-checks it and clamps a negative bound to
 * zero, which is what lets the per-pass test be a bare truthiness
 * check on the counter: 0 is falsy (is_truthy), everything else is
 * truthy, so the loop needs no comparison call and a negative bound
 * cannot run away.
 *
 * Both helpers are pushed as constant-pool objects rather than
 * resolved by name, so the loop's own arithmetic is invisible to
 * user code and immune to an override of `-` or `>`.  Private loop
 * slots are anonymous (-1), addressed only by index and never exported
 * into a name-keyed eval window.  Distinct slots must not collapse into
 * one binding when nested loops enter a dynamic special form.
 *
 * As with `while`, compiling the body inline is what keeps
 * `return` unwinding the enclosing lambda from inside the loop.
 *
 * The indexed form, (times [i n] body...), keeps the normalized
 * bound in a second hidden slot and stores bound - counter into
 * i's slot at the top of each pass, so the index comes from the
 * loop, never from i, and a body that rebinds i cannot steer it. */
static void compile_sf_times(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    int64_t iname = -1;
    ray_t *cexpr = elems[1];
    int32_t islot = -1, lslot = -1, idx_idx = -1;
    if (ray_times_binding(elems[1], &iname, &cexpr)) {
        if (ray_sym_is_reserved(iname) && !ray_sym_is_ipc_hook(iname)) {
            c->error = true;
            return;
        }
        ray_t *idx_fn = ray_fn_core_binary("times idx", RAY_FN_NONE, ray_times_idx_fn);
        if (!idx_fn || RAY_IS_ERR(idx_fn)) { c->error = true; return; }
        idx_idx = add_constant(c, idx_fn);
        ray_release(idx_fn);
        islot = let_slot(c, iname);
        lslot = add_local(c, -1);
        if (islot < 0 || lslot < 0 || c->error) { c->error = true; return; }
    }
    ray_t *norm_fn = ray_fn_core_unary("times norm", RAY_FN_NONE, ray_times_norm_fn);
    ray_t *dec_fn  = ray_fn_core_unary("times dec",  RAY_FN_NONE, ray_times_dec_fn);
    if (!norm_fn || RAY_IS_ERR(norm_fn) || !dec_fn || RAY_IS_ERR(dec_fn)) {
        if (norm_fn && !RAY_IS_ERR(norm_fn)) ray_release(norm_fn);
        if (dec_fn  && !RAY_IS_ERR(dec_fn))  ray_release(dec_fn);
        c->error = true;
        return;
    }
    int32_t norm_idx = add_constant(c, norm_fn);
    int32_t dec_idx  = add_constant(c, dec_fn);
    ray_release(norm_fn);
    ray_release(dec_fn);
    int32_t cslot = add_local(c, -1);
    if (cslot < 0 || c->error) { c->error = true; return; }

    /* counter = normalize(<count>), and bound = counter if indexed */
    emit_const(c, norm_idx);
    compile_expr(c, cexpr);
    emit(c, OP_CALL1);
    if (lslot >= 0) {
        emit(c, OP_DUP);
        emit(c, OP_STOREENV);
        emit(c, (uint8_t)lslot);
    }
    emit(c, OP_STOREENV);
    emit(c, (uint8_t)cslot);

    int32_t top = c->code_len;
    emit(c, OP_LOADENV);
    emit(c, (uint8_t)cslot);
    int32_t jmpf_pos = emit_jump(c, OP_JMPF);
    /* i = bound - counter */
    if (islot >= 0) {
        emit_const(c, idx_idx);
        emit(c, OP_LOADENV);
        emit(c, (uint8_t)lslot);
        emit(c, OP_LOADENV);
        emit(c, (uint8_t)cslot);
        emit(c, OP_CALL2);
        emit(c, OP_STOREENV);
        emit(c, (uint8_t)islot);
    }
    c->loop_depth++;
    for (int64_t i = 2; i < n; i++) {
        compile_expr(c, elems[i]);
        emit(c, OP_POP);
    }
    c->loop_depth--;
    /* counter = counter - 1 */
    emit_const(c, dec_idx);
    emit(c, OP_LOADENV);
    emit(c, (uint8_t)cslot);
    emit(c, OP_CALL1);
    emit(c, OP_STOREENV);
    emit(c, (uint8_t)cslot);
    emit_jump_back(c, top);
    patch_jump(c, jmpf_pos);
    int32_t null_idx = add_constant(c, RAY_NULL_OBJ);
    emit_const(c, null_idx);
}

/* (fn [params] body...) — a closure template compiled once here
 * and instantiated per evaluation (OP_MKCLOSURE); the dynamic
 * eval below is the fallback when the literal cannot compile. */
static void compile_sf_fn(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    if (compile_fn_template(c, ast)) return;
    if (c->error) return;
    /* The literal captures the window, which binds the locals it
     * mentions and nothing a caller of this frame had in scope. */
    bool refs = c->n_spill > 0 || ast_refs_locals(c, ast);   /* the spill slots too */
    int32_t nsyms = window_len(c, refs ? c->n_locals : 0);
    ray_t *syms = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
    if (!syms || RAY_IS_ERR(syms)) { c->error = true; return; }
    syms->type = RAY_I64;
    syms->len = nsyms;
    int64_t *ids = (int64_t*)ray_data(syms);
    for (int32_t i = 0; i < nsyms; i++)
        ids[i] = window_sym(c, i);
    int32_t syms_idx = add_constant(c, syms);
    ray_release(syms);
    if (c->error) return;
    emit_const(c, syms_idx);
    emit(c, OP_SCOPE_EVAL);
    int32_t idx = add_constant(c, ast);
    emit_const(c, idx);
    emit(c, OP_CALLD);
    emit(c, 0);
    emit_const(c, syms_idx);
    emit(c, OP_SCOPE_END);
}

/* (try body handler) — compile to OP_TRAP/OP_TRAP_END.  A handler that
 * is a plain value (ray_try_handler_is_value) gets OP_TRAPV, whose trap
 * pushes no error value: the handler code is the value alone. */
static void compile_sf_try(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    bool value = ray_try_handler_is_value(elems[2]);
    /* Reserve a hidden local for err_val */
    int32_t err_slot = value ? -1 : add_local(c, -1);
    if (!value && err_slot < 0) { c->error = true; return; }

    int32_t trap_pos = emit_jump(c, value ? OP_TRAPV : OP_TRAP);
    c->trap_depth++;
    compile_expr(c, elems[1]);       /* body */
    c->trap_depth--;
    emit(c, OP_TRAP_END);
    int32_t jmp_pos = emit_jump(c, OP_JMP);
    patch_jump(c, trap_pos);         /* handler starts here */
    if (value) {
        compile_expr(c, elems[2]);   /* the fallback value */
        patch_jump(c, jmp_pos);
        return;
    }
    /* err_val is on stack (pushed by vm_error_cleanup).
     * Stash it, compile handler fn, reload err_val, call. */
    emit(c, OP_STOREENV);
    emit(c, (uint8_t)err_slot);
    compile_expr(c, elems[2]);       /* handler (fn or fallback value) */
    emit(c, OP_LOADENV);
    emit(c, (uint8_t)err_slot);
    emit(c, OP_TRYH);                /* callable → call(err); else value */
    patch_jump(c, jmp_pos);          /* end */
}

/* (return) | (return x) — early exit from enclosing compiled
 * lambda. (return) pushes RAY_NULL_OBJ explicitly because
 * OP_RET takes top-of-stack as the result; if (return) sits
 * inside an outer expression that has already pushed values
 * (e.g. (+ 1 (return))), relying on OP_RET's stack-empty
 * fallback would return a stale value. */
static void compile_sf_return(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n) {
    if (n == 2) {
        compile_expr(c, elems[1]);
    } else {
        int32_t idx = add_constant(c, RAY_NULL_OBJ);
        emit_const(c, idx);
    }
    for (int32_t i = 0; i < c->trap_depth; i++)
        emit(c, OP_TRAP_END);
    emit_spill_ends(c);
    emit(c, OP_RET);
}

/* The window plan of a dynamic form whose text leaves a local of the frame
 * unnamed (#2757): a list of the window binding only the locals the text
 * names and the whole window `syms`.  OP_SCOPE_EVAL binds the first and
 * links the frame to the second, so a builtin that reaches a name given
 * at run time (eval, resolve, alter, insert, update, delete, upsert, env,
 * a call through a symbol) binds the rest when it runs
 * (ray_env_widen_windows): only such a call sees the unnamed locals, and
 * text written in place by the query's planner, whose free names are the
 * globals', does not.  NULL when the text names every local, or names eval
 * or resolve, which read names at run time: the whole window then; an
 * error out of memory. */
static ray_t *window_plan(compiler_t *c, ray_t *ast, ray_t *syms) {
    int32_t nsyms = (int32_t)syms->len;
    const int64_t *ids = (const int64_t*)ray_data(syms);
    uint8_t named[256] = {0};
    bool dyn = false;
    ast_mark_locals(c, ast, named, &dyn);
    bool unnamed = false;
    for (int32_t i = 0; i < c->n_locals && i < nsyms && !unnamed; i++)
        unnamed = !named[i] && c->locals[i].sym_id >= 0 && ids[i] >= -1;
    if (!unnamed || dyn) return NULL;
    ray_t *narrow = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
    ray_t *plan = ray_list_new(2);
    if (!narrow || RAY_IS_ERR(narrow) || !plan || RAY_IS_ERR(plan)) {
        if (narrow && !RAY_IS_ERR(narrow)) ray_release(narrow);
        if (plan && !RAY_IS_ERR(plan)) ray_release(plan);
        return ray_error("oom", NULL);
    }
    narrow->type = RAY_I64;
    narrow->len = nsyms;
    int64_t *nids = (int64_t*)ray_data(narrow);
    for (int32_t i = 0; i < nsyms; i++)
        nids[i] = i < c->n_locals && !named[i] && c->locals[i].sym_id >= 0 && ids[i] >= -1 ? -1 : ids[i];
    ray_t **pl = (ray_t**)ray_data(plan);
    pl[0] = narrow;
    pl[1] = syms; ray_retain(syms);
    plan->len = 2;
    return plan;
}

/* Unrecognized special form: dynamic eval on the entire form.  The
 * special form re-evaluates its argument ASTs via the tree walker,
 * which resolves names through scope frames + globals and cannot
 * see this frame's local slots — so materialize the locals known
 * at this point (plus self) into a scope frame around the eval,
 * and sync any let-updates back into the slots afterwards. */
static void compile_dyn_form(compiler_t *c, ray_t *ast, bool all_locals) {
    /* The window binds the locals the form mentions (none in the
     * common globals-only case) and marks where the text's scope
     * ends: a function the text calls, or a window of whoever called
     * this frame, sees none of them (OP_SCOPE_EVAL).  A local the text
     * does not name is bound only when a builtin that reaches a name given
     * at run time runs in the window (window_plan): a query's planner
     * writes a helper's body into the text, whose free names are the
     * globals', and a local of such a name bound up front would capture
     * them (#2757). */
    bool refs = all_locals || ast_refs_locals(c, ast);
    int32_t nsyms = window_len(c, refs ? c->n_locals : 0);
    ray_t *syms = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
    if (!syms || RAY_IS_ERR(syms)) { c->error = true; return; }
    syms->type = RAY_I64;
    syms->len  = nsyms;
    int64_t *ids = (int64_t*)ray_data(syms);
    for (int32_t i = 0; i < nsyms; i++)
        ids[i] = window_sym(c, i);   /* slot i <-> ids[i] */
    ray_t *plan = refs && !all_locals ? window_plan(c, ast, syms) : NULL;
    if (plan && RAY_IS_ERR(plan)) { ray_release(syms); c->error = true; return; }
    int32_t syms_idx = add_constant(c, syms);
    ray_release(syms);
    int32_t plan_idx = plan ? add_constant(c, plan) : syms_idx;
    if (plan) ray_release(plan);
    if (c->error) return;

    emit_const(c, plan_idx);
    emit(c, OP_SCOPE_EVAL);
    int32_t idx = add_constant(c, ast);
    emit_const(c, idx);
    emit(c, OP_CALLD);
    emit(c, 0);
    emit_const(c, syms_idx);
    emit(c, OP_SCOPE_END);
}

/* compile_call's callee lookup: the value head names now, recorded in the
 * dependency list when the code is cached against it. */
static ray_t *call_head_fn(compiler_t *c, ray_t *head) {
    ray_t *fn = c->dynamic_globals ? ray_env_get_global(head->i64) : ray_env_get_compiled(head->i64);
    if (c->deps && !c->dynamic_globals) {
        /* Only a builtin shapes the code (baked, a special form, the
         * call opcode); any other value is called through OP_CALLF. */
        bool builtin = fn && (fn->type == RAY_UNARY || fn->type == RAY_BINARY || fn->type == RAY_VARY);
        int64_t pair[2] = { head->i64, builtin ? (int64_t)(uintptr_t)fn : 0 };
        for (int k = 0; k < 2 && !c->error; k++) {
            /* a failed append leaves c->deps, released with the compiler
             * (#1857); its error is freed (#1865) */
            ray_t* nd = ray_vec_append(c->deps, &pair[k]);
            if (!nd || RAY_IS_ERR(nd)) { ray_error_free(nd); c->error = true; }
            else c->deps = nd;
        }
    }
    return fn;
}

/* Whether a call head may give a symbol when it runs: a quoted symbol, a
 * dotted path or an expression other than a lambda literal.  A plain name
 * may hold one, which the call refuses (#2012). */
static bool symbol_head_possible(ray_t *head) {
    if (head->type == -RAY_SYM)
        return (head->attrs & ATTR_QUOTED) || ray_sym_is_dotted(head->i64);
    if (head->type != RAY_LIST || head->len == 0) return false;
    ray_t *h0 = ((ray_t **)ray_data(head))[0];
    return !(h0 && h0->type == -RAY_SYM && !(h0->attrs & ATTR_QUOTED) && h0->i64 == sf_fn);
}

/* The window an `eval` or `resolve` call runs in: every local of this
 * frame.  -1 with c->error set when it cannot be built. */
static int32_t eval_window_syms(compiler_t *c) {
    /* With no locals too: the window still marks where the text's
     * scope ends, so a caller's window below it stays hidden. */
    int32_t nsyms = window_len(c, c->n_locals);
    ray_t *syms = ray_alloc((size_t)(nsyms > 0 ? nsyms : 1) * sizeof(int64_t));
    if (!syms || RAY_IS_ERR(syms)) { c->error = true; return -1; }
    syms->type = RAY_I64;
    syms->len  = nsyms;
    int64_t *ids = (int64_t*)ray_data(syms);
    for (int32_t i = 0; i < nsyms; i++) ids[i] = window_sym(c, i);
    int32_t idx = add_constant(c, syms);
    ray_release(syms);
    return c->error ? -1 : idx;
}

/* A call head whose name holds a builtin now: OP_LOADB, which pushes that
 * builtin while the name still holds it and checks the name again once a
 * global that held a builtin is rebound (g_builtin_epoch).  The site's
 * stamp starts at 0, which no epoch is, so its first run checks.  The
 * builtin and the name are constants as well: the pool keeps the builtin
 * alive, and pmap's purity check sees what the name is bound to.
 * The site is {stamp, builtin, name, form, window, end}: the last three,
 * filled by patch_baked_form once the call is compiled, are read only when
 * the name was rebound to a special form (#3545).  Returns the site's
 * constant, -1 on error. */
static int32_t emit_baked_head(compiler_t *c, ray_t *fn, ray_t *head) {
    add_constant(c, head);
    add_constant(c, fn);
    if (c->error) return -1;
    ray_t *site = ray_vec_new(RAY_I64, 6);
    if (!site || RAY_IS_ERR(site)) { ray_error_free(site); c->error = true; return -1; }
    site->len = 6;
    int64_t *sd = (int64_t *)ray_data(site);
    sd[0] = 0;
    sd[1] = (int64_t)(uintptr_t)fn;
    sd[2] = head->i64;
    sd[3] = -1;   /* no form: OP_LOADB pushes what the name holds */
    sd[4] = -1;
    sd[5] = -1;
    int32_t idx = add_constant(c, site);
    ray_release(site);
    if (c->error) return -1;
    if (idx < 256) {
        emit(c, OP_LOADB);
        emit(c, (uint8_t)idx);
    } else {
        emit(c, OP_LOADB_W);
        emit(c, (uint8_t)(idx >> 8));
        emit(c, (uint8_t)(idx & 0xFF));
    }
    return idx;
}

/* A baked call fully compiled, its end at c->code_len: the site keeps the
 * form, the window of this frame's locals the call sees (`win`, a
 * constant, -1 for none) and where the code goes on, for the name rebound
 * to a special form, which then takes the whole form as written, as at
 * the top level (vm_baked_form, #3545).  The form is added past every
 * constant the call uses, so no one-byte index moves. */
static void patch_baked_form(compiler_t *c, int32_t site_idx, ray_t *ast, int32_t win) {
    int32_t ast_idx = add_constant(c, ast);
    if (c->error) return;
    int64_t *sd = (int64_t *)ray_data(c->consts[site_idx]);
    sd[3] = ast_idx;
    sd[4] = win;
    sd[5] = c->code_len;
}

/* compile_call's call opcode, once the callee and the arguments are on
 * the stack. */
static void emit_call_op(compiler_t *c, ray_t *fn, bool baked, int64_t argc) {
    bool emitted = false;
    if (fn && !baked && c->dynamic_globals) {
        /* A closure body resolved the callee above (OP_RESOLVE); while
         * the name holds a builtin of the kind it holds now, the call
         * takes the fast path, and the general call otherwise. */
        if (fn->type == RAY_UNARY && argc == 1)      { emit(c, OP_CALL1R); emit(c, 1); emitted = true; }
        else if (fn->type == RAY_BINARY && argc == 2) { emit(c, OP_CALL2R); emit(c, 2); emitted = true; }
        else if (fn->type == RAY_VARY)                { emit(c, OP_CALLNR); emit(c, (uint8_t)argc); emitted = true; }
    }
    if (!emitted && fn && (baked || fn->type == RAY_LAMBDA)) {
        /* A baked head was loaded by OP_LOADB, which pushes whatever the
         * name holds once it is rebound: the call checks the kind. */
        switch (fn->type) {
        case RAY_UNARY:
            if (argc == 1) { emit(c, OP_CALL1); emitted = true; }
            break;
        case RAY_BINARY:
            if (argc == 2) { emit(c, OP_CALL2); emitted = true; }
            break;
        case RAY_VARY:
            emit(c, OP_CALLN);
            emit(c, (uint8_t)argc);
            emitted = true;
            break;
        case RAY_LAMBDA:
            emit(c, OP_CALLF);
            emit(c, (uint8_t)argc);
            emitted = true;
            break;
        default:
            break;
        }
    }
    if (!emitted) {
        emit(c, OP_CALLF);
        emit(c, (uint8_t)argc);
    }
}

/* A function call: the arm of compile_list for everything that is not a
 * special form it compiles inline. */
static void compile_call(compiler_t *c, ray_t *ast, ray_t **elems, int64_t n,
                         ray_t *head, bool head_local) {
    /* Self-recursive call: emit OP_CALLS (lean frame reuse, no fn object) */
    if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) && !head_local &&
        head->i64 == sf_self) {
        int64_t argc = n - 1;
        if (argc > 64) { c->error = true; return; }
        for (int64_t i = 1; i < n; i++)
            compile_expr(c, elems[i]);
        emit(c, OP_CALLS);
        emit(c, (uint8_t)argc);
        return;
    }

    /* Look up head at compile time to determine call type */
    ray_t *fn = NULL;
    if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) && !head_local) {
        fn = call_head_fn(c, head);
        if (c->error) return;
    }

    /* An unrecognized special form: dynamic eval on the whole form. */
    if (fn && (fn->attrs & RAY_FN_SPECIAL_FORM)) {
        /* A mutator's target may be a computed symbol, not a literal mention
         * of the local. Its eval window must still expose the current frame. */
        /* resolve reached through a global that holds it reads a name given
         * at run time: the whole window, as by its own name (#2785) */
        compile_dyn_form(c, ast, ray_fn_is_local_mutator(fn) ||
                                 (void*)(uintptr_t)fn->i64 == (void*)ray_resolve_fn);
        return;
    }

    /* `(count (select {...}))`, `(first (select {...}))` and
     * `(take (select {...}) n)`: the tree walker counts the select's rows
     * off its selection, or runs it with take: (ray_try_count_select_expr,
     * ray_try_select_head_expr), without gathering what is not used;
     * compiled, the select would gather every column of every row.  The
     * whole form is evaluated dynamically, as the select alone would be. */
    bool sel_arg_form = fn &&
        ((n == 2 && fn->type == RAY_UNARY &&
          ((ray_unary_fn)(uintptr_t)fn->i64 == ray_count_fn ||
           (ray_unary_fn)(uintptr_t)fn->i64 == ray_first_fn)) ||
         (n == 3 && fn->type == RAY_BINARY &&
          (ray_binary_fn)(uintptr_t)fn->i64 == ray_take_fn));
    if (sel_arg_form && elems[1] && elems[1]->type == RAY_LIST && ray_len(elems[1]) == 2) {
        /* only the select builtin: not a local of that name, nor a global
         * rebound to a function or another special form (the shortcut runs
         * ray_select itself) */
        ray_t **sel = (ray_t**)ray_data(elems[1]);
        if (sel[0] && sel[0]->type == -RAY_SYM && !(sel[0]->attrs & ATTR_QUOTED) &&
            sel[0]->i64 == sf_select && find_local(c, sf_select) < 0 &&
            sel[1] && sel[1]->type == RAY_DICT) {
            ray_t *sfn = call_head_fn(c, sel[0]);
            if (c->error) return;
            if (sfn && sfn->type == RAY_VARY &&
                (ray_vary_fn)(uintptr_t)sfn->i64 == ray_select) {
                compile_dyn_form(c, ast, false);
                return;
            }
        }
    }

    /* `eval` and `resolve` read names from text at run time: the tree
     * walker that serves them resolves through the scope frames, so the
     * call runs inside a window that binds this frame's locals, captures
     * included, the way a dynamic special form does. */
    int32_t dyn_syms_idx = -1;
    if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) && !head_local &&
        (head->i64 == sf_eval || head->i64 == sf_resolve)) {
        dyn_syms_idx = eval_window_syms(c);
        if (c->error) return;
    }

    /* General function call: compile head, args, then dispatch.
     * If head resolved to a builtin at compile time, emit LOADCONST
     * instead of RESOLVE to skip the runtime hash lookup; a closure body
     * resolves at call time instead (dynamic_globals). */
    bool baked = fn && !c->dynamic_globals &&
                 (fn->type == RAY_UNARY || fn->type == RAY_BINARY || fn->type == RAY_VARY);
    int32_t site_idx = -1;
    if (baked) {
        site_idx = emit_baked_head(c, fn, head);
        if (c->error) return;
    } else if (!fn && head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) &&
               !head_local && find_local(c, head->i64) < 0 &&
               !ray_sym_is_dotted(head->i64) && head->i64 != sf_self) {
        /* A name bound nowhere now: resolved when the call runs, where it
         * may name a query-only builtin, which only a call head reaches. */
        int32_t idx = add_constant(c, head);
        if (c->error) return;
        emit(c, OP_RESOLVEH);
        emit(c, (uint8_t)(idx >> 8));
        emit(c, (uint8_t)(idx & 0xFF));
    } else {
        compile_expr(c, head);
    }
    /* A head that is not a plain name (a quoted symbol, a dotted path, a
     * computed expression) may give a symbol, which names the function
     * the call makes, as on the tree walker (#2026).  OP_SYMHEAD checks
     * the head before any argument runs, since a symbol may name a special
     * form, which takes its arguments as written.  A name holding a symbol
     * is refused instead (#2012), and a name or a lambda literal head pays
     * nothing. */
    int32_t sh_pos = -1, sh_win = -1;
    if (symbol_head_possible(head)) {
        int32_t ast_idx = add_constant(c, ast);
        if (c->error) return;
        emit(c, OP_SYMHEAD);
        emit(c, (uint8_t)(ast_idx >> 8));
        emit(c, (uint8_t)(ast_idx & 0xFF));
        sh_win = c->code_len;   /* the window: every local the arguments leave */
        emit(c, 0);
        emit(c, 0);
        sh_pos = c->code_len;
        emit(c, 0);
        emit(c, 0);
    }
    int64_t argc = n - 1;
    if (argc > 64) { c->error = true; return; }
    for (int64_t i = 1; i < n; i++)
        compile_expr(c, elems[i]);
    if (sh_win >= 0) {
        int32_t win = eval_window_syms(c);
        if (c->error) return;
        c->code[sh_win] = (uint8_t)(win >> 8);
        c->code[sh_win + 1] = (uint8_t)(win & 0xFF);
    }

    /* Record call-site span so errors point to the call expression, not the last arg */
    EMIT_DBG(c, ast);

    /* The window opens after the arguments, so their code runs in this
     * frame (a `let` or a `return` there is the frame's), and closes right
     * after the call. */
    if (dyn_syms_idx >= 0) {
        emit_const(c, dyn_syms_idx);
        emit(c, OP_SCOPE_EVAL);
    }

    /* A name head, against the call opcode: compiled code that finds the
     * name holding a symbol names it in the error (#2012), a baked head's
     * name too once it is rebound.  A dotted path keeps the plain error. */
    if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) &&
        !ray_sym_is_dotted(head->i64)) {
        /* what the name is to this body (RAY_BC_HEAD_*): a builtin wins
         * over a query's column of its name, never over a parameter or a
         * `let`, and over a capture only of a column (#2072) */
        int32_t hs = find_local(c, head->i64);
        int64_t kind = hs < 0 ? RAY_BC_HEAD_NAME
                     : hs >= c->n_fixed && hs < c->n_caps_end &&
                       !((c->let_slots[hs >> 6] >> (hs & 63)) & 1) ? RAY_BC_HEAD_CAPTURE
                     : RAY_BC_HEAD_LOCAL;
        head_append(c, c->code_len, head->i64 | (kind << 32));
    }
    /* any other call may reach eval or resolve through what its head holds
     * when it runs: the window it then opens (#2785) */
    int32_t call_win = dyn_syms_idx;
    if (dyn_syms_idx < 0 && argc >= 1) {
        win_append(c, c->code_len);
        if (c->wins_obj && c->wins_obj->len >= 2 &&
            ((int64_t *)ray_data(c->wins_obj))[c->wins_obj->len - 2] == c->code_len)
            call_win = (int32_t)((int64_t *)ray_data(c->wins_obj))[c->wins_obj->len - 1];
    }
    emit_call_op(c, fn, baked, argc);
    if (dyn_syms_idx >= 0) {
        emit_const(c, dyn_syms_idx);
        emit(c, OP_SCOPE_END);
    }
    if (sh_pos >= 0) patch_jump(c, sh_pos);
    if (site_idx >= 0) patch_baked_form(c, site_idx, ast, call_win);
}

/* A dotted name whose head is a local: load the head as the name alone
 * would load, then walk the remaining segments (OP_PATHGET: the walk the
 * tree walker applies past a head, a head holding null included).  False, emitting nothing, when a
 * later segment names a local too: compile_dotted_bound walks it with
 * that local as the segment's binding. */
static bool compile_dotted_local(compiler_t *c, ray_t *ast) {
    const int64_t *segs = NULL;
    int n = ray_sym_segs(ast->i64, &segs);
    if (n < 2 || find_local(c, segs[0]) < 0) return false;
    for (int i = 1; i < n; i++)
        if (find_local(c, segs[i]) >= 0) return false;
    ray_t *head = ray_sym(segs[0]);
    if (!head || RAY_IS_ERR(head)) { c->error = true; return true; }
    compile_expr(c, head);
    ray_release(head);
    int32_t idx = add_constant(c, ast);
    if (c->error) return true;
    emit(c, OP_PATHGET);
    emit(c, (uint8_t)(idx >> 8));
    emit(c, (uint8_t)(idx & 0xFF));
    return true;
}

/* Whether a read of `id` here must look in an open `do`'s spill frame
 * (#2081): a slot of the name lies outside a `do` whose window may bind
 * it, the `do`'s binding then, which that frame keeps. */
static bool reads_do_spill(compiler_t *c, int64_t id) {
    if (c->n_spill <= (c->spill_fn ? 1 : 0)) return false;
    int32_t top = c->spill_slots[c->n_spill - 1];
    for (int32_t i = 0; i < top; i++)
        if (c->locals[i].sym_id == id) return true;
    return false;
}

/* OP_LOADENVC of a name: the first bound of its visible slots, innermost
 * first, and of the spill frames of the open `do`s (reads_do_spill) at
 * their spill slots, else the global; with sym_id given as -1 - name,
 * else nothing (an empty slot, as a closure captures one). */
static void compile_shadowed_load(compiler_t *c, int64_t sym_id) {
    int64_t name = sym_id < 0 ? -1 - sym_id : sym_id;   /* a capture's: nothing when none is bound */
    int32_t first_do = c->spill_fn ? 1 : 0, len = 1;
    for (int32_t i = 0; i < c->n_locals; i++) len += c->locals[i].sym_id == name;
    if (c->n_spill > first_do) len += c->n_spill - first_do;
    ray_t *spec = ray_vec_new(RAY_I64, len);
    if (!spec || RAY_IS_ERR(spec)) { c->error = true; return; }
    int64_t *ids = (int64_t *)ray_data(spec);
    ids[0] = sym_id;
    int32_t k = 1, d = c->n_spill - 1;
    for (int32_t i = c->n_locals - 1; i >= 0; i--) {
        if (d >= first_do && c->spill_slots[d] == i) { ids[k++] = 256 + i; d--; continue; }
        if (c->locals[i].sym_id == name) ids[k++] = c->locals[i].slot;
    }
    spec->len = k;
    int32_t idx = add_constant(c, spec);
    ray_release(spec);
    if (c->error) return;
    emit(c, OP_LOADENVC);
    emit(c, (uint8_t)(idx >> 8));
    emit(c, (uint8_t)(idx & 0xFF));
}

/* A dotted name a segment of which, past the first, names a local
 * (#2559): the head loaded as the name alone loads when it is a local,
 * each such segment's local as a closure's capture loads it (nothing while
 * none of its slots is bound), then OP_PATHGETB walks the name with those
 * as the segments' bindings, a container's member and a column first, as
 * the tree walker's walk does.  No frame is opened for it.  False,
 * emitting nothing, when no segment past the first names a local or more
 * do than OP_PATHGETB binds. */
static bool compile_dotted_bound(compiler_t *c, ray_t *ast) {
    const int64_t *segs = NULL;
    int n = ray_sym_segs(ast->i64, &segs);
    if (n < 2) return false;
    int64_t at[PATHGETB_MAX];
    int nb = 0;
    for (int i = 1; i < n; i++) {
        if (find_local(c, segs[i]) < 0) continue;
        if (nb == PATHGETB_MAX) return false;
        at[nb++] = i;
    }
    if (nb == 0) return false;
    bool head = find_local(c, segs[0]) >= 0;
    ray_t *spec = ray_vec_new(RAY_I64, 2 + nb);
    if (!spec || RAY_IS_ERR(spec)) { c->error = true; return true; }
    int64_t *sp = (int64_t *)ray_data(spec);
    sp[0] = ast->i64;
    sp[1] = head;
    for (int k = 0; k < nb; k++) sp[2 + k] = at[k];
    spec->len = 2 + nb;
    if (head) {
        ray_t *h = ray_sym(segs[0]);
        if (!h || RAY_IS_ERR(h)) { ray_release(spec); c->error = true; return true; }
        compile_expr(c, h);
        ray_release(h);
    }
    for (int k = 0; k < nb; k++) {
        /* a parameter's slot, always bound and the name's only one: read
         * as the name alone reads it */
        int64_t nm = segs[at[k]];
        int32_t slot = find_local(c, nm), nvis = 0;
        for (int32_t i = 0; i < c->n_locals; i++) nvis += c->locals[i].sym_id == nm;
        if (slot >= 0 && slot < c->n_fixed && nvis == 1 && !(c->n_spill > 0 && reads_do_spill(c, nm))) {
            emit(c, OP_LOADENV);
            emit(c, (uint8_t)slot);
        } else compile_shadowed_load(c, -1 - nm);
    }
    int32_t idx = add_constant(c, spec);
    ray_release(spec);
    if (c->error) return true;
    emit(c, OP_PATHGETB);
    emit(c, (uint8_t)(idx >> 8));
    emit(c, (uint8_t)(idx & 0xFF));
    return true;
}

/* ── Compile a list (special form or function call) ── */
/* compile_list dispatches each special form to a function of its own
 * rather than compiling them all in one body.  The arms recurse into
 * compile_expr, and an unoptimized build gives a function one frame for
 * every local of every arm: a single compile_list took 4.7 KB per level
 * under ASan, so an if chain nested within the 2048-level depth guard
 * overflowed an 8 MB stack.  Split, each nesting level carries only the
 * frame of the arm it passes through, and the guard in compile_expr also
 * stops short of the end of the thread's stack, whatever a level costs. */
static void compile_list(compiler_t *c, ray_t *ast) {
    if (c->error) return;
    EMIT_DBG(c, ast);
    int64_t n = ray_len(ast);
    if (n == 0) { c->error = true; return; }
    ray_t **elems = (ray_t **)ray_data(ast);
    ray_t *head = elems[0];

    init_sf_syms();

    /* A local (parameter, let or capture) named like a special form or a
     * builtin is the callee, as it is on the tree walker, where the name
     * resolves through the scope frames first. */
    bool head_local = head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) &&
                      (find_local(c, head->i64) >= 0 ||
                       /* `d.f` with d a local: the callee is read through d */
                       (ray_sym_is_dotted(head->i64) && sym_is_local_ref(c, head->i64)));

    /* Check for special forms by name (name ref = unflagged default) */
    if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) && !head_local) {
        int64_t sym_id = head->i64;

        if (sym_id == sf_set && n == 3) { compile_sf_set(c, ast, elems, n); return; }
        if (sym_id == sf_let && n == 3) { compile_sf_let(c, ast, elems, n); return; }
        if (sym_id == sf_if && n >= 3) { compile_if_chain(c, ast, elems + 1, n - 1); return; }
        if (sym_id == sf_do && n >= 2) { compile_sf_do(c, ast, elems, n); return; }
        if (sym_id == sf_while && n >= 2) { compile_sf_while(c, ast, elems, n); return; }
        if (sym_id == sf_times && n >= 2) { compile_sf_times(c, ast, elems, n); return; }
        if (sym_id == sf_fn && n >= 3) { compile_sf_fn(c, ast, elems, n); return; }
        if (sym_id == sf_try && n == 3) { compile_sf_try(c, ast, elems, n); return; }
        if (sym_id == sf_return && (n == 1 || n == 2)) { compile_sf_return(c, ast, elems, n); return; }
    }

    compile_call(c, ast, elems, n, head, head_local);
}

/* ── Compile expression ── */
/* The compiler recurses once per nesting level.  The guard is two bounds:
 * at most 2048 levels, and never past the thread's stack reserve
 * (ray_stack_short), whatever a level costs in this build and however
 * small this thread's stack.  The capture walk (ast_collect_syms_at)
 * recurses per level too and gives up at the reserve as well.  A body
 * past either is left to the tree walker. */
#define COMPILE_MAX_DEPTH 2048
static void compile_expr_at(compiler_t *c, ray_t *ast);
static void compile_expr(compiler_t *c, ray_t *ast) {
    if (c->error) return;
    if (++c->depth > COMPILE_MAX_DEPTH || ray_stack_short()) {
        c->error = true; c->depth--; return;
    }
    compile_expr_at(c, ast);
    c->depth--;
}
static void compile_expr_at(compiler_t *c, ray_t *ast) {
    if (c->error) return;
    if (!ast || RAY_IS_ERR(ast)) return;
    EMIT_DBG(c, ast);

    if (ray_is_atom(ast)) {
        if (ast->type == -RAY_SYM && !(ast->attrs & ATTR_QUOTED)) {
            /* The tree walker treats bare `null` as the singleton value, not
             * an environment lookup.  Compiled lambdas must do the same;
             * otherwise any branch returning null fails with a name error. */
            init_sf_syms();
            if (ast->i64 == sf_null) {
                emit_const(c, add_constant(c, RAY_NULL_OBJ));
                return;
            }
            int32_t slot = find_local(c, ast->i64);
            int32_t nvis = 0;
            if (slot >= c->n_fixed)
                for (int32_t i = 0; i < c->n_locals; i++) nvis += c->locals[i].sym_id == ast->i64;
            if (nvis > 1 || (slot >= 0 && c->n_spill > 0 && reads_do_spill(c, ast->i64))) {
                /* A nested `do`'s `let` hides an outer slot of the name
                 * (#2060); before it runs, the outer one is seen.  So does
                 * a `let` in a `do`'s window, kept in its spill frame. */
                compile_shadowed_load(c, ast->i64);
            } else if (slot >= 0 && slot < c->n_fixed) {
                emit(c, OP_LOADENV);
                emit(c, (uint8_t)slot);
            } else if (slot >= 0) {
                /* A `let` slot may still be empty when its `let` has not
                 * run; the tree walker then finds the global of that name
                 * (or raises a name error), so the load falls back to it. */
                int32_t idx = add_constant(c, ast);
                emit(c, OP_LOADENVG);
                emit(c, (uint8_t)slot);
                emit(c, (uint8_t)(idx >> 8));
                emit(c, (uint8_t)(idx & 0xFF));
            } else if (ray_sym_is_dotted(ast->i64) && sym_is_local_ref(c, ast->i64)) {
                /* A member of a local dictionary must resolve through this
                 * frame, not a same-named global root: read the head's slot
                 * and walk the rest, or evaluate the name in a window. */
                if (!compile_dotted_local(c, ast) && !compile_dotted_bound(c, ast))
                    compile_dyn_form(c, ast, true);
            } else if (ast->i64 == sf_self) {
                /* `self` as a value is the running lambda, as the tree
                 * walker binds it in every call frame. */
                emit(c, OP_LOADSELF);
            } else {
                int32_t idx = add_constant(c, ast);
                if (idx < 256) {
                    emit(c, OP_RESOLVE);
                    emit(c, (uint8_t)idx);
                } else {
                    emit(c, OP_RESOLVE_W);
                    emit(c, (uint8_t)(idx >> 8));
                    emit(c, (uint8_t)(idx & 0xFF));
                }
            }
            return;
        }
        int32_t idx = add_constant(c, ast);
        emit_const(c, idx);
        return;
    }

    if (ast->type != RAY_LIST) {
        /* A dict literal with a repeated key is refused when it is
         * evaluated (#2607): the tree walker raises that at run time. */
        if (ast->type == RAY_DICT) {
            ray_t *bad = ray_dict_keys_check(((ray_t**)ray_data(ast))[0], "dict");
            if (bad) { ray_error_free(bad); compile_dyn_form(c, ast, false); return; }
        }
        int32_t idx = add_constant(c, ast);
        emit_const(c, idx);
        return;
    }

    if (ray_len(ast) == 0) {
        int32_t idx = add_constant(c, ast);
        emit_const(c, idx);
        return;
    }

    compile_list(c, ast);
}

/* ── Public API ── */
/* A closure compiles only when its captures have the shape the compiled
 * loads assume: SYM keys and a LIST of values of the same length.  Anything
 * else (a deserialized closure with a typed value vector, say) stays on the
 * tree walker, whose capture binding reports the type error. */
static bool closure_shape_ok(ray_t *closure) {
    if (!closure) return true;
    if (closure->type != RAY_DICT) return false;
    ray_t *keys = ray_dict_keys(closure);
    ray_t *vals = ray_dict_vals(closure);
    return keys && vals && keys->type == RAY_SYM && vals->type == RAY_LIST && keys->len == vals->len;
}

/* Every symbol id mentioned anywhere in `ast` (atoms, sym vectors, lists,
 * dicts), appended to the I64 vector *out without duplicates.  *dynamic is
 * set when the text mentions `eval` / `resolve`, or a mutator with a
 * computed target, which can reach a name that is not spelled out. */
static bool ast_collect_syms_at(ray_t *ast, ray_t **out, bool *dynamic, ray_t **heads, int depth,
                                int64_t *weight, bool stop, int64_t *nodes);
/* May the head of a call with `len` elements be insert or alter when it
 * is compiled?  The literal names, and a global bound to either at compile
 * time (an alias such as (set ins insert), which compile_call resolves by
 * value).  A local, a parameter or a name unbound here is an ordinary
 * callee: a mutator reached through one resolves its target as a global,
 * as on `dev`. */
static bool head_may_mutate(ray_t *head, int64_t len) {
    if (!head || head->type != -RAY_SYM || (head->attrs & ATTR_QUOTED))
        return false;
    if (head->i64 == sf_alter || head->i64 == sf_insert) return true;
    if (len < 3) return false;
    return ray_fn_is_local_mutator(ray_env_get_global(head->i64));
}
/* The nodes a walk for a closure's names visits at most.  A large constant
 * is one node however many bytes it holds; only text shared over and over
 * (a list nested in itself 2^22 times, say) reaches the budget, and the
 * caller then treats the names as unknown and binds every capture. */
enum { AST_NAME_NODES = 1 << 16 };

/* Every name `ast` mentions, for a closure's capture set. */
static bool ast_collect_syms(ray_t *ast, ray_t **out, bool *dynamic) {
    int64_t weight = 0, nodes = AST_NAME_NODES;
    return ast_collect_syms_at(ast, out, dynamic, NULL, 0, &weight, false, &nodes);
}

/* The bytes a value spliced into text holds whole: a table's columns, a
 * lambda's parameters, body and captures, recursively.  Shared children
 * count each time they are reached (an overestimate), so the walk stops as
 * soon as the count passes `cap`, the room left under the template bound:
 * the work is bounded by the bound, whatever the value's shape, and so is
 * the depth, since every level adds a header. */
static int64_t ast_node_bytes(ray_t *v, int64_t cap);
static int64_t ast_value_bytes(ray_t *v, int64_t cap) {
    if (!v || RAY_IS_ERR(v)) return 0;
    if (cap < 0) return 1;
    int64_t b;
    if (v->type == RAY_LAMBDA) {
        b = (int64_t)(sizeof(ray_t) + LAMBDA_SLOTS * sizeof(ray_t*));
        ray_t *parts[4] = { LAMBDA_PARAMS(v), LAMBDA_BODY(v), LAMBDA_CLOSURE(v), LAMBDA_CAPROWS(v) };
        for (int i = 0; i < 4 && b <= cap; i++) b += ast_value_bytes(parts[i], cap - b);
        return b;
    }
    if (v->type == RAY_TABLE || v->type == RAY_DICT) {
        ray_t **slots = (ray_t**)ray_data(v);
        b = (int64_t)ray_block_size(v);
        for (int i = 0; i < 2 && b <= cap; i++) b += ast_value_bytes(slots[i], cap - b);
        return b;
    }
    if (v->type == RAY_LIST && !(v->attrs & RAY_ATTR_SLICE)) {
        ray_t **elems = (ray_t**)ray_data(v);
        b = (int64_t)ray_block_size(v);
        for (int64_t i = 0; i < v->len && b <= cap; i++) b += ast_value_bytes(elems[i], cap - b);
        return b;
    }
    return ast_node_bytes(v, cap);
}

/* The bytes a text node holds: its header and payload, a string atom's
 * or a string vector's characters, and the whole parent of a slice.  A
 * table or a lambda in the text is a constant the walk does not enter:
 * it counts whole (ast_value_bytes). */
static int64_t ast_node_bytes(ray_t *v, int64_t cap) {
    if (v->type == RAY_TABLE || v->type == RAY_LAMBDA)
        return ast_value_bytes(v, cap);
    if (ray_is_atom(v)) {
        int64_t b = (int64_t)ray_block_size(v);
        if (v->type == -RAY_STR && !((v->slen >= 1 && v->slen <= 7) || (v->slen == 0 && !v->obj)) && v->obj)
            b += ast_node_bytes(v->obj, cap);
        else if (v->type == -RAY_GUID && v->obj)
            b += ast_node_bytes(v->obj, cap);
        return b;
    }
    if ((v->attrs & RAY_ATTR_SLICE) && v->slice_parent) return ast_node_bytes(v->slice_parent, cap);
    int64_t b = (int64_t)ray_block_size(v);
    if (v->type == RAY_STR && v->str_pool) b += (int64_t)ray_block_size(v->str_pool);
    return b;
}

/* `weight` accumulates the bytes the text holds (ast_node_bytes of every
 * node), so a literal built around a large constant, a long string
 * included, is not kept in a template table; nesting past 1024 levels, or
 * past what the thread's stack has left (ray_stack_short), is given up
 * on (the literal then has no template and compiles when called). */
/* `stop`: the walk serves only the template table, which will not keep a
 * literal past its bound, so it gives up (false) once the weight passes it. */
/* A call of one argument or more whose head is a name, not eval or
 * resolve by its own name: what that name holds when a closure is made
 * decides whether the closure keeps every local it can see, as eval by its
 * own name does (#2785).  Appended to the I64 vector *heads without
 * duplicates; false on allocation failure. */
static bool ast_note_head(ray_t *call, ray_t **heads) {
    if (call->len < 2) return true;
    ray_t *h = ((ray_t**)ray_data(call))[0];
    if (!h || h->type != -RAY_SYM || (h->attrs & ATTR_QUOTED)) return true;
    int64_t id = h->i64;
    if (id == sf_eval || id == sf_resolve || id == sf_self) return true;
    const int64_t *have = (const int64_t*)ray_data(*heads);
    for (int64_t i = 0; i < (*heads)->len; i++) if (have[i] == id) return true;
    ray_t *grown = ray_vec_append(*heads, &id);   /* *heads stays alive on failure */
    if (!grown || RAY_IS_ERR(grown)) { if (grown) ray_error_free(grown); return false; }
    *heads = grown;
    return true;
}

/* `heads`, when given, collects the names in call position (see
 * ast_note_head). */
static bool ast_collect_syms_at(ray_t *ast, ray_t **out, bool *dynamic, ray_t **heads, int depth,
                                int64_t *weight, bool stop, int64_t *nodes) {
    if (!ast || !*out) return false;
    if (depth > 1024 || ray_stack_short()) return false;
    if (nodes && --*nodes < 0) return false;
    /* Past the template bound the exact weight does not matter. */
    *weight += ast_node_bytes(ast, RAY_CLOSURE_TMPL_MAX_BYTES - *weight);
    if (stop && *weight > RAY_CLOSURE_TMPL_MAX_BYTES) return false;
    if (ast->type == -RAY_SYM) {
        int64_t id = ast->i64;
        if (id == sf_eval || id == sf_resolve) *dynamic = true;
        /* a dotted name mentions each of its segments too: one named like
         * a captured local calls what it holds (#2559) */
        const int64_t *segs = NULL;
        int nseg = ray_sym_is_dotted(id) ? ray_sym_segs(id, &segs) : 0;
        for (int s = -1; s < nseg; s++) {
            int64_t nm = s < 0 ? id : segs[s];
            const int64_t *have = (const int64_t*)ray_data(*out);
            bool seen = false;
            for (int64_t i = 0; i < (*out)->len && !seen; i++) seen = have[i] == nm;
            if (seen) continue;
            *out = ray_vec_append(*out, &nm);
            if (!*out || RAY_IS_ERR(*out)) return false;
        }
        return true;
    }
    if (ast->type == RAY_SYM) {
        for (int64_t i = 0; i < ast->len; i++) {
            int64_t id = ray_read_sym(ray_data(ast), i, RAY_SYM, ast->attrs);
            const int64_t *have = (const int64_t*)ray_data(*out);
            bool seen = false;
            for (int64_t k = 0; k < (*out)->len; k++) if (have[k] == id) { seen = true; break; }
            if (seen) continue;
            *out = ray_vec_append(*out, &id);
            if (!*out || RAY_IS_ERR(*out)) return false;
        }
        return true;
    }
    if (ast->type == RAY_LIST) {
        ray_t **elems = (ray_t**)ray_data(ast);
        /* A computed mutator target can name any enclosing binding. Keep
         * those captures before compile_dyn_form exposes the closure's
         * slots; an eval window cannot recover a discarded capture.
         * Literal targets already contribute their names below. */
        if (ast->len >= 2 && head_may_mutate(elems[0], ast->len) &&
            !(elems[1] && elems[1]->type == -RAY_SYM &&
              (elems[1]->attrs & ATTR_QUOTED)))
            *dynamic = true;
        if (heads && !ast_note_head(ast, heads)) return false;
        for (int64_t i = 0; i < ast->len; i++)
            if (!ast_collect_syms_at(elems[i], out, dynamic, heads, depth + 1, weight, stop, nodes)) return false;
        return true;
    }
    if (ast->type == RAY_DICT) {
        ray_t **slots = (ray_t**)ray_data(ast);
        return ast_collect_syms_at(slots[0], out, dynamic, heads, depth + 1, weight, stop, nodes) &&
               ast_collect_syms_at(slots[1], out, dynamic, heads, depth + 1, weight, stop, nodes);   /* not-a-table */
    }
    return true;
}

static bool syms_contain(ray_t *syms, int64_t id) {
    if (!syms) return false;
    const int64_t *ids = (const int64_t*)ray_data(syms);
    for (int64_t i = 0; i < syms->len; i++) {
        if (ids[i] == id) return true;
        if (ray_sym_is_dotted(ids[i])) {
            const int64_t* segs;
            int n = ray_sym_segs(ids[i], &segs);
            if (n > 1 && segs[0] == id) return true;
        }
    }
    return false;
}

/* The capture names a closure body can reach: the closure dict's keys that
 * the body mentions (every key for dynamic name resolution), never
 * `self`.  A SYM vector the caller releases, or NULL for none.  *failed is
 * set when the body could not be walked (nesting past the walk's guard,
 * more nodes than AST_NAME_NODES, or an allocation failure): NULL
 * then means "unknown", not "none", and the
 * body must not be compiled without its captures. */
static ray_t *closure_capture_names(ray_t *lambda, bool *failed) {
    *failed = false;
    ray_t *closure = LAMBDA_CLOSURE(lambda);
    if (!closure) return NULL;
    ray_t *keys = ray_dict_keys(closure);
    if (!keys || keys->len == 0) return NULL;
    init_sf_syms();
    ray_t *mentioned = ray_vec_new(RAY_I64, 16);
    if (!mentioned || RAY_IS_ERR(mentioned)) { *failed = true; return NULL; }
    bool dynamic = false;
    /* a closure kept every capture: a name it calls held eval (#2785) */
    bool capall = (lambda->attrs & RAY_FN_CAPALL) != 0;
    bool ok = ast_collect_syms(LAMBDA_BODY(lambda), &mentioned, &dynamic);
    ray_t *names = ok ? ray_sym_vec_new(RAY_SYM_W64, keys->len) : NULL;
    if (!names || RAY_IS_ERR(names)) *failed = true;
    if (names && !RAY_IS_ERR(names)) {
        int64_t *out = (int64_t*)ray_data(names);
        names->len = 0;
        for (int64_t i = 0; i < keys->len; i++) {
            int64_t id = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
            if (id == sf_self) continue;
            if (dynamic || capall || syms_contain(mentioned, id)) out[names->len++] = id;
        }
    }
    if (mentioned) ray_release(mentioned);
    if (names && RAY_IS_ERR(names)) names = NULL;
    return names;
}

/* A `fn` literal inside a compiled body becomes a template compiled once,
 * here, against the enclosing locals its body mentions (all of them when
 * the body uses dynamic name resolution); OP_MKCLOSURE then makes each
 * closure share the template's bytecode and capture those slots.  Returns false,
 * without emitting, when the literal cannot be compiled this way; the
 * caller then falls back to evaluating the literal through the tree
 * walker. */
static bool compile_fn_template_at(compiler_t *c, ray_t *ast);
/* Templates compile their nested literals at once, each level on the C
 * stack; past this depth the literal falls back to the dynamic eval path,
 * whose closures compile one level at a time when they are called. */
static _Thread_local int g_template_depth = 0;
static bool compile_fn_template(compiler_t *c, ray_t *ast) {
    if (g_template_depth >= 32) return false;
    g_template_depth++;
    bool ok = compile_fn_template_at(c, ast);
    g_template_depth--;
    return ok;
}
/* Whether a `fn` literal with these parameters, whose body mentions
 * `mentioned` (dynamic: uses eval or resolve), may read a name a window
 * bound with no slot into a spill frame (#2081): with a spill slot open,
 * a dynamic body, or a name it mentions that is no local, parameter or
 * builtin.  A template cannot capture such a name, so the literal is made
 * on the tree walker, whose closure captures it from the spill frames
 * (ray_env_capture_locals_rows). */
static bool reads_spill(compiler_t *c, ray_t *params, ray_t *mentioned, bool dynamic) {
    if (c->n_spill == 0) return false;
    if (dynamic) return true;
    const int64_t *ms = (const int64_t *)ray_data(mentioned);
    for (int64_t i = 0; i < mentioned->len; i++) {
        int64_t id = ms[i];
        if (id < 0 || id == sf_self || find_local(c, id) >= 0 || ray_sym_is_reserved(id)) continue;
        bool param = false;
        for (int64_t k = 0; k < params->len && !param; k++)
            param = ray_read_sym(ray_data(params), k, RAY_SYM, params->attrs) == id;
        if (param) continue;
        ray_t *g = ray_env_get_global(id);
        if (g && (g->type == RAY_UNARY || g->type == RAY_BINARY || g->type == RAY_VARY)) continue;
        return true;
    }
    return false;
}

static bool compile_fn_template_at(compiler_t *c, ray_t *ast) {
    ray_t **elems = (ray_t**)ray_data(ast);
    int64_t n = ray_len(ast);
    /* Parameters: a SYM vector; `[]` parses as an empty vector of another
     * type and a list of symbol atoms can occur too, both normalized to a
     * SYM vector here. */
    ray_t *params = elems[1];
    if (!params) return false;
    bool own_params = false;
    if (params->len == 0 && params->type != RAY_SYM && params->type > 0) {
        ray_t *pv = ray_sym_vec_new(RAY_SYM_W64, 1);
        if (!pv || RAY_IS_ERR(pv)) { ray_error_free(pv); return false; }   /* its error, ours (#1865) */
        pv->len = 0;
        params = pv;
        own_params = true;
    } else if (params->type == RAY_LIST) {
        ray_t **pe = (ray_t**)ray_data(params);
        for (int64_t i = 0; i < params->len; i++)
            if (!pe[i] || pe[i]->type != -RAY_SYM) return false;
        ray_t *pv = ray_sym_vec_new(RAY_SYM_W64, params->len > 0 ? params->len : 1);
        if (!pv || RAY_IS_ERR(pv)) { ray_error_free(pv); return false; }   /* its error, ours (#1865) */
        for (int64_t i = 0; i < params->len; i++) ((int64_t*)ray_data(pv))[i] = pe[i]->i64;
        pv->len = params->len;
        params = pv;
        own_params = true;
    } else if (params->type != RAY_SYM) {
        return false;
    }
    for (int64_t i = 0; i < params->len; i++)
        if (ray_sym_is_reserved(ray_read_sym(ray_data(params), i, RAY_SYM, params->attrs))) {
            if (own_params) ray_release(params);
            return false;
        }

    ray_t *mentioned = ray_vec_new(RAY_I64, 16);
    if (!mentioned || RAY_IS_ERR(mentioned)) { ray_error_free(mentioned); if (own_params) ray_release(params); return false; }
    ray_t *heads = ray_vec_new(RAY_I64, 4);
    if (!heads || RAY_IS_ERR(heads)) { ray_error_free(heads); ray_release(mentioned); if (own_params) ray_release(params); return false; }
    bool dynamic = false, ok = true;
    int64_t tweight = 0, tnodes = AST_NAME_NODES;
    for (int64_t i = 2; i < n && ok; i++)
        ok = ast_collect_syms_at(elems[i], &mentioned, &dynamic, &heads, 0, &tweight, false, &tnodes);
    /* A head that is one of the literal's own parameters holds what the
     * closure is called with, never anything seen where it is made. */
    if (ok && !dynamic) {
        int64_t *hs = (int64_t*)ray_data(heads), kept = 0;
        for (int64_t i = 0; i < heads->len; i++) {
            bool param = false;
            for (int64_t k = 0; k < params->len && !param; k++)
                param = ray_read_sym(ray_data(params), k, RAY_SYM, params->attrs) == hs[i];
            if (!param) hs[kept++] = hs[i];
        }
        heads->len = kept;
    }
    /* Calling a name, the closure keeps every local when that name holds
     * eval or resolve as it is made (OP_MKCLOSURE, #2785): those it does
     * not name too, so it needs what a dynamic body needs. */
    bool choice = ok && !dynamic && heads->len > 0;
    if (ok && reads_spill(c, params, mentioned, dynamic || choice)) ok = false;
    if (!ok) { ray_release(mentioned); ray_release(heads); if (own_params) ray_release(params); return false; }

    /* Capture names and the enclosing slots they come from, in slot order:
     * with a choice to make, every local's, the closure's own a subset. */
    ray_t *names = ray_sym_vec_new(RAY_SYM_W64, c->n_locals > 0 ? c->n_locals : 1);
    ray_t *slots = ray_vec_new(RAY_I64, c->n_locals > 0 ? c->n_locals : 1);
    if (!names || RAY_IS_ERR(names) || !slots || RAY_IS_ERR(slots)) {
        ray_release(mentioned); ray_release(heads);
        if (names && RAY_IS_ERR(names)) ray_error_free(names); else if (names) ray_release(names);
        if (slots && RAY_IS_ERR(slots)) ray_error_free(slots); else if (slots) ray_release(slots);
        if (own_params) ray_release(params);
        return false;
    }
    names->len = 0; slots->len = 0;
    for (int32_t i = 0; i < c->n_locals; i++) {
        int64_t id = c->locals[i].sym_id;
        if (id < 0 || id == sf_self) continue;
        if (!dynamic && !choice && !syms_contain(mentioned, id)) continue;
        bool dup = false;   /* a name rebound to a later slot: keep the latest */
        for (int64_t k = 0; k < names->len; k++)
            if (((int64_t*)ray_data(names))[k] == id) { ((int64_t*)ray_data(slots))[k] = c->locals[i].slot; dup = true; break; }
        if (dup) continue;
        ((int64_t*)ray_data(names))[names->len++] = id;
        ((int64_t*)ray_data(slots))[slots->len++] = c->locals[i].slot;
    }
    /* A name a nested `do`'s `let` hides (#2060) is captured from the
     * first of its slots that is bound, innermost first, read into a
     * private slot: the outer one while the inner `let` has not run. */
    for (int64_t k = 0; k < names->len && !c->error; k++) {
        int64_t id = ((int64_t*)ray_data(names))[k];
        int32_t nvis = 0;
        for (int32_t i = 0; i < c->n_locals; i++) nvis += c->locals[i].sym_id == id;
        if (nvis < 2 && !reads_do_spill(c, id)) continue;
        int32_t tmp = add_local(c, -1);
        if (tmp < 0) { c->error = true; break; }
        compile_shadowed_load(c, -1 - id);
        emit(c, OP_STOREENV);
        emit(c, (uint8_t)tmp);
        ((int64_t*)ray_data(slots))[k] = tmp;
    }
    /* The choice (see OP_MKCLOSURE): every local's names and slots, and
     * the heads (RAY_CLO_HEAD_STABLE: each with its slot, -1 for a
     * global); the closure's own captures are those its body names.  No
     * choice when it names every local already. */
    ray_t *all_names = NULL, *all_slots = NULL, *head_at = NULL;
    if (choice && !c->error) {
        ray_t *own_names = ray_sym_vec_new(RAY_SYM_W64, names->len > 0 ? names->len : 1);
        ray_t *own_slots = ray_vec_new(RAY_I64, names->len > 0 ? names->len : 1);
        head_at = ray_vec_new(RAY_I64, 2 + heads->len * 3);
        if (!own_names || RAY_IS_ERR(own_names) || !own_slots || RAY_IS_ERR(own_slots) ||
            !head_at || RAY_IS_ERR(head_at)) {
            if (own_names && RAY_IS_ERR(own_names)) ray_error_free(own_names); else if (own_names) ray_release(own_names);
            if (own_slots && RAY_IS_ERR(own_slots)) ray_error_free(own_slots); else if (own_slots) ray_release(own_slots);
            if (head_at && RAY_IS_ERR(head_at)) ray_error_free(head_at); else if (head_at) ray_release(head_at);
            ray_release(mentioned); ray_release(heads); ray_release(names); ray_release(slots);
            if (own_params) ray_release(params);
            return false;
        }
        own_names->len = 0; own_slots->len = 0; head_at->len = 0;
        /* the epoch before the globals are read (RAY_CLO_HEAD_STABLE) */
        int64_t epoch = (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire);
        ((int64_t*)ray_data(head_at))[head_at->len++] = epoch;
        ((int64_t*)ray_data(head_at))[head_at->len++] = 0;   /* heads to look at */
        for (int64_t k = 0; k < names->len; k++) {
            int64_t id = ((int64_t*)ray_data(names))[k];
            if (!syms_contain(mentioned, id)) continue;
            ((int64_t*)ray_data(own_names))[own_names->len++] = id;
            ((int64_t*)ray_data(own_slots))[own_slots->len++] = ((int64_t*)ray_data(slots))[k];
        }
        const int64_t *hs = (const int64_t*)ray_data(heads);
        for (int64_t i = 0; i < heads->len; i++) {
            /* a dotted head is reached through its first segment */
            int64_t base = hs[i];
            const int64_t *segs = NULL;
            bool dotted = ray_sym_is_dotted(base) && ray_sym_segs(base, &segs) > 1;
            if (dotted) base = segs[0];
            int64_t at = -1;
            for (int64_t k = 0; k < names->len && at < 0; k++)
                if (((int64_t*)ray_data(names))[k] == base) at = ((int64_t*)ray_data(slots))[k];
            int64_t fl = dotted ? RAY_CLO_HEAD_DOTTED : ray_closure_head_stable(hs[i]) ? RAY_CLO_HEAD_STABLE : 0;
            ((int64_t*)ray_data(head_at))[head_at->len++] = at;
            ((int64_t*)ray_data(head_at))[head_at->len++] = hs[i];
            ((int64_t*)ray_data(head_at))[head_at->len++] = fl;
            /* a local, or a name not known to stay a builtin */
            ((int64_t*)ray_data(head_at))[1] += at >= 0 || fl != RAY_CLO_HEAD_STABLE;
        }
        if (own_names->len == names->len) {
            ray_release(own_names); ray_release(own_slots); ray_release(head_at);
            head_at = NULL;
        } else {
            all_names = names; all_slots = slots;
            names = own_names; slots = own_slots;
        }
    }
    ray_release(mentioned);
    ray_release(heads);

    ray_t *body = ray_alloc((size_t)(n - 2) * sizeof(ray_t*));
    ray_t *tmpl = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
    if (!body || RAY_IS_ERR(body) || !tmpl || RAY_IS_ERR(tmpl)) {
        ray_release(names); ray_release(slots);
        if (head_at) { ray_release(all_names); ray_release(all_slots); ray_release(head_at); }
        if (own_params) ray_release(params);
        if (body && !RAY_IS_ERR(body)) { body->type = RAY_LIST; body->len = 0; ray_release(body); }
        else ray_error_free(body);
        if (tmpl && !RAY_IS_ERR(tmpl)) { tmpl->type = RAY_LAMBDA; memset(ray_data(tmpl), 0, LAMBDA_SLOTS * sizeof(ray_t*)); ray_release(tmpl); }
        else ray_error_free(tmpl);
        return false;
    }
    body->type = RAY_LIST;
    body->len = n - 2;
    for (int64_t i = 2; i < n; i++) { ray_retain(elems[i]); ((ray_t**)ray_data(body))[i - 2] = elems[i]; }
    tmpl->type = RAY_LAMBDA;
    tmpl->attrs = 0;
    tmpl->len = 0;
    memset(ray_data(tmpl), 0, LAMBDA_SLOTS * sizeof(ray_t*));
    if (!own_params) ray_retain(params);   /* a fresh vector is owned already */
    LAMBDA_PARAMS(tmpl) = params;
    LAMBDA_BODY(tmpl) = body;
    if (c->lambda && LAMBDA_NFO(c->lambda)) { ray_retain(LAMBDA_NFO(c->lambda)); LAMBDA_NFO(tmpl) = LAMBDA_NFO(c->lambda); }

    if (!compile_lambda(tmpl, names->len ? names : NULL, true)) {
        ray_release(tmpl); ray_release(names); ray_release(slots);
        if (head_at) { ray_release(all_names); ray_release(all_slots); ray_release(head_at); }
        return false;
    }
    if (head_at) {
        /* [template, every name, every slot, heads, NULL] in the template's
         * place: the last the template binding every local, compiled when a
         * closure first needs it (OP_MKCLOSURE) */
        ray_t *pick = ray_list_new(5);
        if (pick && !RAY_IS_ERR(pick)) pick = ray_list_append_take(pick, tmpl);
        if (pick && !RAY_IS_ERR(pick)) pick = ray_list_append_take(pick, all_names);
        if (pick && !RAY_IS_ERR(pick)) pick = ray_list_append_take(pick, all_slots);
        if (pick && !RAY_IS_ERR(pick)) pick = ray_list_append_take(pick, head_at);
        if (pick && !RAY_IS_ERR(pick)) pick = ray_list_append_take(pick, NULL);
        ray_release(tmpl); ray_release(all_names); ray_release(all_slots); ray_release(head_at);
        if (!pick || RAY_IS_ERR(pick)) {
            if (pick) ray_error_free(pick);
            ray_release(names); ray_release(slots);
            return false;
        }
        tmpl = pick;
    }
    int32_t tidx = add_constant(c, tmpl);
    int32_t nidx = add_constant(c, names);
    int32_t sidx = add_constant(c, slots);
    ray_release(tmpl); ray_release(names); ray_release(slots);
    if (c->error) return false;
    emit_const(c, tidx);
    emit_const(c, nidx);
    emit_const(c, sidx);
    emit(c, OP_MKCLOSURE);
    return true;
}

ray_t *ray_closure_capture_names(ray_t *lambda) { bool failed; return closure_capture_names(lambda, &failed); }

/* Every symbol a body mentions (I64 vector, owned by the caller) and whether
 * it uses eval or resolve; NULL on allocation failure, nesting past the
 * walk's guard, or a weight past RAY_CLOSURE_TMPL_MAX_BYTES (the walk
 * stops there: the template table would not keep the literal). */
ray_t *ray_closure_mentioned_syms(ray_t *body, bool *dynamic, int64_t *weight) {
    return ray_closure_mentioned_heads(body, dynamic, weight, NULL);
}

/* ray_closure_mentioned_syms, and, when `heads` is given, the names the body
 * calls (ast_note_head) in *heads, an I64 vector the caller releases, or
 * NULL for none. */
ray_t *ray_closure_mentioned_heads(ray_t *body, bool *dynamic, int64_t *weight, ray_t **heads) {
    init_sf_syms();
    if (heads) *heads = NULL;
    ray_t *mentioned = ray_vec_new(RAY_I64, 16);
    if (!mentioned || RAY_IS_ERR(mentioned)) { ray_error_free(mentioned); return NULL; }   /* NULL is the failure; its error is ours */
    ray_t *hs = NULL;
    if (heads) {
        hs = ray_vec_new(RAY_I64, 4);
        if (!hs || RAY_IS_ERR(hs)) { ray_error_free(hs); ray_release(mentioned); return NULL; }
    }
    *dynamic = false;
    *weight = 0;
    if (!ast_collect_syms_at(body, &mentioned, dynamic, hs ? &hs : NULL, 0, weight, true, NULL)) {
        if (mentioned && !RAY_IS_ERR(mentioned)) ray_release(mentioned);
        if (hs && !RAY_IS_ERR(hs)) ray_release(hs);
        return NULL;
    }
    if (hs && hs->len == 0) { ray_release(hs); hs = NULL; }
    if (heads) *heads = hs;
    return mentioned;
}

/* The capture names for a closure dict given a body's mentioned symbols
 * (see ray_closure_mentioned_syms): the dict keys the body mentions, every
 * key when `dynamic`, never `self`.  A SYM vector or NULL for none. */
ray_t *ray_closure_names_from(ray_t *closure, ray_t *mentioned, bool dynamic) {
    if (!closure) return NULL;
    ray_t *keys = ray_dict_keys(closure);
    if (!keys || keys->len == 0) return NULL;
    init_sf_syms();
    ray_t *names = ray_sym_vec_new(RAY_SYM_W64, keys->len);
    if (!names || RAY_IS_ERR(names)) { ray_error_free(names); return NULL; }   /* NULL is the failure; its error is ours */
    int64_t *out = (int64_t*)ray_data(names);
    names->len = 0;
    for (int64_t i = 0; i < keys->len; i++) {
        int64_t id = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        if (id == sf_self) continue;
        if (dynamic || syms_contain(mentioned, id)) out[names->len++] = id;
    }
    return names;
}
bool ray_closure_shape_ok(ray_t *closure) { return closure_shape_ok(closure); }
bool ray_compile_with_captures(ray_t *lambda, ray_t *capnames, bool closure_body) { return compile_lambda(lambda, capnames, closure_body); }

void ray_compile(ray_t *lambda) {
    if (LAMBDA_IS_COMPILED(lambda)) return;
    if (!closure_shape_ok(LAMBDA_CLOSURE(lambda))) return;
    bool walk_failed = false;
    ray_t *names = closure_capture_names(lambda, &walk_failed);
    /* A body the walk gave up on mentions captures it cannot list: bind
     * every capture, as for a body that uses eval, or compiled without
     * them its captured names would resolve as globals.  When that does
     * not compile either (more captures than a frame holds), the body
     * stays on the tree walker. */
    if (walk_failed) {
        names = ray_closure_names_from(LAMBDA_CLOSURE(lambda), NULL, true);
        if (!names) { LAMBDA_NLOCALS(lambda) = -1; return; }
    }
    /* A closure body resolves its free names at call time; a lambda made
     * with nothing captured keeps the builtins it names baked in. */
    if (!compile_lambda(lambda, names, LAMBDA_CLOSURE(lambda) != NULL))
        LAMBDA_NLOCALS(lambda) = -1;   /* remembered: not compilable, no retry per call */
    if (names) ray_release(names);
}

/* Compile `lambda` with `capnames` (a SYM vector, or NULL) bound as locals
 * ahead of the body by one OP_BINDCAPS.  A parameter shadows a capture of
 * its name.  False when the body cannot be compiled (the lambda stays on
 * the tree walker). */
static bool compile_lambda_deps(ray_t *lambda, ray_t *capnames, bool dynamic_globals, ray_t **deps);
static bool compile_lambda(ray_t *lambda, ray_t *capnames, bool dynamic_globals) {
    return compile_lambda_deps(lambda, capnames, dynamic_globals, NULL);
}

/* Compile a lambda with nothing captured, as ray_compile does, and hand
 * back in *deps (an I64 vector the caller releases) the call heads its
 * code was shaped by: pairs of a symbol and the builtin it named then, or
 * 0.  Code compiled for the same text while every pair still holds is
 * the code a fresh compile would produce.  False when it does not
 * compile (the lambda is then marked, as ray_compile marks it). */
bool ray_compile_definition(ray_t *lambda, ray_t **deps) {
    *deps = NULL;
    if (LAMBDA_IS_COMPILED(lambda) || LAMBDA_CLOSURE(lambda)) return false;
    if (!compile_lambda_deps(lambda, NULL, false, deps)) {
        LAMBDA_NLOCALS(lambda) = -1;
        return false;
    }
    return true;
}

static bool compile_lambda_deps(ray_t *lambda, ray_t *capnames, bool dynamic_globals, ray_t **deps) {
    compiler_t c;
    if (!compiler_init(&c)) return false;
    c.lambda = lambda;
    c.dynamic_globals = dynamic_globals;
    if (deps) {
        c.deps = ray_vec_new(RAY_I64, 16);
        if (!c.deps || RAY_IS_ERR(c.deps)) { ray_error_free(c.deps); c.deps = NULL; compiler_destroy(&c); return false; }   /* its error, ours (#1865) */
    }

    /* Register params as locals */
    ray_t *params_list = LAMBDA_PARAMS(lambda);
    int64_t param_count = ray_len(params_list);
    int64_t *param_ids = (int64_t*)ray_data(params_list);
    for (int64_t i = 0; i < param_count; i++) {
        if (add_local(&c, param_ids[i]) < 0) { c.error = true; break; }
    }
    /* Only the parameters are always bound.  A capture slot can be empty
     * (its `let` had not run when the closure was made), so it reads like
     * a `let` slot: the global of that name, or a name error. */
    c.n_fixed = c.n_locals;
    c.n_caps_end = c.n_locals;

    /* A closure's captures are locals of its body, bound before it runs:
     * a `let` of a captured name writes the same slot, a capture named
     * like a builtin is the callee, and a window (OP_SCOPE_EVAL) binds
     * them with the other locals.  Only the names the body mentions take a
     * slot (closure_capture_names / compile_fn_template), so a closure's
     * recursion depth does not shrink with the bindings in scope.  One
     * OP_BINDCAPS binds them all, by name, from the closure dict.  A frame
     * holds 256 slots; a closure needing more stays on the tree walker. */
    if (!c.error && capnames && capnames->len > 0) {
        ray_t *pairs = ray_alloc((size_t)capnames->len * 2 * sizeof(int64_t));
        if (!pairs || RAY_IS_ERR(pairs)) { c.error = true; }
        else {
            pairs->type = RAY_I64;
            pairs->len  = 0;
            int64_t *pv = (int64_t*)ray_data(pairs);
            for (int64_t i = 0; i < capnames->len && !c.error; i++) {
                int64_t id = ray_read_sym(ray_data(capnames), i, RAY_SYM, capnames->attrs);
                if (find_local(&c, id) >= 0) continue;   /* a parameter shadows its capture */
                int32_t slot = add_local(&c, id);
                if (slot < 0) { c.error = true; break; }
                pv[pairs->len++] = id;
                pv[pairs->len++] = slot;
            }
            if (!c.error && pairs->len > 0) {
                int32_t idx = add_constant(&c, pairs);
                if (idx < 0 || idx > 255) c.error = true;
                else { emit(&c, OP_BINDCAPS); emit(&c, (uint8_t)idx); }
            }
            ray_release(pairs);
        }
        c.n_caps_end = c.n_locals;
    }

    /* Compile body expressions */
    ray_t *body = LAMBDA_BODY(lambda);
    int64_t body_count = ray_len(body);
    ray_t **body_exprs = (ray_t **)ray_data(body);
    init_sf_syms();
    if (body_count > 0) collect_tail_dos(&c, body_exprs[body_count - 1], 0);
    /* a window in the body may `let` a name with no slot (#2081) */
    bool window = false;
    for (int64_t i = 0; i < body_count && !window; i++)
        window = i < body_count - 1 ? binder_window(&c, body_exprs[i], true, 0)
                                    : binder_window_nontail(&c, body_exprs[i], 0);
    if (window && !c.error) {
        int32_t spill = add_local(&c, -1);
        if (spill < 0) c.error = true;
        else { c.spill_slots[c.n_spill++] = spill; c.spill_fn = true; }
    }
    for (int64_t i = 0; i < body_count; i++) {
        if (i > 0) emit(&c, OP_POP);
        compile_expr(&c, body_exprs[i]);
    }
    emit_spill_ends(&c);
    emit(&c, OP_RET);

    if (c.error) {
        if (c.dbg_obj) ray_release(c.dbg_obj);
        compiler_destroy(&c);
        return false;
    }

    /* The `if` sites table is the lambda's last constant (OP_IFTREE). */
    if (c.if_sites) {
        add_constant(&c, c.if_sites);
        if (c.error) { if (c.dbg_obj) ray_release(c.dbg_obj); compiler_destroy(&c); return false; }
    }

    /* Build bytecode vector */
    /* After the code, outside len: the count of call heads that are names,
     * then each one's call opcode offset and name (ray_bc_head_name). */
    int32_t n_heads = c.n_heads;   /* the inline ones, then heads_obj's */
    /* then the count of the calls' windows (ray_bc_window), and each one's
     * call opcode offset and window constant */
    int32_t n_wins = c.wins_obj ? (int32_t)(c.wins_obj->len / 2) : 0;
    ray_t *bc = ray_alloc((size_t)c.code_len + sizeof(int32_t) + (size_t)n_heads * BC_HEAD_SZ +
                          sizeof(int32_t) + (size_t)n_wins * 2 * sizeof(int32_t));
    if (!bc || RAY_IS_ERR(bc)) {   /* the spans are the compiler's until the lambda takes them (#1865) */
        ray_error_free(bc);
        if (c.dbg_obj) ray_release(c.dbg_obj);
        compiler_destroy(&c); return false;
    }
    bc->type = RAY_U8;
    bc->len = c.code_len;
    memcpy(ray_data(bc), c.code, c.code_len);
    {
        uint8_t *t = (uint8_t *)ray_data(bc) + c.code_len;
        memcpy(t, &n_heads, sizeof(int32_t));
        t += sizeof(int32_t);
        for (int32_t i = 0; i < n_heads; i++, t += BC_HEAD_SZ) {
            int32_t inl = (int32_t)(sizeof(c.heads) / sizeof(c.heads[0]));
            int32_t ip;
            int64_t sym;
            if (i < inl) { ip = c.heads[i].ip; sym = c.heads[i].sym; }
            else {
                const int64_t *e = (const int64_t *)ray_data(c.heads_obj) + 2 * (i - inl);
                ip = (int32_t)e[0]; sym = e[1];
            }
            memcpy(t, &ip, sizeof(int32_t));
            memcpy(t + sizeof(int32_t), &sym, sizeof(int64_t));
        }
        memcpy(t, &n_wins, sizeof(int32_t));
        t += sizeof(int32_t);
        for (int32_t i = 0; i < n_wins; i++, t += 2 * sizeof(int32_t)) {
            const int64_t *e = (const int64_t *)ray_data(c.wins_obj) + 2 * i;
            int32_t ip = (int32_t)e[0], idx = (int32_t)e[1];
            memcpy(t, &ip, sizeof(int32_t));
            memcpy(t + sizeof(int32_t), &idx, sizeof(int32_t));
        }
    }

    /* Build constants list */
    ray_t *consts = ray_alloc(c.n_consts * sizeof(ray_t *));
    if (!consts || RAY_IS_ERR(consts)) {
        ray_error_free(consts);
        ray_release(bc);
        if (c.dbg_obj) ray_release(c.dbg_obj);   /* the compiler's, as above */
        compiler_destroy(&c); return false;
    }
    consts->type = RAY_LIST;
    consts->len = c.n_consts;
    ray_t **cpool = (ray_t **)ray_data(consts);
    for (int32_t i = 0; i < c.n_consts; i++) {
        ray_retain(c.consts[i]);
        cpool[i] = c.consts[i];
    }

    LAMBDA_BC(lambda) = bc;
    LAMBDA_CONSTS(lambda) = consts;
    LAMBDA_NLOCALS(lambda) = c.max_locals;
    lambda->attrs |= RAY_FN_COMPILED;

    if (c.dbg_obj) {
        LAMBDA_DBG(lambda) = c.dbg_obj;
        /* dbg_obj is now owned by the lambda, don't release it */
    }

    if (deps) { *deps = c.deps; c.deps = NULL; }
    compiler_destroy(&c);
    return true;
}

/* The name a call's head was, for the call opcode at ip, from the table
 * compile_lambda_deps keeps after the code; 0 when the head was not a name.
 * Read only when the call fails. */
int64_t ray_bc_head_name(ray_t* bc, int32_t ip) {
    int kind;
    return ray_bc_head(bc, ip, &kind);
}

/* ray_bc_head_name, and what the name was to the body (RAY_BC_HEAD_*). */
int64_t ray_bc_head(ray_t* bc, int32_t ip, int* kind) {
    *kind = RAY_BC_HEAD_NAME;
    if (!bc) return 0;
    const uint8_t* t = (const uint8_t*)ray_data(bc) + bc->len;
    int32_t n;
    memcpy(&n, t, sizeof(int32_t));
    t += sizeof(int32_t);
    for (int32_t i = 0; i < n; i++, t += BC_HEAD_SZ) {
        int32_t at;
        memcpy(&at, t, sizeof(int32_t));
        if (at == ip) {
            int64_t sym;
            memcpy(&sym, t + sizeof(int32_t), sizeof(int64_t));
            *kind = (int)(sym >> 32);
            return sym & INT64_C(0xFFFFFFFF);
        }
    }
    return 0;
}

/* The window constant the call opcode at ip opens when it calls eval or
 * resolve (win_append, #2785), or -1: from the table after the call-head
 * table.  Read only when such a call runs. */
int32_t ray_bc_window(ray_t* bc, int32_t ip) {
    if (!bc) return -1;
    const uint8_t* t = (const uint8_t*)ray_data(bc) + bc->len;
    int32_t n;
    memcpy(&n, t, sizeof(int32_t));
    t += sizeof(int32_t) + (size_t)n * BC_HEAD_SZ;
    memcpy(&n, t, sizeof(int32_t));
    t += sizeof(int32_t);
    for (int32_t i = 0; i < n; i++, t += 2 * sizeof(int32_t)) {
        int32_t at;
        memcpy(&at, t, sizeof(int32_t));
        if (at == ip) {
            int32_t idx;
            memcpy(&idx, t + sizeof(int32_t), sizeof(int32_t));
            return idx;
        }
    }
    return -1;
}

ray_span_t ray_bc_dbg_get(ray_t* dbg, int32_t ip) {
    ray_span_t span = {0};
    if (!dbg || dbg->len == 0) return span;
    int64_t* data = (int64_t*)ray_data(dbg);
    int64_t n = dbg->len;
    int64_t best_offset = -1;
    for (int64_t i = 0; i < n; i += 2) {
        int64_t offset = data[i];
        if (offset <= ip && offset > best_offset) {
            best_offset = offset;
            span.id = data[i + 1];
        }
    }
    return span;
}

void ray_compile_reset(void) {
    sf_set = sf_let = sf_if = sf_do = sf_fn = sf_self = sf_try = sf_return = sf_null = -1;
    sf_eval = sf_resolve = sf_select = -1;
    sf_alter = sf_insert = -1;
}
