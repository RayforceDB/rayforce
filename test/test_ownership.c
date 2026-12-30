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

/* The ownership rules include/rayforce.h states for the functions #1940
 * reported (its "Ownership conventions" paragraph and the comment on each
 * function), checked as an embedder would rely on them: a borrowed argument
 * keeps its reference count, an owned result has one reference, a retained
 * item survives the caller's release, a borrowed result is not released and
 * stays valid as long as its comment says.  Where the heap can be traced,
 * releasing what the comments say to release leaves nothing behind.  The
 * heap is the engine's own, so a use after free shows as a wrong count or
 * a stale retain (RAY_DFD=1) rather than an ASan report. */

#define _POSIX_C_SOURCE 200809L   /* nanosleep, in the IPC harness */

#include "test.h"
#include "ipc_harness.h"
#include <rayforce.h>
#include "mem/heap.h"
#include <string.h>

extern ray_runtime_t* __RUNTIME;

static void own_setup(void)    { ray_runtime_create(0, NULL); }
static void own_teardown(void) { ray_runtime_destroy(__RUNTIME); }

/* The IPC client needs a runtime poll to register its connection in. */
static void own_ipc_setup(void) {
    ray_ipc_cancel_state_reset_for_test();
    ray_runtime_create(0, NULL);
    ray_poll_t* p = ray_poll_create();
    if (p) ray_runtime_set_poll(p);
}
static void own_ipc_teardown(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    if (p) { ray_runtime_set_poll(NULL); ray_poll_destroy(p); }
    ray_runtime_destroy(__RUNTIME);
    ray_ipc_cancel_state_reset_for_test();
}

#define LONG_TEXT "a string longer than seven bytes"

static bool own_str_has(ray_t* s, const char* part) {
    size_t n = ray_str_len(s), k = strlen(part);
    const char* p = ray_str_ptr(s);
    for (size_t i = 0; p && i + k <= n; i++)
        if (memcmp(p + i, part, k) == 0) return true;
    return false;
}
static bool own_str_is(ray_t* s, const char* want) {
    return s && !RAY_IS_ERR(s) && ray_str_len(s) == strlen(want) &&
           memcmp(ray_str_ptr(s), want, strlen(want)) == 0;
}

/* ray_list_append and ray_list_set retain their item: the caller releases
 * its own reference and the list still holds the item; ray_list_get is
 * borrowed: not released, and the list's release ends the item. */
static test_result_t test_own_list_items(void) {
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* item = ray_str(LONG_TEXT, strlen(LONG_TEXT));
    ray_t* l = ray_list_new(1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(l));
    ray_t* nl = ray_list_append(l, item);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nl));
    l = nl;
    TEST_ASSERT_EQ_I(item->rc, 2);        /* retained: the caller's and the list's */
    ray_release(item);                    /* the caller's own */
    ray_t* got = ray_list_get(l, 0);      /* borrowed */
    TEST_ASSERT_TRUE(got == item);
    TEST_ASSERT_EQ_I(got->rc, 1);         /* no reference taken */
    TEST_ASSERT_TRUE(own_str_is(got, LONG_TEXT));
    TEST_ASSERT_TRUE(ray_list_get(l, 1) == NULL);   /* out of range */

    /* ray_list_set: the new item retained, the old one released */
    ray_t* old = ray_list_get(l, 0);
    ray_retain(old);                      /* keep it to watch its count */
    ray_t* item2 = ray_str("second " LONG_TEXT, strlen("second " LONG_TEXT));
    nl = ray_list_set(l, 0, item2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nl));
    l = nl;
    TEST_ASSERT_EQ_I(item2->rc, 2);
    TEST_ASSERT_EQ_I(old->rc, 1);         /* the list let go of it */
    ray_release(old);
    ray_release(item2);
    TEST_ASSERT_TRUE(own_str_is(ray_list_get(l, 0), "second " LONG_TEXT));
    /* a failed set (out of range) answers an owned error, the list untouched */
    ray_t* bad = ray_list_set(l, 5, item2 /* not read */);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bad));
    ray_error_free(bad);
    TEST_ASSERT_EQ_I(l->rc, 1);
    ray_release(l);                       /* ends the list and its item */
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* ray_str_vec_insert_at is a growing write (#1942): it takes its vector,
 * so the caller releases only the answer.  ray_list_insert_many borrows its
 * list and answers a new one: the caller releases both. */
static test_result_t test_own_insert_borrows(void) {
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* v = ray_vec_new(RAY_STR, 2);
    ray_t* nv = ray_str_vec_append(v, "x", 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nv));
    v = nv;
    ray_t* r = ray_str_vec_insert_at(v, 0, "a", 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->len, 2);
    TEST_ASSERT_EQ_I(r->rc, 1);
    ray_release(r);                       /* not v: the write took it */

    ray_t* l = ray_list_new(1);
    ray_t* a = ray_i64(1);
    ray_t* nl = ray_list_append(l, a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nl));
    l = nl;
    int64_t at[] = {0};
    ray_t* idxs = ray_vec_from_raw(RAY_I64, at, 1);
    ray_t* vals = ray_list_new(1);
    ray_t* nvals = ray_list_append(vals, a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nvals));
    vals = nvals;
    ray_t* m = ray_list_insert_many(l, idxs, vals);
    TEST_ASSERT_FALSE(RAY_IS_ERR(m));
    TEST_ASSERT_TRUE(m != l);
    TEST_ASSERT_EQ_I(l->rc, 1);
    TEST_ASSERT_EQ_I(m->len, 2);
    TEST_ASSERT_EQ_I(a->rc, 5);           /* the caller, l, vals, and m's two slots */
    ray_release(m); ray_release(l); ray_release(idxs); ray_release(vals); ray_release(a);
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* ray_sym_str is borrowed, from the table's arena: not released (a release
 * is a no-op), the same atom on every call, and valid after the table has
 * grown many times. */
static test_result_t test_own_sym_str(void) {
    int64_t id = ray_sym_intern("ownership_keep", 14);
    ray_t* s = ray_sym_str(id);
    TEST_ASSERT_TRUE(own_str_is(s, "ownership_keep"));
    uint32_t rc = s->rc;
    ray_release(s);                       /* a no-op on an arena atom */
    TEST_ASSERT_EQ_I(s->rc, rc);
    char buf[32];
    for (int i = 0; i < 100000; i++) {
        int n = snprintf(buf, sizeof buf, "ownership_g%d", i);
        TEST_ASSERT_TRUE(ray_sym_intern(buf, (size_t)n) >= 0);
    }
    TEST_ASSERT_TRUE(ray_sym_str(id) == s);
    TEST_ASSERT_TRUE(own_str_is(s, "ownership_keep"));
    TEST_ASSERT_TRUE(ray_sym_str(-1) == NULL);
    PASS();
}

/* ray_env_set retains its value and releases the one it replaces;
 * ray_env_get is borrowed: the binding's own reference. */
static test_result_t test_own_env(void) {
    int64_t name = ray_sym_intern("ownership_env", 13);
    ray_t* v = ray_str(LONG_TEXT, strlen(LONG_TEXT));
    TEST_ASSERT_EQ_I(ray_env_set(name, v), RAY_OK);
    TEST_ASSERT_EQ_I(v->rc, 2);
    ray_release(v);                       /* the caller's own */
    ray_t* got = ray_env_get(name);       /* borrowed */
    TEST_ASSERT_TRUE(got == v);
    TEST_ASSERT_EQ_I(got->rc, 1);
    TEST_ASSERT_TRUE(own_str_is(got, LONG_TEXT));
    ray_retain(got);                      /* kept past the rebinding below */
    ray_t* w = ray_i64(7);
    TEST_ASSERT_EQ_I(ray_env_set(name, w), RAY_OK);
    ray_release(w);
    TEST_ASSERT_EQ_I(got->rc, 1);         /* the binding let go of it */
    ray_release(got);
    TEST_ASSERT_TRUE(ray_env_get(name) == w);
    /* an error code leaves the binding and the value as they were */
    ray_t* x = ray_i64(8);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern(".sys.ownership", 14), x), RAY_ERR_RESERVED);
    TEST_ASSERT_EQ_I(x->rc, 1);
    ray_release(x);
    TEST_ASSERT_TRUE(ray_env_get(ray_sym_intern("ownership_unbound", 17)) == NULL);
    PASS();
}

/* ray_fmt borrows obj and answers an owned string atom; each mode as the
 * header describes it. */
static test_result_t test_own_fmt(void) {
    ray_t* o = ray_eval_str("(list 1 \"a b\" 'sym (as 'I32 7))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(o));
    uint32_t rc = o->rc;
    static const char* want[] = {
        "(list 1 \"a b\" sym 7)",                       /* 0 compact */
        "(1 \"a b\" sym 7)",                            /* 1 REPL display */
        "(1 \"a b\" sym 7)",                            /* 2 display, no limits */
        "(list 1 \"a b\" (as 'SYM \"sym\") 7i)",        /* 3 round-trip */
    };
    for (int m = 0; m < 4; m++) {
        ray_t* s = ray_fmt(o, m);
        TEST_ASSERT_FALSE(RAY_IS_ERR(s));
        TEST_ASSERT_EQ_I(s->rc, 1);
        TEST_ASSERT_EQ_I(o->rc, rc);
        if (!own_str_is(s, want[m]))
            fprintf(stderr, "  mode %d: %.*s\n", m, (int)ray_str_len(s), ray_str_ptr(s));
        TEST_ASSERT_TRUE(own_str_is(s, want[m]));
        ray_release(s);
    }
    ray_release(o);
    /* the REPL display cuts a long vector short; mode 2 writes it all */
    ray_t* v = ray_eval_str("(til 100)");
    ray_t* s1 = ray_fmt(v, 1);
    ray_t* s2 = ray_fmt(v, 2);
    TEST_ASSERT_TRUE(ray_str_len(s1) < ray_str_len(s2));
    TEST_ASSERT_TRUE(own_str_has(s1, ".."));
    TEST_ASSERT_TRUE(own_str_has(s2, "99]"));
    ray_release(s1); ray_release(s2); ray_release(v);
    PASS();
}

/* ray_err_code's text is static (#1943): two answers held at once. */
static test_result_t test_own_err_code(void) {
    ray_t* a = ray_error("type", NULL);
    ray_t* b = ray_error("domain", NULL);
    char kept[8];
    snprintf(kept, sizeof kept, "%s", ray_err_code(a));
    const char* held = ray_err_code(a);
    TEST_ASSERT_TRUE(strcmp(ray_err_code(b), "domain") == 0);
    TEST_ASSERT_TRUE(strcmp(held, "type") == 0);   /* not overwritten */
    TEST_ASSERT_TRUE(strcmp(kept, "type") == 0);
    TEST_ASSERT_TRUE(ray_err_code(RAY_NULL_OBJ) == NULL);
    /* an error given where a value is expected comes back as it is */
    ray_t* v = ray_vec_new(RAY_I64, 1);
    TEST_ASSERT_TRUE(ray_vec_concat(a, v) == a);
    ray_release(v);
    ray_error_free(a);   /* once */
    ray_error_free(b);
    ray_error_free(RAY_OOM_OBJ);   /* ignored */
    PASS();
}

/* ray_select borrows its forms and answers an owned table. */
static test_result_t test_own_select(void) {
    ray_t* t = ray_eval_str("(set ownership_t (table [x] (list [1 2 3])))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    ray_release(t);
    ray_t* q = ray_eval_str("(quote {s: (sum x) from: ownership_t})");
    TEST_ASSERT_FALSE(RAY_IS_ERR(q));
    ray_t* r = ray_select(&q, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(r->rc, 1);
    TEST_ASSERT_EQ_I(q->rc, 1);
    ray_release(r);
    ray_release(q);
    PASS();
}

/* ray_vec_set is a growing write: it takes vec on success, so the caller
 * releases the answer and not the input (the plain arm, the slice arm and a
 * shared vector), and a failure leaves vec the caller's. */
static test_result_t test_own_vec_set_takes(void) {
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    int64_t d[] = {1, 2, 3}, x = 9;
    ray_t* v = ray_vec_from_raw(RAY_I64, d, 3);
    ray_t* r = ray_vec_set(v, 0, &x);          /* the plain arm: v taken */
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(r == v);
    v = r;
    ray_t* keep = v; ray_retain(keep);         /* shared: the copy is answered */
    r = ray_vec_set(v, 1, &x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(r != keep);
    TEST_ASSERT_EQ_I(keep->rc, 1);             /* the reference taken from v */
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(keep))[1], 2);
    ray_release(keep);
    v = r;
    ray_t* sl = ray_vec_slice(v, 0, 2);
    r = ray_vec_set(sl, 0, &x);                /* the slice arm: sl taken */
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(r != sl);
    TEST_ASSERT_EQ_I(r->len, 2);
    ray_release(r);                            /* not sl: the write took it */
    ray_t* bad = ray_vec_set(v, 7, &x);        /* out of range: v untouched */
    TEST_ASSERT_TRUE(RAY_IS_ERR(bad));
    ray_error_free(bad);
    TEST_ASSERT_EQ_I(v->rc, 1);
    ray_release(v);
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* The functions that do not answer an error argument as it is:
 * ray_table_validate_rectangular answers a new error (free both), ray_fmt
 * formats it.  Freeing as their comments say leaves nothing behind. */
static test_result_t test_own_error_arguments(void) {
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* e = ray_error("domain", "in");
    ray_t* r = ray_table_validate_rectangular(e, "ctx");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(r != e);
    TEST_ASSERT_TRUE(strcmp(ray_err_code(r), "domain") == 0);   /* e's code, not "type" */
    TEST_ASSERT_TRUE(strcmp(ray_err_code(e), "domain") == 0);
    ray_error_free(r);
    ray_t* s = ray_fmt(e, 0);                  /* formatted: a string */
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_I(s->type, -RAY_STR);
    ray_release(s);
    s = ray_fmt(e, 3);                         /* not writable round-trip */
    TEST_ASSERT_TRUE(RAY_IS_ERR(s));
    TEST_ASSERT_TRUE(s != e);
    ray_error_free(s);
    ray_error_free(e);                         /* the caller's, freed once */
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* NULL and an error given as tbl are not wrong tags to the table writes
 * (include/rayforce.h, Table API): ray_table_add_col answers the same
 * pointer, the set writers are no-ops answering RAY_OK and leave the error
 * as it was, and ray_table_validate_rectangular answers a "type" error for
 * NULL.  The caller's error is freed once, nothing is left behind. */
static test_result_t test_own_table_null_and_error_tbl(void) {
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    int64_t id = ray_sym_intern("x", 1);
    int64_t raw = 1;
    ray_t* col = ray_vec_from_raw(RAY_I64, &raw, 1);

    ray_t* r = ray_table_validate_rectangular(NULL, "ctx");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(strcmp(ray_err_code(r), "type") == 0);
    TEST_ASSERT_TRUE(strncmp(ray_err_msg(r), "ctx", 3) == 0);
    ray_error_free(r);

    TEST_ASSERT_NULL(ray_table_add_col(NULL, id, col));
    TEST_ASSERT_EQ_I(ray_table_set_col_name(NULL, 0, id), RAY_OK);
    TEST_ASSERT_EQ_I(ray_table_set_col_idx(NULL, 0, col), RAY_OK);

    ray_t* e = ray_error("domain", "in");
    TEST_ASSERT_TRUE(ray_table_add_col(e, id, col) == e);
    TEST_ASSERT_EQ_I(ray_table_set_col_name(e, 0, id), RAY_OK);
    TEST_ASSERT_EQ_I(ray_table_set_col_idx(e, 0, col), RAY_OK);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_TRUE(strcmp(ray_err_code(e), "domain") == 0);
    TEST_ASSERT_TRUE(strcmp(ray_err_msg(e), "in") == 0);
    ray_error_free(e);                         /* the caller's, freed once */

    TEST_ASSERT_EQ_I(col->rc, 1);              /* not retained by a no-op */
    ray_release(col);
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* Every IPC send borrows msg; the synchronous sends answer an owned reply,
 * or an owned error, freed with ray_error_free. */
static test_result_t test_own_ipc_send(void) {
    ray_test_server_t srv;
    RAY_TEST_SERVER_START(srv);
    int64_t h = ray_ipc_connect("127.0.0.1", srv.port, NULL, NULL, 0);
    TEST_ASSERT_TRUE(h >= 0);
    ray_t* msg = ray_str("(+ 40 2)", 8);

    ray_t* r = ray_ipc_send(h, msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 42);
    TEST_ASSERT_EQ_I(r->rc, 1);
    TEST_ASSERT_EQ_I(msg->rc, 1);
    ray_release(r);

    r = ray_ipc_send_timeout(h, msg, 5000);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 42);
    TEST_ASSERT_EQ_I(msg->rc, 1);
    ray_release(r);

    r = ray_ipc_send_verbose(h, msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_LIST);
    TEST_ASSERT_EQ_I(r->len, 2);
    TEST_ASSERT_EQ_I(ray_list_get(r, 0)->type, -RAY_STR);   /* the printed text */
    TEST_ASSERT_EQ_I(ray_list_get(r, 1)->i64, 42);          /* the result */
    TEST_ASSERT_EQ_I(msg->rc, 1);
    ray_release(r);

    /* an error given as msg is sent like any value, never answered */
    ray_t* em = ray_error("type", "as a message");
    r = ray_ipc_send(h, em);
    TEST_ASSERT_TRUE(r != em);
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
    ray_error_free(em);

    TEST_ASSERT_EQ_I(ray_ipc_send_async(h, msg), RAY_OK);
    TEST_ASSERT_EQ_I(msg->rc, 1);

    /* the server's error: owned by the caller */
    ray_t* bad = ray_str("(+ 1 'a)", 8);
    r = ray_ipc_send(h, bad);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(bad->rc, 1);
    ray_error_free(r);
    ray_release(bad);

    ray_ipc_close(h);
    /* a closed handle: an owned error, msg still the caller's */
    r = ray_ipc_send(h, msg);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    TEST_ASSERT_EQ_I(msg->rc, 1);
    TEST_ASSERT_TRUE(own_str_is(msg, "(+ 40 2)"));
    ray_release(msg);
    ray_test_server_stop(&srv);
    PASS();
}

const test_entry_t ownership_entries[] = {
    { "ownership/list_items",      test_own_list_items,     own_setup,     own_teardown },
    { "ownership/insert_borrows",  test_own_insert_borrows, own_setup,     own_teardown },
    { "ownership/sym_str",         test_own_sym_str,        own_setup,     own_teardown },
    { "ownership/env",             test_own_env,            own_setup,     own_teardown },
    { "ownership/fmt",             test_own_fmt,            own_setup,     own_teardown },
    { "ownership/err_code",        test_own_err_code,       own_setup,     own_teardown },
    { "ownership/select",          test_own_select,         own_setup,     own_teardown },
    { "ownership/vec_set_takes",   test_own_vec_set_takes,  own_setup,     own_teardown },
    { "ownership/error_arguments", test_own_error_arguments, own_setup,    own_teardown },
    { "ownership/table_null_and_error_tbl", test_own_table_null_and_error_tbl, own_setup, own_teardown },
    { "ownership/ipc_send",        test_own_ipc_send,       own_ipc_setup, own_ipc_teardown },
    { NULL, NULL, NULL, NULL },
};
