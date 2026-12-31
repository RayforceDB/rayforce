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

#ifndef RAY_TEST_IPC_HARNESS_H
#define RAY_TEST_IPC_HARNESS_H

/*
 * ipc_harness.h -- the one way to stand up an IPC server in tests.
 *
 * There used to be two: the poll API that production uses
 * (ray_ipc_listen on a ray_poll_t) and a second server implementation
 * behind ray_ipc_server_t, which despite its header comment did not wrap
 * the poll layer at all — it ran its own epoll/kqueue loop, its own
 * conns[] array and its own copies of the handshake and the header
 * validator.  Nothing in src/ used it; only tests did, so every
 * wire-level change had to be made twice and the test path could drift
 * from the production one silently.
 *
 * These helpers are `static inline` so each test translation unit gets
 * its own copy without unused-function warnings.
 */

#include "test.h"
#include <rayforce.h>
#include "core/ipc.h"
#include "core/poll.h"
#include "core/sock.h"
#include "core/runtime.h"
#include "mem/heap.h"
#include "mem/sys.h"
#include "lang/internal.h"
#ifdef RAY_OS_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#endif
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void ray_test_sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static inline uint16_t ray_test_listen_port(ray_sock_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname((int)fd, (struct sockaddr*)&addr, &len) < 0) return 0;
    return ntohs(addr.sin_port);
}

/* A client-side poll must be published on the runtime: IPC handles are
 * selector ids resolved there, exactly as main.c does at startup. */
static inline ray_poll_t* ray_test_client_poll(void) {
    ray_poll_t* p = ray_poll_create();
    if (p) ray_runtime_set_poll(p);
    return p;
}

static inline void ray_test_client_poll_done(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    if (p) { ray_runtime_set_poll(NULL); ray_poll_destroy(p); }
}

typedef struct {
    ray_poll_t* poll;
    ray_vm_t*   vm;
    uint16_t    port;
    ray_thread_t tid;
} ray_test_server_t;

static inline void ray_test_server_thread(void* arg) {
    ray_test_server_t* s = (ray_test_server_t*)arg;
    __VM = s->vm;                 /* TLS VM so ray_eval_str works here */
    ray_poll_run(s->poll);        /* returns once poll->code >= 0 */
}

/* Run ray_test_server_thread with the 8 MB stack a server's main thread has.
 * A thread gets 512 KB by default on macOS, and there an unoptimized
 * sanitizer build raises limit two calls into a request.  Otherwise as
 * ray_thread_create: SIGURG blocked, the thread's heap handed on at its end. */
#ifndef RAY_OS_WINDOWS
static inline void* ray_test_server_main(void* arg) {
    sigset_t urg;
    sigemptyset(&urg);
    sigaddset(&urg, SIGURG);
    pthread_sigmask(SIG_BLOCK, &urg, NULL);
    ray_test_server_thread(arg);
    ray_heap_abandon();
    return NULL;
}
static inline int ray_test_server_spawn(ray_test_server_t* s) {
    pthread_attr_t attr;
    pthread_t t;
    if (pthread_attr_init(&attr) != 0) return -1;
    int rc = pthread_attr_setstacksize(&attr, (size_t)8 << 20);
    if (rc == 0) rc = pthread_create(&t, &attr, ray_test_server_main, s);
    pthread_attr_destroy(&attr);
    if (rc != 0) return -1;
    s->tid = (ray_thread_t)t;
    return 0;
}
#else
static inline int ray_test_server_spawn(ray_test_server_t* s) {
    return ray_thread_create(&s->tid, ray_test_server_thread, s) == RAY_OK ? 0 : -1;
}
#endif

/* Stand up a listener on an ephemeral port and run its poll on a thread.
 * auth_secret NULL means no -u; restricted mirrors -U.  Both must be set
 * before ray_ipc_listen, which is why they are parameters rather than
 * fields the caller pokes afterwards.
 * Returns 0 on success, -1 on failure (caller fails the test). */
static inline int ray_test_server_start_opts(ray_test_server_t* s,
                                             const char* auth_secret,
                                             bool restricted) {
    memset(s, 0, sizeof(*s));
    s->poll = ray_poll_create();
    if (!s->poll) return -1;
    if (auth_secret) {
        size_t n = strlen(auth_secret);
        if (n >= sizeof(s->poll->auth_secret)) return -1;
        memcpy(s->poll->auth_secret, auth_secret, n + 1);
    }
    s->poll->restricted = restricted;
    int64_t id = ray_ipc_listen(s->poll, 0);
    if (id < 0) return -1;
    ray_selector_t* sel = ray_poll_get(s->poll, id);
    if (!sel) return -1;
    s->port = ray_test_listen_port((ray_sock_t)sel->fd);
    if (s->port == 0) return -1;

    s->vm = (ray_vm_t*)ray_sys_alloc(sizeof(ray_vm_t));
    if (!s->vm) return -1;
    ray_vm_init(s->vm, 99);

    if (ray_test_server_spawn(s) != 0) return -1;
    ray_test_sleep_ms(20);        /* let the thread reach poll_run */
    return 0;
}

static inline int ray_test_server_start(ray_test_server_t* s) {
    return ray_test_server_start_opts(s, NULL, false);
}

/* ray_poll_run blocks in epoll_wait, so setting the exit code is not
 * enough — connect a throwaway socket to generate an accept event that
 * wakes it. */
static inline void ray_test_server_stop(ray_test_server_t* s) {
    ray_poll_exit(s->poll, 0);
    ray_sock_t k = ray_sock_connect("127.0.0.1", s->port, 200);
    if (k != RAY_INVALID_SOCK) ray_sock_close(k);
    ray_thread_join(s->tid);
    ray_poll_destroy(s->poll);
    ray_sys_free(s->vm);
    memset(s, 0, sizeof(*s));
}

#define RAY_TEST_SERVER_START(s) \
    TEST_ASSERT_EQ_I(ray_test_server_start(&(s)), 0)

#define RAY_TEST_SERVER_START_OPTS(s, secret, restricted) \
    TEST_ASSERT_EQ_I(ray_test_server_start_opts(&(s), (secret), (restricted)), 0)

/* ---- A server in a process of its own --------------------------------------
 * A runtime has one evaluating thread, so a test whose client evaluates too
 * (hooks, updates) takes its server from here (#2352, #2357). */
#if !defined(RAY_OS_WINDOWS)
/* A ./rayforce server on a port the kernel gives it, through test/serve.sh
 * (as the .rfl tests start theirs, #1140): `dir` (a "/tmp/..." path, moved under
 * this process's root) receives its port and pid, and its watchdog stops it
 * if this process ends first.  The port, or 0 when it did not come up.
 * `opts` are serve.sh's own (--listen), `args` the server's. */
static inline uint16_t serve_server_args(const char* opts, const char* dir, const char* args) {
    char cmd[1024], path[512];
    snprintf(cmd, sizeof cmd, "rm -rf %s; test/serve.sh %s %s %s", dir, opts, dir, args);
    if (system(ray_test_tmp(cmd)) != 0) return 0;
    snprintf(path, sizeof path, "%s/port", dir);
    FILE* f = fopen(ray_test_tmp(path), "r");
    unsigned port = 0;
    if (f) { if (fscanf(f, "%u", &port) != 1) port = 0; fclose(f); }
    return (uint16_t)port;
}

static inline uint16_t serve_server(const char* dir) { return serve_server_args("", dir, ""); }

/* Stop the server serve_server started in `dir`, by its pid, and wait. */
static inline void serve_stop(const char* dir) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "test/serve.sh --stop %s; rm -rf %s", dir, dir);
    if (system(ray_test_tmp(cmd)) != 0) { /* gone either way: --stop failing leaves it to the watchdog */ }
}

/* Connect, retrying only while nothing listens on the port yet (REFUSED, 5 s
 * at most).  Any other failure is returned as it is: a timeout means the TCP
 * connect succeeded and the server has that connection, so another attempt
 * would leave one behind for it to open and close (#3533).  The handshake
 * waits as long as send_str does, for a server busy evaluating. */
static inline int64_t connect_retry(uint16_t port) {
    int64_t h = RAY_IPC_ERR_REFUSED;
    for (int i = 0; i < 100 && h == RAY_IPC_ERR_REFUSED; i++) {
        h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 20000);
        if (h == RAY_IPC_ERR_REFUSED) ray_test_sleep_ms(50);
    }
    return h;
}

static inline ray_t* send_str(int64_t h, const char* q) {
    ray_t* msg = ray_str(q, strlen(q));
    ray_t* r = ray_ipc_send_timeout(h, msg, 20000);
    ray_release(msg);
    return r;
}
static inline void drop(ray_t* r) {
    if (!r) return;
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
}
static inline int64_t send_i64(int64_t h, const char* q) {
    ray_t* r = send_str(h, q);
    int64_t v = r && r->type == -RAY_I64 ? r->i64 : r && r->type == -RAY_BOOL ? r->b8 : INT64_MIN;
    if (v == INT64_MIN) fprintf(stderr, "%s: %s\n", q, r && RAY_IS_ERR(r) ? ray_err_code(r) : "no integer");
    drop(r);
    return v;
}
static inline int64_t eval_i64(const char* q) {
    ray_t* r = ray_eval_str(q);
    int64_t v = r && r->type == -RAY_I64 ? r->i64 : INT64_MIN;
    drop(r);
    return v;
}
/* Ask the server for q until it answers at least want, 10 s at most. */
static inline int64_t send_until(int64_t h, const char* q, int64_t want) {
    int64_t v = INT64_MIN;
    for (int i = 0; i < 1000 && (v = send_i64(h, q)) < want; i++) ray_test_sleep_ms(10);
    return v;
}
/* Serve this side's poll until q is at least want, 10 s at most. */
static inline int64_t pump_until(const char* q, int64_t want) {
    int64_t v = INT64_MIN;
    for (int i = 0; i < 1000 && (v = eval_i64(q)) < want; i++)
        ray_poll_run_for((ray_poll_t*)ray_runtime_get_poll(), 10);
    return v;
}

static inline test_result_t with_server(const char* dir, test_result_t (*fn)(uint16_t)) {
    uint16_t port = serve_server(dir);
    if (!port) { serve_stop(dir); FAIL("the server did not come up"); }
    test_result_t r = fn(port);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    serve_stop(dir);
    return r;
}
#endif

#endif /* RAY_TEST_IPC_HARNESS_H */
