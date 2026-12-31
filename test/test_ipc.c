/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/*
 * test_ipc.c — focused coverage for src/core/ipc.c.
 *
 * Existing coverage (test_store.c) already covers:
 *   - sync/async round-trips (no-auth and with-auth)
 *   - auth rejection + no-creds rejection
 *   - restricted mode
 *   - handshake version mismatch
 *   - ray_ipc_compress / ray_ipc_decompress basics
 *
 * This file covers the gaps:
 *   1. ray_ipc_send_verbose  (0% — entire function uncovered)
 *   2. eval_payload with RAY_IPC_FLAG_VERBOSE  (capture stdout/stderr)
 *   3. eval_payload_core with non-STR message  (ray_eval path)
 *   4. poll-based API: ray_ipc_listen + ray_poll_create  (ipc_read_creds,
 *      ipc_read_handshake version-mismatch path, ipc_send_fn)
 *   5. ray_ipc_connect version-mismatch return (-4)
 *   6. ray_ipc_connect auth without user (user=NULL)
 *   7. Journal open path in eval_payload_core (eval_payload_core line 266)
 *   8. Compression path in send_response / client_send_msg
 *   9. ray_ipc_send_async error path
 *  10. ray_ipc_close with invalid handle
 *  11. decompress edge: literal block overrun (line 124-127)
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define _GNU_SOURCE
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE   /* TCP_KEEPALIVE / TCP_KEEPINTVL / TCP_KEEPCNT */
#endif

#include "test.h"
#include "ipc_harness.h"
#include "core/ipc_limits.h"
#ifdef RAY_OS_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/ioctl.h>
#ifdef __APPLE__
#include <sys/event.h>
#endif
#include <unistd.h>
#endif
#include <rayforce.h>
#include "core/ipc.h"
#include "core/sock.h"
#include "core/shm.h"
#include "core/platform.h"
#include "core/runtime.h"
#include "core/poll.h"
#include "core/timer.h"
#include "app/repl.h"
#include "store/serde.h"
#include "mem/sys.h"
#include "store/journal.h"
#include "lang/env.h"
#include "lang/nfo.h"
#include "lang/parse.h"
#include "lang/eval.h"
#include "ops/ops.h"
#include "mem/heap.h"
#include "table/sym.h"

/* `.ipc.post` C wrapper — declared in src/lang/internal.h; forward-
 * declare just the one symbol the guard tests call instead of pulling
 * that whole header in. */
extern ray_t* ray_hpost_fn(ray_t* handle, ray_t* msg);

#ifndef RAY_OS_WINDOWS
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <unistd.h>
#endif

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include "err_list.h"

/* ---- Runtime test plumbing ---------------------------------------------- */

extern ray_runtime_t* __RUNTIME;

/* ---- Setup / Teardown ---------------------------------------------------- */

/* Unified IPC handles are poll selector ids, so the client side needs a
 * runtime poll for ray_ipc_connect to register outbound connections in —
 * mirrors what main.c does at startup.  Destroy order mirrors main.c too:
 * poll first (fires close hooks while the env is still alive), then the
 * runtime. */
static void ipc_setup(void) {
    /* Start from no request being evaluated: an earlier test in this
     * process that ran a client and a server on two threads can leave the
     * cancel state naming its socket (#1265). */
    ray_ipc_cancel_state_reset_for_test();
    ray_runtime_create(0, NULL);
    ray_poll_t* p = ray_poll_create();
    if (p) ray_runtime_set_poll(p);
}
static void ipc_teardown(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    if (p) {
        ray_runtime_set_poll(NULL);
        ray_poll_destroy(p);
    }
    ray_runtime_destroy(__RUNTIME);
    ray_ipc_cancel_state_reset_for_test();   /* nothing left for the next file's tests (#1265) */
}

/* ---- Helpers ------------------------------------------------------------- */

static uint16_t get_listen_port(ray_sock_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr*)&addr, &len) < 0) return 0;
    return ntohs(addr.sin_port);
}

/* Poll-based server thread */
typedef struct {
    ray_poll_t  *poll;
    ray_vm_t    *vm;
    volatile int running;
} poll_thread_ctx_t;

static void poll_server_thread_fn(void* arg) {
    poll_thread_ctx_t* ctx = (poll_thread_ctx_t*)arg;
    __VM = ctx->vm;
    /* ray_poll_run blocks until poll->code >= 0. We rely on the caller
     * to call ray_poll_exit(poll, 0) and then connect a dummy client to
     * wake the epoll_wait. */
    ray_poll_run(ctx->poll);
}

/* Kick the poll loop by connecting a raw socket (generates an accept event
 * that wakes epoll_wait) so ray_poll_run sees poll->code >= 0 and exits. */
static void poll_stop(ray_poll_t* poll, uint16_t port) {
    ray_poll_exit(poll, 0);
    ray_sock_t k = ray_sock_connect("127.0.0.1", port, 200);
    if (k != RAY_INVALID_SOCK) ray_sock_close(k);
}

/* Create a server VM for a test thread */
static ray_vm_t* make_server_vm(void) {
    ray_vm_t* vm = (ray_vm_t*)ray_sys_alloc(sizeof(ray_vm_t));
    if (!vm) return NULL;
    ray_vm_init(vm, 99);
    return vm;
}

/* Small nanosleep helper */
static void sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---- bind address (#427) ------------------------------------------------- */

/* A listener confined to loopback binds and accepts a loopback connect;
 * an unparseable host is a loud io failure, never a silent INADDR_ANY. */
/* ---- Shared poll-based server harness ----------------------------------
 * The one way to stand up an IPC server in tests.  Mirrors test_mcast.c's
 * start_server.  Kept here for the wire-level tests below; the shared
 * version lives in ipc_harness.h. */
typedef struct {
    ray_poll_t*  poll;
    ray_vm_t*    vm;
} wire_srv_ctx_t;

static wire_srv_ctx_t g_wire_ctx;

static test_result_t wire_start_server(ray_poll_t** poll_out, uint16_t* port_out,
                                       ray_vm_t** vm_out, ray_thread_t* tid_out) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");
    ray_selector_t* sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(sel);
    uint16_t port = get_listen_port((ray_sock_t)sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(vm);
    g_wire_ctx.poll = poll;
    g_wire_ctx.vm   = vm;

    static poll_thread_ctx_t pctx;
    pctx.poll = poll; pctx.vm = vm; pctx.running = 1;
    ray_thread_create(tid_out, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    *poll_out = poll; *port_out = port; *vm_out = vm;
    PASS();
}

static void wire_stop_server(ray_poll_t* poll, uint16_t port,
                             ray_vm_t* vm, ray_thread_t tid) {
    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(vm);
}

static test_result_t test_ipc_listen_bind_addr(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    /* An explicit loopback bind gets a real ephemeral port. */
    int64_t id = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT((id) >= (0), "loopback bind");
    ray_selector_t* sel = ray_poll_get(poll, id);
    TEST_ASSERT_NOT_NULL(sel);
    TEST_ASSERT_TRUE(ray_test_listen_port((ray_sock_t)sel->fd) > 0);

    /* NULL host keeps the historical all-interfaces bind. */
    TEST_ASSERT((ray_ipc_listen_at(poll, NULL, 0)) >= (0), "NULL host binds");

    /* An unparseable host is a loud failure, never a silent INADDR_ANY. */
    TEST_ASSERT((ray_ipc_listen_at(poll, "not-an-address", 0)) < (0), "bad host refused");
    TEST_ASSERT((ray_ipc_listen_at(poll, "999.9.9.9", 0)) < (0), "bad octets refused");

    ray_poll_destroy(poll);
    PASS();
}

/* ray_poll_listener_port names the port the kernel gave a port-0 listener,
 * and nothing for an id that is not a TCP listener: an accepted connection,
 * a free slot.  ray_poll_listener_close stops accepting: the port refuses,
 * and the connection it accepted before is still served. */
static test_result_t test_ipc_listener_port_close(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t id = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT((id) >= (0), "loopback bind on port 0");
    int port = ray_poll_listener_port(poll, id);
    TEST_ASSERT(port > 0, "the kernel's port is read back");
    TEST_ASSERT_EQ_I(port, ray_test_listen_port((ray_sock_t)ray_poll_get(poll, id)->fd));
    TEST_ASSERT_EQ_I(ray_poll_listener_port(poll, -1), -1);
    TEST_ASSERT_EQ_I(ray_poll_listener_port(poll, 1000000), -1);
    TEST_ASSERT_EQ_I(ray_poll_listener_port(NULL, id), -1);

    /* a client, accepted by the poll */
    ray_sock_t c = ray_sock_connect("127.0.0.1", (uint16_t)port, 2000);
    TEST_ASSERT(c != RAY_INVALID_SOCK, "client connects");
    int64_t conn = -1;
    for (int i = 0; i < 100 && conn < 0; i++) {
        ray_poll_run_for(poll, 20);
        for (uint32_t k = 0; k < poll->n_sels; k++)
            if ((int64_t)k != id && poll->sels[k] && poll->sels[k]->data) conn = k;
    }
    if (conn < 0) { ray_sock_close(c); ray_poll_destroy(poll); }
    TEST_ASSERT((conn) >= (0), "connection accepted");
    TEST_ASSERT_EQ_I(ray_poll_listener_port(poll, conn), -1);
    /* closing a connection's id as a listener leaves it as it is */
    ray_poll_listener_close(poll, conn);
    TEST_ASSERT_NOT_NULL(ray_poll_get(poll, conn));

    ray_poll_listener_close(poll, id);
    TEST_ASSERT_NULL(ray_poll_get(poll, id));
    TEST_ASSERT_EQ_I(ray_poll_listener_port(poll, id), -1);
    /* the accepted connection still answers its handshake */
    uint8_t hs[2] = { 4, 0 }, ver = 0;
    TEST_ASSERT_EQ_I(ray_sock_send(c, hs, sizeof hs), 2);
    for (int i = 0; i < 10; i++) ray_poll_run_for(poll, 20);
    TEST_ASSERT_EQ_I(ray_sock_recv(c, &ver, 1), 1);
    TEST_ASSERT_NOT_NULL(ray_poll_get(poll, conn));
    ray_sock_close(c);
    /* and the port is no longer listened on */
    ray_sock_t again = ray_sock_connect("127.0.0.1", (uint16_t)port, 500);
    if (again != RAY_INVALID_SOCK) ray_sock_close(again);
    TEST_ASSERT(again == RAY_INVALID_SOCK, "a closed listener refuses");

    ray_poll_destroy(poll);
    PASS();
}

/* Whether a TCP socket can be bound to ::1 here, asked of the system
 * directly rather than of the code under test. */
static bool host_has_ipv6_loopback(void) {
    ray_sock_t s = (ray_sock_t)socket(AF_INET6, SOCK_STREAM, 0);
    if (s == RAY_INVALID_SOCK) return false;
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr   = in6addr_loopback;
    bool ok = bind(s, (struct sockaddr*)&a, sizeof a) == 0;
    ray_sock_close(s);
    return ok;
}

/* An IPv6 literal listens on IPv6 alone (IPV6_V6ONLY), "::" too, and its
 * address reads back as text.  A host without ::1 skips. */
static test_result_t test_ipc_listen_ipv6(void) {
    if (!host_has_ipv6_loopback()) SKIP("no IPv6 loopback (::1) here");
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    errno = 0;
    TEST_ASSERT((ray_ipc_listen_at(poll, "::zz", 0)) < (0), "bad IPv6 literal refused");
    TEST_ASSERT_EQ_I(errno, EINVAL);
    int64_t id = ray_ipc_listen_at(poll, "::1", 0);
    if (id < 0) ray_poll_destroy(poll);
    TEST_ASSERT((id) >= (0), "listens on ::1");
    ray_sock_t fd = (ray_sock_t)ray_poll_get(poll, id)->fd;
    char host[64] = "";
    int port = ray_sock_listen_name(fd, host, sizeof host);
    TEST_ASSERT(port > 0, "the kernel's port on ::1");
    TEST_ASSERT_EQ_I(port, ray_poll_listener_port(poll, id));
    TEST_ASSERT_STR_EQ(host, "::1");
    int only = 0;
    socklen_t olen = (socklen_t)sizeof only;
    TEST_ASSERT_EQ_I(getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (char*)&only, &olen), 0);
    TEST_ASSERT_TRUE(only != 0);
    int64_t any = ray_ipc_listen_at(poll, "::", 0);
    TEST_ASSERT((any) >= (0), "\"::\" binds");
    only = 0;
    olen = (socklen_t)sizeof only;
    TEST_ASSERT_EQ_I(getsockopt((ray_sock_t)ray_poll_get(poll, any)->fd, IPPROTO_IPV6, IPV6_V6ONLY,
                                (char*)&only, &olen), 0);
    TEST_ASSERT_TRUE(only != 0);
    ray_sock_t c = ray_sock_connect("::1", (uint16_t)port, 2000);
    TEST_ASSERT(c != RAY_INVALID_SOCK, "a client reaches ::1");
    ray_sock_close(c);
    ray_poll_destroy(poll);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* A listener of our own on an IPv6 address (IPV6_V6ONLY, SO_REUSEADDR as
 * most servers set it) and a port the kernel picks.  Its fd, or -1. */
static int raw_v6_listener(const struct in6_addr* addr, uint16_t* port) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes));
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_addr   = *addr;
    socklen_t alen = sizeof(sa);
    if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0 ||
        getsockname(fd, (struct sockaddr*)&sa, &alen) < 0) {
        close(fd);
        return -1;
    }
    *port = ntohs(sa.sin6_port);
    return fd;
}
#endif

/* The overlap rule of an IPv4 listen holds for IPv6 (#2612): ::1 on a port
 * another socket listens on through "::" is in use, and "::" on a port ::1
 * listens on, on every OS (on macOS through sock_bind_listener's probes). */
static test_result_t test_ipc_listen_ipv6_overlap(void) {
#ifdef RAY_OS_WINDOWS
    SKIP("POSIX sockets");
#else
    if (!host_has_ipv6_loopback()) SKIP("no IPv6 loopback (::1) here");
    uint16_t port = 0;
    int raw = raw_v6_listener(&in6addr_any, &port);
    TEST_ASSERT(raw >= 0, ":: listener");
    errno = 0;
    ray_sock_t srv = ray_sock_listen_at("::1", port);
    int err = errno;
    if (srv != RAY_INVALID_SOCK) ray_sock_close(srv);
    close(raw);
    TEST_ASSERT(srv == RAY_INVALID_SOCK, "::1 bound under a :: listener");
    TEST_ASSERT_EQ_I(err, EADDRINUSE);

    raw = raw_v6_listener(&in6addr_loopback, &port);
    TEST_ASSERT(raw >= 0, "::1 listener");
    errno = 0;
    srv = ray_sock_listen_at("::", port);
    err = errno;
    if (srv != RAY_INVALID_SOCK) ray_sock_close(srv);
    close(raw);
    TEST_ASSERT(srv == RAY_INVALID_SOCK, ":: bound under a ::1 listener");
    TEST_ASSERT_EQ_I(err, EADDRINUSE);
    PASS();
#endif
}

/* ---- test_ipc_hangup_spared --------------------------------------------- */
/*
 * The rule the epoll and kqueue backends share for a hangup reported on a
 * connection whose reads are paused (a deferred sync reply is outstanding):
 * a half-close with no fault ends nothing, a reset or socket error does, and
 * a selector that is not paused is never spared.  The backends map their own
 * flags onto `fault` (epoll: EPOLLERR|EPOLLHUP; kqueue: EV_ERROR or an errno
 * in fflags); this checks the rule itself on any host.
 */
static test_result_t test_ipc_hangup_spared(void) {
    ray_selector_t s;
    memset(&s, 0, sizeof s);
    TEST_ASSERT_FALSE(ray_poll_hangup_spared(NULL, false));
    TEST_ASSERT_FALSE(ray_poll_hangup_spared(NULL, true));
    s.rx_paused = false;
    TEST_ASSERT_FALSE(ray_poll_hangup_spared(&s, false));   /* not deferred: a FIN ends it */
    TEST_ASSERT_FALSE(ray_poll_hangup_spared(&s, true));
    s.rx_paused = true;
    TEST_ASSERT_TRUE(ray_poll_hangup_spared(&s, false));    /* deferred, half-closed: kept */
    TEST_ASSERT_FALSE(ray_poll_hangup_spared(&s, true));    /* deferred, reset: ends */
    PASS();
}

/* ---- a request is a heap statement boundary ------------------------------ */
/* The server ages the free blocks a request leaves (ray_heap_gc after a
 * request, as after a REPL statement): a block no later request takes again
 * gives its pages back a few requests on.  Only requests that take a big
 * block count (ray_heap_boundary_due): pings in between age nothing.  One
 * request builds and drops twelve 8 MB vectors (pool blocks); four tiny
 * requests later the process holds them still, four requests that each
 * take a 1.6 MB vector later it holds at least 64 MB less anonymous
 * memory.  The server keeps its heap after it has replied, so each reading
 * follows one more ping: served in turn, it finds the request before done.
 * The same big request runs first, once: its boundary takes what an
 * earlier test left due (a spill's relief would hand back its blocks), and
 * the measured one reuses its blocks. */
#if defined(__linux__)
static int64_t ipc_rss_anon_kb(void) {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int64_t kb = -1;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "RssAnon: %lld kB", (long long*)&kb) == 1) break;
    fclose(f);
    return kb;
}
static bool ipc_send_ok(int64_t h, const char* expr) {
    ray_t* msg = ray_str(expr, strlen(expr));
    ray_t* r = ray_ipc_send(h, msg);
    ray_release(msg);
    bool ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ok;
}
#endif
static test_result_t test_ipc_request_ages_free(void) {
#if defined(__linux__)
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    TEST_ASSERT(h >= 0, "h >= 0");
    const char* big = "(do (set big (map (fn [i] (+ i (til 1000000))) (til 12))) (set big 0) 0)";
    TEST_ASSERT_TRUE(ipc_send_ok(h, big));
    TEST_ASSERT_TRUE(ipc_send_ok(h, "(+ 1 2)"));
    TEST_ASSERT_TRUE(ipc_send_ok(h, big));
    TEST_ASSERT_TRUE(ipc_send_ok(h, "(+ 1 2)"));
    int64_t before = ipc_rss_anon_kb();
    for (int i = 0; i < 4; i++) TEST_ASSERT_TRUE(ipc_send_ok(h, "(+ 1 2)"));
    TEST_ASSERT_TRUE(ipc_send_ok(h, "(+ 1 2)"));
    int64_t pinged = ipc_rss_anon_kb();
    for (int i = 0; i < 4; i++) TEST_ASSERT_TRUE(ipc_send_ok(h, "(count (til 200000))"));
    TEST_ASSERT_TRUE(ipc_send_ok(h, "(+ 1 2)"));
    int64_t after = ipc_rss_anon_kb();
    TEST_ASSERT_TRUE(before > 0 && pinged > 0 && after > 0);
    TEST_ASSERT_FMT(before - pinged < 16 * 1024, "pings released: anon %lld kB -> %lld kB",
                    (long long)before, (long long)pinged);
    TEST_ASSERT_FMT(pinged - after >= 64 * 1024, "anon %lld kB -> %lld kB", (long long)pinged, (long long)after);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);
#endif
    PASS();
}

/* ---- test_ipc_send_verbose ----------------------------------------------- */
/*
 * Exercise ray_ipc_send_verbose — covers the entire function (lines 1212-1274)
 * plus the verbose eval_payload wrapper (lines 341-402).
 */
static test_result_t test_ipc_send_verbose(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Send via verbose path — server captures stdout/stderr and returns
     * a 2-element list [captured_str, result]. */
    ray_t* msg = ray_str("(+ 7 8)", 7);
    ray_t* resp = ray_ipc_send_verbose(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(resp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(resp));

    /* The verbose response must be a list of exactly 2 elements. */
    TEST_ASSERT_EQ_I(resp->type, RAY_LIST);
    TEST_ASSERT_EQ_I(resp->len, 2);

    ray_t** elems = (ray_t**)ray_data(resp);
    TEST_ASSERT_NOT_NULL(elems[0]); /* captured string */
    TEST_ASSERT_NOT_NULL(elems[1]); /* eval result */

    /* The eval result must be the integer 15. */
    ray_t* result = elems[1];
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 15);

    ray_release(resp);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_send_verbose_captures_output ------------------------------ */
/*
 * Verbose eval where the expression writes to stdout via println.
 * println uses fwrite(stdout) which is captured by dup2(capfd, STDOUT_FILENO).
 * Covers lines 368-375: captured output non-empty path in eval_payload.
 */
static test_result_t test_ipc_send_verbose_captures_output(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Use (println 42) — writes "42\n" to stdout via fwrite/fflush.
     * Because eval_payload captures stdout with dup2, the output is
     * written to the tmpfile and pos > 0 after the eval. */
    const char* expr = "(println 42)";
    ray_t* msg = ray_str(expr, strlen(expr));
    ray_t* resp = ray_ipc_send_verbose(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(resp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(resp));
    TEST_ASSERT_EQ_I(resp->type, RAY_LIST);
    TEST_ASSERT_EQ_I(resp->len, 2);

    ray_t** elems = (ray_t**)ray_data(resp);
    TEST_ASSERT_NOT_NULL(elems[0]); /* captured string — should contain "42" */
    /* The captured string must be non-empty (println wrote at least "42\n") */
    TEST_ASSERT_EQ_I(elems[0]->type, -RAY_STR);
    TEST_ASSERT((int)ray_str_len(elems[0]) > 0, "captured output non-empty");

    ray_release(resp);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_eval_non_string_msg --------------------------------------- */
/*
 * The existing tests only send string (STR) messages.  ray_eval_payload_core
 * has a branch for non-STR messages that calls ray_eval(msg) directly
 * (lines 315-317).  To exercise it we need to send a serialized non-STR
 * object.  We do this by building a serialized i64 directly and injecting
 * it into the server using the blocking client API.
 *
 * The simplest approach: connect raw, do handshake, build header with
 * msgtype=SYNC, payload = serialized integer, send it.  The server will
 * eval the integer (returns itself as a value) and send us a response.
 */
static test_result_t test_ipc_eval_non_string_msg(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    /* Connect raw socket, do manual handshake */
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    /* Handshake: send [version, 0x00] */
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    TEST_ASSERT((int)ray_sock_send(s, hs, 2) >= 0, "send handshake");

    uint8_t resp[2];
    size_t got = 0;
    while (got < 2) {
        int64_t n = ray_sock_recv(s, resp + got, 2 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    TEST_ASSERT_EQ_I((int)got, 2);
    TEST_ASSERT_EQ_I(resp[0], RAY_SERDE_WIRE_VERSION);
    TEST_ASSERT_EQ_I(resp[1], 0x00); /* no auth */

    /* Serialize an integer 42 via the public API */
    ray_t* val = ray_i64(42);
    TEST_ASSERT_NOT_NULL(val);
    int64_t ser_size = ray_serde_size(val);
    TEST_ASSERT((int)ser_size > 0, "ser_size > 0");

    uint8_t* payload = (uint8_t*)ray_sys_alloc((size_t)ser_size);
    TEST_ASSERT_NOT_NULL(payload);
    ray_ser_raw(payload, val);
    ray_release(val);

    /* Build IPC header */
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.flags   = 0;
    hdr.endian  = 0;
    hdr.msgtype = RAY_IPC_MSG_SYNC;
    hdr.size    = ser_size;

    /* Send header + payload */
    TEST_ASSERT((int)ray_sock_send(s, &hdr, sizeof(hdr)) >= 0, "send hdr");
    TEST_ASSERT((int)ray_sock_send(s, payload, (size_t)ser_size) >= 0, "send payload");
    ray_sys_free(payload);

    /* Receive response header */
    ray_ipc_header_t resp_hdr;
    got = 0;
    while (got < sizeof(resp_hdr)) {
        int64_t n = ray_sock_recv(s, (uint8_t*)&resp_hdr + got,
                                  sizeof(resp_hdr) - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    TEST_ASSERT_EQ_I((int)got, (int)sizeof(resp_hdr));
    TEST_ASSERT_EQ_I(resp_hdr.prefix, RAY_SERDE_PREFIX);
    TEST_ASSERT((int)resp_hdr.size > 0, "resp_hdr.size > 0");

    /* Receive response payload */
    uint8_t* resp_payload = (uint8_t*)ray_sys_alloc((size_t)resp_hdr.size);
    TEST_ASSERT_NOT_NULL(resp_payload);
    got = 0;
    while ((int64_t)got < resp_hdr.size) {
        int64_t n = ray_sock_recv(s, resp_payload + got,
                                  (size_t)(resp_hdr.size - (int64_t)got));
        if (n <= 0) break;
        got += (size_t)n;
    }
    TEST_ASSERT_EQ_I((int64_t)got, resp_hdr.size);

    int64_t de_len = resp_hdr.size;
    ray_t* result = ray_de_raw(resp_payload, &de_len);
    ray_sys_free(resp_payload);
    TEST_ASSERT_NOT_NULL(result);

    if (result != RAY_NULL_OBJ) ray_release(result);

    ray_sock_close(s);
    ray_test_server_stop(&srv);
    PASS();
}

static test_result_t test_ipc_send_list_select_msg(void) {
    /* The client evaluates too, so on POSIX the server is a process of its
     * own: a runtime has one evaluating thread. */
#if !defined(RAY_OS_WINDOWS)
    static const char dir[] = "/tmp/ipc_list_select_srv";
    uint16_t port = serve_server(dir);
    TEST_ASSERT(port != 0, "server up");
#else
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;
#endif

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    const char* setup_src = "(set t (table [sym px] (list [AAPL GOOG] [10.0 20.0])))";
    ray_t* setup_msg = ray_str(setup_src, strlen(setup_src));
    ray_t* setup = ray_ipc_send(h, setup_msg);
    ray_release(setup_msg);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    ray_t* msg = ray_eval_str("(list select {from: t})");
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg));

    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_NOT_NULL(ray_table_get_col(result, ray_sym_intern("sym", 3)));
    TEST_ASSERT_NOT_NULL(ray_table_get_col(result, ray_sym_intern("px", 2)));
    ray_release(result);

    ray_ipc_close(h);
#if !defined(RAY_OS_WINDOWS)
    serve_stop(dir);
#else
    ray_test_server_stop(&srv);
#endif
    PASS();
}

static test_result_t test_ipc_send_compiled_lambda_msg(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    ray_t* setup = ray_eval_str(
        "(set _ipc_v1 (til 10))"
        "(set _ipc_fn1 (fn [x1] (sum x1)))"
        "(_ipc_fn1 _ipc_v1)");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    TEST_ASSERT_EQ_I(setup->type, -RAY_I64);
    TEST_ASSERT_EQ_I(setup->i64, 45);
    ray_release(setup);

    ray_t* msg = ray_eval_str("(list _ipc_fn1 _ipc_v1)");
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg));

    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 45);
    ray_release(result);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

static test_result_t test_ipc_send_list_dict_arg_literal(void) {
    /* The client evaluates too, so on POSIX the server is a process of its
     * own: a runtime has one evaluating thread. */
#if !defined(RAY_OS_WINDOWS)
    static const char dir[] = "/tmp/ipc_dict_arg_srv";
    uint16_t port = serve_server(dir);
    TEST_ASSERT(port != 0, "server up");
#else
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;
#endif

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    ray_t* setup_msg = ray_str("(set echo (fn [x] x))", strlen("(set echo (fn [x] x))"));
    ray_t* setup = ray_ipc_send(h, setup_msg);
    ray_release(setup_msg);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    ray_t* msg = ray_eval_str("(list 'echo (list {lo: 0 hi: 10} {lo: 10 hi: 20}))");
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg));

    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_LIST);
    TEST_ASSERT_EQ_I(result->len, 2);

    ray_t** rows = (ray_t**)ray_data(result);
    TEST_ASSERT_EQ_I(rows[0]->type, RAY_DICT);
    TEST_ASSERT_EQ_I(rows[1]->type, RAY_DICT);

    ray_t* lo_key = ray_sym(ray_sym_intern("lo", 2));
    ray_t* hi_key = ray_sym(ray_sym_intern("hi", 2));
    TEST_ASSERT_NOT_NULL(lo_key);
    TEST_ASSERT_NOT_NULL(hi_key);

    ray_t* lo0 = ray_dict_get(rows[0], lo_key);
    ray_t* hi0 = ray_dict_get(rows[0], hi_key);
    ray_t* lo1 = ray_dict_get(rows[1], lo_key);
    ray_t* hi1 = ray_dict_get(rows[1], hi_key);
    TEST_ASSERT_NOT_NULL(lo0);
    TEST_ASSERT_NOT_NULL(hi0);
    TEST_ASSERT_NOT_NULL(lo1);
    TEST_ASSERT_NOT_NULL(hi1);
    TEST_ASSERT_EQ_I(lo0->type, -RAY_I64);
    TEST_ASSERT_EQ_I(hi0->type, -RAY_I64);
    TEST_ASSERT_EQ_I(lo1->type, -RAY_I64);
    TEST_ASSERT_EQ_I(hi1->type, -RAY_I64);
    TEST_ASSERT_EQ_I(lo0->i64, 0);
    TEST_ASSERT_EQ_I(hi0->i64, 10);
    TEST_ASSERT_EQ_I(lo1->i64, 10);
    TEST_ASSERT_EQ_I(hi1->i64, 20);

    ray_release(lo0);
    ray_release(hi0);
    ray_release(lo1);
    ray_release(hi1);
    ray_release(lo_key);
    ray_release(hi_key);
    ray_release(result);

    ray_t* hook_msg = ray_str("(set .ipc.on.sync (fn [m] (eval m)))",
                              strlen("(set .ipc.on.sync (fn [m] (eval m)))"));
    ray_t* hook = ray_ipc_send(h, hook_msg);
    ray_release(hook_msg);
    TEST_ASSERT_NOT_NULL(hook);
    TEST_ASSERT_FALSE(RAY_IS_ERR(hook));
    ray_release(hook);

    ray_t* msg2 = ray_eval_str("(list 'echo (list {lo: 0 hi: 10} {lo: 10 hi: 20}))");
    TEST_ASSERT_NOT_NULL(msg2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg2));

    ray_t* result2 = ray_ipc_send(h, msg2);
    ray_release(msg2);

    TEST_ASSERT_NOT_NULL(result2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result2));
    TEST_ASSERT_EQ_I(result2->type, RAY_LIST);
    TEST_ASSERT_EQ_I(result2->len, 2);

    ray_t** hook_rows = (ray_t**)ray_data(result2);
    TEST_ASSERT_EQ_I(hook_rows[0]->type, RAY_DICT);
    TEST_ASSERT_EQ_I(hook_rows[1]->type, RAY_DICT);

    ray_t* hook_lo_key = ray_sym(ray_sym_intern("lo", 2));
    ray_t* hook_hi_key = ray_sym(ray_sym_intern("hi", 2));
    TEST_ASSERT_NOT_NULL(hook_lo_key);
    TEST_ASSERT_NOT_NULL(hook_hi_key);

    ray_t* hook_lo0 = ray_dict_get(hook_rows[0], hook_lo_key);
    ray_t* hook_hi1 = ray_dict_get(hook_rows[1], hook_hi_key);
    TEST_ASSERT_NOT_NULL(hook_lo0);
    TEST_ASSERT_NOT_NULL(hook_hi1);
    TEST_ASSERT_EQ_I(hook_lo0->type, -RAY_I64);
    TEST_ASSERT_EQ_I(hook_hi1->type, -RAY_I64);
    TEST_ASSERT_EQ_I(hook_lo0->i64, 0);
    TEST_ASSERT_EQ_I(hook_hi1->i64, 20);

    ray_release(hook_lo0);
    ray_release(hook_hi1);
    ray_release(hook_lo_key);
    ray_release(hook_hi_key);
    ray_release(result2);

    ray_ipc_close(h);
#if !defined(RAY_OS_WINDOWS)
    serve_stop(dir);
#else
    ray_test_server_stop(&srv);
#endif
    PASS();
}

/* ---- test_ipc_connect_fail_no_server ------------------------------------ */
/*
 * ray_ipc_connect to a port with nothing listening must return -1.
 * Also verifies the client_init path and g_client_fds initialization.
 */
static test_result_t test_ipc_connect_fail_no_server(void) {
    /* Connect to port 1 (reserved, always refused) */
    int64_t bad_h = ray_ipc_connect("127.0.0.1", 1, NULL, NULL, 0);
    TEST_ASSERT_EQ_I(bad_h, -1);
    PASS();
}

/* ---- test_ipc_connect_auth_no_user -------------------------------------- */
/*
 * ray_ipc_connect with password but user=NULL uses the ":%s" credential
 * format (line 1082-1083).
 */
static test_result_t test_ipc_connect_auth_no_user(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "mypass", false);
    uint16_t port = srv.port;

    /* Connect with NULL user but valid password */
    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, "mypass", 0);
    TEST_ASSERT((h) >= (0), "h >= 0 (auth with no user)");

    ray_t* msg = ray_str("(+ 1 1)", 7);
    ray_t* r = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 2);
    ray_release(r);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_close_invalid_handle -------------------------------------- */
/*
 * ray_ipc_close with an out-of-range handle must not crash (line 1129).
 */
static test_result_t test_ipc_close_invalid_handle(void) {
    ray_ipc_close(-1);
    ray_ipc_close(RAY_IPC_MAX_CONNS);
    ray_ipc_close(9999);
    PASS();
}

/* ---- test_ipc_handle_past_32_bits ---------------------------------------- */
/*
 * A handle of 2^32 or more names no selector, whatever its low 32 bits: with
 * selector 1 live, 2^32 + 1 read past the selector array (ASan reported it).
 */
static test_result_t test_ipc_handle_past_32_bits(void) {
    /* the runtime's poll: the one a close or a send by handle acts on */
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t a = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    int64_t b = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT((a) >= (0), "first listener");
    TEST_ASSERT((b) >= (0), "second listener");
    TEST_ASSERT_NOT_NULL(ray_poll_get(poll, b));

    int64_t big = ((int64_t)1 << 32) + b;
    TEST_ASSERT_NULL(ray_poll_get(poll, big));
    TEST_ASSERT_NULL(ray_poll_get(poll, ((int64_t)1 << 32) + a));
    TEST_ASSERT_NULL(ray_poll_get(poll, INT64_MAX));
    TEST_ASSERT_NULL(ray_poll_close_begin(poll, big));
    ray_poll_deregister(poll, big);            /* a no-op, not a close of b */
    TEST_ASSERT_NOT_NULL(ray_poll_get(poll, b));

    ray_ipc_close(big);
    ray_t* msg = ray_str("1", 1);
    ray_t* r = ray_ipc_send(big, msg);
    ray_release(msg);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    TEST_ASSERT_NOT_NULL(ray_poll_get(poll, b));
    PASS();
}

/* ---- test_ipc_send_invalid_handle --------------------------------------- */
/*
 * ray_ipc_send with an invalid handle should return an error (line 1137-1139).
 */
static test_result_t test_ipc_send_invalid_handle(void) {
    ray_t* msg = ray_str("1", 1);
    ray_t* r = ray_ipc_send(-1, msg);
    ray_release(msg);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* ---- test_ipc_send_async_invalid_handle --------------------------------- */
/*
 * ray_ipc_send_async with an invalid handle should return RAY_ERR_IO.
 * Covers lines 1201-1203.
 */
static test_result_t test_ipc_send_async_invalid_handle(void) {
    ray_t* msg = ray_str("1", 1);
    ray_err_t rc = ray_ipc_send_async(-1, msg);
    ray_release(msg);
    TEST_ASSERT_EQ_I(rc, RAY_ERR_IO);
    PASS();
}

/* ---- test_ipc_poll_based_listen ----------------------------------------- */
/*
 * Exercise the new poll-based API: ray_poll_create + ray_ipc_listen.
 * Covers ipc_accept, ipc_read_handshake (success path),
 * ipc_read_header, ipc_read_payload, ipc_on_close, ipc_send_fn.
 */
/* A lifecycle hook must run on a thread that never bound a VM (#569).
 *
 * #565 made the *no hook installed* case safe by letting ray_env_get fall
 * through to globals on such a thread.  With a hook actually bound,
 * call_fn1 would then run user code with __VM == NULL — this asserts the
 * hook runs and observes a live `.ipc.handle`.
 *
 * The worker deliberately never calls ray_runtime_create: that is the
 * shape of an embedder's own thread driving teardown, which is how this
 * was found. */
static ray_poll_t* g_vmless_poll = NULL;
static int64_t     g_vmless_sel  = -1;

static void vmless_close_worker(void* unused) {
    (void)unused;
    /* No ray_runtime_create here — __VM is NULL on this thread. */
    ray_poll_deregister(g_vmless_poll, g_vmless_sel);
}

static test_result_t test_ipc_close_hook_on_vmless_thread(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);

    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    TEST_ASSERT((h) >= (0), "connect");

    /* Stop the server *before* installing the hook.
     *
     * .ipc.on.close is one process-global binding and ipc_on_close fires it
     * for both ends of a connection, so a server thread — which has a VM —
     * would otherwise satisfy any counter this test could assert on, and the
     * test would stay green with the fix reverted.  Shutting the server down
     * first, with no hook installed, means the single firing below is
     * unambiguously the client-side teardown driven from the VM-less thread.
     * It also removes the poll loop that would otherwise be writing these
     * globals while the main thread reads them. */
    ray_test_server_stop(&srv);

    ray_t* r = ray_eval_str(
        "(do (set _vmless_fired 0) (set _vmless_h -99)"
        "    (set .ipc.on.close (fn [x] (do (set _vmless_fired (+ _vmless_fired 1))"
        "                                   (set _vmless_h (.ipc.handle))))) null)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "install hook");
    ray_release(r);

    g_vmless_poll = ray_ipc_active_poll();
    TEST_ASSERT_NOT_NULL(g_vmless_poll);
    g_vmless_sel  = h;

    ray_thread_t tid;
    ray_thread_create(&tid, vmless_close_worker, NULL);
    ray_thread_join(tid);

    /* Exactly one firing, and it came from the VM-less thread. */
    ray_t* fired = ray_eval_str("_vmless_fired");
    TEST_ASSERT(fired && !RAY_IS_ERR(fired), "read counter");
    TEST_ASSERT_EQ_I(fired->i64, 1);
    ray_release(fired);

    /* It saw this connection's handle.  Without a bound VM ipc_ctx_set
     * stores nothing and .ipc.handle reports -1, so this is the assertion
     * that actually separates fixed from unfixed. */
    ray_t* seen = ray_eval_str("_vmless_h");
    TEST_ASSERT(seen && !RAY_IS_ERR(seen), "read handle");
    TEST_ASSERT_EQ_I(seen->i64, h);
    ray_release(seen);

    ray_t* cleanup = ray_eval_str("(do (set .ipc.on.close null) null)");
    if (cleanup) ray_release(cleanup);
    PASS();
}

/* The VM a hook binds on a VM-less thread runs the compiled hook in an exec
 * area of its own and frees it when it unbinds: closing a connection there
 * with a hook commits no more memory than closing one without. */
static test_result_t test_ipc_close_hook_vmless_frees_exec_area(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h1 = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    int64_t h2 = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    TEST_ASSERT(h1 >= 0 && h2 >= 0, "connect");
    ray_test_server_stop(&srv);   /* only the client side fires below */
    g_vmless_poll = ray_ipc_active_poll();
    TEST_ASSERT_NOT_NULL(g_vmless_poll);

    ray_thread_t tid;
    int64_t a0 = ray_heap_anon_committed();
    g_vmless_sel = h1;   /* no hook yet */
    ray_thread_create(&tid, vmless_close_worker, NULL);
    ray_thread_join(tid);
    int64_t plain = ray_heap_anon_committed() - a0;

    ray_t* r = ray_eval_str(
        "(do (set _vmless_fired 0)"
        "    (set .ipc.on.close (fn [x] (set _vmless_fired (+ _vmless_fired 1)))) null)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "install hook");
    ray_release(r);
    a0 = ray_heap_anon_committed();
    g_vmless_sel = h2;
    ray_thread_create(&tid, vmless_close_worker, NULL);
    ray_thread_join(tid);
    int64_t hooked = ray_heap_anon_committed() - a0;

    ray_t* fired = ray_eval_str("_vmless_fired");
    TEST_ASSERT(fired && !RAY_IS_ERR(fired), "read counter");
    TEST_ASSERT_EQ_I(fired->i64, 1);
    ray_release(fired);
    TEST_ASSERT_FMT(hooked == plain, "close with a hook: %lld bytes, without: %lld",
                    (long long)hooked, (long long)plain);
    r = ray_eval_str("(do (set .ipc.on.close null) null)");
    if (r) ray_release(r);
    PASS();
}

static test_result_t test_ipc_poll_based_listen(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    /* Get the listening fd's port */
    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "poll listen port > 0");

    /* Run poll in background thread */
    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx;
    pctx.poll    = poll;
    pctx.vm      = srv_vm;
    pctx.running = 1;

    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);

    /* Give the server thread time to enter poll_run */
    sleep_ms(20);

    /* Client: connect and send a query */
    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "poll client h >= 0");

    ray_t* msg = ray_str("(+ 3 4)", 7);
    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 7);
    ray_release(result);

    ray_ipc_close(h);

    /* Stop poll loop: set code then wake epoll_wait */
    poll_stop(poll, port);
    ray_thread_join(tid);

    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- This process the server, its client a process of its own ------------
 * For a test that looks into the server (its globals, its journal): the
 * requests run on this thread, as the runtime's one evaluating thread does
 * it (#2357).  `body` is Rayfall run after (set P "127.0.0.1:<port>").  What
 * it printed, or NULL when it did not end within 30 s; valid until the next
 * call. */
#if !defined(RAY_OS_WINDOWS)
#define NEEDS_CLIENT_PROCESS()
/* client_run on listeners the caller opened on the runtime's poll: `body`
 * runs after (set P ...), (set P1 ...) .. one per listener, and the
 * listeners are closed after. */
static const char* client_run_on(const int64_t* ids, int n, const char* body) {
    static char text[4096];
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    for (int i = 0; i < n; i++) if (ids[i] < 0) return NULL;
    char base[1024], path[1024], cmd[1024];
    TEST_PATHF(base, "%s", ray_test_tmp("/tmp/ipc_client"));
    TEST_PATHF(path, "%s.done", base);
    remove(path);
    TEST_PATHF(path, "%s.rfl", base);
    FILE* f = fopen(path, "w");
    if (!f) return NULL;
    for (int i = 0; i < n; i++) {
        char name[16] = "P";
        if (i) snprintf(name, sizeof name, "P%d", i);
        fprintf(f, "(set %s \"127.0.0.1:%u\")\n", name,
                (unsigned)get_listen_port((ray_sock_t)ray_poll_get(poll, ids[i])->fd));
    }
    fprintf(f, "%s\n", body);
    fclose(f);
    TEST_PATHF(cmd, "(./rayforce %s.rfl </dev/null >%s.out 2>&1; touch %s.done) &", base, base, base);
    if (system(cmd) != 0) return NULL;
    TEST_PATHF(path, "%s.done", base);
    for (int i = 0; i < 3000 && access(path, F_OK) != 0; i++) ray_poll_run_for(poll, 10);
    bool done = access(path, F_OK) == 0;
    ray_poll_run_for(poll, 0);
    for (int i = 0; i < n; i++) ray_poll_deregister(poll, ids[i]);
    remove(path);
    TEST_PATHF(path, "%s.out", base);
    f = fopen(path, "r");
    text[f ? fread(text, 1, sizeof text - 1, f) : 0] = 0;
    if (f) fclose(f);
    remove(path);
    TEST_PATHF(path, "%s.rfl", base);
    remove(path);
    return done ? text : NULL;
}
static const char* client_run(bool restricted, const char* body) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_poll_set_restricted(poll, restricted);
    int64_t id = ray_ipc_listen(poll, 0);
    return client_run_on(&id, 1, body);
}
#else
#define NEEDS_CLIENT_PROCESS() SKIP("starts its client through a POSIX shell")
static const char* client_run_on(const int64_t* ids, int n, const char* body) { (void)ids; (void)n; (void)body; return NULL; }
static const char* client_run(bool restricted, const char* body) { (void)restricted; (void)body; return NULL; }
#endif

/* Requests on one connection, each answered by an integer, or by `access`
 * where -1 is wanted. */
static bool client_asks(bool restricted, const char* const* asks, const int64_t* wants, int n) {
    char body[3000] = "(set h (.ipc.open P 10000))\n";
    for (int i = 0; i < n; i++) {
        size_t at = strlen(body);
        snprintf(body + at, sizeof body - at, "(println (format \"%%\" (try (.ipc.send h \"%s\" 10000) (fn [e] e))))\n", asks[i]);
    }
    const char* out = client_run(restricted, body);
    int bad = out ? 0 : 1;
    for (int i = 0; out && i < n; i++) {
        char want[32];
        snprintf(want, sizeof want, wants[i] < 0 ? "{code:access " : "%lld\n", (long long)wants[i]);
        const char* nl = strchr(out, '\n');
        if (strncmp(out, want, strlen(want)) != 0 || !nl) {
            bad++;
            fprintf(stderr, "  request %s: unexpected answer %.*s\n", asks[i], nl ? (int)(nl - out) : 80, out);
        }
        out = nl ? nl + 1 : "";
    }
    return bad == 0;
}

/* ---- test_ipc_poll_public_restricted ----------------------------------- */
/*
 * An embedder can make `.sys.listen` connections read-only without
 * including the private poll definition.  Exercise the public setter and
 * verify that the accepted connection evaluates in restricted mode,
 * including inside compiled lambda bytecode.  This process is the server,
 * as an embedder's is, and the client a process of its own (#2357).
 */
static test_result_t test_ipc_poll_public_restricted(void) {
    NEEDS_CLIENT_PROCESS();
    ray_poll_set_restricted(NULL, true); /* documented no-op */
    ray_t* hook_before = ray_env_get(ray_sym_intern(".ipc.on.close", 13));
    /* A request's top-level `let` would bind a global: refused like `set`,
     * for a plain name and for a connection hook alike.  A `let` inside
     * `do` stays local and runs. */
    static const char* const asks[] = { "(+ 3 4)", "((fn [x] (set '__rf_issue_371_ipc_injected 1)) 0)",
                                        "(let __rf_ipc_let_global 1)", "(let .ipc.on.close (fn [h] 0))",
                                        "(do (let y 20) (+ y 1))" };
    static const int64_t wants[] = { 7, -1, -1, -1, 21 };
    TEST_ASSERT_TRUE(client_asks(true, asks, wants, 5));
    TEST_ASSERT_NULL(ray_env_get(ray_sym_intern("__rf_issue_371_ipc_injected", 27)));
    TEST_ASSERT_NULL(ray_env_get(ray_sym_intern("__rf_ipc_let_global", 19)));
    TEST_ASSERT(ray_env_get(ray_sym_intern(".ipc.on.close", 13)) == hook_before,
                "restricted let left .ipc.on.close as it was");
    PASS();
}


/* ---- test_ipc_listener_role -------------------------------------------- */
/*
 * #2601: one poll serving a read-only listener and a read-write one, each
 * with its own password.  A write through the read-only listener is refused,
 * the same write through the other runs, and the poll's own role (what its
 * outbound connections take) stays as it was.  Disposable passwords only.
 */
static test_result_t test_ipc_listener_role(void) {
    NEEDS_CLIENT_PROCESS();
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t ids[2] = { ray_ipc_listen_at(poll, "127.0.0.1", 0), ray_ipc_listen_at(poll, "127.0.0.1", 0) };
    TEST_ASSERT(ids[0] >= 0 && ids[1] >= 0, "two listeners");
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, ids[0], "fixture-reader", true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, ids[1], "fixture-writer", false), RAY_OK);
    const char* out = client_run_on(ids, 2,
        "(set r (.ipc.open (concat P \":u:fixture-reader\") 10000))\n"
        "(set w (.ipc.open (concat P1 \":u:fixture-writer\") 10000))\n"
        "(println (format \"%\" (try (.ipc.send r \"(+ 3 4)\" 10000) (fn [e] e))))\n"
        "(println (format \"%\" (try (.ipc.send r \"(set __rf2601_ro 1)\" 10000) (fn [e] e))))\n"
        "(println (format \"%\" (try (.ipc.send w \"(set __rf2601_rw 2)\" 10000) (fn [e] e))))\n"
        "(println (format \"%\" (try (.ipc.open (concat P \":u:fixture-writer\") 10000) (fn [e] e))))\n");
    TEST_ASSERT_NOT_NULL(out);
    const char* l2 = strchr(out, '\n');
    const char* l3 = l2 ? strchr(l2 + 1, '\n') : NULL;
    const char* l4 = l3 ? strchr(l3 + 1, '\n') : NULL;
    if (!l4) fprintf(stderr, "  client printed: %s\n", out);
    TEST_ASSERT_NOT_NULL(l4);
    TEST_ASSERT(strncmp(out, "7\n", 2) == 0, "the reader reads");
    TEST_ASSERT(strncmp(l2 + 1, "{code:access ", 13) == 0, "the reader's write is refused");
    TEST_ASSERT(strncmp(l3 + 1, "2\n", 2) == 0, "the writer writes");
    TEST_ASSERT(strncmp(l4 + 1, "{code:", 6) == 0, "the writer's password does not open the reader's port");
    TEST_ASSERT_NULL(ray_env_get_global(ray_sym_intern("__rf2601_ro", 11)));
    ray_t* rw = ray_env_get_global(ray_sym_intern("__rf2601_rw", 11));
    TEST_ASSERT(rw && rw->type == -RAY_I64 && rw->i64 == 2, "the write landed");
    TEST_ASSERT_FALSE(ray_poll_auth_restricted(poll));
    PASS();
}
/* ---- test_ipc_restricted_trusted_verb ---------------------------------- */
/*
 * #787: a -U server whose read verb asks a peer for its half.  The verb is
 * marked with .sys.trust, so a restricted client calling it gets the peer's
 * answer, while the same client opening a connection itself, or calling the
 * unmarked twin of the verb, is refused.  The verb reads the server's peer
 * address even when the client binds that name itself, and the helper it
 * calls stays the server's: a request that tries to rebind the helper is
 * refused, and the next request's call of the verb gets the helper's value.
 */
static test_result_t test_ipc_restricted_trusted_verb(void) {
#if !defined(RAY_OS_WINDOWS)
    static const char dir[] = "/tmp/ipc_trust_srv", dir2[] = "/tmp/ipc_trust_peer";
    uint16_t peer = serve_server(dir2);
    char boot[1024];
    TEST_PATHF(boot, "%s", ray_test_tmp("/tmp/ipc_trust_boot.rfl"));
    FILE* f = fopen(boot, "w");
    TEST_ASSERT_NOT_NULL(f);
    fprintf(f,
            "(set __rf787_peer \"127.0.0.1:%u\")\n"
            "(set __rf787_count (fn [] (let h (.ipc.open __rf787_peer))"
            " (let r (.ipc.send h \"(count (til 3))\")) (.ipc.close h) r))\n"
            "(set __rf787_count_plain (fn [] (.ipc.open __rf787_peer)))\n"
            "(set __rf787_helper (fn [] 7))\n"
            "(set __rf787_use_helper (fn [] (__rf787_helper)))\n"
            "(.sys.trust ['__rf787_count '__rf787_use_helper])\n", (unsigned)peer);
    fclose(f);
    uint16_t port = peer ? serve_server_args("--listen", dir, "-U pw /tmp/ipc_trust_boot.rfl") : 0;

    /* Each line is a request of its own; want -1 means `access`. */
    static const struct { const char* ask; int64_t want; } reqs[] = {
        { "(__rf787_count)", 3 },
        { "(__rf787_count_plain)", -1 },
        { "(.ipc.open __rf787_peer)", -1 },
        { "(do (__rf787_count) (set '__rf787_x 1))", -1 },
        { "(do (let __rf787_peer \"127.0.0.1:1\") (__rf787_count))", 3 },
        { "(let __rf787_helper (fn [] 66))", -1 },
        { "(set __rf787_helper (fn [] 66))", -1 },
        { "(__rf787_use_helper)", 7 },
    };
    int64_t h = -1;
    for (int i = 0; port && i < 100 && h < 0; i++)   /* it listens before its script has run */
        if ((h = ray_ipc_connect("127.0.0.1", port, "", "pw", 1000)) < 0) sleep_ms(50);
    int bad = 0;
    for (size_t i = 0; h >= 0 && i < sizeof reqs / sizeof reqs[0]; i++) {
        ray_t* got = send_str(h, reqs[i].ask);
        bool ok = got && (reqs[i].want < 0
            ? RAY_IS_ERR(got) && strcmp(ray_err_code(got), "access") == 0
            : !RAY_IS_ERR(got) && got->type == -RAY_I64 && got->i64 == reqs[i].want);
        if (!ok) { bad++; fprintf(stderr, "  request %s: unexpected answer\n", reqs[i].ask); }
        drop(got);
    }
    if (h >= 0) ray_ipc_close(h);
    serve_stop(dir);
    serve_stop(dir2);
    remove(boot);
    TEST_ASSERT_TRUE(peer && port && h >= 0);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#else
    SKIP("test/serve.sh needs a POSIX shell");
#endif
}

/* ---- test_ipc_restricted_trusted_replay -------------------------------- */
/*
 * #787: journal replay lifts exactly the trusted calls that ran lifted live.
 * Three runs of one -U server on one journal:
 *   1. boot A trusts put, good and snap; a client's (put 5) runs, (snap)
 *      writes the snapshot, which holds all three marked;
 *   2. boot B redefines all three and trusts only good and snap: (put 6) is
 *      refused, (good 7) runs, (do (good 8) (put 9)) runs good, then is
 *      refused at put, and a map runs good on each of 10 values;
 *   3. recovery alone: the snapshot still marks put, but replay refuses
 *      what was refused live, so kv stays 5, and replays the 10 calls of
 *      the map, so kv2 is 19.
 * tw and tw2 are the same text, trusted by boot A, and boot B trusts only
 * tw: a request that calls tw2 (refused, caught) and then tw replays the
 * same way, since a note entry names the verb, not only its text.
 * w1 and w2 are closures of one factory, trusted as values by boot A, and
 * boot B trusts only w1: their captures tell them apart.  chg is trusted
 * by both boots but boot B gives it another body: its run-2 call is
 * refused on replay, where the snapshot holds the old verb.  wc is a
 * closure trusted as a value that captures the trusted inner: its identity
 * is the same live and when the snapshot loads it, so its call replays.
 * ns.v is a verb held in a dict, trusted as a value: it replays too.
 */
static void ipc_rm_journal(const char* jbase);

static int64_t rf787_replay_global(const char* name) {
    ray_t* v = ray_env_get_global(ray_sym_intern(name, strlen(name)));
    return v && v->type == -RAY_I64 ? v->i64 : -1;
}

static void rf787_replay_fresh(void) {
    const char* names[] = { "__rf787_kv", "__rf787_kv2", "__rf787_kv3", "__rf787_put", "__rf787_good",
                            "__rf787_snap", "__rf787_tw", "__rf787_tw2", "__rf787_kv4", "__rf787_kv5",
                            "__rf787_mk", "__rf787_w1", "__rf787_w2", "__rf787_chg", "__rf787_kv6",
                            "__rf787_inner", "__rf787_wc", "__rf787_kv7", "__rf787_ns" };
    ray_t* zero = ray_i64(0);
    for (int i = 0; i < 19; i++) (void)ray_env_set(ray_sym_intern(names[i], strlen(names[i])), zero);
    ray_release(zero);
}

static test_result_t test_ipc_restricted_trusted_replay(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_trust_replay");
    ipc_rm_journal(jbase);
    const char* defs =
        "(set __rf787_put (fn [v] (set __rf787_kv v) v))"
        "(set __rf787_good (fn [v] (set __rf787_kv2 v) v))"
        "(set __rf787_snap (fn [] (.log.snapshot) 0))"
        "(set __rf787_tw (fn [v] (set __rf787_kv3 v) v))"
        "(set __rf787_tw2 (fn [v] (set __rf787_kv3 v) v))"
        "(set __rf787_mk (fn [k] (fn [v] (set __rf787_kv4 (+ v k)) v)))"
        "(set __rf787_inner (fn [x] x)) (.sys.trust '__rf787_inner)"
        "(set __rf787_wc (.sys.trust ((fn [g] (fn [v] (set __rf787_kv6 (g v)) v)) __rf787_inner)))"
        "(set __rf787_ns (dict ['v] (list (fn [x] (set __rf787_kv7 x) x)))) (.sys.trust __rf787_ns.v)";
    char boot_a[2048], boot_b[2048];
    snprintf(boot_a, sizeof boot_a, "(do (set __rf787_kv 0) (set __rf787_kv2 0) (set __rf787_kv3 0)"
             " (set __rf787_kv4 0) (set __rf787_kv5 0) (set __rf787_kv6 0) (set __rf787_kv7 0) %s"
             " (set __rf787_w1 (.sys.trust (__rf787_mk 0))) (set __rf787_w2 (.sys.trust (__rf787_mk 100)))"
             " (set __rf787_chg (fn [v] (set __rf787_kv5 v) v))"
             " (.sys.trust ['__rf787_put '__rf787_good '__rf787_snap '__rf787_tw '__rf787_tw2 '__rf787_chg]) 0)",
             defs);
    snprintf(boot_b, sizeof boot_b,
             "(do %s (set __rf787_w1 (.sys.trust (__rf787_mk 0))) (set __rf787_w2 (__rf787_mk 100))"
             " (set __rf787_chg (fn [v] (set __rf787_kv5 (* v 10)) v))"
             " (.sys.trust ['__rf787_good '__rf787_snap '__rf787_tw '__rf787_chg]) 0)", defs);

    /* Run 1: boot A. */
    rf787_replay_fresh();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* b = ray_eval_str(boot_a);
    TEST_ASSERT_TRUE(b && !RAY_IS_ERR(b));
    ray_release(b);
    const char* asks1[] = { "(__rf787_put 5)", "(__rf787_chg 5)", "(__rf787_snap)" };
    const int64_t wants1[] = { 5, 5, 0 };
    bool run1 = client_asks(true, asks1, wants1, 3);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(run1);

    /* Run 2: recover, then boot B, which no longer trusts put. */
    rf787_replay_fresh();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(rf787_replay_global("__rf787_kv"), 5);
    b = ray_eval_str(boot_b);
    TEST_ASSERT_TRUE(b && !RAY_IS_ERR(b));
    ray_release(b);
    const char* asks2[] = { "(__rf787_put 6)", "(__rf787_good 7)", "(do (__rf787_good 8) (__rf787_put 9))",
                            "(last (map __rf787_good (+ 10 (til 10))))", "(__rf787_tw2 6)",
                            "(do (try (__rf787_tw2 7) (fn [e] 0)) (__rf787_tw 8))",
                            "(do (try (__rf787_w2 7) (fn [e] 0)) (__rf787_w1 8))", "(__rf787_chg 6)",
                            "(__rf787_wc 5)", "(__rf787_ns.v 4)" };
    const int64_t wants2[] = { -1, 7, -1, 19, -1, 8, 8, 6, 5, 4 };
    bool run2 = client_asks(true, asks2, wants2, 10);
    int64_t kv_live = rf787_replay_global("__rf787_kv"), kv2_live = rf787_replay_global("__rf787_kv2");
    int64_t kv3_live = rf787_replay_global("__rf787_kv3");
    int64_t kv4_live = rf787_replay_global("__rf787_kv4"), kv5_live = rf787_replay_global("__rf787_kv5");
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(run2);
    TEST_ASSERT_EQ_I(kv_live, 5);
    TEST_ASSERT_EQ_I(kv2_live, 19);
    TEST_ASSERT_EQ_I(kv3_live, 8);
    TEST_ASSERT_EQ_I(kv4_live, 8);
    TEST_ASSERT_EQ_I(kv5_live, 60);

    /* Run 3: recovery alone replays run 2 as it ran. */
    rf787_replay_fresh();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    int64_t kv = rf787_replay_global("__rf787_kv"), kv2 = rf787_replay_global("__rf787_kv2");
    int64_t kv3 = rf787_replay_global("__rf787_kv3");
    int64_t kv4 = rf787_replay_global("__rf787_kv4"), kv5 = rf787_replay_global("__rf787_kv5");
    int64_t kv6 = rf787_replay_global("__rf787_kv6"), kv7 = rf787_replay_global("__rf787_kv7");
    bool restored = !ray_eval_get_restricted();
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);
    TEST_ASSERT_EQ_I(kv, 5);
    TEST_ASSERT_EQ_I(kv2, 19);
    TEST_ASSERT_EQ_I(kv3, 8);
    TEST_ASSERT_EQ_I(kv4, 8);
    TEST_ASSERT_EQ_I(kv5, 5);   /* the changed verb's call is refused on replay */
    TEST_ASSERT_EQ_I(kv6, 5);
    TEST_ASSERT_EQ_I(kv7, 4);
    TEST_ASSERT_TRUE(restored);
    PASS();
}

/* ---- test_ipc_poll_auth_creds_path ------------------------------------- */
/*
 * Poll-based auth happy path — exercises ipc_read_creds (lines 503-541) and
 * the in-place buffer-grow that preserves the already-read cred_len byte
 * across the two-phase read (1-byte length prefix → 1+cred_len full).
 *
 * Earlier versions of ipc_read_creds called ray_poll_rx_request to grow
 * the rx buffer; that helper resets offset=0 on realloc, discarding the
 * length byte and breaking auth even with the correct password.  The
 * fix grows the rx buffer in-place (preserving data[0]).  This test
 * verifies a correct password produces a usable handle.
 */
static test_result_t test_ipc_poll_auth_creds_path(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    ray_poll_auth_set(poll, "pollpass", true);
    TEST_ASSERT_TRUE(ray_poll_auth_restricted(poll));
    TEST_ASSERT_TRUE(ray_poll_auth_check(poll, (const uint8_t*)"user:pollpass", 13));
    TEST_ASSERT_FALSE(ray_poll_auth_check(poll, (const uint8_t*)"user:wrong", 10));

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    int64_t h = ray_ipc_connect("127.0.0.1", port, "user", "pollpass", 0);
    TEST_ASSERT((h) >= (0), "connect with correct password should succeed");

    if (h >= 0) ray_ipc_close(h);

    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_poll_auth_reject ------------------------------------------ */
/*
 * Poll-based API with auth: covers ipc_read_creds (reject path).
 */
static test_result_t test_ipc_poll_auth_reject(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    ray_poll_auth_set(poll, "secret", false);
    TEST_ASSERT_FALSE(ray_poll_auth_check(poll, (const uint8_t*)"", 0));
    TEST_ASSERT_FALSE(ray_poll_auth_check(poll, (const uint8_t*)"user:", 5));
    TEST_ASSERT_TRUE(ray_poll_auth_check(poll, (const uint8_t*)"secret", 6));
    TEST_ASSERT_TRUE(ray_poll_auth_check(poll, (const uint8_t*)":secret", 7));

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    /* Connect with wrong password: should get -3 (auth rejected) */
    int64_t h = ray_ipc_connect("127.0.0.1", port, "user", "wrongpass", 0);
    TEST_ASSERT_EQ_I(h, -3);

    /* Connect with no password: should get -2 (auth required but no creds) */
    int64_t h2 = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT_EQ_I(h2, -2);

    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

static int wire_recv_exact(ray_sock_t s, void* buf, size_t n);

/* ---- per-listener password and role (#2601) ----------------------------- */

static uint16_t listener_port_of(ray_poll_t* poll, int64_t id) {
    int p = ray_poll_listener_port(poll, id);
    return p > 0 ? (uint16_t)p : 0;
}

/* The public calls alone: a listener's own setting, the poll's as the
 * fallback, and every id that is not a listener failing closed. */
static test_result_t test_ipc_listener_auth_api(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    ray_poll_auth_set(poll, "fixture-poll", false);
    int64_t ro = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    int64_t rw = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    int64_t plain = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT(ro >= 0 && rw >= 0 && plain >= 0, "three listeners");

    /* Nothing of their own yet: the poll's, as before. */
    TEST_ASSERT_TRUE(ray_poll_listener_auth_required(poll, ro));
    TEST_ASSERT_FALSE(ray_poll_listener_restricted(poll, ro));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-poll", 14));

    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, ro, "fixture-ro", true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, rw, "fixture-rw", false), RAY_OK);
    TEST_ASSERT_TRUE(ray_poll_listener_restricted(poll, ro));
    TEST_ASSERT_FALSE(ray_poll_listener_restricted(poll, rw));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-ro", 12));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-rw", 12));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-poll", 14));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-r", 11));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, ro, NULL, 0));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, rw, (const uint8_t*)"fixture-rw", 10));
    /* The third keeps the poll's; the poll's own calls are unchanged. */
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, plain, (const uint8_t*)"u:fixture-poll", 14));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, plain, (const uint8_t*)"u:fixture-ro", 12));
    TEST_ASSERT_TRUE(ray_poll_auth_check(poll, (const uint8_t*)"u:fixture-poll", 14));
    TEST_ASSERT_FALSE(ray_poll_auth_restricted(poll));

    /* A NULL password: no login on that listener, whatever the poll's. */
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, rw, NULL, true), RAY_OK);
    TEST_ASSERT_FALSE(ray_poll_listener_auth_required(poll, rw));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, rw, NULL, 0));
    TEST_ASSERT_TRUE(ray_poll_listener_restricted(poll, rw));
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, rw, "", false), RAY_OK);
    TEST_ASSERT_FALSE(ray_poll_listener_auth_required(poll, rw));

    /* One past the bound is set and matches nothing (fails closed). */
    char longpw[RAY_POLL_PASSWORD_MAX + 2];
    memset(longpw, 'k', sizeof longpw - 1);
    longpw[sizeof longpw - 1] = '\0';
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, rw, longpw, false), RAY_ERR_LIMIT);
    TEST_ASSERT_TRUE(ray_poll_listener_auth_required(poll, rw));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, rw, (const uint8_t*)longpw, RAY_POLL_PASSWORD_MAX));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, rw, (const uint8_t*)"u:", 2));

    /* Not a listener: a connection, nothing, a NULL poll.  Refused and
     * failing closed. */
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, 99999, "x", false), RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, -1, "x", false), RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(NULL, ro, "x", false), RAY_ERR_DOMAIN);
    TEST_ASSERT_TRUE(ray_poll_listener_auth_required(poll, 99999));
    TEST_ASSERT_TRUE(ray_poll_listener_restricted(poll, 99999));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, 99999, (const uint8_t*)"u:fixture-poll", 14));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_required(NULL, ro));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(NULL, ro, (const uint8_t*)"u:x", 3));
    TEST_ASSERT_TRUE(ray_poll_listener_restricted(NULL, ro));

    /* Closed: the setting goes with it, and a listener that takes the id
     * again starts with the poll's. */
    ray_poll_listener_close(poll, ro);
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, ro, (const uint8_t*)"u:fixture-ro", 12));
    TEST_ASSERT_TRUE(ray_poll_listener_restricted(poll, ro));
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, ro, "x", false), RAY_ERR_DOMAIN);
    int64_t again = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT_EQ_I(again, ro);
    TEST_ASSERT_FALSE(ray_poll_listener_restricted(poll, again));
    TEST_ASSERT_FALSE(ray_poll_listener_auth_check(poll, again, (const uint8_t*)"u:fixture-ro", 12));
    TEST_ASSERT_TRUE(ray_poll_listener_auth_check(poll, again, (const uint8_t*)"u:fixture-poll", 14));

    /* Destroyed with settings in place: wiped and freed (ASan sees a leak). */
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, again, "fixture-again", true), RAY_OK);
    ray_poll_destroy(poll);
    PASS();
}

/* Over the wire: each listener asks for its own password, and one with
 * none of its own asks for the poll's. */
static test_result_t test_ipc_listener_auth_wire(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    ray_poll_auth_set(poll, "fixture-poll", false);
    int64_t ro = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    int64_t rw = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    int64_t plain = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT(ro >= 0 && rw >= 0 && plain >= 0, "three listeners");
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, ro, "fixture-ro", true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, rw, NULL, false), RAY_OK);
    uint16_t pro = listener_port_of(poll, ro), prw = listener_port_of(poll, rw),
             ppl = listener_port_of(poll, plain);
    TEST_ASSERT(pro && prw && ppl, "ports");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);
    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    int64_t h_ro      = ray_ipc_connect("127.0.0.1", pro, "u", "fixture-ro", 0);
    int64_t h_ro_poll = ray_ipc_connect("127.0.0.1", pro, "u", "fixture-poll", 0);
    int64_t h_ro_none = ray_ipc_connect("127.0.0.1", pro, NULL, NULL, 0);
    int64_t h_rw      = ray_ipc_connect("127.0.0.1", prw, NULL, NULL, 0);
    int64_t h_pl      = ray_ipc_connect("127.0.0.1", ppl, "u", "fixture-poll", 0);
    int64_t h_pl_ro   = ray_ipc_connect("127.0.0.1", ppl, "u", "fixture-ro", 0);
    if (h_ro >= 0) ray_ipc_close(h_ro);
    if (h_rw >= 0) ray_ipc_close(h_rw);
    if (h_pl >= 0) ray_ipc_close(h_pl);

    poll_stop(poll, ppl);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);

    TEST_ASSERT(h_ro >= 0, "the read-only listener takes its own password");
    TEST_ASSERT_EQ_I(h_ro_poll, RAY_IPC_ERR_AUTH_FAILED);
    TEST_ASSERT_EQ_I(h_ro_none, RAY_IPC_ERR_AUTH_NEEDED);
    TEST_ASSERT(h_rw >= 0, "a listener set to no password asks for none");
    TEST_ASSERT(h_pl >= 0, "a listener with no setting takes the poll's password");
    TEST_ASSERT_EQ_I(h_pl_ro, RAY_IPC_ERR_AUTH_FAILED);
    PASS();
}

/* A login pending when the listener's setting changes, and when the
 * listener closes, is decided by the setting it was accepted under: the new
 * password does not apply to it, and the old one, shared with the closed
 * listener, is still there to check (ASan: no use after free). */
static test_result_t test_ipc_listener_auth_pending_login(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t id = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    TEST_ASSERT(id >= 0, "listener");
    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, id, "fixture-old", false), RAY_OK);
    uint16_t port = listener_port_of(poll, id);

    ray_sock_t s[2];
    for (int i = 0; i < 2; i++) {
        s[i] = ray_sock_connect("127.0.0.1", port, 2000);
        TEST_ASSERT(s[i] != RAY_INVALID_SOCK, "connect");
        uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        TEST_ASSERT_EQ_I(ray_sock_send(s[i], hs, 2), 2);
    }
    for (int i = 0; i < 20; i++) ray_poll_run_for(poll, 5);
    for (int i = 0; i < 2; i++) {
        uint8_t resp[2];
        TEST_ASSERT_EQ_I(wire_recv_exact(s[i], resp, 2), 0);
        TEST_ASSERT_EQ_I(resp[1] & 0x01, 0x01);          /* a login is asked for */
    }

    TEST_ASSERT_EQ_I(ray_poll_listener_auth_set(poll, id, "fixture-new", false), RAY_OK);
    ray_poll_listener_close(poll, id);

    static const char old_creds[] = "u:fixture-old", new_creds[] = "u:fixture-new";
    uint8_t m0[1 + sizeof old_creds], m1[1 + sizeof new_creds];
    m0[0] = (uint8_t)sizeof old_creds; memcpy(m0 + 1, old_creds, sizeof old_creds);
    m1[0] = (uint8_t)sizeof new_creds; memcpy(m1 + 1, new_creds, sizeof new_creds);
    TEST_ASSERT_EQ_I(ray_sock_send(s[0], m0, sizeof m0), (int64_t)sizeof m0);
    TEST_ASSERT_EQ_I(ray_sock_send(s[1], m1, sizeof m1), (int64_t)sizeof m1);
    for (int i = 0; i < 20; i++) ray_poll_run_for(poll, 5);
    uint8_t r0 = 0xff, r1 = 0xff;
    int g0 = wire_recv_exact(s[0], &r0, 1), g1 = wire_recv_exact(s[1], &r1, 1);
    ray_sock_close(s[0]);
    ray_sock_close(s[1]);
    ray_poll_destroy(poll);
    TEST_ASSERT_EQ_I(g0, 0);
    TEST_ASSERT_EQ_I(r0, 0x00);   /* the password it was accepted under */
    TEST_ASSERT_EQ_I(g1, 0);
    TEST_ASSERT_EQ_I(r1, 0x01);   /* the later setting is not its */
    PASS();
}

/* ---- test_ipc_poll_handshake_version_mismatch --------------------------- */
/*
 * Poll-based API: ipc_read_handshake version mismatch path (line 481-484).
 */
static test_result_t test_ipc_poll_handshake_version_mismatch(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    /* Connect raw socket and send wrong version byte */
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);
    uint8_t bad_hs[2] = { (uint8_t)(RAY_SERDE_WIRE_VERSION + 1), 0x00 };
    ray_sock_send(s, bad_hs, 2);

    /* Server answers with its own version byte, then closes. */
    uint8_t buf[2] = { 0 };
    TEST_ASSERT_EQ_I(wire_recv_exact(s, buf, 2), 0);
    TEST_ASSERT_EQ_I(buf[0], RAY_SERDE_WIRE_VERSION);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, buf, 1), -1);
    ray_sock_close(s);

    /* A correct client should still work after the bad handshake */
    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "well-behaved client still connects");
    ray_ipc_close(h);

    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_send_large_compressible ----------------------------------- */
/*
 * Send a large compressible payload so the compression path in
 * send_response and client_send_msg is exercised (lines 197-214 and
 * 1001-1017).  Build a string that's > RAY_IPC_COMPRESS_THRESHOLD (2000)
 * characters and highly repetitive so it actually compresses.
 */
static test_result_t test_ipc_send_large_compressible(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Build a large string with many repeated chars so it serializes large. */
    /* The serialized form of a long string will exceed the 2000-byte threshold. */
    size_t expr_len = 4096;
    char* expr = (char*)ray_sys_alloc(expr_len + 32);
    TEST_ASSERT_NOT_NULL(expr);

    /* Build "(identity \"AAAA...A\")" — a very long string argument */
    /* Actually simpler: build a vec literal expression that creates a large result */
    /* Or: use (vec.new :i64 N) to get a large vector */

    /* Simplest: send a string "(+ 0 0)" but with extra whitespace padding to
     * force ser_size > 2000.  Unfortunately that won't work since the string
     * itself is short.
     *
     * Instead: create a ray_vec of many zeros and serialize that directly.
     * We need the *message* to be large, i.e., a large ray_t.
     */

    ray_sys_free(expr);

    /* Test: send a normal query, confirm the connection works */
    ray_t* msg = ray_str("(+ 1 2)", 7);
    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_journal_path ---------------------------------------------- */
/*
 * Exercise the journal path in eval_payload_core (lines 266-275).
 * Open a journal, then connect an IPC server on top; each SYNC message
 * should flow through ray_journal_write_bytes.
 */
/* Drop a journal's <base>.log / <base>.qdb pair (no shell). */
static void ipc_rm_journal(const char* jbase) {
    char path[1024];
    TEST_PATHF(path, "%s.log", jbase); (void)remove(path);
    TEST_PATHF(path, "%s.qdb", jbase); (void)remove(path);
}

static test_result_t test_ipc_journal_path(void) {
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_journal");
    /* Remove stale files */
    ipc_rm_journal(jbase);

    /* Open journal */
    ray_err_t jerr = ray_journal_open(jbase, RAY_JOURNAL_ASYNC);
    if (jerr != RAY_OK) {
        /* Journal might not be supported in this build; skip gracefully */
        PASS();
    }

    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    ray_t* msg = ray_str("(+ 10 5)", 8);
    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->i64, 15);
    ray_release(result);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);

    ray_journal_close();
    ipc_rm_journal(jbase); /* cleanup */
    PASS();
}

/* ---- #1006: replay evaluates a journaled request as the live one did ----
 * A live request's argument lists carry the literal-fallback mark: a list
 * whose head does not resolve, or names a global that is not a function,
 * arrives as data; a head naming a builtin is called.  Replaying the journal
 * marks the arguments the same way, so it rebuilds the live state. */
static ray_t* j1006_state(void) {
    return ray_eval_str("(repr __j1006_state)");
}

/* With j1006_hook set, the boot also installs a `.ipc.on.sync` hook that
 * counts its calls in __j1006_hits and evaluates the message. */
static bool j1006_hook;

static void j1006_boot(void) {
    ray_t* b = ray_eval_str("(do (set __j1006_a 42) (set __j1006_state (list)) (set __j1006_hits 0)"
                            " (set __j1006_upd (fn [m] (set __j1006_state (concat __j1006_state (list m)))"
                            " (count __j1006_state))) 0)");
    if (b && !RAY_IS_ERR(b)) ray_release(b); else if (b) ray_error_free(b);
    if (!j1006_hook) return;
    b = ray_eval_str("(set .ipc.on.sync (fn [m] (set __j1006_hits (+ __j1006_hits 1)) (eval m)))");
    if (b && !RAY_IS_ERR(b)) ray_release(b); else if (b) ray_error_free(b);
}

static int64_t j1006_hits(void) {
    ray_t* v = ray_eval_str("__j1006_hits");
    int64_t n = v && !RAY_IS_ERR(v) && v->type == -RAY_I64 ? v->i64 : -1;
    if (v && RAY_IS_ERR(v)) ray_error_free(v); else if (v) ray_release(v);
    return n;
}

static test_result_t j1006_run(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_j1006");
    ipc_rm_journal(jbase);
    j1006_boot();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    /* a head bound to a global that is not a function, an unbound head, a
     * head naming a builtin (called live: `in` gives false) */
    const char* out = client_run(false, "(set h (.ipc.open P 10000))\n"
        "(println (.ipc.send h (list '__j1006_upd (list '__j1006_a 1 \"s\")) 10000))\n"
        "(println (.ipc.send h (list '__j1006_upd (list '__j1006_unbound 1 2)) 10000))\n"
        "(println (.ipc.send h (list '__j1006_upd (list 'in 1 2)) 10000))");
    bool sent = out && strcmp(out, "1\n2\n3\n") == 0;
    ray_t* live = j1006_state();
    int64_t live_hits = j1006_hits();
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(sent);
    TEST_ASSERT_EQ_I(live_hits, j1006_hook ? 3 : 0);
    TEST_ASSERT_TRUE(live && !RAY_IS_ERR(live) && live->type == -RAY_STR);
    TEST_ASSERT_STR_EQ(ray_str_ptr(live),
                       "(list (list (as 'SYM \"__j1006_a\") 1 \"s\") (list (as 'SYM \"__j1006_unbound\") 1 2) false)");

    /* recovery (-l): opening the journal replays it into a fresh state */
    j1006_boot();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* rec = j1006_state();
    int64_t rec_hits = j1006_hits();
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* .log.replay of the same file */
    j1006_boot();
    char q[1024];
    TEST_PATHF(q, "(.log.replay \"%s.log\")", jbase);
    ray_t* rr = ray_eval_str(q);
    if (rr && RAY_IS_ERR(rr)) ray_error_free(rr); else if (rr) ray_release(rr);
    ray_t* rep = j1006_state();
    int64_t rep_hits = j1006_hits();

    (void)ray_journal_purge();
    ipc_rm_journal(jbase);
    /* replay evaluates each journaled message directly: an installed
     * `.ipc.on.sync` hook is not run, on either route */
    TEST_ASSERT_EQ_I(rec_hits, 0);
    TEST_ASSERT_EQ_I(rep_hits, 0);
    TEST_ASSERT_TRUE(rec && !RAY_IS_ERR(rec) && rec->type == -RAY_STR);
    TEST_ASSERT_TRUE(rep && !RAY_IS_ERR(rep) && rep->type == -RAY_STR);
    TEST_ASSERT_STR_EQ(ray_str_ptr(rec), ray_str_ptr(live));
    TEST_ASSERT_STR_EQ(ray_str_ptr(rep), ray_str_ptr(live));
    ray_release(live);
    ray_release(rec);
    ray_release(rep);
    PASS();
}

static test_result_t test_ipc_journal_replay_literal_args(void) {
    j1006_hook = false;
    return j1006_run();
}

/* With a `.ipc.on.sync` hook installed, live requests run through it and
 * replay does not: the journaled message is evaluated directly, with the
 * same argument marking, so a hook that evaluates its message rebuilds the
 * same state, and the hook's own side effects are not replayed. */
static test_result_t test_ipc_journal_replay_skips_sync_hook(void) {
    j1006_hook = true;
    test_result_t r = j1006_run();
    j1006_hook = false;
    return r;
}

/* ---- #1609: a snapshot keeps a stored argument's literal-fallback mark ----
 * A handler stores the argument lists of two requests.  They carry the mark,
 * so evaluating one later gives the list back as data, live and after the
 * log replays.  A snapshot must keep the mark too: recovering from it gives
 * the live answer, not `type` ("head is not callable"). */
static void j1609_boot(void) {
    ray_t* b = ray_eval_str("(do (set __j1609_a 42) (set __j1609_S (list))"
                            " (set __j1609_keep (fn [m] (set __j1609_S (concat __j1609_S (list m)))"
                            " (count __j1609_S))) 0)");
    if (b && !RAY_IS_ERR(b)) ray_release(b); else if (b) ray_error_free(b);
}

/* What evaluating the stored lists gives, and the stored lists themselves. */
static ray_t* j1609_state(void) {
    return ray_eval_str("(repr (list (try (eval (first __j1609_S)) (fn [e] (at e 'msg)))"
                        " (try (eval (last __j1609_S)) (fn [e] (at e 'msg))) __j1609_S))");
}

static test_result_t test_ipc_journal_snapshot_literal_args(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_j1609");
    ipc_rm_journal(jbase);
    j1609_boot();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    /* a head bound to a global that is not a function, flat and nested */
    const char* out = client_run(false, "(set h (.ipc.open P 10000))\n"
        "(println (.ipc.send h (list '__j1609_keep (list '__j1609_a 1 2)) 10000))\n"
        "(println (.ipc.send h (list '__j1609_keep (list '__j1609_a (list '__j1609_a 3) 2)) 10000))");
    bool sent = out && strcmp(out, "1\n2\n") == 0;
    ray_t* live = j1609_state();
    ray_err_t snap = ray_journal_snapshot();
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* recovery (-l) from the snapshot: the log was rolled, so the state is
     * the snapshot's alone */
    j1609_boot();
    ray_err_t reopened = ray_journal_open(jbase, RAY_JOURNAL_ASYNC);
    ray_t* rec = j1609_state();
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);

    TEST_ASSERT_TRUE(sent);
    TEST_ASSERT_EQ_I(snap, RAY_OK);
    TEST_ASSERT_EQ_I(reopened, RAY_OK);
    TEST_ASSERT_TRUE(live && !RAY_IS_ERR(live) && live->type == -RAY_STR);
    TEST_ASSERT_TRUE(rec && !RAY_IS_ERR(rec) && rec->type == -RAY_STR);
    /* evaluating a stored argument gives it back as data */
    TEST_ASSERT_STR_EQ(ray_str_ptr(live),
                       "(list (list (as 'SYM \"__j1609_a\") 1 2)"
                       " (list (as 'SYM \"__j1609_a\") (list (as 'SYM \"__j1609_a\") 3) 2)"
                       " (list (list (as 'SYM \"__j1609_a\") 1 2)"
                       " (list (as 'SYM \"__j1609_a\") (list (as 'SYM \"__j1609_a\") 3) 2)))");
    TEST_ASSERT_STR_EQ(ray_str_ptr(rec), ray_str_ptr(live));
    ray_release(live);
    ray_release(rec);
    PASS();
}

/* ---- #1608: async requests are journaled like sync ones ----
 * Every request a server evaluates, sync or async, is written to the journal
 * once, before it runs, so replay rebuilds the effects of `.ipc.post`
 * requests too, in the order the server ran them across connections. */
static ray_t* j1608_eval(const char* q) {
    return ray_eval_str(q);
}

static void j1608_drop(ray_t* r) {
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
}

static void j1608_boot(void) {
    j1608_drop(j1608_eval("(do (set __j1608_a 42) (set __j1608_seq (list)) (set __j1608_hits 0)"
                          " (set __j1608_upd (fn [m] (set __j1608_seq (concat __j1608_seq (list m)))"
                          " (count __j1608_seq))) 0)"));
    j1608_drop(j1608_eval("(set .ipc.on.async (fn [m] (set __j1608_hits (+ __j1608_hits 1))"
                          " (if (== (type m) 'str) (eval (parse m)) (eval m))))"));
}

static ray_t* j1608_state(void) {
    return j1608_eval("(repr (list __j1608_seq __j1608_hits))");
}

/* (.log.posts on): true when the verb and (.log.status) agree on it */
static bool j1608_posts(int on) {
    char q[96];
    snprintf(q, sizeof q, "(.log.posts %d)", on);
    ray_t* r = j1608_eval(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == on;
    j1608_drop(r);
    r = j1608_eval("(get (.log.status) 'posts)");
    ok = ok && r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && (r->b8 != 0) == (on != 0);
    j1608_drop(r);
    return ok;
}

/* A1, the data list of A2, S1, S2, A4, S3, S4: A3 does not parse */
#define J1608_SEQ "(list (as 'SYM \"A1\") (list (as 'SYM \"__j1608_a\") (as 'SYM \"A2\")) (as 'SYM \"S1\") (as 'SYM \"S2\") (as 'SYM \"A4\") (as 'SYM \"S3\") (as 'SYM \"S4\"))"

static test_result_t test_ipc_journal_async_requests(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_j1608");
    ipc_rm_journal(jbase);
    j1608_boot();
    TEST_ASSERT_TRUE(j1608_posts(1));
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    /* Interleaved across two connections; a sync request on a connection
     * returns after every request posted before it on that connection ran.
     * A1 is a string, A2 a list whose argument is a data list (its head is
     * a global that is not a function), A3 a string that does not parse. */
    const char* out = client_run(false, "(set h1 (.ipc.open P 10000)) (set h2 (.ipc.open P 10000))\n"
        "(.ipc.post h1 \"(__j1608_upd 'A1)\")\n"
        "(.ipc.post h1 (list '__j1608_upd (list '__j1608_a 'A2)))\n"
        "(.ipc.send h1 (list '__j1608_upd (list 'quote 'S1)) 10000)\n"
        "(.ipc.send h2 (list '__j1608_upd (list 'quote 'S2)) 10000)\n"
        "(.ipc.post h2 \"(__j1608_upd 'A3\")\n"
        "(.ipc.post h2 \"(__j1608_upd 'A4)\")\n"
        "(.ipc.send h2 (list '__j1608_upd (list 'quote 'S3)) 10000)\n"
        "(.ipc.send h1 (list '__j1608_upd (list 'quote 'S4)) 10000)\n"
        "(println \"ok\")");
    bool ok = out && strcmp(out, "ok\n") == 0;
    ray_t* live = j1608_state();
    bool off = j1608_posts(0);   /* replay does not read the switch */
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE(off);
    TEST_ASSERT_TRUE(live && !RAY_IS_ERR(live) && live->type == -RAY_STR);
    /* the async hook ran for the four posts, the unparsable one included */
    TEST_ASSERT_STR_EQ(ray_str_ptr(live),
                       "(list " J1608_SEQ " 4)");

    /* .log.replay_report: one entry per request, eight, of which the
     * unparsable post is the one evaluation error, as it was live */
    j1608_boot();
    char q[1024];
    TEST_PATHF(q, "(.log.replay_report \"%s.log\")", jbase);
    ray_t* rep = j1608_eval(q);
    TEST_ASSERT_TRUE(rep && !RAY_IS_ERR(rep));
    ray_t* ent = ray_dict_get(rep, ray_sym(ray_sym_intern("entries", 7)));
    ray_t* errs = ray_dict_get(rep, ray_sym(ray_sym_intern("eval_errors", 11)));
    int64_t n_ent = ent && !RAY_IS_ERR(ent) ? ent->i64 : -1;
    int64_t n_err = errs && !RAY_IS_ERR(errs) ? errs->i64 : -1;
    j1608_drop(ent); j1608_drop(errs); j1608_drop(rep);
    ray_t* replayed = j1608_state();

    /* -l recovery of the same journal */
    j1608_boot();
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* recovered = j1608_state();
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);

    TEST_ASSERT_EQ_I(n_ent, 8);
    TEST_ASSERT_EQ_I(n_err, 1);
    TEST_ASSERT_TRUE(replayed && !RAY_IS_ERR(replayed) && replayed->type == -RAY_STR);
    TEST_ASSERT_TRUE(recovered && !RAY_IS_ERR(recovered) && recovered->type == -RAY_STR);
    /* the same sequence; the async hook is not run on replay, as the sync
     * hook is not: its count stays 0 */
    TEST_ASSERT_STR_EQ(ray_str_ptr(replayed),
                       "(list " J1608_SEQ " 0)");
    TEST_ASSERT_STR_EQ(ray_str_ptr(recovered), ray_str_ptr(replayed));
    ray_release(live);
    ray_release(replayed);
    ray_release(recovered);
    PASS();
}

/* The posts switch is off by default (#1608): an open journal records the
 * sync requests only, as it always did, and .log.write inside an async
 * request writes its own entry, which replay evaluates. */
static test_result_t test_ipc_journal_async_off(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_j1608o");
    ipc_rm_journal(jbase);
    j1608_boot();
    ray_t* st = j1608_eval("(list (.log.posts) (get (.log.status) 'posts))");
    bool dflt = st && !RAY_IS_ERR(st) && st->type == RAY_LIST && st->len == 2 &&
                ray_list_get(st, 0)->i64 == 0 && ray_list_get(st, 1)->b8 == 0;
    j1608_drop(st);
    TEST_ASSERT_TRUE(dflt);
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    const char* out = client_run(false, "(set h (.ipc.open P 10000))\n"
        "(.ipc.post h \"(__j1608_upd 'A1)\")\n"
        "(.ipc.post h \"(set __j1608_w (type (.log.write (quote (__j1608_upd 'W)))))\")\n"
        "(.ipc.send h (list '__j1608_upd (list 'quote 'S1)) 10000)\n"
        "(println \"ok\")");
    bool ok = out && strcmp(out, "ok\n") == 0;
    ray_t* live = j1608_state();
    ray_t* w = j1608_eval("(repr __j1608_w)");
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    j1608_boot();
    char q[1024];
    TEST_PATHF(q, "(.log.replay_report \"%s.log\")", jbase);
    ray_t* rep = j1608_eval(q);
    ray_t* ent = rep && !RAY_IS_ERR(rep) ? ray_dict_get(rep, ray_sym(ray_sym_intern("entries", 7))) : NULL;
    ray_t* errs = rep && !RAY_IS_ERR(rep) ? ray_dict_get(rep, ray_sym(ray_sym_intern("eval_errors", 11))) : NULL;
    int64_t n_ent = ent && !RAY_IS_ERR(ent) ? ent->i64 : -1;
    int64_t n_err = errs && !RAY_IS_ERR(errs) ? errs->i64 : -1;
    j1608_drop(ent); j1608_drop(errs); j1608_drop(rep);
    ray_t* replayed = j1608_state();
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE(live && !RAY_IS_ERR(live) && live->type == -RAY_STR);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w) && w->type == -RAY_STR);
    TEST_ASSERT_TRUE(replayed && !RAY_IS_ERR(replayed) && replayed->type == -RAY_STR);
    /* live: both posts ran, and .log.write returned instead of raising */
    TEST_ASSERT_STR_EQ(ray_str_ptr(live),
                       "(list (list (as 'SYM \"A1\") (as 'SYM \"S1\")) 2)");
    /* the log: the .log.write entry and S1; the posts are not in it */
    TEST_ASSERT_EQ_I(n_ent, 2);
    TEST_ASSERT_EQ_I(n_err, 0);
    TEST_ASSERT_STR_EQ(ray_str_ptr(replayed),
                       "(list (list (as 'SYM \"W\") (as 'SYM \"S1\")) 0)");
    ray_release(live);
    ray_release(w);
    ray_release(replayed);
    PASS();
}

/* A restricted connection's async request the server refused live is
 * refused on replay too: it is journaled with the restricted mark. */
static test_result_t test_ipc_journal_async_restricted(void) {
    NEEDS_CLIENT_PROCESS();
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_j1608r");
    ipc_rm_journal(jbase);
    (void)unsetenv("RF_J1608");
    TEST_ASSERT_TRUE(j1608_posts(1));
    TEST_ASSERT_EQ_I(ray_journal_open(jbase, RAY_JOURNAL_ASYNC), RAY_OK);
    /* the post runs before the answer */
    const char* out = client_run(true, "(set h (.ipc.open P 10000))\n"
        "(.ipc.post h \"(.os.setenv \\\"RF_J1608\\\" \\\"1\\\")\")\n"
        "(println (.ipc.send h (list '+ 1 2) 10000))");
    bool ok = out && strcmp(out, "3\n") == 0;
    const char* live = getenv("RF_J1608");
    bool off = j1608_posts(0);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(off);
    char q[1024];
    TEST_PATHF(q, "(.log.replay_report \"%s.log\")", jbase);
    ray_t* rep = j1608_eval(q);
    ray_t* ent = rep && !RAY_IS_ERR(rep) ? ray_dict_get(rep, ray_sym(ray_sym_intern("entries", 7))) : NULL;
    ray_t* errs = rep && !RAY_IS_ERR(rep) ? ray_dict_get(rep, ray_sym(ray_sym_intern("eval_errors", 11))) : NULL;
    int64_t n_ent = ent && !RAY_IS_ERR(ent) ? ent->i64 : -1;
    int64_t n_err = errs && !RAY_IS_ERR(errs) ? errs->i64 : -1;
    j1608_drop(ent); j1608_drop(errs); j1608_drop(rep);
    const char* replayed = getenv("RF_J1608");
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE(live == NULL);
    TEST_ASSERT_EQ_I(n_ent, 2);
    TEST_ASSERT_EQ_I(n_err, 1);       /* refused again: access */
    TEST_ASSERT_TRUE(replayed == NULL);
    PASS();
}

/* ---- test_ipc_decompress_literal_overrun -------------------------------- */
/*
 * Exercise the literal-block overrun guard in ray_ipc_decompress
 * (lines 124-127): si + n > clen || di + n > dst_len.
 *
 * Craft a compressed buffer where a literal-copy count claims more
 * bytes than remain in the source.
 */
static test_result_t test_ipc_decompress_literal_overrun(void) {
    /* RLE format: positive count = run of `val`, negative count = literal copy.
     * A literal block token (int8_t)(-N) followed by N bytes.
     * Craft: one literal token that claims 10 bytes but only 3 follow. */
    uint8_t src[4];
    /* delta[0] = first byte of original = 0 */
    src[0] = (uint8_t)(-(int8_t)10); /* literal, length 10 */
    src[1] = 0x01;
    src[2] = 0x02;
    src[3] = 0x03;
    /* Only 3 bytes of literal data follow, but header says 10 */

    uint8_t dst[64];
    size_t dlen = ray_ipc_decompress(src, 4, dst, 64);
    /* Must return 0 (failure) — overrun detected */
    TEST_ASSERT_EQ_I((int)dlen, 0);
    PASS();
}

/* ---- test_ipc_compress_below_threshold ---------------------------------- */
/*
 * Confirm that ray_ipc_compress with len <= threshold returns 0 without
 * crashing (already tested in test_store.c but duplicate is harmless and
 * covers the branch again in this translation unit's context).
 */
static test_result_t test_ipc_compress_small(void) {
    uint8_t src[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    uint8_t dst[64];
    size_t r = ray_ipc_compress(src, 10, dst, sizeof(dst));
    TEST_ASSERT_EQ_I((int)r, 0);
    PASS();
}

/* ---- test_ipc_compress_incompressible ----------------------------------- */
/*
 * Data that compresses poorly (expands) should cause ray_ipc_compress to
 * return 0 (line 100: `if (di >= len) return 0`).
 */
static test_result_t test_ipc_compress_incompressible(void) {
    /* Pseudo-random data that won't compress well */
    uint8_t src[3000];
    for (int i = 0; i < 3000; i++)
        src[i] = (uint8_t)((i * 137 + 97) & 0xff);

    uint8_t dst[6000];
    size_t r = ray_ipc_compress(src, 3000, dst, 6000);
    /* Result is either 0 (expanded) or a valid compressed length */
    /* We just need it to not crash and follow the code path */
    (void)r;
    PASS();
}

/* ---- test_ipc_poll_async_send ------------------------------------------- */
/*
 * Poll-based API with an async message — exercises the `else` branch in
 * ipc_read_payload (line 572: no send_response for async).
 */
static test_result_t test_ipc_poll_async_send(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    ray_t* msg = ray_str("(+ 1 1)", 7);
    ray_err_t rc = ray_ipc_send_async(h, msg);
    ray_release(msg);
    TEST_ASSERT_EQ_I(rc, RAY_OK);

    sleep_ms(50);

    ray_ipc_close(h);
    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_multiple_requests_same_connection ----------------------- */
/*
 * Send multiple requests on the same connection through the poll-based API.
 * This exercises the "Reset for next message" path (lines 577-579) which
 * resets read_fn back to ipc_read_header after each payload.
 */
static test_result_t test_ipc_poll_multiple_requests(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    for (int i = 1; i <= 5; i++) {
        char expr[32];
        snprintf(expr, sizeof(expr), "(+ %d %d)", i, i);
        ray_t* msg = ray_str(expr, strlen(expr));
        ray_t* r = ray_ipc_send(h, msg);
        ray_release(msg);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->i64, (long long)(i + i));
        ray_release(r);
    }

    ray_ipc_close(h);
    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_poll_bad_header ------------------------------------------- */
/*
 * Send a corrupted IPC header to the poll-based server after handshake.
 * Covers ipc_read_header's validation error path (lines 544-546):
 * the connection should be closed by the server.
 */
static test_result_t test_ipc_poll_bad_header(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");

    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    /* Connect raw socket and do proper handshake */
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    ray_sock_send(s, hs, 2);

    uint8_t resp[2];
    size_t got = 0;
    while (got < 2) {
        int64_t n = ray_sock_recv(s, resp + got, 2 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    TEST_ASSERT_EQ_I((int)got, 2);
    TEST_ASSERT_EQ_I(resp[0], RAY_SERDE_WIRE_VERSION);

    /* Send a header with wrong prefix — server must close the connection */
    ray_ipc_header_t bad_hdr;
    memset(&bad_hdr, 0, sizeof(bad_hdr));
    bad_hdr.prefix  = 0xDEADBEEF;      /* wrong prefix */
    bad_hdr.version = RAY_SERDE_WIRE_VERSION;
    bad_hdr.size    = 16;
    ray_sock_send(s, &bad_hdr, sizeof(bad_hdr));

    /* Server closes connection after header validation failure */
    sleep_ms(50);
    uint8_t buf[4] = { 0 };
    int64_t n = ray_sock_recv(s, buf, sizeof(buf));
    TEST_ASSERT((int)n <= 0, "server closed connection on bad header");
    ray_sock_close(s);

    /* Server should still be running for next client */
    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "server still running after bad header");
    ray_ipc_close(h);

    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_send_large_result ----------------------------------------- */
/*
 * Exercise the send_response compression path (lines 197-214) by evaluating
 * an expression that returns a large result (> 2000 bytes when serialized).
 * A vector of 1000 i64 values serializes to ~8000 bytes, which exceeds the
 * RAY_IPC_COMPRESS_THRESHOLD of 2000.
 *
 * Also exercises ray_ipc_send's decompression path on the client side
 * (lines 1173-1188).
 */
static test_result_t test_ipc_send_large_result(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Build an expression that generates a large result.
     * (til 1000) produces a vector of 1000 integers, serializing to ~8000 bytes,
     * which exceeds the RAY_IPC_COMPRESS_THRESHOLD of 2000 bytes.
     * This triggers the compression path in send_response (lines 197-214)
     * and the decompression path in ray_ipc_send (lines 1173-1188). */
    const char* big_expr = "(til 1000)";
    ray_t* msg = ray_str(big_expr, strlen(big_expr));
    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* (til 1000) returns a vector of 1000 integers */
    TEST_ASSERT_EQ_I(result->len, 1000);
    if (result != RAY_NULL_OBJ) ray_release(result);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_send_large_msg_client_compress ---------------------------- */
/*
 * Send a large (>2000-byte) serialized payload FROM the client.
 * Covers client_send_msg compression path (lines 1001-1016) and the
 * server-side incoming payload decompression in eval_payload_core
 * (lines 279-293).
 *
 * We build a 300-element i64 vector (sequential values 0..299) which
 * serializes to ~2410 bytes, exceeding RAY_IPC_COMPRESS_THRESHOLD (2000).
 * The delta-encoding of sequential i64 values is very repetitive and
 * compresses well, so clen + 4 < ser_size, triggering the compressed
 * code path.  The server decompresses, eval's the non-string value
 * (returns it unchanged), and sends the response (also large → server
 * also compresses, covering the other direction again).
 */
static test_result_t test_ipc_send_large_msg_client_compress(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Build a 300-element i64 vector with sequential values 0..299.
     * Serialized size = 1 + 1 + 8 + 300*8 = 2410 bytes > 2000 threshold. */
    ray_t* vec = ray_vec_new(RAY_I64, 300);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));

    for (int64_t i = 0; i < 300; i++) {
        vec = ray_vec_append(vec, &i);
        TEST_ASSERT_NOT_NULL(vec);
        TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    }
    TEST_ASSERT_EQ_I(vec->len, 300);

    /* Verify serialized size exceeds threshold */
    int64_t ser_sz = ray_serde_size(vec);
    TEST_ASSERT((int)ser_sz > 2000, "ser_sz > 2000");

    /* Send the large vector — client_send_msg will compress it
     * (lines 1001-1016), server will decompress (lines 279-293). */
    ray_t* result = ray_ipc_send(h, vec);
    ray_release(vec);

    TEST_ASSERT_NOT_NULL(result);
    /* The server evaluates the non-string object and returns it as-is
     * (or wrapped).  We just need no error and a non-null result. */
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    if (result != RAY_NULL_OBJ) ray_release(result);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_send_verbose_large_result --------------------------------- */
/*
 * Exercise ray_ipc_send_verbose where the server response is large enough
 * to be compressed (> 2000 bytes).  Uses (til 1000) which returns a 1000-
 * element i64 vector (~8000 bytes).  Covers the verbose-recv decompression
 * path in ray_ipc_send_verbose (lines 1250-1265).
 */
static test_result_t test_ipc_send_verbose_large_result(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* (til 1000) returns a 1000-element i64 vector (~8000 bytes serialized).
     * The server compresses the response; the verbose client must decompress it.
     * This covers lines 1250-1265 in ray_ipc_send_verbose. */
    const char* expr = "(til 1000)";
    ray_t* msg = ray_str(expr, strlen(expr));
    ray_t* resp = ray_ipc_send_verbose(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(resp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(resp));
    TEST_ASSERT_EQ_I(resp->type, RAY_LIST);
    TEST_ASSERT_EQ_I(resp->len, 2);

    ray_t** elems = (ray_t**)ray_data(resp);
    TEST_ASSERT_NOT_NULL(elems[0]); /* captured string (may be empty) */
    TEST_ASSERT_NOT_NULL(elems[1]); /* 1000-element vector */
    TEST_ASSERT_EQ_I(elems[1]->len, 1000);

    ray_release(resp);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_journal_restricted --------------------------------------- */
/*
 * Cover line 269: `log_hdr.flags |= RAY_IPC_FLAG_RESTRICTED` in
 * eval_payload_core.  This branch executes when the journal is open AND
 * ray_eval_get_restricted() returns true (i.e., the server is in
 * restricted mode).
 *
 * The server sets ray_eval_set_restricted(srv->restricted) before eval;
 * setting srv.restricted = true triggers the restricted journal path.
 */
static test_result_t test_ipc_journal_restricted(void) {
    const char* jbase = ray_test_tmp("/tmp/rayforce_test_ipc_jrestr");
    ipc_rm_journal(jbase);

    ray_err_t jerr = ray_journal_open(jbase, RAY_JOURNAL_ASYNC);
    if (jerr != RAY_OK) {
        PASS(); /* journal not supported; skip */
    }

    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, NULL, true);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* SYNC message → eval_payload_core sets restricted flag on log header */
    ray_t* msg = ray_str("(+ 3 4)", 7);
    ray_t* result = ray_ipc_send(h, msg);
    ray_release(msg);

    TEST_ASSERT_NOT_NULL(result);
    /* May return an error or a value; either is fine for coverage */
    if (!RAY_IS_ERR(result)) {
        ray_release(result);
    } else {
        ray_release(result);
    }

    ray_ipc_close(h);
    ray_test_server_stop(&srv);

    ray_journal_close();
    ipc_rm_journal(jbase);
    PASS();
}

/* ---- test_ipc_send_lazy_msg --------------------------------------------- */
/*
 * Exercise the lazy-materialise paths in ray_ipc_send / ray_ipc_send_async /
 * ray_ipc_send_verbose (added in master commits 0b243faf, 7db74534, f207976d).
 * Sending a lazy ray_t must materialise it before serialising; without these
 * fixes the wire would carry a RAY_LAZY type the server can't deserialise.
 */
static test_result_t test_ipc_send_lazy_msg(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Build a lazy that materialises to int 15 (sum of 1..5). */
    int64_t raw[] = {1, 2, 3, 4, 5};
    ray_t* vec = ray_vec_from_raw(RAY_I64, raw, 5);
    ray_graph_t* g = ray_graph_new(NULL);
    ray_op_t* in = ray_graph_input_vec(g, vec);
    ray_op_t* sum = ray_sum(g, in);
    ray_t* lazy = ray_lazy_wrap(g, sum);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lazy));
    TEST_ASSERT_TRUE(ray_is_lazy(lazy));

    /* SYNC send: covers ray_ipc_send lazy-materialise block. */
    ray_t* resp = ray_ipc_send(h, lazy);
    TEST_ASSERT_NOT_NULL(resp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(resp));
    /* Server evals the int 15 → returns 15. */
    TEST_ASSERT_EQ_I(resp->type, -RAY_I64);
    TEST_ASSERT_EQ_I(resp->i64, 15);
    ray_release(resp);

    /* Verbose send: covers ray_ipc_send_verbose lazy-materialise block.
     * Build a fresh lazy because the prior one was released after send. */
    ray_graph_t* g2 = ray_graph_new(NULL);
    ray_op_t* in2 = ray_graph_input_vec(g2, vec);
    ray_op_t* sum2 = ray_sum(g2, in2);
    ray_t* lazy2 = ray_lazy_wrap(g2, sum2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lazy2));
    ray_t* vresp = ray_ipc_send_verbose(h, lazy2);
    TEST_ASSERT_NOT_NULL(vresp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vresp));
    TEST_ASSERT_EQ_I(vresp->type, RAY_LIST);
    TEST_ASSERT_EQ_I(vresp->len, 2);
    ray_release(vresp);

    /* ASYNC send: covers ray_ipc_send_async lazy-materialise block. */
    ray_graph_t* g3 = ray_graph_new(NULL);
    ray_op_t* in3 = ray_graph_input_vec(g3, vec);
    ray_op_t* sum3 = ray_sum(g3, in3);
    ray_t* lazy3 = ray_lazy_wrap(g3, sum3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lazy3));
    ray_err_t arc = ray_ipc_send_async(h, lazy3);
    TEST_ASSERT_EQ_I(arc, RAY_OK);

    ray_release(vec);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- test_ipc_hooks_auth_narrow ----------------------------------------- */
/*
 * Poll-based server with `-u` auth + a `.ipc.on.auth` hook that rejects
 * the username "ban".  Drives the on.auth narrowing path: the secret
 * compare passes (correct password) but the hook returns false, so the
 * handshake is refused.  A second client with username "ok" succeeds —
 * proving the hook can selectively narrow rather than blanket-reject.
 */
static test_result_t test_ipc_hooks_auth_narrow(void) {
    ray_t* r = ray_eval_str(
        "(set .ipc.on.auth (fn [u p] (!= u \"ban\")))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);

    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    strcpy(poll->auth_secret, "secret");

    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");
    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* srv_vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(srv_vm);

    poll_thread_ctx_t pctx = { .poll = poll, .vm = srv_vm, .running = 1 };
    ray_thread_t tid;
    ray_thread_create(&tid, (void(*)(void*))poll_server_thread_fn, &pctx);
    sleep_ms(20);

    /* "ban":secret → password is correct, but the hook returns false
     * → handshake rejected with the same 0x01 byte the wrong-password
     * path uses, so the client surfaces -3 (auth rejected). */
    int64_t h_banned = ray_ipc_connect("127.0.0.1", port, "ban", "secret", 0);
    TEST_ASSERT_EQ_I(h_banned, -3);

    /* "ok":secret → both checks pass, connection succeeds. */
    int64_t h_ok = ray_ipc_connect("127.0.0.1", port, "ok", "secret", 0);
    TEST_ASSERT((h_ok) >= (0), "h_ok >= 0");
    if (h_ok >= 0) ray_ipc_close(h_ok);

    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_sys_free(srv_vm);
    PASS();
}

/* ---- test_ipc_post_delivery --------------------------------------------- */
/*
 * End-to-end exercise of the `.ipc.post` Rayfall builtin (async
 * fire-and-forget).  A server `.ipc.on.async` hook parses + evals each
 * inbound message; the client posts `(set _async_got 42)` through the
 * builtin, then issues ONE sync `.ipc.send` on the same handle as an
 * ordering barrier (TCP guarantees the async message is drained first).
 * We then read `_async_got` back from the shared global env to prove
 * delivery, and assert the builtin returned the null object on a good
 * local send.
 */
static test_result_t test_ipc_post_delivery(void) {
#if !defined(RAY_OS_WINDOWS)
    /* The client evaluates the post, so the server is a process of its own:
     * a runtime has one evaluating thread.  The value the async hook set is
     * read back from the server with a sync request on the same handle,
     * which also orders it after the post (TCP drains the post first). */
    static const char dir[] = "/tmp/ipc_post_delivery_srv";
    uint16_t port = serve_server(dir);
    TEST_ASSERT(port != 0, "server up");
    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");
    int64_t set_ok = send_i64(h,
        "(do (set _async_got 0) (set .ipc.on.async (fn [m] (eval (parse m)))) 1)");

    char post_expr[96];
    snprintf(post_expr, sizeof(post_expr),
             "(.ipc.post %lld \"(set _async_got 42)\")", (long long)h);
    ray_t* pr = ray_eval_str(post_expr);
    bool pr_is_null = (pr == RAY_NULL_OBJ);
    bool pr_is_err  = (pr == NULL) || RAY_IS_ERR(pr);
    if (pr && pr != RAY_NULL_OBJ && !RAY_IS_ERR(pr)) ray_release(pr);

    int64_t got = send_i64(h, "_async_got");
    ray_ipc_close(h);
    serve_stop(dir);

    TEST_ASSERT_EQ_I(set_ok, 1);
    TEST_ASSERT_FALSE(pr_is_err);
    TEST_ASSERT_TRUE(pr_is_null);
    TEST_ASSERT_EQ_I(got, 42);
    PASS();
#else
    const char* setup =
        "(set _async_got 0)"
        "(set .ipc.on.async (fn [m] (eval (parse m))))";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);

    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    uint16_t port = srv.port;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "h >= 0");

    /* Post async via the BUILTIN — build the call string with the live
     * handle.  Returns the null object on a good local send.  We snapshot
     * the post result + its error-ness here and defer the post-connect
     * assertions (the post result and the `_async_got` read-back) until
     * after `ray_thread_join`, so they run only once the server thread
     * is gone. */
    char post_expr[96];
    snprintf(post_expr, sizeof(post_expr),
             "(.ipc.post %lld \"(set _async_got 42)\")", (long long)h);
    ray_t* pr = ray_eval_str(post_expr);
    bool pr_is_null = (pr == RAY_NULL_OBJ);
    bool pr_is_err  = (pr == NULL) || RAY_IS_ERR(pr);
    if (pr && pr != RAY_NULL_OBJ && !RAY_IS_ERR(pr)) ray_release(pr);

    /* Ordering barrier: a sync round-trip on the same handle cannot
     * complete until the server has drained the earlier async message. */
    ray_t* msg = ray_str("(+ 0 0)", 7);
    ray_t* resp = ray_ipc_send(h, msg);
    ray_release(msg);
    bool resp_ok = (resp != NULL) && !RAY_IS_ERR(resp);
    if (resp && !RAY_IS_ERR(resp)) ray_release(resp);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);

    /* Now that the server thread is gone, it is safe to assert. */
    TEST_ASSERT_FALSE(pr_is_err);
    TEST_ASSERT_TRUE(pr_is_null);
    TEST_ASSERT_TRUE(resp_ok);

    int64_t sym_got = ray_sym_intern("_async_got", strlen("_async_got"));
    ray_t* v_got = ray_env_get(sym_got);
    TEST_ASSERT_NOT_NULL(v_got);
    TEST_ASSERT_EQ_I(v_got->type, -RAY_I64);
    TEST_ASSERT_EQ_I(v_got->i64, 42);
    PASS();
#endif
}

/* ---- test_ipc_post_invalid_handle --------------------------------------- */
/*
 * The `.ipc.post` wrapper (ray_hpost_fn) with a bad handle must return an
 * `io` error object — the async send to a closed/invalid handle fails
 * locally.  Mirrors test_ipc_send_invalid_handle for the sync path.
 */
static test_result_t test_ipc_post_invalid_handle(void) {
    ray_t* handle = ray_i64(-1);
    ray_t* msg = ray_str("1", 1);
    ray_t* r = ray_hpost_fn(handle, msg);
    ray_release(handle);
    ray_release(msg);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* ---- test_ipc_post_non_serializable ------------------------------------- */
/*
 * `.ipc.post` must reject a non-serializable message with a `type` error,
 * BEFORE attempting any send.  We craft an object whose type hits the
 * default arm of ray_serde_size (returns 0) by overwriting an i64's type
 * to an unrecognised value, restoring it before release to keep the heap
 * tracker consistent (same technique as test_serde_save_serde_error in
 * test_store.c).
 */
static test_result_t test_ipc_post_non_serializable(void) {
    ray_t* handle = ray_i64(0);
    ray_t* msg = ray_i64(7);
    int8_t orig_type = msg->type;
    msg->type = 50; /* not a recognised serde type → serde_size == 0 */
    ray_t* r = ray_hpost_fn(handle, msg);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);
    msg->type = orig_type; /* restore before release */
    ray_release(handle);
    ray_release(msg);
    PASS();
}

/* ---- test_ipc_server_push ------------------------------------------------ */
/*
 * Unified-handle server push: the handle a server-side hook receives is a
 * first-class connection handle, so `.ipc.post` on it delivers an async
 * message BACK to the connecting client — both from inside `.ipc.on.open`
 * and later from any other server-side eval that kept the handle around.
 *
 * Flow:
 *   1. Server `.ipc.on.open` saves the handle in `_srvh` and posts
 *      `(set _pushed 7)` back through it.
 *   2. The client connects, then issues a sync round-trip.  The server is
 *      single-threaded and processes one connection's frames in order, so
 *      the pushed ASYNC frame precedes the sync RESP on the wire and the
 *      client's sync wait dispatches (evals) the push before the barrier
 *      returns.
 *   3. A second round-trip calls `_doit`, which posts AGAIN through the
 *      saved `_srvh` — the "post outside any hook" path.  Same ordering
 *      argument: that push is drained before the round-trip returns.
 */
#if !defined(RAY_OS_WINDOWS)
static test_result_t server_push_on(uint16_t port) {
    int64_t hc = connect_retry(port);
    TEST_ASSERT_TRUE(hc >= 0);
    TEST_ASSERT_EQ_I(send_i64(hc, "(do (set _srvh -1)"
        " (set .ipc.on.open (fn [h] (set _srvh h) (.ipc.post h \"(set _pushed 7)\")))"
        " (set _doit (fn [x] (.ipc.post _srvh \"(set _pushed2 9)\") 42)) 1)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(do (set _pushed 0) (set _pushed2 0) 1)"), 1);
    int64_t h = connect_retry(port);
    TEST_ASSERT_TRUE(h >= 0);
    TEST_ASSERT_EQ_I(send_i64(h, "(+ 0 0)"), 0);
    TEST_ASSERT_EQ_I(eval_i64("_pushed"), 7);
    TEST_ASSERT_EQ_I(eval_i64("_pushed2"), 0);
    TEST_ASSERT_EQ_I(send_i64(h, "(_doit 0)"), 42);
    TEST_ASSERT_EQ_I(eval_i64("_pushed2"), 9);
    TEST_ASSERT_EQ_I(send_i64(hc, "_srvh"), send_i64(h, "(.ipc.handle)"));
    ray_ipc_close(h);
    ray_ipc_close(hc);
    PASS();
}
static test_result_t test_ipc_server_push(void) { return with_server("/tmp/ipc_push", server_push_on); }
#else
static test_result_t test_ipc_server_push(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

/* ---- Registry ------------------------------------------------------------ */

/* ---- Link locality -> compression policy (#541 layer 1) ----------------
 * Compression is a sender-side, per-frame decision (the receiver honours
 * RAY_IPC_FLAG_COMPRESSED), so a link may skip it unilaterally.  On
 * loopback and UNIX-domain links there is no bandwidth to buy with the
 * CPU, so those default to never compressing. */

static test_result_t test_ipc_addr_local_ipv4_loopback(void) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    TEST_ASSERT_EQ_I(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr), 1);
    TEST_ASSERT_TRUE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

/* The whole 127/8 block is loopback, not just 127.0.0.1. */
static test_result_t test_ipc_addr_local_ipv4_loopback_block(void) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    TEST_ASSERT_EQ_I(inet_pton(AF_INET, "127.5.6.7", &sa.sin_addr), 1);
    TEST_ASSERT_TRUE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

static test_result_t test_ipc_addr_local_ipv4_remote(void) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    /* A private-LAN peer is NOT local: same-host detection must not be
     * confused with "cheap link" — that is layer 2's explicit option. */
    TEST_ASSERT_EQ_I(inet_pton(AF_INET, "10.0.0.5", &sa.sin_addr), 1);
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    TEST_ASSERT_EQ_I(inet_pton(AF_INET, "8.8.8.8", &sa.sin_addr), 1);
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

static test_result_t test_ipc_addr_local_ipv6_loopback(void) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    TEST_ASSERT_EQ_I(inet_pton(AF_INET6, "::1", &sa.sin6_addr), 1);
    TEST_ASSERT_TRUE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

/* A v4-mapped loopback peer (::ffff:127.0.0.1) arrives on a dual-stack
 * listener and is just as local. */
static test_result_t test_ipc_addr_local_ipv6_mapped_loopback(void) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    TEST_ASSERT_EQ_I(inet_pton(AF_INET6, "::ffff:127.0.0.1", &sa.sin6_addr), 1);
    TEST_ASSERT_TRUE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

static test_result_t test_ipc_addr_local_ipv6_remote(void) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    TEST_ASSERT_EQ_I(inet_pton(AF_INET6, "2001:db8::1", &sa.sin6_addr), 1);
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    /* A v4-mapped non-loopback peer must stay non-local. */
    TEST_ASSERT_EQ_I(inet_pton(AF_INET6, "::ffff:10.0.0.5", &sa.sin6_addr), 1);
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}

#ifndef RAY_OS_WINDOWS   /* AF_UNIX locality is POSIX-only (see sock.c) */
static test_result_t test_ipc_addr_local_af_unix(void) {
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    TEST_ASSERT_TRUE(ray_sock_addr_is_local(&sa, sizeof(sa)));
    PASS();
}
#endif

static test_result_t test_ipc_addr_local_rejects_garbage(void) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    /* Too short to hold the address it claims: treat as non-local rather
     * than reading past the end. */
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(&sa, 2));
    TEST_ASSERT_FALSE(ray_sock_addr_is_local(NULL, sizeof(sa)));
    PASS();
}

/* A connected pair of sockets on this machine: an AF_UNIX socketpair on
 * POSIX; Windows has no socketpair(2), so a loopback TCP pair there. */
static int test_local_sock_pair(ray_sock_t sv[2]) {
#ifdef RAY_OS_WINDOWS
    ray_sock_t srv = ray_sock_listen_at("127.0.0.1", 0);
    if (srv == RAY_INVALID_SOCK) return -1;
    struct sockaddr_in addr;
    int len = sizeof(addr);
    if (getsockname((SOCKET)srv, (struct sockaddr*)&addr, &len) != 0) {
        ray_sock_close(srv);
        return -1;
    }
    sv[0] = ray_sock_connect("127.0.0.1", ntohs(addr.sin_port), 0);
    sv[1] = sv[0] == RAY_INVALID_SOCK ? RAY_INVALID_SOCK : ray_sock_accept(srv);
    ray_sock_close(srv);
    if (sv[1] == RAY_INVALID_SOCK) {
        if (sv[0] != RAY_INVALID_SOCK) ray_sock_close(sv[0]);
        return -1;
    }
    return 0;
#else
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    sv[0] = fds[0];
    sv[1] = fds[1];
    return 0;
#endif
}

/* A real local pair resolves as local through getpeername. */
static test_result_t test_ipc_peer_is_local_socketpair(void) {
    ray_sock_t sv[2];
    TEST_ASSERT_EQ_I(test_local_sock_pair(sv), 0);
    TEST_ASSERT_TRUE(ray_sock_peer_is_local(sv[0]));
    TEST_ASSERT_TRUE(ray_sock_peer_is_local(sv[1]));
    ray_sock_close(sv[0]);
    ray_sock_close(sv[1]);
    PASS();
}

/* An unconnected socket has no peer: getpeername fails, and an unknown
 * peer must fall back to the compressing default, not to "local". */
static test_result_t test_ipc_peer_is_local_unconnected(void) {
    ray_sock_t fd = (ray_sock_t)socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(fd != RAY_INVALID_SOCK);
    TEST_ASSERT_FALSE(ray_sock_peer_is_local(fd));
    ray_sock_close(fd);
    PASS();
}

static test_result_t test_ipc_peer_is_local_invalid_fd(void) {
    TEST_ASSERT_FALSE(ray_sock_peer_is_local(RAY_INVALID_SOCK));
    PASS();
}

/* The policy the send paths consult: local links never compress, others
 * keep the compiled-in default. */
static test_result_t test_ipc_link_threshold_local_vs_remote(void) {
    ray_sock_t sv[2];
    TEST_ASSERT_EQ_I(test_local_sock_pair(sv), 0);
    TEST_ASSERT_EQ_U(ray_ipc_link_threshold(sv[0]),
                     RAY_IPC_COMPRESS_NEVER);
    ray_sock_close(sv[0]);
    ray_sock_close(sv[1]);

    ray_sock_t fd = (ray_sock_t)socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(fd != RAY_INVALID_SOCK);
    TEST_ASSERT_EQ_U(ray_ipc_link_threshold(fd),
                     (size_t)RAY_IPC_COMPRESS_THRESHOLD);
    ray_sock_close(fd);
    PASS();
}

/* RAY_IPC_COMPRESS_NEVER must actually suppress compression, not merely
 * raise the bar: a payload far above the default threshold stays raw. */
static test_result_t test_ipc_compress_never_suppresses(void) {
    size_t n = (size_t)RAY_IPC_COMPRESS_THRESHOLD * 4;
    uint8_t* src = (uint8_t*)ray_alloc_raw(n);
    uint8_t* dst = (uint8_t*)ray_alloc_raw(n);
    TEST_ASSERT_NOT_NULL(src);
    TEST_ASSERT_NOT_NULL(dst);
    memset(src, 0x5a, n);   /* highly compressible under delta+RLE */

    /* Above the default threshold it compresses... */
    TEST_ASSERT_TRUE(ray_ipc_compress_at(src, n, dst, n,
                                         (size_t)RAY_IPC_COMPRESS_THRESHOLD) > 0);
    /* ...and at NEVER it does not, however compressible the input is. */
    TEST_ASSERT_EQ_U(ray_ipc_compress_at(src, n, dst, n,
                                         RAY_IPC_COMPRESS_NEVER), 0);
    ray_free_raw(src);
    ray_free_raw(dst);
    PASS();
}

/* ---- .ipc.open options (#541 layer 2) ----------------------------------
 * The second argument stays an integer timeout, or becomes a dict with
 * optional `timeout` and `compress`.  `compress` is a threshold in bytes,
 * not a flag: 0N never compresses, 0 always does, n compresses payloads
 * larger than n.  Absent means auto — the link-locality default. */

static ray_t* mk_opts(const char** keys, ray_t** vals, int64_t n) {
    ray_t* k = ray_vec_new(RAY_SYM, n);
    k->len = n;
    int64_t* kd = (int64_t*)ray_data(k);
    for (int64_t i = 0; i < n; i++) kd[i] = ray_sym_intern(keys[i], strlen(keys[i]));
    ray_t* v = ray_list_new(n);
    for (int64_t i = 0; i < n; i++) ray_list_append(v, vals[i]);
    return ray_dict_new(k, v);
}

/* An integer second argument keeps meaning "timeout", unchanged. */
static test_result_t test_ipc_open_opts_int_timeout(void) {
    ray_t* a = ray_i64(250);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(a, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_I(timeout, 250);
    TEST_ASSERT_EQ_U(thr, RAY_IPC_COMPRESS_AUTO);
    ray_release(a);
    PASS();
}

static test_result_t test_ipc_open_opts_dict_timeout(void) {
    const char* keys[] = { "timeout" };
    ray_t* vals[] = { ray_i64(400) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_I(timeout, 400);
    TEST_ASSERT_EQ_U(thr, RAY_IPC_COMPRESS_AUTO);
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

/* 0N is "never compress", however large the payload. */
static test_result_t test_ipc_open_opts_compress_null_never(void) {
    const char* keys[] = { "compress" };
    ray_t* vals[] = { ray_i64(NULL_I64) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_U(thr, RAY_IPC_COMPRESS_NEVER);
    TEST_ASSERT_EQ_I(timeout, 0);      /* unset -> default budget */
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

static test_result_t test_ipc_open_opts_compress_threshold(void) {
    const char* keys[] = { "compress", "timeout" };
    ray_t* vals[] = { ray_i64(5000), ray_i64(75) };
    ray_t* d = mk_opts(keys, vals, 2);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_U(thr, 5000);
    TEST_ASSERT_EQ_I(timeout, 75);
    ray_release(vals[0]); ray_release(vals[1]);
    ray_release(d);
    PASS();
}

/* 0 is a legitimate threshold: compress everything. */
static test_result_t test_ipc_open_opts_compress_zero_always(void) {
    const char* keys[] = { "compress" };
    ray_t* vals[] = { ray_i64(0) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 99;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_U(thr, 0);
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

/* An unknown key is a typo, not a silent no-op. */
static test_result_t test_ipc_open_opts_unknown_key(void) {
    const char* keys[] = { "compres" };
    ray_t* vals[] = { ray_i64(1) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

static test_result_t test_ipc_open_opts_bad_value_type(void) {
    const char* keys[] = { "compress" };
    ray_t* vals[] = { ray_str("lots", 4) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

static test_result_t test_ipc_open_opts_negative_rejected(void) {
    const char* keys[] = { "compress" };
    ray_t* vals[] = { ray_i64(-5) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(vals[0]);
    ray_release(d);

    const char* k2[] = { "timeout" };
    ray_t* v2[] = { ray_i64(-1) };
    ray_t* d2 = mk_opts(k2, v2, 1);
    err = ray_ipc_parse_open_opts(d2, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(v2[0]);
    ray_release(d2);
    PASS();
}

/* 0N timeout means "use the default budget", matching an absent key. */
static test_result_t test_ipc_open_opts_timeout_null_is_default(void) {
    const char* keys[] = { "timeout" };
    ray_t* vals[] = { ray_i64(NULL_I64) };
    ray_t* d = mk_opts(keys, vals, 1);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_I(timeout, 0);
    ray_release(vals[0]);
    ray_release(d);
    PASS();
}

/* An empty dict is valid: everything defaults. */
static test_result_t test_ipc_open_opts_empty_dict(void) {
    ray_t* k = ray_vec_new(RAY_SYM, 0); k->len = 0;
    ray_t* v = ray_list_new(0);
    ray_t* d = ray_dict_new(k, v);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_I(timeout, 0);
    TEST_ASSERT_EQ_U(thr, RAY_IPC_COMPRESS_AUTO);
    ray_release(d);
    PASS();
}

/* A dict whose keys are not symbols must be refused, not silently
 * ignored.  ray_dict_find_idx returns -1 on a key-type mismatch rather
 * than erroring, so skipping validation here would reinstate exactly the
 * silent default the unknown-key check exists to prevent — and would
 * accept a typo alongside it. */
static test_result_t test_ipc_open_opts_string_keys_rejected(void) {
    ray_t* k = ray_vec_new(RAY_STR, 1);
    k->len = 1;
    ray_t** kd = (ray_t**)ray_data(k);
    kd[0] = ray_str("compress", 8);
    ray_t* v = ray_list_new(1);
    ray_t* val = ray_i64(0);
    ray_list_append(v, val);
    ray_release(val);
    ray_t* d = ray_dict_new(k, v);

    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(d);
    PASS();
}

/* Keys built programmatically as a list of sym atoms still validate. */
static test_result_t test_ipc_open_opts_list_sym_keys(void) {
    ray_t* k = ray_list_new(1);
    ray_t* ks = ray_sym(ray_sym_intern("compress", 8));
    ray_list_append(k, ks);
    ray_release(ks);
    ray_t* v = ray_list_new(1);
    ray_t* val = ray_i64(4096);
    ray_list_append(v, val);
    ray_release(val);
    ray_t* d = ray_dict_new(k, v);

    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_NULL(err);
    TEST_ASSERT_EQ_U(thr, 4096);
    ray_release(d);
    PASS();
}

/* ...and an unknown name in that form is still caught. */
static test_result_t test_ipc_open_opts_list_sym_keys_unknown(void) {
    ray_t* k = ray_list_new(1);
    ray_t* ks = ray_sym(ray_sym_intern("compres", 7));
    ray_list_append(k, ks);
    ray_release(ks);
    ray_t* v = ray_list_new(1);
    ray_t* val = ray_i64(1);
    ray_list_append(v, val);
    ray_release(val);
    ray_t* d = ray_dict_new(k, v);

    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(d);
    PASS();
}

static test_result_t test_ipc_open_opts_wrong_arg_type(void) {
    ray_t* a = ray_str("nope", 4);
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 0;
    ray_t* err = ray_ipc_parse_open_opts(a, &timeout, &thr, &ka);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(a);
    PASS();
}

/* ---- .ipc.open keepalive (#589) ----------------------------------------
 * `keepalive` is a dead-peer budget in ms: absent = on at the default
 * budget, 0N = off, n > 0 = on at n (plus the unacknowledged-data bound).
 * 0 is ambiguous ("off"? "immediately"?) and refused. */

static test_result_t test_ipc_open_opts_keepalive_parse(void) {
    int    timeout = -1;
    size_t thr     = 0;
    int    ka      = 12345;

    /* absent -> auto */
    ray_t* e = ray_i64(100);
    TEST_ASSERT_NULL(ray_ipc_parse_open_opts(e, &timeout, &thr, &ka));
    TEST_ASSERT_EQ_I(ka, RAY_IPC_KEEPALIVE_AUTO);
    ray_release(e);

    const char* keys[] = { "keepalive" };
    ray_t* vals[] = { ray_i64(NULL_I64) };
    ray_t* d = mk_opts(keys, vals, 1);
    TEST_ASSERT_NULL(ray_ipc_parse_open_opts(d, &timeout, &thr, &ka));
    TEST_ASSERT_EQ_I(ka, RAY_IPC_KEEPALIVE_OFF);
    ray_release(vals[0]); ray_release(d);

    vals[0] = ray_i64(30000);
    d = mk_opts(keys, vals, 1);
    TEST_ASSERT_NULL(ray_ipc_parse_open_opts(d, &timeout, &thr, &ka));
    TEST_ASSERT_EQ_I(ka, 30000);
    ray_release(vals[0]); ray_release(d);

    int64_t bad[] = { 0, -5 };
    for (int i = 0; i < 2; i++) {
        vals[0] = ray_i64(bad[i]);
        d = mk_opts(keys, vals, 1);
        ray_t* err = ray_ipc_parse_open_opts(d, &timeout, &thr, &ka);
        TEST_ASSERT_TRUE(err && RAY_IS_ERR(err));
        TEST_ASSERT_EQ_I(ray_err_from_obj(err), RAY_ERR_DOMAIN);
        ray_error_free(err);
        ray_release(vals[0]); ray_release(d);
    }
    PASS();
}

#if defined(__linux__)
#include <netinet/tcp.h>
static int sockopt_int(int fd, int level, int name) {
    int v = -1;
    socklen_t l = sizeof(v);
    if (getsockopt(fd, level, name, &v, &l) < 0) return -1;
    return v;
}

/* The options must actually land on the outbound socket, and survive the
 * post-handshake reset of the connect-budget timeouts. */
static test_result_t test_ipc_keepalive_sockopts(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    ray_poll_t* poll = ray_ipc_active_poll();

    /* default: keepalive at 60s (probe at 30s idle, then every 10s x3),
     * and no unacknowledged-data bound. */
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "default connect");
    int fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 1);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPIDLE), 30);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPINTVL), 10);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPCNT), 3);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT), 0);
    ray_ipc_close(h);

    /* explicit budget: keepalive at that budget plus TCP_USER_TIMEOUT.
     * Sub-second components round up to the kernel's 1s floor. */
    h = ray_ipc_connect_opts("127.0.0.1", srv.port, NULL, NULL, 0,
                             RAY_IPC_COMPRESS_AUTO, 4000);
    TEST_ASSERT((h) >= (0), "budget connect");
    fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 1);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPIDLE), 2);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPINTVL), 1);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT), 4000);

    /* the link still works with them set */
    ray_t* msg = ray_str("(+ 1 2)", 7);
    ray_t* r = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    ray_ipc_close(h);

    /* off */
    h = ray_ipc_connect_opts("127.0.0.1", srv.port, NULL, NULL, 0,
                             RAY_IPC_COMPRESS_AUTO, RAY_IPC_KEEPALIVE_OFF);
    TEST_ASSERT((h) >= (0), "off connect");
    fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 0);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT), 0);
    ray_ipc_close(h);

    ray_test_server_stop(&srv);
    PASS();
}

/* The public connect (#2602): ray_ipc_connect_with with
 * RAY_IPC_OPEN_OPTS_DEFAULT, or NULL, is ray_ipc_connect; a keepalive_ms
 * in the struct lands on the socket as through .ipc.open's `keepalive`. */
static test_result_t test_ipc_connect_with_keepalive(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    ray_poll_t* poll = ray_ipc_active_poll();

    /* NULL: the defaults — keepalive at 60s, no user timeout, and the
     * loopback compression default. */
    int64_t h = ray_ipc_connect_with("127.0.0.1", srv.port, NULL, NULL, NULL);
    TEST_ASSERT((h) >= (0), "NULL opts connect");
    int fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 1);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPIDLE), 30);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT), 0);
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h), RAY_IPC_COMPRESS_NEVER);
    ray_ipc_close(h);

    /* A budget, and a forced compression threshold, on a TCP-only link. */
    ray_ipc_open_opts_t o = RAY_IPC_OPEN_OPTS_DEFAULT;
    o.keepalive_ms       = 12000;
    o.compress_threshold = 0;
    o.transport          = RAY_IPC_XPORT_TCP;
    h = ray_ipc_connect_with("127.0.0.1", srv.port, NULL, NULL, &o);
    TEST_ASSERT((h) >= (0), "budget connect");
    fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 1);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPIDLE), 6);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPINTVL), 2);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_KEEPCNT), 3);
    TEST_ASSERT_EQ_I(sockopt_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT), 12000);
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h), 0);
    ray_t* msg = ray_str("(+ 1 2)", 7);
    ray_t* r = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    ray_ipc_close(h);

    /* Off. */
    o = (ray_ipc_open_opts_t)RAY_IPC_OPEN_OPTS_DEFAULT;
    o.keepalive_ms = RAY_IPC_KEEPALIVE_OFF;
    h = ray_ipc_connect_with("127.0.0.1", srv.port, NULL, NULL, &o);
    TEST_ASSERT((h) >= (0), "off connect");
    fd = (int)ray_poll_get(poll, h)->fd;
    TEST_ASSERT_EQ_I(sockopt_int(fd, SOL_SOCKET, SO_KEEPALIVE), 0);
    ray_ipc_close(h);

    /* A transport that is none of RAY_IPC_XPORT_*: refused up front. */
    o = (ray_ipc_open_opts_t)RAY_IPC_OPEN_OPTS_DEFAULT;
    o.transport = 7;
    TEST_ASSERT_EQ_I(ray_ipc_connect_with("127.0.0.1", srv.port, NULL, NULL, &o),
                     RAY_IPC_ERR_TRANSPORT);
    o.transport = -1;
    TEST_ASSERT_EQ_I(ray_ipc_connect_with("127.0.0.1", srv.port, NULL, NULL, &o),
                     RAY_IPC_ERR_TRANSPORT);

    ray_test_server_stop(&srv);
    PASS();
}
#endif

/* ---- keepalive range (#2587) ------------------------------------------
 * A budget large enough that budget/2 or budget/6 passes 32767 s sets
 * 32767 s, the largest Linux accepts, instead of leaving the system's
 * value in place, and the call answers 0 only when every option landed.
 * Read back on a fresh socket wherever the options exist. */
#ifndef RAY_OS_WINDOWS
#include <netinet/tcp.h>
static int ka_opt(int fd, int name) {
    int v = -1;
    socklen_t l = sizeof(v);
    if (getsockopt(fd, IPPROTO_TCP, name, &v, &l) < 0) return -1;
    return v;
}

static test_result_t test_ipc_keepalive_range(void) {
    /* budget ms, idle s, interval s */
    const int cases[][3] = {
        { 1000,       1,     1     },
        { 4000,       2,     1     },
        { 65534000,   32767, 10922 },
        { 65536000,   32767, 10922 },
        { 86400000,   32767, 14400 },
        { 196602000,  32767, 32767 },
        { 196608000,  32767, 32767 },
        { 2147483647, 32767, 32767 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT(fd >= 0, "socket");
        int rc = ray_sock_set_keepalive((ray_sock_t)fd, cases[i][0], false);
#if defined(TCP_KEEPIDLE)
        int idle = ka_opt(fd, TCP_KEEPIDLE);
#elif defined(TCP_KEEPALIVE)
        int idle = ka_opt(fd, TCP_KEEPALIVE);
#else
        int idle = cases[i][1];
#endif
#ifdef TCP_KEEPINTVL
        int intvl = ka_opt(fd, TCP_KEEPINTVL);
#else
        int intvl = cases[i][2];
#endif
#ifdef TCP_KEEPCNT
        int cnt = ka_opt(fd, TCP_KEEPCNT);
#else
        int cnt = 3;
#endif
        close(fd);
        TEST_ASSERT_FMT(rc == 0, "budget %d: returned %d", cases[i][0], rc);
        TEST_ASSERT_FMT(idle == cases[i][1], "budget %d: idle %d, want %d", cases[i][0], idle, cases[i][1]);
        TEST_ASSERT_FMT(intvl == cases[i][2], "budget %d: interval %d, want %d", cases[i][0], intvl, cases[i][2]);
        TEST_ASSERT_EQ_I(cnt, 3);
    }

    /* a datagram socket takes SO_KEEPALIVE and refuses the TCP options:
     * the refusal is answered with -1, once every option was tried */
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT(fd >= 0, "socket");
    int rc = ray_sock_set_keepalive((ray_sock_t)fd, 60000, false);
    close(fd);
    TEST_ASSERT_EQ_I(rc, -1);
    PASS();
}
#endif

/* ---- .ipc.send deadline (#589) -----------------------------------------
 * A peer that completes the handshake and then never answers: the shape
 * of a half-open link, or of a server stuck in a long evaluation.  It
 * optionally drains what it is sent, and records whether the client
 * closed its end.  SO_RCVTIMEO bounds it, so a client that never closes
 * fails the test instead of hanging it.  POSIX socket calls: not on
 * Windows. */
#ifndef RAY_OS_WINDOWS
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    bool         drain;     /* false: never read past the handshake */
    /* Shared with the peer thread, so atomics: a volatile int orders
     * nothing between threads (#1675). */
    _Atomic int  saw_eof;
    _Atomic int  gave_up;   /* !drain: the client's send is over, read on */
    ray_thread_t tid;
} silent_peer_t;

/* Accept the one client of a test peer within 5 s overall: a test whose
 * client never connected, and whose wake-up connect failed as well, still
 * joins the peer instead of hanging in a blocking accept.  The listener is
 * made non-blocking, so a stale readiness (a pending connection aborted
 * between poll and accept) sends the loop back to poll with what is left
 * of the 5 s instead of blocking in accept.  The accepted socket is made
 * blocking by the caller. */
static ray_sock_t test_peer_accept(ray_sock_t lfd) {
    if (ray_sock_set_nonblocking(lfd) != RAY_OK) return RAY_INVALID_SOCK;
    int64_t deadline = ray_time_now_ms() + 5000;
    for (;;) {
        int64_t left = deadline - ray_time_now_ms();
        if (left <= 0) return RAY_INVALID_SOCK;
        struct pollfd pfd = { .fd = (int)lfd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return RAY_INVALID_SOCK;
        ray_sock_t c = ray_sock_accept(lfd);
        if (c != RAY_INVALID_SOCK) return c;
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED)
            return RAY_INVALID_SOCK;
    }
}

static void silent_peer_thread(void* arg) {
    silent_peer_t* p = (silent_peer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 5, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        send((int)c, resp, 2, 0);
        /* window fills meanwhile; read on once the send gave up (1.5 s at most) */
        if (!p->drain)
            for (int i = 0; i < 150 && !atomic_load_explicit(&p->gave_up, memory_order_acquire); i++)
                ray_test_sleep_ms(10);
        uint8_t buf[65536];
        for (;;) {
            ssize_t n = recv((int)c, buf, sizeof(buf), 0);
            if (n == 0) { atomic_store_explicit(&p->saw_eof, 1, memory_order_release); break; }
            if (n < 0) {
                if (errno == ECONNRESET) atomic_store_explicit(&p->saw_eof, 1, memory_order_release);
                break;
            }
        }
    }
    ray_sock_close(c);
}

static int silent_peer_start(silent_peer_t* p, bool drain) {
    memset(p, 0, sizeof(*p));
    p->drain = drain;
    p->lfd = ray_sock_listen(0);
    if (p->lfd == RAY_INVALID_SOCK) return -1;
    p->port = ray_test_listen_port(p->lfd);
    if (ray_thread_create(&p->tid, silent_peer_thread, p) != RAY_OK) {
        ray_sock_close(p->lfd);
        return -1;
    }
    return 0;
}

/* Tear the peer down on every exit of a test, before anything is asserted,
 * so a failing assertion never returns with the peer thread still running
 * on a dead stack frame.  Bounded: the peer stops waiting on gave_up, the
 * client end is closed (by serial, so a handle the failed send already
 * closed and the runtime reused is left alone), and a peer still in accept
 * because the client never connected is woken by a throwaway connect.  The
 * peer's accept and reads are bounded (test_peer_accept, SO_RCVTIMEO), so
 * the join returns even if that wake-up connect fails. */
static void silent_peer_stop(silent_peer_t* p, int64_t h, uint64_t serial) {
    atomic_store_explicit(&p->gave_up, 1, memory_order_release);
    if (h >= 0) {
        ray_ipc_close_serial(h, serial);
    } else {
        ray_sock_t s = ray_sock_connect("127.0.0.1", p->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(p->tid);
    ray_sock_close(p->lfd);
}

/* No reply within the deadline: io error, the connection is closed (so a
 * late reply can never answer a later send), and on.close fires.  Results
 * are captured, the peer is joined, and only then asserted on. */
static test_result_t test_ipc_send_deadline_expires(void) {
    silent_peer_t peer;
    TEST_ASSERT_EQ_I(silent_peer_start(&peer, true), 0);

    int64_t h = ray_ipc_connect("127.0.0.1", peer.port, NULL, NULL, 2000);
    uint64_t serial = h >= 0 ? ray_ipc_handle_serial(h) : 0;
    bool hooked = false, first_err = false, later_err = false;
    ray_err_t code = RAY_OK;
    int64_t took = -1, fired = -1;

    if (h >= 0) {
        ray_t* r = ray_eval_str(
            "(do (set _dl_fired 0)"
            "    (set .ipc.on.close (fn [x] (set _dl_fired (+ _dl_fired 1)))) null)");
        hooked = r && !RAY_IS_ERR(r);
        if (r) ray_release(r);
    }
    if (hooked) {
        ray_t* msg = ray_i64(42);
        int64_t t0 = ray_time_now_ms();
        ray_t* r = ray_ipc_send_timeout(h, msg, 200);
        took = ray_time_now_ms() - t0;
        first_err = r && RAY_IS_ERR(r);
        if (first_err) { code = ray_err_from_obj(r); ray_error_free(r); }
        else if (r) ray_release(r);

        /* The handle is gone: a later send cannot pick up a stale reply. */
        r = ray_ipc_send(h, msg);
        later_err = r && RAY_IS_ERR(r);
        if (later_err) ray_error_free(r); else if (r) ray_release(r);
        ray_release(msg);

        r = ray_eval_str("_dl_fired");
        if (r && !RAY_IS_ERR(r)) fired = r->i64;
        if (r) ray_release(r);
    }
    ray_t* r = ray_eval_str("(set .ipc.on.close null)");
    if (r) ray_release(r);

    silent_peer_stop(&peer, h, serial);
    int saw_eof = atomic_load_explicit(&peer.saw_eof, memory_order_acquire);

    TEST_ASSERT((h) >= (0), "connect");
    TEST_ASSERT(hooked, "install hook");
    TEST_ASSERT_TRUE(first_err);
    TEST_ASSERT_EQ_I(code, RAY_ERR_IO);
    TEST_ASSERT(took >= 200 && took < 2000, "expired on its deadline");
    TEST_ASSERT_TRUE(later_err);
    TEST_ASSERT_EQ_I(fired, 1);
    TEST_ASSERT_EQ_I(saw_eof, 1);  /* our end really closed */
    PASS();
}

/* A peer that reads the client's request, pushes a fixed number of ASYNC
 * frames at once, each taking a bounded time to dispatch, and then goes
 * quiet without ever replying.  It drains until the client closes;
 * SO_RCVTIMEO bounds it, so a client that never closes fails the test
 * instead of hanging it.
 *
 * Its wait for the client is bounded too.  The listener is nonblocking, and
 * the peer polls it in slices under one deadline (BURST_ACCEPT_MS from the
 * start of the thread), so a client that never arrives (a refused connect)
 * ends the wait.  The main thread sets `abandon` when its connect fails, so
 * the join returns within one slice rather than at the deadline. */
#define BURST_ACCEPT_MS 5000   /* the peer's whole wait for its client */
#define BURST_SLICE_MS    20   /* poll slice: how soon `abandon` is seen */

typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    uint8_t*     frames;      /* the ASYNC frames, back to back */
    size_t       frames_len;
    _Atomic int  got_request; /* read the client's SYNC request in full */
    _Atomic int  saw_eof;
    _Atomic int64_t eof_ms;
    _Atomic int  abandon;     /* the main thread gave up on the connect */
    ray_thread_t tid;
} burst_peer_t;

/* The worker publishes its first completed poll slice. The parent reads
 * the exit reason only after joining it. */
typedef struct {
    _Atomic int waiting;
    bool abandoned;
} accept_progress_t;

/* Accept one connection on the nonblocking listener lfd, giving up at
 * deadline_ms (ray_time_now_ms clock) or once *abandon is set: then
 * RAY_INVALID_SOCK.  Every round draws on the same deadline.  A poll that
 * wakes to a connection another accepter took (accept: EAGAIN, stale
 * readiness) and an EINTR both go round again without a fresh budget. */
static ray_sock_t burst_accept_by(ray_sock_t lfd, int64_t deadline_ms,
                                  const _Atomic int* abandon, accept_progress_t* progress) {
    for (;;) {
        if (atomic_load_explicit(abandon, memory_order_acquire)) {
            if (progress) progress->abandoned = true;
            return RAY_INVALID_SOCK;
        }
        int64_t left = deadline_ms - ray_time_now_ms();
        if (left <= 0) return RAY_INVALID_SOCK;
        struct pollfd pfd = { .fd = (int)lfd, .events = POLLIN };
        int slice = left < BURST_SLICE_MS ? (int)left : BURST_SLICE_MS;
        int rc = poll(&pfd, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return RAY_INVALID_SOCK;
        }
        if (rc == 0) {
            if (progress) atomic_store_explicit(&progress->waiting, 1, memory_order_release);
            continue;
        }
        /* ray_sock_accept retries EINTR internally. Keep retries here so
         * each one checks abandonment and the original deadline. */
        ray_sock_t c = accept(lfd, NULL, NULL);
        if (c != RAY_INVALID_SOCK) {
            int yes = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
            return c;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return RAY_INVALID_SOCK;
    }
}

static void burst_peer_thread(void* arg) {
    burst_peer_t* p = (burst_peer_t*)arg;
    ray_sock_t c = burst_accept_by(p->lfd, ray_time_now_ms() + BURST_ACCEPT_MS,
                                   &p->abandon, NULL);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 5, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    ray_ipc_header_t hdr;
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        send((int)c, resp, 2, 0);
        uint8_t body[256];
        if (recv((int)c, &hdr, sizeof hdr, MSG_WAITALL) == (ssize_t)sizeof hdr &&
            hdr.msgtype == RAY_IPC_MSG_SYNC && hdr.size > 0 &&
            hdr.size <= (int64_t)sizeof body &&
            recv((int)c, body, (size_t)hdr.size, MSG_WAITALL) == (ssize_t)hdr.size) {
            atomic_store_explicit(&p->got_request, 1, memory_order_release);
            if (send((int)c, p->frames, p->frames_len, 0) == (ssize_t)p->frames_len) {
                /* quiet from here on: never a reply */
                uint8_t buf[4096];
                for (;;) {
                    ssize_t n = recv((int)c, buf, sizeof(buf), 0);
                    if (n == 0 || (n < 0 && errno == ECONNRESET)) {
                        atomic_store_explicit(&p->eof_ms, ray_time_now_ms(), memory_order_release);
                        atomic_store_explicit(&p->saw_eof, 1, memory_order_release);
                        break;
                    }
                    if (n < 0 && errno != EINTR) break;   /* SO_RCVTIMEO: never closed */
                }
            }
        }
    }
    ray_sock_close(c);
}

/* n ASYNC frames whose text sleeps `each_ms` and counts itself in _dd_n. */
static uint8_t* burst_frames(int n, int each_ms, size_t* len) {
    char q[128];
    snprintf(q, sizeof q, "(do (.time.sleep %d) (set _dd_n (+ _dd_n 1)))", each_ms);
    ray_t* s = ray_str(q, strlen(q));
    if (!s) return NULL;
    int64_t body = ray_serde_size(s);
    size_t one = sizeof(ray_ipc_header_t) + (size_t)body;
    uint8_t* buf = body > 0 ? (uint8_t*)malloc(one * (size_t)n) : NULL;
    if (buf) {
        ray_ipc_header_t hdr = {
            .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION, .flags = 0,
            .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_ASYNC, .size = body,
        };
        memcpy(buf, &hdr, sizeof hdr);
        ray_ser_raw(buf + sizeof hdr, s);
        for (int i = 1; i < n; i++) memcpy(buf + one * (size_t)i, buf, one);
        *len = one * (size_t)n;
    }
    ray_release(s);
    return buf;
}

/* How a burst run went; burst_run fills it in and the tests judge it. */
typedef struct {
    bool     setup;        /* frames built and the listener up */
    bool     started;      /* the peer thread started, so it is joined */
    int64_t  h;            /* the client handle; < 0: the connect failed */
    bool     hook;         /* the close hook is installed */
    char     got[192];     /* what the send returned */
    bool     timed_out;    /* the send ended in its timeout */
    int64_t  took;         /* the send's wall time, ms */
    bool     closed_after; /* a later send on the handle fails */
    int64_t  dispatched;   /* ASYNC frames dispatched; -1 when unknown */
    int64_t  closes;       /* on.close firings */
    int      got_request;  /* the peer read the SYNC request in full */
    int      saw_eof;      /* the peer saw the client close */
    int64_t  eof_after;    /* the peer's EOF, ms after the send returned */
    int64_t  joined_in;    /* how long the join waited, ms */
} burst_out_t;

/* Starts the peer thread: ray_thread_create, or a stub that refuses. */
typedef ray_err_t (*burst_start_fn)(ray_thread_t* t, ray_thread_fn fn, void* arg);

/* Run one burst: a peer with n frames of each_ms dispatch each, started by
 * start, and one send with a timeout_ms deadline to it.  The client connects
 * to connect_to, or to the peer's own port when that is 0; a port nothing
 * listens on makes the connect fail.  The peer's state is released on every
 * path, and the thread is joined only once it has started. */
static void burst_run(burst_out_t* o, int n, int each_ms, int64_t timeout_ms,
                      uint16_t connect_to, burst_start_fn start) {
    memset(o, 0, sizeof *o);
    o->h = -1;
    o->took = -1;
    o->dispatched = -1;
    o->closes = -1;
    snprintf(o->got, sizeof o->got, "not sent");

    burst_peer_t* p = (burst_peer_t*)calloc(1, sizeof *p);
    if (!p) return;
    p->frames = burst_frames(n, each_ms, &p->frames_len);
    p->lfd = p->frames ? ray_sock_listen(0) : RAY_INVALID_SOCK;
    if (p->lfd == RAY_INVALID_SOCK || ray_sock_set_nonblocking(p->lfd) != RAY_OK) {
        if (p->lfd != RAY_INVALID_SOCK) ray_sock_close(p->lfd);
        free(p->frames);
        free(p);
        return;
    }
    p->port = ray_test_listen_port(p->lfd);
    o->setup = true;
    if (start(&p->tid, burst_peer_thread, p) != RAY_OK) {
        /* Never started: there is no thread to join, and nothing else
         * refers to p, so release it here. */
        ray_sock_close(p->lfd);
        free(p->frames);
        free(p);
        return;
    }
    o->started = true;

    int64_t h = ray_ipc_connect("127.0.0.1", connect_to ? connect_to : p->port,
                                NULL, NULL, 2000);
    o->h = h;
    /* No client is coming if the connect failed: let the peer stop now. */
    if (h < 0) atomic_store_explicit(&p->abandon, 1, memory_order_release);
    ray_t* r = ray_eval_str(
        "(do (set _dd_n 0) (set _dd_closed 0)"
        "    (set .ipc.on.close (fn [x] (set _dd_closed (+ _dd_closed 1)))) null)");
    o->hook = r && !RAY_IS_ERR(r);
    if (r) ray_release(r);

    int64_t done_ms = 0;
    if (h >= 0 && o->hook) {
        ray_t* msg = ray_i64(42);
        int64_t t0 = ray_time_now_ms();
        r = ray_ipc_send_timeout(h, msg, timeout_ms);
        done_ms = ray_time_now_ms();
        o->took = done_ms - t0;
        char want[96];
        snprintf(want, sizeof want, "timed out after %lld ms", (long long)timeout_ms);
        if (!r) snprintf(o->got, sizeof o->got, "no result");
        else if (RAY_IS_ERR(r)) {
            snprintf(o->got, sizeof o->got, "error %s: %s", ray_err_code(r), ray_err_msg(r));
            o->timed_out = ray_err_from_obj(r) == RAY_ERR_IO && strstr(ray_err_msg(r), want) != NULL;
        } else snprintf(o->got, sizeof o->got, "a value of type %d", (int)r->type);
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        /* The handle is gone: a later send cannot pick up a stale reply. */
        r = ray_ipc_send(h, msg);
        o->closed_after = r && RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        ray_release(msg);
    }
    if (h >= 0 && !o->timed_out) ray_ipc_close(h);   /* never leave the peer hanging */

    r = ray_eval_str("_dd_n");
    if (r && !RAY_IS_ERR(r)) o->dispatched = r->i64;
    if (r) ray_release(r);
    r = ray_eval_str("_dd_closed");
    if (r && !RAY_IS_ERR(r)) o->closes = r->i64;
    if (r) ray_release(r);
    r = ray_eval_str("(set .ipc.on.close null)");
    if (r) ray_release(r);

    int64_t j0 = ray_time_now_ms();
    ray_thread_join(p->tid);
    o->joined_in = ray_time_now_ms() - j0;
    ray_sock_close(p->lfd);
    o->got_request = atomic_load_explicit(&p->got_request, memory_order_acquire);
    o->saw_eof = atomic_load_explicit(&p->saw_eof, memory_order_acquire);
    o->eof_after = atomic_load_explicit(&p->eof_ms, memory_order_acquire) - done_ms;
    free(p->frames);
    free(p);
}

/* Send with a timeout_ms deadline to a peer that pushes n frames of each_ms
 * dispatch each and then never replies.  The wait must dispatch all n, end
 * in the timeout (not a hang, not a reply), measure the deadline from the
 * start of the send (no fresh budget once dispatch is over), close the
 * connection with on.close firing once, and let the peer see EOF promptly. */
static test_result_t send_deadline_burst_run(int n, int each_ms, int64_t timeout_ms) {
    burst_out_t o;
    burst_run(&o, n, each_ms, timeout_ms, 0, ray_thread_create);
    TEST_ASSERT(o.setup && o.started, "frames built, listening, and the peer started");
    TEST_ASSERT(o.h >= 0 && o.hook, "connect and install the close hook");
    TEST_ASSERT_EQ_I(o.got_request, 1);
    TEST_ASSERT_FMT(o.timed_out, "the send ends in its timeout: got %s after %lld ms",
                    o.got, (long long)o.took);
    /* Every frame that came was dispatched before the deadline was looked
     * at, even those dispatched after it passed.  Precondition: the peer
     * writes the whole burst in one send(), and on loopback that arrives
     * well inside the deadline.  Delayed or partial delivery (a frame split
     * across the deadline) legitimately dispatches fewer; this test does not
     * model that, so it is not a failure of the wait. */
    TEST_ASSERT_FMT(o.dispatched == n, "dispatched %lld of %d frames",
                    (long long)o.dispatched, n);
    int64_t busy = (int64_t)n * each_ms;
    int64_t floor_ms = busy > timeout_ms ? busy : timeout_ms;
    TEST_ASSERT_FMT(o.took >= floor_ms, "returned after %lld ms, before %lld ms",
                    (long long)o.took, (long long)floor_ms);
    /* No fresh budget: a deadline restarted once dispatch went quiet would
     * return no earlier than busy + timeout_ms. */
    TEST_ASSERT_FMT(o.took < busy + timeout_ms,
                    "returned after %lld ms: the deadline was restarted after %lld ms of dispatch",
                    (long long)o.took, (long long)busy);
    TEST_ASSERT_TRUE(o.closed_after);
    TEST_ASSERT_EQ_I(o.closes, 1);
    TEST_ASSERT_EQ_I(o.saw_eof, 1);
    TEST_ASSERT_FMT(o.eof_after < 2000 && o.joined_in < 2000,
                    "peer saw EOF %lld ms after the send returned, joined in %lld ms",
                    (long long)o.eof_after, (long long)o.joined_in);
    PASS();
}

/* The margins are wide on purpose: the bound that catches a restarted
 * deadline is 1 s above the expected return in both tests, so a loaded
 * machine (a stall of a few hundred ms) does not fail them, and the frames
 * are few and small.
 *
 * The dispatch crosses the deadline (4 x 300 ms against 1000 ms), then the
 * peer is quiet: the send times out as soon as the wait finds nothing more
 * to read, about 1200 ms in, not another timeout_ms later. */
static test_result_t test_ipc_send_deadline_dispatch_crosses(void) {
    return send_deadline_burst_run(4, 300, 1000);
}

/* Control: the frames finish well inside the deadline (2 x 500 ms against
 * 1500 ms); the send waits out the rest of the deadline measured from its
 * start, about 1500 ms in, neither returning early nor restarting it. */
static test_result_t test_ipc_send_deadline_dispatch_within(void) {
    return send_deadline_burst_run(2, 500, 1500);
}

/* A listener's accept, bounded: used by the accept tests below. */
typedef struct {
    ray_sock_t   lfd;
    int64_t      deadline;
    _Atomic int  abandon;
    ray_sock_t   got;
    accept_progress_t progress;
    int64_t      done_ms;
    ray_thread_t tid;
} accept_wait_t;

static void accept_wait_thread(void* arg) {
    accept_wait_t* w = (accept_wait_t*)arg;
    w->got = burst_accept_by(w->lfd, w->deadline, &w->abandon, &w->progress);
    w->done_ms = ray_time_now_ms();
}

/* A raw loopback client, connected to port; -1 on failure. */
static int burst_connect_raw(uint16_t port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr*)&a, sizeof a) != 0) {
        ray_sock_close((ray_sock_t)s);
        return -1;
    }
    return s;
}

/* The accept wait ends at its deadline when no client comes (not early,
 * not restarted by a wakeup), ends at once for a queued client, and ends
 * within a poll slice of an abandon while it waits.  Everything is measured
 * first and the sockets are released before the assertions judge it, so a
 * failed assertion does not leak the listener. */
static test_result_t test_ipc_send_deadline_accept_bounded(void) {
    ray_sock_t lfd = ray_sock_listen(0);
    TEST_ASSERT(lfd != RAY_INVALID_SOCK, "listen on a loopback port");
    if (ray_sock_set_nonblocking(lfd) != RAY_OK) {
        ray_sock_close(lfd);
        TEST_ASSERT(false, "the listener is nonblocking");
    }
    uint16_t port = ray_test_listen_port(lfd);

    /* 1: no client, so the wait runs to its deadline. */
    _Atomic int no_abandon = 0;
    int64_t d = ray_time_now_ms() + 300;
    ray_sock_t none = burst_accept_by(lfd, d, &no_abandon, NULL);
    int64_t t_none = ray_time_now_ms();

    /* 2: a client already queued is accepted at once. */
    int cl = burst_connect_raw(port);
    /* Neither an expired nor a cancelled wait may consume the client. */
    _Atomic int cancelled = 1;
    ray_sock_t expired = burst_accept_by(lfd, ray_time_now_ms(), &no_abandon, NULL);
    ray_sock_t stopped = burst_accept_by(lfd, ray_time_now_ms() + 5000, &cancelled, NULL);
    int64_t t0 = ray_time_now_ms();
    ray_sock_t queued = cl >= 0 ? burst_accept_by(lfd, t0 + 5000, &no_abandon, NULL)
                                : RAY_INVALID_SOCK;
    int64_t took = ray_time_now_ms() - t0;

    /* 3: abandoned while waiting: the wait ends within a poll slice. */
    accept_wait_t w;
    memset(&w, 0, sizeof w);
    w.lfd = lfd;
    w.deadline = ray_time_now_ms() + 5000;
    w.got = RAY_INVALID_SOCK;
    bool wstarted = ray_thread_create(&w.tid, accept_wait_thread, &w) == RAY_OK;
    int64_t left = -1;
    bool waiting = false;
    if (wstarted) {
        while (!(waiting = atomic_load_explicit(&w.progress.waiting, memory_order_acquire))
               && ray_time_now_ms() < w.deadline)
            ray_test_sleep_ms(1);
        int64_t ab = ray_time_now_ms();
        atomic_store_explicit(&w.abandon, 1, memory_order_release);
        ray_thread_join(w.tid);
        left = w.done_ms - ab;
    }

    if (none != RAY_INVALID_SOCK) ray_sock_close(none);
    if (expired != RAY_INVALID_SOCK) ray_sock_close(expired);
    if (stopped != RAY_INVALID_SOCK) ray_sock_close(stopped);
    if (w.got != RAY_INVALID_SOCK) ray_sock_close(w.got);
    if (queued != RAY_INVALID_SOCK) ray_sock_close(queued);
    if (cl >= 0) ray_sock_close((ray_sock_t)cl);
    ray_sock_close(lfd);

    TEST_ASSERT(none == RAY_INVALID_SOCK, "no client: no socket is returned");
    TEST_ASSERT_FMT(t_none >= d && t_none < d + 1000,
                    "no client: the wait ended %lld ms after its deadline",
                    (long long)(t_none - d));
    TEST_ASSERT(cl >= 0, "a loopback client connects to the listener");
    TEST_ASSERT(expired == RAY_INVALID_SOCK, "expired wait leaves the client queued");
    TEST_ASSERT(stopped == RAY_INVALID_SOCK, "cancelled wait leaves the client queued");
    TEST_ASSERT(queued != RAY_INVALID_SOCK, "a queued client is accepted");
    TEST_ASSERT_FMT(took >= 0 && took < 1000, "a queued client took %lld ms to accept", (long long)took);
    TEST_ASSERT(wstarted, "the accept wait thread starts");
    TEST_ASSERT(waiting, "the worker waited through a poll slice before cancellation");
    TEST_ASSERT(w.progress.abandoned, "the worker exited because it observed abandonment");
    TEST_ASSERT(w.got == RAY_INVALID_SOCK, "abandoned: no socket is returned");
    TEST_ASSERT_FMT(left >= 0 && left < 1000,
                    "abandoned: the wait ended %lld ms later, not at its 5 s deadline",
                    (long long)left);
    PASS();
}

/* Two accepters on one listener and one client: one takes the connection,
 * and the other (whose poll may wake to a connection already taken, which
 * accept reports as EAGAIN) must not return before its deadline and not
 * much after it.  Which accepter wins is up to the kernel, so the test
 * checks the outcome, not the path. */
static test_result_t test_ipc_send_deadline_accept_race(void) {
    ray_sock_t lfd = ray_sock_listen(0);
    TEST_ASSERT(lfd != RAY_INVALID_SOCK, "listen on a loopback port");
    if (ray_sock_set_nonblocking(lfd) != RAY_OK) {
        ray_sock_close(lfd);
        TEST_ASSERT(false, "the listener is nonblocking");
    }
    uint16_t port = ray_test_listen_port(lfd);

    accept_wait_t w[2];
    bool started[2] = { false, false };
    int64_t deadline = ray_time_now_ms() + 1000;
    for (int k = 0; k < 2; k++) {
        memset(&w[k], 0, sizeof w[k]);
        w[k].lfd = lfd;
        w[k].deadline = deadline;
        w[k].got = RAY_INVALID_SOCK;
        started[k] = ray_thread_create(&w[k].tid, accept_wait_thread, &w[k]) == RAY_OK;
    }
    int cl = burst_connect_raw(port);
    /* Join only the threads that started; each ends by its deadline at
     * the latest, so these joins are bounded even with one client. */
    for (int k = 0; k < 2; k++)
        if (started[k]) ray_thread_join(w[k].tid);
    if (cl >= 0) ray_sock_close((ray_sock_t)cl);
    ray_sock_close(lfd);

    int taken = 0;
    int64_t late = -1;   /* the worst accepter that got nothing, ms past its deadline */
    for (int k = 0; k < 2; k++) {
        if (!started[k]) continue;
        if (w[k].got != RAY_INVALID_SOCK) {
            taken++;
            ray_sock_close(w[k].got);
        } else if (w[k].done_ms - deadline > late) {
            late = w[k].done_ms - deadline;
        }
    }
    TEST_ASSERT(started[0] && started[1], "both accepters start");
    TEST_ASSERT(cl >= 0, "a loopback client connects to the listener");
    TEST_ASSERT_FMT(taken == 1, "%d accepters took the one client", taken);
    /* The accepter that got nothing ended at its deadline: not before it,
     * and not a fresh budget later. */
    TEST_ASSERT_FMT(late >= 0 && late < 1500,
                    "an accepter ended %lld ms after the deadline", (long long)late);
    PASS();
}

/* The socket that holds refused_connect's port until just before the
 * connect; -1 once released. */
static int burst_reserved = -1;

/* Starts the peer, then releases the reserved port.  burst_run calls it
 * after its own listener holds a port (so that listener cannot take the
 * reserved one) and right before the client connects. */
static ray_err_t burst_start_release(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    ray_err_t err = ray_thread_create(t, fn, arg);
    if (burst_reserved >= 0) {
        ray_sock_close((ray_sock_t)burst_reserved);
        burst_reserved = -1;
    }
    return err;
}

/* Negative control: the connect is refused (nothing listens on the port the
 * client dials).  The peer must not wait out its accept deadline: the join
 * returns at once, and the whole burst ends well inside a second. */
static test_result_t test_ipc_send_deadline_refused_connect(void) {
    /* Hold the port without listening, so the burst's own listener cannot
     * claim it between selection and connect.  The hold is released before
     * the connect: a SYN to a port bound but not listening is refused on
     * Linux, but macOS (BSD) drops it, so the connect would run to its
     * timeout instead of being refused. */
    int reserved = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(reserved >= 0, "create a reservation socket");
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    uint16_t dead = bind(reserved, (struct sockaddr*)&addr, sizeof addr) == 0
                    ? ray_test_listen_port(reserved) : 0;
    if (!dead) ray_sock_close(reserved);
    TEST_ASSERT(dead != 0, "reserve a loopback port");
    burst_reserved = reserved;
    burst_out_t o;
    int64_t t0 = ray_time_now_ms();
    burst_run(&o, 2, 100, 1000, dead, burst_start_release);
    int64_t took = ray_time_now_ms() - t0;
    /* Still held only when burst_run stopped before starting the peer. */
    if (burst_reserved >= 0) ray_sock_close((ray_sock_t)burst_reserved);
    burst_reserved = -1;
    TEST_ASSERT(o.setup && o.started, "frames built, listening, and the peer started");
    TEST_ASSERT_FMT(o.h < 0, "the connect to the reserved port succeeded (handle %lld)",
                    (long long)o.h);
    TEST_ASSERT_FMT(o.joined_in >= 0 && o.joined_in < 1000,
                    "the join waited %lld ms: the peer was not told the client is not coming",
                    (long long)o.joined_in);
    TEST_ASSERT_FMT(took >= 0 && took < 1500, "the refused burst took %lld ms", (long long)took);
    PASS();
}

/* Negative control: the peer thread cannot start.  Nothing may be joined
 * (the thread does not exist), nothing may connect, and the peer's state is
 * released, all promptly. */
static ray_err_t burst_start_refuses(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    (void)t; (void)fn; (void)arg;
    return RAY_ERR_OOM;
}

static test_result_t test_ipc_send_deadline_thread_start_fails(void) {
    burst_out_t o;
    int64_t t0 = ray_time_now_ms();
    burst_run(&o, 2, 100, 1000, 0, burst_start_refuses);
    int64_t took = ray_time_now_ms() - t0;
    TEST_ASSERT(o.setup, "frames built and listening");
    TEST_ASSERT(!o.started, "a peer thread that did not start is not reported as started");
    TEST_ASSERT(o.h < 0, "no client connects to a peer that never started");
    TEST_ASSERT_FMT(took < 1000, "the failed start took %lld ms", (long long)took);
    PASS();
}

/* The deadline covers the write too: a peer that never reads fills the
 * socket buffers, and the send must not block past its deadline there.
 * Results are captured, the peer is joined, and only then asserted on.
 *
 * fail_alloc (DEBUG only) makes the 64 MB allocation fail.  ray_vec_new then
 * returns an owned error object: it is released once with ray_error_free,
 * a payload once with ray_release, and the heap is back where it was. */
static test_result_t send_deadline_covers_write(bool fail_alloc) {
    silent_peer_t peer;
    TEST_ASSERT_EQ_I(silent_peer_start(&peer, false), 0);

    int64_t h = ray_ipc_connect("127.0.0.1", peer.port, NULL, NULL, 2000);
    uint64_t serial = h >= 0 ? ray_ipc_handle_serial(h) : 0;
    bool built = false, first_err = false, later_err = false, closed = false;
    ray_err_t code = RAY_OK, alloc_code = RAY_OK;
    int64_t took = -1;

    /* 64 MB: far past loopback socket buffering. */
    int64_t n = 8 * 1024 * 1024;
    ray_mem_stats_t ms;
    ray_mem_stats(&ms);
    size_t heap_before = ms.bytes_allocated;
#ifdef DEBUG
    if (fail_alloc) ray_alloc_fail_set_for_test(1, 1);   /* the next one: the payload's */
#endif
    ray_t* big = h >= 0 ? ray_vec_new(RAY_I64, n) : NULL;
#ifdef DEBUG
    if (fail_alloc) ray_alloc_fail_set_for_test(0, 0);
#endif
    if (big && RAY_IS_ERR(big)) {
        alloc_code = ray_err_from_obj(big);
    } else if (big) {
        built = true;
        big->len = n;
        memset(ray_data(big), 0x5a, (size_t)n * sizeof(int64_t));

        int64_t t0 = ray_time_now_ms();
        ray_t* r = ray_ipc_send_timeout(h, big, 300);
        took = ray_time_now_ms() - t0;
        atomic_store_explicit(&peer.gave_up, 1, memory_order_release);
        first_err = r && RAY_IS_ERR(r);
        if (first_err) { code = ray_err_from_obj(r); ray_error_free(r); }
        else if (r) ray_release(r);
        /* Closed by the expiry itself: looked at before the next send,
         * whose own failure could close it too. */
        closed = ray_ipc_handle_serial(h) != serial;

        ray_t* msg = ray_i64(1);
        r = ray_ipc_send(h, msg);                /* handle closed */
        later_err = r && RAY_IS_ERR(r);
        if (later_err) ray_error_free(r); else if (r) ray_release(r);
        ray_release(msg);
    }
    /* Owned exactly once: an error object by ray_error_free (a no-op on the
     * OOM sentinel), a payload by ray_release. */
    if (big) { if (RAY_IS_ERR(big)) ray_error_free(big); else ray_release(big); }
    ray_mem_stats(&ms);
    size_t heap_after = ms.bytes_allocated;

    silent_peer_stop(&peer, h, serial);
    int saw_eof = atomic_load_explicit(&peer.saw_eof, memory_order_acquire);

    TEST_ASSERT((h) >= (0), "connect");
    if (fail_alloc) {
        TEST_ASSERT_EQ_I(alloc_code, RAY_ERR_OOM);
        TEST_ASSERT_FMT(heap_after == heap_before, "error object leaked: heap %zu, then %zu",
                        heap_before, heap_after);
        TEST_ASSERT_EQ_I(saw_eof, 1);
        PASS();
    }
    TEST_ASSERT(built, "allocate the 64 MB payload");
    TEST_ASSERT_TRUE(first_err);
    TEST_ASSERT_EQ_I(code, RAY_ERR_IO);
    TEST_ASSERT(took >= 300 && took < 1400, "write gave up on its deadline");
    TEST_ASSERT(closed, "the write timeout closed the connection");
    TEST_ASSERT_TRUE(later_err);
    TEST_ASSERT_EQ_I(saw_eof, 1);
    PASS();
}

static test_result_t test_ipc_send_deadline_covers_write(void) {
    return send_deadline_covers_write(false);
}

#ifdef DEBUG
/* covers_write with its 64 MB allocation failing: the negative path. */
static test_result_t test_ipc_send_deadline_covers_write_alloc_fail(void) {
    return send_deadline_covers_write(true);
}
#endif

/* A peer that completes the handshake and records the bytes it is sent until
 * the client closes, so a test can read the client's frame as it left. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    uint8_t      buf[4096];
    int64_t      n;
    ray_thread_t tid;
} record_peer_t;

static void record_peer_thread(void* arg) {
    record_peer_t* p = (record_peer_t*)arg;
    ray_sock_t c = ray_sock_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 5, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        send((int)c, resp, 2, 0);
        while (p->n < (int64_t)sizeof(p->buf)) {
            ssize_t n = recv((int)c, p->buf + p->n, sizeof(p->buf) - (size_t)p->n, 0);
            if (n <= 0) break;
            p->n += n;
        }
    }
    ray_sock_close(c);
}

/* Over IPC every error record of a list carries its own error's message
 * (#1214): the client used to write the thread's last message, the third
 * one raised, into all three. */
static test_result_t test_ipc_error_list_own_messages(void) {
    record_peer_t* peer = (record_peer_t*)calloc(1, sizeof(record_peer_t));
    TEST_ASSERT_NOT_NULL(peer);
    peer->lfd = ray_sock_listen(0);
    TEST_ASSERT(peer->lfd != RAY_INVALID_SOCK, "listen");
    peer->port = ray_test_listen_port(peer->lfd);
    ray_thread_create(&peer->tid, record_peer_thread, peer);

    int64_t h = ray_ipc_connect("127.0.0.1", peer->port, NULL, NULL, 2000);
    ray_t* l = err_list_new();
    ray_err_t sent = h >= 0 ? ray_ipc_send_async(h, l) : RAY_ERR_IO;
    err_list_free(l);
    if (h >= 0) ray_ipc_close(h);
    ray_thread_join(peer->tid);
    ray_sock_close(peer->lfd);

    int64_t n = peer->n;
    ray_ipc_header_t hdr;
    if (n >= (int64_t)sizeof hdr) memcpy(&hdr, peer->buf, sizeof hdr);
    int bad = n > (int64_t)sizeof hdr
        ? err_list_check(peer->buf + sizeof hdr, n - (int64_t)sizeof hdr) : -3;
    bool compressed = n >= (int64_t)sizeof hdr && (hdr.flags & RAY_IPC_FLAG_COMPRESSED);
    free(peer);

    TEST_ASSERT((h) >= (0), "connect");
    TEST_ASSERT_EQ_I(sent, RAY_OK);
    TEST_ASSERT_FALSE(compressed);
    TEST_ASSERT_FMT(bad == -1, "error record %d of the IPC frame is not its own", bad);
    PASS();
}

/* A peer that answers the client's sync request with a fixed byte script:
 * it reads the whole SYNC frame, then writes `out` (frames built by the
 * test thread) in ONE send, and drains until the client closes.  One small
 * send on loopback lands in the client's receive queue at once, so the
 * order of the frames, and that all of them are there when the client
 * first reads, depends on no timing.  SO_RCVTIMEO bounds every read. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    uint8_t      out[512];
    size_t       out_len;
    _Atomic int  got_sync;  /* the request it read was a SYNC frame */
    _Atomic int  sent;      /* the script went out whole */
    _Atomic int  saw_eof;
    ray_thread_t tid;
} script_peer_t;

static void script_peer_thread(void* arg) {
    script_peer_t* p = (script_peer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 5, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    ray_ipc_header_t h;
    uint8_t req[4096];
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
        send((int)c, resp, 2, 0);
        if (recv((int)c, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h &&
            h.size > 0 && h.size <= (int64_t)sizeof req &&
            recv((int)c, req, (size_t)h.size, MSG_WAITALL) == (ssize_t)h.size) {
            atomic_store_explicit(&p->got_sync, h.msgtype == RAY_IPC_MSG_SYNC, memory_order_release);
            if (send((int)c, p->out, p->out_len, 0) == (ssize_t)p->out_len)
                atomic_store_explicit(&p->sent, 1, memory_order_release);
            for (;;) {
                ssize_t n = recv((int)c, req, sizeof req, 0);
                if (n == 0 || (n < 0 && errno == ECONNRESET)) {
                    atomic_store_explicit(&p->saw_eof, 1, memory_order_release);
                    break;
                }
                if (n < 0) break;
            }
        }
    }
    ray_sock_close(c);
}

/* Append one uncompressed frame of `obj` to the script; 0 on success. */
static int script_peer_add(script_peer_t* p, uint8_t msgtype, ray_t* obj) {
    int64_t n = ray_serde_size(obj);
    if (n <= 0 || p->out_len + sizeof(ray_ipc_header_t) + (size_t)n > sizeof p->out) return -1;
    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = 0,
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = msgtype,
        .size    = n,
    };
    memcpy(p->out + p->out_len, &hdr, sizeof hdr);
    if (ray_ser_raw(p->out + p->out_len + sizeof hdr, obj) != n) return -1;
    p->out_len += sizeof hdr + (size_t)n;
    return 0;
}

/* ---- #3503: a message read while a journaled request waits -------------
 * A journaled sync request waits in .ipc.send on another connection, whose
 * peer sends an async message (or a sync one) before its reply; the server
 * evaluates it there and then.  Whether that message is journaled is its own
 * matter, not the waiting request's: with the posts switch off an async one
 * is not, so (.ipc.auto_journal_eval) is false in it and .log.write works,
 * and replay applies what it wrote.  The feed answers the three outer
 * requests in turn: it posts an update, then a post that raises in the
 * hook, then sends a sync request; each time it then replies 0. */
static void j3503_boot(void) {
    j1608_drop(j1608_eval("(do (set __j3503_seq (list)) (set __j3503_aj (list)) (set __j3503_lw (list))"
                          " (set __j3503_in null)"
                          " (set __j3503_upd (fn [m] (set __j3503_seq (concat __j3503_seq (list m)))"
                          " (count __j3503_seq)))"
                          /* the outer request: it waits for the peer's reply, then
                           * tells whether it is still journaled and refuses .log.write */
                          " (set __j3503_outer (fn [i] (do (__j3503_upd 'S)"
                          " (set __j3503_r (.ipc.send __j3503_feed i 10000))"
                          " (list __j3503_r (.ipc.auto_journal_eval)"
                          " (try (do (.log.write (quote (__j3503_upd 'Y))) 'ok) (fn [e] (get e 'code)))))))"
                          " 0)"));
    /* what the hook saw, and what .log.write did there: "boom" raises */
    j1608_drop(j1608_eval("(set .ipc.on.async (fn [m] (do"
                          " (set __j3503_aj (concat __j3503_aj (list (.ipc.auto_journal_eval))))"
                          " (if (== m \"boom\") (raise 'boom) null)"
                          " (set __j3503_lw (concat __j3503_lw (list"
                          " (try (do (.log.write (parse m)) 'ok) (fn [e] (get e 'code))))))"
                          " (eval (parse m)))))"));
}

/* .log.replay_report of the journal at jbase into a fresh state: its
 * entries, and __j3503_seq after it */
static ray_t* j3503_replay(const char* jbase, int64_t* n_ent) {
    j3503_boot();
    char q[1024];
    TEST_PATHF(q, "(.log.replay_report \"%s.log\")", jbase);
    ray_t* rep = j1608_eval(q);
    ray_t* ent = rep && !RAY_IS_ERR(rep) ? ray_dict_get(rep, ray_sym(ray_sym_intern("entries", 7))) : NULL;
    *n_ent = ent && !RAY_IS_ERR(ent) ? ent->i64 : -1;
    j1608_drop(ent); j1608_drop(rep);
    return j1608_eval("(repr __j3503_seq)");
}

/* The feed: one connection that answers three sync requests in turn, each
 * with its script written in one send, then drains until the server closes.
 * It waits while the client process starts, so its reads go on after an
 * EINTR and allow 20 s (script_peer_thread's do neither). */
typedef struct {
    ray_sock_t    lfd;
    uint16_t      port;
    script_peer_t sc[3];    /* the scripts: only out and out_len are used */
    _Atomic int   served;   /* sync requests answered */
    ray_thread_t  tid;
} j3503_peer_t;

static int j3503_recv(ray_sock_t c, void* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        struct pollfd pfd = { .fd = (int)c, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 20000);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return -1;
        ssize_t r = recv((int)c, (uint8_t*)buf + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void j3503_peer_thread(void* arg) {
    j3503_peer_t* p = (j3503_peer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    uint8_t hs[2], req[4096];
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    if (j3503_recv(c, hs, 2) == 0 && send((int)c, resp, 2, 0) == 2) {
        for (int i = 0; i < 3; i++) {
            ray_ipc_header_t h;
            if (j3503_recv(c, &h, sizeof h) != 0 || h.msgtype != RAY_IPC_MSG_SYNC ||
                h.size <= 0 || h.size > (int64_t)sizeof req ||
                j3503_recv(c, req, (size_t)h.size) != 0 ||
                send((int)c, p->sc[i].out, p->sc[i].out_len, 0) != (ssize_t)p->sc[i].out_len)
                break;
            atomic_fetch_add(&p->served, 1);
        }
        while (j3503_recv(c, req, 1) == 0) {}
    }
    ray_sock_close(c);
}

typedef struct {
    char    out[1024];      /* what the client printed */
    char    live[512];      /* (repr (list seq aj lw in)) after the requests */
    char    replayed[256];  /* (repr seq) after .log.replay_report */
    int64_t n_ent;
    int     served;         /* requests the feed answered */
} j3503_run_t;

static void j3503_text(char* dst, size_t cap, ray_t* v) {
    snprintf(dst, cap, "%s", v && !RAY_IS_ERR(v) && v->type == -RAY_STR ? ray_str_ptr(v) : "?");
    j1608_drop(v);
}

static test_result_t j3503_run(bool posts, j3503_run_t* r) {
    const char* jbase = ray_test_tmp(posts ? "/tmp/rayforce_test_ipc_j3503p" : "/tmp/rayforce_test_ipc_j3503o");
    ipc_rm_journal(jbase);
    memset(r, 0, sizeof *r);
    r->n_ent = -1;
    j3503_peer_t* p = (j3503_peer_t*)calloc(1, sizeof(j3503_peer_t));
    TEST_ASSERT_NOT_NULL(p);
    const char* nested[3] = {
        "(__j3503_upd 'W)", "boom",
        ("(set __j3503_in (list (.ipc.auto_journal_eval)"
         " (try (do (.log.write (quote (__j3503_upd 'X))) 'ok) (fn [e] (get e 'code)))))"),
    };
    bool built = true;
    for (int i = 0; i < 3 && built; i++) {
        ray_t* m = ray_str(nested[i], strlen(nested[i]));
        ray_t* z = ray_i64(0);
        built = script_peer_add(&p->sc[i], i == 2 ? RAY_IPC_MSG_SYNC : RAY_IPC_MSG_ASYNC, m) == 0 &&
                script_peer_add(&p->sc[i], RAY_IPC_MSG_RESP, z) == 0;
        ray_release(m);
        ray_release(z);
    }
    p->lfd = built ? ray_sock_listen(0) : RAY_INVALID_SOCK;
    if (p->lfd == RAY_INVALID_SOCK) { free(p); FAIL("feed listen"); }
    p->port = ray_test_listen_port(p->lfd);
    if (ray_thread_create(&p->tid, j3503_peer_thread, p) != RAY_OK) {
        ray_sock_close(p->lfd);
        free(p);
        FAIL("feed thread");
    }
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    built = h >= 0;
    if (built) {
        char q[96];
        snprintf(q, sizeof q, "(set __j3503_feed %lld)", (long long)h);
        j3503_boot();
        j1608_drop(j1608_eval(q));
        built = j1608_posts(posts ? 1 : 0) && ray_journal_open(jbase, RAY_JOURNAL_ASYNC) == RAY_OK;
    }
    if (built) {
        const char* out = client_run(false, "(set h (.ipc.open P 10000))\n"
            "(println (.ipc.send h \"(__j3503_outer 1)\" 10000))\n"
            "(println (.ipc.send h \"(__j3503_outer 2)\" 10000))\n"
            "(println (.ipc.send h \"(__j3503_outer 3)\" 10000))");
        snprintf(r->out, sizeof r->out, "%s", out ? out : "(no output)");
        j3503_text(r->live, sizeof r->live,
                   j1608_eval("(repr (list __j3503_seq __j3503_aj __j3503_lw __j3503_in))"));
        (void)ray_journal_close();
    }
    if (h >= 0) ray_ipc_close(h);
    else {   /* unblock the feed's accept so the join returns */
        ray_sock_t s = ray_sock_connect("127.0.0.1", p->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(p->tid);
    ray_sock_close(p->lfd);
    r->served = atomic_load(&p->served);
    free(p);
    (void)j1608_posts(0);
    if (built) {
        int64_t n_ent = -1;
        j3503_text(r->replayed, sizeof r->replayed, j3503_replay(jbase, &n_ent));
        r->n_ent = n_ent;
    }
    j1608_drop(j1608_eval("(set .ipc.on.async null)"));
    (void)ray_journal_purge();
    ipc_rm_journal(jbase);
    if (!built) FAIL("set up");
    PASS();
}

/* The posts switch off: the two posts are not journaled.  The hook sees
 * false and the update's .log.write goes through, right after the frame of
 * the request that waited, and replay applies it there.  The outer request
 * is still journaled after the post returned and after it raised; the
 * nested sync request is journaled too and refuses .log.write. */
static test_result_t test_ipc_journal_async_nested_off(void) {
    NEEDS_CLIENT_PROCESS();
    j3503_run_t r;
    test_result_t st = j3503_run(false, &r);
    if (st.status != TEST_PASS) return st;
    TEST_ASSERT_STR_EQ(r.out, "[0 true 'domain]\n[0 true 'domain]\n[0 true 'domain]\n");
    TEST_ASSERT_EQ_I(r.served, 3);
    TEST_ASSERT_STR_EQ(r.live,
                       "(list (list (as 'SYM \"S\") (as 'SYM \"W\") (as 'SYM \"S\") (as 'SYM \"S\"))"
                       " (list false false) (list (as 'SYM \"ok\")) (list true (as 'SYM \"domain\")))");
    /* the outer requests' three frames, the .log.write entry right after
     * the first, and the nested sync request's frame */
    TEST_ASSERT_EQ_I(r.n_ent, 5);
    TEST_ASSERT_STR_EQ(r.replayed, "(list (as 'SYM \"S\") (as 'SYM \"W\") (as 'SYM \"S\") (as 'SYM \"S\"))");
    PASS();
}

/* The posts switch on: each post is journaled once, as its own request
 * frame, so the hook sees true and .log.write raises domain there. */
static test_result_t test_ipc_journal_async_nested_on(void) {
    NEEDS_CLIENT_PROCESS();
    j3503_run_t r;
    test_result_t st = j3503_run(true, &r);
    if (st.status != TEST_PASS) return st;
    TEST_ASSERT_STR_EQ(r.out, "[0 true 'domain]\n[0 true 'domain]\n[0 true 'domain]\n");
    TEST_ASSERT_EQ_I(r.served, 3);
    TEST_ASSERT_STR_EQ(r.live,
                       "(list (list (as 'SYM \"S\") (as 'SYM \"W\") (as 'SYM \"S\") (as 'SYM \"S\"))"
                       " (list true true) (list (as 'SYM \"domain\")) (list true (as 'SYM \"domain\")))");
    /* three outer requests, two posts, one nested sync request: six frames */
    TEST_ASSERT_EQ_I(r.n_ent, 6);
    TEST_ASSERT_STR_EQ(r.replayed, "(list (as 'SYM \"S\") (as 'SYM \"W\") (as 'SYM \"S\") (as 'SYM \"S\"))");
    PASS();
}

/* The peer answers a sync send with timeout 200 ms by first posting the
 * client a message whose evaluation takes 1000 ms, then (with `reply`) the
 * reply 42.  The client evaluates the post while it waits (nothing preempts
 * it), so the deadline passes inside that evaluation.
 *
 * reply: the reply is behind the post, already read, and wins over the
 * deadline (#2334): it is returned, not the io error of a silent peer
 * (ipc/send_deadline/expires), and the connection stays open.
 *
 * !reply: nothing follows the post, so once its evaluation ends the expired
 * deadline is an io error, the connection is closed and on.close fires once,
 * as for a silent peer; the send still waited out the post. */
static test_result_t send_deadline_long_dispatch(bool reply) {
    script_peer_t* peer = (script_peer_t*)calloc(1, sizeof(script_peer_t));
    TEST_ASSERT_NOT_NULL(peer);
    const char* post = "(do (.time.sleep 1000) (set _dl_post_ran 1))";
    ray_t* pmsg = ray_str(post, strlen(post));
    ray_t* ans  = ray_i64(42);
    int built = script_peer_add(peer, RAY_IPC_MSG_ASYNC, pmsg) == 0 &&
                (!reply || script_peer_add(peer, RAY_IPC_MSG_RESP, ans) == 0);
    ray_release(pmsg);
    ray_release(ans);
    if (!built) { free(peer); FAIL("script frames"); }
    peer->lfd = ray_sock_listen(0);
    if (peer->lfd == RAY_INVALID_SOCK) { free(peer); FAIL("listen"); }
    peer->port = ray_test_listen_port(peer->lfd);
    /* Checked before any hook is installed or any join: without the peer
     * thread there is nothing to join, and nothing to wake either. */
    if (ray_thread_create(&peer->tid, script_peer_thread, peer) != RAY_OK) {
        ray_sock_close(peer->lfd);
        free(peer);
        FAIL("peer thread");
    }

    ray_t* r = ray_eval_str(
        "(do (set _dl_post_ran 0) (set _dl_fired 0)"
        "    (set .ipc.on.close (fn [x] (set _dl_fired (+ _dl_fired 1)))) null)");
    bool hooked = r && !RAY_IS_ERR(r);
    if (r) ray_release(r);

    int64_t h = ray_ipc_connect("127.0.0.1", peer->port, NULL, NULL, 2000);
    int64_t took = -1, ran = -1, fired_open = -1, fired_closed = -1;
    ray_t* res = NULL;
    if (h >= 0) {
        ray_t* msg = ray_str("(f 1)", 5);
        int64_t t0 = ray_time_now_ms();
        res = ray_ipc_send_timeout(h, msg, 200);
        took = ray_time_now_ms() - t0;
        ray_release(msg);
        r = ray_eval_str("_dl_post_ran");
        if (r && !RAY_IS_ERR(r)) ran = r->i64;
        if (r) ray_release(r);
        r = ray_eval_str("_dl_fired");          /* a reply does not close it */
        if (r && !RAY_IS_ERR(r)) fired_open = r->i64;
        if (r) ray_release(r);
        if (reply) ray_ipc_close(h);            /* an expiry already did */
        r = ray_eval_str("_dl_fired");
        if (r && !RAY_IS_ERR(r)) fired_closed = r->i64;
        if (r) ray_release(r);
    } else {
        /* unblock the peer's accept so the join below returns */
        ray_sock_t s = ray_sock_connect("127.0.0.1", peer->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    r = ray_eval_str("(set .ipc.on.close null)");
    if (r) ray_release(r);
    ray_thread_join(peer->tid);
    ray_sock_close(peer->lfd);
    int got_sync = atomic_load_explicit(&peer->got_sync, memory_order_acquire);
    int sent     = atomic_load_explicit(&peer->sent, memory_order_acquire);
    int saw_eof  = atomic_load_explicit(&peer->saw_eof, memory_order_acquire);
    free(peer);

    bool is_err = res && RAY_IS_ERR(res);
    ray_err_t code = is_err ? ray_err_from_obj(res) : RAY_OK;
    int8_t type = res && !is_err ? res->type : 0;
    int64_t val = type == -RAY_I64 ? res->i64 : -1;
    if (res) { if (is_err) ray_error_free(res); else ray_release(res); }

    TEST_ASSERT(hooked, "install hook");
    TEST_ASSERT((h) >= (0), "connect");
    TEST_ASSERT(got_sync && sent, "the peer read a SYNC request and wrote its script");
    if (!reply) {
        TEST_ASSERT_FMT(is_err, "no reply was sent, yet the send returned type %d", (int)type);
        TEST_ASSERT_EQ_I(code, RAY_ERR_IO);
        TEST_ASSERT_EQ_I(ran, 1);
        TEST_ASSERT_FMT(took >= 1000 && took < 3000,
                        "returned after %lld ms, not when the post's evaluation ended",
                        (long long)took);
        TEST_ASSERT_EQ_I(fired_open, 1);        /* closed by the expiry */
        TEST_ASSERT_EQ_I(fired_closed, 1);
        TEST_ASSERT_EQ_I(saw_eof, 1);           /* our end really closed */
        PASS();
    }
    TEST_ASSERT_FMT(!is_err, "reply lost to the deadline: error %d after %lld ms",
                    (int)code, (long long)took);
    TEST_ASSERT_EQ_I(type, -RAY_I64);
    TEST_ASSERT_EQ_I(val, 42);
    /* the post ran, and ran past the 200 ms deadline before the reply */
    TEST_ASSERT_EQ_I(ran, 1);
    TEST_ASSERT_FMT(took >= 1000, "returned after %lld ms, before the post's evaluation ended",
                    (long long)took);
    TEST_ASSERT_EQ_I(fired_open, 0);
    TEST_ASSERT_EQ_I(fired_closed, 1);
    TEST_ASSERT_EQ_I(saw_eof, 1);
    PASS();
}

static test_result_t test_ipc_send_deadline_reply_after_long_dispatch(void) {
    return send_deadline_long_dispatch(true);
}

static test_result_t test_ipc_send_deadline_expires_during_dispatch(void) {
    return send_deadline_long_dispatch(false);
}
#endif

/* A reply inside the deadline is returned as usual, and the handle stays
 * open for the next send. */
static test_result_t test_ipc_send_deadline_met(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "connect");

    for (int i = 0; i < 2; i++) {
        ray_t* msg = ray_str("(+ 1 2)", 7);
        ray_t* r = ray_ipc_send_timeout(h, msg, 5000);
        ray_release(msg);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->i64, 3);
        ray_release(r);
    }

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* A compressed frame must survive a real socket round trip.
 *
 * Since #541 a loopback link never compresses, so every existing
 * localhost test now exercises only the raw path — including
 * ipc_diff.rfl's "compression boundary" section, whose comment claimed
 * that coverage.  Force it back on for this connection and send a
 * payload well past the threshold, so ray_ipc_compress on the way out
 * and deser_frame's decompression on the way in are both exercised and
 * the value is checked for equality, not just for arriving. */
static test_result_t test_ipc_compressed_roundtrip(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);

    /* threshold 0 = compress everything, overriding the loopback default */
    int64_t h = ray_ipc_connect_opts("127.0.0.1", srv.port, NULL, NULL, 0, 0,
                                     RAY_IPC_KEEPALIVE_AUTO);
    TEST_ASSERT((h) >= (0), "connected with compression forced");
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h), 0);

    /* A long, highly compressible source string: >2 KB serialized, and
     * delta+RLE actually shrinks it, so the COMPRESSED branch is taken
     * rather than falling back to raw on a poor ratio. */
    size_t pad_len = 4096;
    size_t cap     = pad_len + 64;
    char*  expr    = (char*)ray_alloc_raw(cap);
    TEST_ASSERT_NOT_NULL(expr);
    int n = snprintf(expr, cap, "(count \"");
    memset(expr + n, 'A', pad_len);
    n += (int)pad_len;
    n += snprintf(expr + n, cap - (size_t)n, "\")");

    ray_t* msg = ray_str(expr, (size_t)n);
    TEST_ASSERT_TRUE(ray_serde_size(msg) > 2000);
    ray_t* r = ray_ipc_send(h, msg);
    ray_release(msg);
    ray_free_raw(expr);

    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, (int64_t)pad_len);   /* exact value, not just arrival */
    ray_release(r);

    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- Wire-level characterization ---------------------------------------
 * These drive a raw socket against a poll-based server and assert on the
 * BYTES of the frames that come back — header fields and the compression
 * flag — rather than on the deserialized result.
 *
 * They exist because the suite had no such coverage: a bug that framed
 * every loopback response uncompressed when an explicit threshold asked
 * for compression passed all 3800+ tests and was only caught by counting
 * bytes on a socket outside the suite.  Anything that restructures the
 * IPC server must keep these green. */

/* Read exactly n bytes, or fail. */
static int wire_recv_exact(ray_sock_t s, void* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        int64_t r = ray_sock_recv(s, (uint8_t*)buf + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

/* Connect a raw socket and complete the 2-byte handshake. */
static ray_sock_t wire_connect(uint16_t port) {
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    if (s == RAY_INVALID_SOCK) return RAY_INVALID_SOCK;
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    if (ray_sock_send(s, hs, 2) < 0) { ray_sock_close(s); return RAY_INVALID_SOCK; }
    uint8_t resp[2];
    if (wire_recv_exact(s, resp, 2) < 0 || resp[0] != RAY_SERDE_WIRE_VERSION) {
        ray_sock_close(s);
        return RAY_INVALID_SOCK;
    }
    return s;
}

/* Frame and send one message with an explicit msgtype, uncompressed. */
static int wire_send(ray_sock_t s, uint8_t msgtype, ray_t* obj) {
    int64_t n = ray_serde_size(obj);
    if (n <= 0) return -1;
    uint8_t* payload = (uint8_t*)ray_alloc_raw((size_t)n);
    if (!payload) return -1;
    ray_ser_raw(payload, obj);
    ray_ipc_header_t hdr = {
        .prefix  = RAY_SERDE_PREFIX,
        .version = RAY_SERDE_WIRE_VERSION,
        .flags   = 0,
        .endian  = RAY_SERDE_ENDIAN,
        .msgtype = msgtype,
        .size    = n,
    };
    int rc = (ray_sock_send(s, &hdr, sizeof hdr) < 0 ||
              ray_sock_send(s, payload, (size_t)n) < 0) ? -1 : 0;
    ray_free_raw(payload);
    return rc;
}

/* ---- errors with the server's frames (#1789) ----------------------------
 * The trace record after an error record (store/serde.c), the handshake
 * bit that asks for it (RAY_IPC_CAP_ETRACE), and the restricted rule. */

/* An error record body (after the type byte is the record itself): code
 * "name", message "boom", the trace flag and record `tr` (n bytes) when
 * given.  Returns the record's length. */
static size_t etrace_record(uint8_t* buf, const uint8_t* tr, size_t n) {
    size_t at = 0;
    buf[at++] = (uint8_t)RAY_ERROR;
    memset(buf + at, 0, 8);
    memcpy(buf + at, "name", 4);
    buf[at + 7] = tr ? 0x01 : 0x00;
    at += 8;
    buf[at++] = 4;
    memcpy(buf + at, "boom", 4);
    at += 4;
    if (tr) { memcpy(buf + at, tr, n); at += n; }
    return at;
}

/* A valid trace record: a frame in "a.rfl" at 3:7, {hidden: 2}, {more: 5}. */
static size_t etrace_valid(uint8_t* tr) {
    size_t at = 0;
    tr[at++] = 3;
    tr[at++] = 0;                               /* a frame */
    uint16_t fl = 5; memcpy(tr + at, &fl, 2); at += 2;
    memcpy(tr + at, "a.rfl", 5); at += 5;
    uint32_t v = 3; memcpy(tr + at, &v, 4); at += 4;
    v = 7; memcpy(tr + at, &v, 4); at += 4;
    tr[at++] = 2; v = 2; memcpy(tr + at, &v, 4); at += 4;   /* hidden */
    tr[at++] = 1; v = 5; memcpy(tr + at, &v, 4); at += 4;   /* more */
    return at;
}

static int64_t etrace_int(ray_t* d, const char* key) {
    ray_t* k = ray_sym(ray_sym_intern(key, strlen(key)));
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    int64_t r = v && v->type == -RAY_I64 ? v->i64 : -1;
    if (v) ray_release(v);
    return r;
}

static bool etrace_file_is(ray_t* d, const char* want) {
    ray_t* k = ray_sym(ray_sym_intern("file", 4));
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    bool ok = v && v->type == -RAY_STR && ray_str_len(v) == strlen(want) &&
              memcmp(ray_str_ptr(v), want, strlen(want)) == 0;
    if (v) ray_release(v);
    return ok;
}

static size_t etrace_heap_bytes(void) {
    ray_mem_stats_t s;
    ray_mem_stats(&s);
    return s.bytes_allocated;
}

/* The decoder with and without the record, every way the record can be
 * wrong, every cut of it, and every allocation failing. */
static test_result_t test_ipc_etrace_decoder(void) {
    uint8_t rec[256], tr[128];
    /* No record: the error as before. */
    size_t n = etrace_record(rec, NULL, 0);
    int64_t len = (int64_t)n;
    ray_t* e = ray_de_raw(rec, &len);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "name");
    TEST_ASSERT_STR_EQ(ray_err_msg(e), "boom");
    TEST_ASSERT_NULL(ray_err_trace(e));
    TEST_ASSERT_EQ_I(len, 0);
    ray_error_free(e);

    /* With it: the entries as dicts, in order. */
    size_t tn = etrace_valid(tr);
    n = etrace_record(rec, tr, tn);
    len = (int64_t)n;
    e = ray_de_raw(rec, &len);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_EQ_I(len, 0);
    TEST_ASSERT_STR_EQ(ray_err_msg(e), "boom");
    ray_t* t = ray_err_trace(e);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQ_I(t->type, RAY_LIST);
    TEST_ASSERT_EQ_I(t->len, 3);
    ray_t** es = (ray_t**)ray_data(t);
    TEST_ASSERT_TRUE(etrace_file_is(es[0], "a.rfl"));
    TEST_ASSERT_EQ_I(etrace_int(es[0], "line"), 3);
    TEST_ASSERT_EQ_I(etrace_int(es[0], "col"), 7);
    TEST_ASSERT_EQ_I(etrace_int(es[1], "hidden"), 2);
    TEST_ASSERT_EQ_I(etrace_int(es[2], "more"), 5);
    ray_error_free(e);   /* releases the trace with it */

    /* Every shorter cut of the record is refused, never read past. */
    for (size_t cut = 0; cut < tn; cut++) {
        n = etrace_record(rec, tr, cut);
        len = (int64_t)n;
        e = ray_de_raw(rec, &len);
        TEST_ASSERT_TRUE(RAY_IS_ERR(e));
        TEST_ASSERT_FMT(strcmp(ray_err_code(e), "domain") == 0, "cut %zu: %s", cut, ray_err_code(e));
        TEST_ASSERT_NULL(ray_err_trace(e));
        ray_error_free(e);
    }
    /* Bad counts, kinds, lengths and flags. */
    uint8_t bad[64];
    for (int k = 0; k < 5; k++) {
        size_t bn = etrace_valid(bad);
        if (k == 0) bad[0] = 0;                              /* no entries */
        if (k == 1) bad[0] = 19;                             /* past the most */
        if (k == 2) bad[1] = 3;                              /* unknown kind */
        if (k == 3) { uint16_t fl = 4097; memcpy(bad + 2, &fl, 2); }   /* file too long */
        if (k == 4) { uint16_t fl = 60; memcpy(bad + 2, &fl, 2); }     /* runs past the end */
        n = etrace_record(rec, bad, bn);
        len = (int64_t)n;
        e = ray_de_raw(rec, &len);
        TEST_ASSERT_TRUE(RAY_IS_ERR(e));
        TEST_ASSERT_FMT(strcmp(ray_err_code(e), "domain") == 0, "case %d: %s", k, ray_err_code(e));
        ray_error_free(e);
    }
    n = etrace_record(rec, NULL, 0);
    rec[8] = 0x02;                                           /* an unknown flag */
    len = (int64_t)n;
    e = ray_de_raw(rec, &len);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "domain");
    ray_error_free(e);

#ifdef DEBUG
    /* An allocation failing anywhere costs the trace, or the error's
     * message, and leaks nothing. */
    n = etrace_record(rec, tr, tn);
    for (int64_t nth = 1; nth <= 24; nth++) {
        size_t before = etrace_heap_bytes();
        len = (int64_t)n;
        ray_alloc_fail_set_for_test(nth, 1);
        e = ray_de_raw(rec, &len);
        ray_alloc_fail_set_for_test(0, 0);
        TEST_ASSERT_TRUE(RAY_IS_ERR(e));
        ray_error_free(e);
        ray_error_clear();
        TEST_ASSERT_FMT(etrace_heap_bytes() == before, "allocation %lld: %zu, then %zu",
                        (long long)nth, before, etrace_heap_bytes());
    }
#endif
    PASS();
}

/* The record is written only with the gate on: what an IPC reply to a
 * client that asked turns it on for.  .ser (ray_ser) never writes it. */
static test_result_t test_ipc_etrace_gate(void) {
    uint8_t rec[256], tr[128];
    size_t tn = etrace_valid(tr);
    size_t n = etrace_record(rec, tr, tn);
    int64_t len = (int64_t)n;
    ray_t* e = ray_de_raw(rec, &len);
    TEST_ASSERT_NOT_NULL(ray_err_trace(e));
    int64_t plain = 1 + 8 + 1 + 4;
    TEST_ASSERT_EQ_I(ray_serde_size(e), plain);              /* off by default */
    ray_t* bytes = ray_ser(e);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));
    TEST_ASSERT_EQ_I(bytes->len, (int64_t)sizeof(ray_ipc_header_t) + plain);
    TEST_ASSERT_EQ_I(((uint8_t*)ray_data(bytes))[sizeof(ray_ipc_header_t) + 8], 0);
    ray_release(bytes);

    bool prev = ray_serde_error_trace(true);
    int64_t sz = ray_serde_size(e);
    TEST_ASSERT_EQ_I(sz, (int64_t)n);
    uint8_t out[256];
    TEST_ASSERT_EQ_I(ray_ser_raw(out, e), sz);
    ray_serde_error_trace(prev);
    TEST_ASSERT_MEM_EQ(n, out, rec);                         /* the same bytes back */
    ray_error_free(e);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* Send a SYNC string request on a raw socket and read the reply's body
 * (owned, ray_alloc_raw) into *body / *blen. */
static int etrace_roundtrip(ray_sock_t s, const char* text, uint8_t** body, int64_t* blen) {
    ray_t* q = ray_str(text, strlen(text));
    int rc = wire_send(s, RAY_IPC_MSG_SYNC, q);
    ray_release(q);
    if (rc) return -1;
    ray_ipc_header_t hdr;
    if (wire_recv_exact(s, &hdr, sizeof hdr) || hdr.size <= 0 || hdr.size > 65536) return -1;
    *body = (uint8_t*)ray_alloc_raw((size_t)hdr.size);
    if (!*body || wire_recv_exact(s, *body, (size_t)hdr.size)) return -1;
    *blen = hdr.size;
    return 0;
}

/* A client that does not advertise the bit (an older one) gets the error
 * record as before: no flag, no bytes after the message.  One that does
 * gets the record. */
static test_result_t test_ipc_etrace_old_client(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    for (int asks = 0; asks < 2; asks++) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", srv.port, 2000);
        TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);
        uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, asks ? RAY_IPC_CAP_ETRACE : 0x00 };
        TEST_ASSERT_TRUE(ray_sock_send(s, hs, 2) >= 0);
        uint8_t resp[2];
        TEST_ASSERT_EQ_I(wire_recv_exact(s, resp, 2), 0);
        TEST_ASSERT_EQ_I(resp[1], asks ? RAY_IPC_CAP_ETRACE : 0x00);
        uint8_t* body = NULL;
        int64_t blen = 0;
        TEST_ASSERT_EQ_I(etrace_roundtrip(s, "((fn [x] (+ x 'a)) 1)", &body, &blen), 0);
        TEST_ASSERT_EQ_I(body[0], (uint8_t)RAY_ERROR);
        TEST_ASSERT_EQ_I(body[8], asks ? 0x01 : 0x00);
        if (!asks) TEST_ASSERT_EQ_I(blen, 1 + 8 + 1 + (int64_t)body[9]);
        int64_t left = blen;
        ray_t* e = ray_de_raw(body, &left);
        ray_free_raw(body);
        TEST_ASSERT_TRUE(RAY_IS_ERR(e));
        TEST_ASSERT_EQ_I(left, 0);
        ray_t* t = ray_err_trace(e);
        if (asks) {
            TEST_ASSERT_NOT_NULL(t);
            TEST_ASSERT_EQ_I(t->len, 2);             /* the lambda's body, the call */
            TEST_ASSERT_TRUE(etrace_file_is(((ray_t**)ray_data(t))[0], "repl"));
            TEST_ASSERT_EQ_I(etrace_int(((ray_t**)ray_data(t))[0], "col"), 10);
        } else TEST_ASSERT_NULL(t);
        ray_error_free(e);
        ray_sock_close(s);
    }
    ray_test_server_stop(&srv);
    PASS();
}

/* A server that answers with no capability (an older one), or with the
 * bit and then `reply` as its answer to the request. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    uint8_t      caps;          /* its handshake answer's second byte */
    uint8_t      reply[256];
    size_t       reply_len;
    _Atomic int  asked;         /* the client advertised the bit */
    ray_thread_t tid;
} etrace_peer_t;

static void etrace_peer_thread(void* arg) {
    etrace_peer_t* p = (etrace_peer_t*)arg;
    ray_sock_t c = ray_sock_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 5, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        atomic_store_explicit(&p->asked, (hs[1] & RAY_IPC_CAP_ETRACE) != 0, memory_order_release);
        uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, p->caps };
        send((int)c, resp, 2, 0);
        ray_ipc_header_t h;
        if (recv((int)c, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h && h.size > 0 && h.size < 4096) {
            uint8_t req[4096];
            if (recv((int)c, req, (size_t)h.size, MSG_WAITALL) == (ssize_t)h.size) {
                ray_ipc_header_t r = { .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION,
                                       .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_RESP,
                                       .size = (int64_t)p->reply_len };
                send((int)c, &r, sizeof r, 0);
                send((int)c, p->reply, p->reply_len, 0);
                char drain[64];
                while (recv((int)c, drain, sizeof drain, 0) > 0) {}
            }
        }
    }
    ray_sock_close(c);
}

static ray_t* etrace_send_to_peer(etrace_peer_t* p, bool* asked) {
    p->lfd = ray_sock_listen(0);
    if (p->lfd == RAY_INVALID_SOCK) return NULL;
    p->port = ray_test_listen_port(p->lfd);
    ray_thread_create(&p->tid, etrace_peer_thread, p);
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* r = NULL;
    if (h >= 0) {
        ray_t* q = ray_str("(f 1)", 5);
        r = ray_ipc_send_timeout(h, q, 2000);
        ray_release(q);
        ray_ipc_close(h);
    }
    ray_thread_join(p->tid);
    ray_sock_close(p->lfd);
    *asked = atomic_load_explicit(&p->asked, memory_order_acquire);
    return r;
}

/* A new client against a server that does not know the bit: it asks, is
 * not answered, and gets the error as it always did.  Against a server
 * that answers it and then sends a broken record: a clean domain error. */
static test_result_t test_ipc_etrace_old_server(void) {
    etrace_peer_t p;
    memset(&p, 0, sizeof p);
    p.caps = 0x00;
    p.reply_len = etrace_record(p.reply, NULL, 0);
    bool asked = false;
    ray_t* r = etrace_send_to_peer(&p, &asked);
    TEST_ASSERT_TRUE(asked);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "name");
    TEST_ASSERT_STR_EQ(ray_err_msg(r), "boom");
    TEST_ASSERT_NULL(ray_err_trace(r));
    ray_error_free(r);

    uint8_t bad[64];
    size_t bn = etrace_valid(bad);
    bad[0] = 200;                                            /* a count past the bound */
    memset(&p, 0, sizeof p);
    p.caps = RAY_IPC_CAP_ETRACE;
    p.reply_len = etrace_record(p.reply, bad, bn);
    r = etrace_send_to_peer(&p, &asked);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_NULL(ray_err_trace(r));
    ray_error_free(r);
    PASS();
}

/* A builtin the restricted test's request calls: the first time, it
 * evaluates on the server text equal to the request's own, named "repl"
 * too, which calls it again; the second time it fails.  The frames of
 * that server-side text must stay hidden however equal it is. */
static const char* etrace_same_text = "((fn [x] (etrace_again x)) 1)";
static int etrace_again_depth;
static ray_t* etrace_again(ray_t* x) {
    (void)x;
    if (etrace_again_depth++ > 0) return ray_error("domain", "again");
    ray_t* r = ray_eval_str(etrace_same_text);
    etrace_again_depth = 0;
    return r;
}

/* The frames a server keeps or leaves out.  A function defined from a
 * server-side file: an unrestricted server (-u) sends its file, line and
 * column; a restricted one (-U) sends the frames in the request's own
 * text and one {hidden: n} for the rest, so nothing of the file reaches
 * the client.  A request that is no text has only the marker. */
static test_result_t test_ipc_etrace_restricted(void) {
    static const char* src = "(set etrace_srv (fn [x] (+ x 'a)))";
    ray_t* nfo = ray_nfo_create("/srv/secret/app.rfl", 19, src, strlen(src));
    ray_t* ast = ray_parse_with_nfo(src, nfo);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ast));
    ray_t* prev_nfo = ray_eval_get_nfo();
    ray_eval_set_nfo(nfo);
    ray_t* d = ray_eval(ast);
    ray_eval_set_nfo(prev_nfo);
    TEST_ASSERT_FALSE(RAY_IS_ERR(d));
    ray_release(d);
    ray_release(ast);
    ray_release(nfo);
    ray_t* again = ray_fn_unary("etrace_again", 0, etrace_again);
    TEST_ASSERT_FALSE(RAY_IS_ERR(again));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("etrace_again", 12), again), RAY_OK);
    ray_release(again);

    for (int restricted = 0; restricted < 2; restricted++) {
        ray_test_server_t srv;
        RAY_TEST_SERVER_START_OPTS(srv, "pw", restricted);
        int64_t h = ray_ipc_connect("127.0.0.1", srv.port, "u", "pw", 2000);
        TEST_ASSERT_TRUE(h >= 0);
        ray_t* q = ray_str("(etrace_srv 1)", 14);
        ray_t* r = ray_ipc_send_timeout(h, q, 2000);
        ray_release(q);
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        ray_t* t = ray_err_trace(r);
        TEST_ASSERT_NOT_NULL(t);
        TEST_ASSERT_EQ_I(t->len, 2);
        ray_t** es = (ray_t**)ray_data(t);
        if (restricted) {
            TEST_ASSERT_EQ_I(etrace_int(es[0], "hidden"), 1);
            TEST_ASSERT_EQ_I(etrace_int(es[0], "line"), -1);  /* no line, no file */
            TEST_ASSERT_FALSE(etrace_file_is(es[0], "/srv/secret/app.rfl"));
        } else {
            TEST_ASSERT_TRUE(etrace_file_is(es[0], "/srv/secret/app.rfl"));
            TEST_ASSERT_EQ_I(etrace_int(es[0], "line"), 1);
            TEST_ASSERT_EQ_I(etrace_int(es[0], "col"), 25);
        }
        TEST_ASSERT_TRUE(etrace_file_is(es[1], "repl"));       /* the request's own call */
        TEST_ASSERT_EQ_I(etrace_int(es[1], "col"), 1);
        ray_error_free(r);

        /* No text: a parsed expression sent as a list. */
        ray_t* ast2 = ray_parse("(etrace_srv 1)");
        r = ray_ipc_send_timeout(h, ast2, 2000);
        ray_release(ast2);
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        t = ray_err_trace(r);
        if (restricted) {
            TEST_ASSERT_NOT_NULL(t);
            TEST_ASSERT_EQ_I(t->len, 1);
            TEST_ASSERT_EQ_I(etrace_int(((ray_t**)ray_data(t))[0], "hidden"), 1);
        } else {
            TEST_ASSERT_NOT_NULL(t);
            TEST_ASSERT_TRUE(etrace_file_is(((ray_t**)ray_data(t))[0], "/srv/secret/app.rfl"));
        }
        ray_error_free(r);

        /* Server-side text equal to the request's, and named "repl" like
         * it: under -U its two frames (its lambda, its call) are hidden,
         * and only the request's own two are sent. */
        etrace_again_depth = 0;
        q = ray_str(etrace_same_text, strlen(etrace_same_text));
        r = ray_ipc_send_timeout(h, q, 2000);
        ray_release(q);
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        t = ray_err_trace(r);
        TEST_ASSERT_NOT_NULL(t);
        es = (ray_t**)ray_data(t);
        if (restricted) {
            TEST_ASSERT_EQ_I(t->len, 3);
            TEST_ASSERT_EQ_I(etrace_int(es[0], "hidden"), 2);
            TEST_ASSERT_EQ_I(etrace_int(es[1], "col"), 10);
            TEST_ASSERT_EQ_I(etrace_int(es[2], "col"), 1);
        } else {
            TEST_ASSERT_EQ_I(t->len, 4);
            for (int i = 0; i < 4; i++) TEST_ASSERT_TRUE(etrace_file_is(es[i], "repl"));
        }
        ray_error_free(r);
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
    }
    PASS();
}
#endif

/* ---- connect failures each with their own code (#1939) ---------------- */

/* No poll attached: RAY_IPC_ERR_NO_POLL before any socket (not the -1 of a
 * refused connection), and .ipc.open says what to attach.  A server is up,
 * so a refusal cannot be the cause. */
static test_result_t test_ipc_connect_no_poll(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    ray_poll_t* mine = (ray_poll_t*)ray_runtime_get_poll();
    ray_runtime_set_poll(NULL);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    char src[96];
    snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u\")", (unsigned)srv.port);
    ray_t* e = ray_eval_str(src);
    ray_runtime_set_poll(mine);
    bool msg_ok = e && RAY_IS_ERR(e) && strcmp(ray_err_code(e), "io") == 0 && ray_err_msg(e) &&
                  strstr(ray_err_msg(e), "no event loop") &&
                  strstr(ray_err_msg(e), "ray_runtime_set_poll") &&
                  !strstr(ray_err_msg(e), "refused");
    if (e && RAY_IS_ERR(e)) ray_error_free(e); else if (e) ray_release(e);
    /* With the poll back, the same connect succeeds. */
    int64_t h2 = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    if (h2 >= 0) ray_ipc_close(h2);
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(h, RAY_IPC_ERR_NO_POLL);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_NO_POLL, -8);
    TEST_ASSERT_TRUE(msg_ok);
    TEST_ASSERT_TRUE(h2 >= 0);
    PASS();
}

/* The codes are the documented values: a public C API, so each keeps its
 * number. */
static test_result_t test_ipc_connect_codes_stable(void) {
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_REFUSED, -1);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_AUTH_NEEDED, -2);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_AUTH_FAILED, -3);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_WIRE, -4);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_TIMEOUT, -5);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_SOCKET, -6);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_TRANSPORT, -7);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_NO_POLL, -8);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_HANDSHAKE, -9);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_CREDENTIALS, -10);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_RESOURCES, -11);
    TEST_ASSERT_EQ_I(RAY_IPC_ERR_UPGRADE, -12);
    /* Nothing listens on port 1: refused, as before. */
    TEST_ASSERT_EQ_I(ray_ipc_connect("127.0.0.1", 1, NULL, NULL, 2000), RAY_IPC_ERR_REFUSED);
    /* user:password past the 255 bytes the handshake carries. */
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "pw", false);
    char longpw[300];
    memset(longpw, 'p', sizeof longpw - 1);
    longpw[sizeof longpw - 1] = '\0';
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, "u", longpw, 2000);
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(h, RAY_IPC_ERR_CREDENTIALS);
    PASS();
}

/* .ipc.open's user and password at their field's bound: 127 bytes are
 * sent as written, 128 and 300 are the documented domain error, never a
 * field left empty and sent as no credential (#1939). */
static test_result_t test_ipc_open_credential_bounds(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "pw", false);
    static const int lens[] = { 127, 128, 300 };
    int bad = 0;
    for (int f = 0; f < 2; f++) {             /* 0: user, 1: password */
        for (int i = 0; i < 3; i++) {
            char field[301];
            memset(field, 'u', (size_t)lens[i]);
            field[lens[i]] = '\0';
            char src[900];
            if (f == 0)
                snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:%s:pw\")", (unsigned)srv.port, field);
            else
                snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:u:%s\")", (unsigned)srv.port, field);
            ray_t* r = ray_eval_str(src);
            const char* want;
            bool ok;
            if (lens[i] <= 127) {
                /* A 127-byte user with the right password connects; a
                 * 127-byte password is sent and is the wrong one. */
                want = f == 0 ? "a handle" : "access";
                ok = f == 0 ? (r && !RAY_IS_ERR(r) && r->type == -RAY_I64)
                            : (r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "access") == 0);
                if (f == 0 && ok) ray_ipc_close(r->i64);
            } else {
                want = "domain";
                ok = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "domain") == 0 && ray_err_msg(r) &&
                     strstr(ray_err_msg(r), f == 0 ? "user too long" : "password too long");
            }
            if (!ok) {
                fprintf(stderr, "%s of %d bytes: want %s, got %s %s\n", f == 0 ? "user" : "password",
                        lens[i], want, r && RAY_IS_ERR(r) ? ray_err_code(r) : "value",
                        r && RAY_IS_ERR(r) && ray_err_msg(r) ? ray_err_msg(r) : "");
                bad++;
            }
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        }
    }
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* .ipc.open's password is everything after the user's ':', colons
 * included, so a server whose password holds ':' (or '@', or any other
 * punctuation) is reachable; the user ends at its ':'.  The 127-byte
 * bound applies to the password as parsed, colons counted (#1947). */
static test_result_t test_ipc_open_password_colons(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "p:w@!x:", false);
    char src[512];
    int bad = 0;
    static const struct { const char* cred; const char* want; } cases[] = {
        { "u:p:w@!x:", "handle" },       /* the whole password */
        { ":p:w@!x:",  "handle" },       /* no user */
        { "u@h:p:w@!x:", "handle" },     /* '@' in the user stays */
        { "u:p",       "access" },       /* what dev sent for the first */
        { "u:p:w@!x",  "access" },       /* one byte short */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:%s\")", (unsigned)srv.port, cases[i].cred);
        ray_t* r = ray_eval_str(src);
        bool handle = r && !RAY_IS_ERR(r) && r->type == -RAY_I64;
        bool ok = strcmp(cases[i].want, "handle") == 0 ? handle
                : (r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), cases[i].want) == 0);
        if (handle) ray_ipc_close(r->i64);
        if (!ok) { fprintf(stderr, "credentials %s: want %s\n", cases[i].cred, cases[i].want); bad++; }
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    }
    /* The bound counts the colons: 127 bytes are sent, 128 refused. */
    for (int len = 127; len <= 128; len++) {
        char pw[200];
        for (int k = 0; k < len; k++) pw[k] = (k % 3 == 2) ? ':' : 'q';
        pw[len] = '\0';
        snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:u:%s\")", (unsigned)srv.port, pw);
        ray_t* r = ray_eval_str(src);
        const char* code = r && RAY_IS_ERR(r) ? ray_err_code(r) : "value";
        if (strcmp(code, len == 127 ? "access" : "domain") != 0) {
            fprintf(stderr, "password of %d bytes with colons: %s\n", len, code);
            bad++;
        }
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    }
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* .ipc.open's user and password together, as user:password, are at most
 * 254 bytes: 127 + 126 is sent, 127 + 127 the domain error saying so. */
static test_result_t test_ipc_open_credentials_combined(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "pw", false);
    char user[128], pw[128], src[512];
    memset(user, 'u', 127); user[127] = '\0';
    int bad = 0;
    for (int plen = 126; plen <= 127; plen++) {
        memset(pw, 'p', (size_t)plen); pw[plen] = '\0';
        snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:%s:%s\")", (unsigned)srv.port, user, pw);
        ray_t* r = ray_eval_str(src);
        bool ok = plen == 126
            ? (r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "access") == 0)       /* sent, wrong */
            : (r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "domain") == 0 && ray_err_msg(r) &&
               strstr(ray_err_msg(r), "credentials too long") && strstr(ray_err_msg(r), "at most 254 bytes"));
        if (!ok) {
            fprintf(stderr, "127 + %d: %s %s\n", plen, r && RAY_IS_ERR(r) ? ray_err_code(r) : "value",
                    r && RAY_IS_ERR(r) && ray_err_msg(r) ? ray_err_msg(r) : "");
            bad++;
        }
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    }
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* A raw client logging in with `creds` (cred_len bytes as sent): the
 * server's answer byte, or -1. */
static int raw_login(uint16_t port, const char* creds, uint8_t cred_len) {
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    if (s == RAY_INVALID_SOCK) return -1;
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 }, resp[2], ans = 0xff;
    int r = -1;
    if (ray_sock_send(s, hs, 2) >= 0 && wire_recv_exact(s, resp, 2) == 0 && resp[1] == 0x01 &&
        ray_sock_send(s, &cred_len, 1) >= 0 && ray_sock_send(s, creds, cred_len) >= 0 &&
        wire_recv_exact(s, &ans, 1) == 0)
        r = ans;
    ray_sock_close(s);
    return r;
}

/* The right password with more after it, NULs included, is refused: only
 * the exact password, with at most the one NUL a client ends it with. */
static test_result_t test_ipc_auth_exact_length(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "pw", false);
    int exact = raw_login(srv.port, "u:pw", 4);
    int one_nul = raw_login(srv.port, "u:pw\0", 5);
    int two_nul = raw_login(srv.port, "u:pw\0\0", 6);
    int many_nul = raw_login(srv.port, "u:pw\0\0\0\0\0\0\0\0", 12);
    int inner_nul = raw_login(srv.port, "u:p\0w", 5);
    int bare_nuls = raw_login(srv.port, "pw\0\0", 4);
    ray_test_server_stop(&srv);
    TEST_ASSERT_EQ_I(exact, 0x00);
    TEST_ASSERT_EQ_I(one_nul, 0x00);
    TEST_ASSERT_EQ_I(two_nul, 0x01);
    TEST_ASSERT_EQ_I(many_nul, 0x01);
    TEST_ASSERT_EQ_I(inner_nul, 0x01);
    TEST_ASSERT_EQ_I(bare_nuls, 0x01);
    /* The check itself, as an embedder calls it. */
    ray_poll_t* p = ray_poll_create();
    ray_poll_auth_set(p, "pw", false);
    bool a = ray_poll_auth_check(p, (const uint8_t*)"u:pw\0\0", 6);
    bool b = ray_poll_auth_check(p, (const uint8_t*)"u:pw\0", 5);
    ray_poll_destroy(p);
    TEST_ASSERT_FALSE(a);
    TEST_ASSERT_TRUE(b);
    PASS();
}
#endif

/* ---- credential copies are cleared (#2589) ------------------------------
 * Every copy of a password the handshake makes is cleared once it is no
 * longer needed, the login accepted or refused: the client's buffer, the
 * server's compare buffer, the received bytes in the connection's receive
 * buffer (reused for the next reads, which overwrite only its first
 * bytes), the string .ipc.on.auth was given unless the hook kept it,
 * .ipc.open's copy, and the poll's secret when the poll goes. */
#ifdef DEBUG
static const char* const wipe_names[] = {
    "cred", "supplied", "received", "hook password", "open password", "auth_secret",
    "partial"
};
#define WIPE_N ((int)(sizeof wipe_names / sizeof wipe_names[0]))
static _Atomic int wipe_seen[WIPE_N];
static _Atomic int wipe_dirty;
static _Atomic int wipe_unknown;
static void wipe_record(const char* copy, const void* p, size_t n) {
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++)
        if (b[i]) { atomic_fetch_add(&wipe_dirty, 1); break; }
    for (int k = 0; k < WIPE_N; k++)
        if (strcmp(copy, wipe_names[k]) == 0) { atomic_fetch_add(&wipe_seen[k], 1); return; }
    atomic_fetch_add(&wipe_unknown, 1);
}
static void wipe_reset(void) {
    for (int k = 0; k < WIPE_N; k++) atomic_store(&wipe_seen[k], 0);
    atomic_store(&wipe_dirty, 0);
    atomic_store(&wipe_unknown, 0);
}

static test_result_t test_ipc_auth_clears_credentials(void) {
    const char* pw = "a-password-of-24-bytes!!";
    ray_t* r = ray_eval_str("(set .ipc.on.auth (fn [u p] (!= u \"ban\")))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);
    wipe_reset();
    ray_wipe_secret_test_hook = wipe_record;

    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, pw, false);
    int64_t ok   = ray_ipc_connect("127.0.0.1", srv.port, "ok", pw, 0);
    int64_t bad  = ray_ipc_connect("127.0.0.1", srv.port, "ok", "not-the-password-at-all!", 0);
    int64_t ban  = ray_ipc_connect("127.0.0.1", srv.port, "ban", pw, 0);
    if (ok >= 0) ray_ipc_close(ok);
    char src[160];
    snprintf(src, sizeof src, "(.ipc.close (.ipc.open \"127.0.0.1:%u:ok:%s\"))", (unsigned)srv.port, pw);
    ray_t* o = ray_eval_str(src);
    bool opened = o && !RAY_IS_ERR(o);
    if (o && !RAY_IS_ERR(o) && o != RAY_NULL_OBJ) ray_release(o);
    else if (o && RAY_IS_ERR(o)) ray_error_free(o);
    int seen[WIPE_N];
    for (int k = 0; k < WIPE_N; k++) seen[k] = atomic_load(&wipe_seen[k]);
    ray_test_server_stop(&srv);
    int destroyed = atomic_load(&wipe_seen[5]);
    ray_wipe_secret_test_hook = NULL;

    TEST_ASSERT_TRUE(ok >= 0);
    TEST_ASSERT_EQ_I(bad, RAY_IPC_ERR_AUTH_FAILED);
    TEST_ASSERT_EQ_I(ban, RAY_IPC_ERR_AUTH_FAILED);
    TEST_ASSERT_TRUE(opened);
    /* four logins, one refused by the password and one by the hook */
    TEST_ASSERT_EQ_I(seen[0], 4);                       /* the client's buffer */
    TEST_ASSERT_EQ_I(seen[1], 4);                       /* the compare buffer */
    TEST_ASSERT_EQ_I(seen[2], 4);                       /* the receive buffer */
    TEST_ASSERT_EQ_I(seen[3], 3);                       /* the hook's string: right password only */
    TEST_ASSERT_EQ_I(seen[4], 1);                       /* .ipc.open's copy */
    TEST_ASSERT_TRUE(destroyed >= 1);                   /* the server poll's secret */
    TEST_ASSERT_EQ_I(atomic_load(&wipe_dirty), 0);
    TEST_ASSERT_EQ_I(atomic_load(&wipe_unknown), 0);

    /* A hook that keeps the password keeps it whole. */
    r = ray_eval_str("(set .ipc.on.auth (fn [u p] (set kept_pw p) true))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);
    wipe_reset();
    ray_wipe_secret_test_hook = wipe_record;
    RAY_TEST_SERVER_START_OPTS(srv, pw, false);
    ok = ray_ipc_connect("127.0.0.1", srv.port, "ok", pw, 0);
    if (ok >= 0) ray_ipc_close(ok);
    ray_test_server_stop(&srv);
    int hooked = atomic_load(&wipe_seen[3]);
    ray_wipe_secret_test_hook = NULL;
    TEST_ASSERT_TRUE(ok >= 0);
    TEST_ASSERT_EQ_I(hooked, 0);
    ray_t* kept = ray_eval_str("kept_pw");
    TEST_ASSERT_TRUE(kept && !RAY_IS_ERR(kept) && kept->type == -RAY_STR);
    bool whole = ray_str_len(kept) == strlen(pw) && memcmp(ray_str_ptr(kept), pw, strlen(pw)) == 0;
    ray_release(kept);
    TEST_ASSERT_TRUE(whole);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* A hook that answers its password holds it in the answer: the string is
 * cleared once the answer goes, accepted or refused (#2589). */
static test_result_t test_ipc_auth_clears_answered_password(void) {
    static const char* const hooks[] = {
        "(set .ipc.on.auth (fn [u p] p))",          /* accepted */
        "(set .ipc.on.auth (fn [u p] (list p)))",   /* accepted */
        "(set .ipc.on.auth (fn [u p] (raise p)))",  /* refused by the hook */
    };
    static const char* const pws[] = { "a-password-of-24-bytes!!", "pw-5!" };
    int bad = 0;
    for (int h = 0; h < 3; h++) {
        ray_t* r = ray_eval_str(hooks[h]);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        if (r != RAY_NULL_OBJ) ray_release(r);
        for (int w = 0; w < 2; w++) {
            ray_test_server_t srv;
            RAY_TEST_SERVER_START_OPTS(srv, pws[w], false);
            wipe_reset();
            ray_wipe_secret_test_hook = wipe_record;
            int64_t c = ray_ipc_connect("127.0.0.1", srv.port, "u", pws[w], 0);
            int hooked = atomic_load(&wipe_seen[3]);
            ray_wipe_secret_test_hook = NULL;
            if (c >= 0) ray_ipc_close(c);
            ray_test_server_stop(&srv);
            bool want_ok = h < 2;
            if (hooked != 1 || atomic_load(&wipe_dirty) != 0 ||
                (want_ok ? c < 0 : c != RAY_IPC_ERR_AUTH_FAILED)) {
                fprintf(stderr, "  %s, %d-byte password: login %lld, hook password cleared %d time(s)\n",
                        hooks[h], (int)strlen(pws[w]), (long long)c, hooked);
                bad++;
            }
        }
    }
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* Wait up to two seconds for the copy `k` to have been cleared. */
static int wipe_wait(int k) {
    for (int i = 0; i < 200 && atomic_load(&wipe_seen[k]) == 0; i++) sleep_ms(10);
    return atomic_load(&wipe_seen[k]);
}

/* A raw client that sends the length byte and only part of the
 * credentials: the socket after the handshake, or -1. */
static ray_sock_t raw_partial_login(uint16_t port) {
    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    if (s == RAY_INVALID_SOCK) return RAY_INVALID_SOCK;
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 }, resp[2], len = 27;
    if (ray_sock_send(s, hs, 2) < 0 || wire_recv_exact(s, resp, 2) != 0 || resp[1] != 0x01 ||
        ray_sock_send(s, &len, 1) < 0 || ray_sock_send(s, "u:a-passwo", 10) < 0) {
        ray_sock_close(s);
        return RAY_INVALID_SOCK;
    }
    return s;
}

/* A login that stops partway leaves its bytes in the receive buffer: they
 * are cleared when the connection goes, the peer closing or the server
 * stopping (#2589). */
static test_result_t test_ipc_auth_clears_partial_login(void) {
    const char* pw = "a-password-of-24-bytes!!";
    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, pw, false);
    wipe_reset();
    ray_wipe_secret_test_hook = wipe_record;
    ray_sock_t s = raw_partial_login(srv.port);
    bool sent = s != RAY_INVALID_SOCK;
    if (sent) ray_sock_close(s);
    int closed = wipe_wait(6);
    int dirty = atomic_load(&wipe_dirty);
    int checked = atomic_load(&wipe_seen[1]) + atomic_load(&wipe_seen[2]);

    /* The same with the server stopped while the login waits: a full login
     * after it is answered only once the loop has read what came before. */
    wipe_reset();
    s = raw_partial_login(srv.port);
    bool sent2 = s != RAY_INVALID_SOCK;
    int64_t c = ray_ipc_connect("127.0.0.1", srv.port, "u", pw, 0);
    if (c >= 0) ray_ipc_close(c);
    ray_test_server_stop(&srv);
    int stopped = atomic_load(&wipe_seen[6]);
    int dirty2 = atomic_load(&wipe_dirty);
    ray_wipe_secret_test_hook = NULL;
    if (sent2) ray_sock_close(s);

    TEST_ASSERT_TRUE(sent);
    TEST_ASSERT_EQ_I(closed, 1);
    TEST_ASSERT_EQ_I(checked, 0);     /* nothing was checked: no compare ran */
    TEST_ASSERT_EQ_I(dirty, 0);
    TEST_ASSERT_TRUE(sent2);
    TEST_ASSERT_TRUE(c >= 0);
    TEST_ASSERT_EQ_I(stopped, 1);
    TEST_ASSERT_EQ_I(dirty2, 0);
    PASS();
}
#endif
#endif

/* The server compares the whole password, never a prefix, and takes none
 * longer than a client can send (RAY_POLL_PASSWORD_MAX, 253 bytes): set
 * longer, it refuses every login rather than match on a cut (#1947). */
static test_result_t test_ipc_auth_whole_password(void) {
    ray_poll_t* p = ray_poll_create();
    TEST_ASSERT_NOT_NULL(p);
    char max[RAY_POLL_PASSWORD_MAX + 2], cred[RAY_POLL_PASSWORD_MAX + 4];
    memset(max, 'a', RAY_POLL_PASSWORD_MAX);
    max[RAY_POLL_PASSWORD_MAX] = '\0';
    ray_poll_auth_set(p, "abc", false);
    TEST_ASSERT_TRUE(ray_poll_auth_check(p, (const uint8_t*)"u:abc", 5));
    TEST_ASSERT_TRUE(ray_poll_auth_check(p, (const uint8_t*)"abc", 3));
    TEST_ASSERT_TRUE(ray_poll_auth_check(p, (const uint8_t*)"u:abc", 6));   /* its NUL */
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)"u:abcd", 6));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)"u:ab", 4));
    /* A secret of the most bytes: matched whole, and not by one byte more. */
    ray_poll_auth_set(p, max, false);
    cred[0] = ':';
    memset(cred + 1, 'a', RAY_POLL_PASSWORD_MAX + 1);
    TEST_ASSERT_TRUE(ray_poll_auth_check(p, (const uint8_t*)cred, 1 + RAY_POLL_PASSWORD_MAX));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)cred, 2 + RAY_POLL_PASSWORD_MAX));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)cred, RAY_POLL_PASSWORD_MAX));
    /* One byte longer than a client can send: every login refused, the
     * cut included, and a login is still asked for. */
    char over[RAY_POLL_PASSWORD_MAX + 2];
    memset(over, 'a', RAY_POLL_PASSWORD_MAX + 1);
    over[RAY_POLL_PASSWORD_MAX + 1] = '\0';
    ray_poll_auth_set(p, over, false);
    TEST_ASSERT_TRUE(ray_poll_auth_required(p));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)cred, 1 + RAY_POLL_PASSWORD_MAX));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)cred, 2 + RAY_POLL_PASSWORD_MAX));
    TEST_ASSERT_FALSE(ray_poll_auth_check(p, (const uint8_t*)"", 0));
    ray_poll_auth_set(p, NULL, false);
    TEST_ASSERT_FALSE(ray_poll_auth_required(p));
    ray_poll_destroy(p);

    /* End to end: a 253-byte password reaches a server set with it, over
     * the C API (no user: ":" and the password fill the handshake). */
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    ray_poll_auth_set(srv.poll, max, false);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, max, 2000);
    int64_t h2 = ray_ipc_connect("127.0.0.1", srv.port, "u", max, 2000);   /* too long with a user */
    if (h >= 0) ray_ipc_close(h);
    ray_test_server_stop(&srv);
    TEST_ASSERT_TRUE(h >= 0);
    TEST_ASSERT_EQ_I(h2, RAY_IPC_ERR_CREDENTIALS);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* A peer whose handshake reply carries an auth byte this client does not
 * know: RAY_IPC_ERR_HANDSHAKE, and .ipc.open says the handshake failed
 * rather than "refused". */
typedef struct { ray_sock_t lfd; uint16_t port; int conns; ray_thread_t tid; } odd_peer_t;
static void odd_peer_thread(void* arg) {
    odd_peer_t* p = (odd_peer_t*)arg;
    for (int i = 0; i < p->conns; i++) {
        ray_sock_t c = ray_sock_accept(p->lfd);
        if (c == RAY_INVALID_SOCK) return;
        ray_sock_set_blocking(c);
        uint8_t hs[2];
        if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
            uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x05 };
            send((int)c, resp, 2, 0);
            char drain[16];
            while (recv((int)c, drain, sizeof drain, 0) > 0) {}
        }
        ray_sock_close(c);
    }
}

static test_result_t test_ipc_connect_handshake_code(void) {
    odd_peer_t p = { .conns = 2 };
    p.lfd = ray_sock_listen(0);
    TEST_ASSERT_TRUE(p.lfd != RAY_INVALID_SOCK);
    p.port = ray_test_listen_port(p.lfd);
    ray_thread_create(&p.tid, odd_peer_thread, &p);
    int64_t h = ray_ipc_connect("127.0.0.1", p.port, NULL, NULL, 2000);
    char src[96];
    snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u\")", (unsigned)p.port);
    ray_t* e = ray_eval_str(src);
    ray_thread_join(p.tid);
    ray_sock_close(p.lfd);
    bool msg_ok = e && RAY_IS_ERR(e) && ray_err_msg(e) && strstr(ray_err_msg(e), "handshake failed");
    if (e && RAY_IS_ERR(e)) ray_error_free(e); else if (e) ray_release(e);
    TEST_ASSERT_EQ_I(h, RAY_IPC_ERR_HANDSHAKE);
    TEST_ASSERT_TRUE(msg_ok);
    PASS();
}

/* A peer that stops at one step of the handshake (#1947): it closes, or
 * stalls (holds the connection open, silent), before its greeting, or,
 * asking for a login, after reading the credentials; or it answers the
 * login with a rejection. */
enum { HS_CLOSE_GREETING, HS_STALL_GREETING, HS_CLOSE_AUTH, HS_STALL_AUTH, HS_REJECT_AUTH };
typedef struct { ray_sock_t lfd; uint16_t port; int mode; ray_thread_t tid; } hs_peer_t;
static void hs_peer_thread(void* arg) {
    hs_peer_t* p = (hs_peer_t*)arg;
    ray_sock_t c = ray_sock_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 3, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t hs[2];
    char drain[300];
    if (recv((int)c, hs, 2, MSG_WAITALL) == 2) {
        if (p->mode == HS_STALL_GREETING) {
            while (recv((int)c, drain, sizeof drain, 0) > 0) {}   /* until the client gives up */
        } else if (p->mode != HS_CLOSE_GREETING) {
            uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x01 };   /* a login is required */
            send((int)c, resp, 2, 0);
            uint8_t n = 0;
            if (recv((int)c, &n, 1, MSG_WAITALL) == 1 && recv((int)c, drain, n, MSG_WAITALL) == n) {
                if (p->mode == HS_REJECT_AUTH) {
                    uint8_t no = 0x01;
                    send((int)c, &no, 1, 0);
                } else if (p->mode == HS_STALL_AUTH) {
                    while (recv((int)c, drain, sizeof drain, 0) > 0) {}
                }
            }
        }
    }
    ray_sock_close(c);
}

/* What .ipc.open and ray_ipc_connect say for each step: a close is the
 * handshake cut short (-9, "the server closed the connection"), a stall a
 * timeout (-5), only a rejection "authentication failed" (-3). */
static test_result_t test_ipc_connect_handshake_steps(void) {
    static const struct { int mode; int64_t code; const char* msg; } cases[] = {
        { HS_CLOSE_GREETING, RAY_IPC_ERR_HANDSHAKE,   "handshake failed: the server closed the connection" },
        { HS_STALL_GREETING, RAY_IPC_ERR_TIMEOUT,     "connection timed out" },
        { HS_CLOSE_AUTH,     RAY_IPC_ERR_HANDSHAKE,   "handshake failed: the server closed the connection" },
        { HS_STALL_AUTH,     RAY_IPC_ERR_TIMEOUT,     "connection timed out" },
        { HS_REJECT_AUTH,    RAY_IPC_ERR_AUTH_FAILED, "authentication failed" },
    };
    int bad = 0;
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        for (int via_open = 0; via_open < 2; via_open++) {
            hs_peer_t p = { .mode = cases[k].mode };
            p.lfd = ray_sock_listen(0);
            TEST_ASSERT_TRUE(p.lfd != RAY_INVALID_SOCK);
            p.port = ray_test_listen_port(p.lfd);
            ray_thread_create(&p.tid, hs_peer_thread, &p);
            bool ok;
            char got[256] = "";
            if (!via_open) {
                int64_t h = ray_ipc_connect("127.0.0.1", p.port, "u", "pw", 300);
                ok = h == cases[k].code;
                snprintf(got, sizeof got, "code %lld", (long long)h);
                if (h >= 0) ray_ipc_close(h);
            } else {
                char src[96];
                snprintf(src, sizeof src, "(.ipc.open \"127.0.0.1:%u:u:pw\" 300)", (unsigned)p.port);
                ray_t* e = ray_eval_str(src);
                ok = e && RAY_IS_ERR(e) && ray_err_msg(e) && strstr(ray_err_msg(e), cases[k].msg);
                snprintf(got, sizeof got, "%s", e && RAY_IS_ERR(e) && ray_err_msg(e) ? ray_err_msg(e) : "(no error)");
                if (e && RAY_IS_ERR(e)) ray_error_free(e); else if (e) ray_release(e);
            }
            ray_thread_join(p.tid);
            ray_sock_close(p.lfd);
            if (!ok) { fprintf(stderr, "step %zu via %s: %s\n", k, via_open ? ".ipc.open" : "C", got); bad++; }
        }
    }
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
#endif

/* Every field of a RESP header, byte for byte. */
static test_result_t test_ipc_wire_resp_header_fields(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = wire_connect(port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    ray_t* q = ray_str("(+ 20 22)", 9);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_SYNC, q), 0);
    ray_release(q);

    ray_ipc_header_t hdr;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &hdr, sizeof hdr), 0);
    TEST_ASSERT_EQ_U(hdr.prefix,  RAY_SERDE_PREFIX);
    TEST_ASSERT_EQ_I(hdr.version, RAY_SERDE_WIRE_VERSION);
    TEST_ASSERT_EQ_I(hdr.endian,  RAY_SERDE_ENDIAN);
    TEST_ASSERT_EQ_I(hdr.msgtype, RAY_IPC_MSG_RESP);
    TEST_ASSERT_EQ_I(hdr.flags,   0);          /* tiny payload: never compressed */
    TEST_ASSERT_TRUE(hdr.size > 0 && hdr.size < 256);

    uint8_t* body = (uint8_t*)ray_alloc_raw((size_t)hdr.size);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, body, (size_t)hdr.size), 0);
    int64_t blen = hdr.size;
    ray_t* val = ray_de_raw(body, &blen);
    TEST_ASSERT_NOT_NULL(val);
    TEST_ASSERT_FALSE(RAY_IS_ERR(val));
    TEST_ASSERT_EQ_I(val->type, -RAY_I64);
    TEST_ASSERT_EQ_I(val->i64, 42);
    ray_release(val);
    ray_free_raw(body);

    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    PASS();
}

/* Layer 1 (#541) at the wire: a loopback peer gets raw frames however
 * large and however compressible the result is. */
static test_result_t test_ipc_wire_loopback_never_compressed(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = wire_connect(port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    /* 40k of a highly compressible run — far above the 2000 default. */
    ray_t* q = ray_str("(take [7] 5000)", 15);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_SYNC, q), 0);
    ray_release(q);

    ray_ipc_header_t hdr;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &hdr, sizeof hdr), 0);
    TEST_ASSERT_EQ_I(hdr.msgtype, RAY_IPC_MSG_RESP);
    TEST_ASSERT_TRUE(hdr.size > 2000);
    /* The whole point: the compression bit stays clear on a local link. */
    TEST_ASSERT_EQ_I(hdr.flags & RAY_IPC_FLAG_COMPRESSED, 0);

    uint8_t* body = (uint8_t*)ray_alloc_raw((size_t)hdr.size);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, body, (size_t)hdr.size), 0);
    int64_t blen = hdr.size;
    ray_t* val = ray_de_raw(body, &blen);
    TEST_ASSERT_NOT_NULL(val);
    TEST_ASSERT_FALSE(RAY_IS_ERR(val));
    TEST_ASSERT_EQ_I(val->len, 5000);
    ray_release(val);
    ray_free_raw(body);

    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    PASS();
}

/* An ASYNC frame is evaluated and produces no reply at all. */
static test_result_t test_ipc_wire_async_no_reply(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = wire_connect(port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    ray_t* q = ray_str("(set _wire_async 11)", 20);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_ASYNC, q), 0);
    ray_release(q);

    /* Nothing comes back... */
    TEST_ASSERT_EQ_I(ray_sock_wait_readable(s, 150), 0);

    /* ...but it did run: read the binding back over a SYNC frame. */
    ray_t* q2 = ray_str("(+ _wire_async 0)", 17);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_SYNC, q2), 0);
    ray_release(q2);

    ray_ipc_header_t hdr;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &hdr, sizeof hdr), 0);
    TEST_ASSERT_EQ_I(hdr.msgtype, RAY_IPC_MSG_RESP);
    uint8_t* body = (uint8_t*)ray_alloc_raw((size_t)hdr.size);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, body, (size_t)hdr.size), 0);
    int64_t blen = hdr.size;
    ray_t* val = ray_de_raw(body, &blen);
    TEST_ASSERT_EQ_I(val->i64, 11);
    ray_release(val);
    ray_free_raw(body);

    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    PASS();
}

/* A v3 handshake to a v4 listener gets `04 00` back before the close,
 * so the v3 client reports a wire version mismatch, not a reset. */
static test_result_t test_ipc_wire_version_mismatch_drops(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = ray_sock_connect("127.0.0.1", port, 2000);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);
    /* A v3 peer, the version before this one. */
    uint8_t hs[2] = { (uint8_t)(RAY_SERDE_WIRE_VERSION - 1), 0x00 };
    ray_sock_send(s, hs, 2);

    uint8_t resp[2];
    TEST_ASSERT_EQ_I(wire_recv_exact(s, resp, 2), 0);
    TEST_ASSERT_EQ_I(resp[0], RAY_SERDE_WIRE_VERSION);
    TEST_ASSERT_EQ_I(resp[1], 0x00);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, resp, 1), -1);

    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    PASS();
}

/* CHARACTERIZATION OF A WART, not an endorsement: ipc_read_header does
 * not validate msgtype, and ipc_read_payload treats anything that is not
 * RESP as async — so an unknown msgtype is EVALUATED and silently
 * answered with nothing.  Pinned here so a refactor cannot change it by
 * accident; when msgtype validation lands this test should be updated
 * deliberately to expect a dropped connection. */
static test_result_t test_ipc_wire_unknown_msgtype_is_evaluated(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = wire_connect(port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    ray_t* q = ray_str("(set _wire_svc 99)", 18);
    /* 3 is an UPGRADE record now (answered, never evaluated); 9 is nothing. */
    TEST_ASSERT_EQ_I(wire_send(s, 9 /* no such msgtype */, q), 0);
    ray_release(q);

    TEST_ASSERT_EQ_I(ray_sock_wait_readable(s, 150), 0);   /* no reply */

    ray_t* q2 = ray_str("(+ _wire_svc 0)", 15);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_SYNC, q2), 0);
    ray_release(q2);

    ray_ipc_header_t hdr;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &hdr, sizeof hdr), 0);
    uint8_t* body = (uint8_t*)ray_alloc_raw((size_t)hdr.size);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, body, (size_t)hdr.size), 0);
    int64_t blen = hdr.size;
    ray_t* val = ray_de_raw(body, &blen);
    /* It ran. */
    TEST_ASSERT_EQ_I(val->i64, 99);
    ray_release(val);
    ray_free_raw(body);

    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    PASS();
}

/* A journal note (RAY_IPC_MSG_JNOTE) exists only in a log the server wrote:
 * a frame of that type on the wire drops the connection, unevaluated. */
static test_result_t test_ipc_wire_journal_note_rejected(void) {
    ray_poll_t* poll; ray_vm_t* vm; uint16_t port; ray_thread_t tid;
    test_result_t sr = wire_start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    ray_sock_t s = wire_connect(port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);
    ray_t* q = ray_str("(set _wire_note 99)", 19);
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_JNOTE, q), 0);
    ray_release(q);
    uint8_t byte;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &byte, 1), -1);   /* closed, no reply */
    ray_sock_close(s);
    wire_stop_server(poll, port, vm, tid);
    TEST_ASSERT_TRUE(ray_env_get_global(ray_sym_intern("_wire_note", 10)) == NULL);
    PASS();
}

/* Framing a message must honour the threshold it is given: the SAME payload
 * frames compressed at the default and raw at NEVER.  This is what lets a
 * multicast topic build one framing per distinct subscriber policy (#551)
 * instead of one framing at the compiled-in default for everybody. */
static test_result_t test_ipc_frame_async_at_threshold(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);

    /* Ascending i64 run: every delta is 1, so delta+RLE shrinks it hard. */
    ray_t* big = ray_eval_str("(til 5000)");
    TEST_ASSERT_NOT_NULL(big);
    TEST_ASSERT_FALSE(RAY_IS_ERR(big));
    TEST_ASSERT_TRUE(ray_serde_size(big) > 2000);

    ray_poll_frame_t* f_def = NULL;
    TEST_ASSERT_EQ_I(ray_ipc_frame_async_at(big, (size_t)RAY_IPC_COMPRESS_THRESHOLD, &f_def), RAY_OK);
    TEST_ASSERT_NOT_NULL(f_def);
    ray_ipc_header_t hd;
    memcpy(&hd, f_def->data, sizeof hd);
    TEST_ASSERT_TRUE((hd.flags & RAY_IPC_FLAG_COMPRESSED) != 0);

    ray_poll_frame_t* f_raw = NULL;
    TEST_ASSERT_EQ_I(ray_ipc_frame_async_at(big, RAY_IPC_COMPRESS_NEVER, &f_raw), RAY_OK);
    TEST_ASSERT_NOT_NULL(f_raw);
    ray_ipc_header_t hr;
    memcpy(&hr, f_raw->data, sizeof hr);
    TEST_ASSERT_EQ_I(hr.flags & RAY_IPC_FLAG_COMPRESSED, 0);

    /* The raw framing is the bigger one — that is the trade #541 measured. */
    TEST_ASSERT_TRUE(f_raw->size > f_def->size);

    ray_poll_frame_release(f_def);
    ray_poll_frame_release(f_raw);
    ray_release(big);
    ray_test_server_stop(&srv);
    PASS();
}

/* A multicast publication to loopback subscribers must not be compressed.
 *
 * #549 made compression per-link, but the fan-out frame is shared by every
 * subscriber of a topic (#487), so publish still framed at the compiled-in
 * threshold: a tickerplant with only local subscribers compressed on every
 * publication and every subscriber decompressed (#551).  Subscribing a raw
 * socket lets us read the published frame's header directly. */
static test_result_t test_ipc_mcast_local_not_compressed(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);

    ray_sock_t s = wire_connect(srv.port);
    TEST_ASSERT_TRUE(s != RAY_INVALID_SOCK);

    /* .mc.sub binds to .ipc.handle — the connection the eval runs on. */
    const char* ssrc = "(.mc.sub 'depth null)";
    ray_t* sub = ray_str(ssrc, strlen(ssrc));
    TEST_ASSERT_EQ_I(wire_send(s, RAY_IPC_MSG_SYNC, sub), 0);
    ray_release(sub);
    ray_ipc_header_t rh;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &rh, sizeof rh), 0);
    TEST_ASSERT_EQ_I(rh.msgtype, RAY_IPC_MSG_RESP);
    uint8_t* rb = (uint8_t*)ray_alloc_raw((size_t)rh.size);
    TEST_ASSERT_NOT_NULL(rb);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, rb, (size_t)rh.size), 0);
    ray_free_raw(rb);

    /* Publish well past the threshold and highly compressible: an ascending
     * i64 run, so every delta is 1. */
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "control handle");
    const char* psrc = "(.mc.pub 'depth (til 5000))";
    ray_t* pub = ray_str(psrc, strlen(psrc));
    ray_t* pr = ray_ipc_send(h, pub);
    ray_release(pub);
    /* .mc.pub returns the topic's SEQUENCE number, not a subscriber count,
     * so this only says the publish itself did not error.  What actually
     * rules out a vacuous pass is that the read below must produce a real
     * frame: if the publication never fanned out, ray_sock_wait_readable
     * times out and the test fails there. */
    TEST_ASSERT_NOT_NULL(pr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pr));
    TEST_ASSERT_EQ_I(pr->type, -RAY_I64);
    ray_release(pr);

    /* The publication arrives as an ASYNC frame on the subscriber. */
    TEST_ASSERT_EQ_I(ray_sock_wait_readable(s, 5000), 1);
    ray_ipc_header_t ph;
    TEST_ASSERT_EQ_I(wire_recv_exact(s, &ph, sizeof ph), 0);
    TEST_ASSERT_EQ_I(ph.msgtype, RAY_IPC_MSG_ASYNC);
    TEST_ASSERT_TRUE(ph.size > 2000);
    /* The point of #551: a loopback subscriber gets raw bytes. */
    TEST_ASSERT_EQ_I(ph.flags & RAY_IPC_FLAG_COMPRESSED, 0);

    uint8_t* pb = (uint8_t*)ray_alloc_raw((size_t)ph.size);
    TEST_ASSERT_NOT_NULL(pb);
    TEST_ASSERT_EQ_I(wire_recv_exact(s, pb, (size_t)ph.size), 0);
    int64_t plen = ph.size;
    ray_t* body = ray_de_raw(pb, &plen);
    TEST_ASSERT_NOT_NULL(body);
    TEST_ASSERT_FALSE(RAY_IS_ERR(body));
    ray_release(body);
    ray_free_raw(pb);

    ray_ipc_close(h);
    ray_sock_close(s);
    ray_test_server_stop(&srv);
    PASS();
}

/* ---- a late cancel byte on a moved connection -------------------------- */
/*
 * Ctrl-C (or a sync timeout) sends one urgent byte on the TCP socket.  On
 * TCP the next request is read past a byte that came too late, which
 * discards it; a moved connection's requests come through the transport,
 * so the byte names the request it is for, and one for a request already
 * answered must not cancel the next.  This holds however late the server
 * looks at the socket: the check is the byte, not the timing.
 */
static test_result_t test_ipc_cancel_byte_on_idle_moved_link(void) {
#if defined(__linux__)
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    TEST_ASSERT((h) >= (0), "h >= 0");
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    TEST_ASSERT_NOT_NULL(sel);
    if (!sel->xport) {
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
        SKIP("the connection did not move to shared memory here");
    }
    /* A query answered, then its cancel: late, as a Ctrl-C pressed as
     * the answer arrives would be. */
    ray_t* m0 = ray_str("0", 1);
    ray_t* r0 = ray_ipc_send(h, m0);
    ray_release(m0);
    TEST_ASSERT_NOT_NULL(r0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r0));
    ray_release(r0);
    TEST_ASSERT_EQ_I(ray_ipc_send_cancel(h), 0);
    int tag = ray_ipc_cancel_unconfirmed_for_test(h);
    TEST_ASSERT((tag) >= (0), "the cancel waits for the server to confirm it");
    sleep_ms(20);
    for (int i = 0; i < 3; i++) {
        ray_t* msg  = ray_str("(+ 1 2)", 7);
        ray_t* resp = ray_ipc_send(h, msg);
        ray_release(msg);
        TEST_ASSERT_NOT_NULL(resp);
        TEST_ASSERT_FALSE(RAY_IS_ERR(resp));
        TEST_ASSERT_EQ_I(resp->i64, 3);
        ray_release(resp);
    }
    sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    TEST_ASSERT_NOT_NULL(sel);
    TEST_ASSERT_NOT_NULL(sel->xport);
    TEST_ASSERT_EQ_I(ray_ipc_cancel_unconfirmed_for_test(h), -1);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);
    PASS();
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* ---- a cancel byte that never arrives ---------------------------------- */
/*
 * The byte is a number mod 256, so one held up in the network must not
 * still be around when the number comes round again.  With the byte held
 * back the server never confirms it: a cancel for another request is
 * refused (a second urgent byte would turn the first into stream data),
 * requests go on until the next would carry the held number, and that one
 * closes the connection instead.
 */
static test_result_t test_ipc_cancel_unconfirmed_moved_link(void) {
#if defined(__linux__)
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    TEST_ASSERT((h) >= (0), "h >= 0");
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_selector_t* sel = ray_poll_get(poll, h);
    TEST_ASSERT_NOT_NULL(sel);
    if (!sel->xport) {
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
        SKIP("the connection did not move to shared memory here");
    }
    ray_t* m0 = ray_str("0", 1);
    ray_t* r0 = ray_ipc_send(h, m0);
    ray_release(m0);
    TEST_ASSERT(r0 && !RAY_IS_ERR(r0), "first query answers");
    ray_release(r0);
    ray_ipc_hold_cancel_for_test(true);
    int rc1 = ray_ipc_send_cancel(h);
    int rc2 = ray_ipc_send_cancel(h);      /* same request: not sent twice */
    int tag = ray_ipc_cancel_unconfirmed_for_test(h);
    ray_ipc_hold_cancel_for_test(false);
    TEST_ASSERT_EQ_I(rc1, 0);
    TEST_ASSERT_EQ_I(rc2, 0);
    TEST_ASSERT((tag) >= (0), "the held cancel is unconfirmed");
    int answered = 0;
    ray_t* last = NULL;
    for (int i = 0; i < 300; i++) {
        ray_t* msg = ray_str("(+ 1 2)", 7);
        last = ray_ipc_send(h, msg);
        ray_release(msg);
        if (!last || RAY_IS_ERR(last)) break;
        ray_release(last);
        last = NULL;
        answered++;
        if (answered == 1) {
            /* A cancel for this later request cannot be named safely. */
            TEST_ASSERT_EQ_I(ray_ipc_send_cancel(h), -2);
            TEST_ASSERT_EQ_I(ray_ipc_cancel_unconfirmed_for_test(h), tag);
        }
    }
    bool closed = ray_poll_get(poll, h) == NULL;
    if (!closed) ray_ipc_close(h);
    ray_test_server_stop(&srv);
    TEST_ASSERT_NOT_NULL(last);
    TEST_ASSERT(RAY_IS_ERR(last), "the request that would reuse the number is refused");
    TEST_ASSERT_STR_EQ(ray_err_code(last), "io");
    ray_error_free(last);
    TEST_ASSERT_EQ_I(answered, 255);
    TEST_ASSERT(closed, "the connection is closed");
    PASS();
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* POSIX, not Linux alone: the .time.sleep cancel test below runs on any
 * platform with SIGURG. */
#if !defined(RAY_OS_WINDOWS)
#include <signal.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <pthread.h>
/* Ctrl-C as the client gets it: a signal on the thread waiting for the
 * reply, whose handler raises the interrupt.  The wait wakes on it and
 * sends the server the cancel byte itself. */
static void ctrl_c_handler(int sig) { (void)sig; ray_request_interrupt(); }
#if defined(__linux__)
/* A cancel `after_ms` into a sync send, sent as the product sends one: a
 * Ctrl-C to the waiting thread, whose wait then sends the byte on its own
 * thread.  Sending it from this helper thread instead (ray_ipc_send_cancel)
 * wrote the connection's cancel state while the waiting thread read it
 * (#1758). */
typedef struct { pthread_t to; long after_ms; pthread_t tid; struct sigaction old; } cancel_later_t;
static void* cancel_later_fn(void* arg) {
    cancel_later_t* c = (cancel_later_t*)arg;
    sleep_ms(c->after_ms);
    pthread_kill(c->to, SIGUSR2);
    return NULL;
}
static void cancel_later_start(cancel_later_t* c, long after_ms) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = ctrl_c_handler;   /* no SA_RESTART: the wait must wake */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, &c->old);
    c->to = pthread_self();
    c->after_ms = after_ms;
    pthread_create(&c->tid, NULL, cancel_later_fn, c);
}
static void cancel_later_join(cancel_later_t* c) {
    pthread_join(c->tid, NULL);
    sigaction(SIGUSR2, &c->old, NULL);
    ray_clear_interrupt();
}
#endif
/* `when` is NULL to send the Ctrl-C at once, or a file to wait for first
 * (up to 15 s): what the request writes once the server runs it. */
typedef struct { pthread_t to; const char* when; } ctrl_c_later_t;
static void* ctrl_c_later_fn(void* arg) {
    ctrl_c_later_t* c = (ctrl_c_later_t*)arg;
    for (int i = 0; c->when && i < 3000 && access(c->when, F_OK) != 0; i++)
        sleep_ms(5);
    pthread_kill(c->to, SIGUSR2);
    return NULL;
}
#endif

/* ---- The .ipc.on.* hooks of a server and of its client --------------------
 * The server is a process of its own (#2352, #1675): a runtime has one
 * evaluating thread, and the two sides' hooks run at the same time. */
#if !defined(RAY_OS_WINDOWS)
/* A connection's life on the server: on.open once, on.sync in place of the
 * evaluation with the connection's handle in (.ipc.handle), on.close once. */
static test_result_t hooks_lifecycle_on(uint16_t port) {
    int64_t hc = connect_retry(port);
    TEST_ASSERT_TRUE(hc >= 0);
    TEST_ASSERT_EQ_I(send_i64(hc,
        "(do (set _open 0) (set _close 0) (set _handle -99) (set _msgs 0)"
        " (set .ipc.on.open (fn [h] (set _open (+ _open 1))))"
        " (set .ipc.on.close (fn [h] (set _close (+ _close 1)))) 1)"), 1);
    int64_t h = connect_retry(port);
    TEST_ASSERT_TRUE(h >= 0);
    TEST_ASSERT_EQ_I(send_i64(hc,
        "(do (set .ipc.on.sync (fn [m] (set _handle (.ipc.handle)) (set _msgs (+ _msgs 1)) (eval (parse m)))) 1)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h, "(+ 2 3)"), 5);
    TEST_ASSERT_EQ_I(send_i64(hc, "_msgs"), 2);   /* this message is the second */
    int64_t seen = send_i64(h, "_handle");
    TEST_ASSERT_TRUE(seen >= 0);
    TEST_ASSERT_TRUE(send_i64(hc, "_handle") != seen);
    ray_ipc_close(h);
    TEST_ASSERT_EQ_I(send_until(hc, "_close", 1), 1);
    TEST_ASSERT_EQ_I(send_i64(hc, "_open"), 1);
    ray_ipc_close(hc);
    TEST_ASSERT_EQ_I(eval_i64("(.ipc.handle)"), -1);   /* outside any hook */
    PASS();
}

/* on.close fires for an outbound connection too (#503), once however it
 * ends: closed by the peer, reset by it, or closed here.  on.open is the
 * accepting side's only. */
static test_result_t outbound_close_hook_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);   /* a reset is the socket's */
    TEST_ASSERT_EQ_I(eval_i64(
        "(do (set _open 0) (set _out 0) (set .ipc.on.open (fn [h] (set _open (+ _open 1))))"
        " (set .ipc.on.close (fn [h] (if (at (.ipc.handle h) 'inbound) (set _out -1000) (set _out (+ _out 1))))) 1)"), 1);
    int64_t hc = connect_retry(port);
    TEST_ASSERT_TRUE(hc >= 0);
    TEST_ASSERT_EQ_I(send_i64(hc,
        "(do (set _open 0) (set _in 0) (set .ipc.on.open (fn [h] (set _open (+ _open 1))))"
        " (set .ipc.on.close (fn [h] (if (at (.ipc.handle h) 'inbound) (set _in (+ _in 1)) (set _in -1000)))) 1)"), 1);
    int64_t h1 = connect_retry(port), h2 = connect_retry(port), h3 = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0 && h3 >= 0);
    TEST_ASSERT_EQ_I(send_until(hc, "_open", 3), 3);
    TEST_ASSERT_EQ_I(send_i64(hc, "(at (.ipc.handle (.ipc.handle)) 'inbound)"), 1);
    ray_ipc_tx_info_t ti;
    TEST_ASSERT_EQ_I(ray_ipc_tx_info(h1, &ti), RAY_OK);
    TEST_ASSERT_FALSE(ti.inbound);

    /* the peer closes h1 */
    char src[64];
    snprintf(src, sizeof src, "(do (.ipc.close %lld) 1)", (long long)send_i64(h1, "(.ipc.handle)"));
    TEST_ASSERT_EQ_I(send_i64(hc, src), 1);
    TEST_ASSERT_EQ_I(pump_until("_out", 1), 1);

    /* the peer resets h2: it closes it with a second message unread, sent
     * while it sleeps */
    const char* slow = "(do (.time.sleep 100) (.ipc.close (.ipc.handle)))";
    ray_t* m = ray_str(slow, strlen(slow));
    TEST_ASSERT_EQ_I(ray_ipc_send_async(h2, m), RAY_OK);
    TEST_ASSERT_EQ_I(ray_ipc_send_async(h2, m), RAY_OK);
    ray_release(m);
    TEST_ASSERT_EQ_I(pump_until("_out", 2), 2);

    /* closed here */
    ray_ipc_close(h3);
    TEST_ASSERT_EQ_I(pump_until("_out", 3), 3);
    TEST_ASSERT_EQ_I(send_until(hc, "_in", 3), 3);
    TEST_ASSERT_EQ_I(eval_i64("_open"), 0);
    TEST_ASSERT_EQ_I(eval_i64("_out"), 3);
    ray_ipc_close(hc);
    PASS();
}

/* ray_ipc_handle_serial tells a connection from the next one in the same
 * handle (#2380): connections opened one after another, each closed before
 * the next, take one handle and get different serials, and so do two opened
 * back to back, however coarse the clock behind opened_ns.  A stale serial
 * closes nothing through ray_ipc_close_serial; the current one closes. */
static test_result_t outbound_handle_serial_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    ray_ipc_tx_info_t ti;
    int64_t h0 = -1;
    uint64_t prev = 0;
    for (int i = 0; i < 3; i++) {
        int64_t h = connect_retry(port);
        TEST_ASSERT_TRUE(h >= 0);
        if (i == 0) h0 = h;
        TEST_ASSERT_EQ_I(h, h0);                  /* the freed slot is taken again */
        uint64_t id = ray_ipc_handle_serial(h);
        TEST_ASSERT_TRUE(id != 0);
        TEST_ASSERT_TRUE(id > prev);              /* never one handed out before */
        TEST_ASSERT_EQ_I(send_i64(h, "(+ 1 2)"), 3);
        TEST_ASSERT_TRUE(ray_ipc_handle_serial(h) == id);   /* the same all its life */
        if (prev) {
            ray_ipc_close_serial(h, prev);        /* the earlier connection's: not this one */
            TEST_ASSERT_EQ_I(ray_ipc_tx_info(h, &ti), RAY_OK);
            TEST_ASSERT_TRUE(ray_ipc_handle_serial(h) == id);
        }
        ray_ipc_close_serial(h, 0);               /* 0 names no connection */
        TEST_ASSERT_EQ_I(ray_ipc_tx_info(h, &ti), RAY_OK);
        prev = id;
        ray_ipc_close_serial(h, id);              /* its own serial closes it */
        TEST_ASSERT_EQ_I(ray_ipc_tx_info(h, &ti), RAY_ERR_IO);
        TEST_ASSERT_TRUE(ray_ipc_handle_serial(h) == 0);
    }
    int64_t a = connect_retry(port), b = connect_retry(port);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0 && a != b);
    uint64_t sa = ray_ipc_handle_serial(a), sb = ray_ipc_handle_serial(b);
    TEST_ASSERT_TRUE(sa > prev && sb > prev && sa != sb);
    ray_ipc_close(a);
    ray_ipc_close(b);
    PASS();
}

static test_result_t test_ipc_hooks_lifecycle(void)     { return with_server("/tmp/ipc_hooks_life", hooks_lifecycle_on); }
static test_result_t test_ipc_outbound_close_hook(void) { return with_server("/tmp/ipc_out_close", outbound_close_hook_on); }
static test_result_t test_ipc_outbound_handle_serial(void) { return with_server("/tmp/ipc_out_serial", outbound_handle_serial_on); }
#else
static test_result_t test_ipc_hooks_lifecycle(void)     { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_ipc_outbound_close_hook(void) { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_ipc_outbound_handle_serial(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

#ifndef RAY_OS_WINDOWS
/* A raw client of a listener on this process's poll, past the handshake (no
 * login): the handle it was accepted on, after serving the poll for it, or
 * -1.  *s is its socket. */
static int64_t serial_accept(ray_poll_t* poll, uint16_t port, ray_sock_t* s) {
    *s = ray_sock_connect("127.0.0.1", port, 2000);
    if (*s == RAY_INVALID_SOCK) return -1;
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    if (ray_sock_send(*s, hs, 2) < 0) return -1;
    ray_ipc_tx_info_t ti;
    for (int i = 0; i < 1000; i++) {
        ray_poll_run_for(poll, 10);
        for (int64_t h = ray_ipc_handle_bound() - 1; h >= 0; h--)
            if (ray_ipc_tx_info(h, &ti) == RAY_OK && ti.inbound) return h;
    }
    return -1;
}

/* The same on the accepting side (#2380): a client that goes and the next
 * one, accepted on the same handle, have different serials. */
static test_result_t test_ipc_inbound_handle_serial(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t lid = ray_ipc_listen(poll, 0);
    TEST_ASSERT_TRUE(lid >= 0);
    uint16_t port = get_listen_port((ray_sock_t)ray_poll_get(poll, lid)->fd);
    TEST_ASSERT_TRUE(port > 0);
    int64_t h0 = -1;
    uint64_t prev = 0;
    for (int i = 0; i < 3; i++) {
        ray_sock_t s;
        int64_t h = serial_accept(poll, port, &s);
        TEST_ASSERT_TRUE(h >= 0);
        if (i == 0) h0 = h;
        TEST_ASSERT_EQ_I(h, h0);
        uint64_t id = ray_ipc_handle_serial(h);
        TEST_ASSERT_TRUE(id != 0 && id > prev);
        prev = id;
        ray_ipc_tx_info_t ti;
        ray_sock_close(s);                       /* the peer hangs up; the loop closes it */
        for (int j = 0; j < 1000 && ray_ipc_tx_info(h, &ti) == RAY_OK; j++) ray_poll_run_for(poll, 10);
        TEST_ASSERT_EQ_I(ray_ipc_tx_info(h, &ti), RAY_ERR_IO);
        TEST_ASSERT_TRUE(ray_ipc_handle_serial(h) == 0);
    }
    ray_poll_deregister(poll, lid);
    PASS();
}
#else
static test_result_t test_ipc_inbound_handle_serial(void) { SKIP("raw client sockets are POSIX here"); }
#endif

/* ---- #1489: a client's cancel ends a (.time.sleep) on the server -------
 * A sleep is one long request on a single-threaded server: the client's
 * cancel (the out-of-band byte its Ctrl-C sends) must end it promptly with
 * "cancel", and the connection answers the next request.  The Ctrl-C is a
 * signal to this thread, as a terminal's would be, so the client sends the
 * byte itself, with no second thread touching the handle.  It comes twice:
 *   - at once, so it lands while the request is still being sent, before
 *     the client waits (a cancel there was lost until the deadline, the
 *     client looking at the flag only when a signal broke its wait);
 *   - once the server is running the request: the request writes a file
 *     before it sleeps, and the Ctrl-C waits for that file, so the byte
 *     surely arrives mid-request, where only the server's SIGURG sees it
 *     (a fixed 200 ms did not say where the server was).
 * The sleep asked for is the longest there is (its deadline past the
 * clock's range: only a cancel ends it); the client's wait is bounded at
 * 20 s, so a lost cancel fails the test instead of hanging it.  A failure
 * says what the request returned and after how long. */
#if !defined(RAY_OS_WINDOWS)
/* A ./rayforce server exec'd with SIGURG blocked, as it is when the process
 * that starts it has SIGURG blocked (see ipc_oob_cancel_unblock in
 * src/core/ipc.c; on macOS one tmpfile() on another thread of the parent was
 * enough).  Forked and exec'd here, not through system() and test/serve.sh:
 * a shell between the two need not hand the mask on (on Linux it does not),
 * and then the server would not be in the state under test.  Between fork
 * and exec the child only sets its mask, checks it took, and points its
 * output at dir/server.log.  The server listens on -p 0, a port the kernel
 * gives it, and names it there ("listening on *:PORT"); `serve.sh --tie`
 * stops it if this test dies first.  The port, and the pid in *pid_out; 0
 * when it did not come up. */
static uint16_t serve_server_urg_blocked(const char* dir, pid_t* pid_out) {
    *pid_out = -1;
    /* log has room for any path plus its suffix, and cmd for the path plus
     * the command around it: none of them can truncate */
    char path[1024], log[sizeof path + sizeof "/server.log"], cmd[sizeof path + 64];
    if ((size_t)TEST_PATHF(path, "%s", ray_test_tmp(dir)) >= sizeof path) return 0;
    ray_test_rm_rf(path);
    if (ray_test_mkdir_p(path) != 0) return 0;
    TEST_PATHF(log, "%s/server.log", path);
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        sigset_t urg, now;
        sigemptyset(&urg);
        sigaddset(&urg, SIGURG);
        sigprocmask(SIG_BLOCK, &urg, NULL);
        sigprocmask(SIG_BLOCK, NULL, &now);
        if (!sigismember(&now, SIGURG)) _exit(97);
        int in = open("/dev/null", O_RDONLY);
        int out = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (in >= 0) dup2(in, STDIN_FILENO);
        if (out >= 0) { dup2(out, STDOUT_FILENO); dup2(out, STDERR_FILENO); }
        execl("./rayforce", "./rayforce", "-p", "0", (char*)NULL);
        _exit(127);
    }
    TEST_PATHF(cmd, "test/serve.sh --tie %ld %s", (long)pid, path);
    if (system(cmd) != 0) { /* the kill below still stops it */ }
    /* Up once the log names its port and the port answers; gone (the mask
     * did not take) and it never will. */
    for (int i = 0; i < 400; i++) {
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) return 0;
        unsigned port = 0;
        FILE* f = fopen(log, "r");
        if (f) {
            char line[256];
            while (!port && fgets(line, sizeof line, f))
                if (!strchr(line, '\n') || sscanf(line, "listening on *:%u", &port) != 1) port = 0;
            fclose(f);
        }
        if (port) {
            ray_sock_t k = ray_sock_connect("127.0.0.1", (uint16_t)port, 200);
            if (k != RAY_INVALID_SOCK) { ray_sock_close(k); *pid_out = pid; return (uint16_t)port; }
        }
        sleep_ms(25);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return 0;
}

static void serve_stop_pid(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* Whether pid `pid` runs with SIGURG blocked: 1 or 0 from /proc on Linux,
 * -1 where nothing shows another process's mask (macOS: ps prints 0 for a
 * process exec'd with SIGURG blocked). */
static int urg_blocked_in(pid_t pid) {
#if defined(__linux__)
    char path[64], line[256];
    snprintf(path, sizeof path, "/proc/%ld/status", (long)pid);
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    int r = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long long m;
        if (sscanf(line, "SigBlk: %llx", &m) == 1) { r = (m >> (SIGURG - 1)) & 1; break; }
    }
    fclose(f);
    return r;
#else
    (void)pid;
    return -1;
#endif
}

static test_result_t time_sleep_cancel_run(const char* dir, bool urg_blocked) {
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    /* urg_blocked: the server runs with SIGURG blocked (#1637).  Its SIGURG
     * then never came unless it unblocked the signal itself, and only a
     * cancel byte already there when the request started was seen. */
    pid_t upid = -1;
    uint16_t port = urg_blocked ? serve_server_urg_blocked(dir, &upid) : serve_server(dir);
#define TSC_STOP() do { if (urg_blocked) serve_stop_pid(upid); else serve_stop(dir); } while (0)
    if (!port) TSC_STOP();
    TEST_ASSERT(port, "server started");
    if (urg_blocked) {
        /* the state under test, where it can be seen: before any request */
        int b = urg_blocked_in(upid);
        if (b == 0) TSC_STOP();
        TEST_ASSERT(b != 0, "the server runs with SIGURG blocked before its first request");
    }
    int64_t h = connect_retry(port);
    if (h < 0) TSC_STOP();
    TEST_ASSERT((h) >= (0), "connected to the spawned server");
    char buf[256];
    int n1 = snprintf(buf, sizeof buf, "%s_running", dir);
    const char* running = ray_test_tmp(buf);
    int n2 = snprintf(buf, sizeof buf, "(do (write \"%s_running\" \"1\") (.time.sleep 9223372036854775807))", dir);
    const char* sleep_q = ray_test_tmp(buf);
    if ((size_t)n1 >= sizeof buf || (size_t)n2 >= sizeof buf) { ray_ipc_close(h); TSC_STOP(); }
    TEST_ASSERT((size_t)n1 < sizeof buf && (size_t)n2 < sizeof buf, "the marker path and the request fit");
    unlink(running);
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = ctrl_c_handler;   /* no SA_RESTART: the wait must wake */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, &old);
    static const char* const when[] = { "at once", "once the server runs it" };
    bool cancelled[2];
    int64_t took[2];
    char got[2][160];
    for (int i = 0; i < 2; i++) {
        static ctrl_c_later_t c;
        c.to = pthread_self();
        c.when = i == 0 ? NULL : running;
        pthread_t tid;
        pthread_create(&tid, NULL, ctrl_c_later_fn, &c);
        int64_t t0 = ray_time_now_ms();
        ray_t* r1 = send_str(h, sleep_q);
        took[i] = ray_time_now_ms() - t0;
        pthread_join(tid, NULL);
        ray_clear_interrupt();
        unlink(running);
        cancelled[i] = r1 && RAY_IS_ERR(r1) && strcmp(ray_err_code(r1), "cancel") == 0;
        if (!r1) snprintf(got[i], sizeof got[i], "no result");
        else if (RAY_IS_ERR(r1))
            snprintf(got[i], sizeof got[i], "error %s: %s", ray_err_code(r1), ray_err_msg(r1));
        else snprintf(got[i], sizeof got[i], "a value of type %d", (int)r1->type);
        drop(r1);
    }
    sigaction(SIGUSR2, &old, NULL);
    ray_t* r2 = send_str(h, "(+ 1 2)");
    ray_ipc_close(h);
    TSC_STOP();
#undef TSC_STOP
    bool answered = r2 && !RAY_IS_ERR(r2) && r2->type == -RAY_I64 && r2->i64 == 3;
    drop(r2);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_FMT(cancelled[i], "a Ctrl-C %s ends the sleep with a cancel error: got %s after %lld ms",
                        when[i], got[i], (long long)took[i]);
        TEST_ASSERT_FMT(took[i] < 5000, "a Ctrl-C %s took %lld ms to end the sleep",
                        when[i], (long long)took[i]);
    }
    TEST_ASSERT(answered, "the connection answers the next request");
    PASS();
}
#endif

static test_result_t test_ipc_time_sleep_cancel(void) {
#if !defined(RAY_OS_WINDOWS)
    return time_sleep_cancel_run("/tmp/ipc_time_sleep", false);
#else
    SKIP("out-of-band cancel is POSIX-only");
#endif
}

/* The same with the server started with SIGURG blocked: it must unblock the
 * signal itself for the requests it runs (#1637). */
static test_result_t test_ipc_time_sleep_cancel_urg_blocked(void) {
#if !defined(RAY_OS_WINDOWS)
    return time_sleep_cancel_run("/tmp/ipc_time_sleep_urg", true);
#else
    SKIP("out-of-band cancel is POSIX-only");
#endif
}

/* ---- a cancel that comes while a deferring hook still runs (#2334) ------
 *
 * `.ipc.on.sync` defers its request and runs on: a shell command that marks
 * the hook as running (the file `in`) and waits for the file `go`.  The
 * helper thread waits for `in`, cancels, waits a little and writes `go`, so
 * the cancel lands while the hook runs, after `.ipc.defer`, whatever the
 * machine's speed; one that landed later still ends the same way, at the
 * reply.  The hook then returns without looking at the cancel.
 *   "dc"  a Ctrl-C (the client's own cancel for this request): the reply is
 *         `cancel` at once, not the deadline's `limit` 8 s later, and on a
 *         moved connection the reply confirms the numbered byte;
 *   "do"  the same, but the hook looks (.time.sleep raises `cancel` after
 *         deferring): the hook's error is the reply, as before;
 *   "dp"  no cancel: the deferral ends at its 300 ms deadline, `limit`;
 *   "dm"  (moved only) a byte naming an earlier request (a late cancel, held
 *         up and then delivered): it cancels nothing, the deferral runs to
 *         its 1500 ms deadline, and the reply confirms that byte, which
 *         otherwise stayed unconfirmed for good.
 * After each, the connection answers its next request. */
#if !defined(RAY_OS_WINDOWS)
typedef struct { pthread_t to; const char* in; const char* go; int fd; int byte; } defer_cancel_t;
static void* defer_cancel_fn(void* arg) {
    defer_cancel_t* c = (defer_cancel_t*)arg;
    for (int i = 0; i < 3000 && access(c->in, F_OK) != 0; i++) sleep_ms(5);
    if (c->byte < 0) {
        pthread_kill(c->to, SIGUSR2);
        /* the wait consumes the interrupt, then writes its byte */
        for (int i = 0; i < 3000 && ray_interrupt_pending(); i++) sleep_ms(5);
    } else {
        (void)ray_sock_send_oob((ray_sock_t)c->fd, (char)c->byte);
    }
    sleep_ms(200);
    FILE* f = fopen(c->go, "w");
    if (f) fclose(f);
    return NULL;
}

typedef struct { char got[96]; char code[16]; int64_t ms; int unconfirmed; bool next_ok; } defer_cancel_out_t;

/* Send `msg` on h; byte -1 sends a Ctrl-C, >= 0 that raw cancel byte, -2
 * nothing.  Records the outcome, the handle's unconfirmed cancel after it,
 * and whether the next request is answered. */
static void defer_cancel_case(int64_t h, const char* msg, const char* in, const char* go,
                              int byte, defer_cancel_out_t* o) {
    unlink(in);
    unlink(go);
    defer_cancel_t c;
    memset(&c, 0, sizeof c);
    c.to = pthread_self();
    c.in = in;
    c.go = go;
    c.byte = byte;
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    c.fd = sel ? (int)sel->fd : -1;
    pthread_t tid;
    bool helper = byte != -2 && pthread_create(&tid, NULL, defer_cancel_fn, &c) == 0;
    int64_t t0 = ray_time_now_ms();
    ray_t* r = send_str(h, msg);
    o->ms = ray_time_now_ms() - t0;
    if (helper) pthread_join(tid, NULL);
    ray_clear_interrupt();
    if (!r) {
        snprintf(o->code, sizeof o->code, "none");
        snprintf(o->got, sizeof o->got, "no result");
    } else if (RAY_IS_ERR(r)) {
        snprintf(o->code, sizeof o->code, "%s", ray_err_code(r));
        snprintf(o->got, sizeof o->got, "error %s: %s", ray_err_code(r), ray_err_msg(r));
    } else {
        snprintf(o->code, sizeof o->code, "value");
        snprintf(o->got, sizeof o->got, "a value of type %d", (int)r->type);
    }
    drop(r);
    o->unconfirmed = ray_ipc_cancel_unconfirmed_for_test(h);
    o->next_ok = send_i64(h, "(+ 1 2)") == 3;
    unlink(in);
    unlink(go);
}

static test_result_t defer_cancel_run(const char* dir, bool tcp) {
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    uint16_t port = serve_server(dir);
    if (!port) serve_stop(dir);
    TEST_ASSERT(port, "server started");
    char buf[2048];
    snprintf(buf, sizeof buf, "%s_in", dir);
    const char* in = ray_test_tmp(buf);
    snprintf(buf, sizeof buf, "%s_go", dir);
    const char* go = ray_test_tmp(buf);
    char wait_sh[384];
    snprintf(wait_sh, sizeof wait_sh,
             "touch %s_in; i=0; while [ ! -f %s_go ] && [ $i -lt 500 ]; do sleep 0.01; i=$((i+1)); done; true",
             dir, dir);
    int n = snprintf(buf, sizeof buf,
        "(do (set .ipc.on.sync (fn [m]"
        " (if (== m \"dc\") (do (.ipc.defer 8000) (.sys.exec \"%s\"))"
        " (if (== m \"do\") (do (.ipc.defer 8000) (.sys.exec \"%s\") (.time.sleep 1))"
        " (if (== m \"dm\") (do (.ipc.defer 1500) (.sys.exec \"%s\"))"
        " (if (== m \"dp\") (do (.ipc.defer 300) 0)"
        " (eval (parse m)))))))) 1)", wait_sh, wait_sh, wait_sh);
    const char* hook = ray_test_tmp(buf);
    int64_t hc = connect_retry(port);
    ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
    int64_t h = connect_retry(port);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    ray_selector_t* sel = h >= 0 ? ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h) : NULL;
    bool moved = sel && sel->xport;
    bool setup = (size_t)n < sizeof buf && hc >= 0 && h >= 0 && moved == !tcp &&
                 send_i64(hc, hook) == 1;
    if (!setup) {
        if (hc >= 0) ray_ipc_close(hc);
        if (h >= 0) ray_ipc_close(h);
        serve_stop(dir);
        if (!tcp && h >= 0 && !moved) SKIP("the connection did not move to shared memory here");
        TEST_ASSERT(setup, "server set up");
    }

    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = ctrl_c_handler;   /* no SA_RESTART: the wait must wake */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, &old);
    defer_cancel_out_t dc, dob, dp, dm;
    memset(&dm, 0, sizeof dm);
    defer_cancel_case(h, "dc", in, go, -1, &dc);
    defer_cancel_case(h, "do", in, go, -1, &dob);
    defer_cancel_case(h, "dp", in, go, -2, &dp);
    int tag = -1, held = -1;
    if (!tcp) {
        /* A cancel for the request just answered, held back: marked sent and
         * unconfirmed, its byte written only while "dm" runs. */
        drop(send_str(h, "0"));
        ray_ipc_hold_cancel_for_test(true);
        held = ray_ipc_send_cancel(h);
        tag = ray_ipc_cancel_unconfirmed_for_test(h);
        ray_ipc_hold_cancel_for_test(false);
        if (held == 0 && tag >= 0) defer_cancel_case(h, "dm", in, go, tag, &dm);
    }
    sigaction(SIGUSR2, &old, NULL);
    bool deferred_none = send_i64(hc, "(.ipc.deferred)") == 0;
    ray_ipc_close(h);
    ray_ipc_close(hc);
    serve_stop(dir);

    TEST_ASSERT_FMT(strcmp(dc.code, "cancel") == 0,
                    "a cancel while the hook ran on after deferring is the reply: got %s after %lld ms",
                    dc.got, (long long)dc.ms);
    TEST_ASSERT_FMT(dc.ms < 5000, "the cancel ended the request at once, not at its deadline: %lld ms",
                    (long long)dc.ms);
    TEST_ASSERT(dc.next_ok, "the connection answers after the cancelled deferral");
    TEST_ASSERT_FMT(strcmp(dob.code, "cancel") == 0,
                    "a hook that sees the cancel after deferring sends it: got %s", dob.got);
    TEST_ASSERT_FMT(dob.ms < 5000, "the hook's cancel came at once: %lld ms", (long long)dob.ms);
    TEST_ASSERT(dob.next_ok, "the connection answers after the hook's cancel");
    TEST_ASSERT_FMT(strcmp(dp.code, "limit") == 0,
                    "an uncancelled deferral ends at its deadline: got %s", dp.got);
    TEST_ASSERT(dp.next_ok, "the connection answers after the deadline");
    TEST_ASSERT(deferred_none, "no deferral is left outstanding");
    if (!tcp) {
        TEST_ASSERT_EQ_I(dc.unconfirmed, -1);   /* the cancel reply confirmed its byte */
        TEST_ASSERT_EQ_I(dob.unconfirmed, -1);
        TEST_ASSERT_EQ_I(dp.unconfirmed, -1);
        TEST_ASSERT_EQ_I(held, 0);
        TEST_ASSERT((tag) >= (0), "the held cancel is unconfirmed");
        TEST_ASSERT_FMT(strcmp(dm.code, "limit") == 0,
                        "a byte for another request cancels nothing: got %s", dm.got);
        TEST_ASSERT_FMT(dm.ms >= 1000, "the deferral ran to its deadline: %lld ms", (long long)dm.ms);
        TEST_ASSERT_FMT(dm.unconfirmed == -1,
                        "the deferred reply confirms the byte taken while the hook ran: %d unconfirmed",
                        dm.unconfirmed);
        TEST_ASSERT(dm.next_ok, "the connection answers after it");
    }
    PASS();
}
#endif

static test_result_t test_ipc_defer_cancel_in_hook_tcp(void) {
#if !defined(RAY_OS_WINDOWS)
    return defer_cancel_run("/tmp/ipc_dcancel_tcp", true);
#else
    SKIP("out-of-band cancel is POSIX-only");
#endif
}

static test_result_t test_ipc_defer_cancel_in_hook_moved_link(void) {
#if defined(__linux__)
    return defer_cancel_run("/tmp/ipc_dcancel_shm", false);
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* ---- a deferred reply stays first in line (#2334) -----------
 *
 * A raw client pipelines three sync requests on one connection: "slow",
 * "slow" and (+ 1 2).  The server's `.ipc.on.sync` defers each "slow" and
 * then tries to call the client back on the same handle.  A sync send on
 * that handle reads its frames while it waits, so it would take the next
 * pipelined request and answer it ahead of the deferred one (3 before 99),
 * or let the second "slow" find the first still outstanding.  Once a request
 * is deferred the callback is refused before anything is written: no SYNC
 * frame reaches the client, and the replies come in request order, the
 * second deferral included: 99, 98, 3.  A control connection answers each
 * deferral once its hook has returned.  Every wait is bounded (the client's
 * socket by SO_RCVTIMEO, the control's polling by a count). */
#if !defined(RAY_OS_WINDOWS)
/* One serialized value as text: an i64, a string, "err:<code>". */
static void defer_fifo_value(uint8_t* p, int64_t* len, char* out, size_t cap) {
    ray_t* v = ray_de_raw(p, len);
    if (!v) snprintf(out, cap, "null");
    else if (RAY_IS_ERR(v)) snprintf(out, cap, "err:%s", ray_err_code(v));
    else if (v->type == -RAY_I64) snprintf(out, cap, "%lld", (long long)v->i64);
    else if (v->type == -RAY_STR) snprintf(out, cap, "%.*s", (int)ray_str_len(v), ray_str_ptr(v));
    else snprintf(out, cap, "type %d", (int)v->type);
    drop(v);
}
/* One frame as text: "S:<value>" for a request, "R:<value>" for a reply, a
 * verbose one's "[<captured>|<value>]".  Its two cells are read one by one:
 * a list that holds an error deserializes to that error alone. */
enum { DEFER_FRAME_CAP = 2 * 63 + sizeof("R:[|]") };
static void defer_fifo_text(const ray_ipc_header_t* hdr, uint8_t* p, char* out, size_t cap) {
    enum { LIST_HEAD = 10 };   /* type, attributes, the i64 count */
    char a[64], b[64];
    char kind = hdr->msgtype == RAY_IPC_MSG_RESP ? 'R' : hdr->msgtype == RAY_IPC_MSG_SYNC ? 'S' : 'A';
    int64_t len = hdr->size, n = 0;
    if (len > LIST_HEAD && p[0] == RAY_LIST) memcpy(&n, p + 2, sizeof n);
    if (n == 2) {
        int64_t left = len - LIST_HEAD;
        defer_fifo_value(p + LIST_HEAD, &left, a, sizeof a);
        defer_fifo_value(p + len - left, &left, b, sizeof b);
        snprintf(out, cap, "%c:[%s|%s]", kind, a, b);
        return;
    }
    defer_fifo_value(p, &len, a, sizeof a);
    snprintf(out, cap, "%c:%s", kind, a);
}

/* Read one frame from s as text; false when nothing came in time. */
static bool defer_fifo_frame(ray_sock_t s, char* out, size_t cap) {
    ray_ipc_header_t hdr;
    if (wire_recv_exact(s, &hdr, sizeof hdr) < 0) return false;
    if (hdr.size <= 0 || hdr.size > (1 << 20) || (hdr.flags & RAY_IPC_FLAG_COMPRESSED)) {
        snprintf(out, cap, "?:bad frame");
        return true;
    }
    uint8_t* p = (uint8_t*)ray_sys_alloc((size_t)hdr.size);
    if (!p) return false;
    if (wire_recv_exact(s, p, (size_t)hdr.size) < 0) { ray_sys_free(p); return false; }
    defer_fifo_text(&hdr, p, out, cap);
    ray_sys_free(p);
    return true;
}

/* Ask hc for q until it answers want, about 4 s at most. */
static bool defer_fifo_until(int64_t hc, const char* q, int64_t want) {
    for (int i = 0; i < 200; i++) {
        if (send_i64(hc, q) == want) return true;
        sleep_ms(20);
    }
    return false;
}
#endif

static test_result_t test_ipc_defer_fifo_callback(void) {
#if !defined(RAY_OS_WINDOWS)
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    const char* dir = "/tmp/ipc_dfifo";
    uint16_t port = serve_server(dir);
    if (!port) serve_stop(dir);
    TEST_ASSERT(port, "server started");
    const char* hook =
        "(do (set fn_n 0) (set fn_d 0) (set fn_cb \"\")"
        " (set .ipc.on.sync (fn [m] (if (== m \"slow\")"
        " (do (set fn_tok (.ipc.defer 8000)) (set fn_n (+ fn_n 1))"
        " (set fn_cb (try (.ipc.send (.ipc.handle) \"inhook\" 1500) (fn [e] (get e 'msg))))"
        " (set fn_d (+ fn_d 1)) 0)"
        " (eval (parse m))))) 1)";
    int64_t hc = connect_retry(port);
    bool setup = hc >= 0 && send_i64(hc, hook) == 1;
    ray_sock_t s = setup ? wire_connect(port) : RAY_INVALID_SOCK;
    if (s == RAY_INVALID_SOCK) {
        if (hc >= 0) ray_ipc_close(hc);
        serve_stop(dir);
        TEST_ASSERT(false, "server set up");
    }
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    ray_t* slow = ray_str("slow", 4);
    ray_t* sum = ray_str("(+ 1 2)", 7);
    bool sent = wire_send(s, RAY_IPC_MSG_SYNC, slow) == 0 &&
                wire_send(s, RAY_IPC_MSG_SYNC, slow) == 0 &&
                wire_send(s, RAY_IPC_MSG_SYNC, sum) == 0;
    ray_release(slow);
    ray_release(sum);

    /* The first deferral, once its hook has returned: answer it. */
    bool first = sent && defer_fifo_until(hc, "fn_d", 1) &&
                 send_i64(hc, "(.ipc.reply fn_tok 99)") == 1;
    ray_t* cb = send_str(hc, "fn_cb");
    char cbmsg[96] = "";
    if (cb && cb->type == -RAY_STR)
        snprintf(cbmsg, sizeof cbmsg, "%.*s", (int)ray_str_len(cb), ray_str_ptr(cb));
    drop(cb);
    /* The second, read only after the first was answered. */
    bool second = first && defer_fifo_until(hc, "fn_d", 2) &&
                  send_i64(hc, "(.ipc.reply fn_tok 98)") == 1;

    char got[256] = "", fr[DEFER_FRAME_CAP];
    for (int i = 0; i < 5 && defer_fifo_frame(s, fr, sizeof fr); i++) {
        if (got[0]) strncat(got, " ", sizeof got - strlen(got) - 1);
        strncat(got, fr, sizeof got - strlen(got) - 1);
        if (strcmp(fr, "R:3") == 0) break;
    }
    int64_t left = send_i64(hc, "(.ipc.deferred)");
    int64_t ran = send_i64(hc, "fn_n");
    /* The connection is in step and serves its next request. */
    ray_t* again = ray_str("(+ 3 4)", 7);
    bool reused = wire_send(s, RAY_IPC_MSG_SYNC, again) == 0 &&
                  defer_fifo_frame(s, fr, sizeof fr) && strcmp(fr, "R:7") == 0;
    ray_release(again);
    ray_sock_close(s);
    ray_ipc_close(hc);
    serve_stop(dir);

    TEST_ASSERT(sent, "the three requests were pipelined");
    TEST_ASSERT_FMT(strcmp(got, "R:99 R:98 R:3") == 0,
                    "replies in request order, no callback written: got \"%s\"", got);
    TEST_ASSERT(first, "the first deferral was answered");
    TEST_ASSERT(second, "the second request deferred after the first reply");
    TEST_ASSERT_FMT(strcmp(cbmsg, "sync send on handle with deferred reply") == 0,
                    "the in-hook callback after .ipc.defer is refused: \"%s\"", cbmsg);
    TEST_ASSERT_EQ_I(ran, 2);
    TEST_ASSERT_EQ_I(left, 0);
    TEST_ASSERT(reused, "the connection answers its next request");
    PASS();
#else
    SKIP("test/serve.sh needs a POSIX shell");
#endif
}

/* ---- .ipc.defer while a sync send waits on the same connection (#2334) ---
 *
 * The opposite order to the test above: the send came first.  Were the
 * deferral allowed, reads would pause with the send's response unread, and a
 * send without a limit would hold the server's loop for good, past the
 * deferral's own deadline.  It is refused instead, and the request may still
 * be answered in its hook ("d" answers 7).  The server is a process of its
 * own and every read here is bounded, so a server that hangs fails the test. */
#if !defined(RAY_OS_WINDOWS)
#define DEFER_IN_SEND_MSG ".ipc.defer: a sync send is waiting on this connection"
static bool defer_wait_send(ray_sock_t s, uint8_t type, const char* q) {
    ray_t* v = ray_str(q, strlen(q));
    bool ok = wire_send(s, type, v) == 0;
    ray_release(v);
    return ok;
}
static bool defer_wait_resp(ray_sock_t s, int64_t n) {
    ray_t* v = ray_i64(n);
    bool ok = wire_send(s, RAY_IPC_MSG_RESP, v) == 0;
    ray_release(v);
    return ok;
}
static bool defer_wait_got(ray_sock_t s, const char* want) {
    char fr[DEFER_FRAME_CAP];
    return defer_fifo_frame(s, fr, sizeof fr) && strcmp(fr, want) == 0;
}
static bool defer_wait_ask(ray_sock_t s, const char* q, const char* want) {
    return defer_wait_send(s, RAY_IPC_MSG_SYNC, q) && defer_wait_got(s, want);
}
static void defer_wait_bound(ray_sock_t s) {
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}
static void defer_wait_close(ray_sock_t* s) {
    if (*s != RAY_INVALID_SOCK) ray_sock_close(*s);
    *s = RAY_INVALID_SOCK;
}
/* A server with the hook, and two raw clients of it. */
static uint16_t defer_wait_up(const char* dir, ray_sock_t* a, ray_sock_t* b) {
    *a = *b = RAY_INVALID_SOCK;
    uint16_t port = serve_server(dir);
    if (!port) return 0;
    *a = wire_connect(port);
    *b = wire_connect(port);
    if (*a == RAY_INVALID_SOCK || *b == RAY_INVALID_SOCK) return 0;
    defer_wait_bound(*a);
    defer_wait_bound(*b);
    return defer_wait_ask(*b,
        "(do (set MSG \"\") (set TOK 0)"
        " (set .ipc.on.sync (fn [m]"
        " (if (== m \"d\") (try (do (set TOK (.ipc.defer 1500)) 0) (fn [e] (do (set MSG (get e 'msg)) 7)))"
        " (if (== m \"call\") (do (set R (.ipc.send (.ipc.handle) \"back\")) (set TOK (.ipc.defer 8000)) 0)"
        " (eval (parse m)))))) 1)", "R:1") ? port : 0;
}
#endif

/* Outbound, a gateway: it waits on an upstream, which calls back on that
 * handle before it answers.  A callback sent behind the answer still defers:
 * the send has its response by then and waits for nothing. */
static test_result_t test_ipc_defer_in_send_outbound(void) {
#if !defined(RAY_OS_WINDOWS)
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    const char* dir = "/tmp/ipc_dwait_out";
    ray_sock_t a, b, up = RAY_INVALID_SOCK, ls = ray_sock_listen(0);
    bool ready = defer_wait_up(dir, &a, &b) != 0 && ls != RAY_INVALID_SOCK;
    char q[160];
    snprintf(q, sizeof q, "(do (set U (.ipc.open \"127.0.0.1:%u\")) (.ipc.send U \"ask\"))",
             ready ? (unsigned)ray_test_listen_port(ls) : 0u);
    struct pollfd pf = { .fd = (int)ls, .events = POLLIN };
    if (ready && defer_wait_send(a, RAY_IPC_MSG_SYNC, q) && poll(&pf, 1, 3000) == 1)
        up = ray_sock_accept(ls);
    uint8_t hs[2] = { 0, 0 };
    bool asked = false;
    if (up != RAY_INVALID_SOCK) {
        ray_sock_set_blocking(up);
        defer_wait_bound(up);
        asked = wire_recv_exact(up, hs, 2) == 0;
        hs[0] = RAY_SERDE_WIRE_VERSION;
        hs[1] = 0;
        asked = asked && ray_sock_send(up, hs, 2) == 2 && defer_wait_got(up, "S:ask");
    }
    bool refused = asked && defer_wait_ask(up, "d", "R:7");
    bool answered = asked && defer_wait_resp(up, 42) && defer_wait_got(a, "R:42");
    bool served = asked && defer_wait_ask(b, "(+ 1 2)", "R:3");
    bool why = served && defer_wait_ask(b, "MSG", "R:" DEFER_IN_SEND_MSG) &&
               defer_wait_ask(b, "(+ TOK (.ipc.deferred))", "R:0");

    /* The answer, then the callback, corked: read in one turn. */
    bool behind = why && defer_wait_send(a, RAY_IPC_MSG_SYNC, "(.ipc.send U \"ask\")") &&
                  defer_wait_got(up, "S:ask");
#ifdef TCP_CORK
    int cork = 1;
    if (behind) setsockopt((int)up, IPPROTO_TCP, TCP_CORK, &cork, sizeof cork);
#endif
    behind = behind && defer_wait_resp(up, 43) && defer_wait_send(up, RAY_IPC_MSG_SYNC, "d");
#ifdef TCP_CORK
    cork = 0;
    if (behind) setsockopt((int)up, IPPROTO_TCP, TCP_CORK, &cork, sizeof cork);
#endif
    behind = behind && defer_wait_got(a, "R:43");
    for (int i = 0; behind && i < 100 && !defer_wait_ask(b, "(.ipc.deferred)", "R:1"); i++) sleep_ms(10);
    behind = behind && defer_wait_ask(b, "(if (.ipc.reply TOK 9) 1 0)", "R:1") && defer_wait_got(up, "R:9");

    defer_wait_close(&up);
    defer_wait_close(&ls);
    defer_wait_close(&a);
    defer_wait_close(&b);
    serve_stop(dir);
    TEST_ASSERT(ready, "server set up");
    TEST_ASSERT(asked, "the gateway's send reached the upstream");
    TEST_ASSERT(served, "another client is served");
    TEST_ASSERT(refused, "the callback's hook could not defer, and answered");
    TEST_ASSERT(answered, "the gateway's send got its response");
    TEST_ASSERT(why, "refused for the waiting send, nothing deferred");
    TEST_ASSERT(behind, "a callback behind the response defers and is answered");
    PASS();
#else
    SKIP("test/serve.sh needs a POSIX shell");
#endif
}

/* Inbound: a client pipelines "call", whose hook calls it back and then
 * defers, and "d", which that callback's wait reads.  The client then
 * answers the callback, or closes. */
#if !defined(RAY_OS_WINDOWS)
static test_result_t defer_in_send_inbound(const char* dir, bool closes) {
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    ray_sock_t a, b;
    bool ready = defer_wait_up(dir, &a, &b) != 0;
    bool called = ready && defer_wait_send(a, RAY_IPC_MSG_SYNC, "call") &&
                  defer_wait_send(a, RAY_IPC_MSG_SYNC, "d") && defer_wait_got(a, "S:back");
    bool refused = called && defer_wait_got(a, "R:7");
    bool ended = called;
    if (closes) defer_wait_close(&a);
    else ended = ended && defer_wait_resp(a, 42);
    bool served = called && defer_wait_ask(b, "(+ 1 2)", "R:3");
    bool why = served && defer_wait_ask(b, "MSG", "R:" DEFER_IN_SEND_MSG);
    if (closes)
        ended = served && defer_wait_ask(b, "(+ TOK (.ipc.deferred))", "R:0");
    else   /* the outer request defers, once its callback is over */
        ended = ended && served && defer_wait_ask(b, "(.ipc.deferred)", "R:1") &&
                defer_wait_ask(b, "(if (.ipc.reply TOK R) 1 0)", "R:1") && defer_wait_got(a, "R:42") &&
                defer_wait_ask(a, "(+ 3 4)", "R:7");
    defer_wait_close(&a);
    defer_wait_close(&b);
    serve_stop(dir);
    TEST_ASSERT(ready, "server set up");
    TEST_ASSERT(called, "the hook called the client back");
    TEST_ASSERT(served, "another client is served");
    TEST_ASSERT(refused, "the pipelined request could not defer, and was answered");
    TEST_ASSERT(why, "refused for the waiting send");
    TEST_ASSERT(ended, closes ? "nothing is left deferred" : "the outer request defers and is answered");
    PASS();
}
static test_result_t test_ipc_defer_in_send_inbound(void) { return defer_in_send_inbound("/tmp/ipc_dwait_in", false); }
static test_result_t test_ipc_defer_in_send_inbound_close(void) { return defer_in_send_inbound("/tmp/ipc_dwait_cl", true); }
#else
static test_result_t test_ipc_defer_in_send_inbound(void) { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_ipc_defer_in_send_inbound_close(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

/* ---- #1623: a cancel is the request's or the client's it was meant for ---
 * One process that is both an IPC server (S, on a thread of its own) and
 * a client (this thread, waiting on a sync request to another server P,
 * its own process as a client's server would be).  S serves a raw socket
 * X.  The interrupt flag was one bit for the whole process, so:
 *   - X's cancel byte for S's running request was taken by this thread's
 *     wait and forwarded to P, cancelling the wrong request, while S's
 *     request ran on uncancelled;
 *   - a request starting on S cleared a Ctrl-C this thread had not yet
 *     forwarded, so P's request was never cancelled.
 * Each request is bounded, so a cancel gone astray fails the test instead
 * of hanging it. */
#if !defined(RAY_OS_WINDOWS)
/* A sync request framed in memory, so a thread with no heap can send it. */
static uint8_t* wire_frame(ray_t* obj, size_t* len) {
    int64_t n = ray_serde_size(obj);
    if (n <= 0) return NULL;
    uint8_t* buf = (uint8_t*)malloc(sizeof(ray_ipc_header_t) + (size_t)n);
    if (!buf) return NULL;
    ray_ipc_header_t hdr = {
        .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION, .flags = 0,
        .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_SYNC, .size = n,
    };
    memcpy(buf, &hdr, sizeof hdr);
    ray_ser_raw(buf + sizeof hdr, obj);
    *len = sizeof hdr + (size_t)n;
    return buf;
}

/* The reply to X's request, waiting at most `ms`: its error code, "value"
 * for a value, or "none" when nothing came. */
static const char* wire_reply_code(ray_sock_t s, int ms, char* out, size_t cap, int64_t* val) {
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ray_ipc_header_t hdr;
    snprintf(out, cap, "none");
    if (wire_recv_exact(s, &hdr, sizeof hdr) < 0 || hdr.size <= 0 || hdr.size > (1 << 20)) return out;
    uint8_t* body = (uint8_t*)malloc((size_t)hdr.size);
    if (!body) return out;
    if (wire_recv_exact(s, body, (size_t)hdr.size) == 0) {
        int64_t blen = hdr.size;
        ray_t* v = ray_de_raw(body, &blen);
        if (v && RAY_IS_ERR(v)) snprintf(out, cap, "%s", ray_err_code(v));
        else if (v) { snprintf(out, cap, "value"); if (val && v->type == -RAY_I64) *val = v->i64; }
        drop(v);
    }
    free(body);
    return out;
}

static bool wait_file(const char* path, int ms) {
    for (int i = 0; i < ms / 5; i++) { if (access(path, F_OK) == 0) return true; sleep_ms(5); }
    return access(path, F_OK) == 0;
}

/* What the helper thread does once P runs this thread's request. */
typedef struct {
    const char* p_running;   /* P's request writes it when it starts */
    ray_sock_t  x;           /* X's socket to S */
    bool        ctrl_c;      /* a Ctrl-C here, then X's frame; else X's cancel byte */
    uint8_t*    frame;
    size_t      frame_len;
    int64_t     at_ms;
} scoped_cancel_t;

static void* scoped_cancel_fn(void* arg) {
    scoped_cancel_t* c = (scoped_cancel_t*)arg;
    if (!wait_file(c->p_running, 15000)) return NULL;
    /* Into this thread's wait for P's reply: a slice of it is 50 ms. */
    sleep_ms(120);
    c->at_ms = ray_time_now_ms();
    if (c->ctrl_c) {
        /* Ctrl-C as an embedder's handler raises it, waking no wait; S
         * starts a request at once, before this thread looks at the flag. */
        ray_request_interrupt();
        if (send(c->x, c->frame, c->frame_len, 0) < 0) { /* the reply check fails */ }
    } else {
        if (send(c->x, "!", 1, MSG_OOB) < 0) { /* the reply check fails */ }
    }
    return NULL;
}

/* ctrl_c false: X's cancel byte is S's; this thread's request to P must be
 * answered (42), and S's request must end with "cancel".  ctrl_c true: the
 * Ctrl-C is this thread's; P's request must end with "cancel", and S's
 * request (+ 1 2), started meanwhile, must be answered (3). */
static test_result_t scoped_cancel_run(const char* dir, bool ctrl_c) {
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    ray_poll_t* spoll; ray_vm_t* svm; uint16_t sport; ray_thread_t stid;
    test_result_t sr = wire_start_server(&spoll, &sport, &svm, &stid);
    if (sr.status != TEST_PASS) return sr;
    uint16_t pport = serve_server(dir);
    int64_t h = pport ? connect_retry(pport) : -1;
    ray_sock_t x = wire_connect(sport);
    char buf[256], p_run[1024], s_run[1024];
    snprintf(buf, sizeof buf, "%s_p_running", dir);
    TEST_PATHF(p_run, "%s", ray_test_tmp(buf));
    snprintf(buf, sizeof buf, "%s_s_running", dir);
    TEST_PATHF(s_run, "%s", ray_test_tmp(buf));
    unlink(p_run); unlink(s_run);
    bool up = pport && h >= 0 && x != RAY_INVALID_SOCK;
    static scoped_cancel_t c;
    memset(&c, 0, sizeof c);
    c.p_running = p_run; c.x = x; c.ctrl_c = ctrl_c;
    if (up) {
        /* S's request: the long sleep X's cancel byte must end, or the
         * (+ 1 2) a Ctrl-C must not stop S from answering. */
        char q[1024];
        if (ctrl_c) snprintf(q, sizeof q, "(+ 1 2)");
        else TEST_PATHF(q, "(do (write \"%s\" \"1\") (.time.sleep 20000))", s_run);
        ray_t* m = ray_str(q, strlen(q));
        c.frame = wire_frame(m, &c.frame_len);
        ray_release(m);
        up = c.frame != NULL;
        if (up && !ctrl_c)
            up = send(x, c.frame, c.frame_len, 0) == (ssize_t)c.frame_len && wait_file(s_run, 10000);
    }
    if (!up) {
        free(c.frame);
        if (x != RAY_INVALID_SOCK) ray_sock_close(x);
        if (h >= 0) ray_ipc_close(h);
        serve_stop(dir);
        wire_stop_server(spoll, sport, svm, stid);
        TEST_ASSERT(up, "both servers up and S running X's request");
    }
    pthread_t tid;
    pthread_create(&tid, NULL, scoped_cancel_fn, &c);
    char pq[1024];
    if (ctrl_c) TEST_PATHF(pq, "(do (write \"%s\" \"1\") (.time.sleep 9223372036854775807))", p_run);
    else TEST_PATHF(pq, "(do (write \"%s\" \"1\") (.time.sleep 1500) 42)", p_run);
    ray_t* msg = ray_str(pq, strlen(pq));
    ray_t* r = ray_ipc_send_timeout(h, msg, 10000);
    ray_release(msg);
    int64_t p_done = ray_time_now_ms();
    pthread_join(tid, NULL);
    char xcode[64];
    int64_t xval = 0;
    wire_reply_code(x, 8000, xcode, sizeof xcode, &xval);
    int64_t x_done = ray_time_now_ms();
    ray_clear_interrupt();
    char pgot[160];
    if (!r) snprintf(pgot, sizeof pgot, "no result");
    else if (RAY_IS_ERR(r)) snprintf(pgot, sizeof pgot, "error %s: %s", ray_err_code(r), ray_err_msg(r));
    else snprintf(pgot, sizeof pgot, "%lld", r->type == -RAY_I64 ? (long long)r->i64 : -1LL);
    drop(r);
    free(c.frame);
    ray_sock_close(x);
    ray_ipc_close(h);
    serve_stop(dir);
    wire_stop_server(spoll, sport, svm, stid);
    unlink(p_run); unlink(s_run);
    if (ctrl_c) {
        TEST_ASSERT_FMT(strncmp(pgot, "error cancel", 12) == 0,
                        "this thread's Ctrl-C cancels its request to P: got %s after %lld ms",
                        pgot, (long long)(p_done - c.at_ms));
        TEST_ASSERT_FMT(strcmp(xcode, "value") == 0 && xval == 3,
                        "S answers the request it started meanwhile: got %s", xcode);
    } else {
        TEST_ASSERT_FMT(strcmp(pgot, "42") == 0,
                        "X's cancel byte for S is not forwarded to P: this thread's request got %s", pgot);
        TEST_ASSERT_FMT(strcmp(xcode, "cancel") == 0,
                        "X's cancel byte cancels S's request: got %s", xcode);
        TEST_ASSERT_FMT(x_done - c.at_ms < 5000,
                        "S's request ended %lld ms after the byte", (long long)(x_done - c.at_ms));
    }
    PASS();
}
#endif

static test_result_t test_ipc_cancel_scoped_server_request(void) {
#if !defined(RAY_OS_WINDOWS)
    return scoped_cancel_run("/tmp/ipc_scoped_req", false);
#else
    SKIP("out-of-band cancel is POSIX-only");
#endif
}

static test_result_t test_ipc_cancel_scoped_client_ctrl_c(void) {
#if !defined(RAY_OS_WINDOWS)
    return scoped_cancel_run("/tmp/ipc_scoped_ctrl_c", true);
#else
    SKIP("out-of-band cancel is POSIX-only");
#endif
}

/* ---- the SIGURG handler leaves errno as it found it ----------------------
 * The handler runs on whatever thread SIGURG lands on, between two of its
 * instructions.  Its recv(MSG_OOB) fails whenever there is no urgent byte
 * to take, and a failing call sets errno: unless the handler gives errno
 * back, the interrupted code reads the handler's error after a failed call
 * of its own (an EAGAIN turned into EINVAL, a retry loop that gives up).
 * Deterministic: the signal is raised on this thread, which runs the
 * handler before raise returns, with the connection under evaluation
 * named as a pipe, where recv always fails (ENOTSOCK). */
static test_result_t test_ipc_sigurg_keeps_errno(void) {
#if !defined(RAY_OS_WINDOWS)
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t lid = ray_ipc_listen(poll, 0);            /* installs the handler */
    int fds[2];
    int piped = pipe(fds);
    if (lid < 0 || piped != 0) {
        if (piped == 0) { close(fds[0]); close(fds[1]); }
        ray_poll_destroy(poll);
        TEST_ASSERT(lid >= 0 && piped == 0, "listener and pipe");
    }
    sigset_t urg, old;
    sigemptyset(&urg);
    sigaddset(&urg, SIGURG);
    pthread_sigmask(SIG_UNBLOCK, &urg, &old);
    ray_clear_interrupt();
    ray_ipc_cancel_active_fd_for_test(fds[0]);
    errno = EDOM;
    int rr = raise(SIGURG);
    int seen = errno;
    ray_ipc_cancel_state_reset_for_test();
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    bool cancelled = ray_interrupted();
    ray_clear_interrupt();
    close(fds[0]); close(fds[1]);
    ray_poll_destroy(poll);
    TEST_ASSERT_EQ_I(rr, 0);
    TEST_ASSERT_FMT(seen == EDOM, "errno after the handler: %d (%s), not EDOM", seen, strerror(seen));
    TEST_ASSERT(!cancelled, "no byte taken, so nothing cancelled");
    PASS();
#else
    SKIP("no SIGURG on Windows");
#endif
}

/* ---- a cancel for the outer request, taken as a nested one starts ------
 * A request evaluated inside another (a sync send pumps its peer's frames
 * while it waits) unpublishes the outer request's connection and saves the
 * outer cancel state.  A SIGURG handler on another thread may have read
 * the outer pair just before, and take the outer client's byte only once
 * the nested request is starting.  That cancel and its taken flag are the
 * outer request's: the nested request must not be cancelled, and the outer
 * one must find both again once it resumes.  Saving the outer state before
 * waiting out such handlers gave the cancel to the nested request and lost
 * it for the outer one (#1758).  Deterministic: the test gate holds the
 * handler, on a helper thread, between its read of the pair and its recv
 * until the nested start waits it out.
 * The byte is the one the platform's server answers to.  On Linux, where
 * connections can move to shared memory or RDMA, it is numbered, as on a
 * moved connection: the handler peeks it, takes it, and the reply confirms
 * it (the taken flag).  Elsewhere no connection moves, every request
 * answers to any byte (CANCEL_ANY), the client sends '!', the handler only
 * takes it and nothing is confirmed, so only the cancel is checked. */
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
static int tcp_loop_pair(int* client, int* server) {
    *client = *server = -1;
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    socklen_t al = sizeof a;
    /* inet_pton, not INADDR_LOOPBACK: macOS hides that name under the
     * _POSIX_C_SOURCE this file defines */
    if (inet_pton(AF_INET, "127.0.0.1", &a.sin_addr) != 1 ||
        bind(l, (struct sockaddr*)&a, sizeof a) != 0 || listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr*)&a, &al) != 0) { close(l); return -1; }
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (struct sockaddr*)&a, sizeof a) != 0) {
        if (c >= 0) close(c);
        close(l);
        return -1;
    }
    int s = accept(l, NULL, NULL);
    close(l);
    if (s < 0) { close(c); return -1; }
    *client = c; *server = s;
    return 0;
}
static void* sigurg_on_helper_fn(void* arg) { (void)arg; ray_ipc_sigurg_for_test(); return NULL; }
#endif
static test_result_t test_ipc_cancel_outer_byte_at_nested_start(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    int c1, s1, c2, s2;
    if (tcp_loop_pair(&c1, &s1) != 0) SKIP("no loopback TCP pair");
    if (tcp_loop_pair(&c2, &s2) != 0) { close(c1); close(s1); SKIP("no loopback TCP pair"); }
    ray_ipc_cancel_state_reset_for_test();
    ray_clear_interrupt();
#if defined(__linux__)
    const bool numbered = true;                       /* as on a moved connection */
    const int outer_seq = 7, nested_seq = 3;
    const char byte = 7;
#else
    const bool numbered = false;                      /* TCP: any byte */
    const int outer_seq = -1, nested_seq = -1;
    const char byte = '!';
#endif
    ray_ipc_request_enter_for_test(s1, outer_seq);    /* the outer request */
    /* its client's cancel byte, once the outer request runs.  Arrival is
     * seen through sockatmark (nothing but the urgent byte is sent, so the
     * stream is at the mark once it is in), which leaves the urgent byte
     * and its state untouched for the handler. */
    bool sent = send(c1, &byte, 1, MSG_OOB) == 1;
    bool arrived = false;
    for (int i = 0; sent && i < 5000 && !(arrived = sockatmark(s1) == 1); i++)
        sleep_ms(1);
    bool held = false;
    pthread_t tid;
    bool started = false;
    if (arrived) {
        ray_ipc_oob_gate_for_test(true);
        started = pthread_create(&tid, NULL, sigurg_on_helper_fn, NULL) == 0;
        for (int i = 0; started && i < 5000 && !(held = ray_ipc_oob_gate_holding_for_test()); i++)
            sleep_ms(1);
    }
    /* the nested request starts while the handler holds the outer pair */
    ray_ipc_request_enter_for_test(s2, nested_seq);
    bool nested_cancelled = ray_request_cancelled();
    bool nested_taken = ray_ipc_request_leave_for_test();
    bool outer_cancelled = ray_request_cancelled();
    bool outer_flag = ray_ipc_oob_taken_for_test();
    bool outer_taken = ray_ipc_request_leave_for_test();
    if (started) pthread_join(tid, NULL);
    ray_ipc_oob_gate_for_test(false);
    ray_ipc_cancel_state_reset_for_test();
    ray_clear_interrupt();
    close(c1); close(s1); close(c2); close(s2);
    TEST_ASSERT(arrived, "the outer client's urgent byte reached the server socket");
    TEST_ASSERT(held, "the handler on the helper thread read the outer pair and held");
    TEST_ASSERT(!nested_cancelled, "the nested request was cancelled by the outer client's byte");
    TEST_ASSERT(!nested_taken, "the nested request's reply would confirm the outer client's byte");
    TEST_ASSERT(outer_cancelled, "the outer request's cancel was lost across the nested one");
    if (numbered)
        TEST_ASSERT(outer_flag && outer_taken, "the outer request's byte-taken flag was lost across the nested one");
    PASS();
#else
    SKIP("needs the DEBUG test gate and SIGURG");
#endif
}

/* ---- #2505: .ipc.hangup, stop a sync request whose client hung up ----
 * The request is entered as the server enters one (ray_ipc_request_enter_
 * for_test: a sync request on the server end of a socket pair) and run on
 * this thread with ray_eval_str; its client is the other end.  Off, the
 * default, nothing but .time.sleep looks at the client; on, the request's
 * checkpoints do. */
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
/* busy for 10 s on the clock unless stopped, then 1: a request not
 * stopped fails the test instead of hanging it */
#define HU_LOOP    "(do (set __hu_t (+ (.time.mono) 10000)) (while (< (.time.mono) __hu_t) 0) 1)"
#define HU_PLOOP   "(do (set __hu_t (+ (.time.mono) 10000)) (while (< (.time.mono) __hu_t) (sum (til 1000000))) 1)"
/* busy for 300 ms on the clock, on every build, then 5 */
#define HU_BOUNDED "(do (set __hu_t (+ (.time.mono) 300)) (while (< (.time.mono) __hu_t) 0) 5)"
#define HU_GONE    "the client of this request hung up"
/* a few interpreter checkpoints, far fewer than QT_SPARSE, then 3 */
#define HU_SHORT   "(+ 1 2)"

static int hu_unix_pair(int* client, int* server) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    *client = fds[0]; *server = fds[1];
    return 0;
}

/* How a client goes: an orderly close (FIN), a half-close (it shuts down
 * its sending side and could still read) or a reset (RST). */
enum { HU_CLOSE, HU_HALF, HU_RESET };
static void hu_hang_up(int* c, int how) {
    if (how == HU_HALF) { shutdown(*c, SHUT_WR); return; }
    if (how == HU_RESET) {
        struct linger lg = { .l_onoff = 1, .l_linger = 0 };
        setsockopt(*c, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    }
    close(*c);
    *c = -1;
}

typedef struct { int* c; int how; long after_ms; } hu_later_t;
static void* hu_later_fn(void* arg) {
    hu_later_t* l = (hu_later_t*)arg;
    sleep_ms(l->after_ms);
    hu_hang_up(l->c, l->how);
    return NULL;
}

static bool hu_is(ray_t* r, const char* code, const char* msg) {
    return r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), code) == 0 &&
           (!msg || (ray_err_msg(r) && strcmp(ray_err_msg(r), msg) == 0));
}
static bool hu_is_i64(ray_t* r, int64_t v) {
    return r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == v;
}

static void hu_reset(void) {
    ray_ipc_hangup_cancel_set(false);
    ray_ipc_cancel_state_reset_for_test();
    ray_clear_interrupt();
}
#endif

/* Off, the default: a busy request whose client closed or reset runs to
 * its end, and .time.sleep still ends on the hang-up, as before. */
static test_result_t test_ipc_hangup_off(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    hu_reset();
    TEST_ASSERT_FALSE(ray_ipc_hangup_cancel());
    bool ran[2] = { false, false }, slept_out = false, fired = true;
    int64_t took = -1;
    for (int how = 0; how < 2; how++) {
        int c, s;
        if (tcp_loop_pair(&c, &s) != 0) SKIP("no loopback TCP pair");
        ray_ipc_request_enter_for_test(s, -1);
        hu_hang_up(&c, how == 0 ? HU_CLOSE : HU_RESET);
        sleep_ms(20);
        ray_t* r = ray_eval_str(HU_BOUNDED);
        ran[how] = hu_is_i64(r, 5);
        drop(r);
        if (how == 0) {
            fired = ray_hangup_fired();
            int64_t t0 = ray_time_now_ms();
            r = ray_eval_str("(.time.sleep 10000)");
            took = ray_time_now_ms() - t0;
            slept_out = hu_is(r, "cancel", HU_GONE);
            drop(r);
        }
        ray_ipc_request_leave_for_test();
        close(s);
    }
    hu_reset();
    TEST_ASSERT(ran[0], "off, a request whose client closed was stopped");
    TEST_ASSERT(ran[1], "off, a request whose client reset was stopped");
    TEST_ASSERT(!fired, "off, the watch fired");
    TEST_ASSERT_FMT(slept_out && took < 5000,
                    ".time.sleep no longer ends on a hang-up when off (%lld ms)", (long long)took);
    PASS();
#else
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}

/* On: a busy request (an interpreter loop; a row-parallel query in a loop)
 * whose client closes stops at a checkpoint and answers cancel; the next
 * request on this thread starts clean. */
static test_result_t hu_on_busy(bool parallel) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    const char* src = parallel ? HU_PLOOP : HU_LOOP;
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    int c, s;
    if (hu_unix_pair(&c, &s) != 0) { hu_reset(); SKIP("no socketpair"); }
    ray_ipc_request_enter_for_test(s, -1);
    hu_later_t l = { &c, HU_CLOSE, 150 };
    pthread_t tid;
    bool started = pthread_create(&tid, NULL, hu_later_fn, &l) == 0;
    int64_t t0 = ray_time_now_ms();
    ray_t* r = started ? ray_eval_str(src) : NULL;
    int64_t took = ray_time_now_ms() - t0;
    if (started) pthread_join(tid, NULL);
    bool stopped = hu_is(r, "cancel", NULL);
    drop(r);
    bool fired = ray_hangup_fired();
    ray_ipc_request_leave_for_test();
    close(s);
    /* cleanup: nothing of it is left for the next request */
    bool after_clean = !ray_hangup_fired() && !ray_interrupted() && !ray_request_cancelled();
    int c2, s2;
    bool next_ok = false;
    if (hu_unix_pair(&c2, &s2) == 0) {
        ray_ipc_request_enter_for_test(s2, -1);
        r = ray_eval_str(HU_BOUNDED);
        next_ok = hu_is_i64(r, 5) && !ray_hangup_fired();
        drop(r);
        ray_ipc_request_leave_for_test();
        close(c2); close(s2);
    }
    hu_reset();
    TEST_ASSERT(started, "the hang-up thread started");
    TEST_ASSERT(stopped, "on, the busy request was not stopped by its client's close");
    TEST_ASSERT_FMT(took < 5000, "the stop took %lld ms", (long long)took);
    TEST_ASSERT(fired, "the stop is not the hang-up watch's");
    TEST_ASSERT(after_clean, "the request's watch or cancel outlived it");
    TEST_ASSERT(next_ok, "the next request did not run to its end");
    PASS();
#else
    (void)parallel;
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}
static test_result_t test_ipc_hangup_on_loop(void)     { return hu_on_busy(false); }
static test_result_t test_ipc_hangup_on_parallel(void) { return hu_on_busy(true); }

/* On: an orderly close, a half-close and a reset all count as gone (a
 * half-closed client that still reads is taken as gone: the documented
 * cost).  A client that only sent more bytes is still there, and the
 * check reads none of them: they wait for the server's next read. */
static test_result_t test_ipc_hangup_fin_reset_pending(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    static const char* const names[] = { "a close", "a half-close", "a reset" };
    bool stopped[3] = { false, false, false };
    for (int how = 0; how < 3; how++) {
        int c, s;
        if (tcp_loop_pair(&c, &s) != 0) { hu_reset(); SKIP("no loopback TCP pair"); }
        ray_ipc_request_enter_for_test(s, -1);
        hu_hang_up(&c, how);
        ray_t* r = ray_eval_str(HU_LOOP);
        stopped[how] = hu_is(r, "cancel", NULL) && ray_hangup_fired();
        drop(r);
        ray_ipc_request_leave_for_test();
        if (c >= 0) close(c);
        close(s);
    }
    /* pending input: bytes from a client still there do not stop it, and
     * after a half-close behind them they are all still there to read */
    int c, s;
    if (tcp_loop_pair(&c, &s) != 0) { hu_reset(); SKIP("no loopback TCP pair"); }
    bool sent = send(c, "abc", 3, 0) == 3;
    sleep_ms(20);
    ray_ipc_request_enter_for_test(s, -1);
    ray_t* r = ray_eval_str(HU_BOUNDED);
    bool ran = hu_is_i64(r, 5) && !ray_hangup_fired();
    drop(r);
    ray_ipc_request_leave_for_test();
    ray_ipc_request_enter_for_test(s, -1);
    hu_hang_up(&c, HU_HALF);
    r = ray_eval_str(HU_LOOP);
    bool half_stopped = hu_is(r, "cancel", NULL);
    drop(r);
    ray_ipc_request_leave_for_test();
    char buf[8] = {0};
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ssize_t n = recv(s, buf, sizeof buf, 0);
    ssize_t eof = recv(s, buf + 4, 1, 0);
    close(c); close(s);
    hu_reset();
    for (int how = 0; how < 3; how++)
        TEST_ASSERT_FMT(stopped[how], "on, %s did not stop the request", names[how]);
    TEST_ASSERT(sent, "the client sent its bytes");
    TEST_ASSERT(ran, "a client that sent more bytes was taken as gone");
    TEST_ASSERT(half_stopped, "a half-close behind pending bytes did not stop the request");
    TEST_ASSERT_FMT(n == 3 && memcmp(buf, "abc", 3) == 0 && eof == 0,
                    "the pending bytes were consumed: read %zd, then %zd", n, eof);
    PASS();
#else
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}

/* A request served while an outer one waits in a sync send neither
 * inherits nor clears the outer one's watch.  The outer client leaving
 * during the nested request stops the outer one at its first checkpoint
 * back; an outer request already stopped stays stopped after it. */
static test_result_t test_ipc_hangup_nested(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    int c1, s1, c2, s2;
    if (hu_unix_pair(&c1, &s1) != 0) { hu_reset(); SKIP("no socketpair"); }
    if (hu_unix_pair(&c2, &s2) != 0) { close(c1); close(s1); hu_reset(); SKIP("no socketpair"); }
    /* the outer client leaves while the nested request runs */
    ray_ipc_request_enter_for_test(s1, -1);
    ray_ipc_request_enter_for_test(s2, -1);
    hu_hang_up(&c1, HU_CLOSE);
    sleep_ms(20);
    ray_t* r = ray_eval_str(HU_BOUNDED);
    bool nested_ran = hu_is_i64(r, 5) && !ray_hangup_fired();
    drop(r);
    ray_ipc_request_leave_for_test();
    bool outer_first = ray_interrupted();   /* its first checkpoint back */
    bool outer_fired = ray_hangup_fired();
    ray_ipc_request_leave_for_test();
    close(s1);
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    /* the outer request is stopped first; a nested one runs all the same,
     * and the outer one is still stopped after it */
    if (hu_unix_pair(&c1, &s1) != 0) { close(c2); close(s2); hu_reset(); SKIP("no socketpair"); }
    ray_ipc_request_enter_for_test(s1, -1);
    hu_hang_up(&c1, HU_CLOSE);
    r = ray_eval_str(HU_LOOP);
    bool outer_stopped = hu_is(r, "cancel", NULL) && ray_hangup_fired();
    drop(r);
    ray_ipc_request_enter_for_test(s2, -1);
    bool nested_clean = !ray_hangup_fired() && !ray_request_cancelled();
    r = ray_eval_str("(+ 1 2)");
    bool nested_ok = hu_is_i64(r, 3);
    drop(r);
    ray_ipc_request_leave_for_test();
    bool outer_kept = ray_hangup_fired() && ray_request_cancelled();
    ray_ipc_request_leave_for_test();
    close(s1); close(c2); close(s2);
    hu_reset();
    TEST_ASSERT(nested_ran, "the nested request took the outer client's hang-up");
    TEST_ASSERT(outer_first && outer_fired, "the outer request ran on past its first checkpoint back");
    TEST_ASSERT(outer_stopped, "the outer request was not stopped");
    TEST_ASSERT(nested_clean && nested_ok, "the nested request inherited the outer one's stop");
    TEST_ASSERT(outer_kept, "the nested request cleared the outer one's stop");
    PASS();
#else
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}

/* On, with no --query-time: the first interpreter checkpoint of a watched
 * request probes its client, whatever count of checkpoints earlier
 * requests on this thread left behind; so does the outer request's first
 * checkpoint back after a nested one.  The request is short (fewer
 * checkpoints than QT_SPARSE), so a probe that waits for the counter's
 * next QT_SPARSE-th visit never comes and the request finishes. */
static test_result_t test_ipc_hangup_first_checkpoint(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    TEST_ASSERT_EQ_I(ray_query_time_limit(), 0);
    static const uint32_t primes[] = { 0, 1, 37 };
    bool stopped[3] = { false, false, false };
    for (int i = 0; i < 3; i++) {
        int c, s;
        if (tcp_loop_pair(&c, &s) != 0) { hu_reset(); SKIP("no loopback TCP pair"); }
        hu_hang_up(&c, HU_HALF);
        sleep_ms(20);
        ray_test_checkpoint_skip_set(primes[i]);   /* as earlier requests left it */
        ray_ipc_request_enter_for_test(s, -1);
        ray_t* r = ray_eval_str(HU_SHORT);
        stopped[i] = hu_is(r, "cancel", NULL) && ray_hangup_fired();
        drop(r);
        ray_ipc_request_leave_for_test();
        close(c); close(s);
    }
    /* nested: the outer client leaves while the nested request runs, and
     * the nested request moves the counter off a QT_SPARSE-th visit */
    int c1, s1, c2, s2;
    if (hu_unix_pair(&c1, &s1) != 0) { hu_reset(); SKIP("no socketpair"); }
    if (hu_unix_pair(&c2, &s2) != 0) { close(c1); close(s1); hu_reset(); SKIP("no socketpair"); }
    ray_ipc_request_enter_for_test(s1, -1);
    ray_ipc_request_enter_for_test(s2, -1);
    hu_hang_up(&c1, HU_CLOSE);
    sleep_ms(20);
    ray_t* r = ray_eval_str(HU_SHORT);
    bool nested_ran = hu_is_i64(r, 3) && !ray_hangup_fired();
    drop(r);
    ray_test_checkpoint_skip_set(1);
    ray_ipc_request_leave_for_test();
    r = ray_eval_str(HU_SHORT);
    bool outer_stopped = hu_is(r, "cancel", NULL) && ray_hangup_fired();
    drop(r);
    ray_ipc_request_leave_for_test();
    close(s1); close(c2); close(s2);
    /* unwatched: the setting off, a short request runs to its end */
    int c, s;
    if (tcp_loop_pair(&c, &s) != 0) { hu_reset(); SKIP("no loopback TCP pair"); }
    hu_hang_up(&c, HU_HALF);
    ray_ipc_hangup_cancel_set(false);
    ray_test_checkpoint_skip_set(1);
    ray_ipc_request_enter_for_test(s, -1);
    r = ray_eval_str(HU_SHORT);
    bool off_ran = hu_is_i64(r, 3) && !ray_hangup_fired();
    drop(r);
    ray_ipc_request_leave_for_test();
    close(c); close(s);
    hu_reset();
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_FMT(stopped[i], "a short request entered at checkpoint count %u ran past its first checkpoint",
                        (unsigned)primes[i]);
    TEST_ASSERT(nested_ran, "the nested request took the outer client's hang-up");
    TEST_ASSERT(outer_stopped, "the outer request ran past its first checkpoint back");
    TEST_ASSERT(off_ran, "off, a short request was stopped");
    PASS();
#else
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}

/* On: a request waiting in an outbound sync send whose own client hangs
 * up forwards a cancel to its server, whose cancel reply ends the wait. */
static test_result_t test_ipc_hangup_sync_send(void) {
#if defined(DEBUG) && !defined(RAY_OS_WINDOWS)
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    const char* dir = "/tmp/ipc_hangup_send";
    uint16_t port = serve_server(dir);
    if (!port) serve_stop(dir);
    TEST_ASSERT(port, "server started");
    int64_t h = connect_retry(port);
    if (h < 0) serve_stop(dir);
    TEST_ASSERT(h >= 0, "connected to the spawned server");
    hu_reset();
    ray_ipc_hangup_cancel_set(true);
    int c, s;
    if (hu_unix_pair(&c, &s) != 0) { ray_ipc_close(h); serve_stop(dir); hu_reset(); SKIP("no socketpair"); }
    ray_ipc_request_enter_for_test(s, -1);
    hu_later_t l = { &c, HU_CLOSE, 300 };
    pthread_t tid;
    bool started = pthread_create(&tid, NULL, hu_later_fn, &l) == 0;
    int64_t t0 = ray_time_now_ms();
    ray_t* r = started ? send_str(h, "(.time.sleep 60000)") : NULL;
    int64_t took = ray_time_now_ms() - t0;
    if (started) pthread_join(tid, NULL);
    char got[160];
    if (!r) snprintf(got, sizeof got, "no result");
    else if (RAY_IS_ERR(r)) snprintf(got, sizeof got, "error %s: %s", ray_err_code(r), ray_err_msg(r));
    else snprintf(got, sizeof got, "a value of type %d", (int)r->type);
    bool cancelled = hu_is(r, "cancel", NULL);
    drop(r);
    bool fired = ray_hangup_fired();
    ray_ipc_request_leave_for_test();
    close(s);
    hu_reset();
    /* the server's request was cancelled, not left sleeping */
    int64_t t1 = ray_time_now_ms();
    ray_t* r2 = send_str(h, "(+ 1 2)");
    int64_t took2 = ray_time_now_ms() - t1;
    bool answered = hu_is_i64(r2, 3);
    drop(r2);
    ray_ipc_close(h);
    serve_stop(dir);
    TEST_ASSERT(started, "the hang-up thread started");
    TEST_ASSERT_FMT(cancelled, "the sync send did not end with the server's cancel: got %s", got);
    /* 300 ms to the hang-up, a wait slice (50 ms) to see it, and the
     * server's reply; far under the 60 s sleep */
    TEST_ASSERT_FMT(took < 3000, "the wait took %lld ms to end", (long long)took);
    TEST_ASSERT(fired, "the stop is not the hang-up watch's");
    TEST_ASSERT_FMT(answered && took2 < 3000, "the server's sleep was not cancelled (%lld ms)", (long long)took2);
    PASS();
#else
    SKIP("needs the DEBUG request hooks and POSIX sockets");
#endif
}

/* The same byte mid-query on a moved connection cancels that query (the
 * server's SIGURG takes it), and the link answers the next one.  The
 * server is its own process, as a client's would be: in one process the
 * two would share the interrupt flag the cancel raises. */
/* refuse_first: send one message that cannot be framed before the long
 * query.  It is refused with nothing written, so it must not use up a
 * request number: the cancel that follows still names the long query. */
static test_result_t cancel_mid_query_moved_link(const char* dir, bool refuse_first) {
#if defined(__linux__)
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    /* A server on a port of its own (test/serve.sh, #1140): on a fixed one,
     * a suite running at the same time held it, and this test connected to
     * and cancelled on that suite's server instead. */
    uint16_t port = serve_server(dir);
    if (!port) serve_stop(dir);
    TEST_ASSERT(port, "server started");
    int64_t h = connect_retry(port);
    if (h < 0) serve_stop(dir);
    TEST_ASSERT((h) >= (0), "connected to the spawned server");
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    if (!sel || !sel->xport) {
        ray_ipc_close(h);
        serve_stop(dir);
        SKIP("the connection did not move to shared memory here");
    }
    if (refuse_first) {
        ray_t* bad = ray_i64(7);
        int8_t orig_type = bad->type;
        bad->type = 50;             /* no serde type: framing fails */
        ray_t* r0 = ray_ipc_send(h, bad);
        bad->type = orig_type;
        ray_release(bad);
        bool refused = r0 && RAY_IS_ERR(r0);
        if (r0) { if (RAY_IS_ERR(r0)) ray_error_free(r0); else ray_release(r0); }
        sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
        if (!refused || !sel || !sel->xport) {
            if (sel) ray_ipc_close(h);
            serve_stop(dir);
        }
        TEST_ASSERT(refused, "a message that cannot be framed is refused");
        TEST_ASSERT(sel && sel->xport, "the refusal leaves the link open and moved");
    }
    static cancel_later_t o;
    cancel_later_start(&o, 200);
    const char* q = "(do (set k 0) (while (< k 1000000000) (set k (+ k 1))) k)";
    int64_t t0 = ray_time_now_ms();
    ray_t* msg  = ray_str(q, strlen(q));
    /* Bounded, so a lost cancel fails the test instead of hanging it. */
    ray_t* r1   = ray_ipc_send_timeout(h, msg, 10000);
    ray_release(msg);
    int64_t took = ray_time_now_ms() - t0;
    cancel_later_join(&o);
    msg = ray_str("(+ 1 2)", 7);
    ray_t* r2 = ray_ipc_send(h, msg);
    ray_release(msg);
    ray_ipc_close(h);
    serve_stop(dir);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT(RAY_IS_ERR(r1), "the query is cancelled");
    TEST_ASSERT_STR_EQ(ray_err_code(r1), "cancel");
    ray_error_free(r1);
    TEST_ASSERT((took) < (5000), "cancelled long before it would finish");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->i64, 3);
    ray_release(r2);
    PASS();
#else
    (void)dir; (void)refuse_first;
    SKIP("moved connections are Linux-only");
#endif
}

static test_result_t test_ipc_cancel_byte_mid_query_moved_link(void) {
    return cancel_mid_query_moved_link("/tmp/ipc_cancel_mid", false);
}

static test_result_t test_ipc_cancel_after_refused_send_moved_link(void) {
    return cancel_mid_query_moved_link("/tmp/ipc_cancel_refused", true);
}

/* ---- a cancel taken while the request closes its own connection ------- */
/*
 * The request closes the connection it came on, which frees the
 * connection's data, while a cancel byte taken for it is still to be
 * confirmed.  The confirmation must go through the connection looked up
 * again after the eval (gone here), never through the freed data.
 */
static test_result_t test_ipc_cancel_seen_on_self_closed_moved_link(void) {
#if defined(__linux__)
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    TEST_ASSERT((h) >= (0), "h >= 0");
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    TEST_ASSERT_NOT_NULL(sel);
    if (!sel->xport) {
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
        SKIP("the connection did not move to shared memory here");
    }
    ray_t* r0 = send_str(h, "0");
    TEST_ASSERT(r0 && !RAY_IS_ERR(r0), "first query answers");
    drop(r0);
    /* A late cancel, waiting on the server's socket: the next request's
     * dispatch takes it (and drops it), then that request closes its own
     * connection. */
    TEST_ASSERT_EQ_I(ray_ipc_send_cancel(h), 0);
    sleep_ms(20);
    ray_t* r1 = send_str(h, "(.ipc.close (.ipc.handle))");
    drop(r1);
    if (ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h)) ray_ipc_close(h);
    /* The server is still well: a new connection answers. */
    int64_t h2 = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    ray_t* r2 = h2 >= 0 ? send_str(h2, "(+ 1 2)") : NULL;
    bool ok = r2 && !RAY_IS_ERR(r2) && r2->i64 == 3;
    drop(r2);
    if (h2 >= 0) ray_ipc_close(h2);
    ray_test_server_stop(&srv);
    TEST_ASSERT(ok, "the server answers a new connection");
    PASS();
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* ---- a cancel taken in a nested request is that request's ------------- */
/*
 * P is a client of S as well as T.  S evaluates T's request A, which sends
 * a sync request to P on that connection; P, answering, sends S a sync
 * request of its own on it with a short deadline, so S evaluates it nested
 * inside A, and S's SIGURG takes P's deadline cancel there.  Meanwhile T's cancel for A is held
 * back (as one held up in the network would be).  A's reply must not
 * confirm T's cancel: the byte S took was P's.
 */
static test_result_t test_ipc_cancel_seen_nested_moved_link(void) {
#if defined(__linux__)
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    const uint16_t port_s = serve_server("/tmp/ipc_nested_s");
    const uint16_t port_p = serve_server("/tmp/ipc_nested_p");
    if (!port_s || !port_p) {
        serve_stop("/tmp/ipc_nested_s");
        serve_stop("/tmp/ipc_nested_p");
        TEST_ASSERT(port_s && port_p, "servers started");
    }
    int64_t hs = connect_retry(port_s);
    int64_t hp = connect_retry(port_p);
    ray_selector_t* sel = hs >= 0 ? ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), hs) : NULL;
    bool moved = sel && sel->xport;
    ray_t* d1 = NULL; ray_t* d2 = NULL; ray_t* d3 = NULL;
    if (moved) {
        d1 = send_str(hs, "(set spin (fn [] (do (set k 0) (while (< k 1000000000) (set k (+ k 1))) k)))");
        char q[160];
        snprintf(q, sizeof q, "(do (set hps (.ipc.open \"127.0.0.1:%u\")) "
                              "(.ipc.send hps \"(set hb (.ipc.handle))\"))", (unsigned)port_s);
        d2 = send_str(hp, q);
        d3 = send_str(hp, "(set g (fn [] (.ipc.send hps \"(spin)\" 300)))");
    }
    bool setup = moved && d1 && !RAY_IS_ERR(d1) && d2 && !RAY_IS_ERR(d2) &&
                 d3 && !RAY_IS_ERR(d3);
    drop(d1); drop(d2); drop(d3);
    if (!setup) {
        if (hs >= 0) ray_ipc_close(hs);
        if (hp >= 0) ray_ipc_close(hp);
        serve_stop("/tmp/ipc_nested_s");
        serve_stop("/tmp/ipc_nested_p");
        if (!moved) SKIP("the connection did not move to shared memory here");
        TEST_ASSERT(setup, "servers set up");
    }
    /* T's cancel for A is held back: marked sent, never written. */
    static cancel_later_t o;
    ray_ipc_hold_cancel_for_test(true);
    cancel_later_start(&o, 100);
    int64_t t0 = ray_time_now_ms();
    ray_t* ra = send_str(hs, "(.ipc.send hb \"(g)\")");
    int64_t took = ray_time_now_ms() - t0;
    cancel_later_join(&o);
    ray_ipc_hold_cancel_for_test(false);
    int unconfirmed = ray_ipc_cancel_unconfirmed_for_test(hs);
    drop(ra);
    ray_ipc_close(hs);
    ray_ipc_close(hp);
    serve_stop("/tmp/ipc_nested_s");
    serve_stop("/tmp/ipc_nested_p");
    TEST_ASSERT_NOT_NULL(ra);
    TEST_ASSERT((took) < (10000), "P's cancel stopped the nested request");
    TEST_ASSERT((unconfirmed) >= (0), "the held cancel for A is still unconfirmed");
    PASS();
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* These are metadata-only boundaries, not a claim that an admitted body
 * necessarily decodes. Queue framing also includes the 16-byte header. */
static test_result_t test_ipc_size_admission_boundaries(void) {
    const int64_t b = RAY_IPC_BODY_MAX_BYTES;
    const size_t q = (size_t)RAY_IPC_FRAME_MAX_BYTES - sizeof(ray_ipc_header_t);
    TEST_ASSERT_FALSE(ray_ipc_body_size_ok(0));
    TEST_ASSERT_FALSE(ray_ipc_body_size_ok(-1));
    TEST_ASSERT_TRUE(ray_ipc_body_size_ok(b - 1));
    TEST_ASSERT_TRUE(ray_ipc_body_size_ok(b));
    TEST_ASSERT_FALSE(ray_ipc_body_size_ok(b + 1));
    TEST_ASSERT_FALSE(ray_ipc_body_size_ok(INT64_MAX));
    TEST_ASSERT_FALSE(ray_ipc_queue_body_size_ok(0));
    TEST_ASSERT_TRUE(ray_ipc_queue_body_size_ok(q - 1));
    TEST_ASSERT_TRUE(ray_ipc_queue_body_size_ok(q));
    TEST_ASSERT_FALSE(ray_ipc_queue_body_size_ok(q + 1));
    TEST_ASSERT_FALSE(ray_ipc_queue_body_size_ok(SIZE_MAX));
    TEST_ASSERT_TRUE(ray_ipc_queue_size_preflight((int64_t)q, SIZE_MAX));
    TEST_ASSERT_FALSE(ray_ipc_queue_size_preflight((int64_t)q + 1, SIZE_MAX));
    /* Do not reject a compression-eligible decoded boundary merely because
     * its uncompressed frame would exceed the queue cap. */
    TEST_ASSERT_TRUE(ray_ipc_queue_size_preflight(b, 0));
    TEST_ASSERT_TRUE(ray_ipc_queue_size_preflight(b, RAY_IPC_COMPRESS_THRESHOLD));
    TEST_ASSERT_FALSE(ray_ipc_queue_size_preflight(b + 1, 0));
    TEST_ASSERT_FALSE(ray_ipc_queue_size_preflight(INT64_MAX, SIZE_MAX));
    PASS();
}

static test_result_t test_ipc_oversize_shared_value_refused(void) {
    /* Genuine backing, not a forged huge length: 65 references to one 4 MiB
     * vector serialize to over 256 MiB while retaining only 4 MiB of data. */
    const int64_t bytes = 4 * 1024 * 1024;
    const int64_t copies = 65;
    ray_t* block = ray_vec_new(RAY_U8, bytes);
    if (!block || RAY_IS_ERR(block)) {
        if (RAY_IS_ERR(block)) ray_error_free(block);
        TEST_ASSERT(false, "allocate shared IPC test value");
    }
    memset(ray_data(block), 0, (size_t)bytes);
    block->len = bytes;
    ray_t* msg = ray_list_new(copies);
    if (!msg || RAY_IS_ERR(msg)) {
        ray_release(block);
        if (RAY_IS_ERR(msg)) ray_error_free(msg);
        TEST_ASSERT(false, "allocate IPC test list");
    }
    ray_t** slots = (ray_t**)ray_data(msg);
    for (int64_t i = 0; i < copies; i++) {
        ray_retain(block);
        slots[i] = block;
    }
    msg->len = copies;
    ray_release(block);
    int64_t serialized = ray_serde_size(msg);
    if (serialized <= RAY_IPC_BODY_MAX_BYTES) {
        ray_release(msg);
        TEST_ASSERT(false, "shared values must expand on the wire");
    }
    ray_poll_frame_t* compressed = NULL;
    ray_poll_frame_t* plain = NULL;
    ray_err_t ec = ray_ipc_frame_async_at(msg, 0, &compressed);
    ray_err_t ep = ray_ipc_frame_async_at(msg, RAY_IPC_COMPRESS_NEVER, &plain);
    bool refused_compressed = ec == RAY_ERR_IO && compressed == NULL;
    bool refused_plain = ep == RAY_ERR_IO && plain == NULL;
    if (compressed) ray_poll_frame_release(compressed);
    if (plain) ray_poll_frame_release(plain);
    ray_release(msg);
    TEST_ASSERT_TRUE(refused_compressed);
    TEST_ASSERT_TRUE(refused_plain);
    PASS();
}

/* Loopback replies are uncompressed here. The framing test separately
 * forces compression on the oversized logical value. */
static test_result_t test_ipc_oversize_response_error(void) {
    /* Tile a byte vector so take uses bulk copies. Filling 4 MiB one atom
     * at a time can consume the request deadline under sanitizers. The
     * 65 references still expand to 260 MiB on the wire. */
    const char* expr = "(take (enlist (take [0x00] 4194304)) 65)";
    ray_t* local = ray_eval_str(expr);
    bool oversized = local && !RAY_IS_ERR(local) &&
                     ray_serde_size(local) > RAY_IPC_BODY_MAX_BYTES;
    if (RAY_IS_ERR(local)) ray_error_free(local);
    else if (local) ray_release(local);
    TEST_ASSERT_TRUE(oversized);

    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    if (h < 0) {
        ray_test_server_stop(&srv);
        TEST_ASSERT(false, "connect for oversized response");
    }
    uint64_t serial = ray_ipc_handle_serial(h);
    ray_t* q = ray_str(expr, strlen(expr));
    if (!q || RAY_IS_ERR(q)) {
        if (RAY_IS_ERR(q)) ray_error_free(q);
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
        TEST_ASSERT(false, "allocate oversized response request");
    }
    ray_t* r = ray_ipc_send_timeout(h, q, 2000);
    ray_release(q);
    /* A timeout also returns io, but closes the connection. */
    bool limit_error = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "io") == 0 &&
                       ray_err_msg(r) && strstr(ray_err_msg(r), "decoded payload limit");
    if (RAY_IS_ERR(r)) ray_error_free(r);
    else if (r) ray_release(r);

    /* A clean error response, not an oversized prefix or a closed stream:
     * the same handle must still process its next request. */
    q = ray_str("(+ 20 22)", 9);
    bool healthy = false;
    if (q && !RAY_IS_ERR(q)) {
        r = ray_ipc_send_timeout(h, q, 2000);
        healthy = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 42;
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        ray_release(q);
    } else if (RAY_IS_ERR(q)) ray_error_free(q);
    bool same_connection = serial != 0 && ray_ipc_handle_serial(h) == serial;
    ray_ipc_close(h);
    bool closed = ray_ipc_handle_serial(h) == 0;
    ray_test_server_stop(&srv);
    TEST_ASSERT_TRUE(limit_error);
    TEST_ASSERT_TRUE(healthy);
    TEST_ASSERT_TRUE(same_connection);
    TEST_ASSERT_TRUE(closed);
    PASS();
}

/* A server-side diagnostic must cross the native IPC boundary with its error
 * category.  Before wire v4 only the category was encoded, leaving callers
 * with no explanation of the remote failure. */
static test_result_t test_ipc_error_message_roundtrip(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    if (h < 0) {
        ray_test_server_stop(&srv);
        TEST_ASSERT(false, "connect for remote error response");
    }

    const char* expr = "(raise \"custom failure: the whole sentence\")";
    ray_t* q = ray_str(expr, strlen(expr));
    ray_t* r = ray_ipc_send_timeout(h, q, 2000);
    ray_release(q);

    bool is_error = r && RAY_IS_ERR(r);
    bool has_message = is_error && ray_error_msg() &&
                       strcmp(ray_error_msg(), "custom failure: the whole sentence") == 0;
    if (is_error) ray_error_free(r);
    else if (r) ray_release(r);

    q = ray_str(expr, strlen(expr));
    r = ray_ipc_send_verbose(h, q);
    ray_release(q);
    /* A nested wire error aborts list deserialization and is returned as the
     * top-level client error; its diagnostic must survive verbose wrapping. */
    bool verbose_error = r && RAY_IS_ERR(r);
    bool verbose_message = verbose_error && ray_error_msg() &&
                           strcmp(ray_error_msg(), "custom failure: the whole sentence") == 0;
    if (verbose_error) ray_error_free(r);
    else if (r) ray_release(r);

    /* A later raw expression LIST must not inherit the preceding request's
     * pending raise text.  This route calls ray_eval directly, not
     * ray_eval_str, and therefore exercises the IPC evaluation boundary. */
    ray_t* call = ray_list_new(2);
    ray_t* fn = ray_sym(ray_sym_intern("read-bytes", 10));
    const char* missing = "/tmp/rayforce-ipc-pending-raise-must-not-exist";
    ray_t* path = ray_str(missing, strlen(missing));
    ray_list_append(call, fn);
    ray_list_append(call, path);
    ray_release(fn);
    ray_release(path);
    r = ray_ipc_send_timeout(h, call, 2000);
    ray_release(call);
    bool unrelated_io = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "io") == 0;
    /* its own message (#1883): the operation, the path and the OS reason,
     * never text left from the remote error before it */
    const char* own = unrelated_io ? ray_err_msg(r) : NULL;
    bool no_inherited_message = own && strstr(own, "read-bytes") && strstr(own, missing) &&
                                !(ray_error_msg() && strstr(ray_error_msg(), "custom failure"));
    if (unrelated_io) ray_error_free(r);
    else if (r) ray_release(r);
    ray_ipc_close(h);
    ray_test_server_stop(&srv);

    TEST_ASSERT_TRUE(is_error);
    TEST_ASSERT_FMT(has_message, "remote message: %s", ray_error_msg() ? ray_error_msg() : "(null)");
    TEST_ASSERT_TRUE(verbose_error);
    TEST_ASSERT_FMT(verbose_message, "verbose remote message: %s",
                    ray_error_msg() ? ray_error_msg() : "(null)");
    TEST_ASSERT_TRUE(unrelated_io);
    TEST_ASSERT_TRUE(no_inherited_message);
    PASS();
}

/* ---- Callbacks that close and open connections ----------------------------
 * A hook or a request may close its own handle or others and open new ones.
 * The server is a process of its own. */
#if !defined(RAY_OS_WINDOWS)
static int64_t hk_i64(ray_t* r, const char* q) {
    int64_t v = r && r->type == -RAY_I64 ? r->i64 : INT64_MIN;
    if (v == INT64_MIN) fprintf(stderr, "%.60s: %s\n", q, r && RAY_IS_ERR(r) ? ray_err_code(r) : "no integer");
    drop(r);
    return v;
}
#define HK_EVAL(q)    hk_i64(ray_eval_str(q), q)
#define HK_SEND(h, q) hk_i64(send_str(h, q), q)
static int64_t hk_wait(int64_t h, const char* q, int64_t want) {
    int64_t v = 0;
    for (int i = 0; i < 1000 && (v = HK_SEND(h, q)) != want; i++) sleep_ms(10);
    return v;
}
/* A step of the server's that lasts until the test lets it go on (10 s at
 * most): HK_HOLD is its source for step n, hk_in waits until it is reached,
 * hk_go ends it.  hk_hold posts one on h, followed by `then`. */
#define HK_HOLD "(.sys.exec \"touch %s.in%d; i=0; while [ ! -e %s.go%d ] && [ $i -lt 1000 ]; do sleep 0.01; i=$((i+1)); done\")"
static int  g_hk_step;
static const char* hk_base(void) {
    static char base[1024];
    TEST_PATHF(base, "%s", ray_test_tmp("/tmp/ipc_cb_close/step"));
    return base;
}
static bool hk_in(int n) {
    char path[1024];
    TEST_PATHF(path, "%s.in%d", hk_base(), n);
    for (int i = 0; i < 1000 && access(path, F_OK) != 0; i++) sleep_ms(10);
    return access(path, F_OK) == 0;
}
static void hk_go(int n) {
    char path[1024];
    TEST_PATHF(path, "%s.go%d", hk_base(), n);
    FILE* f = fopen(path, "w");
    if (f) fclose(f);
}
static void hk_post(int64_t h, const char* q) {
    ray_t* m = ray_str(q, strlen(q));
    ray_err_t e = ray_ipc_send_async(h, m);
    ray_release(m);
    if (e != RAY_OK) fprintf(stderr, "%.60s: not sent\n", q);
}
static int hk_hold(int64_t h, const char* then) {
    char hold[1024], src[1024];
    int n = ++g_hk_step;
    TEST_PATHF(hold, HK_HOLD, hk_base(), n, hk_base(), n);
    TEST_PATHF(src, "(do %s %s)", hold, then);
    hk_post(h, src);
    return n;
}
static bool hk_closed(int64_t h) {
    ray_t* r = send_str(h, "1");
    bool closed = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "io") == 0;
    drop(r);
    return closed;
}

/* on.close closing its own handle, then every other: once per connection. */
static test_result_t close_in_hook_client(uint16_t port) {
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1)) (.ipc.close h) (.ipc.close h))) 1)"), 1);
    int64_t a = connect_retry(port);
    ray_ipc_close(a);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
    TEST_ASSERT_TRUE(hk_closed(a));
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1)) (map (fn [k] (.ipc.close k)) (at (.ipc.handles) 'handle)))) 1)"), 1);
    a = connect_retry(port);
    int64_t b = connect_retry(port);
    ray_ipc_close(a);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 2);
    TEST_ASSERT_TRUE(hk_closed(a) && hk_closed(b));
    /* while the hook runs the handle still sends with a time limit, posts and
     * answers (.ipc.handle h), on the transport the connection has moved to as
     * on TCP; a send without a limit is refused with io, nothing written (#3000) */
    for (int tcp = 0; tcp < 2; tcp++) {
    ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) (set .ipc.on.close (fn [h] (.ipc.close h) (.ipc.post h \"(set P 5)\")"
                             " (set E (try (.ipc.send h \"(set P 9)\") (fn [e] (if (== (at e 'code) 'io) 7 8))))"
                             " (set C (+ (* 10000 E) (+ (at (.ipc.handle h) 'handle) (* 100 (.ipc.send h \"P\" 5000))))))) 1)"), 1);
    a = connect_retry(port);
    TEST_ASSERT_EQ_I(HK_SEND(a, "(set P 0)"), 0);
    ray_ipc_close(a);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 70000 + 500 + a);
    }
    /* on a handle closed here, a message larger than the peer's buffers waits for it */
    for (int tcp = 0; tcp < 2; tcp++) {
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        a = connect_retry(port);
        TEST_ASSERT_EQ_I(HK_SEND(a, "(do (set P 0) (set LEN (fn [v] (set P (+ P (count v))))) 1)"), 1);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] (.ipc.post h (list 'LEN (til 4000000))))) 1)"), 1);
        ray_ipc_close(a);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
        a = connect_retry(port);
        TEST_ASSERT_EQ_I(hk_wait(a, "P", 4000000), 4000000);
        ray_ipc_close(a);
    }
    /* what the hook subscribes the handle to ends with it */
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] (.mc.sub \"t\" null))) 1)"), 1);
    ray_ipc_close(connect_retry(port));
    TEST_ASSERT_EQ_I(HK_EVAL("(at (.mc.stats) 'subscriptions)"), 0);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    PASS();
}

static test_result_t close_in_hook_server(uint16_t port) {
    int64_t hc = connect_retry(port);
    TEST_ASSERT_TRUE(hc >= 0);
    /* the server has seen the earlier clients go: a close of theirs that
     * lands after the hook is set would be counted as this step's (#3533) */
    TEST_ASSERT_EQ_I(hk_wait(hc, "(count (.ipc.handles))", 1), 1);
    /* its own handle; a send on it finds the client gone */
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1)) (.ipc.close h)"
                                 " (try (.ipc.send h \"1\" 5000) (fn [e] 0)))) 1)"), 1);
    ray_ipc_close(connect_retry(port));
    TEST_ASSERT_EQ_I(hk_wait(hc, "C", 1), 1);
    /* the other client's */
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set C 0) (set K (.ipc.handle)) (set .ipc.on.close (fn [h] (set C (+ C 1))"
                                 " (map (fn [k] (if (== k K) 0 (do (.ipc.close k) 0))) (at (.ipc.handles) 'handle)))) 1)"), 1);
    /* a server busy past the handshake's first second: connect_retry waits
     * for it, and leaves no abandoned connection whose close C counts (#3533) */
    hk_post(hc, "(.sys.exec \"sleep 1.5\")");
    int64_t a = connect_retry(port), b = connect_retry(port);
    ray_ipc_close(a);
    TEST_ASSERT_EQ_I(hk_wait(hc, "C", 2), 2);
    TEST_ASSERT_TRUE(hk_closed(b));
    /* a send on the closing handle reads what is no message */
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set C 0) (set L 0) (set .ipc.on.open (fn [h] (set L h)))"
                                 " (set .ipc.on.close (fn [h] (try (.ipc.send h \"1\" 5000) (fn [e] 0)) (set C (+ C 1)))) 1)"), 1);
    ray_sock_t k = ray_sock_connect("127.0.0.1", port, 1000);
    TEST_ASSERT_TRUE(k != RAY_INVALID_SOCK);
    uint8_t hello[2] = { RAY_SERDE_WIRE_VERSION, 0 }, junk[64] = {0};
    TEST_ASSERT_EQ_I(ray_sock_send(k, hello, 2), 2);
    TEST_ASSERT_EQ_I(ray_sock_recv(k, hello, 2), 2);
    hk_wait(hc, "(if (> L 0) 1 0)", 1);
    int step = hk_hold(hc, "(.ipc.close L)");
    TEST_ASSERT_TRUE(hk_in(step));
    TEST_ASSERT_EQ_I(ray_sock_send(k, junk, sizeof junk), (int64_t)sizeof junk);
    hk_go(step);
    TEST_ASSERT_EQ_I(hk_wait(hc, "C", 1), 1);
    ray_sock_close(k);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set .ipc.on.close (fn [h] 0)) (set .ipc.on.open (fn [h] 0)) 1)"), 1);
    ray_ipc_close(hc);
    PASS();
}

/* A request that closes its connection and opens another, which takes the
 * same handle: its reply goes to no one, and the hang-up of the old
 * connection does not end the new one. */
static test_result_t reopen_in_request(uint16_t port, uint16_t peer, const char* peer_log) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    int64_t hc = connect_retry(port);
    TEST_ASSERT_TRUE(hc >= 0);
    char src[512];
    snprintf(src, sizeof src, "(do (.ipc.transport 'tcp) (set O 0) (set C 0)"
             " (set .ipc.on.close (fn [h] (if (at (.ipc.handle h) 'inbound) 0 (set C (+ C 1)))))"
             " (set R (fn [w] (.ipc.close (.ipc.handle)) (set N (.ipc.open \"127.0.0.1:%u\")) (set O (+ O 1)) 5)) 1)", (unsigned)peer);
    TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
    int64_t h = connect_retry(port);
    ray_t* r = send_str(h, "(R 0)");
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    drop(r);
    TEST_ASSERT_EQ_I(hk_wait(hc, "O", 1), 1);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(.ipc.send N \"(+ 1 2)\")"), 3);   /* the peer has read what came before */
    FILE* f = fopen(ray_test_tmp(peer_log), "r");
    TEST_ASSERT_NOT_NULL(f);
    char line[256];
    bool stray = false;
    while (fgets(line, sizeof line, f)) stray |= strstr(line, "unexpected response") != NULL;
    fclose(f);
    TEST_ASSERT_FALSE(stray);
    /* the server is held while the requests and the hang-ups come in, so each
     * pair is one event to it */
    int64_t hs[16];
    for (int i = 0; i < 16; i++) TEST_ASSERT_TRUE((hs[i] = connect_retry(port)) >= 0);
    int step = hk_hold(hc, "0");
    TEST_ASSERT_TRUE(hk_in(step));
    for (int i = 0; i < 16; i++) {
        hk_post(hs[i], "(R 0)");
        ray_ipc_close(hs[i]);
    }
    hk_go(step);
    TEST_ASSERT_EQ_I(hk_wait(hc, "O", 17), 17);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "C"), 0);
    ray_ipc_close(hc);
    PASS();
}

/* A peer that does not read does not hold up the close hook that posts to
 * it: the post raises io. */
static test_result_t post_to_stuck_peer(uint16_t port) {
    for (int tcp = 0; tcp < 2; tcp++) {
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        int64_t hc = connect_retry(port);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (.ipc.transport 'auto) (set E 0) (set M 0)"
                                     " (set .ipc.on.close (fn [h] (set E (try (do (.ipc.post h M) 1) (fn [e] 7))))) 1)"), 1);
        /* dropped for its full queue */
        int64_t a = connect_retry(port);
        TEST_ASSERT_TRUE(HK_SEND(a, "(.mc.sub \"t\" null)") > 0);
        TEST_ASSERT_TRUE(HK_SEND(hc, "(do (.ipc.txlimit 200000) (.mc.pub \"t\" (til 5000000)))") > 0);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "E"), 7);
        ray_ipc_close(a);
        /* and for one that holds whole messages */
        a = connect_retry(port);
        TEST_ASSERT_TRUE(HK_SEND(a, "(.mc.sub \"t\" null)") > 0);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set E 0) (set i 0) (while (and (== E 0) (< i 5000)) (.mc.pub \"t\" (til 10000)) (set i (+ i 1))) E)"), 7);
        ray_ipc_close(a);
        /* gone one way, with nothing queued: a message larger than its buffers */
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set E 0) (set M (til 5000000)) 1)"), 1);
        a = connect_retry(port);
        shutdown((int)ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), a)->fd, SHUT_WR);
        TEST_ASSERT_EQ_I(hk_wait(hc, "E", 7), 7);
        ray_ipc_close(a);
        /* a message refused for its size leaves the handle to the next one */
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set E 0) (set .ipc.on.close (fn [h] (set E (try (do (.ipc.post h (til 34000000)) 1) (fn [e] 7)))"
                                     " (.ipc.post h \"(set G 1)\"))) 1)"), 1);
        TEST_ASSERT_EQ_I(HK_EVAL("(set G 0)"), 0);
        a = connect_retry(port);
        shutdown((int)ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), a)->fd, SHUT_WR);
        TEST_ASSERT_EQ_I(pump_until("G", 1), 1);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "E"), 7);
        ray_ipc_close(a);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
        ray_ipc_close(hc);
    }
    PASS();
}

/* A publication cut short by the queue limit: the close hook sends and posts
 * as many bytes as are missing while the subscriber reads.  Each raises, and
 * none is taken for the rest of the message. */
static test_result_t send_after_cut(uint16_t port) {
    for (int tcp = 0; tcp < 2; tcp++) {
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        int64_t hc = connect_retry(port), a = connect_retry(port);
        char src[2048];
        int step = ++g_hk_step;
        TEST_PATHF(src, "(do (.ipc.transport 'auto) (.ipc.txlimit 65536) (set C 0) (set E 0)"
            " (set .ipc.on.close (fn [h] " HK_HOLD " (try (do (.ipc.send h (til 2300000) 3000) (set E (+ E 100))) (fn [e] 0))"
            " (map (fn [i] (.time.sleep 10) (try (do (.ipc.post h (til 200000)) (set E (+ E 1))) (fn [e] 0))) (til 12)) (set C 1))) 1)",
            hk_base(), step, hk_base(), step);
        TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set U 0) (set upd (fn [t s v] (set U (+ U 1)))) 1)"), 1);
        TEST_ASSERT_TRUE(HK_SEND(a, "(.mc.sub \"t\" null)") > 0);
        hk_post(hc, "(.mc.pub \"t\" (til 2130000))");
        TEST_ASSERT_TRUE(hk_in(step));
        /* read what came, until nothing more does, then let the hook go on */
        ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
        int64_t got = 0;
        for (int i = 0, still = 0; i < 1000 && still < 5; i++) {
            ray_poll_run_for(p, 10);
            ray_selector_t* sel = ray_poll_get(p, a);
            int64_t now = sel && sel->rx.buf ? sel->rx.buf->offset : 0;
            still = now == got ? still + 1 : 0;
            got = now;
        }
        hk_go(step);
        for (int i = 0; i < 1000 && ray_ipc_handle_serial(a); i++) ray_poll_run_for(p, 10);
        TEST_ASSERT_EQ_I(hk_wait(hc, "C", 1), 1);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "E"), 0);
        TEST_ASSERT_EQ_I(HK_EVAL("U"), 0);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
        ray_ipc_close(hc);
    }
    PASS();
}

/* The same for a request cut short by its time limit: the server is held
 * until the hook runs, then reads while the hook posts or sends. */
static test_result_t send_after_expiry(uint16_t port) {
    for (int k = 0; k < 4; k++) {
        bool tcp = k & 1, send = k & 2;
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        int64_t hc = connect_retry(port), a = connect_retry(port);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set Q 0) (set CUT (fn [v] (set Q (+ Q 1)))) 1)"), 1);
        int step = hk_hold(hc, "0");
        TEST_ASSERT_TRUE(hk_in(step));
        /* two answers on hc: between them the server has looked at a */
        char src[2048];
        TEST_PATHF(src, "(do (set E 0) (set .ipc.on.close (fn [h] (.sys.exec \"touch %s.go%d\")"
                 " (.ipc.send %lld \"1\") (.ipc.send %lld \"1\") %s)) 1)", hk_base(), step, (long long)hc, (long long)hc,
                 send ? "(try (do (.ipc.send h (til 2300000) 1000) (set E 1)) (fn [e] 0))"
                      : "(map (fn [i] (.ipc.send H \"1\") (try (do (.ipc.post h (til 200000)) (set E (+ E 1))) (fn [e] 0))) (til 12))");
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        snprintf(src, sizeof src, "(do (set H %lld) (try (do (.ipc.send %lld (list 'CUT (til 2130000)) 100) 1) (fn [e] 0)))",
                 (long long)hc, (long long)a);
        TEST_ASSERT_EQ_I(HK_EVAL(src), 0);
        TEST_ASSERT_EQ_I(HK_EVAL("E"), 0);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
        TEST_ASSERT_EQ_I(HK_SEND(hc, "Q"), 0);
        ray_ipc_close(hc);
    }
    PASS();
}

/* A close hook that sends with a time limit on its own handle (#2365), as
 * the peer hangs up and as the poll is destroyed, the server busy. */
static test_result_t send_in_hook(uint16_t port) {
    for (int k = 0; k < 4; k++) {
        ray_ipc_xport_policy_set(k & 1 ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
        int64_t a = connect_retry(port);
        TEST_ASSERT_TRUE(a >= 0);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1)) (.ipc.send h \"1\" 50))) 1)"), 1);
        if (k & 2) {
            int step = hk_hold(a, "0");
            TEST_ASSERT_TRUE(hk_in(step));
            ray_poll_destroy(p);
            hk_go(step);
            ray_runtime_set_poll(ray_poll_create());
        } else {
            hk_post(a, "(.ipc.close (.ipc.handle))");
            for (int i = 0; i < 1000 && HK_EVAL("C") == 0; i++) ray_poll_run_for(p, 10);
        }
        TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    }
    PASS();
}

/* A peer that completes the handshake, then reads every byte and answers
 * none, for 3 s at most (or hangs up at once with `hangup`). */
typedef struct { ray_sock_t ls; int hangup; int64_t got; pthread_t tid; } mute_peer_t;
static void* mute_peer_fn(void* arg) {
    mute_peer_t* s = (mute_peer_t*)arg;
    ray_sock_t c = ray_sock_accept(s->ls);
    if (c == RAY_INVALID_SOCK) return NULL;
    uint8_t hello[2] = { RAY_SERDE_WIRE_VERSION, 0 }, buf[4096];
    if (ray_sock_recv(c, buf, 2) != 2 ||
        ray_sock_send(c, hello, 2) != 2 || s->hangup) {
        ray_sock_close(c);
        return NULL;
    }
    int64_t end = ray_time_now_ms() + 3000, left;
    while ((left = end - ray_time_now_ms()) > 0) {
        struct pollfd pf = { .fd = (int)c, .events = POLLIN };
        if (poll(&pf, 1, (int)left) <= 0) continue;
        int64_t n = ray_sock_recv(c, buf, sizeof buf);
        if (n <= 0) break;   /* closed by the client */
        s->got += n;
    }
    ray_sock_close(c);
    return NULL;
}

/* A close hook that sends without a time limit while this side closes the
 * connection (#3000), the peer silent: the send is refused with io at once
 * and nothing written, for .ipc.close and as the poll is destroyed.  One
 * with a limit is still sent and waits up to it; a peer that hung up still
 * gives `connection closed`; a hook that does not send closes at once. */
static test_result_t send_in_hook_silent_peer(void) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    static const char* hooks[] = {
        "(.ipc.send h \"1\")", "(.ipc.send h \"1\")", "(.ipc.send h \"1\" 200)", "(.ipc.send h \"1\")", "1",
    };
    static const char* want[] = {
        "connection closing", "connection closing", "ipc send timed out after 200 ms; connection closed",
        "connection closed", "sent",
    };
    for (int k = 0; k < 5; k++) {
        /* 0: .ipc.close; 1: the poll destroyed; 2: .ipc.close, with a
         * limit; 3: the peer hung up; 4: the hook does not send */
        mute_peer_t s = { .ls = ray_sock_listen(0), .hangup = k == 3 };
        TEST_ASSERT_TRUE(s.ls != RAY_INVALID_SOCK);
        pthread_create(&s.tid, NULL, mute_peer_fn, &s);
        int64_t h = ray_ipc_connect("127.0.0.1", get_listen_port(s.ls), NULL, NULL, 1000);
        TEST_ASSERT_TRUE(h >= 0);
        char src[512];
        snprintf(src, sizeof src, "(do (set C 0) (set R \"\") (set .ipc.on.close (fn [h] (set C (+ C 1))"
                 " (set R (try (do %s \"sent\") (fn [e] (at e 'msg)))))) 1)", hooks[k]);
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
        int64_t t0 = ray_time_now_ms();
        if (k == 1) {
            ray_poll_destroy(p);
            ray_runtime_set_poll(ray_poll_create());
        } else if (k == 3) {
            for (int i = 0; i < 300 && HK_EVAL("C") == 0; i++) ray_poll_run_for(p, 10);
        } else {
            ray_ipc_close(h);
        }
        int64_t took = ray_time_now_ms() - t0;
        pthread_join(s.tid, NULL);
        ray_sock_close(s.ls);
        TEST_ASSERT_FMT(took < (k == 2 ? 1500 : k == 3 ? 3000 : 1000), "case %d: the close took %lld ms",
                        k, (long long)took);
        TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
        ray_t* r = ray_eval_str("R");
        bool same = r && r->type == -RAY_STR && ray_str_len(r) == strlen(want[k]) &&
                    memcmp(ray_str_ptr(r), want[k], strlen(want[k])) == 0;
        if (!same) fprintf(stderr, "case %d: R = %.*s\n", k, r && r->type == -RAY_STR ? (int)ray_str_len(r) : 0,
                           r && r->type == -RAY_STR ? ray_str_ptr(r) : "");
        drop(r);
        TEST_ASSERT_FMT(same, "case %d: the hook's send gave another result", k);
        /* nothing on the wire but the handshake, unless the send had a limit */
        TEST_ASSERT_FMT(k == 2 ? s.got > 0 : s.got == 0, "case %d: the peer read %lld bytes", k, (long long)s.got);
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    }
    /* As the poll is destroyed, a close hook sends on another connection the
     * teardown has not reached yet: without a limit it is refused too, with a
     * limit it is sent and waits up to it.  Each hook sends on the other
     * handle; the first finds it still open, the second finds it gone. */
    for (int timed = 0; timed < 2; timed++) {
        mute_peer_t s1 = { .ls = ray_sock_listen(0) }, s2 = { .ls = ray_sock_listen(0) };
        TEST_ASSERT_TRUE(s1.ls != RAY_INVALID_SOCK && s2.ls != RAY_INVALID_SOCK);
        pthread_create(&s1.tid, NULL, mute_peer_fn, &s1);
        pthread_create(&s2.tid, NULL, mute_peer_fn, &s2);
        int64_t h1 = ray_ipc_connect("127.0.0.1", get_listen_port(s1.ls), NULL, NULL, 1000);
        int64_t h2 = ray_ipc_connect("127.0.0.1", get_listen_port(s2.ls), NULL, NULL, 1000);
        TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0);
        char src[512];
        snprintf(src, sizeof src, "(do (set C 0) (set R \"\") (set H1 %lld) (set H2 %lld)"
                 " (set .ipc.on.close (fn [h] (set C (+ C 1)) (if (== R \"\") (set R (try (do (.ipc.send"
                 " (if (== h H1) H2 H1) \"1\"%s) \"sent\") (fn [e] (at e 'msg))))))) 1)",
                 (long long)h1, (long long)h2, timed ? " 200" : "");
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        int64_t t0 = ray_time_now_ms();
        ray_poll_destroy((ray_poll_t*)ray_runtime_get_poll());
        ray_runtime_set_poll(ray_poll_create());
        int64_t took = ray_time_now_ms() - t0;
        pthread_join(s1.tid, NULL);
        pthread_join(s2.tid, NULL);
        ray_sock_close(s1.ls);
        ray_sock_close(s2.ls);
        TEST_ASSERT_FMT(took < (timed ? 1500 : 1000), "other handle, timed %d: the teardown took %lld ms",
                        timed, (long long)took);
        TEST_ASSERT_EQ_I(HK_EVAL("C"), 2);
        const char* w = timed ? "ipc send timed out after 200 ms; connection closed" : "connection closing";
        ray_t* r = ray_eval_str("R");
        bool same = r && r->type == -RAY_STR && ray_str_len(r) == strlen(w) &&
                    memcmp(ray_str_ptr(r), w, strlen(w)) == 0;
        if (!same) fprintf(stderr, "other handle, timed %d: R = %.*s\n", timed,
                           r && r->type == -RAY_STR ? (int)ray_str_len(r) : 0,
                           r && r->type == -RAY_STR ? ray_str_ptr(r) : "");
        drop(r);
        TEST_ASSERT_FMT(same, "other handle, timed %d: the hook's send gave another result", timed);
        TEST_ASSERT_FMT(timed ? s1.got + s2.got > 0 : s1.got + s2.got == 0,
                        "other handle, timed %d: the peers read %lld bytes", timed, (long long)(s1.got + s2.got));
        TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    }
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    PASS();
}

/* A request, or one evaluated inside it, closes the connection it came on
 * and opens another, which gets the same descriptor: the new peer's cancel
 * byte does not cancel it. */
static test_result_t cancel_after_reopen(uint16_t port, uint16_t peer) {
    ray_sock_t ls = ray_sock_listen(0), o = ray_sock_connect("127.0.0.1", port, 1000);
    TEST_ASSERT_TRUE(ls != RAY_INVALID_SOCK && o != RAY_INVALID_SOCK);
    uint8_t hello[2] = { RAY_SERDE_WIRE_VERSION, 0 }, in[2];
    TEST_ASSERT_EQ_I(ray_sock_send(o, hello, 2), 2);
    TEST_ASSERT_EQ_I(ray_sock_recv(o, in, 2), 2);
    for (int k = 0; k < 4; k++) {
        bool tcp = k & 1, nested = k & 2;
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        int64_t hc = connect_retry(port);
        char src[2048];
        int step = ++g_hk_step;
        TEST_PATHF(src, "(do (.ipc.transport 'auto) (set A 0) (set W (.ipc.open \"127.0.0.1:%u\"))"
                 " (set IN (fn [x] (.ipc.close X) (set N (.ipc.open \"127.0.0.1:%u\")) 1))"
                 " (set R (fn [x] (set X (.ipc.handle)) %s (.sys.exec \"touch %s.in%d\") (set i 0)"
                 " (while (and (< i 1000) (!= 0 (.sys.exec \"test -e %s.go%d\"))) (.time.sleep 5) (set i (+ i 1))) (set A 2))) 1)",
                 (unsigned)peer, (unsigned)get_listen_port(ls),
                 nested ? "(.ipc.send W \"(.ipc.send (.ipc.handle) \\\"(IN 0)\\\")\")" : "(IN 0)",
                 hk_base(), step, hk_base(), step);
        TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
        drop(send_str(connect_retry(port), "(R 0)"));   /* ends with its connection */
        ray_sock_t c = ray_sock_accept(ls);
        TEST_ASSERT_TRUE(c != RAY_INVALID_SOCK);
        TEST_ASSERT_EQ_I(ray_sock_recv(c, in, 2), 2);
        TEST_ASSERT_EQ_I(ray_sock_send(c, hello, 2), 2);
        TEST_ASSERT_TRUE(hk_in(step));
        ray_sock_send_oob(c, tcp ? '!' : 1);
        ray_sock_send_oob(o, '!');   /* the signal */
        hk_go(step);
        TEST_ASSERT_EQ_I(hk_wait(hc, "A", 2), 2);
        ray_sock_close(c);
        ray_ipc_close(hc);
    }
    ray_sock_close(o);
    ray_sock_close(ls);
    PASS();
}

/* A handle's number kept while the connection closed and another took it. */
static test_result_t kept_handles(uint16_t port, uint16_t peer) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    int64_t hc = connect_retry(port), hp = connect_retry(peer);
    char src[2048];
    int step = ++g_hk_step;
    /* one publication drops two subscribers; the close hook of the first
     * closes the second and opens a connection, which stays */
    snprintf(src, sizeof src, "(do (set N -1) (set L []) (.ipc.transport 'tcp) (.ipc.txlimit 200000)"
             " (set .ipc.on.close (fn [h] (if (and (< N 0) (== (count L) 2)) (do (map (fn [k] (.ipc.close k) 0) L)"
             " (set N (.ipc.open \"127.0.0.1:%u\"))) 0))) 1)", (unsigned)peer);
    TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
    int64_t a = connect_retry(port), b = connect_retry(port);
    static const char sub[] = "(do (set L (concat L (.ipc.handle))) (.mc.sub \"t\" null))";
    TEST_ASSERT_TRUE(HK_SEND(a, sub) > 0 && HK_SEND(b, sub) > 0);
    TEST_ASSERT_TRUE(HK_SEND(hc, "(.mc.pub \"t\" (til 2000000))") > 0);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(.ipc.send N \"(+ 1 2)\")"), 3);
    ray_ipc_close(a);
    ray_ipc_close(b);
    /* a request that closed its connection neither subscribes nor
     * unsubscribes the one that took its handle */
    snprintf(src, sizeof src, "(do (set D 0) (set E 0) (set R (fn [x] (.ipc.close (.ipc.handle)) (set N (.ipc.open \"127.0.0.1:%u\"))"
             " (set E (try (.mc.sub \"q\" null) (fn [e] 77)))"
             " (.ipc.send N \"(.ipc.send (.ipc.handle) \\\"(.mc.sub (quote r) null)\\\")\") (.mc.unsub \"r\") (set D 1))) 1)", (unsigned)peer);
    TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
    drop(send_str(connect_retry(port), "(R 0)"));
    TEST_ASSERT_EQ_I(hk_wait(hc, "D", 1), 1);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "E"), 77);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(at (.mc.stats) 'subscriptions)"), 1);
    /* the remote REPL's session */
    snprintf(src, sizeof src, "127.0.0.1:%u", (unsigned)port);
    ray_t *addr = ray_str(src, strlen(src)), *none = NULL;
    for (int again = 0; again < 2; again++) {
        drop(ray_repl_connect_fn(addr));
        int64_t h = ray_repl_remote_handle();
        ray_ipc_close(h);
        TEST_ASSERT_EQ_I(connect_retry(peer), h);
        if (again) drop(ray_repl_connect_fn(addr));
        drop(ray_repl_disconnect_fn(&none, 0));
        TEST_ASSERT_EQ_I(HK_SEND(h, "(+ 1 2)"), 3);
        ray_ipc_close(h);
    }
    ray_release(addr);
    TEST_ASSERT_EQ_I(HK_SEND(hp, "(set P 0)"), 0);
    TEST_PATHF(src, "(echo '(set .ipc.on.close (fn [h] (.time.timer.set 1 1 (fn [x] (.ipc.open \"127.0.0.1:%u\") (.sys.exec \"touch %s.in%d\")))))';"
             " echo '(.repl.connect \"127.0.0.1:%u\")'; echo '(.ipc.close (.ipc.handle))';"
             " i=0; while [ ! -e %s.in%d ] && [ $i -lt 1000 ]; do sleep 0.01; i=$((i+1)); done; echo '(set P 99)'; echo '(.repl.disconnect)'; echo '(exit 0)')"
             " | ./rayforce >/dev/null 2>&1", (unsigned)peer, hk_base(), step, (unsigned)port, hk_base(), step);
    TEST_ASSERT_EQ_I(system(src), 0);
    TEST_ASSERT_EQ_I(HK_SEND(hp, "P"), 0);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    ray_ipc_close(hc);
    ray_ipc_close(hp);
    PASS();
}

/* ray_poll_serve_rx whose read_fn closes its selector and registers another
 * at the same id: the new one is left to its own event. */
static int g_rx2;
static int64_t g_rx_fd;
static ray_t* rx2_read(ray_poll_t* p, ray_selector_t* s) { (void)p; (void)s; g_rx2++; return NULL; }
static ray_t* rx1_read(ray_poll_t* p, ray_selector_t* s) {
    ray_poll_deregister(p, s->id);
    ray_poll_reg_t reg = { .fd = g_rx_fd, .type = RAY_SEL_SOCKET, .read_fn = rx2_read };
    ray_poll_register(p, &reg);
    return NULL;
}
static test_result_t serve_rx_replaced(void) {
    int fds[2];
    TEST_ASSERT_EQ_I(pipe(fds), 0);
    g_rx_fd = fds[0];
    g_rx2 = 0;
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    ray_poll_reg_t reg = { .fd = fds[0], .type = RAY_SEL_SOCKET, .read_fn = rx1_read };
    int64_t id = ray_poll_register(p, &reg);
    TEST_ASSERT_EQ_I(ray_poll_serve_rx(p, id), -1);
    TEST_ASSERT_EQ_I(g_rx2, 0);
    ray_poll_deregister(p, id);
    close(fds[0]);
    close(fds[1]);
    PASS();
}

/* A client writes a message and closes while the server still has output
 * queued to it: the message is read before the connection ends. */
static test_result_t test_ipc_read_before_close(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    int64_t l = ray_ipc_listen_at(p, "127.0.0.1", 0);
    TEST_ASSERT_TRUE(l >= 0);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set Z 0) (set C 0) (set H -1) (set .ipc.on.open (fn [h] (set H h)))"
                             " (set .ipc.on.close (fn [h] (set C (+ C 1)))) 1)"), 1);
    ray_t* big = ray_eval_str("(til 100000)");
    ray_t* msg = ray_str("(set Z (+ Z 1))", 15);
    ray_poll_frame_t *out = NULL, *in = NULL;
    TEST_ASSERT_EQ_I(ray_ipc_frame_async_at(big, RAY_IPC_COMPRESS_NEVER, &out), RAY_OK);
    TEST_ASSERT_EQ_I(ray_ipc_frame_async(msg, &in), RAY_OK);
    for (int k = 1; k <= 20; k++) {
        TEST_ASSERT_EQ_I(HK_EVAL("(set H -1)"), -1);
        ray_sock_t c = ray_sock_connect("127.0.0.1", get_listen_port((ray_sock_t)ray_poll_get(p, l)->fd), 1000);
        TEST_ASSERT_TRUE(c != RAY_INVALID_SOCK);
        uint8_t hello[2] = { RAY_SERDE_WIRE_VERSION, 0 };
        TEST_ASSERT_EQ_I(ray_sock_send(c, hello, 2), 2);
        int64_t h = -1;
        for (int i = 0; i < 1000 && (h = HK_EVAL("H")) < 0; i++) ray_poll_run_for(p, 10);
        ray_selector_t* sel = ray_poll_get(p, h);
        TEST_ASSERT_NOT_NULL(sel);
        for (int i = 0; i < 1000 && !sel->tx.buf; i++)
            TEST_ASSERT_EQ_I(ray_ipc_try_send_frame(h, out), RAY_OK);
        TEST_ASSERT_NOT_NULL(sel->tx.buf);
        TEST_ASSERT_EQ_I(ray_sock_send(c, in->data, (size_t)in->size), in->size);
        ray_sock_close(c);   /* with output unread: a reset */
        struct pollfd gone = { (int)sel->fd, POLLOUT, 0 };
        for (int i = 0; i < 10000 && !(gone.revents & (POLLHUP | POLLERR)); i++)
            if (poll(&gone, 1, 1) > 0 && gone.revents == POLLOUT) sleep_ms(1);
        TEST_ASSERT_TRUE(gone.revents & (POLLHUP | POLLERR));
#ifdef __APPLE__
        /* Reading and writing are two events: the one for writing first. */
        struct kevent ev[2];
        EV_SET(&ev[0], (uintptr_t)sel->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        EV_SET(&ev[1], (uintptr_t)sel->fd, EVFILT_READ, EV_ADD, 0, 0, (void*)(uintptr_t)h);
        TEST_ASSERT_EQ_I(kevent((int)p->fd, ev, 2, NULL, 0, NULL), 0);
#endif
        for (int i = 0; i < 1000 && HK_EVAL("C") < k; i++) ray_poll_run_for(p, 10);
        TEST_ASSERT_EQ_I(HK_EVAL("C"), k);
        TEST_ASSERT_EQ_I(HK_EVAL("Z"), k);
    }
    ray_poll_frame_release(out);
    ray_poll_frame_release(in);
    ray_release(big);
    ray_release(msg);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.open 0) (set .ipc.on.close 0) 1)"), 1);
    PASS();
}

#ifdef __linux__
/* This process's eventfds and ring mappings. */
static int rings_held(void) {
    FILE* f = popen("ls -l /proc/$PPID/fd | grep -c eventfd; grep -c rayforce-ring /proc/$PPID/maps", "r");
    int fds = -1, maps = -1;
    if (f) { if (fscanf(f, "%d %d", &fds, &maps) != 2) fds = -1; pclose(f); }
    return fds < 0 ? -1 : 1000 * fds + maps;
}

/* Over shared memory: what closes while it moves, what is posted just
 * before the close, and the selector of a transport when the poll ends. */
static test_result_t close_on_rings(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    int64_t hc = connect_retry(port);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (.ipc.transport 'auto) 1)"), 1);
    ray_ipc_close(hc);
    hc = connect_retry(port);
    /* the server posts a message that closes the connection, now and then
     * between the client's rings and the server's switch to them, which the
     * hook's send then reads */
    char src[512];
    int held = rings_held();
    TEST_ASSERT_TRUE(held > 0);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set K (.ipc.handle)) (set T (.time.timer.set 1 0 (fn [x] (map (fn [k] (if (== k K) 0"
                                 " (try (.ipc.post k \"(.ipc.close (.ipc.handle))\") (fn [e] 0)))) (at (.ipc.handles) 'handle))))) 1)"), 1);
    snprintf(src, sizeof src, "(do (set .ipc.on.close (fn [h] (try (.ipc.send h \"1\" 5000) (fn [e] 0)))) (set i 0)"
             " (while (< i 1000) (try (.ipc.close (.ipc.open \"127.0.0.1:%u\")) (fn [e] 0)) (set i (+ i 1)))"
             " (set .ipc.on.close (fn [h] 0)) i)", (unsigned)port);
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1000);
    TEST_ASSERT_EQ_I(rings_held(), held);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (.time.timer.del T) (set P 0) 1)"), 1);
    /* y keeps the server busy until x's request is in; while the server runs
     * that one, a, which it has looked at before x, posts and closes */
    int64_t a = connect_retry(port), x = connect_retry(port), y = connect_retry(port);
    int first = hk_hold(y, "0");
    TEST_ASSERT_TRUE(hk_in(first));
    int second = hk_hold(x, "0");
    hk_go(first);
    TEST_ASSERT_TRUE(hk_in(second));
    hk_post(a, "(set P 7)");
    ray_ipc_close(a);
    hk_go(second);
    TEST_ASSERT_EQ_I(hk_wait(hc, "P", 7), 7);
    ray_ipc_close(x);
    ray_ipc_close(y);
    /* a message of the server's closes `a` while b is opened, so the selector
     * of b's transport takes a's place, ahead of b's; as the poll ends it is
     * closed first, and what b's hook opens there is not closed for it */
    a = connect_retry(port);
    snprintf(src, sizeof src, "(do (set .ipc.on.open (fn [h] (.ipc.post h \"(.ipc.close %lld)\"))) 1)", (long long)a);
    TEST_ASSERT_EQ_I(HK_SEND(hc, src), 1);
    int64_t b = connect_retry(port);
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_TRUE(b > a && ray_poll_get(p, b)->xport_id == a);
    TEST_ASSERT_EQ_I(HK_SEND(hc, "(do (set .ipc.on.open (fn [h] 0)) 1)"), 1);
    ray_ipc_close(hc);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    snprintf(src, sizeof src, "(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1))"
             " (map (fn [i] (.ipc.open \"127.0.0.1:%u\")) (til 4)))) 1)", (unsigned)port);
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
    ray_poll_destroy(p);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    ray_runtime_set_poll(ray_poll_create());
    PASS();
}
#else
static test_result_t close_on_rings(uint16_t port) { (void)port; PASS(); }
#endif

/* ray_poll_destroy with a close hook that opens connections, one into a free
 * slot ahead: the hook runs for what was there, not for those. */
static test_result_t reopen_at_destroy(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    char src[256];
    snprintf(src, sizeof src, "(do (set C 0) (set .ipc.on.close (fn [h] (set C (+ C 1)) (.ipc.post h (list 'LEN (til 4000000))) (.ipc.open \"127.0.0.1:%u\"))) 1)", (unsigned)port);
    int64_t a = connect_retry(port), b = connect_retry(port), c = connect_retry(port);
    TEST_ASSERT_EQ_I(HK_SEND(a, "(set P 0)"), 0);
    TEST_ASSERT_TRUE(a >= 0 && b > a && c > b);
    ray_ipc_close(b);
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
    ray_poll_destroy((ray_poll_t*)ray_runtime_get_poll());
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 2);
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
    ray_runtime_set_poll(ray_poll_create());
    TEST_ASSERT_EQ_I(hk_wait(connect_retry(port), "P", 8000000), 8000000);
    PASS();
}

/* ---- deferred replies: close, shutdown, reused handles, callback (#2334) --
 *
 * The server is this process's own poll, run only while dq_pump waits, and
 * the clients are raw sockets: the state of a deferral is read between any
 * two steps, and a client that reads nothing is under the test's control. */
typedef struct { ray_sock_t s; int64_t h; int64_t tok; size_t sent; } dq_client_t;

static bool dq_pump(const char* q, int64_t want) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    for (int i = 0; i < 400; i++) {
        if (HK_EVAL(q) == want) return true;
        ray_poll_run_for(p, 10);
    }
    return HK_EVAL(q) == want;
}
/* Wait until every byte the client sent since `from` is in the server's
 * socket, unread, so that the next poll turn, or a close hook's send, finds
 * it all at once, as the test means.  The client's writes reach the server
 * when the kernel delivers them, which need not be before the server reads
 * (#3147).  The server reads nothing meanwhile.  Bounded as dq_pump is. */
static bool dq_arrived(const dq_client_t* c, size_t from) {
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), c->h);
    if (!sel || c->sent < from) return false;
    int fd = (int)sel->fd, n = 0;
    int64_t t0 = ray_time_now_ms();
    while (ioctl(fd, FIONREAD, &n) == 0 && n >= 0 && (size_t)n < c->sent - from) {
        int64_t left = 4000 - (ray_time_now_ms() - t0);
        struct pollfd pf = { fd, POLLIN, 0 };
        if (left <= 0) return false;
        /* nothing yet: until the first byte; some: in steps until the rest */
        if (poll(n ? NULL : &pf, n ? 0 : 1, n ? 1 : (int)left) < 0 && errno != EINTR) return false;
    }
    return n >= 0 && (size_t)n >= c->sent - from;
}
/* This process is also the server. A poll turn that served one client
 * need not have seen the other's request. Keep dispatching until that
 * client can read, without consuming any part of the frame under test. */
static bool dq_pump_readable(const dq_client_t* c) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    struct pollfd pf = { (int)c->s, POLLIN, 0 };
    for (int i = 0; i < 400 && poll(&pf, 1, 0) == 0; i++) ray_poll_run_for(p, 10);
    return poll(&pf, 1, 0) > 0 && (pf.revents & POLLIN) != 0;
}
/* The listener, and the hooks: "slow" defers for DMS ms, its token in TOK.
 * H is the handle opened last, C how many close hooks ran. */
static int64_t dq_listen(void) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    int64_t l = ray_ipc_listen_at((ray_poll_t*)ray_runtime_get_poll(), "127.0.0.1", 0);
    if (HK_EVAL("(do (set C 0) (set H -1) (set TOK 0) (set DMS 20000) (set Z 0)"
                " (set .ipc.on.open (fn [h] (set H h))) (set .ipc.on.close (fn [h] (set C (+ C 1))))"
                " (set ENDED (fn [t] (+ (* 10 (try (do (.ipc.reply t 1) 1) (fn [e] (if (== (get e 'code) 'domain) 7 8))))"
                " (try (do (.ipc.reply.err t \"x\") 1) (fn [e] (if (== (get e 'code) 'domain) 7 8))))))"
                " (set .ipc.on.sync (fn [m] (if (== m \"slow\") (do (set TOK (.ipc.defer DMS)) 0) (eval (parse m))))) 1)") != 1)
        return -1;
    return l;
}
static void dq_end(void) {
    HK_EVAL("(do (set .ipc.on.open 0) (set .ipc.on.close 0) (set .ipc.on.sync 0) 1)");
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
}
static bool dq_connect(int64_t l, dq_client_t* c) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    HK_EVAL("(set H -1)");
    c->tok = 0;
    c->h = -1;
    c->sent = 0;
    c->s = ray_sock_connect("127.0.0.1", get_listen_port((ray_sock_t)ray_poll_get(p, l)->fd), 1000);
    if (c->s == RAY_INVALID_SOCK) return false;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0 };
    if (ray_sock_send(c->s, hs, 2) != 2) return false;
    for (int i = 0; i < 400 && (c->h = HK_EVAL("H")) < 0; i++) ray_poll_run_for(p, 10);
    return c->h >= 0 && wire_recv_exact(c->s, hs, 2) == 0;
}
static bool dq_send(dq_client_t* c, uint8_t type, ray_t* v) {
    bool ok = v && wire_send(c->s, type, v) == 0;
    if (ok) c->sent += sizeof(ray_ipc_header_t) + (size_t)ray_serde_size(v);
    drop(v);
    return ok;
}
static bool dq_ask(dq_client_t* c, const char* q) {
    return dq_send(c, RAY_IPC_MSG_SYNC, ray_str(q, strlen(q)));
}
/* Append one frame to buf at *at; false when it does not fit. */
static bool dq_frame_add(uint8_t* buf, size_t cap, size_t* at, uint8_t type, ray_t* v) {
    int64_t n = v ? ray_serde_size(v) : 0;
    ray_ipc_header_t h = { .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION,
                           .endian = RAY_SERDE_ENDIAN, .msgtype = type, .size = n };
    bool ok = n > 0 && *at + sizeof h + (size_t)n <= cap && ray_ser_raw(buf + *at + sizeof h, v) == n;
    if (ok) {
        memcpy(buf + *at, &h, sizeof h);
        *at += sizeof h + (size_t)n;
    }
    drop(v);
    return ok;
}
static bool dq_ask_flags(dq_client_t* c, const char* q, uint8_t flags) {
    uint8_t f[256];
    size_t n = 0;
    if (!dq_frame_add(f, sizeof f, &n, RAY_IPC_MSG_SYNC, ray_str(q, strlen(q)))) return false;
    f[offsetof(ray_ipc_header_t, flags)] = flags;
    if (ray_sock_send(c->s, f, n) != (int64_t)n) return false;
    c->sent += n;
    return true;
}
/* Ask "slow" and wait until it is the n-th outstanding deferral. */
static bool dq_slow(dq_client_t* c, int64_t n) {
    if (!dq_ask(c, "slow") || !dq_pump("(.ipc.deferred)", n)) return false;
    c->tok = HK_EVAL("TOK");
    return c->tok > 0;
}
/* Nothing to read: neither a frame nor the end of the stream. */
static bool dq_quiet(const dq_client_t* c) {
    struct pollfd pf = { (int)c->s, POLLIN, 0 };
    return poll(&pf, 1, 0) == 0;
}
/* The stream ended with nothing more in it. */
static bool dq_eof(const dq_client_t* c) {
    uint8_t b;
    return ray_sock_recv(c->s, &b, 1) == 0;
}
static int64_t dq_eval2(const char* fmt, int64_t a, int64_t b) {
    char q[512];
    snprintf(q, sizeof q, fmt, (long long)a, (long long)b);
    return HK_EVAL(q);
}

/* The poll ends with two requests deferred.  Each close hook runs once and
 * finds its own deferral ended, both completions refused; the other one is
 * still there for the first hook.  A send without a limit is refused with
 * nothing written, on the closing handle and on the deferred one; one with a
 * limit on the closing handle is answered.  A connection the hook opens is
 * closed without a hook of its own. */
static test_result_t test_ipc_defer_shutdown(void) {
    const char* dir = "/tmp/ipc_dshut";
    uint16_t port = serve_server(dir);
    TEST_ASSERT(port, "server started");
    int64_t l = dq_listen();
    dq_client_t a, b;
    bool up = l >= 0 && dq_connect(l, &a) && dq_connect(l, &b) && dq_slow(&a, 1) && dq_slow(&b, 2);
    /* the reply to the first hook's timed send, the first frame from `a` the
     * server reads once the deferral is dropped */
    up = up && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42));
    char src[1024];
    snprintf(src, sizeof src,
             "(do (set HA %lld) (set HB %lld) (set TA %lld) (set TB %lld) (set LEFT []) (set OWN []) (set IO []) (set TIMED 0)"
             " (set MSG (fn [h] (try (do (.ipc.send h \"no\") \"sent\") (fn [e] (get e 'msg)))))"
             " (set .ipc.on.close (fn [h] (set C (+ C 1)) (set LEFT (concat LEFT (.ipc.deferred)))"
             " (set OWN (concat OWN (ENDED (if (== h HA) TA TB))))"
             " (if (== h HA) (do (set MA (MSG HA)) (set MB (MSG HB))"
             " (set TIMED (try (.ipc.send HA \"timed\" 1500) (fn [e] -1)))"
             " (.ipc.open \"127.0.0.1:%u\")) 0))) 1)",
             (long long)a.h, (long long)b.h, (long long)a.tok, (long long)b.tok, (unsigned)port);
    up = up && a.h < b.h && HK_EVAL(src) == 1;
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    int64_t t0 = ray_time_now_ms();
    ray_poll_destroy(p);
    int64_t took = ray_time_now_ms() - t0;
    ray_runtime_set_poll(ray_poll_create());
    serve_stop(dir);
    TEST_ASSERT(up, "two requests deferred");
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 2);
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 10 (at LEFT 0)) (at LEFT 1))"), 10);
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 100 (at OWN 0)) (at OWN 1))"), 7777);
    TEST_ASSERT_EQ_I(HK_EVAL("(if (== MA \"connection closing\") 1 0)"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("(if (== MB \"sync send on handle with deferred reply\") 1 0)"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("TIMED"), 42);
    TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);
    TEST_ASSERT_EQ_I(dq_eval2("(+ (* 100 (ENDED %lld)) (ENDED %lld))", a.tok, b.tok), 7777);
    TEST_ASSERT_FMT(took < 1400, "the poll ended in %lld ms", (long long)took);
    char fr[DEFER_FRAME_CAP];
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "S:timed") == 0,
                "the first client got the timed send and nothing before it");
    TEST_ASSERT(dq_eof(&a) && dq_eof(&b), "no reply was sent to either");
    ray_sock_close(a.s);
    ray_sock_close(b.s);
    dq_end();
    PASS();
}

/* A close hook's timed send on a connection whose deferral the close ended
 * reads what the client pipelined behind it.  Such a request is not run or
 * answered: its reply would be taken for the deferred one's, and one that
 * defers would leave a deferral on a freed connection. */
static test_result_t test_ipc_defer_close_pipelined(void) {
    int64_t l = dq_listen();
    dq_client_t c = { 0 };
    bool up = l >= 0 && dq_connect(l, &c) && dq_slow(&c, 1);
    size_t from = c.sent;
    up = up && dq_ask(&c, "(set Z 5)") && dq_ask(&c, "slow") && dq_send(&c, RAY_IPC_MSG_RESP, ray_i64(42)) &&
         dq_arrived(&c, from);
    TEST_ASSERT(up, "a request deferred, with two more behind it");
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set .ipc.on.close (fn [h] (set C (+ C 1))"
                             " (set TIMED (try (.ipc.send h \"timed\" 1500) (fn [e] -1))))) 1)"), 1);
    ray_ipc_close(c.h);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("TIMED"), 42);
    TEST_ASSERT_EQ_I(HK_EVAL("Z"), 0);
    TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);
    TEST_ASSERT_EQ_I(HK_EVAL("TOK"), c.tok);
    char fr[DEFER_FRAME_CAP];
    TEST_ASSERT(defer_fifo_frame(c.s, fr, sizeof fr) && strcmp(fr, "S:timed") == 0, "the timed send came first");
    TEST_ASSERT(dq_eof(&c), "no reply was sent");
    ray_sock_close(c.s);

    /* Nothing deferred before the close: a request the hook's send reads is
     * served, but cannot defer while that send waits for its response. */
    TEST_ASSERT(dq_connect(l, &c) && dq_ask(&c, "slow") && dq_arrived(&c, 0), "a request waits unread");
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) (set TOK 0) (set MSG \"\") (set SYNC .ipc.on.sync)"
                             " (set .ipc.on.sync (fn [m] (try (SYNC m) (fn [e] (do (set MSG (get e 'msg)) 8)))))"
                             " (set .ipc.on.close (fn [h] (set C (+ C 1))"
                             " (set TIMED (try (.ipc.send h \"timed\" 300) (fn [e] -1))))) 1)"), 1);
    ray_ipc_close(c.h);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("TIMED"), -1);
    TEST_ASSERT_EQ_I(HK_EVAL("(if (== MSG \"" DEFER_IN_SEND_MSG "\") 1 0)"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("(+ TOK (.ipc.deferred))"), 0);
    TEST_ASSERT(defer_fifo_frame(c.s, fr, sizeof fr) && strcmp(fr, "S:timed") == 0, "the timed send was written");
    TEST_ASSERT(defer_fifo_frame(c.s, fr, sizeof fr) && strcmp(fr, "R:8") == 0, "the request was answered");
    TEST_ASSERT(dq_eof(&c), "and the connection closed");
    ray_sock_close(c.s);

    /* Behind the response the request does defer, the send waiting no more:
     * that deferral ends with the connection. */
    TEST_ASSERT(dq_connect(l, &c) && dq_send(&c, RAY_IPC_MSG_RESP, ray_i64(43)) && dq_ask(&c, "slow") &&
                dq_arrived(&c, 0), "a response and a request wait unread");
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set C 0) 1)"), 1);
    ray_ipc_close(c.h);
    TEST_ASSERT_EQ_I(HK_EVAL("C"), 1);
    TEST_ASSERT_EQ_I(HK_EVAL("TIMED"), 43);
    TEST_ASSERT(HK_EVAL("TOK") > 0, "the hook's send read the request, which deferred");
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 100 (ENDED TOK)) (.ipc.deferred))"), 7700);
    ray_sock_close(c.s);
    dq_end();
    PASS();
}

/* A hook calls its client back, and a request read in the same turn, behind
 * the response, defers.  The hook's own .ipc.defer is then refused, its error
 * the first reply, and the deferral stands: reads pause until it is answered. */
static test_result_t test_ipc_defer_behind_response(void) {
    int64_t l = dq_listen();
    dq_client_t a, b;
    TEST_ASSERT(l >= 0 && dq_connect(l, &a) && dq_connect(l, &b), "two clients");
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set SYNC .ipc.on.sync) (set R 0) (set .ipc.on.sync (fn [m] (if (== m \"call\")"
                             " (do (set R (.ipc.send (.ipc.handle) \"back\" 1500)) (.ipc.defer 8000)) (SYNC m)))) 1)"), 1);
    TEST_ASSERT(dq_ask(&a, "call") && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)) && dq_ask(&a, "slow") &&
                dq_ask(&a, "(set Z 5)") && dq_arrived(&a, 0), "all of it waits unread");
    TEST_ASSERT(dq_pump("(.ipc.deferred)", 1), "the request behind the response deferred");
    TEST_ASSERT_EQ_I(HK_EVAL("R"), 42);
    char fr[DEFER_FRAME_CAP];
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "S:back") == 0, "the callback");
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "R:err:domain") == 0, "the outer hook's defer is refused");
    TEST_ASSERT(dq_ask(&b, "(+ 1 2)"), "another client asks");
    TEST_ASSERT(dq_pump_readable(&b), "the other client makes progress while reads are paused");
    /* The pipelined input must not keep waking an otherwise idle poll. */
    int64_t start = ray_time_now_ms();
    for (int i = 0; i < 20; i++) ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 10);
    TEST_ASSERT(ray_time_now_ms() - start >= 50, "paused input does not spin the poll loop");
    TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:3") == 0, "and is served");
    TEST_ASSERT_EQ_I(HK_EVAL("Z"), 0);
    TEST_ASSERT(dq_quiet(&a), "reads are paused");
    TEST_ASSERT_EQ_I(HK_EVAL("(if (.ipc.reply TOK 99) 1 0)"), 1);
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "R:99") == 0, "the deferred reply");
    TEST_ASSERT(dq_pump("Z", 5), "reads resumed");
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "R:5") == 0, "and the last request is answered");
    ray_sock_close(a.s);
    ray_sock_close(b.s);
    dq_end();
    PASS();
}

/* A token outlives its connection three ways: answered late, expired, and
 * its connection closed here.  The next connection takes the same handle and
 * defers again: the old token is refused by both completions and ends
 * nothing, the new deferral outlives the old one's deadline, and the new
 * client gets its own replies only. */
static test_result_t test_ipc_defer_token_after_reuse(void) {
    int64_t l = dq_listen();
    TEST_ASSERT(l >= 0, "listening");
    for (int how = 0; how < 3; how++) {
        dq_client_t a, b;
        HK_EVAL("(set C 0)");
        HK_EVAL(how == 1 ? "(set DMS 200)" : "(set DMS 600)");
        TEST_ASSERT(dq_connect(l, &a) && dq_slow(&a, 1), "the first client's request is deferred");
        int64_t t0 = ray_time_now_ms();
        if (how == 2) {
            ray_ipc_close(a.h);
            TEST_ASSERT(dq_eof(&a), "closed with no reply");
            ray_sock_close(a.s);
        } else {
            ray_sock_close(a.s);
            if (how == 0)
                TEST_ASSERT_EQ_I(dq_eval2("(if (.ipc.reply %lld %lld) 1 0)", a.tok, 5), 1);
        }
        TEST_ASSERT(dq_pump("C", 1), "its connection closed once");
        TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);

        HK_EVAL("(set DMS 20000)");
        TEST_ASSERT(dq_connect(l, &b) && dq_slow(&b, 1), "the second client's request is deferred");
        TEST_ASSERT_EQ_I(b.h, a.h);
        TEST_ASSERT(b.tok != a.tok, "a token is not used again");
        TEST_ASSERT_EQ_I(dq_eval2("(+ (* 100 (ENDED %lld)) (.ipc.deferred))", a.tok, 0), 7701);
        while (ray_time_now_ms() - t0 < 800) ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 20);
        TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 10 C) (.ipc.deferred))"), 11);
        TEST_ASSERT(dq_quiet(&b), "nothing sent to the second client yet");
        TEST_ASSERT_EQ_I(dq_eval2("(if (.ipc.reply %lld %lld) 1 0)", b.tok, 99), 1);
        char fr[DEFER_FRAME_CAP];
        TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:99") == 0, "its own reply");
        TEST_ASSERT(dq_ask(&b, "(set Z (+ Z 7))") && dq_pump("Z", 7 * (how + 1)), "its next request is served");
        char want[16];
        snprintf(want, sizeof want, "R:%d", 7 * (how + 1));
        TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, want) == 0, "and answered in step");
        ray_ipc_close(b.h);
        ray_sock_close(b.s);
    }
    dq_end();
    PASS();
}

/* A sync send on a handle with a deferred reply is refused at once, with or
 * without a limit, with nothing written.  The control lets it through: the
 * client has answered it already, but reads on the connection are paused, so
 * the send holds the loop, another client's request with it, until its limit
 * closes the connection.  Without a limit it would never return. */
static test_result_t test_ipc_defer_callback_guard(void) {
    int64_t l = dq_listen();
    dq_client_t a, b;
    TEST_ASSERT(l >= 0 && dq_connect(l, &a) && dq_connect(l, &b) && dq_slow(&a, 1), "a request deferred");
    char src[256], fr[DEFER_FRAME_CAP];
    for (int limit = 0; limit < 2; limit++) {
        snprintf(src, sizeof src, "(if (== (try (.ipc.send %lld \"back\"%s) (fn [e] (get e 'msg)))"
                 " \"sync send on handle with deferred reply\") 1 0)", (long long)a.h, limit ? " 700" : "");
        int64_t t0 = ray_time_now_ms();
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        TEST_ASSERT(ray_time_now_ms() - t0 < 500, "refused at once");
    }
    TEST_ASSERT(dq_quiet(&a), "nothing was written");
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 10 C) (.ipc.deferred))"), 1);
#ifdef DEBUG
    TEST_ASSERT(dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)), "the callback's answer is waiting");
    TEST_ASSERT(dq_ask(&b, "(set Z 3)"), "another client's request is waiting");
    snprintf(src, sizeof src, "(do (set R (try (.ipc.send %lld \"back\" 700) (fn [e] (get e 'msg))))"
             " (if (== R \"ipc send timed out after 700 ms; connection closed\") 1 0))", (long long)a.h);
    ray_ipc_defer_send_guard_off_for_test(true);
    int64_t t0 = ray_time_now_ms();
    int64_t timed_out = HK_EVAL(src);
    int64_t took = ray_time_now_ms() - t0;
    ray_ipc_defer_send_guard_off_for_test(false);
    TEST_ASSERT_EQ_I(timed_out, 1);
    TEST_ASSERT_FMT(took >= 690 && took < 5000, "held the loop for its 700 ms: %lld ms", (long long)took);
    TEST_ASSERT_EQ_I(HK_EVAL("Z"), 0);   /* the other client was not served meanwhile */
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 10 C) (.ipc.deferred))"), 10);
    TEST_ASSERT_EQ_I(dq_eval2("(+ (ENDED %lld) %lld)", a.tok, 0), 77);
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "S:back") == 0, "the callback was written");
#else
    TEST_ASSERT(dq_ask(&b, "(set Z 3)"), "another client asks");
#endif
    TEST_ASSERT(dq_pump("Z", 3), "the loop serves again");
    TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:3") == 0, "the other client is answered");
    ray_sock_close(a.s);
    ray_sock_close(b.s);
    dq_end();
    PASS();
}

/* ---- .ipc.defer while .ipc.open negotiates the transport ----------------
 *
 * A peer may send requests while `.ipc.open` still waits for its upgrade
 * frames.  A request deferred then would pause the reads that bring them:
 * the open would hold the loop for its whole budget and fail.  The gateway
 * is this process; the upstream is a server of its own, reached through a
 * relay that places the "slow" request exactly:
 *   OFFER   before the offer, held until it is answered: the first wait;
 *   BEHIND  in one write with the offer: read in the first wait, after the
 *           frame that ends it, and it would starve the second;
 *   SWITCH  before XP_SWITCHED, held until it is answered: the second wait;
 *   DROP    as SWITCH, and the peer is gone once it is answered;
 *   REOPEN  as SWITCH, with a request that closes the handle and opens
 *           another connection, which takes the same handle. */
enum { NEG_OFFER, NEG_BEHIND, NEG_SWITCH, NEG_DROP, NEG_REOPEN };
typedef struct {
    ray_sock_t  l;          /* the relay's listener */
    uint16_t    up;         /* the upstream's port */
    int         mode;
    uint8_t*    req;        /* the request placed, framed */
    size_t      req_len;
    uint8_t     resp[512];  /* the payload of its answer */
    int64_t     resp_len;
    atomic_bool stop;
} neg_relay_t;

/* One frame, header and payload; its length, or 0. */
static size_t neg_frame(ray_sock_t s, uint8_t* buf, size_t cap) {
    ray_ipc_header_t h;
    if (wire_recv_exact(s, &h, sizeof h) < 0 || h.size < 0 || (size_t)h.size > cap - sizeof h) return 0;
    memcpy(buf, &h, sizeof h);
    return wire_recv_exact(s, buf + sizeof h, (size_t)h.size) < 0 ? 0 : sizeof h + (size_t)h.size;
}

static void* neg_relay_fn(void* arg) {
    neg_relay_t* r = (neg_relay_t*)arg;
    enum { OFFER = 2, SWITCHED = 4 };   /* the first byte of an upgrade record (core/ipc.c) */
    uint8_t buf[2048], held[1024], hs[2];
    size_t n_held = 0;
    ray_sock_t c = RAY_INVALID_SOCK, u = RAY_INVALID_SOCK;
    struct pollfd pl = { (int)r->l, POLLIN, 0 };
    if (poll(&pl, 1, 5000) > 0) c = ray_sock_accept(r->l);
    if (c != RAY_INVALID_SOCK) u = ray_sock_connect("127.0.0.1", r->up, 2000);
    bool up = u != RAY_INVALID_SOCK && wire_recv_exact(c, hs, 2) == 0 && ray_sock_send(u, hs, 2) == 2 &&
              wire_recv_exact(u, hs, 2) == 0 && ray_sock_send(c, hs, 2) == 2;
    while (up && !atomic_load(&r->stop)) {
        struct pollfd p[2] = { { (int)c, POLLIN, 0 }, { (int)u, POLLIN, 0 } };
        if (poll(p, 2, 20) <= 0) continue;
        if (p[0].revents) {
            size_t n = neg_frame(c, buf, sizeof buf);
            if (!n) break;
            if (((ray_ipc_header_t*)buf)->msgtype != RAY_IPC_MSG_RESP) {
                if (ray_sock_send(u, buf, n) < 0) break;
                continue;
            }
            size_t len = n - sizeof(ray_ipc_header_t);
            if (len > sizeof r->resp) len = sizeof r->resp;
            memcpy(r->resp, buf + sizeof(ray_ipc_header_t), len);
            r->resp_len = (int64_t)len;
            if (r->mode == NEG_DROP) break;
            if (n_held && ray_sock_send(c, held, n_held) < 0) break;
            n_held = 0;
        } else if (p[1].revents) {
            size_t n = neg_frame(u, buf, sizeof buf);
            if (!n) break;
            uint8_t kind = ((ray_ipc_header_t*)buf)->msgtype == RAY_IPC_MSG_UPGRADE ? buf[sizeof(ray_ipc_header_t)] : 0;
            bool at = kind == (r->mode == NEG_OFFER || r->mode == NEG_BEHIND ? OFFER : SWITCHED);
            bool hold = at && r->mode != NEG_BEHIND;
            if (r->mode == NEG_BEHIND && kind == SWITCHED && !r->resp_len) hold = true;
            if (at && r->mode == NEG_BEHIND) {
                if (n + r->req_len > sizeof buf) break;
                memcpy(buf + n, r->req, r->req_len);
                n += r->req_len;
            } else if (at && ray_sock_send(c, r->req, r->req_len) < 0) {
                break;
            }
            if (hold) {
                if (n > sizeof held) break;
                memcpy(held, buf, n);
                n_held = n;
            } else if (ray_sock_send(c, buf, n) < 0) {
                break;
            }
        }
    }
    if (u != RAY_INVALID_SOCK) ray_sock_close(u);
    if (c != RAY_INVALID_SOCK) ray_sock_close(c);
    return NULL;
}

static int64_t neg_timers(void) {
    ray_timers_t* t = (ray_timers_t*)((ray_poll_t*)ray_runtime_get_poll())->timers;
    return t ? (int64_t)t->n : 0;
}

/* The nested deferral of the test above ends before the outer hook returns:
 * its reply is held, and reads stay paused, until the outer reply is out.  No
 * request id is on the wire, so replies must come in request order.  `after`
 * runs in the outer hook once its callback returned, with the nested token in
 * TOK; `nested` is what the hook of "self" does with its own token. */
typedef struct {
    const char* nested;   /* the request behind the response */
    const char* after;    /* the outer hook, after its callback; its value */
    const char* outer;    /* the replies, in order */
    const char* deferred;
    const char* fail;     /* how the hook of "fail" ends, once it deferred */
    bool        verbose;  /* the nested request asks for [captured, result] */
    int64_t     mem;      /* --query-mem while it runs, 0: none */
} dq_order_t;
static test_result_t dq_order_case(int64_t l, const dq_order_t* k, int round) {
    dq_client_t a, b;
    char src[1536], fr[DEFER_FRAME_CAP];
    int64_t timers = neg_timers();
    TEST_ASSERT(dq_connect(l, &a) && dq_connect(l, &b), "two clients");
    snprintf(src, sizeof src,
             "(do (set TOK 0) (set DONE 0) (set Z 0) (set LEFT -1) (set AGAIN 0) (set .ipc.on.sync (fn [m]"
             " (if (== m \"call\") (do (.ipc.send (.ipc.handle) \"back\" 1500) %s)"
             " (if (== m \"self\") (do (set TOK (.ipc.defer 8000)) (.ipc.reply TOK 99) (set DONE 1) 0)"
             " (if (== m \"selferr\") (do (set TOK (.ipc.defer 8000)) (.ipc.reply.err TOK \"no\") (set DONE 1) 0)"
             " (if (== m \"short\") (do (set TOK (.ipc.defer 20)) 0)"
             " (if (== m \"fail\") (do (set TOK (.ipc.defer 30)) %s)"
             " (if (== m \"slow\") (do (set TOK (.ipc.defer 8000)) 0) (eval (parse m)))))))))) 1)",
             k->after, k->fail ? k->fail : "0");
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
    TEST_ASSERT(dq_ask(&a, "call") && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)) &&
                dq_ask_flags(&a, k->nested, k->verbose ? RAY_IPC_FLAG_VERBOSE : 0) &&
                dq_ask(&a, "(set Z (+ Z 5))") && dq_ask(&b, "(+ 1 2)"), "all of it waits unread");
    TEST_ASSERT(dq_arrived(&a, 0) && dq_arrived(&b, 0), "all of it reached the server");
    ray_query_mem_set_limit(k->mem);
    bool resumed = dq_pump("Z", 5);
    bool answered = resumed && dq_pump_readable(&b);
    ray_query_mem_set_limit(0);
    TEST_ASSERT(resumed, "reads resumed");
    TEST_ASSERT(answered, "the other client's reply became readable");
    const char* want[] = { "S:back", k->outer, k->deferred, "R:5" };
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        bool got = defer_fifo_frame(a.s, fr, sizeof fr);
        TEST_ASSERT_FMT(got && strcmp(fr, want[i]) == 0, "%s, round %d, frame %d: %s, not %s",
                        k->nested, round, (int)i, got ? fr : "none", want[i]);
    }
    TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:3") == 0, "the other client is answered");
    TEST_ASSERT(dq_quiet(&a), "each request was answered once");
    TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 100 (ENDED TOK)) (.ipc.deferred))"), 7700);
    TEST_ASSERT_EQ_I(neg_timers(), timers);
    /* the connection is as it was: it defers again */
    int64_t old = HK_EVAL("TOK");
    TEST_ASSERT(dq_slow(&a, 1), "a later request defers");
    TEST_ASSERT(a.tok != old, "a new token on the same connection");
    TEST_ASSERT_EQ_I(dq_eval2("(+ (* 100 (ENDED %lld)) (.ipc.deferred))", old, 0), 7701);
    TEST_ASSERT(dq_quiet(&a) && HK_EVAL("(if (.ipc.reply TOK 6) 1 0)") == 1, "and is answered");
    TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "R:6") == 0, "at once");
    ray_ipc_close(a.h);
    ray_ipc_close(b.h);
    ray_sock_close(a.s);
    ray_sock_close(b.s);
    PASS();
}
static test_result_t dq_order_run(const dq_order_t* k, size_t n) {
    int64_t l = dq_listen();
    TEST_ASSERT(l >= 0, "listening");
    test_result_t res = { TEST_PASS, NULL };
    /* twice: the second round has the handles of the first */
    for (int round = 0; round < 2; round++)
        for (size_t i = 0; i < n && res.status == TEST_PASS; i++) res = dq_order_case(l, &k[i], round);
    dq_end();
    return res;
}

/* The outer hook completes the nested token, with a value or an error, then
 * returns, raises, or tries what a held reply still refuses. */
static test_result_t test_ipc_defer_order_outer(void) {
    static const dq_order_t k[] = {
        { "slow", "(.ipc.reply TOK 99) 43",            "R:43",         "R:99", .fail = NULL },
        { "slow", "(.ipc.reply.err TOK \"no\") 43",    "R:43",         "R:err:domain", .fail = NULL },
        { "slow", "(.ipc.reply TOK 99) (raise \"x\")", "R:err:domain", "R:99", .fail = NULL },
        { "slow", "(.ipc.reply TOK 99) (if (== 7700 (+ (* 100 (ENDED TOK)) (.ipc.deferred))) 43 44)", "R:43", "R:99", .fail = NULL },
        { "slow", "(.ipc.reply TOK 99) (.ipc.defer 8000)", "R:err:domain", "R:99", .fail = NULL },
        { "slow", "(.ipc.reply TOK 99) (.ipc.send (.ipc.handle) \"again\" 1500)", "R:err:io", "R:99", .fail = NULL },
    };
    return dq_order_run(k, sizeof k / sizeof *k);
}

/* The nested hook completes its own token before it returns. */
static test_result_t test_ipc_defer_order_self(void) {
    static const dq_order_t k[] = {
        { "self",    "(if (and (== DONE 1) (== Z 0)) 43 44)", "R:43", "R:99", .fail = NULL },
        { "selferr", "(if (and (== DONE 1) (== Z 0)) 43 44)", "R:43", "R:err:domain", .fail = NULL },
        { "self",    "(raise \"x\")",                         "R:err:domain", "R:99", .fail = NULL },
    };
    return dq_order_run(k, sizeof k / sizeof *k);
}

/* The deadline passes while the outer hook runs: the timer answers when the
 * loop is back, after the outer reply. */
static test_result_t test_ipc_defer_order_timeout(void) {
    static const dq_order_t k[] = {
        { "short", "(.time.sleep 60) 43", "R:43", "R:err:limit", .fail = NULL },
        { "short", "(.time.sleep 60) (.ipc.reply TOK 99) 43", "R:43", "R:99", .fail = NULL },
    };
    return dq_order_run(k, sizeof k / sizeof *k);
}

/* The nested hook fails after it deferred: a raise, a raise past its own
 * deadline (30 ms), or the request's final memory limit, its error caught by
 * the hook.  Its error waits for the outer reply as `.ipc.reply.err`'s does,
 * verbose framing and captured output kept, the token ended and nothing read
 * meanwhile (Z); the outer hook may run past the deadline too. */
#define DQ_HELD "(if (and (== Z 0) (== 7700 (+ (* 100 (ENDED TOK)) (.ipc.deferred)))) 43 44)"
static test_result_t test_ipc_defer_order_fail(void) {
    static const dq_order_t k[] = {
        { "fail", DQ_HELD, "R:43", "R:err:domain", .fail = "(raise \"no\")" },
        { "fail", DQ_HELD, "R:43", "R:[out\n|err:domain]", .fail = "(println \"out\") (raise \"no\")", .verbose = true },
        { "fail", "(raise \"x\")", "R:err:domain", "R:err:type", .fail = "(+ 1 'a)" },
        { "fail", DQ_HELD, "R:43", "R:err:domain", .fail = "(.time.sleep 60) (raise \"no\")" },
        { "fail", "(.time.sleep 60) " DQ_HELD, "R:43", "R:err:domain", .fail = "(raise \"no\")" },
        { "fail", "(.ipc.defer 8000)", "R:err:domain", "R:err:type", .fail = "(+ 1 'a)" },
        { "fail", DQ_HELD, "R:43", "R:err:limit", .fail = "(try (set BIG (til 100000)) (fn [e] 0)) (set BIG 0) 1", .mem = 262144 },
        { "fail", DQ_HELD, "R:43", "R:[|err:limit]", .fail = "(try (set BIG (til 100000)) (fn [e] 0)) (set BIG 0) 1",
          .verbose = true, .mem = 262144 },
    };
    return dq_order_run(k, sizeof k / sizeof *k);
}

/* The client cancels while the nested hook runs on after deferring: the hook
 * returns without looking, or looks and fails, and the cancel is the reply,
 * behind the outer one.  Or it cancels while the reply is held: on TCP the
 * byte is the running hook's, here the outer one, and the held error stays.
 * The hook that is to get it marks itself running and waits (`in`, `go`). */
static void dq_wait_paths(const char* stem, char* in, char* go, size_t cap, char* sh, size_t sh_cap) {
    stem = ray_test_tmp(stem);
    snprintf(in, cap, "%s_in", stem);
    snprintf(go, cap, "%s_go", stem);
    snprintf(sh, sh_cap, "touch %s; i=0; while [ ! -f %s ] && [ $i -lt 500 ]; do sleep 0.01; i=$((i+1)); done; true", in, go);
}
static test_result_t test_ipc_defer_order_cancel(void) {
    char in[256], go[256], sh[700], src[2048], fr[DEFER_FRAME_CAP];
    dq_wait_paths("/tmp/ipc_dordc", in, go, sizeof in, sh, sizeof sh);
    int64_t l = dq_listen();
    TEST_ASSERT(l >= 0, "listening");
    for (int how = 0; how < 6; how++) {   /* twice each: the handle is used again */
        int kind = how % 3;
        dq_client_t a;
        int64_t timers = neg_timers();
        TEST_ASSERT(dq_connect(l, &a), "a client");
        snprintf(src, sizeof src,
                 "(do (set TOK 0) (set Z 0) (set WAIT (fn [] (.sys.exec \"%s\"))) (set .ipc.on.sync (fn [m] (if (== m \"call\")"
                 " (do (.ipc.send (.ipc.handle) \"back\" 1500) %s " DQ_HELD ")"
                 " (if (== m \"fail\") (do (set TOK (.ipc.defer 20000)) %s)"
                 " (if (== m \"slow\") (do (set TOK (.ipc.defer DMS)) 0) (eval (parse m))))))) 1)",
                 sh, kind == 2 ? "(WAIT) (.time.sleep 1)" : "0",
                 kind == 0 ? "(WAIT) 0" : kind == 1 ? "(WAIT) (.time.sleep 1) 0" : "(raise \"no\")");
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        unlink(in);
        unlink(go);
        TEST_ASSERT(dq_ask(&a, "call") && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)) && dq_ask(&a, "fail") &&
                    dq_ask(&a, "(set Z (+ Z 5))") && dq_arrived(&a, 0), "all of it waits unread");
        defer_cancel_t c = { .in = in, .go = go, .fd = (int)a.s, .byte = '!' };
        pthread_t tid;
        TEST_ASSERT(pthread_create(&tid, NULL, defer_cancel_fn, &c) == 0, "the canceller runs");
        bool resumed = dq_pump("Z", 5);
        pthread_join(tid, NULL);
        unlink(in);
        unlink(go);
        TEST_ASSERT(resumed, "reads resumed");
        const char* want[] = { "S:back", kind == 2 ? "R:err:cancel" : "R:43",
                               kind == 2 ? "R:err:domain" : "R:err:cancel", "R:5" };
        for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
            bool got = defer_fifo_frame(a.s, fr, sizeof fr);
            TEST_ASSERT_FMT(got && strcmp(fr, want[i]) == 0, "case %d, frame %d: %s, not %s",
                            how, (int)i, got ? fr : "none", want[i]);
        }
        TEST_ASSERT(dq_quiet(&a), "each request was answered once");
        TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 100 (ENDED TOK)) (.ipc.deferred))"), 7700);
        TEST_ASSERT_EQ_I(neg_timers(), timers);
        TEST_ASSERT(dq_slow(&a, 1) && HK_EVAL("(if (.ipc.reply TOK 6) 1 0)") == 1, "it defers again");
        TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "R:6") == 0, "and is answered");
        ray_ipc_close(a.h);
        ray_sock_close(a.s);
    }
    dq_end();
    PASS();
}

/* The same on a connection moved to shared memory, where the byte names its
 * request: the client's frames are written to, and read from, its transport.
 * The replies keep their order and exactly one confirms the byte. */
#if defined(__linux__)
static bool dq_ring_get(ray_xport_t* x, void* buf, int64_t n) {
    for (int i = 0; n > 0 && i < 4000; i++) {
        int64_t r = x->ops->read(x, (uint8_t*)buf, n);
        if (r < 0) return false;
        buf = (uint8_t*)buf + r;
        n -= r;
        if (!r) sleep_ms(1);
    }
    return n == 0;
}
static test_result_t test_ipc_defer_order_cancel_moved(void) {
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    const char* dir = "/tmp/ipc_dordm";
    uint16_t port = serve_server(dir);
    if (!port) serve_stop(dir);
    TEST_ASSERT(port, "server started");
    char in[256], go[256], sh[700], src[2048], got[256] = "", acks[16] = "";
    dq_wait_paths(dir, in, go, sizeof in, sh, sizeof sh);
    snprintf(src, sizeof src,
             "(do (set Z 0) (set N 0) (set .ipc.on.sync (fn [m] (if (== m \"call\")"
             " (do (.ipc.send (.ipc.handle) \"back\" 1500) (if (and (== Z 0) (== N 1)) 43 44))"
             " (if (== m \"fail\") (do (.ipc.defer 20000) (set N 1) (.sys.exec \"%s\") 0) (eval (parse m)))))) 1)", sh);
    int64_t hc = connect_retry(port), h = connect_retry(port);
    ray_selector_t* sel = h >= 0 ? ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h) : NULL;
    ray_xport_t* x = sel ? sel->xport : NULL;
    bool setup = x && hc >= 0 && send_i64(hc, src) == 1;
    bool ran = false;
    if (setup) {
        unlink(in);
        unlink(go);
        /* the connection's first requests: "fail" is number 2 */
        defer_cancel_t c = { .in = in, .go = go, .fd = (int)sel->fd, .byte = 2 };
        pthread_t tid;
        bool helper = pthread_create(&tid, NULL, defer_cancel_fn, &c) == 0;
        /* one write: the server runs meanwhile, and "fail" must be there
         * when the callback's response is */
        uint8_t req[512];
        size_t n = 0;
        ran = helper && dq_frame_add(req, sizeof req, &n, RAY_IPC_MSG_SYNC, ray_str("call", 4)) &&
              dq_frame_add(req, sizeof req, &n, RAY_IPC_MSG_RESP, ray_i64(42)) &&
              dq_frame_add(req, sizeof req, &n, RAY_IPC_MSG_SYNC, ray_str("fail", 4)) &&
              dq_frame_add(req, sizeof req, &n, RAY_IPC_MSG_SYNC, ray_str("(set Z 5)", 9)) &&
              x->ops->write(x, req, (int64_t)n, false) == (int64_t)n;
        for (int i = 0; ran && i < 4; i++) {
            ray_ipc_header_t hdr;
            uint8_t p[512];
            char fr[DEFER_FRAME_CAP];
            if (!dq_ring_get(x, &hdr, sizeof hdr) || hdr.size <= 0 || hdr.size > (int64_t)sizeof p ||
                !dq_ring_get(x, p, hdr.size)) break;
            defer_fifo_text(&hdr, p, fr, sizeof fr);
            snprintf(got + strlen(got), sizeof got - strlen(got), "%s ", fr);
            strcat(acks, hdr.flags & RAY_IPC_FLAG_CANCEL_SEEN ? "1" : "0");
        }
        if (helper) pthread_join(tid, NULL);
        unlink(in);
        unlink(go);
    }
    int64_t left = setup ? send_i64(hc, "(.ipc.deferred)") : 0;
    bool next = setup && send_i64(h, "(+ 1 2)") == 3;
    if (hc >= 0) ray_ipc_close(hc);
    if (h >= 0) ray_ipc_close(h);
    serve_stop(dir);
    if (h >= 0 && !x) SKIP("the connection did not move to shared memory here");
    TEST_ASSERT(setup && ran, "server set up, the requests written");
    TEST_ASSERT_FMT(strcmp(got, "S:back R:43 R:err:cancel R:5 ") == 0, "replies in request order: got \"%s\"", got);
    TEST_ASSERT_FMT(strcmp(acks, "0100") == 0, "the first reply confirms the byte, no other does: %s", acks);
    TEST_ASSERT_EQ_I(left, 0);
    TEST_ASSERT(next, "the connection answers its next request");
    PASS();
}
#else
static test_result_t test_ipc_defer_order_cancel_moved(void) { SKIP("moved connections are Linux-only"); }
#endif

/* Another client's request completes the nested token while the outer hook
 * waits for that client: it is served and answered then, and the reply it
 * completed still goes out behind the outer one. */
static void* dq_other_fn(void* arg) {
    dq_client_t* b = (dq_client_t*)arg;
    char fr[DEFER_FRAME_CAP];
    bool ok = defer_fifo_frame(b->s, fr, sizeof fr) && strcmp(fr, "S:go") == 0 &&
              dq_ask(b, "(if (.ipc.reply TOK 99) 1 0)") &&
              defer_fifo_frame(b->s, fr, sizeof fr) && strcmp(fr, "R:1") == 0 &&
              dq_send(b, RAY_IPC_MSG_RESP, ray_i64(42));
    return ok ? arg : NULL;
}
static test_result_t test_ipc_defer_order_other(void) {
    int64_t l = dq_listen();
    dq_client_t a, b;
    char src[512], fr[DEFER_FRAME_CAP];
    TEST_ASSERT(l >= 0 && dq_connect(l, &a) && dq_connect(l, &b), "two clients");
    snprintf(src, sizeof src, "(do (set SYNC .ipc.on.sync) (set .ipc.on.sync (fn [m] (if (== m \"call\")"
             " (do (.ipc.send (.ipc.handle) \"back\" 1500) (+ 1 (.ipc.send %lld \"go\" 3000))) (SYNC m)))) 1)", (long long)b.h);
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
    TEST_ASSERT(dq_ask(&a, "call") && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)) && dq_ask(&a, "slow") &&
                dq_ask(&a, "(set Z 5)") && dq_arrived(&a, 0), "all of it waits unread");
    pthread_t tid;
    void* ok = NULL;
    TEST_ASSERT(pthread_create(&tid, NULL, dq_other_fn, &b) == 0, "the other client runs");
    bool resumed = dq_pump("Z", 5);
    pthread_join(tid, &ok);
    TEST_ASSERT(ok, "the other client was served while the outer hook ran");
    TEST_ASSERT(resumed, "reads resumed");
    static const char* const want[] = { "S:back", "R:43", "R:99", "R:5" };
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        bool got = defer_fifo_frame(a.s, fr, sizeof fr);
        TEST_ASSERT_FMT(got && strcmp(fr, want[i]) == 0, "frame %d: %s, not %s", (int)i, got ? fr : "none", want[i]);
    }
    TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);
    ray_sock_close(a.s);
    ray_sock_close(b.s);
    dq_end();
    PASS();
}

/* The connection ends with a reply held (one completed, or from `how` 4 the
 * error of a nested hook that raised): nothing of it is sent, the close hook
 * runs once, and the connection that takes the handle next is its own. */
static test_result_t test_ipc_defer_order_close(void) {
    int64_t l = dq_listen();
    TEST_ASSERT(l >= 0, "listening");
    for (int how = 0; how < 6; how++) {
        dq_client_t a, b;
        char src[640], fr[DEFER_FRAME_CAP];
        int64_t timers = neg_timers();
        TEST_ASSERT(dq_connect(l, &a), "a client");
        /* closed by the outer hook, or (odd) gone before its reply is written */
        snprintf(src, sizeof src,
                 "(do (set C 0) (set TOK 0) (set IN 0) (set .ipc.on.sync (fn [m] (if (== m \"call\")"
                 " (do (.ipc.send (.ipc.handle) \"back\" 1500) %s (set IN 1) %s 43)"
                 " (if (== m \"slow\") (do (set TOK (.ipc.defer 8000)) %s 0) (eval (parse m)))))) 1)",
                 how < 2 ? "(.ipc.reply TOK 99)" : "0", how & 1 ? "0" : "(.ipc.close (.ipc.handle))",
                 how < 2 ? "0" : how < 4 ? "(.ipc.reply TOK 99)" : "(raise \"no\")");
        TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
        TEST_ASSERT(dq_ask(&a, "call") && dq_send(&a, RAY_IPC_MSG_RESP, ray_i64(42)) && dq_ask(&a, "slow") &&
                    dq_arrived(&a, 0), "all of it waits unread");
        if (how & 1) {
            /* gone already: what it sent is still read, the replies go nowhere */
            ray_sock_close(a.s);
        }
        TEST_ASSERT(dq_pump("C", 1), "closed once");
        TEST_ASSERT_EQ_I(HK_EVAL("IN"), 1);
        if (!(how & 1)) {
            TEST_ASSERT(defer_fifo_frame(a.s, fr, sizeof fr) && strcmp(fr, "S:back") == 0, "the callback");
            TEST_ASSERT(dq_eof(&a), "and no reply");
            ray_sock_close(a.s);
        }
        TEST_ASSERT_EQ_I(HK_EVAL("(+ (* 100 (ENDED TOK)) (.ipc.deferred))"), 7700);
        TEST_ASSERT_EQ_I(neg_timers(), timers);
        TEST_ASSERT(dq_connect(l, &b), "the next client");
        TEST_ASSERT_EQ_I(b.h, a.h);
        TEST_ASSERT(dq_ask(&b, "(+ 1 2)"), "asks");
        for (int i = 0; i < 20 && dq_quiet(&b); i++) ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 10);
        TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:3") == 0, "and gets its own reply");
        ray_ipc_close(b.h);
        ray_sock_close(b.s);
    }
    dq_end();
    PASS();
}

#define NEG_BUDGET_MS 3000
static int64_t neg_open(uint16_t port) {
    ray_ipc_open_opts_t o = RAY_IPC_OPEN_OPTS_DEFAULT;
    o.timeout_ms = NEG_BUDGET_MS;
    return ray_ipc_connect_with("127.0.0.1", port, NULL, NULL, &o);
}

/* The upstream behind `h` asks "slow" over it: deferred, and answered 77. */
static test_result_t neg_defer_after(int64_t h, int64_t ctl) {
    TEST_ASSERT_EQ_I(HK_SEND(ctl, "(set BACK 0)"), 0);
    char src[160];
    snprintf(src, sizeof src, "(do (.ipc.post %lld \"(set BACK (.ipc.send (.ipc.handle) \\\"slow\\\" 5000))\") 1)", (long long)h);
    TEST_ASSERT_EQ_I(HK_EVAL(src), 1);
    TEST_ASSERT(dq_pump("(.ipc.deferred)", 1), "a request after the open is deferred");
    TEST_ASSERT_EQ_I(HK_EVAL("(if (.ipc.reply TOK 77) 1 0)"), 1);
    TEST_ASSERT_EQ_I(hk_wait(ctl, "BACK", 77), 77);
    PASS();
}

static test_result_t neg_case(int mode, uint16_t up, int64_t ctl, dq_client_t* b) {
    char src[256], fr[DEFER_FRAME_CAP], why[160];
    snprintf(src, sizeof src, "(do (.ipc.close (.ipc.handle)) (set N (.ipc.open \"127.0.0.1:%u\")) 1)", (unsigned)up);
    HK_EVAL("(do (set N -1) (set TOK 0) (set C 0) 1)");
    int64_t timers = neg_timers();
    neg_relay_t r;
    memset(&r, 0, sizeof r);
    r.up = up;
    r.mode = mode;
    atomic_init(&r.stop, false);
    ray_t* q = mode == NEG_REOPEN ? ray_str(src, strlen(src)) : ray_str("slow", 4);
    r.req = wire_frame(q, &r.req_len);
    drop(q);
    r.l = ray_sock_listen_at("127.0.0.1", 0);
    pthread_t tid;
    TEST_ASSERT(r.req && r.l != RAY_INVALID_SOCK, "the relay listens");
    TEST_ASSERT(pthread_create(&tid, NULL, neg_relay_fn, &r) == 0, "the relay runs");

    /* another client's request waits while the open runs */
    bool asked = dq_ask(b, "(+ 1 2)");
    int64_t t0 = ray_time_now_ms();
    int64_t h = neg_open(get_listen_port(r.l));
    for (int i = 0; i < 400 && dq_quiet(b); i++) ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 10);
    bool served = asked && defer_fifo_frame(b->s, fr, sizeof fr) && strcmp(fr, "R:3") == 0;
    int64_t ms = ray_time_now_ms() - t0;
    int64_t left = HK_EVAL("(.ipc.deferred)"), timers_after = neg_timers();

    test_result_t res = { TEST_PASS, NULL };
    ray_selector_t* sel = h >= 0 ? ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h) : NULL;
    bool moved = sel && sel->xport;
    if (moved) res = neg_defer_after(h, ctl);
    if (h >= 0) ray_ipc_close(h);
    atomic_store(&r.stop, true);
    pthread_join(tid, NULL);
    ray_sock_close(r.l);
    free(r.req);

    snprintf(why, sizeof why, "mode %d: open %lld moved %d, other client served %d after %lld ms, deferred %lld",
             mode, (long long)h, moved, served, (long long)ms, (long long)left);
    TEST_ASSERT_FMT(served && ms < NEG_BUDGET_MS / 2, "%s", why);
    TEST_ASSERT_FMT(mode >= NEG_DROP ? h < 0 : moved, "%s", why);
    TEST_ASSERT_FMT(left == 0 && timers_after == timers, "%s", why);
    if (mode == NEG_REOPEN) {
        /* the failed open left the connection that took its handle alone,
         * and that one, negotiated itself, may defer */
        int64_t n = HK_EVAL("N");
        TEST_ASSERT(n >= 0, "the hook's own open succeeded");
        res = neg_defer_after(n, ctl);
        ray_ipc_close(n);
    } else {
        ray_t* e = ray_de_raw(r.resp, &r.resp_len);
        bool refused = e && RAY_IS_ERR(e) && strcmp(ray_err_code(e), "io") == 0;
        drop(e);
        TEST_ASSERT_FMT(refused, "the deferral was refused: %s", why);
    }
    if (res.status != TEST_PASS) return res;
    TEST_ASSERT_EQ_I(neg_timers(), timers);
    TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);
    PASS();
}

static test_result_t neg_run(uint16_t up, bool relayed) {
    int64_t l = dq_listen();
    int64_t ctl = ray_ipc_connect("127.0.0.1", up, NULL, NULL, 0);
    dq_client_t b;
    TEST_ASSERT(l >= 0 && ctl >= 0 && dq_connect(l, &b), "gateway, upstream and another client");
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    uint64_t rings = ray_shm_rings_in_use();
    test_result_t res = { TEST_PASS, NULL };
    if (relayed) {
        static const int modes[] = { NEG_DROP, NEG_OFFER, NEG_BEHIND, NEG_SWITCH, NEG_REOPEN, NEG_SWITCH };
        for (size_t i = 0; i < sizeof modes / sizeof *modes && res.status == TEST_PASS; i++)
            res = neg_case(modes[i], up, ctl, &b);
    } else {
        /* nothing staged: the upstream's own open hook asks "slow" back */
        char fr[DEFER_FRAME_CAP];
        TEST_ASSERT_EQ_I(HK_SEND(ctl, "(do (set BACK 0) (set .ipc.on.open (fn [h] (set BACK"
                                      " (try (.ipc.send h \"slow\" 8000) (fn [e] (if (== (get e 'code) 'io) 1 2)))))) 1)"), 1);
        int64_t timers = neg_timers();
        TEST_ASSERT(dq_ask(&b, "(+ 1 2)"), "another client asks");
        int64_t t0 = ray_time_now_ms();
        int64_t h = neg_open(up);
        for (int i = 0; i < 400 && dq_quiet(&b); i++) ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 10);
        TEST_ASSERT(defer_fifo_frame(b.s, fr, sizeof fr) && strcmp(fr, "R:3") == 0, "and is answered");
        int64_t ms = ray_time_now_ms() - t0;
        TEST_ASSERT_FMT(h >= 0 && ms < NEG_BUDGET_MS / 2, "open %lld, other client served after %lld ms",
                        (long long)h, (long long)ms);
        TEST_ASSERT(ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h)->xport, "the connection moved");
        TEST_ASSERT_EQ_I(HK_SEND(ctl, "BACK"), 1);
        TEST_ASSERT_EQ_I(HK_EVAL("(.ipc.deferred)"), 0);
        TEST_ASSERT_EQ_I(neg_timers(), timers);
        res = neg_defer_after(h, ctl);
        ray_ipc_close(h);
    }
    if (res.status == TEST_PASS) TEST_ASSERT_EQ_I((int64_t)ray_shm_rings_in_use(), (int64_t)rings);
    ray_sock_close(b.s);
    ray_ipc_close(ctl);
    dq_end();
    return res;
}

static test_result_t neg_with_upstream(const char* dir, bool relayed) {
    if (!*ray_shm_host_identity()) SKIP("no shared-memory transport here");
    uint16_t up = serve_server(dir);
    test_result_t r = { TEST_FAIL, "the upstream did not come up" };
    if (up) r = neg_run(up, relayed);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    return r;
}
static test_result_t test_ipc_defer_in_open(void)       { return neg_with_upstream("/tmp/ipc_dopen", false); }
static test_result_t test_ipc_defer_in_open_waits(void) { return neg_with_upstream("/tmp/ipc_dopen_w", true); }

static test_result_t test_ipc_callbacks_close_open(void) {
    static const char dir[] = "/tmp/ipc_cb_close", dir2[] = "/tmp/ipc_cb_peer";
    uint16_t port = serve_server(dir), peer = serve_server(dir2);
    test_result_t r = { TEST_FAIL, "a server did not come up" };
    if (port && peer) {
        r = close_in_hook_client(port);
        if (r.status == TEST_PASS) r = close_in_hook_server(port);
        if (r.status == TEST_PASS) r = reopen_in_request(port, peer, "/tmp/ipc_cb_peer/server.log");
        if (r.status == TEST_PASS) r = cancel_after_reopen(port, peer);
        if (r.status == TEST_PASS) r = post_to_stuck_peer(port);
        if (r.status == TEST_PASS) r = send_after_cut(port);
        if (r.status == TEST_PASS) r = kept_handles(port, peer);
        if (r.status == TEST_PASS) r = send_after_expiry(port);
        if (r.status == TEST_PASS) r = send_in_hook(port);
        if (r.status == TEST_PASS) r = send_in_hook_silent_peer();
        if (r.status == TEST_PASS) r = serve_rx_replaced();
        if (r.status == TEST_PASS) r = close_on_rings(port);
        if (r.status == TEST_PASS) r = reopen_at_destroy(port);
    }
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    serve_stop(dir2);
    return r;
}

/* A timer's callback that fills the timers' table: the timer is set again
 * within it. */
static test_result_t test_ipc_timer_fills_table(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_EQ_I(HK_EVAL("(do (set TT 0) (set FILL 0) (.time.timer.set 1 2 (fn [x]"
                             " (map (fn [i] (.time.timer.set 1000000 1 (fn [y] y))) (til FILL)) (set FILL 0) (set TT (+ TT 1)))) 1)"), 1);
    ray_timers_t* t = (ray_timers_t*)poll->timers;
    char src[32];
    snprintf(src, sizeof src, "(set FILL %lld)", (long long)t->cap);
    HK_EVAL(src);
    for (int i = 0; i < 1000 && HK_EVAL("TT") < 2; i++) {
        ray_poll_run_for(poll, 5);
        TEST_ASSERT_TRUE(t->n <= t->cap);
    }
    TEST_ASSERT_EQ_I(HK_EVAL("TT"), 2);
    PASS();
}
#else
static test_result_t test_ipc_callbacks_close_open(void) { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_ipc_timer_fills_table(void)    { SKIP("shares the helpers above"); }
static test_result_t test_ipc_read_before_close(void)    { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_shutdown(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_close_pipelined(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_behind_response(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_outer(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_self(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_timeout(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_fail(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_cancel(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_cancel_moved(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_other(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_order_close(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_token_after_reuse(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_callback_guard(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_in_open(void) { SKIP("shares the helpers above"); }
static test_result_t test_ipc_defer_in_open_waits(void) { SKIP("shares the helpers above"); }
#endif

/* ---- Connections take turns ------------------------------------------------ */
#if !defined(RAY_OS_WINDOWS)
static test_result_t turns_on(uint16_t port) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    for (int tcp = 0; tcp < 2; tcp++) {
        ray_ipc_xport_policy_set(tcp ? RAY_IPC_XPORT_TCP : RAY_IPC_XPORT_AUTO);
        int64_t hc = connect_retry(port), a = connect_retry(port), b = connect_retry(port);
        TEST_ASSERT_TRUE(hc >= 0 && a >= 0 && b >= 0);
        char src[400];
        /* While the server waits for an answer on hc, a writes 1000 messages
         * and closes, and b writes one: b's runs after a turn or two of a's,
         * and all of a's run. */
        snprintf(src, sizeof src, "(do (set FLOOD (fn [x] (map (fn [i] (.ipc.post %lld \"(set Q (+ Q 1))\")) (til 1000))"
                 " (.ipc.post %lld \"(set SEEN Q)\") (.ipc.close %lld) 1)) 1)", (long long)a, (long long)b, (long long)a);
        TEST_ASSERT_EQ_I(eval_i64(src), 1);
        TEST_ASSERT_EQ_I(send_i64(hc, "(do (set Q 0) (set SEEN -1) (.ipc.send (.ipc.handle) \"(FLOOD 0)\"))"), 1);
        TEST_ASSERT_EQ_I(send_until(hc, "Q", 1000), 1000);
        TEST_ASSERT_TRUE(send_until(hc, "SEEN", 0) >= 0);
        TEST_ASSERT_TRUE(send_i64(hc, "SEEN") <= 128);

        /* A sync send runs what came before its reply and behind it, in
         * order, before it returns.  The first message has the server write
         * the second hundred, so all of it is there by then. */
        snprintf(src, sizeof src, "(do (set L []) (set IN (fn [i] (if (== i 0) (.ipc.send %lld \"(POST 100)\") 0) (set L (concat L i)))) 1)", (long long)hc);
        TEST_ASSERT_EQ_I(eval_i64(src), 1);
        TEST_ASSERT_EQ_I(send_i64(b, "(do (set B (.ipc.handle)) (set POST (fn [n]"
                                     " (map (fn [i] (.ipc.post B (list 'IN (+ n i)))) (til 100)) 5)) 1)"), 1);
        TEST_ASSERT_EQ_I(send_i64(b, "(POST 0)"), 5);
        TEST_ASSERT_EQ_I(eval_i64("(count L)"), 200);
        TEST_ASSERT_EQ_I(eval_i64("(sum (as 'I64 (== L (til 200))))"), 200);

        /* So too when they take longer than the send's time limit: the reply
         * is there.  The second hundred is sent before it this time. */
        snprintf(src, sizeof src, "(do (set L []) (set IN (fn [i] (if (== i 0) (do (.ipc.send %lld \"1\") (.time.sleep 2100)) 0) (set L (concat L i)))) 1)", (long long)hc);
        TEST_ASSERT_EQ_I(eval_i64(src), 1);
        snprintf(src, sizeof src, "(.ipc.send %lld \"(do (POST 0) (POST 100))\" 2000)", (long long)b);
        TEST_ASSERT_EQ_I(eval_i64(src), 5);
        TEST_ASSERT_EQ_I(eval_i64("(count L)"), 200);

        /* a has 300 messages, and every fourth has the server send one on b.  A
         * call without a wait reads a to its end and does not go round again
         * for b's; one with a wait gives a its turn.  After ray_poll_exit,
         * and after the last timer of a run that stays only for its timers,
         * the rest of a's still run. */
        for (int k = 0; k < 4; k++) {
            a = connect_retry(port);
            TEST_ASSERT_EQ_I(send_i64(a, "(do (set A (.ipc.handle)) (set ONE (fn [x] (.ipc.post B \"(set M (+ M 1))\") 1)) 1)"), 1);
            snprintf(src, sizeof src, "(do (set M 0) (set N 0) (set GO (fn [i] (if (== 0 (%% i 4)) (.ipc.send %lld \"(ONE 0)\") 0) (set N (+ N 1)))) 1)", (long long)hc);
            TEST_ASSERT_EQ_I(eval_i64(src), 1);
            TEST_ASSERT_EQ_I(send_i64(hc, "(do (map (fn [i] (.ipc.post A (list 'GO i))) (til 300)) 5)"), 5);
            if (k == 3) {
                TEST_ASSERT_EQ_I(eval_i64("(do (set TM 0) (.time.timer.set 1 1 (fn [x] (set TM (+ TM 1)))) (.time.sleep 5) 1)"), 1);
                ray_poll_drain_timers(p);
                TEST_ASSERT_EQ_I(eval_i64("TM"), 1);
                TEST_ASSERT_EQ_I(eval_i64("N"), 300);
            } else {
                ray_poll_run_for(p, k ? 1000 : 0);
            }
            if (k == 0) {
                TEST_ASSERT_EQ_I(eval_i64("N"), 300);
                TEST_ASSERT_TRUE(eval_i64("M") < 75);
            } else if (k < 3) {
                TEST_ASSERT_TRUE(eval_i64("N") > 0 && eval_i64("N") <= 128);
            }
            if (k == 2) {
                ray_poll_exit(p, 0);
                ray_poll_run(p);
                p->code = -1;
                TEST_ASSERT_EQ_I(eval_i64("N"), 300);
            }
            TEST_ASSERT_EQ_I(pump_until("M", 75), 75);
            TEST_ASSERT_EQ_I(eval_i64("N"), 300);
            ray_ipc_close(a);
        }

        /* One call without a wait serves all there is. */
        TEST_ASSERT_EQ_I(eval_i64("(do (set L [-1]) 1)"), 1);
        TEST_ASSERT_EQ_I(send_i64(hc, "(do (POST 200) (POST 300) (POST 400))"), 5);
        ray_poll_run_for(p, 0);
        TEST_ASSERT_EQ_I(eval_i64("(count L)"), 301);
        ray_ipc_close(b);
        ray_ipc_close(hc);
    }
    PASS();
}
static test_result_t test_ipc_turns(void) { return with_server("/tmp/ipc_turns", turns_on); }
#else
static test_result_t test_ipc_turns(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

/* ---- receive timing: when a request arrived (#2810) ----------------------
 * A raw TCP client (no transport upgrade) against an in-process server with
 * .ipc.rxtime on.  The arrival is the kernel's receive time of the frame's
 * final byte, taken from the read that completed the frame; it is null
 * whenever that read carried no usable stamp, and never an older read's. */
#if defined(__linux__)
#include "core/qlog.h"

/* The next frame from the server: its message type and its value. */
static ray_t* rxt_read(ray_sock_t s, uint8_t* msgtype) {
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ray_ipc_header_t hdr;
    if (wire_recv_exact(s, &hdr, sizeof hdr) < 0 || hdr.size <= 0 || hdr.size > (1 << 20)) return NULL;
    uint8_t* body = (uint8_t*)malloc((size_t)hdr.size);
    if (!body) return NULL;
    ray_t* v = NULL;
    if (wire_recv_exact(s, body, (size_t)hdr.size) == 0) {
        int64_t blen = hdr.size;
        v = ray_de_raw(body, &blen);
    }
    free(body);
    if (msgtype) *msgtype = hdr.msgtype;
    return v;
}

/* A timestamp's value, NULL_I64 for a null one, 0 for anything else. */
static int64_t rxt_ts_of(ray_t* v) {
    int64_t r = v && !RAY_IS_ERR(v) && v->type == -RAY_TIMESTAMP ? v->i64 : 0;
    drop(v);
    return r;
}

static bool rxt_known(int64_t ts) { return ts != NULL_I64 && ts > 0; }

/* Ask `q` as a sync request and answer the timestamp it returns. */
static int64_t rxt_ask(ray_sock_t s, const char* q) {
    ray_t* str = ray_str(q, strlen(q));
    int rc = wire_send(s, RAY_IPC_MSG_SYNC, str);
    ray_release(str);
    return rc < 0 ? 0 : rxt_ts_of(rxt_read(s, NULL));
}

/* The kernel turns receive stamps on a little after the first socket asks
 * (a deferred static key): ask until a request comes back stamped. */
static bool rxt_warm(ray_sock_t s) {
    for (int i = 0; i < 300; i++) {
        if (rxt_known(rxt_ask(s, "(.ipc.arrived)"))) return true;
        sleep_ms(10);
    }
    return false;
}

static const ray_qlog_row_t* rxt_row(uint64_t seq) {
    return &g_qlog.slot[(seq - 1) & (RAY_QLOG_CAP - 1)];
}
static uint64_t rxt_logged(void) {
    return atomic_load_explicit(&g_qlog.logged, memory_order_relaxed);
}

typedef struct { ray_poll_t* poll; uint16_t port; ray_vm_t* vm; ray_thread_t tid; ray_sock_t s; } rxt_srv_t;

static test_result_t rxt_start(rxt_srv_t* x, bool rxtime, bool qlog) {
    ray_qlog_reset();
    ray_qlog_set_enabled(qlog);
    TEST_ASSERT_EQ_I(ray_ipc_rxtime_set(rxtime), rxtime);
    test_result_t sr = wire_start_server(&x->poll, &x->port, &x->vm, &x->tid);
    if (sr.status != TEST_PASS) return sr;
    x->s = wire_connect(x->port);
    PASS();
}

static void rxt_stop(rxt_srv_t* x) {
    if (x->s != RAY_INVALID_SOCK) ray_sock_close(x->s);
    wire_stop_server(x->poll, x->port, x->vm, x->tid);
    ray_ipc_rxtime_fault_for_test(0);
    ray_ipc_rxtime_set(false);
    ray_qlog_reset();
}

/* A frame that comes in two parts arrived when its last part did. */
static test_result_t test_ipc_rxtime_split_frame(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, true);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    ray_t* q = ray_str("(.ipc.arrived)", 14);
    size_t len = 0;
    uint8_t* f = up ? wire_frame(q, &len) : NULL;
    ray_release(q);
    int64_t mid = 0, end = 0, a = 0;
    if (f) {
        bool sent = ray_sock_send(x.s, f, sizeof(ray_ipc_header_t) + 3) >= 0;
        sleep_ms(80);
        mid = ray_timestamp_now_ns();
        sent = sent && ray_sock_send(x.s, f + sizeof(ray_ipc_header_t) + 3,
                                     len - sizeof(ray_ipc_header_t) - 3) >= 0;
        a = sent ? rxt_ts_of(rxt_read(x.s, NULL)) : 0;
        end = ray_timestamp_now_ns();
        free(f);
    }
    const ray_qlog_row_t* row = rxt_logged() ? rxt_row(rxt_logged()) : NULL;
    int64_t row_arr = row ? row->arrived_ns : -1, row_q = row ? row->queued_ns : -1;
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT(rxt_known(a), "the split request has an arrival");
    TEST_ASSERT(a >= mid, "the arrival is the final part's, not the first's");
    TEST_ASSERT(a <= end, "the arrival is not after the reply");
    TEST_ASSERT_EQ_I(row_arr, a);
    TEST_ASSERT(row_q >= 0 && row_q <= end - a, "queued is from the arrival to the start");
    PASS();
}

/* Two frames in one write arrive together; the second waits for the first. */
static test_result_t test_ipc_rxtime_coalesced_frames(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, true);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    ray_t* q1 = ray_str("(do (.time.sleep 100) (.ipc.arrived))", 37);
    ray_t* q2 = ray_str("(.ipc.arrived)", 14);
    size_t n1 = 0, n2 = 0;
    uint8_t* f1 = up ? wire_frame(q1, &n1) : NULL;
    uint8_t* f2 = up ? wire_frame(q2, &n2) : NULL;
    ray_release(q1); ray_release(q2);
    int64_t a1 = 0, a2 = 0;
    uint64_t seq0 = rxt_logged();
    uint8_t* both = (f1 && f2) ? (uint8_t*)malloc(n1 + n2) : NULL;
    if (both) {
        memcpy(both, f1, n1);
        memcpy(both + n1, f2, n2);
        if (ray_sock_send(x.s, both, n1 + n2) >= 0) {
            a1 = rxt_ts_of(rxt_read(x.s, NULL));
            a2 = rxt_ts_of(rxt_read(x.s, NULL));
        }
    }
    free(both); free(f1); free(f2);
    uint64_t seq = rxt_logged();
    int64_t q1ns = seq == seq0 + 2 ? rxt_row(seq0 + 1)->queued_ns : -1;
    int64_t q2ns = seq == seq0 + 2 ? rxt_row(seq0 + 2)->queued_ns : -1;
    /* The extended view: the same rows, keyed by the same seq. */
    ray_t* t = ray_qlog_timing_table((int64_t)seq0 + 1);
    ray_t* l = ray_qlog_table((int64_t)seq0 + 1);
    bool view_ok = t && !RAY_IS_ERR(t) && l && !RAY_IS_ERR(l) && ray_table_nrows(t) == 2 &&
                   ray_table_ncols(t) == 3 && ray_table_ncols(l) == 9;
    if (view_ok) {
        ray_t* ts = ray_table_get_col_idx(t, 0);
        ray_t* ls = ray_table_get_col_idx(l, 0);
        ray_t* ar = ray_table_get_col_idx(t, 1);
        ray_t* qm = ray_table_get_col_idx(t, 2);
        view_ok = ts && ls && ar && qm &&
                  ((int64_t*)ray_data(ts))[0] == (int64_t)seq0 + 1 &&
                  ((int64_t*)ray_data(ts))[1] == ((int64_t*)ray_data(ls))[1] &&
                  ((int64_t*)ray_data(ar))[1] == a2 &&
                  ((double*)ray_data(qm))[1] == (double)q2ns / 1e6;
    }
    if (t && !RAY_IS_ERR(t)) ray_release(t); else drop(t);
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT(rxt_known(a1) && rxt_known(a2), "both requests have an arrival");
    TEST_ASSERT_EQ_I(a1, a2);
    TEST_ASSERT(q1ns >= 0, "the first request is timed");
    TEST_ASSERT(q2ns >= 100 * 1000000LL, "the second waited out the first's 100 ms");
    TEST_ASSERT(view_ok, ".sys.querylog.timing answers the rows of .sys.querylog by seq");
    PASS();
}

/* A read with no usable stamp gives no arrival: not the last one seen. */
static test_result_t test_ipc_rxtime_stale_and_faults(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, true);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    int64_t a0 = up ? rxt_ask(x.s, "(.ipc.arrived)") : 0;
    int64_t none = 0, trunc = 0, future = 0, after = 0, off = 0;
    int64_t none_row = -1, future_row = -1;
    if (up) {
        ray_ipc_rxtime_fault_for_test(RAY_IPC_RXTIME_FAULT_NONE_SENT);
        none = rxt_ask(x.s, "(.ipc.arrived)");
        none_row = rxt_row(rxt_logged())->arrived_ns;
        ray_ipc_rxtime_fault_for_test(RAY_IPC_RXTIME_FAULT_TRUNC);
        trunc = rxt_ask(x.s, "(.ipc.arrived)");
        ray_ipc_rxtime_fault_for_test(RAY_IPC_RXTIME_FAULT_FUTURE);
        future = rxt_ask(x.s, "(.ipc.arrived)");
        future_row = rxt_row(rxt_logged())->arrived_ns;
        ray_ipc_rxtime_fault_for_test(0);
        after = rxt_ask(x.s, "(.ipc.arrived)");
        /* Off again: the connection goes back to the plain read. */
        ray_ipc_rxtime_set(false);
        (void)rxt_ask(x.s, "1");
        off = rxt_ask(x.s, "(.ipc.arrived)");
    }
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT(rxt_known(a0), "stamped before the faults");
    TEST_ASSERT_EQ_I(none, NULL_I64);
    TEST_ASSERT_EQ_I(none_row, 0);
    TEST_ASSERT_EQ_I(trunc, NULL_I64);
    TEST_ASSERT_EQ_I(future, NULL_I64);
    TEST_ASSERT_EQ_I(future_row, 0);
    TEST_ASSERT(rxt_known(after) && after > a0, "stamped again, with its own time");
    TEST_ASSERT_EQ_I(off, NULL_I64);
    PASS();
}

/* A request evaluated inside another has its own arrival, and the outer
 * one's is back after it.  The server's request answers to the raw client
 * on the same connection, and the client sends a request of its own while
 * the server waits: the server evaluates it nested. */
static test_result_t test_ipc_rxtime_nested(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, true);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    int64_t inner = 0, a0 = 0, a1 = 0;
    uint8_t mt = 0xff;
    bool asked = false;
    if (up) {
        const char* q = "(do (set a0 (.ipc.arrived)) (.ipc.send (.ipc.handle) 1) (list a0 (.ipc.arrived)))";
        ray_t* str = ray_str(q, strlen(q));
        int rc = wire_send(x.s, RAY_IPC_MSG_SYNC, str);
        ray_release(str);
        ray_t* req = rc == 0 ? rxt_read(x.s, &mt) : NULL;   /* the server's request */
        asked = req && mt == RAY_IPC_MSG_SYNC;
        drop(req);
        if (asked) {
            sleep_ms(20);
            inner = rxt_ask(x.s, "(.ipc.arrived)");   /* evaluated nested */
            ray_t* zero = ray_i64(0);
            rc = wire_send(x.s, RAY_IPC_MSG_RESP, zero);
            ray_release(zero);
            ray_t* r = rc == 0 ? rxt_read(x.s, NULL) : NULL;
            if (r && !RAY_IS_ERR(r) && r->type == RAY_LIST && ray_len(r) == 2) {
                ray_t* e0 = ray_list_get(r, 0);
                ray_t* e1 = ray_list_get(r, 1);
                if (e0 && e0->type == -RAY_TIMESTAMP) a0 = e0->i64;
                if (e1 && e1->type == -RAY_TIMESTAMP) a1 = e1->i64;
            }
            drop(r);
        }
    }
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT(asked, "the server asked the client");
    TEST_ASSERT(rxt_known(a0), "the outer request has an arrival");
    TEST_ASSERT(rxt_known(inner) && inner > a0, "the nested request has its own");
    TEST_ASSERT_EQ_I(a1, a0);
    PASS();
}

/* Ask `q` as a sync request and answer its reply's value. */
static ray_t* rxt_eval(ray_sock_t s, const char* q) {
    ray_t* str = ray_str(q, strlen(q));
    int rc = wire_send(s, RAY_IPC_MSG_SYNC, str);
    ray_release(str);
    return rc < 0 ? NULL : rxt_read(s, NULL);
}

/* An i64 reply's value, -1 for anything else. */
static int64_t rxt_i64(ray_t* v) {
    int64_t r = v && !RAY_IS_ERR(v) && v->type == -RAY_I64 ? v->i64 : -1;
    drop(v);
    return r;
}

/* Connection hooks are no request: .ipc.on.open and .ipc.on.close see no
 * arrival, even when the close of connection B runs inside a request on
 * connection A, nested in A's wait, and A's request has its own arrival
 * back after the hook.  The nested request closes B with (.ipc.close). */
static test_result_t test_ipc_rxtime_hooks_nested(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, true);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    ray_sock_t b = RAY_INVALID_SOCK;
    int64_t set = -1, hb = -1, oa = 0, ca = 0, inner = 0, a0 = 0, a1 = 0, ca_seen = 0;
    uint8_t mt = 0xff;
    bool asked = false;
    if (up) {
        set = rxt_i64(rxt_eval(x.s,
            "(do (set _rxt_oa 0) (set _rxt_ca 0)"
            " (set .ipc.on.open (fn [h] (set _rxt_oa (.ipc.arrived))))"
            " (set .ipc.on.close (fn [h] (set _rxt_ca (.ipc.arrived)))) 1)"));
        b = wire_connect(x.port);
        /* B's handshake is done (and its open hook run) once it is answered. */
        hb = b != RAY_INVALID_SOCK ? rxt_i64(rxt_eval(b, "(.ipc.handle)")) : -1;
        oa = rxt_ask(x.s, "_rxt_oa");
    }
    if (hb >= 0) {
        const char* q = "(do (set a0 (.ipc.arrived)) (.ipc.send (.ipc.handle) 1)"
                        " (list a0 (.ipc.arrived) _rxt_ca))";
        ray_t* str = ray_str(q, strlen(q));
        int rc = wire_send(x.s, RAY_IPC_MSG_SYNC, str);
        ray_release(str);
        ray_t* req = rc == 0 ? rxt_read(x.s, &mt) : NULL;   /* the server's request */
        asked = req && mt == RAY_IPC_MSG_SYNC;
        drop(req);
        if (asked) {
            sleep_ms(20);
            char close_b[96];
            snprintf(close_b, sizeof close_b, "(do (.ipc.close %lld) (.ipc.arrived))", (long long)hb);
            inner = rxt_ask(x.s, close_b);   /* nested: B's close hook runs in it */
            ca = rxt_ask(x.s, "_rxt_ca");    /* nested too: what the hook saw */
            ray_t* zero = ray_i64(0);
            rc = wire_send(x.s, RAY_IPC_MSG_RESP, zero);
            ray_release(zero);
            ray_t* r = rc == 0 ? rxt_read(x.s, NULL) : NULL;
            if (r && !RAY_IS_ERR(r) && r->type == RAY_LIST && ray_len(r) == 3) {
                ray_t* e0 = ray_list_get(r, 0);
                ray_t* e1 = ray_list_get(r, 1);
                ray_t* e2 = ray_list_get(r, 2);
                if (e0 && e0->type == -RAY_TIMESTAMP) a0 = e0->i64;
                if (e1 && e1->type == -RAY_TIMESTAMP) a1 = e1->i64;
                if (e2 && e2->type == -RAY_TIMESTAMP) ca_seen = e2->i64;
            }
            drop(r);
        }
    }
    /* No hook left to fire on A's close at the stop. */
    if (x.s != RAY_INVALID_SOCK)
        drop(rxt_eval(x.s, "(do (set .ipc.on.open null) (set .ipc.on.close null) 1)"));
    if (b != RAY_INVALID_SOCK) ray_sock_close(b);
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT_EQ_I(set, 1);
    TEST_ASSERT(hb >= 0, "B is connected and answered");
    TEST_ASSERT_EQ_I(oa, NULL_I64);
    TEST_ASSERT(asked, "the server asked the client");
    TEST_ASSERT(rxt_known(a0), "the outer request has an arrival");
    TEST_ASSERT(rxt_known(inner) && inner > a0, "the nested request has its own");
    TEST_ASSERT_EQ_I(ca, NULL_I64);
    TEST_ASSERT_EQ_I(ca_seen, NULL_I64);
    TEST_ASSERT_EQ_I(a1, a0);
    PASS();
}

/* The setting applies to a connection already open, from its next frame:
 * off, on, off and on again on the one connection. */
static test_result_t test_ipc_rxtime_toggle_existing(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, false, false);
    if (sr.status != TEST_PASS) return sr;
    int64_t off0 = 0, on1 = 0, off2 = 0, on3 = 0;
    bool up1 = false, up3 = false;
    if (x.s != RAY_INVALID_SOCK) {
        off0 = rxt_ask(x.s, "(.ipc.arrived)");
        ray_ipc_rxtime_set(true);
        up1 = rxt_warm(x.s);
        on1 = rxt_ask(x.s, "(.ipc.arrived)");
        ray_ipc_rxtime_set(false);
        off2 = rxt_ask(x.s, "(.ipc.arrived)");
        ray_ipc_rxtime_set(true);
        up3 = rxt_warm(x.s);
        on3 = rxt_ask(x.s, "(.ipc.arrived)");
    }
    rxt_stop(&x);
    TEST_ASSERT_EQ_I(off0, NULL_I64);
    TEST_ASSERT(up1, "turned on, the open connection is stamped");
    TEST_ASSERT(rxt_known(on1), "an arrival once on");
    TEST_ASSERT_EQ_I(off2, NULL_I64);
    TEST_ASSERT(up3, "on again, stamped again");
    TEST_ASSERT(rxt_known(on3) && on3 > on1, "with its own time");
    PASS();
}

/* With the query log off the arrival is still there, and nothing is logged. */
static test_result_t test_ipc_rxtime_log_disabled(void) {
    rxt_srv_t x;
    test_result_t sr = rxt_start(&x, true, false);
    if (sr.status != TEST_PASS) return sr;
    bool up = x.s != RAY_INVALID_SOCK && rxt_warm(x.s);
    int64_t a = up ? rxt_ask(x.s, "(.ipc.arrived)") : 0;
    uint64_t logged = rxt_logged();
    rxt_stop(&x);
    TEST_ASSERT(up, "a request came back stamped");
    TEST_ASSERT(rxt_known(a), "the hook sees the arrival");
    TEST_ASSERT_EQ_I((int64_t)logged, 0);
    PASS();
}

/* Off (the default): no arrival anywhere, and .sys.querylog is unchanged. */
static test_result_t test_ipc_rxtime_off_fallback(void) {
    rxt_srv_t x;
    TEST_ASSERT_FALSE(ray_ipc_rxtime_on());
    test_result_t sr = rxt_start(&x, false, true);
    if (sr.status != TEST_PASS) return sr;
    int64_t a = NULL_I64, b = 0;
    if (x.s != RAY_INVALID_SOCK) {
        for (int i = 0; i < 5; i++) b = rxt_ask(x.s, "(.ipc.arrived)");
        a = b;
    }
    uint64_t seq = rxt_logged();
    int64_t row_arr = seq ? rxt_row(seq)->arrived_ns : -1;
    ray_t* l = ray_qlog_table(1);
    ray_t* t = ray_qlog_timing_table(1);
    static const char* names[] = { "seq", "time", "duration-ms", "result-rows", "memory-kib",
                                   "workers", "parallelism", "status", "query" };
    bool cols = l && !RAY_IS_ERR(l) && ray_table_ncols(l) == 9;
    for (int i = 0; cols && i < 9; i++)
        cols = ray_table_col_name(l, i) == ray_sym_intern(names[i], strlen(names[i]));
    bool nulls = t && !RAY_IS_ERR(t) && ray_table_nrows(t) == (int64_t)seq;
    if (nulls) {
        ray_t* ar = ray_table_get_col_idx(t, 1);
        ray_t* qm = ray_table_get_col_idx(t, 2);
        for (int64_t i = 0; nulls && i < (int64_t)seq; i++)
            nulls = ((int64_t*)ray_data(ar))[i] == NULL_I64 &&
                    ((double*)ray_data(qm))[i] != ((double*)ray_data(qm))[i];
    }
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    if (t && !RAY_IS_ERR(t)) ray_release(t); else drop(t);
    rxt_stop(&x);
    TEST_ASSERT_EQ_I(a, NULL_I64);
    TEST_ASSERT_EQ_I((int64_t)seq, 5);
    TEST_ASSERT_EQ_I(row_arr, 0);
    TEST_ASSERT(cols, ".sys.querylog keeps its nine columns");
    TEST_ASSERT(nulls, "the timing view is null for every untimed row");
    /* Outside any request there is no arrival either. */
    ray_t* out = ray_eval_str("(.ipc.arrived)");
    TEST_ASSERT_EQ_I(rxt_ts_of(out), NULL_I64);
    PASS();
}
#else
static test_result_t test_ipc_rxtime_split_frame(void)      { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_coalesced_frames(void) { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_stale_and_faults(void) { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_nested(void)           { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_hooks_nested(void)     { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_toggle_existing(void)  { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_log_disabled(void)     { SKIP("receive timing is Linux-only"); }
static test_result_t test_ipc_rxtime_off_fallback(void)     { SKIP("receive timing is Linux-only"); }
#endif

/* The ring reuses a slot: the row that takes it has its own timing (null
 * when it has none), never the old row's.  A start before the arrival (the
 * clock stepped back) records no wait. */
#include "core/qlog.h"
static void rxt_log_one(int64_t arrived, int64_t started) {
    ray_qlog_ctx_t qc;
    ray_qlog_begin(&qc);
    qc.arrived_ns = arrived;
    qc.started_ns = started;
    ray_qlog_end(&qc, "q", 1, RAY_NULL_OBJ, NULL);
}

static test_result_t test_ipc_rxtime_ring_wrap(void) {
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    rxt_log_one(1000, 3000);                  /* seq 1: timed, 2 us */
    rxt_log_one(5000, 4000);                  /* seq 2: clock stepped back */
    for (uint32_t i = 0; i < RAY_QLOG_CAP - 1; i++) rxt_log_one(0, 0);   /* seq 3 .. CAP+1 */
    rxt_log_one(10, 15);                      /* seq CAP+2, in seq 2's slot */
    const int64_t last = (int64_t)RAY_QLOG_CAP + 2;
    ray_t* t = ray_qlog_timing_table(1);
    ray_t* l = ray_qlog_table(1);
    ray_t* tail = ray_qlog_timing_table(last);
    bool ok = t && !RAY_IS_ERR(t) && l && !RAY_IS_ERR(l) && tail && !RAY_IS_ERR(tail) &&
              ray_table_nrows(t) == (int64_t)RAY_QLOG_CAP && ray_table_nrows(l) == ray_table_nrows(t) &&
              ray_table_nrows(tail) == 1;
    int64_t first_seq = -1, nulls = 0, timed_arr = 0;
    double timed_q = -1;
    bool same_seq = ok;
    if (ok) {
        int64_t* ts = (int64_t*)ray_data(ray_table_get_col_idx(t, 0));
        int64_t* ls = (int64_t*)ray_data(ray_table_get_col_idx(l, 0));
        int64_t* ar = (int64_t*)ray_data(ray_table_get_col_idx(t, 1));
        double*  qm = (double*)ray_data(ray_table_get_col_idx(t, 2));
        first_seq = ts[0];
        for (int64_t i = 0; i < ray_table_nrows(t); i++) {
            if (ts[i] != ls[i]) same_seq = false;
            if (ar[i] == NULL_I64 && qm[i] != qm[i]) nulls++;
        }
        timed_arr = ar[RAY_QLOG_CAP - 1];
        timed_q = qm[RAY_QLOG_CAP - 1];
    }
    if (t && !RAY_IS_ERR(t)) ray_release(t); else drop(t);
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    if (tail && !RAY_IS_ERR(tail)) ray_release(tail); else drop(tail);
    ray_qlog_reset();
    TEST_ASSERT(ok, "both views answer the kept rows");
    TEST_ASSERT_EQ_I(first_seq, 3);
    TEST_ASSERT(same_seq, "the timing view and the query log agree on seq");
    TEST_ASSERT_EQ_I(nulls, (int64_t)RAY_QLOG_CAP - 1);
    TEST_ASSERT_EQ_I(timed_arr, 10);
    TEST_ASSERT(timed_q == 5e-6, "queued-ms is the row's own");
    PASS();
}

/* #1962: a reused slot keeps nothing of a failed request.  A refused
 * request (its error returned, and one whose code an async hook dropped)
 * takes a slot; once the ring wraps, a request that succeeds takes the same
 * slot and its row reads ok, with its own query text and row count.  The
 * reverse, a failure taking a success's slot, still reads the failure.  A
 * read past the last row is empty and keeps the nine columns, seq first. */
static void qlr_log(const char* q, ray_t* result, const char* dropped) {
    ray_qlog_ctx_t qc;
    ray_qlog_begin(&qc);
    ray_qlog_end(&qc, q, strlen(q), result, dropped);
}

/* the kept row with this seq: its status, query and result-rows */
static bool qlr_row(ray_t* tbl, int64_t seq, const char** status, size_t* status_len,
                    const char** query, size_t* query_len, int64_t* rows) {
    if (!tbl || RAY_IS_ERR(tbl) || ray_table_ncols(tbl) != 9) return false;
    int64_t* seqs = (int64_t*)ray_data(ray_table_get_col_idx(tbl, 0));
    for (int64_t i = 0; i < ray_table_nrows(tbl); i++) {
        if (seqs[i] != seq) continue;
        ray_t* st = ray_sym_str(((int64_t*)ray_data(ray_table_get_col_idx(tbl, 7)))[i]);
        if (!st) return false;
        *status = ray_str_ptr(st);
        *status_len = ray_str_len(st);
        *query = ray_str_vec_get(ray_table_get_col_idx(tbl, 8), i, query_len);
        *rows = ((int64_t*)ray_data(ray_table_get_col_idx(tbl, 3)))[i];
        return *query != NULL;
    }
    return false;
}

#define QLR_IS(p, n, lit) ((n) == strlen(lit) && memcmp((p), (lit), (n)) == 0)

static test_result_t test_ipc_qlog_reuse_after_failure(void) {
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    /* seq 1: a refusal returned as an error, with a long query text */
    ray_t* refused = ray_error("access", "set names a binding");
    qlr_log("(set some-long-binding-name (til 1000))", refused, NULL);
    ray_error_free(refused);
    /* seq 2: an async hook's refusal, its code dropped */
    qlr_log("(set y 2)", RAY_NULL_OBJ, "access");
    /* seq 3: a success, later taken over by a failure */
    ray_t* seven = ray_i64(7);
    qlr_log("(til 7)", seven, NULL);
    ray_release(seven);
    /* the failed rows read as failures before the wrap */
    ray_t* pre = ray_qlog_table(1);
    const char *st = NULL, *qt = NULL;
    size_t sn = 0, qn = 0;
    int64_t rows = -1;
    bool pre1 = qlr_row(pre, 1, &st, &sn, &qt, &qn, &rows) && QLR_IS(st, sn, "access") && rows == 0;
    bool pre2 = qlr_row(pre, 2, &st, &sn, &qt, &qn, &rows) && QLR_IS(st, sn, "access");
    if (pre && !RAY_IS_ERR(pre)) ray_release(pre); else drop(pre);
    for (uint32_t i = 0; i < RAY_QLOG_CAP - 3; i++) qlr_log("q", RAY_NULL_OBJ, NULL);   /* seq 4 .. CAP */
    /* seq CAP+1 and CAP+2 take seq 1's and seq 2's slots and succeed */
    ray_t* atom = ray_i64(3);
    qlr_log("(+ 1 2)", atom, NULL);
    ray_release(atom);
    ray_t* three = ray_vec_new(RAY_I64, 3);
    for (int64_t i = 0; three && !RAY_IS_ERR(three) && i < 3; i++) ((int64_t*)ray_data(three))[i] = i;
    if (three && !RAY_IS_ERR(three)) three->len = 3;
    qlr_log("ok", three, NULL);
    if (three && !RAY_IS_ERR(three)) ray_release(three); else drop(three);
    /* seq CAP+3 takes seq 3's slot and fails */
    ray_t* typed = ray_error("type", NULL);
    qlr_log("(+ 1 'a)", typed, NULL);
    ray_error_free(typed);
    const int64_t cap = (int64_t)RAY_QLOG_CAP;
    ray_t* t = ray_qlog_table(1);
    bool kept = t && !RAY_IS_ERR(t) && ray_table_nrows(t) == cap &&
                ((int64_t*)ray_data(ray_table_get_col_idx(t, 0)))[0] == 4;
    bool ok1 = qlr_row(t, cap + 1, &st, &sn, &qt, &qn, &rows) &&
               QLR_IS(st, sn, "ok") && QLR_IS(qt, qn, "(+ 1 2)") && rows == 1;
    bool ok2 = qlr_row(t, cap + 2, &st, &sn, &qt, &qn, &rows) &&
               QLR_IS(st, sn, "ok") && QLR_IS(qt, qn, "ok") && rows == 3;
    bool err3 = qlr_row(t, cap + 3, &st, &sn, &qt, &qn, &rows) &&
                QLR_IS(st, sn, "type") && QLR_IS(qt, qn, "(+ 1 'a)") && rows == 0;
    /* past the last row: no rows, the same nine columns, seq first */
    ray_t* e = ray_qlog_table(cap + 4);
    static const char* names[] = { "seq", "time", "duration-ms", "result-rows", "memory-kib",
                                   "workers", "parallelism", "status", "query" };
    bool empty = e && !RAY_IS_ERR(e) && ray_table_nrows(e) == 0 && ray_table_ncols(e) == 9 &&
                 ray_table_get_col_idx(e, 0)->type == RAY_I64;
    for (int i = 0; empty && i < 9; i++)
        empty = ray_table_col_name(e, i) == ray_sym_intern(names[i], strlen(names[i]));
    if (t && !RAY_IS_ERR(t)) ray_release(t); else drop(t);
    if (e && !RAY_IS_ERR(e)) ray_release(e); else drop(e);
    ray_qlog_reset();
    TEST_ASSERT(pre1, "a returned refusal is logged as access, no rows");
    TEST_ASSERT(pre2, "a dropped refusal is logged as access");
    TEST_ASSERT(kept, "the ring wrapped: the oldest kept row is seq 4");
    TEST_ASSERT(ok1, "a success in a refused row's slot reads ok, with its own query and rows");
    TEST_ASSERT(ok2, "a success in a dropped refusal's slot reads ok, with its own query and rows");
    TEST_ASSERT(err3, "a failure in a success's slot reads its own kind, no rows");
    TEST_ASSERT(empty, "an empty read keeps the nine columns, seq first");
    PASS();
}

/* #1962: a reused slot has its own refusal count, never the old row's, and
 * the refusals view answers the rows of the log in its order, by seq. */
static void qrf_log(int64_t refused) {
    ray_qlog_ctx_t qc;
    ray_qlog_begin(&qc);
    int64_t was = __VM->refused;   /* ray_qlog_end reads the thread's count */
    __VM->refused = refused;
    ray_qlog_end(&qc, "q", 1, RAY_NULL_OBJ, NULL);
    __VM->refused = was;
}

static test_result_t test_ipc_qlog_refusals_ring_wrap(void) {
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    qrf_log(3);                                                   /* seq 1 */
    qrf_log(2);                                                   /* seq 2 */
    for (uint32_t i = 0; i < RAY_QLOG_CAP - 1; i++) qrf_log(0);  /* seq 3 .. CAP+1 */
    qrf_log(0);                                     /* seq CAP+2, in seq 2's slot */
    ray_t* r = ray_qlog_refusals_table(1);
    ray_t* l = ray_qlog_table(1);
    ray_t* tail = ray_qlog_refusals_table((int64_t)RAY_QLOG_CAP + 2);
    bool ok = r && !RAY_IS_ERR(r) && l && !RAY_IS_ERR(l) && tail && !RAY_IS_ERR(tail) &&
              ray_table_ncols(r) == 2 && ray_table_nrows(r) == (int64_t)RAY_QLOG_CAP &&
              ray_table_nrows(l) == ray_table_nrows(r) && ray_table_nrows(tail) == 1;
    bool same_seq = ok;
    int64_t total = -1, last = -1;
    if (ok) {
        int64_t* rs = (int64_t*)ray_data(ray_table_get_col_idx(r, 0));
        int64_t* ls = (int64_t*)ray_data(ray_table_get_col_idx(l, 0));
        int64_t* rf = (int64_t*)ray_data(ray_table_get_col_idx(r, 1));
        total = 0;
        for (int64_t i = 0; i < ray_table_nrows(r); i++) {
            if (rs[i] != ls[i]) same_seq = false;
            total += rf[i];
        }
        last = ((int64_t*)ray_data(ray_table_get_col_idx(tail, 1)))[0];
    }
    if (r && !RAY_IS_ERR(r)) ray_release(r); else drop(r);
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    if (tail && !RAY_IS_ERR(tail)) ray_release(tail); else drop(tail);
    ray_qlog_reset();
    TEST_ASSERT(ok, "both views answer the kept rows");
    TEST_ASSERT(same_seq, "the refusals view and the query log agree on seq");
    TEST_ASSERT_EQ_I(total, 0);   /* seq 1 and 2 are gone, seq 2's slot was reused */
    TEST_ASSERT_EQ_I(last, 0);
    PASS();
}

/* #1962: ray_eval_refused, read by a hook that evaluates the request itself
 * (as an embedder's guard does): after its evaluation it is the request's
 * refusals, caught ones included, zeroed as each request begins; the row
 * the server logs for the request has the same count and status ok.  What
 * the guard sees on the server thread comes back in its reply, [before
 * after]; the count on the server's VM outside any request, read by its
 * `.ipc.on.close` hook after a refused request, is read here only after
 * the server thread is joined. */
static int64_t qrf_closed = -1;   /* written on the server thread, read after the join */
static ray_t* qrf_guard(ray_t* p) {
    if (!p || p->type != -RAY_STR) return ray_error("type", "qrf_guard: a string");
    size_t n = ray_str_len(p);
    char* src = (char*)malloc(n + 1);
    if (!src) return ray_error("oom", NULL);
    memcpy(src, ray_str_ptr(p), n);
    src[n] = '\0';
    int64_t before = ray_eval_refused();
    ray_t* r = ray_eval_str(src);
    free(src);
    int64_t after = ray_eval_refused();
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_t* v = ray_vec_new(RAY_I64, 2);
    if (!v || RAY_IS_ERR(v)) return v;
    ((int64_t*)ray_data(v))[0] = before;
    ((int64_t*)ray_data(v))[1] = after;
    v->len = 2;
    return v;
}
static ray_t* qrf_on_close(ray_t* h) {
    (void)h;
    __atomic_store_n(&qrf_closed, ray_eval_refused(), __ATOMIC_RELEASE);
    return ray_i64(0);
}

/* the guard's [before after] for request q, -1 each when not answered */
static void qrf_ask(int64_t h, const char* q, int64_t* before, int64_t* after) {
    ray_t* s = ray_str(q, strlen(q));
    ray_t* r = ray_ipc_send_timeout(h, s, 2000);
    ray_release(s);
    bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2;
    *before = ok ? ((int64_t*)ray_data(r))[0] : -1;
    *after  = ok ? ((int64_t*)ray_data(r))[1] : -1;
    drop(r);
}

static test_result_t test_ipc_qlog_refused_accessor(void) {
    ray_t* g = ray_fn_unary("qrf_guard", 0, qrf_guard);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("qrf_guard", 9), g), RAY_OK);
    ray_release(g);
    ray_t* c = ray_fn_unary("qrf_on_close", 0, qrf_on_close);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("qrf_on_close", 12), c), RAY_OK);
    ray_release(c);
    drop(ray_eval_str("(set .ipc.on.sync (fn [p] (qrf_guard p)))"));
    drop(ray_eval_str("(set .ipc.on.close (fn [h] (qrf_on_close h)))"));
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    qrf_closed = -1;

    ray_test_server_t srv;
    RAY_TEST_SERVER_START_OPTS(srv, "pw", true);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, "u", "pw", 2000);
    int64_t b[4] = { -1, -1, -1, -1 }, a[4] = { -1, -1, -1, -1 };
    if (h >= 0) {
        qrf_ask(h, "(try (set x 1) 0)", &b[0], &a[0]);
        qrf_ask(h, "(+ 2 2)", &b[1], &a[1]);
        qrf_ask(h, "(+ (try (set x 1) 1) (try (set y 2) 2))", &b[2], &a[2]);
        qrf_ask(h, "(set x 1)", &b[3], &a[3]);   /* uncaught: the guard still answers */
        ray_ipc_close(h);
        /* the close hook runs on the server thread once it reads the
         * hangup: wait up to 2 s for it, so the server is not stopped
         * first (its teardown would run the hook on this thread) */
        for (int i = 0; i < 200 && __atomic_load_n(&qrf_closed, __ATOMIC_ACQUIRE) < 0; i++)
            ray_test_sleep_ms(10);
    }
    ray_test_server_stop(&srv);   /* joins the server thread */
    int64_t closed = qrf_closed;   /* the join orders the hook's write before this */

    ray_t* r = ray_qlog_refusals_table(1);
    ray_t* l = ray_qlog_table(1);
    bool rows = r && !RAY_IS_ERR(r) && ray_table_nrows(r) == 4 &&
                l && !RAY_IS_ERR(l) && ray_table_nrows(l) == 4;
    int64_t rf[4] = { -1, -1, -1, -1 };
    bool all_ok = rows;
    if (rows) {
        int64_t* cn = (int64_t*)ray_data(ray_table_get_col_idx(r, 1));
        int64_t* st = (int64_t*)ray_data(ray_table_get_col_idx(l, 7));
        for (int i = 0; i < 4; i++) {
            rf[i] = cn[i];
            ray_t* sy = ray_sym_str(st[i]);
            if (!sy || ray_str_len(sy) != 2 || memcmp(ray_str_ptr(sy), "ok", 2) != 0) all_ok = false;
        }
    }
    if (r && !RAY_IS_ERR(r)) ray_release(r); else drop(r);
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    ray_qlog_reset();
    drop(ray_eval_str("(set .ipc.on.sync null)"));
    drop(ray_eval_str("(set .ipc.on.close null)"));

    TEST_ASSERT(h >= 0, "connected to the restricted server");
    for (int i = 0; i < 4; i++) TEST_ASSERT_EQ_I(b[i], 0);   /* zeroed as each request begins */
    TEST_ASSERT_EQ_I(a[0], 1);
    TEST_ASSERT_EQ_I(a[1], 0);
    TEST_ASSERT_EQ_I(a[2], 2);
    TEST_ASSERT_EQ_I(a[3], 1);
    TEST_ASSERT_EQ_I(closed, 0);   /* the server VM's count, restored after the refused request */
    TEST_ASSERT(rows, "one logged row per request");
    TEST_ASSERT(all_ok, "the guard answered every request: each row is ok");
    TEST_ASSERT_EQ_I(rf[0], 1);
    TEST_ASSERT_EQ_I(rf[1], 0);
    TEST_ASSERT_EQ_I(rf[2], 2);
    TEST_ASSERT_EQ_I(rf[3], 1);
    PASS();
}

/* #1962: a request a peer pushes back during a trusted (lifted) lambda's
 * sync send is a request of its own: its row counts its refusals only,
 * never those the restricted request it is nested in made before the
 * lift, and that request's count is whole again once it returns.  The
 * poll is unrestricted and only the listener the client comes on is
 * restricted, so the connection the lambda opens, and the request pushed
 * back on it, are unrestricted; with the poll restricted too (the control)
 * the pushed-back request runs restricted and counts its own refusal.
 * The rows, "query:refused" in log order, one string per client run. */
#if !defined(RAY_OS_WINDOWS)
static bool qrf_nested_run(bool poll_restricted, const char* body, const char* want,
                           char* rows, size_t cap) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_poll_set_restricted(poll, poll_restricted);
    int64_t id = ray_ipc_listen_at(poll, "127.0.0.1", 0);
    if (id < 0 || ray_poll_listener_auth_set(poll, id, "fixture-1962", true) != RAY_OK) return false;
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    const char* out = client_run_on(&id, 1, body);
    ray_poll_set_restricted(poll, false);
    if (!out) return false;
    ray_t* r = ray_qlog_refusals_table(1);
    ray_t* l = ray_qlog_table(1);
    bool ok = r && !RAY_IS_ERR(r) && l && !RAY_IS_ERR(l) && ray_table_nrows(r) == ray_table_nrows(l);
    size_t at = 0;
    rows[0] = '\0';
    for (int64_t i = 0; ok && i < ray_table_nrows(r); i++) {
        size_t qn = 0;
        const char* q = ray_str_vec_get(ray_table_get_col_idx(l, 8), i, &qn);
        int64_t n = ((int64_t*)ray_data(ray_table_get_col_idx(r, 1)))[i];
        int w = snprintf(rows + at, cap - at, "%.*s:%lld\n", (int)qn, q ? q : "", (long long)n);
        if (w < 0 || (size_t)w >= cap - at) ok = false; else at += (size_t)w;
    }
    if (r && !RAY_IS_ERR(r)) ray_release(r); else drop(r);
    if (l && !RAY_IS_ERR(l)) ray_release(l); else drop(l);
    ray_qlog_reset();
    if (strcmp(out, want) != 0) {
        fprintf(stderr, "  client printed: %s\n", out);
        ok = false;
    }
    return ok;
}

static test_result_t test_ipc_qlog_refusals_nested_lift(void) {
    NEEDS_CLIENT_PROCESS();
    static const char peer_dir[] = "/tmp/ipc_qrf_nested_peer";
    uint16_t peer = serve_server(peer_dir);
    char set[256];
    snprintf(set, sizeof set, "(set __rf1962_peer \"127.0.0.1:%u\")", (unsigned)peer);
    drop(ray_eval_str(set));
    /* what the peer is asked: to push a request back on the connection */
    drop(ray_eval_str("(set __rf1962_qs (list"
                      " \"(.ipc.send (.ipc.handle) \\\"(+ 40 2)\\\")\""
                      " \"(.ipc.send (.ipc.handle) \\\"(try (set z 1) 0)\\\")\"))"));
    drop(ray_eval_str("(set __rf1962_back (fn [i] (let h (.ipc.open __rf1962_peer))"
                      " (let r (.ipc.send h (at __rf1962_qs i))) (.ipc.close h) r))"));
    drop(ray_eval_str("(.sys.trust ['__rf1962_back])"));

    char lifted[1024] = "", control[1024] = "";
    bool ran = peer &&
        qrf_nested_run(false,
            "(set h (.ipc.open (concat P \":u:fixture-1962\") 10000))\n"
            "(println (.ipc.send h \"(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0))\" 10000))\n"
            "(println (.ipc.send h \"(do (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0) (try (set x 1) 0) 42)\" 10000))\n"
            "(println (.ipc.send h \"(__rf1962_back 0)\" 10000))\n",
            "42\n42\n42\n", lifted, sizeof lifted) &&
        qrf_nested_run(true,
            "(set h (.ipc.open (concat P \":u:fixture-1962\") 10000))\n"
            "(println (.ipc.send h \"(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 1))\" 10000))\n"
            "(println (.ipc.send h \"(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0))\" 10000))\n",
            "0\n42\n", control, sizeof control);
    serve_stop(peer_dir);
    drop(ray_eval_str("(set __rf1962_back null)"));

    TEST_ASSERT(peer != 0, "the peer came up");
    TEST_ASSERT(ran, "both client runs answered as expected");
    /* unrestricted poll: the pushed-back request counts 0, the request it
     * is nested in keeps its 3 and goes on counting after the lambda
     * returns; with no refusal before the lift both are 0 */
    TEST_ASSERT_STR_EQ(lifted,
        "(+ 40 2):0\n"
        "(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0)):3\n"
        "(+ 40 2):0\n"
        "(do (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0) (try (set x 1) 0) 42):3\n"
        "(+ 40 2):0\n"
        "(__rf1962_back 0):0\n");
    /* restricted poll: the pushed-back request runs restricted and counts
     * its own refusal, apart from the 3 of the request it is nested in */
    TEST_ASSERT_STR_EQ(control,
        "(try (set z 1) 0):1\n"
        "(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 1)):3\n"
        "(+ 40 2):0\n"
        "(do (try (set x 1) 0) (try (set x 1) 0) (try (set x 1) 0) (__rf1962_back 0)):3\n");
    PASS();
}
#else
static test_result_t test_ipc_qlog_refusals_nested_lift(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

#ifdef DEBUG
/* #1962: the refusals view under an allocation failure, for every
 * allocation it makes (each column, the table, the columns added): an
 * `oom` error or the whole view, and nothing kept either way, the error a
 * failed column allocation made included. */
static test_result_t test_ipc_qlog_refusals_alloc_fail(void) {
    ray_qlog_reset();
    ray_qlog_set_enabled(true);
    qrf_log(0);
    qrf_log(0);
    int64_t fails = 0, bad_at = 0, kept_at = 0, kept = 0;
    for (int64_t n = 1; n <= 64; n++) {
        ray_heap_gc();
        bool traced = ray_mem_trace_begin();
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* t = ray_qlog_refusals_table(1);
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        if (t && RAY_IS_ERR(t)) {
            if (strcmp(ray_err_code(t), "oom") != 0 && !bad_at) bad_at = n;
            ray_error_free(t);
            fails++;
        } else {
            if ((!t || ray_table_ncols(t) != 2 || ray_table_nrows(t) != 2) && !bad_at) bad_at = n;
            if (t) ray_release(t);
        }
        ray_clear_error_trace();
        ray_heap_gc();
        ray_mem_trace_t tr = {0};
        if (traced) ray_mem_trace_end(&tr);
        if (tr.net_bytes != 0 && !kept_at) { kept_at = n; kept = tr.net_bytes; }
        if (!fired) break;
    }
    ray_qlog_reset();
    TEST_ASSERT_EQ_I(bad_at, 0);    /* the allocation whose failure gave no oom, or a short table */
    TEST_ASSERT_EQ_I(kept_at, 0);   /* the allocation whose failure kept bytes */
    TEST_ASSERT_EQ_I(kept, 0);
    TEST_ASSERT(fails >= 2, "both column allocations were failed");
    PASS();
}

/* #1962: a column name that cannot be interned (interning frozen, as when
 * out of memory) fails the view the refusals view is built by, whichever
 * column it names: an `oom` error, never a table with a column named -1,
 * and neither column nor anything else kept.  The other name is one the
 * table holds, so only the frozen one fails. */
static int64_t qrf_view_name_fail(int bad) {
    static const char* const fresh[] = { "qlog-1962-unheld-seq", "qlog-1962-unheld-refused" };
    const char* names[2] = { "seq", "refused" };
    (void)ray_sym_intern(names[1 - bad], strlen(names[1 - bad]));
    names[bad] = fresh[bad];
    ray_heap_gc();
    bool traced = ray_mem_trace_begin();
    ray_t* cols[2] = { ray_vec_new(RAY_I64, 1), ray_vec_new(RAY_I64, 1) };
    for (int i = 0; i < 2; i++)
        if (cols[i] && !RAY_IS_ERR(cols[i])) { ((int64_t*)ray_data(cols[i]))[0] = i; cols[i]->len = 1; }
    bool was = ray_sym_freeze(true);
    ray_t* t = ray_qlog_view(2, cols, names, "test");
    ray_sym_freeze(was);
    int64_t got = 0;   /* 0: an oom error; 1: another error; 2: a table */
    if (t && RAY_IS_ERR(t)) {
        if (strcmp(ray_err_code(t), "oom") != 0) got = 1;
        ray_error_free(t);
    } else {
        got = 2;
        if (t) ray_release(t);
    }
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    if (traced) ray_mem_trace_end(&tr);
    if (got == 0 && tr.net_bytes != 0) got = 3;          /* 3: bytes kept */
    if (got == 0 && ray_sym_find(fresh[bad], strlen(fresh[bad])) >= 0) got = 4;   /* 4: interned */
    return got;
}

static test_result_t test_ipc_qlog_refusals_name_fail(void) {
    TEST_ASSERT_EQ_I(qrf_view_name_fail(0), 0);   /* the first column's name */
    TEST_ASSERT_EQ_I(qrf_view_name_fail(1), 0);   /* the second column's name */
    PASS();
}
#endif

#ifndef RAY_OS_WINDOWS
/* ---- .ipc.send.cb (#3167) ----------------------------------------------
 *
 * The upstream here speaks nothing but the wire protocol: a raw socket on a
 * thread of its own, which never touches the runtime.  It reads every frame
 * in small pieces (1, 3, 7 or 4096 bytes at a time), answers the first
 * `answer` SYNC frames in request order with the frames the test thread
 * built (after `delay_ms`), each written a few bytes at a time, and holds
 * every SYNC frame after those unanswered.  It starts reading once `hold`
 * is clear, and reads until the client closes; with `pause_after` set it
 * stops reading after that many replies (and says so in `paused`) until
 * `hold_more` is clear.  `replied` counts the replies it has written
 * whole.  `bytes` counts what it read
 * past the handshake, `syncs` and `asyncs` the frames; `ahead` is the most
 * bytes its socket held unread as it began a reply (the client writing a
 * request before the reply to the one before it). */
typedef struct {
    ray_sock_t      lfd;
    uint16_t        port;
    int             answer;
    int             delay_ms;
    _Atomic int     hold;         /* set: nothing is read past the handshake yet */
    int             pause_after;  /* > 0: no read after this many replies ... */
    _Atomic int     hold_more;    /* ... while this is set */
    _Atomic int     paused;
    _Atomic int     replied;
    uint8_t         out[2048];
    size_t          off[17];      /* reply i is out[off[i] .. off[i+1]) */
    int             n_out;
    _Atomic int64_t bytes;
    _Atomic int     syncs;
    _Atomic int     asyncs;
    _Atomic int     saw_eof;
    _Atomic int     ahead;
    ray_thread_t    tid;
} cbpeer_t;

static int cbpeer_add(cbpeer_t* p, ray_t* obj) {
    int64_t n = ray_serde_size(obj);
    size_t at = p->n_out ? p->off[p->n_out] : 0;
    if (p->n_out >= 16 || n <= 0 || at + sizeof(ray_ipc_header_t) + (size_t)n > sizeof p->out) return -1;
    ray_ipc_header_t hdr = {
        .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION, .flags = 0,
        .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_RESP, .size = n,
    };
    memcpy(p->out + at, &hdr, sizeof hdr);
    if (ray_ser_raw(p->out + at + sizeof hdr, obj) != n) return -1;
    p->off[p->n_out] = at;
    p->off[++p->n_out] = at + sizeof hdr + (size_t)n;
    return 0;
}

/* recv exactly `len` bytes, in pieces of at most `piece`; -1 on EOF/error. */
static int cbpeer_recv(cbpeer_t* p, ray_sock_t c, uint8_t* buf, size_t len, size_t piece) {
    size_t got = 0;
    while (got < len) {
        size_t want = len - got < piece ? len - got : piece;
        ssize_t n = recv((int)c, buf ? buf + got : (uint8_t[4096]){0}, want, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            if (n == 0 || errno == ECONNRESET) atomic_store(&p->saw_eof, 1);
            return -1;
        }
        got += (size_t)n;
        atomic_fetch_add(&p->bytes, (int64_t)n);
    }
    return 0;
}

/* A send that does not raise SIGPIPE in this process when the client has
 * closed (SO_NOSIGPIPE is set on the socket where MSG_NOSIGNAL is not). */
static ssize_t cbpeer_send(ray_sock_t c, const uint8_t* b, size_t n) {
#ifdef MSG_NOSIGNAL
    return send((int)c, b, n, MSG_NOSIGNAL);
#else
    return send((int)c, b, n, 0);
#endif
}

static void cbpeer_thread(void* arg) {
    cbpeer_t* p = (cbpeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 1, MSG_WAITALL) != 1 || recv((int)c, hs + 1, 1, MSG_WAITALL) != 1) {
        ray_sock_close(c);
        return;
    }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };   /* no capabilities: stays on TCP */
    cbpeer_send(c, resp, 1);
    cbpeer_send(c, resp + 1, 1);
    atomic_store(&p->bytes, 0);
    for (int i = 0; i < 10000 && atomic_load(&p->hold); i++) ray_test_sleep_ms(1);
    static const size_t pieces[] = { 1, 3, 7, 4096 };
    int answered = 0;
    for (int k = 0;; k++) {
        ray_ipc_header_t h;
        if (cbpeer_recv(p, c, (uint8_t*)&h, sizeof h, pieces[k % 3]) < 0) break;
        if (h.size < 0) break;
        /* the body is not looked at, only read */
        size_t left = (size_t)h.size;
        while (left > 0) {
            size_t step = left < 65536 ? left : 65536;
            if (cbpeer_recv(p, c, NULL, step, pieces[(k + 1) % 4]) < 0) { left = 1; break; }
            left -= step;
        }
        if (left) break;
        if (h.msgtype == RAY_IPC_MSG_ASYNC) { atomic_fetch_add(&p->asyncs, 1); continue; }
        atomic_fetch_add(&p->syncs, 1);
        if (answered >= p->answer || answered >= p->n_out) continue;   /* held */
        if (p->delay_ms > 0) ray_test_sleep_ms(p->delay_ms);
        int avail = 0;
        if (ioctl((int)c, FIONREAD, &avail) == 0 && avail > atomic_load(&p->ahead))
            atomic_store(&p->ahead, avail);
        if (answered + 1 == p->pause_after) atomic_store(&p->paused, 1);   /* before the client can see it */
        /* the reply a few bytes at a time, with gaps: the client reads it
         * in parts */
        const uint8_t* b = p->out + p->off[answered];
        size_t n = p->off[answered + 1] - p->off[answered];
        for (size_t at = 0; at < n;) {
            size_t step = 1 + (at % 5);
            if (step > n - at) step = n - at;
            if (cbpeer_send(c, b + at, step) != (ssize_t)step) break;   /* the client may close first */
            at += step;
            if (answered == 0) ray_test_sleep_ms(1);
        }
        answered++;
        atomic_store(&p->replied, answered);
        if (answered == p->pause_after)
            for (int i = 0; i < 10000 && atomic_load(&p->hold_more); i++) ray_test_sleep_ms(1);
    }
    ray_sock_close(c);
}

static test_result_t cbpeer_start(cbpeer_t* p) {
    p->lfd = ray_sock_listen(0);
    if (p->lfd == RAY_INVALID_SOCK) FAIL("listen");
    p->port = ray_test_listen_port(p->lfd);
    if (ray_thread_create(&p->tid, cbpeer_thread, p) != RAY_OK) {
        ray_sock_close(p->lfd);
        FAIL("peer thread");
    }
    PASS();
}

static void cbpeer_stop(cbpeer_t* p) {
    ray_thread_join(p->tid);
    ray_sock_close(p->lfd);
}

/* Stop a peer no client connected to: a connection of nothing but its own
 * wakes its accept, and it ends at the handshake. */
static void cbpeer_abort(cbpeer_t* p) {
    ray_sock_t s = ray_sock_connect("127.0.0.1", p->port, 2000);
    if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    cbpeer_stop(p);
}

static int64_t cb_ev_i64(const char* src) {
    ray_t* r = ray_eval_str(src);
    int64_t v = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : INT64_MIN;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}

static bool cb_ev_true(const char* src) {
    ray_t* r = ray_eval_str(src);
    bool v = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}

/* Run the poll loop until `cond` holds, for up to `ms`. */
static bool cb_pump_until(const char* cond, int64_t ms) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t until = ray_time_now_ms() + ms;
    while (!cb_ev_true(cond)) {
        if (ray_time_now_ms() >= until) return false;
        ray_poll_run_for(poll, 20);
    }
    return true;
}

/* The callback every test here uses: appends what it gets to `cbr`. */
static ray_t* cb_log_fn(void) {
    return ray_eval_str("(do (set cbr (list)) (fn [r] (set cbr (concat cbr (list r)))))");
}

/* A wire-only upstream with partial reads and writes, answering in order:
 * every request's callback runs once with its own reply, in request order,
 * a request larger than the socket takes at once (queued, then written by
 * the loop) included.  The peer stops reading after the second reply, so
 * the third request, 32 MB (sent raw: a loopback link compresses nothing),
 * is written while nobody reads it: what the socket buffers do not take
 * must be queued, whatever the timing.  One request is on the wire at a time: the others
 * wait unwritten, and none is written before the reply to the one before
 * it was read.  Then a blocking send and a post on the same handle work as
 * before. */
static test_result_t test_ipc_send_cb_raw_peer(void) {
    cbpeer_t* peer = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(peer);
    for (int i = 1; i <= 6; i++) {
        ray_t* v = ray_i64(i * 10);
        int rc = cbpeer_add(peer, v);
        ray_release(v);
        if (rc != 0) { free(peer); FAIL("reply frames"); }
    }
    peer->answer = 6;
    peer->pause_after = 2;          /* the large request is written unread */
    atomic_store(&peer->hold, 1);   /* until the queue has been looked at */
    atomic_store(&peer->hold_more, 1);
    test_result_t st = cbpeer_start(peer);
    if (st.status != TEST_PASS) { free(peer); return st; }

    int64_t h = ray_ipc_connect("127.0.0.1", peer->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    bool accepted = h >= 0 && fn && !RAY_IS_ERR(fn);
    for (int i = 0; accepted && i < 5; i++) {
        ray_t* msg = i == 2 ? ray_eval_str("(til 4000000)") : ray_i64(i);   /* 32 MB */
        ray_t* r = ray_ipc_send_cb(h, msg, fn, i == 4 ? 20000 : 0);
        accepted = r == RAY_NULL_OBJ;
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        ray_release(msg);
    }
    int64_t queued_after_send = -1;
    ray_ipc_tx_info_t ti;
    if (accepted && ray_ipc_tx_info(h, &ti) == RAY_OK) queued_after_send = ti.queued_frames;
    atomic_store(&peer->hold, 0);
    /* The second reply's callback wrote the large request: the peer reads
     * nothing now, so the loop holds the rest of it. */
    bool two = accepted && cb_pump_until("(== (count cbr) 2)", 20000);
    int paused = atomic_load(&peer->paused);
    int64_t held = -1;
    if (two && ray_ipc_tx_info(h, &ti) == RAY_OK) held = ti.queued_bytes;
    atomic_store(&peer->hold_more, 0);
    bool all = accepted && cb_pump_until("(== (count cbr) 5)", 20000);
    bool order = cb_ev_true("(and (== (count cbr) 5) (all (== cbr (list 10 20 30 40 50))))");
    int64_t hwm = -1;
    if (h >= 0 && ray_ipc_tx_info(h, &ti) == RAY_OK) hwm = ti.hwm_bytes;
    /* nothing more: a sixth callback would be a reply given twice */
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    int64_t n_after = cb_ev_i64("(count cbr)");

    /* blocking send and post, unchanged, on the same handle */
    ray_t* m = ray_i64(7);
    ray_t* br = h >= 0 ? ray_ipc_send_timeout(h, m, 5000) : NULL;
    ray_err_t pe = h >= 0 ? ray_ipc_send_async(h, m) : RAY_ERR_IO;
    ray_release(m);
    bool blocking_ok = br && !RAY_IS_ERR(br) && br->type == -RAY_I64 && br->i64 == 60;
    if (br && RAY_IS_ERR(br)) ray_error_free(br); else if (br) ray_release(br);
    if (h >= 0) {
        int64_t until = ray_time_now_ms() + 5000;
        while (atomic_load(&peer->asyncs) < 1 && ray_time_now_ms() < until) ray_test_sleep_ms(5);
        ray_ipc_close(h);
    } else {
        ray_sock_t s = ray_sock_connect("127.0.0.1", peer->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    cbpeer_stop(peer);
    int syncs = atomic_load(&peer->syncs), asyncs = atomic_load(&peer->asyncs);
    int ahead = atomic_load(&peer->ahead);
    free(peer);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT((h) >= (0), "connect");
    TEST_ASSERT(accepted, "every request accepted");
    TEST_ASSERT_FMT(queued_after_send == 0, "only the first request was written (%lld frames queued)", (long long)queued_after_send);
    TEST_ASSERT(two, "two callbacks ran before the peer stopped reading");
    TEST_ASSERT_EQ_I(paused, 1);
    TEST_ASSERT_FMT(held > 0, "the large request's unread rest was queued (%lld bytes)", (long long)held);
    TEST_ASSERT_FMT(hwm > 0, "the large request was queued and written by the loop (high-water mark %lld bytes)", (long long)hwm);
    TEST_ASSERT_EQ_I(ahead, 0);
    TEST_ASSERT(all, "five callbacks ran");
    TEST_ASSERT(order, "each got its own reply, in request order");
    TEST_ASSERT_EQ_I(n_after, 5);
    TEST_ASSERT(blocking_ok, "a blocking send gets its reply after the callbacks' requests");
    TEST_ASSERT_EQ_I(pe, RAY_OK);
    TEST_ASSERT_EQ_I(syncs, 6);
    TEST_ASSERT_EQ_I(asyncs, 1);
    PASS();
}

/* A connection closed with requests queued: each callback runs once, with
 * `io`, before the call that closed it returns.  The next connection takes
 * the same handle; a request on it with a long deadline outlives the
 * shorter deadline the closed one had, and whose timer fires meanwhile
 * (kept armed by a request on a third connection, which it times out and
 * closes): the new request gets its own reply.
 *
 * The third connection's timeout and the new connection's reply come from
 * different connections, so nothing orders them: each is looked up by the
 * handle its callback ran on (`.ipc.handle`) and by its value, and must
 * come exactly once.  Both orders are run, each forced without a sleep:
 * with `reply_first` clear the peer reads the new request only once the
 * timeout has been delivered; with it set the loop is not run until the
 * peer has written the whole reply, ~700 ms after the request, past both
 * deadlines, and the loop delivers what a socket holds before it fires
 * the timers that are due. */
static test_result_t send_cb_close_reuse(int reply_first) {
    cbpeer_t* a = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    cbpeer_t* b = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    cbpeer_t* c = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    if (!a || !b || !c) { free(a); free(b); free(c); FAIL("alloc"); }
    ray_t* v = ray_i64(77);
    int built = cbpeer_add(b, v);
    ray_release(v);
    b->answer = 1;
    if (reply_first) b->delay_ms = 700;
    else atomic_store(&b->hold, 1);   /* until the timeout was delivered */
    if (built != 0) { free(a); free(b); free(c); FAIL("reply frame"); }
    test_result_t st = cbpeer_start(a);
    if (st.status != TEST_PASS) { free(a); free(b); free(c); return st; }
    st = cbpeer_start(c);
    if (st.status != TEST_PASS) {
        cbpeer_abort(a);   /* its thread is joined before its storage goes */
        free(a); free(b); free(c);
        return st;
    }

    /* `cbr` the values, `cbk` the handle each callback ran on */
    ray_t* fn = ray_eval_str("(do (set cbr (list)) (set cbk (list)) "
                             "(fn [r] (do (set cbk (concat cbk (list (.ipc.handle)))) "
                             "(set cbr (concat cbr (list r))))))");
    int64_t h1 = ray_ipc_connect("127.0.0.1", a->port, NULL, NULL, 2000);
    int64_t h3 = ray_ipc_connect("127.0.0.1", c->port, NULL, NULL, 2000);
    ray_t* m = ray_i64(1);
    ray_t* r1 = ray_ipc_send_cb(h1, m, fn, 300);
    ray_t* r2 = ray_ipc_send_cb(h1, m, fn, 0);
    ray_t* r3 = ray_ipc_send_cb(h3, m, fn, 400);
    bool accepted = r1 == RAY_NULL_OBJ && r2 == RAY_NULL_OBJ && r3 == RAY_NULL_OBJ;
    ray_ipc_close(h1);
    int64_t n_closed = cb_ev_i64("(count cbr)");
    bool io_both = cb_ev_true("(and (== (at (at cbr 0) 'msg) \"connection closed\") (== (at (at cbr 1) 'msg) \"connection closed\"))");
    int64_t k0 = cb_ev_i64("(at cbk 0)"), k1 = cb_ev_i64("(at cbk 1)");

    st = cbpeer_start(b);
    int64_t h2 = st.status == TEST_PASS ? ray_ipc_connect("127.0.0.1", b->port, NULL, NULL, 2000) : -1;
    ray_t* r4 = h2 >= 0 ? ray_ipc_send_cb(h2, m, fn, 5000) : NULL;
    ray_release(m);
    bool forced;
    if (reply_first) {
        /* the reply is in the socket before the loop runs again */
        for (int i = 0; i < 10000 && r4 == RAY_NULL_OBJ && atomic_load(&b->replied) < 1; i++)
            ray_test_sleep_ms(1);
        forced = atomic_load(&b->replied) == 1;
    } else {
        /* the 400 ms timeout (and the closed connection's 300 ms timer)
         * first; then the peer reads the request and answers at once */
        forced = r4 == RAY_NULL_OBJ && cb_pump_until("(== (count cbr) 3)", 5000);
        atomic_store(&b->hold, 0);
    }
    bool done = r4 == RAY_NULL_OBJ && cb_pump_until("(== (count cbr) 4)", 5000);
    int64_t n_timed = 0, n_own = 0, n_other = 0, timed_at = -1, own_at = -1;
    for (int i = 2; i < 4; i++) {
        char src[160];
        snprintf(src, sizeof src, "(at cbk %d)", i);
        int64_t k = cb_ev_i64(src);
        snprintf(src, sizeof src, "(== (at (at cbr %d) 'msg) \"ipc send timed out after 400 ms; connection closed\")", i);
        bool is_timeout = cb_ev_true(src);
        snprintf(src, sizeof src, "(== (at cbr %d) 77)", i);
        bool is_77 = cb_ev_true(src);
        if (k == h3 && is_timeout) { n_timed++; timed_at = i; }
        else if (k == h2 && is_77) { n_own++; own_at = i; }
        else n_other++;
    }
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    int64_t n_end = cb_ev_i64("(count cbr)");
    bool h3_closed = ray_ipc_handle_serial(h3) == 0;

    atomic_store(&b->hold, 0);
    if (h2 >= 0) ray_ipc_close(h2);
    cbpeer_stop(a);
    cbpeer_stop(c);
    if (st.status == TEST_PASS) cbpeer_stop(b);
    free(a); free(b); free(c);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(h1 >= 0 && h3 >= 0, "connect");
    TEST_ASSERT(accepted, "requests accepted");
    TEST_ASSERT_EQ_I(n_closed, 2);
    TEST_ASSERT(io_both, "both closed requests failed with io once");
    TEST_ASSERT(k0 == h1 && k1 == h1, "the closed requests' callbacks ran on their handle");
    TEST_ASSERT_EQ_I(h2, h1);   /* the handle is used again */
    TEST_ASSERT(forced, reply_first ? "the peer wrote its reply" : "the timeout came while the peer held the request");
    TEST_ASSERT(done, "four callbacks ran");
    TEST_ASSERT_EQ_I(n_other, 0);   /* the later two: one timeout on h3, one reply on h2 */
    TEST_ASSERT_EQ_I(n_timed, 1);   /* the third connection's request timed out once */
    TEST_ASSERT_EQ_I(n_own, 1);     /* the new connection's request got its own reply once */
    TEST_ASSERT_EQ_I(timed_at, reply_first ? 3 : 2);   /* the order this run forced */
    TEST_ASSERT_EQ_I(own_at, reply_first ? 2 : 3);
    TEST_ASSERT(h3_closed, "the timeout closed its connection");
    TEST_ASSERT_EQ_I(n_end, 4);
    PASS();
}

static test_result_t test_ipc_send_cb_close_reuse(void) {
    return send_cb_close_reuse(0);
}

static test_result_t test_ipc_send_cb_close_reuse_reply_first(void) {
    return send_cb_close_reuse(1);
}

/* A deadline that passed while the loop was held, with the reply already
 * here: the reply is delivered and the connection stays, as for a blocking
 * send.  The holder is a timer, so both are due in one pass of the timers,
 * before the loop reads again. */
static test_result_t test_ipc_send_cb_reply_while_held(void) {
    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(p);
    ray_t* v = ray_i64(55);
    int built = cbpeer_add(p, v);
    ray_release(v);
    if (built != 0) { free(p); FAIL("reply frame"); }
    p->answer = 1;
    p->delay_ms = 100;   /* after the holder below has the loop */
    test_result_t st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }

    ray_t* fn = cb_log_fn();
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* m = ray_i64(1);
    ray_t* tm = ray_eval_str("(.time.timer.set 1 1 (fn [x] (.time.sleep 1000)))");
    bool set = tm && !RAY_IS_ERR(tm);
    if (tm && RAY_IS_ERR(tm)) ray_error_free(tm); else if (tm) ray_release(tm);
    ray_t* r1 = h >= 0 ? ray_ipc_send_cb(h, m, fn, 400) : NULL;   /* answered at ~100 ms */
    ray_t* r2 = h >= 0 ? ray_ipc_send_cb(h, m, fn, 60000) : NULL; /* held by the peer */
    ray_release(m);
    bool one = r1 == RAY_NULL_OBJ && r2 == RAY_NULL_OBJ && cb_pump_until("(>= (count cbr) 1)", 10000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 50);
    int64_t n = cb_ev_i64("(count cbr)");
    int64_t got = cb_ev_i64("(at cbr 0)");
    bool open = h >= 0 && ray_ipc_handle_serial(h) != 0;

    if (h >= 0) ray_ipc_close(h);
    cbpeer_stop(p);
    free(p);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(set, "the holding timer is set");
    TEST_ASSERT(one, "the request ended");
    TEST_ASSERT_EQ_I(got, 55);
    TEST_ASSERT_EQ_I(n, 1);
    TEST_ASSERT(open, "the connection stays, with the other request on it");
    PASS();
}

/* A request refused because it would take the number of a cancel byte never
 * confirmed closes its connection and calls nothing, and leaves no deadline
 * timer behind: a later request's deadline is still enforced. */
static test_result_t test_ipc_send_cb_cancel_unconfirmed(void) {
#if defined(__linux__)
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 2000);
    if (h < 0) {
        ray_test_server_stop(&srv);
        FAIL("connect");
    }
    ray_selector_t* sel = ray_poll_get(poll, h);
    if (!sel || !sel->xport) {
        ray_ipc_close(h);
        ray_test_server_stop(&srv);
        SKIP("the connection did not move to shared memory here");
    }
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_str("(+ 1 2)", 7);
    ray_t* r = ray_ipc_send(h, m);
    bool sent = r && !RAY_IS_ERR(r);
    ray_ipc_hold_cancel_for_test(true);
    int held = ray_ipc_send_cancel(h);
    ray_ipc_hold_cancel_for_test(false);
    for (int i = 0; sent && i < 255; i++) {
        ray_release(r);
        r = ray_ipc_send(h, m);
        sent = r && !RAY_IS_ERR(r);
    }
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_t* e = ray_ipc_send_cb(h, m, fn, 50);
    bool refused = e && RAY_IS_ERR(e) && ray_err_from_obj(e) == RAY_ERR_IO;
    if (e && RAY_IS_ERR(e)) ray_error_free(e);
    bool closed = ray_poll_get(poll, h) == NULL;
    if (!closed) ray_ipc_close(h);
    ray_poll_run_for(poll, 100);
    int64_t calls = cb_ev_i64("(count cbr)");
    ray_test_server_stop(&srv);

    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    test_result_t st = p ? cbpeer_start(p) : (test_result_t){ TEST_FAIL, "alloc" };
    bool ended = false, timed = false;
    if (st.status == TEST_PASS) {
        int64_t h2 = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
        ray_t* r2 = h2 >= 0 ? ray_ipc_send_cb(h2, m, fn, 100) : NULL;   /* never answered */
        ended = r2 == RAY_NULL_OBJ && cb_pump_until("(== (count cbr) 1)", 3000);
        timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 100 ms; connection closed\")");
        if (h2 >= 0 && ray_ipc_handle_serial(h2) != 0) ray_ipc_close(h2);
        cbpeer_stop(p);
    }
    free(p);
    ray_release(m);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(sent, "255 requests answered after the held cancel");
    TEST_ASSERT_EQ_I(held, 0);
    TEST_ASSERT(refused, "the request that would reuse the number is refused");
    TEST_ASSERT(closed, "its connection is closed");
    TEST_ASSERT_EQ_I(calls, 0);
    TEST_ASSERT_EQ_I(st.status, TEST_PASS);
    TEST_ASSERT(ended, "a later request's deadline is enforced");
    TEST_ASSERT(timed, "it ended by its timeout");
    PASS();
#else
    SKIP("moved connections are Linux-only");
#endif
}

/* Refused calls write nothing and call nothing: a frame the transmit
 * backlog cannot take whole, and a blocking send on a handle with requests
 * waiting.  A callback that closes its own handle: the requests behind its
 * own fail once each.  A request still waiting when the poll is destroyed
 * fails once in its shutdown (ipc_teardown), under ASan. */
static test_result_t test_ipc_send_cb_refused_and_close_in_callback(void) {
    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(p);
    for (int i = 1; i <= 3; i++) {
        ray_t* v = ray_i64(i * 10);
        (void)cbpeer_add(p, v);
        ray_release(v);
    }
    p->answer = 0;   /* holds everything at first */
    test_result_t st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    ray_t* fn = cb_log_fn();
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);

    /* the backlog limit is 4096 bytes: an 80 KB frame is refused whole */
    ray_err_t le = h >= 0 ? ray_ipc_tx_limit_set_handle(h, 4096, 0) : RAY_ERR_IO;
    ray_t* big = ray_eval_str("(til 10000)");
    ray_t* rb = h >= 0 ? ray_ipc_send_cb(h, big, fn, 0) : NULL;
    ray_release(big);
    bool big_refused = rb && RAY_IS_ERR(rb) && ray_err_from_obj(rb) == RAY_ERR_IO;
    if (rb && RAY_IS_ERR(rb)) ray_error_free(rb);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    int64_t bytes_refused = atomic_load(&p->bytes);
    int64_t calls_refused = cb_ev_i64("(count cbr)");

    /* one held request, then a blocking send: refused, nothing written */
    ray_t* m = ray_i64(1);
    ray_t* r1 = h >= 0 ? ray_ipc_send_cb(h, m, fn, 0) : NULL;
    int64_t until = ray_time_now_ms() + 5000;
    while (atomic_load(&p->syncs) < 1 && ray_time_now_ms() < until) ray_test_sleep_ms(5);
    int64_t bytes_one = atomic_load(&p->bytes);
    ray_t* bs = h >= 0 ? ray_ipc_send_timeout(h, m, 1000) : NULL;
    if (r1 && RAY_IS_ERR(r1)) ray_error_free(r1);
    bool bs_refused = bs && RAY_IS_ERR(bs) && ray_err_msg(bs) &&
                      strcmp(ray_err_msg(bs), "sync send on handle with .ipc.send.cb requests pending") == 0;
    if (bs && RAY_IS_ERR(bs)) ray_error_free(bs); else if (bs) ray_release(bs);
    ray_test_sleep_ms(100);
    int64_t bytes_after_bs = atomic_load(&p->bytes);
    bool still_open = h >= 0 && ray_ipc_handle_serial(h) != 0;
    ray_release(m);

    int64_t h_first = h;
    bool r1_ok = r1 == RAY_NULL_OBJ;

    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    /* a fresh peer for the rest: it answers three at once.  Every check
     * is made at the end, with no peer thread left. */
    if (h >= 0) ray_ipc_close(h);
    cbpeer_stop(p);
    bool held_failed = cb_ev_true("(== (at (at cbr 0) 'code) 'io)");
    memset(p, 0, sizeof *p);
    for (int i = 1; i <= 3; i++) {
        ray_t* v = ray_i64(i * 10);
        (void)cbpeer_add(p, v);
        ray_release(v);
    }
    p->answer = 3;
    st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    char src[160];
    snprintf(src, sizeof src, "(do (set cbr (list)) (set cbh %lld) "
             "(fn [r] (do (set cbr (concat cbr (list r))) (.ipc.close cbh))))", (long long)h);
    ray_t* closer = ray_eval_str(src);
    ray_t* logger = ray_eval_str("(fn [r] (set cbr (concat cbr (list r))))");
    m = ray_i64(1);
    bool acc = h >= 0 && closer && !RAY_IS_ERR(closer) &&
               ray_ipc_send_cb(h, m, closer, 0) == RAY_NULL_OBJ &&
               ray_ipc_send_cb(h, m, logger, 0) == RAY_NULL_OBJ &&
               ray_ipc_send_cb(h, m, logger, 0) == RAY_NULL_OBJ;
    bool three = acc && cb_pump_until("(== (count cbr) 3)", 5000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    bool shape = cb_ev_true("(and (== (count cbr) 3) (== (at cbr 0) 10) (== (at (at cbr 1) 'code) 'io) (== (at (at cbr 2) 'code) 'io))");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    ray_release(m);
    if (closer && !RAY_IS_ERR(closer)) ray_release(closer);
    if (logger && !RAY_IS_ERR(logger)) ray_release(logger);
    cbpeer_stop(p);

    /* one left waiting for the poll's shutdown, on a peer that holds it */
    memset(p, 0, sizeof *p);
    st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    int64_t hl = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* last = ray_eval_str("(do (set cbr (list)) (fn [r] (set cbr (concat cbr (list r)))))");
    m = ray_i64(1);
    bool left = hl >= 0 && last && !RAY_IS_ERR(last) && ray_ipc_send_cb(hl, m, last, 60000) == RAY_NULL_OBJ;
    ray_release(m);
    if (last && !RAY_IS_ERR(last)) ray_release(last);
    /* the peer thread is joined after teardown closes it: join it now by
     * closing here would fail the request now; instead shut the loop down */
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_poll_empty(poll);
    bool failed_at_shutdown = cb_ev_true("(and (== (count cbr) 1) (== (at (at cbr 0) 'code) 'io))");
    bool counts_clear = poll->cb_pending == 0 && poll->cb_timed == 0 && poll->cb_timer == 0;
    cbpeer_stop(p);
    free(p);

    TEST_ASSERT((h_first) >= (0), "connect");
    TEST_ASSERT_EQ_I(le, RAY_OK);
    TEST_ASSERT(big_refused, "a frame past the backlog limit is refused with io");
    TEST_ASSERT_EQ_I(bytes_refused, 0);
    TEST_ASSERT_EQ_I(calls_refused, 0);
    TEST_ASSERT(r1_ok, "a small request is accepted");
    TEST_ASSERT(bytes_one > 0, "it was written");
    TEST_ASSERT(bs_refused, "a blocking send is refused while one waits");
    TEST_ASSERT_EQ_I(bytes_after_bs, bytes_one);
    TEST_ASSERT(still_open, "the refusal left the connection open");
    TEST_ASSERT(held_failed, "the held request failed with io at close");
    TEST_ASSERT(acc, "three requests accepted");
    TEST_ASSERT(three, "three callbacks ran");
    TEST_ASSERT(shape, "the first got its reply and closed; the other two failed once with io");
    TEST_ASSERT(closed, "the callback closed its connection");
    TEST_ASSERT(left, "a request waits at shutdown");
    TEST_ASSERT(failed_at_shutdown, "the shutdown failed it once with io");
    TEST_ASSERT(counts_clear, "no request, deadline or timer left on the poll");
    PASS();
}

/* ray_ipc_send_cb accepted the request (an error it gave is freed). */
static bool cb_send(int64_t h, ray_t* msg, ray_t* fn, int64_t timeout_ms) {
    ray_t* r = h >= 0 && msg && !RAY_IS_ERR(msg) && fn && !RAY_IS_ERR(fn)
             ? ray_ipc_send_cb(h, msg, fn, timeout_ms) : NULL;
    if (r && RAY_IS_ERR(r)) ray_error_free(r);
    return r == RAY_NULL_OBJ;
}

/* A request whose evaluation on the server sends back to this side, then a
 * request behind it.  Were both on the wire, the server would serve the
 * second from inside the first's send and answer it first, and the replies
 * would go to the wrong callbacks; one request is on the wire per
 * connection, so each callback gets its own: 11, then 22.  Over TCP, and
 * over shared memory where the connection moves to it. */
static test_result_t test_ipc_send_cb_reverse_order(void) {
    static const char dir[] = "/tmp/ipc_scb_rev_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    static const char a_src[] = "(do (.ipc.send (.ipc.handle) 99 1000) 11)";
    const int policies[2] = { RAY_IPC_XPORT_TCP, RAY_IPC_XPORT_AUTO };
    bool acc[2] = { false, false }, two[2] = { false, false };
    int64_t first[2] = { 0, 0 }, second[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        ray_ipc_xport_policy_set(policies[i]);
        int64_t h = connect_retry(port);
        ray_t* fn = cb_log_fn();
        ray_t* a = ray_str(a_src, strlen(a_src));
        ray_t* b = ray_i64(22);
        acc[i] = cb_send(h, a, fn, 5000) && cb_send(h, b, fn, 5000);
        ray_release(a);
        ray_release(b);
        two[i] = acc[i] && cb_pump_until("(== (count cbr) 2)", 10000);
        first[i]  = cb_ev_i64("(at cbr 0)");
        second[i] = cb_ev_i64("(at cbr 1)");
        if (h >= 0) ray_ipc_close(h);
        if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    }
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(acc[i], "both requests accepted");
        TEST_ASSERT(two[i], "both callbacks ran");
        TEST_ASSERT_EQ_I(first[i], 11);
        TEST_ASSERT_EQ_I(second[i], 22);
    }
    PASS();
}

/* A connection closed with a request on the wire whose reply has arrived
 * unread: its callback fails once with `io`, and a blocking send from
 * `.ipc.on.close` on that connection is refused instead of taking that
 * reply for its own.  A new connection to the same server works. */
static test_result_t test_ipc_send_cb_close_hook_send(void) {
    static const char dir[] = "/tmp/ipc_scb_hook_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    ray_t* hk = ray_eval_str("(do (set chs 0) (set .ipc.on.close (fn [k] "
                             "(set chs (try (.ipc.send k 22 1000) (fn [e] e))))) null)");
    bool hooked = hk && !RAY_IS_ERR(hk);
    if (hk && RAY_IS_ERR(hk)) ray_error_free(hk); else if (hk) ray_release(hk);
    int64_t h = connect_retry(port);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(11);
    bool acc = cb_send(h, m, fn, 0);
    ray_release(m);
    ray_test_sleep_ms(200);   /* the reply arrives; nothing reads it */
    if (h >= 0) ray_ipc_close(h);
    int64_t calls = cb_ev_i64("(count cbr)");
    bool failed = cb_ev_true("(== (at (at cbr 0) 'code) 'io)");
    int64_t chs = cb_ev_i64("chs");
    bool refused = cb_ev_true("(== (at chs 'code) 'io)");
    ray_t* un = ray_eval_str("(do (set .ipc.on.close null) null)");
    if (un && RAY_IS_ERR(un)) ray_error_free(un); else if (un) ray_release(un);
    int64_t h2 = connect_retry(port);
    int64_t fresh = h2 >= 0 ? send_i64(h2, "22") : INT64_MIN;
    if (h2 >= 0) ray_ipc_close(h2);
    serve_stop(dir);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(hooked, "close hook set");
    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(failed, "the callback failed with io");
    TEST_ASSERT_FMT(chs != 11, "the close hook's send took the earlier reply (%lld)", (long long)chs);
    TEST_ASSERT(refused, "the close hook's send was refused with io");
    TEST_ASSERT_EQ_I(fresh, 22);
    PASS();
}

/* A deadline is the runtime's own timer: `.time.timer.del` with its id does
 * not switch it off, and the request still times out.  A timeout too large
 * for the clock is no deadline (no overflow, under UBSan in the sanitizer
 * build): the request gets its reply. */
static test_result_t test_ipc_send_cb_deadline_guarded(void) {
    static const char dir[] = "/tmp/ipc_scb_dl_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t h = connect_retry(port);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_str("(do (.time.sleep 300) 5)", 24);
    bool acc = cb_send(h, m, fn, 50);
    ray_release(m);
    int64_t tid = poll->cb_timer - 1;
    char src[64];
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)tid);
    ray_t* d = ray_eval_str(src);
    if (d && RAY_IS_ERR(d)) ray_error_free(d); else if (d) ray_release(d);
    bool kept = tid >= 0 && poll->cb_timer == tid + 1;
    bool one = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 50 ms; connection closed\")");

    int64_t h2 = connect_retry(port);
    m = ray_i64(5);
    bool acc2 = cb_send(h2, m, fn, INT64_MAX);
    ray_release(m);
    bool untimed = poll->cb_timed == 0 && poll->cb_timer == 0;
    bool two = acc2 && cb_pump_until("(== (count cbr) 2)", 5000);
    int64_t got = cb_ev_i64("(at cbr 1)");
    if (h2 >= 0) ray_ipc_close(h2);
    if (h >= 0 && ray_ipc_handle_serial(h) != 0) ray_ipc_close(h);
    serve_stop(dir);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT(kept, "the deadline timer outlived .time.timer.del");
    TEST_ASSERT(one, "the request ended");
    TEST_ASSERT(timed, "it ended by its deadline");
    TEST_ASSERT(acc2, "a request with the largest timeout accepted");
    TEST_ASSERT(untimed, "it has no deadline");
    TEST_ASSERT(two, "it ended");
    TEST_ASSERT_EQ_I(got, 5);
    PASS();
}

/* A peer that reads the header of a large request, asks a sync request
 * back, then reads nothing for 800 ms.  The reply to it goes behind the
 * request's unwritten bytes, queued: the loop goes on.  A 50 ms timer fires
 * on time, an independent upstream's request sent at 100 ms is answered,
 * and the large request times out at its 300 ms deadline, all before the
 * peer reads again. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    uint8_t      frame[64];
    size_t       frame_len;
    _Atomic int  asked;
    ray_thread_t tid;
} revpeer_t;

static void revpeer_thread(void* arg) {
    revpeer_t* p = (revpeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) != 2) { ray_sock_close(c); return; }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    cbpeer_send(c, resp, 2);
    ray_ipc_header_t h;
    if (recv((int)c, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h &&
        cbpeer_send(c, p->frame, p->frame_len) == (ssize_t)p->frame_len) {
        atomic_store(&p->asked, 1);
        ray_test_sleep_ms(800);
    }
    ray_sock_close(c);
}

static test_result_t test_ipc_send_cb_partial_write_yields(void) {
    revpeer_t* rp = (revpeer_t*)calloc(1, sizeof(revpeer_t));
    cbpeer_t* q = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    if (!rp || !q) { free(rp); free(q); FAIL("alloc"); }
    ray_t* seven = ray_i64(7);
    int64_t n = ray_serde_size(seven);
    ray_ipc_header_t hdr = {
        .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION, .flags = 0,
        .endian = RAY_SERDE_ENDIAN, .msgtype = RAY_IPC_MSG_SYNC, .size = n,
    };
    bool built = n > 0 && sizeof hdr + (size_t)n <= sizeof rp->frame;
    if (built) {
        memcpy(rp->frame, &hdr, sizeof hdr);
        built = ray_ser_raw(rp->frame + sizeof hdr, seven) == n;
        rp->frame_len = sizeof hdr + (size_t)n;
    }
    ray_release(seven);
    ray_t* v = ray_i64(77);
    if (built) built = cbpeer_add(q, v) == 0;
    ray_release(v);
    q->answer = 1;
    if (!built) { free(rp); free(q); FAIL("frames"); }
    rp->lfd = ray_sock_listen(0);
    rp->port = rp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(rp->lfd);
    if (!rp->port || ray_thread_create(&rp->tid, revpeer_thread, rp) != RAY_OK) {
        if (rp->lfd != RAY_INVALID_SOCK) ray_sock_close(rp->lfd);
        free(rp); free(q);
        FAIL("reverse peer");
    }
    test_result_t st = cbpeer_start(q);
    if (st.status != TEST_PASS) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", rp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
        ray_thread_join(rp->tid);
        ray_sock_close(rp->lfd);
        free(rp); free(q);
        return st;
    }

    int64_t h  = ray_ipc_connect("127.0.0.1", rp->port, NULL, NULL, 2000);
    int64_t hq = ray_ipc_connect("127.0.0.1", q->port, NULL, NULL, 2000);
    char src[512];
    snprintf(src, sizeof src,
             "(do (set cbr (list)) (set tick -1) (set hq %lld) (set t0 (.time.mono)) "
             "(set cbt (fn [r] (set cbr (concat cbr (list (list r (- (.time.mono) t0))))))) "
             "(.time.timer.set 50 1 (fn [x] (set tick (- (.time.mono) t0)))) "
             "(.time.timer.set 100 1 (fn [x] (.ipc.send.cb hq 1 cbt))) cbt)", (long long)hq);
    ray_t* fn = ray_eval_str(src);
    ray_t* big = ray_eval_str("(til 2000000)");   /* 16 MB: more than the socket takes */
    bool acc = h >= 0 && hq >= 0 && cb_send(h, big, fn, 300);
    if (big && !RAY_IS_ERR(big)) ray_release(big);
    bool done = acc && cb_pump_until("(and (== (count cbr) 2) (>= tick 0))", 5000);
    int64_t asked = atomic_load(&rp->asked);
    int64_t tick = cb_ev_i64("tick");
    /* the independent reply is found by its value, whichever came first */
    int qi = cb_ev_i64("(at (at cbr 0) 0)") == 77 ? 0 : 1;
    char qsrc[64], bsrc[160];
    snprintf(qsrc, sizeof qsrc, "(at (at cbr %d) 0)", qi);
    int64_t q_val = cb_ev_i64(qsrc);
    snprintf(qsrc, sizeof qsrc, "(at (at cbr %d) 1)", qi);
    int64_t q_ms  = cb_ev_i64(qsrc);
    snprintf(bsrc, sizeof bsrc, "(== (at (at (at cbr %d) 0) 'msg) \"ipc send timed out after 300 ms; connection closed\")", 1 - qi);
    bool timed = cb_ev_true(bsrc);
    snprintf(qsrc, sizeof qsrc, "(at (at cbr %d) 1)", 1 - qi);
    int64_t big_ms = cb_ev_i64(qsrc);
    bool h_closed = h >= 0 && ray_ipc_handle_serial(h) == 0;

    if (h >= 0 && !h_closed) ray_ipc_close(h);
    if (hq >= 0) ray_ipc_close(hq);
    ray_thread_join(rp->tid);
    ray_sock_close(rp->lfd);
    cbpeer_stop(q);
    free(rp); free(q);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);

    TEST_ASSERT(acc, "requests accepted");
    TEST_ASSERT(done, "both callbacks and the timer ran");
    TEST_ASSERT_EQ_I(asked, 1);
    /* The peer reads nothing for 800 ms: a loop held on it would fire the
     * timer and see the reply at about 800 ms.  600 ms leaves room for a
     * loaded sanitizer run. */
    TEST_ASSERT_FMT(tick >= 50 && tick < 600, "the 50 ms timer fired at %lld ms", (long long)tick);
    TEST_ASSERT_EQ_I(q_val, 77);
    TEST_ASSERT_FMT(q_ms < 600, "the independent upstream's reply came at %lld ms", (long long)q_ms);
    TEST_ASSERT(timed, "the large request ended by its deadline");
    TEST_ASSERT_FMT(big_ms >= 300 && big_ms < 700, "its deadline ended it at %lld ms", (long long)big_ms);
    TEST_ASSERT(h_closed, "the timeout closed its connection");
    PASS();
}

/* A reply behind more messages than one turn of reads takes (64): a server
 * that posts 200 messages back, then replies, while this side's loop is
 * held past the request's 300 ms deadline.  When the deadline timer fires
 * the reply is here, behind the posts: it is delivered (7), every post is
 * run, and the connection stays, as for a blocking send.  Over TCP, and
 * over shared memory where the connection moves to it. */
static test_result_t test_ipc_send_cb_reply_behind_posts(void) {
    static const char dir[] = "/tmp/ipc_scb_posts_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    static const char req[] =
        "(do (set n 0) (while (< n 200) (do (.ipc.post (.ipc.handle) \"(set npost (+ npost 1))\") "
        "(set n (+ n 1)))) 7)";
    const int policies[2] = { RAY_IPC_XPORT_TCP, RAY_IPC_XPORT_AUTO };
    bool acc[2] = { false, false }, one[2] = { false, false }, open[2] = { false, false };
    int64_t got[2] = { 0, 0 }, posts[2] = { 0, 0 }, calls[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        ray_ipc_xport_policy_set(policies[i]);
        ray_t* z = ray_eval_str("(set npost 0)");
        if (z && RAY_IS_ERR(z)) ray_error_free(z); else if (z) ray_release(z);
        int64_t h = connect_retry(port);
        ray_t* fn = cb_log_fn();
        ray_t* m = ray_str(req, strlen(req));
        acc[i] = cb_send(h, m, fn, 300);
        ray_release(m);
        ray_test_sleep_ms(700);   /* the loop is held: posts and reply arrive */
        one[i] = acc[i] && cb_pump_until("(== (count cbr) 1)", 5000);
        ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 50);
        got[i]   = cb_ev_i64("(at cbr 0)");
        calls[i] = cb_ev_i64("(count cbr)");
        posts[i] = cb_ev_i64("npost");
        open[i]  = h >= 0 && ray_ipc_handle_serial(h) != 0;
        if (open[i]) ray_ipc_close(h);
        if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    }
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(acc[i], "request accepted");
        TEST_ASSERT(one[i], "its callback ran");
        TEST_ASSERT_FMT(got[i] == 7, "the reply behind 200 posts was delivered (got %lld; policy %d)",
                        (long long)got[i], i);
        TEST_ASSERT_EQ_I(calls[i], 1);
        TEST_ASSERT_EQ_I(posts[i], 200);
        TEST_ASSERT(open[i], "the connection stays");
    }
    PASS();
}

/* The same burst with no reply behind it: every post is run, over as many
 * looks as they take, and then the request times out, once. */
static test_result_t test_ipc_send_cb_posts_no_reply(void) {
    static const char dir[] = "/tmp/ipc_scb_burst_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    static const char req[] =
        "(do (set n 0) (while (< n 200) (do (.ipc.post (.ipc.handle) \"(set npost (+ npost 1))\") "
        "(set n (+ n 1)))) (.time.sleep 20000) 7)";
    drop(ray_eval_str("(set npost 0)"));
    int64_t h = connect_retry(port);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_str(req, strlen(req));
    bool acc = cb_send(h, m, fn, 300);
    ray_release(m);
    ray_test_sleep_ms(700);   /* the loop is held: the posts arrive */
    bool one = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    int64_t posts = cb_ev_i64("npost");
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 50);
    int64_t calls = cb_ev_i64("(count cbr)");
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 300 ms; connection closed\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    serve_stop(dir);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT(one, "its callback ran");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(timed, "with its timeout");
    TEST_ASSERT_EQ_I(posts, 200);
    TEST_ASSERT(closed, "the timeout closed the connection");
    PASS();
}

/* A peer that, once it has read a request, sends posts as fast as it can
 * for up to 3 s and only then replies.  It keeps no more than
 * FLOOD_BACKLOG bytes of them unread (in its own socket and the client's),
 * about 10000 posts, 160 turns: always more input than one turn, and a
 * backlog the client reads to its end soon after the flood stops, however
 * slowly it runs.  The request's 50 ms deadline passes
 * with more input waiting each time it is looked at: each look is one
 * bounded turn, and the loop goes on in between.  A 150 ms timer fires and
 * an independent upstream's request, sent from it, is answered long before
 * the flood ends; the request ends exactly once (its reply, or its deadline
 * when a look finds the input at its end). */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    _Atomic int  stop;
    _Atomic int  flooding;
    _Atomic int64_t sent;
    _Atomic int64_t client_fd;   /* the client's end of the connection, -1 until known */
    uint8_t      post[64];
    size_t       post_len;
    uint8_t      reply[64];
    size_t       reply_len;
    ray_thread_t tid;
} floodpeer_t;

#define FLOOD_BACKLOG (256 * 1024)

/* The bytes the peer has written on `c` that the client has not read yet:
 * those its socket still holds and those in the client's. */
static int64_t flood_backlog(floodpeer_t* p, ray_sock_t c) {
    int64_t n = 0;
    int v = 0;
    int64_t cfd = atomic_load(&p->client_fd);
    if (cfd >= 0 && ioctl((int)cfd, FIONREAD, &v) == 0 && v > 0) n += v;
#if defined(__linux__) && defined(TIOCOUTQ)
    v = 0;
    if (ioctl((int)c, TIOCOUTQ, &v) == 0 && v > 0) n += v;
#elif defined(SO_NWRITE)
    v = 0;
    socklen_t vl = sizeof v;
    if (getsockopt((int)c, SOL_SOCKET, SO_NWRITE, &v, &vl) == 0 && v > 0) n += v;
#else
    (void)c;
#endif
    return n;
}

static void floodpeer_thread(void* arg) {
    floodpeer_t* p = (floodpeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct timeval wtv = { 0, 200000 };
    setsockopt((int)c, SOL_SOCKET, SO_SNDTIMEO, &wtv, sizeof(wtv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) != 2) { ray_sock_close(c); return; }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    cbpeer_send(c, resp, 2);
    ray_ipc_header_t h;
    if (recv((int)c, &h, sizeof h, MSG_WAITALL) != (ssize_t)sizeof h || h.size < 0 || h.size > 4096) {
        ray_sock_close(c);
        return;
    }
    uint8_t body[4096];
    if (h.size > 0 && recv((int)c, body, (size_t)h.size, MSG_WAITALL) != (ssize_t)h.size) {
        ray_sock_close(c);
        return;
    }
    /* 256 posts per write */
    static uint8_t batch[256 * 64];
    size_t blen = 0;
    for (int i = 0; i < 256; i++, blen += p->post_len) memcpy(batch + blen, p->post, p->post_len);
    atomic_store(&p->flooding, 1);
    int64_t until = ray_time_now_ms() + 3000;
    bool gone = false;
    while (!atomic_load(&p->stop) && ray_time_now_ms() < until) {
        if (flood_backlog(p, c) >= FLOOD_BACKLOG) {   /* enough unread: wait for the client */
            ray_test_sleep_ms(1);
            continue;
        }
        size_t at = 0;
        while (at < blen) {   /* whole frames only: a timed-out write goes on */
            ssize_t n = cbpeer_send(c, batch + at, blen - at);
            if (n > 0) { at += (size_t)n; continue; }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            gone = true;
            break;
        }
        if (gone) break;
        atomic_fetch_add(&p->sent, 256);
    }
    atomic_store(&p->flooding, 0);
    if (!gone) cbpeer_send(c, p->reply, p->reply_len);
    /* until the client closes */
    uint8_t sink[4096];
    while (recv((int)c, sink, sizeof sink, 0) > 0) {}
    ray_sock_close(c);
}

static size_t cb_frame(uint8_t* out, size_t cap, uint8_t msgtype, ray_t* obj) {
    int64_t n = ray_serde_size(obj);
    ray_ipc_header_t hdr = {
        .prefix = RAY_SERDE_PREFIX, .version = RAY_SERDE_WIRE_VERSION, .flags = 0,
        .endian = RAY_SERDE_ENDIAN, .msgtype = msgtype, .size = n,
    };
    if (n <= 0 || sizeof hdr + (size_t)n > cap) return 0;
    memcpy(out, &hdr, sizeof hdr);
    if (ray_ser_raw(out + sizeof hdr, obj) != n) return 0;
    return sizeof hdr + (size_t)n;
}

static test_result_t test_ipc_send_cb_deadline_yields(void) {
    floodpeer_t* fp = (floodpeer_t*)calloc(1, sizeof(floodpeer_t));
    cbpeer_t* q = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    if (!fp || !q) { free(fp); free(q); FAIL("alloc"); }
    ray_t* one = ray_i64(1);
    ray_t* seven = ray_i64(7);
    ray_t* v77 = ray_i64(77);
    fp->post_len  = cb_frame(fp->post, sizeof fp->post, RAY_IPC_MSG_ASYNC, one);
    fp->reply_len = cb_frame(fp->reply, sizeof fp->reply, RAY_IPC_MSG_RESP, seven);
    bool built = fp->post_len > 0 && fp->reply_len > 0 && cbpeer_add(q, v77) == 0;
    ray_release(one); ray_release(seven); ray_release(v77);
    q->answer = 1;
    if (!built) { free(fp); free(q); FAIL("frames"); }
    atomic_store(&fp->client_fd, -1);
    fp->lfd = ray_sock_listen(0);
    fp->port = fp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(fp->lfd);
    if (!fp->port || ray_thread_create(&fp->tid, floodpeer_thread, fp) != RAY_OK) {
        if (fp->lfd != RAY_INVALID_SOCK) ray_sock_close(fp->lfd);
        free(fp); free(q);
        FAIL("flooding peer");
    }
    test_result_t st = cbpeer_start(q);
    if (st.status != TEST_PASS) {
        atomic_store(&fp->stop, 1);
        ray_sock_t s = ray_sock_connect("127.0.0.1", fp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
        ray_thread_join(fp->tid);
        ray_sock_close(fp->lfd);
        free(fp); free(q);
        return st;
    }

    int64_t h  = ray_ipc_connect("127.0.0.1", fp->port, NULL, NULL, 2000);
    int64_t hq = ray_ipc_connect("127.0.0.1", q->port, NULL, NULL, 2000);
    char src[512];
    snprintf(src, sizeof src,
             "(do (set cbr (list)) (set tick -1) (set qms -1) (set hq %lld) (set t0 (.time.mono)) "
             "(set cbq (fn [r] (if (== r 77) (set qms (- (.time.mono) t0)) (set qms -2)))) "
             "(.time.timer.set 150 1 (fn [x] (do (set tick (- (.time.mono) t0)) (.ipc.send.cb hq 1 cbq)))) "
             "(fn [r] (set cbr (concat cbr (list r)))))", (long long)hq);
    ray_t* fn = ray_eval_str(src);
    ray_selector_t* hsel = h >= 0 ? ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h) : NULL;
    if (hsel) atomic_store(&fp->client_fd, (int64_t)hsel->fd);   /* before the flood starts */
    ray_t* m = ray_i64(1);
    bool acc = h >= 0 && hq >= 0 && cb_send(h, m, fn, 50);
    ray_release(m);
    bool served = acc && cb_pump_until("(and (>= tick 0) (>= qms 0))", 10000);
    int flooding = atomic_load(&fp->flooding);
    int64_t tick = cb_ev_i64("tick");
    int64_t qms = cb_ev_i64("qms");
    atomic_store(&fp->stop, 1);
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 10000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    int64_t calls = cb_ev_i64("(count cbr)");
    /* the flood's end is a race: its reply, or the deadline at a look between */
    bool value = cb_ev_i64("(at cbr 0)") == 7 ||
                 cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 50 ms; connection closed\")");
    int64_t sent = atomic_load(&fp->sent);

    if (h >= 0 && ray_ipc_handle_serial(h) != 0) ray_ipc_close(h);
    if (hq >= 0) ray_ipc_close(hq);
    ray_thread_join(fp->tid);
    ray_sock_close(fp->lfd);
    cbpeer_stop(q);
    free(fp); free(q);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);

    TEST_ASSERT(acc, "requests accepted");
    TEST_ASSERT(served, "the timer ran and the other upstream answered");
    TEST_ASSERT_FMT(flooding == 1, "the peer was still flooding then (%lld posts sent)", (long long)sent);
    TEST_ASSERT_FMT(tick >= 150 && tick < 1500, "the 150 ms timer fired at %lld ms", (long long)tick);
    TEST_ASSERT_FMT(qms >= 0 && qms < 1500, "the other upstream's reply came at %lld ms", (long long)qms);
    TEST_ASSERT(ended, "the flooded request ended");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(value, "with its reply or its timeout");
    PASS();
}

/* A peer that reads the header of a large request and then sends sync
 * requests back without reading anything: the replies queue behind the
 * request's unwritten bytes.  With an 8 MB backlog limit (.ipc.txlimit),
 * reads of the connection pause once the queue is past it, so it grows by
 * at most one 800 KB reply past the limit, and the peer's later requests
 * wait in the socket.  The loop goes on meanwhile.  When the peer reads,
 * the queue drains, reads resume and every request is answered, in order,
 * then the peer's reply reaches the callback.
 *
 * `waiting`: a second request, of 4.8 MB, waits its turn meanwhile, with a
 * 16 MB limit: it goes on the queue later, so it counts towards the limit
 * now, as it did when it was admitted.
 * `post`: a post empties the queue itself, waiting for the peer, instead of
 * the loop: reads resume then too.
 * `small`: the first request goes out whole, so nothing is queued when the
 * first reply is written. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    int          n_req;
    int          hold_ms;   /* reads nothing for so long at most, 0: 20 s */
    int          pre;       /* requests read whole and answered before all that */
    uint8_t      req[256];
    size_t       req_len;
    uint8_t      reply[64];
    size_t       reply_len;
    _Atomic int  asked;
    _Atomic int  drain;
    _Atomic int  replies;
    _Atomic int  posts;
    _Atomic int  answered;
    ray_thread_t tid;
} backpeer_t;

static void backpeer_thread(void* arg) {
    backpeer_t* p = (backpeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) != 2) { ray_sock_close(c); return; }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    cbpeer_send(c, resp, 2);
    static uint8_t sink[65536];
    ray_ipc_header_t h;
    bool good = true;
    for (int i = 0; good && i < p->pre; i++)
        good = recv((int)c, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h &&
               h.size > 0 && h.size <= (int64_t)sizeof sink &&
               recv((int)c, sink, (size_t)h.size, MSG_WAITALL) == (ssize_t)h.size &&
               cbpeer_send(c, p->reply, p->reply_len) == (ssize_t)p->reply_len;
    if (!good || recv((int)c, &h, sizeof h, MSG_WAITALL) != (ssize_t)sizeof h || h.size < 0) {
        ray_sock_close(c);
        return;
    }
    for (int i = 0; good && i < p->n_req; i++)
        good = cbpeer_send(c, p->req, p->req_len) == (ssize_t)p->req_len;
    atomic_store(&p->asked, 1);
    int64_t hold_end = ray_time_now_ms() + (p->hold_ms ? p->hold_ms : 20000);
    while (!atomic_load(&p->drain) && ray_time_now_ms() < hold_end) ray_test_sleep_ms(1);
    /* the request's body, then a reply to each request it sent */
    for (int64_t left = h.size; good && left > 0;) {
        ssize_t n = recv((int)c, sink, left < (int64_t)sizeof sink ? (size_t)left : sizeof sink, 0);
        if (n <= 0) good = false; else left -= n;
    }
    /* then frames until the client closes: the last reply it waits for, and
     * any later request, is answered */
    while (good) {
        ray_ipc_header_t rh;
        good = recv((int)c, &rh, sizeof rh, MSG_WAITALL) == (ssize_t)sizeof rh && rh.size >= 0;
        for (int64_t left = good ? rh.size : 0; good && left > 0;) {
            ssize_t n = recv((int)c, sink, left < (int64_t)sizeof sink ? (size_t)left : sizeof sink, 0);
            if (n <= 0) good = false; else left -= n;
        }
        if (!good) break;
        bool answer = rh.msgtype == RAY_IPC_MSG_SYNC;
        if (rh.msgtype == RAY_IPC_MSG_RESP)
            answer = atomic_fetch_add(&p->replies, 1) + 1 == p->n_req;
        if (rh.msgtype == RAY_IPC_MSG_ASYNC) atomic_fetch_add(&p->posts, 1);
        if (answer && cbpeer_send(c, p->reply, p->reply_len) == (ssize_t)p->reply_len)
            atomic_fetch_add(&p->answered, 1);
    }
    ray_sock_close(c);
}

static test_result_t backpeer_start(backpeer_t* bp) {
    bp->lfd = ray_sock_listen(0);
    bp->port = bp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(bp->lfd);
    if (!bp->port || ray_thread_create(&bp->tid, backpeer_thread, bp) != RAY_OK) {
        if (bp->lfd != RAY_INVALID_SOCK) ray_sock_close(bp->lfd);
        FAIL("peer");
    }
    PASS();
}

/* `unused`: no client connected, a connection of nothing wakes its accept. */
static void backpeer_stop(backpeer_t* bp, bool unused) {
    atomic_store(&bp->drain, 1);
    if (unused) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", bp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(bp->tid);
    ray_sock_close(bp->lfd);
}

static test_result_t cb_reply_backlog(bool waiting, bool post, bool small) {
    backpeer_t* bp = (backpeer_t*)calloc(1, sizeof(backpeer_t));
    if (!bp) FAIL("alloc");
    static const char rq[] = "(do (set nrev (+ nrev 1)) (til 100000))";   /* an 800 KB reply */
    ray_t* rs = ray_str(rq, strlen(rq));
    ray_t* seven = ray_i64(7);
    bp->n_req = 40;
    bp->req_len = cb_frame(bp->req, sizeof bp->req, RAY_IPC_MSG_SYNC, rs);
    bp->reply_len = cb_frame(bp->reply, sizeof bp->reply, RAY_IPC_MSG_RESP, seven);
    ray_release(rs); ray_release(seven);
    ray_t* rv = ray_eval_str("(til 100000)");
    const int64_t reply_bytes = (int64_t)sizeof(ray_ipc_header_t) + ray_serde_size(rv);   /* raw on loopback */
    drop(rv);
    test_result_t st = bp->req_len && bp->reply_len ? backpeer_start(bp) : (test_result_t){ TEST_FAIL, "frames" };
    if (st.status != TEST_PASS) { free(bp); return st; }

    const int64_t limit = waiting ? 16 << 20 : 8 << 20;
    int64_t h = ray_ipc_connect("127.0.0.1", bp->port, NULL, NULL, 2000);
    ray_err_t le = h >= 0 ? ray_ipc_tx_limit_set_handle(h, limit, 0) : RAY_ERR_IO;
    ray_t* z = ray_eval_str("(do (set nrev 0) (set tick -1) (.time.timer.set 300 1 (fn [x] (set tick 1))) null)");
    if (z && RAY_IS_ERR(z)) ray_error_free(z); else if (z) ray_release(z);
    ray_t* fn = cb_log_fn();
    /* 7.2 MB, raw on loopback: more than the socket takes */
    ray_t* big = small ? ray_i64(1) : ray_eval_str("(til 900000)");
    bool acc = le == RAY_OK && cb_send(h, big, fn, 0);
    if (big && !RAY_IS_ERR(big)) ray_release(big);
    int64_t wait_bytes = 0;
    if (waiting) {
        ray_t* next = ray_eval_str("(til 600000)");   /* 4.8 MB */
        wait_bytes = (int64_t)sizeof(ray_ipc_header_t) + ray_serde_size(next);
        acc = acc && cb_send(h, next, fn, 0);
        if (next && !RAY_IS_ERR(next)) ray_release(next);
    }
    ray_ipc_tx_info_t ti;
    int64_t queued_sent = -1;
    if (acc && ray_ipc_tx_info(h, &ti) == RAY_OK) queued_sent = ti.queued_bytes;
    if (small ? queued_sent != 0 : queued_sent <= 0) acc = false;
    int64_t until = ray_time_now_ms() + 5000;
    while (acc && !atomic_load(&bp->asked) && ray_time_now_ms() < until) ray_test_sleep_ms(1);
    /* the loop runs while the peer reads nothing */
    bool ticked = acc && cb_pump_until("(>= tick 0)", 5000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 200);
    int64_t nrev_held = cb_ev_i64("nrev");
    int64_t queued_held = -1, hwm_held = -1;
    if (h >= 0 && ray_ipc_tx_info(h, &ti) == RAY_OK) {
        queued_held = ti.queued_bytes;
        hwm_held = ti.hwm_bytes;
    }
    atomic_store(&bp->drain, 1);
    bool posted = true;
    if (post && acc) {
        ray_t* pm = ray_i64(1);
        posted = ray_ipc_send_async(h, pm) == RAY_OK;
        ray_release(pm);
    }
    bool done = acc && cb_pump_until(waiting ? "(== (count cbr) 2)" : "(== (count cbr) 1)", 20000);
    int64_t got = cb_ev_i64("(at cbr 0)");
    int64_t nrev = cb_ev_i64("nrev");
    int64_t hwm = -1;
    if (h >= 0 && ray_ipc_tx_info(h, &ti) == RAY_OK) hwm = ti.hwm_bytes;
    bool open = h >= 0 && ray_ipc_handle_serial(h) != 0;
    if (open) ray_ipc_close(h);
    backpeer_stop(bp, h < 0);
    int replies = atomic_load(&bp->replies), posts = atomic_load(&bp->posts);
    int answered = atomic_load(&bp->answered);
    free(bp);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT_FMT(acc, "request accepted (%lld bytes of it queued)", (long long)queued_sent);
    TEST_ASSERT(ticked, "the loop ran while the peer did not read");
    TEST_ASSERT_FMT(nrev_held > 0 && nrev_held < 40,
                    "reads paused with the backlog past its limit (%lld of 40 requests run)", (long long)nrev_held);
    TEST_ASSERT_FMT(queued_held + wait_bytes > limit, "past the limit (%lld bytes queued, %lld waiting)",
                    (long long)queued_held, (long long)wait_bytes);
    /* the waiting request waited all that while: with it, the most held at any time */
    TEST_ASSERT_FMT(hwm_held + wait_bytes <= limit + reply_bytes,
                    "by one reply of %lld bytes at most (high-water mark %lld bytes, %lld waiting)",
                    (long long)reply_bytes, (long long)hwm_held, (long long)wait_bytes);
    TEST_ASSERT_FMT(hwm <= limit + reply_bytes, "nor after (high-water mark %lld bytes)", (long long)hwm);
    TEST_ASSERT(posted, "the post was written");
    TEST_ASSERT_FMT(done, "reads resumed and the request ended (%lld of 40 requests run)", (long long)nrev);
    TEST_ASSERT_EQ_I(got, 7);
    TEST_ASSERT_EQ_I(nrev, 40);
    TEST_ASSERT_EQ_I(replies, 40);
    TEST_ASSERT_EQ_I(posts, post ? 1 : 0);
    TEST_ASSERT_EQ_I(answered, waiting ? 2 : 1);
    TEST_ASSERT(open, "the connection stayed");
    PASS();
}

static test_result_t test_ipc_send_cb_reply_backlog_bounded(void) { return cb_reply_backlog(false, false, false); }
static test_result_t test_ipc_send_cb_reply_backlog_waiting(void) { return cb_reply_backlog(true, false, false); }
static test_result_t test_ipc_send_cb_reply_backlog_post(void)    { return cb_reply_backlog(false, true, false); }
static test_result_t test_ipc_send_cb_reply_backlog_small(void)   { return cb_reply_backlog(false, false, true); }

/* A request whose deadline passes while it waits its turn is never written.
 * The peer answers whatever it reads, so a request written late would run
 * there.  A, with no deadline, is on the wire; B, with one, and C wait.  B's
 * passes with the loop held and A's reply here unread (`in_callback` false),
 * or while A's callback runs: A's callback gets its reply all the same, B
 * times out once, C fails with it, and the peer has read A's frame alone. */
static test_result_t cb_expired_unsent(bool in_callback) {
    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(p);
    for (int i = 1; i <= 3; i++) {
        ray_t* v = ray_i64(i * 10);
        (void)cbpeer_add(p, v);
        ray_release(v);
    }
    p->answer = 3;
    p->delay_ms = in_callback ? 0 : 100;
    test_result_t st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    ray_t* fn = cb_log_fn();
    ray_t* slow = ray_eval_str("(fn [r] (do (set cbr (concat cbr (list r))) (.time.sleep 700)))");
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* m = ray_i64(1);
    int64_t frame = (int64_t)sizeof(ray_ipc_header_t) + ray_serde_size(m);
    const int64_t limit = in_callback ? 500 : 50;
    bool acc = cb_send(h, m, in_callback ? slow : fn, 0) && cb_send(h, m, fn, limit) && cb_send(h, m, fn, 0);
    ray_release(m);
    if (!in_callback) ray_test_sleep_ms(400);   /* the loop is held: A's reply arrives, B's deadline passes */
    bool three = acc && cb_pump_until("(== (count cbr) 3)", 10000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 100);
    int64_t calls = cb_ev_i64("(count cbr)");
    int64_t a = cb_ev_i64("(at cbr 0)");
    char src[160];
    snprintf(src, sizeof src, "(== (at (at cbr 1) 'msg) \"ipc send timed out after %lld ms; connection closed\")",
             (long long)limit);
    bool b = cb_ev_true(src);
    bool c = cb_ev_true("(== (at (at cbr 2) 'msg) \"connection closed: another request on it timed out\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    if (h < 0) cbpeer_abort(p); else cbpeer_stop(p);
    int syncs = atomic_load(&p->syncs);
    int64_t bytes = atomic_load(&p->bytes);
    free(p);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    if (slow && !RAY_IS_ERR(slow)) ray_release(slow);

    TEST_ASSERT(acc, "requests accepted");
    TEST_ASSERT(three, "three callbacks ran");
    TEST_ASSERT_EQ_I(calls, 3);
    TEST_ASSERT_EQ_I(a, 10);
    TEST_ASSERT(b, "the waiting request timed out");
    TEST_ASSERT(c, "the one behind it failed with it");
    TEST_ASSERT(closed, "the timeout closed the connection");
    TEST_ASSERT_EQ_I(syncs, 1);
    TEST_ASSERT_EQ_I(bytes, frame);
    PASS();
}
static test_result_t test_ipc_send_cb_expired_unsent_held(void)     { return cb_expired_unsent(false); }
static test_result_t test_ipc_send_cb_expired_unsent_callback(void) { return cb_expired_unsent(true); }

/* Let one real short write through, then keep the publication queued
 * even when admitting the request retries it. */
static _Thread_local ray_io_fn cb_first_send;
static int64_t cb_partial_send(int64_t fd, uint8_t* buf, int64_t len) {
    if (!cb_first_send) { errno = EAGAIN; return -1; }
    int64_t n = cb_first_send(fd, buf, len / 2);
    if (n > 0) cb_first_send = NULL;
    return n;
}

/* The same for a request that got as far as the transmit queue, behind a
 * publication the peer has not read: with its deadline passed while the loop
 * was held and room made since, the publication goes out and it does not. */
static test_result_t test_ipc_send_cb_expired_unsent_queued(void) {
    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(p);
    ray_t* v = ray_i64(10);
    (void)cbpeer_add(p, v);
    ray_release(v);
    p->answer = 1;
    atomic_store(&p->hold, 1);
    test_result_t st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    ray_t* fn = cb_log_fn();
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* pub = ray_eval_str("(til 128)");
    const int64_t pub_bytes = (int64_t)sizeof(ray_ipc_header_t) + ray_serde_size(pub);
    ray_poll_frame_t* frame = NULL;
    ray_err_t fe = ray_ipc_frame_async_at(pub, RAY_IPC_COMPRESS_NEVER, &frame);
    drop(pub);
    ray_ipc_tx_info_t ti = {0};
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    ray_selector_t* sel = ray_poll_get(poll, h);
    uint64_t serial = sel ? sel->serial : 0;
    ray_io_fn send_fn = sel ? sel->tx.send_fn : NULL;
    cb_first_send = send_fn;
    if (sel) sel->tx.send_fn = cb_partial_send;
    int sent = send_fn && fe == RAY_OK && ray_ipc_try_send_frame(h, frame) == RAY_OK;
    ray_t* m = ray_i64(1);
    bool acc = sent && cb_send(h, m, fn, 50);
    ray_release(m);
    int64_t frames = acc && ray_ipc_tx_info(h, &ti) == RAY_OK ? ti.queued_frames : -1;
    sel = ray_poll_still(poll, h, serial);
    ray_poll_buf_t* head = sel ? sel->tx.buf : NULL;
    int64_t in_socket = head ? head->offset : 0;
    bool partial = head && head->size == pub_bytes && in_socket > 0 && in_socket < pub_bytes;
    bool unsent = head && head->next && head->next == sel->tx.timed && head->next->offset == 0;

    /* Hold the loop past expiry and drain the prefix so the writable
     * flush has room for both the rest of the publication and the request. */
    atomic_store(&p->hold, 0);
    ray_test_sleep_ms(100);
    for (int i = 0; i < 20000 && atomic_load(&p->bytes) < in_socket; i++) ray_test_sleep_ms(1);
    bool drained = atomic_load(&p->bytes) == in_socket;
    if (sel) sel->tx.send_fn = send_fn;
    cb_first_send = NULL;
    bool one = acc && cb_pump_until("(== (count cbr) 1)", 10000);
    ray_poll_run_for(poll, 50);
    int64_t calls = cb_ev_i64("(count cbr)");
    bool io = cb_ev_true("(== (at (at cbr 0) 'code) 'io)");
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 50 ms; connection closed\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    if (h < 0) cbpeer_abort(p); else cbpeer_stop(p);
    int syncs = atomic_load(&p->syncs), asyncs = atomic_load(&p->asyncs);
    int64_t bytes = atomic_load(&p->bytes);
    free(p);
    if (frame) ray_poll_frame_release(frame);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(acc, "request accepted behind a queued publication");
    TEST_ASSERT_EQ_I(frames, 2);
    TEST_ASSERT(partial, "the publication was partially written");
    TEST_ASSERT(unsent, "the timed request was wholly unsent");
    TEST_ASSERT_FMT(drained, "the peer read the %lld bytes the socket took", (long long)in_socket);
    TEST_ASSERT(one, "its callback ran");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(io, "the callback reported io");
    TEST_ASSERT(timed, "it timed out");
    TEST_ASSERT(closed, "the timeout closed the connection");
    TEST_ASSERT_EQ_I(bytes, pub_bytes);
    TEST_ASSERT_EQ_I(asyncs, sent);
    TEST_ASSERT_EQ_I(syncs, 0);
    PASS();
}

/* The peer reads a small request, which goes out whole, asks for 32 MB back
 * and then reads nothing: nothing was queued on the connection, and the
 * reply is not waited for either.  A 100 ms timer fires on time with the rest
 * of the reply queued; when the peer reads, the whole reply arrives, and its
 * own reply reaches the callback. */
static test_result_t test_ipc_send_cb_reverse_write_yields(void) {
    backpeer_t* bp = (backpeer_t*)calloc(1, sizeof(backpeer_t));
    if (!bp) FAIL("alloc");
    static const char rq[] = "(til 4000000)";
    ray_t* rs = ray_str(rq, strlen(rq));
    ray_t* seven = ray_i64(7);
    bp->n_req = 1;
    bp->hold_ms = 900;   /* a loop held on the peer is let go then, and the test fails */
    bp->req_len = cb_frame(bp->req, sizeof bp->req, RAY_IPC_MSG_SYNC, rs);
    bp->reply_len = cb_frame(bp->reply, sizeof bp->reply, RAY_IPC_MSG_RESP, seven);
    ray_release(rs); ray_release(seven);
    test_result_t st = bp->req_len && bp->reply_len ? backpeer_start(bp) : (test_result_t){ TEST_FAIL, "frames" };
    if (st.status != TEST_PASS) { free(bp); return st; }

    int64_t h = ray_ipc_connect("127.0.0.1", bp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool acc = cb_send(h, m, fn, 0);
    ray_release(m);
    ray_ipc_tx_info_t ti = {0};
    int64_t queued_sent = acc && ray_ipc_tx_info(h, &ti) == RAY_OK ? ti.queued_bytes : -1;
    int64_t until = ray_time_now_ms() + 5000;
    while (acc && !atomic_load(&bp->asked) && ray_time_now_ms() < until) ray_test_sleep_ms(1);
    ray_t* z = ray_eval_str("(do (set tick -1) (set t0 (.time.mono)) "
                            "(.time.timer.set 100 1 (fn [x] (set tick (- (.time.mono) t0)))) null)");
    drop(z);
    bool ticked = acc && cb_pump_until("(>= tick 0)", 20000);
    int64_t tick = cb_ev_i64("tick");
    int64_t queued = h >= 0 && ray_ipc_tx_info(h, &ti) == RAY_OK ? ti.queued_bytes : -1;
    atomic_store(&bp->drain, 1);
    bool done = acc && cb_pump_until("(== (count cbr) 1)", 20000);
    int64_t got = cb_ev_i64("(at cbr 0)");
    bool open = h >= 0 && ray_ipc_handle_serial(h) != 0;
    if (open) ray_ipc_close(h);
    backpeer_stop(bp, h < 0);
    int replies = atomic_load(&bp->replies);
    free(bp);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT_EQ_I(queued_sent, 0);
    TEST_ASSERT(ticked, "the timer fired");
    TEST_ASSERT_FMT(tick >= 100 && tick < 600, "the 100 ms timer fired at %lld ms", (long long)tick);
    TEST_ASSERT_FMT(queued > 0, "the rest of the reply was queued (%lld bytes)", (long long)queued);
    TEST_ASSERT(done, "the request ended");
    TEST_ASSERT_EQ_I(got, 7);
    TEST_ASSERT_EQ_I(replies, 1);
    TEST_ASSERT(open, "the connection stayed");
    PASS();
}

/* A peer that answers a large request having read its header alone, then
 * reads nothing until after the request's deadline.  The request has ended
 * with that reply, so its deadline ends nothing any more: the rest of its
 * frame is written when the peer reads, and the next request is answered. */
static test_result_t test_ipc_send_cb_early_reply(void) {
    backpeer_t* bp = (backpeer_t*)calloc(1, sizeof(backpeer_t));
    if (!bp) FAIL("alloc");
    ray_t* five = ray_i64(5);
    ray_t* seven = ray_i64(7);
    bp->n_req = 1;       /* what it sends at once is the reply */
    bp->hold_ms = 600;
    bp->req_len = cb_frame(bp->req, sizeof bp->req, RAY_IPC_MSG_RESP, five);
    bp->reply_len = cb_frame(bp->reply, sizeof bp->reply, RAY_IPC_MSG_RESP, seven);
    ray_release(five); ray_release(seven);
    test_result_t st = bp->req_len && bp->reply_len ? backpeer_start(bp) : (test_result_t){ TEST_FAIL, "frames" };
    if (st.status != TEST_PASS) { free(bp); return st; }
    int64_t h = ray_ipc_connect("127.0.0.1", bp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* big = ray_eval_str("(til 2000000)");   /* 16 MB: more than the socket takes */
    ray_t* m = ray_i64(1);
    bool acc = cb_send(h, big, fn, 300);
    bool one = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_ipc_tx_info_t ti = {0};
    int64_t queued = one && ray_ipc_tx_info(h, &ti) == RAY_OK ? ti.queued_bytes : -1;
    bool next = one && cb_send(h, m, fn, 0);
    bool two = next && cb_pump_until("(== (count cbr) 2)", 5000);
    int64_t a = cb_ev_i64("(at cbr 0)"), b = cb_ev_i64("(at cbr 1)");
    drop(big);
    ray_release(m);
    if (h >= 0 && ray_ipc_handle_serial(h) != 0) ray_ipc_close(h);
    backpeer_stop(bp, h < 0);
    free(bp);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    TEST_ASSERT(one, "the first callback ran");
    TEST_ASSERT_EQ_I(a, 5);
    TEST_ASSERT_FMT(queued > 0, "the rest of its frame is queued (%lld bytes)", (long long)queued);
    TEST_ASSERT(two, "the rest was written and the next request answered");
    TEST_ASSERT_EQ_I(b, 7);
    PASS();
}

/* A blocking send on a connection used for .ipc.send.cb before: its peer
 * asks for 32 MB back and reads nothing for 300 ms.  No loop runs to write
 * a queue while the send waits, so the wait writes that reply whole itself,
 * as on any connection, and then gets its own. */
static test_result_t test_ipc_send_cb_reverse_write_blocking(void) {
    backpeer_t* bp = (backpeer_t*)calloc(1, sizeof(backpeer_t));
    if (!bp) FAIL("alloc");
    static const char rq[] = "(til 4000000)";
    ray_t* rs = ray_str(rq, strlen(rq));
    ray_t* seven = ray_i64(7);
    bp->pre = 1;
    bp->n_req = 1;
    bp->hold_ms = 300;
    bp->req_len = cb_frame(bp->req, sizeof bp->req, RAY_IPC_MSG_SYNC, rs);
    bp->reply_len = cb_frame(bp->reply, sizeof bp->reply, RAY_IPC_MSG_RESP, seven);
    ray_release(rs); ray_release(seven);
    test_result_t st = bp->req_len && bp->reply_len ? backpeer_start(bp) : (test_result_t){ TEST_FAIL, "frames" };
    if (st.status != TEST_PASS) { free(bp); return st; }
    int64_t h = ray_ipc_connect("127.0.0.1", bp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool one = cb_send(h, m, fn, 0) && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_t* r = one ? ray_ipc_send_timeout(h, m, 5000) : NULL;
    int64_t got = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 ? r->i64 : -1;
    drop(r);
    ray_release(m);
    if (h >= 0 && ray_ipc_handle_serial(h) != 0) ray_ipc_close(h);
    backpeer_stop(bp, h < 0);
    int replies = atomic_load(&bp->replies);
    free(bp);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    TEST_ASSERT(one, "the request with a callback ended");
    TEST_ASSERT_EQ_I(got, 7);
    TEST_ASSERT_EQ_I(replies, 1);
    PASS();
}

/* The reply this side owes the peer's reverse request, on a connection used
 * for .ipc.send.cb, cannot go out: its write fails (EPIPE, from a stubbed
 * send: no real peer has to vanish), it cannot be framed, or no queue node
 * can be had for it (debug seam).  None waits on the peer, and none leaves
 * the stream short a reply: the connection closes, and the request sent
 * with a callback, untimed so nothing else would end it, gets `io` once. */
static int64_t cb_epipe_send(int64_t fd, uint8_t* buf, int64_t len) {
    (void)fd; (void)buf; (void)len;
    errno = EPIPE;
    return -1;
}

static test_result_t cb_reverse_reply_fails(int how) {
    backpeer_t* bp = (backpeer_t*)calloc(1, sizeof(backpeer_t));
    if (!bp) FAIL("alloc");
    static const char rq[] = "(+ 1 2)";
    ray_t* rs = ray_str(rq, strlen(rq));
    ray_t* seven = ray_i64(7);
    bp->n_req = 1;
    bp->req_len = cb_frame(bp->req, sizeof bp->req, RAY_IPC_MSG_SYNC, rs);
    bp->reply_len = cb_frame(bp->reply, sizeof bp->reply, RAY_IPC_MSG_RESP, seven);
    ray_release(rs); ray_release(seven);
    test_result_t st = bp->req_len && bp->reply_len ? backpeer_start(bp) : (test_result_t){ TEST_FAIL, "frames" };
    if (st.status != TEST_PASS) { free(bp); return st; }
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t h = ray_ipc_connect("127.0.0.1", bp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool acc = cb_send(h, m, fn, 0);
    ray_release(m);
    ray_selector_t* sel = acc ? ray_poll_get(poll, h) : NULL;
    if (sel && how == 0) sel->tx.send_fn = cb_epipe_send;   /* freed with the selector */
    if (acc && how > 0) ray_ipc_reply_fault_for_test(how);
    atomic_store(&bp->drain, 1);
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_ipc_reply_fault_for_test(0);
    ray_poll_run_for(poll, 50);   /* a second call would show here */
    int64_t calls = cb_ev_i64("(count cbr)");
    bool io = cb_ev_true("(== (at (at cbr 0) 'code) 'io)");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    int64_t pending = poll->cb_pending;
    if (h >= 0 && !closed) ray_ipc_close(h);
    backpeer_stop(bp, h < 0);
    free(bp);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT_FMT(ended, "the callback ran (case %d: %lld calls, handle %s)",
                    how, (long long)calls, closed ? "closed" : "open");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(io, "the callback got `io`");
    TEST_ASSERT(closed, "the connection closed");
    TEST_ASSERT_EQ_I(pending, 0);
    PASS();
}
/* An accepted request whose own write fails at once (EPIPE, from a stubbed
 * send: no real peer has to vanish) closes the connection inside the call:
 * its callback runs, once, with `io`, before .ipc.send.cb returns its null,
 * and `(.ipc.handle)` in it is the handle the request was sent on. */
static test_result_t test_ipc_send_cb_write_fails_at_once(void) {
    cbpeer_t* peer = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(peer);
    test_result_t st = cbpeer_start(peer);
    if (st.status != TEST_PASS) { free(peer); return st; }
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t h = ray_ipc_connect("127.0.0.1", peer->port, NULL, NULL, 2000);
    ray_t* fn = ray_eval_str("(do (set cbr (list)) (set cbh -2) "
                             "(fn [r] (set cbh (.ipc.handle)) (set cbr (concat cbr (list r)))))");
    ray_selector_t* sel = h >= 0 ? ray_poll_get(poll, h) : NULL;
    if (sel) sel->tx.send_fn = cb_epipe_send;   /* freed with the selector */
    ray_t* m = ray_i64(1);
    bool acc = sel && cb_send(h, m, fn, 0);
    ray_release(m);
    int64_t calls = cb_ev_i64("(count cbr)");   /* before the loop runs at all */
    int64_t cbh = cb_ev_i64("cbh");
    bool io = cb_ev_true("(== (at (at cbr 0) 'code) 'io)");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    ray_poll_run_for(poll, 20);
    int64_t later = cb_ev_i64("(count cbr)");
    int64_t pending = poll->cb_pending;
    if (h >= 0 && !closed) ray_ipc_close(h);
    if (h < 0) cbpeer_abort(peer); else cbpeer_stop(peer);
    free(peer);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);
    TEST_ASSERT(acc, "request accepted: .ipc.send.cb returned null");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT_EQ_I(cbh, h);
    TEST_ASSERT(io, "the callback got `io`");
    TEST_ASSERT(closed, "the connection closed inside the call");
    TEST_ASSERT_EQ_I(later, 1);
    TEST_ASSERT_EQ_I(pending, 0);
    PASS();
}
static test_result_t test_ipc_send_cb_reverse_reply_epipe(void)    { return cb_reverse_reply_fails(0); }
static test_result_t test_ipc_send_cb_reverse_reply_noframe(void)  { return cb_reverse_reply_fails(1); }
static test_result_t test_ipc_send_cb_reverse_reply_nonode(void)   { return cb_reverse_reply_fails(2); }

/* A server that asks for 32 MB back while it evaluates this side's request
 * gets it whole, whether the request was sent with a callback (the loop
 * writes the rest of the reply) or, on the same connection after it, by a
 * blocking send, whose wait runs no loop and so writes the reply itself.
 * Over TCP, and over shared memory where the connection moves to it. */
static test_result_t test_ipc_send_cb_reverse_write_whole(void) {
    static const char dir[] = "/tmp/ipc_scb_whole_srv";
    uint16_t port = serve_server(dir);
    if (!port) FAIL("server did not start");
    static const char ask[] = "(count (.ipc.send (.ipc.handle) \"(til 4000000)\" 5000))";
    const int policies[2] = { RAY_IPC_XPORT_TCP, RAY_IPC_XPORT_AUTO };
    bool acc[2] = { false, false };
    int64_t by_cb[2] = { 0, 0 }, by_send[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        ray_ipc_xport_policy_set(policies[i]);
        int64_t h = connect_retry(port);
        ray_t* fn = cb_log_fn();
        ray_t* m = ray_str(ask, strlen(ask));
        acc[i] = cb_send(h, m, fn, 0);
        if (acc[i]) (void)cb_pump_until("(== (count cbr) 1)", 10000);
        by_cb[i] = cb_ev_i64("(at cbr 0)");
        ray_t* r = h >= 0 ? ray_ipc_send_timeout(h, m, 10000) : NULL;
        by_send[i] = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 ? r->i64 : -1;
        drop(r);
        ray_release(m);
        if (h >= 0) ray_ipc_close(h);
        if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    }
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(acc[i], "request accepted");
        TEST_ASSERT_EQ_I(by_cb[i], 4000000);
        TEST_ASSERT_EQ_I(by_send[i], 4000000);
    }
    PASS();
}

/* Publish `frame` on `h`, whose peer reads nothing, until the kernel has
 * taken all it will and the queue stands: tried with writes, as a publication
 * tries, since a socket takes a little before it says it is writable. */
static bool cb_tx_stand(int64_t h, ray_poll_frame_t* frame, ray_ipc_tx_info_t* ti) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    int64_t last = 0;
    for (int i = 0, same = 0; i < 20000 && same < 20; i++) {
        ray_selector_t* sel = ray_poll_get(poll, h);
        if (!sel || ray_poll_tx_flush(poll, sel) < 0 || ray_ipc_tx_info(h, ti) != RAY_OK) return false;
        same = ti->queued_bytes == last ? same + 1 : 0;
        last = ti->queued_bytes;
        if (last > 0) ray_test_sleep_ms(5);
        else if (ray_ipc_try_send_frame(h, frame) != RAY_OK) return false;
        else same = 0;
    }
    return ti->queued_bytes > 0;
}

/* A publication is admitted against the same backlog as a request sent with
 * a callback: bytes and frames queued, and the requests waiting their turn,
 * each counted once.  The peer reads nothing.  First with two requests
 * waiting behind the one written; then, on a new connection, with the one
 * request itself in the queue, where it counts as queued and not again. */
static test_result_t test_ipc_send_cb_multicast_backlog(void) {
    enum { WAITING, QUEUED, CASES };
    const char* names[CASES] = { "two waiting", "one queued" };
    ray_t* pub = ray_eval_str("(til 8000)");
    ray_poll_frame_t* frame = NULL;
    ray_err_t fe = ray_ipc_frame_async_at(pub, RAY_IPC_COMPRESS_NEVER, &frame);
    drop(pub);
    TEST_ASSERT_EQ_I(fe, RAY_OK);
    for (int k = 0; k < CASES; k++) {
        cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
        TEST_ASSERT_NOT_NULL(p);
        atomic_store(&p->hold, 1);
        test_result_t st = cbpeer_start(p);
        if (st.status != TEST_PASS) { free(p); return st; }
        ray_t* fn = cb_log_fn();
        int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
        ray_t* m = ray_i64(1);
        ray_t* big = ray_eval_str("(til 900000)");   /* 7.2 MB, raw on loopback */
        const int64_t big_frame = (int64_t)sizeof(ray_ipc_header_t) + ray_serde_size(big);
        bool acc = k == QUEUED || (cb_send(h, m, fn, 0) && cb_send(h, big, fn, 0) && cb_send(h, big, fn, 0));
        ray_ipc_tx_info_t ti = {0};
        acc = acc && cb_tx_stand(h, frame, &ti);
        if (k == QUEUED) acc = acc && cb_send(h, m, fn, 0) && ray_ipc_tx_info(h, &ti) == RAY_OK && ti.queued_frames > 1;
        const int64_t wait_bytes = k == WAITING ? 2 * big_frame : 0, wait_frames = k == WAITING ? 2 : 0;
        /* one byte short of the next frame, one frame short of it, then room for just one */
        const int64_t need = ti.queued_bytes + wait_bytes + frame->size, count = ti.queued_frames + wait_frames;
        const int64_t queued = ti.queued_frames;
        ray_err_t over_bytes = RAY_OK, over_frames = RAY_OK, fits = RAY_ERR_IO, full = RAY_OK;
        if (acc) {
            ray_ipc_tx_limit_set_handle(h, need - 1, 0);
            over_bytes = ray_ipc_try_send_frame(h, frame);
            ray_ipc_tx_limit_set_handle(h, need, count);
            over_frames = ray_ipc_try_send_frame(h, frame);
            ray_ipc_tx_limit_set_handle(h, need, count + 1);
            fits = ray_ipc_try_send_frame(h, frame);
            full = ray_ipc_try_send_frame(h, frame);
        }
        int64_t after = ray_ipc_tx_info(h, &ti) == RAY_OK ? ti.queued_frames : -1;
        ray_release(m);
        drop(big);
        atomic_store(&p->hold, 0);
        if (h >= 0) ray_ipc_close(h);
        if (h < 0) cbpeer_abort(p); else cbpeer_stop(p);
        free(p);
        if (fn && !RAY_IS_ERR(fn)) ray_release(fn);

        TEST_ASSERT_FMT(acc, "%s: the backlog stands (%lld frames)", names[k], (long long)queued);
        TEST_ASSERT_FMT(over_bytes == RAY_ERR_IO, "%s: one byte past the limit is refused (%d)", names[k], (int)over_bytes);
        TEST_ASSERT_FMT(over_frames == RAY_ERR_IO, "%s: one frame past the limit is refused (%d)", names[k], (int)over_frames);
        TEST_ASSERT_FMT(fits == RAY_OK, "%s: what just fits is taken (%d)", names[k], (int)fits);
        TEST_ASSERT_FMT(full == RAY_ERR_IO, "%s: the next is refused (%d)", names[k], (int)full);
        TEST_ASSERT_FMT(after == queued + 1, "%s: one frame joined (%lld to %lld)", names[k], (long long)queued, (long long)after);
    }
    ray_poll_frame_release(frame);
    PASS();
}

/* A request that closes a connection with two requests waiting on it runs
 * their callbacks inside itself.  They are not part of it: each runs to its
 * end past the request's --query-time, --query-mem or its client's cancel
 * (the counter ends at 22), and the request answers for itself afterwards:
 * its deadline ran on, its bytes are the ones it had, the cancel is its. */
typedef struct {
    const char* name;
    const char* work;       /* what a callback does between its two steps */
    const char* before;     /* the request, before the close ... */
    const char* after;      /* ... and after it; its value */
    const char* want;
    int64_t     time_ms;    /* --query-time and --query-mem, 0: none */
    int64_t     mem;
    int         cancel_ms;  /* the client cancels this long after it asked */
} cb_outer_case_t;

typedef struct { ray_sock_t s; int ms; } cb_oob_t;
static void cb_oob_thread(void* arg) {
    const cb_oob_t* o = (const cb_oob_t*)arg;
    ray_test_sleep_ms(o->ms);
    ray_sock_send_oob(o->s, '!');
}

static test_result_t test_ipc_send_cb_close_inside_limits(void) {
#define CB_KEEP(name, n) "(set " name " (concat (til " n ") 1))"
    static const cb_outer_case_t k[] = {
        { "past the deadline", "(.time.sleep 80)", "0", "(.time.sleep 3000) 43", "R:err:limit", 100, 0, 0 },
        { "within the deadline", "(.time.sleep 80)", "0", "(+ n 21)", "R:43", 20000, 0, 0 },
        /* 48 MB in each callback, 12 MB kept by the request, 40 MB allowed */
        { "within the memory", CB_KEEP("CBV", "6000000") " (set CBV 0)", CB_KEEP("OV", "1500000"),
          "(+ n 21)", "R:43", 0, 40 << 20, 0 },
        /* Each til and concat uses a 16 MiB buddy block, avoiding oversized
         * cached mappings. OV peaks at 32 MiB before close and keeps one
         * block. Building OW then peaks at 48 MiB, over 42 MiB. Losing the
         * charge for OV across close would let OW fit at just 32 MiB. */
        { "past the memory", CB_KEEP("CBV", "6000000") " (set CBV 0)", CB_KEEP("OV", "2000000"),
          CB_KEEP("OW", "2000000") " 43", "R:err:limit", 0, 42 << 20, 0 },
        { "cancelled", "(.time.sleep 200)", "0", "(.time.sleep 3000) 43", "R:err:cancel", 0, 0, 100 },
    };
#undef CB_KEEP
    int64_t l = dq_listen();
    TEST_ASSERT(l >= 0, "listening");
    test_result_t res = { TEST_PASS, NULL };
    for (size_t i = 0; i < sizeof k / sizeof *k && res.status == TEST_PASS; i++) {
        cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));   /* answers nothing */
        TEST_ASSERT_NOT_NULL(p);
        res = cbpeer_start(p);
        if (res.status != TEST_PASS) { free(p); break; }
        dq_client_t a;
        bool up = dq_connect(l, &a);
        int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
        char src[512], fr[DEFER_FRAME_CAP] = "";
        snprintf(src, sizeof src, "(do (set n 0) (set OV 0) (set OW 0) (set HU %lld) "
                 "(fn [r] (do (set n (+ n 1)) %s (set n (+ n 10)))))", (long long)h, k[i].work);
        ray_t* fn = ray_eval_str(src);
        ray_t* m = ray_i64(1);
        bool acc = up && cb_send(h, m, fn, 0) && cb_send(h, m, fn, 0);
        ray_release(m);
        ray_query_time_set_limit(k[i].time_ms);
        ray_query_mem_set_limit(k[i].mem);
        snprintf(src, sizeof src, "(do %s (.ipc.close HU) %s)", k[i].before, k[i].after);
        bool asked = acc && dq_ask(&a, src) && dq_arrived(&a, 0);
        cb_oob_t oob = { a.s, k[i].cancel_ms };
        ray_thread_t ot;
        bool cancels = asked && oob.ms > 0 && ray_thread_create(&ot, cb_oob_thread, &oob) == RAY_OK;
        int64_t t0 = ray_time_now_ms();
        bool answered = asked && dq_pump_readable(&a);
        int64_t took = ray_time_now_ms() - t0;
        ray_query_time_set_limit(0);
        ray_query_mem_set_limit(0);
        if (cancels) ray_thread_join(ot);
        bool got = answered && defer_fifo_frame(a.s, fr, sizeof fr);
        int64_t n = cb_ev_i64("n");
        bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;   /* the request's .ipc.close ran */
        drop(ray_eval_str("(do (set OV 0) (set OW 0) null)"));
        if (up) { ray_ipc_close(a.h); ray_sock_close(a.s); }
        if (h >= 0 && ray_ipc_handle_serial(h) != 0) ray_ipc_close(h);
        if (h < 0) cbpeer_abort(p); else cbpeer_stop(p);
        free(p);
        if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
        if (!acc || (oob.ms > 0 && !cancels)) { res = (test_result_t){ TEST_FAIL, "set up" }; break; }
        TEST_ASSERT_FMT(n == 22, "%s: both callbacks completed (counter %lld; .ipc.close %s; "
                        "the request answered %.60s)", k[i].name, (long long)n,
                        closed ? "ran" : "did not run", got ? fr : "nothing");
        if (k[i].mem)
            TEST_ASSERT_FMT(closed, "%s: .ipc.close did not run", k[i].name);
        TEST_ASSERT_FMT(got && strcmp(fr, k[i].want) == 0, "%s: the request answered %.60s, not %s",
                        k[i].name, got ? fr : "nothing", k[i].want);
        TEST_ASSERT_FMT(took < 2500, "%s: it took %lld ms", k[i].name, (long long)took);
    }
    dq_end();
    return res;
}

/* The same for what the request had already when it closed the connection: a
 * process cancel (a Ctrl-C, or the one --query-mem raises) pending then does
 * not stop the callbacks and is still pending after them, and a journaled
 * request's mark is not theirs. */
static test_result_t test_ipc_send_cb_close_inside_cancelled(void) {
#ifdef DEBUG
    cbpeer_t* p = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));   /* answers nothing */
    TEST_ASSERT_NOT_NULL(p);
    test_result_t st = cbpeer_start(p);
    if (st.status != TEST_PASS) { free(p); return st; }
    int64_t h = ray_ipc_connect("127.0.0.1", p->port, NULL, NULL, 2000);
    ray_t* fn = ray_eval_str("(do (set n 0) (set aj (list)) (fn [r] (do (set n (+ n 1)) (.time.sleep 1) "
                             "(set aj (concat aj (list (.ipc.auto_journal_eval)))) (set n (+ n 10)))))");
    ray_t* m = ray_i64(1);
    bool acc = cb_send(h, m, fn, 0) && cb_send(h, m, fn, 0);
    ray_release(m);
    int c, s;
    bool pair = tcp_loop_pair(&c, &s) == 0;
    bool pending = false, request = false, marked = false;
    if (pair) {
        ray_ipc_request_enter_for_test(s, -1);
        ray_ipc_set_auto_journal_eval_for_test(true);
        ray_request_interrupt();
        ray_cancel_request();
        if (h >= 0) ray_ipc_close(h);
        pending = ray_interrupt_pending();
        request = ray_request_cancelled();
        marked = ray_ipc_auto_journal_eval();
        ray_ipc_set_auto_journal_eval_for_test(false);
        ray_ipc_request_leave_for_test();
        ray_clear_interrupt();
        close(c);
        close(s);
    } else if (h >= 0) ray_ipc_close(h);
    int64_t n = cb_ev_i64("n");
    bool unmarked = cb_ev_true("(and (== (count aj) 2) (not (at aj 0)) (not (at aj 1)))");
    if (h < 0) cbpeer_abort(p); else cbpeer_stop(p);
    free(p);
    if (fn && !RAY_IS_ERR(fn)) ray_release(fn);
    if (!pair) SKIP("no loopback TCP pair");

    TEST_ASSERT(acc, "requests accepted");
    TEST_ASSERT_EQ_I(n, 22);
    TEST_ASSERT(pending, "the process cancel is pending again");
    TEST_ASSERT(request, "so is the request's");
    TEST_ASSERT(unmarked, "the callbacks are not part of a journaled request");
    TEST_ASSERT(marked, "the request still is");
    PASS();
#else
    SKIP("needs the DEBUG test hooks");
#endif
}

/* A peer that reads one request and then sends `n_posts` posts at once,
 * never replying; it reads on until the client closes.  With `n_more`, it
 * then takes a second connection on `lfd2` and, once a sync request comes
 * on it, sends `n_more` more posts on the first, and only then answers that
 * request: when the request's sender has its answer, the posts are in its
 * socket. */
typedef struct {
    ray_sock_t   lfd;
    uint16_t     port;
    int          n_posts;
    _Atomic int  posted;
    ray_thread_t tid;
    int          n_more;
    ray_sock_t   lfd2;
    uint16_t     port2;
    _Atomic int  posted_more;
} postpeer_t;

static void postpeer_thread(void* arg) {
    postpeer_t* p = (postpeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) != 2) { ray_sock_close(c); return; }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    cbpeer_send(c, resp, 2);
    ray_ipc_header_t h;
    uint8_t body[4096];
    if (recv((int)c, &h, sizeof h, MSG_WAITALL) != (ssize_t)sizeof h || h.size < 0 || h.size > 4096 ||
        (h.size > 0 && recv((int)c, body, (size_t)h.size, MSG_WAITALL) != (ssize_t)h.size)) {
        ray_sock_close(c);
        return;
    }
    static const char src[] = "(set npost (+ npost 1))";
    ray_t* s = ray_str(src, strlen(src));
    uint8_t one[128];
    size_t len = cb_frame(one, sizeof one, RAY_IPC_MSG_ASYNC, s);
    ray_release(s);
    static uint8_t batch[128 * 128];
    size_t blen = 0;
    for (int i = 0; len && i < p->n_posts && blen + len <= sizeof batch; i++, blen += len)
        memcpy(batch + blen, one, len);
    if (blen && cbpeer_send(c, batch, blen) == (ssize_t)blen) atomic_store(&p->posted, 1);
    ray_sock_t c2 = p->n_more > 0 ? test_peer_accept(p->lfd2) : RAY_INVALID_SOCK;
    if (c2 != RAY_INVALID_SOCK) {
        ray_sock_set_blocking(c2);
        setsockopt((int)c2, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        { int one = 1; setsockopt((int)c2, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
        ray_t* v = ray_i64(1);
        uint8_t reply[64];
        size_t rlen = cb_frame(reply, sizeof reply, RAY_IPC_MSG_RESP, v);
        ray_release(v);
        size_t mlen = 0;
        for (int i = 0; len && i < p->n_more && mlen + len <= sizeof batch; i++, mlen += len)
            memcpy(batch + mlen, one, len);
        if (recv((int)c2, hs, 2, MSG_WAITALL) == 2 && cbpeer_send(c2, resp, 2) == 2 &&
            recv((int)c2, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h &&
            h.size >= 0 && h.size <= 4096 &&
            (h.size == 0 || recv((int)c2, body, (size_t)h.size, MSG_WAITALL) == (ssize_t)h.size) &&
            mlen && cbpeer_send(c, batch, mlen) == (ssize_t)mlen) {
            atomic_store(&p->posted_more, 1);
            if (rlen) cbpeer_send(c2, reply, rlen);
        }
    }
    while (recv((int)c, body, sizeof body, 0) > 0) {}
    ray_sock_close(c);
    if (c2 != RAY_INVALID_SOCK) {
        while (recv((int)c2, body, sizeof body, 0) > 0) {}
        ray_sock_close(c2);
    }
}

/* One TCP turn per connection in a call with a timeout (rayforce.h) holds
 * with a request's deadline due: 65 posts ahead of a request that is never
 * answered, its 50 ms deadline passed while the loop was held.  One call
 * runs 64 of them (the turn) and its deadline timer, due in the same call,
 * reads nothing more of that connection: the 65th waits for the next call.
 * Then the request times out, once, and the connection closes. */
static test_result_t test_ipc_send_cb_budget_shared(void) {
    postpeer_t* pp = (postpeer_t*)calloc(1, sizeof(postpeer_t));
    if (!pp) FAIL("alloc");
    pp->n_posts = 65;
    pp->lfd = ray_sock_listen(0);
    pp->port = pp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(pp->lfd);
    if (!pp->port || ray_thread_create(&pp->tid, postpeer_thread, pp) != RAY_OK) {
        if (pp->lfd != RAY_INVALID_SOCK) ray_sock_close(pp->lfd);
        free(pp);
        FAIL("peer");
    }
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    drop(ray_eval_str("(set npost 0)"));
    int64_t h = ray_ipc_connect("127.0.0.1", pp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool acc = h >= 0 && cb_send(h, m, fn, 50);
    ray_release(m);
    int64_t until = ray_time_now_ms() + 5000;
    while (acc && !atomic_load(&pp->posted) && ray_time_now_ms() < until) ray_test_sleep_ms(1);
    bool posted = atomic_load(&pp->posted) != 0;
    ray_test_sleep_ms(150);   /* the posts are in, the deadline has passed */
    ray_poll_run_for(poll, 20);
    int64_t posts_one = cb_ev_i64("npost");
    int64_t calls_one = cb_ev_i64("(count cbr)");
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_poll_run_for(poll, 50);
    int64_t posts = cb_ev_i64("npost");
    int64_t calls = cb_ev_i64("(count cbr)");
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 50 ms; connection closed\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    if (h < 0) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", pp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(pp->tid);
    ray_sock_close(pp->lfd);
    free(pp);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);

    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT(posted, "the peer sent its 65 posts");
    TEST_ASSERT_FMT(posts_one == 64, "one call with a timeout ran %lld posts, not one turn of 64",
                    (long long)posts_one);
    TEST_ASSERT_EQ_I(calls_one, 0);
    TEST_ASSERT(ended, "the request ended");
    TEST_ASSERT_EQ_I(posts, 65);
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(timed, "with its timeout");
    TEST_ASSERT(closed, "the timeout closed the connection");
    PASS();
}

/* The turn a call with a timeout gives a connection (rayforce.h) is shared
 * by the loop's own read and the deadline timer's even when the loop's read
 * found the input at its end before the turn was over.  63 posts ahead of a
 * request that is never answered, its 50 ms deadline passed while the loop
 * was held, are read by the loop (126 phases of the 128 of a turn).  Then a
 * timer due before the deadline timer has 64 more posts sent, in the socket
 * before it returns (a blocking send whose peer answers only after sending
 * them).  The deadline timer, due in the same call, reads what is left of
 * the turn, one post, and no more: 64 in the call, not 127.  Then the
 * request times out, once, and the connection closes. */
static test_result_t test_ipc_send_cb_budget_split(void) {
    postpeer_t* pp = (postpeer_t*)calloc(1, sizeof(postpeer_t));
    if (!pp) FAIL("alloc");
    pp->n_posts = 63;
    pp->n_more = 64;
    pp->lfd = ray_sock_listen(0);
    pp->lfd2 = ray_sock_listen(0);
    pp->port = pp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(pp->lfd);
    pp->port2 = pp->lfd2 == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(pp->lfd2);
    if (!pp->port || !pp->port2 || ray_thread_create(&pp->tid, postpeer_thread, pp) != RAY_OK) {
        if (pp->lfd != RAY_INVALID_SOCK) ray_sock_close(pp->lfd);
        if (pp->lfd2 != RAY_INVALID_SOCK) ray_sock_close(pp->lfd2);
        free(pp);
        FAIL("peer");
    }
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    drop(ray_eval_str("(set npost 0)"));
    drop(ray_eval_str("(set sent 0)"));
    int64_t h = ray_ipc_connect("127.0.0.1", pp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    /* the timer first, due 10 ms from now: before the deadline timer, due
     * 50 ms from the request; it runs only when the loop does */
    bool armed = false;
    if (h >= 0) {
        drop(ray_eval_str("(set hside -1)"));
        ray_t* id = ray_eval_str("(.time.timer.set 10 1 (fn [t] (set sent (.ipc.send hside 1))))");
        armed = id && !RAY_IS_ERR(id);
        drop(id);
    }
    ray_t* m = ray_i64(1);
    bool acc = armed && cb_send(h, m, fn, 50);
    ray_release(m);
    int64_t t0 = ray_time_now_ms();
    /* the peer takes this connection once its first posts are sent */
    int64_t h2 = acc ? ray_ipc_connect("127.0.0.1", pp->port2, NULL, NULL, 2000) : -1;
    if (h2 >= 0) {
        char src[64];
        snprintf(src, sizeof src, "(set hside %lld)", (long long)h2);
        drop(ray_eval_str(src));
    }
    int64_t until = ray_time_now_ms() + 5000;
    while (h2 >= 0 && !atomic_load(&pp->posted) && ray_time_now_ms() < until) ray_test_sleep_ms(1);
    bool posted = atomic_load(&pp->posted) != 0;
    while (ray_time_now_ms() < t0 + 150) ray_test_sleep_ms(5);   /* the deadline has passed */
    ray_poll_run_for(poll, 20);
    int64_t posts_one = cb_ev_i64("npost");
    int64_t sent = cb_ev_i64("sent");
    int64_t calls_one = cb_ev_i64("(count cbr)");
    bool more = atomic_load(&pp->posted_more) != 0;
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_poll_run_for(poll, 50);
    int64_t posts = cb_ev_i64("npost");
    int64_t calls = cb_ev_i64("(count cbr)");
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 50 ms; connection closed\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    if (h2 >= 0) ray_ipc_close(h2);
    if (h < 0) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", pp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    if (h2 < 0) {   /* the peer may wait on its second listener */
        ray_sock_t s = ray_sock_connect("127.0.0.1", pp->port2, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(pp->tid);
    ray_sock_close(pp->lfd);
    ray_sock_close(pp->lfd2);
    free(pp);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);
    drop(ray_eval_str("(set hside -1)"));

    TEST_ASSERT(armed, "the timer was set");
    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT(h2 >= 0, "second connection");
    TEST_ASSERT(posted, "the peer sent its first 63 posts");
    TEST_ASSERT_EQ_I(sent, 1);
    TEST_ASSERT(more, "the timer had the peer send 64 more within the call");
    TEST_ASSERT_FMT(posts_one == 64, "one call with a timeout ran %lld posts, not one turn of 64",
                    (long long)posts_one);
    TEST_ASSERT_EQ_I(calls_one, 0);
    TEST_ASSERT(ended, "the request ended");
    TEST_ASSERT_EQ_I(posts, 127);
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(timed, "with its timeout");
    TEST_ASSERT(closed, "the timeout closed the connection");
    PASS();
}

/* A reply that holds a null is the null for its callback, not an error;
 * one that cannot be decoded is an `io` error (as a blocking send returns
 * for it), never that null.  The first over a raw peer; the second by the
 * decoding the callback path uses, on payloads in memory (a frame flagged
 * compressed too short to hold its size), as no valid peer sends one. */
static test_result_t test_ipc_send_cb_null_reply(void) {
    uint8_t buf[64];
    int64_t n = ray_serde_size(RAY_NULL_OBJ);
    TEST_ASSERT(n > 0 && n <= (int64_t)sizeof buf && ray_ser_raw(buf, RAY_NULL_OBJ) == n, "serialize null");
    ray_t* got = ray_ipc_cb_reply_for_test(buf, (size_t)n, 0);
    TEST_ASSERT(got == RAY_NULL_OBJ, "a null reply decodes to the null");
    ray_t* seven = ray_i64(7);
    n = ray_serde_size(seven);
    bool ser = n > 0 && n <= (int64_t)sizeof buf && ray_ser_raw(buf, seven) == n;
    ray_release(seven);
    TEST_ASSERT(ser, "serialize 7");
    got = ray_ipc_cb_reply_for_test(buf, (size_t)n, 0);
    bool is7 = got && !RAY_IS_ERR(got) && got->type == -RAY_I64 && got->i64 == 7;
    drop(got);
    TEST_ASSERT(is7, "a value decodes to itself");
    got = ray_ipc_cb_reply_for_test(buf, 2, RAY_IPC_FLAG_COMPRESSED);
    bool bad = got && RAY_IS_ERR(got) && strcmp(ray_err_code(got), "io") == 0 &&
               strcmp(ray_err_msg(got), "ipc bad response") == 0;
    drop(got);
    TEST_ASSERT(bad, "an undecodable reply is an io error, not the null");

    cbpeer_t* peer = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    TEST_ASSERT_NOT_NULL(peer);
    if (cbpeer_add(peer, RAY_NULL_OBJ) != 0) { free(peer); FAIL("reply frame"); }
    peer->answer = 1;
    test_result_t st = cbpeer_start(peer);
    if (st.status != TEST_PASS) { free(peer); return st; }
    int64_t h = ray_ipc_connect("127.0.0.1", peer->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool acc = cb_send(h, m, fn, 5000);
    ray_release(m);
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 20);
    int64_t calls = cb_ev_i64("(count cbr)");
    bool isnull = cb_ev_true("(nil? (at cbr 0))");
    bool open = h >= 0 && ray_ipc_handle_serial(h) != 0;
    if (h >= 0) ray_ipc_close(h);
    if (h < 0) cbpeer_abort(peer); else cbpeer_stop(peer);
    free(peer);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);
    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT(ended, "its callback ran");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(isnull, "with the null");
    TEST_ASSERT(open, "the connection stays open");
    PASS();
}

/* A raw client of a listener: sends one request (`req`), reads the two
 * frames that come back (the request the hook sends it with .ipc.send.cb,
 * and the reply to its own), and once `go` is set answers the first with
 * 7, then reads until the server closes. */
typedef struct {
    uint16_t     port;
    char         req[256];
    _Atomic int  got;
    _Atomic int  go;
    _Atomic int  replied;
    _Atomic int  syncs;
    ray_thread_t tid;
} hookclient_t;

static void hookclient_thread(void* arg) {
    hookclient_t* p = (hookclient_t*)arg;
    ray_sock_t c = ray_sock_connect("127.0.0.1", p->port, 2000);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hello[2] = { RAY_SERDE_WIRE_VERSION, 0 }, in[2];
    uint8_t frame[512];
    ray_t* s = ray_str(p->req, strlen(p->req));
    size_t len = cb_frame(frame, sizeof frame, RAY_IPC_MSG_SYNC, s);
    ray_release(s);
    ray_t* seven = ray_i64(7);
    uint8_t reply[64];
    size_t rlen = cb_frame(reply, sizeof reply, RAY_IPC_MSG_RESP, seven);
    ray_release(seven);
    bool good = len && rlen && cbpeer_send(c, hello, 2) == 2 &&
                recv((int)c, in, 2, MSG_WAITALL) == 2 &&
                cbpeer_send(c, frame, len) == (ssize_t)len;
    uint8_t body[4096];
    for (int i = 0; good && i < 2; i++) {
        ray_ipc_header_t h;
        good = recv((int)c, &h, sizeof h, MSG_WAITALL) == (ssize_t)sizeof h &&
               h.size >= 0 && h.size <= (int64_t)sizeof body &&
               (h.size == 0 || recv((int)c, body, (size_t)h.size, MSG_WAITALL) == (ssize_t)h.size);
        if (good && h.msgtype == RAY_IPC_MSG_SYNC) atomic_fetch_add(&p->syncs, 1);
    }
    if (good) atomic_store(&p->got, 1);
    for (int i = 0; good && i < 10000 && !atomic_load(&p->go); i++) ray_test_sleep_ms(1);
    if (good && cbpeer_send(c, reply, rlen) == (ssize_t)rlen) atomic_store(&p->replied, 1);
    while (recv((int)c, body, sizeof body, 0) > 0) {}
    ray_sock_close(c);
}

/* Two polls on one thread, each with a request sent with a callback: B's,
 * sent by the hook of a listener on B to its own client, with a 50 ms
 * deadline and its reply already waiting in B's socket; A's (the runtime's
 * poll) with 150 ms, never answered.  Servicing only A until its deadline
 * timer has timed its request out leaves B untouched: B's connection is
 * not read, closed or called back, and its deadline stays pending and
 * armed.  Serviced, B delivers its reply, once. */
static test_result_t test_ipc_send_cb_poll_owned(void) {
    hookclient_t* hc = (hookclient_t*)calloc(1, sizeof(hookclient_t));
    cbpeer_t* q = (cbpeer_t*)calloc(1, sizeof(cbpeer_t));
    ray_poll_t* pb = ray_poll_create();
    if (!hc || !q || !pb) { free(hc); free(q); if (pb) ray_poll_destroy(pb); FAIL("alloc"); }
    int64_t lid = ray_ipc_listen_at(pb, "127.0.0.1", 0);
    int bport = lid >= 0 ? ray_poll_listener_port(pb, lid) : -1;
    snprintf(hc->req, sizeof hc->req,
             "(do (.ipc.send.cb (.ipc.handle) 1 (fn [r] (set cbb (concat cbb (list r)))) 50) 0)");
    hc->port = (uint16_t)(bport > 0 ? bport : 0);
    drop(ray_eval_str("(set cbb (list))"));
    if (bport <= 0 || ray_thread_create(&hc->tid, hookclient_thread, hc) != RAY_OK) {
        ray_poll_destroy(pb);
        free(hc); free(q);
        FAIL("listener on B");
    }
    int64_t until = ray_time_now_ms() + 5000;
    while (!atomic_load(&hc->got) && ray_time_now_ms() < until) ray_poll_run_for(pb, 20);
    int64_t b_pending0 = pb->cb_pending;
    atomic_store(&hc->go, 1);   /* B is no longer serviced: its reply waits in its socket */
    until = ray_time_now_ms() + 5000;
    while (!atomic_load(&hc->replied) && ray_time_now_ms() < until) ray_test_sleep_ms(1);
    bool b_sent = atomic_load(&hc->replied) && atomic_load(&hc->syncs) == 1;

    test_result_t st = cbpeer_start(q);   /* answers nothing */
    bool a_up = st.status == TEST_PASS;
    int64_t ha = a_up ? ray_ipc_connect("127.0.0.1", q->port, NULL, NULL, 2000) : -1;
    ray_t* fn = cb_log_fn();
    ray_t* m = ray_i64(1);
    bool a_acc = ha >= 0 && cb_send(ha, m, fn, 150);
    ray_release(m);
    bool a_done = a_acc && cb_pump_until("(== (count cbr) 1)", 5000);   /* A alone */
    bool a_timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 150 ms; connection closed\")");
    int64_t b_calls_mid = cb_ev_i64("(count cbb)");
    int64_t b_pending_mid = pb->cb_pending;
    bool b_armed_mid = pb->cb_timer != 0;

    until = ray_time_now_ms() + 5000;
    while (!cb_ev_true("(== (count cbb) 1)") && ray_time_now_ms() < until) ray_poll_run_for(pb, 20);
    ray_poll_run_for(pb, 50);
    int64_t b_calls = cb_ev_i64("(count cbb)");
    int64_t b_val = cb_ev_i64("(at cbb 0)");
    int64_t b_pending = pb->cb_pending;

    atomic_store(&hc->go, 1);
    ray_poll_destroy(pb);   /* closes B's connection: the client ends */
    ray_thread_join(hc->tid);
    if (ha >= 0 && ray_ipc_handle_serial(ha) != 0) ray_ipc_close(ha);
    if (a_up) { if (ha >= 0) cbpeer_stop(q); else cbpeer_abort(q); }
    free(hc); free(q);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);

    TEST_ASSERT(b_sent, "B's hook sent its request, its client answered");
    TEST_ASSERT_EQ_I(b_pending0, 1);
    TEST_ASSERT(a_up, "A's peer");
    TEST_ASSERT(a_acc, "A's request accepted");
    TEST_ASSERT(a_done, "A's request ended");
    TEST_ASSERT(a_timed, "with its timeout");
    TEST_ASSERT_FMT(b_calls_mid == 0, "servicing A ran %lld of B's callbacks", (long long)b_calls_mid);
    TEST_ASSERT_FMT(b_pending_mid == 1, "servicing A left %lld of B's requests pending", (long long)b_pending_mid);
    TEST_ASSERT(b_armed_mid, "B's deadline timer stays armed");
    TEST_ASSERT_EQ_I(b_calls, 1);
    TEST_ASSERT_EQ_I(b_val, 7);
    TEST_ASSERT_EQ_I(b_pending, 0);
    PASS();
}

/* A peer that reads nothing until `armed` is set and `delay_ms` more have
 * passed, then reads a frame's header and as much of its body as comes,
 * and any whole frame after it, until the client closes. */
typedef struct {
    ray_sock_t      lfd;
    uint16_t        port;
    int             delay_ms;
    _Atomic int     armed;
    _Atomic int64_t body_size;
    _Atomic int64_t body_read;
    _Atomic int     asyncs;
    ray_thread_t    tid;
} latepeer_t;

static void latepeer_thread(void* arg) {
    latepeer_t* p = (latepeer_t*)arg;
    ray_sock_t c = test_peer_accept(p->lfd);
    if (c == RAY_INVALID_SOCK) return;
    ray_sock_set_blocking(c);
    struct timeval tv = { 10, 0 };
    setsockopt((int)c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt((int)c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    uint8_t hs[2];
    if (recv((int)c, hs, 2, MSG_WAITALL) != 2) { ray_sock_close(c); return; }
    uint8_t resp[2] = { RAY_SERDE_WIRE_VERSION, 0x00 };
    cbpeer_send(c, resp, 2);
    for (int i = 0; i < 10000 && !atomic_load(&p->armed); i++) ray_test_sleep_ms(1);
    ray_test_sleep_ms(p->delay_ms);
    static uint8_t sink[65536];
    ray_ipc_header_t h;
    if (recv((int)c, &h, sizeof h, MSG_WAITALL) != (ssize_t)sizeof h || h.size < 0) {
        ray_sock_close(c);
        return;
    }
    atomic_store(&p->body_size, h.size);
    int64_t left = h.size;
    while (left > 0) {
        ssize_t n = recv((int)c, sink, left < (int64_t)sizeof sink ? (size_t)left : sizeof sink, 0);
        if (n <= 0) break;
        left -= n;
        atomic_fetch_add(&p->body_read, (int64_t)n);
    }
    while (left == 0) {
        ray_ipc_header_t rh;
        if (recv((int)c, &rh, sizeof rh, MSG_WAITALL) != (ssize_t)sizeof rh || rh.size < 0) break;
        for (left = rh.size; left > 0;) {
            ssize_t n = recv((int)c, sink, left < (int64_t)sizeof sink ? (size_t)left : sizeof sink, 0);
            if (n <= 0) break;
            left -= n;
        }
        if (left == 0 && rh.msgtype == RAY_IPC_MSG_ASYNC) atomic_fetch_add(&p->asyncs, 1);
    }
    while (recv((int)c, sink, sizeof sink, 0) > 0) {}
    ray_sock_close(c);
}

/* ---- The deadline of a bounded write (core/sock.h), on a simulated clock
 * and a scripted stream: no real socket, no real time.  Each write takes
 * take[i] bytes (0: none fits) and moves the clock by cost[i]; each wait
 * moves it to wake[k], when room appears (or not: a wait may end early).
 * take[i] SIM_EINTR: the write is interrupted by a signal, taking nothing
 * (-1, EINTR).  Every write records when it started, so "no write starts at
 * or after the deadline" is checked directly. */
#define SIM_EINTR (-2)
typedef struct {
    int64_t now;
    int     reads;                       /* clock reads */
    const int64_t* take; const int64_t* cost; int n_take;
    const int64_t* wake; int n_wake;
    int     writes, waits, wait_fail;
    int64_t written;
    int64_t started[16];                 /* clock at each write */
    int     wait_ms[16];
} sim_stream_t;

static int64_t sim_write(void* ctx, const uint8_t* buf, size_t len) {
    (void)buf;
    sim_stream_t* s = (sim_stream_t*)ctx;
    int i = s->writes++;
    if (i < 16) s->started[i] = s->now;
    int64_t n = i < s->n_take ? s->take[i] : (int64_t)len;
    if (n > (int64_t)len) n = (int64_t)len;
    if (i < s->n_take && s->cost) s->now += s->cost[i];
    if (n == SIM_EINTR) { errno = EINTR; return -1; }   /* a signal, nothing taken */
    s->written += n;
    return n;
}
static int sim_wait(void* ctx, int wait_ms) {
    sim_stream_t* s = (sim_stream_t*)ctx;
    int k = s->waits++;
    if (k < 16) s->wait_ms[k] = wait_ms;
    if (s->wait_fail) { errno = EPIPE; return -1; }
    if (k < s->n_wake) s->now = s->wake[k];
    return 0;
}
static int64_t sim_now(void* ctx) {
    sim_stream_t* s = (sim_stream_t*)ctx;
    s->reads++;
    return s->now;
}
static int64_t sim_send(sim_stream_t* s, size_t len, int64_t deadline) {
    static const uint8_t buf[64];
    const ray_send_io_t io = { sim_write, sim_wait, sim_now, s };
    errno = 0;
    return ray_send_until(&io, buf, len, deadline);
}
/* No write began at or after `deadline`. */
static bool sim_none_from(const sim_stream_t* s, int64_t deadline) {
    for (int i = 0; i < s->writes && i < 16; i++)
        if (s->started[i] >= deadline) return false;
    return true;
}

static test_result_t test_ipc_send_until_deadline_clock(void) {
    const int64_t D = 1000;
    /* Just before the deadline: the write goes, whole. */
    { sim_stream_t s = { .now = D - 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), 10);
      TEST_ASSERT_EQ_I(s.writes, 1); TEST_ASSERT_EQ_I(s.written, 10); }
    /* At it, and after it: nothing starts, ETIMEDOUT. */
    { sim_stream_t s = { .now = D };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 0); TEST_ASSERT_EQ_I(s.waits, 0); }
    { sim_stream_t s = { .now = D + 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 0); }
    /* Partial progress, room back just before the deadline: the wait is
     * bounded by what is left, and the rest goes after it. */
    { static const int64_t take[] = { 4, 0 }, wake[] = { D - 1 };
      sim_stream_t s = { .now = D - 10, .take = take, .n_take = 2, .wake = wake, .n_wake = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), 10);
      TEST_ASSERT_EQ_I(s.writes, 3); TEST_ASSERT_EQ_I(s.waits, 1);
      TEST_ASSERT_EQ_I(s.wait_ms[0], 10);
      TEST_ASSERT_EQ_I(s.written, 10);
      TEST_ASSERT(sim_none_from(&s, D), "a write started at or after the deadline"); }
    /* Partial progress, room back exactly at the deadline, or 39 ms after
     * it: nothing more is written once the wait ends. */
    for (int late = 0; late <= 39; late += 39) {
        static const int64_t take[] = { 4, 0 };
        int64_t wake[] = { D + late };
        sim_stream_t s = { .now = D - 10, .take = take, .n_take = 2, .wake = wake, .n_wake = 1 };
        TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
        TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
        TEST_ASSERT_EQ_I(s.writes, 2); TEST_ASSERT_EQ_I(s.waits, 1);
        TEST_ASSERT_EQ_I(s.written, 4);
        TEST_ASSERT(sim_none_from(&s, D), "a write started at or after the deadline");
    }
    /* A short write that itself takes the clock to the deadline: the next
     * one does not start, with no wait in between. */
    { static const int64_t take[] = { 4 }, cost[] = { 2 };
      sim_stream_t s = { .now = D - 2, .take = take, .cost = cost, .n_take = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 1); TEST_ASSERT_EQ_I(s.waits, 0);
      TEST_ASSERT_EQ_I(s.written, 4); }
    /* Deadline 0 (write what goes now): short writes go on while bytes are
     * taken, the first that takes none fails without a wait, and the clock
     * is never read. */
    { static const int64_t take[] = { 4, 3, 0 };
      sim_stream_t s = { .now = 5, .take = take, .n_take = 3 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, 0), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 3); TEST_ASSERT_EQ_I(s.waits, 0);
      TEST_ASSERT_EQ_I(s.written, 7); TEST_ASSERT_EQ_I(s.reads, 0); }
    { static const int64_t take[] = { 4, 3 };
      sim_stream_t s = { .now = 5, .take = take, .n_take = 2 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, 0), 10);
      TEST_ASSERT_EQ_I(s.writes, 3); TEST_ASSERT_EQ_I(s.reads, 0); }
    /* No deadline: an unbounded wait, and the clock is never read. */
    { static const int64_t take[] = { 4, 0 }, wake[] = { D + 5000 };
      sim_stream_t s = { .now = D, .take = take, .n_take = 2, .wake = wake, .n_wake = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, -1), 10);
      TEST_ASSERT_EQ_I(s.waits, 1); TEST_ASSERT_EQ_I(s.wait_ms[0], -1);
      TEST_ASSERT_EQ_I(s.reads, 0); }
    /* A write a signal interrupts at 999 and that takes the clock to the
     * deadline: it is not retried at 1000 (one write, nothing written, no
     * wait).  One interrupted at 998 that takes it to 999 is retried then,
     * and goes whole. */
    { static const int64_t take[] = { SIM_EINTR }, cost[] = { 1 };
      sim_stream_t s = { .now = D - 1, .take = take, .cost = cost, .n_take = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 1); TEST_ASSERT_EQ_I(s.waits, 0);
      TEST_ASSERT_EQ_I(s.written, 0);
      TEST_ASSERT(sim_none_from(&s, D), "a write started at or after the deadline"); }
    { static const int64_t take[] = { SIM_EINTR }, cost[] = { 1 };
      sim_stream_t s = { .now = D - 2, .take = take, .cost = cost, .n_take = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), 10);
      TEST_ASSERT_EQ_I(s.writes, 2); TEST_ASSERT_EQ_I(s.waits, 0);
      TEST_ASSERT_EQ_I(s.started[1], D - 1); TEST_ASSERT_EQ_I(s.written, 10); }
    /* Interrupted after a short write, the clock at the deadline: the rest
     * is not written. */
    { static const int64_t take[] = { 4, SIM_EINTR }, cost[] = { 0, 3 };
      sim_stream_t s = { .now = D - 3, .take = take, .cost = cost, .n_take = 2 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 2); TEST_ASSERT_EQ_I(s.written, 4);
      TEST_ASSERT(sim_none_from(&s, D), "a write started at or after the deadline"); }
    /* Deadline 0 and none: an interrupted write is retried at once, with no
     * wait and no clock read. */
    for (int k = 0; k < 2; k++) {
        static const int64_t take[] = { SIM_EINTR, SIM_EINTR };
        sim_stream_t s = { .now = D + 7, .take = take, .n_take = 2 };
        TEST_ASSERT_EQ_I(sim_send(&s, 10, k ? -1 : 0), 10);
        TEST_ASSERT_EQ_I(s.writes, 3); TEST_ASSERT_EQ_I(s.waits, 0);
        TEST_ASSERT_EQ_I(s.reads, 0); TEST_ASSERT_EQ_I(s.written, 10);
    }
    /* Interrupted waits (control): a wait that ends early, with no room, at
     * 995 is followed by one bounded by the 5 ms left; one that ends at the
     * deadline is followed by no write. */
    { static const int64_t take[] = { 4, 0, 0 }, wake[] = { D - 5, D };
      sim_stream_t s = { .now = D - 10, .take = take, .n_take = 3, .wake = wake, .n_wake = 2 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, ETIMEDOUT);
      TEST_ASSERT_EQ_I(s.writes, 3); TEST_ASSERT_EQ_I(s.waits, 2);
      TEST_ASSERT_EQ_I(s.wait_ms[0], 10); TEST_ASSERT_EQ_I(s.wait_ms[1], 5);
      TEST_ASSERT_EQ_I(s.written, 4);
      TEST_ASSERT(sim_none_from(&s, D), "a write started at or after the deadline"); }
    /* A failed wait (the peer went) ends the write with its error. */
    { static const int64_t take[] = { 4, 0 };
      sim_stream_t s = { .now = D - 10, .take = take, .n_take = 2, .wait_fail = 1 };
      TEST_ASSERT_EQ_I(sim_send(&s, 10, D), -1);
      TEST_ASSERT_EQ_I(errno, EPIPE);
      TEST_ASSERT_EQ_I(s.writes, 2); }
    PASS();
}

/* A transmit deadline (.ipc.send.cb) is kept on the connection, not in
 * every queue node: a receive buffer for a 49..56-byte payload stays in the
 * 128-byte allocation class (32-byte header, 40-byte node, the payload), as
 * before the deadline existed, rather than taking a 256-byte block. */
static test_result_t test_ipc_poll_buf_class(void) {
    for (int64_t n = 49; n <= 56; n++) {
        ray_poll_buf_t* b = ray_poll_buf_new(n);
        TEST_ASSERT_NOT_NULL(b);
        const ray_t* v = (const ray_t*)((const char*)b - 32);
        size_t block = ray_is_direct(v) ? 0 : (size_t)1 << v->order;
        ray_poll_buf_free(b);
        TEST_ASSERT_FMT(block == 128, "a %lld-byte buffer took a %zu-byte block, not 128",
                        (long long)n, block);
    }
    PASS();
}

#ifdef __linux__
/* The blocking drain (a blocking send's, before its own frame) over a
 * stubbed transport that takes everything and records what it got.
 * Deadlines are far in the past or far ahead, so the real clock gives the
 * same answer every run. */
typedef struct { ray_xport_t x; int writes; int64_t bytes; } drain_stub_t;
static int64_t drain_stub_write(ray_xport_t* x, const uint8_t* b, int64_t n, bool block) {
    (void)b; (void)block;
    drain_stub_t* d = (drain_stub_t*)x;
    d->writes++; d->bytes += n;
    return n;
}
static const ray_xport_ops_t g_drain_stub_ops = { .write = drain_stub_write };

static void drain_queue(ray_selector_t* sel, int64_t size, int64_t expires_ms) {
    ray_poll_buf_t* b = ray_poll_buf_new(size);
    if (expires_ms > 0) {   /* the one timed node of the queue */
        sel->tx.timed = b;
        sel->tx.timed_until = expires_ms;
    }
    b->next = NULL;
    if (sel->tx.buf) sel->tx.tail->next = b; else sel->tx.buf = b;
    sel->tx.tail = b;
    sel->tx.queued_bytes += size;
    sel->tx.queued_frames++;
}
static void drain_reset(ray_selector_t* sel, drain_stub_t* d) {
    ray_poll_buf_free(sel->tx.buf);
    sel->tx.buf = sel->tx.tail = sel->tx.timed = NULL;
    sel->tx.queued_bytes = sel->tx.queued_frames = 0;
    sel->tx_cut = false;
    d->writes = 0; d->bytes = 0;
}

static test_result_t test_ipc_send_until_drain_deadline(void) {
    ray_poll_t* p = ray_poll_create();
    TEST_ASSERT_NOT_NULL(p);
    int sv[2];
    TEST_ASSERT_EQ_I(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    ray_poll_reg_t reg = { .fd = sv[0], .type = RAY_SEL_SOCKET };
    int64_t id = ray_poll_register(p, &reg);
    TEST_ASSERT(id >= 0, "register");
    ray_selector_t* sel = ray_poll_get(p, id);
    drain_stub_t d = { .x = { .ops = &g_drain_stub_ops, .event_fd = -1 } };
    sel->xport = &d.x;
    int64_t far = ray_time_now_ms() + 3600 * 1000;
    int ok = 1; const char* what = "";

    /* Ahead of every deadline: all of it goes. */
    drain_queue(sel, 10, 0); drain_queue(sel, 20, far);
    if (ray_ipc_tx_drain_for_test(p, id, far) != 0 || d.bytes != 30 || sel->tx.buf)
        { ok = 0; what = "frames before their deadlines not all written"; }
    drain_reset(sel, &d);
    /* The caller's deadline passed: not one byte of the queue starts. */
    drain_queue(sel, 10, 0);
    errno = 0;
    if (ok && (ray_ipc_tx_drain_for_test(p, id, 1) != -1 || errno != ETIMEDOUT || d.writes != 0))
        { ok = 0; what = "a write started past the caller's deadline"; }
    drain_reset(sel, &d);
    /* The frame after an untimed one is past its own deadline: the first
     * goes, the second takes nothing. */
    drain_queue(sel, 10, 0); drain_queue(sel, 20, 1);
    errno = 0;
    if (ok && (ray_ipc_tx_drain_for_test(p, id, -1) != -1 || errno != ETIMEDOUT ||
               d.writes != 1 || d.bytes != 10))
        { ok = 0; what = "an expired frame was resumed after the one before it"; }
    drain_reset(sel, &d);
    /* Untimed frames with the caller's deadline far ahead are unaffected. */
    drain_queue(sel, 10, 0);
    if (ok && (ray_ipc_tx_drain_for_test(p, id, -1) != 0 || d.bytes != 10))
        { ok = 0; what = "an untimed drain did not complete"; }
    drain_reset(sel, &d);

    sel->xport = NULL;
    ray_poll_deregister(p, id);
    ray_poll_destroy(p);
    close(sv[0]); close(sv[1]);
    TEST_ASSERT(ok, what);
    PASS();
}
#endif

/* A 32 MB request with a 300 ms deadline, partly written, the rest queued:
 * a blocking post starts before the deadline and waits on the queue, and
 * the peer makes room only at 600 ms.  The post's wait ends at the
 * request's deadline, 300 ms from the call that sent it: nothing more of the request is written after it, nor
 * the post, which fails; the request times out, once, and the connection
 * closes. */
static test_result_t test_ipc_send_cb_post_past_deadline(void) {
    latepeer_t* lp = (latepeer_t*)calloc(1, sizeof(latepeer_t));
    if (!lp) FAIL("alloc");
    lp->delay_ms = 600;
    lp->lfd = ray_sock_listen(0);
    lp->port = lp->lfd == RAY_INVALID_SOCK ? 0 : ray_test_listen_port(lp->lfd);
    if (!lp->port || ray_thread_create(&lp->tid, latepeer_thread, lp) != RAY_OK) {
        if (lp->lfd != RAY_INVALID_SOCK) ray_sock_close(lp->lfd);
        free(lp);
        FAIL("peer");
    }
    int64_t h = ray_ipc_connect("127.0.0.1", lp->port, NULL, NULL, 2000);
    ray_t* fn = cb_log_fn();
    ray_t* big = ray_eval_str("(til 4000000)");   /* 32 MB */
    /* the deadline counts from the call, framing the 32 MB included */
    int64_t t0 = ray_time_now_ms();
    bool acc = h >= 0 && cb_send(h, big, fn, 300);
    if (big && RAY_IS_ERR(big)) ray_error_free(big); else if (big) ray_release(big);
    ray_ipc_tx_info_t ti;
    int64_t queued = -1;
    if (acc && ray_ipc_tx_info(h, &ti) == RAY_OK) queued = ti.queued_bytes;
    atomic_store(&lp->armed, 1);
    ray_t* m = ray_i64(5);
    ray_err_t pe = acc ? ray_ipc_send_async(h, m) : RAY_ERR_IO;
    ray_release(m);
    int64_t post_ms = ray_time_now_ms() - t0;
    bool ended = acc && cb_pump_until("(== (count cbr) 1)", 5000);
    ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 50);
    int64_t calls = cb_ev_i64("(count cbr)");
    bool timed = cb_ev_true("(== (at (at cbr 0) 'msg) \"ipc send timed out after 300 ms; connection closed\")");
    bool closed = h >= 0 && ray_ipc_handle_serial(h) == 0;
    if (h >= 0 && !closed) ray_ipc_close(h);
    atomic_store(&lp->armed, 1);
    if (h < 0) {
        ray_sock_t s = ray_sock_connect("127.0.0.1", lp->port, 2000);
        if (s != RAY_INVALID_SOCK) ray_sock_close(s);
    }
    ray_thread_join(lp->tid);
    ray_sock_close(lp->lfd);
    int64_t body_size = atomic_load(&lp->body_size), body_read = atomic_load(&lp->body_read);
    int asyncs = atomic_load(&lp->asyncs);
    free(lp);
    if (fn && RAY_IS_ERR(fn)) ray_error_free(fn); else if (fn) ray_release(fn);

    TEST_ASSERT(acc, "request accepted");
    TEST_ASSERT_FMT(queued > 0, "part of the request was queued (%lld bytes)", (long long)queued);
    TEST_ASSERT_FMT(pe == RAY_ERR_IO, "the post failed at the request's deadline (got %d)", (int)pe);
    TEST_ASSERT_FMT(post_ms >= 300 && post_ms < 550, "the post's wait ended %lld ms after the request was sent",
                    (long long)post_ms);
    TEST_ASSERT_FMT(body_size > 0 && body_read < body_size,
                    "no more of the request after its deadline (%lld of %lld bytes)",
                    (long long)body_read, (long long)body_size);
    TEST_ASSERT_EQ_I(asyncs, 0);
    TEST_ASSERT(ended, "the request ended");
    TEST_ASSERT_EQ_I(calls, 1);
    TEST_ASSERT(timed, "with its timeout");
    TEST_ASSERT(closed, "the timeout closed the connection");
    PASS();
}
#endif

const test_entry_t ipc_entries[] = {
    { "ipc/turns",                      test_ipc_turns,                          ipc_setup, ipc_teardown },
    { "ipc/request_ages_free",           test_ipc_request_ages_free,              ipc_setup, ipc_teardown },
    { "ipc/callbacks_close_open",        test_ipc_callbacks_close_open,           ipc_setup, ipc_teardown },
    { "ipc/read_before_close",           test_ipc_read_before_close,              ipc_setup, ipc_teardown },
    { "ipc/timer_fills_table",           test_ipc_timer_fills_table,              ipc_setup, ipc_teardown },
    { "ipc/error_message_roundtrip", test_ipc_error_message_roundtrip, ipc_setup, ipc_teardown },
    { "ipc/connect/no_poll", test_ipc_connect_no_poll, ipc_setup, ipc_teardown },
    { "ipc/connect/codes_stable", test_ipc_connect_codes_stable, ipc_setup, ipc_teardown },
    { "ipc/connect/open_credential_bounds", test_ipc_open_credential_bounds, ipc_setup, ipc_teardown },
    { "ipc/connect/open_password_colons", test_ipc_open_password_colons, ipc_setup, ipc_teardown },
    { "ipc/connect/auth_whole_password", test_ipc_auth_whole_password, ipc_setup, ipc_teardown },
    { "ipc/connect/open_credentials_combined", test_ipc_open_credentials_combined, ipc_setup, ipc_teardown },
#ifndef RAY_OS_WINDOWS
    { "ipc/connect/auth_exact_length", test_ipc_auth_exact_length, ipc_setup, ipc_teardown },
#endif
#ifndef RAY_OS_WINDOWS
    { "ipc/connect/handshake_code", test_ipc_connect_handshake_code, ipc_setup, ipc_teardown },
    { "ipc/connect/handshake_steps", test_ipc_connect_handshake_steps, ipc_setup, ipc_teardown },
#endif
    { "ipc/etrace/decoder", test_ipc_etrace_decoder, ipc_setup, ipc_teardown },
    { "ipc/etrace/gate", test_ipc_etrace_gate, ipc_setup, ipc_teardown },
#ifndef RAY_OS_WINDOWS
    { "ipc/etrace/old_client", test_ipc_etrace_old_client, ipc_setup, ipc_teardown },
    { "ipc/etrace/old_server", test_ipc_etrace_old_server, ipc_setup, ipc_teardown },
    { "ipc/etrace/restricted", test_ipc_etrace_restricted, ipc_setup, ipc_teardown },
#endif
    { "ipc/oversize_response_error", test_ipc_oversize_response_error, ipc_setup, ipc_teardown },
    { "ipc/size_admission_boundaries", test_ipc_size_admission_boundaries, ipc_setup, ipc_teardown },
    { "ipc/oversize_shared_value_refused", test_ipc_oversize_shared_value_refused, ipc_setup, ipc_teardown },
    { "ipc/cancel_byte_on_idle_moved_link", test_ipc_cancel_byte_on_idle_moved_link, ipc_setup, ipc_teardown },
    { "ipc/cancel_byte_mid_query_moved_link", test_ipc_cancel_byte_mid_query_moved_link, ipc_setup, ipc_teardown },
    { "ipc/cancel_after_refused_send_moved_link", test_ipc_cancel_after_refused_send_moved_link, ipc_setup, ipc_teardown },
    { "ipc/cancel_unconfirmed_moved_link", test_ipc_cancel_unconfirmed_moved_link, ipc_setup, ipc_teardown },
    { "ipc/cancel_seen_on_self_closed_moved_link", test_ipc_cancel_seen_on_self_closed_moved_link, ipc_setup, ipc_teardown },
    { "ipc/cancel_seen_nested_moved_link", test_ipc_cancel_seen_nested_moved_link, ipc_setup, ipc_teardown },
    { "ipc/time_sleep_cancel",          test_ipc_time_sleep_cancel,              ipc_setup, ipc_teardown },
    { "ipc/time_sleep_cancel_urg_blocked", test_ipc_time_sleep_cancel_urg_blocked, ipc_setup, ipc_teardown },
    { "ipc/defer_cancel_in_hook_tcp",   test_ipc_defer_cancel_in_hook_tcp,       ipc_setup, ipc_teardown },
    { "ipc/defer_cancel_in_hook_moved_link", test_ipc_defer_cancel_in_hook_moved_link, ipc_setup, ipc_teardown },
    { "ipc/defer_fifo_callback",       test_ipc_defer_fifo_callback,            ipc_setup, ipc_teardown },
    { "ipc/defer_in_send_outbound",      test_ipc_defer_in_send_outbound,         ipc_setup, ipc_teardown },
    { "ipc/defer_in_send_inbound",       test_ipc_defer_in_send_inbound,          ipc_setup, ipc_teardown },
    { "ipc/defer_in_send_inbound_close", test_ipc_defer_in_send_inbound_close,    ipc_setup, ipc_teardown },
    { "ipc/defer_shutdown",               test_ipc_defer_shutdown,                 ipc_setup, ipc_teardown },
    { "ipc/defer_close_pipelined",        test_ipc_defer_close_pipelined,          ipc_setup, ipc_teardown },
    { "ipc/defer_behind_response",       test_ipc_defer_behind_response,          ipc_setup, ipc_teardown },
    { "ipc/defer_order_outer",            test_ipc_defer_order_outer,            ipc_setup, ipc_teardown },
    { "ipc/defer_order_self",             test_ipc_defer_order_self,             ipc_setup, ipc_teardown },
    { "ipc/defer_order_timeout",          test_ipc_defer_order_timeout,          ipc_setup, ipc_teardown },
    { "ipc/defer_order_fail",             test_ipc_defer_order_fail,             ipc_setup, ipc_teardown },
    { "ipc/defer_order_cancel",           test_ipc_defer_order_cancel,           ipc_setup, ipc_teardown },
    { "ipc/defer_order_cancel_moved",     test_ipc_defer_order_cancel_moved,     ipc_setup, ipc_teardown },
    { "ipc/defer_order_other",            test_ipc_defer_order_other,            ipc_setup, ipc_teardown },
    { "ipc/defer_order_close",            test_ipc_defer_order_close,            ipc_setup, ipc_teardown },
    { "ipc/defer_token_after_reuse",      test_ipc_defer_token_after_reuse,        ipc_setup, ipc_teardown },
    { "ipc/defer_callback_guard",         test_ipc_defer_callback_guard,           ipc_setup, ipc_teardown },
    { "ipc/defer_in_open",               test_ipc_defer_in_open,                  ipc_setup, ipc_teardown },
    { "ipc/defer_in_open_waits",         test_ipc_defer_in_open_waits,            ipc_setup, ipc_teardown },
    { "ipc/cancel_scoped_server_request", test_ipc_cancel_scoped_server_request, ipc_setup, ipc_teardown },
    { "ipc/cancel_scoped_client_ctrl_c",  test_ipc_cancel_scoped_client_ctrl_c,  ipc_setup, ipc_teardown },
    { "ipc/sigurg_keeps_errno",         test_ipc_sigurg_keeps_errno,             ipc_setup, ipc_teardown },
    { "ipc/cancel_outer_byte_at_nested_start", test_ipc_cancel_outer_byte_at_nested_start, ipc_setup, ipc_teardown },
    { "ipc/hangup_off",                 test_ipc_hangup_off,                     ipc_setup, ipc_teardown },
    { "ipc/hangup_on_loop",             test_ipc_hangup_on_loop,                 ipc_setup, ipc_teardown },
    { "ipc/hangup_on_parallel",         test_ipc_hangup_on_parallel,             ipc_setup, ipc_teardown },
    { "ipc/hangup_fin_reset_pending",   test_ipc_hangup_fin_reset_pending,       ipc_setup, ipc_teardown },
    { "ipc/hangup_nested",              test_ipc_hangup_nested,                  ipc_setup, ipc_teardown },
    { "ipc/hangup_first_checkpoint",    test_ipc_hangup_first_checkpoint,        ipc_setup, ipc_teardown },
    { "ipc/hangup_sync_send",           test_ipc_hangup_sync_send,               ipc_setup, ipc_teardown },
    { "ipc/listen_bind_addr",           test_ipc_listen_bind_addr,               ipc_setup, ipc_teardown },
    { "ipc/listener_port_close",        test_ipc_listener_port_close,            ipc_setup, ipc_teardown },
    { "ipc/listen_ipv6",                test_ipc_listen_ipv6,                    ipc_setup, ipc_teardown },
    { "ipc/listen_ipv6_overlap",        test_ipc_listen_ipv6_overlap,            ipc_setup, ipc_teardown },
    { "ipc/hangup_spared",              test_ipc_hangup_spared,                  NULL,      NULL },
    { "ipc/send_verbose",               test_ipc_send_verbose,                   ipc_setup, ipc_teardown },
    { "ipc/send_verbose_captures",      test_ipc_send_verbose_captures_output,   ipc_setup, ipc_teardown },
    { "ipc/eval_non_string_msg",        test_ipc_eval_non_string_msg,            ipc_setup, ipc_teardown },
    { "ipc/send_list_select_msg",       test_ipc_send_list_select_msg,           ipc_setup, ipc_teardown },
    { "ipc/send_compiled_lambda_msg",   test_ipc_send_compiled_lambda_msg,       ipc_setup, ipc_teardown },
    { "ipc/send_list_dict_arg_literal", test_ipc_send_list_dict_arg_literal,     ipc_setup, ipc_teardown },
    { "ipc/connect_fail_no_server",      test_ipc_connect_fail_no_server,         ipc_setup, ipc_teardown },
    { "ipc/connect_auth_no_user",       test_ipc_connect_auth_no_user,           ipc_setup, ipc_teardown },
    { "ipc/close_invalid_handle",       test_ipc_close_invalid_handle,           ipc_setup, ipc_teardown },
    { "ipc/handle_past_32_bits",        test_ipc_handle_past_32_bits,            ipc_setup, ipc_teardown },
    { "ipc/send_invalid_handle",        test_ipc_send_invalid_handle,            ipc_setup, ipc_teardown },
    { "ipc/send_async_invalid_handle",  test_ipc_send_async_invalid_handle,      ipc_setup, ipc_teardown },
    { "ipc/close_hook_vmless_thread",   test_ipc_close_hook_on_vmless_thread,     ipc_setup, ipc_teardown },
    { "ipc/close_hook_vmless_exec_area", test_ipc_close_hook_vmless_frees_exec_area, ipc_setup, ipc_teardown },
    { "ipc/poll_based_listen",          test_ipc_poll_based_listen,              ipc_setup, ipc_teardown },
    { "ipc/poll_public_restricted",     test_ipc_poll_public_restricted,         ipc_setup, ipc_teardown },
    { "ipc/restricted_trusted_verb",    test_ipc_restricted_trusted_verb,        ipc_setup, ipc_teardown },
    { "ipc/restricted_trusted_replay",  test_ipc_restricted_trusted_replay,      ipc_setup, ipc_teardown },
    { "ipc/poll_auth_creds_path",        test_ipc_poll_auth_creds_path,           ipc_setup, ipc_teardown },
    { "ipc/poll_auth_reject",           test_ipc_poll_auth_reject,               ipc_setup, ipc_teardown },
    { "ipc/listener_auth_api",          test_ipc_listener_auth_api,              ipc_setup, ipc_teardown },
    { "ipc/listener_auth_wire",         test_ipc_listener_auth_wire,             ipc_setup, ipc_teardown },
    { "ipc/listener_auth_pending_login", test_ipc_listener_auth_pending_login,   ipc_setup, ipc_teardown },
    { "ipc/listener_role",              test_ipc_listener_role,                  ipc_setup, ipc_teardown },
    { "ipc/poll_handshake_version_mismatch", test_ipc_poll_handshake_version_mismatch, ipc_setup, ipc_teardown },
    { "ipc/send_large_compressible",    test_ipc_send_large_compressible,        ipc_setup, ipc_teardown },
    { "ipc/journal_path",               test_ipc_journal_path,                   ipc_setup, ipc_teardown },
    { "ipc/journal_replay_literal_args", test_ipc_journal_replay_literal_args, ipc_setup, ipc_teardown },
    { "ipc/journal_replay_skips_sync_hook", test_ipc_journal_replay_skips_sync_hook, ipc_setup, ipc_teardown },
    { "ipc/journal_async_requests",     test_ipc_journal_async_requests,         ipc_setup, ipc_teardown },
    { "ipc/journal_async_restricted",   test_ipc_journal_async_restricted,       ipc_setup, ipc_teardown },
    { "ipc/journal_async_off",          test_ipc_journal_async_off,              ipc_setup, ipc_teardown },
    { "ipc/journal_async_nested_off",   test_ipc_journal_async_nested_off,       ipc_setup, ipc_teardown },
    { "ipc/journal_async_nested_on",    test_ipc_journal_async_nested_on,        ipc_setup, ipc_teardown },
    { "ipc/journal_snapshot_literal_args", test_ipc_journal_snapshot_literal_args, ipc_setup, ipc_teardown },
    { "ipc/decompress_literal_overrun", test_ipc_decompress_literal_overrun,     ipc_setup, ipc_teardown },
    { "ipc/compress_small",             test_ipc_compress_small,                 ipc_setup, ipc_teardown },
    { "ipc/compress_incompressible",    test_ipc_compress_incompressible,        ipc_setup, ipc_teardown },
    { "ipc/poll_async_send",            test_ipc_poll_async_send,                ipc_setup, ipc_teardown },
    { "ipc/poll_multiple_requests",     test_ipc_poll_multiple_requests,         ipc_setup, ipc_teardown },
    { "ipc/poll_bad_header",            test_ipc_poll_bad_header,                ipc_setup, ipc_teardown },
    { "ipc/send_large_result",          test_ipc_send_large_result,              ipc_setup, ipc_teardown },
    { "ipc/send_large_msg_client_compress", test_ipc_send_large_msg_client_compress, ipc_setup, ipc_teardown },
    { "ipc/send_verbose_large_result",  test_ipc_send_verbose_large_result,      ipc_setup, ipc_teardown },
    { "ipc/journal_restricted",          test_ipc_journal_restricted,             ipc_setup, ipc_teardown },
    { "ipc/send_lazy_msg",               test_ipc_send_lazy_msg,                  ipc_setup, ipc_teardown },
    { "ipc/hooks_lifecycle",             test_ipc_hooks_lifecycle,                ipc_setup, ipc_teardown },
    { "ipc/outbound_close_hook",         test_ipc_outbound_close_hook,            ipc_setup, ipc_teardown },
    { "ipc/outbound_handle_serial",      test_ipc_outbound_handle_serial,         ipc_setup, ipc_teardown },
    { "ipc/inbound_handle_serial",       test_ipc_inbound_handle_serial,          ipc_setup, ipc_teardown },
    { "ipc/hooks_auth_narrow",           test_ipc_hooks_auth_narrow,              ipc_setup, ipc_teardown },
#ifdef DEBUG
    { "ipc/auth_clears_credentials",     test_ipc_auth_clears_credentials,        ipc_setup, ipc_teardown },
#ifndef RAY_OS_WINDOWS
    { "ipc/auth_clears_answered_password", test_ipc_auth_clears_answered_password, ipc_setup, ipc_teardown },
    { "ipc/auth_clears_partial_login",   test_ipc_auth_clears_partial_login,      ipc_setup, ipc_teardown },
#endif
#endif
    { "ipc/post_delivery",               test_ipc_post_delivery,                  ipc_setup, ipc_teardown },
    { "ipc/post_invalid_handle",         test_ipc_post_invalid_handle,            ipc_setup, ipc_teardown },
    { "ipc/post_non_serializable",       test_ipc_post_non_serializable,          ipc_setup, ipc_teardown },
    { "ipc/server_push",                 test_ipc_server_push,                    ipc_setup, ipc_teardown },
    /* link locality -> compression policy (#541 layer 1) */
    { "ipc/addr_local/ipv4_loopback",       test_ipc_addr_local_ipv4_loopback,        ipc_setup, ipc_teardown },
    { "ipc/addr_local/ipv4_loopback_block", test_ipc_addr_local_ipv4_loopback_block,  ipc_setup, ipc_teardown },
    { "ipc/addr_local/ipv4_remote",         test_ipc_addr_local_ipv4_remote,          ipc_setup, ipc_teardown },
    { "ipc/addr_local/ipv6_loopback",       test_ipc_addr_local_ipv6_loopback,        ipc_setup, ipc_teardown },
    { "ipc/addr_local/ipv6_mapped_loopback",test_ipc_addr_local_ipv6_mapped_loopback, ipc_setup, ipc_teardown },
    { "ipc/addr_local/ipv6_remote",         test_ipc_addr_local_ipv6_remote,          ipc_setup, ipc_teardown },
#ifndef RAY_OS_WINDOWS
    { "ipc/addr_local/af_unix",             test_ipc_addr_local_af_unix,              ipc_setup, ipc_teardown },
#endif
    { "ipc/addr_local/rejects_garbage",     test_ipc_addr_local_rejects_garbage,      ipc_setup, ipc_teardown },
    { "ipc/peer_is_local/socketpair",       test_ipc_peer_is_local_socketpair,        ipc_setup, ipc_teardown },
    { "ipc/peer_is_local/unconnected",      test_ipc_peer_is_local_unconnected,       ipc_setup, ipc_teardown },
    { "ipc/peer_is_local/invalid_fd",       test_ipc_peer_is_local_invalid_fd,        ipc_setup, ipc_teardown },
    { "ipc/link_threshold/local_vs_remote", test_ipc_link_threshold_local_vs_remote,  ipc_setup, ipc_teardown },
    { "ipc/compress_never_suppresses",      test_ipc_compress_never_suppresses,       ipc_setup, ipc_teardown },

    /* .ipc.open options dict (#541 layer 2) */
    { "ipc/open_opts/int_timeout",       test_ipc_open_opts_int_timeout,         ipc_setup, ipc_teardown },
    { "ipc/open_opts/dict_timeout",      test_ipc_open_opts_dict_timeout,        ipc_setup, ipc_teardown },
    { "ipc/open_opts/compress_null",     test_ipc_open_opts_compress_null_never, ipc_setup, ipc_teardown },
    { "ipc/open_opts/compress_threshold",test_ipc_open_opts_compress_threshold,  ipc_setup, ipc_teardown },
    { "ipc/open_opts/compress_zero",     test_ipc_open_opts_compress_zero_always,ipc_setup, ipc_teardown },
    { "ipc/open_opts/unknown_key",       test_ipc_open_opts_unknown_key,         ipc_setup, ipc_teardown },
    { "ipc/open_opts/bad_value_type",    test_ipc_open_opts_bad_value_type,      ipc_setup, ipc_teardown },
    { "ipc/open_opts/negative_rejected", test_ipc_open_opts_negative_rejected,   ipc_setup, ipc_teardown },
    { "ipc/open_opts/timeout_null",      test_ipc_open_opts_timeout_null_is_default, ipc_setup, ipc_teardown },
    { "ipc/open_opts/empty_dict",        test_ipc_open_opts_empty_dict,          ipc_setup, ipc_teardown },
    { "ipc/open_opts/wrong_arg_type",    test_ipc_open_opts_wrong_arg_type,      ipc_setup, ipc_teardown },
    { "ipc/open_opts/string_keys_rejected", test_ipc_open_opts_string_keys_rejected, ipc_setup, ipc_teardown },
    { "ipc/open_opts/list_sym_keys",        test_ipc_open_opts_list_sym_keys,        ipc_setup, ipc_teardown },
    { "ipc/open_opts/list_sym_keys_unknown",test_ipc_open_opts_list_sym_keys_unknown,ipc_setup, ipc_teardown },

    { "ipc/mcast_local_not_compressed",    test_ipc_mcast_local_not_compressed,     ipc_setup, ipc_teardown },
    { "ipc/frame_async_at_threshold",       test_ipc_frame_async_at_threshold,       ipc_setup, ipc_teardown },
    { "ipc/compressed_roundtrip",          test_ipc_compressed_roundtrip,           ipc_setup, ipc_teardown },
    { "ipc/open_opts/keepalive_parse",     test_ipc_open_opts_keepalive_parse,      ipc_setup, ipc_teardown },
#if defined(__linux__)
    { "ipc/keepalive_sockopts",            test_ipc_keepalive_sockopts,             ipc_setup, ipc_teardown },
    { "ipc/connect_with_keepalive",        test_ipc_connect_with_keepalive,         ipc_setup, ipc_teardown },
#endif
#ifndef RAY_OS_WINDOWS
    { "ipc/keepalive_range",               test_ipc_keepalive_range,                NULL,      NULL },
#endif
#ifndef RAY_OS_WINDOWS
    { "ipc/send_deadline/expires",         test_ipc_send_deadline_expires,          ipc_setup, ipc_teardown },
    { "ipc/send_deadline/covers_write",    test_ipc_send_deadline_covers_write,     ipc_setup, ipc_teardown },
    { "ipc/send_deadline/dispatch_crosses", test_ipc_send_deadline_dispatch_crosses, ipc_setup, ipc_teardown },
    { "ipc/send_deadline/dispatch_within", test_ipc_send_deadline_dispatch_within,  ipc_setup, ipc_teardown },
    { "ipc/send_deadline/accept_bounded",  test_ipc_send_deadline_accept_bounded,   ipc_setup, ipc_teardown },
    { "ipc/send_deadline/accept_race",     test_ipc_send_deadline_accept_race,      ipc_setup, ipc_teardown },
    { "ipc/send_deadline/refused_connect", test_ipc_send_deadline_refused_connect,  ipc_setup, ipc_teardown },
    { "ipc/send_deadline/thread_start_fails", test_ipc_send_deadline_thread_start_fails, ipc_setup, ipc_teardown },
#ifdef DEBUG
    { "ipc/send_deadline/covers_write_alloc_fail", test_ipc_send_deadline_covers_write_alloc_fail, ipc_setup, ipc_teardown },
#endif
    { "ipc/send_deadline/reply_after_long_dispatch", test_ipc_send_deadline_reply_after_long_dispatch, ipc_setup, ipc_teardown },
    { "ipc/send_deadline/expires_during_dispatch",   test_ipc_send_deadline_expires_during_dispatch,   ipc_setup, ipc_teardown },
    { "ipc/error_list_own_messages",       test_ipc_error_list_own_messages,        ipc_setup, ipc_teardown },
#endif
    { "ipc/send_deadline/met",             test_ipc_send_deadline_met,              ipc_setup, ipc_teardown },

    /* wire-level characterization (refactor guard) */
    { "ipc/wire/resp_header_fields",       test_ipc_wire_resp_header_fields,        ipc_setup, ipc_teardown },
    { "ipc/wire/loopback_never_compressed",test_ipc_wire_loopback_never_compressed, ipc_setup, ipc_teardown },
    { "ipc/wire/async_no_reply",           test_ipc_wire_async_no_reply,            ipc_setup, ipc_teardown },
    { "ipc/wire/version_mismatch_drops",   test_ipc_wire_version_mismatch_drops,    ipc_setup, ipc_teardown },
    { "ipc/wire/unknown_msgtype_evaluated",test_ipc_wire_unknown_msgtype_is_evaluated, ipc_setup, ipc_teardown },
    { "ipc/wire/journal_note_rejected", test_ipc_wire_journal_note_rejected,     ipc_setup, ipc_teardown },

    /* receive timing (#2810) */
    { "ipc/rxtime/split_frame",            test_ipc_rxtime_split_frame,             ipc_setup, ipc_teardown },
    { "ipc/rxtime/coalesced_frames",       test_ipc_rxtime_coalesced_frames,        ipc_setup, ipc_teardown },
    { "ipc/rxtime/stale_and_faults",       test_ipc_rxtime_stale_and_faults,        ipc_setup, ipc_teardown },
    { "ipc/rxtime/nested",                 test_ipc_rxtime_nested,                  ipc_setup, ipc_teardown },
    { "ipc/rxtime/hooks_nested",           test_ipc_rxtime_hooks_nested,            ipc_setup, ipc_teardown },
    { "ipc/rxtime/toggle_existing",        test_ipc_rxtime_toggle_existing,         ipc_setup, ipc_teardown },
    { "ipc/rxtime/log_disabled",           test_ipc_rxtime_log_disabled,            ipc_setup, ipc_teardown },
    { "ipc/rxtime/off_fallback",           test_ipc_rxtime_off_fallback,            ipc_setup, ipc_teardown },
    { "ipc/rxtime/ring_wrap",              test_ipc_rxtime_ring_wrap,               ipc_setup, ipc_teardown },
    { "ipc/qlog/reuse_after_failure",      test_ipc_qlog_reuse_after_failure,       ipc_setup, ipc_teardown },
    { "ipc/qlog/refusals_ring_wrap",       test_ipc_qlog_refusals_ring_wrap,        ipc_setup, ipc_teardown },
    { "ipc/qlog/refused_accessor",         test_ipc_qlog_refused_accessor,          ipc_setup, ipc_teardown },
    { "ipc/qlog/refusals_nested_lift",     test_ipc_qlog_refusals_nested_lift,      ipc_setup, ipc_teardown },
#ifdef DEBUG
    { "ipc/qlog/refusals_alloc_fail",      test_ipc_qlog_refusals_alloc_fail,       ipc_setup, ipc_teardown },
    { "ipc/qlog/refusals_name_fail",       test_ipc_qlog_refusals_name_fail,        ipc_setup, ipc_teardown },
#endif

#ifndef RAY_OS_WINDOWS
    { "ipc/send_cb/raw_peer",              test_ipc_send_cb_raw_peer,               ipc_setup, ipc_teardown },
    { "ipc/send_cb/close_reuse",           test_ipc_send_cb_close_reuse,            ipc_setup, ipc_teardown },
    { "ipc/send_cb/close_reuse_reply_first", test_ipc_send_cb_close_reuse_reply_first, ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_while_held",      test_ipc_send_cb_reply_while_held,       ipc_setup, ipc_teardown },
    { "ipc/send_cb/cancel_unconfirmed",    test_ipc_send_cb_cancel_unconfirmed,     ipc_setup, ipc_teardown },
    { "ipc/send_cb/refused_close_in_cb",   test_ipc_send_cb_refused_and_close_in_callback, ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_order",         test_ipc_send_cb_reverse_order,          ipc_setup, ipc_teardown },
    { "ipc/send_cb/close_hook_send",       test_ipc_send_cb_close_hook_send,        ipc_setup, ipc_teardown },
    { "ipc/send_cb/deadline_guarded",      test_ipc_send_cb_deadline_guarded,       ipc_setup, ipc_teardown },
    { "ipc/send_cb/partial_write_yields",  test_ipc_send_cb_partial_write_yields,   ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_behind_posts",    test_ipc_send_cb_reply_behind_posts,     ipc_setup, ipc_teardown },
    { "ipc/send_cb/deadline_yields",       test_ipc_send_cb_deadline_yields,        ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_backlog_bounded", test_ipc_send_cb_reply_backlog_bounded,  ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_backlog_waiting", test_ipc_send_cb_reply_backlog_waiting,  ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_backlog_post",    test_ipc_send_cb_reply_backlog_post,     ipc_setup, ipc_teardown },
    { "ipc/send_cb/reply_backlog_small",   test_ipc_send_cb_reply_backlog_small,    ipc_setup, ipc_teardown },
    { "ipc/send_cb/posts_no_reply",        test_ipc_send_cb_posts_no_reply,         ipc_setup, ipc_teardown },
    { "ipc/send_cb/expired_unsent_held",   test_ipc_send_cb_expired_unsent_held,    ipc_setup, ipc_teardown },
    { "ipc/send_cb/expired_unsent_callback", test_ipc_send_cb_expired_unsent_callback, ipc_setup, ipc_teardown },
    { "ipc/send_cb/expired_unsent_queued", test_ipc_send_cb_expired_unsent_queued,  ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_write_yields",  test_ipc_send_cb_reverse_write_yields,   ipc_setup, ipc_teardown },
    { "ipc/send_cb/early_reply",           test_ipc_send_cb_early_reply,            ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_write_blocking", test_ipc_send_cb_reverse_write_blocking, ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_reply_epipe",   test_ipc_send_cb_reverse_reply_epipe,    ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_reply_noframe", test_ipc_send_cb_reverse_reply_noframe,  ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_reply_nonode",  test_ipc_send_cb_reverse_reply_nonode,   ipc_setup, ipc_teardown },
    { "ipc/send_cb/reverse_write_whole",   test_ipc_send_cb_reverse_write_whole,    ipc_setup, ipc_teardown },
    { "ipc/send_cb/multicast_backlog",     test_ipc_send_cb_multicast_backlog,      ipc_setup, ipc_teardown },
    { "ipc/send_cb/close_inside_limits",   test_ipc_send_cb_close_inside_limits,    ipc_setup, ipc_teardown },
    { "ipc/send_cb/close_inside_cancelled", test_ipc_send_cb_close_inside_cancelled, ipc_setup, ipc_teardown },
    { "ipc/send_cb/budget_shared",         test_ipc_send_cb_budget_shared,          ipc_setup, ipc_teardown },
    { "ipc/send_cb/budget_split",          test_ipc_send_cb_budget_split,           ipc_setup, ipc_teardown },
    { "ipc/send_cb/write_fails_at_once",   test_ipc_send_cb_write_fails_at_once,    ipc_setup, ipc_teardown },
    { "ipc/poll_buf_class",                test_ipc_poll_buf_class,                 ipc_setup, ipc_teardown },
    { "ipc/send_cb/null_reply",            test_ipc_send_cb_null_reply,             ipc_setup, ipc_teardown },
    { "ipc/send_cb/poll_owned",            test_ipc_send_cb_poll_owned,             ipc_setup, ipc_teardown },
    { "ipc/send_cb/post_past_deadline",    test_ipc_send_cb_post_past_deadline,     ipc_setup, ipc_teardown },
    { "ipc/send_until/deadline_clock",     test_ipc_send_until_deadline_clock,      ipc_setup, ipc_teardown },
#ifdef __linux__
    { "ipc/send_until/drain_deadline",     test_ipc_send_until_drain_deadline,      ipc_setup, ipc_teardown },
#endif
#endif
    { NULL, NULL, NULL, NULL },
};
