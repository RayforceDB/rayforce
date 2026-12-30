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

#include "runtime.h"
#include "core/platform.h"   /* ray_file_writeback_errors — the writeback thread joined */
#include "core/ipc.h"       /* ray_ipc_settings_reset */
#include "core/poll.h"      /* ray_poll_empty */
#include "core/qlog.h"      /* ray_qlog_reset */
#include "core/profile.h"   /* g_ray_profile rings — dropped on destroy */
#include "mem/heap.h"
#include "mem/sys.h"
#include "table/sym.h"
#include "ops/idxop.h"     /* ray_idx_lazy_clear — the lazy hash cache */
#include "ops/internal.h"  /* ray_dict_cd_runtime_gone — the group-by DICT code stash */
#include "app/repl.h"      /* ray_repl_runtime_end */
#include "store/enccol.h"  /* ray_enccol_runtime_end */
#include "store/journal.h" /* ray_journal_runtime_end */
#include "store/part.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#ifdef RAY_OS_WINDOWS
#include <windows.h>
#else
#include <unistd.h>
#endif

/* Forward-declare lang init/destroy — keeps runtime.c decoupled from lang/eval.h */
extern ray_err_t ray_lang_init(void);
extern void      ray_lang_destroy(void);

/* ===== Global state ===== */

ray_runtime_t *__RUNTIME = NULL;
_Thread_local ray_vm_t *__VM = NULL;

/* The message of the last error made on this thread (ray_error_msg).  An
 * error object holds its own copy (ray_err_msg); this one answers for the
 * thread, including after a raise that had no memory for an object, and is
 * the buffer every message is formatted into first. */
static _Thread_local char ray_last_err_msg[256] = {0};
/* The call shape the thread's last error was raised against, when a builtin was
 * called with the wrong arguments: "(take <collection: ...> <count: ...>)".  Kept next
 * to the message and not in it, so that the message stays what the builtin wrote and
 * nobody has to cut a suffix off to compare it.  A pointer to static text (the builtin's
 * entry in lang/sig.c), not a copy: noting an error costs a store.  Cleared by every new
 * error. */
static _Thread_local const char* ray_last_err_usage = NULL;

/* Zero a VM and set the non-zero defaults.  Every VM must go through
 * here — a bare memset leaves ipc_handle at 0, which is a VALID
 * connection handle; the "no dispatch on this stack" sentinel is -1. */
void ray_vm_init(ray_vm_t* vm, int32_t id) {
    memset(vm, 0, sizeof(*vm));
    vm->id = id;
    vm->ipc_handle = -1;
}

/* Static null singleton — type RAY_NULL, ARENA flag makes retain/release no-ops */
ray_t __ray_null = { .type = RAY_NULL, .attrs = RAY_ATTR_ARENA, .rc = 0, .len = 0 };

/* Static last-resort OOM error — used when ray_error itself can't allocate
 * the small block it needs to construct a fresh error.  Tagged with
 * RAY_ATTR_ARENA so retain/release are no-ops, matching __ray_null.  Code
 * is "oom" inline (slen=3).  Per-VM message is dropped under deep OOM since
 * we have no heap to format anything new — callers get the bare type/code.
 *
 * Without this sentinel, hard OOM (heap can't satisfy even the 32-byte
 * error header) makes ray_error return NULL, which silently bypasses
 * every `if (RAY_IS_ERR(x)) return x;` guard upstream and reintroduces
 * exactly the silent-failure pathology the wrapper-level fixes were
 * meant to close. */
ray_t __ray_oom = {
    .type  = RAY_ERROR,
    .attrs = RAY_ATTR_ARENA,
    .rc    = 0,
    /* slen / sdata share a union with len / i64 / etc. (bytes 16-31) —
     * pick one designated path for that union or clang's
     * -Winitializer-overrides flags it under -Werror. */
    .slen  = 3,
    .sdata = { 'o', 'o', 'm', 0, 0, 0, 0 },
};

/* ===== Error code to string ===== */

const char* ray_err_code_str(ray_err_t e) {
    static const char* codes[] = {
        [RAY_OK]          = "ok",
        [RAY_ERR_OOM]     = "oom",
        [RAY_ERR_TYPE]    = "type",
        [RAY_ERR_RANGE]   = "range",
        [RAY_ERR_LENGTH]  = "length",
        [RAY_ERR_RANK]    = "rank",
        [RAY_ERR_DOMAIN]  = "domain",
        [RAY_ERR_NYI]     = "nyi",
        [RAY_ERR_IO]      = "io",
        [RAY_ERR_SCHEMA]  = "schema",
        [RAY_ERR_CORRUPT] = "corrupt",
        [RAY_ERR_CANCEL]  = "cancel",
        [RAY_ERR_PARSE]   = "parse",
        [RAY_ERR_NAME]    = "name",
        [RAY_ERR_LIMIT]   = "limit",
        /* "reserve" (not "reserved") because the err->sdata inline field
         * is capped at 7 bytes — the past-tense form would truncate. */
        [RAY_ERR_RESERVED] = "reserve",
        [RAY_ERR_VERSION] = "version",
        [RAY_ERR_FPENV]   = "fpenv",
        [RAY_ERR_ACCESS]  = "access",
    };
    if ((unsigned)e >= sizeof(codes)/sizeof(codes[0])) return "error";
    return codes[e];
}

ray_err_t ray_err_from_obj(ray_t* err) {
    if (!err || err->type != RAY_ERROR) return RAY_ERR_DOMAIN;
    const char* s = err->sdata;
    int n = err->slen;
    static const struct { const char* s; int len; ray_err_t e; } map[] = {
        {"oom",     3, RAY_ERR_OOM},     {"type",    4, RAY_ERR_TYPE},
        {"range",   5, RAY_ERR_RANGE},   {"length",  6, RAY_ERR_LENGTH},
        {"rank",    4, RAY_ERR_RANK},    {"domain",  6, RAY_ERR_DOMAIN},
        {"nyi",     3, RAY_ERR_NYI},     {"io",      2, RAY_ERR_IO},
        {"schema",  6, RAY_ERR_SCHEMA},  {"corrupt", 7, RAY_ERR_CORRUPT},
        {"cancel",  6, RAY_ERR_CANCEL},  {"parse",   5, RAY_ERR_PARSE},
        {"name",    4, RAY_ERR_NAME},    {"limit",   5, RAY_ERR_LIMIT},
        {"reserve", 7, RAY_ERR_RESERVED},
        {"version", 7, RAY_ERR_VERSION},
        {"fpenv",   5, RAY_ERR_FPENV},
        {"access",  6, RAY_ERR_ACCESS},
    };
    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++)
        if (n == map[i].len && memcmp(s, map[i].s, n) == 0) return map[i].e;
    return RAY_ERR_DOMAIN;
}

/* ===== Error API ===== */

/* A refusal: an `access` error made while the thread runs a restricted
 * request.  Counted on the VM for the request's query-log row and
 * ray_eval_refused (#1962), whether or not a `try` catches it later. */
static inline void ray_count_refusal(const char* code) {
    if (code && __VM && __VM->restricted && strcmp(code, "access") == 0)
        __VM->refused++;
}

/* Make the error object: `code` (at most 7 bytes) in sdata and, when
 * msg_len > 0, a copy of ray_last_err_msg in its own block.  A block too big
 * for the heap falls back to an error without a message, and that one to
 * the static sentinel. */
static ray_t* error_obj(const char* code, size_t msg_len) {
    ray_count_refusal(code);   /* also when only the sentinel can be had */
    ray_t* err = msg_len ? ray_alloc((int64_t)msg_len + 1) : NULL;
    if (err) {
        memcpy(err->data, ray_last_err_msg, msg_len);
        err->data[msg_len] = '\0';
    } else {
        msg_len = 0;
        err = ray_alloc(0);
        if (!err) return &__ray_oom;  /* sentinel — see __ray_oom comment */
    }
    err->type = RAY_ERROR;
    memset(err->aux, 0, sizeof err->aux);
    err->err_msg_len = (uint16_t)msg_len;
    err->slen = 0;
    memset(err->sdata, 0, 7);
    if (code) {
        size_t len = strlen(code);
        if (len > 7) len = 7;
        memcpy(err->sdata, code, len);
        err->slen = (uint8_t)len;
    }
    return err;
}

/* The length of `s[0..len)` without a UTF-8 character that the cut at `len`
 * left incomplete (#3002): when the last bytes are a lead byte followed by
 * fewer continuation bytes than it announces, the cut moves back to that
 * lead byte.  Anything else is kept as it is: a complete character, ASCII,
 * and bytes that were not valid UTF-8 to begin with (a stray continuation
 * byte, a lead byte with too many continuations) are not repaired here. */
static size_t utf8_cut_len(const char* s, size_t len) {
    const unsigned char* u = (const unsigned char*)s;
    size_t i = len, cont = 0;
    while (i > 0 && cont < 3 && (u[i - 1] & 0xC0) == 0x80) { i--; cont++; }
    if (i == 0) return len;
    unsigned char lead = u[i - 1];
    size_t need = (lead & 0xE0) == 0xC0 ? 1
                : (lead & 0xF0) == 0xE0 ? 2
                : (lead & 0xF8) == 0xF0 ? 3 : 0;
    return need > cont ? i - 1 : len;
}

static ray_t* ray_verror(const char* code, const char* fmt, va_list ap) {
    /* Format into the thread's buffer first: it is the thread's last message
     * (ray_error_msg) even when no object can be made below, and the object
     * copies its own message from it. */
    ray_last_err_usage = NULL;
    int n = vsnprintf(ray_last_err_msg, sizeof(ray_last_err_msg), fmt, ap);
    size_t len = n < 0 ? 0 : (size_t)n;
    if (len >= sizeof(ray_last_err_msg)) {
        /* Cut at the cap, then not inside a character: both accessors
         * answer from this buffer, so both stay valid UTF-8. */
        len = utf8_cut_len(ray_last_err_msg, sizeof(ray_last_err_msg) - 1);
        ray_last_err_msg[len] = '\0';
    }
    if (n < 0) ray_last_err_msg[0] = '\0';
    return error_obj(code, len);
}

ray_t* ray_error(const char* code, const char* fmt, ...) {
    /* Enum-only save wrappers reconstruct errors with fmt == NULL. Give
     * this caller-environment error useful context without reusing stale TLS
     * text or changing the message behavior of any other error code. This
     * literal deliberately contains no printf conversions. */
    if (!fmt && code && strcmp(code, "fpenv") == 0)
        fmt = "compressed floating-point I/O requires default FP controls "
              "(FE_TONEAREST, masked exceptions, no FTZ/DAZ)";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        ray_t* err = ray_verror(code, fmt, ap);
        va_end(ap);
        return err;
    }
    /* No format string — skip va_list entirely for portability.  No message:
     * the thread's last message is cleared too, so no stale text from an
     * earlier error reads as this one's. */
    ray_last_err_msg[0] = '\0';
    ray_last_err_usage = NULL;
    return error_obj(code, 0);
}

void ray_error_free(ray_t* err) {
    /* Skip NULL and anything that isn't actually a RAY_ERROR — callers
     * often pass a result that might be either an error or a real value. */
    if (!err || !RAY_IS_ERR(err)) return;
    /* The static OOM sentinel lives in BSS, not the heap.  Freeing it
     * would corrupt the buddy allocator's bookkeeping. */
    if (err == RAY_OOM_OBJ) return;
    if (err->err_trace) { ray_release(err->err_trace); err->err_trace = NULL; }
    /* Both ray_free and ray_release_owned_refs short-circuit on RAY_IS_ERR
     * as a safety default (the refcount system deliberately does not track
     * error objects).  Retype the block to a leaf atom (-RAY_I64) so those
     * guards don't fire — an atom with no owned children is the safest
     * shape to pass through the standard free path.  The rc was already
     * 1 from ray_alloc, so ray_free will reclaim the block via the buddy
     * allocator.  From this point the caller must not touch err again. */
    err->type = -RAY_I64;
    ray_free(err);
}

/* The codes ray_err_code answers (#1943): one NUL-terminated copy of each
 * distinct code, kept for the life of the process, so that two answers can
 * be held at once and an answer outlives its error and its thread.
 *
 * An error's code is at most 7 bytes in its sdata (unterminated when full),
 * so a code and its NUL fit one 64-bit word: the copy is that word, stored
 * in a slot, and the answer points at the slot.  Slots live in open-address
 * hash tables: the first static, each later one twice the last, made when
 * the last is half full.  Codes are mostly the engine's own small
 * vocabulary, but a peer can send any code over IPC, so the tables grow as
 * the symbol table does for a peer's symbols, 32 to 64 bytes a code (an
 * 8-byte slot, tables grown at half load and the old ones kept),
 * and a lookup stays a few probes per table.  A lookup reads without a lock
 * (a slot and a table are published with release before they are counted);
 * a new code is added under the lock, after a second lookup, so equal codes
 * always answer one slot.  Only when no memory is left for a new table does
 * a new code answer the static "error". */
#define ERRC_T0_BITS 12
#define ERRC_TABLES  40
_Static_assert(sizeof(_Atomic(uint64_t)) == 8, "an error-code slot is one 8-byte word");
static _Atomic(uint64_t) g_errc_t0[1u << ERRC_T0_BITS];
static _Atomic(uint64_t)* _Atomic g_errc_tab[ERRC_TABLES] = { g_errc_t0 };
static _Atomic(int) g_errc_ntab = 1;
static uint64_t g_errc_used[ERRC_TABLES];   /* under the lock */
static atomic_flag g_errc_lock = ATOMIC_FLAG_INIT;

static inline unsigned errc_bits(int t) { return ERRC_T0_BITS + (unsigned)t; }
static inline uint64_t errc_hash(uint64_t k) { return k * UINT64_C(0x9E3779B97F4A7C15); }

/* The slot holding k in table t, or NULL when t does not hold it. */
static const char* errc_find_in(int t, uint64_t k) {
    _Atomic(uint64_t)* tab = atomic_load_explicit(&g_errc_tab[t], memory_order_acquire);
    unsigned bits = errc_bits(t);
    uint64_t mask = (UINT64_C(1) << bits) - 1, i = errc_hash(k) >> (64 - bits);
    for (;;) {
        uint64_t v = atomic_load_explicit(&tab[i], memory_order_acquire);
        if (v == k) return (const char*)&tab[i];
        if (!v) return NULL;
        i = (i + 1) & mask;
    }
}
static const char* errc_find(uint64_t k, int ntab) {
    for (int t = 0; t < ntab; t++) {
        const char* c = errc_find_in(t, k);
        if (c) return c;
    }
    return NULL;
}

const char* ray_err_code(ray_t* err) {
    if (!err || err->type != RAY_ERROR) return NULL;
    uint8_t n = err->slen > 7 ? 7 : err->slen;
    if (!n) return "";
    uint64_t k = 0;
    memcpy(&k, err->sdata, n);                 /* the code, NUL-padded */
    const char* code = errc_find(k, atomic_load_explicit(&g_errc_ntab, memory_order_acquire));
    if (code) return code;
    while (atomic_flag_test_and_set_explicit(&g_errc_lock, memory_order_acquire)) {}
    int ntab = atomic_load_explicit(&g_errc_ntab, memory_order_relaxed);
    code = errc_find(k, ntab);                 /* added meanwhile */
    if (!code) {
        int t = ntab - 1;
        uint64_t size = UINT64_C(1) << errc_bits(t);
        if (g_errc_used[t] * 2 >= size && ntab < ERRC_TABLES) {
            uint64_t nsize = size * 2;
            _Atomic(uint64_t)* nt = (_Atomic(uint64_t)*)ray_sys_alloc((size_t)nsize * sizeof(*nt));
            if (nt) {
                memset((void*)nt, 0, (size_t)nsize * sizeof(*nt));
                atomic_store_explicit(&g_errc_tab[ntab], nt, memory_order_release);
                atomic_store_explicit(&g_errc_ntab, ntab + 1, memory_order_release);
                t = ntab;
            }
        }
        /* a table past three quarters with no room to grow refuses */
        if (g_errc_used[t] * 4 < (UINT64_C(3) << errc_bits(t))) {
            _Atomic(uint64_t)* tab = atomic_load_explicit(&g_errc_tab[t], memory_order_relaxed);
            unsigned bits = errc_bits(t);
            uint64_t mask = (UINT64_C(1) << bits) - 1, i = errc_hash(k) >> (64 - bits);
            while (atomic_load_explicit(&tab[i], memory_order_relaxed)) i = (i + 1) & mask;
            atomic_store_explicit(&tab[i], k, memory_order_release);
            g_errc_used[t]++;
            code = (const char*)&tab[i];
        }
    }
    atomic_flag_clear_explicit(&g_errc_lock, memory_order_release);
    return code ? code : "error";
}

const char* ray_error_msg(void) {
    if (!ray_last_err_msg[0]) return NULL;
    return ray_last_err_msg;
}

const char* ray_err_msg(ray_t* err) {
    if (!err || !RAY_IS_ERR(err) || err == RAY_OOM_OBJ || !err->err_msg_len) return NULL;
    return (const char*)err->data;
}

ray_t* ray_err_trace(ray_t* err) {
    if (!err || !RAY_IS_ERR(err) || err == RAY_OOM_OBJ) return NULL;
    return err->err_trace;
}

void ray_err_set_trace(ray_t* err, ray_t* trace) {
    if (!err || !RAY_IS_ERR(err) || err == RAY_OOM_OBJ) {
        if (trace) ray_release(trace);
        return;
    }
    if (err->err_trace) ray_release(err->err_trace);
    err->err_trace = trace;
}

const char* ray_error_usage(void) {
    return ray_last_err_usage;
}

void ray_error_usage_set(const char* usage) {
    ray_last_err_usage = (usage && *usage) ? usage : NULL;
}

void ray_error_clear(void) {
    ray_last_err_usage = NULL;
    ray_last_err_msg[0] = '\0';
}

/* The thread's last-error state, saved before an evaluation whose error the
 * caller may drop and put back when it does, so a dropped error leaves no
 * message or usage behind. */
void ray_error_state_save(ray_error_state_t* s) {
    memcpy(s->msg, ray_last_err_msg, sizeof s->msg);
    s->usage = ray_last_err_usage;
}

void ray_error_state_restore(const ray_error_state_t* s) {
    memcpy(ray_last_err_msg, s->msg, sizeof ray_last_err_msg);
    ray_last_err_usage = s->usage;
}

/* ===== Lifecycle ===== */

static ray_runtime_t* runtime_create_impl(const char* sym_path,
                                           ray_err_t* out_sym_err) {
    if (out_sym_err) *out_sym_err = RAY_OK;

    /* Init subsystems */
    ray_heap_init();
    ray_sym_init();

    /* Allocate runtime and set __VM + total_ram BEFORE any file I/O so
     * that ray_error() has a live VM to record diagnostics against and
     * allocations are bounded by the budget. */
    ray_runtime_t* rt = (ray_runtime_t*)ray_sys_alloc(sizeof(ray_runtime_t));
    if (!rt) return NULL;
    memset(rt, 0, sizeof(*rt));

    /* Create main VM (id=0) */
    rt->n_vms = 1;
    rt->vms = (ray_vm_t**)ray_sys_alloc(sizeof(ray_vm_t*));
    if (!rt->vms) { ray_sys_free(rt); return NULL; }
    rt->vms[0] = (ray_vm_t*)ray_sys_alloc(sizeof(ray_vm_t));
    if (!rt->vms[0]) { ray_sys_free(rt->vms); ray_sys_free(rt); return NULL; }
    ray_vm_init(rt->vms[0], 0);
    __VM = rt->vms[0];

    /* Detect total physical RAM (informational — surfaced via .sys.info and
     * used as a sanity bound for the sym-file pre-load check below). There is
     * NO enforced memory ceiling: the heap is out-of-core and spills to a
     * file-backed mapping once its anon footprint reaches the watermark (see
     * heap_add_pool), whose default is ram_limit below. */
#ifdef RAY_OS_WINDOWS
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        rt->total_ram = (int64_t)ms.ullTotalPhys;
    else
        rt->total_ram = (int64_t)(4ULL << 30);
#else
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psize > 0)
        rt->total_ram = (int64_t)((double)pages * (double)psize);
    else
        rt->total_ram = (int64_t)(4ULL << 30);
#endif
    /* A container / cgroup limit below host RAM is where the OOM killer
     * actually fires, so the spill threshold defaults to the smaller of the
     * two (#688).  An explicit -m / ray_heap_set_anon_watermark still wins. */
    rt->ram_limit = rt->total_ram;
    {
        int64_t cg = ray_os_cgroup_mem_limit();
        if (cg > 0 && cg < rt->ram_limit) {
            rt->ram_limit = cg;
            ray_os_cgroup_mem_dir(rt->mem_cg, sizeof(rt->mem_cg));
        }
    }

    /* __RUNTIME must be visible before ray_sym_load so the sym-load size
     * check and ray_error() both operate against the live runtime. */
    __RUNTIME = rt;

    /* Load persisted symbol table BEFORE ray_lang_init interns builtins.
     * Ordering: __VM + total_ram are live so file I/O errors surface via
     * ray_error() and the sym-file size guard has a bound.  Still before
     * ray_lang_init so persisted user symbol IDs keep their slots and
     * builtins append afterwards. */
    if (sym_path) {
        /* Pre-flight size check: reject an implausibly large sym file (more
         * than half of physical RAM) before ever touching ray_col_load.
         *
         * errno handling: ENOENT is the normal first-run case and stays
         * RAY_OK; any *other* stat failure (EACCES, ENOTDIR, EIO, …) is
         * a real problem and must be surfaced as RAY_ERR_IO, otherwise
         * the caller would silently continue with an empty sym table
         * and later hit the "divergence" class of bugs this entrypoint
         * was added to avoid. */
        struct stat st;
        if (stat(sym_path, &st) == 0) {
            /* Allow the sym file itself plus some working headroom (2x).
             * A well-formed sym file is a list of interned strings; the
             * in-memory footprint is bounded by file size within a small
             * constant factor. */
            if (st.st_size > 0 &&
                (int64_t)st.st_size > rt->total_ram / 2) {
                if (out_sym_err) *out_sym_err = RAY_ERR_OOM;
                /* Continue startup with empty sym table; caller decides
                 * whether to treat this as fatal. */
            } else {
                ray_err_t sym_err = ray_sym_load(sym_path);
                if (out_sym_err) *out_sym_err = sym_err;
                /* RAY_ERR_CORRUPT and I/O errors are non-fatal here:
                 * caller inspects out_sym_err to decide recovery. */
            }
        } else if (errno != ENOENT) {
            if (out_sym_err) *out_sym_err = RAY_ERR_IO;
        }
        /* ENOENT: leave out_sym_err = RAY_OK — absent sym file is the
         * normal first-run case. */
    }

    /* Init language (env + builtins) — must be after __VM is set and
     * after sym_load so persisted user IDs keep their slots. */
    ray_lang_init();

    return rt;
}

ray_runtime_t* ray_runtime_create(int argc, char** argv) {
    (void)argc; (void)argv;
    return runtime_create_impl(NULL, NULL);
}

ray_runtime_t* ray_runtime_create_with_sym(const char* sym_path) {
    return runtime_create_impl(sym_path, NULL);
}

ray_runtime_t* ray_runtime_create_with_sym_err(const char* sym_path,
                                               ray_err_t* out_sym_err) {
    return runtime_create_impl(sym_path, out_sym_err);
}

/* ===== Main event loop accessors =====
 * The poll is opaque to runtime.h (stored as `void*`) so adding it
 * doesn't drag poll.h into every TU that includes runtime.h.  Set
 * once by main.c after ray_poll_create; read by runtime-level
 * builtins (.sys.listen, .sys.cmd "listen N"). */

void ray_runtime_set_poll(void* poll) {
    if (__RUNTIME) __RUNTIME->poll = poll;
}

void* ray_runtime_get_poll(void) {
    return __RUNTIME ? __RUNTIME->poll : NULL;
}

void ray_runtime_set_sys_args(void* dict) {
    if (!__RUNTIME) return;
    if (__RUNTIME->sys_args) ray_release((ray_t*)__RUNTIME->sys_args);
    __RUNTIME->sys_args = dict;
}

void* ray_runtime_get_sys_args(void) {
    return __RUNTIME ? __RUNTIME->sys_args : NULL;
}

/* ===== Memory Budget API ===== */

int64_t ray_sys_total_ram(void) {
    return __RUNTIME ? __RUNTIME->total_ram : 0;
}

int64_t ray_sys_ram_limit(void) {
    return __RUNTIME ? __RUNTIME->ram_limit : 0;
}

void ray_sys_mem_flush(void) {
    if (__RUNTIME && __RUNTIME->mem_cg[0]) (void)ray_os_cgroup_stat_flush(__RUNTIME->mem_cg);
}

int8_t ray_obj_type(ray_t* v) {
    return v ? v->type : 0;
}

uint8_t ray_obj_attrs(ray_t* v) {
    return v ? v->attrs : 0;
}

int64_t ray_vec_get_i64(ray_t* vec, int64_t idx) {
    if (!vec || idx < 0 || idx >= vec->len) return 0;
    if (vec->type == RAY_I64 || vec->type == RAY_TIMESPAN || vec->type == RAY_TIMESTAMP) {
        return ((const int64_t*)ray_data(vec))[idx];
    }
    if (vec->type == RAY_I32 || vec->type == RAY_DATE || vec->type == RAY_TIME) {
        return ((const int32_t*)ray_data(vec))[idx];
    }
    if (vec->type == RAY_I16) return ((const int16_t*)ray_data(vec))[idx];
    if (vec->type == RAY_U8 || vec->type == RAY_BOOL) return ((const uint8_t*)ray_data(vec))[idx];
    return 0;
}

double ray_vec_get_f64(ray_t* vec, int64_t idx) {
    if (!vec || idx < 0 || idx >= vec->len) return 0.0;
    if (vec->type == RAY_F64) return ((const double*)ray_data(vec))[idx];
    if (vec->type == RAY_F32) return ((const float*)ray_data(vec))[idx];
    return 0.0;
}

int64_t ray_vec_get_sym_id(ray_t* vec, int64_t idx) {
    if (!vec || idx < 0 || idx >= vec->len) return 0;
    if (vec->type != RAY_SYM) return 0;
    return ray_read_sym(ray_data(vec), idx, vec->type, vec->attrs);
}

void ray_runtime_destroy(ray_runtime_t* rt) {
    if (!rt) return;

    /* A poll still attached is emptied while everything its connections,
     * hooks and timers use is there; the host's ray_poll_destroy ends it. */
    ray_poll_empty((ray_poll_t*)rt->poll);

    /* What a builtin set in this runtime ends with it (#2341): the next one
     * starts from the defaults, with no journal open and no interrupt
     * pending.  The journal may hold an error object, so it goes before the
     * heap. */
    ray_journal_runtime_end();
    ray_ipc_settings_reset();
    ray_qlog_reset();
    ray_join_set_par_min(RAY_JOIN_PAR_MIN_DEFAULT);
    ray_clear_interrupt();
    ray_repl_runtime_end();
    ray_idx_uses_reset();
    /* The values `require` kept are heap objects: released before the
     * globals and the heap go. */
    ray_require_runtime_end();

    /* The lazy hash cache holds column references: release them while the
     * heap and the globals that share those columns are still alive. */
    ray_idx_lazy_clear();

    ray_lang_destroy();

    /* Free VMs */
    for (int32_t i = 0; i < rt->n_vms; i++) {
        ray_vm_t* vm = rt->vms[i];
        if (vm->raise_val) ray_release(vm->raise_val);
        if (vm->return_val) ray_release(vm->return_val);
        if (vm->trace) { ray_release(vm->trace); vm->trace = NULL; }
        if (vm->exec_area) { ray_sys_free(vm->exec_area); vm->exec_area = NULL; }
        ray_sys_free(vm);
    }
    ray_sys_free(rt->vms);

    if (rt->sys_args) { ray_release((ray_t*)rt->sys_args); rt->sys_args = NULL; }

    __VM = NULL;
    __RUNTIME = NULL;

    /* The profiler rings hold `const char* msg` pointers whose backing
     * (sym-arena strings, fn-object aux bytes) dies with the runtime.
     * A process that re-initializes the runtime (the test harness does)
     * must not let spans from a dead runtime survive into the next one —
     * .sys.prof would strlen dangling pointers. Drop both rings here. */
    g_ray_profile.active = false;
    g_ray_profile.n = 0;
    g_ray_profile_last.n = 0;

    /* exec_group's DICT code stash (thread-local, for a later count-
     * distinct) is heap memory: free this thread's before the heap goes and
     * mark every other thread's stale, or the next runtime's first group-by
     * frees a pointer into the dead heap (#865). */
    ray_dict_cd_runtime_gone();

    ray_parted_cache_clear();
    ray_sym_destroy();
    ray_enccol_runtime_end();
    ray_heap_destroy();

    /* the writebacks the runtime handed over served, their thread joined */
    (void)ray_file_writeback_errors();

    ray_sys_free(rt);
}
