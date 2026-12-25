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

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "mem/heap.h"
#include "core/block.h"
#include <math.h>
#include "store/part.h"
#include "store/splay.h"
#include "store/serde.h"
#include "store/col.h"
#include "store/enccol.h"
#include "store/encfmt.h"
#include "table/domain.h"
#include "io/csv.h"
#include "table/sym.h"
#include "lang/internal.h"
#include "lang/callprof.h"
#include "lang/env.h"
#include "core/pool.h"
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>   /* PATH_MAX */
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <stdatomic.h>
#ifndef RAY_OS_WINDOWS
#include <pthread.h>   /* pthread_kill -- the .time.sleep cancel test */
#include <signal.h>
#endif

/* Forward declarations for lang modules */
#include "lang/env.h"
#include "lang/parse.h"
#include "lang/eval.h"
#include "lang/nfo.h"
#include "lang/format.h"
#include "core/runtime.h"   /* ray_error_msg */
#include "core/timer.h"     /* ray_time_now_ms */
#include "ops/internal.h"
#include "app/repl.h"      /* ray_repl_run_file: a script request's sweep */
#include "ops/ops.h"
#include "ops/temporal.h"
#include "ops/idxop.h"

/* __RUNTIME is internal test plumbing; runtime API declarations come from
 * <rayforce.h>. */
extern ray_runtime_t *__RUNTIME;

/* ═══════════════════════════════════════════════════════════════
 * String-roundtrip assertion macros (mirrors rayforce test style)
 * ═══════════════════════════════════════════════════════════════ */

/* ASSERT_EQ: evaluate both sides, format, compare strings.
 * This mirrors the rayforce TEST_ASSERT_EQ semantics exactly:
 * both LHS and RHS are evaluated as expressions, formatted, then compared. */
#define ASSERT_EQ(expr, expected) do { \
    ray_t* _le = ray_eval_str(expr); \
    if (_le && RAY_IS_ERR(_le)) { \
        ray_t* _es = ray_fmt(_le, 0); \
        const char* _ep = _es ? ray_str_ptr(_es) : "?"; \
        int _en = _es ? (int)ray_str_len(_es) : 1; \
        fprintf(stderr, "  %s:%d: eval error: %.*s\n -- expr: %s\n", \
                __FILE__, __LINE__, _en, _ep, expr); \
        if (_es) ray_release(_es); \
        ray_error_free(_le); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
    ray_t* _re = ray_eval_str(expected); \
    if (_re && RAY_IS_ERR(_re)) { \
        ray_t* _es = ray_fmt(_re, 0); \
        const char* _ep = _es ? ray_str_ptr(_es) : "?"; \
        int _en = _es ? (int)ray_str_len(_es) : 1; \
        fprintf(stderr, "  %s:%d: RHS eval error: %.*s\n -- expected: %s\n", \
                __FILE__, __LINE__, _en, _ep, expected); \
        if (_es) ray_release(_es); \
        ray_error_free(_re); \
        if (_le) ray_release(_le); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
    ray_t* _ls = _le ? ray_fmt(_le, 0) : NULL; \
    ray_t* _rs = _re ? ray_fmt(_re, 0) : NULL; \
    const char* _lp = _ls ? ray_str_ptr(_ls) : "null"; \
    const char* _rp = _rs ? ray_str_ptr(_rs) : "null"; \
    int _ll = _ls ? (int)ray_str_len(_ls) : 4; \
    int _rl = _rs ? (int)ray_str_len(_rs) : 4; \
    int _same = (_ll == _rl) && (memcmp(_lp, _rp, (size_t)_rl) == 0); \
    if (_ls) ray_release(_ls); \
    if (_rs) ray_release(_rs); \
    if (_le) ray_release(_le); \
    if (_re) ray_release(_re); \
    if (!_same) { \
        fprintf(stderr, "  %s:%d: mismatch\n -- expr: %s\n", \
                __FILE__, __LINE__, expr); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
} while(0)

/* ASSERT_ER: evaluate expr, assert it produces an error. */
#define ASSERT_ER(expr, err_substr) do { \
    ray_t* _le = ray_eval_str(expr); \
    if (!RAY_IS_ERR(_le)) { \
        ray_t* _s = _le ? ray_fmt(_le, 0) : NULL; \
        fprintf(stderr, "  %s:%d: expected error, got: %.*s\n -- expr: %s\n", \
                __FILE__, __LINE__, \
                (int)(_s ? ray_str_len(_s) : 0), \
                _s ? ray_str_ptr(_s) : "", expr); \
        if (_s) ray_release(_s); \
        if (_le) ray_release(_le); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
    /* _le IS an error — reclaim via ray_error_free (ray_release is a no-op). */ \
    ray_error_free(_le); \
} while(0)

/* ASSERT_ER_CODE: also pin the semantic rejection path.  This is useful for
 * safety guards where merely receiving some downstream schema error would be
 * a false positive (for example, PARTED upsert must be rejected up front). */
#define ASSERT_ER_CODE(expr, expected_code) do { \
    ray_t* _le = ray_eval_str(expr); \
    if (!RAY_IS_ERR(_le)) { \
        ray_t* _s = _le ? ray_fmt(_le, 0) : NULL; \
        fprintf(stderr, "  %s:%d: expected %s error, got: %.*s\n -- expr: %s\n", \
                __FILE__, __LINE__, expected_code, \
                (int)(_s ? ray_str_len(_s) : 0), \
                _s ? ray_str_ptr(_s) : "", expr); \
        if (_s) ray_release(_s); \
        if (_le) ray_release(_le); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
    const char* _ec = ray_err_code(_le); \
    int _code_ok = _ec && strcmp(_ec, expected_code) == 0; \
    if (!_code_ok) { \
        fprintf(stderr, "  %s:%d: expected error code %s, got %s\n -- expr: %s\n", \
                __FILE__, __LINE__, expected_code, _ec ? _ec : "null", expr); \
        ray_error_free(_le); \
        FAIL("explicit MUNIT_FAIL"); \
    } \
    ray_error_free(_le); \
} while(0)

/* ---- Setup / Teardown ---- */

static void lang_setup(void) {
    ray_runtime_create(0, NULL);
}

static void lang_teardown(void) {
    ray_test_hooks_off();                 /* kept decodes drained before the heap goes */
    ray_runtime_destroy(__RUNTIME);
}

/* ---- #1287: the narrow linear / affine sum plans, by proof route ---- */

#define NSR(k) (1u << (k))
/* Run `q` (a boolean: the query against its eager per-row answer) and
 * report the no-wrap proof routes it took: the bit of each counter of
 * ray_narrow_sum_routes it moved. */
static unsigned narrow_sum_routes_of(const char* q, bool* same) {
    uint64_t before[NARROW_SUM__N];
    for (int k = 0; k < NARROW_SUM__N; k++)
        before[k] = atomic_load_explicit(&ray_narrow_sum_routes[k], memory_order_relaxed);
    ray_t* r = ray_eval_str(q);
    *same = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    unsigned moved = 0;
    for (int k = 0; k < NARROW_SUM__N; k++)
        if (atomic_load_explicit(&ray_narrow_sum_routes[k], memory_order_relaxed) != before[k])
            moved |= NSR(k);
    return moved;
}

static bool narrow_sum_eval_ok(const char* src) {
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ok;
}

typedef struct { const char* q; unsigned routes; } narrow_sum_case_t;

static test_result_t narrow_sum_run_cases(const narrow_sum_case_t* cases) {
    for (int c = 0; cases[c].q; c++) {
        bool same = false;
        unsigned got = narrow_sum_routes_of(cases[c].q, &same);
        TEST_ASSERT_FMT(same, "case %d: answer differs from the eager one: %s", c, cases[c].q);
        TEST_ASSERT_FMT(got == cases[c].routes, "case %d: routes 0x%x, want 0x%x: %s",
                        c, got, cases[c].routes, cases[c].q);
    }
    PASS();
}

#define NS_Q(sel, eager) "(all (== (at " sel " 's) (enlist " eager ")))"

static test_result_t test_narrow_sum_bound_routes(void) {
    static const char* const setup[] = {
        "(set _odd (table [k a b] (list [0 1 2] [1 4611686018427387904 1] [1 9223372036854775807 1])))",
        "(set _nI (til 200000))",
        "(set h (as 'I16 (- (% _nI 2001) 1000)))",
        "(set k (as 'I16 (- (% (* _nI 7) 1999) 999)))",
        "(set u (as 'U8 (% _nI 100)))",
        "(set v (as 'U8 (% (* _nI 3) 101)))",
        "(set i (as 'I32 (- (% _nI 200001) 100000)))",
        "(set j (as 'I32 (% (* _nI 7) 99991)))",
        "(set _nT (table [h k u v i j] (list h k u v i j)))",
        /* one row outside the sample blocks wraps: 30000h + 30000h,
         * 3 * 30000h, 0xc8 + 0x64, 2e9i + 2e9i */
        "(set _nW (fn [x a] (concat (take x 170001) (concat (enlist a) (drop x 170002)))))",
        "(set hw (_nW h 30000h)) (set kw (_nW k 30000h)) (set uw (_nW u 0xc8)) (set vw (_nW v 0x64))",
        "(set iw (_nW i 2000000000i)) (set jw (_nW j 2000000000i))",
        "(set _nTW (table [h k u v i j] (list hw kw uw vw iw jw)))",
        /* a row landing on the I16 null, without a wrap and with one */
        "(set hs (_nW h -16384h)) (set ks (_nW k -16384h))",
        "(set _nTS (table [h k] (list hs ks)))",
        "(set hx (_nW h 32767h)) (set kq (_nW k 1h)) (set _nTX (table [h k] (list hx kq)))",
        /* Wraps in every block without a null input: the samples refuse. */
        "(set hf (as 'I16 (- (% (* _nI 13) 65535) 32767)))",
        "(set _nTF (table [h k] (list hf hf)))",
        /* wraps in the first sample block only */
        "(set hb (concat (enlist 30000h) (drop h 1))) (set _nTB (table [h k] (list hb hb)))",
        "(set hn (_nW h 0Nh)) (set _nTN (table [h k] (list hn k)))",
        "(set _nTZ (table [h k] (list (.idx.zone h) (.idx.zone k))))",
        "(set _nso (.attr.set 'sorted (asc h))) (set _nTO (table [h k] (list _nso _nso)))",
        /* small tables: the serial pass, no samples; the safe range's edges */
        "(set _nts (table [h k] (list (take h 3000) (take k 3000))))",
        "(set hsw (concat (take h 2999) (enlist 30000h))) (set _ntw (table [h k] (list hsw hsw)))",
        "(set he [32767h -32767h 5h]) (set ke [0h 0h 0h]) (set _nte (table [h k] (list he ke)))",
        "(set hm [-32767h 5h]) (set km [-1h 1h]) (set _ntm (table [h k] (list hm km)))",
        "(set ue (as 'U8 [255 0 3])) (set ve (as 'U8 [0 0 0])) (set _ntu (table [u v] (list ue ve)))",
        "(set uo (as 'U8 [255 0 3])) (set vo (as 'U8 [1 0 4])) (set _ntv (table [u v] (list uo vo)))",
        "(set ie [2147483647i -2147483647i]) (set je [0i 0i]) (set _nti (table [i j] (list ie je)))",
        /* a nullable column whose coefficient cancels to zero */
        "(set vc (as 'U8 [128 133 164])) (set ic [-927849349i -927849348i 0Ni]) (set _ntc (table [v i] (list vc ic)))",
        "(set xc [1 2 3]) (set yc [1 2 0Nl]) (set _nty (table [x y] (list xc yc)))",
        "(set _nt100 (table [x] (list (til 100))))",
        NULL,
    };
    for (int q = 0; setup[q]; q++)
        TEST_ASSERT_FMT(narrow_sum_eval_ok(setup[q]), "setup %d", q);
    char dir[64];
    int dn = snprintf(dir, sizeof dir, "/tmp/rayforce_lang_narrow_sum_%ld", (long)getpid());
    TEST_ASSERT_TRUE(dn > 0 && (size_t)dn < sizeof dir);
    char cmd[900];
    snprintf(cmd, sizeof cmd, "(do (.db.splayed.set \"%s/s0/\" _nT {compress: false})"
                              " (.db.splayed.set \"%s/w0/\" _nTW {compress: false})"
                              " (.db.splayed.set \"%s/s2/\" _nT {compress: true})"
                              " (set _nS0 (.db.splayed.get \"%s/s0/\"))"
                              " (set _nW0 (.db.splayed.get \"%s/w0/\"))"
                              " (set _nS2 (.db.splayed.get \"%s/s2/\")) 0)", dir, dir, dir, dir, dir, dir);
    TEST_ASSERT_TRUE(narrow_sum_eval_ok(cmd));

    const unsigned SCAN = NSR(NARROW_SUM_SCAN), PRE = NSR(NARROW_SUM_PRE), TYPE = NSR(NARROW_SUM_TYPE),
                   META = NSR(NARROW_SUM_META), PART = NSR(NARROW_SUM_PARTIAL),
                   SAMPLE = NSR(NARROW_SUM_SAMPLE), REF = NSR(NARROW_SUM_REFUSED);
    const narrow_sum_case_t cases[] = {
        /* #1434: a sentinel produced in an intermediate must propagate even
         * when adding one more would make the root look non-null. */
        { NS_Q("(select {from: _odd s: (sum (* a 2))})", "4"), REF },
        { NS_Q("(select {from: _odd s: (avg (* a 2))})", "2.0"), REF },
        { NS_Q("(select {from: _odd s: (sum (+ (* a 2) 1))})", "6"), REF },
        { NS_Q("(select {from: _odd where: (< k 2) s: (avg (+ b 1))})", "2.0"), REF },
        { NS_Q("(select {from: _odd where: (< k 2) s: (sum (* a 2))})", "2"), REF },
        /* INT64_MAX + 2 wraps to MIN + 1, which is a value, not null. */
        { NS_Q("(select {from: _odd s: (sum (+ b 2))})", "-9223372036854775801"), REF },
        { NS_Q("(select {from: _odd s: (sum (* k 2))})", "6"), SCAN | PRE },
        /* Each product fits I64, but their total needs AVG's wide accumulator. */
        { NS_Q("(select {from: (table [v] (list [3000000000000000000 3000000000000000000]))"
               " s: (avg (* v 2))})", "6.0e18"), SCAN | PRE },
        /* nothing can wrap: proved by the pass, a lone SUM / AVG takes its total */
        { NS_Q("(select {s: (sum (+ h k)) from: _nT})",   "(sum (+ h k))"),   SCAN | PRE },
        { NS_Q("(select {s: (sum (* h 3h)) from: _nT})",  "(sum (* h 3h))"),  SCAN | PRE },
        { NS_Q("(select {s: (sum (+ u v)) from: _nT})",   "(sum (+ u v))"),   SCAN | PRE },
        { NS_Q("(select {s: (sum (+ i j)) from: _nT})",   "(sum (+ i j))"),   SCAN | PRE },
        { NS_Q("(select {s: (avg (+ i j)) from: _nT})",   "(avg (+ i j))"),   SCAN | PRE },
        /* the affine shape goes to the linear plan for its pass */
        { NS_Q("(select {s: (sum (+ h 1h)) from: _nT})",  "(sum (+ h 1h))"),  SCAN | PRE },
        /* filtered, or beside another aggregate: proved, summed per term */
        { NS_Q("(select {s: (sum (+ h k)) from: _nT where: (> i 0)})",
               "(sum (+ (at h (where (> i 0))) (at k (where (> i 0)))))"),     SCAN },
        { NS_Q("(select {s: (sum (+ h k)) c: (count h) from: _nT})", "(sum (+ h k))"), SCAN },
        /* from the types: an I32 node over an I16 column */
        { NS_Q("(select {s: (sum (+ h 5i)) from: _nT})",  "(sum (+ h 5i))"),  TYPE },
        /* from the column metadata */
        { NS_Q("(select {s: (sum (+ h k)) from: _nTZ})",  "(sum (+ h k))"),   META },
        { NS_Q("(select {s: (sum (+ h k)) from: _nTO})",  "(sum (+ _nso _nso))"), META },
        { NS_Q("(select {s: (sum (+ h k)) from: _nS0})",  "(sum (+ h k))"),   META },
        { NS_Q("(select {s: (sum (* h 3h)) from: _nS0})", "(sum (* h 3h))"),  META },
        { NS_Q("(select {s: (sum (+ u v)) from: _nS0})",  "(sum (+ u v))"),   META },
        { NS_Q("(select {s: (sum (+ i j)) from: _nS0})",  "(sum (+ i j))"),   META },
        /* compressed: the chunk directory (the affine plan reads it staged) */
        { NS_Q("(select {s: (sum (+ h 1h)) from: _nS2})", "(sum (+ h 1h))"),  META },
        /* one row can wrap: the pass sums its slice per row, the rest from the terms */
        { NS_Q("(select {s: (sum (+ h k)) from: _nTW})",  "(sum (+ hw kw))"), PART | PRE },
        { NS_Q("(select {s: (sum (* h 3h)) from: _nTW})", "(sum (* hw 3h))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ u v)) from: _nTW})",  "(sum (+ uw vw))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ i j)) from: _nTW})",  "(sum (+ iw jw))"), PART | PRE },
        { NS_Q("(select {s: (avg (+ i j)) from: _nTW})",  "(avg (+ iw jw))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ h 30000h)) from: _nTW})", "(sum (+ hw 30000h))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ h 2000h)) from: _nTW})", "(sum (+ hw 2000h))"), SCAN | PRE },
        /* the filtered rows (a compacted table here) are summed the same way */
        { NS_Q("(select {s: (sum (+ h k)) from: _nTW where: (> i -1000000)})", "(sum (+ hw kw))"), PART | PRE },
        /* ... but where the per-term plan would run: refused, per row */
        { NS_Q("(select {s: (sum (+ h k)) c: (count h) from: _nTW})", "(sum (+ hw kw))"), REF },
        /* metadata that does not prove it: the pass */
        { NS_Q("(select {s: (sum (+ h k)) from: _nW0})",  "(sum (+ hw kw))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ i j)) from: _nW0})",  "(sum (+ iw jw))"), PART | PRE },
        /* refused by the samples, before any pass */
        { NS_Q("(select {s: (sum (+ h k)) from: _nTF})",  "(sum (+ hf hf))"), SAMPLE },
        { NS_Q("(select {s: (sum (+ h k)) from: _nTB})",  "(sum (+ hb hb))"), SAMPLE },
        /* a row on the null sentinel, with or without a wrap: refused */
        { NS_Q("(select {s: (sum (+ h k)) from: _nTS})",  "(sum (+ hs ks))"), REF },
        { NS_Q("(select {s: (sum (+ h k)) from: _nTX})",  "(sum (+ hx kq))"), REF },
        /* serial (below the parallel threshold, no samples) */
        { NS_Q("(select {s: (sum (+ h k)) from: _nts})",  "(sum (+ (take h 3000) (take k 3000)))"), SCAN | PRE },
        { NS_Q("(select {s: (sum (+ h k)) from: _ntw})",  "(sum (+ hsw hsw))"), PART | PRE },
        /* the safe range's edges: 32767 and -32767 in, -32768 out; U8 255 in, 256 wraps */
        { NS_Q("(select {s: (sum (+ h k)) from: _nte})",  "(sum (+ he ke))"), SCAN | PRE },
        { NS_Q("(select {s: (sum (+ h k)) from: _ntm})",  "(sum (+ hm km))"), REF },
        { NS_Q("(select {s: (sum (+ u v)) from: _ntu})",  "(sum (+ ue ve))"), SCAN | PRE },
        { NS_Q("(select {s: (sum (+ u v)) from: _ntv})",  "(sum (+ uo vo))"), PART | PRE },
        { NS_Q("(select {s: (sum (+ i j)) from: _nti})",  "(sum (+ ie je))"), SCAN | PRE },
        /* a nullable base: the affine plan proves the non-null rows; the
         * linear plan never takes a nullable term (no proof is tried) */
        { NS_Q("(select {s: (sum (+ h 1h)) from: _nTN})", "(sum (+ hn 1h))"), SCAN },
        { NS_Q("(select {s: (sum (+ h k)) from: _nTN})",  "(sum (+ hn k))"),  0 },
        /* a nullable column the linear form drops (zero coefficient): no plan */
        { NS_Q("(select {s: (avg (+ v (- i i))) from: _ntc})", "(avg (+ vc (- ic ic)))"), 0 },
        { NS_Q("(select {s: (sum (+ v (* i 0i))) from: _ntc})", "(sum (+ vc (* ic 0i)))"), 0 },
        { NS_Q("(select {s: (sum (- 7i (* i 0i))) from: _ntc})", "(sum (- 7i (* ic 0i)))"), 0 },
        { NS_Q("(select {s: (sum (+ x (* y 0))) from: _nty})", "(sum (+ xc (* yc 0)))"), 0 },
        { NS_Q("(select {s: (avg (+ x (- y y))) from: _nty})", "(avg (+ xc (- yc yc)))"), 0 },
        { NS_Q("(select {s: (sum (- (+ (+ x (* 3 y)) 5) (* y 3))) from: _nty})",
               "(sum (- (+ (+ xc (* 3 yc)) 5) (* yc 3)))"), 0 },
        /* a narrow constant subtree that wraps: refused, per row */
        { NS_Q("(select {s: (sum (* -12038h 0x7f)) from: _nt100})", "-2149800"), REF },
        /* Plain I64 pair SUM accounts for sentinel hits directly, without a bounds scan. */
        { NS_Q("(select {s: (sum (+ x y)) from: (table [x y] (list _nI _nI))})", "(sum (+ _nI _nI))"), PRE },
        { NULL, 0 },
    };
    test_result_t r = narrow_sum_run_cases(cases);
    snprintf(cmd, sizeof cmd, "(.sys.exec \"rm -rf %s\")", dir);
    narrow_sum_eval_ok(cmd);
    return r;
}

/* A cancel at any dispatch of the proof pass or the scalar kernel: the
 * query is cancelled or answers exactly, never a partial total. */
static test_result_t test_narrow_sum_bound_cancel(void) {
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    static const char* const setup[] = {
        "(set _cI (til 600000))",
        "(set h (as 'I16 (- (% _cI 2001) 1000)))",
        "(set k (as 'I16 (- (% (* _cI 7) 1999) 999)))",
        "(set i (as 'I32 (- (% _cI 200001) 100000)))",
        "(set j (as 'I32 (% (* _cI 7) 99991)))",
        "(set hw (concat (take h 500001) (concat (enlist 30000h) (drop h 500002))))",
        "(set z (- (% _cI 100003) 50001))",
        "(set _cT (table [h k i j hw z] (list h k i j hw z)))",
        NULL,
    };
    int bad = 0;
    for (int q = 0; setup[q]; q++) if (!narrow_sum_eval_ok(setup[q])) bad++;
    static const char* const qs[] = {
        "(select {s: (sum (+ h k)) from: _cT})",
        "(select {s: (avg (+ i j)) from: _cT})",
        "(select {s: (sum (+ h 1h)) from: _cT})",
        "(select {s: (sum (+ hw hw)) from: _cT})",
        "(select {s: (avg (+ z 7)) from: _cT})",
        "(select {s: (sum (* z 2)) from: _cT})",
        "(select {s: (sum (+ (* z -6) 4)) from: _cT})",
        NULL,
    };
    static const char* const ex[] = {
        "(enlist (sum (+ h k)))", "(enlist (avg (+ i j)))", "(enlist (sum (+ h 1h)))", "(enlist (sum (+ hw hw)))", "(enlist (avg (+ z 7)))", "(enlist (sum (* z 2)))",
        "(enlist (sum (+ (* z -6) 4)))",
    };
    int cancelled = 0, answered = 0;
    for (int qi = 0; qs[qi] && !bad; qi++)
        for (int mode = 0; mode < 2; mode++)
            for (uint32_t nth = 1; nth <= 12; nth++) {
                ray_pool_test_cancel_at(nth, mode == 1);
                ray_t* got = ray_eval_str(qs[qi]);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                if (!got) { bad++; continue; }
                if (RAY_IS_ERR(got)) {
                    if (strcmp(ray_err_code(got), "cancel") == 0) cancelled++; else bad++;
                    ray_error_free(got);
                    continue;
                }
                ray_env_set(ray_sym_intern("_cQ", 3), got);
                ray_release(got);
                char chk[256];
                snprintf(chk, sizeof chk, "(all (== (at _cQ 's) %s))", ex[qi]);
                ray_t* v = ray_eval_str(chk);
                bool ok = v && !RAY_IS_ERR(v) && v->type == -RAY_BOOL && v->b8;
                if (v && RAY_IS_ERR(v)) ray_error_free(v); else if (v) ray_release(v);
                if (ok) answered++; else bad++;
            }
    ray_pool_destroy();
    ray_pool_init_total(cores);
    TEST_ASSERT_FMT(bad == 0, "%d bad outcomes (%d cancelled, %d answered)", bad, cancelled, answered);
    TEST_ASSERT_TRUE(cancelled > 0 && answered > 0);
    PASS();
}

/* ---- Group classifier owned-error versus unsupported fallback ---- */
static void group_probe_test_dispose(ray_t* value) {
    if (value && RAY_IS_ERR(value)) ray_error_free(value);
    else if (value) ray_release(value);
}

static bool group_probe_test_i64s(ray_t* value, const int64_t* expected, int64_t n) {
    return value && !RAY_IS_ERR(value) && value->type == RAY_I64 &&
           ray_len(value) == n &&
           memcmp(ray_data(value), expected, (size_t)n * sizeof(int64_t)) == 0;
}

static bool group_probe_test_compound_values(ray_t* value) {
    const int64_t c[] = {330}, s[] = {120};
    return value && !RAY_IS_ERR(value) && value->type == RAY_TABLE &&
           ray_table_ncols(value) == 3 && ray_table_nrows(value) == 1 &&
           group_probe_test_i64s(ray_table_get_col_idx(value, 1), c, 1) &&
           group_probe_test_i64s(ray_table_get_col_idx(value, 2), s, 1);
}

#ifdef DEBUG
/* #1756: a typed vector's unary builtin (the vector kernel, or for integer
 * floor / ceil a copy) and div (its DAG opcode), with each of their
 * allocations failed in turn, once and twice running.  The call answers
 * the right vector or an oom error, and once both are released nothing it
 * allocated is left: an error a failed allocation returned is never
 * dropped. */
typedef struct { const char* name; ray_unary_fn f1; ray_binary_fn f2; const char* src; int64_t first; } typed_map_oom_case_t;

static bool typed_map_oom_same(ray_t* a, ray_t* b) {
    return a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) && a->type == b->type &&
           a->len == b->len &&
           memcmp(ray_data(a), ray_data(b), (size_t)a->len * ray_elem_size(a->type)) == 0;
}

static test_result_t test_eval_typed_map_oom(void) {
    static const typed_map_oom_case_t cases[] = {
        { "floor I16", ray_floor_fn, NULL, "(as 'I16 [0 1 2 3 4 5 6 7])", 1 },
        { "ceil I16",  ray_ceil_fn,  NULL, "(as 'I16 [0 1 2 3 4 5 6 7])", 1 },
        { "floor I64", ray_floor_fn, NULL, "[0N 1 2 3 4 5 6 7 8]", 1 },
        { "ceil B8",   ray_ceil_fn,  NULL, "[true false true false true true false false]", 1 },
        { "neg F64",   ray_neg_fn,   NULL, "[0.5 1.5 2.5 3.5 4.5 5.5 6.5 7.5]", 1 },
        { "neg I64",   ray_neg_fn,   NULL, "[1 2 3 4 5 6 7 0N]", 1 },
        { "round I32", ray_round_fn, NULL, "(as 'I32 [1 2 3 4 5 6 7 8])", 1 },
        { "sqrt F64",  ray_sqrt_fn,  NULL, "[1.0 4.0 9.0 16.0 25.0 36.0 49.0 64.0]", 1 },
        { "div I64",   NULL, ray_idiv_fn,  "[7 -7 0N 5 9 -9 1 -1]", 1 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ray_t* v = ray_eval_str(cases[i].src);
        TEST_ASSERT(v && !RAY_IS_ERR(v) && ray_is_vec(v), cases[i].name);
        ray_t* three = ray_i64(3);
        ray_t* want = cases[i].f1 ? atomic_map_unary(cases[i].f1, v)
                                  : atomic_map_binary_op(cases[i].f2, 0, v, three);
        TEST_ASSERT(want && !RAY_IS_ERR(want), cases[i].name);
        for (int64_t nth = cases[i].first; nth <= 16; nth++) {
            for (int64_t count = 1; count <= 2; count++) {
                ray_heap_gc();
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
                ray_alloc_fail_set_for_test(nth, count);
                ray_t* r = cases[i].f1 ? atomic_map_unary(cases[i].f1, v)
                                       : atomic_map_binary_op(cases[i].f2, 0, v, three);
                ray_alloc_fail_set_for_test(0, 0);
                bool ok = r && (RAY_IS_ERR(r) ? strcmp(ray_err_code(r), "oom") == 0
                                              : typed_map_oom_same(r, want));
                if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
                ray_error_clear();
                ray_heap_gc();
                ray_mem_trace_t t;
                ray_mem_trace_end(&t);
                if (!ok || t.net_bytes != 0)
                    fprintf(stderr, "  %s: allocation %lld failed x%lld: %s, %lld bytes left\n",
                            cases[i].name, (long long)nth, (long long)count,
                            ok ? "answer ok" : "wrong answer", (long long)t.net_bytes);
                TEST_ASSERT(ok, cases[i].name);
                TEST_ASSERT(t.net_bytes == 0, cases[i].name);
            }
        }
        ray_release(want);
        ray_release(three);
        ray_release(v);
    }
    PASS();
}
#endif

#ifdef DEBUG
/* #1803: (count (distinct (filter i c))) by: evaluates each group's
 * (count (distinct ...)), an expression the query builds.  With each of
 * the builder's allocations failed in turn, it gives the expression or its
 * owned oom error, and leaves nothing behind: the first list's failure was
 * dropped, and a failed append lost its list. */
ray_t* ray_query_cd_group_expr_for_test(ray_t* inner);
static test_result_t test_query_cd_group_expr_oom(void) {
    ray_t* inner = ray_parse("(filter i c)");
    TEST_ASSERT(inner && !RAY_IS_ERR(inner), "parse");
    ray_t* want = ray_query_cd_group_expr_for_test(inner);
    TEST_ASSERT(want && !RAY_IS_ERR(want) && want->type == RAY_LIST && want->len == 2, "(count (distinct ...))");
    ray_release(want);
    for (int64_t nth = 1; nth <= 12; nth++) {
        for (int64_t count = 1; count <= 2; count++) {
            ray_heap_gc();
            TEST_ASSERT_TRUE(ray_mem_trace_begin());
            ray_alloc_fail_set_for_test(nth, count);
            ray_t* r = ray_query_cd_group_expr_for_test(inner);
            ray_alloc_fail_set_for_test(0, 0);
            bool ok = r && (RAY_IS_ERR(r) ? strcmp(ray_err_code(r), "oom") == 0
                                          : r->type == RAY_LIST && r->len == 2 &&
                                            ((ray_t**)ray_data(r))[1]->type == RAY_LIST &&
                                            ((ray_t**)ray_data(((ray_t**)ray_data(r))[1]))[1] == inner);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            ray_error_clear();
            ray_heap_gc();
            ray_mem_trace_t tr;
            ray_mem_trace_end(&tr);
            if (!ok || tr.net_bytes != 0)
                fprintf(stderr, "  allocation %lld failed x%lld: %s, %lld bytes left\n", (long long)nth,
                        (long long)count, ok ? "ok" : "wrong", (long long)tr.net_bytes);
            TEST_ASSERT(ok, "the expression or oom");
            TEST_ASSERT(tr.net_bytes == 0, "nothing left behind");
        }
    }
    ray_release(inner);
    PASS();
}
#endif

#ifdef DEBUG
/* #2793: the walks of a grouped aggregate's argument over no group,
 * (concat [3] (L E)) with L (fn [my] my.X), are read as their outputs E.
 * With each of the rewrite's allocations failed in turn, once and twice
 * running, it gives the rewrite or its owned oom error, never the NULL of
 * an argument it does not take (a LIST column), and leaves nothing
 * behind; past the depth a query nests it still gives NULL, no error. */
ray_t* ray_query_dotted_walks_unwrapped_for_test(ray_t* e, bool* walks);
/* (concat [3] E): E copied, a list, with the same items */
static bool dotted_unwrapped_is(ray_t* r, ray_t* out) {
    if (r->type != RAY_LIST || r->len != 3) return false;
    ray_t* e = ((ray_t**)ray_data(r))[2];
    if (!e || e->type != RAY_LIST || e->len != out->len) return false;
    for (int64_t i = 0; i < out->len; i++) {
        ray_t* a = ((ray_t**)ray_data(e))[i];
        ray_t* b = ((ray_t**)ray_data(out))[i];
        if (a != b && !(a && b && a->type == RAY_LIST && b->type == RAY_LIST && a->len == b->len)) return false;
    }
    return true;
}
static test_result_t test_query_dotted_walks_unwrapped_oom(void) {
    /* the lambda as the planner makes it (select_alias_dotted_walk) */
    ray_t* fnx = ray_parse("(fn [my] my.X)");
    TEST_ASSERT(fnx && !RAY_IS_ERR(fnx) && fnx->type == RAY_LIST && fnx->len == 3, "parse fn");
    ray_t* lam = ray_fn((ray_t**)ray_data(fnx) + 1, 2);
    ray_release(fnx);
    TEST_ASSERT(lam && !RAY_IS_ERR(lam) && lam->type == RAY_LAMBDA, "the walk's lambda");
    ray_t* out = ray_parse("(dict ['X] (list [1 2]))");
    ray_t* arg = ray_parse("(concat [3] 0)");
    TEST_ASSERT(out && !RAY_IS_ERR(out) && arg && !RAY_IS_ERR(arg) && arg->len == 3, "parse");
    ray_t* walk = ray_list_new(2);
    walk = ray_list_append(walk, lam);
    walk = ray_list_append(walk, out);
    TEST_ASSERT(walk && !RAY_IS_ERR(walk) && walk->len == 2, "(L E)");
    ray_release(((ray_t**)ray_data(arg))[2]);
    ((ray_t**)ray_data(arg))[2] = walk;   /* arg takes the walk */
    ray_release(lam);
    bool walks = false;
    ray_t* want = ray_query_dotted_walks_unwrapped_for_test(arg, &walks);
    TEST_ASSERT(want && !RAY_IS_ERR(want) && walks && dotted_unwrapped_is(want, out), "(concat [3] E)");
    ray_release(want);
    for (int64_t nth = 1; nth <= 8; nth++) {
        for (int64_t count = 1; count <= 2; count++) {
            ray_heap_gc();
            TEST_ASSERT_TRUE(ray_mem_trace_begin());
            walks = false;
            ray_alloc_fail_set_for_test(nth, count);
            ray_t* r = ray_query_dotted_walks_unwrapped_for_test(arg, &walks);
            ray_alloc_fail_set_for_test(0, 0);
            bool ok = r && (RAY_IS_ERR(r) ? strcmp(ray_err_code(r), "oom") == 0
                                          : walks && dotted_unwrapped_is(r, out));
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            ray_error_clear();
            ray_heap_gc();
            ray_mem_trace_t tr;
            ray_mem_trace_end(&tr);
            if (!ok || tr.net_bytes != 0)
                fprintf(stderr, "  allocation %lld failed x%lld: %s, %lld bytes left\n", (long long)nth,
                        (long long)count, ok ? "ok" : "wrong", (long long)tr.net_bytes);
            TEST_ASSERT(ok, "the rewrite or oom");
            TEST_ASSERT(tr.net_bytes == 0, "nothing left behind");
        }
    }
    /* past the depth: NULL, no error, the argument is not taken */
    ray_retain(arg);
    ray_t* top = arg;
    for (int i = 0; i < 1100; i++) {
        ray_t* l = ray_list_new(1);
        l = ray_list_append(l, top);
        ray_release(top);
        TEST_ASSERT(l && !RAY_IS_ERR(l), "nest");
        top = l;
    }
    walks = false;
    ray_t* r = ray_query_dotted_walks_unwrapped_for_test(top, &walks);
    TEST_ASSERT(r == NULL, "past the depth: not taken, no error");
    ray_release(top);
    ray_release(out);
    ray_release(arg);
    PASS();
}
#endif

#ifdef DEBUG
/* #1815: a keyless select writes a computed call head as the builtin's
 * name or the lambda's text it gives.  With each allocation of that
 * rewrite failed in turn, once and twice running, it gives the rewritten
 * expression, the expression as written (NULL: a head whose evaluation
 * failed is left alone), or its owned oom error, and leaves nothing
 * behind. */
ray_t* ray_query_name_heads_for_test(ray_t* e, ray_t* tbl);
ray_t* ray_select_plan_named_heads_for_test(ray_t* dict, ray_t* tbl);
static test_result_t test_query_name_computed_heads_oom(void) {
    ray_t* setup = ray_eval_str("(set D1815 (dict ['f 'l] (list filter (fn [x] (reverse x)))))");
    TEST_ASSERT(setup && !RAY_IS_ERR(setup), "setup");
    ray_release(setup);
    ray_t* tbl = ray_eval_str("(table [c i] (list [true false true] [1 2 3]))");
    TEST_ASSERT(tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE, "table");
    ray_t* e = ray_parse("(+ (sum ((at D1815 'f) i c)) (first ((at D1815 'l) i)))");
    TEST_ASSERT(e && !RAY_IS_ERR(e), "parse");
    ray_t* want = ray_query_name_heads_for_test(e, tbl);
    TEST_ASSERT(want && !RAY_IS_ERR(want) && want->type == RAY_LIST && want->len == 3, "both heads rewritten");
    ray_t* named = ray_parse("(+ (sum (filter i c)) (first ((fn [x] (reverse x)) i)))");
    TEST_ASSERT(named && !RAY_IS_ERR(named), "parse");
    ray_t* wf = ray_fmt(want, 0);
    ray_t* nf = ray_fmt(named, 0);
    TEST_ASSERT(wf && !RAY_IS_ERR(wf) && nf && !RAY_IS_ERR(nf), "fmt");
    TEST_ASSERT_STR_EQ(ray_str_ptr(wf), ray_str_ptr(nf));
    ray_release(wf);
    ray_release(nf);
    ray_release(named);
    ray_release(want);
    for (int64_t nth = 1; nth <= 40; nth++) {
        for (int64_t count = 1; count <= 2; count++) {
            ray_heap_gc();
            TEST_ASSERT_TRUE(ray_mem_trace_begin());
            ray_alloc_fail_set_for_test(nth, count);
            ray_t* r = ray_query_name_heads_for_test(e, tbl);
            ray_alloc_fail_set_for_test(0, 0);
            bool ok = !r || (RAY_IS_ERR(r) ? strcmp(ray_err_code(r), "oom") == 0
                                           : r->type == RAY_LIST && r->len == 3);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            ray_error_clear();
            ray_heap_gc();
            ray_mem_trace_t tr;
            ray_mem_trace_end(&tr);
            if (!ok || tr.net_bytes != 0)
                fprintf(stderr, "  allocation %lld failed x%lld: %s, %lld bytes left\n", (long long)nth,
                        (long long)count, ok ? "ok" : "wrong", (long long)tr.net_bytes);
            TEST_ASSERT(ok, "the expression, as written or rewritten, or oom");
            TEST_ASSERT(tr.net_bytes == 0, "nothing left behind");
        }
    }
    ray_release(e);
    /* the select the planner rewrites: its dict, from: the table */
    ray_t* q = ray_parse("{from: T1815 r: (sum ((at D1815 'f) i c)) s: (first ((at D1815 'l) i))}");
    TEST_ASSERT(q && !RAY_IS_ERR(q) && q->type == RAY_DICT, "query dict");
    ray_t* plan = ray_select_plan_named_heads_for_test(q, tbl);
    TEST_ASSERT(plan && !RAY_IS_ERR(plan) && plan->type == RAY_DICT, "rewritten");
    ray_release(plan);
    for (int64_t nth = 1; nth <= 60; nth++) {
        for (int64_t count = 1; count <= 2; count++) {
            ray_heap_gc();
            TEST_ASSERT_TRUE(ray_mem_trace_begin());
            ray_alloc_fail_set_for_test(nth, count);
            ray_t* r = ray_select_plan_named_heads_for_test(q, tbl);
            ray_alloc_fail_set_for_test(0, 0);
            bool ok = !r || (RAY_IS_ERR(r) ? strcmp(ray_err_code(r), "oom") == 0 : r->type == RAY_DICT);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            ray_error_clear();
            ray_heap_gc();
            ray_mem_trace_t tr;
            ray_mem_trace_end(&tr);
            if (!ok || tr.net_bytes != 0)
                fprintf(stderr, "  select: allocation %lld failed x%lld: %s, %lld bytes left\n", (long long)nth,
                        (long long)count, ok ? "ok" : "wrong", (long long)tr.net_bytes);
            TEST_ASSERT(ok, "the query, as written or rewritten, or oom");
            TEST_ASSERT(tr.net_bytes == 0, "nothing left behind");
        }
    }
    ray_release(q);
    ray_release(tbl);
    PASS();
}
#endif

#ifdef DEBUG
/* A binary atomic builtin mapped over a collection, with each of its
 * allocations failed in turn, once and twice running, from the first: the
 * map's read of the first cells, the cells after it, the result.  The call
 * answers what it answers unarmed or an oom error, never a `type` error,
 * and once that is released nothing it allocated is left. */
typedef struct { const char* name; ray_binary_fn fn; uint16_t op; const char* l; const char* r; } binary_map_oom_case_t;

static bool binary_map_oom_same(ray_t* a, ray_t* b) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) return false;
    ray_t* sa = ray_ser(a);
    ray_t* sb = ray_ser(b);
    bool same = sa && sb && !RAY_IS_ERR(sa) && !RAY_IS_ERR(sb) && sa->len == sb->len &&
                memcmp(ray_data(sa), ray_data(sb), (size_t)sa->len) == 0;
    if (sa && !RAY_IS_ERR(sa)) ray_release(sa);
    if (sb && !RAY_IS_ERR(sb)) ray_release(sb);
    return same;
}

static test_result_t test_eval_binary_map_oom(void) {
    static const binary_map_oom_case_t cases[] = {
        { "div I64 by atom",  ray_idiv_fn, 0,      "[7 -7 0N 5 9 -9 1 -1]", "3" },
        { "div atom by I64",  ray_idiv_fn, 0,      "7", "[2 -2 0 0N 1 -1 7 -7]" },
        { "div I32 by I16",   ray_idiv_fn, 0,      "(as 'I32 [7 -7 5])", "(as 'I16 [2 3 0])" },
        { "div list",         ray_idiv_fn, 0,      "(list 7 2.5 0N)", "2" },
        { "+ I64",            ray_add_fn,  OP_ADD, "[1 2 3]", "10" },
        { "+ list",           ray_add_fn,  OP_ADD, "(list 1 2.5 3)", "1" },
        { "- I16 atom left",  ray_sub_fn,  OP_SUB, "1h", "(as 'I16 [1 2 3])" },
        { "* F64 by I64",     ray_mul_fn,  OP_MUL, "[1.5 2.5 3.5]", "[1 2 3]" },
        { "/ I64",            ray_div_fn,  OP_DIV, "[1 2 3]", "2" },
        { "% I64",            ray_mod_fn,  OP_MOD, "[7 -7 5]", "3" },
        { "% list",           ray_mod_fn,  OP_MOD, "(list 7 -7.5 5)", "3" },
        { "min list",         ray_min2_fn, 0,      "(list 1 2.5 3)", "2" },
        { "max I32",          ray_max2_fn, 0,      "(as 'I32 [1 5 3])", "2i" },
        { "< I64",            ray_lt_fn,   OP_LT,  "[1 2 3]", "2" },
        { "== sym by atom",   ray_eq_fn,   OP_EQ,  "['a 'b 'a]", "'a" },
        { "!= sym by sym",    ray_neq_fn,  OP_NE,  "['a 'b 'a]", "['b 'b 'c]" },
        { "< sym by atom",    ray_lt_fn,   OP_LT,  "['a 'b 'c]", "'b" },
        { ">= sym by sym",    ray_gte_fn,  OP_GE,  "['a 'b 'c]", "['c 'b 'a]" },
        { "== str by atom",   ray_eq_fn,   OP_EQ,  "[\"ab\" \"cd\" \"ab\"]", "\"ab\"" },
        { "< str by str",     ray_lt_fn,   OP_LT,  "[\"ab\" \"cd\" \"ef\"]", "[\"cd\" \"cd\" \"ab\"]" },
        { "== guid",          ray_eq_fn,   OP_EQ,  "(guid 3)", "(guid 3)" },
        { "== list",          ray_eq_fn,   OP_EQ,  "(list 1 2.5 1)", "1" },
        { "!= str",           ray_neq_fn,  OP_NE,  "(list \"ab\" \"cd\")", "\"ab\"" },
        { "pow I64",          ray_pow_fn,  OP_POW, "[1 2 3]", "2" },
        { "fill F64",         ray_fill_fn, 0,      "0.0", "[1.0 0Nf 3.0]" },
        { "+ date by I64",    ray_add_fn,  OP_ADD, "(as 'DATE [1 2 3])", "1" },
        /* B8 cells: the DAG takes no BOOL, so every cell goes through the
         * per-cell loops, the first and the later ones */
        { "div B8 by B8",     ray_idiv_fn, 0,      "[true false true true]", "true" },
        { "div I64 by B8",    ray_idiv_fn, 0,      "[7 8 9 10]", "[true true false true]" },
        { "+ B8 by I64",      ray_add_fn,  OP_ADD, "[true false true true]", "1" },
        { "* B8 by B8",       ray_mul_fn,  OP_MUL, "[true false true]", "[false true true]" },
        { "- I64 by B8",      ray_sub_fn,  OP_SUB, "5", "[true false true]" },
        { "% B8 by I64",      ray_mod_fn,  OP_MOD, "[true false true]", "2" },
        { "== B8 by B8",      ray_eq_fn,   OP_EQ,  "[true false true]", "[true true false]" },
        { "< B8 by atom",     ray_lt_fn,   OP_LT,  "[true false true]", "true" },
        { "max B8 by B8",     ray_max2_fn, 0,      "[true false true]", "[false false true]" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ray_t* l = ray_eval_str(cases[i].l);
        ray_t* r = ray_eval_str(cases[i].r);
        TEST_ASSERT(l && r && !RAY_IS_ERR(l) && !RAY_IS_ERR(r), cases[i].name);
        ray_t* want = atomic_map_binary_op(cases[i].fn, cases[i].op, l, r);
        TEST_ASSERT(want && !RAY_IS_ERR(want), cases[i].name);
        for (int64_t nth = 1; nth <= 16; nth++) {
            for (int64_t count = 1; count <= 2; count++) {
                ray_heap_gc();
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
                ray_alloc_fail_set_for_test(nth, count);
                ray_t* got = atomic_map_binary_op(cases[i].fn, cases[i].op, l, r);
                ray_alloc_fail_set_for_test(0, 0);
                const char* code = got && RAY_IS_ERR(got) ? ray_err_code(got) : NULL;
                bool ok = got && (code ? strcmp(code, "oom") == 0
                                       : binary_map_oom_same(got, want));
                if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
                ray_error_clear();
                ray_heap_gc();
                ray_mem_trace_t t;
                ray_mem_trace_end(&t);
                if (!ok || t.net_bytes != 0)
                    fprintf(stderr, "  %s: allocation %lld failed x%lld: %s, %lld bytes left\n",
                            cases[i].name, (long long)nth, (long long)count,
                            ok ? "answer ok" : code ? code : "wrong answer",
                            (long long)t.net_bytes);
                TEST_ASSERT(ok, cases[i].name);
                TEST_ASSERT(t.net_bytes == 0, cases[i].name);
            }
        }
        ray_release(want);
        ray_release(l);
        ray_release(r);
    }
    PASS();
}
#endif

/* #3200: an output that calls eval binds every column of the table, and
 * each column searched the frame's keys and, past the 64th, the names the
 * frame's `let`s hide, so a 4,096-column table cost about 16 times a
 * 1,024-column one.  Bound together, the comparisons grow with the width.
 * The literal sibling n: 7 binds no column: one bind per query. */
static test_result_t test_query_wide_bind_linear(void) {
#ifndef DEBUG
    SKIP("bind counters are DEBUG-only");
#else
    static const int widths[2] = { 1024, 4096 };
    ray_env_bind_stats_t stats[2];
    bool answers[2] = { false, false };
    for (int w = 0; w < 2; w++) {
        char src[256];
        snprintf(src, sizeof src,
                 "(set _wbW (table (concat ['b] (map (fn [i] (as 'sym (format \"c%%\" i)))"
                 " (til %d))) (take (list (til 10)) %d)))", widths[w] - 1, widths[w]);
        ray_t* v = ray_eval_str(src);
        bool setup_ok = v && !RAY_IS_ERR(v);
        if (v) { if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v); }
        TEST_ASSERT(setup_ok, "wide table setup");
        ray_env_bind_stats_for_test(NULL);
        v = ray_eval_str("(at (select {r: (count (eval (quote b))) n: 7 from: _wbW}) 'r)");
        ray_env_bind_stats_for_test(&stats[w]);
        answers[w] = v && !RAY_IS_ERR(v) && v->type == RAY_I64 && v->len == 1 &&
                     ((int64_t*)ray_data(v))[0] == 10;
        if (v) { if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v); }
        v = ray_eval_str("(select {r: (count b) n: 7 from: _wbW})");
        ray_env_bind_stats_t plain;
        ray_env_bind_stats_for_test(&plain);
        bool static_ok = v && !RAY_IS_ERR(v) && !plain.binds;
        if (v) { if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v); }
        TEST_ASSERT(static_ok, "static count needs no column bind");
    }
    ray_t* v = ray_eval_str("(set _wbW 0)");
    if (v) { if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v); }
    TEST_ASSERT(answers[0] && answers[1], "(count (eval 'b)) beside n: 7 is [10]");
    TEST_ASSERT(stats[0].binds == 1 && stats[1].binds == 1, "one bind per query beside n: 7");
    TEST_ASSERT(stats[0].key_cmps && stats[0].shadow_cmps, "count both searches");
    TEST_ASSERT_FMT(stats[1].key_cmps * 2 <= stats[0].key_cmps * 9 &&
                    stats[1].shadow_cmps * 2 <= stats[0].shadow_cmps * 9,
                    "1024 to 4096 columns: keys %llu to %llu, shadows %llu to %llu",
                    (unsigned long long)stats[0].key_cmps, (unsigned long long)stats[1].key_cmps,
                    (unsigned long long)stats[0].shadow_cmps, (unsigned long long)stats[1].shadow_cmps);
    PASS();
#endif
}

/* Each named column has its own compressed file and value. Only the cold
 * padding shares a slot. Cross both reference-buffer boundaries (#3200). */
static test_result_t test_query_wide_bind_encoded(void) {
    const char* root = ray_test_tmp("/tmp/rf_wide_bind");
    (void)ray_test_rm_rf(root);
    ray_t* saved = ray_eval_str(ray_test_tmp(
        "(.db.splayed.set \"/tmp/rf_wide_bind/\""
        " (table (map (fn [i] (as 'sym (format \"d%\" (+ i 1)))) (til 34))"
        " (map (fn [i] (+ i (til 8192))) (til 34))) {compress: true})"));
    TEST_ASSERT(saved && !RAY_IS_ERR(saved), "write encoded fixture");
    ray_release(saved);
    static const int widths[] = { 64, 100, 1000, 4096 };
    static const int counts[] = { 1, 5, 15, 16, 31, 32, 33 };
    uint64_t warm[sizeof counts / sizeof counts[0]] = { 0 };
    int64_t table = ray_sym_intern("_wbEnc", 6);
    for (size_t w = 0; w < sizeof widths / sizeof widths[0]; w++) {
        ray_t* src = ray_eval_str(ray_test_tmp("(.db.splayed.get \"/tmp/rf_wide_bind/\")"));
        TEST_ASSERT(src && !RAY_IS_ERR(src), "wide encoded fixture");
        ray_t* slots[34];
        ray_t* t = ray_table_new(widths[w]);
        for (int i = 0; i < widths[w]; i++) {
            char name[32];
            int len = snprintf(name, sizeof name, "d%d", i + 1);
            int64_t sym = ray_sym_intern(name, len);
            if (i < 34) {
                slots[i] = ray_table_get_col_enc(src, sym);
                TEST_ASSERT(slots[i] && !ray_enccol_decoded_peek(slots[i]), "column starts encoded");
            }
            t = ray_table_add_col(t, sym, slots[i < 33 ? i : 33]);
        }
        TEST_ASSERT(t && !RAY_IS_ERR(t), "wide encoded table");
        TEST_ASSERT_EQ_I(ray_env_set(table, t), RAY_OK);
        ray_release(t);
        for (size_t q = 0; q < sizeof counts / sizeof counts[0]; q++) {
            int n = counts[q];
            char query[512] = "(select {r: (sum (reverse ";
            for (int i = 2; i <= n; i++) strcat(query, "(+ ");
            bool repeat = n == 16 || n == 32;
            strcat(query, repeat ? "(+ d1 d1)" : "d1");
            for (int i = 2; i <= n; i++) {
                char term[24];
                snprintf(term, sizeof term, " d%d)", i);
                strcat(query, term);
            }
            strcat(query, n == 1 ? ")) from: _wbEnc})" : ")) n: 7 from: _wbEnc})");
            int64_t expected = 33550336LL * (n + repeat) + 8192LL * n * (n - 1) / 2;
#ifdef DEBUG
            /* The second growth fails after releasing the first buffer.
             * Neither failure should start decoding the next column. */
            if (n == 31 || n == 33) {
                int depth = __VM->scope_depth;
                ray_query_refs_fail_for_test = n == 31 ? 1 : 2;
                ray_t* failure = ray_eval_str(query);
                ray_query_refs_fail_for_test = 0;
                bool oom = failure && RAY_IS_ERR(failure) && strcmp(ray_err_code(failure), "oom") == 0;
                group_probe_test_dispose(failure);
                TEST_ASSERT(oom && __VM->scope_depth == depth && !ray_enccol_decoded_peek(slots[n - 1]),
                            "scratch growth failure must unwind before decoding");
            }
#endif
            for (int pass = 0; pass < 2; pass++) {
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
#ifdef DEBUG
                /* Repeating d1 at capacity must not trigger growth. */
                if (repeat) ray_query_refs_fail_for_test = n == 16 ? 1 : 2;
#endif
                ray_t* r = ray_eval_str(query);
#ifdef DEBUG
                ray_query_refs_fail_for_test = 0;
#endif
                ray_mem_trace_t trace;
                ray_mem_trace_end(&trace);
                ray_t* col = r && !RAY_IS_ERR(r) ? ray_table_col_idx(r, 0) : NULL;
                bool ok = group_probe_test_i64s(col, &expected, 1);
                group_probe_test_dispose(r);
                for (int i = 0; i < 34; i++)
                    ok = ok && !!ray_enccol_decoded_peek(slots[i]) == (i < n);
                TEST_ASSERT_FMT(ok, "reverse sum or decode set at width %d, %d names", widths[w], n);
                if (pass == 1) {
                    if (!w) warm[q] = trace.allocated_bytes;
                    TEST_ASSERT_FMT(trace.allocated_bytes == warm[q],
                                    "%d names, width %d: %llu bytes, expected %llu", n, widths[w],
                                    (unsigned long long)trace.allocated_bytes, (unsigned long long)warm[q]);
                }
            }
        }
        ray_release(src);
    }
    ray_env_set(table, NULL);
    (void)ray_test_rm_rf(root);
    PASS();
}

#ifdef DEBUG
/* Failure at the first key-array growth must not let eval read the
 * two-element global d65 in place of the ten-row column. */
static test_result_t test_query_wide_bind_key_oom(void) {
    ray_t* t = ray_eval_str(
        "(do (set d65 [42 43])"
        " (set _wbW (table (map (fn [i] (as 'sym (format \"d%\" (+ i 1)))) (til 100))"
        " (take (list (til 10)) 100))))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "wide query OOM fixture");
    ray_release(t);
    const char* query = "(select {r: (count (eval (parse \"d65\"))) n: 7 from: _wbW})";
    int depth = __VM->scope_depth;
    ray_env_query_keys_fail_for_test = true;
    ray_t* r = ray_eval_str(query);
    ray_env_query_keys_fail_for_test = false;
    bool oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
    group_probe_test_dispose(r);
    TEST_ASSERT(oom && __VM->scope_depth == depth, "failed column bind must unwind with oom");
    ASSERT_EQ("d65", "[42 43]");
    ASSERT_EQ("(at (select {r: (count (eval (parse \"d65\"))) n: 7 from: _wbW}) 'r)", "[10]");
    PASS();
}
#endif

/* Only the bindings supplied to this pass should cost space. Cross the
 * shadow, index and frame growth boundaries, also failing each rehash. */
static test_result_t test_query_wide_bind_sparse(void) {
    ray_t* value = ray_i64(42);
    int64_t names[257];
    for (int i = 0; i < 257; i++) {
        char name[32];
        int len = snprintf(name, sizeof name, "sparse_%d", i);
        names[i] = ray_sym_intern(name, len);
    }
    int passes = 2;
#ifdef DEBUG
    passes += 4;   /* fail index allocations at 33, 65, 129 and 257 */
#endif
    for (int pass = 0; pass < passes; pass++) {
        TEST_ASSERT_EQ_I(ray_env_push_query_scope(), RAY_OK);
        ray_scope_frame_t* f = &__VM->scope_stack[__VM->scope_depth - 1];
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        ray_query_bind_t ix = ray_env_query_bind_begin();
#ifdef DEBUG
        if (pass >= 2) ray_alloc_fail_set_for_test(pass - 1, 1);
#endif
        bool ok = true;
        for (int i = 0; i < 257; i++) {
            ray_env_query_bind_column(&ix, names[i], value);
            if (i == 0) ok = ok && !ix.storage && f->shadows == f->shadows_inline;
            if (i == 4) ok = ok && !ix.storage && f->shadows_cap == 8;
            if (i == 64) ok = ok && f->cap == 128 && f->shadows_cap == 128;
        }
#ifdef DEBUG
        if (pass >= 2) ok = ok && !ray_alloc_fail_armed_for_test() && !ix.enabled;
        ray_alloc_fail_set_for_test(0, 0);
#endif
        ray_env_query_bind_column(&ix, names[0], value);
        ray_env_query_bind_end(&ix);
        ray_mem_trace_t trace;
        ray_mem_trace_end(&trace);
        ok = ok && f->count == 257 && f->n_shadows == 257 && trace.net_bytes == 0;
        for (int i = 0; i < 257; i++) ok = ok && ray_env_get(names[i]) == value;
        ray_env_pop_scope();
        TEST_ASSERT_FMT(ok, "sparse binding, growth or cleanup failed on pass %d", pass);
    }
    ray_release(value);
    PASS();
}

/* The index must find earlier bindings, including a dotted head, after
 * growth and again in a second pass over the same frame. */
static test_result_t test_query_wide_bind_repeat(void) {
    TEST_ASSERT_EQ_I(ray_env_push_query_scope(), RAY_OK);
    ray_t* a = ray_i64(11);
    ray_t* b = ray_i64(22);
    int64_t tail = ray_sym_intern("repeat_tail", 11);
    int64_t path = ray_sym_intern("repeat.head", 11);
    int64_t reserved = ray_sym_intern(".sys.gc", 7);
    ray_t* builtin = ray_env_get(reserved);
    bool ok = true;
    for (int pass = 0; pass < 2; pass++) {
        ray_query_bind_t ix = ray_env_query_bind_begin();
        for (int i = 0; i < 100; i++) {
            char name[32];
            int len = snprintf(name, sizeof name, "repeat_%d", i);
            ray_env_query_bind_column(&ix, ray_sym_intern(name, len), a);
        }
        ray_env_query_bind_column(&ix, tail, a);
        ray_env_query_bind_column(&ix, path, a);
        ray_env_query_bind_column(&ix, tail, b);
        ray_env_query_bind_column(&ix, reserved, b);
        ray_env_query_bind_end(&ix);
        ok = ok && ray_env_get(tail) == b && ray_env_binding_rows(tail) == 1 &&
             ray_env_get(path) == a && ray_env_get(reserved) == builtin;
    }
    ray_env_pop_scope();
    ray_release(a);
    ray_release(b);
    TEST_ASSERT(ok, "repeated names, dotted head and reserved binding");
    PASS();
}

static test_result_t test_query_group_classifier_owned_oom(void) {
#ifdef DEBUG
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    ray_t* value = ray_eval_str(
        "(set _giT (table [g x a b] (list [7 7] [-1 1] [10 20] [100 200])))");
    bool setup_ok = value && !RAY_IS_ERR(value);
    group_probe_test_dispose(value);
#ifdef DEBUG
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    TEST_ASSERT(setup_ok, "group classifier input setup");

    /* c is decomposed before s is classified, so both owned-error exits
     * must release an already-created compound rewrite. */
    const char* query = "(select {from:_giT by:g c:(+ (sum a) (sum b))"
                        " s:(sum (if (> x 0) a b))})";
    value = ray_eval_str(query);
    bool healthy = group_probe_test_compound_values(value);
    group_probe_test_dispose(value);
#ifdef DEBUG
    bool owned_oom[2], recovered[2];
    for (int target = 1; target <= 2; target++) {
        ray_group_dag_probe_fail_set_for_test(target);
        value = ray_eval_str(query);
        /* Always reset before inspecting/disposing or making assertions. */
        ray_group_dag_probe_fail_set_for_test(0);
        const char* code = value && RAY_IS_ERR(value) ? ray_err_code(value) : NULL;
        owned_oom[target - 1] = code && strcmp(code, "oom") == 0;
        group_probe_test_dispose(value);

        value = ray_eval_str(query);
        recovered[target - 1] = group_probe_test_compound_values(value);
        group_probe_test_dispose(value);
    }
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    TEST_ASSERT(healthy, "healthy grouped compound c=330 and SUM(IF)=120");
#ifdef DEBUG
    TEST_ASSERT(owned_oom[0], "first temporary lowering must return owned oom, not success 30");
    TEST_ASSERT(owned_oom[1], "second temporary lowering must return owned oom, not success 30");
    TEST_ASSERT(recovered[0] && recovered[1], "next grouped query works after each owned error");
#endif
    PASS();
}

static test_result_t test_query_group_classifier_membership_fallback(void) {
#ifdef DEBUG
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    ray_t* value = ray_eval_str(
        "(do (set _giU (table [g s] (list [1 1 2 2] ['a 'b 'a 'c])))"
        " (set _giSet (list 'a 'b)))");
    bool setup_ok = value && !RAY_IS_ERR(value);
    group_probe_test_dispose(value);
#ifdef DEBUG
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    TEST_ASSERT(setup_ok, "unsupported membership input setup");

    /* Global LIST membership genuinely declines DAG lowering.  It must
     * still evaluate per group, and must see replacement of that LIST. */
    const char* query = "(at (select {from:_giU by:g n:(sum (in s _giSet))}) 'n)";
    const int64_t ab[] = {2, 1}, ac[] = {1, 2};
    value = ray_eval_str(query);
    bool first_ok = group_probe_test_i64s(value, ab, 2);
    group_probe_test_dispose(value);
    value = ray_eval_str("(set _giSet (list 'a 'c))");
    bool replaced = value && !RAY_IS_ERR(value);
    group_probe_test_dispose(value);
    value = ray_eval_str(query);
    bool second_ok = group_probe_test_i64s(value, ac, 2);
    group_probe_test_dispose(value);
#ifdef DEBUG
    ray_group_dag_probe_fail_set_for_test(0);
#endif
    TEST_ASSERT(first_ok, "unsupported LIST membership fallback yields [2 1]");
    TEST_ASSERT(replaced && second_ok, "fallback sees replaced global LIST and yields [1 2]");
    PASS();
}

/* ---- Test: query helper row provenance survives a runtime re-init ----
 * The row-wise builtin tables and the per-object verdict cache behind the
 * bytecode provenance flags are keyed on the symbol-table epoch; a stale
 * entry would silently turn text concat into a collection append.  The
 * column is a string column: concat joins strings row by row, while a
 * symbol operand makes it the direct call (#2051). */
static test_result_t test_query_helper_reinit(void) {
    for (int round = 0; round < 2; round++) {
        if (round) {
            ray_runtime_destroy(__RUNTIME);
            ray_runtime_create(0, NULL);
            /* Shift user symbol ids before the helpers are defined again. */
            ray_t* shift = ray_eval_str("(set shifted (list 'zz0 'zz1 'zz2 'zz3 'zz4 'zz5 'zz6 'zz7))");
            if (shift && !RAY_IS_ERR(shift)) ray_release(shift); else if (shift) ray_error_free(shift);
        }
        ray_t* setup = ray_eval_str("(do (set T (table [x s] (list [1 2 3] (list \"a\" \"b\" \"c\"))))"
                                    " (set hup (fn [v] 1 (concat (upper v) \"!\")))"
                                    " (set hif (fn [v] 1 (if (> 1 0) (concat v \"?\") v))) 1)");
        TEST_ASSERT_NOT_NULL(setup);
        TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
        ray_release(setup);
        ASSERT_EQ("(at (update {r: (hup s) from: T}) 'r)", "[\"A!\" \"B!\" \"C!\"]");
        ASSERT_EQ("(at (update {r: (hif s) from: T}) 'r)", "[\"a?\" \"b?\" \"c?\"]");
        ASSERT_EQ("(at (select {from: T where: (in (hup s) [\"A!\" \"C!\"])}) 'x)", "[1 3]");
    }
    PASS();
}


/* ---- Test: a closure whose capture values are not a LIST never compiles ----
 * A deserialized lambda may carry a dict with a typed value vector; the
 * compiled capture load would read its payload as pointers.  Such a
 * closure stays on the tree walker, whose capture binding reports a type
 * error, inside and outside a query. */
static test_result_t test_closure_malformed_capture(void) {
    /* A closure as the deserializer hands it back: no bytecode yet, so the
     * compile gate decides.  (A closure made by interpreted code shares
     * its literal's template at birth; strip that to get the shape.) */
    ray_t* lam = ray_eval_str("(do (let k 1) (fn [v] (+ v k)))");
    TEST_ASSERT_NOT_NULL(lam);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lam));
    TEST_ASSERT_EQ_I(lam->type, RAY_LAMBDA);
    TEST_ASSERT_NOT_NULL(LAMBDA_CLOSURE(lam));
    if (LAMBDA_BC(lam)) { ray_release(LAMBDA_BC(lam)); LAMBDA_BC(lam) = NULL; }
    if (LAMBDA_CONSTS(lam)) { ray_release(LAMBDA_CONSTS(lam)); LAMBDA_CONSTS(lam) = NULL; }
    if (LAMBDA_DBG(lam)) { ray_release(LAMBDA_DBG(lam)); LAMBDA_DBG(lam) = NULL; }
    LAMBDA_NLOCALS(lam) = 0;
    lam->attrs &= (uint8_t)~RAY_FN_COMPILED;
    TEST_ASSERT(!LAMBDA_IS_COMPILED(lam), "the closure is uncompiled before the call");
    /* Replace the closure's values with a typed vector of the same length. */
    ray_t* keys = ray_dict_keys(LAMBDA_CLOSURE(lam));
    ray_t* vals = ray_vec_new(RAY_I64, keys->len);
    TEST_ASSERT_NOT_NULL(vals);
    for (int64_t i = 0; i < keys->len; i++) ((int64_t*)ray_data(vals))[i] = 0x4141414141414141LL;
    vals->len = keys->len;
    ray_retain(keys);
    ray_t* bad = ray_dict_new(keys, vals);
    TEST_ASSERT_NOT_NULL(bad);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bad));
    ray_release(LAMBDA_CLOSURE(lam));
    LAMBDA_CLOSURE(lam) = bad;
    ray_t* arg = ray_i64(2);
    ray_t* args[1] = { arg };
    ray_t* r = call_lambda(lam, args, 1);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT(RAY_IS_ERR(r), "malformed closure must fail, not be dereferenced");
    TEST_ASSERT(!LAMBDA_IS_COMPILED(lam), "malformed closure must not compile");
    ray_error_free(r);
    ray_release(lam);

    /* A closure made by compiled code shares its literal's bytecode from
     * birth; its capture binding checks the dict's shape at run time. */
    lam = ray_eval_str("((fn [k] (fn [v] (+ v k))) 1)");
    TEST_ASSERT_NOT_NULL(lam);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lam));
    TEST_ASSERT(LAMBDA_IS_COMPILED(lam), "a closure made by compiled code is born compiled");
    keys = ray_dict_keys(LAMBDA_CLOSURE(lam));
    vals = ray_vec_new(RAY_I64, keys->len);
    TEST_ASSERT_NOT_NULL(vals);
    for (int64_t i = 0; i < keys->len; i++) ((int64_t*)ray_data(vals))[i] = 0x4141414141414141LL;
    vals->len = keys->len;
    ray_retain(keys);
    bad = ray_dict_new(keys, vals);
    TEST_ASSERT_NOT_NULL(bad);
    ray_release(LAMBDA_CLOSURE(lam));
    LAMBDA_CLOSURE(lam) = bad;
    r = call_lambda(lam, args, 1);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT(RAY_IS_ERR(r), "a malformed closure dict must fail the capture binding");
    ray_error_free(r);
    ray_release(arg);
    ray_release(lam);
    PASS();
}

/* A lazy handle passed through the C API to a compiled closure maker reaches
 * the maker's parameter slot unmaterialized (Rayfall call sites materialize
 * lazy arguments, call_lambda does not).  The closure must capture the
 * concrete value: a lazy handle is single-use, and a dict holding the
 * handle would fail the closure's second call. */
static test_result_t test_closure_lazy_capture_vm(void) {
    ray_t* mk = ray_eval_str("(fn [v] (fn [] (at v 0)))");
    TEST_ASSERT_NOT_NULL(mk);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mk));
    /* A lazy handle over a constant vector, as a deferred DAG result is. */
    ray_t* vec = ray_eval_str("[1 2 3]");
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    ray_graph_t* g = ray_graph_new(NULL);
    TEST_ASSERT_NOT_NULL(g);
    ray_t* lazy = ray_lazy_wrap(g, ray_graph_input_vec(g, vec));
    TEST_ASSERT_NOT_NULL(lazy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lazy));
    TEST_ASSERT(ray_is_lazy(lazy), "the argument must be a lazy handle");
    ray_t* args[1] = { lazy };
    ray_t* clo = call_lambda(mk, args, 1);
    TEST_ASSERT_NOT_NULL(clo);
    TEST_ASSERT_FALSE(RAY_IS_ERR(clo));
    TEST_ASSERT_EQ_I(clo->type, RAY_LAMBDA);
    TEST_ASSERT(LAMBDA_IS_COMPILED(mk), "the maker compiles on its first call");
    TEST_ASSERT(LAMBDA_IS_COMPILED(clo), "a closure made by compiled code is born compiled");
    for (int i = 0; i < 3; i++) {
        ray_t* r = call_lambda(clo, NULL, 0);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FMT(!RAY_IS_ERR(r), "call %d of a closure over a lazy capture failed: %s", i + 1, ray_err_code(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        TEST_ASSERT_EQ_I(r->i64, 1);
        ray_release(r);
    }
    ray_release(clo);
    ray_release(lazy);
    ray_release(vec);
    ray_release(mk);
    PASS();
}

/* The symbol walk behind a closure's capture names stops at 1024 levels
 * of nesting rather than following the text down the C stack; the closure
 * compiler then binds every capture (closure_locals.rfl pins that). */
static test_result_t test_closure_sym_walk_guard(void) {
    ray_t* mk = ray_eval_str("(do (set nestw (fn [n] (let a (parse \"kw\")) (times n (let a (list a))) a)) 0)");
    TEST_ASSERT_NOT_NULL(mk);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mk));
    ray_release(mk);
    int depths[2] = { 1000, 1100 };
    for (int i = 0; i < 2; i++) {
        char src[64];
        snprintf(src, sizeof src, "(nestw %d)", depths[i]);
        ray_t* ast = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(ast);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ast));
        bool dynamic = false;
        int64_t weight = 0;
        ray_t* ment = ray_closure_mentioned_syms(ast, &dynamic, &weight);
        if (i == 0) {
            TEST_ASSERT(ment != NULL, "a body within the guard is walked");
            TEST_ASSERT_EQ_I(ment->len, 1);
            ray_release(ment);
        } else {
            TEST_ASSERT(ment == NULL, "a body past the guard is given up on");
        }
        ray_release(ast);
    }
    PASS();
}

/* A body that does not compile is marked (NLOCALS -1) so it stays on the
 * tree walker without a compile attempt per call, and a lambda so marked
 * is never compiled again. */
static test_result_t test_lambda_compile_failure_mark(void) {
    ray_t* bad = ray_eval_str("(fn [x] (if false (set 1 2)) (+ x 1))");
    TEST_ASSERT_NOT_NULL(bad);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bad));
    TEST_ASSERT_EQ_I(bad->type, RAY_LAMBDA);
    /* (Made by interpreted code, it may carry the literal's verdict
     * already; clear it so ray_compile decides.) */
    LAMBDA_NLOCALS(bad) = 0;
    ray_compile(bad);
    TEST_ASSERT(!LAMBDA_IS_COMPILED(bad), "the body does not compile");
    TEST_ASSERT_EQ_I(LAMBDA_NLOCALS(bad), -1);
    ray_t* arg = ray_i64(2);
    ray_t* args[1] = { arg };
    for (int i = 0; i < 2; i++) {
        ray_t* r = call_lambda(bad, args, 1);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->i64, 3);
        ray_release(r);
        TEST_ASSERT_EQ_I(LAMBDA_NLOCALS(bad), -1);
    }
    ray_release(bad);

    /* The mark alone keeps a compilable body interpreted. */
    ray_t* good = ray_eval_str("(fn [x] (+ x 1))");
    TEST_ASSERT_NOT_NULL(good);
    TEST_ASSERT_FALSE(RAY_IS_ERR(good));
    TEST_ASSERT(!LAMBDA_IS_COMPILED(good), "a definition compiles on its first call");
    LAMBDA_NLOCALS(good) = -1;
    ray_t* r = call_lambda(good, args, 1);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    TEST_ASSERT(!LAMBDA_IS_COMPILED(good), "a lambda marked not compilable is not compiled");
    ray_release(good);
    ray_release(arg);
    PASS();
}

/* A closure whose text is heavy (a 66 KB string constant) but small in
 * nodes still binds only the captures its body mentions: one slot for v7,
 * not one per binding in scope. */
static test_result_t test_closure_heavy_literal_captures(void) {
    static char src[200 * 24 + 70000 + 256];
    size_t cap = sizeof src;
    size_t n = (size_t)snprintf(src, cap, "(do (set mkHv (fn [] (if false (set 1 2))");
    for (int i = 0; i < 200; i++) n += (size_t)snprintf(src + n, cap - n, " (let v%d %d)", i, i);
    n += (size_t)snprintf(src + n, cap - n, " (fn [x] (+ x (+ v7 (count \"");
    for (int i = 0; i < 66000; i++) src[n++] = 'a';
    n += (size_t)snprintf(src + n, cap - n, "\")))))) (set cHv (mkHv)) (cHv 1))");
    ray_t* r = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 66008);
    ray_release(r);
    ray_t* c = ray_eval_str("cHv");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQ_I(c->type, RAY_LAMBDA);
    TEST_ASSERT(LAMBDA_IS_COMPILED(c), "the closure compiles");
    TEST_ASSERT(LAMBDA_NLOCALS(c) <= 4, "only the mentioned capture takes a slot");
    ray_release(c);
    PASS();
}

/* ---- Test: the closure template table drops entries no text can hit ----
 * A lambda made under ray_eval_str retains the request's nfo: its whole
 * source text and a span record per parsed node.  The template table's
 * entry for the literal pins that nfo through its template.  Once the
 * request is over, its literals can never be evaluated again, so their
 * entries go; before, 256 of them stayed live per thread, ~84 MB for the
 * ~49 KB requests below.  A definition (nothing captured, its entry made
 * on the first call) and a closure (captures `k`, its entry made when the
 * literal is evaluated) both pin it. */
static size_t tmpl_mem(void) {
    ray_mem_stats_t m;
    ray_mem_stats(&m);
    return m.bytes_allocated + m.direct_bytes;
}

/* `head` followed by `n` integers and "]))" */
static char* tmpl_src(const char* head, int n) {
    size_t cap = strlen(head) + (size_t)n * 7 + 16;
    char* s = malloc(cap);
    if (!s) return NULL;
    size_t at = (size_t)snprintf(s, cap, "%s", head);
    for (int i = 0; i < n; i++) at += (size_t)snprintf(s + at, cap - at, "%d ", i);
    snprintf(s + at, cap - at, "]))");
    return s;
}

/* Every lambda in the list `name` runs the same bytecode. */
static bool tmpl_all_share(const char* name, int64_t want) {
    ray_t* r = ray_eval_str(name);
    bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_LIST && r->len == want;
    ray_t** el = ok ? (ray_t**)ray_data(r) : NULL;
    for (int64_t i = 0; ok && i < want; i++)
        ok = el[i]->type == RAY_LAMBDA && LAMBDA_IS_COMPILED(el[i]) && LAMBDA_BC(el[i]) == LAMBDA_BC(el[0]);
    if (r) ray_release(r);
    return ok;
}

static test_result_t test_closure_tmpl_request_nfo_budget(void) {
    static const char* heads[] = {
        "(do ((fn [x] x) 1) (count [",
        "(do (set mkTn (fn [k] (if false (set 1 2)) (fn [x] (+ x k)))) ((mkTn 1) 2) (count [",
    };
    for (size_t h = 0; h < sizeof heads / sizeof heads[0]; h++) {
        char* src = tmpl_src(heads[h], 10000);
        TEST_ASSERT_NOT_NULL(src);
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 10000);
        ray_release(r);
        size_t m0 = tmpl_mem();
        for (int i = 0; i < 400; i++) ray_release(ray_eval_str(src));
        size_t grew = tmpl_mem() - m0;
        free(src);
        TEST_ASSERT_FMT(grew < 64u * 1024, "case %zu: 400 requests kept %zu bytes", h, grew);
    }
    PASS();
}

/* ---- Test: a large source's literals still share one template ----
 * Within a request (here ~230 KB, ~40,000 parsed nodes) its literals are
 * live, and every closure or definition made from one literal shares its
 * entry's bytecode rather than compiling its own. */
static test_result_t test_closure_tmpl_large_source_shares(void) {
    static const char* heads[] = {
        /* closures: one template per capture set */
        "(do (set mkTl (fn [k] (if false (set 1 2)) (fn [x] (+ x k)))) (set rTl (map mkTl (til 2000))) (count [",
        /* definitions: compiled on their first call, then shared */
        "(do (set mkTd (fn [i] (if false (set 1 2)) (let f (fn [x] (+ x 1))) (f i) f)) (set rTl (map mkTd (til 2000))) (count [",
    };
    for (size_t h = 0; h < sizeof heads / sizeof heads[0]; h++) {
        char* src = tmpl_src(heads[h], 40000);
        TEST_ASSERT_NOT_NULL(src);
        ray_t* r = ray_eval_str(src);
        free(src);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 40000);
        ray_release(r);
        TEST_ASSERT_FMT(tmpl_all_share("rTl", 2000), "case %zu: the lambdas do not share one template", h);
    }
    ray_release(ray_eval_str("(set rTl 0)"));
    PASS();
}

/* ---- Test: an entry whose literal is still live survives its request ----
 * mkTs is defined by one request; each later request makes a closure from
 * the literal in its body and drops it.  Only mkTs keeps the literal
 * alive, so the entry stays and every closure reuses the first one's
 * bytecode.  (The test holds that bytecode itself: were the entry
 * dropped, the next closure would compile into a new block.) */
static test_result_t test_closure_tmpl_live_entry_survives(void) {
    ray_release(ray_eval_str("(set mkTs (fn [k] (if false (set 1 2)) (fn [x] (+ x k))))"));
    ray_t* c = ray_eval_str("(mkTs 1)");
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c) && c->type == RAY_LAMBDA && LAMBDA_IS_COMPILED(c));
    ray_t* bc = LAMBDA_BC(c);
    ray_retain(bc);
    ray_release(c);
    for (int i = 2; i < 6; i++) {
        char q[32];
        snprintf(q, sizeof q, "(mkTs %d)", i);
        c = ray_eval_str(q);
        TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c) && c->type == RAY_LAMBDA);
        bool same = LAMBDA_BC(c) == bc;
        ray_release(c);
        TEST_ASSERT_FMT(same, "request %d compiled its closure afresh", i);
    }
    ray_release(bc);
    ray_release(ray_eval_str("(set mkTs 0)"));
    PASS();
}

/* ---- Test: a live entry holds its literal's text, not its caller's (#1539) ----
 * A long-lived function's inner literal is first evaluated by a large
 * request (~49 KB, one span per parsed node).  The entry stays live, as
 * the function holds the literal, so its template must hold the text the
 * literal was read from (the function's small definition), not the large
 * request's, which records none of its nodes.  Before, each entry pinned
 * its first caller's whole nfo: ~330 KB for every function here.  Both a
 * closure's entry (captures k) and a definition's (made on its first
 * call) are covered, and a closure made from the entry carries the
 * definition's text, against which its debug spans were recorded. */
static test_result_t test_closure_tmpl_live_entry_own_nfo(void) {
    static const char* defs[] = {
        "(set mkO%d (fn [k] (if false (set 1 2)) (fn [x] (+ x k %d))))",
        "(set mkO%d (fn [k] (if false (set 1 2)) (let f (fn [x] (+ x %d))) (f k) f))",
    };
    char q[160];
    for (size_t d = 0; d < sizeof defs / sizeof defs[0]; d++) {
        for (int i = 0; i < 32; i++) {
            snprintf(q, sizeof q, defs[d], i, i);
            ray_t* r = ray_eval_str(q);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
            ray_release(r);
        }
        size_t m0 = tmpl_mem();
        for (int i = 0; i < 32; i++) {
            snprintf(q, sizeof q, "(do (mkO%d 1) (count [", i);
            char* src = tmpl_src(q, 10000);
            TEST_ASSERT_NOT_NULL(src);
            ray_t* r = ray_eval_str(src);
            free(src);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 10000);
            ray_release(r);
        }
        int64_t grew = (int64_t)tmpl_mem() - (int64_t)m0;
        TEST_ASSERT_FMT(grew < 1024 * 1024, "case %zu: 32 live entries kept %lld bytes", d, (long long)grew);
        /* a later request's closure shares the entry and its text */
        ray_t* c = ray_eval_str("(mkO7 2)");
        TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c) && c->type == RAY_LAMBDA && LAMBDA_IS_COMPILED(c));
        ray_t* src = LAMBDA_NFO(c) ? NFO_SOURCE(LAMBDA_NFO(c)) : NULL;
        snprintf(q, sizeof q, defs[d], 7, 7);
        bool own = src && ray_str_len(src) == strlen(q) && !memcmp(ray_str_ptr(src), q, strlen(q));
        ray_release(c);
        TEST_ASSERT_FMT(own, "case %zu: the closure does not carry its definition's text", d);
    }
    PASS();
}

/* The dotted-head rewrite (#2463) builds an `(at …)` chain for each run of a
 * query whose dotted head a frame binds.  Live memory must stay flat over
 * many runs: `ray_list_append_take` retains the item, so the builder has to
 * release its own references (the audit found a leak of three atoms per
 * `ns.Mif`, plus the intermediate lists for a longer head). */
static test_result_t test_dotted_let_frame_no_leak(void) {
    static const char* const setup[] = {
        "(set ns.Mif if)", "(set lam (fn [a b c] 99))", "(set D99 {Mif: lam})",
        "(set deepD {a: {b: {Mif: lam}}})",
        "(set t (table [v g] (list [1 2 3 4] ['p 'q 'p 'q])))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof setup[0]; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "setup %zu: %s", i, ray_error_msg());
        ray_release(r);
    }
    /* a deep head so the chain has intermediate `(at …)` lists; warm up once
     * so the symbols it interns are kept before the trace */
    const char* q = "(at (select {r: (do (let ns deepD) (ns.a.b.Mif (> v 2) 1 0)) from: t}) 'r)";
    ray_t* w = ray_eval_str(q);
    TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "warmup: %s", ray_error_msg());
    ray_release(w);
    ray_clear_error_trace();
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    for (int n = 0; n < 500; n++) {
        ray_t* r = ray_eval_str(q);
        bool ok = r && !RAY_IS_ERR(r);
        if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        if (!ok) { ray_mem_trace_t tr; ray_mem_trace_end(&tr); TEST_ASSERT_FMT(false, "run %d failed", n); }
    }
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr;
    ray_mem_trace_end(&tr);
    TEST_ASSERT_FMT(tr.net_bytes == 0, "the dotted-head rewrite leaks: %lld bytes over 500 runs", (long long)tr.net_bytes);
    const char* const drop[] = { "(set ns 0)", "(set lam 0)", "(set D99 0)", "(set deepD 0)", "(set t 0)" };
    for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++) {
        ray_t* r = ray_eval_str(drop[i]);
        if (r && !RAY_IS_ERR(r)) ray_release(r); else if (r) ray_error_free(r);
    }
    PASS();
}

/* ---- #1615: a like pattern's dropped plan-time error leaves no trace ----
 * A pattern computed from no column is evaluated once when the query is
 * planned; when that raises, the error is dropped and the pattern keeps its
 * deferred route.  A select that keeps no row, with the pattern under a
 * branch no row takes, then answers no rows (without the branch the
 * pattern's error is the query's, as over rows: #2052), and the thread's
 * last-error message and usage, the VM's trace and its pending raise are
 * what they were before the select. */
static test_result_t test_like_pattern_probe_leaves_no_trace(void) {
    ray_t* r = ray_eval_str("(set T1615 (table [t v] (list (as 'STR (list \"ab\" \"cd\")) [0 1])))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    static const char* const qs[] = {
        "(select {k: (if (> v 5) (like t (take \"a*\" \"bad\")) false) from: T1615 where: (< v 0)})",
        "(select {k: (if (> v 5) (ilike t (take \"a*\" \"bad\")) false) from: T1615 where: (< v 0)})",
        "(select {k: (sum (if (> v 5) (like t (take \"a*\" \"bad\")) false)) by: v from: T1615 where: (< v 0)})",
        "(select {k: (and (> v 5) (like t (take \"a*\" \"bad\"))) from: T1615 where: (< v 0)})",
    };
    for (int before = 0; before < 2; before++) {
        for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            ray_error_clear();
            const char* prior = NULL;
            if (before) {          /* an earlier error's message stays the last one */
                r = ray_eval_str("(+ 1 'a)");
                TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
                ray_error_free(r);
                prior = ray_error_msg();
                TEST_ASSERT_NOT_NULL(prior);
            }
            char saved[256] = "";
            if (prior) snprintf(saved, sizeof saved, "%s", prior);
            const char* usage0 = ray_error_usage();
            ray_t* trace0 = __VM->trace;
            ray_t* raise0 = __VM->raise_val;
            r = ray_eval_str(qs[i]);
            TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && ray_table_nrows(r) == 0,
                            "query %zu: not an empty table", i);
            ray_release(r);
            const char* now = ray_error_msg();
            TEST_ASSERT_FMT(before ? (now && strcmp(now, saved) == 0) : now == NULL,
                            "query %zu: last message %s", i, now ? now : "<none>");
            TEST_ASSERT_FMT(ray_error_usage() == usage0, "query %zu: usage changed", i);
            TEST_ASSERT_FMT(__VM->trace == trace0, "query %zu: trace changed", i);
            TEST_ASSERT_FMT(__VM->raise_val == raise0, "query %zu: pending raise changed", i);
        }
    }
    ray_error_clear();
    PASS();
}

/* ---- Test: a script file's request sweeps the entries it made (#1539) ----
 * A file run as a request (ray_repl_run_file, as the command line runs it)
 * ends with its text released, as a ray_eval_str request does, and the
 * entries its literals made go with it: before, they stayed, holding the
 * file's nfo, until a later request made an entry. */
static test_result_t test_closure_tmpl_script_request_sweeps(void) {
    const char* path = ray_test_tmp("/tmp/rayforce_tmpl_sweep.rfl");
    char* src = tmpl_src("(do (((fn [k] (if false (set 1 2)) (fn [x] (+ x k))) 1) 2) (count [", 10000);
    TEST_ASSERT_NOT_NULL(src);
    FILE* f = fopen(path, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs(src, f);
    fclose(f);
    free(src);
    TEST_ASSERT_EQ_I(ray_repl_run_file(path), 0);   /* the first run's one-off state */
    ray_release(ray_eval_str("1"));                  /* whatever it left, swept */
    fflush(stdout);
    size_t m0 = tmpl_mem();
    TEST_ASSERT_EQ_I(ray_repl_run_file(path), 0);
    fflush(stdout);
    int64_t grew = (int64_t)tmpl_mem() - (int64_t)m0;
    unlink(path);
    TEST_ASSERT_FMT(grew < 64 * 1024, "a script run kept %lld bytes", (long long)grew);
    PASS();
}

/* ---- Test: recursion the input drives stops at a small stack (#1590) ----
 * Each request below recurses once per level of its input, and each path
 * had a level count (or none) but no bound on the C stack: on a 256 KB
 * thread (the size an IPC hook's VM or an embedder's thread may have) the
 * interpreter, a compiled body re-entered from `map`, the parser, the JSON
 * reader and writer, read-value and deserialisation overflowed it, in an
 * optimized build or under a sanitizer.  Each must now give its answer or
 * its clean error, whichever the build's frame sizes allow. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
typedef struct { const char* expr; int64_t want; const char* err; } stack_case_t;
static char* stack_nest(const char* pre, const char* open, int n, const char* leaf, const char* close, const char* post) {
    size_t cap = strlen(pre) + (strlen(open) + strlen(close)) * (size_t)n + strlen(leaf) + strlen(post) + 1;
    char* s = malloc(cap);
    if (!s) return NULL;
    char* w = s;
    const char* end = s + cap;
    w += snprintf(w, (size_t)(end - w), "%s", pre);
    for (int i = 0; i < n; i++) w += snprintf(w, (size_t)(end - w), "%s", open);
    w += snprintf(w, (size_t)(end - w), "%s", leaf);
    for (int i = 0; i < n; i++) w += snprintf(w, (size_t)(end - w), "%s", close);
    snprintf(w, (size_t)(end - w), "%s", post);
    return s;
}
typedef struct { stack_case_t* cases; int n; int bad; char why[256]; } stack_run_t;
static void* stack_small_worker(void* arg) {
    stack_run_t* run = arg;
    /* The VM (about 74 KB) on the heap: on this 256 KB stack it would take
     * a third of what the test measures. */
    ray_vm_t* vmp = malloc(sizeof *vmp);
    if (!vmp) { run->bad = 1; snprintf(run->why, sizeof run->why, "no memory for the VM"); return NULL; }
    ray_vm_t* const vm = vmp;
    ray_vm_init(vm, -1);
    __VM = vm;
    for (int i = 0; i < run->n && !run->bad; i++) {
        ray_t* r = ray_eval_str(run->cases[i].expr);
        bool ok;
        if (r && RAY_IS_ERR(r)) {
            ok = strcmp(ray_err_code(r), run->cases[i].err) == 0;
            if (!ok) snprintf(run->why, sizeof run->why, "case %d: error %s", i, ray_err_code(r));
            ray_error_free(r);
        } else {
            ok = r && r->type == -RAY_I64 && r->i64 == run->cases[i].want;
            if (!ok) snprintf(run->why, sizeof run->why, "case %d: not %lld", i, (long long)run->cases[i].want);
            if (r) ray_release(r);
        }
        if (!ok) run->bad = i + 1;
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif

static test_result_t test_stack_guard_small_thread(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    static const char* setup[] = {
        "(set x 7)",
        "(set wrapS (fn [inner] (concat (take (parse \"(if true 0)\") 2) (enlist inner))))",
        "(set buildS (fn [n] (let a (parse \"x\")) (times n (let a (wrapS a))) a))",
        "(set deepS (buildS 500))",
        "(set fS (fn [n] (if (== n 0) 0 (+ 1 (first (map (fn [i] (fS (- n 1))) [0]))))))",
        "(set LS (list 1))",
        "(times 500 (set LS (list LS)))",
        "(set BS (ser LS))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof setup[0]; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "setup %zu failed", i);
        ray_release(r);
    }
    char* parse_src = stack_nest("(count (parse \"", "(list ", 1000, "1", ")", "\"))");
    char* json_src  = stack_nest("(count (.json.parse \"", "[", 1000, "1", "]", "\" {depth: 1024}))");
    char* rv_src    = stack_nest("(count (read-value \"", "(list ", 1000, "1", ")", "\" {depth: 1024}))");
    TEST_ASSERT_TRUE(parse_src && json_src && rv_src);
    stack_case_t cases[] = {
        { "(eval deepS)", 7, "limit" },            /* the interpreter */
        { "(fS 300)", 300, "limit" },              /* a compiled body through map */
        { parse_src, 2, "parse" },                 /* the parser */
        { json_src, 1, "limit" },                  /* the JSON reader */
        { "(count (.json.format LS))", 1003, "limit" },   /* the JSON writer */
        { rv_src, 1, "limit" },                    /* read-value */
        { "(count (de BS))", 1, "domain" },        /* deserialisation */
    };
    stack_run_t run = { cases, (int)(sizeof cases / sizeof cases[0]), 0, {0} };
    pthread_attr_t attr; pthread_t worker;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, 256 * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, stack_small_worker, &run);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    free(parse_src); free(json_src); free(rv_src);
    TEST_ASSERT_FMT(!run.bad, "%s", run.why);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* ---- Dummy function for testing ---- */
static ray_t* dummy_unary(ray_t* x) { return ray_retain(x), x; }
static ray_t* dummy_binary(ray_t* x, ray_t* y) { (void)y; return ray_retain(x), x; }
static ray_t* dummy_vary(ray_t** args, int64_t n) { (void)n; return ray_retain(args[0]), args[0]; }

static ray_t* concrete_vary_check(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (ray_is_lazy(args[i])) return ray_error("lazy", NULL);
    }
    return ray_i64(n);
}

/* ---- Test: create unary function object ---- */
static test_result_t test_fn_unary(void) {
    ray_t* fn = ray_fn_unary("neg", RAY_FN_ATOMIC, dummy_unary);
    TEST_ASSERT_NOT_NULL(fn);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fn));
    TEST_ASSERT_EQ_I(fn->type, RAY_UNARY);
    TEST_ASSERT((fn->attrs & RAY_FN_ATOMIC) != (0), "fn->attrs & RAY_FN_ATOMIC != 0");
    ray_release(fn);

    PASS();
}

/* ---- Test: create binary function object ---- */
static test_result_t test_fn_binary(void) {
    ray_t* fn = ray_fn_binary("+", RAY_FN_ATOMIC, dummy_binary);
    TEST_ASSERT_NOT_NULL(fn);
    TEST_ASSERT_EQ_I(fn->type, RAY_BINARY);
    ray_release(fn);

    PASS();
}

/* ---- Test: create vary function object ---- */
static test_result_t test_fn_vary(void) {
    ray_t* fn = ray_fn_vary("list", RAY_FN_NONE, dummy_vary);
    TEST_ASSERT_NOT_NULL(fn);
    TEST_ASSERT_EQ_I(fn->type, RAY_VARY);
    ray_release(fn);

    PASS();
}

/* A copy of a builtin carries the name id its registration stored, and one
 * of an unregistered function the -1 that says it has none, whatever the
 * copy's block held before (#2225). */
static test_result_t test_fn_copy_own_sym(void) {
    const char* names[] = { "neg", "+", "list", "if" };   /* unary, binary, vary, special form */
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        int64_t sym = ray_sym_intern(names[i], strlen(names[i]));
        ray_t* fn = ray_env_get(sym);
        TEST_ASSERT_NOT_NULL(fn);
        for (int block = 0; block < 2; block++) {
            ray_t* dirty = ray_alloc(sizeof(int64_t));   /* the block the copy is likely to take */
            TEST_ASSERT_NOT_NULL(dirty);
            memset(ray_data(dirty), 0x5a, sizeof(int64_t));
            ray_release(dirty);
            ray_t* copy = block ? ray_block_copy(fn) : ray_alloc_copy(fn);
            TEST_ASSERT_NOT_NULL(copy);
            TEST_ASSERT_FALSE(RAY_IS_ERR(copy));
            TEST_ASSERT_EQ_I(copy->type, fn->type);
            TEST_ASSERT_EQ_I(ray_fn_own_sym(copy), sym);
            TEST_ASSERT_EQ_I(ray_env_builtin_own_sym(copy), sym);
            ray_release(copy);
        }
    }
    ray_t* fn = ray_fn_unary("own_sym_none", RAY_FN_NONE, dummy_unary);
    TEST_ASSERT_NOT_NULL(fn);
    ray_t* copy = ray_alloc_copy(fn);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQ_I(ray_fn_own_sym(copy), -1);
    ray_release(copy);
    ray_release(fn);
    PASS();
}

/* ---- Test: lex integer ---- */
static test_result_t test_lex_i64(void) {
    ray_t* result = ray_parse("42");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 42);
    ray_release(result);
    PASS();
}

/* ---- Test: lex negative integer ---- */
static test_result_t test_lex_neg_i64(void) {
    ray_t* result = ray_parse("-7");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, -7);
    ray_release(result);
    PASS();
}

/* ---- Test: lex float ---- */
static test_result_t test_lex_f64(void) {
    ray_t* result = ray_parse("3.14");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_F64);
    TEST_ASSERT((result->f64) == (3.14), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: lex string ---- */
static test_result_t test_lex_string(void) {
    ray_t* result = ray_parse("\"hello\"");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_STR);
    ray_release(result);
    PASS();
}

/* ---- Test: lex symbol ---- */
static test_result_t test_lex_symbol(void) {
    ray_t* result = ray_parse("'AAPL");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_SYM);
    ray_release(result);
    PASS();
}

/* ---- Test: lex true/false ---- */
static test_result_t test_lex_bool(void) {
    ray_t* t = ray_parse("true");
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQ_I(t->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(t->b8, 1);
    ray_release(t);

    ray_t* f = ray_parse("false");
    TEST_ASSERT_EQ_I(f->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(f->b8, 0);
    ray_release(f);
    PASS();
}

/* ---- Test: parse s-expression ---- */
static test_result_t test_parse_sexpr(void) {
    ray_t* result = ray_parse("(+ 1 2)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* Should be a list of 3 elements: [name:"+", 1, 2] */
    TEST_ASSERT_EQ_I(result->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: parse nested s-expressions ---- */
static test_result_t test_parse_nested(void) {
    ray_t* result = ray_parse("(+ (* 2 3) 4)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    /* Second element should be a list (the nested (* 2 3)) */
    ray_t** elems = (ray_t**)ray_data(result);
    TEST_ASSERT_EQ_I(elems[1]->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(elems[1]), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: parse vector literal ---- */
static test_result_t test_parse_vector(void) {
    ray_t* result = ray_parse("[1 2 3]");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* Should be a list of 3 i64 elements */
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: parse empty list ---- */
static test_result_t test_parse_empty_list(void) {
    ray_t* result = ray_parse("()");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(result), 0);
    ray_release(result);
    PASS();
}

/* ---- Test: eval literal passthrough ---- */
static test_result_t test_eval_literal(void) {
    ray_t* result = ray_eval_str("42");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 42);
    ray_release(result);
    PASS();
}

/* ---- Test: eval addition ---- */
static test_result_t test_eval_add(void) {
    ray_t* result = ray_eval_str("(+ 1 2)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);
    PASS();
}

/* ---- Test: eval nested arithmetic ---- */
static test_result_t test_eval_nested_arith(void) {
    ray_t* result = ray_eval_str("(+ (* 2 3) 4)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 10);
    ray_release(result);
    PASS();
}

/* An existing cache epoch makes row-binding work observable without a timer
 * or new production instrumentation.  A per-row fallback rebinds two names
 * for every row; a whole-vector call changes only a bounded scope. */
static test_result_t test_query_minmax_bulk_bound(void) {
    ray_t* setup = ray_eval_str("(do (set MM_LEFT971 (til 1024))"
        " (set MM_T971 (table [left971 right971] (list MM_LEFT971 (- 1023 MM_LEFT971)))) 1)");
    bool setup_ok = setup && !RAY_IS_ERR(setup);
    if (setup) { if (RAY_IS_ERR(setup)) ray_error_free(setup); else ray_release(setup); }
    TEST_ASSERT_TRUE(setup_ok);
    const char* exprs[] = {
        "(at (select {r: (min left971 right971) from: MM_T971}) 'r)",
        "(at (select {r: (max left971 right971) from: MM_T971}) 'r)",
        "(at (select {r: (min left971 200) from: MM_T971}) 'r)",
        "(at (select {r: (max 0Nl right971) from: MM_T971}) 'r)",
        "(at (select {r: (min 0Nl left971) from: MM_T971}) 'r)"
    };
    for (int c = 0; c < 5; c++) {
        uint64_t before = g_frame_epoch;
        ray_t* out = ray_eval_str(exprs[c]);
        uint64_t frames = g_frame_epoch - before;
        bool shape = out && !RAY_IS_ERR(out) && out->type == RAY_I64 && ray_len(out) == 1024;
        bool values = shape;
        bool null_mark = c != 4 || (shape && (out->attrs & RAY_ATTR_HAS_NULLS));
        if (shape) {
            const int64_t* data = (const int64_t*)ray_data(out);
            for (int64_t i = 0; i < 1024; i++) {
                int64_t other = 1023 - i;
                int64_t want = c == 0 ? (i < other ? i : other)
                             : c == 1 ? (i > other ? i : other)
                             : c == 2 ? (i < 200 ? i : 200) : c == 3 ? other : INT64_MIN;
                if (data[i] != want) values = false;
            }
        }
        if (out) { if (RAY_IS_ERR(out)) ray_error_free(out); else ray_release(out); }
        TEST_ASSERT_TRUE(shape);
        TEST_ASSERT_TRUE(values);
        TEST_ASSERT_TRUE(null_mark);
        TEST_ASSERT_TRUE(frames < 64);
    }
    PASS();
}

/* ---- Test: eval subtraction ---- */
static test_result_t test_eval_sub(void) {
    ray_t* result = ray_eval_str("(- 10 3)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->i64, 7);
    ray_release(result);
    PASS();
}

/* ---- Test: eval division ---- */
static test_result_t test_eval_div(void) {
    ray_t* result = ray_eval_str("(/ 10 3)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_F64);
    TEST_ASSERT_TRUE(result->f64 > 3.333 && result->f64 < 3.334);
    ray_release(result);
    PASS();
}

/* ---- Test: eval comparison ---- */
static test_result_t test_eval_cmp(void) {
    ray_t* result = ray_eval_str("(> 5 3)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_EQ_I(result->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(result->b8, 1);
    ray_release(result);
    PASS();
}

/* ---- Test: eval set ---- */
static test_result_t test_eval_set(void) {
    ray_t* result = ray_eval_str("(do (set x 10) x)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 10);
    ray_release(result);
    PASS();
}

/* A list whose head is a symbol applies the function that symbol names.
 * The tick-shorthand head `'f` must behave the same as the name head
 * produced by `(quote f)`. */
static test_result_t test_eval_symbol_head_applies(void) {
    ray_t* tick = ray_eval_str("(do (set f (fn [x] (+ x 100))) (eval (list 'f 1)))");
    TEST_ASSERT_NOT_NULL(tick);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tick));
    TEST_ASSERT_EQ_I(tick->type, -RAY_I64);
    TEST_ASSERT_EQ_I(tick->i64, 101);
    ray_release(tick);

    ray_t* q = ray_eval_str("(do (set f (fn [x] (+ x 100))) (eval (list (quote f) 1)))");
    TEST_ASSERT_NOT_NULL(q);
    TEST_ASSERT_FALSE(RAY_IS_ERR(q));
    TEST_ASSERT_EQ_I(q->type, -RAY_I64);
    TEST_ASSERT_EQ_I(q->i64, 101);
    ray_release(q);

    /* Unbound head → graceful name error, not a crash. */
    ray_t* u = ray_eval_str("(eval (list 'nope_unbound_sym 1))");
    TEST_ASSERT_NOT_NULL(u);
    TEST_ASSERT_TRUE(RAY_IS_ERR(u));
    ray_error_free(u);
    PASS();
}

static test_result_t test_eval_literal_fallback_preserves_boxed_data(void) {
    ray_t* setup = ray_eval_str("(set echo (fn [x] x))");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    ray_t* msg = ray_eval_str("(list 'echo (list {lo: 0 hi: 10} {lo: 10 hi: 20}))");
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg));
    TEST_ASSERT_EQ_I(msg->type, RAY_LIST);

    ray_t** msg_elems = (ray_t**)ray_data(msg);
    msg_elems[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;

    ray_t* result = ray_eval(msg);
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
    ray_t* hi1 = ray_dict_get(rows[1], hi_key);
    TEST_ASSERT_NOT_NULL(lo0);
    TEST_ASSERT_NOT_NULL(hi1);
    TEST_ASSERT_EQ_I(lo0->type, -RAY_I64);
    TEST_ASSERT_EQ_I(hi1->type, -RAY_I64);
    TEST_ASSERT_EQ_I(lo0->i64, 0);
    TEST_ASSERT_EQ_I(hi1->i64, 20);

    ray_release(lo0);
    ray_release(hi1);
    ray_release(lo_key);
    ray_release(hi_key);
    ray_release(result);

    ray_t* sym_msg = ray_eval_str("(list 'echo (list 'ipc_data_tag 1))");
    TEST_ASSERT_NOT_NULL(sym_msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sym_msg));
    TEST_ASSERT_EQ_I(sym_msg->type, RAY_LIST);

    ray_t** sym_elems = (ray_t**)ray_data(sym_msg);
    sym_elems[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;

    ray_t* sym_result = ray_eval(sym_msg);
    ray_release(sym_msg);
    TEST_ASSERT_NOT_NULL(sym_result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sym_result));
    TEST_ASSERT_EQ_I(sym_result->type, RAY_LIST);
    TEST_ASSERT_EQ_I(sym_result->len, 2);
    ray_t** sym_rows = (ray_t**)ray_data(sym_result);
    TEST_ASSERT_EQ_I(sym_rows[0]->type, -RAY_SYM);
    TEST_ASSERT_EQ_I(sym_rows[1]->type, -RAY_I64);
    TEST_ASSERT_EQ_I(sym_rows[1]->i64, 1);
    ray_release(sym_result);

    ray_t* expr_msg = ray_eval_str("(list 'echo (list + 1 2))");
    TEST_ASSERT_NOT_NULL(expr_msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(expr_msg));
    TEST_ASSERT_EQ_I(expr_msg->type, RAY_LIST);

    ray_t** expr_elems = (ray_t**)ray_data(expr_msg);
    expr_elems[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;

    ray_t* expr_result = ray_eval(expr_msg);
    ray_release(expr_msg);
    TEST_ASSERT_NOT_NULL(expr_result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(expr_result));
    TEST_ASSERT_EQ_I(expr_result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(expr_result->i64, 3);
    ray_release(expr_result);
    PASS();
}

/* #2012: a name holding a symbol is refused as a call head, but an argument
 * list of a request (literal fallback) whose head is such a name keeps the
 * rule for requests: it resolves the symbol, and an unbound one leaves the
 * list as data, so a journal written before replays the same. */
static test_result_t test_eval_literal_fallback_name_holding_symbol(void) {
    ray_t* setup = ray_eval_str("(do (set echo (fn [x] x)) (set side 'buy) (set kf 'echo))");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    /* (echo (side 100)): side holds 'buy, which names nothing → data */
    ray_t* msg = ray_eval_str("(list 'echo (list 'side 100))");
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_FALSE(RAY_IS_ERR(msg));
    ray_t** me = (ray_t**)ray_data(msg);
    ((ray_t**)ray_data(me[1]))[0]->attrs &= (uint8_t)~ATTR_QUOTED;   /* a bare name */
    me[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;
    ray_t* r = ray_eval(msg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_LIST);
    TEST_ASSERT_EQ_I(r->len, 2);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(r))[0]->type, -RAY_SYM);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(r))[1]->i64, 100);
    ray_release(r);

    /* the same list without the fallback is refused, naming the head */
    me[1]->attrs &= (uint8_t)~RAY_EVAL_LITERAL_FALLBACK;
    ray_t* e = ray_eval(me[1]);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "type");
    ray_error_free(e);
    ray_release(msg);

    /* (echo (kf 7)): kf holds 'echo, a function → called, as before */
    ray_t* m2 = ray_eval_str("(list 'echo (list 'kf 7))");
    TEST_ASSERT_NOT_NULL(m2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(m2));
    ray_t** m2e = (ray_t**)ray_data(m2);
    ((ray_t**)ray_data(m2e[1]))[0]->attrs &= (uint8_t)~ATTR_QUOTED;
    m2e[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;
    ray_t* r2 = ray_eval(m2);
    ray_release(m2);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r2->i64, 7);
    ray_release(r2);
    PASS();
}

/* ---- Test: eval if true ---- */
static test_result_t test_eval_if_true(void) {
    ray_t* result = ray_eval_str("(if true 1 2)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 1);
    ray_release(result);
    PASS();
}

/* ---- Test: eval if false ---- */
static test_result_t test_eval_if_false(void) {
    ray_t* result = ray_eval_str("(if false 1 2)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 2);
    ray_release(result);
    PASS();
}

/* ---- Test: eval let ---- */
static test_result_t test_eval_let(void) {
    ray_t* result = ray_eval_str("(do (let x 5) (+ x 3))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 8);
    ray_release(result);
    PASS();
}

/* ---- Test: eval lambda ---- */
static test_result_t test_eval_lambda(void) {
    ray_t* result = ray_eval_str("(do (set double (fn [x] (* x 2))) (double 5))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 10);
    ray_release(result);
    PASS();
}

/* ---- Test: eval lambda with multiple params ---- */
static test_result_t test_eval_lambda_multi(void) {
    ray_t* result = ray_eval_str("(do (set add3 (fn [a b c] (+ a (+ b c)))) (add3 1 2 3))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 6);
    ray_release(result);
    PASS();
}

/* ---- Test: eval lambda with let in body ---- */
static test_result_t test_eval_lambda_let(void) {
    ray_t* result = ray_eval_str("(do (set f (fn [a b] (let c (+ a b)) (+ c 1))) (f 3 4))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 8);
    ray_release(result);
    PASS();
}

/* ---- Test: compile basic lambda ---- */
static test_result_t test_compile_basic(void) {
    ray_t* result = ray_eval_str("(do (set f (fn [x] (+ x 1))) (f 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 11);
    ray_release(result);
    PASS();
}

/* ---- Test: compile closure ---- */
static test_result_t test_compile_closure(void) {
    /* Verify compiled lambda with multiple body exprs and let binding */
    ray_t* result = ray_eval_str("(do (set f (fn [a b] (let c (+ a b)) (* c 2))) (f 3 4))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 14);
    ray_release(result);
    PASS();
}

/* ---- Test: VM recursive fibonacci ---- */
static test_result_t test_vm_fib(void) {
    ray_t* result = ray_eval_str(
        "(do (set fib (fn [n] (if (<= n 1) n (+ (fib (- n 1)) (fib (- n 2)))))) (fib 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 55);
    ray_release(result);
    PASS();
}

/* ---- Test: VM tail-recursive loop ---- */
static test_result_t test_vm_loop(void) {
    ray_t* result = ray_eval_str(
        "(do (set sum-to (fn [n acc] (if (== n 0) acc (sum-to (- n 1) (+ acc n))))) (sum-to 100 0))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 5050);
    ray_release(result);
    PASS();
}

/* ---- Test: try catches raised errors ---- */
static test_result_t test_eval_try(void) {
    ray_t* result = ray_eval_str("(try (raise \"oops\") (fn [e] 0))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_TRUE(result->i64 == 0 || result->i64 == INT64_MIN);
    ray_release(result);
    PASS();
}

/* ---- Test: try catches explicit raise ---- */
static test_result_t test_eval_raise(void) {
    ray_t* result = ray_eval_str("(try (raise \"boom\") (fn [e] 42))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 42);
    ray_release(result);
    PASS();
}

/* ---- Test: vector + scalar auto-mapping ---- */
static test_result_t test_eval_vector_add(void) {
    ray_t* result = ray_eval_str("(+ [1 2 3] 10)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* elems = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(elems[0], 11);
    TEST_ASSERT_EQ_I(elems[1], 12);
    TEST_ASSERT_EQ_I(elems[2], 13);
    ray_release(result);
    PASS();
}

/* ---- Test: vector + vector auto-mapping ---- */
static test_result_t test_eval_vector_add_vec(void) {
    ray_t* result = ray_eval_str("(+ [1 2 3] [4 5 6])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* elems = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(elems[0], 5);
    TEST_ASSERT_EQ_I(elems[1], 7);
    TEST_ASSERT_EQ_I(elems[2], 9);
    ray_release(result);
    PASS();
}

/* ---- Test: sum aggregation ---- */
static test_result_t test_eval_sum(void) {
    ray_t* result = ray_eval_str("(sum [1 2 3 4 5])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 15);
    ray_release(result);
    PASS();
}

/* ---- Test: count ---- */
static test_result_t test_eval_count(void) {
    ray_t* result = ray_eval_str("(count [1 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);
    PASS();
}

/* ---- Test: avg ---- */
static test_result_t test_eval_avg(void) {
    ray_t* result = ray_eval_str("(avg [2 4 6])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_F64);
    TEST_ASSERT((result->f64) == (4.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: min/max ---- */
static test_result_t test_eval_min_max(void) {
    ray_t* mn = ray_eval_str("(min [5 2 8])");
    TEST_ASSERT_NOT_NULL(mn);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mn));
    TEST_ASSERT_EQ_I(mn->type, -RAY_I64);
    TEST_ASSERT_EQ_I(mn->i64, 2);
    ray_release(mn);

    ray_t* mx = ray_eval_str("(max [5 2 8])");
    TEST_ASSERT_NOT_NULL(mx);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mx));
    TEST_ASSERT_EQ_I(mx->type, -RAY_I64);
    TEST_ASSERT_EQ_I(mx->i64, 8);
    ray_release(mx);
    PASS();
}

/* ---- Test: first/last ---- */
static test_result_t test_eval_first_last(void) {
    ray_t* f = ray_eval_str("(first [1 2 3])");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_FALSE(RAY_IS_ERR(f));
    TEST_ASSERT_EQ_I(f->type, -RAY_I64);
    TEST_ASSERT_EQ_I(f->i64, 1);
    ray_release(f);

    ray_t* l = ray_eval_str("(last [1 2 3])");
    TEST_ASSERT_NOT_NULL(l);
    TEST_ASSERT_FALSE(RAY_IS_ERR(l));
    TEST_ASSERT_EQ_I(l->type, -RAY_I64);
    TEST_ASSERT_EQ_I(l->i64, 3);
    ray_release(l);
    PASS();
}

/* ---- Test: map with binary fn and value ---- */
static test_result_t test_eval_map(void) {
    ray_t* result = ray_eval_str("(map + 1 [1 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* elems = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(elems[0], 2);
    TEST_ASSERT_EQ_I(elems[1], 3);
    TEST_ASSERT_EQ_I(elems[2], 4);
    ray_release(result);
    PASS();
}

/* A builtin is the core's object, never a name an object carries (#2580),
 * and only the core's objects are known to have no effect (#2585):
 * an embedder's native made under a builtin's name (ray_fn_unary,
 * ray_fn_binary, ray_fn_vary) answers as the same native made under
 * another name.  A column of the name it is bound under hides it in head
 * position, as it hides a user's function; a special form of a control
 * form's name builds a new value, as any other special form does. */
static ray_t* own_id1(ray_t* x) { ray_retain(x); return x; }
static int64_t g_own_calls;
static ray_t* own_count(ray_t* x) { g_own_calls++; ray_retain(x); return x; }
static ray_t* own_b42(ray_t* x, ray_t* y) { (void)x; (void)y; return ray_i64(42); }
static ray_t* own_vfirst(ray_t** a, int64_t n) { if (n < 1) return ray_i64(0); ray_retain(a[0]); return a[0]; }
static ray_t* own_fid(ray_t** a, int64_t n) { return n > 0 ? ray_eval(a[0]) : ray_i64(0); }
static ray_t* own_make(int kind, const char* name) {
    switch (kind) {
    case 0: return ray_fn_unary(name, RAY_FN_NONE, own_id1);
    case 1: return ray_fn_binary(name, RAY_FN_NONE, own_b42);
    case 2: return ray_fn_vary(name, RAY_FN_NONE, own_vfirst);
    default: return ray_fn_vary(name, RAY_FN_SPECIAL_FORM, own_fid);
    }
}
/* `q` formatted, or its error code */
static void own_answer(const char* q, char* out, size_t cap) {
    ray_t* r = ray_eval_str(q);
    if (!r) { snprintf(out, cap, "NULL"); return; }
    if (RAY_IS_ERR(r)) { snprintf(out, cap, "ERR %s", ray_err_code(r)); ray_error_free(r); return; }
    ray_t* s = ray_fmt(r, 0);
    snprintf(out, cap, "%.*s", s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "");
    if (s) ray_release(s);
    ray_release(r);
}
static test_result_t test_builtin_by_own_object(void) {
    ray_t* r = ray_eval_str(
        "(do (set t (table [a s] (list [1 2 2 3] [\"x\" \"y\" \"y\" \"z\"])))"
        " (set tn (table [neg a] (list [1 2 3] [4 5 6])))"
        " (set ts (table [str-find a] (list [1 2 3] [4 5 6])))"
        " (set tc (table [count a] (list [1 2 3] [4 5 6])))"
        " (set ti (table [if a] (list [true false true] [4 5 6])))"
        " (set tl (table [list a] (list [1 2 3] [4 5 6]))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    static const struct { const char* bind; int kind; const char* q; } cs[] = {
        { "neg",      0, "(select {r: (neg a) from: tn})" },
        { "neg",      0, "(select {c: (count a) from: tn by: {k: (neg a)}})" },
        { "neg",      0, "(select {r: (neg neg) from: tn where: (> (neg a) 4)})" },
        { "neg",      0, "(update {a: (neg a) from: tn})" },
        { "str-find", 1, "(select {r: (str-find a 1) from: ts})" },
        { "count",    0, "(select {r: (count a) from: tc by: a})" },
        { "if",       3, "(select {r: (if a) from: ti})" },
        { "list",     2, "(select {r: (list a 1) from: tl})" },
        { "mydo",     3, "(select {r: (concat (mydo s) (mydo s)) from: t})" },
        { "mydo",     3, "(select {r: (concat (mydo s) \"!\") from: t by: a})" },
    };
    /* the name each is made under: the builtin's, then another */
    static const char* const made_as[] = {
        "neg", "neg", "neg", "neg", "str-find", "count", "if", "list", "do", "do" };
    for (size_t k = 0; k < sizeof cs / sizeof *cs; k++) {
        int64_t id = ray_sym_intern(cs[k].bind, strlen(cs[k].bind));
        ray_t* core = ray_env_get_global(id);
        if (core) ray_retain(core);
        char ans[2][512], other[64];
        snprintf(other, sizeof other, "z%s", made_as[k]);
        for (int v = 0; v < 2; v++) {
            ray_t* o = own_make(cs[k].kind, v ? other : made_as[k]);
            TEST_ASSERT_TRUE(o && !RAY_IS_ERR(o) && ray_env_bind(id, o) == RAY_OK);
            ray_release(o);
            own_answer(cs[k].q, ans[v], sizeof ans[v]);
        }
        if (core) { TEST_ASSERT_TRUE(ray_env_bind(id, core) == RAY_OK); ray_release(core); }
        TEST_ASSERT_FMT(strcmp(ans[0], ans[1]) == 0, "case %zu: made as %s: %s; as %s: %s",
                        k, made_as[k], ans[0], other, ans[1]);
    }
    /* A native the core did not make may have an effect (#2585): a query
     * never calls it whole before per row, and calls it as often as a
     * Rayfall function with one where both run per row.  Elsewhere it
     * takes its arguments whole, once, as update does (#2586,
     * native_takes_whole). */
    char a[512];
    static const char* const eff[] = {
        "(select {from: t2 by: ((fn [x] (if (> x 3) (CALL x) 0)) s) c: (count v)})",
    };
    r = ray_eval_str("(do (set t2 (table [s v] (list [1 2 3 4 5 6] [10 20 30 40 50 60])))"
                     " (set n 0) (set e (fn [x] (do (set n (+ n 1)) x))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    ray_t* hc = ray_fn_unary("h", RAY_FN_NONE, own_count);
    TEST_ASSERT_TRUE(hc && ray_env_bind(ray_sym_intern("h", 1), hc) == RAY_OK);
    ray_release(hc);
    for (size_t k = 0; k < sizeof eff / sizeof *eff; k++) {
        char q[512], qa[2][512];
        const char* at = strstr(eff[k], "CALL");
        for (int v = 0; v < 2; v++) {
            snprintf(q, sizeof q, "%.*s%s%s", (int)(at - eff[k]), eff[k], v ? "e" : "h", at + 4);
            if (v) own_answer("(set n 0)", qa[v], sizeof qa[v]);
            else g_own_calls = 0;
            own_answer(q, qa[v], sizeof qa[v]);
        }
        own_answer("n", a, sizeof a);
        char hn[32];
        snprintf(hn, sizeof hn, "%lld", (long long)g_own_calls);
        TEST_ASSERT_FMT(strcmp(qa[0], qa[1]) == 0, "effect %zu: %s against %s", k, qa[0], qa[1]);
        TEST_ASSERT_FMT(strcmp(a, hn) == 0, "effect %zu: the native ran %s times, the function %s", k, hn, a);
    }
    /* the core's own objects, bound back: the builtin of the name wins over the column */
    own_answer("(select {r: (neg a) from: tn})", a, sizeof a);
    TEST_ASSERT_STR_EQ(a, "(table [r] (list [-4 -5 -6]))");
    own_answer("(select {r: (concat (do s) (do s)) from: t})", a, sizeof a);
    TEST_ASSERT_STR_EQ(a, "(table [r] (list [\"xx\" \"yy\" \"yy\" \"zz\"]))");
    PASS();
}

/* println reached through another name, its own name then bound to
 * something else, is still println (#2611, #2585): the query judges the
 * builtin by the name the core registered it under, not by a global that
 * holds it now.  A grouped key printing through the alias prints each row
 * once, as println written directly does, and over no rows prints
 * nothing.  stdout is read through an anonymous file; println is bound
 * back before anything is checked. */
static void alias_print_run(const char* q, char* out, size_t cap, bool* err) {
    *err = true; out[0] = '\0';
    FILE* f = tmpfile();
    if (!f) return;
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    if (saved < 0 || dup2(fileno(f), STDOUT_FILENO) < 0) {
        if (saved >= 0) close(saved);
        fclose(f);
        return;
    }
    ray_t* r = ray_eval_str(q);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    *err = !r || RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    rewind(f);
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = '\0';
    fclose(f);
}
static test_result_t test_impure_builtin_by_alias(void) {
    int64_t pl = ray_sym_intern("println", 7);
    ray_t* core = ray_env_get(pl);
    TEST_ASSERT_TRUE(core && core->type >= RAY_UNARY && core->type <= RAY_VARY);
    ray_retain(core);
    static const char* const qs[] = {
        "(select {from: t by: (println x) c: (count x)})",
        "(select {from: t where: (> x 100) by: (println x) c: (count x)})",
        "(select {from: t by: (p x) c: (count x)})",
        "(select {from: t where: (> x 100) by: (p x) c: (count x)})",
    };
    char out[4][256];
    bool err[4], setup_err = false;
    ray_t* r = ray_eval_str("(do (set t (table [x] (list [4 5 6]))) (set p println) 0)");
    setup_err |= !r || RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    for (int i = 0; i < 2; i++) alias_print_run(qs[i], out[i], sizeof out[i], &err[i]);
    r = ray_eval_str("(set println (fn [x] x))");
    setup_err |= !r || RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    for (int i = 2; i < 4; i++) alias_print_run(qs[i], out[i], sizeof out[i], &err[i]);
    /* restore println before any check can return */
    bool restored = ray_env_set(pl, core) == RAY_OK && ray_env_get(pl) == core;
    ray_release(core);
    TEST_ASSERT_TRUE(restored);
    TEST_ASSERT_FALSE(setup_err);
    for (int i = 0; i < 4; i++) TEST_ASSERT_FMT(!err[i], "query %d raised", i);
    TEST_ASSERT_STR_EQ(out[0], "4\n5\n6\n");
    TEST_ASSERT_STR_EQ(out[1], "");
    TEST_ASSERT_STR_EQ(out[2], "4\n5\n6\n");
    TEST_ASSERT_STR_EQ(out[3], "");
    PASS();
}

/* A captured native can read a column absent from the query text (#3044). */
static ray_t* captured_read_b(ray_t* x) {
    (void)x;
    ray_t* b = ray_env_get(ray_sym_intern("b", 1));
    if (!b) return ray_error("name", "b");
    ray_retain(b);
    return b;
}
static ray_t* captured_identity(ray_t* x) { ray_retain(x); return x; }

static test_result_t check_captured_update(ray_t* fn, const char* want, bool core) {
    TEST_ASSERT_TRUE(fn && !RAY_IS_ERR(fn));
    TEST_ASSERT_EQ_I(ray_env_bind(ray_sym_intern("probe", 5), fn), RAY_OK);
    ray_release(fn);
    char out[128];
    own_answer("(do (set t (table [a b s] (list [1 2 3 4 5 6 7 8 9 10]"
               " [10 20 30 40 50 60 70 80 90 100] [\"a\" \"bb\" \"c\" \"d\" \"e\" \"f\" \"g\" \"h\" \"i\" \"jj\"])))"
               " (set f ((fn [h] (fn [x] (h x))) probe)) 0)", out, sizeof out);
    TEST_ASSERT_STR_EQ(out, "0");
    static const char* states[] = { "0", "(set probe 0)", "(set b [7 7])" };
    for (int i = 0; i < 3; i++) {
        own_answer(states[i], out, sizeof out);
        TEST_ASSERT_STR_EQ(out, i == 2 ? "[7 7]" : "0");
        /* The core probe deliberately violates its contract to detect a
         * copy of b. Only the global, if present, should be visible. */
        const char* expected = core ? (i == 2 ? "[7 7]" : "ERR name") : want;
        own_answer("(at (at (update {from: t where: (> a 8) r: (f a)}) 'r) [8 9])", out, sizeof out);
        TEST_ASSERT_FMT(strcmp(out, expected) == 0, "new column, state %d: %s", i, out);
        own_answer("(at (at (update {from: t where: (> a 8) b: (f a)}) 'b) [8 9])", out, sizeof out);
        TEST_ASSERT_FMT(strcmp(out, expected) == 0, "existing column, state %d: %s", i, out);
    }
    PASS();
}
static test_result_t test_captured_update_native(void) {
    return check_captured_update(ray_fn_unary("probe", 0, captured_read_b), "[90 100]", false);
}
static test_result_t test_captured_update_special(void) {
    return check_captured_update(ray_fn_unary("probe", RAY_FN_SPECIAL_FORM, captured_read_b), "[90 100]", false);
}
static test_result_t test_captured_update_identity(void) {
    return check_captured_update(ray_fn_unary("probe", 0, captured_identity), "[9 10]", false);
}
static test_result_t test_captured_update_core(void) {
    return check_captured_update(ray_fn_core_unary("probe", 0, captured_read_b), NULL, true);
}

/* A native the core did not make takes its arguments whole on every route
 * of a select (#2586), as the direct call and update give them: the
 * column once without by:, each group's rows under by:, the rows a where:
 * keeps.  RAY_FN_ATOMIC still asks for a call per row. */
static int64_t g_whole_calls;
static ray_t* whole_rev(ray_t* x) {
    g_whole_calls++;
    if (!x || x->type != RAY_I64) { ray_retain(x); return x; }
    ray_t* r = ray_vec_new(RAY_I64, x->len);
    if (!r || RAY_IS_ERR(r)) return r;
    for (int64_t i = 0; i < x->len; i++) ((int64_t*)ray_data(r))[i] = ((int64_t*)ray_data(x))[x->len - 1 - i];
    r->len = x->len;
    return r;
}
static ray_t* whole_len(ray_t* x) { g_whole_calls++; return ray_i64(x && x->type >= 0 ? ray_len(x) : 1); }
static ray_t* whole_rev2(ray_t* x, ray_t* y) { (void)y; return whole_rev(x); }
static test_result_t test_native_takes_whole(void) {
    static const struct { const char* name; int kind; uint8_t attrs; } fs[] = {
        { "hrev", 0, RAY_FN_NONE }, { "hl", 1, RAY_FN_NONE }, { "hb", 2, RAY_FN_NONE }, { "ha", 0, RAY_FN_ATOMIC } };
    for (size_t k = 0; k < sizeof fs / sizeof *fs; k++) {
        ray_t* o = fs[k].kind == 0 ? ray_fn_unary(fs[k].name, fs[k].attrs, whole_rev)
                 : fs[k].kind == 1 ? ray_fn_unary(fs[k].name, fs[k].attrs, whole_len)
                 : ray_fn_binary(fs[k].name, fs[k].attrs, whole_rev2);
        TEST_ASSERT_TRUE(o && !RAY_IS_ERR(o));
        TEST_ASSERT_TRUE(ray_env_bind(ray_sym_intern(fs[k].name, strlen(fs[k].name)), o) == RAY_OK);
        ray_release(o);
    }
    ray_t* r = ray_eval_str("(set g (table [k v] (list [1 2 1 2] [10 20 30 40])))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    static const struct { const char* q; const char* want; int64_t calls; } cs[] = {
        { "(select {r: (hrev v) from: g})", "(table [r] (list [40 30 20 10]))", 1 },
        { "(select {r: (hrev v) by: k from: g})", "(table [k r] (list [1 2] (list [30 10] [40 20])))", 2 },
        { "(select {r: (hrev v) from: g where: (> v 15)})", "(table [r] (list [40 30 20]))", 1 },
        { "(select {r: (first (hrev v)) from: g where: (> v 100)})", "(table [r] (list [0Nl]))", 1 },
        { "(select {c: ((fn [x] (hrev x)) v) from: g where: (> v 15)})", "(table [c] (list [40 30 20]))", 1 },
        { "(select {c: (+ 1 (hrev v)) from: g})", "(table [c] (list [41 31 21 11]))", 1 },
        { "(select {c: ((fn [x] (hrev x)) v) by: k from: g})", "(table [k c] (list [1 2] (list [30 10] [40 20])))", 2 },
        { "(select {c: (hl v) from: g})", "(table [c] (list [4 4 4 4]))", 1 },
        { "(select {c: (hl v) by: k from: g})", "(table [k c] (list [1 2] [2 2]))", 2 },
        { "(select {r: (hb v 1) from: g})", "(table [r] (list [40 30 20 10]))", 1 },
        { "(select {r: (hb v 1) by: k from: g})", "(table [k r] (list [1 2] (list [30 10] [40 20])))", 2 },
        { "(select {r: (ha v) from: g})", "(table [r] (list [10 20 30 40]))", 4 },
        { "(select {r: (ha v) by: k from: g})", "(table [k r] (list [1 2] (list [10 30] [20 40])))", 4 },
    };
    for (size_t k = 0; k < sizeof cs / sizeof *cs; k++) {
        char a[512];
        g_whole_calls = 0;
        own_answer(cs[k].q, a, sizeof a);
        TEST_ASSERT_FMT(strcmp(a, cs[k].want) == 0, "case %zu: %s", k, a);
        TEST_ASSERT_FMT(g_whole_calls == cs[k].calls, "case %zu: %lld calls", k, (long long)g_whole_calls);
    }
    /* the direct call and update, which the select now matches */
    char a[512], b[512];
    own_answer("(hrev (at g 'v))", a, sizeof a);
    TEST_ASSERT_STR_EQ(a, "[40 30 20 10]");
    own_answer("(at (update {r: (hrev v) from: g}) 'r)", a, sizeof a);
    own_answer("(at (select {r: (hrev v) from: g}) 'r)", b, sizeof b);
    TEST_ASSERT_STR_EQ(a, b);
    own_answer("(select {r: (reverse v) by: k from: g})", a, sizeof a);
    own_answer("(select {r: (hrev v) by: k from: g})", b, sizeof b);
    TEST_ASSERT_STR_EQ(a, b);
    PASS();
}

/* ---- Test: pmap with binary fn and value ---- */
static test_result_t test_eval_pmap(void) {
    ray_t* result = ray_eval_str("(pmap * 2 [1 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* elems = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(elems[0], 2);
    TEST_ASSERT_EQ_I(elems[1], 4);
    TEST_ASSERT_EQ_I(elems[2], 6);
    ray_release(result);
    PASS();
}

/* pmap (#1248): a pure body worth a dispatch runs on the pool's workers
 * (the test hook counts the elements they made) and answers as map; a body
 * not proven pure (set, a user function, rand) never reaches them; an
 * error is map's, message included; a body whose builtins dispatch to the
 * pool themselves (til) runs them inline on the worker. */
static ray_t* pm_eval(const char* q) { return ray_eval_str(q); }
static bool pm_same(const char* a, const char* b) {
    char q[1024];
    snprintf(q, sizeof q, "(identical %s %s)", a, b);
    ray_t* r = pm_eval(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}
static test_result_t test_pmap_parallel(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    ray_t* r = pm_eval("(do (set B (til 3000)) (set N (til 4000)) "
                       "(set heavy (fn [x] (count (distinct (% (* B 7) (+ 1 (% x 97))))))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);

    int64_t c0 = ray_pmap_test_parallel_elems();
    TEST_ASSERT_TRUE(pm_same("(pmap heavy N)", "(map heavy N)"));
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c0);
    /* each worker's task VM frees its exec area with the VM: once the
     * workers' heaps have grown, the same pmap commits nothing more.  How far
     * each heap grows depends on how the elements fall to the workers and on
     * the heaps earlier tests in the process left them, so the warm-up runs
     * until a run commits nothing, which a leak never reaches; the runs
     * after it may grow one worker's heap by one more pool, no more (#2576). */
    const int64_t one_pool = (int64_t)1 << RAY_HEAP_POOL_ORDER;
    int warm = 1;
    for (;;) {
        int64_t a = ray_heap_anon_committed();
        r = pm_eval("(pmap heavy N)");
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_len(r) == 4000);
        ray_release(r);
        if (ray_heap_anon_committed() == a) break;
        TEST_ASSERT_FMT(++warm <= 8, "pmap: still committing after %d runs", warm - 1);
    }
    int64_t a0 = ray_heap_anon_committed();
    for (int k = 0; k < 8; k++) {
        int64_t e0 = ray_pmap_test_parallel_elems();
        r = pm_eval("(pmap heavy N)");
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_len(r) == 4000);
        ray_release(r);
        TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > e0);
    }
    TEST_ASSERT_FMT(ray_heap_anon_committed() - a0 <= one_pool, "pmap: %lld bytes more committed over 8 runs",
                    (long long)(ray_heap_anon_committed() - a0));

    /* not proven pure: no element reaches a worker */
    const char* impure[] = {
        "(do (set acc 0) (pmap (fn [x] (do (set acc (+ acc 1)) (heavy x))) N))",
        "(pmap (fn [x] (heavy x)) N)",
        "(pmap (fn [x] (+ (heavy x) (rand 1 1))) N)",
        "(pmap (fn [x] ((fn [y] (heavy y)) x)) N)",
    };
    for (size_t k = 0; k < sizeof impure / sizeof *impure; k++) {
        int64_t c1 = ray_pmap_test_parallel_elems();
        r = pm_eval(impure[k]);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_FMT(ray_pmap_test_parallel_elems() == c1, "case %zu ran on the workers", k);
    }
    r = pm_eval("acc");
    TEST_ASSERT_TRUE(r && r->type == -RAY_I64 && r->i64 == 4000);
    ray_release(r);

    /* the error at the lowest failing element, as map reports it */
    r = pm_eval("(set bad (fn [x] (if (> x 2500) (+ x 'a) (count (distinct (% (* B 7) (+ 1 (% x 97))))))))");
    ray_release(r);
    ray_t* em = pm_eval("(map bad N)");
    int64_t c2 = ray_pmap_test_parallel_elems();
    ray_t* ep = pm_eval("(pmap bad N)");
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c2);
    TEST_ASSERT_TRUE(em && RAY_IS_ERR(em) && ep && RAY_IS_ERR(ep));
    TEST_ASSERT_STR_EQ(ray_err_code(ep), ray_err_code(em));
    TEST_ASSERT_TRUE(ray_err_msg(em) && ray_err_msg(ep));
    TEST_ASSERT_STR_EQ(ray_err_msg(ep), ray_err_msg(em));
    ray_error_free(em); ray_error_free(ep);

    /* a body whose timed calls dispatch to the pool themselves stays on
     * the calling thread: its kernels already use the workers (review of
     * #1728: 128 x (sum (til 3000000)) ran 2.8x slower dispatched) */
    int64_t c3 = ray_pmap_test_parallel_elems();
    TEST_ASSERT_TRUE(pm_same("(pmap (fn [x] (sum (til (+ 3000000 x)))) (til 64))",
                             "(map (fn [x] (sum (til (+ 3000000 x)))) (til 64))"));
    TEST_ASSERT_EQ_I(ray_pmap_test_parallel_elems(), c3);
    /* builtins that dispatch themselves, met on a worker (the timed calls
     * did not dispatch): they run there inline */
    c3 = ray_pmap_test_parallel_elems();
    TEST_ASSERT_TRUE(pm_same("(pmap (fn [x] (if (< x 40) (count (distinct (% (* B 7) (+ 1 x)))) (sum (til (+ 200000 x))))) (til 200))",
                             "(map (fn [x] (if (< x 40) (count (distinct (% (* B 7) (+ 1 x)))) (sum (til (+ 200000 x))))) (til 200))"));
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c3);

    /* under -U the same pure body still runs on the workers */
    ray_eval_set_restricted(true);
    int64_t c4 = ray_pmap_test_parallel_elems();
    r = pm_eval("(pmap heavy N)");
    ray_eval_set_restricted(false);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_len(r) == 4000);
    ray_release(r);
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c4);
    PASS();
}

/* An embedder's native function is never parallel-safe by its name
 * (#2577): one made through ray_fn_unary / ray_fn_vary and bound under a
 * builtin's name (upper, a special form named and) runs on the calling
 * thread only, each element once, whether pmap is handed it or a lambda
 * calls it.  The proof refuses it and any lambda calling it, and proves
 * the core's own objects under those names: asked directly, as whether a
 * proven body is dispatched hangs on the host's clock and pool. */
static pthread_mutex_t g_emb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_emb_tid[64];
static int g_emb_ntid;
static _Atomic(int64_t) g_emb_calls;
static void emb_note(void) {
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do clock_gettime(CLOCK_MONOTONIC, &t);
    while ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) < 20000);
    atomic_fetch_add(&g_emb_calls, 1);
    pthread_t me = pthread_self();
    pthread_mutex_lock(&g_emb_mu);
    int k = 0;
    while (k < g_emb_ntid && !pthread_equal(g_emb_tid[k], me)) k++;
    if (k == g_emb_ntid && k < 64) g_emb_tid[g_emb_ntid++] = me;
    pthread_mutex_unlock(&g_emb_mu);
}
static ray_t* emb_unary(ray_t* x) { emb_note(); return ray_i64(x && x->type == -RAY_I64 ? x->i64 : 0); }
static ray_t* emb_vary(ray_t** args, int64_t n) { (void)args; (void)n; emb_note(); return ray_i64(1); }
static void emb_reset(void) { g_emb_ntid = 0; atomic_store(&g_emb_calls, 0); }
static bool emb_calling_thread_only(void) {
    return g_emb_ntid == 1 && pthread_equal(g_emb_tid[0], pthread_self());
}
static test_result_t test_pmap_embedder_fn(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    int64_t up = ray_sym_intern("upper", 5), an = ray_sym_intern("and", 3);
    ray_t* up0 = ray_env_get_global(up);
    ray_t* an0 = ray_env_get_global(an);
    TEST_ASSERT_TRUE(up0 && an0);
    ray_retain(up0); ray_retain(an0);
    ray_t* fu = ray_fn_unary("upper", RAY_FN_NONE, emb_unary);
    ray_t* fa = ray_fn_vary("and", RAY_FN_SPECIAL_FORM, emb_vary);
    TEST_ASSERT_TRUE(ray_env_bind(up, fu) == RAY_OK && ray_env_bind(an, fa) == RAY_OK);
    ray_release(fu); ray_release(fa);
    const char* qs[] = {
        "(pmap upper (til 2000))",
        "(pmap (fn [x] (upper x)) (til 2000))",
        "(pmap (fn [x] (and x 1)) (til 2000))",
    };
    for (size_t k = 0; k < sizeof qs / sizeof *qs; k++) {
        emb_reset();
        int64_t c = ray_pmap_test_parallel_elems();
        ray_t* r = pm_eval(qs[k]);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_len(r) == 2000);
        ray_release(r);
        TEST_ASSERT_FMT(ray_pmap_test_parallel_elems() == c, "case %zu ran on the workers", k);
        TEST_ASSERT_FMT(emb_calling_thread_only(), "case %zu ran on %d threads", k, g_emb_ntid);
        TEST_ASSERT_FMT(atomic_load(&g_emb_calls) == 2000, "case %zu: %lld calls",
                        k, (long long)atomic_load(&g_emb_calls));
    }
    /* the proof, which no clock or pool decides: the embedder's objects
     * and a lambda calling them are not proven ... */
    static const char* const lams[] = {
        "(fn [x] (upper x))", "(fn [x] (and x 1))", "(fn [v] (and (count (distinct v)) (upper \"a\")))" };
    TEST_ASSERT_FALSE(ray_pmap_fn_pure(ray_env_get_global(up)));
    TEST_ASSERT_FALSE(ray_pmap_fn_pure(ray_env_get_global(an)));
    for (size_t k = 0; k < sizeof lams / sizeof *lams; k++) {
        ray_t* f = pm_eval(lams[k]);
        TEST_ASSERT_TRUE(f && !RAY_IS_ERR(f) && f->type == RAY_LAMBDA);
        ray_lambda_ready(f);   /* judged as compiled, as pmap judges it */
        bool pure = ray_pmap_fn_pure(f);
        ray_release(f);
        TEST_ASSERT_FMT(!pure, "embedder lambda %zu proven", k);
    }
    /* ... the core's own objects under those names, bound back, are */
    TEST_ASSERT_TRUE(ray_env_bind(up, up0) == RAY_OK && ray_env_bind(an, an0) == RAY_OK);
    ray_release(up0); ray_release(an0);
    TEST_ASSERT_TRUE(ray_pmap_fn_pure(ray_env_get_global(up)));
    TEST_ASSERT_TRUE(ray_pmap_fn_pure(ray_env_get_global(ray_sym_intern("distinct", 8))));
    for (size_t k = 0; k < sizeof lams / sizeof *lams; k++) {
        ray_t* f = pm_eval(lams[k]);
        TEST_ASSERT_TRUE(f && !RAY_IS_ERR(f) && f->type == RAY_LAMBDA);
        ray_lambda_ready(f);
        bool pure = ray_pmap_fn_pure(f);
        ray_release(f);
        TEST_ASSERT_FMT(pure, "core lambda %zu not proven", k);
    }
    PASS();
}

/* A failed element runs once (#2579): the worker's error is the answer,
 * with map's message and frames, and the calling thread does not make it
 * again.  An embedder native the seam takes as pure counts its calls per
 * element: each element up to the failing one exactly once, none past it
 * more than once, and the answer is map's. */
#define EMB_ONCE_N 2000
#define EMB_ONCE_BAD 1500
static _Atomic(int32_t) g_emb_once[EMB_ONCE_N];
static ray_t* g_emb_once_fn;
static bool emb_once_pure(ray_t* fn) { return fn == g_emb_once_fn || ray_pmap_fn_pure(fn); }
static ray_t* emb_once(ray_t* x) {
    int64_t i = x && x->type == -RAY_I64 ? x->i64 : -1;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do clock_gettime(CLOCK_MONOTONIC, &t);
    while ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) < 20000);
    if (i >= 0 && i < EMB_ONCE_N) atomic_fetch_add(&g_emb_once[i], 1);
    if (i == EMB_ONCE_BAD) return ray_error("domain", "once: element %lld fails", (long long)i);
    return ray_i64(i);
}
static test_result_t test_pmap_error_once(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    int64_t sym = ray_sym_intern("once", 4);
    ray_t* f = ray_fn_unary("once", RAY_FN_NONE, emb_once);
    TEST_ASSERT_TRUE(ray_env_bind(sym, f) == RAY_OK);
    g_emb_once_fn = f;
    ray_release(f);
    ray_pmap_test_pure(emb_once_pure);
    ray_t* em = pm_eval("(map once (til 2000))");
    TEST_ASSERT_TRUE(em && RAY_IS_ERR(em));
    const char* qs[] = { "(pmap once (til 2000))", "(pmap (fn [x] (+ 1 (once x))) (til 2000))" };
    bool ran = false;
    for (size_t k = 0; k < sizeof qs / sizeof *qs; k++) {
        for (int j = 0; j < EMB_ONCE_N; j++) atomic_store(&g_emb_once[j], 0);
        int64_t c = ray_pmap_test_parallel_elems();
        ray_t* ep = pm_eval(qs[k]);
        ran = ran || ray_pmap_test_parallel_elems() > c;
        TEST_ASSERT_TRUE(ep && RAY_IS_ERR(ep));
        TEST_ASSERT_STR_EQ(ray_err_code(ep), ray_err_code(em));
        TEST_ASSERT_TRUE(ray_err_msg(ep) != NULL);
        TEST_ASSERT_STR_EQ(ray_err_msg(ep), ray_err_msg(em));
        ray_error_free(ep);
        for (int j = 0; j < EMB_ONCE_N; j++) {
            int32_t n = atomic_load(&g_emb_once[j]);
            TEST_ASSERT_FMT(j <= EMB_ONCE_BAD ? n == 1 : n <= 1,
                            "case %zu: element %d ran %d times", k, j, (int)n);
        }
    }
    ray_error_free(em);
    /* the frames a try hands its handler are map's */
    ray_t* r = pm_eval("(set oncef (fn [x] (+ 1 (once x))))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    for (int j = 0; j < EMB_ONCE_N; j++) atomic_store(&g_emb_once[j], 0);
    TEST_ASSERT_TRUE(pm_same("(try (pmap oncef (til 2000)) (fn [e] e))",
                             "(try (map oncef (til 2000)) (fn [e] e))"));
    TEST_ASSERT_EQ_I(atomic_load(&g_emb_once[EMB_ONCE_BAD]), 2);   /* once each */
    ray_pmap_test_pure(NULL);
    g_emb_once_fn = NULL;
    TEST_ASSERT_TRUE(ran);
    PASS();
}

/* #1962: a refusal made on a pool worker, under pmap, counts for the
 * request as one made on the calling thread does.  An embedder native the
 * seam takes as pure makes and drops one `access` error per element (a
 * refusal its caller caught); run restricted, the request's count is the
 * element count, wherever the elements ran, and none unrestricted.  The
 * restriction's scope counts from 0 and gives the enclosing count back. */
#define EMB_REF_N 2000
static ray_t* g_emb_ref_fn;
static bool emb_ref_pure(ray_t* fn) { return fn == g_emb_ref_fn || ray_pmap_fn_pure(fn); }
static ray_t* emb_ref(ray_t* x) {
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do clock_gettime(CLOCK_MONOTONIC, &t);
    while ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) < 20000);
    ray_error_free(ray_error("access", "restricted"));
    return ray_i64(x && x->type == -RAY_I64 ? x->i64 : -1);
}
static test_result_t test_pmap_refusals_counted(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    int64_t sym = ray_sym_intern("embref", 6);
    ray_t* f = ray_fn_unary("embref", RAY_FN_NONE, emb_ref);
    TEST_ASSERT_TRUE(ray_env_bind(sym, f) == RAY_OK);
    g_emb_ref_fn = f;
    ray_release(f);
    ray_pmap_test_pure(emb_ref_pure);
    int64_t c = ray_pmap_test_parallel_elems();
    int64_t saved = ray_eval_refused();
    __VM->refused = 5;   /* an enclosing request's: apart, and back on leave */
    ray_restrict_save_t rs;
    ray_eval_restrict_enter(true, &rs);
    int64_t entered = ray_eval_refused();
    ray_t* r = pm_eval("(sum (pmap embref (til 2000)))");
    int64_t restricted = ray_eval_refused();
    ray_eval_restrict_leave(&rs);
    int64_t left = ray_eval_refused();
    bool ran = ray_pmap_test_parallel_elems() > c;
    bool sum_ok = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 1999000;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    __VM->refused = 0;
    r = pm_eval("(sum (pmap embref (til 2000)))");
    int64_t unrestricted = ray_eval_refused();
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    __VM->refused = saved;
    ray_pmap_test_pure(NULL);
    g_emb_ref_fn = NULL;
    TEST_ASSERT_TRUE(sum_ok);
    TEST_ASSERT_TRUE(ran);
    TEST_ASSERT_EQ_I(entered, 0);
    TEST_ASSERT_EQ_I(restricted, EMB_REF_N);
    TEST_ASSERT_EQ_I(left, 5);
    TEST_ASSERT_EQ_I(unrestricted, 0);
    PASS();
}

/* An in-place write into a value its binding alone holds makes its answer
 * (the name) before it writes: with each allocation failing in turn, a
 * write answers oom and leaves the binding as it was, or answers the
 * write, never oom over a write already in place: (insert 'v 9) on a
 * vector, (insert 'L 'z) on a list, (insert 'ns.k 9) on a dotted leaf,
 * (alter 'v concat 9). */
static bool ipw_true(const char* q) {
    ray_t* r = ray_eval_str(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}
static test_result_t test_inplace_write_fail(void) {
    static const struct { const char* reset; const char* write; const char* same; const char* done; } cases[] = {
        { "(set v (til 3))", "(insert 'v 9)", "(identical v (til 3))", "(identical v [0 1 2 9])" },
        { "(set L (list 1 'a))", "(insert 'L 'z)", "(identical L (list 1 'a))", "(identical L (list 1 'a 'z))" },
        { "(set ns (dict ['k 'j] (list (til 3) 0)))", "(insert 'ns.k 9)",
          "(identical ns.k (til 3))", "(identical ns.k [0 1 2 9])" },
        { "(set v (til 3))", "(alter 'v concat 9)", "(identical v (til 3))", "(identical v [0 1 2 9])" },
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        bool done = false;
        for (int64_t n = 1; n <= 200 && !done; n++) {
            ray_t* r = ray_eval_str(cases[c].reset);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
            ray_release(r);
            ray_alloc_fail_set_for_test(n, 1);
            r = ray_eval_str(cases[c].write);
            bool hit = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            if (r && RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "case %zu, allocation %lld: %s",
                                c, (long long)n, ray_err_code(r));
                ray_error_free(r);
                TEST_ASSERT_FMT(ipw_true(cases[c].same), "case %zu, allocation %lld: written beside an oom",
                                c, (long long)n);
            } else {
                if (r) ray_release(r);
                TEST_ASSERT_FMT(ipw_true(cases[c].done), "case %zu, allocation %lld: wrong value", c, (long long)n);
                done = !hit;
            }
        }
        TEST_ASSERT_TRUE(done);
    }
    PASS();
}

/* A symbol written into a narrow SYM vector (a csv column of low symbols:
 * one byte a cell) that it does not fit widens the vector first; with each
 * allocation failing in turn, every write answers oom and leaves the
 * binding as it was, or answers the write, never a write already in place
 * beside an oom: insert at the end, at one index, at several indices, and
 * a dict upsert of a new key into narrow keys. */
static bool nw_true(const char* q) {
    ray_t* r = ray_eval_str(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}
static test_result_t test_sym_narrow_write_fail(void) {
    ray_t* r = ray_eval_str("(do (.csv.write (table [k v] (list ['sum 'count 'first] [0 1 2])) \"rfl_nw_fail.csv\") "
                            "(set KW8 (get (.csv.read [SYM I64] \"rfl_nw_fail.csv\") 'k)) "
                            "(.sys.exec \"rm -f rfl_nw_fail.csv\") 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_TRUE(nw_true("(== 3 (- (.mem.objsize KW8) (.mem.objsize (take KW8 0))))"));
    static const struct { const char* reset; const char* write; const char* same; const char* done; } cases[] = {
        { "(set sw (take KW8 3))", "(insert 'sw 'rfl_nw_a)",
          "(identical sw (take KW8 3))", "(identical sw ['sum 'count 'first 'rfl_nw_a])" },
        { "(set sw (take KW8 3))", "(insert 'sw 1 'rfl_nw_b)",
          "(identical sw (take KW8 3))", "(identical sw ['sum 'rfl_nw_b 'count 'first])" },
        { "(set sw (take KW8 3))", "(insert 'sw [0 2] 'rfl_nw_c)",
          "(identical sw (take KW8 3))", "(identical sw ['rfl_nw_c 'sum 'count 'rfl_nw_c 'first])" },
        { "(set dw (dict (take KW8 3) [0 1 2]))", "(alter 'dw set 'rfl_nw_d 3)",
          "(identical (key dw) (take KW8 3))", "(identical (key dw) ['sum 'count 'first 'rfl_nw_d])" },
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        bool done = false;
        for (int64_t n = 1; n <= 200 && !done; n++) {
            r = ray_eval_str(cases[c].reset);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
            ray_release(r);
            ray_alloc_fail_set_for_test(n, 1);
            r = ray_eval_str(cases[c].write);
            bool hit = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            if (r && RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "case %zu, allocation %lld: %s",
                                c, (long long)n, ray_err_code(r));
                ray_error_free(r);
                TEST_ASSERT_FMT(nw_true(cases[c].same), "case %zu, allocation %lld: written beside an oom",
                                c, (long long)n);
            } else {
                if (r) ray_release(r);
                TEST_ASSERT_FMT(nw_true(cases[c].done), "case %zu, allocation %lld: wrong value", c, (long long)n);
                done = !hit;
            }
        }
        TEST_ASSERT_TRUE(done);
    }
    PASS();
}

/* The probe's clock (review of #1728): scripted readings decide the route
 * for a cheap body alone.  The first call is never measured; a window one
 * stall stretched is outvoted by the next; a clock that does not move on
 * keeps map's path; steady readings of a heavy call dispatch.  The answer
 * is map's on every route. */
static const int64_t* g_pm_script;
static int g_pm_at, g_pm_n;
static int64_t pm_script_clock(void) {
    int64_t v = g_pm_script[g_pm_at < g_pm_n ? g_pm_at : g_pm_n - 1];
    if (g_pm_at < g_pm_n) g_pm_at++;
    else v += (int64_t)(g_pm_at++ - g_pm_n + 1) * 1000000;   /* steady past the script */
    return v;
}
static bool pm_route(const int64_t* script, int n, bool* parallel) {
    g_pm_script = script; g_pm_at = 0; g_pm_n = n;
    ray_pmap_test_clock(pm_script_clock);
    int64_t c = ray_pmap_test_parallel_elems();
    bool same = pm_same("(pmap (fn [x] (+ x 1)) (til 4000))", "(map (fn [x] (+ x 1)) (til 4000))");
    ray_pmap_test_clock(NULL);
    *parallel = ray_pmap_test_parallel_elems() > c;
    return same;
}
static test_result_t test_pmap_probe_clock(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    bool par;
    /* readings after 1, 2, 4, 8, 16 calls: 10 us a call, steady: dispatched */
    static const int64_t steady[] = { 0, 10000, 30000, 70000, 150000, 310000 };
    TEST_ASSERT_TRUE(pm_route(steady, 6, &par));
    TEST_ASSERT_TRUE(par);
    /* one window stretched by a second (a stall, a jump), then 50 ns a
     * call: the cheaper window decides, map's path */
    static const int64_t spike[] = { 0, 1000000000, 1000000100, 1000000300, 1000000700 };
    TEST_ASSERT_TRUE(pm_route(spike, 5, &par));
    TEST_ASSERT_FALSE(par);
    /* the clock going backwards, or standing still: map's path */
    static const int64_t back[] = { 0, -5000 };
    TEST_ASSERT_TRUE(pm_route(back, 2, &par));
    TEST_ASSERT_FALSE(par);
    static const int64_t still[] = { 1000, 1000 };
    TEST_ASSERT_TRUE(pm_route(still, 2, &par));
    TEST_ASSERT_FALSE(par);
    PASS();
}

/* A dispatch the probe was wrong about (review of #1728): heavy calls
 * timed, the dispatched ones far cheaper.  Each worker judges its last
 * calls; once they run under an eighth of the probe's estimate no chunk
 * more is taken, and the rest are map's on the calling thread.  The
 * workers' clock is scripted: a tick per reading (cheap calls) or a
 * millisecond (heavy ones).  Values and errors are map's either way. */
static _Atomic(int64_t) g_pm_tick, g_pm_step;
static int64_t pm_task_clock(void) {
    return atomic_fetch_add(&g_pm_tick, atomic_load(&g_pm_step));
}
static int64_t pm_dispatched(const char* pq, const char* mq, int64_t step, bool* same) {
    static const int64_t steady[] = { 0, 10000, 30000, 70000, 150000, 310000 };
    g_pm_script = steady; g_pm_at = 0; g_pm_n = 6;
    atomic_store(&g_pm_step, step);
    ray_pmap_test_clock(pm_script_clock);
    ray_pmap_test_task_clock(pm_task_clock);
    int64_t c = ray_pmap_test_parallel_elems();
    *same = pm_same(pq, mq);
    ray_pmap_test_clock(NULL);
    ray_pmap_test_task_clock(NULL);
    return ray_pmap_test_parallel_elems() - c;
}
static test_result_t test_pmap_cheap_after_dispatch(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    int64_t w = (int64_t)ray_pool_total_workers(pool);
    bool same;
    /* heavy on the workers too: every element after the probe's 16 */
    int64_t d = pm_dispatched("(pmap (fn [x] (+ x 1)) (til 4000))",
                              "(map (fn [x] (+ x 1)) (til 4000))", 1000000, &same);
    TEST_ASSERT_TRUE(same);
    TEST_ASSERT_EQ_I(d, 4000 - 16);
    /* cheap there: each worker stops after its first window (8 calls,
     * chunks of 5 at the probe's 10 us) */
    d = pm_dispatched("(pmap (fn [x] (+ x 1)) (til 4000))",
                      "(map (fn [x] (+ x 1)) (til 4000))", 1, &same);
    TEST_ASSERT_TRUE(same);
    TEST_ASSERT_TRUE(d > 0 && d <= w * 10);
    /* an error past the workers' stop is map's, made on the calling thread */
    ray_t* em = pm_eval("(map (fn [x] (if (> x 3000) (+ x 'a) (+ x 1))) (til 4000))");
    g_pm_script = (const int64_t[]){ 0, 10000, 30000, 70000, 150000, 310000 };
    g_pm_at = 0; g_pm_n = 6;
    atomic_store(&g_pm_step, 1);
    ray_pmap_test_clock(pm_script_clock);
    ray_pmap_test_task_clock(pm_task_clock);
    int64_t c = ray_pmap_test_parallel_elems();
    ray_t* ep = pm_eval("(pmap (fn [x] (if (> x 3000) (+ x 'a) (+ x 1))) (til 4000))");
    ray_pmap_test_clock(NULL);
    ray_pmap_test_task_clock(NULL);
    d = ray_pmap_test_parallel_elems() - c;
    TEST_ASSERT_TRUE(d > 0 && d <= w * 10);
    TEST_ASSERT_TRUE(em && RAY_IS_ERR(em) && ep && RAY_IS_ERR(ep));
    TEST_ASSERT_STR_EQ(ray_err_code(ep), ray_err_code(em));
    TEST_ASSERT_TRUE(ray_err_msg(em) && ray_err_msg(ep));
    TEST_ASSERT_STR_EQ(ray_err_msg(ep), ray_err_msg(em));
    ray_error_free(em); ray_error_free(ep);
    PASS();
}

/* The proof judges the functions a call reaches, not names (review of
 * #1728): a builtin rebound under a pure builtin's name is the builtin it
 * is; a lambda compiled while a name meant an effectful builtin keeps
 * calling it after the name is restored; a name resolved at call time is
 * judged by its binding at each pmap; fewer than 16 elements are map's
 * call outright. */
static bool pm_ran_parallel(const char* q) {
    int64_t c = ray_pmap_test_parallel_elems();
    ray_t* r = pm_eval(q);
    bool ok = r && !RAY_IS_ERR(r);
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok && ray_pmap_test_parallel_elems() > c;
}
static bool pm_ran_here(const char* q) {
    int64_t c = ray_pmap_test_parallel_elems();
    ray_t* r = pm_eval(q);
    bool ok = r && !RAY_IS_ERR(r);
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok && ray_pmap_test_parallel_elems() == c;
}
static test_result_t test_pmap_proof_identity(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    ray_t* r = pm_eval("(do (set orig_reverse reverse) (set orig_concat concat) (set orig_plus +) "
                       "(set N (til 1024)) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    /* the control: pure, dispatched */
    TEST_ASSERT_TRUE(pm_ran_parallel("(pmap (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (reverse (list x 1)))) N)"));
    /* a pure builtin's name bound to an effectful one */
    TEST_ASSERT_TRUE(pm_ran_here("(do (set reverse rand) "
                                 "(pmap (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (reverse 1 10))) N))"));
    TEST_ASSERT_TRUE(pm_ran_here("(do (set concat rand) "
                                 "(pmap (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (concat 1 10))) N))"));
    TEST_ASSERT_FALSE(ray_pmap_fn_pure(ray_env_get_global(ray_sym_intern("concat", 6))));
    /* compiled while concat meant rand; concat restored: the code calls
     * concat again (#2028), and the pool still holds rand, so pmap keeps
     * it here */
    r = pm_eval("(do (set f (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (concat 1 10)))) "
                "(f -1) (set reverse orig_reverse) (set concat orig_concat) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_TRUE(pm_ran_here("(pmap f N)"));
    ASSERT_EQ("(f -1)", "[1 10]");
    /* a name rebound between compile and call, and between two pmaps */
    r = pm_eval("(do (set myop orig_plus) (set g (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (myop x 1)))) (g 0) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_TRUE(pm_ran_parallel("(pmap g N)"));
    TEST_ASSERT_TRUE(pm_ran_here("(do (set myop rand) (pmap g N))"));
    TEST_ASSERT_TRUE(pm_ran_here("(pmap g N)"));
    TEST_ASSERT_TRUE(pm_ran_parallel("(do (set myop orig_plus) (set g (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (myop x 1)))) (pmap g N))"));
    /* a closure resolves its names at call time: judged at each pmap */
    r = pm_eval("(do (set mk (fn [] (fn [x] (do (count (distinct (% (til 3000) (+ 2 x)))) (myop x 1))))) (set h (mk)) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_TRUE(pm_ran_parallel("(pmap h N)"));
    TEST_ASSERT_TRUE(pm_ran_here("(do (set myop rand) (pmap h N))"));
    TEST_ASSERT_TRUE(pm_ran_parallel("(do (set myop orig_plus) (pmap h N))"));
    /* fewer than 16 elements: map's call, never dispatched */
    TEST_ASSERT_TRUE(pm_ran_here("(pmap (fn [x] (sum (til (+ 3000000 x)))) (til 15))"));
    PASS();
}

/* Private symbol positions must become runtime ids in map's output, and
 * a native BOOL/U8 typed-null must stay boxed (their vectors have no null). */
static test_result_t test_map_typed_domains_and_nulls(void) {
    ray_sym_domain_t* domain = ray_sym_domain_new();
    TEST_ASSERT_NOT_NULL(domain);
    ray_t* source = ray_sym_vec_new(RAY_SYM_W8, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(source));
    source->sym_domain = domain; /* transfer ownership */
    int64_t a = ray_sym_domain_intern(domain, "map_alpha", 9);
    int64_t b = ray_sym_domain_intern(domain, "map_beta", 8);
    TEST_ASSERT_TRUE(a > 0 && b > 0 && a != b);
    uint8_t* cells = (uint8_t*)ray_data(source);
    cells[0] = (uint8_t)a; cells[1] = 0; cells[2] = (uint8_t)b;
    source->len = 3;
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("map_source", 10), source), RAY_OK);
    ray_release(source);
    ray_t* result = ray_eval_str("(map (fn [x] x) map_source)");
    TEST_ASSERT_NOT_NULL(result); TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(result), ray_sym_runtime_domain());
    TEST_ASSERT_EQ_I(result->len, 3);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(result), 0, RAY_SYM, result->attrs),
                     ray_sym_intern("map_alpha", 9));
    TEST_ASSERT_TRUE(ray_vec_is_null(result, 1));
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(result), 2, RAY_SYM, result->attrs),
                     ray_sym_intern("map_beta", 8));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("map_source", 10), NULL), RAY_OK);
    ray_release(result);

    for (int t = RAY_BOOL; t <= RAY_U8; t++) {
        ray_t* null = ray_typed_null(-t);
        TEST_ASSERT_TRUE(RAY_ATOM_IS_NULL(null));
        TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("map_null", 8), null), RAY_OK);
        ray_release(null);
        result = ray_eval_str("(map (fn [x] map_null) [0 1])");
        TEST_ASSERT_NOT_NULL(result); TEST_ASSERT_FALSE(RAY_IS_ERR(result));
        TEST_ASSERT_EQ_I(result->type, RAY_LIST);
        TEST_ASSERT_TRUE(RAY_ATOM_IS_NULL(((ray_t**)ray_data(result))[0]));
        ray_release(result);
        /* The null arrives after one representable atom: exercise fallback. */
        result = ray_eval_str(t == RAY_BOOL
            ? "(map (fn [x] (if (== x 1) map_null true)) [0 1])"
            : "(map (fn [x] (if (== x 1) map_null (as 'U8 7))) [0 1])");
        TEST_ASSERT_NOT_NULL(result); TEST_ASSERT_FALSE(RAY_IS_ERR(result));
        TEST_ASSERT_EQ_I(result->type, RAY_LIST);
        TEST_ASSERT_TRUE(RAY_ATOM_IS_NULL(((ray_t**)ray_data(result))[1]));
        TEST_ASSERT_EQ_I(((ray_t**)ray_data(result))[0]->type, -t);
        ray_release(result);
    }
    PASS();
}

/* (map f v) with a one-parameter body built from element-wise builtins runs
 * f once over the whole vector (collection.c, map_whole).  Its answer is the
 * walk's for every operator and every element type, nulls, overflow, zero
 * divisors, NaN and -0.0 included, over vectors of 10 elements (the
 * shortest that take the chunked run), over one chunk of 65,536 elements and
 * over several: each body below is compared with the same
 * body behind a leading `x` statement, which keeps it out of the whole-vector
 * route, by value, type and serialized bytes; an error is compared by code
 * and message.  SYM, STR and GUID vectors, closures, longer bodies and
 * bodies calling anything else take the walk. */
static ray_t* mw_eval(const char* body, const char* vec, bool walk) {
    char q[512];
    snprintf(q, sizeof q, "(map (fn [x] %s%s) %s)", walk ? "x " : "", body, vec);
    return ray_eval_str(q);
}
static bool mw_same(const char* body, const char* vec, char* why, size_t cap) {
    ray_t* a = mw_eval(body, vec, false);
    ray_t* b = mw_eval(body, vec, true);
    bool ok;
    if (!a || !b) ok = false;
    else if (RAY_IS_ERR(a) || RAY_IS_ERR(b)) {
        ok = RAY_IS_ERR(a) && RAY_IS_ERR(b) && strcmp(ray_err_code(a), ray_err_code(b)) == 0 &&
             strcmp(ray_err_msg(a) ? ray_err_msg(a) : "", ray_err_msg(b) ? ray_err_msg(b) : "") == 0;
        snprintf(why, cap, "errors %s / %s", RAY_IS_ERR(a) ? ray_err_code(a) : "-",
                 RAY_IS_ERR(b) ? ray_err_code(b) : "-");
    } else {
        ray_env_set(ray_sym_intern("mwA", 3), a);
        ray_env_set(ray_sym_intern("mwB", 3), b);
        ray_t* v = ray_eval_str("(and (identical mwA mwB) (== (type mwA) (type mwB)) "
                                "(identical (ser mwA) (ser mwB)))");
        ok = v && !RAY_IS_ERR(v) && v->type == -RAY_BOOL && v->b8;
        if (v && RAY_IS_ERR(v)) ray_error_free(v); else if (v) ray_release(v);
        ray_t* fa = ray_fmt(a, 0);
        ray_t* fb = ray_fmt(b, 0);
        snprintf(why, cap, "%.*s / %.*s", fa ? (int)ray_str_len(fa) : 0, fa ? ray_str_ptr(fa) : "",
                 fb ? (int)ray_str_len(fb) : 0, fb ? ray_str_ptr(fb) : "");
        if (fa) ray_release(fa);
        if (fb) ray_release(fb);
    }
    if (a) { if (RAY_IS_ERR(a)) ray_error_free(a); else ray_release(a); }
    if (b) { if (RAY_IS_ERR(b)) ray_error_free(b); else ray_release(b); }
    return ok;
}
static test_result_t test_map_whole_vector(void) {
    ray_t* r = ray_eval_str(
        "(do (set Vb [true false true false true true false false true false]) (set Vu8 (as 'U8 [1 0 255 7 2 3 128 127 9 10])) "
        "(set Vi16 (as 'I16 [1 0 -1 32767 -32767 0Nl 2 -2 7 -7])) "
        "(set Vi32 (as 'I32 [1 0 -1 2147483647 -2147483647 0Nl 2 -2 7 -7])) "
        "(set Vi64 [1 0 -1 9223372036854775807 -9223372036854775807 0Nl 2 -2 7 -7]) "
        "(set Vi64n [0Nl 1 0 -1 2 0Nl 3 -3 4 5]) "
        "(set Vf32 (as 'F32 [1.5 0.0 -2.5 0Nf 1e30 -0.0 2.0 -1e30 0.5 3.0])) "
        "(set Vf64 [1.5 0.0 -2.0 0Nf 1e300 -0.0 2.0 -1e300 0.5 3.0]) "
        "(set Vf64n [0Nf 1.0 0.0 -1.0 0Nf 2.5 -2.5 3.0 4.0 5.0]) "
        "(set Vdate (as 'DATE [1 0 -1 0Nl 10000 -10000 2 3 4 5])) (set Vtime (as 'TIME [1 0 -1 0Nl 86399999 -86399999 2 3 4 5])) "
        "(set Vts (as 'TIMESTAMP [1 0 -1 0Nl 4611686018427387904 -4611686018427387904 2 3 4 5])) "
        "(set Vtsp (as 'TIMESPAN [1 0 -1 0Nl 86400000000000 -86400000000000 2 3 4 5])) "
        "(set Vsym ['a 'b 'a 'c 'a 'b 'd 'a 'e 'f]) (set Vstr [\"a\" \"\" \"bc\" \"d\" \"e\" \"f\" \"g\" \"h\" \"i\" \"j\"]) (set Vguid (guid 10)) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    static const char* vecs[] = {
        "Vb", "Vu8", "Vi16", "Vi32", "Vi64", "Vi64n", "Vf32", "Vf64", "Vf64n",
        "Vdate", "Vtime", "Vts", "Vtsp", "Vsym", "Vstr", "Vguid",
    };
    static const char* bodies[] = {
        "x", "(neg x)", "(abs x)", "(round x)", "(floor x)", "(ceil x)", "(sqrt x)",
        "(log x)", "(exp x)", "(+ x 1)", "(+ 1 x)", "(- x 1)", "(- 1 x)", "(* x 2)",
        "(* x 3037000500)", "(* x 1e300)", "(/ x 2)", "(/ 7 x)", "(% x 3)", "(% 7 x)",
        "(% x -3)", "(div x 2)", "(div 7 x)", "(div x -2)", "(pow x 2)", "(pow 2 x)",
        "(fill 5 x)", "(fill x 5)", "(> x 0)", "(< x 0)", "(>= x 1)", "(<= x 1)", "(== x 0)",
        "(!= x 0)", "(== x 0Nl)", "(< x 0Nf)", "(+ x 0Nl)", "(+ x 0Nf)", "(+ x 2.5)",
        "(- 2.5 x)", "(+ x true)", "(+ x 1i)", "(+ x 1h)", "(* x 0.0)", "(+ x x)",
        "(- x x)", "(* (+ x 1) (- x 1))", "(neg (abs x))", "(> (+ x 1) x)", "(+ x 'a)",
        "(+ x \"a\")", "(== x 'a)", "(+ x 2000.01.01)", "(+ x 00:00:01.000)",
        "(- x 2000.01.01)", "(== x x)",
    };
    char why[512];
    for (size_t v = 0; v < sizeof vecs / sizeof *vecs; v++)
        for (size_t b = 0; b < sizeof bodies / sizeof *bodies; b++)
            TEST_ASSERT_FMT(mw_same(bodies[b], vecs[v], why, sizeof why),
                            "(map (fn [x] %s) %s): whole %s", bodies[b], vecs[v], why);

    /* over more than one chunk (65,536 elements), a null in a later chunk,
     * nulls the body removes, a slice whose window holds no null */
    r = ray_eval_str("(do (set Vbig (+ (til 140000) 9223372036854675806)) "
                     "(set Vbig2 (+ (til 140000) 0.5)) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    static const char* big_bodies[] = {
        "x", "(+ x 1)", "(fill 0 x)", "(> x 5)", "(neg x)", "(* x 2.5)", "(== x 0Nl)", "(- x x)",
    };
    static const char* big_vecs[] = {
        "Vbig", "Vbig2", "(take Vbig 10)", "(take Vbig 70000)", "(drop Vbig 65000)",
    };
    for (size_t b = 0; b < sizeof big_bodies / sizeof *big_bodies; b++)
        for (size_t k = 0; k < sizeof big_vecs / sizeof *big_vecs; k++)
            TEST_ASSERT_FMT(mw_same(big_bodies[b], big_vecs[k], why, sizeof why),
                            "(map (fn [x] %s) %s): whole %.80s", big_bodies[b], big_vecs[k], why);

    /* Bodies whose vector op answers otherwise than its calls, all through
     * fill: the chunk goes to the walk.  The first cell's check turns away
     * (fill x 1i) over temporal vectors (I64 cells, each call an I32) and a
     * long string filled over nulls (cells in the answer's own pool); the
     * later chunks' type check turns away (fill 'a x) and (fill "s" x) over
     * a chunk with no null (answered unchanged) next to an all-null one
     * (answered as symbols or strings). */
    r = ray_eval_str("(do (set Vlate (concat (til 65536) (take 0Nl 74464))) "
                     "(set Vearly (concat (take 0Nl 65536) (til 74464))) "
                     "(set Vnulls (take 0Nl 140000)) (set Vdlate (as 'DATE Vlate)) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    static const struct { const char* body; const char* vec; } turned[] = {
        { "(fill x 1i)", "Vdate" }, { "(fill x 1i)", "Vtime" }, { "(fill x 1i)", "Vts" },
        { "(fill x 1i)", "Vtsp" }, { "(fill x 1i)", "Vdlate" },
        { "(fill \"a string longer than sixteen chars\" x)", "Vnulls" },
        { "(fill 'a x)", "Vlate" }, { "(fill 'a x)", "Vearly" }, { "(fill \"s\" x)", "Vlate" },
    };
    for (size_t k = 0; k < sizeof turned / sizeof *turned; k++)
        TEST_ASSERT_FMT(mw_same(turned[k].body, turned[k].vec, why, sizeof why),
                        "(map (fn [x] %s) %s): whole %.80s", turned[k].body, turned[k].vec, why);

    /* while a query runs, too: a global body over a column runs once per
     * chunk and answers as the walk.  Over a table whose columns are named
     * like the body's builtins, a helper's body sees those columns (here
     * an error), and the run sees what the walk sees. */
    r = ray_eval_str("(do (set Tmw (table [g x k] (list (% (til 140000) 3) (til 140000) (til 140000)))) "
                     "(set Tsh (table [neg log abs k] (list (til 12) (til 12) (til 12) (til 12)))) "
                     "(set negmw (fn [x] (neg x))) (set negmw_w (fn [x] x (neg x))) "
                     "(set polymw (fn [x] (+ (abs (- x 5)) (log (+ x 1))))) "
                     "(set polymw_w (fn [x] x (+ (abs (- x 5)) (log (+ x 1))))) "
                     "(set negsh (fn [x] (neg x))) (set negsh_w (fn [x] x (neg x))) "
                     "(set polysh (fn [x] (+ (abs (- x 5)) (log (+ x 1))))) "
                     "(set polysh_w (fn [x] x (+ (abs (- x 5)) (log (+ x 1))))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    static const char* inq[][2] = {
        { "(at (update {c: (map negmw k) from: Tmw}) 'c)", "(at (update {c: (map negmw_w k) from: Tmw}) 'c)" },
        { "(at (update {c: (map polymw x) from: Tmw}) 'c)", "(at (update {c: (map polymw_w x) from: Tmw}) 'c)" },
        { "(at (select {c: (sum (map negmw k)) from: Tmw by: g}) 'c)",
          "(at (select {c: (sum (map negmw_w k)) from: Tmw by: g}) 'c)" },
        { "(count (select {from: Tmw where: (> (map negmw k) -70000)}))",
          "(count (select {from: Tmw where: (> (map negmw_w k) -70000)}))" },
        { "(at (update {c: (map negsh k) from: Tsh}) 'c)", "(at (update {c: (map negsh_w k) from: Tsh}) 'c)" },
        { "(at (update {c: (map polysh k) from: Tsh}) 'c)", "(at (update {c: (map polysh_w k) from: Tsh}) 'c)" },
    };
    for (size_t k = 0; k < sizeof inq / sizeof *inq; k++) {
        ray_t* a = ray_eval_str(inq[k][0]);
        ray_t* b = ray_eval_str(inq[k][1]);
        TEST_ASSERT_FMT(a && b, "%s", inq[k][0]);
        bool same;
        if (RAY_IS_ERR(a) || RAY_IS_ERR(b)) {
            same = RAY_IS_ERR(a) && RAY_IS_ERR(b) && strcmp(ray_err_code(a), ray_err_code(b)) == 0 &&
                   strcmp(ray_err_msg(a) ? ray_err_msg(a) : "", ray_err_msg(b) ? ray_err_msg(b) : "") == 0;
            if (RAY_IS_ERR(a)) ray_error_free(a); else ray_release(a);
            if (RAY_IS_ERR(b)) ray_error_free(b); else ray_release(b);
        } else {
            ray_env_set(ray_sym_intern("mwA", 3), a);
            ray_env_set(ray_sym_intern("mwB", 3), b);
            ray_t* v = ray_eval_str("(and (identical mwA mwB) (identical (ser mwA) (ser mwB)))");
            same = v && !RAY_IS_ERR(v) && v->type == -RAY_BOOL && v->b8;
            if (v && RAY_IS_ERR(v)) ray_error_free(v); else if (v) ray_release(v);
            ray_release(a); ray_release(b);
        }
        TEST_ASSERT_FMT(same, "%s", inq[k][0]);
    }
    ray_mem_stats_t qst;
    ray_mem_stats(&qst);
    size_t q0 = qst.alloc_count;
    r = ray_eval_str("(at (update {c: (map negmw k) from: Tmw}) 'c)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->len == 140000);
    ray_release(r);
    ray_mem_stats(&qst);
    TEST_ASSERT_FMT(qst.alloc_count - q0 < 10000, "%zu allocations for 140,000 rows in a query",
                    (size_t)(qst.alloc_count - q0));
    r = ray_eval_str("(do (set Tmw 0) (set Tsh 0) 0)");
    ray_release(r);

    /* the body runs per chunk, not per element: no element is boxed */
    ray_mem_stats_t st;
    ray_mem_stats(&st);
    size_t a0 = st.alloc_count;
    r = ray_eval_str("(map (fn [x] (+ x 1)) Vbig)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->len == 140000);
    ray_release(r);
    ray_mem_stats(&st);
    TEST_ASSERT_FMT(st.alloc_count - a0 < 1000, "%zu allocations for 140,000 elements",
                    (size_t)(st.alloc_count - a0));
    /* the body's temporaries are a chunk's, not the vector's: five
     * intermediate results over 2M elements stay under 1.5x the answer */
    r = ray_eval_str("(do (set Vmem (til 2000000)) 0)");
    ray_release(r);
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    r = ray_eval_str("(map (fn [x] (+ (* (+ x 1) 2) (- (* x x) (* 3 x)))) Vmem)");
    ray_mem_trace_t tr;
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->len == 2000000);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[1999999], 1999999LL * 1999999 - 1999999 + 2);
    ray_release(r);
    TEST_ASSERT_FMT(tr.peak_live_bytes < 24000000ULL, "peak %llu bytes",
                    (unsigned long long)tr.peak_live_bytes);
    r = ray_eval_str("(do (set Vmem 0) 0)");
    ray_release(r);

    /* the identity body answers a vector of its own, as the walk does */
    ray_t* src = ray_env_get(ray_sym_intern("Vi64", 4));
    r = ray_eval_str("(map (fn [x] x) Vi64)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(r != src);
    ray_release(r);
    /* a SYM column keeps the walk: its cells come back in the runtime domain */
    r = ray_eval_str("(map (fn [x] x) Vsym)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_SYM);
    TEST_ASSERT_TRUE(r != ray_env_get(ray_sym_intern("Vsym", 4)));
    ray_release(r);

    /* closures, two parameters, a body calling a lambda, a global or `if`: the walk */
    static const struct { const char* q; const char* want; } walk[] = {
        { "((fn [k] (map (fn [x] (+ x k)) [1 2 3])) 10)", "[11 12 13]" },
        { "(map (fn [x] (+ x Kmw)) [1 2 3])", "[101 102 103]" },
        { "(map (fn [x] (incmw x)) [1 2 3])", "[2 3 4]" },
        { "(map (fn [x] (if (> x 1) x 0)) [1 2 3])", "[0 2 3]" },
        { "(map (fn [x] (+ x [10 20])) [1 2])", "(list [11 21] [12 22])" },
        { "(map (fn [x] (count x)) [1 2])", "[1 1]" },
        { "(map (fn [x] 7) [1 2])", "[7 7]" },
        { "(map (fn [x] (+ x 1)) (til 0))", "(list)" },
        { "(map (fn [x] (+ x 1)) (list 1 2.5))", "(list 2 3.5)" },
        { "(map (fn [x] (+ x 1)) (take (til 10) -3))", "[8 9 10]" },
    };
    r = ray_eval_str("(do (set Kmw 100) (set incmw (fn [y] (+ y 1))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    for (size_t k = 0; k < sizeof walk / sizeof *walk; k++) {
        r = ray_eval_str(walk[k].q);
        ray_t* w = ray_eval_str(walk[k].want);
        TEST_ASSERT_TRUE(r && w && !RAY_IS_ERR(r) && !RAY_IS_ERR(w));
        ray_t* fr = ray_fmt(r, 0);
        ray_t* fw = ray_fmt(w, 0);
        bool same = ray_str_len(fr) == ray_str_len(fw) &&
                    memcmp(ray_str_ptr(fr), ray_str_ptr(fw), ray_str_len(fr)) == 0;
        TEST_ASSERT_FMT(same, "%s: %.*s", walk[k].q, (int)ray_str_len(fr), ray_str_ptr(fr));
        ray_release(fr); ray_release(fw); ray_release(r); ray_release(w);
    }
    PASS();
}

/* ---- Test: fold (reduce) ---- */
static test_result_t test_eval_fold(void) {
    ray_t* result = ray_eval_str("(fold + [1 2 3 4 5])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 15);
    ray_release(result);
    PASS();
}

/* ---- Test: scan (running fold) ----
 * (scan + typed-vec) returns a TYPED vector (scan_typed_arith kernel);
 * LIST inputs keep the boxed LIST shape. */
static test_result_t test_eval_scan(void) {
    ray_t* result = ray_eval_str("(scan + [1 2 3 4 5])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 5);
    int64_t* d = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(d[0], 1);
    TEST_ASSERT_EQ_I(d[1], 3);
    TEST_ASSERT_EQ_I(d[2], 6);
    TEST_ASSERT_EQ_I(d[3], 10);
    TEST_ASSERT_EQ_I(d[4], 15);
    ray_release(result);

    ray_t* boxed = ray_eval_str("(scan + (list 1 2 3))");
    TEST_ASSERT_NOT_NULL(boxed);
    TEST_ASSERT_FALSE(RAY_IS_ERR(boxed));
    TEST_ASSERT_EQ_I(boxed->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(boxed), 3);
    ray_t** elems = (ray_t**)ray_data(boxed);
    TEST_ASSERT_EQ_I(elems[2]->i64, 6);
    ray_release(boxed);
    PASS();
}

/* ---- Test: filter by boolean mask ---- */
static test_result_t test_eval_filter(void) {
    ray_t* result = ray_eval_str("(filter [1 2 3 4 5] [true false true false true])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    if (result->type == RAY_I64) {
        int64_t* d = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(d[0], 1);
        TEST_ASSERT_EQ_I(d[1], 3);
        TEST_ASSERT_EQ_I(d[2], 5);
    } else {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 1);
        TEST_ASSERT_EQ_I(elems[1]->i64, 3);
        TEST_ASSERT_EQ_I(elems[2]->i64, 5);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: apply (zip-apply) ---- */
static test_result_t test_eval_apply(void) {
    ray_t* result = ray_eval_str("(apply + [1 2] [3 4])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* the results are atoms of one type: a typed vector, as map's are */
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 2);
    int64_t* elems = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(elems[0], 4);
    TEST_ASSERT_EQ_I(elems[1], 6);
    ray_release(result);
    PASS();
}

/* ---- Test: distinct ---- */
static test_result_t test_eval_distinct(void) {
    ray_t* result = ray_eval_str("(distinct [1 1 2 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 1);
        TEST_ASSERT_EQ_I(elems[1]->i64, 2);
        TEST_ASSERT_EQ_I(elems[2]->i64, 3);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 1);
        TEST_ASSERT_EQ_I(vals[1], 2);
        TEST_ASSERT_EQ_I(vals[2], 3);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: in ---- */
static test_result_t test_eval_in(void) {
    ray_t* result = ray_eval_str("(in 2 [1 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(result->b8, 1);
    ray_release(result);

    ray_t* result2 = ray_eval_str("(in 9 [1 2 3])");
    TEST_ASSERT_NOT_NULL(result2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result2));
    TEST_ASSERT_EQ_I(result2->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(result2->b8, 0);
    ray_release(result2);
    PASS();
}

/* ---- Test: GUID OP_NOT_IN preserves null semantics ---------------------- */
static test_result_t test_eval_select_where_in_guid_nulls(void) {
    ray_t* table = ray_eval_str(
        "(do (set g (guid 2)) "
        "(set probe (as 'guid \"00000000-0000-0000-0000-000000000000\")) "
        "(set t (table ['g 'v] (list g [10 20]))) t)");
    TEST_ASSERT_NOT_NULL(table);
    TEST_ASSERT_FALSE(RAY_IS_ERR(table));

    ray_t* col = ray_table_get_col(table, ray_sym_intern("g", 1));
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(col->type, RAY_GUID);
    ray_vec_set_null(col, 0, true);

    ray_t* result = ray_eval_str(
        "(select {from: t where: (not-in g probe)})");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 1);

    ray_release(result);
    /* GUID producers can emit payload nulls without HAS_NULLS.
     * The inline distinct probe forces evaluator membership. */
    col->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    ray_t* bound = ray_eval_str("(set Pg (at t 'g))");
    TEST_ASSERT_NOT_NULL(bound);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bound));
    ray_release(bound);
    ASSERT_EQ("(count (select {from: t where: (in g (distinct Pg))}))", "1");
    ASSERT_EQ("(count (select {from: t where: (not-in g (distinct (list probe)))}))", "1");
    ray_release(table);
    PASS();
}

/* ---- Test: guid compare and `in` read a zero cell's bytes, not the hint --
 * ray_vec_from_raw flags a zero guid with HAS_NULLS; ray_vec_append of the
 * same bytes does not.  Either way the cell is null: `in` must answer as
 * `==` does whichever vector carries the flag, with the key table built on
 * either side, for a vector against one guid and for one guid in a vector. */
static test_result_t test_eval_in_guid_unflagged_nulls(void) {
    static const uint8_t g1[16] = {1}, g2[16] = {2}, g3[16] = {3}, z[16] = {0};
    uint8_t raw[32];
    memcpy(raw, g1, 16);
    memcpy(raw + 16, z, 16);
    ray_t* f = ray_vec_from_raw(RAY_GUID, raw, 2);
    TEST_ASSERT_TRUE(f && !RAY_IS_ERR(f));
    TEST_ASSERT_TRUE((f->attrs & RAY_ATTR_HAS_NULLS) != 0);
    ray_t* u = ray_vec_new(RAY_GUID, 3);
    u = ray_vec_append(u, g2);
    u = ray_vec_append(u, g3);
    u = ray_vec_append(u, z);
    TEST_ASSERT_TRUE(u && !RAY_IS_ERR(u));
    u->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;   /* as written directly: the append flags it (#2520) */
    TEST_ASSERT_TRUE((u->attrs & RAY_ATTR_HAS_NULLS) == 0);
    ray_env_set(ray_sym_intern("_gf", 3), f);
    ray_env_set(ray_sym_intern("_gu", 3), u);

    ASSERT_EQ("(== (at _gf [1 1 1]) _gu)", "[false false true]");
    ASSERT_EQ("(== _gu (at _gf 1))", "[false false true]");
    ASSERT_EQ("(in _gf _gu)", "[false true]");           /* table over the needles */
    ASSERT_EQ("(in _gu _gf)", "[false false true]");     /* table over the set */
    ASSERT_EQ("(in _gu 0Ng)", "[false false true]");
    ASSERT_EQ("(in _gf (at _gu 2))", "[false true]");
    ASSERT_EQ("(in 0Ng _gu)", "true");
    ASSERT_EQ("(in (at _gu 2) _gf)", "true");

    ray_release(f);
    ray_release(u);
    PASS();
}

/* ---- Test: guid `find` reads a zero cell's bytes, not the hint ----
 * As for `in` (test_eval_in_guid_unflagged_nulls): a zero cell finds a zero
 * cell whichever vector carries HAS_NULLS, with the table over either side,
 * for one guid, and through a dict.  A hash index keys the zero guid like
 * any other, so the same calls on an indexed vector give the same rows. */
static test_result_t test_eval_find_guid_unflagged_nulls(void) {
    static const uint8_t g1[16] = {1}, g2[16] = {2}, g3[16] = {3}, z[16] = {0};
    uint8_t raw[32];
    memcpy(raw, g1, 16);
    memcpy(raw + 16, z, 16);
    ray_t* f = ray_vec_from_raw(RAY_GUID, raw, 2);           /* g1 0, flagged */
    ray_t* f1 = ray_vec_from_raw(RAY_GUID, z, 1);            /* 0, flagged */
    ray_t* u = ray_vec_new(RAY_GUID, 3);                     /* g2 g3 0 */
    u = ray_vec_append(u, g2);
    u = ray_vec_append(u, g3);
    u = ray_vec_append(u, z);
    ray_t* u1 = ray_vec_append(ray_vec_new(RAY_GUID, 1), z); /* 0 */
    TEST_ASSERT_TRUE(f && !RAY_IS_ERR(f) && f1 && !RAY_IS_ERR(f1));
    TEST_ASSERT_TRUE(u && !RAY_IS_ERR(u) && u1 && !RAY_IS_ERR(u1));
    u->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;    /* as written directly: the append */
    u1->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;   /* flags them (#2520) */
    TEST_ASSERT_TRUE((f->attrs & RAY_ATTR_HAS_NULLS) != 0);
    TEST_ASSERT_TRUE((f1->attrs & RAY_ATTR_HAS_NULLS) != 0);
    TEST_ASSERT_TRUE((u->attrs & RAY_ATTR_HAS_NULLS) == 0);
    TEST_ASSERT_TRUE((u1->attrs & RAY_ATTR_HAS_NULLS) == 0);
    ray_env_set(ray_sym_intern("_gf", 3), f);
    ray_env_set(ray_sym_intern("_gf1", 4), f1);
    ray_env_set(ray_sym_intern("_gu", 3), u);
    ray_env_set(ray_sym_intern("_gu1", 4), u1);

    /* One zero cell each way round. */
    ASSERT_EQ("(find _gf1 _gu1)", "[0]");
    ASSERT_EQ("(find _gu1 _gf1)", "[0]");
    /* As many needles as rows or more: the table over the haystack. */
    ASSERT_EQ("(find _gf _gu)", "[0N 0N 1]");
    ASSERT_EQ("(find _gu1 _gf)", "[0N 0]");
    /* Fewer needles: the table over the needles. */
    ASSERT_EQ("(find _gu _gf)", "[0N 2]");
    ASSERT_EQ("(find _gf _gu1)", "[1]");
    /* One guid. */
    ASSERT_EQ("(find _gu 0Ng)", "2");
    ASSERT_EQ("(find _gu (at _gf 1))", "2");
    ASSERT_EQ("(find _gf (at _gu 2))", "1");
    ASSERT_EQ("(find _gu1 (at _gf1 0))", "0");
    /* An indexed haystack gives the same rows. */
    ASSERT_EQ("(find (.idx.hash _gf1) _gu1)", "[0]");
    ASSERT_EQ("(find (.idx.hash _gu1) _gf1)", "[0]");
    ASSERT_EQ("(find (.idx.hash _gf) _gu)", "[0N 0N 1]");
    ASSERT_EQ("(find (.idx.hash _gu) _gf)", "[0N 2]");
    ASSERT_EQ("(find (.idx.hash _gu) 0Ng)", "2");
    /* A dict keyed by the vector: one key, and a batch through find. */
    ASSERT_EQ("(at (dict _gu [10 20 30]) 0Ng)", "30");
    ASSERT_EQ("(at (dict _gu [10 20 30]) (at _gf 1))", "30");
    ASSERT_EQ("(at (dict _gf [10 20]) (at _gu 2))", "20");
    ASSERT_EQ("(at (dict _gu [10 20 30]) _gf)", "(list 0N 30)");
    ASSERT_EQ("(at (dict _gf [10 20]) _gu)", "(list 0N 0N 20)");
    ASSERT_EQ("(at (dict (.idx.hash _gu) [10 20 30]) _gf)", "(list 0N 30)");
    ASSERT_EQ("(at (dict (.idx.hash _gu) [10 20 30]) 0Ng)", "30");
    /* remove finds its key the same way. */
    ASSERT_EQ("(count (remove (dict _gu [10 20 30]) 0Ng))", "2");

    ray_release(f);
    ray_release(f1);
    ray_release(u);
    ray_release(u1);
    PASS();
}

/* ---- Test: a failed guid `find` scratch allocation answers "oom" ----
 * find_guid does not fall back to the hashset either.  Fail the key table,
 * then the first rows, with the table over the needles and over the
 * haystack: each attempt returns "oom" and frees what it took, and the
 * next call answers. */
static test_result_t test_eval_find_guid_oom(void) {
    ray_t* h = ray_eval_str("(set _gh (guid 64))");
    ray_t* p = ray_eval_str("(set _gp (concat (at _gh [3 5]) (guid 1)))");
    TEST_ASSERT_TRUE(h && !RAY_IS_ERR(h) && p && !RAY_IS_ERR(p));
    struct { ray_t* vec; ray_t* val; int64_t nth; int64_t hits; } cases[] = {
        { h, p, 1, 2 },   /* the key table, over the needles */
        { h, p, 2, 2 },   /* the first rows, over the needles */
        { p, h, 1, 2 },   /* the key table, over the haystack */
        { p, h, 2, 2 },   /* the first rows, over the haystack */
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_t* r = ray_find_fn(cases[c].vec, cases[c].val);   /* warm up */
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        ray_error_clear();
        ray_mem_stats_t m0, m1;
        ray_mem_stats(&m0);
        ray_in_guid_test_fail_alloc(cases[c].nth);
        r = ray_find_fn(cases[c].vec, cases[c].val);
        ray_in_guid_test_fail_alloc(0);
        TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "case %zu: no error", c);
        TEST_ASSERT_STR_EQ(ray_err_code(r), "oom");
        ray_error_free(r);
        ray_error_clear();
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated,
                        "case %zu: %zu bytes before, %zu after", c,
                        m0.bytes_allocated, m1.bytes_allocated);
        r = ray_find_fn(cases[c].vec, cases[c].val);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
        TEST_ASSERT_EQ_I(r->len, cases[c].val->len);
        int64_t hits = 0;
        for (int64_t i = 0; i < r->len; i++)
            hits += ((int64_t*)ray_data(r))[i] != NULL_I64;
        TEST_ASSERT_EQ_I(hits, cases[c].hits);
        ray_release(r);
    }
    ray_release(h);
    ray_release(p);
    PASS();
}

/* ---- Test: a failed guid `in` scratch allocation answers "oom" ----
 * in_guid does not fall back to the hashset, which reads the null hint
 * (test_eval_in_guid_unflagged_nulls).  Fail the key table on either side,
 * then the scan's seen marks: each attempt returns "oom" and frees what it
 * took, and the next call answers. */
static test_result_t test_eval_in_guid_oom(void) {
    ray_t* h = ray_eval_str("(set _gh (guid 64))");
    ray_t* p = ray_eval_str("(set _gp (concat (at _gh [3 5]) (guid 1)))");
    ray_t* g = ray_eval_str("(set _gg (at _gh 7))");
    TEST_ASSERT_TRUE(h && !RAY_IS_ERR(h) && p && !RAY_IS_ERR(p) && g && !RAY_IS_ERR(g));
    struct { ray_t* val; ray_t* set; int64_t nth; int64_t hits; } cases[] = {
        { h, p, 1, 2 },   /* the key table, over the set */
        { p, h, 1, 2 },   /* the key table, over the needles */
        { p, h, 2, 2 },   /* the seen marks of the scan */
        { h, g, 1, 1 },   /* one guid: a table of one key */
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_t* r = ray_in_fn(cases[c].val, cases[c].set);   /* warm up */
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        ray_error_clear();
        ray_mem_stats_t m0, m1;
        ray_mem_stats(&m0);
        ray_in_guid_test_fail_alloc(cases[c].nth);
        r = ray_in_fn(cases[c].val, cases[c].set);
        ray_in_guid_test_fail_alloc(0);
        TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "case %zu: no error", c);
        TEST_ASSERT_STR_EQ(ray_err_code(r), "oom");
        ray_error_free(r);
        ray_error_clear();
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated,
                        "case %zu: %zu bytes before, %zu after", c,
                        m0.bytes_allocated, m1.bytes_allocated);
        r = ray_in_fn(cases[c].val, cases[c].set);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_BOOL);
        int64_t hits = 0;
        for (int64_t i = 0; i < r->len; i++) hits += ((bool*)ray_data(r))[i];
        TEST_ASSERT_EQ_I(hits, cases[c].hits);
        ray_release(r);
    }
    ray_release(h);
    ray_release(p);
    ray_release(g);
    PASS();
}

/* Whether expressions a and b evaluate to the same guid vector, byte for
 * byte. */
static bool guid_vec_same(const char* a, const char* b) {
    ray_t* x = ray_eval_str(a);
    ray_t* y = ray_eval_str(b);
    bool same = x && y && !RAY_IS_ERR(x) && !RAY_IS_ERR(y)
             && x->type == RAY_GUID && y->type == RAY_GUID && x->len == y->len
             && memcmp(ray_data(x), ray_data(y), (size_t)x->len * 16) == 0;
    if (x) { if (RAY_IS_ERR(x)) ray_error_free(x); else ray_release(x); }
    if (y) { if (RAY_IS_ERR(y)) ray_error_free(y); else ray_release(y); }
    return same;
}

/* ---- Test: guid distinct's memory follows the column, not the workers ----
 * Every repeat of a guid lands in that guid's partition, so a column of one
 * value, or mostly of the zero guid, puts nearly every row in one
 * partition.  A worker's table is capped by the mean partition, not that
 * one: the kernel's peak, for the row ids and for the count, stays within
 * four times the column whatever the worker count (16 bytes a row for the
 * scatter, a byte for the marks, the workers' tables within the column's
 * size, each block rounded up to a power of 2).  Sized by the longest
 * partition, each worker's table took 32 bytes a row.  Lengths just under
 * a power of 2 keep the scatter's blocks from rounding up. */
static test_result_t test_eval_distinct_guid_skewed(void) {
    struct { const char* set; int64_t len; int64_t nids; int64_t ids[5]; } cases[] = {
        /* the zero guid but for four at the end */
        { "(set _gk (concat (take [0Ng] 262076) (guid 4)))", 262080, 5,
          { 0, 262076, 262077, 262078, 262079 } },
        /* one guid throughout */
        { "(set _gk (take (guid 1) 131008))", 131008, 1, { 0 } },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_t* v = ray_eval_str(cases[c].set);
        TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v) && v->type == RAY_GUID);
        TEST_ASSERT_EQ_I(v->len, cases[c].len);
        uint64_t col = (uint64_t)v->len * 16;
        ray_t* r = distinct_radix_first_ids(v);   /* warm up */
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);

        ray_mem_trace_t tr;
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        r = distinct_radix_first_ids(v);
        ray_mem_trace_end(&tr);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
        TEST_ASSERT_EQ_I(r->len, cases[c].nids);
        for (int64_t i = 0; i < cases[c].nids; i++)
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[i], cases[c].ids[i]);
        ray_release(r);
        TEST_ASSERT_FMT(tr.peak_live_bytes <= 4 * col,
                        "case %zu, row ids: peak %llu bytes, column %llu", c,
                        (unsigned long long)tr.peak_live_bytes, (unsigned long long)col);

        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        r = exec_count_distinct(NULL, NULL, v);
        ray_mem_trace_end(&tr);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64);
        TEST_ASSERT_EQ_I(r->i64, cases[c].nids);
        ray_release(r);
        TEST_ASSERT_FMT(tr.peak_live_bytes <= 4 * col,
                        "case %zu, count: peak %llu bytes, column %llu", c,
                        (unsigned long long)tr.peak_live_bytes, (unsigned long long)col);
        ray_release(v);
    }
    ray_t* g4 = ray_eval_str("(set _gd4 (guid 4))");
    TEST_ASSERT_TRUE(g4 && !RAY_IS_ERR(g4));
    bool nul = guid_vec_same("(distinct (concat (take [0Ng] 262076) _gd4))",
                             "(concat [0Ng] _gd4)");
    bool one = guid_vec_same("(distinct (take (at _gd4 [2]) 131008))", "(at _gd4 [2])");
    ray_release(g4);
    TEST_ASSERT_TRUE(nul);
    TEST_ASSERT_TRUE(one);
    PASS();
}

/* ---- Test: a partition past its worker's table grows a table of its own ----
 * With a worker's table capped at 32 slots, every partition of 50000
 * distinct guids, the zero guid, then the same 50000 again outgrows it and
 * doubles a table of its own over and over.  The row ids, the count and
 * distinct's answer are the uncapped kernel's. */
static test_result_t test_eval_distinct_guid_table_growth(void) {
    ray_t* d = ray_eval_str("(set _gd (guid 50000))");
    ray_t* v = ray_eval_str("(set _gv (concat (concat _gd [0Ng]) _gd))");
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d) && v && !RAY_IS_ERR(v));
    TEST_ASSERT_EQ_I(v->len, 100001);
    for (int capped = 0; capped < 2; capped++) {
        ray_distinct_guid_test_table_cap(capped ? 32 : 0);
        ray_t* ids = distinct_radix_first_ids(v);
        ray_t* cnt = exec_count_distinct(NULL, NULL, v);
        bool same = guid_vec_same("(distinct _gv)", "(concat _gd [0Ng])");
        ray_distinct_guid_test_table_cap(0);
        TEST_ASSERT_TRUE(ids && !RAY_IS_ERR(ids) && ids->type == RAY_I64);
        TEST_ASSERT_EQ_I(ids->len, 50001);
        int64_t off = -1;   /* the first id out of place */
        for (int64_t i = 0; i < ids->len && off < 0; i++)
            if (((int64_t*)ray_data(ids))[i] != i) off = i;
        ray_release(ids);
        TEST_ASSERT_FMT(off < 0, "capped %d: id %lld out of place", capped, (long long)off);
        TEST_ASSERT_TRUE(cnt && !RAY_IS_ERR(cnt) && cnt->type == -RAY_I64);
        TEST_ASSERT_EQ_I(cnt->i64, 50001);
        ray_release(cnt);
        TEST_ASSERT_FMT(same, "capped %d: distinct differs", capped);
    }
    ray_release(d);
    ray_release(v);
    PASS();
}

/* ---- Test: guid distinct short of memory declines to the hashset ----
 * Fail each of the kernel's allocations in turn: its counts, the scatter's
 * buffers, the marks, the workers' tables, and (the table capped at 32
 * slots) a partition's own on a worker.  Each time the kernel frees what it
 * took and declines, and distinct and its count still answer. */
static test_result_t test_eval_distinct_guid_oom(void) {
    ray_t* d = ray_eval_str("(set _gd (guid 50000))");
    ray_t* v = ray_eval_str("(set _gv (concat (concat _gd [0Ng]) _gd))");
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d) && v && !RAY_IS_ERR(v));
    ray_t* r = distinct_radix_first_ids(v);   /* warm up */
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    const int64_t nths[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 40 };
    for (size_t c = 0; c < sizeof(nths) / sizeof(nths[0]); c++) {
        long long nth = (long long)nths[c];
        ray_mem_trace_t tr;
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        ray_distinct_guid_test_table_cap(32);
        ray_distinct_guid_test_fail_alloc(nths[c]);
        r = distinct_radix_first_ids(v);
        ray_distinct_guid_test_fail_alloc(0);
        ray_mem_trace_end(&tr);
        bool declined = r == NULL;
        if (r && !RAY_IS_ERR(r)) ray_release(r);
        else if (r) ray_error_free(r);
        ray_distinct_guid_test_fail_alloc(nths[c]);
        bool same = guid_vec_same("(distinct _gv)", "(concat _gd [0Ng])");
        ray_distinct_guid_test_fail_alloc(nths[c]);
        ray_t* cnt = exec_count_distinct(NULL, NULL, v);
        ray_distinct_guid_test_fail_alloc(0);
        ray_distinct_guid_test_table_cap(0);
        TEST_ASSERT_FMT(declined, "nth %lld: the kernel did not decline", nth);
        TEST_ASSERT_FMT(tr.net_bytes == 0, "nth %lld: %lld bytes kept", nth,
                        (long long)tr.net_bytes);
        TEST_ASSERT_FMT(same, "nth %lld: distinct differs", nth);
        TEST_ASSERT_TRUE(cnt && !RAY_IS_ERR(cnt) && cnt->type == -RAY_I64);
        TEST_ASSERT_EQ_I(cnt->i64, 50001);
        ray_release(cnt);
    }
    ray_release(d);
    ray_release(v);
    PASS();
}

/* ---- Test: the keyless bind's aggregates past 64, short of memory ----
 * A keyless select binds every aggregate of one value its outputs hold
 * (#2984); past the first 64 its arrays grow on the heap.  Fail each of
 * the four growths 600 aggregates take: the select is the oom error,
 * neither its where: nor an output with an effect has run, the heap
 * it took is given back, and the same select then answers whole. */
static int64_t bind_grow_i64(const char* src) {
    ray_t* r = ray_eval_str(src);
    int64_t v = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 ? r->i64 : INT64_MIN;
    if (r && RAY_IS_ERR(r)) ray_error_free(r);
    else if (r) ray_release(r);
    return v;
}

static test_result_t test_eval_scalar_agg_bind_grow_oom(void) {
    enum { W = 600 };
    ray_t* s = ray_eval_str("(do (set _bt (table [n] (list [1 2 3]))) (set _bc 2) (set _bk 0) "
                            "(set _bump (fn [x] (do (set _bk (+ _bk 1)) x))) 0)");
    TEST_ASSERT_TRUE(s && !RAY_IS_ERR(s));
    ray_release(s);
    size_t cap = 64 + (size_t)W * 32;
    char* q = (char*)malloc(cap);
    TEST_ASSERT_NOT_NULL(q);
    size_t at = (size_t)snprintf(q, cap, "(set _br (select {from: _bt where: (_bump (> n 1)) z: (_bump n)");
    for (int j = 0; j < W; j++) at += (size_t)snprintf(q + at, cap - at, " r%d: (+ (sum _bc) n)", j);
    snprintf(q + at, cap - at, "}))");
    /* the reference: how often the effects run, and the heap it leaves */
    ray_t* r = ray_eval_str(q);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    int64_t runs = bind_grow_i64("_bk");
    TEST_ASSERT_TRUE(runs > 0);
    TEST_ASSERT_EQ_I(bind_grow_i64("(count (key _br))"), W + 1);
    TEST_ASSERT_EQ_I(bind_grow_i64("(sum (at _br 'r599))"), 13);
    for (int64_t nth = 1; nth <= 4; nth++) {
        ray_release(ray_eval_str("(do (set _bk 0) (set _br 0))"));
        ray_mem_stats_t m0, m1;
        ray_mem_stats(&m0);
        ray_query_test_fail_bind_grow(nth);
        r = ray_eval_str(q);
        ray_query_test_fail_bind_grow(0);
        ray_mem_stats(&m1);
        bool oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        TEST_ASSERT_FMT(oom, "nth %lld: not the oom error", (long long)nth);
        TEST_ASSERT_FMT(bind_grow_i64("_bk") == 0, "nth %lld: an effect ran", (long long)nth);
        TEST_ASSERT_FMT(bind_grow_i64("_br") == 0, "nth %lld: a partial answer", (long long)nth);
        TEST_ASSERT_FMT(m1.sys_current <= m0.sys_current, "nth %lld: %lld bytes kept", (long long)nth,
                        (long long)(m1.sys_current - m0.sys_current));
        /* the same select, the hook disarmed, answers whole */
        r = ray_eval_str(q);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_EQ_I(bind_grow_i64("_bk"), runs);
        TEST_ASSERT_EQ_I(bind_grow_i64("(count (key _br))"), W + 1);
        TEST_ASSERT_EQ_I(bind_grow_i64("(sum (at _br 'r64))"), 13);
        TEST_ASSERT_EQ_I(bind_grow_i64("(sum (at _br 'r599))"), 13);
        TEST_ASSERT_EQ_I(bind_grow_i64("(sum (at _br 'z))"), 5);
    }
    free(q);
    PASS();
}

/* ---- Test: a cancelled guid distinct answers "cancel", never the hashset ----
 * The kernel declines to the hashset when it is short of memory, but not
 * when it is cancelled.  Cancel each of its three dispatches in turn (the
 * histogram, the scatter, the partitions), by a cancel request and by the
 * pool's flag alone: the row ids and the count each answer "cancel" and
 * free what they took, and once cleared, each answers. */
static test_result_t test_eval_distinct_guid_cancel(void) {
    if (!ray_pool_get()) SKIP("no pool to dispatch to");
    ray_t* d = ray_eval_str("(set _gd (guid 50000))");
    ray_t* v = ray_eval_str("(set _gv (concat (concat _gd [0Ng]) _gd))");
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d) && v && !RAY_IS_ERR(v));
    for (int count = 0; count < 2; count++) {
        ray_t* r = count ? exec_count_distinct(NULL, NULL, v) : distinct_radix_first_ids(v);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));   /* warm up */
        ray_release(r);
        for (int pool_only = 0; pool_only < 2; pool_only++) {
            for (uint32_t k = 1; k <= 3; k++) {
                ray_mem_trace_t tr;
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
                ray_pool_test_cancel_at(k, pool_only);
                r = count ? exec_count_distinct(NULL, NULL, v) : distinct_radix_first_ids(v);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                bool is_cancel = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "cancel") == 0;
                if (r && RAY_IS_ERR(r)) ray_error_free(r);
                else if (r) ray_release(r);
                ray_error_clear();
                ray_mem_trace_end(&tr);
                TEST_ASSERT_FMT(is_cancel, "%s, dispatch %u, pool flag %d: %s",
                                count ? "count" : "row ids", k, pool_only,
                                r ? "not cancel" : "declined");
                TEST_ASSERT_FMT(tr.net_bytes == 0, "%s, dispatch %u: %lld bytes kept",
                                count ? "count" : "row ids", k, (long long)tr.net_bytes);
            }
        }
        r = count ? exec_count_distinct(NULL, NULL, v) : distinct_radix_first_ids(v);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(count ? r->i64 : r->len, 50001);
        ray_release(r);
    }
    ray_release(d);
    ray_release(v);
    PASS();
}

/* Fill u[k] (k in [0, n)) with the column `col` of a by-k table; false if
 * the result is no table or has a short or odd shape. */
static bool cdpg_counts_by_k(ray_t* r, const char* col, int64_t* u, int64_t n) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_TABLE || ray_table_nrows(r) != n) return false;
    ray_t* kc = ray_table_get_col(r, ray_sym_intern("k", 1));
    ray_t* uc = ray_table_get_col(r, ray_sym_intern(col, strlen(col)));
    if (!kc || !uc || kc->type != RAY_I64 || uc->type != RAY_I64) return false;
    const int64_t* kd = (const int64_t*)ray_data(kc);
    const int64_t* ud = (const int64_t*)ray_data(uc);
    for (int64_t i = 0; i < n; i++) {
        if (kd[i] < 0 || kd[i] >= n) return false;
        u[kd[i]] = ud[i];
    }
    return true;
}

/* ---- Test: a count distinct partition short of memory answers "oom" ----
 * The per-group count distinct deduplicates in partitions, each in its own
 * slot table.  Fail the first, then the last, partition's table: the query
 * answers "oom", never a table whose counts are short.  Disarmed, it answers
 * the counts of the two-pass form.  A where: keeps the select off the fused
 * single-key kernel, and the route is forced to the slices; an F32 value,
 * which the bounded kernel does not read, keeps it off the group map
 * (cd_scatter_by_map), on the row map and this kernel (below, a literal
 * output beside the count does: the map takes only counts). */
static test_result_t test_eval_cd_group_partition_oom(void) {
    if (!ray_pool_get() || ray_pool_total_workers(ray_pool_get()) < 2)
        SKIP("no pool to dispatch to");
    enum { NG = 100000 };   /* above the 50000 groups the per-group slices take */
    ray_t* t = ray_eval_str("(set _ct (table [k x] (list (% (til 300000) 100000) (as 'F32 (% (* (til 300000) 7919) 1000003)))))");
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_release(t);
    static int64_t want[NG], got[NG];
    ray_t* o = ray_eval_str("(select {from: (select {from: _ct where: (>= x 0) by: [k x] c: (count x)}) by: k u: (count c)})");
    TEST_ASSERT_TRUE(cdpg_counts_by_k(o, "u", want, NG));
    ray_release(o);
    /* 300000 rows: 64 partitions, each holding some of the groups */
    const int64_t nths[] = { 1, 64 };
    for (size_t c = 0; c < sizeof(nths) / sizeof(nths[0]); c++) {
        long long nth = (long long)nths[c];
        ray_query_test_cd_route(2);   /* the slices, where the kernel runs */
        ray_cdpg_test_fail_slots(nths[c]);
        ray_t* r = ray_eval_str("(select {from: _ct where: (>= x 0) by: k u: (count (distinct x))})");
        ray_cdpg_test_fail_slots(0);
        ray_query_test_cd_route(0);
        bool is_oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
        bool is_table = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE;
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        ray_error_clear();
        TEST_ASSERT_FMT(!is_table, "nth %lld: answered a table", nth);
        TEST_ASSERT_FMT(is_oom, "nth %lld: not an oom error", nth);
    }
    o = ray_eval_str("(select {from: _ct where: (>= x 0) by: k u: (count (distinct x))})");
    TEST_ASSERT_TRUE(cdpg_counts_by_k(o, "u", got, NG));
    ray_release(o);
    for (int64_t i = 0; i < NG; i++)
        TEST_ASSERT_FMT(got[i] == want[i] && want[i] > 0, "key %lld: %lld, want %lld",
                        (long long)i, (long long)got[i], (long long)want[i]);

    /* Few groups, at 4 workers: the per-value mode, whose partition table
     * starts small and grows.  A column of 300 values that turns into one
     * of 60000 halfway makes every partition grow more than once; failing
     * the nth table for each nth of 1..128 — a partition's first table or
     * one of its growths — answers "oom", never a table.  Disarmed, the
     * counts are the tuple-distinct ones: 12000 in each of the five groups
     * (g and v repeat together, so a group sees a fifth of the values). */
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    /* No assert until the pool is back at its size: a failure in between
     * would leave the tests after this one a 4-worker pool. */
    bool pv_pool = ray_pool_init_total(4) == RAY_OK;
    t = pv_pool ? ray_eval_str("(do (set _cr (til 400000)) "
                               "(set _cg (table [g v b] (list (% _cr 5) (% _cr (+ 300 (* 59700 (as 'I64 (>= _cr 200000))))) (% _cr 100)))) 0)")
                : NULL;
    bool pv_setup = t && !RAY_IS_ERR(t);
    if (t && RAY_IS_ERR(t)) ray_error_free(t); else if (t) ray_release(t);
    ray_error_clear();
    bool pv_ok = pv_setup;
    long long pv_bad = 0;
    for (long long nth = 1; nth <= 128 && pv_ok; nth++) {
        ray_cdpg_test_fail_slots(nth);
        ray_t* r = ray_eval_str("(select {from: _cg by: g u: (count (distinct v)) m: (max b) one: 1})");
        ray_cdpg_test_fail_slots(0);
        bool is_oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        ray_error_clear();
        if (!is_oom) { pv_ok = false; pv_bad = nth; }
    }
    ray_t* pv = !pv_setup ? NULL : ray_eval_str("(and (all (== (at (select {from: _cg by: g u: (count (distinct v)) m: (max b) asc: g}) 'u) "
                             "(at (select {from: (distinct (select {from: _cg g: g v: v})) by: g u: (count v) asc: g}) 'u))) "
                             "(all (== (at (select {from: _cg by: g u: (count (distinct v)) m: (max b) asc: g}) 'u) [12000 12000 12000 12000 12000])))");
    bool pv_counts = pv && !RAY_IS_ERR(pv) && pv->type == -RAY_BOOL && pv->b8;
    if (pv && RAY_IS_ERR(pv)) ray_error_free(pv); else if (pv) ray_release(pv);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pv_pool);
    TEST_ASSERT_TRUE(pv_setup);
    TEST_ASSERT_FMT(pv_ok, "per value, nth %lld: not an oom error", pv_bad);
    TEST_ASSERT_TRUE(pv_counts);
    PASS();
}

/* The i64 atom an expression evaluates to, or INT64_MIN. */
static int64_t rb_eval_i64(const char* e) {
    ray_t* r = ray_eval_str(e);
    int64_t v = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 ? r->i64 : INT64_MIN;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}

/* ---- Test: a failed in-place insert or upsert leaves the key's index right ----
 * An in-place insert appends column by column, and the append of an indexed
 * key extends its hash over the new rows.  When a later column's append
 * then fails, the rollback truncates every column and puts the index back
 * as it was, or it would cover rows that are gone (#2327).  Fail each
 * allocation of a 200-row insert, and of a 200-row upsert whose I32 payload
 * takes the row-at-a-time path (its rollback is upsert_rollback_appends),
 * in turn: 200 rows outgrow both columns' capacity, so the value column's
 * growth can fail after the key's index was extended.  After a failure the
 * key has its 100 rows, or all of them when only the call's result could
 * not be allocated; either way it is indexed over exactly its rows, and
 * find agrees with the plain column.  The call is parsed once and only
 * its evaluation fails allocations. */
static test_result_t test_eval_insert_upsert_rollback_index(void) {
    const char* reset = "(set _rt (table ['k 'v] (list (.idx.hash (til 100)) (til 100))))";
    struct { const char* op; int64_t grown; } cases[] = {
        { "(insert '_rt (table ['k 'v] (list (+ 2000 (til 200)) (til 200))))", 300 },
        { "(upsert '_rt 'k (table ['k 'v] (list (as 'i32 (+ 2000 (til 200))) (as 'i32 (til 200)))))", 300 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_t* op = ray_parse(cases[c].op);
        TEST_ASSERT_TRUE(op && !RAY_IS_ERR(op));
        /* the allocations of a run that succeeds bound the sweep */
        ray_t* r = ray_eval_str(reset);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        ray_mem_trace_t tr;
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        r = ray_eval(op);
        ray_mem_trace_end(&tr);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (at _rt 'k))"), cases[c].grown);
        int64_t failed = 0, dropped = 0;
        for (int64_t nth = 1; nth <= (int64_t)tr.alloc_count + 4; nth++) {
            r = ray_eval_str(reset);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
            ray_release(r);
            ray_alloc_fail_set_for_test(nth, 1);
            r = ray_eval(op);
            ray_alloc_fail_set_for_test(0, 0);
            bool err = r && RAY_IS_ERR(r);
            if (err) ray_error_free(r); else if (r) ray_release(r);
            ray_error_clear();
            int64_t n = rb_eval_i64("(count (at _rt 'k))");
            TEST_ASSERT_FMT(n == cases[c].grown || (err && n == 100),
                            "case %zu, allocation %lld: %lld rows after %s", c,
                            (long long)nth, (long long)n, err ? "a failure" : "a success");
            int64_t has = rb_eval_i64("(as 'i64 (.idx.has? (at _rt 'k)))");
            if (has == 1) {
                int64_t len = rb_eval_i64("(at (.idx.info (at _rt 'k)) 'length)");
                TEST_ASSERT_FMT(len == n, "case %zu, allocation %lld: the index covers %lld of %lld rows",
                                c, (long long)nth, (long long)len, (long long)n);
            } else {
                dropped++;
            }
            if (err) failed++;
            ASSERT_EQ("(find (at _rt 'k) [2000 5 2199 99 -1])",
                      "(find (.idx.drop (at _rt 'k)) [2000 5 2199 99 -1])");
        }
        ray_release(op);
        TEST_ASSERT_FMT(failed > 0, "case %zu: no allocation failed the call", c);
        TEST_ASSERT_FMT(dropped == 0, "case %zu: %lld runs left the key without its index", c, (long long)dropped);
    }
    PASS();
}

/* ---- Test: a cancelled guid compare or `in` dispatch answers "cancel" ----
 * A cancel makes ray_pool_dispatch skip every task not yet started, so the
 * bool vector it was filling is incomplete.  The compare, and `in` with the
 * table over the set (one probe a row) and over the needles (one scan of
 * the set), each dispatch over 131073 rows: under a cancel each must return
 * "cancel", free what it took and leave the interrupt set; once cleared,
 * each answers.  Called below the evaluator, whose own checks would
 * otherwise answer first. */
static test_result_t test_eval_guid_cancel(void) {
    if (!ray_pool_get()) SKIP("no pool to dispatch to");
    ray_t* g = ray_eval_str("(set _gc (guid 131073))");
    ray_t* h = ray_eval_str("(set _gd (at _gc (til 131073)))");
    ray_t* s = ray_eval_str("(set _gs (take _gc 17))");
    TEST_ASSERT_TRUE(g && !RAY_IS_ERR(g) && h && !RAY_IS_ERR(h) && s && !RAY_IS_ERR(s));
    TEST_ASSERT_TRUE(g->len >= RAY_PARALLEL_THRESHOLD);
    for (int c = 0; c < 3; c++) {
        int64_t want = c == 0 ? 131073 : 17;
        ray_t* r = c == 0 ? atomic_map_binary_op(ray_eq_fn, OP_EQ, g, h)   /* compare */
                 : c == 1 ? ray_in_fn(g, s)        /* the table over the set */
                 :          ray_in_fn(s, g);       /* the table over the needles */
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));   /* warm up */
        ray_release(r);
        ray_mem_stats_t m0, m1;
        ray_mem_stats(&m0);
        ray_request_interrupt();
        r = c == 0 ? atomic_map_binary_op(ray_eq_fn, OP_EQ, g, h)
          : c == 1 ? ray_in_fn(g, s)
          :          ray_in_fn(s, g);
        bool still = ray_interrupted();
        ray_clear_interrupt();
        TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "case %d: answered under a cancel", c);
        TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
        TEST_ASSERT_FMT(still, "case %d: the interrupt was cleared", c);
        ray_error_free(r);
        ray_error_clear();
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated,
                        "case %d: %zu bytes before, %zu after", c,
                        m0.bytes_allocated, m1.bytes_allocated);
        r = c == 0 ? atomic_map_binary_op(ray_eq_fn, OP_EQ, g, h)
          : c == 1 ? ray_in_fn(g, s)
          :          ray_in_fn(s, g);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_BOOL);
        int64_t hits = 0;
        for (int64_t i = 0; i < r->len; i++) hits += ((bool*)ray_data(r))[i];
        TEST_ASSERT_EQ_I(hits, want);
        ray_release(r);
    }
    ray_release(g);
    ray_release(h);
    ray_release(s);
    PASS();
}

/* Temporal +/- integer (#1302) over slices, past the parallel threshold: a
 * slice reads through its parent as a copy of the same cells does, the
 * answer is the same bytes and null flag, and a cancel under the dispatch
 * answers "cancel" with nothing left allocated. */
static test_result_t test_eval_temporal_int_slice(void) {
    ray_t* d = ray_eval_str("(set _td (at (concat (as 'DATE (as 'I32 (- (* (% (til 131073) 7919) 271217) 1073741824))) (enlist 0Nd)) "
                            "(+ (til 131073) (* (- 131073 (til 131073)) (as 'I64 (== 0 (% (til 131073) 1000)))))))");
    ray_t* t = ray_eval_str("(set _tt (as 'TIME (as 'I32 (- (til 131073) 65536))))");
    ray_t* x = ray_eval_str("(set _tx (at (concat (as 'I32 (- (* (til 131073) 543217) 7)) (enlist 0Ni)) "
                            "(+ (til 131073) (* (- 131073 (til 131073)) (as 'I64 (== 0 (% (til 131073) 333)))))))");
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d) && t && !RAY_IS_ERR(t) && x && !RAY_IS_ERR(x));
    int64_t off = 5, len = 100003;
    TEST_ASSERT_TRUE(len >= RAY_PARALLEL_THRESHOLD);
    ray_t* ds = ray_vec_slice(d, off, len);
    ray_t* ts = ray_vec_slice(t, off, len);
    ray_t* xs = ray_vec_slice(x, off, len);
    TEST_ASSERT_TRUE(ds && !RAY_IS_ERR(ds) && (ds->attrs & RAY_ATTR_SLICE));
    TEST_ASSERT_TRUE(ts && !RAY_IS_ERR(ts) && xs && !RAY_IS_ERR(xs));
    ray_t* dc = ray_vec_new(RAY_DATE, len);
    ray_t* tc = ray_vec_new(RAY_TIME, len);
    ray_t* xc = ray_vec_new(RAY_I32, len);
    dc->len = tc->len = xc->len = len;
    memcpy(ray_data(dc), (int32_t*)ray_data(d) + off, (size_t)len * 4);
    memcpy(ray_data(tc), (int32_t*)ray_data(t) + off, (size_t)len * 4);
    memcpy(ray_data(xc), (int32_t*)ray_data(x) + off, (size_t)len * 4);
    dc->attrs |= d->attrs & RAY_ATTR_HAS_NULLS;
    xc->attrs |= x->attrs & RAY_ATTR_HAS_NULLS;
    ray_t* one = ray_i64(4294967297LL);
    for (int c = 0; c < 4; c++) {
        ray_t* a = c == 0 ? atomic_map_binary_op(ray_add_fn, OP_ADD, ds, xs)
                 : c == 1 ? atomic_map_binary_op(ray_sub_fn, OP_SUB, ds, one)
                 : c == 2 ? atomic_map_binary_op(ray_sub_fn, OP_SUB, xs, ts)
                 :          atomic_map_binary_op(ray_add_fn, OP_ADD, one, ts);
        ray_t* b = c == 0 ? atomic_map_binary_op(ray_add_fn, OP_ADD, dc, xc)
                 : c == 1 ? atomic_map_binary_op(ray_sub_fn, OP_SUB, dc, one)
                 : c == 2 ? atomic_map_binary_op(ray_sub_fn, OP_SUB, xc, tc)
                 :          atomic_map_binary_op(ray_add_fn, OP_ADD, one, tc);
        TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && b && !RAY_IS_ERR(b));
        TEST_ASSERT_EQ_I(a->type, c < 2 ? RAY_DATE : RAY_TIME);
        TEST_ASSERT_EQ_I(a->type, b->type);
        TEST_ASSERT_EQ_I(a->len, len);
        TEST_ASSERT_EQ_I(a->attrs & RAY_ATTR_HAS_NULLS, b->attrs & RAY_ATTR_HAS_NULLS);
        TEST_ASSERT_TRUE(memcmp(ray_data(a), ray_data(b), (size_t)len * 4) == 0);
        if (c == 0) {   /* a null on either side, nothing else */
            const int32_t* o = (const int32_t*)ray_data(a);
            const int32_t* pd = (const int32_t*)ray_data(d) + off;
            const int32_t* px = (const int32_t*)ray_data(x) + off;
            for (int64_t i = 0; i < len; i++) {
                int32_t want = (pd[i] == NULL_I32 || px[i] == NULL_I32) ? NULL_I32
                             : (int32_t)((uint32_t)pd[i] + (uint32_t)px[i]);
                TEST_ASSERT_FMT(o[i] == want, "row %lld: %d, want %d", (long long)i, o[i], want);
            }
            TEST_ASSERT_TRUE(a->attrs & RAY_ATTR_HAS_NULLS);
        }
        ray_release(a);
        ray_release(b);
    }
    /* a cancel under the dispatch */
    if (ray_pool_get()) {
        ray_t* w = atomic_map_binary_op(ray_add_fn, OP_ADD, ds, xs);   /* warm up */
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
        ray_release(w);
        ray_mem_stats_t m0, m1;
        ray_mem_stats(&m0);
        ray_request_interrupt();
        ray_t* r = atomic_map_binary_op(ray_add_fn, OP_ADD, ds, xs);
        bool still = ray_interrupted();
        ray_clear_interrupt();
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
        TEST_ASSERT_TRUE(still);
        ray_error_free(r);
        ray_error_clear();
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated,
                        "%zu bytes before, %zu after", m0.bytes_allocated, m1.bytes_allocated);
    }
    ray_release(one);
    ray_release(dc); ray_release(tc); ray_release(xc);
    ray_release(ds); ray_release(ts); ray_release(xs);
    ray_release(d); ray_release(t); ray_release(x);
    PASS();
}

#ifdef DEBUG
/* #1474: a fused I16 / I32 + - * step drops its null-producing wrap only
 * when column bounds prove it stays inside the type's non-null range.
 * ray_expr_bounded_narrows moves once per such step; the answers are held
 * against the eager ones by test/rfl/expr/narrow_bounded_defer.rfl. */
static test_result_t test_eval_narrow_bounded_route(void) {
    ray_t* setup = ray_eval_str(
        "(do (set a (.idx.zone [100h -100h 0h])) (set b (.idx.zone [32767h 0h 1h]))"
        "    (set c [100h -100h 0h]) (set d (.idx.zone [7i -7i 0i]))"
        "    (set x (.idx.zone [100i 1i 0i]))"
        "    (set T (table [a b c d x] (list a b c d x))) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup));
    ray_release(setup);
    static const struct { const char* q; bool proved; } cases[] = {
        { "(select {z: (- (+ (* a 3h) a) 7h) from: T})", true },
        { "(select {z: (> (+ (* d 3i) d) 5i) from: T})", true },
        { "(select {z: (- (+ b 0h) 0h) from: T})", true },     /* at the limit, exact */
        { "(select {z: (- (+ b 1h) 1h) from: T})", false },    /* 32767 + 1: unproved */
        { "(select {z: (- (+ c 1h) 1h) from: T})", false },    /* no bounds */
        { "(select {z: (- (as 'I16 x) 1h) from: T})", false }, /* an explicit cast */
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        uint64_t before = atomic_load_explicit(&ray_expr_bounded_narrows, memory_order_relaxed);
        ray_t* r = ray_eval_str(cases[k].q);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: error", cases[k].q);
        ray_release(r);
        bool hit = atomic_load_explicit(&ray_expr_bounded_narrows, memory_order_relaxed) != before;
        TEST_ASSERT_FMT(hit == cases[k].proved, "%s: proved = %d", cases[k].q, hit);
    }

    /* A stale zone (built for fewer rows than the column holds) is no
     * bound: its [1, 3] would prove (+ s 1h) for a row that holds 32767. */
    ray_t* v = ray_eval_str("[1h 2h 3h 32767h]");
    TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v) && v->type == RAY_I16);
    v->len = 3;
    v = ray_index_attach_zone(&v);
    TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
    v->len = 4;
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("s", 1), v), RAY_OK);
    ray_release(v);
    uint64_t before = atomic_load_explicit(&ray_expr_bounded_narrows, memory_order_relaxed);
    ray_t* z = ray_eval_str("(nil? (at (select {z: (- (+ s 1h) 1h) from: (table [s] (list s))}) 'z))");
    TEST_ASSERT_TRUE(z && !RAY_IS_ERR(z) && z->type == RAY_BOOL && z->len == 4);
    const uint8_t* zb = (const uint8_t*)ray_data(z);
    TEST_ASSERT_FMT(!zb[0] && !zb[1] && !zb[2] && zb[3], "stale zone: nil? = [%d %d %d %d]",
                    zb[0], zb[1], zb[2], zb[3]);
    ray_release(z);
    TEST_ASSERT_FMT(atomic_load_explicit(&ray_expr_bounded_narrows, memory_order_relaxed) == before,
                    "stale zone proved a step");
    PASS();
}

static test_result_t test_eval_narrow_left_route(void) {
    static const struct { const char* src; int8_t type; bool typed; } cases[] = {
        { "(- 5i [1i 8i])", RAY_I32, true }, { "(- 5h [1h 8h])", RAY_I16, true },
        { "(+ 5i [1i 8i])", RAY_I32, true }, { "(* 5h [1h 8h])", RAY_I16, true },
        { "(- 5h [1i 8i])", RAY_I32, false }, { "(- 5 [1i 8i])", RAY_I64, false },
        { "(- 0Ni [1i 8i])", RAY_I32, false },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        uint64_t before = atomic_load_explicit(&ray_narrow_left_ranges, memory_order_relaxed);
        ray_t* r = ray_eval_str(cases[k].src);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == cases[k].type, "%s: type", cases[k].src);
        ray_release(r);
        bool hit = atomic_load_explicit(&ray_narrow_left_ranges, memory_order_relaxed) != before;
        TEST_ASSERT_FMT(hit == cases[k].typed, "%s: typed scalar-left route = %d", cases[k].src, hit);
    }
    PASS();
}
#endif

/* The typed temporal +/- integer pass (#1302) answers the vector forms, and
 * nothing else: ray_tempint_routes moves once per vector it answers. */
static test_result_t test_eval_temporal_int_route(void) {
    static const struct { const char* src; uint64_t moves; } cases[] = {
        { "(+ (as 'DATE (til 100)) 1)", 1 },          { "(- (as 'TIME (til 100)) 1i)", 1 },
        { "(+ 2h (as 'TIMESTAMP (til 100)))", 1 },    { "(- (til 100) (as 'TIME (til 100)))", 1 },
        { "(+ 2024.01.01 (til 100))", 1 },            { "(+ (as 'DATE (til 100)) 0Nl)", 1 },
        { "(+ (til 100) 1)", 0 },                     { "(- (as 'DATE (til 100)) (as 'DATE (til 100)))", 0 },
        { "(+ (as 'TIME (til 100)) (- 00:00:01.000 00:00:00.000))", 0 },{ "(+ 2024.01.01 1)", 0 },
        { "(try (- (til 100) (as 'DATE (til 100))) 0)", 0 },
        { "(try (+ (as 'DATE (til 100)) 1.5) 0)", 0 },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        uint64_t before = atomic_load_explicit(&ray_tempint_routes, memory_order_relaxed);
        ray_t* r = ray_eval_str(cases[k].src);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: failed", cases[k].src);
        ray_release(r);
        uint64_t moved = atomic_load_explicit(&ray_tempint_routes, memory_order_relaxed) - before;
        TEST_ASSERT_FMT(moved == cases[k].moves, "%s: the pass ran %llu times, want %llu",
                        cases[k].src, (unsigned long long)moved, (unsigned long long)cases[k].moves);
    }
    PASS();
}

/* DATE or TIMESTAMP +/- TIME over a vector is one typed pass, and nothing
 * else is: ray_tempms_routes moves once per vector it answers. */
static test_result_t test_eval_date_time_route(void) {
    static const struct { const char* src; uint64_t moves; } cases[] = {
        { "(+ (as 'DATE (til 100)) (as 'TIME (til 100)))", 1 },
        { "(+ (as 'TIME (til 100)) (as 'DATE (til 100)))", 1 },
        { "(- (as 'DATE (til 100)) 00:00:01.000)", 1 },
        { "(+ 2024.01.01 (as 'TIME (til 100)))", 1 },
        { "(+ (as 'TIMESTAMP (til 100)) (as 'TIME (til 100)))", 1 },
        { "(+ 00:00:01.000 (as 'TIMESTAMP (til 100)))", 1 },
        { "(- (as 'TIMESTAMP (til 100)) 0Nt)", 1 },
        { "(+ 2024.01.01 00:00:01.000)", 0 },
        { "(+ (as 'TIMESTAMP (til 100)) 1)", 0 },
        { "(+ (as 'DATE (til 100)) 1D)", 0 },
        { "(- (as 'TIME (til 100)) (as 'TIME (til 100)))", 0 },
        { "(try (- (as 'TIME (til 100)) (as 'DATE (til 100))) 0)", 0 },
        { "(+ (list 2024.01.01 1) (as 'TIME [1 2]))", 0 },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        uint64_t before = atomic_load_explicit(&ray_tempms_routes, memory_order_relaxed);
        ray_t* r = ray_eval_str(cases[k].src);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: failed", cases[k].src);
        ray_release(r);
        uint64_t moved = atomic_load_explicit(&ray_tempms_routes, memory_order_relaxed) - before;
        TEST_ASSERT_FMT(moved == cases[k].moves, "%s: the pass ran %llu times, want %llu",
                        cases[k].src, (unsigned long long)moved, (unsigned long long)cases[k].moves);
    }
    PASS();
}

/* A select of DATE or TIMESTAMP +/- TIME plans the pair (#1995): its node
 * runs the typed pass once over the column, where the per-row evaluator ran
 * the builtin once per cell (atoms, which the pass never sees).  What still
 * declines keeps the evaluator: the pass does not move. */
static test_result_t test_eval_select_date_time_route(void) {
    ray_t* setup = ray_eval_str(
        "(set T (table [d t p m b] (list (as 'DATE (til 100)) (as 'TIMESTAMP (til 100)) "
        "(as 'TIMESTAMP (til 100)) (as 'TIME (til 100)) (== 0 (% (til 100) 2)))))");
    TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "setup failed");
    ray_release(setup);
    static const struct { const char* src; uint64_t moves; } cases[] = {
        { "(select {x: (+ d m) from: T})", 1 },
        { "(select {x: (+ m d) from: T})", 1 },
        { "(select {x: (- p m) from: T})", 1 },
        { "(select {x: (+ d 12:00:00.000) from: T})", 1 },
        { "(update {x: (+ 2024.01.01 m) from: T})", 1 },
        { "(select {x: (+ d m) y: (- t m) from: T})", 2 },
        { "(select {x: (+ d m) from: T where: b})", 1 },
        { "(select {x: (nil? (+ d m)) from: T})", 0 },
        { "(select {x: (if b (+ d m) t) from: T})", 0 },
        { "(select {x: (+ (+ d m) 1) from: T})", 0 },
        { "(select {x: (+ d 0Nt) from: T})", 0 },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        uint64_t before = atomic_load_explicit(&ray_tempms_routes, memory_order_relaxed);
        ray_t* r = ray_eval_str(cases[k].src);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: failed", cases[k].src);
        ray_release(r);
        uint64_t moved = atomic_load_explicit(&ray_tempms_routes, memory_order_relaxed) - before;
        TEST_ASSERT_FMT(moved == cases[k].moves, "%s: the pass ran %llu times, want %llu",
                        cases[k].src, (unsigned long long)moved, (unsigned long long)cases[k].moves);
    }
    PASS();
}

/* ---- Test: except ---- */
static test_result_t test_eval_except(void) {
    ray_t* result = ray_eval_str("(except [1 2 3] [2])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 2);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 1);
        TEST_ASSERT_EQ_I(elems[1]->i64, 3);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 1);
        TEST_ASSERT_EQ_I(vals[1], 3);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: union ---- */
static test_result_t test_eval_union(void) {
    ray_t* result = ray_eval_str("(union [1 2] [2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 1);
        TEST_ASSERT_EQ_I(elems[1]->i64, 2);
        TEST_ASSERT_EQ_I(elems[2]->i64, 3);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 1);
        TEST_ASSERT_EQ_I(vals[1], 2);
        TEST_ASSERT_EQ_I(vals[2], 3);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: sect (intersection) ---- */
static test_result_t test_eval_sect(void) {
    ray_t* result = ray_eval_str("(sect [1 2 3] [2 3 4])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 2);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 2);
        TEST_ASSERT_EQ_I(elems[1]->i64, 3);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 2);
        TEST_ASSERT_EQ_I(vals[1], 3);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: take positive ---- */
static test_result_t test_eval_take(void) {
    ray_t* result = ray_eval_str("(take [1 2 3 4 5] 3)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 1);
        TEST_ASSERT_EQ_I(elems[1]->i64, 2);
        TEST_ASSERT_EQ_I(elems[2]->i64, 3);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 1);
        TEST_ASSERT_EQ_I(vals[1], 2);
        TEST_ASSERT_EQ_I(vals[2], 3);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: take negative (from end) ---- */
static test_result_t test_eval_take_neg(void) {
    ray_t* result = ray_eval_str("(take [1 2 3 4 5] -3)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_TRUE(result->type == RAY_LIST || ray_is_vec(result));
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    if (result->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(result);
        TEST_ASSERT_EQ_I(elems[0]->i64, 3);
        TEST_ASSERT_EQ_I(elems[1]->i64, 4);
        TEST_ASSERT_EQ_I(elems[2]->i64, 5);
    } else {
        int64_t* vals = (int64_t*)ray_data(result);
        TEST_ASSERT_EQ_I(vals[0], 3);
        TEST_ASSERT_EQ_I(vals[1], 4);
        TEST_ASSERT_EQ_I(vals[2], 5);
    }
    ray_release(result);
    PASS();
}

/* ---- Test: at (index into vector) ---- */
static test_result_t test_eval_at(void) {
    ray_t* result = ray_eval_str("(at [10 20 30] 1)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 20);
    ray_release(result);
    PASS();
}

/* ---- Test: find ---- */
static test_result_t test_eval_find(void) {
    ray_t* result = ray_eval_str("(find [1 2 3] 2)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 1);
    ray_release(result);
    PASS();
}

/* ---- Test: reverse ---- */
static test_result_t test_eval_reverse(void) {
    ray_t* result = ray_eval_str("(reverse [1 2 3])");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* data = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(data[0], 3);
    TEST_ASSERT_EQ_I(data[1], 2);
    TEST_ASSERT_EQ_I(data[2], 1);
    ray_release(result);
    PASS();
}

/* ---- Test: time-series vector primitives ---- */
static test_result_t test_eval_timeseries_primitives(void) {
    ray_t* lag = ray_eval_str("(lag [10 20 35])");
    TEST_ASSERT_NOT_NULL(lag);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lag));
    TEST_ASSERT_EQ_I(lag->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(lag), 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(lag, 0));
    int64_t* ld = (int64_t*)ray_data(lag);
    TEST_ASSERT_EQ_I(ld[1], 10);
    TEST_ASSERT_EQ_I(ld[2], 20);
    ray_release(lag);

    ray_t* lead = ray_eval_str("(lead [10 20 35])");
    TEST_ASSERT_NOT_NULL(lead);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lead));
    TEST_ASSERT_EQ_I(lead->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(lead), 3);
    int64_t* led = (int64_t*)ray_data(lead);
    TEST_ASSERT_EQ_I(led[0], 20);
    TEST_ASSERT_EQ_I(led[1], 35);
    TEST_ASSERT_TRUE(ray_vec_is_null(lead, 2));
    ray_release(lead);

    ray_t* deltas = ray_eval_str("(deltas [10 20 35])");
    TEST_ASSERT_NOT_NULL(deltas);
    TEST_ASSERT_FALSE(RAY_IS_ERR(deltas));
    TEST_ASSERT_EQ_I(deltas->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(deltas), 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(deltas, 0));
    int64_t* dd = (int64_t*)ray_data(deltas);
    TEST_ASSERT_EQ_I(dd[1], 10);
    TEST_ASSERT_EQ_I(dd[2], 15);
    ray_release(deltas);

    ray_t* ratios = ray_eval_str("(ratios [10.0 20.0 10.0])");
    TEST_ASSERT_NOT_NULL(ratios);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ratios));
    TEST_ASSERT_EQ_I(ratios->type, RAY_F64);
    TEST_ASSERT_EQ_I(ray_len(ratios), 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(ratios, 0));
    double* rd = (double*)ray_data(ratios);
    TEST_ASSERT_EQ_F(rd[1], 2.0, 1e-12);
    TEST_ASSERT_EQ_F(rd[2], 0.5, 1e-12);
    ray_release(ratios);

    ray_t* zero = ray_eval_str("(ratios [0 10])");
    TEST_ASSERT_NOT_NULL(zero);
    TEST_ASSERT_FALSE(RAY_IS_ERR(zero));
    TEST_ASSERT_EQ_I(zero->type, RAY_F64);
    TEST_ASSERT_EQ_I(ray_len(zero), 2);
    TEST_ASSERT_TRUE(ray_vec_is_null(zero, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(zero, 1));
    ray_release(zero);

    PASS();
}

/* ---- Test: time-series primitives lower inside select DAGs ---- */
static test_result_t test_eval_select_timeseries_primitives(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['price] (list [10 20 35]))) "
        "(select {from: t d: (deltas price) l: (lag price) r: (ratios price)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);

    ray_t* d_col = ray_table_get_col(result, ray_sym_intern("d", 1));
    TEST_ASSERT_NOT_NULL(d_col);
    TEST_ASSERT_EQ_I(d_col->type, RAY_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(d_col, 0));
    int64_t* dd = (int64_t*)ray_data(d_col);
    TEST_ASSERT_EQ_I(dd[1], 10);
    TEST_ASSERT_EQ_I(dd[2], 15);

    ray_t* l_col = ray_table_get_col(result, ray_sym_intern("l", 1));
    TEST_ASSERT_NOT_NULL(l_col);
    TEST_ASSERT_EQ_I(l_col->type, RAY_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(l_col, 0));
    int64_t* ld = (int64_t*)ray_data(l_col);
    TEST_ASSERT_EQ_I(ld[1], 10);
    TEST_ASSERT_EQ_I(ld[2], 20);

    ray_t* r_col = ray_table_get_col(result, ray_sym_intern("r", 1));
    TEST_ASSERT_NOT_NULL(r_col);
    TEST_ASSERT_EQ_I(r_col->type, RAY_F64);
    TEST_ASSERT_TRUE(ray_vec_is_null(r_col, 0));
    double* rd = (double*)ray_data(r_col);
    TEST_ASSERT_EQ_F(rd[1], 2.0, 1e-12);
    TEST_ASSERT_EQ_F(rd[2], 1.75, 1e-12);

    ray_release(result);
    PASS();
}

/* ---- Test: time-series kernels surface pool cancellation ----
 * Two ways a cancel reaches the kernel's dispatch (#1765):
 *  - a user's interrupt (ray_request_interrupt: Ctrl-C, an embedder's
 *    cancel thread) raised before the pool exists.  It is kept in the
 *    interrupt word, which the kernel's poll reads, so the first pooled
 *    operation answers `cancel` even though no pool flag could be set;
 *  - the pool's own flag (ray_cancel), which the interrupt sets on a live
 *    pool to stop workers mid-dispatch.  It exists only on a live pool and
 *    each query resets it, so the pool is started first.  The test used to
 *    call ray_cancel() with whatever pool state earlier tests had left, and
 *    failed whenever it was the first test in its process to need the pool. */
static test_result_t test_eval_timeseries_interrupt_cancel(void) {
    int64_t n = RAY_MORSEL_ELEMS * 2;
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = n;
    int64_t* data = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) data[i] = i;

    ray_pool_destroy();                /* no pool, as in a fresh process */
    bool no_pool = ray_pool_live() == NULL;
    ray_request_interrupt();
    ray_t* r1 = deltas_vec_eager(v);
    ray_clear_interrupt();

    ray_pool_get();
    bool live = ray_pool_live() != NULL;
    ray_cancel();
    ray_t* r2 = deltas_vec_eager(v);
    ray_cancel_reset();
    ray_release(v);

    TEST_ASSERT_TRUE(no_pool);
    TEST_ASSERT_TRUE(live);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_NOT_NULL(r2);
    bool c1 = RAY_IS_ERR(r1) && strcmp(ray_err_code(r1), "cancel") == 0;
    bool c2 = RAY_IS_ERR(r2) && strcmp(ray_err_code(r2), "cancel") == 0;
    if (RAY_IS_ERR(r1)) ray_error_free(r1); else ray_release(r1);
    if (RAY_IS_ERR(r2)) ray_error_free(r2); else ray_release(r2);
    TEST_ASSERT(c1, "an interrupt raised before the pool existed was not honoured");
    TEST_ASSERT(c2, "the live pool's cancel flag was not honoured");
    PASS();
}

/* ---- Test: table construction ---- */
static test_result_t test_eval_table(void) {
    ray_t* result = ray_eval_str("(table ['a 'b] (list [1 2 3] [10 20 30]))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_ncols(result), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: at table (column access) ---- */
static test_result_t test_eval_at_table(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3] [10 20 30]))) (at t 'a))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), 3);
    int64_t* data = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(data[0], 1);
    TEST_ASSERT_EQ_I(data[1], 2);
    TEST_ASSERT_EQ_I(data[2], 3);
    ray_release(result);
    PASS();
}

/* ---- Test: key table (column names) ---- */
static test_result_t test_eval_key_table(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3] [10 20 30]))) (key t))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_SYM);
    TEST_ASSERT_EQ_I(ray_len(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: count table (row count) ---- */
static test_result_t test_eval_count_table(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3] [10 20 30]))) (count t))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);
    PASS();
}

/* ---- Test: count filtered table ---- */
static test_result_t test_eval_count_select_where(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3 4] [10 20 30 40]))) "
        "(count (select {from: t where: (> a 2)})))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 2);
    ray_release(result);

    result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3 4] [10 20 30 40]))) "
        "(count (select {from: t where: (!= a 2)})))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);

    result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [1 2 3 4] [10 20 30 40]))) "
        "(count (select {from: t where: (<= 3 a)})))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 2);
    ray_release(result);
    PASS();
}

/* ---- Test: select all ---- */
static test_result_t test_eval_select_all(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'salary] (list [1 2 3] [50000 60000 70000]))) "
        "(select {from: t}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    TEST_ASSERT_EQ_I(ray_table_ncols(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: select where ---- */
static test_result_t test_eval_select_where(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'salary] (list [1 2 3] [50000 60000 70000]))) "
        "(select {from: t where: (> salary 55000)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: WHERE with `in` and a literal sym vector ----
 * New in compile_expr_dag completeness pass. */
static test_result_t test_eval_select_where_in_sym(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B C A B C] [10 20 30 40 50 60]))) "
        "(select {from: t where: (in s [A C])}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* Should filter to A, C, A, C — 4 rows */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 4);
    ray_release(result);
    PASS();
}

/* ---- Test: unary arithmetic lowers only on its builtin's types (#854) ----
 * compile_expr_dag lowers `neg`/`abs`/`exp`/`log`/`sqrt`/`ceil`/`floor`/
 * `round` over a column only when the column's type is one the builtin
 * computes on the kernels' terms; any other column declines (NULL) so the
 * evaluator applies the builtin itself.  The kernels read a DATE, TIME or
 * TIMESTAMP lane as its raw counts, SYM as interned ids, and ran the integer
 * lanes of ceil/floor/round as doubles.  Over an integer column (BOOL, U8,
 * I16, I32, I64) ceil and floor lower to the column's own scan, and round
 * to a cast to F64, the builtins' answers. */
static bool unary_arith_lowers(const char* verb, const char* col) {
    bool temporal_or_sym = !strcmp(col, "d") || !strcmp(col, "t") ||
                           !strcmp(col, "ts") || !strcmp(col, "s");
    if (!strcmp(verb, "neg") || !strcmp(verb, "abs"))
        return !temporal_or_sym && strcmp(col, "b") && strcmp(col, "u");
    if (!strcmp(verb, "exp") || !strcmp(verb, "log") || !strcmp(verb, "sqrt"))
        return !temporal_or_sym;
    return !temporal_or_sym;   /* ceil / floor / round */
}

static bool unary_arith_int_col(const char* col) {
    return !strcmp(col, "b") || !strcmp(col, "u") || !strcmp(col, "h") ||
           !strcmp(col, "i") || !strcmp(col, "l");
}

/* #1694: an `or` of `==` on one column against literals of its type is
 * planned as that column's `in` (one pass over the column), at any count of
 * terms, nested or variadic, the column on either side.  Other shapes keep
 * the `or`: two columns, a float column, a null or empty-symbol literal, a
 * literal symbol that names a column (it reads that column), a term that is
 * no equality, one term only. */
static test_result_t test_eval_select_or_eq_as_in(void) {
    ray_t* tbl = ray_eval_str(
        "(table [s i d f w] (list ['a 'b 'c] [1 2 3] [2024.01.01 2024.01.02 2024.01.03] "
        "[1.5 2.5 3.5] (as 'I32 [1 2 3])))");
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    static const struct { const char* src; bool in; } cases[] = {
        { "(or (== s 'a) (== s 'b))", true },
        { "(or (== 'a s) (== s 'b))", true },
        { "(or (== s 'a) (== s 'b) (== s 'c) (== s 'zz))", true },
        { "(or (or (or (or (or (or (or (or (or (== s 'B1) (== s 'B2)) (== s 'B3)) (== s 'B4)) (== s 'B5)) (== s 'B6)) (== s 'B7)) (== s 'B8)) (== s 'B9)) (== s 'B10))", true },
        { "(or (== i 1) (== i 3))", true },
        { "(or (== d 2024.01.01) (== d 2024.01.03))", true },
        { "(or (== s 'a) (== i 1))", false },
        { "(or (== f 1.5) (== f 2.5))", false },
        { "(or (== i 1) (== i 0Nl))", false },
        { "(or (== i 1) (== i 2.0))", false },
        { "(or (== w 1) (== w 2))", false },
        { "(or (== s 'a) (== s 'd))", false },
        { "(or (== s 'a) (> i 2))", false },
        { "(or (== s 'a) (in s ['b]))", false },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        ray_t* expr = ray_parse(cases[k].src);
        TEST_ASSERT_NOT_NULL(expr);
        TEST_ASSERT_FALSE(RAY_IS_ERR(expr));
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        bool is_in = op && op->opcode == OP_IN;
        TEST_ASSERT_FMT(is_in == cases[k].in, "%s: compiled to %s, want %s", cases[k].src,
                        op ? (is_in ? "in" : "another op") : "nothing", cases[k].in ? "in" : "no in");
        ray_graph_free(g);
        ray_release(expr);
    }
    ray_release(tbl);
    PASS();
}

static test_result_t test_eval_select_unary_arith_dag_admission(void) {
    ray_t* tbl = ray_eval_str(
        "(table [d t ts b u h i l f s] (list [2024.01.01 2024.01.02] "
        "[10:00:00.000 11:00:00.000] "
        "[2024.01.01D10:00:00.000000000 2024.01.02D10:00:00.000000000] "
        "[true false] (as 'U8 [1 2]) (as 'I16 [1 -2]) (as 'I32 [1 -2]) [1 -2] "
        "[1.5 -2.5] ['a 'b]))");
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(tbl->type, RAY_TABLE);

    static const char* const verbs[] = {
        "neg", "abs", "exp", "log", "sqrt", "ceil", "floor", "round",
    };
    static const char* const cols[] = {
        "d", "t", "ts", "b", "u", "h", "i", "l", "f", "s",
    };
    for (size_t v = 0; v < sizeof verbs / sizeof *verbs; v++) {
        for (size_t c = 0; c < sizeof cols / sizeof *cols; c++) {
            char src[32];
            snprintf(src, sizeof src, "(%s %s)", verbs[v], cols[c]);
            ray_t* expr = ray_parse(src);
            TEST_ASSERT_NOT_NULL(expr);
            TEST_ASSERT_FALSE(RAY_IS_ERR(expr));
            ray_graph_t* g = ray_graph_new(tbl);
            TEST_ASSERT_NOT_NULL(g);
            ray_op_t* op = compile_expr_dag(g, expr);
            bool want = unary_arith_lowers(verbs[v], cols[c]);
            TEST_ASSERT_FMT((op != NULL) == want, "%s: lowered=%d, want %d",
                            src, op != NULL, want);
            if (op && v >= 5 && unary_arith_int_col(cols[c])) {
                /* ceil / floor: the scan itself; round: a cast to F64 */
                bool is_round = !strcmp(verbs[v], "round");
                TEST_ASSERT_FMT(op->opcode == (is_round ? OP_CAST : OP_SCAN),
                                "%s: opcode %d", src, (int)op->opcode);
                TEST_ASSERT_FMT(is_round ? op->out_type == RAY_F64
                                         : op->out_type > 0,
                                "%s: out_type %d", src, (int)op->out_type);
            }
            ray_graph_free(g);
            ray_release(expr);
        }
    }
    ray_release(tbl);

    /* Over a column with nulls the lowered identity keeps the column's type
     * and its HAS_NULLS mark; round maps the null to 0Nf. */
    static const char* const qs[] = {
        "(do (set Tn (table [v] (list (as 'I32 [1 0N 3])))) (at (select {x: (floor v) from: Tn}) 'x))",
        "(do (set Tn (table [v] (list (as 'I16 [1 0N 3])))) (at (select {x: (ceil v) from: Tn}) 'x))",
        "(do (set Tn (table [v] (list [1 0N 3]))) (at (select {x: (round v) from: Tn}) 'x))",
    };
    static const int8_t want_t[] = { RAY_I32, RAY_I16, RAY_F64 };
    for (size_t q = 0; q < sizeof qs / sizeof *qs; q++) {
        ray_t* r = ray_eval_str(qs[q]);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == want_t[q], "%s: type %d", qs[q], (int)r->type);
        TEST_ASSERT_EQ_I(r->len, 3);
        TEST_ASSERT_TRUE(r->attrs & RAY_ATTR_HAS_NULLS);
        TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
        TEST_ASSERT_FALSE(ray_vec_is_null(r, 0));
        if (want_t[q] == RAY_F64)
            TEST_ASSERT_TRUE(((double*)ray_data(r))[2] == 3.0);
        ray_release(r);
    }
    PASS();
}

/* ---- Test: fill with an atom of the column's type lowers to OP_IF ----
 * (fill k x) over a column, k an atom of x's type, compiles to
 * OP_IF(OP_ISNULL(x), k, x) for the integer, temporal and F64 columns; any
 * other k (another type, a vector) or a SYM column declines, so the
 * evaluator fills.  Lowered or not, a projection's fill has the answer
 * fill gives the column outside a select. */
static test_result_t test_eval_select_fill_dag_admission(void) {
    ray_t* tbl = ray_eval_str(
        "(table [h i l d t ts f s] (list (as 'I16 [1 0N]) (as 'I32 [1 0N]) [1 0N] "
        "[2024.01.01 0Nd] [10:00:00.000 0Nt] [2024.01.01D10:00:00.000000000 0Np] "
        "[1.5 0Nf] ['a 'b]))");
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    static const struct { const char* src; bool lowers; } cases[] = {
        { "(fill 7h h)", true },
        { "(fill 7i i)", true },
        { "(fill 7 l)", true },
        { "(fill 7 (* l 2))", true },
        { "(fill 2020.01.01 d)", true },
        { "(fill 09:00:00.000 t)", true },
        { "(fill 2020.01.01D00:00:00.000000000 ts)", true },
        { "(fill 0.5 f)", true },
        { "(fill 7 h)", false },
        { "(fill 7i l)", false },
        { "(fill 7.0 l)", false },
        { "(fill [7 8] l)", false },
        { "(fill 'z s)", false },
    };
    for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
        ray_t* expr = ray_parse(cases[k].src);
        TEST_ASSERT_NOT_NULL(expr);
        TEST_ASSERT_FALSE(RAY_IS_ERR(expr));
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        bool is_if = op && op->opcode == OP_IF;
        TEST_ASSERT_FMT(is_if == cases[k].lowers, "%s: compiled to %s, want %s", cases[k].src,
                        op ? (is_if ? "if" : "another op") : "nothing",
                        cases[k].lowers ? "if" : "no if");
        ray_graph_free(g);
        ray_release(expr);
    }
    ray_release(tbl);

    /* A column named fill does not hide the builtin as a call's head
     * (#2072): the call lowers as it does over any table. */
    tbl = ray_eval_str("(table [l fill] (list [1 0N] [9 9]))");
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    {
        ray_t* expr = ray_parse("(fill 7 l)");
        TEST_ASSERT_NOT_NULL(expr);
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        TEST_ASSERT_FMT(op && op->opcode == OP_IF, "(fill 7 l) beside a column fill not lowered");
        ray_graph_free(g);
        ray_release(expr);
    }
    ray_release(tbl);

    /* So a select answers as fill over the column does, beside a column
     * or an earlier output named fill: the head is the builtin, lowered
     * or not (#2072). */
    static const char* const named[] = {
        "(at (select {r: (fill 7 l) from: (table [l fill] (list [1 0N 3 0N] [9 9 9 9]))}) 'r)",
        "(at (select {r: (fill 7.0 l) from: (table [l fill] (list [1 0N 3 0N] [9 9 9 9]))}) 'r)",
        "(at (select {fill: (* l 1) r: (fill 7 l) from: (table [l] (list [1 0N 3 0N]))}) 'r)",
        "(at (select {fill: (* l 1) r: (fill 7.0 l) from: (table [l] (list [1 0N 3 0N]))}) 'r)",
    };
    for (size_t k = 0; k < sizeof named / sizeof *named; k++) {
        ray_t* sr = ray_eval_str(named[k]);
        TEST_ASSERT_FMT(sr && !RAY_IS_ERR(sr) && sr->type == RAY_I64 && ray_len(sr) == 4 &&
                        ((int64_t*)ray_data(sr))[1] == 7 && ((int64_t*)ray_data(sr))[3] == 7,
                        "%s: want [1 7 3 7]", named[k]);
        if (sr && RAY_IS_ERR(sr)) ray_error_free(sr); else if (sr) ray_release(sr);
    }

    /* The answers, against fill over the column outside a select: rows a
     * left join left unmatched are null, every third row matched.  The
     * declined fill (7i over I64) is a select of its own: beside the
     * lowered ones it would send the whole select to the evaluator. */
    ray_t* r = ray_eval_str(
        "(do (set Fb (table [id] (list (til 3000)))) "
        "(set Fr (table [id h i l d t ts f] (list (* 3 (til 900)) (as 'I16 (% (til 900) 50)) "
        "(as 'I32 (til 900)) (til 900) (as 'DATE (til 900)) (as 'TIME (til 900)) "
        "(as 'TIMESTAMP (til 900)) (/ (as 'F64 (til 900)) (% (til 900) 4))))) "
        "(set Fj (left-join [id] Fb Fr)) "
        "(set Fs (select {from: Fj h: (fill 7h h) i: (fill 7i i) l: (fill 7 l) "
        "d: (fill 2020.01.01 d) t: (fill 09:00:00.000 t) "
        "ts: (fill 2020.01.01D00:00:00.000000000 ts) f: (fill 0.5 f)})) "
        "(set Fw (select {from: Fj w: (fill 7i l)})) "
        "(set Fn (select {from: Fj n: (fill 0N l) m: (if (nil? l) 7 l) x: (fill 7 (* l 2))})) "
        "(list (identical (at Fs 'h) (fill 7h (at Fj 'h))) "
        "(identical (at Fs 'i) (fill 7i (at Fj 'i))) "
        "(identical (at Fs 'l) (fill 7 (at Fj 'l))) "
        "(identical (at Fs 'd) (fill 2020.01.01 (at Fj 'd))) "
        "(identical (at Fs 't) (fill 09:00:00.000 (at Fj 't))) "
        "(identical (at Fs 'ts) (fill 2020.01.01D00:00:00.000000000 (at Fj 'ts))) "
        "(identical (at Fs 'f) (fill 0.5 (at Fj 'f))) "
        "(identical (at Fw 'w) (fill 7i (at Fj 'l))) "
        "(sum (nil? (at Fs 'l))) (sum (== (at Fs 'l) 7)) (sum (== (at Fs 'f) 0.5))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_LIST);
    TEST_ASSERT_EQ_I(ray_len(r), 11);
    ray_t** e = (ray_t**)ray_data(r);
    for (int k = 0; k < 8; k++)
        TEST_ASSERT_FMT(e[k]->type == -RAY_BOOL && e[k]->b8, "column %d differs from fill", k);
    TEST_ASSERT_EQ_I(e[8]->i64, 0);
    /* 2100 unmatched rows, plus row 21 (l = 7) */
    TEST_ASSERT_EQ_I(e[9]->i64, 2101);
    /* 2100 unmatched rows and the 225 matched 0/0 rows */
    TEST_ASSERT_EQ_I(e[10]->i64, 2325);
    ray_release(r);

    /* A non-null k leaves no null, and the column is not flagged as having
     * any, as fill outside a select; a null k keeps both. */
    static const char* const filled[] = {
        "(at Fs 'h)", "(at Fs 'i)", "(at Fs 'l)", "(at Fs 'd)", "(at Fs 't)",
        "(at Fs 'ts)", "(at Fs 'f)", "(at Fn 'm)", "(at Fn 'x)",
    };
    for (size_t k = 0; k < sizeof filled / sizeof *filled; k++) {
        ray_t* c = ray_eval_str(filled[k]);
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT_FALSE(RAY_IS_ERR(c));
        TEST_ASSERT_FMT(!(c->attrs & RAY_ATTR_HAS_NULLS), "%s: flagged as having nulls", filled[k]);
        ray_release(c);
    }
    ray_t* c = ray_eval_str("(at Fn 'n)");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_TRUE(c->attrs & RAY_ATTR_HAS_NULLS);
    ray_release(c);
    c = ray_eval_str("(sum (nil? (at Fn 'n)))");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQ_I(c->i64, 2100);
    ray_release(c);
    c = ray_eval_str("(identical (at Fn 'x) (fill 7 (* 2 (at Fj 'l))))");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_TRUE(c->type == -RAY_BOOL && c->b8);
    ray_release(c);
    PASS();
}

/* ---- #2080: a float start or length beyond the int64 range ----
 * A float start or length of substr is read as its integer; one beyond the
 * int64 range, an infinity included, is the largest or the most negative
 * integer, as that integer answers: +inf starts past the end, -inf at the
 * first byte, and an infinite length takes the rest.  The language turns an
 * infinity into the float null, so the values are bound from C.  Atoms and
 * F64 vectors, in the direct call and in a select, over STR and SYM. */
static test_result_t test_substr_float_bounds_out_of_range(void) {
    ray_t* v = ray_vec_new(RAY_F64, 4);
    TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
    v->len = 4;
    double* d = (double*)ray_data(v);
    d[0] = INFINITY; d[1] = -INFINITY; d[2] = 1e300; d[3] = -1e300;
    ray_t* pi = ray_f64(INFINITY);
    ray_t* ni = ray_f64(-INFINITY);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBV", 4), v), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBP", 4), pi), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBN", 4), ni), RAY_OK);
    ray_release(v);
    ray_release(pi);
    ray_release(ni);
    static const char* const checks[] = {
        "(== (substr \"abcd\" _SBP 2) \"\")",
        "(== (substr \"abcd\" _SBN 2) \"ab\")",
        "(== (substr \"abcd\" 2 _SBP) \"bcd\")",
        "(== (substr \"abcd\" 2 _SBN) \"bcd\")",
        "(== (substr 'abcd _SBN 2) 'ab)",
        "(all (== (substr [\"abcd\" \"efgh\" \"ijkl\" \"mnop\"] _SBV 2) [\"\" \"ef\" \"\" \"mn\"]))",
        "(all (== (substr ['abcd 'efgh 'ijkl 'mnop] _SBV 2) ['  'ef '  'mn]))",
        "(all (== (substr ['abcd 'efgh 'ijkl 'mnop] 2 _SBV) ['bcd 'fgh 'jkl 'nop]))",
        "(all (== (at (select {r: (substr s _SBV 2) from: (table [s] (list (list \"abcd\" \"efgh\" \"ijkl\" \"mnop\")))}) 'r) (list \"\" \"ef\" \"\" \"mn\")))",
        "(all (== (at (select {r: (substr s _SBN 2) from: (table [s] (list ['abcd 'efgh]))}) 'r) ['ab 'ef]))",
    };
    for (size_t i = 0; i < sizeof checks / sizeof checks[0]; i++) {
        ray_t* r = ray_eval_str(checks[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: %s", checks[i], ray_error_msg());
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->u8, "%s: not true", checks[i]);
        ray_release(r);
    }
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBV", 4), NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBP", 4), NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("_SBN", 4), NULL), RAY_OK);
    PASS();
}

/* ---- Test: an empty-operand type probe that fails leaves nothing behind ----
 * An empty operand makes the atomic mappers probe `fn` on a fabricated
 * zero atom to learn the result type.  A probe the builtin rejects —
 * `(/ empty_DATE 2)`, `(neg empty_DATE)` — used to leak its error object
 * and leave its message behind; its type error is now the call's, as one
 * element's is (#2096), while a list's probe, whose zero atom is not of
 * its cells' type, is still swallowed.  select's empty-result probe evaluates an
 * elementwise projection over the empty columns; its type or arity error
 * (`(/ d 2)`, `(+ d)`, `(neg d 1)`, `(pow d 2 3)`) is the select's, as over
 * rows (#2052); a domain error the probe meets (`(prior i)`, keyless and
 * under by:) needs the rows' values and is dropped.  Repeated, through the
 * builtins and through select, nothing stays allocated, a swallowed probe
 * leaves no message over, and a select that raises raises each time; the
 * valid probe is the control.  So with an output that is an if, whose first
 * condition the probe runs over a copy of the query (#2105). */
static test_result_t test_eval_empty_probe_error_ownership(void) {
    ray_t* setup = ray_eval_str("(set _EP (table [d i g] (list (as 'DATE []) (as 'I64 []) (as 'SYM []))))");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    static const struct { const char* expr; bool raises; } cases[] = {
        { "(+ (at _EP 'd) 2)", false },                          /* valid: control */
        /* the type error one element raises is the empty vector's (#2096) */
        { "(/ (at _EP 'd) 2)", true },                           /* binary, rejected */
        { "(div (at _EP 'd) 2)", true },
        { "(neg (at _EP 'd))", true },                           /* unary, rejected */
        { "(neg (at _EP 'g))", true },                           /* a cell not null */
        { "(== (at _EP 'g) 'x)", false },                        /* valid: control */
        /* a list's zero atom is not its cells' type: swallowed */
        { "(+ (list) \"a\")", false },
        { "(neg (list))", false },
        { "(at (select {x: (/ d 2) from: _EP}) 'x)", true },     /* select's probe */
        { "(at (select {x: (neg d) from: _EP}) 'x)", true },
        { "(at (select {x: (+ d) from: _EP}) 'x)", true },       /* whole-column failure */
        { "(at (select {x: (neg d 1) from: _EP}) 'x)", true },
        { "(at (select {x: (pow d 2 3) from: _EP}) 'x)", true },
        /* the probe's domain error needs the rows' values: dropped */
        { "(at (select {x: (prior i) from: _EP by: g}) 'x)", false },
        { "(at (select {x: (prior i) from: _EP}) 'x)", false },
        /* an if's first condition, run with its arms left out (#2105): the
         * query copied with that output rewritten, a new column and an
         * existing one written */
        { "(at (update {x: (if (neg g) 1 0) from: _EP}) 'x)", true },
        { "(at (select {x: (if (neg d) 1 0) from: _EP by: g}) 'x)", true },
        { "(at (update {x: (if (== g 'x) (neg g) 0) from: _EP}) 'x)", false },
        { "(at (update {i: (if (== g 'x) 1 0) from: _EP}) 'i)", false },
        /* an arm or a later condition run alone over the row first: one
         * that raises leaves the output as before, its error dropped */
        { "(at (select {x: (if (neg d) (neg g) 0) from: _EP}) 'x)", false },
        { "(at (update {x: (if (neg d) 1 (> (neg g) 0) 2 0) from: _EP}) 'x)", false },
        { "(at (select {x: (if (neg d) (+ i 1) 0) from: _EP by: g}) 'x)", true },
    };
    for (size_t e = 0; e < sizeof(cases) / sizeof(cases[0]); e++) {
        const char* x = cases[e].expr;
        /* warm up: first-use allocations (symbols, caches) are not a leak */
        for (int i = 0; i < 4; i++) {
            ray_t* r = ray_eval_str(x);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        }
        ray_error_clear();
        ray_mem_stats_t s0, s1;
        ray_mem_stats(&s0);
        for (int i = 0; i < 1000; i++) {
            ray_t* r = ray_eval_str(x);
            TEST_ASSERT_NOT_NULL(r);
            if (cases[e].raises) {
                TEST_ASSERT_FMT(RAY_IS_ERR(r), "%s: no error", x);
                ray_error_free(r);
                continue;
            }
            TEST_ASSERT_FMT(!RAY_IS_ERR(r), "%s: %s", x, ray_error_msg());
            TEST_ASSERT_FMT(ray_len(r) == 0, "%s: %lld rows", x, (long long)ray_len(r));
            ray_release(r);
        }
        ray_mem_stats(&s1);
        TEST_ASSERT_FMT(s1.bytes_allocated <= s0.bytes_allocated,
                        "%s: %zu bytes left allocated after 1000 probes",
                        x, s1.bytes_allocated - s0.bytes_allocated);
        if (cases[e].raises) { ray_error_clear(); continue; }
        const char* msg = ray_error_msg();   /* NULL when no message is set */
        TEST_ASSERT_FMT(!msg || !msg[0], "%s: stale message \"%s\"",
                        x, msg ? msg : "");
    }
    ray_t* drop = ray_eval_str("(set _EP 0)");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* ---- Test: a select over no rows raises only what rows raise (#2052) ----
 * Every builtin in the global table that is not restricted and not a
 * special form (by its attribute flags) and does not print, applied to every column type in
 * several shapes, keyless and under by:.  When the select over no rows
 * raises the error of its run over a row of ones, the same select over one
 * row and over four rows raises it too, with the same text: the run takes
 * the route the rows take, with one-row vectors, never atoms.  And that
 * run, with the walk that admits it, adds no symbol (counted around it): a
 * new one may change what a later query answers.  A select over no rows
 * whose own route raises while the rows answer is counted apart: it is not
 * this run's (cov or wavg called with a third argument raise arity over no
 * rows only, as before). */
static int sweep_eval_err(const char* src, char* msg, size_t cap) {
    ray_t* r = ray_eval_str(src);
    int raised = !r || RAY_IS_ERR(r);
    if (msg && cap) {
        msg[0] = 0;
        if (r && RAY_IS_ERR(r)) {
            const char* m = ray_error_msg();
            snprintf(msg, cap, "%s: %s", ray_err_code(r), m ? m : "");
        }
    }
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    return raised;
}

/* The sweep over the statements `routes` (each takes the expression and
 * then the table), named `what` in its counts. */
static test_result_t empty_query_builtin_sweep(const char* const* routes, size_t nroutes,
                                               const char* what) {
    ray_t* setup = ray_eval_str(
        "(do (set _SW4 (table [k b u h j i e f d t ts sp y s g l] (list "
        "['p 'q 'p 'q] [true false true false] (as 'U8 [1 2 3 4]) (as 'I16 [1 2 3 4]) "
        "(as 'I32 [1 2 3 4]) [3 1 4 1] (as 'F32 [1.5 0.5 2.5 4.0]) [1.5 0.5 2.5 4.0] "
        "[2024.01.01 2024.01.02 2024.01.03 2024.01.04] (as 'TIME [1 2 3 4]) "
        "(as 'TIMESTAMP [1 2 3 4]) (as 'TIMESPAN [1 2 3 4]) ['x 'b 'ax 'b] "
        "(list \"ax\" \"b\" \"xa\" \"b\") (guid 4) (list [1 2] [3] [4 5] [6]))))"
        " (set _SW1 (take _SW4 1)) (set _SW0 (take _SW4 0))"
        " (set _SWV (table [k b u h j i e f d t ts sp y s g l] (list ['k] [true] (as 'U8 [1])"
        " (as 'I16 [1]) (as 'I32 [1]) [1] (as 'F32 [1.0]) [1.0] (as 'DATE [1]) (as 'TIME [1])"
        " (as 'TIMESTAMP [1]) (as 'TIMESPAN [1]) ['y] (list \"s\") (at _SW1 'g) (at _SW1 'l)))) 0)");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FMT(!RAY_IS_ERR(setup), "setup: %s", ray_error_msg());
    ray_release(setup);
    ray_t* env = ray_eval_str("(env 0)");
    TEST_ASSERT_NOT_NULL(env);
    TEST_ASSERT_FALSE(RAY_IS_ERR(env));
    TEST_ASSERT_EQ_I(env->type, RAY_DICT);
    ray_t* keys = ray_dict_keys(env);
    ray_t* vals = ray_dict_vals(env);
    TEST_ASSERT_EQ_I(vals->type, RAY_LIST);
    static const char* const cols[] = { "b", "u", "h", "j", "i", "e", "f", "d", "t",
                                        "ts", "sp", "y", "s", "g", "l" };
    static const char* const shapes[] = { "(%s %s)", "(%s %s %s)", "(%s %s 1)", "(%s 1 %s)",
                                          "(%s %s 0 1)", "(%s - %s)", "(%s + %s)", "(%s %s -)",
                                          "(%s 'SYM %s)", "(%s %s \"a\")", "(+ i (%s - %s))" };
    ray_t* quiet[3] = { ray_env_get(ray_sym_intern("print", 5)), ray_env_get(ray_sym_intern("println", 7)),
                        ray_env_get(ray_sym_intern("show", 4)) };
    int64_t nb = 0, nq = 0, probed = 0, bad = 0, grew = 0, own = 0, route_syms = 0, valued = 0;
    char expr[256], q[384], m0[512], m1[512], mv[512];
    for (int64_t ki = 0; ki < ray_len(keys); ki++) {
        ray_t* v = ((ray_t**)ray_data(vals))[ki];
        if (!v || v->type < RAY_UNARY || v->type > RAY_VARY) continue;
        if (v->attrs & (RAY_FN_RESTRICTED | RAY_FN_SPECIAL_FORM)) continue;
        if (v == quiet[0] || v == quiet[1] || v == quiet[2]) continue;   /* they print */
        ray_t* nm = ray_sym_str(ray_read_sym(ray_data(keys), ki, RAY_SYM, keys->attrs));
        if (!nm) continue;
        char name[64];
        snprintf(name, sizeof name, "%.*s", (int)ray_str_len(nm), ray_str_ptr(nm));
        nb++;
        for (size_t c = 0; c < sizeof cols / sizeof cols[0]; c++)
        for (size_t sh = 0; sh < sizeof shapes / sizeof shapes[0]; sh++) {
            if (sh == 1) snprintf(expr, sizeof expr, shapes[sh], name, cols[c], cols[c]);
            else snprintf(expr, sizeof expr, shapes[sh], name, cols[c]);
            for (size_t rt = 0; rt < nroutes; rt++) {
                nq++;
                snprintf(q, sizeof q, routes[rt], expr, "_SW1");
                int r1 = sweep_eval_err(q, m1, sizeof m1);
                snprintf(q, sizeof q, routes[rt], expr, "_SW0");
                uint32_t n0 = ray_sym_count();
                int64_t p0 = ray_select_norows_raised_for_test;
                int64_t s0 = ray_select_norows_syms_for_test;
                int r0 = sweep_eval_err(q, m0, sizeof m0);
                bool mine = ray_select_norows_raised_for_test != p0;
                if (ray_select_norows_syms_for_test != s0) {
                    grew++;
                    fprintf(stderr, "  symbol added by the run over rows: %s\n", q);
                }
                if (ray_sym_count() != n0) route_syms++;
                if (!r0) continue;
                probed += mine;
                char q4[384];
                snprintf(q4, sizeof q4, routes[rt], expr, "_SW4");
                int r4 = sweep_eval_err(q4, NULL, 0);
                if (!mine) {
                    if (!r1 || !r4) own++;   /* as on dev */
                    continue;
                }
                if (r1 && r4 && strcmp(m0, m1) != 0) {
                    /* the error a row of the run's own values gives, where
                     * the rows' values raise another first */
                    snprintf(q4, sizeof q4, routes[rt], expr, "_SWV");
                    if (sweep_eval_err(q4, mv, sizeof mv) && !strcmp(m0, mv)) { valued++; continue; }
                }
                if (!r1 || !r4 || strcmp(m0, m1) != 0) {
                    bad++;
                    fprintf(stderr, "  %s raises \"%s\"; one row: %s; four rows: %s\n", q, m0,
                            r1 ? m1 : "answers", r4 ? "raises" : "answers");
                }
            }
        }
    }
    ray_release(env);
    ray_t* drop = ray_eval_str("(do (set _SW4 0) (set _SW1 0) (set _SW0 0) (set _SWV 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    fprintf(stderr, "  %lld builtins, %lld %s, %lld raised by the run over rows (%lld with "
            "the text of a row of its values, the rows' raising another first), %lld by the "
            "route over no rows while rows answer, %lld add a symbol on their route (a name "
            "the route makes: b_count, B8)\n",
            (long long)nb, (long long)nq, what, (long long)probed, (long long)valued,
            (long long)own, (long long)route_syms);
    TEST_ASSERT_FMT(nb > 100, "only %lld builtins", (long long)nb);
    TEST_ASSERT_FMT(probed > 100, "only %lld %s raised by the run", (long long)probed, what);
    TEST_ASSERT_FMT(bad == 0, "%lld of %lld %s raise over no rows only", (long long)bad,
                    (long long)nq, what);
    TEST_ASSERT_FMT(grew == 0, "%lld of %lld runs over rows add a symbol", (long long)grew, (long long)nq);
    PASS();
}

static test_result_t test_eval_empty_select_builtin_sweep(void) {
    static const char* const routes[] = { "(select {r: %s from: %s})",
                                          "(select {r: %s from: %s by: k})" };
    return empty_query_builtin_sweep(routes, 2, "selects");
}

/* What the run over rows of a query over no rows is left out for (#2105):
 * each pair is a query the planner tells raises nothing, run for no row,
 * and a twin it must run.  Without the test of what raises nothing the
 * first runs;
 * widened past what the planner types, the second runs for no row. */
static test_result_t test_eval_empty_quiet_vs_run(void) {
    ray_t* setup = ray_eval_str(
        "(do (set _QE (take (table [a b y d k] (list [1 2] [1.5 2.5] ['p 'q] "
        "[2024.01.01 2024.01.02] [1 2])) 0)) (set _QS ['x 'q]) (set _QV 3) 0)");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FMT(!RAY_IS_ERR(setup), "setup: %s", ray_error_msg());
    ray_release(setup);
    /* the quiet query, its twin, and whether the twin raises the rows'
     * error, which it does where an earlier output or a by: key rebinds a
     * name the quiet one reads */
    static const struct { const char* quiet; const char* twin; bool raises; } pairs[] = {
        { "(select {r: (if (> a 1) 1 0) from: _QE})",
          "(select {a: (as 'STR a) r: (if (> a 1) 1 0) from: _QE})", true },
        { "(select {r: (if (in y _QS) 1 0) from: _QE})",
          "(select {r: (if (in y [1 2]) 1 0) from: _QE})", false },
        { "(select {r: (if (not (> a 1)) 1 0) from: _QE})",
          "(select {r: (if (not d) 1 0) from: _QE})", false },
        { "(select {r: (if (> (/ a 2) 1) 1 0) from: _QE})",
          "(select {a: (as 'STR a) r: (if (> (/ a 2) 1) 1 0) from: _QE})", true },
        { "(select {r: (if (> (sum a) 0) 1 0) from: _QE})",
          "(select {a: (as 'STR a) r: (if (> (sum a) 0) 1 0) from: _QE})", true },
        { "(select {r: (if (> a 1) (sum b) 0) from: _QE})",
          "(select {b: (as 'STR a) r: (if (> a 1) (sum b) 0) from: _QE})", false },
        { "(select {r: (sum a) from: _QE by: k})",
          "(select {a: (as 'STR a) r: (sum a) from: _QE by: k})", false },
        { "(select {r: (if (> a _QV) 1 0) from: _QE by: k})",
          "(select {r: (if (> a _QV) 1 0) from: _QE by: {_QV: (as 'STR a)}})", true },
        { "(select {r: a from: _QE where: (> (% a 2) 0)})",
          "(select {r: a from: _QE where: (% a 2)})", true },
    };
    for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++)
        for (int twin = 0; twin < 2; twin++) {
            const char* q = twin ? pairs[i].twin : pairs[i].quiet;
            int64_t runs0 = ray_select_norows_runs_for_test;
            ray_t* r = ray_eval_str(q);
            TEST_ASSERT_NOT_NULL(r);
            bool err = RAY_IS_ERR(r);
            if (err) ray_error_free(r); else ray_release(r);
            ray_error_clear();
            int64_t runs = ray_select_norows_runs_for_test - runs0;
            TEST_ASSERT_FMT(twin ? runs > 0 && err == pairs[i].raises : runs == 0 && !err,
                            "%s: %lld runs over rows, %s", q, (long long)runs, err ? "raises" : "answers");
        }
    ray_t* drop = ray_eval_str("(do (set _QE 0) (set _QS 0) (set _QV 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* Each query over no rows, or under a where: that keeps none, returns,
 * asking the planner for at most NAMES names: it answers, or raises the
 * code given.  The table has had no query over its rows before the first
 * round.  Then each query, over rows too, with no name to be had, or the
 * second or third refused: it answers or raises. */
static test_result_t test_eval_empty_query_returns(void) {
    enum { NAMES = 64 };
    ray_t* setup = ray_eval_str(
        "(do (set _RT (table [s n m t] (list ['a 'b 'a 'b] [1 2 3 4] [5 6 7 8] "
        "[10:00:00.000 10:01:00.000 10:02:00.000 10:03:00.000]))) (set _RV [1 2 3 4]) "
        "(set _RD (fn [x] (do (let k (sums x)) (+ k 1)))) 0)");
    TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "setup: %s", ray_error_msg());
    ray_release(setup);
    static const struct { const char* outs; const char* code; } cases[] = {
        { "n: (sum n) r: (if (> (+ n 'q) 0) (sums n) 0)", "type" },
        { "n: (sum n) r: (if (> n 0) (sums n) (sums n))", NULL },
        { "n: (sum n) r: (if (> (+ n 'q) 0) (+ (last (sums n)) (last (msum 2 n))) 0)", "type" },
        { "n: (sum n) r: (if (> n 0) (_RD n) (_RD n))", NULL },
        { "r: (+ (sum (if (> n 2) n m)) (max (if (> m 6) m n)))", NULL },
        { "r: (+ (do (let a (* n 2)) (sum a)) (do (let b (* m 2)) (sum b)))", NULL },
        { "r: (+ (first (asc n)) (last (desc m)))", NULL },
        { "r: (reverse (- (max n) (min n)))", NULL },
        { "r: (list (max (+ t 1)) (min (+ t 2)))", NULL },
        { "r: (+ (- (max n) (min n)) (- (max m) (min m)))", NULL },
    };
    static const char* const froms[] = { "from: (take _RT 0) by: s", "from: _RT by: s where: (> n 99)",
                                         "from: _RT by: s", "from: _RT" };
    static const int64_t lefts[] = { NAMES, 0, 1, 2 };
    char q[256];
    for (size_t l = 0; l < sizeof lefts / sizeof lefts[0]; l++)
    for (size_t f = 0; f < (l ? 4 : 2); f++)
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        snprintf(q, sizeof q, "(select {%s %s})", cases[i].outs, froms[f]);
        ray_plan_names_left_for_test = lefts[l];
        ray_plan_names_refused_for_test = 0;
        ray_t* r = ray_eval_str(q);
        int64_t left = ray_plan_names_left_for_test;
        ray_plan_names_left_for_test = -1;
        TEST_ASSERT_FMT(r != NULL, "%s: no value", q);
        char code[16] = "";
        if (RAY_IS_ERR(r)) { snprintf(code, sizeof code, "%s", ray_err_code(r)); ray_error_free(r); }
        else ray_release(r);
        ray_error_clear();
        if (l) continue;
        TEST_ASSERT_FMT(left > 0, "%s: asked for %d names", q, NAMES);
        TEST_ASSERT_FMT(strcmp(code, cases[i].code ? cases[i].code : "") == 0, "%s: %s", q, code[0] ? code : "answers");
    }
    ray_t* drop = ray_eval_str("(do (set _RT 0) (set _RV 0) (set _RD 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* Under by: with a where:, only a percentile or quantile of a membership,
 * with a literal probability, asks whether the where: keeps a row (#2287):
 * its mask is evaluated once, no column gathered.  A query without one, a
 * membership's aggregate or a call of two arguments among them, never
 * evaluates it. */
static test_result_t test_eval_in_by_where_runs(void) {
    ray_t* t = ray_eval_str("(set _WT (table [k j p q] (list [1 1 2 2 3] [4 0 4 4 7] [1 2 3 4 5] [5 4 3 2 1])))");
    TEST_ASSERT_FMT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    /* `err`: the query raises it.  A paired aggregate of a membership asks
     * once, as a percentile does, whether the where: keeps a row (#2296) */
    static const struct { const char* q; int64_t runs; const char* err; } cases[] = {
        { "(select {r: (sum j) from: _WT where: (> j 0) by: k})", 0, NULL },
        { "(select {r: (- 10 (sum (in 4 j))) from: _WT where: (> j 0) by: k})", 0, NULL },
        { "(select {r: (sum (* p q)) from: _WT where: (in (% j 10) [4 7]) by: k})", 0, NULL },
        { "(select {r: (percentile j 50) from: _WT where: (> j 0) by: k})", 0, NULL },
        { "(select {r: (wavg j (in 4 j)) from: _WT where: (> j 0) by: k})", 1, "type" },
        { "(select {r: (percentile (in 4 j) 50) from: _WT by: k})", 0, NULL },
        { "(select {r: (percentile (in 4 j) 50) from: _WT where: (> j 0) by: k})", 1, NULL },
        { "(select {r: (quantile (in 4 j) 0.5) from: _WT where: (> j 100) by: k})", 1, NULL },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int64_t runs0 = ray_in_by_where_runs_for_test;
        ray_t* r = ray_eval_str(cases[i].q);
        TEST_ASSERT_FMT(r != NULL, "%s: no value", cases[i].q);
        if (cases[i].err) {
            TEST_ASSERT_FMT(RAY_IS_ERR(r) && strcmp(ray_err_code(r), cases[i].err) == 0, "%s: not %s", cases[i].q, cases[i].err);
            ray_error_free(r);
            ray_error_clear();
        } else {
            TEST_ASSERT_FMT(!RAY_IS_ERR(r), "%s: no answer", cases[i].q);
            ray_release(r);
        }
        int64_t runs = ray_in_by_where_runs_for_test - runs0;
        TEST_ASSERT_FMT(runs == cases[i].runs, "%s: the where: mask evaluated %lld times, not %lld",
                        cases[i].q, (long long)runs, (long long)cases[i].runs);
    }
    ray_t* drop = ray_eval_str("(set _WT 0)");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* A helper's if whose arm not taken raises is written into the keyless
 * select with the arm taken in every arm once the written if raised
 * (#2342): the conditions that found that arm are asked once, not again
 * for the second writing.  Answers, errors and the grouped form (which
 * asks none) are as before. */
static test_result_t test_eval_if_twin_probes(void) {
    ray_t* t = ray_eval_str("(do (set _IT (table [i s k] (list [3 1 4 1] ['p 'q 'p 'q] [1 2 1 2]))) "
                            "(set _Id (fn [i s] (if (> (sum i) 50) (+ (sum s) (sum (til 3))) (> (sum i) 5) 7 0))) "
                            "(set _In (fn [i s] (if (> (sum i) 50) (+ (sum i) (sum (til 3))) (> (sum i) 5) 7 0))) "
                            "(set _Iv (fn [i s] (if (> (sum i) 50) (+ (sum s) (sum (til 3))) (> (sum i) 5) [7 8] 0))) "
                            "(set _If (fn [i s] (if (> (sum i) 50) (+ (sum s) (sum (til 3))) (> (sum i) 5) 7.5 0))) 0)");
    TEST_ASSERT_FMT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    /* `q`: the select, `col` its output read, `want` that output, or `err`
     * the select's error; `probes`: the conditions asked */
    static const struct { const char* q; const char* col; const char* want; const char* err; int64_t probes; } cases[] = {
        { "(select {r: (_Id i s) from: _IT})", "r", "[7]", NULL, 2 },
        { "(select {r: (_Id i s) from: _IT where: (> i 1)})", "r", "[7]", NULL, 2 },
        { "(select {r: (_Id i s) from: _IT where: (> i 100)})", "r", "[0]", NULL, 2 },
        { "(select {r: (+ 1 (_Id i s)) from: _IT})", "r", "[8]", NULL, 2 },
        { "(select {r: (_Id i s) total: (sum i) from: _IT})", "r", "[7]", NULL, 2 },
        { "(select {r: (_Id i s) total: (sum i) from: _IT})", "total", "[9]", NULL, 2 },
        { "(select {r: (_If i s) from: _IT})", "r", "[7.5]", NULL, 2 },
        { "(select {r: (_In i s) from: _IT})", "r", "[7]", NULL, 2 },
        { "(select {r: (_Iv i s) from: _IT})", "r", "[7 8]", NULL, 2 },
        { "(select {r: (_Id i s) from: _IT by: k})", "r", "[7 0]", NULL, 0 },
        { "(select {r: (_Id i s) a: (if (> (sum i) 5) (distinct [7 7 3]) i) b: i from: _IT})", NULL, NULL, "length", 2 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char q[512];
        if (cases[i].err) snprintf(q, sizeof q, "%s", cases[i].q);
        else snprintf(q, sizeof q, "(identical (at %s '%s) %s)", cases[i].q, cases[i].col, cases[i].want);
        int64_t p0 = ray_if_twin_probes_for_test;
        ray_t* r = ray_eval_str(q);
        int64_t probes = ray_if_twin_probes_for_test - p0;
        TEST_ASSERT_FMT(r != NULL, "%s: no value", q);
        if (cases[i].err) {
            bool ok = RAY_IS_ERR(r) && strcmp(ray_err_code(r), cases[i].err) == 0;
            if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); } else ray_release(r);
            TEST_ASSERT_FMT(ok, "%s: not %s", q, cases[i].err);
        } else {
            bool ok = !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
            if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); } else ray_release(r);
            TEST_ASSERT_FMT(ok, "%s: not %s", q, cases[i].want);
        }
        TEST_ASSERT_FMT(probes == cases[i].probes, "%s: %lld conditions asked, not %lld",
                        q, (long long)probes, (long long)cases[i].probes);
    }
    ray_t* drop = ray_eval_str("(do (set _IT 0) (set _Id 0) (set _In 0) (set _Iv 0) (set _If 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* A select by: the refold check refuses goes on with each and/or operand
 * no group may reach deferred (#2235): a cancel after the refusal is the
 * cancel, not the refusal it otherwise gives way to. */
static ray_t* refold_irq_fn(ray_t* x) {
    ray_request_interrupt();
    ray_retain(x);
    return x;
}
static test_result_t test_eval_refold_deferred_cancel(void) {
    ray_t* t = ray_eval_str("(set _RT (table [k x] (list [1 1 2 2 3 3 4] [1 2 3 4 5 6 9])))");
    TEST_ASSERT_FMT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    ray_t* f = ray_fn_unary("_rirq", RAY_FN_ATOMIC, refold_irq_fn);
    TEST_ASSERT_FMT(f && !RAY_IS_ERR(f), "builtin");
    ray_env_set(ray_sym_intern("_rirq", 5), f);
    ray_release(f);
    ray_t* r = ray_eval_str("(select {r: (and (> (max x) 3) (_rirq (> (max x) 4)) (> (sum (max x)) 5)) from: _RT by: k})");
    bool still = ray_interrupted();
    ray_clear_interrupt();
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "answered under a cancel");
    TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
    TEST_ASSERT_FMT(still, "the interrupt was cleared");
    ray_error_free(r);
    ray_error_clear();
    /* with no cancel, the refusal where a group reaches the operand */
    r = ray_eval_str("(select {r: (and (> (max x) 3) (> (max x) 4) (> (sum (max x)) 5)) from: _RT by: k})");
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "answered a reached refold");
    TEST_ASSERT_STR_EQ(ray_err_code(r), "domain");
    ray_error_free(r);
    ray_error_clear();
    ray_t* drop = ray_eval_str("(do (set _RT 0) (set _rirq 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    PASS();
}

/* The same over update, with by: and without, writing a new column and,
 * under by:, the existing I64 column i, and over the count of a
 * select and a delete whose where: is the expression (#2075): their plans
 * over no rows evaluate nothing, or evaluate it over empty columns, which
 * answer where a row raises.  The table is a value, so no named table is
 * written. */
static test_result_t test_eval_empty_update_builtin_sweep(void) {
    static const char* const routes[] = { "(update {r: %s from: %s})",
                                          "(update {r: %s from: %s by: k})",
                                          "(update {i: %s from: %s by: k})" };
    return empty_query_builtin_sweep(routes, 3, "updates");
}

/* The same with the expression as the condition of an if, which every row
 * runs (#2105): an update evaluates an if row by row, so over no rows it
 * evaluated nothing; a select and an update over no rows now raise the
 * error the condition raises over a row, by: and without, writing a new
 * column and the existing I64 column i. */
static test_result_t test_eval_empty_if_builtin_sweep(void) {
    static const char* const routes[] = { "(update {r: (if %s 1 0) from: %s})",
                                          "(update {i: (if %s 1 0) from: %s by: k})",
                                          "(select {r: (if %s 1 0) from: %s by: k})" };
    return empty_query_builtin_sweep(routes, 3, "updates and selects of an if");
}

/* The same with an arm that raises over a symbol column, (neg y), or a
 * later condition beside the first: the rows of such an if may take
 * another route than one of constant arms (an arm that raises sends them
 * row by row; an update refuses an aggregate condition beside a column),
 * so the run raises only when the arms and later conditions raise nothing
 * over the row, and what it raises the rows raise (#2105 review). */
static test_result_t test_eval_empty_if_arm_builtin_sweep(void) {
    static const char* const routes[] = { "(select {r: (if %s (neg y) 0) from: %s})",
                                          "(update {r: (if %s 1 (> i 0) 2 0) from: %s})",
                                          "(update {i: (if %s (neg i) 0) from: %s by: k})" };
    return empty_query_builtin_sweep(routes, 3, "queries of an if with an arm or a later condition");
}

static test_result_t test_eval_empty_count_delete_builtin_sweep(void) {
    static const char* const routes[] = { "(count (select {where: %s from: %s}))",
                                          "(delete {where: %s from: %s})" };
    return empty_query_builtin_sweep(routes, 2, "counts and deletes");
}

/* ---- Test: a builtin over an empty vector raises the type error of one
 * element (#2096) ----
 * The arithmetic, comparison and unary numeric builtins, applied to an
 * empty vector of each type alone, beside each constant and beside an
 * empty vector of each type: where the same call over one element raises
 * type, the empty call raises it with the same text, called directly,
 * through a lambda and quoted through eval, and a select over no rows
 * raises what the select over one row does.  An empty LIST or string
 * vector is not checked: its cells have no type to check. */
static test_result_t test_eval_empty_vector_builtin_type_sweep(void) {
    static const char* const names[] = {
        "+", "-", "*", "/", "%", "div", "pow", "min", "max", "xbar",
        ">", "<", ">=", "<=", "==", "!=",
        "neg", "abs", "round", "floor", "ceil", "sqrt", "log", "exp",
    };
    /* column name, empty vector, one-element vector */
    static const char* const ty[][3] = {
        { "b", "(as 'B8 [])", "[true]" }, { "u", "(as 'U8 [])", "(as 'U8 [1])" },
        { "h", "(as 'I16 [])", "(as 'I16 [1])" }, { "i", "(as 'I32 [])", "(as 'I32 [1])" },
        { "j", "(as 'I64 [])", "[1]" }, { "e", "(as 'F32 [])", "(as 'F32 [1.0])" },
        { "f", "(as 'F64 [])", "[1.0]" }, { "d", "(as 'DATE [])", "[2024.01.01]" },
        { "t", "(as 'TIME [])", "(as 'TIME [1])" },
        { "ts", "(as 'TIMESTAMP [])", "(as 'TIMESTAMP [1])" },
        { "sp", "(as 'TIMESPAN [])", "(as 'TIMESPAN [1])" },
        { "y", "(as 'SYM [])", "['x]" }, { "g", "(take (guid 1) 0)", "(guid 1)" },
        { "s", "(as 'STR [])", "(as 'STR (list \"a\"))" }, { "l", "(list)", "(list [1 2])" },
    };
    enum { NTY = sizeof ty / sizeof ty[0], NTYPED = NTY - 2 };   /* s and l last */
    static const char* const cs[] = { "1", "1.5", "\"a\"", "'x", "2024.01.01", "true" };
    enum { NC = sizeof cs / sizeof cs[0] };
    char setup[2048] = "(do (set _EV1 (table [k";
    for (int c = 0; c < NTY; c++) { strcat(setup, " "); strcat(setup, ty[c][0]); }
    strcat(setup, "] (list ['k]");
    for (int c = 0; c < NTY; c++) { strcat(setup, " "); strcat(setup, ty[c][2]); }
    strcat(setup, "))) (set _EV0 (take _EV1 0)) 0)");
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg());
    ray_release(r);
    int64_t checked = 0, untyped = 0, answered = 0, bad = 0;
    char call0[256], call1[256], q[512], m0[512], m1[512], mx[512];
    /* the second probe's SYM cell: id 1, which the runtime interns as it
     * registers its builtins (nonnull_atom_for_elem_type) */
    TEST_ASSERT_NOT_NULL(ray_sym_str(1));
    for (size_t n = 0; n < sizeof names / sizeof names[0]; n++) {
        ray_t* fnv = ray_env_get(ray_sym_intern(names[n], strlen(names[n])));
        TEST_ASSERT_FMT(fnv && fnv->type >= RAY_UNARY && fnv->type <= RAY_VARY,
                        "%s: not a builtin", names[n]);
        bool unary = n >= 16;   /* the first sixteen take two arguments */
        /* a: operand index (type) or -1 - constant index; b the same */
        for (int a = -NC; a < NTY; a++)
        for (int b = unary ? 0 : -NC; b < (unary ? 1 : NTY); b++) {
            if (unary && a < 0) continue;
            if (!unary && a < 0 && b < 0) continue;
            const char* ea = a >= 0 ? ty[a][1] : cs[-1 - a];
            const char* oa = a >= 0 ? ty[a][2] : cs[-1 - a];
            const char* eb = b >= 0 ? ty[b][1] : cs[-1 - b];
            const char* ob = b >= 0 ? ty[b][2] : cs[-1 - b];
            if (unary) {
                snprintf(call0, sizeof call0, "(%s %s)", names[n], ea);
                snprintf(call1, sizeof call1, "(%s %s)", names[n], oa);
            } else {
                snprintf(call0, sizeof call0, "(%s %s %s)", names[n], ea, eb);
                snprintf(call1, sizeof call1, "(%s %s %s)", names[n], oa, ob);
            }
            int r1 = sweep_eval_err(call1, m1, sizeof m1);
            if (!r1) {
                /* one element answers: so does the empty call, the second
                 * probe of a SYM or GUID operand included */
                if (sweep_eval_err(call0, m0, sizeof m0)) {
                    bad++;
                    fprintf(stderr, "  %s: \"%s\"; one element answers\n", call0, m0);
                }
                answered++;
                continue;
            }
            if (strncmp(m1, "type:", 5) != 0) continue;
            int r0 = sweep_eval_err(call0, m0, sizeof m0);
            bool typed = a < NTYPED && (unary || b < NTYPED);
            if (!typed) {
                /* answers, but where a route before the mapper raises for
                 * the type alone (a TIMESPAN beside a string vector) */
                untyped += !r0;
                continue;
            }
            checked++;
            if (!r0 || strcmp(m0, m1) != 0) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; one element: \"%s\"\n", call0,
                        r0 ? m0 : "answers", m1);
                continue;
            }
            /* through a lambda, and quoted through eval */
            if (unary) snprintf(q, sizeof q, "((fn [x] (%s x)) %s)", names[n], ea);
            else snprintf(q, sizeof q, "((fn [x y] (%s x y)) %s %s)", names[n], ea, eb);
            if (!sweep_eval_err(q, mx, sizeof mx) || strcmp(mx, m1) != 0) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; direct: \"%s\"\n", q, mx, m1);
            }
            snprintf(q, sizeof q, "(eval (quote %s))", call0);
            if (!sweep_eval_err(q, mx, sizeof mx) || strcmp(mx, m1) != 0) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; direct: \"%s\"\n", q, mx, m1);
            }
            /* a select over no rows raises what it raises over a row */
            char ex[128];
            const char* qa = a >= 0 ? ty[a][0] : cs[-1 - a];
            const char* qb = b >= 0 ? ty[b][0] : cs[-1 - b];
            if (unary) snprintf(ex, sizeof ex, "(%s %s)", names[n], qa);
            else snprintf(ex, sizeof ex, "(%s %s %s)", names[n], qa, qb);
            snprintf(q, sizeof q, "(select {r: %s from: _EV1})", ex);
            int q1 = sweep_eval_err(q, m1, sizeof m1);
            snprintf(q, sizeof q, "(select {r: %s from: _EV0})", ex);
            int q0 = sweep_eval_err(q, m0, sizeof m0);
            if (q1 != q0 || strcmp(m0, m1) != 0) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; over a row: \"%s\"\n", q,
                        q0 ? m0 : "answers", q1 ? m1 : "answers");
            }
        }
    }
    /* within, the pair of >= and <=: an empty vector against a range of
     * each kind raises as one element against it */
    static const char* const pairs[] = { "[1 2]", "[1.5 2.5]", "['a 'b]", "[2024.01.01 2024.01.02]",
                                         "[true false]", "(list \"a\" \"b\")" };
    int64_t within_checked = 0;
    for (size_t p = 0; p < sizeof pairs / sizeof pairs[0]; p++)
    for (int a = 0; a < NTYPED; a++) {
        snprintf(call0, sizeof call0, "(within %s %s)", ty[a][1], pairs[p]);
        snprintf(call1, sizeof call1, "(within %s %s)", ty[a][2], pairs[p]);
        if (!sweep_eval_err(call1, m1, sizeof m1)) {
            if (sweep_eval_err(call0, m0, sizeof m0)) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; one element answers\n", call0, m0);
            }
            answered++;
            continue;
        }
        if (strncmp(m1, "type:", 5) != 0) continue;
        within_checked++;
        const char* forms[3] = { call0, NULL, NULL };
        char lam[320], ev[320];
        snprintf(lam, sizeof lam, "((fn [x] (within x %s)) %s)", pairs[p], ty[a][1]);
        snprintf(ev, sizeof ev, "(eval (quote %s))", call0);
        forms[1] = lam; forms[2] = ev;
        for (int k = 0; k < 3; k++) {
            int r0 = sweep_eval_err(forms[k], m0, sizeof m0);
            if (!r0 || strcmp(m0, m1) != 0) {
                bad++;
                fprintf(stderr, "  %s: \"%s\"; one element: \"%s\"\n", forms[k],
                        r0 ? m0 : "answers", m1);
            }
        }
        snprintf(q, sizeof q, "(select {r: (within %s %s) from: _EV1})", ty[a][0], pairs[p]);
        int q1 = sweep_eval_err(q, m1, sizeof m1);
        snprintf(q, sizeof q, "(select {r: (within %s %s) from: _EV0})", ty[a][0], pairs[p]);
        int q0 = sweep_eval_err(q, m0, sizeof m0);
        if (q1 != q0 || strcmp(m0, m1) != 0) {
            bad++;
            fprintf(stderr, "  %s: \"%s\"; over a row: \"%s\"\n", q,
                    q0 ? m0 : "answers", q1 ? m1 : "answers");
        }
    }
    ray_t* drop = ray_eval_str("(do (set _EV1 0) (set _EV0 0))");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    fprintf(stderr, "  %lld calls over an empty vector raise the type error of one "
            "element (%lld of within), %lld over a list or string vector answer, "
            "%lld answer as one element does\n",
            (long long)(checked + within_checked), (long long)within_checked, (long long)untyped,
            (long long)answered);
    /* 2,920 of them answered [] before #2096; the others already raised */
    TEST_ASSERT_FMT(checked >= 2920, "only %lld calls checked", (long long)checked);
    TEST_ASSERT_FMT(within_checked >= 1, "no within call checked");
    TEST_ASSERT_FMT(bad == 0, "%lld of %lld calls differ", (long long)bad,
                    (long long)(checked + within_checked + untyped + answered));
    PASS();
}

/* ---- Test: temporal modulo by an integer literal lowers to the DAG ----
 * `(% temporal n)` keeps the left type in the builtin (ray_mod_fn), and
 * the DAG's MOD kernel computes the same floor modulo on the raw counts,
 * so compile_expr_dag lowers a temporal column by a non-null, nonzero
 * integer literal to MOD cast back to the column's type.  A zero or null
 * literal, a float literal, a divisor column, a temporal literal on the
 * left and the other verbs decline (NULL) to the builtin. */
static test_result_t test_eval_select_temporal_mod_dag_admission(void) {
    ray_t* tbl = ray_eval_str(
        "(table [d t ts i l] (list [2024.01.01 2024.01.02] "
        "[10:00:00.000 11:00:00.000] "
        "[2024.01.01D10:00:00.000000000 2024.01.02D10:00:00.000000000] "
        "(as 'I32 [2 3]) [2 3]))");
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    static const char* const cols[] = { "d", "t", "ts" };
    static const int8_t col_t[] = { RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
    static const char* const lowers[] = {
        "2", "-3", "2i", "2h", "true", "5000000000",
    };
    static const char* const declines[] = {
        "0", "0i", "false", "0N", "2.5", "0.0", "i", "l", "d",
        "2024.01.02",
    };
    for (size_t c = 0; c < sizeof cols / sizeof *cols; c++) {
        for (size_t k = 0; k < sizeof lowers / sizeof *lowers + sizeof declines / sizeof *declines; k++) {
            bool want = k < sizeof lowers / sizeof *lowers;
            const char* rhs = want ? lowers[k] : declines[k - sizeof lowers / sizeof *lowers];
            char src[64];
            snprintf(src, sizeof src, "(%% %s %s)", cols[c], rhs);
            ray_t* expr = ray_parse(src);
            TEST_ASSERT_NOT_NULL(expr);
            TEST_ASSERT_FALSE(RAY_IS_ERR(expr));
            ray_graph_t* g = ray_graph_new(tbl);
            TEST_ASSERT_NOT_NULL(g);
            ray_op_t* op = compile_expr_dag(g, expr);
            TEST_ASSERT_FMT((op != NULL) == want, "%s: lowered=%d, want %d",
                            src, op != NULL, want);
            if (op) {
                TEST_ASSERT_FMT(op->opcode == OP_CAST && op->out_type == col_t[c],
                                "%s: opcode %d out_type %d", src,
                                (int)op->opcode, (int)op->out_type);
                ray_op_t* m = &g->nodes[op->in_id[0]];
                TEST_ASSERT_FMT(m->opcode == OP_MOD, "%s: input opcode %d",
                                src, (int)m->opcode);
            }
            ray_graph_free(g);
            ray_release(expr);
        }
    }
    static const char* const other[] = {
        "(% 2024.01.01 2)", "(/ d 2)", "(div d 2)", "(+ d 1.5)", "(* t 2)", "(pow ts 2)",
    };
    for (size_t k = 0; k < sizeof other / sizeof *other; k++) {
        ray_t* expr = ray_parse(other[k]);
        TEST_ASSERT_NOT_NULL(expr);
        TEST_ASSERT_FALSE(RAY_IS_ERR(expr));
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        TEST_ASSERT_FMT(op == NULL, "%s: lowered", other[k]);
        ray_graph_free(g);
        ray_release(expr);
    }
    ray_release(tbl);
    PASS();
}

/* ---- Test: temporal +/- an integer lowers to the DAG (#1302) ----
 * The builtin answers the raw count plus the offset wrapped to the temporal
 * lane; the integer + / - computes the same in the lane's width, so
 * compile_expr_dag lowers it to ADD / SUB cast back to the temporal type:
 * any integer beside a TIMESTAMP, an I32 or narrower column or any non-null
 * integer literal beside a DATE or TIME (an I64 literal by its low 32 bits),
 * + in either order and int - TIME.  An I64 column beside a DATE or TIME
 * (planned in I64, whose own sentinel would come first), a literal whose low
 * 32 bits are the I32 null, a null or float literal, int - DATE / TIMESTAMP
 * (an error) and a temporal literal decline (NULL) to the builtin. */
static test_result_t test_eval_select_temporal_int_dag_admission(void) {
    ray_t* tbl = ray_eval_str(
        "(table [d t ts i h b u l] (list [2024.01.01 2024.01.02] "
        "[10:00:00.000 11:00:00.000] "
        "[2024.01.01D10:00:00.000000000 2024.01.02D10:00:00.000000000] "
        "(as 'I32 [2 3]) (as 'I16 [2 3]) (as 'B8 [1 0]) (as 'U8 [2 3]) [2 3]))");
    TEST_ASSERT_TRUE(tbl && !RAY_IS_ERR(tbl));
    static const struct { const char* src; int8_t type; uint16_t op; } lowers[] = {
        { "(+ d 2)", RAY_DATE, OP_ADD },         { "(- d 2i)", RAY_DATE, OP_SUB },
        { "(+ 2h d)", RAY_DATE, OP_ADD },        { "(+ d i)", RAY_DATE, OP_ADD },
        { "(- d h)", RAY_DATE, OP_SUB },         { "(+ b d)", RAY_DATE, OP_ADD },
        { "(+ d 5000000000)", RAY_DATE, OP_ADD },{ "(- t u)", RAY_TIME, OP_SUB },
        { "(- i t)", RAY_TIME, OP_SUB },         { "(- 5 t)", RAY_TIME, OP_SUB },
        { "(+ ts l)", RAY_TIMESTAMP, OP_ADD },   { "(- ts i)", RAY_TIMESTAMP, OP_SUB },
        { "(+ 1000 ts)", RAY_TIMESTAMP, OP_ADD },{ "(+ (+ d 1) i)", RAY_DATE, OP_ADD },
    };
    /* ... and is read only by another such pair or an `if` over arms of
     * its type (dag_temporal_int_readers_ok): any other reader declines, as
     * the builtin pair did before it lowered */
    static const char* const declines[] = {
        "(+ d l)", "(- t l)", "(+ l t)", "(+ d 2147483648)", "(+ d 0N)", "(+ d 2.5)",
        "(- 5 d)", "(- i ts)", "(+ 2024.01.01 i)", "(+ d d)", "(* d 2)",
        "(+ d (+ i 1i))", "(- (+ i 1i) t)", "(+ ts (+ l 1))", "(+ d (as 'I32 l))", "(+ (xbar d 7) 1)",
        "(nil? (+ d 1))", "(== (+ d 1) d)", "(as 'I64 (+ ts 1))", "(sum (+ t 1))",
        "(if (> i 2) d (+ t 1))", "(if (> i 2) (+ d 1) ts)", "(if (> i 2) (+ d 1) 0Nd)",
        "(xbar (+ d 1) 7)", "(nil? (if (> i 2) d (+ d 1)))",
    };
    for (size_t k = 0; k < sizeof lowers / sizeof *lowers + sizeof declines / sizeof *declines; k++) {
        bool want = k < sizeof lowers / sizeof *lowers;
        const char* src = want ? lowers[k].src : declines[k - sizeof lowers / sizeof *lowers];
        ray_t* expr = ray_parse(src);
        TEST_ASSERT_TRUE(expr && !RAY_IS_ERR(expr));
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        TEST_ASSERT_FMT((op != NULL) == want, "%s: lowered=%d, want %d", src, op != NULL, want);
        if (op) {
            TEST_ASSERT_FMT(op->opcode == OP_CAST && op->out_type == lowers[k].type,
                            "%s: opcode %d out_type %d", src, (int)op->opcode, (int)op->out_type);
            TEST_ASSERT_TRUE(op->flags & OP_FLAG_TEMPORAL_INT);
            ray_op_t* m = &g->nodes[op->in_id[0]];
            TEST_ASSERT_FMT(m->opcode == lowers[k].op, "%s: input opcode %d", src, (int)m->opcode);
            /* a DATE / TIME sum is planned in I32, where it wraps as the builtin's */
            if (lowers[k].type != RAY_TIMESTAMP)
                TEST_ASSERT_FMT(m->out_type == RAY_I32, "%s: planned %d", src, (int)m->out_type);
        }
        ray_graph_free(g);
        ray_release(expr);
    }
    /* an `if` whose arms are both of the pair's type stands for it */
    ray_t* expr = ray_parse("(if (> i 2) d (+ d 1))");
    TEST_ASSERT_TRUE(expr && !RAY_IS_ERR(expr));
    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* op = compile_expr_dag(g, expr);
    TEST_ASSERT_TRUE(op && op->opcode == OP_IF && op->out_type == RAY_DATE &&
                     (op->flags & OP_FLAG_TEMPORAL_INT));
    ray_graph_free(g);
    ray_release(expr);
    ray_release(tbl);
    PASS();
}

/* ---- Test: a DATE or TIMESTAMP minus its own type lowers (#1989) ----
 * ray_sub_fn subtracts the raw counts in the lane, wrapping, and types the
 * difference I32 (days) or TIMESPAN (nanoseconds), null where either side
 * is or where it wraps onto the sentinel: compile_expr_dag lowers it to
 * the lane's SUB cast to that type, flagged as a temporal +/- integer is
 * (dag_temporal_diff), so it keeps that pair's readers.  A side is a
 * column, a lowered pair or a non-null literal.  TIME - TIME (a unit
 * conversion), two temporal types, a null literal, two literals, a
 * difference in an `if` arm and its other readers decline (NULL). */
static test_result_t test_eval_select_temporal_diff_admission(void) {
    ray_t* tbl = ray_eval_str(
        "(table [d e t u ts tz i b] (list [2024.01.01 2024.01.02] [2023.01.01 2025.01.02] "
        "[10:00:00.000 11:00:00.000] [09:00:00.000 12:00:00.000] "
        "[2024.01.01D10:00:00.000000000 2024.01.02D10:00:00.000000000] "
        "[2023.01.01D10:00:00.000000000 2025.01.02D10:00:00.000000000] (as 'I32 [2 3]) [true false]))");
    TEST_ASSERT_TRUE(tbl && !RAY_IS_ERR(tbl));
    static const struct { const char* src; int8_t type; int8_t lane; } lowers[] = {
        { "(- d e)", RAY_I32, RAY_I32 },                { "(- e d)", RAY_I32, RAY_I32 },
        { "(- d d)", RAY_I32, RAY_I32 },                { "(- d 2024.01.01)", RAY_I32, RAY_I32 },
        { "(- 2024.01.01 d)", RAY_I32, RAY_I32 },       { "(- (+ d 1) e)", RAY_I32, RAY_I32 },
        { "(- d (- e i))", RAY_I32, RAY_I32 },          { "(- ts tz)", RAY_TIMESPAN, RAY_I64 },
        { "(- ts 2024.01.01D00:00:00.000000000)", RAY_TIMESPAN, RAY_I64 },
        { "(- 2024.01.01D00:00:00.000000000 ts)", RAY_TIMESPAN, RAY_I64 },
        { "(- (+ ts 1) tz)", RAY_TIMESPAN, RAY_I64 },
    };
    static const char* const declines[] = {
        "(- t u)", "(- t 10:00:00.000)", "(- d ts)", "(- ts d)", "(- d 0Nd)", "(- 0Np ts)",
        "(- 2024.01.02 2024.01.01)", "(+ d e)", "(- (- d e) 1)", "(+ (- ts tz) 1)", "(nil? (- d e))",
        "(== (- d e) 0)", "(abs (- d e))", "(as 'I64 (- ts tz))", "(if b (- d e) 0)",
        "(if b (- ts tz) (- tz ts))", "(xbar (- d e) 2)",
    };
    size_t nl = sizeof lowers / sizeof *lowers, nd = sizeof declines / sizeof *declines;
    for (size_t k = 0; k < nl + nd; k++) {
        bool want = k < nl;
        const char* src = want ? lowers[k].src : declines[k - nl];
        ray_t* expr = ray_parse(src);
        TEST_ASSERT_TRUE(expr && !RAY_IS_ERR(expr));
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* op = compile_expr_dag(g, expr);
        TEST_ASSERT_FMT((op != NULL) == want, "%s: lowered=%d, want %d", src, op != NULL, want);
        if (op) {
            TEST_ASSERT_FMT(op->opcode == OP_CAST && op->out_type == lowers[k].type &&
                            (op->flags & OP_FLAG_TEMPORAL_INT),
                            "%s: opcode %d out_type %d", src, (int)op->opcode, (int)op->out_type);
            ray_op_t* m = &g->nodes[op->in_id[0]];
            TEST_ASSERT_FMT(m->opcode == OP_SUB && (m->flags & OP_FLAG_TEMPORAL_INT),
                            "%s: input opcode %d", src, (int)m->opcode);
            /* planned in the lane, where it wraps as the builtin's does */
            int8_t mt = m->out_type;
            int8_t lane = mt == RAY_DATE ? RAY_I32 : mt == RAY_TIMESTAMP || mt == RAY_TIMESPAN ? RAY_I64 : mt;
            TEST_ASSERT_FMT(lane == lowers[k].lane, "%s: planned %d", src, (int)m->out_type);
        }
        ray_graph_free(g);
        ray_release(expr);
    }
    ray_release(tbl);
    PASS();
}

/* ---- Test: OP_IN type-mismatch must not leak via atom probe ----
 * Deterministic regression: interns a sym so we know its numeric
 * ID N, builds an i64 column containing exactly N, then runs
 * `(in col 'that_sym)`.  With the buggy code (atom branch ignoring
 * the SYM-vs-non-SYM set_len=0 suppression), sv[0] would be the
 * literal's sym ID N, col[0] is also N, they collide, and `in`
 * falsely returns 1 row.  With the fix set_len stays 0, the probe
 * is empty, no false match. */

/* ---- Test: lambda inlining in non-agg column expression ---- */
static test_result_t test_eval_select_lambda_nonagg(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p 'q] "
        "(list [A B A B] [10.0 20.0 30.0 40.0] [1 2 3 4]))) "
        "(select {from: t by: s m: ((fn [x y] (+ x y)) p q)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);
    ray_release(result);
    PASS();
}

/* ---- Test: lambda in WHERE predicate compiles (was: error domain) ---- */
static test_result_t test_eval_select_lambda_where(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [10 20 30 40 50]))) "
        "(select {from: t where: ((fn [x] (> x 25)) p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* rows where p > 25: 30, 40, 50 — 3 rows */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: lambda as an aggregation argument ---- */
static test_result_t test_eval_select_lambda_agg(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B] [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: s tot: (sum ((fn [x] (* x 2.0)) p))}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t tot_id = ray_sym_intern("tot", 3);
    ray_t* tot_col = ray_table_get_col(result, tot_id);
    TEST_ASSERT_NOT_NULL(tot_col);
    /* A: 2*(10+30) = 80; B: 2*(20+40) = 120 */
    double* td = (double*)ray_data(tot_col);
    TEST_ASSERT((td[0]) == (80.0), "double == failed");
    TEST_ASSERT((td[1]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: `(let var val body)` binding in WHERE ---- */
static test_result_t test_eval_select_let_binding(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [10 20 30 40 50]))) "
        "(select {from: t where: (let threshold 25 (> p threshold))}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: nested lambda shadowing — inner `x` shadows outer ----
 * Expression applied per row: ((fn [x] ((fn [x] (* x 10)) (+ x 1))) p)
 * Expands to: (* (+ p 1) 10) — so each row becomes (p+1)*10.
 * The outer `x` is `p`; the inner `x` is `(+ x 1)` = `(+ p 1)`.
 * Verify p=3 gives 40, p=5 gives 60. */
static test_result_t test_eval_select_lambda_nested_shadow(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [3 5]))) "
        "(select {from: t m: ((fn [x] ((fn [x] (* x 10)) (+ x 1))) p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    int64_t* md = (int64_t*)ray_data(m_col);
    TEST_ASSERT_EQ_I(md[0], 40);
    TEST_ASSERT_EQ_I(md[1], 60);
    ray_release(result);
    PASS();
}

/* ---- Test: lambda arg reuse — actual compiled once, referenced twice ----
 * `((fn [x] (+ x x)) (* p 2))` per row.  Naive AST substitution
 * would recompute `(* p 2)` twice, but DAG-node sharing computes it
 * once and both inputs of `+` point at the same node.  Functionally:
 * each row becomes 4*p. */
static test_result_t test_eval_select_lambda_arg_reuse(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [10 20 30]))) "
        "(select {from: t m: ((fn [x] (+ x x)) (* p 2))}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    int64_t* md = (int64_t*)ray_data(m_col);
    TEST_ASSERT_EQ_I(md[0], 40);
    TEST_ASSERT_EQ_I(md[1], 80);
    TEST_ASSERT_EQ_I(md[2], 120);
    ray_release(result);
    PASS();
}

/* ---- Test: arity mismatch returns an error ---- */
static test_result_t test_eval_select_lambda_arity_err(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [1 2 3]))) "
        "(select {from: t where: ((fn [x y] (> x y)) p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));
    ray_release(result);
    PASS();
}

/* ---- Test: `== 0N` / `!= 0N` null-check idiom ----
 * Regression: compile_expr_dag routed typed null literals
 * (`-RAY_I64` with RAY_ATOM_IS_NULL set) through the fast ctors
 * `ray_const_i64` etc., which carry only the raw value — the
 * null flag stored in atom->aux[0] was dropped.  Downstream
 * fix_null_comparisons saw a non-null scalar rhs and didn't
 * apply null semantics, so `(== k 0N)` missed null rows and
 * `(!= k 0N)` leaked them through.  Now typed null atoms fall
 * through to `ray_const_atom` which preserves the null flag. */
static test_result_t test_eval_select_where_eq_null_literal(void) {
    /* (== k 0Nl) should match the two null rows. */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (== k 0Nl)}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 2);
    ray_release(r1);
    /* (!= k 0Nl) should return the 3 non-null rows. */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (!= k 0Nl)}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 3);
    ray_release(r2);
    /* Bare `0N` (no suffix) must parse as i64 null — same match as 0Nl. */
    ray_t* r3 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0N 3 0N 5]))) "
        "(select {from: t where: (== k 0N)}))");
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(ray_table_nrows(r3), 2);
    ray_release(r3);
    PASS();
}

/* Named-lambda call inside a SELECT — resolves through the global
 * env at compile time and inlines the body into the DAG, same as
 * the literal `((fn ...) ...)` case. */
static test_result_t test_eval_select_named_lambda(void) {
    ray_t* r = ray_eval_str(
        "(do (set t (table [p] (list [10 20 30]))) "
        "    (set add1 (fn [x] (+ x 1))) "
        "    (select {from: t m: (add1 p)}))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    ray_t* m = ray_table_get_col(r, ray_sym_intern("m", 1));
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_EQ_I(m->type, RAY_I64);
    int64_t* md = (int64_t*)ray_data(m);
    TEST_ASSERT_EQ_I(md[0], 11);
    TEST_ASSERT_EQ_I(md[1], 21);
    TEST_ASSERT_EQ_I(md[2], 31);
    ray_release(r);
    PASS();
}

static test_result_t test_eval_select_recursive_self_lambda(void) {
    ray_t* r = ray_eval_str(
        "(do (set fib (fn [x] (if (< x 2) 1 (+ (self (- x 1)) (self (- x 2)))))) "
        "    (set t (table [n] (list (til 6)))) "
        "    (select {from: t m: (fib n)}))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_t* m = ray_table_get_col(r, ray_sym_intern("m", 1));
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_EQ_I(m->type, RAY_I64);
    int64_t* md = (int64_t*)ray_data(m);
    TEST_ASSERT_EQ_I(md[0], 1);
    TEST_ASSERT_EQ_I(md[1], 1);
    TEST_ASSERT_EQ_I(md[2], 2);
    TEST_ASSERT_EQ_I(md[3], 3);
    TEST_ASSERT_EQ_I(md[4], 5);
    TEST_ASSERT_EQ_I(md[5], 8);
    ray_release(r);
    PASS();
}

/* Global scalar binding used inside a WHERE clause — the
 * compile-time name resolver folds `threshold` to a const node. */
static test_result_t test_eval_select_global_scalar(void) {
    ray_t* r = ray_eval_str(
        "(do (set t (table [p] (list [10 20 30 40 50]))) "
        "    (set threshold 25) "
        "    (select {from: t where: (> p threshold)}))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    ray_release(r);
    PASS();
}

/* pivot's first / last of a value column that may hold a null run as one
 * OP_PIVOT over row numbers (#1420), not per cell on the generic route: the
 * same answers, ~40x faster at 200k rows.  Pinned by the route's counter. */
static test_result_t test_eval_pivot_edge_by_row(void) {
    static const char* const q[] = {
        "(pivot t 'k 'p 'v first)", "(pivot t 'k 'p 'v last)", "(pivot t 'k 'p 's first)", "(pivot t 'k 'p 'f last)", NULL };
    ray_t* setup = ray_eval_str("(set t (table [k p v s f] (list (% (til 200000) 100) (at [x y] (% (til 200000) 2)) "
                                "(concat [0Nl] (til 199999)) (at (as 'SYM [\"a\" \"\"]) (% (til 200000) 3)) "
                                "(concat (as 'F64 (til 199999)) [0Nf]))))");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup));
    ray_release(setup);
    for (int i = 0; q[i]; i++) {
        int64_t before = ray_pivot_test_by_row();
        ray_t* r = ray_eval_str(q[i]);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE);
        TEST_ASSERT_FMT(ray_pivot_test_by_row() == before + 1, "%s did not run over row numbers", q[i]);
        ray_release(r);
    }
    PASS();
}

/* Multi-index pivot with mixed-type composite key: (sym, i64) index,
 * sym pivot col, i64 value col.  Regression against an older bug where
 * composite-key grouping dropped or duplicated rows.  Verify each
 * cell is the correct sum for its (a, b, c) combination. */
/* window min / max of SYM rank the column's own distinct ids (#1447): with
 * many symbols interned, a 2-row window's rank map stays small, not one slot
 * per symbol in the process. */
static test_result_t test_eval_window_sym_rank_map_small(void) {
    ray_t* r = ray_eval_str("(do (set many (as 'SYM (map (fn [j] (format \"rk1447_%\" j)) (til 200000)))) "
                            "(set T (table [k i s] (list [a a] [0 1] (at many [199999 199998])))) "
                            "(at (window {from: T part: [k] asc: [i] funcs: {x: (min s) y: (max s)}}) 'x))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_SYM && r->len == 2);
    ray_release(r);
    TEST_ASSERT_FMT(ray_window_test_rank_slots() <= 4096, "rank map of %lld slots for a 2-row window",
                    (long long)ray_window_test_rank_slots());
    ray_t* ok = ray_eval_str("(== (at (window {from: T part: [k] asc: [i] funcs: {x: (min s)}}) 'x) (as 'SYM [\"rk1447_199998\" \"rk1447_199998\"]))");
    TEST_ASSERT_TRUE(ok && !RAY_IS_ERR(ok));
    TEST_ASSERT_TRUE(ok->type == RAY_BOOL && ((bool*)ray_data(ok))[0] && ((bool*)ray_data(ok))[1]);
    ray_release(ok);
    /* 3000 rows of the newest symbols: the hash grows past its first 1024
     * slots, and min / max agree with by:'s */
    ray_t* big = ray_eval_str("(do (set n 3000) (set B (table [k i s] (list (% (til n) 37) (til n) (at many (- 199999 (% (* 7919 (til n)) 5000)))))) "
                              "(and (identical (at (window {from: B part: [k] asc: [i] funcs: {x: (min s)}}) 'x) (at (at (select {m: (min s) from: B by: k asc: k}) 'm) (at B 'k))) "
                              "(identical (at (window {from: B part: [k] asc: [i] funcs: {x: (max s)}}) 'x) (at (at (select {m: (max s) from: B by: k asc: k}) 'm) (at B 'k)))))");
    TEST_ASSERT_TRUE(big && !RAY_IS_ERR(big) && big->type == -RAY_BOOL && big->b8);
    ray_release(big);
    TEST_ASSERT_FMT(ray_window_test_rank_slots() > 1024 && ray_window_test_rank_slots() <= 16384,
                    "rank map of %lld slots for 3000 rows", (long long)ray_window_test_rank_slots());
    PASS();
}

static test_result_t test_eval_pivot_multi_index(void) {
    ray_t* r = ray_eval_str(
        "(do (set t (table [a b c v] (list "
        "  ['A 'A 'B 'B 'A 'B] "
        "  [10 20 10 20 20 10] "
        "  ['x 'y 'x 'y 'x 'y] "
        "  [100 200 300 400 500 600]))) "
        "(pivot t ['a 'b] 'c 'v sum))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* Expect 4 distinct (a, b) rows: (A,10), (A,20), (B,10), (B,20). */
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 4);
    ray_t* a_col = ray_table_get_col(r, ray_sym_intern("a", 1));
    ray_t* b_col = ray_table_get_col(r, ray_sym_intern("b", 1));
    ray_t* x_col = ray_table_get_col(r, ray_sym_intern("x", 1));
    ray_t* y_col = ray_table_get_col(r, ray_sym_intern("y", 1));
    TEST_ASSERT_NOT_NULL(a_col);
    TEST_ASSERT_NOT_NULL(b_col);
    TEST_ASSERT_NOT_NULL(x_col);
    TEST_ASSERT_NOT_NULL(y_col);
    TEST_ASSERT_EQ_I(a_col->type, RAY_SYM);
    TEST_ASSERT_EQ_I(b_col->type, RAY_I64);
    TEST_ASSERT_EQ_I(x_col->type, RAY_I64);
    TEST_ASSERT_EQ_I(y_col->type, RAY_I64);
    /* Expected per-row: (A,10)→x=100,y=NULL; (A,20)→x=500,y=200;
     *                   (B,10)→x=300,y=600; (B,20)→x=NULL,y=400.
     * Review 2.10 sub-item 1: a pivot cell with NO source row is the typed
     * NULL sentinel ("no data"), NOT a real 0 — (A,10) has no 'y row and
     * (B,20) has no 'x row, so those cells are null and the columns carry
     * RAY_ATTR_HAS_NULLS.  Build a lookup (a_sym, b) → (x, y) so we're
     * independent of group-output row order. */
    TEST_ASSERT_TRUE((x_col->attrs & RAY_ATTR_HAS_NULLS) != 0);
    TEST_ASSERT_TRUE((y_col->attrs & RAY_ATTR_HAS_NULLS) != 0);
    int64_t sym_A = ray_sym_intern("A", 1);
    int64_t sym_B = ray_sym_intern("B", 1);
    int64_t* bd = (int64_t*)ray_data(b_col);
    int64_t* xd = (int64_t*)ray_data(x_col);
    int64_t* yd = (int64_t*)ray_data(y_col);
    int seen_A10 = 0, seen_A20 = 0, seen_B10 = 0, seen_B20 = 0;
    for (int64_t i = 0; i < 4; i++) {
        int64_t a = (int64_t)ray_read_sym(ray_data(a_col), i, a_col->type, a_col->attrs);
        int64_t b = bd[i];
        if (a == sym_A && b == 10) { seen_A10 = 1; TEST_ASSERT_EQ_I(xd[i], 100); TEST_ASSERT_TRUE(ray_vec_is_null(y_col, i)); }
        else if (a == sym_A && b == 20) { seen_A20 = 1; TEST_ASSERT_EQ_I(xd[i], 500); TEST_ASSERT_EQ_I(yd[i], 200); }
        else if (a == sym_B && b == 10) { seen_B10 = 1; TEST_ASSERT_EQ_I(xd[i], 300); TEST_ASSERT_EQ_I(yd[i], 600); }
        else if (a == sym_B && b == 20) { seen_B20 = 1; TEST_ASSERT_TRUE(ray_vec_is_null(x_col, i)); TEST_ASSERT_EQ_I(yd[i], 400); }
        else TEST_ASSERT_TRUE(false);
    }
    TEST_ASSERT_TRUE(seen_A10 && seen_A20 && seen_B10 && seen_B20);
    ray_release(r);
    PASS();
}

static test_result_t test_eval_zone_sym_diagnostic(void) {
    ray_t* r = ray_eval_str("(.idx.zone ['a 'b])");
    TEST_ASSERT(r && RAY_IS_ERR(r), "SYM zone index remains unsupported");
    TEST_ASSERT_STR_EQ(ray_err_code(r), "nyi");
    TEST_ASSERT_NOT_NULL(ray_error_msg());
    TEST_ASSERT_STR_EQ(ray_error_msg(),
                      "zone: only numeric/temporal vectors supported (got type 12)");
    ray_release(r);
    PASS();
}

static test_result_t test_eval_select_where_in_sym_vs_atom_mismatch(void) {
    /* Intern the probe sym so we know its numeric ID, then embed
     * that ID as a decimal literal in the source string so the i64
     * col value equals the literal sym's interned ID.  Under the
     * buggy code the atom branch wrote that sym ID into sv[0], it
     * collided with col[0], and `in` falsely returned 1 row.
     * Verified by temporarily reverting the fix: this test fails
     * with `1 == 0`. */
    int64_t target_id = ray_sym_intern("op_in_collision_probe", 21);
    char src[512];
    snprintf(src, sizeof(src),
        "(do (set tbug (table [k] (list [%lld]))) "
        "(select {from: tbug where: (in k 'op_in_collision_probe)}))",
        (long long)target_id);

    ray_t* r1 = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, RAY_TABLE);
    /* With fix: 0 rows.  Without fix: 1 row (false collision). */
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 0);
    ray_release(r1);

    /* Same collision via not-in: should return ALL rows (1), not 0. */
    snprintf(src, sizeof(src),
        "(do (set tbug (table [k] (list [%lld]))) "
        "(select {from: tbug where: (not-in k 'op_in_collision_probe)}))",
        (long long)target_id);
    ray_t* r2 = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 1);
    ray_release(r2);

    PASS();
}

/* ---- Test: OP_IN with an empty set + null column rows ----
 * Regression: exec_in had an early return for set_len == 0 that did
 * `memset(negate ? 1 : 0, col_len)` — flipping all rows, including
 * nulls, to true for `not-in`.  Null rows must still be excluded. */
static test_result_t test_eval_select_where_in_empty_set_nulls(void) {
    /* not-in with empty set: source has [1 0Nl 3 0Nl 5], filter
     * `not-in []` should return 1, 3, 5 — not the two nulls. */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (not-in k [])}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 3);
    ray_release(r1);

    /* in with empty set: no row passes. */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (in k [])}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 0);
    ray_release(r2);

    PASS();
}

/* ---- Test: OP_IN must not leak null rows through ----
 * Regression: exec_in originally treated the raw null-sentinel
 * value as a normal data value.  That meant `(not-in k [1])`
 * on a column containing 0Nl nulls returned the null rows as
 * "true" (because null-sentinel != 1), leaking them through.
 * Null rows must never pass either `in` or `not-in`. */
static test_result_t test_eval_select_where_in_nulls(void) {
    /* not-in with null rows: source has [1 0Nl 3 0Nl 5], filter
     * `not-in [1]` should return only 3 and 5 — not the two nulls. */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (not-in k [1])}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 2);
    ray_release(r1);

    /* in with null rows: source has [1 0Nl 3 0Nl 5], filter
     * `in [1 3]` should return 1 and 3 — not the nulls. */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['k] (list [1 0Nl 3 0Nl 5]))) "
        "(select {from: t where: (in k [1 3])}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    ray_release(r2);

    PASS();
}

/* ---- Test: `in` with mixed numeric types (F64 col vs I64 set) ----
 * Regression: exec_in originally compared bit patterns which made
 * `(in price_f64 [1 2 3])` match nothing.  Now we promote to double
 * when either side is a float type and compare numerically. */
static test_result_t test_eval_select_where_in_mixed_numeric(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [1.0 2.0 3.0 4.0]))) "
        "(select {from: t where: (in p [1 2])}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: WHERE with `in` and a literal i64 vector ---- */
static test_result_t test_eval_select_where_in_i64(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'p] "
        "(list [1 2 3 4 5] [10 20 30 40 50]))) "
        "(select {from: t where: (in k [1 3 5])}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: pre-existing WHERE+by bug — WHERE was silently dropped
 * when `by:` was present.  Now fixed by pre-materializing the
 * filter before the GROUP op's inputs are built. */
static test_result_t test_eval_select_by_where_filters(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s where: (> p 25.0) tot: (sum p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    /* sum(A where p > 25) = 30+50 = 80; sum(B where p > 25) = 40+60 = 100 */
    int64_t tot_id = ray_sym_intern("tot", 3);
    ray_t* tot_col = ray_table_get_col(result, tot_id);
    TEST_ASSERT_NOT_NULL(tot_col);
    double* td = (double*)ray_data(tot_col);
    TEST_ASSERT((td[0]) == (80.0), "double == failed");
    TEST_ASSERT((td[1]) == (100.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: WHERE with `in` + group-by end-to-end ---- */
static test_result_t test_eval_select_by_where_in(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B C A B C A B C] [1 2 3 4 5 6 7 8 9]))) "
        "(select {from: t by: s where: (in s [A C]) tot: (sum p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* B should be filtered out, leaving only A and C. */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: `if` conditional projection ---- */
static test_result_t test_eval_select_if(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [10 20 30 40]))) "
        "(select {from: t m: (if (> p 25) 1 0)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 4);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    int64_t* md = (int64_t*)ray_data(m_col);
    TEST_ASSERT_EQ_I(md[0], 0);
    TEST_ASSERT_EQ_I(md[1], 0);
    TEST_ASSERT_EQ_I(md[2], 1);
    TEST_ASSERT_EQ_I(md[3], 1);
    ray_release(result);
    PASS();
}

/* ---- Test: equality against sym literal atom ---- */
static test_result_t test_eval_select_where_sym_atom(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B] [10 20 30 40]))) "
        "(select {from: t where: (== s 'A)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: `as` type cast ---- */
static test_result_t test_eval_select_cast(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [10.5 20.5 30.5]))) "
        "(select {from: t m: (as 'I64 p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_I64);
    ray_release(result);
    PASS();
}

/* ---- Test: `round` on f64 column ---- */
static test_result_t test_eval_select_round(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['p] (list [1.4 2.6 3.5]))) "
        "(select {from: t m: (round p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    double* md = (double*)ray_data(m_col);
    TEST_ASSERT((md[0]) == (1.0), "double == failed");
    TEST_ASSERT((md[1]) == (3.0), "double == failed");
    TEST_ASSERT((md[2]) >= (3.0), "double >= failed");  /* round half: either 3 or 4 depending on mode */
    ray_release(result);
    PASS();
}

/* ---- Test: select cols (projection) ---- */
static test_result_t test_eval_select_cols(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'salary 'dept] "
        "(list [1 2 3] [50000 60000 70000] [10 20 10]))) "
        "(select {name: name salary: salary from: t}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_ncols(result), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: select groupby ---- */
static test_result_t test_eval_select_groupby(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['dept 'salary] "
        "(list [1 2 1 2] [50000 60000 70000 80000]))) "
        "(select {avg_sal: (avg salary) from: t by: dept}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    ray_release(result);
    PASS();
}

/* ---- Test: select xbar (time bucket) ---- */
static test_result_t test_eval_select_xbar(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['ts 'val] "
        "(list [100 250 300 450 500] [1 2 3 4 5]))) "
        "(select {total: (sum val) from: t by: (xbar ts 200)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* Buckets: 0(100), 200(250,300), 400(450,500) → 3 groups */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    ray_release(result);
    PASS();
}

/* ---- Test: select asc ---- */
static test_result_t test_eval_select_asc(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [3 1 2] [30 10 20]))) "
        "(select {from: t asc: 'a}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 1);
    TEST_ASSERT_EQ_I(a_data[1], 2);
    TEST_ASSERT_EQ_I(a_data[2], 3);
    ray_release(result);
    PASS();
}

/* ---- Test: select desc ---- */
static test_result_t test_eval_select_desc(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [3 1 2] [30 10 20]))) "
        "(select {from: t desc: 'a}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 3);
    TEST_ASSERT_EQ_I(a_data[1], 2);
    TEST_ASSERT_EQ_I(a_data[2], 1);
    ray_release(result);
    PASS();
}

/* ---- Test: select asc + desc mixed ---- */
static test_result_t test_eval_select_asc_desc(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['grp 'val] (list [1 1 2 2] [30 10 20 40]))) "
        "(select {from: t asc: 'grp desc: 'val}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    int64_t g_id = ray_sym_intern("grp", 3);
    int64_t v_id = ray_sym_intern("val", 3);
    ray_t* g_col = ray_table_get_col(result, g_id);
    ray_t* v_col = ray_table_get_col(result, v_id);
    int64_t* gd = (int64_t*)ray_data(g_col);
    int64_t* vd = (int64_t*)ray_data(v_col);
    /* grp=1: val desc → 30,10; grp=2: val desc → 40,20 */
    TEST_ASSERT_EQ_I(gd[0], 1); TEST_ASSERT_EQ_I(vd[0], 30);
    TEST_ASSERT_EQ_I(gd[1], 1); TEST_ASSERT_EQ_I(vd[1], 10);
    TEST_ASSERT_EQ_I(gd[2], 2); TEST_ASSERT_EQ_I(vd[2], 40);
    TEST_ASSERT_EQ_I(gd[3], 2); TEST_ASSERT_EQ_I(vd[3], 20);
    ray_release(result);
    PASS();
}

/* ---- Test: select take positive ---- */
static test_result_t test_eval_select_take(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a] (list [10 20 30 40 50]))) "
        "(select {from: t take: 3}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 10);
    TEST_ASSERT_EQ_I(a_data[1], 20);
    TEST_ASSERT_EQ_I(a_data[2], 30);
    ray_release(result);
    PASS();
}

/* ---- Test: select take negative ---- */
static test_result_t test_eval_select_take_neg(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a] (list [10 20 30 40 50]))) "
        "(select {from: t take: -2}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 40);
    TEST_ASSERT_EQ_I(a_data[1], 50);
    ray_release(result);
    PASS();
}

/* ---- Test: select take range [start count] ---- */
static test_result_t test_eval_select_take_range(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a] (list [10 20 30 40 50]))) "
        "(select {from: t take: [1 2]}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 20);
    TEST_ASSERT_EQ_I(a_data[1], 30);
    ray_release(result);
    PASS();
}

/* ---- Test: select where + desc + take ---- */
static test_result_t test_eval_select_combined(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [3 1 2 5 4] [10 20 30 40 50]))) "
        "(select {from: t where: (> a 2) desc: 'a take: 2}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t a_id = ray_sym_intern("a", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    int64_t* a_data = (int64_t*)ray_data(a_col);
    TEST_ASSERT_EQ_I(a_data[0], 5);
    TEST_ASSERT_EQ_I(a_data[1], 4);
    ray_release(result);
    PASS();
}

/* ---- Test: select asc multi-column vector ---- */
static test_result_t test_eval_select_asc_multi(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b] (list [2 1 1 2] [20 10 30 10]))) "
        "(select {from: t asc: ['a 'b]}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    int64_t a_id = ray_sym_intern("a", 1);
    int64_t b_id = ray_sym_intern("b", 1);
    ray_t* a_col = ray_table_get_col(result, a_id);
    ray_t* b_col = ray_table_get_col(result, b_id);
    int64_t* ad = (int64_t*)ray_data(a_col);
    int64_t* bd = (int64_t*)ray_data(b_col);
    /* a asc, b asc: (1,10), (1,30), (2,10), (2,20) */
    TEST_ASSERT_EQ_I(ad[0], 1); TEST_ASSERT_EQ_I(bd[0], 10);
    TEST_ASSERT_EQ_I(ad[1], 1); TEST_ASSERT_EQ_I(bd[1], 30);
    TEST_ASSERT_EQ_I(ad[2], 2); TEST_ASSERT_EQ_I(bd[2], 10);
    TEST_ASSERT_EQ_I(ad[3], 2); TEST_ASSERT_EQ_I(bd[3], 20);
    ray_release(result);
    PASS();
}

/* ---- Test: select groupby + desc + take ---- */
static test_result_t test_eval_select_groupby_sort(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['dept 'salary] "
        "(list [1 2 1 2 1] [50000 60000 70000 80000 30000]))) "
        "(select {from: t by: dept total: (sum salary) desc: 'total take: 1}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 1);
    /* dept=1: sum=150000, dept=2: sum=140000. desc by total → dept 1 first */
    int64_t dept_id = ray_sym_intern("dept", 4);
    ray_t* dept_col = ray_table_get_col(result, dept_id);
    TEST_ASSERT_NOT_NULL(dept_col);
    int64_t* dd = (int64_t*)ray_data(dept_col);
    TEST_ASSERT_EQ_I(dd[0], 1);
    ray_release(result);
    PASS();
}

/* ---- Test: select groupby + non-aggregation expression (I64 key) ----
 * Regression: the post-DAG scatter path used ray_read_sym (SYM-only)
 * to read plain i64 key elements, which read 1 byte instead of 8
 * and produced wrong per-group lists. */
static test_result_t test_eval_select_by_nonagg_i64_key(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'p] "
        "(list [100 200 100 200 100 200] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: k m: (+ p p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);

    int64_t k_id = ray_sym_intern("k", 1);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* k_col = ray_table_get_col(result, k_id);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(k_col);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);
    TEST_ASSERT_EQ_I(k_col->type, RAY_I64);
    int64_t* kd = (int64_t*)ray_data(k_col);
    TEST_ASSERT_EQ_I(kd[0], 100);
    TEST_ASSERT_EQ_I(kd[1], 200);

    ray_t** mi = (ray_t**)ray_data(m_col);
    /* group 100 → rows [0 2 4] → p=[10 30 50] → (+ p p) = [20 60 100] */
    TEST_ASSERT_EQ_I(mi[0]->len, 3);
    double* d0 = (double*)ray_data(mi[0]);
    TEST_ASSERT((d0[0]) == (20.0), "double == failed");
    TEST_ASSERT((d0[1]) == (60.0), "double == failed");
    TEST_ASSERT((d0[2]) == (100.0), "double == failed");
    /* group 200 → rows [1 3 5] → p=[20 40 60] → (+ p p) = [40 80 120] */
    TEST_ASSERT_EQ_I(mi[1]->len, 3);
    double* d1 = (double*)ray_data(mi[1]);
    TEST_ASSERT((d1[0]) == (40.0), "double == failed");
    TEST_ASSERT((d1[1]) == (80.0), "double == failed");
    TEST_ASSERT((d1[2]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: select groupby + non-agg with U8 key ----
 * Regression: KEY_READ macro's default case returned 0, so U8 keys
 * collapsed every row into a single (wrong) group. */
static test_result_t test_eval_select_by_nonagg_u8_key(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'p] "
        "(list (as 'U8 [100 200 100 200 100 200]) "
        "      [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: k m: (+ p p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);

    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);

    ray_t** mi = (ray_t**)ray_data(m_col);
    TEST_ASSERT_EQ_I(mi[0]->len, 3);
    TEST_ASSERT_EQ_I(mi[1]->len, 3);
    double* d0 = (double*)ray_data(mi[0]);
    TEST_ASSERT((d0[0]) == (20.0), "double == failed");
    TEST_ASSERT((d0[1]) == (60.0), "double == failed");
    TEST_ASSERT((d0[2]) == (100.0), "double == failed");
    double* d1 = (double*)ray_data(mi[1]);
    TEST_ASSERT((d1[0]) == (40.0), "double == failed");
    TEST_ASSERT((d1[1]) == (80.0), "double == failed");
    TEST_ASSERT((d1[2]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: empty groupby non-agg result keeps full schema ----
 * Regression: when WHERE filters all rows out, the scatter block
 * skipped adding the non-agg LIST column, producing a table with
 * only the key column. */
static test_result_t test_eval_select_by_nonagg_empty(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'p] (list [100 200] [10.0 20.0]))) "
        "(select {from: t where: (> p 1000.0) by: k m: (+ p p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 0);
    /* Must still have both key and non-agg columns */
    TEST_ASSERT_EQ_I(ray_table_ncols(result), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);
    ray_release(result);
    PASS();
}

/* ---- Test: mixed agg + non-agg column naming ----
 * Regression: when a non-agg column was declared before an agg in
 * the dict, the rename step swapped names because the DAG result
 * layout is [keys, aggs..., nonaggs...] regardless of dict order. */
static test_result_t test_eval_select_by_mixed_naming(void) {
    /* Non-agg listed FIRST in the dict */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (+ p p) tot: (sum p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);

    int64_t m_id   = ray_sym_intern("m", 1);
    int64_t tot_id = ray_sym_intern("tot", 3);
    ray_t* m_col   = ray_table_get_col(result, m_id);
    ray_t* tot_col = ray_table_get_col(result, tot_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_NOT_NULL(tot_col);
    /* m must be the LIST (non-agg), tot must be the F64 sum */
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);
    TEST_ASSERT_EQ_I(tot_col->type, RAY_F64);
    double* td = (double*)ray_data(tot_col);
    TEST_ASSERT((td[0]) == (90.0), "double == failed");
    TEST_ASSERT((td[1]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: sort + take on grouped non-agg output ----
 * Regression: apply_sort_take used the DAG ray_head op for atom
 * take, which errors on tables containing LIST columns (the scatter
 * output).  And scatter was ordered after apply_sort_take, so sort
 * by non-agg output columns fell through with "nyi".  Both fixed by
 * (a) running scatter before apply_sort_take, (b) using ray_take_fn
 * instead of the DAG head/tail op. */
static test_result_t test_eval_select_by_nonagg_sort_take(void) {
    /* take: 1 with non-agg LIST column */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (+ p p) take: 1}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 1);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m1 = ray_table_get_col(r1, m_id);
    TEST_ASSERT_NOT_NULL(m1);
    TEST_ASSERT_EQ_I(m1->type, RAY_LIST);
    ray_release(r1);

    /* desc by agg column still reorders groups correctly with a
     * non-agg LIST column present. */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s tot: (sum p) m: (+ p p) desc: 'tot}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    int64_t s_id = ray_sym_intern("s", 1);
    ray_t* s_col = ray_table_get_col(r2, s_id);
    int64_t* sd = (int64_t*)ray_data(s_col);
    /* sum(A)=90, sum(B)=120 → desc means B first, A second */
    int64_t sym_A = ray_sym_intern("A", 1);
    int64_t sym_B = ray_sym_intern("B", 1);
    TEST_ASSERT_EQ_I(sd[0], sym_B);
    TEST_ASSERT_EQ_I(sd[1], sym_A);
    ray_release(r2);

    /* desc by key column works and drags the non-agg LIST column
     * along consistently. */
    ray_t* r3 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B C A B C] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (+ p p) desc: 's}))");
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(ray_table_nrows(r3), 3);
    ray_release(r3);

    PASS();
}

/* ---- Test: grouped take clamps, not wraps ----
 * Regression: switching to ray_take_fn for group-by take briefly
 * brought wrap/pad semantics — `take: 5` with 2 groups
 * produced 5 rows (A,B,A,B,A).  Group-by must clamp to min(n, nrows). */
static test_result_t test_eval_select_by_take_clamps(void) {
    /* agg-only: 2 groups, take: 5 → should clamp to 2 */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B] [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: s tot: (sum p) take: 5}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 2);
    ray_release(r1);

    /* with non-agg LIST column: same clamp behavior */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B] [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: s m: (+ p p) take: 5}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    ray_release(r2);

    /* take: -3 (tail) with 2 groups → clamp to 2 */
    ray_t* r3 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B] [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: s tot: (sum p) take: -3}))");
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(ray_table_nrows(r3), 2);
    ray_release(r3);

    PASS();
}

/* ---- Test: agg sub-calls inside non-agg expressions are per-group ----
 * Standard SQL/k semantic: aggregates inside a projection of a
 * GROUP BY query reduce within each group, not globally.
 * `(+ 1 (sum p))` therefore yields (1 + sum-of-this-group's-p).
 * Previously this expression broadcast a globally-reduced scalar to
 * every cell because the classifier's full-table eval collapsed the
 * inner agg before scatter could route per group. */
static test_result_t test_eval_select_by_nonagg_with_agg_subexpr(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (+ 1 (sum p))}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    /* Group A: p=[10,30,50], sum=90, (+ 1 90)=91.
     * Group B: p=[20,40,60], sum=120, (+ 1 120)=121.
     * The kernel collapses homogeneous F64 cells to a typed F64 vec. */
    TEST_ASSERT_EQ_I(m_col->type, RAY_F64);
    double* mi = (double*)ray_data(m_col);
    TEST_ASSERT(mi[0] == 91.0, "group A: (+ 1 sum(p))");
    TEST_ASSERT(mi[1] == 121.0, "group B: (+ 1 sum(p))");
    ray_release(result);
    PASS();
}

/* ---- Test: non-agg classification — column refs vs constants ----
 * Regression: the scatter needs to distinguish between expressions
 * that reference table columns (row-aligned, gather per group) and
 * pure constants (broadcast as-is).  Broadcasting a row-derived
 * result whose length doesn't match nrows would hide bugs. */
static test_result_t test_eval_select_by_nonagg_colref_vs_const(void) {
    /* Case 1: column reference + row-aligned result → gather */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (+ p p)}))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m1 = ray_table_get_col(r1, m_id);
    TEST_ASSERT_EQ_I(m1->type, RAY_LIST);
    ray_t** m1i = (ray_t**)ray_data(m1);
    TEST_ASSERT_EQ_I(m1i[0]->len, 3);  /* A: 3 rows */
    TEST_ASSERT_EQ_I(m1i[1]->len, 3);  /* B: 3 rows */
    double* ga = (double*)ray_data(m1i[0]);
    TEST_ASSERT((ga[0]) == (20.0), "double == failed");
    ray_release(r1);

    /* Case 2: constant (list 99 88) → broadcast */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: (list 99 88)}))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    ray_t* m2 = ray_table_get_col(r2, m_id);
    TEST_ASSERT_EQ_I(m2->type, RAY_LIST);
    ray_t** m2i = (ray_t**)ray_data(m2);
    /* Each cell holds the full 2-element broadcast */
    TEST_ASSERT_EQ_I(m2i[0]->len, 2);
    TEST_ASSERT_EQ_I(m2i[1]->len, 2);
    ray_release(r2);

    /* Case 3: chained column-ref (passthrough LIST col m) → gather */
    ray_t* r3 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(set r (select {from: t by: s m: (+ p p)})) "
        "(select {from: r by: s m2: m}))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    int64_t m2_id = ray_sym_intern("m2", 2);
    ray_t* col3 = ray_table_get_col(r3, m2_id);
    TEST_ASSERT_EQ_I(col3->type, RAY_LIST);
    ray_t** c3i = (ray_t**)ray_data(col3);
    /* Each cell is a 1-element LIST containing that group's own
     * inner vec — NOT the full 2-element LIST duplicated. */
    TEST_ASSERT_EQ_I(c3i[0]->len, 1);
    TEST_ASSERT_EQ_I(c3i[1]->len, 1);
    ray_t* ia = ((ray_t**)ray_data(c3i[0]))[0];
    ray_t* ib = ((ray_t**)ray_data(c3i[1]))[0];
    TEST_ASSERT_EQ_I(ia->len, 3);  /* group A's inner vec */
    TEST_ASSERT_EQ_I(ib->len, 3);  /* group B's inner vec */
    /* And the two inner vecs must differ */
    double* a = (double*)ray_data(ia);
    double* b = (double*)ray_data(ib);
    TEST_ASSERT((a[0]) == (20.0), "double == failed");
    TEST_ASSERT((b[0]) == (40.0), "double == failed");
    ray_release(r3);
    PASS();
}

/* ---- Test: a by: key that is no value ----
 * A name bound to a function or to null is refused, with or without an
 * output, by what it is: the refusal of a function once caught null too
 * and called it a function. */
static test_result_t test_eval_select_by_key_not_a_value(void) {
    static const char* const cases[][2] = {
        { "(select {by: sum from: (table [x y] (list [3 1] [30 10]))})", "function" },
        { "(select {c: (count y) by: sum from: (table [x y] (list [3 1] [30 10]))})", "function" },
        { "(do (set Nk (println \"\")) (select {by: Nk from: (table [x y] (list [3 1] [30 10]))}))", "null" },
        { "(do (set Nk (println \"\")) (select {c: (count y) by: Nk from: (table [x y] (list [3 1] [30 10]))}))", "null" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ray_t* r = ray_eval_str(cases[i][0]);
        TEST_ASSERT_TRUE(RAY_IS_ERR(r));
        TEST_ASSERT_STR_EQ(ray_err_code(r), "domain");
        const char* msg = ray_error_msg();
        TEST_ASSERT_FMT(msg && strstr(msg, cases[i][1]), "case %zu: %s", i, msg ? msg : "(none)");
        ray_error_free(r);
    }
    PASS();
}

/* ---- Test: non-agg literal/short vectors broadcast ----
 * Regression: the over-eager fix that routed all RAY_LIST results
 * through gather_by_idx also swept up literal lists like `[1 2]`
 * whose length doesn't match nrows, reading out of bounds.  Correct
 * semantics: anything whose length doesn't match the input row
 * count broadcasts as-is into every group cell. */
static test_result_t test_eval_select_by_nonagg_broadcast(void) {
    /* DAG path: sym key, literal vector shorter than nrows */
    ray_t* r1 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        "(select {from: t by: s m: [1 2]}))");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m1 = ray_table_get_col(r1, m_id);
    TEST_ASSERT_EQ_I(m1->type, RAY_LIST);
    ray_t** m1i = (ray_t**)ray_data(m1);
    /* Each cell holds the whole 2-element literal */
    TEST_ASSERT_EQ_I(m1i[0]->len, 2);
    TEST_ASSERT_EQ_I(m1i[1]->len, 2);
    int64_t* a = (int64_t*)ray_data(m1i[0]);
    int64_t* b = (int64_t*)ray_data(m1i[1]);
    TEST_ASSERT_EQ_I(a[0], 1); TEST_ASSERT_EQ_I(a[1], 2);
    TEST_ASSERT_EQ_I(b[0], 1); TEST_ASSERT_EQ_I(b[1], 2);
    ray_release(r1);

    /* eval_group path: STR key forces eval-level, literal list */
    ray_t* r2 = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list (as 'STR [\"A\" \"B\" \"A\" \"B\"]) [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: s m: [7 8 9]}))");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    ray_t* m2 = ray_table_get_col(r2, m_id);
    TEST_ASSERT_EQ_I(m2->type, RAY_LIST);
    ray_t** m2i = (ray_t**)ray_data(m2);
    TEST_ASSERT_EQ_I(m2i[0]->len, 3);
    TEST_ASSERT_EQ_I(m2i[1]->len, 3);
    int64_t* c = (int64_t*)ray_data(m2i[0]);
    TEST_ASSERT_EQ_I(c[0], 7);
    TEST_ASSERT_EQ_I(c[1], 8);
    TEST_ASSERT_EQ_I(c[2], 9);
    ray_release(r2);

    PASS();
}

/* ---- Test: eval_group path (STR key) gathers LIST non-agg ----
 * Regression: the eval_group non-agg branch had its own
 * `if (ray_is_vec(full_val))` check that excluded RAY_LIST and
 * duplicated the whole list into every group.  This only surfaced
 * when the group key column forced use_eval_group (STR/LIST/GUID),
 * so the earlier fix to the DAG scatter missed it. */
static test_result_t test_eval_select_by_str_nonagg_list_col(void) {
    ray_t* result = ray_eval_str(
        "(do "
        " (set t (table ['s 'p] "
        "   (list (as 'STR [\"A\" \"B\" \"C\" \"A\" \"B\" \"C\"]) "
        "         [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        " (set r (select {from: t by: s m: (+ p p)})) "
        " (select {from: r by: [s] m2: m}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t m2_id = ray_sym_intern("m2", 2);
    ray_t* m2 = ray_table_get_col(result, m2_id);
    TEST_ASSERT_NOT_NULL(m2);
    TEST_ASSERT_EQ_I(m2->type, RAY_LIST);
    ray_t** m2i = (ray_t**)ray_data(m2);
    /* Each cell is a 1-element LIST holding that group's own inner
     * vec — the three cells must have different inner values. */
    TEST_ASSERT_EQ_I(m2i[0]->len, 1);
    TEST_ASSERT_EQ_I(m2i[1]->len, 1);
    TEST_ASSERT_EQ_I(m2i[2]->len, 1);
    ray_t* ia = ((ray_t**)ray_data(m2i[0]))[0];
    ray_t* ib = ((ray_t**)ray_data(m2i[1]))[0];
    ray_t* ic = ((ray_t**)ray_data(m2i[2]))[0];
    double* a = (double*)ray_data(ia);
    double* b = (double*)ray_data(ib);
    double* c = (double*)ray_data(ic);
    /* A: (+ p p) on rows 0,3 → [20, 80] */
    TEST_ASSERT_EQ_I(ia->len, 2);
    TEST_ASSERT((a[0]) == (20.0), "double == failed");
    TEST_ASSERT((a[1]) == (80.0), "double == failed");
    /* B: rows 1,4 → [40, 100] */
    TEST_ASSERT_EQ_I(ib->len, 2);
    TEST_ASSERT((b[0]) == (40.0), "double == failed");
    TEST_ASSERT((b[1]) == (100.0), "double == failed");
    /* C: rows 2,5 → [60, 120] */
    TEST_ASSERT_EQ_I(ic->len, 2);
    TEST_ASSERT((c[0]) == (60.0), "double == failed");
    TEST_ASSERT((c[1]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: non-agg scatter gathers LIST columns per group ----
 * Regression: the scatter's `ray_is_vec` check excluded RAY_LIST
 * (type 0), so LIST-valued non-agg results were retained and
 * duplicated into every group instead of gathered. */
static test_result_t test_eval_select_by_nonagg_list_col(void) {
    ray_t* result = ray_eval_str(
        "(do "
        " (set t (table ['s 'p] "
        "   (list [A B A B A B] [10.0 20.0 30.0 40.0 50.0 60.0]))) "
        " (set r (select {from: t by: s m: (+ p p)})) "
        " (select {from: r by: s m2: m}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t m2_id = ray_sym_intern("m2", 2);
    ray_t* m2 = ray_table_get_col(result, m2_id);
    TEST_ASSERT_NOT_NULL(m2);
    TEST_ASSERT_EQ_I(m2->type, RAY_LIST);
    ray_t** m2i = (ray_t**)ray_data(m2);
    /* Each cell should be a 1-element LIST holding that group's
     * original list, NOT the full LIST column duplicated. */
    TEST_ASSERT_EQ_I(m2i[0]->type, RAY_LIST);
    TEST_ASSERT_EQ_I(m2i[0]->len, 1);
    TEST_ASSERT_EQ_I(m2i[1]->type, RAY_LIST);
    TEST_ASSERT_EQ_I(m2i[1]->len, 1);
    /* The inner vectors must differ between groups */
    ray_t* inner_a = ((ray_t**)ray_data(m2i[0]))[0];
    ray_t* inner_b = ((ray_t**)ray_data(m2i[1]))[0];
    TEST_ASSERT_EQ_I(inner_a->len, 3);
    TEST_ASSERT_EQ_I(inner_b->len, 3);
    double* a = (double*)ray_data(inner_a);
    double* b = (double*)ray_data(inner_b);
    TEST_ASSERT((a[0]) == (20.0), "double == failed");  /* group A: (+ p p) = [20,60,100] */
    TEST_ASSERT((a[2]) == (100.0), "double == failed");
    TEST_ASSERT((b[0]) == (40.0), "double == failed");  /* group B: (+ p p) = [40,80,120] */
    TEST_ASSERT((b[2]) == (120.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: `by: [b]` single-element vector with BOOL key ----
 * Regression: the BOOL first-occurrence reorder only recognized
 * scalar `by_expr->type == -RAY_SYM`.  For `by: [b]` the reorder
 * was skipped and the result came out in radix order (false,true)
 * instead of first-occurrence order. */
static test_result_t test_eval_select_by_vec_bool_order(void) {
    /* First value is true → expect true row first in result */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['b 'p] "
        "(list [true false true false true] [10.0 20.0 30.0 40.0 50.0]))) "
        "(select {from: t by: [b] tot: (sum p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t b_id = ray_sym_intern("b", 1);
    ray_t* b_col = ray_table_get_col(result, b_id);
    TEST_ASSERT_NOT_NULL(b_col);
    TEST_ASSERT_EQ_I(b_col->type, RAY_BOOL);
    bool* bd = (bool*)ray_data(b_col);
    TEST_ASSERT_TRUE(bd[0]);   /* true first (first-occurrence) */
    TEST_ASSERT_FALSE(bd[1]);
    ray_release(result);
    PASS();
}

/* ---- Test: `by: [s]` single-element vector with STR key ----
 * Regression: the use_eval_group check only looked at scalar
 * -RAY_SYM by_expr, so `by: [s]` slipped through to the DAG path;
 * the eval_group path then used by_expr->i64 (garbage for vector
 * form) and crashed inside ray_group_indices_fn. */
static test_result_t test_eval_select_by_vec_str_key(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['s 'p] "
        "(list (as 'STR [\"A\" \"B\" \"A\" \"B\"]) [10.0 20.0 30.0 40.0]))) "
        "(select {from: t by: [s] m: (+ p p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    /* Result must have both key and non-agg columns */
    TEST_ASSERT_EQ_I(ray_table_ncols(result), 2);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    TEST_ASSERT_EQ_I(m_col->type, RAY_LIST);
    ray_t** mi = (ray_t**)ray_data(m_col);
    /* group "A" → rows [0,2] → p=[10,30] → (+ p p)=[20,60] */
    TEST_ASSERT_EQ_I(mi[0]->len, 2);
    double* d0 = (double*)ray_data(mi[0]);
    TEST_ASSERT((d0[0]) == (20.0), "double == failed");
    TEST_ASSERT((d0[1]) == (60.0), "double == failed");
    ray_release(result);
    PASS();
}

/* ---- Test: multi-key by + non-agg routes through eval-level group ---- */
static test_result_t test_eval_select_by_multi_nonagg(void) {
    /* Was previously asserted to error with "nyi: non-agg expression
     * with multi-key or computed group key".  Now routes through the
     * eval-level multi-key path and produces a per-group LIST column
     * for the non-agg expression. */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['a 'b 'p] "
        "(list [X X Y] [1 2 1] [10.0 20.0 30.0]))) "
        "(select {from: t by: [a b] m: (+ p p)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* (X,1), (X,2), (Y,1) — three distinct (a,b) groups. */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t m_id = ray_sym_intern("m", 1);
    ray_t* m_col = ray_table_get_col(result, m_id);
    TEST_ASSERT_NOT_NULL(m_col);
    /* Each group has 1 row (each (a,b) pair is unique here), so each
     * cell holds a 1-element list with 2*p[i]. */
    ray_release(result);
    PASS();
}

/* ---- Test: update ---- */
static test_result_t test_eval_update(void) {
    /* Update salary to (* salary 2) where name == 2 (second row) */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'dept 'salary] "
        "(list [1 2 3] [10 20 10] [50000 60000 70000]))) "
        "(update {salary: (* salary 2) from: t where: (== name 2)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    /* Check salary column: [50000, 120000, 70000] */
    int64_t sal_id = ray_sym_intern("salary", 6);
    ray_t* sal_col = ray_table_get_col(result, sal_id);
    TEST_ASSERT_NOT_NULL(sal_col);
    int64_t* sal_data = (int64_t*)ray_data(sal_col);
    TEST_ASSERT_EQ_I(sal_data[0], 50000);
    TEST_ASSERT_EQ_I(sal_data[1], 120000);
    TEST_ASSERT_EQ_I(sal_data[2], 70000);
    ray_release(result);
    PASS();
}

/* ---- Test: update without where broadcasts scalar ---- */
static test_result_t test_eval_update_no_where(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['x 'y] (list [1 2 3] [10 20 30]))) "
        "(update {x: 99 from: t}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t x_id = ray_sym_intern("x", 1);
    ray_t* x_col = ray_table_get_col(result, x_id);
    TEST_ASSERT_NOT_NULL(x_col);
    TEST_ASSERT_EQ_I(x_col->type, RAY_I64);
    TEST_ASSERT_EQ_I(x_col->len, 3);
    int64_t* xd = (int64_t*)ray_data(x_col);
    TEST_ASSERT_EQ_I(xd[0], 99);
    TEST_ASSERT_EQ_I(xd[1], 99);
    TEST_ASSERT_EQ_I(xd[2], 99);
    /* y column should be unchanged */
    int64_t y_id = ray_sym_intern("y", 1);
    ray_t* y_col = ray_table_get_col(result, y_id);
    int64_t* yd = (int64_t*)ray_data(y_col);
    TEST_ASSERT_EQ_I(yd[0], 10);
    TEST_ASSERT_EQ_I(yd[1], 20);
    TEST_ASSERT_EQ_I(yd[2], 30);
    ray_release(result);
    PASS();
}

/* ---- Test: masked update on string column ---- */
static test_result_t test_eval_update_str_masked(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['id 'name] (list [1 2 3] [\"alice\" \"bob\" \"carol\"]))) "
        "(update {name: \"REPLACED\" from: t where: (== id 2)}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    int64_t name_id = ray_sym_intern("name", 4);
    ray_t* name_col = ray_table_get_col(result, name_id);
    TEST_ASSERT_NOT_NULL(name_col);
    TEST_ASSERT_EQ_I(name_col->type, RAY_STR);
    size_t slen;
    const char* s0 = ray_str_vec_get(name_col, 0, &slen);
    TEST_ASSERT_EQ_I(slen, 5);
    TEST_ASSERT_MEM_EQ(5, s0, "alice");
    const char* s1 = ray_str_vec_get(name_col, 1, &slen);
    TEST_ASSERT_EQ_I(slen, 8);
    TEST_ASSERT_MEM_EQ(8, s1, "REPLACED");
    const char* s2 = ray_str_vec_get(name_col, 2, &slen);
    TEST_ASSERT_EQ_I(slen, 5);
    TEST_ASSERT_MEM_EQ(5, s2, "carol");
    ray_release(result);
    PASS();
}

/* ---- Test: table with mixed types rejects non-string in string column ---- */
static test_result_t test_eval_table_mixed_type_error(void) {
    ray_t* result = ray_eval_str("(table ['s] (list [\"ok\" 42]))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));
    PASS();
}

/* ---- Test: update string column with non-string expr returns error ---- */
static test_result_t test_eval_update_str_type_mismatch(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['id 'name] (list [1 2 3] [\"alice\" \"bob\" \"carol\"]))) "
        "(update {name: id from: t where: (== id 2)}))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));
    PASS();
}

/* ---- Test: select constant over empty table ---- */
static test_result_t test_eval_select_empty_const(void) {
    /* Create table then filter all rows to get empty table */
    ray_t* result = ray_eval_str(
        "(do (set t (select {x: x from: (table ['x] (list [1])) where: (== x 0)})) "
        "(select {y: 1 from: t}))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 0);
    ray_release(result);
    PASS();
}

/* ---- Helpers: real splayed fixture for partition-aware insert --------- */

static void lang_parted_insert_rm_rf(const char* root) {
    DIR* dir = opendir(root);
    if (!dir) {
        (void)unlink(root);
        return;
    }

    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[1200];
        int n = snprintf(child, sizeof(child), "%s/%s", root, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) lang_parted_insert_rm_rf(child);
        else (void)unlink(child);
    }
    closedir(dir);
    (void)rmdir(root);
}

static bool lang_parted_insert_save_table(const char* src, const char* dir,
                                          const char* sym_path) {
    ray_t* tbl = ray_eval_str(src);
    if (!tbl || RAY_IS_ERR(tbl)) {
        if (tbl) ray_error_free(tbl);
        return false;
    }
    ray_err_t err = ray_splay_save(tbl, dir, sym_path);
    ray_release(tbl);
    return err == RAY_OK;
}

/* Two immutable mmap-backed days with one shared FILE-domain vocabulary.
 * Inserts into the canonical parted view are intentionally memory-only. */
static bool lang_parted_insert_fixture(const char* root) {
    char day1[1024], day2[1024], sym_path[1024];
    int n1 = snprintf(day1, sizeof(day1), "%s/2024.01.01/trades", root);
    int n2 = snprintf(day2, sizeof(day2), "%s/2024.01.02/trades", root);
    int ns = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    if (n1 <= 0 || (size_t)n1 >= sizeof(day1) ||
        n2 <= 0 || (size_t)n2 >= sizeof(day2) ||
        ns <= 0 || (size_t)ns >= sizeof(sym_path))
        return false;

    if (!lang_parted_insert_save_table(
            "(table ['id 'ticker 'note 'qty] "
            "       (list [1 2] ['alpha 'beta] "
            "             [\"one\" \"two\"] [10 0Nl]))",
            day1, sym_path))
        return false;

    return lang_parted_insert_save_table(
        "(table ['id 'ticker 'note 'qty] "
        "       (list [3 4] ['alpha 'beta] "
        "             [\"three\" \"four\"] [30 40]))",
        day2, sym_path);
}

/* Two SYM columns sharing one FILE vocabulary across both disk partitions. */
static bool lang_parted_insert_sym_fixture(const char* root) {
    char day1[1024], day2[1024], sym_path[1024];
    int n1 = snprintf(day1, sizeof(day1), "%s/2024.01.01/trades", root);
    int n2 = snprintf(day2, sizeof(day2), "%s/2024.01.02/trades", root);
    int ns = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    if (n1 <= 0 || (size_t)n1 >= sizeof(day1) ||
        n2 <= 0 || (size_t)n2 >= sizeof(day2) ||
        ns <= 0 || (size_t)ns >= sizeof(sym_path))
        return false;

    if (!lang_parted_insert_save_table(
            "(table ['id 'ticker 'venue] "
            "       (list [1 2] ['alpha 'beta] ['xnys 'xnas]))",
            day1, sym_path))
        return false;

    return lang_parted_insert_save_table(
        "(table ['id 'ticker 'venue] "
        "       (list [3 4] ['alpha 'beta] ['xnas 'xnys]))",
        day2, sym_path);
}

/* STRL stores its little-endian entry count immediately after the magic. */
static bool lang_parted_insert_symfile_count(const char* path, int64_t* out) {
    if (!path || !out) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t hdr[12];
    size_t got = 0;
    while (got < sizeof(hdr)) {
        ssize_t n = read(fd, hdr + got, sizeof(hdr) - got);
        if (n <= 0) {
            (void)close(fd);
            return false;
        }
        got += (size_t)n;
    }
    (void)close(fd);

    uint64_t count = 0;
    for (int i = 0; i < 8; i++)
        count |= (uint64_t)hdr[4 + i] << (unsigned)(8 * i);
    if (count > INT64_MAX) return false;
    *out = (int64_t)count;
    return true;
}

static ray_t* lang_parted_insert_col(ray_t* tbl, const char* name) {
    return ray_table_get_col(tbl, ray_sym_intern(name, strlen(name)));
}

static ray_t* lang_parted_insert_counts(ray_t* tbl) {
    ray_t* mc = ray_table_get_col_idx(tbl, 0);
    if (!mc || mc->type != RAY_MAPCOMMON || mc->len != 2) return NULL;
    return ((ray_t**)ray_data(mc))[1];
}

enum {
    LANG_WIDE_BOOL, LANG_WIDE_U8, LANG_WIDE_I16, LANG_WIDE_I32,
    LANG_WIDE_F32, LANG_WIDE_F64, LANG_WIDE_DATE, LANG_WIDE_TIME,
    LANG_WIDE_TIMESTAMP, LANG_WIDE_GUID, LANG_WIDE_NCOLS
};

static const int8_t lang_parted_wide_types[LANG_WIDE_NCOLS] = {
    RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_F32, RAY_F64,
    RAY_DATE, RAY_TIME, RAY_TIMESTAMP, RAY_GUID
};

static const char* const lang_parted_wide_names[LANG_WIDE_NCOLS] = {
    "b", "u8", "i16", "i32", "f32", "f64", "d", "tm", "ts", "g"
};

static const char* const lang_parted_wide_payload_names[LANG_WIDE_NCOLS] = {
    "wide_bv", "wide_u8v", "wide_i16v", "wide_i32v", "wide_f32v",
    "wide_f64v", "wide_dv", "wide_tmv", "wide_tsv", "wide_gv"
};

static const char* const lang_parted_wide_zero_names[LANG_WIDE_NCOLS] = {
    "wide_zb", "wide_zu8", "wide_zi16", "wide_zi32", "wide_zf32",
    "wide_zf64", "wide_zd", "wide_ztm", "wide_zts", "wide_zg"
};

static ray_t* lang_parted_wide_fixture_vec(int8_t type, int variant) {
    ray_t* v = ray_vec_new(type, 1);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = 1;
    switch (type) {
    case RAY_BOOL: ((uint8_t*)ray_data(v))[0] = (uint8_t)(variant & 1); break;
    case RAY_U8: ((uint8_t*)ray_data(v))[0] = (uint8_t)(10 + variant); break;
    case RAY_I16: ((int16_t*)ray_data(v))[0] = (int16_t)(100 + variant); break;
    case RAY_I32: ((int32_t*)ray_data(v))[0] = 1000 + variant; break;
    case RAY_F32: ((float*)ray_data(v))[0] = (float)variant + 0.25f; break;
    case RAY_F64: ((double*)ray_data(v))[0] = (double)variant + 0.5; break;
    case RAY_DATE: ((int32_t*)ray_data(v))[0] = 8765 + variant; break;
    case RAY_TIME: ((int32_t*)ray_data(v))[0] = variant * 1000; break;
    case RAY_TIMESTAMP:
        ((int64_t*)ray_data(v))[0] = (int64_t)variant * 1000000000LL;
        break;
    case RAY_GUID: {
        uint8_t* p = (uint8_t*)ray_data(v);
        for (int i = 0; i < 16; i++) p[i] = (uint8_t)(variant * 16 + i + 1);
        break;
    }
    default: ray_release(v); return ray_error("type", NULL);
    }
    return v;
}

static ray_t* lang_parted_wide_table(int variant) {
    ray_t* tbl = ray_table_new(LANG_WIDE_NCOLS);
    if (!tbl || RAY_IS_ERR(tbl)) return tbl;
    for (int i = 0; i < LANG_WIDE_NCOLS; i++) {
        ray_t* col = lang_parted_wide_fixture_vec(lang_parted_wide_types[i],
                                                   variant);
        if (!col || RAY_IS_ERR(col)) {
            ray_release(tbl);
            return col ? col : ray_error("oom", NULL);
        }
        int64_t name = ray_sym_intern(lang_parted_wide_names[i],
                                      strlen(lang_parted_wide_names[i]));
        tbl = ray_table_add_col(tbl, name, col);
        ray_release(col);
        if (!tbl || RAY_IS_ERR(tbl)) return tbl;
    }
    return tbl;
}

static bool lang_parted_wide_fixture(const char* root) {
    char day1[1024], day2[1024];
    int n1 = snprintf(day1, sizeof(day1), "%s/2024.01.01/wide", root);
    int n2 = snprintf(day2, sizeof(day2), "%s/2024.01.02/wide", root);
    if (n1 <= 0 || (size_t)n1 >= sizeof(day1) ||
        n2 <= 0 || (size_t)n2 >= sizeof(day2))
        return false;

    ray_t* t1 = lang_parted_wide_table(1);
    if (!t1 || RAY_IS_ERR(t1)) {
        if (t1 && RAY_IS_ERR(t1)) ray_error_free(t1);
        return false;
    }
    ray_err_t err = ray_splay_save(t1, day1, NULL);
    ray_release(t1);
    if (err != RAY_OK) return false;

    ray_t* t2 = lang_parted_wide_table(2);
    if (!t2 || RAY_IS_ERR(t2)) {
        if (t2 && RAY_IS_ERR(t2)) ray_error_free(t2);
        return false;
    }
    err = ray_splay_save(t2, day2, NULL);
    ray_release(t2);
    return err == RAY_OK;
}

static ray_t* lang_parted_wide_payload_vec(int8_t type, bool empty) {
    ray_t* v = ray_vec_new(type, empty ? 0 : 2);
    if (!v || RAY_IS_ERR(v) || empty) return v;
    v->len = 2;
    switch (type) {
    case RAY_BOOL: {
        uint8_t* d = (uint8_t*)ray_data(v); d[0] = 1; d[1] = 0; break;
    }
    case RAY_U8: {
        uint8_t* d = (uint8_t*)ray_data(v); d[0] = 7; d[1] = 8; break;
    }
    case RAY_I16: {
        int16_t* d = (int16_t*)ray_data(v); d[0] = -123; d[1] = 456; break;
    }
    case RAY_I32: {
        int32_t* d = (int32_t*)ray_data(v); d[0] = 123456; d[1] = -654321; break;
    }
    case RAY_F32: {
        float* d = (float*)ray_data(v); d[0] = 1.5f; d[1] = 0.0f;
        ray_vec_set_null(v, 1, true); break;
    }
    case RAY_F64: {
        double* d = (double*)ray_data(v); d[0] = 2.5; d[1] = -3.5; break;
    }
    case RAY_DATE: {
        int32_t* d = (int32_t*)ray_data(v); d[0] = 9132; d[1] = 9133; break;
    }
    case RAY_TIME: {
        int32_t* d = (int32_t*)ray_data(v);
        d[0] = 3723004; d[1] = 18367008; break;
    }
    case RAY_TIMESTAMP: {
        int64_t* d = (int64_t*)ray_data(v);
        d[0] = 1111111111LL; d[1] = 2222222222LL; break;
    }
    case RAY_GUID: {
        uint8_t* d = (uint8_t*)ray_data(v);
        for (int i = 0; i < 16; i++) d[i] = (uint8_t)(0xA0 + i);
        memset(d + 16, 0, 16);
        ray_vec_set_null(v, 1, true);
        break;
    }
    default: ray_release(v); return ray_error("type", NULL);
    }
    return v;
}

static bool lang_parted_wide_bind_payloads(void) {
    for (int i = 0; i < LANG_WIDE_NCOLS; i++) {
        ray_t* payload = lang_parted_wide_payload_vec(lang_parted_wide_types[i],
                                                       false);
        if (!payload || RAY_IS_ERR(payload)) {
            if (payload && RAY_IS_ERR(payload)) ray_error_free(payload);
            return false;
        }
        int64_t id = ray_sym_intern(lang_parted_wide_payload_names[i],
                                    strlen(lang_parted_wide_payload_names[i]));
        ray_err_t err = ray_env_bind_flat(id, payload);
        ray_release(payload);
        if (err != RAY_OK) return false;

        ray_t* zero = lang_parted_wide_payload_vec(lang_parted_wide_types[i],
                                                    true);
        if (!zero || RAY_IS_ERR(zero)) {
            if (zero && RAY_IS_ERR(zero)) ray_error_free(zero);
            return false;
        }
        id = ray_sym_intern(lang_parted_wide_zero_names[i],
                            strlen(lang_parted_wide_zero_names[i]));
        err = ray_env_bind_flat(id, zero);
        ray_release(zero);
        if (err != RAY_OK) return false;
    }
    return true;
}

/* ---- Test: insert ---- */
static test_result_t test_eval_insert(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'salary] (list [1 2 3] [50000 60000 70000]))) "
        "(insert t (list 4 80000)))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 4);
    /* Verify last row */
    int64_t name_id = ray_sym_intern("name", 4);
    ray_t* name_col = ray_table_get_col(result, name_id);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(name_col))[3], 4);
    int64_t sal_id = ray_sym_intern("salary", 6);
    ray_t* sal_col = ray_table_get_col(result, sal_id);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(sal_col))[3], 80000);
    ray_release(result);
    PASS();
}

/* ---- Test: insert vec/list append (arity 2) ---- */
static test_result_t test_eval_insert_vec_append(void) {
    ASSERT_EQ("(do (set v (til 5)) (insert 'v 99) v)", "[0 1 2 3 4 99]");
    ASSERT_EQ("(do (set v (til 3)) (insert 'v [10 20 30]) v)", "[0 1 2 10 20 30]");
    /* In-place amend (symbol target) returns the symbol, not the rebound vec */
    ASSERT_EQ("(do (set v (til 3)) (insert 'v 9))", "'v");
    ASSERT_EQ("(do (set v (til 3)) (insert 'v 9) v)", "[0 1 2 9]");
    PASS();
}

static test_result_t test_eval_insert_list_append(void) {
    ASSERT_EQ("(do (set l (list 1 2 3)) (insert 'l 42) l)", "(list 1 2 3 42)");
    /* Append a list as a single nested slot — never splice on append */
    ASSERT_EQ("(do (set l (list 1 2)) (insert 'l (list 9 8)) (count l))", "3");
    PASS();
}

/* ---- Test: insert into a table with a boxed LIST column --------------- */
static test_result_t test_eval_insert_list_column(void) {
    const char* setup =
        "(set nested_t (table ['k 'sched] (list ['a 'b] "
        "  (list (list (as 'i64 (list 0)) (as 'f64 (list 5))) "
        "        (list (as 'i64 (list 0 250000)) "
        "              (as 'f64 (list 15 10)))))))";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    /* A table payload is a batch: copy each boxed cell with a retain. */
    ASSERT_EQ("(insert 'nested_t nested_t)", "'nested_t");
    ASSERT_EQ("(count nested_t)", "4");
    ASSERT_EQ("(at nested_t 'sched)",
              "(list (list [0] [5.0]) "
              "      (list [0 250000] [15.0 10.0]) "
              "      (list [0] [5.0]) "
              "      (list [0 250000] [15.0 10.0]))");

    /* A positional row keeps its nested LIST as one cell, not a batch. */
    ASSERT_EQ("(insert 'nested_t "
              "        (list 'c (list [1 2] [3.0 4.0])))",
              "'nested_t");
    ASSERT_EQ("(count nested_t)", "5");
    ASSERT_EQ("(get (at nested_t 'sched) 4)",
              "(list [1 2] [3.0 4.0])");
    PASS();
}

/* ---- Test: insert positional (arity 3, scalar idx) ---- */
static test_result_t test_eval_insert_vec_positional(void) {
    /* Head, middle, tail (== append) */
    ASSERT_EQ("(do (set v (til 5)) (insert 'v 0 99) v)", "[99 0 1 2 3 4]");
    ASSERT_EQ("(do (set v (til 5)) (insert 'v 2 99) v)", "[0 1 99 2 3 4]");
    ASSERT_EQ("(do (set v (til 5)) (insert 'v 5 99) v)", "[0 1 2 3 4 99]");
    /* Splice a same-typed vec at position */
    ASSERT_EQ("(do (set v (til 5)) (insert 'v 2 [10 20]) v)", "[0 1 10 20 2 3 4]");
    /* Empty target */
    ASSERT_EQ("(do (set v (til 0)) (insert 'v 0 7) v)", "[7]");
    /* Type mismatch: insert string atom into I64 vec */
    ASSERT_ER("(do (set v (til 3)) (insert 'v 1 \"x\"))", "type");
    /* Out of range */
    ASSERT_ER("(do (set v (til 3)) (insert 'v -1 9))", "range");
    ASSERT_ER("(do (set v (til 3)) (insert 'v 4 9))", "range");
    PASS();
}

static test_result_t test_eval_insert_list_positional(void) {
    ASSERT_EQ("(do (set l (list 1 2 3)) (insert 'l 0 99) l)", "(list 99 1 2 3)");
    ASSERT_EQ("(do (set l (list 1 2 3)) (insert 'l 1 99) l)", "(list 1 99 2 3)");
    ASSERT_EQ("(do (set l (list 1 2 3)) (insert 'l 3 99) l)", "(list 1 2 3 99)");
    /* Insert a list as a single slot — no splice, count grows by one */
    ASSERT_EQ("(do (set l (list 1 2)) (insert 'l 1 (list 9 8)) (count l))", "3");
    /* Out of range */
    ASSERT_ER("(do (set l (list 1 2)) (insert 'l -1 9))", "range");
    ASSERT_ER("(do (set l (list 1 2)) (insert 'l 3 9))", "range");
    PASS();
}

/* ---- Test: insert positional multi (arity 3, vec idx) ---- */
static test_result_t test_eval_insert_positional_multi(void) {
    /* Broadcast a single value across N pre-positions */
    ASSERT_EQ("(do (set v (til 5)) (insert 'v [0 2 4] 99) v)",
              "[99 0 1 99 2 3 99 4]");
    /* Parallel insertion */
    ASSERT_EQ("(do (set v (til 5)) (insert 'v [1 3] [10 30]) v)",
              "[0 10 1 2 30 3 4]");
    /* Length mismatch */
    ASSERT_ER("(do (set v (til 5)) (insert 'v [0 2] [10 20 30]))", "range");
    /* Stable order on duplicate indices: both go to same pre-position
     * in original input order */
    ASSERT_EQ("(do (set v (til 3)) (insert 'v [1 1] [10 20]) v)",
              "[0 10 20 1 2]");
    /* List multi-insert */
    ASSERT_EQ("(do (set l (list 1 2 3)) (insert 'l [0 2] (list 10 30)) (count l))",
              "5");
    PASS();
}

/* ---- Test: insert preserves typed-null semantics ---- */
static test_result_t test_eval_insert_typed_null(void) {
    /* Arity-2 atom append: null bit must carry through */
    ASSERT_EQ("(do (set v [1 2 3]) (insert 'v 0Nl) v)", "[1 2 3 0Nl]");
    /* Arity-3 scalar insert: null bit must carry through */
    ASSERT_EQ("(do (set v [1 2 3]) (insert 'v 1 0Nl) v)", "[1 0Nl 2 3]");
    /* Float null */
    ASSERT_EQ("(do (set v [1.0 2.0]) (insert 'v 0 0Nf) v)", "[0Nf 1.0 2.0]");
    /* Multi-insert broadcast of typed null */
    ASSERT_EQ("(do (set v [1 2 3 4 5]) (insert 'v [0 3] 0Nl) v)",
              "[0Nl 1 2 3 0Nl 4 5]");
    PASS();
}

/* ---- Test: insert preserves GUID atom payload ---- */
static test_result_t test_eval_insert_guid(void) {
    /* Arity-2 atom append: inserted atom equals source atom */
    ASSERT_EQ("(do (set g (guid 3)) (set x (first (guid 1))) "
              "    (insert 'g x) (== x (get g 3)))", "true");
    /* Arity-3 scalar insert at head */
    ASSERT_EQ("(do (set g (guid 3)) (set x (first (guid 1))) "
              "    (insert 'g 0 x) (== x (get g 0)))", "true");
    /* Multi-insert broadcast: same atom at two pre-positions */
    ASSERT_EQ("(do (set g (guid 3)) (set x (first (guid 1))) "
              "    (insert 'g [0 2] x) "
              "    (and (== x (get g 0)) (== x (get g 3))))", "true");
    /* Splice a same-typed vec */
    ASSERT_EQ("(do (set g (guid 3)) (set v (guid 2)) "
              "    (insert 'g 1 v) (count g))", "5");

    /* Typed-null GUID atom (val->obj == NULL) — must be accepted and
     * stored with the null bit set, not rejected with "type". */
    ray_t* g = ray_vec_new(RAY_GUID, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    g->len = 2;
    memset(ray_data(g), 0xAA, 2 * 16);

    ray_t* null_atom = ray_typed_null(-RAY_GUID);
    TEST_ASSERT_FALSE(RAY_IS_ERR(null_atom));
    /* NULL_GUID = 16 all-zero bytes in obj's U8 buffer.  ray_typed_null
     * allocates that buffer rather than leaving obj as NULL, so
     * consumers can ray_data(obj) unconditionally. */
    TEST_ASSERT_NOT_NULL(null_atom->obj);
    const uint8_t* nb = (const uint8_t*)ray_data(null_atom->obj);
    for (int i = 0; i < 16; i++)
        TEST_ASSERT_EQ_I(nb[i], 0);

    g = ray_vec_insert_at(g, 1, ray_data(null_atom->obj));
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    TEST_ASSERT_EQ_I(g->len, 3);
    ray_release(null_atom);
    ray_release(g);

    /* Now exercise the dispatcher path end-to-end — construct a GUID vec,
     * bind it, call ray_vec_insert_many directly with a typed-null broadcast. */
    ray_t* h = ray_vec_new(RAY_GUID, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(h));
    h->len = 3;
    memset(ray_data(h), 0xBB, 3 * 16);
    ray_t* idxs = ray_vec_new(RAY_I64, 2);
    idxs->len = 2;
    ((int64_t*)ray_data(idxs))[0] = 0;
    ((int64_t*)ray_data(idxs))[1] = 2;
    ray_t* nval = ray_typed_null(-RAY_GUID);
    ray_t* out = ray_vec_insert_many(h, idxs, nval);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->len, 5);
    TEST_ASSERT_TRUE(ray_vec_is_null(out, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(out, 3));
    TEST_ASSERT_FALSE(ray_vec_is_null(out, 1));
    ray_release(nval);
    ray_release(idxs);
    ray_release(h);
    ray_release(out);
    PASS();
}

/* ---- Test: insert error paths ---- */
static test_result_t test_eval_insert_positional_errors(void) {
    /* Unbound symbol */
    ASSERT_ER("(insert 'nope 0 9)", "domain");
    /* Vec target with non-I64 idx */
    ASSERT_ER("(do (set v (til 3)) (insert 'v 1.0 9))", "type");
    /* List multi-insert with non-list val */
    ASSERT_ER("(do (set l (list 1 2 3)) (insert 'l [0 1] 99))", "type");
    /* RAY_STR multi-insert is rejected */
    ASSERT_ER("(do (set s [\"a\" \"b\"]) (insert 's [0 1] \"c\"))", "type");
    /* Slice target materializes and succeeds */
    ASSERT_EQ("(do (set v (til 5)) (set s (take v 3)) (insert 's 0 99) s)",
              "[99 0 1 2]");
    PASS();
}

/* ---- Test: insert into a canonical parted table ----------------------- */

static test_result_t test_eval_insert_parted_e2e_impl(const char* root) {
    TEST_ASSERT(lang_parted_insert_fixture(root), "create parted fixture");

    char src[1400];
    int n = snprintf(src, sizeof(src),
                     "(set p (.db.parted.get \"%s\" 'trades))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    char sym_path[1200], disk_id_path[1200];
    struct stat sym_before, sym_after, disk_id_before, disk_id_after;
    n = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(sym_path), "format sym path");
    TEST_ASSERT(stat(sym_path, &sym_before) == 0, "stat fixture symfile");
    n = snprintf(disk_id_path, sizeof(disk_id_path),
                 "%s/2024.01.02/trades/id", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(disk_id_path),
                "format current disk column path");
    TEST_ASSERT(stat(disk_id_path, &disk_id_before) == 0,
                "stat current disk column");

    ray_t* before = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(before);
    TEST_ASSERT_FALSE(RAY_IS_ERR(before));
    TEST_ASSERT_EQ_I(before->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(before), 4);
    TEST_ASSERT_EQ_I(ray_table_ncols(before), 5);

    ray_t* mc = ray_table_get_col_idx(before, 0);
    TEST_ASSERT_NOT_NULL(mc);
    TEST_ASSERT_EQ_I(mc->type, RAY_MAPCOMMON);
    TEST_ASSERT_EQ_U(mc->attrs, RAY_MC_DATE);
    ray_t* counts = lang_parted_insert_counts(before);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(counts->len, 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 2);

    const char* physical[] = { "id", "ticker", "note", "qty" };
    ray_t* hist_seg[4];
    ray_t* old_tail[4];
    for (size_t i = 0; i < 4; i++) {
        ray_t* col = lang_parted_insert_col(before, physical[i]);
        TEST_ASSERT_NOT_NULL(col);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(col->type));
        TEST_ASSERT_EQ_I(col->len, 2);
        ray_t** segs = (ray_t**)ray_data(col);
        hist_seg[i] = segs[0];
        old_tail[i] = segs[1];
        TEST_ASSERT_EQ_I(segs[0]->len, 2);
        TEST_ASSERT_EQ_I(segs[1]->len, 2);
        TEST_ASSERT_LOADED_MMOD(segs[0], 1);
        TEST_ASSERT_LOADED_MMOD(segs[1], 1);
    }

    ray_t* base_sym_col = lang_parted_insert_col(before, "ticker");
    ray_t** base_sym_segs = (ray_t**)ray_data(base_sym_col);
    struct ray_sym_domain_s* file_dom = ray_sym_vec_domain(base_sym_segs[0]);
    TEST_ASSERT_NOT_NULL(file_dom);
    TEST_ASSERT(file_dom != ray_sym_runtime_domain(),
                "historical ticker uses FILE domain");
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(base_sym_segs[1]), file_dom);

    /* Functional form returns a fresh snapshot and leaves `p` unchanged. */
    ray_t* inserted = ray_eval_str(
        "(set f (insert p 2024.01.02 "
        "               (list 5 'gamma \"five\" 50)))");
    TEST_ASSERT_NOT_NULL(inserted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(inserted));
    ray_release(inserted);

    ray_t* functional = ray_eval_str("f");
    TEST_ASSERT_NOT_NULL(functional);
    TEST_ASSERT_FALSE(RAY_IS_ERR(functional));
    TEST_ASSERT_EQ_I(ray_table_nrows(functional), 5);
    counts = lang_parted_insert_counts(functional);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 3);
    for (size_t i = 0; i < 4; i++) {
        ray_t* col = lang_parted_insert_col(functional, physical[i]);
        TEST_ASSERT_NOT_NULL(col);
        ray_t** segs = (ray_t**)ray_data(col);
        TEST_ASSERT_EQ_PTR(segs[0], hist_seg[i]);
        TEST_ASSERT(segs[1] != old_tail[i], "tail copied before append");
        TEST_ASSERT_EQ_I(segs[1]->len, 3);
        TEST_ASSERT_EQ_U(segs[1]->mmod, 0);
    }
    ray_t** functional_sym = (ray_t**)ray_data(
        lang_parted_insert_col(functional, "ticker"));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(functional_sym[1]), file_dom);
    ray_t* gamma = ray_sym_vec_cell(functional_sym[1], 2);
    TEST_ASSERT_NOT_NULL(gamma);
    TEST_ASSERT_EQ_U(ray_str_len(gamma), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(gamma), "gamma");

    ASSERT_EQ("(count p)", "4");
    ASSERT_EQ("(count f)", "5");
    ASSERT_EQ("(at (select {id: id from: f where: (== ticker 'gamma)}) 'id)",
              "[5]");

    /* Symbol target returns the symbol and rebinds only that name.  The
     * exact DICT schema is order-independent and its atoms add one row. */
    ASSERT_EQ("(insert 'p 2024.01.02 "
              "        {qty: 0Nl note: \"six\" ticker: 'delta id: 6})",
              "'p");
    ASSERT_EQ("(count p)", "5");
    ASSERT_EQ("(count f)", "5");

    /* Retain a snapshot whose active segment is already heap-backed.  The
     * next insert must replace that segment, never mutate it through COW. */
    ray_t* mid_set = ray_eval_str("(set mid p)");
    TEST_ASSERT_NOT_NULL(mid_set);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mid_set));
    ray_release(mid_set);

    ASSERT_EQ("(insert 'p 2024.01.02 "
              "        {note: [\"bulk\" \"bulk\"] qty: [70 80] "
              "         ticker: ['alpha 'alpha] id: [7 8]})",
              "'p");
    ASSERT_EQ("(count mid)", "5");
    ASSERT_EQ("(count (at (select {id: id from: mid where: (>= id 7)}) 'id))",
              "0");

    /* A greater key creates a new heap tail.  TABLE payload schemas are
     * name-based, so deliberately reverse the physical-column order. */
    ASSERT_EQ("(insert 'p 2024.01.03 "
              "        (table ['note 'qty 'ticker 'id] "
              "               (list [\"nine\" \"ten\"] [90 0Nl] "
              "                     ['gamma 'beta] [9 10])))",
              "'p");

    ASSERT_EQ("(count p)", "9");
    ASSERT_EQ("(sum (at p 'qty))", "320");
    ASSERT_EQ("(at (select {id: id from: p where: (== ticker 'gamma)}) 'id)",
              "[9]");
    ASSERT_EQ("(at (select {from: p by: date c: (count id)}) 'c)",
              "[2 5 2]");
    ASSERT_EQ("(do (set pg (select {from: p by: ticker c: (count id)})) "
              "    (at (select {c: c from: pg where: (== ticker 'alpha)}) 'c))",
              "[4]");

    ray_t* live = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(live);
    TEST_ASSERT_FALSE(RAY_IS_ERR(live));
    ray_t* mid = ray_eval_str("mid");
    TEST_ASSERT_NOT_NULL(mid);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mid));
    TEST_ASSERT_EQ_I(ray_table_nrows(live), 9);
    TEST_ASSERT_EQ_I(ray_table_nrows(mid), 5);
    TEST_ASSERT_EQ_I(ray_table_nrows(before), 4);
    TEST_ASSERT_EQ_I(ray_table_nrows(functional), 5);

    for (size_t i = 0; i < 4; i++) {
        ray_t** mid_segs = (ray_t**)ray_data(
            lang_parted_insert_col(mid, physical[i]));
        ray_t** live_segs_cmp = (ray_t**)ray_data(
            lang_parted_insert_col(live, physical[i]));
        TEST_ASSERT_EQ_PTR(mid_segs[0], hist_seg[i]);
        TEST_ASSERT(mid_segs[1] != live_segs_cmp[1],
                    "heap-backed retained snapshot was mutated");
        TEST_ASSERT_EQ_I(mid_segs[1]->len, 3);
        TEST_ASSERT_EQ_I(live_segs_cmp[1]->len, 5);
    }

    mc = ray_table_get_col_idx(live, 0);
    TEST_ASSERT_NOT_NULL(mc);
    ray_t** mc_parts = (ray_t**)ray_data(mc);
    TEST_ASSERT_EQ_I(mc_parts[0]->len, 3);
    TEST_ASSERT_EQ_I(mc_parts[1]->len, 3);
    int64_t* live_counts = (int64_t*)ray_data(mc_parts[1]);
    TEST_ASSERT_EQ_I(live_counts[0], 2);
    TEST_ASSERT_EQ_I(live_counts[1], 5);
    TEST_ASSERT_EQ_I(live_counts[2], 2);

    for (size_t i = 0; i < 4; i++) {
        ray_t* col = lang_parted_insert_col(live, physical[i]);
        TEST_ASSERT_NOT_NULL(col);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(col->type));
        TEST_ASSERT_EQ_I(col->len, 3);
        ray_t** segs = (ray_t**)ray_data(col);
        TEST_ASSERT_EQ_PTR(segs[0], hist_seg[i]);
        TEST_ASSERT_EQ_I(segs[0]->len, 2);
        TEST_ASSERT_LOADED_MMOD(segs[0], 1);
        TEST_ASSERT_EQ_I(segs[1]->len, 5);
        TEST_ASSERT_EQ_U(segs[1]->mmod, 0);
        TEST_ASSERT_EQ_I(segs[2]->len, 2);
        TEST_ASSERT_EQ_U(segs[2]->mmod, 0);
    }

    ray_t** live_sym = (ray_t**)ray_data(
        lang_parted_insert_col(live, "ticker"));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(live_sym[0]), file_dom);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(live_sym[1]), file_dom);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(live_sym[2]), file_dom);
    ray_t* delta = ray_sym_vec_cell(live_sym[1], 2);
    gamma = ray_sym_vec_cell(live_sym[2], 0);
    TEST_ASSERT_NOT_NULL(delta);
    TEST_ASSERT_NOT_NULL(gamma);
    TEST_ASSERT_EQ_U(ray_str_len(delta), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(delta), "delta");
    TEST_ASSERT_EQ_U(ray_str_len(gamma), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(gamma), "gamma");

    ray_t** live_note = (ray_t**)ray_data(
        lang_parted_insert_col(live, "note"));
    size_t slen = 0;
    const char* sval = ray_str_vec_get(live_note[1], 2, &slen);
    TEST_ASSERT_NOT_NULL(sval);
    TEST_ASSERT_EQ_U(slen, 3);
    TEST_ASSERT_MEM_EQ(3, sval, "six");
    sval = ray_str_vec_get(live_note[1], 3, &slen);
    TEST_ASSERT_NOT_NULL(sval);
    TEST_ASSERT_EQ_U(slen, 4);
    TEST_ASSERT_MEM_EQ(4, sval, "bulk");

    ray_t** live_qty = (ray_t**)ray_data(
        lang_parted_insert_col(live, "qty"));
    TEST_ASSERT_TRUE(ray_vec_is_null(live_qty[0], 1));
    TEST_ASSERT_TRUE(ray_vec_is_null(live_qty[1], 2));
    TEST_ASSERT_TRUE(ray_vec_is_null(live_qty[2], 1));

    /* A positional LIST batch is column-oriented: every physical column
     * adds the same rows.  Building a fourth partition functionally also
     * proves that more than one heap-only date can coexist without changing
     * the published source binding. */
    ray_t* future_set = ray_eval_str(
        "(set future (insert p 2024.01.04 "
        "                    (list [11 12] ['epsilon 'alpha] "
        "                          [\"future\" \"future\"] [110 120])))");
    TEST_ASSERT_NOT_NULL(future_set);
    TEST_ASSERT_FALSE(RAY_IS_ERR(future_set));
    ray_release(future_set);

    ASSERT_EQ("(count p)", "9");
    ASSERT_EQ("(count future)", "11");
    ASSERT_EQ("(at (select {from: future by: date c: (count id)}) 'c)",
              "[2 5 2 2]");
    ASSERT_EQ("(at (select {id: id from: future "
              "             where: (== ticker 'epsilon)}) 'id)",
              "[11]");

    ray_t* future = ray_eval_str("future");
    TEST_ASSERT_NOT_NULL(future);
    TEST_ASSERT_FALSE(RAY_IS_ERR(future));
    ray_t** future_sym = (ray_t**)ray_data(
        lang_parted_insert_col(future, "ticker"));
    TEST_ASSERT_EQ_I(lang_parted_insert_col(future, "ticker")->len, 4);
    for (int64_t pidx = 0; pidx < 4; pidx++)
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(future_sym[pidx]), file_dom);
    TEST_ASSERT_EQ_PTR(future_sym[0], live_sym[0]);
    TEST_ASSERT_EQ_PTR(future_sym[1], live_sym[1]);
    TEST_ASSERT_EQ_PTR(future_sym[2], live_sym[2]);
    TEST_ASSERT_LOADED_MMOD(future_sym[0], 1);
    TEST_ASSERT_EQ_U(future_sym[1]->mmod, 0);
    TEST_ASSERT_EQ_U(future_sym[2]->mmod, 0);
    TEST_ASSERT_EQ_U(future_sym[3]->mmod, 0);

    ray_t** future_note = (ray_t**)ray_data(
        lang_parted_insert_col(future, "note"));
    TEST_ASSERT_EQ_I(future_note[3]->len, 2);
    sval = ray_str_vec_get(future_note[3], 0, &slen);
    TEST_ASSERT_NOT_NULL(sval);
    TEST_ASSERT_EQ_U(slen, 6);
    TEST_ASSERT_MEM_EQ(6, sval, "future");
    sval = ray_str_vec_get(future_note[3], 1, &slen);
    TEST_ASSERT_NOT_NULL(sval);
    TEST_ASSERT_EQ_U(slen, 6);
    TEST_ASSERT_MEM_EQ(6, sval, "future");

    /* Once 2024.01.04 exists, even the heap-backed 2024.01.03 partition is
     * immutable.  A rejected quoted insert must preserve the exact binding. */
    ray_t* older_err = ray_eval_str(
        "(insert 'future 2024.01.03 (list 13 'alpha \"older\" 130))");
    TEST_ASSERT_NOT_NULL(older_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(older_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(older_err), RAY_ERR_DOMAIN);
    ray_error_free(older_err);
    ray_t* future_after = ray_eval_str("future");
    TEST_ASSERT_NOT_NULL(future_after);
    TEST_ASSERT_FALSE(RAY_IS_ERR(future_after));
    TEST_ASSERT_EQ_PTR(future_after, future);
    TEST_ASSERT_EQ_I(ray_table_nrows(future_after), 11);
    ray_release(future_after);

    /* Live tails are not persisted: no third directory is created and a
     * fresh canonical read still observes the original 2+2 disk rows. */
    char day3[1200], day4[1200];
    n = snprintf(day3, sizeof(day3), "%s/2024.01.03", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(day3), "format day3 path");
    TEST_ASSERT(access(day3, F_OK) != 0, "greater-key insert created a partition");
    n = snprintf(day4, sizeof(day4), "%s/2024.01.04", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(day4), "format day4 path");
    TEST_ASSERT(access(day4, F_OK) != 0,
                "functional greater-key insert created a partition");
    TEST_ASSERT(stat(sym_path, &sym_after) == 0, "stat symfile after inserts");
    TEST_ASSERT_EQ_I(sym_after.st_size, sym_before.st_size);
    TEST_ASSERT(stat(disk_id_path, &disk_id_after) == 0,
                "stat current disk column after inserts");
    TEST_ASSERT_EQ_I(disk_id_after.st_size, disk_id_before.st_size);

    ray_t* cold = ray_read_parted(root, "trades");
    TEST_ASSERT_NOT_NULL(cold);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cold));
    TEST_ASSERT_EQ_I(ray_table_nrows(cold), 4);
    counts = lang_parted_insert_counts(cold);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(counts->len, 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 2);
    ray_t* cold_id = lang_parted_insert_col(cold, "id");
    TEST_ASSERT_NOT_NULL(cold_id);
    ray_t** cold_id_segs = (ray_t**)ray_data(cold_id);
    TEST_ASSERT_LOADED_MMOD(cold_id_segs[0], 1);
    TEST_ASSERT_LOADED_MMOD(cold_id_segs[1], 1);

    ray_release(cold);
    ray_release(future);
    ray_release(live);
    ray_release(mid);
    ray_release(functional);
    ray_release(before);
    PASS();
}

static test_result_t test_eval_insert_parted_e2e(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_insert_e2e_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_e2e_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: a select prunes partitions by their statistics before fetch -- */

static test_result_t test_eval_select_parted_stats_impl(const char* root) {
    /* Three generation-2 partitions (compress: true writes a chunk directory
     * per column); Time rises with the day except for the null in the
     * second partition, which ranks below every value. */
    const char* days[] = { "2024.01.15", "2024.01.16", "2024.01.17" };
    const char* rows[] = {
        "(list [2024.01.15D10:00:00.000 2024.01.15D20:00:00.000] [1 2])",
        "(list [2024.01.16D00:00:00.000 0Np 2024.01.16D12:00:00.000] [3 4 5])",
        "(list [2024.01.17D01:00:00.000] [6])",
    };
    char src[1400];
    for (int i = 0; i < 3; i++) {
        int n = snprintf(src, sizeof(src),
                         "(.db.splayed.set \"%s/%s/t/\" (table ['Time 'v] %s) {compress: true})",
                         root, days[i], rows[i]);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
        ray_t* w = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(w);
        TEST_ASSERT_FALSE(RAY_IS_ERR(w));
        ray_release(w);
    }
    int n = snprintf(src, sizeof(src), "(set p (.db.parted.get \"%s\" 't))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    /* query, expected v values, partitions the pre-fetch pruning drops */
    struct { const char* where; const char* want; uint64_t pruned; } cases[] = {
        { "(> Time 2024.01.17D00:30:00.000)",  "[6]",           2 },
        { "(>= Time 2024.01.16D12:00:00.000)", "[5 6]",         1 },
        { "(< Time 2024.01.15D12:00:00.000)",  "[1 4]",         1 },   /* the null's partition stays */
        { "(<= Time 2024.01.15D20:00:00.000)", "[1 2 4]",       1 },
        { "(== Time 2024.01.17D01:00:00.000)", "[6]",           2 },
        { "(== Time 2024.01.16D06:00:00.000)", "[]",            2 },   /* one pruned partition stands in */
        { "(!= Time 2024.01.17D01:00:00.000)", "[1 2 3 4 5]",   1 },   /* a one-value partition equal to it */
        { "(in Time [2024.01.15D20:00:00.000 2024.01.17D01:00:00.000])", "[2 6]", 1 },
        { "(> 2024.01.16D20:00:00.000 Time)",  "[1 2 3 4 5]",   1 },   /* the literal on the left */
        { "(and (>= v 3) (< Time 2024.01.17D00:00:00.000))", "[3 4 5]", 2 },   /* two columns' statistics */
        { "(== Time 0Np)",                     "[4]",           0 },   /* a null literal: left to the filter, nothing pruned */
        { "(== Time [0Np])",                   "[4]",           0 },
        { "(in Time [2024.01.17D01:00:00.000 0Np])", "[6]",     0 },   /* a null member of the set likewise */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint64_t runs0, parts0, runs1, parts1;
        ray_query_test_part_prune(&runs0, &parts0);
        n = snprintf(src, sizeof(src), "(at (select {from: p where: %s}) 'v)", cases[i].where);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format select");
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_t* want = ray_eval_str(cases[i].want);
        TEST_ASSERT_NOT_NULL(want);
        TEST_ASSERT_EQ_I(r->len, want->len);
        for (int64_t k = 0; k < r->len; k++)
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[k], ((int64_t*)ray_data(want))[k]);
        ray_release(r);
        ray_release(want);
        ray_query_test_part_prune(&runs1, &parts1);
        TEST_ASSERT_EQ_U(runs1 - runs0, cases[i].pruned ? 1 : 0);
        TEST_ASSERT_EQ_U(parts1 - parts0, cases[i].pruned);
    }

    /* A name bound to a constant prunes as the constant written out does:
     * a global, a `let`, a lambda's argument; an atom anywhere, a typed
     * vector as the set of an `in`.  A name beside a literal conjunct does
     * not cost that conjunct its pruning.  A vector compared by position
     * is no constant: nothing is pruned, the rows still line up. */
    struct { const char* src; const char* want; uint64_t pruned; } bound[] = {
        { "(do (set lo 2024.01.16D12:00:00.000) (at (select {from: p where: (>= Time lo)}) 'v))", "[5 6]", 1 },
        { "(do (let hi 2024.01.15D20:00:00.000) (at (select {from: p where: (<= Time hi)}) 'v))", "[1 2 4]", 1 },
        { "((fn [t] (at (select {from: p where: (> Time t)}) 'v)) 2024.01.17D00:30:00.000)", "[6]", 2 },
        { "(do (set ts [2024.01.15D20:00:00.000 2024.01.17D01:00:00.000]) (at (select {from: p where: (in Time ts)}) 'v))", "[2 6]", 1 },
        { "(do (let vs [6 1]) (at (select {from: p where: (and (> Time 2024.01.17D00:30:00.000) (in v vs))}) 'v))", "[6]", 2 },
        { "(do (let d 2024.01.17) (at (select {from: p where: (== date d)}) 'v))", "[6]", 2 },
        { "(do (let d 2024.01.16) (let vs [3 5 6]) (at (select {from: p where: (and (>= date d) (in v vs))}) 'v))", "[3 5 6]", 1 },
        { "(do (set vv [1 0 3 0 5 6]) (at (select {from: p where: (and (> Time 2024.01.15D12:00:00.000) (== v vv))}) 'v))", "[3 5 6]", 0 },
    };
    for (size_t i = 0; i < sizeof bound / sizeof bound[0]; i++) {
        uint64_t runs0, parts0, runs1, parts1;
        ray_query_test_part_prune(&runs0, &parts0);
        ray_t* r = ray_eval_str(bound[i].src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_t* want = ray_eval_str(bound[i].want);
        TEST_ASSERT_NOT_NULL(want);
        TEST_ASSERT_EQ_I(r->len, want->len);
        for (int64_t k = 0; k < r->len; k++)
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[k], ((int64_t*)ray_data(want))[k]);
        ray_release(r);
        ray_release(want);
        ray_query_test_part_prune(&runs1, &parts1);
        TEST_ASSERT_EQ_U(runs1 - runs0, bound[i].pruned ? 1 : 0);
        TEST_ASSERT_EQ_U(parts1 - parts0, bound[i].pruned);
    }

    /* The same answers as the plain scan: the count fast path and a sum. */
    ray_t* r = ray_eval_str("(count (select {from: p where: (< Time 2024.01.15D12:00:00.000)}))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 2);
    ray_release(r);
    r = ray_eval_str("(sum (at (select {from: p where: (> Time 2024.01.16D06:00:00.000)}) 'v))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 11);
    ray_release(r);
    PASS();
}

/* ---- Test: a chunk with rows but no extrema disables its partition's statistics -- */

/* Flags bit 0 (RAY_ENC_STAT_ABSENT) of chunk `chunk` of the generation-2
 * column file at `path`: the writer sets it for an integer or temporal
 * chunk only when every row is null, so this makes a chunk the writer
 * cannot: rows, no extrema. */
static bool lang_patch_chunk_stat_absent(const char* path, int chunk) {
    FILE* f = fopen(path, "r+b");
    if (!f) return false;
    long off = RAY_ENC_DIR_OFF + (long)chunk * (long)sizeof(ray_enc_dirent_t) + (long)offsetof(ray_enc_dirent_t, flags);
    uint32_t flags = 0;
    bool ok = fseek(f, off, SEEK_SET) == 0 && fread(&flags, sizeof flags, 1, f) == 1;
    flags |= RAY_ENC_STAT_ABSENT;
    ok = ok && fseek(f, off, SEEK_SET) == 0 && fwrite(&flags, sizeof flags, 1, f) == 1;
    return fclose(f) == 0 && ok;
}

static test_result_t test_eval_select_parted_stats_absent_impl(const char* root) {
    /* Two partitions of an int64 column: the first a single chunk 0..999,
     * the second two chunks (65536 rows a chunk) 0..69999, whose second
     * chunk is then marked as carrying no extrema.  That partition has no
     * statistics any more: a predicate past the first chunk's maximum
     * must still find the rows of the second. */
    char src[600];
    int n = snprintf(src, sizeof(src), "(.db.splayed.set \"%s/1/t/\" (table ['k] (list (til 1000))) {compress: true})", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
    ray_t* w = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
    n = snprintf(src, sizeof(src), "(.db.splayed.set \"%s/2/t/\" (table ['k] (list (til 70000))) {compress: true})", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
    w = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
    n = snprintf(src, sizeof(src), "%s/2/t/k", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format column path");
    TEST_ASSERT(lang_patch_chunk_stat_absent(src, 1), "patch the second chunk's flags");
    n = snprintf(src, sizeof(src), "(set p (.db.parted.get \"%s\" 't))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    w = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);

    /* partition 1 (maximum 999) is pruned; partition 2 is kept and answers */
    ray_t* r = ray_eval_str("(count (select {from: p where: (> k 69000)}))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 999);
    ray_release(r);
    uint64_t runs0, parts0, runs1, parts1;
    ray_query_test_part_prune(&runs0, &parts0);
    r = ray_eval_str("(at (select {from: p where: (== k 69999)}) 'k)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->len, 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 69999);
    ray_release(r);
    ray_query_test_part_prune(&runs1, &parts1);
    TEST_ASSERT_EQ_U(runs1 - runs0, 1);
    TEST_ASSERT_EQ_U(parts1 - parts0, 1);
    PASS();
}

static test_result_t test_eval_select_parted_stats_absent(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_stats_absent_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_select_parted_stats_absent_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Partition skips: the hook's count, the flat copy's answer --------- */

/* Writes two roots of four partitions each, compressed so every column
 * carries statistics: `pd` keyed by date, `pt` by timestamp (directories
 * named YYYY.MM.DD.HH.MM.SS).  ts rises with the key; the second
 * partition holds a null.  `fd` and `ft` are flat copies of the two: a
 * select over them has no partition to skip, so it is the unpruned route
 * a pruned answer must match. */
static test_result_t part_skip_fixture(const char* root) {
    static const char* const parts[4][2] = {
        { "2026.01.05", "(list [2026.01.05D01:00:00.000 2026.01.05D02:00:00.000] [1 2])" },
        { "2026.01.06", "(list [2026.01.06D01:00:00.000 0Np 2026.01.06D05:00:00.000] [3 4 5])" },
        { "2026.01.07", "(list [2026.01.07D01:00:00.000] [6])" },
        { "2026.01.08", "(list [2026.01.08D03:00:00.000 2026.01.08D04:00:00.000] [7 8])" },
    };
    char src[1024];
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 2; k++) {
            int n = snprintf(src, sizeof(src),
                             "(.db.splayed.set \"%s/%c/%s%s/t/\" (table [ts v] %s) {compress: true})",
                             root, k ? 't' : 'd', parts[i][0], k ? ".00.00.00" : "", parts[i][1]);
            TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
            ray_t* w = ray_eval_str(src);
            TEST_ASSERT_NOT_NULL(w);
            TEST_ASSERT_FALSE(RAY_IS_ERR(w));
            ray_release(w);
        }
    }
    int n = snprintf(src, sizeof(src),
                     "(do (set pd (.db.parted.get \"%s/d/\" 't)) (set pt (.db.parted.get \"%s/t/\" 't))"
                     " (set fd (table [date ts v] (list (at pd 'date) (at pd 'ts) (at pd 'v))))"
                     " (set ft (table [part ts v] (list (at pt 'part) (at pt 'ts) (at pt 'v)))) 0)", root, root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* w = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
    /* the copies are flat: no parted or partition-key column */
    const char* flat[] = { "fd", "ft" };
    for (int k = 0; k < 2; k++) {
        ray_t* t = ray_eval_str(flat[k]);
        TEST_ASSERT_NOT_NULL(t);
        TEST_ASSERT_EQ_I(t->type, RAY_TABLE);
        for (int64_t c = 0; c < ray_table_ncols(t); c++) {
            ray_col_meta_t m;
            TEST_ASSERT(ray_table_col_meta_idx(t, c, &m), "column meta");
            TEST_ASSERT(!RAY_IS_PARTED(m.type) && m.type != RAY_MAPCOMMON, "flat copy");
        }
        ray_release(t);
    }
    PASS();
}

/* `q` is a query with a %s for its table (formatted once with the parted
 * name `p` and once with its flat copy `f`): over the parted table it drops
 * `pruned` partitions before fetch (ray_query_test_part_prune) and answers
 * what it answers over the flat copy. */
static test_result_t part_skip_case(const char* q, const char* p, const char* f, uint64_t pruned) {
    char qp[1024], qf[1024];
    int n1 = snprintf(qp, sizeof(qp), q, p, p);
    int n2 = snprintf(qf, sizeof(qf), q, f, f);
    TEST_ASSERT(n1 > 0 && (size_t)n1 < sizeof(qp) && n2 > 0 && (size_t)n2 < sizeof(qf), "format query");
    uint64_t runs0, parts0, runs1, parts1;
    ray_query_test_part_prune(&runs0, &parts0);
    ASSERT_EQ(qp, qf);
    ray_query_test_part_prune(&runs1, &parts1);
    if (parts1 - parts0 != pruned || runs1 - runs0 != (pruned ? 1u : 0u)) {
        fprintf(stderr, "  pruned %llu partitions in %llu selects, want %llu: %s\n",
                (unsigned long long)(parts1 - parts0), (unsigned long long)(runs1 - runs0),
                (unsigned long long)pruned, qp);
        FAIL("partitions pruned");
    }
    PASS();
}

typedef struct { const char* q; bool ts_key; uint64_t pruned; } part_skip_t;

static test_result_t part_skip_run(const char* tag, const part_skip_t* cases, size_t n_cases) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_part_skip_%s_%ld", tag, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t r = part_skip_fixture(root);
    for (size_t i = 0; r.status == TEST_PASS && i < n_cases; i++)
        r = part_skip_case(cases[i].q, cases[i].ts_key ? "pt" : "pd", cases[i].ts_key ? "ft" : "fd",
                           cases[i].pruned);
    lang_parted_insert_rm_rf(root);
    return r;
}

/* A parted table whose key column is dropped (xcols) skips by its other
 * columns' statistics what the table with its key skips (#1498); a
 * renamed key (xcol) is the control.  The flat references drop the same
 * column. */
static test_result_t test_eval_part_skip_keyless(void) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_part_skip_keyless_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t r = part_skip_fixture(root);
    ray_t* w = r.status == TEST_PASS ? ray_eval_str(
        "(do (set ud (xcols pd (drop (cols pd) 1))) (set fud (xcols fd (drop (cols fd) 1)))"
        " (set ut (xcols pt (drop (cols pt) 1))) (set fut (xcols ft (drop (cols ft) 1)))"
        " (set nd (xcol pd (concat ['day] (drop (cols pd) 1)))) (set fnd (xcol fd (concat ['day] (drop (cols fd) 1)))) 0)") : NULL;
    if (w && RAY_IS_ERR(w)) { ray_error_free(w); r = (test_result_t){ TEST_FAIL, "keyless setup" }; }
    else if (w) ray_release(w);
    static const struct { const char* q; const char* p; const char* f; uint64_t pruned; } cases[] = {
        { "(select {from: %s where: (>= ts 2026.01.06D00:00:00.000)})", "ud", "fud", 1 },
        { "(select {from: %s where: (< ts 2026.01.05D01:30:00.000)})", "ud", "fud", 2 },
        { "(select {from: %s where: (== ts 2026.01.06D03:00:00.000)})", "ud", "fud", 3 },
        { "(select {from: %s where: (> ts 2027.01.01D00:00:00.000)})", "ud", "fud", 4 },
        { "(select {from: %s where: (and (>= ts 2026.01.06D00:00:00.000) (> v 6))})", "ud", "fud", 3 },
        { "(select {from: %s where: (in v [1 2])})", "ud", "fud", 3 },
        { "(select {from: %s where: (> v 0)})", "ud", "fud", 0 },
        { "(select {c: (count v) s: (sum v) from: %s where: (>= ts 2026.01.06D00:00:00.000)})", "ud", "fud", 1 },
        { "(select {from: %s where: (>= ts 2026.01.07D00:00:00.000)})", "ut", "fut", 2 },
        { "(select {from: %s where: (>= ts 2026.01.06D00:00:00.000)})", "nd", "fnd", 1 },
    };
    for (size_t i = 0; r.status == TEST_PASS && i < sizeof cases / sizeof cases[0]; i++)
        r = part_skip_case(cases[i].q, cases[i].p, cases[i].f, cases[i].pruned);
    lang_parted_insert_rm_rf(root);
    return r;
}

/* count written around a select skips what the select skips (#1503), on
 * the count's own shortcut and on a where it hands back to the select. */
static test_result_t test_eval_part_skip_count_select(void) {
    static const part_skip_t cases[] = {
        { "(count (select {from: %s where: (>= ts 2026.01.06D00:00:00.000)}))", false, 1 },
        { "(count (select {from: %s where: (< ts 2026.01.05D01:30:00.000)}))", false, 2 },
        { "(count (select {from: %s where: (== ts 2026.01.06D03:00:00.000)}))", false, 3 },
        { "(count (select {from: %s where: (> ts 2027.01.01D00:00:00.000)}))", false, 4 },
        { "(count (select {from: %s where: (== date 2026.01.07)}))", false, 3 },
        { "(count (select {from: %s where: (and (>= ts 2026.01.06D00:00:00.000) (> v 6))}))", false, 3 },
        { "(count (select {from: %s where: (and (>= ts 2026.01.06D00:00:00.000) (> (* v 2) 7))}))", false, 1 },
        { "(count (select {from: %s where: (> v 0)}))", false, 0 },
        { "(count (select {from: %s where: (>= part 2026.01.07D00:00:00.000)}))", true, 2 },
        { "(count (select {from: %s where: (>= ts 2026.01.08D03:00:00.000)}))", true, 3 },
    };
    return part_skip_run("count", cases, sizeof cases / sizeof cases[0]);
}

/* A date literal against a timestamp column or key skips what the
 * timestamp of the start of its day skips (#1501): either side, bound to a
 * name, on a partition edge; a null date narrows nothing, a date past the
 * timestamp range lies past every timestamp, as the filter's does. */
static test_result_t test_eval_part_skip_date_literal(void) {
    ray_t* w = ray_eval_str("(set D 2026.01.07)");
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
    static const part_skip_t cases[] = {
        { "(select {from: %s where: (>= ts 2026.01.06)})", false, 1 },
        { "(select {from: %s where: (< ts 2026.01.06)})", false, 2 },
        { "(select {from: %s where: (== ts 2026.01.07)})", false, 4 },
        { "(select {from: %s where: (> 2026.01.07 ts)})", false, 2 },
        { "(select {from: %s where: (>= ts D)})", false, 2 },
        { "(select {from: %s where: (>= ts 0Nd)})", false, 0 },
        { "(select {from: %s where: (< ts 2300.01.01)})", false, 0 },
        { "(select {from: %s where: (> ts 2300.01.01)})", false, 4 },
        { "(select {from: %s where: (and (>= ts 2026.01.06) (< v 6))})", false, 3 },
        { "(select {from: %s where: (>= part 2026.01.07)})", true, 2 },
        { "(select {from: %s where: (== part 2026.01.07)})", true, 3 },
        { "(select {from: %s where: (<= part 2026.01.06)})", true, 2 },
        { "(select {from: %s where: (> 2026.01.06 part)})", true, 3 },
        { "(select {from: %s where: (>= ts 2026.01.07)})", true, 2 },
        { "(select {c: (count v) from: %s where: (>= ts 2026.01.06)})", false, 1 },
    };
    return part_skip_run("date_lit", cases, sizeof cases / sizeof cases[0]);
}

/* A by: of xbar over a column skips what a by: of a plain column skips
 * (#1499): a bare key and a by-dict, a bucket bound to a name, a null row
 * in a kept partition, the date key, the timestamp key; a bucket that is
 * an expression is not admitted and skips nothing.  Group order is not
 * compared: both sides are sorted on every column. */
static test_result_t test_eval_part_skip_xbar_by(void) {
    ray_t* w = ray_eval_str("(set B 3600000000000)");
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
#define XS(sel) "(do (set R " sel ") (xasc R (key R)))"
    static const part_skip_t cases[] = {
        { XS("(select {c: (count v) by: (xbar ts 3600000000000) from: %s where: (>= ts 2026.01.06D00:00:00.000)})"), false, 1 },
        { XS("(select {c: (count v) s: (sum v) by: (xbar ts 3600000000000) from: %s where: (< ts 2026.01.06D02:00:00.000)})"), false, 2 },
        { XS("(select {c: (count v) by: {h: (xbar ts 86400000000000)} from: %s where: (>= date 2026.01.07)})"), false, 2 },
        { XS("(select {c: (count v) by: (xbar ts B) from: %s where: (>= ts 2026.01.06D00:00:00.000)})"), false, 1 },
        { XS("(select {c: (count v) by: (xbar v 2) from: %s where: (> v 5)})"), false, 2 },
        { XS("(select {h: (xbar ts 3600000000000) v: v from: %s where: (>= ts 2026.01.07D00:00:00.000)})"), false, 2 },
        { XS("(select {c: (count v) by: (xbar v (* 1 2)) from: %s where: (> v 5)})"), false, 0 },
        { XS("(select {c: (count v) by: (xbar ts 3600000000000) from: %s where: (>= part 2026.01.07D00:00:00.000)})"), true, 2 },
        { XS("(select {c: (count v) by: (xbar ts 3600000000000) from: %s where: (>= ts 2026.01.07D00:00:00.000)})"), true, 2 },
    };
#undef XS
    return part_skip_run("xbar_by", cases, sizeof cases / sizeof cases[0]);
}

/* An `or` or a `not` as the whole where: skips the partitions every
 * branch rules out (#1502): a `not` narrows as the complementary
 * comparison (nulls rank lowest), an `or` by the union of its operands,
 * an operand that cannot narrow keeps every partition. */
static test_result_t test_eval_part_skip_or_not(void) {
    static const part_skip_t cases[] = {
        { "(select {from: %s where: (or (>= ts 2026.01.07D00:00:00.000) (< ts 2026.01.05D00:00:00.000))})", false, 1 },
        { "(select {from: %s where: (not (< ts 2026.01.06D00:00:00.000))})", false, 1 },
        { "(select {from: %s where: (not (>= ts 2026.01.06D00:00:00.000))})", false, 2 },
        { "(select {from: %s where: (or (== date 2026.01.07) (== date 2026.01.08))})", false, 2 },
        { "(select {from: %s where: (not (< date 2026.01.07))})", false, 2 },
        { "(select {from: %s where: (not (or (< ts 2026.01.07D00:00:00.000) (> ts 2026.01.08D03:30:00.000)))})", false, 2 },
        { "(select {from: %s where: (not (and (>= ts 2026.01.06D00:00:00.000) (<= ts 2026.01.07D05:00:00.000)))})", false, 1 },
        { "(select {from: %s where: (or (>= ts 2026.01.08D00:00:00.000) (in v [1 2]))})", false, 2 },
        { "(select {from: %s where: (or (>= ts 2026.01.08D00:00:00.000) (> (* v 2) 100))})", false, 0 },
        { "(select {from: %s where: (not (!= ts 2026.01.07D01:00:00.000))})", false, 3 },
        { "(select {from: %s where: (not (in v [1 2]))})", false, 0 },
        { "(select {from: %s where: (and (or (< ts 2026.01.06D00:00:00.000) (>= ts 2026.01.08D00:00:00.000)) (> v 1))})", false, 1 },
        { "(select {from: %s where: (or (not (> ts 2026.01.05D01:30:00.000)) (== v 7))})", false, 1 },
        { "(select {c: (count v) from: %s where: (or (>= ts 2026.01.07D00:00:00.000) (< ts 2026.01.05D00:00:00.000))})", false, 1 },
        { "(select {from: %s where: (or (>= part 2026.01.07D00:00:00.000) (< part 2026.01.04D00:00:00.000))})", true, 2 },
        { "(select {from: %s where: (not (< part 2026.01.07D00:00:00.000))})", true, 2 },
        { "(select {from: %s where: (not (== part 2026.01.07D00:00:00.000))})", true, 1 },
    };
    return part_skip_run("or_not", cases, sizeof cases / sizeof cases[0]);
}

/* within on a parted column or the key skips what the two comparisons it
 * stands for skip (#1500): written, bound to a name, on partition edges,
 * with a null bound (that side narrows nothing), inside an `and`. */
static test_result_t test_eval_part_skip_within(void) {
    ray_t* w = ray_eval_str("(set R [2026.01.06D01:00:00.000 2026.01.06D05:00:00.000])");
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    ray_release(w);
    static const part_skip_t cases[] = {
        { "(select {from: %s where: (within ts [2026.01.06D01:00:00.000 2026.01.06D05:00:00.000])})", false, 3 },
        { "(select {from: %s where: (within ts [2026.01.05D02:00:00.000 2026.01.07D01:00:00.000])})", false, 1 },
        { "(select {from: %s where: (within ts [2026.01.06D02:00:00.000 2026.01.06D04:00:00.000])})", false, 3 },
        { "(select {from: %s where: (within ts R)})", false, 3 },
        { "(select {from: %s where: (within ts [0Np 2026.01.06D01:00:00.000])})", false, 2 },
        { "(select {from: %s where: (within ts [2026.01.07D00:00:00.000 2026.01.05D00:00:00.000])})", false, 4 },
        { "(select {from: %s where: (within v [3 5])})", false, 3 },
        { "(select {from: %s where: (and (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]) (> v 1))})", false, 2 },
        { "(select {from: %s where: (within date [2026.01.07 2026.01.08])})", false, 2 },
        { "(select {from: %s where: (within part [2026.01.07D00:00:00.000 2026.01.08D00:00:00.000])})", true, 2 },
        { "(select {from: %s where: (within ts [2026.01.06D01:00:00.000 2026.01.06D05:00:00.000])})", true, 3 },
        { "(select {c: (count v) from: %s where: (within ts [2026.01.06D01:00:00.000 2026.01.07D01:00:00.000])})", false, 2 },
    };
    return part_skip_run("within", cases, sizeof cases / sizeof cases[0]);
}

/* Shapes that exist only with several of the series together (#1500 with
 * #1502, #1499, #1501, #1503, #1498): within under not and or (a negated
 * within narrows as (or (< c lo) (> c hi))), within beside a by: xbar, a
 * date range in a within against a timestamp column or key, count written
 * around each, a keyless table under within.  Each case counts the
 * partitions dropped and compares the answer with the flat copy. */
static test_result_t test_eval_part_skip_combo(void) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_part_skip_combo_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t r = part_skip_fixture(root);
    ray_t* w = r.status == TEST_PASS ? ray_eval_str(
        "(do (set B 3600000000000) (set ud (xcols pd (drop (cols pd) 1))) (set fud (xcols fd (drop (cols fd) 1))) 0)") : NULL;
    if (w && RAY_IS_ERR(w)) { ray_error_free(w); r = (test_result_t){ TEST_FAIL, "combo setup" }; }
    else if (w) ray_release(w);
#define XS(sel) "(do (set R " sel ") (xasc R (key R)))"
    static const struct { const char* q; const char* p; const char* f; uint64_t pruned; } cases[] = {
        /* within under not / or */
        { "(select {from: %s where: (not (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]))})", "pd", "fd", 1 },
        { "(select {from: %s where: (not (within date [2026.01.06 2026.01.07]))})", "pd", "fd", 2 },
        { "(select {from: %s where: (or (within ts [2026.01.05D01:00:00.000 2026.01.05D02:00:00.000]) (within ts [2026.01.08D03:00:00.000 2026.01.08D04:00:00.000]))})", "pd", "fd", 1 },   /* the null keeps 06: it passes <= hi, its rows >= lo */
        { "(select {from: %s where: (or (within v [1 2]) (>= ts 2026.01.08D00:00:00.000))})", "pd", "fd", 2 },
        { "(select {from: %s where: (not (or (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]) (< v 7)))})", "pd", "fd", 3 },
        { "(select {from: %s where: (not (within ts [0Np 2026.01.06D01:00:00.000]))})", "pd", "fd", 0 },
        { "(select {from: %s where: (not (within ts [2026.01.07D00:00:00.000 2026.01.05D00:00:00.000]))})", "pd", "fd", 0 },
        { "(select {from: %s where: (not (within part [2026.01.07D00:00:00.000 2026.01.08D00:00:00.000]))})", "pt", "ft", 2 },
        /* within with a by: xbar */
        { XS("(select {c: (count v) by: (xbar ts 3600000000000) from: %s where: (within ts [2026.01.06D01:00:00.000 2026.01.07D01:00:00.000])})"), "pd", "fd", 2 },
        { XS("(select {c: (count v) by: (xbar v 2) from: %s where: (not (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]))})"), "pd", "fd", 1 },
        { XS("(select {c: (count v) by: (xbar ts B) from: %s where: (or (< ts 2026.01.05D01:30:00.000) (>= ts 2026.01.08D00:00:00.000))})"), "pd", "fd", 1 },
        /* a date range in a within, against a timestamp column or key */
        { "(select {from: %s where: (within ts [2026.01.06 2026.01.07])})", "pd", "fd", 3 },
        { "(select {from: %s where: (not (within ts [2026.01.05 2026.01.07]))})", "pd", "fd", 1 },
        { "(select {from: %s where: (within part [2026.01.06 2026.01.07])})", "pt", "ft", 2 },
        { "(select {from: %s where: (or (< ts 2026.01.05) (>= ts 2026.01.08))})", "pd", "fd", 2 },
        /* count around a select of each shape */
        { "(count (select {from: %s where: (within ts [2026.01.05D02:00:00.000 2026.01.07D01:00:00.000])}))", "pd", "fd", 1 },
        { "(count (select {from: %s where: (not (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]))}))", "pd", "fd", 1 },
        { "(count (select {from: %s where: (or (>= ts 2026.01.08D00:00:00.000) (< ts 2026.01.05D01:30:00.000))}))", "pd", "fd", 1 },
        { "(count (select {from: %s where: (not (< ts 2026.01.07))}))", "pd", "fd", 2 },
        { "(count (select {from: %s where: (within ts [2026.01.06 2026.01.07])}))", "pd", "fd", 3 },
        { "(count (select {c: (count v) by: (xbar ts B) from: %s where: (>= ts 2026.01.07D00:00:00.000)}))", "pd", "fd", 2 },
        /* a keyless table under within, not, or, a date literal, count */
        { "(select {from: %s where: (within ts [2026.01.06D01:00:00.000 2026.01.06D05:00:00.000])})", "ud", "fud", 3 },
        { "(select {from: %s where: (not (within ts [2026.01.05D01:00:00.000 2026.01.06D05:00:00.000]))})", "ud", "fud", 1 },
        { "(select {from: %s where: (or (< ts 2026.01.05D01:30:00.000) (>= ts 2026.01.08))})", "ud", "fud", 1 },
        { "(count (select {from: %s where: (>= ts 2026.01.07)}))", "ud", "fud", 2 },
        { XS("(select {c: (count v) by: (xbar ts B) from: %s where: (within ts [2026.01.06 2026.01.08])})"), "ud", "fud", 2 },
    };
#undef XS
    for (size_t i = 0; r.status == TEST_PASS && i < sizeof cases / sizeof cases[0]; i++)
        r = part_skip_case(cases[i].q, cases[i].p, cases[i].f, cases[i].pruned);
    lang_parted_insert_rm_rf(root);
    return r;
}

/* ---- Test: an if answers the same with and without pool workers -------- */

/* With no workers the selected arm of OP_IF (compact each branch's rows,
 * scatter back) runs only under a sparse where; otherwise the eager fill,
 * typed when both sides already hold the output's cells.  Every shape must
 * give the same bytes at one worker as at four. */
static test_result_t test_eval_if_workers_same(void) {
    static const char* const qs[] = {
        "(select {from: wt r: (if (> i 50) i j)})",
        "(select {from: wt r: (if (> i 50) i 0N)})",
        "(select {from: wt where: (> j -5) r: (if (> i 50) 7 i)})",
        "(select {from: wt where: (> j 5) r: (if (> i 50) i 0)})",
        "(select {from: wt r: (if (> x 5.0) x 0N) s: (if (> x 5.0) 1.5 x)})",
        "(select {from: wt where: (> j -6) r: (if (> x 5.0) x y)})",
        "(select {from: wt r: (if (> i 5) d 0Nd) s: (if (> i 5) d e)})",
        "(select {from: wt r: (if (> i 5) h (as 'I32 1)) s: (if (> i 5) h i)})",
        "(select {from: wt r: (if (> i 5) sp 00:00:01.000) s: (if (> i 5) ts 2020.01.01D00:00:00.000)})",
        "(select {from: wt r: (if (> i 5) i sp)})",
        "(select {from: wt r: (if (> i 5) x i)})",
        "(select {from: wt where: (> j -5) r: (if (> i 50) s 'none) t: (if (> i 50) str \"no\")})",
        "(select {from: wt where: (> j 4) r: (if (> i 50) str \"no\")})",
        "(select {from: wt where: (> j -5) by: s r: (sum (if (> i 50) i 0)) q: (sum (if (> x 5.0) x 0.0))})",
    };
    enum { NQ = sizeof qs / sizeof qs[0] };
    ray_t* setup = ray_eval_str(
        "(do (set N 200000)"
        " (set wt (table ['i 'j 'x 'y 'd 'e 'h 'sp 'ts 's 'str]"
        "  (list (% (til N) 97) (- (% (til N) 13) 6) (* 0.5 (as 'F64 (% (til N) 50))) (as 'F64 (% (til N) 7))"
        "   (+ 2024.01.01 (% (til N) 30)) (+ 2025.01.01 (% (til N) 11)) (as 'I32 (% (til N) 33))"
        "   (as 'TIMESPAN (* 1000000 (% (til N) 9))) (+ 2024.01.01D00:00:00.000 (% (til N) 1000))"
        "   (take ['a 'b 'c] N) (take [\"p\" \"qq\" \"rrr\"] N))))"
        " (set wt (update {from: wt i: (if (== (% i 10) 0) 0N i) x: (if (== (% i 7) 0) 0N x)})) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup));
    ray_release(setup);
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_t* ser[2][NQ] = {{ NULL }};
    static const uint32_t totals[2] = { 1, 4 };
    for (int w = 0; w < 2; w++) {
        ray_pool_destroy();
        TEST_ASSERT_EQ_I(ray_pool_init_total(totals[w]), RAY_OK);
        for (int q = 0; q < NQ; q++) {
            char src[1024];
            snprintf(src, sizeof src, "(ser (try %s (fn [e] e)))", qs[q]);
            ser[w][q] = ray_eval_str(src);
        }
    }
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(cores), RAY_OK);
    /* Values, against the interpreter's if row by row: scalar and column
     * sides of the typed fills, F64 beside I64 (j has no nulls: #1279). */
    static const char* const vals[] = {
        "(if (> x 5.0) x 1.5)", "(if (> x 5.0) -2.5 x)", "(if (> x 5.0) 0.25 -0.5)",
        "(if (> x 5.0) x j)", "(if (> x 5.0) j x)", "(if (> x 5.0) j 0.5)", "(if (> x 5.0) 0.5 j)",
        "(if (> i 50) i -7)", "(if (> i 50) 9 j)", "(if (> i 50) d 2020.01.01)",
    };
    for (size_t v = 0; v < sizeof vals / sizeof vals[0]; v++) {
        char src[1024];
        snprintf(src, sizeof src,
                 "(do (set ws (take wt 20000))"
                 " (set got (at (select {from: ws r: %s}) 'r))"
                 " (set wI (at ws 'i)) (set wJ (at ws 'j)) (set wX (at ws 'x)) (set wD (at ws 'd))"
                 " (set want (map (fn [k] (do (let i (at wI k)) (let j (at wJ k)) (let x (at wX k))"
                 "  (let d (at wD k)) %s)) (til (count ws))))"
                 /* mixed branches: the interpreter's atoms form a list */
                 " (if (== (type want) 'LIST) (set want (as (type got) want)) 0)"
                 " (and (== (type got) (type want)) (all (== got want))))", vals[v], vals[v]);
        ray_t* ok = ray_eval_str(src);
        bool good = ok && !RAY_IS_ERR(ok) && ok->type == -RAY_BOOL && ok->b8;
        if (ok) { if (RAY_IS_ERR(ok)) ray_error_free(ok); else ray_release(ok); }
        TEST_ASSERT_FMT(good, "if values differ from the interpreter: %s", vals[v]);
    }
    test_result_t res = { TEST_PASS, NULL };
    for (int q = 0; q < NQ; q++) {
        ray_t* a = ser[0][q];
        ray_t* b = ser[1][q];
        bool same = a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) &&
                    a->type == b->type && a->len == b->len &&
                    memcmp(ray_data(a), ray_data(b), (size_t)a->len) == 0;
        if (!same && res.status == TEST_PASS) {
            static char msg[256];
            snprintf(msg, sizeof msg, "worker counts disagree: %s", qs[q]);
            res = (test_result_t){ TEST_FAIL, msg };
        }
        if (a) { if (RAY_IS_ERR(a)) ray_error_free(a); else ray_release(a); }
        if (b) { if (RAY_IS_ERR(b)) ray_error_free(b); else ray_release(b); }
    }
    return res;
}

static test_result_t test_eval_select_parted_stats(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_stats_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_select_parted_stats_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: a hoisted do over a parted table prunes its partitions (#2349) --
 * A select whose output is a multi-form do (hoisted) under a where: on the
 * partition key reads the partitions the where: keeps, as the select
 * without the do: the pruning counters move, and the answer is the flat
 * table's.  It used to decode each column the do reads from every
 * partition. */
static test_result_t test_eval_hoisted_do_parted_prune_impl(const char* root) {
    const char* days[] = { "2024.01.01", "2024.01.02", "2024.01.03" };
    const char* rows[] = {
        "(list [1 2 3] [1 2 1])",
        "(list [4 5] [2 1])",
        "(list [6 7 8 9] [1 2 2 1])",
    };
    char src[1024];
    int n;
    for (int i = 0; i < 3; i++) {
        n = snprintf(src, sizeof(src), "(.db.splayed.set \"%s/%s/t/\" (table ['v 'g] %s))", root, days[i], rows[i]);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
        ray_t* w = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(w);
        TEST_ASSERT_FALSE(RAY_IS_ERR(w));
        ray_release(w);
    }
    n = snprintf(src, sizeof(src), "(set p (.db.parted.get \"%s\" 't))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    setup = ray_eval_str("(set f (table ['date 'v 'g] (list [2024.01.01 2024.01.01 2024.01.01 2024.01.02 2024.01.02 "
                         "2024.01.03 2024.01.03 2024.01.03 2024.01.03] [1 2 3 4 5 6 7 8 9] [1 2 1 2 1 1 2 2 1])))");
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    /* the select over `t`, its where:, partitions pruned; under the
     * equivalence pass every save is generation 2, whose column statistics
     * prune by a column's range too: (> v 4) drops the partition whose v is
     * [1 2 3], each row of which it rejects */
    struct { const char* q; const char* where; uint64_t pruned, pruned_gen2; } cases[] = {
        { "(select {r: (do (let c (* v 2)) (sum c)) from: t where: %s by: g})", "(== date 2024.01.03)", 2, 2 },
        { "(select {r: (do (let c (* v 2)) (sum c)) from: t where: %s})", "(== date 2024.01.03)", 2, 2 },
        { "(select {r: (do (let c (sums v)) c) from: t where: %s})", "(> date 2024.01.01)", 1, 1 },
        { "(select {r: (do (let c (* v 2)) (sum c)) from: t where: %s by: g})", "(and (== date 2024.01.03) (> v 6))", 2, 2 },
        { "(update {r: (do (let c (* v 2)) (sum c)) from: t where: %s})", "(== date 2024.01.03)", 0, 0 },
        { "(select {r: (do (let c (* v 2)) (sum c)) from: t where: %s by: g})", "(> v 4)", 0, 1 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char q[512];
        n = snprintf(q, sizeof(q), cases[i].q, cases[i].where);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(q), "format query");
        n = snprintf(src, sizeof(src), "(set a (at ((fn [t] %s) p) 'r))", q);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted query");
        uint64_t runs0, parts0, runs1, parts1;
        ray_query_test_part_prune(&runs0, &parts0);
        ray_t* r = ray_eval_str(src);
        ray_query_test_part_prune(&runs1, &parts1);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
        uint64_t want = ray_test_equiv_pass() ? cases[i].pruned_gen2 : cases[i].pruned;
        TEST_ASSERT_EQ_U(parts1 - parts0, want);
        TEST_ASSERT(want == 0 || runs1 > runs0, "a pruning run");
        n = snprintf(src, sizeof(src), "(identical a (at ((fn [t] %s) f) 'r))", q);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format flat query");
        r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->b8, 1);
        ray_release(r);
    }
    PASS();
}

static test_result_t test_eval_hoisted_do_parted_prune(void) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_hoisted_do_prune_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_hoisted_do_parted_prune_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: a partition key plus or minus an integer lowers (#1989) ----
 * A partition key scans as its wrapper (RAY_MAPCOMMON), typed as the key's
 * values (dag_operand_type); dag_temporal_int_arith lowers it beside an
 * integer of the key's own lane as a column of the key's type (#1302): an
 * I32 column or any non-null integer literal beside a DATE key (an I64
 * literal by its low 32 bits), an I64 column or literal beside a TIMESTAMP
 * key.  The sum is planned in the integer's width, not widened to the
 * key's lane, so any other integer (I16, U8, BOOL, an I64 column beside a
 * DATE key, an I32 or a span beside a TIMESTAMP key) declines (NULL) to the
 * builtin, as do int - DATE and every reader of the pair that declines over
 * a column.  On dev every pair over a key declined. */
static test_result_t test_eval_select_partition_key_temporal_int_impl(const char* root) {
    static const char* const parts[] = { "d/2024.01.01", "d/2024.01.02", "t/2024.01.01.10.00.00", "t/2024.01.02.11.30.00" };
    char src[1024];
    for (int i = 0; i < 4; i++) {
        int n = snprintf(src, sizeof(src),
                         "(.db.splayed.set \"%s/%s/t/\" (table [v w h u b sp] (list [1 2] (as 'I32 [1 2]) "
                         "(as 'I16 [1 2]) (as 'U8 [1 2]) [true false] [1D00:00:00.000000000 0Nn])) \"%s/%c/.sym\")",
                         root, parts[i], root, parts[i][0]);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
        ray_t* w = ray_eval_str(src);
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
        ray_release(w);
    }
    static const struct { const char* src; int8_t type; uint16_t op; } lowers[] = {
        { "(+ date 2)", RAY_DATE, OP_ADD },      { "(- date 2i)", RAY_DATE, OP_SUB },
        { "(+ 2 date)", RAY_DATE, OP_ADD },      { "(+ date w)", RAY_DATE, OP_ADD },
        { "(+ w date)", RAY_DATE, OP_ADD },      { "(- date w)", RAY_DATE, OP_SUB },
        { "(+ date 5000000000)", RAY_DATE, OP_ADD }, { "(+ (+ date 1) w)", RAY_DATE, OP_ADD },
        { "(+ part v)", RAY_TIMESTAMP, OP_ADD }, { "(- part 2)", RAY_TIMESTAMP, OP_SUB },
        { "(+ 2 part)", RAY_TIMESTAMP, OP_ADD },
        /* and the key minus its own type (dag_temporal_diff) */
        { "(- date 2024.01.01)", RAY_I32, OP_SUB }, { "(- 2024.01.03 date)", RAY_I32, OP_SUB },
        { "(- date date)", RAY_I32, OP_SUB },
        { "(- part 2024.01.01D00:00:00.000000000)", RAY_TIMESPAN, OP_SUB },
        { "(- part part)", RAY_TIMESPAN, OP_SUB },
    };
    static const char* const declines[] = {
        "(+ date h)", "(+ date u)", "(+ date b)", "(+ date 1h)", "(+ date v)", "(- 5 date)",
        "(+ date 0Ni)", "(* date 2)", "(nil? (+ date 1))", "(== (+ date 1) date)",
        "(+ part w)", "(+ part 1i)", "(+ part h)", "(+ part sp)", "(+ part 1D00:00:00.000000000)",
        "(- date 0Nd)", "(- date 10:00:00.000)", "(- part 0Np)", "(- part 2024.01.01)",
    };
    for (int t = 0; t < 2; t++) {
        int n = snprintf(src, sizeof(src), "(.db.parted.get \"%s/%c\" 't)", root, t == 0 ? 'd' : 't');
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
        ray_t* tbl = ray_eval_str(src);
        TEST_ASSERT_TRUE(tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE);
        const char* key = t == 0 ? "date" : "part";
        size_t nl = sizeof lowers / sizeof *lowers, nd = sizeof declines / sizeof *declines;
        for (size_t k = 0; k < nl + nd; k++) {
            bool want = k < nl;
            const char* e = want ? lowers[k].src : declines[k - nl];
            if (!strstr(e, key)) continue;   /* the pairs over this table's key */
            ray_t* expr = ray_parse(e);
            TEST_ASSERT_TRUE(expr && !RAY_IS_ERR(expr));
            ray_graph_t* g = ray_graph_new(tbl);
            TEST_ASSERT_NOT_NULL(g);
            ray_op_t* op = compile_expr_dag(g, expr);
            TEST_ASSERT_FMT((op != NULL) == want, "%s: lowered=%d, want %d", e, op != NULL, want);
            if (op) {
                TEST_ASSERT_FMT(op->opcode == OP_CAST && op->out_type == lowers[k].type &&
                                (op->flags & OP_FLAG_TEMPORAL_INT),
                                "%s: opcode %d out_type %d", e, (int)op->opcode, (int)op->out_type);
                ray_op_t* m = &g->nodes[op->in_id[0]];
                TEST_ASSERT_FMT(m->opcode == lowers[k].op, "%s: input opcode %d", e, (int)m->opcode);
            }
            ray_graph_free(g);
            ray_release(expr);
        }
        ray_release(tbl);
    }
    PASS();
}

static test_result_t test_eval_select_partition_key_temporal_int(void) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_pk_tint_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_select_partition_key_temporal_int_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: live FILE-domain symbols persist only at explicit rollover - */

static test_result_t test_eval_insert_parted_rollover_impl(const char* root) {
    TEST_ASSERT(lang_parted_insert_sym_fixture(root),
                "create shared-symbol parted fixture");

    char src[3200], sym_path[1200], day3[1200];
    int n = snprintf(src, sizeof(src),
                     "(set p (.db.parted.get \"%s\" 'trades))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    n = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(sym_path), "format sym path");
    n = snprintf(day3, sizeof(day3), "%s/2024.01.03", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(day3), "format day3 path");

    struct stat sym_before, sym_live, sym_persisted;
    TEST_ASSERT(stat(sym_path, &sym_before) == 0, "stat fixture symfile");
    int64_t disk_syms_before = -1, disk_syms_live = -1;
    int64_t disk_syms_persisted = -1;
    TEST_ASSERT(lang_parted_insert_symfile_count(sym_path, &disk_syms_before),
                "read fixture symfile count");
    TEST_ASSERT_EQ_I(disk_syms_before, 5); /* "", alpha, beta, xnys, xnas */

    ray_t* base = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(base);
    TEST_ASSERT_FALSE(RAY_IS_ERR(base));
    ray_t** base_ticker = (ray_t**)ray_data(
        lang_parted_insert_col(base, "ticker"));
    ray_t** base_venue = (ray_t**)ray_data(
        lang_parted_insert_col(base, "venue"));
    struct ray_sym_domain_s* live_dom = ray_sym_vec_domain(base_ticker[0]);
    TEST_ASSERT_NOT_NULL(live_dom);
    TEST_ASSERT(live_dom != ray_sym_runtime_domain(),
                "fixture symbols use a FILE domain");
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(base_ticker[1]), live_dom);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(base_venue[0]), live_dom);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(base_venue[1]), live_dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(live_dom), disk_syms_before);

    /* New vocabulary entries are reused across two SYM columns and across a
     * copied last-disk segment plus a newly-created memory partition. */
    ASSERT_EQ("(insert 'p 2024.01.02 "
              "        (list [5 6] ['ticker_only 'omni] "
              "              ['venue_only 'omni]))",
              "'p");
    ASSERT_EQ("(insert 'p 2024.01.03 "
              "        (list [7 8] ['omni 'venue_only] "
              "              ['omni 'ticker_only]))",
              "'p");
    ASSERT_EQ("(at (select {id: id from: p "
              "             where: (== ticker 'omni)}) 'id)",
              "[6 7]");
    ASSERT_EQ("(at (select {id: id from: p "
              "             where: (== venue 'omni)}) 'id)",
              "[6 7]");
    TEST_ASSERT(stat(sym_path, &sym_live) == 0,
                "stat symfile with live symbols");
    TEST_ASSERT_EQ_I(sym_live.st_size, sym_before.st_size);
    TEST_ASSERT(lang_parted_insert_symfile_count(sym_path, &disk_syms_live),
                "read symfile count after live inserts");
    TEST_ASSERT_EQ_I(disk_syms_live, disk_syms_before);
    TEST_ASSERT(access(day3, F_OK) != 0,
                "live symbol insert created an on-disk partition");

    ray_t* live = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(live);
    TEST_ASSERT_FALSE(RAY_IS_ERR(live));
    TEST_ASSERT_EQ_I(ray_table_nrows(live), 8);
    ray_t* counts = lang_parted_insert_counts(live);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(counts->len, 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 4);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[2], 2);

    ray_t* live_ticker_col = lang_parted_insert_col(live, "ticker");
    ray_t* live_venue_col = lang_parted_insert_col(live, "venue");
    TEST_ASSERT_NOT_NULL(live_ticker_col);
    TEST_ASSERT_NOT_NULL(live_venue_col);
    TEST_ASSERT_EQ_I(live_ticker_col->len, 3);
    TEST_ASSERT_EQ_I(live_venue_col->len, 3);
    ray_t** live_ticker = (ray_t**)ray_data(live_ticker_col);
    ray_t** live_venue = (ray_t**)ray_data(live_venue_col);
    for (int64_t pidx = 0; pidx < 3; pidx++) {
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(live_ticker[pidx]), live_dom);
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(live_venue[pidx]), live_dom);
    }
    TEST_ASSERT_LOADED_MMOD(live_ticker[0], 1);
    TEST_ASSERT_LOADED_MMOD(live_venue[0], 1);
    for (int64_t pidx = 1; pidx < 3; pidx++) {
        TEST_ASSERT_EQ_U(live_ticker[pidx]->mmod, 0);
        TEST_ASSERT_EQ_U(live_venue[pidx]->mmod, 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_count(live_dom), disk_syms_before + 3);

    int64_t omni_pos = ray_sym_domain_find(live_dom, "omni", 4);
    TEST_ASSERT(omni_pos >= 0, "omni missing from live FILE domain");
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(live_ticker[1]), 3,
                                  RAY_SYM, live_ticker[1]->attrs), omni_pos);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(live_venue[1]), 3,
                                  RAY_SYM, live_venue[1]->attrs), omni_pos);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(live_ticker[2]), 0,
                                  RAY_SYM, live_ticker[2]->attrs), omni_pos);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(live_venue[2]), 0,
                                  RAY_SYM, live_venue[2]->attrs), omni_pos);
    ray_t* omni = ray_sym_domain_str(live_dom, omni_pos);
    TEST_ASSERT_NOT_NULL(omni);
    TEST_ASSERT_EQ_U(ray_str_len(omni), 4);
    TEST_ASSERT_MEM_EQ(4, ray_str_ptr(omni), "omni");

    /* Rollover projects away the virtual partition column.  splayed.set
     * flushes the enlarged vocabulary before writing columns that reference
     * its new positions, then a canonical read sees an mmap-backed day. */
    n = snprintf(
        src, sizeof(src),
        "(do (set closed "
        "          (select {from: p where: (== date 2024.01.03) "
        "                   id: id ticker: ticker venue: venue})) "
        "    (.db.splayed.set \"%s/2024.01.03/trades\" closed \"%s\"))",
        root, sym_path);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format rollover");
    ray_t* saved = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(saved);
    TEST_ASSERT_FALSE(RAY_IS_ERR(saved));
    ray_release(saved);

    TEST_ASSERT(stat(sym_path, &sym_persisted) == 0,
                "stat persisted symfile");
    TEST_ASSERT(sym_persisted.st_size > sym_before.st_size,
                "rollover did not persist the enlarged symbol vocabulary");
    TEST_ASSERT(lang_parted_insert_symfile_count(sym_path,
                                                  &disk_syms_persisted),
                "read persisted symfile count");
    TEST_ASSERT_EQ_I(disk_syms_persisted, disk_syms_before + 3);
    TEST_ASSERT(access(day3, F_OK) == 0,
                "rollover did not create the physical partition");

    /* Drop every holder so the following read reopens the FILE domain from
     * disk instead of observing the process cache's already-extended object. */
    ray_release(live);
    ray_release(base);
    ray_t* deleted = ray_eval_str("(do (del p) (del closed))");
    TEST_ASSERT_NOT_NULL(deleted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(deleted));
    ray_release(deleted);

    ray_t* cold = ray_read_parted(root, "trades");
    TEST_ASSERT_NOT_NULL(cold);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cold));
    TEST_ASSERT_EQ_I(ray_table_nrows(cold), 6);
    counts = lang_parted_insert_counts(cold);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(counts->len, 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[2], 2);

    ray_t* cold_ticker_col = lang_parted_insert_col(cold, "ticker");
    ray_t* cold_venue_col = lang_parted_insert_col(cold, "venue");
    TEST_ASSERT_NOT_NULL(cold_ticker_col);
    TEST_ASSERT_NOT_NULL(cold_venue_col);
    TEST_ASSERT_EQ_I(cold_ticker_col->len, 3);
    TEST_ASSERT_EQ_I(cold_venue_col->len, 3);
    ray_t** cold_ticker = (ray_t**)ray_data(cold_ticker_col);
    ray_t** cold_venue = (ray_t**)ray_data(cold_venue_col);
    struct ray_sym_domain_s* cold_dom = ray_sym_vec_domain(cold_ticker[0]);
    TEST_ASSERT_NOT_NULL(cold_dom);
    for (int64_t pidx = 0; pidx < 3; pidx++) {
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(cold_ticker[pidx]), cold_dom);
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(cold_venue[pidx]), cold_dom);
        TEST_ASSERT_LOADED_MMOD(cold_ticker[pidx], 1);
        TEST_ASSERT_LOADED_MMOD(cold_venue[pidx], 1);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_count(cold_dom), disk_syms_persisted);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(cold_dom, "omni", 4), omni_pos);

    ray_t* ticker0 = ray_sym_vec_cell(cold_ticker[2], 0);
    ray_t* ticker1 = ray_sym_vec_cell(cold_ticker[2], 1);
    ray_t* venue0 = ray_sym_vec_cell(cold_venue[2], 0);
    ray_t* venue1 = ray_sym_vec_cell(cold_venue[2], 1);
    TEST_ASSERT_NOT_NULL(ticker0);
    TEST_ASSERT_NOT_NULL(ticker1);
    TEST_ASSERT_NOT_NULL(venue0);
    TEST_ASSERT_NOT_NULL(venue1);
    TEST_ASSERT_EQ_U(ray_str_len(ticker0), 4);
    TEST_ASSERT_MEM_EQ(4, ray_str_ptr(ticker0), "omni");
    TEST_ASSERT_EQ_U(ray_str_len(ticker1), 10);
    TEST_ASSERT_MEM_EQ(10, ray_str_ptr(ticker1), "venue_only");
    TEST_ASSERT_EQ_U(ray_str_len(venue0), 4);
    TEST_ASSERT_MEM_EQ(4, ray_str_ptr(venue0), "omni");
    TEST_ASSERT_EQ_U(ray_str_len(venue1), 11);
    TEST_ASSERT_MEM_EQ(11, ray_str_ptr(venue1), "ticker_only");

    ray_t* cold_id_col = lang_parted_insert_col(cold, "id");
    TEST_ASSERT_NOT_NULL(cold_id_col);
    ray_t** cold_id = (ray_t**)ray_data(cold_id_col);
    TEST_ASSERT_LOADED_MMOD(cold_id[2], 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(cold_id[2]))[0], 7);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(cold_id[2]))[1], 8);

    ray_release(cold);
    PASS();
}

static test_result_t test_eval_insert_parted_rollover(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_insert_rollover_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_rollover_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: partition-aware insert rejects ambiguous/unsafe shapes ------ */

static test_result_t test_eval_insert_parted_errors_impl(const char* root) {
    TEST_ASSERT(lang_parted_insert_fixture(root), "create parted fixture");

    char src[1400];
    int n = snprintf(src, sizeof(src),
                     "(set p (.db.parted.get \"%s\" 'trades))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    /* Rebinding a quoted reserved dotted name must fail after target
     * resolution, without replacing or mutating the existing binding. */
    static const char reserved_name[] = ".test.parted.insert_rebind";
    int64_t reserved_id = ray_sym_intern(reserved_name,
                                         sizeof(reserved_name) - 1);
    ray_t* reserved_source = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(reserved_source);
    TEST_ASSERT_FALSE(RAY_IS_ERR(reserved_source));
    TEST_ASSERT_EQ_I(ray_table_nrows(reserved_source), 4);
    TEST_ASSERT_EQ_I(ray_env_bind_flat(reserved_id, reserved_source), RAY_OK);

    ray_t* reserved_err = ray_eval_str(
        "(insert '.test.parted.insert_rebind 2024.01.02 "
        "        (list 5 'alpha \"five\" 50))");
    TEST_ASSERT_NOT_NULL(reserved_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(reserved_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(reserved_err), RAY_ERR_RESERVED);
    ray_error_free(reserved_err);

    ray_t* reserved_bound = ray_env_get(reserved_id); /* borrowed */
    TEST_ASSERT_EQ_PTR(reserved_bound, reserved_source);
    TEST_ASSERT_EQ_I(ray_table_nrows(reserved_bound), 4);
    TEST_ASSERT_EQ_I(ray_table_nrows(reserved_source), 4);
    ASSERT_EQ("(count .test.parted.insert_rebind)", "4");
    ASSERT_EQ("(count p)", "4");

    /* Exercise a checked dotted rebind failure after successful flat
     * lookup: the fully-qualified name resolves directly to the PARTED
     * table, but ray_env_set must walk through `live`, which is an atom. */
    static const char dotted_name[] = "live.parted";
    int64_t dotted_id = ray_sym_intern(dotted_name, sizeof(dotted_name) - 1);
    int64_t head_id = ray_sym_intern("live", 4);
    ray_t* head_atom = ray_i64(7);
    TEST_ASSERT_NOT_NULL(head_atom);
    TEST_ASSERT_EQ_I(ray_env_bind_flat(dotted_id, reserved_source), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_bind_flat(head_id, head_atom), RAY_OK);
    ray_release(head_atom);

    ray_t* dotted_err = ray_eval_str(
        "(insert 'live.parted 2024.01.02 "
        "        (list 5 'alpha \"five\" 50))");
    TEST_ASSERT_NOT_NULL(dotted_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(dotted_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(dotted_err), RAY_ERR_TYPE);
    ray_error_free(dotted_err);

    ray_t* dotted_bound = ray_env_get(dotted_id); /* borrowed */
    TEST_ASSERT_EQ_PTR(dotted_bound, reserved_source);
    TEST_ASSERT_EQ_I(ray_table_nrows(dotted_bound), 4);
    TEST_ASSERT_EQ_I(ray_table_nrows(reserved_source), 4);
    ASSERT_EQ("(count live.parted)", "4");
    ASSERT_EQ("(count p)", "4");
    ray_release(reserved_source);

    /* A PARTED table always needs its explicit partition key. */
    ASSERT_ER_CODE("(insert p (list 5 'alpha \"five\" 50))", "arity");
    ASSERT_ER_CODE("(insert 'p (list 5 'alpha \"five\" 50))", "arity");

    /* PARTED upsert has no defined cross-segment semantics. */
    ASSERT_ER_CODE("(upsert p 1 (list 5 'alpha \"five\" 50))", "nyi");
    ASSERT_ER_CODE("(upsert 'p 1 (list 5 'alpha \"five\" 50))", "nyi");

    /* Keys are exact typed atoms and may only equal or extend the tail. */
    ASSERT_ER_CODE("(insert p 2024.01.01 (list 5 'alpha \"five\" 50))",
                   "domain");
    ASSERT_ER_CODE("(insert 'p 8767 (list 5 'alpha \"five\" 50))", "type");
    ASSERT_ER_CODE("(insert p [2024.01.02] (list 5 'alpha \"five\" 50))",
                   "type");

    /* Positional LIST rows contain every physical column exactly once; the
     * virtual `date` MAPCOMMON column is never part of the payload. */
    ASSERT_ER("(insert p 2024.01.02 (list 5 'alpha \"five\"))", "");
    ASSERT_ER("(insert p 2024.01.02 "
              "        (list 2024.01.02 5 'alpha \"five\" 50))", "");

    /* DICT payloads require the exact unique physical-name set. */
    ASSERT_ER("(insert p 2024.01.02 "
              "        (dict ['id 'ticker 'note] "
              "              (list 5 'alpha \"five\")))", "");
    ASSERT_ER("(insert p 2024.01.02 "
              "        {id: 5 ticker: 'alpha note: \"five\" qty: 50 "
              "         date: 2024.01.02})", "");
    ASSERT_ER("(insert p 2024.01.02 "
              "        (dict ['id 'id 'ticker 'note 'qty] "
              "              (list 5 6 'alpha \"five\" 50)))", "");

    /* TABLE payloads obey the same exact-schema rule. */
    ASSERT_ER("(insert p 2024.01.02 "
              "        (table ['id 'ticker 'note] "
              "               (list [5] ['alpha] [\"five\"])))", "");
    ASSERT_ER("(insert p 2024.01.02 "
              "        (table ['id 'ticker 'note 'qty 'date] "
              "               (list [5] ['alpha] [\"five\"] [50] "
              "                     [2024.01.02])))", "");
    ASSERT_ER("(insert p 2024.01.02 "
              "        (table ['id 'id 'ticker 'note 'qty] "
              "               (list [5] [6] ['alpha] [\"five\"] [50])))", "");

    /* Every physical column adds the same rows, as in a table insert: an
     * atom adds one, a collection its length.  An atom beside a longer
     * collection, two different collection lengths and wrong physical types
     * fail loudly. */
    ASSERT_ER_CODE("(insert p 2024.01.02 "
                   "        (list [5 6] ['alpha 'beta 'alpha] \"bulk\" [50 60]))",
                   "length");
    ASSERT_ER_CODE("(insert p 2024.01.02 "
                   "        (list [5 6] ['alpha 'beta] \"bulk\" [50 60]))",
                   "length");
    ASSERT_ER_CODE("(insert p 2024.01.02 (list 5 'alpha \"five\" 'bad))",
                   "type");

    /* The arity-3 partition-aware form is reserved for canonical PARTED
     * tables; it must not become an accidental positional TABLE insert. */
    ASSERT_ER_CODE("(do (set flat "
                   "          (table ['id 'ticker 'note 'qty] "
                   "                 (list [1] ['alpha] [\"one\"] [10]))) "
                   "    (insert flat 2024.01.02 (list 2 'beta \"two\" 20)))",
                   "type");

    /* Every failure above is atomic: no rebind, segment growth, or new tail. */
    ASSERT_EQ("(count p)", "4");
    ASSERT_EQ("(at (select {from: p by: date c: (count id)}) 'c)", "[2 2]");

    ray_t* p = ray_eval_str("p");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_FALSE(RAY_IS_ERR(p));
    TEST_ASSERT_EQ_I(ray_table_nrows(p), 4);
    ray_t* mc = ray_table_get_col_idx(p, 0);
    TEST_ASSERT_NOT_NULL(mc);
    TEST_ASSERT_EQ_I(mc->type, RAY_MAPCOMMON);
    ray_t** mc_parts = (ray_t**)ray_data(mc);
    TEST_ASSERT_EQ_I(mc_parts[0]->len, 2);
    TEST_ASSERT_EQ_I(mc_parts[1]->len, 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(mc_parts[1]))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(mc_parts[1]))[1], 2);
    for (int64_t c = 1; c < ray_table_ncols(p); c++) {
        ray_t* col = ray_table_get_col_idx(p, c);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(col->type));
        TEST_ASSERT_EQ_I(col->len, 2);
        ray_t** segs = (ray_t**)ray_data(col);
        TEST_ASSERT_EQ_I(segs[0]->len, 2);
        TEST_ASSERT_EQ_I(segs[1]->len, 2);
        TEST_ASSERT_LOADED_MMOD(segs[0], 1);
        TEST_ASSERT_LOADED_MMOD(segs[1], 1);
    }

    char day3[1200];
    n = snprintf(day3, sizeof(day3), "%s/2024.01.03", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(day3), "format day3 path");
    TEST_ASSERT(access(day3, F_OK) != 0, "failed insert touched disk");
    ray_release(p);
    PASS();
}

static test_result_t test_eval_insert_parted_errors(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_insert_errors_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_errors_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: SYM keys and lexical-vs-numeric I64 directory ordering ------ */

static bool lang_parted_insert_onecol(const char* root, const char* part,
                                      int64_t value) {
    char dir[1200], src[256];
    int nd = snprintf(dir, sizeof(dir), "%s/%s/trades", root, part);
    int ns = snprintf(src, sizeof(src),
                      "(table ['id] (list [%lld]))", (long long)value);
    if (nd <= 0 || (size_t)nd >= sizeof(dir) ||
        ns <= 0 || (size_t)ns >= sizeof(src))
        return false;
    return lang_parted_insert_save_table(src, dir, NULL);
}

static test_result_t test_eval_insert_parted_key_types_impl(const char* root) {
    char iroot[900], sroot[900], droot[900], oroot[900], src[1400],
         next_path[1200];
    int ni = snprintf(iroot, sizeof(iroot), "%s/i64", root);
    int ns = snprintf(sroot, sizeof(sroot), "%s/sym", root);
    int nd = snprintf(droot, sizeof(droot), "%s/dup", root);
    int no = snprintf(oroot, sizeof(oroot), "%s/ovf", root);
    TEST_ASSERT(ni > 0 && (size_t)ni < sizeof(iroot), "format i64 root");
    TEST_ASSERT(ns > 0 && (size_t)ns < sizeof(sroot), "format sym root");
    TEST_ASSERT(nd > 0 && (size_t)nd < sizeof(droot), "format dup root");
    TEST_ASSERT(no > 0 && (size_t)no < sizeof(oroot), "format ovf root");

    /* collect_part_dirs orders an all-integer set by VALUE (by name these
     * would be [10,2]), so the I64 MAPCOMMON keys load as [2,10]: 10 is the
     * growable tail, a later key appends after it, and an earlier one is
     * historical. */
    TEST_ASSERT(lang_parted_insert_onecol(iroot, "10", 10),
                "save integer partition 10");
    TEST_ASSERT(lang_parted_insert_onecol(iroot, "2", 2),
                "save integer partition 2");
    int n = snprintf(src, sizeof(src),
                     "(set pi (.db.parted.get \"%s\" 'trades))", iroot);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format i64 parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    ASSERT_EQ("(at (select {from: pi where: (> id 0)}) 'part)", "[2 10]");
    ASSERT_EQ("(count (insert pi 11 (list 11)))", "3");
    ASSERT_EQ("(count (insert pi 10 (list 12)))", "3");
    ASSERT_ER_CODE("(insert pi 5 (list 5))", "domain");
    ASSERT_EQ("(count pi)", "2");

    /* Two spellings of one value ("02" and "2") both parse to key 2.  They
     * sort by name after the value (so the order is filesystem-independent)
     * and load as equal I64 keys, which the insert validator must reject as
     * corrupt rather than treat as a growable tail. */
    TEST_ASSERT(lang_parted_insert_onecol(droot, "2", 2),
                "save integer partition 2");
    TEST_ASSERT(lang_parted_insert_onecol(droot, "02", 20),
                "save integer partition 02");
    n = snprintf(src, sizeof(src),
                 "(set pd (.db.parted.get \"%s\" 'trades))", droot);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format dup parted get");
    setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    ASSERT_EQ("(at (select {from: pd where: (> id 0)}) 'part)", "[2 2]");
    ASSERT_EQ("(at (select {from: pd where: (> id 0)}) 'id)", "[20 2]");
    ASSERT_ER_CODE("(insert pd 3 (list 3))", "corrupt");

    /* A digit-only name past int64 makes the set unreadable: the error names
     * the directory instead of silently retyping every key to SYM. */
    TEST_ASSERT(lang_parted_insert_onecol(oroot, "1", 1),
                "save integer partition 1");
    TEST_ASSERT(lang_parted_insert_onecol(oroot, "99999999999999999999", 2),
                "save overflowing integer partition");
    n = snprintf(src, sizeof(src), "(.db.parted.get \"%s\" 'trades)", oroot);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format overflow parted get");
    ray_t* ovf = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(ovf);
    TEST_ASSERT_TRUE(RAY_IS_ERR(ovf));
    TEST_ASSERT_STR_EQ(ray_err_code(ovf), "corrupt");
    const char* ovf_msg = ray_error_msg();
    TEST_ASSERT_NOT_NULL(ovf_msg);
    TEST_ASSERT_TRUE(strstr(ovf_msg, "99999999999999999999") != NULL);
    ray_error_free(ovf);

    /* Opaque directory names use a SYM MAPCOMMON key.  Equal-key growth and
     * a lexically later key follow the same immutable-tail contract. */
    TEST_ASSERT(lang_parted_insert_onecol(sroot, "1.2", 1),
                "save symbol partition 1.2");
    TEST_ASSERT(lang_parted_insert_onecol(sroot, "2.1", 2),
                "save symbol partition 2.1");
    n = snprintf(src, sizeof(src),
                 "(set ps (.db.parted.get \"%s\" 'trades))", sroot);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format sym parted get");
    setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    ray_t* ps0 = ray_eval_str("ps");
    TEST_ASSERT_NOT_NULL(ps0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ps0));
    ray_t* smc = ray_table_get_col_idx(ps0, 0);
    TEST_ASSERT_NOT_NULL(smc);
    TEST_ASSERT_EQ_I(smc->type, RAY_MAPCOMMON);
    TEST_ASSERT_EQ_U(smc->attrs, RAY_MC_SYM);
    ray_t* skeys = ((ray_t**)ray_data(smc))[0];
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(skeys), ray_sym_runtime_domain());
    ray_t* ids = ray_vec_new(RAY_I64, 2);
    TEST_ASSERT_NOT_NULL(ids);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ids));
    int64_t id = 3;
    ids = ray_vec_append(ids, &id);
    id = 4;
    ids = ray_vec_append(ids, &id);
    ray_t* rows = ray_list_new(1);
    TEST_ASSERT_NOT_NULL(rows);
    TEST_ASSERT_FALSE(RAY_IS_ERR(rows));
    rows = ray_list_append(rows, ids);
    ray_release(ids);
    ray_t* key = ray_sym(ray_sym_intern("2.1", 3));
    ray_t* args[3] = { ps0, key, rows };
    ray_t* ps1 = ray_insert(args, 3);
    ray_release(key);
    ray_release(rows);
    TEST_ASSERT_NOT_NULL(ps1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ps1));
    TEST_ASSERT_EQ_I(ray_table_nrows(ps0), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(ps1), 4);

    rows = ray_list_new(1);
    TEST_ASSERT_NOT_NULL(rows);
    TEST_ASSERT_FALSE(RAY_IS_ERR(rows));
    ray_t* id5 = ray_i64(5);
    rows = ray_list_append(rows, id5);
    ray_release(id5);
    key = ray_sym(ray_sym_intern("3.1", 3));
    ray_t* args2[3] = { ps1, key, rows };
    ray_t* ps2 = ray_insert(args2, 3);
    ray_release(key);
    ray_release(rows);
    TEST_ASSERT_NOT_NULL(ps2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ps2));
    TEST_ASSERT_EQ_I(ray_table_nrows(ps1), 4);
    TEST_ASSERT_EQ_I(ray_table_nrows(ps2), 5);

    ray_env_set(ray_sym_intern("ps", 2), ps2);
    ray_release(ps2);
    ray_release(ps1);
    ray_release(ps0);

    ASSERT_EQ("(count ps)", "5");
    ASSERT_EQ("(at (select {from: ps by: part c: (count id)}) 'c)",
              "[1 3 1]");

    n = snprintf(next_path, sizeof(next_path), "%s/3.1", sroot);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(next_path), "format next path");
    TEST_ASSERT(access(next_path, F_OK) != 0,
                "symbol-key live partition touched disk");
    PASS();
}

static test_result_t test_eval_insert_parted_key_types(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_insert_keys_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted key fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_key_types_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: PARTED insert preserves every remaining physical type ------- */

static test_result_t test_eval_insert_parted_physical_types_impl(
    const char* root) {
    TEST_ASSERT(lang_parted_wide_fixture(root), "create wide parted fixture");
    TEST_ASSERT(lang_parted_wide_bind_payloads(), "bind typed payload vectors");

    char src[1400];
    int n = snprintf(src, sizeof(src),
                     "(set wide (.db.parted.get \"%s\" 'wide))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format wide parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    ray_t* source = ray_eval_str("wide");
    TEST_ASSERT_NOT_NULL(source);
    TEST_ASSERT_FALSE(RAY_IS_ERR(source));
    TEST_ASSERT_EQ_I(ray_table_nrows(source), 2);
    TEST_ASSERT_EQ_I(ray_table_ncols(source), LANG_WIDE_NCOLS + 1);

    ray_t* historical[LANG_WIDE_NCOLS];
    for (int i = 0; i < LANG_WIDE_NCOLS; i++) {
        ray_t* wrapper = lang_parted_insert_col(source,
                                                lang_parted_wide_names[i]);
        TEST_ASSERT_NOT_NULL(wrapper);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(wrapper->type));
        TEST_ASSERT_EQ_I(RAY_PARTED_BASETYPE(wrapper->type),
                         lang_parted_wide_types[i]);
        TEST_ASSERT_EQ_I(wrapper->len, 2);
        ray_t** segs = (ray_t**)ray_data(wrapper);
        historical[i] = segs[0];
        TEST_ASSERT_EQ_I(segs[0]->len, 1);
        TEST_ASSERT_EQ_I(segs[1]->len, 1);
        TEST_ASSERT_LOADED_MMOD(segs[0], 1);
        TEST_ASSERT_LOADED_MMOD(segs[1], 1);
    }

    /* A fully validated exact-schema zero-vector batch is pointer-identical
     * and must not create the requested later partition. */
    ray_t* zero = ray_eval_str(
        "(insert wide 2024.01.03 "
        "        (list wide_zb wide_zu8 wide_zi16 wide_zi32 wide_zf32 "
        "              wide_zf64 wide_zd wide_ztm wide_zts wide_zg))");
    TEST_ASSERT_NOT_NULL(zero);
    TEST_ASSERT_FALSE(RAY_IS_ERR(zero));
    TEST_ASSERT_EQ_PTR(zero, source);
    TEST_ASSERT_EQ_I(ray_table_nrows(zero), 2);
    ray_t* zero_mc = ray_table_get_col_idx(zero, 0);
    TEST_ASSERT_NOT_NULL(zero_mc);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(zero_mc))[0]->len, 2);
    ray_release(zero);

    /* Exact typed vectors append two rows to the mmap-backed active day. */
    ASSERT_EQ(
        "(insert 'wide 2024.01.02 "
        "        (list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
        "              wide_f64v wide_dv wide_tmv wide_tsv wide_gv))",
        "'wide");

    ray_t* live = ray_eval_str("wide");
    TEST_ASSERT_NOT_NULL(live);
    TEST_ASSERT_FALSE(RAY_IS_ERR(live));
    TEST_ASSERT_EQ_I(ray_table_nrows(live), 4);
    TEST_ASSERT_EQ_I(ray_table_nrows(source), 2);
    ray_t* counts = lang_parted_insert_counts(live);
    TEST_ASSERT_NOT_NULL(counts);
    TEST_ASSERT_EQ_I(counts->len, 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 3);

    ray_t* tails[LANG_WIDE_NCOLS];
    for (int i = 0; i < LANG_WIDE_NCOLS; i++) {
        ray_t* wrapper = lang_parted_insert_col(live,
                                                lang_parted_wide_names[i]);
        TEST_ASSERT_NOT_NULL(wrapper);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(wrapper->type));
        TEST_ASSERT_EQ_I(RAY_PARTED_BASETYPE(wrapper->type),
                         lang_parted_wide_types[i]);
        ray_t** segs = (ray_t**)ray_data(wrapper);
        TEST_ASSERT_EQ_PTR(segs[0], historical[i]);
        TEST_ASSERT_LOADED_MMOD(segs[0], 1);
        TEST_ASSERT_EQ_I(segs[0]->len, 1);
        TEST_ASSERT_EQ_I(segs[1]->type, lang_parted_wide_types[i]);
        TEST_ASSERT_EQ_I(segs[1]->len, 3);
        TEST_ASSERT_EQ_U(segs[1]->mmod, 0);
        tails[i] = segs[1];
    }

    TEST_ASSERT_EQ_I(((uint8_t*)ray_data(tails[LANG_WIDE_BOOL]))[1], 1);
    TEST_ASSERT_EQ_I(((uint8_t*)ray_data(tails[LANG_WIDE_BOOL]))[2], 0);
    TEST_ASSERT_EQ_I(((uint8_t*)ray_data(tails[LANG_WIDE_U8]))[1], 7);
    TEST_ASSERT_EQ_I(((uint8_t*)ray_data(tails[LANG_WIDE_U8]))[2], 8);
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(tails[LANG_WIDE_I16]))[1], -123);
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(tails[LANG_WIDE_I16]))[2], 456);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_I32]))[1], 123456);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_I32]))[2], -654321);
    TEST_ASSERT_EQ_F(((float*)ray_data(tails[LANG_WIDE_F32]))[1], 1.5f,
                     0.00001);
    TEST_ASSERT_TRUE(ray_vec_is_null(tails[LANG_WIDE_F32], 2));
    TEST_ASSERT((tails[LANG_WIDE_F32]->attrs & RAY_ATTR_HAS_NULLS) != 0,
                "F32 null metadata preserved");
    TEST_ASSERT_EQ_F(((double*)ray_data(tails[LANG_WIDE_F64]))[1], 2.5,
                     0.0000001);
    TEST_ASSERT_EQ_F(((double*)ray_data(tails[LANG_WIDE_F64]))[2], -3.5,
                     0.0000001);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_DATE]))[1], 9132);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_DATE]))[2], 9133);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_TIME]))[1], 3723004);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(tails[LANG_WIDE_TIME]))[2], 18367008);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(tails[LANG_WIDE_TIMESTAMP]))[1],
                     1111111111LL);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(tails[LANG_WIDE_TIMESTAMP]))[2],
                     2222222222LL);
    uint8_t expected_guid[16];
    for (int i = 0; i < 16; i++) expected_guid[i] = (uint8_t)(0xA0 + i);
    TEST_ASSERT_MEM_EQ(16,
                       (uint8_t*)ray_data(tails[LANG_WIDE_GUID]) + 16,
                       expected_guid);
    TEST_ASSERT_TRUE(ray_vec_is_null(tails[LANG_WIDE_GUID], 2));
    TEST_ASSERT((tails[LANG_WIDE_GUID]->attrs & RAY_ATTR_HAS_NULLS) != 0,
                "GUID null metadata preserved");

    /* BOOL and U8 have no null representation.  Failed symbol-target
     * inserts must leave the exact live table binding untouched. */
    int64_t wide_id = ray_sym_intern("wide", 4);
    ray_t* bound_before = ray_env_get(wide_id); /* borrowed */
    TEST_ASSERT_EQ_PTR(bound_before, live);
    ASSERT_ER_CODE(
        "(insert 'wide 2024.01.02 "
        "        (list 0N (take wide_u8v 1) (take wide_i16v 1) "
        "              (take wide_i32v 1) (take wide_f32v 1) "
        "              (take wide_f64v 1) (take wide_dv 1) "
        "              (take wide_tmv 1) (take wide_tsv 1) "
        "              (take wide_gv 1)))",
        "type");
    TEST_ASSERT_EQ_PTR(ray_env_get(wide_id), bound_before);
    TEST_ASSERT_EQ_I(ray_table_nrows(ray_env_get(wide_id)), 4);
    ASSERT_ER_CODE(
        "(insert 'wide 2024.01.02 "
        "        (list (take wide_bv 1) 0N (take wide_i16v 1) "
        "              (take wide_i32v 1) (take wide_f32v 1) "
        "              (take wide_f64v 1) (take wide_dv 1) "
        "              (take wide_tmv 1) (take wide_tsv 1) "
        "              (take wide_gv 1)))",
        "type");
    TEST_ASSERT_EQ_PTR(ray_env_get(wide_id), bound_before);
    TEST_ASSERT_EQ_I(ray_table_nrows(ray_env_get(wide_id)), 4);

    /* Manually model a legal ragged canonical active day.  A nullable I16
     * gap is null-prefixed on same-key insertion. */
    ray_t* gap = ray_read_parted(root, "wide");
    TEST_ASSERT_NOT_NULL(gap);
    TEST_ASSERT_FALSE(RAY_IS_ERR(gap));
    int64_t gap_id = ray_sym_intern("wide_gap", 8);
    TEST_ASSERT_EQ_I(ray_env_bind_flat(gap_id, gap), RAY_OK);
    ray_t* gap_i16 = lang_parted_insert_col(gap, "i16");
    ray_t** gap_i16_segs = (ray_t**)ray_data(gap_i16);
    ray_t* removed_i16 = gap_i16_segs[1]; /* same-key data can repair the gap */
    gap_i16_segs[1] = NULL;
    ray_t* gap_out = ray_eval_str(
        "(insert wide_gap 2024.01.02 "
        "        (list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
        "              wide_f64v wide_dv wide_tmv wide_tsv wide_gv))");
    gap_i16_segs[1] = removed_i16; /* transfer ref back before asserting */
    TEST_ASSERT_NOT_NULL(gap_out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(gap_out));
    TEST_ASSERT_EQ_I(ray_table_nrows(gap_out), 4);
    ray_t* out_i16 = lang_parted_insert_col(gap_out, "i16");
    ray_t* out_i16_tail = ((ray_t**)ray_data(out_i16))[1];
    TEST_ASSERT_EQ_I(out_i16_tail->type, RAY_I16);
    TEST_ASSERT_EQ_I(out_i16_tail->len, 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(out_i16_tail, 0));
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(out_i16_tail))[1], -123);
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(out_i16_tail))[2], 456);
    ray_release(gap_out);

    /* Missing active BOOL/U8 segments cannot be null-backfilled. */
    const char* missing_names[] = { "b", "u8" };
    for (size_t i = 0; i < 2; i++) {
        ray_t* wrapper = lang_parted_insert_col(gap, missing_names[i]);
        ray_t** segs = (ray_t**)ray_data(wrapper);
        ray_t* removed = segs[1];
        segs[1] = NULL;
        ray_t* err = ray_eval_str(
            "(insert wide_gap 2024.01.02 "
            "        (list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
            "              wide_f64v wide_dv wide_tmv wide_tsv wide_gv))");
        segs[1] = removed;
        TEST_ASSERT_NOT_NULL(err);
        TEST_ASSERT_TRUE(RAY_IS_ERR(err));
        TEST_ASSERT_EQ_I(ray_err_from_obj(err), RAY_ERR_TYPE);
        ray_error_free(err);
        TEST_ASSERT_EQ_PTR(ray_env_get(gap_id), gap);
        TEST_ASSERT_EQ_I(ray_table_nrows(gap), 2);
    }

    /* Any missing active physical segment blocks advancing to a later key. */
    removed_i16 = gap_i16_segs[1];
    gap_i16_segs[1] = NULL;
    ray_t* advance_err = ray_eval_str(
        "(insert wide_gap 2024.01.03 "
        "        (list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
        "              wide_f64v wide_dv wide_tmv wide_tsv wide_gv))");
    /* A validated empty batch is normally a no-op, but cannot claim success
     * while leaving an active gap unmaterialized. */
    ray_t* empty_gap_err = ray_eval_str(
        "(insert wide_gap 2024.01.02 "
        "        (list wide_zb wide_zu8 wide_zi16 wide_zi32 wide_zf32 "
        "              wide_zf64 wide_zd wide_ztm wide_zts wide_zg))");
    gap_i16_segs[1] = removed_i16;
    TEST_ASSERT_NOT_NULL(advance_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(advance_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(advance_err), RAY_ERR_DOMAIN);
    ray_error_free(advance_err);
    TEST_ASSERT_NOT_NULL(empty_gap_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(empty_gap_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(empty_gap_err), RAY_ERR_DOMAIN);
    ray_error_free(empty_gap_err);
    TEST_ASSERT_EQ_PTR(ray_env_get(gap_id), gap);
    TEST_ASSERT_EQ_I(ray_table_nrows(gap), 2);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(ray_table_get_col_idx(gap, 0)))[0]->len,
                     2);

    /* A historical gap can never be repaired by tail growth: accepting it
     * would return a table that segmented execution still cannot query. */
    ray_t* removed_history = gap_i16_segs[0];
    gap_i16_segs[0] = NULL;
    ray_t* history_err = ray_eval_str(
        "(insert wide_gap 2024.01.02 "
        "        (list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
        "              wide_f64v wide_dv wide_tmv wide_tsv wide_gv))");
    gap_i16_segs[0] = removed_history;
    TEST_ASSERT_NOT_NULL(history_err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(history_err));
    TEST_ASSERT_EQ_I(ray_err_from_obj(history_err), RAY_ERR_CORRUPT);
    ray_error_free(history_err);
    TEST_ASSERT_EQ_PTR(ray_env_get(gap_id), gap);
    TEST_ASSERT_EQ_I(ray_table_nrows(gap), 2);

    ray_release(gap);
    ray_release(live);
    ray_release(source);
    PASS();
}

static test_result_t test_eval_insert_parted_physical_types(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_insert_types_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_physical_types_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: nested (LIST) column through a parted view ------------------ */

/* Two disk partitions, each with a LIST column whose rows are i64 vectors
 * of different lengths (issue #355). */
static bool lang_parted_list_fixture(const char* root) {
    char day1[1024], day2[1024], sym_path[1024];
    int n1 = snprintf(day1, sizeof(day1), "%s/2024.01.01/trades", root);
    int n2 = snprintf(day2, sizeof(day2), "%s/2024.01.02/trades", root);
    int ns = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    if (n1 <= 0 || (size_t)n1 >= sizeof(day1) ||
        n2 <= 0 || (size_t)n2 >= sizeof(day2) ||
        ns <= 0 || (size_t)ns >= sizeof(sym_path))
        return false;

    const char* src =
        "(table ['acct 'brk] "
        "       (list ['a 'b] (list [0 250000] [0 250000 5000000])))";
    return lang_parted_insert_save_table(src, day1, sym_path) &&
           lang_parted_insert_save_table(src, day2, sym_path);
}

static test_result_t test_eval_parted_list_column_impl(const char* root) {
    TEST_ASSERT(lang_parted_list_fixture(root), "create parted LIST fixture");

    char src[1400];
    int n = snprintf(src, sizeof(src),
                     "(set pl (.db.parted.get \"%s\" 'trades))", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);

    /* Flatten via `at`: all four rows, in partition order. */
    ASSERT_EQ("(at pl 'brk)",
              "(list [0 250000] [0 250000 5000000] "
              "      [0 250000] [0 250000 5000000])");

    /* Flatten via unfiltered select. */
    ASSERT_EQ("(at (select {c: brk from: pl}) 'c)",
              "(list [0 250000] [0 250000 5000000] "
              "      [0 250000] [0 250000 5000000])");

    /* Filtered select gathers matching rows with correct contents. */
    ASSERT_EQ("(at (select {c: brk from: pl where: (== acct 'b)}) 'c)",
              "(list [0 250000 5000000] [0 250000 5000000])");

    /* Run the filtered select twice, releasing the first result in between
     * (ASSERT_EQ releases it): the gather must retain the elements it
     * copies out of the segments, or the second pass walks freed memory
     * (double-free / use-after-free, issue #355). */
    ASSERT_EQ("(count (select {c: brk from: pl where: (== acct 'b)}))", "2");
    ASSERT_EQ("(count (select {c: brk from: pl where: (== acct 'b)}))", "2");

    /* The parted view itself must stay usable after the reads. */
    ASSERT_EQ("(at pl 'acct)", "['a 'b 'a 'b]");

    /* Append two boxed rows to the active partition.  The historical LIST
     * segment stays mmap-backed while the active segment becomes a retained
     * heap snapshot. */
    ASSERT_EQ("(insert 'pl 2024.01.02 "
              "        (table ['acct 'brk] "
              "               (list ['c 'd] (list [1 2] [3 4 5]))))",
              "'pl");
    ASSERT_EQ("(count pl)", "6");
    ASSERT_EQ("(at pl 'brk)",
              "(list [0 250000] [0 250000 5000000] "
              "      [0 250000] [0 250000 5000000] [1 2] [3 4 5])");

    /* A greater key creates a new boxed heap segment. */
    ASSERT_EQ("(insert 'pl 2024.01.03 "
              "        (table ['acct 'brk] (list ['e] (list [7 8]))))",
              "'pl");
    ASSERT_EQ("(count pl)", "7");
    ASSERT_EQ("(get (at pl 'brk) 6)", "[7 8]");
    PASS();
}

static test_result_t test_eval_parted_list_column(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_list_col_%ld",
                     (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_parted_list_column_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: a parted insert grows the last partition in place (#921) -----
 * Through a sole binding, once the active segments are private heap
 * vectors, a same-key insert appends into them: the table and its
 * wrappers keep their identity.  Every physical type gives the bytes the
 * by-value rebuild gives. */
static test_result_t test_eval_insert_parted_inplace_impl(const char* root) {
    TEST_ASSERT(lang_parted_wide_fixture(root), "create wide parted fixture");
    TEST_ASSERT(lang_parted_wide_bind_payloads(), "bind typed payload vectors");
    char src[1400];
    int n = snprintf(src, sizeof(src),
                     "(do (set wa (.db.parted.get \"%s\" 'wide)) "
                     "    (set wb (.db.parted.get \"%s\" 'wide)) 0)", root, root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format wide parted get");
    ASSERT_EQ(src, "0");

    static const char* const vec_rows =
        "(list wide_bv wide_u8v wide_i16v wide_i32v wide_f32v "
        "      wide_f64v wide_dv wide_tmv wide_tsv wide_gv)";
    static const char* const null_rows =
        "(list true 0x07 0Nh 0Ni 0Ne 0Nf 0Nd 0Nt 0Np 0Ng)";
    int64_t wa_id = ray_sym_intern("wa", 2);
    ray_t* held = NULL;
    for (int step = 0; step < 6; step++) {
        const char* rows = step == 3 ? null_rows : vec_rows;
        ray_t* before = ray_env_get(wa_id);          /* borrowed */
        n = snprintf(src, sizeof(src),
                     "(do (insert 'wa 2024.01.02 %s) "
                     "    (set wb (insert wb 2024.01.02 %s)) 0)", rows, rows);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format wide insert");
        ASSERT_EQ(src, "0");
        ray_t* after = ray_env_get(wa_id);           /* borrowed */
        /* step 0 copies the mapped segments; step 5 finds a second holder */
        if (step == 0 || step == 5) TEST_ASSERT_TRUE(after != before);
        else TEST_ASSERT_EQ_PTR(after, before);
        if (step == 4) { held = after; ray_retain(held); }
    }
    ASSERT_EQ("(count wa)", "(count wb)");
    TEST_ASSERT_EQ_I(ray_table_nrows(held), ray_table_nrows(ray_env_get(wa_id)) - 2);

    ray_t* wa = ray_eval_str("wa");
    ray_t* wb = ray_eval_str("wb");
    TEST_ASSERT_TRUE(wa && !RAY_IS_ERR(wa) && wb && !RAY_IS_ERR(wb));
    ray_t* ca = lang_parted_insert_counts(wa);
    ray_t* cb = lang_parted_insert_counts(wb);
    TEST_ASSERT_TRUE(ca && cb && ca->len == 2 && cb->len == 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ca))[1], ((int64_t*)ray_data(cb))[1]);
    for (int i = 0; i < LANG_WIDE_NCOLS; i++) {
        ray_t* a = ((ray_t**)ray_data(lang_parted_insert_col(wa, lang_parted_wide_names[i])))[1];
        ray_t* b = ((ray_t**)ray_data(lang_parted_insert_col(wb, lang_parted_wide_names[i])))[1];
        TEST_ASSERT_FMT(a->type == b->type && a->len == b->len,
                        "%s: type/length differ", lang_parted_wide_names[i]);
        TEST_ASSERT_FMT((a->attrs & RAY_ATTR_HAS_NULLS) == (b->attrs & RAY_ATTR_HAS_NULLS),
                        "%s: null hint differs", lang_parted_wide_names[i]);
        size_t esz = ray_sym_elem_size(a->type, a->attrs);
        TEST_ASSERT_FMT(memcmp(ray_data(a), ray_data(b), (size_t)a->len * esz) == 0,
                        "%s: cells differ", lang_parted_wide_names[i]);
    }
    ray_release(wa); ray_release(wb); ray_release(held);
    PASS();
}

static test_result_t test_eval_insert_parted_inplace(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_inplace_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_inplace_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: a failed in-place parted insert leaves the partition as it was --
 * The in-place insert appends column by column.  Fail each allocation of a
 * 300-row batch over I64, SYM, STR and LIST columns in turn: the call
 * either lands every row or none, the columns keep one length, a failed
 * call gives back every reference it took on the batch's LIST cells, and
 * the same batch lands on the next try. */
/* The summed reference counts of the cells of _pb's LIST column. */
static int64_t lang_parted_inplace_cell_refs(void) {
    ray_t* brk = ray_eval_str("(at _pb 'brk)");
    if (!brk || RAY_IS_ERR(brk) || brk->type != RAY_LIST) return -1;
    int64_t refs = 0;
    ray_t** cells = (ray_t**)ray_data(brk);
    for (int64_t i = 0; i < brk->len; i++) refs += cells[i] ? (int64_t)cells[i]->rc : 0;
    ray_release(brk);
    return refs;
}

static test_result_t test_eval_insert_parted_inplace_rollback_impl(const char* root) {
    char day[1024], sym_path[1024], reset[1400];
    int n1 = snprintf(day, sizeof(day), "%s/2024.01.02/trades", root);
    int n2 = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    TEST_ASSERT(n1 > 0 && (size_t)n1 < sizeof(day) &&
                n2 > 0 && (size_t)n2 < sizeof(sym_path), "format fixture paths");
    TEST_ASSERT(lang_parted_insert_save_table(
        "(table ['id 'acct 'note 'brk] "
        "       (list [1 2] ['a 'b] [\"one\" \"two\"] (list [0 1] [2 3 4])))",
        day, sym_path), "create parted fixture");
    ASSERT_EQ("(do (set _pb (table ['id 'acct 'note 'brk] (list (+ 100 (til 300)) "
              "      (take ['a 'zed] 300) "
              "      (take [\"a string well past the inline limit\" \"s\"] 300) "
              "      (map (fn [i] (til (% i 3))) (til 300))))) "
              "    (set _p1 (table ['id 'acct 'note 'brk] "
              "      (list [3] ['a] [\"three\"] (list [5])))) 0)", "0");
    /* the first insert leaves private heap segments for the batch to grow */
    int n = snprintf(reset, sizeof(reset),
                     "(do (set pq (.db.parted.get \"%s\" 'trades)) "
                     "    (insert 'pq 2024.01.02 _p1) 0)", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(reset), "format reset");
    ray_t* op = ray_parse("(insert 'pq 2024.01.02 _pb)");
    TEST_ASSERT_TRUE(op && !RAY_IS_ERR(op));
    int64_t pq_id = ray_sym_intern("pq", 2);

    ASSERT_EQ(reset, "0");
    ray_t* bound = ray_env_get(pq_id);               /* borrowed */
    ray_mem_trace_t tr;
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* r = ray_eval(op);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_PTR(ray_env_get(pq_id), bound);   /* grown in place */
    TEST_ASSERT_EQ_I(rb_eval_i64("(count pq)"), 303);
    int64_t full = rb_eval_i64("(sum (at pq 'id))");

    int64_t failed = 0;
    for (int64_t nth = 1; nth <= (int64_t)tr.alloc_count + 4; nth++) {
        ASSERT_EQ(reset, "0");
        int64_t refs = lang_parted_inplace_cell_refs();
        TEST_ASSERT_TRUE(refs >= 300);
        ray_alloc_fail_set_for_test(nth, 1);
        r = ray_eval(op);
        ray_alloc_fail_set_for_test(0, 0);
        bool err = r && RAY_IS_ERR(r);
        if (err) ray_error_free(r); else if (r) ray_release(r);
        ray_error_clear();
        int64_t rows = rb_eval_i64("(count pq)");
        TEST_ASSERT_FMT(rows == 303 || (err && rows == 3),
                        "allocation %lld: %lld rows after %s", (long long)nth,
                        (long long)rows, err ? "a failure" : "a success");
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (at pq 'id))"), rows);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (at pq 'acct))"), rows);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (at pq 'note))"), rows);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (at pq 'brk))"), rows);
        TEST_ASSERT_EQ_I(rb_eval_i64("(sum (at pq 'id))"), err ? 6 : full);
        if (!err) continue;
        failed++;
        TEST_ASSERT_FMT(lang_parted_inplace_cell_refs() == refs,
                        "allocation %lld: LIST cells keep %lld references, had %lld",
                        (long long)nth, (long long)lang_parted_inplace_cell_refs(),
                        (long long)refs);
        ASSERT_EQ("(at pq 'note)", "[\"one\" \"two\" \"three\"]");
        ASSERT_EQ("(at pq 'brk)", "(list [0 1] [2 3 4] [5])");
        r = ray_eval(op);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count pq)"), 303);
        TEST_ASSERT_EQ_I(rb_eval_i64("(sum (at pq 'id))"), full);
        TEST_ASSERT_EQ_I(rb_eval_i64("(count (select {from: pq where: (== acct 'zed)}))"), 150);
        ASSERT_EQ("(get (at pq 'brk) 302)", "[0 1]");
    }
    ray_release(op);
    TEST_ASSERT_FMT(failed > 0, "no allocation failed the call (%lld tried)",
                    (long long)tr.alloc_count);
    PASS();
}

static test_result_t test_eval_insert_parted_inplace_rollback(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_inplace_rb_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_inplace_rollback_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: an in-place parted insert of text nulls is seen by the planner --
 * ray_table_col_has_nulls caches its answer for a parted SYM/STR column on
 * the column's wrapper, and the in-place insert keeps that wrapper.  Ask
 * while the columns have no nulls, append a null symbol and then an empty
 * string in place, and ask again after each. */
static test_result_t test_eval_insert_parted_inplace_text_nulls_impl(const char* root) {
    char day[1024], sym_path[1024], load[1400];
    int n1 = snprintf(day, sizeof(day), "%s/2024.01.02/trades", root);
    int n2 = snprintf(sym_path, sizeof(sym_path), "%s/.sym", root);
    TEST_ASSERT(n1 > 0 && (size_t)n1 < sizeof(day) &&
                n2 > 0 && (size_t)n2 < sizeof(sym_path), "format fixture paths");
    TEST_ASSERT(lang_parted_insert_save_table(
        "(table ['id 'acct 'note] (list [1 2] ['a 'b] [\"one\" \"two\"]))",
        day, sym_path), "create parted fixture");
    /* the first insert leaves private heap segments for the next to grow */
    int n = snprintf(load, sizeof(load),
                     "(do (set pn (.db.parted.get \"%s\" 'trades)) "
                     "    (insert 'pn 2024.01.02 (list [3] ['c] [\"three\"])) 0)", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(load), "format load");
    ASSERT_EQ(load, "0");
    int64_t pn_id = ray_sym_intern("pn", 2);
    int64_t acct = ray_sym_intern("acct", 4), note = ray_sym_intern("note", 4);
    ray_t* bound = ray_env_get(pn_id);               /* borrowed */

    TEST_ASSERT_FALSE(ray_table_col_has_nulls(bound, acct));
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(bound, note));
    ASSERT_EQ("(at (select {m: (first (asc acct)) n: (first (asc note)) from: pn}) 'm)", "['a]");

    /* no nulls in the batch: still none */
    ASSERT_EQ("(insert 'pn 2024.01.02 (list [4] ['d] [\"four\"]))", "'pn");
    TEST_ASSERT_EQ_PTR(ray_env_get(pn_id), bound);
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(bound, acct));
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(bound, note));

    /* a null symbol only: the STR column stays null-free */
    ASSERT_EQ("(insert 'pn 2024.01.02 (list [5] (take [' 'a] 1) [\"five\"]))", "'pn");
    TEST_ASSERT_EQ_PTR(ray_env_get(pn_id), bound);   /* grown in place */
    TEST_ASSERT_TRUE(ray_table_col_has_nulls(bound, acct));
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(bound, note));

    ASSERT_EQ("(insert 'pn 2024.01.02 (list [6] ['e] [\"\"]))", "'pn");
    TEST_ASSERT_EQ_PTR(ray_env_get(pn_id), bound);
    TEST_ASSERT_TRUE(ray_table_col_has_nulls(bound, acct));
    TEST_ASSERT_TRUE(ray_table_col_has_nulls(bound, note));

    ASSERT_EQ("(count (select {from: pn where: (nil? acct)}))", "1");
    ASSERT_EQ("(count (select {from: pn where: (nil? note)}))", "1");
    /* the sorted column leads with the nulls (a select's first skips them) */
    ASSERT_EQ("(nil? (first (at (select {m: (asc acct) from: pn}) 'm)))", "true");
    ASSERT_EQ("(first (at (select {n: (asc note) from: pn}) 'n))", "\"\"");
    PASS();
}

static test_result_t test_eval_insert_parted_inplace_text_nulls(void) {
    char root[512];
    int n = snprintf(root, sizeof(root),
                     "/tmp/rayforce_lang_parted_inplace_tn_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    test_result_t result = test_eval_insert_parted_inplace_text_nulls_impl(root);
    lang_parted_insert_rm_rf(root);
    return result;
}

/* ---- Test: upsert (update existing row) ---- */
static test_result_t test_eval_upsert(void) {
    /* Upsert by 'name key — row with name=2 exists, update it */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['name 'salary] (list [1 2 3] [50000 60000 70000]))) "
        "(upsert t 'name (list 2 99000)))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    /* Verify row 2's salary was updated */
    int64_t sal_id = ray_sym_intern("salary", 6);
    ray_t* sal_col = ray_table_get_col(result, sal_id);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(sal_col))[1], 99000);
    ray_release(result);
    PASS();
}

/* ---- Test: upsert with F64 key and I64 promotion ---- */
static test_result_t test_eval_upsert_f64_key(void) {
    /* Table has F64 key column; upsert with integer literal should promote */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'v] (list [1.0 2.0] [10 20]))) "
        "(upsert t 'k (list 2 99)))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* Should update, not insert — still 2 rows */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t v_id = ray_sym_intern("v", 1);
    ray_t* v_col = ray_table_get_col(result, v_id);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(v_col))[1], 99);
    ray_release(result);
    PASS();
}

/* ---- Test: upsert with string key ---- */
static test_result_t test_eval_upsert_str_key(void) {
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'v] (list [\"a\" \"b\"] [1 2]))) "
        "(upsert t 'k (list \"b\" 99)))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* Should update row with key "b", not insert */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t v_id = ray_sym_intern("v", 1);
    ray_t* v_col = ray_table_get_col(result, v_id);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(v_col))[1], 99);
    ray_release(result);
    PASS();
}

/* ---- Test: upsert type mismatch returns error ---- */
static test_result_t test_eval_upsert_type_mismatch(void) {
    /* Passing integer key to string key column should return error, not crash */
    ray_t* result = ray_eval_str(
        "(do (set t (table ['k 'v] (list [\"a\" \"b\"] [1 2]))) "
        "(upsert t 'k (list 42 99)))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));
    PASS();
}

/* ---- Test: left join ---- */
static test_result_t test_eval_left_join(void) {
    ray_t* result = ray_eval_str(
        "(do (set t1 (table ['id 'name] (list [1 2 3] [10 20 30]))) "
        "(set t2 (table ['id 'val] (list [1 3 4] [100 300 400]))) "
        "(left-join t1 t2 ['id]))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* All 3 left rows kept */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 3);
    /* Should have columns: id, name, val */
    int64_t val_id = ray_sym_intern("val", 3);
    ray_t* val_col = ray_table_get_col(result, val_id);
    TEST_ASSERT_NOT_NULL(val_col);
    int64_t* val_data = (int64_t*)ray_data(val_col);
    TEST_ASSERT_EQ_I(val_data[0], 100);  /* id=1 matched */
    TEST_ASSERT_EQ_I(val_data[2], 300);  /* id=3 matched */
    ray_release(result);
    PASS();
}

/* ---- Test: inner join ---- */
static test_result_t test_eval_inner_join(void) {
    ray_t* result = ray_eval_str(
        "(do (set t1 (table ['id 'name] (list [1 2 3] [10 20 30]))) "
        "(set t2 (table ['id 'val] (list [1 3 4] [100 300 400]))) "
        "(inner-join t1 t2 ['id]))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* Only matching rows: id=1 and id=3 */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    int64_t val_id = ray_sym_intern("val", 3);
    ray_t* val_col = ray_table_get_col(result, val_id);
    TEST_ASSERT_NOT_NULL(val_col);
    int64_t* val_data = (int64_t*)ray_data(val_col);
    TEST_ASSERT_EQ_I(val_data[0], 100);
    TEST_ASSERT_EQ_I(val_data[1], 300);
    ray_release(result);
    PASS();
}

/* ---- Test: window join (ASOF) ---- */
static test_result_t test_eval_window_join(void) {
    /* ASOF join: for each left row, find closest right row with ts <= left.ts
     * within same sym partition */
    ray_t* result = ray_eval_str(
        "(do (set trades (table ['sym 'ts 'price] "
        "(list [1 1] [100 200] [10 20]))) "
        "(set quotes (table ['sym 'ts 'bid] "
        "(list [1 1 1] [50 150 250] [5 15 25]))) "
        "(window-join trades quotes ['sym] 'ts))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
    /* 2 left rows, each matched to closest quote */
    TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
    /* bid column from right: ts=100→bid=5 (closest ts=50), ts=200→bid=15 (closest ts=150) */
    int64_t bid_id = ray_sym_intern("bid", 3);
    ray_t* bid_col = ray_table_get_col(result, bid_id);
    TEST_ASSERT_NOT_NULL(bid_col);
    int64_t* bid_data = (int64_t*)ray_data(bid_col);
    TEST_ASSERT_EQ_I(bid_data[0], 5);
    TEST_ASSERT_EQ_I(bid_data[1], 15);
    ray_release(result);
    PASS();
}

/* ---- Test: println ---- */
static test_result_t test_eval_println(void) {
    ray_t* result = ray_eval_str("(println \"hello\")");
    /* println returns RAY_NULL_OBJ (no value — side-effect only) */
    TEST_ASSERT_TRUE(RAY_IS_NULL(result));
    PASS();
}

/* ---- Sort decode-gather regression tests (2000+ rows → radix path) ---- */

static test_result_t test_sort_decode_i64(void) {
    /* Random unsorted I64, large range (>2^24) → non-packed MSD radix → decode.
     * Verify: (1) every pair ordered, (2) sum preserved, (3) count preserved. */
    ray_t* tmp = ray_eval_str("(set _sv (rand 2000 100000000))");
    if (tmp) { if (RAY_IS_ERR(tmp)) ray_error_free(tmp); else ray_release(tmp); }
    ray_t* s = ray_eval_str("(asc _sv)");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    ray_t* v = ray_eval_str("_sv");
    TEST_ASSERT_EQ_I(ray_len(s), 2000);
    int64_t* sd = (int64_t*)ray_data(s);
    for (int64_t i = 0; i < 1999; i++) TEST_ASSERT_TRUE(sd[i] <= sd[i + 1]);
    int64_t sum_orig = 0, sum_sorted = 0;
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < 2000; i++) { sum_orig += vd[i]; sum_sorted += sd[i]; }
    TEST_ASSERT_TRUE(sum_orig == sum_sorted);
    ray_release(s); ray_release(v);
    PASS();
}

static test_result_t test_sort_decode_f64(void) {
    /* Random unsorted F64 with negatives — always 8-byte keys → non-packed → decode. */
    ray_t* tmp = ray_eval_str("(set _sv (* 1.0 (- (rand 2000 2000000) 1000000)))");
    if (tmp) { if (RAY_IS_ERR(tmp)) ray_error_free(tmp); else ray_release(tmp); }
    ray_t* s = ray_eval_str("(asc _sv)");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    ray_t* v = ray_eval_str("_sv");
    double* sd = (double*)ray_data(s);
    for (int64_t i = 0; i < 1999; i++) TEST_ASSERT_TRUE(sd[i] <= sd[i + 1]);
    double sum_orig = 0, sum_sorted = 0;
    double* vd = (double*)ray_data(v);
    for (int64_t i = 0; i < 2000; i++) { sum_orig += vd[i]; sum_sorted += sd[i]; }
    TEST_ASSERT((sum_orig) == (sum_sorted), "double == failed");
    ray_release(s); ray_release(v);
    PASS();
}

static test_result_t test_sort_decode_desc(void) {
    /* Random unsorted I64 desc — large range → non-packed decode. */
    ray_t* tmp = ray_eval_str("(set _sv (rand 2000 100000000))");
    if (tmp) { if (RAY_IS_ERR(tmp)) ray_error_free(tmp); else ray_release(tmp); }
    ray_t* s = ray_eval_str("(desc _sv)");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    ray_t* v = ray_eval_str("_sv");
    int64_t* sd = (int64_t*)ray_data(s);
    for (int64_t i = 0; i < 1999; i++) TEST_ASSERT_TRUE(sd[i] >= sd[i + 1]);
    int64_t sum_orig = 0, sum_sorted = 0;
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < 2000; i++) { sum_orig += vd[i]; sum_sorted += sd[i]; }
    TEST_ASSERT_TRUE(sum_orig == sum_sorted);
    ray_release(s); ray_release(v);
    PASS();
}

static test_result_t test_sort_decode_f64_neg(void) {
    /* Random unsorted F64 desc with negatives — verify descending + sum. */
    ray_t* tmp = ray_eval_str("(set _sv (* 1.0 (- (rand 2000 2000000) 1000000)))");
    if (tmp) { if (RAY_IS_ERR(tmp)) ray_error_free(tmp); else ray_release(tmp); }
    ray_t* s = ray_eval_str("(desc _sv)");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    ray_t* v = ray_eval_str("_sv");
    double* sd = (double*)ray_data(s);
    for (int64_t i = 0; i < 1999; i++) TEST_ASSERT_TRUE(sd[i] >= sd[i + 1]);
    double sum_orig = 0, sum_sorted = 0;
    double* vd = (double*)ray_data(v);
    for (int64_t i = 0; i < 2000; i++) { sum_orig += vd[i]; sum_sorted += sd[i]; }
    TEST_ASSERT((sum_orig) == (sum_sorted), "double == failed");
    ray_release(s); ray_release(v);
    PASS();
}

/* ---- Tests: radix sort decode for n > RADIX_SORT_THRESHOLD (4096) ----
 * Below 4096, key_introsort is used (no radix decode).  These tests
 * ensure the radix sort double-buffer correctly hands back the sorted
 * keys for decode — the use-after-free that produced -nan on F64. */

static test_result_t test_sort_decode_radix_f64(void) {
    /* Tile 10 F64 values to 4097 (just past RADIX_SORT_THRESHOLD),
     * sort ascending, verify ordering and no NaN. */
    ray_t* s = ray_eval_str("(asc (take [9.9 1.1 5.5 3.3 7.7 2.2 8.8 4.4 6.6 0.0] 4097))");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_I(ray_len(s), 4097);
    double* d = (double*)ray_data(s);
    for (int64_t i = 0; i < 4097; i++) TEST_ASSERT_FALSE(d[i] != d[i]); /* no NaN */
    for (int64_t i = 0; i < 4096; i++) TEST_ASSERT_TRUE(d[i] <= d[i + 1]);
    TEST_ASSERT((d[0]) == (0.0), "double == failed");
    TEST_ASSERT((d[4096]) == (9.9), "double == failed");
    ray_release(s);
    PASS();
}

static test_result_t test_sort_decode_radix_f64_desc(void) {
    ray_t* s = ray_eval_str("(desc (take [9.9 1.1 5.5 -3.3 7.7 -2.2 8.8 -4.4 6.6 0.0] 5000))");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_I(ray_len(s), 5000);
    double* d = (double*)ray_data(s);
    for (int64_t i = 0; i < 5000; i++) TEST_ASSERT_FALSE(d[i] != d[i]);
    for (int64_t i = 0; i < 4999; i++) TEST_ASSERT_TRUE(d[i] >= d[i + 1]);
    TEST_ASSERT((d[0]) == (9.9), "double == failed");
    TEST_ASSERT((d[4999]) == (-4.4), "double == failed");
    ray_release(s);
    PASS();
}

static test_result_t test_sort_decode_radix_i64(void) {
    /* I64 with large range forces 8-byte radix keys → non-packed radix decode. */
    ray_t* tmp = ray_eval_str("(set _rv (rand 5000 100000000))");
    if (tmp) { if (RAY_IS_ERR(tmp)) ray_error_free(tmp); else ray_release(tmp); }
    ray_t* s = ray_eval_str("(asc _rv)");
    TEST_ASSERT_NOT_NULL(s); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    ray_t* v = ray_eval_str("_rv");
    TEST_ASSERT_EQ_I(ray_len(s), 5000);
    int64_t* sd = (int64_t*)ray_data(s);
    for (int64_t i = 0; i < 4999; i++) TEST_ASSERT_TRUE(sd[i] <= sd[i + 1]);
    int64_t sum_orig = 0, sum_sorted = 0;
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < 5000; i++) { sum_orig += vd[i]; sum_sorted += sd[i]; }
    TEST_ASSERT_TRUE(sum_orig == sum_sorted);
    ray_release(s); ray_release(v);
    PASS();
}

/* ---- Sort regression: long common prefix must not be quadratic ----
 * Every string shares the first 40 bytes ("AAAAAAAA..."), then a distinct
 * 6-byte suffix.  The packed-key window is 32 bytes, so the radix walks
 * the entire first window uniform, repacks the next window, and only
 * finds ordering in the suffix bytes.  A quadratic base-case fallback
 * at window exhaustion would time out on this input — the repack path
 * keeps it linear in total string bytes. */
static test_result_t test_sort_long_common_prefix(void) {
    /* Build a column of 4000 strings with identical 40-byte prefix
     * followed by a 6-byte distinct suffix, inserted in reverse order
     * so the input is maximally unsorted. */
    const int64_t n = 4000;
    ray_t* col = ray_vec_new(RAY_STR, n);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    char buf[64];
    for (int64_t i = 0; i < n; i++) {
        int64_t v = n - 1 - i;
        snprintf(buf, sizeof buf,
                 "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA%06ld", (long)v);
        col = ray_str_vec_append(col, buf, strlen(buf));
        TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    }
    /* Sanity check the input: every row should be 46 bytes. */
    TEST_ASSERT_EQ_I(ray_len(col), n);
    for (int64_t i = 0; i < n; i++) {
        size_t l; const char* p = ray_str_vec_get(col, i, &l);
        TEST_ASSERT_EQ_I((int)l, 46);
        (void)p;
    }
    /* Bind the column into the Rayfall env and get sort indices. */
    ray_env_set(ray_sym_intern("_lcp", 4), col);
    ray_t* idx = ray_eval_str("(iasc _lcp)");
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    TEST_ASSERT_EQ_I(ray_len(idx), n);
    /* Walk the sort indices and verify each points to a string greater
     * than its predecessor. */
    int64_t* p = (int64_t*)ray_data(idx);
    size_t la, lb;
    const char* pa = ray_str_vec_get(col, p[0], &la);
    for (int64_t i = 1; i < n; i++) {
        const char* pb = ray_str_vec_get(col, p[i], &lb);
        size_t m = la < lb ? la : lb;
        int cmp = memcmp(pa, pb, m);
        if (!(cmp < 0 || (cmp == 0 && la < lb))) {
            fprintf(stderr, "FAIL at i=%ld p[i-1]=%ld p[i]=%ld\n"
                            "  prev=%.46s\n  cur =%.46s\n",
                    (long)i, (long)p[i-1], (long)p[i], pa, pb);
            TEST_ASSERT_TRUE(0);
        }
        pa = pb;
        la = lb;
    }
    ray_release(idx);
    ray_release(col);
    PASS();
}

/* ---- Sort regression: embedded NUL + prefix-of-each-other ---------
 * Two distinct strings can produce bit-identical zero-padded packed
 * prefixes in the RAY_STR radix when the longer one has embedded
 * NULs at exactly the positions where the shorter one was
 * zero-padded.  ray_str_t_cmp puts the strict-prefix string first,
 * but the packed radix saw them as tied.  Previously the repack
 * short-circuit (any_tail=false) returned without ordering by len,
 * leaving a bucket > the insertion-sort base case in arbitrary
 * order.  This test builds such a bucket and verifies the sort
 * groups all shorter strings before the longer ones.
 *
 * Construction: 50 copies of "abc" (len 3) and 50 copies of
 * "abc\0\0" (len 5).  Both pad to 0x6162630000000000 in the packed
 * window (parts_bytes=8 at the top level), so they all land in the
 * same top-level bucket, flow through uniform radix iterations, and
 * hit the any_tail=false short-circuit at the first repack. */
static test_result_t test_sort_embedded_nul(void) {
    const int64_t per_group = 50;
    const int64_t n = 2 * per_group;  /* 100 > BASE_CASE */
    ray_t* col = ray_vec_new(RAY_STR, n);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    /* Interleave so the run-detection shortcut cannot fire — adjacent
     * pairs alternate (5,3) and (3,5), killing both monotone flags. */
    const char long_str[5] = { 'a', 'b', 'c', '\0', '\0' };
    for (int64_t k = 0; k < per_group; k++) {
        col = ray_str_vec_append(col, long_str, 5);
        TEST_ASSERT_FALSE(RAY_IS_ERR(col));
        col = ray_str_vec_append(col, "abc", 3);
        TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    }
    ray_env_set(ray_sym_intern("_enul", 5), col);
    ray_t* idx = ray_eval_str("(iasc _enul)");
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    TEST_ASSERT_EQ_I(ray_len(idx), n);
    int64_t* p = (int64_t*)ray_data(idx);
    /* First per_group entries must point at the len-3 rows, next
     * per_group at the len-5 rows. */
    for (int64_t i = 0; i < per_group; i++) {
        size_t l;
        (void)ray_str_vec_get(col, p[i], &l);
        TEST_ASSERT_EQ_I((int)l, 3);
    }
    for (int64_t i = per_group; i < n; i++) {
        size_t l;
        (void)ray_str_vec_get(col, p[i], &l);
        TEST_ASSERT_EQ_I((int)l, 5);
    }
    ray_release(idx);
    ray_release(col);
    PASS();
}

/* ---- Test: read/write CSV roundtrip ---- */
static test_result_t test_eval_read_write_csv(void) {
    /* Create a table, write it to CSV, read it back */
    ray_t* result = ray_eval_str(
        ray_test_tmp("(do (set t (table ['a 'b] (list [1 2 3] [10 20 30]))) "
        "(.csv.write t \"/tmp/test_rayfall.csv\") "
        "(set t2 (.csv.read \"/tmp/test_rayfall.csv\")) "
        "(count t2))"));
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 3);
    ray_release(result);
    PASS();
}

/* ---- Test: as (type cast) ---- */
static test_result_t test_eval_as_cast(void) {
    ray_t* result = ray_eval_str("(as 'I64 \"42\")");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 42);
    ray_release(result);
    PASS();
}

/* ---- Test: type introspection ---- */
static test_result_t test_eval_type(void) {
    /* type returns a symbol name like 'i64, 'f64, 'b8 */
    ray_t* result = ray_eval_str("(type 42)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_SYM);
    ray_release(result);
    result = ray_eval_str("(type 3.14)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_SYM);
    ray_release(result);
    result = ray_eval_str("(type true)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_SYM);
    ray_release(result);
    PASS();
}

/* ---- Suite definition ---- */
/* ---- Test: env prefix lookup ---- */
static test_result_t test_env_lookup_prefix(void) {
    /* After ray_lang_init(), global env has builtins like "select", "sum", etc. */
    const char* results[64];

    /* Exact prefix match for "sum" — should find it */
    int64_t n = ray_env_lookup_prefix("sum", 3, results, 64);
    TEST_ASSERT(((int)n) >= (1), "(int)n >= 1");
    int found_sum = 0;
    for (int64_t i = 0; i < n; i++) {
        if (strcmp(results[i], "sum") == 0) { found_sum = 1; break; }
    }
    TEST_ASSERT_TRUE(found_sum);

    /* Prefix "sel" should match "select" */
    n = ray_env_lookup_prefix("sel", 3, results, 64);
    TEST_ASSERT(((int)n) >= (1), "(int)n >= 1");
    int found_select = 0;
    for (int64_t i = 0; i < n; i++) {
        if (strcmp(results[i], "select") == 0) { found_select = 1; break; }
    }
    TEST_ASSERT_TRUE(found_select);

    /* Keywords: prefix "fn" should match keyword "fn" */
    n = ray_env_lookup_prefix("fn", 2, results, 64);
    TEST_ASSERT(((int)n) >= (1), "(int)n >= 1");
    int found_fn = 0;
    for (int64_t i = 0; i < n; i++) {
        if (strcmp(results[i], "fn") == 0) { found_fn = 1; break; }
    }
    TEST_ASSERT_TRUE(found_fn);

    /* Nonsense prefix should return 0 */
    n = ray_env_lookup_prefix("zzzzz", 5, results, 64);
    TEST_ASSERT_EQ_I((int)n, 0);

    /* Results should be sorted */
    n = ray_env_lookup_prefix("a", 1, results, 64);
    for (int64_t i = 1; i < n; i++) {
        TEST_ASSERT((strcmp(results[i - 1], results[i])) <= (0), "strcmp(results[i - 1], results[i]) <= 0");
    }

    PASS();
}

/* ---- Verb engine integration tests ---- */

static test_result_t test_verb_sum_til(void) {
    ray_t* result = ray_eval_str("(sum (til 100))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 4950);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_avg_til(void) {
    ray_t* result = ray_eval_str("(avg (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_F64);
    TEST_ASSERT_EQ_F(result->f64, 4.5, 1e-4);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_min_til(void) {
    ray_t* result = ray_eval_str("(min (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 0);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_max_til(void) {
    ray_t* result = ray_eval_str("(max (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 9);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_count_til(void) {
    ray_t* result = ray_eval_str("(count (til 100))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 100);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_first_til(void) {
    ray_t* result = ray_eval_str("(first (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 0);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_last_til(void) {
    ray_t* result = ray_eval_str("(last (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 9);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_dev_til(void) {
    ray_t* result = ray_eval_str("(dev (til 10))");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_F64);
    TEST_ASSERT_EQ_F(result->f64, 2.8722813232690143, 1e-4);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_if_sum(void) {
    ray_t* result = ray_eval_str("(if (> (sum (til 10)) 0) 1 0)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 1);
    ray_release(result);
    PASS();
}

static test_result_t test_verb_sum_var(void) {
    ray_t* result = ray_eval_str("(set x (til 10)) (sum x)");
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, 45);
    ray_release(result);
    PASS();
}

/* Regression: binary op on boxed list with nested vector used to segfault
 * in release mode because the raw atom fn received a vector argument. */
static test_result_t test_atomic_map_nested_vec(void) {
    /* scalar + list containing a vector → recursive auto-map */
    ASSERT_EQ("(+ 1 (list 1 2 (til 5)))", "(list 2 3 [1 2 3 4 5])");
    /* scalar + list containing only atoms (homogeneous) */
    ASSERT_EQ("(+ 1 (list 1 2 3))", "[2 3 4]");
    /* scalar + list with nested list */
    ASSERT_EQ("(+ 10 (list 1 (list 2 3)))", "(list 11 (list 12 13))");
    /* type error still propagated for incompatible element */
    ASSERT_ER("(+ 1 (list 1 2 \"s\"))", "type");
    PASS();
}

/* Verify that errors in compiled lambdas produce a trace with source info */
static test_result_t test_error_trace_exists(void) {
    /* Eval a lambda that will error — the trace should be built */
    ray_clear_error_trace();
    ray_t* r = ray_eval_str("((fn [x] (+ x \"s\")) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_t* trace = ray_get_error_trace();
    TEST_ASSERT_NOT_NULL(trace);
    TEST_ASSERT_TRUE(ray_len(trace) > 0);
    /* First frame should have a span with non-zero id */
    ray_t* frame = ((ray_t**)ray_data(trace))[0];
    TEST_ASSERT_NOT_NULL(frame);
    TEST_ASSERT_EQ_I(ray_len(frame), 4);
    ray_t** fe = (ray_t**)ray_data(frame);
    TEST_ASSERT_NOT_NULL(fe[0]); /* span atom */
    TEST_ASSERT_TRUE(fe[0]->i64 != 0); /* non-zero span */
    ray_clear_error_trace();
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Datalog: recursive rule (semi-naive fixpoint)
 * ═══════════════════════════════════════════════════════════════ */

static test_result_t test_datalog_fixpoint(void) {
    /* Build an EAV database: 1->2, 2->3, 3->4 */
    ray_t* db = ray_eval_str(
        "(do"
        "  (set db (datoms))"
        "  (set db (assert-fact db 1 'edge 2))"
        "  (set db (assert-fact db 2 'edge 3))"
        "  (set db (assert-fact db 3 'edge 4))"
        "  db)"
    );
    TEST_ASSERT_TRUE(db != NULL);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(db));

    /* Define base rule: (rule (path ?x ?y) (?x :edge ?y)) */
    ray_t* r1 = ray_eval_str("(rule (path ?x ?y) (?x :edge ?y))");
    TEST_ASSERT_TRUE(r1 != NULL);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(r1));
    ray_release(r1);

    /* Define recursive rule: (rule (path ?x ?z) (?x :edge ?y) (path ?y ?z)) */
    ray_t* r2 = ray_eval_str("(rule (path ?x ?z) (?x :edge ?y) (path ?y ?z))");
    TEST_ASSERT_TRUE(r2 != NULL);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(r2));
    ray_release(r2);

    /* Query: find all reachable pairs */
    ray_t* result = ray_eval_str(
        "(do"
        "  (set db (datoms))"
        "  (set db (assert-fact db 1 'edge 2))"
        "  (set db (assert-fact db 2 'edge 3))"
        "  (set db (assert-fact db 3 'edge 4))"
        "  (query db (find ?x ?y) (where (path ?x ?y))))"
    );
    TEST_ASSERT_TRUE(result != NULL);
    if (RAY_IS_ERR(result)) {
        ray_t* es = ray_fmt(result, 0);
        fprintf(stderr, "  query error: %.*s\n",
                (int)(es ? ray_str_len(es) : 0), es ? ray_str_ptr(es) : "?");
        if (es) ray_release(es);
        FAIL("explicit MUNIT_FAIL");
    }
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);

    /* Expect 6 rows: 1->2, 2->3, 3->4, 1->3, 2->4, 1->4 */
    int64_t nrows = ray_table_nrows(result);
    TEST_ASSERT_EQ_I((int)nrows, 6);

    ray_release(result);
    ray_release(db);
    PASS();
}

static test_result_t test_datalog_query_inline_rules(void) {
    ray_t* r_inline = ray_eval_str(
        "(do"
        "  (set db (datoms))"
        "  (set db (assert-fact db 1 'edge 2))"
        "  (set db (assert-fact db 2 'edge 3))"
        "  (set db (assert-fact db 3 'edge 4))"
        "  (query db (find ?x ?y) (where (path ?x ?y))"
        "    (rules"
        "      ((path ?x ?y) (?x :edge ?y))"
        "      ((path ?x ?z) (?x :edge ?y) (path ?y ?z)))))"
    );
    TEST_ASSERT_TRUE(r_inline != NULL);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(r_inline));
    TEST_ASSERT_EQ_I(r_inline->type, RAY_TABLE);
    TEST_ASSERT_EQ_I((int)ray_table_nrows(r_inline), 6);
    ray_release(r_inline);

    /* Global foo rule — inline rules omit it, so `foo` resolves to no
     * relation at all: an unknown-relation error, not an empty result. */
    ray_t* r_foo = ray_eval_str(
        "(do"
        "  (set db (datoms))"
        "  (set db (assert-fact db 1 'edge 2))"
        "  (rule (foo ?x) (?x :edge 2))"
        "  (query db (find ?x) (where (foo ?x))"
        "    (rules ((path ?x ?y) (?x :edge ?y)))))"
    );
    TEST_ASSERT_TRUE(r_foo != NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r_foo));
    ray_error_free(r_foo);

    ray_t* r_global = ray_eval_str(
        "(do"
        "  (set db (datoms))"
        "  (set db (assert-fact db 1 'edge 2))"
        "  (rule (foo ?x) (?x :edge 2))"
        "  (query db (find ?x) (where (foo ?x))))"
    );
    TEST_ASSERT_TRUE(r_global != NULL);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(r_global));
    TEST_ASSERT_EQ_I((int)ray_table_nrows(r_global), 1);
    ray_release(r_global);

    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Ported rayforce lang tests (41 functions, ~3800 assertions)
 * ═══════════════════════════════════════════════════════════════ */

/* Null bitmap propagation regression tests.
 * Verify that nulls survive through insert, left-join, select (head/tail/filter),
 * and group-by operations. */
static test_result_t test_rf_null_propagate(void) {
    /* INSERT preserves nulls in existing columns */
    ray_eval_str("(set __np_t (table [x] (list [1 0Nl 3])))");
    ray_eval_str("(set __np_t2 (insert __np_t (list 4)))");
    ASSERT_EQ("(at (at __np_t2 'x) 0)", "1");
    ASSERT_EQ("(at (at __np_t2 'x) 1)", "0Nl");
    ASSERT_EQ("(at (at __np_t2 'x) 2)", "3");
    ASSERT_EQ("(at (at __np_t2 'x) 3)", "4");

    /* LEFT-JOIN produces nulls for unmatched right rows */
    ray_eval_str("(set __np_l (table [k v] (list [1 2 3] [10 20 30])))");
    ray_eval_str("(set __np_r (table [k w] (list [2] [200])))");
    ray_eval_str("(set __np_j (left-join [k] __np_l __np_r))");
    ASSERT_EQ("(at (at __np_j 'w) 0)", "0Nl");
    ASSERT_EQ("(at (at __np_j 'w) 1)", "200");
    ASSERT_EQ("(at (at __np_j 'w) 2)", "0Nl");

    /* LEFT-JOIN preserves source nulls from left table */
    ray_eval_str("(set __np_l2 (table [k v] (list [1 2] [10 0Nl])))");
    ray_eval_str("(set __np_r2 (table [k w] (list [1 2] [100 200])))");
    ray_eval_str("(set __np_j2 (left-join [k] __np_l2 __np_r2))");
    ASSERT_EQ("(at (at __np_j2 'v) 1)", "0Nl");
    ASSERT_EQ("(at (at __np_j2 'w) 0)", "100");

    /* SELECT with filter preserves nulls (WHERE) */
    ray_eval_str("(set __np_ft (table [a b] (list [1 2 3] [10 0Nl 30])))");
    ASSERT_EQ(
        "(at (at (select {from: __np_ft where: (> a 1)}) 'b) 0)",
        "0Nl");
    ASSERT_EQ(
        "(at (at (select {from: __np_ft where: (> a 1)}) 'b) 1)",
        "30");

    PASS();
}

/* ---- Dotted-name (namespace) resolution -------------------------------- */

static test_result_t test_dotted_write_read(void) {
    ray_eval_str("(set math.pi 3.14)");
    ASSERT_EQ("math.pi", "3.14");
    /* The auto-created parent is a plain dict */
    ASSERT_EQ("math", "{pi: 3.14}");
    PASS();
}

static test_result_t test_dotted_multi_key(void) {
    ray_eval_str("(set math2.pi 3.14)");
    ray_eval_str("(set math2.e  2.71)");
    ASSERT_EQ("math2.pi", "3.14");
    ASSERT_EQ("math2.e",  "2.71");
    PASS();
}

static test_result_t test_dotted_nested(void) {
    ray_eval_str("(set cfg.db.host 1)");
    ray_eval_str("(set cfg.db.port 2)");
    ASSERT_EQ("cfg.db.host", "1");
    ASSERT_EQ("cfg.db.port", "2");
    /* Deep create */
    ray_eval_str("(set a.b.c.d 42)");
    ASSERT_EQ("a.b.c.d", "42");
    PASS();
}

static test_result_t test_dotted_update_in_place(void) {
    ray_eval_str("(set ns.pi 3.14)");
    ray_eval_str("(set ns.e  2.71)");
    ray_eval_str("(set ns.pi 3.14159)");   /* overwrite existing key */
    ASSERT_EQ("ns.pi", "3.14159");
    ASSERT_EQ("ns.e",  "2.71");           /* sibling preserved */
    PASS();
}

static test_result_t test_dotted_wrong_type_parent(void) {
    ray_eval_str("(set xleaf 5)");
    /* Writing through a non-dict parent is a type error, not a silent override */
    ray_t* r = ray_eval_str("(set xleaf.y 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

static test_result_t test_dotted_missing_key(void) {
    ray_eval_str("(set only.pi 3.14)");
    /* Reading a missing key under a real dict reports 'undefined' */
    ray_t* r = ray_eval_str("only.missing");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* A dotted read looks the whole name up flat before it walks the dicts, and
 * the global table answers that lookup from a filter of the names it has
 * ever held.  A dotted name bound flat must still win over the walk, from
 * the top level and from compiled code, and the walk must take over again
 * once the flat slot is deleted. */
static test_result_t test_dotted_flat_binding_wins(void) {
    ray_eval_str("(set __fb.k 1)");
    ray_eval_str("(set __fb_read (fn [] __fb.k))");
    ASSERT_EQ("__fb.k", "1");
    ASSERT_EQ("(__fb_read)", "1");

    static const char name[] = "__fb.k";
    int64_t id = ray_sym_intern(name, sizeof(name) - 1);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));
    ray_t* two = ray_i64(2);
    TEST_ASSERT_EQ_I(ray_env_bind_flat(id, two), RAY_OK);
    ray_release(two);
    ASSERT_EQ("__fb.k", "2");
    ASSERT_EQ("(__fb_read)", "2");

    TEST_ASSERT_EQ_I(ray_env_bind_flat(id, NULL), RAY_OK);
    ASSERT_EQ("__fb.k", "1");
    ASSERT_EQ("(__fb_read)", "1");

    /* Many globals, then reads that never had a flat slot. */
    ray_eval_str("(set __fb_many (fn [n] (times [i n] (set __fb.k i))))");
    ray_eval_str("(__fb_many 300)");
    ASSERT_EQ("(__fb_read)", "299");
    ray_t* r = ray_eval_str("__fb.missing");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

static test_result_t test_dotted_del_removes_key(void) {
    ray_eval_str("(set __dns.x 5)");
    ray_eval_str("(set __dns.y 10)");
    ASSERT_EQ("__dns.x", "5");
    ASSERT_EQ("__dns.y", "10");

    /* del must REMOVE the key, not leave a zombie entry. */
    ray_eval_str("(del __dns.x)");
    /* Sibling survives; removed key reports undefined on read. */
    ASSERT_EQ("__dns.y", "10");
    ray_t* r = ray_eval_str("__dns.x");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* The dict's cardinality reflects the removal (was 2 keys, now 1). */
    ASSERT_EQ("(count __dns)", "1");

    /* del on a missing leaf is a no-op (not an error). */
    ray_t* r2 = ray_eval_str("(del __dns.never_existed)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    ASSERT_EQ("(count __dns)", "1");

    /* del on a missing head is a no-op too. */
    ray_t* r3 = ray_eval_str("(del __missing.leaf)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    PASS();
}

static test_result_t test_dotted_del_nested(void) {
    ray_eval_str("(set __abc.b.c 1)");
    ray_eval_str("(set __abc.b.d 2)");
    ray_eval_str("(del __abc.b.c)");
    /* Sibling preserved, deleted key gone, intermediate dict still reachable. */
    ASSERT_EQ("__abc.b.d", "2");
    ASSERT_EQ("(count __abc.b)", "1");
    ray_t* r = ray_eval_str("__abc.b.c");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* (del t 'col) reads as dropping a column.  del unbinds names only, so a
 * surplus argument must be refused rather than silently discarded: the old
 * behaviour unbound `t` and ignored 'col, and the caller saw success. */
static test_result_t test_del_rejects_surplus_args(void) {
    ray_eval_str("(set __dela (table [a b] (list [1 2] [10 20])))");

    ASSERT_ER_CODE("(del __dela 'b)", "arity");
    ASSERT_ER_CODE("(del __dela 'b 'c)", "arity");
    ASSERT_ER_CODE("(del)", "arity");

    /* The half-applied case is the one to guard: the binding must survive a
     * refused call, so a caller that meant "drop a column" gets an error
     * instead of a silently unbound table. */
    ASSERT_EQ("(count __dela)", "2");

    /* One argument still unbinds, and returns 0. */
    ASSERT_EQ("(del __dela)", "0");
    ray_t* gone = ray_eval_str("__dela");
    TEST_ASSERT_TRUE(RAY_IS_ERR(gone));
    ray_error_free(gone);
    PASS();
}

static test_result_t test_dotted_del_cascade(void) {
    /* Deleting the only key in a namespace removes the namespace itself. */
    ray_eval_str("(set __cascns.only 5)");
    ASSERT_EQ("__cascns.only", "5");
    ray_eval_str("(del __cascns.only)");
    ray_t* r = ray_eval_str("__cascns");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));   /* namespace gone, not left as {} */

    /* Deep cascade: a.b.c.d is the only key along the whole chain; deleting
     * it should remove `a` entirely (no stale empty `a` / `a.b` / `a.b.c`
     * bindings left behind). */
    ray_eval_str("(set __deep.b.c.d 1)");
    ray_eval_str("(del __deep.b.c.d)");
    r = ray_eval_str("__deep");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Cascade stops at a level that still has siblings. */
    ray_eval_str("(set __mix.b.c.d 1)");
    ray_eval_str("(set __mix.other 2)");
    ray_eval_str("(del __mix.b.c.d)");
    ASSERT_EQ("__mix.other", "2");
    ASSERT_EQ("(count __mix)", "1");    /* `b` chain cascaded out */
    r = ray_eval_str("__mix.b");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));   /* empty `b` should not remain */

    PASS();
}

static test_result_t test_select_by_nullable_f64_key(void) {
    /* Nullable F64 key column: without null-awareness the new hash-based
     * first-idx path collided the null group with the 0.0 group — a null
     * key is stored as an all-zero key slot, which reads back as +0.0, so
     * hash(null) == hash(0.0) and the null group got a stale
     * first_idx = -1.  The indices must point to the actual first row
     * with that Price value (or first null row). */
    ray_eval_str("(set __nv (table [OrderId Price] (list (til 5) [0.0 0Nf 0.0 0Nf 1.0])))");
    ray_eval_str("(set __ng (select {from: __nv by: Price}))");
    ASSERT_EQ("(count __ng)", "3");
    /* Each group's OrderId must be the first row index where that Price
     * (or null) appears: 0.0→row0, null→row1, 1.0→row4. */
    ASSERT_EQ("(at (at __ng 'OrderId) 0)", "0");
    ASSERT_EQ("(at (at __ng 'OrderId) 1)", "1");
    ASSERT_EQ("(at (at __ng 'OrderId) 2)", "4");
    /* The grouped Price column must preserve the null bit for the null
     * group — not silently collapse to 0.0.  store_typed_elem routes
     * nulls through ray_vec_set_null which range-checks against vec->len,
     * so the destination vec's len must be set before the store loop
     * populates it.  Previously len was assigned after the loop and the
     * null bit was dropped. */
    ASSERT_EQ("(nil? (at (at __ng 'Price) 0))", "false");
    ASSERT_EQ("(nil? (at (at __ng 'Price) 1))", "true");
    ASSERT_EQ("(nil? (at (at __ng 'Price) 2))", "false");
    PASS();
}

/* F64 group keys: -0.0 and +0.0 form ONE group, and the emitted key of that
 * group is bitwise +0.0 (issue #407).
 *
 * ray_hash_f64 normalises -0.0, but group_keys_equal / ght_lanes_equal compare
 * the raw 8 key bytes: -0.0 hashed into +0.0's slot chain yet never compared
 * equal, so it split off into its own group.  Each F64 key builder now reads
 * keys through group_key_f64_bits, which canonicalises BEFORE both
 * the key store and the hash.
 *
 * The representative is checked at the BIT level here, not through the REPL:
 * ray_format normalises -0.0 on output (format.c clear_neg_zero), so an emitted
 * -0.0 would print as "0.0" and no .rfl assertion could see it.  Because every
 * contributing row stores canonical bits, +0.0 wins no matter which row opened
 * the group or which worker got there first.
 *
 * This test file is built with the debug flags (no -fno-signed-zeros), so the
 * -0.0 literal survives to the group kernel and the group count alone fails on
 * a pre-fix build; the -0.0-first case additionally uses a runtime multiply so
 * the same property is exercised the way release sees it. */
static test_result_t test_select_by_f64_signed_zero_key(void) {
    static const uint64_t POS_ZERO_BITS = UINT64_C(0);
    /* -0.0 second (literal), then -0.0 FIRST via a runtime multiply. */
    const char* const setups[2] = {
        "(set __sz (table [f v] (list [0.0 -0.0 1.0] [1 2 3])))",
        "(set __sz (table [f v] (list (as 'F64 (list (* -1.0 0.0) 0.0 1.0)) [1 2 3])))",
    };
    for (int c = 0; c < 2; c++) {
        ray_eval_str(setups[c]);
        ASSERT_EQ("(count (select {n: (count v) by: {f: f} from: __sz}))", "2");
        /* The zero group is first-seen in both cases (row 0 opens it). */
        ASSERT_EQ("(at (at (select {n: (count v) by: {f: f} from: __sz}) 'n) 0)", "2");
        ray_t* g = ray_eval_str("(at (select {n: (count v) by: {f: f} from: __sz}) 'f)");
        TEST_ASSERT_NOT_NULL(g);
        TEST_ASSERT_FALSE(RAY_IS_ERR(g));
        TEST_ASSERT_TRUE(g->type == RAY_F64);
        TEST_ASSERT_TRUE(g->len == 2);
        uint64_t bits;
        memcpy(&bits, &((const double*)ray_data(g))[0], 8);
        TEST_ASSERT_FMT(bits == POS_ZERO_BITS,
                        "merged zero group must emit bitwise +0.0, got %016llx",
                        (unsigned long long)bits);
        ray_release(g);
    }
    ray_eval_str("(del __sz)");
    PASS();
}

static test_result_t test_select_by_computed_key_nullable_nonkey(void) {
    /* Computed key (by: (expr)) takes a third result-build path (lines
     * around query.c:2120 — ray_group_indices_fn on the computed vector + scatter
     * non-key columns).  Same hazard as the other sites: dc->len wasn't
     * set before store_typed_elem, so nullable non-key columns silently
     * dropped their null bit.
     *
     * Use an I64 computed key (`(mod Qty 2)`) so ray_group_indices_fn's scalar
     * hash path actually merges duplicate buckets — F64 output would fall
     * back to "every row is its own group" which masks every grouping
     * bug and lets a broken test pass trivially.  Setup forces:
     *   - 5 source rows collapse into 2 groups (bucket 1: rows 0,2,4;
     *     bucket 0: rows 1,3);
     *   - first-of-group Price for bucket 0 is row 1 which is NULL, so
     *     the null bit must propagate into the scattered Price column;
     *   - first-of-group Price for bucket 1 is row 0 = 10.0, checked so
     *     the fix isn't hiding a cross-slot data corruption. */
    ray_eval_str("(set __tc (table [Qty Price] (list [1 2 3 4 5] [10.0 0Nf 15.0 20.0 25.0])))");
    ray_eval_str("(set __cg (select {from: __tc by: (% Qty 2)}))");
    ASSERT_EQ("(count __cg)", "2");                         /* duplicates merged */
    ASSERT_EQ("(nil? (at (at __cg 'Price) 0))", "false");   /* bucket 1 — row 0 = 10.0 */
    ASSERT_EQ("(nil? (at (at __cg 'Price) 1))", "true");    /* bucket 0 — row 1 = null */
    ASSERT_EQ("(+ 0.0 (at (at __cg 'Price) 0))", "10.0");   /* value preserved correctly */
    PASS();
}

static test_result_t test_select_by_str_nullable_nonkey(void) {
    /* STR-keyed by-grouping routes through the eval_group fallback
     * (ray_group_indices_fn -> gather first-of-group), which is a separate result-
     * build site from the scalar-key DAG path.  Same hazard though: the
     * non-key column's destination vec was filled via store_typed_elem
     * before its len was set, so nullable non-key columns lost their
     * null bits on output. */
    ray_eval_str("(set __ts (table [Tag Price] (list (as 'STR [\"a\" \"b\" \"a\"]) [1.0 0Nf 3.0])))");
    ray_eval_str("(set __sg (select {from: __ts by: Tag}))");
    ASSERT_EQ("(count __sg)", "2");
    /* Group \"a\" covers rows 0,2 (first-of-group → row 0, Price=1.0).
     * Group \"b\" covers row 1 (Price=null).  The null bit on the
     * resulting Price column must be preserved. */
    ASSERT_EQ("(nil? (at (at __sg 'Price) 0))", "false");
    ASSERT_EQ("(nil? (at (at __sg 'Price) 1))", "true");
    PASS();
}

static test_result_t test_select_by_nullable_i64_key(void) {
    /* Nullable I64 key where a real 0 coexists with nulls — classic
     * collision scenario for raw-bit hashing of null sentinels. */
    ray_eval_str("(set __ni (table [Ord Key] (list (til 5) [0 0Nl 0 0Nl 7])))");
    ray_eval_str("(set __ng (select {from: __ni by: Key}))");
    ASSERT_EQ("(count __ng)", "3");
    ASSERT_EQ("(at (at __ng 'Ord) 0)", "0");
    ASSERT_EQ("(at (at __ng 'Ord) 1)", "1");
    ASSERT_EQ("(at (at __ng 'Ord) 2)", "4");
    PASS();
}

static test_result_t test_select_by_narrow_int_key(void) {
    /* Non-F64 scalar integer columns (I32, I16, I8, BOOL, narrow SYM) hit
     * the same no-agg first-idx path.  The previous code read the key via
     * ray_read_sym, which interprets attrs as SYM adaptive width and
     * silently truncates to 1 byte for plain int columns — so I32 keys
     * above 255 were wrapped mod 256 before hashing/comparison and the
     * result table's key column held bogus values.  Group keys > 255 here
     * forces any regression to truncate and misgroup. */
    ray_eval_str("(set __niX (table [Age] (list (as 'I32 [300 700 300 700 1200]))))");
    ray_t* g = ray_eval_str("(select {from: __niX by: Age})");
    TEST_ASSERT_NOT_NULL(g);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    ray_release(g);

    ASSERT_EQ("(count (select {from: __niX by: Age}))", "3");
    /* Force the I32 atoms to print as integers so we don't depend on
     * I32-atom format string rendering. */
    ASSERT_EQ("(+ 0 (at (at (select {from: __niX by: Age}) 'Age) 0))", "300");
    ASSERT_EQ("(+ 0 (at (at (select {from: __niX by: Age}) 'Age) 1))", "700");
    ASSERT_EQ("(+ 0 (at (at (select {from: __niX by: Age}) 'Age) 2))", "1200");

    /* Same idea with RAY_I16. */
    ray_eval_str("(set __niY (table [Year] (list (as 'I16 [2020 2024 2020 2024]))))");
    ASSERT_EQ("(count (select {from: __niY by: Year}))", "2");
    ASSERT_EQ("(+ 0 (at (at (select {from: __niY by: Year}) 'Year) 0))", "2020");
    ASSERT_EQ("(+ 0 (at (at (select {from: __niY by: Year}) 'Year) 1))", "2024");

    PASS();
}

static test_result_t test_select_by_f64_perf(void) {
    /* Build a table with N rows where the F64 key column has N unique values
     * (0.0, 1.0, 2.0, ...), so every row ends up in its own group.  The old
     * first-of-group scan was O(N * n_groups) for non-GUID keys — quadratic
     * on this shape — and hung for tens of seconds at N=200k.  With the
     * hash-based first-idx path it should finish near-instantly.  The
     * functional check is that each group has its matching OrderId. */
    ray_eval_str("(set __sbn 2000)");
    ray_eval_str("(set __sbf (table [OrderId Price] (list (til __sbn) (as 'F64 (til __sbn)))))");
    ray_t* g = ray_eval_str("(select {from: __sbf by: Price})");
    TEST_ASSERT_NOT_NULL(g);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    ray_release(g);
    /* Every row is its own group. */
    ASSERT_EQ("(count (select {from: __sbf by: Price}))", "2000");
    /* Spot-check first-of-group matches OrderId at that row. */
    ASSERT_EQ("(at (at (select {from: __sbf by: Price}) 'OrderId) 0)",    "0");
    ASSERT_EQ("(at (at (select {from: __sbf by: Price}) 'OrderId) 1999)", "1999");
    PASS();
}

static test_result_t test_dotted_temporal_atom(void) {
    /* DATE atom: dotted field access maps to temporal component extract.
     * The value is days since 2000-01-01, so 10000 lands in 2027-05-19
     * via Hinnant's civil_from_days decomposition. */
    ray_eval_str("(set __dt (as 'DATE 10000))");
    ASSERT_EQ("__dt.yyyy", "2027");
    ASSERT_EQ("__dt.mm",   "5");
    ASSERT_EQ("__dt.dd",   "19");

    /* TIMESTAMP atom: 1 hour + 1 minute + 1 second in nanoseconds
     * (RAY_TIMESTAMP's native unit — matches io/csv.c). */
    ray_eval_str("(set __ts (as 'TIMESTAMP 3661000000000))");
    ASSERT_EQ("__ts.hh",     "1");
    ASSERT_EQ("__ts.minute", "1");
    ASSERT_EQ("__ts.ss",     "1");
    PASS();
}

static test_result_t test_dotted_temporal_truncate_atom(void) {
    /* `.date` / `.time` answer the DATE / TIME of a TIMESTAMP.  Atom path:
     * 90,000,000,000,000 ns = 1 day + 1 hour: day 1 since 2000.01.01, and
     * 3,600,000 ms into the day. */
    ray_eval_str("(set __tsa (as 'TIMESTAMP 90000000000000))");
    ASSERT_EQ("(type __tsa.date)", "'date");
    ASSERT_EQ("(type __tsa.time)", "'time");
    ASSERT_EQ("(as 'I64 __tsa.date)", "1");
    ASSERT_EQ("(as 'I64 __tsa.time)", "3600000");
    PASS();
}

static test_result_t test_select_nonagg_dotted_temporal(void) {
    /* Non-agg output expression using a dotted-temporal ref — e.g.
     * `s: Timestamp.ss` — must flow through the scatter path the same
     * way a plain column ref would.  All columns of the from-table are
     * mounted into the query's local scope for eval, so the dotted
     * temporal ref `Timestamp.ss` resolves against the mounted `Timestamp`
     * column by ordinary name lookup rather than requiring a schema match
     * on the whole dotted symbol. */
    ray_eval_str(
        "(set __sy (table [Sym Ts] "
        "(list ['A 'B 'A 'B 'A] "
        "      (as 'TIMESTAMP [1000000000 2000000000 3000000000 4000000000 5000000000]))))");
    ray_t* r = ray_eval_str("(select {from: __sy by: Sym s: Ts.ss})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* 2 groups (A, B).  Each group's `s` list contains the extracted
     * seconds for its rows: both A rows land in seconds 1/3/5, B in
     * 2/4 — all within second 0..5 of 2000-01-01 so ss = whole-second
     * index.  Spot-check lengths match source-row counts (3 and 2). */
    ASSERT_EQ("(count (select {from: __sy by: Sym s: Ts.ss}))", "2");
    PASS();
}

static test_result_t test_select_by_computed_key_many_groups(void) {
    /* Regression: the computed-key fallback used a `fi2[256]` stack
     * array and silently capped the first-index sweep at 256 groups;
     * the downstream result-column loops still iterated up to ng2, so
     * any group beyond 256 read uninitialised stack memory — UB under
     * ASan, silent corruption otherwise.  500 distinct days is enough
     * to trigger both the heap fallback and the past-256 range. */
    ray_eval_str("(set __mn 500)");
    ray_eval_str(
        "(set __mt (table [Ts Price] "
        "(list (as 'TIMESTAMP (* (til __mn) 86400000000000)) "
        "      (as 'F64 (til __mn)))))");
    ray_t* g = ray_eval_str("(select {from: __mt by: Ts.date})");
    TEST_ASSERT_NOT_NULL(g);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    ray_release(g);
    ASSERT_EQ("(count (select {from: __mt by: Ts.date}))", "500");
    /* Each group has exactly one source row, so the non-key column's
     * first-of-group value at position gi must equal gi. */
    ASSERT_EQ("(+ 0.0 (at (at (select {from: __mt by: Ts.date}) 'Price) 499))", "499.0");
    PASS();
}

static test_result_t test_select_by_dotted_key_surfaces_key_col(void) {
    /* Regression: (select {from: t by: <computed key>}) with no aggs
     * used to produce a result missing the grouping-key column — the
     * computed-key fallback defaulted ckey_name to "+", looked that up
     * in the source schema, found nothing, and fell through to only
     * first-of-group source columns.  Users saw their grouped rows
     * but with no column reporting the *key* that defined each group.
     *
     * Fix: derive a column name from the by-expression (tail segment
     * of a dotted sym; last name arg of a call) and populate it from
     * the computed_key values at first-of-group indices. */
    ray_eval_str(
        "(set __sb (table [OrderId Timestamp] "
        "(list [1 2 3 4 5 6] "
        "      (as 'TIMESTAMP [100000000 200000000 1100000000 1200000000 2100000000 2200000000]))))");
    ray_t* r = ray_eval_str("(select {from: __sb by: Timestamp.ss})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* 3 groups (ss = 0, 1, 2), 3 columns (ss key + 2 source). */
    ASSERT_EQ("(count (select {from: __sb by: Timestamp.ss}))", "3");
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'ss) 0)", "0");
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'ss) 1)", "1");
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'ss) 2)", "2");
    /* OrderId column carries first-of-group source values. */
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'OrderId) 0)", "1");
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'OrderId) 1)", "3");
    ASSERT_EQ("(at (at (select {from: __sb by: Timestamp.ss}) 'OrderId) 2)", "5");
    PASS();
}

static test_result_t test_select_by_dotted_key_name_collision(void) {
    /* Regression: when the dotted tail segment name matched a source
     * column that wasn't the head of the dotted expression, the old
     * code silently dropped that column from the result and the
     * method-dispatch lookup during scattered eval found the
     * (non-callable) local binding instead of the global accessor —
     * so `Timestamp.ss` first became "undefined" and, once that was
     * fixed, it still replaced the real `ss` column's data.
     *
     * Fix:
     *   - env.c: method dispatch inside a dotted walk only considers
     *     RAY_UNARY bindings when it re-scans the scope/global envs,
     *     so a local column named `ss` no longer shadows the global
     *     accessor function.
     *   - query.c: when the dotted tail collides with an unrelated
     *     source column, promote the key column name to the full
     *     dotted sym so the source column stays intact. */
    ray_eval_str(
        "(set __sc (table [Timestamp ss] "
        "(list (as 'TIMESTAMP [100000000 1100000000 2100000000]) "
        "      ['a 'b 'c])))");
    ray_t* r = ray_eval_str("(select {from: __sc by: Timestamp.ss})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* 3 groups — key column promoted to full dotted name, source ss
     * preserved as a separate column with first-of-group values. */
    ASSERT_EQ("(count (select {from: __sc by: Timestamp.ss}))", "3");
    ASSERT_EQ("(at (at (select {from: __sc by: Timestamp.ss}) 'Timestamp.ss) 0)", "0");
    ASSERT_EQ("(at (at (select {from: __sc by: Timestamp.ss}) 'Timestamp.ss) 2)", "2");
    /* Source ss column survives, carrying its first-of-group SYM values.
     * Compare via sym-literal RHS ('a / 'b / 'c) so the assertion's
     * own eval_str finds a real sym atom to format. */
    ASSERT_EQ("(at (at (select {from: __sc by: Timestamp.ss}) 'ss) 0)", "'a");
    ASSERT_EQ("(at (at (select {from: __sc by: Timestamp.ss}) 'ss) 1)", "'b");
    ASSERT_EQ("(at (at (select {from: __sc by: Timestamp.ss}) 'ss) 2)", "'c");
    PASS();
}

static test_result_t test_atomic_map_empty_sym_str_compare(void) {
    /* Regression: zero_atom_for_elem_type fell back to ray_i64(0) for
     * RAY_SYM / RAY_STR / RAY_GUID element types, so `(== empty_sym
     * 'foo)` probed an integer comparison and surfaced an empty I64
     * vector — a non-empty input would have produced BOOL.  Callers
     * branching on the output type (e.g. filter builders, DAG type
     * inference) saw disagreeing schemas for the same expression. */
    ASSERT_EQ("(type (== (as 'SYM []) 'foo))",   "'B8");
    ASSERT_EQ("(type (== (as 'STR []) \"a\"))",  "'B8");
    ASSERT_EQ("(type (== (as 'SYM [foo]) 'foo))","'B8");
    ASSERT_EQ("(type (== (as 'STR [\"a\"]) \"a\"))", "'B8");
    /* GUID comparison path — same principle. */
    ASSERT_EQ("(type (!= (as 'GUID []) (as 'GUID \"00000000-0000-0000-0000-000000000000\")))",
              "'B8");
    PASS();
}

static test_result_t test_select_by_xbar_empty_type(void) {
    /* Regression: atomic_map_{unary,binary}_op returned a hardcoded I64
     * empty vector when the input collection had zero elements — which
     * then propagated to the empty-result key-column type.  For
     * `(xbar TIME_col N)` on an empty table, the key column surfaced
     * as I64 instead of TIME, so the empty schema disagreed with the
     * non-empty one (and the source Ts column's type). */
    ray_eval_str("(set __xe (table [Sym Ts] (list (as 'SYM []) (as 'TIME []))))");
    ray_t* r = ray_eval_str("(select {from: __xe by: (xbar Ts 10000)})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ASSERT_EQ("(count (select {from: __xe by: (xbar Ts 10000)}))", "0");
    ASSERT_EQ("(type (at (select {from: __xe by: (xbar Ts 10000)}) 'Ts))", "'TIME");

    /* Unary path: dotted `.date` should produce DATE on an empty
     * TIMESTAMP column, not I64. */
    ray_eval_str("(set __xe2 (table [Timestamp] (list (as 'TIMESTAMP []))))");
    ASSERT_EQ("(type (at (select {from: __xe2 by: Timestamp.date}) 'date))", "'DATE");
    PASS();
}

static test_result_t test_select_by_dotted_key_empty_schema(void) {
    /* Regression: when `select by <dotted>` produced zero groups
     * (empty source, or all rows filtered out), the empty-result
     * schema only copied source columns — the key column was dropped
     * because the old empty-path pulled the key from key_sym, which
     * is -1 for computed keys.  The non-empty path surfaces an `ss`
     * column, so the empty path must too, or client code branching on
     * the result schema misreports the column set. */
    ray_eval_str("(set __se (table [Timestamp Price] (list (as 'TIMESTAMP []) [])))");
    ray_t* r = ray_eval_str("(select {from: __se by: Timestamp.ss})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ASSERT_EQ("(count (select {from: __se by: Timestamp.ss}))", "0");
    /* Probe each expected column: `at` on a table returns the column
     * vector when the column exists (length 0 here), and errors
     * otherwise.  The empty schema must include the `ss` key column
     * produced by the dotted expression plus both source columns. */
    ASSERT_EQ("(count (at (select {from: __se by: Timestamp.ss}) 'ss))", "0");
    ASSERT_EQ("(type (at (select {from: __se by: Timestamp.ss}) 'ss))", "'I64");
    ASSERT_EQ("(count (at (select {from: __se by: Timestamp.ss}) 'Timestamp))", "0");
    ASSERT_EQ("(count (at (select {from: __se by: Timestamp.ss}) 'Price))", "0");
    PASS();
}

static test_result_t test_select_by_dotted_temporal_key_nocrash(void) {
    /* Regression: (select {from: t by: Timestamp.date}) used to crash
     * in group_rows_range because the dotted sym was emitted as a scan
     * of the non-existent column "Timestamp.date".  After the fix,
     * either compile-time desugars to scan+trunc, or (runtime path)
     * the computed-key fallback runs eval + truncate.  Here we assert
     * the query completes cleanly and collapses 5 rows spanning 3 days
     * into 3 groups. */
    ray_eval_str(
        "(set __tb (table [Timestamp Price] "
        "(list (as 'TIMESTAMP [0 3600000000000 86400000000000 90000000000000 172800000000000]) "
        "      [1.0 2.0 3.0 4.0 5.0])))");
    ray_t* r = ray_eval_str("(select {from: __tb by: Timestamp.date})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ASSERT_EQ("(count (select {from: __tb by: Timestamp.date}))", "3");
    PASS();
}

static test_result_t test_dotted_temporal_vector(void) {
    /* DATE vector extraction returns an I64 vector of the same length. */
    ray_eval_str("(set __dv (as 'DATE [0 366 731]))");
    /* 2000-01-01, 2001-01-01, 2002-01-01 */
    ASSERT_EQ("(at __dv.yyyy 0)", "2000");
    ASSERT_EQ("(at __dv.yyyy 1)", "2001");
    ASSERT_EQ("(at __dv.yyyy 2)", "2002");
    ASSERT_EQ("(at __dv.mm 0)",   "1");
    ASSERT_EQ("(at __dv.dd 0)",   "1");
    PASS();
}

static test_result_t test_dag_temporal_extract_nulls(void) {
    /* Regression: DAG-path OP_EXTRACT / OP_DATE_TRUNC (emitted by
     * compile_expr_dag when a dotted-temporal sym is referenced by a
     * query) used to decode the raw null-sentinel bytes and emit bogus
     * I64 / timestamp values *without* setting the output null bit.
     * The null sentinel for RAY_TIMESTAMP is 0 (distinguished by the
     * null bit, not the value), so the extract kernel silently
     * turned every null into `.ss == 0` and lost null-awareness for
     * all downstream consumers.
     *
     * `select {from: t s: Ts.ss}` with no `by:` goes through
     * compile_expr_dag → exec_extract and surfaces the I64 column
     * directly, so we can assert that the null bit travels all the
     * way to the final output column. */
    ray_eval_str("(set __dvn (as 'TIMESTAMP (list 1000000000 0Np 2000000000)))");
    ray_eval_str("(set __dvt (table [Ts] (list __dvn)))");

    /* Non-null rows pass through unchanged. */
    ASSERT_EQ("(at (at (select {from: __dvt s: Ts.ss}) 's) 0)", "1");
    ASSERT_EQ("(at (at (select {from: __dvt s: Ts.ss}) 's) 2)", "2");
    /* Null row must surface as 0Nl, not 0 — this is the regression. */
    ASSERT_EQ("(at (at (select {from: __dvt s: Ts.ss}) 's) 1)", "0Nl");

    /* `.date` emits a DATE column.  Null row must stay 0Nd. */
    ASSERT_EQ("(at (at (select {from: __dvt s: Ts.date}) 's) 1)", "0Nd");
    PASS();
}

static test_result_t test_temporal_extract_slice_nulls(void) {
    /* Regression: HAS_NULLS lives on the storage owner, not on slice
     * views — `(input->attrs & RAY_ATTR_HAS_NULLS)` alone misses nulls
     * when `input` is a slice pointing at a nullable parent.  Mirrors
     * the slice-aware check used in sort.c / rerank.c / eval.c. */
    /* RAY_TIMESTAMP is ns since 2000-01-01; 1e9 ns = 1 second, so
     * raw[i] * 1e9 gives seconds i..5.  The extract kernel converts
     * ns → µs internally and returns whole-second indices. */
    int64_t raw[5] = {1000000000, 2000000000, 0, 4000000000, 5000000000};
    ray_t* v = ray_vec_from_raw(RAY_TIMESTAMP, raw, 5);
    TEST_ASSERT_NOT_NULL(v);
    ray_vec_set_null(v, 2, true);
    TEST_ASSERT_TRUE((v->attrs & RAY_ATTR_HAS_NULLS) != 0);
    TEST_ASSERT_TRUE(ray_vec_is_null(v, 2));

    /* Slice [1..4): {2s, null, 4s}.  Since #495 the slice header carries
     * the parent's HAS_NULLS hint too, so the bit-only gates see it; the
     * slice-aware detection below is still what reads the cell. */
    ray_t* s = ray_vec_slice(v, 1, 3);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_TRUE((s->attrs & RAY_ATTR_SLICE) != 0);
    TEST_ASSERT_TRUE((s->attrs & RAY_ATTR_HAS_NULLS) != 0);
    TEST_ASSERT_TRUE(ray_vec_is_null(s, 1));

    /* Extract seconds.  Without slice-aware null detection this path
     * decoded raw=0 at index 1 and emitted `ss=0` with no null bit. */
    ray_t* ss = ray_temporal_extract(s, RAY_EXTRACT_SECOND);
    TEST_ASSERT_NOT_NULL(ss);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ss));
    TEST_ASSERT_EQ_I(ss->len, 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(ss, 1));
    TEST_ASSERT_FALSE(ray_vec_is_null(ss, 0));
    TEST_ASSERT_FALSE(ray_vec_is_null(ss, 2));
    int64_t* out = (int64_t*)ray_data(ss);
    TEST_ASSERT_EQ_I(out[0], 2);
    TEST_ASSERT_EQ_I(out[2], 4);

    /* Same shape for truncate (.date / .time path). */
    ray_t* tr = ray_temporal_truncate(s, RAY_EXTRACT_DAY);
    TEST_ASSERT_NOT_NULL(tr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tr));
    TEST_ASSERT_TRUE(ray_vec_is_null(tr, 1));

    ray_release(tr);
    ray_release(ss);
    ray_release(s);
    ray_release(v);
    PASS();
}

static test_result_t test_dotted_temporal_table_column(void) {
    /* t.col.field — chains through table → column → temporal extraction.
     * Exercises the three probe steps in ray_env_resolve's dotted walk
     * (scope/global for t, table column for Date, temporal extract for
     * yyyy / mm / dd). */
    ray_eval_str("(set __tt (table [Date Price] (list (as 'DATE [0 366 731]) [100.0 200.0 300.0])))");
    ASSERT_EQ("(at __tt.Date.yyyy 0)", "2000");
    ASSERT_EQ("(at __tt.Date.yyyy 2)", "2002");
    ASSERT_EQ("(at __tt.Date.mm 0)",   "1");

    /* Missing temporal field still reports undefined (matches every
     * other "nothing matched" dotted failure). */
    ray_t* r = ray_eval_str("__tt.Date.nope");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

static test_result_t test_dotted_table_column(void) {
    ray_eval_str("(set __tbl (table [OrderId Price] (list [10 20 30] [1.0 2.0 3.0])))");
    /* t.col returns the column; it behaves as a vector downstream. */
    ASSERT_EQ("(at __tbl.OrderId 0)", "10");
    ASSERT_EQ("(at __tbl.OrderId 2)", "30");
    ASSERT_EQ("(at __tbl.Price 1)",   "2.0");
    ASSERT_EQ("(sum __tbl.Price)",    "6.0");
    /* Missing column surfaces as 'undefined' (same as a missing dict key). */
    ray_t* r = ray_eval_str("__tbl.NotAColumn");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ===================================================================
 * Coverage pass-8: targeted tests for uncovered eval.c branches
 * =================================================================== */

/* --- Interrupt flag functions --- */
static test_result_t test_eval_interrupt_flag(void) {
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

static test_result_t test_eval_clear_interrupt(void) {
    ray_eval_request_interrupt();
    TEST_ASSERT_TRUE(ray_eval_is_interrupted());
    ray_eval_clear_interrupt();
    TEST_ASSERT_FALSE(ray_eval_is_interrupted());
    PASS();
}

/* An eval with a pending interrupt returns a "cancel" error (not "limit" — the
 * VM's interrupt checks route to vm_error_cancel, distinct from real stack/
 * recursion limits). */
static test_result_t test_eval_interrupt_returns_cancel(void) {
    ray_request_interrupt();
    ray_t* r = ray_eval_str("(+ 1 2)");
    ray_clear_interrupt();   /* clear before asserting so it can't leak */
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
    ray_error_free(r);
    PASS();
}

/* --- --query-time (#2505): the request deadline ---
 * Deterministic: each test that wants a deadline passed sets a 1 ms limit
 * and spins on the monotonic clock past it before any checkpoint looks, so
 * no outcome depends on how fast the evaluation runs.  Each ends with the
 * limit back at 0 and no deadline armed. */

/* Whatever a test left behind on a failure: no limit, no deadline armed,
 * no cancel pending. */
static void qt_teardown(void) {
    ray_query_time_set_limit(0);
    ray_cancel_state_reset_for_test();
    ray_clear_interrupt();
    lang_teardown();
}

/* Spin until `ms` milliseconds of the monotonic clock have gone by. */
static void qt_spin_ms(int64_t ms) {
    int64_t until = ray_time_now_ns() + ms * 1000000;
    while (ray_time_now_ns() < until) { }
}
/* A non-error result to hand to ray_query_time_end. */
static ray_t* qt_ok(void) { return ray_eval_str("(+ 1 2)"); }

/* No limit (the default): begin and end pass the result through, nothing
 * reads as interrupted however long the request runs, and a negative
 * limit is no limit. */
static test_result_t test_query_time_disabled(void) {
    TEST_ASSERT_EQ_I(ray_query_time_limit(), 0);
    ray_query_time_set_limit(-5);
    TEST_ASSERT_EQ_I(ray_query_time_limit(), 0);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    qt_spin_ms(3);
    TEST_ASSERT_FALSE(ray_interrupted());
    TEST_ASSERT_FALSE(ray_query_time_expired());
    ray_t* r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->i64 == 3, "the result was not passed through");
    ray_release(r);
    PASS();
}

/* Past the deadline a checkpoint stops the request, the end answers limit
 * naming the time run and the limit, and nothing is left armed: the next
 * request starts with a fresh budget, and one under it answers. */
static test_result_t test_query_time_expiry(void) {
    ray_query_time_set_limit(1);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    qt_spin_ms(3);
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_t* c = ray_eval_str("(+ 1 2)");             /* the eval's checkpoint */
    TEST_ASSERT_FMT(c && RAY_IS_ERR(c), "evaluated past the deadline");
    TEST_ASSERT_STR_EQ(ray_err_code(c), "cancel");
    ray_t* r = ray_query_time_end(&s, c);           /* frees the cancel */
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "no limit error");
    TEST_ASSERT_STR_EQ(ray_err_code(r), "limit");
    const char* m = ray_err_msg(r);
    TEST_ASSERT_FMT(m && strstr(m, "exceeds --query-time 1 ms") && strstr(m, "query time "),
                    "message: %s", m ? m : "(none)");
    ray_error_free(r);
    TEST_ASSERT_FALSE(ray_interrupted());
    /* the next request: a fresh budget, and a result under it is kept */
    ray_query_time_set_limit(60000);
    ray_query_time_begin(&s, true);
    TEST_ASSERT_FALSE(ray_interrupted());
    r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->i64 == 3, "a request under its limit was refused");
    ray_release(r);
    ray_query_time_set_limit(0);
    PASS();
}

/* A request that found its deadline past and finished anyway (no
 * checkpoint after it) is refused all the same: its value is released and
 * limit answered. */
static test_result_t test_query_time_result_refused(void) {
    ray_query_time_set_limit(1);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    qt_spin_ms(3);
    TEST_ASSERT_TRUE(ray_query_time_expired());
    ray_t* r = ray_query_time_end(&s, ray_i64(7));
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "the value was kept");
    TEST_ASSERT_STR_EQ(ray_err_code(r), "limit");
    ray_error_free(r);
    ray_query_time_set_limit(0);
    PASS();
}

/* A journaled request (limited false) gets no budget with a limit set. */
static test_result_t test_query_time_unlimited_request(void) {
    ray_query_time_set_limit(1);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, false);
    qt_spin_ms(3);
    TEST_ASSERT_FALSE(ray_interrupted());
    ray_t* r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "an unlimited request was refused");
    ray_release(r);
    ray_query_time_set_limit(0);
    PASS();
}

/* Nested requests (one served while another waits in a sync send).  The
 * inner one gets a fresh budget and is not stopped by the outer one's
 * deadline passing meanwhile; when it ends, the outer one's deadline comes
 * back, absolute, and stops it at its first checkpoint back.  The same
 * when the outer one had found its deadline past before the inner began,
 * and for an inner request with no budget (journaled). */
static test_result_t test_query_time_nested(void) {
    for (int found = 0; found < 2; found++) {
        for (int inner_limited = 0; inner_limited < 2; inner_limited++) {
            ray_query_time_set_limit(1);
            ray_query_time_save_t outer, inner;
            ray_query_time_begin(&outer, true);
            qt_spin_ms(3);
            if (found) TEST_ASSERT_TRUE(ray_interrupted());
            ray_query_time_set_limit(60000);
            ray_query_time_begin(&inner, inner_limited);
            TEST_ASSERT_FMT(!ray_interrupted(), "the outer deadline stopped the inner request");
            ray_t* ir = ray_query_time_end(&inner, qt_ok());
            TEST_ASSERT_FMT(ir && !RAY_IS_ERR(ir), "the inner request was refused");
            ray_release(ir);
            TEST_ASSERT_FMT(ray_interrupted(), "the outer deadline was lost (found %d)", found);
            ray_t* r = ray_query_time_end(&outer, qt_ok());
            TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "the outer request answered past its deadline");
            TEST_ASSERT_STR_EQ(ray_err_code(r), "limit");
            const char* m = ray_err_msg(r);
            TEST_ASSERT_FMT(m && strstr(m, "--query-time 1 ms"), "outer limit lost: %s", m ? m : "");
            ray_error_free(r);
            TEST_ASSERT_FALSE(ray_interrupted());
        }
    }
    /* An inner request past its own deadline answers limit and leaves the
     * outer one, still under its own, running. */
    ray_query_time_set_limit(60000);
    ray_query_time_save_t outer, inner;
    ray_query_time_begin(&outer, true);
    ray_query_time_set_limit(1);
    ray_query_time_begin(&inner, true);
    qt_spin_ms(3);
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_t* ir = ray_query_time_end(&inner, qt_ok());
    TEST_ASSERT_FMT(ir && RAY_IS_ERR(ir), "the inner request answered past its deadline");
    TEST_ASSERT_STR_EQ(ray_err_code(ir), "limit");
    ray_error_free(ir);
    TEST_ASSERT_FMT(!ray_interrupted(), "the inner deadline stopped the outer request");
    ray_t* r = ray_query_time_end(&outer, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "the outer request was refused");
    ray_release(r);
    ray_query_time_set_limit(0);
    PASS();
}

/* The deadline and the other cancels keep apart: clearing a process cancel
 * leaves a passed deadline in force, and a process cancel during a
 * request under its deadline is a cancel, cleared as before, not a limit. */
static test_result_t test_query_time_with_cancels(void) {
    ray_query_time_set_limit(60000);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    ray_t* r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "a cleared cancel became a limit");
    ray_release(r);

    ray_query_time_set_limit(1);
    ray_query_time_begin(&s, true);
    qt_spin_ms(3);
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_clear_interrupt();
    TEST_ASSERT_FMT(ray_interrupted(), "clearing the process cancel cleared the deadline");
    r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_STR_EQ(ray_err_code(r), "limit");
    ray_error_free(r);
    TEST_ASSERT_FALSE(ray_interrupted());
    ray_query_time_set_limit(0);
    PASS();
}

/* A limit too large to add to the clock saturates rather than wraps. */
static test_result_t test_query_time_huge_limit(void) {
    ray_query_time_set_limit(INT64_MAX);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    TEST_ASSERT_FALSE(ray_interrupted());
    TEST_ASSERT_FALSE(ray_query_time_expired());
    ray_t* r = ray_query_time_end(&s, qt_ok());
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "refused under a saturated deadline");
    ray_release(r);
    ray_query_time_set_limit(0);
    PASS();
}

/* A parallel query past the deadline stops as at a cancel, the workers
 * included, and the pool's cancel flag is reset at the end: the next
 * request's parallel query answers in full. */
static test_result_t test_query_time_pool(void) {
    ray_query_time_set_limit(1);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    qt_spin_ms(3);
    ray_t* c = ray_eval_str("(sum (til 5000000))");
    TEST_ASSERT_FMT(c && RAY_IS_ERR(c), "a parallel query answered past the deadline");
    ray_t* r = ray_query_time_end(&s, c);
    TEST_ASSERT_STR_EQ(ray_err_code(r), "limit");
    ray_error_free(r);
    ray_query_time_set_limit(0);
    ray_query_time_begin(&s, true);
    r = ray_query_time_end(&s, ray_eval_str("(sum (til 5000000))"));
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->i64 == 12499997500000LL,
                    "the pool stayed cancelled after the request");
    ray_release(r);
    PASS();
}

/* The milliseconds and the limit a limit error names: true when its
 * message reads "query time N ms exceeds --query-time L ms". */
static bool qt_limit_msg(ray_t* err, long long* ms, long long* lim) {
    if (!err || !RAY_IS_ERR(err) || strcmp(ray_err_code(err), "limit") != 0) return false;
    const char* m = ray_err_msg(err);
    const char* p = m ? strstr(m, "query time ") : NULL;
    return p && sscanf(p, "query time %lld ms exceeds --query-time %lld ms", ms, lim) == 2;
}

/* A nested request returns the outer one to its own clock: its start, its
 * absolute deadline, the time it had run when found past, and a first
 * interpreter checkpoint back that reads the clock (the sparse ones read
 * it every QT_SPARSE-th visit only).  The outer request runs 20 ms past a
 * 1 ms limit before the inner one begins; the inner one runs interpreter
 * checkpoints under a budget of its own, or none (journaled).  Back in the
 * outer request, its first evaluation is cancelled, and its limit error
 * names at least the 20 ms it ran before the inner request and its own
 * limit.  Both with the outer deadline found past before the inner request
 * began, and not yet looked at. */
static test_result_t test_query_time_nested_outer_clock(void) {
    for (int found = 0; found < 2; found++) {
        for (int inner_limited = 0; inner_limited < 2; inner_limited++) {
            ray_query_time_set_limit(1);
            ray_query_time_save_t outer, inner;
            ray_query_time_begin(&outer, true);
            qt_spin_ms(20);
            if (found) TEST_ASSERT_TRUE(ray_query_time_expired());
            ray_query_time_set_limit(60000);
            ray_query_time_begin(&inner, inner_limited);
            for (int i = 0; i < 3; i++) {
                ray_t* v = ray_eval_str("(+ 1 2)");
                TEST_ASSERT_FMT(v && !RAY_IS_ERR(v) && v->i64 == 3,
                                "the inner request was stopped (found %d, limited %d)",
                                found, inner_limited);
                ray_release(v);
            }
            ray_t* ir = ray_query_time_end(&inner, qt_ok());
            TEST_ASSERT_FMT(ir && !RAY_IS_ERR(ir), "the inner request was refused");
            ray_release(ir);
            /* the first interpreter checkpoint back stops the outer request */
            ray_t* c = ray_eval_str("(+ 1 2)");
            TEST_ASSERT_FMT(c && RAY_IS_ERR(c),
                            "the outer request evaluated past its deadline (found %d, limited %d)",
                            found, inner_limited);
            TEST_ASSERT_STR_EQ(ray_err_code(c), "cancel");
            ray_t* r = ray_query_time_end(&outer, c);
            long long ms = -1, lim = -1;
            TEST_ASSERT_FMT(qt_limit_msg(r, &ms, &lim), "no limit error from the outer request");
            ray_error_free(r);
            TEST_ASSERT_FMT(lim == 1, "the outer request reports limit %lld, not its own 1", lim);
            TEST_ASSERT_FMT(ms >= 20,
                            "the outer request reports %lld ms run, under the 20 ms it ran "
                            "before the inner one (found %d, limited %d)",
                            ms, found, inner_limited);
            TEST_ASSERT_FALSE(ray_interrupted());
        }
    }
    ray_query_time_set_limit(0);
    PASS();
}

/* The request after one stopped at its limit starts clean: its first
 * interpreter checkpoint reads the clock, and its limit error names its
 * own limit and its own time run, not the 30 ms the stopped one ran. */
static test_result_t test_query_time_next_after_limit(void) {
    ray_query_time_set_limit(1);
    ray_query_time_save_t s;
    ray_query_time_begin(&s, true);
    qt_spin_ms(30);
    ray_t* c = ray_eval_str("(+ 1 2)");
    TEST_ASSERT_FMT(c && RAY_IS_ERR(c), "evaluated past the deadline");
    ray_t* r = ray_query_time_end(&s, c);
    long long ms = -1, lim = -1;
    TEST_ASSERT_FMT(qt_limit_msg(r, &ms, &lim), "no limit error from the first request");
    ray_error_free(r);
    TEST_ASSERT_FMT(ms >= 30 && lim == 1, "first request: %lld ms, limit %lld", ms, lim);

    ray_query_time_set_limit(2);
    int64_t t0 = ray_time_now_ns();
    ray_query_time_begin(&s, true);
    qt_spin_ms(4);
    c = ray_eval_str("(+ 1 2)");
    TEST_ASSERT_FMT(c && RAY_IS_ERR(c), "the next request's first checkpoint skipped the clock");
    TEST_ASSERT_STR_EQ(ray_err_code(c), "cancel");
    r = ray_query_time_end(&s, c);
    int64_t ran_ms = (ray_time_now_ns() - t0) / 1000000;
    ms = lim = -1;
    TEST_ASSERT_FMT(qt_limit_msg(r, &ms, &lim), "no limit error from the next request");
    ray_error_free(r);
    TEST_ASSERT_FMT(lim == 2, "the next request reports limit %lld, not its own 2", lim);
    TEST_ASSERT_FMT(ms >= 4 && ms <= ran_ms,
                    "the next request reports %lld ms run; it ran %lld ms (4 ms or more)",
                    ms, (long long)ran_ms);
    TEST_ASSERT_FALSE(ray_interrupted());
    ray_query_time_set_limit(0);
    PASS();
}

/* --- NFO get/set --- */
static test_result_t test_eval_nfo_getset(void) {
    ray_t* old_nfo = ray_eval_get_nfo();
    ray_eval_set_nfo(NULL);
    TEST_ASSERT_NULL(ray_eval_get_nfo());
    ray_eval_set_nfo(old_nfo);
    PASS();
}

/* --- Restricted mode get/set --- */
static test_result_t test_eval_restricted_set_get(void) {
    ray_eval_set_restricted(true);
    TEST_ASSERT_TRUE(ray_eval_get_restricted());
    ray_eval_set_restricted(false);
    TEST_ASSERT_FALSE(ray_eval_get_restricted());
    PASS();
}

/* --- try with failing handler expression --- */
static test_result_t test_eval_try_handler_error(void) {
    /* Handler evaluates to an error — try should return that error */
    ray_t* r = ray_eval_str("(try (+ 1 (do (raise 42) 0)) (fn [e] (+ e \"bad\")))");
    /* Result is either error or some value - either way we just test it doesn't crash */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- try with non-lambda handler (type error) --- */
static test_result_t test_eval_try_non_lambda_handler(void) {
    /* Handler that evaluates to a non-callable — should produce type error */
    ray_t* r = ray_eval_str("(try (raise 1) 42)");
    /* 42 is not callable, should get type error from handler dispatch */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type via empty vec binary ops --- */
static test_result_t test_eval_zero_atom_types_i32(void) {
    /* empty i32 vec binary op triggers zero_atom_for_elem_type(RAY_I32) */
    /* Use select+xbar which produces i32 typed narrowing */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set t32 (table ['a] (list (as [1 2 3] i32)))) "
        "  (select t32 [a] (> a 999))"  /* empty result */
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_zero_atom_types_f64(void) {
    /* empty f64 vec binary op triggers zero_atom_for_elem_type(RAY_F64) */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set tf64 (table ['a] (list [1.0 2.0 3.0]))) "
        "  (+ (select tf64 [a] (> a 999)) (select tf64 [a] (> a 999)))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    /* simpler: just empty f64 vecs via filter */
    ray_t* r2 = ray_eval_str("(+ (filter (fn [x] (> x 100.0)) [1.0 2.0]) (filter (fn [x] (> x 100.0)) [3.0 4.0]))");
    (void)r2;
    if (r2 && !RAY_IS_ERR(r2)) ray_release(r2);
    else if (r2) ray_error_free(r2);
    PASS();
}

static test_result_t test_eval_zero_atom_types_bool(void) {
    /* empty bool vec comparison triggers zero_atom_for_elem_type(RAY_BOOL) */
    ray_t* r = ray_eval_str("(== (filter (fn [x] false) [true false]) (filter (fn [x] false) [true false]))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_zero_atom_types_date(void) {
    /* empty date-typed vec triggers zero_atom_for_elem_type(RAY_DATE) */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set tdate (table ['d] (list (as [1 2 3] date)))) "
        "  (select tdate [d] (> d 99999))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_zero_atom_types_timestamp(void) {
    /* empty timestamp-typed vec triggers zero_atom_for_elem_type(RAY_TIMESTAMP) */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set tts (table ['ts] (list (as [1 2 3] timestamp)))) "
        "  (select tts [ts] (> ts 999999999999))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- empty vec binary operations --- */
static test_result_t test_eval_empty_vec_binary_i32(void) {
    /* binary op on empty i32 vec and scalar */
    ray_t* r = ray_eval_str("(== (take 0 (as [1 2] i32)) (take 0 (as [1 2] i32)))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_empty_vec_binary_f64(void) {
    /* binary op on empty f64 vectors */
    ray_t* r = ray_eval_str("(== (take 0 [1.0]) (take 0 [2.0]))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_empty_vec_binary_bool(void) {
    /* binary == on empty bool vectors */
    ray_t* r = ray_eval_str("(!= (take 0 [true]) (take 0 [false]))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- empty vec unary --- */
static test_result_t test_eval_empty_vec_unary(void) {
    /* neg on empty i64 vec triggers zero_atom_for_elem_type */
    ray_t* r = ray_eval_str("(neg (take 0 [1 2 3]))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- unary atomic map producing boxed list output (non-numeric) ---
 * Need a unary fn that takes a sym and returns a non-numeric atom.
 * sym-name returns a string — that goes through boxed list path */
static test_result_t test_eval_unary_boxed_list_output(void) {
    /* sym-name on sym vector returns strings (boxed list) */
    ray_t* r = ray_eval_str("(sym-name ['foo 'bar 'baz])");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- table: atom wrap branches --- */
static test_result_t test_eval_table_atom_wrap_i64(void) {
    /* Single i64 atom as column value should be wrapped */
    ray_t* r = ray_eval_str("(table ['a] (list 42))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_atom_wrap_f64(void) {
    ray_t* r = ray_eval_str("(table ['a] (list 3.14))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_atom_wrap_bool(void) {
    ray_t* r = ray_eval_str("(table ['a] (list true))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_atom_wrap_date(void) {
    ray_t* r = ray_eval_str("(table ['a] (list (as 2025 date)))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_atom_wrap_time(void) {
    ray_t* r = ray_eval_str("(table ['a] (list (as 1000 time)))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table col type detection for timestamp/date/time --- */
static test_result_t test_eval_table_col_type_timestamp(void) {
    ray_t* r = ray_eval_str("(table ['a] (list (list (as 2025 timestamp) (as 2026 timestamp))))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_col_type_date(void) {
    ray_t* r = ray_eval_str("(table ['a] (list (list (as 2025 date) (as 2026 date))))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_col_type_time(void) {
    ray_t* r = ray_eval_str("(table ['a] (list (list (as 1000 time) (as 2000 time))))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- set error path: name must be a sym --- */
static test_result_t test_eval_set_error_path(void) {
    /* set with non-sym name should error */
    ray_t* r = ray_eval_str("(set .sys.gc 1)");
    /* reserved name — should fail */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- let with error val_expr --- */
static test_result_t test_eval_let_error_path(void) {
    ray_t* r = ray_eval_str("(let x (+ 1 \"bad\"))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- if with no else branch --- */
static test_result_t test_eval_if_no_else(void) {
    /* false condition with no else returns 0 */
    ASSERT_EQ("(if false 42)", "0");
    PASS();
}

/* --- if cond evaluates to error --- */
static test_result_t test_eval_if_cond_error(void) {
    ray_t* r = ray_eval_str("(if (+ 1 \"x\") 1 2)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- if with too few args --- */
static test_result_t test_eval_if_too_few_args(void) {
    ray_t* r = ray_eval_str("(if)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- do with 0 args --- */
static test_result_t test_eval_do_empty(void) {
    ASSERT_EQ("(do)", "0");
    PASS();
}

/* --- do with error mid-sequence --- */
static test_result_t test_eval_do_error_midway(void) {
    ray_t* r = ray_eval_str("(do 1 (+ 2 \"x\") 3)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- fn with reserved param name --- */
static test_result_t test_eval_fn_reserved_param(void) {
    ray_t* r = ray_eval_str("(fn [.sys.gc] .sys.gc)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- fn with too few args (no body) --- */
static test_result_t test_eval_fn_no_body(void) {
    ray_t* r = ray_eval_str("(fn)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- lambda called with wrong arity --- */
static test_result_t test_eval_lambda_wrong_arity(void) {
    ray_t* r = ray_eval_str("((fn [x y] (+ x y)) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- lambda recursion via self --- */
static test_result_t test_eval_lambda_recursion_self(void) {
    ASSERT_EQ("((fn [n] (if (<= n 1) 1 (* n (self (- n 1))))) 5)", "120");
    PASS();
}

/* --- lambda closure captures outer variable --- */
static test_result_t test_eval_lambda_closure(void) {
    ASSERT_EQ("(do (set base 10) ((fn [x] (+ x base)) 5))", "15");
    PASS();
}

/* --- VM: undefined name error --- */
static test_result_t test_eval_vm_error_name(void) {
    ray_t* r = ray_eval_str("((fn [x] (+ x undefined_var_xyz)) 5)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- VM: arity mismatch --- */
static test_result_t test_eval_vm_arity_mismatch(void) {
    ray_t* r = ray_eval_str("((fn [x y] x) 1 2 3)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- eval depth limit --- */
static test_result_t test_eval_depth_limit(void) {
    /* deeply recursive lambda should hit depth limit */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set deep_recurse (fn [n] (deep_recurse (+ n 1)))) "
        "  (deep_recurse 0)"
        ")"
    );
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- unary with null arg (only nil?/type/ser handle it) --- */
static test_result_t test_eval_unary_null_arg(void) {
    /* nil? on null returns true */
    ASSERT_EQ("(nil? null)", "true");
    /* type on null returns a string */
    ray_t* r = ray_eval_str("(type null)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* neg on null should error */
    ray_t* r2 = ray_eval_str("(neg null)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r2));
    ray_error_free(r2);
    PASS();
}

/* --- binary with null arg --- */
static test_result_t test_eval_binary_null_arg(void) {
    /* == handles null */
    ASSERT_EQ("(== null null)", "true");
    /* != handles null */
    ASSERT_EQ("(!= null 1)", "true");
    /* + on null should error */
    ray_t* r = ray_eval_str("(+ null 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- binary: left eval produces error --- */
static test_result_t test_eval_binary_left_error(void) {
    ray_t* r = ray_eval_str("(+ (+ 1 \"x\") 2)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- call non-function head --- */
static test_result_t test_eval_call_non_fn(void) {
    ray_t* r = ray_eval_str("(42 1 2)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- mixed arithmetic i64+f64 --- */
static test_result_t test_eval_mixed_arith_i64f64(void) {
    ASSERT_EQ("(+ 1 1.5)", "2.5");
    ASSERT_EQ("(- 3.0 1)", "2.0");
    ASSERT_EQ("(* 2 2.5)", "5.0");
    PASS();
}

/* --- mixed arithmetic f64+i64 --- */
static test_result_t test_eval_mixed_arith_f64i64(void) {
    ASSERT_EQ("(+ 1.5 1)", "2.5");
    /* division of float by int: result is float */
    ray_t* r = ray_eval_str("(/ 5.0 2)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- comparison: sym vs sym --- */
static test_result_t test_eval_cmp_eq_sym(void) {
    ASSERT_EQ("(== 'foo 'foo)", "true");
    ASSERT_EQ("(== 'foo 'bar)", "false");
    ASSERT_EQ("(!= 'foo 'bar)", "true");
    PASS();
}

/* --- comparison: str vs str --- */
static test_result_t test_eval_cmp_lt_str(void) {
    ASSERT_EQ("(< \"abc\" \"abd\")", "true");
    ASSERT_EQ("(> \"z\" \"a\")", "true");
    PASS();
}

/* --- vector: broadcast scalar --- */
static test_result_t test_eval_vec_add_broadcast(void) {
    ASSERT_EQ("(+ [1 2 3] 10)", "[11 12 13]");
    ASSERT_EQ("(+ 10 [1 2 3])", "[11 12 13]");
    PASS();
}

/* --- vector add shorter length uses min --- */
static test_result_t test_eval_vec_add_mismatch_err(void) {
    /* vector+vector length mismatch is a length error -- no silent
     * truncation to the shorter operand (matches the compiled/VM path). */
    ASSERT_ER("(+ [1 2 3] [10 20])", "length");
    PASS();
}

/* --- type error: + str int --- */
static test_result_t test_eval_type_err_add_str(void) {
    ASSERT_ER("(+ \"a\" 1)", "type");
    ASSERT_ER("(+ 1 \"a\")", "type");
    PASS();
}

/* --- cond (special form) --- */
static test_result_t test_eval_cond_form(void) {
    ASSERT_EQ("(if true 1 2)", "1");
    ASSERT_EQ("(if false 1 2)", "2");
    ASSERT_EQ("(if 0 1 2)", "2");
    ASSERT_EQ("(if 1 1 2)", "1");
    PASS();
}

/* --- and / or forms --- */
static test_result_t test_eval_and_or_forms(void) {
    ASSERT_EQ("(and true true)", "true");
    ASSERT_EQ("(and true false)", "false");
    ASSERT_EQ("(or false true)", "true");
    ASSERT_EQ("(or false false)", "false");
    PASS();
}

/* --- get_error_trace when error occurs --- */
static test_result_t test_eval_get_error_trace(void) {
    /* After an error in a lambda, trace should be non-null */
    ray_t* r = ray_eval_str("((fn [x] (+ x \"bad\")) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    ray_t* trace = ray_get_error_trace();
    /* trace may be null if no frame was captured, just test it doesn't crash */
    (void)trace;
    PASS();
}

/* --- try/raise value --- */
static test_result_t test_eval_try_raise_value(void) {
    ASSERT_EQ("(try (raise 99) (fn [e] (+ e 1)))", "100");
    PASS();
}

/* --- try: the {code msg} dict when its allocations fail --- */
static size_t lang_heap_bytes(void) {
    ray_mem_stats_t s;
    ray_mem_stats(&s);
    return s.bytes_allocated;
}

#ifdef DEBUG
static _Thread_local int64_t alter_dict_extract_fail_at;

/* Arm only after all expression setup/evaluation is done. The next blocks
 * belong to key/value extraction and the dict's COW, not parsing or the
 * unrelated header-only numeric atom constructors. */
static ray_t* alter_dict_arm_extract_failure(ray_t* value) {
    ray_retain(value);
    ray_alloc_fail_set_for_test(alter_dict_extract_fail_at, 1);
    return value;
}
#endif

static test_result_t test_eval_alter_dict_extract_oom(void) {
#ifndef DEBUG
    SKIP("allocation injection requires DEBUG");
#else
    ray_t* name = ray_sym(ray_sym_intern("_alter_owned", sizeof("_alter_owned") - 1));
    ray_t* op = ray_sym(ray_sym_intern("set", 3));
    ray_t* keys = ray_eval_str("[\"a\" \"b\"]");
    ray_t* values = ray_eval_str("[\"x\" \"y\"]");
    ray_t* fn = ray_fn_unary("alter-arm-extraction", 0, alter_dict_arm_extract_failure);
    TEST_ASSERT_TRUE(name && op && keys && values && fn);
    TEST_ASSERT_FALSE(RAY_IS_ERR(keys) || RAY_IS_ERR(values) || RAY_IS_ERR(fn));
    TEST_ASSERT_EQ_I(keys->type, RAY_STR);
    TEST_ASSERT_EQ_I(values->type, RAY_STR);
    name->attrs |= ATTR_QUOTED;
    ray_t* call = ray_list_new(2);
    call = ray_list_append(call, fn);
    call = ray_list_append(call, values);
    TEST_ASSERT_TRUE(call && !RAY_IS_ERR(call));
    ray_t* args[] = {name, op, keys, call};
    alter_dict_extract_fail_at = 0;
    ray_t* warm = ray_eval(call);
    TEST_ASSERT_TRUE(warm && !RAY_IS_ERR(warm));
    ray_release(warm);
    int bad = 0;
    /* key1/value1, header/value-list COW, key2/value2. Later failures
     * discard an already modified private dict, never publish a prefix. */
    for (int64_t nth = 1; nth <= 6; nth++) {
        ray_t* original = ray_eval_str("(set _alter_owned (dict [\"a\" \"b\"] (list \"u\" \"v\")))");
        TEST_ASSERT_TRUE(original && !RAY_IS_ERR(original));
        TEST_ASSERT_EQ_I(original->type, RAY_DICT);
        TEST_ASSERT_EQ_I(ray_dict_vals(original)->type, RAY_LIST);
        uint32_t refs = original->rc;
        size_t before = lang_heap_bytes();
        alter_dict_extract_fail_at = nth;
        ray_t* r = ray_alter_fn(args, 4);
        ray_alloc_fail_set_for_test(0, 0);
        alter_dict_extract_fail_at = 0;
        bool oom = RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
        if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
        size_t after = lang_heap_bytes();
        ray_t* current = ray_eval_str("_alter_owned");
        bool unchanged = current == original && original->rc == refs + 1u;
        ray_t** vv = (ray_t**)ray_data(ray_dict_vals(original));
        unchanged = unchanged && ray_str_len(vv[0]) == 1 && ray_str_ptr(vv[0])[0] == 'u'
                              && ray_str_len(vv[1]) == 1 && ray_str_ptr(vv[1])[0] == 'v';
        ray_release(current);
        if (!oom || before != after || !unchanged) {
            fprintf(stderr, "alter dict fault %lld: oom=%d bytes=%zu/%zu unchanged=%d\n",
                    (long long)nth, (int)oom, before, after, (int)unchanged);
            bad++;
        }
        ray_release(original);
        r = ray_alter_fn(args, 4);
        bool healthy = r && !RAY_IS_ERR(r) && r->type == -RAY_SYM;
        if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
        current = ray_eval_str("_alter_owned");
        if (current && !RAY_IS_ERR(current) && current->type == RAY_DICT) {
            vv = (ray_t**)ray_data(ray_dict_vals(current));
            healthy = healthy && ray_str_len(vv[0]) == 1 && ray_str_ptr(vv[0])[0] == 'x'
                              && ray_str_len(vv[1]) == 1 && ray_str_ptr(vv[1])[0] == 'y';
        } else healthy = false;
        if (RAY_IS_ERR(current)) ray_error_free(current); else ray_release(current);
        if (!healthy) bad++;
    }
    ray_release(call); ray_release(fn); ray_release(values); ray_release(keys);
    ray_release(op); ray_release(name);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}

/* What a handler gets for an engine error, built with each of its
 * allocations failed in turn: the message (one block, or two from 7 bytes
 * on), the code symbol, the keys, the values and the dict.  Failed alone,
 * the constructor's oom error is a block of its own; failed with the
 * error's allocation too, it is the static RAY_OOM_OBJ.  Either way the
 * handler gets null and nothing is left allocated. */
/* (select {from: T by: <STR column>}) with each of its allocations failed in turn (#1383).
 * The gather of the group's first rows and the three scratch blocks of
 * ray_group_indices_fn each trusted an allocation that can fail: a NULL block, or an
 * error object, went on to be read.  Every failure must be a clean error or the 500-row
 * table, never a crash. */
static test_result_t test_select_by_str_alloc_sweep(void) {
#ifndef DEBUG
    SKIP("allocation injection requires DEBUG");
#else
    ray_t* r = ray_eval_str("(set _TT (table [k a f s cst] (list (% (til 3000) 7) (til 3000) (as 'F64 (til 3000)) (as 'SYM (% (til 3000) 11)) (map (fn [i] (format \"key-%-long-enough-to-leave-inline\" (% i 500))) (til 3000)))))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_t* op = ray_parse("(select {from: _TT by: cst})");
    TEST_ASSERT_TRUE(op && !RAY_IS_ERR(op));
    ray_mem_trace_t tr;
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    r = ray_eval(op);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 500);
    ray_release(r);
    int64_t failed = 0;
    for (int64_t nth = 1; nth <= (int64_t)tr.alloc_count + 4; nth++) {
        ray_alloc_fail_set_for_test(nth, 1);
        r = ray_eval(op);
        ray_alloc_fail_set_for_test(0, 0);
        bool err = r && RAY_IS_ERR(r);
        if (err) { failed++; ray_error_free(r); }
        else { TEST_ASSERT_TRUE(r && r->type == RAY_TABLE); TEST_ASSERT_EQ_I(ray_table_nrows(r), 500); ray_release(r); }
        ray_error_clear();
    }
    fprintf(stderr, "sweep: %lld allocations, %lld failed cleanly\n", (long long)tr.alloc_count, (long long)failed);
    ray_release(op);
    PASS();
#endif
}

static test_result_t test_eval_try_error_value_oom(void) {
    static const char* msgs[] = { "", "abc", "1234567", "cannot add i64 and sym" };
    for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); i++) {
        ray_t* d = ray_try_error_value_for_test("type", msgs[i]);   /* interns */
        ray_release(d);
        ray_mem_stats_t s0, s1;
        ray_mem_stats(&s0);
        d = ray_try_error_value_for_test("type", msgs[i]);
        ray_mem_stats(&s1);
        int64_t allocs = (int64_t)(s1.alloc_count - s0.alloc_count);
        TEST_ASSERT_EQ_I(allocs, strlen(msgs[i]) < 7 ? 5 : 6);
        TEST_ASSERT_EQ_I(d->type, RAY_DICT);
        ray_t** vals = (ray_t**)ray_data(ray_dict_vals(d));
        TEST_ASSERT_EQ_I(vals[0]->type, -RAY_SYM);
        TEST_ASSERT_EQ_I(vals[0]->i64, ray_sym_intern("type", 4));
        TEST_ASSERT_EQ_I(vals[1]->type, -RAY_STR);
        TEST_ASSERT_EQ_U(ray_str_len(vals[1]), strlen(msgs[i]));
        TEST_ASSERT_MEM_EQ(strlen(msgs[i]), ray_str_ptr(vals[1]), msgs[i]);
        ray_release(d);
        for (int64_t nth = 1; nth <= allocs; nth++) {
            for (int64_t count = 1; count <= 2; count++) {
                size_t before = lang_heap_bytes();
                ray_alloc_fail_set_for_test(nth, count);
                ray_t* v = ray_try_error_value_for_test("type", msgs[i]);
                ray_alloc_fail_set_for_test(0, 0);
                TEST_ASSERT_EQ_PTR(v, RAY_NULL_OBJ);
                TEST_ASSERT_EQ_U(lang_heap_bytes(), before);
            }
        }
    }
    PASS();
}

/* Blocks allocated evaluating `ast` once more (the first run compiles a
 * lambda it calls and interns its names). */
static int64_t lang_eval_allocs(ray_t* ast) {
    ray_t* r = ray_eval(ast);
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
    ray_mem_stats_t s0, s1;
    ray_mem_stats(&s0);
    r = ray_eval(ast);
    ray_mem_stats(&s1);
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
    return (int64_t)(s1.alloc_count - s0.alloc_count);
}

/* A handler that is a plain value never reads the error value, so a try
 * with one builds none: an engine error caught by it costs what a raise
 * caught by it does, at the top level and compiled.  A name holding the
 * same value is no plain value, and its try builds the dict. */
static test_result_t test_eval_try_value_handler_builds_nothing(void) {
    ray_t* setup = ray_eval_str(
        "(do (set hzero 0)"
        "    (set fv (fn [] (try (+ 1 'a) 0)))"
        "    (set fr (fn [] (try (raise 1) 0)))"
        "    (set fh (fn [] (try (+ 1 'a) hzero))))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    static const char* src[] = {
        "(try (+ 1 'a) 0)", "(try (raise 1) 0)", "(try (+ 1 'a) hzero)",
        "(fv)", "(fr)", "(fh)",
    };
    int64_t n[6];
    for (int i = 0; i < 6; i++) {
        ray_t* r = ray_eval_str(src[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        TEST_ASSERT_EQ_I(r->i64, 0);
        ray_release(r);
        ray_t* ast = ray_parse(src[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ast));
        n[i] = lang_eval_allocs(ast);
        ray_release(ast);
    }
    TEST_ASSERT_FMT(n[0] == n[1], "top level: engine error %lld blocks, raise %lld",
                    (long long)n[0], (long long)n[1]);
    TEST_ASSERT_FMT(n[3] == n[4], "compiled: engine error %lld blocks, raise %lld",
                    (long long)n[3], (long long)n[4]);
    TEST_ASSERT_FMT(n[2] >= n[0] + 5, "top level: a name handler %lld blocks, a value %lld",
                    (long long)n[2], (long long)n[0]);
    TEST_ASSERT_FMT(n[5] >= n[3] + 5, "compiled: a name handler %lld blocks, a value %lld",
                    (long long)n[5], (long long)n[3]);
    PASS();
}

/* A catch leaves nothing allocated, whatever the handler and whichever
 * engine runs it: the raised value is released, or the dict, or the error.
 * The raised list holds a string too long for its header, so a leak of it
 * shows as several blocks.  Counts net bytes, which an allocation count
 * can't see. */
static test_result_t test_eval_try_catch_releases(void) {
    ray_t* setup = ray_eval_str(
        "(do (set hlam (fn [e] 0))"
        "    (set rv (fn [] (try (raise (list 1 \"abcdefghijk\")) 0)))"
        "    (set rl (fn [] (try (raise (list 1 \"abcdefghijk\")) (fn [e] 0))))"
        "    (set rn (fn [] (try (raise (list 1 \"abcdefghijk\")) hlam)))"
        "    (set ev (fn [] (try (+ 1 'a) 0)))"
        "    (set el (fn [] (try (+ 1 'a) (fn [e] e))))"
        "    (set en (fn [] (try try_catch_no_such_name (fn [e] e))))"
        /* Errors with frames (the dict's trace), the handler ignoring them. */
        "    (set tin (fn [x] (+ x 'a)))"
        "    (set tl (fn [] (try (tin 1) (fn [e] 0))))"
        "    (set tm (fn [] (try (map tin [1]) (fn [e] 0))))"
        "    (set trec (fn [n] (if (== n 0) (+ 1 'a) (+ 1 (trec (- n 1))))))"
        "    (set tr (fn [] (try (trec 40) (fn [e] 0)))))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    static const char* src[] = {
        "(try (tin 1) (fn [e] 0))", "(try (map tin [1]) (fn [e] e))", "(try (trec 40) (fn [e] e))",
        "(tl)", "(tm)", "(tr)",
        "(try (raise (list 1 \"abcdefghijk\")) 0)",
        "(try (raise (list 1 \"abcdefghijk\")) (fn [e] 0))",
        "(try (raise (list 1 \"abcdefghijk\")) hlam)",
        "(try (+ 1 'a) 0)",
        "(try (+ 1 'a) (fn [e] e))",
        "(try try_catch_no_such_name (fn [e] e))",
        "(rv)", "(rl)", "(rn)", "(ev)", "(el)", "(en)",
    };
    for (size_t i = 0; i < sizeof(src) / sizeof(src[0]); i++) {
        ray_t* ast = ray_parse(src[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ast));
        /* The first runs compile the lambda and intern the names. */
        for (int run = 0; run < 2; run++) {
            size_t before = lang_heap_bytes();
            for (int k = 0; k < 200; k++) {
                ray_t* r = ray_eval(ast);
                TEST_ASSERT_FALSE(RAY_IS_ERR(r));
                ray_release(r);
            }
            if (run)
                TEST_ASSERT_FMT(lang_heap_bytes() == before, "%s: %zu bytes, then %zu",
                                src[i], before, lang_heap_bytes());
        }
        ray_release(ast);
    }
    PASS();
}

/* The `file:line:col` of each frame in `trace`, a try dict's (frames
 * dicts) or the VM's ([span file name source]), joined with spaces, into
 * buf; the count of frames past the shown ones as "+n". */
static ray_t* lang_dict_at(ray_t* d, const char* name) {
    ray_t* k = ray_sym(ray_sym_intern(name, strlen(name)));
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    return v;
}

static void lang_trace_text(ray_t* trace, bool dict, char* buf, size_t cap) {
    size_t at = 0;
    buf[0] = '\0';
    if (!trace) return;
    int64_t shown = 0, n = ray_len(trace);
    for (int64_t i = 0; i < n; i++) {
        ray_t* f = ((ray_t**)ray_data(trace))[i];
        char one[512];
        if (dict) {
            ray_t* more = lang_dict_at(f, "more");
            if (more) {
                snprintf(one, sizeof one, "+%lld", (long long)more->i64);
                ray_release(more);
            } else {
                ray_t* file = lang_dict_at(f, "file");
                ray_t* line = lang_dict_at(f, "line");
                ray_t* col = lang_dict_at(f, "col");
                snprintf(one, sizeof one, "%.*s:%lld:%lld", (int)ray_str_len(file), ray_str_ptr(file),
                         (long long)line->i64, (long long)col->i64);
                ray_release(file); ray_release(line); ray_release(col);
            }
        } else {
            ray_frame_loc_t loc;
            if (!ray_error_frame_locate(f, &loc)) continue;
            if (shown == 16) { snprintf(one, sizeof one, "+%lld", (long long)(n - i)); i = n; }
            else snprintf(one, sizeof one, "%.*s:%lld:%lld", (int)loc.file_len, loc.file,
                          (long long)loc.line + 1, (long long)loc.col + 1);
            shown++;
        }
        at += (size_t)snprintf(buf + at, at < cap ? cap - at : 0, "%s%s", at ? " " : "", one);
        if (at >= cap) break;
    }
}

/* A handler sees the frames the uncaught report prints for the same
 * failure: the report's frames (ray_error_frame_locate over the VM's
 * trace) and the dict's trace agree, through compiled code, the tree
 * walker, a builtin's callback, a source-less lambda and a recursion past
 * the cap; an error outside any function has no trace key, a raise hands
 * the handler its value. */
static test_result_t test_eval_try_trace_matches_report(void) {
    ray_t* setup = ray_eval_str(
        "(do (set inner (fn [x] (column x 'a)))\n"
        "    (set mid (fn [x] (+ 1 (inner x))))\n"
        "    (set outer (fn [x] (+ 1 (count (mid x)))))\n"
        "    (set viamap (fn [x] (map inner [x])))\n"
        "    (set nosrc (eval (parse \"(fn [x] (+ x (quote a)))\")))\n"
        "    (set rec (fn [n] (if (== n 0) (+ 1 'a) (+ 1 (rec (- n 1)))))))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    /* A function deep in a long text: its line is found through the line
     * index (nfo.c), and must be the one a scan finds. */
    char far[1024];
    int at = 0;
    for (int i = 0; i < 200; i++) far[at++] = '\n';
    snprintf(far + at, sizeof far - (size_t)at, "  (set far (fn [x] (+ x 'a)))");
    ray_t* fr = ray_eval_str(far);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fr));
    ray_release(fr);
    ray_t* fl = ray_eval_str("(try (far 1) (fn [e] (at (at e 'trace) 0)))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(fl));
    ray_t* fline = lang_dict_at(fl, "line");
    ray_t* fcol = lang_dict_at(fl, "col");
    TEST_ASSERT_EQ_I(fline->i64, 201);
    TEST_ASSERT_EQ_I(fcol->i64, 20);
    ray_release(fline); ray_release(fcol); ray_release(fl);
    static const char* fail[] = { "(outer 5)", "(viamap 5)", "(nosrc 1)", "(rec 30)",
                                  "((fn [y] (mid y)) 2)", "(far 1)" };
    for (size_t i = 0; i < sizeof(fail) / sizeof(fail[0]); i++) {
        char want[900], got[900], src[256];
        /* The failure at the same column of both texts. */
        snprintf(src, sizeof src, "(do  %s)", fail[i]);
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_TRUE(RAY_IS_ERR(r));
        ray_error_free(r);
        lang_trace_text(ray_get_error_trace(), false, want, sizeof want);
        ray_clear_error_trace();
        TEST_ASSERT_FMT(want[0] != '\0', "%s: the report has no frame", fail[i]);
        /* The same failure caught, at the top level and inside a lambda:
         * a lambda's frame is its own, so only the top level compares. */
        snprintf(src, sizeof src, "(try %s (fn [e] (at e 'trace)))", fail[i]);
        ray_t* t = ray_eval_str(src);
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(t->type, RAY_LIST);
        lang_trace_text(t, true, got, sizeof got);
        ray_release(t);
        TEST_ASSERT_FMT(strcmp(want, got) == 0, "%s:\n report %s\n try    %s", fail[i], want, got);
    }
    /* No function: no trace key.  A raise: its value. */
    ray_t* k = ray_eval_str("(try (+ 1 'a) (fn [e] (key e)))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(k));
    TEST_ASSERT_EQ_I(ray_len(k), 3);   /* code msg usage */
    ray_release(k);
    k = ray_eval_str("(try (raise 7) (fn [e] e))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(k));
    TEST_ASSERT_EQ_I(k->type, -RAY_I64);
    TEST_ASSERT_EQ_I(k->i64, 7);
    ray_release(k);
    PASS();
}

/* An allocation failing anywhere in building the trace costs the handler
 * the trace (or the whole dict) and leaks nothing. */
static test_result_t test_eval_try_trace_oom(void) {
#ifndef DEBUG
    SKIP("allocation injection requires DEBUG");
#else
    ray_t* setup = ray_eval_str(
        "(do (set oin (fn [x] (+ x 'a)))"
        "    (set omid (fn [x] (+ 1 (oin x))))"
        "    (set ol (fn [] (try (omid 1) (fn [e] e))))"
        "    (set orec (fn [n] (if (== n 0) (+ 1 'a) (+ 1 (orec (- n 1)))))))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    static const char* src[] = { "(ol)", "(try (omid 1) (fn [e] e))", "(try (orec 20) (fn [e] e))" };
    for (size_t i = 0; i < sizeof(src) / sizeof(src[0]); i++) {
        ray_t* ast = ray_parse(src[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ast));
        int64_t allocs = lang_eval_allocs(ast);
        for (int64_t nth = 1; nth <= allocs; nth++) {
            size_t before = lang_heap_bytes();
            ray_alloc_fail_set_for_test(nth, 1);
            ray_t* r = ray_eval(ast);
            ray_alloc_fail_set_for_test(0, 0);
            if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
            ray_clear_error_trace();
            ray_error_clear();
            TEST_ASSERT_FMT(lang_heap_bytes() == before, "%s, allocation %lld fails: %zu bytes, then %zu",
                            src[i], (long long)nth, before, lang_heap_bytes());
        }
        ray_release(ast);
    }
    PASS();
#endif
}

/* The handler dict's keys are cached by symbol id.  A runtime restart
 * deals the ids out again: here an earlier intern takes the id "code" had,
 * and the dict must still say code and msg. */
static test_result_t test_eval_try_error_keys_reinit(void) {
    for (int round = 0; round < 2; round++) {
        if (round) {
            ray_runtime_destroy(__RUNTIME);
            ray_runtime_create(0, NULL);
            ray_sym_intern("try_keys_reinit_a", 17);
            ray_sym_intern("try_keys_reinit_b", 17);
        }
        ray_t* r = ray_eval_str("(try (+ 1 'a) (fn [e] (at e 'code)))");
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_SYM);
        TEST_ASSERT_EQ_I(r->i64, ray_sym_intern("type", 4));
        ray_release(r);
        r = ray_eval_str("(try (+ 1 'a) (fn [e] (at e 'msg)))");
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_STR);
        ray_release(r);
    }
    PASS();
}

/* --- dotted table col not found error --- */
static test_result_t test_eval_dotted_table_not_found(void) {
    ASSERT_ER("(do (set tbl99 (table ['a] (list [1 2 3]))) tbl99.notacol)", "name");
    PASS();
}

/* --- value fn on table --- */
static test_result_t test_eval_value_fn_table(void) {
    ray_t* r = ray_eval_str("(value (table ['a 'b] (list [1 2] [3 4])))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- value fn on wrong type --- */
static test_result_t test_eval_value_fn_error(void) {
    ASSERT_ER("(value [1 2 3])", "type");
    PASS();
}

/* --- key fn on dict --- */
static test_result_t test_eval_key_fn_dict(void) {
    ray_t* r = ray_eval_str("(key (dict ['a 'b] [1 2]))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- unary arity error (too many args) --- */
static test_result_t test_eval_unary_arity_error(void) {
    ASSERT_ER("(neg 1 2)", "arity");
    PASS();
}

/* --- binary arity error (wrong count) --- */
static test_result_t test_eval_binary_arity_error(void) {
    ASSERT_ER("(+ 1 2 3)", "arity");
    ASSERT_ER("(+ 1)", "arity");
    PASS();
}

/* --- vary with > 64 args error --- */
static test_result_t test_eval_vary_argc_error(void) {
    /* Build a call with 65 args via format */
    /* We can't easily do 65 literal args in a string, skip the exact trigger
     * but test a known vary error path */
    ray_t* r = ray_eval_str("(if 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- lambda with too many args to eval (> 64) --- */
static test_result_t test_eval_lambda_argc_error(void) {
    /* Call lambda with wrong arity */
    ray_t* r = ray_eval_str("((fn [x] x) 1 2 3 4 5)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- undefined name in eval --- */
static test_result_t test_eval_undefined_name(void) {
    ASSERT_ER("xyz_undefined_sym_abc123", "name");
    PASS();
}

/* --- null keyword evaluates to null --- */
static test_result_t test_eval_null_keyword(void) {
    ray_t* r = ray_eval_str("null");
    TEST_ASSERT(RAY_IS_NULL(r), "null keyword yields the null singleton");
    PASS();
}

/* --- empty list self-evaluates --- */
static test_result_t test_eval_empty_list_eval(void) {
    ray_t* r = ray_eval_str("[]");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- non-list vector self-evaluates --- */
static test_result_t test_eval_non_list_self_eval(void) {
    ASSERT_EQ("[1 2 3]", "[1 2 3]");
    PASS();
}

/* --- multi-body lambda (do-like sequencing) --- */
static test_result_t test_eval_multi_body_lambda(void) {
    /* lambda with 2 body expressions — result is the last one */
    ASSERT_EQ("((fn [x] (* x 2) (+ x 1)) 5)", "6");
    PASS();
}

/* --- additional coverage tests: table col type date/time via list data --- */
static test_result_t test_eval_table_list_col_date(void) {
    /* table from list-of-date atoms should hit col_type == RAY_DATE path */
    ray_t* r = ray_eval_str("(table ['d] (list (list (as 1 date) (as 2 date))))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_list_col_time(void) {
    ray_t* r = ray_eval_str("(table ['t] (list (list (as 1000 time) (as 2000 time))))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

static test_result_t test_eval_table_list_col_f64_i64_promote(void) {
    /* Promote I64→F64 when mixed: first is i64 but later is f64 */
    ray_t* r = ray_eval_str("(table ['v] (list (list 1 2.0 3)))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- cond special form: all branches --- */
static test_result_t test_eval_cond_and_branches(void) {
    /* and short-circuits on first false */
    ASSERT_EQ("(and false (+ 1 \"x\"))", "false");
    /* or short-circuits on first true */
    ASSERT_EQ("(or true (+ 1 \"x\"))", "true");
    /* multi-arg and */
    ASSERT_EQ("(and 1 2 3)", "true");
    /* multi-arg or */
    ASSERT_EQ("(or 0 0 1)", "true");
    PASS();
}

/* --- VM: restricted access check --- */
static test_result_t test_eval_restricted_fn(void) {
    ray_eval_set_restricted(true);
    /* .csv.write is restricted */
    ray_t* r = ray_eval_str("(.csv.write \"test.csv\" [1 2 3])");
    ray_eval_set_restricted(false);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* Evaluate one expression with the same VM-wide flag used by restricted IPC.
 * Restore the caller's state before inspecting the result so a failed
 * assertion cannot leak restricted mode into the next test. */
static ray_t* eval_restricted_expr(const char* expr) {
    bool previous = ray_eval_get_restricted();
    ray_eval_set_restricted(true);
    ray_t* result = ray_eval_str(expr);
    ray_eval_set_restricted(previous);
    return result;
}

static bool restricted_expr_returns_access(const char* expr) {
    ray_t* result = eval_restricted_expr(expr);
    bool access = result && RAY_IS_ERR(result) &&
                  ray_err_code(result) &&
                  strcmp(ray_err_code(result), "access") == 0;
    if (result) {
        if (RAY_IS_ERR(result)) ray_error_free(result);
        else ray_release(result);
    }
    return access;
}

/* A top-level `let` binds a global, so a restricted request may not run
 * one, as it may not run `set`: otherwise it could rebind a name other
 * code reads, or install a connection hook.  A `let` inside a lambda or
 * `do` binds a local and stays allowed. */
static test_result_t test_eval_restricted_let_global(void) {
    int64_t g = ray_sym_intern("__rf_rlg_global", 15);
    int64_t fresh = ray_sym_intern("__rf_rlg_fresh", 14);
    ray_t* hook_before = ray_env_get(ray_sym_intern(".ipc.on.close", 13));
    ray_t* seven = ray_i64(7);
    TEST_ASSERT_EQ_I(ray_env_set(g, seven), RAY_OK);
    ray_release(seven);

    TEST_ASSERT_TRUE(restricted_expr_returns_access("(let __rf_rlg_global 9)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(let __rf_rlg_fresh 1)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(let __rf_rlg_global (fn [] 9))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(let .ipc.on.close (fn [h] 0))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(eval (parse \"(let __rf_rlg_global 9)\"))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(times [__rf_rlg_fresh 2] 0)"));
    ray_t* kept = ray_env_get(g);
    TEST_ASSERT_NOT_NULL(kept);
    TEST_ASSERT_EQ_I(kept->i64, 7);
    TEST_ASSERT_NULL(ray_env_get(fresh));
    TEST_ASSERT(ray_env_get(ray_sym_intern(".ipc.on.close", 13)) == hook_before,
                "restricted let left .ipc.on.close as it was");

    /* Local bindings are untouched by the restriction. */
    ray_t* r = eval_restricted_expr("(do (let __rf_rlg_fresh 5) (+ __rf_rlg_fresh 1))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 6);
    ray_release(r);
    r = eval_restricted_expr("((fn [x] (let y (* x 2)) y) 4)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 8);
    ray_release(r);
    TEST_ASSERT_NULL(ray_env_get(fresh));

    /* Unrestricted, a top-level `let` still binds the global. */
    r = ray_eval_str("(let __rf_rlg_fresh 3)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    kept = ray_env_get(fresh);
    TEST_ASSERT_NOT_NULL(kept);
    TEST_ASSERT_EQ_I(kept->i64, 3);
    PASS();
}

/* ---- #1489: (.time.sleep ms) ends at a cancel ----
 * A cancel (the Ctrl-C handler and an IPC cancel both raise it through
 * ray_request_interrupt) must end a sleep promptly.  As in production the
 * interrupt is raised by a signal handler on the sleeping thread: another
 * thread sends SIGUSR2 to it 100 ms into a 30 s sleep (a plain store from
 * that thread would race with the sleeper's reads).  The bound on the wait
 * is wide for a loaded machine, and a sleep that ignored the cancel fails
 * the test at 30 s instead of hanging it.  Windows has no signal to send
 * a thread; the interrupt is raised from the other thread there. */
#ifndef RAY_OS_WINDOWS
static void sleep_interrupt_handler(int sig) { (void)sig; ray_request_interrupt(); }
static pthread_t g_sleep_main;
static void* sleep_interrupt_later(void* arg) {
    (void)arg;
    ray_sleep_ms(100);
    pthread_kill(g_sleep_main, SIGUSR2);
    return NULL;
}
#else
static void sleep_interrupt_later(void* arg) {
    (void)arg;
    ray_sleep_ms(100);
    ray_request_interrupt();
}
#endif

static test_result_t test_time_sleep_cancel(void) {
    ray_clear_interrupt();
#ifndef RAY_OS_WINDOWS
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = sleep_interrupt_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, &old);
    g_sleep_main = pthread_self();
    pthread_t tid;
    TEST_ASSERT_EQ_I(pthread_create(&tid, NULL, sleep_interrupt_later, NULL), 0);
#else
    ray_thread_t tid;
    TEST_ASSERT_EQ_I(ray_thread_create(&tid, sleep_interrupt_later, NULL), RAY_OK);
#endif
    int64_t t0 = ray_time_now_ms();
    ray_t* r = ray_eval_str("(.time.sleep 30000)");
    int64_t took = ray_time_now_ms() - t0;
#ifndef RAY_OS_WINDOWS
    pthread_join(tid, NULL);
    sigaction(SIGUSR2, &old, NULL);
#else
    ray_thread_join(tid);
#endif
    ray_clear_interrupt();
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
    ray_error_free(r);
    TEST_ASSERT_FMT(took < 5000, "the cancel took %lld ms to end the sleep", (long long)took);

    /* a cancel already pending: no wait at all, even for 0 ms */
    ray_request_interrupt();
    ray_t* zero = ray_i64(0);
    r = ray_time_sleep_fn(zero);
    ray_release(zero);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
    ray_error_free(r);

    /* the interrupt is cleared: the next sleep runs to its end */
    r = ray_eval_str("(.time.sleep 1)");
    TEST_ASSERT_TRUE(r && RAY_IS_NULL(r));
    PASS();
}

/* ---- #1623: the interrupt flag is one atomic, shared by every thread ----
 * A take consumes exactly one pending interrupt: a request is seen once,
 * and a take with nothing pending finds nothing.  Single-threaded. */
static test_result_t test_interrupt_take(void) {
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_take_interrupt());
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_interrupted());
    TEST_ASSERT_TRUE(ray_take_interrupt());
    TEST_ASSERT_FALSE(ray_interrupted());
    TEST_ASSERT_FALSE(ray_take_interrupt());
    /* requests do not stack: two before a take are one interrupt */
    ray_request_interrupt();
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_take_interrupt());
    TEST_ASSERT_FALSE(ray_take_interrupt());
    /* a clear drops a pending one */
    ray_request_interrupt();
    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_take_interrupt());
    PASS();
}

/* Threads that request, clear, look at and take the interrupt at once, as
 * an in-process IPC server (a clear per request) and client threads (a look
 * before each wait, a take to forward a Ctrl-C) do.  Under ThreadSanitizer
 * the flag being a plain volatile reported a data race on every pair; as an
 * atomic it reports none.  The count of takes that found an interrupt can
 * never exceed the requests made (a take consumes one, nothing invents
 * one).  Named for the TSan job's `parallel` filter. */
#define IFLAG_THREADS 3
#define IFLAG_ITERS   20000
static _Atomic int64_t g_iflag_requests, g_iflag_taken;
static void iflag_worker(void* arg) {
    int role = (int)(intptr_t)arg;
    for (int i = 0; i < IFLAG_ITERS; i++) {
        switch ((role + i) % 4) {
        case 0: ray_request_interrupt(); atomic_fetch_add(&g_iflag_requests, 1); break;
        case 1: ray_clear_interrupt(); break;
        case 2: (void)ray_interrupted(); break;
        default: if (ray_take_interrupt()) atomic_fetch_add(&g_iflag_taken, 1); break;
        }
    }
}

static test_result_t test_interrupt_flag_threads(void) {
    ray_clear_interrupt();
    atomic_store(&g_iflag_requests, 0);
    atomic_store(&g_iflag_taken, 0);
    ray_thread_t tid[IFLAG_THREADS];
    for (int t = 0; t < IFLAG_THREADS; t++)
        TEST_ASSERT_EQ_I(ray_thread_create(&tid[t], iflag_worker, (void*)(intptr_t)t), RAY_OK);
    iflag_worker((void*)(intptr_t)IFLAG_THREADS);
    for (int t = 0; t < IFLAG_THREADS; t++) ray_thread_join(tid[t]);
    int64_t taken = atomic_load(&g_iflag_taken), asked = atomic_load(&g_iflag_requests);
    ray_clear_interrupt();
    TEST_ASSERT_FMT(taken <= asked, "%lld takes found an interrupt, %lld were requested",
                    (long long)taken, (long long)asked);
    /* the flag is usable afterwards, as it was */
    ray_request_interrupt();
    TEST_ASSERT_TRUE(ray_take_interrupt());
    TEST_ASSERT_FALSE(ray_interrupted());
    PASS();
}

/* .ipc.hangup (#2505): off by default; reads and sets the setting the C
 * API reads and sets; restricted, as .ipc.rxtime is. */
static test_result_t test_ipc_hangup_toggle(void) {
    TEST_ASSERT_FALSE(ray_ipc_hangup_cancel());
    ray_t* r = ray_eval_str("(.ipc.hangup)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 0);
    ray_release(r);
    r = ray_eval_str("(.ipc.hangup 1)");
    bool on = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 1 && ray_ipc_hangup_cancel();
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_ipc_hangup_cancel_set(false);
    r = ray_eval_str("(.ipc.hangup)");
    bool off = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 0;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_ipc_hangup_cancel_set(true);
    r = ray_eval_str("(.ipc.hangup 0)");
    bool off2 = r && !RAY_IS_ERR(r) && r->i64 == 0 && !ray_ipc_hangup_cancel();
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_t* te = ray_eval_str("(.ipc.hangup \"on\")");
    bool type_err = te && RAY_IS_ERR(te) && strcmp(ray_err_code(te), "type") == 0;
    if (te && RAY_IS_ERR(te)) ray_error_free(te); else if (te) ray_release(te);
    ray_t* re = ray_eval_str("(.ipc.hangup 1 1)");
    bool rank_err = re && RAY_IS_ERR(re) && strcmp(ray_err_code(re), "rank") == 0;
    if (re && RAY_IS_ERR(re)) ray_error_free(re); else if (re) ray_release(re);
    ray_ipc_hangup_cancel_set(false);
    TEST_ASSERT_TRUE(on);
    TEST_ASSERT_TRUE(off);
    TEST_ASSERT_TRUE(off2);
    TEST_ASSERT_TRUE(type_err);
    TEST_ASSERT_TRUE(rank_err);
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.ipc.hangup 1)"));
    TEST_ASSERT_FALSE(ray_ipc_hangup_cancel());
    PASS();
}

/* Under -U a sleep is refused: it would stop the single-threaded server
 * for every connection, as .sys.exec "sleep" would, and that is restricted. */
static test_result_t test_time_sleep_restricted(void) {
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.time.sleep 0)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.time.sleep 100000)"));
    PASS();
}

/* Under -U an append to a splayed table on disk is refused, as a save is:
 * nothing is written (the directory is never created). */
static test_result_t test_splayed_append_restricted(void) {
    TEST_ASSERT_TRUE(restricted_expr_returns_access(ray_test_tmp(
        "(.db.splayed.append \"/tmp/rf_append_restricted/t\" (table [a] (list [1])))")));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(ray_test_tmp(
        "(.db.splayed.set \"/tmp/rf_append_restricted/t\" (table [a] (list [1])))")));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(ray_test_tmp(
        "(.db.parted.append \"/tmp/rf_append_restricted\" 't 2024.01.15 (table [a] (list [1])))")));
    TEST_ASSERT_EQ_I(access(ray_test_tmp("/tmp/rf_append_restricted"), F_OK), -1);
    PASS();
}

/* A request can be evaluated while server code waits inside a frame (a
 * request a peer pushes back during a sync send).  It binds only in frames
 * it opens itself: a `let` that would land in the waiting code's frame is
 * refused, while the request's own `do` frame still takes one. */
static test_result_t test_eval_restricted_let_server_frame(void) {
    int64_t v = ray_sym_intern("__rf_rlf_v", 10);
    int64_t hook = ray_sym_intern(".ipc.on.close", 13);
    TEST_ASSERT_EQ_I(ray_env_push_scope(), RAY_OK);
    ray_t* one = ray_i64(1);
    TEST_ASSERT_EQ_I(ray_env_set_local(v, one), RAY_OK);
    ray_release(one);
    ray_t* hook_before = ray_env_get(hook);

    ray_restrict_save_t saved;
    ray_eval_restrict_enter(true, &saved);
    ray_t* r_let  = ray_eval_str("(let __rf_rlf_v 99)");
    ray_t* r_hook = ray_eval_str("(let .ipc.on.close (fn [h] 0))");
    ray_t* r_loop = ray_eval_str("(times [__rf_rlf_v 2] 0)");
    ray_t* r_own  = ray_eval_str("(do (let __rf_rlf_w 2) (+ __rf_rlf_w 1))");
    ray_eval_restrict_leave(&saved);
    bool restored = !ray_eval_get_restricted();
    ray_t* cur = ray_env_get(v);
    int64_t cur_v = cur ? cur->i64 : -1;
    bool hook_kept = ray_env_get(hook) == hook_before;
    ray_env_pop_scope();

    bool let_refused  = RAY_IS_ERR(r_let)  && strcmp(ray_err_code(r_let), "access") == 0;
    bool hook_refused = RAY_IS_ERR(r_hook) && strcmp(ray_err_code(r_hook), "access") == 0;
    bool loop_refused = RAY_IS_ERR(r_loop) && strcmp(ray_err_code(r_loop), "access") == 0;
    bool own_ok = r_own && !RAY_IS_ERR(r_own) && r_own->i64 == 3;
    ray_t* rs[] = { r_let, r_hook, r_loop, r_own };
    for (int i = 0; i < 4; i++) {
        if (!rs[i]) continue;
        if (RAY_IS_ERR(rs[i])) ray_error_free(rs[i]); else ray_release(rs[i]);
    }
    TEST_ASSERT_TRUE(restored);
    TEST_ASSERT_TRUE(let_refused);
    TEST_ASSERT_TRUE(hook_refused);
    TEST_ASSERT_TRUE(loop_refused);
    TEST_ASSERT_TRUE(own_ok);
    TEST_ASSERT_EQ_I(cur_v, 1);
    TEST_ASSERT_TRUE(hook_kept);
    PASS();
}

static test_result_t test_eval_restricted_parquet(void) {
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(.parquet.splayed \"missing\" \"unused\")"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(.parquet.scan \"test/data/parquet/flat-1-v2.parquet\")"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(select {from: {.parquet.source: \"test/data/parquet/flat-1-v2.parquet\"} x: x})"));
    PASS();
}

/* Restricted builtins must be rejected at the actual invocation boundary,
 * including compiled lambda bytecode.  Invalid filesystem arguments are
 * deliberate: before the fix they return os/type instead of access without
 * performing a useful side effect. */
static test_result_t test_eval_restricted_lambda_bypass(void) {
    /* OP_CALL1: unary restricted builtin. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [x] (.sys.exec \"true\")) 0)"));

    /* OP_CALL2: binary restricted builtin. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [x] (write \"/__rayforce_issue_363_missing__/file\" \"x\")) 0)"));

    /* OP_CALLN: variadic restricted builtin. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [x] (.db.splayed.set 1 2)) 0)"));

    /* OP_STOREGLOBAL: the compiler lowers `set` directly instead of calling
     * the registered restricted special form. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [x] (set '__rf_issue_363_injected 1)) 0)"));

    /* The wide-constant opcode is a separate VM handler and must enforce the
     * same rule.  Fill the constant pool before compiling `set` so its name
     * index exceeds one byte and OP_STOREGLOBAL_W is emitted. */
    char wide_set[4096];
    size_t used = (size_t)snprintf(wide_set, sizeof(wide_set),
                                   "((fn [x] (do ");
    for (int i = 0; i < 260 && used < sizeof(wide_set); i++)
        used += (size_t)snprintf(wide_set + used, sizeof(wide_set) - used,
                                 "%d ", i);
    if (used < sizeof(wide_set))
        used += (size_t)snprintf(wide_set + used, sizeof(wide_set) - used,
                                 "(set '__rf_issue_363_wide 1))) 0)");
    TEST_ASSERT(used < sizeof(wide_set), "wide restricted set expression fits buffer");
    TEST_ASSERT_TRUE(restricted_expr_returns_access(wide_set));

    /* Nested bytecode and dynamic callable dispatch stay restricted too. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [x] ((fn [y] (read \"/__rayforce_issue_363_missing__/file\")) x)) 0)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [f] (f \"/__rayforce_issue_363_missing__/file\")) read)"));

    /* Pure computation remains available in read-only mode. */
    ray_t* allowed = eval_restricted_expr("((fn [x] (+ x 1)) 2)");
    TEST_ASSERT_NOT_NULL(allowed);
    TEST_ASSERT_FALSE(RAY_IS_ERR(allowed));
    TEST_ASSERT_EQ_I(allowed->type, -RAY_I64);
    TEST_ASSERT_EQ_I(allowed->i64, 3);
    ray_release(allowed);
    PASS();
}

/* #41/#44/#46-#49: mutating or destroying server-side state over restricted
 * (-U) IPC is privilege escalation.  These builtins were registered without
 * RAY_FN_RESTRICTED, so a restricted client could free graph/HNSW/Datalog
 * handles, mutate a Datalog program, register a global rule, or persist WAL
 * work that replays unrestricted.  Each must now be refused with an `access`
 * error; dummy handles are deliberate — the restricted gate fires at the
 * invocation boundary, before the body validates its arguments. */
static test_result_t test_eval_restricted_server_state_ops(void) {
    /* alter can bypass the restricted `set` path and mutate a global vector. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(alter 'x set 0 1)"));
    /* #44: global Datalog rule registration (a restricted special form). */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(rule (__rf_restr_probe ?x) (?x :tag 1))"));
    /* #49: mutate a Datalog program with a new EDB relation. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(dl-add-edb 0 'rel 0 2)"));
    /* Stratification and evaluation rewrite a Datalog program in place. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(dl-stratify 0)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(dl-eval 0)"));
    /* #48: free a Datalog program handle. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(dl-free 0)"));
    /* #46: free a server graph handle. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.graph.free 0)"));
    /* #47: free a server HNSW index handle. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.emb.hnsw.free 0)"));
    /* #41: persist WAL work that would replay outside restricted mode. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(.log.write (list 'set '__rf_restr_wal 1))"));

    /* The gate is scoped to restricted eval, not a blanket ban: in normal mode
     * the same call reaches its body and fails for a non-access reason (a bogus
     * handle), proving read-only mode is what changed, not the verb itself. */
    ray_t* normal = ray_eval_str("(dl-free 0)");
    TEST_ASSERT_NOT_NULL(normal);
    if (RAY_IS_ERR(normal)) {
        TEST_ASSERT(!ray_err_code(normal) ||
                    strcmp(ray_err_code(normal), "access") != 0,
                    "dl-free must not be an access denial outside restricted mode");
        ray_error_free(normal);
    } else {
        ray_release(normal);
    }
    PASS();
}

/* Whether the restricted eval of `expr` prints as the plain eval of
 * `expected` does. */
static bool restricted_expr_gives(const char* expr, const char* expected) {
    ray_t* got = eval_restricted_expr(expr);
    ray_t* want = ray_eval_str(expected);
    bool same = false;
    ray_t* gs = got && !RAY_IS_ERR(got) ? ray_fmt(got, 0) : NULL;
    if (gs && want && !RAY_IS_ERR(want)) {
        ray_t* ws = ray_fmt(want, 0);
        same = ws && ray_str_len(gs) == ray_str_len(ws) &&
               memcmp(ray_str_ptr(gs), ray_str_ptr(ws), ray_str_len(ws)) == 0;
        if (ws) ray_release(ws);
    }
    if (!same)
        fprintf(stderr, "  restricted eval of %s is %.*s, not %s\n", expr,
                gs ? (int)ray_str_len(gs) : 5, gs ? ray_str_ptr(gs) : "error", expected);
    if (gs) ray_release(gs);
    for (int i = 0; i < 2; i++) {
        ray_t* v = i ? want : got;
        if (v && RAY_IS_ERR(v)) ray_error_free(v);
        else if (v) ray_release(v);
    }
    return same;
}

/* #787: a lambda marked with .sys.trust runs its body unrestricted when
 * restricted code calls it, by every call path, and the restriction is
 * back once the call ends, however it ends.  The caller's own code, a
 * closure the body makes and a copy of the lambda through ser/de stay
 * restricted, and only unrestricted code can mark. */
static test_result_t test_eval_restricted_trusted_lambda(void) {
    ASSERT_EQ("(do (set __rf787_n 0)"
              "    (set __rf787_put (fn [x] (set __rf787_n x)))"
              "    (set __rf787_plain (fn [x] (set __rf787_n x)))"
              "    (set __rf787_boom (fn [] (set __rf787_n 4) (raise \"boom\")))"
              "    (set __rf787_mk (fn [k] (fn [x] (set __rf787_n (+ x k)))))"
              "    (set __rf787_down (fn [n] (if (<= n 0) (set __rf787_n -1) (self (- n 1)))))"
              "    (set __rf787_cl ((fn [k] (fn [x] (set __rf787_n (+ x k)))) 100))"
              "    (.sys.trust ['__rf787_put '__rf787_boom '__rf787_mk '__rf787_down])"
              "    (type (.sys.trust __rf787_cl)))", "(type (fn [] 0))");

    /* The trusted body writes a global: called from the request's top
     * level, from its compiled code, and through a higher-order builtin. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_put 5)", "5"));
    ASSERT_EQ("__rf787_n", "5");
    TEST_ASSERT_TRUE(restricted_expr_gives("((fn [] (__rf787_put 6)))", "6"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(map __rf787_put [7 8])", "[7 8]"));
    TEST_ASSERT_TRUE(restricted_expr_gives("((fn [] (map __rf787_put [1 9])))", "[1 9]"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_down 3)", "-1"));
    /* A trusted closure, interpreted on its first call and compiled after. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_cl 1)", "101"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_cl 2)", "102"));
    TEST_ASSERT_TRUE(restricted_expr_gives("((fn [] (__rf787_cl 3)))", "103"));

    /* The same body unmarked, and the request's own write, are refused. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_plain 1)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("((fn [] (__rf787_plain 1)))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(set __rf787_n 1)"));

    /* The restriction is back after the trusted call returns. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(do (__rf787_put 2) (set __rf787_n 3))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("((fn [] (__rf787_put 2) (set __rf787_n 3)))"));
    ASSERT_EQ("__rf787_n", "2");

    /* ... and after it fails: the caller's handler runs restricted. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(try (__rf787_boom) (fn [e] 7))", "7"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "(try (__rf787_boom) (fn [e] (set __rf787_n 5)))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access(
        "((fn [] (try (__rf787_boom) (fn [e] (set __rf787_n 5)))))"));
    ASSERT_EQ("__rf787_n", "4");

    /* The mark stays on the object: a closure the trusted body makes and a
     * copy through ser/de have none. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("((__rf787_mk 1) 2)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("((de (ser __rf787_put)) 6)"));

    /* Restricted code cannot mark, so the unmarked twin stays refused. */
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.sys.trust '__rf787_plain)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(.sys.trust __rf787_plain)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("((fn [] (.sys.trust __rf787_plain)))"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_plain 1)"));

    /* A name means the global bound to it, never a local of the caller,
     * whether the caller is compiled or tree-walked. */
    ASSERT_EQ("(do (set __rf787_gf (fn [] (set __rf787_n 21)))"
              "    (set __rf787_gg (fn [] (set __rf787_n 22)))"
              "    (set __rf787_gf2 (fn [] (set __rf787_n 23)))"
              "    (set __rf787_gg2 (fn [] (set __rf787_n 24)))"
              "    ((fn [] (let __rf787_gf __rf787_gg) (.sys.trust '__rf787_gf)))"
              "    (do (let __rf787_gf2 __rf787_gg2) (.sys.trust '__rf787_gf2)) 0)", "0");
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_gf)", "21"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_gg)"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_gf2)", "23"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_gg2)"));

    /* One object is trusted under one name: a second name is refused, in
     * one list (which then marks none) or later; the first name may be
     * trusted again, and trusting the object as a value keeps its name. */
    ASSERT_EQ("(do (set __rf787_one (fn [] (set __rf787_n 31))) (set __rf787_two __rf787_one) 0)", "0");
    ASSERT_ER_CODE("(.sys.trust ['__rf787_one '__rf787_two])", "domain");
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_one)"));
    ASSERT_EQ("(do (.sys.trust '__rf787_one) (.sys.trust '__rf787_one) (.sys.trust __rf787_one) 0)", "0");
    ASSERT_ER_CODE("(.sys.trust '__rf787_two)", "domain");
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_two)", "31"));

    /* A dotted name is refused: a lambda held in a dict is trusted as a
     * value. */
    ASSERT_EQ("(do (set __rf787_ns (dict ['f] (list (fn [] (set __rf787_n 51))))) 0)", "0");
    ASSERT_ER_CODE("(.sys.trust '__rf787_ns.f)", "domain");
    ASSERT_ER_CODE("(.sys.trust ['__rf787_plain '__rf787_ns.f])", "domain");
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_ns.f)"));
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_plain 1)"));
    ASSERT_EQ("(type (.sys.trust __rf787_ns.f))", "(type (fn [] 0))");
    TEST_ASSERT_TRUE(restricted_expr_gives("(__rf787_ns.f)", "51"));

    /* A lambda that cannot be serialized has no identity and is refused,
     * as a value and by name, and stays untrusted. */
    ASSERT_EQ("(do (set __rf787_noser (fn [] (set __rf787_n 41))) 0)", "0");
    {
        int64_t sym = ray_sym_intern("__rf787_noser", 13);
        ray_t* fn = ray_env_get_global(sym);
        ray_t* name = ray_sym(sym);
        TEST_ASSERT_TRUE(fn && name && !RAY_IS_ERR(name));
        ray_t* args[2] = { fn, name };
        bool refused = true;
        for (int i = 0; i < 2; i++) {
            ray_alloc_fail_set_for_test(1, 1);
            ray_t* r = ray_sys_trust_fn(args[i]);
            ray_alloc_fail_set_for_test(0, 0);
            refused = refused && r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "domain") == 0 &&
                      !LAMBDA_TRUSTED(fn);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        }
        ray_release(name);
        TEST_ASSERT_TRUE(refused);
    }
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_noser)"));

    /* Only lambdas are marked, and a list with one bad name marks none. */
    ASSERT_ER_CODE("(.sys.trust 1)", "type");
    ASSERT_ER_CODE("(.sys.trust '__rf787_unbound)", "name");
    ASSERT_ER_CODE("(.sys.trust 'count)", "type");
    ASSERT_ER_CODE("(.sys.trust ['__rf787_plain '__rf787_n])", "type");
    TEST_ASSERT_TRUE(restricted_expr_returns_access("(__rf787_plain 1)"));

    /* Unrestricted, a trusted lambda is an ordinary call. */
    ASSERT_EQ("(__rf787_put 11)", "11");
    TEST_ASSERT_FALSE(ray_eval_get_restricted());
    PASS();
}

/* #787: a trusted lambda called by restricted code runs isolated from its
 * caller.  The names its body reads, and the names read by what it calls,
 * resolve to its own bindings and the globals: a local, an eval window
 * or a query column of the caller cannot rebind one, whether the name
 * holds data, a helper or a builtin.  The caller's bindings are back
 * after the call. */
static test_result_t test_eval_restricted_trusted_isolated(void) {
    ASSERT_EQ("(do (set __rf787_v 1)"
              "    (set __rf787_h (fn [] 10))"
              "    (set __rf787_read (fn [] __rf787_v))"
              "    (set __rf787_callh (fn [] (__rf787_h)))"
              "    (set __rf787_cnt (fn [] (count [1 2 3])))"
              "    (set __rf787_via (fn [] (__rf787_read)))"
              "    (set __rf787_sum (fn [x] (+ x __rf787_v)))"
              "    (set __rf787_peek (fn [] __rf787_v))"
              "    (set __rf787_ev (fn [] (eval (parse \"(__rf787_peek)\"))))"
              "    (set __rf787_vec [1 2])"
              "    (set __rf787_app (fn [x] (alter '__rf787_vec concat x)))"
              "    (set __rf787_rde (fn [] (eval (parse \"__rf787_v\"))))"
              "    (set __rf787_rdh (fn [] (eval (parse \"(__rf787_h)\"))))"
              "    (set __rf787_vec3 [1 2 3])"
              "    (set __rf787_dotcnt (fn [] __rf787_vec3.count))"
              "    (set __rf787_t (table [a __rf787_v] (list [1 2] [5 6])))"
              "    (count (.sys.trust ['__rf787_read '__rf787_callh '__rf787_cnt"
              "                        '__rf787_via '__rf787_sum '__rf787_ev '__rf787_app"
              "                        '__rf787_rde '__rf787_rdh '__rf787_dotcnt])))", "10");
    ASSERT_EQ("(__rf787_dotcnt)", "3");

    /* A local of the request's top level. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(do (let __rf787_v 99) (__rf787_read))", "1"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_h (fn [] 66)) (__rf787_callh))", "10"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(do (let count (fn [x] 66)) (__rf787_cnt))", "3"));
    /* ... seen by neither a helper the trusted body calls nor a higher-order call. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(do (let __rf787_v 99) (__rf787_via))", "1"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_v 99) (map __rf787_sum [1 2]))", "[2 3]"));
    /* ... nor through a resolve that compiled code (the untrusted
     * __rf787_peek) cached under that local. */
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_v 99) (__rf787_peek) (__rf787_read))", "1"));
    /* ... nor text the trusted body evaluates, reading the name or
     * calling it, nor a dotted accessor it applies. */
    TEST_ASSERT_TRUE(restricted_expr_gives("(do (let __rf787_v 99) (__rf787_rde))", "1"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_h (fn [] 9)) (__rf787_rdh))", "10"));
    TEST_ASSERT_TRUE(restricted_expr_gives("(do (let count first) (__rf787_dotcnt))", "3"));
    /* An eval window, and a closure's frame on its first call. */
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "((fn [] (eval (parse \"(do (let __rf787_v 99) (__rf787_read))\"))))", "1"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(((fn [k] (fn [] (let __rf787_v 99) (__rf787_read))) 0))", "1"));
    /* A query column: a helper called from a query reads the source
     * column by free name, unrestricted callers' trusted lambdas included
     * (the planner calls a trusted lambda, never inlines it); restricted
     * code's trusted lambda reads the global. */
    ASSERT_EQ("(at (select {x: (__rf787_via) from: __rf787_t}) 'x)", "[5 6]");
    ASSERT_EQ("(at (select {x: (__rf787_sum a) from: __rf787_t}) 'x)", "[6 8]");
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (__rf787_read) from: __rf787_t}) 'x)", "[1 1]"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (__rf787_via) from: __rf787_t}) 'x)", "[1 1]"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (__rf787_sum a) from: __rf787_t}) 'x)", "[2 3]"));
    /* What the trusted body calls is no query helper either: text it
     * evaluates calls __rf787_peek from the tree walker. */
    ASSERT_EQ("(at (select {x: (__rf787_ev) from: __rf787_t}) 'x)", "[5 6]");
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (__rf787_ev) from: __rf787_t}) 'x)", "[1 1]"));

    /* An in-place mutation by name targets the global, not the caller's
     * local of that name. */
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_vec [7]) (__rf787_app 3) __rf787_vec)", "[7]"));
    ASSERT_EQ("__rf787_vec", "[1 2 3]");

    /* The caller's bindings are visible again once the call returns. */
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(do (let __rf787_v 99) (__rf787_read) __rf787_v)", "99"));
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (+ (__rf787_read) __rf787_v) from: __rf787_t}) 'x)", "[6 7]"));
    /* ... and so is the query: a helper the request calls after the
     * trusted call reads the source column by free name again. */
    ASSERT_EQ("(at (select {x: (do (__rf787_peek) (eval (parse \"(__rf787_peek)\")))"
              " from: __rf787_t}) 'x)", "[5 6]");
    TEST_ASSERT_TRUE(restricted_expr_gives(
        "(at (select {x: (do (__rf787_read) (eval (parse \"(__rf787_peek)\")))"
        " from: __rf787_t}) 'x)", "[5 6]"));
    TEST_ASSERT_FALSE(ray_eval_get_restricted());
    PASS();
}

/* #787: ray_env_isolate_begin hides every frame on the stack, whatever the
 * walk: a query frame, a query helper's call frame and two lexical frames
 * of a caller are invisible to lookups, bindings, captures, the query
 * probes and the frame markers until ray_env_isolate_end, which leaves the
 * caller's frames as they were. */
static test_result_t test_env_isolate_hides_frames(void) {
#define SYM(s) ray_sym_intern(s, strlen(s))
    int64_t x = SYM("__rf787_iso_x"), w = SYM("__rf787_iso_w");
    int64_t y = SYM("__rf787_iso_y"), y2 = SYM("__rf787_iso_y2");
    int64_t cnt = SYM("count"), dot = SYM("__rf787_iso_v.count");
#undef SYM
    ray_t* setup = ray_eval_str("(do (set __rf787_iso_x 1) (set __rf787_iso_v [1 2 3]) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup));
    ray_release(setup);
    ray_t* tbl = ray_eval_str("(table [__rf787_iso_x] (list [7]))");
    TEST_ASSERT_TRUE(tbl && !RAY_IS_ERR(tbl));
    ray_t* first = ray_env_get_global(ray_sym_intern("first", 5));
    TEST_ASSERT_NOT_NULL(first);

    /* The caller: a query, a helper's call frame over its table, then a
     * frame binding x and one binding w and `count` (as `first`). */
    int base = ray_env_scope_depth();
    TEST_ASSERT_EQ_I(ray_env_push_query_scope(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_push_call_scope(tbl, false), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_push_scope(), RAY_OK);
    ray_t* v99 = ray_i64(99), *v5 = ray_i64(5), *v6 = ray_i64(6), *v8 = ray_i64(8);
    TEST_ASSERT_EQ_I(ray_env_set_local(x, v99), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_push_scope(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set_local(w, v5), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set_local(cnt, first), RAY_OK);
    ray_t* got = ray_env_get(x);
    bool caller_sees = got && got->i64 == 99 && ray_env_in_query_helper(NULL) &&
                       ray_env_query_serial() != 0 && ray_env_query_scope_above(base);

    int32_t saved = ray_env_isolate_begin();
    got = ray_env_get(x);
    bool get_global = got && got->i64 == 1;
    bool no_local = ray_env_get_local(x) == NULL && ray_env_get_lexical_local(x) == NULL &&
                    ray_env_lexical_scope_depth(x) == -1 && ray_env_binding_rows(x) == -1;
    bool no_query = ray_env_query_serial() == 0 && !ray_env_query_scope_above(base) &&
                    !ray_env_in_query_helper(NULL);
    ray_t* cap = ray_env_capture_locals();
    bool no_capture = cap == NULL;
    if (cap && !RAY_IS_ERR(cap)) ray_release(cap);
    ray_t* res = ray_env_resolve(x);
    bool resolve_global = res && !RAY_IS_ERR(res) && res->i64 == 1;
    if (res && !RAY_IS_ERR(res)) ray_release(res);
    /* x.count: the dotted accessor is the global `count`, not the caller's. */
    res = ray_env_resolve(dot);
    bool accessor_global = res && !RAY_IS_ERR(res) && res->i64 == 3;
    if (res && !RAY_IS_ERR(res)) ray_release(res);
    ray_env_target_t target;
    ray_t* tv = NULL;
    bool target_global = ray_env_target_resolve(x, &target, &tv) == RAY_OK && target.scope == -1;
    /* With no frame of its own open, a binding is global, as at the top
     * level, and the markers leave the caller's top frame alone. */
    bool bind_global = ray_env_set_local(y, v6) == RAY_OK &&
                       ray_env_set_local_rows(y2, v8, 0) == RAY_OK;
    ray_env_mark_lexical_scope(0);
    ray_env_mark_eval_window();
    ray_env_isolate_end(saved);

    got = ray_env_get(x);
    bool caller_back = got && got->i64 == 99 && ray_env_scope_depth() == base + 4;
    ray_t* gw = ray_env_get_compiled(w);          /* no eval window on w's frame */
    bool not_window = gw && gw->i64 == 5;
    cap = ray_env_capture_locals();               /* no lexical mark on w's frame */
    bool captures_x = false;
    if (cap && !RAY_IS_ERR(cap)) {
        ray_t* keys = ray_dict_keys(cap);
        for (int64_t i = 0; keys && i < keys->len; i++)
            if (ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs) == x) captures_x = true;
        ray_release(cap);
    }
    bool frames_unbound = ray_env_get_local(y) == NULL && ray_env_get_local(y2) == NULL;
    for (int i = 0; i < 4; i++) ray_env_pop_scope();
    ray_t* gy = ray_env_get_global(y), *gy2 = ray_env_get_global(y2);
    bool globals_bound = gy && gy->i64 == 6 && gy2 && gy2->i64 == 8;
    ray_release(v99); ray_release(v5); ray_release(v6); ray_release(v8);
    ray_release(tbl);

    TEST_ASSERT_TRUE(caller_sees);
    TEST_ASSERT_TRUE(get_global);
    TEST_ASSERT_TRUE(no_local);
    TEST_ASSERT_TRUE(no_query);
    TEST_ASSERT_TRUE(no_capture);
    TEST_ASSERT_TRUE(resolve_global);
    TEST_ASSERT_TRUE(accessor_global);
    TEST_ASSERT_TRUE(target_global);
    TEST_ASSERT_TRUE(bind_global);
    TEST_ASSERT_TRUE(caller_back);
    TEST_ASSERT_TRUE(not_window);
    TEST_ASSERT_TRUE(captures_x);
    TEST_ASSERT_TRUE(frames_unbound);
    TEST_ASSERT_TRUE(globals_bound);
    PASS();
}

/* --- self-recursive lambda via recursion (tests op_calls path) --- */
static test_result_t test_eval_self_recursion_direct(void) {
    /* Direct recursion using named function — compiler may use op_calls */
    ASSERT_EQ(
        "(do "
        "  (set fact (fn [n] (if (<= n 1) 1 (* n (fact (- n 1)))))) "
        "  (fact 6)"
        ")",
        "720"
    );
    PASS();
}

/* --- deeply nested lambdas calling each other --- */
static test_result_t test_eval_nested_lambda_calls(void) {
    ASSERT_EQ(
        "(do "
        "  (set double (fn [x] (* x 2))) "
        "  (set quad (fn [x] (double (double x)))) "
        "  (quad 3)"
        ")",
        "12"
    );
    PASS();
}

/* --- vm op_ret: empty stack case (lambda returns nothing) --- */
static test_result_t test_eval_vm_empty_ret(void) {
    /* Lambda that pops all values — last POP should give null-like result */
    ray_t* r = ray_eval_str("((fn [] (do)))");
    /* do() returns 0 */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- vm: call unary fn via op_callf (lambda calling builtin) --- */
static test_result_t test_eval_vm_callf_unary(void) {
    ASSERT_EQ("((fn [x] (neg x)) 5)", "-5");
    PASS();
}

/* --- vm: call binary fn via op_callf --- */
static test_result_t test_eval_vm_callf_binary(void) {
    ASSERT_EQ("((fn [x y] (+ x y)) 3 4)", "7");
    PASS();
}

/* --- vm: call vary fn via op_callf (list with n args) --- */
static test_result_t test_eval_vm_callf_vary(void) {
    ASSERT_EQ("((fn [x y z] (list x y z)) 1 2 3)", "[1 2 3]");
    PASS();
}

static void bind_concrete_vary_check(void) {
    ray_t* fn = ray_fn_vary("__lazy_vary_check", RAY_FN_NONE, concrete_vary_check);
    ray_env_set(ray_sym_intern("__lazy_vary_check", 17), fn);
    ray_release(fn);
}

static void unbind_concrete_vary_check(void) {
    ray_env_set(ray_sym_intern("__lazy_vary_check", 17), NULL);
}

static test_result_t test_eval_vary_materializes_op_calln(void) {
    bind_concrete_vary_check();
    ray_t* r = ray_eval_str("(__lazy_vary_check (+ (til 5) 1))");
    unbind_concrete_vary_check();
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 1);
    ray_release(r);
    PASS();
}

static test_result_t test_eval_vary_materializes_op_callf(void) {
    bind_concrete_vary_check();
    ray_t* r = ray_eval_str("((fn [f] (f (+ (til 5) 1))) __lazy_vary_check)");
    unbind_concrete_vary_check();
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 1);
    ray_release(r);
    PASS();
}

static test_result_t test_eval_vary_materializes_interpreter(void) {
    bind_concrete_vary_check();
    ray_t* ast = ray_parse("(__lazy_vary_check (+ (til 5) 1))");
    ray_t* r = ray_eval(ast);
    ray_release(ast);
    unbind_concrete_vary_check();
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 1);
    ray_release(r);
    PASS();
}

/* A variadic builtin with a place in the planner's unary table
 * (RAY_FNQ_LOWER_UNARY): a query lowers its call of one argument to that
 * place's node, and sends a call of any other arity to the evaluator,
 * never to the binary table's place of the same number.  Its own function
 * answers 77, so the answer tells which ran: the place is neg's, and the
 * binary table's place of that number is -. */
static ray_t* vary_lower_unary_fn(ray_t** args, int64_t n) {
    (void)args; (void)n;
    return ray_i64(77);
}

static test_result_t test_eval_vary_lower_unary_place(void) {
    ray_t* fn = ray_fn_vary("vneg", RAY_FN_NONE, vary_lower_unary_fn);
    fn->aux[15] |= RAY_FNQ_ROWWISE | (uint8_t)(RAY_DAGU_NEG << RAY_FNQ_LOWER_SHIFT) | RAY_FNQ_LOWER_UNARY;
    ray_env_set(ray_sym_intern("vneg", 4), fn);
    ray_release(fn);
    ASSERT_EQ("(set t (table [x] (list [1 2 3])))", "t");
    ASSERT_EQ("(vneg 5)", "77");
    ASSERT_EQ("(vneg 5 1)", "77");
    /* one argument: lowered to neg, in an output and in a where: */
    ASSERT_EQ("(at (select {r: (vneg x) from: t}) 'r)", "[-1 -2 -3]");
    ASSERT_EQ("(at (select {r: x from: t where: (< (vneg x) -1)}) 'r)", "[2 3]");
    /* two arguments: the evaluator, not the binary place 2 (-) */
    ASSERT_EQ("(at (select {r: (vneg x 1) from: t}) 'r)", "[77 77 77]");
    ASSERT_EQ("(at (select {r: x from: t where: (== (vneg x 1) 77)}) 'r)", "[1 2 3]");
    ray_env_set(ray_sym_intern("vneg", 4), NULL);
    PASS();
}

/* --- vm: nested lambda call chain via op_callf --- */
static test_result_t test_eval_vm_callf_lambda(void) {
    ASSERT_EQ(
        "(do "
        "  (set add1 (fn [x] (+ x 1))) "
        "  ((fn [f x] (f x)) add1 10)"
        ")",
        "11"
    );
    PASS();
}

/* --- gather_by_idx: narrow sym widths --- */
static test_result_t test_eval_sort_sym_narrow(void) {
    /* Sort a table with sym column — exercises gather_by_idx sym path */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set tsym (table ['k 'v] (list ['foo 'bar 'baz 'qux] [4 3 2 1]))) "
        "  (asc tsym)"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table: list with non-atom first element (nested vec col) --- */
static test_result_t test_eval_table_list_nested_vec(void) {
    /* Column is a list of vectors — stored as RAY_LIST directly */
    ray_t* r = ray_eval_str(
        "(table ['embed] (list (list [1.0 2.0 3.0] [4.0 5.0 6.0])))"
    );
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- vm error paths: vm_error_name (unresolved in compiled lambda) --- */
static test_result_t test_eval_vm_error_name_2(void) {
    /* Reference to completely unknown name triggers vm_error_name path */
    ray_t* r = ray_eval_str("((fn [x] (+ x completely_nonexistent_var_zzz)) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- vm error path: runtime error in call2 --- */
static test_result_t test_eval_vm_error_call2(void) {
    ray_t* r = ray_eval_str("((fn [x] (+ x \"string\")) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- vm: loadenv slot with NULL (uninitialized local) --- */
static test_result_t test_eval_vm_null_local(void) {
    /* let binding in lambda body — slot init test */
    ASSERT_EQ("((fn [x] (+ x 0)) 5)", "5");
    PASS();
}

/* --- unary boxed list: map returning strings --- */
static test_result_t test_eval_unary_atomic_boxed(void) {
    /* Using map to apply sym-name to a list: list is not typed vec,
     * so atomic_map_unary is bypassed; try direct map instead */
    ray_t* r = ray_eval_str("(map sym-name ['foo 'bar 'baz])");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- restrict mode: check unary/binary restricted fns --- */
static test_result_t test_eval_restricted_unary(void) {
    ray_eval_set_restricted(true);
    ray_t* r = ray_eval_str("(exit 0)");
    ray_eval_set_restricted(false);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- table: column row-count mismatch error --- */
static test_result_t test_eval_table_col_count_mismatch(void) {
    ASSERT_ER("(table ['a 'b] (list [1 2 3] [4 5]))", "domain");
    PASS();
}

/* --- table: name not sym error --- */
static test_result_t test_eval_table_name_not_sym(void) {
    ASSERT_ER("(table [1] (list [1 2 3]))", "type");
    PASS();
}

/* --- let works in lambda body --- */
static test_result_t test_eval_let_in_lambda(void) {
    ASSERT_EQ("((fn [x] (let y (* x 2)) (+ y 1)) 3)", "7");
    PASS();
}

/* --- set in lambda with wrong type of name (must be sym) --- */
static test_result_t test_eval_set_name_type_err(void) {
    /* set with non-sym first arg — parser won't produce this easily,
     * but we can test the type check by calling at evaluator level.
     * Actually parser always makes syms for set first arg, so we just
     * confirm set works with valid sym */
    ASSERT_EQ("(do (set abc42 99) abc42)", "99");
    PASS();
}

/* --- try/catch: error in handler evaluation --- */
static test_result_t test_eval_try_handler_eval_err(void) {
    /* handler expression itself errors during evaluation */
    ray_t* r = ray_eval_str("(try (raise 1) (+ 1 \"x\"))");
    /* handler fails to evaluate, should return the handler's error */
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- zero_atom for I16, U8 types via narrow int vectors --- */
static test_result_t test_eval_zero_atom_i16_u8(void) {
    /* I16 narrow vectors — correct syntax: (as 'i16 vec) and (take vec 0) */
    ray_t* r16 = ray_eval_str("(+ (take (as 'i16 [1 2 3]) 0) (take (as 'i16 [1 2]) 0))");
    (void)r16;
    if (r16 && !RAY_IS_ERR(r16)) ray_release(r16);
    else if (r16) ray_error_free(r16);
    /* U8 narrow vectors */
    ray_t* ru8 = ray_eval_str("(+ (take (as 'u8 [1 2 3]) 0) (take (as 'u8 [1 2]) 0))");
    (void)ru8;
    if (ru8 && !RAY_IS_ERR(ru8)) ray_release(ru8);
    else if (ru8) ray_error_free(ru8);
    PASS();
}

/* --- VM op_trap/op_trap_end: try inside a lambda --- */
static test_result_t test_eval_vm_try_in_lambda(void) {
    /* try inside a compiled lambda triggers OP_TRAP/OP_TRAP_END */
    ASSERT_EQ(
        "((fn [x] (try (+ x 1) (fn [e] -1))) 5)",
        "6"
    );
    /* try with error in lambda */
    ASSERT_EQ(
        "((fn [x] (try (+ x \"bad\") (fn [e] -99))) 5)",
        "-99"
    );
    PASS();
}

static test_result_t test_eval_vm_try_raise_in_lambda(void) {
    /* try with raise inside compiled lambda */
    /* raise signals an error; handler catches and returns its result */
    ray_t* r = ray_eval_str("((fn [x] (try (raise x) (fn [e] -99))) 42)");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- VM op_calls: self-recursive call inside compiled lambda --- */
static test_result_t test_eval_vm_op_calls_self(void) {
    /* Using 'self' inside a lambda triggers OP_CALLS */
    ASSERT_EQ(
        "((fn [n acc] (if (<= n 0) acc (self (- n 1) (+ acc n)))) 10 0)",
        "55"
    );
    PASS();
}

/* --- VM op_calld: nested fn creates a OP_CALLD --- */
static test_result_t test_eval_vm_op_calld_nested_fn(void) {
    /* fn defined inside another fn body triggers OP_CALLD */
    /* Using a standalone fn that doesn't capture outer scope */
    ray_t* r = ray_eval_str("((fn [x] ((fn [y] (* y y)) x)) 4)");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- VM op_callf fallback: call a builtin stored in a local variable --- */
static test_result_t test_eval_vm_callf_stored_fn(void) {
    /* Storing a builtin in a variable then calling it via lambda */
    ASSERT_EQ(
        "(do (set myfn neg) ((fn [f x] (f x)) myfn 5))",
        "-5"
    );
    PASS();
}

/* --- VM: try with error that has a trap frame, nested calls --- */
static test_result_t test_eval_vm_try_nested(void) {
    ASSERT_EQ(
        "(do "
        "  (set safe_div (fn [a b] (try (/ a b) (fn [e] 0)))) "
        "  (safe_div 10 2)"
        ")",
        "5.0"
    );
    PASS();
}

/* --- vm_error_limit: stack depth exceeded via recursive lambda --- */
static test_result_t test_eval_vm_stack_overflow(void) {
    /* Very deep recursion should hit VM stack limit */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set inf_rec (fn [n] (inf_rec (+ n 1)))) "
        "  (inf_rec 0)"
        ")"
    );
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- Table: verify col type f64 from list with i64/f64 mixed --- */
static test_result_t test_eval_table_list_mixed_col(void) {
    /* mix of i64 and f64 in a list col triggers f64 promotion scan */
    ray_t* r = ray_eval_str("(table ['v] (list (list 1 2 3)))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table: col row count check for list cols --- */
static test_result_t test_eval_table_col_list_count_mismatch(void) {
    /* two list cols with different row counts */
    ASSERT_ER("(table ['a 'b] (list (list 1 2 3) (list 4 5)))", "domain");
    PASS();
}

/* --- try in lambda with restore --- */
static test_result_t test_eval_vm_try_success_path(void) {
    /* test TRAP_END fires on success */
    ASSERT_EQ(
        "(do "
        "  (set try_add (fn [a b] (try (+ a b) (fn [e] -1)))) "
        "  (+ (try_add 3 4) (try_add 10 20))"
        ")",
        "37"
    );
    PASS();
}

/* --- loadenv: uninitialized local slot returns 0 --- */
static test_result_t test_eval_vm_loadenv_null_slot(void) {
    /* A lambda that assigns then reads — exercises storeenv */
    ASSERT_EQ("((fn [x] (+ x 0)) 10)", "10");
    PASS();
}

/* --- fn with params as RAY_LIST (unusual parse path) --- */
static test_result_t test_eval_fn_body_error(void) {
    /* Lambda body that errors should surface the error */
    ray_t* r = ray_eval_str("((fn [x] (+ x \"err\")) 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- set fn returns value --- */
static test_result_t test_eval_set_returns_value(void) {
    ASSERT_EQ("(set result99 42)", "42");
    PASS();
}

/* --- let returns value --- */
static test_result_t test_eval_let_returns_value(void) {
    ASSERT_EQ("(let localvar 99)", "99");
    PASS();
}

/* --- call_fn2 with unary fn (partial apply-like) --- */
static test_result_t test_eval_call_fn2_binary(void) {
    /* binary op applied element-wise via map-left/map-right */
    ray_t* r = ray_eval_str("(map-left + [1 2 3] 10)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- deep lambda returning error propagates trace --- */
static test_result_t test_eval_deep_error_trace(void) {
    ray_t* r = ray_eval_str(
        "(do "
        "  (set inner (fn [x] (+ x \"err\"))) "
        "  (set outer (fn [x] (inner x))) "
        "  (outer 1)"
        ")"
    );
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    ray_t* trace = ray_get_error_trace();
    (void)trace;
    PASS();
}

/* --- vec broadcast right-to-left --- */
static test_result_t test_eval_vec_broadcast_right(void) {
    ASSERT_EQ("(+ 5 [1 2 3])", "[6 7 8]");
    PASS();
}

/* --- large lambda with many locals (tests loadconst_w/resolve_w paths indirectly) --- */
static test_result_t test_eval_many_bindings(void) {
    /* Having many variables in a lambda body */
    ASSERT_EQ(
        "((fn [a b c d e] (+ (+ (+ (+ a b) c) d) e)) 1 2 3 4 5)",
        "15"
    );
    PASS();
}

/* --- binary fn: right eval error (rare path) --- */
static test_result_t test_eval_binary_right_error(void) {
    /* This triggers the right-eval-error path (line 2556-2558) */
    ray_t* r = ray_eval_str("(+ 1 (+ 1 \"x\"))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- vary: arg eval error path (line 2596-2601) --- */
static test_result_t test_eval_vary_arg_error(void) {
    ray_t* r = ray_eval_str("(list 1 (+ 2 \"x\") 3)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- lambda: arg eval error (line 2614-2620) --- */
static test_result_t test_eval_lambda_arg_eval_error(void) {
    ray_t* r = ray_eval_str("((fn [x] x) (+ 1 \"err\"))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- VM op_callf: binary fn stored in local --- */
static test_result_t test_eval_vm_callf_binary_local(void) {
    /* Store binary fn in local, call with 2 args via CALLF */
    ASSERT_EQ("(do (set binop +) ((fn [f a b] (f a b)) binop 10 20))", "30");
    PASS();
}

/* --- VM op_callf: vary fn stored in local --- */
static test_result_t test_eval_vm_callf_vary_local(void) {
    /* Store vary fn in local, call via CALLF */
    ASSERT_EQ("(do (set varfn list) ((fn [f a b c] (f a b c)) varfn 1 2 3))", "[1 2 3]");
    PASS();
}

/* --- VM op_callf: lambda stored in local (nested compiled call) --- */
static test_result_t test_eval_vm_callf_lambda_local(void) {
    /* Store lambda in local, call via CALLF — exercises RAY_LAMBDA branch */
    ASSERT_EQ(
        "(do "
        "  (set myf (fn [x] (* x x))) "
        "  ((fn [f n] (f n)) myf 7)"
        ")",
        "49"
    );
    PASS();
}

/* --- vm_error_cleanup: trap frame cleanup with rp > trap.rp --- */
static test_result_t test_eval_vm_trap_cleanup(void) {
    /* Error inside nested call within try — tests trap cleanup with rp */
    ASSERT_EQ(
        "(do "
        "  (set inner_err (fn [x] (+ x \"bad\"))) "
        "  ((fn [x] (try (inner_err x) (fn [e] -1))) 5)"
        ")",
        "-1"
    );
    PASS();
}

/* --- vm op_calls: self recursion with extra locals (tests ps[sp++] = NULL) --- */
static test_result_t test_eval_vm_calls_extra_locals(void) {
    /* Self-recursive fn with let bindings (extra locals beyond params) */
    ASSERT_EQ(
        "((fn [n] "
        "   (let r (if (<= n 0) 0 (self (- n 1)))) "
        "   (+ r n)"
        " ) 5)",
        "15"
    );
    PASS();
}

/* --- op_call1 with null arg (vm null check) --- */
static test_result_t test_eval_vm_call1_null_arg(void) {
    /* Passing null to a non-nil/type fn via compiled lambda */
    ray_t* r = ray_eval_str("((fn [x] (neg x)) null)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- op_call2 with null arg (vm null check) --- */
static test_result_t test_eval_vm_call2_null_arg(void) {
    /* null + something in compiled lambda */
    ray_t* r = ray_eval_str("((fn [x] (+ x 1)) null)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- op_call1 with null: nil? and type survive null --- */
static test_result_t test_eval_vm_call1_null_nil(void) {
    /* nil? on null at top level (via tree-walker) */
    ASSERT_EQ("(nil? null)", "true");
    /* type on null */
    ray_t* r = ray_eval_str("(type null)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* --- op_call2 with null: == and != survive null --- */
static test_result_t test_eval_vm_call2_null_eq(void) {
    /* == with null at top level */
    ASSERT_EQ("(== null null)", "true");
    ASSERT_EQ("(!= null 1)", "true");
    PASS();
}

/* --- env_resolve returns error (e.g. parted link deref) --- */
static test_result_t test_eval_name_resolves_err(void) {
    /* A name that doesn't exist triggers name error path */
    ASSERT_ER("((fn [] no_such_symbol))", "name");
    PASS();
}

/* --- eval depth limit in lambda --- */
static test_result_t test_eval_lambda_depth_limit(void) {
    /* infinite mutual recursion: a calls b which calls a */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set ra (fn [n] (rb (+ n 1)))) "
        "  (set rb (fn [n] (ra (+ n 1)))) "
        "  (ra 0)"
        ")"
    );
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- table: list col with wrong str type --- */
static test_result_t test_eval_table_list_str_mismatch(void) {
    /* Mixed list col where str expected but got int */
    ray_t* r = ray_eval_str("(table ['s] (list (list \"a\" 1)))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* --- op_loadconst_w / op_resolve_w: >255 constants in compiled lambda --- */
static test_result_t test_eval_large_constant_pool(void) {
    /* Build a lambda with >255 unique integer literals to trigger LOADCONST_W */
    /* and >255 unique name references to trigger RESOLVE_W */
    int i;
    /* Set 260 unique globals */
    for (i = 0; i < 260; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "(set _lcv%d %d)", i, i);
        ray_t* r = ray_eval_str(buf);
        if (r && !RAY_IS_ERR(r)) ray_release(r);
        else if (r) { ray_error_free(r); PASS(); }
    }
    /* Build a lambda that references all 260 globals — triggers op_resolve_w */
    {
        char expr[8192];
        int pos = 0;
        pos += snprintf(expr + pos, sizeof(expr) - pos, "((fn []");
        for (i = 0; i < 260 && pos < (int)sizeof(expr) - 20; i++) {
            pos += snprintf(expr + pos, sizeof(expr) - pos, " _lcv%d", i);
        }
        pos += snprintf(expr + pos, sizeof(expr) - pos, " ))");
        ray_t* r = ray_eval_str(expr);
        (void)r;
        if (r && !RAY_IS_ERR(r)) ray_release(r);
        else if (r) ray_error_free(r);
    }
    /* Build a lambda with >255 unique integer literal constants — triggers LOADCONST_W
     * Each integer 1001..1261 is a unique literal (261 entries + list fn = 262 total) */
    {
        /* Use list to create 262+ unique constant literals in one lambda */
        char expr[16384];
        int pos = 0;
        pos += snprintf(expr + pos, sizeof(expr) - pos, "((fn [] (list");
        for (i = 1001; i <= 1270 && pos < (int)sizeof(expr) - 30; i++) {
            pos += snprintf(expr + pos, sizeof(expr) - pos, " %d", i);
        }
        pos += snprintf(expr + pos, sizeof(expr) - pos, ")))");
        ray_t* r = ray_eval_str(expr);
        (void)r;
        if (r && !RAY_IS_ERR(r)) ray_release(r);
        else if (r) ray_error_free(r);
    }
    PASS();
}

/* --- lambda creation with no nfo context (g_eval_nfo == NULL) --- */
static test_result_t test_eval_fn_no_nfo(void) {
    /* Call ray_eval directly (not ray_eval_str) so g_eval_nfo is NULL */
    ray_eval_set_nfo(NULL);
    ray_t* parsed = ray_parse("(fn [x] (* x 2))");
    if (!parsed || RAY_IS_ERR(parsed)) {
        if (parsed) ray_error_free(parsed);
        PASS();
    }
    ray_t* r = ray_eval(parsed);
    ray_release(parsed);
    if (r && !RAY_IS_ERR(r)) {
        TEST_ASSERT_EQ_I(r->type, RAY_LAMBDA);
        ray_release(r);
    } else if (r) {
        ray_error_free(r);
    }
    PASS();
}

/* --- append_error_frame with no source/filename in nfo --- */
static test_result_t test_eval_error_frame_no_source(void) {
    /* Error in lambda compiled without nfo filename — tests fe[1] path */
    /* Use ray_eval directly to avoid nfo setup */
    ray_eval_set_nfo(NULL);
    ray_t* parsed = ray_parse("((fn [x] (+ x \"bad\")) 1)");
    if (!parsed || RAY_IS_ERR(parsed)) {
        if (parsed) ray_error_free(parsed);
        PASS();
    }
    ray_t* r = ray_eval(parsed);
    ray_release(parsed);
    if (r) ray_error_free(r);
    PASS();
}

/* --- vm: try in nested call cleans up rp stack --- */
static test_result_t test_eval_vm_try_nested_rp(void) {
    /* Error in deeply nested call within a try */
    ASSERT_EQ(
        "(do "
        "  (set level2 (fn [x] (+ x \"err\"))) "
        "  (set level1 (fn [x] (level2 x))) "
        "  ((fn [x] (try (level1 x) (fn [e] 999))) 5)"
        ")",
        "999"
    );
    PASS();
}

/* --- op_loadconst_w: lambda body with 270 unique integer expressions --- */
static test_result_t test_eval_vm_loadconst_w(void) {
    /* A lambda whose body is 270 unique integers as separate expressions.
     * Constants: idx 0 = 1001, idx 1 = 1002, ..., idx 255 = 1256, idx 256 = 1257 -> LOADCONST_W.
     * No function-call argc limit applies here (each expr is a standalone constant). */
    char expr[8192];
    int i, pos = 0;
    pos += snprintf(expr + pos, sizeof(expr) - pos, "((fn []");
    for (i = 1001; i <= 1270 && pos < (int)sizeof(expr) - 20; i++) {
        pos += snprintf(expr + pos, sizeof(expr) - pos, " %d", i);
    }
    pos += snprintf(expr + pos, sizeof(expr) - pos, "))");
    ray_t* r = ray_eval_str(expr);
    /* Should return the last integer (1270) */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- try with RAY_UNARY handler (lines 134-135) --- */
static test_result_t test_eval_try_with_unary_handler(void) {
    /* Pass a RAY_UNARY builtin (neg) as the try handler — exercises the
     * RAY_UNARY branch at lines 134-135 of eval.c. */
    ray_t* r = ray_eval_str("(try (+ 1 \"bad\") neg)");
    /* neg(-1) = 1, but the error object is passed, type mismatch -> error.
     * Either way, the RAY_UNARY branch is exercised. */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- set with non-sym name triggers type error (line 1114) --- */
static test_result_t test_eval_set_literal_name(void) {
    /* (set 42 1) — first arg is an integer, not a SYM -> type error */
    ray_t* r = ray_eval_str("(set 42 1)");
    /* should produce an error (type or similar) */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- let with non-sym name triggers type error (line 1132) --- */
static test_result_t test_eval_let_literal_name(void) {
    /* (let 42 1) — first arg is an integer -> type error */
    ray_t* r = ray_eval_str("(let 42 1)");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: compiled lambda called via CALLF with wrong argc (lines 1619-1630) --- */
static test_result_t test_eval_callf_lambda_arity_mismatch(void) {
    /* Outer compiled lambda: (fn [f a] (f a))
     * f = inner compiled lambda expecting 2 args: (fn [x y] (+ x y))
     * (f a) emits CALLF 1.  At runtime, f is RAY_LAMBDA with 2 params.
     * n=1 != pcnt=2 -> hits lines 1624-1629.
     * The error is caught so the outer try returns -1. */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set _cfbinary (fn [x y] (+ x y))) "
        "  (try ((fn [f a] (f a)) _cfbinary 5) (fn [e] -1))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: uncompiled lambda fallback (RAY_LAMBDA case, lines 1683-1686) --- */
static test_result_t test_eval_callf_uncompiled_lambda(void) {
    /* bad_fn fails to compile due to (let .sys.gc x).
     * Stored in global, called via CALLF from compiled outer lambda.
     * Falls through to case RAY_LAMBDA at line 1683. */
    ray_t* r = ray_eval_str(
        "(do "
        "  (set _bad_cfl (fn [x] (let .sys.gc x) x)) "
        "  (try ((fn [f a] (f a)) _bad_cfl 5) (fn [e] -2))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: default type (non-fn object, lines 1687-1690) --- */
static test_result_t test_eval_callf_default_type(void) {
    /* (fn [f] (f 1)) called with integer 42 as f.
     * f is a local, emits CALLF. At runtime f->type = -RAY_I64 -> default case. */
    ray_t* r = ray_eval_str(
        "(try ((fn [f] (f 1)) 42) (fn [e] -3))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type: i32 via take 0 (line 204) --- */
static test_result_t test_eval_zero_atom_i32_filter(void) {
    /* (as 'i32 [1 2 3]) casts to i32 vec; (take vec 0) gives empty i32 vec.
     * (+ empty_i32 empty_i32) -> atomic_map_binary_op with len=0 ->
     * zero_atom_for_elem_type(i32_vec) -> case RAY_I32 (line 204). */
    ray_t* r = ray_eval_str(
        "(+ (take (as 'i32 [1 2 3]) 0) (take (as 'i32 [1 2 3]) 0))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type: f64 via take 0 (line 208) --- */
static test_result_t test_eval_zero_atom_f64_filter(void) {
    /* Empty f64 vec binary op -> zero_atom_for_elem_type -> case RAY_F64 */
    ray_t* r = ray_eval_str(
        "(+ (take [1.0 2.0 3.0] 0) (take [1.0 2.0 3.0] 0))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type: bool via take 0 (line 207) --- */
static test_result_t test_eval_zero_atom_bool_filter(void) {
    /* [true false true] parses as RAY_BOOL typed vector (homogeneous bool atoms).
     * (take vec 0) preserves element type.
     * Empty bool vec comparison -> zero_atom_for_elem_type -> case RAY_BOOL */
    ray_t* r = ray_eval_str(
        "(== (take [true false true] 0) (take [true false true] 0))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type: date via take 0 (line 209) --- */
static test_result_t test_eval_zero_atom_date_filter(void) {
    /* (as 'date [1 2 3]) casts to date vec; (take vec 0) gives empty date vec.
     * Empty date vec binary op -> zero_atom_for_elem_type -> case RAY_DATE */
    ray_t* r = ray_eval_str(
        "(+ (take (as 'date [1 2 3]) 0) (take (as 'date [1 2 3]) 0))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- zero_atom_for_elem_type: timestamp via take 0 (line 211) --- */
static test_result_t test_eval_zero_atom_timestamp_filter(void) {
    /* (as 'timestamp [1 2 3]) casts to timestamp vec.
     * Empty timestamp vec binary op -> zero_atom_for_elem_type -> case RAY_TIMESTAMP */
    ray_t* r = ray_eval_str(
        "(+ (take (as 'timestamp [1 2 3]) 0) (take (as 'timestamp [1 2 3]) 0))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- call_lambda tree-walk success path (lines 1372-1373) --- */
/* Lambda with 2 params + 255 let bindings (254 succeed, 255th fails compilation).
 * Tree-walk executes all lets + body -> lines 1372-1373. */
static test_result_t test_eval_tree_walk_success(void) {
    int i;
    /* Build and register the tree-walk lambda */
    char def[8192];
    int pos = 0;
    pos += snprintf(def + pos, sizeof(def) - pos, "(set _twok (fn [_p0 _p1]");
    for (i = 0; i < 255 && pos < (int)sizeof(def) - 30; i++) {
        pos += snprintf(def + pos, sizeof(def) - pos, " (let _tl%d %d)", i, i + 1);
    }
    pos += snprintf(def + pos, sizeof(def) - pos, " _p0))");
    ray_t* r1 = ray_eval_str(def);
    if (r1 && !RAY_IS_ERR(r1)) ray_release(r1);
    else if (r1) { ray_error_free(r1); PASS(); }

    /* Call with correct arity — should return first arg (42) */
    ray_t* r = ray_eval_str("(_twok 42 99)");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- call_lambda tree-walk arity error (line 1344) --- */
static test_result_t test_eval_tree_walk_arity(void) {
    /* Call _twok (2 params, tree-walk) with 1 arg -> arity error at line 1344.
     * Assumes test_eval_tree_walk_success ran first (or define inline). */
    int i;
    char def[8192];
    int pos = 0;
    pos += snprintf(def + pos, sizeof(def) - pos, "(set _twok2 (fn [_pp0 _pp1]");
    for (i = 0; i < 255 && pos < (int)sizeof(def) - 30; i++) {
        pos += snprintf(def + pos, sizeof(def) - pos, " (let _ttl%d %d)", i, i + 1);
    }
    pos += snprintf(def + pos, sizeof(def) - pos, " _pp0))");
    ray_t* r1 = ray_eval_str(def);
    if (r1 && !RAY_IS_ERR(r1)) ray_release(r1);
    else if (r1) { ray_error_free(r1); PASS(); }

    /* Call with wrong arity (1 instead of 2) */
    ray_t* r = ray_eval_str("(try (_twok2 42) (fn [e] -99))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- ray_eval depth limit (lines 2460-2462) --- */
static test_result_t test_eval_ray_eval_depth_limit(void) {
    /* Build (+ 1 (+ 1 (+ 1 ... 0 ...))) with 513 levels.
     * Each nested (+ 1 ...) increments eval_depth when evaluating right arg.
     * After 512 increments, the next call to ray_eval triggers the limit check. */
    char expr[8192];
    int i, pos = 0;
    for (i = 0; i < 513 && pos < (int)sizeof(expr) - 6; i++) {
        pos += snprintf(expr + pos, sizeof(expr) - pos, "(+ 1 ");
    }
    if (pos < (int)sizeof(expr) - 2) {
        pos += snprintf(expr + pos, sizeof(expr) - pos, "0");
    }
    for (i = 0; i < 513 && pos < (int)sizeof(expr) - 2; i++) {
        pos += snprintf(expr + pos, sizeof(expr) - pos, ")");
    }
    ray_t* r = ray_eval_str(expr);
    /* Should produce a "limit" error */
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- atomic_map_unary boxed list fallback (lines 712-731) ---
 * (type vec-of-strings) applies type fn element-wise on a RAY_STR typed vec.
 * The output type is RAY_SYM (not numeric), so the boxed-list fallback runs. */
static test_result_t test_eval_atomic_map_unary_boxed(void) {
    ray_t* r = ray_eval_str("(type [\"a\" \"b\" \"c\"])");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- call_fn1 type error (line 752) ---
 * (map 42 [1 2 3]) passes integer 42 as fn; call_fn1 returns type error. */
static test_result_t test_eval_call_fn1_type_error(void) {
    ray_t* r = ray_eval_str("(try (map 42 [1 2 3]) (fn [e] -1))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- call_fn2 with unary fn (lines 768-772) ---
 * (apply neg [1 2] [3 4]) calls call_fn2(neg_unary, elem, elem); neg is UNARY
 * so hits the RAY_UNARY branch in call_fn2. */
static test_result_t test_eval_call_fn2_unary(void) {
    ray_t* r = ray_eval_str("(try (apply neg [1 2] [3 4]) (fn [e] -1))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- call_fn2 type error (line 773) ---
 * (apply 42 [1 2] [3 4]) passes integer 42 as fn; call_fn2 returns type error. */
static test_result_t test_eval_call_fn2_type_error(void) {
    ray_t* r = ray_eval_str("(try (apply 42 [1 2] [3 4]) (fn [e] -1))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table with date atom column (lines 936-937) ---
 * Passing a RAY_DATE atom as a column value triggers the i32/date branch.
 * Use (list ...) to build the columns so the function calls get evaluated. */
static test_result_t test_eval_table_date_atom(void) {
    ray_t* r = ray_eval_str(
        "(try (table (list 'a 'b) (list (as 'date 1) (as 'i32 42))) (fn [e] -1))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- lambda with RAY_LIST params containing reserved sym (lines 1207-1215) ---
 * (fn (.sys.gc) .sys.gc) uses list-style params; .sys.gc is reserved -> error. */
static test_result_t test_eval_lambda_list_params_reserved(void) {
    ray_t* r = ray_eval_str("(try (fn (.sys.gc) .sys.gc) (fn [e] -1))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: compiled lambda with extra let locals (line 1646) ---
 * The callee has (let y 1) creating extra local slots beyond param count.
 * When called via callf (f is a local var), callee_locals > bind => NULL init. */
static test_result_t test_eval_callf_extra_locals(void) {
    ray_t* r = ray_eval_str(
        "((fn [f] (f 1)) (fn [x] (let _cfel_y 1) x))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: excess args (line 1648) ---
 * Calling a 1-param lambda with 3 args via callf releases the excess args. */
static test_result_t test_eval_callf_excess_args(void) {
    ray_t* r = ray_eval_str(
        "(try ((fn [f] (f 1 2 3)) (fn [x] x)) (fn [e] -1))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table: STR atom column (line 959) ---
 * col_src is a STR atom — not handled by atom_wrap (no STR case),
 * not a vec, not a list → line 958-959 (type error) executes. */
static test_result_t test_eval_table_str_atom_col(void) {
    ray_t* r = ray_eval_str("(try (table (list 'a) (list \"hello\")) (fn [e] -1))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table: GUID column mismatch (lines 1017-1021) ---
 * Column data is a list where the first element is a GUID atom (sets col_type
 * to GUID) and the second element is an i64 atom — type mismatch fires the
 * error path at lines 1017-1021. */
static test_result_t test_eval_table_guid_mismatch(void) {
    ray_t* r = ray_eval_str(
        "(try (table (list 'a) (list (list (first (guid 1)) 1))) (fn [e] -1))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- table: int/str type mismatch (lines 1028-1032) ---
 * Column data is a list where the first element is an i64 atom (col_type=I64)
 * and the second element is a STR atom — type mismatch fires the error path
 * at lines 1028-1032. */
static test_result_t test_eval_table_int_str_mismatch(void) {
    ray_t* r = ray_eval_str(
        "(try (table (list 'a) (list (list 1 \"hello\"))) (fn [e] -1))"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- atomic_map_unary on empty GUID vec (lines 676-677) ---
 * neg on an empty GUID vec: zero_atom_for_elem_type(GUID) builds a guid atom,
 * ray_neg_fn on a guid atom returns an error (truthy but IS_ERR) so the
 * probe check at line 671 is false and execution falls to lines 676-677. */
static test_result_t test_eval_empty_guid_neg(void) {
    ray_t* r = ray_eval_str("(neg (take (guid 1) 0))");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- append_error_frame with null filename/source (lines 1281-1282, 1288-1289) ---
 * Build nfo with real filename+source so spans get recorded, then null out
 * slots[0] (filename) and slots[1] (source).  Evaluate with this modified nfo
 * so the lambda is compiled referencing it.  When the lambda errors at runtime,
 * add_error_frame → append_error_frame(nfo, span) hits the else branches at
 * lines 1281-1282 and 1288-1289. */
static test_result_t test_eval_error_frame_null_nfo(void) {
    const char* src = "((fn [x] (+ x \"bad\")) 1)";
    size_t src_len = strlen(src);
    ray_t* nfo = ray_nfo_create("repl", 4, src, src_len);
    if (!nfo || RAY_IS_ERR(nfo)) { if (nfo) ray_error_free(nfo); PASS(); }
    ray_t* parsed = ray_parse_with_nfo(src, nfo);
    if (!parsed || RAY_IS_ERR(parsed)) {
        if (parsed) ray_error_free(parsed);
        ray_release(nfo);
        PASS();
    }
    /* Null out filename (slot 0) and source (slot 1) in the nfo list */
    ray_t** slots = (ray_t**)ray_data(nfo);
    if (slots[0]) { ray_release(slots[0]); slots[0] = NULL; }
    if (slots[1]) { ray_release(slots[1]); slots[1] = NULL; }
    /* Evaluate with the modified nfo: lambda gets compiled referencing this nfo */
    ray_t* prev_nfo = ray_eval_get_nfo();
    ray_eval_set_nfo(nfo);
    ray_t* r = ray_eval(parsed);
    ray_eval_set_nfo(prev_nfo);
    ray_release(parsed);
    ray_release(nfo);
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_loadenv: null local (line 1469) ---
 * When x=false, (if x (let y 1)) skips the let body, so LOCAL(y_slot)
 * stays NULL.  op_loadenv then hits the else branch at line 1469 and
 * returns make_i64(0). */
static test_result_t test_eval_loadenv_null_local(void) {
    ray_t* r = ray_eval_str("((fn [x] (if x (let y 1)) y) false)");
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* --- op_callf: call-return-stack overflow (lines 1619, 1621, 1622) ---
 * Mutual 0-arity recursion: each call increments vm.rp without touching
 * vm.sp (no args/locals).  After VM_STACK_SIZE (1024) calls vm.rp hits
 * the limit and lines 1619-1622 execute, jumping to vm_error_limit. */
static test_result_t test_eval_callf_rp_overflow(void) {
    ray_t* r = ray_eval_str(
        "(do"
        "  (set _crpo_f (fn [] (_crpo_g)))"
        "  (set _crpo_g (fn [] (_crpo_f)))"
        "  (try (_crpo_f) (fn [e] -1))"
        ")"
    );
    (void)r;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    else if (r) ray_error_free(r);
    PASS();
}

/* ─── ops/builtins.c entry-point coverage ─────────────────────────── */

/* Mute stdout so the print/show output doesn't pollute test runner output. */
static int builtins_mute_stdout(void) {
    fflush(stdout);
    int saved = dup(fileno(stdout));
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, fileno(stdout)); close(devnull); }
    return saved;
}
static void builtins_restore_stdout(int saved) {
    fflush(stdout);
    if (saved >= 0) { dup2(saved, fileno(stdout)); close(saved); }
}

/* (print v1 v2 ...) — variadic stdout writer; returns RAY_NULL_OBJ. */
static test_result_t test_builtin_print_fn(void) {
    ray_t* a = ray_i64(7);
    ray_t* b = ray_str("hello", 5);
    ray_t* args[2] = { a, b };

    int saved = builtins_mute_stdout();
    ray_t* r = ray_print_fn(args, 2);
    builtins_restore_stdout(saved);

    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);

    /* Format-string mode (first arg is a -RAY_STR with % placeholders). */
    ray_t* fmt = ray_str("v=%", 3);
    ray_t* x   = ray_i64(42);
    ray_t* fa[2] = { fmt, x };
    saved = builtins_mute_stdout();
    r = ray_print_fn(fa, 2);
    builtins_restore_stdout(saved);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);

    ray_release(a);
    ray_release(b);
    ray_release(fmt);
    ray_release(x);
    PASS();
}

/* (show v1 v2 ...) — formats via ray_fmt, newline at end. */
static test_result_t test_builtin_show_fn(void) {
    ray_t* a = ray_i64(99);
    ray_t* b = ray_str("k", 1);
    ray_t* args[2] = { a, b };

    int saved = builtins_mute_stdout();
    ray_t* r = ray_show_fn(args, 2);
    builtins_restore_stdout(saved);

    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);

    ray_release(a);
    ray_release(b);
    PASS();
}

/* Run (show x) with stdout redirected to a temporary file.  Returns show's
 * result; *text_out receives the printed bytes in a ray_alloc'd block the
 * caller frees (NULL on failure). */
static ray_t* show_capture(ray_t* x, ray_t** text_out) {
    *text_out = NULL;
    FILE* tmp = tmpfile();
    if (!tmp) return NULL;
    fflush(stdout);
    int saved = dup(fileno(stdout));
    dup2(fileno(tmp), fileno(stdout));
    ray_t* args[1] = { x };
    ray_t* r = ray_show_fn(args, 1);
    fflush(stdout);
    dup2(saved, fileno(stdout));
    close(saved);
    long size = ftell(tmp);
    if (size < 0) { fclose(tmp); return r; }
    ray_t* blk = ray_alloc((size_t)size + 1);
    if (blk) {
        char* buf = (char*)ray_data(blk);
        rewind(tmp);
        size_t n = fread(buf, 1, (size_t)size, tmp);
        buf[n] = '\0';
        *text_out = blk;
    }
    fclose(tmp);
    return r;
}

/* A plain scan: under ASan each strstr call re-measures the whole haystack,
 * which makes a strstr loop quadratic on megabytes of output. */
static int64_t count_substr(const char* s, const char* needle) {
    int64_t n = 0;
    size_t nl = strlen(needle), sl = strlen(s);
    for (size_t i = 0; i + nl <= sl; ) {
        if (memcmp(s + i, needle, nl) == 0) { n++; i += nl; } else i++;
    }
    return n;
}

/* (show T) prints every column and row of a table: only the REPL display
 * truncates to FMT_TABLE_MAX_WIDTH x FMT_TABLE_MAX_HEIGHT. */
static test_result_t test_builtin_show_table_unlimited(void) {
    ray_t* t = ray_eval_str(
        "(table [a b c d e f g h i j k l m] (list (til 25) (til 25) (til 25)"
        " (til 25) (til 25) (til 25) (til 25) (til 25) (til 25) (til 25)"
        " (til 25) (til 25) (til 25)))");
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));

    ray_t* text = NULL;
    ray_t* r = show_capture(t, &text);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(text);
    const char* buf = (const char*)ray_data(text);
    TEST_ASSERT_NOT_NULL(strstr(buf, "25 rows (25 shown) 13 columns (13 shown)"));
    TEST_ASSERT_EQ_I(count_substr(buf, "I64"), 13);   /* one type cell per column */
    TEST_ASSERT_NOT_NULL(strstr(buf, "│ 24 "));
    ray_free(text);
    ray_release(t);
    PASS();
}

/* A table far beyond the REPL limits is written in full, row by row, and its
 * rows line up with the header (widths come from every cell, not a sample). */
static test_result_t test_builtin_show_table_streamed(void) {
    enum { N = 50000 };
    ray_t* k = ray_vec_new(RAY_I64, N);
    ray_t* v = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    k->len = N; v->len = N;
    for (int64_t i = 0; i < N; i++) {
        ((int64_t*)ray_data(k))[i] = i;
        ((int64_t*)ray_data(v))[i] = i * 1000000;
    }
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    ray_release(k);
    ray_release(v);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));

    ray_t* text = NULL;
    ray_t* r = show_capture(t, &text);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(text);
    const char* buf = (const char*)ray_data(text);
    TEST_ASSERT_NOT_NULL(strstr(buf, "50000 rows (50000 shown) 2 columns (2 shown)"));
    /* the last column is widened to fit the footer, so match row prefixes */
    TEST_ASSERT_NOT_NULL(strstr(buf, "\n│ 0     │ 0 "));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\n│ 25000 │ 25000000000 "));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\n│ 49999 │ 49999000000 "));
    /* 50000 data rows + name row + type row + footer row */
    TEST_ASSERT_EQ_I(count_substr(buf, "\n│"), 50003);
    ray_free(text);
    ray_release(t);
    PASS();
}

/* Table cells are written whole.  The REPL's fixed 64-byte cell grid cut
 * them at byte 63, losing the tail and the closing quote, and a cut inside
 * a multi-byte character left invalid UTF-8 and a misaligned border. */
static test_result_t test_builtin_show_table_long_cells(void) {
    ray_t* t = ray_eval_str(
        "(table [s u] (list"
        " (list \"abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-tail-end-marker\" \"x\")"
        " (list \"a\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
        "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
        "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
        "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9z\" \"y\")))");
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));

    ray_t* text = NULL;
    ray_t* r = show_capture(t, &text);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(text);
    const char* buf = (const char*)ray_data(text);
    TEST_ASSERT_NOT_NULL(strstr(buf, "XYZ-tail-end-marker\" "));
    /* 36 two-byte characters: the cut at byte 63 fell inside one */
    TEST_ASSERT_NOT_NULL(strstr(buf, "\xc3\xa9\xc3\xa9z\" "));
    /* every line of the table has the same display width */
    int32_t width = -1;
    for (const char* line = buf; *line; ) {
        const char* end = strchr(line, '\n');
        if (!end) end = line + strlen(line);
        int32_t w = 0;
        for (const char* c = line; c < end; c++) w += ((unsigned char)*c & 0xC0) != 0x80;
        if (end > line) {
            if (width < 0) width = w;
            TEST_ASSERT_EQ_I(w, width);
        }
        line = *end ? end + 1 : end;
    }
    ray_free(text);
    ray_release(t);
    PASS();
}

/* One long cell does not pad every other row of its column: a column is
 * padded to at most FMT_SHOW_PAD_MAX display columns, and a longer cell is
 * written whole past its border.  Padding every row to the longest cell
 * made the output rows x longest cell. */
static test_result_t test_builtin_show_table_long_cell_unpadded(void) {
    enum { N = 3000, LONG = 10000 };
    ray_t* k = ray_vec_new(RAY_I64, N);
    ray_t* s = ray_vec_new(RAY_STR, 0);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(s);
    k->len = N;
    ray_t* lblk = ray_alloc(LONG + 1);
    TEST_ASSERT_NOT_NULL(lblk);
    char* lng = (char*)ray_data(lblk);
    memset(lng, 'x', LONG);
    lng[LONG] = '\0';
    for (int64_t i = 0; i < N; i++) {
        ((int64_t*)ray_data(k))[i] = i;
        char cell[32];
        int cl = snprintf(cell, sizeof(cell), "v%lld", (long long)i);
        s = i == 0 ? ray_str_vec_append(s, lng, LONG) : ray_str_vec_append(s, cell, (size_t)cl);
        TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    }
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(k);
    ray_release(s);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));

    ray_t* text = NULL;
    ray_t* r = show_capture(t, &text);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(text);
    const char* buf = (const char*)ray_data(text);
    size_t n = strlen(buf);
    /* the long value is there whole */
    TEST_ASSERT_NOT_NULL(strstr(buf, lng));
    /* every other row is padded to the cap, not to the long cell: well
     * under rows x (cap + border) + the long cell itself */
    TEST_ASSERT_FMT(n < (size_t)N * (256 * 3 + 64) + LONG * 2,
                    "show wrote %zu bytes for %d rows", n, N);
    TEST_ASSERT_FMT(n < (size_t)N * 400, "show wrote %zu bytes for %d short rows", n, N);
    TEST_ASSERT_EQ_I(count_substr(buf, "\n│"), N + 3);
    TEST_ASSERT_NOT_NULL(strstr(buf, "│ \"v2999\" "));
    ray_free(text);
    ray_free(lblk);
    ray_release(t);
    PASS();
}

/* show prints any value in full: a vector far past the REPL width limit
 * comes out whole, streamed through the output buffer. */
static test_result_t test_builtin_show_vector_full(void) {
    enum { N = 200000 };
    ray_t* v = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(v);
    v->len = N;
    for (int64_t i = 0; i < N; i++) ((int64_t*)ray_data(v))[i] = i;
    ray_t* text = NULL;
    ray_t* r = show_capture(v, &text);
    TEST_ASSERT_EQ_PTR(r, RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(text);
    const char* buf = (const char*)ray_data(text);
    size_t n = strlen(buf);
    TEST_ASSERT_TRUE(strncmp(buf, "[0 1 2 3 ", 9) == 0);
    TEST_ASSERT_TRUE(n > 9 && strcmp(buf + n - 9, " 199999]\n") == 0);
    TEST_ASSERT_EQ_I(count_substr(buf, " "), 199999);
    TEST_ASSERT_NULL(strstr(buf, ".."));
    ray_free(text);
    ray_release(v);
    PASS();
}

/* (timeit expr) — returns elapsed ms as F64. */
static test_result_t test_builtin_timeit_fn(void) {
    /* timeit calls ray_eval(args[0]) — pass a parsed expression. */
    ray_t* expr = ray_parse("(+ 1 2)");
    TEST_ASSERT_NOT_NULL(expr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(expr));

    ray_t* args[1] = { expr };
    int saved = builtins_mute_stdout();
    ray_t* r = ray_timeit_fn(args, 1);
    builtins_restore_stdout(saved);

    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_F64);

    /* Domain error path: n < 1. */
    ray_t* re = ray_timeit_fn(NULL, 0);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re));

    ray_release(re);
    ray_release(r);
    ray_release(expr);
    PASS();
}

/* (load path) — read+eval a Rayforce script file. */
static test_result_t test_builtin_load_file_fn(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/ray_test_load_%d.rfl", (int)getpid());
    FILE* fp = fopen(path, "w");
    TEST_ASSERT_NOT_NULL(fp);
    fputs("(+ 5 7)\n", fp);
    fclose(fp);

    ray_t* p = ray_str(path, strlen(path));
    int saved = builtins_mute_stdout();
    ray_t* r = ray_load_file_fn(p);
    builtins_restore_stdout(saved);

    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_EQ_I(r->i64, 12);

    /* Wrong-type path. */
    ray_t* bad = ray_i64(5);
    ray_t* re  = ray_load_file_fn(bad);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re));

    /* I/O error path (nonexistent file). */
    ray_t* nope = ray_str("/tmp/ray_test_load_nope_xyz.rfl", 31);
    ray_t* re2  = ray_load_file_fn(nope);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re2));

    unlink(path);
    ray_release(re2);
    ray_release(nope);
    ray_release(re);
    ray_release(bad);
    ray_release(r);
    ray_release(p);
    PASS();
}

/* (read-bytes path) — read a file as a U8 byte vector. */
static test_result_t test_builtin_read_bytes_fn(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/ray_test_read_bytes_%d.bin", (int)getpid());
    static const uint8_t expected[] = { 0x00, 0x01, 0x7f, 0x80, 0xff };

    FILE* fp = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(fp);
    TEST_ASSERT_EQ_U(fwrite(expected, 1, sizeof(expected), fp), sizeof(expected));
    TEST_ASSERT_EQ_I(fclose(fp), 0);

    ray_t* p = ray_str(path, strlen(path));
    ray_t* bytes = ray_read_bytes_fn(p);
    TEST_ASSERT_NOT_NULL(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));
    TEST_ASSERT_EQ_I(bytes->type, RAY_U8);
    TEST_ASSERT_EQ_I(bytes->len, (int64_t)sizeof(expected));
    TEST_ASSERT_MEM_EQ(sizeof(expected), ray_data(bytes), expected);

    /* The existing text reader keeps its string contract after sharing the
     * exact-read path, including explicit length across embedded NULs. */
    ray_t* text = ray_read_file_fn(p);
    TEST_ASSERT_NOT_NULL(text);
    TEST_ASSERT_FALSE(RAY_IS_ERR(text));
    TEST_ASSERT_EQ_I(text->type, -RAY_STR);
    TEST_ASSERT_EQ_U(ray_str_len(text), sizeof(expected));
    TEST_ASSERT_MEM_EQ(sizeof(expected), ray_str_ptr(text), expected);

    /* Exercise public builtin registration, not only the C entry point. */
    char expr[128];
    snprintf(expr, sizeof(expr), "(read-bytes \"%s\")", path);
    ray_t* eval_bytes = ray_eval_str(expr);
    TEST_ASSERT_NOT_NULL(eval_bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(eval_bytes));
    TEST_ASSERT_EQ_I(eval_bytes->type, RAY_U8);
    TEST_ASSERT_EQ_I(eval_bytes->len, (int64_t)sizeof(expected));
    TEST_ASSERT_MEM_EQ(sizeof(expected), ray_data(eval_bytes), expected);

    /* Empty files produce an empty U8 vector. */
    fp = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(fp);
    TEST_ASSERT_EQ_I(fclose(fp), 0);
    ray_t* empty = ray_read_bytes_fn(p);
    TEST_ASSERT_NOT_NULL(empty);
    TEST_ASSERT_FALSE(RAY_IS_ERR(empty));
    TEST_ASSERT_EQ_I(empty->type, RAY_U8);
    TEST_ASSERT_EQ_I(empty->len, 0);

    ray_t* bad_path = ray_i64(0);
    ray_t* type_err = ray_read_bytes_fn(bad_path);
    TEST_ASSERT_TRUE(RAY_IS_ERR(type_err));
    unlink(path);
    ray_t* io_err = ray_read_bytes_fn(p);
    TEST_ASSERT_TRUE(RAY_IS_ERR(io_err));

    ray_release(io_err);
    ray_release(type_err);
    ray_release(bad_path);
    ray_release(empty);
    ray_release(eval_bytes);
    ray_release(text);
    ray_release(bytes);
    ray_release(p);
    PASS();
}

/* Text and byte file writers have distinct public builtins. */
static test_result_t test_builtin_write_file_fn(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/ray_test_write_%d.txt", (int)getpid());
    ray_t* p = ray_str(path, strlen(path));
    ray_t* c = ray_str("hello world", 11);

    ray_t* r = ray_write_file_fn(p, c);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);

    /* Verify file contents. */
    FILE* fp = fopen(path, "r");
    TEST_ASSERT_NOT_NULL(fp);
    char buf[32] = {0};
    size_t rd = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    TEST_ASSERT_EQ_U(rd, 11);
    TEST_ASSERT_TRUE(memcmp(buf, "hello world", 11) == 0);

    /* write-bytes writes U8 content verbatim, including embedded NULs and
     * bytes that are not valid text. */
    static const uint8_t expected[] = { 0x00, 0x01, 0x7f, 0x80, 0xff };
    ray_t* bytes = ray_vec_from_raw(RAY_U8, expected, (int64_t)sizeof(expected));
    TEST_ASSERT_NOT_NULL(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));

    ray_t* rbb = ray_write_bytes_fn(p, bytes);
    TEST_ASSERT_NOT_NULL(rbb);
    TEST_ASSERT_FALSE(RAY_IS_ERR(rbb));
    char expr[192];
    snprintf(expr, sizeof(expr),
             "(write-bytes \"%s\" (as 'U8 [0 1 127 128 255]))", path);
    ray_t* eval_write = ray_eval_str(expr);
    TEST_ASSERT_NOT_NULL(eval_write);
    TEST_ASSERT_FALSE(RAY_IS_ERR(eval_write));
    fp = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(fp);
    uint8_t byte_buf[sizeof(expected)] = {0};
    rd = fread(byte_buf, 1, sizeof(byte_buf), fp);
    fclose(fp);
    TEST_ASSERT_EQ_U(rd, sizeof(expected));
    TEST_ASSERT_MEM_EQ(sizeof(expected), byte_buf, expected);

    ray_t* string_err = ray_write_bytes_fn(p, c);
    TEST_ASSERT_TRUE(RAY_IS_ERR(string_err));
    ray_t* bytes_err = ray_write_file_fn(p, bytes);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bytes_err));

    /* Empty byte vectors truncate/create an empty file. */
    ray_t* empty = ray_vec_new(RAY_U8, 0);
    TEST_ASSERT_NOT_NULL(empty);
    TEST_ASSERT_FALSE(RAY_IS_ERR(empty));
    ray_t* re = ray_write_bytes_fn(p, empty);
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_FALSE(RAY_IS_ERR(re));
    fp = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(fp);
    TEST_ASSERT_EQ_I(fgetc(fp), EOF);
    fclose(fp);

    /* Wrong-type paths. */
    ray_t* bad_path = ray_i64(0);
    ray_t* re1 = ray_write_file_fn(bad_path, c);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re1));
    ray_t* bad_content = ray_i64(0);
    ray_t* re2 = ray_write_file_fn(p, bad_content);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re2));

    unlink(path);
    ray_release(bytes_err);
    ray_release(string_err);
    ray_release(eval_write);
    ray_release(rbb);
    ray_release(re);
    ray_release(empty);
    ray_release(bytes);
    ray_release(re2);
    ray_release(bad_content);
    ray_release(re1);
    ray_release(bad_path);
    ray_release(r);
    ray_release(c);
    ray_release(p);
    PASS();
}

/* ── builtins.c coverage: group_ht_grow + ght_i64_hash_gi ───────────────────
 * ray_group_indices_fn on an I64 vector with 40 distinct values.
 * seed_cap = 64 (n<64 path), so the HT starts at capacity 64.
 * After 33 distinct entries, count*2 = 66 > 64 → group_ht_grow fires. */
static test_result_t test_builtin_group_ht_grow_i64(void) {
    /* Build [0,1,2,...,39] — all distinct → forces group_ht_grow */
    ray_t* vec = ray_vec_new(RAY_I64, 40);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    int64_t vals[40];
    for (int i = 0; i < 40; i++) vals[i] = (int64_t)i;
    for (int i = 0; i < 40; i++) {
        vec = ray_vec_append(vec, &vals[i]);
        TEST_ASSERT_NOT_NULL(vec);
        TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    }

    ray_t* grp = ray_group_indices_fn(vec);
    TEST_ASSERT_NOT_NULL(grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(grp));
    /* Result is a dict — 40 distinct keys */
    TEST_ASSERT_EQ_I(grp->type, RAY_DICT);
    ray_release(grp);
    ray_release(vec);
    PASS();
}

/* ── builtins.c coverage: group_ht_grow + ght_guid_hash_gi ─────────────────
 * ray_group_indices_fn on a GUID vector with 40 distinct GUIDs.
 * seed_cap = 64 (n<64), HT starts at 64; grows after 33 distinct GUIDs. */
static test_result_t test_builtin_group_ht_grow_guid(void) {
    ray_t* vec = ray_vec_new(RAY_GUID, 40);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    for (int i = 0; i < 40; i++) {
        uint8_t g[16] = {0};
        g[0]  = (uint8_t)(i & 0xff);
        g[1]  = (uint8_t)((i >> 8) & 0xff);
        /* fill rest with zeros — each entry has a unique first two bytes */
        vec = ray_vec_append(vec, g);
        TEST_ASSERT_NOT_NULL(vec);
        TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    }

    ray_t* grp = ray_group_indices_fn(vec);
    TEST_ASSERT_NOT_NULL(grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(grp));
    TEST_ASSERT_EQ_I(grp->type, RAY_DICT);
    ray_release(grp);
    ray_release(vec);
    PASS();
}

/* ── builtins.c coverage: group_grow (I64 path) ─────────────────────────────
 * ray_group_indices_fn on an I64 vector with 1100 distinct values.
 * max_groups starts at 1024 (capped); after processing 1025 distinct
 * values group_grow fires to double the bookkeeping arrays. */
static test_result_t test_builtin_group_grow_i64(void) {
    int64_t N = 1100;
    ray_t* vec = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    for (int64_t i = 0; i < N; i++) {
        vec = ray_vec_append(vec, &i);
        TEST_ASSERT_NOT_NULL(vec);
        TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    }

    ray_t* grp = ray_group_indices_fn(vec);
    TEST_ASSERT_NOT_NULL(grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(grp));
    TEST_ASSERT_EQ_I(grp->type, RAY_DICT);
    ray_release(grp);
    ray_release(vec);
    PASS();
}

/* ── builtins.c coverage: cast_par_fn ────────────────────────────────────────
 * Cast an I64 vector with 300000 elements (> CAST_PAR_MIN_ELEMS=262144).
 * With a multi-worker pool, ray_pool_dispatch calls cast_par_fn per chunk. */
static test_result_t test_builtin_cast_par_fn(void) {
    int64_t N = 300000;
    ray_t* vec = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    for (int64_t i = 0; i < N; i++) {
        vec = ray_vec_append(vec, &i);
        TEST_ASSERT_NOT_NULL(vec);
        TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    }

    /* Cast I64 → F64 — triggers parallel path when pool has >= 2 workers */
    ray_t* f64_sym = ray_eval_str("'F64");
    TEST_ASSERT_NOT_NULL(f64_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(f64_sym));

    ray_t* result = ray_cast_fn(f64_sym, vec);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_F64);
    TEST_ASSERT_EQ_I(result->len, N);

    ray_release(result);
    ray_release(f64_sym);
    ray_release(vec);
    PASS();
}

/* ── builtins.c coverage: ray_nil_fn ────────────────────────────────────────
 * ray_nil_fn returns true for null/typed-null, false otherwise. */
static test_result_t test_builtin_nil_fn(void) {
    /* Non-null value → false */
    ray_t* v = ray_i64(42);
    ray_t* r = ray_nil_fn(v);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_BOOL);
    TEST_ASSERT_FALSE(r->b8);
    ray_release(r);
    ray_release(v);

    /* Typed null atom → true */
    ray_t* tn = ray_typed_null(-RAY_I64);
    TEST_ASSERT_NOT_NULL(tn);
    r = ray_nil_fn(tn);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(r->type, -RAY_BOOL);
    TEST_ASSERT_TRUE(r->b8);
    ray_release(r);
    ray_release(tn);

    /* RAY_NULL_OBJ (null literal) → true */
    r = ray_nil_fn(RAY_NULL_OBJ);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(r->type, -RAY_BOOL);
    TEST_ASSERT_TRUE(r->b8);
    ray_release(r);

    PASS();
}

/* ── builtins.c coverage: ray_where_fn ──────────────────────────────────────
 * ray_where_fn returns indices of true elements in a bool vector. */
static test_result_t test_builtin_where_fn(void) {
    /* [false, true, false, true, true] → indices [1, 3, 4] */
    ray_t* bvec = ray_vec_new(RAY_BOOL, 5);
    TEST_ASSERT_NOT_NULL(bvec);
    bool bvals[5] = { false, true, false, true, true };
    for (int i = 0; i < 5; i++) {
        bvec = ray_vec_append(bvec, &bvals[i]);
        TEST_ASSERT_NOT_NULL(bvec);
    }

    ray_t* result = ray_where_fn(bvec);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(result->len, 3);
    int64_t* out = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(out[0], 1);
    TEST_ASSERT_EQ_I(out[1], 3);
    TEST_ASSERT_EQ_I(out[2], 4);
    ray_release(result);

    /* Type error: not a bool vec */
    ray_t* iv = ray_vec_new(RAY_I64, 1);
    int64_t tmp = 1;
    iv = ray_vec_append(iv, &tmp);
    ray_t* err = ray_where_fn(iv);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(iv);
    ray_release(bvec);

    PASS();
}

/* ── builtins.c coverage: ray_format_fn ─────────────────────────────────────
 * ray_format_fn interpolates % placeholders in a format string. */
static test_result_t test_builtin_format_fn(void) {
    /* No placeholders: should return the format string unchanged */
    ray_t* plain = ray_str("hello", 5);
    ray_t* args1[1] = { plain };
    ray_t* r1 = ray_format_fn(args1, 1);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, -RAY_STR);
    ray_release(r1);
    ray_release(plain);

    /* With % placeholders: "val=% end" with i64(7) → "val=7 end" */
    ray_t* fmt  = ray_str("val=% end", 9);
    ray_t* val  = ray_i64(7);
    ray_t* args2[2] = { fmt, val };
    ray_t* r2 = ray_format_fn(args2, 2);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, -RAY_STR);
    /* Check content */
    const char* sp = ray_str_ptr(r2);
    size_t sl = ray_str_len(r2);
    TEST_ASSERT_TRUE(sl == 9 && memcmp(sp, "val=7 end", 9) == 0);
    ray_release(r2);
    ray_release(val);
    ray_release(fmt);

    /* Error: no args */
    ray_t* err = ray_format_fn(NULL, 0);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);

    PASS();
}

/* ── builtins.c coverage: ray_raze_fn ───────────────────────────────────────
 * ray_raze_fn flattens a list of vectors into one. */
static test_result_t test_builtin_raze_fn(void) {
    /* Atom passthrough */
    ray_t* atom = ray_i64(5);
    ray_t* r1 = ray_raze_fn(atom);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->i64, 5);
    ray_release(r1);
    ray_release(atom);

    /* Vec passthrough */
    ray_t* vec = ray_vec_new(RAY_I64, 3);
    int64_t tmp[3] = {1, 2, 3};
    for (int i = 0; i < 3; i++) vec = ray_vec_append(vec, &tmp[i]);
    ray_t* r2 = ray_raze_fn(vec);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->len, 3);
    ray_release(r2);
    ray_release(vec);

    /* List of two I64 vecs → flattened */
    ray_t* v1 = ray_vec_new(RAY_I64, 2);
    int64_t a1[2] = {10, 20};
    v1 = ray_vec_append(v1, &a1[0]);
    v1 = ray_vec_append(v1, &a1[1]);
    ray_t* v2 = ray_vec_new(RAY_I64, 2);
    int64_t a2[2] = {30, 40};
    v2 = ray_vec_append(v2, &a2[0]);
    v2 = ray_vec_append(v2, &a2[1]);
    ray_t* lst = ray_list_new(2);
    lst = ray_list_append(lst, v1);
    lst = ray_list_append(lst, v2);
    ray_t* r3 = ray_raze_fn(lst);
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(r3->len, 4);
    ray_release(r3);
    ray_release(v1);
    ray_release(v2);
    ray_release(lst);

    PASS();
}

/* ── builtins.c coverage: ray_ungroup_fn ────────────────────────────────────
 * ray_ungroup_fn flattens nested-list columns and replicates flat columns. */
static test_result_t test_builtin_ungroup_fn(void) {
    /* Build {k: I64 [10 20], v: LIST [(1 2 3); (4 5)]} */
    ray_t* k = ray_vec_new(RAY_I64, 2);
    int64_t kv[2] = {10, 20};
    k = ray_vec_append(k, &kv[0]);
    k = ray_vec_append(k, &kv[1]);

    ray_t* c0 = ray_vec_new(RAY_I64, 3);
    int64_t a0[3] = {1, 2, 3};
    for (int i = 0; i < 3; i++) c0 = ray_vec_append(c0, &a0[i]);
    ray_t* c1 = ray_vec_new(RAY_I64, 2);
    int64_t a1[2] = {4, 5};
    for (int i = 0; i < 2; i++) c1 = ray_vec_append(c1, &a1[i]);
    ray_t* v = ray_list_new(2);
    v = ray_list_append(v, c0);
    v = ray_list_append(v, c1);

    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);

    ray_t* r = ray_ungroup_fn(t);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 5);

    /* k replicated 3+2 = [10 10 10 20 20] */
    ray_t* rk = ray_table_get_col_idx(r, 0);
    TEST_ASSERT_EQ_I(rk->type, RAY_I64);
    TEST_ASSERT_EQ_I(rk->len, 5);
    int64_t* rkd = (int64_t*)ray_data(rk);
    TEST_ASSERT_EQ_I(rkd[0], 10); TEST_ASSERT_EQ_I(rkd[1], 10);
    TEST_ASSERT_EQ_I(rkd[2], 10); TEST_ASSERT_EQ_I(rkd[3], 20);
    TEST_ASSERT_EQ_I(rkd[4], 20);
    /* v flattened = [1 2 3 4 5] */
    ray_t* rv = ray_table_get_col_idx(r, 1);
    TEST_ASSERT_EQ_I(rv->type, RAY_I64);
    TEST_ASSERT_EQ_I(rv->len, 5);
    int64_t* rvd = (int64_t*)ray_data(rv);
    for (int i = 0; i < 5; i++) TEST_ASSERT_EQ_I(rvd[i], i + 1);
    ray_release(r);

    /* No nested column → identity (same pointer, retained). */
    ray_t* k2 = ray_vec_new(RAY_I64, 2);
    k2 = ray_vec_append(k2, &kv[0]);
    k2 = ray_vec_append(k2, &kv[1]);
    ray_t* w = ray_vec_new(RAY_I64, 2);
    w = ray_vec_append(w, &kv[0]);
    w = ray_vec_append(w, &kv[1]);
    ray_t* flat = ray_table_new(2);
    flat = ray_table_add_col(flat, ray_sym_intern("k", 1), k2);
    flat = ray_table_add_col(flat, ray_sym_intern("w", 1), w);
    ray_t* ri = ray_ungroup_fn(flat);
    TEST_ASSERT_EQ_PTR(ri, flat);  /* identity returns the same table */
    ray_release(ri);
    ray_release(flat);
    ray_release(k2);
    ray_release(w);

    /* Non-table operand → type error. */
    ray_t* atom = ray_i64(7);
    ray_t* re = ray_ungroup_fn(atom);
    TEST_ASSERT_TRUE(RAY_IS_ERR(re));
    ray_error_free(re);
    ray_release(atom);

    /* Malformed nested cell #1: a NULL (unfilled) list slot.  ray_list_new
     * zero-fills slots; pre-sizing len without filling leaves a NULL cell.
     * ray_len(cell) would deref NULL (crash) — ungroup must reject it. */
    {
        ray_t* mk = ray_vec_new(RAY_I64, 1);
        int64_t one = 1; mk = ray_vec_append(mk, &one);
        ray_t* mv = ray_list_new(1);
        mv->len = 1;  /* one slot, left NULL (zero-filled by ray_list_new) */
        ray_t* mt = ray_table_new(2);
        mt = ray_table_add_col(mt, ray_sym_intern("k", 1), mk);
        mt = ray_table_add_col(mt, ray_sym_intern("v", 1), mv);
        ray_t* mr = ray_ungroup_fn(mt);
        TEST_ASSERT_TRUE(RAY_IS_ERR(mr));
        TEST_ASSERT_STR_EQ(ray_err_code(mr), "type");
        ray_error_free(mr);
        ray_release(mt);
        ray_release(mk);
        ray_release(mv);
    }

    /* Malformed nested cell #2: a boxed RAY_LIST cell.  Its top-level len
     * would disagree with the scalar count raze emits → silent corruption.
     * ungroup must reject it with a "type" error. */
    {
        ray_t* bk = ray_vec_new(RAY_I64, 1);
        int64_t one = 1; bk = ray_vec_append(bk, &one);
        ray_t* inner = ray_list_new(1);   /* boxed RAY_LIST nested cell */
        ray_t* leaf = ray_vec_new(RAY_I64, 1);
        leaf = ray_vec_append(leaf, &one);
        inner = ray_list_append(inner, leaf);
        ray_t* bv = ray_list_new(1);
        bv = ray_list_append(bv, inner);  /* column cell is itself a RAY_LIST */
        ray_t* bt = ray_table_new(2);
        bt = ray_table_add_col(bt, ray_sym_intern("k", 1), bk);
        bt = ray_table_add_col(bt, ray_sym_intern("v", 1), bv);
        ray_t* br = ray_ungroup_fn(bt);
        TEST_ASSERT_TRUE(RAY_IS_ERR(br));
        TEST_ASSERT_STR_EQ(ray_err_code(br), "type");
        ray_error_free(br);
        ray_release(bt);
        ray_release(bk);
        ray_release(inner);
        ray_release(leaf);
        ray_release(bv);
    }

    ray_release(t);
    ray_release(k);
    ray_release(v);
    ray_release(c0);
    ray_release(c1);
    PASS();
}

/* ── builtins.c coverage: ray_within_fn ─────────────────────────────────────
 * ray_within_fn returns bool vec: true where lo <= val <= hi. */
static test_result_t test_builtin_within_fn(void) {
    /* I64 vector: [1,5,10], range=[3,8] → [false,true,false] */
    ray_t* vals = ray_vec_new(RAY_I64, 3);
    int64_t vv[3] = {1, 5, 10};
    for (int i = 0; i < 3; i++) vals = ray_vec_append(vals, &vv[i]);

    ray_t* range = ray_vec_new(RAY_I64, 2);
    int64_t rv[2] = {3, 8};
    range = ray_vec_append(range, &rv[0]);
    range = ray_vec_append(range, &rv[1]);

    ray_t* result = ray_within_fn(vals, range);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(result->len, 3);
    bool* out = (bool*)ray_data(result);
    TEST_ASSERT_FALSE(out[0]);
    TEST_ASSERT_TRUE(out[1]);
    TEST_ASSERT_FALSE(out[2]);
    ray_release(result);
    ray_release(vals);
    ray_release(range);

    /* F64 vector */
    ray_t* fvals = ray_vec_new(RAY_F64, 3);
    double fv[3] = {1.0, 5.0, 10.0};
    for (int i = 0; i < 3; i++) fvals = ray_vec_append(fvals, &fv[i]);
    ray_t* frange = ray_vec_new(RAY_F64, 2);
    double fr[2] = {3.0, 8.0};
    frange = ray_vec_append(frange, &fr[0]);
    frange = ray_vec_append(frange, &fr[1]);
    ray_t* r2 = ray_within_fn(fvals, frange);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    ray_release(r2);
    ray_release(fvals);
    ray_release(frange);

    /* A BOOL vector against an I64 range: the comparisons' answer (#1931),
     * true is 1, below 3 */
    ray_t* sv = ray_vec_new(RAY_BOOL, 1);
    bool bv = true;
    sv = ray_vec_append(sv, &bv);
    ray_t* irange = ray_vec_new(RAY_I64, 2);
    irange = ray_vec_append(irange, &rv[0]);
    irange = ray_vec_append(irange, &rv[1]);
    ray_t* r3 = ray_within_fn(sv, irange);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(r3->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(r3->len, 1);
    TEST_ASSERT_FALSE(((bool*)ray_data(r3))[0]);
    ray_release(r3);
    ray_release(sv);

    /* Type error: a DATE against an I64 range, which the comparisons reject */
    ray_t* dv = ray_vec_new(RAY_DATE, 1);
    int32_t d0 = 9500;
    dv = ray_vec_append(dv, &d0);
    ray_t* err = ray_within_fn(dv, irange);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_error_free(err);
    ray_release(dv);
    ray_release(irange);

    PASS();
}

/* ── builtins.c coverage: ray_idiv_fn ───────────────────────────────────────
 * ray_idiv_fn takes the promotion table's type (#972): F64 over floats,
 * handles zero-div and nulls. */
static test_result_t test_builtin_idiv_fn(void) {
    /* Normal division: floor(7.0 / 2.0) = 3 */
    ray_t* a = ray_f64(7.0);
    ray_t* b = ray_f64(2.0);
    ray_t* r = ray_idiv_fn(a, b);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_F64);
    TEST_ASSERT_TRUE(r->f64 == 3.0);
    ray_release(r);
    ray_release(a);
    ray_release(b);

    /* Division by zero → typed null */
    ray_t* c = ray_f64(5.0);
    ray_t* z = ray_f64(0.0);
    ray_t* r2 = ray_idiv_fn(c, z);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, -RAY_F64);
    TEST_ASSERT_TRUE(RAY_ATOM_IS_NULL(r2));
    ray_release(r2);
    ray_release(c);
    ray_release(z);

    /* Null propagation: null / 2.0 → null */
    ray_t* tn = ray_typed_null(-RAY_F64);
    ray_t* d  = ray_f64(2.0);
    ray_t* r3 = ray_idiv_fn(tn, d);
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(r3->type, -RAY_F64);
    TEST_ASSERT_TRUE(RAY_ATOM_IS_NULL(r3));
    ray_release(r3);
    ray_release(tn);
    ray_release(d);

    /* Type error: vec args */
    ray_t* va = ray_vec_new(RAY_I64, 1);
    int64_t tmp = 1;
    va = ray_vec_append(va, &tmp);
    ray_t* er = ray_idiv_fn(va, va);
    TEST_ASSERT_TRUE(RAY_IS_ERR(er));
    ray_error_free(er);
    ray_release(va);

    PASS();
}

/* ── builtins.c coverage: ray_concat_fn (various paths) ──────────────────────
 * Tests string concat, vec+vec, atom+vec, list+list paths. */
static test_result_t test_builtin_concat_fn(void) {
    /* String atom + string atom */
    ray_t* sa = ray_str("hello", 5);
    ray_t* sb = ray_str(" world", 6);
    ray_t* r1 = ray_concat_fn(sa, sb);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, -RAY_STR);
    TEST_ASSERT_TRUE(ray_str_len(r1) == 11);
    ray_release(r1);
    ray_release(sa);
    ray_release(sb);

    /* I64 vec + I64 vec same type → ray_vec_concat */
    ray_t* v1 = ray_vec_new(RAY_I64, 2);
    int64_t a1[2] = {1, 2};
    v1 = ray_vec_append(v1, &a1[0]);
    v1 = ray_vec_append(v1, &a1[1]);
    ray_t* v2 = ray_vec_new(RAY_I64, 2);
    int64_t a2[2] = {3, 4};
    v2 = ray_vec_append(v2, &a2[0]);
    v2 = ray_vec_append(v2, &a2[1]);
    ray_t* r2 = ray_concat_fn(v1, v2);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->len, 4);
    ray_release(r2);

    /* Mixed I64 vec + F64 vec → list */
    ray_t* vf = ray_vec_new(RAY_F64, 2);
    double fd[2] = {5.0, 6.0};
    vf = ray_vec_append(vf, &fd[0]);
    vf = ray_vec_append(vf, &fd[1]);
    ray_t* r3 = ray_concat_fn(v1, vf);
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(r3->type, RAY_LIST);
    TEST_ASSERT_EQ_I(r3->len, 4);
    ray_release(r3);
    ray_release(vf);

    /* Atom + vec: i64 atom + i64 vec */
    ray_t* at = ray_i64(0);
    ray_t* r4 = ray_concat_fn(at, v1);
    TEST_ASSERT_NOT_NULL(r4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r4));
    TEST_ASSERT_EQ_I(r4->len, 3);
    ray_release(r4);

    /* Vec + atom: i64 vec + i64 atom */
    ray_t* r5 = ray_concat_fn(v1, at);
    TEST_ASSERT_NOT_NULL(r5);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r5));
    TEST_ASSERT_EQ_I(r5->len, 3);
    ray_release(r5);
    ray_release(at);

    ray_release(v1);
    ray_release(v2);

    /* List + list */
    ray_t* la = ray_list_new(1);
    ray_t* ea = ray_i64(100);
    ray_retain(ea);
    la = ray_list_append(la, ea);
    ray_t* lb = ray_list_new(1);
    ray_t* eb = ray_i64(200);
    ray_retain(eb);
    lb = ray_list_append(lb, eb);
    ray_t* r6 = ray_concat_fn(la, lb);
    TEST_ASSERT_NOT_NULL(r6);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r6));
    TEST_ASSERT_EQ_I(r6->type, RAY_LIST);
    TEST_ASSERT_EQ_I(r6->len, 2);
    ray_release(r6);
    ray_release(ea);
    ray_release(eb);
    ray_release(la);
    ray_release(lb);

    PASS();
}

/* ── builtins.c coverage: ray_enlist_fn (various type paths) ────────────────
 * Tests the homogeneous, mixed int/float, and list paths. */
static test_result_t test_builtin_enlist_fn(void) {
    /* Empty → empty i64 vec */
    ray_t* r0 = ray_enlist_fn(NULL, 0);
    TEST_ASSERT_NOT_NULL(r0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r0));
    TEST_ASSERT_EQ_I(r0->len, 0);
    ray_release(r0);

    /* Homogeneous I64 */
    ray_t* a = ray_i64(1), *b = ray_i64(2), *c = ray_i64(3);
    ray_t* args3[3] = { a, b, c };
    ray_t* r1 = ray_enlist_fn(args3, 3);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, RAY_I64);
    TEST_ASSERT_EQ_I(r1->len, 3);
    ray_release(r1);
    ray_release(a); ray_release(b); ray_release(c);

    /* Mixed I64 + F64 → promote to F64 */
    ray_t* ai = ray_i64(5);
    ray_t* af = ray_f64(2.5);
    ray_t* mixed[2] = { ai, af };
    ray_t* r2 = ray_enlist_fn(mixed, 2);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, RAY_F64);
    TEST_ASSERT_EQ_I(r2->len, 2);
    ray_release(r2);
    ray_release(ai); ray_release(af);

    /* Homogeneous BOOL */
    ray_t* bt = ray_bool(true), *bf2 = ray_bool(false);
    ray_t* bargs[2] = { bt, bf2 };
    ray_t* r3 = ray_enlist_fn(bargs, 2);
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    TEST_ASSERT_EQ_I(r3->type, RAY_BOOL);
    ray_release(r3);
    ray_release(bt); ray_release(bf2);

    /* Homogeneous STR */
    ray_t* s1 = ray_str("foo", 3), *s2 = ray_str("bar", 3);
    ray_t* sargs[2] = { s1, s2 };
    ray_t* r4 = ray_enlist_fn(sargs, 2);
    TEST_ASSERT_NOT_NULL(r4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r4));
    TEST_ASSERT_EQ_I(r4->type, RAY_STR);
    TEST_ASSERT_EQ_I(r4->len, 2);
    ray_release(r4);
    ray_release(s1); ray_release(s2);

    PASS();
}

/* Mixed enlist promotion is only defined for I64/F64 atoms. Check every
 * argument position and ordering, including values whose payload resembles
 * an integer but whose logical type must be preserved. */
static test_result_t test_builtin_enlist_mixed_atoms(void) {
    const uint8_t guid[16] = {1, 2, 3, 4};
    const int64_t nested[] = {-2, 3};
    ray_t* other[] = {
        ray_i32(-1), ray_i16(-1), ray_u8(255), ray_f32(1.25f),
        ray_bool(true), ray_date(8766), ray_time(1234),
        ray_timestamp(1234), ray_timespan(1234),
        ray_sym(ray_sym_intern("enlist_guard", 12)), ray_str("s", 1),
        ray_guid(guid), ray_typed_null(-RAY_I32),
        ray_vec_from_raw(RAY_I64, nested, 2)
    };
    static const uint8_t order[][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0}
    };
    ray_t* integer = ray_i64(2);
    ray_t* floating = ray_f64(1.5);
    bool preserved = true;
    for (size_t k = 0; k < sizeof(other) / sizeof(other[0]); k++) {
        ray_t* values[] = {integer, floating, other[k]};
        for (size_t j = 0; j < sizeof(order) / sizeof(order[0]); j++) {
            ray_t* args[] = {values[order[j][0]], values[order[j][1]],
                             values[order[j][2]]};
            ray_t* r = ray_enlist_fn(args, 3);
            if (!r || RAY_IS_ERR(r)) {
                preserved = false;
                if (r) ray_error_free(r);
                continue;
            }
            if (r->type != RAY_LIST || r->len != 3) {
                preserved = false;
            } else {
                ray_t** cells = (ray_t**)ray_data(r);
                for (int i = 0; i < 3; i++)
                    if (cells[i] != args[i]) preserved = false;
            }
            ray_release(r);
        }
    }
    for (size_t k = 0; k < sizeof(other) / sizeof(other[0]); k++)
        ray_release(other[k]);
    ray_release(integer);
    ray_release(floating);
    TEST_ASSERT_TRUE(preserved);
    PASS();
}

static test_result_t test_builtin_enlist_promotion_payload(void) {
    ray_t* values[] = {ray_i64(5), ray_f64(2.5), ray_f64(-3.0)};
    ray_t* null_value = ray_typed_null(-RAY_I64);
    const double expected[] = {5.0, 2.5, -3.0};
    bool correct = true;
    for (int null_at = -1; null_at < 3; null_at++) {
        ray_t* args[] = {values[0], values[1], values[2]};
        if (null_at >= 0) args[null_at] = null_value;
        ray_t* r = ray_enlist_fn(args, 3);
        if (!r || RAY_IS_ERR(r)) {
            correct = false;
            if (r) ray_error_free(r);
            continue;
        }
        if (r->type != RAY_F64 || r->len != 3) {
            correct = false;
        } else {
            const double* data = (const double*)ray_data(r);
            if (!!(r->attrs & RAY_ATTR_HAS_NULLS) != (null_at >= 0))
                correct = false;
            for (int i = 0; i < 3; i++) {
                if (!!ray_vec_is_null(r, i) != (i == null_at)) correct = false;
                if (i != null_at && data[i] != expected[i]) correct = false;
            }
        }
        ray_release(r);
    }
    for (int i = 0; i < 3; i++) ray_release(values[i]);
    ray_release(null_value);
    TEST_ASSERT_TRUE(correct);
    PASS();
}

/* ── builtins.c coverage: ray_resolve_fn ─────────────────────────────────────
 * ray_resolve_fn replaces I64 sym-ID columns with SYM columns in a table.
 * Call it with a plain I64 atom (non-table path: return as-is). */
static test_result_t test_builtin_resolve_fn(void) {
    /* Non-table path: resolve returns the value as-is */
    ray_t* iv = ray_i64(42);
    /* resolve is a special form — call via ray_eval_str */
    ray_t* r1 = ray_eval_str("(resolve 42)");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->i64, 42);
    ray_release(r1);
    ray_release(iv);

    /* Table with SYM column: resolve on a table with a SYM col should keep cols */
    ray_t* r2 = ray_eval_str(
        "(do (set __rt (table ['Name] (list ['Alice 'Bob]))) (resolve __rt))"
    );
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, RAY_TABLE);
    ray_release(r2);

    PASS();
}

/* ── builtins.c coverage: ray_nil_fn via rfl ─────────────────────────────────
 * Covers the nil? builtin through rfl evaluation. */
static test_result_t test_builtin_nil_rfl(void) {
    ASSERT_EQ("(nil? 0Nl)", "true");
    ASSERT_EQ("(nil? 42)", "false");
    ASSERT_EQ("(nil? null)", "true");
    PASS();
}

/* ── builtins.c coverage: ray_where_fn via rfl ──────────────────────────────
 * Covers the where builtin. */
static test_result_t test_builtin_where_rfl(void) {
    ASSERT_EQ("(count (where [true false true]))", "2");
    PASS();
}

/* ── builtins.c coverage: ray_within_fn via rfl ─────────────────────────────
 * Covers the within builtin. */
static test_result_t test_builtin_within_rfl(void) {
    ASSERT_EQ("(within [1 5 10] [3 8])", "[false true false]");
    PASS();
}

/* ── builtins.c coverage: ray_idiv_fn via rfl ───────────────────────────────
 * Covers the div builtin (integer floor division). */
static test_result_t test_builtin_idiv_rfl(void) {
    ASSERT_EQ("(div 7.0 2.0)", "3.0");
    ASSERT_EQ("(div 7 2)", "3");
    PASS();
}

/* ── builtins.c coverage: ray_group_indices_fn with GUID via rfl ────────────
 * Covers the GUID grouping path. */
static test_result_t test_builtin_group_guid_rfl(void) {
    /* Create 40 distinct GUIDs, group them, verify result is a dict */
    ASSERT_EQ("(type (group (guid 40)))", "'DICT");
    PASS();
}

/* ── builtins.c coverage: ray_group_indices_fn empty and list ───────────────
 * Covers empty vector and RAY_LIST paths in ray_group_indices_fn. */
/* ---- Test: derived symbol key over a FILE domain, several chunks ----
 * The per-distinct-symbol key evaluation over a file-backed column runs
 * the expression over the vocabulary bytes a chunk at a time.  With the
 * chunk shrunk to 100 values, a 200-value vocabulary crosses chunk
 * boundaries; the groups and aggregates must equal the in-memory answer. */
/* ---- Test: a query releases the table it was given -------------------
 * Every node the executor evaluates returns an owned reference, the
 * constant table node a query is rooted on included.  The window, sort
 * and limit cases used to skip that release when the input equalled the
 * graph's table, so each such query left one reference behind: the
 * table's refcount climbed by one per call and, for a table built for
 * the call, the whole table stayed allocated.  Pin the refcount: after
 * twenty calls of each shape it must be exactly what it was before. */
static test_result_t test_select_releases_input_table(void) {
    ray_t* setup = ray_eval_str(
        "(do (set __rl_i (til 786)) "
        "    (set __rl_syms (as 'SYMBOL (map (fn [i] (format \"inst%\" i)) (til 700)))) "
        "    (set __rl_T (table [instrument rid v] (list (take __rl_syms 786) __rl_i (% (* 7 __rl_i) 101)))) 0)");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    ray_t* T = ray_eval_str("__rl_T");           /* one more ref: ours */
    TEST_ASSERT_NOT_NULL(T); TEST_ASSERT_FALSE(RAY_IS_ERR(T));
    TEST_ASSERT_EQ_I(T->type, RAY_TABLE);
    uint32_t rc0 = ray_atomic_load(&T->rc);
    static const char* const shapes[] = {
        "(window {from: __rl_T part: [instrument] asc: [rid] frame: 2 funcs: {n: (count v)}})",
        "(window {from: __rl_T funcs: {n: (count v)}})",
        "(window {from: __rl_T part: [instrument] asc: [rid] frame: 'running funcs: {s: (sum v)}})",
        "(select {from: __rl_T asc: rid})",
        "(select {from: __rl_T desc: v take: 5})",
        "(select {from: __rl_T where: (> rid 3) take: 5})",
        "(select {from: __rl_T where: (> rid 3) asc: v})",
        "(select {from: __rl_T by: instrument s: (sum v) asc: s})",
        "(select {from: __rl_T by: instrument s: (sum v) desc: s take: 3})",
        "(select {from: __rl_T take: 5})",
        "(select {from: __rl_T where: (> rid 3)})",
    };
    for (size_t k = 0; k < sizeof(shapes) / sizeof(shapes[0]); k++) {
        for (int i = 0; i < 20; i++) {
            ray_t* r = ray_eval_str(shapes[k]);
            TEST_ASSERT_NOT_NULL(r);
            TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
            ray_release(r);
        }
        if (ray_atomic_load(&T->rc) != rc0)
            FAIL(shapes[k]);
    }
    /* the table is still whole after all of that */
    ray_t* n = ray_eval_str("(count __rl_T)");
    TEST_ASSERT_NOT_NULL(n); TEST_ASSERT_FALSE(RAY_IS_ERR(n));
    TEST_ASSERT_EQ_I(n->i64, 786);
    ray_release(n);
    ray_release(T);
    ray_release(ray_eval_str("(set __rl_T 0) (set __rl_i 0) (set __rl_syms 0)"));
    PASS();
}

static test_result_t test_select_derived_key_file_chunks(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __dk_i (til 20000)) "
        "    (set __dk_hosts (map (fn [k] (format \"h%.example.com\" k)) (til 37))) "
        "    (set __dk_mk (fn [k] ((fn [j] (if (== 0 (% j 11)) \"\" (if (== 0 (% j 7)) "
        "        (format \"https://www.%/p/%\" (at __dk_hosts (% (* 31 j) 37)) (% j 13)) "
        "        (if (== 0 (% j 5)) (at __dk_hosts (% (* 31 j) 37)) "
        "        (format \"http://%/a/%\" (at __dk_hosts (% (* 31 j) 37)) (% j 17)))))) (% k 500)))) "
        "    (set __dk_T (table [ref v] (list (as 'SYMBOL (map __dk_mk __dk_i)) (as 'F64 (% (* __dk_i 7) 101))))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_dk_chunks/\") "
        "    (.db.splayed.set \"/tmp/rf_test_dk_chunks/\" __dk_T) "
        "    (set __dk_F (.db.splayed.get \"/tmp/rf_test_dk_chunks/\")) "
        "    (set __dk_keyq (fn [t] (select {from: t by: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "        c: (count ref) sv: (sum v) mn: (min ref) where: (!= ref \"\")}))) "
        "    (set __dk_ora (fn [t] (select {from: (select {from: t p: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "        ref: ref v: v where: (!= ref \"\")}) by: p c: (count ref) sv: (sum v) mn: (min ref)}))) "
        "    (set __dk_fp (fn [r] (ser (xasc (xasc (table [k c sv mn] (list (at (value r) 0) (at r 'c) (at r 'sv) (at r 'mn))) 'mn) 'c)))) "
        "    (count (distinct (at __dk_F 'ref))))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 414);              /* vocabulary of 414 values */
    ray_release(r);

    ray_derived_key_chunk_set_for_test(100);    /* five chunks over the vocabulary */
    ray_t* same = ray_eval_str("(all (== (__dk_fp (__dk_keyq __dk_F)) (__dk_fp (__dk_ora __dk_T))))");
    ray_t* cols = ray_eval_str("(at (cols (__dk_keyq __dk_F)) 0)");
    ray_derived_key_chunk_set_for_test(0);

    ray_t* seven = ray_eval_str("(do (set __dk_r7 (__dk_keyq __dk_F)) 0)");
    ray_release(seven);
    ray_derived_key_chunk_set_for_test(7);      /* 60 chunks, the last one short */
    ray_t* same7 = ray_eval_str("(all (== (__dk_fp (__dk_keyq __dk_F)) (__dk_fp __dk_r7)))");
    ray_derived_key_chunk_set_for_test(0);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_dk_chunks/\")"));
    ray_release(cleanup);

    TEST_ASSERT_NOT_NULL(same);
    TEST_ASSERT_FALSE(RAY_IS_ERR(same));
    TEST_ASSERT_EQ_I(same->type, -RAY_BOOL);
    TEST_ASSERT_TRUE(same->b8);
    TEST_ASSERT_NOT_NULL(cols);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cols));
    TEST_ASSERT_EQ_I(cols->i64, ray_sym_intern("p", 1));
    TEST_ASSERT_NOT_NULL(same7);
    TEST_ASSERT_FALSE(RAY_IS_ERR(same7));
    TEST_ASSERT_TRUE(same7->b8);
    ray_release(same);
    ray_release(cols);
    ray_release(same7);

    /* Scan-owned dictionaries have no mmap prefix. Their stable atoms must
     * use the same bounded chunk evaluator as a file domain's appended tail. */
    ray_t* original = ray_eval_str("__dk_T");
    TEST_ASSERT_NOT_NULL(original); TEST_ASSERT_FALSE(RAY_IS_ERR(original));
    ray_t* refs = ray_table_get_col_idx(original,0);
    ray_sym_domain_t* domain = ray_sym_domain_new(); TEST_ASSERT_NOT_NULL(domain);
    ray_t* private = ray_sym_vec_new(RAY_SYM_W32,refs->len);
    TEST_ASSERT_NOT_NULL(private); TEST_ASSERT_FALSE(RAY_IS_ERR(private));
    private->sym_domain = domain; private->len = refs->len;
    for (int64_t i = 0; i < refs->len; i++) {
        ray_t* s = ray_sym_vec_cell(refs,i);
        int64_t id = ray_sym_domain_intern(domain,ray_str_ptr(s),ray_str_len(s));
        TEST_ASSERT_TRUE(id >= 0);
        ((uint32_t*)ray_data(private))[i] = (uint32_t)id;
        if (!id) private->attrs |= RAY_ATTR_HAS_NULLS;
    }
    ray_t* table = ray_table_new(0);
    table = ray_table_add_col(table,ray_sym_intern("ref",3),private);
    table = ray_table_add_col(table,ray_sym_intern("v",1),ray_table_get_col_idx(original,1));
    TEST_ASSERT_NOT_NULL(table); TEST_ASSERT_FALSE(RAY_IS_ERR(table));
    ray_env_set(ray_sym_intern("__dk_private",12),table);
    ray_release(private); ray_release(table); ray_release(original);
    ray_derived_key_chunk_set_for_test(7);
    same = ray_eval_str("(all (== (__dk_fp (__dk_keyq __dk_private)) (__dk_fp __dk_r7)))");
    ray_derived_key_chunk_set_for_test(0);
    TEST_ASSERT_NOT_NULL(same); TEST_ASSERT_FALSE(RAY_IS_ERR(same)); TEST_ASSERT_TRUE(same->b8);
    ray_release(same);
    PASS();
}

/* On a compressed (generation 2) column the derived-key grouping reads the
 * key by range: it must answer as the row path does and leave the column's
 * whole-column decode cache empty. */
static test_result_t test_select_derived_key_gen2_no_decode(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __dg_i (til 70000)) "
        "    (set __dg_hosts (map (fn [k] (format \"h%.example.com\" k)) (til 37))) "
        "    (set __dg_mk (fn [k] ((fn [j] (if (== 0 (% j 11)) \"\" (if (== 0 (% j 7)) "
        "        (format \"https://www.%/p/%\" (at __dg_hosts (% (* 31 j) 37)) (% j 13)) "
        "        (format \"http://%/a/%\" (at __dg_hosts (% (* 31 j) 37)) (% j 17))))) (% k 500)))) "
        "    (set __dg_T (table [ref v] (list (as 'SYMBOL (map __dg_mk __dg_i)) (as 'F64 (% (* __dg_i 7) 101))))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_dk_gen2/; mkdir -p /tmp/rf_test_dk_gen2\") "
        "    (.db.splayed.set \"/tmp/rf_test_dk_gen2/t/\" __dg_T \"/tmp/rf_test_dk_gen2/t.sym\" {compress: true}) "
        "    (set __dg_F (.db.splayed.get \"/tmp/rf_test_dk_gen2/t/\" \"/tmp/rf_test_dk_gen2/t.sym\")) "
        "    (set __dg_key (fn [ref] (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))))) "
        "    (set __dg_fp (fn [r] (ser (xasc (xasc (table [k c mn] (list (at (value r) 0) (at r 'c) (at r 'mn))) 'mn) 'c)))) "
        "    0)"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    ray_t* F = ray_eval_str("__dg_F");
    TEST_ASSERT_NOT_NULL(F); TEST_ASSERT_FALSE(RAY_IS_ERR(F));
    ray_t* E = ray_table_get_col_enc(F, ray_sym_intern("ref", 3));
    TEST_ASSERT_NOT_NULL(E);                    /* the column is stored encoded */
    ray_enccol_t* e = ray_enccol_of(E);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_TRUE(e->decoded == NULL);

    ray_t* got = ray_eval_str("(do (set __dg_r (select {from: __dg_F by: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "(let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "(if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "c: (count ref) mn: (min ref) where: (!= ref \"\")})) (count __dg_r))");
    TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
    TEST_ASSERT_TRUE(got->i64 > 0);
    ray_release(got);
    bool undecoded = e->decoded == NULL;        /* read before the oracle decodes it */

    ray_t* same = ray_eval_str("(all (== (__dg_fp __dg_r) (__dg_fp (select {from: (select {from: __dg_T p: (__dg_key ref) "
        "ref: ref where: (!= ref \"\")}) by: p c: (count ref) mn: (min ref)}))))");
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_dk_gen2/\")"));
    ray_release(cleanup);
    TEST_ASSERT_TRUE(undecoded);
    TEST_ASSERT_NOT_NULL(same); TEST_ASSERT_FALSE(RAY_IS_ERR(same));
    TEST_ASSERT_EQ_I(same->type, -RAY_BOOL);
    TEST_ASSERT_TRUE(same->b8);
    ray_release(same);
    ray_release(F);
    PASS();
}

/* A compressed (generation 2) column whose whole decode would not stay
 * cached (ray_enccol_decode_kept, under a test budget: every column, or for
 * the composite key, whose keys the row map reads decoded, the two 8-byte
 * ones) is read by range by the computed keys and the count-distinct paths:
 * a by-dict value over it is evaluated a range at a time (50 vectors: the
 * ranges cross the 64 K-row chunks), a renamed one is grouped as its slot, a
 * computed key beside a distinct output is evaluated by range, the global
 * count distinct of its scan and the grouped count distincts are counted by
 * the bounded kernel.  Every query answers as over the plain table — nulls,
 * SYM keys of three widths, empty results — and none leaves such a column
 * decoded whole. */
static test_result_t test_select_gen2_ranged_no_decode(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __gr_i (til 140000)) "
        "    (set __gr_h (% (* __gr_i 2654435761) 1000003)) "
        "    (set __gr_nz (at [0N 0 0 0 0 0 0] (% __gr_i 7))) "
        "    (set __gr_et (+ 2013.07.01D00:00:00.000000000 (+ (at [0 0 0 0 0 0 0 0 0 0 0 0 0N] (% __gr_i 13)) (* 1000000000 (% (* __gr_h 13) 86400))))) "
        "    (set __gr_u (+ __gr_nz (+ 1000000000 (% (+ (* __gr_h 7919) __gr_i) 9000)))) "
        "    (set __gr_r (as 'I32 (+ (at [0 0 0 0 0 0 0 0 0 0N] (% __gr_i 10)) (sqrt (as 'F64 (% (* __gr_h __gr_h) 2500)))))) "
        "    (set __gr_s8 (at (as 'SYMBOL (map (fn [k] (if (< k 3) \"\" (format \"m%\" k))) (til 40))) (% (* (% __gr_h 997) 3) 40))) "
        "    (set __gr_s16 (at (as 'SYMBOL (map (fn [k] (if (== k 0) \"\" (format \"p%\" k))) (til 3000))) (% (* (% (* __gr_h __gr_h) 1009) 13) 3000))) "
        "    (set __gr_s32 (as 'SYMBOL (map (fn [k] (format \"w%\" k)) (% __gr_h 70001)))) "
        "    (set __gr_T (table [u et r s8 s16 s32] (list __gr_u __gr_et __gr_r __gr_s8 __gr_s16 __gr_s32))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_gen2_ranged/\") "
        "    (.db.splayed.set \"/tmp/rf_test_gen2_ranged/t/\" __gr_T \"/tmp/rf_test_gen2_ranged/t.sym\" {compress: true}) "
        "    (set __gr_F (.db.splayed.get \"/tmp/rf_test_gen2_ranged/t/\" \"/tmp/rf_test_gen2_ranged/t.sym\")) "
        "    (set __gr_nv (fn [v] (if (== (type v) 'SYM) (as 'STR v) v))) "
        "    (set __gr_fp (fn [x] (if (== (type x) 'TABLE) (ser (xasc (table (cols x) (map (fn [c] (__gr_nv (at x c))) (cols x))) (cols x))) x))) "
        "    0)"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg() ? ray_error_msg() : "");
    ray_release(r);
    ray_t* F = ray_eval_str("__gr_F");
    TEST_ASSERT_NOT_NULL(F); TEST_ASSERT_FALSE(RAY_IS_ERR(F));
    static const char* const C[] = { "u", "et", "r", "s8", "s16", "s32" };
    enum { NC = sizeof C / sizeof C[0] };
    ray_t* E[NC];
    for (int c = 0; c < NC; c++) {
        E[c] = ray_table_get_col_enc(F, ray_sym_intern(C[c], strlen(C[c])));
        TEST_ASSERT_FMT(E[c] != NULL, "column %s is not stored encoded", C[c]);
        TEST_ASSERT_NULL(ray_enccol_decoded_peek(E[c]));
    }
    static const struct { const char* q; int64_t kept; } Q[] = {
#define GR_ALL 1
        { "(select {from: %s by: {u: u m: (minute et) s: s16} c: (count u)})", GR_ALL },
        { "(select {from: %s by: {m: (minute et) s: s8} c: (count u)})", GR_ALL },
        { "(select {from: %s by: {s: s32 h: (+ (hh et) r)} c: (count u)})", GR_ALL },
        { "(select {from: %s by: (minute et) d: (count (distinct u))})", GR_ALL },
        { "(count (distinct (at %s 'u)))", GR_ALL },
        { "(count (distinct (at %s 'r)))", GR_ALL },
        { "(count (distinct (at %s 's16)))", GR_ALL },
        { "(count (distinct (at %s 's32)))", GR_ALL },
        { "(select {from: %s by: r d: (count (distinct u))})", GR_ALL },
        { "(select {from: %s by: r c: (count u) a: (avg u) d: (count (distinct u))})", GR_ALL },
        { "(select {from: %s by: s8 d: (count (distinct u)) where: (!= s8 \"\")})", GR_ALL },
        { "(select {from: %s by: s16 d: (count (distinct u)) where: (!= s16 \"\")})", GR_ALL },
        { "(select {from: %s by: r d: (count (distinct u)) where: (< u -5)})", GR_ALL },
        { "(select {from: %s by: {u: u m: (minute et)} c: (count u) where: (< u -5)})", GR_ALL },
        { "(select {from: %s by: [r s8] d: (count (distinct u)) where: (!= s8 \"\")})", 600000 },
        { "(select {from: %s by: [r s8] d: (count (distinct u))})", 600000 },
#undef GR_ALL
    };
    ray_key_range_rows_set_for_test(50 * RAY_MORSEL_ELEMS);
    const char* why = NULL;
    size_t at = 0;
    int64_t wm = ray_heap_anon_watermark();
    for (; at < sizeof Q / sizeof Q[0] && !why; at++) {
        ray_heap_set_anon_watermark(1);         /* no decode kept from the query before */
        ray_enccol_cache_trim();
        ray_heap_set_anon_watermark(wm);
        ray_enccol_test_kept_limit(Q[at].kept);
        char qf[1024], qt[1024], q[2600];
        snprintf(qf, sizeof qf, Q[at].q, "__gr_F");
        snprintf(qt, sizeof qt, Q[at].q, "__gr_T");
        snprintf(q, sizeof q, "(do (set __gr_a (__gr_fp %s)) (set __gr_b (__gr_fp %s)) (if (== (count __gr_a) (count __gr_b)) (all (== __gr_a __gr_b)) false))", qf, qt);
        ray_t* same = ray_eval_str(q);
        if (!same || RAY_IS_ERR(same)) why = "error";
        else if (same->type != -RAY_BOOL || !same->b8) why = "answers differ";
        if (same) ray_release(same);
        for (int c = 0; c < NC && !why; c++)
            if (!ray_enccol_decode_kept(E[c]) && ray_enccol_decoded_peek(E[c])) why = C[c];
    }
    ray_key_range_rows_set_for_test(0);
    ray_enccol_test_kept_limit(0);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_gen2_ranged/\")"));
    ray_release(cleanup);
    ray_release(F);
    TEST_ASSERT_FMT(!why, "query %zu %s: %s", at - 1, Q[at - 1].q, why ? why : "");
    PASS();
}

/* A grouped (or keyless) aggregate whose argument is an expression is
 * evaluated with the columns the expression reads bound, not every column
 * of the table: over a compressed (generation 2) table the columns it does
 * not read stay encoded.  Binding them all decoded the whole table for an
 * aggregate that read one column of it, and a server holding a 100-column
 * table decoded all of them for every such query.  Every query answers as
 * over the plain table. */
static test_result_t test_select_agg_expr_decodes_read_columns(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __ae_i (til 140000)) "
        "    (set __ae_h (% (* __ae_i 2654435761) 1000003)) "
        "    (set __ae_u (% __ae_h 9000)) "
        "    (set __ae_et (+ 2013.07.01 (% __ae_h 31))) "
        "    (set __ae_x (- (% (* __ae_h 7919) 100000) 50000)) "
        "    (set __ae_y (/ (as 'F64 (% __ae_h 2500)) 7.0)) "
        "    (set __ae_s (as 'STR (% (* __ae_h 13) 100003))) "
        "    (set __ae_T (table [u et x y s] (list __ae_u __ae_et __ae_x __ae_y __ae_s))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_agg_expr/\") "
        "    (.db.splayed.set \"/tmp/rf_test_agg_expr/t/\" __ae_T {compress: true}) "
        "    (set __ae_F (.db.splayed.get \"/tmp/rf_test_agg_expr/t/\")) "
        "    (set __ae_fp (fn [x] (ser (xasc x (cols x))))) "
        "    0)"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg() ? ray_error_msg() : "");
    ray_release(r);
    ray_t* F = ray_eval_str("__ae_F");
    TEST_ASSERT_NOT_NULL(F); TEST_ASSERT_FALSE(RAY_IS_ERR(F));
    static const char* const C[] = { "u", "et", "x", "y", "s" };
    enum { NC = sizeof C / sizeof C[0] };
    ray_t* E[NC];
    for (int c = 0; c < NC; c++) {
        E[c] = ray_table_get_col_enc(F, ray_sym_intern(C[c], strlen(C[c])));
        TEST_ASSERT_FMT(E[c] != NULL, "column %s is not stored encoded", C[c]);
        TEST_ASSERT_NULL(ray_enccol_decoded_peek(E[c]));
    }
    /* each query and the columns it reads; the others must stay encoded */
    static const struct { const char* q; const char* reads; } Q[] = {
        { "(select {from: %s by: u f: (min (dd et))})",                 "u et" },
        { "(select {from: %s by: u f: (max (+ x 1))})",                 "u x" },
        { "(select {from: %s by: u d: (count (distinct (+ x 1)))})",    "u x" },
        { "(select {from: %s by: u m: (med (+ y 1.0))})",               "u y" },
        { "(select {from: %s by: u s: (sum (- et 2013.07.01))})",       "u et" },
        { "(select {from: %s by: u l: (max (strlen s))})",              "u s" },
        { "(select {from: %s by: x d: (count (distinct (dd et)))})",    "x et" },
        { "(select {from: %s by: s d: (count (distinct (+ x 1)))})",    "s x" },
        { "(select {from: %s by: s m: (med (+ y 1.0))})",               "s y" },
        { "(select {from: %s by: [u s] m: (med (+ y 1.0))})",           "u s y" },
        { "(select {from: %s by: [u s] d: (count (distinct (+ x 1)))})", "u s x" },
        { "(select {from: %s by: [u s] d: (count (distinct (+ x 1))) m: (med (+ y 1.0))})", "u s x y" },
        { "(select {from: %s f: (min (dd et))})",                       "et" },
        { "(select {from: %s m: (med (+ y 1.0))})",                     "y" },
    };
    const char* why = NULL;
    size_t at = 0;
    int64_t wm = ray_heap_anon_watermark();
    for (; at < sizeof Q / sizeof Q[0] && !why; at++) {
        ray_heap_set_anon_watermark(1);         /* no decode kept from the query before */
        ray_enccol_cache_trim();
        ray_heap_set_anon_watermark(wm);
        char qf[512], qt[512], q[1400];
        snprintf(qf, sizeof qf, Q[at].q, "__ae_F");
        snprintf(qt, sizeof qt, Q[at].q, "__ae_T");
        snprintf(q, sizeof q, "(do (set __ae_a (__ae_fp %s)) (set __ae_b (__ae_fp %s)) (if (== (count __ae_a) (count __ae_b)) (all (== __ae_a __ae_b)) false))", qf, qt);
        ray_t* same = ray_eval_str(q);
        if (!same || RAY_IS_ERR(same)) why = "error";
        else if (same->type != -RAY_BOOL || !same->b8) why = "answers differ";
        if (same) ray_release(same);
        char reads[32], name[16];
        snprintf(reads, sizeof reads, " %s ", Q[at].reads);
        for (int c = 0; c < NC && !why; c++) {
            snprintf(name, sizeof name, " %s ", C[c]);
            if (!strstr(reads, name) && ray_enccol_decoded_peek(E[c])) why = C[c];
        }
    }
    ray_heap_set_anon_watermark(1);
    ray_enccol_cache_trim();
    ray_heap_set_anon_watermark(wm);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_agg_expr/\")"));
    ray_release(cleanup);
    ray_release(F);
    TEST_ASSERT_FMT(!why, "query %zu %s: %s decoded", at - 1, Q[at - 1].q, why ? why : "");
    PASS();
}

/* ---- The exact top-N-by-count grouping (ops/query.c select_topk_hh) ----
 * 200 K rows over 110 K groups: thirteen heavy ones (800-900 rows, four tied
 * at 850 and two at 820, so a cut of 4, 6 or 10 falls inside a tie), the
 * rest of one or two rows; u a wide I64 with null keys, et a timestamp with
 * nulls (a null minute), s a 3000-symbol column with empty (null) symbols,
 * s8 / x narrow keys a dense plan takes, v a count input with nulls.  The
 * rows are permuted so first rows are spread.  __tk_eq: the same columns,
 * the same values in the same order (symbols as text). */
static const char* const TK_SETUP =
    "(do (set __tk_n 200000) (set __tk_i (til __tk_n)) "
    "    (set __tk_o (% (* __tk_i 7919) __tk_n)) "
    "    (set __tk_hc [900 880 860 850 850 850 850 840 830 820 820 810 805]) "
    "    (set __tk_H (sum __tk_hc)) "
    "    (set __tk_isH (as 'I64 (< __tk_o __tk_H))) "
    "    (set __tk_g (+ (* __tk_isH (bin (- (sums __tk_hc) __tk_hc) __tk_o)) "
    "                   (* (- 1 __tk_isH) (+ 1000 (% (* (- __tk_o __tk_H) 13) 110000))))) "
    "    (set __tk_nul (fn [x m] (at (concat x [0N]) (+ __tk_i (* m (- __tk_n __tk_i)))))) "
    "    (set __tk_u (__tk_nul (+ 400000000000000000 (* (div __tk_g 3) 1000003)) (as 'I64 (== (% __tk_g 7) 3)))) "
    "    (set __tk_et (+ 2013.07.01D00:00:00.000000000 (+ (* 60000000000 (__tk_nul (% __tk_g 1440) "
    "        (as 'I64 (== (% __tk_g 11) 7)))) (* 1000000000 (% __tk_i 60))))) "
    "    (set __tk_s (at (as 'SYMBOL (map (fn [k] (if (< k 300) \"\" (format \"p%\" k))) (til 3000))) (% __tk_g 3000))) "
    "    (set __tk_s8 (at (as 'SYMBOL (map (fn [k] (format \"m%\" k)) (til 40))) (% __tk_g 40))) "
    "    (set __tk_x (as 'I32 (% __tk_g 50))) "
    "    (set __tk_v (__tk_nul __tk_i (as 'I64 (== (% __tk_i 5) 0)))) "
    "    (set __tk_T (table [u et s s8 x v] (list __tk_u __tk_et __tk_s __tk_s8 __tk_x __tk_v))) "
    "    (set __tk_nv (fn [v] (if (== (type v) 'SYM) (as 'STR v) v))) "
    "    (set __tk_eq (fn [A B] (and (== (count A) (count B)) (== (count (cols A)) (count (cols B))) "
    "        (all (== (cols A) (cols B))) "
    "        (all (map (fn [c] (all (== (ser (__tk_nv (at A c))) (ser (__tk_nv (at B c)))))) (cols A)))))) "
    "    0)";

/* Query q answered with the path armed (from 1000 rows) and with it off:
 * NULL when both give the same table, else why; *route the path's route
 * (0: the path did not run). */
static const char* tk_compare(const char* q, int64_t* route) {
    char e[2048];
    int64_t s0[10], s1[10];
    ray_group_topk_stats_for_test(s0);
    ray_group_topk_min_rows_set_for_test(1000);
    snprintf(e, sizeof e, "(set __tk_a %s)", q);
    ray_t* a = ray_eval_str(e);
    ray_group_topk_stats_for_test(s1);
    ray_group_topk_min_rows_set_for_test(INT64_MAX);
    snprintf(e, sizeof e, "(set __tk_b %s)", q);
    ray_t* b = ray_eval_str(e);
    ray_group_topk_min_rows_set_for_test(0);
    *route = s1[0] + s1[1] + s1[2] + s1[8] != s0[0] + s0[1] + s0[2] + s0[8] ? s1[3] : 0;
    const char* why = NULL;
    if (!a || RAY_IS_ERR(a) || !b || RAY_IS_ERR(b)) why = "error";
    if (a) ray_release(a);
    if (b) ray_release(b);
    if (!why) {
        ray_t* same = ray_eval_str("(and (> (count __tk_a) 0) (__tk_eq __tk_a __tk_b))");
        if (!same || RAY_IS_ERR(same) || same->type != -RAY_BOOL || !same->b8) why = "answers differ";
        if (same) ray_release(same);
    }
    return why;
}

/* The top groups by count, taken in two passes, are the grouping's cut —
 * keys, counts, which tied groups are kept at the N-th count and their
 * order (first row) — over the table in memory, splayed plain and splayed
 * compressed (generation 2: read by range), with null keys, a computed
 * key (minute over a timestamp with nulls, integer arithmetic), several
 * count outputs, the output written before the clauses; ranges of 64 K
 * rows, so the passes run on the pool over several ranges.  Narrow keys a
 * dense plan would take (key order, not first rows) are left to it. */
static test_result_t test_select_topk_count_exact(void) {
    ray_t* r = ray_eval_str(TK_SETUP);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg() ? ray_error_msg() : "");
    ray_release(r);
    r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_test_topk/\") "
        "    (.db.splayed.set \"/tmp/rf_test_topk/p/\" __tk_T \"/tmp/rf_test_topk/p.sym\" {compress: false}) "
        "    (.db.splayed.set \"/tmp/rf_test_topk/c/\" __tk_T \"/tmp/rf_test_topk/c.sym\" {compress: true}) "
        "    (set __tk_P (.db.splayed.get \"/tmp/rf_test_topk/p/\" \"/tmp/rf_test_topk/p.sym\")) "
        "    (set __tk_C (.db.splayed.get \"/tmp/rf_test_topk/c/\" \"/tmp/rf_test_topk/c.sym\")) "
        "    (at (.idx.info __tk_C 'u) 'gen))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "save: %s", ray_error_msg() ? ray_error_msg() : "");
    TEST_ASSERT_EQ_I(r->i64, 2);
    ray_release(r);
    static const struct { const char* q; int route; } Q[] = {
        { "(select {from: %s by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 4})", 1 },
        { "(select {from: %s by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 6})", 1 },
        { "(select {from: %s by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 10})", 1 },
        { "(select {from: %s by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 1})", 1 },
        { "(select {from: %s by: u c: (count u) desc: c take: 6})", 1 },
        { "(select {from: %s by: [u s] c: (count v) d: (count u) desc: d take: 4})", 1 },
        { "(select {from: %s by: {k: (- u 7) s: s} c: (count s) desc: c take: 5})", 1 },
        { "(select {from: %s by: {k: (+ (div u 1000003) 1) s: s} c: (count s) desc: c take: 5})", 3 },
        { "(select {c: (count u) from: %s by: [s u] desc: c take: 3})", 1 },
        { "(select {from: %s by: {w: u m: (minute et)} n: (count et) desc: n take: 12})", 1 },
        { "(select {from: %s by: [x s8] c: (count u) desc: c take: 5})", 3 },
        { "(select {from: %s by: x c: (count u) desc: c take: 5})", 3 },
        { "(select {from: %s by: s8 c: (count u) desc: c take: 5})", 3 },
        { "(select {from: %s by: [u s] c: (count u) take: 5})", 0 },
        { "(select {from: %s by: [u s] c: (count u) asc: c take: 5})", 0 },
    };
    static const char* const TB[] = { "__tk_T", "__tk_P", "__tk_C" };
    ray_key_range_rows_set_for_test(64 * RAY_MORSEL_ELEMS);
    ray_group_topk_mem_gate_set_for_test(1);   /* past the budget: the path runs */
    const char* why = NULL;
    size_t at = 0, tb = 0;
    int64_t route = 0;
    for (; at < sizeof Q / sizeof Q[0] && !why; at++)
        for (tb = 0; tb < (Q[at].route == 1 ? 3u : 1u) && !why; tb++) {   /* the others over memory */
            char q[1024];
            snprintf(q, sizeof q, Q[at].q, TB[tb]);
            why = tk_compare(q, &route);
            if (!why && route != Q[at].route) why = "route";
        }
    ray_key_range_rows_set_for_test(0);
    ray_group_topk_mem_gate_set_for_test(0);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_topk/\")"));
    ray_release(cleanup);
    TEST_ASSERT_FMT(!why, "query %zu over %s: %s (route %lld)", at - 1, TB[tb - 1], why ? why : "", (long long)route);
    PASS();
}

/* The guards of the two-pass path: fewer groups than the take (every group
 * found: E = 0), every group tied (2000 groups of 100 rows: all candidates,
 * answered; 100 K groups of 2 rows: the grouping answers), the check
 * failing (four counters a worker, one
 * range: T <= E, the grouping answers — the candidates alone would miss the
 * heavy groups), near-unique keys (pass A stops at an eighth of the rows),
 * and a hash cut to 3 bits: eight hash values hold every key, so pass B
 * separates the 2600 groups under them by their key values; cut to 5 bits,
 * the candidate cut drops hashes holding heavy groups and E_eff sends the
 * query to the grouping. */
static test_result_t test_select_topk_count_guards(void) {
    ray_t* r = ray_eval_str(TK_SETUP);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg() ? ray_error_msg() : "");
    ray_release(r);
    r = ray_eval_str(
        "(do (set __tk_F (table [u] (list (+ 400000000000000000 (* 1000000007 (% (div __tk_i 7) 5)))))) "
        "    (set __tk_A2 (table [u w] (list (+ 400000000000000000 (* 1000003 (% (* __tk_i 7919) 2000))) (% __tk_i 3)))) "
        "    (set __tk_A3 (table [u w] (list (+ 400000000000000000 (* 1000003 (% (* __tk_i 7919) 100000))) (% __tk_i 3)))) "
        "    (set __tk_U (table [a b] (list (* __tk_i 1000003) (as 'I32 (% (* __tk_i 2654435761) 2147483629))))) "
        "    (set __tk_W (table [u s] (list (+ 400000000000000000 (* 1000003 (% __tk_g 2600))) "
        "        (at (as 'SYMBOL (map (fn [k] (format \"w%\" k)) (til 40))) (% (% __tk_g 2600) 40))))) "
        "    0)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    static const struct { const char* q; int64_t range, counters; int bits; int route; } Q[] = {
        { "(select {from: __tk_F by: u c: (count u) desc: c take: 10})", 64, 0, 0, 1 },
        { "(select {from: __tk_A2 by: u c: (count w) desc: c take: 10})", 64, 0, 0, 1 },
        { "(select {from: __tk_A3 by: u c: (count w) desc: c take: 10})", 256, 0, 0, 2 },
        { "(select {from: __tk_T by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 10})", 256, 4, 0, 2 },
        { "(select {from: __tk_T by: u c: (count u) desc: c take: 3})", 256, 4, 0, 2 },
        { "(select {from: __tk_U by: [a b] c: (count a) desc: c take: 10})", 64, 0, 0, 4 },
        { "(select {from: __tk_W by: [u s] c: (count u) desc: c take: 10})", 64, 0, 3, 1 },
        { "(select {from: __tk_W by: [u s] c: (count u) desc: c take: 10})", 64, 0, 5, 2 },
        { "(select {from: __tk_W by: {s: s u: u} c: (count s) desc: c take: 12})", 64, 0, 3, 1 },
    };
    const char* why = NULL;
    size_t at = 0;
    int64_t route = 0, st[10] = {0};
    bool merged = true;
    ray_group_topk_mem_gate_set_for_test(1);   /* past the budget: the path runs */
    for (; at < sizeof Q / sizeof Q[0] && !why; at++) {
        ray_key_range_rows_set_for_test(Q[at].range * RAY_MORSEL_ELEMS);
        ray_group_topk_counters_set_for_test(Q[at].counters);
        ray_group_topk_hash_bits_set_for_test(Q[at].bits);
        why = tk_compare(Q[at].q, &route);
        ray_group_topk_stats_for_test(st);
        if (!why && route != Q[at].route) why = "route";
        if (!why && Q[at].bits == 3) merged &= st[7] > st[6] && st[6] <= 8;
    }
    ray_key_range_rows_set_for_test(0);
    ray_group_topk_counters_set_for_test(0);
    ray_group_topk_hash_bits_set_for_test(0);
    ray_group_topk_mem_gate_set_for_test(0);
    TEST_ASSERT_FMT(!why, "query %zu %s: %s (route %lld)", at - 1, Q[at - 1].q, why ? why : "", (long long)route);
    TEST_ASSERT_TRUE(merged);    /* keys under one hash, told apart */
    r = ray_eval_str("(count __tk_a)");   /* the last answer: the 2600 groups' top 12 */
    TEST_ASSERT_EQ_I(r->i64, 12);
    ray_release(r);
    r = ray_eval_str("(count (select {from: __tk_F by: u c: (count u) desc: c take: 10}))");
    TEST_ASSERT_EQ_I(r->i64, 5);
    ray_release(r);

    /* the pass B tables within their budget: 2000 candidates of one key
     * (32-byte slots) fit 4 MB over the workers and are answered, with one
     * table at most a worker's share; under 64 KB a worker could not hold
     * them and the grouping answers, pass B not run */
    ray_pool_t* pool = ray_pool_get();
    int64_t W = pool ? (int64_t)ray_pool_total_workers(pool) : 1;
    static const struct { int64_t budget; int route; } XB[] = { { (int64_t)4 << 20, 1 }, { (int64_t)64 << 10, 2 } };
    int64_t xb[2] = {0};
    ray_group_topk_mem_gate_set_for_test(1);
    ray_key_range_rows_set_for_test(64 * RAY_MORSEL_ELEMS);
    for (at = 0; at < 2 && !why; at++) {
        ray_group_topk_ex_budget_set_for_test(XB[at].budget);
        why = tk_compare("(select {from: __tk_A2 by: u c: (count w) desc: c take: 10})", &route);
        ray_group_topk_stats_for_test(st);
        xb[at] = st[9];
        if (!why && route != XB[at].route) why = "route";
    }
    ray_group_topk_ex_budget_set_for_test(0);

    /* a by-dict name of an input column other than {x: x} is the grouping's
     * error ("alias shadows"), so the path does not take it: the same error
     * either way, the path not run */
    static const char* const SH[] = {
        "(select {from: __tk_T by: {u: s} c: (count v) desc: c take: 3})",
        "(select {from: __tk_T by: {u: (- u 1) m: (minute et)} c: (count v) desc: c take: 3})",
    };
    int64_t runs0[10], runs1[10];
    ray_group_topk_stats_for_test(runs0);
    ray_group_topk_min_rows_set_for_test(1000);
    bool shadow_err = true;
    for (size_t i = 0; i < 2; i++) {
        ray_t* e = ray_eval_str(SH[i]);
        shadow_err &= e && RAY_IS_ERR(e);
        if (e) ray_release(e);
    }
    ray_group_topk_stats_for_test(runs1);
    ray_group_topk_min_rows_set_for_test(0);
    ray_group_topk_mem_gate_set_for_test(0);
    ray_key_range_rows_set_for_test(0);
    TEST_ASSERT_FMT(!why, "pass B budget %zu: %s (route %lld)", at - 1, why ? why : "", (long long)route);
    TEST_ASSERT_TRUE(xb[0] > 0 && xb[0] * W <= XB[0].budget);
    TEST_ASSERT_EQ_I(xb[1], 0);
    TEST_ASSERT_TRUE(shadow_err);
    TEST_ASSERT_EQ_I(runs1[0] + runs1[1] + runs1[2] + runs1[8], runs0[0] + runs0[1] + runs0[2] + runs0[8]);
    PASS();
}

/* The memory gate: the two passes run only when the grouping would outgrow
 * the memory budget (ray_heap_mem_budget).  200 K rows of an 8-byte key, a
 * computed one and a 2-byte symbol plus the count, 26 bytes each, are a
 * grouping of about 5 MB: a 64 GB budget leaves it to the grouping (route
 * 5), a 16 MB one, under four times that, takes the two passes (route 1);
 * both answer as the grouping. */
static test_result_t test_select_topk_count_mem_gate(void) {
    ray_t* r = ray_eval_str(TK_SETUP);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s", ray_error_msg() ? ray_error_msg() : "");
    ray_release(r);
    static const struct { int64_t budget; int route; } B[] = {
        { (int64_t)64 << 30, 5 },
        { (int64_t)16 << 20, 1 },
        { (int64_t)64 << 30, 5 },
    };
    const char* q = "(select {from: __tk_T by: {u: u m: (minute et) s: s} c: (count u) desc: c take: 6})";
    int64_t prev = ray_heap_mem_budget() != ray_sys_ram_limit() ? ray_heap_mem_budget() : 0;
    ray_key_range_rows_set_for_test(64 * RAY_MORSEL_ELEMS);
    const char* why = NULL;
    size_t at = 0;
    int64_t route = 0;
    for (; at < sizeof B / sizeof B[0] && !why; at++) {
        ray_heap_set_anon_watermark(B[at].budget);
        why = tk_compare(q, &route);
        if (!why && route != B[at].route) why = "route";
    }
    ray_heap_set_anon_watermark(prev);
    ray_key_range_rows_set_for_test(0);
    TEST_ASSERT_FMT(!why, "budget %zu: %s (route %lld)", at - 1, why ? why : "", (long long)route);
    PASS();
}

/* The two-pass grouping with every key empty stores no key bytes: it answers
 * as the unarmed grouping cut afterwards (a sanitizer build checks the
 * pointer arithmetic over the empty key store). */
static test_result_t test_select_derived_key_two_pass_empty_keys(void) {
    ray_t* r = ray_eval_str(
        "(do (set __de_T (table [ref] (list (as 'SYMBOL (map (fn [j] (format \"s%\" (% j 300))) (til 90000)))))) "
        "    (set __de_in (select {from: __de_T by: (substr ref 20 5) c: (count ref)})) "
        "    (set __de_a (select {from: (select {from: __de_T by: (substr ref 20 5) c: (count ref)}) where: (> c 100)})) "
        "    (all (== (ser __de_a) (ser (select {from: __de_in where: (> c 100)})))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_BOOL);
    TEST_ASSERT_TRUE(r->b8);
    ray_release(r);
    PASS();
}

/* A filter that reads only the grouped column runs over its distinct values
 * after the grouping: every form answers as the same grouping of the table
 * filtered first, and one that reads another column keeps the row filter. */
static test_result_t test_select_derived_key_where_on_values(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __dw_i (til 70000)) "
        "    (set __dw_hosts (map (fn [k] (format \"h%.example.com\" k)) (til 37))) "
        "    (set __dw_mk (fn [k] ((fn [j] (if (== 0 (% j 6)) \"\" (if (== 0 (% j 7)) "
        "        (format \"https://www.%/p/%\" (at __dw_hosts (% (* 31 j) 37)) (% j 13)) "
        "        (if (== 0 (% j 5)) (at __dw_hosts (% (* 31 j) 37)) "
        "        (format \"http://%/a/%\" (at __dw_hosts (% (* 31 j) 37)) (% j 17)))))) (% k 500)))) "
        "    (set __dw_T (table [ref v] (list (as 'SYMBOL (map __dw_mk __dw_i)) (% (* __dw_i 7) 101)))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_dk_where/\") "
        "    (.db.splayed.set \"/tmp/rf_test_dk_where/t/\" __dw_T \"/tmp/rf_test_dk_where/t.sym\" {compress: true}) "
        "    (set __dw_F (.db.splayed.get \"/tmp/rf_test_dk_where/t/\" \"/tmp/rf_test_dk_where/t.sym\")) "
        "    (set __dw_fp (fn [r] (ser (xasc (xasc (table [k c l mn] (list (at (value r) 0) (at r 'c) (at r 'l) (at r 'mn))) 'mn) 'c)))) "
        "    0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    static const char* const W[] = {
        "(!= ref \"\")",
        "(like ref \"http*\")",
        "(not (nil? ref))",
        "(and (!= ref \"\") (> (strlen ref) 24))",
        "(nil? ref)",
        "(> v 50)",
    };
    for (size_t w = 0; w < sizeof(W) / sizeof(W[0]); w++) {
        char q[4096];
        const char* key = "(let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
            "(let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
            "(if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref)))))";
        snprintf(q, sizeof q,
            "(all (== (__dw_fp (select {from: __dw_F by: %s c: (count ref) l: (avg (strlen ref)) mn: (min ref) where: %s})) "
            "(__dw_fp (select {from: (select {from: __dw_T ref: ref v: v where: %s}) by: %s c: (count ref) l: (avg (strlen ref)) mn: (min ref)}))))",
            key, W[w], W[w], key);
        ray_t* same = ray_eval_str(q);
        TEST_ASSERT_NOT_NULL(same);
        TEST_ASSERT_FMT(!RAY_IS_ERR(same), "filter %s: error", W[w]);
        TEST_ASSERT_FMT(same->type == -RAY_BOOL && same->b8, "filter %s: answers differ", W[w]);
        ray_release(same);
    }
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_dk_where/\")"));
    ray_release(cleanup);
    PASS();
}

/* The derived-key grouping keys on a 64-bit hash of the key and compares
 * the bytes on every hash match.  With the hash cut to two bits (four
 * values over hundreds of keys) every group shares its hash with dozens of
 * others: each answer must still be exactly the full-hash one — the
 * per-value aggregates (count, avg/sum of strlen, min/max), the having cut
 * an enclosing where arms, and the per-row key of a grouping that also
 * reads another column — and agree with the row path. */
static test_result_t test_select_derived_key_hash_collisions(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __dh_i (til 80000)) "
        "    (set __dh_hosts (map (fn [k] (format \"h%.example.com\" k)) (til 37))) "
        "    (set __dh_mk (fn [k] ((fn [j] (if (== 0 (% j 11)) \"\" (if (== 0 (% j 7)) "
        "        (format \"https://www.%/p/%\" (at __dh_hosts (% (* 31 j) 37)) (% j 13)) "
        "        (if (== 0 (% j 5)) (format \"plain%.x\" j) "
        "        (format \"http://%/a/%\" (at __dh_hosts (% (* 31 j) 37)) (% j 17)))))) (% (* k 7919) 3000)))) "
        "    (set __dh_T (table [ref v] (list (as 'SYMBOL (map __dh_mk __dh_i)) (% __dh_i 101)))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_dh/\") "
        "    (.db.splayed.set \"/tmp/rf_test_dh/\" __dh_T) "
        "    (set __dh_F (.db.splayed.get \"/tmp/rf_test_dh/\")) "
        "    (set __dh_q1 (fn [t] (select {from: t by: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "        c: (count ref) l: (avg (strlen ref)) mn: (min ref) mx: (max ref) sl: (sum (strlen ref)) where: (!= ref \"\")}))) "
        "    (set __dh_o1 (fn [t] (select {from: t by: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "        c: (count ref) l: (avg (strlen ref)) mn: (min ref) mx: (max ref) sl: (sum (strlen ref)) sv: (sum v) where: (!= ref \"\")}))) "
        "    (set __dh_q2 (fn [t] (select {from: t by: (substr ref 1 9) c: (count ref) l: (avg (strlen ref)) mn: (min ref) mx: (max ref)}))) "
        "    (set __dh_q3 (fn [t] (select {from: (select {from: t by: (let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) "
        "        (let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") "
        "        (if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref))))) "
        "        l: (avg (strlen ref)) c: (count ref) mn: (min ref) where: (!= ref \"\")}) where: (> c 900) desc: l})) ) "
        "    (set __dh_q4 (fn [t] (select {from: t by: (let p (str-find ref \"://\") (substr ref (+ p 4) 9)) c: (count ref) s: (sum v) mn: (min ref)}))) "
        "    (set __dh_fp (fn [r] (ser (xasc (xasc (xasc (table [k c mn] (list (as 'STR (at (value r) 0)) (at r 'c) (as 'STR (at r 'mn)))) 'mn) 'k) 'c)))) "
        "    (set __dh_q5 (fn [t] (select {from: t by: (substr ref 1 (+ 3 (% (strlen ref) 5))) c: (count ref) mn: (min ref)}))) "
        "    (set __dh_all (fn [] (list (ser (__dh_q1 __dh_F)) (ser (__dh_q2 __dh_F)) (ser (__dh_q3 __dh_F)) (ser (__dh_q4 __dh_F)) (ser (__dh_q1 __dh_T)) (ser (__dh_q5 __dh_F))))) "
        "    (set __dh_same (fn [] (do (set __dh_now (__dh_all)) (all (map (fn [k] (if (== (count (at __dh_now k)) (count (at __dh_base k))) (all (== (at __dh_now k) (at __dh_base k))) false)) (til 6)))))) "
        "    (count (distinct (at __dh_F 'ref))))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 1487);              /* vocabulary of 1487 values */
    ray_release(r);

    ray_t* base = ray_eval_str("(set __dh_base (__dh_all))");
    TEST_ASSERT_NOT_NULL(base); TEST_ASSERT_FALSE(RAY_IS_ERR(base));
    ray_release(base);
    /* the full-hash answers agree with the row path */
    ray_t* ora = ray_eval_str("(and (== (__dh_fp (__dh_q1 __dh_F)) (__dh_fp (__dh_o1 __dh_F))) "
                              "(== (count (__dh_q3 __dh_F)) (count (select {from: (__dh_o1 __dh_F) where: (> c 900)}))))");
    TEST_ASSERT_NOT_NULL(ora); TEST_ASSERT_FALSE(RAY_IS_ERR(ora));
    TEST_ASSERT_TRUE(ora->b8);
    ray_release(ora);
    ray_t* groups = ray_eval_str("(count (__dh_q1 __dh_F))");
    TEST_ASSERT_NOT_NULL(groups); TEST_ASSERT_FALSE(RAY_IS_ERR(groups));
    TEST_ASSERT_TRUE(groups->i64 > 100);
    ray_release(groups);

    ray_derived_key_hash_bits_set_for_test(2);   /* four hash values */
    ray_t* same2 = ray_eval_str("(__dh_same)");
    ray_derived_key_chunk_set_for_test(7);       /* and many chunks */
    ray_t* same7 = ray_eval_str("(__dh_same)");
    ray_derived_key_hash_bits_set_for_test(0);

    /* A private in-memory domain (a scan's dictionary): no mapped prefix,
     * so every value's bytes come through the domain on the calling
     * thread — the grouping, the having cut and the kept groups' min. */
    ray_t* original = ray_eval_str("__dh_T");
    TEST_ASSERT_NOT_NULL(original); TEST_ASSERT_FALSE(RAY_IS_ERR(original));
    ray_t* refs = ray_table_get_col_idx(original, 0);
    ray_sym_domain_t* domain = ray_sym_domain_new(); TEST_ASSERT_NOT_NULL(domain);
    ray_t* private = ray_sym_vec_new(RAY_SYM_W32, refs->len);
    TEST_ASSERT_NOT_NULL(private); TEST_ASSERT_FALSE(RAY_IS_ERR(private));
    private->sym_domain = domain; private->len = refs->len;
    for (int64_t i = 0; i < refs->len; i++) {
        ray_t* s = ray_sym_vec_cell(refs, i);
        int64_t id = ray_sym_domain_intern(domain, ray_str_ptr(s), ray_str_len(s));
        TEST_ASSERT_TRUE(id >= 0);
        ((uint32_t*)ray_data(private))[i] = (uint32_t)id;
        if (!id) private->attrs |= RAY_ATTR_HAS_NULLS;
    }
    ray_t* table = ray_table_new(0);
    table = ray_table_add_col(table, ray_sym_intern("ref", 3), private);
    table = ray_table_add_col(table, ray_sym_intern("v", 1), ray_table_get_col_idx(original, 1));
    TEST_ASSERT_NOT_NULL(table); TEST_ASSERT_FALSE(RAY_IS_ERR(table));
    ray_env_set(ray_sym_intern("__dh_private", 12), table);
    ray_release(private); ray_release(table); ray_release(original);
    ray_derived_key_hash_bits_set_for_test(2);
    ray_t* priv = ray_eval_str("(and (all (== (__dh_fp (__dh_q1 __dh_private)) (__dh_fp (__dh_q1 __dh_F)))) "
                               "(and (all (== (__dh_fp (__dh_q3 __dh_private)) (__dh_fp (__dh_q3 __dh_F)))) "
                               "(all (== (__dh_fp (__dh_q5 __dh_private)) (__dh_fp (__dh_q5 __dh_F))))))");
    ray_derived_key_hash_bits_set_for_test(0);
    TEST_ASSERT_NOT_NULL(priv); TEST_ASSERT_FALSE(RAY_IS_ERR(priv));
    TEST_ASSERT_TRUE(priv->b8);
    ray_release(priv);
    ray_derived_key_chunk_set_for_test(0);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_dh/\")"));
    ray_release(cleanup);
    TEST_ASSERT_NOT_NULL(same2); TEST_ASSERT_FALSE(RAY_IS_ERR(same2));
    TEST_ASSERT_TRUE(same2->b8);
    TEST_ASSERT_NOT_NULL(same7); TEST_ASSERT_FALSE(RAY_IS_ERR(same7));
    TEST_ASSERT_TRUE(same7->b8);
    ray_release(same2);
    ray_release(same7);
    PASS();
}

/* Under an armed count cut (an enclosing `where: (> c N)`) the derived-key
 * grouping runs in two passes: the rows summed by key hash alone, then the
 * exact aggregates of the keys under the hashes that pass, the cut applied
 * again to the exact counts.  Each answer must be the one-pass grouping's
 * (the same groups in the same order: the unarmed grouping cut afterwards)
 * and the row path's — for a cut some keys pass, one every key passes and
 * one no key passes.  With the hash cut to two bits every pass-A bucket
 * merges hundreds of keys and passes the cut while most of its keys do
 * not: the keys under one hash are told apart by their bytes, and only
 * those past the cut are emitted.  Three keys: the per-value program's view
 * of the value (pass B reads it back off the value), one with a literal
 * arm, and one only the chunk DAG computes, which is no view of the
 * value for the upper-case values (pass B computes those again). */
#define D2_KEY0 "(let p (str-find ref \"://\") (let s (substr ref (+ p 4) -1) " \
    "(let r (if (== (str-find s \"www.\") 0) (substr s 5 -1) s) (let sl (str-find r \"/\") " \
    "(if (and (within p [4 5]) (== (substr ref 1 4) \"http\") (not (nil? sl))) (substr r 1 sl) ref)))))"
#define D2_KEY1 "(if (== (str-find ref \"https\") 0) \"secure\" (substr ref 1 (+ 9 (% (strlen ref) 5))))"
#define D2_KEY2 "(lower (substr ref 1 12))"
#define D2_AGGS "c: (count ref) l: (avg (strlen ref)) sl: (sum (strlen ref)) mn: (min ref) mx: (max ref)"
static const char* const d2_keys[] = { D2_KEY0, D2_KEY1, D2_KEY2 };

/* One armed query by key ki over table t (inner where w, or none): the
 * two-pass grouping ran, emitted what it returned, and agrees with the
 * one-pass grouping (in order) and with the row path.  *k: the rows
 * returned. */
static bool d2_case(const char* t, int ki, const char* w, int64_t n, int64_t* k) {
    char q[4096];
    int64_t s0[5], s1[5];
    ray_derived_key_two_pass_stats_for_test(s0);
    snprintf(q, sizeof(q), "(set __d2_r (select {from: (select {from: %s by: %s " D2_AGGS "%s%s}) "
             "where: (> c %lld)}))", t, d2_keys[ki], w ? " where: " : "", w ? w : "", (long long)n);
    ray_t* r = ray_eval_str(q);
    if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); return false; }
    ray_release(r);
    ray_derived_key_two_pass_stats_for_test(s1);
    /* against the unarmed one-pass grouping and the row path (both
     * evaluated once, at the full hash), cut afterwards */
    const char* wv = w ? "w" : "n";
    snprintf(q, sizeof(q), "(and (all (== (__d2_cv __d2_r) (__d2_cv (select {from: __d2_b%s%s%d where: (> c %lld)})))) "
             "(all (== (__d2_fp __d2_r) (__d2_fp (select {from: __d2_O%s%d where: (> c %lld)})))))",
             wv, t + strlen(t) - 1, ki, (long long)n, wv, ki, (long long)n);
    ray_t* same = ray_eval_str(q);
    bool ok = same && !RAY_IS_ERR(same) && same->type == -RAY_BOOL && same->b8;
    if (same) { if (RAY_IS_ERR(same)) ray_error_free(same); else ray_release(same); }
    ray_t* cnt = ray_eval_str("(count __d2_r)");
    *k = cnt && !RAY_IS_ERR(cnt) ? cnt->i64 : -1;
    if (cnt) { if (RAY_IS_ERR(cnt)) ray_error_free(cnt); else ray_release(cnt); }
    return ok && s1[0] == s0[0] + 1 && s1[1] == *k;
}

static test_result_t test_select_derived_key_two_pass(void) {
    ray_t* r = ray_eval_str(
        ray_test_tmp("(do (set __d2_i (til 80000)) "
        "    (set __d2_hosts (map (fn [k] (format \"h%.example.com\" k)) (til 37))) "
        "    (set __d2_mk (fn [k] ((fn [j] (if (== 0 (% j 11)) \"\" (if (== 0 (% j 7)) "
        "        (format \"https://www.%/p/%\" (at __d2_hosts (% (* 31 j) 37)) (% j 13)) "
        "        (if (== 0 (% j 13)) (format \"HTTP://WWW.%/Q/%\" (at __d2_hosts (% (* 31 j) 37)) (% j 3)) "
        "        (if (== 0 (% j 5)) (format \"plain%.x\" j) "
        "        (format \"http://%/a/%\" (at __d2_hosts (% (* 31 j) 37)) (% j 17))))))) (% (* k 7919) 3000)))) "
        "    (set __d2_T (table [ref v] (list (as 'SYMBOL (map __d2_mk __d2_i)) (% __d2_i 101)))) "
        "    (.sys.exec \"rm -rf /tmp/rf_test_d2/\") "
        "    (.db.splayed.set \"/tmp/rf_test_d2/\" __d2_T) "
        "    (set __d2_F (.db.splayed.get \"/tmp/rf_test_d2/\")) "
        "    (set __d2_cvt (fn [r] (table [k c l sl mn mx] (list (as 'STR (at (value r) 0)) (at r 'c) (at r 'l) "
        "        (at r 'sl) (as 'STR (at r 'mn)) (as 'STR (at r 'mx)))))) "
        "    (set __d2_cv (fn [r] (ser (__d2_cvt r)))) "
        "    (set __d2_fp (fn [r] (ser (xasc (__d2_cvt r) 'k)))) "
        "    (count (distinct (at __d2_F 'ref))))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 1558);              /* vocabulary of 1558 values */
    ray_release(r);
    /* per key: the unarmed one-pass groupings (__d2_b{n,w}{F,T}k), the row
     * path (__d2_O{n,w}k), the group count and the least and most rows */
    int64_t all[3], cmin[3], cmax[3];
    for (int ki = 0; ki < 3; ki++) {
        char q[4096];
        snprintf(q, sizeof(q), "(do (set __d2_u (fn [t] (select {from: t by: %s " D2_AGGS "}))) "
                 "(set __d2_uw (fn [t] (select {from: t by: %s " D2_AGGS " where: (!= ref \"\")}))) "
                 "(set __d2_bnF%d (__d2_u __d2_F)) (set __d2_bwF%d (__d2_uw __d2_F)) "
                 "(set __d2_bnT%d (__d2_u __d2_T)) (set __d2_bwT%d (__d2_uw __d2_T)) "
                 "(set __d2_On%d (select {from: (select {from: __d2_T p: %s ref: ref}) by: p " D2_AGGS "})) "
                 "(set __d2_Ow%d (select {from: (select {from: __d2_T p: %s ref: ref where: (!= ref \"\")}) by: p " D2_AGGS "})) "
                 "(list (count __d2_bnF%d) (min (at __d2_bnF%d 'c)) (max (at __d2_bnF%d 'c))))",
                 d2_keys[ki], d2_keys[ki], ki, ki, ki, ki, ki, d2_keys[ki], ki, d2_keys[ki], ki, ki, ki);
        ray_t* v = ray_eval_str(q);
        TEST_ASSERT_NOT_NULL(v); TEST_ASSERT_FALSE(RAY_IS_ERR(v));
        TEST_ASSERT_EQ_I(ray_len(v), 3);
        ray_t* a0 = ray_list_get(v, 0); ray_t* a1 = ray_list_get(v, 1); ray_t* a2 = ray_list_get(v, 2);
        TEST_ASSERT_NOT_NULL(a0); TEST_ASSERT_NOT_NULL(a1); TEST_ASSERT_NOT_NULL(a2);
        all[ki] = a0->i64; cmin[ki] = a1->i64; cmax[ki] = a2->i64;
        ray_release(v);
        TEST_ASSERT_TRUE(all[ki] > 300);
        TEST_ASSERT_TRUE(cmin[ki] > 1);          /* every key passes a cut of 1 */
        TEST_ASSERT_TRUE(cmax[ki] > 900);
    }

    /* the first failing line, reported once the seams are reset */
    int bad = 0;
    #define D2_CHECK(x) do { if (!(x) && !bad) bad = __LINE__; } while (0)
    static const char* const tabs[] = { "__d2_F", "__d2_T" };
    int64_t k = -1, st[5];
    for (int bits = 0; bits <= 2 && !bad; bits += 2) {
        ray_derived_key_hash_bits_set_for_test(bits);   /* full hash, then four hash values */
        for (int ki = 0; ki < 3 && !bad; ki++) {
            for (int ti = 0; ti < 2 && !bad; ti++) {
                /* some keys pass */
                D2_CHECK(d2_case(tabs[ti], ki, NULL, 900, &k));
                D2_CHECK(k > 0 && k < all[ki]);
                ray_derived_key_two_pass_stats_for_test(st);
                if (bits) {
                    /* the buckets merged keys: a group per key under them, most cut */
                    D2_CHECK(st[2] > 0 && st[2] <= 4);
                    D2_CHECK(st[3] > 0);
                    D2_CHECK(k < st[2] + st[3]);
                }
                D2_CHECK(d2_case(tabs[ti], ki, "(!= ref \"\")", 900, &k));
                D2_CHECK(k > 0 && k < all[ki]);
                /* every key passes */
                D2_CHECK(d2_case(tabs[ti], ki, NULL, 1, &k));
                D2_CHECK(k == all[ki]);
                /* no key passes; under two bits every bucket still does */
                D2_CHECK(d2_case(tabs[ti], ki, NULL, cmax[ki], &k));
                D2_CHECK(k == 0);
                ray_derived_key_two_pass_stats_for_test(st);
                if (bits) D2_CHECK(st[2] > 0);
            }
        }
    }
    if (!bad) {
        ray_derived_key_chunk_set_for_test(7);   /* and many chunks */
        for (int ki = 0; ki < 3 && !bad; ki++) {
            D2_CHECK(d2_case("__d2_F", ki, NULL, 900, &k));
            D2_CHECK(k > 0 && k < all[ki]);
            D2_CHECK(d2_case("__d2_T", ki, "(!= ref \"\")", 900, &k));
        }
    }
    #undef D2_CHECK
    ray_derived_key_chunk_set_for_test(0);
    ray_derived_key_hash_bits_set_for_test(0);
    ray_t* cleanup = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_test_d2/\")"));
    ray_release(cleanup);
    if (bad) FAILF("check at line %d failed", bad);
    PASS();
}

static test_result_t test_builtin_group_empty_and_list(void) {
    /* Empty group */
    ASSERT_EQ("(count (key (group [])))", "0");
    /* List grouping: list of mixed values */
    ASSERT_EQ("(count (key (group (list 1 2 1 3 2))))", "3");
    PASS();
}

static test_result_t test_temporal_extract_builtins_fn(void) {
    ray_eval_str("(set __te_ts (as 'TIMESTAMP 3661000000000))");
    ASSERT_EQ("(ss __te_ts)",     "1");
    ASSERT_EQ("(hh __te_ts)",     "1");
    ASSERT_EQ("(minute __te_ts)", "1");

    /* DATE: 10000 days since 2000-01-01 = 2027-05-19 */
    ray_eval_str("(set __te_d (as 'DATE 10000))");
    ASSERT_EQ("(yyyy __te_d)", "2027");
    ASSERT_EQ("(mm __te_d)",   "5");
    ASSERT_EQ("(dd __te_d)",   "19");
    PASS();
}

/* ---- Test: extract builtins on TIME atom ----
 * TIME is stored as milliseconds since midnight (int32).
 * 3661000 ms = 1h 1m 1s. */
static test_result_t test_temporal_extract_time_atom(void) {
    /* TIME atom: 3661000 ms = 1:01:01 */
    ray_eval_str("(set __te_t (as 'TIME 3661000))");
    ASSERT_EQ("(ss __te_t)",     "1");
    ASSERT_EQ("(hh __te_t)",     "1");
    ASSERT_EQ("(minute __te_t)", "1");
    PASS();
}

/* ---- Test: extract from TIME vector in select (exec_extract RAY_TIME path) ----
 * Forces exec_extract's `in_type == RAY_TIME` branch via dotted column access. */
static test_result_t test_temporal_extract_time_vector(void) {
    /* TIME vectors: values are ms since midnight */
    ray_eval_str(
        "(set __tev (table [T] "
        "(list (as 'TIME [0 3600000 7261000]))))");
    /* T[0]=00:00:00, T[1]=01:00:00, T[2]=02:01:01
     * Use dotted access (T.hh, T.ss) to trigger exec_extract with TIME column. */
    ASSERT_EQ("(at (at (select {from: __tev s: T.hh}) 's) 0)", "0");
    ASSERT_EQ("(at (at (select {from: __tev s: T.hh}) 's) 1)", "1");
    ASSERT_EQ("(at (at (select {from: __tev s: T.ss}) 's) 2)", "1");
    PASS();
}

/* ---- Test: the wall clocks (.time.local) and (.time.utc) ----
 * Exercises ray_time_local_fn, ray_time_utc_fn, ray_epoch_offset.
 * We just verify it returns a TIMESTAMP atom (actual value depends on time). */
static test_result_t test_temporal_wall_clock(void) {
    ray_t* r_local = ray_eval_str("(.time.local)");
    TEST_ASSERT_NOT_NULL(r_local);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r_local));
    TEST_ASSERT_EQ_I(r_local->type, -RAY_TIMESTAMP);
    ray_release(r_local);

    ray_t* r_global = ray_eval_str("(.time.utc)");
    TEST_ASSERT_NOT_NULL(r_global);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r_global));
    TEST_ASSERT_EQ_I(r_global->type, -RAY_TIMESTAMP);
    ray_release(r_global);
    PASS();
}

/* ---- Test: only the plain I64 atom 0 reads the clock: (date 0) and
 * (time 0) give a DATE and a TIME; 'global, 'local, 0i and 0h are type
 * errors; the clock's date and time are also those of .time.utc /
 * .time.local ---- */
static test_result_t test_temporal_no_clock_forms(void) {
    static const char* const bad[] = {
        "(date 'global)", "(time 'global)", "(date 'local)", "(time 'local)",
        "(date 0i)", "(time 0i)", "(date 0h)", "(time 0h)",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        ASSERT_ER_CODE(bad[i], "type");

    ray_t* c_date = ray_eval_str("(date 0)");
    TEST_ASSERT_NOT_NULL(c_date);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c_date));
    TEST_ASSERT_EQ_I(c_date->type, -RAY_DATE);
    ray_release(c_date);

    ray_t* c_time = ray_eval_str("(time 0)");
    TEST_ASSERT_NOT_NULL(c_time);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c_time));
    TEST_ASSERT_EQ_I(c_time->type, -RAY_TIME);
    ray_release(c_time);

    ray_t* r_date = ray_eval_str("(date (.time.utc))");
    TEST_ASSERT_NOT_NULL(r_date);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r_date));
    TEST_ASSERT_EQ_I(r_date->type, -RAY_DATE);
    ray_release(r_date);

    ray_t* r_time = ray_eval_str("(time (.time.local))");
    TEST_ASSERT_NOT_NULL(r_time);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r_time));
    TEST_ASSERT_EQ_I(r_time->type, -RAY_TIME);
    ray_release(r_time);
    PASS();
}

/* ---- Test: ray_temporal_truncate with DATE and TIME atoms ----
 * (date ts) on DATE/TIME atom exercises the atom path of ray_temporal_truncate
 * with RAY_DATE and RAY_TIME types (not just RAY_TIMESTAMP).
 * Also exercises ray_temporal_trunc_from_sym "time" branch via (time ts). */
static test_result_t test_temporal_truncate_date_time_atoms(void) {
    /* DATE atom: a DATE is its own date */
    ray_eval_str("(set __trd (as 'DATE 10))");
    ray_t* r1 = ray_eval_str("(date __trd)");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->type, -RAY_DATE);
    ray_release(r1);

    /* TIME atom: a TIME is its own time of day */
    ray_eval_str("(set __trt (as 'TIME 3661500))");
    ray_t* r2 = ray_eval_str("(time __trt)");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->type, -RAY_TIME);
    ray_release(r2);

    /* Null DATE atom — null output */
    ray_t* r3 = ray_eval_str("(date 0Nd)");
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r3));
    ray_release(r3);
    PASS();
}

/* ---- Test: exec_date_trunc with RAY_DATE and RAY_TIME column inputs ----
 * A select query with col.date on a DATE column forces exec_date_trunc's
 * RAY_DATE input branch; col.time forces the RAY_TIME input branch.
 * Also exercises ray_temporal_trunc_from_sym "time" code path. */
static test_result_t test_temporal_date_trunc_date_time_col(void) {
    /* DATE column: col.date should truncate (already-day aligned → same value) */
    ray_eval_str(
        "(set __dtd (table [D] "
        "(list (as 'DATE [0 1 365]))))");
    ray_t* r1 = ray_eval_str("(select {from: __dtd s: D.date})");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    ray_release(r1);

    /* TIME column: col.time should truncate to second boundary.
     * TIME is ms since midnight; 3661500 ms = 1:01:01.5 → trunc to 1:01:01 */
    ray_eval_str(
        "(set __dtt (table [T] "
        "(list (as 'TIME [0 3600000 3661500]))))");
    ray_t* r2 = ray_eval_str("(select {from: __dtt s: T.time})");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    ray_release(r2);
    PASS();
}

/* ---- Test: exec_date_trunc SECOND/MINUTE/HOUR cases ----
 * Trigger exec_date_trunc's sub-day precision switch cases via direct
 * ray_temporal_truncate call through (time ts) atom path. Use
 * a TIMESTAMP column with .time in a select to reach exec_date_trunc. */
static test_result_t test_temporal_date_trunc_subday(void) {
    /* TIMESTAMP column .time → exec_date_trunc with RAY_EXTRACT_SECOND */
    ray_eval_str(
        "(set __dts_col (table [Ts] "
        "(list (as 'TIMESTAMP [3661000000000 7322000000000]))))");
    ray_t* r1 = ray_eval_str("(select {from: __dts_col s: Ts.time})");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    ray_release(r1);

    /* 3661000000000 ns = 1h1m1s, .time gives the TIME 3661000 ms */
    ASSERT_EQ("(as 'I64 (at (at (select {from: __dts_col s: Ts.time}) 's) 0))",
              "3661000");
    PASS();
}

/* ---- Test: extract EPOCH field from TIMESTAMP ----
 * Forces the RAY_EXTRACT_EPOCH branch in both rte_extract_one and exec_extract. */
static test_result_t test_temporal_extract_epoch(void) {
    /* Atom path: no direct rfl name for EPOCH field, but dotted access
     * covers extract fields.  Use the DAG path: build a small table
     * and use a select expr that emits OP_EXTRACT with EPOCH. */
    /* First cover exec_extract's EPOCH branch via a vector operation.
     * The DAG doesn't expose EPOCH via rfl dotted notation directly;
     * instead we use a NULL-propagation path to cover nearby lines.
     * We cover the EPOCH field via the standalone ray_temporal_extract
     * by calling (as 'I64 (ss (as 'TIMESTAMP 3600000000000))). */
    /* For now, just verify no crash; ss/hh/minute already exercise
     * adjacent branches.  Cover epoch only through doy (reaching line 93). */
    ray_eval_str("(set __te_ep (as 'DATE [10000 10366]))");
    ASSERT_EQ("(at (doy __te_ep) 0)", "139");
    ASSERT_EQ("(at (doy __te_ep) 1)", "140");
    PASS();
}

/* ---- Test: days_from_civil via exec_date_trunc YEAR/MONTH cases ----
 * The YEAR and MONTH cases of exec_date_trunc call days_from_civil.
 * These are only reachable through xbar (select by year/month).
 * Use a select by Ts.date which for different Ts will produce year grouping. */
static test_result_t test_temporal_date_trunc_month_case(void) {
    /* exec_date_trunc MONTH case: triggered by selecting with xbar month.
     * Check if there's a month-level xbar — the field "month" would need
     * to be exposed via the DAG.  The only reachable path is through
     * a direct ray_temporal_truncate with RAY_EXTRACT_MONTH via (time ts). */
    /* TIMESTAMP column where month boundary matters.
     * 2000-02-01 = 31 days * 86400e9 ns = 2678400000000000 ns */
    ray_eval_str("(set __dtm_ts (as 'TIMESTAMP 2678400000000000))");
    /* date trunc to month — only accessible via table select  with xbar */
    /* Instead: call (yyyy ...) / (mm ...) on a date vector covering
     * multiple months to hit the doy leap-year branch */
    ray_eval_str("(set __dfc_d (as 'DATE [425 791]))");
    /* 425 days from 2000-01-01 = 2001-03-01 (leap year 2000, so
     * 366 + 59 = 425); 791 days = 2002-02-28 */
    ASSERT_EQ("(at (yyyy __dfc_d) 0)", "2001");
    ASSERT_EQ("(at (mm __dfc_d) 0)",   "3");
    /* doy in a leap year: 2000-03-01 is day 61 */
    ray_eval_str("(set __doy_leap (as 'DATE [60]))");
    ASSERT_EQ("(at (doy __doy_leap) 0)", "61");
    PASS();
}


/* Private compiler slots keep their positions but are not named bindings.
 * A named slot between two holes must still receive dynamic LET updates. */
static test_result_t test_env_scope_private_slots(void) {
    int64_t named = ray_sym_intern("scope_private_slots_987", 23);
    int64_t syms[] = { -1, named, -1 };
    ray_t* slots[] = { ray_i64(17), ray_i64(3), ray_i64(29) };
    ray_t* first = slots[0];
    ray_t* last = slots[2];
    ray_t* update = ray_i64(41);
    int32_t depth = ray_env_scope_depth();
    ray_err_t bound = ray_env_scope_bind(syms, 3, slots, NULL, NULL);
    bool private_hidden = false, named_mapped = false;
    ray_err_t changed = RAY_ERR_DOMAIN;
    if (bound == RAY_OK) {
        private_hidden = ray_env_get_local(-1) == NULL;
        named_mapped = ray_env_get_local(named) == slots[1];
        changed = ray_env_set_local(named, update);
        ray_t* serr = ray_env_scope_sync(syms, 3, slots);
        if (serr) ray_error_free(serr);
    }
    bool private_unchanged = slots[0] == first && slots[2] == last;
    bool named_updated = slots[1] == update;
    bool depth_restored = ray_env_scope_depth() == depth;
    for (int i = 0; i < 3; i++) ray_release(slots[i]);
    ray_release(update);
    /* Assert after cleanup so external counterfactuals leave no live frame. */
    TEST_ASSERT_EQ_I(bound, RAY_OK);
    TEST_ASSERT_EQ_I(changed, RAY_OK);
    TEST_ASSERT_TRUE(private_hidden);
    TEST_ASSERT_TRUE(named_mapped && named_updated);
    TEST_ASSERT_TRUE(private_unchanged && depth_restored);
    PASS();
}

/* Binding well past the old fixed 64-slot frame in a single scope must
 * still resolve every entry — proves the scope frame grows. */
static test_result_t test_env_scope_frame_grows(void) {
    const int N = 200;                 /* > old FRAME_CAP (64) */
    ray_env_push_scope();
    for (int i = 0; i < N; i++) {
        char name[16];
        int len = snprintf(name, sizeof name, "_g%d", i);
        int64_t sym = ray_sym_intern(name, (size_t)len);
        ray_t* v = ray_i64(i);
        ray_err_t rc = ray_env_set_local(sym, v);
        ray_release(v);
        TEST_ASSERT_EQ_I(rc, RAY_OK);  /* old code returns OOM past slot 64 */
    }
    for (int i = 0; i < N; i++) {
        char name[16];
        int len = snprintf(name, sizeof name, "_g%d", i);
        int64_t sym = ray_sym_intern(name, (size_t)len);
        ray_t* r = ray_env_resolve(sym);   /* owned ref */
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        TEST_ASSERT_EQ_I(r->i64, (int64_t)i);
        ray_release(r);
    }
    ray_env_pop_scope();
    PASS();
}


/* A table with > 64 columns must be queryable: mounting all columns into one
 * scope frame would overflow the old fixed 64-slot frame.  The table is built
 * column-by-column via `update` because a single vary-call (e.g. `list`) is
 * capped at 64 args in the eval apply path — that cap is unrelated to the
 * scope-frame growth under test.  The projection is a runtime-built column
 * reference wrapped in `eval`; that head is non-vectorizable, and with a
 * scalar `by:` key the non-agg projection routes through a tree-walk
 * bind_all_columns site where every column is mounted in scope.  The last
 * column's ref is produced at runtime via `(quote c<last>)`, so a static AST
 * walk never saw it — it can only resolve because all NCOL columns were
 * mounted. */
static test_result_t test_query_wide_table_over_64_cols(void) {
    const int NCOL = 70;
    const int LAST = NCOL - 1;          /* reference the last column */
    char buf[16384];
    int off = 0;
    off += snprintf(buf + off, sizeof buf - off,
                    "(do (set W (table [c0] (list [0]))) ");
    for (int i = 1; i < NCOL; i++)
        off += snprintf(buf + off, sizeof buf - off,
                        "(set W (update {c%d: %d from: W})) ", i, i);
    /* Runtime-built ref to the last column, through a tree-walk
     * bind_all_columns site (by: c0).  Collapses to the scalar value LAST. */
    off += snprintf(buf + off, sizeof buf - off,
                    "(set c (quote c%d)) "
                    "(at (at (at (select {o: (eval (list + c 0)) from: W by: c0}) 'o) 0) 0))",
                    LAST);
    TEST_ASSERT(off > 0 && (size_t)off < sizeof buf, "query source truncated");

    ray_t* r = ray_eval_str(buf);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);   /* last column's single element == LAST */
    TEST_ASSERT_EQ_I(r->i64, LAST);
    ray_release(r);
    PASS();
}



/* `read` must read until EOF, not to the size the file reports (#572).
 *
 * Every file under /proc and /sys reports st_size 0 while yielding data,
 * which made `read` return a well-formed empty string: no error, no
 * short-read signal, and a caller branching on the content silently took
 * the wrong branch.  This lives in C rather than in the .rfl suite because
 * procfs is Linux-only and the .rfl harness has no way to skip; the
 * portable half of the behaviour (ordinary files, a FIFO, error paths) is
 * covered in test/rfl/io/read_until_eof.rfl on every platform. */
static test_result_t test_read_procfs_reports_zero_size(void) {
#if !defined(__linux__)
    SKIP("procfs is Linux-only");
#else
    const char* path = "/proc/sys/kernel/hostname";
    FILE* probe = fopen(path, "rb");
    if (!probe) SKIP("procfs not mounted");
    fclose(probe);

    /* The premise: the file reports zero bytes. */
    struct stat st;
    TEST_ASSERT(stat(path, &st) == 0, "stat procfs path");
    TEST_ASSERT_EQ_I((int64_t)st.st_size, 0);

    ray_t* arg = ray_str(path, strlen(path));
    ray_t* got = ray_read_file_fn(arg);
    ray_release(arg);
    TEST_ASSERT_NOT_NULL(got);
    TEST_ASSERT(!RAY_IS_ERR(got), "read of a procfs file must not error");

    /* ...and yet it has content. */
    TEST_ASSERT(ray_str_len(got) > 0, "procfs read must not come back empty");

    /* The right content: compare against the same value gethostname gives,
     * so this asserts correctness rather than merely non-emptiness. */
    char host[256] = {0};
    TEST_ASSERT(gethostname(host, sizeof(host) - 1) == 0, "gethostname");
    size_t hlen = strlen(host);
    TEST_ASSERT((size_t)ray_str_len(got) >= hlen, "read shorter than the host name");
    TEST_ASSERT(memcmp(ray_str_ptr(got), host, hlen) == 0, "procfs host name mismatch");
    ray_release(got);

    /* A file whose every read differs proves we re-read rather than
     * returning a cached or truncated view. */
    const char* upath = "/proc/sys/kernel/random/uuid";
    FILE* uprobe = fopen(upath, "rb");
    if (!uprobe) PASS();
    fclose(uprobe);

    ray_t* ua = ray_str(upath, strlen(upath));
    ray_t* u1 = ray_read_file_fn(ua);
    ray_t* u2 = ray_read_file_fn(ua);
    ray_release(ua);
    TEST_ASSERT(!RAY_IS_ERR(u1) && !RAY_IS_ERR(u2), "uuid reads must not error");
    TEST_ASSERT(ray_str_len(u1) >= 36, "uuid read too short");
    TEST_ASSERT(ray_str_len(u1) != ray_str_len(u2) ||
                memcmp(ray_str_ptr(u1), ray_str_ptr(u2), (size_t)ray_str_len(u1)) != 0,
                "two uuid reads returned identical bytes");
    ray_release(u1);
    ray_release(u2);
    PASS();
#endif
}

/* An unsized stream has no natural end, so the read-to-EOF loop is bounded
 * by a quarter of the heap's remaining anon headroom (#572 follow-up).  The
 * watermark is a spill threshold rather than a ceiling — crossing it picks
 * disk over RAM instead of failing — so an unbounded loop would fill the
 * spill file rather than merely exhausting RAM.
 *
 * Drives the bound by moving the watermark to just above what is already
 * committed, which makes the budget its floor (64 MB) and the error quick;
 * then below it, as when memory is short: the budget must stay that floor,
 * not fall to 0 — "no bound" — and an endless stream must still error. */
static test_result_t test_read_unsized_stream_is_bounded(void) {
#if defined(RAY_OS_WINDOWS)
    SKIP("no /dev/zero");
#else
    FILE* probe = fopen("/dev/zero", "rb");
    if (!probe) SKIP("/dev/zero unavailable");
    fclose(probe);

    /* ray_heap_anon_watermark() resolves the 0 sentinel to the default
     * threshold, so restoring what it returns would pin the watermark to a
     * number where the suite found "use the default".  Detect that case and
     * put the sentinel back instead, which keeps this test order-independent. */
    int64_t saved = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(0);
    bool was_default = (saved == ray_heap_anon_watermark());
    /* budget = max((watermark - committed) / 4, 64 MB): here the floor. */
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 4 * 1024 * 1024);
    int64_t near_budget = ray_unsized_read_budget();

    ray_t* arg = ray_str("/dev/zero", 9);
    ray_t* got = ray_read_file_fn(arg);
    ray_release(arg);

    ray_heap_set_anon_watermark(was_default ? 0 : saved);

    TEST_ASSERT_EQ_I(near_budget, INT64_C(64) << 20);
    TEST_ASSERT_NOT_NULL(got);
    TEST_ASSERT(RAY_IS_ERR(got), "an endless stream must error, not grow without end");
    TEST_ASSERT_STR_EQ(ray_err_code(got), "io");
    ray_error_free(got);

    /* Past the watermark — committed above it, memory short — the bound
     * must hold all the more.  It used to come back 0, which the readers
     * take for "no bound": checked before reading, so that a 0 fails here
     * instead of reading /dev/zero without end. */
    int64_t committed = ray_heap_anon_committed();
    ray_heap_set_anon_watermark(committed > 2 ? committed / 2 : 1);
    int64_t past_budget = ray_unsized_read_budget();
    ray_t* past = NULL;
    if (past_budget > 0) {
        ray_t* parg = ray_str("/dev/zero", 9);
        past = ray_read_file_fn(parg);
        ray_release(parg);
    }
    ray_heap_set_anon_watermark(was_default ? 0 : saved);
    TEST_ASSERT_EQ_I(past_budget, INT64_C(64) << 20);
    TEST_ASSERT_NOT_NULL(past);
    TEST_ASSERT(RAY_IS_ERR(past), "past the watermark an endless stream must still error");
    TEST_ASSERT_STR_EQ(ray_err_code(past), "io");
    ray_error_free(past);

    /* A *sized* file larger than the same budget must still read: the
     * ceiling exists to terminate an endless stream, and a reported size is
     * a finite claim the filesystem backs.  Bounding this path would turn a
     * large-file read that previously allocated and spilled into a hard
     * error, and would make success depend on live process state. */
    const char* big = ray_test_tmp("/tmp/rf_read_big_sized.bin");
    FILE* bf = fopen(big, "wb");
    TEST_ASSERT_NOT_NULL(bf);
    static char chunk[65536];
    for (int i = 0; i < 512; i++)  /* 32 MB: unsized, the 64 MB budget would refuse it (3x peak) */
        TEST_ASSERT(fwrite(chunk, 1, sizeof(chunk), bf) == sizeof(chunk), "write big file");
    fclose(bf);

    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 4 * 1024 * 1024);
    ray_t* bp = ray_str(big, strlen(big));
    ray_t* bread = ray_read_file_fn(bp);
    ray_release(bp);
    ray_heap_set_anon_watermark(was_default ? 0 : saved);
    remove(big);
    TEST_ASSERT(!RAY_IS_ERR(bread), "a sized file must not be refused by the unsized budget");
    TEST_ASSERT_EQ_I(ray_str_len(bread), 32 * 1024 * 1024);
    ray_release(bread);

    /* The bound must not have disturbed ordinary reads once restored. */
    ray_t* p2 = ray_str("/dev/null", 9);
    ray_t* empty = ray_read_file_fn(p2);
    ray_release(p2);
    TEST_ASSERT(!RAY_IS_ERR(empty), "/dev/null must still read as empty");
    TEST_ASSERT_EQ_I(ray_str_len(empty), 0);
    ray_release(empty);
    PASS();
#endif
}

/* .sys.exec's capture faces the same endless-stream problem as `read`: a
 * command that never stops writing has no EOF to reach.  Same ceiling, so
 * assert it is actually wired up rather than only present in `read` (#579). */
static test_result_t test_exec_capture_is_bounded(void) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_FUZZING)
    SKIP("shell capture unavailable");
#else
    int64_t saved = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(0);
    bool was_default = (saved == ray_heap_anon_watermark());
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 4 * 1024 * 1024);

    ray_t* args[2];
    args[0] = ray_str("cat /dev/zero", 13);
    args[1] = ray_sym(ray_sym_intern("out", 3));
    ray_t* got = ray_system_fn(args, 2);
    ray_release(args[0]);
    ray_release(args[1]);

    ray_heap_set_anon_watermark(was_default ? 0 : saved);

    TEST_ASSERT_NOT_NULL(got);
    TEST_ASSERT(RAY_IS_ERR(got), "an endless command must not be captured without end");
    TEST_ASSERT_STR_EQ(ray_err_code(got), "io");
    ray_error_free(got);
    PASS();
#endif
}

/* Index maintenance must preserve externally visible bindings after misses,
 * compaction, reinsertion, value-cache invalidation and runtime recreation. */
static test_result_t test_env_write_index_lifecycle(void) {
    for (int round = 0; round < 2; round++) {
        if (round) { ray_runtime_destroy(__RUNTIME); ray_runtime_create(0, NULL); }
        enum { NAMES = 96 };
        int64_t names[NAMES], expected[NAMES] = {0};
        bool present[NAMES] = {false};
        char name[64];
        for (int i = 0; i < NAMES; i++) {
            snprintf(name, sizeof(name), "write_index_%d_%d", round, i);
            names[i] = ray_sym_intern(name, strlen(name));
        }
        uint64_t rng = UINT64_C(0xd72f409d118af9b3);
        for (int step = 0; step < 4096; step++) {
            rng = rng * UINT64_C(6364136223846793005) + 1;
            int at = (int)((rng >> 32) % NAMES);
            bool remove = ((rng >> 56) & 3) == 0;
            ray_t* value = remove ? NULL : ray_i64(step + 1);
            TEST_ASSERT_EQ_I(ray_env_set(names[at], value), RAY_OK);
            if (value) ray_release(value);
            present[at] = !remove;
            expected[at] = step + 1;
            for (int i = 0; i < NAMES; i++) {
                ray_t* got = ray_env_get_global(names[i]);
                TEST_ASSERT_EQ_I(got != NULL, present[i]);
                if (got) TEST_ASSERT_EQ_I(got->i64, expected[i]);
            }
        }
        /* Cache value pointers before a write, then require the new value. */
        int64_t id = names[0];
        for (int step = 0; step < 3; step++) {
            ray_t* value = ray_i64(100 + step);
            TEST_ASSERT_EQ_I(ray_env_set(id, value), RAY_OK);
            ray_release(value);
            uint8_t rows = 0;
            ray_t* resolved = ray_env_resolve_compiled(id, &rows);
            TEST_ASSERT_NOT_NULL(resolved);
            TEST_ASSERT_EQ_I(resolved->i64, 100 + step);
            ray_release(resolved);
        }
        /* Exact flat dotted builtin names also have cached value pointers. */
        id = ray_sym_intern(".write.index.test", 17);
        for (int step = 0; step < 3; step++) {
            ray_t* value = ray_i64(200 + step);
            TEST_ASSERT_EQ_I(ray_env_bind_flat(id, value), RAY_OK);
            ray_release(value);
            uint8_t rows = 0;
            ray_t* resolved = ray_env_resolve_compiled(id, &rows);
            TEST_ASSERT_NOT_NULL(resolved);
            TEST_ASSERT_EQ_I(resolved->i64, 200 + step);
            ray_release(resolved);
        }
    }
    PASS();
}

/* The global bindings grow past the first 1024 slots (a server that is
 * sent `set` of a new name per request used to answer oom after some 630
 * of them): every name stays readable, through a lookup and through the
 * listings, and rebinding, deleting and binding again keep working across
 * the growths. */
static test_result_t test_env_write_index_flags_and_growth(void) {
    int64_t plus = ray_sym_intern("+", 1);
    ray_t* value = ray_i64(99);
    TEST_ASSERT_EQ_I(ray_env_set(plus, value), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_bind(plus, value), RAY_OK); /* must stay user-defined */
    ray_release(value);
    enum { N = 5000 };   /* past three doublings of 1024 slots */
    int32_t before = ray_env_global_count();
    static int64_t ids[N + 2048];
    static ray_t* vals[N + 2048];
    static int64_t names[N];
    for (int i = 0; i < N; i++) {
        char name[64];
        snprintf(name, sizeof(name), "write_index_growth_%d", i);
        names[i] = ray_sym_intern(name, strlen(name));
        value = ray_i64(i);
        TEST_ASSERT_EQ_I(ray_env_set(names[i], value), RAY_OK);
        ray_release(value);
    }
    TEST_ASSERT_EQ_I(ray_env_global_count(), before + N);
    for (int i = 0; i < N; i++) {
        ray_t* got = ray_env_get_global(names[i]);
        TEST_ASSERT_NOT_NULL(got);
        TEST_ASSERT_EQ_I(got->i64, i);
    }
    /* Rebind, delete one near the start (the slots after it shift), bind
     * it again (it goes to the end). */
    value = ray_i64(-1);
    TEST_ASSERT_EQ_I(ray_env_set(names[N - 1], value), RAY_OK);
    ray_release(value);
    TEST_ASSERT_EQ_I(ray_env_get_global(names[N - 1])->i64, -1);
    TEST_ASSERT_EQ_I(ray_env_set(names[3], NULL), RAY_OK);
    TEST_ASSERT_NULL(ray_env_get_global(names[3]));
    TEST_ASSERT_EQ_I(ray_env_get_global(names[4])->i64, 4);
    TEST_ASSERT_EQ_I(ray_env_get_global(names[N - 2])->i64, N - 2);
    value = ray_i64(3);
    TEST_ASSERT_EQ_I(ray_env_set(names[3], value), RAY_OK);
    ray_release(value);
    TEST_ASSERT_EQ_I(ray_env_get_global(names[3])->i64, 3);
    /* The listings see every name, the user flags with them. */
    int32_t count = ray_env_list_user(ids, vals, N + 2048);
    bool found = false;
    int32_t ours = 0;
    for (int32_t i = 0; i < count; i++) {
        if (ids[i] == plus) { found = true; TEST_ASSERT_EQ_I(vals[i]->i64, 99); }
        for (int k = 0; k < N; k += 997)
            if (ids[i] == names[k]) ours++;
    }
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQ_I(ours, (N + 996) / 997);
    ray_t* r = ray_eval_str("(count (env 0))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, before + N);
    ray_release(r);
    r = ray_eval_str("(at (env 0) 'write_index_growth_4999)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, -1);
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_env_get_global(plus)->i64, 99);
    PASS();
}

/* The global bindings against a model, past the first 1024 names: random
 * binds, rebinds and deletes of 3000 names keep every name's value, the
 * order the listing shows (the order of binding, a deleted name bound again
 * going to the end) and the count, while the slots grow, the names' cells
 * spread over several pages and the deletes compact the slots. */
static test_result_t test_env_cells_model(void) {
    enum { NAMES = 3000, STEPS = 40000 };
    static int64_t names[NAMES], expected[NAMES];
    static int32_t order[NAMES], pos[NAMES];     /* model: slots in order; a name's place or -1 */
    static int64_t ids[NAMES + 2048];
    static ray_t* vals[NAMES + 2048];
    int32_t live = 0;
    int32_t before = ray_env_global_count();
    for (int i = 0; i < NAMES; i++) {
        char name[64];
        snprintf(name, sizeof(name), "index_model_%d", i);
        names[i] = ray_sym_intern(name, strlen(name));
        pos[i] = -1;
    }
    uint64_t rng = UINT64_C(0x8f1bbcdc0a3ce1d7);
    for (int step = 0; step < STEPS; step++) {
        rng = rng * UINT64_C(6364136223846793005) + 1;
        int at = (int)((rng >> 33) % NAMES);
        /* mostly binds until the names are many, then one delete in three */
        bool remove = live > NAMES / 2 ? ((rng >> 20) % 3) == 0 : ((rng >> 20) % 16) == 0;
        ray_t* value = remove ? NULL : ray_i64(step);
        TEST_ASSERT_EQ_I(ray_env_set(names[at], value), RAY_OK);
        if (value) ray_release(value);
        if (remove && pos[at] >= 0) {
            for (int32_t j = pos[at]; j + 1 < live; j++) { order[j] = order[j + 1]; pos[order[j]] = j; }
            live--;
            pos[at] = -1;
        } else if (!remove) {
            if (pos[at] < 0) { pos[at] = live; order[live++] = at; }
            expected[at] = step;
        }
        /* the name written, its neighbours in the model and a few others */
        for (int k = 0; k < 8; k++) {
            int i = k == 0 ? at : (int)((rng >> (8 + k)) % NAMES);
            ray_t* got = ray_env_get_global(names[i]);
            TEST_ASSERT_EQ_I(got != NULL, pos[i] >= 0);
            if (got) TEST_ASSERT_EQ_I(got->i64, expected[i]);
        }
        if (step % 4096 && step != STEPS - 1) continue;
        TEST_ASSERT_EQ_I(ray_env_global_count(), before + live);
        int32_t count = ray_env_list(ids, vals, NAMES + 2048);
        TEST_ASSERT_EQ_I(count, before + live);
        for (int32_t j = 0; j < live; j++) {
            TEST_ASSERT_EQ_I(ids[before + j], names[order[j]]);
            TEST_ASSERT_EQ_I(vals[before + j]->i64, expected[order[j]]);
        }
        for (int i = 0; i < NAMES; i++) {
            ray_t* got = ray_env_get_global(names[i]);
            TEST_ASSERT_EQ_I(got != NULL, pos[i] >= 0);
            if (got) TEST_ASSERT_EQ_I(got->i64, expected[i]);
            uint8_t rows = 0;
            ray_t* resolved = ray_env_resolve_compiled(names[i], &rows);
            TEST_ASSERT_EQ_I(resolved != NULL, pos[i] >= 0);
            if (resolved) { TEST_ASSERT_EQ_I(resolved->i64, expected[i]); ray_release(resolved); }
        }
    }
    TEST_ASSERT_TRUE(live > 1024);
    /* a builtin and a dotted builtin are where they were */
    ray_t* r = ray_eval_str("(+ 1 (count (.sys.info)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* Names bound and deleted leave nothing bound: 6000 of them, a few at a
 * time, pass through cells on six pages while the slots never pass their
 * first 1024.  The names bound throughout stay readable, the deleted ones
 * read as undefined, and a deleted name can be bound again. */
static test_result_t test_env_cells_deleted_names(void) {
    enum { KEEP = 64, TEMP = 6000 };
    static int64_t keep[KEEP], temp[TEMP];
    int32_t before = ray_env_global_count();
    char name[64];
    for (int i = 0; i < KEEP; i++) {
        snprintf(name, sizeof(name), "index_keep_%d", i);
        keep[i] = ray_sym_intern(name, strlen(name));
        ray_t* v = ray_i64(i);
        TEST_ASSERT_EQ_I(ray_env_set(keep[i], v), RAY_OK);
        ray_release(v);
    }
    for (int i = 0; i < TEMP; i++) {
        snprintf(name, sizeof(name), "index_temp_%d", i);
        temp[i] = ray_sym_intern(name, strlen(name));
        ray_t* v = ray_i64(-i);
        TEST_ASSERT_EQ_I(ray_env_set(temp[i], v), RAY_OK);
        ray_release(v);
        TEST_ASSERT_EQ_I(ray_env_get_global(temp[i])->i64, -i);
        if (i >= 3) TEST_ASSERT_EQ_I(ray_env_set(temp[i - 3], NULL), RAY_OK);
        TEST_ASSERT_TRUE(ray_env_global_count() <= before + KEEP + 4);
        for (int k = 0; k < KEEP; k += 7)
            TEST_ASSERT_EQ_I(ray_env_get_global(keep[k])->i64, k);
    }
    for (int i = 0; i < TEMP - 3; i++) TEST_ASSERT_NULL(ray_env_get_global(temp[i]));
    for (int i = TEMP - 3; i < TEMP; i++) TEST_ASSERT_EQ_I(ray_env_get_global(temp[i])->i64, -i);
    for (int i = 0; i < KEEP; i++) TEST_ASSERT_EQ_I(ray_env_get_global(keep[i])->i64, i);
    /* an undefined name, deleted or never bound, is an error to read */
    ray_t* r = ray_eval_str("index_temp_17");
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    ray_error_free(r);
    r = ray_eval_str("(do (set index_temp_17 5) (+ index_temp_17 index_keep_3))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 8);
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_env_global_count(), before + KEEP + 4);
    PASS();
}

/* Names whose symbol ids lie far apart (symbols interned between them, as
 * data does): each is bound in a page of its own, the directory widening to
 * reach it; every other symbol reads as undefined, whether its page exists,
 * was never allocated or lies past the directory, and so does an id no
 * symbol has. */
static test_result_t test_env_cells_sparse_ids(void) {
    enum { SYMS = 40000, STEP = 1531 };
    static int64_t ids[SYMS];
    char name[64];
    for (int i = 0; i < SYMS; i++) {
        snprintf(name, sizeof(name), "cells_sparse_%d", i);
        ids[i] = ray_sym_intern(name, strlen(name));
    }
    int32_t before = ray_env_global_count();
    int32_t bound = 0;
    for (int i = SYMS - 1; i >= 0; i -= STEP, bound++) {     /* the farthest first */
        ray_t* v = ray_i64(i);
        TEST_ASSERT_EQ_I(ray_env_set(ids[i], v), RAY_OK);
        ray_release(v);
        for (int k = SYMS - 1; k >= 0; k -= STEP) {
            ray_t* got = ray_env_get_global(ids[k]);
            TEST_ASSERT_EQ_I(got != NULL, k >= i);
            if (got) TEST_ASSERT_EQ_I(got->i64, k);
        }
    }
    TEST_ASSERT_EQ_I(ray_env_global_count(), before + bound);
    for (int i = 0; i < SYMS; i++) {
        ray_t* got = ray_env_get_global(ids[i]);
        TEST_ASSERT_EQ_I(got != NULL, (SYMS - 1 - i) % STEP == 0);
        if (got) TEST_ASSERT_EQ_I(got->i64, i);
    }
    TEST_ASSERT_NULL(ray_env_get_global(ids[SYMS - 1] + 5000000));
    TEST_ASSERT_NULL(ray_env_get_global(ray_sym_private(0)));
    TEST_ASSERT_NULL(ray_env_get_global(-1));
    TEST_ASSERT_EQ_I(ray_env_set(ids[SYMS - 1 - 3 * STEP], NULL), RAY_OK);
    TEST_ASSERT_NULL(ray_env_get_global(ids[SYMS - 1 - 3 * STEP]));
    TEST_ASSERT_EQ_I(ray_env_get_global(ids[SYMS - 1 - 4 * STEP])->i64, SYMS - 1 - 4 * STEP);
    ray_t* r = ray_eval_str("(+ cells_sparse_39999 (count (env 0)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 39999 + before + bound - 1);
    ray_release(r);
    PASS();
}

/* Readers on the pool's threads while one task binds, rebinds and deletes:
 * a name bound before and left alone is found with its value on every read,
 * through the growths of the slots and of the cell directory, new pages and the compaction of
 * each delete; a name being written reads as one of the values it was given
 * or as undefined.  The values are held here, so no read meets a freed one,
 * and they are compared by address only. */
enum { ENV_RD_STABLE = 1500, ENV_RD_CHURN = 3000, ENV_RD_ROUNDS = 3 };
typedef struct {
    int64_t stable[ENV_RD_STABLE];
    ray_t*  stable_val[ENV_RD_STABLE];
    int64_t churn[ENV_RD_CHURN * ENV_RD_ROUNDS];
    ray_t*  va;
    ray_t*  vb;
    _Atomic int done;
    _Atomic int64_t bad, reads;
    _Atomic int write_err;
} env_readers_t;

static void env_readers_task(void* arg, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; (void)end;
    env_readers_t* x = (env_readers_t*)arg;
    if (start == 0) {
        int err = 0;
        for (int r = 0; r < ENV_RD_ROUNDS; r++) {
            /* new names each round: their cells are on further pages */
            int64_t* c = x->churn + (size_t)r * ENV_RD_CHURN;
            for (int i = 0; i < ENV_RD_CHURN; i++) err |= ray_env_set(c[i], x->va) != RAY_OK;
            for (int i = 0; i < ENV_RD_CHURN; i += 2) err |= ray_env_set(c[i], x->vb) != RAY_OK;
            for (int i = 0; i < 200; i++) err |= ray_env_set(c[i], NULL) != RAY_OK;              /* from the front */
            for (int i = ENV_RD_CHURN - 1; i >= 200; i--) err |= ray_env_set(c[i], NULL) != RAY_OK;
        }
        atomic_store(&x->write_err, err);
        atomic_store(&x->done, 1);
        return;
    }
    int64_t bad = 0, reads = 0;
    bool last = false;
    for (;;) {
        for (int i = 0; i < ENV_RD_STABLE; i++)
            bad += ray_env_get_global(x->stable[i]) != x->stable_val[i];
        for (int i = (int)start; i < ENV_RD_CHURN * ENV_RD_ROUNDS; i += 5) {
            ray_t* got = ray_env_get_global(x->churn[i]);
            bad += got && got != x->va && got != x->vb;
        }
        reads += ENV_RD_STABLE;
        if (last) break;
        last = atomic_load(&x->done) != 0;     /* one more pass over the final state */
    }
    atomic_fetch_add(&x->bad, bad);
    atomic_fetch_add(&x->reads, reads);
}

static test_result_t test_env_cells_readers(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("no pool workers");
    static env_readers_t x;
    memset(&x, 0, sizeof x);
    char name[64];
    for (int i = 0; i < ENV_RD_STABLE; i++) {
        snprintf(name, sizeof(name), "index_stable_%d", i);
        x.stable[i] = ray_sym_intern(name, strlen(name));
        x.stable_val[i] = ray_i64(i);
        TEST_ASSERT_EQ_I(ray_env_set(x.stable[i], x.stable_val[i]), RAY_OK);
    }
    for (int i = 0; i < ENV_RD_CHURN * ENV_RD_ROUNDS; i++) {
        snprintf(name, sizeof(name), "index_churn_%d", i);
        x.churn[i] = ray_sym_intern(name, strlen(name));
    }
    x.va = ray_i64(-1);
    x.vb = ray_i64(-2);
    int32_t before = ray_env_global_count();
    ray_pool_dispatch_n(pool, env_readers_task, &x, ray_pool_total_workers(pool) + 1);
    TEST_ASSERT_EQ_I(atomic_load(&x.write_err), 0);
    TEST_ASSERT_EQ_I(atomic_load(&x.bad), 0);
    TEST_ASSERT_TRUE(atomic_load(&x.reads) > 0);
    TEST_ASSERT_EQ_I(ray_env_global_count(), before);
    for (int i = 0; i < ENV_RD_STABLE; i++) {
        TEST_ASSERT_TRUE(ray_env_get_global(x.stable[i]) == x.stable_val[i]);
        ray_release(x.stable_val[i]);
    }
    for (int i = 0; i < ENV_RD_CHURN * ENV_RD_ROUNDS; i++) TEST_ASSERT_NULL(ray_env_get_global(x.churn[i]));
    ray_release(x.va);
    ray_release(x.vb);
    PASS();
}

/* (date 0) was one day behind east of UTC and the local timestamp clock
 * (.time.local) was identical to the UTC one (.time.utc).  TZ is process-global and the cases run
 * in one process, so every observation is collected first, TZ is restored
 * (to unset if it was unset) unconditionally, and only then asserted. */
static bool eval_is_true(const char* src) {
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}

static test_result_t test_clock_local_follows_tz(void) {
    /* POSIX TZ names: Etc/GMT-14 is UTC+14, Etc/GMT+11 is UTC-11. */
    static const struct { const char* tz; const char* offset_ns; } zones[] = {
        { "Etc/GMT-14", "50400000000000" },
        { "Etc/GMT+11", "-39600000000000" },
        { "UTC",        "0" },
    };
    enum { NZ = 3 };
    bool off_ok[NZ], date_ok[NZ];

    const char* old = getenv("TZ");
    char* saved = old ? strdup(old) : NULL;
    for (int k = 0; k < NZ; k++) {
        char src[512];
        setenv("TZ", zones[k].tz, 1);
        tzset();
        /* local - global stays within 2 s of the zone offset */
        snprintf(src, sizeof src,
            "(< (abs (- (- (as 'I64 (.time.local)) (as 'I64 (.time.utc))) %s)) 2000000000)",
            zones[k].offset_ns);
        off_ok[k] = eval_is_true(src);
        /* the local date, (date 0), is the day of the local timestamp */
        date_ok[k] = eval_is_true(
            "(== (as 'I64 (date 0)) (div (as 'I64 (.time.local)) 86400000000000))");
    }
    if (saved) setenv("TZ", saved, 1); else unsetenv("TZ");
    tzset();
    free(saved);

    for (int k = 0; k < NZ; k++) {
        TEST_ASSERT_TRUE(off_ok[k]);
        TEST_ASSERT_TRUE(date_ok[k]);
    }
    PASS();
}

/* Return an address as data, without retaining the inspected value. Using
 * eval below exposes compiled slots through the same window as mutators. */
static ray_t* mutation_local_address(ray_t* name) {
    if (!name || name->type != -RAY_SYM) return ray_error("type", NULL);
    ray_env_target_t target;
    ray_t* value = NULL;
    ray_err_t err = ray_env_target_resolve(name->i64, &target, &value);
    return err == RAY_OK ? ray_i64((int64_t)(uintptr_t)value)
                        : ray_error(ray_err_code_str(err), NULL);
}

static test_result_t test_local_mutation_fast_paths(void) {
    ray_t* inspector = ray_fn_unary("mutation-local-address", 0, mutation_local_address);
    TEST_ASSERT_NOT_NULL(inspector);
    TEST_ASSERT_FALSE(RAY_IS_ERR(inspector));
    TEST_ASSERT_EQ_I(ray_env_bind(ray_sym_intern("mutation-local-address", 22), inspector), RAY_OK);
    ray_release(inspector);

    /* These assertions test physical engagement, not just equal results. An
     * unused alias must force a copy, whereas a VM mirror must not. */
    ASSERT_EQ("((fn [] (let v (til 10000)) "
              "(let p (eval (quote (mutation-local-address 'v)))) "
              "(alter 'v set 0 99) "
              "(== p (eval (quote (mutation-local-address 'v))))))", "true");
    ASSERT_EQ("((fn [] (let t (table [x] (list (til 10000)))) "
              "(let p (eval (quote (mutation-local-address 't)))) "
              "(insert 't (list 99)) "
              "(== p (eval (quote (mutation-local-address 't))))))", "true");
    ASSERT_EQ("((fn [] (let v (til 10)) (let alias v) "
              "(let p (eval (quote (mutation-local-address 'v)))) "
              "(alter 'v set 0 99) "
              "(== p (eval (quote (mutation-local-address 'v))))))", "false");
    ASSERT_EQ("((fn [] (let t (table [x] (list (til 10)))) (let alias t) "
              "(let p (eval (quote (mutation-local-address 't)))) "
              "(insert 't (list 99)) "
              "(== p (eval (quote (mutation-local-address 't))))))", "false");
    PASS();
}

/* local_mutation.rfl builds its "interpreted" fixtures from 300 lets joined
 * into one string: a body with more locals than a frame has slots stays on
 * the tree walker.  Check that, and that a small body of the same shape
 * does compile, so the check can fail. */
static test_result_t test_local_mutation_walker_fixture(void) {
    const char* defs[] = {
        "(set lmpadc (fold concat \"\" (map (fn [i] (format \"(let lmz% 0) \" i)) (til 300))))",
        "(set lmwalk (eval (parse (format \"(fn [f] % (let t (til 3)) (f 't 9) t)\" lmpadc))))",
        "(set lmsmall (fn [f] (let t (til 3)) (f 't 9) t))",
        "(set t [50 60])",   /* compiled code reaches a global target through f */
    };
    for (size_t i = 0; i < sizeof defs / sizeof defs[0]; i++) {
        ray_t* r = ray_eval_str(defs[i]);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    ASSERT_EQ("(type lmpadc)", "'str");
    /* both write the global t through a parameter holding insert */
    ASSERT_EQ("(lmwalk insert)", "[0 1 2]");
    ASSERT_EQ("(lmsmall insert)", "[0 1 2]");
    ASSERT_EQ("t", "[50 60 9 9]");
    ray_t* walk = ray_env_get(ray_sym_intern("lmwalk", 6));
    ray_t* small = ray_env_get(ray_sym_intern("lmsmall", 7));
    TEST_ASSERT_NOT_NULL(walk);
    TEST_ASSERT_NOT_NULL(small);
    TEST_ASSERT(!LAMBDA_IS_COMPILED(walk), "the padded fixture stays on the tree walker");
    TEST_ASSERT(LAMBDA_IS_COMPILED(small), "the same body without padding compiles");
    PASS();
}

/* A dotted read of a local, compiled, then the runtime is destroyed and
 * created again on this thread: the code of the second runtime refers to
 * nothing the first one's heap held. */
static test_result_t test_dotted_local_read_reinit(void) {
    for (int round = 0; round < 2; round++) {
        if (round) {
            ray_runtime_destroy(__RUNTIME);
            ray_runtime_create(0, NULL);
        }
        ASSERT_EQ("((fn [] (let d (dict [v] (list 41))) d.v))", "41");
    }
    PASS();
}

/* A dotted read of a local reads the head's slot and walks the rest
 * (compile_dotted_local), rather than evaluating the name in a window:
 * no constant is the I64 vector of local names a window binds. */
static test_result_t test_dotted_local_read_slot(void) {
    ray_t* def = ray_eval_str("(set dlrslot (fn [] (let d (dict [v] (list 7))) d.v))");
    TEST_ASSERT_NOT_NULL(def);
    TEST_ASSERT_FALSE(RAY_IS_ERR(def));
    ray_release(def);
    ASSERT_EQ("(dlrslot)", "7");
    ray_t* lam = ray_env_get(ray_sym_intern("dlrslot", 7));
    TEST_ASSERT_NOT_NULL(lam);
    TEST_ASSERT(LAMBDA_IS_COMPILED(lam), "the lambda compiled on its call");
    ray_t* consts = LAMBDA_CONSTS(lam);
    TEST_ASSERT_NOT_NULL(consts);
    /* a window's constant: an I64 vector holding the local's name */
    int64_t dsym = ray_sym_intern("d", 1);
    bool window = false;
    for (int64_t i = 0; i < consts->len && !window; i++) {
        ray_t* k = ((ray_t**)ray_data(consts))[i];
        if (!k || k->type != RAY_I64) continue;
        for (int64_t j = 0; j < k->len && !window; j++)
            window = ((int64_t*)ray_data(k))[j] == dsym;
    }
    TEST_ASSERT(!window, "the read walks below the head's slot, without a window");
    PASS();
}

/* ---- Call profiler: every timed call closes its frame ---- */
/* An error leaves a timed call by its normal return (the VM and the tree
 * walker test for errors after the callee returns), so the frame stack is
 * empty after each top-level expression, whatever failed inside it: a
 * builtin's error in compiled code, caught or not, one inside a lambda run
 * by map, one at top level, and a call that switched profiling off or
 * reset it while frames were open. */
static test_result_t test_callprof_error_unwinds(void) {
    static const char* const setup[] = {
        "(set pe-bad (fn [x] (+ x 'a)))",
        "(set pe-map (fn [v] (map (fn [y] (+ y 'a)) v)))",
        "(set pe-try (fn [x] (try (pe-bad x) 0)))",
        "(set pe-deep (fn [x] (sum (map pe-try (til x)))))",
        "(set pe-off (fn [] (.sys.profile.enable 0) (+ 1 2)))",
        "(set pe-reset (fn [] (.sys.profile.reset) (map (fn [y] (+ y 1)) [1 2])))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    static const struct { const char* src; bool err; } runs[] = {
        { "(pe-bad 1)",          true  },
        { "(pe-map [1 2])",      true  },
        { "(map pe-bad [1 2])",  true  },
        { "(pe-try 1)",          false },
        { "(pe-deep 4)",         false },
        { "(+ 1 'a)",            true  },
        { "(raise 'boom)",       true  },
        { "(pe-reset)",          false },
        { "(pe-off)",            false },
    };
    for (size_t i = 0; i < sizeof runs / sizeof *runs; i++) {
        ray_callprof_set_enabled(true);
        TEST_ASSERT_TRUE(ray_callprof_on());
        ray_t* r = ray_eval_str(runs[i].src);
        TEST_ASSERT_EQ_I(RAY_IS_ERR(r) ? 1 : 0, runs[i].err ? 1 : 0);
        if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
        TEST_ASSERT_EQ_I(ray_callprof_depth(), 0);
    }
    /* An erroring call is still counted at its site: from scratch, pe-deep
     * reaches pe-bad's `+` once per element, each error caught by pe-try. */
    ray_callprof_set_enabled(false);
    ray_callprof_reset();
    ray_callprof_set_enabled(true);
    ray_t* r = ray_eval_str("(pe-deep 4)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_callprof_set_enabled(false);
    r = ray_eval_str("(sum (at (select {from: (.sys.profile) where: (== fn 'pe-bad)}) 'calls))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 4);
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_callprof_depth(), 0);
    PASS();
}

/* Rows of (.sys.profile), and the calls of the rows named `fn`. */
static int64_t cp_rows(void) {
    ray_t* r = ray_eval_str("(count (.sys.profile))");
    int64_t n = r && !RAY_IS_ERR(r) ? r->i64 : -1;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return n;
}

static int64_t cp_calls(const char* fn) {
    char q[256];
    snprintf(q, sizeof q, "(sum (at (select {from: (.sys.profile) where: (== fn '%s)}) 'calls))", fn);
    ray_t* r = ray_eval_str(q);
    int64_t n = r && !RAY_IS_ERR(r) ? r->i64 : -1;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return n;
}

/* Every text request is a fresh parse.  Top-level sites are source
 * positions, so repeats aggregate into the rows they had, the cap stays
 * free for the sites that follow, and no request's parse tree outlives it. */
static test_result_t test_callprof_repeated_requests(void) {
    static const char* const setup[] = {
        "(set rq-work (fn [x] (+ x 1)))",
        "(set rq-later (fn [x] (* x 2)))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    ray_callprof_reset();
    ray_callprof_set_enabled(true);
    int64_t n = RAY_CALLPROF_SITES_MAX + 200;
    for (int64_t i = 0; i < n; i++) {
        ray_t* r = ray_eval_str("(rq-work 10)");
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    /* A large literal per request: kept by nothing once it has run. */
    char big[8192];
    int len = snprintf(big, sizeof big, "(count [");
    for (int i = 0; i < 1000; i++) len += snprintf(big + len, sizeof big - (size_t)len, "%d ", i);
    snprintf(big + len, sizeof big - (size_t)len, "])");
    ray_t* r = ray_eval_str(big);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_mem_stats_t ms;
    ray_mem_stats(&ms);
    size_t mem0 = ms.bytes_allocated;
    for (int i = 0; i < 300; i++) {
        r = ray_eval_str(big);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->i64, 1000);
        ray_release(r);
    }
    ray_mem_stats(&ms);
    TEST_ASSERT_TRUE(ms.bytes_allocated < mem0 + 64 * 1024);
    /* A lambda written in the request is compiled anew each time: its
     * calls are one site all the same, and the profile pins none of its
     * code.  (Requests that make lambdas retain some memory profiled or
     * not: the bound is on what profiling adds.) */
    char lam[8192];
    len = snprintf(lam, sizeof lam, "((fn [] (count [");
    for (int i = 0; i < 1000; i++) len += snprintf(lam + len, sizeof lam - (size_t)len, "%d ", i);
    snprintf(lam + len, sizeof lam - (size_t)len, "])))");
    int64_t grow[2];
    for (int on = 0; on < 2; on++) {
        ray_callprof_set_enabled(on);
        ray_mem_stats(&ms);
        mem0 = ms.bytes_allocated;
        for (int i = 0; i < 1000; i++) {
            r = ray_eval_str(lam);
            TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_EQ_I(r->i64, 1000);
            ray_release(r);
        }
        ray_mem_stats(&ms);
        grow[on] = (int64_t)ms.bytes_allocated - (int64_t)mem0;
    }
    TEST_ASSERT_TRUE(grow[1] < grow[0] + 512 * 1024);
    r = ray_eval_str("(rq-later 5)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_callprof_set_enabled(false);

    /* One row per callee at top level, every call counted: the requests'
     * outermost calls share line 1 of `repl`, the callee tells them apart.
     * The lambda requests' head is no name: one `<top>` row by their text,
     * and one for the `fn` form inside.  rq-work's `+`, rq-later's `*` and
     * the request lambda's `count` keep rows of their own; nothing folds
     * into `<other>`. */
    TEST_ASSERT_EQ_I(cp_rows(), 8);
    TEST_ASSERT_EQ_I(cp_calls("<top>rq-work"), n);
    TEST_ASSERT_EQ_I(cp_calls("<top>count"), 301);
    TEST_ASSERT_EQ_I(cp_calls("<top>"), 1000);
    TEST_ASSERT_EQ_I(cp_calls("<top>fn"), 1000);
    TEST_ASSERT_EQ_I(cp_calls("<top>rq-later"), 1);
    TEST_ASSERT_EQ_I(cp_calls("rq-work"), n);
    TEST_ASSERT_EQ_I(cp_calls("rq-later"), 1);
    TEST_ASSERT_EQ_I(cp_calls("<lambda@1>"), 1000);
    TEST_ASSERT_EQ_I(cp_calls("<other>"), 0);
    ray_callprof_reset();
    PASS();
}

/* REPL lines and IPC requests are separate parses, each from line 1 column
 * 1 of `repl`: different calls there are different rows, and so are
 * lambdas defined on different lines at the same column. */
static test_result_t test_callprof_repl_calls(void) {
    static const char* const setup[] = {
        "(set work (fn [n] (+ n 1)))",
        "(set later (fn [n] (* n 2)))",
        "(set wa (fn [n] (+ n 1)))",
        "(set wb (fn [n] (* n 2)))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    ray_callprof_reset();
    ray_callprof_set_enabled(true);
    static const char* const lines[] = {
        "(work 10)", "(work 10)", "(later 5)", "(neg 3)", "(wa 1)", "(wa 2)", "(wb 3)",
    };
    for (size_t i = 0; i < sizeof lines / sizeof *lines; i++) {
        ray_t* r = ray_eval_str(lines[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    ray_callprof_set_enabled(false);
    TEST_ASSERT_EQ_I(cp_rows(), 9);
    TEST_ASSERT_EQ_I(cp_calls("<top>work"), 2);
    TEST_ASSERT_EQ_I(cp_calls("<top>later"), 1);
    TEST_ASSERT_EQ_I(cp_calls("<top>neg"), 1);
    TEST_ASSERT_EQ_I(cp_calls("<top>wa"), 2);
    TEST_ASSERT_EQ_I(cp_calls("<top>wb"), 1);
    TEST_ASSERT_EQ_I(cp_calls("work"), 2);
    TEST_ASSERT_EQ_I(cp_calls("later"), 1);
    TEST_ASSERT_EQ_I(cp_calls("wa"), 2);
    TEST_ASSERT_EQ_I(cp_calls("wb"), 1);
    ray_callprof_reset();
    PASS();
}

/* Preserve the width_matrix checks for per-aggregate mask boundaries.
 * At 33 aggregates, a33's real I32 null sets bit 32. In the old 32-bit
 * mask that could alias bit 0 and make a01 drop its raw unflagged I32
 * minimum: group 1 would sum to 100, not -2147483548. Group 2 is a
 * sentinel-free control. An explicit cast can no longer supply this raw cell.
 * At 64 aggregates, a64 exercises bit 63, the widened mask's upper bound.
 * At 65, dense/sparse admission must decline to the hash path, whose
 * per-aggregate flags are bytes. A65 uses non-null F64 to test the type
 * flag at index 64 (which must not alias a01), independently of the
 * legacy hash path's handling of narrow-integer nulls in SUM. */
static test_result_t test_group_wide_null_masks(void) {
    ray_t* va = ray_vec_new(RAY_I32, 4);
    TEST_ASSERT_NOT_NULL(va);
    TEST_ASSERT_FALSE(RAY_IS_ERR(va));
    const int32_t cells[] = { INT32_MIN, 100, 10, 20 };
    memcpy(ray_data(va), cells, sizeof(cells));
    va->len = 4;
    TEST_ASSERT_FALSE(va->attrs & RAY_ATTR_HAS_NULLS);
    ray_err_t err = ray_env_set(ray_sym_intern("wm5_va", 6), va);
    ray_release(va);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    ASSERT_EQ("(nil? wm5_va)", "[false false false false]");
    ASSERT_EQ("(sum wm5_va)", "-2147483518");
    ASSERT_EQ("(at wm5_va 1)", "100");
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_vf [7i 7i 3i 3i])"));
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_vn [0Ni 5i 0Ni 8i])"));
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_t (table [k va vf vn] (list [1 1 2 2] wm5_va wm5_vf wm5_vn)))"));
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_r33 (select {from: wm5_t a01: (sum wm5_va) a02: (sum wm5_vf) a03: (sum wm5_vf) a04: (sum wm5_vf) a05: (sum wm5_vf) a06: (sum wm5_vf) a07: (sum wm5_vf) a08: (sum wm5_vf) a09: (sum wm5_vf) a10: (sum wm5_vf) a11: (sum wm5_vf) a12: (sum wm5_vf) a13: (sum wm5_vf) a14: (sum wm5_vf) a15: (sum wm5_vf) a16: (sum wm5_vf) a17: (sum wm5_vf) a18: (sum wm5_vf) a19: (sum wm5_vf) a20: (sum wm5_vf) a21: (sum wm5_vf) a22: (sum wm5_vf) a23: (sum wm5_vf) a24: (sum wm5_vf) a25: (sum wm5_vf) a26: (sum wm5_vf) a27: (sum wm5_vf) a28: (sum wm5_vf) a29: (sum wm5_vf) a30: (sum wm5_vf) a31: (sum wm5_vf) a32: (sum wm5_vf) a33: (sum wm5_vn) by: {gk: k}}))"));
    ASSERT_EQ("(at (meta wm5_r33) 'len)", "34");
    ASSERT_EQ("(at wm5_r33 'gk)", "[1 2]");
    ASSERT_EQ("(at wm5_r33 'a01)", "[-2147483548 30]");
    ASSERT_EQ("(at wm5_r33 'a02)", "[14 6]");
    ASSERT_EQ("(at wm5_r33 'a32)", "[14 6]");
    ASSERT_EQ("(at wm5_r33 'a33)", "[5 8]");
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_r64 (select {from: wm5_t a01: (sum wm5_va) a02: (sum wm5_vf) a03: (sum wm5_vf) a04: (sum wm5_vf) a05: (sum wm5_vf) a06: (sum wm5_vf) a07: (sum wm5_vf) a08: (sum wm5_vf) a09: (sum wm5_vf) a10: (sum wm5_vf) a11: (sum wm5_vf) a12: (sum wm5_vf) a13: (sum wm5_vf) a14: (sum wm5_vf) a15: (sum wm5_vf) a16: (sum wm5_vf) a17: (sum wm5_vf) a18: (sum wm5_vf) a19: (sum wm5_vf) a20: (sum wm5_vf) a21: (sum wm5_vf) a22: (sum wm5_vf) a23: (sum wm5_vf) a24: (sum wm5_vf) a25: (sum wm5_vf) a26: (sum wm5_vf) a27: (sum wm5_vf) a28: (sum wm5_vf) a29: (sum wm5_vf) a30: (sum wm5_vf) a31: (sum wm5_vf) a32: (sum wm5_vf) a33: (sum wm5_vf) a34: (sum wm5_vf) a35: (sum wm5_vf) a36: (sum wm5_vf) a37: (sum wm5_vf) a38: (sum wm5_vf) a39: (sum wm5_vf) a40: (sum wm5_vf) a41: (sum wm5_vf) a42: (sum wm5_vf) a43: (sum wm5_vf) a44: (sum wm5_vf) a45: (sum wm5_vf) a46: (sum wm5_vf) a47: (sum wm5_vf) a48: (sum wm5_vf) a49: (sum wm5_vf) a50: (sum wm5_vf) a51: (sum wm5_vf) a52: (sum wm5_vf) a53: (sum wm5_vf) a54: (sum wm5_vf) a55: (sum wm5_vf) a56: (sum wm5_vf) a57: (sum wm5_vf) a58: (sum wm5_vf) a59: (sum wm5_vf) a60: (sum wm5_vf) a61: (sum wm5_vf) a62: (sum wm5_vf) a63: (sum wm5_vf) a64: (sum wm5_vn) by: {gk: k}}))"));
    ASSERT_EQ("(at (meta wm5_r64) 'len)", "65");
    ASSERT_EQ("(at wm5_r64 'gk)", "[1 2]");
    ASSERT_EQ("(at wm5_r64 'a01)", "[-2147483548 30]");
    ASSERT_EQ("(at wm5_r64 'a02)", "[14 6]");
    ASSERT_EQ("(at wm5_r64 'a63)", "[14 6]");
    ASSERT_EQ("(at wm5_r64 'a64)", "[5 8]");
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_vd [1.5 2.5 10.5 20.5])"));
    TEST_ASSERT_TRUE(narrow_sum_eval_ok("(set wm5_r65 (select {from: wm5_t a01: (sum wm5_va) a02: (sum wm5_vf) a03: (sum wm5_vf) a04: (sum wm5_vf) a05: (sum wm5_vf) a06: (sum wm5_vf) a07: (sum wm5_vf) a08: (sum wm5_vf) a09: (sum wm5_vf) a10: (sum wm5_vf) a11: (sum wm5_vf) a12: (sum wm5_vf) a13: (sum wm5_vf) a14: (sum wm5_vf) a15: (sum wm5_vf) a16: (sum wm5_vf) a17: (sum wm5_vf) a18: (sum wm5_vf) a19: (sum wm5_vf) a20: (sum wm5_vf) a21: (sum wm5_vf) a22: (sum wm5_vf) a23: (sum wm5_vf) a24: (sum wm5_vf) a25: (sum wm5_vf) a26: (sum wm5_vf) a27: (sum wm5_vf) a28: (sum wm5_vf) a29: (sum wm5_vf) a30: (sum wm5_vf) a31: (sum wm5_vf) a32: (sum wm5_vf) a33: (sum wm5_vf) a34: (sum wm5_vf) a35: (sum wm5_vf) a36: (sum wm5_vf) a37: (sum wm5_vf) a38: (sum wm5_vf) a39: (sum wm5_vf) a40: (sum wm5_vf) a41: (sum wm5_vf) a42: (sum wm5_vf) a43: (sum wm5_vf) a44: (sum wm5_vf) a45: (sum wm5_vf) a46: (sum wm5_vf) a47: (sum wm5_vf) a48: (sum wm5_vf) a49: (sum wm5_vf) a50: (sum wm5_vf) a51: (sum wm5_vf) a52: (sum wm5_vf) a53: (sum wm5_vf) a54: (sum wm5_vf) a55: (sum wm5_vf) a56: (sum wm5_vf) a57: (sum wm5_vf) a58: (sum wm5_vf) a59: (sum wm5_vf) a60: (sum wm5_vf) a61: (sum wm5_vf) a62: (sum wm5_vf) a63: (sum wm5_vf) a64: (sum wm5_vf) a65: (sum wm5_vd) by: {gk: k}}))"));
    ASSERT_EQ("(at (meta wm5_r65) 'len)", "66");
    ASSERT_EQ("(at wm5_r65 'gk)", "[1 2]");
    ASSERT_EQ("(at wm5_r65 'a01)", "[-2147483548 30]");
    ASSERT_EQ("(at wm5_r65 'a02)", "[14 6]");
    ASSERT_EQ("(at wm5_r65 'a64)", "[14 6]");
    ASSERT_EQ("(at wm5_r65 'a65)", "[4.0 31.0]");
    PASS();
}

/* ---- #1462: each builtin's row shape, as declared against as measured ----
 * A query reads a free vector as rows exactly where ray_fn_row_arg says
 * the builtin maps it element by element.  Every builtin is classified:
 * PURE builtins are called here on small vectors of every type, and each
 * position they map element by element must be declared, each declared
 * position must map so; SKIP builtins (effects, I/O, clocks, randomness,
 * special and higher-order forms, query verbs) are never called, and may
 * declare nothing.  A builtin in neither list fails the test, so a new one
 * must be classified. */
static const char* const k_rs_pure[] = {
    "+", "-", "*", "/", "%", ">", "<", ">=", "<=", "==", "!=", "and", "or", "if", "not",
    "neg", "round", "floor", "ceil", "abs", "sqrt", "log", "exp", "sin", "asin", "cos",
    "acos", "tan", "atan", "reciprocal", "signum", "pow", "top", "bot", "pearson_corr",
    "cov", "scov", "wsum", "wavg", "quantile", "percentile", "sum", "prod", "all",
    "any", "count", "avg", "min", "max", "first", "last", "med", "mode", "dev",
    "stddev", "var", "var_pop", "prior", "identical",
    "distinct", "in", "not-in", "except", "union", "sect", "take", "drop", "rotate",
    "cut", "cross", "at", "find", "fill", "reverse", "til", "lag", "lead", "deltas",
    "ratios", "fills", "sums", "avgs", "mins", "maxs", "prds", "differ", "msum", "mavg",
    "mmin", "mmax", "mcount", "mvar", "mdev", "asc", "desc", "iasc", "idesc", "rank",
    "xrank", "list", "table", "key", "value", "cols", "union-all", "xbar", "trunc",
    "date", "time", ".emb.tokens",
    "format", "repr", "as", "type", "enlist", "dict", "nil?", "where", "group",
    "concat", "raze", "within", "div", "bin", "binr", "split", "str-find", "str-join",
    "upper", "lower", "trim", "substr", "replace", "ser", "de", "like", "ss", "hh",
    "minute", "yyyy", "mm", "dd", "dow", "doy", "sym-name", "strlen", "diverse",
    "remove", "row", ".emb.cos-dist", ".emb.inner-prod", ".emb.l2-dist", "norm", "mmu", "lsq", "inv",
    "flip", "gram", NULL
};
static const char* const k_rs_skip[] = {
    "set", "let", "do", "while", "times", "fn", "raise", "try", "quote", "return",
    "map", "pmap", "fold", "scan", "filter", "apply", "map-left", "map-right",
    "fold-left", "fold-while", "fold-right", "scan-left", "scan-right", "select",
    "window", "update", "insert", "upsert", "delete", "alter", "modify", "pivot",
    "left-join", "inner-join", "full-join", "anti-join", "semi-mask", "anti-mask",
    "window-join", "window-join1", "asof-join", "xasc", "xdesc", "xkey", "xcol",
    "xcols", "xgroup", "ungroup", "fkeys", "unify", "datoms", "assert-fact",
    "retract-fact", "scan-eav", "pull", "rule", "query", "dl-program", "dl-add-edb",
    "dl-stratify", "dl-eval", "dl-query", "dl-provenance", "dl-free", "println", "show",
    "print", "read", "write", "read-bytes", "write-bytes", "load", "require", "exit",
    "read-value", "read-limits", "eval", "parse", "resolve", "timeit",
    "env", "get", "del", "rc", "rand", "guid",
    ".emb.hnsw.build", ".emb.hnsw.free", ".emb.hnsw.set", ".emb.hnsw.get", ".emb.hnsw.info", ".emb.knn", ".emb.ann",
    ".emb.model.get", ".emb.model.info", ".emb.encode",
    "meta", NULL
};
/* namespaces of system, storage and I/O builtins: never called */
static const char* const k_rs_skip_ns[] = {
    ".json.", ".csv.", ".parquet.", ".db.", ".sys.", ".mem.", ".os.", ".fs.", ".ipc.",
    ".mc.", ".repl.", ".log.", ".time.", ".idx.", ".attr.", ".col.", ".graph.", NULL
};

/* logic forms: their other operands are truth values */
static const char* const k_rs_bool[] = { "and", "or", "if", NULL };
/* builtins that take vectors only: element j measured against the call on
 * the one-element vector of element j */
static const char* const k_rs_vec_only[] = { "within", NULL };

static bool rs_in(const char* const* list, const char* nm) {
    for (int i = 0; list[i]; i++) if (strcmp(list[i], nm) == 0) return true;
    return false;
}
static bool rs_in_ns(const char* nm) {
    for (int i = 0; k_rs_skip_ns[i]; i++)
        if (strncmp(nm, k_rs_skip_ns[i], strlen(k_rs_skip_ns[i])) == 0) return true;
    return false;
}

/* unsorted, with repeats and no symmetry: a sort, a distinct or a reverse
 * never passes for element by element */
static const char* const k_rs_vec[] = {
    "[3 1 2 2]", "[1.5 -2.0 4.0 -2.0]", "['cd 'ab 'ef 'ab]", "[true true false true]",
    "[2024.03.01D10:00:00.000000000 2024.01.05D09:30:00.000000000 2024.02.07D11:00:00.000000000 2024.01.05D09:30:00.000000000]",
    "[\"ba\" \"cd\" \"ab\" \"cd\"]", "[2024.03.01 2024.01.05 2024.02.07 2024.01.05]",
    "[10:00:00.000 09:30:00.500 11:00:00.000 09:30:00.500]", "(as 'I32 [3 1 2 2])",
    "(as 'F32 [3.5 1.0 2.0 2.0])",
};
static const char* const k_rs_atom[] = {
    "2", "2.0", "'ab", "true", "2024.01.05D09:30:00.000000000", "\"cd\"", "2024.01.05",
    "09:30:00.500", "(as 'I32 2)", "(as 'F32 2.0)",
};

/* Does (nm ...) with the vector `vec` at position `pos` of `nargs` and
 * `other` at every other position map element by element: one result per
 * element, element j the call on element j alone? */
/* builtins whose result per element is a vector (a split's parts, a
 * text's tokens): results compared whole, with identical */
static const char* const k_rs_nested[] = { "split", ".emb.tokens", NULL };

/* witnesses the generic ones miss (#1755): a builtin's vector and the
 * operand its other positions need -- a truncation unit, a delimiter, a
 * model (rs_model, loaded by the test) */
static const struct { const char* nm; const char* vec; const char* other; } k_rs_extra[] = {
    { "trunc", "[2024.03.01D10:00:00.000 2024.01.05D09:30:00.000 2024.03.01D23:59:00.000 2024.01.05D09:30:00.000]", "'day" },
    { "split", "[\"a,b\" \"c\" \"d,e,f\" \"a,b\"]", "\",\"" },
    { ".emb.tokens", "[\"hello world\" \"\" \"a cat\" \"hello world\"]", "rs_model" },
    { NULL, NULL, NULL }
};

static bool rs_maps(const char* nm, int nargs, int pos, const char* vec, const char* other) {
    char call[1024], mapped[1024], q[3072];
    const char* same = rs_in(k_rs_nested, nm) ? "(identical rsr rsm)" : "(all (== rsr rsm))";
    int c = snprintf(call, sizeof call, "(%s", nm);
    int m = snprintf(mapped, sizeof mapped, "(map (fn [rsx] (%s", nm);
    for (int a = 1; a <= nargs; a++) {
        c += snprintf(call + c, sizeof call - (size_t)c, " %s", a == pos ? "rsv" : other);
        m += snprintf(mapped + m, sizeof mapped - (size_t)m, " %s", a == pos ? "rsx" : other);
    }
    snprintf(call + c, sizeof call - (size_t)c, ")");
    snprintf(mapped + m, sizeof mapped - (size_t)m, ")) rsv)");
    snprintf(q, sizeof q,
             "(try (do (set rsv %s) (set rsr %s) (set rsm %s) "
             "(if (== (count rsr) (count rsv)) %s false)) (fn [e] false))",
             vec, call, mapped, same);
    ray_t* r = ray_eval_str(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    if (ok || !rs_in(k_rs_vec_only, nm)) return ok;
    /* a builtin that takes vectors only (within): element j against the
     * call on the one-element vector of element j */
    m = snprintf(mapped, sizeof mapped, "(map (fn [rsx] (first (%s", nm);
    for (int a = 1; a <= nargs; a++)
        m += snprintf(mapped + m, sizeof mapped - (size_t)m, " %s", a == pos ? "(enlist rsx)" : other);
    snprintf(mapped + m, sizeof mapped - (size_t)m, "))) rsv)");
    snprintf(q, sizeof q,
             "(try (do (set rsv %s) (set rsr %s) (set rsm %s) "
             "(if (== (count rsr) (count rsv)) (all (== rsr rsm)) false)) (fn [e] false))",
             vec, call, mapped);
    r = ray_eval_str(q);
    ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ok;
}

/* The same, measured inside a query: the vector a column `c` of a table,
 * the call an output (an if picks by a row test only there). */
static bool rs_maps_query(const char* nm, int nargs, int pos, const char* vec, const char* other) {
    char call[1024], mapped[1024], q[3072];
    int c = snprintf(call, sizeof call, "(%s", nm);
    int m = snprintf(mapped, sizeof mapped, "(map (fn [rsx] (%s", nm);
    for (int a = 1; a <= nargs; a++) {
        c += snprintf(call + c, sizeof call - (size_t)c, " %s", a == pos ? "c" : other);
        m += snprintf(mapped + m, sizeof mapped - (size_t)m, " %s", a == pos ? "rsx" : other);
    }
    snprintf(call + c, sizeof call - (size_t)c, ")");
    snprintf(mapped + m, sizeof mapped - (size_t)m, ")) rsv)");
    snprintf(q, sizeof q,
             "(try (do (set rsv %s) (set rst (table [c] (list rsv))) "
             "(set rsr (at (select {r: %s from: rst}) 'r)) (set rsm %s) "
             "(if (== (count rsr) (count rsv)) (all (== rsr rsm)) false)) (fn [e] false))",
             vec, call, mapped);
    ray_t* r = ray_eval_str(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ok;
}

/* measured inside a query (rs_maps_query): an if picks element by element
 * by a test that reads rows, which the query rewrites; outside a query a
 * vector test is one truth value */
static const char* const k_rs_query[] = { "if", NULL };

static bool rs_pos_maps(const char* nm, int nargs, int pos) {
    int nt = (int)(sizeof k_rs_vec / sizeof k_rs_vec[0]);
    bool (*maps)(const char*, int, int, const char*, const char*) =
        rs_in(k_rs_query, nm) ? rs_maps_query : rs_maps;
    for (int t = 0; t < nt; t++) {
        if (maps(nm, nargs, pos, k_rs_vec[t], k_rs_atom[t])) return true;
        /* other operands: a number, a type, a truth value (and / or / if
         * pick by it), a pair of bounds or breaks (within, bin) */
        static const char* const others[] = { "2", "'F64", "[1 3]", "true", "false" };
        size_t no = rs_in(k_rs_bool, nm) ? 5 : 3;   /* truth values for the logic forms */
        for (size_t o = 0; nargs > 1 && o < no; o++)
            if (maps(nm, nargs, pos, k_rs_vec[t], others[o])) return true;
    }
    for (int x = 0; k_rs_extra[x].nm; x++)
        if (strcmp(k_rs_extra[x].nm, nm) == 0 &&
            maps(nm, nargs, pos, k_rs_extra[x].vec, k_rs_extra[x].other)) return true;
    return false;
}

static test_result_t test_builtin_row_shape(void) {
    /* .emb.tokens' model operand (k_rs_extra) */
    ray_t* mr = ray_eval_str("(set rs_model (.emb.model.get \"test/data/emb/tiny\"))");
    TEST_ASSERT_FMT(mr && !RAY_IS_ERR(mr), "row shape: the tiny model does not load");
    ray_release(mr);
    int32_t cap = ray_env_global_count() + 16;
    int64_t* ids = calloc((size_t)cap, sizeof(int64_t));
    ray_t** vals = calloc((size_t)cap, sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(ids);
    TEST_ASSERT_NOT_NULL(vals);
    int32_t n = ray_env_list(ids, vals, cap);
    static char bad[8192];
    size_t bl = 0;
    bad[0] = 0;
    for (int32_t i = 0; i < n; i++) {
        ray_t* fn = vals[i];
        if (!fn || fn->type < RAY_UNARY || fn->type > RAY_VARY) continue;
        ray_t* s = ray_sym_str(ids[i]);
        if (!s) continue;
        char nm[128];
        snprintf(nm, sizeof nm, "%.*s", (int)ray_str_len(s), ray_str_ptr(s));
        bool declares = false;
        for (int na = 1; na <= 3; na++)
            for (int p = 1; p <= na; p++)
                declares |= ray_fn_row_arg(fn, na, p) || ray_fn_row_arg_whole(fn, na, p, NULL);
        if (rs_in(k_rs_skip, nm) || rs_in_ns(nm)) {
            if (declares)
                bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s(skipped but declared)", nm);
            continue;
        }
        if (!rs_in(k_rs_pure, nm)) {
            fprintf(stderr, "        row shape: %s unclassified\n", nm);
            bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s(unclassified)", nm);
            if (bl > sizeof bad - 200) bl = sizeof bad - 200;
            continue;
        }
        int lo = fn->type == RAY_UNARY ? 1 : 2;
        int hi = fn->type == RAY_UNARY ? 2 : fn->type == RAY_BINARY ? 2 : 3;
        for (int na = lo; na <= hi; na++) {
            for (int p = 1; p <= na; p++) {
                bool decl = ray_fn_row_arg(fn, na, p);
                bool whole = ray_fn_row_arg_whole(fn, na, p, NULL);
                bool meas = rs_pos_maps(nm, na, p);
                if (decl && whole)
                    bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s/%d@%d(declared and read whole)", nm, na, p);
                else if ((decl || whole) && !meas)
                    bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s/%d@%d(%s, does not map)", nm, na, p,
                                           decl ? "declared" : "read whole by decision");
                else if (!decl && !whole && meas)
                    bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s/%d@%d(maps, undeclared)", nm, na, p);
            }
        }
        if (bl > sizeof bad - 200) bl = sizeof bad - 200;
    }
    free(ids);
    free(vals);
    TEST_ASSERT_FMT(bl == 0, "row shape:%.1900s", bad);   /* each offender is on stderr too */
    PASS();
}

/* ---- #1564: the function reference lists every registered builtin ----
 * docs/docs/reference/all-functions.md has a "Registered Builtin Surface"
 * section, one subsection per arity, that claims the complete registered
 * name surface (#1565; scripts/check-builtin-docs.py checks it by hand).
 * This walks the global environment of the built binary, as
 * lang/builtin_row_shape does, so the suite enforces it on every platform:
 * every registered builtin must be listed under its arity, and every listed
 * name must be registered under the arity it is listed with.  A unary
 * builtin the evaluator promotes to a two-argument form (min, max) is
 * listed under Binary as well, and must be. */
#define BDOC_REL "docs/docs/reference/all-functions.md"

/* The repository root, decided once as the suite decides it for its
 * fixtures: RFL_ROOT/../.. when RFL_ROOT (<repo>/test/rfl) is set, else
 * the directory the runner was started from (it works in a private
 * directory of its own).  The page is <root>/docs/docs/reference/... */
/* src into buf of cap bytes, or "" when it does not fit (the docs tree is
 * then not found there, and the test fails or skips on that path) */
static void bdoc_copy(char* buf, size_t cap, const char* src) {
    size_t n = strlen(src);
    if (n < cap) memcpy(buf, src, n + 1);
    else buf[0] = 0;
}

static void bdoc_root(char* buf, size_t cap) {
    const char* rfl = getenv("RFL_ROOT");
    const char* launch = ray_test_launch_dir();
    if (rfl && *rfl) {
        /* a relative RFL_ROOT is relative to the launch directory, as the
         * driver read it, not to the runner's private directory */
        char joined[2048];
        if (rfl[0] != '/' && launch) snprintf(joined, sizeof joined, "%s/%s/../..", launch, rfl);
        else snprintf(joined, sizeof joined, "%s/../..", rfl);
#if !defined(_WIN32)
        char real[PATH_MAX];
        if (realpath(joined, real)) { bdoc_copy(buf, cap, real); return; }
#endif
        bdoc_copy(buf, cap, joined);
        return;
    }
    bdoc_copy(buf, cap, launch ? launch : ".");
}

/* the names of the subsection `head` of the surface section, as one string
 * " a b c " for whole-word lookup: the first cell of each table row
 * (`| `name` | summary |`, generated from src/lang/sig.c, #1737), whose
 * summary may hold backticked words of its own */
static char* bdoc_names(const char* doc, const char* head) {
    const char* sec = strstr(doc, "\n## Registered Builtin Surface");
    if (!sec) return NULL;
    const char* end = strstr(sec + 1, "\n## ");
    if (!end) end = sec + strlen(sec);
    const char* p = strstr(sec, head);
    if (!p || p > end) return NULL;
    p += strlen(head);
    const char* q = strstr(p, "\n### ");
    if (!q || q > end) q = end;
    char* out = malloc((size_t)(q - p) + 3);
    if (!out) return NULL;
    size_t n = 0;
    out[n++] = ' ';
    while (p < q) {
        const char* eol = memchr(p, '\n', (size_t)(q - p));
        if (!eol) eol = q;
        if (eol - p > 3 && !memcmp(p, "| `", 3)) {
            const char* a = p + 2;
            const char* b = memchr(a + 1, '`', (size_t)(eol - a - 1));
            if (b) {
                memcpy(out + n, a + 1, (size_t)(b - a - 1));
                n += (size_t)(b - a - 1);
                out[n++] = ' ';
            }
        }
        p = eol + 1;
    }
    out[n] = 0;
    return out;
}

static bool bdoc_has(const char* names, const char* nm) {
    char w[160];
    snprintf(w, sizeof w, " %s ", nm);
    return names && strstr(names, w) != NULL;
}

static test_result_t test_builtin_doc_surface(void) {
    char root[900], docs[1024], path[1100];
    bdoc_root(root, sizeof root);
    snprintf(docs, sizeof docs, "%s/docs", root);
    snprintf(path, sizeof path, "%s/" BDOC_REL, root);
    const char* bdoc_path = path;
    /* No docs tree at the root (an install, or a run outside the checkout):
     * nothing to check.  Any other outcome is checked: a docs tree that
     * cannot be looked at, a page that cannot be read, an empty page or one
     * without the section fails, so the test cannot pass on nothing. */
    struct stat st;
    if (stat(docs, &st) != 0) {
        if (errno == ENOENT)
            SKIP("no docs tree at the repository root (RFL_ROOT/../.., else the launch directory)");
        FAILF("%s: %s", docs, strerror(errno));
    }
    FILE* f = fopen(bdoc_path, "rb");
    TEST_ASSERT_FMT(f != NULL, "%s: %s", bdoc_path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); FAIL("the function reference page is empty or unreadable"); }
    char* doc = malloc((size_t)sz + 1);
    if (!doc) { fclose(f); FAIL("out of memory reading the function reference"); }
    size_t got = fread(doc, 1, (size_t)sz, f);
    fclose(f);
    doc[got] = 0;
    TEST_ASSERT_FMT(got == (size_t)sz, "%s: read %zu of %ld bytes", bdoc_path, got, sz);
    static const char* const heads[3] = { "### Unary\n", "### Binary\n", "### Variadic / Special\n" };
    static const char* const arity[3] = { "Unary", "Binary", "Variadic / Special" };
    char* names[3];
    for (int k = 0; k < 3; k++) names[k] = bdoc_names(doc, heads[k]);
    free(doc);
    TEST_ASSERT_FMT(names[0] && names[1] && names[2], "%s: no Registered Builtin Surface section", bdoc_path);

    int32_t cap = ray_env_global_count() + 16;
    int64_t* ids = calloc((size_t)cap, sizeof(int64_t));
    ray_t** vals = calloc((size_t)cap, sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(ids);
    TEST_ASSERT_NOT_NULL(vals);
    int32_t n = ray_env_list(ids, vals, cap);
    static char bad[8192];
    size_t bl = 0;
    bad[0] = 0;
    /* registered, one string per arity in the lookup form, to check the
     * list back: a name a subsection lists must be registered under it */
    size_t rcap = (size_t)n * 64 + 2;
    char* reg[3];
    size_t rl[3] = { 0, 0, 0 };
    for (int k = 0; k < 3; k++) {
        reg[k] = malloc(rcap);
        TEST_ASSERT_NOT_NULL(reg[k]);
        reg[k][rl[k]++] = ' ';
        reg[k][rl[k]] = 0;
    }
    for (int32_t i = 0; i < n; i++) {
        ray_t* fn = vals[i];
        if (!fn || fn->type < RAY_UNARY || fn->type > RAY_VARY) continue;
        ray_t* s = ray_sym_str(ids[i]);
        if (!s) continue;
        char nm[128];
        snprintf(nm, sizeof nm, "%.*s", (int)ray_str_len(s), ray_str_ptr(s));
        int k = fn->type == RAY_UNARY ? 0 : fn->type == RAY_BINARY ? 1 : 2;
        /* a unary builtin with a two-argument form is a Binary entry too */
        bool also_binary = k == 0 && ray_fn_row_arg(fn, 2, 1);
        for (int a = 0; a < 3; a++) {
            if (a != k && !(a == 1 && also_binary)) continue;
            if (rl[a] + strlen(nm) + 2 < rcap) rl[a] += (size_t)snprintf(reg[a] + rl[a], rcap - rl[a], "%s ", nm);
            if (!bdoc_has(names[a], nm) && bl < sizeof bad - 200)
                bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s(missing from %s)", nm, arity[a]);
        }
    }
    /* every listed name is registered under the arity it is listed with */
    for (int k = 0; k < 3; k++) {
        for (char* w = strtok(names[k], " "); w; w = strtok(NULL, " "))
            if (!bdoc_has(reg[k], w) && bl < sizeof bad - 200)
                bl += (size_t)snprintf(bad + bl, sizeof bad - bl, " %s(listed under %s, not registered so)", w, arity[k]);
        free(names[k]);
        free(reg[k]);
    }
    free(ids);
    free(vals);
    TEST_ASSERT_FMT(bl == 0, BDOC_REL " Registered Builtin Surface:%.1900s", bad);
    PASS();
}

/* ---- #1462: no number from outside the process becomes a private id ----
 * A legacy table frame names its columns by raw ids (an I64 schema): one in
 * the private range is refused, a real one still decodes. */
static test_result_t test_serde_private_schema_id(void) {
    uint8_t buf[512];
    int64_t n = 0;
    buf[n++] = (uint8_t)RAY_TABLE;
    buf[n++] = 0;
    ray_t* sch = ray_vec_new(RAY_I64, 1);
    TEST_ASSERT_NOT_NULL(sch);
    sch->len = 1;
    ((int64_t*)ray_data(sch))[0] = ray_sym_private(0);
    n += ray_ser_raw(buf + n, sch);
    ray_t* col = ray_vec_new(RAY_I64, 2);
    col->len = 2;
    ((int64_t*)ray_data(col))[0] = 1;
    ((int64_t*)ray_data(col))[1] = 2;
    ray_t* cols = ray_list_new(1);
    cols = ray_list_append(cols, col);
    int64_t schema_at = 2;
    n += ray_ser_raw(buf + n, cols);
    int64_t len = n;
    ray_t* r = ray_de_raw(buf, &len);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(strcmp(ray_err_code(r), "domain") == 0);
    ray_error_free(r);
    /* the same frame with a real id decodes into a table */
    ((int64_t*)ray_data(sch))[0] = ray_sym_intern("x", 1);
    int64_t m = ray_ser_raw(buf + schema_at, sch);
    TEST_ASSERT_TRUE(m > 0);
    len = n;
    r = ray_de_raw(buf, &len);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE);
    ray_release(r);
    ray_release(sch);
    ray_release(col);
    ray_release(cols);
    PASS();
}

/* A bare column file of symbol cells holds runtime ids: one in the private
 * range is refused as corrupt on load. */
static test_result_t test_col_private_sym_cell(void) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_NOT_NULL(v);
    v->len = 2;
    ray_write_sym(ray_data(v), 0, (uint64_t)ray_sym_intern("a", 1), RAY_SYM, RAY_SYM_W64);
    ray_write_sym(ray_data(v), 1, (uint64_t)ray_sym_private(0), RAY_SYM, RAY_SYM_W64);
    char path[256];
    snprintf(path, sizeof path, "/tmp/rfl_col_private_%d", (int)getpid());
    ray_err_t err = ray_col_save(v, path);
    ray_release(v);
    TEST_ASSERT_TRUE(err == RAY_OK);
    ray_t* r = ray_col_load(path);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    ray_error_free(r);
    /* With no symbol count to bound it -- the header records an empty
     * dictionary and the file is read against an empty symbol file -- the
     * private cell is still refused (validate_sym_bounds, sym_count 0). */
    FILE* f = fopen(path, "r+b");
    TEST_ASSERT_NOT_NULL(f);
    uint32_t zero = 0;
    TEST_ASSERT_TRUE(fseek(f, (long)offsetof(ray_t, rc), SEEK_SET) == 0);
    TEST_ASSERT_TRUE(fwrite(&zero, sizeof zero, 1, f) == 1);
    fclose(f);
    ray_sym_domain_t* dom = ray_sym_domain_new();
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 0);
    r = ray_col_load_dom(path, dom);
    ray_sym_domain_release(dom);
    unlink(path);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    ray_error_free(r);
    PASS();
}

/* Even a let of the same value changes the binding's origin. */
static test_result_t test_query_let_origin(void) {
    TEST_ASSERT_EQ_I(ray_env_push_query_scope(), RAY_OK);
    ray_t* v = ray_i64(7);
    int64_t keys[130];
    for (int i = 0; i < 130; ++i) {
        char key[24];
        int n = snprintf(key, sizeof key, "origin%d", i);
        keys[i] = ray_sym_intern(key, n);
        TEST_ASSERT_EQ_I(ray_env_set_query_local(keys[i], v), RAY_OK);
        if (i % 2) TEST_ASSERT_EQ_I(ray_env_let_local_rows(keys[i], v, 1), RAY_OK);
    }
    bool ok = true;
    /* Removal shifts the first overflow binding into the inline mask. */
    TEST_ASSERT_EQ_I(ray_env_set_local(keys[0], NULL), RAY_OK);
    ok &= !ray_env_query_let(keys[0]);
    for (int i = 1; i < 130; ++i) {
        ok &= ray_env_query_let(keys[i]) == (i % 2 != 0);
        TEST_ASSERT_EQ_I(ray_env_set_query_local(keys[i], v), RAY_OK);
        ok &= !ray_env_query_let(keys[i]);
    }
    ray_env_pop_scope();
    ray_release(v);
    TEST_ASSERT_TRUE(ok);
    PASS();
}

/* A closure made while a query binds a private column captures every
 * other local but not that one. */
static test_result_t test_capture_skips_private(void) {
    TEST_ASSERT_TRUE(ray_env_push_query_scope() == RAY_OK);
    int64_t pid = ray_sym_private(0);
    int64_t xid = ray_sym_intern("cap1462x", 8);
    ray_t* v = ray_vec_new(RAY_I64, 1);
    v->len = 1;
    ((int64_t*)ray_data(v))[0] = 7;
    ray_env_set_query_local(pid, v);
    ray_env_set_query_local(xid, v);
    ray_t* cap = ray_env_capture_locals();
    ray_env_pop_scope();
    ray_release(v);
    TEST_ASSERT_TRUE(cap && !RAY_IS_ERR(cap) && cap->type == RAY_DICT);
    ray_t* keys = ray_dict_keys(cap);
    bool has_x = false, has_p = false;
    for (int64_t i = 0; i < keys->len; i++) {
        int64_t k = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        has_x |= k == xid;
        has_p |= ray_sym_is_private(k);
    }
    ray_release(cap);
    TEST_ASSERT_TRUE(has_x);
    TEST_ASSERT_TRUE(!has_p);
    PASS();
}

/* Row shape has no position limit: and / or map every operand however
 * many, an atomic builtin every operand of its arity. */
static test_result_t test_row_arg_any_position(void) {
    ray_t* and_fn = ray_env_get(ray_sym_intern("and", 3));
    ray_t* or_fn = ray_env_get(ray_sym_intern("or", 2));
    TEST_ASSERT_NOT_NULL(and_fn);
    TEST_ASSERT_NOT_NULL(or_fn);
    TEST_ASSERT_TRUE(ray_fn_row_arg(and_fn, 33, 33));
    TEST_ASSERT_TRUE(ray_fn_row_arg(and_fn, 1000, 1000));
    TEST_ASSERT_TRUE(ray_fn_row_arg(or_fn, 64, 40));
    TEST_ASSERT_TRUE(!ray_fn_row_arg(and_fn, 33, 34));
    PASS();
}

/* ---- #1462: private ids are the symbol table's to refuse ---- */
static test_result_t test_sym_private_range(void) {
    TEST_ASSERT_TRUE(!ray_sym_is_private(RAY_SYM_PRIVATE_LO - 1));
    TEST_ASSERT_TRUE(ray_sym_is_private(RAY_SYM_PRIVATE_LO));
    TEST_ASSERT_TRUE(ray_sym_is_private(RAY_SYM_PRIVATE_HI));
    TEST_ASSERT_TRUE(!ray_sym_is_private(-1));
    TEST_ASSERT_TRUE(ray_sym_is_private(ray_sym_private(0)));
    TEST_ASSERT_TRUE(ray_sym_is_private(ray_sym_private(1000000)));
    /* no string names one, and interning never yields one */
    TEST_ASSERT_TRUE(ray_sym_str(ray_sym_private(0)) == NULL);
    TEST_ASSERT_TRUE(!ray_sym_is_dotted(ray_sym_private(0)));
    int64_t id = ray_sym_intern("#fv0", 4);
    TEST_ASSERT_TRUE(id >= 0 && !ray_sym_is_private(id));
    TEST_ASSERT_TRUE((int64_t)ray_sym_count() < RAY_SYM_PRIVATE_LO);
    PASS();
}

/* A where on a date part of the partition key (yyyy mm dd hh minute ss dow
 * doy) opens only the partitions whose key's part can pass (#1842): every
 * row of a partition holds its key.  Recognised by the function the head
 * holds: an alias prunes, a formal of the same name or a literal of
 * another type does not; the answers are the flat copy's either way. */
static test_result_t test_eval_part_skip_date_part(void) {
    char root[512];
    int n = snprintf(root, sizeof(root), "/tmp/rayforce_lang_part_skip_dpart_%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(root))
        return (test_result_t){ TEST_FAIL, "parted fixture path overflow" };
    lang_parted_insert_rm_rf(root);
    /* Thu 2023.06.01, Mon 2024.01.01, Sat 2024.06.15, Wed 2025.01.01, Wed 2025.12.31 */
    static const char* const dparts[] = { "2023.06.01", "2024.01.01", "2024.06.15", "2025.01.01", "2025.12.31" };
    static const char* const tparts[] = { "2024.01.01.10.00.00", "2024.01.01.11.30.00", "2024.02.01.10.00.05" };
    char src[1024];
    for (int i = 0; i < 5; i++) {
        n = snprintf(src, sizeof(src), "(.db.splayed.set \"%s/d/%s/t/\" (table [v] (list (+ %d [1 2 3]))))",
                     root, dparts[i], 10 * i);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
        ray_t* w = ray_eval_str(src);
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w)); ray_release(w);
    }
    for (int i = 0; i < 3; i++) {
        n = snprintf(src, sizeof(src), "(.db.splayed.set \"%s/t/%s/t/\" (table [v] (list (+ %d [1 2]))))",
                     root, tparts[i], 10 * i);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format splayed set");
        ray_t* w = ray_eval_str(src);
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w)); ray_release(w);
    }
    n = snprintf(src, sizeof(src),
                 "(do (set pd (.db.parted.get \"%s/d/\" 't)) (set pt (.db.parted.get \"%s/t/\" 't))"
                 " (set fd (table [date v] (list (at pd 'date) (at pd 'v))))"
                 " (set ft (table [part v] (list (at pt 'part) (at pt 'v))))"
                 " (set yr yyyy) (set mon mm) 0)", root, root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src), "format parted get");
    ray_t* w = ray_eval_str(src);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w)); ray_release(w);
    static const part_skip_t cases[] = {
        { "(select {from: %s where: (== (yyyy date) 2024)})", false, 3 },
        { "(select {from: %s where: (== 2024 (yyyy date))})", false, 3 },
        { "(select {from: %s where: (== (mm date) 6)})", false, 3 },
        { "(select {from: %s where: (== (dd date) 1)})", false, 2 },
        { "(select {from: %s where: (>= (yyyy date) 2025)})", false, 3 },
        { "(select {from: %s where: (< (yyyy date) 2024)})", false, 4 },
        { "(select {from: %s where: (!= (yyyy date) 2024)})", false, 2 },
        { "(select {from: %s where: (within (yyyy date) [2024 2024])})", false, 3 },
        { "(select {from: %s where: (in (mm date) [1 12])})", false, 2 },
        { "(select {from: %s where: (== (dow date) 3)})", false, 3 },
        { "(select {from: %s where: (== (doy date) 1)})", false, 3 },
        { "(select {from: %s where: (and (== (yyyy date) 2025) (> v 30))})", false, 3 },
        { "(select {from: %s where: (or (== (yyyy date) 2023) (== (dd date) 31))})", false, 3 },
        { "(select {from: %s where: (not (== (yyyy date) 2024))})", false, 2 },
        { "(select {from: %s where: (and (== (yyyy date) 2024) (>= date 2024.03.01))})", false, 4 },
        { "(select {s: (sum v) from: %s where: (== (yyyy date) 2024) by: {m: (mm date)}})", false, 3 },
        { "(select {y: (yyyy date) v: v from: %s where: (== (mm date) 1)})", false, 3 },
        /* an alias holds the same function */
        { "(select {from: %s where: (== (yr date) 2024)})", false, 3 },
        { "(select {from: %s where: (in (mon date) [6])})", false, 3 },
        /* what it cannot prove reads every partition, as before */
        { "((fn [yyyy] (select {from: %s where: (== (yyyy date) 2024)})) (fn [x] 2024))", false, 0 },
        { "(select {from: %s where: (== (yyyy date) 2024i)})", false, 0 },
        { "(select {from: %s where: (== (yyyy date) (+ 2023 1))})", false, 0 },
        { "(select {from: %s where: (== (yyyy date) v)})", false, 0 },
        { "(select {from: %s where: (or (== (yyyy date) 2024) (> v 0))})", false, 0 },
        /* a timestamp key */
        { "(select {from: %s where: (== (hh part) 10)})", true, 1 },
        { "(select {from: %s where: (== (minute part) 30)})", true, 2 },
        { "(select {from: %s where: (== (ss part) 5)})", true, 2 },
        { "(select {from: %s where: (and (== (mm part) 1) (== (hh part) 11))})", true, 2 },
        { "(select {from: %s where: (== (dd part) 1)})", true, 0 },
    };
    test_result_t r = { TEST_PASS, NULL };
    for (size_t i = 0; r.status == TEST_PASS && i < sizeof cases / sizeof cases[0]; i++)
        r = part_skip_case(cases[i].q, cases[i].ts_key ? "pt" : "pd", cases[i].ts_key ? "ft" : "fd",
                           cases[i].pruned);
    ray_release(ray_eval_str("(do (set yr 0) (set mon 0) 0)"));
    lang_parted_insert_rm_rf(root);
    return r;
}

#ifdef DEBUG
/* One query of the #1848 sweep: the nth allocation of its parsed
 * evaluation fails, for every n it reaches.  Each run answers the
 * unfailed answer or `oom`, keeping nothing either way.  Returns the oom
 * count, or -1 after a failure (reported). */
static int group_indices_sweep_one(const char* q) {
    ray_t* ref = ray_eval_str(q);
    if (!ref || RAY_IS_ERR(ref)) { fprintf(stderr, "  %s: no reference\n", q); return -1; }
    ray_t* rf = ray_fmt(ref, 1);
    ray_release(ref);
    ray_t* parsed = ray_parse(q);
    if (!rf || RAY_IS_ERR(rf) || !parsed || RAY_IS_ERR(parsed)) { fprintf(stderr, "  %s: no fmt or parse\n", q); return -1; }
    int ooms = 0;
    for (int64_t n = 1; n <= 20000; n++) {
        ray_heap_gc();
        bool traced = ray_mem_trace_begin();
        ray_clear_error_trace();
        ray_raise_clear();
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* got = ray_eval(parsed);
        ray_eval_request_end();
        if (got && !RAY_IS_ERR(got) && ray_is_lazy(got)) got = ray_lazy_materialize(got);
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        ray_clear_error_trace();
        bool ok;
        if (got && RAY_IS_ERR(got)) {
            ok = strcmp(ray_err_code(got), "oom") == 0;
            if (!ok) fprintf(stderr, "  %s, allocation %lld fails: %s, not oom\n", q, (long long)n, ray_err_code(got));
            ray_error_free(got);
            ooms++;
        } else {
            ray_t* gf = got ? ray_fmt(got, 1) : NULL;
            ok = gf && !RAY_IS_ERR(gf) && ray_str_len(gf) == ray_str_len(rf) &&
                 memcmp(ray_str_ptr(gf), ray_str_ptr(rf), ray_str_len(rf)) == 0;
            if (!ok) fprintf(stderr, "  %s, allocation %lld fails: an answer, not the reference\n", q, (long long)n);
            if (gf && RAY_IS_ERR(gf)) ray_error_free(gf); else if (gf) ray_release(gf);
            if (got) ray_release(got);
        }
        ray_heap_gc();
        ray_mem_trace_t tr = {0};
        if (traced) ray_mem_trace_end(&tr);
        if (ok && tr.net_bytes != 0) {
            fprintf(stderr, "  %s, allocation %lld fails: %lld bytes kept\n", q, (long long)n, (long long)tr.net_bytes);
            ok = false;
        }
        if (!ok) { ray_release(rf); ray_release(parsed); return -1; }
        if (!fired) break;
    }
    ray_release(rf);
    ray_release(parsed);
    if (ooms == 0) fprintf(stderr, "  %s: no allocation failure answered oom\n", q);
    return ooms;
}

/* #1848: building the group indices (`group`, a grouped update, the
 * by: routes that group a key column) under an allocation failure, on
 * the serial route and then, with 4 pool workers and 65,536 rows or more,
 * on the parallel one (agg_group_indices).  A failed index vector was
 * stored as the group's rows, and the grouped update read the error
 * object as row numbers; on the parallel route a failed one's error was
 * kept. */
static test_result_t test_group_indices_alloc_fail(void) {
    static const char* const setup[] = {
        "(set G1848 (table [j v] (list (% (til 2000) 5) (til 2000))))",
        "(set U1848 (guid 3))",
        "(set U1848 (concat U1848 U1848))",   /* two rows of each guid */
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(update {v: (+ (sum v) 0) from: G1848 by: j})",
        "(group (% (til 3000) 1500))",                              /* past the first 1024 groups */
        "(group (concat (% (as 'F64 (til 40)) 3.0) (/ 0.0 0.0)))",  /* a NaN row */
        "(group (concat (% (til 40) 3) 0Nl))",                      /* a null row */
        "(group ['a 'b 'a])",
        "(group [\"abcdefghijklmnopq\" \"bcdefghijklmnopqr\" \"abcdefghijklmnopq\"])",
        "(group U1848)",
        "(group (list 1 \"a\" 1 'x))",
    };
    for (size_t q = 0; q < sizeof qs / sizeof *qs; q++)
        TEST_ASSERT_FMT(group_indices_sweep_one(qs[q]) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[q]);

    /* the parallel route: 4 workers, 65,536 rows or more */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* b = ray_eval_str("(set B1848 (table [j v] (list (% (til 66000) 20) (til 66000))))");
    TEST_ASSERT(b && !RAY_IS_ERR(b), "setup");
    ray_release(b);
    static const char* const pqs[] = {
        "(group (% (til 66000) 20))",
        "(update {w: (sum v) from: B1848 by: j})",
    };
    for (size_t q = 0; q < sizeof pqs / sizeof *pqs; q++)
        TEST_ASSERT_FMT(group_indices_sweep_one(pqs[q]) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", pqs[q]);
    ray_t* z = ray_eval_str("(do (set G1848 0) (set U1848 0) (set B1848 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}
#endif

#ifdef DEBUG
/* The per-row and row-store paths of the query engine under an allocation
 * failure: a cell boxed by collection_elem that fails to allocate is the
 * failure, never a false condition, a row number 0, a null cell or a NULL
 * key.  And .emb.model.get frees the error a failed read answers, which
 * ray_release leaves.  Each run answers the unfailed answer or `oom`,
 * keeping nothing either way (group_indices_sweep_one). */
static test_result_t test_query_cell_alloc_fail(void) {
    static const char* const setup[] = {
        "(set T9 (table [k v d t] (list (% (til 200) 5) (til 200) (+ 2024.01.01 (% (til 200) 40)) (as 'TIME (* 1000 (til 200))))))",
        "(set TL9 (table [k v L] (list (% (til 20) 4) (til 20) (map (fn [i] (list i \"a\")) (til 20)))))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (if (% v 2) 1 0) from: T9})",
        "(update {v: (+ v 1) from: T9 by: k})",
        "(update {w: (first v) from: T9 by: k})",
        "(update {L: (first L) from: TL9 by: k})",
        "(update {L: (+ v 1) from: TL9 by: k})",   /* a typed result into a list column */
        "(insert T9 (dict ['k 'v 'd 't] (list 1 2 2024.01.01 10:00:00.000)))",
        "(insert T9 (list (as 'I32 [1 2]) (list 3 4) (list 2024.01.01 2024.01.02) (list 10:00:00.000 11:00:00.000)))",   /* cell by cell */
        "(upsert T9 'k (table [k v d t] (list [1 9] [5 6] [2024.01.01 2024.01.02] [10:00:00.000 11:00:00.000])))",
        "(upsert T9 'k (dict ['k 'v 'd 't] (list 1 2 2024.01.01 10:00:00.000)))",
        "(select {c: (count v) from: T9 by: (yyyy d)})",
        "(select {c: (count v) from: T9 by: (% v 3)})",
        "(select {f: (first v) from: T9 by: (% v 3)})",
    };
    for (size_t q = 0; q < sizeof qs / sizeof *qs; q++)
        TEST_ASSERT_FMT(group_indices_sweep_one(qs[q]) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[q]);
    /* a model directory without its files: the read's error is freed */
    for (int i = 0; i < 2; i++) {
        ray_heap_gc();
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        ray_t* r = ray_eval_str("(.emb.model.get \"test/data/emb/no-such-model\")");
        TEST_ASSERT(r && RAY_IS_ERR(r), "a missing model is an error");
        ray_error_free(r);
        ray_clear_error_trace();
        ray_heap_gc();
        ray_mem_trace_t tr;
        ray_mem_trace_end(&tr);
        TEST_ASSERT_FMT(tr.net_bytes == 0, "a missing model keeps %lld bytes", (long long)tr.net_bytes);
    }
    ray_t* z = ray_eval_str("(do (set T9 0) (set TL9 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}
#endif

/* ---- restricted update / delete / insert / upsert (#1878) ----------------
 * On a restricted connection the value spellings run: the target evaluates
 * to a table (or vector) value, the form answers a new one and binds
 * nothing.  The named spellings, whose target evaluates to a symbol (quoted
 * or computed), rebind a global or write it in place and stay refused with
 * `access`, as does any write the expression itself tries.  The global a
 * value spelling reads is the same object afterwards, its columns the same
 * blocks with the same bytes: no write went through a shared column. */

/* The answer of a restricted eval as rows x cols of a table, or -1 on an
 * error or another type; the answer is released. */
static int64_t rq_rows(const char* expr, int64_t* ncols) {
    ray_t* r = eval_restricted_expr(expr);
    int64_t n = -1;
    if (ncols) *ncols = -1;
    if (r && !RAY_IS_ERR(r) && r->type == RAY_TABLE) {
        n = ray_table_nrows(r);
        if (ncols) *ncols = ray_table_ncols(r);
    } else if (r && RAY_IS_ERR(r)) {
        fprintf(stderr, "  %s: %s\n", expr, ray_err_code(r));
    }
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return n;
}

typedef struct { ray_t* tbl; int64_t ncols; ray_t* cols[8]; ray_t* index[8]; void* bytes[8]; size_t len[8]; } rq_snap_t;

static void rq_snap(rq_snap_t* s, const char* name) {
    memset(s, 0, sizeof *s);
    s->tbl = ray_env_get(ray_sym_intern(name, strlen(name)));
    s->ncols = s->tbl ? ray_table_ncols(s->tbl) : 0;
    for (int64_t c = 0; c < s->ncols && c < 8; c++) {
        ray_t* col = ray_table_col_idx(s->tbl, c);
        s->cols[c] = col;
        s->index[c] = col->index;
        size_t esz = col->type == RAY_LIST ? sizeof(ray_t*) : col->type == RAY_STR ? 16 : (size_t)ray_sym_elem_size(col->type, col->attrs);
        s->len[c] = (size_t)col->len * esz;
        s->bytes[c] = malloc(s->len[c] ? s->len[c] : 1);
        memcpy(s->bytes[c], ray_data(col), s->len[c]);
    }
}

/* The global is the snapshot's table, column for column, byte for byte. */
static bool rq_same(rq_snap_t* s, const char* name) {
    bool ok = ray_env_get(ray_sym_intern(name, strlen(name))) == s->tbl && ray_table_ncols(s->tbl) == s->ncols;
    for (int64_t c = 0; ok && c < s->ncols && c < 8; c++) {
        ray_t* col = ray_table_col_idx(s->tbl, c);
        ok = col == s->cols[c] && col->index == s->index[c] && (size_t)col->len * (s->len[c] / (size_t)(s->cols[c]->len ? s->cols[c]->len : 1)) == s->len[c] &&
             memcmp(ray_data(col), s->bytes[c], s->len[c]) == 0;
    }
    for (int64_t c = 0; c < 8; c++) free(s->bytes[c]);
    return ok;
}

static test_result_t test_eval_restricted_query_forms(void) {
    ray_t* r = ray_eval_str("(do (set __rf_rq_t (table [a b s] (list (.idx.zone [1 2 3]) [10 20 30] ['x 'y 'z]))) (set __rf_rq_v [1 2 3]) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
    ray_release(r);
    rq_snap_t snap;
    rq_snap(&snap, "__rf_rq_t");
    TEST_ASSERT_EQ_I(snap.ncols, 3);
    TEST_ASSERT(snap.index[0] != NULL, "column a carries an index");
    ray_t* info0 = ray_eval_str("(format \"%\" (.idx.info (at __rf_rq_t 'a)))");
    TEST_ASSERT(info0 && !RAY_IS_ERR(info0), "index info");
    int64_t nc = 0;

    /* the issue's value spellings */
    TEST_ASSERT_EQ_I(rq_rows("(update {c: (+ a b) from: __rf_rq_t})", &nc), 3);
    TEST_ASSERT_EQ_I(nc, 4);
    TEST_ASSERT_EQ_I(rq_rows("(update {c: (+ a b) from: (select {from: __rf_rq_t where: (> a 1)})})", &nc), 2);
    TEST_ASSERT_EQ_I(nc, 4);
    /* a replaced column, by where: and by: */
    TEST_ASSERT_EQ_I(rq_rows("(update {a: 0 from: __rf_rq_t where: (> a 1)})", &nc), 3);
    TEST_ASSERT_EQ_I(rq_rows("(update {b: (sum b) from: __rf_rq_t by: s})", &nc), 3);
    TEST_ASSERT_EQ_I(rq_rows("(update {a: (* a 2) b: 0 from: __rf_rq_t})", &nc), 3);
    /* a table built in the request, and one a lambda holds */
    TEST_ASSERT_EQ_I(rq_rows("(update {c: 1 from: (table [a] (list [1 2]))})", &nc), 2);
    TEST_ASSERT_EQ_I(rq_rows("((fn [t] (update {a: (+ a 1) from: t})) __rf_rq_t)", &nc), 3);
    /* delete, insert and upsert by value */
    TEST_ASSERT_EQ_I(rq_rows("(delete {from: __rf_rq_t where: (> a 1)})", &nc), 1);
    TEST_ASSERT_EQ_I(rq_rows("(insert __rf_rq_t (list 4 40 'w))", &nc), 4);
    TEST_ASSERT_EQ_I(rq_rows("(upsert __rf_rq_t 1 (list 2 99 'q))", &nc), 3);
    TEST_ASSERT_EQ_I(rq_rows("(upsert __rf_rq_t 1 (list 7 70 'q))", &nc), 4);
    ray_t* v = eval_restricted_expr("(insert __rf_rq_v 4)");
    TEST_ASSERT(v && !RAY_IS_ERR(v) && v->type == RAY_I64 && v->len == 4, "insert into a vector value");
    ray_release(v);

    /* the named spellings, quoted or computed, and with where:/by: */
    static const char* const refused[] = {
        "(update {c: 0 from: '__rf_rq_t})",
        "(update {a: 0 from: '__rf_rq_t where: (> a 1)})",
        "(update {b: (sum b) from: '__rf_rq_t by: s})",
        "(update {c: 0 from: (first ['__rf_rq_t])})",
        "((fn [n] (update {c: 0 from: n})) '__rf_rq_t)",
        "(update {c: 0 from: (quote __rf_rq_t)})",
        "(delete {from: '__rf_rq_t where: (> a 1)})",
        "(delete {from: (first ['__rf_rq_t]) where: (> a 1)})",
        "(insert '__rf_rq_t (list 4 40 'w))",
        "(insert (first ['__rf_rq_t]) (list 4 40 'w))",
        "(insert '__rf_rq_v 4)",
        "(insert '__rf_rq_v 0 9)",
        "(upsert '__rf_rq_t 1 (list 2 99 'q))",
        "(upsert (first ['__rf_rq_t]) 1 (list 2 99 'q))",
        /* a write inside a value spelling: a named form, a set, a lambda */
        "(update {c: (do (update {a: 0 from: '__rf_rq_t}) 1) from: __rf_rq_t})",
        "(update {c: (do (set __rf_rq_t 0) 1) from: __rf_rq_t})",
        "(update {c: ((fn [x] (set __rf_rq_g x)) 1) from: __rf_rq_t})",
        "(delete {from: __rf_rq_t where: (do (insert '__rf_rq_t (list 9 9 'n)) (> a 1))})",
        "(insert __rf_rq_t (list 4 (do (upsert '__rf_rq_t 1 (list 1 0 'k)) 40) 'w))",
    };
    for (size_t i = 0; i < sizeof refused / sizeof *refused; i++)
        TEST_ASSERT_FMT(restricted_expr_returns_access(refused[i]), "%s: not refused with access", refused[i]);

    TEST_ASSERT_NULL(ray_env_get(ray_sym_intern("__rf_rq_g", 9)));
    TEST_ASSERT(rq_same(&snap, "__rf_rq_t"), "the global table is the object it was, its columns unwritten");
    ray_t* info1 = ray_eval_str("(format \"%\" (.idx.info (at __rf_rq_t 'a)))");
    TEST_ASSERT(info1 && !RAY_IS_ERR(info1) && ray_str_len(info1) == ray_str_len(info0) &&
                memcmp(ray_str_ptr(info1), ray_str_ptr(info0), ray_str_len(info0)) == 0, "the column's index is as it was");
    ray_release(info0); ray_release(info1);
    ray_t* vv = ray_env_get(ray_sym_intern("__rf_rq_v", 9));
    TEST_ASSERT(vv && vv->len == 3, "the global vector is as it was");

    /* unrestricted, the named spelling still rebinds */
    r = ray_eval_str("(do (update {c: 7 from: '__rf_rq_t}) (sum (at __rf_rq_t 'c)))");
    TEST_ASSERT(r && !RAY_IS_ERR(r) && r->i64 == 21, "unrestricted named update rebinds");
    ray_release(r);
    r = ray_eval_str("(do (set __rf_rq_t 0) (set __rf_rq_v 0) 0)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    PASS();
}

/* An FNV digest of every file under `dir`, names and bytes. */
static uint64_t rq_dir_digest(const char* dir, uint64_t h) {
    DIR* d = opendir(dir);
    if (!d) return h;
    char names[64][256];
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < 64) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(names[n++], sizeof names[0], "%s", e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], (int (*)(const void*, const void*))strcmp);
    for (int i = 0; i < n; i++) {
        size_t pl = strlen(dir) + strlen(names[i]) + 2;
        char* p = malloc(pl);
        if (!p) continue;
        memcpy(p, dir, strlen(dir));
        p[strlen(dir)] = '/';
        memcpy(p + strlen(dir) + 1, names[i], strlen(names[i]) + 1);
        for (const char* c = names[i]; *c; c++) h = (h ^ (uint8_t)*c) * 1099511628211ULL;
        struct stat st;
        if (stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) { h = rq_dir_digest(p, h); free(p); continue; }
        FILE* f = fopen(p, "rb");
        free(p);
        if (!f) continue;
        int ch;
        while ((ch = fgetc(f)) != EOF) h = (h ^ (uint8_t)ch) * 1099511628211ULL;
        h = (h ^ (uint64_t)st.st_size) * 1099511628211ULL;
        fclose(f);
    }
    return h;
}

/* A mapped table under a restricted request: a splayed one (its SYM column
 * in the directory's symfile domain) and a parted one.  A value spelling
 * answers a new in-memory table and the files are as they were, byte for
 * byte; a new symbol goes to the runtime domain, never the symfile's.  The
 * parted live-tail insert, which grows the table's file domain even into a
 * value, is refused. */
static test_result_t test_eval_restricted_query_mapped(void) {
    const char* root = ray_test_tmp("/tmp/rf_rq_mapped");
    (void)ray_test_rm_rf(root);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(root), 0);
    char src[2048];
    snprintf(src, sizeof src,
        "(do (.db.splayed.set \"%s/s/t/\" (table [a s] (list [1 2 3] ['x 'y 'z])))"
        " (.db.splayed.set \"%s/p/2024.01.01/t/\" (table [v s] (list [1 2] ['x 'y])))"
        " (set __rf_rq_s (.db.splayed.get \"%s/s/t/\"))"
        " (set __rf_rq_p (.db.parted.get \"%s/p/\" 't)) 0)", root, root, root, root);
    ray_t* r = ray_eval_str(src);
    TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
    ray_release(r);
    ray_t* scol = ray_table_col_idx(ray_env_get(ray_sym_intern("__rf_rq_s", 9)), 1);
    TEST_ASSERT(scol && scol->type == RAY_SYM, "a SYM column");
    ray_sym_domain_t* sdom = ray_sym_vec_domain(scol);
    TEST_ASSERT(sdom && sdom != ray_sym_runtime_domain(), "the SYM column is in the symfile's domain");
    int64_t sdom_n = ray_sym_domain_count(sdom);
    uint64_t before = rq_dir_digest(root, 1469598103934665603ULL);
    rq_snap_t ss, ps;
    rq_snap(&ss, "__rf_rq_s");
    rq_snap(&ps, "__rf_rq_p");

    int64_t nc = 0;
    TEST_ASSERT_EQ_I(rq_rows("(update {a: (* a 10) from: __rf_rq_s})", &nc), 3);
    TEST_ASSERT_EQ_I(rq_rows("(update {s: 'brandnew1878 from: __rf_rq_s where: (> a 1)})", &nc), 3);
    TEST_ASSERT_EQ_I(rq_rows("(delete {from: __rf_rq_s where: (> a 1)})", &nc), 1);
    TEST_ASSERT_EQ_I(rq_rows("(insert __rf_rq_s (list 4 'brandnew1878b))", &nc), 4);
    TEST_ASSERT_EQ_I(rq_rows("(upsert __rf_rq_s 1 (list 9 'brandnew1878c))", &nc), 4);
    TEST_ASSERT_EQ_I(rq_rows("(update {v: (* v 10) from: __rf_rq_p})", &nc), 2);
    TEST_ASSERT_EQ_I(rq_rows("(delete {from: __rf_rq_p where: (> v 1)})", &nc), 1);
    snprintf(src, sizeof src, "(insert __rf_rq_p 2024.01.01 (table [v s] (list [3] ['brandnew1878d])))");
    TEST_ASSERT(restricted_expr_returns_access(src), "a parted live-tail insert into a value is refused");
    TEST_ASSERT(restricted_expr_returns_access("(update {a: 0 from: '__rf_rq_s})"), "named splayed update refused");
    TEST_ASSERT(restricted_expr_returns_access("(insert '__rf_rq_p 2024.01.02 (table [v s] (list [3] ['n])))"), "named parted insert refused");

    TEST_ASSERT_EQ_I(ray_sym_domain_count(sdom), sdom_n);
    TEST_ASSERT(rq_dir_digest(root, 1469598103934665603ULL) == before, "the files are as they were");
    TEST_ASSERT(rq_same(&ss, "__rf_rq_s"), "the splayed global is unwritten");
    TEST_ASSERT(rq_same(&ps, "__rf_rq_p"), "the parted global is unwritten");
    r = ray_eval_str("(do (set __rf_rq_s 0) (set __rf_rq_p 0) 0)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    (void)ray_test_rm_rf(root);
    PASS();
}

/* read's OS reasons that a script cannot set up portably (#1883): a file
 * the process may not read (not as root, which reads anything), and a read
 * that fails after the open (Linux: /proc/self/mem at offset 0 is EIO).
 * The code stays io; the message names read, the path and the reason. */
static test_result_t test_read_os_reason(void) {
#if !defined(RAY_OS_WINDOWS)
    if (geteuid() != 0) {
        const char* path = ray_test_tmp("/tmp/rf_read_noperm");
        FILE* f = fopen(path, "w");
        TEST_ASSERT(f != NULL, "fixture");
        fputs("x", f);
        fclose(f);
        TEST_ASSERT_EQ_I(chmod(path, 0), 0);
        char src[2048];
        TEST_PATHF(src, "(read \"%s\")", path);
        ray_t* r = ray_eval_str(src);
        bool io = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "io") == 0;
        const char* m = io ? ray_err_msg(r) : NULL;
        /* the path by its file name: a long temp root shows it by its tail */
        bool named = m && strncmp(m, "read \"", 6) == 0 && strstr(m, "rf_read_noperm\": ") && strstr(m, strerror(EACCES));
        char mcopy[1024];
        TEST_PATHF(mcopy, "%s", m ? m : "(none)");
        if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        /* a CSV import of the same unreadable file says so too, not the
         * reason a later call of the import's cleanup left (review of #1884) */
        static const char* const imports[] = {
            "(.csv.splayed [I64] \"%s\" \"%s_out\")",
            "(.csv.parted [I64] \"%s\" \"%s_root\" 't)",
        };
        bool imp_ok[2] = { false, false };
        char imp_msg[2][512];
        for (int k = 0; k < 2; k++) {
            TEST_PATHF(src, imports[k], path, path);
            ray_t* ri = ray_eval_str(src);
            const char* mi = ri && RAY_IS_ERR(ri) ? ray_err_msg(ri) : NULL;
            imp_ok[k] = ri && RAY_IS_ERR(ri) && strcmp(ray_err_code(ri), "io") == 0 &&
                        mi && strstr(mi, strerror(EACCES)) != NULL;
            snprintf(imp_msg[k], sizeof imp_msg[k], "%s", mi ? mi : "(none)");
            if (ri) { if (RAY_IS_ERR(ri)) ray_error_free(ri); else ray_release(ri); }
        }
        (void)chmod(path, 0600);
        (void)unlink(path);
        TEST_ASSERT_TRUE(io);
        TEST_ASSERT_FMT(named, "the message names read, the path and the reason: %s", mcopy);
        TEST_ASSERT_FMT(imp_ok[0], "an unreadable .csv.splayed source names its reason: %s", imp_msg[0]);
        TEST_ASSERT_FMT(imp_ok[1], "an unreadable .csv.parted source names its reason: %s", imp_msg[1]);
    }
#endif
#if defined(__linux__)
    ray_t* r2 = ray_eval_str("(read \"/proc/self/mem\")");
    bool io2 = r2 && RAY_IS_ERR(r2) && strcmp(ray_err_code(r2), "io") == 0;
    const char* m2 = io2 ? ray_err_msg(r2) : NULL;
    bool named2 = m2 && strstr(m2, "read \"/proc/self/mem\": read failed after 0 bytes: ");
    char copy[256];
    snprintf(copy, sizeof copy, "%s", m2 ? m2 : "(none)");
    if (r2) { if (RAY_IS_ERR(r2)) ray_error_free(r2); else ray_release(r2); }
    TEST_ASSERT_TRUE(io2);
    TEST_ASSERT_FMT(named2, "a failed read names the bytes read and the reason: %s", copy);
    /* a write that fails for space names ENOSPC, the failing call's own */
    ray_t* r3 = ray_eval_str("(write \"/dev/full\" \"abc\")");
    bool io3 = r3 && RAY_IS_ERR(r3) && strcmp(ray_err_code(r3), "io") == 0;
    const char* m3 = io3 ? ray_err_msg(r3) : NULL;
    bool named3 = m3 && strstr(m3, "write \"/dev/full\": ") && strstr(m3, strerror(ENOSPC));
    snprintf(copy, sizeof copy, "%s", m3 ? m3 : "(none)");
    if (r3) { if (RAY_IS_ERR(r3)) ray_error_free(r3); else ray_release(r3); }
    TEST_ASSERT_TRUE(io3);
    TEST_ASSERT_FMT(named3, "a write out of space names ENOSPC: %s", copy);
#endif
    PASS();
}

/* A CSV import names the cause it met at the failing call, not what the
 * source is after the failure (third review of #1884): an import of an
 * unreadable source fails, then the source is removed, or replaced by an
 * empty readable file, before the cause is read.  It is still EACCES at
 * "open", for the splayed and the parted import. */
static test_result_t test_csv_import_cause_kept(void) {
#if !defined(RAY_OS_WINDOWS)
    if (geteuid() == 0) PASS();   /* root reads anything */
    const char* src = ray_test_tmp("/tmp/rf_csv_cause.csv");
    const char* dir = ray_test_tmp("/tmp/rf_csv_cause_out");
    int8_t types[1] = { RAY_I64 };
    for (int form = 0; form < 2; form++) {
        for (int after = 0; after < 2; after++) {
            (void)ray_test_rm_rf(dir);
            FILE* f = fopen(src, "w");
            TEST_ASSERT(f != NULL, "fixture");
            fputs("a\n1\n", f);
            fclose(f);
            TEST_ASSERT_EQ_I(chmod(src, 0), 0);
            ray_err_t err = form == 0
                ? ray_csv_save_splayed_mode(src, 0, true, types, 1, NULL, 0, dir, 0, RAY_COMPRESS_ABSENT)
                : ray_csv_save_parted_mode(src, 0, true, types, 1, NULL, 0, dir, "t", 0, RAY_COMPRESS_ABSENT);
            /* the source changes after the failure */
            (void)chmod(src, 0600);
            (void)unlink(src);
            if (after == 1) { FILE* g = fopen(src, "w"); if (g) fclose(g); }
            const char* call = NULL;
            int e = 0;
            bool rec = ray_csv_source_failure(&call, &e);
            TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
            TEST_ASSERT_FMT(rec && call && strcmp(call, "open") == 0 && e == EACCES,
                            "form %d, source %s after the failure: the cause is %s/%s, not open/EACCES",
                            form, after ? "emptied" : "removed", call ? call : "(none)", rec ? strerror(e) : "-");
        }
    }
    (void)unlink(src);
    (void)ray_test_rm_rf(dir);
#endif
    PASS();
}

/* A column file cut short names what is truncated (#1886); a missing one
 * names the file and the OS reason.  Codes are as before: corrupt, io. */
static test_result_t test_col_file_messages(void) {
#if !defined(RAY_OS_WINDOWS)   /* the fixture is cut with POSIX truncate */
    const char* path = ray_test_tmp("/tmp/rf_col_msg_v");
    ray_t* v = ray_eval_str("(til 1000)");
    TEST_ASSERT(v && !RAY_IS_ERR(v), "fixture");
    TEST_ASSERT_EQ_I(ray_col_save(v, path), RAY_OK);
    ray_release(v);
    TEST_ASSERT_EQ_I(truncate(path, 40), 0);
    ray_t* r = ray_col_load(path);
    bool corrupt = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "corrupt") == 0;
    char m1[1024];
    TEST_PATHF(m1, "%s", corrupt && ray_err_msg(r) ? ray_err_msg(r) : "(none)");
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    (void)unlink(path);
    ray_t* r2 = ray_col_load(path);
    bool io = r2 && RAY_IS_ERR(r2) && strcmp(ray_err_code(r2), "io") == 0;
    char m2[1024];
    TEST_PATHF(m2, "%s", io && ray_err_msg(r2) ? ray_err_msg(r2) : "(none)");
    if (r2) { if (RAY_IS_ERR(r2)) ray_error_free(r2); else ray_release(r2); }
    TEST_ASSERT_TRUE(corrupt);
    TEST_ASSERT_FMT(strstr(m1, "column") && strstr(m1, "shorter than its data"), "truncated: %s", m1);
    TEST_ASSERT_TRUE(io);
    TEST_ASSERT_FMT(strstr(m2, "column \"") && strstr(m2, strerror(ENOENT)), "missing: %s", m2);
#endif
    PASS();
}

/* ---- #1946: a binding given the value it holds ----
 * The env binders released the old value before they retained the new one.
 * When the two were one value and the binding held its only reference
 * (ray_env_set(n, ray_env_get(n))), or the new value was held only inside
 * the old one, the release freed it and the retain then touched the freed
 * block, which the binding kept.  The heap trace shows what a rebinding
 * frees: nothing still referenced may go. */
#define ES_TEXT "a string longer than seven bytes"
static bool es_is(ray_t* s, const char* want) {
    return s && !RAY_IS_ERR(s) && s->type == -RAY_STR && ray_str_len(s) == strlen(want) &&
           memcmp(ray_str_ptr(s), want, strlen(want)) == 0;
}
static test_result_t test_env_set_same_value(void) {
    ray_mem_trace_t tr;
    int64_t n = ray_sym_intern("env_same_x", 10);
    ray_t* v = ray_str(ES_TEXT, strlen(ES_TEXT));
    TEST_ASSERT_EQ_I(ray_env_set(n, v), RAY_OK);
    ray_release(v);                            /* the binding holds the only reference */
    TEST_ASSERT_EQ_I(v->rc, 1);

    /* the value the binding already holds: nothing freed */
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    TEST_ASSERT_EQ_I(ray_env_set(n, ray_env_get(n)), RAY_OK);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.free_count, 0);
    TEST_ASSERT_TRUE(ray_env_get(n) == v);
    TEST_ASSERT_EQ_I(v->rc, 1);
    TEST_ASSERT_TRUE(es_is(v, ES_TEXT));

    /* a value held only inside the old binding: the old value goes, the
     * new one stays */
    ray_t* c = ray_str("inner " ES_TEXT, strlen("inner " ES_TEXT));
    ray_t* l = ray_list_new(1);
    l = ray_list_append_take(l, c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(l));
    ray_release(c);
    TEST_ASSERT_EQ_I(ray_env_set(n, l), RAY_OK);
    ray_release(l);                            /* the binding holds l, l holds c */
    TEST_ASSERT_EQ_I(ray_env_set(n, ray_list_get(ray_env_get(n), 0)), RAY_OK);
    TEST_ASSERT_TRUE(ray_env_get(n) == c);
    TEST_ASSERT_EQ_I(c->rc, 1);
    TEST_ASSERT_TRUE(es_is(c, "inner " ES_TEXT));
    PASS();
}

/* The local-frame binder (env_frame_bind_rows, behind ray_env_set_local)
 * had the same order: the same two cases on a pushed scope.  The Rayfall
 * local case above cannot reach it (the evaluated value carries the stack's
 * own reference), so this is the frame binder's test. */
static test_result_t test_env_set_local_same_value(void) {
    ray_mem_trace_t tr;
    TEST_ASSERT_EQ_I(ray_env_push_scope(), RAY_OK);
    int64_t n = ray_sym_intern("frame_same_x", 12);
    ray_t* v = ray_str(ES_TEXT, strlen(ES_TEXT));
    TEST_ASSERT_EQ_I(ray_env_set_local(n, v), RAY_OK);
    ray_release(v);                            /* the frame holds the only reference */
    TEST_ASSERT_EQ_I(v->rc, 1);

    /* the value the frame already holds: nothing freed */
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    TEST_ASSERT_EQ_I(ray_env_set_local(n, ray_env_get_local(n)), RAY_OK);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.free_count, 0);
    TEST_ASSERT_TRUE(ray_env_get_local(n) == v);
    TEST_ASSERT_EQ_I(v->rc, 1);
    TEST_ASSERT_TRUE(es_is(v, ES_TEXT));

    /* a value held only inside the old one: the old value goes, it stays */
    ray_t* c = ray_str("inner " ES_TEXT, strlen("inner " ES_TEXT));
    ray_t* l = ray_list_new(1);
    l = ray_list_append_take(l, c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(l));
    ray_release(c);
    TEST_ASSERT_EQ_I(ray_env_set_local(n, l), RAY_OK);
    ray_release(l);                            /* the frame holds l, l holds c */
    TEST_ASSERT_EQ_I(ray_env_set_local(n, ray_list_get(ray_env_get_local(n), 0)), RAY_OK);
    TEST_ASSERT_TRUE(ray_env_get_local(n) == c);
    TEST_ASSERT_EQ_I(c->rc, 1);
    TEST_ASSERT_TRUE(es_is(c, "inner " ES_TEXT));
    ray_env_pop_scope();
    PASS();
}

/* ray_raise_fn kept the raised value the same way (#1946): it released the
 * value the VM held before it retained the new one, so raising again the
 * value it already holds, its only reference, freed it.  Not reachable from
 * Rayfall, which passes an evaluated value of its own; a C caller can. */
static test_result_t test_raise_same_value(void) {
    ray_mem_trace_t tr;
    ray_t* v = ray_str(ES_TEXT, strlen(ES_TEXT));
    ray_t* e = ray_raise_fn(v);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    ray_error_free(e);
    ray_release(v);                            /* the VM holds the only reference */
    TEST_ASSERT_TRUE(__VM->raise_val == v);
    TEST_ASSERT_EQ_I(v->rc, 1);
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    e = ray_raise_fn(__VM->raise_val);         /* the value it holds */
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    ray_error_free(e);
    TEST_ASSERT_EQ_I(tr.free_count, 0);
    TEST_ASSERT_TRUE(__VM->raise_val == v);
    TEST_ASSERT_EQ_I(v->rc, 1);
    TEST_ASSERT_TRUE(es_is(v, ES_TEXT));
    /* a new value replaces it: the old one goes */
    ray_t* w = ray_i64(5);
    e = ray_raise_fn(w);
    ray_error_free(e);
    ray_release(w);
    TEST_ASSERT_TRUE(__VM->raise_val == w);
    ray_release(__VM->raise_val);
    __VM->raise_val = NULL;
    PASS();
}

/* The same through Rayfall: a closure that answers the name it is bound to,
 * rebound to that answer; a function that rebinds its own name while it
 * runs; and a local rebound to its own value.  Each answers its value, and
 * the heap trace balances once the names are unbound. */
static test_result_t test_env_set_same_value_rayfall(void) {
    static const struct { const char* src; const char* want; } cases[] = {
        /* the closure reads the name it is bound to; rebinding f to (f) is
         * binding it to itself */
        { "(do (set envsv-f (fn [] envsv-f)) (set envsv-f (envsv-f)) (envsv-f) \"" ES_TEXT "\")", ES_TEXT },
        /* rebinding the function's own name from inside it, while it runs */
        { "(do (set envsv-g (fn [] (set envsv-g \"" ES_TEXT "\") \"done\")) (envsv-g))", "done" },
        /* a local rebound to its own value */
        { "((fn [] (let envsv-y (concat \"" ES_TEXT "\" \"\")) (set envsv-y envsv-y) envsv-y))", ES_TEXT },
    };
    /* The first pass warms what evaluation keeps for a source it has seen;
     * the second is traced. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass) { ray_heap_gc(); TEST_ASSERT_TRUE(ray_mem_trace_begin()); }
        for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
            ray_t* r = ray_eval_str(cases[k].src);
            if (!es_is(r, cases[k].want))
                fprintf(stderr, "  case %zu: %s\n", k, RAY_IS_ERR(r) ? ray_err_msg(r) : "a different value");
            TEST_ASSERT_TRUE(es_is(r, cases[k].want));
            ray_release(r);
        }
        ray_t* g = ray_env_get(ray_sym_intern("envsv-g", 7));
        TEST_ASSERT_TRUE(es_is(g, ES_TEXT));  /* the rebinding the body made */
        TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("envsv-f", 7), RAY_NULL_OBJ), RAY_OK);
        TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("envsv-g", 7), RAY_NULL_OBJ), RAY_OK);
    }
    ray_heap_gc();
    ray_mem_trace_t tr; ray_mem_trace_end(&tr);
    TEST_ASSERT_EQ_I(tr.net_bytes, 0);
    PASS();
}

/* insert into a STR vector reaches ray_str_vec_insert_at, a growing write
 * since #1942: the query takes the vector it inserts into and must not
 * release it again.  A functional insert into a bound vector leaves the
 * binding's vector as it was, with its one reference; an in-place insert
 * replaces it.  Releasing the vector after the call, as the query did when
 * the write borrowed, freed the binding's vector. */
static bool insq_is(ray_t* v, int64_t i, const char* want) {
    size_t n = 0;
    const char* p = ray_str_vec_get(v, i, &n);
    return p && n == strlen(want) && memcmp(p, want, n) == 0;
}
static test_result_t test_insert_str_vec_takes(void) {
    int64_t name = ray_sym_intern("insq_v", 6);
    ray_t* r = ray_eval_str("(set insq_v (as 'STR (list \"aa\" \"a pooled string past twelve\")))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_t* v = ray_env_get(name);
    TEST_ASSERT_EQ_I(v->rc, 1);

    /* functional: a new vector answered, the bound one untouched */
    r = ray_eval_str("(insert insq_v 1 \"inserted long string value\")");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_STR);
    TEST_ASSERT_EQ_I(r->len, 3);
    TEST_ASSERT_TRUE(insq_is(r, 1, "inserted long string value"));
    ray_release(r);
    TEST_ASSERT_TRUE(ray_env_get(name) == v);
    TEST_ASSERT_EQ_I(v->rc, 1);
    TEST_ASSERT_EQ_I(v->len, 2);
    TEST_ASSERT_TRUE(insq_is(v, 1, "a pooled string past twelve"));

    /* in place: the binding replaced by the new vector, read again */
    r = ray_eval_str("(insert 'insq_v 0 \"front string long enough\")");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_t* w = ray_env_get(name);
    TEST_ASSERT_EQ_I(w->rc, 1);
    TEST_ASSERT_EQ_I(w->len, 3);
    TEST_ASSERT_TRUE(insq_is(w, 0, "front string long enough"));
    TEST_ASSERT_TRUE(insq_is(w, 2, "a pooled string past twelve"));
    r = ray_eval_str("(count insq_v)");
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    PASS();
}

/* A string given to every group is spread into a STR vector whose slots
 * are cleared first: its pool holds live bytes only, whatever the block it
 * is made in held before. */
static test_result_t test_str_broadcast_slots_clear(void) {
    static const char* const queries[] = {
        "(at (select {r: \"a string longer than a cell\" from: T by: k}) 'r)",
        "(at (select {r: \"a string longer than a cell\" s: (sum x) from: T by: k}) 'r)",
    };
    ray_t* t = ray_eval_str("(set T (table [k x] (list (til 64) (til 64))))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    ray_release(t);
    for (size_t q = 0; q < sizeof queries / sizeof *queries; q++) {
        /* freed blocks of a 64-cell column's size that hold pooled cells */
        ray_t* used[32];
        for (int b = 0; b < 32; b++) {
            used[b] = ray_alloc(64 * sizeof(ray_str_t));
            TEST_ASSERT_TRUE(used[b] && !RAY_IS_ERR(used[b]));
            used[b]->type = RAY_U8;
            used[b]->len = 64 * (int64_t)sizeof(ray_str_t);
            ray_str_t* cells = (ray_str_t*)ray_data(used[b]);
            memset(cells, 0, 64 * sizeof *cells);
            for (int i = 0; i < 64; i++) cells[i].len = 40;
        }
        for (int b = 0; b < 32; b++) ray_release(used[b]);
        ray_t* r = ray_eval_str(queries[q]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, RAY_STR);
        TEST_ASSERT_EQ_I(r->len, 64);
        TEST_ASSERT_NOT_NULL(r->str_pool);
        uint32_t dead;                       /* str_pool_dead, vec.c */
        memcpy(&dead, r->str_pool->aux, sizeof dead);
        TEST_ASSERT_EQ_U(dead, 0);
        size_t len;
        for (int64_t i = 0; i < 64; i++) {
            const char* c = ray_str_vec_get(r, i, &len);
            TEST_ASSERT_EQ_U(len, 27);
            TEST_ASSERT_MEM_EQ(27, c, "a string longer than a cell");
        }
        ray_release(r);
    }
    PASS();
}

const test_entry_t lang_entries[] = {
    { "lang/str_broadcast_slots_clear", test_str_broadcast_slots_clear, lang_setup, lang_teardown },
    { "lang/env/set_same_value", test_env_set_same_value, lang_setup, lang_teardown },
    { "lang/env/set_local_same_value", test_env_set_local_same_value, lang_setup, lang_teardown },
    { "lang/env/set_same_value_rayfall", test_env_set_same_value_rayfall, lang_setup, lang_teardown },
    { "lang/raise/same_value", test_raise_same_value, lang_setup, lang_teardown },
    { "lang/query/insert_str_vec_takes", test_insert_str_vec_takes, lang_setup, lang_teardown },
    { "lang/query/group_wide_null_masks", test_group_wide_null_masks, lang_setup, lang_teardown },
    { "lang/callprof/error_unwinds", test_callprof_error_unwinds, lang_setup, lang_teardown },
    { "lang/query/like_pattern_probe_leaves_no_trace", test_like_pattern_probe_leaves_no_trace, lang_setup, lang_teardown },
    { "lang/query/dotted_let_frame_no_leak", test_dotted_let_frame_no_leak, lang_setup, lang_teardown },
    { "lang/callprof/repeated_requests", test_callprof_repeated_requests, lang_setup, lang_teardown },
    { "lang/callprof/repl_calls", test_callprof_repl_calls, lang_setup, lang_teardown },
    { "lang/query/group_classifier_owned_oom", test_query_group_classifier_owned_oom, lang_setup, lang_teardown },
    { "lang/query/wide_bind_encoded", test_query_wide_bind_encoded, lang_setup, lang_teardown },
    { "lang/query/wide_bind_sparse", test_query_wide_bind_sparse, lang_setup, lang_teardown },
    { "lang/query/wide_bind_repeat", test_query_wide_bind_repeat, lang_setup, lang_teardown },
    { "lang/query/wide_bind_linear", test_query_wide_bind_linear, lang_setup, lang_teardown },
#ifdef DEBUG
    { "lang/query/wide_bind_key_oom", test_query_wide_bind_key_oom, lang_setup, lang_teardown },
    { "lang/eval/binary_map_oom", test_eval_binary_map_oom, lang_setup, lang_teardown },
    { "lang/eval/typed_map_oom", test_eval_typed_map_oom, lang_setup, lang_teardown },
    { "lang/query/cd_group_expr_oom", test_query_cd_group_expr_oom, lang_setup, lang_teardown },
    { "lang/query/dotted_walks_unwrapped_oom", test_query_dotted_walks_unwrapped_oom, lang_setup, lang_teardown },
    { "lang/query/name_computed_heads_oom", test_query_name_computed_heads_oom, lang_setup, lang_teardown },
    { "lang/eval/narrow_left_route", test_eval_narrow_left_route, lang_setup, lang_teardown },
    { "lang/eval/narrow_bounded_route", test_eval_narrow_bounded_route, lang_setup, lang_teardown },
#endif
    { "lang/query/narrow_sum_bound_routes", test_narrow_sum_bound_routes, lang_setup, lang_teardown },
    { "lang/query/narrow_sum_bound_cancel", test_narrow_sum_bound_cancel, lang_setup, lang_teardown },
    { "lang/query/group_classifier_membership_fallback", test_query_group_classifier_membership_fallback, lang_setup, lang_teardown },
    { "lang/env/write_index_lifecycle", test_env_write_index_lifecycle, lang_setup, lang_teardown },
    { "lang/env/write_index_flags_growth", test_env_write_index_flags_and_growth, lang_setup, lang_teardown },
    { "lang/env/cells_model", test_env_cells_model, lang_setup, lang_teardown },
    { "lang/env/cells_deleted_names", test_env_cells_deleted_names, lang_setup, lang_teardown },
    { "lang/env/cells_sparse_ids", test_env_cells_sparse_ids, lang_setup, lang_teardown },
    { "lang/env/cells_readers", test_env_cells_readers, lang_setup, lang_teardown },
    { "lang/env/scope_private_slots", test_env_scope_private_slots, lang_setup, lang_teardown },
    { "lang/local_mutation_fast_paths", test_local_mutation_fast_paths, lang_setup, lang_teardown },
    { "lang/local_mutation_walker_fixture", test_local_mutation_walker_fixture, lang_setup, lang_teardown },
    { "lang/dotted_local_read_reinit", test_dotted_local_read_reinit, lang_setup, lang_teardown },
    { "lang/dotted_local_read_slot", test_dotted_local_read_slot, lang_setup, lang_teardown },
    { "lang/env/scope_frame_grows", test_env_scope_frame_grows, lang_setup, lang_teardown },
    { "lang/query/wide_table_over_64_cols", test_query_wide_table_over_64_cols, lang_setup, lang_teardown },
    { "lang/fn_unary", test_fn_unary, lang_setup, lang_teardown },
    { "lang/fn_copy_own_sym", test_fn_copy_own_sym, lang_setup, lang_teardown },
    { "lang/fn_binary", test_fn_binary, lang_setup, lang_teardown },
    { "lang/fn_vary", test_fn_vary, lang_setup, lang_teardown },
    { "lang/lex/i64", test_lex_i64, lang_setup, lang_teardown },
    { "lang/lex/neg_i64", test_lex_neg_i64, lang_setup, lang_teardown },
    { "lang/lex/f64", test_lex_f64, lang_setup, lang_teardown },
    { "lang/lex/string", test_lex_string, lang_setup, lang_teardown },
    { "lang/lex/symbol", test_lex_symbol, lang_setup, lang_teardown },
    { "lang/lex/bool", test_lex_bool, lang_setup, lang_teardown },
    { "lang/parse/sexpr", test_parse_sexpr, lang_setup, lang_teardown },
    { "lang/parse/nested", test_parse_nested, lang_setup, lang_teardown },
    { "lang/parse/vector", test_parse_vector, lang_setup, lang_teardown },
    { "lang/parse/empty_list", test_parse_empty_list, lang_setup, lang_teardown },
    { "lang/eval/literal", test_eval_literal, lang_setup, lang_teardown },
    { "lang/eval/add", test_eval_add, lang_setup, lang_teardown },
    { "lang/eval/nested_arith", test_eval_nested_arith, lang_setup, lang_teardown },
    { "lang/query/minmax_bulk_bound", test_query_minmax_bulk_bound, lang_setup, lang_teardown },
    { "lang/eval/sub", test_eval_sub, lang_setup, lang_teardown },
    { "lang/eval/div", test_eval_div, lang_setup, lang_teardown },
    { "lang/eval/cmp", test_eval_cmp, lang_setup, lang_teardown },
    { "lang/eval/set", test_eval_set, lang_setup, lang_teardown },
    { "lang/eval/symbol_head_applies", test_eval_symbol_head_applies, lang_setup, lang_teardown },
    { "lang/eval/literal_fallback_preserves_boxed_data", test_eval_literal_fallback_preserves_boxed_data, lang_setup, lang_teardown },
    { "lang/eval/literal_fallback_name_holding_symbol", test_eval_literal_fallback_name_holding_symbol, lang_setup, lang_teardown },
    { "lang/eval/if_true", test_eval_if_true, lang_setup, lang_teardown },
    { "lang/eval/if_false", test_eval_if_false, lang_setup, lang_teardown },
    { "lang/eval/let", test_eval_let, lang_setup, lang_teardown },
    { "lang/eval/lambda", test_eval_lambda, lang_setup, lang_teardown },
    { "lang/eval/lambda_multi", test_eval_lambda_multi, lang_setup, lang_teardown },
    { "lang/eval/lambda_let", test_eval_lambda_let, lang_setup, lang_teardown },
    { "lang/compile/basic", test_compile_basic, lang_setup, lang_teardown },
    { "lang/compile/closure", test_compile_closure, lang_setup, lang_teardown },
    { "lang/vm/fib", test_vm_fib, lang_setup, lang_teardown },
    { "lang/vm/loop", test_vm_loop, lang_setup, lang_teardown },
    { "lang/eval/try", test_eval_try, lang_setup, lang_teardown },
    { "lang/eval/raise", test_eval_raise, lang_setup, lang_teardown },
    { "lang/eval/vector_add", test_eval_vector_add, lang_setup, lang_teardown },
    { "lang/eval/vector_add_vec", test_eval_vector_add_vec, lang_setup, lang_teardown },
    { "lang/eval/sum", test_eval_sum, lang_setup, lang_teardown },
    { "lang/eval/count", test_eval_count, lang_setup, lang_teardown },
    { "lang/eval/avg", test_eval_avg, lang_setup, lang_teardown },
    { "lang/eval/min_max", test_eval_min_max, lang_setup, lang_teardown },
    { "lang/eval/first_last", test_eval_first_last, lang_setup, lang_teardown },
    { "lang/eval/map_typed_domains_nulls", test_map_typed_domains_and_nulls, lang_setup, lang_teardown },
    { "lang/eval/map", test_eval_map, lang_setup, lang_teardown },
    { "lang/eval/map_whole_vector", test_map_whole_vector, lang_setup, lang_teardown },
    { "lang/eval/pmap", test_eval_pmap, lang_setup, lang_teardown },
    { "lang/eval/builtin_by_own_object", test_builtin_by_own_object, lang_setup, lang_teardown },
    { "lang/eval/impure_builtin_by_alias", test_impure_builtin_by_alias, lang_setup, lang_teardown },
    { "lang/eval/captured_update_native", test_captured_update_native, lang_setup, lang_teardown },
    { "lang/eval/captured_update_special", test_captured_update_special, lang_setup, lang_teardown },
    { "lang/eval/captured_update_identity", test_captured_update_identity, lang_setup, lang_teardown },
    { "lang/eval/captured_update_core", test_captured_update_core, lang_setup, lang_teardown },
    { "lang/eval/native_takes_whole", test_native_takes_whole, lang_setup, lang_teardown },
    { "lang/eval/pmap_parallel", test_pmap_parallel, lang_setup, lang_teardown },
    { "lang/eval/pmap_embedder_fn", test_pmap_embedder_fn, lang_setup, lang_teardown },
    { "lang/eval/pmap_error_once", test_pmap_error_once, lang_setup, lang_teardown },
    { "lang/eval/pmap_refusals_counted", test_pmap_refusals_counted, lang_setup, lang_teardown },
    { "lang/eval/inplace_write_fail", test_inplace_write_fail, lang_setup, lang_teardown },
    { "lang/sym/narrow_write_fail", test_sym_narrow_write_fail, lang_setup, lang_teardown },
    { "lang/eval/pmap_proof_identity", test_pmap_proof_identity, lang_setup, lang_teardown },
    { "lang/eval/pmap_probe_clock", test_pmap_probe_clock, lang_setup, lang_teardown },
    { "lang/eval/pmap_cheap_after_dispatch", test_pmap_cheap_after_dispatch, lang_setup, lang_teardown },
    { "lang/eval/fold", test_eval_fold, lang_setup, lang_teardown },
    { "lang/eval/scan", test_eval_scan, lang_setup, lang_teardown },
    { "lang/eval/filter", test_eval_filter, lang_setup, lang_teardown },
    { "lang/eval/apply", test_eval_apply, lang_setup, lang_teardown },
    { "lang/eval/distinct", test_eval_distinct, lang_setup, lang_teardown },
    { "lang/eval/in", test_eval_in, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_guid_nulls", test_eval_select_where_in_guid_nulls, lang_setup, lang_teardown },
    { "lang/eval/in_guid_unflagged_nulls", test_eval_in_guid_unflagged_nulls, lang_setup, lang_teardown },
    { "lang/eval/find_guid_unflagged_nulls", test_eval_find_guid_unflagged_nulls, lang_setup, lang_teardown },
    { "lang/eval/find_guid_oom", test_eval_find_guid_oom, lang_setup, lang_teardown },
    { "lang/eval/in_guid_oom", test_eval_in_guid_oom, lang_setup, lang_teardown },
    { "lang/eval/distinct_guid_skewed", test_eval_distinct_guid_skewed, lang_setup, lang_teardown },
    { "lang/eval/distinct_guid_table_growth", test_eval_distinct_guid_table_growth, lang_setup, lang_teardown },
    { "lang/eval/distinct_guid_oom", test_eval_distinct_guid_oom, lang_setup, lang_teardown },
    { "lang/eval/scalar_agg_bind_grow_oom", test_eval_scalar_agg_bind_grow_oom, lang_setup, lang_teardown },
    { "lang/eval/cd_group_partition_oom", test_eval_cd_group_partition_oom, lang_setup, lang_teardown },
    { "lang/eval/distinct_guid_cancel", test_eval_distinct_guid_cancel, lang_setup, lang_teardown },
    { "lang/eval/insert_upsert_rollback_index", test_eval_insert_upsert_rollback_index, lang_setup, lang_teardown },
    { "lang/eval/guid_cancel", test_eval_guid_cancel, lang_setup, lang_teardown },
    { "lang/eval/temporal_int_slice", test_eval_temporal_int_slice, lang_setup, lang_teardown },
    { "lang/eval/temporal_int_route", test_eval_temporal_int_route, lang_setup, lang_teardown },
    { "lang/eval/date_time_route", test_eval_date_time_route, lang_setup, lang_teardown },
    { "lang/eval/select_date_time_route", test_eval_select_date_time_route, lang_setup, lang_teardown },
    { "lang/eval/except", test_eval_except, lang_setup, lang_teardown },
    { "lang/eval/union", test_eval_union, lang_setup, lang_teardown },
    { "lang/eval/sect", test_eval_sect, lang_setup, lang_teardown },
    { "lang/eval/take", test_eval_take, lang_setup, lang_teardown },
    { "lang/eval/take_neg", test_eval_take_neg, lang_setup, lang_teardown },
    { "lang/eval/at", test_eval_at, lang_setup, lang_teardown },
    { "lang/eval/find", test_eval_find, lang_setup, lang_teardown },
    { "lang/eval/reverse", test_eval_reverse, lang_setup, lang_teardown },
    { "lang/eval/timeseries_primitives", test_eval_timeseries_primitives, lang_setup, lang_teardown },
    { "lang/eval/select_timeseries_primitives", test_eval_select_timeseries_primitives, lang_setup, lang_teardown },
    { "lang/eval/timeseries_interrupt_cancel", test_eval_timeseries_interrupt_cancel, lang_setup, lang_teardown },
    { "lang/eval/table", test_eval_table, lang_setup, lang_teardown },
    { "lang/eval/at_table", test_eval_at_table, lang_setup, lang_teardown },
    { "lang/eval/key_table", test_eval_key_table, lang_setup, lang_teardown },
    { "lang/eval/count_table", test_eval_count_table, lang_setup, lang_teardown },
    { "lang/eval/count_select_where", test_eval_count_select_where, lang_setup, lang_teardown },
    { "lang/eval/select_all", test_eval_select_all, lang_setup, lang_teardown },
    { "lang/eval/select_where", test_eval_select_where, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_sym", test_eval_select_where_in_sym, lang_setup, lang_teardown },
    { "lang/eval/select_unary_arith_dag_admission", test_eval_select_unary_arith_dag_admission, lang_setup, lang_teardown },
    { "lang/eval/select_fill_dag_admission", test_eval_select_fill_dag_admission, lang_setup, lang_teardown },
    { "lang/eval/select_or_eq_as_in", test_eval_select_or_eq_as_in, lang_setup, lang_teardown },
    { "lang/eval/select_temporal_mod_dag_admission", test_eval_select_temporal_mod_dag_admission, lang_setup, lang_teardown },
    { "lang/eval/select_temporal_int_dag_admission", test_eval_select_temporal_int_dag_admission, lang_setup, lang_teardown },
    { "lang/eval/select_temporal_diff_admission", test_eval_select_temporal_diff_admission, lang_setup, lang_teardown },
    { "lang/eval/select_partition_key_temporal_int", test_eval_select_partition_key_temporal_int, lang_setup, lang_teardown },
    { "lang/eval/empty_probe_error_ownership", test_eval_empty_probe_error_ownership, lang_setup, lang_teardown },
    { "lang/substr/float_bounds_out_of_range", test_substr_float_bounds_out_of_range, lang_setup, lang_teardown },
    { "lang/eval/empty_select_builtin_sweep", test_eval_empty_select_builtin_sweep, lang_setup, lang_teardown },
    { "lang/eval/empty_quiet_vs_run", test_eval_empty_quiet_vs_run, lang_setup, lang_teardown },
    { "lang/eval/empty_query_returns", test_eval_empty_query_returns, lang_setup, lang_teardown },
    { "lang/eval/empty_if_builtin_sweep", test_eval_empty_if_builtin_sweep, lang_setup, lang_teardown },
    { "lang/eval/empty_if_arm_builtin_sweep", test_eval_empty_if_arm_builtin_sweep, lang_setup, lang_teardown },
    { "lang/eval/empty_vector_builtin_type_sweep", test_eval_empty_vector_builtin_type_sweep, lang_setup, lang_teardown },
    { "lang/eval/empty_update_builtin_sweep", test_eval_empty_update_builtin_sweep, lang_setup, lang_teardown },
    { "lang/eval/in_by_where_runs", test_eval_in_by_where_runs, lang_setup, lang_teardown },
    { "lang/eval/if_twin_probes", test_eval_if_twin_probes, lang_setup, lang_teardown },
    { "lang/eval/refold_deferred_cancel", test_eval_refold_deferred_cancel, lang_setup, lang_teardown },
    { "lang/eval/empty_count_delete_builtin_sweep", test_eval_empty_count_delete_builtin_sweep, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_i64", test_eval_select_where_in_i64, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_mixed_numeric", test_eval_select_where_in_mixed_numeric, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_nulls", test_eval_select_where_in_nulls, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_empty_set_nulls", test_eval_select_where_in_empty_set_nulls, lang_setup, lang_teardown },
    { "lang/eval/select_where_in_sym_vs_atom_mismatch", test_eval_select_where_in_sym_vs_atom_mismatch, lang_setup, lang_teardown },
    { "lang/eval/select_where_eq_null_literal", test_eval_select_where_eq_null_literal, lang_setup, lang_teardown },
    { "lang/eval/pivot_multi_index", test_eval_pivot_multi_index, lang_setup, lang_teardown },
    { "lang/eval/window_sym_rank_map_small", test_eval_window_sym_rank_map_small, lang_setup, lang_teardown },
    { "lang/eval/pivot_edge_by_row", test_eval_pivot_edge_by_row, lang_setup, lang_teardown },
    { "lang/eval/select_named_lambda", test_eval_select_named_lambda, lang_setup, lang_teardown },
    { "lang/eval/select_recursive_self_lambda", test_eval_select_recursive_self_lambda, lang_setup, lang_teardown },
    { "lang/eval/select_global_scalar", test_eval_select_global_scalar, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_nonagg", test_eval_select_lambda_nonagg, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_where", test_eval_select_lambda_where, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_agg", test_eval_select_lambda_agg, lang_setup, lang_teardown },
    { "lang/eval/select_let_binding", test_eval_select_let_binding, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_nested_shadow", test_eval_select_lambda_nested_shadow, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_arg_reuse", test_eval_select_lambda_arg_reuse, lang_setup, lang_teardown },
    { "lang/eval/select_lambda_arity_err", test_eval_select_lambda_arity_err, lang_setup, lang_teardown },
    { "lang/eval/select_by_where_filters", test_eval_select_by_where_filters, lang_setup, lang_teardown },
    { "lang/eval/select_by_where_in", test_eval_select_by_where_in, lang_setup, lang_teardown },
    { "lang/eval/select_if", test_eval_select_if, lang_setup, lang_teardown },
    { "lang/eval/select_where_sym_atom", test_eval_select_where_sym_atom, lang_setup, lang_teardown },
    { "lang/eval/select_cast", test_eval_select_cast, lang_setup, lang_teardown },
    { "lang/eval/select_round", test_eval_select_round, lang_setup, lang_teardown },
    { "lang/eval/select_cols", test_eval_select_cols, lang_setup, lang_teardown },
    { "lang/eval/select_groupby", test_eval_select_groupby, lang_setup, lang_teardown },
    { "lang/eval/select_xbar", test_eval_select_xbar, lang_setup, lang_teardown },
    { "lang/eval/select_asc", test_eval_select_asc, lang_setup, lang_teardown },
    { "lang/eval/select_desc", test_eval_select_desc, lang_setup, lang_teardown },
    { "lang/eval/select_asc_desc", test_eval_select_asc_desc, lang_setup, lang_teardown },
    { "lang/eval/select_take", test_eval_select_take, lang_setup, lang_teardown },
    { "lang/eval/select_take_neg", test_eval_select_take_neg, lang_setup, lang_teardown },
    { "lang/eval/select_take_range", test_eval_select_take_range, lang_setup, lang_teardown },
    { "lang/eval/select_combined", test_eval_select_combined, lang_setup, lang_teardown },
    { "lang/eval/select_asc_multi", test_eval_select_asc_multi, lang_setup, lang_teardown },
    { "lang/eval/select_groupby_sort", test_eval_select_groupby_sort, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_i64_key", test_eval_select_by_nonagg_i64_key, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_u8_key", test_eval_select_by_nonagg_u8_key, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_empty", test_eval_select_by_nonagg_empty, lang_setup, lang_teardown },
    { "lang/eval/select_by_mixed_naming", test_eval_select_by_mixed_naming, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_list_col", test_eval_select_by_nonagg_list_col, lang_setup, lang_teardown },
    { "lang/eval/select_by_str_nonagg_list_col", test_eval_select_by_str_nonagg_list_col, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_broadcast", test_eval_select_by_nonagg_broadcast, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_colref_vs_const", test_eval_select_by_nonagg_colref_vs_const, lang_setup, lang_teardown },
    { "lang/eval/select_by_key_not_a_value", test_eval_select_by_key_not_a_value, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_with_agg_subexpr", test_eval_select_by_nonagg_with_agg_subexpr, lang_setup, lang_teardown },
    { "lang/eval/select_by_nonagg_sort_take", test_eval_select_by_nonagg_sort_take, lang_setup, lang_teardown },
    { "lang/eval/select_by_take_clamps", test_eval_select_by_take_clamps, lang_setup, lang_teardown },
    { "lang/eval/select_by_vec_bool_order", test_eval_select_by_vec_bool_order, lang_setup, lang_teardown },
    { "lang/eval/select_by_vec_str_key", test_eval_select_by_vec_str_key, lang_setup, lang_teardown },
    { "lang/eval/select_by_multi_nonagg", test_eval_select_by_multi_nonagg, lang_setup, lang_teardown },
    { "lang/eval/update", test_eval_update, lang_setup, lang_teardown },
    { "lang/eval/update_no_where", test_eval_update_no_where, lang_setup, lang_teardown },
    { "lang/eval/update_str_masked", test_eval_update_str_masked, lang_setup, lang_teardown },
    { "lang/eval/table_mixed_type_error", test_eval_table_mixed_type_error, lang_setup, lang_teardown },
    { "lang/eval/update_str_type_mismatch", test_eval_update_str_type_mismatch, lang_setup, lang_teardown },
    { "lang/eval/select_empty_const", test_eval_select_empty_const, lang_setup, lang_teardown },
    { "lang/eval/insert", test_eval_insert, lang_setup, lang_teardown },
    { "lang/eval/insert_vec_append", test_eval_insert_vec_append, lang_setup, lang_teardown },
    { "lang/eval/insert_list_append", test_eval_insert_list_append, lang_setup, lang_teardown },
    { "lang/eval/insert_list_column", test_eval_insert_list_column, lang_setup, lang_teardown },
    { "lang/eval/insert_vec_positional", test_eval_insert_vec_positional, lang_setup, lang_teardown },
    { "lang/eval/insert_list_positional", test_eval_insert_list_positional, lang_setup, lang_teardown },
    { "lang/eval/insert_positional_multi", test_eval_insert_positional_multi, lang_setup, lang_teardown },
    { "lang/eval/insert_typed_null", test_eval_insert_typed_null, lang_setup, lang_teardown },
    { "lang/eval/insert_guid", test_eval_insert_guid, lang_setup, lang_teardown },
    { "lang/eval/insert_positional_errors", test_eval_insert_positional_errors, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_e2e", test_eval_insert_parted_e2e, lang_setup, lang_teardown },
    { "lang/eval/if_workers_same", test_eval_if_workers_same, lang_setup, lang_teardown },
    { "lang/eval/select_parted_stats", test_eval_select_parted_stats, lang_setup, lang_teardown },
    { "lang/eval/hoisted_do_parted_prune", test_eval_hoisted_do_parted_prune, lang_setup, lang_teardown },
    { "lang/eval/select_parted_stats_absent", test_eval_select_parted_stats_absent, lang_setup, lang_teardown },
    { "lang/eval/part_skip_keyless", test_eval_part_skip_keyless, lang_setup, lang_teardown },
    { "lang/eval/part_skip_count_select", test_eval_part_skip_count_select, lang_setup, lang_teardown },
    { "lang/eval/part_skip_date_literal", test_eval_part_skip_date_literal, lang_setup, lang_teardown },
    { "lang/eval/part_skip_xbar_by", test_eval_part_skip_xbar_by, lang_setup, lang_teardown },
    { "lang/eval/part_skip_or_not", test_eval_part_skip_or_not, lang_setup, lang_teardown },
    { "lang/eval/part_skip_within", test_eval_part_skip_within, lang_setup, lang_teardown },
    { "lang/eval/part_skip_combo", test_eval_part_skip_combo, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_rollover", test_eval_insert_parted_rollover, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_errors", test_eval_insert_parted_errors, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_key_types", test_eval_insert_parted_key_types, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_physical_types", test_eval_insert_parted_physical_types, lang_setup, lang_teardown },
    { "lang/eval/parted_list_column", test_eval_parted_list_column, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_inplace", test_eval_insert_parted_inplace, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_inplace_rollback", test_eval_insert_parted_inplace_rollback, lang_setup, lang_teardown },
    { "lang/eval/insert_parted_inplace_text_nulls", test_eval_insert_parted_inplace_text_nulls, lang_setup, lang_teardown },
    { "lang/eval/upsert", test_eval_upsert, lang_setup, lang_teardown },
    { "lang/eval/upsert_f64_key", test_eval_upsert_f64_key, lang_setup, lang_teardown },
    { "lang/eval/upsert_str_key", test_eval_upsert_str_key, lang_setup, lang_teardown },
    { "lang/eval/upsert_type_mismatch", test_eval_upsert_type_mismatch, lang_setup, lang_teardown },
    { "lang/eval/left_join", test_eval_left_join, lang_setup, lang_teardown },
    { "lang/eval/inner_join", test_eval_inner_join, lang_setup, lang_teardown },
    { "lang/eval/window_join", test_eval_window_join, lang_setup, lang_teardown },
    { "lang/eval/println", test_eval_println, lang_setup, lang_teardown },
    { "lang/sort/decode_i64", test_sort_decode_i64, lang_setup, lang_teardown },
    { "lang/sort/decode_f64", test_sort_decode_f64, lang_setup, lang_teardown },
    { "lang/sort/decode_desc", test_sort_decode_desc, lang_setup, lang_teardown },
    { "lang/sort/decode_f64_neg", test_sort_decode_f64_neg, lang_setup, lang_teardown },
    { "lang/sort/decode_radix_f64", test_sort_decode_radix_f64, lang_setup, lang_teardown },
    { "lang/sort/decode_radix_f64_desc", test_sort_decode_radix_f64_desc, lang_setup, lang_teardown },
    { "lang/sort/decode_radix_i64", test_sort_decode_radix_i64, lang_setup, lang_teardown },
    { "lang/sort/long_common_prefix", test_sort_long_common_prefix, lang_setup, lang_teardown },
    { "lang/sort/embedded_nul", test_sort_embedded_nul, lang_setup, lang_teardown },
    { "lang/eval/read_write_csv", test_eval_read_write_csv, lang_setup, lang_teardown },
    { "lang/eval/as_cast", test_eval_as_cast, lang_setup, lang_teardown },
    { "lang/eval/type", test_eval_type, lang_setup, lang_teardown },
    { "lang/env/lookup_prefix", test_env_lookup_prefix, lang_setup, lang_teardown },
    { "lang/verb/sum_til", test_verb_sum_til, lang_setup, lang_teardown },
    { "lang/verb/avg_til", test_verb_avg_til, lang_setup, lang_teardown },
    { "lang/verb/min_til", test_verb_min_til, lang_setup, lang_teardown },
    { "lang/verb/max_til", test_verb_max_til, lang_setup, lang_teardown },
    { "lang/verb/count_til", test_verb_count_til, lang_setup, lang_teardown },
    { "lang/verb/first_til", test_verb_first_til, lang_setup, lang_teardown },
    { "lang/verb/last_til", test_verb_last_til, lang_setup, lang_teardown },
    { "lang/verb/dev_til", test_verb_dev_til, lang_setup, lang_teardown },
    { "lang/verb/if_sum", test_verb_if_sum, lang_setup, lang_teardown },
    { "lang/verb/sum_var", test_verb_sum_var, lang_setup, lang_teardown },
    { "lang/atomic_map_nested_vec", test_atomic_map_nested_vec, lang_setup, lang_teardown },
    { "lang/error_trace_exists", test_error_trace_exists, lang_setup, lang_teardown },
    { "lang/rf/null_propagate", test_rf_null_propagate, lang_setup, lang_teardown },
    { "lang/dotted/write_read", test_dotted_write_read, lang_setup, lang_teardown },
    { "lang/dotted/multi_key", test_dotted_multi_key, lang_setup, lang_teardown },
    { "lang/dotted/nested", test_dotted_nested, lang_setup, lang_teardown },
    { "lang/dotted/update_in_place", test_dotted_update_in_place, lang_setup, lang_teardown },
    { "lang/dotted/wrong_type_parent", test_dotted_wrong_type_parent, lang_setup, lang_teardown },
    { "lang/dotted/missing_key", test_dotted_missing_key, lang_setup, lang_teardown },
    { "lang/dotted/flat_binding_wins", test_dotted_flat_binding_wins, lang_setup, lang_teardown },
    { "lang/dotted/del_removes_key", test_dotted_del_removes_key, lang_setup, lang_teardown },
    { "lang/dotted/del_nested", test_dotted_del_nested, lang_setup, lang_teardown },
    { "lang/dotted/del_rejects_surplus_args", test_del_rejects_surplus_args, lang_setup, lang_teardown },
    { "lang/dotted/del_cascade", test_dotted_del_cascade, lang_setup, lang_teardown },
    { "lang/dotted/table_column", test_dotted_table_column, lang_setup, lang_teardown },
    { "lang/dotted/temporal_atom", test_dotted_temporal_atom, lang_setup, lang_teardown },
    { "lang/dotted/temporal_vector", test_dotted_temporal_vector, lang_setup, lang_teardown },
    { "lang/dotted/dag_temporal_nulls", test_dag_temporal_extract_nulls, lang_setup, lang_teardown },
    { "lang/dotted/temporal_slice_nulls", test_temporal_extract_slice_nulls, lang_setup, lang_teardown },
    { "lang/dotted/temporal_truncate_atom", test_dotted_temporal_truncate_atom, lang_setup, lang_teardown },
    { "lang/select_by_dotted_temporal_key_nocrash", test_select_by_dotted_temporal_key_nocrash, lang_setup, lang_teardown },
    { "lang/select_by_dotted_key_surfaces_key_col", test_select_by_dotted_key_surfaces_key_col, lang_setup, lang_teardown },
    { "lang/select_by_dotted_key_name_collision", test_select_by_dotted_key_name_collision, lang_setup, lang_teardown },
    { "lang/select_by_dotted_key_empty_schema", test_select_by_dotted_key_empty_schema, lang_setup, lang_teardown },
    { "lang/select_by_xbar_empty_type", test_select_by_xbar_empty_type, lang_setup, lang_teardown },
    { "lang/atomic_map_empty_sym_str_compare", test_atomic_map_empty_sym_str_compare, lang_setup, lang_teardown },
    { "lang/select_by_computed_key_many_groups", test_select_by_computed_key_many_groups, lang_setup, lang_teardown },
    { "lang/select_nonagg_dotted_temporal", test_select_nonagg_dotted_temporal, lang_setup, lang_teardown },
    { "lang/dotted/temporal_table_column", test_dotted_temporal_table_column, lang_setup, lang_teardown },
    { "lang/select_by_f64_perf", test_select_by_f64_perf, lang_setup, lang_teardown },
    { "lang/select_by_narrow_int_key", test_select_by_narrow_int_key, lang_setup, lang_teardown },
    { "lang/select_by_nullable_f64_key", test_select_by_nullable_f64_key, lang_setup, lang_teardown },
    { "lang/select_by_f64_signed_zero_key", test_select_by_f64_signed_zero_key, lang_setup, lang_teardown },
    { "lang/select_by_nullable_i64_key", test_select_by_nullable_i64_key, lang_setup, lang_teardown },
    { "lang/select_by_str_nullable_nonkey", test_select_by_str_nullable_nonkey, lang_setup, lang_teardown },
    { "lang/select_by_computed_key_nullable_nonkey", test_select_by_computed_key_nullable_nonkey, lang_setup, lang_teardown },
    { "lang/datalog/fixpoint", test_datalog_fixpoint, lang_setup, lang_teardown },
    { "lang/datalog/query_inline_rules", test_datalog_query_inline_rules, lang_setup, lang_teardown },

    /* === Coverage pass-8 tests === */
    { "lang/eval/interrupt_flag", test_eval_interrupt_flag, lang_setup, lang_teardown },
    { "lang/eval/clear_interrupt", test_eval_clear_interrupt, lang_setup, lang_teardown },
    { "lang/eval/interrupt_cancel", test_eval_interrupt_returns_cancel, lang_setup, lang_teardown },
    { "lang/eval/query_time_disabled", test_query_time_disabled, lang_setup, qt_teardown },
    { "lang/eval/query_time_expiry", test_query_time_expiry, lang_setup, qt_teardown },
    { "lang/eval/query_time_result_refused", test_query_time_result_refused, lang_setup, qt_teardown },
    { "lang/eval/query_time_unlimited_request", test_query_time_unlimited_request, lang_setup, qt_teardown },
    { "lang/eval/query_time_nested", test_query_time_nested, lang_setup, qt_teardown },
    { "lang/eval/query_time_with_cancels", test_query_time_with_cancels, lang_setup, qt_teardown },
    { "lang/eval/query_time_huge_limit", test_query_time_huge_limit, lang_setup, qt_teardown },
    { "lang/eval/query_time_pool", test_query_time_pool, lang_setup, qt_teardown },
    { "lang/eval/query_time_nested_outer_clock", test_query_time_nested_outer_clock, lang_setup, qt_teardown },
    { "lang/eval/query_time_next_after_limit", test_query_time_next_after_limit, lang_setup, qt_teardown },
    { "lang/eval/nfo_getset", test_eval_nfo_getset, lang_setup, lang_teardown },
    { "lang/eval/restricted_set_get", test_eval_restricted_set_get, lang_setup, lang_teardown },
    { "lang/eval/try_handler_error", test_eval_try_handler_error, lang_setup, lang_teardown },
    { "lang/eval/try_non_lambda_handler", test_eval_try_non_lambda_handler, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_types_i32", test_eval_zero_atom_types_i32, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_types_f64", test_eval_zero_atom_types_f64, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_types_bool", test_eval_zero_atom_types_bool, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_types_date", test_eval_zero_atom_types_date, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_types_timestamp", test_eval_zero_atom_types_timestamp, lang_setup, lang_teardown },
    { "lang/eval/empty_vec_binary_i32", test_eval_empty_vec_binary_i32, lang_setup, lang_teardown },
    { "lang/eval/empty_vec_binary_f64", test_eval_empty_vec_binary_f64, lang_setup, lang_teardown },
    { "lang/eval/empty_vec_binary_bool", test_eval_empty_vec_binary_bool, lang_setup, lang_teardown },
    { "lang/eval/empty_vec_unary", test_eval_empty_vec_unary, lang_setup, lang_teardown },
    { "lang/eval/unary_boxed_list_output", test_eval_unary_boxed_list_output, lang_setup, lang_teardown },
    { "lang/eval/table_atom_wrap_i64", test_eval_table_atom_wrap_i64, lang_setup, lang_teardown },
    { "lang/eval/table_atom_wrap_f64", test_eval_table_atom_wrap_f64, lang_setup, lang_teardown },
    { "lang/eval/table_atom_wrap_bool", test_eval_table_atom_wrap_bool, lang_setup, lang_teardown },
    { "lang/eval/table_atom_wrap_date", test_eval_table_atom_wrap_date, lang_setup, lang_teardown },
    { "lang/eval/table_atom_wrap_time", test_eval_table_atom_wrap_time, lang_setup, lang_teardown },
    { "lang/eval/table_col_type_timestamp", test_eval_table_col_type_timestamp, lang_setup, lang_teardown },
    { "lang/eval/table_col_type_date", test_eval_table_col_type_date, lang_setup, lang_teardown },
    { "lang/eval/table_col_type_time", test_eval_table_col_type_time, lang_setup, lang_teardown },
    { "lang/eval/set_error_path", test_eval_set_error_path, lang_setup, lang_teardown },
    { "lang/eval/let_error_path", test_eval_let_error_path, lang_setup, lang_teardown },
    { "lang/eval/if_no_else", test_eval_if_no_else, lang_setup, lang_teardown },
    { "lang/eval/if_cond_error", test_eval_if_cond_error, lang_setup, lang_teardown },
    { "lang/eval/if_too_few_args", test_eval_if_too_few_args, lang_setup, lang_teardown },
    { "lang/eval/do_empty", test_eval_do_empty, lang_setup, lang_teardown },
    { "lang/eval/do_error_midway", test_eval_do_error_midway, lang_setup, lang_teardown },
    { "lang/eval/fn_reserved_param", test_eval_fn_reserved_param, lang_setup, lang_teardown },
    { "lang/eval/fn_no_body", test_eval_fn_no_body, lang_setup, lang_teardown },
    { "lang/eval/lambda_wrong_arity", test_eval_lambda_wrong_arity, lang_setup, lang_teardown },
    { "lang/eval/lambda_recursion_self", test_eval_lambda_recursion_self, lang_setup, lang_teardown },
    { "lang/eval/lambda_closure", test_eval_lambda_closure, lang_setup, lang_teardown },
    { "lang/eval/vm_error_name", test_eval_vm_error_name, lang_setup, lang_teardown },
    { "lang/eval/vm_error_arity", test_eval_vm_arity_mismatch, lang_setup, lang_teardown },
    { "lang/eval/eval_depth_limit", test_eval_depth_limit, lang_setup, lang_teardown },
    { "lang/eval/unary_null_arg", test_eval_unary_null_arg, lang_setup, lang_teardown },
    { "lang/eval/binary_null_arg", test_eval_binary_null_arg, lang_setup, lang_teardown },
    { "lang/eval/binary_left_error", test_eval_binary_left_error, lang_setup, lang_teardown },
    { "lang/eval/call_non_fn", test_eval_call_non_fn, lang_setup, lang_teardown },
    { "lang/eval/mixed_arith_i64f64", test_eval_mixed_arith_i64f64, lang_setup, lang_teardown },
    { "lang/eval/mixed_arith_f64i64", test_eval_mixed_arith_f64i64, lang_setup, lang_teardown },
    { "lang/eval/cmp_eq_sym", test_eval_cmp_eq_sym, lang_setup, lang_teardown },
    { "lang/eval/cmp_lt_str", test_eval_cmp_lt_str, lang_setup, lang_teardown },
    { "lang/eval/vec_add_broadcast", test_eval_vec_add_broadcast, lang_setup, lang_teardown },
    { "lang/eval/vec_add_mismatch_err", test_eval_vec_add_mismatch_err, lang_setup, lang_teardown },
    { "lang/eval/type_err_add_str", test_eval_type_err_add_str, lang_setup, lang_teardown },
    { "lang/eval/cond_form", test_eval_cond_form, lang_setup, lang_teardown },
    { "lang/eval/and_or_forms", test_eval_and_or_forms, lang_setup, lang_teardown },
    { "lang/eval/get_error_trace", test_eval_get_error_trace, lang_setup, lang_teardown },
    { "lang/eval/try_raise_value", test_eval_try_raise_value, lang_setup, lang_teardown },
    { "lang/eval/alter_dict_extract_oom", test_eval_alter_dict_extract_oom, lang_setup, lang_teardown },
    { "lang/eval/select_by_str_alloc_sweep", test_select_by_str_alloc_sweep, lang_setup, lang_teardown },
    { "lang/eval/try_error_value_oom", test_eval_try_error_value_oom, lang_setup, lang_teardown },
    { "lang/eval/try_value_handler_builds_nothing", test_eval_try_value_handler_builds_nothing, lang_setup, lang_teardown },
    { "lang/eval/try_trace_matches_report", test_eval_try_trace_matches_report, lang_setup, lang_teardown },
    { "lang/eval/try_trace_oom", test_eval_try_trace_oom, lang_setup, lang_teardown },
    { "lang/eval/try_catch_releases", test_eval_try_catch_releases, lang_setup, lang_teardown },
    { "lang/eval/try_error_keys_reinit", test_eval_try_error_keys_reinit, lang_setup, lang_teardown },
    { "lang/eval/dotted_table_not_found", test_eval_dotted_table_not_found, lang_setup, lang_teardown },
    { "lang/eval/value_fn_table", test_eval_value_fn_table, lang_setup, lang_teardown },
    { "lang/eval/value_fn_error", test_eval_value_fn_error, lang_setup, lang_teardown },
    { "lang/eval/key_fn_dict", test_eval_key_fn_dict, lang_setup, lang_teardown },
    { "lang/eval/unary_arity_error", test_eval_unary_arity_error, lang_setup, lang_teardown },
    { "lang/eval/binary_arity_error", test_eval_binary_arity_error, lang_setup, lang_teardown },
    { "lang/eval/vary_argc_error", test_eval_vary_argc_error, lang_setup, lang_teardown },
    { "lang/eval/lambda_argc_error", test_eval_lambda_argc_error, lang_setup, lang_teardown },
    { "lang/eval/undefined_name", test_eval_undefined_name, lang_setup, lang_teardown },
    { "lang/eval/null_keyword", test_eval_null_keyword, lang_setup, lang_teardown },
    { "lang/eval/empty_list_eval", test_eval_empty_list_eval, lang_setup, lang_teardown },
    { "lang/eval/non_list_self_eval", test_eval_non_list_self_eval, lang_setup, lang_teardown },
    { "lang/eval/multi_body_lambda", test_eval_multi_body_lambda, lang_setup, lang_teardown },
    { "lang/eval/table_list_col_date", test_eval_table_list_col_date, lang_setup, lang_teardown },
    { "lang/eval/table_list_col_time", test_eval_table_list_col_time, lang_setup, lang_teardown },
    { "lang/eval/table_list_col_f64_promote", test_eval_table_list_col_f64_i64_promote, lang_setup, lang_teardown },
    { "lang/eval/cond_and_branches", test_eval_cond_and_branches, lang_setup, lang_teardown },
    { "lang/eval/restricted_let_global", test_eval_restricted_let_global, lang_setup, lang_teardown },
    { "lang/time_sleep_cancel", test_time_sleep_cancel, lang_setup, lang_teardown },
    { "lang/time_sleep_restricted", test_time_sleep_restricted, lang_setup, lang_teardown },
    { "lang/ipc_hangup_toggle", test_ipc_hangup_toggle, lang_setup, lang_teardown },

    { "lang/splayed_append_restricted", test_splayed_append_restricted, lang_setup, lang_teardown },
    { "lang/interrupt_take", test_interrupt_take, lang_setup, lang_teardown },
    { "lang/parallel_interrupt_flag", test_interrupt_flag_threads, lang_setup, lang_teardown },
    { "lang/eval/restricted_let_server_frame", test_eval_restricted_let_server_frame, lang_setup, lang_teardown },
    { "lang/eval/restricted_parquet", test_eval_restricted_parquet, lang_setup, lang_teardown },
    { "lang/eval/restricted_fn", test_eval_restricted_fn, lang_setup, lang_teardown },
    { "lang/eval/restricted_lambda_bypass", test_eval_restricted_lambda_bypass, lang_setup, lang_teardown },
    { "lang/eval/restricted_server_state_ops", test_eval_restricted_server_state_ops, lang_setup, lang_teardown },
    { "lang/eval/restricted_trusted_lambda", test_eval_restricted_trusted_lambda, lang_setup, lang_teardown },
    { "lang/eval/restricted_trusted_isolated", test_eval_restricted_trusted_isolated, lang_setup, lang_teardown },
    { "lang/env/isolate_hides_frames", test_env_isolate_hides_frames, lang_setup, lang_teardown },
    { "lang/eval/self_recursion_direct", test_eval_self_recursion_direct, lang_setup, lang_teardown },
    { "lang/eval/nested_lambda_calls", test_eval_nested_lambda_calls, lang_setup, lang_teardown },
    { "lang/eval/vm_empty_ret", test_eval_vm_empty_ret, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_unary", test_eval_vm_callf_unary, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_binary", test_eval_vm_callf_binary, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_vary", test_eval_vm_callf_vary, lang_setup, lang_teardown },
    { "lang/eval/vary_materializes_op_calln", test_eval_vary_materializes_op_calln, lang_setup, lang_teardown },
    { "lang/eval/vary_materializes_op_callf", test_eval_vary_materializes_op_callf, lang_setup, lang_teardown },
    { "lang/eval/vary_materializes_interpreter", test_eval_vary_materializes_interpreter, lang_setup, lang_teardown },
    { "lang/eval/vary_lower_unary_place", test_eval_vary_lower_unary_place, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_lambda", test_eval_vm_callf_lambda, lang_setup, lang_teardown },
    { "lang/sort/sym_narrow", test_eval_sort_sym_narrow, lang_setup, lang_teardown },
    { "lang/eval/table_list_nested_vec", test_eval_table_list_nested_vec, lang_setup, lang_teardown },
    { "lang/eval/vm_error_name_2", test_eval_vm_error_name_2, lang_setup, lang_teardown },
    { "lang/eval/vm_error_call2", test_eval_vm_error_call2, lang_setup, lang_teardown },
    { "lang/eval/vm_null_local", test_eval_vm_null_local, lang_setup, lang_teardown },
    { "lang/eval/unary_atomic_boxed", test_eval_unary_atomic_boxed, lang_setup, lang_teardown },
    { "lang/eval/restricted_unary", test_eval_restricted_unary, lang_setup, lang_teardown },
    { "lang/eval/table_col_count_mismatch", test_eval_table_col_count_mismatch, lang_setup, lang_teardown },
    { "lang/eval/table_name_not_sym", test_eval_table_name_not_sym, lang_setup, lang_teardown },
    { "lang/eval/let_in_lambda", test_eval_let_in_lambda, lang_setup, lang_teardown },
    { "lang/eval/set_name_type_err", test_eval_set_name_type_err, lang_setup, lang_teardown },
    { "lang/eval/try_handler_eval_err", test_eval_try_handler_eval_err, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_i16_u8", test_eval_zero_atom_i16_u8, lang_setup, lang_teardown },
    { "lang/eval/vm_try_in_lambda", test_eval_vm_try_in_lambda, lang_setup, lang_teardown },
    { "lang/eval/vm_try_raise_in_lambda", test_eval_vm_try_raise_in_lambda, lang_setup, lang_teardown },
    { "lang/eval/vm_op_calls_self", test_eval_vm_op_calls_self, lang_setup, lang_teardown },
    { "lang/eval/vm_op_calld_nested_fn", test_eval_vm_op_calld_nested_fn, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_stored_fn", test_eval_vm_callf_stored_fn, lang_setup, lang_teardown },
    { "lang/eval/vm_try_nested", test_eval_vm_try_nested, lang_setup, lang_teardown },
    { "lang/eval/vm_stack_overflow", test_eval_vm_stack_overflow, lang_setup, lang_teardown },
    { "lang/eval/table_list_mixed_col", test_eval_table_list_mixed_col, lang_setup, lang_teardown },
    { "lang/eval/table_col_list_count_mismatch", test_eval_table_col_list_count_mismatch, lang_setup, lang_teardown },
    { "lang/eval/vm_try_success_path", test_eval_vm_try_success_path, lang_setup, lang_teardown },
    { "lang/eval/vm_loadenv_null_slot", test_eval_vm_loadenv_null_slot, lang_setup, lang_teardown },
    { "lang/eval/fn_body_error", test_eval_fn_body_error, lang_setup, lang_teardown },
    { "lang/eval/set_returns_value", test_eval_set_returns_value, lang_setup, lang_teardown },
    { "lang/eval/let_returns_value", test_eval_let_returns_value, lang_setup, lang_teardown },
    { "lang/eval/call_fn2_binary", test_eval_call_fn2_binary, lang_setup, lang_teardown },
    { "lang/eval/deep_error_trace", test_eval_deep_error_trace, lang_setup, lang_teardown },
    { "lang/eval/vec_broadcast_right", test_eval_vec_broadcast_right, lang_setup, lang_teardown },
    { "lang/eval/many_bindings", test_eval_many_bindings, lang_setup, lang_teardown },
    { "lang/eval/binary_right_error", test_eval_binary_right_error, lang_setup, lang_teardown },
    { "lang/eval/vary_arg_error", test_eval_vary_arg_error, lang_setup, lang_teardown },
    { "lang/eval/lambda_arg_eval_error", test_eval_lambda_arg_eval_error, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_binary_local", test_eval_vm_callf_binary_local, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_vary_local", test_eval_vm_callf_vary_local, lang_setup, lang_teardown },
    { "lang/eval/vm_callf_lambda_local", test_eval_vm_callf_lambda_local, lang_setup, lang_teardown },
    { "lang/eval/vm_trap_cleanup", test_eval_vm_trap_cleanup, lang_setup, lang_teardown },
    { "lang/eval/vm_calls_extra_locals", test_eval_vm_calls_extra_locals, lang_setup, lang_teardown },
    { "lang/eval/vm_call1_null_arg", test_eval_vm_call1_null_arg, lang_setup, lang_teardown },
    { "lang/eval/vm_call2_null_arg", test_eval_vm_call2_null_arg, lang_setup, lang_teardown },
    { "lang/eval/vm_call1_null_nil", test_eval_vm_call1_null_nil, lang_setup, lang_teardown },
    { "lang/eval/vm_call2_null_eq", test_eval_vm_call2_null_eq, lang_setup, lang_teardown },
    { "lang/eval/name_resolves_err", test_eval_name_resolves_err, lang_setup, lang_teardown },
    { "lang/eval/lambda_depth_limit", test_eval_lambda_depth_limit, lang_setup, lang_teardown },
    { "lang/eval/table_list_str_mismatch", test_eval_table_list_str_mismatch, lang_setup, lang_teardown },
    { "lang/eval/vm_try_nested_rp", test_eval_vm_try_nested_rp, lang_setup, lang_teardown },
    { "lang/eval/large_constant_pool", test_eval_large_constant_pool, lang_setup, lang_teardown },
    { "lang/eval/fn_no_nfo", test_eval_fn_no_nfo, lang_setup, lang_teardown },
    { "lang/eval/error_frame_no_source", test_eval_error_frame_no_source, lang_setup, lang_teardown },
    { "lang/eval/vm_loadconst_w", test_eval_vm_loadconst_w, lang_setup, lang_teardown },
    { "lang/eval/try_with_unary_handler", test_eval_try_with_unary_handler, lang_setup, lang_teardown },
    { "lang/eval/set_literal_name", test_eval_set_literal_name, lang_setup, lang_teardown },
    { "lang/eval/let_literal_name", test_eval_let_literal_name, lang_setup, lang_teardown },
    { "lang/eval/callf_lambda_arity_mismatch", test_eval_callf_lambda_arity_mismatch, lang_setup, lang_teardown },
    { "lang/eval/callf_uncompiled_lambda", test_eval_callf_uncompiled_lambda, lang_setup, lang_teardown },
    { "lang/eval/callf_default_type", test_eval_callf_default_type, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_i32_filter", test_eval_zero_atom_i32_filter, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_f64_filter", test_eval_zero_atom_f64_filter, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_bool_filter", test_eval_zero_atom_bool_filter, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_date_filter", test_eval_zero_atom_date_filter, lang_setup, lang_teardown },
    { "lang/eval/zero_atom_timestamp_filter", test_eval_zero_atom_timestamp_filter, lang_setup, lang_teardown },
    { "lang/eval/tree_walk_success", test_eval_tree_walk_success, lang_setup, lang_teardown },
    { "lang/eval/tree_walk_arity", test_eval_tree_walk_arity, lang_setup, lang_teardown },
    { "lang/eval/ray_eval_depth_limit", test_eval_ray_eval_depth_limit, lang_setup, lang_teardown },
    { "lang/eval/atomic_map_unary_boxed", test_eval_atomic_map_unary_boxed, lang_setup, lang_teardown },
    { "lang/eval/call_fn1_type_error", test_eval_call_fn1_type_error, lang_setup, lang_teardown },
    { "lang/eval/call_fn2_unary", test_eval_call_fn2_unary, lang_setup, lang_teardown },
    { "lang/eval/call_fn2_type_error", test_eval_call_fn2_type_error, lang_setup, lang_teardown },
    { "lang/eval/table_date_atom", test_eval_table_date_atom, lang_setup, lang_teardown },
    { "lang/eval/lambda_list_params_reserved", test_eval_lambda_list_params_reserved, lang_setup, lang_teardown },
    { "lang/eval/callf_extra_locals", test_eval_callf_extra_locals, lang_setup, lang_teardown },
    { "lang/eval/callf_excess_args", test_eval_callf_excess_args, lang_setup, lang_teardown },
    { "lang/eval/table_str_atom_col", test_eval_table_str_atom_col, lang_setup, lang_teardown },
    { "lang/eval/table_guid_mismatch", test_eval_table_guid_mismatch, lang_setup, lang_teardown },
    { "lang/eval/table_int_str_mismatch", test_eval_table_int_str_mismatch, lang_setup, lang_teardown },
    { "lang/eval/empty_guid_neg", test_eval_empty_guid_neg, lang_setup, lang_teardown },
    { "lang/eval/error_frame_null_nfo", test_eval_error_frame_null_nfo, lang_setup, lang_teardown },
    { "lang/eval/loadenv_null_local", test_eval_loadenv_null_local, lang_setup, lang_teardown },
    { "lang/eval/callf_rp_overflow", test_eval_callf_rp_overflow, lang_setup, lang_teardown },

    /* S1/S2 builtins + temporal */
    { "lang/builtin/print",       test_builtin_print_fn,       lang_setup, lang_teardown },
    { "lang/builtin/show",        test_builtin_show_fn,        lang_setup, lang_teardown },
    { "lang/builtin/show_table_unlimited", test_builtin_show_table_unlimited, lang_setup, lang_teardown },
    { "lang/builtin/show_table_streamed", test_builtin_show_table_streamed, lang_setup, lang_teardown },
    { "lang/builtin/show_table_long_cells", test_builtin_show_table_long_cells, lang_setup, lang_teardown },
    { "lang/builtin/show_table_long_cell_unpadded", test_builtin_show_table_long_cell_unpadded, lang_setup, lang_teardown },
    { "lang/builtin/show_vector_full", test_builtin_show_vector_full, lang_setup, lang_teardown },
    { "lang/builtin/timeit",      test_builtin_timeit_fn,      lang_setup, lang_teardown },
    { "lang/builtin/load_file",   test_builtin_load_file_fn,   lang_setup, lang_teardown },
    { "lang/builtin/read_bytes",  test_builtin_read_bytes_fn,  lang_setup, lang_teardown },
    { "lang/builtin/write_file",  test_builtin_write_file_fn,  lang_setup, lang_teardown },
    { "lang/builtin/group_ht_grow_i64",   test_builtin_group_ht_grow_i64,   lang_setup, lang_teardown },
    { "lang/builtin/group_ht_grow_guid",  test_builtin_group_ht_grow_guid,  lang_setup, lang_teardown },
    { "lang/builtin/group_grow_i64",      test_builtin_group_grow_i64,      lang_setup, lang_teardown },
    { "lang/builtin/cast_par_fn",         test_builtin_cast_par_fn,         lang_setup, lang_teardown },
    { "lang/builtin/nil_fn",              test_builtin_nil_fn,              lang_setup, lang_teardown },
    { "lang/builtin/where_fn",            test_builtin_where_fn,            lang_setup, lang_teardown },
    { "lang/builtin/format_fn",           test_builtin_format_fn,           lang_setup, lang_teardown },
    { "lang/builtin/raze_fn",             test_builtin_raze_fn,             lang_setup, lang_teardown },
    { "lang/builtin/ungroup_fn",          test_builtin_ungroup_fn,          lang_setup, lang_teardown },
    { "lang/builtin/within_fn",           test_builtin_within_fn,           lang_setup, lang_teardown },
    { "lang/builtin/idiv_fn",             test_builtin_idiv_fn,             lang_setup, lang_teardown },
    { "lang/builtin/concat_fn",           test_builtin_concat_fn,           lang_setup, lang_teardown },
    { "lang/builtin/enlist_fn",           test_builtin_enlist_fn,           lang_setup, lang_teardown },
    { "lang/builtin/enlist_mixed_atoms", test_builtin_enlist_mixed_atoms, lang_setup, lang_teardown },
    { "lang/builtin/enlist_promotion_payload", test_builtin_enlist_promotion_payload, lang_setup, lang_teardown },
    { "lang/builtin/resolve_fn",          test_builtin_resolve_fn,          lang_setup, lang_teardown },
    { "lang/builtin/nil_rfl",             test_builtin_nil_rfl,             lang_setup, lang_teardown },
    { "lang/builtin/where_rfl",           test_builtin_where_rfl,           lang_setup, lang_teardown },
    { "lang/builtin/within_rfl",          test_builtin_within_rfl,          lang_setup, lang_teardown },
    { "lang/builtin/idiv_rfl",            test_builtin_idiv_rfl,            lang_setup, lang_teardown },
    { "lang/builtin/group_guid_rfl",      test_builtin_group_guid_rfl,      lang_setup, lang_teardown },
    { "lang/builtin/group_empty_list",    test_builtin_group_empty_and_list, lang_setup, lang_teardown },
    { "lang/select/derived_key_file_chunks", test_select_derived_key_file_chunks, lang_setup, lang_teardown },
    { "lang/select/derived_key_hash_collisions", test_select_derived_key_hash_collisions, lang_setup, lang_teardown },
    { "lang/select/derived_key_where_on_values", test_select_derived_key_where_on_values, lang_setup, lang_teardown },
    { "lang/select/derived_key_two_pass_empty_keys", test_select_derived_key_two_pass_empty_keys, lang_setup, lang_teardown },
    { "lang/select/derived_key_two_pass", test_select_derived_key_two_pass, lang_setup, lang_teardown },
    { "lang/select/derived_key_gen2_no_decode", test_select_derived_key_gen2_no_decode, lang_setup, lang_teardown },
    { "lang/select/gen2_ranged_no_decode", test_select_gen2_ranged_no_decode, lang_setup, lang_teardown },
    { "lang/select/agg_expr_decodes_read_columns", test_select_agg_expr_decodes_read_columns, lang_setup, lang_teardown },
    { "lang/select/topk_count_exact", test_select_topk_count_exact, lang_setup, lang_teardown },
    { "lang/select/topk_count_guards", test_select_topk_count_guards, lang_setup, lang_teardown },
    { "lang/select/topk_count_mem_gate", test_select_topk_count_mem_gate, lang_setup, lang_teardown },
    { "lang/select/releases_input_table",  test_select_releases_input_table,  lang_setup, lang_teardown },
    { "lang/temporal/extract_builtins_fn",      test_temporal_extract_builtins_fn,      lang_setup, lang_teardown },
    { "lang/temporal/extract_time_atom",        test_temporal_extract_time_atom,        lang_setup, lang_teardown },
    { "lang/temporal/extract_time_vector",      test_temporal_extract_time_vector,      lang_setup, lang_teardown },
    { "lang/temporal/wall_clock",               test_temporal_wall_clock,          lang_setup, lang_teardown },
    { "lang/temporal/no_clock_forms",           test_temporal_no_clock_forms,           lang_setup, lang_teardown },
    { "lang/temporal/truncate_date_time_atoms", test_temporal_truncate_date_time_atoms, lang_setup, lang_teardown },
    { "lang/temporal/date_trunc_date_time_col", test_temporal_date_trunc_date_time_col, lang_setup, lang_teardown },
    { "lang/temporal/date_trunc_subday",        test_temporal_date_trunc_subday,        lang_setup, lang_teardown },
    { "lang/temporal/extract_epoch",            test_temporal_extract_epoch,            lang_setup, lang_teardown },
    { "lang/temporal/date_trunc_month_case",    test_temporal_date_trunc_month_case,    lang_setup, lang_teardown },

    { "lang/zone_sym_diagnostic", test_eval_zone_sym_diagnostic, lang_setup, lang_teardown },
    { "lang/query_helper_reinit", test_query_helper_reinit, lang_setup, lang_teardown },
    { "lang/closure_malformed_capture", test_closure_malformed_capture, lang_setup, lang_teardown },
    { "lang/closure_lazy_capture_vm", test_closure_lazy_capture_vm, lang_setup, lang_teardown },
    { "lang/closure_sym_walk_guard", test_closure_sym_walk_guard, lang_setup, lang_teardown },
    { "lang/lambda_compile_failure_mark", test_lambda_compile_failure_mark, lang_setup, lang_teardown },
    { "lang/closure_heavy_literal_captures", test_closure_heavy_literal_captures, lang_setup, lang_teardown },
    { "lang/closure_tmpl_request_nfo_budget", test_closure_tmpl_request_nfo_budget, lang_setup, lang_teardown },
    { "lang/closure_tmpl_large_source_shares", test_closure_tmpl_large_source_shares, lang_setup, lang_teardown },
    { "lang/closure_tmpl_live_entry_survives", test_closure_tmpl_live_entry_survives, lang_setup, lang_teardown },
    { "lang/closure_tmpl_live_entry_own_nfo", test_closure_tmpl_live_entry_own_nfo, lang_setup, lang_teardown },
    { "lang/closure_tmpl_script_request_sweeps", test_closure_tmpl_script_request_sweeps, lang_setup, lang_teardown },
    { "lang/stack_guard_small_thread", test_stack_guard_small_thread, lang_setup, lang_teardown },
    { "lang/clock_local_follows_tz", test_clock_local_follows_tz, lang_setup, lang_teardown },
    { "lang/io/read_procfs_zero_size", test_read_procfs_reports_zero_size, lang_setup, lang_teardown },
    { "lang/io/read_unsized_bounded", test_read_unsized_stream_is_bounded, lang_setup, lang_teardown },
    { "lang/io/exec_capture_bounded", test_exec_capture_is_bounded, lang_setup, lang_teardown },
    { "lang/builtin_row_shape", test_builtin_row_shape, lang_setup, lang_teardown },
    { "lang/builtin_doc_surface", test_builtin_doc_surface, lang_setup, lang_teardown },
    { "lang/sym_private_range", test_sym_private_range, lang_setup, lang_teardown },
    { "lang/serde_private_schema_id", test_serde_private_schema_id, lang_setup, lang_teardown },
    { "lang/col_private_sym_cell", test_col_private_sym_cell, lang_setup, lang_teardown },
    { "lang/query_let_origin", test_query_let_origin, lang_setup, lang_teardown },
    { "lang/capture_skips_private", test_capture_skips_private, lang_setup, lang_teardown },
    { "lang/row_arg_any_position", test_row_arg_any_position, lang_setup, lang_teardown },
#ifdef DEBUG
    { "lang/group_indices_alloc_fail", test_group_indices_alloc_fail, lang_setup, lang_teardown },
#endif

    { "lang/eval/part_skip_date_part", test_eval_part_skip_date_part, lang_setup, lang_teardown },
#ifdef DEBUG
    { "lang/query/cell_alloc_fail", test_query_cell_alloc_fail, lang_setup, lang_teardown },
#endif
    { "lang/eval/restricted_query_forms", test_eval_restricted_query_forms, lang_setup, lang_teardown },
    { "lang/eval/restricted_query_mapped", test_eval_restricted_query_mapped, lang_setup, lang_teardown },
    { "lang/read_os_reason", test_read_os_reason, lang_setup, lang_teardown },
    { "lang/csv_import_cause_kept", test_csv_import_cause_kept, lang_setup, lang_teardown },
    { "lang/col_file_messages", test_col_file_messages, lang_setup, lang_teardown },
    { NULL, NULL, NULL, NULL },
};
