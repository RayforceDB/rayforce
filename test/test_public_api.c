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

#define _DEFAULT_SOURCE   /* mkdtemp */

#include "test.h"
#include <rayforce.h>
#include "lang/eval.h"
#include "ops/ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Most introspection helpers need a live heap/runtime so vectors and
 * atoms can be constructed via the public API. Match the test_link.c
 * pattern: bring up a runtime in setup, tear it down afterwards. */
extern ray_runtime_t* __RUNTIME;

static void public_api_setup(void)    { ray_runtime_create(0, NULL); }
static void public_api_teardown(void) { ray_runtime_destroy(__RUNTIME); }

static test_result_t test_public_ser_owned(void) {
    ray_t* (*serialize)(ray_t*) = ray_ser;
    int64_t data[] = { 7, -4, 22 };
    ray_t* inputs[] = { NULL, ray_i64(42), ray_vec_from_raw(RAY_I64, data, 3),
                        ray_error("type", "original message") };
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        ray_t* input = inputs[i];
        ray_t* a = serialize(input);
        ray_t* b = serialize(input);
        TEST_ASSERT_TRUE(a && a->type == RAY_U8 && a->len > 0);
        TEST_ASSERT_TRUE(b && b->type == RAY_U8);
        if (RAY_IS_ERR(input)) ray_error_free(input);
        else ray_release(input);
        TEST_ASSERT_EQ_I(a->len, b->len);
        TEST_ASSERT_MEM_EQ(a->len, ray_data(a), ray_data(b));
        ray_release(a);
        ray_release(b);
    }
    PASS();
}

static test_result_t test_public_ser_failure(void) {
    ray_t* input = ray_i64(1);
    for (int i = 0; i < 513; i++) {
        ray_t* outer = ray_list_append(ray_list_new(1), input);
        ray_release(input);
        input = outer;
    }
    ray_t* err = ray_ser(input);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_EQ_I(input->rc, 1);
    ray_release(input);
    ray_error_free(ray_error("type", "later error"));
    ray_error_clear();
    ray_t* bytes = ray_ser(NULL);
    TEST_ASSERT_TRUE(bytes && bytes->type == RAY_U8);
    ray_release(bytes);
    TEST_ASSERT_STR_EQ(ray_err_code(err), "limit");
    TEST_ASSERT_NOT_NULL(ray_err_msg(err));
    TEST_ASSERT_STR_EQ(ray_err_msg(err), "serialize: value nested deeper than 512 levels");
    ray_error_free(err);
    PASS();
}

/* A shared graph settles on the first read, even when execution fails. */
static test_result_t test_public_ser_lazy(void) {
    for (int fail = 0; fail <= 1; fail++) {
        ray_t* x = ray_eval_str(fail ? "['a 'b 'a]" : "[1 2 1]");
        ray_t* distinct = ray_distinct_fn(x);
        ray_t* lazy = ray_sum_fn(distinct);
        ray_release(distinct);
        ray_release(x);
        TEST_ASSERT_TRUE(ray_is_lazy(lazy));
        ray_t* a = ray_ser(lazy);
        TEST_ASSERT_EQ_I(lazy->rc, 1);
        TEST_ASSERT_EQ_PTR(RAY_LAZY_GRAPH(lazy), fail ? RAY_LAZY_G_FAILED : RAY_LAZY_G_SETTLED);
        ray_op_t* cached = RAY_LAZY_OP(lazy);
        ray_t* b = ray_ser(lazy);
        TEST_ASSERT_EQ_I(lazy->rc, 1);
        TEST_ASSERT_EQ_PTR(RAY_LAZY_OP(lazy), cached);
        ray_release(lazy);
        if (fail) {
            TEST_ASSERT_TRUE(RAY_IS_ERR(a) && RAY_IS_ERR(b) && a != b);
            TEST_ASSERT_STR_EQ(ray_err_code(a), "type");
            ray_error_free(a);
            TEST_ASSERT_STR_EQ(ray_err_code(b), "type");
            ray_error_free(b);
        } else {
            ray_t* sum = ray_i64(3);
            ray_t* expected = ray_ser(sum);
            ray_release(sum);
            TEST_ASSERT_TRUE(a && b && a->type == RAY_U8 && b->type == RAY_U8);
            TEST_ASSERT_EQ_I(a->len, expected->len);
            TEST_ASSERT_EQ_I(b->len, expected->len);
            TEST_ASSERT_MEM_EQ(a->len, ray_data(a), ray_data(expected));
            TEST_ASSERT_MEM_EQ(b->len, ray_data(b), ray_data(expected));
            ray_release(expected);
            ray_release(a);
            ray_release(b);
        }
    }
    PASS();
}

static test_result_t test_public_ipc_client_symbols(void) {
    int64_t   (*connect_fn)(const char*, uint16_t, const char*, const char*, int) = ray_ipc_connect;
    void      (*close_fn)(int64_t) = ray_ipc_close;
    ray_t*    (*send_fn)(int64_t, ray_t*) = ray_ipc_send;
    ray_err_t (*async_fn)(int64_t, ray_t*) = ray_ipc_send_async;
    ray_t*    (*verbose_fn)(int64_t, ray_t*) = ray_ipc_send_verbose;

    TEST_ASSERT_NOT_NULL((void*)connect_fn);
    TEST_ASSERT_NOT_NULL((void*)close_fn);
    TEST_ASSERT_NOT_NULL((void*)send_fn);
    TEST_ASSERT_NOT_NULL((void*)async_fn);
    TEST_ASSERT_NOT_NULL((void*)verbose_fn);
    PASS();
}

/* The connect options are reachable through rayforce.h alone (#2602):
 * this file does not include core/ipc.h.  Their values are part of the
 * API, so each keeps its number. */
static test_result_t test_public_ipc_connect_options(void) {
    int64_t (*with_fn)(const char*, uint16_t, const char*, const char*,
                       const ray_ipc_open_opts_t*) = ray_ipc_connect_with;
    int  (*pget_fn)(void) = ray_ipc_xport_policy_get;
    bool (*pset_fn)(int)  = ray_ipc_xport_policy_set;
    TEST_ASSERT_NOT_NULL((void*)with_fn);
    TEST_ASSERT_NOT_NULL((void*)pget_fn);
    TEST_ASSERT_NOT_NULL((void*)pset_fn);

    TEST_ASSERT_EQ_U(RAY_IPC_COMPRESS_NEVER, SIZE_MAX);
    TEST_ASSERT_EQ_U(RAY_IPC_COMPRESS_AUTO, SIZE_MAX - 1);
    TEST_ASSERT_EQ_I(RAY_IPC_KEEPALIVE_DEFAULT_MS, 60000);
    TEST_ASSERT_EQ_I(RAY_IPC_KEEPALIVE_AUTO, 0);
    TEST_ASSERT_EQ_I(RAY_IPC_KEEPALIVE_OFF, -1);
    TEST_ASSERT_EQ_I(RAY_IPC_XPORT_AUTO, 0);
    TEST_ASSERT_EQ_I(RAY_IPC_XPORT_TCP, 1);
    TEST_ASSERT_EQ_I(RAY_IPC_XPORT_SHM, 2);
    TEST_ASSERT_EQ_I(RAY_IPC_XPORT_RDMA, 3);

    ray_ipc_open_opts_t o = RAY_IPC_OPEN_OPTS_DEFAULT;
    TEST_ASSERT_EQ_I(o.timeout_ms, 0);
    TEST_ASSERT_EQ_U(o.compress_threshold, RAY_IPC_COMPRESS_AUTO);
    TEST_ASSERT_EQ_I(o.keepalive_ms, RAY_IPC_KEEPALIVE_AUTO);
    TEST_ASSERT_EQ_I(o.transport, RAY_IPC_XPORT_AUTO);

    /* No poll attached (setup attaches none): NULL options go as far as
     * ray_ipc_connect does, and a bad transport is refused before that. */
    void* had = ray_runtime_get_poll();
    ray_runtime_set_poll(NULL);
    int64_t h_null = ray_ipc_connect_with("127.0.0.1", 1, NULL, NULL, NULL);
    o.transport = 4;
    int64_t h_bad = ray_ipc_connect_with("127.0.0.1", 1, NULL, NULL, &o);
    ray_runtime_set_poll(had);
    TEST_ASSERT_EQ_I(h_null, RAY_IPC_ERR_NO_POLL);
    TEST_ASSERT_EQ_I(h_bad, RAY_IPC_ERR_TRANSPORT);

    /* The process policy: a value outside RAY_IPC_XPORT_* changes nothing. */
    int before = ray_ipc_xport_policy_get();
    bool set_tcp = ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    int now = ray_ipc_xport_policy_get();
    bool set_bad = ray_ipc_xport_policy_set(9);
    int after_bad = ray_ipc_xport_policy_get();
    ray_ipc_xport_policy_set(before);
    TEST_ASSERT_TRUE(set_tcp);
    TEST_ASSERT_EQ_I(now, RAY_IPC_XPORT_TCP);
    TEST_ASSERT_FALSE(set_bad);
    TEST_ASSERT_EQ_I(after_bad, RAY_IPC_XPORT_TCP);
    PASS();
}

static test_result_t test_public_poll_symbols(void) {
    ray_poll_t* (*create_fn)(void) = ray_poll_create;
    void        (*destroy_fn)(ray_poll_t*) = ray_poll_destroy;
    void        (*restricted_fn)(ray_poll_t*, bool) = ray_poll_set_restricted;
    int64_t     (*run_fn)(ray_poll_t*) = ray_poll_run;
    int64_t     (*run_for_fn)(ray_poll_t*, int) = ray_poll_run_for;
    void        (*exit_fn)(ray_poll_t*, int64_t) = ray_poll_exit;
    void        (*set_fn)(void*) = ray_runtime_set_poll;
    void*       (*get_fn)(void) = ray_runtime_get_poll;
    /* Per-listener password and role (#2601). */
    ray_err_t   (*l_set_fn)(ray_poll_t*, int64_t, const char*, bool) = ray_poll_listener_auth_set;
    bool        (*l_req_fn)(const ray_poll_t*, int64_t) = ray_poll_listener_auth_required;
    bool        (*l_chk_fn)(const ray_poll_t*, int64_t, const uint8_t*, size_t) = ray_poll_listener_auth_check;
    bool        (*l_ro_fn)(const ray_poll_t*, int64_t) = ray_poll_listener_restricted;
    TEST_ASSERT_EQ_I(RAY_POLL_LISTENER_AUTH_API, 1);
    TEST_ASSERT_NOT_NULL((void*)l_set_fn);
    TEST_ASSERT_NOT_NULL((void*)l_req_fn);
    TEST_ASSERT_NOT_NULL((void*)l_chk_fn);
    TEST_ASSERT_NOT_NULL((void*)l_ro_fn);

    TEST_ASSERT_NOT_NULL((void*)create_fn);
    TEST_ASSERT_NOT_NULL((void*)destroy_fn);
    TEST_ASSERT_NOT_NULL((void*)restricted_fn);
    TEST_ASSERT_NOT_NULL((void*)run_fn);
    TEST_ASSERT_NOT_NULL((void*)run_for_fn);
    TEST_ASSERT_NOT_NULL((void*)exit_fn);
    TEST_ASSERT_NOT_NULL((void*)set_fn);
    TEST_ASSERT_NOT_NULL((void*)get_fn);
    PASS();
}

static test_result_t test_public_query_and_format_symbols(void) {
    ray_t* (*select_fn)(ray_t**, int64_t) = ray_select;
    ray_t* (*update_fn)(ray_t**, int64_t) = ray_update;
    ray_t* (*insert_fn)(ray_t**, int64_t) = ray_insert;
    ray_t* (*upsert_fn)(ray_t**, int64_t) = ray_upsert;
    ray_t* (*fmt_fn)(ray_t*, int) = ray_fmt;

    TEST_ASSERT_NOT_NULL((void*)select_fn);
    TEST_ASSERT_NOT_NULL((void*)update_fn);
    TEST_ASSERT_NOT_NULL((void*)insert_fn);
    TEST_ASSERT_NOT_NULL((void*)upsert_fn);
    TEST_ASSERT_NOT_NULL((void*)fmt_fn);

    ray_t* s = ray_fmt(ray_i64(42), 0);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_I(s->type, -RAY_STR);
    TEST_ASSERT_EQ_I(ray_str_len(s), 2);
    TEST_ASSERT_MEM_EQ(2, ray_str_ptr(s), "42");
    ray_release(s);
    PASS();
}

/* ─── ray_obj_type / ray_obj_attrs ──────────────────────────────────
 *
 * The FFI helpers are thin readers of v->type and v->attrs.  Atoms
 * carry the negative form of the type tag; vectors carry the positive
 * tag.  RAY_LIST is type 0, RAY_TABLE is 98, RAY_DICT is 99. */

static test_result_t test_public_obj_type_atom_i64(void) {
    ray_t* v = ray_i64(42);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQ_I(ray_obj_type(v), -RAY_I64);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_atom_f64(void) {
    ray_t* v = ray_f64(3.14);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQ_I(ray_obj_type(v), -RAY_F64);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_atom_sym(void) {
    int64_t sid = ray_sym_intern("alpha", 5);
    ray_t* v = ray_sym(sid);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQ_I(ray_obj_type(v), -RAY_SYM);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_vec_i64(void) {
    ray_t* v = ray_vec_new(RAY_I64, 4);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    TEST_ASSERT_EQ_I(ray_obj_type(v), RAY_I64);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_vec_f64(void) {
    ray_t* v = ray_vec_new(RAY_F64, 4);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    TEST_ASSERT_EQ_I(ray_obj_type(v), RAY_F64);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_vec_sym(void) {
    /* ray_sym_vec_new stores the width in the low 2 bits of attrs;
     * ray_obj_attrs should expose them verbatim. */
    ray_t* v = ray_sym_vec_new(RAY_SYM_W32, 4);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    TEST_ASSERT_EQ_I(ray_obj_type(v), RAY_SYM);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v) & 0x3, RAY_SYM_W32);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_list(void) {
    ray_t* v = ray_list_new(2);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    TEST_ASSERT_EQ_I(ray_obj_type(v), RAY_LIST);
    TEST_ASSERT_EQ_I(ray_obj_attrs(v), 0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_obj_type_table(void) {
    ray_t* tbl = ray_table_new(2);
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_obj_type(tbl), RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_obj_attrs(tbl), 0);
    ray_release(tbl);
    PASS();
}

static test_result_t test_public_obj_type_dict(void) {
    /* Two-element typed-vec keys + typed-vec vals → dict. */
    ray_t* keys = ray_vec_new(RAY_I64, 2);
    int64_t k0 = 10, k1 = 20;
    keys = ray_vec_append(keys, &k0);
    keys = ray_vec_append(keys, &k1);
    ray_t* vals = ray_vec_new(RAY_I64, 2);
    int64_t v0 = 100, v1 = 200;
    vals = ray_vec_append(vals, &v0);
    vals = ray_vec_append(vals, &v1);

    ray_t* d = ray_dict_new(keys, vals);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_FALSE(RAY_IS_ERR(d));
    TEST_ASSERT_EQ_I(ray_obj_type(d), RAY_DICT);
    TEST_ASSERT_EQ_I(ray_obj_attrs(d), 0);
    ray_release(d);
    PASS();
}

/* ─── ray_vec_get_i64 — every integer width branch ───────────────────
 *
 * Implementation (src/core/runtime.c) dispatches on vec->type:
 *   I64 / DATE / TIME / TIMESTAMP  → int64_t cast
 *   I32                            → int32_t cast
 *   I16                            → int16_t cast
 *   U8  / BOOL                     → uint8_t cast
 *
 * For each branch read at idx 0, mid, and last to exercise the indexing
 * arithmetic on top of the type-specific element size. */

static test_result_t test_public_vec_get_i64_i64(void) {
    ray_t* v = ray_vec_new(RAY_I64, 5);
    int64_t xs[] = { -1000, 1, 2, 3, 9223372036854775000LL };
    for (int i = 0; i < 5; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), xs[2]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 4), xs[4]);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_i32(void) {
    ray_t* v = ray_vec_new(RAY_I32, 4);
    int32_t xs[] = { -7, 0, 12345, 2147483600 };
    for (int i = 0; i < 4; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), (int64_t)xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), (int64_t)xs[1]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 3), (int64_t)xs[3]);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_i16(void) {
    ray_t* v = ray_vec_new(RAY_I16, 3);
    int16_t xs[] = { -32000, 0, 32000 };
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), (int64_t)xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), (int64_t)xs[1]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), (int64_t)xs[2]);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_u8(void) {
    ray_t* v = ray_vec_new(RAY_U8, 4);
    uint8_t xs[] = { 0, 1, 200, 255 };
    for (int i = 0; i < 4; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), (int64_t)xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), (int64_t)xs[2]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 3), (int64_t)xs[3]);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_bool(void) {
    ray_t* v = ray_vec_new(RAY_BOOL, 3);
    uint8_t xs[] = { 0, 1, 1 };
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), 0);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), 1);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), 1);
    ray_release(v);
    PASS();
}

/* RAY_DATE / RAY_TIME branches — element width is 4 bytes (int32) per
 * ray_type_sizes in src/core/types.c.  ray_vec_get_i64 must read them as
 * int32, not int64. */

static test_result_t test_public_vec_get_i64_date(void) {
    ray_t* v = ray_vec_new(RAY_DATE, 3);
    /* Pick three distinct int32 day values that differ in both halves so
     * a wrong-width read would catch obviously-wrong adjacent bytes. */
    int32_t xs[] = { 0, 8766, 19724 };  /* 2000.01.01, 2024.01.01, 2054.01.01 */
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), xs[1]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), xs[2]);

    ray_t* epoch = ray_date(xs[0]);
    ray_t* formatted = ray_fmt(epoch, 0);
    TEST_ASSERT_NOT_NULL(formatted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(formatted));
    TEST_ASSERT_EQ_I(ray_str_len(formatted), 10);
    TEST_ASSERT_MEM_EQ(10, ray_str_ptr(formatted), "2000.01.01");
    ray_release(formatted);
    ray_release(epoch);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_time(void) {
    ray_t* v = ray_vec_new(RAY_TIME, 3);
    int32_t xs[] = { 0, 43200000, 86399000 };  /* 00:00:00.000, 12:00:00.000, 23:59:59.000 */
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), xs[1]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), xs[2]);

    ray_t* noon = ray_time(xs[1]);
    ray_t* formatted = ray_fmt(noon, 0);
    TEST_ASSERT_NOT_NULL(formatted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(formatted));
    TEST_ASSERT_EQ_I(ray_str_len(formatted), 12);
    TEST_ASSERT_MEM_EQ(12, ray_str_ptr(formatted), "12:00:00.000");
    ray_release(formatted);
    ray_release(noon);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_i64_timestamp(void) {
    ray_t* v = ray_vec_new(RAY_TIMESTAMP, 3);
    int64_t xs[] = { 0, 1700000000000000000LL, 1800000000000000000LL };
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 0), xs[0]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 1), xs[1]);
    TEST_ASSERT_EQ_I(ray_vec_get_i64(v, 2), xs[2]);
    ray_release(v);
    PASS();
}

/* ─── ray_vec_get_f64 — F32/F64 branches ─────────────────────────────
 *
 * Implementation accepts only RAY_F64 and RAY_F32; any other type
 * returns 0.0.  Integer vectors do NOT coerce — verified by reading
 * the source.  Cover only the supported (happy) types here. */

static test_result_t test_public_vec_get_f64_f64(void) {
    ray_t* v = ray_vec_new(RAY_F64, 4);
    double xs[] = { -1.5, 0.0, 2.25, 1e10 };
    for (int i = 0; i < 4; i++) v = ray_vec_append(v, &xs[i]);
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 0), xs[0], 0.0);
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 2), xs[2], 0.0);
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 3), xs[3], 0.0);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_f64_f32(void) {
    ray_t* v = ray_vec_new(RAY_F32, 3);
    float xs[] = { -0.5f, 1.25f, 3.5f };
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &xs[i]);
    /* F32 values round-trip exactly to double when they are representable
     * in 24-bit mantissa form — these are powers-of-two-fraction sums. */
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 0), (double)xs[0], 1e-6);
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 1), (double)xs[1], 1e-6);
    TEST_ASSERT_EQ_F(ray_vec_get_f64(v, 2), (double)xs[2], 1e-6);
    ray_release(v);
    PASS();
}

/* ─── ray_vec_get_sym_id — every SYM width ───────────────────────────
 *
 * The implementation dispatches through ray_read_sym which respects the
 * width-encoded attrs.  Use ray_sym_intern to obtain real IDs, append
 * via the W64-shaped int64 elem (ray_vec_append normalizes width), then
 * verify the round-trip.  W8 sym vec only addresses ≤255 distinct IDs;
 * the first builtins claim low slots so our user-interned names land in
 * a range that still fits an 8-bit index. */

static test_result_t test_public_vec_get_sym_id_w64(void) {
    int64_t a = ray_sym_intern("pub_w64_a", 9);
    int64_t b = ray_sym_intern("pub_w64_b", 9);
    int64_t c = ray_sym_intern("pub_w64_c", 9);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 3);
    v = ray_vec_append(v, &a);
    v = ray_vec_append(v, &b);
    v = ray_vec_append(v, &c);

    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 0), a);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 1), b);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 2), c);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_sym_id_w32(void) {
    int64_t a = ray_sym_intern("pub_w32_a", 9);
    int64_t b = ray_sym_intern("pub_w32_b", 9);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W32, 2);
    v = ray_vec_append(v, &a);
    v = ray_vec_append(v, &b);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 0), a);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 1), b);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_sym_id_w16(void) {
    int64_t a = ray_sym_intern("pub_w16_a", 9);
    int64_t b = ray_sym_intern("pub_w16_b", 9);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W16, 2);
    v = ray_vec_append(v, &a);
    v = ray_vec_append(v, &b);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 0), a);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 1), b);
    ray_release(v);
    PASS();
}

static test_result_t test_public_vec_get_sym_id_w8(void) {
    /* W8 sym vectors store IDs 0-255 in a single byte.  We can't source
     * those IDs from ray_sym_intern: once the runtime is up the builtin
     * symbol set already occupies more than 256 IDs, so fresh interns land
     * above the W8 ceiling and would TRUNCATE on append (a different,
     * narrowing case).  This test targets the W8 storage round-trip, so use
     * in-range IDs directly — ray_vec_get_sym_id is a width-decoded read of
     * the stored byte (ray_read_sym), independent of whether the ID names a
     * live symbol. */
    int64_t a = 8;
    int64_t b = 200;

    ray_t* v = ray_sym_vec_new(RAY_SYM_W8, 2);
    v = ray_vec_append(v, &a);
    v = ray_vec_append(v, &b);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 0), a);
    TEST_ASSERT_EQ_I(ray_vec_get_sym_id(v, 1), b);
    ray_release(v);
    PASS();
}

/* ─── ray_runtime_create_with_sym* (happy path, eval round-trip) ─────
 *
 * These tests own their runtime lifecycle (no setup/teardown entry).
 * Pass a path that doesn't exist: per the contract, ENOENT is the
 * normal first-run case — out_sym_err stays RAY_OK and the runtime
 * comes up.  Run a trivial eval to confirm the language stack is live,
 * then destroy. */

static test_result_t test_public_runtime_create_with_sym_eval(void) {
    char tmpl[] = "/tmp/rayforce-pub-rt-XXXXXX";
    char* dir = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(dir);
    char path[256];
    snprintf(path, sizeof(path), "%s/missing.sym", dir);

    ray_runtime_t* rt = ray_runtime_create_with_sym(path);
    TEST_ASSERT_NOT_NULL(rt);

    /* Trivial eval — confirms ray_lang_init ran and the env has the
     * arithmetic builtin wired up.  Rayfall uses Lisp-style prefix
     * notation (see test_lang.c). */
    ray_t* r = ray_eval_str("(+ 1 2)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_obj_type(r), -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);

    ray_runtime_destroy(rt);
    rmdir(dir);
    PASS();
}

static test_result_t test_public_runtime_create_with_sym_err_eval(void) {
    char tmpl[] = "/tmp/rayforce-pub-rt-err-XXXXXX";
    char* dir = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(dir);
    char path[256];
    snprintf(path, sizeof(path), "%s/missing.sym", dir);

    ray_err_t err = RAY_ERR_OOM;  /* poison */
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt);
    /* ENOENT is the documented first-run case: out_sym_err must be
     * cleared to RAY_OK by runtime_create_impl. */
    TEST_ASSERT_EQ_I((int)err, (int)RAY_OK);

    ray_t* r = ray_eval_str("(* 5 6)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 30);
    ray_release(r);

    ray_runtime_destroy(rt);
    rmdir(dir);
    PASS();
}

/* ray_runtime_destroy(NULL) is documented as a no-op via the early
 * `if (!rt) return;` guard.  Pin that behaviour so a future refactor
 * can't silently break it.  No setup/teardown — we don't want a real
 * runtime alive when we hand the destroyer NULL. */
static test_result_t test_public_runtime_destroy_null_is_noop(void) {
    ray_runtime_destroy(NULL);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 * Anon watermark — an embedder sets the spill threshold the engine's
 * -m/--mem sets, through rayforce.h alone (this file does not include
 * mem/heap.h), and reads it and the peak back.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_public_anon_watermark_setget(void) {
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(INT64_C(1) << 30);
    int64_t set = ray_heap_anon_watermark();

    ray_heap_set_anon_watermark(0);                /* 0 = default */
    int64_t dflt = ray_heap_anon_watermark();
    int64_t limit = ray_sys_ram_limit();
    int64_t room = limit / 4;
    if (room < (INT64_C(3) << 30)) room = INT64_C(3) << 30;
    if (room > limit / 2) room = limit / 2;
    int64_t want = limit - room;

    /* Restored before asserting: a failed assert returns early, and the
     * watermark is process-global, outliving this runtime. */
    ray_heap_set_anon_watermark(previous == want ? 0 : previous);
    TEST_ASSERT_EQ_I(set, INT64_C(1) << 30);
    TEST_ASSERT_EQ_I(dflt, want);
    PASS();
}

static test_result_t test_public_anon_peak(void) {
    int64_t before = ray_heap_anon_peak();
    TEST_ASSERT(before > 0, "a live runtime has committed RAM");
    ray_t* v = ray_vec_new(RAY_I64, 1 << 20);
    bool ok = v && !RAY_IS_ERR(v);
    if (ok) ray_release(v);
    else if (v) ray_error_free(v);   /* the caller owns the error */
    int64_t after = ray_heap_anon_peak();
    TEST_ASSERT(ok, "an 8 MiB vector allocates");
    TEST_ASSERT(after >= before, "the peak never falls");
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 * Interrupt API — global flag (eval.c).  Happy-path set/get round-trip
 * for the public ray_*_interrupt names and their legacy ray_eval_*
 * wrappers.  The flag is thread-local sig_atomic_t storage; here we
 * only verify the set→get→clear contract.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_public_interrupt_roundtrip(void) {
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());

    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());

    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

static test_result_t test_public_interrupt_idempotent_set(void) {
    ray_clear_interrupt();
    ray_request_interrupt();
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

static test_result_t test_public_eval_interrupt_wrappers(void) {
    ray_eval_clear_interrupt();
    TEST_ASSERT_EQ_I(ray_eval_is_interrupted(), 0);
    TEST_ASSERT_FALSE(ray_interrupted());

    ray_eval_request_interrupt();
    TEST_ASSERT_TRUE(ray_eval_is_interrupted() != 0);
    TEST_ASSERT_TRUE(ray_interrupted());

    ray_eval_clear_interrupt();
    TEST_ASSERT_EQ_I(ray_eval_is_interrupted(), 0);
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

static test_result_t test_public_interrupt_cross_path(void) {
    ray_clear_interrupt();

    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_eval_is_interrupted() != 0);
    ray_clear_interrupt();

    ray_eval_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_eval_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

/* nfo API — get/set returns the same handle. */
static test_result_t test_public_eval_nfo_roundtrip(void) {
    ray_t* prev = ray_eval_get_nfo();

    ray_eval_set_nfo(NULL);
    TEST_ASSERT_NULL(ray_eval_get_nfo());

    const char* src = "(+ 1 2)";
    ray_t* nfo = ray_nfo_create("test", 4, src, 7);
    TEST_ASSERT_NOT_NULL(nfo);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nfo));

    ray_eval_set_nfo(nfo);
    TEST_ASSERT_EQ_PTR(ray_eval_get_nfo(), nfo);

    ray_eval_set_nfo(prev);
    ray_release(nfo);
    PASS();
}

/* Restricted-mode API — round-trips through the per-thread VM
 * (__VM->restricted), so a runtime must be live; without a bound VM the
 * setter is a no-op and the getter reports false. */
static test_result_t test_public_eval_restricted_setget(void) {
    ray_eval_set_restricted(false);
    TEST_ASSERT_FALSE(ray_eval_get_restricted());

    ray_eval_set_restricted(true);
    TEST_ASSERT_TRUE(ray_eval_get_restricted());

    ray_eval_set_restricted(false);
    TEST_ASSERT_FALSE(ray_eval_get_restricted());
    PASS();
}

static test_result_t test_public_eval_restricted_allows_arith(void) {
    ray_eval_set_restricted(true);
    ray_t* r = ray_eval_str("(+ 1 2)");
    ray_eval_set_restricted(false);

    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    PASS();
}

/* Error-trace API — ray_eval_str clears the trace at entry. */
static test_result_t test_public_get_error_trace_populated(void) {
    ray_t* def = ray_eval_str("(set boom (fn [x] (+ x 1)))");
    TEST_ASSERT_NOT_NULL(def);
    TEST_ASSERT_FALSE(RAY_IS_ERR(def));
    ray_release(def);

    ray_t* err = ray_eval_str("(boom \"not-a-number\")");
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));

    ray_t* trace = ray_get_error_trace();
    TEST_ASSERT_NOT_NULL(trace);
    TEST_ASSERT_EQ_I(trace->type, RAY_LIST);
    TEST_ASSERT_TRUE(ray_len(trace) > 0);

    ray_t* frame0 = ((ray_t**)ray_data(trace))[0];
    TEST_ASSERT_NOT_NULL(frame0);
    TEST_ASSERT_EQ_I(frame0->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(frame0), 4);

    ray_error_free(err);
    PASS();
}

static test_result_t test_public_get_error_trace_cleared_on_eval(void) {
    ray_t* def = ray_eval_str("(set boom2 (fn [x] (+ x 1)))");
    TEST_ASSERT_NOT_NULL(def);
    ray_release(def);

    ray_t* err = ray_eval_str("(boom2 \"x\")");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_NOT_NULL(ray_get_error_trace());
    ray_error_free(err);

    ray_t* ok = ray_eval_str("(+ 10 20)");
    TEST_ASSERT_NOT_NULL(ok);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ok));
    TEST_ASSERT_NULL(ray_get_error_trace());
    ray_release(ok);
    PASS();
}

/* (raise x) stays O(1): it records x for `try` and formats nothing.  An
 * uncaught x is rendered only on demand, bounded, for an error printer;
 * `try` consumes it and every top-level ray_eval_str clears it. */
extern const char* ray_error_msg(void);
extern bool ray_raise_render(char* buf, size_t cap);
static test_result_t test_public_raise_render(void) {
    char buf[64];

    ray_t* err = ray_eval_str("(raise \"order 7 rejected\")");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_STR_EQ(ray_err_code(err), "domain");
    TEST_ASSERT_NULL(ray_error_msg());            /* nothing formatted at raise */
    TEST_ASSERT_TRUE(ray_raise_render(buf, sizeof buf));
    TEST_ASSERT_STR_EQ(buf, "order 7 rejected");
    ray_error_free(err);

    err = ray_eval_str("((fn [] (raise [1 2 3])))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_TRUE(ray_raise_render(buf, sizeof buf));
    TEST_ASSERT_STR_EQ(buf, "[1 2 3]");
    ray_error_free(err);

    /* A table is summarised, not drawn. */
    err = ray_eval_str("(raise (table [a] (list [1 2])))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_TRUE(ray_raise_render(buf, sizeof buf));
    TEST_ASSERT_STR_EQ(buf, "<table 2x1>");
    ray_error_free(err);

    /* Large values render bounded, marked "..". */
    err = ray_eval_str("(raise (til 1000000))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_TRUE(ray_raise_render(buf, 16));
    TEST_ASSERT_EQ_I((int)strlen(buf), 15);
    TEST_ASSERT_STR_EQ(buf + 13, "..");
    ray_error_free(err);

    /* A string longer than the buffer is cut, not over-read. */
    err = ray_eval_str("(raise \"abcdefghijklmnopqrstuvwxyz\")");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_TRUE(ray_raise_render(buf, 8));
    TEST_ASSERT_STR_EQ(buf, "abcde..");
    ray_error_free(err);

    /* The next top-level evaluation clears a pending value. */
    ray_t* r = ray_eval_str("(+ 1 2)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_FALSE(ray_raise_render(buf, sizeof buf));

    /* try consumes the value and still hands the handler the raw value. */
    r = ray_eval_str("(try (raise 41) (fn [e] (+ e 1)))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 42);
    ray_release(r);
    TEST_ASSERT_FALSE(ray_raise_render(buf, sizeof buf));
    PASS();
}

static test_result_t test_public_null_writes(void) {
    int64_t values[] = {10, 20};
    int64_t missing = NULL_I64;
    for (int slice = 0; slice <= 1; ++slice) {
        ray_t* numbers = ray_vec_from_raw(RAY_I64, values, 2);
        ray_t* strings = ray_vec_new(RAY_STR, 2);
        strings = ray_str_vec_append_take(strings, "a", 1);
        strings = ray_str_vec_append_take(strings, "b", 1);
        TEST_ASSERT_FALSE(RAY_IS_ERR(numbers));
        TEST_ASSERT_FALSE(RAY_IS_ERR(strings));

        ray_t* v = numbers;
        ray_t* s = strings;
        if (slice) {
            v = ray_vec_slice(numbers, 1, 1);
            s = ray_vec_slice(strings, 1, 1);
        } else {
            ray_retain(v);
            ray_retain(s);
        }
        int64_t i = slice ? 0 : 1;
        ray_t* next = ray_vec_set(v, i + 1, &missing);
        TEST_ASSERT_TRUE(RAY_IS_ERR(next));
        TEST_ASSERT_STR_EQ(ray_err_code(next), "range");
        ray_error_free(next);
        TEST_ASSERT_EQ_I(*(int64_t*)ray_vec_get(v, i), 20);

        next = ray_vec_set(v, i, &missing);
        TEST_ASSERT_FALSE(RAY_IS_ERR(next));
        v = next;
        TEST_ASSERT_TRUE(ray_vec_is_null(v, i));
        TEST_ASSERT_EQ_I(*(int64_t*)ray_vec_get(numbers, 1), 20);

        next = ray_vec_set(s, i, &missing);
        TEST_ASSERT_TRUE(RAY_IS_ERR(next));
        TEST_ASSERT_STR_EQ(ray_err_code(next), "type");
        ray_error_free(next);
        next = ray_str_vec_set(s, i + 1, "", 0);
        TEST_ASSERT_TRUE(RAY_IS_ERR(next));
        TEST_ASSERT_STR_EQ(ray_err_code(next), "range");
        ray_error_free(next);
        size_t len;
        const char* str = ray_str_vec_get(s, i, &len);
        TEST_ASSERT_TRUE(len == 1 && str[0] == 'b');

        next = ray_str_vec_set(s, i, "", 0);
        TEST_ASSERT_FALSE(RAY_IS_ERR(next));
        s = next;
        TEST_ASSERT_TRUE(ray_vec_is_null(s, i));
        str = ray_str_vec_get(strings, 1, &len);
        TEST_ASSERT_TRUE(len == 1 && str[0] == 'b');
        ray_release(s);
        ray_release(v);
        ray_release(strings);
        ray_release(numbers);
    }

    int8_t types[] = {RAY_BOOL, RAY_U8};
    for (int i = 0; i < 2; ++i) {
        uint8_t one = 1, zero = 0;
        ray_t* v = ray_vec_from_raw(types[i], &one, 1);
        TEST_ASSERT_EQ_I(ray_vec_set_null_checked(v, 0, true), RAY_ERR_TYPE);
        ray_t* next = ray_vec_set(v, 0, &zero);
        TEST_ASSERT_FALSE(RAY_IS_ERR(next));
        v = next;
        TEST_ASSERT_EQ_I(*(uint8_t*)ray_vec_get(v, 0), 0);
        TEST_ASSERT_FALSE(ray_vec_is_null(v, 0));
        ray_release(v);
    }
    PASS();
}

static test_result_t test_public_nullability_matrix(void) {
    ray_t* ordinary[] = {
        ray_sym(0),
        ray_str("", 0),
        ray_bool(false),
        ray_u8(0),
        ray_f32(0.0f),
    };
    ray_t* requested_null[] = {
        ray_typed_null(-RAY_SYM),
        ray_typed_null(-RAY_STR),
        ray_typed_null(-RAY_BOOL),
        ray_typed_null(-RAY_U8),
        ray_typed_null(-RAY_F32),
    };
    const bool ordinary_is_null[]  = { true, true, false, false, false };
    const bool requested_is_null[] = { true, true, true, true, true };

    for (size_t i = 0; i < sizeof(ordinary) / sizeof(ordinary[0]); i++) {
        TEST_ASSERT_NOT_NULL(ordinary[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ordinary[i]));
        TEST_ASSERT_EQ_I(RAY_ATOM_IS_NULL(ordinary[i]), ordinary_is_null[i]);
        TEST_ASSERT_NOT_NULL(requested_null[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(requested_null[i]));
        TEST_ASSERT_EQ_I(RAY_ATOM_IS_NULL(requested_null[i]), requested_is_null[i]);
        ray_release(ordinary[i]);
        ray_release(requested_null[i]);
    }
    PASS();
}

/* A kept handle is told from a later connection on the same number through
 * rayforce.h alone (#2628): ray_ipc_handle_serial and ray_ipc_close_serial.
 * The server is a ./rayforce of its own, started by test/serve.sh as the IPC
 * tests start theirs; everything on this side is a public call. */
#if !defined(_WIN32)
static int64_t public_send_i64(int64_t h, const char* q) {
    ray_t* msg = ray_str(q, strlen(q));
    ray_t* r = ray_ipc_send_timeout(h, msg, 20000);
    ray_release(msg);
    int64_t v = r && !RAY_IS_ERR(r) && ray_type(r) == -RAY_I64 ? r->i64 : INT64_MIN;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}

static int64_t public_connect_retry(uint16_t port) {
    int64_t h = -1;
    for (int i = 0; i < 100 && h < 0; i++) {
        h = ray_ipc_connect("127.0.0.1", port, NULL, NULL, 1000);
        if (h < 0) usleep(50 * 1000);
    }
    return h;
}

static test_result_t public_handle_serial_on(uint16_t port) {
    uint64_t (*serial_fn)(int64_t) = ray_ipc_handle_serial;
    void     (*close_fn)(int64_t, uint64_t) = ray_ipc_close_serial;
    TEST_ASSERT_NOT_NULL((void*)serial_fn);
    TEST_ASSERT_NOT_NULL((void*)close_fn);

    /* 0 names no connection: a negative or unused handle answers 0, and a
     * checked close of it does nothing. */
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(-1) == 0);
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(1000000) == 0);
    ray_ipc_close_serial(-1, 0);
    ray_ipc_close_serial(1000000, 1);

    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    int64_t h1 = public_connect_retry(port);
    TEST_ASSERT_TRUE(h1 >= 0);
    uint64_t s1 = ray_ipc_handle_serial(h1);
    TEST_ASSERT_TRUE(s1 != 0);
    TEST_ASSERT_EQ_I(public_send_i64(h1, "(+ 1 2)"), 3);
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h1) == s1);      /* the same all its life */
    ray_ipc_close_serial(h1, 0);                            /* 0 closes nothing */
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h1) == s1);
    TEST_ASSERT_EQ_I(public_send_i64(h1, "(+ 2 2)"), 4);
    ray_ipc_close_serial(h1, s1);                           /* the current serial closes */
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h1) == 0);
    TEST_ASSERT_EQ_I(public_send_i64(h1, "(+ 1 1)"), INT64_MIN);

    /* The next connection takes the freed number, with a serial of its own. */
    int64_t h2 = public_connect_retry(port);
    TEST_ASSERT_TRUE(h2 >= 0);
    TEST_ASSERT_EQ_I(h2, h1);
    uint64_t s2 = ray_ipc_handle_serial(h2);
    TEST_ASSERT_TRUE(s2 != 0 && s2 != s1);
    ray_ipc_close_serial(h2, s1);                           /* stale: closes nothing */
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h2) == s2);
    TEST_ASSERT_EQ_I(public_send_i64(h2, "(+ 3 4)"), 7);
    ray_ipc_close_serial(h2, s2);
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h2) == 0);
    ray_ipc_close_serial(h2, s2);                           /* already closed: nothing */
    TEST_ASSERT_TRUE(ray_ipc_handle_serial(h2) == 0);
    PASS();
}

static test_result_t test_public_ipc_handle_serial(void) {
    const char* dir = "/tmp/public_ipc_serial";
    char cmd[1024], path[512];
    snprintf(cmd, sizeof cmd, "rm -rf %s; test/serve.sh %s", dir, dir);
    unsigned port = 0;
    if (system(ray_test_tmp(cmd)) == 0) {
        snprintf(path, sizeof path, "%s/port", dir);
        FILE* f = fopen(ray_test_tmp(path), "r");
        if (f) { if (fscanf(f, "%u", &port) != 1) port = 0; fclose(f); }
    }
    bool own_poll = ray_runtime_get_poll() == NULL;
    ray_poll_t* poll = own_poll ? ray_poll_create() : NULL;
    if (own_poll) ray_runtime_set_poll(poll);
    test_result_t r = { TEST_FAIL, "the server did not come up" };
    if (port) r = public_handle_serial_on((uint16_t)port);
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_AUTO);
    if (own_poll) { ray_runtime_set_poll(NULL); ray_poll_destroy(poll); }
    snprintf(cmd, sizeof cmd, "test/serve.sh --stop %s; rm -rf %s", dir, dir);
    if (system(ray_test_tmp(cmd)) != 0) { /* left to serve.sh's watchdog */ }
    return r;
}
#else
static test_result_t test_public_ipc_handle_serial(void) { SKIP("test/serve.sh needs a POSIX shell"); }
#endif

const test_entry_t public_api_entries[] = {
    { "public/ser_owned",               test_public_ser_owned,         public_api_setup, public_api_teardown },
    { "public/ser_failure",             test_public_ser_failure,       public_api_setup, public_api_teardown },
    { "public/ser_lazy",                test_public_ser_lazy,          public_api_setup, public_api_teardown },
    { "public/ipc_client_symbols",        test_public_ipc_client_symbols,        NULL, NULL },
    { "public/ipc_connect_options",       test_public_ipc_connect_options,       public_api_setup, public_api_teardown },
    { "public/ipc_handle_serial",         test_public_ipc_handle_serial,         public_api_setup, public_api_teardown },
    { "public/poll_symbols",              test_public_poll_symbols,              NULL, NULL },
    { "public/query_and_format_symbols",  test_public_query_and_format_symbols,  NULL, NULL },

    { "public/obj_type_atom_i64",   test_public_obj_type_atom_i64,   public_api_setup, public_api_teardown },
    { "public/obj_type_atom_f64",   test_public_obj_type_atom_f64,   public_api_setup, public_api_teardown },
    { "public/obj_type_atom_sym",   test_public_obj_type_atom_sym,   public_api_setup, public_api_teardown },
    { "public/obj_type_vec_i64",    test_public_obj_type_vec_i64,    public_api_setup, public_api_teardown },
    { "public/obj_type_vec_f64",    test_public_obj_type_vec_f64,    public_api_setup, public_api_teardown },
    { "public/obj_type_vec_sym",    test_public_obj_type_vec_sym,    public_api_setup, public_api_teardown },
    { "public/obj_type_list",       test_public_obj_type_list,       public_api_setup, public_api_teardown },
    { "public/obj_type_table",      test_public_obj_type_table,      public_api_setup, public_api_teardown },
    { "public/obj_type_dict",       test_public_obj_type_dict,       public_api_setup, public_api_teardown },

    { "public/vec_get_i64_i64",        test_public_vec_get_i64_i64,        public_api_setup, public_api_teardown },
    { "public/vec_get_i64_i32",        test_public_vec_get_i64_i32,        public_api_setup, public_api_teardown },
    { "public/vec_get_i64_i16",        test_public_vec_get_i64_i16,        public_api_setup, public_api_teardown },
    { "public/vec_get_i64_u8",         test_public_vec_get_i64_u8,         public_api_setup, public_api_teardown },
    { "public/vec_get_i64_bool",       test_public_vec_get_i64_bool,       public_api_setup, public_api_teardown },
    { "public/vec_get_i64_date",       test_public_vec_get_i64_date,       public_api_setup, public_api_teardown },
    { "public/vec_get_i64_time",       test_public_vec_get_i64_time,       public_api_setup, public_api_teardown },
    { "public/vec_get_i64_timestamp",  test_public_vec_get_i64_timestamp,  public_api_setup, public_api_teardown },

    { "public/vec_get_f64_f64",   test_public_vec_get_f64_f64,   public_api_setup, public_api_teardown },
    { "public/vec_get_f64_f32",   test_public_vec_get_f64_f32,   public_api_setup, public_api_teardown },

    { "public/vec_get_sym_id_w64", test_public_vec_get_sym_id_w64, public_api_setup, public_api_teardown },
    { "public/vec_get_sym_id_w32", test_public_vec_get_sym_id_w32, public_api_setup, public_api_teardown },
    { "public/vec_get_sym_id_w16", test_public_vec_get_sym_id_w16, public_api_setup, public_api_teardown },
    { "public/vec_get_sym_id_w8",  test_public_vec_get_sym_id_w8,  public_api_setup, public_api_teardown },

    /* These tests manage their own runtime lifecycle. */
    { "public/runtime_create_with_sym_eval",      test_public_runtime_create_with_sym_eval,     NULL, NULL },
    { "public/runtime_create_with_sym_err_eval",  test_public_runtime_create_with_sym_err_eval, NULL, NULL },
    { "public/runtime_destroy_null_is_noop",      test_public_runtime_destroy_null_is_noop,     NULL, NULL },

    { "public/anon_watermark_setget",  test_public_anon_watermark_setget,  public_api_setup, public_api_teardown },
    { "public/anon_peak",              test_public_anon_peak,              public_api_setup, public_api_teardown },

    /* eval interrupt / nfo / restricted / error-trace public API. */
    { "public/interrupt_roundtrip",            test_public_interrupt_roundtrip,            NULL, NULL },
    { "public/interrupt_idempotent_set",       test_public_interrupt_idempotent_set,       NULL, NULL },
    { "public/eval_interrupt_wrappers",        test_public_eval_interrupt_wrappers,        NULL, NULL },
    { "public/interrupt_cross_path",           test_public_interrupt_cross_path,           NULL, NULL },
    { "public/eval_nfo_roundtrip",             test_public_eval_nfo_roundtrip,             public_api_setup, public_api_teardown },
    { "public/eval_restricted_setget",         test_public_eval_restricted_setget,         public_api_setup, public_api_teardown },
    { "public/eval_restricted_allows_arith",   test_public_eval_restricted_allows_arith,   public_api_setup, public_api_teardown },
    { "public/get_error_trace_populated",      test_public_get_error_trace_populated,      public_api_setup, public_api_teardown },
    { "public/get_error_trace_cleared_on_eval",test_public_get_error_trace_cleared_on_eval,public_api_setup, public_api_teardown },
    { "public/raise_render",                   test_public_raise_render,                   public_api_setup, public_api_teardown },
    { "public/null_writes",                    test_public_null_writes,                    public_api_setup, public_api_teardown },
    { "public/nullability_matrix",             test_public_nullability_matrix,             public_api_setup, public_api_teardown },

    { NULL, NULL, NULL, NULL },
};
