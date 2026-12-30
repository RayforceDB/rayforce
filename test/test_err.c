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

#include "test.h"
#include <rayforce.h>
#include "core/runtime.h"
#include "mem/heap.h"
#include "core/platform.h"   /* ray_thread_create */
#include <string.h>

static ray_vm_t test_vm;

static void err_setup(void) {
    ray_heap_init();
    memset(&test_vm, 0, sizeof(test_vm));
    __VM = &test_vm;
}

static void err_teardown(void) {
    __VM = NULL;
    ray_heap_destroy();
}

static test_result_t test_error_basic(void) {
    ray_t* err = ray_error("type", NULL);
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_EQ_U(err->slen, 4);
    TEST_ASSERT_MEM_EQ(4, err->sdata, "type");
    PASS();
}

static test_result_t test_error_with_message(void) {
    ray_t* err = ray_error("arity", "expected %d args, got %d", 2, 1);
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_EQ_U(err->slen, 5);
    TEST_ASSERT_MEM_EQ(5, err->sdata, "arity");
    const char* msg = ray_error_msg();
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_STR_EQ(msg, "expected 2 args, got 1");
    PASS();
}

static test_result_t test_error_code_max_length(void) {
    ray_t* err = ray_error("longcode", "detail");
    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    /* sdata is 7 bytes max, so "longcode" (8 chars) truncated to "longcod" */
    TEST_ASSERT_EQ_U(err->slen, 7);
    TEST_ASSERT_MEM_EQ(7, err->sdata, "longcod");
    PASS();
}

static test_result_t test_error_null_not_error(void) {
    TEST_ASSERT_FALSE(RAY_IS_ERR(NULL));
    PASS();
}

static test_result_t test_error_normal_obj_not_error(void) {
    ray_t* i = ray_i64(42);
    TEST_ASSERT_NOT_NULL(i);
    TEST_ASSERT_FALSE(RAY_IS_ERR(i));
    PASS();
}

static test_result_t test_error_clear(void) {
    ray_error("test", "detail message");
    TEST_ASSERT_NOT_NULL(ray_error_msg());
    ray_error_clear();
    TEST_ASSERT_NULL(ray_error_msg());
    PASS();
}

/* ray_error must overwrite (or clear) the per-VM message buffer so the
 * caller never sees text from a previous error.  This is especially
 * load-bearing for the deep-OOM sentinel path (ray_alloc returns NULL ->
 * we return RAY_OOM_OBJ): without clearing first, the sentinel return
 * would pair "oom" with whatever message a totally unrelated earlier
 * error left behind.  The structural fix moves the msg manipulation
 * BEFORE the ray_alloc inside ray_error/ray_verror — exercise that here
 * along the success path so the contract is locked in. */
static test_result_t test_error_overwrites_stale_msg(void) {
    /* First error: leaves "stale text" in the buffer. */
    ray_error("first", "stale text from earlier error");
    const char* m = ray_error_msg();
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_EQ_I(strcmp(m, "stale text from earlier error"), 0);

    /* Second error WITHOUT a format string must clear the buffer
     * (matching the documented "no message" semantics) — not leave the
     * old "stale text" lying around. */
    ray_error("second", NULL);
    TEST_ASSERT_NULL(ray_error_msg());

    /* Third error WITH a format string must overwrite the buffer with
     * the fresh message. */
    ray_error("third", "fresh: %d", 7);
    m = ray_error_msg();
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_EQ_I(strcmp(m, "fresh: 7"), 0);
    PASS();
}

/* ray_err_code's text is static (#1943): one copy per distinct code, valid
 * for the life of the process.  It used to be one thread-local buffer that
 * the next call overwrote, so two answers could not be held at once:
 * strcmp(ray_err_code(a), ray_err_code(b)) compared a buffer with itself. */
static test_result_t test_error_code_two_at_once(void) {
    ray_t* a = ray_error("type", NULL);
    ray_t* b = ray_error("domain", NULL);
    ray_t* c = ray_error("type", "another");
    ray_t* d = ray_error("reserve", NULL);        /* 7 bytes: sdata is full */
    const char* ca = ray_err_code(a);
    const char* cb = ray_err_code(b);
    const char* cd = ray_err_code(d);
    TEST_ASSERT_STR_EQ(ca, "type");
    TEST_ASSERT_STR_EQ(cb, "domain");
    TEST_ASSERT_STR_EQ(cd, "reserve");
    TEST_ASSERT_TRUE(ca != cb);
    TEST_ASSERT_TRUE(strcmp(ray_err_code(a), ray_err_code(b)) != 0);
    TEST_ASSERT_TRUE(ray_err_code(c) == ca);      /* equal codes, one pointer */
    TEST_ASSERT_STR_EQ(ca, "type");               /* still, after later calls */
    TEST_ASSERT_TRUE(ray_err_code(RAY_OOM_OBJ) != NULL);
    TEST_ASSERT_STR_EQ(ray_err_code(RAY_OOM_OBJ), "oom");
    TEST_ASSERT_TRUE(ray_err_code(NULL) == NULL);
    ray_error_free(a); ray_error_free(b); ray_error_free(c); ray_error_free(d);
    PASS();
}

/* Many distinct codes, as a peer can send over IPC: past the first table
 * (4,096 slots, grown at half load) the codes go to the next, and every
 * answer stays valid, distinct and its own code, and equal codes answer
 * one pointer before and after the growth. */
static test_result_t test_error_code_many(void) {
    enum { N = 6000 };
    static const char* held[N];
    char code[8];
    for (int i = 0; i < N; i++) {
        snprintf(code, sizeof code, "q%05d", i);
        ray_t* e = ray_error(code, NULL);
        held[i] = ray_err_code(e);
        ray_error_free(e);
        TEST_ASSERT_NOT_NULL(held[i]);
    }
    for (int i = 0; i < N; i++) {
        snprintf(code, sizeof code, "q%05d", i);
        TEST_ASSERT_STR_EQ(held[i], code);
        ray_t* e = ray_error(code, NULL);
        TEST_ASSERT_TRUE(ray_err_code(e) == held[i]);
        ray_error_free(e);
    }
    TEST_ASSERT_TRUE(held[0] != held[N - 1]);
    ray_t* t = ray_error("type", NULL);           /* and an engine code still answers */
    TEST_ASSERT_STR_EQ(ray_err_code(t), "type");
    ray_error_free(t);
    PASS();
}

/* Threads asking at once for codes not seen before, through the growth of
 * the table: each code answers one pointer on every thread. */
enum { ERRC_RACE_N = 5000, ERRC_RACE_T = 4 };
static ray_t* g_race_errs[ERRC_RACE_N];
typedef struct { const char* got[ERRC_RACE_N]; } errc_race_t;
static void errc_race_thread(void* arg) {
    errc_race_t* r = (errc_race_t*)arg;
    for (int i = 0; i < ERRC_RACE_N; i++) r->got[i] = ray_err_code(g_race_errs[i]);
}
static test_result_t test_error_code_race(void) {
    char code[8];
    for (int i = 0; i < ERRC_RACE_N; i++) {
        snprintf(code, sizeof code, "w%05d", i);
        g_race_errs[i] = ray_error(code, NULL);
    }
    static errc_race_t res[ERRC_RACE_T];
    ray_thread_t th[ERRC_RACE_T];
    for (int t = 0; t < ERRC_RACE_T; t++)
        TEST_ASSERT_EQ_I(ray_thread_create(&th[t], errc_race_thread, &res[t]), RAY_OK);
    for (int t = 0; t < ERRC_RACE_T; t++) TEST_ASSERT_EQ_I(ray_thread_join(th[t]), RAY_OK);
    for (int i = 0; i < ERRC_RACE_N; i++) {
        snprintf(code, sizeof code, "w%05d", i);
        TEST_ASSERT_STR_EQ(res[0].got[i], code);
        for (int t = 1; t < ERRC_RACE_T; t++) TEST_ASSERT_TRUE(res[t].got[i] == res[0].got[i]);
        ray_error_free(g_race_errs[i]);
    }
    PASS();
}

/* An answer outlives its error. */
static test_result_t test_error_code_after_free(void) {
    ray_t* e = ray_error("length", "gone soon");
    const char* code = ray_err_code(e);
    ray_error_free(e);
    for (int i = 0; i < 8; i++) {                 /* other errors, other codes */
        ray_t* f = ray_error(i & 1 ? "range" : "nyi", NULL);
        TEST_ASSERT_TRUE(ray_err_code(f) != NULL);
        ray_error_free(f);
    }
    TEST_ASSERT_STR_EQ(code, "length");
    PASS();
}

/* An answer taken on another thread is the same text, and stays valid after
 * that thread has gone (a thread-local buffer would not). */
typedef struct { ray_t* err; const char* code; const char* fresh; } err_code_thread_t;
static void err_code_thread(void* arg) {
    err_code_thread_t* t = (err_code_thread_t*)arg;
    t->code = ray_err_code(t->err);
}
static test_result_t test_error_code_threads(void) {
    ray_t* e = ray_error("thrdcd", NULL);         /* a code not seen before */
    err_code_thread_t t = { e, NULL, NULL };
    ray_thread_t th;
    TEST_ASSERT_EQ_I(ray_thread_create(&th, err_code_thread, &t), RAY_OK);
    TEST_ASSERT_EQ_I(ray_thread_join(th), RAY_OK);
    TEST_ASSERT_NOT_NULL(t.code);
    ray_error_free(e);
    TEST_ASSERT_STR_EQ(t.code, "thrdcd");         /* the thread and the error are gone */
    ray_t* f = ray_error("thrdcd", NULL);
    TEST_ASSERT_TRUE(ray_err_code(f) == t.code);  /* the same static copy */
    ray_error_free(f);
    PASS();
}

/* A message cut at the 255-byte cap does not end inside a UTF-8 character
 * (#3002).  Each case is `pre` ASCII bytes, the character `ch`, then `post`
 * ASCII bytes, raised as ray_error("io", "%s", ...); both accessors must
 * answer the first `want` bytes of it, NUL-terminated, with the code kept. */
static int utf8_valid(const unsigned char* s, size_t n) {
    for (size_t i = 0; i < n; ) {
        unsigned char c = s[i];
        size_t k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1
                 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 4;
        if (k == 4 || i + k >= n) return 0;   /* stray byte or cut short */
        for (size_t j = 1; j <= k; j++)
            if ((s[i + j] & 0xC0) != 0x80) return 0;
        i += k + 1;
    }
    return 1;
}

static const char* err_cut_case(size_t pre, const char* ch, size_t post,
                                size_t want, int want_valid) {
    static char in[400];
    size_t cl = strlen(ch), n = pre + cl + post;
    if (n >= sizeof in) return "case too long";
    memset(in, 'a', pre);
    memcpy(in + pre, ch, cl);
    memset(in + pre + cl, 'b', post);
    in[n] = '\0';
    ray_t* err = ray_error("io", "%s", in);
    if (!err || !RAY_IS_ERR(err) || err == RAY_OOM_OBJ) return "no error object";
    const char* t = ray_error_msg();
    const char* o = ray_err_msg(err);
    const char* bad = NULL;
    if (!t || !o)                                  bad = "missing message";
    else if (strlen(t) != want)                    bad = "thread message length";
    else if (strlen(o) != want)                    bad = "object message length";
    else if (err->err_msg_len != want)             bad = "err_msg_len";
    else if (memcmp(t, in, want) != 0)             bad = "thread message bytes";
    else if (memcmp(o, in, want) != 0)             bad = "object message bytes";
    else if (want_valid && !utf8_valid((const unsigned char*)t, want))
                                                   bad = "message is not valid UTF-8";
    else if (strcmp(ray_err_code(err), "io") != 0) bad = "error code";
    ray_error_free(err);
    return bad;
}

#define ERR_CUT(pre, ch, post, want, valid) do {                       \
    const char* why_ = err_cut_case((pre), (ch), (post), (want), (valid)); \
    if (why_) FAILF("pre=%d ch=%s post=%d: %s", (int)(pre), #ch,       \
                    (int)(post), why_);                                \
} while (0)

#define U2 "\xC3\xA9"           /* é */
#define U3 "\xE2\x82\xAC"       /* € */
#define U4 "\xF0\x9F\x98\x80"   /* 😀 */

static test_result_t test_error_msg_utf8_split(void) {
    /* A character the cap cuts is dropped whole. */
    ERR_CUT(254, U2, 2, 254, 1);
    ERR_CUT(254, U2, 0, 254, 1);    /* formatted output exactly 256 bytes */
    ERR_CUT(253, U3, 0, 253, 1);
    ERR_CUT(254, U3, 1, 254, 1);
    ERR_CUT(252, U4, 0, 252, 1);
    ERR_CUT(253, U4, 3, 253, 1);
    ERR_CUT(254, U4, 9, 254, 1);
    /* The issue's shape: a run of 2-byte characters past the cap. */
    {
        char in[320]; size_t n = 0;
        memcpy(in, "x/", 2); n = 2;
        while (n + 2 < sizeof in - 1) { memcpy(in + n, U2, 2); n += 2; }
        in[n] = '\0';
        ray_t* err = ray_error("io", "%s", in);
        const char* t = ray_error_msg();
        const char* o = ray_err_msg(err);
        TEST_ASSERT_NOT_NULL(t);
        TEST_ASSERT_NOT_NULL(o);
        TEST_ASSERT_EQ_U(strlen(t), 254);
        TEST_ASSERT_STR_EQ(t, o);
        TEST_ASSERT_TRUE(utf8_valid((const unsigned char*)t, strlen(t)));
        ray_error_free(err);
    }
    PASS();
}

static test_result_t test_error_msg_utf8_boundary(void) {
    /* A character that ends exactly at byte 255 is kept. */
    ERR_CUT(253, U2, 0, 255, 1);
    ERR_CUT(253, U2, 5, 255, 1);
    ERR_CUT(252, U3, 0, 255, 1);
    ERR_CUT(252, U3, 5, 255, 1);
    ERR_CUT(251, U4, 0, 255, 1);
    ERR_CUT(251, U4, 5, 255, 1);
    /* ASCII still fills the cap. */
    ERR_CUT(255, "", 0, 255, 1);
    ERR_CUT(300, "", 0, 255, 1);
    ERR_CUT(254, "", 0, 254, 1);
    PASS();
}

static test_result_t test_error_msg_utf8_untouched(void) {
    /* Short messages are what they were, invalid bytes included. */
    ERR_CUT(3, "\xC3\xA9", 0, 5, 1);                 /* "aaaé" */
    ERR_CUT(100, "\xC3", 100, 201, 0);               /* lone lead byte */
    ERR_CUT(254, "\xC3", 0, 255, 0);                 /* 255 bytes: not cut */
    /* Bytes that were not valid UTF-8 at the cut are not repaired. */
    ERR_CUT(254, "\x80", 10, 255, 0);                /* stray continuation */
    ERR_CUT(251, "\x80\x80\x80\x80\x80", 10, 255, 0);
    ERR_CUT(252, "\xC3\x80\x80\x80", 10, 255, 0);    /* too many continuations */
    ERR_CUT(254, "\xFF", 10, 255, 0);
    PASS();
}

const test_entry_t err_entries[] = {
    { "err/basic",              test_error_basic,              err_setup, err_teardown },
    { "err/with_message",       test_error_with_message,       err_setup, err_teardown },
    { "err/code_max_length",    test_error_code_max_length,    err_setup, err_teardown },
    { "err/null_not_error",     test_error_null_not_error,     err_setup, err_teardown },
    { "err/normal_obj_not_err", test_error_normal_obj_not_error, err_setup, err_teardown },
    { "err/clear",              test_error_clear,              err_setup, err_teardown },
    { "err/overwrites_stale_msg", test_error_overwrites_stale_msg, err_setup, err_teardown },
    { "err/code_two_at_once",   test_error_code_two_at_once,   err_setup, err_teardown },
    { "err/code_after_free",    test_error_code_after_free,    err_setup, err_teardown },
    { "err/code_threads",       test_error_code_threads,       err_setup, err_teardown },
    { "err/code_many",          test_error_code_many,          err_setup, err_teardown },
    { "err/code_race",          test_error_code_race,          err_setup, err_teardown },
    { "err/msg_utf8_split",     test_error_msg_utf8_split,     err_setup, err_teardown },
    { "err/msg_utf8_boundary",  test_error_msg_utf8_boundary,  err_setup, err_teardown },
    { "err/msg_utf8_untouched", test_error_msg_utf8_untouched, err_setup, err_teardown },
    { NULL, NULL, NULL, NULL },
};
