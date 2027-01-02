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

#ifndef RAY_OS_WINDOWS
  #define _GNU_SOURCE
#endif

#include "store/enccol.h"    /* ray_enccol_cache_trim after a request */
#include "core/ipc.h"
#include "core/platform.h"    /* ray_vm_advise_program */
#include "core/ipc_limits.h"
#include "core/mcast.h"
#include "core/timer.h"
#include "core/shm.h"
#include "core/rdma.h"
#include "mem/heap.h"
#include "mem/sys.h"
#include "ops/ops.h"
#include "store/journal.h"
#include <string.h>
#include <limits.h>
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>

#ifdef RAY_OS_WINDOWS
  #define WIN32_LEAN_AND_MEAN
  #include <io.h>      /* dup, dup2, close */
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <unistd.h>
  #include <sys/socket.h>
#endif

#if defined(__linux__)
  #include <sys/epoll.h>
  #include <sys/un.h>
  #include <sys/stat.h>
  #include <fcntl.h>
  #include <poll.h>
  #include <time.h>
  #define RAY_IPC_MAX_EVENTS 64
  /* The transports live here: memfd and eventfd for the rings, abstract
   * Unix sockets to hand them over, verbs for remote memory. */
  #define RAY_IPC_XPORT 1
#elif defined(__APPLE__)
  #include <sys/event.h>
  #define RAY_IPC_MAX_EVENTS 64
#endif

#include "core/runtime.h"
#include "lang/eval.h"
#include "lang/format.h"   /* ray_fmt — query text for the stats log */
#include "core/qlog.h"     /* query-statistics ring */
#include "lang/env.h"
#include "lang/internal.h"
#include "table/sym.h"

static void mark_ipc_literal_fallbacks(ray_t* obj) {
    if (!obj || RAY_IS_ERR(obj) || obj->type != RAY_LIST)
        return;

    obj->attrs |= RAY_EVAL_LITERAL_FALLBACK;
    ray_t** elems = (ray_t**)ray_data(obj);
    for (int64_t i = 0; i < ray_len(obj); i++)
        mark_ipc_literal_fallbacks(elems[i]);
}

void ray_ipc_mark_request_args(ray_t* msg) {
    if (!msg || RAY_IS_ERR(msg) || msg->type != RAY_LIST) return;
    ray_t** elems = (ray_t**)ray_data(msg);
    for (int64_t i = 1; i < ray_len(msg); i++)
        mark_ipc_literal_fallbacks(elems[i]);
}

/* ===== Compression (delta + RLE) ===== */

size_t ray_ipc_compress(const uint8_t* src, size_t len,
                        uint8_t* dst, size_t dst_cap)
{
    return ray_ipc_compress_at(src, len, dst, dst_cap,
                               (size_t)RAY_IPC_COMPRESS_THRESHOLD);
}

size_t ray_ipc_link_threshold(ray_sock_t fd)
{
    return ray_sock_peer_is_local(fd) ? RAY_IPC_COMPRESS_NEVER
                                      : (size_t)RAY_IPC_COMPRESS_THRESHOLD;
}

size_t ray_ipc_compress_at(const uint8_t* src, size_t len,
                           uint8_t* dst, size_t dst_cap, size_t threshold)
{
    /* RAY_IPC_COMPRESS_NEVER is SIZE_MAX, so this rejects every length. */
    if (len <= threshold) return 0;

    /* Step 1: delta-encode into temporary buffer */
    uint8_t* delta = (uint8_t*)ray_alloc_raw(len);
    if (!delta) return 0;

    delta[0] = src[0];
    for (size_t i = 1; i < len; i++)
        delta[i] = (uint8_t)(src[i] - src[i - 1]);

    /* Step 2: RLE-compress the delta stream */
    size_t di = 0;
    size_t si = 0;

    while (si < len) {
        if (si + 1 < len && delta[si] == delta[si + 1]) {
            uint8_t val = delta[si];
            size_t run = 1;
            while (si + run < len && delta[si + run] == val && run < 127)
                run++;
            if (di + 2 > dst_cap) { ray_free_raw(delta); return 0; }
            dst[di++] = (uint8_t)run;
            dst[di++] = val;
            si += run;
        } else {
            size_t start = si;
            size_t llen = 0;
            while (si < len && llen < 128) {
                if (si + 1 < len && delta[si] == delta[si + 1])
                    break;
                si++;
                llen++;
            }
            if (di + 1 + llen > dst_cap) { ray_free_raw(delta); return 0; }
            dst[di++] = (uint8_t)(-(int8_t)llen);
            memcpy(dst + di, delta + start, llen);
            di += llen;
        }
    }

    ray_free_raw(delta);
    if (di >= len) return 0;
    return di;
}

size_t ray_ipc_decompress(const uint8_t* src, size_t clen,
                          uint8_t* dst, size_t dst_len)
{
    uint8_t* decoded = (uint8_t*)ray_alloc_raw(dst_len);
    if (!decoded) return 0;

    size_t si = 0;
    size_t di = 0;

    while (si < clen && di < dst_len) {
        int8_t count = (int8_t)src[si++];
        if (count > 0) {
            if (si >= clen) { ray_free_raw(decoded); return 0; }
            uint8_t val = src[si++];
            size_t n = (size_t)count;
            if (di + n > dst_len) { ray_free_raw(decoded); return 0; }
            memset(decoded + di, val, n);
            di += n;
        } else {
            size_t n = (size_t)(-(int)count);
            if (si + n > clen || di + n > dst_len) {
                ray_free_raw(decoded);
                return 0;
            }
            memcpy(decoded + di, src + si, n);
            si += n;
            di += n;
        }
    }

    /* Un-delta */
    if (di == 0) { ray_free_raw(decoded); return 0; }
    dst[0] = decoded[0];
    for (size_t i = 1; i < di; i++)
        dst[i] = (uint8_t)(decoded[i] + dst[i - 1]);

    ray_free_raw(decoded);
    return di;
}

/* ===== Shared protocol helpers ===== */

#define RAY_IPC_PHASE_HANDSHAKE 0
#define RAY_IPC_PHASE_HEADER    1
#define RAY_IPC_PHASE_PAYLOAD   2
#define RAY_IPC_PHASE_CREDS     3

static int64_t g_tx_limit_bytes  = RAY_IPC_TX_DEFAULT_BYTES;
static int64_t g_tx_limit_frames = 0;   /* unlimited */

/* ===== Connection hooks (.ipc.on.*) =====
 *
 * Five user-settable lambdas that intercept the connection lifecycle.
 * Lookup is by interned sym id; we cache the ids in `hook_syms[]` so the
 * fast path is a single ray_env_get + RAY_LAMBDA-type check per dispatch.
 *
 * `__VM->ipc_handle` is the per-thread value `.ipc.handle` reads back
 * to Rayfall.  Each dispatch saves/restores it around the invocation,
 * so a hook that opens its own connection (calling `.ipc.handle` inside
 * a nested `.ipc.send` round-trip) still sees the outer handle when its
 * body resumes.  Default value -1 means "no hook is currently on the
 * stack" — exposed verbatim through the builtin.
 *
 * Errors:
 *   - on.open / on.close / on.async: logged to stderr, swallowed.
 *   - on.sync: error becomes the response (same as a raw `eval` error).
 *   - on.auth: error treated as reject (handshake refused). */

/* Hook indices must match the order in `src/lang/env.c`
 * (g_ipc_hook_syms[]) — the `ray_sym_ipc_hook(idx)` getter assumes this
 * mapping.  Keep them in lockstep. */
enum {
    IPC_HOOK_OPEN  = 0,
    IPC_HOOK_CLOSE = 1,
    IPC_HOOK_SYNC  = 2,
    IPC_HOOK_ASYNC = 3,
    IPC_HOOK_AUTH  = 4,
    IPC_HOOK_COUNT = 5,
};

/* The IPC dispatch context — which connection's hook/eval is on this
 * thread's stack, and the poll it lives in — is per-thread state and
 * therefore lives on the VM (__VM->ipc_handle / __VM->ipc_poll, see
 * core/runtime.h).  Connection handles are selector ids, so resolving
 * one needs the poll: inside a hook / inbound eval that's the poll
 * that fired it; everywhere else (REPL, scripts) it's the runtime's
 * main poll. */

static int64_t ipc_ctx_handle(void) {
    return __VM ? __VM->ipc_handle : -1;
}

static ray_poll_t* ipc_ctx_poll(void) {
    return __VM ? (ray_poll_t*)__VM->ipc_poll : NULL;
}

typedef struct { int64_t handle; uint64_t serial; ray_poll_t* poll; } ipc_ctx_t;

static void ipc_ctx_restore(ipc_ctx_t c) {
    if (!__VM) return;
    __VM->ipc_handle = c.handle;
    __VM->ipc_serial = c.serial;
    __VM->ipc_poll   = c.poll;
}

/* The connection at `handle` is the one served from here on; answers what
 * ipc_ctx_restore gives back. */
static ipc_ctx_t ipc_ctx_enter(int64_t handle, ray_poll_t* poll) {
    ipc_ctx_t prev = { ipc_ctx_handle(), __VM ? __VM->ipc_serial : 0, ipc_ctx_poll() };
    if (!poll) poll = prev.poll;
    ray_selector_t* sel = ray_poll_get(poll, handle);
    ipc_ctx_restore((ipc_ctx_t){ handle, sel ? sel->serial : 0, poll });
    return prev;
}

static _Thread_local bool g_auto_journal_eval = false;

bool ray_ipc_auto_journal_eval(void) {
    return g_auto_journal_eval;
}

bool ray_ipc_set_auto_journal_eval(bool enabled) {
    bool prev = g_auto_journal_eval;
    g_auto_journal_eval = enabled;
    return prev;
}

#ifdef DEBUG
void ray_ipc_set_auto_journal_eval_for_test(bool enabled) {
    g_auto_journal_eval = enabled;
}
#endif

ray_poll_t* ray_ipc_active_poll(void) {
    ray_poll_t* p = ipc_ctx_poll();
    return p ? p : (ray_poll_t*)ray_runtime_get_poll();
}

ray_poll_t* ray_ipc_context_poll(void) {
    return ipc_ctx_poll();
}

int64_t ray_ipc_current_handle(void) {
    return ipc_ctx_handle();
}

bool ray_ipc_current_open(void) {
    return __VM && ray_poll_still(ipc_ctx_poll(), __VM->ipc_handle, __VM->ipc_serial);
}

/* Fetch the hook lambda if one is installed and is in fact a lambda.
 * Non-lambda bindings (cleared via `set .ipc.on.X 0` or never bound)
 * yield NULL — caller falls back to default behaviour.  Returns a
 * borrowed ref; do not release.  Sym IDs come from env.c's central
 * cache, so a runtime destroy/recreate cycle invalidates them in one
 * place and the lookup here always sees IDs from the current sym
 * table. */
static ray_t* hook_lookup(int idx) {
    int64_t sym = ray_sym_ipc_hook(idx);
    if (sym < 0) return NULL;
    ray_t* fn = ray_env_get(sym);
    if (!fn || fn->type != RAY_LAMBDA) return NULL;
    return fn;
}

/* ── Temporary VM for a hook on a VM-less thread (#569) ──────────────
 *
 * `__VM` is bound only by ray_runtime_create, so any thread an embedder
 * drives IPC from — the FFI teardown path in particular — has none.  #565
 * made the *no hook installed* case safe by letting ray_env_get fall
 * through to globals, which left this question open: with a hook actually
 * bound, call_fn1 would run user code with __VM == NULL.
 *
 * A hook is user code and should behave the same wherever the event came
 * from, so bind a VM for the duration rather than skipping the hook
 * (silent, and invisible at the call site) or failing the close (which
 * would break the FFI teardown that runtime.c:50-54 explicitly supports).
 *
 * Binding also restores `.ipc.handle` inside the hook: ipc_ctx_enter stores
 * through __VM and returns early without one, so on a VM-less thread the
 * hook would otherwise see a handle of -1.
 *
 * ray_vm_t is ~68 KB, too large for a teardown-path stack, so it comes
 * from the buddy heap (process-wide and already live — the heap belongs to
 * the runtime, not the thread).  Teardown mirrors ray_runtime_destroy:
 * release raise_val and trace, then free.  Grown scope frames are not
 * walked, matching that same teardown — a hook that returns normally has
 * already popped its scopes. */
typedef struct { ray_vm_t* owned; ray_t* exec; } hook_vm_t;

static bool hook_vm_bind(hook_vm_t* hv) {
    hv->owned = NULL;
    hv->exec = NULL;
    if (__VM) return true;                      /* already on a VM thread */
    ray_vm_t* vm = (ray_vm_t*)ray_alloc_raw(sizeof(ray_vm_t));
    if (!vm) {
        /* Skipping a hook the operator installed is worth a line, matching
         * how this file reports every other hook failure. */
        fprintf(stderr, "ipc: cannot bind a VM for hook dispatch (out of memory); hook skipped\n");
        return false;
    }
    ray_vm_init(vm, -1);                        /* id -1: not a pool VM */
    /* The hook's calls run in an exec area from this thread's heap, not
     * in a sys mapping made and unmade per dispatch. */
    hv->exec = ray_alloc(sizeof(ray_exec_t));
    if (hv->exec && !RAY_IS_ERR(hv->exec)) vm->exec_area = ray_data(hv->exec);
    else { hv->exec = NULL; vm->exec_busy = true; }
    __VM = vm;
    hv->owned = vm;
    return true;
}

static void hook_vm_unbind(hook_vm_t* hv) {
    if (!hv->owned) return;
    if (hv->owned->raise_val) ray_release(hv->owned->raise_val);
    if (hv->owned->return_val) ray_release(hv->owned->return_val);
    if (hv->owned->trace) ray_release(hv->owned->trace);
    if (hv->exec) { ray_free(hv->exec); hv->exec = NULL; }
    __VM = NULL;
    ray_free_raw(hv->owned);
    hv->owned = NULL;
}

/* Drop a result that may be an error.  An error object is not reference counted:
 * ray_release leaves it alone, so each one that was released was a block left behind
 * in the server.  A reply sent with the verbose flag holds its error as a cell of the
 * [captured, result] list, which ray_release does not look into either. */
static void ipc_drop(ray_t* r) {
    if (!r || r == RAY_NULL_OBJ) return;
    if (RAY_IS_ERR(r)) { ray_error_free(r); return; }
    if (r->type == RAY_LIST && r->rc == 1) {
        ray_t** cells = (ray_t**)ray_data(r);
        for (int64_t i = 0; i < r->len; i++)
            if (cells[i] && RAY_IS_ERR(cells[i])) { ray_error_free(cells[i]); cells[i] = NULL; }
    }
    ray_release(r);
}

/* The request being served on this thread: when it arrived and when it was
 * taken up (RAY_TIMESTAMP units), 0 / 0 for unknown (#2810).  Saved and
 * restored around every request, so a nested one does not leave its own
 * behind, and cleared around a connection's open and close hooks, which
 * are no request: a hook for one connection that runs inside another's
 * request (an .ipc.close it evaluates, a teardown its nested wait sees)
 * must not report that request's arrival as its own. */
static _Thread_local int64_t g_req_arrived_ns;
static _Thread_local int64_t g_req_started_ns;

/* Call a single-arg hook for lifecycle events (on.open / on.close).
 * Errors are logged and swallowed — a buggy logging hook must never
 * wedge connection teardown.  `poll` is the poll the connection lives
 * in, exposed thread-locally so the hook body can use the handle with
 * `.ipc.post` / `.ipc.send` / `.ipc.close`. */
static void hook_call_lifecycle(ray_poll_t* poll, int idx, int64_t handle) {
    if (poll && poll->hooks_off) return;
    ray_t* fn = hook_lookup(idx);
    if (!fn) return;
    hook_vm_t hv;
    if (!hook_vm_bind(&hv)) return;
    ray_t* arg = make_i64(handle);
    if (!arg || RAY_IS_ERR(arg)) {
        if (arg) ray_release(arg);
        hook_vm_unbind(&hv);
        return;
    }
    int64_t prev_arrived = g_req_arrived_ns, prev_started = g_req_started_ns;
    g_req_arrived_ns = g_req_started_ns = 0;
    ipc_ctx_t prev = ipc_ctx_enter(handle, poll);
    ray_t* r = call_fn1(fn, arg);
    ipc_ctx_restore(prev);
    g_req_arrived_ns = prev_arrived;
    g_req_started_ns = prev_started;
    if (r && RAY_IS_ERR(r)) {
        const char* name = (idx == IPC_HOOK_OPEN) ? ".ipc.on.open" : ".ipc.on.close";
        fprintf(stderr, "ipc: %s hook raised an error (handle=%lld)\n",
                name, (long long)handle);
    }
    ray_release(arg);
    ipc_drop(r);
    hook_vm_unbind(&hv);
}

/* Release the password atom the auth hook was given, clearing its bytes
 * first when this is the last reference to them (#2589).  A hook that
 * kept the string keeps it whole. */
static void ipc_release_secret(ray_t* p) {
    bool last = ray_atomic_load(&p->rc) == 1;
    if (last && ray_str_len(p) >= 7) {          /* long: the bytes are a vector of their own */
        if (ray_atomic_load(&p->obj->rc) != 1) last = false;
    }
    if (last) ray_wipe_secret("hook password", (void*)ray_str_ptr(p), ray_str_len(p));
    ray_release(p);
}

/* Call the on.auth hook with (user, pass) string atoms.  Returns:
 *  -  1 → hook ran and returned truthy; caller continues the handshake.
 *  -  0 → hook ran and returned falsy (or errored); caller rejects.
 *  - -1 → no hook installed; caller uses the existing pass-through.
 * The constant-time secret compare in validate_creds always runs first,
 * so this hook can only narrow access — never widen it. */
/* Not VM-bound, unlike hook_call_lifecycle: this runs only from inside
 * ray_poll_run, on a thread that necessarily has a VM.  If a future path
 * ever drives the handshake from an embedder's own thread, it needs the
 * same hook_vm_bind treatment (#569). */
static int hook_call_auth(ray_poll_t* poll, int64_t handle,
                          const uint8_t* cred_buf, uint8_t cred_len) {
    ray_t* fn = hook_lookup(IPC_HOOK_AUTH);
    if (!fn) return -1;

    /* Split user:pass exactly the way validate_creds does — colon-
     * separated, with the leading user part possibly empty.  Strip the
     * trailing NUL the client appends so the hook sees clean strings. */
    const char* creds = (const char*)cred_buf;
    const char* colon = memchr(creds, ':', cred_len);
    const char* upart = creds;
    size_t      ulen  = colon ? (size_t)(colon - creds) : 0;
    const char* ppart = colon ? colon + 1 : creds;
    size_t      plen  = colon ? (size_t)(cred_len - (ppart - creds))
                              : (size_t)cred_len;
    if (plen > 0 && ppart[plen - 1] == '\0') plen--;

    ray_t* u = ray_str(upart, ulen);
    ray_t* p = ray_str(ppart, plen);
    if (!u || !p || RAY_IS_ERR(u) || RAY_IS_ERR(p)) {
        if (u && !RAY_IS_ERR(u)) ray_release(u);
        if (p && !RAY_IS_ERR(p)) ray_release(p);
        return 0;  /* allocation failure → reject conservatively */
    }
    ipc_ctx_t prev = ipc_ctx_enter(handle, poll);
    ray_t* r = call_fn2(fn, u, p);
    ipc_ctx_restore(prev);
    ray_release(u);

    int ok;
    if (!r || RAY_IS_ERR(r)) {
        fprintf(stderr, "ipc: .ipc.on.auth hook raised an error — rejecting\n");
        ok = 0;
        ray_raise_clear();   /* the hook's uncaught (raise x) value: nothing reads it */
    } else {
        ok = is_truthy(r) ? 1 : 0;
    }
    /* The answer first: a hook that answers its password, as (fn [u p] p)
     * or (list p), or raises it, holds it until the answer and the raised
     * value go, and only then is the last reference ours to clear (#2589). */
    ipc_drop(r);
    ipc_release_secret(p);
    return ok;
}

/* A partially-sent multicast frame lives on sel->tx.buf until EPOLLOUT/
 * EVFILT_WRITE drains it.  Any OTHER write to the same fd (a sync RESP, an
 * async push) must not splice its bytes into the middle of that half-sent
 * frame, or the peer parses the two framings into each other and the stream
 * for that connection is corrupt.  Flush the queued remainder first, blocking
 * on write-readiness the way ray_sock_send already does, so the direct write
 * that follows starts on a frame boundary.  Fast-path returns 0 when nothing
 * is queued (the common, non-subscriber case).  Returns -1 on socket error. */
#ifdef RAY_IPC_XPORT
/* The socket of an upgraded connection carries nothing but the peer's
 * going: readable, it has closed (or sent what it must not).  -3 then. */
static int conn_sock_gone(ray_selector_t* sel)
{
    char b;
    ssize_t n = recv((ray_sock_t)sel->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n >= 0) return -3;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    return -3;
}

static int64_t xport_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
#define XPORT_SPIN_NS 20000
#endif

/* Block until the connection has something to read: its socket, or,
 * once upgraded, its transport — a short spin on the ring, then a sleep
 * on the transport's descriptor and the socket together.  Returns 1
 * readable, 0 timed out, -1 error, -2 interrupted by a signal, -3 the
 * peer is gone (the socket of an upgraded connection spoke). */
static int conn_wait_readable(ray_selector_t* sel, int wait_ms)
{
    ray_xport_t* x = sel->xport;
    /* Still reading the socket (the peer's last TCP frame not yet in):
     * that is where the next bytes come from. */
    if (!x || sel->rx_on_sock) return ray_sock_wait_readable_intr((ray_sock_t)sel->fd, wait_ms);
#ifdef RAY_IPC_XPORT
    if (x->ops->pending(x)) return 1;
    int64_t until = xport_now_ns() + XPORT_SPIN_NS;
    do {
        if (x->ops->pending(x)) return 1;
    } while (xport_now_ns() < until);
    if (!x->ops->prepare_sleep(x, true, false)) return 1;
    struct pollfd p[2] = { { x->event_fd, POLLIN, 0 }, { (int)sel->fd, POLLIN, 0 } };
    int r = poll(p, 2, wait_ms);
    int e = errno;
    x->ops->woke(x);
    if (r < 0) return e == EINTR ? -2 : -1;
    if (r == 0) return x->ops->pending(x) ? 1 : 0;
    if (p[1].revents && !x->ops->pending(x)) {
        int gone = conn_sock_gone(sel);
        if (gone < 0) return gone;
    }
    return 1;
#else
    return -1;
#endif
}

#ifdef RAY_IPC_XPORT
/* The transport side of ray_send_until (core/sock.h): a full ring waits for
 * the peer to read, the socket watched meanwhile so a peer that died with
 * the ring full is noticed. */
static int64_t xport_io_write(void* ctx, const uint8_t* buf, size_t len)
{
    ray_selector_t* sel = (ray_selector_t*)ctx;
    int64_t n = sel->xport->ops->write(sel->xport, buf, (int64_t)len, false);
    if (n < 0) errno = EPIPE;
    return n;
}

static int xport_io_wait(void* ctx, int wait_ms)
{
    ray_selector_t* sel = (ray_selector_t*)ctx;
    ray_xport_t* x = sel->xport;
    /* A transport may not ring for returned room: look again soon. */
    if (wait_ms < 0 || wait_ms > 100) wait_ms = 100;
    /* Room is all that is waited for: inbound bytes nobody is reading
     * right now must not keep the writer awake.  A socket still read
     * (rx_on_sock) may hold the peer's frames: only its hangup counts. */
    if (x->ops->prepare_sleep(x, false, true)) {
        short sev = sel->rx_on_sock ? POLLRDHUP : POLLIN;
        struct pollfd p[2] = { { x->event_fd, POLLIN, 0 }, { (int)sel->fd, sev, 0 } };
        poll(p, 2, wait_ms);
        x->ops->woke(x);
        if (p[1].revents && (sel->rx_on_sock || conn_sock_gone(sel) < 0)) {
            errno = EPIPE;
            return -1;
        }
    }
    return 0;
}

static int64_t xport_io_now(void* ctx)
{
    (void)ctx;
    return ray_time_now_ms();
}
#endif

/* Write all of `buf` to the connection, wherever its bytes go, bounded by
 * the deadline as ray_sock_send_until is (core/sock.h): no write starts once
 * it is reached, after a wait for room included. */
static int64_t conn_send_all_raw(ray_selector_t* sel, const uint8_t* buf, size_t len,
                                 int64_t deadline_ms)
{
    ray_xport_t* x = sel->xport;
    if (!x) return ray_sock_send_until((ray_sock_t)sel->fd, buf, len, deadline_ms);
#ifdef RAY_IPC_XPORT
    const ray_send_io_t io = { xport_io_write, xport_io_wait, xport_io_now, sel };
    return ray_send_until(&io, buf, len, deadline_ms);
#else
    errno = EPIPE;
    return -1;
#endif
}

/* The same, unless an earlier frame was cut short; a write that fails, its
 * deadline included, cuts this one. */
static int64_t conn_send_all(ray_selector_t* sel, const uint8_t* buf, size_t len,
                             int64_t deadline_ms)
{
    if (sel->tx_cut) { errno = EPIPE; return -1; }
    int64_t n = conn_send_all_raw(sel, buf, len, deadline_ms);
    if (n < 0) {
        sel->tx_cut = true;
        if (!sel->xport && (errno == EPIPE || errno == ECONNRESET)) sel->peer_gone = true;
    }
    return n;
}

static int conn_tx_drain_blocking(ray_poll_t* poll, ray_selector_t* sel,
                                  int64_t deadline_ms)
{
    if (!sel || !sel->tx.buf) return 0;
    while (sel->tx.buf) {
        ray_poll_buf_t* buf = sel->tx.buf;
        int64_t rem = buf->size - buf->offset;
        if (ray_poll_tx_expired(sel, buf)) { errno = ETIMEDOUT; return -1; }   /* as ray_poll_tx_flush */
        /* A frame with a deadline of its own (.ipc.send.cb) is written
         * until the earlier of the two only.  The write starts no byte once
         * that is reached (core/sock.h): not when this frame comes up after
         * the ones before it, not after a short write, and not when room
         * appears after a wait (the write fails, cutting the stream). */
        int64_t until = deadline_ms;
        if (buf == sel->tx.timed && (until < 0 || sel->tx.timed_until < until))
            until = sel->tx.timed_until;
        if (rem > 0 &&
            conn_send_all(sel, buf->data + buf->offset, (size_t)rem,
                          until) < 0)
            return -1;
        ray_poll_tx_pop(sel);
    }
    ray_poll_tx_cancel(poll, sel);
    /* as ray_poll_tx_flush: reads held for the backlog resume */
    if (sel->tx_room_fn) sel->tx_room_fn(poll, sel);
    return 0;
}

/* Test hook (ipc.h): the blocking drain of connection `id` on `poll`. */
int ray_ipc_tx_drain_for_test(ray_poll_t* poll, int64_t id, int64_t deadline_ms)
{
    return conn_tx_drain_blocking(poll, ray_poll_get(poll, id), deadline_ms);
}

/* A RESP frame built and not written yet: its payload (ray_alloc_raw), NULL
 * when nothing could be built. */
typedef struct { uint8_t* buf; size_t len; uint8_t flags; } ipc_resp_t;

static ipc_resp_t response_build(ray_t* result, size_t threshold)
{
    ipc_resp_t none = {0};
    ray_serde_fail_clear();
    int64_t ser_size = ray_serde_size(result);

    /* A result we cannot serialize must never leave the client waiting on
     * a reply that never arrives.  Substitute a serializable error so the
     * caller observes a clean failure instead of a silent infinite hang
     * (issue #285).  ray_error frames serialize, so the substitute always
     * goes out unless even that fails — in which case there is nothing we
     * can put on the wire and we drop as before. */
    ray_t* fallback = NULL;
    if (!ray_ipc_body_size_ok(ser_size)) {
        if (ser_size > RAY_IPC_BODY_MAX_BYTES) {
            fallback = ray_error("io", "IPC result exceeds the 256 MiB decoded payload limit");
        } else {
            const char* fcode = ray_serde_fail_code();
            if (fcode) {                       /* an encoded column failed to decode: say so */
                char code[8], msg[256];
                snprintf(code, sizeof code, "%s", fcode);
                snprintf(msg, sizeof msg, "%s", ray_error_msg() ? ray_error_msg() : "");
                fallback = ray_error(code, "%s", msg);
            } else {
                fallback = ray_error("type", "result of type %s is not serializable over IPC",
                                     result ? ray_type_name(result->type) : "null");
            }
        }
        if (!fallback) return none;
        result   = fallback;
        ser_size = ray_serde_size(result);
        if (!ray_ipc_body_size_ok(ser_size)) {
            ray_error_free(fallback);
            return none;
        }
    }

    uint8_t* payload = (uint8_t*)ray_alloc_raw((size_t)ser_size);
    if (!payload) {
        if (fallback) ray_error_free(fallback);
        return none;
    }
    int64_t  wrote    = ray_ser_raw(payload, result);
    if (wrote != ser_size) {
        /* The write phase disagrees with the size phase (an encoded column
         * failed to decode): never send the frame, answer with an error. */
        ray_free_raw(payload);
        if (fallback) { ray_error_free(fallback); return none; }
        fallback = ray_error("io", "result could not be serialized over IPC");
        result   = fallback;
        ser_size = ray_serde_size(result);
        payload  = ray_ipc_body_size_ok(ser_size) ? (uint8_t*)ray_alloc_raw((size_t)ser_size) : NULL;
        bool ok  = payload && ray_ser_raw(payload, result) == ser_size;
        if (!ok) {
            if (payload) ray_free_raw(payload);
            ray_error_free(fallback);
            return none;
        }
    }

    uint8_t* send_buf = NULL;
    size_t   send_len = 0;
    uint8_t  flags    = 0;

    if ((size_t)ser_size > threshold) {
        uint8_t* comp = (uint8_t*)ray_alloc_raw((size_t)ser_size);
        if (comp) {
            size_t clen = ray_ipc_compress_at(payload, (size_t)ser_size,
                                              comp, (size_t)ser_size, threshold);
            if (clen > 0 && clen + 4 < (size_t)ser_size) {
                send_len = clen + 4;
                send_buf = (uint8_t*)ray_alloc_raw(send_len);
                if (send_buf) {
                    uint32_t uncomp = (uint32_t)ser_size;
                    memcpy(send_buf, &uncomp, 4);
                    memcpy(send_buf + 4, comp, clen);
                    flags = RAY_IPC_FLAG_COMPRESSED;
                }
            }
            ray_free_raw(comp);
        }
    }

    if (!send_buf) {
        send_buf = payload;
        send_len = (size_t)ser_size;
        payload  = NULL;
    }

    if (payload) ray_free_raw(payload);
    if (fallback) ray_error_free(fallback);
    return (ipc_resp_t){ .buf = send_buf, .len = send_len, .flags = flags };
}

/* Write the frame and free it. */
static void response_write(ray_selector_t* sel, ipc_resp_t* r, uint8_t extra_flags)
{
    if (!r->buf) return;
    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = (uint8_t)(r->flags | extra_flags),
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = RAY_IPC_MSG_RESP,
        .size    = (int64_t)r->len,
    };
    if (conn_send_all(sel, (const uint8_t*)&hdr, sizeof(hdr), -1) == (int64_t)sizeof(hdr))
        conn_send_all(sel, r->buf, r->len, -1);
    ray_free_raw(r->buf);
    r->buf = NULL;
}

/* Decompress (when flagged) + de-serialize one framed payload into an
 * object.  Returns NULL on any decompress/decode failure.  Shared by
 * the request-eval path below and the RESP-frame path in
 * ipc_read_payload. */
static ray_t* deser_frame(uint8_t* payload, size_t payload_len, uint8_t flags)
{
    uint8_t* decompressed = NULL;
    if (flags & RAY_IPC_FLAG_COMPRESSED) {
        if (payload_len < 4) return NULL;
        uint32_t uncomp_size;
        memcpy(&uncomp_size, payload, 4);
        if (!ray_ipc_body_size_ok((int64_t)uncomp_size)) return NULL;
        decompressed = (uint8_t*)ray_alloc_raw(uncomp_size);
        if (!decompressed) return NULL;
        size_t dlen = ray_ipc_decompress(payload + 4, payload_len - 4,
                                         decompressed, uncomp_size);
        if (dlen != uncomp_size) {
            ray_free_raw(decompressed);
            return NULL;
        }
        payload     = decompressed;
        payload_len = uncomp_size;
    }
    int64_t de_len = (int64_t)payload_len;
    ray_t*  msg    = ray_de_raw(payload, &de_len);
    if (decompressed) ray_free_raw(decompressed);
    return msg;
}

/* What a request sent with a callback (.ipc.send.cb) is answered with, from
 * its reply as deser_frame gave it: a payload that cannot be decoded (NULL)
 * is an `io` error, as a blocking send returns for it, never the null
 * object, which only a reply that holds a null gives. */
static ray_t* cb_reply_of(ray_t* decoded)
{
    return decoded ? decoded : ray_error("io", "ipc bad response");
}

/* Test hook (ipc.h): cb_reply_of of a RESP payload. */
ray_t* ray_ipc_cb_reply_for_test(uint8_t* payload, size_t len, uint8_t flags)
{
    return cb_reply_of(deser_frame(payload, len, flags));
}

/* Journal the note of a restricted request whose trusted calls ran lifted:
 * the log generation and offset of the request's own frame, which tie the
 * note to it whatever was logged in between, then the identities of those
 * calls' lambdas, in call order (RAY_IPC_MSG_JNOTE). */
static ray_err_t journal_lift_note(int64_t gen, int64_t off, const int64_t* ids, int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n + 2);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); return RAY_ERR_OOM; }
    int64_t* d = (int64_t*)ray_data(v);
    d[0] = gen;
    d[1] = off;
    memcpy(d + 2, ids, (size_t)n * sizeof(int64_t));
    v->len = n + 2;
    int64_t size = ray_serde_size(v);
    uint8_t* buf = size > 0 ? (uint8_t*)ray_sys_alloc((size_t)size) : NULL;
    ray_err_t e = RAY_ERR_OOM;
    if (buf && ray_ser_raw(buf, v) == size) {
        ray_ipc_header_t hdr = { .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION,
                                 .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_JNOTE,
                                 .size = size };
        e = ray_journal_write_bytes(&hdr, buf, size);
    }
    if (buf) ray_sys_free(buf);
    ray_release(v);
    return e;
}

/* Run the actual decompress + de-serialize + ray_eval pipeline on a
 * single inbound payload.  The wrapper eval_payload() below decides
 * whether to capture stdout/stderr (RAY_IPC_FLAG_VERBOSE) and whether
 * to wrap the result in a [captured_str, result] list. */
/* The request being evaluated on this thread is a sync request from a
 * client that takes errors with the server's frames (RAY_IPC_CAP_ETRACE),
 * and whether its connection is restricted.  Set by the read pump around
 * eval_payload; eval_payload_core hangs the frames on the error it
 * answers with (ray_err_set_trace). */
typedef struct { bool want; bool restricted; } ipc_reply_trace_t;
static _Thread_local ipc_reply_trace_t g_reply_trace;

/* The inbound request this thread dispatches, as `.ipc.defer` sees it
 * (#2334): pushed by the read pump around every request it evaluates, sync
 * or async, and popped after, so a request dispatched inside another one (a
 * hook's sync send reading its peer's frames) never sees the outer one's.
 * `.ipc.defer` acts only while `in_hook` is set: the `.ipc.on.sync` lambda
 * of a sync request is running.  `deferred` once it has, with the token it
 * answered; `hook_failed` when the request then ended in an error (the
 * hook's own, or the --query-mem limit), which is sent as the reply in
 * place of the deferred one. */
typedef struct ipc_defer_slot {
    ray_poll_t* poll;
    int64_t     id;
    uint64_t    serial;
    bool        sync;
    bool        verbose;
    bool        in_hook;
    bool        deferred;
    bool        hook_failed;
    int64_t     token;
    int         cancel_seq;   /* the cancel byte the request answers to */
    struct ipc_defer_slot* outer;
} ipc_defer_slot_t;
static _Thread_local ipc_defer_slot_t* g_defer_slot;

static ray_t* eval_payload_core(uint8_t* payload, size_t payload_len,
                                ray_ipc_header_t* hdr)
{
    /* The frames the reply carries are this request's: none an earlier
     * evaluation left behind. */
    ipc_reply_trace_t reply_trace = g_reply_trace;
    g_reply_trace = (ipc_reply_trace_t){0};
    if (reply_trace.want) ray_clear_error_trace();
    ray_t* req_source = NULL; /* the source object made for the request's text, owned */
    bool eval_error = false;  /* result is the evaluation's own error */

    /* An inbound frame is a top-level evaluation boundary even when its
     * payload is a raw expression LIST (which bypasses ray_eval_str's
     * boundary cleanup).  Detach any outer/nested evaluation's pending
     * raise while this request runs, then restore it before returning. */
    ray_t* saved_raise = NULL;
    if (__VM) {
        saved_raise = __VM->raise_val;
        __VM->raise_val = NULL;
    }

    /* Journal hook: log every inbound SYNC message (state-mutation
     * channel in the IPC model) before evaluation, so a crash mid-handler
     * still leaves the message on disk for replay.  Async messages are
     * logged too when the posts switch is on (--log-posts, .log.posts),
     * and are left out by default.  We write the raw inbound bytes —
     * header + payload — verbatim, no decompression round-trip.  Responses
     * never reach here.  No-op when no journal is open or during
     * in-progress replay.
     *
     * RAY_IPC_FLAG_RESTRICTED is captured into a LOCAL header copy:
     * we mark the persisted frame with the connection's restricted
     * state at write time so replay can re-impose it.  Without this
     * a `-U` client's writes silently elevate to full privilege on
     * crash-recovery, since replay runs on the main thread with no
     * IPC connection context.  The bit is meaningless on the live
     * IPC wire and doesn't affect this handler's eval — that uses
     * the connection's own flag set by the caller above us.
     *
     * If the journal write fails (disk full, EIO), we ABORT the
     * eval and return an error to the client.  The documented
     * behaviour: "the message has not been logged so we cannot
     * accept it".  Silently evaluating un-logged mutations defeats
     * the entire durability premise of `-l`/`-L`. */
    bool auto_journaled = false;
    bool have_pos = false;
    int64_t req_gen = 0, req_off = 0;
    if (ray_journal_is_open() &&
        (hdr->msgtype == RAY_IPC_MSG_SYNC || ray_journal_posts())) {
        have_pos = ray_journal_position(&req_gen, &req_off);
        /* With the posts switch on, an async request is journaled like a
         * sync one (#1608): both are logged as a request frame (SYNC), which
         * replay evaluates as the live request was; an ASYNC frame in the
         * log stays a .log.write entry.  One frame per request, written
         * before it is evaluated, so the log holds the requests in the
         * order the server ran them. */
        ray_ipc_header_t log_hdr = *hdr;
        log_hdr.msgtype = RAY_IPC_MSG_SYNC;
        if (ray_eval_get_restricted())
            log_hdr.flags |= RAY_IPC_FLAG_RESTRICTED;
        ray_err_t je = ray_journal_write_bytes(&log_hdr, payload, (int64_t)payload_len);
        if (je != RAY_OK) {
            fprintf(stderr, "log: ERROR  journal write failed (rc=%d) — refusing to evaluate\n", (int)je);
            ray_t* err = ray_error("io", "journal write failed; mutation refused");
            if (__VM) {
                ray_raise_clear();
                __VM->raise_val = saved_raise;
            }
            return err;
        }
        auto_journaled = true;
    }
    /* A journaled restricted request records which trusted calls ran
     * lifted; the note written after it lets replay lift exactly those. */
    ray_lift_log_t lifts;
    bool record_lifts = auto_journaled && have_pos && ray_eval_get_restricted();
    if (record_lifts) ray_eval_lift_record(&lifts);

    /* Query-statistics ring: bracket the eval so the server records one
     * summary row per handled query.  No-op when logging is disabled. */
    ray_qlog_ctx_t qc;
    ray_qlog_begin(&qc);
    qc.arrived_ns = g_req_arrived_ns;
    qc.started_ns = g_req_started_ns;
    /* --query-mem does not bound a journaled request.  Its frame is in the
     * log before it runs, and replay runs it to its end with no limit, so
     * stopping it live would leave the server in a state that recovery does
     * not rebuild.  Nor does --query-time, for the same reason. */
    if (!auto_journaled) ray_query_mem_begin();
    /* Nor is it stopped when its client hangs up (.ipc.hangup). */
    if (auto_journaled) ray_hangup_watch_stop();
    ray_query_time_save_t qtsave;
    ray_query_time_begin(&qtsave, !auto_journaled);

    ray_t* msg = deser_frame(payload, payload_len, hdr->flags);

    /* Capture the query source for the log before `msg` is released during
     * dispatch: a string payload is the text verbatim; any other expression
     * is formatted back to source.  Only when logging is on. */
    char   qsrc[RAY_QLOG_QUERY_MAX];
    size_t qsrc_len = 0;
    if (qc.measure.active && msg && !RAY_IS_ERR(msg)) {
        if (msg->type == -RAY_STR) {
            qsrc_len = ray_str_len(msg);
            if (qsrc_len > sizeof(qsrc)) qsrc_len = sizeof(qsrc);
            memcpy(qsrc, ray_str_ptr(msg), qsrc_len);
        } else {
            ray_t* s = ray_fmt(msg, 0);
            if (s && !RAY_IS_ERR(s)) {
                qsrc_len = ray_str_len(s);
                if (qsrc_len > sizeof(qsrc)) qsrc_len = sizeof(qsrc);
                memcpy(qsrc, ray_str_ptr(s), qsrc_len);
            }
            if (s) ray_release(s);
        }
    }

    ray_t* result = NULL;
    /* The defer slot of the sync hook that ran, if one did: whether the
     * request ended in an error is decided from its final result below. */
    ipc_defer_slot_t* hook_ds = NULL;
    /* The code of an async hook's error, kept for the log after the error
     * is freed: ray_err_code answers a copy that outlives it (#1962). */
    const char* dropped_code = NULL;
    /* The mark is this message's own, not that of a journaled request it
     * may be nested in (one waiting in .ipc.send that reads it): an async
     * message that is not journaled may .log.write, and its entry is what
     * replay has of it (#3503).  The outer mark comes back after it. */
    bool prev_auto_journal_eval = ray_ipc_set_auto_journal_eval(auto_journaled);
    if (msg && !RAY_IS_ERR(msg)) {
        ray_ipc_mark_request_args(msg);

        /* Dispatch through `.ipc.on.sync` / `.ipc.on.async` hook if
         * installed; otherwise fall back to v1's inline-eval default.
         * The hook receives the raw deserialised payload — same shape
         * any other Rayfall lambda would see — so a hook installed
         * as `{[m] eval m}` reproduces the default behaviour. */
        int hook_idx = (hdr->msgtype == RAY_IPC_MSG_SYNC) ? IPC_HOOK_SYNC
                                                           : IPC_HOOK_ASYNC;
        /* Also not VM-bound — eval_payload runs under ray_poll_run, which
         * owns a VM.  See hook_call_lifecycle for the case that does not. */
        ray_t* hook = hook_lookup(hook_idx);
        if (hook) {
            ipc_defer_slot_t* ds = g_defer_slot;
            bool in_hook_prev = ds ? ds->in_hook : false;
            if (ds && ds->sync && hdr->msgtype == RAY_IPC_MSG_SYNC) ds->in_hook = true;
            result = call_fn1(hook, msg);
            if (ds) {
                ds->in_hook = in_hook_prev;
                hook_ds = ds;
            }
            ray_release(msg);
            /* Async errors have nowhere to go on the wire (async never
             * sends a response), so log + drop here.  Without this the
             * caller would silently release the error and the operator
             * would never see the hook misbehaving. */
            if (result && RAY_IS_ERR(result) &&
                hdr->msgtype == RAY_IPC_MSG_ASYNC) {
                dropped_code = ray_err_code(result);
                if (!dropped_code) dropped_code = "error";
                /* The code and connection, as the open/close hooks' line
                 * names its handle; not the request text (#1962). */
                fprintf(stderr, "ipc: .ipc.on.async hook raised an error (handle=%lld, code=%s)\n",
                        (long long)ipc_ctx_handle(), dropped_code);
                ray_error_free(result);   /* an error object is not reference counted */
                result = NULL;
            }
        } else if (msg->type == -RAY_STR) {
            const char* str  = ray_str_ptr(msg);
            size_t      slen = ray_str_len(msg);
            if (str && slen > 0) {
                char* tmp = (char*)ray_sys_alloc(slen + 1);
                if (tmp) {
                    memcpy(tmp, str, slen);
                    tmp[slen] = '\0';
                    /* The source object of the request's text: the frames
                     * recorded from it are the request's own. */
                    result = ray_eval_str_source(tmp, reply_trace.want ? &req_source : NULL);
                    ray_sys_free(tmp);
                }
            }
            ray_release(msg);
        } else {
            result = ray_eval(msg);
            ray_release(msg);
            ray_eval_request_end();   /* the message's closure templates */
        }
    } else if (msg) {
        /* A payload that does not decode comes back as an error object, which is
         * not reference counted: it is freed, not released.  Left alone it was a
         * block per bad frame, at the will of whoever could reach the port. */
        ray_error_free(msg);
    }
    ray_ipc_set_auto_journal_eval(prev_auto_journal_eval);
    /* A lazy result is an internal deferred-DAG representation that cannot
     * be serialized — force it to a concrete value before it reaches the
     * wire.  The direct ray_eval(msg) path (non-STR payloads, e.g. an
     * expression list `(first v)`) returns lazy chains verbatim; the
     * ray_eval_str path already materializes, so this is a no-op there.
     * Without this, send_response cannot serialize the result and the
     * client blocks forever waiting for a reply (issue #285). */
    if (result && ray_is_lazy(result))
        result = ray_lazy_materialize(result);  /* consumes the retain */
    /* The time limit ends first (begun last); were both passed, the
     * memory limit is the one answered. */
    result = ray_query_time_end(&qtsave, result);
    result = ray_query_mem_result(result);
    /* Stopped because its client hung up (.ipc.hangup): that is the answer,
     * and what the query log records, whatever it returned on the way out
     * (a request that met no checkpoint after the one that found the client
     * gone finished, and is refused all the same, as at --query-time). */
    if (ray_hangup_fired()) {
        if (result && !RAY_IS_ERR(result)) ray_release(result);
        else if (result && result != RAY_OOM_OBJ) ray_error_free(result);
        result = ray_error("cancel", "the client of this request hung up");
    }
    eval_error = result && RAY_IS_ERR(result);

    if (record_lifts) {
        ray_err_t ne = lifts.n > 0 ? journal_lift_note(req_gen, req_off, lifts.ids, lifts.n) : RAY_OK;
        ray_eval_lift_done(&lifts);
        if (ne != RAY_OK) {
            /* The calls ran lifted, but replay would refuse them. */
            fprintf(stderr, "log: ERROR  journal note write failed (rc=%d) after a trusted call\n", (int)ne);
            if (result && RAY_IS_ERR(result)) ray_error_free(result);
            else if (result) ray_release(result);
            result = ray_error("io", "journal write failed; the trusted calls of this request will not replay");
            eval_error = false;   /* not raised where the frames say */
        }
    }

    /* `raise x` deliberately keeps x as a pending value: its error has no
     * message.  The reply carries the error's own message, so the error is
     * made again with x rendered as its message, before the outer verbose
     * wrapper turns it into a child of [captured, result]. */
    if (result && RAY_IS_ERR(result) && result != RAY_OOM_OBJ && !ray_err_msg(result)) {
        char raised[256];
        if (ray_raise_render(raised, sizeof raised)) {
            char code[8];
            snprintf(code, sizeof code, "%s", ray_err_code(result));
            ray_t* again = ray_error(code, "%s", raised);
            if (again && again != RAY_OOM_OBJ) {
                ray_error_free(result);
                result = again;
            }
        }
    }

    /* The frames the client asked for, on the error it gets back.  A raise
     * made again above keeps the frames of the raise. */
    if (reply_trace.want && eval_error && result && RAY_IS_ERR(result) && result != RAY_OOM_OBJ)
        ray_err_set_trace(result, ray_error_reply_trace(req_source, reply_trace.restricted));
    if (req_source) ray_release(req_source);

    /* An error after `.ipc.defer` is the reply: the request is no longer
     * deferred (the read pump drops its record).  Decided from the final
     * result, not the hook's: --query-mem (ray_query_mem_result) refuses a
     * request that went past it even when the hook caught the limit error,
     * or met no checkpoint, and returned a value.  Left deferred, that
     * request would hold its connection paused until the reply or the
     * deadline, and its limit error would be dropped. */
    if (hook_ds && hook_ds->deferred && result && RAY_IS_ERR(result))
        hook_ds->hook_failed = true;

    ray_qlog_end(&qc, qsrc, qsrc_len, result, dropped_code);
    if (__VM) {
        ray_raise_clear();
        __VM->raise_val = saved_raise;
    }
    return result ? result : RAY_NULL_OBJ;
}

/* eval_payload — outer wrapper.  When the client sets
 * RAY_IPC_FLAG_VERBOSE on the request header, redirect stdout / stderr
 * to a tmpfile for the duration of the eval, then return a 2-element
 * RAY_LIST [captured_str, result] so the client can print the
 * captured output on its own terminal.  Without the flag the bare
 * result is returned (current behaviour, unchanged for existing
 * clients).
 *
 * On any failure of the capture setup (tmpfile, dup, dup2) we fall
 * back to the no-capture path: better to keep the eval running than
 * to fail the whole request because /tmp is full.  The captured
 * string is then empty, and the response shape is still the 2-elem
 * list — clients can rely on that invariant. */
#ifdef RAY_OS_WINDOWS
/* MSVCRT's tmpfile() creates its file in the drive root (admin-only on a
 * stock system); use the user's temp directory, deleted on close ("D").
 * With no TMP/TEMP/USERPROFILE in the environment GetTempPath falls back
 * to the (unwritable) Windows directory, so retry in the working dir. */
static FILE* ipc_tmpfile(void)
{
    char dir[MAX_PATH + 1], path[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof(dir), dir);
    if (n == 0 || n > sizeof(dir) || !GetTempFileNameA(dir, "ray", 0, path)) {
        if (!GetTempFileNameA(".", "ray", 0, path)) return NULL;
    }
    return fopen(path, "w+bD");
}
#else
#define ipc_tmpfile() tmpfile()
#endif

static ray_t* eval_payload(uint8_t* payload, size_t payload_len,
                           ray_ipc_header_t* hdr)
{
    if (!(hdr->flags & RAY_IPC_FLAG_VERBOSE))
        return eval_payload_core(payload, payload_len, hdr);

    FILE* cap = ipc_tmpfile();
    int saved_out = -1, saved_err = -1;
    bool capturing = false;

    if (cap) {
        fflush(stdout); fflush(stderr);
        saved_out = dup(STDOUT_FILENO);
        saved_err = dup(STDERR_FILENO);
        if (saved_out >= 0 && saved_err >= 0) {
            int capfd = fileno(cap);
            if (dup2(capfd, STDOUT_FILENO) >= 0 &&
                dup2(capfd, STDERR_FILENO) >= 0) {
                capturing = true;
            }
        }
    }

    ray_t* result = eval_payload_core(payload, payload_len, hdr);

    char* captured = NULL;
    int   cap_len  = 0;
    if (capturing) {
        fflush(stdout); fflush(stderr);
        dup2(saved_out, STDOUT_FILENO);
        dup2(saved_err, STDERR_FILENO);
        long pos = ftell(cap);
        if (pos > 0) {
            captured = (char*)ray_sys_alloc((size_t)pos + 1);
            if (captured) {
                fseek(cap, 0, SEEK_SET);
                size_t got = fread(captured, 1, (size_t)pos, cap);
                captured[got] = '\0';
                cap_len = (int)got;
            }
        }
    }
    if (saved_out >= 0) close(saved_out);
    if (saved_err >= 0) close(saved_err);
    if (cap) fclose(cap);

    /* Build [captured_str, result] list.  If the result is the
     * "no result" sentinel (RAY_NULL_OBJ), keep it as-is; the
     * client can distinguish via the second element's type. */
    ray_t* cap_str = ray_str(captured ? captured : "", (size_t)cap_len);
    if (captured) ray_sys_free(captured);
    if (!cap_str) {
        /* Allocator pressure on a tiny string is unlikely but possible. */
        return result;
    }

    ray_t* response = ray_list_new(2);
    if (!response) {
        ray_release(cap_str);
        return result;
    }
    ray_list_append(response, cap_str);
    ray_list_append(response, result);
    /* ray_list_append takes its own ref; release ours. */
    ray_release(cap_str);
    if (result != RAY_NULL_OBJ) ray_release(result);
    return response;
}

/* ======================================================================
 * Poll-based IPC (new API)
 * ====================================================================== */

/* Per-connection state stored in selector->data.  Used for BOTH
 * directions: inbound conns accepted by a listener and outbound conns
 * registered by ray_ipc_connect — the selector id is the one handle
 * namespace either side of the wire works with. */
typedef struct ray_ipc_conn_data_s {
    ray_ipc_header_t hdr;
    uint8_t          phase;
    int64_t          listener_id;  /* id of the listener selector; -1 = outbound */
    /* Compression policy for this link, resolved once when the connection
     * is established (ray_ipc_link_threshold) so the send paths do not pay
     * a getpeername per frame. */
    size_t           compress_threshold;
    bool             auth_required;  /* server has -u/-U */
    bool             restricted;     /* server has -U */
    /* The accepting listener's own password and role while the login is
     * pending (a reference, released once it is decided), or NULL for the
     * poll's; `auth_refuse` when that listener fails closed. */
    ray_poll_auth_t* auth;
    bool             auth_refuse;
    /* Sync round-trip state: while a ray_ipc_send waits on this conn it
     * pumps the rx machinery itself; a RESP frame is deposited here
     * instead of being evaluated.  Interleaved ASYNC/SYNC frames still
     * dispatch normally during the wait. */
    bool             sync_waiting;
    bool             sync_ready;
    ray_t*           sync_resp;
    /* Transport negotiation: the capabilities the peer shares, whether
     * the compression threshold was asked for explicitly (an upgraded link
     * otherwise stops compressing: there is no bandwidth to buy), and the
     * UPGRADE answer a client waits for, deposited by the rx pump. */
    uint8_t          peer_caps;
    bool             compress_explicit;
    bool             upgrade_waiting;
    ray_poll_buf_t*  upgrade_resp;
    /* `.ipc.open` is still in client_upgrade for this connection: set over
     * the whole exchange, each of its waits and what lies between them.
     * `.ipc.defer` is refused meanwhile. */
    bool             negotiating;
    /* A server's RDMA endpoint answered but not yet moved to: the client
     * probes the fabric first and says XP_READY, or refuses. */
    ray_xport_t*     pending_xport;
    /* A client's transport, made and waiting for the server's XP_SWITCHED:
     * the rx pump moves the connection to it as that frame is read, at
     * whatever depth of nested waits it arrives. */
    ray_xport_t*     switch_xport;
    int64_t          switch_deadline;   /* the open's deadline, for the drain before the client's marker */
    /* Sync requests sent (a client) and received (a server) on this
     * connection, mod 256: on a moved connection a cancel byte names the
     * request it is for (see the out-of-band cancel below). */
    uint8_t          tx_sync_seq;
    uint8_t          rx_sync_seq;
    /* A client's cancel byte not yet confirmed by RAY_IPC_FLAG_CANCEL_SEEN,
     * and the request number it carries.  At most one is outstanding. */
    bool             cancel_unconfirmed;
    uint8_t          cancel_tag;
    /* A server took a client's numbered byte on this moved connection and
     * no reply has confirmed it yet: the request it came during was
     * deferred (`.ipc.defer`), or already answered by `.ipc.reply` inside
     * its hook.  The next reply on the connection carries
     * RAY_IPC_FLAG_CANCEL_SEEN, as the client's one unconfirmed byte
     * would otherwise stay so for good. */
    bool             cancel_ack_owed;
    /* When the connection was accepted or opened (RAY_TIMESTAMP units), for
     * (.ipc.handles). */
    int64_t          opened_ns;
    /* The deferred sync request outstanding on this inbound connection
     * (`.ipc.defer`, #2334), or the completed one whose reply is held; NULL
     * when none.  At most one: reads are paused while it is, so no second
     * request is read. */
    struct ipc_defer* defer;
    /* The connection is closing and its deferral was dropped: a sync
     * request read after that is not answered either. */
    bool             defer_dropped;
    /* Receive timing (#2810): the thread's timed-receive count when this
     * connection's current header was complete.  A payload whose last read
     * moved it on was read by a timed receive. */
    uint64_t         rx_stamp_gen;
    /* Requests sent on this connection with `.ipc.send.cb` (#3167) and not
     * ended yet, oldest first: only the head can be on the wire (`cb_sent`),
     * the others wait with their frames built (`cb_qbytes` of them).  `cb_n`
     * of them, `cb_timed` with a deadline; `cb_owed` the replies owed to
     * them (see the section in this file).  `cb_used`: one was sent here,
     * so what the peer does not take at once of a reply this side writes is
     * queued, not waited for.  `cb_why` says why the connection closes them.  While any
     * is queued the connection is on its poll's list of such connections
     * (poll->cb_conns), as `cb_poll`, `cb_id` and `cb_serial`, which that
     * poll's deadline timer walks.  `rx_held`: reads paused because
     * replies queued here (reply_queue) took the transmit queue past its
     * backlog limit (.ipc.txlimit), until the peer reads it back under. */
    struct ipc_cb_req* cb_head;
    struct ipc_cb_req* cb_tail;
    int64_t          cb_n;
    int64_t          cb_timed;
    int64_t          cb_owed;
    int64_t          cb_qbytes;
    bool             cb_sent;
    bool             cb_used;
    uint8_t          cb_why;
    ray_poll_t*      cb_poll;
    int64_t          cb_id;
    uint64_t         cb_serial;
    bool             rx_held;
    struct ray_ipc_conn_data_s* cb_prev;
    struct ray_ipc_conn_data_s* cb_next;
} ray_ipc_conn_data_t;

/* The frame of `result` as a reply on `sel`.  An error goes with the frames
 * hung on it only to a client that asked for them (RAY_IPC_CAP_ETRACE). */
static ipc_resp_t response_for(ray_selector_t* sel, ray_t* result, size_t threshold)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    bool prev = ray_serde_error_trace(cd && (cd->peer_caps & RAY_IPC_CAP_ETRACE));
    ipc_resp_t r = response_build(result, threshold);
    ray_serde_error_trace(prev);
    return r;
}

/* Send `result` as the reply on `sel`. */
static void send_response(ray_selector_t* sel, ray_t* result, size_t threshold,
                          uint8_t extra_flags)
{
    ipc_resp_t r = response_for(sel, result, threshold);
    response_write(sel, &r, extra_flags);
}


#ifdef RAY_IPC_XPORT
static void rdma_pending_forget(ray_ipc_conn_data_t* cd);
#endif

/* ===== Transport policy ===== */

static int g_xport_policy = RAY_IPC_XPORT_AUTO;
/* Receive timing (.ipc.rxtime, #2810): see ipc_recv_ts_fn below. */
static _Atomic(uint8_t) g_rxtime_on;
/* Stop a sync request whose client hung up (.ipc.hangup, #2505): off by
 * default.  See ipc_request_enter. */
static _Atomic(uint8_t) g_hangup_cancel;

int ray_ipc_xport_policy_get(void) { return g_xport_policy; }

void ray_ipc_settings_reset(void)
{
    g_tx_limit_bytes  = RAY_IPC_TX_DEFAULT_BYTES;
    g_tx_limit_frames = 0;
    g_xport_policy    = RAY_IPC_XPORT_AUTO;
    atomic_store_explicit(&g_rxtime_on, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_hangup_cancel, 0u, memory_order_relaxed);
}

void ray_ipc_hangup_cancel_set(bool on)
{
    atomic_store_explicit(&g_hangup_cancel, on ? 1u : 0u, memory_order_relaxed);
}

bool ray_ipc_hangup_cancel(void)
{
    return atomic_load_explicit(&g_hangup_cancel, memory_order_relaxed) != 0;
}

bool ray_ipc_xport_policy_set(int policy)
{
    if (policy < RAY_IPC_XPORT_AUTO || policy > RAY_IPC_XPORT_RDMA) return false;
    g_xport_policy = policy;
    return true;
}

const char* ray_ipc_xport_policy_name(int policy)
{
    switch (policy) {
    case RAY_IPC_XPORT_AUTO: return "auto";
    case RAY_IPC_XPORT_TCP:  return "tcp";
    case RAY_IPC_XPORT_SHM:  return "shm";
    case RAY_IPC_XPORT_RDMA: return "rdma";
    default: return NULL;
    }
}

const char* ray_ipc_xport_kind_name(int kind)
{
    switch (kind) {
    case RAY_XPORT_TCP:  return "tcp";
    case RAY_XPORT_SHM:  return "shm";
    case RAY_XPORT_RDMA: return "rdma";
    default: return NULL;
    }
}

int ray_ipc_xport_policy_parse(const char* s, size_t n)
{
    if (n == 4 && memcmp(s, "auto", 4) == 0) return RAY_IPC_XPORT_AUTO;
    if (n == 3 && memcmp(s, "tcp", 3) == 0)  return RAY_IPC_XPORT_TCP;
    if (n == 3 && memcmp(s, "shm", 3) == 0)  return RAY_IPC_XPORT_SHM;
    if (n == 4 && memcmp(s, "rdma", 4) == 0) return RAY_IPC_XPORT_RDMA;
    return -1;
}

/* What this process puts in its greeting: errors with the server's frames,
 * always, and the upgrade capability, when the policy allows any transport
 * and the build has them. */
static uint8_t our_caps(int policy)
{
#ifdef RAY_IPC_XPORT
    return (uint8_t)(RAY_IPC_CAP_ETRACE | (policy == RAY_IPC_XPORT_TCP ? 0 : RAY_IPC_CAP_XPORT));
#else
    (void)policy;
    return RAY_IPC_CAP_ETRACE;
#endif
}

#ifdef RAY_IPC_XPORT
static bool policy_allows(int policy, int kind)
{
    if (policy == RAY_IPC_XPORT_AUTO) return true;
    if (policy == RAY_IPC_XPORT_SHM)  return kind == RAY_XPORT_SHM;
    if (policy == RAY_IPC_XPORT_RDMA) return kind == RAY_XPORT_RDMA;
    return false;
}
#endif

/* Upgrade records: a kind byte, then the kind's fields. */
enum {
    XP_REFUSE    = 0,
    XP_SHM_ASK   = 1,   /* + the client's host identity (RAY_SHM_IDENTITY_LEN) */
    XP_SHM_OFFER = 2,   /* + token (16) + ring bytes (8) + the Unix socket's name, NUL-terminated */
    XP_RDMA      = 3,   /* + ray_rdma_record_t */
    XP_SWITCHED  = 4,   /* the writer's last TCP frame: what it writes next is on the transport */
    XP_READY     = 5,   /* the client's last TCP frame: its RDMA probe crossed, move now */
};
#define XP_TOKEN_LEN 16
#define XP_NAME_MAX  64

static ray_t* ipc_read_handshake(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_creds(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_header(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_payload(ray_poll_t* poll, ray_selector_t* sel);
static void   ipc_on_close(ray_poll_t* poll, ray_selector_t* sel);
static void   cb_complete(ray_poll_t* poll, ray_selector_t* sel, ray_ipc_conn_data_t* cd, ray_t* obj);
static void   cb_fail_conn(ray_poll_t* poll, int64_t id, ray_ipc_conn_data_t* cd);
static int    reply_queue(ray_poll_t* poll, ray_selector_t* sel, ray_t* result, int taken);
static void   serve_upgrade(ray_poll_t* poll, int64_t id, ray_ipc_conn_data_t* cd,
                            ray_poll_buf_t* payload);
static int    client_upgrade(ray_poll_t* poll, int64_t id, int want, int64_t deadline);
#ifdef RAY_IPC_XPORT
static void   shm_offers_drop_conn(ray_poll_t* poll, int64_t id, uint64_t serial);
static bool   client_switch(ray_poll_t* poll, int64_t id, ray_xport_t* x);
static void   shm_side_listen(ray_poll_t* poll);
#endif
static int    conn_tx_drain_blocking(ray_poll_t* poll, ray_selector_t* sel,
                                     int64_t deadline_ms);

/* Wrappers matching ray_io_fn signature for socket recv */
static int64_t ipc_recv_fn(int64_t fd, uint8_t* buf, int64_t len) {
    return ray_sock_recv((ray_sock_t)fd, buf, (size_t)len);
}

/* ===== Receive timing (#2810) =====
 *
 * Opt in (.ipc.rxtime, off by default): an inbound plain-TCP connection
 * has SO_TIMESTAMPNS set and is read with recvmsg instead of recv, and a
 * request's arrival is the kernel's receive time of the skb that held its
 * final byte, as the read that completed the frame reports it.  The rx
 * pump reads a frame exactly to its end and calls the reader right after
 * the read that completed it, so the thread's last timed read before
 * ipc_read_payload is that read.  It is an estimate: a segment merged by
 * GRO carries its first packet's time, and the bytes before the final one
 * may have come earlier.
 *
 * No arrival is recorded (rather than one made up) when receive timing is
 * off or not built (anything but Linux), the connection is not plain TCP
 * (an upgraded transport, an outbound connection), the payload was not
 * read by a timed read, the kernel attached no stamp or a truncated one,
 * or the stamp is later than the start (the wall clock stepped back).
 *
 * The default path is untouched: with timing off a connection keeps
 * ipc_recv_fn, and ipc_read_header switches a connection between the two
 * receive functions as the setting changes, once per frame. */
#ifdef DEBUG
static _Atomic(int) g_rxtime_fault;   /* RAY_IPC_RXTIME_FAULT_*, for tests */
#endif
/* The thread's last timed read: its fd, the stamp (0: none) and a count
 * of timed reads, so a stamp is only ever the read's that made it. */
#if defined(__linux__)
static _Thread_local struct { int64_t fd; int64_t ts; uint64_t gen; } g_rx_stamp;
#endif

bool ray_ipc_rxtime_on(void) {
    return atomic_load_explicit(&g_rxtime_on, memory_order_relaxed) != 0;
}

bool ray_ipc_rxtime_set(bool on) {
#if defined(__linux__)
    atomic_store_explicit(&g_rxtime_on, on ? 1u : 0u, memory_order_relaxed);
#else
    (void)on;
#endif
    return ray_ipc_rxtime_on();
}

int64_t ray_ipc_request_arrived(void) { return g_req_arrived_ns; }

#ifdef DEBUG
void ray_ipc_rxtime_fault_for_test(int fault) { atomic_store(&g_rxtime_fault, fault); }
#endif

#if defined(__linux__)
static int64_t ipc_recv_ts_fn(int64_t fd, uint8_t* buf, int64_t len) {
    struct iovec iov = { .iov_base = buf, .iov_len = (size_t)len };
    union { char b[CMSG_SPACE(sizeof(struct timespec))]; struct cmsghdr a; } ctl;
    for (;;) {
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl.b;
        mh.msg_controllen = sizeof ctl.b;
        ssize_t n = recvmsg((int)fd, &mh, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return 0;   /* peer closed */
        int64_t ts = 0;
        int fault = 0;
#ifdef DEBUG
        fault = atomic_load(&g_rxtime_fault);
        if (fault == RAY_IPC_RXTIME_FAULT_TRUNC) mh.msg_flags |= MSG_CTRUNC;
#endif
        if (!(mh.msg_flags & MSG_CTRUNC) && fault != RAY_IPC_RXTIME_FAULT_NONE_SENT) {
            for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
                if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_TIMESTAMPNS ||
                    c->cmsg_len != CMSG_LEN(sizeof(struct timespec)))
                    continue;
                struct timespec t;
                memcpy(&t, CMSG_DATA(c), sizeof t);
                if (t.tv_sec > 946684800)   /* after 2000.01.01, so a timestamp */
                    ts = ((int64_t)t.tv_sec - 946684800) * 1000000000LL + t.tv_nsec;
            }
        }
        if (ts && fault == RAY_IPC_RXTIME_FAULT_FUTURE) ts += 3600LL * 1000000000LL;
        g_rx_stamp.fd  = fd;
        g_rx_stamp.ts  = ts;
        g_rx_stamp.gen++;
        return (int64_t)n;
    }
}
#endif

/* Once per inbound frame, as its header is complete: read the connection
 * with the receive function the setting asks for, and note where the timed
 * reads stood. */
static void ipc_rxtime_track(ray_selector_t* sel, ray_ipc_conn_data_t* cd) {
#if defined(__linux__)
    bool on = ray_ipc_rxtime_on();
    if (on && sel->rx.recv_fn == ipc_recv_fn && !sel->xport && cd->listener_id >= 0) {
        int one = 1;
        if (setsockopt((int)sel->fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one) == 0)
            sel->rx.recv_fn = ipc_recv_ts_fn;
    } else if (!on && sel->rx.recv_fn == ipc_recv_ts_fn) {
        int zero = 0;
        (void)setsockopt((int)sel->fd, SOL_SOCKET, SO_TIMESTAMPNS, &zero, sizeof zero);
        sel->rx.recv_fn = ipc_recv_fn;
    }
    cd->rx_stamp_gen = g_rx_stamp.gen;
#else
    (void)sel; (void)cd;
#endif
}

/* The arrival of the payload ipc_read_payload has just been handed: the
 * stamp of the timed read that completed it, or 0. */
static int64_t ipc_rxtime_arrived(const ray_selector_t* sel, const ray_ipc_conn_data_t* cd) {
#if defined(__linux__)
    if (sel->rx.recv_fn != ipc_recv_ts_fn || (sel->xport && !sel->rx_on_sock)) return 0;
    if (g_rx_stamp.fd != sel->fd || g_rx_stamp.gen == cd->rx_stamp_gen) return 0;
    return g_rx_stamp.ts;
#else
    (void)sel; (void)cd;
    return 0;
#endif
}

static int64_t ipc_send_fn(int64_t fd, uint8_t* buf, int64_t len)
{
#ifdef RAY_OS_WINDOWS
    int n = send((ray_sock_t)fd, (const char*)buf, (int)len, 0);
    if (n < 0) {
        /* Always overwrite errno: callers treat EAGAIN as "queue and retry",
         * so a stale EAGAIN left over from an earlier call would turn a dead
         * socket into a silently parked frame. */
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) errno = EAGAIN;
        else if (e == WSAEINTR) errno = EINTR;
        else errno = EIO;
    }
    return n;
#else
    return send((ray_sock_t)fd, buf, (size_t)len,
                MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
}

/* ── Out-of-band cancel: client Ctrl-C → SIGURG → cancel the running query ──
 * The server evaluates single-threaded, so while a query runs it is NOT reading
 * the socket — an ordinary cancel message would sit unread until the query
 * finished.  A client instead sends one byte of TCP urgent data (see the
 * sync-send await loop), which raises SIGURG here even mid-eval.  The handler
 * drains the byte and requests interrupt; the running query's checkpoints then
 * unwind it and a "cancel" error is returned.  g_ipc_active names the
 * connection whose payload is currently being evaluated (fd -1 when idle) so
 * the handler knows which socket to drain.  Everything here is
 * async-signal-safe: lock-free atomics, recv(MSG_OOB), and the atomic stores
 * in ray_cancel_request(), which cancels only the request being evaluated: a
 * client thread of the same process never sees it (#1623).
 *
 * SIGURG is sent to the process, so the handler runs on whichever thread
 * does not block it: the thread evaluating the request, or another one (a
 * server on a spawned thread beside a main thread that takes signals, or any
 * thread on macOS, where a sigprocmask(2) inside libc sets every thread's
 * mask, #1637).  So the running request's connection and cancel number are
 * one atomic word, published with release and read with acquire: a handler
 * on any thread sees a matching pair, never a new fd with the previous
 * request's number (#1758).  The byte-taken flag is atomic too, and a
 * request's end waits out any handler still using its fd (ipc_unpublish),
 * so no handler drains a socket whose fd has been closed and reused. */
#define CANCEL_ANY  (-1)
#define CANCEL_NONE (-2)
#define IPC_ACTIVE(fd, seq) (((uint64_t)(uint32_t)(seq) << 32) | (uint64_t)(uint32_t)(fd))
static inline int ipc_active_fd(uint64_t w)  { return (int)(uint32_t)w; }
static inline int ipc_active_seq(uint64_t w) { return (int)(uint32_t)(w >> 32); }
/* The handler may run on any thread and must not take a lock: every atomic
 * it touches is lock-free, the active word (uint64_t: long on LP64, long
 * long elsewhere), the busy count and taken flag (int), and through
 * ray_cancel_request the interrupt word (unsigned int) and the request
 * owner (a pointer). */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2 &&
               ATOMIC_LLONG_LOCK_FREE == 2 && ATOMIC_POINTER_LOCK_FREE == 2,
               "the SIGURG handler's atomics (int, long, long long, pointer) must be lock-free");
static _Atomic uint64_t g_ipc_active = IPC_ACTIVE(-1, CANCEL_ANY);
/* Handlers between their read of g_ipc_active and the end of their recv. */
static _Atomic int g_ipc_oob_busy = 0;

/* Which cancel byte the running query answers to.  On TCP any byte does:
 * the stream is read past a byte sent after its query was answered,
 * which discards it, so a pending byte is always for the query running
 * or waiting.  A moved connection's requests come through the transport,
 * not the socket, so nothing discards a late byte: there the client
 * sends the number of its sync request (mod 256; one at a time per
 * connection, nested sends on a busy handle are refused) and a byte for
 * any other request is dropped.  CANCEL_ANY on TCP, CANCEL_NONE while a
 * moved connection's async message runs (the client only cancels a sync
 * request; its byte waits for that one).  It is the high half of
 * g_ipc_active. */
/* Set by the SIGURG handler when it takes a numbered byte off the running
 * request's socket, so the reply can confirm it. */
static _Atomic int g_ipc_oob_taken = 0;

#ifdef DEBUG
/* Test gate (ray_ipc_oob_gate_for_test): a handler that read a published
 * fd stops there, as one descheduled between its read and its recv would,
 * until a request on the serving thread starts waiting it out. */
static _Atomic int g_oob_gate_for_test = 0;        /* 0 off, 1 armed, 2 holding */
static _Atomic int g_unpublish_waited_for_test = 0;
#endif

/* Publish the request whose connection and cancel number a SIGURG acts on. */
static void ipc_publish(int fd, int seq)
{
    atomic_store_explicit(&g_ipc_active, IPC_ACTIVE(fd, seq), memory_order_seq_cst);
}

/* Unpublish it, keeping its number, and wait out a handler on another thread
 * that read the fd before this store: once this returns no handler holds the
 * fd, so its connection may close.  A handler on this thread cannot be
 * waited on: it interrupts this loop, finds the fd unpublished and leaves. */
static void ipc_unpublish(void)
{
    uint64_t w = atomic_load_explicit(&g_ipc_active, memory_order_relaxed);
    atomic_store_explicit(&g_ipc_active, IPC_ACTIVE(-1, ipc_active_seq(w)), memory_order_seq_cst);
#ifdef DEBUG
    if (atomic_load_explicit(&g_ipc_oob_busy, memory_order_seq_cst) > 0)
        atomic_store(&g_unpublish_waited_for_test, 1);
#endif
    while (atomic_load_explicit(&g_ipc_oob_busy, memory_order_seq_cst) > 0) { }
}

/* The message type (RAY_IPC_MSG_SYNC or _ASYNC) of the request being
 * evaluated, -1 when none is.  Main thread only, so a plain int; saved and
 * given back around a nested request with the cancel context. */
static int g_ipc_active_kind = -1;

int ray_ipc_request_kind(void) { return g_ipc_active_kind; }

bool ray_ipc_request_peer_gone(void)
{
    int fd = ipc_active_fd(atomic_load_explicit(&g_ipc_active, memory_order_relaxed));
    return g_ipc_active_kind == RAY_IPC_MSG_SYNC && fd >= 0 &&
           ray_sock_peer_closed((ray_sock_t)fd) == 1;
}

void ray_ipc_cancel_active_fd_for_test(int fd)
{
    uint64_t w = atomic_load_explicit(&g_ipc_active, memory_order_relaxed);
    if (fd < 0) ipc_unpublish();
    else ipc_publish(fd, ipc_active_seq(w));
}

void ray_ipc_cancel_state_reset_for_test(void)
{
    ray_cancel_state_reset_for_test();
    ipc_unpublish();
    ipc_publish(-1, CANCEL_ANY);
    atomic_store(&g_ipc_oob_taken, 0);
}

/* Whether a pending cancel byte on `fd` is for the request `want` names,
 * taking it when it is and dropping it when it names another request.
 * A numbered byte taken either way sets *taken.  Async-signal-safe. */
static bool oob_cancel_for(int fd, int want, int* taken)
{
    if (want == CANCEL_ANY) return ray_sock_take_oob((ray_sock_t)fd) != 0;
    if (want == CANCEL_NONE) return false;
    int b = ray_sock_peek_oob((ray_sock_t)fd);
    if (b < 0) return false;
    (void)ray_sock_take_oob((ray_sock_t)fd);
    *taken = 1;
    return b == want;
}

#ifndef RAY_OS_WINDOWS   /* no SIGURG on Windows: OOB cancel is POSIX-only */
static void ipc_sigurg_handler(int sig)
{
    /* The recv(MSG_OOB) below sets errno whenever there is no byte to take
     * (EWOULDBLOCK, EINVAL), and the handler runs in the middle of whatever
     * the interrupted thread was doing: a read of errno after a failed call
     * of its own would see the handler's instead.  Saved first and given
     * back on every way out. */
    int saved_errno = errno;
    (void)sig;
    /* Counted busy before the read: a request ending on another thread
     * waits for the count to fall before its fd may close (ipc_unpublish). */
    atomic_fetch_add_explicit(&g_ipc_oob_busy, 1, memory_order_seq_cst);
    uint64_t w = atomic_load_explicit(&g_ipc_active, memory_order_seq_cst);
    int fd = ipc_active_fd(w);
#ifdef DEBUG
    if (fd >= 0 && atomic_load(&g_oob_gate_for_test) == 1) {
        atomic_store(&g_oob_gate_for_test, 2);
        for (long spin = 0; !atomic_load(&g_unpublish_waited_for_test) && spin < 2000000000L; spin++) { }
        atomic_store(&g_oob_gate_for_test, 0);
    }
#endif
    /* fd < 0: nothing running — a queued client's cancel is honored when its
     * own request is dispatched.  Otherwise cancel ONLY if the urgent byte is
     * on the RUNNING query's connection.  OOB from any OTHER (queued) client
     * must not touch this query; that byte stays pending on its socket and is
     * honored when that client runs. */
    int took = 0;
    if (fd >= 0 && oob_cancel_for(fd, ipc_active_seq(w), &took))
        ray_cancel_request();
    if (took) atomic_store_explicit(&g_ipc_oob_taken, 1, memory_order_seq_cst);
    atomic_fetch_sub_explicit(&g_ipc_oob_busy, 1, memory_order_seq_cst);
    errno = saved_errno;
}
#endif

/* Let SIGURG reach the thread about to run a request.  Its mask cannot be
 * taken as found.  A process starts with the mask of the thread that
 * spawned it, and on macOS one sigprocmask(2) call sets the caller's mask
 * on every thread of the process.  Threads from ray_thread_create block
 * SIGURG (src/core/platform.c), and libc calls sigprocmask inside tmpfile
 * (a verbose request's capture), system and popen: one such call on a
 * server thread blocked SIGURG on the main thread too, and so in every
 * process spawned from it after.  A server in that state never got its
 * SIGURG, so a cancel byte arriving mid-request was not seen and the
 * client waited out its deadline (#1637).  Done before every request,
 * since the mask can change while the server runs.  A SIGURG left pending
 * is delivered here, before the request is published: the handler leaves
 * its byte, and the look after the publish takes it. */
static void ipc_oob_cancel_unblock(void)
{
#ifndef RAY_OS_WINDOWS
    sigset_t urg;
    sigemptyset(&urg);
    sigaddset(&urg, SIGURG);
    pthread_sigmask(SIG_UNBLOCK, &urg, NULL);
#endif
}

static void ipc_install_oob_cancel(void)
{
    static int installed = 0;
    if (installed) return;
    installed = 1;
#ifndef RAY_OS_WINDOWS
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = ipc_sigurg_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGURG, &sa, NULL);
#endif
}

/* The cancel context of a request being evaluated, and what it replaced:
 * an eval can dispatch another connection's request inside it (a sync
 * send pumps its peer's frames while it waits), so the running request's
 * context is saved and given back.  A byte taken in the nested request is
 * that request's, and the outer one answers to its own byte again once it
 * resumes. */
typedef struct ipc_req_ctx {
    ray_cancel_save_t csave;
    ray_hangup_save_t hsave;
    int prev_fd, prev_seq, prev_taken, prev_kind;
    /* Set by ipc_request_leave: the request's own cancel was raised by the
     * time it returned, whether or not its evaluation looked at it. */
    bool cancelled;
    struct ipc_req_ctx* outer;
} ipc_req_ctx_t;
static _Thread_local ipc_req_ctx_t* g_req_ctx;   /* of the request this thread evaluates */

/* `fd` is about to close: no request answers to it any more, neither the
 * running one nor an outer one, so a byte on the next socket with its number
 * cancels none of them. */
static void ipc_request_fd_closes(int fd)
{
    for (ipc_req_ctx_t* c = g_req_ctx; c; c = c->outer)
        if (c->prev_fd == fd) c->prev_fd = -1;
    if (ipc_active_fd(atomic_load_explicit(&g_ipc_active, memory_order_relaxed)) == fd) ipc_unpublish();
}

/* A request on `fd` answering to cancel number `seq` starts.  The order
 * matters (#1758).  The outer request's pair is unpublished and any
 * handler that read it is waited out FIRST: such a handler may still take
 * the outer client's byte and raise a cancel, and that cancel and its
 * taken flag are the outer request's.  Only then are they saved, the
 * outer one's cancel into csave by ray_cancel_request_begin, which clears
 * any stale cancel for the new request (the server is single-threaded, so
 * each request starts a fresh query; only the request cancel is cleared: a
 * client's Ctrl-C waiting to be forwarded by a sync send on another thread
 * is that client's, #1623).  A handler on this thread between the
 * unpublish and the begin sees no fd and does nothing. */
static void ipc_request_enter(ipc_req_ctx_t* c, int fd, int seq, int kind)
{
    uint64_t prev = atomic_load_explicit(&g_ipc_active, memory_order_relaxed);
    c->prev_fd   = ipc_active_fd(prev);
    c->prev_seq  = ipc_active_seq(prev);
    ipc_unpublish();
    c->outer  = g_req_ctx;
    g_req_ctx = c;
    c->prev_taken = atomic_load(&g_ipc_oob_taken);
    ray_cancel_request_begin(&c->csave);
    c->prev_kind = g_ipc_active_kind;
    g_ipc_active_kind = kind;
    /* With .ipc.hangup on, a sync request is watched: its checkpoints on
     * this thread look at whether its client has gone, through the fd
     * published for it below (ray_ipc_request_peer_gone), and stop it if
     * so.  An async request has no client waiting; a journaled one stops
     * being watched once it is journaled (eval_payload_core). */
    ray_hangup_watch_begin(&c->hsave,
                           kind == RAY_IPC_MSG_SYNC && ray_ipc_hangup_cancel() &&
                           !ray_journal_in_replay() ? ray_ipc_request_peer_gone : NULL);
    ipc_oob_cancel_unblock();
    atomic_store(&g_ipc_oob_taken, 0);
    ipc_publish(fd, seq);
    /* A byte that came after the dispatch's first look but before the fd
     * was published raised its SIGURG with no request to cancel: the
     * handler left it pending.  Look again now the handler would act. */
    int took = 0;
    if (oob_cancel_for(fd, seq, &took)) ray_cancel_request();
    if (took) atomic_store(&g_ipc_oob_taken, 1);
}

/* The request has returned: unpublished, its handlers waited out (so its
 * connection may close and its taken flag is final), its cancel ended and
 * the outer request's context given back.  True when the request's byte
 * was taken. */
static bool ipc_request_leave(ipc_req_ctx_t* c)
{
    ipc_unpublish();
    g_req_ctx = c->outer;
    /* Read before the outer request's cancel comes back: unpublished, its
     * handlers waited out, nothing raises this request's cancel any more. */
    c->cancelled = ray_request_cancelled();
    ray_cancel_request_end(&c->csave);
    ray_hangup_watch_end(&c->hsave);
    bool taken = atomic_load(&g_ipc_oob_taken) != 0;
    atomic_store(&g_ipc_oob_taken, c->prev_taken);
    ipc_publish(c->prev_fd, c->prev_seq);
    g_ipc_active_kind = c->prev_kind;
    /* A byte for the outer request that came while the nested one ran
     * raised its SIGURG then, against the nested connection: look again. */
    int took = 0;
    if (c->prev_fd >= 0 && oob_cancel_for(c->prev_fd, c->prev_seq, &took))
        ray_cancel_request();
    if (took) atomic_store(&g_ipc_oob_taken, 1);
    return taken;
}

#ifdef DEBUG
/* Test hooks (ipc.h). */
static ipc_req_ctx_t g_req_ctx_for_test[4];
static int g_req_depth_for_test = 0;
void ray_ipc_request_enter_for_test(int fd, int seq)
{
    if (g_req_depth_for_test < 4)
        ipc_request_enter(&g_req_ctx_for_test[g_req_depth_for_test++], fd, seq, RAY_IPC_MSG_SYNC);
}
bool ray_ipc_request_leave_for_test(void)
{
    return g_req_depth_for_test > 0 &&
           ipc_request_leave(&g_req_ctx_for_test[--g_req_depth_for_test]);
}
void ray_ipc_oob_gate_for_test(bool on)
{
    atomic_store(&g_unpublish_waited_for_test, 0);
    atomic_store(&g_oob_gate_for_test, on ? 1 : 0);
}
bool ray_ipc_oob_gate_holding_for_test(void) { return atomic_load(&g_oob_gate_for_test) == 2; }
bool ray_ipc_oob_taken_for_test(void) { return atomic_load(&g_ipc_oob_taken) != 0; }
#ifndef RAY_OS_WINDOWS
void ray_ipc_sigurg_for_test(void) { ipc_sigurg_handler(SIGURG); }
#endif
#endif

/* ===== Deferred sync replies (.ipc.defer / .ipc.reply, #2334) =====
 *
 * `.ipc.on.sync` may answer later: `(.ipc.defer [timeout-ms])`, called while
 * the hook handles a sync request, gives back a token and the hook's own
 * value is not sent.  Until `(.ipc.reply token value)` or
 * `(.ipc.reply.err token message)` sends the RESP frame, reads on that
 * connection are paused (ray_poll_rx_pause) — the client's next frame waits in
 * its socket, so a connection never has two requests in flight — while the
 * poll loop goes on serving every other connection and timer.  Nothing runs
 * in the background and no loop is nested: the reply is sent by whatever code
 * calls `.ipc.reply` from the loop (a timer, another connection's hook, the
 * reply of an upstream read as a post).
 *
 * Each deferral is a record on this thread's list: its token (process-wide
 * unique, never reused), the connection (poll, id, serial), its deadline and
 * the one-shot timer that enforces it.  It ends exactly once, by the first of:
 *   - `.ipc.reply` / `.ipc.reply.err` with its token: the reply is sent;
 *   - the deadline: a `limit` error is sent as the reply;
 *   - the hook failing after it deferred: that error is the reply;
 *   - the client's cancel arriving while the hook ran on after deferring,
 *     the hook returning without looking at it: a `cancel` error is the
 *     reply, sent as the hook returns (one arriving later is taken by
 *     defer_finish, when the reply or the deadline is due);
 *   - the connection closing: nothing is sent, the record is dropped (the
 *     close hook fires as for any close).
 * Each of these unlinks the record, deletes its timer and resumes reads; a
 * token used again after that is refused.
 *
 * Replies go out in request order, as the wire carries no request id.  A
 * request read behind the response to a hook's own callback may defer while
 * that hook, whose request came first, still runs.  Ended before that
 * request is answered, its reply is held: the record keeps the built frame,
 * has no token or timer any more, and leaves the reads paused until
 * ipc_read_payload has sent the earlier reply (defer_flush_held).  A
 * connection that closes first drops the frame with the record. */

typedef struct ipc_defer {
    int64_t           token;
    ray_poll_t*       poll;
    int64_t           id;
    uint64_t          serial;
    int64_t           deadline_ms;
    int64_t           timer_id;      /* -1: none */
    int               cancel_seq;    /* the cancel byte its request answers to (CANCEL_ANY on TCP) */
    bool              verbose;       /* the client takes [captured, result] */
    bool              paused;        /* reads on the connection are paused for it */
    bool              held;          /* ended; `resp` waits for the replies before it */
    ipc_resp_t        resp;
    struct ipc_defer* next;
} ipc_defer_t;

static _Thread_local ipc_defer_t* g_defers;
static _Atomic int64_t g_defer_next_token = 1;
#ifdef DEBUG
/* Negative control of the deferred-reply refusal in sync_send_wait. */
static bool g_defer_send_guard_off_for_test = false;
void ray_ipc_defer_send_guard_off_for_test(bool off) { g_defer_send_guard_off_for_test = off; }
#endif

static ipc_defer_t* defer_find(int64_t token)
{
    for (ipc_defer_t* d = g_defers; d; d = d->next)
        if (d->token == token && !d->held) return d;
    return NULL;
}

static void defer_timer_del(ipc_defer_t* d)
{
    if (d->timer_id >= 0 && d->poll->timers)
        ray_timers_del((ray_timers_t*)d->poll->timers, d->timer_id);
    d->timer_id = -1;
}

/* Take `d` off the list, its connection and its timer; the caller frees it. */
static void defer_unlink(ipc_defer_t* d)
{
    for (ipc_defer_t** p = &g_defers; *p; p = &(*p)->next)
        if (*p == d) { *p = d->next; break; }
    d->next = NULL;
    ray_selector_t* sel = ray_poll_still(d->poll, d->id, d->serial);
    ray_ipc_conn_data_t* cd = sel ? (ray_ipc_conn_data_t*)sel->data : NULL;
    if (cd && cd->defer == d) cd->defer = NULL;
    defer_timer_del(d);
}

static void defer_free(ipc_defer_t* d)
{
    if (d->resp.buf) ray_free_raw(d->resp.buf);
    ray_sys_free(d);
}

/* Whether a sync request of `d`'s connection that was read before its own is
 * still evaluated on this thread, its reply yet to come.  One that deferred
 * has been answered: `d` could not have been deferred before that. */
static bool defer_behind(const ipc_defer_t* d)
{
    for (const ipc_defer_slot_t* s = g_defer_slot; s; s = s->outer)
        if (s->sync && !s->deferred && s->poll == d->poll && s->id == d->id && s->serial == d->serial)
            return true;
    return false;
}

static void defer_pause(ipc_defer_t* d, ray_selector_t* sel)
{
    d->paused = true;
    ray_poll_rx_pause(d->poll, sel, true);
}

/* Resume reading the connection `d` paused, if it is still open. */
static void defer_resume(ipc_defer_t* d)
{
    if (!d->paused) return;
    ray_selector_t* sel = ray_poll_still(d->poll, d->id, d->serial);
    /* still held for the transmit backlog: resumed as that drains */
    if (sel && !((ray_ipc_conn_data_t*)sel->data)->rx_held)
        ray_poll_rx_pause(d->poll, sel, false);
}

/* The frame that answers `d` with `reply` (borrowed). */
static ipc_resp_t defer_response(const ipc_defer_t* d, ray_selector_t* sel, ray_t* reply)
{
    ray_t* wire = reply;
    ray_t* wrapped = NULL;
    if (d->verbose) {
        /* What the client of a verbose request reads: [captured, result].
         * The hook's output went with the hook; nothing was captured
         * for the reply. */
        ray_t* cap = ray_str("", 0);
        wrapped = cap ? ray_list_new(2) : NULL;
        if (wrapped) {
            ray_list_append(wrapped, cap);
            ray_list_append(wrapped, reply);
            wire = wrapped;
        }
        if (cap) ray_release(cap);
    }
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    ipc_resp_t r = response_for(sel, wire, cd ? cd->compress_threshold
                                              : ray_ipc_link_threshold((ray_sock_t)sel->fd));
    if (wrapped) {
        /* The error cell is not reference counted: it is the caller's,
         * not the list's to free. */
        ray_t** cells = (ray_t**)ray_data(wrapped);
        if (wrapped->len > 1 && cells[1] && RAY_IS_ERR(cells[1])) cells[1] = NULL;
        ray_release(wrapped);
    }
    return r;
}

/* Send the reply of `d`, `reply` (borrowed) or the frame held for it when
 * NULL, then resume reads and free it.  A cancel byte the client sent while
 * the request waited is taken here, so it does not cancel the client's next
 * request: the reply is then the cancel.  On a moved connection the byte
 * must name this request (a byte for another one is taken and dropped),
 * and a byte taken here or while the hook ran is confirmed by this reply. */
static void defer_send(ipc_defer_t* d, ray_t* reply)
{
    defer_unlink(d);
    ray_selector_t* sel = ray_poll_still(d->poll, d->id, d->serial);
    if (sel) {
        ray_t* cancel = NULL;
        int took = 0;
        if (oob_cancel_for((int)sel->fd, sel->xport ? d->cancel_seq : CANCEL_ANY, &took))
            reply = cancel = ray_error("cancel", "interrupted");
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
        uint8_t ack = 0;
        if (sel->xport && cd && (took || cd->cancel_ack_owed)) {
            ack = RAY_IPC_FLAG_CANCEL_SEEN;
            cd->cancel_ack_owed = false;
        }
        if (conn_tx_drain_blocking(d->poll, sel, -1) == 0) {
            if (reply) {
                ipc_resp_t r = defer_response(d, sel, reply);
                response_write(sel, &r, ack);
            } else {
                response_write(sel, &d->resp, ack);
            }
        }
        if (cancel) ray_error_free(cancel);
    }
    defer_resume(d);
    defer_free(d);
}

/* End `d` with its built frame held, the reads paused, until the earlier
 * request it is behind (defer_behind) is answered. */
static void defer_hold(ipc_defer_t* d, ray_selector_t* sel, ipc_resp_t resp)
{
    defer_timer_del(d);
    d->held = true;
    d->resp = resp;
    defer_pause(d, sel);
}

/* End `d` with `reply` (borrowed): sent now, or held when an earlier request
 * of the connection is still to be answered. */
static void defer_finish(ipc_defer_t* d, ray_t* reply)
{
    ray_selector_t* sel = ray_poll_still(d->poll, d->id, d->serial);
    if (sel && defer_behind(d)) {
        defer_hold(d, sel, defer_response(d, sel, reply));
        return;
    }
    defer_send(d, reply);
}

/* A request of this connection was answered: send the reply held behind it,
 * if one is and no other request before it is still to be answered. */
static void defer_flush_held(ray_poll_t* poll, int64_t id, uint64_t serial)
{
    ray_selector_t* sel = ray_poll_still(poll, id, serial);
    ray_ipc_conn_data_t* cd = sel ? (ray_ipc_conn_data_t*)sel->data : NULL;
    ipc_defer_t* d = cd ? cd->defer : NULL;
    if (d && d->held && !defer_behind(d)) defer_send(d, NULL);
}

/* The one-shot timer of a deferral fired: every deferral whose deadline has
 * passed is answered with a `limit` error.  The list is walked again after
 * each one, as a reply can run code (a close hook) that changes it. */
static ray_t* defer_expire_fn(ray_t* now_arg)
{
    (void)now_arg;
    for (;;) {
        int64_t now = ray_time_now_ms();
        ipc_defer_t* d = g_defers;
        while (d && (d->held || d->deadline_ms > now)) d = d->next;
        if (!d) break;
        int64_t ms = d->deadline_ms;
        ray_t* err = ray_error("limit", "deferred sync reply not sent in time (deadline passed %lld ms ago)",
                               (long long)(now - ms));
        defer_finish(d, err);
        if (err && RAY_IS_ERR(err)) ray_error_free(err);
    }
    return NULL;
}

/* Its connection closes: the deferral ends with nothing sent.  The pause
 * ends with it, so that a send with a time limit in the close hook reads its
 * reply; only the flag, as the backend stops watching a closing descriptor. */
static void defer_drop_conn(ray_selector_t* sel, ray_ipc_conn_data_t* cd)
{
    ipc_defer_t* d = cd->defer;
    if (!d) return;
    defer_unlink(d);
    cd->defer = NULL;
    cd->defer_dropped = true;
    sel->rx_paused = false;
    defer_free(d);
}

ray_t* ray_ipc_defer(int64_t timeout_ms)
{
    ipc_defer_slot_t* s = g_defer_slot;
    if (!s || !s->sync || !s->in_hook)
        return ray_error("domain", ".ipc.defer: only inside .ipc.on.sync, while it handles a sync request");
    if (s->deferred)
        return ray_error("domain", ".ipc.defer: this request is already deferred (token %lld)",
                         (long long)s->token);
    if (timeout_ms <= 0 || timeout_ms > RAY_IPC_DEFER_MAX_MS)
        return ray_error("domain", ".ipc.defer: timeout must be 1..%lld ms, got %lld",
                         (long long)RAY_IPC_DEFER_MAX_MS, (long long)timeout_ms);
    ray_selector_t* sel = ray_poll_still(s->poll, s->id, s->serial);
    ray_ipc_conn_data_t* cd = sel ? (ray_ipc_conn_data_t*)sel->data : NULL;
    if (!cd) return ray_error("io", ".ipc.defer: the connection is closed");
    if (cd->sync_waiting && !cd->sync_ready)
        /* Nested case: this request was read by a sync send still waiting for
         * its response here, further down the stack.  Reads would pause when
         * this hook returns, so the response would never be read, and a send
         * with no limit would hold the loop, the deferral's own timer
         * included.  Refused before anything changes, as sync_send_wait
         * refuses the opposite order.  With the response already read, the
         * send returns as soon as the hook does: no reason to refuse. */
        return ray_error("io", ".ipc.defer: a sync send is waiting on this connection");
    if (cd->cb_owed)
        /* Requests sent here with .ipc.send.cb wait for their replies:
         * paused reads would never bring them. */
        return ray_error("io", ".ipc.defer: requests sent with .ipc.send.cb are pending on this connection");
    if (cd->negotiating)
        /* This request was read by `.ipc.open`, which has more upgrade
         * frames to read here: paused, they would never be, and the open
         * would hold the loop until its budget ran out, then fail.  True
         * also of a request read behind the frame one wait was for: shared
         * memory takes two. */
        return ray_error("io", ".ipc.defer: .ipc.open is still negotiating this connection");
    if (cd->defer)   /* this hook called its client back, and a request read in
                      * one turn with that response, behind it, deferred: it is
                      * outstanding, or its reply is held behind this request's */
        return ray_error("domain", ".ipc.defer: a deferred request is already outstanding on this connection");

    ipc_defer_t* d = (ipc_defer_t*)ray_sys_alloc(sizeof(*d));
    if (!d) return ray_error("oom", NULL);
    memset(d, 0, sizeof(*d));
    d->poll        = s->poll;
    d->id          = s->id;
    d->serial      = s->serial;
    d->verbose     = s->verbose;
    d->cancel_seq  = s->cancel_seq;
    d->timer_id    = -1;
    d->deadline_ms = ray_time_now_ms() + timeout_ms;

    if (!s->poll->timers) s->poll->timers = ray_timers_create(16);
    ray_t* fn = s->poll->timers ? ray_fn_core_unary(".ipc.defer", RAY_FN_NONE, defer_expire_fn) : NULL;
    if (fn && !RAY_IS_ERR(fn)) {
        d->timer_id = ray_timers_add((ray_timers_t*)s->poll->timers, timeout_ms, 1, fn);
        ray_release(fn);
    }
    if (d->timer_id < 0) {
        ray_sys_free(d);
        return ray_error("oom", NULL);
    }
    d->token = atomic_fetch_add(&g_defer_next_token, 1);
    d->next  = g_defers;
    g_defers = d;
    cd->defer   = d;
    s->deferred = true;
    s->token    = d->token;
    return make_i64(d->token);
}

ray_t* ray_ipc_defer_reply(int64_t token, ray_t* val)
{
    ipc_defer_t* d = defer_find(token);
    if (!d)
        return ray_error("domain", ".ipc.reply: no deferred request with token %lld "
                                   "(already answered, timed out, its connection closed, or never deferred)",
                         (long long)token);
    bool owned = false;
    if (val && ray_is_lazy(val)) {
        ray_retain(val);
        val = ray_lazy_materialize(val);   /* consumes the retain */
        if (!val || RAY_IS_ERR(val)) return val ? val : ray_error("type", ".ipc.reply: the value could not be materialized");
        owned = true;
    }
    defer_finish(d, val ? val : RAY_NULL_OBJ);
    if (owned) ray_release(val);
    return ray_bool(true);
}

int64_t ray_ipc_deferred_count(void)
{
    int64_t n = 0;
    for (ipc_defer_t* d = g_defers; d; d = d->next) n += !d->held;
    return n;
}

/* Accept callback — called when listener fd is readable */
static ray_t* ipc_accept(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_sock_t new_fd = ray_sock_accept((ray_sock_t)sel->fd);
    if (new_fd == RAY_INVALID_SOCK) return NULL;
    ray_sock_set_nonblocking(new_fd);
    ray_sock_set_oob_owner(new_fd);   /* so a client's OOB cancel raises SIGURG here */

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) { ray_sock_close(new_fd); return NULL; }
    memset(cd, 0, sizeof(*cd));
    cd->phase = RAY_IPC_PHASE_HANDSHAKE;
    cd->listener_id = sel->id;
    cd->opened_ns = ray_timestamp_now_ns();
    /* The accepting listener's own setting, if it has one, else the poll's
     * (ray_poll_listener_auth_set): read now, so a later setting applies to
     * later connections only. */
    cd->auth = ray_poll_auth_for_accept(sel, &cd->auth_refuse);
    if (cd->auth_refuse) {
        cd->auth_required = true;
        cd->restricted    = true;
    } else if (cd->auth) {
        cd->auth_required = ray_poll_auth_obj_required(cd->auth);
        cd->restricted    = cd->auth->restricted;
    } else {
        cd->auth_required = ray_poll_auth_required(poll);
        cd->restricted    = poll->restricted;
    }
    cd->compress_threshold = ray_ipc_link_threshold(new_fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)new_fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = ipc_read_handshake;
    reg.close_fn = ipc_on_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(new_fd);
        ray_poll_auth_release(cd->auth);
        ray_sys_free(cd);
        return NULL;
    }

    /* Request 2 bytes for handshake.  An accepted connection is never a
     * listener. */
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ns->listener = false;
    if (ns) ray_poll_rx_request(poll, ns, 2);

    return NULL;
}

static ray_t* ipc_read_handshake(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < 2) return NULL;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;

    /* Refuse peers speaking a different wire version BEFORE we commit to
     * exchanging any serialized payloads.  Without this check a new
     * server would happily send v3-layout values to a v2 client, which
     * would misparse every atom after the version-bump byte.
     *
     * Reply with our own version byte before the drop: the client checks
     * the first reply byte (v3 clients do too), so it reports a wire
     * version mismatch instead of a connection reset. */
    if (sel->rx.buf->data[0] != RAY_SERDE_WIRE_VERSION) {
        fprintf(stderr, "ipc: dropping peer with wire version %u "
                        "(this server speaks %u)\n",
                (unsigned)sel->rx.buf->data[0], (unsigned)RAY_SERDE_WIRE_VERSION);
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        ray_sock_send((ray_sock_t)sel->fd, resp, 2);
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }

    /* Send handshake response: version + auth_required flag, and the
     * capabilities both sides share — only when the client advertised
     * any: an older client refuses a second byte that is not 0 or 1. */
    uint8_t client_caps = sel->rx.buf->data[1] & RAY_IPC_CAP_MASK;
    cd->peer_caps = client_caps & our_caps(g_xport_policy);
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION,
                        (uint8_t)((cd->auth_required ? 0x01 : 0x00) | cd->peer_caps) };
    ray_sock_send((ray_sock_t)sel->fd, resp, 2);

    if (cd->auth_required) {
        cd->phase = RAY_IPC_PHASE_HANDSHAKE;
        sel->rx.read_fn = ipc_read_creds;
        ray_poll_rx_request(poll, sel, 1);  /* length byte first */
        return NULL;
    }

    ray_poll_auth_release(cd->auth);    /* no login: the setting is done with */
    cd->auth = NULL;
    cd->phase = RAY_IPC_PHASE_HEADER;
    sel->rx.read_fn = ipc_read_header;
    ray_poll_rx_request(poll, sel, sizeof(ray_ipc_header_t));
    /* No-auth path: connection is now fully ready for inbound messages.
     * Fire `.ipc.on.open` AFTER we've requested the next read, so a
     * hook that calls back into the server can't race the read pump. */
    hook_call_lifecycle(poll, IPC_HOOK_OPEN, sel->id);
    return NULL;
}

static ray_t* ipc_read_creds(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < 1) return NULL;
    uint8_t cred_len = sel->rx.buf->data[0];

    /* The handshake first asks for 1 byte (the cred_len prefix); after
     * reading it we need to grow the rx buffer to 1 + cred_len without
     * losing the byte we already have.  ray_poll_rx_request resets the
     * buffer when it grows, so do the grow in-place here. */
    int64_t need = 1 + (int64_t)cred_len;
    if (sel->rx.buf->size < need) {
        ray_poll_buf_t* old = sel->rx.buf;
        ray_poll_buf_t* nb  = ray_poll_buf_new(need);
        if (!nb) { ray_poll_deregister(poll, sel->id); return NULL; }
        nb->data[0] = cred_len;
        nb->offset  = 1;
        nb->size    = need;
        ray_poll_buf_free(old);
        sel->rx.buf = nb;
        return NULL;
    }
    if (sel->rx.buf->offset < need) {
        sel->rx.buf->size = need;
        return NULL;
    }

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;

    /* Against what was in force when the listener accepted it: the
     * listener's own setting, or the poll's. */
    const uint8_t* creds = sel->rx.buf->data + 1;
    bool ok = cd->auth_refuse ? false
            : cd->auth        ? ray_poll_auth_obj_check(cd->auth, creds, cred_len)
            :                   ray_poll_auth_check(poll, creds, cred_len);
    ray_poll_auth_release(cd->auth);    /* the login is decided */
    cd->auth = NULL;

    /* Secondary user-defined check via `.ipc.on.auth`.  Only consulted
     * when the constant-time secret compare already passed — this hook
     * can narrow access (deny extras) but never widen it.  Errors and
     * falsy returns flip `ok` to false, triggering the same reject byte
     * + deregister the secret-mismatch path would. */
    if (ok) {
        int hook_ok = hook_call_auth(poll, sel->id, sel->rx.buf->data + 1, cred_len);
        if (hook_ok == 0) ok = false;
    }
    /* The receive buffer is reused for the next reads, which overwrite
     * only its first bytes: the credentials go now, whatever the answer
     * (#2589). */
    ray_wipe_secret("received", sel->rx.buf->data, (size_t)need);
    sel->rx.buf->offset = 0;   /* nothing received is left for ipc_on_close */

    uint8_t result = ok ? 0x00 : 0x01;
    ray_sock_send((ray_sock_t)sel->fd, &result, 1);

    if (!ok) {
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }

    cd->phase = RAY_IPC_PHASE_HEADER;
    sel->rx.read_fn = ipc_read_header;
    ray_poll_rx_request(poll, sel, sizeof(ray_ipc_header_t));
    /* Auth path: fully handshaked and authed — connection is now ready
     * for inbound messages.  Same ordering as the no-auth branch above:
     * fire AFTER the next read is requested. */
    hook_call_lifecycle(poll, IPC_HOOK_OPEN, sel->id);
    return NULL;
}

static ray_t* ipc_read_header(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf ||
        sel->rx.buf->offset < (int64_t)sizeof(ray_ipc_header_t))
        return NULL;

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    memcpy(&cd->hdr, sel->rx.buf->data, sizeof(ray_ipc_header_t));

    if (cd->hdr.prefix != RAY_SERDE_PREFIX ||
        cd->hdr.version != RAY_SERDE_WIRE_VERSION ||
        cd->hdr.endian != RAY_SERDE_ENDIAN ||
        /* A journal note exists only in a log the server wrote. */
        cd->hdr.msgtype == RAY_IPC_MSG_JNOTE ||
        !ray_ipc_body_size_ok(cd->hdr.size)) {
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }

    ipc_rxtime_track(sel, cd);
    cd->phase = RAY_IPC_PHASE_PAYLOAD;
    sel->rx.read_fn = ipc_read_payload;
    ray_poll_rx_request(poll, sel, cd->hdr.size);

    return NULL;
}

static ray_t* ipc_read_payload(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;

    if (!sel->rx.buf || sel->rx.buf->offset < cd->hdr.size)
        return NULL;

    /* Detach the payload buffer and advance the state machine to the
     * next header BEFORE dispatching: the eval below may re-enter this
     * connection's rx pump (a hook doing a nested sync round-trip on
     * the same handle), and that pump must find the selector parked on
     * a fresh header read — not on this very payload, which would
     * re-dispatch it.  Same reason for the local header copy: a nested
     * frame would overwrite cd->hdr under our feet. */
    ray_ipc_header_t hdr     = cd->hdr;
    ray_poll_buf_t*  payload = sel->rx.buf;
    int64_t          id      = sel->id;
    const uint64_t   serial  = sel->serial;
    /* Taken before anything else reads: the stamp is the last timed read's. */
    int64_t          arrived = ipc_rxtime_arrived(sel, cd);
    sel->rx.buf = NULL;
    cd->phase = RAY_IPC_PHASE_HEADER;
    sel->rx.read_fn = ipc_read_header;
    ray_poll_rx_request(poll, sel, sizeof(ray_ipc_header_t));

    /* An upgrade record: the answer a client of ours waits for, or a
     * client's ask that we answer.  Never evaluated, never journaled. */
    if (hdr.msgtype == RAY_IPC_MSG_UPGRADE) {
#ifdef RAY_IPC_XPORT
        uint8_t kind = payload->offset >= 1 ? payload->data[0] : XP_REFUSE;
        if (kind == XP_SWITCHED && sel->xport && sel->rx_on_sock) {
            /* The peer's last TCP frame: every byte it wrote before moving
             * has been read, the rest is in the transport. */
            sel->rx_on_sock = false;
            ray_poll_buf_free(payload);
            return NULL;
        }
        if (kind == XP_SWITCHED && cd->switch_xport) {
            /* The server's last TCP frame: move now, before any frame its
             * transport carries is due — a nested wait reads them next. */
            ray_xport_t* x = cd->switch_xport;
            cd->switch_xport = NULL;
            if (!client_switch(poll, id, x)) {
                ray_poll_buf_free(payload);
                return NULL;
            }
        }
#endif
        if (cd->upgrade_waiting && !cd->upgrade_resp) {
            cd->upgrade_resp = payload;
            return NULL;
        }
        serve_upgrade(poll, id, cd, payload);
        ray_poll_buf_free(payload);
        return NULL;
    }

    /* Response frame: deposit it for the sync send waiting on this
     * conn instead of evaluating it, or hand it to the oldest request
     * sent with a callback (.ipc.send.cb; the two never share a
     * connection).  A response nobody waits for has no defined meaning —
     * log and drop. */
    if (hdr.msgtype == RAY_IPC_MSG_RESP) {
        if (hdr.flags & RAY_IPC_FLAG_CANCEL_SEEN) cd->cancel_unconfirmed = false;
        ray_t* obj = deser_frame(payload->data, (size_t)payload->offset,
                                 hdr.flags);
        ray_poll_buf_free(payload);
        if (cd->sync_waiting && !cd->sync_ready) {
            cd->sync_resp  = obj;
            cd->sync_ready = true;
        } else if (cd->cb_owed && (cd->cb_sent || cd->cb_owed > cd->cb_n)) {
            obj = cb_reply_of(obj);
            cb_complete(poll, sel, cd, obj);   /* `cd` may be gone after */
            ipc_drop(obj);
        } else {
            fprintf(stderr, "ipc: dropping unexpected response frame "
                            "(handle=%lld)\n", (long long)id);
            ipc_drop(obj);   /* an undecodable or an error frame comes back as an error object */
        }
        return NULL;
    }

    /* The close hook's own send reads on past a deferral the close dropped
     * (defer_drop_conn).  A sync request the client sent behind the deferred
     * one ends like it, neither run nor answered: a reply now would be taken
     * for the deferred request's. */
    if (cd->defer_dropped && hdr.msgtype == RAY_IPC_MSG_SYNC) {
        ray_poll_buf_free(payload);
        return NULL;
    }

    ray_restrict_save_t prev_restricted;
    ray_eval_restrict_enter(cd->restricted, &prev_restricted);

    /* Expose this connection's selector id to `.ipc.handle` (and its
     * poll to handle resolution) for the duration of any hook that
     * runs inside eval_payload.  Save/restore so a hook that itself
     * opens a nested IPC round-trip doesn't leave the wrong handle
     * visible when its caller resumes. */
    ipc_ctx_t prev = ipc_ctx_enter(id, poll);

    /* This request's receive timing (#2810), for .ipc.arrived and the query
     * log; the enclosing request's comes back after it. */
    int64_t prev_arrived = g_req_arrived_ns, prev_started = g_req_started_ns;
    int64_t started = arrived > 0 ? ray_timestamp_now_ns() : 0;
    if (arrived > started) arrived = started = 0;   /* the clock stepped back */
    g_req_arrived_ns = arrived;
    g_req_started_ns = started;

    /* If THIS client already requested cancel (an OOB byte is pending on its
     * socket) — e.g. it Ctrl-C'd while its request waited behind another
     * client's running query — honor it now: return cancel without running,
     * which unblocks the waiting client.  A cancel is thus always scoped to the
     * connection that sent it and never affects another client's query. */
    ray_t* result;
    ipc_defer_slot_t dslot = {0};   /* what .ipc.defer did to this request */
    bool req_cancelled = false;     /* its cancel was raised while it ran */
    if (hdr.msgtype == RAY_IPC_MSG_SYNC) cd->rx_sync_seq++;
    int cancel_seq = !sel->xport ? CANCEL_ANY
                   : hdr.msgtype == RAY_IPC_MSG_SYNC ? (int)cd->rx_sync_seq : CANCEL_NONE;
    int taken = 0;
    if (oob_cancel_for((int)sel->fd, cancel_seq, &taken)) {
        result = ray_error("cancel", "interrupted");
    } else {
        /* Publish this connection so a SIGURG for it cancels this query
         * (ipc_request_enter says in what order, and why). */
        ipc_req_ctx_t rc;
        ipc_request_enter(&rc, (int)sel->fd, cancel_seq, (int)hdr.msgtype);
        g_reply_trace = (ipc_reply_trace_t){
            .want = hdr.msgtype == RAY_IPC_MSG_SYNC && (cd->peer_caps & RAY_IPC_CAP_ETRACE),
            .restricted = cd->restricted,
        };
        dslot = (ipc_defer_slot_t){
            .poll = poll, .id = id, .serial = serial,
            .sync = hdr.msgtype == RAY_IPC_MSG_SYNC,
            .verbose = (hdr.flags & RAY_IPC_FLAG_VERBOSE) != 0,
            .cancel_seq = cancel_seq,
            .outer = g_defer_slot,
        };
        g_defer_slot = &dslot;
        result = eval_payload(payload->data, (size_t)payload->offset, &hdr);
        g_defer_slot = dslot.outer;
        g_reply_trace = (ipc_reply_trace_t){0};
        if (ipc_request_leave(&rc)) taken = 1;
        req_cancelled = rc.cancelled;
    }

    g_req_arrived_ns = prev_arrived;
    g_req_started_ns = prev_started;
    ipc_ctx_restore(prev);
    ray_eval_restrict_leave(&prev_restricted);
    ray_poll_buf_free(payload);

    /* Send response for sync messages.  The eval may have closed this
     * very connection (`.ipc.close` on its own handle) — revalidate the
     * selector before writing to its fd. */
    bool send_now = hdr.msgtype == RAY_IPC_MSG_SYNC;
    if (send_now && dslot.deferred) {
        /* The hook deferred this request (.ipc.defer).  Still outstanding:
         * nothing is sent now and the connection's reads pause until it is
         * answered.  Answered already (.ipc.reply inside the hook; the reply
         * is out, or held with the reads paused, defer_finish) or its
         * connection gone: nothing more to send.  The hook ended in an error
         * after deferring: that error is the reply, sent here as any other,
         * or held like any deferred reply when an earlier request of the
         * connection is still to be answered. */
        ray_selector_t* cur = ray_poll_still(poll, id, serial);
        ray_ipc_conn_data_t* rcd = cur ? (ray_ipc_conn_data_t*)cur->data : NULL;
        ipc_defer_t* d = rcd ? rcd->defer : NULL;
        bool outstanding = d && d->token == dslot.token && !d->held;
        send_now = false;
        if (outstanding) {
            /* The client cancelled while the hook ran on after deferring,
             * and the hook returned without looking: its cancel was raised
             * (by the SIGURG handler), or its byte is on the socket still
             * (it came after the handler last looked).  The cancel is the
             * reply, now, as it is when the hook does look and fails: a
             * request the client gave up on is not held to its deadline,
             * and on a moved connection its byte is confirmed with it (or,
             * held, by the earlier reply it waits for). */
            int took = 0;
            bool cancelled = req_cancelled ||
                             oob_cancel_for((int)cur->fd, cancel_seq, &took);
            if (took) taken = 1;
            bool ended = dslot.hook_failed || cancelled;
            if (ended && !dslot.hook_failed) {
                ipc_drop(result);
                result = ray_error("cancel", "interrupted");
            }
            if (ended && !defer_behind(d)) {
                defer_unlink(d);
                defer_free(d);
                send_now = true;
            } else {
                /* A byte taken while the hook ran: the connection's next
                 * reply confirms it. */
                if (taken && cur->xport) rcd->cancel_ack_owed = true;
                /* `result` is the whole reply, a verbose one's
                 * [captured, result] included: framed as it is. */
                if (ended) defer_hold(d, cur, response_for(cur, result, rcd->compress_threshold));
                else defer_pause(d, cur);
            }
        } else if (taken && rcd && cur->xport) {
            /* Answered inside the hook, before the byte taken while it ran
             * on: no reply of this request is left to confirm it, so the
             * connection's next one does. */
            rcd->cancel_ack_owed = true;
        }
        if (!outstanding && dslot.hook_failed) {
            /* Answered inside the hook (`.ipc.reply`), or its connection
             * closed, and then the hook raised: no reply is left to carry
             * the error.  Log it, as an async hook's error is, rather than
             * drop it silently.  `hook_failed` is the test, not the result:
             * a verbose request's result is the [captured, result] list,
             * which holds the error as a cell. */
            fprintf(stderr, "ipc: .ipc.on.sync raised after its deferred reply was sent or its connection closed; the error was not sent\n");
        }
    }
    if (send_now) {
        ray_selector_t* cur = ray_poll_still(poll, id, serial);
        /* Flush any multicast frame still queued to this fd before the RESP,
         * so the reply lands on a frame boundary instead of splicing into a
         * half-sent push.  A drain error means the peer is gone — skip the
         * write and let the poll/pump layer deregister it. */
        ray_ipc_conn_data_t* qcd = cur ? (ray_ipc_conn_data_t*)cur->data : NULL;
        if (cur && qcd && qcd->cb_used && !qcd->sync_waiting) {
            /* A connection used for .ipc.send.cb: what the peer does not
             * take now is queued, written as it reads, so the loop is not
             * held on a peer that does not read.  Not inside a blocking
             * send's wait on it, which writes nothing queued.  A reply
             * that cannot go closes the connection (reply_queue): `cur` is
             * this id's selector still, as nothing ran since it was looked
             * up, and its requests end with `io`, once. */
            if (reply_queue(poll, cur, result, taken) < 0) ray_poll_deregister(poll, id);
        } else if (cur &&
            conn_tx_drain_blocking(poll, cur, -1) == 0)
            {
                ray_ipc_conn_data_t* rcd = (ray_ipc_conn_data_t*)cur->data;
                /* `cd` may have been freed by the eval (it can close its own
                 * connection), so only the revalidated one is touched. */
                uint8_t ack = 0;
                if (cur->xport && (taken || (rcd && rcd->cancel_ack_owed))) {
                    ack = RAY_IPC_FLAG_CANCEL_SEEN;
                    if (rcd) rcd->cancel_ack_owed = false;
                }
                send_response(cur, result,
                              rcd ? rcd->compress_threshold
                                  : ray_ipc_link_threshold((ray_sock_t)cur->fd),
                              ack);
            }
    }
    defer_flush_held(poll, id, serial);
    /* every request that failed (an error in the evaluation, a message that is no
     * expression, a verbose reply whose result is an error) left a block behind */
    ipc_drop(result);
    /* The request is served: this is the end of the server's unit of work,
     * and stamping here is what lets the poll loop tell an idle server from
     * one between two requests.  Stamping on frame arrival instead would
     * make the measured gap the request's own duration. */
    ray_heap_note_activity();
    /* The heap's statement boundary, as after a REPL statement: among the
     * rest, free blocks that stayed unused for a few requests give their
     * pages back (pass 5).  Without it a server never ages them and keeps
     * its largest working set, which pushes the tables' pages out of the
     * page cache.  Only after a request that took a big block
     * (ray_heap_boundary_due): pings and small writes between two heavy
     * queries do not age the first one's scratch.  Not inside an
     * evaluation (a request served while a statement waits on its own
     * connection): that is no boundary. */
    if (ray_eval_depth() == 0 && ray_heap_boundary_due()) ray_heap_gc();
    ray_enccol_cache_trim();
    ray_heap_relieve();

    return NULL;
}

static void ipc_on_close(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_mcast_on_close(poll, sel ? sel->id : -1);
    /* Fire `.ipc.on.close` BEFORE tearing the per-conn state down so a
     * hook reading `.ipc.handle` still sees this connection's id, and
     * before the listener's own close path (which would otherwise also
     * route through here) runs the hook with a stale fd.  Guard on:
     *   - sel->data: the listener itself has no conn data.
     *   - phase ≥ HEADER: the connection actually completed handshake.
     *     An inbound one that died mid-handshake never fired on.open;
     *     an outbound one is registered after its handshake, so it
     *     always qualifies.
     * The hook fires for both directions (#503): a receive-only client —
     * every multicast subscriber — otherwise learns of the peer's close
     * only by probing.  It fires once per established connection on any
     * teardown (peer EOF, socket error, local .ipc.close, eviction);
     * on.open stays inbound-only, and (.ipc.handle h) reports `inbound`
     * so one handler can tell the direction. */
    if (sel->data) {
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
        /* Requests sent with a callback end first, each with an `io` error
         * (.ipc.send.cb): taken off the queue together, before any callback
         * runs, so one that closes or sends again finds none of them; and
         * before the close hook, which then finds the handle with none. */
        cb_fail_conn(poll, sel->id, cd);
        /* A login that stops partway (a short or broken read, the peer
         * gone, the server stopped) leaves the credentials it sent in the
         * receive buffer, which is freed next: clear them first (#2589). */
        if (sel->rx.read_fn == ipc_read_creds && sel->rx.buf && sel->rx.buf->offset > 0)
            ray_wipe_secret("partial", sel->rx.buf->data, (size_t)sel->rx.buf->offset);
        /* A deferred request outstanding here ends unanswered, before the
         * close hook runs: a `.ipc.reply` with its token, there or later,
         * is refused rather than written to a connection going away. */
        defer_drop_conn(sel, cd);
        /* Reads held for the backlog end too, as the deferral's pause does:
         * a send with a time limit in the close hook reads its reply. */
        if (cd->rx_held) {
            cd->rx_held = false;
            sel->tx_room_fn = NULL;
            sel->rx_paused = false;
        }
        if (cd->phase == RAY_IPC_PHASE_HEADER ||
            cd->phase == RAY_IPC_PHASE_PAYLOAD) {
            hook_call_lifecycle(poll, IPC_HOOK_CLOSE, sel->id);
            ray_mcast_on_close(poll, sel->id);   /* what the hook subscribed */
            defer_drop_conn(sel, cd);   /* a request its send read behind the response, deferred */
        }
        /* After the hook: what it posts and sends goes where the peer reads,
         * and a move to a transport that a send of its completed ends here. */
        ray_poll_xport_detach(poll, sel);
        /* A RESP deposited for a sync wait that never consumed it
         * (connection died mid-round-trip) would otherwise leak. */
        if (cd->sync_resp) {
            if (cd->sync_resp != RAY_NULL_OBJ) ray_release(cd->sync_resp);
            cd->sync_resp = NULL;
        }
        if (cd->upgrade_resp) {
            ray_poll_buf_free(cd->upgrade_resp);
            cd->upgrade_resp = NULL;
        }
        if (cd->pending_xport) {
            cd->pending_xport->ops->destroy(cd->pending_xport);
            cd->pending_xport = NULL;
#ifdef RAY_IPC_XPORT
            rdma_pending_forget(cd);
#endif
        }
        if (cd->switch_xport) {
            cd->switch_xport->ops->destroy(cd->switch_xport);
            cd->switch_xport = NULL;
        }
        ray_poll_auth_release(cd->auth);   /* closed with its login pending */
        cd->auth = NULL;
#ifdef RAY_IPC_XPORT
        shm_offers_drop_conn(poll, sel->id, sel->serial);
#endif
        ray_sys_free(sel->data);
        sel->data = NULL;
    }
    ipc_request_fd_closes((int)sel->fd);
    ray_sock_close((ray_sock_t)sel->fd);
}


/* ======================================================================
 * Transport upgrades
 *
 * The client asks, the server answers, both over the TCP frames they
 * already speak (RAY_IPC_MSG_UPGRADE).  Shared memory needs a second,
 * private road for the descriptors: the server makes the rings, keeps
 * them under a one-use token, and the client shows the token on the
 * server's abstract Unix socket — from the same user, checked by peer
 * credentials — to receive them.  RDMA needs no second road: the records
 * carry everything, and the client proves the fabric with a probe before
 * it says XP_READY.
 *
 * Each direction then switches on its own, marked by its writer's last
 * TCP frame (XP_SWITCHED).  The server moves when the descriptors have
 * gone (or on XP_READY): it sends its XP_SWITCHED and writes to the
 * transport from then on, but keeps reading TCP.  The client, reading
 * that frame — in whichever wait of its own it arrives, a callback's
 * nested round trip included — reads the transport from then on, sends
 * its own XP_SWITCHED after whatever it had queued, and writes to the
 * transport too.  The server reads the transport once that frame is in.
 * So a frame either side writes while the other is still moving — a
 * callback's post during the client's negotiation, its reply — is read
 * on the road it was written to, in order.
 * ====================================================================== */

/* One UPGRADE frame, written straight to the socket: the connection is on
 * TCP while it negotiates, and its queue was drained first. */
static int upgrade_send(ray_selector_t* sel, const uint8_t* rec, size_t n)
{
    if (sel->tx_cut) return -1;
    ray_sock_t fd = (ray_sock_t)sel->fd;
    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = 0,
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = RAY_IPC_MSG_UPGRADE,
        .size    = (int64_t)n,
    };
    if (ray_sock_send(fd, &hdr, sizeof hdr) >= 0 && ray_sock_send(fd, rec, n) >= 0) return 0;
    sel->tx_cut = true;
    return -1;
}

#ifdef RAY_IPC_XPORT

/* Once a connection moves, nothing crosses the host's network any more:
 * compression would buy no bandwidth with the CPU it costs. */
static void upgraded_threshold(ray_ipc_conn_data_t* cd)
{
    if (!cd->compress_explicit) cd->compress_threshold = RAY_IPC_COMPRESS_NEVER;
}

/* ---- the server's side: offers and the Unix side channel ---- */

/* A same-host upgrade offered and not yet taken: the token the client
 * shows on the Unix socket, the connection, the rings and the
 * descriptors to pass.  Offers nobody takes expire. */
typedef struct {
    bool         used;
    uint8_t      token[XP_TOKEN_LEN];
    ray_poll_t*  poll;
    int64_t      conn_id;
    uint64_t     serial;    /* the connection's, to tell a reused id apart */
    ray_xport_t* xport;
    int          fds[3];
    int64_t      made_ms;
} shm_offer_t;

#define SHM_OFFERS_MAX   32
#define SHM_OFFER_TTL_MS 10000

/* Offers and side listeners are process globals touched only by the
 * thread running the listening poll (serve_upgrade, the side channel's
 * callbacks), like g_journal: one listening poll per process is the rule,
 * enforced by nothing but this comment.  A client poll on another thread
 * (test_mcast.c's layout) never touches them. */
static shm_offer_t g_offers[SHM_OFFERS_MAX];

static void shm_offer_drop(shm_offer_t* o)
{
    if (!o->used) return;
    if (o->xport) o->xport->ops->destroy(o->xport);
    for (int i = 0; i < 3; i++) if (o->fds[i] >= 0) close(o->fds[i]);
    memset(o, 0, sizeof *o);
}

static void shm_offers_expire(void)
{
    int64_t now = ray_time_now_ms();
    for (int i = 0; i < SHM_OFFERS_MAX; i++)
        if (g_offers[i].used && now - g_offers[i].made_ms > SHM_OFFER_TTL_MS)
            shm_offer_drop(&g_offers[i]);
}

static void shm_offers_drop_conn(ray_poll_t* poll, int64_t id, uint64_t serial)
{
    for (int i = 0; i < SHM_OFFERS_MAX; i++)
        if (g_offers[i].used && g_offers[i].poll == poll &&
            g_offers[i].conn_id == id && g_offers[i].serial == serial)
            shm_offer_drop(&g_offers[i]);
}

/* A server's RDMA endpoints answered and not yet confirmed: each holds
 * registered memory until the client says XP_READY or XP_REFUSE, so an
 * endpoint nobody confirms within RDMA_PENDING_TTL_MS is destroyed (the
 * client's own probe gives up after 3 s), and no more than
 * RDMA_PENDING_MAX wait at once.  Touched only by the listening poll's
 * thread, like g_offers. */
typedef struct {
    ray_ipc_conn_data_t* cd;
    int64_t              made_ms;
} rdma_pending_t;

#define RDMA_PENDING_MAX    16
#define RDMA_PENDING_TTL_MS 10000

static rdma_pending_t g_rdma_pending[RDMA_PENDING_MAX];

static void rdma_pending_note(ray_ipc_conn_data_t* cd)
{
    for (int i = 0; i < RDMA_PENDING_MAX; i++)
        if (!g_rdma_pending[i].cd) {
            g_rdma_pending[i].cd      = cd;
            g_rdma_pending[i].made_ms = ray_time_now_ms();
            return;
        }
}

static void rdma_pending_forget(ray_ipc_conn_data_t* cd)
{
    for (int i = 0; i < RDMA_PENDING_MAX; i++)
        if (g_rdma_pending[i].cd == cd) memset(&g_rdma_pending[i], 0, sizeof g_rdma_pending[i]);
}

static void rdma_pending_expire(void)
{
    int64_t now = ray_time_now_ms();
    for (int i = 0; i < RDMA_PENDING_MAX; i++) {
        ray_ipc_conn_data_t* cd = g_rdma_pending[i].cd;
        if (!cd || now - g_rdma_pending[i].made_ms <= RDMA_PENDING_TTL_MS) continue;
        if (cd->pending_xport) cd->pending_xport->ops->destroy(cd->pending_xport);
        cd->pending_xport = NULL;   /* a late XP_READY finds nothing and gets no XP_SWITCHED */
        memset(&g_rdma_pending[i], 0, sizeof g_rdma_pending[i]);
    }
}

static bool rdma_pending_room(void)
{
    for (int i = 0; i < RDMA_PENDING_MAX; i++)
        if (!g_rdma_pending[i].cd) return true;
    return false;
}

static bool random_bytes(uint8_t* p, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t at = 0;
    while (at < n) {
        ssize_t r = read(fd, p + at, n - at);
        if (r <= 0) { close(fd); return false; }
        at += (size_t)r;
    }
    close(fd);
    return true;
}

static void hex_of(const uint8_t* p, size_t n, char* out)
{
    static const char* d = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = d[p[i] >> 4];
        out[2 * i + 1] = d[p[i] & 15];
    }
    out[2 * n] = 0;
}

/* The side channel's listener, one per poll that listens, named after
 * the process and its descriptor so the name is unique on the host; the
 * name travels in the offer. */
typedef struct {
    ray_poll_t* poll;
    int64_t     id;
    char        name[XP_NAME_MAX];
} shm_side_t;

#define SHM_SIDES_MAX 16
static shm_side_t g_sides[SHM_SIDES_MAX];

static shm_side_t* shm_side_for(ray_poll_t* poll)
{
    for (int i = 0; i < SHM_SIDES_MAX; i++)
        if (g_sides[i].poll == poll) return &g_sides[i];
    return NULL;
}

static void shm_side_on_close(ray_poll_t* poll, ray_selector_t* sel)
{
    for (int i = 0; i < SHM_SIDES_MAX; i++)
        if (g_sides[i].poll == poll && g_sides[i].id == sel->id)
            memset(&g_sides[i], 0, sizeof g_sides[i]);
    close((int)sel->fd);
}

/* Moves `conn`'s writing to `x`, its queue drained first so no frame
 * straddles the two roads; its reading moves too unless `rx_on_sock`
 * keeps it on the socket until the peer's last TCP frame.  On any failure
 * the connection is dropped: the peer has moved, or is about to, and TCP
 * alone can no longer carry it. */
static bool conn_move(ray_poll_t* poll, int64_t id, ray_xport_t* x, bool rx_on_sock)
{
    ray_selector_t* conn = ray_poll_get(poll, id);
    if (!conn || !conn->data || conn->xport ||
        conn_tx_drain_blocking(poll, conn, -1) < 0 ||
        ray_poll_xport_attach(poll, conn, x) < 0) {
        x->ops->destroy(x);
        if (conn) ray_poll_deregister(poll, id);
        return false;
    }
    conn->rx_on_sock = rx_on_sock;
    upgraded_threshold((ray_ipc_conn_data_t*)conn->data);
    return true;
}

/* The server's side of a move: the connection writes to `x` from now on,
 * and the client hears so in the server's last TCP frame.  The client
 * may still be writing TCP — a callback it runs before that frame
 * reaches it can post on this connection — so the server reads the
 * socket until the client's own last TCP frame says it has moved. */
static void server_switch(ray_poll_t* poll, int64_t id, ray_xport_t* x)
{
    ray_selector_t* conn = ray_poll_get(poll, id);
    if (!conn) { x->ops->destroy(x); return; }
    if (conn_move(poll, id, x, true)) {
        uint8_t switched = XP_SWITCHED;
        if (upgrade_send(conn, &switched, 1) < 0) ray_poll_deregister(poll, id);
    }
}

/* The client's side, as the server's last TCP frame is read: everything
 * the server wrote before moving has been read, so the client reads the
 * transport from now on; what the client queued goes out on TCP, then
 * its own last TCP frame, then it writes to the transport too.  False
 * when the connection was dropped. */
static bool client_switch(ray_poll_t* poll, int64_t id, ray_xport_t* x)
{
    ray_selector_t* conn = ray_poll_get(poll, id);
    if (!conn) { x->ops->destroy(x); return false; }
    /* Bounded by the open's deadline: a server blocked writing a full ring
     * we do not read yet does not read TCP either, and a queue larger than
     * the socket takes would wait on it for ever. */
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)conn->data;
    int64_t deadline = cd ? cd->switch_deadline : -1;
    uint8_t switched = XP_SWITCHED;
    if (conn_tx_drain_blocking(poll, conn, deadline) < 0 ||
        upgrade_send(conn, &switched, 1) < 0) {
        x->ops->destroy(x);
        ray_poll_deregister(poll, id);
        return false;
    }
    return conn_move(poll, id, x, false);
}

/* The side channel's one-byte answers: 'k' with the descriptors, 'n' for
 * no — a client that hears no knows the server has not moved and stays
 * on TCP, where a silent close would have left it guessing. */
static void side_say_no(int fd)
{
    char no = 'n';
    ssize_t r = send(fd, &no, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)r;
}

/* A connection on the side channel showing a token: the descriptors go
 * to it, the offered connection moves to the rings, and the client hears
 * so on TCP. */
static ray_t* shm_side_read(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < 2 * XP_TOKEN_LEN) return NULL;
    int fd = (int)sel->fd;
    shm_offer_t* o = NULL;
    for (int i = 0; i < SHM_OFFERS_MAX && !o; i++) {
        if (!g_offers[i].used) continue;
        char hex[2 * XP_TOKEN_LEN + 1];
        hex_of(g_offers[i].token, XP_TOKEN_LEN, hex);
        if (memcmp(hex, sel->rx.buf->data, 2 * XP_TOKEN_LEN) == 0) o = &g_offers[i];
    }
    struct ucred who;
    socklen_t wl = sizeof who;
    if (!o || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &wl) != 0 || who.uid != getuid()) {
        side_say_no(fd);
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }
    shm_offer_t taken = *o;
    memset(o, 0, sizeof *o);

    char byte = 'k';
    struct iovec io = { &byte, 1 };
    union { struct cmsghdr align; char space[CMSG_SPACE(sizeof(int) * 3)]; } u;
    memset(&u, 0, sizeof u);
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov        = &io;
    mh.msg_iovlen     = 1;
    mh.msg_control    = u.space;
    mh.msg_controllen = sizeof u.space;
    struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type  = SCM_RIGHTS;
    cm->cmsg_len   = CMSG_LEN(sizeof(int) * 3);
    memcpy(CMSG_DATA(cm), taken.fds, sizeof(int) * 3);
    bool sent = sendmsg(fd, &mh, MSG_NOSIGNAL) == 1;
    for (int i = 0; i < 3; i++) close(taken.fds[i]);
    ray_poll_deregister(poll, sel->id);

    if (!sent || !ray_poll_still(poll, taken.conn_id, taken.serial)) {
        taken.xport->ops->destroy(taken.xport);
        return NULL;
    }
    server_switch(poll, taken.conn_id, taken.xport);
    return NULL;
}

/* Side connections waiting for their token.  The abstract socket has no
 * permissions of its own, so a stranger is turned away at accept, and
 * what is left is bounded: at most SHM_SIDE_CONNS_MAX wait at once, and
 * one that has not shown a token within SHM_SIDE_IDLE_MS is dropped at
 * the next accept, so idlers cannot keep every later client off the
 * rings.  A side connection's `data` is the time it was accepted. */
#define SHM_SIDE_CONNS_MAX 64
#define SHM_SIDE_IDLE_MS   5000
static int g_side_conns;

static void shm_side_conns_expire(ray_poll_t* poll)
{
    int64_t now = ray_time_now_ms();
    for (uint32_t i = 0; i < poll->n_sels; i++) {
        ray_selector_t* s = poll->sels[i];
        if (s && s->rx.read_fn == shm_side_read &&
            now - (int64_t)(intptr_t)s->data > SHM_SIDE_IDLE_MS)
            ray_poll_deregister(poll, (int64_t)i);
    }
}

static void shm_side_conn_on_close(ray_poll_t* poll, ray_selector_t* sel)
{
    (void)poll;
    if (g_side_conns > 0) g_side_conns--;
    close((int)sel->fd);
}

static ray_t* shm_side_accept(ray_poll_t* poll, ray_selector_t* sel)
{
    int c = accept4((int)sel->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (c < 0) return NULL;
    struct ucred who;
    socklen_t wl = sizeof who;
    if (g_side_conns >= SHM_SIDE_CONNS_MAX) shm_side_conns_expire(poll);
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &who, &wl) != 0 || who.uid != getuid() ||
        g_side_conns >= SHM_SIDE_CONNS_MAX) {
        /* Another user's client, or too many waiting: told no, so it
         * stays on TCP as it always could. */
        side_say_no(c);
        close(c);
        return NULL;
    }
    ray_poll_reg_t reg = {0};
    reg.fd       = c;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.read_fn  = shm_side_read;
    reg.close_fn = shm_side_conn_on_close;
    reg.data     = (void*)(intptr_t)ray_time_now_ms();
    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) { close(c); return NULL; }
    g_side_conns++;
    shm_offers_expire();
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, 2 * XP_TOKEN_LEN);
    return NULL;
}

static void shm_side_listen(ray_poll_t* poll)
{
    if (shm_side_for(poll)) return;
    shm_side_t* slot = NULL;
    for (int i = 0; i < SHM_SIDES_MAX && !slot; i++)
        if (!g_sides[i].poll) slot = &g_sides[i];
    if (!slot) return;
    int u = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (u < 0) return;
    char name[XP_NAME_MAX];
    int len = snprintf(name, sizeof name, "rayforce-shm.%ld.%d", (long)getpid(), u);
    struct sockaddr_un ua;
    memset(&ua, 0, sizeof ua);
    ua.sun_family = AF_UNIX;
    memcpy(ua.sun_path + 1, name, (size_t)len);   /* abstract: no file, gone with the process */
    if (bind(u, (struct sockaddr*)&ua, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)len)) != 0 ||
        listen(u, 64) != 0) {
        close(u);
        return;
    }
    ray_poll_reg_t reg = {0};
    reg.fd       = u;
    reg.type     = RAY_SEL_SOCKET;
    reg.read_fn  = shm_side_accept;
    reg.close_fn = shm_side_on_close;
    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) { close(u); return; }
    slot->poll = poll;
    slot->id   = id;
    memcpy(slot->name, name, (size_t)len + 1);
}

/* ---- the client's side: fetching the rings ---- */

/* The descriptors of an offer, fetched over the server's Unix socket
 * with its token, within the deadline.  1 with the descriptors in fds;
 * 0 when the server could not be reached (it has not seen the token, so
 * it has not moved: the connection may stay on TCP); -1 when it was
 * reached and the fetch still failed (it may have moved: the connection
 * is lost). */
static int shm_fetch_rings(const char* name, const uint8_t* token, int fds[3], int64_t deadline)
{
    size_t len = strlen(name);
    if (len == 0 || len >= XP_NAME_MAX) return 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path + 1, name, len);
    int64_t left = deadline - ray_time_now_ms();
    int wait_ms = left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
    if (connect(s, (struct sockaddr*)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len)) != 0) {
        /* A full backlog on a busy server says EAGAIN: wait for it within
         * the deadline rather than block without one. */
        struct pollfd pc = { s, POLLOUT, 0 };
        int err = errno;
        if (!(err == EAGAIN || err == EINPROGRESS) || poll(&pc, 1, wait_ms) <= 0 ||
            connect(s, (struct sockaddr*)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len)) != 0) {
            if (errno != EISCONN) { close(s); return 0; }
        }
    }
    char hex[2 * XP_TOKEN_LEN + 1];
    hex_of(token, XP_TOKEN_LEN, hex);
    if (ray_sock_send_until(s, hex, 2 * XP_TOKEN_LEN, deadline) < 0) { close(s); return 0; }
    char byte;
    struct iovec io = { &byte, 1 };
    union { struct cmsghdr align; char space[CMSG_SPACE(sizeof(int) * 3)]; } u;
    memset(&u, 0, sizeof u);
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov        = &io;
    mh.msg_iovlen     = 1;
    mh.msg_control    = u.space;
    mh.msg_controllen = sizeof u.space;
    left = deadline - ray_time_now_ms();
    wait_ms = left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
    struct pollfd p = { s, POLLIN, 0 };
    bool got = poll(&p, 1, wait_ms) > 0 && recvmsg(s, &mh, MSG_CMSG_CLOEXEC) == 1;
    if (got && byte == 'n') { close(s); return 0; }   /* refused before anything moved */
    /* Exactly three descriptors in one message, or none of what came is
     * kept: a stray descriptor installed by recvmsg must still be closed. */
    bool ok = false;
    for (struct cmsghdr* cm = got ? CMSG_FIRSTHDR(&mh) : NULL; cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        size_t n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int* got_fds = (int*)CMSG_DATA(cm);
        if (!ok && n == 3 && byte == 'k') {
            memcpy(fds, got_fds, sizeof(int) * 3);
            ok = true;
        } else {
            for (size_t i = 0; i < n; i++) close(got_fds[i]);
        }
    }
    close(s);
    return ok ? 1 : -1;
}

/* Pumps the connection until the server's UPGRADE frame is deposited.
 * 0 with the frame in *reply; -1 when the connection closed or the
 * deadline passed (the caller closes it: the exchange is half done). */
static int upgrade_wait(ray_poll_t* poll, int64_t id, int64_t deadline, ray_poll_buf_t** reply)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel || !sel->data) return -1;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    cd->upgrade_waiting = true;
    cd->upgrade_resp    = NULL;
    const uint64_t serial = sel->serial;
    for (;;) {
        int rc = ray_poll_serve_rx(poll, id);
        sel = ray_poll_still(poll, id, serial);
        if (!sel) return -1;
        if (rc > 0) continue;   /* all that has come, as a sync send's wait below */
        if (cd->upgrade_resp) {
            *reply = cd->upgrade_resp;
            cd->upgrade_resp    = NULL;
            cd->upgrade_waiting = false;
            return 0;
        }
        if (rc < 0) return -1;
        int64_t left = deadline - ray_time_now_ms();
        if (left <= 0) { cd->upgrade_waiting = false; return -1; }
        int w = conn_wait_readable(sel, left > INT_MAX ? INT_MAX : (int)left);
        if (w == -2) continue;
        if (w < 0) { cd->upgrade_waiting = false; return -1; }
    }
}

static int upgrade_exchange(ray_poll_t* poll, int64_t id, const uint8_t* rec, size_t n,
                            int64_t deadline, ray_poll_buf_t** reply)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel || conn_tx_drain_blocking(poll, sel, deadline) < 0 ||
        upgrade_send(sel, rec, n) < 0)
        return -1;
    return upgrade_wait(poll, id, deadline, reply);
}

static uint8_t reply_kind(const ray_poll_buf_t* r)
{
    return r && r->offset >= 1 ? r->data[0] : XP_REFUSE;
}

#endif /* RAY_IPC_XPORT */

/* A client's upgrade record, answered: shared memory on this host (the
 * rings made and offered under a token), RDMA (our record, the move
 * waiting for the client's XP_READY once its probe has crossed), or a
 * refusal.  XP_READY and a client's XP_REFUSE settle a pending RDMA
 * endpoint and are not answered. */
static void serve_upgrade(ray_poll_t* poll, int64_t id, ray_ipc_conn_data_t* cd,
                          ray_poll_buf_t* payload)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel) return;
    const uint8_t* r = payload->data;
    size_t n = (size_t)payload->offset;
    uint8_t kind = n ? r[0] : XP_REFUSE;
    uint8_t answer[1 + XP_TOKEN_LEN + 8 + XP_NAME_MAX + sizeof(ray_rdma_record_t)];
    size_t  alen = 1;
    answer[0] = XP_REFUSE;
    ray_xport_t* rdma = NULL;
#ifdef RAY_IPC_XPORT
    if (cd->pending_xport && (kind == XP_READY || kind == XP_REFUSE)) {
        ray_xport_t* x = cd->pending_xport;
        cd->pending_xport = NULL;
        rdma_pending_forget(cd);
        if (kind == XP_READY) server_switch(poll, id, x);
        else x->ops->destroy(x);
        return;
    }
    if (kind == XP_READY || kind == XP_REFUSE || kind == XP_SWITCHED)
        return;   /* nothing pending: nothing to say */
    bool may = !sel->xport && !cd->pending_xport && !cd->switch_xport &&
               (cd->peer_caps & RAY_IPC_CAP_XPORT);
    if (may && kind == XP_SHM_ASK && n == 1 + RAY_SHM_IDENTITY_LEN &&
        policy_allows(g_xport_policy, RAY_XPORT_SHM)) {
        const char* me = ray_shm_host_identity();
        shm_side_t* side = shm_side_for(poll);
        if (side && *me && memcmp(r + 1, me, RAY_SHM_IDENTITY_LEN) == 0) {
            shm_offers_expire();
            shm_offers_drop_conn(poll, id, sel->serial);   /* at most one offer per connection */
            shm_offer_t* slot = NULL;
            for (int i = 0; i < SHM_OFFERS_MAX && !slot; i++)
                if (!g_offers[i].used) slot = &g_offers[i];
            if (slot) {
                uint64_t ring = ray_shm_ring_bytes();
                int fds[3] = { -1, -1, -1 };
                ray_xport_t* x = ray_shm_create(ring, fds);
                uint8_t token[XP_TOKEN_LEN];
                if (x && random_bytes(token, sizeof token)) {
                    slot->used    = true;
                    memcpy(slot->token, token, sizeof token);
                    slot->poll    = poll;
                    slot->conn_id = id;
                    slot->serial  = sel->serial;
                    slot->xport   = x;
                    memcpy(slot->fds, fds, sizeof fds);
                    slot->made_ms = ray_time_now_ms();
                    size_t nl = strlen(side->name) + 1;
                    answer[0] = XP_SHM_OFFER;
                    memcpy(answer + 1, token, XP_TOKEN_LEN);
                    memcpy(answer + 1 + XP_TOKEN_LEN, &ring, 8);
                    memcpy(answer + 1 + XP_TOKEN_LEN + 8, side->name, nl);
                    alen = 1 + XP_TOKEN_LEN + 8 + nl;
                } else if (x) {
                    x->ops->destroy(x);
                    for (int i = 0; i < 3; i++) close(fds[i]);
                }
            }
        }
    } else if (may && kind == XP_RDMA && n == 1 + sizeof(ray_rdma_record_t) &&
               policy_allows(g_xport_policy, RAY_XPORT_RDMA) && ray_rdma_available()) {
        ray_rdma_record_t peer, mine;
        memcpy(&peer, r + 1, sizeof peer);
        rdma_pending_expire();
        rdma = rdma_pending_room() ? ray_rdma_create(&mine, true) : NULL;
        if (rdma && !ray_rdma_connect(rdma, &peer)) { rdma->ops->destroy(rdma); rdma = NULL; }
        if (rdma) {
            answer[0] = XP_RDMA;
            memcpy(answer + 1, &mine, sizeof mine);
            alen = 1 + sizeof mine;
        }
    }
#else
    (void)kind; (void)cd;
#endif
    if (conn_tx_drain_blocking(poll, sel, -1) < 0 ||
        upgrade_send(sel, answer, alen) < 0) {
        if (rdma) rdma->ops->destroy(rdma);
        ray_poll_deregister(poll, id);
        return;
    }
#ifdef RAY_IPC_XPORT
    if (rdma) {
        cd->pending_xport = rdma;   /* moved on the client's XP_READY */
        rdma_pending_note(cd);
    }
#endif
}

#ifdef RAY_IPC_XPORT
/* The client's wait for the server's XP_SWITCHED with `x` made: the rx
 * pump moves the connection as the frame is read (client_switch).  0 when
 * it moved to `x`; -1 when it did not (the caller closes it). */
static int client_await_switch(ray_poll_t* poll, int64_t id, ray_xport_t* x, int64_t deadline)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    cd->switch_xport    = x;
    cd->switch_deadline = deadline;
    const uint64_t serial = sel->serial;
    ray_poll_buf_t* reply = NULL;
    int rc = upgrade_wait(poll, id, deadline, &reply);
    uint8_t k = reply_kind(reply);
    ray_poll_buf_free(reply);
    sel = ray_poll_still(poll, id, serial);
    if (!sel) return -1;                             /* closed: its close took x */
    if (cd->switch_xport) {                          /* never moved */
        cd->switch_xport->ops->destroy(cd->switch_xport);
        cd->switch_xport = NULL;
        return -1;
    }
    return rc == 0 && k == XP_SWITCHED && sel->xport == x ? 0 : -1;
}
#endif

/* A new client connection, handshaken and registered: ask the server to
 * move it.  Shared memory when the peer is on this host, RDMA when it is
 * on another and this host has a device; `want` names one of them to
 * insist on.  0 when the connection is ready (moved, or on TCP where AUTO
 * allows); -7 when `want` cannot be honoured; -1 when the exchange broke
 * the connection.  The caller closes it on either failure. */
static int client_upgrade(ray_poll_t* poll, int64_t id, int want, int64_t deadline)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel || !sel->data) return -1;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (want == RAY_IPC_XPORT_TCP) return 0;
    if (!(cd->peer_caps & RAY_IPC_CAP_XPORT)) return want == RAY_IPC_XPORT_AUTO ? 0 : -7;
#ifdef RAY_IPC_XPORT
    bool local    = ray_sock_peer_is_local((ray_sock_t)sel->fd);
    bool try_shm  = want == RAY_IPC_XPORT_SHM  || (want == RAY_IPC_XPORT_AUTO && local);
    bool try_rdma = want == RAY_IPC_XPORT_RDMA || (want == RAY_IPC_XPORT_AUTO && !local);
    int  miss     = want == RAY_IPC_XPORT_AUTO ? 0 : -7;
    ray_poll_buf_t* reply = NULL;

    if (try_shm) {
        const char* me = ray_shm_host_identity();
        if (!*me) return miss;
        uint8_t ask[1 + RAY_SHM_IDENTITY_LEN];
        ask[0] = XP_SHM_ASK;
        memcpy(ask + 1, me, RAY_SHM_IDENTITY_LEN);
        if (upgrade_exchange(poll, id, ask, sizeof ask, deadline, &reply) < 0) return -1;
        size_t fixed = 1 + XP_TOKEN_LEN + 8;
        if (reply_kind(reply) == XP_SHM_OFFER && (size_t)reply->offset > fixed + 1 &&
            (size_t)reply->offset <= fixed + XP_NAME_MAX &&
            reply->data[reply->offset - 1] == 0) {
            uint8_t token[XP_TOKEN_LEN];
            uint64_t ring;
            char name[XP_NAME_MAX];
            memcpy(token, reply->data + 1, XP_TOKEN_LEN);
            memcpy(&ring, reply->data + 1 + XP_TOKEN_LEN, 8);
            memcpy(name, reply->data + fixed, (size_t)reply->offset - fixed);
            ray_poll_buf_free(reply);
            reply = NULL;
            int fds[3];
            /* The server moves once the descriptors have gone: from then
             * on only a move of our own keeps the two in step.  A server
             * that could not be reached has not moved — a shared boot
             * identity across network namespaces, say — and the
             * connection stays on TCP where AUTO allows; its offer expires. */
            int fetched = shm_fetch_rings(name, token, fds, deadline);
            if (fetched == 0) return miss;
            if (fetched < 0) return -1;
            ray_xport_t* x = ray_shm_attach(ring, fds);   /* consumes fds */
            if (!x) return -1;
            return client_await_switch(poll, id, x, deadline);
        }
        ray_poll_buf_free(reply);
        return miss;   /* refused: stay on TCP (AUTO never tries RDMA on one host) */
    }

    if (try_rdma) {
        if (!ray_rdma_available()) return miss;
        ray_rdma_record_t mine, peer;
        ray_xport_t* x = ray_rdma_create(&mine, false);
        if (!x) return miss;
        uint8_t ask[1 + sizeof mine];
        ask[0] = XP_RDMA;
        memcpy(ask + 1, &mine, sizeof mine);
        if (upgrade_exchange(poll, id, ask, sizeof ask, deadline, &reply) < 0) {
            x->ops->destroy(x);
            return -1;
        }
        if (reply_kind(reply) == XP_RDMA && (size_t)reply->offset == 1 + sizeof peer) {
            memcpy(&peer, reply->data + 1, sizeof peer);
            ray_poll_buf_free(reply);
            /* Two devices do not make one fabric: the first write to the
             * peer's ring is the proof, and it is tried before either side
             * moves.  Without it both stay on TCP (the server drops its
             * endpoint on the refusal). */
            int64_t left = deadline - ray_time_now_ms();
            int probe_ms = left > 3000 ? 3000 : left < 100 ? 100 : (int)left;
            bool reach = ray_rdma_connect(x, &peer) && ray_rdma_probe(x, probe_ms);
            uint8_t word = reach ? XP_READY : XP_REFUSE;
            sel = ray_poll_get(poll, id);
            if (!sel || conn_tx_drain_blocking(poll, sel, deadline) < 0 ||
                upgrade_send(sel, &word, 1) < 0) {
                x->ops->destroy(x);
                return -1;
            }
            if (!reach) { x->ops->destroy(x); return miss; }
            return client_await_switch(poll, id, x, deadline);
        }
        ray_poll_buf_free(reply);
        x->ops->destroy(x);
        return miss;
    }
    return 0;
#else
    (void)deadline;
    return want == RAY_IPC_XPORT_AUTO ? 0 : -7;
#endif
}

int64_t ray_ipc_listen_at(ray_poll_t* poll, const char* host, uint16_t port)
{
    if (!poll) return -1;
    ipc_install_oob_cancel();   /* enable client Ctrl-C → SIGURG query cancel */

    ray_sock_t fd = ray_sock_listen_at(host, port);
    if (fd == RAY_INVALID_SOCK) return -1;
    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.read_fn  = ipc_accept;
    reg.close_fn = ipc_on_close;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(fd);
        return -1;
    }
    ray_selector_t* ls = ray_poll_get(poll, id);
    if (ls) ls->listener = true;   /* the mark ray_poll_listener_port reads */
    /* A server from here on (also one that started listening at runtime):
     * its code read ahead, as main does for -p (once per process). */
    ray_vm_advise_program();
#ifdef RAY_IPC_XPORT
    /* And the private Unix socket the same-host transport hands its
     * rings over.  Best effort: without it, no shared-memory offers. */
    shm_side_listen(poll);
#endif
    return id;
}

int64_t ray_ipc_listen(ray_poll_t* poll, uint16_t port)
{
    return ray_ipc_listen_at(poll, NULL, port);
}

/* ===== Connection-handle API =====
 *
 * One handle namespace: a handle is the poll selector id of an IPC
 * connection — inbound (accepted by a listener) or outbound (opened by
 * ray_ipc_connect).  Every entry point below resolves the handle in the
 * "active" poll (the poll dispatching the current hook/eval, else the
 * runtime's main poll), so server-side code can write to the very
 * handles its hooks receive — server-initiated push. */

static int64_t recv_full(ray_sock_t fd, void* buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        int64_t n = ray_sock_recv(fd, (uint8_t*)buf + total, len - total);
        if (n == 0) { errno = ECONNRESET; return -1; }   /* peer closed: not a timeout */
        if (n < 0) return -1;
        total += (size_t)n;
    }
    return (int64_t)total;
}

/* Resolve `handle` to a handshake-complete IPC connection selector in
 * the active poll.  Rejects anything else living in the selector table
 * (listeners, the REPL's stdin, conns still mid-handshake) so a stray
 * integer can never write to a non-IPC fd. */
static ray_selector_t* conn_resolve(ray_poll_t** poll_out, int64_t handle)
{
    ray_poll_t* poll = ray_ipc_active_poll();
    if (!poll) return NULL;
    ray_selector_t* sel = ray_poll_get(poll, handle);
    if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data) return NULL;
    if (sel->rx.read_fn != ipc_read_header &&
        sel->rx.read_fn != ipc_read_payload) return NULL;
    if (poll_out) *poll_out = poll;
    return sel;
}

/* Drain whatever is available on one connection's socket through its rx
 * state machine WITHOUT blocking: fill the requested rx buffer, invoke
 * read_fn for each completed phase, repeat until the socket is dry.
 * Mirrors the per-event rx loop in the poll backends; used by sync
 * sends to wait for their RESP while still dispatching any interleaved
 * frames (pushed ASYNCs, nested SYNC requests).  Returns 0 when the
 * socket has no more data right now, 1 when there may be more (its turn
 * ended: call again), -1 if the selector was
 * deregistered (peer closed or protocol error). */
static int conn_pump(ray_poll_t* poll, int64_t id)
{
    return ray_poll_serve_rx(poll, id);
}

/* Serialize + compress + frame one message into an immutable, reference-
 * counted frame (rc = 1 to the caller).  Built once per message however
 * many connections it goes to: ray_mcast_pub shares one frame across
 * every subscriber's queue (#487). */
static ray_poll_frame_t* conn_frame_msg(ray_t* msg, uint8_t msgtype,
                                        uint8_t extra_flags, size_t threshold,
                                        ray_err_t* err_out)
{
    if (err_out) *err_out = RAY_OK;
    int64_t ser_size = ray_serde_size(msg);
    if (ser_size <= 0) {
        if (err_out) *err_out = RAY_ERR_TYPE;
        return NULL;
    }

    if (!ray_ipc_queue_size_preflight(ser_size, threshold)) {
        if (err_out) *err_out = RAY_ERR_IO;
        return NULL;
    }

    uint8_t* payload = (uint8_t*)ray_alloc_raw((size_t)ser_size);
    if (!payload) {
        if (err_out) *err_out = RAY_ERR_OOM;
        return NULL;
    }
    if (ray_ser_raw(payload, msg) != ser_size) {
        ray_free_raw(payload);
        if (err_out) *err_out = RAY_ERR_IO;
        return NULL;
    }

    uint8_t* send_buf = NULL;
    size_t   send_len = 0;
    uint8_t  flags    = 0;

    if ((size_t)ser_size > threshold) {
        uint8_t* comp = (uint8_t*)ray_alloc_raw((size_t)ser_size);
        if (comp) {
            size_t clen = ray_ipc_compress_at(payload, (size_t)ser_size,
                                              comp, (size_t)ser_size, threshold);
            if (clen > 0 && clen + 4 < (size_t)ser_size) {
                send_len = clen + 4;
                send_buf = (uint8_t*)ray_alloc_raw(send_len);
                if (send_buf) {
                    uint32_t uncomp = (uint32_t)ser_size;
                    memcpy(send_buf, &uncomp, 4);
                    memcpy(send_buf + 4, comp, clen);
                    flags = RAY_IPC_FLAG_COMPRESSED;
                }
            }
            ray_free_raw(comp);
        }
    }

    if (!send_buf) {
        send_buf = payload;
        send_len = (size_t)ser_size;
        payload  = NULL;
    }

    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = (uint8_t)(flags | extra_flags),
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = msgtype,
        .size    = (int64_t)send_len,
    };

    if (!ray_ipc_queue_body_size_ok(send_len)) {
        ray_free_raw(send_buf);
        if (payload) ray_free_raw(payload);
        if (err_out) *err_out = RAY_ERR_IO;
        return NULL;
    }

    size_t total = sizeof(hdr) + send_len;
    ray_poll_frame_t* frame = ray_poll_frame_new((int64_t)total);
    if (!frame) {
        ray_free_raw(send_buf);
        if (payload) ray_free_raw(payload);
        if (err_out) *err_out = RAY_ERR_OOM;
        return NULL;
    }
    memcpy(frame->data, &hdr, sizeof(hdr));
    memcpy(frame->data + sizeof(hdr), send_buf, send_len);

    ray_free_raw(send_buf);
    if (payload) ray_free_raw(payload);
    return frame;
}

/* Serialize + frame + write one message to a connection's fd.
 * ray_sock_send loops on partial writes/EAGAIN internally, so this is
 * safe on the nonblocking fds the poll owns.  Writes directly and does NOT
 * consult sel->tx.buf, so a caller whose fd may carry a queued multicast
 * frame must conn_tx_drain_blocking() first (see sync_send /
 * ray_ipc_send_async).  Returns 0 on success, -1 on serialization or
 * socket failure. */
/* The compression policy of an established connection.  Prefer the value
 * cached on the conn data — it carries any explicit `compress` option from
 * .ipc.open, which re-deriving from the peer address would silently
 * discard — and fall back to link locality when there is no conn data. */
static size_t conn_threshold(ray_selector_t* sel)
{
    if (!sel) return (size_t)RAY_IPC_COMPRESS_THRESHOLD;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd) return cd->compress_threshold;
    return ray_ipc_link_threshold((ray_sock_t)sel->fd);
}

static int64_t conn_write_msg(ray_selector_t* sel, ray_t* msg, uint8_t msgtype,
                              uint8_t extra_flags, size_t threshold,
                              int64_t deadline_ms)
{
    ray_err_t err = RAY_OK;
    ray_poll_frame_t* frame = conn_frame_msg(msg, msgtype, extra_flags,
                                             threshold, &err);
    if (!frame) return -1;
    int64_t rc = conn_send_all(sel, frame->data, (size_t)frame->size,
                               deadline_ms);
    ray_poll_frame_release(frame);
    return rc < 0 ? -1 : 0;
}

/* Classify a failed connect or handshake step by errno.  The connect
 * and the two-byte wire handshake share one budget: ray_sock_connect
 * installs it as SO_RCVTIMEO / SO_SNDTIMEO once the connect completes,
 * so a handshake that the peer never answers surfaces as EAGAIN /
 * EWOULDBLOCK — a server that is alive and listening but inside a long
 * evaluation.  That must not read as "refused", which is what a dead
 * port says, instantly.
 *   RAY_IPC_ERR_TIMEOUT  no answer within the budget (ETIMEDOUT, EAGAIN,
 *                        EWOULDBLOCK)
 *   RAY_IPC_ERR_REFUSED  ECONNREFUSED
 *   RAY_IPC_ERR_SOCKET   anything else; errno is left holding it for the
 *                        caller's strerror. */
static int64_t connect_fail_code(int err) {
    if (err == ETIMEDOUT || err == EAGAIN) return RAY_IPC_ERR_TIMEOUT;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    if (err == EWOULDBLOCK) return RAY_IPC_ERR_TIMEOUT;
#endif
    if (err == ECONNREFUSED) return RAY_IPC_ERR_REFUSED;
    errno = err;
    return RAY_IPC_ERR_SOCKET;
}

/* A failed read or write of the handshake (the greeting, the credentials,
 * the auth result).  The server closing the connection there, an end of
 * stream or a reset, is RAY_IPC_ERR_HANDSHAKE with errno ECONNRESET: the
 * handshake was cut short, which is neither a refused connection nor a
 * rejected login.  Everything else as connect_fail_code (a stall is
 * RAY_IPC_ERR_TIMEOUT). */
static int64_t handshake_fail_code(int err) {
    if (err == ECONNRESET || err == EPIPE) {
        errno = ECONNRESET;
        return RAY_IPC_ERR_HANDSHAKE;
    }
    return connect_fail_code(err);
}

int64_t ray_ipc_connect(const char* host, uint16_t port,
                         const char* user, const char* password,
                         int timeout_ms)
{
    return ray_ipc_connect_opts(host, port, user, password, timeout_ms,
                                RAY_IPC_COMPRESS_AUTO, RAY_IPC_KEEPALIVE_AUTO);
}

int64_t ray_ipc_connect_opts(const char* host, uint16_t port,
                         const char* user, const char* password,
                         int timeout_ms, size_t compress_threshold,
                         int keepalive_ms)
{
    ray_ipc_open_opts_t o = {
        .timeout_ms         = timeout_ms,
        .compress_threshold = compress_threshold,
        .keepalive_ms       = keepalive_ms,
        .transport          = RAY_IPC_XPORT_AUTO,
    };
    return ray_ipc_connect_with(host, port, user, password, &o);
}

int64_t ray_ipc_connect_with(const char* host, uint16_t port,
                             const char* user, const char* password,
                             const ray_ipc_open_opts_t* opts)
{
    /* Public since #2602: NULL takes the defaults, and a transport that is
     * none of RAY_IPC_XPORT_* is refused before any socket, not read as a
     * policy (our_caps and client_upgrade know only those four). */
    static const ray_ipc_open_opts_t dflt = RAY_IPC_OPEN_OPTS_DEFAULT;
    if (!opts) opts = &dflt;
    if (opts->transport < RAY_IPC_XPORT_AUTO || opts->transport > RAY_IPC_XPORT_RDMA)
        return RAY_IPC_ERR_TRANSPORT;

    int    timeout_ms         = opts->timeout_ms;
    size_t compress_threshold = opts->compress_threshold;
    int    keepalive_ms       = opts->keepalive_ms;
    int    want = opts->transport == RAY_IPC_XPORT_AUTO ? g_xport_policy : opts->transport;

    /* The connection lives in the active poll's selector table — its
     * selector id IS the handle.  No poll, no handle namespace: say so up
     * front, before any socket, rather than hand out an integer nothing
     * can resolve (or a code that reads as a refused connection, #1939). */
    ray_poll_t* poll = ray_ipc_active_poll();
    if (!poll) return RAY_IPC_ERR_NO_POLL;

    /* Default the connect/handshake budget to 5s when the caller gives
     * no explicit timeout, matching the long-standing handshake timeout. */
    int connect_to = timeout_ms > 0 ? timeout_ms : 5000;
    ray_sock_t fd = ray_sock_connect(host, port, connect_to);
    if (fd == RAY_INVALID_SOCK) return connect_fail_code(errno);

    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, our_caps(want) };
    if (ray_sock_send(fd, hs, 2) < 0) {
        int e = errno;                  /* close() may clobber it */
        ray_sock_close(fd);
        return handshake_fail_code(e);
    }

    uint8_t resp[2];
    if (recv_full(fd, resp, 2) < 0) {
        int e = errno;
        ray_sock_close(fd);
        return handshake_fail_code(e);
    }

    /* Refuse a peer that speaks a different wire version.  This gives
     * the new client an explicit error at connect time rather than
     * silently sending a v3 payload to a server that would misparse
     * every atom. */
    if (resp[0] != RAY_SERDE_WIRE_VERSION) {
        ray_sock_close(fd);
        return RAY_IPC_ERR_WIRE;
    }

    /* The high bits are the capabilities both sides share; an older
     * server leaves them zero.  The rest of the byte is the auth flag. */
    uint8_t peer_caps = resp[1] & RAY_IPC_CAP_MASK & our_caps(want);
    resp[1] &= (uint8_t)~RAY_IPC_CAP_MASK;

    /* Auth required? */
    if (resp[1] == 0x01) {
        if (!password) {
            ray_sock_close(fd);
            return RAY_IPC_ERR_AUTH_NEEDED;
        }
        char cred[256];
        int cred_len;
        if (user && user[0])
            cred_len = snprintf(cred, sizeof(cred), "%s:%s", user, password);
        else
            cred_len = snprintf(cred, sizeof(cred), ":%s", password);
        /* One length byte carries the credentials and their NUL: 254
         * bytes at most.  (255 passed this check before and wrapped the
         * length byte to 0, #1947.) */
        if (cred_len < 0 || cred_len > 254) {
            ray_wipe_secret("cred", cred, sizeof cred);
            ray_sock_close(fd);
            return RAY_IPC_ERR_CREDENTIALS;
        }
        cred_len++; /* include null terminator */
        uint8_t len_byte = (uint8_t)cred_len;
        bool sent = ray_sock_send(fd, &len_byte, 1) >= 0 &&
                    ray_sock_send(fd, cred, cred_len) >= 0;
        int e = errno;
        /* Sent or not, the copy is no longer needed (#2589). */
        ray_wipe_secret("cred", cred, sizeof cred);
        if (!sent) {
            ray_sock_close(fd);
            return handshake_fail_code(e);
        }
        /* A rejection is the byte 0x01 (ipc_read_creds).  No byte at all
         * is no answer: a stall (timeout) or a close (handshake). */
        uint8_t auth_result;
        if (recv_full(fd, &auth_result, 1) < 0) {
            int e = errno;
            ray_sock_close(fd);
            return handshake_fail_code(e);
        }
        if (auth_result != 0x00) {
            ray_sock_close(fd);
            return RAY_IPC_ERR_AUTH_FAILED;
        }
    } else if (resp[1] != 0x00) {
        ray_sock_close(fd);
        errno = 0;                      /* not a close: an unexpected byte */
        return RAY_IPC_ERR_HANDSHAKE;   /* an auth byte this client does not know */
    }

#ifdef RAY_OS_WINDOWS
    { DWORD z = 0;
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&z, sizeof(z));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&z, sizeof(z)); }
#else
    { struct timeval z = {0, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &z, sizeof(z));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &z, sizeof(z)); }
#endif

    /* The handshake timeouts are gone, so from here on only keepalive
     * notices a peer that vanished without closing (#589).  Best-effort:
     * failing to arm it leaves the link no worse than before. */
    if (keepalive_ms == RAY_IPC_KEEPALIVE_AUTO)
        ray_sock_set_keepalive(fd, RAY_IPC_KEEPALIVE_DEFAULT_MS, false);
    else if (keepalive_ms > 0)
        ray_sock_set_keepalive(fd, keepalive_ms, true);

    /* Handshake + auth done (blocking socket).  Hand the fd over to the
     * poll: nonblocking, parked on a header read, same read pump as an
     * inbound connection — which is exactly what makes pushed frames
     * from the server dispatchable on this side. */
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) { ray_sock_close(fd); return RAY_IPC_ERR_RESOURCES; }
    memset(cd, 0, sizeof(*cd));
    cd->phase       = RAY_IPC_PHASE_HEADER;
    cd->listener_id = -1;               /* outbound: on.open never fires, on.close does */
    cd->opened_ns   = ray_timestamp_now_ns();
    /* -U narrows pushed evals too: the poll's role, never a listener's own
     * (ray_poll_listener_auth_set), which is for what that listener accepts. */
    cd->restricted  = poll->restricted;
    cd->compress_threshold = (compress_threshold == RAY_IPC_COMPRESS_AUTO)
                           ? ray_ipc_link_threshold(fd)
                           : compress_threshold;
    cd->compress_explicit = compress_threshold != RAY_IPC_COMPRESS_AUTO;
    cd->peer_caps = peer_caps;

    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = ipc_read_header;
    reg.close_fn = ipc_on_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(fd);
        ray_sys_free(cd);
        return RAY_IPC_ERR_RESOURCES;
    }
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, sizeof(ray_ipc_header_t));

    /* Registered and parked on a header read like any connection, so the
     * upgrade exchange below runs through the same rx pump: whatever the
     * server pushes meanwhile is dispatched, not lost. */
    if ((peer_caps & RAY_IPC_CAP_XPORT) || want != RAY_IPC_XPORT_AUTO) {
        int64_t deadline = ray_time_now_ms() + connect_to;
        const uint64_t serial = ns ? ns->serial : 0;
        cd->negotiating = true;
        int rc = client_upgrade(poll, id, want, deadline);
        /* A hook the exchange ran may have closed the connection, its `cd`
         * freed and its id another's by now: only this one is touched. */
        ns = ray_poll_still(poll, id, serial);
        if (ns) ((ray_ipc_conn_data_t*)ns->data)->negotiating = false;
        if (rc < 0) {
            if (ns) ray_poll_deregister(poll, id);
            return rc == RAY_IPC_ERR_TRANSPORT ? RAY_IPC_ERR_TRANSPORT : RAY_IPC_ERR_UPGRADE;
        }
    }

    return id;
}

void ray_ipc_close(int64_t handle)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel || sel->closing) return;   /* closing already: as a closed handle */
    /* Deregister fires ipc_on_close: socket closed, conn data freed,
     * and the on.close hook for inbound connections — so a server can
     * kick a client through the same handle its hooks were given. */
    sel->by_us = true;
    ray_poll_deregister(poll, sel->id);
}

uint64_t ray_ipc_handle_serial(int64_t handle)
{
    ray_selector_t* sel = conn_resolve(NULL, handle);
    return sel ? sel->serial : 0;
}

void ray_ipc_close_serial(int64_t handle, uint64_t serial)
{
    if (serial && ray_ipc_handle_serial(handle) == serial) ray_ipc_close(handle);
}

void ray_ipc_drop(int64_t handle, uint64_t serial)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel || sel->serial != serial) return;
    /* A peer that wrote and went: the poll loop runs what it wrote, then
     * ends the connection on the hangup. */
    char b;
    if (sel->peer_gone && recv((ray_sock_t)sel->fd, &b, 1, MSG_PEEK) > 0) return;
    ray_poll_deregister(poll, handle);
}

/* Sync round-trip on any connection handle.  Writes a SYNC frame, then
 * pumps this connection's rx machinery until the matching RESP frame is
 * deposited — dispatching (not swallowing) any frames that arrive in
 * between: a pushed ASYNC gets evaluated, a nested SYNC request from
 * the peer gets evaluated and answered.  Full-duplex, either side of
 * the wire.
 *
 * timeout_ms > 0 bounds the transport side (#589): draining bytes already
 * queued on the connection, writing the request, and waiting for the
 * reply.  The writes are cut off at the deadline; the wait is not.  It
 * does not preempt dispatch: the deadline is looked at only after a pump
 * turn that found the stream empty, so a frame evaluated meanwhile runs to
 * its end and the send can return past the deadline (with the reply, if
 * it arrived meanwhile).  A turn cut at RAY_POLL_RX_TURN is followed by
 * the next without a look, so a peer that keeps every turn full leaves no
 * wall-clock bound.
 * On expiry the connection is closed — on.close fires — because a RESP
 * carries no request id: a reply that arrived later would be taken as
 * the answer to the NEXT send on the handle.  A write cut off by the
 * deadline has left a partial frame on the stream, which is unusable for
 * the same reason.  Before closing, the peer is sent the same urgent-data
 * cancel as Ctrl-C, best-effort: a peer that does not check for it keeps
 * evaluating a query nobody will read. */
/* The cancel byte for the sync request outstanding on `sel`: '!' on
 * TCP, the request's number on a moved connection.
 *
 * On a moved connection nothing reads the socket but the cancel path, so
 * a byte held up in the network could arrive 256 requests later and name
 * a request it was never for.  The client therefore keeps at most one
 * byte unconfirmed: the server's next reply after it takes the byte
 * carries RAY_IPC_FLAG_CANCEL_SEEN.  The same request's byte is not sent
 * twice (a second urgent byte would turn the first into stream data).
 * Returns false when a byte for another request is still unconfirmed:
 * the connection can no longer cancel safely and the caller closes it. */
static bool g_cancel_hold_for_test = false;

void ray_ipc_hold_cancel_for_test(bool hold) { g_cancel_hold_for_test = hold; }

int ray_ipc_cancel_unconfirmed_for_test(int64_t handle)
{
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_selector_t* sel = poll ? ray_poll_get(poll, handle) : NULL;
    ray_ipc_conn_data_t* cd = sel ? (ray_ipc_conn_data_t*)sel->data : NULL;
    return cd && cd->cancel_unconfirmed ? (int)cd->cancel_tag : -1;
}

static bool send_cancel(ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (!sel->xport || !cd) {
        ray_sock_send_oob((ray_sock_t)sel->fd, '!');
        return true;
    }
    if (cd->cancel_unconfirmed)
        return cd->cancel_tag == cd->tx_sync_seq;
    cd->cancel_unconfirmed = true;
    cd->cancel_tag = cd->tx_sync_seq;
    if (!g_cancel_hold_for_test)
        ray_sock_send_oob((ray_sock_t)sel->fd, (char)cd->tx_sync_seq);
    return true;
}

int ray_ipc_send_cancel(int64_t handle)
{
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_selector_t* sel = poll ? ray_poll_get(poll, handle) : NULL;
    if (!sel || !sel->data) return -1;
    return send_cancel(sel) ? 0 : -2;
}

static ray_t* sync_expire(ray_poll_t* poll, int64_t id, int64_t timeout_ms)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (sel) {
        (void)send_cancel(sel);   /* closing either way */
        ray_poll_deregister(poll, id);
    }
    return ray_error("io", "ipc send timed out after %lld ms; connection closed",
                     (long long)timeout_ms);
}

/* Longest single wait of a sync send for its reply: a cancel requested
 * just before a wait is forwarded within this (see the loop below). */
#define SYNC_WAIT_SLICE_MS 50

static ray_t* sync_send_wait(int64_t handle, ray_t* msg, uint8_t extra_flags,
                             int64_t timeout_ms);

/* A sync send, counted as waiting from its first byte to its reply: while
 * it waits, a process cancel (Ctrl-C) is its to forward, and a server
 * request evaluated meanwhile on another thread neither clears nor acts on
 * it (#1623). */
static ray_t* sync_send(int64_t handle, ray_t* msg, uint8_t extra_flags,
                        int64_t timeout_ms)
{
    ray_cancel_waiter(1);
    ray_t* r = sync_send_wait(handle, msg, extra_flags, timeout_ms);
    ray_cancel_waiter(-1);
    return r;
}

static ray_t* sync_send_wait(int64_t handle, ray_t* msg, uint8_t extra_flags,
                             int64_t timeout_ms)
{
    int64_t deadline = timeout_ms > 0 ? ray_time_now_ms() + timeout_ms : -1;

    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) return msg;
        owned = true;
    }

    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) {
        if (owned) ray_release(msg);
        return ray_error("io", "connection closed");
    }
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd->sync_waiting) {
        /* A sync wait is already pumping this conn further down the
         * stack (hook → nested send on the SAME handle).  Two waiters
         * can't both claim the next RESP — refuse the inner one. */
        if (owned) ray_release(msg);
        return ray_error("io", "nested sync send on busy handle");
    }
    if (cd->cb_owed) {
        /* Requests sent with .ipc.send.cb wait for their replies here (or
         * one that ended with the connection still has its reply due): the
         * next reply is theirs, not this send's. */
        if (owned) ray_release(msg);
        return ray_error("io", "sync send on handle with .ipc.send.cb requests pending");
    }
    bool deferred = cd->defer != NULL;
#ifdef DEBUG
    if (g_defer_send_guard_off_for_test) deferred = false;
#endif
    if (deferred) {
        /* A deferred reply is outstanding on this handle: refused before
         * anything is written, from the hook that deferred as from any
         * later code.  Once the hook returns, reads are paused, and waiting
         * for a callback response would block the loop that resumes them.
         * Before that (still inside the deferring hook), this wait would
         * read the client's next pipelined request and dispatch it, so its
         * reply (or a second `.ipc.defer`) would come ahead of the
         * deferred one: replies must go out in request order. */
        if (owned) ray_release(msg);
        return ray_error("io", "sync send on handle with deferred reply");
    }
    if (deadline < 0 && ((sel->closing && sel->by_us) || poll->emptying)) {
        /* This side is closing the connection (.ipc.close, or the runtime
         * tearing down, which closes every connection of the poll, those
         * its close hooks reach before it does too): the peer is still
         * there, so a send without a time limit could wait forever for a
         * reply and hold the close up.  It is refused with nothing
         * written; one with a limit is sent and waits up to it (#3000). */
        if (owned) ray_release(msg);
        return ray_error("io", "connection closing");
    }

    /* Build the frame before anything is written: a message that cannot
     * be framed is refused with nothing on the wire and the connection
     * as it was, request number included. */
    ray_err_t ferr = RAY_OK;
    ray_poll_frame_t* frame = conn_frame_msg(msg, RAY_IPC_MSG_SYNC, extra_flags,
                                             conn_threshold(sel), &ferr);
    if (owned) ray_release(msg);
    if (!frame) return ray_error("io", "ipc send failed");

    /* A cancel byte still unconfirmed carries a number this request would
     * take again: if it arrived now it would cancel this request.  Neither
     * side can tell, so the connection is closed instead. */
    if (sel->xport && cd->cancel_unconfirmed &&
        (uint8_t)(cd->tx_sync_seq + 1) == cd->cancel_tag) {
        ray_poll_frame_release(frame);
        ray_poll_deregister(poll, sel->id);
        return ray_error("io", "ipc send refused: an earlier cancel was never "
                               "confirmed; connection closed");
    }

    /* From here the request goes out, so it takes the next number: the
     * server counts every SYNC frame it reads, and a cancel of this
     * request carries the same count. */
    cd->tx_sync_seq++;

    /* Drain any half-sent multicast frame queued to this fd before writing the
     * sync request, so its bytes can't interleave into the pending frame. */
    errno = 0;
    int64_t wrc = conn_tx_drain_blocking(poll, sel, deadline);
    if (wrc >= 0)
        wrc = conn_send_all(sel, frame->data, (size_t)frame->size, deadline);
    ray_poll_frame_release(frame);
    if (wrc < 0) {
        int e = errno;
        if (deadline >= 0 && e == ETIMEDOUT)
            return sync_expire(poll, sel->id, timeout_ms);
        /* Part of a frame may be on the wire, so the stream (and the
         * request count) can no longer be trusted: close it. */
        ray_poll_deregister(poll, sel->id);
        return ray_error("io", "ipc send failed; connection closed");
    }

    cd->sync_waiting = true;
    cd->sync_ready   = false;
    cd->sync_resp    = NULL;
    int64_t id = sel->id;
    const uint64_t serial = sel->serial;
    /* The request this thread evaluates was cancelled: its server is told
     * once, and the cancel stays the request's (it unwinds on the reply). */
    bool req_cancel_sent = false;

    for (;;) {
        /* Process anything already buffered/readable first, then block
         * for more.  The pump can deregister the selector (peer died) —
         * conn data is freed with it, so re-resolve every iteration.
         * ray_poll_still also guards against this id being reused by a NEW
         * connection opened inside a dispatched eval: that conn's state
         * must not be mistaken for ours. */
        int rc = conn_pump(poll, id);
        sel = ray_poll_still(poll, id, serial);
        if (!sel)
            return ray_error("io", "connection closed");
        /* All that has come is run first, however many turns it takes: what
         * is behind the reply before the send returns, and a reply behind
         * other messages is found before the deadline is looked at.  So
         * neither the reply, the deadline nor a cancel is looked at while
         * turns keep being cut at RAY_POLL_RX_TURN: a peer that keeps the
         * stream that full is not bounded by timeout_ms. */
        if (rc > 0) continue;
        if (cd->sync_ready) {
            ray_t* result = cd->sync_resp;
            cd->sync_resp    = NULL;
            cd->sync_ready   = false;
            cd->sync_waiting = false;
            if (!result)
                return ray_error("io", "ipc bad response");
            return result;
        }
        if (rc < 0) {
            /* Deregistered but selector still resolves?  Can't happen —
             * defensive: treat as closed. */
            return ray_error("io", "connection closed");
        }
        /* The deadline is checked after the pump, so a reply that is
         * already here when it expires is still delivered. */
        int wait_ms = SYNC_WAIT_SLICE_MS;
        if (deadline >= 0) {
            int64_t left = deadline - ray_time_now_ms();
            if (left <= 0) return sync_expire(poll, id, timeout_ms);
            if (left < wait_ms) wait_ms = (int)left;
        }
        /* A cancel must be honoured whenever it comes once the request has
         * started.  A signal wakes the wait below only while it blocks: one
         * that landed while the request was being sent or the pump ran set
         * the interrupt flag and woke nothing, so the flag is looked at
         * before each wait (and handled as a wake-up by a signal).  One
         * that lands between this look and the wait starting cannot wake
         * it either; the wait is cut into slices so the next look finds it
         * within SYNC_WAIT_SLICE_MS.  The cancels looked at are the
         * process cancel (a Ctrl-C), which this send consumes, and the
         * cancel of a request this thread is evaluating, which it passes on
         * without consuming; never another thread's request cancel (#1623).
         * A request of this thread past its --query-time deadline is passed
         * on the same way (#2505): no checkpoint runs while it waits here,
         * so the clock is read at each look; its server's cancel reply ends
         * the wait, and the request answers limit.  So is one whose own
         * client hung up with .ipc.hangup on: its socket is looked at
         * before each wait, and the request answers cancel. */
        bool req_cancel = !req_cancel_sent &&
                          (ray_request_cancelled() || ray_query_time_expired() ||
                           ray_hangup_check());
        int w = (ray_interrupt_pending() || req_cancel) ? -2
                                                       : conn_wait_readable(sel, wait_ms);
        if (w == -3) {
            /* The socket of an upgraded connection spoke: the peer is
             * gone.  Deregistering frees cd; nothing of it is touched. */
            ray_poll_deregister(poll, id);
            return ray_error("io", "connection closed");
        }
        if (w == -2) {
            /* Interrupted by a signal.  If it was a cancel request (Ctrl-C),
             * forward it to the server as TCP urgent data — the server is busy
             * in eval and not reading the normal stream, but OOB raises SIGURG
             * there and cancels the running query.  Then keep awaiting its
             * cancel reply.  Best-effort: a server without OOB-cancel support
             * ignores the byte and the query completes as before. */
            bool fwd = ray_take_interrupt();  /* consume: never resent, never cancels locally */
            if (!fwd && req_cancel) { fwd = true; req_cancel_sent = true; }
            if (fwd) {
                bool sent = send_cancel(sel);
                if (!sent) {
                    /* An earlier request's cancel is still unconfirmed, so
                     * this one cannot be named safely: close instead. */
                    ray_poll_deregister(poll, id);
                    return ray_error("cancel", "interrupted; connection closed");
                }
            }
            continue;
        }
        if (w < 0) {
            cd->sync_waiting = false;
            return ray_error("io", "ipc recv failed");
        }
    }
}

ray_t* ray_ipc_send(int64_t handle, ray_t* msg)
{
    return sync_send(handle, msg, 0, 0);
}

ray_t* ray_ipc_send_timeout(int64_t handle, ray_t* msg, int64_t timeout_ms)
{
    return sync_send(handle, msg, 0, timeout_ms);
}

size_t ray_ipc_handle_threshold(int64_t handle)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return RAY_IPC_COMPRESS_AUTO;
    return conn_threshold(sel);
}

/* Writes with no deadline: the drain and the write below wait for the peer
 * to take the bytes (deadline -1), as rayforce.h documents.  Only a
 * connection closing without by_us (anything but ray_ipc_close or poll
 * shutdown, local failures included) fails at once (deadline 0). */
ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg)
{
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) {
            ray_err_t code = ray_err_from_obj(msg);
            ray_error_free(msg);
            return code;
        }
        owned = true;
    }
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    /* In the close hook of a connection closed other than by ray_ipc_close or
     * poll shutdown (the peer went, its queue filled, or a local failure such
     * as sync_expire, a refused cancel or a failed write), nothing waits for
     * that peer to read:
     * what does not go out at once is an error, and nothing may follow a
     * message cut short. */
    bool now = sel && sel->closing && !sel->by_us;
    int64_t deadline = now ? 0 : -1;
    ray_err_t rc = (!sel || (now && sel->tx.buf) || conn_tx_drain_blocking(poll, sel, -1) < 0)
                   ? RAY_ERR_IO : RAY_OK;
    if (rc == RAY_OK && conn_write_msg(sel, msg, RAY_IPC_MSG_ASYNC, 0,
                                       conn_threshold(sel), deadline) < 0) {
        rc = RAY_ERR_IO;
        if (now && sel->tx_cut) ray_poll_deregister(poll, sel->id);   /* not for a message refused unwritten */
    }
    if (owned) ray_release(msg);
    return rc;
}

static void conn_tx_limits(ray_selector_t* sel, int64_t* bytes, int64_t* frames)
{
    *bytes  = (sel && sel->tx.limit_bytes  > 0) ? sel->tx.limit_bytes  : g_tx_limit_bytes;
    *frames = (sel && sel->tx.limit_frames > 0) ? sel->tx.limit_frames : g_tx_limit_frames;
}

/* Bytes still to be written across the queue, and the number of queued
 * frames: the totals the queue keeps as frames join and leave it. */
static int64_t conn_tx_pending(ray_selector_t* sel, int64_t* frames_out)
{
    if (frames_out) *frames_out = sel ? sel->tx.queued_frames : 0;
    return sel ? sel->tx.queued_bytes : 0;
}

/* The same with the requests sent with .ipc.send.cb that wait their turn on
 * the connection (one on the wire is in the queue, or written): they were
 * admitted, and go on the queue later.  What .ipc.txlimit bounds. */
static int64_t conn_tx_backlog(ray_selector_t* sel, int64_t* frames_out)
{
    int64_t pending = conn_tx_pending(sel, frames_out);
    const ray_ipc_conn_data_t* cd = (const ray_ipc_conn_data_t*)sel->data;
    if (!cd || !cd->cb_n) return pending;
    *frames_out += cd->cb_n - (cd->cb_sent ? 1 : 0);
    return pending + cd->cb_qbytes;
}

/* Whether `add` more bytes in one frame fit the configured backlog. */
static bool conn_tx_fits(ray_selector_t* sel, int64_t add)
{
    int64_t limit_bytes, limit_frames, frames = 0;
    conn_tx_limits(sel, &limit_bytes, &limit_frames);
    int64_t pending = conn_tx_backlog(sel, &frames);
    return pending <= limit_bytes - add && (limit_frames <= 0 || frames + 1 <= limit_frames);
}

static void conn_tx_link(ray_poll_t* poll, ray_selector_t* sel, ray_poll_buf_t* frame);

/* Admit `frame` to the queue if the configured backlog allows it. */
static int conn_tx_append(ray_poll_t* poll, ray_selector_t* sel, ray_poll_buf_t* frame)
{
    if (!sel || !frame || frame->offset > frame->size) return -1;
    if (!conn_tx_fits(sel, frame->size - frame->offset)) return -1;
    conn_tx_link(poll, sel, frame);
    return 0;
}

/* Put `frame` at the end of the queue, past the configured backlog if need
 * be: for a frame admitted earlier (.ipc.send.cb), or a reply. */
static void conn_tx_link(ray_poll_t* poll, ray_selector_t* sel, ray_poll_buf_t* frame)
{
    int64_t add = frame->size - frame->offset;
    int64_t frames = 0;
    int64_t pending = conn_tx_pending(sel, &frames);
    frame->next = NULL;
    if (sel->tx.buf) sel->tx.tail->next = frame;
    else             sel->tx.buf = frame;
    sel->tx.tail = frame;
    sel->tx.queued_frames = frames + 1;

    int64_t now = pending + add;
    sel->tx.queued_bytes = now;
    if (now > sel->tx.hwm_bytes) sel->tx.hwm_bytes = now;
    if (poll && now > poll->tx_hwm_bytes) poll->tx_hwm_bytes = now;
}

/* Write what the stream takes of `frame` now: 0 all of it, 1 some is left
 * (the stream is full, or the frame's deadline, tx.timed_until, has passed
 * between two short writes: the rest stays for its owner to end), -1 the
 * write failed. */
static int conn_try_send_frame(ray_selector_t* sel, ray_poll_buf_t* frame)
{
    while (frame->offset < frame->size) {
        if (ray_poll_tx_expired(sel, frame)) return 1;
        int64_t nw = ray_poll_sel_send(sel,
            frame->data + frame->offset,
            frame->size - frame->offset);
        if (nw < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
            return -1;
        }
        if (nw == 0) return -1;
        frame->offset += nw;
    }
    return 0;
}

ray_err_t ray_ipc_frame_async(ray_t* msg, ray_poll_frame_t** out)
{
    return ray_ipc_frame_async_at(msg, (size_t)RAY_IPC_COMPRESS_THRESHOLD, out);
}

ray_err_t ray_ipc_frame_async_at(ray_t* msg, size_t compress_threshold,
                                 ray_poll_frame_t** out)
{
    if (!out) return RAY_ERR_TYPE;
    *out = NULL;
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg);
        if (RAY_IS_ERR(msg)) {
            ray_err_t code = ray_err_from_obj(msg);
            ray_error_free(msg);
            return code;
        }
        owned = true;
    }
    ray_err_t err = RAY_OK;
    /* A frame is shared by every subscriber that wants this threshold
     * (#487), so the policy belongs to the framing, not to the peer: the
     * caller groups its subscribers by threshold and asks for one framing
     * per distinct value (#551). */
    ray_poll_frame_t* frame = conn_frame_msg(msg, RAY_IPC_MSG_ASYNC, 0,
                                             compress_threshold, &err);
    if (owned) ray_release(msg);
    if (!frame) return err == RAY_OK ? RAY_ERR_IO : err;
    *out = frame;
    return RAY_OK;
}

/* A publication behind a standing queue first lets the queue take the
 * room its peer has made since it formed.  Only the loop's wait and a
 * reply's drain wrote it otherwise, so a request that kept publishing left
 * it standing until it ended, while the subscriber sat idle on an empty
 * ring or socket.
 *
 * A transport tells its room by a read of shared memory, so every
 * publication tries it.  A socket tells it only by a send, so a try that
 * moves nothing doubles the number of publications that pass before the
 * next, up to RAY_IPC_TX_RETRY_MAX, and one that moves something makes
 * the next publication try again: a peer that does not read costs a send
 * per RAY_IPC_TX_RETRY_MAX publications, and one that reads again is
 * written within that many.  -1 when the write failed. */
#define RAY_IPC_TX_RETRY_MAX 64

static int conn_tx_retry(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->xport && sel->tx.retry_skip > 0) {
        sel->tx.retry_skip--;
        return 0;
    }
    ray_poll_buf_t* head = sel->tx.buf;
    int64_t at = head->offset;
    if (ray_poll_tx_flush(poll, sel) < 0) return -1;
    /* the head is still queued, and so still allocated, when it is the head */
    if (sel->tx.buf != head || head->offset != at)
        sel->tx.retry_gap = 0;
    else if (sel->tx.retry_gap < RAY_IPC_TX_RETRY_MAX)
        sel->tx.retry_gap = sel->tx.retry_gap ? (uint16_t)(sel->tx.retry_gap * 2) : 1;
    sel->tx.retry_skip = sel->tx.retry_gap;
    return 0;
}

ray_err_t ray_ipc_try_send_frame(int64_t handle, ray_poll_frame_t* frame)
{
    if (!frame) return RAY_ERR_TYPE;
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel || sel->tx_cut) return RAY_ERR_IO;

    /* The queue node holds its own reference; the caller keeps its own. */
    ray_poll_buf_t* node = ray_poll_buf_from_frame(frame);
    if (!node) return RAY_ERR_OOM;

    if (sel->tx.buf && conn_tx_retry(poll, sel) < 0) {
        ray_poll_buf_free(node);
        return RAY_ERR_IO;
    }

    int rc = 0;
    if (sel->tx.buf) {
        rc = 1;                         /* keep ordering behind queued bytes */
    } else {
        rc = conn_try_send_frame(sel, node);
    }

    if (rc == 0) {
        ray_poll_buf_free(node);
    } else if (rc > 0) {
        if (!sel->tx.buf)               /* a new queue starts trying at once */
            sel->tx.retry_gap = sel->tx.retry_skip = 0;
        if (conn_tx_append(poll, sel, node) < 0) {
            if (node->offset > 0) sel->tx_cut = true;
            ray_poll_buf_free(node);
            return RAY_ERR_IO;
        }
        ray_poll_tx_request(poll, sel);
    } else {
        ray_poll_buf_free(node);
    }
    return rc >= 0 ? RAY_OK : RAY_ERR_IO;
}

void ray_ipc_tx_limit_get(int64_t* bytes, int64_t* frames)
{
    if (bytes)  *bytes  = g_tx_limit_bytes;
    if (frames) *frames = g_tx_limit_frames;
}

ray_err_t ray_ipc_tx_limit_set(int64_t bytes, int64_t frames)
{
    if (bytes < RAY_IPC_TX_MIN_BYTES || frames < 0) return RAY_ERR_DOMAIN;
    g_tx_limit_bytes  = bytes;
    g_tx_limit_frames = frames;
    return RAY_OK;
}

ray_err_t ray_ipc_tx_limit_set_handle(int64_t handle, int64_t bytes, int64_t frames)
{
    if (bytes < RAY_IPC_TX_MIN_BYTES || frames < 0) return RAY_ERR_DOMAIN;
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return RAY_ERR_IO;
    sel->tx.limit_bytes  = bytes;
    sel->tx.limit_frames = frames;
    return RAY_OK;
}

ray_err_t ray_ipc_tx_info(int64_t handle, ray_ipc_tx_info_t* out)
{
    if (!out) return RAY_ERR_TYPE;
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return RAY_ERR_IO;
    conn_tx_limits(sel, &out->limit_bytes, &out->limit_frames);
    out->queued_bytes = conn_tx_pending(sel, &out->queued_frames);
    out->hwm_bytes    = sel->tx.hwm_bytes;
    out->inbound      = sel->data &&
                        ((ray_ipc_conn_data_t*)sel->data)->listener_id >= 0;
    out->transport    = sel->xport ? sel->xport->kind : RAY_XPORT_TCP;
    out->opened_ns    = ((ray_ipc_conn_data_t*)sel->data)->opened_ns;
    return RAY_OK;
}

int64_t ray_ipc_handle_bound(void)
{
    ray_poll_t* poll = ray_ipc_active_poll();
    return poll ? (int64_t)poll->n_sels : 0;
}

int64_t ray_ipc_tx_hwm_bytes(ray_poll_t* poll)
{
    return poll ? poll->tx_hwm_bytes : 0;
}

ray_err_t ray_ipc_try_send_async(int64_t handle, ray_t* msg)
{
    ray_poll_frame_t* frame = NULL;
    ray_err_t err = ray_ipc_frame_async(msg, &frame);
    if (err != RAY_OK) return err;
    err = ray_ipc_try_send_frame(handle, frame);
    ray_poll_frame_release(frame);
    return err;
}

/* Verbose-eval sync send: sets RAY_IPC_FLAG_VERBOSE on the outbound
 * header so the peer captures whatever the eval writes to
 * stdout/stderr and returns a 2-element list [captured_str, result]
 * instead of bare result.  Same wire path as ray_ipc_send otherwise. */
ray_t* ray_ipc_send_verbose(int64_t handle, ray_t* msg)
{
    return sync_send(handle, msg, RAY_IPC_FLAG_VERBOSE, 0);
}

/* ===== Outbound requests with a callback (.ipc.send.cb, #3167) =====
 *
 * `(.ipc.send.cb h msg fn [timeout-ms])` sends a sync request (an ordinary
 * SYNC frame) and returns at once; the reply is handed to `fn` later, from
 * the poll loop, which goes on serving every other connection and timer
 * meanwhile.  Requests to several connections are in flight together: a
 * gateway's upstreams then work concurrently, on one thread, with no
 * evaluation in parallel.
 *
 * Nothing changes on the wire.  A reply carries no request id, and a peer
 * need not answer two requests in the order they came (a Rayforce server
 * evaluating one that sends back to this side serves the next one from
 * inside that send).  So one connection has at most one of these requests
 * on the wire: the rest wait in its queue, oldest first, frames built, and
 * the next is written when the reply to the one before it has been read.
 * A RESP frame no blocking send waits for is the reply to that one.
 *
 * Each accepted request ends exactly once, by the first of:
 *   - its reply: it is taken off the queue, then `fn` gets the value (an
 *     error reply as the {code msg} dict `try` gives, with `remote`), then
 *     the next request is written;
 *   - a deadline passing (its own, or another request's on the connection),
 *     counted from the call, the wait in the queue included (one that passes
 *     there is never written): the connection
 *     is closed, as a blocking send's timeout closes it, since a late reply
 *     would be taken for the next request's;
 *   - the connection closing, for any reason (the peer, `.ipc.close`,
 *     a write that failed, a callback closing it): every request still
 *     queued is taken off first, then each `fn` gets an `io` error, before
 *     `.ipc.on.close` runs.  In the second pass of a poll's shutdown, where
 *     no hook runs any more, they are dropped without a call.
 * A refused call writes nothing and calls nothing.
 *
 * `cb_owed` counts the replies the connection owes these requests: the
 * queued ones, and after a close the one that was on the wire, whose reply
 * no other request may take (a blocking send from `.ipc.on.close` is
 * refused).  A connection that never had one pays one test of it per RESP
 * frame no sync send waits for, and one per blocking send.
 *
 * The deadlines share one internal timer per poll (one `.time.timer.del`
 * cannot delete), armed for the earliest one and re-armed when it fires; it
 * walks only that poll's connections that have requests queued (cb_conns). */

typedef struct ipc_cb_req {
    ray_t*             fn;           /* the callback, retained */
    ray_poll_buf_t*    node;         /* its frame, until written */
    int64_t            deadline_ms;  /* monotonic ms, -1: none */
    int64_t            timeout_ms;
    struct ipc_cb_req* next;
} ipc_cb_req_t;

enum { CB_WHY_CLOSED = 0, CB_WHY_TIMEOUT = 1, CB_WHY_NO_TIMER = 2 };

/* The connections of `poll` with requests queued (poll->cb_conns). */
static ray_ipc_conn_data_t* cb_conns(const ray_poll_t* poll)
{
    return (ray_ipc_conn_data_t*)poll->cb_conns;
}

static void cb_list_join(ray_poll_t* poll, ray_selector_t* sel, ray_ipc_conn_data_t* cd)
{
    cd->cb_poll   = poll;
    cd->cb_id     = sel->id;
    cd->cb_serial = sel->serial;
    cd->cb_prev   = NULL;
    cd->cb_next   = cb_conns(poll);
    if (cd->cb_next) cd->cb_next->cb_prev = cd;
    poll->cb_conns = cd;
}

static void cb_list_leave(ray_ipc_conn_data_t* cd)
{
    ray_poll_t* poll = cd->cb_poll;
    if (cd->cb_prev) cd->cb_prev->cb_next = cd->cb_next;
    else if (poll && poll->cb_conns == cd) poll->cb_conns = cd->cb_next;
    if (cd->cb_next) cd->cb_next->cb_prev = cd->cb_prev;
    cd->cb_prev = cd->cb_next = NULL;
}

static void cb_req_free(ipc_cb_req_t* r)
{
    ray_release(r->fn);
    ray_poll_buf_free(r->node);
    ray_free_raw(r);
}

/* The poll's deadline timer goes: no request with a deadline is left. */
static void cb_timer_drop(ray_poll_t* poll)
{
    if (poll->cb_timer && poll->timers)
        ray_timers_del((ray_timers_t*)poll->timers, poll->cb_timer - 1);
    poll->cb_timer = 0;
}

/* `r` leaves (dir -1) or joins (+1) the poll's counts. */
static void cb_count(ray_poll_t* poll, const ipc_cb_req_t* r, int dir)
{
    poll->cb_pending += dir;
    if (r->deadline_ms >= 0) poll->cb_timed += dir;
    if (poll->cb_timed <= 0) {
        poll->cb_timed = 0;
        cb_timer_drop(poll);
    }
}

static ray_t* cb_expire_fn(ray_t* now_arg);

/* The poll's timer fires by `at`: armed for it, unless it fires earlier
 * already.  False when it could not be (out of memory). */
static bool cb_timer_arm(ray_poll_t* poll, int64_t at)
{
    if (poll->cb_timer && poll->cb_timer_at <= at) return true;
    if (!poll->timers) poll->timers = ray_timers_create(16);
    if (!poll->timers) return false;
    ray_t* fn = ray_fn_core_unary(".ipc.send.cb", RAY_FN_NONE, cb_expire_fn);
    if (!fn || RAY_IS_ERR(fn)) return false;
    int64_t ms = at - ray_time_now_ms();
    /* the poll as its ctx: the callback ends what is this poll's alone */
    int64_t id = ray_timers_add_internal((ray_timers_t*)poll->timers, ms > 0 ? ms : 0, 1, fn, poll);
    ray_release(fn);
    if (id < 0) return false;
    cb_timer_drop(poll);
    poll->cb_timer    = id + 1;
    poll->cb_timer_at = at;
    return true;
}

/* What a callback run inside a request (one that closed the connection) must
 * not see of it, nor end: its cancel, hang-up watch, --query-time deadline
 * and --query-mem count, and its being journaled.  All come back as they
 * were: a cancel pending is still pending, the deadline ran on meanwhile,
 * and what the callback allocated is not the request's. */
typedef struct {
    ipc_req_ctx_t         req;
    ray_query_time_save_t time;
    ray_query_mem_save_t  mem;
    bool                  journaled;
} cb_outer_t;

static void cb_outer_leave(cb_outer_t* o)
{
    ray_query_mem_suspend(&o->mem);
    ipc_request_enter(&o->req, -1, CANCEL_NONE, -1);
    ray_query_time_begin(&o->time, false);
    o->journaled = ray_ipc_set_auto_journal_eval(false);
}

static void cb_outer_return(cb_outer_t* o)
{
    ray_ipc_set_auto_journal_eval(o->journaled);
    (void)ray_query_time_end(&o->time, NULL);
    (void)ipc_request_leave(&o->req);
    if (o->req.csave.process) ray_request_interrupt();
    ray_query_mem_resume(&o->mem);
}

/* Run `fn` on `res` (borrowed: the reply, or an error) for a request of the
 * connection `handle` of `poll`.  Outside any request, as a timer callback:
 * unrestricted (only unrestricted code can send one), no query log row, no
 * limit, no request's arrival or deferral in view; `.ipc.handle` names the
 * connection.  An error it raises is logged and dropped. */
static void cb_call(ray_poll_t* poll, int64_t handle, ray_t* fn, ray_t* res)
{
    hook_vm_t hv;
    if (!hook_vm_bind(&hv)) return;
    const bool inside = ray_eval_depth() > 0 || g_req_ctx;
    cb_outer_t outer;
    if (inside) cb_outer_leave(&outer);
    ray_t* arg = !res ? RAY_NULL_OBJ : RAY_IS_ERR(res) ? ray_error_value(res) : res;
    int64_t prev_arrived = g_req_arrived_ns, prev_started = g_req_started_ns;
    g_req_arrived_ns = g_req_started_ns = 0;
    ipc_defer_slot_t* prev_slot = g_defer_slot;
    g_defer_slot = NULL;
    ray_t* saved_raise = __VM->raise_val;
    __VM->raise_val = NULL;
    ray_restrict_save_t rs;
    ray_eval_restrict_enter(false, &rs);
    ipc_ctx_t prev = ipc_ctx_enter(handle, poll);
    ray_t* r = call_fn1(fn, arg);
    ipc_ctx_restore(prev);
    ray_eval_restrict_leave(&rs);
    if (r && RAY_IS_ERR(r)) {
        const char* code = ray_err_code(r);
        fprintf(stderr, "ipc: .ipc.send.cb callback raised an error (handle=%lld, code=%s)\n",
                (long long)handle, code ? code : "error");
    }
    ipc_drop(r);
    ray_raise_clear();
    __VM->raise_val = saved_raise;
    g_defer_slot = prev_slot;
    g_req_arrived_ns = prev_arrived;
    g_req_started_ns = prev_started;
    if (arg != res && arg != RAY_NULL_OBJ) ray_release(arg);
    if (inside) cb_outer_return(&outer);
    hook_vm_unbind(&hv);
}

/* Whether the transmit queue of `sel` is past its backlog (.ipc.txlimit),
 * the requests waiting their turn counted, as when they were admitted: they
 * go on the queue later (cb_advance).  Never with the queue empty: nothing
 * would drain to end it (a limit lowered under what waits already). */
static bool reply_over(ray_selector_t* sel)
{
    if (!sel->tx.buf) return false;
    int64_t limit_bytes, limit_frames, frames = 0;
    conn_tx_limits(sel, &limit_bytes, &limit_frames);
    int64_t pending = conn_tx_backlog(sel, &frames);
    return pending > limit_bytes || (limit_frames > 0 && frames > limit_frames);
}

/* Some of the queue of `sel`, whose reads were held for its backlog, was
 * written, by the loop or by a write that drains it first: once it is back
 * within the limit, reads resume (unless a deferred reply keeps them
 * paused: that resumes them when sent). */
static void reply_room(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (!cd || !cd->rx_held) {
        sel->tx_room_fn = NULL;
        return;
    }
    if (reply_over(sel)) return;
    cd->rx_held = false;
    sel->tx_room_fn = NULL;
    if (!cd->defer) ray_poll_rx_pause(poll, sel, false);
}

#ifdef DEBUG
/* Test seam (ipc.h): the next reply_queue finds its reply unbuildable (1)
 * or gets no queue node for it (2). */
static int g_reply_fault;
void ray_ipc_reply_fault_for_test(int fault) { g_reply_fault = fault; }
#endif

/* Write the reply `result` on `sel` without waiting for the peer (a
 * connection used for .ipc.send.cb): what the stream takes now, unless bytes
 * are queued already, the rest queued for the loop to write as the peer
 * reads.  `taken`: a cancel byte was taken while it ran, which the reply
 * confirms.  Never waits on the peer: 0, or -1 when the reply cannot go out
 * — it could not be framed or queued, or the stream failed or was cut
 * already — and the caller closes the connection, which ends its requests
 * with `io` (a blocking fallback would hold the loop on a peer that does not
 * read, and a reply left out would pair the peer's next one with it).
 *
 * The reply is queued even past the backlog limit (.ipc.txlimit): it is
 * owed, and dropping it would break the stream.  But a peer that sends
 * requests without reading their replies would then grow the queue without
 * bound, so while the queue is past the limit the connection's reads are
 * paused: no further request is read from it until the peer has read the
 * queue back under the limit (reply_room).  So the queue, with the requests
 * waiting their turn, never exceeds the limit by more than one reply.  The
 * other connections are served all the while; a request sent with a
 * callback on this one is bounded by its deadline. */
static int reply_queue(ray_poll_t* poll, ray_selector_t* sel, ray_t* result, int taken)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (sel->tx_cut) return -1;   /* the stream is lost: nothing more goes on it */
    uint8_t ack = 0;
    if (sel->xport && (taken || cd->cancel_ack_owed)) {
        ack = RAY_IPC_FLAG_CANCEL_SEEN;
        cd->cancel_ack_owed = false;
    }
    ipc_resp_t r = response_for(sel, result, cd->compress_threshold);
#ifdef DEBUG
    int fault = g_reply_fault;
    g_reply_fault = 0;
    if (fault == 1 && r.buf) { ray_free_raw(r.buf); r.buf = NULL; }
#endif
    if (!r.buf) return -1;
    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = (uint8_t)(r.flags | ack),
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = RAY_IPC_MSG_RESP,
        .size    = (int64_t)r.len,
    };
    ray_poll_buf_t* node = ray_poll_buf_new((int64_t)(sizeof hdr + r.len));
#ifdef DEBUG
    if (fault == 2 && node) { ray_poll_buf_free(node); node = NULL; }
#endif
    if (!node) {
        ray_free_raw(r.buf);
        return -1;
    }
    memcpy(node->data, &hdr, sizeof hdr);
    memcpy(node->data + sizeof hdr, r.buf, r.len);
    ray_free_raw(r.buf);
    if (!sel->tx.buf) {
        int rc = conn_try_send_frame(sel, node);
        if (rc < 0) {                    /* as a write that fails in conn_send_all */
            if (!sel->xport && (errno == EPIPE || errno == ECONNRESET)) sel->peer_gone = true;
            sel->tx_cut = true;
        }
        if (rc <= 0) {
            ray_poll_buf_free(node);
            return rc;
        }
        sel->tx.retry_gap = sel->tx.retry_skip = 0;
    }
    conn_tx_link(poll, sel, node);
    ray_poll_tx_request(poll, sel);
    if (!cd->rx_held && reply_over(sel)) {
        cd->rx_held = true;
        sel->tx_room_fn = reply_room;
        ray_poll_rx_pause(poll, sel, true);
    }
    return 0;
}

/* Write the oldest queued request of `sel`, if none is on the wire: what the
 * stream takes now, the rest queued for the loop to write as the peer reads
 * (never waited for here).  One whose deadline has passed is not written: it
 * stays queued, with those behind it, until the deadline timer, due too,
 * ends it; and what is queued of one is written until its deadline only
 * (tx.timed).  0, or -1 when the connection must close: a
 * write failed, or the request would take the number of a cancel byte never
 * confirmed (as a blocking send is refused then). */
static int cb_advance(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd->cb_sent || !cd->cb_head) return 0;
    if (sel->tx_cut) return -1;
    if (sel->xport && cd->cancel_unconfirmed &&
        (uint8_t)(cd->tx_sync_seq + 1) == cd->cancel_tag)
        return -1;
    ipc_cb_req_t* r = cd->cb_head;
    if (r->deadline_ms >= 0 && r->deadline_ms <= ray_time_now_ms()) return 0;
    /* What is queued before it goes first; then its deadline is looked at
     * again, as writing that may have taken the time it had. */
    if (sel->tx.buf && conn_tx_retry(poll, sel) < 0) return -1;
    if (r->deadline_ms >= 0 && r->deadline_ms <= ray_time_now_ms()) return 0;
    ray_poll_buf_t* node = r->node;
    if (r->deadline_ms >= 0) {
        sel->tx.timed = node;
        sel->tx.timed_until = r->deadline_ms;
    }
    r->node = NULL;
    cd->cb_qbytes -= node->size;
    cd->cb_sent = true;
    cd->tx_sync_seq++;
    int rc = sel->tx.buf ? 1 : conn_try_send_frame(sel, node);
    if (rc <= 0) {
        if (sel->tx.timed == node) sel->tx.timed = NULL;
        ray_poll_buf_free(node);
        return rc;
    }
    if (!sel->tx.buf) sel->tx.retry_gap = sel->tx.retry_skip = 0;
    /* past the backlog limit only by what was admitted with it */
    conn_tx_link(poll, sel, node);
    ray_poll_tx_request(poll, sel);
    return 0;
}

/* A RESP frame no sync send waits for, on a connection that owes replies
 * to requests sent with a callback.  With one on the wire it is its reply:
 * taken off the queue, then its callback runs (which may send again, close
 * the connection, or run the loop), then the next request is written.  Else
 * it is the late reply of one that ended with the connection: dropped. */
static void cb_complete(ray_poll_t* poll, ray_selector_t* sel, ray_ipc_conn_data_t* cd, ray_t* obj)
{
    cd->cb_owed--;
    if (!cd->cb_sent) return;   /* the late one: cb_owed > cb_n */
    const int64_t id = sel->id;
    const uint64_t serial = sel->serial;
    ipc_cb_req_t* r = cd->cb_head;
    cd->cb_sent = false;
    cd->cb_head = r->next;
    if (!cd->cb_head) cd->cb_tail = NULL;
    cd->cb_n--;
    if (r->deadline_ms >= 0) cd->cb_timed--;
    if (!cd->cb_head) cb_list_leave(cd);
    cb_count(poll, r, -1);
    sel->tx.timed = NULL;   /* answered before all of it was written: the rest goes out */
    cb_call(poll, id, r->fn, obj);
    cb_req_free(r);
    ray_selector_t* cur = ray_poll_still(poll, id, serial);
    if (cur && !cur->closing && cb_advance(poll, cur) < 0)
        ray_poll_deregister(poll, id);
}

/* The connection closes: every request still queued is taken off, then
 * each callback gets an `io` error, once.  None is called in the second
 * pass of a poll's shutdown (hooks_off), as no close hook is.  The reply of
 * the one on the wire stays owed: nothing else on the connection takes it. */
static void cb_fail_conn(ray_poll_t* poll, int64_t id, ray_ipc_conn_data_t* cd)
{
    ipc_cb_req_t* r = cd->cb_head;
    if (!r) return;
    uint8_t why = cd->cb_why;
    cd->cb_owed = cd->cb_sent ? 1 : 0;
    cd->cb_head = cd->cb_tail = NULL;
    cd->cb_n = cd->cb_timed = cd->cb_qbytes = 0;
    cd->cb_sent = false;
    cb_list_leave(cd);
    for (ipc_cb_req_t* q = r; q; q = q->next) cb_count(poll, q, -1);
    int64_t now = ray_time_now_ms();
    while (r) {
        ipc_cb_req_t* next = r->next;
        if (!poll->hooks_off) {
            ray_t* err;
            if (why == CB_WHY_TIMEOUT && r->deadline_ms >= 0 && r->deadline_ms <= now)
                err = ray_error("io", "ipc send timed out after %lld ms; connection closed",
                                (long long)r->timeout_ms);
            else if (why == CB_WHY_TIMEOUT)
                err = ray_error("io", "connection closed: another request on it timed out");
            else if (why == CB_WHY_NO_TIMER)
                err = ray_error("io", "connection closed: its deadline timer could not be armed");
            else
                err = ray_error("io", "connection closed");
            cb_call(poll, id, r->fn, err);
            ray_error_free(err);
        }
        cb_req_free(r);
        r = next;
    }
}

/* The earliest deadline of a request queued on `cd`, -1 for none.  Whether
 * one has passed is whether it is <= now. */
static int64_t cb_earliest(const ray_ipc_conn_data_t* cd)
{
    int64_t at = -1;
    if (cd->cb_timed <= 0) return -1;
    for (const ipc_cb_req_t* r = cd->cb_head; r; r = r->next)
        if (r->deadline_ms >= 0 && (at < 0 || r->deadline_ms < at)) at = r->deadline_ms;
    return at;
}

/* Whether the timer firing on `poll`'s heap is its deadline timer. */
static bool cb_timer_firing(ray_poll_t* poll)
{
    ray_timers_t* t = (ray_timers_t*)poll->timers;
    return t && t->firing && poll->cb_timer && t->firing->timer->id == poll->cb_timer - 1;
}

/* Close the connection of `cd` for `why`, which fails all its requests and
 * takes it off the list.  One being closed already further up the stack
 * leaves the list now: its close fails them. */
static void cb_close(ray_ipc_conn_data_t* cd, uint8_t why)
{
    ray_poll_t* poll = cd->cb_poll;
    ray_selector_t* sel = ray_poll_still(poll, cd->cb_id, cd->cb_serial);
    if (!sel || sel->closing) {
        cb_list_leave(cd);
        return;
    }
    cd->cb_why = why;
    if (cd->cb_sent) (void)send_cancel(sel);   /* best effort: closing either way */
    ray_poll_deregister(poll, sel->id);
}

/* Whether `cd`'s connection, with a reply to look for, has had all of its
 * turn in this pass of the loop and more input is waiting (RAY_POLL_RX_TURN
 * phases, rx_used: the loop's ordinary dispatch and the timer's own read
 * share the turn, a partial one of either counted), so it is not read again
 * before the next pass.  What an earlier pass used counts for nothing: the
 * loop reads what is left when it is reported again, and if it is not, the
 * timer reads it.  A paused connection is not read anyway. */
static bool cb_turn_spent(ray_ipc_conn_data_t* cd)
{
    ray_selector_t* sel = ray_poll_still(cd->cb_poll, cd->cb_id, cd->cb_serial);
    return sel && cd->cb_sent && sel->rx_cut && sel->rx_round == cd->cb_poll->round &&
           sel->rx_used >= RAY_POLL_RX_TURN && !sel->rx_paused;
}

/* The deadline timer of `poll` (its ctx) fired.  Only that poll's
 * connections are looked at, pumped, closed or re-armed for: another poll
 * on this thread is served, its deadlines too, when its own loop runs.  A
 * connection with a request past its deadline is read first: the loop may
 * have been held (a long hook or timer) with the reply already here, and
 * that is delivered, as a blocking send's is (the next request, past its
 * own deadline by then, is not written: cb_advance).  If the read finds the
 * input at its end and one is still past its deadline, the connection is
 * closed (best-effort cancel first, as a blocking send's timeout does),
 * which fails all its requests; the list is walked again after each, as the
 * callbacks may change it.  A connection whose turn was cut with its
 * request on the wire (RAY_POLL_RX_TURN: more is waiting, the reply may be
 * behind it) is not read and decides nothing, whichever read cut it: the
 * loop's own in this call (one turn per connection in a call with a
 * timeout, rayforce.h, the timer's reads counted in it) or this timer's,
 * which reads only what the loop's left of the turn in this pass
 * (ray_poll_serve_rx_left), however much arrived in between.
 * The timer is armed again 1 ms ahead, and the loop serves the other
 * connections and timers, and this one's next turns, in between, so a
 * reply behind any number of messages is delivered, and a peer that keeps
 * the input full holds no one else up.  (As for a blocking send, such a
 * peer is then not bounded by the deadline.)  With no request on the wire
 * there is no reply to look for, and the connection is closed.  Only
 * deadlines passed when the timer fired count, so callbacks that send
 * again cannot keep it here.  Then the timer is armed again for the
 * earliest deadline left; a connection whose deadline cannot be armed (out
 * of memory) is closed, rather than left unbounded. */
static ray_t* cb_expire_fn(ray_t* now_arg)
{
    (void)now_arg;
    ray_poll_t* poll = (ray_poll_t*)ray_timers_firing_ctx();
    if (!poll) return NULL;
    if (cb_timer_firing(poll)) poll->cb_timer = 0;   /* one-shot: gone once it returns */
    int64_t now = ray_time_now_ms();
    for (;;) {
        ray_ipc_conn_data_t* cd = cb_conns(poll);
        for (; cd; cd = cd->cb_next) {
            int64_t at = cb_earliest(cd);
            if (at >= 0 && at <= now && !cb_turn_spent(cd)) break;
        }
        if (!cd) break;
        const int64_t id = cd->cb_id;
        const uint64_t serial = cd->cb_serial;
        /* none on the wire: no reply to read; else what is left of its turn */
        int rc = cd->cb_sent ? ray_poll_serve_rx_left(poll, id) : 0;
        ray_selector_t* sel = ray_poll_still(poll, id, serial);
        if (!sel) continue;                   /* closed: its requests have ended */
        if (sel->closing) {                   /* closing further up: that fails them */
            cb_list_leave(cd);
            continue;
        }
        int64_t at = cb_earliest(cd);
        if (at < 0 || at > now) continue;     /* answered */
        if (rc > 0 && cb_turn_spent(cd))      /* more to read, the reply maybe: yield, look again */
            continue;
        cb_close(cd, CB_WHY_TIMEOUT);
    }
    for (;;) {
        ray_ipc_conn_data_t* cd = cb_conns(poll);
        for (; cd; cd = cd->cb_next) {
            int64_t at = cb_earliest(cd);
            if (at >= 0 && at <= now)       /* still listed past it: its turn was spent */
                at = ray_time_now_ms() + 1;
            if (at >= 0 && !cb_timer_arm(poll, at)) break;
        }
        if (!cd) break;
        fprintf(stderr, "ipc: .ipc.send.cb: cannot arm the deadline timer (out of memory); "
                        "closing handle %lld\n", (long long)cd->cb_id);
        cb_close(cd, CB_WHY_NO_TIMER);
    }
    return NULL;
}

/* The monotonic deadline `timeout_ms` from now, -1 for none (<= 0, or so
 * far the clock never reaches it: no overflow). */
static int64_t cb_deadline(int64_t timeout_ms)
{
    if (timeout_ms <= 0) return -1;
    int64_t now = ray_time_now_ms();
    if (timeout_ms > INT64_MAX / 2 - now) return -1;
    return now + timeout_ms;
}

ray_t* ray_ipc_send_cb(int64_t handle, ray_t* msg, ray_t* fn, int64_t timeout_ms)
{
    if (!fn || RAY_IS_ERR(fn))
        return ray_error("type", ".ipc.send.cb: the callback must be a function");
    /* The timeout counts from the call: framing the message is in it. */
    const int64_t deadline_ms = cb_deadline(timeout_ms);
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return ray_error("io", "connection closed");
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    /* Refused with nothing written or queued, and no callback: */
    if (sel->closing || poll->emptying)
        return ray_error("io", ".ipc.send.cb: connection closing");
    if (cd->sync_waiting)
        /* a blocking send waits on this connection further down the stack:
         * the next reply is its, and a request queued now would take the
         * one after for its own */
        return ray_error("io", ".ipc.send.cb: a sync send is waiting on this connection");
    if (cd->negotiating)
        return ray_error("io", ".ipc.send.cb: .ipc.open is still negotiating this connection");
    if (cd->defer)
        /* reads pause with a deferred reply outstanding: no reply would
         * be read until it is sent */
        return ray_error("io", ".ipc.send.cb: the connection has a deferred reply outstanding");
    if (sel->tx_cut)
        return ray_error("io", ".ipc.send.cb: a frame was cut short on this connection");
    if (cd->cb_n >= RAY_IPC_SEND_CB_MAX)
        return ray_error("limit", ".ipc.send.cb: %lld requests already wait on this connection",
                         (long long)cd->cb_n);

    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg);   /* consumes the retain */
        if (!msg || RAY_IS_ERR(msg)) return msg ? msg : ray_error("type", "message not serializable");
        owned = true;
    }
    ray_err_t ferr = RAY_OK;
    ray_serde_fail_clear();
    ray_poll_frame_t* frame = conn_frame_msg(msg, RAY_IPC_MSG_SYNC, 0, conn_threshold(sel), &ferr);
    if (owned) ray_release(msg);
    if (!frame) {
        ray_t* e = ferr == RAY_ERR_OOM ? NULL : ray_serde_fail_error();   /* the serializer's own refusal */
        if (e) return e;
        if (ferr == RAY_ERR_TYPE) return ray_error("type", "message not serializable");
        return ray_error(ferr == RAY_ERR_OOM ? "oom" : "io", "ipc send failed");
    }
    ray_poll_buf_t* node = ray_poll_buf_from_frame(frame);
    ray_poll_frame_release(frame);
    ipc_cb_req_t* r = node ? (ipc_cb_req_t*)ray_alloc_raw(sizeof(*r)) : NULL;
    if (!r) {
        ray_poll_buf_free(node);
        return ray_error("oom", NULL);
    }
    r->fn          = fn;
    r->node        = node;
    r->timeout_ms  = timeout_ms > 0 ? timeout_ms : 0;
    r->deadline_ms = deadline_ms;
    r->next        = NULL;

    /* Backpressure: the frame must fit the connection's transmit backlog
     * (.ipc.txlimit) whole, the frames of requests queued behind the one on
     * the wire counted in it, or nothing of it is written or queued. */
    if (!conn_tx_fits(sel, node->size)) {
        ray_poll_buf_free(node);
        ray_free_raw(r);
        return ray_error("io", ".ipc.send.cb: the connection's transmit backlog is full (.ipc.txlimit)");
    }
    /* As for a blocking send: a cancel byte still unconfirmed carries the
     * number this request would take, so the connection is closed.  (One
     * written later is checked then: cb_advance.) */
    if (!cd->cb_head && sel->xport && cd->cancel_unconfirmed &&
        (uint8_t)(cd->tx_sync_seq + 1) == cd->cancel_tag) {
        ray_poll_buf_free(node);
        ray_free_raw(r);
        ray_poll_deregister(poll, sel->id);
        return ray_error("io", "ipc send refused: an earlier cancel was never "
                               "confirmed; connection closed");
    }
    /* Last, as nothing after it refuses: a timer armed for a request that is
     * not queued would fire with none to end, and stay as the poll's timer. */
    if (r->deadline_ms >= 0 && !cb_timer_arm(poll, r->deadline_ms)) {
        ray_poll_buf_free(node);
        ray_free_raw(r);
        return ray_error("oom", NULL);
    }

    /* Accepted: from here the request ends exactly once. */
    ray_retain(fn);
    if (cd->cb_tail) cd->cb_tail->next = r;
    else {
        cd->cb_head = r;
        cb_list_join(poll, sel, cd);
    }
    cd->cb_tail = r;
    cd->cb_n++;
    cd->cb_owed++;
    cd->cb_qbytes += node->size;
    cd->cb_used = true;
    if (r->deadline_ms >= 0) cd->cb_timed++;
    cb_count(poll, r, +1);
    if (cb_advance(poll, sel) < 0)
        /* Part of a frame may be on the wire: the stream is lost, and the
         * close fails this request with the others. */
        ray_poll_deregister(poll, sel->id);
    return RAY_NULL_OBJ;
}

/* ===== .ipc.open options ===== */

/* Read one optional integer field.  Returns 1 if present, 0 if absent,
 * -1 on a type error (with *err set). */
static int opts_i64(ray_t* d, const char* name, int64_t* out, ray_t** err)
{
    ray_t* key = ray_sym(ray_sym_intern(name, strlen(name)));
    if (!key) { *err = ray_error("oom", ".ipc.open options"); return -1; }
    ray_t* v = ray_dict_get(d, key);
    ray_release(key);
    if (!v) return 0;
    if (!ray_is_atom(v) || (v->type != -RAY_I64 && v->type != -RAY_I32)) {
        *err = ray_error("type", ".ipc.open option `%s` must be an integer, got %s",
                         name, ray_type_name(v->type));
        ray_release(v);
        return -1;
    }
    *out = (v->type == -RAY_I64) ? v->i64 : (int64_t)v->i32;
    ray_release(v);
    return 1;
}

ray_t* ray_ipc_parse_open_opts(ray_t* arg, int* timeout_ms,
                               size_t* compress_threshold,
                               int* keepalive_ms)
{
    ray_ipc_open_opts_t o;
    ray_t* err = ray_ipc_parse_open_opts_full(arg, &o);
    *timeout_ms         = o.timeout_ms;
    *compress_threshold = o.compress_threshold;
    *keepalive_ms       = o.keepalive_ms;
    return err;
}

ray_t* ray_ipc_parse_open_opts_full(ray_t* arg, ray_ipc_open_opts_t* o)
{
    int*    timeout_ms         = &o->timeout_ms;
    size_t* compress_threshold = &o->compress_threshold;
    int*    keepalive_ms       = &o->keepalive_ms;
    *timeout_ms         = 0;
    *compress_threshold = RAY_IPC_COMPRESS_AUTO;
    *keepalive_ms       = RAY_IPC_KEEPALIVE_AUTO;
    o->transport        = RAY_IPC_XPORT_AUTO;
    if (!arg) return NULL;

    /* Backwards-compatible form: a bare integer is the connect timeout. */
    if (ray_is_atom(arg) && (arg->type == -RAY_I64 || arg->type == -RAY_I32)) {
        int64_t tv = (arg->type == -RAY_I64) ? arg->i64 : (int64_t)arg->i32;
        if (tv == NULL_I64) return NULL;             /* 0N -> default budget */
        if (tv < 0)
            return ray_error("domain", ".ipc.open timeout must be >= 0, got %lld",
                             (long long)tv);
        *timeout_ms = (tv > INT_MAX) ? INT_MAX : (int)tv;
        return NULL;
    }

    if (arg->type != RAY_DICT)
        return ray_error("type", ".ipc.open expects an integer timeout or an options dict, got %s",
                         ray_type_name(arg->type));

    /* Reject unknown keys: a typo must not silently mean "default".
     *
     * Every key must be a symbol and must be validated.  ray_dict_find_idx
     * returns -1 on a key-type mismatch rather than erroring, so a dict
     * keyed by anything else would make both lookups miss and this
     * function return success with defaults — reinstating the very silent
     * default this check exists to prevent, and swallowing a typo with
     * it. */
    ray_t* keys = ray_dict_keys(arg);
    if (keys && keys->len > 0) {
        for (int64_t i = 0; i < keys->len; i++) {
            const char* p = NULL;
            size_t      n = 0;
            if (keys->type == RAY_SYM) {
                const int64_t* kd = (const int64_t*)ray_data(keys);
                ray_t* ks = ray_sym_str(kd[i]);
                if (ks) { p = ray_str_ptr(ks); n = ray_str_len(ks); }
            } else if (keys->type == RAY_LIST) {
                ray_t* ke = ((ray_t**)ray_data(keys))[i];
                if (!ke || ke->type != -RAY_SYM)
                    return ray_error("type", ".ipc.open: option keys must be symbols, got %s",
                                     ke ? ray_type_name(ke->type) : "null");
                ray_t* ks = ray_sym_str(ke->i64);
                if (ks) { p = ray_str_ptr(ks); n = ray_str_len(ks); }
            } else {
                return ray_error("type", ".ipc.open: option keys must be symbols, got %s",
                                 ray_type_name(keys->type));
            }
            bool known = (n == 7 && memcmp(p, "timeout",   7) == 0)
                      || (n == 8 && memcmp(p, "compress",  8) == 0)
                      || (n == 9 && memcmp(p, "keepalive", 9) == 0)
                      || (n == 9 && memcmp(p, "transport", 9) == 0);
            if (!known)
                return ray_error("domain", ".ipc.open: unknown option `%.*s` (expected `timeout`, `compress`, `keepalive` or `transport`)",
                                 (int)n, p ? p : "");
        }
    }

    ray_t*  err = NULL;
    int64_t tv  = 0;
    int     got = opts_i64(arg, "timeout", &tv, &err);
    if (got < 0) return err;
    if (got == 1 && tv != NULL_I64) {
        if (tv < 0)
            return ray_error("domain", ".ipc.open timeout must be >= 0, got %lld",
                             (long long)tv);
        *timeout_ms = (tv > INT_MAX) ? INT_MAX : (int)tv;
    }

    int64_t cv = 0;
    got = opts_i64(arg, "compress", &cv, &err);
    if (got < 0) return err;
    if (got == 1) {
        /* 0N = never.  0 = always.  n = compress payloads larger than n. */
        if (cv == NULL_I64)      *compress_threshold = RAY_IPC_COMPRESS_NEVER;
        else if (cv < 0)         return ray_error("domain", ".ipc.open compress threshold must be >= 0 or 0N (never), got %lld", (long long)cv);
        else                     *compress_threshold = (size_t)cv;
    }

    int64_t kv = 0;
    got = opts_i64(arg, "keepalive", &kv, &err);
    if (got < 0) return err;
    if (got == 1) {
        /* 0N = off.  n > 0 = dead-peer budget in ms.  0 is refused rather
         * than guessed at: it could mean "off" or "immediately". */
        if (kv == NULL_I64)      *keepalive_ms = RAY_IPC_KEEPALIVE_OFF;
        else if (kv <= 0)        return ray_error("domain", ".ipc.open keepalive must be > 0 or 0N (off), got %lld", (long long)kv);
        else                     *keepalive_ms = (kv > INT_MAX) ? INT_MAX : (int)kv;
    }

    /* `transport`: a symbol naming the policy for this connection. */
    {
        ray_t* key = ray_sym(ray_sym_intern("transport", 9));
        if (!key) return ray_error("oom", ".ipc.open options");
        ray_t* v = ray_dict_get(arg, key);
        ray_release(key);
        if (v) {
            int policy = -1;
            if (ray_is_atom(v) && v->type == -RAY_SYM) {
                ray_t* vs = ray_sym_str(v->i64);
                if (vs) policy = ray_ipc_xport_policy_parse(ray_str_ptr(vs), ray_str_len(vs));
            }
            ray_release(v);
            if (policy < 0)
                return ray_error("domain", ".ipc.open transport must be `auto`, `tcp`, `shm` or `rdma`");
            o->transport = policy;
        }
    }
    return NULL;
}
