/* Nested select composition: admission and serialized differential checks. */
#define _POSIX_C_SOURCE 200809L  /* setenv / unsetenv */
#include "test.h"
#include "lang/eval.h"
#include "lang/env.h"
#include "ops/internal.h"
#include "store/serde.h"
#include "core/runtime.h"
#include "ops/stream_sink.h"
#include "ops/cdfuse.h"
#include "core/pool.h"
#include <stdlib.h>
#if defined(__linux__)
#include <dirent.h>
#endif

extern ray_runtime_t* __RUNTIME;
static void setup(void) { ray_runtime_create(0, NULL); }
static void teardown(void) { ray_runtime_destroy(__RUNTIME); }

static void drop(ray_t* x) {
    if (x && RAY_IS_ERR(x)) ray_error_free(x);
    else if (x) ray_release(x);
}

/* `do` preserves evaluation but hides each literal nested select from the
 * rewrite. The reference exercises the old materializing execution path. */
static void materialized(const char* src, char* dst) {
    while (*src) {
        if (!strncmp(src, "from: (select", 13)) {
            memcpy(dst, "from: (do ", 10); dst += 10; src += 6;
            const char* start = src;
            int depth = 0;
            do { if (*src == '(') depth++; if (*src == ')') depth--; src++; } while (*src && depth);
            size_t len = (size_t)(src - start);
            char inner[4096];
            memcpy(inner, start, len); inner[len] = 0;
            materialized(inner, dst); dst += strlen(dst);
            *dst++ = ')';
        } else *dst++ = *src++;
    }
    *dst = 0;
}

static test_result_t test_select_merge_cases(void) {
    ray_t* t = ray_eval_str("(set T (table [a b k p s text] (list [0 1 1 0 1] [1 1 0 1 1] [0 1 0 1 0] [1.0 2.0 0Nf 4.0 5.0] [' alpha beta alpha beta] [\"\" \"a\" \"b\" \"a\" \"b\"])))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "fixture"); drop(t);
    t = ray_eval_str("(set T (take T 10000))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "multi-morsel fixture"); drop(t);
    const struct { const char* query; bool merge; } cases[] = {
        {"{from: (select {from: T where: (== a 1)}) where: (== b 1) total: (sum p)}", false},
        {"{from: (select {from: T where: (== a 1)}) where: (== b 1) by:k total: (sum p)}", true},
        {"{from: (select {from: T where: (== a 1) a:a b:b k:k p:p s:s text:text q:(* p 2)}) by:k total:(sum q)}", true},
        {"{from: (select {from: T where: (== a 1) p:p k:k}) take: 2}", true},
        {"{from: (select {from: T a:a b:b k:k p:p s:s text:text}) where:(== a 1) total:(sum p)}", true},
        {"{from: (select {from: T where:(== s 'beta)}) where:(== text \"b\") p:p s:s text:text}", true},
        {"{from: (select {from: T where:(== a 9)}) p:p s:s text:text}", true},
        {"{from: (select {from: T where:(== a 9) a:a p:p}) where:(> p 3) total:(sum p)}", false},
        {"{from: (select {from: T k:k q:(* p 2) r:(* q 3)}) by:k total:(sum r) asc:k}", true},
        {"{from: (select {from: T p:p q:(- p 0.7)}) where:(== p 0Nf) total:(sum q)}", false},
        {"{from: (select {from: T q:(+ a 1)}) total:(sum q)}", false},
        {"{from: (select {from: T z:p k:k}) total:(sum z)}", true},
        {"{from: (select {from: T z:p k:k}) total:(sum 'z)}", true},
        {"{from: (select {from: T k:k q:(* p 2)}) total:(sum q) desc:total take:1}", true},
        {"{from: (select {from: T k:k q:(* p 2)}) where:(> q 3)}", false},
        {"{from: (select {from: (select {from: T where:(== a 1)}) where:(== b 1)}) total:(sum p)}", false},
        {"{from: (select {from: T where:(== a 1)}) p:p desc:p take:2}", true},
        /* Aggregates/windows/length changes cannot move across an outer filter. */
        {"{from: (select {from: T p:p q:(- p (avg p))}) where:(> p 1) q:q}", false},
        {"{from: (select {from: T p:p q:(sums p)}) where:(> p 1) q:q}", false},
        {"{from: (select {from: T p:p q:(reverse p)}) where:(> p 1) q:q}", false},
        {"{from: (select {from: T p:p q:42}) where:(> p 1) q:q}", false},
        {"{from: (select {from: T p:p q:(/ p 0)}) where:(> p 1) q:q}", false},
        /* Preserve missing names, dropped outputs, lexical scope and errors. */
        {"{from: (select {from: T p:p}) a:a}", false},
        {"{from: (select {from: T p:p missing:missing}) p:p}", false},
        {"{from: (select {from: T p:p bad:(as 'I64 text)}) p:p}", false},
        {"{from: (select {from: T p:p q:(* p 2)}) p:p}", false},
        {"{from: (select {from: T p:p}) s:'a}", false},
        {"{from: (select {from: T p:p}) asc:a}", false},
        {"{from: (select {from: T p:p}) q:(sum a)}", false},
        {"{from: (select {from: T a:(+ a 1) p:p}) where:(== a 1) p:p}", false},
        {"{from: (select {from: T q:(* p 2)}) p:(+ q 1) r:q}", false},
        {"{from: (select {from: T p:p}) q:(+ p 1) r:(+ q 1)}", false},
        {"{from: (select {from: T take:2}) p:p}", false},
        {"{from: (select {from: T desc:p}) p:p}", false},
        {"{from: (select {from: T by:k total:(sum p)}) total:total}", false},
        {"{from: (select {from: T where:(== a 1)}) where:(== b 1) take:2}", false},
        {"{from: (select {from: (do T) where:(== a 1)}) p:p}", false},
        {"{from: (select {from: T p:p}) by:a total:(sum p)}", false},
        {"{from: (select {from: T p:p}) where:(> a 1) p:p}", false},
        {"{from: (select {from: T p:p s:s text:text q:(* p 2)}) where:(== text \"b\") take:3}", false},
        {"{from: (select {from: T where:(> p 3)}) take:3}", false},
    };
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        char src[4096], ref[8192];
        snprintf(src, sizeof(src), "(quote %s)", cases[i].query);
        ray_t* dict = ray_eval_str(src);
        TEST_ASSERT(dict && !RAY_IS_ERR(dict), "query AST");
        ray_t* plan = ray_select_merge_plan(dict);
        TEST_ASSERT_FMT((plan != NULL) == cases[i].merge, "admission case %zu: %s", i, cases[i].query);
        drop(plan); drop(dict);
        snprintf(src, sizeof(src), "(select %s)", cases[i].query);
        materialized(src, ref);
        ray_t* got = ray_eval_str(src);
        char got_error[512] = {0};
        if (RAY_IS_ERR(got) && ray_error_msg()) snprintf(got_error, sizeof(got_error), "%s", ray_error_msg());
        ray_t* want = ray_eval_str(ref);
        TEST_ASSERT_FMT(got && want && RAY_IS_ERR(got) == RAY_IS_ERR(want), "error parity case %zu", i);
        if (RAY_IS_ERR(got)) {
            TEST_ASSERT_FMT(got->slen == want->slen && !memcmp(got->sdata, want->sdata, got->slen), "error code case %zu", i);
            const char* want_error = ray_error_msg();
            TEST_ASSERT_FMT(!strcmp(got_error, want_error ? want_error : ""), "error message case %zu: %s / %s", i, got_error, want_error ? want_error : "");
        } else {
            ray_t* a = ray_ser(got), *b = ray_ser(want);
            TEST_ASSERT(a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b), "serialization");
            TEST_ASSERT_FMT(a->len == b->len && !memcmp(ray_data(a), ray_data(b), a->len), "result parity case %zu: %.1000s", i, src);
            drop(a); drop(b);
        }
        drop(got); drop(want);
    }
    PASS();
}

static test_result_t test_select_merge_scopes(void) {
    ray_t* t = ray_eval_str("(set T (table [a p] (list [0 1 1] [1.0 2.0 3.0])))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "fixture"); drop(t);
    t = ray_eval_str("(set T (take T 10000))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "multi-morsel fixture"); drop(t);
    ray_t* dict = ray_eval_str("(quote {from: (select {from:T where:(== a 1)}) where:(> p 0) by:a total:(sum p)})");
    TEST_ASSERT(dict && !RAY_IS_ERR(dict), "AST");
    ray_t* before = ray_ser(dict);
    const char* names[] = {"a", "p", "==", "select", "T"};
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        ray_env_push_scope();
        ray_t* v = ray_i64(42);
        ray_env_set_local(ray_sym_intern(names[i], strlen(names[i])), v);
        drop(v);
        ray_t* plan = ray_select_merge_plan(dict);
        TEST_ASSERT(!plan, "lexical/builtin shadow is a merge barrier");
        ray_env_pop_scope();
    }
    ray_t* plan = ray_select_merge_plan(dict);
    TEST_ASSERT(plan && !RAY_IS_ERR(plan), "ordinary query merges"); drop(plan);
    ray_t* after = ray_ser(dict);
    TEST_ASSERT(before && after && !RAY_IS_ERR(before) && !RAY_IS_ERR(after), "AST serialization");
    TEST_ASSERT(before->len == after->len && !memcmp(ray_data(before), ray_data(after), before->len), "rewrite leaves shared AST unchanged");
    drop(before); drop(after); drop(dict);
    /* A short alias chain can represent an exponentially large expression. */
    char source[2048];
    size_t len = (size_t)snprintf(source, sizeof(source), "(quote {from:(select {from:T q0:(+ p p)");
    for (int i = 1; i <= 20; i++)
        len += (size_t)snprintf(source + len, sizeof(source) - len, " q%d:(+ q%d q%d)", i, i - 1, i - 1);
    snprintf(source + len, sizeof(source) - len, "}) total:(sum q20)})");
    dict = ray_eval_str(source);
    TEST_ASSERT(dict && !RAY_IS_ERR(dict), "alias chain AST");
    plan = ray_select_merge_plan(dict);
    TEST_ASSERT(!plan, "bound alias expansion work"); drop(dict);
    ray_t* r = ray_eval_str("(do (set calls 0) (select {from:(select {from:(do (set calls (+ calls 1)) T) where:(== a 1)}) total:(sum p)}) calls)");
    TEST_ASSERT(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 1, "source evaluates once");
    drop(r);
    PASS();
}

static test_result_t test_select_merge_review(void) {
    ray_t* r = ray_eval_str("(set T (table [p b] (list (as 'F64 (til 20000)) (% (til 20000) 7))))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "ramp fixture"); drop(r);
    r = ray_eval_str("(set D (take (table [f] (list [1.7976931348623157e308 -1.7976931348623157e308 1.0])) 10002))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "overflow fixture"); drop(r);
    r = ray_eval_str("(set E (take (table [f g k] (list [1e300 1e10 -1e300 3.0] [1e300 2.0 1e300 4.0] [0 1 0 1])) 10000))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "product overflow fixture"); drop(r);
    r = ray_eval_str("(set M (take (table [i] (list [4611686018427387904 1])) 10000))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "mixed intermediate fixture"); drop(r);
    r = ray_eval_str("(set S (take T 10))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "small fixture"); drop(r);
    const struct { const char* query; bool merge; } cases[] = {
        {"{from: (select {from:D c:(+ f 1e300)}) total:(sum c)}", false},
        {"{from: (select {from:D c:(+ f 1e300)}) total:(avg c)}", false},
        {"{from: (select {from:E c:(* f g)}) total:(sum c)}", false},
        {"{from: (select {from:E c:(* f g)}) total:(avg c)}", false},
        {"{from: (select {from:E c:(* f f)}) total:(sum c)}", false},
        {"{from: (select {from:E k:k c:(* f g)}) by:k total:(sum c)}", false},
        {"{from: (select {from:E c:(* (* f 2) g)}) total:(sum c)}", false},
        {"{from: (select {from:M c:(* (* i 2) 1.0)}) total:(sum c)}", false},
        {"{from: (select {from:E c:(* f g)}) c:c}", true},
        {"{from: (select {from:T where:(== b 1)}) where:(> p 5) total:(sum p)}", false},
        {"{from: (select {from:T where:(< b 3)}) where:(> p 5) total:(avg p)}", false},
        {"{from: (select {from:T where:(== b 1)}) total:(sum p)}", false},
        {"{from: (select {from:T where:(> b 3)}) total:(count p)}", false},
        {"{from: (select {from:T where:(> p 19990.0)}) by:b total:(sum p)}", false},
        {"{from: (select {from:T where:(== p 15000.0)}) by:b total:(sum p)}", false},
        {"{from: (select {from:T where:(> p 20000.0)}) by:b total:(sum p)}", false},
        {"{from: (select {from:T where:(> p 20000.0)}) by:b p:p}", true},
        {"{from: (select {from:T where:(> p 19990.0)}) by:b p:p}", true},
        {"{from: (select {from:T where:(== p 63.0)}) by:b total:(sum p)}", true},
        {"{from: (select {from:T where:(== p 64.0)}) by:b total:(sum p)}", false},
        {"{from: (select {from: (select {from:T where:(> p 19990.0)}) by:b total:(sum p)}) total:total}", false},
        {"{from: (select {from:T q0:(* p 1.0001) q1:(+ q0 q0) q2:(+ q1 q1) q3:(+ q2 q2) q4:(+ q3 q3) q5:(+ q4 q4)}) where:(> q5 1) v:q5}", false},
        {"{from: (select {from:T q:(* p 2)}) a:q b:q}", false},
        {"{from: (select {from:S where:(> p 1)}) take:2}", false},
    };
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        char source[4096], reference[8192];
        snprintf(source, sizeof(source), "(quote %s)", cases[i].query);
        ray_t* dict = ray_eval_str(source);
        TEST_ASSERT(dict && !RAY_IS_ERR(dict), "review AST");
        ray_t* plan = ray_select_merge_plan(dict);
        TEST_ASSERT_FMT((plan != NULL) == cases[i].merge, "review admission case %zu", i);
        drop(plan); drop(dict);
        snprintf(source, sizeof(source), "(select %s)", cases[i].query);
        materialized(source, reference);
        ray_t* got = ray_eval_str(source), *want = ray_eval_str(reference);
        TEST_ASSERT_FMT(got && want && !RAY_IS_ERR(got) && !RAY_IS_ERR(want), "review query case %zu", i);
        ray_t* a = ray_ser(got), *b = ray_ser(want);
        TEST_ASSERT(a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b), "review serialization");
        TEST_ASSERT_FMT(a->len == b->len && !memcmp(ray_data(a), ray_data(b), a->len), "review result case %zu", i);
        drop(a); drop(b); drop(got); drop(want);
    }
    PASS();
}

/* A group-by over a row-local select streamed chunk by chunk
 * (select_stream_group): the answer is the materialised one, byte for
 * byte (serialized: values, types, null flags), over chunks of 4096 rows
 * (the least a string function maps by code: below it the row loop
 * interns its strings, chunk or not), and the shapes it does not take run
 * as written. */
static void stream_teardown(void) {
    ray_stream_test_chunk_rows(0);
    ray_stream_test_max_groups(0);
    ray_stream_test_sink_room(0);
    ray_stream_test_memo_room(0);
    ray_stream_test_room(0);
    teardown();
}

/* Each query streamed (streams[i]) or not, its answer the materialised
 * one: serialized bytes, each column's type and attributes, a SYM
 * column's vocabulary, or the same error and message; and, the reference
 * having run first, next to no runtime symbols added by the streamed run. */
static test_result_t stream_cases_ref(const char* const* queries, const bool* streams, size_t n,
                                      void (*ref)(const char*, char*)) {
    for (size_t i = 0; i < n; i++) {
        char source[4096], reference[8192];
        snprintf(source, sizeof(source), "(select %s)", queries[i]);
        ref(source, reference);
        /* the reference first: what it interns is there before the
         * streamed run, which then interns next to nothing */
        uint64_t runs0 = ray_stream_test_runs();
        ray_t* want = ray_eval_str(reference);
        char want_msg[512] = {0};
        if (want && RAY_IS_ERR(want) && ray_error_msg()) snprintf(want_msg, sizeof(want_msg), "%s", ray_error_msg());
        uint64_t runs1 = ray_stream_test_runs();
        uint32_t sym0 = ray_sym_count();
        ray_t* got = ray_eval_str(source);
        char got_msg[512] = {0};
        if (got && RAY_IS_ERR(got) && ray_error_msg()) snprintf(got_msg, sizeof(got_msg), "%s", ray_error_msg());
        uint32_t sym1 = ray_sym_count();
        uint64_t runs2 = ray_stream_test_runs();
        TEST_ASSERT_FMT(runs1 == runs0, "the reference runs as written, case %zu", i);
        TEST_ASSERT_FMT((runs2 - runs1 == 1) == streams[i], "stream admission case %zu: %s", i, queries[i]);
        TEST_ASSERT_FMT(sym1 - sym0 <= 64, "stream runtime symbols case %zu: +%u", i, (unsigned)(sym1 - sym0));
        TEST_ASSERT_FMT(got && want && RAY_IS_ERR(got) == RAY_IS_ERR(want), "stream error parity case %zu: %s", i,
                        got_msg);
        if (RAY_IS_ERR(got)) {
            TEST_ASSERT_FMT(!strcmp(ray_err_code(got), ray_err_code(want)) && !strcmp(got_msg, want_msg),
                            "stream error case %zu: %s / %s", i, got_msg, want_msg);
            drop(got); drop(want);
            continue;
        }
        ray_t* a = ray_ser(got), *b = ray_ser(want);
        TEST_ASSERT(a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b), "stream serialization");
        TEST_ASSERT_FMT(a->len == b->len && !memcmp(ray_data(a), ray_data(b), a->len),
                        "stream result case %zu: %s", i, queries[i]);
        drop(a); drop(b);
        TEST_ASSERT_FMT(got->type == RAY_TABLE && want->type == RAY_TABLE &&
                        ray_table_ncols(got) == ray_table_ncols(want), "stream table case %zu", i);
        for (int64_t c = 0; c < ray_table_ncols(got); c++) {
            ray_t* gc = ray_table_col_idx(got, c), *wc = ray_table_col_idx(want, c);
            TEST_ASSERT_FMT(gc->type == wc->type &&
                            (gc->attrs & ~RAY_ATTR_SLICE) == (wc->attrs & ~RAY_ATTR_SLICE),
                            "stream column %lld case %zu: type %d/%d attrs %02x/%02x", (long long)c, i,
                            gc->type, wc->type, gc->attrs, wc->attrs);
            if (gc->type == RAY_SYM) {
                /* the same vocabulary, or (a vocabulary each run makes of
                 * its own) one of the same size, neither the runtime's */
                struct ray_sym_domain_s *gd = ray_sym_vec_domain(gc), *wd = ray_sym_vec_domain(wc),
                                        *rt = ray_sym_runtime_domain();
                TEST_ASSERT_FMT(gd == wd || (gd != rt && wd != rt && ray_sym_domain_count(gd) == ray_sym_domain_count(wd)),
                                "stream column %lld case %zu: SYM vocabulary", (long long)c, i);
            }
        }
        drop(got); drop(want);
    }
    PASS();
}

static test_result_t stream_cases(const char* const* queries, const bool* streams, size_t n) {
    return stream_cases_ref(queries, streams, n, materialized);
}

static test_result_t test_select_stream_group(void) {
    ray_t* r = ray_eval_str(
        "(do (set i (til 20000))"
        " (set G (table [i k h s s2 u v w t d lk]"
        "  (list i (% i 5) (as 'I16 (% i 3))"
        "   (as 'SYM (take [\"p\" \"\" \"Q\" \"r\" \"P\" \"q\" \"x\"] 20000))"
        "   (as 'SYM (take [\"P\" \"q\" \"\" \"R\" \"p\" \"x\" \"Q\" \"y\" \"r\"] 20000))"
        "   (map (fn [j] (if (== 0 (% j 11)) 0Nl (% (* j 31) 1009))) i)"
        "   (as 'I32 (map (fn [j] (if (== 0 (% j 13)) 0N (% j 97))) i))"
        "   (as 'I16 (map (fn [j] (if (== 0 (% j 17)) 0N (% (* j 7) 23))) i))"
        "   (as 'SYMBOL (map (fn [j] (format \"Ab%\" (% (* j 7919) 600))) i))"
        "   (as 'DATE (% i 30))"
        "   (map (fn [j] (if (> j 17000) 9 (% j 2))) i)))) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "stream fixture"); drop(r);
    /* small sources never stream by size */
    {
        uint64_t runs0 = ray_stream_test_runs();
        ray_t* g = ray_eval_str("(select {from: (select {from: G k: k u: u}) by: k c: (count u) asc: k})");
        TEST_ASSERT(g && !RAY_IS_ERR(g) && ray_stream_test_runs() == runs0, "a small source runs as written");
        drop(g);
    }
    ray_stream_test_chunk_rows(4096);
    static const char* const queries[] = {
        /* the shape: keys from row-local outputs, counts and count distincts */
        "{from: (select {from: G m: (if (== (lower s) (lower s2)) 1 0) h: h u: u us: (upper s2) where: (and (!= s \"\") (!= s2 \"\"))}) by: [m h] c: (count u) users: (count (distinct u)) cs: (count (distinct us)) asc: [m h]}",
        "{from: (select {from: G m: (if (== (lower s) (lower s2)) 1 0) h: h u: u us: (upper s2) where: (and (!= s \"\") (!= s2 \"\"))}) by: [m h] c: (count u) users: (count (distinct u)) cs: (count (distinct us)) desc: [h m]}",
        /* no sort over every key: the groups' order is a strategy's, as written */
        "{from: (select {from: G m: (if (== (lower s) (lower s2)) 1 0) h: h u: u where: (!= s \"\")}) by: [m h] c: (count u) users: (count (distinct u))}",
        "{from: (select {from: G m: (if (== (lower s) (lower s2)) 1 0) h: h u: u where: (!= s \"\")}) by: [m h] c: (count u) asc: m}",
        /* SYM keys with a null, nullable sums, extremes and means */
        "{from: (select {from: G s: s v: v u: u w: w}) by: s sv: (sum v) mn: (min u) mx: (max w) av: (avg v) aw: (avg w) su: (sum u) c: (count u) asc: s}",
        "{from: (select {from: G s2: s2 h: h u: u t: t}) by: [s2 h] c: (count t) ds: (count (distinct t)) du: (count (distinct u)) mh: (max h) asc: [h s2]}",
        /* a by: dict: a rename and a computed key */
        "{from: (select {from: G np: (+ k 1) u: u}) by: {b: (if (>= np 4) 4 np)} c: (count u) d: (count (distinct u)) asc: b}",
        "{from: (select {from: G kk: k u: u}) by: {key: kk} c: (count u) d: (count (distinct u)) asc: key}",
        /* a group first seen in a late chunk, chunks the where: keeps none of */
        "{from: (select {from: G lk: (if (> i 19000) 7 lk) u: u where: (or (< i 3000) (> i 15000))}) by: lk c: (count u) mn: (min u) asc: lk}",
        /* the same with nothing but columns: the merged select (select_merge.c) takes it */
        "{from: (select {from: G lk: lk u: u where: (or (< i 3000) (> i 15000))}) by: lk c: (count u) mn: (min u) asc: lk}",
        /* a where: that keeps no row: run as written */
        "{from: (select {from: G u: u k: k where: (> i 1000000)}) by: k c: (count u) asc: k}",
        /* sorted by an aggregate first, then taken */
        "{from: (select {from: G k: k u: u}) by: k c: (count u) d: (count (distinct u)) desc: d asc: k take: 3}",
        /* the inner select without outputs: every column it keeps */
        "{from: (select {from: G where: (> k 1)}) by: [k h] c: (count u) d: (count (distinct s)) e: (count (distinct t)) asc: [k h]}",
        /* a DATE key, a count distinct of an upper of 600 strings */
        "{from: (select {from: G d: d ut: (upper t) v: v}) by: d c: (count v) n: (count (distinct ut)) sv: (sum v) asc: d}",
        /* STR keys from an `if` of literals, the "" one among them */
        "{from: (select {from: G pt: (if (like t \"Ab1*\") \"one\" (== s \"p\") \"pee\" (== s \"\") \"\" \"other\") u: u h: h}) by: [pt h] c: (count u) d: (count (distinct u)) desc: c asc: [pt h]}",
        "{from: (select {from: G pt: (if (== s2 \"\") \"none\" \"some\") k: k v: v}) by: pt c: (count v) av: (avg v) asc: pt}",
        /* groups whose values are all null; BOOL and DATE aggregates; a take
         * past the groups */
        "{from: (select {from: G g: (% i 11) u: u}) by: g su: (sum u) mn: (min u) mx: (max u) av: (avg u) c: (count u) d: (count (distinct u)) asc: g}",
        "{from: (select {from: G k: k b: (> h 0) d: d}) by: k mn: (min d) mx: (max d) sb: (sum b) ab: (avg b) mb: (max b) asc: k}",
        "{from: (select {from: G k: (+ k 0) u: u}) by: k c: (count u) asc: k take: 100}",
        /* an inner select that raises: run as written, its error */
        "{from: (select {from: G k: (+ k 0) x: (+ s 1)}) by: k c: (count x) asc: k}",
        /* not taken: an outer where:, an aggregate of an expression */
        "{from: (select {from: G k: k u: u}) where: (> u 3) by: k c: (count u) asc: k}",
        "{from: (select {from: G k: k u: u}) by: k c: (sum (* u 2)) asc: k}",
        /* nor outputs none of which reads a column (values, one row a chunk);
         * a constant beside a column is spread over the rows: taken */
        "{from: (select {from: G k: 1 u: 2 where: (> i 5)}) by: k c: (count u) asc: k}",
        "{from: (select {from: G k: (+ k 0) one: 1 u: 2 where: (> i 5)}) by: k c: (count u) s: (sum one) d: (count (distinct u)) asc: k}",
    };
    static const bool streams[] = {
        true, true, false, false, true, true, true, true, true, false, false, true, true, true, true, true,
        true, true, true, false, false, false, false, true,
    };
    _Static_assert(sizeof(queries) / sizeof(queries[0]) == sizeof(streams) / sizeof(streams[0]), "cases");
    test_result_t res = stream_cases(queries, streams, sizeof(queries) / sizeof(queries[0]));
    if (res.status != TEST_PASS) return res;
    /* chunks of many tasks: the sink's and the count distinct's parallel
     * passes */
    r = ray_eval_str("(set B (take G 300000))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "large fixture"); drop(r);
    ray_stream_test_chunk_rows(140000);
    static const char* const large[] = {
        "{from: (select {from: B m: (if (== (lower s) (lower s2)) 1 0) h: h u: u us: (upper s2) where: (and (!= s \"\") (!= s2 \"\"))}) by: [m h] c: (count u) users: (count (distinct u)) cs: (count (distinct us)) asc: [m h]}",
        "{from: (select {from: B pt: (if (like t \"Ab1*\") \"one\" (== s \"\") \"\" \"other\") u: u h: h v: v}) by: [pt h] c: (count u) d: (count (distinct u)) sv: (sum v) av: (avg v) desc: c asc: [pt h]}",
        /* a key of each chunk's own vocabulary: run as written */
        "{from: (select {from: B ut: (upper t) d: d u: u}) by: [ut d] c: (count u) du: (count (distinct u)) mn: (min u) asc: [ut d]}",
        /* their count distinct: the first chunk's vocabulary, the rest by string */
        "{from: (select {from: B ut: (upper t) d: d u: u}) by: d c: (count u) n: (count (distinct ut)) asc: d}",
    };
    static const bool large_streams[] = { true, true, false, true };
    res = stream_cases(large, large_streams, sizeof(large) / sizeof(large[0]));
    if (res.status != TEST_PASS) return res;
    ray_stream_test_chunk_rows(4096);
#if !defined(_WIN32)
    /* the same over a compressed splayed copy: encoded columns read by
     * range, SYM columns of their own file domains */
    r = ray_eval_str("(do (.sys.exec \"rm -rf /tmp/rf_test_stream_sel\")"
                     " (.db.splayed.set \"/tmp/rf_test_stream_sel/g2/\" G {compress: true})"
                     " (set H (.db.splayed.get \"/tmp/rf_test_stream_sel/g2/\")) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "splayed fixture"); drop(r);
    static const char* const splayed[] = {
        "{from: (select {from: H m: (if (== (lower s) (lower s2)) 1 0) h: h u: u us: (upper s2) where: (and (!= s \"\") (!= s2 \"\"))}) by: [m h] c: (count u) users: (count (distinct u)) cs: (count (distinct us)) asc: [m h]}",
        "{from: (select {from: H s: s v: v u: u w: w t: t}) by: s sv: (sum v) mn: (min u) mx: (max w) av: (avg v) c: (count u) d: (count (distinct t)) asc: s}",
        "{from: (select {from: H d: d t: t u: u}) by: [d t] c: (count u) du: (count (distinct u)) asc: [t d]}",
    };
    static const bool splayed_streams[] = { true, true, true };
    res = stream_cases(splayed, splayed_streams, sizeof(splayed) / sizeof(splayed[0]));
    if (res.status != TEST_PASS) return res;
    /* a file vocabulary of 70001 strings: a key in its own ids, and a
     * count distinct of its upper (each chunk's own vocabulary) interns
     * nothing in the runtime table */
    r = ray_eval_str("(do (set j (til 140000))"
                     " (set L (table [ls x] (list (as 'SYMBOL (map (fn [q] (format \"ls%\" (% (* q 7) 70001))) j)) (% j 3))))"
                     " (.db.splayed.set \"/tmp/rf_test_stream_sel/l2/\" L {compress: true})"
                     " (set LS (.db.splayed.get \"/tmp/rf_test_stream_sel/l2/\")) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "large vocabulary fixture"); drop(r);
    ray_stream_test_chunk_rows(16384);
    static const char* const vocab[] = {
        "{from: (select {from: LS ls: ls x: (+ x 0)}) by: [ls x] c: (count x) asc: [ls x] take: 4}",
        "{from: (select {from: LS up: (upper ls) x: (+ x 0)}) by: x c: (count up) n: (count (distinct up)) asc: x}",
        "{from: (select {from: LS up: (upper ls) k: (+ x 0)}) by: [up k] c: (count k) asc: [up k] take: 4}",
    };
    static const bool vocab_streams[] = { true, true, false };
    res = stream_cases(vocab, vocab_streams, sizeof(vocab) / sizeof(vocab[0]));
    r = ray_eval_str("(.sys.exec \"rm -rf /tmp/rf_test_stream_sel\")");
    drop(r);
    if (res.status != TEST_PASS) return res;
#endif
    /* refused after some chunks: more groups than the sink keeps (the
     * late group 9 of lk past a cap of 2), from the first chunk (5 of k
     * past 3); the query runs as written */
    ray_stream_test_chunk_rows(4096);
    ray_stream_test_max_groups(2);
    static const char* const refused[] = {
        "{from: (select {from: G lk: (+ lk 0) u: u}) by: lk c: (count u) d: (count (distinct u)) asc: lk}",
    };
    static const bool refused_streams[] = { false };
    res = stream_cases(refused, refused_streams, 1);
    ray_stream_test_max_groups(3);
    if (res.status == TEST_PASS) {
        static const char* const refused2[] = {
            "{from: (select {from: G k: (+ k 0) u: u}) by: k c: (count u) asc: k}",
        };
        res = stream_cases(refused2, refused_streams, 1);
    }
    ray_stream_test_max_groups(0);
    if (res.status != TEST_PASS) return res;
    PASS();
}

/* A select straight over a table: the reference reads its table through
 * (do T), which the direct stream does not take. */
static void direct_ref(const char* src, char* dst) {
    const char* p = strstr(src, "{from: ");
    if (!p) { strcpy(dst, src); return; }
    p += 7;
    const char* e = p;
    while ((*e >= 'A' && *e <= 'Z') || (*e >= 'a' && *e <= 'z') || (*e >= '0' && *e <= '9')) e++;
    size_t head = (size_t)(p - src);
    memcpy(dst, src, head);
    dst += head;
    dst += sprintf(dst, "(do %.*s)", (int)(e - p), p);
    strcpy(dst, e);
}

/* A select straight over a table whose keys are computed or whose
 * aggregates count distinct values streams as the nested select of its
 * columns (select_stream_direct): the answer is the one as written, byte
 * for byte; keys that are columns and plain aggregates, an aggregate of an
 * expression, no sort over every key: as written. */
static test_result_t test_select_stream_direct(void) {
    ray_t* r = ray_eval_str(
        "(do (set i (til 20000))"
        " (set G (table [i k h s u v w d]"
        "  (list i (% i 5) (as 'I16 (% i 3))"
        "   (as 'SYM (take [\"p\" \"\" \"Q\" \"r\" \"P\" \"q\" \"x\"] 20000))"
        "   (map (fn [j] (if (== 0 (% j 11)) 0Nl (% (* j 31) 1009))) i)"
        "   (as 'I32 (map (fn [j] (if (== 0 (% j 13)) 0N (% j 97))) i))"
        "   (as 'I16 (map (fn [j] (if (== 0 (% j 17)) 0N (% (* j 7) 23))) i))"
        "   (as 'DATE (+ 4000 (% (* i 7) 45)))))) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "direct fixture"); drop(r);
    ray_stream_test_chunk_rows(4096);
    static const char* const queries[] = {
        /* a day of the month key, a count distinct, a where: */
        "{from: G by: {dy: (dd d)} cnt: (count d) users: (count (distinct u)) where: (> h 0) asc: dy}",
        "{from: G by: {dk: (% k 3)} c: (count u) d: (count (distinct u)) asc: dk}",
        /* a null key from an expression */
        "{from: G by: {uk: (% u 7)} c: (count v) d: (count (distinct w)) mx: (max w) asc: uk}",
        "{from: G by: [k h] d: (count (distinct s)) c: (count u) where: (!= s \"\") desc: d asc: [k h] take: 3}",
        "{from: G by: {dk: (% k 3) hh: h} c: (count u) av: (avg v) asc: [hh dk]}",
        /* as written: column keys (a count distinct beside them or not),
         * an aggregate of an expression, no sort over every key */
        "{from: G by: k d: (count (distinct u)) sv: (sum v) asc: k}",
        "{from: G by: k c: (count u) sv: (sum v) asc: k}",
        "{from: G by: {dk: (% k 3)} c: (sum (* u 2)) asc: dk}",
        "{from: G by: {dk: (% k 3)} c: (count u) d: (count (distinct u))}",
        "{from: G by: {dk: (% k 3)} c: (count u) asc: c}",
    };
    static const bool streams[] = { true, true, true, false, true, false, false, false, false, false };
    _Static_assert(sizeof(queries) / sizeof(queries[0]) == sizeof(streams) / sizeof(streams[0]), "cases");
    test_result_t res = stream_cases_ref(queries, streams, sizeof(queries) / sizeof(queries[0]), direct_ref);
    if (res.status != TEST_PASS) return res;
    /* a local of the code around the select: an atom in the where:, one of
     * a column's name read by a key, an aggregate or a nested select's
     * output, as written (the chunk selects take no local) */
    static const char* const locals[][2] = {
        { "(do (let thr 40) (select {from: G by: {dk: (% k 3)} c: (count u) where: (> u thr) asc: dk}))",
          "(do (let thr 40) (select {from: (do G) by: {dk: (% k 3)} c: (count u) where: (> u thr) asc: dk}))" },
        { "(do (let u 2) (select {from: G by: {dk: (% k 3)} c: (count u) d: (count (distinct v)) asc: dk}))",
          "(do (let u 2) (select {from: (do G) by: {dk: (% k 3)} c: (count u) d: (count (distinct v)) asc: dk}))" },
        { "(do (let k 0) (select {from: G by: {kk: k hh: (% u 3)} c: (count u) asc: [kk hh]}))",
          "(do (let k 0) (select {from: (do G) by: {kk: k hh: (% u 3)} c: (count u) asc: [kk hh]}))" },
        { "(do (let u 2) (select {from: (select {from: G m: u}) by: m c: (count m) asc: m}))",
          "(do (let u 2) (select {from: (do (select {from: (do G) m: u})) by: m c: (count m) asc: m}))" },
    };
    for (size_t i = 0; i < sizeof(locals) / sizeof(locals[0]); i++) {
        ray_t* want = ray_eval_str(locals[i][1]);
        char want_msg[512] = {0};
        if (want && RAY_IS_ERR(want) && ray_error_msg()) snprintf(want_msg, sizeof(want_msg), "%s", ray_error_msg());
        uint64_t runs0 = ray_stream_test_runs();
        ray_t* got = ray_eval_str(locals[i][0]);
        char got_msg[512] = {0};
        if (got && RAY_IS_ERR(got) && ray_error_msg()) snprintf(got_msg, sizeof(got_msg), "%s", ray_error_msg());
        TEST_ASSERT_FMT(ray_stream_test_runs() == runs0, "local case %zu streamed", i);
        TEST_ASSERT_FMT(got && want && RAY_IS_ERR(got) == RAY_IS_ERR(want), "local case %zu: %s / %s", i,
                        got_msg, want_msg);
        if (RAY_IS_ERR(got)) {
            TEST_ASSERT_FMT(!strcmp(got_msg, want_msg), "local case %zu: %s / %s", i, got_msg, want_msg);
        } else {
            ray_t* a = ray_ser(got), *b = ray_ser(want);
            TEST_ASSERT(a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b), "local serialization");
            TEST_ASSERT_FMT(a->len == b->len && !memcmp(ray_data(a), ray_data(b), a->len), "local case %zu", i);
            drop(a); drop(b);
        }
        drop(got); drop(want);
    }
    PASS();
}

/* A direct select streams only where the select as written would cross
 * the room: its where:'s selection (six bytes a row kept at its peak, none
 * for rows kept in whole morsels; a sample's share) and, not lowered, its
 * calls' columns over every row; then its computed
 * keys (a text `if` key a byte a row, any other 8) over every row, or over
 * the rows gathered when the where: keeps at most a quarter of them.  No
 * chunk size, a room of 4 MB over 2.2M rows: each streamed or not, its
 * answer the one as written. */
static test_result_t test_select_stream_room(void) {
    ray_t* r = ray_eval_str("(do (set j (til 2200000)) (set R (table [k u s] (list (% j 7) (% (* j 13) 50021)"
                            " (as 'SYM (as 'STR (% j 1000)))))) (set flag 1) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "room fixture"); drop(r);
    static const char* const queries[] = {
        /* a computed key, 8 bytes a row: 17.6 MB */
        "{from: R by: {m: (% k 3)} c: (count u) asc: m}",
        /* under a where: that keeps next to no row: a few kilobytes */
        "{from: R by: {m: (% k 3)} c: (count u) where: (== u 7) asc: m}",
        /* under a where: that keeps every row */
        "{from: R by: {m: (% k 3)} c: (count u) where: (>= u 0) asc: m}",
        /* under a where: that keeps an eighth of the rows: gathered (k, u
         * and the key, 24 bytes a row kept) 6.9 MB */
        "{from: R by: {m: (% k 3)} c: (count u) where: (< u 6500) asc: m}",
        /* a where: that raises: as written */
        "{from: R by: {m: (% k 3)} c: (count u) where: (> (+ u \"a\") 0) asc: m}",
        /* a text key: a byte a row, 2.2 MB */
        "{from: R by: {m: (if (> u 5) \"big\" \"small\")} c: (count u) asc: m}",
        /* a where: the plan does not lower, which keeps 1.1% of the rows:
         * its substr and compare are columns as long as the table (8 bytes
         * a row and a byte: 19.8 MB) */
        "{from: R by: {m: (% k 3)} c: (count u) where: (== (substr s 0 2) \"12\") asc: m}",
        /* a text key under a where: that keeps every row: the key's 2.2
         * MB, the selection no more than its flags */
        "{from: R by: {m: (if (> u 5) \"big\" \"small\")} c: (count u) where: (>= u 0) asc: m}",
        /* ... and under one that keeps 90% of the rows, scattered: the
         * selection's 11.9 MB */
        "{from: R by: {m: (if (> u 5) \"big\" \"small\")} c: (count u) where: (< u 45019) asc: m}",
    };
    static const bool streams[] = { true, false, true, true, false, false, true, false, true };
    _Static_assert(sizeof(queries) / sizeof(queries[0]) == sizeof(streams) / sizeof(streams[0]), "cases");
    ray_stream_test_chunk_rows(0);
    ray_stream_test_room(INT64_C(4) << 20);
    test_result_t res = stream_cases_ref(queries, streams, sizeof(queries) / sizeof(queries[0]), direct_ref);
    ray_stream_test_room(0);
    if (res.status != TEST_PASS) return res;
    /* as written, the grouping evaluates the key over every row unless the
     * where: keeps at most a quarter of them; then it gathers the columns
     * it reads (k and u, 16 bytes a row) over the rows kept and the key over
     * those; the where:'s selection takes six bytes a row kept.  A where:
     * keeping 30%: the key over every row, 17.6 MB, and 4 (past a 12 MB
     * room, within 24); one keeping 10%: 0.22M rows of 24 bytes, 5.3 MB,
     * and 1.3 (past 5 MB, within 12).  One keeping 90%: the text key's 2.2
     * MB and 11.9 (past 8 MB, where two bytes a row kept would not be) */
    static const struct { const char* q; int64_t room; bool streams; } shares[] = {
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 15006) asc: m}", INT64_C(12) << 20, true },
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 15006) asc: m}", INT64_C(24) << 20, false },
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 5002) asc: m}", INT64_C(5) << 20, true },
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 5002) asc: m}", INT64_C(12) << 20, false },
        { "{from: R by: {m: (if (> u 5) \"big\" \"small\")} c: (count u) where: (< u 45019) asc: m}",
          INT64_C(8) << 20, true },
        /* between a quarter and a half kept, gathered or not as the rows
         * lie: the larger, at 40% the gathered 21.1 MB over the key's 17.6,
         * and 5.3 (past 24 MB, within 32) */
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 20008) asc: m}", INT64_C(24) << 20, true },
        { "{from: R by: {m: (% k 3)} c: (count u) where: (< u 20008) asc: m}", INT64_C(32) << 20, false },
        /* a where: that reads no column, a global's test: every row or
         * none, sampled over a column of the table */
        { "{from: R by: {m: (% k 3)} c: (count u) where: (== flag 1) asc: m}", INT64_C(4) << 20, true },
        { "{from: R by: {m: (% k 3)} c: (count u) where: (== flag 2) asc: m}", INT64_C(4) << 20, false },
    };
    for (size_t i = 0; i < sizeof(shares) / sizeof(shares[0]); i++) {
        ray_stream_test_room(shares[i].room);
        res = stream_cases_ref(&shares[i].q, &shares[i].streams, 1, direct_ref);
        ray_stream_test_room(0);
        if (res.status != TEST_PASS) return res;
    }
    r = ray_eval_str("(do (set j 0) (set R 0) (set flag 0) 0)");
    drop(r);
    PASS();
}

/* Each query streamed with its count distincts spilling (the spill file
 * written to), its answer the materialised one. */
static test_result_t spill_cases(const char* const* queries, size_t n) {
    static const bool yes[] = { true };
    for (size_t i = 0; i < n; i++) {
        int64_t sp0 = ray_cd_stream_test_spill_bytes();
        test_result_t res = stream_cases(&queries[i], yes, 1);
        if (res.status != TEST_PASS) return res;
        TEST_ASSERT_FMT(ray_cd_stream_test_spill_bytes() > sp0, "spilled, case %zu: %s", i, queries[i]);
    }
    PASS();
}

#if defined(__linux__)
/* The descriptors the process holds open. */
static int open_fds(void) {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    return n;
}
#endif

/* A sink past its room streams all the same: its count distincts write
 * partitions of their sets to a spill file and count them back at the end,
 * the answer the materialised one; a cancel anywhere leaves no file open;
 * with no spill file to be had, the query runs as written. */
static test_result_t test_select_stream_spill(void) {
    /* four workers: the dumps' and read-backs' buffers (counted in the
     * room) the same on every box */
    ray_pool_destroy();
    TEST_ASSERT(ray_pool_init_total(4) == RAY_OK, "a pool of four");
    ray_t* r = ray_eval_str(
        "(do (set i (til 20000))"
        " (set G (table [i k h s s2 u v w t d]"
        "  (list i (% i 5) (as 'I16 (% i 3))"
        "   (as 'SYM (take [\"p\" \"\" \"Q\" \"r\" \"P\" \"q\" \"x\"] 20000))"
        "   (as 'SYM (take [\"P\" \"q\" \"\" \"R\" \"p\" \"x\" \"Q\" \"y\" \"r\"] 20000))"
        "   (map (fn [j] (if (== 0 (% j 11)) 0Nl (% (* j 31) 1009))) i)"
        "   (as 'I32 (map (fn [j] (if (== 0 (% j 13)) 0N (% j 97))) i))"
        "   (as 'I16 (map (fn [j] (if (== 0 (% j 17)) 0N (% (* j 7) 23))) i))"
        "   (as 'SYMBOL (map (fn [j] (format \"Ab%\" (% (* j 7919) 600))) i))"
        "   (as 'DATE (% i 30))))) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "spill fixture"); drop(r);
    static const char* const queries[] = {
        /* count distincts of I64, I32 and I16 values with nulls, a SYM
         * value and a STR one, beside counts, sums, means and extremes */
        "{from: (select {from: G m: (if (== (lower s) (lower s2)) 1 0) h: h u: u us: (upper s2) where: (and (!= s \"\") (!= s2 \"\"))}) by: [m h] c: (count u) users: (count (distinct u)) cs: (count (distinct us)) asc: [m h]}",
        "{from: (select {from: G k: k i: i u: u v: v w: w}) by: k di: (count (distinct i)) du: (count (distinct u)) dv: (count (distinct v)) dw: (count (distinct w)) su: (sum u) av: (avg v) mn: (min w) mx: (max u) c: (count v) asc: k}",
        /* SYM keys with a null, a SYM value, a DATE one */
        "{from: (select {from: G s: s s2: s2 t: t d: d i: i}) by: [s s2] dt: (count (distinct t)) dd: (count (distinct d)) di: (count (distinct i)) c: (count t) desc: [s2 s]}",
        /* a computed key, many groups of few pairs, and a take */
        "{from: (select {from: G g: (% i 997) i: i u: u}) by: g di: (count (distinct i)) du: (count (distinct u)) mn: (min u) asc: g take: 50}",
        /* one group: every pair of a value in it */
        "{from: (select {from: G one: (* k 0) i: i}) by: one di: (count (distinct i)) c: (count i) asc: one}",
        /* a SYM value of each chunk's own vocabulary: the sink's own strings */
        "{from: (select {from: G k: k ut: (upper t)}) by: k n: (count (distinct ut)) asc: k}",
    };
    ray_stream_test_chunk_rows(4096);
    /* next to no room for the sets: every growth writes them out first */
    ray_stream_test_sink_room(INT64_C(1) << 17);
    test_result_t res = spill_cases(queries, sizeof(queries) / sizeof(queries[0]));
    if (res.status != TEST_PASS) return res;
    /* chunks of many tasks: the dumps and the rebuild on the pool */
    r = ray_eval_str("(do (set j (til 300000)) (set B (table [j k u] (list j (% j 7) (% (* j 13) 50021)))) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "large spill fixture"); drop(r);
    ray_stream_test_chunk_rows(140000);
    ray_stream_test_sink_room(INT64_C(4) << 20);
    {
        static const char* const large[] = {
            "{from: (select {from: B k: k j: j u: u}) by: k dj: (count (distinct j)) du: (count (distinct u)) s: (sum u) asc: k}",
            "{from: (select {from: B k: (% j 3) j: j}) by: k dj: (count (distinct j)) asc: k}",
        };
        res = spill_cases(large, sizeof(large) / sizeof(large[0]));
        if (res.status != TEST_PASS) return res;
    }
    /* room for the sets' last doubling but a part: those partitions are
     * written once, the rest counted in memory */
    ray_stream_test_sink_room(INT64_C(6) << 20);
    {
        static const char* const mix[] = {
            "{from: (select {from: B k: (% j 3) j: j}) by: k dj: (count (distinct j)) asc: k}",
        };
        int64_t c0[3], c1[3];
        ray_cd_stream_test_counts(c0);
        res = spill_cases(mix, 1);
        if (res.status != TEST_PASS) return res;
        ray_cd_stream_test_counts(c1);
        TEST_ASSERT_FMT(c1[0] > c0[0] && c1[1] > c0[1], "partitions written %lld, kept in memory %lld",
                        (long long)(c1[0] - c0[0]), (long long)(c1[1] - c0[1]));
    }
    ray_stream_test_sink_room(INT64_C(1) << 17);
    {
        static const char* const large0[] = {
            "{from: (select {from: B k: k j: j u: u}) by: k dj: (count (distinct j)) du: (count (distinct u)) asc: k}",
        };
        res = spill_cases(large0, 1);
        if (res.status != TEST_PASS) return res;
    }
    /* a cancel before every third dispatch: a cancel error or the answer,
     * and never a spill file left open; some cancels after a spill, some
     * stopping the read-back (a room below the sets' least footprint and
     * the workers' buffers: every set written each chunk, read back a
     * partition a dispatch) */
    ray_stream_test_chunk_rows(4096);
    ray_stream_test_sink_room(INT64_C(1) << 19);
    {
        const char* q = "(select {from: (select {from: G k: k i: i}) by: k di: (count (distinct i)) asc: k})";
        ray_t* want = ray_eval_str("(select {from: (do (select {from: G k: k i: i})) by: k di: (count (distinct i)) asc: k})");
        TEST_ASSERT(want && !RAY_IS_ERR(want), "cancel reference");
        ray_t* wb = ray_ser(want);
        drop(want);
        TEST_ASSERT(wb && !RAY_IS_ERR(wb), "cancel reference serialized");
#if defined(__linux__)
        int fds0 = open_fds();
#endif
        int64_t c0[3];
        ray_cd_stream_test_counts(c0);
        int cancelled = 0, spilled_cancels = 0;
        for (uint32_t k = 1; k <= 3000; k += 3) {
            uint64_t skips = ray_pool_skips(ray_pool_get());
            int64_t sp0 = ray_cd_stream_test_spill_bytes();
            ray_pool_test_cancel_at(k, false);
            ray_t* got = ray_eval_str(q);
            ray_pool_test_cancel_at(0, false);
            ray_clear_interrupt();
#if defined(__linux__)
            int fds = open_fds();
            if (fds != fds0) { drop(got); drop(wb); }
            TEST_ASSERT_FMT(fds == fds0, "cancel at dispatch %u: %d descriptors open, %d before", k, fds, fds0);
#endif
            if (!got || RAY_IS_ERR(got)) {
                bool is_cancel = got && strcmp(ray_err_code(got), "cancel") == 0;
                drop(got);
                if (!is_cancel) drop(wb);
                TEST_ASSERT_FMT(is_cancel, "cancel at dispatch %u: an error other than cancel", k);
                cancelled++;
                spilled_cancels += ray_cd_stream_test_spill_bytes() > sp0;
                continue;
            }
            ray_t* gb = ray_ser(got);
            drop(got);
            bool same = gb && !RAY_IS_ERR(gb) && gb->len == wb->len && !memcmp(ray_data(gb), ray_data(wb), wb->len);
            drop(gb);
            if (!same) drop(wb);
            TEST_ASSERT_FMT(same, "cancel at dispatch %u: not the answer", k);
            if (!ray_pool_skipped(ray_pool_get(), skips)) break;
        }
        drop(wb);
        int64_t c1[3];
        ray_cd_stream_test_counts(c1);
        TEST_ASSERT_FMT(cancelled > 0 && spilled_cancels > 0 && c1[2] > c0[2],
                        "cancels %d, after a spill %d, in the read-back %lld", cancelled, spilled_cancels,
                        (long long)(c1[2] - c0[2]));
    }
    /* more groups, states and strings than the room (which they cannot
     * spill): run as written */
    ray_stream_test_sink_room(INT64_C(1) << 14);
    {
        static const char* const fixed[] = {
            "{from: (select {from: G g: (% i 997) u: u}) by: g c: (count u) mn: (min u) d: (count (distinct u)) asc: g}",
        };
        static const bool no[] = { false };
        res = stream_cases(fixed, no, 1);
        if (res.status != TEST_PASS) return res;
    }
    ray_stream_test_sink_room(INT64_C(1) << 17);
#if !defined(_WIN32)
    /* no spill file to be had: the query runs as written */
    {
        const char* prev = getenv("RAY_HEAP_SWAP");
        char saved[512] = {0};
        bool had = prev != NULL;
        if (had) snprintf(saved, sizeof saved, "%s", prev);
        setenv("RAY_HEAP_SWAP", "/nonexistent/rf_test_stream_spill", 1);
        static const char* const nofile[] = {
            "{from: (select {from: G k: k i: i u: u}) by: k di: (count (distinct i)) du: (count (distinct u)) asc: k}",
        };
        static const bool no[] = { false };
        res = stream_cases(nofile, no, 1);
        if (had) setenv("RAY_HEAP_SWAP", saved, 1);
        else unsetenv("RAY_HEAP_SWAP");
        if (res.status != TEST_PASS) return res;
    }
#endif
    PASS();
}

/* A streamed group-by's string values per code (ray_str_code_memo_open):
 * kept across the chunks, so each code a value reads is evaluated once
 * over the query, as the select run as written evaluates it, however many
 * chunks name it; the answers the materialised ones (nulls of str-find,
 * the null symbol, a where: per code, keys over such values); the memo
 * freed at every exit, a cancel among them; and one past its room leaves
 * the chunks to evaluate their codes each, as before. */
static test_result_t test_select_stream_memo(void) {
    ray_pool_destroy();
    TEST_ASSERT(ray_pool_init_total(4) == RAY_OK, "a pool of four");
    /* 700 URLs (the null symbol among them), each named in every chunk:
     * none, two or four parameters */
    ray_t* r = ray_eval_str(
        "(do (set i (til 40000))"
        " (set P (map (fn [k] (if (== 0 (% k 97)) \"\""
        "   (== 0 (% k 3)) (format \"http://s%.com/p%\" (% k 37) k)"
        "   (== 1 (% k 3)) (format \"http://s%.com/p%?a=%&b=%\" (% k 37) k (% k 11) k)"
        "   (format \"http://s%.com/p%?a=%&b=%&c=%&d=%\" (% k 37) k k (% k 5) k (% k 7)))) (til 700)))"
        " (set M (table [i u v] (list i (as 'SYM (at P (% (* i 7919) 700))) (% (* i 31) 1009)))) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "memo fixture"); drop(r);
    ray_stream_test_chunk_rows(4096);
    static const char* const queries[] = {
        /* parameters counted by a strlen of a replace, a where: of a
         * str-find, a key of an `if` over them */
        "{from: (select {from: M np: (+ (- (strlen u) (strlen (replace u \"&\" \"\"))) 1) v: v where: (not (nil? (str-find u \"?\")))}) by: {n: (if (>= np 3) 3 np)} c: (count v) s: (sum v) d: (count (distinct v)) asc: n}",
        /* a null str-find (no "&", the null symbol) a key; lengths summed */
        "{from: (select {from: M f: (str-find u \"&\") l: (strlen u) v: v}) by: f c: (count v) sl: (sum l) mn: (min l) asc: f}",
        /* a key that is a predicate per code, of the inner output u */
        "{from: (select {from: M u: u v: v}) by: {hq: (if (nil? (str-find u \"?\")) 0 1)} c: (count v) mx: (max v) asc: hq}",
        "{from: (select {from: M v: v k: (% v 5) where: (like u \"*p1*\")}) by: k c: (count v) asc: k}",
        /* few rows a chunk past the where: (a value of the rows it keeps) */
        "{from: (select {from: M l: (strlen (replace u \"&\" \"\")) v: v where: (== 0 (% i 97))}) by: l c: (count v) asc: l}",
        /* values past an I32 (evaluated again in each chunk) beside small ones */
        "{from: (select {from: M w: (if (nil? (str-find u \"?\")) (strlen u) (* (strlen u) 4000000000)) v: v}) by: w c: (count v) asc: w}",
        /* values an I16 holds and values it does not (the memo widened to
         * I32 after the first chunk), nulls among them */
        "{from: (select {from: M w: (* (str-find u \"&\") 1500) v: v}) by: w c: (count v) sv: (sum v) asc: w}",
    };
    static const bool streams[] = { true, true, true, true, true, true, true };
    _Static_assert(sizeof(queries) / sizeof(queries[0]) == sizeof(streams) / sizeof(streams[0]), "cases");
    test_result_t res = stream_cases(queries, streams, sizeof(queries) / sizeof(queries[0]));
    if (res.status != TEST_PASS) return res;
    TEST_ASSERT(ray_string_str_code_memo_bytes() == 0, "the memos freed");
    /* each code evaluated once: as many entries as the select run as
     * written evaluates, the memo serving the codes' later chunks */
    const char* q1 = "(select {from: (select {from: M v: v k: (% v 5) where: (not (nil? (str-find u \"?\")))}) by: k c: (count v) asc: k})";
    const char* q1m = "(select {from: (do (select {from: M v: v k: (% v 5) where: (not (nil? (str-find u \"?\")))})) by: k c: (count v) asc: k})";
    int64_t e0 = ray_string_str_code_evals();
    r = ray_eval_str(q1m);
    TEST_ASSERT(r && !RAY_IS_ERR(r), "as written"); drop(r);
    int64_t e1 = ray_string_str_code_evals(), h1 = ray_string_str_code_memo_hits();
    r = ray_eval_str(q1);
    TEST_ASSERT(r && !RAY_IS_ERR(r), "streamed"); drop(r);
    int64_t e2 = ray_string_str_code_evals(), h2 = ray_string_str_code_memo_hits();
    TEST_ASSERT_FMT(e1 - e0 > 0 && e2 - e1 == e1 - e0 && h2 - h1 > 0,
                    "entries evaluated: %lld as written, %lld streamed, %lld from the memo", (long long)(e1 - e0),
                    (long long)(e2 - e1), (long long)(h2 - h1));
    /* and the same however the rows are chunked */
    char q0[1024];
    snprintf(q0, sizeof q0, "(select %s)", queries[0]);
    int64_t ev[2];
    for (int k = 0; k < 2; k++) {
        ray_stream_test_chunk_rows(k ? 12288 : 4096);
        int64_t a = ray_string_str_code_evals();
        r = ray_eval_str(q0);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "chunked"); drop(r);
        ev[k] = ray_string_str_code_evals() - a;
    }
    TEST_ASSERT_FMT(ev[0] == ev[1] && ev[0] > 0, "entries evaluated in chunks of 4096: %lld, of 12288: %lld",
                    (long long)ev[0], (long long)ev[1]);
    ray_stream_test_chunk_rows(4096);
    /* a cancel before every second dispatch: a cancel error or the
     * answer, and no memo left; some cancels after the memo served */
    {
        ray_t* want = ray_eval_str(q0);
        TEST_ASSERT(want && !RAY_IS_ERR(want), "cancel reference");
        ray_t* wb = ray_ser(want);
        drop(want);
        TEST_ASSERT(wb && !RAY_IS_ERR(wb), "cancel reference serialized");
        int cancelled = 0, served = 0;
        for (uint32_t k = 1; k <= 2000; k += 2) {
            uint64_t skips = ray_pool_skips(ray_pool_get());
            int64_t hits0 = ray_string_str_code_memo_hits();
            ray_pool_test_cancel_at(k, false);
            ray_t* got = ray_eval_str(q0);
            ray_pool_test_cancel_at(0, false);
            ray_clear_interrupt();
            int64_t left = ray_string_str_code_memo_bytes();
            if (left != 0) { drop(got); drop(wb); }
            TEST_ASSERT_FMT(left == 0, "cancel at dispatch %u: %lld memo bytes left", k, (long long)left);
            if (!got || RAY_IS_ERR(got)) {
                bool is_cancel = got && strcmp(ray_err_code(got), "cancel") == 0;
                drop(got);
                if (!is_cancel) drop(wb);
                TEST_ASSERT_FMT(is_cancel, "cancel at dispatch %u: an error other than cancel", k);
                cancelled++;
                served += ray_string_str_code_memo_hits() > hits0;
                continue;
            }
            ray_t* gb = ray_ser(got);
            drop(got);
            bool same = gb && !RAY_IS_ERR(gb) && gb->len == wb->len && !memcmp(ray_data(gb), ray_data(wb), wb->len);
            drop(gb);
            if (!same) drop(wb);
            TEST_ASSERT_FMT(same, "cancel at dispatch %u: not the answer", k);
            if (!ray_pool_skipped(ray_pool_get(), skips)) break;
        }
        drop(wb);
        TEST_ASSERT_FMT(cancelled > 0 && served > 0, "cancels %d, after the memo served %d", cancelled, served);
    }
    /* no room for a memo: each chunk evaluates its codes, the answers the
     * same */
    ray_stream_test_memo_room(1);
    res = stream_cases(queries, streams, sizeof(queries) / sizeof(queries[0]));
    if (res.status != TEST_PASS) return res;
    {
        int64_t a = ray_string_str_code_evals(), h = ray_string_str_code_memo_hits();
        r = ray_eval_str(q1);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "streamed without a memo"); drop(r);
        TEST_ASSERT_FMT(ray_string_str_code_evals() - a > e1 - e0 && ray_string_str_code_memo_hits() == h,
                        "without a memo: %lld entries evaluated", (long long)(ray_string_str_code_evals() - a));
    }
    ray_stream_test_memo_room(0);
#if !defined(_WIN32)
    /* a file vocabulary: the memo holds its domain until the stream ends */
    r = ray_eval_str("(do (.sys.exec \"rm -rf /tmp/rf_test_stream_memo\")"
                     " (.db.splayed.set \"/tmp/rf_test_stream_memo/m/\" M {compress: true})"
                     " (set MS (.db.splayed.get \"/tmp/rf_test_stream_memo/m/\")) 0)");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "splayed memo fixture"); drop(r);
    static const char* const splayed[] = {
        "{from: (select {from: MS np: (+ (- (strlen u) (strlen (replace u \"&\" \"\"))) 1) v: v where: (not (nil? (str-find u \"?\")))}) by: {n: (if (>= np 3) 3 np)} c: (count v) s: (sum v) d: (count (distinct v)) asc: n}",
        "{from: (select {from: MS f: (str-find u \"&\") l: (strlen u) v: v}) by: f c: (count v) sl: (sum l) mn: (min l) asc: f}",
    };
    static const bool splayed_streams[] = { true, true };
    int64_t h0 = ray_string_str_code_memo_hits();
    res = stream_cases(splayed, splayed_streams, 2);
    int64_t hs = ray_string_str_code_memo_hits() - h0;
    r = ray_eval_str("(.sys.exec \"rm -rf /tmp/rf_test_stream_memo\")");
    drop(r);
    if (res.status != TEST_PASS) return res;
    TEST_ASSERT_FMT(hs > 0, "a file vocabulary's memo served %lld", (long long)hs);
#endif
    TEST_ASSERT(ray_string_str_code_memo_bytes() == 0, "the memos freed");
    PASS();
}

static void stream_spill_teardown(void) {
    ray_pool_test_cancel_at(0, false);
    ray_clear_interrupt();
    ray_pool_destroy();
    (void)ray_pool_init_total(0);
    stream_teardown();
}

const test_entry_t select_merge_entries[] = {
    {"select_merge/cases", test_select_merge_cases, setup, teardown},
    {"select_merge/scopes", test_select_merge_scopes, setup, teardown},
    {"select_merge/review", test_select_merge_review, setup, teardown},
    {"select_merge/stream_group", test_select_stream_group, setup, stream_teardown},
    {"select_merge/stream_direct", test_select_stream_direct, setup, stream_teardown},
    {"select_merge/stream_room", test_select_stream_room, setup, stream_teardown},
    {"select_merge/stream_spill", test_select_stream_spill, setup, stream_spill_teardown},
    {"select_merge/stream_memo", test_select_stream_memo, setup, stream_spill_teardown},
    {NULL, NULL, NULL, NULL},
};
