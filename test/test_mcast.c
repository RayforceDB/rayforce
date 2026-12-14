/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#define _GNU_SOURCE

#include "test.h"
#include "ipc_harness.h"
#include <rayforce.h>
#include "core/ipc.h"
#include "core/poll.h"
#include "core/shm.h"
#include "core/runtime.h"
#include "core/sock.h"
#include "lang/env.h"
#include "table/dict.h"
#include "mem/sys.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef RAY_OS_WINDOWS
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <unistd.h>
#else
  #include <winsock2.h>
  #include <ws2tcpip.h>
#endif

extern ray_runtime_t* __RUNTIME;

typedef struct {
    ray_poll_t* poll;
    ray_vm_t*   vm;
} poll_thread_ctx_t;

static poll_thread_ctx_t g_server_ctx;

static void mcast_setup(void) {
    ray_ipc_cancel_state_reset_for_test();
    ray_runtime_create(0, NULL);
    ray_poll_t* p = ray_poll_create();
    if (p) ray_runtime_set_poll(p);
}

static void mcast_teardown(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    if (p) {
        ray_runtime_set_poll(NULL);
        ray_poll_destroy(p);
    }
    ray_runtime_destroy(__RUNTIME);
    /* The client (this thread) and the server thread both saved and
     * restored the process-wide cancel state; leave none behind (#1265). */
    ray_ipc_cancel_state_reset_for_test();
}

static void sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void pump_client(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll) return;
    for (int i = 0; i < 20; i++) {
        ray_poll_run_for(poll, 10);
        sleep_ms(1);
    }
}

static bool pump_until_env_i64_at_least(const char* name, size_t len,
                                        int64_t want, int rounds) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll) return false;
    int64_t sym = ray_sym_intern(name, len);
    for (int i = 0; i < rounds; i++) {
        ray_t* v = ray_env_get(sym);
        if (v && v->type == -RAY_I64 && v->i64 >= want)
            return true;
        ray_poll_run_for(poll, 10);
        sleep_ms(1);
    }
    return false;
}

static uint16_t get_listen_port(ray_sock_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr*)&addr, &len) < 0) return 0;
    return ntohs(addr.sin_port);
}

static ray_vm_t* make_server_vm(void) {
    ray_vm_t* vm = (ray_vm_t*)ray_sys_alloc(sizeof(ray_vm_t));
    if (!vm) return NULL;
    ray_vm_init(vm, 77);
    return vm;
}

static void poll_server_thread_fn(void* arg) {
    poll_thread_ctx_t* ctx = (poll_thread_ctx_t*)arg;
    __VM = ctx->vm;
    ray_poll_run(ctx->poll);
}

static void poll_stop(ray_poll_t* poll, uint16_t port) {
    ray_poll_exit(poll, 0);
    ray_sock_t k = ray_sock_connect("127.0.0.1", port, 200);
    if (k != RAY_INVALID_SOCK) ray_sock_close(k);
}

static int64_t dict_i64(ray_t* d, const char* key) {
    ray_t* k = ray_sym(ray_sym_intern(key, strlen(key)));
    if (!k || RAY_IS_ERR(k)) return -1;
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    if (!v) return -1;
    int64_t out = (v->type == -RAY_I64) ? v->i64 : -1;
    ray_release(v);
    return out;
}

/* Most of these tests drive the socket itself — a shrunk SO_SNDBUF to
 * force queueing, an invalidated fd to make a send fail — so their
 * connections stay on TCP: on one host they would otherwise move to
 * shared-memory rings, which no socket option touches.  The tests that
 * only publish and subscribe run a second time with the default policy,
 * their connections on the rings (on_rings below). */
static bool g_on_rings;

static test_result_t start_server(ray_poll_t** poll_out, uint16_t* port_out,
                                  ray_vm_t** vm_out, ray_thread_t* tid_out) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);
    int64_t listener_id = ray_ipc_listen(poll, 0);
    TEST_ASSERT((listener_id) >= (0), "listener_id >= 0");
    ray_selector_t* listener_sel = ray_poll_get(poll, listener_id);
    TEST_ASSERT_NOT_NULL(listener_sel);
    uint16_t port = get_listen_port((ray_sock_t)listener_sel->fd);
    TEST_ASSERT((port) > (0), "port > 0");

    ray_vm_t* vm = make_server_vm();
    TEST_ASSERT_NOT_NULL(vm);
    g_server_ctx.poll = poll;
    g_server_ctx.vm = vm;
    ray_thread_create(tid_out, poll_server_thread_fn, &g_server_ctx);
    sleep_ms(20);

    *poll_out = poll;
    *port_out = port;
    *vm_out = vm;
    PASS();
}

static void stop_server(ray_poll_t* poll, uint16_t port, ray_vm_t* vm, ray_thread_t tid) {
    poll_stop(poll, port);
    ray_thread_join(tid);
    ray_poll_destroy(poll);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    ray_sys_free(vm);
}

#if !defined(RAY_OS_WINDOWS)
/* A subscriber's updates come on its connection ahead of the next reply
 * there, so a round trip on it is all the waiting these tests need. */
static int64_t mc_policy(void) {
    ray_ipc_xport_policy_set(g_on_rings ? RAY_IPC_XPORT_AUTO : RAY_IPC_XPORT_TCP);
    return eval_i64("(do (set _n 0) (set _seq 0) (set _topic \"\") (set _v 0)"
                    " (set upd (fn [t s v] (set _n (+ _n 1)) (set _seq s) (set _topic t) (set _v v))) 1)");
}
static test_result_t mc_stats_are(int64_t h, int64_t topics, int64_t subs, int64_t published, int64_t delivered) {
    ray_t* st = send_str(h, "(.mc.stats)");
    TEST_ASSERT_TRUE(st && !RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "topics"), topics);
    TEST_ASSERT_EQ_I(dict_i64(st, "subscriptions"), subs);
    TEST_ASSERT_EQ_I(dict_i64(st, "published"), published);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), delivered);
    ray_release(st);
    PASS();
}
#define MC_STATS(...) do { test_result_t sr = mc_stats_are(__VA_ARGS__); if (sr.status != TEST_PASS) return sr; } while (0)

/* One subscriber: each publication once, with its number, topic and payload
 * (an integer, a symbol, a list that is not evaluated). */
static test_result_t single_client_pub_on(uint16_t port) {
    TEST_ASSERT_EQ_I(mc_policy(), 1);
    int64_t h = connect_retry(port);
    TEST_ASSERT_TRUE(h >= 0);
#if defined(__linux__)
    ray_ipc_tx_info_t info;
    TEST_ASSERT_EQ_I(ray_ipc_tx_info(h, &info), RAY_OK);
    TEST_ASSERT_EQ_I(info.transport, g_on_rings ? RAY_XPORT_SHM : RAY_XPORT_TCP);
#endif
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.sub \"ticks\" null)"), 1);
    static const char* const pubs[3] = { "(.mc.pub \"ticks\" 42)", "(.mc.pub \"ticks\" 'IBM)",
                                         "(.mc.pub \"ticks\" (list (first ['+]) 20 22))" };
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQ_I(send_i64(h, pubs[i]), i + 1);
        TEST_ASSERT_EQ_I(send_i64(h, "0"), 0);
        TEST_ASSERT_EQ_I(eval_i64("_n"), i + 1);
        TEST_ASSERT_EQ_I(eval_i64("_seq"), i + 1);
        ray_t* t = ray_env_get(ray_sym_intern("_topic", 6));
        ray_t* v = ray_env_get(ray_sym_intern("_v", 2));
        TEST_ASSERT_TRUE(t && v);
        TEST_ASSERT_EQ_I(t->type, -RAY_STR);
        TEST_ASSERT_STR_EQ(ray_str_ptr(t), "ticks");
        TEST_ASSERT_EQ_I(v->type, i == 0 ? -RAY_I64 : i == 1 ? -RAY_SYM : RAY_LIST);
        if (i == 0) TEST_ASSERT_EQ_I(v->i64, 42);
        if (i == 1) TEST_ASSERT_STR_EQ(ray_str_ptr(ray_sym_str(v->i64)), "IBM");
        if (i == 2) TEST_ASSERT_EQ_I(ray_len(v), 3);
    }
    ray_ipc_close(h);
    PASS();
}

/* Two subscribers: one that unsubscribed gets nothing, and one that closed
 * is no longer counted. */
static test_result_t two_clients_on(uint16_t port) {
    TEST_ASSERT_EQ_I(mc_policy(), 1);
    int64_t h1 = connect_retry(port), h2 = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0);
    TEST_ASSERT_EQ_I(send_i64(h1, "(.mc.sub \"ticks\" null)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h2, "(.mc.sub \"ticks\" null)"), 1);
    MC_STATS(h1, 1, 2, 0, 0);
    TEST_ASSERT_EQ_I(send_i64(h2, "(do (.mc.unsub \"ticks\") 1)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h1, "(.mc.pub \"ticks\" 5)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h1, "0"), 0);
    TEST_ASSERT_EQ_I(send_i64(h2, "0"), 0);
    TEST_ASSERT_EQ_I(eval_i64("_n"), 1);
    TEST_ASSERT_EQ_I(eval_i64("_v"), 5);

    TEST_ASSERT_EQ_I(send_i64(h2, "(.mc.sub \"ticks\" null)"), 2);
    MC_STATS(h1, 1, 2, 1, 1);
    ray_ipc_close(h2);
    TEST_ASSERT_EQ_I(send_until(h1, "(- 2 (at (.mc.stats) 'subscriptions))", 1), 1);
    ray_ipc_close(h1);
    PASS();
}

/* Subscribing twice is one subscription and one delivery. */
static test_result_t duplicate_sub_on(uint16_t port) {
    TEST_ASSERT_EQ_I(mc_policy(), 1);
    int64_t h = connect_retry(port);
    TEST_ASSERT_TRUE(h >= 0);
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.sub \"dup\" null)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.sub \"dup\" null)"), 1);
    MC_STATS(h, 1, 1, 0, 0);
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.pub \"dup\" 1)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h, "0"), 0);
    TEST_ASSERT_EQ_I(eval_i64("_n"), 1);
    ray_ipc_close(h);
    PASS();
}

/* Two topics, each named by a symbol on one side and a string on the other. */
static test_result_t multi_topic_on(uint16_t port) {
    TEST_ASSERT_EQ_I(mc_policy(), 1);
    int64_t h = connect_retry(port);
    TEST_ASSERT_TRUE(h >= 0);
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.sub 'alpha null)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h, "(.mc.sub \"beta\" null)"), 1);
    static const char* const pubs[2] = { "(.mc.pub \"alpha\" 11)", "(.mc.pub 'beta 13)" };
    static const char* const names[2] = { "alpha", "beta" };
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQ_I(send_i64(h, pubs[i]), 1);
        TEST_ASSERT_EQ_I(send_i64(h, "0"), 0);
        TEST_ASSERT_EQ_I(eval_i64("_n"), i + 1);
        TEST_ASSERT_EQ_I(eval_i64("_v"), 11 + 2 * i);
        ray_t* t = ray_env_get(ray_sym_intern("_topic", 6));
        TEST_ASSERT_TRUE(t && t->type == -RAY_STR);
        TEST_ASSERT_STR_EQ(ray_str_ptr(t), names[i]);
    }
    MC_STATS(h, 2, 2, 2, 2);
    ray_ipc_close(h);
    PASS();
}
static test_result_t test_mcast_single_client_pub(void)             { return with_server("/tmp/mcast_single", single_client_pub_on); }
static test_result_t test_mcast_two_clients_unsub_close_stats(void) { return with_server("/tmp/mcast_two", two_clients_on); }
static test_result_t test_mcast_duplicate_sub_is_idempotent(void)   { return with_server("/tmp/mcast_dup", duplicate_sub_on); }
static test_result_t test_mcast_multi_topic_routing(void)           { return with_server("/tmp/mcast_topics", multi_topic_on); }
#else
static test_result_t test_mcast_single_client_pub(void)             { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_mcast_two_clients_unsub_close_stats(void) { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_mcast_duplicate_sub_is_idempotent(void)   { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_mcast_multi_topic_routing(void)           { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

static test_result_t test_mcast_no_subscribers_and_api_errors(void) {
    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "client connected");

    ray_t* msg = ray_str("(.mc.pub \"orphan\" 99)", strlen("(.mc.pub \"orphan\" 99)"));
    ray_t* pub = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pub));
    TEST_ASSERT_EQ_I(pub->i64, 0);
    ray_release(pub);

    msg = ray_str("(.mc.stats)", strlen("(.mc.stats)"));
    ray_t* st = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(st);
    TEST_ASSERT_FALSE(RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "topics"), 0);
    TEST_ASSERT_EQ_I(dict_i64(st, "subscriptions"), 0);
    TEST_ASSERT_EQ_I(dict_i64(st, "published"), 0);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 0);
    TEST_ASSERT_EQ_I(dict_i64(st, "dropped"), 0);
    ray_release(st);

    msg = ray_str("(.mc.sub \"bad-filter\" 1)", strlen("(.mc.sub \"bad-filter\" 1)"));
    ray_t* err = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_STR_EQ(ray_err_code(err), "nyi");
    ray_error_free(err);

    msg = ray_str("(.mc.pub [1 2] 1)", strlen("(.mc.pub [1 2] 1)"));
    err = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_STR_EQ(ray_err_code(err), "type");
    ray_error_free(err);

    ray_ipc_close(h);
    stop_server(poll, port, vm, tid);
    PASS();
}

static test_result_t test_mcast_bare_subscribe_shorthand(void) {
    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    int64_t h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h) >= (0), "client connected");

    ray_t* msg = ray_str("(.mc.sub \"bare\")", strlen("(.mc.sub \"bare\")"));
    ray_t* sub = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(sub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sub));
    TEST_ASSERT_EQ_I(sub->i64, 1);
    ray_release(sub);

    msg = ray_str("(.mc.sub)", strlen("(.mc.sub)"));
    ray_t* err = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_STR_EQ(ray_err_code(err), "domain");
    ray_error_free(err);

    ray_ipc_close(h);
    stop_server(poll, port, vm, tid);
    PASS();
}

static test_result_t test_mcast_restricted_sub_but_not_pub(void) {
    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;
    strcpy(poll->auth_secret, "secret");
    ray_poll_set_restricted(poll, true);

    int64_t h = ray_ipc_connect("127.0.0.1", port, "u", "secret", 0);
    TEST_ASSERT((h) >= (0), "restricted client connected");

    ray_t* msg = ray_str("(.mc.sub \"ticks\" null)", strlen("(.mc.sub \"ticks\" null)"));
    ray_t* sub = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(sub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sub));
    ray_release(sub);

    msg = ray_str("(.mc.pub \"ticks\" 1)", strlen("(.mc.pub \"ticks\" 1)"));
    ray_t* pub = ray_ipc_send(h, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_TRUE(RAY_IS_ERR(pub));
    TEST_ASSERT_STR_EQ(ray_err_code(pub), "access");
    ray_error_free(pub);

    ray_ipc_close(h);
    stop_server(poll, port, vm, tid);
    PASS();
}

static test_result_t test_mcast_requires_ipc_context_for_sub(void) {
    ray_t* sub = ray_eval_str("(.mc.sub \"ticks\" null)");
    TEST_ASSERT_NOT_NULL(sub);
    TEST_ASSERT_TRUE(RAY_IS_ERR(sub));
    TEST_ASSERT_STR_EQ(ray_err_code(sub), "domain");
    ray_error_free(sub);
    PASS();
}

static test_result_t test_mcast_large_payload_queues_until_writable(void) {
    ray_t* r = ray_eval_str(
        "(set _mc_count 0)"
        "(set _mc_last_len 0)"
        "(set _mc_open_count 0)"
        "(set _mc_sub_handle -1)"
        "(set upd (fn [topic seq payload] "
        "  (do "
        "    (set _mc_count (+ _mc_count 1))"
        "    (set _mc_last_len (count payload)))))"
        "(set .ipc.on.open (fn [h] "
        "  (do "
        "    (set _mc_open_count (+ _mc_open_count 1))"
        "    (if (== _mc_open_count 1) (set _mc_sub_handle h) 0))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);

    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    int64_t h1 = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    int64_t h2 = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h1) >= (0), "h1 connected");
    TEST_ASSERT((h2) >= (0), "h2 connected");

    ray_t* msg = ray_str("(.mc.sub \"big\" null)", strlen("(.mc.sub \"big\" null)"));
    ray_t* sub = ray_ipc_send(h1, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(sub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sub));
    ray_release(sub);

    ray_t* server_h = ray_env_get(ray_sym_intern("_mc_sub_handle", 14));
    TEST_ASSERT_NOT_NULL(server_h);
    TEST_ASSERT_EQ_I(server_h->type, -RAY_I64);
    ray_selector_t* server_sel = ray_poll_get(poll, server_h->i64);
    TEST_ASSERT_NOT_NULL(server_sel);
    int sndbuf = 4096;
    setsockopt((ray_sock_t)server_sel->fd, SOL_SOCKET, SO_SNDBUF,
               (const char*)&sndbuf, sizeof(sndbuf));

    const char* pub_src =
        "(.mc.pub \"big\" (+ (* (til 100000) 1103515245) 12345))";
    msg = ray_str(pub_src, strlen(pub_src));
    ray_t* pub = ray_ipc_send(h2, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pub));
    TEST_ASSERT_EQ_I(pub->i64, 1);
    ray_release(pub);

    TEST_ASSERT_TRUE(pump_until_env_i64_at_least("_mc_count", 9, 1, 1000));
    ray_t* c = ray_env_get(ray_sym_intern("_mc_count", 9));
    ray_t* len = ray_env_get(ray_sym_intern("_mc_last_len", 12));
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_NOT_NULL(len);
    TEST_ASSERT_EQ_I(c->i64, 1);
    TEST_ASSERT_EQ_I(len->i64, 100000);

    msg = ray_str("(.mc.stats)", strlen("(.mc.stats)"));
    ray_t* st = ray_ipc_send(h2, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(st);
    TEST_ASSERT_FALSE(RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "topics"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "subscriptions"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "published"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "dropped"), 0);
    ray_release(st);

    msg = ray_str("(+ 0 0)", strlen("(+ 0 0)"));
    ray_t* ping = ray_ipc_send(h1, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(ping);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ping));
    TEST_ASSERT_EQ_I(ping->i64, 0);
    ray_release(ping);

    ray_ipc_close(h1);
    ray_ipc_close(h2);
    stop_server(poll, port, vm, tid);
    PASS();
}

/* One publication, N subscribers: the wire bytes are built once and shared
 * (#487).  A 4 KiB SO_SNDBUF on every server-side subscriber socket forces
 * the large frame to queue on all of them; the stats `framed` counter must
 * read 1 for the publication, every subscriber must still receive the whole
 * payload, and a subscriber that closes while its copy is only partly
 * written must not disturb the others or leak the shared bytes (ASan
 * would report a leak or a use-after-free at teardown). */
static test_result_t test_mcast_shared_frame_across_subscribers(void) {
    ray_t* r = ray_eval_str(
        "(set _mc_count 0)"
        "(set _mc_len_sum 0)"
        "(set _mc_handles [])"
        "(set upd (fn [topic seq payload] "
        "  (do "
        "    (set _mc_count (+ _mc_count 1))"
        "    (set _mc_len_sum (+ _mc_len_sum (count payload))))))"
        "(set .ipc.on.open (fn [h] (set _mc_handles (concat _mc_handles h))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);

    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    int64_t hs[3];
    for (int i = 0; i < 3; i++) {
        hs[i] = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
        TEST_ASSERT((hs[i]) >= (0), "subscriber connected");
        ray_t* msg = ray_str("(.mc.sub \"big\" null)", strlen("(.mc.sub \"big\" null)"));
        ray_t* sub = ray_ipc_send(hs[i], msg);
        ray_release(msg);
        TEST_ASSERT_NOT_NULL(sub);
        TEST_ASSERT_FALSE(RAY_IS_ERR(sub));
        ray_release(sub);
    }
    int64_t hp = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((hp) >= (0), "publisher connected");

    ray_t* server_hs = ray_env_get(ray_sym_intern("_mc_handles", 11));
    TEST_ASSERT_NOT_NULL(server_hs);
    TEST_ASSERT((ray_len(server_hs)) >= (3), "three server-side subscriber handles");
    for (int i = 0; i < 3; i++) {
        int64_t sh = ((int64_t*)ray_data(server_hs))[i];
        ray_selector_t* ssel = ray_poll_get(poll, sh);
        TEST_ASSERT_NOT_NULL(ssel);
        int sndbuf = 4096;
        setsockopt((ray_sock_t)ssel->fd, SOL_SOCKET, SO_SNDBUF, (const char*)&sndbuf, sizeof(sndbuf));
    }

    const char* pub_src = "(.mc.pub \"big\" (+ (* (til 100000) 1103515245) 12345))";
    ray_t* msg = ray_str(pub_src, strlen(pub_src));
    ray_t* pub = ray_ipc_send(hp, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pub));
    TEST_ASSERT_EQ_I(pub->i64, 1);
    ray_release(pub);

    /* One subscriber goes away while its copy is at best partly written. */
    ray_ipc_close(hs[2]);

    TEST_ASSERT_TRUE(pump_until_env_i64_at_least("_mc_count", 9, 2, 2000));
    ray_t* c = ray_env_get(ray_sym_intern("_mc_count", 9));
    ray_t* lsum = ray_env_get(ray_sym_intern("_mc_len_sum", 11));
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_NOT_NULL(lsum);
    TEST_ASSERT_EQ_I(c->i64, 2);
    TEST_ASSERT_EQ_I(lsum->i64, 200000);

    msg = ray_str("(.mc.stats)", strlen("(.mc.stats)"));
    ray_t* st = ray_ipc_send(hp, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(st);
    TEST_ASSERT_FALSE(RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "published"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 3);
    TEST_ASSERT_EQ_I(dict_i64(st, "framed"), 1);   /* built once, not per subscriber */
    ray_release(st);

    /* A second publication to the two survivors: still one frame each time. */
    msg = ray_str("(.mc.pub \"big\" (til 50000))", strlen("(.mc.pub \"big\" (til 50000))"));
    pub = ray_ipc_send(hp, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pub));
    ray_release(pub);
    TEST_ASSERT_TRUE(pump_until_env_i64_at_least("_mc_count", 9, 4, 2000));

    msg = ray_str("(.mc.stats)", strlen("(.mc.stats)"));
    st = ray_ipc_send(hp, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(st);
    TEST_ASSERT_FALSE(RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "framed"), 2);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 5);
    ray_release(st);

    ray_ipc_close(hs[0]);
    ray_ipc_close(hs[1]);
    ray_ipc_close(hp);
    stop_server(poll, port, vm, tid);
    PASS();
}

/* Configurable transmit backlog (#486): a subscriber whose queue would
 * exceed the process default is dropped and closed at admission, while a
 * subscriber with a per-connection override large enough to hold the
 * frame keeps receiving.  The active limits and the high-water mark are
 * readable from .mc.stats and per handle from (.ipc.handle h). */
#if !defined(RAY_OS_WINDOWS)
/* A subscriber past its backlog limit is disconnected, and both sides' close
 * hooks say so; one with a higher limit of its own gets the message.  The
 * message is larger than the socket buffers, and nobody reads meanwhile. */
static test_result_t txlimit_overflow_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    TEST_ASSERT_EQ_I(eval_i64("(do (set _n 0) (set _out 0) (set upd (fn [t s v] (set _n (+ _n (count v)))))"
                              " (set .ipc.on.close (fn [h] (set _out (+ _out 1)))) 1)"), 1);
    int64_t h1 = connect_retry(port), h2 = connect_retry(port), hp = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0 && hp >= 0);
    TEST_ASSERT_EQ_I(send_i64(hp, "(do (set _in 0) (set .ipc.on.close (fn [h] (set _in (+ _in 1)))) 1)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h1, "(.mc.sub \"cap\" null)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h2, "(.mc.sub \"cap\" null)"), 1);

    /* process default 64 KiB; h2 alone may hold 64 MiB */
    ray_t* lim = send_str(hp, "(.ipc.txlimit 65536 0)");
    TEST_ASSERT_TRUE(lim && !RAY_IS_ERR(lim));
    TEST_ASSERT_EQ_I(dict_i64(lim, "bytes"), 65536);
    TEST_ASSERT_EQ_I(dict_i64(lim, "frames"), 0);
    ray_release(lim);
    lim = send_str(h2, "(do (set _h2 (.ipc.handle)) (.ipc.txlimit _h2 67108864 0))");
    TEST_ASSERT_TRUE(lim && !RAY_IS_ERR(lim));
    TEST_ASSERT_EQ_I(dict_i64(lim, "bytes"), 67108864);
    ray_release(lim);

    TEST_ASSERT_EQ_I(send_i64(hp, "(.mc.pub \"cap\" (til 5000000))"), 1);
    TEST_ASSERT_EQ_I(send_i64(hp, "_in"), 1);
    TEST_ASSERT_EQ_I(pump_until("_n", 5000000), 5000000);   /* h2's alone */
    TEST_ASSERT_EQ_I(pump_until("_out", 1), 1);             /* h1 hears of it (#503) */

    ray_t* st = send_str(hp, "(.mc.stats)");
    TEST_ASSERT_TRUE(st && !RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "subscriptions"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "dropped"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "tx_limit_bytes"), 65536);
    TEST_ASSERT_EQ_I(dict_i64(st, "tx_limit_frames"), 0);
    TEST_ASSERT((dict_i64(st, "tx_hwm_bytes")) > (65536), "the override let a larger backlog form");
    TEST_ASSERT((dict_i64(st, "tx_hwm_bytes")) <= (67108864), "never past the override");
    ray_release(st);

    ray_t* info = send_str(hp, "(.ipc.handle _h2)");
    TEST_ASSERT_TRUE(info && !RAY_IS_ERR(info));
    TEST_ASSERT_EQ_I(dict_i64(info, "handle"), send_i64(hp, "_h2"));
    TEST_ASSERT_EQ_I(dict_i64(info, "limit_bytes"), 67108864);
    TEST_ASSERT_EQ_I(dict_i64(info, "limit_frames"), 0);
    TEST_ASSERT((dict_i64(info, "hwm_bytes")) > (65536), "per-handle high-water mark");
    TEST_ASSERT((dict_i64(info, "queued_bytes")) >= (0), "queue drained or draining");
    ray_release(info);
    TEST_ASSERT_EQ_I(eval_i64("_n"), 5000000);
    TEST_ASSERT_EQ_I(eval_i64("_out"), 1);
    ray_ipc_close(h2);
    ray_ipc_close(hp);
    PASS();
}
static test_result_t test_mcast_txlimit_overflow_disconnects(void) { return with_server("/tmp/mcast_txlimit", txlimit_overflow_on); }
#else
static test_result_t test_mcast_txlimit_overflow_disconnects(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

/* .ipc.on.close fires for outbound connections too (#503), once per
 * established connection on any teardown: the peer's orderly close, a
 * peer reset, and a local .ipc.close.  .ipc.on.open stays inbound-only,
 * and (.ipc.handle h) reports `inbound` so one handler can tell the two
 * apart.  The hook lambda is shared by the server thread (inbound
 * closes) and the client poll (outbound closes), so it records the
 * direction it saw rather than bare handle ids, which the two polls
 * number independently. */
/* An explicit `compress` from .ipc.open must survive onto the connection
 * and be used by the send paths.  Regression: conn_write_msg re-derived
 * the threshold from the peer address per frame, so a loopback link
 * silently ignored the override and never compressed. */
static test_result_t test_ipc_connect_compress_override(void) {
    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    /* Auto: a loopback peer never compresses. */
    int64_t h_auto = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h_auto) >= (0), "auto connected");
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h_auto), RAY_IPC_COMPRESS_NEVER);

    /* Explicit threshold wins over the locality default... */
    int64_t h_on = ray_ipc_connect_opts("127.0.0.1", port, NULL, NULL, 0, 2000,
                                        RAY_IPC_KEEPALIVE_AUTO);
    TEST_ASSERT((h_on) >= (0), "override connected");
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h_on), 2000);

    /* ...in both directions: NEVER stays NEVER on a link that would
     * otherwise have compressed. */
    int64_t h_off = ray_ipc_connect_opts("127.0.0.1", port, NULL, NULL, 0,
                                         RAY_IPC_COMPRESS_NEVER,
                                         RAY_IPC_KEEPALIVE_AUTO);
    TEST_ASSERT((h_off) >= (0), "never connected");
    TEST_ASSERT_EQ_U(ray_ipc_handle_threshold(h_off), RAY_IPC_COMPRESS_NEVER);

    pump_client();
    ray_ipc_close(h_auto);
    ray_ipc_close(h_on);
    ray_ipc_close(h_off);
    pump_client();
    stop_server(poll, port, vm, tid);
    PASS();
}

#if !defined(RAY_OS_WINDOWS)
/* A send that fails while a publication goes round: the subscriber is closed
 * after the round, and its close hook may then grow the topic table (the
 * eight topics fill it).  In the middle of the publishing request the server
 * has the client reset the first subscriber, so it has not seen the hang-up. */
static test_result_t failed_send_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);   /* a reset is the socket's */
    TEST_ASSERT_EQ_I(eval_i64("(do (set _n 0) (set _sum 0)"
                              " (set upd (fn [t s v] (set _n (+ _n 1)) (set _sum (+ _sum v)))) 1)"), 1);
    int64_t h1 = connect_retry(port), h2 = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0);
    TEST_ASSERT_EQ_I(send_i64(h2, "(do (set _in 0) (set .ipc.on.close (fn [h]"
                                  " (.mc.sub \"hook-grow\" null) (.mc.unsub \"hook-grow\") (set _in (+ _in 1)))) 1)"), 1);
    char src[160];
    for (int i = 0; i < 7; i++) {
        snprintf(src, sizeof src, "(.mc.sub \"fill%d\" null)", i);
        TEST_ASSERT_EQ_I(send_i64(h2, src), 1);
    }
    TEST_ASSERT_EQ_I(send_i64(h1, "(.mc.sub \"target\" null)"), 1);
    TEST_ASSERT_EQ_I(send_i64(h2, "(.mc.sub \"target\" null)"), 1);

    struct linger reset = { 1, 0 };
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h1);
    TEST_ASSERT_NOT_NULL(sel);
    TEST_ASSERT_EQ_I(setsockopt((int)sel->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof reset), 0);
    snprintf(src, sizeof src, "(do (.ipc.send (.ipc.handle) \"(do (.ipc.close %lld) 1)\") (set _pub (.mc.pub \"target\" 7)) (set _at _in) _pub)", (long long)h1);
    TEST_ASSERT_EQ_I(send_i64(h2, src), 1);
    TEST_ASSERT_EQ_I(send_i64(h2, "_at"), 1);   /* nothing unread: closed before .mc.pub is back */
    TEST_ASSERT_EQ_I(send_i64(h2, "_in"), 1);
    TEST_ASSERT_EQ_I(pump_until("_n", 1), 1);
    TEST_ASSERT_EQ_I(eval_i64("_sum"), 7);

    ray_t* st = send_str(h2, "(.mc.stats)");
    TEST_ASSERT_TRUE(st && !RAY_IS_ERR(st));
    TEST_ASSERT_EQ_I(dict_i64(st, "topics"), 8);
    TEST_ASSERT_EQ_I(dict_i64(st, "subscriptions"), 8);
    TEST_ASSERT_EQ_I(dict_i64(st, "published"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "delivered"), 1);
    TEST_ASSERT_EQ_I(dict_i64(st, "dropped"), 1);
    ray_release(st);
    ray_ipc_close(h2);
    PASS();
}
/* A subscriber writes a message and closes, and the server publishes to it
 * before it has read that: it runs, then the connection ends.  (One message:
 * of several, its system may still hold some back, and drops them.) */
static test_result_t drop_unread_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    for (int post = 0; post < 2; post++) {   /* a post finds it gone first */
        int64_t hc = connect_retry(port), a = connect_retry(port);
        TEST_ASSERT_TRUE(hc >= 0 && a >= 0);
        TEST_ASSERT_EQ_I(send_i64(a, "(do (set A (.ipc.handle)) (.mc.sub \"t\" null))"), 1);
        char src[400];
        snprintf(src, sizeof src, "(do (set LEAVE (fn [x] (.ipc.post %lld \"(set Q (+ Q 1))\") (.ipc.close %lld) 1)) 1)",
                 (long long)a, (long long)a);
        TEST_ASSERT_EQ_I(eval_i64(src), 1);
        snprintf(src, sizeof src, "(do (set Q 0) (set C -1) (set D (at (.mc.stats) 'dropped)) (set .ipc.on.close (fn [h] (set C Q)))"
                 " (.ipc.send (.ipc.handle) \"(LEAVE 0)\")%s"
                 " (map (fn [i] (.mc.pub \"t\" i) (.time.sleep 1)) (til 50)) (- (at (.mc.stats) 'dropped) D))",
                 post ? " (map (fn [i] (try (.ipc.post A \"0\") (fn [e] 0)) (.time.sleep 1)) (til 50))" : "");
        TEST_ASSERT_EQ_I(send_i64(hc, src), 1);
        TEST_ASSERT_EQ_I(send_until(hc, "C", 0), 1);
        TEST_ASSERT_EQ_I(send_i64(hc, "(count (.ipc.handles))"), 1);
        TEST_ASSERT_EQ_I(send_i64(hc, "(do (set .ipc.on.close (fn [h] 0)) 1)"), 1);
        ray_ipc_close(hc);
    }
    PASS();
}
static test_result_t test_mcast_drop_unread(void) { return with_server("/tmp/mcast_drop_unread", drop_unread_on); }
static test_result_t test_mcast_failed_send_defers_close(void) { return with_server("/tmp/mcast_failed_send", failed_send_on); }
#else
static test_result_t test_mcast_drop_unread(void)              { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_mcast_failed_send_defers_close(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

/* Regression: a sync request from a subscriber whose multicast frame is still
 * queued must not corrupt the stream.  test_mcast_large_payload_queues drains
 * the queue before pinging; here the ping races the still-pending frame.  Before
 * the tx-drain fix, send_response spliced the RESP into the half-sent `upd`
 * frame, so h1's reply came back garbled (or never framed) and the payload was
 * truncated.  With the fix the server drains the queued frame first, then
 * replies on a frame boundary. */
static test_result_t test_mcast_sync_reply_after_queued_frame(void) {
    ray_t* r = ray_eval_str(
        "(set _mc_count 0)"
        "(set _mc_last_len 0)"
        "(set _mc_open_count 0)"
        "(set _mc_sub_handle -1)"
        "(set upd (fn [topic seq payload] "
        "  (do "
        "    (set _mc_count (+ _mc_count 1))"
        "    (set _mc_last_len (count payload)))))"
        "(set .ipc.on.open (fn [h] "
        "  (do "
        "    (set _mc_open_count (+ _mc_open_count 1))"
        "    (if (== _mc_open_count 1) (set _mc_sub_handle h) 0))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    if (r != RAY_NULL_OBJ) ray_release(r);

    ray_poll_t* poll;
    ray_vm_t* vm;
    uint16_t port;
    ray_thread_t tid;
    test_result_t sr = start_server(&poll, &port, &vm, &tid);
    if (sr.status != TEST_PASS) return sr;

    int64_t h1 = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    int64_t h2 = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 0);
    TEST_ASSERT((h1) >= (0), "h1 connected");
    TEST_ASSERT((h2) >= (0), "h2 connected");

    ray_t* msg = ray_str("(.mc.sub \"big\" null)", strlen("(.mc.sub \"big\" null)"));
    ray_t* sub = ray_ipc_send(h1, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(sub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sub));
    ray_release(sub);

    /* Shrink the server->h1 send buffer so a big frame parks on sel->tx.buf
     * instead of leaving in a single write. */
    ray_t* server_h = ray_env_get(ray_sym_intern("_mc_sub_handle", 14));
    TEST_ASSERT_NOT_NULL(server_h);
    TEST_ASSERT_EQ_I(server_h->type, -RAY_I64);
    ray_selector_t* server_sel = ray_poll_get(poll, server_h->i64);
    TEST_ASSERT_NOT_NULL(server_sel);
    int sndbuf = 4096;
    setsockopt((ray_sock_t)server_sel->fd, SOL_SOCKET, SO_SNDBUF,
               (const char*)&sndbuf, sizeof(sndbuf));

    const char* pub_src =
        "(.mc.pub \"big\" (+ (* (til 100000) 1103515245) 12345))";
    msg = ray_str(pub_src, strlen(pub_src));
    ray_t* pub = ray_ipc_send(h2, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(pub);
    TEST_ASSERT_FALSE(RAY_IS_ERR(pub));
    TEST_ASSERT_EQ_I(pub->i64, 1);
    ray_release(pub);

    /* Do NOT drain h1 first: the ~800 KB frame is still queued on the server's
     * tx.buf for h1.  Issue a sync ping from h1 now — as h1 reads for its RESP
     * it consumes the queued frame (firing `upd`), and with the fix the RESP
     * only follows once that frame is fully flushed. */
    msg = ray_str("(+ 21 21)", strlen("(+ 21 21)"));
    ray_t* ping = ray_ipc_send(h1, msg);
    ray_release(msg);
    TEST_ASSERT_NOT_NULL(ping);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ping));
    TEST_ASSERT_EQ_I(ping->type, -RAY_I64);
    TEST_ASSERT_EQ_I(ping->i64, 42);   /* clean reply, not bytes from the frame */
    ray_release(ping);

    /* The queued `upd` was delivered whole, not truncated by the interleave. */
    ray_t* cnt = ray_env_get(ray_sym_intern("_mc_count", 9));
    ray_t* len = ray_env_get(ray_sym_intern("_mc_last_len", 12));
    TEST_ASSERT_NOT_NULL(cnt);
    TEST_ASSERT_NOT_NULL(len);
    TEST_ASSERT_EQ_I(cnt->i64, 1);
    TEST_ASSERT_EQ_I(len->i64, 100000);

    ray_ipc_close(h1);
    ray_ipc_close(h2);
    stop_server(poll, port, vm, tid);
    PASS();
}

#if !defined(RAY_OS_WINDOWS)
/* Integer `key` of the dict `src` answers over `h`; -1 when it answers none. */
static int64_t send_dict_i64(int64_t h, const char* src, const char* key) {
    ray_t* d = send_str(h, src);
    int64_t v = d && !RAY_IS_ERR(d) ? dict_i64(d, key) : -1;
    drop(d);
    return v;
}

static int64_t handle_i64(int64_t hp, int64_t sh, const char* key) {
    char src[64];
    snprintf(src, sizeof(src), "(.ipc.handle %lld)", (long long)sh);
    return send_dict_i64(hp, src, key);
}

/* The most a socket's send buffer holds here: the server sets none of its
 * own, so a new one starts at tcp_wmem's default and grows to its ceiling at
 * most, whichever is larger.  Where /proc does not say (macOS), 4 MiB. */
static int64_t sndbuf_max(void) {
    long long lo, def = 0, max = 0;
    FILE* f = fopen("/proc/sys/net/ipv4/tcp_wmem", "r");
    if (f) {
        if (fscanf(f, "%lld %lld %lld", &lo, &def, &max) != 3) def = max = 0;
        fclose(f);
    }
    long long m = def > max ? def : max;
    return m > 0 ? m : 4LL << 20;
}

/* The elements (8 bytes each) of a payload no socket here takes whole: a
 * megabyte past the send buffer, while a subscriber fixes its receive buffer
 * at 256 KiB (which the system clamps to net.core.rmem_max and doubles, 512
 * KiB at most), so each frame of a backlog leaves in several writes.  Past 16
 * MiB the frames grow no further, and may then go whole. */
static int64_t backlog_frame_elems(void) {
    int64_t m = sndbuf_max();
    if (m > (16LL << 20)) m = 16LL << 20;
    return (m + (1LL << 20)) / 8;
}

/* The subscriber's side: `upd` counts the frames and checks that each
 * payload's first element follows the last one's; the close hook names the
 * connection that ended. */
static const char* g_backlog_hooks =
    "(do (set _mc_count 0) (set _mc_bad 0) (set _mc_next 0) (set _mc_closed -1)"
    " (set upd (fn [topic seq payload]"
    "   (if (== (first payload) _mc_next) 0 (set _mc_bad (+ _mc_bad 1)))"
    "   (set _mc_next (+ (first payload) 1)) (set _mc_count (+ _mc_count 1))))"
    " (set .ipc.on.close (fn [h] (set _mc_closed h))) 1)";

/* Subscribe `h` to `topic` with its receive buffer fixed at `rcv` bytes, so
 * that it does not grow while the subscriber does not read.  The server's
 * handle for the connection, or less than 0. */
static int64_t backlog_sub(int64_t h, const char* topic, int rcv) {
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)ray_runtime_get_poll(), h);
    if (!sel || setsockopt((int)sel->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv) != 0) return -1;
    char src[96];
    snprintf(src, sizeof src, "(do (.mc.sub \"%s\" null) (.ipc.handle))", topic);
    return send_i64(h, src);
}

/* Have the server publish on `topic` while `cond` holds, `cap` times at most,
 * in one request (so nothing leaves its queues meanwhile), evaluating `after`
 * after each: payloads of `len` elements counting up from its _base, which
 * moves past them, so the subscriber's `upd` sees each first element follow
 * the last.  The number published. */
static int64_t pub_while(int64_t hp, const char* topic, const char* cond, const char* after,
                         int64_t cap, int64_t len) {
    char src[640];
    snprintf(src, sizeof src,
             "(do (set _k 0) (while (and (< _k %lld) %s)"
             " (.mc.pub \"%s\" (+ (+ _base _k) (til %lld))) %s (set _k (+ _k 1)))"
             " (set _base (+ _base _k)) _k)",
             (long long)cap, cond, topic, (long long)len, after);
    return send_i64(hp, src);
}

/* ... until `want` frames wait for server handle `sh`. */
static int64_t pub_until_queued(int64_t hp, const char* topic, int64_t sh, int want, int64_t len) {
    char cond[128];
    snprintf(cond, sizeof cond, "(< (at (.ipc.handle %lld) 'queued_frames) %d)", (long long)sh, want);
    return pub_while(hp, topic, cond, "", 64, len);
}

/* ... until a subscriber is dropped.  While server handle `sh` (if not
 * negative) is still there, _q holds the bytes queued for it after each
 * publication and _p those before. */
static int64_t pub_until_dropped(int64_t hp, const char* topic, int64_t sh, int64_t cap, int64_t len) {
    if (send_i64(hp, "(do (set _d (at (.mc.stats) 'dropped)) (set _p 0) (set _q 0) 1)") != 1) return -1;
    char after[160] = "";
    if (sh >= 0)
        snprintf(after, sizeof after, "(if (== _d (at (.mc.stats) 'dropped))"
                 " (do (set _p _q) (set _q (at (.ipc.handle %lld) 'queued_bytes))) 0)", (long long)sh);
    return pub_while(hp, topic, "(== _d (at (.mc.stats) 'dropped))", after, cap, len);
}

/* A subscriber's transmit queue keeps its byte and frame totals as frames
 * join it, leave it whole (a blocking drain before a reply) or piece by piece
 * (write readiness: no frame fits the socket buffers, so each leaves in
 * several writes), so the totals (.ipc.handle h) reports and the frame limit
 * acts on stay exact across fill-and-drain rounds, and frames leave in the
 * order published.  The subscriber reads nothing while the server publishes. */
static test_result_t backlog_totals_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);   /* the socket buffers are what fills */
    TEST_ASSERT_EQ_I(eval_i64(g_backlog_hooks), 1);
    int64_t len = backlog_frame_elems();
    int64_t h1 = connect_retry(port), hp = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && hp >= 0);
    int64_t s1 = backlog_sub(h1, "ord", 262144);
    TEST_ASSERT(s1 >= 0, "subscribed");
    TEST_ASSERT_EQ_I(send_i64(hp, "(do (set _base 0) 1)"), 1);

    /* Round 1: three frames wait, the first part-written; a request from the
     * subscriber drains them whole before the reply goes out. */
    int64_t n1 = pub_until_queued(hp, "ord", s1, 3, len);
    TEST_ASSERT(n1 >= 3 && n1 < 64, "a backlog formed");
    int64_t qb = handle_i64(hp, s1, "queued_bytes");
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_frames"), 3);
    TEST_ASSERT(qb > 2 * len * 8 && qb <= 3 * (len * 8 + 200), "queued bytes match the queued frames");
    TEST_ASSERT(handle_i64(hp, s1, "hwm_bytes") >= qb, "high-water mark covers the backlog");
    TEST_ASSERT_EQ_I(send_i64(h1, "(+ 21 21)"), 42);
    TEST_ASSERT_EQ_I(pump_until("_mc_count", n1), n1);
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_frames"), 0);
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_bytes"), 0);

    /* Round 2: the backlog leaves through write readiness, a frame in several
     * writes, while the subscriber reads. */
    int64_t n2 = pub_until_queued(hp, "ord", s1, 3, len);
    TEST_ASSERT(n2 >= 3 && n2 < 64, "a second backlog formed");
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_frames"), 3);
    TEST_ASSERT_EQ_I(pump_until("_mc_count", n1 + n2), n1 + n2);
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_frames"), 0);
    TEST_ASSERT_EQ_I(handle_i64(hp, s1, "queued_bytes"), 0);
    TEST_ASSERT_EQ_I(eval_i64("_mc_bad"), 0);

    /* Round 3: at most 4 frames may wait.  The publication that would be the
     * fifth drops the subscriber; the 4 queued frames are discarded with the
     * connection, so exactly 4 more frames were admitted than the subscriber
     * received. */
    char src[96];
    snprintf(src, sizeof src, "(.ipc.txlimit %lld 1073741824 4)", (long long)s1);
    TEST_ASSERT_EQ_I(send_dict_i64(hp, src, "frames"), 4);
    int64_t n3 = pub_until_dropped(hp, "ord", -1, 64, len);
    TEST_ASSERT(n3 > 4 && n3 < 64, "the frame limit dropped the subscriber");
    snprintf(src, sizeof src, "(if (== _mc_closed %lld) 1 0)", (long long)h1);
    TEST_ASSERT_EQ_I(pump_until(src, 1), 1);
    TEST_ASSERT_EQ_I(send_dict_i64(hp, "(.mc.stats)", "dropped"), 1);
    TEST_ASSERT_EQ_I(send_dict_i64(hp, "(.mc.stats)", "delivered") - eval_i64("_mc_count"), 4);
    TEST_ASSERT_EQ_I(eval_i64("_mc_bad"), 0);
    ray_ipc_close(hp);
    PASS();
}

/* The byte limit acts on the queue's running total: a subscriber limited to
 * 64 KiB is dropped by the frame that would take its backlog past it, and the
 * backlog it reached lies within one frame below the limit.  A second
 * subscriber that hangs up with frames queued is torn down with them: its
 * handle goes, and the server's heap gives back what its queue held. */
static test_result_t backlog_bytes_on(uint16_t port) {
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    TEST_ASSERT_EQ_I(eval_i64(g_backlog_hooks), 1);
    int64_t len = backlog_frame_elems();
    int64_t h1 = connect_retry(port), h2 = connect_retry(port), hp = connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0 && h2 >= 0 && hp >= 0);
    int64_t s1 = backlog_sub(h1, "lim", 262144), s2 = backlog_sub(h2, "gone", 262144);
    TEST_ASSERT_TRUE(s1 >= 0 && s2 >= 0);
    TEST_ASSERT_EQ_I(send_i64(hp, "(do (set _base 0) 1)"), 1);

    /* The second subscriber hangs up with two frames queued; the server tears
     * the connection down when it notices, and its heap (blocks and direct
     * mappings) gives back the frames, which held 4 times the slack allowed. */
    TEST_ASSERT(send_i64(hp, "(set _live (+ (at (.sys.mem) 'bytes-allocated) (at (.sys.mem) 'direct-bytes)))") > 0,
                "the server's heap");
    int64_t ng = pub_until_queued(hp, "gone", s2, 2, len);
    TEST_ASSERT(ng >= 2 && ng < 64, "a backlog formed");
    TEST_ASSERT_EQ_I(handle_i64(hp, s2, "queued_frames"), 2);
    ray_ipc_close(h2);
    char src[256];
    snprintf(src, sizeof src, "(if (and (== (count (.ipc.handles)) 2) (< (- (+ (at (.sys.mem) 'bytes-allocated)"
             " (at (.sys.mem) 'direct-bytes)) _live) %lld)) 1 0)", (long long)(len * 4));
    TEST_ASSERT_EQ_I(send_until(hp, src, 1), 1);

    snprintf(src, sizeof src, "(.ipc.txlimit %lld 65536 0)", (long long)s1);
    TEST_ASSERT_EQ_I(send_dict_i64(hp, src, "bytes"), 65536);
    TEST_ASSERT_EQ_I(send_i64(hp, "(do (set _base 0) (set _d0 (at (.mc.stats) 'delivered)) 1)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(do (set _mc_next 0) (set _mc_count 0) 1)"), 1);
    /* Frames of 8000-8200 bytes, until one would take the backlog past the
     * limit once the socket buffers (the send buffer whole, small frames
     * being cheap) are full. */
    int64_t cap = (sndbuf_max() + (1LL << 20)) / 8000 + 64;
    int64_t nl = pub_until_dropped(hp, "lim", s1, cap, 1000);
    TEST_ASSERT(nl > 0 && nl < cap, "the byte limit dropped the subscriber");
    int64_t delivered = send_i64(hp, "(- (at (.mc.stats) 'delivered) _d0)");
    /* The backlog the refused frame found, and the last whole frame admitted
     * (of its size): the refused one would have taken it past the limit, and
     * nothing before it did. */
    int64_t q = send_i64(hp, "_q"), fr = send_i64(hp, "(- _q _p)");
    TEST_ASSERT(fr > 8000 && fr < 8200, "a frame's bytes");
    TEST_ASSERT(q > 65536 - fr && q <= 65536, "the limit refused the frame that would pass it, and only that");
    snprintf(src, sizeof src, "(if (== _mc_closed %lld) 1 0)", (long long)h1);
    TEST_ASSERT_EQ_I(pump_until(src, 1), 1);
    TEST_ASSERT_EQ_I(send_dict_i64(hp, "(.mc.stats)", "dropped"), 1);
    /* What was admitted and never arrived was what the backlog held: whole
     * frames behind a head part-written or whole. */
    TEST_ASSERT_EQ_I(delivered - eval_i64("_mc_count"), (q + fr - 1) / fr);
    TEST_ASSERT_EQ_I(eval_i64("_mc_bad"), 0);
    ray_ipc_close(hp);
    PASS();
}
static test_result_t test_mcast_backlog_totals_and_order(void) { return with_server("/tmp/mcast_backlog", backlog_totals_on); }
static test_result_t test_mcast_backlog_bytes_limit(void)      { return with_server("/tmp/mcast_backlog_bytes", backlog_bytes_on); }
#else
static test_result_t test_mcast_backlog_totals_and_order(void) { SKIP("test/serve.sh needs a POSIX shell"); }
static test_result_t test_mcast_backlog_bytes_limit(void)      { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

static test_result_t on_rings(test_result_t (*t)(void)) {
#if defined(__linux__)
    if (!*ray_shm_host_identity()) SKIP("this host names no boot identity: no shared memory");
#else
    SKIP("shared-memory rings are Linux-only");
#endif
    g_on_rings = true;
    test_result_t r = t();
    g_on_rings = false;
    return r;
}
static test_result_t test_mcast_single_client_pub_rings(void) {
    return on_rings(test_mcast_single_client_pub);
}
static test_result_t test_mcast_two_clients_rings(void) {
    return on_rings(test_mcast_two_clients_unsub_close_stats);
}
static test_result_t test_mcast_multi_topic_routing_rings(void) {
    return on_rings(test_mcast_multi_topic_routing);
}

const test_entry_t mcast_entries[] = {
    { "mcast/single_client_pub",          test_mcast_single_client_pub,          mcast_setup, mcast_teardown },
    { "mcast/two_clients_unsub_close",    test_mcast_two_clients_unsub_close_stats, mcast_setup, mcast_teardown },
    { "mcast/duplicate_sub_idempotent",   test_mcast_duplicate_sub_is_idempotent, mcast_setup, mcast_teardown },
    { "mcast/multi_topic_routing",        test_mcast_multi_topic_routing,        mcast_setup, mcast_teardown },
    { "mcast/single_client_pub_rings",    test_mcast_single_client_pub_rings,    mcast_setup, mcast_teardown },
    { "mcast/two_clients_rings",          test_mcast_two_clients_rings,          mcast_setup, mcast_teardown },
    { "mcast/multi_topic_routing_rings",  test_mcast_multi_topic_routing_rings,  mcast_setup, mcast_teardown },
    { "mcast/no_subscribers_api_errors",  test_mcast_no_subscribers_and_api_errors, mcast_setup, mcast_teardown },
    { "mcast/bare_sub_shorthand",         test_mcast_bare_subscribe_shorthand, mcast_setup, mcast_teardown },
    { "mcast/restricted_sub_not_pub",     test_mcast_restricted_sub_but_not_pub, mcast_setup, mcast_teardown },
    { "mcast/sub_requires_ipc_context",   test_mcast_requires_ipc_context_for_sub, mcast_setup, mcast_teardown },
    { "mcast/large_payload_queues",       test_mcast_large_payload_queues_until_writable, mcast_setup, mcast_teardown },
    { "mcast/sync_reply_after_queued",    test_mcast_sync_reply_after_queued_frame, mcast_setup, mcast_teardown },
    { "mcast/drop_unread",               test_mcast_drop_unread,                mcast_setup, mcast_teardown },
    { "mcast/failed_send_defers_close",   test_mcast_failed_send_defers_close,   mcast_setup, mcast_teardown },
    { "mcast/shared_frame_across_subs",   test_mcast_shared_frame_across_subscribers, mcast_setup, mcast_teardown },
    { "mcast/txlimit_overflow_disconnects", test_mcast_txlimit_overflow_disconnects, mcast_setup, mcast_teardown },
    { "mcast/backlog_totals_and_order",   test_mcast_backlog_totals_and_order,   mcast_setup, mcast_teardown },
    { "mcast/backlog_bytes_limit",        test_mcast_backlog_bytes_limit,        mcast_setup, mcast_teardown },
    { "ipc/connect_compress_override",    test_ipc_connect_compress_override,    mcast_setup, mcast_teardown },
    { NULL, NULL, NULL, NULL },
};
