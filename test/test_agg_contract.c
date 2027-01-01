/* Scalar/grouped semantic contracts, independent of optimized admission.
 * Baseline census: docs/aggregation-type-census.csv. Extend this table when
 * language semantics change; adding a vtable alone must not change it. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* posix_fadvise, fdatasync */
#endif
#include "test.h"
#include "test_rfl.h"
#include "ops/agg_engine.h"
#include "ops/agg_registry.h"
#include "store/serde.h"      /* ray_ser: answers compared byte for byte */
#include "core/pool.h"
#include "core/platform.h"
#include "page_cache.h"   /* ray_test_file_refaults: the fault budgets */
#include "mem/heap.h"
#include "ops/fused_pred.h"
#include "ops/cdfuse.h"
#include "ops/internal.h"
#include "lang/internal.h"
#include "lang/env.h"
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_compress: a compressed symfile */
#include "store/enccol.h"   /* ray_enccol_of: decoded bytes of a generation-2 column */
#include "store/col.h"      /* ray_col_save_gen */
#include <math.h>
#include <stdlib.h>

static ray_runtime_t* contract_runtime;
static uint32_t contract_cores;
static void contract_setup(void) {
    contract_runtime = ray_runtime_create(0, NULL);
    contract_cores = ray_pool_total_workers(ray_pool_get());
    ray_agg_engine_v2 = true;
    ray_agg_first_n = true;
    agg_route_reset();
}
static void contract_teardown(void) {
    ray_agg_engine_v2 = true;
    ray_agg_first_n = true;
    ray_agg_tablestack = true;
    ray_agg_radix_wave_bytes = 0;
    ray_agg_radix_spill = 0;
    ray_select_if_coded_off_for_test(false);
    ray_select_if_sym_codes_off_for_test(false);
    ray_str_code_off_for_test(false);
    ray_str_code_round_ranks_set_for_test(0);
    ray_runtime_destroy(contract_runtime);
    if (ray_pool_total_workers(ray_pool_get()) != contract_cores) {
        ray_pool_destroy();
        ray_pool_init_total(contract_cores);
    }
}

static const char* const unary_names[] = {
    "count", "sum", "avg", "min", "max", "first", "last", "prod",
    "var", "var_pop", "stddev", "dev", "all", "any", "med"
};
static const struct {
    int8_t input;
    int8_t output[15];  /* 0: deliberately illegal, otherwise logical vector type */
} unary_contracts[] = {
    { RAY_BOOL, { RAY_I64, RAY_I64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_BOOL, RAY_BOOL, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_U8, { RAY_I64, RAY_I64, RAY_F64, RAY_U8, RAY_U8, RAY_U8, RAY_U8, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_I16, { RAY_I64, RAY_I64, RAY_F64, RAY_I16, RAY_I16, RAY_I16, RAY_I16, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_I32, { RAY_I64, RAY_I64, RAY_F64, RAY_I32, RAY_I32, RAY_I32, RAY_I32, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_I64, { RAY_I64, RAY_I64, RAY_F64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_F32, { RAY_I64, RAY_F64, RAY_F64, RAY_F32, RAY_F32, RAY_F32, RAY_F32, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_F64, { RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
    { RAY_DATE, { RAY_I64, 0, RAY_F64, RAY_DATE, RAY_DATE, RAY_DATE, RAY_DATE, 0, RAY_F64, RAY_F64, RAY_F64, RAY_F64, 0, 0, RAY_F64 } },
    { RAY_TIME, { RAY_I64, RAY_TIME, RAY_F64, RAY_TIME, RAY_TIME, RAY_TIME, RAY_TIME, 0, RAY_F64, RAY_F64, RAY_F64, RAY_F64, 0, 0, RAY_F64 } },
    { RAY_TIMESTAMP, { RAY_I64, 0, RAY_F64, RAY_TIMESTAMP, RAY_TIMESTAMP, RAY_TIMESTAMP, RAY_TIMESTAMP, 0, RAY_F64, RAY_F64, RAY_F64, RAY_F64, 0, 0, RAY_F64 } },
    { RAY_GUID, { RAY_I64, 0, 0, RAY_GUID, RAY_GUID, RAY_GUID, RAY_GUID, 0, 0, 0, 0, 0, 0, 0, 0 } },
    { RAY_SYM, { RAY_I64, 0, 0, RAY_SYM, RAY_SYM, RAY_SYM, RAY_SYM, 0, 0, 0, 0, 0, 0, 0, 0 } },
    { RAY_STR, { RAY_I64, 0, 0, RAY_STR, RAY_STR, RAY_STR, RAY_STR, 0, 0, 0, 0, 0, 0, 0, 0 } },
    { RAY_LIST, { RAY_I64, RAY_I64, RAY_F64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_F64, RAY_F64, RAY_F64, RAY_F64, RAY_BOOL, RAY_BOOL, RAY_F64 } },
};

static ray_t* contract_fixture(int8_t type) {
    if (type == RAY_GUID) return ray_eval_str("(guid 4)");
    if (type == RAY_SYM) return ray_eval_str("['b 'a 'b 'c]");
    if (type == RAY_STR) return ray_eval_str("[\"b\" \"a\" \"b\" \"c\"]");
    if (type == RAY_LIST) return ray_eval_str("(list 1 2 3 4)");
    ray_t* v = ray_vec_new(type, 4);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = 4;
    for (int i = 0; i < 4; i++) {
        switch (type) {
            case RAY_BOOL: ((uint8_t*)ray_data(v))[i] = i % 2; break;
            case RAY_U8: ((uint8_t*)ray_data(v))[i] = i + 1; break;
            case RAY_I16: ((int16_t*)ray_data(v))[i] = i + 1; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME:
                ((int32_t*)ray_data(v))[i] = i + 1; break;
            case RAY_I64: case RAY_TIMESTAMP:
                ((int64_t*)ray_data(v))[i] = i + 1; break;
            case RAY_F32: ((float*)ray_data(v))[i] = (float)i + 1.25f; break;
            case RAY_F64: ((double*)ray_data(v))[i] = (double)i + 1.25; break;
        }
    }
    return v;
}

static test_result_t test_unary_contracts(void) {
    for (size_t t = 0; t < sizeof(unary_contracts)/sizeof(unary_contracts[0]); t++) {
        const int8_t type = unary_contracts[t].input;
        ray_t* v = contract_fixture(type);
        TEST_ASSERT_NOT_NULL(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(v));
        TEST_ASSERT_EQ_I(v->type, type);
        ray_env_set(ray_sym_intern("v", 1), v);
        ray_release(v);
        ray_t* init = ray_eval_str("(set t (table [k v] (list [0 0 1 1] v)))");
        TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
        for (size_t a = 0; a < sizeof(unary_names)/sizeof(unary_names[0]); a++) {
            char source[256];
            snprintf(source, sizeof(source),
                "(at (select {from:t by:k s:(%s v) asc:k}) 's)", unary_names[a]);
            ray_t* got = ray_eval_str(source);
            int8_t output = unary_contracts[t].output[a];
            if (!output) {
                bool error = RAY_IS_ERR(got);
                if (error) ray_error_free(got); else ray_release(got);
                TEST_ASSERT_FMT(error, "%s(%s) grouped must reject input",
                                unary_names[a], ray_type_name(type));
                snprintf(source, sizeof(source), "(%s v)", unary_names[a]);
                got = ray_eval_str(source);
                error = RAY_IS_ERR(got);
                if (error) ray_error_free(got); else ray_release(got);
                TEST_ASSERT_FMT(error, "%s(%s) scalar must reject input",
                                unary_names[a], ray_type_name(type));
                continue;
            }
            TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "%s(%s) grouped failed",
                            unary_names[a], ray_type_name(type));
            TEST_ASSERT_FMT(got->type == output && got->len == 2,
                            "%s(%s): got %s, expected %s[2]",
                            unary_names[a], ray_type_name(type),
                            ray_type_name(got->type), ray_type_name(output));
            for (int64_t group = 0; group < 2; group++) {
                snprintf(source, sizeof(source), "(%s (at v [%lld %lld]))",
                         unary_names[a], (long long)(2*group), (long long)(2*group+1));
                ray_t* want = ray_eval_str(source);
                TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s scalar failed", source);
                ray_t* idx = ray_i64(group);
                ray_t* cell = ray_at_fn(got, idx); ray_release(idx);
                TEST_ASSERT_FMT(cell->type == want->type, "%s: grouped/scalar type mismatch", source);
                bool equal;
                if (cell->type == -RAY_F64) {
                    equal = (isnan(cell->f64) && isnan(want->f64)) ||
                            fabs(cell->f64 - want->f64) <= 1e-12;
                } else {
                    ray_t* eq = ray_eq_fn(cell, want);
                    equal = eq && eq->type == -RAY_BOOL && eq->b8;
                    ray_release(eq);
                }
                ray_release(cell); ray_release(want);
                TEST_ASSERT_FMT(equal, "%s(%s), group %lld differs from scalar slice",
                                unary_names[a], ray_type_name(type), (long long)group);
            }
            ray_release(got);
        }
    }
    PASS();
}

/* F32 extrema keep their width through every grouped execution family, not
 * only the default v2 route.  Routes 1 and 2 force the legacy direct-array
 * and hash/radix ladders used by mapped, selected, and fallback queries. */
static test_result_t test_f32_extrema_routes(void) {
    ray_t* init = ray_eval_str(
        "(set f32rt (table [g x] (list [0 0 1 1] (as 'F32 [2.5 0Nf -3.5 4.5]))))");
    TEST_ASSERT_NOT_NULL(init); TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
    const float expected[][2] = {{2.5f, -3.5f}, {2.5f, 4.5f},
                                 {2.5f, -3.5f}, {2.5f, 4.5f}};
    for (int route = 0; route <= 2; route++) {
        ray_group_test_route(route);
        ray_t* got = ray_eval_str(
            "(select {mn:(min x) mx:(max x) f:(first x) l:(last x) "
            "from:f32rt by:g asc:g})");
        ray_group_test_route(0);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "F32 grouped route %d failed", route);
        TEST_ASSERT_EQ_I(ray_table_nrows(got), 2);
        for (int c = 0; c < 4; c++) {
            ray_t* col = ray_table_get_col_idx(got, c + 1);
            TEST_ASSERT_FMT(col && col->type == RAY_F32,
                            "F32 grouped route %d column %d type", route, c);
            const float* d = ray_data(col);
            TEST_ASSERT_TRUE(d[0] == expected[c][0] && d[1] == expected[c][1]);
        }
        ray_release(got);
    }
    PASS();
}

/* The legacy direct-array loops under a where: prefetch the slot of a row
 * ahead, which may be a row the selection drops (#1482).  The key range is
 * planned over the kept rows only, so a dropped row's slot can lie outside
 * it: the prefetch formed a pointer outside the slot arrays (UBSan: pointer
 * overflow), and a dropped key far from the range overflowed the composite
 * slot arithmetic (UBSan: signed overflow).  The slot is now computed
 * modulo 2^64 and prefetched only when in range; the skipped prefetches are
 * counted (agg_route_stats().da_prefetch_skipped), so a build without
 * sanitizers checks it too.  Every dropped row's key lies outside the
 * range: 0 in the single-key table (kept keys are 50000 or more), and
 * -9e18 in the two-key one.  Route 1 forces the legacy route; its groups
 * match the default route's. */
static test_result_t test_dense_key_prefetch_where(void) {
    ray_t* init = ray_eval_str(
        "(set pfw (% (til 2000) 51)) "
        "(set pfd (* (<= pfw 5) -9000000000000000000)) "
        "(set pft (table [v k w] (list (til 2000) "
        "(* (> pfw 5) (+ 50000 (% (* (til 2000) 7919) 60000))) pfw))) "
        "(set pfm (table [v k k2 w] (list (til 2000) "
        "(+ pfd (* (> pfw 5) (+ 50000 (% (* (til 2000) 7919) 3000)))) "
        "(+ pfd (* (> pfw 5) (+ 100 (% (til 2000) 7)))) pfw)))");
    TEST_ASSERT_NOT_NULL(init); TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
    static const struct { const char* q; int nk; int64_t groups; } cases[] = {
        { "(select {s: (sum v) from: pft by: k where: (> w 5)})", 1, 1760 },
        { "(select {s: (sum v) from: pfm by: [k k2] where: (> w 5)})", 2, 1760 },
    };
    for (size_t t = 0; t < sizeof(cases) / sizeof(cases[0]); t++) {
        ray_group_test_route(1);
        agg_route_reset();
        ray_t* got = ray_eval_str(cases[t].q);
        agg_route_stats_t st = agg_route_stats();
        ray_group_test_route(0);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_TABLE, "%s: error", cases[t].q);
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_LEGACY] >= 1, "%s: legacy route did not run", cases[t].q);
        TEST_ASSERT_FMT(st.da_prefetch_skipped > 0, "%s: no out-of-range prefetch skipped", cases[t].q);
        ray_t* want = ray_eval_str(cases[t].q);
        TEST_ASSERT_TRUE(want && !RAY_IS_ERR(want) && want->type == RAY_TABLE);
        TEST_ASSERT_EQ_I(ray_table_nrows(got), cases[t].groups);
        TEST_ASSERT_EQ_I(ray_table_nrows(want), cases[t].groups);
        /* the same groups: the sums, and the sums weighted by each key */
        int64_t gs = 0, ws = 0, gk[2] = { 0, 0 }, wk[2] = { 0, 0 };
        const int64_t* gsd = ray_data(ray_table_get_col_idx(got, cases[t].nk));
        const int64_t* wsd = ray_data(ray_table_get_col_idx(want, cases[t].nk));
        for (int k = 0; k < cases[t].nk; k++) {
            const int64_t* gkd = ray_data(ray_table_get_col_idx(got, k));
            const int64_t* wkd = ray_data(ray_table_get_col_idx(want, k));
            for (int64_t i = 0; i < cases[t].groups; i++) {
                TEST_ASSERT_TRUE(gkd[i] >= 100);
                gk[k] += gkd[i] * gsd[i]; wk[k] += wkd[i] * wsd[i];
            }
            TEST_ASSERT_EQ_I(gk[k], wk[k]);
        }
        for (int64_t i = 0; i < cases[t].groups; i++) { gs += gsd[i]; ws += wsd[i]; }
        TEST_ASSERT_EQ_I(gs, ws);
        ray_release(got); ray_release(want);
    }
    ray_release(ray_eval_str("(set pft 0) (set pfm 0) (set pfw 0) (set pfd 0)"));
    PASS();
}

/* A NaN payload whose HAS_NULLS bit was lost (a producer that skipped the
 * flag) must not pin an extreme at NaN: the reduction kernel itself skips
 * it, so no scalar shortcut is needed in front of the DAG. */
static test_result_t test_f32_extrema_unflagged_nan(void) {
    const int64_t n = 20000;
    ray_t* v = ray_vec_new(RAY_F32, n); v->len = n;
    float* d = ray_data(v);
    for (int64_t i = 0; i < n; i++) d[i] = (float)((i * 37) % 1000) - 400.0f;
    d[0] = NAN; d[7] = NAN;
    TEST_ASSERT_FALSE(v->attrs & RAY_ATTR_HAS_NULLS);
    ray_env_set(ray_sym_intern("f32unflagged", 12), v);
    ray_release(v);
    ray_t* mn = ray_eval_str("(min f32unflagged)");
    ray_t* mx = ray_eval_str("(max f32unflagged)");
    TEST_ASSERT_FMT(mn && mn->type == -RAY_F32 && mn->f64 == -400.0, "min: %s", mn ? "wrong value" : "null");
    TEST_ASSERT_FMT(mx && mx->type == -RAY_F32 && mx->f64 == 599.0, "max: %s", mx ? "wrong value" : "null");
    ray_release(mn); ray_release(mx);
    PASS();
}

/* Same F32 and F64 inputs at a size where route 2 takes the radix finalizer
 * (radix_phase3_fn) and route 0 the v2 emitters: 400k rows, 100k groups.
 * Every F32 answer must be an F32 column holding the F64 answer narrowed,
 * with nulls in the same places.  The last two groups carry an infinite
 * element: it is the null, never a value clamped to +-3.40e+38. */
static test_result_t test_f32_extrema_large_routes(void) {
    const int64_t n = 400000, groups = 100000;
    ray_t* g = ray_vec_new(RAY_I64, n + 4); g->len = n + 4;
    ray_t* xf = ray_vec_new(RAY_F32, n + 4); xf->len = n + 4;
    ray_t* xd = ray_vec_new(RAY_F64, n + 4); xd->len = n + 4;
    for (int64_t i = 0; i < n; i++) {
        ((int64_t*)ray_data(g))[i] = (i * 7919) % groups;
        double v = (double)((i * 31) % 2003) - 1000.0 + 0.25;
        bool nul = i % 11 == 0;
        ((float*)ray_data(xf))[i] = nul ? NAN : (float)v;
        ((double*)ray_data(xd))[i] = nul ? NAN : v;
        if (nul) { ray_vec_set_null(xf, i, true); ray_vec_set_null(xd, i, true); }
    }
    /* group `groups`: {+inf, 2.0}; group `groups + 1`: {-inf, +inf} */
    const double tail[4] = { INFINITY, 2.0, -INFINITY, INFINITY };
    for (int k = 0; k < 4; k++) {
        ((int64_t*)ray_data(g))[n + k] = groups + k / 2;
        ((float*)ray_data(xf))[n + k] = (float)tail[k];
        ((double*)ray_data(xd))[n + k] = tail[k];
    }
    ray_t* tf = ray_table_new(2);
    tf = ray_table_add_col(tf, ray_sym_intern("g", 1), g);
    tf = ray_table_add_col(tf, ray_sym_intern("x", 1), xf);
    ray_t* td = ray_table_new(2);
    td = ray_table_add_col(td, ray_sym_intern("g", 1), g);
    td = ray_table_add_col(td, ray_sym_intern("x", 1), xd);
    ray_release(g); ray_release(xf); ray_release(xd);
    ray_env_set(ray_sym_intern("f32big", 6), tf);
    ray_env_set(ray_sym_intern("f64big", 6), td);
    ray_release(tf); ray_release(td);
    static const char* const names[] = { "min", "max", "first", "last" };
    for (int route = 0; route <= 2; route++) {
        ray_group_test_route(route);
        ray_t* got[2];
        for (int w = 0; w < 2; w++) {
            ray_t* r = ray_eval_str(w == 0
                ? "(select {mn:(min x) mx:(max x) f:(first x) l:(last x) from:f32big by:g asc:g})"
                : "(select {mn:(min x) mx:(max x) f:(first x) l:(last x) from:f64big by:g asc:g})");
            TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "route %d width %d failed", route, w);
            got[w] = r;
        }
        ray_group_test_route(0);
        TEST_ASSERT_EQ_I(ray_table_nrows(got[0]), groups + 2);
        TEST_ASSERT_EQ_I(ray_table_nrows(got[1]), groups + 2);
        int64_t bad = 0;
        for (int c = 1; c <= 4; c++) {
            ray_t* cf = ray_table_get_col_idx(got[0], c);
            ray_t* cd = ray_table_get_col_idx(got[1], c);
            TEST_ASSERT_FMT(cf && cf->type == RAY_F32, "route %d %s: type %d", route, names[c - 1], cf ? cf->type : -1);
            TEST_ASSERT_EQ_I(cd->type, RAY_F64);
            const float* df = ray_data(cf);
            const double* dd = ray_data(cd);
            for (int64_t i = 0; i < cf->len; i++) {
                bool nf = ray_vec_is_null(cf, i), nd = ray_vec_is_null(cd, i);
                if (nf != nd || (!nf && (double)df[i] != dd[i])) bad++;
                if (c <= 2 && !nf && fabsf(df[i]) > 1.0e6f) bad++;   /* min/max: no clamped inf */
            }
        }
        TEST_ASSERT_FMT(bad == 0, "route %d: %lld mismatches against the F64 answers", route, (long long)bad);
        ray_release(got[0]); ray_release(got[1]);
    }
    PASS();
}

/* Exercise the direct serial emitter against scalar language semantics,
 * including states with no rows, no live rows, and wrapped/null results. */
static test_result_t test_native_streaming_output(void) {
    const uint16_t ops[] = { OP_COUNT, OP_SUM, OP_AVG, OP_MIN, OP_MAX, OP_FIRST,
        OP_LAST, OP_PROD, OP_VAR, OP_VAR_POP, OP_STDDEV, OP_STDDEV_POP, OP_ALL, OP_ANY, OP_MEDIAN };
    const uint32_t gids[] = { 0, 0, 1, 1 };
    for (size_t t = 0; t < 10; t++) {
        int8_t type = unary_contracts[t].input;
        for (int shape = 0; shape < 3; shape++) {
            ray_t* v = contract_fixture(type);
            if (shape == 1 && type != RAY_BOOL && type != RAY_U8) {
                for (int i = 0; i < 4; i++) ray_vec_set_null(v, i, true);
            } else if (shape == 2) {
                if (type == RAY_I64) {
                    int64_t* d = ray_data(v);
                    d[0] = INT64_MAX; d[1] = 1; d[2] = INT64_MAX; d[3] = 2;
                } else if (type == RAY_TIME) {
                    int32_t* d = ray_data(v);
                    d[0] = INT32_MAX; d[1] = 1; d[2] = INT32_MAX; d[3] = 2;
                } else if (type == RAY_F64) {
                    double* d = ray_data(v);
                    d[0] = 1e308; d[1] = 1e308; d[2] = INFINITY; d[3] = -INFINITY;
                }
            }
            ray_env_set(ray_sym_intern("v", 1), v);
            for (size_t a = 0; a < sizeof(ops)/sizeof(ops[0]); a++) {
                /* Integer grouped statistics intentionally retain wrapped
                 * sum-of-squares semantics; scalar variance uses another
                 * algorithm. Overflow here tests sum/product output only. */
                if (shape == 2 && ops[a] != OP_SUM && ops[a] != OP_PROD) continue;
                const agg_vtable_t* vt = agg_resolve(ops[a], type);
                if (!vt || vt->kind != ACC_STREAMING) continue;
                ray_t* out = agg_run_one(vt, v, gids, 4, 3, 0);
                TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
                for (int g = 0; g < 3; g++) {
                    /* Non-nullable extrema have no representable empty vector
                     * cell; real grouping never emits an absent group. */
                    if (g == 2 && (type == RAY_BOOL || type == RAY_U8) &&
                            (ops[a] == OP_MIN || ops[a] == OP_MAX)) continue;
                    char source[128];
                    if (g == 2) snprintf(source, sizeof(source), "(%s (take v 0))", unary_names[a]);
                    else snprintf(source, sizeof(source), "(%s (at v [%d %d]))", unary_names[a], 2*g, 2*g+1);
                    /* Grouped product is null when there are no live rows. */
                    ray_t* want = ops[a] == OP_PROD && (g == 2 ||
                        (shape == 1 && type != RAY_BOOL && type != RAY_U8))
                        ? ray_typed_null(-vt->out_type) : ray_eval_str(source);
                    TEST_ASSERT_NOT_NULL(want); TEST_ASSERT_FALSE(RAY_IS_ERR(want));
                    ray_t* index = ray_i64(g);
                    ray_t* got = ray_at_fn(out, index); ray_release(index);
                    TEST_ASSERT_EQ_I(got->type, want->type);
                    bool same;
                    if (want->type == -RAY_F64)
                        same = (isnan(got->f64) && isnan(want->f64)) ||
                            fabs(got->f64 - want->f64) <= 1e-12 * fmax(1.0, fabs(want->f64));
                    else {
                        ray_t* gs = ray_fmt(got, 0); ray_t* ws = ray_fmt(want, 0);
                        same = strcmp(ray_str_ptr(gs), ray_str_ptr(ws)) == 0;
                        ray_release(gs); ray_release(ws);
                    }
                    if (RAY_ATOM_IS_NULL(want)) TEST_ASSERT_TRUE(out->attrs & RAY_ATTR_HAS_NULLS);
                    ray_release(got); ray_release(want);
                    TEST_ASSERT_FMT(same, "native %s/%s shape %d group %d", unary_names[a], ray_type_name(type), shape, g);
                }
                ray_release(out);
            }
            ray_release(v);
        }
    }
    PASS();
}

/* Registry presence and execution admission are different contracts: buffered
 * I64/F64 vtables exist today, but must not silently pass streaming admission. */
static test_result_t test_registry_admission_contracts(void) {
    const uint16_t operations[] = {
        OP_COUNT, OP_SUM, OP_MIN, OP_MAX, OP_AVG, OP_VAR, OP_VAR_POP,
        OP_STDDEV, OP_STDDEV_POP, OP_FIRST, OP_LAST, OP_PROD, OP_ALL, OP_ANY,
        OP_MEDIAN, OP_TOP_N, OP_BOT_N, OP_QUANTILE, OP_MODE,
        OP_PEARSON_CORR, OP_COV, OP_SCOV, OP_WSUM, OP_WAVG
    };
    for (size_t t = 0; t < sizeof(unary_contracts)/sizeof(unary_contracts[0]); t++) {
        int8_t type = unary_contracts[t].input;
        ray_t* v = contract_fixture(type);
        TEST_ASSERT_NOT_NULL(v);
        ray_t* k = ray_eval_str("[0 0 1 1]");
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), k);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), v);
        ray_release(k); ray_release(v);
        for (size_t a = 0; a < sizeof(operations)/sizeof(operations[0]); a++) {
            uint16_t op = operations[a];
            bool numeric = type == RAY_BOOL || type == RAY_U8 || type == RAY_I16 ||
                type == RAY_I32 || type == RAY_I64 || type == RAY_F32 || type == RAY_F64;
            bool wide_numeric = type == RAY_I64 || type == RAY_F64;
            bool binary = agg_is_binary_agg(op);
            bool buffered = op == OP_MEDIAN || op == OP_TOP_N || op == OP_BOT_N;
            bool temporal = type == RAY_DATE || type == RAY_TIME || type == RAY_TIMESTAMP;
            bool registered = op == OP_COUNT ||
                ((op == OP_MIN || op == OP_MAX || op == OP_AVG ||
                  op == OP_VAR || op == OP_VAR_POP || op == OP_STDDEV ||
                  op == OP_STDDEV_POP) && (numeric || temporal)) ||
                (op == OP_SUM && (numeric || type == RAY_TIME)) ||
                (op == OP_PROD && numeric) ||
                (buffered && wide_numeric) ||
                ((op == OP_ALL || op == OP_ANY || binary) && numeric);
            const agg_vtable_t* vt = agg_resolve(op, type);
            TEST_ASSERT_FMT((vt != NULL) == registered, "registry %u/%s changed", op, ray_type_name(type));
            if (vt && vt->kind == ACC_STREAMING)
                TEST_ASSERT_FMT(vt->finalize_value != NULL,
                                "streaming %u/%s must emit native values", op, ray_type_name(type));
            ray_graph_t* graph = ray_graph_new(tbl);
            ray_op_t* keys[] = { ray_scan(graph, "k") };
            ray_op_t* ins[] = { ray_scan(graph, "v") };
            int64_t param[] = { op == OP_TOP_N || op == OP_BOT_N ? 2 : 0 };
            ray_op_t* group = ray_group_build(graph, keys, 1, &op, ins,
                                               binary ? ins : NULL, param, 1);
            bool indexed = ((op == OP_FIRST || op == OP_LAST) && (numeric || temporal || type == RAY_GUID || type == RAY_SYM || type == RAY_STR || type == RAY_LIST)) ||
                ((op == OP_MIN || op == OP_MAX) && (type == RAY_GUID || type == RAY_SYM || type == RAY_STR)) ||
                ((op == OP_MEDIAN || op == OP_QUANTILE) && (numeric || temporal)) ||
                ((op == OP_MODE || op == OP_TOP_N || op == OP_BOT_N) && (numeric || temporal || type == RAY_GUID || type == RAY_SYM || type == RAY_STR));
            agg_v2_reason_t want = indexed ? AGG_V2_ADMITTED : !registered ? AGG_V2_AGG_TYPE
                : buffered ? AGG_V2_BUFFERED : AGG_V2_ADMITTED;
            TEST_ASSERT_FMT(agg_v2_admission(graph, group, tbl) == want,
                            "admission %u/%s differs", op, ray_type_name(type));
            TEST_ASSERT_EQ_I(agg_v2_can_handle(graph, group, tbl), want == AGG_V2_ADMITTED);
            ray_graph_free(graph);
        }
        ray_release(tbl);
    }
    /* Pure inspection must not fabricate any execution. */
    agg_route_stats_t stats = agg_route_stats();
    for (int i = 0; i < AGG_ROUTE_COUNT; i++) TEST_ASSERT_EQ_I(stats.routes[i], 0);
    PASS();
}

/* A single-expression `by:` over one SYM column with few distinct symbols
 * is evaluated once per symbol (agg_route_stats().key_domain_evals); a
 * positional expression, a two-column expression, a shadowed builtin and a
 * table below the row gate all take the row-wise key. */
static test_result_t test_derived_key_per_symbol_route(void) {
    static const char* const setup =
        "(set i (til 8192)) "
        "(set s (as 'SYMBOL (map (fn [k] (format \"h%.x\" (% k 16))) i))) "
        "(set v (as 'F64 (% i 7))) "
        "(set T (table [s v] (list s v))) "
        "(set T3 (take T 3000)) "
        /* u: one row in four repeats 16 values, the rest are unique — a
         * near-unique column as a whole (3/4 + distinct in the probe), a
         * 16-value one over the rows `(== w 0)` selects */
        "(set j (til 16384)) "
        "(set u (as 'SYMBOL (map (fn [k] (if (== 0 (% k 4)) (format \"h%.x\" (% k 16)) (format \"u%.y\" k))) j))) "
        "(set TU (table [u w v] (list u (% j 4) (as 'F64 (% j 7)))))";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; uint64_t evals; } cases[] = {
        { "(select {from: T by: (substr s 0 2) c: (count v)})", 1 },
        { "(select {from: T by: (let p (str-find s \".\") (if (> p 1) (substr s 0 p) s)) c: (count v)})", 1 },
        { "(select {from: T by: (differ s) c: (count v)})", 0 },
        { "(select {from: T by: (if (> v 3) (substr s 0 2) s) c: (count v)})", 0 },
        { "(select {from: T3 by: (substr s 0 2) c: (count v)})", 0 },
        /* the selection decides: near-unique over every row, repetitive
         * over the selected rows */
        { "(select {from: TU by: (substr u 0 2) c: (count v)})", 0 },
        { "(select {from: TU by: (substr u 0 2) c: (count v) where: (== w 0)})", 1 },
        /* a selection of a few rows is evaluated per value too: that many
         * values cost nothing, the row-wise key would run over every row */
        { "(select {from: TU by: (substr u 0 2) c: (count v) where: (and (== w 0) (< v 2))})", 1 },
        /* the by-dict forms, with a second computed key and a count distinct */
        { "(select {from: T by: {k: (substr s 0 2)} c: (count v)})", 1 },
        { "(select {from: T by: {k: (substr s 0 2) m: (> v 3)} c: (count v) u: (count (distinct v)) where: (> v 1)})", 1 },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        agg_route_reset();
        ray_t* out = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        ray_release(out);
        TEST_ASSERT_FMT(agg_route_stats().key_domain_evals == cases[c].evals, "%s: %llu per-value evaluations",
                        cases[c].q, (unsigned long long)agg_route_stats().key_domain_evals);
    }
    /* The per-symbol STR key is the row-wise key: same type, same groups. */
    agg_route_reset();
    r = ray_eval_str("(set DK (select {from: T by: {k: (if (like s \"h1*\") \"one\" \"rest\") m: (substr s 0 2)} c: (count v) d: (count (distinct v)) asc: [k m]}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* the STR key was kept as positions of a text domain while the query
     * grouped and sorted (agg_route_stats().key_text_syms), and came back
     * as the STR column checked below */
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    /* an inner select's text projection, which the outer reads as a key —
     * per symbol too with no memory budget set (8192 rows, below the
     * parallel threshold: one worker's share is every row, 16 symbols):
     * one text key; and the row-wise oracle, the inner select materialized
     * and grouped */
    agg_route_reset();
    r = ray_eval_str("(set RW (select {from: (select {from: T k: (if (like s \"h1*\") \"one\" \"rest\") m: (substr s 0 2) v: v}) by: [k m] c: (count v) d: (count (distinct v)) asc: [k m]}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    r = ray_eval_str("(do (set MRM (select {from: T k: (if (like s \"h1*\") \"one\" \"rest\") m: (substr s 0 2) v: v})) "
                     "(set RM (select {from: MRM by: [k m] c: (count v) d: (count (distinct v)) asc: [k m]})))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (type (at DK 'k)) 'STR) (== (type (at DK 'm)) 'SYM) (all (== (ser (map (fn [c] (as 'STR (at DK c))) (cols DK))) (ser (map (fn [c] (as 'STR (at RW c))) (cols RW))))) (all (== (ser (map (fn [c] (as 'STR (at RM c))) (cols RM))) (ser (map (fn [c] (as 'STR (at RW c))) (cols RW))))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the by-dict keys evaluated per symbol give the row-wise result");
    ray_release(r);
    /* the distinct counts, exactly: the distinct (k, m, v) tuples counted per
     * (k, m) — a grouping with no outputs, not the count-distinct kernel —
     * and by hand: 10 groups (h1 and h10..h15 share the key (one, h1)), v
     * the 7 residues of i mod 7, every group sees them all */
    r = ray_eval_str("(set OD (select {from: (select {from: T by: {k: (if (like s \"h1*\") \"one\" \"rest\") m: (substr s 0 2) vv: v}}) by: [k m] d: (count vv) asc: [k m]}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (count DK) 10) (== (count OD) 10) (all (== (at DK 'd) (at OD 'd))) (all (== (at DK 'd) 7)) (all (== (at DK 'k) (at OD 'k))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the per-symbol keys' distinct counts are the oracle's: seven in each of the 10 groups");
    ray_release(r);
    /* The per-symbol route of a text projection from here on: the coded
     * constant-arm if (test_if_coded_route) is off. */
    ray_select_if_coded_off_for_test(true);
    /* An inner select's text projection that is a function of one SYM column
     * through its aliases (`kind` over `lu` over `s`), read by the outer
     * select as a group key with a count distinct, under a memory budget
     * its row-wise STR column (16 bytes a row: 128 KB here) takes more
     * than an eighth of: evaluated once per symbol into a text domain
     * (key_domain_evals, key_text_syms), the outer result STR, its groups
     * and exact distinct counts those of the materialized inner select's
     * distinct tuples.  With no budget set (the RAM's) too: 8192 rows are
     * below the parallel threshold, one worker's share of them is every
     * row, and the column uses 16 symbols.  The inner select alone and an
     * outer that transforms the output (concat) take the row-wise
     * projection. */
    ray_derived_key_mem_budget_set_for_test(512 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set P2 (select {from: (select {from: T lu: (lower s) kind: (if (like lu \"h1*\") \"one\" \"rest\") w: (as 'I64 (% v 2)) v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    /* the same query with no budget set: per symbol, the same groups */
    agg_route_reset();
    r = ray_eval_str("(set P2N (select {from: (select {from: T lu: (lower s) kind: (if (like lu \"h1*\") \"one\" \"rest\") w: (as 'I64 (% v 2)) v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    /* the oracles over the materialized inner select: grouped row-wise,
     * and its distinct (kind, w, v) tuples */
    r = ray_eval_str("(do (set MP2 (select {from: T kind: (if (like (lower s) \"h1*\") \"one\" \"rest\") w: (as 'I64 (% v 2)) v: v})) "
                     "(set P2R (select {from: MP2 by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]})) "
                     "(set P2O (select {from: (select {from: MP2 by: [kind w v]}) by: [kind w] d: (count v) asc: [kind w]})))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (type (at P2 'kind)) 'STR) (== (count P2) 4) (all (== (ser (map (fn [c] (as 'STR (at P2 c))) (cols P2))) (ser (map (fn [c] (as 'STR (at P2R c))) (cols P2R))))) (all (== (at P2 'd) (at P2O 'd))) (all (== (at P2 'd) [4 3 4 3])) (== (sum (at P2 'c)) 8192) (== (type (at P2N 'kind)) 'STR) (all (== (ser (map (fn [c] (as 'STR (at P2 c))) (cols P2))) (ser (map (fn [c] (as 'STR (at P2N c))) (cols P2N))))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the per-symbol text projection groups as the row-wise one: STR key, 4 groups, the even and odd residues of v");
    ray_release(r);
    /* under the same budget: the inner select alone and an outer that
     * transforms the output stay row-wise */
    ray_derived_key_mem_budget_set_for_test(512 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set P2A (select {from: T lu: (lower s) kind: (if (like lu \"h1*\") \"one\" \"rest\") v: v}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 0);
    r = ray_eval_str("(== (type (at P2A 'kind)) 'STR)");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the inner select alone keeps its STR projection");
    ray_release(r);
    ray_derived_key_mem_budget_set_for_test(512 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set P2C (select {from: (select {from: T lu: (lower s) kind: (if (like lu \"h1*\") \"one\" \"rest\") v: v}) by: (concat kind \"!\") c: (count v) asc: kind}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 0);
    r = ray_eval_str("(and (== (count P2C) 2) (== (type (at P2C 'kind)) 'STR) (== (as 'STR (at (at P2C 'kind) 0)) \"one!\"))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "an outer select that transforms the output reads the row-wise STR projection");
    ray_release(r);
    /* Distinct counts of 1 and of 5 through the text projection: the "one"
     * rows (s = h1.x: i = 1 mod 16, all odd) hold v = 3 alone, 512 times; the
     * "rest" rows hold v = i mod 5, 3 among them (shared with "one"), split
     * by w = i mod 2 into 4096 even and 3584 odd rows.  By hand, per
     * (kind, w): (one 1) 512 rows 1 value, (rest 0) 4096 rows 5 values,
     * (rest 1) 3584 rows 5 values; and by the distinct (kind, w, v) tuples
     * of the materialized inner select.  Per symbol under the budget and
     * without it (8192 rows, below the parallel threshold), the same
     * answer. */
    r = ray_eval_str("(do (set TD (table [s v w] (list s (map (fn [k] (if (== 1 (% k 16)) 3 (% k 5))) i) (% i 2)))) "
                     "(set MQD (select {from: TD kind: (if (like (lower s) \"h1.*\") \"one\" \"rest\") w: w v: v})))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    static const char* const qd =
        "(set QD (select {from: (select {from: TD lu: (lower s) kind: (if (like lu \"h1.*\") \"one\" \"rest\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))";
    for (int budgeted = 1; budgeted >= 0; budgeted--) {
        if (budgeted) ray_derived_key_mem_budget_set_for_test(512 * 1024);
        agg_route_reset();
        r = ray_eval_str(qd);
        ray_derived_key_mem_budget_set_for_test(0);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
        TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
        r = ray_eval_str("(and (== (type (at QD 'kind)) 'STR) "
                         "(all (== (as 'STR (at QD 'kind)) [\"one\" \"rest\" \"rest\"])) "
                         "(all (== (at QD 'w) [1 0 1])) (all (== (at QD 'c) [512 4096 3584])) (all (== (at QD 'd) [1 5 5])) "
                         "(all (== (at QD 'd) (at (select {from: (select {from: MQD by: [kind w v]}) by: [kind w] d: (count v) asc: [kind w]}) 'd))))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "budgeted %d: groups (one 1) (rest 0) (rest 1), 512/4096/3584 rows, 1/5/5 distinct", budgeted);
        ray_release(r);
    }
#ifndef RAY_OS_WINDOWS
    /* A FILE-domain column whose first 65536 rows read as near-unique (the
     * 50000 distinct values come first) over 240000 rows, in a symfile the
     * table's other text column fills with 240000 words of its own (the
     * domain is 290000 entries — more than the rows — as a shared symfile
     * is behind a URL column of 18M values over 100M rows): the column USES
     * under a quarter as many symbols as it has rows, so an inner select's
     * text projection is evaluated per symbol without the probe — under a
     * memory budget its row-wise STR column (3.84 MB) takes more than an
     * eighth of.  With no budget set, per symbol only while the 50000
     * symbols fit one worker's share of the rows: at 4 workers (60000
     * rows), not at 8 (30000: row-wise), with the same groups.  Eight
     * workers from here on, whatever the host's count. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_dkgate\") "
                                  "(set j (til 240000)) "
                                  "(set uu (as 'SYMBOL (map (fn [k] (format (if (== 0 (% k 2)) \"http://a/%.html\" \"https://b/%.php\") (% k 50000))) j))) "
                                  "(set ww (as 'SYMBOL (map (fn [k] (format \"w%\" k)) j))) "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_dkgate/t\" (table [w u v] (list ww uu (% j 7)))) "
                                  "(set TF (.db.splayed.get \"/tmp/rf_agg_contract_dkgate/t\")) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    ray_derived_key_mem_budget_set_for_test(16 * 1024 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set GF (select {from: (select {from: TF k: (if (like u \"*.html\") \"html\" \"php\") v: v}) by: [k] c: (count v) d: (count (distinct v)) asc: k}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    agg_route_reset();
    r = ray_eval_str("(set GFN (select {from: (select {from: TF k: (if (like u \"*.html\") \"html\" \"php\") v: v}) by: [k] c: (count v) d: (count (distinct v)) asc: k}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 0);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 0);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    agg_route_reset();
    r = ray_eval_str("(set GFP (select {from: (select {from: TF k: (if (like u \"*.html\") \"html\" \"php\") v: v}) by: [k] c: (count v) d: (count (distinct v)) asc: k}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    r = ray_eval_str("(and (== (type (at GFN 'k)) 'STR) (== (type (at GFP 'k)) 'STR) (all (== (ser (map (fn [c] (as 'STR (at GF c))) (cols GF))) (ser (map (fn [c] (as 'STR (at GFN c))) (cols GFN))))) "
                     "(all (== (ser (map (fn [c] (as 'STR (at GF c))) (cols GF))) (ser (map (fn [c] (as 'STR (at GFP c))) (cols GFP))))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "with no budget, row-wise at 8 workers and per symbol at 4, the same groups");
    ray_release(r);
    r = ray_eval_str("(and (== (count GF) 2) (== (type (at GF 'k)) 'STR) (all (== (at GF 'c) [120000 120000])) (all (== (at GF 'd) [7 7])) (all (== (at GF 'd) (at (select {from: (select {from: TF by: {k: (if (like u \"*.html\") \"html\" \"php\") vv: v}}) by: [k] d: (count vv) asc: k}) 'd))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the FILE-domain text projection groups exactly: two groups of 120000 rows, seven distinct values each");
    ray_release(r);
    /* The same key as a by-dict keeps the probe — `like` over SYM is
     * already per distinct symbol row-wise — and reads the first rows as
     * near-unique: row-wise. */
    agg_route_reset();
    r = ray_eval_str("(set GB (select {from: TF by: {k: (if (like u \"*.html\") \"html\" \"php\")} c: (count v) d: (count (distinct v)) asc: k}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 0);
    r = ray_eval_str("(and (all (== (at GB 'c) (at GF 'c))) (all (== (at GB 'd) (at GF 'd))) (all (== (as 'STR (at GB 'k)) (as 'STR (at GF 'k)))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the by-dict key answers the same groups row-wise");
    ray_release(r);
    /* Under a memory budget the row-wise STR key column (16 bytes a row:
     * 3.84 MB here) would take more than an eighth of, the by-dict key is
     * evaluated per symbol — a byte a row — whatever the first rows read
     * as; the groups are the same. */
    ray_derived_key_mem_budget_set_for_test(16 * 1024 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set GBm (select {from: TF by: {k: (if (like u \"*.html\") \"html\" \"php\")} c: (count v) d: (count (distinct v)) asc: k}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    r = ray_eval_str("(and (all (== (at GBm 'c) (at GF 'c))) (all (== (at GBm 'd) (at GF 'd))) (all (== (as 'STR (at GBm 'k)) (as 'STR (at GF 'k)))) (== (type (at GBm 'k)) 'STR))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "under a small budget the by-dict key is per symbol with the same groups");
    ray_release(r);
    /* a budget the column fits in an eighth of: the probe decides, row-wise */
    ray_derived_key_mem_budget_set_for_test((int64_t)64 * 1024 * 1024);
    agg_route_reset();
    r = ray_eval_str("(select {from: TF by: {k: (if (like u \"*.html\") \"html\" \"php\")} c: (count v) asc: k})");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 0);
    /* The groups of an unsorted outer select come out in the first-seen
     * order of the texts, as the materialized inner select's do: a kind
     * the second half of the rows alone shows comes last, whatever task
     * coded its rows. */
    r = ray_eval_str(ray_test_tmp("(do (set u3 (as 'SYMBOL (map (fn [k] (format (if (== 0 (% k 2)) \"http://a/%.html\" (< k 120000) \"https://b/%.php\" \"https://c/%.jpg\") (% k 25000))) j))) "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_dkgate/t3\" (table [w u v] (list ww u3 (% j 7)))) "
                                  "(set TF3 (.db.splayed.get \"/tmp/rf_agg_contract_dkgate/t3\")) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    ray_derived_key_mem_budget_set_for_test(16 * 1024 * 1024);
    agg_route_reset();
    r = ray_eval_str("(set G3 (select {from: (select {from: TF3 k: (if (like u \"*.html\") \"html\" (like u \"*.php\") \"php\" \"jpg\") v: v}) by: [k] c: (count v) d: (count (distinct v))}))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    TEST_ASSERT_EQ_I(agg_route_stats().key_text_syms, 1);
    r = ray_eval_str("(set M3 (select {from: TF3 k: (if (like u \"*.html\") \"html\" (like u \"*.php\") \"php\" \"jpg\") v: v}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (count G3) 3) (all (== (as 'STR (at G3 'k)) [\"html\" \"php\" \"jpg\"])) (all (== (at G3 'c) [120000 60000 60000])) (all (== (at G3 'd) [7 7 7])) (all (== (ser (map (fn [c] (as 'STR (at G3 c))) (cols G3))) (ser (map (fn [c] (as 'STR (at (select {from: M3 by: [k] c: (count v) d: (count (distinct v))}) c))) (cols G3))))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the groups come out html, php, jpg — first-seen over the rows — with the materialized select's counts");
    ray_release(r);
    /* The bitmaps of the slot coding's tasks fit their budget together:
     * under a budget of one byte the pass runs as one task, under one of
     * two bitmaps as at most two, with the same groups in the same order. */
    uint32_t slot_tasks = agg_route_stats().key_slot_tasks;
    TEST_ASSERT(slot_tasks >= 1, "the slot coding ran");
    static const uint64_t budgets[] = { 1, 2 * ((37501 + 7) / 8) };
    for (size_t b = 0; b < 2; b++) {
        ray_derived_key_slot_budget_set_for_test(budgets[b]);
        ray_derived_key_mem_budget_set_for_test(16 * 1024 * 1024);
        agg_route_reset();
        r = ray_eval_str("(set G3b (select {from: (select {from: TF3 k: (if (like u \"*.html\") \"html\" (like u \"*.php\") \"php\" \"jpg\") v: v}) by: [k] c: (count v) d: (count (distinct v))}))");
        ray_derived_key_mem_budget_set_for_test(0);
        ray_derived_key_slot_budget_set_for_test(0);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
        TEST_ASSERT_FMT(agg_route_stats().key_slot_tasks <= (b == 0 ? 1u : 2u), "budget %llu: %u slot-coding tasks",
                        (unsigned long long)budgets[b], agg_route_stats().key_slot_tasks);
        r = ray_eval_str("(all (== (ser (map (fn [c] (as 'STR (at G3b c))) (cols G3b))) (ser (map (fn [c] (as 'STR (at G3 c))) (cols G3)))))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the capped pass answers the same groups in the same order");
        ray_release(r);
    }
    r = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_agg_contract_dkgate\")"));
    if (r) ray_release(r);
#endif
    /* A user lambda shadowing `substr` is what the compiled key would call. */
    r = ray_eval_str("(set substr (fn [x a b] x))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    agg_route_reset();
    r = ray_eval_str("(select {from: T by: (substr s 0 2) c: (count v)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 0);
    PASS();
}

/* Run `q` under a memory budget of 512 KB — the row-wise STR column of
 * 6000 rows (96 KB) takes more than an eighth of it — and return how many
 * keys were evaluated per symbol; -1 when the query fails. */
static int64_t text_proj_evals_budgeted(const char* q) {
    ray_derived_key_mem_budget_set_for_test(512 * 1024);
    agg_route_reset();
    ray_t* r = ray_eval_str(q);
    ray_derived_key_mem_budget_set_for_test(0);
    if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); return -1; }
    ray_release(r);
    return (int64_t)agg_route_stats().key_domain_evals;
}

/* An inner select's text projection read by the select above under a
 * memory budget its row-wise STR column takes more than an eighth of, and
 * with none (test/rfl/query/inner_select_pushdown.rfl holds the same
 * queries with no budget): 6000 rows are below the parallel threshold, so
 * one worker's share of them is every row, and the column uses 776
 * symbols — the route is the same both ways.  Per symbol: a bare group
 * key, a key over several arms of one alias, a comparison with a literal,
 * a splayed FILE-domain column.
 * Row-wise all the same: a comparison with a genuine STR column or with
 * another output, an output named as an input column or twice, an alias
 * whose helper has an effect, and a parted table.  Each answer exactly, by
 * hand and against the materialized inner select.  Past the parallel
 * threshold with no budget, the workers decide: 72000 rows using 12000
 * symbols. */
static test_result_t test_text_projection_budget_routes(void) {
    ray_select_if_coded_off_for_test(true);   /* the per-symbol route: test_if_coded_route has the coded if */
    static const char* const setup =
        "(set N 6000) (set i (til N)) "
        "(set hosts [\"Example.COM\" \"news.Site.org\" \"Shop.Market.NET\" \"Blog.Daily.com\"]) "
        "(set U (as 'SYM (map (fn [k] (format (if (== 0 (% k 3)) \"http://www.%/p/%.html\" \"https://www.%/p/%.php\") (at hosts (% k 4)) (% k 97))) i))) "
        "(set T (table [URL v w] (list U (% (* 7919 i) 2003) (% i 2)))) "
        "(set MI (select {from: T lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v})) "
        "(set s (at [\"html\" \"php\" \"x\"] (% i 3))) "
        "(set Ts (table [URL s v] (list U s (% (* 7919 i) 2003)))) "
        "(set Us (as 'SYM (map (fn [k] (format \"Http://X/%.Html\" (% k 50))) i))) "
        "(set TSh (table [URL v] (list Us (% i 7)))) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; int64_t evals; const char* check; } cases[] = {
        /* per symbol: the groups and exact distinct counts of the
         * materialized select (html rows k = 0 mod 3, v = 7919 k mod 2003:
         * 1000 distinct per w over the 1000 rows of each html group) */
        { "(set R (select {from: (select {from: T lu: (lower URL) x: (upper URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))", 1,
          "(and (== (type (at R 'kind)) 'STR) (all (== (as 'STR (at R 'kind)) [\"html\" \"html\" \"php\" \"php\"])) (all (== (at R 'c) [1000 1000 2000 2000])) "
          "(all (== (at R 'd) (at (select {from: (select {from: MI by: [kind w v]}) by: [kind w] d: (count v) asc: [kind w]}) 'd))) (all (== (take (at R 'd) 2) [1000 1000])))" },
        { "(set R (select {from: (select {from: T lu: (lower URL) x: (upper URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v}) by: kind c: (count v) asc: kind}))", 1,
          "(and (== (type (at R 'kind)) 'STR) (all (== (as 'STR (at R 'kind)) [\"html\" \"php\"])) (all (== (at R 'c) [2000 4000])))" },
        { "(set R (select {from: (select {from: Ts lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") s: s v: v}) where: (== kind \"html\") c: (count v)}))", 1,
          "(all (== (at R 'c) [2000]))" },
        { "(set R (select {from: (select {from: T lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" (like lu \"*.php\") \"php\" (like lu \"*.jpg\") \"jpg\" \"other\") v: v}) by: [kind] c: (count v) d: (count (distinct v)) asc: kind}))", 1,
          "(and (all (== (as 'STR (at R 'kind)) [\"html\" \"php\"])) (all (== (at R 'c) [2000 4000])) "
          "(all (== (at R 'd) (at (select {from: (select {from: MI by: [kind v]}) by: [kind] d: (count v) asc: kind}) 'd))))" },
        /* row-wise: compared with a STR column (k = 0, 1 mod 3 match: 4000
         * rows), with another output (every row), shadowed */
        { "(set R (select {from: (select {from: Ts lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") s: s v: v}) where: (== kind s) c: (count v)}))", 0,
          "(all (== (at R 'c) [4000]))" },
        { "(set R (select {from: (select {from: Ts lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") k2: (if (like lu \"*.php\") \"php\" \"html\") v: v}) where: (== kind k2) c: (count v)}))", 0,
          "(all (== (at R 'c) [6000]))" },
        { "(set R (select {from: (select {from: TSh URL: (lower URL) kind: (if (like URL \"*7.html\") \"a\" \"b\") v: v}) by: kind c: (count v) asc: kind}))", 0,
          "(and (all (== (as 'STR (at R 'kind)) [\"a\" \"b\"])) (all (== (at R 'c) [600 5400])))" },
        /* an effect under the alias: once per row */
        { "(do (set h3 0) (set tick (fn [x] (do (set h3 (+ h3 1)) (lower x)))) (set R (select {from: (select {from: T lu: (tick URL) kind: (if (like lu \"*.html\") \"html\" \"php\") v: v}) by: kind c: (count v) asc: kind})))", 0,
          "(and (== h3 6000) (all (== (at R 'c) [2000 4000])))" },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        int64_t ev = text_proj_evals_budgeted(cases[c].q);
        TEST_ASSERT_FMT(ev == cases[c].evals, "%s: %lld per-symbol evaluations", cases[c].q, (long long)ev);
        r = ray_eval_str(cases[c].check);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: %s", cases[c].q, cases[c].check);
        ray_release(r);
        /* with no budget set, the same route and the same answer */
        r = ray_eval_str("(set RB R)");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        agg_route_reset();
        r = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_FMT((int64_t)agg_route_stats().key_domain_evals == cases[c].evals, "%s: %llu per-symbol evaluations with no budget",
                        cases[c].q, (unsigned long long)agg_route_stats().key_domain_evals);
        r = ray_eval_str("(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at RB c))) (cols RB)))))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: the answers with and without a budget differ", cases[c].q);
        ray_release(r);
    }
    /* Past the parallel threshold with no budget, per symbol while the
     * column uses no more symbols than one worker's share of the rows:
     * 72000 rows using 12000 symbols (k mod 12000 fixes the scheme and the
     * host) — per symbol at 4 workers (18000 rows each), row-wise at 8
     * (9000), per symbol at 8 under a budget the row-wise STR column
     * (1.15 MB) takes more than an eighth of (a quarter of the rows).  The
     * same answer each time, by hand: html rows k = 0 mod 3, 12000 per w;
     * v = k mod 6000 holds the multiples of 6 (w 0) or 3 mod 6 (w 1) for
     * html, 1000 values each, and the 2000 values 2 and 4 (w 0) or 1 and 5
     * (w 1) mod 6 for php; and against the materialized inner select. */
    r = ray_eval_str("(do (set iw (til 72000)) "
                     "(set Uw (as 'SYM (map (fn [k] (format (if (== 0 (% k 3)) \"http://www.%/p/%.html\" \"https://www.%/p/%.php\") (at hosts (% k 4)) (% k 12000))) iw))) "
                     "(set Tw (table [URL v w] (list Uw (% iw 6000) (% iw 2)))) "
                     "(set MW (select {from: Tw kind: (if (like (lower URL) \"*.html\") \"html\" \"php\") w: w v: v})) "
                     "(set OW (select {from: MW by: [kind w] c: (count v) asc: [kind w]})) "
                     "(count (distinct Uw)))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 12000);
    ray_release(r);
    static const struct { uint32_t workers; int64_t budget; uint64_t evals; } wruns[] = {
        { 4, 0, 1 }, { 8, 0, 0 }, { 8, 512 * 1024, 1 },
    };
    for (size_t k = 0; k < sizeof(wruns)/sizeof(wruns[0]); k++) {
        ray_pool_destroy();
        TEST_ASSERT_EQ_I(ray_pool_init_total(wruns[k].workers), RAY_OK);
        if (wruns[k].budget) ray_derived_key_mem_budget_set_for_test(wruns[k].budget);
        agg_route_reset();
        r = ray_eval_str("(set RW (select {from: (select {from: Tw lu: (lower URL) x: (upper URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))");
        ray_derived_key_mem_budget_set_for_test(0);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_FMT(agg_route_stats().key_domain_evals == wruns[k].evals && agg_route_stats().key_text_syms == wruns[k].evals,
                        "%u workers, budget %lld: %llu per-symbol evaluations", wruns[k].workers, (long long)wruns[k].budget,
                        (unsigned long long)agg_route_stats().key_domain_evals);
        r = ray_eval_str("(and (== (type (at RW 'kind)) 'STR) (all (== (as 'STR (at RW 'kind)) [\"html\" \"html\" \"php\" \"php\"])) "
                         "(all (== (at RW 'w) [0 1 0 1])) (all (== (at RW 'c) [12000 12000 24000 24000])) (all (== (at RW 'd) [1000 1000 2000 2000])) "
                         "(all (== (at RW 'c) (at OW 'c))) "
                         "(all (== (at RW 'd) (at (select {from: (select {from: MW by: [kind w v]}) by: [kind w] d: (count v) asc: [kind w]}) 'd))))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%u workers, budget %lld: groups, counts and exact distinct counts",
                        wruns[k].workers, (long long)wruns[k].budget);
        ray_release(r);
    }
#ifndef RAY_OS_WINDOWS
    /* A splayed table over its FILE domain, per symbol, and a parted table
     * of two partitions, whose column is no one vector: row-wise.  Both
     * the materialized select's groups (html rows 1000 per w, php 2000)
     * and distinct counts. */
    r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_tpb\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_tpb/s/t/\" T \"/tmp/rf_agg_contract_tpb/s/.sym\") "
                                  "(set TS (.db.splayed.get \"/tmp/rf_agg_contract_tpb/s/t/\" \"/tmp/rf_agg_contract_tpb/s/.sym\")) "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_tpb/p/2024.01.01/t/\" (take T 3000) \"/tmp/rf_agg_contract_tpb/p/.sym\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_tpb/p/2024.01.02/t/\" (take T -3000) \"/tmp/rf_agg_contract_tpb/p/.sym\") "
                                  "(set TP (.db.parted.get \"/tmp/rf_agg_contract_tpb/p/\" 't)) "
                                  "(set OS (select {from: MI by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]})) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    static const char* const stored[] = {
        "(set R (select {from: (select {from: TS lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))",
        "(set R (select {from: (select {from: TP lu: (lower URL) kind: (if (like lu \"*.html\") \"html\" \"php\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v)) asc: [kind w]}))",
    };
    for (size_t c = 0; c < 2; c++) {
        int64_t ev = text_proj_evals_budgeted(stored[c]);
        TEST_ASSERT_FMT(ev == (c == 0 ? 1 : 0), "%s: %lld per-symbol evaluations", stored[c], (long long)ev);
        r = ray_eval_str("(and (== (type (at R 'kind)) 'STR) (all (== (at R 'c) [1000 1000 2000 2000])) "
                         "(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at OS c))) (cols OS))))))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: the materialized select's groups", stored[c]);
        ray_release(r);
    }
    r = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_agg_contract_tpb\")"));
    if (r) ray_release(r);
#endif
    PASS();
}


/* An inner select's projection the DAG types other than STR is no text key:
 * it stays row-wise before the per-symbol route does any work — no
 * slot coding (key_slot_tasks), no evaluation per symbol — under a memory
 * budget its row-wise column takes more than an eighth of (6000 rows using
 * 776 symbols).
 * A SYM one (substr over SYM keeps the column's symbols), a BOOL one and a
 * numeric one; each answer by hand and against the same query with no
 * budget.  The same substr over the column as STR types STR: per value. */
static test_result_t test_text_projection_typed_rowwise(void) {
    static const char* const setup =
        "(set N 6000) (set i (til N)) "
        "(set hosts [\"Example.COM\" \"news.Site.org\" \"Shop.Market.NET\" \"Blog.Daily.com\"]) "
        "(set U (as 'SYM (map (fn [k] (format (if (== 0 (% k 3)) \"http://www.%/p/%.html\" \"https://www.%/p/%.php\") (at hosts (% k 4)) (% k 97))) i))) "
        "(set T (table [URL v w] (list U (% (* 7919 i) 2003) (% i 2)))) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; const char* m; const char* check; } cases[] = {
        /* html rows k = 0 mod 3: "http://www.exa" and the like, 500 rows
         * a host; php "https://www.ex", 1000 a host: 8 prefixes */
        { "(set R (select {from: (select {from: T kind: (substr (lower URL) 0 14) v: v}) by: kind c: (count v) asc: kind}))",
          "(set M (select {from: (select {from: T kind: (substr (lower URL) 0 14) v: v}) by: kind c: (count v) asc: kind}))",
          "(and (== (count R) 8) (all (== (at R 'c) [500 500 500 500 1000 1000 1000 1000])) (== (type (at R 'kind)) 'SYM) (all (== (at R 'kind) (at M 'kind))))" },
        { "(set R (select {from: (select {from: T h: (like (lower URL) \"*.html\") v: v}) by: h c: (count v) asc: h}))",
          "(set M (select {from: (select {from: T h: (like (lower URL) \"*.html\") v: v}) by: h c: (count v) asc: h}))",
          "(and (all (== (at R 'h) [false true])) (all (== (at R 'c) [4000 2000])) (all (== (at R 'c) (at M 'c))))" },
        { "(set R (select {from: (select {from: T n: (strlen (lower URL)) v: v}) by: n c: (count v) asc: n}))",
          "(set M (select {from: (select {from: T n: (strlen (lower URL)) v: v}) by: n c: (count v) asc: n}))",
          "(and (== (sum (at R 'c)) 6000) (all (== (at R 'n) (at M 'n))) (all (== (at R 'c) (at M 'c))))" },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        r = ray_eval_str(cases[c].m);   /* the oracle, no budget */
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        ray_derived_key_mem_budget_set_for_test(512 * 1024);
        agg_route_reset();
        r = ray_eval_str(cases[c].q);
        ray_derived_key_mem_budget_set_for_test(0);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_FMT(agg_route_stats().key_slot_tasks == 0 && agg_route_stats().key_domain_evals == 0,
                        "%s: %u slot-coding tasks, %llu per-symbol evaluations", cases[c].q,
                        agg_route_stats().key_slot_tasks, (unsigned long long)agg_route_stats().key_domain_evals);
        r = ray_eval_str(cases[c].check);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: %s", cases[c].q, cases[c].check);
        ray_release(r);
    }
    /* the same substr over the column as STR types STR: per value */
    ray_derived_key_mem_budget_set_for_test(512 * 1024);
    agg_route_reset();
    r = ray_eval_str("(do (set TS (table [URL v] (list (as 'STR U) (at T 'v)))) "
                     "(set R (select {from: (select {from: TS kind: (substr (lower URL) 0 14) v: v}) by: kind c: (count v) asc: kind})))");
    ray_derived_key_mem_budget_set_for_test(0);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 1);
    r = ray_eval_str("(and (== (type (at R 'kind)) 'STR) (all (== (at R 'c) [500 500 500 500 1000 1000 1000 1000])) "
                     "(all (== (as 'STR (at R 'kind)) (as 'STR (at (select {from: (select {from: T kind: (substr (lower URL) 0 14) v: v}) by: kind c: (count v) asc: kind}) 'kind)))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the STR column's 8 prefixes, as the SYM column's");
    ray_release(r);
    PASS();
}

/* An unsorted select grouping by an inner select's text projection held as
 * text positions answers its groups in the order the materialized inner
 * select's STR column gives them: the order the rows first show them, the
 * composite keys interleaved and a where: deciding the first row (k = 27
 * is the first zeta row, odd; k = 114 the first even one; past where:
 * (> v 1000) the first row is k = 1, a mid one), not the order of the
 * positions — past the parallel threshold, 72000 rows.  Coded a byte a
 * row (select_if_coded), and per symbol under a memory budget and with
 * none; the oracle is the materialized inner select grouped as STR. */
static test_result_t test_text_projection_group_order(void) {
    static const char* const setup =
        "(set N 72000) (set i (til N)) "
        "(set hosts [\"Example.COM\" \"news.Site.org\" \"Shop.Market.NET\" \"Blog.Daily.com\"]) "
        "(set U (as 'SYM (map (fn [k] (format (if (== 0 (% k 3)) \"http://www.%/p/%.html\" \"https://www.%/p/%.php\") (at hosts (% k 4)) (% k 97))) i))) "
        "(set T (table [URL v w] (list U (% (* 7919 i) 2003) (% i 2)))) "
        "(set MI (select {from: T kind: (if (like (lower URL) \"*7.html\") \"zeta\" (like (lower URL) \"*.html\") \"alpha\" \"mid\") w: w v: v})) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; const char* o; const char* hand; } cases[] = {
        { "(set R (select {from: (select {from: T lu: (lower URL) kind: (if (like lu \"*7.html\") \"zeta\" (like lu \"*.html\") \"alpha\" \"mid\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v))}))",
          "(set O (select {from: MI by: [kind w] c: (count v) d: (count (distinct v))}))",
          "(and (all (== (as 'STR (at R 'kind)) [\"alpha\" \"mid\" \"mid\" \"alpha\" \"zeta\" \"zeta\"])) (all (== (at R 'w) [0 1 0 1 1 0])) (== (sum (at R 'c)) 72000))" },
        { "(set R (select {from: (select {from: T lu: (lower URL) kind: (if (like lu \"*7.html\") \"zeta\" (like lu \"*.html\") \"alpha\" \"mid\") v: v where: (> v 1000)}) by: kind c: (count v)}))",
          "(set O (select {from: (select {from: MI where: (> v 1000)}) by: kind c: (count v)}))",
          "(and (== (count R) 3) (== (as 'STR (at (at R 'kind) 0)) \"mid\"))" },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        r = ray_eval_str(cases[c].o);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        for (int budgeted = 2; budgeted >= 0; budgeted--) {
            /* 2: the coded if; 1 and 0: per symbol, under a budget and not */
            ray_select_if_coded_off_for_test(budgeted < 2);
            if (budgeted == 1) ray_derived_key_mem_budget_set_for_test(512 * 1024);
            agg_route_reset();
            r = ray_eval_str(cases[c].q);
            ray_derived_key_mem_budget_set_for_test(0);
            ray_select_if_coded_off_for_test(false);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
            TEST_ASSERT_FMT(agg_route_stats().key_text_syms == 1, "%s, budgeted %d: the key held as text positions", cases[c].q, budgeted);
            TEST_ASSERT_FMT(agg_route_stats().key_if_coded == (budgeted == 2) && agg_route_stats().key_domain_evals == (budgeted < 2),
                            "%s, budgeted %d: %llu coded, %llu per symbol", cases[c].q, budgeted,
                            (unsigned long long)agg_route_stats().key_if_coded, (unsigned long long)agg_route_stats().key_domain_evals);
            r = ray_eval_str("(and (== (type (at R 'kind)) 'STR) (== (count R) (count O)) "
                             "(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at O c))) (cols O))))))");
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s, budgeted %d: the materialized select's groups in its order", cases[c].q, budgeted);
            ray_release(r);
            r = ray_eval_str(cases[c].hand);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s, budgeted %d: %s", cases[c].q, budgeted, cases[c].hand);
            ray_release(r);
        }
    }
    PASS();
}

/* A column the text projection adds to the inner select's table failing
 * as an allocation would (ray_table_add_col consumes the table, also then):
 * each add_col of the query fails in turn, through the coded if, the
 * per-symbol projection over a SYM column, and over a STR column, whose
 * aliases are bound to the table of its values (dk_bind_aliases), and a
 * by-dict key added to the query's table.  The query answers as the
 * materialized inner select does, or raises oom; it never reads the
 * released table (ASan). */
static test_result_t test_text_projection_add_col_fails(void) {
    static const char* const setup =
        "(set N 72000) (set i (til N)) "
        "(set hosts [\"Example.COM\" \"news.Site.org\" \"Shop.Market.NET\" \"Blog.Daily.com\"]) "
        "(set U (as 'SYM (map (fn [k] (format (if (== 0 (% k 3)) \"http://www.%/p/%.html\" \"https://www.%/p/%.php\") (at hosts (% k 4)) (% k 97))) i))) "
        "(set T (table [URL v w] (list U (% (* 7919 i) 2003) (% i 2)))) "
        "(set T2 (table [URL v w] (list (as 'STR U) (% (* 7919 i) 2003) (% i 2)))) "
        "(set MI (select {from: T lu: (lower URL) kind: (if (like lu \"*7.html\") \"zeta\" (like lu \"*.html\") \"alpha\" \"mid\") w: w v: v})) "
        "(set O (select {from: MI by: [kind w] c: (count v) d: (count (distinct v))})) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    static const char* const qf = "(set R (select {from: (select {from: %s lu: (lower URL) kind: (if (like lu \"*7.html\") \"zeta\" (like lu \"*.html\") \"alpha\" \"mid\") w: w v: v}) by: [kind w] c: (count v) d: (count (distinct v))}))";
    char q[512];
    for (int route = 0; route < 3; route++) {
        /* 0: the coded if; 1: per symbol over the SYM column; 2: over the
         * STR column, lu bound to the table of its values */
        snprintf(q, sizeof q, qf, route == 2 ? "T2" : "T");
        int failed = 0, oom = 0;
        for (int nth = 1; nth <= 64; nth++) {
            ray_select_if_coded_off_for_test(route > 0);
            if (route > 0) ray_derived_key_mem_budget_set_for_test(512 * 1024);
            agg_route_reset();
            ray_table_add_col_fail_for_test(nth);
            r = ray_eval_str(q);
            int left = ray_table_add_col_fail_left_for_test();
            ray_table_add_col_fail_for_test(0);
            ray_derived_key_mem_budget_set_for_test(0);
            ray_select_if_coded_off_for_test(false);
            TEST_ASSERT_NOT_NULL(r);
            if (RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(left == 0, "route %d, add_col %d: an error with no add_col failed", route, nth);
                ray_error_free(r); oom++; failed++;
                continue;
            }
            ray_release(r);
            if (left > 0) {   /* past the query's add_cols: it ran whole, on its route */
                TEST_ASSERT_FMT(route == 0 ? agg_route_stats().key_if_coded == 1 : agg_route_stats().key_domain_evals == 1,
                                "route %d: %llu coded, %llu per symbol", route,
                                (unsigned long long)agg_route_stats().key_if_coded, (unsigned long long)agg_route_stats().key_domain_evals);
                break;
            }
            failed++;
            r = ray_eval_str("(and (== (type (at R 'kind)) 'STR) (== (count R) (count O)) "
                             "(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at O c))) (cols O))))))");
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "route %d, add_col %d failing: the materialized select's groups", route, nth);
            ray_release(r);
        }
        TEST_ASSERT_FMT(failed > 0 && failed < 64, "route %d: %d add_cols failed in turn", route, failed);
        (void)oom;
    }
    /* a by-dict key added to the table: a failed add leaves the query's
     * table released once, the global T intact */
    r = ray_eval_str("(set OB (select {from: T by: {k: (lower URL)} c: (count v)})) 0");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    int bd_failed = 0;
    for (int nth = 1; nth <= 64; nth++) {
        ray_table_add_col_fail_for_test(nth);
        r = ray_eval_str("(set R (select {from: T by: {k: (lower URL)} c: (count v)}))");
        int left = ray_table_add_col_fail_left_for_test();
        ray_table_add_col_fail_for_test(0);
        TEST_ASSERT_NOT_NULL(r);
        if (RAY_IS_ERR(r)) {
            TEST_ASSERT_FMT(left == 0, "by-dict, add_col %d: an error with no add_col failed", nth);
            ray_error_free(r); bd_failed++;
            continue;
        }
        ray_release(r);
        if (left > 0) break;
        bd_failed++;
        r = ray_eval_str("(all (== (ser R) (ser OB)))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "by-dict, add_col %d failing: the groups of the query", nth);
        ray_release(r);
    }
    TEST_ASSERT_FMT(bd_failed > 0 && bd_failed < 64, "by-dict: %d add_cols failed in turn", bd_failed);
    r = ray_eval_str("(and (== (count T) 72000) (all (== (ser (select {from: T by: {k: (lower URL)} c: (count v)})) (ser OB))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "by-dict: T intact after the failed adds");
    ray_release(r);
    PASS();
}

/* An inner select's if over text literals, read by the select above as a
 * key, and a by-dict key of one in a select with outputs, are coded a byte
 * a row (key_if_coded) — not evaluated per symbol
 * (key_domain_evals), whatever the budget — over a SYM column through an
 * alias, a STR column, an else arm that is an if, conditions over several
 * columns, and a table below the parallel threshold.  Row-wise: an empty
 * text arm, a numeric condition, a condition reading a global, a then arm
 * that is an if, a parted table.  Each answer against the materialized
 * inner select, exactly. */
/* A BOOL or I64 value of one SYM column's string, evaluated once per code
 * the rows use (ray_str_code_exec): each value, as a projection, under a
 * where:, as a by-dict key and as an aggregate's input, is the value the
 * row-wise operators give over the same SYM column (the path off), byte for
 * byte — over the global table's symbols, a FILE domain and a compressed
 * (FSST) one; values a byte, two bytes or eight a code, negatives, and a
 * plan of shared nodes (30 nested lets, 30 nested calls of a helper: once
 * an entry each, not 2^30 times).  The path ran (str-code-runs) where it
 * is to, and not for a bare like or comparison of the column, nor for a
 * value of two columns.  With a cap of 4096 codes a round a value over the
 * 5455 codes the rows use takes two rounds, the values the same. */
static test_result_t test_str_code_route(void) {
    static const char* const setup =
        "(set N 30000) (set i (til N)) (set j (% (* 7 i) 6000)) "
        "(set qt (fn [k] (if (== 0 (% k 11)) \"\" (concat (format \"%://Host%.Org/P%\" (if (== 0 (% k 3)) \"HTTPS\" \"http\") (% k 13) k) "
        "(at [\".HTML\" \".php\" \"/\" \".Asp?x=1\" \"?a=1&b=2\" \"?a=1&b=2&c=3&d\"] (% k 6)))))) "
        "(set T0 (table [u w v] (list (as 'SYM (map qt j)) (% i 5) i))) "
        "(set dbl (fn [x] (+ x x))) "
        "(.sys.exec \"rm -rf /tmp/rf_test_strcode_c\") "
        "(.db.splayed.set \"/tmp/rf_test_strcode_c/f/\" T0 \"/tmp/rf_test_strcode_c/f.sym\") "
        "(.db.splayed.set \"/tmp/rf_test_strcode_c/z/\" T0 \"/tmp/rf_test_strcode_c/z.sym\") 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(ray_sym_domain_compress("/tmp/rf_test_strcode_c/z.sym"), RAY_OK);
    r = ray_eval_str("(do (set TF (.db.splayed.get \"/tmp/rf_test_strcode_c/f/\" \"/tmp/rf_test_strcode_c/f.sym\")) "
                     "(set TZ (.db.splayed.get \"/tmp/rf_test_strcode_c/z/\" \"/tmp/rf_test_strcode_c/z.sym\")) 0)");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* the shared plans: a0 = strlen, a(i+1) = a(i) + a(i), thirty deep */
    static char lets[2048], calls[1024];
    {
        int l = snprintf(lets, sizeof lets, "(select {from: T n: (let a0 (strlen u) ");
        for (int k = 1; k < 30; k++) l += snprintf(lets + l, sizeof lets - (size_t)l, "(let a%d (+ a%d a%d) ", k, k - 1, k - 1);
        l += snprintf(lets + l, sizeof lets - (size_t)l, "(+ a29 a29)");
        for (int k = 0; k < 30; k++) l += snprintf(lets + l, sizeof lets - (size_t)l, ")");
        snprintf(lets + l, sizeof lets - (size_t)l, "})");
        int o = snprintf(calls, sizeof calls, "(select {from: T n: ");
        for (int k = 0; k < 30; k++) o += snprintf(calls + o, sizeof calls - (size_t)o, "(dbl ");
        o += snprintf(calls + o, sizeof calls - (size_t)o, "(strlen u)");
        for (int k = 0; k < 30; k++) o += snprintf(calls + o, sizeof calls - (size_t)o, ")");
        snprintf(calls + o, sizeof calls - (size_t)o, "})");
    }
    /* runs: the count expected (over the FILE domains; the global table's
     * may hold more than 64 symbols a row by now, its count not asserted),
     * -1: at least one, -2: not asserted */
    const struct { const char* q; int runs; } cases[] = {
        { "(select {from: T n: (strlen u)})", 1 },
        { "(select {from: T f: (str-find u \"?\") b: (not (nil? (str-find u \"?\")))})", 2 },
        { "(select {from: T b: (>= (str-find u \"&\") 20) c: (< (str-find u \"?\") (strlen u))})", 2 },
        { "(select {from: T np: (+ (- (strlen u) (strlen (replace u \"&\" \"\"))) 1) v: v where: (not (nil? (str-find u \"?\")))})", -1 },
        { "(select {from: T b: (like (lower u) \"*.html\") c: (if (like (upper u) \"*/P1*\") 1 0) v: v where: (> v 9000)})", 2 },
        { "(select {from: T x: (if (>= (strlen u) 30) 10 (div (strlen u) 5)) y: (* 3 (strlen (trim u))) v: v})", -1 },
        { "(select {from: T a: (* (strlen u) 1000) b: (* (strlen u) 1000000000) c: (- 0 (strlen u))})", 3 },
        { "(select {from: T e: (== (lower u) \"http://host1.org/p1.php\") t: (strlen (trim u)) r: (strlen (replace u \"&\" \"<amp>\"))})", 3 },
        { "(select {from: T by: {k: (if (== u \"\") 1 (like u \"*=*\") 3 (like (lower u) \"https://*\") 4 2) w: w} c: (count v) asc: [k w]})", 1 },
        { "(select {from: T by: {k: (if (nil? (str-find u \"?\")) 0 1)} n: (count v) a: (avg (strlen u)) h: (sum (if (like (lower u) \"*.html*\") 1 0)) where: (!= u \"\") asc: k})", -1 },
        { "(select {from: T m: (like u \"*.php\") e: (== u \"\") ne: (!= u \"\")})", 0 },
        { "(select {from: T m: (if (like u \"*.php\") w 0)})", 0 },
        { lets, 1 },
        { calls, -2 },
    };
    static const char* const tables[] = { "T0", "TF", "TZ" };
    char q[4096];
    for (int tb = 0; tb < 3; tb++) {
        snprintf(q, sizeof q, "(do (set T %s) 0)", tables[tb]);
        r = ray_eval_str(q);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        for (int capped = 0; capped < 2; capped++) {
            ray_str_code_round_ranks_set_for_test(capped ? 4096 : 0);
            for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
                ray_str_code_off_for_test(true);
                snprintf(q, sizeof q, "(set O %s)", cases[c].q);
                r = ray_eval_str(q);
                ray_str_code_off_for_test(false);
                TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
                int64_t runs0 = ray_string_str_code_runs(), rounds0 = ray_string_str_code_rounds();
                snprintf(q, sizeof q, "(set R %s)", cases[c].q);
                r = ray_eval_str(q);
                TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
                int64_t runs = ray_string_str_code_runs() - runs0, rounds = ray_string_str_code_rounds() - rounds0;
                if (tb > 0 && cases[c].runs >= 0)
                    TEST_ASSERT_FMT(runs == cases[c].runs, "%s over %s: %lld runs", cases[c].q, tables[tb], (long long)runs);
                else if (tb > 0 && cases[c].runs == -1)
                    TEST_ASSERT_FMT(runs >= 1, "%s over %s: %lld runs", cases[c].q, tables[tb], (long long)runs);
                if (capped && runs > 0 && cases[c].runs != 0)
                    TEST_ASSERT_FMT(rounds > runs, "%s over %s: %lld rounds of %lld runs", cases[c].q, tables[tb], (long long)rounds, (long long)runs);
                r = ray_eval_str("(and (all (== (cols R) (cols O))) (all (map (fn [c] (and (== (type (at R c)) (type (at O c))) (all (== (at R c) (at O c))))) (cols R))))");
                TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
                TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s over %s (capped %d): the row-wise values", cases[c].q, tables[tb], capped);
                ray_release(r);
            }
        }
    }
    ray_str_code_round_ranks_set_for_test(0);
    r = ray_eval_str("(do (set T 0) (set TF 0) (set TZ 0) (set R 0) (set O 0) (.sys.exec \"rm -rf /tmp/rf_test_strcode_c\"))");
    if (r) ray_release(r);
    PASS();
}

static test_result_t test_if_coded_route(void) {
    static const char* const setup =
        "(set N 72000) (set i (til N)) "
        "(set s (at (as 'SYM [\"a.html\" \"b.php\" \"c.jpg\" \"D.HTML\" \"e.txt\"]) (% i 5))) "
        "(set T (table [s v w x] (list s (% i 7) (% i 2) (% i 20)))) "
        "(set TS (table [s v w x] (list (as 'STR s) (% i 7) (% i 2) (% i 20)))) "
        "(set lim 3) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* {from, the projection}: the outer select groups by [kind w] with a
     * count and a count distinct; the oracle runs it over the
     * materialized inner select */
    const struct { const char* from; const char* proj; uint64_t coded; } cases[] = {
        { "T", "lu: (lower s) kind: (if (like lu \"*.html\") \"html\" (like lu \"*.php\") \"php\" \"other\")", 1 },
        { "TS", "lu: (lower s) kind: (if (like lu \"*.html\") \"html\" (like lu \"*.php\") \"php\" \"other\")", 1 },
        { "T", "kind: (if (like s \"*.html\") \"html\" (if (> v 3) \"hi\" \"lo\"))", 1 },
        { "T", "kind: (if (and (like s \"*.html\") (== w 0)) \"h0\" (> x 15) \"big\" \"rest\")", 1 },
        { "(take T 100)", "kind: (if (> v 4) \"a\" (< v 1) \"a\" (== w 1) \"b\" \"a\")", 1 },
        { "T", "kind: (if (like s \"*.php\") \"\" \"p\")", 0 },
        { "T", "kind: (if v \"nz\" \"z\")", 0 },
        { "T", "kind: (if (> v lim) \"a\" \"b\")", 0 },
        { "T", "kind: (if (> v 3) (if (> v 5) \"a\" \"b\") \"c\")", 0 },
    };
    char q[1024], o[1024];
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        snprintf(q, sizeof q, "(set R (select {from: (select {from: %s %s w: w x: x}) by: [kind w] c: (count x) d: (count (distinct x))}))",
                 cases[c].from, cases[c].proj);
        snprintf(o, sizeof o, "(do (set M (select {from: %s %s w: w x: x})) "
                 "(set O (select {from: M by: [kind w] c: (count x) d: (count (distinct x))})) "
                 "(set OD (select {from: (select {from: M by: [kind w x]}) by: [kind w] d: (count x)})) 0)",
                 cases[c].from, cases[c].proj);
        r = ray_eval_str(o);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        for (int budgeted = 1; budgeted >= 0; budgeted--) {
            if (budgeted) ray_derived_key_mem_budget_set_for_test(512 * 1024);
            agg_route_reset();
            r = ray_eval_str(q);
            ray_derived_key_mem_budget_set_for_test(0);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
            TEST_ASSERT_FMT(agg_route_stats().key_if_coded == cases[c].coded, "%s, budgeted %d: %llu coded",
                            q, budgeted, (unsigned long long)agg_route_stats().key_if_coded);
            if (cases[c].coded)
                TEST_ASSERT_FMT(agg_route_stats().key_domain_evals == 0 && agg_route_stats().key_text_syms == 1,
                                "%s, budgeted %d: coded, not per symbol", q, budgeted);
            r = ray_eval_str("(and (== (type (at R 'kind)) (type (at M 'kind))) "
                             "(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at O c))) (cols O))))) "
                             "(all (== (at R 'd) (at OD 'd))) (== (sum (at R 'c)) (count M)))");
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s, budgeted %d: the materialized select's groups, in its order", q, budgeted);
            ray_release(r);
        }
    }
    /* The same ifs as by-dict keys of a select with outputs: coded, the
     * groups of the materialized select's [kind w] in its order; a by-dict
     * of keys alone (the distinct) keeps the STR key, row-wise. */
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        const char* pj = strstr(cases[c].proj, "kind: ");
        if (!pj || strncmp(cases[c].proj, "lu:", 3) == 0) continue;   /* no aliases in a by-dict */
        snprintf(q, sizeof q, "(set R (select {from: %s by: {%s w: w} c: (count x) d: (count (distinct x))}))", cases[c].from, pj);
        snprintf(o, sizeof o, "(do (set M (select {from: %s %s w: w x: x})) "
                 "(set O (select {from: M by: [kind w] c: (count x) d: (count (distinct x))})) "
                 "(set OD (select {from: (select {from: M by: [kind w x]}) by: [kind w] d: (count x)})) 0)",
                 cases[c].from, pj);
        r = ray_eval_str(o);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        agg_route_reset();
        r = ray_eval_str(q);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_FMT(agg_route_stats().key_if_coded == cases[c].coded, "%s: %llu coded",
                        q, (unsigned long long)agg_route_stats().key_if_coded);
        r = ray_eval_str("(and (== (type (at R 'kind)) (type (at M 'kind))) "
                         "(all (== (ser (map (fn [c] (as 'STR (at R c))) (cols R))) (ser (map (fn [c] (as 'STR (at O c))) (cols O))))) "
                         "(all (== (at R 'd) (at OD 'd))) (== (sum (at R 'c)) (count M)))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: the materialized select's groups, in its order", q);
        ray_release(r);
    }
    agg_route_reset();
    r = ray_eval_str("(set R (select {from: T by: {kind: (if (like s \"*.html\") \"html\" \"rest\")}}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_if_coded, 0);
    r = ray_eval_str("(and (== (type (at R 'kind)) 'STR) (all (== (as 'STR (at R 'kind)) [\"html\" \"rest\"])))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the distinct keys, STR");
    ray_release(r);
    /* by hand, the first: html i = 0, 3 mod 5, php 1 mod 5, the rest
     * other; two values of x per residue of i mod 10 */
    r = ray_eval_str("(do (set R (select {from: (select {from: T lu: (lower s) kind: (if (like lu \"*.html\") \"html\" (like lu \"*.php\") \"php\" \"other\") w: w x: x}) by: [kind w] c: (count x) d: (count (distinct x))})) "
                     "(and (all (== (as 'STR (at R 'kind)) [\"html\" \"php\" \"other\" \"html\" \"php\" \"other\"])) (all (== (at R 'w) [0 1 0 1 0 1])) "
                     "(all (== (at R 'c) [14400 7200 14400 14400 7200 14400])) (all (== (at R 'd) [4 2 4 4 2 4]))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "six groups in first-seen order, 14400/7200 rows, 4/2 distinct x");
    ray_release(r);
#ifndef RAY_OS_WINDOWS
    /* a parted table: row-wise, the same groups */
    r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_ifc\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_ifc/p/2024.01.01/t/\" (take T 36000) \"/tmp/rf_agg_contract_ifc/p/.sym\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_ifc/p/2024.01.02/t/\" (take T -36000) \"/tmp/rf_agg_contract_ifc/p/.sym\") "
                                  "(set TP (.db.parted.get \"/tmp/rf_agg_contract_ifc/p/\" 't)) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    agg_route_reset();
    r = ray_eval_str("(set RP (select {from: (select {from: TP lu: (lower s) kind: (if (like lu \"*.html\") \"html\" (like lu \"*.php\") \"php\" \"other\") w: w x: x}) by: [kind w] c: (count x) asc: [kind w]}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_if_coded, 0);
    r = ray_eval_str("(and (all (== (as 'STR (at RP 'kind)) [\"html\" \"html\" \"other\" \"other\" \"php\" \"php\"])) (all (== (at RP 'c) [14400 14400 14400 14400 7200 7200])))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the parted table's groups row-wise");
    ray_release(r);
    r = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_agg_contract_ifc\")"));
    if (r) ray_release(r);
#endif
    PASS();
}

/* A by-dict key of an if over a SYM column and the text literal "" — a STR
 * column, as the select types it — that only the grouping reads is the
 * column's codes (key_if_sym_codes): each answer is the row-wise one (the
 * path off), byte for byte, its key STR, over the global table's symbols, a
 * FILE domain, a compressed (FSST) one and a Parquet file's read whole and
 * scanned (a domain built in memory); the literal in either arm, ""
 * first seen and not, cells that are "" (the null symbol) beside it, under
 * a where:, a sort and take on an output, a table below the parallel
 * threshold, keys of few values each (which group by dense slots
 * otherwise, in their code order).  Row-wise, the same answers: the key
 * sorted on or read by an output, a literal the select reads as a symbol
 * (the key SYM), a numeric condition, keys alone. */
static test_result_t test_if_sym_codes_route(void) {
    static const char* const setup =
        "(set N 72000) (set i (til N)) "
        "(set W (as 'SYM [\"\" \"http://a.example/x\" \"r2\" \"https://www.b.example/some/longer/path?q=1\" \"r4\" \"r5\" \"r6\" \"r7\"])) "
        "(set T0 (table [r rr c v u] (list (at W (% (* 7 i) 8)) (at W (% (+ 1 (* 7 i)) 8)) (% i 3) (% i 11) (at (as 'SYM [u1 u2 u3]) (% (div i 5) 3))))) "
        "(set T T0) 0";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* {query over T, the route expected} */
    const struct { const char* q; uint64_t coded; } cases[] = {
        { "(select {from: T by: {v: v k: (if (and (== c 0) (< v 5)) r \"\") u: u} n: (count u) desc: n take: [5 10]})", 1 },
        { "(select {from: T by: {k: (if (!= c 0) \"\" r)} n: (count u)})", 1 },
        { "(select {from: T by: {k: (if (== c 0) rr \"\")} n: (count u)})", 1 },
        { "(select {from: T by: {k: (if (== c 0) rr \"\") v: v} n: (count u) s: (sum v)})", 1 },
        { "(select {from: T by: {k: (if (== c 0) rr \"\") u: u} n: (count u) m: (max v) desc: n take: 7})", 1 },
        { "(select {from: T by: {k: (if (== c 2) rr \"\")} n: (count u) where: (> v 3)})", 1 },
        { "(select {from: (take T 100) by: {k: (if (== c 0) rr \"\") v: v} n: (count u)})", 1 },
        { "(select {from: T by: {k: (if (== c 1) r \"\")} n: (count u) asc: k})", 0 },
        { "(select {from: T by: {k: (if (== c 1) r \"\")} n: (count u) f: (first k)})", 0 },
        { "(select {from: T by: {k: (if (== c 0) r \"zz\")} n: (count u)})", 0 },
        { "(select {from: T by: {k: (if c r \"\")} n: (count u)})", 0 },
        { "(select {from: T by: {k: (if (== c 0) r \"\")}})", 0 },
    };
    const char* const tables[] = { "T0", "TF", "TZ", "TP", "TS" };
#ifndef RAY_OS_WINDOWS
    r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_ifs\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_ifs/f/\" T0 \"/tmp/rf_agg_contract_ifs/f.sym\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_ifs/z/\" T0 \"/tmp/rf_agg_contract_ifs/z.sym\") 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(ray_sym_domain_compress(ray_test_tmp("/tmp/rf_agg_contract_ifs/z.sym")), RAY_OK);
    r = ray_eval_str(ray_test_tmp("(do (set TF (.db.splayed.get \"/tmp/rf_agg_contract_ifs/f/\" \"/tmp/rf_agg_contract_ifs/f.sym\")) "
                                  "(set TZ (.db.splayed.get \"/tmp/rf_agg_contract_ifs/z/\" \"/tmp/rf_agg_contract_ifs/z.sym\")) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* a Parquet file's text columns read as SYM, read whole and scanned:
     * their symbols in a domain built in memory, read from its atoms */
    r = ray_eval_str(ray_test_tmp("(do (.parquet.write (select {from: T0 r: (as 'STR r) rr: (as 'STR rr) c: c v: v u: (as 'STR u)}) \"/tmp/rf_agg_contract_ifs/t.parquet\") "
                                  "(set TP (.parquet.read {types: ['SYM 'SYM 'I64 'I64 'SYM]} \"/tmp/rf_agg_contract_ifs/t.parquet\")) "
                                  "(set TS (.parquet.scan {types: ['SYM 'SYM 'I64 'I64 'SYM]} \"/tmp/rf_agg_contract_ifs/t.parquet\")) 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const size_t n_tables = 5;
#else
    const size_t n_tables = 1;
#endif
    char src[1024];
    for (size_t t = 0; t < n_tables; t++) {
        snprintf(src, sizeof src, "(set T %s)", tables[t]);
        r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
            ray_select_if_sym_codes_off_for_test(true);
            snprintf(src, sizeof src, "(set O %s)", cases[c].q);
            r = ray_eval_str(src);
            ray_select_if_sym_codes_off_for_test(false);
            TEST_ASSERT_NOT_NULL(r);
            if (RAY_IS_ERR(r)) {
                /* (take T 100) of the scanned file raises on either path
                 * (take of a Parquet scan): the same error */
                char code[64];
                snprintf(code, sizeof code, "%s", ray_err_code(r));
                ray_error_free(r);
                snprintf(src, sizeof src, "(set R %s)", cases[c].q);
                r = ray_eval_str(src);
                TEST_ASSERT_NOT_NULL(r);
                TEST_ASSERT_FMT(RAY_IS_ERR(r) && strcmp(ray_err_code(r), code) == 0,
                                "%s over %s: the row-wise error %s", cases[c].q, tables[t], code);
                ray_error_free(r);
                continue;
            }
            ray_release(r);
            agg_route_reset();
            snprintf(src, sizeof src, "(set R %s)", cases[c].q);
            r = ray_eval_str(src);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
            TEST_ASSERT_FMT(agg_route_stats().key_if_sym_codes == cases[c].coded, "%s over %s: %llu coded",
                            cases[c].q, tables[t], (unsigned long long)agg_route_stats().key_if_sym_codes);
            r = ray_eval_str("(and (== (type (at R 'k)) (type (at O 'k))) (> (count R) 0) (all (== (ser R) (ser O))))");
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s over %s: the row-wise answer, byte for byte", cases[c].q, tables[t]);
            ray_release(r);
        }
    }
    /* by hand: the key STR, in first-seen order — the literal's "" first
     * (row 0 chooses it), with the 48000 rows of c 1 and 2 and the 3000
     * empty cells of c 0; the literal second when row 0 is a text */
    r = ray_eval_str("(set R (select {from: T0 by: {k: (if (!= c 0) \"\" r)} n: (count u)}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (type (at R 'k)) 'STR) (== (count R) 8) (== (at (at R 'k) 0) \"\") "
                     "(== (at (at R 'n) 0) 51000) (== (sum (at R 'n)) N))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "eight STR groups, \"\" first with 51000 rows");
    ray_release(r);
    r = ray_eval_str("(set R (select {from: T0 by: {k: (if (== c 0) rr \"\")} n: (count u)}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(and (== (type (at R 'k)) 'STR) (== (count R) 8) (== (at (at R 'k) 0) \"http://a.example/x\") "
                     "(== (at (at R 'k) 1) \"\") (== (at (at R 'n) 1) 51000))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT(r->type == -RAY_BOOL && r->b8, "the first row's text first, \"\" second with 51000 rows");
    ray_release(r);
    /* a column named eval: (eval nameK) as a call still runs eval, which
     * reads the key k by its name — another key or an output reading it
     * sees the STR key, row-wise (m STR, each n str); read by the grouping
     * alone, the codes */
    r = ray_eval_str("(do (set X (table [r q eval] (list [a a b c] [true false true false] (til 4)))) (set nameK (quote k)) 0)");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; uint64_t coded; const char* check; } evals[] = {
        { "(select {from: X by: {k: (if q r \"\") m: (eval nameK)} n: (count r)})", 0,
          "(and (== (type (at R 'k)) 'STR) (== (type (at R 'm)) 'STR) (== (count R) 3))" },
        { "(select {from: X by: {k: (if q r \"\")} n: (type (first (eval nameK)))})", 0,
          "(and (== (type (at R 'k)) 'STR) (== (count R) 3) (all (== (at R 'n) 'str)))" },
        { "(select {from: X by: {k: (if q r \"\")} n: (count r)})", 1,
          "(and (== (type (at R 'k)) 'STR) (== (count R) 3) (all (== (at R 'n) [1 2 1])))" },
    };
    for (size_t c = 0; c < sizeof(evals)/sizeof(evals[0]); c++) {
        ray_select_if_sym_codes_off_for_test(true);
        snprintf(src, sizeof src, "(set O %s)", evals[c].q);
        r = ray_eval_str(src);
        ray_select_if_sym_codes_off_for_test(false);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        agg_route_reset();
        snprintf(src, sizeof src, "(set R %s)", evals[c].q);
        r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        TEST_ASSERT_FMT(agg_route_stats().key_if_sym_codes == evals[c].coded, "%s: %llu coded",
                        evals[c].q, (unsigned long long)agg_route_stats().key_if_sym_codes);
        r = ray_eval_str(evals[c].check);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: the STR key's answer", evals[c].q);
        ray_release(r);
        r = ray_eval_str("(all (== (ser R) (ser O)))");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_FMT(r->type == -RAY_BOOL && r->b8, "%s: the row-wise answer, byte for byte", evals[c].q);
        ray_release(r);
    }
#ifndef RAY_OS_WINDOWS
    r = ray_eval_str("(do (set T 0) (set TF 0) (set TZ 0) (set TP 0) (set TS 0) 0)");
    if (r) ray_release(r);
    r = ray_eval_str(ray_test_tmp("(.sys.exec \"rm -rf /tmp/rf_agg_contract_ifs\")"));
    if (r) ray_release(r);
#endif
    PASS();
}

/* The legacy dense-array grouping seeds the workers' sets lazily and its
 * parallel merge skips the chunks a worker never seeded.  agg_route_stats()
 * shows the merge ran (da_lazy_merges) and the (worker, chunk) pairs it
 * skipped (da_lazy_skipped).  Which worker takes which rows is the pool's
 * choice, so the skip count is asserted only where the keys decide it:
 * four values across an 18-chunk range reach at most four chunks of any
 * worker, so each of the three workers past the first skips at least 14.  The sorted and
 * scattered groupings of 1103 keys check the merged values. */
static test_result_t test_dense_array_lazy_merge_route(void) {
    /* Four workers: within the accumulator budget of every case below (the
     * budget is rows over cells per worker; past it the grouping partitions
     * the slots instead and no lazy merge runs), whatever the host's count. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    static const char* const setup =
        "(set Gz 1103) "
        "(set iz (til (* 500 Gz))) "
        "(set wz (as 'SYM [\"a\" \"bb\" \"ccc\" \"dddd\" \"eeeee\" \"ffffff\" \"ggggggg\"])) "
        "(set Tz (table [k kx v nv w] (list (+ 5000 (div iz 500)) (+ 5000 (% (* iz 7919) Gz)) iz (- 0 iz) (at wz (% iz 7))))) "
        "(set is (til 70000)) "
        "(set Ts (table [k v w] (list (at [5000 5400 5800 6103] (% is 4)) is (at wz (% is 7)))))";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const struct { const char* q; const char* chk; } cases[] = {
        /* sorted: a group's 500 rows are i = 500g..500g+499 */
        { "(set R (select {l: (sum (strlen w)) c: (count v) s: (sum v) mn: (min v) mx: (max nv) from: Tz by: k}))",
          "(+ (+ (+ (if (== (count R) 1103) 1 0) (if (all (== (at R 'c) 500)) 1 0))"
          " (+ (if (all (== (at R 's) (+ (* 250000 (- (at R 'k) 5000)) 124750))) 1 0) (if (all (== (at R 'mn) (* 500 (- (at R 'k) 5000)))) 1 0)))"
          " (+ (if (all (== (at R 'mx) (- 0 (* 500 (- (at R 'k) 5000))))) 1 0) (if (== (sum (at R 'l)) (sum (strlen (at Tz 'w)))) 1 0)))" },
        /* scattered: a group's rows are one residue class mod 1103, so
         * its smallest row is below 1103 and its largest 499 classes on */
        { "(set R (select {l: (sum (strlen w)) c: (count v) s: (sum v) mn: (min v) mxv: (max v) from: Tz by: kx}))",
          "(+ (+ (+ (if (== (count R) 1103) 1 0) (if (all (== (at R 'c) 500)) 1 0))"
          " (+ (if (== (sum (at R 's)) (sum (at Tz 'v))) 1 0) (if (all (< (at R 'mn) 1103)) 1 0)))"
          " (+ (if (all (== (- (at R 'mxv) (at R 'mn)) 550397)) 1 0) (if (== (sum (at R 'l)) (sum (strlen (at Tz 'w)))) 1 0)))" },
        /* sparse: group j holds i = 4m + j, m < 17500 */
        { "(set R (select {l: (sum (strlen w)) c: (count v) s: (sum v) mn: (min v) from: Ts by: k}))",
          "(+ (+ (+ (if (all (== (at R 'k) [5000 5400 5800 6103])) 1 0) (if (all (== (at R 'c) 17500)) 1 0))"
          " (+ (if (all (== (at R 's) (+ 612465000 (* 17500 [0 1 2 3])))) 1 0) (if (all (== (at R 'mn) [0 1 2 3])) 1 0)))"
          " (+ (if (== (count R) 4) 1 0) (if (== (sum (at R 'l)) (sum (strlen (at Ts 'w)))) 1 0)))" },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        agg_route_reset();
        ray_t* out = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        agg_route_stats_t st = agg_route_stats();
        ray_release(out);
        TEST_ASSERT_EQ_I(st.da_lazy_merges, 1);
        if (c == 2)
            TEST_ASSERT_FMT(st.da_lazy_skipped >= 14u * 3u,
                            "sparse keys: %llu (worker, chunk) pairs skipped, expected at least 42",
                            (unsigned long long)st.da_lazy_skipped);
        ray_t* chk = ray_eval_str(cases[c].chk);
        TEST_ASSERT_NOT_NULL(chk); TEST_ASSERT_FALSE(RAY_IS_ERR(chk));
        TEST_ASSERT_FMT(chk->type == -RAY_I64 && chk->i64 == 6, "case %zu: %lld of 6 value checks hold", c,
                        chk->type == -RAY_I64 ? (long long)chk->i64 : -1LL);
        ray_release(chk);
    }
    PASS();
}

/* The distinct count of a plain SYM column above the parallel floor sets
 * its code bits on the pool: a cancel landing before that dispatch, or
 * before any earlier one of the query, answers `cancel` (the count's own
 * check, else the execute boundary) and never a count of the bits some
 * tasks set; armed past the last dispatch, the count. */
static test_result_t test_sym_distinct_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* r = ray_eval_str("(set cdc (as 'SYMBOL (map (fn [j] (format \"d%\" (% (* j 7919) 50000))) (til 200000))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    const char* q = "(count (distinct cdc))";
    int cancelled = 0, answered = 0;
    for (int mode = 0; mode < 2; mode++)
        for (int k = 1; k <= 8; k++) {
            ray_pool_test_cancel_at((uint32_t)k, mode == 1);
            ray_t* got = ray_eval_str(q);
            ray_pool_test_cancel_at(0, false);
            ray_clear_interrupt();
            TEST_ASSERT_NOT_NULL(got);
            if (RAY_IS_ERR(got)) {
                bool is_cancel = strcmp(ray_err_code(got), "cancel") == 0;
                ray_error_free(got);
                TEST_ASSERT_FMT(is_cancel, "mode %d, cancel before dispatch %d: an error other than cancel", mode, k);
                cancelled++;
                continue;
            }
            TEST_ASSERT_FMT(got->type == -RAY_I64 && got->i64 == 50000,
                            "mode %d, cancel before dispatch %d: %lld distinct, want 50000", mode, k,
                            got->type == -RAY_I64 ? (long long)got->i64 : -1LL);
            ray_release(got);
            answered++;
        }
    TEST_ASSERT_FMT(cancelled > 0 && answered > 0, "%d cancelled, %d answered", cancelled, answered);
    PASS();
}

/* A grouping on integer or SYM keys whose aggregates are all COUNTs, over
 * keys held in runs of equal values, collapses each run into one record
 * (the runs route).  The same query with a float SUM beside the counts takes the
 * radix route: its key and count columns must be the runs route's, in the
 * same order (first-seen for the whole group, count then first row for the
 * top N), over runs of 5 that cross the 1024-row vectors and the tasks,
 * keys seen again in later runs, nulls among the keys, one to three keys
 * (a SYM one, a computed one), each read in place and by range from a
 * compressed file.  Integer sums, means and extrema ride in the runs as
 * states.  Keys without runs keep the radix route.  Under a
 * where: the runs are those of the selected rows (u < 950000000 keeps
 * rows at random, never splitting a run but shortening it): the counts sum
 * to the selected rows (groups -1 below). */
#define CRUN_DIR "/tmp/rayforce_test_count_runs/t/"
static test_result_t test_count_runs_route(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_count_runs"));
    /* 1.2M rows: runs of 5 over 60011 keys, each seen in 4 runs (the last
     * few keys in 3); k sparse 64-bit, h the same as I32, z zeros for the
     * radix twin, n a key with nulls, s a SYM of the key (the null symbol
     * among its 13 values), t a key of its own (3 values in runs of 7, so
     * a run of k holds two of t and a k meets every t), u keys without runs,
     * dt (DATE), sh (I16) and ub (U8) inputs of their own on every row */
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(set ci (til 1200000))"
        "(set cg (% (div ci 5) 60011))"
        "(set cy (as 'SYMBOL (map (fn [j] (if (== j 4) \"\" (format \"y%\" j))) (til 13))))"
        "(set CR (table [k h z n s t u f dt sh ub] (list (* cg 7919000003) (as 'I32 (* cg 35771))"
        " (* ci 0) (+ (* cg 7919000003) (at [0 0 0 0Nl 0 0 0] (% cg 7))) (at cy (% cg 13))"
        " (% (div ci 7) 3) (% (* ci 2654435761) 1000000007) (as 'F64 (* ci 0))"
        " (as 'DATE (% ci 10007)) (as 'I16 (% ci 30011)) (as 'U8 (% ci 251)))))"
        "(.db.splayed.set \"" CRUN_DIR "\" CR {compress: true})"
        "(set CM (.db.splayed.get \"" CRUN_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* groups: the whole group's count (0: a top N) */
    static const struct { const char* runs; const char* radix; agg_route_t route; int64_t groups; } cases[] = {
        { "(select {from:X by:k c:(count k)})",
          "(select {from:X by:k c:(count k) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
        { "(select {from:X by:k c:(count k) desc:c take:10})",
          "(select {from:X by:k c:(count k) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:k c:(count k) asc:c take:7})",
          "(select {from:X by:k c:(count k) zz:(sum f) asc:c take:7})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:h c:(count h) d:(count z) desc:c take:10})",
          "(select {from:X by:h c:(count h) d:(count z) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:n c:(count n) desc:c take:10})",
          "(select {from:X by:n c:(count n) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:[k s] c:(count k)})",
          "(select {from:X by:[k s] c:(count k) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
        { "(select {from:X by:[k t] c:(count k)})",
          "(select {from:X by:[k t] c:(count k) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 180033 },
        { "(select {from:X by:[t k] c:(count t) desc:c take:10})",
          "(select {from:X by:[t k] c:(count t) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:[s n] c:(count s) desc:c take:10})",
          "(select {from:X by:[s n] c:(count s) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:{h: h s: s m: (div k 3)} c:(count h) asc:c take:6})",
          "(select {from:X by:{h: h s: s m: (div k 3)} c:(count h) zz:(sum f) asc:c take:6})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:u c:(count u) desc:c take:10})",
          "(select {from:X by:u c:(count u) zz:(sum f) desc:c take:10})", AGG_ROUTE_V2_RADIX, 0 },
        { "(select {from:X by:k c:(count k) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:[k s] c:(count k) where:(< u 950000000)})",
          "(select {from:X by:[k s] c:(count k) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:n c:(count n) where:(< u 950000000) desc:c take:10})",
          "(select {from:X by:n c:(count n) zz:(sum f) where:(< u 950000000) desc:c take:10})", AGG_ROUTE_V2_RUNS, 0 },
        { "(select {from:X by:u c:(count u) where:(< u 950000000) desc:c take:10})",
          "(select {from:X by:u c:(count u) zz:(sum f) where:(< u 950000000) desc:c take:10})", AGG_ROUTE_V2_RADIX, 0 },
        /* runs carrying states: integer sums, extrema (n's nulls), means */
        { "(select {from:X by:k c:(count k) hs:(sum h) nx:(max n) nm:(min n)})",
          "(select {from:X by:k c:(count k) hs:(sum h) nx:(max n) nm:(min n) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
        { "(select {from:X by:[k s] c:(count k) ta:(avg t) tl:(min t) th:(max t)})",
          "(select {from:X by:[k s] c:(count k) ta:(avg t) tl:(min t) th:(max t) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
        { "(select {from:X by:k c:(count k) ts:(sum t) us:(sum u) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) ts:(sum t) us:(sum u) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:h c:(count h) hs:(sum h) desc:hs take:10})",
          "(select {from:X by:h c:(count h) hs:(sum h) zz:(sum f) desc:hs take:10})", AGG_ROUTE_V2_RUNS, 0 },
        /* inputs of mixed widths (8, 4, 2 and 1 bytes), both orders, with
         * and without a where: (its gathered inputs one area each) */
        { "(select {from:X by:k c:(count k) hs:(sum k) hh:(min h) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) hs:(sum k) hh:(min h) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:k c:(count k) hh:(min h) hs:(sum k) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) hh:(min h) hs:(sum k) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:k c:(count k) us:(sum u) dl:(min dt) dh:(max dt) ss:(sum sh) bs:(sum ub) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) us:(sum u) dl:(min dt) dh:(max dt) ss:(sum sh) bs:(sum ub) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:k c:(count k) bs:(sum ub) ss:(sum sh) dh:(max dt) dl:(min dt) us:(sum u) where:(< u 950000000)})",
          "(select {from:X by:k c:(count k) bs:(sum ub) ss:(sum sh) dh:(max dt) dl:(min dt) us:(sum u) zz:(sum f) where:(< u 950000000)})", AGG_ROUTE_V2_RUNS, -1 },
        { "(select {from:X by:k c:(count k) us:(sum u) dl:(min dt) dh:(max dt) ss:(sum sh) bs:(sum ub) hh:(min h)})",
          "(select {from:X by:k c:(count k) us:(sum u) dl:(min dt) dh:(max dt) ss:(sum sh) bs:(sum ub) hh:(min h) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
        { "(select {from:X by:k c:(count k) hh:(min h) bs:(sum ub) ss:(sum sh) dh:(max dt) dl:(min dt) us:(sum u)})",
          "(select {from:X by:k c:(count k) hh:(min h) bs:(sum ub) ss:(sum sh) dh:(max dt) dl:(min dt) us:(sum u) zz:(sum f)})", AGG_ROUTE_V2_RUNS, 60011 },
    };
    int64_t kept = 0;              /* the rows u < 950000000 keeps */
    for (int64_t i = 0; i < 1200000; i++) kept += (i * 2654435761LL) % 1000000007LL < 950000000LL;
    for (int src = 0; src < 2; src++)
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            const char* tn = src ? "CM" : "CR";
            char qa[512], qb[512], qc[1600];
            const char* x = strstr(cases[c].runs, "X");
            snprintf(qa, sizeof qa, "%.*s%s%s", (int)(x - cases[c].runs), cases[c].runs, tn, x + 1);
            x = strstr(cases[c].radix, "X");
            snprintf(qb, sizeof qb, "%.*s%s%s", (int)(x - cases[c].radix), cases[c].radix, tn, x + 1);
            agg_route_reset();
            ray_t* got = ray_eval_str(qa);
            agg_route_stats_t st = agg_route_stats();
            TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got)); ray_release(got);
            TEST_ASSERT_FMT(st.routes[cases[c].route] == 1 && st.routes[AGG_ROUTE_V2_RUNS + AGG_ROUTE_V2_RADIX - cases[c].route] == 0,
                            "%s case %zu: runs %d radix %d", tn, c,
                            (int)st.routes[AGG_ROUTE_V2_RUNS], (int)st.routes[AGG_ROUTE_V2_RADIX]);
            agg_route_reset();
            got = ray_eval_str(qb);
            st = agg_route_stats();
            TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got)); ray_release(got);
            TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 1, "%s case %zu: the twin is not radix", tn, c);
            /* the twin's columns but s, and the closed forms of the counts */
            snprintf(qc, sizeof qc,
                "(do (set ra %s) (set rb %s) (set ck (first (key ra)))"
                " (sum (as 'I64 (list (and (== (count (key rb)) (+ 1 (count (key ra)))) (all (== (key ra) (take (key rb) (count (key ra))))))"
                "    (all (map (fn [x] (all (== (at ra x) (at rb x)))) (key ra)))"
                "    (all (== (at ra 'c) (at rb 'c)))"
                "    (or (== %lld 0) (== (sum (at ra 'c)) %lld))"
                "    (or (<= %lld 0) (== (count ra) %lld))))))", qa, qb,
                (long long)cases[c].groups, (long long)(cases[c].groups < 0 ? kept : 1200000),
                (long long)cases[c].groups, (long long)cases[c].groups);
            ray_t* chk = ray_eval_str(qc);
            TEST_ASSERT_NOT_NULL(chk); TEST_ASSERT_FALSE(RAY_IS_ERR(chk));
            TEST_ASSERT_FMT(chk->type == -RAY_I64 && chk->i64 == 5, "%s case %zu: %lld of 5 checks hold", tn, c,
                            chk->type == -RAY_I64 ? (long long)chk->i64 : -1LL);
            ray_release(chk);
        }
    r = ray_eval_str("(set CM 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_count_runs"));
    PASS();
}

/* A full grouping emits its groups in first-seen order: the partitions'
 * groups, each list built in first-row order, are merged straight into the
 * output columns, or (fewer groups than a parallel emit wants) into an
 * order array that the emit reads (a list out of first-row order, the table
 * stack's, is placed through the map of every input position:
 * tablestack_routes).  Over 1.2M rows whose first
 * 300007 rows hold every key once (each key's first row; later rows repeat
 * keys at random), the keys come back as those rows, in that order, with
 * the counts and sums a C oracle gives; the runs route over a where: gives
 * its keys in row order. */
static test_result_t test_first_seen_merge_order(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    enum { N = 1200000, G = 300007, Q = 40009 };
    ray_t* r = ray_eval_str(
        "(set fi (concat (til 300007) (% (* (+ 300007 (til 899993)) 2654435761) 300007)))"
        "(set FS (table [k q v w r] (list (* (% (* fi 7919) 300007) 7919000003) (* (% fi 40009) 7919000003)"
        " (% fi 1000) (% (til 1200000) 12) (* (div (til 1200000) 4) 7919000003))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    ray_t* hdr = NULL;
    int64_t* cnt = (int64_t*)scratch_calloc(&hdr, ((size_t)G + Q) * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(cnt);
    int64_t* cq = cnt + G;
    /* the oracle: rows per key index (key index i: row i, then the repeats) */
    for (int64_t i = 0; i < N; i++) cnt[i < G ? i : (i * 2654435761LL) % G]++;
    for (int64_t i = 0; i < G; i++) cq[i % Q] += cnt[i];
    static const struct { const char* q; agg_route_t route; int order; int64_t groups; } cases[] = {
        { "(select {from:FS by:k c:(count k) s:(sum v)})", AGG_ROUTE_V2_RADIX,
          AGG_ORDER_MERGE_EMIT, G },
        { "(select {from:FS by:q c:(count q)})", AGG_ROUTE_V2_RADIX, AGG_ORDER_MERGE, Q },
        { "(select {from:FS by:r c:(count r) where:(!= w 1)})", AGG_ROUTE_V2_RUNS,
          AGG_ORDER_MERGE_EMIT, N / 4 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        agg_route_reset();
        ray_t* got = ray_eval_str(cases[c].q);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
        TEST_ASSERT_FMT(st.routes[cases[c].route] == 1 &&
                        st.emit_order == cases[c].order,
                        "case %zu: route %d order %d", c, (int)st.routes[cases[c].route], (int)st.emit_order);
        int64_t gn = cases[c].groups;
        TEST_ASSERT_FMT(ray_table_nrows(got) == gn, "case %zu: %lld groups", c, (long long)ray_table_nrows(got));
        const int64_t* gk = ray_data(ray_table_get_col_idx(got, 0));
        const int64_t* gc = ray_data(ray_table_get_col_idx(got, 1));
        const int64_t* gs = ray_table_ncols(got) > 2 ? ray_data(ray_table_get_col_idx(got, 2)) : NULL;
        for (int64_t g = 0; g < gn; g++) {
            int64_t want_k, want_c;
            if (c == 2) {              /* r: a key every 4 rows, w drops rows i % 12 == 1 */
                want_k = g * 7919000003LL; want_c = 0;
                for (int64_t i = 4 * g; i < 4 * g + 4; i++) want_c += i % 12 != 1;
            } else if (gn == Q) {
                want_k = g * 7919000003LL; want_c = cq[g];
            } else {
                want_k = ((g * 7919) % G) * 7919000003LL; want_c = cnt[g];
            }
            TEST_ASSERT_FMT(gk[g] == want_k && gc[g] == want_c,
                            "case %zu group %lld: key %lld count %lld (want %lld %lld)", c, (long long)g,
                            (long long)gk[g], (long long)gc[g], (long long)want_k, (long long)want_c);
            if (gs) TEST_ASSERT_FMT(gs[g] == want_c * (g % 1000), "case %zu group %lld: sum %lld",
                                    c, (long long)g, (long long)gs[g]);
        }
        ray_release(got);
    }
    scratch_free(hdr);
    r = ray_eval_str("(set FS 0) (set fi 0)");
    if (r) ray_release(r);
    PASS();
}

/* A float key without a -0.0 or a NaN among its values groups by its bits on
 * the integer strategies (the radix route here: 50021 keys, no runs) and
 * gives the groups, counts and first-seen order a C oracle gives; one -0.0
 * (grouped with 0.0) or one NaN keeps the key on the hash strategy (the
 * indexed route), which groups them as before (release builds compile with
 * -fno-signed-zeros: the scan reads the bits, and make test-release runs
 * this too).  From a compressed splayed table the encoded float key takes
 * the hash strategy, which decodes it whole; the next grouping reads that
 * decode in place while the still encoded input stages its chunks: the
 * compact fused pass reads the key as a 64-bit field (before, the key's
 * field broke the compact layout and the record staging wrote it as 0),
 * and under a where: the fused pass stages each selected row's bits.  Twelve workers: on two to eight a
 * float key leaves the parallel engine (agg_v2_parallel_wide). */
#define F64K_DIR "/tmp/rayforce_test_f64_key_bits/t/"
static test_result_t test_f64_key_bits_route(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(12), RAY_OK);
    enum { N = 1200000, G = 50021 };
    ray_t* r = ray_eval_str(
        "(set fk (/ (as 'F64 (% (* (til 1200000) 7919) 50021)) 8.0))"
        "(set FK (table [k v] (list fk (% (til 1200000) 3))))"
        "(set FZ (table [k] (list (concat [-0.0] (take fk 1199999)))))"
        "(set FN (table [k] (list (concat [0Nf] (take fk 1199999)))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    ray_t* hdr = NULL;
    int64_t* cnt = (int64_t*)scratch_calloc(&hdr, (size_t)G * 2 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(cnt);
    int64_t* order = cnt + G;          /* key indices in first-seen order */
    int64_t ng = 0;
    for (int64_t i = 0; i < N; i++) {
        int64_t j = (i * 7919) % G;
        if (!cnt[j]++) order[ng++] = j;
    }
    agg_route_reset();
    ray_t* got = ray_eval_str("(select {from:FK by:k c:(count k) s:(sum v)})");
    agg_route_stats_t st = agg_route_stats();
    TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
    TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 1 && st.routes[AGG_ROUTE_V2_INDEXED] == 0,
                    "radix %d indexed %d", (int)st.routes[AGG_ROUTE_V2_RADIX], (int)st.routes[AGG_ROUTE_V2_INDEXED]);
    TEST_ASSERT_FMT(ray_table_nrows(got) == ng, "%lld groups", (long long)ray_table_nrows(got));
    ray_t* kcol = ray_table_get_col_idx(got, 0);
    TEST_ASSERT_EQ_I(kcol->type, RAY_F64);
    const double* gk = ray_data(kcol);
    const int64_t* gc = ray_data(ray_table_get_col_idx(got, 1));
    for (int64_t g = 0; g < ng; g++)
        TEST_ASSERT_FMT(gk[g] == (double)order[g] / 8.0 && gc[g] == cnt[order[g]],
                        "group %lld: key %g count %lld (want %g %lld)", (long long)g, gk[g], (long long)gc[g],
                        (double)order[g] / 8.0, (long long)cnt[order[g]]);
    ray_release(got);
    /* -0.0 at row 0 joins the 0.0 group; a NaN at row 0 is the null group */
    for (int t = 0; t < 2; t++) {
        agg_route_reset();
        got = ray_eval_str(t ? "(select {from:FN by:k c:(count k)})" : "(select {from:FZ by:k c:(count k)})");
        st = agg_route_stats();
        TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 0 && st.routes[AGG_ROUTE_V2_INDEXED] == 1,
                        "case %d: radix %d indexed %d", t, (int)st.routes[AGG_ROUTE_V2_RADIX],
                        (int)st.routes[AGG_ROUTE_V2_INDEXED]);
        /* row 0 replaces the last row (key index (N-1)*7919 % G) */
        int64_t last = ((int64_t)(N - 1) * 7919) % G;
        int64_t want_groups = ng + (t ? 1 : 0) - (cnt[last] == 1 ? 1 : 0);
        TEST_ASSERT_FMT(ray_table_nrows(got) == want_groups, "case %d: %lld groups, want %lld", t,
                        (long long)ray_table_nrows(got), (long long)want_groups);
        const double* zk = ray_data(ray_table_get_col_idx(got, 0));
        const int64_t* zc = ray_data(ray_table_get_col_idx(got, 1));
        if (t == 0) {          /* the first group: -0.0, and every 0.0 */
            TEST_ASSERT_FMT(zk[0] == 0 && zc[0] == cnt[0] + 1 - (last == 0),
                            "zero group: key %g count %lld", zk[0], (long long)zc[0]);
        } else {
            TEST_ASSERT_FMT(zk[0] != zk[0] && zc[0] == 1, "null group: key %g count %lld", zk[0], (long long)zc[0]);
        }
        ray_release(got);
    }
    scratch_free(hdr);
    r = ray_eval_str("(set FK 0) (set FZ 0) (set FN 0) (set fk 0)");
    if (r) ray_release(r);

    /* the compressed splayed table: 1M near-distinct float keys, an
     * integer input of 1000 values */
    enum { M = 1000003 };
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_f64_key_bits"));
    r = ray_eval_str(ray_test_tmp(
        "(set fi (% (* (til 1200000) 2654435761) 1000003))"
        "(.db.splayed.set \"" F64K_DIR "\" (table [k v] (list (/ (as 'F64 fi) 7.0) (% (til 1200000) 1000))) {compress: true})"
        "(set FC (.db.splayed.get \"" F64K_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    ray_t* mh = NULL;
    int64_t* mc = (int64_t*)scratch_calloc(&mh, (size_t)M * 3 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(mc);
    int64_t* ms = mc + M, *mo = mc + 2 * (size_t)M;
    /* the first grouping reads the key alone: v stays encoded */
    agg_route_reset();
    got = ray_eval_str("(select {from:FC by:k c:(count k)})");
    st = agg_route_stats();
    TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
    TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_INDEXED] == 1, "first run: indexed %d", (int)st.routes[AGG_ROUTE_V2_INDEXED]);
    ray_release(got);
    /* the compact fused pass (the key a plain 64-bit field) and, under a
     * where:, the fused pass staging the selected rows' records */
    static const struct { const char* q; int lim; uint8_t p1; } fcases[] = {
        { "(select {from:FC by:k s:(sum v) c:(count v)})", 1000, AGG_RADIX_P1_FUSED_COMPACT },
        { "(select {from:FC by:k s:(sum v) c:(count v) where:(< v 500)})", 500, AGG_RADIX_P1_FUSED_RECORDS },
    };
    for (size_t fc = 0; fc < 2; fc++) {
        memset(mc, 0, (size_t)M * 3 * sizeof(int64_t));
        int64_t mn = 0;
        for (int64_t i = 0; i < N; i++) {
            if (i % 1000 >= fcases[fc].lim) continue;
            int64_t j = (i * 2654435761LL) % M;
            if (!mc[j]++) mo[mn++] = j;
            ms[j] += i % 1000;
        }
        agg_route_reset();
        got = ray_eval_str(fcases[fc].q);
        st = agg_route_stats();
        TEST_ASSERT_NOT_NULL(got); TEST_ASSERT_FALSE(RAY_IS_ERR(got));
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 1 && st.radix_phase1 == fcases[fc].p1,
                        "case %zu: radix %d phase1 %d", fc, (int)st.routes[AGG_ROUTE_V2_RADIX], (int)st.radix_phase1);
        TEST_ASSERT_FMT(ray_table_nrows(got) == mn, "case %zu: %lld groups, want %lld", fc,
                        (long long)ray_table_nrows(got), (long long)mn);
        const double* ck = ray_data(ray_table_get_col_idx(got, 0));
        const int64_t* cs = ray_data(ray_table_get_col_idx(got, 1));
        const int64_t* cc = ray_data(ray_table_get_col_idx(got, 2));
        for (int64_t g = 0; g < mn; g++)
            TEST_ASSERT_FMT(ck[g] == (double)mo[g] / 7.0 && cs[g] == ms[mo[g]] && cc[g] == mc[mo[g]],
                            "case %zu group %lld: key %g sum %lld count %lld", fc, (long long)g, ck[g],
                            (long long)cs[g], (long long)cc[g]);
        ray_release(got);
    }
    scratch_free(mh);
    r = ray_eval_str("(set FC 0) (set fi 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_f64_key_bits"));
    PASS();
}

/* The runs route's dispatches and the shared emit's (the top-N selection,
 * the first-seen order, the finalize): a cancel landing before any of them,
 * as a cancel request or the pool's flag alone, answers `cancel` over
 * blocks filled with garbage, never counts or keys from buffers the skipped
 * tasks did not write; armed past the last dispatch, the answer.  The
 * radix twin (a SUM beside the count) shares the emit.  A cancel request
 * is armed before each dispatch until the run that answers (the one armed
 * past the last dispatch: every later one runs the same, uncancelled), the
 * pool's flag alone before each of those dispatches and once past them. */
static test_result_t test_count_runs_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* r = ray_eval_str("(set CC (table [k f] (list (* (% (div (til 1200000) 5) 60011) 7919000003) (as 'F64 (til 1200000)))))"
                            "(set CS (table [k z] (list (* (div (til 300000) 5) 7919000003) (til 300000))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* the top 3 (counts 20 at the first keys), the whole group (60011 keys,
     * 1.2M rows), their radix twins, and a radix whole group of 300k rows */
    static const struct { const char* q; int64_t want; } cases[] = {
        { "(do (set cr (select {from:CC by:k c:(count k) desc:c take:3})) (+ (sum (at cr 'c)) (first (at cr 'k))))", 60 },
        { "(do (set cr (select {from:CC by:k c:(count k)})) (+ (+ (sum (at cr 'c)) (count cr)) (at (at cr 'k) 7)))", 1260011 + 7 * 7919000003LL },
        { "(do (set cr (select {from:CC by:k c:(count k) s:(sum f) desc:c take:3})) (+ (sum (at cr 'c)) (first (at cr 'k))))", 60 },
        { "(do (set cr (select {from:CC by:k c:(count k) s:(sum f)})) (+ (+ (sum (at cr 'c)) (count cr)) (at (at cr 'k) 7)))", 1260011 + 7 * 7919000003LL },
        /* runs carrying states (an integer sum) */
        { "(do (set cr (select {from:CC by:k c:(count k) s:(sum k) desc:c take:3})) (+ (sum (at cr 'c)) (first (at cr 'k))))", 60 },
        { "(do (set cr (select {from:CC by:k c:(count k) s:(sum k)})) (+ (+ (sum (at cr 'c)) (count cr)) (at (at cr 'k) 7)))", 1260011 + 7 * 7919000003LL },
        /* below the parallel order's floor: the first-seen map is filled on
         * the pool and read serially */
        { "(do (set cr (select {from:CS by:k c:(count k) s:(sum z)})) (+ (+ (sum (at cr 'c)) (count cr)) (at (at cr 'k) 7)))", 360000 + 7 * 7919000003LL },
    };
    ray_heap_test_scribble(true);
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        int cancelled = 0, answered = 0, last = 24;
        for (int mode = 0; mode < 2; mode++)
            for (int k = 1; k <= last; k++) {
                ray_pool_test_cancel_at((uint32_t)k, mode == 1);
                ray_t* got = ray_eval_str(cases[ci].q);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                if (!got) ray_heap_test_scribble(false);
                TEST_ASSERT_NOT_NULL(got);
                if (RAY_IS_ERR(got)) {
                    char code[64];
                    snprintf(code, sizeof code, "%s", ray_err_code(got));
                    bool is_cancel = strcmp(code, "cancel") == 0;
                    ray_error_free(got);
                    if (!is_cancel) ray_heap_test_scribble(false);
                    TEST_ASSERT_FMT(is_cancel, "case %zu mode %d, cancel before dispatch %d: error %s, not cancel",
                                    ci, mode, k, code);
                    cancelled++;
                    continue;
                }
                bool ok = got->type == -RAY_I64 && got->i64 == cases[ci].want;
                long long v = got->type == -RAY_I64 ? (long long)got->i64 : -1LL;
                ray_release(got);
                if (!ok) ray_heap_test_scribble(false);
                TEST_ASSERT_FMT(ok, "case %zu mode %d, cancel before dispatch %d: %lld, want %lld", ci, mode, k,
                                v, (long long)cases[ci].want);
                answered++;
                if (mode == 0) { last = k; break; }
            }
        if (cancelled == 0 || answered == 0) ray_heap_test_scribble(false);
        TEST_ASSERT_FMT(cancelled > 0 && answered > 0, "case %zu: %d cancelled, %d answered", ci, cancelled, answered);
    }
    ray_heap_test_scribble(false);
    PASS();
}

/* Cancellation under the per-symbol grouping passes.  The pool skips every
 * ticket of a cancelled query, so a dispatch the cancel lands before writes
 * none of its per-task output: the run detectors' lengths and the presence
 * bits of the vocabulary-order pass, the hash counts, the scattered items,
 * the spread keys.  Each query runs once per dispatch it makes with the
 * cancel landing right before that dispatch (ray_pool_test_cancel_at), over
 * blocks filled with garbage (ray_heap_test_scribble): each run is `cancel`
 * or the answer, never one built from unwritten buffers (a prefix over
 * garbage lengths overflows under UBSan).  The plain retry answers. */
/* A key over one STR column of few distinct strings is evaluated once per
 * distinct string (agg_route_stats().key_domain_evals, the counter the
 * per-symbol route shares), whether it is the by: itself or a by-dict
 * value beside a second computed key; a two-column expression, a table
 * below the row gate, a near-unique column and a shadowed builtin take the
 * row-wise key.  A derived STR key beside an I64 one with a count(distinct)
 * output stays on the DAG grouping (the indexed route, its row map probed
 * through the composite key) instead of the eval-level grouping over boxed
 * LIST cells, which records no route. */
static test_result_t test_derived_key_per_str_value_route(void) {
    static const char* const setup =
        "(set i (til 100000)) "
        "(set s (at [\"utf-8\" \"UTF-8\" \" koi8-r\" \"\" \"windows-1252 \" \"x-mac-cyrillic\"] (% (* i 5) 6))) "
        "(set v (% (* i 31) 977)) "
        "(set T (table [s v] (list s v))) "
        "(set T3 (take T 3000)) "
        "(set TU (table [s v] (list (concat \"u\" (as 'STR i)) v))) "
        /* a near-unique column of 400000 rows: a where: keeping a fifth of
         * them selects 80000 unique values, more than the probe reads */
        "(set j (til 400000)) "
        "(set TU2 (table [s v] (list (concat \"u\" (as 'STR j)) (% j 5))))";
    ray_t* r = ray_eval_str(setup);
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* `text`: a by-dict's STR key over the distinct values is kept as
     * positions of a text domain while the query groups (key_text_syms) and
     * takes the dense route; a lone by: expression, a key with "" among its
     * values (T's where: drops those rows) and a row-wise key stay STR on
     * the indexed route. */
    const struct { const char* q; uint64_t evals; uint64_t indexed; uint64_t text; } cases[] = {
        { "(select {from: T by: (upper (trim s)) c: (count v)})", 1, 1, 0 },
        { "(select {from: T by: {k: (upper (trim s))} c: (count v) where: (!= s \"\")})", 1, 0, 1 },
        { "(select {from: T by: {k: (upper (trim s)) m: (% v 2)} c: (count v)})", 1, 1, 0 },
        { "(select {from: T by: {k: (upper (trim s)) m: (% v 2)} c: (count v) u: (count (distinct v)) where: (!= s \"\")})", 1, 0, 1 },
        /* a selection within the probe's 65536 rows: per value whatever the
         * distinct share (TU: ~4000 unique values); a sparse but large
         * near-unique selection (TU2: 80000 unique values) keeps the row key */
        { "(select {from: T by: (upper (trim s)) c: (count v) where: (< v 40)})", 1, 1, 0 },
        { "(select {from: TU by: (upper (trim s)) c: (count v) where: (< v 40)})", 1, 1, 0 },
        { "(select {from: TU2 by: (upper (trim s)) c: (count v) where: (== v 0)})", 0, 1, 0 },
        { "(select {from: T by: (if (> v 3) (upper s) s) c: (count v)})", 0, 1, 0 },
        { "(select {from: T3 by: (upper (trim s)) c: (count v)})", 0, 1, 0 },
        { "(select {from: TU by: (upper (trim s)) c: (count v)})", 0, 1, 0 },
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        agg_route_reset();
        ray_t* out = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        ray_release(out);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_FMT(st.key_domain_evals == cases[c].evals, "%s: %llu per-value evaluations",
                        cases[c].q, (unsigned long long)st.key_domain_evals);
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_INDEXED] == cases[c].indexed, "%s: indexed route %llu",
                        cases[c].q, (unsigned long long)st.routes[AGG_ROUTE_V2_INDEXED]);
        TEST_ASSERT_FMT(st.key_text_syms == cases[c].text, "%s: %llu text keys",
                        cases[c].q, (unsigned long long)st.key_text_syms);
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_DENSE] == cases[c].text, "%s: dense route %llu",
                        cases[c].q, (unsigned long long)st.routes[AGG_ROUTE_V2_DENSE]);
    }
    /* A user lambda shadowing `trim` is what the compiled key would call. */
    r = ray_eval_str("(set trim (fn [x] x))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    agg_route_reset();
    r = ray_eval_str("(select {from: T by: (upper (trim s)) c: (count v)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    TEST_ASSERT_EQ_I(agg_route_stats().key_domain_evals, 0);
    PASS();
}

static test_result_t test_derived_key_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    /* 150k rows, 75k distinct symbols in runs of 2: the first 65536 rows
     * repeat enough for the per-symbol route, and the distinct values are
     * above the parallel floor of the order pass */
    ray_t* r = ray_eval_str("(set j (til 150000)) "
        "(set T (table [s v] (list (as 'SYMBOL (map (fn [x] (format \"a%\" (div x 2))) j)) (as 'F64 (% j 7)))))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* a count of the key column groups over the distinct values, with the
     * vocabulary-order pass (derived_key_vocab_aggs); a count of another
     * column evaluates the key per distinct symbol and spreads it over the
     * rows (derived_key_over_sym_domain) */
    static const struct { const char* inner; uint64_t vocab; } cases[] = {
        { "(select {from: T by: (substr s 0 2) c: (count s)})", 1 },
        { "(select {from: T by: (substr s 0 2) c: (count v)})", 0 },
    };
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        agg_route_reset();
        r = ray_eval_str(cases[ci].inner);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_EQ_I(st.key_domain_evals, 1);
        TEST_ASSERT_EQ_I(st.key_vocab_order, cases[ci].vocab);
        char q[512];
        snprintf(q, sizeof q, "(select {from: %s asc: s})", cases[ci].inner);
        ray_t* want = ray_eval_str(q);
        if (want && RAY_IS_ERR(want)) { ray_error_free(want); want = NULL; }
        TEST_ASSERT_FMT(want != NULL, "%s: the plain query fails", q);
        ray_t* ws = ray_fmt(want, 0);
        ray_release(want);
        ray_heap_test_scribble(true);
        int cancelled = 0, last = 0;
        /* mode 0: a cancel request (both flags), until the run that
         * answers, which is the one armed past the query's last dispatch;
         * mode 1: the pool's flag alone (the engine's own checks, not the
         * evaluator's), over those dispatches, every one of which answers
         * `cancel` */
        for (int mode = 0; mode < 2; mode++) {
            for (int k = 1; k <= 128 && (mode == 0 || k <= last); k++) {
                ray_pool_test_cancel_at((uint32_t)k, mode == 1);
                ray_t* got = ray_eval_str(q);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                if (!got) { ray_heap_test_scribble(false); ray_release(ws); }
                TEST_ASSERT_NOT_NULL(got);
                if (RAY_IS_ERR(got)) {
                    bool is_cancel = strcmp(ray_err_code(got), "cancel") == 0;
                    ray_error_free(got);
                    if (!is_cancel) { ray_heap_test_scribble(false); ray_release(ws); }
                    TEST_ASSERT_FMT(is_cancel, "%s mode %d, cancel before dispatch %d: an error other than cancel",
                                    cases[ci].inner, mode, k);
                    cancelled++;
                    continue;
                }
                /* under the pool's flag alone nothing clears the cancel:
                 * an answer means the key was recomputed, or a later
                 * outermost execute reset the flag (a lost cancel) */
                if (mode == 1) { ray_release(got); ray_heap_test_scribble(false); ray_release(ws); }
                TEST_ASSERT_FMT(mode == 0, "%s: cancel before dispatch %d: answered under the pool's cancel", cases[ci].inner, k);
                ray_t* gs = ray_fmt(got, 0);
                bool same = strcmp(ray_str_ptr(gs), ray_str_ptr(ws)) == 0;
                ray_release(gs); ray_release(got);
                if (!same) { ray_heap_test_scribble(false); ray_release(ws); }
                TEST_ASSERT_FMT(same, "%s: cancel before dispatch %d: a wrong answer", cases[ci].inner, k);
                last = k - 1; break;
            }
        }
        ray_heap_test_scribble(false);
        bool counts = cancelled >= 1 && last >= 1;
        if (!counts) ray_release(ws);
        TEST_ASSERT_FMT(counts, "%s: %d runs cancelled over %d dispatches", cases[ci].inner, cancelled, last);
        /* the plain retry */
        ray_t* again = ray_eval_str(q);
        ray_t* as = again && !RAY_IS_ERR(again) ? ray_fmt(again, 0) : NULL;
        bool same = as && strcmp(ray_str_ptr(as), ray_str_ptr(ws)) == 0;
        if (as) ray_release(as);
        if (again) { if (RAY_IS_ERR(again)) ray_error_free(again); else ray_release(again); }
        ray_release(ws);
        TEST_ASSERT_TRUE(same);
    }
    PASS();
}

static test_result_t test_group_routes_and_bool_outputs(void) {
    /* Route expectations below use two cores regardless of harness settings. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    /* 65536 rows exercises parallel finalization with one output per group.
     * all/any BOOL outputs previously wrote at 8-byte strides into byte vectors. */
    const struct { int64_t n; int mode; agg_route_t route; } cases[] = {
        { 32, 0, AGG_ROUTE_V2_SERIAL_DENSE },
        { 32, 1, AGG_ROUTE_V2_SERIAL_HASH },
        { RAY_PARALLEL_THRESHOLD, 0, AGG_ROUTE_V2_DENSE },
        { RAY_PARALLEL_THRESHOLD, 1, AGG_ROUTE_V2_TABLESTACK },   /* 4 sparse keys */
        { RAY_PARALLEL_THRESHOLD, 2, AGG_ROUTE_V2_DENSE },
        { RAY_PARALLEL_THRESHOLD, 3, AGG_ROUTE_V2_DENSE },
        { RAY_PARALLEL_THRESHOLD, 4, AGG_ROUTE_V2_RADIX },        /* all-distinct sparse keys */
    };
    for (size_t c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        int64_t n = cases[c].n;
        ray_t* k = ray_vec_new(RAY_I64, n); k->len = n;
        ray_t* v = ray_vec_new(RAY_BOOL, n); v->len = n;
        for (int64_t i = 0; i < n; i++) {
            int64_t key = cases[c].mode >= 3 ? i : i % 4;
            ((int64_t*)ray_data(k))[i] = (cases[c].mode == 1 || cases[c].mode == 4) ? key * 1000000 : key;
            ((uint8_t*)ray_data(v))[i] = key % 2;
        }
        if (cases[c].mode == 2) ray_vec_set_null(k, 0, true);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), k);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), v);
        ray_release(k); ray_release(v);
        ray_graph_t* graph = ray_graph_new(tbl);
        ray_op_t* keys[] = { ray_scan(graph, "k") };
        ray_op_t* val = ray_scan(graph, "v");
        ray_op_t* inputs[] = { val, val };
        uint16_t ops[] = { OP_ALL, OP_ANY };
        ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, 2);
        agg_route_reset();
        ray_t* out = ray_execute(graph, group);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        agg_route_stats_t stats = agg_route_stats();
        TEST_ASSERT_EQ_I(stats.routes[cases[c].route], 1);
        TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_LEGACY], 0);
        TEST_ASSERT_EQ_I(stats.nullable_key, cases[c].mode == 2);
        TEST_ASSERT_FALSE(stats.dense_worker_budget);
        ray_t* out_keys = ray_table_get_col_idx(out, 0);
        for (int a = 1; a <= 2; a++) {
            ray_t* col = ray_table_get_col_idx(out, a);
            TEST_ASSERT_EQ_I(col->type, RAY_BOOL);
            for (int64_t i = 0; i < col->len; i++) {
                int64_t key = ((int64_t*)ray_data(out_keys))[i];
                if (key == NULL_I64) key = 0;
                if (cases[c].mode == 1 || cases[c].mode == 4) key /= 1000000;
                TEST_ASSERT_EQ_I(((uint8_t*)ray_data(col))[i], key % 2);
            }
        }
        ray_release(out); ray_graph_free(graph); ray_release(tbl);
    }
    agg_route_reset();
    ray_t* r = ray_eval_str("(select {from:(table [k v] (list [0 0 1 1] (as 'TIME [1 2 3 4]))) by:k s:(min v)})");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    agg_route_stats_t stats = agg_route_stats();
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_SERIAL_DENSE], 1);
    TEST_ASSERT_EQ_I(stats.last_v2_reason, AGG_V2_ADMITTED);
    /* Shared extrema keep one state per group even when every input range
     * visits the whole key domain. Pool size no longer multiplies state. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str("(set traffic_i (til 1000000)) (set traffic_g (% (* traffic_i 17) 80000)) (set traffic_t (table [k v] (list (as 'I32 (+ (* traffic_g 2) (div traffic_g 4))) (as 'TIME traffic_g))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    agg_route_reset();
    r = ray_eval_str("(select {from:traffic_t by:k s:(min v)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    stats = agg_route_stats();
    TEST_ASSERT_TRUE(stats.dense_plan_available);
    TEST_ASSERT_FALSE(stats.dense_worker_budget);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
    TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_PARTITIONED);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 80000);
    ray_release(r);
    /* A larger machine must not lose dense execution solely because a slab
     * for every physical worker would exceed the budget. Logical task IDs
     * own the slabs, including selected-row tasks run by a larger pool. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(20), RAY_OK);
    setup = ray_eval_str("(set traffic_g (div traffic_i 13)) (set traffic_t (table [k v] (list (as 'I32 (+ (* traffic_g 2) (div traffic_g 4))) (as 'TIME traffic_g))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    const char* queries[] = {
        "(select {from:traffic_t by:k s:(min v)})",
        "(select {from:traffic_t by:k s:(min v) where:(> v 00:00:00.100)})"
    };
    for (int selected = 0; selected < 2; selected++) {
        agg_route_reset(); r = ray_eval_str(queries[selected]);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        stats = agg_route_stats();
        TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
        TEST_ASSERT_TRUE(stats.dense_tasks > 0);
        TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_PARTITIONED);
        TEST_ASSERT_TRUE(stats.dense_tasks <= RAY_POOL_INIT_TASKS);
        TEST_ASSERT_TRUE(stats.dense_local_slots < 400000);
        TEST_ASSERT_EQ_I(ray_pool_total_workers(ray_pool_get()), 20);
        TEST_ASSERT_EQ_I(ray_table_nrows(r), 76924 - selected * 101);
        ray_t* keys = ray_table_get_col_idx(r, 0);
        ray_t* values = ray_table_get_col_idx(r, 1);
        TEST_ASSERT_EQ_I(values->type, RAY_TIME);
        for (int64_t row = 0; row < values->len; row++) {
            int32_t value = ((int32_t*)ray_data(values))[row];
            TEST_ASSERT_EQ_I(((int32_t*)ray_data(keys))[row], value * 2 + value / 4);
            TEST_ASSERT_TRUE(!selected || value > 100);
        }
        ray_release(r);
    }
    PASS();
}

static test_result_t test_narrow_extrema_limits(void) {
    const int8_t types[] = {RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_DATE, RAY_TIME};
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        for (int maximum = 0; maximum < 2; maximum++) {
            int8_t type = types[t];
            int width = type == RAY_BOOL || type == RAY_U8 ? 1 : type == RAY_I16 ? 2 : 4;
            int32_t expected = width == 1 ? (type == RAY_BOOL ? 1 : 255)
                : maximum ? (width == 2 ? INT16_MIN + 1 : INT32_MIN + 1)
                : (width == 2 ? INT16_MAX : INT32_MAX);
            ray_t* val = ray_vec_new(type, 2);
            val->len = 2;
            if (width == 1) { ((uint8_t*)ray_data(val))[0] = expected; ((uint8_t*)ray_data(val))[1] = expected; }
            else if (width == 2) { ((int16_t*)ray_data(val))[0] = expected; ((int16_t*)ray_data(val))[1] = NULL_I16; }
            else { ((int32_t*)ray_data(val))[0] = expected; ((int32_t*)ray_data(val))[1] = NULL_I32; }
            const agg_vtable_t* vt = agg_resolve(maximum ? OP_MAX : OP_MIN, type);
            TEST_ASSERT_EQ_I(vt->state_size, 8);
            uint64_t states[2];
            vt->init(&states[0]); vt->init(&states[1]);
            uint32_t gids[] = {0, 0};
            ray_valid_t valid = {ray_data(val), type, width != 1};
            vt->update_batch(states, vt->state_size, gids, ray_data(val), &valid, 2, NULL);
            vt->merge(&states[1], &states[0], NULL);
            union { uint64_t align[2]; uint8_t bytes[16]; } output;
            memset(output.bytes, 0xa5, sizeof(output.bytes));
            TEST_ASSERT_FALSE(vt->finalize_value(&states[1], output.bytes));
            int64_t got = width == 1 ? output.bytes[0] : width == 2
                ? *(int16_t*)output.bytes : *(int32_t*)output.bytes;
            TEST_ASSERT_EQ_I(got, expected);
            for (int i = width; i < 16; i++) TEST_ASSERT_EQ_I(output.bytes[i], 0xa5);
            vt->init(&states[0]);
            TEST_ASSERT_TRUE(vt->finalize_value(&states[0], output.bytes));
            ray_release(val);
        }
    }
    PASS();
}

/* Compare shared and partitioned execution with an independent row oracle.
 * A frequent null key stresses contention/skew; one live key has no valid
 * aggregate values. Native widths, mixed COUNT, binary inputs, and repeated
 * scratch reuse all pass through the common output stage. */
/* The group order of a dense grouping does not depend on the core count
 * (#1154): partitioned across workers, it is the order one slab gives. */
static test_result_t test_dense_partition_order(void) {
    ray_t* setup = ray_eval_str("(set order_i (til 1000000)) (set order_g (% (* order_i 17) 80000)) "
        "(set order_t (table [k b v] (list (as 'I32 (+ (* order_g 2) (div order_g 4))) (< order_g 3) (as 'TIME order_g))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    const char* queries[] = {
        "(select {from:order_t by:k s:(min v)})",
        "(select {from:order_t by:{b:b k:k} s:(min v)})",
        "(select {from:order_t by:{b:b k:k} s:(min v) where:(> v 00:00:00.100)})",
    };
    for (size_t q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
        ray_t* first = NULL;
        /* 8 workers split into 32 partitions, 20 into 128 */
        const uint32_t pools[] = {1, 8, 20};
        for (size_t p = 0; p < 3; p++) {
            ray_pool_destroy();
            TEST_ASSERT_EQ_I(ray_pool_init_total(pools[p]), RAY_OK);
            agg_route_reset();
            ray_t* r = ray_eval_str(queries[q]);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            if (pools[p] > 1)
                TEST_ASSERT_EQ_I(agg_route_stats().dense_strategy, AGG_DENSE_PARTITIONED);
            if (!first) { first = r; continue; }
            TEST_ASSERT_EQ_I(ray_table_nrows(r), ray_table_nrows(first));
            for (int64_t c = 0; c < ray_table_ncols(r); c++) {
                ray_t* a = ray_table_get_col_idx(first, c);
                ray_t* b = ray_table_get_col_idx(r, c);
                TEST_ASSERT_EQ_I(a->type, b->type);
                TEST_ASSERT_FMT(memcmp(ray_data(a), ray_data(b), (size_t)a->len * col_esz(a)) == 0,
                                "%s: column %lld differs between 1 and %u workers", queries[q], (long long)c, pools[p]);
            }
            ray_release(r);
        }
        ray_release(first);
    }
    PASS();
}

static test_result_t test_dense_strategies(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int8_t types[] = {RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_DATE, RAY_TIME, RAY_F32, RAY_F64, RAY_I64, RAY_TIMESTAMP};
    const int64_t n = 262144;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        int8_t type = types[t];
        bool floating = type == RAY_F32 || type == RAY_F64;
        bool wide_int = type == RAY_I64 || type == RAY_TIMESTAMP;
        int width = type == RAY_BOOL || type == RAY_U8 ? 1 : type == RAY_I16 ? 2 : type == RAY_F64 || wide_int ? 8 : 4;
        ray_t* key = ray_vec_new(RAY_I32, n);
        ray_t* val = ray_vec_new(type, n);
        key->len = val->len = n;
        if (type == RAY_LIST) memset(ray_data(key), 0, (size_t)n * sizeof(ray_t*));
        key->attrs |= RAY_ATTR_HAS_NULLS;
        if (width != 1) val->attrs |= RAY_ATTR_HAS_NULLS;
        int64_t mn[8193], mx[8193], counts[8193] = {0}, sums[8193] = {0};
        for (int k = 0; k <= 8192; k++) { mn[k] = INT64_MAX; mx[k] = INT64_MIN; }
        for (int64_t i = 0; i < n; i++) {
            int32_t k = i / 2 % 8192 - 4096;
            bool null_key = i % 3 == 0;
            int group = null_key ? 8192 : k + 4096;
            bool null_value = width != 1 && (i % 97 == 0 || k == -1000);
            int32_t value = width == 1 ? i % (type == RAY_BOOL ? 2 : 251) : i % 10007 - 5000;
            ((int32_t*)ray_data(key))[i] = null_key ? NULL_I32 : k * 8;
            if (type == RAY_F32) ((float*)ray_data(val))[i] = null_value ? NAN : value;
            else if (type == RAY_F64) ((double*)ray_data(val))[i] = null_value ? NAN : value;
            else if (width == 1) ((uint8_t*)ray_data(val))[i] = value;
            else if (width == 2) ((int16_t*)ray_data(val))[i] = null_value ? NULL_I16 : value;
            else if (wide_int) ((int64_t*)ray_data(val))[i] = null_value ? NULL_I64 : value;
            else ((int32_t*)ray_data(val))[i] = null_value ? NULL_I32 : value;
            counts[group]++;
            if (!null_value) {
                sums[group] += value;
                if (value < mn[group]) mn[group] = value;
                if (value > mx[group]) mx[group] = value;
            }
        }
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
        ray_release(key); ray_release(val);
        for (int mode = 0; mode < 4; mode++) {
            if (mode == 2 && type != RAY_I32) continue;
            if (mode == 3 && (type == RAY_DATE || type == RAY_TIMESTAMP)) continue;
            for (int repeat = 0; repeat < 2; repeat++) {
                ray_graph_t* graph = ray_graph_new(tbl);
                ray_op_t* keys[] = {ray_scan(graph, "k")};
                ray_op_t* v = ray_scan(graph, "v");
                ray_op_t* inputs[] = {v, v, v};
                uint16_t ops[] = {OP_MIN, OP_MAX, OP_COUNT};
                ray_op_t* group;
                if (mode == 2) {
                    uint16_t binary = OP_PEARSON_CORR;
                    group = ray_group_build(graph, keys, 1, &binary, inputs, inputs, NULL, 1);
                } else if (mode == 3) {
                    uint16_t sum = OP_SUM;
                    group = ray_group(graph, keys, 1, &sum, inputs, 1);
                } else group = ray_group(graph, keys, 1, ops, inputs, mode ? 3 : 2);
                agg_route_reset();
                ray_t* out = ray_execute(graph, group);
                TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
                agg_route_stats_t stats = agg_route_stats();
                TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
#if ATOMIC_LLONG_LOCK_FREE == 2
                TEST_ASSERT_EQ_I(stats.dense_strategy, mode || floating || wide_int ? AGG_DENSE_PARTITIONED : AGG_DENSE_SHARED);
#endif
                TEST_ASSERT_TRUE(stats.dense_local_slots <= 2 * 65792);
                TEST_ASSERT_EQ_I(ray_table_nrows(out), 8193);
                ray_t* ko = ray_table_get_col_idx(out, 0);
                for (int64_t row = 0; row < ko->len; row++) {
                    int32_t k = ((int32_t*)ray_data(ko))[row];
                    int index = k == NULL_I32 ? 8192 : k / 8 + 4096;
                    TEST_ASSERT_TRUE(index >= 0 && index <= 8192);
                    if (mode == 3) {
                        ray_t* col = ray_table_get_col_idx(out, 1);
                        TEST_ASSERT_EQ_I(col->type, floating ? RAY_F64 : type == RAY_TIME ? RAY_TIME : RAY_I64);
                        if (floating) TEST_ASSERT_TRUE(((double*)ray_data(col))[row] == sums[index]);
                        else if (type == RAY_TIME) TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[row], sums[index]);
                        else TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[row], sums[index]);
                    } else if (mode == 2) {
                        double got = ((double*)ray_data(ray_table_get_col_idx(out, 1)))[row];
                        TEST_ASSERT_TRUE(mn[index] == INT64_MAX ? isnan(got) : fabs(got - 1.0) < 1e-12);
                    } else {
                        for (int a = 0; a < 2; a++) {
                            ray_t* col = ray_table_get_col_idx(out, a + 1);
                            TEST_ASSERT_EQ_I(col->type, type);
                            if (floating) {
                                double got = type == RAY_F32
                                    ? ((float*)ray_data(col))[row]
                                    : ((double*)ray_data(col))[row];
                                TEST_ASSERT_TRUE(mn[index] == INT64_MAX ? isnan(got) : got == (a ? mx[index] : mn[index]));
                                continue;
                            }
                            int64_t got = width == 1 ? ((uint8_t*)ray_data(col))[row]
                                : width == 2 ? ((int16_t*)ray_data(col))[row]
                                : wide_int ? ((int64_t*)ray_data(col))[row] : ((int32_t*)ray_data(col))[row];
                            int64_t want = mn[index] == INT64_MAX ? (width == 2 ? NULL_I16 : wide_int ? NULL_I64 : NULL_I32)
                                : a ? mx[index] : mn[index];
                            TEST_ASSERT_EQ_I(got, want);
                        }
                        if (mode) TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 3)))[row], counts[index]);
                    }
                }
                ray_release(out); ray_graph_free(graph);
            }
        }
        ray_release(tbl);
    }
    PASS();
}

static test_result_t test_dense_symbol_output(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    const int64_t n = 65536;
    int64_t ids[8192];
    for (int k = 0; k < 8192; k++) {
        char name[40];
        int len = snprintf(name, sizeof(name), "dense_key_%d", k);
        ids[k] = ray_sym_intern(name, len);
    }
    const uint8_t widths[] = {RAY_SYM_W32, RAY_SYM_W64};
    for (size_t w = 0; w < sizeof(widths); w++) {
        ray_t* key = ray_sym_vec_new(widths[w], n);
        ray_t* val = ray_vec_new(RAY_TIME, n);
        key->len = val->len = n;
        for (int64_t row = 0; row < n; row++) {
            ray_write_sym(ray_data(key), row, ids[row % 8192], RAY_SYM, key->attrs);
            ((int32_t*)ray_data(val))[row] = row % 8192;
        }
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
        ray_release(key); ray_release(val);
        for (int mixed = 0; mixed < 2; mixed++) {
            ray_graph_t* graph = ray_graph_new(tbl);
            ray_op_t* keys[] = {ray_scan(graph, "k")};
            ray_op_t* value = ray_scan(graph, "v");
            ray_op_t* inputs[] = {value, value};
            uint16_t ops[] = {OP_MIN, OP_COUNT};
            ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, mixed ? 2 : 1);
            agg_route_reset();
            ray_t* out = ray_execute(graph, group);
            TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_DENSE], 1);
#if ATOMIC_LLONG_LOCK_FREE == 2
            TEST_ASSERT_EQ_I(agg_route_stats().dense_strategy, AGG_DENSE_PARTITIONED);
#endif
            TEST_ASSERT_EQ_I(ray_table_nrows(out), 8192);
            ray_t* ko = ray_table_get_col_idx(out, 0);
            ray_t* vo = ray_table_get_col_idx(out, 1);
            TEST_ASSERT_EQ_I(ko->attrs & RAY_SYM_W_MASK, widths[w]);
            TEST_ASSERT_EQ_I(vo->type, RAY_TIME);
            for (int64_t row = 0; row < ko->len; row++) {
                int32_t index = ((int32_t*)ray_data(vo))[row];
                TEST_ASSERT_TRUE(index >= 0 && index < 8192);
                TEST_ASSERT_EQ_I(ray_read_sym(ray_data(ko), row, RAY_SYM, ko->attrs), ids[index]);
                if (mixed) TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 2)))[row], n / 8192);
            }
            ray_release(out); ray_graph_free(graph);
        }
        ray_release(tbl);
    }
    PASS();
}

/* The partitioned dense strategy over COUNT aggregates alone counts its
 * groups in place (agg_dense_partition_count_reduce: no first row a slot,
 * the occupancy bitmap written by the merge).  Every answer is the generic
 * reduce's (the hook off) byte for byte: one count and two, a key with
 * nulls, one key holding half the rows (its partition split over tasks and
 * merged), a SYM key, a where: selection, a top-N emit filter.  The route
 * is pinned by agg_route_stats and (.sys.mem)'s group-count-parts-runs. */
static bool cp_ser_eq(ray_t* a, ray_t* b) {
    ray_t* sa = ray_ser(a);
    ray_t* sb = ray_ser(b);
    bool eq = sa && sb && !RAY_IS_ERR(sa) && !RAY_IS_ERR(sb) && sa->len == sb->len &&
              memcmp(ray_data(sa), ray_data(sb), (size_t)sa->len) == 0;
    if (sa && !RAY_IS_ERR(sa)) ray_release(sa);
    if (sb && !RAY_IS_ERR(sb)) ray_release(sb);
    return eq;
}
static int64_t cp_runs(void) {
    ray_t* r = ray_eval_str("(at (.sys.mem) 'group-count-parts-runs)");
    int64_t n = r && !RAY_IS_ERR(r) ? r->i64 : -1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return n;
}
static test_result_t test_dense_partitioned_count_only(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(do (set cp_i (til 300000)) (set cp_g (% (* cp_i 17) 24000)) "
        "(set cp_k (as 'I32 (+ (* cp_g 2) (div cp_g 4)))) "
        "(set cp_n (as 'I32 (map (fn [x] (if (== 0 (% x 7)) 0N x)) cp_k))) "
        "(set cp_h (as 'I32 (+ (* (% cp_i 2) cp_g) (* (- 1 (% cp_i 2)) 5)))) "
        "(set cp_names (map (fn [j] (format \"cp_key_%\" j)) (til 40000))) "
        "(set cp_s (as 'SYMBOL (at cp_names (% (* cp_i 7) 40000)))) "
        "(set cp_t (table [k n h s v] (list cp_k cp_n cp_h cp_s (as 'F64 cp_g)))) 0)");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    static const char* const qs[] = {
        "(select {from:cp_t by:k c:(count v)})",
        "(select {from:cp_t by:k c:(count v) d:(count k)})",
        "(select {from:cp_t by:n c:(count v)})",
        "(select {from:cp_t by:h c:(count h)})",
        "(select {from:cp_t by:s c:(count s)})",
        "(select {from:cp_t by:k c:(count v) where:(> v 1000.0)})",
        "(select {from:cp_t by:k c:(count v) desc:c take:10})",
        "(select {from:cp_t by:h c:(count v) asc:c take:5})",
    };
    for (size_t q = 0; q < sizeof(qs) / sizeof(qs[0]); q++) {
        ray_t* out[2];
        bool parts[2];
        int64_t runs[2];
        for (int off = 0; off < 2; off++) {
            agg_test_no_count_parts(off == 1);
            int64_t r0 = cp_runs();
            agg_route_reset();
            out[off] = ray_eval_str(qs[q]);
            agg_route_stats_t st = agg_route_stats();
            runs[off] = cp_runs() - r0;
            parts[off] = st.routes[AGG_ROUTE_V2_DENSE] == 1 && st.dense_strategy == AGG_DENSE_PARTITIONED &&
                         st.dense_count_parts == (off == 0);
        }
        agg_test_no_count_parts(false);
        bool ok = out[0] && out[1] && !RAY_IS_ERR(out[0]) && !RAY_IS_ERR(out[1]) && cp_ser_eq(out[0], out[1]) &&
                  ray_table_nrows(out[0]) > 0;
        for (int off = 0; off < 2; off++)
            if (out[off]) { if (RAY_IS_ERR(out[off])) ray_error_free(out[off]); else ray_release(out[off]); }
        TEST_ASSERT_FMT(ok, "%s: the in-place count answers differently", qs[q]);
#if ATOMIC_LLONG_LOCK_FREE == 2
        TEST_ASSERT_FMT(parts[0] && parts[1], "%s: not the partitioned dense route", qs[q]);
        TEST_ASSERT_FMT(runs[0] == 1 && runs[1] == 0, "%s: group-count-parts-runs %lld / %lld",
                        qs[q], (long long)runs[0], (long long)runs[1]);
#endif
    }
    /* and the counts themselves: a key's rows all odd or all even (24000
     * is even), so 12 or 13 rows a key, the hot key the even half */
    ray_t* r = ray_eval_str("(select {from:cp_t by:h c:(count h)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_t* hk = ray_table_get_col_idx(r, 0);
    ray_t* hc = ray_table_get_col_idx(r, 1);
    int64_t total = 0;
    for (int64_t i = 0; i < hc->len; i++) {
        int64_t c = ((int64_t*)ray_data(hc))[i];
        total += c;
        if (((int32_t*)ray_data(hk))[i] == 5) TEST_ASSERT_TRUE(c >= 150000);
        else TEST_ASSERT_TRUE(c == 12 || c == 13);
    }
    TEST_ASSERT_EQ_I(total, 300000);
    ray_release(r);
    PASS();
}

/* One integer key whose range passes the row count (600k rows, a 1.2M-slot
 * range) runs as the shared slab when the slab fits the room under the memory
 * watermark, and takes the radix route it took before when the watermark
 * leaves no room.  Both answer alike: each group's count and sum equal the
 * oracle's; a count-only slab holds u32 counters and a count + sum slab the
 * 8-byte states; and under an armed `desc|asc: count take: 10` filter exactly
 * the oracle's ten groups come out (ties at the boundary cut by first row),
 * the dense emit allocating those ten and no entry per group. */
static test_result_t test_dense_wide_range(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t n = 600000, groups = 150000, step = 8;
    ray_t* key = ray_vec_new(RAY_I64, n);
    ray_t* val = ray_vec_new(RAY_I64, n);
    key->len = val->len = n;
    static int64_t counts[150000], sums[150000], firstrow[150000];
    static bool want[2][150000];
    memset(counts, 0, sizeof counts); memset(sums, 0, sizeof sums); memset(want, 0, sizeof want);
    for (int64_t g = 0; g < groups; g++) firstrow[g] = INT64_MAX;
    for (int64_t i = 0; i < n; i++) {
        int64_t g = i % 4 == 0 ? (i / 4) % 1000 : (i * 31) % groups;
        ((int64_t*)ray_data(key))[i] = g * step + 5;
        ((int64_t*)ray_data(val))[i] = i % 97;
        counts[g]++; sums[g] += i % 97;
        if (firstrow[g] == INT64_MAX) firstrow[g] = i;
    }
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
    tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
    ray_release(key); ray_release(val);
    int64_t present = 0;
    for (int64_t g = 0; g < groups; g++) present += counts[g] > 0;
    /* the ten groups a top-10 cut answers: by count, then by first row */
    for (int dir = 0; dir < 2; dir++)         /* 0: desc, 1: asc */
        for (int pick = 0; pick < 10; pick++) {
            int64_t best = -1;
            for (int64_t g = 0; g < groups; g++) {
                if (!counts[g] || want[dir][g]) continue;
                if (best < 0 || (dir ? counts[g] < counts[best] : counts[g] > counts[best]) ||
                    (counts[g] == counts[best] && firstrow[g] < firstrow[best])) best = g;
            }
            want[dir][best] = true;
        }
    /* the boundary of the desc cut is a tie of several groups */
    int64_t tied = 0, edge = 0;
    for (int64_t g = 0; g < groups; g++) if (want[0][g] && (!edge || counts[g] < edge)) edge = counts[g];
    for (int64_t g = 0; g < groups; g++) tied += counts[g] == edge;
    TEST_ASSERT_TRUE(tied > 1);
    const int64_t wm = ray_heap_anon_watermark();
    for (int room = 0; room < 4; room++) {
        /* 0 count, 1 count+sum, 2 count desc take 10, 3 count asc take 10,
         * 4 count+sum desc take 10 */
        for (int mode = 0; mode < 5; mode++) {
            ray_graph_t* graph = ray_graph_new(tbl);
            ray_op_t* keys[] = {ray_scan(graph, "k")};
            ray_op_t* v = ray_scan(graph, "v");
            ray_op_t* inputs[] = {v, v};
            uint16_t ops[] = {OP_COUNT, OP_SUM};
            ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, mode == 1 || mode == 4 ? 2 : 1);
            ray_group_emit_filter_t prev = ray_group_emit_filter_get();
            if (mode >= 2) {
                ray_group_emit_filter_t f = {0};
                f.enabled = 1; f.agg_index = 0; f.top_count_take = 10; f.desc = mode != 3;
                ray_group_emit_filter_set(f);
            }
            /* little room: the watermark sits a megabyte (room 1: under the range
             * cap), 6 MB (room 2: past the cap, short of the u32 slab and a third
             * more) or 8 MB (room 3: the u32 slab fits, the 8-byte states do not)
             * past what is committed and not reusable by this heap */
            if (room) {
                int64_t tight = ray_heap_anon_committed() - ray_heap_anon_reusable()
                    + (room == 1 ? INT64_C(1) << 20 : room == 2 ? INT64_C(6) << 20 : INT64_C(8) << 20);
                ray_heap_set_anon_watermark(tight > 0 ? tight : 1);
            }
            agg_route_reset();
            ray_t* out = ray_execute(graph, group);
            agg_route_stats_t st = agg_route_stats();
            ray_heap_set_anon_watermark(wm);
            ray_group_emit_filter_set(prev);
            TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            TEST_ASSERT_EQ_I(st.radix_spill_bytes, 0);
            bool dense = false;
            bool count_only = mode == 0 || mode == 2 || mode == 3;
#if ATOMIC_LLONG_LOCK_FREE == 2
            if ((!room || (room == 3 && count_only)) && wm > 0) {
                dense = true;
                TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 1);
                TEST_ASSERT_EQ_I(st.dense_strategy, AGG_DENSE_SHARED);
                TEST_ASSERT_EQ_I(st.dense_local_slots, (groups - 1) * step + 1);
                /* count alone: u32 counters; count + sum: the 8-byte states */
                TEST_ASSERT_EQ_I(st.dense_count32, count_only);
                /* under a top-N filter the emit allocates the ten groups only */
                TEST_ASSERT_EQ_I(st.dense_emit_slots, mode >= 2 ? 10 : present);
            }
            if (room && !dense) {
                TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 0);
                TEST_ASSERT_FALSE(st.dense_plan_available);
            }
#endif
            ray_t* ko = ray_table_get_col_idx(out, 0);
            ray_t* co = ray_table_get_col_idx(out, 1);
            ray_t* so = mode == 1 || mode == 4 ? ray_table_get_col_idx(out, 2) : NULL;
            TEST_ASSERT_EQ_I(ko->len, mode >= 2 ? 10 : present);
            int64_t prev_first = -1;
            for (int64_t r = 0; r < ko->len; r++) {
                int64_t k = ((int64_t*)ray_data(ko))[r];
                TEST_ASSERT_EQ_I((k - 5) % step, 0);
                int64_t g = (k - 5) / step;
                TEST_ASSERT_TRUE(g >= 0 && g < groups);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(co))[r], counts[g]);
                if (so) TEST_ASSERT_EQ_I(((int64_t*)ray_data(so))[r], sums[g]);
                if (mode >= 2) {
                    TEST_ASSERT_TRUE(want[mode == 3][g]);
                    /* equal counts keep first-row order, as the radix route emits them */
                    if (dense) { TEST_ASSERT_TRUE(firstrow[g] > prev_first); prev_first = firstrow[g]; }
                }
            }
            ray_release(out); ray_graph_free(graph);
        }
    }
    /* Four groups spread over the same wide range: the sample sees few
     * distinct keys, so the range is not worth a slab and the key keeps its
     * sparse-key route. */
    {
        ray_t* sk = ray_vec_new(RAY_I64, n);
        sk->len = n;
        for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(sk))[i] = (i % 4) * 1000000;
        ray_t* st = ray_table_new(1);
        st = ray_table_add_col(st, ray_sym_intern("k", 1), sk);
        ray_release(sk);
        ray_graph_t* graph = ray_graph_new(st);
        ray_op_t* keys[] = {ray_scan(graph, "k")};
        uint16_t ops[] = {OP_COUNT};
        ray_op_t* inputs[] = {ray_scan(graph, "k")};
        ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, 1);
        agg_route_reset();
        ray_t* out = ray_execute(graph, group);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_DENSE], 0);
        TEST_ASSERT_EQ_I(ray_table_nrows(out), 4);
        ray_release(out); ray_graph_free(graph); ray_release(st);
    }
    ray_release(tbl);
    PASS();
}

/* A key whose range is within the row count but whose per-worker slabs do not
 * fit the dense budget (a quarter of a low watermark) is a wide plan too: the
 * shared u32 slab is considered before the per-worker budget check turns the
 * grouping to the radix route.  With less room than that slab it still takes
 * the radix route; the answers are the same. */
static test_result_t test_dense_wide_budget(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t n = 600000, range = 590000;
    ray_t* key = ray_vec_new(RAY_I64, n);
    ray_t* val = ray_vec_new(RAY_I64, n);
    key->len = val->len = n;
    static int64_t counts[590000];
    memset(counts, 0, sizeof counts);
    for (int64_t i = 0; i < n; i++) {
        int64_t g = (i * 7919) % range;
        ((int64_t*)ray_data(key))[i] = g;
        ((int64_t*)ray_data(val))[i] = i;
        counts[g]++;
    }
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
    tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
    ray_release(key); ray_release(val);
    const int64_t wm = ray_heap_anon_watermark();
    for (int level = 0; level < 2; level++) {
        ray_graph_t* graph = ray_graph_new(tbl);
        ray_op_t* keys[] = {ray_scan(graph, "k")};
        ray_op_t* v = ray_scan(graph, "v");
        ray_op_t* inputs[32];
        uint16_t ops[32];
        for (int a = 0; a < 32; a++) { inputs[a] = v; ops[a] = OP_COUNT; }
        ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, 32);
        /* level 0: 20 MB of room, a quarter of the watermark under the 156 MB
         * the per-worker slabs need; level 1: 1 MB of room, under the slab */
        int64_t tight = ray_heap_anon_committed() - ray_heap_anon_reusable()
            + (level ? INT64_C(1) << 20 : INT64_C(20) << 20);
        TEST_ASSERT_TRUE(tight / 4 < range * (32 * 8 + 9));
        ray_heap_set_anon_watermark(tight > 0 ? tight : 1);
        agg_route_reset();
        ray_t* out = ray_execute(graph, group);
        agg_route_stats_t st = agg_route_stats();
        ray_heap_set_anon_watermark(wm);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
#if ATOMIC_LLONG_LOCK_FREE == 2
        if (!level) {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 1);
            TEST_ASSERT_EQ_I(st.dense_strategy, AGG_DENSE_SHARED);
            TEST_ASSERT_TRUE(st.dense_count32);
            TEST_ASSERT_FALSE(st.dense_worker_budget);
        } else {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 0);
        }
#endif
        ray_t* ko = ray_table_get_col_idx(out, 0);
        TEST_ASSERT_EQ_I(ko->len, range);
        for (int a = 1; a <= 32; a++) {
            ray_t* co = ray_table_get_col_idx(out, a);
            for (int64_t r = 0; r < ko->len; r += 97)
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(co))[r], counts[((int64_t*)ray_data(ko))[r]]);
        }
        ray_release(out); ray_graph_free(graph);
    }
    ray_release(tbl);
    PASS();
}

/* A key whose slab alone fits the dense budget (a quarter of a low watermark)
 * but whose per-worker slabs and partitioned plan do not: the planner keeps
 * it off the wide plan, and no per-worker dense plan fits, so the one shared
 * u32 slab runs it instead of the radix scatter.  The slab is sized from the
 * room this heap has: 0.9 of a quarter of the watermark, over twice as many
 * rows, every group counted twice. */
static test_result_t test_dense_wide_after_worker_budget(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t wm = ray_heap_anon_watermark();
    int64_t base = ray_heap_anon_committed() - ray_heap_anon_reusable();
    if (base < 0) base = 0;
    const int64_t room = INT64_C(64) << 20;
    int64_t range = (int64_t)(0.9 * (double)((base + room) / 4) / (8 + 8 + 1)) | 1;
    while (range % 7919 == 0) range += 2;
    const int64_t n = 2 * range;
    ray_t* key = ray_vec_new(RAY_I64, n);
    key->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(key))[i] = (i * 7919) % range;
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
    ray_release(key);
    for (int level = 0; level < 2; level++) {
        ray_graph_t* graph = ray_graph_new(tbl);
        ray_op_t* keys[] = {ray_scan(graph, "k")};
        uint16_t ops[] = {OP_COUNT};
        ray_op_t* inputs[] = {ray_scan(graph, "k")};
        ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, 1);
        /* level 0: the watermark 64 MB past what this heap holds (the table
         * included); level 1: 1 MB past it, under the u32 slab */
        int64_t held = ray_heap_anon_committed() - ray_heap_anon_reusable();
        int64_t tight = (held > 0 ? held : 0) + (level ? INT64_C(1) << 20 : room);
        if (!level) TEST_ASSERT_TRUE(range * (8 + 8 + 1) <= tight / 4);   /* the slab alone fits */
        ray_heap_set_anon_watermark(tight);
        agg_route_reset();
        ray_t* out = ray_execute(graph, group);
        agg_route_stats_t st = agg_route_stats();
        ray_heap_set_anon_watermark(wm);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
#if ATOMIC_LLONG_LOCK_FREE == 2
        if (!level) {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 1);
            TEST_ASSERT_EQ_I(st.dense_strategy, AGG_DENSE_SHARED);
            TEST_ASSERT_TRUE(st.dense_count32);
            TEST_ASSERT_FALSE(st.dense_worker_budget);
            TEST_ASSERT_EQ_I(st.radix_spill_bytes, 0);
        } else {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 0);
        }
#endif
        TEST_ASSERT_EQ_I(ray_table_nrows(out), range);
        ray_t* ko = ray_table_get_col_idx(out, 0);
        ray_t* co = ray_table_get_col_idx(out, 1);
        bool* seen = ray_calloc_raw((size_t)range);
        TEST_ASSERT_NOT_NULL(seen);
        for (int64_t r = 0; r < ko->len; r++) {
            int64_t k = ((int64_t*)ray_data(ko))[r];
            TEST_ASSERT_TRUE(k >= 0 && k < range && !seen[k]);
            seen[k] = true;
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(co))[r], 2);
        }
        ray_free_raw(seen);
        ray_release(out); ray_graph_free(graph);
    }
    ray_release(tbl);
    PASS();
}

/* #1461: the same, after a wider pool whose workers each mapped pools of
 * their own.  Those workers' heaps go idle when the pool is rebuilt, and
 * their empty pools must leave the anonymous watermark's count with them, or
 * the room this test measures from would carry what ran before it. */
static test_result_t test_dense_wide_after_wide_pool(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(28), RAY_OK);
    ray_t* r = ray_eval_str("(set wwp_t (table [k v] (list (% (* (til 16000000) 7919) 12000017) (til 16000000))))"
                            "(count (select {c: (count v) s: (sum v) from: wwp_t by: k}))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    r = ray_eval_str("(set wwp_t 0)");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    return test_dense_wide_after_worker_budget();
}

/* The same ordering under a where filter: the plan within the row count whose
 * per-worker slabs do not fit is promoted to the one shared slab, which
 * counts the selected rows only. */
static test_result_t test_dense_wide_budget_sel(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t n = 600000, range = 590000, cut = 1000;
    static int64_t counts[590000];
    memset(counts, 0, sizeof counts);
    int64_t kept = 0;
    for (int64_t i = cut + 1; i < n; i++) { counts[(i * 7919) % range]++; kept++; }
    ray_t* r = ray_eval_str("(set wbs_i (til 600000))"
                            "(set wbs_t (table [k v] (list (% (* wbs_i 7919) 590000) wbs_i)))");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    char q[2048];
    int len = snprintf(q, sizeof q, "(select {from: wbs_t by: k");
    for (int a = 0; a < 32; a++) len += snprintf(q + len, sizeof q - len, " c%d: (count v)", a);
    snprintf(q + len, sizeof q - len, " where: (> v %lld)})", (long long)cut);
    const int64_t wm = ray_heap_anon_watermark();
    for (int level = 0; level < 2; level++) {
        int64_t tight = ray_heap_anon_committed() - ray_heap_anon_reusable()
            + (level ? INT64_C(1) << 20 : INT64_C(20) << 20);
        TEST_ASSERT_TRUE(tight / 4 < range * (32 * 8 + 9));
        ray_heap_set_anon_watermark(tight > 0 ? tight : 1);
        agg_route_reset();
        ray_t* out = ray_eval_str(q);
        agg_route_stats_t st = agg_route_stats();
        ray_heap_set_anon_watermark(wm);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
#if ATOMIC_LLONG_LOCK_FREE == 2
        if (!level) {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 1);
            TEST_ASSERT_EQ_I(st.dense_strategy, AGG_DENSE_SHARED);
            TEST_ASSERT_TRUE(st.dense_count32);
            TEST_ASSERT_FALSE(st.dense_worker_budget);
        } else {
            TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_DENSE], 0);
        }
#endif
        ray_t* ko = ray_table_get_col_idx(out, 0);
        int64_t present = 0, total = 0;
        for (int64_t g = 0; g < range; g++) present += counts[g] > 0;
        TEST_ASSERT_EQ_I(ko->len, present);
        for (int a = 1; a <= 32; a += 31) {
            ray_t* co = ray_table_get_col_idx(out, a);
            for (int64_t i = 0; i < ko->len; i++) {
                int64_t k = ((int64_t*)ray_data(ko))[i];
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(co))[i], counts[k]);
                if (a == 1) total += counts[k];
            }
        }
        TEST_ASSERT_EQ_I(total, kept);
        ray_release(out);
    }
    r = ray_eval_str("(set wbs_i 0) (set wbs_t 0)");
    if (r) ray_release(r);
    PASS();
}

/* Task input ranges can be disjoint, cross bitmap words, and contain only nulls.
 * Repeating the query also verifies that reused occupancy bits are cleared. */
static test_result_t test_dense_task_local(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int8_t types[] = { RAY_I16, RAY_I32, RAY_I64, RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
    const int64_t n = 400000;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        ray_t* key = ray_vec_new(types[t], n);
        ray_t* val = ray_vec_new(RAY_TIME, n);
        key->len = val->len = n;
        key->attrs |= RAY_ATTR_HAS_NULLS;
        val->attrs |= RAY_ATTR_HAS_NULLS;
        int64_t counts[513] = {0};
        for (int64_t i = 0; i < n; i++) {
            int64_t k = i / 100000 * 128 + i % 64 - 257;
            bool null = i < 100000 || i % 10007 == 0;
            counts[null ? 512 : k + 257]++;
            if (types[t] == RAY_I16) ((int16_t*)ray_data(key))[i] = null ? NULL_I16 : k;
            else if (types[t] == RAY_I64 || types[t] == RAY_TIMESTAMP)
                ((int64_t*)ray_data(key))[i] = null ? NULL_I64 : k;
            else ((int32_t*)ray_data(key))[i] = null ? NULL_I32 : k;
            ((int32_t*)ray_data(val))[i] = null ? -123 : k == -100 ? NULL_I32 : k * 3;
        }
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
        ray_release(key); ray_release(val);
        for (int repeat = 0; repeat < 3; repeat++) {
            ray_graph_t* graph = ray_graph_new(tbl);
            ray_op_t* keys[] = {ray_scan(graph, "k")};
            ray_op_t* values[] = {ray_scan(graph, "v"), ray_scan(graph, "v"), ray_scan(graph, "v")};
            uint16_t ops[] = {OP_MIN, OP_MAX, OP_COUNT};
            ray_op_t* group = ray_group(graph, keys, 1, ops, values, 3);
            agg_route_reset();
            int64_t watermark = ray_heap_anon_watermark();
            if (repeat == 2) {
                /* Allow four task slabs and the final state, but not sixteen.
                 * A small spill budget must constrain extra scheduling tasks. */
                size_t block = 2 * agg_resolve(OP_MIN, RAY_TIME)->state_size
                    + agg_resolve(OP_COUNT, RAY_TIME)->state_size;
                int64_t slab = 321 * (block + sizeof(int64_t) + 1);
                ray_heap_set_anon_watermark(4 * (n * (int64_t)sizeof(uint32_t) + 5 * slab));
            }
            ray_t* out = ray_execute(graph, group);
            ray_heap_set_anon_watermark(watermark);
            TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            agg_route_stats_t stats = agg_route_stats();
            TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
            TEST_ASSERT_TRUE(stats.dense_tasks >= 4 && stats.dense_tasks <= 16);
            if (repeat == 2) TEST_ASSERT_EQ_I(stats.dense_tasks, 4);
            TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_TASK_LOCAL);
            TEST_ASSERT_EQ_I(stats.dense_local_slots, stats.dense_tasks * 321);
            TEST_ASSERT_EQ_I(ray_table_nrows(out), 193);
            ray_t* ko = ray_table_get_col_idx(out, 0);
            ray_t* mn = ray_table_get_col_idx(out, 1);
            ray_t* mx = ray_table_get_col_idx(out, 2);
            ray_t* count = ray_table_get_col_idx(out, 3);
            TEST_ASSERT_EQ_I(ko->type, types[t]);
            TEST_ASSERT_EQ_I(mn->type, RAY_TIME); TEST_ASSERT_EQ_I(mx->type, RAY_TIME);
            for (int64_t r = 0; r < ko->len; r++) {
                int64_t k = types[t] == RAY_I16 ? ((int16_t*)ray_data(ko))[r]
                    : types[t] == RAY_I64 || types[t] == RAY_TIMESTAMP ? ((int64_t*)ray_data(ko))[r]
                    : ((int32_t*)ray_data(ko))[r];
                int64_t null = types[t] == RAY_I16 ? NULL_I16
                    : types[t] == RAY_I64 || types[t] == RAY_TIMESTAMP ? NULL_I64 : NULL_I32;
                int32_t expected = k == null ? -123 : k == -100 ? NULL_I32 : k * 3;
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(mn))[r], expected);
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(mx))[r], expected);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(count))[r], counts[k == null ? 512 : k + 257]);
            }
            ray_release(out); ray_graph_free(graph);
        }
        ray_release(tbl);
    }
    PASS();
}

/* #973: adding duration support to indexed rank consumers must not broaden
 * unrelated aggregators' type admission.  No execution is needed to test it. */
static test_result_t test_timespan_rank_admission(void) {
    ray_t* tbl = ray_eval_str("(table [k v] (list [0 0 1 1] (as 'TIMESPAN [1 2 -4 -1])))");
    TEST_ASSERT_FMT(tbl && !RAY_IS_ERR(tbl), "duration admission fixture");
    const uint16_t operations[] = { OP_MEDIAN, OP_QUANTILE, OP_MODE };
    for (int a = 0; a < 3; a++) {
        ray_graph_t* graph = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(graph);
        ray_op_t* keys[] = { ray_scan(graph, "k") };
        ray_op_t* ins[] = { ray_scan(graph, "v") };
        int64_t param = 0;
        double q = 0.25;
        if (operations[a] == OP_QUANTILE) memcpy(&param, &q, sizeof(param));
        uint16_t operation = operations[a];
        ray_op_t* group = ray_group_build(graph, keys, 1, &operation, ins, NULL, &param, 1);
        bool built = group != NULL;
        agg_v2_reason_t got = built ? agg_v2_admission(graph, group, tbl) : AGG_V2_SHAPE;
        ray_graph_free(graph);
        agg_v2_reason_t want = a < 2 ? AGG_V2_ADMITTED : AGG_V2_AGG_TYPE;
        TEST_ASSERT_FMT(built && got == want, "duration rank admission op=%u got=%d want=%d",
                        operations[a], got, want);
    }
    ray_release(tbl);
    PASS();
}

/* Median and quantile as durations, NULL publication, empty groups, explicit reversed
 * row indices and an actual offset SLICE (not merely a negative TAKE). */
static test_result_t test_timespan_rank_slice(void) {
    ray_t* parent = ray_eval_str("(as 'TIMESPAN [123 0Nl 1 2 0Nl -4 -1 0Nl 0Nl 456])");
    TEST_ASSERT_FMT(parent && !RAY_IS_ERR(parent), "duration slice fixture");
    int64_t original[10];
    memcpy(original, ray_data(parent), sizeof(original));
    ray_t* slice = ray_vec_slice(parent, 1, 8);
    TEST_ASSERT_FMT(slice && !RAY_IS_ERR(slice) && (slice->attrs & RAY_ATTR_SLICE), "real offset slice");
    const int64_t identity[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    const int64_t reversed[] = { 3, 2, 1, 0, 5, 4, 7, 6 };
    const int64_t offsets[] = { 0, 4, 6, 8 }, counts[] = { 4, 2, 2, 0 };
    for (int indexed = 0; indexed < 2; indexed++) {
        for (int quantile = 0; quantile < 2; quantile++) {
            ray_t* out = quantile
                ? ray_quantile_per_group_buf(slice, indexed ? reversed : identity, offsets, counts, 4, 0.25)
                : ray_median_per_group_buf(slice, indexed ? reversed : identity, offsets, counts, 4);
            TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "duration rank slice result");
            /* a median or quantile of durations is a duration, rounded half
             * away from zero (1.25 -> 1, 1.5 -> 2, -2.5 and -3.25 -> -3) */
            TEST_ASSERT_EQ_I(out->type, RAY_TIMESPAN);
            TEST_ASSERT_EQ_I(out->len, 4);
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[0], quantile ? 1 : 2);
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[1], -3);
            TEST_ASSERT_TRUE(out->attrs & RAY_ATTR_HAS_NULLS);
            TEST_ASSERT_TRUE(ray_vec_is_null(out, 2));
            TEST_ASSERT_TRUE(ray_vec_is_null(out, 3));
            ray_release(out);
        }
    }
    TEST_ASSERT_TRUE(memcmp(original, ray_data(parent), sizeof(original)) == 0);
    ray_release(slice); ray_release(parent);
    PASS();
}

static test_result_t test_rank_widths_nulls_and_slices(void) {
    const int8_t types[] = { RAY_BOOL, RAY_F32 };
    for (int t = 0; t < 2; t++) {
        ray_t* empty = ray_vec_new(types[t], 0);
        int64_t zero = 0;
        ray_t* empty_group = ray_median_per_group_buf(empty, NULL, &zero, &zero, 1);
        TEST_ASSERT_NOT_NULL(empty_group);
        TEST_ASSERT_EQ_I(empty_group->type, RAY_F64);
        TEST_ASSERT_TRUE(ray_vec_is_null(empty_group, 0));
        ray_release(empty_group); ray_release(empty);
        for (int large = 0; large < 2; large++) {
            int64_t group_size = large ? 513 : 3;
            int64_t n = 16 * group_size;
            ray_t* src = ray_vec_new(types[t], n + 7); src->len = n + 7;
            for (int64_t i = 0; i < src->len; i++) {
                int64_t g = i < 7 ? 99 : (i - 7) / group_size;
                if (t) ((float*)ray_data(src))[i] = g == 0 ? NULL_F32 : (float)g + 0.25f;
                else ((uint8_t*)ray_data(src))[i] = g % 2;
            }
            if (t) src->attrs |= RAY_ATTR_HAS_NULLS;
            ray_t* slice = ray_vec_slice(src, 7, n);
            if (t) {
                /* Views may inherit null metadata from their parent. */
                slice->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
                int64_t winners[] = {0, n - 1};
                ray_t* gathered = ray_group_gather(slice, winners, 2);
                TEST_ASSERT_FMT(gathered && !RAY_IS_ERR(gathered), "slice gather failed");
                TEST_ASSERT_TRUE(gathered->attrs & RAY_ATTR_HAS_NULLS);
                TEST_ASSERT_TRUE(ray_vec_is_null(gathered, 0));
                TEST_ASSERT_EQ_F(((float*)ray_data(gathered))[1], 15.25, 1e-12);
                ray_release(gathered);
            }
            int64_t offsets[16], counts[16];
            ray_t* indices = ray_vec_new(RAY_I64, n); indices->len = n;
            for (int64_t g = 0; g < 16; g++) {
                offsets[g] = g * group_size; counts[g] = group_size;
                for (int64_t j = 0; j < group_size; j++)
                    ((int64_t*)ray_data(indices))[offsets[g]+j] = offsets[g]+group_size-1-j;
            }
            for (int q = 0; q < 2; q++) {
                ray_t* out = q
                    ? ray_quantile_per_group_buf(slice, ray_data(indices), offsets, counts, 16, 0.25)
                    : ray_median_per_group_buf(slice, ray_data(indices), offsets, counts, 16);
                TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
                TEST_ASSERT_EQ_I(out->type, RAY_F64);
                for (int64_t g = 0; g < 16; g++) {
                    if (t && g == 0) {
                        TEST_ASSERT_TRUE(ray_vec_is_null(out, g));
                        TEST_ASSERT_TRUE(out->attrs & RAY_ATTR_HAS_NULLS);
                    } else TEST_ASSERT_EQ_F(((double*)ray_data(out))[g], t ? g+0.25 : g%2, 1e-12);
                }
                ray_release(out);
            }
            ray_release(indices); ray_release(slice); ray_release(src);
        }
    }
    PASS();
}

static test_result_t test_pairwise_numeric_contracts(void) {
    const int8_t types[] = { RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64, RAY_F32, RAY_F64 };
    const char* names[] = { "pearson_corr", "cov", "scov", "wsum", "wavg" };
    for (size_t x = 0; x < sizeof(types)/sizeof(types[0]); x++) {
        for (size_t y = 0; y < sizeof(types)/sizeof(types[0]); y++) {
            ray_t* vx = contract_fixture(types[x]);
            ray_t* vy = contract_fixture(types[y]);
            ray_env_set(ray_sym_intern("x", 1), vx);
            ray_env_set(ray_sym_intern("y", 1), vy);
            ray_release(vx); ray_release(vy);
            ray_t* init = ray_eval_str("(set t (table [k x y] (list [0 0 1 1] x y)))");
            TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
            for (size_t a = 0; a < sizeof(names)/sizeof(names[0]); a++) {
                char source[256];
                snprintf(source, sizeof(source),
                         "(at (select {from:t by:k s:(%s x y) asc:k}) 's)", names[a]);
                ray_t* got = ray_eval_str(source);
                TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "%s(%s,%s) grouped failed",
                                names[a], ray_type_name(types[x]), ray_type_name(types[y]));
                TEST_ASSERT_EQ_I(got->type, RAY_F64);
                TEST_ASSERT_EQ_I(got->len, 2);
                for (int g = 0; g < 2; g++) {
                    snprintf(source, sizeof(source), "(%s (at x [%d %d]) (at y [%d %d]))",
                             names[a], 2*g, 2*g+1, 2*g, 2*g+1);
                    ray_t* want = ray_eval_str(source);
                    TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s scalar failed", source);
                    TEST_ASSERT_EQ_I(want->type, -RAY_F64);
                    double actual = ((double*)ray_data(got))[g];
                    bool equal = (isnan(actual) && isnan(want->f64)) || fabs(actual - want->f64) <= 1e-12;
                    ray_release(want);
                    TEST_ASSERT_FMT(equal, "%s(%s,%s) group %d differs from scalar slice",
                                    names[a], ray_type_name(types[x]), ray_type_name(types[y]), g);
                }
                ray_release(got);
            }
        }
    }
    PASS();
}

static test_result_t test_native_binary_output(void) {
    const uint16_t ops[] = { OP_PEARSON_CORR, OP_COV, OP_SCOV, OP_WSUM, OP_WAVG };
    const double expected[][4] = {
        {1.0, NULL_F64, NULL_F64, NULL_F64},
        {0.5, 0.0, NULL_F64, NULL_F64},
        {1.0, 0.0, NULL_F64, NULL_F64},
        {10.0, 0.0, 0.0, 0.0},
        {10.0/3.0, NULL_F64, NULL_F64, NULL_F64},
    };
    const double xs[] = {1, 2, 0, 0, NULL_F64, NULL_F64};
    const double ys[] = {2, 4, 3, 5, 7, NULL_F64};
    const uint32_t gids[] = {0, 0, 1, 1, 2, 2};
    ray_t* x = ray_vec_new(RAY_F64, 6); x->len = 6;
    ray_t* y = ray_vec_new(RAY_F64, 6); y->len = 6;
    memcpy(ray_data(x), xs, sizeof(xs)); memcpy(ray_data(y), ys, sizeof(ys));
    x->attrs |= RAY_ATTR_HAS_NULLS; y->attrs |= RAY_ATTR_HAS_NULLS;
    for (size_t a = 0; a < sizeof(ops)/sizeof(ops[0]); a++) {
        ray_t* out = agg_run_one_bin(agg_resolve(ops[a], RAY_F64), x, y, gids, 6, 4, 0);
        TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
        TEST_ASSERT_EQ_I(out->type, RAY_F64); TEST_ASSERT_EQ_I(out->len, 4);
        for (int g = 0; g < 4; g++) {
            if (isnan(expected[a][g])) {
                TEST_ASSERT_TRUE(ray_vec_is_null(out, g));
                TEST_ASSERT_TRUE(out->attrs & RAY_ATTR_HAS_NULLS);
            } else TEST_ASSERT_EQ_F(((double*)ray_data(out))[g], expected[a][g], 1e-12);
        }
        ray_release(out);
    }
    ray_release(x); ray_release(y);
    PASS();
}

static test_result_t test_nullable_differential(void) {
    const char* types[] = {"I16", "I32", "I64", "F32", "F64", "DATE", "TIME", "TIMESTAMP", "SYM", "STR"};
    const char* operations[] = {"sum v", "min v", "max v", "avg v", "var v", "var_pop v", "stddev v", "dev v", "prod v", "first v", "last v", "med v", "mode v", "quantile v 0.25", "top v 2", "bot v 2"};
    for (size_t t = 0; t < sizeof(types)/sizeof(types[0]); t++) {
        char source[512];
        if (t < 8) {
            const int8_t ts[] = { RAY_I16, RAY_I32, RAY_I64, RAY_F32, RAY_F64, RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
            ray_t* v = ray_vec_new(ts[t], 6); v->len = 6;
            const int vals[] = {0, 7, 0, 0, 9, 3};
            for (int i = 0; i < 6; i++) {
                if (ts[t] == RAY_F32) ((float*)ray_data(v))[i] = vals[i];
                else if (ts[t] == RAY_F64) ((double*)ray_data(v))[i] = vals[i];
                else if (ts[t] == RAY_I16) ((int16_t*)ray_data(v))[i] = vals[i];
                else if (ts[t] == RAY_I64 || ts[t] == RAY_TIMESTAMP) ((int64_t*)ray_data(v))[i] = vals[i];
                else ((int32_t*)ray_data(v))[i] = vals[i];
            }
            ray_vec_set_null(v, 0, true); ray_vec_set_null(v, 2, true); ray_vec_set_null(v, 3, true);
            ray_env_set(ray_sym_intern("v", 1), v); ray_release(v);
            snprintf(source, sizeof(source), "(set t (table [k v] (list [0 0 1 1 2 2] v)))");
        } else snprintf(source, sizeof(source), "(set t (table [k v] (list [0 0 1 1 2 2] (as '%s [\"\" \"b\" \"\" \"\" \"z\" \"a\"]))))", types[t]);
        ray_t* init = ray_eval_str(source);
        TEST_ASSERT_FMT(init && !RAY_IS_ERR(init), "fixture %s", types[t]); ray_release(init);
        for (size_t a = 0; a < sizeof(operations)/sizeof(operations[0]); a++) {
            snprintf(source, sizeof(source), "(at (select {from:t by:k asc:k s:(%s)}) 's)", operations[a]);
            ray_agg_engine_v2 = false; ray_t* old = ray_eval_str(source);
            ray_agg_engine_v2 = true; ray_t* got = ray_eval_str(source);
            bool oe = old && RAY_IS_ERR(old), ge = got && RAY_IS_ERR(got);
            TEST_ASSERT_FMT(oe == ge, "%s/%s error parity", types[t], operations[a]);
            if (oe) { ray_error_free(old); ray_error_free(got); continue; }
            TEST_ASSERT_FMT(old && got && old->type == got->type && old->len == got->len,
                            "%s/%s output shape", types[t], operations[a]);
            ray_t* os = ray_fmt(old, 0); ray_t* gs = ray_fmt(got, 0);
            const char* of = ray_str_ptr(os); const char* gf = ray_str_ptr(gs);
            bool same = of && gf && strcmp(of, gf) == 0;
            TEST_ASSERT_FMT(same, "%s/%s: old %s, new %s", types[t], operations[a], of, gf);
            ray_release(os); ray_release(gs); ray_release(old); ray_release(got);
        }
    }
    PASS();
}

static test_result_t test_wide_key_routes(void) {
    const int8_t types[] = {RAY_F32, RAY_F64, RAY_GUID, RAY_STR, RAY_LIST};
    for (size_t t = 0; t < sizeof(types)/sizeof(types[0]); t++) {
        ray_t* k;
        if (types[t] == RAY_STR) k = ray_eval_str("[\"long pooled duplicate value\" \"long pooled duplicate value\" \"a\" \"a\" \"\" \"\"]");
        else if (types[t] == RAY_LIST) k = ray_eval_str("(list ['a 'b] ['a 'b] [\"long pooled string value\" \"x\"] [\"long pooled string value\" \"x\"] [1 2] [1 2])");
        else {
            k = ray_vec_new(types[t], 6); k->len = 6;
            if (types[t] == RAY_GUID) {
                memset(ray_data(k), 0, 6 * 16);
                for (int i = 0; i < 4; i++) ((uint8_t*)ray_data(k))[i * 16] = (uint8_t)(i / 2 + 1);
            } else for (int i = 0; i < 6; i++) {
                double v = i < 2 ? (i ? -0.0 : 0.0) : i < 4 ? 1 : NAN;
                if (types[t] == RAY_F32) ((float*)ray_data(k))[i] = (float)v;
                else ((double*)ray_data(k))[i] = v;
            }
            ray_vec_set_null(k, 4, true);
        }
        TEST_ASSERT_NOT_NULL(k); TEST_ASSERT_FALSE(RAY_IS_ERR(k));
        if (types[t] == RAY_F32 || types[t] == RAY_F64) {
            k->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
            if (types[t] == RAY_F32) {
                uint32_t bits[] = { UINT32_C(0x7fc00001), UINT32_C(0x7fc00002) };
                memcpy((float*)ray_data(k) + 4, bits, sizeof(bits));
            } else {
                uint64_t bits[] = { UINT64_C(0x7ff8000000000001), UINT64_C(0x7ff8000000000002) };
                memcpy((double*)ray_data(k) + 4, bits, sizeof(bits));
            }
            agg_groups_t groups = {0}; ray_t* one_key[] = {k};
            TEST_ASSERT_EQ_I(agg_group_keys(one_key, 1, 6, &groups), 0);
            TEST_ASSERT_EQ_I(groups.ngroups, 4); /* unflagged payloads stay distinct */
            agg_groups_free(&groups);
            k->attrs |= RAY_ATTR_HAS_NULLS; /* flagged NaNs merge as null below */
        }
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), k); ray_release(k);
        ray_graph_t* graph = ray_graph_new(tbl);
        ray_op_t* keys[] = {ray_scan(graph, "k")};
        uint16_t op = OP_COUNT;
        ray_op_t* group = ray_group(graph, keys, 1, &op, keys, 1);
        agg_route_reset();
        ray_t* out = ray_execute(graph, group);
        TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "key type %s failed", ray_type_name(types[t]));
        TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_INDEXED], 1);
        TEST_ASSERT_EQ_I(ray_table_nrows(out), 3);
        TEST_ASSERT_EQ_I(ray_table_get_col_idx(out, 0)->type, types[t]);
        ray_t* counts = ray_table_get_col_idx(out, 1);
        for (int i = 0; i < 3; i++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[i], 2);
        ray_release(out); ray_graph_free(graph); ray_release(tbl);
    }
    agg_route_reset();
    ray_t* large = ray_eval_str("(select {from:(table [k] (list (take [\"a\" \"b\"] 65536))) by:k n:(count k)})");
    TEST_ASSERT_NOT_NULL(large); TEST_ASSERT_FALSE(RAY_IS_ERR(large));
    TEST_ASSERT_EQ_I(agg_route_stats().last_v2_reason, AGG_V2_ADMITTED);
    TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_INDEXED], 1);
    TEST_ASSERT_EQ_I(ray_table_nrows(large), 2);
    ray_release(large);
    agg_route_reset();
    large = ray_eval_str("(select {from:(table [k j] (list (take [\"a\" \"b\"] 65536) (map (fn [x] (list (% x 2))) (til 65536)))) by:[k j] n:(count k)})");
    TEST_ASSERT_NOT_NULL(large); TEST_ASSERT_FALSE(RAY_IS_ERR(large));
    TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_INDEXED], 1);
    TEST_ASSERT_EQ_I(ray_table_nrows(large), 2);
    ray_release(large);
    agg_route_reset();
    ray_t* out = ray_eval_str("(select {from:(table [k a b] (list [0 0 1 1] (as 'TIME [1 2 3 4]) (as 'TIME [5 7 10 12]))) by:k s:(sum (- b a))})");
    TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_SERIAL_DENSE], 1);
    TEST_ASSERT_EQ_I(ray_table_get_col_idx(out, 1)->type, RAY_TIMESPAN);
    ray_release(out);
    PASS();
}

static test_result_t test_fused_typed_comparisons(void) {
    const int8_t types[] = {RAY_I64, RAY_F32, RAY_F64, RAY_TIME, RAY_GUID, RAY_STR};
    ray_op_t* (*ctors[])(ray_graph_t*, ray_op_t*, ray_op_t*) = {ray_eq, ray_ne, ray_lt, ray_le, ray_gt, ray_ge};
    ray_t* (*fns[])(ray_t*, ray_t*) = {ray_eq_fn, ray_neq_fn, ray_lt_fn, ray_lte_fn, ray_gt_fn, ray_gte_fn};
    for (size_t t = 0; t < sizeof(types)/sizeof(types[0]); t++) {
        ray_t* col = contract_fixture(types[t]);
        ray_vec_set_null(col, 0, true);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), col);
        for (int c = 0; c < 2; c++) {
            int allocated = 0;
            ray_t* constant = collection_elem(col, c, &allocated);
            for (int op = 0; op < 6; op++) {
                ray_graph_t* graph = ray_graph_new(tbl);
                ray_op_t* lhs = ray_scan(graph, "v");
                uint32_t id = lhs->id;
                ray_op_t* rhs = ray_const_atom(graph, constant);
                ray_op_t* predicate = ctors[op](graph, &graph->nodes[id], rhs);
                fp_pred_t compiled = {0};
                TEST_ASSERT_FMT(fp_compile_pred(graph, predicate, tbl, &compiled, &(ray_t*){NULL}) == 0,
                                "fused %s comparison %d declined", ray_type_name(types[t]), op);
                uint8_t bits[4]; fp_eval_pred(&compiled, 0, 4, bits);
                for (int r = 0; r < 4; r++) {
                    int al = 0; ray_t* cell = collection_elem(col, r, &al);
                    ray_t* expected = fns[op](cell, constant);
                    TEST_ASSERT_FMT(expected && !RAY_IS_ERR(expected), "comparison oracle failed");
                    TEST_ASSERT_FMT(bits[r] == expected->b8, "%s op %d row %d null constant %d", ray_type_name(types[t]), op, r, c == 0);
                    ray_release(expected); if (al) ray_release(cell);
                }
                fp_pred_cleanup(&compiled); ray_graph_free(graph);
            }
            if (allocated) ray_release(constant);
        }
        ray_release(col); ray_release(tbl);
    }
    PASS();
}

static test_result_t test_count_distinct_typed_routes(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    const int8_t types[] = { RAY_BOOL, RAY_U8, RAY_I32, RAY_TIME, RAY_TIMESTAMP, RAY_SYM, RAY_F32, RAY_F64 };
    const int64_t n = 262144;
    for (size_t t = 0; t < sizeof(types)/sizeof(types[0]); t++) {
        int8_t type = types[t];
        ray_t* k = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(type, n);
        ray_t* v = ray_vec_new(RAY_F32, n); k->len = v->len = n;
        int64_t sym = ray_sym_intern("typed_cdf", 9);
        for (int64_t i = 0; i < n; i++) {
            int64_t key = i % 2;
            if (type == RAY_BOOL || type == RAY_U8) ((uint8_t*)ray_data(k))[i] = (uint8_t)key;
            else if (type == RAY_I32 || type == RAY_TIME) ((int32_t*)ray_data(k))[i] = key ? 1 : NULL_I32;
            else if (type == RAY_TIMESTAMP) ((int64_t*)ray_data(k))[i] = key ? 1 : NULL_I64;
            else if (type == RAY_SYM) ((int64_t*)ray_data(k))[i] = key ? sym : 0;
            else if (type == RAY_F32) ((float*)ray_data(k))[i] = key ? 1 : NAN;
            else ((double*)ray_data(k))[i] = key ? 1 : NAN;
            int value = (int)((i / 2) % 3);
            ((float*)ray_data(v))[i] = value ? (float)value : NAN;
        }
        if (type != RAY_BOOL && type != RAY_U8) k->attrs |= RAY_ATTR_HAS_NULLS;
        v->attrs |= RAY_ATTR_HAS_NULLS;
        ray_t* result = ray_cd_fused(k, v, n);
        TEST_ASSERT_FMT(result && !RAY_IS_ERR(result), "count-distinct route %s declined", ray_type_name(type));
        TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);
        ray_t* counts = ray_table_get_col_idx(result, 1);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[0], 3);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[1], 3);
        ray_release(result); ray_release(k); ray_release(v);
    }
    /* Large first-seen ordering and repeated-pair skew. The bitmap oracle
     * counts values independently and retains the earliest original row. */
    const int64_t ng = 16384;
    for (int skew = 0; skew < 2; skew++) {
        ray_t* k = ray_vec_new(RAY_I64, n);
        ray_t* v = ray_vec_new(RAY_I64, n);
        TEST_ASSERT_NOT_NULL(k); TEST_ASSERT_NOT_NULL(v);
        k->len = v->len = n;
        uint8_t seen[16385] = {0};
        int64_t first[16385];
        for (int64_t g = 0; g <= ng; g++) first[g] = -1;
        for (int64_t i = 0; i < n; i++) {
            bool hot = skew && i % 3 == 0;
            int64_t group = hot ? ng : (i * 17) % ng;
            int value = hot ? (int)((i / 3) % 4) : (int)((i / ng) % 3);
            ((int64_t*)ray_data(k))[i] = hot ? -1 : group;
            ((int64_t*)ray_data(v))[i] = value;
            seen[group] |= (uint8_t)(1u << value);
            if (first[group] < 0) first[group] = i;
        }
        ray_t* result = ray_cd_fused(k, v, n);
        TEST_ASSERT_FMT(result && !RAY_IS_ERR(result), "large count-distinct declined");
        TEST_ASSERT_EQ_I(ray_table_nrows(result), ng + skew);
        int64_t* keys = ray_data(ray_table_get_col_idx(result, 0));
        int64_t* counts = ray_data(ray_table_get_col_idx(result, 1));
        int64_t* firsts = ray_data(ray_table_get_col_idx(result, 2));
        int64_t previous = -1;
        for (int64_t i = 0; i < ng + skew; i++) {
            int64_t group = keys[i] == -1 ? ng : keys[i];
            TEST_ASSERT_TRUE(group >= 0 && group <= ng);
            TEST_ASSERT_EQ_I(counts[i], __builtin_popcount(seen[group]));
            TEST_ASSERT_EQ_I(firsts[i], first[group]);
            TEST_ASSERT_TRUE(firsts[i] > previous); previous = firsts[i];
        }
        ray_release(result); ray_release(k); ray_release(v);
    }
    PASS();
}

/* Pairs that repeat on neighbouring rows (runs of 4, as in a column
 * clustered by its key) but never at distant ones: the sample sees the runs
 * and preaggregates; all-distinct pairs do not.  Counts and first rows are
 * exact either way. */
static test_result_t test_count_distinct_adjacent_runs(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    const int64_t n = 262144, nk = 1024;
    for (int runs = 0; runs < 2; runs++) {
        ray_t* k = ray_vec_new(RAY_I64, n);
        ray_t* v = ray_vec_new(RAY_I64, n);
        TEST_ASSERT_NOT_NULL(k); TEST_ASSERT_NOT_NULL(v);
        k->len = v->len = n;
        for (int64_t i = 0; i < n; i++) {
            int64_t g = runs ? i / 4 : i;
            ((int64_t*)ray_data(k))[i] = g % nk;
            ((int64_t*)ray_data(v))[i] = g;
        }
        uint64_t before = ray_cd_test_preaggregated();
        ray_t* result = ray_cd_fused(k, v, n);
        TEST_ASSERT_FMT(result && !RAY_IS_ERR(result), "count-distinct declined, runs %d", runs);
        TEST_ASSERT_EQ_I(ray_cd_test_preaggregated() - before, (uint64_t)runs);
        TEST_ASSERT_EQ_I(ray_table_nrows(result), nk);
        int64_t* keys = ray_data(ray_table_get_col_idx(result, 0));
        int64_t* counts = ray_data(ray_table_get_col_idx(result, 1));
        int64_t* firsts = ray_data(ray_table_get_col_idx(result, 2));
        for (int64_t i = 0; i < nk; i++) {
            TEST_ASSERT_EQ_I(keys[i], i);
            TEST_ASSERT_EQ_I(counts[i], (runs ? n / 4 : n) / nk);
            TEST_ASSERT_EQ_I(firsts[i], runs ? 4 * i : i);
        }
        ray_release(result); ray_release(k); ray_release(v);
    }
    PASS();
}

/* The repetition sample reads each sampled row and the next, and takes its
 * 1024 samples from equal shards of rows [0, nrows - 1): every sample leaves
 * a next row inside the column.  A step of nrows / 1024 breaks that for the
 * last shard (its jitter can reach row nrows - 1 when nrows = 1024 * step;
 * with the fixed hash that needs step to divide ray_hash_i64(1023) + 1, a
 * number no column here reaches, so the shard bound is what is pinned:
 * the last sample lies inside the first 1024 * ((nrows - 1) / 1024) rows). */
static test_result_t test_cd_sample_rows_in_bounds(void) {
    for (int64_t n = 1025; n <= 1024 * 8192; n += (n < 70000) ? 1 : 1024) {
        int64_t m = (n < 70000) ? n : n - n % 1024;
        int64_t bound = 1024 * ((m - 1) / 1024);
        for (int i = 1023; i >= 1022; i--) {
            int64_t r = ray_cd_test_sample_row(m, i);
            TEST_ASSERT_FMT(r >= 0 && r + 1 < m && r < bound,
                            "nrows %lld sample %d row %lld", (long long)m, i, (long long)r);
        }
    }
    PASS();
}

/* Independent membership/order/reduction oracle for the parallel shared
 * directory and row slices. A dominant null key crosses many reduction tasks. */
static test_result_t test_wide_count_distinct(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const char* vocabularies[] = {
        "[\"pooled long alpha value\" \"beta\" \"pooled long alpha value\" \"\"]",
        "(as 'GUID (list \"00000000-0000-0000-0000-000000000001\" \"00000000-0000-0000-0000-000000000002\" \"00000000-0000-0000-0000-000000000001\" \"\"))",
        "(list [1 2] [3 4] [1 2] (list))",
    };
    const int8_t types[] = {RAY_STR, RAY_GUID, RAY_LIST};
    ray_t* setup = ray_eval_str("(set i (til 262144))");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    for (int kind = 0; kind < 3; kind++) {
        char script[1024];
        snprintf(script, sizeof(script),
            "(set t (table [i k v] (list i (as 'I32 (%% i 65536)) (at %s (as 'I64 (/ i 65536))))))",
            vocabularies[kind]);
        setup = ray_eval_str(script);
        TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup));
        TEST_ASSERT_EQ_I(ray_table_get_col_idx(setup, 2)->type, types[kind]);
        ray_t* source = ray_table_get_col_idx(setup, 2); ray_retain(source);
        ray_release(setup);
        ray_t* grouped = ray_group_indices_fn(source);
        TEST_ASSERT_TRUE(grouped && !RAY_IS_ERR(grouped));
        ray_t* indices = ray_dict_vals(grouped);
        TEST_ASSERT_EQ_I(indices->len, 3);
        for (int g = 0; g < 3; g++) {
            ray_t* rows = ray_list_get(indices, g);
            TEST_ASSERT_EQ_I(rows->type, RAY_I64);
            TEST_ASSERT_EQ_I(rows->len, g ? 65536 : 131072);
            for (int64_t i = 0; i < rows->len; i++) {
                int64_t expected = g == 0 ? (i < 65536 ? i : i + 65536)
                    : g == 1 ? i + 65536 : i + 196608;
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(rows))[i], expected);
            }
        }
        ray_release(grouped); ray_release(source);
        for (int shape = 0; shape < 4; shape++) {
            int selected = shape & 1;
            snprintf(script, sizeof(script), "(select {from:t by:k s:(count (distinct v)) %s %s})",
                selected ? "where:(< i 196608)" : "", shape >= 2 ? "total:(sum i)" : "");
            ray_t* out = ray_eval_str(script);
            TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "wide count distinct failed, type %d", types[kind]);
            TEST_ASSERT_EQ_I(ray_table_nrows(out), 65536);
            ray_t* counts = ray_table_get_col(out, ray_sym_intern("s", 1));
            TEST_ASSERT_NOT_NULL(counts); TEST_ASSERT_EQ_I(counts->type, RAY_I64);
            for (int64_t g = 0; g < counts->len; g++)
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[g], selected ? 2 : 3);
            ray_release(out);
        }
        ray_t* out = ray_eval_str("(select {from:t by:v s:(count (distinct k)) total:(sum i)})");
        TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
        TEST_ASSERT_EQ_I(ray_table_nrows(out), 3);
        ray_t* counts = ray_table_get_col(out, ray_sym_intern("s", 1));
        TEST_ASSERT_NOT_NULL(counts);
        for (int64_t g = 0; g < counts->len; g++)
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(counts))[g], 65536);
        ray_release(out);
        out = ray_eval_str("(select {from:t by:v where:(< i 0)})");
        TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
        TEST_ASSERT_EQ_I(ray_table_nrows(out), 0);
        TEST_ASSERT_EQ_I(ray_table_ncols(out), 3);
        TEST_ASSERT_EQ_I(ray_table_get_col(out, ray_sym_intern("v", 1))->type, types[kind]);
        ray_release(out);
        out = ray_eval_str("(select {from:t by:v s:(count (distinct k)) total:(sum i) m:(med i) where:(< i 0)})");
        TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
        TEST_ASSERT_EQ_I(ray_table_nrows(out), 0);
        TEST_ASSERT_EQ_I(ray_table_ncols(out), 4);
        TEST_ASSERT_EQ_I(ray_table_get_col(out, ray_sym_intern("v", 1))->type, types[kind]);
        TEST_ASSERT_EQ_I(ray_table_get_col(out, ray_sym_intern("s", 1))->type, RAY_I64);
        TEST_ASSERT_EQ_I(ray_table_get_col(out, ray_sym_intern("total", 5))->type, RAY_I64);
        TEST_ASSERT_EQ_I(ray_table_get_col(out, ray_sym_intern("m", 1))->type, RAY_F64);
        ray_release(out);

    }
    PASS();
}

static test_result_t test_indexed_parallel_layout(void) {
    const int64_t n = 131075;
    const int64_t group_counts[] = {4096, 17, 7, 17};
    for (int shape = 0; shape < 4; shape++) {
        ray_pool_destroy();
        if (shape < 3) TEST_ASSERT_EQ_I(ray_pool_init_total(shape ? 3 : 4), RAY_OK);
        const int64_t ng = group_counts[shape];
        int64_t symbols[4096];
        for (int64_t k = 0; k < ng; k++) {
            char name[32]; int len = snprintf(name, sizeof(name), "nested-key-%lld", (long long)k);
            symbols[k] = ray_sym_intern(name, len);
        }
        const int8_t types[] = {RAY_I32, RAY_I64, RAY_F64, RAY_GUID, RAY_STR, RAY_LIST};
        for (size_t ti = 0; ti < sizeof(types) / sizeof(types[0]); ti++) {
            int8_t type = types[ti];
            ray_t* key = type == RAY_LIST ? ray_list_new(n) : ray_vec_new(type, n);
            ray_t* val = ray_vec_new(RAY_I64, n);
            TEST_ASSERT_NOT_NULL(key); TEST_ASSERT_NOT_NULL(val);
            key->len = val->len = n;
            key->attrs |= RAY_ATTR_HAS_NULLS; val->attrs |= RAY_ATTR_HAS_NULLS;
            int64_t count[4096] = {0}, valid[4096] = {0}, sum[4096] = {0};
            int64_t first[4096], last[4096], first_row[4096];
            uint32_t* hist = ray_calloc_raw((size_t)ng * 101 * sizeof(uint32_t));
            TEST_ASSERT_NOT_NULL(hist);
            for (int64_t k = 0; k < ng; k++) first[k] = last[k] = first_row[k] = -1;
            for (int64_t r = 0; r < n; r++) {
                int64_t k = r % 3 == 0 ? 0 : r % ng;
                int64_t v = r % 101;
                bool null = r % 97 == 0 || k == 17;
                if (type == RAY_I32) ((int32_t*)ray_data(key))[r] = k ? k : NULL_I32;
                else if (type == RAY_I64) ((int64_t*)ray_data(key))[r] = k ? k * INT64_C(1000000007) : NULL_I64;
                else if (type == RAY_F64) ((double*)ray_data(key))[r] = k ? (double)k : NAN;
                else if (type == RAY_GUID) { memset((char*)ray_data(key) + r * 16, 0, 16); memcpy((char*)ray_data(key) + r * 16, &k, sizeof(k)); }
                else if (type == RAY_LIST) {
                    ray_t* item = NULL;
                    if (k) {
                        item = ray_sym_vec_new(r % 2 ? RAY_SYM_W32 : RAY_SYM_W64, 1);
                        TEST_ASSERT_NOT_NULL(item); item->len = 1;
                        ray_write_sym(ray_data(item), 0, symbols[k], RAY_SYM, item->attrs);
                    }
                    ((ray_t**)ray_data(key))[r] = item;
                }
                else {
                    char text[32]; int len = k ? snprintf(text, sizeof(text), "key%lld", (long long)k) : 0;
                    key = ray_str_vec_set(key, r, text, len);
                    TEST_ASSERT_NOT_NULL(key); TEST_ASSERT_FALSE(RAY_IS_ERR(key));
                }
                ((int64_t*)ray_data(val))[r] = null ? NULL_I64 : v;
                if (first_row[k] < 0) first_row[k] = r;
                count[k]++;
                if (!null) {
                    if (first[k] < 0) first[k] = v;
                    last[k] = v; valid[k]++; sum[k] += v; hist[k * 101 + v]++;
                }
            }
            ray_t* tbl = ray_table_new(2);
            tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), key);
            tbl = ray_table_add_col(tbl, ray_sym_intern("v", 1), val);
            ray_release(key); ray_release(val);
            for (int repeat = 0; repeat < 2; repeat++) {
                ray_graph_t* graph = ray_graph_new(tbl);
                ray_op_t* keys[] = {ray_scan(graph, "k")};
                ray_op_t* v = ray_scan(graph, "v");
                ray_op_t* inputs[] = {v, v, v, v, v};
                uint16_t ops[] = {OP_SUM, OP_FIRST, OP_LAST, OP_MEDIAN, OP_COUNT};
                ray_op_t* group = ray_group(graph, keys, 1, ops, inputs, 5);
                agg_route_reset();
                ray_t* out = ray_execute(graph, group);
                TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
                TEST_ASSERT_EQ_I(agg_route_stats().routes[AGG_ROUTE_V2_INDEXED], 1);
                TEST_ASSERT_EQ_I(ray_table_nrows(out), ng);
                ray_t* ko = ray_table_get_col_idx(out, 0);
                TEST_ASSERT_EQ_I(ko->type, type);
                int64_t previous = -1;
                for (int64_t r = 0; r < ng; r++) {
                    int64_t k;
                    if (type == RAY_I32) { k = ((int32_t*)ray_data(ko))[r]; if (k == NULL_I32) k = 0; }
                    else if (type == RAY_I64) { k = ((int64_t*)ray_data(ko))[r]; k = k == NULL_I64 ? 0 : k / INT64_C(1000000007); }
                    else if (type == RAY_F64) { double f = ((double*)ray_data(ko))[r]; k = isnan(f) ? 0 : (int64_t)f; }
                    else if (type == RAY_GUID) memcpy(&k, (char*)ray_data(ko) + r * 16, sizeof(k));
                    else if (type == RAY_LIST) {
                        ray_t* item = ray_list_get(ko, r);
                        k = 0;
                        if (item) {
                            int64_t id = ray_read_sym(ray_data(item), 0, RAY_SYM, item->attrs);
                            while (k < ng && symbols[k] != id) k++;
                        }
                    }
                    else {
                        size_t len = 0; const char* text = ray_str_vec_get(ko, r, &len);
                        k = 0; for (size_t i = 3; i < len; i++) k = k * 10 + text[i] - '0';
                    }
                    TEST_ASSERT_TRUE(k >= 0 && k < ng);
                    TEST_ASSERT_TRUE(first_row[k] > previous); previous = first_row[k];
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 1)))[r], sum[k]);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 2)))[r], first[k] < 0 ? NULL_I64 : first[k]);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 3)))[r], last[k] < 0 ? NULL_I64 : last[k]);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 5)))[r], count[k]);
                    double median = ((double*)ray_data(ray_table_get_col_idx(out, 4)))[r];
                    if (!valid[k]) TEST_ASSERT_TRUE(isnan(median));
                    else {
                        int64_t cumulative = 0, a = -1, b = -1;
                        for (int value = 0; value <= 100; value++) {
                            cumulative += hist[k * 101 + value];
                            if (a < 0 && cumulative > (valid[k] - 1) / 2) a = value;
                            if (b < 0 && cumulative > valid[k] / 2) b = value;
                        }
                        TEST_ASSERT_TRUE(median == (a + b) / 2.0);
                    }
                }
                ray_release(out); ray_graph_free(graph);
            }
            ray_free_raw(hist); ray_release(tbl);
        }
    }
    PASS();
}

static int wide_test_code(ray_t* vector, int64_t row, const int64_t* symbols) {
    if (ray_vec_is_null(vector, row)) return 0;
    if (vector->type == RAY_F32) return (int)((float*)ray_data(vector))[row];
    if (vector->type == RAY_GUID) return ((uint8_t*)ray_data(vector))[row * 16];
    if (vector->type == RAY_SYM) {
        int64_t code = ray_read_sym(ray_data(vector), row, vector->type, vector->attrs);
        for (int i = 1; i <= 3; i++) if (code == symbols[i]) return i;
        return -1;
    }
    size_t len = 0; const char* text = ray_str_vec_get(vector, row, &len);
    return len ? text[len - 1] - 'a' + 1 : 0;
}
static test_result_t test_parallel_wide_consumers(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t n = 131072, ng = 4096;
    const int8_t types[] = {RAY_F32, RAY_GUID, RAY_SYM, RAY_STR};
    int64_t symbols[4] = {0, ray_sym_intern("wide-a", 6), ray_sym_intern("wide-b", 6), ray_sym_intern("wide-c", 6)};
    int64_t* rows = ray_alloc_raw((size_t)n * sizeof(int64_t));
    int64_t* offsets = ray_alloc_raw((size_t)(ng + 1) * sizeof(int64_t));
    int64_t* counts = ray_alloc_raw((size_t)ng * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(rows); TEST_ASSERT_NOT_NULL(offsets); TEST_ASSERT_NOT_NULL(counts);
    for (int64_t i = 0; i < n; i++) rows[i] = i;
    for (int64_t g = 0; g <= ng; g++) { offsets[g] = g * 32; if (g < ng) counts[g] = 32; }
    for (size_t ti = 0; ti < sizeof(types) / sizeof(types[0]); ti++) {
        int8_t type = types[ti];
        ray_t* src = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(type, n);
        TEST_ASSERT_NOT_NULL(src); src->len = n;
        src->attrs |= RAY_ATTR_HAS_NULLS;
        for (int64_t i = 0; i < n; i++) {
            int code = i / 32 == 17 || i % 5 == 0 ? 0 : (int)(i % 3) + 1;
            if (type == RAY_F32) ((float*)ray_data(src))[i] = code ? (float)code : NAN;
            else if (type == RAY_GUID) { memset((char*)ray_data(src) + i * 16, 0, 16); ((uint8_t*)ray_data(src))[i * 16] = code; }
            else if (type == RAY_SYM) ray_write_sym(ray_data(src), i, symbols[code], type, src->attrs);
            else {
                char text[] = "long pooled wide value a"; text[sizeof(text) - 2] += code ? code - 1 : 0;
                src = ray_str_vec_set(src, i, text, code ? sizeof(text) - 1 : 0);
                TEST_ASSERT_NOT_NULL(src); TEST_ASSERT_FALSE(RAY_IS_ERR(src));
            }
        }
        ray_t* mode = ray_mode_per_group_buf(src, rows, offsets, counts, ng);
        TEST_ASSERT_NOT_NULL(mode); TEST_ASSERT_FALSE(RAY_IS_ERR(mode));
        for (int64_t g = 0; g < ng; g++) {
            int hist[4] = {0}, first[4] = {32, 32, 32, 32};
            for (int j = 0; j < 32; j++) {
                int64_t row = g * 32 + j;
                int code = g == 17 || row % 5 == 0 ? 0 : (int)(row % 3) + 1;
                hist[code]++; if (first[code] == 32) first[code] = j;
            }
            int best = 0;
            for (int c = 1; c <= 3; c++) if (hist[c] > hist[best] || (hist[c] == hist[best] && first[c] < first[best])) best = c;
            TEST_ASSERT_EQ_I(wide_test_code(mode, g, symbols), best);
        }
        ray_release(mode);
        for (int desc = 0; desc < 2; desc++) {
            ray_t* top = ray_topk_per_group_buf(src, 3, desc, rows, offsets, counts, ng);
            TEST_ASSERT_NOT_NULL(top); TEST_ASSERT_FALSE(RAY_IS_ERR(top));
            TEST_ASSERT_EQ_I(top->len, ng);
            for (int64_t g = 0; g < ng; g++) {
                ray_t* cell = ray_list_get(top, g);
                TEST_ASSERT_NOT_NULL(cell); TEST_ASSERT_EQ_I(cell->type, type);
                TEST_ASSERT_EQ_I(cell->len, g == 17 ? 0 : 3);
                for (int64_t i = 0; i < cell->len; i++) TEST_ASSERT_EQ_I(wide_test_code(cell, i, symbols), desc ? 3 : 1);
            }
            ray_release(top);
            if (type == RAY_GUID || type == RAY_STR) {
                ray_t* extreme = ray_wide_minmax_per_group_buf(src, desc ? OP_MAX : OP_MIN, rows, offsets, counts, ng);
                TEST_ASSERT_NOT_NULL(extreme); TEST_ASSERT_FALSE(RAY_IS_ERR(extreme));
                for (int64_t g = 0; g < ng; g++) TEST_ASSERT_EQ_I(wide_test_code(extreme, g, symbols), g == 17 ? 0 : desc ? 3 : 1);
                ray_release(extreme);
            }
        }
        ray_release(src);
    }
    ray_free_raw(rows); ray_free_raw(offsets); ray_free_raw(counts);
    PASS();
}

/* Histogram ranks independently check both sides of the parallel grain. */
static test_result_t test_parallel_rank_size(int64_t n) {
    const int64_t counts[] = {n / 2, n / 2 - 17, 17};
    const int64_t offsets[] = {0, n / 2, n - 17};
    const int8_t types[] = {RAY_I64, RAY_F32, RAY_TIME, RAY_BOOL};
    const double probabilities[] = {0.0, 0.25, 0.5, 0.9, 1.0};
    int64_t* rows = ray_alloc_raw((size_t)n * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(rows);
    for (int64_t i = 0; i < n; i++) rows[i] = i;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        for (int shape = 0; shape < 2; shape++) {
            ray_t* values = ray_vec_new(types[t], n);
            TEST_ASSERT_NOT_NULL(values); values->len = n;
            bool nullable = types[t] != RAY_BOOL;
            if (nullable) values->attrs |= RAY_ATTR_HAS_NULLS;
            int64_t histogram[3][257] = {{0}}, valid[3] = {0};
            for (int64_t g = 0; g < 3; g++) {
                for (int64_t j = 0; j < counts[g]; j++) {
                    int64_t row = offsets[g] + j;
                    int code = shape ? 256 - (int)(j * 257 / counts[g]) : (int)(row * 37 % 257);
                    if (types[t] == RAY_BOOL) code %= 2;
                    bool missing = nullable && (row % 97 == 0 || (shape && g == 1));
                    if (!missing) { histogram[g][code]++; valid[g]++; }
                    if (types[t] == RAY_I64) ((int64_t*)ray_data(values))[row] = missing ? NULL_I64 : code;
                    else if (types[t] == RAY_TIME) ((int32_t*)ray_data(values))[row] = missing ? NULL_I32 : code;
                    else if (types[t] == RAY_F32) ((float*)ray_data(values))[row] = missing ? NULL_F32 : code + 0.25f;
                    else ((uint8_t*)ray_data(values))[row] = code;
                }
            }
            for (int op = -1; op < 5; op++) {
                ray_t* out = op < 0 ? ray_median_per_group_buf(values, rows, offsets, counts, 3)
                    : ray_quantile_per_group_buf(values, rows, offsets, counts, 3, probabilities[op]);
                TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "dominant rank failed");
                TEST_ASSERT_EQ_I(out->type, RAY_F64);
                for (int64_t g = 0; g < 3; g++) {
                    if (!valid[g]) { TEST_ASSERT_TRUE(ray_vec_is_null(out, g)); continue; }
                    double position = (op < 0 ? 0.5 : probabilities[op]) * (double)(valid[g] - 1);
                    int64_t lo = (int64_t)position, hi = position > lo ? lo + 1 : lo;
                    int64_t seen = 0;
                    double lower = 0, upper = 0;
                    for (int code = 0; code <= 256; code++) {
                        double value = code + (types[t] == RAY_F32 ? 0.25 : 0.0);
                        if (seen <= lo && lo < seen + histogram[g][code]) lower = value;
                        if (seen <= hi && hi < seen + histogram[g][code]) upper = value;
                        seen += histogram[g][code];
                    }
                    double expected = lower + (position - lo) * (upper - lower);
                    TEST_ASSERT_EQ_F(((double*)ray_data(out))[g], expected, 1e-12);
                }
                ray_release(out);
            }
            ray_release(values);
        }
    }
    ray_free_raw(rows);
    PASS();
}

static test_result_t test_parallel_rank_dominant(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t sizes[] = {131072, 400000, 1048576};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        test_result_t result = test_parallel_rank_size(sizes[i]);
        if (result.status != TEST_PASS) return result;
    }
    PASS();
}

/* Independent long-double moments and pair sums validate reassociation in
 * both partitioned streaming and shared indexed consumers. */
static test_result_t test_parallel_float_oracle(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t n = 262144, ng = 4096;
    long double sx[4096] = {0}, xx[4096] = {0}, xy[4096] = {0}, weights[4096] = {0};
    int64_t nx[4096] = {0}, np[4096] = {0};
    ray_t* keys = ray_vec_new(RAY_I32, n);
    ray_t* x = ray_vec_new(RAY_F64, n);
    ray_t* y = ray_vec_new(RAY_F64, n);
    TEST_ASSERT_NOT_NULL(keys); TEST_ASSERT_NOT_NULL(x); TEST_ASSERT_NOT_NULL(y);
    keys->len = x->len = y->len = n;
    x->attrs |= RAY_ATTR_HAS_NULLS; y->attrs |= RAY_ATTR_HAS_NULLS;
    for (int64_t i = 0; i < n; i++) {
        int64_t g = i % 3 == 0 ? 0 : i % ng;
        double a = (i % 101 - 50) * 0.25, b = (i % 31 + 1) * 0.125;
        bool na = i % 97 == 0 || g == 17, nb = i % 103 == 0;
        ((int32_t*)ray_data(keys))[i] = g;
        ((double*)ray_data(x))[i] = na ? NAN : a;
        ((double*)ray_data(y))[i] = nb ? NAN : b;
        if (!na) { nx[g]++; sx[g] += a; xx[g] += (long double)a * a; }
        if (!na && !nb) { np[g]++; xy[g] += (long double)a * b; weights[g] += a; }
    }
    ray_t* t = ray_table_new(3);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), keys);
    t = ray_table_add_col(t, ray_sym_intern("x", 1), x);
    t = ray_table_add_col(t, ray_sym_intern("y", 1), y);
    ray_env_set(ray_sym_intern("t", 1), t);
    ray_release(t); ray_release(keys); ray_release(x); ray_release(y);
    for (int indexed = 0; indexed < 2; indexed++) {
        ray_t* out = ray_eval_str(indexed
            ? "(select {from:t by:k s:(sum x) a:(avg x) v:(var_pop x) w:(wsum x y) wa:(wavg x y) m:(med x)})"
            : "(select {from:t by:k s:(sum x) a:(avg x) v:(var_pop x) w:(wsum x y) wa:(wavg x y)})");
        TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "floating oracle query failed");
        TEST_ASSERT_EQ_I(ray_table_nrows(out), ng);
        int32_t* groups = ray_data(ray_table_get_col_idx(out, 0));
        for (int64_t r = 0; r < ng; r++) {
            int64_t g = groups[r];
            TEST_ASSERT_TRUE(g >= 0 && g < ng);
            long double mean = nx[g] ? sx[g] / nx[g] : 0;
            long double expected[] = {sx[g], mean, nx[g] ? xx[g] / nx[g] - mean * mean : 0,
                                      xy[g], weights[g] ? xy[g] / weights[g] : 0};
            for (int a = 0; a < 5; a++) {
                ray_t* col = ray_table_get_col_idx(out, a + 1);
                TEST_ASSERT_EQ_I(col->type, RAY_F64);
                if ((a == 1 || a == 2) && !nx[g]) { TEST_ASSERT_TRUE(ray_vec_is_null(col, r)); continue; }
                if (a == 4 && (!np[g] || !weights[g])) { TEST_ASSERT_TRUE(ray_vec_is_null(col, r)); continue; }
                double actual = ((double*)ray_data(col))[r];
                TEST_ASSERT_FMT(fabsl((long double)actual - expected[a]) <= 1e-9L + fabsl(expected[a]) * 1e-10L,
                    "float oracle indexed=%d group=%lld aggregate=%d got=%.17g expected=%.17Lg",
                    indexed, (long long)g, a, actual, expected[a]);
            }
        }
        ray_release(out);
    }
    PASS();
}

static test_result_t test_parallel_selected_composite(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set composite_i (til 262144)) "
        "(set composite_t (table [a b v] (list (as 'I32 (* (% composite_i 4096) 4)) "
        "(as 'I16 (% (div composite_i 4096) 2)) (- (% composite_i 101) 50)))) "
        "(set composite_t (update {from:composite_t a:(as 'I32 0N) where:(== (% v 7) 0)}))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    int64_t counts[8194] = {0}, sums[8194] = {0}, minima[8194];
    bool seen[8194] = {0};
    for (int k = 0; k < 8194; k++) minima[k] = INT64_MAX;
    int groups = 0;
    for (int64_t r = 0; r < 262144; r++) {
        int64_t v = r % 101 - 50;
        if (v <= 0) continue;
        int key = (r / 4096 % 2) * 4097 + (v % 7 == 0 ? 4096 : r % 4096);
        if (!counts[key]) groups++;
        counts[key]++; sums[key] += v;
        if (v < minima[key]) minima[key] = v;
    }
    agg_route_reset();
    ray_t* out = ray_eval_str("(select {from:composite_t by:[a b] s:(sum v) lo:(min v) n:(count v) where:(> v 0)})");
    TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(agg_route_stats().dense_strategy, AGG_DENSE_PARTITIONED);
    TEST_ASSERT_EQ_I(ray_table_nrows(out), groups);
    ray_t* a = ray_table_get_col_idx(out, 0); ray_t* b = ray_table_get_col_idx(out, 1);
    TEST_ASSERT_EQ_I(a->type, RAY_I32); TEST_ASSERT_EQ_I(b->type, RAY_I16);
    for (int64_t r = 0; r < groups; r++) {
        int32_t x = ((int32_t*)ray_data(a))[r]; int16_t y = ((int16_t*)ray_data(b))[r];
        int key = y * 4097 + (x == NULL_I32 ? 4096 : x / 4);
        TEST_ASSERT_TRUE(key >= 0 && key < 8194); TEST_ASSERT_FALSE(seen[key]); seen[key] = true;
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 2)))[r], sums[key]);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 3)))[r], minima[key]);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(out, 4)))[r], counts[key]);
    }
    ray_release(out);
    out = ray_eval_str("(select {from:composite_t by:[a b] s:(sum v) where:(> v 100)})");
    TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out)); TEST_ASSERT_EQ_I(ray_table_nrows(out), 0);
    ray_release(out);
    PASS();
}

static test_result_t test_parallel_native_gather(void) {
    const int8_t types[] = {RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64,
        RAY_F32, RAY_F64, RAY_DATE, RAY_TIME, RAY_TIMESTAMP, RAY_GUID, RAY_SYM};
    const uint8_t widths[] = {RAY_SYM_W8, RAY_SYM_W16, RAY_SYM_W32, RAY_SYM_W64};
    const int64_t n = 131072;
    int64_t* rows = ray_alloc_raw((size_t)n * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(rows);
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        int8_t type = types[t];
        bool nullable = type != RAY_BOOL && type != RAY_U8;
        for (unsigned w = 0; w < (type == RAY_SYM ? 4u : 1u); w++) {
            ray_t* source = type == RAY_SYM ? ray_sym_vec_new(widths[w], 4) : contract_fixture(type);
            TEST_ASSERT_NOT_NULL(source); TEST_ASSERT_FALSE(RAY_IS_ERR(source));
            if (type == RAY_SYM) {
                source->len = 4;
                for (int64_t i = 0; i < 4; i++) ray_write_sym(ray_data(source), i, i + 1, type, source->attrs);
            }
            if (nullable) ray_vec_set_null(source, 2, true);
            ray_t* view = ray_vec_slice(source, 1, 3);
            TEST_ASSERT_NOT_NULL(view); TEST_ASSERT_FALSE(RAY_IS_ERR(view));
            /* Null metadata inherited from a sliced parent must survive. */
            view->attrs &= ~RAY_ATTR_HAS_NULLS;
            for (int64_t i = 0; i < n; i++) rows[i] = nullable && i % 7 == 0 ? -1 : i * 17 % 3;
            ray_t* out = ray_group_gather(view, rows, n);
            TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            TEST_ASSERT_EQ_I(out->type, type); TEST_ASSERT_EQ_I(out->len, n);
            size_t width = col_esz(view);
            if (type == RAY_SYM) {
                TEST_ASSERT_EQ_I(out->attrs & RAY_SYM_W_MASK, widths[w]);
                TEST_ASSERT_TRUE(ray_sym_vec_domain(out) == ray_sym_vec_domain(source));
            }
            for (int64_t i = 0; i < n; i++) {
                bool missing = rows[i] < 0 || (nullable && rows[i] == 1);
                TEST_ASSERT_FMT(ray_vec_is_null(out, i) == missing,
                    "gather %s width=%zu output=%lld source=%lld: null mismatch",
                    ray_type_name(type), width, (long long)i, (long long)rows[i]);
                if (rows[i] >= 0)
                    TEST_ASSERT_TRUE(memcmp((char*)ray_data(out) + (size_t)i * width,
                        (char*)ray_data(source) + (size_t)(rows[i] + 1) * width, width) == 0);
            }
            ray_t* empty = ray_group_gather(view, NULL, 0);
            TEST_ASSERT_NOT_NULL(empty); TEST_ASSERT_FALSE(RAY_IS_ERR(empty));
            TEST_ASSERT_EQ_I(empty->type, type); TEST_ASSERT_EQ_I(empty->len, 0);
            ray_release(empty); ray_release(out); ray_release(view); ray_release(source);
        }
    }
    ray_free_raw(rows);
    PASS();
}

static bool contract_same_cell(ray_t* out, int64_t at, ray_t* src, int64_t row) {
    if (row < 0) return src->type == RAY_BOOL || src->type == RAY_U8
        ? ((uint8_t*)ray_data(out))[at] == 0 : ray_vec_is_null(out, at);
    if (src->type == RAY_STR) {
        size_t na = 0, nb = 0;
        const char* a = ray_str_vec_get(out, at, &na);
        const char* b = ray_str_vec_get(src, row, &nb);
        return na == nb && (!na || memcmp(a, b, na) == 0);
    }
    size_t width = col_esz(src);
    return memcmp((char*)ray_data(out) + (size_t)at * width,
                  (char*)ray_data(src) + (size_t)row * width, width) == 0;
}
static test_result_t test_parallel_dominant_consumers(void) {
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(3), RAY_OK);
    const int64_t n = 524288, counts[] = {262144, 262144, 17, 0};
    const int64_t offsets[] = {0, 262144, n, n + 17};
    const int8_t types[] = {RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64,
        RAY_F32, RAY_F64, RAY_DATE, RAY_TIME, RAY_TIMESTAMP, RAY_GUID, RAY_SYM, RAY_STR};
    int64_t* rows = ray_alloc_raw((size_t)(n + 17) * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(rows);
    /* Deliberately not source-row order: tie priority follows index order. */
    for (int64_t i = 0; i < n + 17; i++) rows[i] = i < n / 2 ? (i % 2 ? 1 : 3) : i < n ? 2 : 0;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        int8_t type = types[t];
        bool nullable = type != RAY_BOOL && type != RAY_U8;
        ray_t* src = contract_fixture(type);
        TEST_ASSERT_NOT_NULL(src); TEST_ASSERT_FALSE(RAY_IS_ERR(src));
        if (type == RAY_GUID) {
            memset(ray_data(src), 0, 64);
            for (int i = 0; i < 4; i++) ((uint8_t*)ray_data(src))[16 * i] = i + 1;
        }
        if (nullable) ray_vec_set_null(src, 2, true);
        if (type == RAY_I64 || type == RAY_F64) {
            const int64_t tiny_rows[] = {3, 2, 1, 0}, off = 0, count = 4;
            for (int desc = 0; desc < 2; desc++) {
                ray_t* tiny = ray_topk_per_group_buf(src, 10, desc, tiny_rows, &off, &count, 1);
                TEST_ASSERT_NOT_NULL(tiny); TEST_ASSERT_FALSE(RAY_IS_ERR(tiny));
                ray_t* cell = ray_list_get(tiny, 0);
                const int64_t expected_rows[] = {0, 1, 3};
                TEST_ASSERT_EQ_I(cell->len, 3);
                for (int i = 0; i < 3; i++)
                    TEST_ASSERT_TRUE(contract_same_cell(cell, i, src, expected_rows[desc ? 2 - i : i]));
                ray_release(tiny);
            }
        }
        int64_t expected[] = {3, nullable && type != RAY_STR ? -1 : 2, 0, -1};
        ray_t* mode = ray_mode_per_group_buf(src, rows, offsets, counts, 4);
        TEST_ASSERT_NOT_NULL(mode); TEST_ASSERT_FALSE(RAY_IS_ERR(mode));
        TEST_ASSERT_EQ_I(mode->type, type); TEST_ASSERT_EQ_I(mode->len, 4);
        for (int g = 0; g < 4; g++)
            TEST_ASSERT_FMT(contract_same_cell(mode, g, src, expected[g]),
                "dominant mode %s group %d", ray_type_name(type), g);
        ray_release(mode);
        const int64_t ks[] = {3, 10000, 300000};
        for (int ki = 0; ki < 3; ki++) for (int desc = 0; desc < 2; desc++) {
            ray_t* top = ray_topk_per_group_buf(src, ks[ki], desc, rows, offsets, counts, 4);
            TEST_ASSERT_NOT_NULL(top); TEST_ASSERT_FALSE(RAY_IS_ERR(top));
            for (int g = 0; g < 4; g++) {
                ray_t* cell = ray_list_get(top, g);
                TEST_ASSERT_NOT_NULL(cell); TEST_ASSERT_EQ_I(cell->type, type);
                int64_t length = g == 3 || (g == 1 && nullable) ? 0 : counts[g] < ks[ki] ? counts[g] : ks[ki];
                TEST_ASSERT_EQ_I(cell->len, length);
                for (int64_t j = 0; j < length; j++)
                    TEST_ASSERT_FMT(contract_same_cell(cell, j, src, g == 0 ? ((desc == (j < counts[g] / 2)) ? 3 : 1) : g == 1 ? 2 : 0),
                        "dominant top/bot %s group %d k=%lld desc=%d row=%lld", ray_type_name(type), g, (long long)ks[ki], desc, (long long)j);
            }
            ray_release(top);
        }
        if (type == RAY_GUID || type == RAY_STR) {
            const uint16_t ops[] = {OP_MIN, OP_MAX, OP_FIRST, OP_LAST};
            const int64_t first_group[] = {1, 3, 3, 1};
            for (int op = 0; op < 4; op++) {
                ray_t* out = ray_wide_minmax_per_group_buf(src, ops[op], rows, offsets, counts, 4);
                TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_FALSE(RAY_IS_ERR(out));
                for (int g = 0; g < 4; g++)
                    TEST_ASSERT_TRUE(contract_same_cell(out, g, src, g == 0 ? first_group[op] : g == 2 ? 0 : -1));
                ray_release(out);
            }
        }
        ray_release(src);
    }
    /* Many values force local collisions and exact partition merging. All
     * frequencies tie, so the first position must beat the smallest row id. */
    ray_t* values = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(values); values->len = n;
    for (int64_t i = 0; i < n; i++) {
        ((int64_t*)ray_data(values))[i] = i % 4096;
        rows[i] = n - 1 - i;
    }
    const int64_t zero = 0;
    ray_t* mode = ray_mode_per_group_buf(values, rows, &zero, &n, 1);
    TEST_ASSERT_NOT_NULL(mode); TEST_ASSERT_FALSE(RAY_IS_ERR(mode));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(mode))[0], 4095);
    ray_release(mode);
    const int64_t uneven = n - 3, large_k = 100003;
    int64_t histogram[4096] = {0};
    for (int64_t i = 0; i < uneven; i++) histogram[rows[i] % 4096]++;
    for (int desc = 0; desc < 2; desc++) {
        ray_t* result = ray_topk_per_group_buf(values, large_k, desc, rows, &zero, &uneven, 1);
        TEST_ASSERT_NOT_NULL(result); TEST_ASSERT_FALSE(RAY_IS_ERR(result));
        ray_t* cell = ray_list_get(result, 0);
        TEST_ASSERT_EQ_I(cell->len, large_k);
        int64_t at = 0;
        for (int c = 0; c < 4096 && at < large_k; c++) {
            int value = desc ? 4095 - c : c;
            for (int64_t j = 0; j < histogram[value] && at < large_k; j++)
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(cell))[at++], value);
        }
        TEST_ASSERT_EQ_I(at, large_k);
        ray_release(result);
    }
    ray_release(values); ray_free_raw(rows);
    PASS();
}

/* Exercise inference failures without relying on allocator fault timing.
 * The probe is made as the core makes its own natives: a native an
 * embedder makes (ray_fn_unary) may have an effect and is never called
 * over no rows (#2585). */
static const char* empty_probe_error;
static ray_t* empty_probe(ray_t* input) {
    (void)input;
    return ray_error(empty_probe_error, "empty inference probe");
}
static test_result_t test_empty_inference_errors(void) {
    ray_t* fn = ray_fn_core_unary("empty_probe", RAY_FN_AGGR, empty_probe);
    TEST_ASSERT_NOT_NULL(fn);
    ray_env_set(ray_sym_intern("empty_probe", 11), fn);
    ray_release(fn);
    const char* codes[] = {"domain", "type", "oom", "cancel"};
    for (int i = 0; i < 4; i++) {
        empty_probe_error = codes[i];
        ray_t* out = ray_eval_str("(select {from:(table [k v] (list [1 2] [3 4])) by:k where:(< k 0) a:(empty_probe v)})");
        TEST_ASSERT_NOT_NULL(out);
        /* type: the error this aggregate raises over rows, raised by the
         * select's run over a row when its where: keeps none (#2052) */
        if (i < 1) {
            TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            TEST_ASSERT_EQ_I(ray_table_nrows(out), 0);
            ray_t* col = ray_table_get_col(out, ray_sym_intern("a", 1));
            TEST_ASSERT_NOT_NULL(col);
            TEST_ASSERT_EQ_I(col->type, RAY_LIST);
        } else {
            TEST_ASSERT_TRUE(RAY_IS_ERR(out));
            TEST_ASSERT_STR_EQ(ray_err_code(out), codes[i]);
        }
        ray_release(out);
    }
    PASS();
}

/* A builtin a restricted connection may not call is not called to type an
 * empty column either: a select whose where: keeps no row calls each
 * aggregate once over an empty vector only when the call is allowed, and
 * raises access where it is not, as the call does.  The probe counts its
 * calls; run unrestricted, each form reaches it. */
static int64_t restricted_probe_calls;
static ray_t* restricted_probe(ray_t* input) {
    (void)input;
    restricted_probe_calls++;
    return ray_i64(0);
}
static test_result_t test_empty_group_restricted_probe(void) {
    ray_t* fn = ray_fn_unary("rprobe", RAY_FN_AGGR | RAY_FN_RESTRICTED, restricted_probe);
    TEST_ASSERT_NOT_NULL(fn);
    ray_env_set(ray_sym_intern("rprobe", 6), fn);
    ray_release(fn);
    ray_t* t = ray_eval_str("(set T (table [k v w] (list [\"a\" \"b\"] [1 2] [1.5 2.5])))");
    TEST_ASSERT_NOT_NULL(t); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    ray_release(t);
    const char* forms[] = {
        "(select {from: T by: k where: (== k \"z\") a: (rprobe v)})",
        "(select {from: T by: k where: (== k \"z\") s: (sum v) a: (rprobe v) m: (med w) d: (distinct v) n: (count v) f: (first w)})",
        "(select {from: T by: k where: (== k \"z\") a: (rprobe (do (let p v) p))})",
    };
    for (int i = 0; i < 3; i++) {
        restricted_probe_calls = 0;
        ray_t* out = ray_eval_str(forms[i]);
        TEST_ASSERT_NOT_NULL(out);
        if (RAY_IS_ERR(out)) ray_error_free(out); else ray_release(out);
        int64_t open_calls = restricted_probe_calls;
        restricted_probe_calls = 0;
        ray_eval_set_restricted(true);
        out = ray_eval_str(forms[i]);
        ray_eval_set_restricted(false);
        TEST_ASSERT_NOT_NULL(out);
        bool refused = RAY_IS_ERR(out) && strcmp(ray_err_code(out), "access") == 0;
        if (RAY_IS_ERR(out)) ray_error_free(out); else ray_release(out);
        TEST_ASSERT_TRUE(open_calls > 0);
        TEST_ASSERT_EQ_I(restricted_probe_calls, 0);
        TEST_ASSERT_TRUE(refused);
    }
    PASS();
}

static test_result_t test_nth_bounds(void) {
    double values[] = {3.0, 1.0, 2.0};
    TEST_ASSERT_TRUE(isnan(ray_nth_dbl_inplace(NULL, 0, 0)));
    TEST_ASSERT_TRUE(isnan(ray_nth_dbl_inplace(values, 0, 0)));
    TEST_ASSERT_TRUE(isnan(ray_nth_dbl_inplace(values, 3, -1)));
    TEST_ASSERT_TRUE(isnan(ray_nth_dbl_inplace(values, 3, 3)));
    TEST_ASSERT_TRUE(ray_nth_dbl_inplace(values, 3, 0) == 1.0);
    TEST_ASSERT_TRUE(ray_nth_dbl_inplace(values, 3, 2) == 3.0);
    PASS();
}

static test_result_t test_cancelled_group(void) {
    ray_t* tbl = ray_eval_str("(table [k v] (list [0 0 1 1] (as 'TIME [1 2 3 4])))");
    TEST_ASSERT_NOT_NULL(tbl); TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    ray_graph_t* graph = ray_graph_new(tbl);
    ray_op_t* keys[] = {ray_scan(graph, "k")};
    ray_op_t* values[] = {ray_scan(graph, "v")};
    uint16_t kind = OP_MIN;
    ray_op_t* group = ray_group(graph, keys, 1, &kind, values, 1);
    ray_pool_t* pool = ray_pool_get();
    atomic_store_explicit(&pool->cancelled, 1, memory_order_relaxed);
    ray_t* out = exec_group_v2(graph, group, tbl, 0);
    atomic_store_explicit(&pool->cancelled, 0, memory_order_relaxed);
    TEST_ASSERT_NOT_NULL(out); TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    TEST_ASSERT_STR_EQ(ray_err_code(out), "cancel");
    ray_error_free(out); ray_graph_free(graph); ray_release(tbl);
    PASS();
}

/* Replicated task-local slabs are bounded by the last-level cache: with a
 * 20-worker pool and a 100k-slot slab the raw replication (20 slabs) leaves
 * most caches, and the run must use at most floor(0.75 * LLC / slab) task
 * slabs (never fewer than the pool when everything fits).  The result is
 * identical either way.
 *
 * The LLC is pinned to 32 MB (the size the route assumes when none is
 * reported) for the routed query: ~10 slabs fit, so the bound bites but the
 * run is not cache-starved.  Unpinned, a small-cache runner (a macOS CI VM
 * reports a few MB of L2) fits fewer than three slabs and the route rightly
 * switches to partition ownership, failing the strategy assertion. */
static test_result_t test_dense_cache_bound(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(20), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set cb_i (til 4000000)) "
        "(set cb_t (table [k v] (list (as 'I32 (% (* cb_i 7919) 100000)) (% cb_i 13))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    agg_route_reset();
    ray_cache_llc_set_for_test(32ull << 20);
    ray_t* r = ray_eval_str("(select {from:cb_t by:k s:(sum v)})");
    agg_route_stats_t stats = agg_route_stats();
    uint64_t llc = ray_cache_llc_bytes();
    ray_cache_llc_set_for_test(0);  /* before any assert can return */
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
    TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_TASK_LOCAL);
    TEST_ASSERT_TRUE(stats.dense_tasks >= 2 && stats.dense_tasks <= 20);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 100000);
    {
        size_t block = agg_resolve(OP_SUM, RAY_I64)->state_size;
        double slots = (double)stats.dense_local_slots / stats.dense_tasks;
        double slab = slots * (block + sizeof(int64_t) + 1);
        double budget = (double)llc * 0.75;
        uint32_t cap = slab * 20 > budget ? (uint32_t)(budget / slab) : 20;
        if (cap < 2) cap = 2;
        TEST_ASSERT_TRUE(cap >= 3 && cap < 20);  /* the pin makes the bound bite */
        TEST_ASSERT_EQ_I(stats.dense_tasks, cap);
    }
    /* The bounded run computes the same sums as the serial engine. */
    ray_t* check = ray_eval_str(
        "(all (== (at (xasc (select {from:cb_t by:k s:(sum v)}) 'k) 's) "
        "(at (xasc (select {from:(select {from:cb_t k:k v:v}) by:k s:(sum v)}) 'k) 's)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    ray_release(ray_eval_str("(set cb_t 0) (set cb_i 0)"));
    PASS();
}

/* Composite symbol keys whose codes interleave in the shared domain get a
 * compacted dense plan: two 40-value keys over a 4,000-code domain pack into
 * 1,600 slots instead of falling to radix. */
static test_result_t test_dense_composite_compaction(void) {
    ray_t* setup = ray_eval_str(
        "(set cc_i (til 400000)) "
        "(set cc_syms (as 'SYM (map (fn [x] (format \"s%\" (+ 10000 x))) (til 4000)))) "
        "(set cc_a (at cc_syms (* (% cc_i 40) 100))) "
        "(set cc_b (at cc_syms (+ 1 (* (% (div cc_i 40) 40) 100)))) "
        "(set cc_t (table [a b v] (list cc_a cc_b (% cc_i 11))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    agg_route_reset();
    ray_t* r = ray_eval_str("(select {from:cc_t by:[a b] s:(sum v) n:(count v)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    agg_route_stats_t stats = agg_route_stats();
    TEST_ASSERT_TRUE(stats.dense_plan_available);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_RADIX], 0);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 1600);
    ray_t* check = ray_eval_str(
        "(== (sum (at (select {from:cc_t by:[a b] s:(sum v)}) 's)) (sum (at cc_t 'v)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    ray_release(ray_eval_str("(set cc_t 0) (set cc_a 0) (set cc_b 0) (set cc_syms 0) (set cc_i 0)"));
    PASS();
}

/* A many-million-group top-N must stay on the parallel engine and emit only
 * the kept superset: radix selects by aggregate value per partition. */
static test_result_t test_radix_native_topn(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set rt_i (til 2000000)) "
        "(set rt_t (table [k j v] (list (% (* rt_i 7919) 1500000) (% rt_i 3) (% rt_i 5))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    agg_route_reset();
    ray_t* r = ray_eval_str("(select {from:rt_t by:[k j] c:(count v) desc:c take:10})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    agg_route_stats_t stats = agg_route_stats();
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_LEGACY], 0);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_RADIX], 1);
    TEST_ASSERT_TRUE(stats.topn_native);
    /* counts are 1 or 2, so the threshold is 2 and every count-2 group
     * (500,000 of 1,500,000) ties it: the selection keeps the ten of them
     * with the smallest first row — the ones the emitted first-seen order
     * would take — not the whole tie set */
    TEST_ASSERT_EQ_I(stats.topn_kept, 10);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 10);
    ray_t* check = ray_eval_str(
        "(== (at (at (select {from:rt_t by:[k j] c:(count v) desc:c take:10}) 'c) 0) "
        "(max (at (select {from:rt_t by:[k j] c:(count v)}) 'c)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    /* asc keeps the smallest counts */
    r = ray_eval_str("(select {from:rt_t by:[k j] c:(count v) asc:c take:3})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(r, 2)))[0], 1);
    ray_release(r);
    ray_release(ray_eval_str("(set rt_t 0) (set rt_i 0)"));
    PASS();
}

/* Dense finishes select the emit filter's top-N themselves: no full emission
 * and no post-trim for a bounded-domain key. */
static test_result_t test_dense_native_topn(void) {
    ray_t* setup = ray_eval_str(
        "(set dt_i (til 1000000)) "
        "(set dt_t (table [k v] (list (as 'I32 (% (* dt_i 7919) 50000)) (% dt_i 13))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    /* 50k groups sit below the parallel threshold (one selection task): the
     * native selection must still cut the group set down — every group
     * whose sum equals the maximum (126) ties, 3,846 of 50,000.  A
     * partitioned slab keeps the N of them the stable sort takes (in key-slot
     * order, its unfiltered order); the other strategies keep every tie and
     * leave the cut to the sort.  The strategy follows the worker count and
     * the cache size, so each pool size checks the count of the strategy it
     * took, and the answer is the full sort's first five, row for row. */
    static const uint32_t pools[] = { 1, 2, 4, 28 };
    for (size_t p = 0; p < sizeof pools / sizeof pools[0]; p++) {
        ray_pool_destroy();
        TEST_ASSERT_EQ_I(ray_pool_init_total(pools[p]), RAY_OK);
        agg_route_reset();
        ray_t* r = ray_eval_str("(select {from:dt_t by:k s:(sum v) c:(count v) desc:s take:5})");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        agg_route_stats_t stats = agg_route_stats();
        TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
        TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_LEGACY], 0);
        TEST_ASSERT_TRUE(stats.topn_native);
        bool part = stats.dense_strategy == AGG_DENSE_PARTITIONED;
        TEST_ASSERT_FMT(stats.topn_kept == (part ? 5u : 3846u), "%u workers, strategy %d: %llu kept",
                        pools[p], (int)stats.dense_strategy, (unsigned long long)stats.topn_kept);
        TEST_ASSERT_EQ_I(ray_table_nrows(r), 5);
        ray_t* full = ray_eval_str("(take (select {from:dt_t by:k s:(sum v) c:(count v) desc:s}) 5)");
        TEST_ASSERT_NOT_NULL(full); TEST_ASSERT_FALSE(RAY_IS_ERR(full));
        ray_t* fr = ray_fmt(r, 0);
        ray_t* ff = ray_fmt(full, 0);
        bool same = fr && ff && ray_str_len(fr) == ray_str_len(ff) &&
                    memcmp(ray_str_ptr(fr), ray_str_ptr(ff), ray_str_len(fr)) == 0;
        if (fr) ray_release(fr);
        if (ff) ray_release(ff);
        ray_release(full); ray_release(r);
        TEST_ASSERT_FMT(same, "%u workers: not the full sort's first five", pools[p]);
    }
    ray_t* r;
    ray_t* check;
    /* the asc direction on the count keeps the smallest groups */
    agg_route_reset();
    r = ray_eval_str("(select {from:dt_t by:k c:(count v) asc:c take:3})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(agg_route_stats().topn_native);
    check = ray_eval_str(
        "(== (at (at (select {from:dt_t by:k c:(count v) asc:c take:3}) 'c) 0) "
        "(min (at (select {from:dt_t by:k c:(count v)}) 'c)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    ray_release(ray_eval_str("(set dt_t 0) (set dt_i 0)"));
    PASS();
}

/* The partitioned dense strategy (a min beside the count) under a top-N
 * filter selects from the occupancy of its first-row array on the workers:
 * the emit holds the kept groups only, and they are the groups the full
 * result ranks first. */
static test_result_t test_dense_partitioned_topn(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set dp_i (til 1000000)) "
        "(set dp_t (table [k v] (list (as 'I32 (% (* dp_i dp_i) 50021)) (% dp_i 13))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    agg_route_reset();
    ray_t* r = ray_eval_str("(select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v) desc:c take:5})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    agg_route_stats_t stats = agg_route_stats();
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
#if ATOMIC_LLONG_LOCK_FREE == 2
    TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_PARTITIONED);
#endif
    TEST_ASSERT_TRUE(stats.topn_native);
    TEST_ASSERT_EQ_I(stats.dense_emit_slots, stats.topn_kept);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 5);
    ray_t* check = ray_eval_str(
        "(all (== (at (select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v) desc:c take:5}) 'c) "
        "(take (at (xdesc (select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v)}) 'c) 'c) 5)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    /* no filter: the occupied slots are collected from the same bitmap, in
     * slot order */
    r = ray_eval_str("(select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v)})");
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    check = ray_eval_str(
        "(and (== (count (select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v)})) (count (distinct (at dp_t 'k)))) "
        "(== (sum (at (select {from:dp_t by:k lo:(min v) hi:(max v) c:(count v)}) 'c)) 1000000))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check); ray_release(r);
    ray_release(ray_eval_str("(set dp_t 0) (set dp_i 0)"));
    PASS();
}

/* Sparse int keys below the dense plan: the table-stack strategy takes a
 * low-cardinality input (one table per task, no scatter) and declines an
 * all-distinct one to radix at its sample gate.  A skewed input whose
 * sample looks low-cardinality but whose last task is all-distinct exercises
 * the stack push and the adaptive switch to raw scatter inside that task.
 * Every shape agrees with the radix scatter (knob off) and the serial fold
 * on every integer aggregate, in the same first-seen order. */
static test_result_t test_tablestack_routes(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set tsk_i (til 262144)) "
        "(set tsk_low (table [k v] (list (* (% (* tsk_i 7919) 10) 1000003) tsk_i))) "
        "(set tsk_mid (table [k v] (list (* (% (* tsk_i 7919) 5000) 1000003) tsk_i))) "
        "(set tsk_j (til 1048576)) "
        "(set tsk_hi (table [k v] (list (* tsk_j 1000003) tsk_j))) "
        /* rows [0, 983040): ten hot keys (75%) + 2000 middle keys (25%, rows
         * 8m+6 and 8m+7 share key m mod 2000); rows [983040, 1048576): all
         * distinct.  The middle layer gives the gate's Chao1 the pairs it
         * divides by, so the estimate stays in the thousands and the
         * distinct tail (6% of the rows) is left to the tasks. */
        "(set tsk_h (til 983040)) "
        "(set tsk_f (div (% tsk_h 8) 6)) "
        "(set tsk_sk (table [k v] (list (raze (list "
        "(+ (* (- 1 tsk_f) (* (% (* tsk_h 7919) 10) 1000003)) (* tsk_f (* (+ 10 (% (div tsk_h 8) 2000)) 1000003))) "
        "(* (+ (til 65536) 2010) 1000003))) tsk_j)))"
        /* phrases: q0 on 87% of the rows; the rest draw from 200000 phrases,
         * 30% of them from a hot head of 1000 */
        "(set tsk_pv (as 'SYM (map (fn [x] (format \"q%\" x)) (til 200000)))) "
        "(set tsk_pp (% (* tsk_j 7919) 200000)) "
        "(set tsk_ph1 (div (% tsk_j 10) 7)) "
        "(set tsk_pp (+ (* tsk_ph1 (% tsk_pp 1000)) (* (- 1 tsk_ph1) tsk_pp))) "
        "(set tsk_ph (table [g p v] (list (% tsk_j 7) (at tsk_pv (* (div (% tsk_j 100) 87) (+ 1 (% tsk_pp 199999)))) tsk_j))) "
        /* sorted key repeating in runs of five: 209716 groups */
        "(set tsk_run (table [k v] (list (* (div tsk_j 5) 1000003) tsk_j)))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    const struct { const char* q; int64_t groups; agg_route_t route; int scatter; int extra_tables; const char* cols[3]; } cases[] = {
        { "(select {from:tsk_low by:k s:(sum v) c:(count v) mn:(min v) mx:(max v)})", 10, AGG_ROUTE_V2_TABLESTACK, 0, 0, { "k", "s", "mx" } },
        { "(select {from:tsk_low by:k s:(sum v) c:(count v) where:(< v 200000)})", 10, AGG_ROUTE_V2_TABLESTACK, 0, 0, { "k", "s", "c" } },
        { "(select {from:tsk_mid by:k s:(sum v) c:(count v)})", 5000, AGG_ROUTE_V2_TABLESTACK, 0, 0, { "k", "s", "c" } },
        { "(select {from:tsk_hi by:k s:(sum v) c:(count v)})", 1048576, AGG_ROUTE_V2_RADIX, 0, 0, { "k", "s", "c" } },
        /* Mostly-empty SYM phrase column: a sample of the whole table looks
         * low-cardinality (87% one key), but the rows surviving the filter
         * are near-unique — the gate samples the SELECTED rows and declines. */
        { "(select {from:tsk_ph by:[g p] c:(count v) where:(!= p 'q0)})", 73815, AGG_ROUTE_V2_RADIX, 0, 0, { "g", "p", "c" } },
        /* A key that repeats only in RUNS of consecutive rows (sorted
         * input): a sample of neighbouring rows would see repeats and
         * admit 200k groups; single scattered rows see none and decline
         * (the runs route then takes the runs). */
        { "(select {from:tsk_run by:k s:(sum v) c:(count v)})", 209716, AGG_ROUTE_V2_RUNS, 0, 0, { "k", "s", "c" } },
        { "(select {from:tsk_run by:k s:(sum v) c:(count v) where:(< (% v 10) 3)})", 104858, AGG_ROUTE_V2_RADIX, 0, 0, { "k", "s", "c" } },
        /* 8 tasks of 131072 rows; the last one holds ~2010 keys in its
         * first half, grows to 32768 slots over the distinct second half,
         * fills it at 28% distinct (push) and fills the pushed table with
         * distinct keys only (switch). */
        { "(select {from:tsk_sk by:k s:(sum v) c:(count v)})", 67546, AGG_ROUTE_V2_TABLESTACK, 1, 1, { "k", "s", "c" } },
        /* selected (even rows reach five hot keys, every middle key and
         * half the tail): the last task fills the 32768-slot table at 44%
         * (push) and the remaining ~9200 keys fit the pushed table. */
        { "(select {from:tsk_sk by:k s:(sum v) c:(count v) where:(== (% v 2) 0)})", 34773, AGG_ROUTE_V2_TABLESTACK, 0, 1, { "k", "s", "c" } },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_agg_tablestack = true;
        agg_route_reset();
        ray_t* r = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        agg_route_stats_t stats = agg_route_stats();
        TEST_ASSERT_FMT(stats.routes[cases[c].route] == 1, "case %zu route", c);
        TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_LEGACY], 0);
        TEST_ASSERT_EQ_I(ray_table_nrows(r), cases[c].groups);
        if (cases[c].route == AGG_ROUTE_V2_TABLESTACK) {
            TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_RADIX], 0);
            TEST_ASSERT_EQ_I(stats.ts_tasks, 8);
            TEST_ASSERT_FMT(stats.ts_scatter_tasks == (uint32_t)cases[c].scatter,
                            "case %zu scatter tasks %u", c, stats.ts_scatter_tasks);
            TEST_ASSERT_FMT(stats.ts_tables == stats.ts_tasks + (uint64_t)cases[c].extra_tables,
                            "case %zu tables %llu", c, (unsigned long long)stats.ts_tables);
            /* the table stack's partitions are not in first-row order: past
             * the groups a sort orders, the map orders them */
            if (cases[c].groups > 16384)
                TEST_ASSERT_FMT(stats.emit_order == AGG_ORDER_MAP, "case %zu order %d", c, (int)stats.emit_order);
        } else {
            TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_TABLESTACK], 0);
        }
        ray_env_set(ray_sym_intern("tsk_a", 5), r); ray_release(r);
        ray_agg_tablestack = false;
        agg_route_reset();
        r = ray_eval_str(cases[c].q);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(agg_route_stats().routes[cases[c].route == AGG_ROUTE_V2_TABLESTACK
                                                  ? AGG_ROUTE_V2_RADIX : cases[c].route], 1);
        ray_env_set(ray_sym_intern("tsk_b", 5), r); ray_release(r);
        ray_agg_tablestack = true;
        /* Same groups in the same (first-seen) order with the same values. */
        for (int k = 0; k < 3; k++) {
            char expr[128];
            snprintf(expr, sizeof(expr), "(all (== (at tsk_a '%s) (at tsk_b '%s)))",
                     cases[c].cols[k], cases[c].cols[k]);
            ray_t* same = ray_eval_str(expr);
            TEST_ASSERT_NOT_NULL(same); TEST_ASSERT_FALSE(RAY_IS_ERR(same));
            TEST_ASSERT_FMT(same->u8, "case %zu column %d differs from radix", c, k);
            ray_release(same);
        }
    }
    /* Serial oracle: one core folds every row in order (serial hash path). */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(1), RAY_OK);
    ray_t* ser = ray_eval_str("(select {from:tsk_sk by:k s:(sum v) c:(count v)})");
    TEST_ASSERT_NOT_NULL(ser); TEST_ASSERT_FALSE(RAY_IS_ERR(ser));
    ray_env_set(ray_sym_intern("tsk_s", 5), ser); ray_release(ser);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* par = ray_eval_str("(select {from:tsk_sk by:k s:(sum v) c:(count v)})");
    TEST_ASSERT_NOT_NULL(par); TEST_ASSERT_FALSE(RAY_IS_ERR(par));
    ray_env_set(ray_sym_intern("tsk_p", 5), par); ray_release(par);
    const char* sorted[] = {
        "(all (== (at (xasc tsk_s 'k) 'k) (at (xasc tsk_p 'k) 'k)))",
        "(all (== (at (xasc tsk_s 'k) 's) (at (xasc tsk_p 'k) 's)))",
        "(all (== (at (xasc tsk_s 'k) 'c) (at (xasc tsk_p 'k) 'c)))",
    };
    for (int k = 0; k < 3; k++) {
        ray_t* same = ray_eval_str(sorted[k]);
        TEST_ASSERT_NOT_NULL(same); TEST_ASSERT_FALSE(RAY_IS_ERR(same));
        TEST_ASSERT_FMT(same->u8, "serial oracle column %d differs", k);
        ray_release(same);
    }
    ray_release(ray_eval_str("(set tsk_i 0) (set tsk_j 0) (set tsk_h 0) (set tsk_f 0) (set tsk_low 0) (set tsk_mid 0) "
                             "(set tsk_hi 0) (set tsk_sk 0) (set tsk_a 0) (set tsk_b 0) (set tsk_s 0) (set tsk_p 0) "
                             "(set tsk_pv 0) (set tsk_pp 0) (set tsk_ph1 0) (set tsk_ph 0) (set tsk_run 0)"));
    PASS();
}

/* Unordered take: N on a bounded key stays on the dense task-local path and
 * emits the first N groups in first-seen order.  The first-N pre-pass would
 * answer this shape before the dense route runs, so it is switched off for
 * the route assertions and switched back on for the same answer. */
static test_result_t test_dense_unordered_take(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set ut_i (til 400000)) "
        "(set ut_t (table [k v] (list (as 'I32 (% (* ut_i 7919) 50000)) ut_i)))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    for (int pass = 0; pass < 2; pass++) {
        ray_agg_first_n = pass == 1;
        agg_route_reset();
        ray_t* r = ray_eval_str("(select {from:ut_t c:(count v) by:k take:10})");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        agg_route_stats_t stats = agg_route_stats();
        if (pass == 0) {
            TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
            TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_RADIX], 0);
            TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_TASK_LOCAL);
            TEST_ASSERT_EQ_I(stats.first_n, 0);
        } else {
            TEST_ASSERT_EQ_I(stats.first_n, 1);
        }
        TEST_ASSERT_EQ_I(ray_table_nrows(r), 10);
        /* rows 0..9 start groups (i*7919) % 50000, emitted in that order */
        const int32_t* k = (const int32_t*)ray_data(ray_table_get_col_idx(r, 0));
        const int64_t* c = (const int64_t*)ray_data(ray_table_get_col_idx(r, 1));
        for (int64_t i = 0; i < 10; i++) {
            TEST_ASSERT_EQ_I(k[i], (int32_t)((i * 7919) % 50000));
            TEST_ASSERT_EQ_I(c[i], 8);
        }
        ray_release(r);
    }
    ray_release(ray_eval_str("(set ut_t 0) (set ut_i 0)"));
    PASS();
}

static bool first_n_same_table(ray_t* a, ray_t* b);

/* Unordered take: N where the first N groups hold a large share of the
 * rows (one heavy group) on a dense key: the pre-pass gives the shape to the
 * bounded full run, whose task-local dense route selects the N smallest
 * first rows itself (an unbounded run plus a pick is slower there).  The
 * pick is taken only where the bounded run would leave the dense routes. */
static test_result_t test_first_n_heavy_dense(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set hv_i (til 400000)) "
        "(set hv_t (table [k v] (list (as 'I32 (* (!= 0 (% hv_i 3)) (% (* hv_i 7919) 50000))) hv_i)))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    ray_agg_first_n = false;
    ray_t* old = ray_eval_str("(select {from:hv_t c:(count v) s:(sum v) by:k take:10})");
    ray_agg_first_n = true;
    agg_route_reset();
    ray_t* r = ray_eval_str("(select {from:hv_t c:(count v) s:(sum v) by:k take:10})");
    agg_route_stats_t stats = agg_route_stats();
    TEST_ASSERT_TRUE(old && !RAY_IS_ERR(old) && r && !RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(stats.first_n, 0);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_DENSE], 1);
    TEST_ASSERT_EQ_I(stats.routes[AGG_ROUTE_V2_RADIX], 0);
    TEST_ASSERT_EQ_I(stats.dense_strategy, AGG_DENSE_TASK_LOCAL);
    TEST_ASSERT_TRUE(first_n_same_table(old, r));
    /* row 0 starts the heavy group 0 (a third of the rows), then rows 1, 2,
     * 4, 5, ... start (i*7919) % 50000 */
    const int32_t* k = (const int32_t*)ray_data(ray_table_get_col_idx(r, 0));
    const int64_t* c = (const int64_t*)ray_data(ray_table_get_col_idx(r, 1));
    TEST_ASSERT_EQ_I(k[0], 0);
    TEST_ASSERT_TRUE(c[0] > 130000);
    TEST_ASSERT_EQ_I(k[1], 7919);
    TEST_ASSERT_EQ_I(k[2], (2 * 7919) % 50000);
    TEST_ASSERT_EQ_I(k[3], (4 * 7919) % 50000);
    ray_release(old); ray_release(r);
    ray_release(ray_eval_str("(set hv_t 0) (set hv_i 0)"));
    PASS();
}

/* Same names, types, row order and cells (SYM cells by their text). */
static bool first_n_same_table(ray_t* a, ray_t* b) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) return false;
    if (a->type != RAY_TABLE || b->type != RAY_TABLE) return false;
    int64_t nc = ray_table_ncols(a), nr = ray_table_nrows(a);
    if (nc != ray_table_ncols(b) || nr != ray_table_nrows(b)) return false;
    for (int64_t c = 0; c < nc; c++) {
        if (ray_table_col_name(a, c) != ray_table_col_name(b, c)) return false;
        ray_t* x = ray_table_get_col_idx(a, c);
        ray_t* y = ray_table_get_col_idx(b, c);
        if (!x || !y || x->type != y->type || x->len != y->len) return false;
        if (x->type == RAY_SYM) {
            for (int64_t r = 0; r < nr; r++) {
                ray_t* sx = ray_sym_vec_cell(x, r);
                ray_t* sy = ray_sym_vec_cell(y, r);
                if (!sx || !sy || ray_str_len(sx) != ray_str_len(sy) ||
                    memcmp(ray_str_ptr(sx), ray_str_ptr(sy), ray_str_len(sx)) != 0)
                    return false;
            }
        } else if (memcmp(ray_data(x), ray_data(y), (size_t)nr * col_esz(x)) != 0) {
            return false;
        }
    }
    return true;
}

/* Unordered take: N over a large input: the first-N pre-pass answers every
 * admitted shape with exactly the table the full aggregation returns (same
 * groups in the same first-seen order, every aggregate over all rows of its
 * group), and leaves every other shape to the full aggregation. */
static test_result_t test_first_n_take(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set fn_i (til 300000)) "
        "(set fn_t (table [i u s w y d ts nu v g fl h] (list fn_i (% (* fn_i 7919) 50000) "
        "(as 'SYM (as 'STR (% fn_i 5))) (as 'I32 (% fn_i 10)) "
        "(as 'SYM (as 'STR (% (* fn_i 7919) 50000))) (as 'DATE (% (* fn_i 31) 20000)) "
        "(as 'TIMESTAMP (* 1000 (% (* fn_i 13) 60000))) "
        "(at (concat [0N] (til 4999)) (% (* fn_i 7919) 5000)) "
        "(at (concat [0N] (til 1000)) (% fn_i 1001)) "
        "(as 'SYM (as 'STR (% fn_i 97))) (* 0.5 (as 'F64 fn_i)) (div fn_i 2)))) "
        "(set fn_small (take fn_t 1000))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    static const struct { const char* q; uint64_t fast; } shapes[] = {
        { "(select {from:fn_t by:[u s] c:(count u) take:10})", 1 },
        { "(select {from:fn_t by:u c:(count u) sv:(sum v) av:(avg v) mn:(min v) mx:(max v) take:10})", 1 },
        { "(select {from:fn_t by:y c:(count v) sv:(sum v) take:10})", 1 },
        { "(select {from:fn_t by:[u s w] c:(count u) sv:(sum v) take:10})", 1 },
        { "(select {from:fn_t where:(> v 500) by:[u s] c:(count u) sv:(sum v) take:10})", 1 },
        { "(select {from:fn_t by:[u s] c:(count u) mx:(max v) take:600})", 1 },
        { "(select {from:fn_t by:[i s] c:(count u) mx:(max v) take:1000})", 1 },
        /* 2000 matching rows in the first task: the matches spill to a second pass */
        { "(select {from:fn_t by:h c:(count v) sv:(sum v) take:1000})", 1 },
        { "(select {from:fn_t by:d c:(count v) mn:(min ts) mx:(max d) take:5})", 1 },
        { "(select {from:fn_t by:ts c:(count v) av:(avg w) take:7})", 1 },
        { "(select {from:fn_t by:nu c:(count v) sv:(sum v) take:10})", 1 },
        { "(select {from:fn_t by:[nu w] c:(count v) take:10})", 1 },
        { "(select {from:fn_t by:[u s] c:(count u) take:[3 5]})", 1 },
        { "(select {from:fn_t by:u c:(count fl) take:4})", 1 },
        /* left to the full aggregation */
        { "(select {from:fn_t by:u sf:(sum fl) take:10})", 0 },
        { "(select {from:fn_t by:u fv:(first v) take:10})", 0 },
        { "(select {from:fn_t by:u c:(count u) take:2000})", 0 },
        { "(select {from:fn_t by:u c:(count u) desc:c take:10})", 0 },
        { "(select {from:fn_t by:u c:(count u) take:-5})", 0 },
        { "(select {from:fn_t by:u c:(count u) take:0})", 0 },
        { "(select {from:fn_t by:u c:(count u) take:[-5 3]})", 0 },
        { "(select {from:fn_small by:u c:(count u) take:10})", 0 },
        { "(select {from:fn_t by:w c:(count u) take:100})", 0 },
        /* the 10 groups hold 10/97 of the rows: the bounded run, on its
         * dense route, selects them */
        { "(select {from:fn_t by:g c:(count u) take:10})", 0 },
        { "(select {from:fn_t where:(> v 100000) by:u c:(count u) take:10})", 0 },
    };
    for (size_t q = 0; q < sizeof(shapes) / sizeof(shapes[0]); q++) {
        ray_agg_first_n = false;
        ray_t* old = ray_eval_str(shapes[q].q);
        ray_agg_first_n = true;
        agg_route_reset();
        ray_t* got = ray_eval_str(shapes[q].q);
        uint64_t ran = agg_route_stats().first_n;
        TEST_ASSERT_FMT(old && !RAY_IS_ERR(old) && got && !RAY_IS_ERR(got), "%s: error", shapes[q].q);
        TEST_ASSERT_FMT(ran == shapes[q].fast, "%s: first-N ran %d times, expected %d",
                        shapes[q].q, (int)ran, (int)shapes[q].fast);
        TEST_ASSERT_FMT(first_n_same_table(old, got), "%s: result differs from the full aggregation",
                        shapes[q].q);
        ray_release(old); ray_release(got);
    }
    ray_release(ray_eval_str("(set fn_t 0) (set fn_small 0) (set fn_i 0)"));
    PASS();
}

/* Unordered take: N under a where: (#736).  The HEAD(GROUP) arm hands the
 * group the lazy selection, as OP_GROUP does, so the first-N pre-pass reads
 * the selected rows in place instead of a copy of every column of the
 * table.  A where: that keeps at least half of the first rows is not run
 * over the table at all (#1695): the pre-pass tests it at the rows it
 * reads, and no selection is built.  Each answer equals the unfused form
 * (the where: materialized first, then grouped) and the full aggregation. */
static test_result_t test_first_n_take_where(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set fw_i (til 300000)) "
        "(set fw_t (table [i u s y v f p q r] (list fw_i (% (* fw_i 7919) 50000) "
        "(as 'SYM (as 'STR (% fw_i 5))) (as 'SYM (as 'STR (% (* fw_i 7919) 50000))) "
        "(at (concat [0N] (til 1000)) (% fw_i 1001)) (* 0.5 (as 'F64 fw_i)) "
        "(% fw_i 7) (% fw_i 11) (% fw_i 13))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    /* query, its where: alone, the unfused query over fw_w, first-N runs
     * that read the selection in place */
    static const struct { const char* q; const char* w; const char* u; uint64_t fn, sel; } shapes[] = {
        { "(select {from:fw_t where:(> v 500) by:[u s] c:(count u) sv:(sum v) take:10})",
          "(> v 500)", "(select {from:fw_w by:[u s] c:(count u) sv:(sum v) take:10})", 1, 1 },
        /* keeps 4 rows of 7: tested at the pre-pass's rows (#1695) */
        { "(select {from:fw_t where:(> p 2) by:y c:(count i) mx:(max v) take:10})",
          "(> p 2)", "(select {from:fw_w by:y c:(count i) mx:(max v) take:10})", 1, 0 },
        /* a where: on the key itself, which keeps nearly every row */
        { "(select {from:fw_t where:(!= u 0) by:u c:(count i) take:10})",
          "(!= u 0)", "(select {from:fw_w by:u c:(count i) take:10})", 1, 0 },
        { "(select {from:fw_t where:(!= y '7919) by:y c:(count i) take:25})",
          "(!= y '7919)", "(select {from:fw_w by:y c:(count i) take:25})", 1, 0 },
        /* a sparse where: (70k of 300k rows, contiguous) under an
         * expression input gathers only the columns the group reads; the
         * first-N pre-pass then runs over the gathered rows, no selection
         * (the deferred where: of #1695 declines this group: it runs the
         * where: as before) */
        { "(select {from:fw_t where:(< i 70000) by:u c:(count i) sv:(sum (* v 2)) take:10})",
          "(< i 70000)", "(select {from:fw_w by:u c:(count i) sv:(sum (* v 2)) take:10})", 1, 0 },
        /* keyless, some rows kept: the group reads the selection itself */
        { "(select {from:fw_t where:(> v 500) c:(count i) sv:(sum v) take:10})",
          "(> v 500)", "(select {from:fw_w c:(count i) sv:(sum v) take:10})", 0, 0 },
    };
    for (size_t q = 0; q < sizeof(shapes) / sizeof(shapes[0]); q++) {
        char buf[256];
        snprintf(buf, sizeof(buf), "(set fw_w (select {from:fw_t where:%s}))", shapes[q].w);
        ray_t* w = ray_eval_str(buf);
        TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "%s: where: alone failed", shapes[q].w);
        ray_release(w);
        ray_t* unfused = ray_eval_str(shapes[q].u);
        ray_agg_first_n = false;
        ray_t* full = ray_eval_str(shapes[q].q);
        ray_agg_first_n = true;
        agg_route_reset();
        ray_t* got = ray_eval_str(shapes[q].q);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_FMT(unfused && !RAY_IS_ERR(unfused) && full && !RAY_IS_ERR(full) &&
                        got && !RAY_IS_ERR(got), "%s: error", shapes[q].q);
        TEST_ASSERT_FMT(st.first_n == shapes[q].fn, "%s: first-N ran %d times, expected %d",
                        shapes[q].q, (int)st.first_n, (int)shapes[q].fn);
        TEST_ASSERT_FMT(st.first_n_sel == shapes[q].sel,
                        "%s: first-N read the selection %d times, expected %d",
                        shapes[q].q, (int)st.first_n_sel, (int)shapes[q].sel);
        TEST_ASSERT_FMT(first_n_same_table(unfused, got), "%s: differs from the unfused form",
                        shapes[q].q);
        TEST_ASSERT_FMT(first_n_same_table(full, got), "%s: differs from the full aggregation",
                        shapes[q].q);
        ray_release(unfused); ray_release(full); ray_release(got);
    }
    /* a keyless no-match where: still answers one row of zero (#679), with
     * a plain, an expression and an order-dependent input */
    static const char* nones[] = {
        "(select {from:fw_t where:(> v 5000) c:(count i) take:10})",
        "(select {from:fw_t where:(> v 5000) c:(count i) sv:(sum (* v 2)) take:10})",
        "(select {from:fw_t where:(> v 5000) c:(count i) sv:(sum (* v 2))})",
        "(select {from:fw_t where:(> v 5000) c:(count i) sv:(sum (deltas v)) take:10})",
    };
    for (size_t q = 0; q < sizeof(nones) / sizeof(nones[0]); q++) {
        ray_t* none = ray_eval_str(nones[q]);
        TEST_ASSERT_FMT(none && !RAY_IS_ERR(none) && none->type == RAY_TABLE, "%s: error", nones[q]);
        TEST_ASSERT_FMT(ray_table_nrows(none) == 1, "%s: %d rows", nones[q], (int)ray_table_nrows(none));
        for (int64_t c = 0; c < ray_table_ncols(none); c++)
            TEST_ASSERT_FMT(((const int64_t*)ray_data(ray_table_get_col_idx(none, c)))[0] == 0,
                            "%s: column %d not zero", nones[q], (int)c);
        ray_release(none);
    }
    /* a vector constant under an aggregate stands for a column of the whole
     * table: the group keeps the selection, and the answer equals the same
     * sum over that column stored in the table */
    setup = ray_eval_str("(set fw_x (table [u v x] (list (at fw_t 'u) (at fw_t 'v) (+ (at fw_t 'v) fw_i))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    static const char* vecs[][2] = {
        { "(select {from:fw_t where:(> v 500) by:u c:(sum (+ v fw_i)) take:10})",
          "(select {from:fw_x where:(> v 500) by:u c:(sum x) take:10})" },
        { "(select {from:fw_t where:(< v 100) by:u c:(sum (+ v fw_i)) take:10})",
          "(select {from:fw_x where:(< v 100) by:u c:(sum x) take:10})" },
    };
    for (size_t q = 0; q < sizeof(vecs) / sizeof(vecs[0]); q++) {
        ray_t* got = ray_eval_str(vecs[q][0]);
        ray_t* want = ray_eval_str(vecs[q][1]);
        TEST_ASSERT_FMT(first_n_same_table(want, got), "%s: differs from the stored column", vecs[q][0]);
        ray_release(got); ray_release(want);
    }
    ray_release(ray_eval_str("(set fw_t 0) (set fw_w 0) (set fw_x 0) (set fw_i 0)"));
    PASS();
}

/* A per-process directory name for the stores the wave test writes. */
#if !defined(_WIN32)
#include <unistd.h>
#include <dirent.h>
static long long wave_pid(void) { return (long long)getpid(); }
#else
static long long wave_pid(void) { return 0; }
#endif
#if defined(__linux__)
/* Descriptors this process holds (the directory read itself is one, always). */
static int wave_open_fds(void) {
    int n = 0;
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    while (readdir(d)) n++;
    closedir(d);
    return n;
}
#endif

/* first_n_same_table, but F64 cells within a relative 1e-9: a parallel
 * float sum may round its last bit differently from run to run. */
static bool od_same_table(ray_t* a, ray_t* b) {
    if (first_n_same_table(a, b)) return true;
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) return false;
    if (a->type != RAY_TABLE || b->type != RAY_TABLE) return false;
    int64_t nc = ray_table_ncols(a), nr = ray_table_nrows(a);
    if (nc != ray_table_ncols(b) || nr != ray_table_nrows(b)) return false;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* x = ray_table_get_col_idx(a, c);
        ray_t* y = ray_table_get_col_idx(b, c);
        if (!x || !y || x->type != y->type || x->len != y->len) return false;
        if (x->type != RAY_F64) {
            if (memcmp(ray_data(x), ray_data(y), (size_t)nr * col_esz(x)) != 0) return false;
            continue;
        }
        const double* xv = (const double*)ray_data(x);
        const double* yv = (const double*)ray_data(y);
        for (int64_t r = 0; r < nr; r++) {
            if (isnan(xv[r]) && isnan(yv[r])) continue;
            if (!(fabs(xv[r] - yv[r]) <= 1e-9 * fmax(1.0, fabs(xv[r])))) return false;
        }
    }
    return true;
}

/* A group input that reads other rows than its own (a running, moving or
 * shift function) runs over the whole table, rows the where: drops
 * included, and the group keeps the selected rows of it (#916; the docs'
 * running functions under where:).  An unordered take must not change
 * that: dev compacted the table first under a take, so `(max (sums i))`
 * by k answered [21 30] with take: 2 and [36 45] without.  Every function,
 * keyed and keyless, with and without a take, small and over the first-N
 * threshold, against the same function stored as a column of the whole
 * table first. */
/* Every row of the keyed take `got` (keys in column 0, the aggregate in
 * column 1) is the row of the same key in `all`, F64 within a relative
 * 1e-9.  Which N groups a take keeps over such an input is not checked:
 * it keeps the first N in key order, not in first-seen order, on dev too. */
static bool od_take_rows_in(ray_t* got, ray_t* all, int64_t n) {
    if (!got || !all || RAY_IS_ERR(got) || RAY_IS_ERR(all)) return false;
    if (got->type != RAY_TABLE || all->type != RAY_TABLE || ray_table_nrows(got) != n) return false;
    ray_t* gk = ray_table_get_col_idx(got, 0);
    ray_t* gs = ray_table_get_col_idx(got, 1);
    ray_t* ak = ray_table_get_col_idx(all, 0);
    ray_t* as = ray_table_get_col_idx(all, 1);
    if (gk->type != RAY_I64 || ak->type != RAY_I64 || gs->type != as->type ||
        (gs->type != RAY_I64 && gs->type != RAY_F64)) return false;
    for (int64_t r = 0; r < n; r++) {
        int64_t k = ((const int64_t*)ray_data(gk))[r], j = 0;
        while (j < ak->len && ((const int64_t*)ray_data(ak))[j] != k) j++;
        if (j == ak->len) return false;
        if (gs->type == RAY_I64) {
            if (((const int64_t*)ray_data(gs))[r] != ((const int64_t*)ray_data(as))[j]) return false;
        } else {
            double x = ((const double*)ray_data(gs))[r], y = ((const double*)ray_data(as))[j];
            if (!(isnan(x) && isnan(y)) && !(fabs(x - y) <= 1e-9 * fmax(1.0, fabs(x)))) return false;
        }
    }
    return true;
}

static test_result_t test_group_where_order_dependent(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set od_s (table [k i] (list [0 1 0 1 0 1 0 1 0 1] (til 10)))) "
        "(set od_n (til 200000)) "
        "(set od_b (table [k i] (list (% (* od_n 7919) 40) (+ 1 (% od_n 997)))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    /* aggregate, the function it reads */
    static const char* aggs[][2] = {
        { "max", "(sums i)" }, { "sum", "(deltas i)" }, { "sum", "(mavg 2 i)" },
        { "sum", "(msum 2 i)" }, { "sum", "(ratios i)" }, { "sum", "(mmin 2 i)" },
        { "sum", "(mcount 2 i)" }, { "sum", "(mdev 2 i)" }, { "sum", "(* (sums i) 2)" },
    };
    static const char* tabs[][2] = {
        { "od_s", "(> i 5)" },
        { "od_b", "(> i 600)" },                 /* scattered, 40% */
        { "od_b", "(< (% i 10) 2)" },            /* scattered, sparse */
    };
    /* keyed take, keyed (in key order), keyless take, keyless */
    static const char* forms[] = {
        "(select {from:%s where:%s by:k s:(%s %s) take:5})",
        "(xasc (select {from:%s where:%s by:k s:(%s %s)}) 'k)",
        "(select {from:%s where:%s s:(%s %s) take:1})",
        "(select {from:%s where:%s s:(%s %s)})",
    };
    for (size_t t = 0; t < sizeof(tabs) / sizeof(tabs[0]); t++) {
        for (size_t a = 0; a < sizeof(aggs) / sizeof(aggs[0]); a++) {
            char buf[256];
            snprintf(buf, sizeof buf, "(set od_x (update {from:%s x:%s}))", tabs[t][0], aggs[a][1]);
            ray_t* x = ray_eval_str(buf);
            TEST_ASSERT_FMT(x && !RAY_IS_ERR(x), "%s: failed", buf);
            ray_release(x);
            for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
                char q[512], u[512];
                snprintf(q, sizeof q, forms[f], tabs[t][0], tabs[t][1], aggs[a][0], aggs[a][1]);
                snprintf(u, sizeof u, forms[f], "od_x", tabs[t][1], aggs[a][0], "x");
                /* the keyed take against the keyed select without one */
                if (f == 0) snprintf(u, sizeof u, forms[1], "od_x", tabs[t][1], aggs[a][0], "x");
                ray_t* got = ray_eval_str(q);
                ray_t* want = ray_eval_str(u);
                TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && want && !RAY_IS_ERR(want), "%s: error", q);
                TEST_ASSERT_FMT(f == 0 ? od_take_rows_in(got, want, t == 0 ? 2 : 5) : od_same_table(want, got),
                                "%s: differs from the whole-table column", q);
                ray_release(got); ray_release(want);
            }
        }
    }
    /* the reported shape itself: the take keeps the answer of the select
     * without one */
    ray_t* r = ray_eval_str("(at (select {from:od_s where:(> i 5) by:k s:(max (sums i)) take:2}) 's)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(r))[0], 36);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(r))[1], 45);
    ray_release(r);
    ray_release(ray_eval_str("(set od_s 0) (set od_b 0) (set od_x 0) (set od_n 0)"));
    PASS();
}

/* An unordered keyed take keeps the first N groups in first-seen order
 * (pipeline.md) when a group input is a running function or holds a
 * one-element vector constant too (#1234).  Both used to fall to the legacy
 * path, which emits the groups in key order: a running function because the
 * expression bridge could not name its columns, a `[2]` under a sparse
 * where: because the bridge evaluated it over the uncompacted table.  Flat
 * and parted, with and without a where:, at sizes that take the parallel
 * routes.  The kept keys are the first N distinct keys of the materialized
 * where:, and each kept group's value is the whole-table answer (#916): the
 * same function stored as a column first, then grouped. */
static test_result_t test_first_n_take_running_input(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_agg_fs_run_%lld", wave_pid());
    (void)ray_test_rm_rf(dir);
    char src[1024];
    snprintf(src, sizeof src,
        "(set fs_n (til 200000)) "
        "(set fs_t (table [k h v i] (list (%% (* fs_n 7919) 40) (%% (* fs_n 7919) 60000) "
        "(%% fs_n 27) (+ 1 (%% fs_n 997))))) "
        "(.db.splayed.set \"%s/1/t/\" (take fs_t 100000)) "
        "(.db.splayed.set \"%s/2/t/\" (take fs_t -100000)) "
        "(set fs_p (.db.parted.get \"%s/\" 't))", dir, dir, dir);
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    /* aggregate, the input it reads, and whether that input is an integer
     * (the first-N pre-pass serves integer inputs; a float sum regroups) */
    static const struct { const char* agg; const char* in; bool ints; } aggs[] = {
        { "max", "(sums i)", true }, { "sum", "(deltas i)", true }, { "sum", "(mavg 2 i)", false },
        { "sum", "(* v [2])", true }, { "max", "(+ i [7])", true },
    };
    /* where: ("" for none), and whether the selected rows reach the first-N
     * pre-pass's parallel threshold */
    static const struct { const char* w; bool fn; } wh[] = {
        { "", true }, { " where:(> i 600)", true }, { " where:(== v 5)", false },
        { " where:(> k 3)", true },
    };
    static const char* keys[] = { "k", "h" };
    static const char* tabs[] = { "fs_t", "fs_p" };
    for (size_t a = 0; a < sizeof(aggs) / sizeof(aggs[0]); a++) {
        char buf[512];
        snprintf(buf, sizeof buf, "(set fs_x (update {from:fs_t x:%s}))", aggs[a].in);
        ray_t* x = ray_eval_str(buf);
        TEST_ASSERT_FMT(x && !RAY_IS_ERR(x), "%s: failed", buf);
        ray_release(x);
        for (size_t w = 0; w < sizeof(wh) / sizeof(wh[0]); w++)
        for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
            /* first-seen keys of the materialized where: */
            snprintf(buf, sizeof buf,
                "(set fs_w (select {from:fs_t%s})) "
                "(set fs_w (update {from:fs_w rid:(til (count fs_w))})) "
                "(take (at (xasc (select {from:fs_w by:%s f:(min rid)}) 'f) '%s) 5)",
                wh[w].w, keys[k], keys[k]);
            ray_t* first = ray_eval_str(buf);
            TEST_ASSERT_FMT(first && !RAY_IS_ERR(first) && first->type == RAY_I64 && first->len == 5,
                            "%s: oracle failed", buf);
            /* the whole-table answer of every group */
            snprintf(buf, sizeof buf, "(select {from:fs_x%s by:%s s:(%s x)})",
                     wh[w].w, keys[k], aggs[a].agg);
            ray_t* all = ray_eval_str(buf);
            TEST_ASSERT_FMT(all && !RAY_IS_ERR(all), "%s: whole-table select failed", buf);
            for (size_t t = 0; t < sizeof(tabs) / sizeof(tabs[0]); t++) {
                char q[512];
                snprintf(q, sizeof q, "(select {from:%s%s by:%s s:(%s %s) take:5})",
                         tabs[t], wh[w].w, keys[k], aggs[a].agg, aggs[a].in);
                agg_route_reset();
                ray_t* got = ray_eval_str(q);
                agg_route_stats_t st = agg_route_stats();
                TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_TABLE, "%s: error", q);
                TEST_ASSERT_FMT(od_take_rows_in(got, all, 5), "%s: differs from the whole-table column", q);
                const int64_t* gk = (const int64_t*)ray_data(ray_table_get_col_idx(got, 0));
                for (int r = 0; r < 5; r++)
                    TEST_ASSERT_FMT(gk[r] == ((const int64_t*)ray_data(first))[r],
                                    "%s: group %d is %lld, first-seen is %lld", q, r,
                                    (long long)gk[r], (long long)((const int64_t*)ray_data(first))[r]);
                uint64_t v2 = 0;
                for (int r = AGG_ROUTE_V2_SERIAL_DENSE; r < AGG_ROUTE_COUNT; r++) v2 += st.routes[r];
                TEST_ASSERT_FMT(st.routes[AGG_ROUTE_LEGACY] == 0 && v2 > 0, "%s: legacy path ran", q);
                /* 40 groups hold too large a share of the rows for the
                 * pre-pass: the full run selects their first N itself */
                bool fn = wh[w].fn && k == 1 && aggs[a].ints;
                TEST_ASSERT_FMT(!fn || st.first_n == 1, "%s: first-N ran %d times, expected 1",
                                q, (int)st.first_n);
                ray_release(got);
            }
            ray_release(all);
            ray_release(first);
        }
    }
    /* An encoded column keeps the legacy path (the bridge would decode the
     * table's columns whole); its answer is still the whole-table one. */
    snprintf(src, sizeof src,
        "(.db.splayed.set \"%s/c/\" fs_t \"%s/c.sym\" {compress: true}) "
        "(set fs_c (.db.splayed.get \"%s/c/\" \"%s/c.sym\")) "
        "(set fs_x (update {from:fs_t x:(sums i)}))", dir, dir, dir, dir);
    setup = ray_eval_str(src);
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    ray_t* all = ray_eval_str("(select {from:fs_x where:(> i 600) by:h s:(max x)})");
    TEST_ASSERT_TRUE(all && !RAY_IS_ERR(all));
    agg_route_reset();
    ray_t* got = ray_eval_str("(select {from:fs_c where:(> i 600) by:h s:(max (sums i)) take:5})");
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got));
    TEST_ASSERT_TRUE(agg_route_stats().routes[AGG_ROUTE_LEGACY] >= 1);
    TEST_ASSERT_TRUE(od_take_rows_in(got, all, 5));
    ray_release(got); ray_release(all);
    ray_release(ray_eval_str("(set fs_t 0) (set fs_p 0) (set fs_c 0) (set fs_x 0) (set fs_w 0) (set fs_n 0)"));
    (void)ray_test_rm_rf(dir);
    PASS();
}

/* The expression bridge evaluates a non-row-local group input over the
 * whole table with the where: selection cleared, so it may take only what
 * the language runs over the whole table: running, moving and shift
 * functions over row-local expressions (#916).  An aggregate is not one: on
 * its own, in an inlined lambda, it sees the rows the where: keeps (#1234
 * review: `(sum (f i))` with f = `(- x (first x))` answered [6 8]), and of
 * those the group's, as written inline or in a helper the planner does not
 * inline (#1452): [2 2], not the [2 4] of every kept row.
 * An aggregate nested in a running function sees the whole table (select.md
 * "Running functions under where:").  Small fixed answers, then the same
 * shapes at 200K rows against the materialized where: (an aggregate on its
 * own) or the function stored as a whole-table column (nested in a running
 * function), keyed, with and without a take. */
static test_result_t test_group_bridge_lambda_aggregate(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set la_t (table [k i] (list [0 1 0 1 0 1] [1 2 3 4 5 6]))) "
        "(set la_f (fn [x] (- x (first x)))) "
        "(set la_c (fn [x] (* x (count x)))) "
        "(set la_a (fn [x] (- x (avg x)))) "
        "(set la_s (fn [x] (* x (sum x)))) "
        "(set la_g (fn [x] (sums (- x (first x))))) "
        "(set la_d (fn [x] (deltas (* x (count x)))))");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    static const struct { const char* q; const char* want; } small[] = {
        { "(select {from:la_t where:(> i 2) s:(la_f i)})", "[0 1 2 3]" },
        { "(select {from:la_t where:(> i 2) by:k s:(sum (la_f i))})", "[2 2]" },
        { "(select {from:la_t where:(> i 2) s:(sum (la_c i))})", "[72]" },
        { "(select {from:la_t where:(> i 2) by:k s:(sum (la_c i))})", "[16 20]" },
        { "(select {from:la_t where:(> i 2) by:k s:(sum (la_a i))})", "[0.0 0.0]" },
        { "(select {from:la_t where:(> i 2) by:k s:(sum (la_s i))})", "[64 100]" },
        /* nested in a running function: the whole table */
        { "(select {from:la_t where:(> i 2) s:(la_g i)})", "[3 6 10 15]" },
        { "(select {from:la_t where:(> i 2) by:k s:(max (la_g i))})", "[10 15]" },
        { "(select {from:la_t where:(> i 2) by:k s:(max (la_d i))})", "[6 6]" },
        { "(select {from:la_t where:(> i 2) by:k s:(max (sums i))})", "[15 21]" },
    };
    for (size_t q = 0; q < sizeof(small) / sizeof(small[0]); q++) {
        char buf[256];
        snprintf(buf, sizeof buf, "(format \"%%\" (at %s 's))", small[q].q);
        ray_t* r = ray_eval_str(buf);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == -RAY_STR, "%s: error", small[q].q);
        TEST_ASSERT_FMT(ray_str_len(r) == strlen(small[q].want) &&
                        memcmp(ray_str_ptr(r), small[q].want, strlen(small[q].want)) == 0,
                        "%s: got %.*s, want %s", small[q].q, (int)ray_str_len(r), ray_str_ptr(r),
                        small[q].want);
        ray_release(r);
    }
    setup = ray_eval_str(
        "(set la_n (til 200000)) "
        "(set la_b (table [k i] (list (% (* la_n 7919) 6000) (+ 1 (% la_n 997)))))");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    /* the input, and whether an aggregate sits on its own (the oracle is
     * then the materialized where:) or nested in a running function (the
     * function stored as a whole-table column) */
    static const struct { const char* agg; const char* in; bool own; } big[] = {
        { "sum", "(la_f i)", true }, { "sum", "(la_c i)", true }, { "sum", "(la_s i)", true },
        { "max", "(la_g i)", false }, { "max", "(la_d i)", false },
    };
    static const char* wh[] = { "(> i 600)", "(< (% i 10) 2)" };
    static const char* tk[] = { "", " take:5" };
    for (size_t b = 0; b < sizeof(big) / sizeof(big[0]); b++)
    for (size_t w = 0; w < sizeof(wh) / sizeof(wh[0]); w++)
    for (size_t t = 0; t < sizeof(tk) / sizeof(tk[0]); t++) {
        char buf[512], q[256];
        if (big[b].own)
            snprintf(buf, sizeof buf,
                "(set la_w (select {from:la_b where:%s})) "
                "(select {from:la_w by:k s:(%s %s)})", wh[w], big[b].agg, big[b].in);
        else
            snprintf(buf, sizeof buf,
                "(set la_x (update {from:la_b x:%s})) "
                "(select {from:la_x where:%s by:k s:(%s x)})", big[b].in, wh[w], big[b].agg);
        ray_t* all = ray_eval_str(buf);
        TEST_ASSERT_FMT(all && !RAY_IS_ERR(all) && all->type == RAY_TABLE, "%s: oracle failed", buf);
        snprintf(q, sizeof q, "(select {from:la_b where:%s by:k s:(%s %s)%s})",
                 wh[w], big[b].agg, big[b].in, tk[t]);
        ray_t* got = ray_eval_str(q);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_TABLE, "%s: error", q);
        int64_t n = ray_table_nrows(got);
        TEST_ASSERT_FMT(n == (t ? 5 : ray_table_nrows(all)), "%s: %lld rows", q, (long long)n);
        TEST_ASSERT_FMT(od_take_rows_in(got, all, n), "%s: differs from the oracle", q);
        ray_release(got); ray_release(all);
    }
    ray_release(ray_eval_str("(set la_t 0) (set la_b 0) (set la_w 0) (set la_x 0) (set la_n 0)"));
    PASS();
}

/* Unordered take: N under a where: on the key of a parted table (#736).
 * The where: filters the rows before the group instead of the group result
 * (the deferred key filter), so the take reaches the group and the
 * first-N pre-pass answers it rather than aggregating every group.
 * Each answer equals the unfused form (the where: materialized first, then
 * grouped). */
static test_result_t test_first_n_take_key_where_parted(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_agg_kw_parted_%lld", wave_pid());
    (void)ray_test_rm_rf(dir);
    ray_t* setup = ray_eval_str(
        "(set kw_i (til 200000)) "
        "(set kw_t (table [k s v] (list (% (* kw_i 7919) 60000) "
        "(as 'SYM (as 'STR (% (* kw_i 31) 5000))) (% kw_i 1000))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    char store_src[512];
    snprintf(store_src, sizeof store_src,
        "(.db.splayed.set \"%s/1/t/\" (take kw_t 100000)) "
        "(.db.splayed.set \"%s/2/t/\" (take kw_t -100000)) "
        "(set kw_p (.db.parted.get \"%s/\" 't))", dir, dir, dir);
    setup = ray_eval_str(store_src);
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    static const struct { const char* q; const char* w; const char* u; } shapes[] = {
        { "(select {from:kw_p where:(!= k 0) by:k c:(count v) sv:(sum v) take:10})",
          "(!= k 0)", "(select {from:kw_w by:k c:(count v) sv:(sum v) take:10})" },
        { "(select {from:kw_p where:(> k 30000) by:k c:(count v) take:25})",
          "(> k 30000)", "(select {from:kw_w by:k c:(count v) take:25})" },
        { "(select {from:kw_p where:(!= s '0) by:s c:(count v) mx:(max v) take:10})",
          "(!= s '0)", "(select {from:kw_w by:s c:(count v) mx:(max v) take:10})" },
    };
    for (size_t q = 0; q < sizeof(shapes) / sizeof(shapes[0]); q++) {
        char buf[256];
        snprintf(buf, sizeof(buf), "(set kw_w (select {from:kw_p where:%s}))", shapes[q].w);
        ray_t* w = ray_eval_str(buf);
        TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "%s: where: alone failed", shapes[q].w);
        ray_release(w);
        ray_t* unfused = ray_eval_str(shapes[q].u);
        agg_route_reset();
        ray_t* got = ray_eval_str(shapes[q].q);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_FMT(unfused && !RAY_IS_ERR(unfused) && got && !RAY_IS_ERR(got),
                        "%s: error", shapes[q].q);
        TEST_ASSERT_FMT(st.first_n == 1, "%s: first-N ran %d times, expected 1",
                        shapes[q].q, (int)st.first_n);
        TEST_ASSERT_FMT(st.key_where_deferred == 0, "%s: key where: deferred", shapes[q].q);
        TEST_ASSERT_FMT(first_n_same_table(unfused, got), "%s: differs from the unfused form",
                        shapes[q].q);
        ray_release(unfused); ray_release(got);
    }
    /* an ordered take sorts every group first: the key filter stays deferred */
    agg_route_reset();
    ray_t* ord = ray_eval_str("(select {from:kw_p where:(!= k 0) by:k c:(count v) desc:k take:3})");
    TEST_ASSERT_EQ_I(agg_route_stats().key_where_deferred, 1);
    TEST_ASSERT_TRUE(ord && !RAY_IS_ERR(ord) && ord->type == RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(ord), 3);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(ray_table_get_col_idx(ord, 0)))[0], 59999);
    ray_release(ord);
    /* and so does a select without a take */
    agg_route_reset();
    ord = ray_eval_str("(select {from:kw_p where:(!= k 0) by:k c:(count v)})");
    TEST_ASSERT_TRUE(ord && !RAY_IS_ERR(ord));
    TEST_ASSERT_EQ_I(agg_route_stats().key_where_deferred, 1);
    ray_release(ord);
    ray_release(ray_eval_str("(set kw_p 0) (set kw_w 0) (set kw_t 0) (set kw_i 0)"));
    (void)ray_test_rm_rf(dir);
    PASS();
}

/* Radix wave knobs of one run: payload bytes per wave (0 = from the heap,
 * < 0 = the unreduced one-pass oracle) and how later waves are fed (0 = by
 * bytes moved, 1 = re-scan, 2 = spill file). */
typedef struct { int64_t bytes; int spill; } wave_knob_t;

/* Run `q` under `knob` and return its result and the route counters of that
 * run; the knobs go back to their defaults. */
static ray_t* wave_run(const char* q, wave_knob_t knob, agg_route_stats_t* st) {
    ray_agg_radix_wave_bytes = knob.bytes;
    ray_agg_radix_spill = knob.spill;
    agg_route_reset();
    ray_t* r = ray_eval_str(q);
    *st = agg_route_stats();
    ray_agg_radix_wave_bytes = 0;
    ray_agg_radix_spill = 0;
    return r;
}

/* The heap's own watermark setting: an explicit one reads back the same
 * from both accessors; the default (0) leaves the budget at the RAM limit. */
static int64_t wave_watermark_setting(void) {
    int64_t wm = ray_heap_anon_watermark();
    return ray_heap_mem_budget() == wm ? wm : 0;
}

/* The group node alone under an armed `desc|asc: count take: N` filter: its
 * output is the kept superset (every group beyond the threshold plus N tied
 * ones, in first-row order) that the select's sort+take then cuts. */
static ray_t* wave_group_kept(ray_t* tbl, wave_knob_t knob, uint8_t desc, int64_t take,
                              agg_route_stats_t* st) {
    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return NULL;
    ray_op_t* a = ray_scan(g, "a");
    uint16_t ops[] = { OP_COUNT };
    ray_op_t* ins[] = { a };
    ray_op_t* keys[] = { a };
    ray_op_t* grp = ray_group(g, keys, 1, ops, ins, 1);
    ray_group_emit_filter_t prev = ray_group_emit_filter_get();
    ray_group_emit_filter_t f = {0};
    f.enabled = 1;
    f.agg_index = 0;
    f.top_count_take = take;
    f.desc = desc;
    ray_group_emit_filter_set(f);
    ray_agg_radix_wave_bytes = knob.bytes;
    ray_agg_radix_spill = knob.spill;
    agg_route_reset();
    ray_t* res = grp ? ray_execute(g, grp) : NULL;
    *st = agg_route_stats();
    ray_agg_radix_wave_bytes = 0;
    ray_agg_radix_spill = 0;
    ray_group_emit_filter_set(prev);
    ray_graph_free(g);
    return res;
}

/* Top-N radix groupings (`desc:|asc: AGG take: N`) reduce every finished
 * partition to its 2N best groups, and under memory pressure scatter the
 * payload in waves of partitions.  Neither may change a byte of the answer:
 * each shape is compared, cell by cell and in row order, with the one-pass
 * unreduced radix (knob < 0), with the reduction alone (default knob, one
 * wave on this box), with forced waves, and with one partition per wave.
 * Counts of 1 and 2 put ~60k groups on the take boundary, so the tie cut
 * (smaller first row first) decides most emitted rows. */
static test_result_t test_radix_topn_waves(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    agg_test_no_wide_dense(true);   /* the keys are a wide sparse range: keep them on the radix route */
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_agg_radix_waves_%lld", wave_pid());
    ray_t* setup = ray_eval_str(
        "(set wv_i (til 250000)) "
        "(set wv_a (% (* wv_i 7919) 190000)) "
        "(set wv_t (table [i a b v w s] (list wv_i wv_a (as 'I32 (% wv_a 1000)) "
        "(as 'I16 (% wv_i 2)) (as 'I16 (% (* wv_i 13) 1900)) "
        "(as 'SYM (as 'STR (% (* wv_i 31) 70000)))))) "
        /* nulls: in both keys (one null-key group of ~2.6k rows) and in w */
        "(set wv_n (update {from: wv_t a: 0Nl b: 0Ni where: (== (% i 97) 0)})) "
        "(set wv_n (update {from: wv_n w: 0Nh where: (== (% i 89) 0)})) "
        /* a few groups over a sparse key: most partitions stay empty */
        "(set wv_e (table [a v] (list (* (% wv_i 40) 1000000007) (% wv_i 7)))) "
        /* just over the parallel threshold: 512 partitions */
        "(set wv_m (take wv_t 70000))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    /* a splayed copy (file-domain SYM column) and a two-partition parted one */
    char store_src[1024];
    snprintf(store_src, sizeof store_src,
        "(.db.splayed.set \"%s/sp/\" wv_t) "
        "(set wv_sp (.db.splayed.get \"%s/sp/\")) "
        "(.db.splayed.set \"%s/pt/1/t/\" (take wv_t 125000)) "
        "(.db.splayed.set \"%s/pt/2/t/\" (take wv_t -125000)) "
        "(set wv_pt (.db.parted.get \"%s/pt/\" 't))",
        dir, dir, dir, dir, dir);
    setup = ray_eval_str(store_src);
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    ray_agg_tablestack = false;   /* the empty-partition shape is low-cardinality */
    /* reduced: the emit filter is armed and the partitions shrink (an avg
     * ordering arms no filter: the full result is sorted and cut, as before;
     * forty groups never fill a partition past 2N) */
    enum { FULL, NATIVE, REDUCED };
    static const struct { const char* q; bool radix; int mode; int64_t rows; } shapes[] = {
        { "(select {from:wv_t by:[a b] c:(count b) sr:(sum v) ar:(avg w) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_t by:[a b] c:(count b) asc:c take:7})", true, REDUCED, 7 },
        { "(select {from:wv_t by:[a b] sr:(sum v) c:(count b) desc:sr take:25})", true, REDUCED, 25 },
        { "(select {from:wv_t by:[a b] ar:(avg w) c:(count b) desc:ar take:10})", true, FULL, 10 },
        { "(select {from:wv_t by:[a b] mx:(max w) asc:mx take:10})", true, REDUCED, 10 },
        { "(select {from:wv_t by:[a b] c:(count b) sr:(sum v) where:(< w 1500) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_n by:[a b] c:(count b) sr:(sum v) ar:(avg w) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_n by:[a b] mn:(min w) c:(count b) asc:mn take:10})", true, REDUCED, 10 },
        { "(select {from:wv_t by:[a s] c:(count a) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_sp by:[a s] c:(count a) sr:(sum v) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_sp by:{s: s a: a} c:(count a) desc:c take:10})", true, REDUCED, 10 },
        { "(select {from:wv_e by:a c:(count v) sv:(sum v) desc:sv take:3})", true, NATIVE, 3 },
        { "(select {from:wv_m by:[a b] c:(count b) sr:(sum v) desc:c take:10})", true, REDUCED, 10 },
        /* parted: too many groups per partition for the per-partition
         * merge, so the concatenated rows group on the radix route */
        { "(select {from:wv_pt by:[a b] c:(count b) sr:(sum v) ar:(avg w) desc:c take:10})", true, REDUCED, 10 },
    };
    const wave_knob_t oracle = { -1, 0 };
    const wave_knob_t knobs[] = { { 0, 0 }, { (int64_t)1 << 40, 0 }, { 1500000, 1 }, { 1500000, 2 } };
    for (size_t c = 0; c < sizeof(shapes) / sizeof(shapes[0]); c++) {
        agg_route_stats_t base_st;
        ray_t* base = wave_run(shapes[c].q, oracle, &base_st);
        TEST_ASSERT_NOT_NULL(base); TEST_ASSERT_FALSE(RAY_IS_ERR(base));
        TEST_ASSERT_FMT(ray_table_nrows(base) == shapes[c].rows, "case %zu rows", c);
        TEST_ASSERT_FMT(base_st.radix_compacted == 0 && base_st.radix_waves <= 1,
                        "case %zu oracle reduced", c);
        if (shapes[c].radix)
            TEST_ASSERT_FMT(base_st.routes[AGG_ROUTE_V2_RADIX] == 1, "case %zu not radix", c);
        if (c == 13) TEST_ASSERT_EQ_I(base_st.routes[AGG_ROUTE_PARTED], 1);
        for (size_t k = 0; k < sizeof(knobs) / sizeof(knobs[0]); k++) {
            agg_route_stats_t st;
            ray_t* r = wave_run(shapes[c].q, knobs[k], &st);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(first_n_same_table(base, r), "case %zu knob %zu differs", c, k);
            /* the group emit itself keeps the same superset: every group
             * beyond the threshold and N tied ones */
            TEST_ASSERT_FMT(st.topn_kept == base_st.topn_kept, "case %zu knob %zu kept %lld, oracle %lld",
                            c, k, (long long)st.topn_kept, (long long)base_st.topn_kept);
            for (int64_t col = 0; col < ray_table_ncols(r); col++)
                TEST_ASSERT_FMT((ray_table_get_col_idx(r, col)->attrs & RAY_ATTR_HAS_NULLS) ==
                                (ray_table_get_col_idx(base, col)->attrs & RAY_ATTR_HAS_NULLS),
                                "case %zu knob %zu column %lld nulls flag", c, k, (long long)col);
            if (shapes[c].radix)
                TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 1, "case %zu knob %zu route", c, k);
            TEST_ASSERT_FMT(st.topn_native == (shapes[c].mode != FULL),
                            "case %zu knob %zu native %d", c, k, (int)st.topn_native);
            if (shapes[c].mode == FULL) {
                TEST_ASSERT_FMT(st.radix_compacted == 0 && st.radix_waves <= 1,
                                "case %zu knob %zu reduced an unfiltered run", c, k);
            } else {
                /* the waves follow the knob: one at the default (this box
                 * has the room) and past any payload, several below it */
                if (k <= 1) TEST_ASSERT_FMT(st.radix_waves == 1, "case %zu knob %zu waves %u", c, k, st.radix_waves);
                else TEST_ASSERT_FMT(st.radix_waves > 1, "case %zu knob %zu waves %u", c, k, st.radix_waves);
                if (shapes[c].mode == REDUCED)
                    TEST_ASSERT_FMT(st.radix_compacted > 0, "case %zu knob %zu not reduced", c, k);
                else
                    TEST_ASSERT_EQ_I(st.radix_compacted, 0);
                /* the forced file holds every later wave's records */
                TEST_ASSERT_FMT((st.radix_spill_bytes > 0) == (knobs[k].spill == 2),
                                "case %zu knob %zu spilled %llu", c, k,
                                (unsigned long long)st.radix_spill_bytes);
            }
            ray_release(r);
        }
        ray_release(base);
    }
    ray_agg_tablestack = true;
    /* one partition per wave: as many waves as partitions, same answer */
    {
        agg_route_stats_t st;
        ray_t* base = wave_run(shapes[12].q, oracle, &st);
        ray_t* r = wave_run(shapes[12].q, (wave_knob_t){ 1, 1 }, &st);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(st.radix_waves, 512);
        TEST_ASSERT_TRUE(first_n_same_table(base, r));
        ray_release(r); ray_release(base);
    }
    /* The production plan (default knobs) under real watermarks.  Shape 0
     * scatters 250k records of 32 bytes: 8 MB of payload.  Below the
     * committed memory the plan still cuts at most 64 waves; with 12 MB of
     * room one wave holds the whole payload (the in-flight tables and the
     * candidates need about 1 MB, not half the room); with 5 MB it splits.
     * In-memory input never spills; the splayed copy's file-backed columns
     * make the spill file move fewer bytes than 64 re-scans. */
    {
        int64_t saved = wave_watermark_setting();
        /* kb > 0 fixes the wave size (the room then only bounds the spill
         * buffers: at most an eighth of it); sp is the spill knob. */
        static const struct { int q; int64_t room; uint32_t lo, hi; bool spill; int64_t kb; int sp; } plans[] = {
            { 0, -1, 2, 64, false, 0, 0 },
            { 0, 12 << 20, 1, 1, false, 0, 0 },
            { 0, 5 << 20, 2, 8, false, 0, 0 },
            { 0, 8200000, 2, 8, false, 0, 0 },
            /* file-backed, past the watermark: no room for buffers, re-scan */
            { 9, -1, 2, 64, false, 0, 0 },
            { 9, 6 << 20, 2, 2, false, 0, 0 },
            { 9, 5000000, 2, 2, false, 0, 0 },
            /* the cost rule: many waves spill, few re-scan */
            { 9, 64 << 20, 5, 64, true, 300000, 0 },
            { 9, 64 << 20, 2, 4, false, 3000000, 0 },
            /* a forced spill whose buffers (>= 64 KB per worker and wave)
             * do not fit an eighth of a 512 KB room is refused: re-scan */
            { 9, 512 << 10, 5, 64, false, 300000, 2 },
        };
        for (size_t i = 0; i < sizeof(plans) / sizeof(plans[0]); i++) {
            agg_route_stats_t bst, st;
            ray_t* base = wave_run(shapes[plans[i].q].q, oracle, &bst);
            TEST_ASSERT_NOT_NULL(base); TEST_ASSERT_FALSE(RAY_IS_ERR(base));
            ray_heap_set_anon_watermark(plans[i].room < 0 ? 1
                                        : ray_heap_anon_committed() + plans[i].room);
            ray_t* r = wave_run(shapes[plans[i].q].q, (wave_knob_t){ plans[i].kb, plans[i].sp }, &st);
            ray_heap_set_anon_watermark(saved);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(st.radix_waves >= plans[i].lo && st.radix_waves <= plans[i].hi,
                            "plan %zu waves %u", i, st.radix_waves);
            TEST_ASSERT_FMT((st.radix_spill_bytes > 0) == plans[i].spill,
                            "plan %zu spilled %llu", i, (unsigned long long)st.radix_spill_bytes);
            if (plans[i].spill)
                TEST_ASSERT_FMT(st.radix_spill_buf > 0 && (int64_t)st.radix_spill_buf <= plans[i].room / 8,
                                "plan %zu buffers %llu of %lld", i,
                                (unsigned long long)st.radix_spill_buf, (long long)plans[i].room / 8);
            else
                TEST_ASSERT_FMT(st.radix_spill_buf == 0, "plan %zu buffers %llu", i,
                                (unsigned long long)st.radix_spill_buf);
            TEST_ASSERT_FMT(first_n_same_table(base, r), "plan %zu differs", i);
            ray_release(r); ray_release(base);
        }
    }
#if !defined(_WIN32)
    /* No spill file to be had (a missing spill directory): the forced spill
     * falls back to re-scanning every wave, same answer. */
    {
        const char* prev = getenv("RAY_HEAP_SWAP");
        char keep[512] = "";
        if (prev) snprintf(keep, sizeof keep, "%s", prev);
        setenv("RAY_HEAP_SWAP", "/nonexistent/rf_agg_radix_waves/", 1);
        agg_route_stats_t bst, st;
        ray_t* base = wave_run(shapes[0].q, oracle, &bst);
        ray_t* r = wave_run(shapes[0].q, knobs[3], &st);
        if (prev) setenv("RAY_HEAP_SWAP", keep, 1); else unsetenv("RAY_HEAP_SWAP");
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_TRUE(st.radix_waves > 1);
        TEST_ASSERT_EQ_I(st.radix_spill_bytes, 0);
        TEST_ASSERT_TRUE(first_n_same_table(base, r));
        ray_release(r); ray_release(base);
    }
    /* The spill file fails after it was opened (every write, or every
     * read-back): the waves not yet served are re-scanned from the restored
     * cursors, same answer as the one-pass oracle.  The process holds the same
     * number of open descriptors after all of the runs, cancelled ones
     * included (the file is unlinked at open, so a leaked descriptor is the
     * only trace a leaked spill file leaves). */
    {
        const char* prev = getenv("RAY_HEAP_SWAP");
        char keep[512] = "";
        if (prev) snprintf(keep, sizeof keep, "%s", prev);
        setenv("RAY_HEAP_SWAP", dir, 1);
        agg_route_stats_t bst, st;
#if defined(__linux__)
        ray_release(wave_run(shapes[0].q, oracle, &bst));   /* lazy descriptors opened */
        int fds_before = wave_open_fds();
#endif
        for (int fault = 3; fault <= 4; fault++) {
            for (int q = 0; q <= 9; q += 9) {
                ray_t* base = wave_run(shapes[q].q, oracle, &bst);
                ray_t* r = wave_run(shapes[q].q, (wave_knob_t){ 1500000, fault }, &st);
                TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
                TEST_ASSERT_FMT(st.radix_waves > 1, "fault %d shape %d waves %u", fault, q, st.radix_waves);
                TEST_ASSERT_FMT(st.radix_spill_bytes > 0, "fault %d shape %d: spill never entered", fault, q);
                TEST_ASSERT_FMT(first_n_same_table(base, r), "fault %d shape %d differs", fault, q);
                ray_release(r); ray_release(base);
            }
        }
        /* cancelled during the read-back, and in a later wave's reduction */
        for (int fault = 5; fault <= 6; fault++) {
            ray_t* r = wave_run(shapes[0].q, (wave_knob_t){ 1500000, fault }, &st);
            atomic_store_explicit(&ray_pool_get()->cancelled, 0, memory_order_relaxed);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_TRUE(RAY_IS_ERR(r));
            TEST_ASSERT_STR_EQ(ray_err_code(r), "cancel");
            ray_error_free(r);
        }
        ray_t* ok = wave_run(shapes[0].q, oracle, &bst);   /* the pool is usable again */
        TEST_ASSERT_NOT_NULL(ok); TEST_ASSERT_FALSE(RAY_IS_ERR(ok));
        ray_release(ok);
#if defined(__linux__)
        int fds_after = wave_open_fds();
#endif
        if (prev) setenv("RAY_HEAP_SWAP", keep, 1); else unsetenv("RAY_HEAP_SWAP");
#if defined(__linux__)
        TEST_ASSERT_FMT(fds_after == fds_before, "open fds %d before, %d after", fds_before, fds_after);
#endif
    }
#endif
    /* A buffered aggregate beside the ordering count: its per-group states
     * own memory (destroy hook), so no partition may be cut — the shape
     * leaves the radix route for the shared index today; either way it is
     * never reduced and answers as the oracle does. */
    {
        const char* q = "(select {from:wv_t by:[a b] m:(med w) c:(count b) desc:c take:10})";
        agg_route_stats_t bst, st;
        ray_t* base = wave_run(q, oracle, &bst);
        ray_t* r = wave_run(q, knobs[3], &st);
        TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(st.radix_compacted, 0);
        TEST_ASSERT_TRUE(st.radix_waves <= 1);
        TEST_ASSERT_TRUE(first_n_same_table(base, r));
        ray_release(r); ray_release(base);
    }
    /* The kept superset itself, on keys that all hash to radix partition 0
     * of 512: nine of count 3 (beyond the threshold 2) and ten of count 2
     * whose first rows are the earliest of all the tied groups, so the
     * superset is those 19 groups.  Partition 0 holds them plus its share of
     * the later count-2 filler, so its 2N = 20 survivors must be exactly the
     * nine strict groups and all ten early ties; anything less (a cut at N)
     * would keep later ties from other partitions instead. */
    setup = ray_eval_str(
        "(set adv_p [1000068 1000212 1001329 1001673 1002214 1002415 1003521 1003768 1004324 "
        "1004465 1006438 1007204 1007594 1007644 1008544 1008966 1009034 1009730 1010993]) "
        "(set adv_a (concat (concat (at adv_p (+ 9 (% (til 20) 10))) (at adv_p (% (til 27) 9))) "
        "(+ 2000000 (div (til 69953) 2)))) "
        "(set wv_adv (table [a v] (list adv_a (til 70000))))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    {
        ray_t* adv = ray_eval_str("wv_adv");
        TEST_ASSERT_NOT_NULL(adv); TEST_ASSERT_FALSE(RAY_IS_ERR(adv));
        agg_route_stats_t st;
        ray_t* base = wave_group_kept(adv, oracle, 1, 10, &st);
        TEST_ASSERT_NOT_NULL(base); TEST_ASSERT_FALSE(RAY_IS_ERR(base));
        TEST_ASSERT_EQ_I(st.routes[AGG_ROUTE_V2_RADIX], 1);
        TEST_ASSERT_TRUE(st.topn_native);
        TEST_ASSERT_EQ_I(ray_table_nrows(base), 19);
        const int64_t* bk = (const int64_t*)ray_data(ray_table_get_col_idx(base, 0));
        const int64_t* bc = (const int64_t*)ray_data(ray_table_get_col_idx(base, 1));
        static const int64_t adv_p[19] = { 1000068, 1000212, 1001329, 1001673, 1002214,
            1002415, 1003521, 1003768, 1004324, 1004465, 1006438, 1007204, 1007594,
            1007644, 1008544, 1008966, 1009034, 1009730, 1010993 };
        for (int i = 0; i < 19; i++) {   /* first-row order: the ties, then the strict */
            TEST_ASSERT_EQ_I(bk[i], adv_p[i < 10 ? 9 + i : i - 10]);
            TEST_ASSERT_EQ_I(bc[i], i < 10 ? 2 : 3);
        }
        for (size_t k = 0; k < sizeof(knobs) / sizeof(knobs[0]); k++) {
            ray_t* r = wave_group_kept(adv, knobs[k], 1, 10, &st);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_TRUE(st.radix_compacted > 0);
            TEST_ASSERT_FMT(first_n_same_table(base, r), "superset knob %zu differs", k);
            ray_release(r);
        }
        ray_release(base);
        /* asc: the last filler key (one row) lies beyond the threshold 2,
         * and the ten early partition-0 pairs are the first tied groups */
        base = wave_group_kept(adv, oracle, 0, 10, &st);
        TEST_ASSERT_NOT_NULL(base); TEST_ASSERT_FALSE(RAY_IS_ERR(base));
        TEST_ASSERT_EQ_I(ray_table_nrows(base), 11);
        for (size_t k = 0; k < sizeof(knobs) / sizeof(knobs[0]); k++) {
            ray_t* r = wave_group_kept(adv, knobs[k], 0, 10, &st);
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(first_n_same_table(base, r), "asc superset knob %zu differs", k);
            ray_release(r);
        }
        ray_release(base);
        ray_release(adv);
    }
    /* independent oracle: the full grouping, sorted and cut the same way */
    ray_t* check = ray_eval_str(
        "(all (== (at (select {from:wv_t by:[a b] c:(count b) desc:c take:10}) 'c) "
        "(take (at (xdesc (select {from:wv_t by:[a b] c:(count b)}) 'c) 'c) 10)))");
    TEST_ASSERT_NOT_NULL(check); TEST_ASSERT_FALSE(RAY_IS_ERR(check));
    TEST_ASSERT_EQ_I(check->i64, 1);
    ray_release(check);
    char cleanup[256];
    snprintf(cleanup, sizeof cleanup,
             "(set wv_sp 0) (set wv_pt 0) (.sys.exec \"rm -rf %s\")", dir);
    ray_release(ray_eval_str(cleanup));
    ray_release(ray_eval_str("(set wv_i 0) (set wv_a 0) (set wv_t 0) (set wv_n 0) (set wv_e 0) (set wv_m 0) "
                             "(set adv_p 0) (set adv_a 0) (set wv_adv 0)"));
    agg_test_no_wide_dense(false);
    PASS();
}

/* Bytes the range reads of generation-2 column `name` of table `tname`
 * decoded so far (0 when the column is not encoded). */
static uint64_t wave_g2_decoded(const char* tname, const char* name) {
    ray_t* t = ray_eval_str(tname);
    if (!t || RAY_IS_ERR(t)) { if (t) ray_error_free(t); return 0; }
    ray_t* ec = ray_table_get_col_enc(t, ray_sym_intern(name, strlen(name)));
    ray_enccol_t* e = ec ? ray_enccol_of(ec) : NULL;
    uint64_t r = e && e->kind == RAY_ENCCOL_SINGLE ? atomic_load(&e->decoded_bytes) : 0;
    ray_release(t);
    return r;
}

/* The waved and spilled radix top-N over a generation-2 (compressed) table:
 * its columns are read by range, every wave re-reading them through the
 * cursors (re-scan), or one scatter writing the later waves to the spill
 * file.  Each shape answers, cell by cell and in row order, as the one-pass
 * unreduced radix over the same table and over its generation-0 copy; the
 * waved runs take the two passes (the fused pass's chunk-major payload does
 * not split), and the key column's range reads decode it once more per
 * re-scanned wave. */
static test_result_t test_radix_topn_waves_gen2(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_agg_radix_waves_g2_%lld", wave_pid());
    char src[1024];
    snprintf(src, sizeof src,
        "(set wg_i (til 250000)) "
        "(set wg_a (%% (* wg_i 7919) 190000)) "
        "(set wg_t (table [a b v w s] (list wg_a (as 'I32 (%% wg_a 1000)) "
        "(as 'I16 (%% wg_i 2)) (as 'I16 (%% (* wg_i 13) 1900)) "
        "(as 'SYM (as 'STR (%% (* wg_i 31) 70000)))))) "
        "(.db.splayed.set \"%s/g0/\" wg_t {compress: false}) "
        "(.db.splayed.set \"%s/g2/\" wg_t {compress: true}) "
        "(set wg_0 (.db.splayed.get \"%s/g0/\")) "
        "(set wg_2 (.db.splayed.get \"%s/g2/\"))",
        dir, dir, dir, dir);
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup)); ray_release(setup);
    {
        ray_t* t2 = ray_eval_str("wg_2");
        TEST_ASSERT_NOT_NULL(t2); TEST_ASSERT_FALSE(RAY_IS_ERR(t2));
        TEST_ASSERT_TRUE(ray_table_get_col_enc(t2, ray_sym_intern("a", 1)) != NULL);
        ray_release(t2);
    }
    ray_agg_tablestack = false;
    static const char* const shapes[] = {
        "(select {from:%s by:[a b] c:(count b) sr:(sum v) desc:c take:10})",
        "(select {from:%s by:[a b] mx:(max w) asc:mx take:10})",
        "(select {from:%s by:[a s] c:(count a) sr:(sum v) desc:c take:10})",
        "(select {from:%s by:[a b] c:(count b) sr:(sum v) where:(< w 1500) desc:c take:10})",
    };
    const wave_knob_t oracle = { -1, 0 };
    const wave_knob_t knobs[] = { { 0, 0 }, { 1500000, 1 }, { 1500000, 2 } };
    for (size_t c = 0; c < sizeof(shapes) / sizeof(shapes[0]); c++) {
        char q0[256], q2[256];
        snprintf(q0, sizeof q0, shapes[c], "wg_0");
        snprintf(q2, sizeof q2, shapes[c], "wg_2");
        agg_route_stats_t st0, st2;
        ray_t* base0 = wave_run(q0, oracle, &st0);
        ray_t* base2 = wave_run(q2, oracle, &st2);
        TEST_ASSERT_NOT_NULL(base0); TEST_ASSERT_FALSE(RAY_IS_ERR(base0));
        TEST_ASSERT_NOT_NULL(base2); TEST_ASSERT_FALSE(RAY_IS_ERR(base2));
        TEST_ASSERT_FMT(st2.routes[AGG_ROUTE_V2_RADIX] == 1, "case %zu gen2 oracle not radix", c);
        TEST_ASSERT_FMT(st2.radix_compacted == 0 && st2.radix_waves <= 1, "case %zu oracle reduced", c);
        TEST_ASSERT_FMT(first_n_same_table(base0, base2), "case %zu gen2 oracle differs from gen0", c);
        for (size_t k = 0; k < sizeof(knobs) / sizeof(knobs[0]); k++) {
            agg_route_stats_t st;
            uint64_t a0 = wave_g2_decoded("wg_2", "a");
            ray_t* r = wave_run(q2, knobs[k], &st);
            uint64_t da = wave_g2_decoded("wg_2", "a") - a0;
            TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_FMT(st.routes[AGG_ROUTE_V2_RADIX] == 1, "case %zu knob %zu route", c, k);
            TEST_ASSERT_FMT(first_n_same_table(base2, r), "case %zu knob %zu differs", c, k);
            TEST_ASSERT_FMT(st.topn_kept == st2.topn_kept, "case %zu knob %zu kept %lld, oracle %lld",
                            c, k, (long long)st.topn_kept, (long long)st2.topn_kept);
            TEST_ASSERT_FMT(st.radix_compacted > 0, "case %zu knob %zu not reduced", c, k);
            if (k == 0) {
                TEST_ASSERT_FMT(st.radix_waves == 1, "case %zu default waves %u", c, st.radix_waves);
                ray_release(r);
                continue;
            }
            TEST_ASSERT_FMT(st.radix_waves > 1, "case %zu knob %zu waves %u", c, k, st.radix_waves);
            TEST_ASSERT_FMT(st.radix_phase1 == AGG_RADIX_P1_TWO_PASS,
                            "case %zu knob %zu phase 1 %u", c, k, (unsigned)st.radix_phase1);
            TEST_ASSERT_FMT((st.radix_spill_bytes > 0) == (knobs[k].spill == 2),
                            "case %zu knob %zu spilled %llu", c, k,
                            (unsigned long long)st.radix_spill_bytes);
            /* key a (8-byte I64, 250k rows) read by range: the count pass,
             * then one scatter per wave (re-scan) or one in all (spill) */
            uint64_t full = 250000u * 8u;
            uint64_t want = knobs[k].spill == 2 ? 2 * full : (uint64_t)(1 + st.radix_waves) * full;
            TEST_ASSERT_FMT(da >= want, "case %zu knob %zu decoded %llu of a, want %llu", c, k,
                            (unsigned long long)da, (unsigned long long)want);
            ray_release(r);
        }
        ray_release(base0); ray_release(base2);
    }
    ray_agg_tablestack = true;
    char cleanup[256];
    snprintf(cleanup, sizeof cleanup,
             "(set wg_0 0) (set wg_2 0) (set wg_t 0) (set wg_i 0) (set wg_a 0) (.sys.exec \"rm -rf %s\")", dir);
    ray_release(ray_eval_str(cleanup));
    PASS();
}

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/resource.h>

/* --------------------------------------------------------------------------
 * Selects over a mapped table whose pages were evicted: the scan read-ahead
 * registers the columns (select level, zone gate from the filter) and the
 * grouping kernels report their rows, so every route below reads ahead.
 * Results must equal the same selects over the in-memory table.
 * -------------------------------------------------------------------------- */
#define PFS_ROOT "/tmp/rayforce_test_pf_select"
#define PFS_DIR  PFS_ROOT "/t/"

static bool pfs_evict(void) {
    DIR* d = opendir(ray_test_tmp(PFS_DIR));
    if (!d) return false;
    bool ok = true;
    char path[1024];
    for (struct dirent* e; (e = readdir(d)); ) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        TEST_PATHF(path, "%s%s", ray_test_tmp(PFS_DIR), e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        if (fdatasync(fd) != 0 || posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) != 0) ok = false;
        close(fd);
    }
    closedir(d);
    return ok;
}

static bool pfs_col_resident(const char* name) {
    ray_t* m = ray_eval_str("pfs_m");
    if (!m || RAY_IS_ERR(m)) { if (m) ray_error_free(m); return true; }
    ray_t* col = ray_table_get_col(m, ray_sym_intern(name, strlen(name)));
    bool res = !col || col->mmod != 1 ||
               ray_vm_resident(ray_data(col), (size_t)col->len * ray_sym_elem_size(col->type, col->attrs));
    ray_release(m);
    return res;
}

/* #3154: sharing the kept length across columns must not turn a mapped
 * zone-pruned predicate into a full scan, even for an almost-full result. */
static test_result_t test_select_mapped_kept_counts(void) {
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(.db.splayed.set \"" PFS_DIR "\" (table [x y] (list (til 1000000) (til 1000000))))"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    if (!pfs_evict() || pfs_col_resident("x") || pfs_col_resident("y")) {
        (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
        SKIP("page cache eviction has no effect here");
    }
    static const char* queries[] = {
        "(select {r:(if (== (count x) 0) 7 [1 2 3]) q:(count y) from:pfs_m where:(> x 2000000)})",
        "(select {r:(if (> (count x) 0) 7 [1 2 3]) q:(count y) from:pfs_m where:(!= x 2)})",
    };
    for (int i = 0; i < 2; i++) {
        uint64_t before = ray_query_test_count_fast();
        r = ray_eval_str(queries[i]);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(ray_query_test_count_fast() - before, 1);
        ray_t* a = ray_table_get_col(r, ray_sym_intern("r", 1));
        ray_t* b = ray_table_get_col(r, ray_sym_intern("q", 1));
        TEST_ASSERT_TRUE(a && a->type == RAY_I64 && a->len == 1);
        TEST_ASSERT_TRUE(b && b->type == RAY_I64 && b->len == 1);
        TEST_ASSERT_EQ_I(*(int64_t*)ray_data(a), 7);
        TEST_ASSERT_EQ_I(*(int64_t*)ray_data(b), i ? 999999 : 0);
        ray_release(r);
        TEST_ASSERT_FMT(!pfs_col_resident("x"), "case %d: read whole predicate", i);
        TEST_ASSERT_FMT(!pfs_col_resident("y"), "case %d: read whole counted column", i);
    }
    ray_release(ray_eval_str("(set pfs_m 0)"));
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    PASS();
}

static test_result_t test_select_read_ahead_mapped(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(set pfs_i (til 400000))"
        "(set pfs_t (table [k d g u v] (list (div pfs_i 1000) (+ 2013.07.01 (div pfs_i 50000))"
        " (as 'I16 (% pfs_i 50)) (% (* pfs_i 7919) 1000003) (as 'I32 (% pfs_i 977)))))"
        "(.db.splayed.set \"" PFS_DIR "\" pfs_t)"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    if (!pfs_evict() || pfs_col_resident("u")) {
        (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
        SKIP("page cache eviction has no effect here");
    }

    /* X is the table: the mapped one first, then the in-memory oracle. */
    static const struct { const char* q; agg_route_t route; } cases[] = {
        { "(select {from:X by:g c:(count v) s:(sum v) where:(and (== k 123) (within d [2013.07.03 2013.07.05])) asc:g})", AGG_ROUTE_NONE },
        { "(select {from:X c:(count v) s:(sum u) where:(> k 390)})", AGG_ROUTE_NONE },
        { "(select {from:X by:g s:(sum v) asc:g})", AGG_ROUTE_V2_DENSE },
        { "(select {from:(select {from:X by:u c:(count v)}) n:(count c) s:(sum c)})", AGG_ROUTE_V2_RADIX },
        { "(select {from:X by:g n:(count (distinct u)) asc:g})", AGG_ROUTE_NONE },
        { "(select {from:X by:[u g] c:(count v) take:3})", AGG_ROUTE_NONE },
        { "(select {from:X s:(sum (+ u v)) where:(> v 5)})", AGG_ROUTE_NONE },
        { "(select {from:X where:(> v 970) asc:u take:5})", AGG_ROUTE_NONE },
    };
    agg_test_no_wide_dense(true);   /* case 3 is the radix route on a mapped key */
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        char qm[512], qt[512];
        const char* x = strstr(cases[c].q, "X");
        snprintf(qm, sizeof qm, "%.*spfs_m%s", (int)(x - cases[c].q), cases[c].q, x + 1);
        snprintf(qt, sizeof qt, "%.*spfs_t%s", (int)(x - cases[c].q), cases[c].q, x + 1);
        TEST_ASSERT_TRUE(pfs_evict());
        agg_route_reset();
        ray_t* got = ray_eval_str(qm);
        agg_route_stats_t stats = agg_route_stats();
        ray_t* want = ray_eval_str(qt);
        bool ok = got && !RAY_IS_ERR(got) && want && !RAY_IS_ERR(want);
        if (ok) {
            ray_t* fg = ray_fmt(got, 0);
            ray_t* fw = ray_fmt(want, 0);
            ok = fg && fw && ray_str_len(fg) == ray_str_len(fw) &&
                 memcmp(ray_str_ptr(fg), ray_str_ptr(fw), ray_str_len(fw)) == 0;
            if (fg) ray_release(fg);
            if (fw) ray_release(fw);
        }
        if (got) { if (RAY_IS_ERR(got)) ray_error_free(got); else ray_release(got); }
        if (want) { if (RAY_IS_ERR(want)) ray_error_free(want); else ray_release(want); }
        TEST_ASSERT_FMT(ok, "case %zu: mapped result differs from the in-memory one", c);
        if (cases[c].route != AGG_ROUTE_NONE)
            TEST_ASSERT_FMT(stats.routes[cases[c].route] >= 1,
                            "case %zu: expected route %d", c, (int)cases[c].route);
    }
    agg_test_no_wide_dense(false);
    r = ray_eval_str("(set pfs_m 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    PASS();
}

/* A filter the zone indexes say nothing about (an expression) may keep a
 * handful of rows.  The columns read only after it are then requested for
 * the pages those rows fall on, not whole — judged on the final selection
 * of an `and`, not its first conjunct; when it keeps most rows they are
 * read whole.  Results match the in-memory table either way. */
static test_result_t test_select_read_ahead_sparse_filter(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(set pfs_i (til 400000))"
        "(set pfs_t (table [u w s] (list (% (* pfs_i 7919) 1000003) (* pfs_i 3)"
        " (as 'SYM (map (fn [k] (format \"s%\" (% k 10000))) pfs_i)))))"
        "(.db.splayed.set \"" PFS_DIR "\" pfs_t)"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    if (!pfs_evict() || pfs_col_resident("w")) {
        (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
        SKIP("page cache eviction has no effect here");
    }
    static const struct { const char* q; bool whole; } cases[] = {
        { "(select {from:X s:(sum w) c:(count w) where:(== (% u 100000) 42)})", false },
        /* an `and` runs as a chain of filters, the cheap dense one first */
        { "(select {from:X s:(sum w) c:(count w) where:(and (like s \"s1234\") (!= s \"s1\"))})", false },
        { "(select {from:X s:(sum w) c:(count w) where:(> (% u 10) 2)})", true },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        char qm[256], qt[256];
        const char* x = strstr(cases[c].q, "X");
        snprintf(qm, sizeof qm, "%.*spfs_m%s", (int)(x - cases[c].q), cases[c].q, x + 1);
        snprintf(qt, sizeof qt, "%.*spfs_t%s", (int)(x - cases[c].q), cases[c].q, x + 1);
        TEST_ASSERT_TRUE(pfs_evict());
        ray_t* got = ray_eval_str(qm);
        bool resident = pfs_col_resident("w");
        ray_t* want = ray_eval_str(qt);
        bool ok = got && !RAY_IS_ERR(got) && want && !RAY_IS_ERR(want);
        if (ok) {
            ray_t* fg = ray_fmt(got, 0);
            ray_t* fw = ray_fmt(want, 0);
            ok = fg && fw && ray_str_len(fg) == ray_str_len(fw) &&
                 memcmp(ray_str_ptr(fg), ray_str_ptr(fw), ray_str_len(fw)) == 0;
            if (fg) ray_release(fg);
            if (fw) ray_release(fw);
        }
        if (got) { if (RAY_IS_ERR(got)) ray_error_free(got); else ray_release(got); }
        if (want) { if (RAY_IS_ERR(want)) ray_error_free(want); else ray_release(want); }
        TEST_ASSERT_FMT(ok, "case %zu: mapped result differs from the in-memory one", c);
        TEST_ASSERT_FMT(resident == cases[c].whole,
                        "case %zu: column w %s after the query", c,
                        resident ? "read whole" : "not read whole");
    }
    r = ray_eval_str("(set pfs_m 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    PASS();
}

/* Ask-ahead of the aggregation and top-k paths over an evicted generation-2
 * table: the gathers and samplers of a grouped query, and the output gather
 * of a top-k, each add to the bytes asked for (ray_vm_willneed_bytes).  The
 * results do not change with the asks, so only this I/O-side count pins
 * them.  Each query runs against the mapped table and the in-memory one and
 * must return the same rows. */
static ray_err_t pfs_write_gen2(const char* dir, ray_t* tbl) {
    if (ray_test_mkdir_p(dir) != 0) return RAY_ERR_IO;
    int64_t nc = ray_table_ncols(tbl);
    ray_t* names = ray_vec_new(RAY_STR, nc);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* nm = ray_sym_str(ray_table_col_name(tbl, c));
        char p[512]; snprintf(p, sizeof p, "%s/%.*s", dir, (int)ray_str_len(nm), ray_str_ptr(nm));
        ray_err_t e = ray_col_save_gen(ray_table_get_col_idx(tbl, c), p, 2);
        if (e != RAY_OK) { ray_release(names); return e; }
        names = ray_str_vec_append(names, ray_str_ptr(nm), ray_str_len(nm));
    }
    char p[512]; snprintf(p, sizeof p, "%s/.d", dir);
    ray_err_t e = ray_col_save(names, p);
    ray_release(names);
    return e;
}

static bool pfs_ask_ahead_case(const char* q, uint64_t* asked) {
    char qm[512], qt[512];
    const char* x = strstr(q, "X");
    snprintf(qm, sizeof qm, "%.*spfs_m%s", (int)(x - q), q, x + 1);
    snprintf(qt, sizeof qt, "%.*spfs_t%s", (int)(x - q), q, x + 1);
    /* a fresh load: a column an earlier query decoded stays cached */
    ray_t* ld = ray_eval_str(ray_test_tmp("(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    if (!ld || RAY_IS_ERR(ld)) return false;
    ray_release(ld);
    if (!pfs_evict()) return false;
    uint64_t b0 = ray_vm_willneed_bytes();
    ray_t* got = ray_eval_str(qm);
    *asked = ray_vm_willneed_bytes() - b0;
    ray_t* want = ray_eval_str(qt);
    bool ok = got && !RAY_IS_ERR(got) && want && !RAY_IS_ERR(want);
    if (ok) {
        ray_t* fg = ray_fmt(got, 0);
        ray_t* fw = ray_fmt(want, 0);
        ok = fg && fw && ray_str_len(fg) == ray_str_len(fw) &&
             memcmp(ray_str_ptr(fg), ray_str_ptr(fw), ray_str_len(fw)) == 0;
        if (fg) ray_release(fg);
        if (fw) ray_release(fw);
    }
    if (got) { if (RAY_IS_ERR(got)) ray_error_free(got); else ray_release(got); }
    if (want) { if (RAY_IS_ERR(want)) ray_error_free(want); else ray_release(want); }
    return ok;
}

static test_result_t test_agg_topk_ask_ahead(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    enum { N = 2097152 };
    ray_t* r = ray_eval_str(
        "(set pfs_i (til 2097152))"
        "(set pfs_t (table [k x y] (list (% pfs_i 4001) (% (* pfs_i 7919) 2000003) (% (* pfs_i 104729) 1000003))))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_t* t = ray_eval_str("pfs_t");
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(pfs_write_gen2(ray_test_tmp(PFS_DIR), t), RAY_OK);
    ray_release(t);
    r = ray_eval_str(ray_test_tmp("(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_t* m = ray_eval_str("pfs_m");
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    ray_t* xc = ray_table_get_col_enc(m, ray_sym_intern("x", 1));
    TEST_ASSERT_TRUE(xc && xc->type == RAY_ENCCOL);
    ray_enccol_t* xe = ray_enccol_of(xc);
    TEST_ASSERT_NOT_NULL(xe);
    bool cold = pfs_evict() && !ray_vm_resident(xe->base, xe->size);
    ray_release(m);
    if (!cold) {
        (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
        SKIP("page cache eviction has no effect here");
    }

    static const struct { const char* q; const char* what; } cases[] = {
        { "(select {from:X by:x c:(count y) where:(> y 500000)})", "grouped query, one key" },
        { "(select {from:X by:[x y] c:(count k) where:(> k 3000)})", "grouped query, two keys" },
        { "(select {from:X where:(> k 3990) asc:x take:5})", "top-k output gather" },
        { "(select {from:X asc:x take:5})", "top-k take" },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint64_t asked = 0;
        TEST_ASSERT_FMT(pfs_ask_ahead_case(cases[c].q, &asked), "%s: mapped result differs", cases[c].what);
        TEST_ASSERT_FMT(asked > 0, "%s: nothing asked for ahead", cases[c].what);
    }
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    PASS();
}

/* The route gate of a distinct count (#760) samples before the select
 * runs: the rows a where: keeps (query_cd_gate_where_rows), the key and
 * value columns at them (agg_group_card_sample), and a key column whole
 * when the sample leaves its count open (ray_cd_two_pass_preferred; the
 * sparse selection below is answered on its sample, #900).  Over
 * a mapped table whose pages were evicted each page read is asked for
 * ahead, in parallel, as the select's own scan asks for its — the bytes
 * asked for (ray_vm_willneed_bytes) cover what the step reads, and its
 * major faults stay near zero where a fault per page read would be
 * thousands.  (The faults alone would not tell: the kernel's own
 * read-ahead follows a sweep of pages in order, and most of its faults
 * are then minor.)  A step's columns are its own: pages a step faulted in
 * stay mapped and cannot be evicted for the next.
 *
 * The fault budget holds only while the pages asked for stay in the page
 * cache until they are read.  Under memory pressure reclaim can drop them
 * first, and reading them again is a major fault the code did not cause
 * (#1579: 116 to 471 faults with four suites and a reclaiming load).  Such
 * a read back of a reclaimed file page is what the kernel counts as a
 * refault (workingset_refault_file), so a step's budget is raised by the
 * refaults counted over the step and no more: every step is judged, and
 * refaults that are not the test's own (the count is its cgroup's, or the
 * system's) cost the budget that much slack, not the check.  A step that
 * read what it never asked for faults on most of its pages, hundreds or
 * thousands, past any such slack.  The bytes asked for are judged always. */
static long cd_major_faults(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_majflt;
}

/* A step's major faults and refaults (cd_step_begin, then
 * cd_step_faults_ok).  The refaults are read outside the faults at both
 * ends, so the refault window covers the fault window. */
typedef struct { long faults; int64_t refaults; } cd_step_t;
static cd_step_t cd_step_begin(void) {
    int64_t r = ray_test_file_refaults();
    return (cd_step_t){ cd_major_faults(), r };
}

/* Whether the step since `s` kept to the fault budget `max`, raised by the
 * file refaults counted meanwhile (*faults: the step's; *excused: the
 * refaults, 0 where there is no count). */
static bool cd_step_faults_ok(cd_step_t s, long max, long* faults, long* excused) {
    *faults = cd_major_faults() - s.faults;
    int64_t r = ray_test_file_refaults();
    *excused = (s.refaults >= 0 && r > s.refaults) ? (long)(r - s.refaults) : 0;
    return *faults - *excused <= max;
}

/* count distinct by a few groups under a where: the row-map kernel reads
 * the group of every row of the table, the per-group slices only the rows
 * the where: keeps, so the kernel's few-groups gate counts the kept rows: a
 * where: keeping 2,000 of 400,000 rows stays on the slices.  Without the
 * where: the gate decides over all the rows (the kernel at 4 workers when
 * the heap has room).  The min beside it keeps the count distinct off the
 * grouping itself, on the per-group route, and an F32 value, which the
 * bounded kernel does not read, keeps it off the group map
 * (cd_scatter_by_map), on the row map.  Each of the 4 groups holds 250
 * distinct values either way: v = i mod 1000 over the rows i = g mod 4. */
static test_result_t test_cd_few_groups_kept_rows(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* init = ray_eval_str(
        "(set cdk (table [g v w u] (list (% (til 400000) 4) (as 'F32 (% (til 400000) 1000)) (til 400000)"
        " (as 'SYM (as 'STR (% (til 400000) 977))))))");
    TEST_ASSERT_NOT_NULL(init); TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
    static const struct { const char* q; int64_t rows; } cases[] = {
        { "(select {n: (count (distinct v)) m: (min u) from: cdk by: g where: (< w 2000)})", 2000 },
        { "(select {n: (count (distinct v)) m: (min u) from: cdk by: g})", 400000 },
    };
    for (size_t t = 0; t < sizeof(cases) / sizeof(cases[0]); t++) {
        bool kernel = ray_cd_few_groups_kernel_ok(cases[t].rows, 4);
        agg_route_reset();
        ray_t* got = ray_eval_str(cases[t].q);
        agg_route_stats_t st = agg_route_stats();
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_TABLE, "%s: error", cases[t].q);
        TEST_ASSERT_EQ_I(ray_table_nrows(got), 4);
        const int64_t* n = ray_data(ray_table_get_col_idx(got, 1));
        for (int64_t i = 0; i < 4; i++) TEST_ASSERT_EQ_I(n[i], 250);
        TEST_ASSERT_FMT(st.cd_row_map == (kernel ? 1u : 0u), "%s: row-map kernel ran %llu times, gate %d",
                        cases[t].q, (unsigned long long)st.cd_row_map, (int)kernel);
        ray_release(got);
    }
    /* the gate itself: the kept rows alone are too few for the kernel */
    TEST_ASSERT_FALSE(ray_cd_few_groups_kernel_ok(2000, 4));
    PASS();
}

static test_result_t test_cd_gate_read_ahead(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    enum { FAULTS_MAX = 64 };

    /* w: 16 MB (4,096 pages); k, x, t: 32 MB each; t is the row number,
     * sorted, with the chunk-zone index a splayed column carries */
    enum { N = 4194304 };
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(set pfs_i (til 4194304))"
        "(set pfs_t (table [w k x t] (list (as 'I32 (% pfs_i 977)) (% pfs_i 1000)"
        " (% (* pfs_i 7919) 2000003) pfs_i)))"
        "(.db.splayed.set \"" PFS_DIR "\" pfs_t)"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    if (!pfs_evict() || pfs_col_resident("w")) {
        (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
        SKIP("page cache eviction has no effect here");
    }
    ray_t* m = ray_eval_str("pfs_m");
    ray_t* pred = ray_eval_str("(quote (< w 100))");
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && pred && !RAY_IS_ERR(pred));
    ray_t* k = ray_table_get_col(m, ray_sym_intern("k", 1));
    ray_t* x = ray_table_get_col(m, ray_sym_intern("x", 1));
    TEST_ASSERT_TRUE(k && x && k->mmod == 1 && x->mmod == 1);

    /* the where: sample — 262,144 rows of w, 64 to a page: every page */
    const int64_t* rows = NULL;
    int64_t nrows = 0, pop = 0;
    cd_step_t st = cd_step_begin();
    uint64_t b0 = ray_vm_willneed_bytes();
    ray_t* hdr = query_cd_gate_where_rows(m, pred, N, &rows, &nrows, &pop);
    long f_where;
    long x_where;
    bool ok_where = cd_step_faults_ok(st, FAULTS_MAX, &f_where, &x_where);
    uint64_t b_where = ray_vm_willneed_bytes() - b0;
    TEST_ASSERT_NOT_NULL(hdr);
    TEST_ASSERT_FMT(nrows > 24000 && nrows < 30000, "where sample keeps %lld of 262,144", (long long)nrows);
    TEST_ASSERT_FMT(b_where >= (uint64_t)N * 4, "where sample asked for %llu bytes, w is %llu",
                    (unsigned long long)b_where, (unsigned long long)N * 4);
    TEST_ASSERT_FMT(ok_where, "where sample: %ld major faults (%ld excused as refaults)", f_where, x_where);

    /* a slice of the sorted column: the zone gate rules out every chunk
     * but the two (64 K rows each) the window falls in, so the sample is
     * their rows — every survivor, the population exact — and reads a
     * sixteenth of t at most, not the column */
    ray_t* pred_t = ray_eval_str("(quote (and (>= t 2000000) (< t 2040000)))");
    TEST_ASSERT_TRUE(pred_t && !RAY_IS_ERR(pred_t) && !pfs_col_resident("t"));
    const int64_t* rows_t = NULL;
    int64_t nrows_t = 0, pop_t = 0;
    st = cd_step_begin();
    b0 = ray_vm_willneed_bytes();
    ray_t* hdr_t = query_cd_gate_where_rows(m, pred_t, N, &rows_t, &nrows_t, &pop_t);
    long f_slice;
    long x_slice;
    bool ok_slice = cd_step_faults_ok(st, FAULTS_MAX, &f_slice, &x_slice);
    uint64_t b_slice = ray_vm_willneed_bytes() - b0;
    TEST_ASSERT_NOT_NULL(hdr_t);
    TEST_ASSERT_FMT(nrows_t == 40000 && pop_t == 40000, "slice sample keeps %lld for %lld",
                    (long long)nrows_t, (long long)pop_t);
    TEST_ASSERT_FMT(b_slice >= (uint64_t)40000 * 8 && b_slice <= (uint64_t)N * 8 / 16,
                    "slice sample asked for %llu bytes of t's %llu", (unsigned long long)b_slice,
                    (unsigned long long)N * 8);
    TEST_ASSERT_FMT(ok_slice, "slice sample: %ld major faults (%ld excused as refaults)", f_slice, x_slice);
    scratch_free(hdr_t);
    ray_release(pred_t);

    /* the estimate over a contiguous slice, 1% of the rows: the span the
     * sampled rows cover is asked for — a row per page and more there —
     * not the columns whole */
    TEST_ASSERT_TRUE(!pfs_col_resident("k") && !pfs_col_resident("x"));
    ray_t* cols[2] = { k, x };
    int64_t est[2], kp = 0, kmax = 0, ka = 0;
    enum { SLICE = N / 100 };
    int64_t* slice = malloc((size_t)SLICE * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(slice);
    for (int64_t i = 0; i < SLICE; i++) slice[i] = N / 2 + i;
    b0 = ray_vm_willneed_bytes();
    TEST_ASSERT_TRUE(agg_group_card_sample(cols, 2, 1, slice, SLICE, 0, est, &kp, &kmax, &ka));
    uint64_t b_span = ray_vm_willneed_bytes() - b0;
    free(slice);
    /* the span runs from the first sampled row to the last, a window short */
    TEST_ASSERT_FMT(b_span >= (uint64_t)SLICE * 16 * 9 / 10 && b_span <= (uint64_t)SLICE * 16 * 4,
                    "slice estimate asked for %llu bytes, the slice of k and x is %llu",
                    (unsigned long long)b_span, (unsigned long long)SLICE * 16);

    /* the estimate over the survivors: a tenth of the rows, 50 to a page
     * of k and x — the columns are asked for whole */
    st = cd_step_begin();
    b0 = ray_vm_willneed_bytes();
    TEST_ASSERT_TRUE(agg_group_card_sample(cols, 2, 1, rows, nrows, pop, est, &kp, &kmax, &ka));
    long f_est;
    long x_est;
    bool ok_est = cd_step_faults_ok(st, FAULTS_MAX, &f_est, &x_est);
    uint64_t b_est = ray_vm_willneed_bytes() - b0;
    scratch_free(hdr);
    TEST_ASSERT_FMT(est[0] >= 900 && est[0] <= 1100, "k estimate %lld", (long long)est[0]);
    /* the span from the first sampled row to the last: the columns but a few rows */
    TEST_ASSERT_FMT(b_est >= (uint64_t)N * 16 * 15 / 16, "estimate asked for %llu bytes, k and x are %llu",
                    (unsigned long long)b_est, (unsigned long long)N * 16);
    TEST_ASSERT_FMT(ok_est, "estimate: %ld major faults (%ld excused as refaults)", f_est, x_est);
    ray_release(pred);
    ray_release(m);
    r = ray_eval_str("(set pfs_m 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));

    /* The gate over a selection sparser than a row per page: the pages of
     * the sampled rows alone are asked for.  k3 (272 MB, 66,406 pages; a
     * million values) over 33,000 rows, one to every other page: 32,768
     * of them are sampled and read as distinct, groups of a row each,
     * which take the rewrite on the sample (#900) — the column is not
     * counted whole. */
    enum { N3 = 34000000, SEL3 = 33000 };
    r = ray_eval_str(ray_test_tmp(
        "(set pfs_j (til 34000000))"
        "(set pfs_t (table [k3 x3] (list (% (* pfs_j 7919) 1000000) (as 'U8 (% pfs_j 200)))))"
        "(set pfs_j 0)"
        "(.db.splayed.set \"" PFS_DIR "\" pfs_t)"
        "(set pfs_t 0)"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_TRUE(pfs_evict() && !pfs_col_resident("k3"));
    m = ray_eval_str("pfs_m");
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    ray_t* k3 = ray_table_get_col(m, ray_sym_intern("k3", 2));
    ray_t* x3 = ray_table_get_col(m, ray_sym_intern("x3", 2));
    TEST_ASSERT_TRUE(k3 && x3 && k3->mmod == 1 && (size_t)k3->len * 8 / 4096 > (size_t)SEL3);
    int64_t* sel = malloc((size_t)SEL3 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(sel);
    for (int64_t i = 0; i < SEL3; i++) sel[i] = i * 1030;
    st = cd_step_begin();
    b0 = ray_vm_willneed_bytes();
    bool two_pass = ray_cd_two_pass_preferred(&k3, 1, x3, sel, SEL3, 0, 4);
    long f_gate;
    long x_gate;
    bool ok_gate = cd_step_faults_ok(st, FAULTS_MAX, &f_gate, &x_gate);
    uint64_t b_gate = ray_vm_willneed_bytes() - b0;
    free(sel);
    TEST_ASSERT_TRUE(two_pass);
    /* the sampled rows' pages of k3 (one each) and x3 besides, not k3
     * whole */
    const uint64_t b_need = (uint64_t)AGG_EST_SAMPLE_ROWS * 4096;
    TEST_ASSERT_FMT(b_gate >= b_need && b_gate < (uint64_t)N3 * 8,
                    "gate asked for %llu bytes, needs %llu, k3 is %llu", (unsigned long long)b_gate,
                    (unsigned long long)b_need, (unsigned long long)N3 * 8);
    TEST_ASSERT_FMT(ok_gate, "gate: %ld major faults (%ld excused as refaults)", f_gate, x_gate);
    ray_release(m);
    r = ray_eval_str("(set pfs_m 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));

    /* The count in full asks for its column ahead.  k4 (80 MB, 40,000
     * values) over a slice of 100,000 rows standing for 10 M: the estimate
     * asks for the slice's span alone and reads 40,000 groups, past the
     * sample's reach, short of a few rows each — so k4 is counted whole,
     * the rest of the column still cold, and asked for (40,000 values, not
     * many: the slices). */
    enum { N4 = 10000000, SL4 = 100000 };
    r = ray_eval_str(ray_test_tmp(
        "(set pfs_j (til 10000000))"
        "(set pfs_t (table [k4 x4] (list (% pfs_j 40000) (% (* pfs_j 7919) 10000019))))"
        "(set pfs_j 0)"
        "(.db.splayed.set \"" PFS_DIR "\" pfs_t)"
        "(set pfs_t 0)"
        "(set pfs_m (.db.splayed.get \"" PFS_DIR "\"))"));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_TRUE(pfs_evict() && !pfs_col_resident("k4"));
    m = ray_eval_str("pfs_m");
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    ray_t* k4 = ray_table_get_col(m, ray_sym_intern("k4", 2));
    ray_t* x4 = ray_table_get_col(m, ray_sym_intern("x4", 2));
    TEST_ASSERT_TRUE(k4 && x4 && k4->mmod == 1 && x4->mmod == 1);
    int64_t* sl4 = malloc((size_t)SL4 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(sl4);
    for (int64_t i = 0; i < SL4; i++) sl4[i] = N4 / 2 + i;
    b0 = ray_vm_willneed_bytes();
    two_pass = ray_cd_two_pass_preferred(&k4, 1, x4, sl4, SL4, N4, 4);
    uint64_t b_count = ray_vm_willneed_bytes() - b0;
    free(sl4);
    TEST_ASSERT_FALSE(two_pass);
    TEST_ASSERT_FMT(b_count >= (uint64_t)N4 * 8 * 15 / 16, "count asked for %llu bytes, k4 is %llu",
                    (unsigned long long)b_count, (unsigned long long)N4 * 8);

    ray_release(m);
    r = ray_eval_str("(set pfs_m 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp(PFS_ROOT));
    PASS();
}
#endif

/* The planner's sampled cardinality estimates (agg_group_card_sample,
 * agg_group_card_estimate; #760).  1,048,576 rows are sampled one row per
 * window of 32, so a value filling one such window is a sampled singleton. */
static test_result_t test_card_estimate(void) {
    const int64_t N = 1048576;
    ray_t* setup = ray_eval_str("(set cr (til 1048576))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    ray_t* c[3];
    int64_t est[3], kp = 0, ka = 0;

    /* every row distinct: the sample holds singletons only; the Chao1
     * correction raises its count (the sample size without it) past the
     * span, which caps the estimate at the rows */
    c[0] = ray_eval_str("cr");
    {
        int64_t all = agg_group_card_estimate(c, 1, N);   /* the sampled span: a window short of N at each end */
        TEST_ASSERT_FMT(all >= N - 64 && all <= N, "every row distinct: %lld", (long long)all);
    }
    ray_release(c[0]);

    /* 45 values: no singletons, the count itself */
    c[0] = ray_eval_str("(% cr 45)");
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), 45);
    ray_release(c[0]);

    /* 1,000 values on one window of 32 rows each and one value elsewhere:
     * Chao1 reads the 1,000 sampled singletons as half a million values;
     * the span caps an integer key at the 1,001 it can hold, the domain's
     * count a SYM key (the process-wide domain here, so at least 1,001 and
     * far below the half million) */
    c[0] = ray_eval_str("(* (< cr 32000) (+ 1 (div cr 32)))");
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), 1001);
    /* the same key as a tuple beside a 2-value column: 2,002 tuples, which
     * the tuple's Chao1 overstates as the key's was and the product of the
     * two spans caps */
    c[1] = c[0];
    c[0] = ray_eval_str("(% cr 2)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 2, 2, NULL, N, 0, est, &kp, NULL, &ka));
    TEST_ASSERT_EQ_I(est[0], 2);
    TEST_ASSERT_EQ_I(est[1], 1001);
    TEST_ASSERT_EQ_I(kp, 2002);
    TEST_ASSERT_EQ_I(ka, 2002);
    ray_release(c[0]); ray_release(c[1]);
    /* the same key as symbols new to the process, so their codes are
     * contiguous: the span of the sampled codes caps it at the 1,001 as
     * well, and a symbol interned afterwards (the domain is process-wide)
     * leaves the estimate where it was */
    c[0] = ray_eval_str("(as 'SYM (+ 9000000 (* (< cr 32000) (+ 1 (div cr 32)))))");
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), 1001);
    {
        int64_t dom = ray_sym_domain_count(ray_sym_vec_domain(c[0]));
        ray_t* later = ray_eval_str("'interned_after_the_key_column");
        ray_release(later);
        TEST_ASSERT_TRUE(ray_sym_domain_count(ray_sym_vec_domain(c[0])) > dom);
    }
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), 1001);
    ray_release(c[0]);

    /* keys that repeat with the row number: a period equal to the stride,
     * which a fixed offset would read as one value */
    c[0] = ray_eval_str("(% cr 32)");
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), 32);
    ray_release(c[0]);
    /* composites of periods 1,000 and 1,009 or 1,013 over 10 M rows, one
     * row sampled per window of 305: 1,009,000 or 1,013,000 groups, each
     * on ten rows, and beside a 50-value X (which 1,000 absorbs) as many
     * (key, value) tuples as groups.  An offset nearly linear in the window
     * index keeps the sampled rows a progression and these keys at a nearly
     * fixed phase: the first pair's tuples with X read as ten million (no
     * tuple seen twice, the Chao1 at the cap), the second pair's groups as
     * a tenth of them (too many seen twice).  The hashed offset's
     * collisions are a random sample's, and the Chao1 lands within a fifth
     * of the count. */
    setup = ray_eval_str("(set c10 (til 10000000))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    c[0] = ray_eval_str("(% c10 1000)");
    c[1] = ray_eval_str("(% c10 1009)");
    c[2] = ray_eval_str("(% c10 50)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 3, 2, NULL, 10000000, 0, est, &kp, NULL, &ka));
    TEST_ASSERT_EQ_I(est[0], 1000);
    TEST_ASSERT_EQ_I(est[1], 1009);
    TEST_ASSERT_EQ_I(est[2], 50);
    TEST_ASSERT_FMT(kp >= 800000 && kp <= 1009000, "1,000 x 1,009 groups: %lld", (long long)kp);
    TEST_ASSERT_FMT(ka >= 800000 && ka <= 1250000, "1,000 x 1,009 x 50 tuples: %lld", (long long)ka);
    ray_release(c[1]);
    c[1] = ray_eval_str("(% c10 1013)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 3, 2, NULL, 10000000, 0, est, &kp, NULL, &ka));
    TEST_ASSERT_EQ_I(est[1], 1013);
    TEST_ASSERT_FMT(kp >= 800000 && kp <= 1013000, "1,000 x 1,013 groups: %lld", (long long)kp);
    TEST_ASSERT_FMT(ka >= 800000 && ka <= 1250000, "1,000 x 1,013 x 50 tuples: %lld", (long long)ka);
    ray_release(c[0]); ray_release(c[1]); ray_release(c[2]);
    /* a key that is a progression in the row number — (i x 7919) mod N, a
     * permutation of the rows — is all distinct, and reads so */
    c[0] = ray_eval_str("(% (* cr 7919) 1048576)");
    {
        int64_t all = agg_group_card_estimate(c, 1, N);
        TEST_ASSERT_FMT(all >= 900000 && all <= N, "a permutation of the rows: %lld", (long long)all);
    }
    ray_release(c[0]);

    /* a composite whose first column follows from the second: the product
     * of the columns says 1,024 groups, the tuple 256 */
    c[0] = ray_eval_str("(div (% (div cr 4096) 256) 64)");
    c[1] = ray_eval_str("(% (div cr 4096) 256)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 2, 2, NULL, N, 0, est, &kp, NULL, &ka));
    TEST_ASSERT_EQ_I(est[0], 4);
    TEST_ASSERT_EQ_I(est[1], 256);
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 2, N), 1024);
    TEST_ASSERT_EQ_I(kp, 256);
    TEST_ASSERT_EQ_I(ka, 256);
    ray_release(c[0]); ray_release(c[1]);

    /* a sorted composite in runs of 8 rows, below the stride: the stride
     * sees every sample distinct and its Chao1 saturates at the rows; the
     * blocks of adjacent rows read the runs — 131,072 groups — and, with a
     * value alternating within each run, 262,144 (key, value) tuples */
    c[0] = ray_eval_str("(div cr 8192)");
    c[1] = ray_eval_str("(div cr 8)");
    c[2] = ray_eval_str("(% cr 2)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 3, 2, NULL, N, 0, est, &kp, NULL, &ka));
    TEST_ASSERT_FMT(est[1] >= 131070 && est[1] <= 131072, "runs of 8: span %lld", (long long)est[1]);
    TEST_ASSERT_FMT(kp >= 120000 && kp <= 145000, "sorted prefix: %lld groups", (long long)kp);
    TEST_ASSERT_FMT(ka >= 240000 && ka <= 290000, "sorted prefix: %lld tuples", (long long)ka);
    /* 32 sorted groups of 32,768 rows: the stride is exact, and the blocks
     * (one run each) do not override it */
    ray_release(c[0]);
    c[0] = ray_eval_str("(div cr 32768)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 2, 1, NULL, N, 0, est, &kp, NULL, NULL));
    TEST_ASSERT_EQ_I(est[0], 32);
    TEST_ASSERT_EQ_I(kp, 32);
    ray_release(c[0]); ray_release(c[1]); ray_release(c[2]);

    /* the largest group's rows: 45 equal groups, and a key whose first
     * value holds half the rows (2000 / (1 + j), j cycling through 2000) */
    int64_t kmax = 0;
    c[0] = ray_eval_str("(% cr 45)");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, NULL, N, 0, est, &kp, &kmax, NULL));
    TEST_ASSERT_FMT(kmax >= N / 45 - N / 450 && kmax <= N / 45 + N / 450,
                    "45 equal groups: the largest holds %lld rows", (long long)kmax);
    ray_release(c[0]);
    c[0] = ray_eval_str("(div 2000 (+ 1 (% cr 2000)))");
    TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, NULL, N, 0, est, &kp, &kmax, NULL));
    TEST_ASSERT_FMT(kmax >= N / 2 - N / 40 && kmax <= N / 2 + N / 40,
                    "a value on half the rows: the largest group holds %lld rows", (long long)kmax);
    ray_release(c[0]);

    /* a selection's rows: a key that is 0 on 88 rows in 100 and one of
     * 1,000 values on the rest.  Over the table the zero is the
     * largest group by far; over the rows a `where:` keeps, the 1,000
     * groups are equal and the Chao1 sees them exactly. */
    c[0] = ray_eval_str("(* (>= (% cr 100) 88) (+ 1 (% (div cr 100) 1000)))");
    {
        const int64_t* kd = (const int64_t*)ray_data(c[0]);
        int64_t* sel = malloc((size_t)N * sizeof(int64_t));
        TEST_ASSERT_NOT_NULL(sel);
        int64_t nsel = 0;
        for (int64_t i = 0; i < N; i++) if (kd[i] != 0) sel[nsel++] = i;
        TEST_ASSERT_TRUE(nsel > N / 10 && nsel < N / 8);
        TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, NULL, N, 0, est, &kp, &kmax, NULL));
        TEST_ASSERT_FMT(kmax > N * 4 / 5, "over the table: the zero holds %lld rows", (long long)kmax);
        TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, sel, nsel, 0, est, &kp, &kmax, NULL));
        TEST_ASSERT_EQ_I(est[0], 1000);
        TEST_ASSERT_EQ_I(kp, 1000);
        TEST_ASSERT_FMT(kmax < nsel / 500, "over the selection: the largest group holds %lld of %lld rows",
                        (long long)kmax, (long long)nsel);
        free(sel);
    }
    ray_release(c[0]);

    /* a list sampled from a larger population: 2,048 rows of `cr`, one per
     * 512, describe the million rows they were drawn from — every one a
     * singleton, and the Chao1 reaches for the population's span — and
     * only themselves without the population */
    {
        int64_t* sel = malloc(2048 * sizeof(int64_t));
        TEST_ASSERT_NOT_NULL(sel);
        for (int64_t i = 0; i < 2048; i++) sel[i] = i * 512;
        c[0] = ray_eval_str("cr");
        TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, sel, 2048, N, est, NULL, NULL, NULL));
        TEST_ASSERT_FMT(est[0] > N / 2 && est[0] <= N, "2,048 of a million rows: %lld", (long long)est[0]);
        TEST_ASSERT_TRUE(agg_group_card_sample(c, 1, 1, sel, 2048, 0, est, NULL, NULL, NULL));
        TEST_ASSERT_EQ_I(est[0], 2048);
        ray_release(c[0]);
        free(sel);
    }

    /* a key type the estimate does not cover */
    c[0] = ray_eval_str("(as 'F64 cr)");
    TEST_ASSERT_FALSE(agg_group_card_sample(c, 1, 1, NULL, N, 0, est, NULL, NULL, NULL));
    TEST_ASSERT_EQ_I(agg_group_card_estimate(c, 1, N), -1);
    ray_release(c[0]);
    PASS();
}

/* Sorts n (group, value) pairs packed in a word each (the group above the
 * value's 12 bits, the whole under 2^44): LSD radix, four passes of 11-bit
 * digits, which leave the order in a; tmp holds n words. */
static void cdb_pair_sort(uint64_t* a, uint64_t* tmp, int64_t n) {
    static int64_t cnt[2048];
    for (int shift = 0; shift < 40; shift += 11) {
        memset(cnt, 0, sizeof cnt);
        for (int64_t i = 0; i < n; i++) cnt[a[i] >> shift & 2047]++;
        for (int64_t d = 0, at = 0; d < 2048; d++) { int64_t c = cnt[d]; cnt[d] = at; at += c; }
        for (int64_t i = 0; i < n; i++) tmp[cnt[a[i] >> shift & 2047]++] = a[i];
        uint64_t* t = a; a = tmp; tmp = t;
    }
}

#define CDB_MAX_ROUNDS_TEST 5   /* the kernel's CDB_MAX_ROUNDS (3) and the rounding of its take */

static int cdb_rounds(void) {
    int rounds = 0;
    for (int32_t i = 0; i < g_ray_profile.n; i++)
        if (g_ray_profile.spans[i].msg &&
            !strcmp(g_ray_profile.spans[i].msg, "count-distinct: bounded round")) rounds++;
    return rounds;
}

/* The bounded grouped count-distinct (ray_cd_bounded) under a budget far
 * below its sets counts in several rounds, each reading the input again for
 * the partitions the earlier ones left, and agrees with one round and with a
 * sorted-pairs oracle: 8- and 4-byte values, 2- and 4-byte group tags (past
 * 65534 groups), group ids from the key column (through the result keys, in
 * an order of their own, a null key among them) and from a row map, nulls
 * among the values, and keys with no group skipped.  The last shape has
 * more groups than per-worker count arrays are kept for (2.1 M groups,
 * shared counts), in one round. */
static test_result_t test_cd_bounded_rounds(void) {
    const int64_t n_max = 4200000;
    ray_t* pairs_hdr = ray_alloc((size_t)n_max * 2 * sizeof(int64_t));
    ray_t* gid_hdr = ray_alloc((size_t)n_max * sizeof(int64_t));
    ray_t* expect_hdr = ray_alloc((size_t)2100002 * sizeof(int64_t));
    TEST_ASSERT_TRUE(pairs_hdr && gid_hdr && expect_hdr);
    uint64_t* pk = (uint64_t*)ray_data(pairs_hdr);   /* the pairs, then the sort's scratch */
    int64_t* row_gid = (int64_t*)ray_data(gid_hdr);
    int64_t* expect = (int64_t*)ray_data(expect_hdr);
    for (int shape = 0; shape < 5; shape++) {
        bool narrow = shape & 1;
        bool shared = shape == 4;
        const int64_t n = shared ? n_max : 400000;
        /* groups with a key, plus the null key */
        int64_t ng = shared ? 2100000 : (shape & 2) ? 70000 : 1000;
        ray_t* key = ray_vec_new(RAY_I64, n);
        ray_t* val = ray_vec_new(narrow ? RAY_I32 : RAY_I64, n);
        ray_t* gk = ray_vec_new(RAY_I64, ng + 2);
        TEST_ASSERT_TRUE(key && val && gk);
        key->len = val->len = n;
        gk->len = ng + 2;
        /* result key g is ng-1-g; the null key is group ng; group ng+1
         * repeats group 0's key, which keeps its first group (no rows
         * here); key ng (every 1013th row) has no group */
        for (int64_t g = 0; g < ng; g++) ((int64_t*)ray_data(gk))[g] = ng - 1 - g;
        ((int64_t*)ray_data(gk))[ng] = NULL_I64;
        ((int64_t*)ray_data(gk))[ng + 1] = ng - 1;
        int64_t np = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t k = i % 97 == 0 ? NULL_I64 : i % 1013 == 0 ? ng : (i * 40503) % ng;
            int64_t v = i % 89 == 0 ? (narrow ? NULL_I32 : NULL_I64) : (i * 7919) % 3001;
            ((int64_t*)ray_data(key))[i] = k;
            if (narrow) ((int32_t*)ray_data(val))[i] = (int32_t)v;
            else ((int64_t*)ray_data(val))[i] = v;
            int64_t gid = k == NULL_I64 ? ng : k == ng ? -1 : ng - 1 - k;
            row_gid[i] = gid;
            /* a value 0..3000, or the null as 3001 */
            if (gid >= 0) pk[np++] = (uint64_t)gid << 12 | (uint64_t)(i % 89 == 0 ? 3001 : v);
        }
        cdb_pair_sort(pk, pk + n_max, np);
        memset(expect, 0, (size_t)(ng + 2) * sizeof(int64_t));
        for (int64_t i = 0; i < np; i++)
            if (i == 0 || pk[i] != pk[i - 1]) expect[pk[i] >> 12]++;

        for (int run = 0; run < 3; run++) {
            if (shared && run == 1) continue;
            int64_t watermark = ray_heap_anon_watermark();
            if (run > 0 && !shared)
                ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                            (INT64_C(2) << 20));
            g_ray_profile.active = true;
            g_ray_profile.n = 0;
            ray_t* out = ray_cd_bounded(NULL, run < 2 ? key : NULL, run < 2 ? gk : NULL,
                                        run < 2 ? NULL : row_gid, ng + 2, val, NULL, n);
            int rounds = cdb_rounds();
            g_ray_profile.active = false;
            g_ray_profile.n = 0;
            ray_heap_set_anon_watermark(watermark);
            TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "shape %d run %d failed", shape, run);
            TEST_ASSERT_EQ_I(out->type, RAY_I64);
            TEST_ASSERT_EQ_I(out->len, ng + 2);
            if (run == 0 || shared) TEST_ASSERT_EQ_I(rounds, 1);
            else TEST_ASSERT_FMT(rounds >= 2 && rounds <= 4, "shape %d run %d: %d rounds under a 2 MB room",
                                 shape, run, rounds);
            for (int64_t g = 0; g <= ng + 1; g++)
                TEST_ASSERT_FMT(((int64_t*)ray_data(out))[g] == expect[g],
                                "shape %d run %d group %lld: %lld, expected %lld", shape, run,
                                (long long)g, (long long)((int64_t*)ray_data(out))[g],
                                (long long)expect[g]);
            ray_release(out);
        }
        ray_release(key); ray_release(val); ray_release(gk);
    }
    ray_free(pairs_hdr); ray_free(gid_hdr); ray_free(expect_hdr);

    /* 2 M distinct pairs, some 30 MB of sets, under the 4 MB floor of a
     * 2 MB room: the first trim's projection raises the budget, so the
     * input is read a few times, not once a partition. */
    {
        ray_t* key = ray_eval_str("(% (til 2000000) 1000)");
        ray_t* val = ray_eval_str("(til 2000000)");
        ray_t* gk = ray_eval_str("(til 1000)");
        TEST_ASSERT_TRUE(key && val && gk && !RAY_IS_ERR(key) && !RAY_IS_ERR(val) && !RAY_IS_ERR(gk));
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                    (INT64_C(2) << 20));
        g_ray_profile.active = true;
        g_ray_profile.n = 0;
        ray_t* out = ray_cd_bounded(NULL, key, gk, NULL, 1000, val, NULL, 2000000);
        int rounds = cdb_rounds();
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
        TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out) && out->len == 1000);
        TEST_ASSERT_FMT(rounds >= 2 && rounds <= CDB_MAX_ROUNDS_TEST, "%d rounds over 2 M pairs", rounds);
        for (int64_t g = 0; g < 1000; g++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[g], 2000);
        ray_release(out); ray_release(key); ray_release(val); ray_release(gk);
    }
    PASS();
}

/* The kernel under a room of a few MB or none against the answer it gives
 * with all the memory it wants (one round) and the pairs counted by
 * construction (row i is key i mod ng, value i): no cliff at the budget
 * floor — 100 K pairs, whose sets fit the floor, count in one round whatever
 * the room, and the others in at most CDB_MAX_ROUNDS_TEST — and the same
 * query repeated under one watermark fixed beforehand takes the same rounds
 * (the blocks the first leaves on the heap's freelists are room again).
 * The floor bounds the whole kernel: its per-worker buffers (record buffer,
 * staging, counts: some 0.1 MB a worker there) come out of it before the
 * sets, which keep a quarter of it at least.  The 100 K pairs' one round
 * holds on a pool of 4 (2 MB of sets in some 3 MB); at 28 workers the
 * buffers take the floor, the sets their quarter: 3 rounds.  So the cases
 * run on the suite's pool (bounded rounds, counts), then again on 4. */
static test_result_t test_cd_bounded_floor(void) {
    static const struct { int64_t n, ng, room; } c[] = {
        { 100000, 1000, 2 }, { 100000, 1000, 0 }, { 200000, 1000, 2 }, { 400000, 1000, 2 },
        { 200000, 50, 0 }, { 800000, 1000, 2 }, { 1500000, 1000, 2 }, { 300000, 70000, 2 },
    };
    const size_t nc = sizeof(c) / sizeof(c[0]);
    for (size_t k = 0; k < 2 * nc; k++) {
        size_t i = k % nc;
        bool pin = k >= nc;
        if (k == nc) {   /* contract_teardown restores the pool */
            ray_pool_destroy();
            TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
        }
        char b[160];
        snprintf(b, sizeof b, "(%% (til %lld) %lld)", (long long)c[i].n, (long long)c[i].ng);
        ray_t* key = ray_eval_str(b);
        snprintf(b, sizeof b, "(til %lld)", (long long)c[i].n);
        ray_t* val = ray_eval_str(b);
        snprintf(b, sizeof b, "(til %lld)", (long long)c[i].ng);
        ray_t* gk = ray_eval_str(b);
        TEST_ASSERT_TRUE(key && val && gk && !RAY_IS_ERR(key) && !RAY_IS_ERR(val) && !RAY_IS_ERR(gk));
        ray_t* ref = ray_cd_bounded(NULL, key, gk, NULL, c[i].ng, val, NULL, c[i].n);
        TEST_ASSERT_TRUE(ref && !RAY_IS_ERR(ref) && ref->len == c[i].ng);
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                    (c[i].room << 20));
        g_ray_profile.active = true;
        g_ray_profile.n = 0;
        ray_t* out = ray_cd_bounded(NULL, key, gk, NULL, c[i].ng, val, NULL, c[i].n);
        int rounds = cdb_rounds();
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
        TEST_ASSERT_FMT(out && !RAY_IS_ERR(out) && out->len == c[i].ng, "case %zu failed", i);
        if (pin && i < 2)
            TEST_ASSERT_FMT(rounds == 1, "case %zu: %d rounds for sets within the floor", i, rounds);
        TEST_ASSERT_FMT(rounds >= 1 && rounds <= CDB_MAX_ROUNDS_TEST, "case %zu, pool of %u: %d rounds", i,
                        ray_pool_total_workers(ray_pool_get()), rounds);
        for (int64_t g = 0; g < c[i].ng; g++) {
            int64_t want = (c[i].n - g + c[i].ng - 1) / c[i].ng;
            TEST_ASSERT_FMT(((int64_t*)ray_data(out))[g] == want &&
                            ((int64_t*)ray_data(ref))[g] == want,
                            "case %zu group %lld: %lld (unbounded %lld), expected %lld", i,
                            (long long)g, (long long)((int64_t*)ray_data(out))[g],
                            (long long)((int64_t*)ray_data(ref))[g], (long long)want);
        }
        ray_release(out); ray_release(ref); ray_release(key); ray_release(val); ray_release(gk);
    }
    /* the same query repeated, a freed block having left reusable room: the
     * room is the watermark's less what is committed and not reusable */
    {
        ray_t* key = ray_eval_str("(% (til 400000) 1000)");
        ray_t* val = ray_eval_str("(til 400000)");
        ray_t* gk = ray_eval_str("(til 1000)");
        TEST_ASSERT_TRUE(key && val && gk && !RAY_IS_ERR(key) && !RAY_IS_ERR(val) && !RAY_IS_ERR(gk));
        ray_t* pad = ray_alloc((size_t)24 << 20);   /* leaves reusable blocks behind */
        TEST_ASSERT_TRUE(pad && !RAY_IS_ERR(pad));
        ray_free(pad);
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                    (INT64_C(64) << 20));
        int rounds[3];
        for (int run = 0; run < 3; run++) {
            g_ray_profile.active = true;
            g_ray_profile.n = 0;
            ray_t* out = ray_cd_bounded(NULL, key, gk, NULL, 1000, val, NULL, 400000);
            rounds[run] = cdb_rounds();
            g_ray_profile.active = false;
            g_ray_profile.n = 0;
            TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out) && out->len == 1000);
            for (int64_t g = 0; g < 1000; g++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[g], 400);
            ray_release(out);
        }
        ray_heap_set_anon_watermark(watermark);
        TEST_ASSERT_FMT(rounds[0] == 1 && rounds[1] == 1 && rounds[2] == 1,
                        "rounds of one query repeated in 64 MB of room: %d %d %d",
                        rounds[0], rounds[1], rounds[2]);
        ray_release(key); ray_release(val); ray_release(gk);
    }
    PASS();
}

/* A partition that alone outgrows the budget: 300 K distinct values, all in
 * the pairs' partition 0 (found with the kernel's hash), each twice, one
 * group, under a 2 MB room.  The round trims every other partition and keeps
 * that one whole, past the budget; the count is the number of values. */
static test_result_t test_cd_bounded_hot_partition(void) {
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, 600000, 65536);
    uint32_t W = par ? ray_pool_total_workers(pool) : 1;
    uint32_t P = 256;
    while (P < 1024u && P < 8 * W) P <<= 1;
    const uint64_t limit = UINT64_MAX >> __builtin_ctz(P);   /* hash <= limit: top bits zero */
    const int64_t nv = 300000;
    ray_t* val = ray_vec_new(RAY_I64, 2 * nv);
    ray_t* key = ray_vec_new(RAY_I64, 2 * nv);
    ray_t* gk = ray_eval_str("[0]");
    TEST_ASSERT_TRUE(val && key && gk && !RAY_IS_ERR(gk));
    int64_t* vd = (int64_t*)ray_data(val);
    int64_t found = 0;
    for (uint64_t x = 1; found < nv; x++) {
        uint64_t h = (uint64_t)x * 0x9E3779B97F4A7C15ULL + 1 * 0xC2B2AE3D27D4EB4FULL;
        h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33;
        if (h <= limit) { vd[2 * found] = vd[2 * found + 1] = (int64_t)x; found++; }
    }
    val->len = key->len = 2 * nv;
    memset(ray_data(key), 0, (size_t)(2 * nv) * sizeof(int64_t));
    int64_t watermark = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(2) << 20));
    ray_t* out = ray_cd_bounded(NULL, key, gk, NULL, 1, val, NULL, 2 * nv);
    ray_heap_set_anon_watermark(watermark);
    TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out) && out->len == 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[0], nv);
    ray_release(out); ray_release(key); ray_release(val); ray_release(gk);
    PASS();
}

/* ray_cd_bounded on the shapes its route gate leaves to the slices in
 * memory: a single group of all-distinct and of all-equal values, F64
 * values (every NaN the null, -0.0 equal to 0.0), SYM keys and values with
 * SYM nulls among them — one call each, from the key column through the
 * result keys. */
static test_result_t test_cd_bounded_edges(void) {
    static const struct { const char* key; const char* gk; const char* val; int64_t ng; int64_t expect[4]; } c[] = {
        { "(* 0 (til 100000))", "[0]", "(til 100000)", 1, { 100000 } },
        { "(* 0 (til 100000))", "[0]", "(+ 7 (* 0 (til 100000)))", 1, { 1 } },
        { "(% (til 100000) 4)", "[0 1 2 3]",
          "(at [0Nf 1.5 -0.0 2.5 0Nf 1.5 0.0 3.5] (% (til 100000) 8))", 4, { 1, 1, 1, 2 } },
        { "(% (til 100000) 4)", "[3 2 1 0]",
          "(at (% [0.0 1.5 0.0 2.5 0Nf 1.5 7.5 3.5] [0.0 2.0 0.0 3.0 1.0 2.0 8.0 4.0]) (% (til 100000) 8))", 4, { 2, 2, 1, 1 } },
        { "(at ['a 'b 'c] (% (til 100000) 3))", "['c 'a 'b]",
          "(at ['p 'q 'r 's 't] (% (til 100000) 5))", 3, { 5, 5, 5 } },
        { "(at ['a 'b 'c] (% (til 100000) 3))", "['a 'b 'c]",
          "(at ['p 'q 'r 's 't] (% (til 100000) 15))", 3, { 3, 3, 2 } },   /* past 't: null */
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        ray_t* key = ray_eval_str(c[i].key);
        ray_t* gk = ray_eval_str(c[i].gk);
        ray_t* val = ray_eval_str(c[i].val);
        TEST_ASSERT_FMT(key && gk && val && !RAY_IS_ERR(key) && !RAY_IS_ERR(gk) && !RAY_IS_ERR(val),
                        "case %zu inputs", i);
        ray_t* out = ray_cd_bounded(NULL, key, gk, NULL, c[i].ng, val, NULL, 100000);
        TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "case %zu failed", i);
        TEST_ASSERT_EQ_I(out->len, c[i].ng);
        for (int64_t g = 0; g < c[i].ng; g++)
            TEST_ASSERT_FMT(((int64_t*)ray_data(out))[g] == c[i].expect[g],
                            "case %zu group %lld: %lld, expected %lld", i, (long long)g,
                            (long long)((int64_t*)ray_data(out))[g], (long long)c[i].expect[g]);
        ray_release(out); ray_release(key); ray_release(gk); ray_release(val);
    }
    PASS();
}

/* Selects whose count-distinct scatter takes ray_cd_bounded because the
 * slices' row buffers do not fit (the anon watermark lowered to a few MB
 * above what is committed and cannot be reused), against the same count
 * through a group by [k v] computed beforehand: another aggregate beside
 * the count, nulls in the key and the value, a selection, a composite key
 * (the row-map source), top-N on the count of the group, SYM values, a
 * parted table — the route asserted by the kernel's profile ticks — whose
 * SYM columns are 16-bit indices past 32767 into a shared symfile, one with
 * a partition that lacks the counted column (its rows nulls), grouped by a
 * column and by the partition date (MAPCOMMON); and a
 * composite key over STR values, which the kernel does not read: the row
 * map's slices are built for it (no kernel round), however short memory
 * is.  The first query counts in more than one round. */
static test_result_t cd_bounded_select_run(void) {
    ray_t* setup = ray_eval_str(ray_test_tmp(
        "(do (set i (til 300000))"
        " (set T (table [k v s a] (list (at (concat [0N] (til 96)) (% i 97)) (at (concat [0N] (til 2999)) (% (* i 7919) 3000))"
        "   (at ['p 'q 'r 's 't 'u 'v] (% (* i 13) 7)) (% i 5))))"
        " (set T2 (table [k1 k2 s a] (list (% i 7) (% i 11) (at (as 'STR (list \"p\" \"q\" \"r\" \"s\" \"t\")) (% i 5)) (% i 3))))"
        " (set T3 (table [k f w kc ov uq nv a] (list (at (concat [0N] (til 96)) (% i 97))"
        "   (at [0Nf 1.5 -0.0 2.5 0.0 3.5] (% i 6)) (as 'I32 (% (* i 7919) 3000)) (* 0 i) (+ 7 (* 0 i)) i"
        "   (at [0N] (* 0 i)) (% i 5))))"
        " (.sys.exec \"rm -rf /tmp/rayforce_test_cdb\")"
        " (set Z (as 'SYM (as 'STR (+ 2000000 (til 40000)))))"
        " (set K (as 'SYM (as 'STR (+ 3000000 (til 100)))))"
        " (set j (til 100000))"
        " (.db.splayed.set \"/tmp/rayforce_test_cdb/2024.01.01/t/\" (table [v k c] (list (at Z (% j 40000)) (at K (% j 100)) j)))"
        " (.db.splayed.set \"/tmp/rayforce_test_cdb/2024.01.02/t/\" (table [v k c] (list (at Z (% (* j 7919) 3000)) (at K (% j 100)) j)))"
        " (set P (.db.parted.get \"/tmp/rayforce_test_cdb/\" 't))"
        " (set m (til 30000))"
        " (.db.splayed.set \"/tmp/rayforce_test_cdb/r/2024.01.01/t/\" (table [k v] (list (% m 10) (% m 1000))))"
        " (.db.splayed.set \"/tmp/rayforce_test_cdb/r/2024.01.02/t/\" (table [k v] (list (% m 10) (+ 500 (% m 1000)))))"
        " (.db.splayed.set \"/tmp/rayforce_test_cdb/r/2024.01.03/t/\" (table [k] (list (% m 10))))"
        " (set R (.db.parted.get \"/tmp/rayforce_test_cdb/r/\" 't)) 0)"));
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    static const struct { const char* query; const char* oracle; bool kernel; } q[] = {
        { "(at (select {u: (count (distinct v)) s: (sum a) from: T by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T by: [k v]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct v)) c: (count a) from: T where: (== (% (* i 13) 11) 3) by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T where: (== (% (* i 13) 11) 3) by: [k v]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct v)) c: (count a) from: T by: [k s] asc: [k s]}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T by: [k s v]}) by: [k s] asc: [k s]}) 'n)", true },
        { "(at (select {u: (count (distinct v)) c: (count a) from: T by: k desc: c take: 5}) 'u)",
          "(at (select {n: (count x) c: (sum x) from: (select {x: (count a) from: T by: [k v]}) by: k desc: c take: 5}) 'n)", true },
        { "(at (select {u: (count (distinct s)) c: (count a) from: T by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T by: [k s]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct v)) c: (count c) from: P by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count c) from: P by: [k v]}) by: k asc: k}) 'n)", true },
        /* a partition without v reads as nulls: g mod 10 over [0, 1500) and the null */
        { "(at (select {u: (count (distinct v)) c: (count k) from: R by: k asc: k}) 'u)", "[151 151 151 151 151 151 151 151 151 151]", true },
        { "(at (select {u: (count (distinct v)) c: (count k) from: R by: date}) 'u)", "[1000 1000 1]", true },
        { "(at (select {u: (count (distinct s)) c: (count a) from: T2 by: [k1 k2] asc: [k1 k2]}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T2 by: [k1 k2 s]}) by: [k1 k2] asc: [k1 k2]}) 'n)", false },
        /* F64 (null, -0.0 equal to 0.0), I32, all-null, one value, one value a row, one group */
        { "(at (select {u: (count (distinct f)) c: (count a) from: T3 by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T3 by: [k f]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct w)) c: (count a) from: T3 by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T3 by: [k w]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct nv)) c: (count a) from: T3 by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T3 by: [k nv]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct ov)) c: (count a) from: T3 by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T3 by: [k ov]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct uq)) c: (count a) from: T3 by: k asc: k}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T3 by: [k uq]}) by: k asc: k}) 'n)", true },
        { "(at (select {u: (count (distinct uq)) c: (count a) from: T3 by: kc}) 'u)", "[300000]", true },
        { "(at (select {u: (count (distinct f)) c: (count a) from: T3 by: kc}) 'u)", "[5]", true },
        { "(at (select {u: (count (distinct ov)) c: (count a) from: T3 by: kc}) 'u)", "[1]", true },
        /* STR values are not read by the kernel: the slices count them */
        { "(at (select {u: (count (distinct s)) c: (count a) from: T2 by: k1 asc: k1}) 'u)",
          "(at (select {n: (count x) from: (select {x: (count a) from: T2 by: [k1 s]}) by: k1 asc: k1}) 'n)", false },
    };
    for (size_t i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
        ray_t* want = ray_eval_str(q[i].oracle);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want) && want->type == RAY_I64, "oracle %zu", i);
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                    (INT64_C(4) << 20));
        g_ray_profile.active = true;
        ray_t* got = ray_eval_str(q[i].query);
        int rounds = cdb_rounds();
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_I64, "query %zu", i);
        if (q[i].kernel)
            TEST_ASSERT_FMT(rounds >= (i == 0 ? 2 : 1), "query %zu: %d bounded rounds", i, rounds);
        else
            TEST_ASSERT_FMT(rounds == 0, "query %zu: %d bounded rounds", i, rounds);
        TEST_ASSERT_EQ_I(got->len, want->len);
        for (int64_t g = 0; g < got->len; g++)
            TEST_ASSERT_FMT(((int64_t*)ray_data(got))[g] == ((int64_t*)ray_data(want))[g],
                            "query %zu group %lld: %lld, expected %lld", i, (long long)g,
                            (long long)((int64_t*)ray_data(got))[g],
                            (long long)((int64_t*)ray_data(want))[g]);
        ray_release(got); ray_release(want);
    }
    if (q[5].kernel) {   /* the parted counts: 100 groups, 42940 pairs */
        ray_t* tot = ray_eval_str("(sum (at (select {u: (count (distinct v)) c: (count c) from: P by: k}) 'u))");
        TEST_ASSERT_TRUE(tot && !RAY_IS_ERR(tot));
        TEST_ASSERT_EQ_I(tot->i64, 42940);
        ray_release(tot);
    }
    ray_t* rm = ray_eval_str(ray_test_tmp("(do (set P 0) (set R 0) (.sys.exec \"rm -rf /tmp/rayforce_test_cdb\"))"));
    if (rm) ray_release(rm);
    PASS();
}

static test_result_t test_cd_bounded_select(void) {
    /* the kernel's own selection path: few kept rows take the gather
     * otherwise (test_cd_small_selection); unset however the run ends */
    setenv("RAY_CD_SMALL", "0", 1);
    test_result_t r = cd_bounded_select_run();
    unsetenv("RAY_CD_SMALL");
    return r;
}

static int cdb_ticks(const char* msg) {
    int n = 0;
    for (int32_t i = 0; i < g_ray_profile.n; i++)
        if (g_ray_profile.spans[i].msg && !strcmp(g_ray_profile.spans[i].msg, msg)) n++;
    return n;
}

/* A selective where: over a composite key counted by the bounded kernel
 * keeps a row map of the kept rows only (one id for each, not one for every
 * row of the table), whatever the selection holds: whole segments, mixed
 * ones, none — under 65536 kept rows; from there the kernel reads each
 * row's group from the dense map of [k s] (cd_scatter_by_map) and no row
 * map is built.  The counts equal a group by [k s v] counted beforehand, at
 * a watermark a few MB above what is committed. */
static test_result_t cd_bounded_filtered_run(void) {
    ray_t* setup = ray_eval_str(
        "(do (set i (til 300000))"
        " (set TF (table [k s v a] (list (% i 7) (at ['p 'q 'r 's 't 'u 'v] (% (* i 13) 7))"
        "   (at (concat [0N] (til 2999)) (% (* i 7919) 3000)) (% i 5)))) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    static const char* wh[] = {
        "(== (% (* i 13) 11) 3)",            /* mixed segments */
        "(< i 100000)",                      /* whole segments and a mixed one: the group map */
        "(> i 290000)",                      /* none in most segments */
        "(== (% i 9973) 5)",                 /* a few rows */
    };
    static const bool by_map[] = { false, true, false, false };
    for (size_t w = 0; w < sizeof(wh) / sizeof(wh[0]); w++) {
        char qs[512], os[512];
        snprintf(qs, sizeof(qs),
                 "(at (select {u: (count (distinct v)) c: (count a) from: TF where: %s by: [k s] asc: [k s]}) 'u)", wh[w]);
        snprintf(os, sizeof(os),
                 "(at (select {n: (count x) from: (select {x: (count a) from: TF where: %s by: [k s v]}) by: [k s] asc: [k s]}) 'n)", wh[w]);
        ray_t* want = ray_eval_str(os);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want) && want->type == RAY_I64, "oracle %zu", w);
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                    (INT64_C(4) << 20));
        g_ray_profile.active = true;
        ray_t* got = ray_eval_str(qs);
        int maps = cdb_ticks("count-distinct: row map over the kept rows");
        int dense = cdb_ticks("count-distinct: dense group map");
        int rounds = cdb_rounds();
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_I64, "query %zu", w);
        TEST_ASSERT_FMT(maps == (by_map[w] ? 0 : 1) && dense == (by_map[w] ? 1 : 0) && rounds >= 1,
                        "query %zu: %d kept-row maps, %d dense group maps, %d rounds", w, maps, dense, rounds);
        TEST_ASSERT_EQ_I(got->len, want->len);
        for (int64_t g = 0; g < got->len; g++)
            TEST_ASSERT_FMT(((int64_t*)ray_data(got))[g] == ((int64_t*)ray_data(want))[g],
                            "query %zu group %lld", w, (long long)g);
        ray_release(got); ray_release(want);
    }
    PASS();
}

static test_result_t test_cd_bounded_filtered(void) {
    setenv("RAY_CD_SMALL", "0", 1);   /* the kernel's selection path itself */
    test_result_t r = cd_bounded_filtered_run();
    unsetenv("RAY_CD_SMALL");
    return r;
}

/* A selection of at most 65536 kept rows on the bounded kernel's route
 * (the anon watermark a few MB above what is committed): its rows' groups
 * and values are gathered in one dispatch and counted in one set
 * (cd-small-runs, the tick "count-distinct: small selection"), with no
 * kernel round; one row more and the kernel counts.  The counts equal the
 * kernel's own (RAY_CD_SMALL=0) and a group by [k v] counted beforehand:
 * no kept row, one, a morsel's last and next first, a run across morsels,
 * mixed morsels, whole morsels, 65536 rows exactly and 65537; by a key
 * (nulls in key and value), by a composite key (the row map of the kept
 * rows). */
static test_result_t test_cd_small_selection(void) {
    ray_t* setup = ray_eval_str(
        "(do (set i (til 300000))"
        " (set TS (table [k s v a] (list (at (concat [0N] (til 96)) (% i 97)) (at ['p 'q 'r 's 't 'u 'v] (% (* i 13) 7))"
        "   (at (concat [0N] (til 59)) (% (* i 7919) 60)) (% i 5)))) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    /* 60 values (one null) over each group's rows: a value seen many
     * times in a group counts once */
    static const struct { const char* where; int small; } wh[] = {
        { "(< i 0)", 0 },                    /* no row: no group to count */
        { "(== i 1023)", 1 },
        { "(within i [1023 1024])", 1 },
        { "(within i [1000 3100])", 1 },
        { "(== (% (* i 13) 11) 3)", 1 },     /* mixed morsels */
        { "(< i 65536)", 1 },                /* whole morsels */
        { "(within i [5 65540])", 1 },       /* 65536 rows */
        { "(within i [5 65541])", 0 },       /* 65537: the kernel */
        { "(> i 299990)", 1 },
    };
    static const char* by[] = { "k", "[k s]" };
    for (size_t b = 0; b < 2; b++) {
        for (size_t w = 0; w < sizeof(wh) / sizeof(wh[0]); w++) {
            char qs[512], os[512];
            snprintf(qs, sizeof(qs),
                     "(at (select {u: (count (distinct v)) c: (count a) from: TS where: %s by: %s asc: %s}) 'u)",
                     wh[w].where, by[b], by[b]);
            snprintf(os, sizeof(os),
                     "(at (select {n: (count x) from: (select {x: (count a) from: TS where: %s by: %s}) by: %s asc: %s}) 'n)",
                     wh[w].where, b ? "[k s v]" : "[k v]", by[b], by[b]);
            ray_t* want = ray_eval_str(os);
            TEST_ASSERT_FMT(want && !RAY_IS_ERR(want) && want->type == RAY_I64, "oracle %zu/%zu", b, w);
            ray_t* got[2];
            int rounds[2], ticks[2];
            int64_t runs[2];
            for (int off = 0; off < 2; off++) {
                if (off) setenv("RAY_CD_SMALL", "0", 1);
                int64_t watermark = ray_heap_anon_watermark();
                ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() +
                                            (INT64_C(4) << 20));
                int64_t r0 = ray_cd_small_runs();
                g_ray_profile.active = true;
                got[off] = ray_eval_str(qs);
                rounds[off] = cdb_rounds();
                ticks[off] = cdb_ticks("count-distinct: small selection");
                g_ray_profile.active = false;
                g_ray_profile.n = 0;
                runs[off] = ray_cd_small_runs() - r0;
                ray_heap_set_anon_watermark(watermark);
                if (off) unsetenv("RAY_CD_SMALL");
                TEST_ASSERT_FMT(got[off] && !RAY_IS_ERR(got[off]) && got[off]->type == RAY_I64,
                                "query %zu/%zu off %d", b, w, off);
            }
            const bool kept = want->len > 0;   /* else no group: neither counts */
            TEST_ASSERT_FMT(runs[0] == wh[w].small && ticks[0] == wh[w].small &&
                            (wh[w].small || !kept ? rounds[0] == 0 : rounds[0] >= 1),
                            "query %zu/%zu: %lld small runs, %d ticks, %d rounds", b, w,
                            (long long)runs[0], ticks[0], rounds[0]);
            TEST_ASSERT_FMT(runs[1] == 0 && ticks[1] == 0 && (kept ? rounds[1] >= 1 : rounds[1] == 0),
                            "query %zu/%zu route off: %lld small runs, %d rounds", b, w,
                            (long long)runs[1], rounds[1]);
            for (int off = 0; off < 2; off++) {
                TEST_ASSERT_EQ_I(got[off]->len, want->len);
                for (int64_t g = 0; g < want->len; g++)
                    TEST_ASSERT_FMT(((int64_t*)ray_data(got[off]))[g] == ((int64_t*)ray_data(want))[g],
                                    "query %zu/%zu off %d group %lld", b, w, off, (long long)g);
                ray_release(got[off]);
            }
            ray_release(want);
        }
    }
    PASS();
}

/* Every non-agg a count(distinct col) over 65536 kept rows or more: the
 * scatter counts through a group map (cd_scatter_by_map) — the dense cell
 * table for integer keys that span few cells together, else the tuple
 * table, composite or a lone key under memory pressure (a lone key hashes
 * by its own formula, rgid_insert_hash).  A lone key of more than 50 000
 * groups over fewer than 16 M kept rows, where the slices and row map fit, keeps
 * the row map and its kernel (ray_cd_map_preferred): an F64 key, an I64 key
 * whose values and null lie far apart, and a million rows of 100 000 F64
 * keys beside a count.
 * Each query ticks the route it took once, and its counts equal the distinct
 * (key, value) rows counted per key. */
static test_result_t test_cd_group_map_routes(void) {
    ray_t* setup = ray_eval_str(
        "(do (set i (til 200000))"
        " (set GM (table [a b c d e f v] (list (as 'I16 (if (== (% i 11) 0) 0N (% i 5)))"
        "   (if (== (% i 13) 0) 0N (* (% i 5) 1000000007)) (as 'F64 (% i 3)) (% i 4) (as 'F64 (% i 60000))"
        "   (if (== (% i 13) 0) 0N (* (% i 60000) 1000000007))"
        "   (if (== (% i 97) 0) 0N (% (* i 7919) 50021))))) 0)");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    enum { R_DENSE, R_HASHED, R_ROW_MAP };
    static const struct { const char* by; const char* sort; const char* proj; const char* where; int route; } q[] = {
        { "[a d]", "[a d]", "a: a d: d", "", R_DENSE },  /* I16 with a null x I64 */
        { "[b a]", "[b a]", "b: b a: a", "", R_HASHED }, /* far-apart I64 with a null */
        { "[b c]", "[b c]", "b: b c: c", " where: (> v 100)", R_HASHED },
        { "[c d]", "[c d]", "c: c d: d", "", R_HASHED }, /* an F64 key */
        { "e", "'e", "e: e", "", R_ROW_MAP },            /* a lone F64 key */
        { "f", "'f", "f: f", "", R_ROW_MAP },            /* a lone wide I64 key with a null */
    };
    for (size_t k = 0; k < sizeof(q) / sizeof(q[0]); k++) {
        char qs[256], os[512];
        snprintf(qs, sizeof(qs), "(set GMr (select {from: GM by: %s n: (count v) u: (count (distinct v))%s}))",
                 q[k].by, q[k].where);
        g_ray_profile.active = true;
        agg_route_reset();
        ray_t* got = ray_eval_str(qs);
        agg_route_stats_t st = agg_route_stats();
        int dense = cdb_ticks("count-distinct: dense group map");
        int hashed = cdb_ticks("count-distinct: hashed group map");
        int lone = cdb_ticks("count-distinct: lone key on the scatter's routes");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == RAY_TABLE, "query %zu", k);
        ray_release(got);
        TEST_ASSERT_FMT(dense == (q[k].route == R_DENSE) && hashed == (q[k].route == R_HASHED) &&
                        lone == (q[k].route == R_ROW_MAP) &&
                        st.cd_row_map == (q[k].route == R_ROW_MAP ? 1u : 0u),
                        "query %zu: %d dense, %d hashed group maps, %d lone, %llu row-map kernels",
                        k, dense, hashed, lone, (unsigned long long)st.cd_row_map);
        snprintf(os, sizeof(os),
                 "(all (== (at (xasc GMr %s) 'u) (at (xasc (select {from: (distinct (select {from: GM %s v: v%s})) by: %s u: (count v)}) %s) 'u)))",
                 q[k].sort, q[k].proj, q[k].where, q[k].by, q[k].sort);
        ray_t* eq = ray_eval_str(os);
        TEST_ASSERT_FMT(eq && !RAY_IS_ERR(eq) && eq->type == -RAY_BOOL && eq->b8, "query %zu: counts differ", k);
        ray_release(eq);
    }
    /* The reviewer's shape (#2999): a million rows, 100 000 F64 keys, a count
     * beside the count distinct — the row map and its kernel, 1.5x the map
     * there (10.8 ms against 16.7 at 16 workers, 32 against 43 at 2). */
    ray_t* rv = ray_eval_str("(do (set i (til 1000000)) (set RV (table [gf vl] (list (as 'F64 (% (* i 13) 100000))"
                             " (if (== (% i 97) 0) 0N (% (* i 7919) 211))))) 0)");
    TEST_ASSERT_TRUE(rv && !RAY_IS_ERR(rv)); ray_release(rv);
    g_ray_profile.active = true;
    agg_route_reset();
    ray_t* rg = ray_eval_str("(set RVr (select {from: RV by: gf n: (count vl) u: (count (distinct vl))}))");
    agg_route_stats_t rst = agg_route_stats();
    int rmaps = cdb_ticks("count-distinct: dense group map") + cdb_ticks("count-distinct: hashed group map");
    int rlone = cdb_ticks("count-distinct: lone key on the scatter's routes");
    g_ray_profile.active = false;
    g_ray_profile.n = 0;
    TEST_ASSERT_TRUE(rg && !RAY_IS_ERR(rg)); ray_release(rg);
    TEST_ASSERT_FMT(rmaps == 0 && rlone == 1 && rst.cd_row_map == 1,
                    "reviewer shape: %d maps, %d lone, %llu row-map kernels", rmaps, rlone,
                    (unsigned long long)rst.cd_row_map);
    ray_t* req = ray_eval_str("(all (== (at (xasc RVr 'gf) 'u) (at (xasc (select {from: (distinct (select {from: RV gf: gf vl: vl})) by: gf u: (count vl)}) 'gf) 'u)))");
    TEST_ASSERT_TRUE(req && !RAY_IS_ERR(req) && req->type == -RAY_BOOL && req->b8);
    ray_release(req);
    /* A lone key of 1000 groups, which the per-group slices take while they
     * fit (an F64 key: no sampled gate ran before the map), stays on the map
     * when the slices' 16 B a row would not fit: at a watermark a few MB
     * above what is committed.  A million rows rule the few-groups kernel
     * out by room at any worker count (10 B a row against half the room),
     * so the map runs for the memory clause alone. */
    ray_t* gp = ray_eval_str("(do (set i (til 1000000)) (set GP (table [p v] (list (as 'F64 (% (* i 7) 1000))"
                             " (if (== (% i 97) 0) 0N (% (* i 7919) 50021))))) 0)");
    TEST_ASSERT_TRUE(gp && !RAY_IS_ERR(gp)); ray_release(gp);
    ray_t* want = ray_eval_str("(at (xasc (select {from: (distinct (select {from: GP p: p v: v})) by: p u: (count v)}) 'p) 'u)");
    TEST_ASSERT_TRUE(want && !RAY_IS_ERR(want) && want->type == RAY_I64);
    int64_t watermark = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(4) << 20));
    g_ray_profile.active = true;
    bool few = ray_cd_few_groups_kernel_ok(1000000, 1000);
    ray_t* got = ray_eval_str("(at (xasc (select {from: GP by: p n: (count v) u: (count (distinct v))}) 'p) 'u)");
    int hashed = cdb_ticks("count-distinct: hashed group map");
    g_ray_profile.active = false;
    g_ray_profile.n = 0;
    ray_heap_set_anon_watermark(watermark);
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got) && got->type == RAY_I64);
    TEST_ASSERT_FALSE(few);
    TEST_ASSERT_FMT(hashed == 1, "lone F64 key under pressure: %d hashed group maps", hashed);
    TEST_ASSERT_EQ_I(got->len, want->len);
    TEST_ASSERT_EQ_I(got->len, 1000);
    for (int64_t g = 0; g < got->len; g++)
        TEST_ASSERT_FMT(((int64_t*)ray_data(got))[g] == ((int64_t*)ray_data(want))[g], "group %lld", (long long)g);
    ray_release(got); ray_release(want);
    PASS();
}

/* A lone key past 50 000 groups takes the group map where the row map and
 * its kernel would not fit (a watermark a few MB above what is committed):
 * 60 000 F64 keys over 300 000 rows, the tuple table.  And the bounded
 * kernel's chunks: they start at two tasks a worker of 32 K rows and turn to
 * the full chunk once the sets head past cache size — 4 M rows of distinct
 * pairs by [k j] at 4 workers turn after the second chunk.  Each ticks its
 * route once, and the counts equal the distinct (key, value) rows counted
 * per key.  Run at 4 workers; the pool is put back before any assert. */
static test_result_t test_cd_group_map_lone_chunks(void) {
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    bool pool_ok = ray_pool_init_total(4) == RAY_OK;
    ray_t* setup = pool_ok ? ray_eval_str(
        "(do (set i (til 300000)) (set LM (table [e v] (list (as 'F64 (% (* i 7) 60000))"
        " (if (== (% i 97) 0) 0N (% (* i 7919) 50021)))))"
        " (set i (til 4000000)) (set CK (table [k j v w] (list (% i 1000) (% i 7) (% (* i 7919) 1000003) (% (* i 13) 32))))"
        " (set i 0) 0)") : NULL;
    bool setup_ok = setup && !RAY_IS_ERR(setup);
    if (setup && RAY_IS_ERR(setup)) ray_error_free(setup); else if (setup) ray_release(setup);
    /* the lone key, under pressure */
    ray_t* want = setup_ok ? ray_eval_str("(at (xasc (select {from: (distinct (select {from: LM e: e v: v})) by: e u: (count v)}) 'e) 'u)") : NULL;
    bool want_ok = want && !RAY_IS_ERR(want) && want->type == RAY_I64;
    int lone_hashed = -1, lone_rowmap = -1;
    ray_t* got = NULL;
    if (want_ok) {
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(4) << 20));
        g_ray_profile.active = true;
        got = ray_eval_str("(at (xasc (select {from: LM by: e n: (count v) u: (count (distinct v))}) 'e) 'u)");
        lone_hashed = cdb_ticks("count-distinct: hashed group map");
        lone_rowmap = cdb_ticks("count-distinct: lone key on the scatter's routes");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
    }
    bool lone_eq = want_ok && got && !RAY_IS_ERR(got) && got->type == RAY_I64 && got->len == want->len &&
                   got->len == 60000 &&
                   memcmp(ray_data(got), ray_data(want), (size_t)got->len * sizeof(int64_t)) == 0;
    if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
    if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
    /* the chunks, at a watermark 2 GB above what is committed (a host
     * short of room would shrink the tasks, and the full chunk with them,
     * under the small start's 32 MB): every row, small chunks then the full
     * one; a where: keeping a quarter, small chunks (their rows scaled up
     * fourfold, to the full chunk's task rows at most) whose sets stay
     * small; one keeping a 32nd, whose small chunk would hold a full
     * chunk's rows, the full chunk at once */
    static const struct { const char* where; int small, full; int64_t groups; } cq[] = {
        { "", 1, 1, 7000 },
        { " where: (< w 8)", 1, 0, 7000 },
        { " where: (== w 0)", 0, 0, 875 },        /* rows i of 32 i: k of 8 k */
    };
    int csmall[3] = { -1, -1, -1 }, cfull[3] = { -1, -1, -1 }, cdense[3] = { -1, -1, -1 };
    bool chunk_eq[3] = { false, false, false };
    for (int q = 0; q < 3 && setup_ok; q++) {
        char ws[512], gs[512];
        snprintf(ws, sizeof(ws), "(at (xasc (select {from: (distinct (select {from: CK k: k j: j v: v%s})) by: [k j] u: (count v)}) [k j]) 'u)", cq[q].where);
        snprintf(gs, sizeof(gs), "(at (xasc (select {from: CK by: [k j] n: (count v) u: (count (distinct v))%s}) [k j]) 'u)", cq[q].where);
        ray_t* cwant = ray_eval_str(ws);
        bool cwant_ok = cwant && !RAY_IS_ERR(cwant) && cwant->type == RAY_I64;
        ray_t* cgot = NULL;
        if (cwant_ok) {
            int64_t watermark = ray_heap_anon_watermark();
            ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(2) << 30));
            g_ray_profile.active = true;
            cgot = ray_eval_str(gs);
            csmall[q] = cdb_ticks("count-distinct: small chunks");
            cfull[q] = cdb_ticks("count-distinct: full chunks");
            cdense[q] = cdb_ticks("count-distinct: dense group map");
            g_ray_profile.active = false;
            g_ray_profile.n = 0;
            ray_heap_set_anon_watermark(watermark);
        }
        chunk_eq[q] = cwant_ok && cgot && !RAY_IS_ERR(cgot) && cgot->type == RAY_I64 && cgot->len == cwant->len &&
                      cgot->len == cq[q].groups &&
                      memcmp(ray_data(cgot), ray_data(cwant), (size_t)cgot->len * sizeof(int64_t)) == 0;
        if (cgot && RAY_IS_ERR(cgot)) ray_error_free(cgot); else if (cgot) ray_release(cgot);
        if (cwant && RAY_IS_ERR(cwant)) ray_error_free(cwant); else if (cwant) ray_release(cwant);
    }
    ray_t* rm = ray_eval_str("(do (set LM 0) (set CK 0) 0)");
    if (rm && RAY_IS_ERR(rm)) ray_error_free(rm); else if (rm) ray_release(rm);
    ray_error_clear();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pool_ok);
    TEST_ASSERT_TRUE(setup_ok);
    TEST_ASSERT_TRUE(want_ok);
    TEST_ASSERT_FMT(lone_hashed == 1 && lone_rowmap == 0, "lone key under pressure: %d hashed maps, %d row maps",
                    lone_hashed, lone_rowmap);
    TEST_ASSERT_TRUE(lone_eq);
    for (int q = 0; q < 3; q++) {
        TEST_ASSERT_FMT(csmall[q] == cq[q].small && cfull[q] == cq[q].full && cdense[q] == 1,
                        "chunks%s: %d small starts, %d full-chunk switches, %d dense maps",
                        cq[q].where, csmall[q], cfull[q], cdense[q]);
        TEST_ASSERT_FMT(chunk_eq[q], "chunks%s: counts", cq[q].where);
    }
    PASS();
}

/* The lone-key gate weighs the value column the scatter's routes would
 * flatten: over a parted table of two partitions, 60 000 F64 keys (no key
 * the bounded kernel reads, so no earlier gate) and their value column, the
 * row map and its kernel take 24 B a row and 8 more for each column they
 * flatten from parts — 40 B a row here, the value's 8 counted.  At a room
 * of 78 B a row half of it holds 39: the value's bytes do not fit, and the
 * group map's tuple table counts the groups; without them (32) the row map
 * would.  The counts equal the distinct (key, value) rows counted per key,
 * over the table before it was stored. */
static test_result_t test_cd_group_map_parted_value(void) {
#ifndef RAY_OS_WINDOWS
    enum { PV_ROWS = 2000000 };
    /* 4 workers: the bytes the grouping commits before the gate grow with
     * the pool, and past 28 MB here they would make the slices short with
     * or without the value's 8 B a row */
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    bool pool_ok = ray_pool_init_total(4) == RAY_OK;
    ray_t* r = pool_ok ? ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_cdpv\") (set i (til 2000000)) "
                                  "(set PT (table [e v] (list (as 'F64 (% (* i 7) 60000)) (if (== (% i 97) 0) 0N (% (* i 7919) 50021))))) "
                                  "(set i 0) "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_cdpv/p/2024.01.01/t/\" (take PT 1000000) \"/tmp/rf_agg_contract_cdpv/p/.sym\") "
                                  "(.db.splayed.set \"/tmp/rf_agg_contract_cdpv/p/2024.01.02/t/\" (take PT -1000000) \"/tmp/rf_agg_contract_cdpv/p/.sym\") "
                                  "(set PP (.db.parted.get \"/tmp/rf_agg_contract_cdpv/p/\" 't)) 0)")) : NULL;
    bool setup_ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_t* want = setup_ok ? ray_eval_str("(at (xasc (select {from: (distinct (select {from: PT e: e v: v})) by: e u: (count v)}) 'e) 'u)") : NULL;
    bool want_ok = want && !RAY_IS_ERR(want) && want->type == RAY_I64;
    int hashed = -1, lone = -1;
    ray_t* got = NULL;
    if (want_ok) {
        /* half the room 39 B a row: the row map's 24, the key's 8 and the
         * value's 8 (40) do not fit; without the value's (32) they would */
        int64_t watermark = ray_heap_anon_watermark();
        ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (int64_t)PV_ROWS * 78);
        g_ray_profile.active = true;
        got = ray_eval_str("(at (xasc (select {from: PP by: e n: (count v) u: (count (distinct v))}) 'e) 'u)");
        hashed = cdb_ticks("count-distinct: hashed group map");
        lone = cdb_ticks("count-distinct: lone key on the scatter's routes");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
    }
    bool got_ok = got && !RAY_IS_ERR(got) && got->type == RAY_I64;
    bool eq = want_ok && got_ok && got->len == 60000 && got->len == want->len &&
              memcmp(ray_data(got), ray_data(want), (size_t)got->len * sizeof(int64_t)) == 0;
    if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
    if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
    r = ray_eval_str(ray_test_tmp("(do (set PP 0) (set PT 0) (.sys.exec \"rm -rf /tmp/rf_agg_contract_cdpv\") 0)"));
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pool_ok);
    TEST_ASSERT_TRUE(setup_ok);
    TEST_ASSERT_TRUE(want_ok);
    TEST_ASSERT_TRUE(got_ok);
    TEST_ASSERT_FMT(hashed == 1 && lone == 0, "parted value: %d hashed group maps, %d scatter routes", hashed, lone);
    TEST_ASSERT_TRUE(eq);
#endif
    PASS();
}

/* Every count distinct of query q (its output names u0..) against the
 * distinct (key, value) rows of the projected table counted per key: the
 * same groups, sorted by the keys, equal counts.  *groups receives the
 * groups, *one and *many whether a count of 1 and one past 1 were met. */
static int cdk_bad_col;   /* the column the last cdk_same found different */

static bool cdk_same(const char* q, const char* by, const char* proj, const char* where,
                     const char* const* vals, int nv, int64_t* groups, bool* one, bool* many) {
    cdk_bad_col = -1;
    char qs[512];
    snprintf(qs, sizeof(qs), "(set CKr (xasc %s %s))", q, by);
    ray_t* got = ray_eval_str(qs);
    bool ok = got && !RAY_IS_ERR(got);
    if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
    for (int j = 0; j < nv && ok; j++) {
        char ws[512], gs[64];
        snprintf(ws, sizeof(ws), "(at (xasc (select {from: (distinct (select {from: KP %s v: %s%s})) by: %s u: (count v)}) %s) 'u)",
                 proj, vals[j], where, by, by);
        snprintf(gs, sizeof(gs), "(at CKr 'u%d)", j);
        ray_t* want = ray_eval_str(ws);
        ray_t* have = ray_eval_str(gs);
        ok = want && !RAY_IS_ERR(want) && want->type == RAY_I64 && have && !RAY_IS_ERR(have) &&
             have->type == RAY_I64 && have->len == want->len &&
             memcmp(ray_data(have), ray_data(want), (size_t)want->len * sizeof(int64_t)) == 0;
        if (!ok) cdk_bad_col = j;
        if (ok) {
            *groups = want->len;
            for (int64_t g = 0; g < want->len; g++) {
                int64_t u = ((const int64_t*)ray_data(want))[g];
                if (u == 1) *one = true;
                if (u > 1) *many = true;
            }
        }
        if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
        if (have && RAY_IS_ERR(have)) ray_error_free(have); else if (have) ray_release(have);
    }
    return ok;
}

/* Every non-agg a count(distinct col) over 65536 groups and more:
 * counted by key partitions (ray_cd_keyed), each query ticking the route
 * once, and every count equal to the distinct (key, value) rows of the
 * projected table counted per key — one key (with a null group) and two
 * (an I64 and a DATE), wide I64 values with nulls, I16 and DATE values, a
 * where:, four count distincts of one select, a SYM key with SYM and F64
 * values (NaNs of two payloads, -0.0 and 0.0).  Keyed [b a], most groups
 * of a partition share their first key cell with others there, so a group
 * is told by both cells.  Row 0 is key 0, value 0 and nowhere else: a pair
 * the first row of a task brings, whatever the task's cache of pairs seen a
 * moment ago starts as.  Under a budget far below the sets the partitions
 * take several rounds (as many as CDB_MAX_ROUNDS and the one the projection
 * may add), with the same counts; and over the table stored encoded, its
 * columns past the kept budget, the kernel reads keys and values by range.
 * Over a parted table
 * the key is a parted I64 or SYM (and the partition date, a MAPCOMMON
 * key, with an I64 takes another route, the counts the same).  A key holding most rows declines the route (its partition would
 * be one worker's), from the first rows or after the budget has trimmed
 * its partition, and the counts stay those of the oracle; a table sorted
 * by its key, a chunk all of one key holding a tenth of the rows, keeps
 * the route.  Run at 4 workers;
 * the pool is put back before any assert. */
static test_result_t test_cd_keyed_partitions(void) {
#ifndef RAY_OS_WINDOWS
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    bool pool_ok = ray_pool_init_total(4) == RAY_OK;
    {   /* f: NaNs of two payloads, -0.0 and 0.0 among a few values; fo
         * the same values as count distinct tells them (one NaN, 0.0 for
         * -0.0), the oracle's */
        ray_t* f = ray_vec_new(RAY_F64, 400000);
        ray_t* fo = ray_vec_new(RAY_F64, 400000);
        f->len = fo->len = 400000;
        for (int64_t i = 0; i < 400000; i++) {
            uint64_t u;
            double d = (double)((i / 7) % 5) * 0.5;
            memcpy(&u, &d, 8);
            if (i % 13 == 0) u = UINT64_C(0x8000000000000000);
            else if (i % 13 == 1) u = 0;
            else if (i % 17 == 0) u = UINT64_C(0x7ff8000000000000);
            else if (i % 19 == 0) u = UINT64_C(0x7ff8000000000001);
            memcpy(&((double*)ray_data(f))[i], &u, 8);
            if (u == UINT64_C(0x8000000000000000)) u = 0;
            if (u == UINT64_C(0x7ff8000000000001)) u = UINT64_C(0x7ff8000000000000);
            memcpy(&((double*)ray_data(fo))[i], &u, 8);
        }
        ray_env_set(ray_sym_intern("cdkf", 4), f);
        ray_env_set(ray_sym_intern("cdkfo", 5), fo);
        ray_release(f);
        ray_release(fo);
    }
    ray_t* r = pool_ok ? ray_eval_str(
        "(do (set i (til 400000))"
        " (set KP (table [a b v w x z s sv f fo] (list (if (== (% i 1009) 5) 0N (% (* i 7919) 160001))"
        "   (as 'DATE (% (div i 7) 3)) (% (div i 1000) 3) (if (== (% i 7) 3) 0N (* (% i 4) 1000000007))"
        "   (as 'I16 (% i 5)) (div i 160001) (as 'SYM (as 'STR (% (* i 6007) 160001)))"
        "   (as 'SYM (as 'STR (+ 5000000 (% (div i 3) 3000)))) cdkf cdkfo)))"
        " (set i 0) (set cdkf 0) (set cdkfo 0) 0)") : NULL;
    bool setup_ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    static const char* const v2[] = { "v", "w" };
    static const char* const v1[] = { "w" };
    static const char* const v4[] = { "v", "w", "x", "b" };
    static const char* const vz[] = { "z", "x" };
    static const char* const vsf[] = { "sv", "fo" };
    static const struct { const char* q; const char* by; const char* proj; const char* where;
                          const char* const* vals; int nv; } qs[] = {
        { "(select {from: KP by: a n: (count v) u0: (count (distinct v)) u1: (count (distinct w))})",
          "'a", "a: a", "", v2, 2 },
        { "(select {from: KP by: [a b] n: (count x) u0: (count (distinct w))})",
          "[a b]", "a: a b: b", "", v1, 1 },
        { "(select {from: KP by: [b a] n: (count x) u0: (count (distinct w)) where: (> x 0)})",
          "[b a]", "b: b a: a", " where: (> x 0)", v1, 1 },
        { "(select {from: KP by: a s: (sum x) u0: (count (distinct v)) u1: (count (distinct w)) u2: (count (distinct x)) u3: (count (distinct b))})",
          "'a", "a: a", "", v4, 4 },
        { "(select {from: KP by: a n: (count z) u0: (count (distinct z)) u1: (count (distinct x))})",
          "'a", "a: a", "", vz, 2 },
        { "(select {from: KP by: s n: (count v) u0: (count (distinct sv)) u1: (count (distinct f))})",
          "'s", "s: s", "", vsf, 2 },
    };
    enum { NQ = sizeof(qs) / sizeof(qs[0]) };
    bool same[3][NQ];
    int ticks[3][NQ], rounds[3][NQ], bad[3][NQ];
    int64_t groups[NQ];
    bool one[NQ], many[NQ];
    memset(same, 0, sizeof(same));
    memset(groups, 0, sizeof(groups));
    memset(one, 0, sizeof(one));
    memset(many, 0, sizeof(many));
    bool enc_ok = false;
    /* mode 0: in memory; 1: under a budget far below the sets; 2: stored
     * encoded, read by range */
    for (int mode = 0; mode < 3 && setup_ok; mode++) {
        if (mode == 2) {
            r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_cdk\")"
                " (.db.splayed.set \"/tmp/rf_agg_contract_cdk/t/\" KP {compress: true})"
                " (set KM KP) (set KP (.db.splayed.get \"/tmp/rf_agg_contract_cdk/t/\")) 0)"));
            enc_ok = r && !RAY_IS_ERR(r);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            ray_t* T = enc_ok ? ray_eval_str("KP") : NULL;
            ray_col_meta_t m;
            enc_ok = T && !RAY_IS_ERR(T) && ray_table_col_meta(T, ray_sym_intern("a", 1), &m) && m.enc &&
                     ray_table_col_meta(T, ray_sym_intern("w", 1), &m) && m.enc;
            if (T && RAY_IS_ERR(T)) ray_error_free(T); else if (T) ray_release(T);
            if (!enc_ok) break;
            ray_enccol_test_kept_limit(4096);   /* no column's decode is kept: read by range */
        }
        for (int k = 0; k < NQ; k++) {
            int64_t watermark = ray_heap_anon_watermark();
            if (mode == 1)
                ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(2) << 20));
            if (mode == 2) ray_enccol_cache_trim();
            g_ray_profile.active = true;
            char qs1[512];
            snprintf(qs1, sizeof(qs1), "(set CKg %s)", qs[k].q);
            ray_t* g = ray_eval_str(qs1);
            ticks[mode][k] = cdb_ticks("count-distinct: keyed partitions");
            rounds[mode][k] = cdb_ticks("count-distinct: keyed round");
            g_ray_profile.active = false;
            g_ray_profile.n = 0;
            ray_heap_set_anon_watermark(watermark);
            if (g && RAY_IS_ERR(g)) ray_error_free(g); else if (g) ray_release(g);
            ray_enccol_test_kept_limit(0);
            if (mode == 2) {   /* the oracle over the rows in memory */
                r = ray_eval_str("(do (set KE KP) (set KP KM) 0)");
                if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            }
            same[mode][k] = cdk_same("CKg", qs[k].by, qs[k].proj, qs[k].where, qs[k].vals, qs[k].nv,
                                     &groups[k], &one[k], &many[k]);
            bad[mode][k] = cdk_bad_col;
            if (mode == 2) {
                r = ray_eval_str("(do (set KP KE) (set KE 0) 0)");
                if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
                ray_enccol_test_kept_limit(4096);
            }
        }
    }
    ray_enccol_test_kept_limit(0);
    /* a parted table (a SYM key; the partition date, a MAPCOMMON key,
     * groups by partition, not by this route);
     * then a key holding most rows, at once and only after the first
     * round's trims; and a table sorted by its key, its last chunk short */
    static const char* const vws[] = { "w", "sv" };
    static const char* const vwf[] = { "w", "fo" };
    static const char* const vwv[] = { "w", "v" };
    enum { KEYED, DECLINED, DECLINED_TRIMMED, ANY };
    static const struct { const char* setup; const char* q; const char* by; const char* proj;
                          const char* const* vals; int nv; int want; bool tight; } xs[] = {
        { NULL, "(select {from: KP by: a n: (count v) u0: (count (distinct w)) u1: (count (distinct sv))})",
          "'a", "a: a", vws, 2, KEYED, false },
        { NULL, "(select {from: KP by: [date a] n: (count v) u0: (count (distinct w)) u1: (count (distinct f))})",
          "[date a]", "date: date a: a", vwf, 2, ANY, false },   /* counted per partition */
        { NULL, "(select {from: KP by: s n: (count v) u0: (count (distinct w)) u1: (count (distinct v))})",
          "'s", "s: s", vwv, 2, KEYED, false },
        /* key 0 on 1 M of the 1.07 M rows */
        { "(do (set i (til 1070000)) (set KP (table [k v w] (list (if (< i 70000) i 0) i (% i 1000)))) (set i 0) 0)",
          "(select {from: KP by: k n: (count v) u0: (count (distinct v)) u1: (count (distinct w))})",
          "'k", "k: k", v2, 2, DECLINED, false },
        /* 150 000 keys over the first 500 000 rows, then key 150179 on
         * the 700 000 left: the budget trims partitions before it comes,
         * from the top, and its partition is the top one (63 of 64 at 4
         * workers and 150 001 groups) */
        { "(do (set i (til 1200000)) (set KP (table [k v w] (list (if (< i 500000) (+ 1 (% i 150000)) 150179) i (% i 1000)))) (set i 0) 0)",
          "(select {from: KP by: k n: (count v) u0: (count (distinct v)) u1: (count (distinct w))})",
          "'k", "k: k", v2, 2, DECLINED_TRIMMED, true },
        /* sorted by the key: key 0 on the first 100 000 rows (a chunk of
         * its rows alone under the budget, a tenth of the table), then
         * ten rows a key, the last key three */
        { "(do (set i (til 1100003)) (set KP (table [k v w] (list (if (< i 100000) 0 (+ 1 (div (- i 100000) 10))) (% i 7) (% (* i 7919) 1000003)))) (set i 0) 0)",
          "(select {from: KP by: k n: (count v) u0: (count (distinct v)) u1: (count (distinct w))})",
          "'k", "k: k", v2, 2, KEYED, true },
    };
    enum { NX = sizeof(xs) / sizeof(xs[0]) };
    bool xsame[NX];
    int xticks[NX], xdecl[NX], xtrim[NX], xbad[NX];
    bool xset[NX];
    memset(xsame, 0, sizeof(xsame));
    memset(xset, 0, sizeof(xset));
    bool parted_ok = false;
    if (enc_ok) {
        r = ray_eval_str(ray_test_tmp("(do (.sys.exec \"rm -rf /tmp/rf_agg_contract_cdkp\")"
            " (.db.splayed.set \"/tmp/rf_agg_contract_cdkp/2024.01.01/t/\" (take KM 200000) \"/tmp/rf_agg_contract_cdkp/.sym\")"
            " (.db.splayed.set \"/tmp/rf_agg_contract_cdkp/2024.01.02/t/\" (take KM -200000) \"/tmp/rf_agg_contract_cdkp/.sym\")"
            " (set KP (.db.parted.get \"/tmp/rf_agg_contract_cdkp/\" 't)) 0)"));
        parted_ok = r && !RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    }
    for (int k = 0; k < NX && parted_ok; k++) {
        xset[k] = true;
        if (xs[k].setup) {
            r = ray_eval_str(xs[k].setup);
            xset[k] = r && !RAY_IS_ERR(r);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        }
        int64_t watermark = ray_heap_anon_watermark();
        if (xs[k].tight)
            ray_heap_set_anon_watermark(ray_heap_anon_committed() - ray_heap_anon_reusable() + (INT64_C(2) << 20));
        g_ray_profile.active = true;
        char qs1[512];
        snprintf(qs1, sizeof(qs1), "(set CKg %s)", xs[k].q);
        ray_t* g = ray_eval_str(qs1);
        xticks[k] = cdb_ticks("count-distinct: keyed partitions");
        xdecl[k] = cdb_ticks("count-distinct: keyed partitions declined, one key dominates");
        xtrim[k] = cdb_ticks("count-distinct: keyed partitions left to the next round");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_heap_set_anon_watermark(watermark);
        if (g && RAY_IS_ERR(g)) ray_error_free(g); else if (g) ray_release(g);
        int64_t xg = 0;
        bool o1 = false, o2 = false;
        xsame[k] = cdk_same("CKg", xs[k].by, xs[k].proj, "", xs[k].vals, xs[k].nv, &xg, &o1, &o2);
        xbad[k] = cdk_bad_col;
    }
    r = ray_eval_str(ray_test_tmp("(do (set KP 0) (set KM 0) (set CKg 0) (set CKr 0) (.sys.exec \"rm -rf /tmp/rf_agg_contract_cdk /tmp/rf_agg_contract_cdkp\") 0)"));
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pool_ok);
    TEST_ASSERT_TRUE(setup_ok);
    TEST_ASSERT_TRUE(enc_ok);
    for (int mode = 0; mode < 3; mode++)
        for (int k = 0; k < NQ; k++) {
            TEST_ASSERT_FMT(ticks[mode][k] == 1 &&
                            (mode == 1 ? rounds[mode][k] >= 2 && rounds[mode][k] <= 4 : rounds[mode][k] == 1),
                            "mode %d query %d: %d keyed routes, %d rounds", mode, k, ticks[mode][k], rounds[mode][k]);
            TEST_ASSERT_FMT(same[mode][k], "mode %d query %d: counts differ (u%d)", mode, k, bad[mode][k]);
        }
    for (int k = 0; k < NQ; k++)
        TEST_ASSERT_FMT(groups[k] > 65536 && one[k] && many[k],
                        "query %d: %lld groups, counts of 1 %d, past 1 %d", k, (long long)groups[k], one[k], many[k]);
    TEST_ASSERT_TRUE(parted_ok);
    for (int k = 0; k < NX; k++) {
        TEST_ASSERT_FMT(xset[k], "query x%d: setup failed", k);
        TEST_ASSERT_FMT(xs[k].want == ANY ||
                        (xs[k].want == KEYED ? xticks[k] == 1 && xdecl[k] == 0
                                             : xticks[k] == 0 && xdecl[k] == 1 &&
                                               (xs[k].want == DECLINED || xtrim[k] >= 1)),
                        "query x%d: %d keyed routes, %d declined, %d trims", k, xticks[k], xdecl[k], xtrim[k]);
        TEST_ASSERT_FMT(xsame[k], "query x%d: counts differ (u%d)", k, xbad[k]);
    }
#endif
    PASS();
}

/* A group key that reads its one SYM column only through strlen is
 * evaluated row by row, each length from the column's domain, where the
 * rows are not coded by value first (the derived key's per-value route,
 * its tick "values grouped"): the bare length always, arithmetic over it
 * when no row it reads is empty (an empty cell's length is null).  Over
 * empty cells the arithmetic key keeps the per-value route, as does a key
 * reading the strings themselves.  An encoded column's directory says
 * whether a cell is empty.  Either way the groups are those of the key
 * projected first. */
static test_result_t test_len_key_rowwise(void) {
    ray_t* setup = ray_eval_str(
        "(do (set i (til 20000))"
        " (set W (concat [\"\"] (map (fn [k] (format \"w%-%\" k (* k (* k k)))) (til 36))))"
        " (set TL (table [s v] (list (as 'SYM (at W (% (* i 7) 37))) (% i 11)))) 0)");
    TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "setup: %s", ray_error_msg());
    ray_release(setup);
    static const struct { const char* q; const char* o; bool per_value; } cs[] = {
        /* arithmetic over the lengths, the empty rows filtered out */
        { "(set R (select {from: TL by: {b: (* (floor (/ (strlen s) 5.0)) 5)} c: (count v) sv: (sum v)"
          " where: (!= s \"\") asc: b}))",
          "(set O (select {from: (select {from: TL b: (* (floor (/ (strlen s) 5.0)) 5) v: v where: (!= s \"\")})"
          " by: b c: (count v) sv: (sum v) asc: b}))", false },
        /* the bare length, empty rows included */
        { "(set R (select {from: TL by: {b: (strlen s)} c: (count v) sv: (sum v) asc: b}))",
          "(set O (select {from: (select {from: TL b: (strlen s) v: v}) by: b c: (count v) sv: (sum v) asc: b}))",
          false },
        /* arithmetic over the lengths, empty rows included */
        { "(set R (select {from: TL by: {b: (- (strlen s) (% (strlen s) 3))} c: (count v) sv: (sum v) asc: b}))",
          "(set O (select {from: (select {from: TL b: (- (strlen s) (% (strlen s) 3)) v: v})"
          " by: b c: (count v) sv: (sum v) asc: b}))", true },
    };
    for (size_t q = 0; q < sizeof(cs) / sizeof(cs[0]); q++) {
        g_ray_profile.n = 0;
        g_ray_profile.active = true;
        ray_t* got = ray_eval_str(cs[q].q);
        int dk = cdb_ticks("derived key: values grouped");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "query %zu", q);
        ray_release(got);
        TEST_ASSERT_FMT(cs[q].per_value ? dk == 1 : dk == 0, "query %zu: %d per-value groupings", q, dk);
        ray_t* want = ray_eval_str(cs[q].o);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "oracle %zu", q);
        ray_release(want);
        ray_t* same = ray_eval_str("(and (> (count R) 1) (== (count R) (count O)) (all (== (at R 'b) (at O 'b)))"
                                   " (all (== (at R 'c) (at O 'c))) (all (== (at R 'sv) (at O 'sv))))");
        TEST_ASSERT_FMT(same && same->type == -RAY_BOOL && same->b8, "query %zu: groups differ", q);
        ray_release(same);
    }
    /* the strings themselves: coded by value */
    g_ray_profile.n = 0;
    g_ray_profile.active = true;
    ray_t* sub = ray_eval_str("(count (select {from: TL by: {p: (substr s 0 3)} c: (count v)}))");
    int dk = cdb_ticks("derived key: values grouped");
    g_ray_profile.active = false;
    g_ray_profile.n = 0;
    TEST_ASSERT_TRUE(sub && !RAY_IS_ERR(sub));
    ray_release(sub);
    TEST_ASSERT_EQ_I(dk, 1);
    /* an encoded column: its directory tells whether a cell is empty (the
     * count of its null ids, the empty string's), the column is not read for it */
    ray_t* sv = ray_eval_str(ray_test_tmp(
        "(do (.sys.exec \"rm -rf /tmp/rayforce_test_lenkey\")"
        " (.db.splayed.set \"/tmp/rayforce_test_lenkey/\" (table [s f v] (list (at TL 's)"
        " (as 'SYM (at (drop W 1) (% (* i 5) 36))) (at TL 'v))) {compress: true})"
        " (set TE (.db.splayed.get \"/tmp/rayforce_test_lenkey/\")) 0)"));
    TEST_ASSERT_FMT(sv && !RAY_IS_ERR(sv), "save: %s", ray_error_msg());
    ray_release(sv);
    static const struct { const char* q; const char* o; int dk, dir; } es[] = {
        /* no empty cell (f): row-wise, by the directory */
        { "(set R (select {from: TE by: {b: (- (strlen f) (% (strlen f) 3))} c: (count v) sv: (sum v) asc: b}))",
          "(set O (select {from: (select {from: TE b: (- (strlen f) (% (strlen f) 3)) v: v})"
          " by: b c: (count v) sv: (sum v) asc: b}))", 0, 1 },
        /* empty cells (s): per value */
        { "(set R (select {from: TE by: {b: (- (strlen s) (% (strlen s) 3))} c: (count v) sv: (sum v) asc: b}))",
          "(set O (select {from: (select {from: TE b: (- (strlen s) (% (strlen s) 3)) v: v})"
          " by: b c: (count v) sv: (sum v) asc: b}))", 1, 0 },
    };
    for (size_t q = 0; q < sizeof(es) / sizeof(es[0]); q++) {
        g_ray_profile.n = 0;
        g_ray_profile.active = true;
        ray_t* got = ray_eval_str(es[q].q);
        int pv = cdb_ticks("derived key: values grouped");
        int dir = cdb_ticks("derived key: lengths row-wise, no empty cell by the directory");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "encoded query %zu", q);
        ray_release(got);
        TEST_ASSERT_FMT(pv == es[q].dk && dir == es[q].dir, "encoded query %zu: %d per value, %d by the directory",
                        q, pv, dir);
        ray_t* want = ray_eval_str(es[q].o);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "encoded oracle %zu", q);
        ray_release(want);
        ray_t* same = ray_eval_str("(and (> (count R) 1) (== (count R) (count O)) (all (== (at R 'b) (at O 'b)))"
                                   " (all (== (at R 'c) (at O 'c))) (all (== (at R 'sv) (at O 'sv))))");
        TEST_ASSERT_FMT(same && same->type == -RAY_BOOL && same->b8, "encoded query %zu: groups differ", q);
        ray_release(same);
    }
    ray_release(ray_eval_str(ray_test_tmp("(do (set TE 0) (.sys.exec \"rm -rf /tmp/rayforce_test_lenkey\"))")));
    ray_release(ray_eval_str("(do (set TL 0) (set R 0) (set O 0) (set W 0) (set i 0))"));
    PASS();
}

/* A group of most of the rows is counted over the whole pool, the others
 * one task per group: over 1.5 M rows in 5001 groups, group 0 holds 1 M
 * rows, more than twice a worker's share at 4 workers.  A sample of the
 * group's values picks the form: thousands of values go to value buckets
 * (cd_big_group), a few to per-worker tables (cd_big_few).  The operands are
 * expressions over the columns, which the per-group slices count (a plain
 * column with one dominant group goes to the bounded kernel):
 *   buckets: wide values with nulls and a 0 (v is 0 at row 600011); the
 *     same as F64 with a -0.0 beside the 0.0 (one value, as the dedup's key
 *     folds them); a SYM of 5000 symbols, whose domain is small enough that
 *     the bucket tables are capped at twice it (sym_cap_bound);
 *   few: seven codes; a SYM of seven symbols; a BOOL; a U8 with a 0;
 *   few, then buckets: 30000 values in the group's first rows, 0 after —
 *     the sample sees a few hundred, a worker's table fills and the group
 *     goes to the buckets.
 * Each count equals the distinct (k, value) rows counted per k, and took
 * its forms once. */
static test_result_t test_cd_large_group_pool(void) {
    /* the ticks of each form: buckets, per-worker tables, per-worker tables
     * passed to buckets */
    static const struct { const char* x; int big, few, fb; } cs[] = {
        { "(* v 2)", 1, 0, 0 }, { "(* f 2.0)", 1, 0, 0 }, { "(if (> w 3) s s2)", 1, 0, 0 },
        { "(* w 3)", 0, 1, 0 }, { "(if (> w 3) a b)", 0, 1, 0 }, { "(> v 300000)", 0, 1, 0 },
        { "(as 'U8 (* w 40))", 0, 1, 0 }, { "(if (< r 30000) r 0)", 1, 0, 1 },
    };
    enum { NC = sizeof(cs) / sizeof(cs[0]) };
    bool eq[NC] = { false };
    int big[NC], few[NC], fb[NC];
    for (int c = 0; c < NC; c++) big[c] = few[c] = fb[c] = -1;
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    bool pool_ok = ray_pool_init_total(4) == RAY_OK;
    ray_t* r = pool_ok ? ray_eval_str(
        "(do (set i (til 1500000)) "
        "(set W (map (fn [x] (format \"s%\" x)) (til 5000))) "
        "(set TB (table [k v w f s s2 a b r] (list (if (< i 1000000) 0 (+ 1 (% i 5000))) "
        "  (if (== (% i 89) 0) 0N (% (* i 7919) 600011)) (% i 7) "
        "  (if (== (% i 1013) 0) -0.0 (as 'F64 (if (== (% i 89) 0) 0N (% (* i 7919) 600011)))) "
        "  (as 'SYM (at W (% (* i 7919) 5000))) (as 'SYM (at W (% (* i 104729) 5000))) "
        "  (as 'SYM (at W (% i 7))) (as 'SYM (at W (+ 7 (% i 5)))) i))) (set i 0) (set W 0) 0)") : NULL;
    bool setup_ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    /* the SYM operand's domain: small enough for the bucket tables' cap */
    int64_t sym_dc = -1;
    ray_t* sv = setup_ok ? ray_eval_str("(if (> (at TB 'w) 3) (at TB 's) (at TB 's2))") : NULL;
    if (sv && !RAY_IS_ERR(sv) && RAY_IS_SYM(sv->type)) sym_dc = ray_sym_domain_count(ray_sym_vec_domain(sv));
    if (sv && RAY_IS_ERR(sv)) ray_error_free(sv); else if (sv) ray_release(sv);
    for (int c = 0; c < NC && setup_ok; c++) {
        char q[256];
        snprintf(q, sizeof(q), "(at (xasc (select {from: (distinct (select {from: TB k: k x: %s})) by: k u: (count x)}) 'k) 'u)", cs[c].x);
        ray_t* want = ray_eval_str(q);
        snprintf(q, sizeof(q), "(at (xasc (select {from: TB by: k u: (count (distinct %s))}) 'k) 'u)", cs[c].x);
        g_ray_profile.active = true;
        ray_t* got = ray_eval_str(q);
        big[c] = cdb_ticks("count-distinct: large group over the pool");
        few[c] = cdb_ticks("count-distinct: large group of few values over the pool");
        fb[c] = cdb_ticks("count-distinct: large group of few values passed to buckets");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        eq[c] = want && !RAY_IS_ERR(want) && want->type == RAY_I64 && want->len == 5001 &&
                got && !RAY_IS_ERR(got) && got->type == RAY_I64 && got->len == want->len &&
                memcmp(ray_data(got), ray_data(want), (size_t)got->len * sizeof(int64_t)) == 0;
        if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
        if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
    }
    r = ray_eval_str("(set TB 0)");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pool_ok);
    TEST_ASSERT_TRUE(setup_ok);
    TEST_ASSERT_FMT(sym_dc >= 5000 && sym_dc <= 65536, "SYM operand domain %lld", (long long)sym_dc);
    for (int c = 0; c < NC; c++) {
        TEST_ASSERT_FMT(big[c] == cs[c].big && few[c] == cs[c].few && fb[c] == cs[c].fb,
                        "%s: %d bucket, %d per-worker, %d passed-on counts", cs[c].x, big[c], few[c], fb[c]);
        TEST_ASSERT_FMT(eq[c], "%s: counts", cs[c].x);
    }
    PASS();
}

/* Cell-by-cell maps of long vectors run over the pool: fill (I64 and I32)
 * and min against an atom.  At 4 workers (the pool is pinned, so a host of
 * one cpu dispatches too), over 300 000 rows with nulls, each equals its
 * cell-wise form and took the pool once. */
static bool pool_vec_same(ray_t* a, ray_t* b) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b) || a->type != b->type || a->len != b->len) return false;
    size_t esz = ray_sym_elem_size(a->type, a->attrs);
    return esz && memcmp(ray_data(a), ray_data(b), (size_t)a->len * esz) == 0;
}

static test_result_t test_pool_elementwise_routes(void) {
    static const struct { const char* got; const char* want; } cs[] = {
        { "(fill 5 fw)", "(if (nil? fw) 5 fw)" },
        { "(fill (as 'I32 5) (as 'I32 fw))", "(as 'I32 (if (nil? fw) 5 fw))" },
        { "(min fw 5)", "(if (nil? fw) 0Nl (if (< fw 5) fw 5))" },
    };
    enum { NC = sizeof(cs) / sizeof(cs[0]) };
    bool same[NC] = { false };
    int ticks[NC] = { 0 };
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    ray_pool_destroy();
    bool pool_ok = ray_pool_init_total(4) == RAY_OK;
    ray_t* r = pool_ok ? ray_eval_str("(do (set fw (if (== 0 (% (til 300000) 7)) 0Nl (til 300000))) 0)") : NULL;
    bool setup_ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    for (int i = 0; i < NC && setup_ok; i++) {
        /* the operands first, so only the call under test is timed */
        ray_t* want = ray_eval_str(cs[i].want);
        g_ray_profile.active = true;
        g_ray_profile.n = 0;
        ray_t* got = ray_eval_str(cs[i].got);
        ticks[i] = cdb_ticks("eval: fill / min / max over the pool");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        same[i] = pool_vec_same(got, want);
        if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
        if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
    }
    r = ray_eval_str("(set fw 0)");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    TEST_ASSERT_TRUE(pool_ok);
    TEST_ASSERT_TRUE(setup_ok);
    for (int i = 0; i < NC; i++) {
        TEST_ASSERT_FMT(same[i], "%s: values", cs[i].got);
        TEST_ASSERT_FMT(ticks[i] == 1, "%s: %d pooled maps", cs[i].got, ticks[i]);
    }
    PASS();
}

/* The two fills test/rfl/collection/wide_atomic_results.rfl times (#3186),
 * over its 500000-cell operands, with the route each takes: under a pool
 * of 4 the I64 vector is one typed pass over the pool (one tick) and the
 * LIST keeps the boxed mapper (no tick, a LIST of i64 atoms holding the
 * typed cells); with no workers (a total of 1) the typed pass runs on
 * this thread, its cells the same, and records no tick, so a serial run
 * cannot pass for a pooled one. */
typedef struct {
    uint32_t workers;           /* total workers the pool reported */
    int      ticks[2];          /* pooled maps: typed, boxed */
    int8_t   type[2];
    int64_t  len[2];
    bool     typed_cells;       /* typed cells equal BIG's */
    bool     boxed_cells;       /* each boxed cell an i64 atom of the typed cell */
} fill_route_t;

static void fill_route_run(uint32_t total, fill_route_t* o) {
    memset(o, 0, sizeof *o);
    ray_pool_destroy();
    if (ray_pool_init_total(total) != RAY_OK) return;
    o->workers = ray_pool_total_workers(ray_pool_get());
    ray_t* r = ray_eval_str("(do (set BIG (% (* (til 500000) 7919) 100000))"
                            " (set BIGL (as 'LIST (fill 0Nl BIG))) 0)");
    bool setup_ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_t* big = setup_ok ? ray_eval_str("BIG") : NULL;
    static const char* const forms[2] = { "(fill 0 BIG)", "(fill 0 BIGL)" };
    ray_t* got[2] = { NULL, NULL };
    for (int k = 0; k < 2 && setup_ok; k++) {
        g_ray_profile.active = true;
        g_ray_profile.n = 0;
        got[k] = ray_eval_str(forms[k]);
        o->ticks[k] = cdb_ticks("eval: fill / min / max over the pool");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        if (got[k] && !RAY_IS_ERR(got[k])) { o->type[k] = got[k]->type; o->len[k] = got[k]->len; }
    }
    o->typed_cells = pool_vec_same(got[0], big);
    if (o->typed_cells && got[1] && !RAY_IS_ERR(got[1]) && got[1]->type == RAY_LIST &&
        got[1]->len == got[0]->len) {
        const int64_t* t = (const int64_t*)ray_data(got[0]);
        o->boxed_cells = true;
        for (int64_t i = 0; i < got[1]->len && o->boxed_cells; i++) {
            ray_t* c = ray_list_get(got[1], i);
            o->boxed_cells = c && c->type == -RAY_I64 && c->i64 == t[i];
        }
    }
    for (int k = 0; k < 2; k++)
        if (got[k] && RAY_IS_ERR(got[k])) ray_error_free(got[k]); else if (got[k]) ray_release(got[k]);
    if (big && RAY_IS_ERR(big)) ray_error_free(big); else if (big) ray_release(big);
    r = ray_eval_str("(do (set BIG 0) (set BIGL 0) 0)");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
}

static test_result_t test_fill_timing_routes(void) {
    int64_t cores = ray_pool_get() ? (int64_t)ray_pool_total_workers(ray_pool_get()) : 1;
    fill_route_t pooled, serial;
    fill_route_run(4, &pooled);
    fill_route_run(1, &serial);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total((uint32_t)cores), RAY_OK);
    const fill_route_t* rs[2] = { &pooled, &serial };
    static const char* const name[2] = { "pooled", "serial" };
    static const uint32_t want_workers[2] = { 4, 1 };
    static const int want_typed_ticks[2] = { 1, 0 };
    for (int i = 0; i < 2; i++) {
        const fill_route_t* o = rs[i];
        TEST_ASSERT_FMT(o->workers == want_workers[i], "%s: %u workers", name[i], o->workers);
        TEST_ASSERT_FMT(o->type[0] == RAY_I64 && o->len[0] == 500000,
                        "%s typed: type %d, %lld cells", name[i], o->type[0], (long long)o->len[0]);
        TEST_ASSERT_FMT(o->ticks[0] == want_typed_ticks[i],
                        "%s typed: %d pooled maps", name[i], o->ticks[0]);
        TEST_ASSERT_FMT(o->typed_cells, "%s typed: cells differ from BIG", name[i]);
        TEST_ASSERT_FMT(o->type[1] == RAY_LIST && o->len[1] == 500000,
                        "%s boxed: type %d, %lld cells", name[i], o->type[1], (long long)o->len[1]);
        TEST_ASSERT_FMT(o->ticks[1] == 0, "%s boxed: %d pooled maps", name[i], o->ticks[1]);
        TEST_ASSERT_FMT(o->boxed_cells, "%s boxed: cells are not the typed cells as i64 atoms", name[i]);
    }
    PASS();
}

/* (div (til n) m) as an I64 vector filled directly: the sorted 10 M-row
 * keys below, which the integer `div` over 10 M rows made in half a second
 * each.  cdr_same checks a fill against its Rayfall form over the first
 * 1,048,576 rows (cr for c10). */
static ray_t* cdr_div(int64_t n, int64_t m) {
    ray_t* v = ray_vec_new(RAY_I64, n);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = n;
    int64_t* d = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) d[i] = i / m;
    return v;
}
static bool cdr_same(ray_t* v, const char* form) {
    ray_t* w = ray_eval_str(form);
    bool ok = w && !RAY_IS_ERR(w) && w->type == RAY_I64 && w->len <= v->len &&
              memcmp(ray_data(w), ray_data(v), (size_t)w->len * sizeof(int64_t)) == 0;
    if (w && RAY_IS_ERR(w)) ray_error_free(w); else if (w) ray_release(w);
    return ok;
}

/* The route gate for a grouped distinct count (ray_cd_two_pass_preferred,
 * #756): the two-pass rewrite (true) against the slice dedup (false), from
 * the estimates above over 1,048,576 rows.  Each case turns on one rule. */
static test_result_t test_cd_route(void) {
    const int64_t N = 1048576;
    ray_t* setup = ray_eval_str("(set cr (til 1048576))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    ray_t* k[2];
    ray_t* x;

    /* dense: 45 groups x 100 values pack within the rows */
    k[0] = ray_eval_str("(% cr 45)");
    x = ray_eval_str("(% cr 100)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(x);
    /* 45 groups x a million values: the (K, X) pass would be radix */
    x = ray_eval_str("cr");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);

    /* 100,000 groups, below the scatter's 256 K: the slices, though the
     * (K, X) tuples (X determines K) would dedup to a fifth of the rows */
    k[0] = ray_eval_str("(% cr 100000)");
    x = ray_eval_str("(% cr 200000)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);

    /* groups of a few rows take the rewrite whatever the tuples dedup
     * (#900): 349,525 groups of 3 rows beside a value of its own on every
     * row, within the band, and 100,000 groups of 3 rows over 300,000,
     * below it; 174,763 groups of 6 rows take the slices */
    k[0] = ray_eval_str("(% cr 349525)");
    x = ray_eval_str("cr");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]);
    k[0] = ray_eval_str("(% cr 174763)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);
    k[0] = ray_eval_str("(% (til 300000) 100000)");
    x = ray_eval_str("(til 300000)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, 300000, 0, 28));
    ray_release(k[0]); ray_release(x);
    /* ...but not on an estimate it cannot take at its word: the whole
     * table's, standing for a `where:` the gate could not sample (a
     * negative population); two 8-byte keys, whose (K, X) tuples the
     * rewrite orders a row each; or a key in runs of 10 equal values,
     * unsorted, which the sample's stride reads as singletons (most sampled
     * rows have the next row's key) */
    k[0] = ray_eval_str("(% cr 349525)");
    x = ray_eval_str("cr");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, -1, 28));
    k[1] = ray_eval_str("(* (% cr 349525) 3)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 2, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(k[1]);
    k[0] = ray_eval_str("(% (* (div cr 10) 7919) 1000003)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);
    /* the same through a select: 50 groups on 600,000 rows beside 400,000
     * singletons.  A text predicate the gate cannot sample keeps the 50
     * groups — the slices, not the rewrite the whole table's count would
     * pick; an integer one keeping them is sampled, the slices; one keeping
     * the singletons is sampled, groups of a row, the rewrite */
    setup = ray_eval_str(
        "(set fr (til 1000000)) (set fb (as 'I64 (< fr 600000)))"
        "(set Tf (table [k x t b] (list (+ (* fb (% fr 50)) (* (- 1 fb) (+ 1000 fr)))"
        " (% (* fr 7919) 1000003) (as 'STR fb) fb)))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    {
        static const struct { const char* q; int64_t groups; bool rewrite; } fq[] = {
            { "(count (select {from: Tf where: (== t \"1\") by: k n: (count (distinct x))}))", 50, false },
            { "(count (select {from: Tf where: (== b 1) by: k n: (count (distinct x))}))", 50, false },
            { "(count (select {from: Tf where: (== b 0) by: k n: (count (distinct x))}))", 400000, true },
        };
        for (size_t i = 0; i < sizeof fq / sizeof fq[0]; i++) {
            uint64_t rw0, sl0, rw1, sl1;
            ray_query_test_cd_gate(&rw0, &sl0);
            ray_t* got = ray_eval_str(fq[i].q);
            ray_query_test_cd_gate(&rw1, &sl1);
            TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == -RAY_I64 && got->i64 == fq[i].groups,
                            "query %zu", i);
            ray_release(got);
            TEST_ASSERT_FMT(rw1 - rw0 == (fq[i].rewrite ? 1u : 0u) && sl1 - sl0 == (fq[i].rewrite ? 0u : 1u),
                            "query %zu: %llu rewrites, %llu slices", i,
                            (unsigned long long)(rw1 - rw0), (unsigned long long)(sl1 - sl0));
        }
    }
    setup = ray_eval_str("(set Tf 0) (set fr 0) (set fb 0)");
    if (setup) ray_release(setup);

    /* a predicate the zone gate answers in whole chunks: a splayed table
     * (64 K-row chunk zones on id) of 7 chunks of singletons, then 50
     * groups.  `(>= id 458752)` rules the singletons' chunks out and keeps
     * every row it samples among the rest — those rows stand for the
     * selection (population P), not the table: the slices.  The table's
     * estimate (the singletons' share) took the rewrite. */
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_cd_zone"));
    setup = ray_eval_str(ray_test_tmp(
        "(set zr (til 1048576)) (set zl (< zr 458752))"
        "(.db.splayed.set \"/tmp/rayforce_test_cd_zone/t/\" (table [id k x]"
        " (list zr (+ (* zl (+ 1000 zr)) (* (- 1 zl) (% zr 50))) (% (* zr 7919) 1000003))))"
        "(set Tz (.db.splayed.get \"/tmp/rayforce_test_cd_zone/t/\")) (set zr 0) (set zl 0)"));
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    {
        ray_t* tz = ray_eval_str("Tz");
        ray_t* w  = ray_eval_str("(quote (>= id 458752))");
        TEST_ASSERT_TRUE(tz && !RAY_IS_ERR(tz) && w && !RAY_IS_ERR(w));
        const int64_t* rows = NULL;
        int64_t nrows = 0, pop = 0;
        ray_t* hdr = query_cd_gate_where_rows(tz, w, N, &rows, &nrows, &pop);
        TEST_ASSERT_NOT_NULL(hdr);
        TEST_ASSERT_EQ_I(pop, N - 458752);
        TEST_ASSERT_EQ_I(nrows, 262144);
        int64_t below = 0;
        for (int64_t j = 0; j < nrows; j++) if (rows[j] < 458752) below++;
        TEST_ASSERT_EQ_I(below, 0);
        scratch_free(hdr);
        ray_release(w); ray_release(tz);
        uint64_t rw0, sl0, rw1, sl1;
        ray_query_test_cd_gate(&rw0, &sl0);
        ray_t* got = ray_eval_str("(count (select {from: Tz where: (>= id 458752) by: k n: (count (distinct x))}))");
        ray_query_test_cd_gate(&rw1, &sl1);
        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && got->type == -RAY_I64 && got->i64 == 50, "zone-gated select");
        ray_release(got);
        TEST_ASSERT_FMT(rw1 - rw0 == 0 && sl1 - sl0 == 1, "zone-gated select: %llu rewrites, %llu slices",
                        (unsigned long long)(rw1 - rw0), (unsigned long long)(sl1 - sl0));
    }
    setup = ray_eval_str("(set Tz 0)");
    if (setup) ray_release(setup);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_cd_zone"));

    /* 524,288 groups of 19 rows over 10 M rows, within the band: the
     * tuples decide — a twentieth of the rows (K determines X) take the
     * rewrite, every row distinct the slices */
    setup = ray_eval_str("(set c10 (til 10000000))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    k[0] = ray_eval_str("(% c10 524288)");
    x = ray_eval_str("(% c10 262144)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, 10000000, 0, 28));
    ray_release(x);
    x = ray_eval_str("c10");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, 10000000, 0, 28));
    ray_release(k[0]); ray_release(x);
    /* the same two over a sorted key, read through the blocks */
    k[0] = cdr_div(10000000, 19);   /* (div c10 19) */
    x = cdr_div(10000000, 38);      /* (div c10 38) */
    TEST_ASSERT_NOT_NULL(k[0]); TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_TRUE(cdr_same(k[0], "(div cr 19)") && cdr_same(x, "(div cr 38)"));
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, 10000000, 0, 28));
    ray_release(x);
    x = ray_eval_str("c10");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, 10000000, 0, 28));
    ray_release(k[0]); ray_release(x);
    /* a composite of periods 1,000 and 1,009 — 1,009,000 groups, within
     * the band, whose tuples beside a 50-value X are the groups: the
     * rewrite (the usual test data, which a sample at a fixed phase of the
     * keys misread; see test_card_estimate) */
    k[0] = ray_eval_str("(% c10 1000)");
    k[1] = ray_eval_str("(% c10 1009)");
    x = ray_eval_str("(% c10 50)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 2, x, NULL, 10000000, 0, 28));
    ray_release(k[0]); ray_release(k[1]); ray_release(x);

    /* past a million groups: the rewrite whatever the tuples */
    setup = ray_eval_str("(set c2 (til 2097152))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    k[0] = ray_eval_str("c2");
    x = ray_eval_str("(% c2 2)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, 2 * N, 0, 28));
    ray_release(k[0]); ray_release(x);

    /* a dominant group: a key whose first value holds half the rows beside
     * a million-value X takes the rewrite on 28 workers (the slice dedup
     * would run that group on one), the slices on 2 (no parallel edge to
     * lose); 2,000 equal groups take the slices */
    k[0] = ray_eval_str("(div 2000 (+ 1 (% cr 2000)))");
    x = ray_eval_str("cr");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 2));
    ray_release(k[0]);
    k[0] = ray_eval_str("(% cr 2000)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]);
    /* the same key behind a `where:` that drops its dominant value: over
     * the table the zero on 88 rows in 100 reads as a dominant group and
     * takes the rewrite; over the rows the selection keeps, 1,000 equal
     * groups take the slices */
    k[0] = ray_eval_str("(* (>= (% cr 100) 88) (+ 1 (% (div cr 100) 1000)))");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    {
        const int64_t* kd = (const int64_t*)ray_data(k[0]);
        int64_t* sel = malloc((size_t)N * sizeof(int64_t));
        TEST_ASSERT_NOT_NULL(sel);
        int64_t nsel = 0;
        for (int64_t i = 0; i < N; i++) if (kd[i] != 0) sel[nsel++] = i;
        TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, sel, nsel, 0, 28));
        free(sel);
    }
    ray_release(k[0]); ray_release(x);

    /* a heavy-tailed key: a value of its own on every even row (five
     * million values) and one of 50,000 values, each on 100 rows, on the
     * odd ones.  The sample reads the even rows as singletons and the odd
     * ones as the repeats of the whole tail, and its Chao1 lands around
     * 100,000 — under the 256 K floor; the full approximate count says
     * five million, and the rewrite is the route */
    k[0] = ray_eval_str("(+ (* (== (% c10 2) 0) (+ 20000000 c10)) (* (== (% c10 2) 1) (% (div c10 2) 50000)))");
    x = ray_eval_str("c10");
    {
        int64_t kc = 0;
        TEST_ASSERT_TRUE(agg_group_card_sample(k, 1, 1, NULL, 10000000, 0, NULL, &kc, NULL, NULL));
        TEST_ASSERT_FMT(kc > 32768 && kc < 1000000, "a heavy tail reads as %lld groups", (long long)kc);
    }
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, 10000000, 0, 28));
    ray_release(k[0]); ray_release(x);

    /* the rows a `where:` keeps, sampled (query_cd_gate_where_rows): the
     * key above as a table column behind `(!= k 0)`.  Of 262,144 sampled
     * rows, 12 in 100 survive, every survivor has a nonzero key, and the
     * population scales to the table's 12%; the gate over them takes the
     * slices (1,000 equal groups), over the whole table the rewrite (the
     * zero's share).  A predicate keeping every row samples nothing. */
    setup = ray_eval_str("(set Tw (table [k x] (list (* (>= (% cr 100) 88) (+ 1 (% (div cr 100) 1000))) cr)))");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    {
        ray_t* tw = ray_eval_str("Tw");
        ray_t* w  = ray_eval_str("(quote (!= k 0))");
        ray_t* kc = ray_eval_str("(at Tw 'k)");
        ray_t* xc = ray_eval_str("(at Tw 'x)");
        TEST_ASSERT_NOT_NULL(tw); TEST_ASSERT_NOT_NULL(w); TEST_ASSERT_NOT_NULL(kc); TEST_ASSERT_NOT_NULL(xc);
        const int64_t* rows = NULL;
        int64_t nrows = 0, pop = 0;
        ray_t* hdr = query_cd_gate_where_rows(tw, w, N, &rows, &nrows, &pop);
        TEST_ASSERT_NOT_NULL(hdr);
        TEST_ASSERT_FMT(nrows > 262144 / 10 && nrows < 262144 / 7, "sampled survivors: %lld", (long long)nrows);
        TEST_ASSERT_FMT(pop > N / 10 && pop < N / 7, "scaled population: %lld", (long long)pop);
        const int64_t* kd = (const int64_t*)ray_data(kc);
        int64_t zeros = 0;
        for (int64_t j = 0; j < nrows; j++) if (kd[rows[j]] == 0) zeros++;
        TEST_ASSERT_EQ_I(zeros, 0);
        k[0] = kc;
        TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, xc, rows, nrows, pop, 28));
        TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, xc, NULL, N, 0, 28));
        scratch_free(hdr);
        ray_release(w);
        w = ray_eval_str("(quote (>= k 0))");
        TEST_ASSERT_NULL(query_cd_gate_where_rows(tw, w, N, &rows, &nrows, &pop));
        TEST_ASSERT_EQ_I(nrows, N);
        TEST_ASSERT_EQ_I(pop, N);   /* every row kept: the table's rows */
        {
            /* a text predicate: not sampled, no population */
            ray_t* ts = ray_eval_str("(table [k t] (list (% cr 1000) (as 'STR (% cr 2))))");
            ray_t* ws = ray_eval_str("(quote (== t \"1\"))");
            TEST_ASSERT_TRUE(ts && !RAY_IS_ERR(ts) && ws && !RAY_IS_ERR(ws));
            TEST_ASSERT_NULL(query_cd_gate_where_rows(ts, ws, N, &rows, &nrows, &pop));
            TEST_ASSERT_EQ_I(pop, 0);
            ray_release(ws); ray_release(ts);
        }
        /* the sampled table and its filter leave nothing behind: eight
         * rounds hold no more memory than none */
        ray_release(w);
        w = ray_eval_str("(quote (!= k 0))");
        {
            ray_mem_trace_t mt;
            TEST_ASSERT_TRUE(ray_mem_trace_begin());
            for (int round = 0; round < 8; round++) {
                ray_t* h = query_cd_gate_where_rows(tw, w, N, &rows, &nrows, &pop);
                if (h) scratch_free(h);
            }
            ray_mem_trace_end(&mt);
            TEST_ASSERT_FMT(mt.net_bytes < (1 << 20), "eight gate samples retain %lld bytes", (long long)mt.net_bytes);
        }
        ray_release(w); ray_release(kc); ray_release(xc); ray_release(tw);
    }
    /* the same key as a SYM column of narrow codes, as a mapped table's
     * columns are (an in-memory one is 64-bit): the same codes written at
     * 32 bits over the same domain.  The gather keeps the source's width —
     * a 64-bit vector took the narrow codes as bytes of garbage — and the
     * survivors are the rows whose integer twin is nonzero. */
    {
        ray_t* k64 = ray_eval_str("(as 'SYM (* (>= (% cr 100) 88) (+ 1 (% (div cr 100) 1000))))");
        ray_t* ki  = ray_eval_str("(* (>= (% cr 100) 88) (+ 1 (% (div cr 100) 1000)))");
        ray_t* xc  = ray_eval_str("cr");
        TEST_ASSERT_NOT_NULL(k64); TEST_ASSERT_NOT_NULL(ki); TEST_ASSERT_NOT_NULL(xc);
        TEST_ASSERT_EQ_I(k64->type, RAY_SYM);
        ray_t* k32 = ray_sym_vec_new(RAY_SYM_W32, N);
        TEST_ASSERT_NOT_NULL(k32); TEST_ASSERT_FALSE(RAY_IS_ERR(k32));
        k32->len = N;
        for (int64_t i = 0; i < N; i++)
            ray_write_sym(ray_data(k32), i, (uint64_t)ray_read_sym(ray_data(k64), i, RAY_SYM, k64->attrs),
                          RAY_SYM, k32->attrs);
        ray_sym_vec_adopt_domain(k32, k64);
        TEST_ASSERT_EQ_I(k32->attrs & RAY_SYM_W_MASK, RAY_SYM_W32);
        ray_t* ts = ray_table_new(0);
        TEST_ASSERT_NOT_NULL(ts); TEST_ASSERT_FALSE(RAY_IS_ERR(ts));
        ts = ray_table_add_col(ts, ray_sym_intern("k", 1), k32);
        ts = ray_table_add_col(ts, ray_sym_intern("x", 1), xc);
        TEST_ASSERT_NOT_NULL(ts); TEST_ASSERT_FALSE(RAY_IS_ERR(ts));
        ray_t* w = ray_eval_str("(quote (!= k \"0\"))");
        TEST_ASSERT_NOT_NULL(w);
        const int64_t* rows = NULL;
        int64_t nrows = 0, pop = 0;
        ray_t* hdr = query_cd_gate_where_rows(ts, w, N, &rows, &nrows, &pop);
        TEST_ASSERT_NOT_NULL(hdr);
        TEST_ASSERT_FMT(nrows > 262144 / 10 && nrows < 262144 / 7, "narrow SYM survivors: %lld", (long long)nrows);
        const int64_t* kd = (const int64_t*)ray_data(ki);
        int64_t zeros = 0;
        for (int64_t j = 0; j < nrows; j++) if (kd[rows[j]] == 0) zeros++;
        TEST_ASSERT_EQ_I(zeros, 0);
        scratch_free(hdr);
        ray_release(w); ray_release(ts); ray_release(k32); ray_release(xc); ray_release(ki); ray_release(k64);
    }

    /* a key the estimate does not cover takes the rewrite; a value it does
     * not cover the slices */
    k[0] = ray_eval_str("(as 'F64 cr)");
    x = ray_eval_str("(% cr 100)");
    TEST_ASSERT_TRUE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);
    k[0] = ray_eval_str("(% cr 45)");
    x = ray_eval_str("(as 'F64 cr)");
    TEST_ASSERT_FALSE(ray_cd_two_pass_preferred(k, 1, x, NULL, N, 0, 28));
    ray_release(k[0]); ray_release(x);
    PASS();
}

/* The rewrite and the slices answer a grouped distinct count alike, column
 * for column and row for row (ray_query_test_cd_route forces each): with no
 * key projection, under a where:, with a single key's projection, and with
 * a composite key's projections ({a: a b: b ... by: [a b]}), which the
 * select folds into the key (#1235, and #1237 for a single key, written
 * before or after the count): the keys first on both routes, the answer of
 * the select without them.  At 3,000 rows over 1,000 groups and at 300,000
 * rows over 100,000. */
static test_result_t test_cd_route_key_proj(void) {
    /* 8 workers partition the dense slab the tie cases cut (a single
     * worker would not) */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    /* ref: the select a composite key's projections fold into */
    static const struct { const char* q; const char* ref; } qs[] = {
        { "(select {a: a b: b u: (count (distinct h)) from: Tq by: [a b]})",
          "(select {u: (count (distinct h)) from: Tq by: [a b]})" },
        { "(select {a: a b: b u: (count (distinct h)) from: Tq by: {a: a b: b}})",
          "(select {u: (count (distinct h)) from: Tq by: [a b]})" },
        { "(select {u: (count (distinct h)) from: Tq by: [a b]})", NULL },
        { "(select {u: (count (distinct h)) from: Tq where: (>= h 0) by: [a b]})", NULL },
        { "(select {a: a u: (count (distinct h)) from: Tq where: (>= h 0) by: a})",
          "(select {u: (count (distinct h)) from: Tq where: (>= h 0) by: a})" },
        { "(select {u: (count (distinct h)) a: a from: Tq where: (>= h 0) by: a})",
          "(select {u: (count (distinct h)) from: Tq where: (>= h 0) by: a})" },
    };
    static const char* const mk[] = {
        "(set qi (til 3000)) (set q0 (% (* qi 7919) 1000))",
        "(set qi (til 300000)) (set q0 (% (* qi 7919) 100000))",
    };
    for (size_t m = 0; m < sizeof mk / sizeof mk[0]; m++) {
        char src[512];
        snprintf(src, sizeof src, "%s (set Tq (table [a b h] (list (as 'I32 (%% q0 100))"
                 " (as 'I32 (div q0 100)) (%% (* qi 104729) 1000003))))", mk[m]);
        ray_t* setup = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
        ray_release(setup);
        for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            ray_t* got[2];
            uint64_t rw0, sl0, rw1, sl1;
            for (int r = 0; r < 2; r++) {
                ray_query_test_cd_route(r + 1);
                ray_query_test_cd_gate(&rw0, &sl0);
                got[r] = ray_eval_str(qs[i].q);
                ray_query_test_cd_gate(&rw1, &sl1);
                ray_query_test_cd_route(0);
                TEST_ASSERT_FMT(got[r] && !RAY_IS_ERR(got[r]) && got[r]->type == RAY_TABLE,
                                "size %zu query %zu route %d", m, i, r + 1);
                TEST_ASSERT_FMT(rw1 - rw0 == (r == 0 ? 1u : 0u) && sl1 - sl0 == (r == 1 ? 1u : 0u),
                                "size %zu query %zu route %d: %llu rewrites, %llu slices", m, i, r + 1,
                                (unsigned long long)(rw1 - rw0), (unsigned long long)(sl1 - sl0));
            }
            ray_t* ref = qs[i].ref ? ray_eval_str(qs[i].ref) : NULL;
            TEST_ASSERT_FMT(!qs[i].ref || (ref && !RAY_IS_ERR(ref)), "size %zu query %zu: reference", m, i);
            ray_t* fr = ref ? ray_fmt(ref, 0) : NULL;
            if (ref) ray_release(ref);
            ray_t* fa = ray_fmt(got[0], 0);
            ray_t* fb = ray_fmt(got[1], 0);
            bool same = fa && fb && ray_str_len(fa) == ray_str_len(fb) &&
                        memcmp(ray_str_ptr(fa), ray_str_ptr(fb), ray_str_len(fa)) == 0;
            bool as_ref = !fr || (fa && ray_str_len(fr) == ray_str_len(fa) &&
                                  memcmp(ray_str_ptr(fr), ray_str_ptr(fa), ray_str_len(fa)) == 0);
            if (fa) ray_release(fa);
            if (fb) ray_release(fb);
            if (fr) ray_release(fr);
            ray_release(got[0]); ray_release(got[1]);
            TEST_ASSERT_FMT(same, "size %zu query %zu: the routes differ", m, i);
            TEST_ASSERT_FMT(as_ref, "size %zu query %zu: not the select without the projections", m, i);
        }
    }
    /* Ties under desc:/take:: groups of a few rows count the same few
     * values, and both routes keep the tied groups the full stable sort
     * would, in its order.  The rewrite's outer group cut them from a
     * partitioned slab in slab order (key 1, 129, 257, ... at 28 workers,
     * 1, 65, 129, ... at 8) where the slices' sort keeps 1, 2, 3, ... */
    static const char* const tq[] = {
        "(select {k: k u: (count (distinct h)) from: Tt where: (> g 0) by: k desc: u take: 5})",
        "(select {k: k u: (count (distinct h)) from: Tt where: (> g 0) by: k desc: u take: 1000})",
        "(select {k: k u: (count (distinct h)) from: Tt where: (> g 0) by: k asc: u take: 5})",
        "(select {u: (count (distinct h)) from: Tt where: (> g 0) by: [a b] desc: u take: 5})",
        "(select {k: k u: (count (distinct h)) from: Tt where: (> g 0) by: k desc: u})",
    };
    static const char* const tm[] = {
        "(set ti (til 300000)) (set tk (% (* ti 7919) 100000))",
        "(set ti (til 3000)) (set tk (% (* ti 7919) 1000))",
        "(set ti (til 1200000)) (set tk (% (* ti 7919) 1000000))",
    };
    for (size_t m = 0; m < sizeof tm / sizeof tm[0]; m++) {
        char src[512];
        snprintf(src, sizeof src, "%s (set Tt (table [k a b h g] (list tk (as 'I32 (%% tk 1000))"
                 " (as 'I32 (div tk 1000)) (%% (* ti 104729) 1000003) (%% ti 10))))", tm[m]);
        ray_t* setup = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
        ray_release(setup);
        for (size_t i = 0; i < sizeof tq / sizeof tq[0]; i++) {
            ray_t* got[2];
            for (int r = 0; r < 2; r++) {
                ray_query_test_cd_route(r + 1);
                got[r] = ray_eval_str(tq[i]);
                ray_query_test_cd_route(0);
                TEST_ASSERT_FMT(got[r] && !RAY_IS_ERR(got[r]) && got[r]->type == RAY_TABLE,
                                "ties %zu query %zu route %d", m, i, r + 1);
            }
            ray_t* fa = ray_fmt(got[0], 0);
            ray_t* fb = ray_fmt(got[1], 0);
            bool same = fa && fb && ray_str_len(fa) == ray_str_len(fb) &&
                        memcmp(ray_str_ptr(fa), ray_str_ptr(fb), ray_str_len(fa)) == 0;
            if (fa) ray_release(fa);
            if (fb) ray_release(fb);
            ray_release(got[0]); ray_release(got[1]);
            TEST_ASSERT_FMT(same, "ties %zu query %zu: the routes differ", m, i);
        }
    }
    ray_t* r = ray_eval_str("(set Tq 0) (set qi 0) (set q0 0) (set Tt 0) (set ti 0) (set tk 0)");
    if (r) ray_release(r);
    PASS();
}

/* An unordered `take: N` keeps the first N groups seen (pipeline.md), on
 * the two-pass rewrite as on the gate's own choice: the passes count every
 * group in key order, and the rewrite picks the first N seen out of them.
 * Keys whose first-seen order is not their key order (k*7919 mod m), with
 * and without a where:, a key with nulls, a SYM key, a composite key, a
 * take past the group count (2000 over 40 groups; 200000 over kl's 150003
 * at 300,000 rows, with the pick's small set off: every group, in
 * first-seen order, as `(count x)` gives them), and a key whose 4th group
 * first shows past the small set's row budget (kl, take 5).  Flat at 3,000 and 300,000
 * rows, and parted (which the rewrite declines).  The answer is the
 * groups' keys and counts ordered by first selected row, the count taken
 * over an expression (not the rewrite's shape); `(count x)` under the same
 * take keeps the same groups in the same order.  Pinned at 8 workers. */
static test_result_t test_cd_first_n_take(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_cd_first_n_%lld", wave_pid());
    (void)ray_test_rm_rf(dir);
    static const char* const mk[] = {
        "(set fi (til 3000))", "(set fi (til 300000))",
    };
    static const char* const wh[] = { "", " where: (> i 600)", " where: (> k 3)", " where: (== i 5)" };
    static const struct { const char* by; const char* cols; } ks[] = {
        { "k", "(at R 'k)" }, { "kn", "(at R 'kn)" }, { "kh", "(at R 'kh)" }, { "kl", "(at R 'kl)" },
        { "s", "(at R 's)" },
        { "[k k2]", "(at R 'k) (at R 'k2)" }, { "[s k2]", "(at R 's) (at R 'k2)" },
    };
    static const int takes[] = { 5, 2000, 200000 };
    for (size_t m = 0; m < sizeof mk / sizeof mk[0] + 1; m++) {
        bool parted = m == sizeof mk / sizeof mk[0];
        char src[1024];
        snprintf(src, sizeof src, "%s (set fk (%% (* fi 7919) 40))"
                 " (set Tf (table [k kn kh kl s k2 x i] (list fk"
                 " (at (concat (til 40) 0Nl) (+ fk (* (as 'I64 (== (%% fi 11) 3)) (- 40 fk))))"
                 " (%% (* fi 7919) 60000)"
                 " (+ (* (as 'I64 (< fi 150000)) (%% fi 3)) (* (as 'I64 (>= fi 150000)) fi)) (as 'SYM (as 'STR (%% (* fi 31) 50))) (%% fi 7) (%% fi 1000)"
                 " (+ 1 (%% fi 997)))))", parted ? mk[1] : mk[m]);
        ray_t* setup = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
        ray_release(setup);
        if (parted) {
            snprintf(src, sizeof src,
                     "(.db.splayed.set \"%s/1/t/\" (take Tf 150000))"
                     " (.db.splayed.set \"%s/2/t/\" (take Tf -150000))"
                     " (set Tf (.db.parted.get \"%s/\" 't))", dir, dir, dir);
            setup = ray_eval_str(src);
            TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "parted store");
            ray_release(setup);
        }
        for (size_t w = 0; w < sizeof wh / sizeof wh[0]; w++) {
            char q[512];
            snprintf(q, sizeof q, "(set Wf (select {from: Tf%s})) (set Wf (update {from: Wf rid: (til (count Wf))}))",
                     wh[w]);
            setup = ray_eval_str(q);
            TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "where %zu", w);
            ray_release(setup);
            for (size_t k = 0; k < sizeof ks / sizeof ks[0]; k++) {
                char ref[512];
                snprintf(ref, sizeof ref, "(set Of (xasc (select {from: Wf by: %s f: (min rid)"
                         " u: (count (distinct (+ x 0)))}) 'f))", ks[k].by);
                setup = ray_eval_str(ref);
                TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "%s", ref);
                ray_release(setup);
                for (size_t n = 0; n < sizeof takes / sizeof takes[0]; n++) {
                    snprintf(ref, sizeof ref, "(do (set R (take Of (min %d (count Of)))) (list %s (at R 'u)))",
                             takes[n], ks[k].cols);
                    ray_t* want = ray_eval_str(ref);
                    TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s", ref);
                    ray_t* fw = ray_fmt(want, 0);
                    ray_release(want);
                    /* the keys alone, and those of `(count x)` under the take */
                    snprintf(ref, sizeof ref, "(do (set R (take Of (min %d (count Of)))) (list %s))",
                             takes[n], ks[k].cols);
                    ray_t* wk = ray_eval_str(ref);
                    snprintf(q, sizeof q, "(do (set R (select {from: Tf%s by: %s c: (count x) take: %d}))"
                             " (list %s))", wh[w], ks[k].by, takes[n], ks[k].cols);
                    ray_t* ck = ray_eval_str(q);
                    TEST_ASSERT_FMT(wk && !RAY_IS_ERR(wk) && ck && !RAY_IS_ERR(ck), "%s", q);
                    ray_t* fwk = ray_fmt(wk, 0);
                    ray_t* fck = ray_fmt(ck, 0);
                    ray_release(wk); ray_release(ck);
                    bool csame = fwk && fck && ray_str_len(fwk) == ray_str_len(fck) &&
                                 memcmp(ray_str_ptr(fwk), ray_str_ptr(fck), ray_str_len(fwk)) == 0;
                    TEST_ASSERT_FMT(csame, "size %zu: %s: %.160s, first seen %.160s", m, q,
                                    fck ? ray_str_ptr(fck) : "", fwk ? ray_str_ptr(fwk) : "");
                    if (fwk) ray_release(fwk);
                    if (fck) ray_release(fck);
                    /* 200000 finds every group's first row, past the small set */
                    ray_query_test_cd_firstn_set_max(takes[n] == 200000 ? 0 : -1);
                    for (int r = 0; r < (parted ? 1 : 2); r++) {   /* the gate, the rewrite; parted: never the rewrite */
                        snprintf(q, sizeof q, "(do (set R (select {from: Tf%s by: %s u: (count (distinct x))"
                                 " take: %d})) (list %s (at R 'u)))", wh[w], ks[k].by, takes[n], ks[k].cols);
                        uint64_t rw0, sl0, rw1, sl1;
                        ray_query_test_cd_route(r);
                        ray_query_test_cd_gate(&rw0, &sl0);
                        ray_t* got = ray_eval_str(q);
                        ray_query_test_cd_gate(&rw1, &sl1);
                        ray_query_test_cd_route(0);
                        TEST_ASSERT_FMT(got && !RAY_IS_ERR(got), "%s route %d", q, r);
                        /* forced, a flat table takes the rewrite (the fused
                         * kernel serves one key at 300,000 rows unfiltered) */
                        if (r == 1 && !parted && (m == 0 || w > 0 || ks[k].by[0] == '['))
                            TEST_ASSERT_FMT(rw1 - rw0 == 1, "%s: not on the rewrite", q);
                        ray_t* fg = ray_fmt(got, 0);
                        ray_release(got);
                        bool same = fg && fw && ray_str_len(fg) == ray_str_len(fw) &&
                                    memcmp(ray_str_ptr(fg), ray_str_ptr(fw), ray_str_len(fg)) == 0;
                        TEST_ASSERT_FMT(same, "size %zu: %s route %d: %.160s, first seen %.160s", m, q, r,
                                        fg ? ray_str_ptr(fg) : "", fw ? ray_str_ptr(fw) : "");
                        if (fg) ray_release(fg);
                    }
                    ray_query_test_cd_firstn_set_max(-1);
                    if (fw) ray_release(fw);
                }
            }
        }
    }
    ray_t* r = ray_eval_str("(set Tf 0) (set Wf 0) (set Of 0) (set R 0) (set fi 0) (set fk 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(dir);
    PASS();
}

/* Cancellation under the rewrite's first-N pick.  The pool skips every
 * ticket of a cancelled query, so a dispatch the cancel lands before writes
 * none of its output: the ranks of the small set's probe, the emptied
 * table, the built entries, the first rows, their copy for the sort, the
 * sort's permutation.  Each query, the rewrite forced, runs once per
 * dispatch it makes with the cancel landing right before that dispatch
 * (ray_pool_test_cancel_at, both modes), over blocks filled with garbage
 * (ray_heap_test_scribble): each run is `cancel` leaving no block behind,
 * or the answer, never a pick read from unwritten buffers (a permutation
 * of garbage indexed the first rows out of bounds).  The small set (take
 * 5 and 100000 of 150000 groups), and with it off 100000 and every group
 * (200000).  No
 * where: until the gate's sample of it checks for a cancel (#1246).
 * Pinned at 8 workers. */
/* Blocks live over every heap: a worker's block the main thread frees
 * counts its alloc on one heap and its free on another. */
static int64_t cdn_live_blocks(void) {
    int64_t live = 0;
    for (int h = 0; h < RAY_HEAP_REGISTRY_SIZE; h++) {
        ray_heap_t* hp = ray_heap_registry[h];
        if (hp) live += (int64_t)hp->stats.alloc_count - (int64_t)hp->stats.free_count;
    }
    return live;
}

static test_result_t test_cd_first_n_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str("(set zi (til 150000))"
        " (set Tz (table [kh k2 x i] (list (% (* zi 7919) 200003) (% zi 7) (% zi 1000) (% zi 997))))");
    TEST_ASSERT_TRUE(setup && !RAY_IS_ERR(setup)); ray_release(setup);
    /* cap: the small set's (-1: the default; 0: every group's first row) */
    static const struct { const char* q; int64_t cap; } qs[] = {
        { "(select {u: (count (distinct x)) from: Tz by: [kh k2] take: 5})", -1 },
        { "(select {u: (count (distinct x)) from: Tz by: [kh k2] take: 100000})", -1 },
        { "(select {u: (count (distinct x)) from: Tz by: [kh k2] take: 100000})", 0 },
        { "(select {u: (count (distinct x)) from: Tz by: [kh k2] take: 200000})", 0 },
    };
    int cancelled = 0, answered = 0;
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        ray_query_test_cd_route(1);
        ray_query_test_cd_firstn_set_max(qs[i].cap);
        ray_t* ref = ray_eval_str(qs[i].q);
        TEST_ASSERT_FMT(ref && !RAY_IS_ERR(ref) && ref->type == RAY_TABLE, "%s", qs[i].q);
        ray_t* fr = ray_fmt(ref, 0);
        ray_release(ref);
        ray_heap_test_scribble(true);
        /* mode 0, a cancel request, up to the first run that answers (armed
         * past the query's last dispatch); mode 1, the pool's flag alone,
         * over those dispatches */
        int last = 96;
        for (int mode = 0; mode < 2; mode++)
            for (int k = 1; k <= last; k++) {
                ray_heap_gc();
                int64_t live0 = cdn_live_blocks();
                ray_pool_test_cancel_at((uint32_t)k, mode == 1);
                ray_t* got = ray_eval_str(qs[i].q);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                atomic_store_explicit(&ray_pool_get()->cancelled, 0, memory_order_relaxed);
                bool ok = got != NULL;
                if (ok && RAY_IS_ERR(got)) {
                    ok = strcmp(ray_err_code(got), "cancel") == 0;
                    ray_error_free(got);
                    ray_heap_gc();
                    int64_t live = cdn_live_blocks() - live0;
                    if (!ok || live) { ray_heap_test_scribble(false); ray_query_test_cd_route(0); ray_query_test_cd_firstn_set_max(-1); }
                    TEST_ASSERT_FMT(ok, "%s, mode %d, cancel before dispatch %d: an error other than cancel",
                                    qs[i].q, mode, k);
                    TEST_ASSERT_FMT(live == 0, "%s, mode %d, cancel before dispatch %d: %lld blocks left",
                                    qs[i].q, mode, k, (long long)live);
                    cancelled++;
                    continue;
                }
                ray_t* fg = ok ? ray_fmt(got, 0) : NULL;
                if (got) ray_release(got);
                ok = fg && fr && ray_str_len(fg) == ray_str_len(fr) &&
                     memcmp(ray_str_ptr(fg), ray_str_ptr(fr), ray_str_len(fr)) == 0;
                if (fg) ray_release(fg);
                if (!ok) { ray_heap_test_scribble(false); ray_query_test_cd_route(0); ray_query_test_cd_firstn_set_max(-1); }
                TEST_ASSERT_FMT(ok, "%s, mode %d, cancel before dispatch %d: not the answer", qs[i].q, mode, k);
                answered++;
                if (mode == 0) { last = k - 1; break; }
            }
        ray_heap_test_scribble(false);
        if (fr) ray_release(fr);
    }
    ray_query_test_cd_route(0);
    ray_query_test_cd_firstn_set_max(-1);
    TEST_ASSERT_FMT(cancelled > 0 && answered > 0, "%d cancelled, %d answered", cancelled, answered);
    ray_t* r = ray_eval_str("(set Tz 0) (set zi 0)");
    if (r) ray_release(r);
    PASS();
}

/* A top-N cut over a partitioned dense slab (agg_dense_lean_select) keeps
 * the groups tied at the threshold that the stable sort would take — tied
 * exactly, not as doubles: 64-bit values past 2^53 that a double cannot tell
 * apart (an I64 or TIMESTAMP near 1.7e18, spaced 256 apart) are ranked by
 * their own values.  Each answer is the full sort's first rows.  Pinned at 8
 * workers, which partition the slab (a single worker would not). */
static test_result_t test_topn_ties_exact(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* setup = ray_eval_str(
        "(set ti (til 1000000)) (set tk (% ti 100000))"
        "(set tv (+ 1700000000000000000 (+ (* (== tk 99999) 100) (* (== tk 99998) 50))))"
        "(set tw (- 1700000000000000000 (+ (* (== tk 99999) 100) (* (== tk 99998) 50))))"
        "(set Ti (table [k v w] (list tk tv tw)))"
        "(set Tt (table [k v w] (list tk (as 'TIMESTAMP tv) (as 'TIMESTAMP tw))))"
        "(set ti 0) (set tk 0) (set tv 0) (set tw 0)");
    TEST_ASSERT_NOT_NULL(setup); TEST_ASSERT_FALSE(RAY_IS_ERR(setup));
    ray_release(setup);
    static const char* const tbls[] = { "Ti", "Tt" };
    static const char* const aggs[][2] = {
        { "(max v)", "desc" }, { "(min w)", "asc" }, { "(max w)", "desc" }, { "(min v)", "asc" },
    };
    static const int takes[] = { 2, 5, 3000 };
    for (size_t t = 0; t < 2; t++)
        for (size_t a = 0; a < sizeof aggs / sizeof aggs[0]; a++)
            for (size_t n = 0; n < sizeof takes / sizeof takes[0]; n++) {
                char q[256], ref[256];
                snprintf(q, sizeof q, "(select {k: k m: %s from: %s by: k %s: m take: %d})",
                         aggs[a][0], tbls[t], aggs[a][1], takes[n]);
                snprintf(ref, sizeof ref, "(take (select {k: k m: %s from: %s by: k %s: m}) %d)",
                         aggs[a][0], tbls[t], aggs[a][1], takes[n]);
                ray_t* got = ray_eval_str(q);
                ray_t* want = ray_eval_str(ref);
                TEST_ASSERT_FMT(got && !RAY_IS_ERR(got) && want && !RAY_IS_ERR(want), "%s", q);
                ray_t* fg = ray_fmt(got, 0);
                ray_t* fw = ray_fmt(want, 0);
                bool same = fg && fw && ray_str_len(fg) == ray_str_len(fw) &&
                            memcmp(ray_str_ptr(fg), ray_str_ptr(fw), ray_str_len(fg)) == 0;
                TEST_ASSERT_FMT(same, "%s: %.120s, the full sort %.120s", q,
                                fg ? ray_str_ptr(fg) : "", fw ? ray_str_ptr(fw) : "");
                if (fg) ray_release(fg);
                if (fw) ray_release(fw);
                ray_release(got); ray_release(want);
            }
    /* the winners themselves: the two keys off the base */
    ray_t* k = ray_eval_str("(at (select {k: k m: (max v) from: Ti by: k desc: m take: 2}) 'k)");
    TEST_ASSERT_TRUE(k && !RAY_IS_ERR(k) && k->type == RAY_I64 && k->len == 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(k))[0], 99999);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(k))[1], 99998);
    ray_release(k);
    ray_t* r = ray_eval_str("(set Ti 0) (set Tt 0)");
    if (r) ray_release(r);
    PASS();
}

/* Live blocks over every heap of the process (worker heaps included), the
 * deferred cross-heap frees drained first. */
static int64_t cdg_live_blocks(void) {
    ray_heap_gc();
    int64_t live = 0;
    for (int i = 0; i < RAY_HEAP_REGISTRY_SIZE; i++) {
        const ray_heap_t* h = ray_heap_registry[i];
        if (h) live += (int64_t)h->stats.alloc_count - (int64_t)h->stats.free_count;
    }
    return live;
}

/* The distinct-count route gate samples a where: before the select runs
 * (query_cd_gate_where_rows): it gathers the predicate's columns at the
 * sampled rows and filters them, both on the pool.  A cancel landing before
 * any dispatch of the query, the gate's among them, answers `cancel` with
 * every block freed, or (armed past the last dispatch) the answer — never a
 * sample read from rows the skipped tasks left unwritten (heap scribbled:
 * garbage indices into the sampled rows).  Over a flat table and a splayed
 * one, whose sorted column the zone gate cuts into chunks; a cancel request
 * (mode 0) and the pool's flag alone (mode 1). */
static test_result_t test_cd_gate_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_cdg_cancel"));
    ray_t* r = ray_eval_str(ray_test_tmp(
        "(set fi (til 300000))"
        "(set Tc (table [i kh k5 x] (list fi (% (* fi 7919) 200003) (% (* fi 7919) 5003) (% (* fi 104729) 1000003))))"
        "(set Tc (select {i: i kh: kh k5: k5 x: x xf: (as 'F32 x) k3: (% i 3) from: Tc}))"
        "(.db.splayed.set \"/tmp/rayforce_test_cdg_cancel/t/\" Tc)"
        "(set Ts (.db.splayed.get \"/tmp/rayforce_test_cdg_cancel/t/\")) (set fj fi) (set fi 0)"));
    TEST_ASSERT_NOT_NULL(r); TEST_ASSERT_FALSE(RAY_IS_ERR(r)); ray_release(r);
    /* route 2: the slices forced past the gate — the row-to-group probe
     * over 300,000 rows, then the per-group distinct counts: 200,003 groups
     * by the partitioned global kernel (ray_count_distinct_per_group), 5,003
     * by the per-group slices (count_distinct_per_group_buf); their serial
     * loop for an F32 column, and for 3 groups (a gather per group, over
     * rows the slices' scatter lists).  Route -1: not the gate's, a take:
     * the top-N matcher evaluates (positive_take_i64), on the pool. */
    static const struct { const char* q; int route; } qd[] = {
        { "(select {u: (count (distinct x)) from: Tc where: (> i 2) by: kh take: 100000})", 0 },
        { "(select {u: (count (distinct x)) from: Tc where: (< x 500000) by: kh})", 0 },
        { "(select {u: (count (distinct x)) from: Tc where: (> i 2) by: k5 desc: u take: (count (where (> fj 299990)))})", -1 },
        { "(select {u: (count (distinct x)) from: Ts where: (> i 2) by: kh take: 100000})", 0 },
        { "(select {u: (count (distinct x)) from: Ts where: (>= i 131072) by: kh})", 0 },
        { "(select {u: (count (distinct x)) from: Ts where: (and (>= i 70000) (< i 200000)) by: kh})", 0 },
        { "(select {u: (count (distinct x)) from: Tc where: (> i 2) by: kh})", 2 },
        { "(select {u: (count (distinct x)) from: Tc where: (> i 2) by: k5})", 2 },
        { "(select {u: (count (distinct x)) from: Ts where: (>= i 65536) by: kh})", 2 },
        { "(select {u: (count (distinct xf)) from: Tc where: (> i 2) by: k5})", 2 },
        { "(select {u: (count (distinct x)) from: Tc where: (> i 2) by: k3})", 2 },
    };
    const char* qs[sizeof qd / sizeof qd[0]];
    for (size_t qi = 0; qi < sizeof qd / sizeof qd[0]; qi++) qs[qi] = qd[qi].q;
    for (size_t qi = 0; qi < sizeof qs / sizeof qs[0]; qi++) {
        uint64_t rw0, sl0, rw1, sl1;
        ray_query_test_cd_route(qd[qi].route > 0 ? qd[qi].route : 0);
        ray_query_test_cd_gate(&rw0, &sl0);
        ray_t* want = ray_eval_str(qs[qi]);
        ray_query_test_cd_gate(&rw1, &sl1);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s: the plain query fails", qs[qi]);
        TEST_ASSERT_FMT(qd[qi].route < 0 || rw1 + sl1 == rw0 + sl0 + 1, "%s: the gate is not reached", qs[qi]);
        ray_t* ws = ray_fmt(want, 0);
        ray_release(want);
        int cancelled = 0, answered = 0;
        /* modes 2, 3: 0, 1 with select's cancel net off, which would hide a
         * stage that answers from the unwritten output (the route-2 stages) */
        for (int mode = 0; mode < (qd[qi].route == 2 ? 4 : 2); mode++) {
            ray_query_test_cancel_net_off(mode >= 2);
            for (int k = 1; k <= 96; k++) {
                int64_t live0 = cdg_live_blocks();
                ray_heap_test_scribble(true);
                ray_pool_test_cancel_at((uint32_t)k, mode & 1);
                ray_t* got = ray_eval_str(qs[qi]);
                ray_pool_test_cancel_at(0, false);
                ray_heap_test_scribble(false);
                ray_clear_interrupt();
                if (!got) { ray_test_hooks_off(); ray_release(ws); }
                TEST_ASSERT_FMT(got != NULL, "%s mode %d, cancel before dispatch %d: NULL", qs[qi], mode, k);
                if (RAY_IS_ERR(got)) {
                    char code[16];
                    snprintf(code, sizeof code, "%s", ray_err_code(got));
                    bool is_cancel = strcmp(code, "cancel") == 0;
                    ray_error_free(got);
                    int64_t live = cdg_live_blocks() - live0;
                    if (!is_cancel || live) ray_release(ws);
                    TEST_ASSERT_FMT(is_cancel, "%s mode %d, cancel before dispatch %d: %s, not cancel",
                                    qs[qi], mode, k, code);
                    TEST_ASSERT_FMT(live == 0, "%s mode %d, cancel before dispatch %d: %lld blocks left",
                                    qs[qi], mode, k, (long long)live);
                    cancelled++;
                    continue;
                }
                ray_t* gs = ray_fmt(got, 0);
                bool same = gs && ray_str_len(gs) == ray_str_len(ws) &&
                            memcmp(ray_str_ptr(gs), ray_str_ptr(ws), ray_str_len(ws)) == 0;
                if (gs) ray_release(gs);
                ray_release(got);
                if (!same) ray_release(ws);
                TEST_ASSERT_FMT(same, "%s mode %d, cancel before dispatch %d: a wrong answer", qs[qi], mode, k);
                answered++;
                break;   /* armed past the query's last dispatch */
            }
        }
        ray_release(ws);
        ray_query_test_cd_route(0);
        ray_query_test_cancel_net_off(false);
        TEST_ASSERT_FMT(cancelled > 0, "%s: no run cancelled", qs[qi]);
        (void)answered;
    }
    r = ray_eval_str("(set Tc 0) (set Ts 0) (set fj 0)");
    if (r) ray_release(r);
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rayforce_test_cdg_cancel"));
    PASS();
}

/* distinct_radix_first_ids' numeric kernel: a histogram, a scatter of
 * (value, row) pairs and a per-partition dedup marking first rows, each
 * pass on the pool reading the one before it.  A cancel landing before any
 * of its dispatches answers `cancel` with every block freed, or (armed past
 * the last) the ids — never a mismatch error from a short histogram, nor
 * counts and marks the skipped dedup left unwritten (heap scribbled).  Over
 * an I64 column and an F64 one with a null (the only F64 the kernel takes);
 * a cancel request (mode 0) and the pool's flag alone (mode 1). */
static test_result_t test_distinct_radix_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* r = ray_eval_str("(set di (til 300000)) (set dv (% (* di 7919) 100003))"
                            " (set dw (concat (as 'F64 dv) (enlist 0Nf))) (set di 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    static const char* const cols[] = { "dv", "dw" };
    for (size_t ci = 0; ci < sizeof cols / sizeof cols[0]; ci++) {
        ray_t* v = ray_eval_str(cols[ci]);
        TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
        ray_t* want = distinct_radix_first_ids(v);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want) && want->type == RAY_I64, "%s: the kernel declines", cols[ci]);
        int cancelled = 0;
        for (int mode = 0; mode < 2; mode++)
            for (int k = 1; k <= 16; k++) {
                int64_t live0 = cdg_live_blocks();
                ray_heap_test_scribble(true);
                ray_pool_test_cancel_at((uint32_t)k, mode & 1);
                ray_t* got = distinct_radix_first_ids(v);
                ray_pool_test_cancel_at(0, false);
                ray_heap_test_scribble(false);
                ray_clear_interrupt();
                if (!got) { ray_release(want); ray_release(v); }
                TEST_ASSERT_FMT(got != NULL, "%s mode %d, cancel before dispatch %d: NULL", cols[ci], mode, k);
                if (RAY_IS_ERR(got)) {
                    char code[16];
                    snprintf(code, sizeof code, "%s", ray_err_code(got));
                    bool is_cancel = strcmp(code, "cancel") == 0;
                    ray_error_free(got);
                    int64_t live = cdg_live_blocks() - live0;
                    if (!is_cancel || live) { ray_release(want); ray_release(v); }
                    TEST_ASSERT_FMT(is_cancel, "%s mode %d, cancel before dispatch %d: %s, not cancel",
                                    cols[ci], mode, k, code);
                    TEST_ASSERT_FMT(live == 0, "%s mode %d, cancel before dispatch %d: %lld blocks left",
                                    cols[ci], mode, k, (long long)live);
                    cancelled++;
                    continue;
                }
                bool same = got->type == RAY_I64 && got->len == want->len &&
                            memcmp(ray_data(got), ray_data(want), (size_t)want->len * sizeof(int64_t)) == 0;
                ray_release(got);
                if (!same) { ray_release(want); ray_release(v); }
                TEST_ASSERT_FMT(same, "%s mode %d, cancel before dispatch %d: wrong ids", cols[ci], mode, k);
                break;   /* armed past the kernel's last dispatch */
            }
        ray_release(want);
        ray_release(v);
        TEST_ASSERT_FMT(cancelled >= 6, "%s: %d runs cancelled, not one a dispatch and mode", cols[ci], cancelled);
    }
    r = ray_eval_str("(set dv 0) (set dw 0)");
    if (r) ray_release(r);
    PASS();
}

/* The eval-level grouping (a STR key beside a non-aggregate, here a literal
 * vector, which is broadcast without a gather) counts each group's distinct
 * values through count_distinct_per_group_groups: under 4 groups, or a
 * column the per-group tasks cannot read (F32), a gather per group on the
 * pool, then its count (exec_count_distinct, on the pool too: groups of
 * 100,000 rows).  A cancel landing before any dispatch answers `cancel`
 * with every block freed, or the answer, with the select's own net off
 * (modes 2, 3) as on — never a count of a subset the skipped gather left
 * unwritten (heap scribbled).  The gather has no check of its own: the
 * flag stays set, so the count's passes run none of their tasks, and its
 * check after them answers. */
static test_result_t test_cd_groups_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* r = ray_eval_str(
        "(set gi (til 300000))"
        "(set Tg (table [s x] (list (as 'STR (% gi 3)) (% (* gi 104729) 1000003))))"
        "(set Tg (select {s: s x: x xf: (as 'F32 x) from: Tg})) (set gi 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    static const char* const qs[] = {
        "(select {u: (count (distinct x)) w: [1 2] from: Tg by: s})",
        "(select {u: (count (distinct xf)) w: [1 2] from: Tg by: s})",
    };
    for (size_t qi = 0; qi < sizeof qs / sizeof qs[0]; qi++) {
        ray_t* want = ray_eval_str(qs[qi]);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s: the plain query fails", qs[qi]);
        ray_t* ws = ray_fmt(want, 0);
        ray_release(want);
        int cancelled = 0;
        for (int mode = 0; mode < 4; mode++) {
            ray_query_test_cancel_net_off(mode >= 2);
            for (int k = 1; k <= 96; k++) {
                int64_t live0 = cdg_live_blocks();
                ray_heap_test_scribble(true);
                ray_pool_test_cancel_at((uint32_t)k, mode & 1);
                ray_t* got = ray_eval_str(qs[qi]);
                ray_pool_test_cancel_at(0, false);
                ray_heap_test_scribble(false);
                ray_clear_interrupt();
                if (!got) { ray_test_hooks_off(); ray_release(ws); }
                TEST_ASSERT_FMT(got != NULL, "%s mode %d, cancel before dispatch %d: NULL", qs[qi], mode, k);
                if (RAY_IS_ERR(got)) {
                    char code[16];
                    snprintf(code, sizeof code, "%s", ray_err_code(got));
                    bool is_cancel = strcmp(code, "cancel") == 0;
                    ray_error_free(got);
                    int64_t live = cdg_live_blocks() - live0;
                    if (!is_cancel || live) { ray_test_hooks_off(); ray_release(ws); }
                    TEST_ASSERT_FMT(is_cancel, "%s mode %d, cancel before dispatch %d: %s, not cancel",
                                    qs[qi], mode, k, code);
                    TEST_ASSERT_FMT(live == 0, "%s mode %d, cancel before dispatch %d: %lld blocks left",
                                    qs[qi], mode, k, (long long)live);
                    cancelled++;
                    continue;
                }
                ray_t* gs = ray_fmt(got, 0);
                bool same = gs && ray_str_len(gs) == ray_str_len(ws) &&
                            memcmp(ray_str_ptr(gs), ray_str_ptr(ws), ray_str_len(ws)) == 0;
                if (gs) ray_release(gs);
                ray_release(got);
                if (!same) { ray_test_hooks_off(); ray_release(ws); }
                TEST_ASSERT_FMT(same, "%s mode %d, cancel before dispatch %d: a wrong answer", qs[qi], mode, k);
                break;   /* armed past the query's last dispatch */
            }
        }
        ray_release(ws);
        ray_query_test_cancel_net_off(false);
        TEST_ASSERT_FMT(cancelled > 0, "%s: no run cancelled", qs[qi]);
    }
    r = ray_eval_str("(set Tg 0)");
    if (r) ray_release(r);
    PASS();
}

/* A row expression (w: (+ x 1)) beside a per-group count distinct is
 * evaluated over the table, then gathered group by group, each gather of
 * 100,000 rows on the pool.  A cancel landing before any dispatch answers
 * `cancel` with every block freed, or the answer, with the select's own net
 * off (modes 2, 3) as on — never a w cell the skipped gather left unwritten
 * (heap scribbled).  Over the evaluator's grouping (a STR key) and the DAG
 * grouping's scatter to it (a SYM key). */
static test_result_t test_cd_groups_row_gather_cancel_at_dispatch(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_t* r = ray_eval_str(
        "(set gi (til 300000))"
        "(set Tw (table [s y x] (list (as 'STR (% gi 3)) (as 'SYM (as 'STR (% gi 3)))"
        " (% (* gi 104729) 1000003)))) (set gi 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r)); ray_release(r);
    static const char* const qs[] = {
        "(select {u: (count (distinct x)) w: (+ x 1) from: Tw by: s})",
        "(select {u: (count (distinct x)) w: (+ x 1) from: Tw by: y})",
    };
    for (size_t qi = 0; qi < sizeof qs / sizeof qs[0]; qi++) {
        ray_t* want = ray_eval_str(qs[qi]);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want), "%s: the plain query fails", qs[qi]);
        ray_t* ws = ray_fmt(want, 0);
        ray_release(want);
        int cancelled = 0;
        for (int mode = 0; mode < 4; mode++) {
            ray_query_test_cancel_net_off(mode >= 2);
            for (int k = 1; k <= 96; k++) {
                int64_t live0 = cdg_live_blocks();
                ray_heap_test_scribble(true);
                ray_pool_test_cancel_at((uint32_t)k, mode & 1);
                ray_t* got = ray_eval_str(qs[qi]);
                ray_pool_test_cancel_at(0, false);
                ray_heap_test_scribble(false);
                ray_clear_interrupt();
                if (!got) { ray_test_hooks_off(); ray_release(ws); }
                TEST_ASSERT_FMT(got != NULL, "%s mode %d, cancel before dispatch %d: NULL", qs[qi], mode, k);
                if (RAY_IS_ERR(got)) {
                    char code[16];
                    snprintf(code, sizeof code, "%s", ray_err_code(got));
                    bool is_cancel = strcmp(code, "cancel") == 0;
                    ray_error_free(got);
                    int64_t live = cdg_live_blocks() - live0;
                    if (!is_cancel || live) { ray_test_hooks_off(); ray_release(ws); }
                    TEST_ASSERT_FMT(is_cancel, "%s mode %d, cancel before dispatch %d: %s, not cancel",
                                    qs[qi], mode, k, code);
                    TEST_ASSERT_FMT(live == 0, "%s mode %d, cancel before dispatch %d: %lld blocks left",
                                    qs[qi], mode, k, (long long)live);
                    cancelled++;
                    continue;
                }
                ray_t* gs = ray_fmt(got, 0);
                bool same = gs && ray_str_len(gs) == ray_str_len(ws) &&
                            memcmp(ray_str_ptr(gs), ray_str_ptr(ws), ray_str_len(ws)) == 0;
                if (gs) ray_release(gs);
                ray_release(got);
                if (!same) { ray_test_hooks_off(); ray_release(ws); }
                TEST_ASSERT_FMT(same, "%s mode %d, cancel before dispatch %d: a wrong answer", qs[qi], mode, k);
                break;   /* armed past the query's last dispatch */
            }
        }
        ray_release(ws);
        ray_query_test_cancel_net_off(false);
        TEST_ASSERT_FMT(cancelled > 0, "%s: no run cancelled", qs[qi]);
    }
    r = ray_eval_str("(set Tw 0)");
    if (r) ray_release(r);
    PASS();
}

/* #1635: a TIMESPAN group key takes the route a TIMESTAMP key holding the
 * same values takes (v2, in memory and partitioned), not the legacy ladder,
 * and every answer is the legacy route's (route 1 forces it), byte for
 * byte: single and two-key, a key with nulls, under where:.  The one
 * exception is the dense slots (a small range of keys), below. */
static bool span_key_ser_eq(ray_t* a, ray_t* b) {
    ray_t* sa = ray_ser(a);
    ray_t* sb = ray_ser(b);
    bool eq = sa && sb && !RAY_IS_ERR(sa) && !RAY_IS_ERR(sb) && sa->len == sb->len &&
              memcmp(ray_data(sa), ray_data(sb), (size_t)sa->len) == 0;
    if (sa && !RAY_IS_ERR(sa)) ray_release(sa);
    if (sb && !RAY_IS_ERR(sb)) ray_release(sb);
    return eq;
}
static test_result_t test_timespan_key_v2_route(void) {
    char dir[96];
    snprintf(dir, sizeof dir, "/tmp/rf_agg_span_key_%lld", wave_pid());
    (void)ray_test_rm_rf(dir);
    char src[1400];
    snprintf(src, sizeof src,
        "(set skn 200000) (set skh (%% (* (til skn) 7919) 24)) "
        "(set SK (table [t s k v] (list (as 'TIMESTAMP (* 3600000000000 skh)) (* 0D01:00:00 skh) "
        "(%% (til skn) 5) (as 'F64 (%% (* (til skn) 7919) 1000))))) "
        "(set SK (update {tn: t sn: s from: SK})) "
        "(set SK (update {tn: 0Np sn: 0Nn from: SK where: (== (%% (til skn) 13) 0)})) "
        "(.db.splayed.set \"%s/1/T/\" (take SK 50000)) (.db.splayed.set \"%s/2/T/\" (take (drop SK 50000) 50000)) "
        "(.db.splayed.set \"%s/3/T/\" (take (drop SK 100000) 50000)) (.db.splayed.set \"%s/4/T/\" (drop SK 150000)) "
        "(set SP (.db.parted.get \"%s/\" 'T))", dir, dir, dir, dir, dir);
    ray_t* setup = ray_eval_str(src);
    TEST_ASSERT_FMT(setup && !RAY_IS_ERR(setup), "setup: %s", ray_error_msg());
    ray_release(setup);
    static const char* const tabs[] = { "SK", "SP" };
    /* the key, with %c for the temporal letter: s (TIMESPAN) or t (TIMESTAMP) */
    static const char* const keys[] = { "%c", "[%c k]", "%cn" };
    static const char* const aggs[] = {
        "a: (avg v) n: (count v)", "sm: (sum v) mn: (min v) mx: (max v)", "f: (first v) l: (last v)",
    };
    static const char* const whs[] = { "", " where: (> v 100.0)" };
    for (size_t ti = 0; ti < 2; ti++)
        for (size_t ki = 0; ki < 3; ki++)
            for (size_t ai = 0; ai < 3; ai++)
                for (size_t wi = 0; wi < 2; wi++) {
                    char key[16], qs[400], qt[400];
                    char kfmt[16];
                    snprintf(kfmt, sizeof kfmt, "%s", keys[ki]);
                    snprintf(key, sizeof key, kfmt, 's');
                    snprintf(qs, sizeof qs, "(select {from: %s by: %s %s%s})", tabs[ti], key, aggs[ai], whs[wi]);
                    snprintf(key, sizeof key, kfmt, 't');
                    snprintf(qt, sizeof qt, "(select {from: %s by: %s %s%s})", tabs[ti], key, aggs[ai], whs[wi]);
                    agg_route_reset();
                    ray_t* rt = ray_eval_str(qt);
                    agg_route_stats_t st_t = agg_route_stats();
                    agg_route_reset();
                    ray_t* rs = ray_eval_str(qs);
                    agg_route_stats_t st_s = agg_route_stats();
                    ray_group_test_route(1);
                    ray_t* rl = ray_eval_str(qs);
                    ray_group_test_route(0);
                    bool ok = rs && rt && rl && !RAY_IS_ERR(rs) && !RAY_IS_ERR(rt) && !RAY_IS_ERR(rl);
                    bool same_route = memcmp(st_s.routes, st_t.routes, sizeof st_s.routes) == 0;
                    bool same_answer = ok && span_key_ser_eq(rs, rl);
                    uint64_t legacy = st_s.routes[AGG_ROUTE_LEGACY], legacy_t = st_t.routes[AGG_ROUTE_LEGACY];
                    for (int k = 0; k < 3; k++) {
                        ray_t* o = k == 0 ? rs : k == 1 ? rt : rl;
                        if (o && RAY_IS_ERR(o)) ray_error_free(o); else if (o) ray_release(o);
                    }
                    TEST_ASSERT_FMT(ok, "%s: error", qs);
                    TEST_ASSERT_FMT(same_route, "%s: routes differ from the TIMESTAMP key's (legacy %llu vs %llu)",
                                    qs, (unsigned long long)legacy, (unsigned long long)legacy_t);
                    TEST_ASSERT_FMT(same_answer, "%s: differs from the legacy route", qs);
                }
    /* Densely spaced span keys (a small range of nanoseconds), where a
     * TIMESTAMP or I64 key takes the dense slots: a TIMESPAN key keeps a
     * route that emits the groups in first-seen order, so a sort after the
     * group keeps the documented tie order (the group whose first source
     * row comes first wins a tie, docs/queries/select.md) and every answer,
     * row order included, is the legacy route's. */
    ray_t* dsetup = ray_eval_str(
        "(set SD (table [s v k c] (list (as 'TIMESPAN (take [2 0Nl -1 0] 65536)) (take [1 2 3 4] 65536) "
        "(% (til 65536) 3) (take [7] 65536)))) "
        "(set SE (table [s v] (list (as 'TIMESPAN (take [2 0Nl -1 0 5 3] 200000)) (% (til 200000) 1000))))");
    TEST_ASSERT_FMT(dsetup && !RAY_IS_ERR(dsetup), "dense setup: %s", ray_error_msg());
    ray_release(dsetup);
    static const char* const dq[] = {
        "(select {from: SD by: s r: (count v) asc: r take: 2})",
        "(select {from: SD by: s r: (count v) desc: r take: 2})",
        "(select {from: SD by: s r: (count v) where: (> v 0) asc: r take: 2})",
        "(select {from: SD by: [s c] r: (count v) asc: r take: 2})",
        "(select {from: SD by: s r: (count v) s2: (sum v)})",
        "(select {from: SD by: [s k] r: (count v) asc: r take: 3})",
        "(select {from: SE by: s n: (count v) a: (avg v) asc: n take: 4})",
        "(select {from: SE by: s n: (count v) f: (first v) l: (last v)})",
    };
    for (size_t q = 0; q < sizeof dq / sizeof dq[0]; q++) {
        agg_route_reset();
        ray_t* got = ray_eval_str(dq[q]);
        agg_route_stats_t st = agg_route_stats();
        ray_group_test_route(1);
        ray_t* want = ray_eval_str(dq[q]);
        ray_group_test_route(0);
        bool ok = got && want && !RAY_IS_ERR(got) && !RAY_IS_ERR(want);
        bool same = ok && span_key_ser_eq(got, want);
        if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
        if (want && RAY_IS_ERR(want)) ray_error_free(want); else if (want) ray_release(want);
        TEST_ASSERT_FMT(ok, "%s: error", dq[q]);
        TEST_ASSERT_FMT(st.routes[AGG_ROUTE_LEGACY] == 0, "%s: took the legacy route", dq[q]);
        TEST_ASSERT_FMT(same, "%s: differs from the legacy route (order included)", dq[q]);
    }
    /* the review's case: every group has 16384 rows, and 2 and null come first */
    ray_t* tie = ray_eval_str("(as 'I64 (at (select {from: SD by: s r: (count v) asc: r take: 2}) 's))");
    TEST_ASSERT_TRUE(tie && !RAY_IS_ERR(tie) && tie->type == RAY_I64 && tie->len == 2);
    bool tie_ok = ((int64_t*)ray_data(tie))[0] == 2 && ((int64_t*)ray_data(tie))[1] == NULL_I64;
    ray_release(tie);
    TEST_ASSERT_FMT(tie_ok, "sorted take: not the first-seen groups [2 0Nl]");
    (void)ray_test_rm_rf(dir);
    PASS();
}

/* cov, scov and pearson_corr against an independent two-pass reference in double-double
 * arithmetic (about 106 bits), on every route: the direct call, the default
 * v2 route, the legacy direct-array and hash/radix routes (route 1, 2),
 * keyless, by a low- and a high-cardinality key, with and without where:,
 * an index slice and a two-partition parted table, at one and at four
 * workers (#1847).  The shapes are the adversarial ones: large values close
 * together, a constant column (3e38, and an I64 one at INT64_MAX), ordinary
 * data, integers about 1e15, integers near 2^53 and near 2^63 (exact
 * differences in int64), two halves of the rows with means 2e9 apart (the
 * partitions and the workers' parts), outliers first (0 before
 * 1e8 + [0 1 2 3]), at rows 0 and 63 among zeros, at the powers of two and
 * last, four seeded random shapes with outliers at random rows (offsets up
 * to 1e140), and, unchecked beyond not failing, magnitudes from 1e150
 * (+-1e308 against +-1e-308, +-1e150, ten ulps on 1e150, a subnormal x
 * against 0 and 1e300).  F64, F32 and I64 where they apply, each with and
 * without nulls (a pair with a null side is skipped).
 *
 * The tolerance is 1e-9 of the pair's spread, sqrt(var x * var y), for any
 * order of the rows: the sums are taken about a pivot that moves to the
 * running mean at every power of two from 8 (a merge re-expresses the smaller
 * part about the larger part's pivot), so they carry the rounding of a sum
 * of n terms of the spread's size, at most about 3*n*u of the spread
 * (u = 2^-53): 4e-11 at these 120,000 rows, within the tolerance.  The
 * bound grows with n, so 1e-9 holds up to about 3 million rows a group,
 * not beyond.  pearson_corr is checked to 1e-9 of the correlation (its
 * bound about 6*n*u, 8e-11 here), and must be the null exactly where a side
 * has no spread.  A constant side gives cov 0 exactly.  The reference scales each side by a power of two first, so
 * its squares never overflow. */
typedef struct { double hi, lo; } cdd_t;
static cdd_t cdd_qsum(double a, double b) { double s = a + b; return (cdd_t){ s, b - (s - a) }; }
static cdd_t cdd_add(cdd_t a, cdd_t b) {
    double s = a.hi + b.hi, bb = s - a.hi, e = (a.hi - (s - bb)) + (b.hi - bb);
    return cdd_qsum(s, e + a.lo + b.lo);
}
static cdd_t cdd_mul(cdd_t a, cdd_t b) {
    double p = a.hi * b.hi, e = fma(a.hi, b.hi, -p) + a.hi * b.lo + a.lo * b.hi;
    return cdd_qsum(p, e);
}
static cdd_t cdd_neg(cdd_t a) { return (cdd_t){ -a.hi, -a.lo }; }
static cdd_t cdd_div(cdd_t a, double d) {
    double q1 = a.hi / d;
    cdd_t r = cdd_add(a, cdd_neg(cdd_mul((cdd_t){ q1, 0 }, (cdd_t){ d, 0 })));
    return cdd_qsum(q1, r.hi / d);
}
/* an int64 exactly, scaled by 2^-e */
static cdd_t cdd_i64(int64_t x, int e) {
    double hi = (double)x;
    if (hi >= 9223372036854775808.0) hi = 9223372036854774784.0;
    double lo = (double)(x - (int64_t)hi);
    return (cdd_t){ ldexp(hi, -e), ldexp(lo, -e) };
}
typedef struct { double n; cdd_t mx, my, cxx, cyy, cxy; } comom_ref_t;

enum { CM_SHAPES = 20 };
/* shapes 16-19: seeded random values, outliers at random rows */
static double comom_u01(int shape, int64_t i, int salt) {
    uint64_t z = (uint64_t)i * 0x9E3779B97F4A7C15ull + (uint64_t)(shape * 131 + salt) * 0xD1B54A32D192ED03ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return (double)(z >> 11) * 0x1p-53;
}
static double comom_rand(int shape, int64_t i, bool y) {
    static const double base[4] = { 1e12, -3e8, 7.5e4, 1e140 };
    static const double spread[4] = { 1000.0, 0.5, 3.0, 1e135 };
    static const double outl[4] = { 1e14, 4e10, -2e7, 5e146 };
    int k = shape - 16;
    double v = base[k] * (y ? -0.5 : 1.0) + spread[k] * (comom_u01(shape, i, y ? 2 : 1) - 0.5);
    if (comom_u01(shape, i, y ? 4 : 3) < 0.001) v += outl[k] * (y ? 0.25 : 1.0);
    return v;
}
static double comom_case_x(int shape, int64_t i) {
    double s = (i % 2) ? 1.0 : -1.0;
    switch (shape) {
        case 0:  return 1e8 + (double)(i % 4);
        case 1:  return 3e38;
        case 2:  return ((double)((i * 37) % 1000) - 400.25) * 0.5;
        case 3:  return 1e15 + (double)(i % 1000);
        case 4:  return s * 1e308;
        case 5:  return 9007199254740992.0 + (double)(i % 7) * 3.0;
        case 7:  return 1e150 + (double)(i % 4) * 1e135;
        case 8:  return (i < 60000 ? 1e9 : -1e9) + (double)(i % 5);
        case 10: return s * 1e150;                     /* review 2, finding 1 */
        case 11: return (i % 2) ? 5e-324 : 0.0;         /* review 2, finding 3 */
        case 12: return (i == 0 || i == 63) ? 1e8 : 0.0;  /* review 4, finding 1 */
        case 14: return (i & (i - 1)) == 0 ? 1e9 : 1e3 + (double)(i % 7);   /* at powers of two */
        case 15: return i >= 119998 ? -1e9 : 5e6 + (double)(i % 11);          /* outliers last */
        case 16: case 17: case 18: case 19: return comom_rand(shape, i, false);
        default: return i == 0 ? 0.0 : 1e8 + (double)(i % 4);
    }
}
static double comom_case_y(int shape, int64_t i) {
    double s = (i % 2) ? 1.0 : -1.0;
    switch (shape) {
        case 0:  return 7e7 - 3.0 * (double)(i % 5) + (double)(i % 4);
        case 1:  return 3e38;
        case 2:  return (double)((i * 91) % 777) * 0.125;
        case 3:  return 2e15 - 2.0 * (double)(i % 1000) + (double)(i % 7);
        case 4:  return s * 1e-308 * (1.0 + 0.25 * (double)(i % 3));
        case 5:  return 9007199254740993.0 - (double)(i % 5);
        case 7:  return -0.5e150 - (double)(i % 3) * 1e135;
        case 8:  return (double)(i % 3);
        case 10: return s * 1e150 * (1.0 + 0.25 * (double)(i % 3));
        case 11: return (i % 2) ? 1e300 : 0.0;
        case 12: return (i == 0 || i == 63) ? 1e8 : (double)(i % 3);
        case 14: return (i & (i - 1)) == 0 ? -2e9 : 3e3 - (double)(i % 5);
        case 15: return i >= 119998 ? 3e9 : -2e6 + (double)(i % 13);
        case 16: case 17: case 18: case 19: return comom_rand(shape, i, true);
        default: return i == 0 ? 0.0 : 1e8 + (double)(i % 4);
    }
}
/* shape 6, I64 only: near 2^63 on both ends (never INT64_MIN, the null) */
static int64_t comom_case_i(int shape, int64_t i, bool y) {
    if (shape == 13) return INT64_MAX;                 /* review 4, finding 3: a constant at INT64_MAX */
    if (shape == 6) return y ? INT64_MIN + 1 + (i % 7) : INT64_MAX - (i % 1000) * 3;
    if (shape == 5) return y ? (INT64_C(1) << 53) + 1 - (i % 5) : (INT64_C(1) << 53) + (i % 7) * 3;
    return (int64_t)(y ? comom_case_y(shape, i) : comom_case_x(shape, i));
}

static cdd_t comom_val(ray_t* v, int64_t i, int e) {
    if (v->type == RAY_F64) return (cdd_t){ ldexp(((double*)ray_data(v))[i], -e), 0 };
    if (v->type == RAY_F32) return (cdd_t){ ldexp((double)((float*)ray_data(v))[i], -e), 0 };
    if (v->type == RAY_I32) return cdd_i64(((int32_t*)ray_data(v))[i], e);
    if (v->type == RAY_I16) return cdd_i64(((int16_t*)ray_data(v))[i], e);
    if (v->type == RAY_U8 || v->type == RAY_BOOL) return cdd_i64(((uint8_t*)ray_data(v))[i], e);
    return cdd_i64(((int64_t*)ray_data(v))[i], e);
}
static int comom_exp(ray_t* v, int64_t n) {
    double m = 0;
    for (int64_t i = 0; i < n; i++) {
        cdd_t c = comom_val(v, i, 0);
        if (fabs(c.hi) > m && !ray_vec_is_null(v, i)) m = fabs(c.hi);
    }
    int e = 0;
    if (m > 0) frexp(m, &e);
    return e;
}

/* The largest magnitude of a column's non-null values. */
static double comom_maxabs(ray_t* v, int64_t n) {
    double m = 0;
    for (int64_t i = 0; i < n; i++) {
        cdd_t c = comom_val(v, i, 0);
        if (fabs(c.hi) > m && !ray_vec_is_null(v, i)) m = fabs(c.hi);
    }
    return m;
}

/* The two-pass double-double reference of each group g of gid[0..n) (ng
 * groups), each side scaled by 2^-ex, 2^-ey; a pair with a null side is
 * skipped. */
static void comom_ref_build(ray_t* x, ray_t* y, const int64_t* gid, int64_t n, int64_t ng,
                            int ex, int ey, comom_ref_t* ref) {
    memset(ref, 0, (size_t)ng * sizeof(comom_ref_t));
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1)
            for (int64_t g = 0; g < ng; g++)
                if (ref[g].n > 0) {
                    ref[g].mx = cdd_div(ref[g].mx, ref[g].n);
                    ref[g].my = cdd_div(ref[g].my, ref[g].n);
                }
        for (int64_t i = 0; i < n; i++) {
            if (ray_vec_is_null(x, i) || ray_vec_is_null(y, i)) continue;
            comom_ref_t* r = &ref[gid[i]];
            cdd_t xv = comom_val(x, i, ex), yv = comom_val(y, i, ey);
            if (pass == 0) { r->n += 1; r->mx = cdd_add(r->mx, xv); r->my = cdd_add(r->my, yv); }
            else {
                cdd_t dx = cdd_add(xv, cdd_neg(r->mx)), dy = cdd_add(yv, cdd_neg(r->my));
                r->cxx = cdd_add(r->cxx, cdd_mul(dx, dx));
                r->cyy = cdd_add(r->cyy, cdd_mul(dy, dy));
                r->cxy = cdd_add(r->cxy, cdd_mul(dx, dy));
            }
        }
    }
}

/* Checks a query's two columns c s (after the keys, if any) against
 * ref[group] for groups 0..ng (keyed by column 0 when keyed); unchecked: a
 * side reaches 1e150, where no answer is promised. */
static test_result_t comom_check(ray_t* out, const char* q, bool keyed, const comom_ref_t* ref,
                                 int64_t ng, int ex, int ey, const char* tag, bool unchecked,
                                 const char* cols) {
    TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "%s %s failed: %s", tag, q, out ? ray_err_code(out) : "NULL");
    int64_t rows = out->type == RAY_TABLE ? ray_table_nrows(out) : 1;
    TEST_ASSERT_FMT(rows == ng, "%s %s: %lld groups", tag, q, (long long)rows);
    ray_t* kc = keyed ? ray_table_get_col_idx(out, 0) : NULL;
    for (int64_t r = 0; r < ng; r++) {
        int64_t g = 0;
        if (kc) g = kc->type == RAY_SYM ? ray_read_sym(ray_data(kc), r, kc->type, kc->attrs)
                                        : ((int64_t*)ray_data(kc))[r];
        if (kc && kc->type == RAY_SYM) {
            ray_t* sn = ray_sym_str(g);
            g = sn ? ray_str_ptr(sn)[0] - 'a' : -1;
        }
        TEST_ASSERT_TRUE(g >= 0 && g < ng);
        const comom_ref_t* e = &ref[g];
        double cxx = e->cxx.hi, cyy = e->cyy.hi;
        double scale = sqrt(cxx / e->n) * sqrt(cyy / e->n);   /* scaled units */
        for (int a = 0; cols[a]; a++) {
            char k = cols[a];   /* c cov, s scov, p pearson_corr */
            double got;
            if (out->type == RAY_TABLE) {
                ray_t* col = ray_table_get_col_idx(out, (keyed ? 1 : 0) + a);
                got = ((double*)ray_data(col))[r];
            } else {
                got = out->f64;   /* the direct call answers one atom */
            }
            bool isnull = got != got;
            bool want_null = e->n < (k == 'c' ? 1 : 2) || (k == 'p' && (!(cxx > 0) || !(cyy > 0)));
            if (want_null) {
                TEST_ASSERT_FMT(isnull, "%s %s group %lld agg %c: %.17g, want the null", tag, q, (long long)g, k, got);
                continue;
            }
            if (unchecked) continue;
            double want = k == 'c' ? cdd_div(e->cxy, e->n).hi : k == 's' ? cdd_div(e->cxy, e->n - 1).hi
                        : e->cxy.hi / (sqrt(cxx) * sqrt(cyy));
            TEST_ASSERT_FMT(!isnull, "%s %s group %lld agg %c: the null, want %.17g", tag, q, (long long)g, k,
                            k == 'p' ? want : ldexp(want, ex + ey));
            double gs = k == 'p' ? got : ldexp(got, -(ex + ey));
            double tol = k == 'p' ? 1e-9 : 1e-9 * scale + 1e-300;
            TEST_ASSERT_FMT(fabs(gs - want) <= tol, "%s %s group %lld agg %c: got %.17g want %.17g",
                            tag, q, (long long)g, k, got, k == 'p' ? want : ldexp(want, ex + ey));
        }
    }
    PASS();
}

/* Shapes [s0, s1) of the large-magnitude sweep.  The sweep is split in four
 * so that no one test runs for minutes under the sanitizers: whole, it
 * takes about 200 s under ASan on a fast machine and passed the parallel
 * runner's 600 s limit on a 4-core runner. */
static test_result_t comoment_large_magnitude(int s0, int s1) {
    const int64_t n = 120000, nhi = 40000;
    static const char* const keys[] = { NULL, "klo", "khi" };
    static const int64_t ngroups[] = { 1, 3, 40000 };
    comom_ref_t* ref = calloc((size_t)nhi, sizeof(comom_ref_t));
    TEST_ASSERT_NOT_NULL(ref);
    char root[64];
    snprintf(root, sizeof root, "/tmp/rayforce_comoment_%ld", (long)getpid());
    for (int workers = 1; workers <= 4; workers += 3) {
        ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(workers), RAY_OK);
        for (int shape = s0; shape < s1; shape++) {
            for (int wn = 0; wn < 6; wn++) {   /* F64, F32, I64; then each with nulls */
                int width = wn % 3; bool nulls = wn >= 3;
                bool int_ok = shape == 0 || shape == 3 || shape == 5 || shape == 6 || shape == 8 || shape == 9 ||
                              (shape >= 12 && shape <= 15);
                bool f32_ok = shape == 0 || shape == 1 || shape == 2 || shape == 8 || shape == 9 ||
                              shape == 12 || shape == 14 || shape == 15 || shape == 17 || shape == 18;
                if ((width == 2 && !int_ok) || (width == 1 && !f32_ok) || (width == 0 && (shape == 6 || shape == 13)))
                    continue;
                ray_t* klo = ray_vec_new(RAY_I64, n);
                ray_t* khi = ray_vec_new(RAY_I64, n);
                int8_t vt = width == 0 ? RAY_F64 : width == 1 ? RAY_F32 : RAY_I64;
                ray_t* x = ray_vec_new(vt, n);
                ray_t* y = ray_vec_new(vt, n);
                TEST_ASSERT_TRUE(klo && khi && x && y);
                klo->len = khi->len = x->len = y->len = n;
                for (int64_t i = 0; i < n; i++) {
                    ((int64_t*)ray_data(klo))[i] = i % 3;
                    ((int64_t*)ray_data(khi))[i] = (i * 7919) % nhi;
                    double xv = comom_case_x(shape, i), yv = comom_case_y(shape, i);
                    if (width == 0) { ((double*)ray_data(x))[i] = xv; ((double*)ray_data(y))[i] = yv; }
                    else if (width == 1) { ((float*)ray_data(x))[i] = (float)xv; ((float*)ray_data(y))[i] = (float)yv; }
                    else { ((int64_t*)ray_data(x))[i] = comom_case_i(shape, i, false);
                           ((int64_t*)ray_data(y))[i] = comom_case_i(shape, i, true); }
                    if (nulls && i > 0 && (i % 11 == 0 || i % 13 == 5))
                        ray_vec_set_null(i % 11 == 0 ? x : y, i, true);
                }
                int ex = comom_exp(x, n), ey = comom_exp(y, n);
                bool big = comom_maxabs(x, n) >= 1e150 || comom_maxabs(y, n) >= 1e150;
                ray_t* t = ray_table_new(4);
                t = ray_table_add_col(t, ray_sym_intern("klo", 3), klo);
                t = ray_table_add_col(t, ray_sym_intern("khi", 3), khi);
                t = ray_table_add_col(t, ray_sym_intern("x", 1), x);
                t = ray_table_add_col(t, ray_sym_intern("y", 1), y);
                ray_env_set(ray_sym_intern("comt", 4), t);
                ray_release(t); ray_release(klo); ray_release(khi);
                char tag[96];
                snprintf(tag, sizeof tag, "workers %d shape %d width %d nulls %d:", workers, shape, width, nulls);
                /* the index-slice table (a grouped symbol key, a b c for klo) and two partitions */
                char setup[1536];
                snprintf(setup, sizeof setup,
                         "(do (set comts (table [sk x y] (list (.attr.set 'grouped (at ['a 'b 'c] (at comt 'klo))) "
                         "(at comt 'x) (at comt 'y)))) (.sys.exec \"rm -rf %s\") "
                         "(.db.splayed.set \"%s/2024.01.01/t/\" (take (select {klo: klo x: x y: y from: comt}) 60000)) "
                         "(.db.splayed.set \"%s/2024.01.02/t/\" (drop (select {klo: klo x: x y: y from: comt}) 60000)) "
                         "(set comp (.db.parted.get \"%s/\" 't)) 0)", root, root, root, root);
                ray_t* su = ray_eval_str(setup);
                TEST_ASSERT_FMT(su && !RAY_IS_ERR(su), "%s setup", tag);
                ray_release(su);
                for (int kf = 0; kf < 3; kf++) {
                    int64_t ng = ngroups[kf];
                    memset(ref, 0, (size_t)ng * sizeof(comom_ref_t));
                    for (int pass = 0; pass < 2; pass++) {
                        if (pass == 1)
                            for (int64_t g = 0; g < ng; g++) {
                                if (ref[g].n > 0) {
                                    ref[g].mx = cdd_div(ref[g].mx, ref[g].n);
                                    ref[g].my = cdd_div(ref[g].my, ref[g].n);
                                }
                            }
                        for (int64_t i = 0; i < n; i++) {
                            if (nulls && (ray_vec_is_null(x, i) || ray_vec_is_null(y, i))) continue;
                            int64_t g = kf == 0 ? 0 : kf == 1 ? i % 3 : (i * 7919) % nhi;
                            cdd_t xv = comom_val(x, i, ex), yv = comom_val(y, i, ey);
                            comom_ref_t* r = &ref[g];
                            if (pass == 0) { r->n += 1; r->mx = cdd_add(r->mx, xv); r->my = cdd_add(r->my, yv); }
                            else {
                                cdd_t dx = cdd_add(xv, cdd_neg(r->mx)), dy = cdd_add(yv, cdd_neg(r->my));
                                r->cxx = cdd_add(r->cxx, cdd_mul(dx, dx));
                                r->cyy = cdd_add(r->cyy, cdd_mul(dy, dy));
                                r->cxy = cdd_add(r->cxy, cdd_mul(dx, dy));
                            }
                        }
                    }
                    for (int where = 0; where < 2; where++)
                        for (int route = 0; route <= 2; route++) {
                            char q[256];
                            snprintf(q, sizeof q, "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) "
                                     "from:comt%s%s%s})", kf ? " by:" : "", kf ? keys[kf] : "",
                                     where ? " where:(>= klo 0)" : "");
                            ray_group_test_route(route);
                            ray_t* out = ray_eval_str(q);
                            ray_group_test_route(0);
                            test_result_t tr = comom_check(out, q, kf > 0, ref, ng, ex, ey, tag, big, "csp");
                            ray_release(out);
                            if (tr.status != TEST_PASS) { free(ref); return tr; }
                        }
                    static const char* const extra[2][3] = {
                        { "(cov (at comt 'x) (at comt 'y))",
                          "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) from:comp})", NULL },
                        { "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) from:comts by:sk where:(in sk ['a 'b 'c])})",
                          "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) from:comp by:klo})", NULL },
                    };
                    for (int j = 0; kf < 2 && extra[kf][j]; j++) {
                        ray_t* out = ray_eval_str(extra[kf][j]);
                        test_result_t tr = comom_check(out, extra[kf][j], kf > 0, ref, ng, ex, ey, tag, big,
                                                       strncmp(extra[kf][j], "(cov", 4) == 0 ? "c" : "csp");
                        ray_release(out);
                        if (tr.status != TEST_PASS) { free(ref); return tr; }
                    }
                }
                ray_release(x); ray_release(y);
            }
        }
    }
    free(ref);
    char rm[256];
    snprintf(rm, sizeof rm, "(do (set comt 0) (set comts 0) (set comp 0) (.sys.exec \"rm -rf %s\") 0)", root);
    ray_release(ray_eval_str(rm));
    PASS();
}
_Static_assert(CM_SHAPES == 20, "comoment_large_magnitude_* cover shapes 0-19 in four parts");
static test_result_t test_comoment_large_magnitude_a(void) { return comoment_large_magnitude(0, 5); }
static test_result_t test_comoment_large_magnitude_b(void) { return comoment_large_magnitude(5, 10); }
static test_result_t test_comoment_large_magnitude_c(void) { return comoment_large_magnitude(10, 15); }
static test_result_t test_comoment_large_magnitude_d(void) { return comoment_large_magnitude(15, 20); }

/* The legacy direct-array route keeps a co-moment slot's pair in its own
 * array (cov_ky, #1847): an allocation that fails, any of them, answers oom
 * or the unfailed groups and values, never a group summed about a pair it
 * did not keep.  A fallback route sums about its own running means, so cov
 * and scov match to the tolerance (1e-9 of a spread of about 1.6), the
 * keys and wsum exactly. */
static test_result_t test_comoment_alloc_fail(void) {
    ray_t* init = ray_eval_str(
        "(set comaf (table [j x y] (list (% (til 70000) 7) (+ 1e8 (as 'F64 (% (til 70000) 4))) "
        "(- 3.0 (as 'F64 (% (til 70000) 5))))))");
    TEST_ASSERT_NOT_NULL(init); TEST_ASSERT_FALSE(RAY_IS_ERR(init)); ray_release(init);
    const char* q = "(select {c: (cov x y) s: (scov x y) w: (wsum x y) from: comaf by: j asc: j})";
    ray_group_test_route(1);
    ray_t* want = ray_eval_str(q);
    TEST_ASSERT_TRUE(want && !RAY_IS_ERR(want));
    TEST_ASSERT_EQ_I(ray_table_nrows(want), 7);
    int64_t fails = 0;
    for (int64_t n = 1; n <= 4000; n++) {
        ray_group_alloc_fail_for_test(n);
        ray_t* got = ray_eval_str(q);
        bool fired = ray_group_alloc_fail_fired_for_test();
        ray_group_alloc_fail_for_test(0);
        if (got && RAY_IS_ERR(got)) {
            TEST_ASSERT_FMT(strcmp(ray_err_code(got), "oom") == 0, "allocation %lld fails: %s, not oom",
                            (long long)n, ray_err_code(got));
            ray_error_free(got);
            fails++;
            continue;
        }
        TEST_ASSERT_NOT_NULL(got);
        TEST_ASSERT_FMT(got->type == RAY_TABLE && ray_table_nrows(got) == 7,
                        "allocation %lld fails: other groups", (long long)n);
        for (int64_t c = 0; c < 4; c++) {
            ray_t* gc = ray_table_get_col_idx(got, c);
            ray_t* wc = ray_table_get_col_idx(want, c);
            TEST_ASSERT_TRUE(gc && wc && gc->type == wc->type);
            for (int64_t r = 0; r < 7; r++) {
                bool same = c == 0 ? ((int64_t*)ray_data(gc))[r] == ((int64_t*)ray_data(wc))[r]
                          : c == 3 ? ((double*)ray_data(gc))[r] == ((double*)ray_data(wc))[r]
                          : fabs(((double*)ray_data(gc))[r] - ((double*)ray_data(wc))[r]) <= 1e-9;
                TEST_ASSERT_FMT(same, "allocation %lld fails: column %lld row %lld differs",
                                (long long)n, (long long)c, (long long)r);
            }
        }
        ray_release(got);
        if (!fired) break;
    }
    ray_group_test_route(0);
    TEST_ASSERT_FMT(fails > 0, "no allocation failure answered oom");
    ray_release(want);
    ray_release(ray_eval_str("(set comaf 0)"));
    PASS();
}


/* A seeded randomized search for cov, scov and pearson_corr against the double-double
 * reference (#1847): each case draws a type pair (F64, F32, I64, I32, and
 * mixed I64 x F64, F64 x I64, I32 x F64, F32 x I32, F64 x I16, I16 x U8,
 * BOOL x F64, F32 x F64, U8 x I64), a magnitude up to 1e149 (1e37 for
 * F32, int64's range for an integer side, reduced into a narrower one), a
 * spread relative to it down to 1e-15, a
 * handful of outliers, a row order (shuffled, sorted, reversed, outliers
 * first, last or at the powers of two, two alternating clusters) and
 * sometimes nulls.  Every case runs the direct call, keyless, by a 3-key
 * and a high-cardinality column with and without where:, under routes 0, 1
 * and 2, and an index slice, at 1 and 4 workers.  Every cell must be within
 * 1e-9 of its group's spread: groups hold at most 70,000 rows, where the
 * rounding bound of a sum of n terms, about 3*n*u of the spread, is 2.3e-11
 * (pearson_corr: 1e-9 of the correlation, its bound about 6*n*u).  COMOM_SEARCH_CASES cases from COMOM_SEARCH_SEED. */
#ifndef COMOM_SEARCH_CASES
#define COMOM_SEARCH_CASES 24
#endif
#ifndef COMOM_SEARCH_SEED
#define COMOM_SEARCH_SEED 0x1847u
#endif
static uint64_t comom_sm(uint64_t* st) {
    uint64_t z = (*st += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static double comom_su(uint64_t* st) { return (double)(comom_sm(st) >> 11) * 0x1p-53; }
static int comom_cmp_d(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}
/* One side's values: base + spread * u, outliers at the order's places,
 * reordered (0 shuffled, 1 sorted, 2 reversed, 3 outliers first, 4 last,
 * 5 at the powers of two, 6 two alternating clusters, 7 at random rows,
 * 8 the first 7 rows, 9 rows 1 to 8: the rows about the schedule's first
 * move at 8).
 * A float side's magnitude is drawn up to maxmag, a third of the time from
 * its top decade; an integer side is built in int64 arithmetic (vi), a
 * third of the time near INT64_MAX or INT64_MIN with outliers at the other
 * end. */
static void comom_search_side(uint64_t* st, double* v, int64_t* vi, int64_t n, bool integer,
                              double maxmag, int order, const int64_t* perm) {
    int nout = 1 + (int)(comom_su(st) * 4.0);
    int64_t* rank = malloc((size_t)n * sizeof(int64_t));
    double* u = malloc((size_t)n * sizeof(double));
    for (int64_t i = 0; i < n; i++) u[i] = comom_su(st);
    if (order == 1 || order == 2) qsort(u, (size_t)n, sizeof(double), comom_cmp_d);
    for (int64_t i = 0; i < n; i++) {
        int64_t j = order == 0 ? perm[i] : order == 2 ? n - 1 - i : i;
        bool o;
        if (order == 3) o = i < nout;
        else if (order == 4) o = i >= n - nout;
        else if (order == 5) o = i > 0 && (i & (i - 1)) == 0;
        else if (order == 6) o = (i % 2) != 0;
        else if (order == 8) o = i < 7;                 /* the 7 pairs before the first move */
        else if (order == 9) o = i >= 1 && i <= 8;      /* rows 1 to 8, about the first move */
        else o = (int64_t)(comom_su(st) * (double)n) < nout;
        rank[i] = o ? -1 - j : j;
    }
    if (integer) {
        int64_t base, out;
        uint64_t spread;
        int kind = (int)(comom_sm(st) % 3);
        if (kind == 0) {          /* near INT64_MAX, outliers near INT64_MIN */
            spread = (uint64_t)1 << (comom_sm(st) % 40);
            base = INT64_MAX - (int64_t)spread;
            out = INT64_MIN + (int64_t)(comom_sm(st) % 1000);
        } else if (kind == 1) {   /* past 2^53 with a small spread */
            spread = (uint64_t)1 << (comom_sm(st) % 20);
            base = (int64_t)(comom_sm(st) >> 2) * (comom_sm(st) & 1 ? 1 : -1);
            out = base / 2;
        } else {
            spread = (uint64_t)1 << (comom_sm(st) % 50);
            base = (int64_t)(comom_sm(st) >> (2 + comom_sm(st) % 60)) * (comom_sm(st) & 1 ? 1 : -1);
            out = (int64_t)(comom_sm(st) >> 1) * (comom_sm(st) & 1 ? 1 : -1);
        }
        for (int64_t i = 0; i < n; i++) {
            int64_t r = rank[i];
            if (r < 0) { vi[i] = out; continue; }
            int64_t d = (int64_t)(u[r] * (double)spread);
            vi[i] = base >= 0 ? base - d : base + d;
        }
        for (int64_t i = 0; i < n; i++) v[i] = (double)vi[i];
    } else {
        double lg = log10(maxmag);
        double e = comom_su(st) < 0.33 ? lg - comom_su(st) : comom_su(st) * lg;
        double base = (comom_su(st) < 0.5 ? -1.0 : 1.0) * pow(10.0, e);
        if (comom_su(st) < 0.1) base = 0.0;
        double spread = fabs(base) * pow(10.0, -comom_su(st) * 15.0);
        if (spread == 0.0) spread = pow(10.0, comom_su(st) * 100.0 - 50.0);
        if (spread > 0.1 * maxmag) spread = 0.1 * maxmag;
        double outl = comom_su(st) < 0.3 ? -base : spread * pow(10.0, comom_su(st) * 6.0);
        if (comom_su(st) < 0.5) outl = -outl;
        if (fabs(base) + fabs(outl) > 0.9 * maxmag) outl = (outl < 0 ? -1.0 : 1.0) * 0.05 * maxmag;
        for (int64_t i = 0; i < n; i++) {
            int64_t r = rank[i];
            v[i] = r < 0 ? base + outl + spread * u[-1 - r] : base + spread * u[r];
        }
    }
    free(rank); free(u);
}
/* An out-of-contract float side (regime 1, tiny; 2, huge): values
 * K * 2^e with integer K < 2^53, so each is exact in the double.  Tiny:
 * 2^e from 2^-1074 to 2^-480, so the squares and products fall into the
 * subnormals or to zero, half the time from 2^-560 to 2^-440, sometimes all
 * of K small (0 to 4, a few nonzero: the review's [0 0 1] * 2^-537 and its
 * neighbours).  Huge: magnitudes from
 * 1e150 to 1e307, spreads down to 1e-15 of them, outliers kept below
 * DBL_MAX / 4. */
static void comom_outside_side(uint64_t* st, double* v, int64_t n, int regime, int order,
                               const int64_t* perm) {
    int64_t* rank = malloc((size_t)n * sizeof(int64_t));
    double* u = malloc((size_t)n * sizeof(double));
    for (int64_t i = 0; i < n; i++) u[i] = comom_su(st);
    if (order == 1 || order == 2) qsort(u, (size_t)n, sizeof(double), comom_cmp_d);
    int nout = 1 + (int)(comom_su(st) * 4.0);
    for (int64_t i = 0; i < n; i++) {
        int64_t j = order == 0 ? perm[i] : order == 2 ? n - 1 - i : i;
        bool o = order == 3 ? i < nout : order == 4 ? i >= n - nout : order == 8 ? i < 7
               : order == 9 ? (i >= 1 && i <= 8) : (int64_t)(comom_su(st) * (double)n) < nout;
        rank[i] = o ? -1 - j : j;
    }
    if (regime == 1) {
        int e = comom_su(st) < 0.5 ? -560 + (int)(comom_sm(st) % 120) : -1074 + (int)(comom_sm(st) % 595);
        bool sparse = comom_su(st) < 0.4;
        int64_t base = sparse || comom_su(st) < 0.5 ? 0 : (int64_t)(comom_sm(st) >> 34);
        int64_t spread = sparse ? 1 + (int64_t)(comom_sm(st) % 4) : (int64_t)1 << (comom_sm(st) % 31);
        int64_t out = sparse ? 0 : (int64_t)(comom_sm(st) >> (12 + comom_sm(st) % 40));
        if (comom_sm(st) & 1) base = -base;
        if (comom_sm(st) & 1) out = -out;
        for (int64_t i = 0; i < n; i++) {
            int64_t r = rank[i], k;
            if (sparse) k = r < 0 ? spread : 0;
            else k = base + (r < 0 ? out : 0) + (int64_t)(u[r < 0 ? -1 - r : r] * (double)spread);
            v[i] = ldexp((double)k, e);
        }
    } else {
        double emag = 150.0 + comom_su(st) * 157.0;
        double base = (comom_su(st) < 0.5 ? -1.0 : 1.0) * pow(10.0, emag);
        double spread = fabs(base) * pow(10.0, -comom_su(st) * 15.0);
        double outl = comom_su(st) < 0.3 ? -base : spread * pow(10.0, comom_su(st) * 6.0);
        if (comom_su(st) < 0.5) outl = -outl;
        double lim = 0x1p1022;
        if (fabs(base) + fabs(outl) + spread > lim) outl = (outl < 0 ? -1.0 : 1.0) * (lim - fabs(base) - spread);
        for (int64_t i = 0; i < n; i++) {
            int64_t r = rank[i];
            v[i] = r < 0 ? base + outl + spread * u[-1 - r] : base + spread * u[r];
        }
    }
    free(rank); free(u);
}

/* dev's pearson_corr, the raw formula of the sums of the values, for the
 * out-of-contract search: (n*sxy - sx*sy) / sqrt((n*sxx - sx^2)(n*syy - sy^2)),
 * the null where a factor is not above 0 or the answer not finite. */
typedef struct { double n, sx, sy, sxx, syy, sxy; } comom_raw_t;
static void comom_raw_build(ray_t* x, ray_t* y, const int64_t* gid, int64_t n, int64_t ng, comom_raw_t* raw) {
    memset(raw, 0, (size_t)ng * sizeof(comom_raw_t));
    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(x, i) || ray_vec_is_null(y, i)) continue;
        double a = comom_val(x, i, 0).hi, b = comom_val(y, i, 0).hi;
        comom_raw_t* r = &raw[gid[i]];
        r->n += 1; r->sx += a; r->sy += b; r->sxx += a * a; r->syy += b * b; r->sxy += a * b;
    }
}
static double comom_raw_pearson(const comom_raw_t* r) {
    if (r->n < 2) return NAN;
    double num = r->n * r->sxy - r->sx * r->sy;
    double dx = r->n * r->sxx - r->sx * r->sx, dy = r->n * r->syy - r->sy * r->sy;
    if (!(dx > 0.0) || !(dy > 0.0)) return NAN;
    double v = num / sqrt(dx * dy);
    return isfinite(v) ? v : NAN;
}

/* Out of the contract no answer is promised, but none may be a wrong
 * number where dev's is right: for each group's pearson_corr (column pc of
 * the answer), when dev's answer is right (within 1e-9 of the reference, or
 * the null where the reference has none), this one must be right or the
 * null.  st counts cells, dev right, this right, this null. */
static test_result_t comom_check_outside(ray_t* out, const char* q, bool keyed, int pc,
                                         const comom_ref_t* ref, const comom_raw_t* raw,
                                         int64_t ng, const char* tag, int64_t st[4]) {
    TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "%s %s failed: %s", tag, q, out ? ray_err_code(out) : "NULL");
    int64_t rows = out->type == RAY_TABLE ? ray_table_nrows(out) : 1;
    TEST_ASSERT_FMT(rows == ng, "%s %s: %lld groups", tag, q, (long long)rows);
    ray_t* kc = keyed ? ray_table_get_col_idx(out, 0) : NULL;
    for (int64_t r = 0; r < ng; r++) {
        int64_t g = 0;
        if (kc) g = kc->type == RAY_SYM ? ray_read_sym(ray_data(kc), r, kc->type, kc->attrs)
                                        : ((int64_t*)ray_data(kc))[r];
        if (kc && kc->type == RAY_SYM) {
            ray_t* sn = ray_sym_str(g);
            g = sn ? ray_str_ptr(sn)[0] - 'a' : -1;
        }
        TEST_ASSERT_TRUE(g >= 0 && g < ng);
        const comom_ref_t* e = &ref[g];
        double got = out->type == RAY_TABLE ? ((double*)ray_data(ray_table_get_col_idx(out, (keyed ? 1 : 0) + pc)))[r]
                                            : out->f64;
        bool none = e->n < 2 || !(e->cxx.hi > 0) || !(e->cyy.hi > 0);
        double want = none ? NAN : e->cxy.hi / (sqrt(e->cxx.hi) * sqrt(e->cyy.hi));
        double dev = comom_raw_pearson(&raw[g]);
        bool dev_right = none ? dev != dev : dev == dev && fabs(dev - want) <= 1e-9;
        bool right = none ? got != got : got == got && fabs(got - want) <= 1e-9;
        st[0]++; st[1] += dev_right; st[2] += right; st[3] += got != got;
        if (dev_right)
            TEST_ASSERT_FMT(right || got != got, "%s %s group %lld: got %.17g, dev %.17g, want %.17g",
                            tag, q, (long long)g, got, dev, want);
    }
    PASS();
}

static ray_t* comom_search_vec(const double* v, const int64_t* vi, int64_t n, int8_t t) {
    ray_t* r = ray_vec_new(t, n);
    if (!r) return NULL;
    r->len = n;
    for (int64_t i = 0; i < n; i++) {
        if (t == RAY_F64) ((double*)ray_data(r))[i] = v[i];
        else if (t == RAY_F32) ((float*)ray_data(r))[i] = (float)v[i];
        else if (t == RAY_I32) ((int32_t*)ray_data(r))[i] = (int32_t)(vi[i] % 2000000000);
        else if (t == RAY_I16) ((int16_t*)ray_data(r))[i] = (int16_t)(vi[i] % 30000);
        else if (t == RAY_U8) ((uint8_t*)ray_data(r))[i] = (uint8_t)((uint64_t)vi[i] & 255);
        else if (t == RAY_BOOL) ((uint8_t*)ray_data(r))[i] = (uint8_t)((uint64_t)vi[i] & 1);
        else ((int64_t*)ray_data(r))[i] = vi[i] == INT64_MIN ? INT64_MIN + 1 : vi[i];
    }
    return r;
}

/* outside: the regimes out of the contract (comom_outside_side), checked
 * against dev's formula by comom_check_outside. */
static test_result_t comom_search_run(bool outside) {
    enum { NPAIR = 13 };
    static const int8_t tx[NPAIR] = { RAY_F64, RAY_F32, RAY_I64, RAY_I32, RAY_I64, RAY_F64, RAY_I32,
                                      RAY_F32, RAY_F64, RAY_I16, RAY_BOOL, RAY_F32, RAY_U8 };
    static const int8_t ty[NPAIR] = { RAY_F64, RAY_F32, RAY_I64, RAY_I32, RAY_F64, RAY_I64, RAY_F64,
                                      RAY_I32, RAY_I16, RAY_U8, RAY_F64, RAY_F64, RAY_I64 };
    uint64_t st = COMOM_SEARCH_SEED + (outside ? 0x9e37u : 0u);
    int64_t cells = 0, ost[4] = { 0, 0, 0, 0 };
    for (int c = 0; c < COMOM_SEARCH_CASES; c++) {
        static const int64_t nout[7] = { 3, 5, 9, 17, 64, 777, 4000 };
        int64_t n = outside ? nout[c % 7]
                  : (c % 4 == 0) ? 70000 : (c % 4 == 1) ? 20000 : (c % 4 == 2) ? 4000 : 777;
        int pair = (int)(comom_sm(&st) % NPAIR);
        int regime = outside ? 1 + (c / 7) % 2 : 0;
        int order = (int)(comom_sm(&st) % 10);
        bool nulls = comom_su(&st) < 0.25;
        int64_t nhi = n / 4 + 1;
        int64_t* perm = malloc((size_t)n * sizeof(int64_t));
        double* xv = malloc((size_t)n * sizeof(double));
        double* yv = malloc((size_t)n * sizeof(double));
        int64_t* xi = malloc((size_t)n * sizeof(int64_t));
        int64_t* yi = malloc((size_t)n * sizeof(int64_t));
        int64_t* glo = malloc((size_t)n * sizeof(int64_t));
        int64_t* ghi = malloc((size_t)n * sizeof(int64_t));
        int64_t* g0 = calloc((size_t)n, sizeof(int64_t));
        int64_t nref = nhi < 3 ? 3 : nhi;   /* the 3-key groups of the shortest cases */
        comom_ref_t* ref = calloc((size_t)nref, sizeof(comom_ref_t));
        comom_raw_t* raw = calloc((size_t)nref, sizeof(comom_raw_t));
        TEST_ASSERT_TRUE(perm && xv && yv && xi && yi && glo && ghi && g0 && ref && raw);
        for (int64_t i = 0; i < n; i++) perm[i] = i;
        for (int64_t i = n - 1; i > 0; i--) {
            int64_t j = (int64_t)(comom_sm(&st) % (uint64_t)(i + 1)), t = perm[i];
            perm[i] = perm[j]; perm[j] = t;
        }
        bool ix = tx[pair] != RAY_F64 && tx[pair] != RAY_F32, iy = ty[pair] != RAY_F64 && ty[pair] != RAY_F32;
        comom_search_side(&st, xv, xi, n, ix, tx[pair] == RAY_F32 ? 1e37 : 1e149, order, perm);
        comom_search_side(&st, yv, yi, n, iy, ty[pair] == RAY_F32 ? 1e37 : 1e149, order, perm);
        /* out of the contract, a float side is there seven times in ten,
         * beside an in-contract side the rest */
        if (regime && tx[pair] == RAY_F64 && comom_su(&st) < 0.7) comom_outside_side(&st, xv, n, regime, order, perm);
        if (regime && ty[pair] == RAY_F64 && comom_su(&st) < 0.7)
            comom_outside_side(&st, yv, n, regime, (int)(comom_sm(&st) % 10), perm);
        for (int64_t i = 0; i < n; i++) {
            glo[i] = i % 3;
            ghi[i] = (int64_t)(comom_sm(&st) % (uint64_t)nhi);
        }
        for (int64_t g = 0; g < nhi; g++) ghi[g] = g;   /* every high-cardinality key appears */
        ray_t* x = comom_search_vec(xv, xi, n, tx[pair]);
        ray_t* y = comom_search_vec(yv, yi, n, ty[pair]);
        ray_t* klo = ray_vec_new(RAY_I64, n);
        ray_t* khi = ray_vec_new(RAY_I64, n);
        TEST_ASSERT_TRUE(x && y && klo && khi);
        klo->len = khi->len = n;
        memcpy(ray_data(klo), glo, (size_t)n * sizeof(int64_t));
        memcpy(ray_data(khi), ghi, (size_t)n * sizeof(int64_t));
        /* U8 and BOOL hold no null */
        bool nx = tx[pair] != RAY_U8 && tx[pair] != RAY_BOOL, ny = ty[pair] != RAY_U8 && ty[pair] != RAY_BOOL;
        if (nulls && (nx || ny))
            for (int64_t i = 1; i < n; i += 7 + (int64_t)(comom_sm(&st) % 9)) {
                bool sx = comom_sm(&st) & 1;
                ray_vec_set_null((sx && nx) || !ny ? x : y, i, true);
            }
        int ex = comom_exp(x, n), ey = comom_exp(y, n);
        ray_t* t = ray_table_new(4);
        t = ray_table_add_col(t, ray_sym_intern("klo", 3), klo);
        t = ray_table_add_col(t, ray_sym_intern("khi", 3), khi);
        t = ray_table_add_col(t, ray_sym_intern("x", 1), x);
        t = ray_table_add_col(t, ray_sym_intern("y", 1), y);
        ray_env_set(ray_sym_intern("comr", 4), t);
        ray_release(t); ray_release(klo); ray_release(khi);
        ray_t* su = ray_eval_str("(do (set comrs (table [sk x y] (list (.attr.set 'grouped (at ['a 'b 'c] (at comr 'klo))) "
                                 "(at comr 'x) (at comr 'y)))) 0)");
        TEST_ASSERT_FMT(su && !RAY_IS_ERR(su), "search case %d setup", c);
        ray_release(su);
        char tag[128];
        snprintf(tag, sizeof tag, "search seed %#x case %d (pair %d order %d nulls %d n %lld regime %d):",
                 (unsigned)COMOM_SEARCH_SEED, c, pair, order, nulls, (long long)n, regime);
        for (int workers = 1; workers <= 4; workers += 3) {
            ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(workers), RAY_OK);
            for (int kf = 0; kf < 3; kf++) {
                int64_t ng = kf == 0 ? 1 : kf == 1 ? 3 : nhi;
                comom_ref_build(x, y, kf == 0 ? g0 : kf == 1 ? glo : ghi, n, ng, ex, ey, ref);
                if (outside) comom_raw_build(x, y, kf == 0 ? g0 : kf == 1 ? glo : ghi, n, ng, raw);
                for (int where = 0; where < 2; where++)
                    for (int route = 0; route <= 2; route++) {
                        char q[256];
                        snprintf(q, sizeof q, "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) from:comr%s%s})",
                                 kf == 0 ? "" : kf == 1 ? " by:klo" : " by:khi",
                                 where ? " where:(>= klo 0)" : "");
                        ray_group_test_route(route);
                        ray_t* out = ray_eval_str(q);
                        ray_group_test_route(0);
                        test_result_t tr = outside ? comom_check_outside(out, q, kf > 0, 2, ref, raw, ng, tag, ost)
                                                   : comom_check(out, q, kf > 0, ref, ng, ex, ey, tag, false, "csp");
                        ray_release(out);
                        if (tr.status != TEST_PASS) return tr;
                        cells += 3 * ng;
                    }
                if (kf == 0) {
                    ray_t* out = ray_eval_str("(cov (at comr 'x) (at comr 'y))");
                    TEST_ASSERT_FMT(out && !RAY_IS_ERR(out), "%s direct cov failed", tag);
                    if (!outside) {
                        test_result_t tc = comom_check(out, "direct cov", false, ref, 1, ex, ey, tag, false, "c");
                        if (tc.status != TEST_PASS) { ray_release(out); return tc; }
                    }
                    ray_release(out);
                    test_result_t tr;
                    out = ray_eval_str("(pearson_corr (at comr 'x) (at comr 'y))");
                    tr = outside ? comom_check_outside(out, "direct pearson_corr", false, 0, ref, raw, 1, tag, ost)
                                 : comom_check(out, "direct pearson_corr", false, ref, 1, ex, ey, tag, false, "p");
                    ray_release(out);
                    if (tr.status != TEST_PASS) return tr;
                    cells += 2;
                }
                if (kf == 1) {
                    const char* q = "(select {c:(cov x y) s:(scov x y) p:(pearson_corr x y) from:comrs by:sk where:(in sk ['a 'b 'c])})";
                    ray_t* out = ray_eval_str(q);
                    test_result_t tr = outside ? comom_check_outside(out, q, true, 2, ref, raw, 3, tag, ost)
                                               : comom_check(out, q, true, ref, 3, ex, ey, tag, false, "csp");
                    ray_release(out);
                    if (tr.status != TEST_PASS) return tr;
                    cells += 9;
                }
            }
        }
        ray_release(x); ray_release(y);
        free(perm); free(xv); free(yv); free(xi); free(yi); free(glo); free(ghi); free(g0); free(ref); free(raw);
    }
    ray_release(ray_eval_str("(do (set comr 0) (set comrs 0) 0)"));
    if (outside)
        fprintf(stderr, "  comoment search out of the contract: seed %#x, %d cases, %lld pearson_corr cells: "
                "dev right %lld, this right %lld, this null %lld, 0 where dev is right and this wrong\n",
                (unsigned)COMOM_SEARCH_SEED, COMOM_SEARCH_CASES, (long long)ost[0], (long long)ost[1],
                (long long)ost[2], (long long)ost[3]);
    else
        fprintf(stderr, "  comoment search: seed %#x, %d cases, %lld cells, 0 failed\n",
                (unsigned)COMOM_SEARCH_SEED, COMOM_SEARCH_CASES, (long long)cells);
    PASS();
}
static test_result_t test_comoment_random_search(void) { return comom_search_run(false); }
static test_result_t test_comoment_outside_search(void) { return comom_search_run(true); }


/* A shadowed quote makes the planner use its private literal head.
 * Run just the count rewrite, once to fold and once to check stability. */
static test_result_t test_count_atom_idempotent(void) {
    ray_t* tbl = ray_eval_str("(table [v] (list [1 2]))");
    ray_t* outs = ray_eval_str("['r]");
    ray_t* expr = ray_eval_str("(quote (count (+ 3 4)))");
    TEST_ASSERT_TRUE(tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE);
    TEST_ASSERT_TRUE(outs && !RAY_IS_ERR(outs) && outs->type == RAY_SYM);
    TEST_ASSERT_TRUE(expr && !RAY_IS_ERR(expr) && expr->type == RAY_LIST);
    TEST_ASSERT_EQ_I(ray_env_push_scope(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set_local(ray_sym_intern("quote", 5), tbl), RAY_OK);

    int first = 0, second = 0;
    ray_t* folded = ray_query_test_count_atom(expr, tbl, outs, true, &first);
    TEST_ASSERT_TRUE(folded && !RAY_IS_ERR(folded) && folded != expr);
    ray_t* again = ray_query_test_count_atom(folded, tbl, outs, false, &second);
    ray_env_pop_scope();
    bool same = again == folded;
    if (again && RAY_IS_ERR(again)) ray_error_free(again);
    else if (again) ray_release(again);
    ray_release(folded);
    ray_release(expr);
    ray_release(outs);
    ray_release(tbl);
    TEST_ASSERT_EQ_I(first, 1);
    TEST_ASSERT_EQ_I(second, 0);
    TEST_ASSERT_TRUE(same);
    PASS();
}

const test_entry_t agg_contract_entries[] = {
    { "agg_contract/count_atom_idempotent", test_count_atom_idempotent, contract_setup, contract_teardown },
    { "agg_contract/card_estimate", test_card_estimate, contract_setup, contract_teardown },
    { "agg_contract/cd_route", test_cd_route, contract_setup, contract_teardown },
    { "agg_contract/cd_gate_cancel_at_dispatch", test_cd_gate_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/distinct_radix_cancel_at_dispatch", test_distinct_radix_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/cd_groups_cancel_at_dispatch", test_cd_groups_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/cd_groups_row_gather_cancel_at_dispatch", test_cd_groups_row_gather_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/cd_route_key_proj", test_cd_route_key_proj, contract_setup, contract_teardown },
    { "agg_contract/cd_first_n_take", test_cd_first_n_take, contract_setup, contract_teardown },
    { "agg_contract/cd_first_n_cancel_at_dispatch", test_cd_first_n_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/topn_ties_exact", test_topn_ties_exact, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_rounds", test_cd_bounded_rounds, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_edges", test_cd_bounded_edges, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_floor", test_cd_bounded_floor, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_hot_partition", test_cd_bounded_hot_partition, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_select", test_cd_bounded_select, contract_setup, contract_teardown },
    { "agg_contract/cd_bounded_filtered", test_cd_bounded_filtered, contract_setup, contract_teardown },
    { "agg_contract/cd_small_selection", test_cd_small_selection, contract_setup, contract_teardown },
    { "agg_contract/cd_group_map_routes", test_cd_group_map_routes, contract_setup, contract_teardown },
    { "agg_contract/cd_group_map_lone_chunks", test_cd_group_map_lone_chunks, contract_setup, contract_teardown },
    { "agg_contract/cd_group_map_parted_value", test_cd_group_map_parted_value, contract_setup, contract_teardown },
    { "agg_contract/cd_keyed_partitions", test_cd_keyed_partitions, contract_setup, contract_teardown },
    { "agg_contract/len_key_rowwise", test_len_key_rowwise, contract_setup, contract_teardown },
    { "agg_contract/cd_large_group_pool", test_cd_large_group_pool, contract_setup, contract_teardown },
    { "agg_contract/pool_elementwise_routes", test_pool_elementwise_routes, contract_setup, contract_teardown },
    { "agg_contract/fill_timing_routes", test_fill_timing_routes, contract_setup, contract_teardown },
    { "agg_contract/empty_inference_errors", test_empty_inference_errors, contract_setup, contract_teardown },
    { "agg_contract/empty_group_restricted_probe", test_empty_group_restricted_probe, contract_setup, contract_teardown },
    { "agg_contract/nth_bounds", test_nth_bounds, contract_setup, contract_teardown },
    { "agg_contract/native_binary_output", test_native_binary_output, contract_setup, contract_teardown },
    { "agg_contract/native_streaming_output", test_native_streaming_output, contract_setup, contract_teardown },
    { "agg_contract/unary_types_values", test_unary_contracts, contract_setup, contract_teardown },
    { "agg_contract/f32_extrema_routes", test_f32_extrema_routes, contract_setup, contract_teardown },
    { "agg_contract/dense_key_prefetch_where", test_dense_key_prefetch_where, contract_setup, contract_teardown },
    { "agg_contract/timespan_key_v2_route", test_timespan_key_v2_route, contract_setup, contract_teardown },
    { "agg_contract/f32_extrema_unflagged_nan", test_f32_extrema_unflagged_nan, contract_setup, contract_teardown },
    { "agg_contract/f32_extrema_large_routes", test_f32_extrema_large_routes, contract_setup, contract_teardown },
    { "agg_contract/pairwise_numeric", test_pairwise_numeric_contracts, contract_setup, contract_teardown },
    { "agg_contract/registry_admission", test_registry_admission_contracts, contract_setup, contract_teardown },
    { "agg_contract/routes_bool_outputs", test_group_routes_and_bool_outputs, contract_setup, contract_teardown },
    { "agg_contract/derived_key_per_symbol_route", test_derived_key_per_symbol_route, contract_setup, contract_teardown },
    { "agg_contract/text_projection_budget_routes", test_text_projection_budget_routes, contract_setup, contract_teardown },
    { "agg_contract/text_projection_typed_rowwise", test_text_projection_typed_rowwise, contract_setup, contract_teardown },
    { "agg_contract/text_projection_group_order", test_text_projection_group_order, contract_setup, contract_teardown },
    { "agg_contract/if_coded_route", test_if_coded_route, contract_setup, contract_teardown },
    { "agg_contract/if_sym_codes_route", test_if_sym_codes_route, contract_setup, contract_teardown },
    { "agg_contract/str_code_route", test_str_code_route, contract_setup, contract_teardown },
    { "agg_contract/text_projection_add_col_fails", test_text_projection_add_col_fails, contract_setup, contract_teardown },
    { "agg_contract/derived_key_per_str_value_route", test_derived_key_per_str_value_route, contract_setup, contract_teardown },
    { "agg_contract/derived_key_cancel_at_dispatch", test_derived_key_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/dense_array_lazy_merge_route", test_dense_array_lazy_merge_route, contract_setup, contract_teardown },
    { "agg_contract/sym_distinct_cancel_at_dispatch", test_sym_distinct_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/count_runs_route", test_count_runs_route, contract_setup, contract_teardown },
    { "agg_contract/count_runs_cancel_at_dispatch", test_count_runs_cancel_at_dispatch, contract_setup, contract_teardown },
    { "agg_contract/first_seen_merge_order", test_first_seen_merge_order, contract_setup, contract_teardown },
    { "agg_contract/f64_key_bits_route", test_f64_key_bits_route, contract_setup, contract_teardown },
    { "agg_contract/narrow_extrema_limits", test_narrow_extrema_limits, contract_setup, contract_teardown },
    { "agg_contract/dense_partition_order", test_dense_partition_order, contract_setup, contract_teardown },
    { "agg_contract/dense_strategies", test_dense_strategies, contract_setup, contract_teardown },
    { "agg_contract/dense_partitioned_count_only", test_dense_partitioned_count_only, contract_setup, contract_teardown },
    { "agg_contract/first_n_heavy_dense", test_first_n_heavy_dense, contract_setup, contract_teardown },
    { "agg_contract/dense_symbol_output", test_dense_symbol_output, contract_setup, contract_teardown },
    { "agg_contract/dense_task_local", test_dense_task_local, contract_setup, contract_teardown },
    { "agg_contract/dense_wide_range", test_dense_wide_range, contract_setup, contract_teardown },
    { "agg_contract/dense_wide_after_worker_budget", test_dense_wide_after_worker_budget, contract_setup, contract_teardown },
    { "agg_contract/dense_wide_after_wide_pool", test_dense_wide_after_wide_pool, contract_setup, contract_teardown },
    { "agg_contract/dense_wide_budget", test_dense_wide_budget, contract_setup, contract_teardown },
    { "agg_contract/dense_wide_budget_sel", test_dense_wide_budget_sel, contract_setup, contract_teardown },
    { "agg_contract/dense_cache_bound", test_dense_cache_bound, contract_setup, contract_teardown },
    { "agg_contract/dense_composite_compaction", test_dense_composite_compaction, contract_setup, contract_teardown },
    { "agg_contract/radix_native_topn", test_radix_native_topn, contract_setup, contract_teardown },
    { "agg_contract/tablestack_routes", test_tablestack_routes, contract_setup, contract_teardown },
    { "agg_contract/dense_native_topn", test_dense_native_topn, contract_setup, contract_teardown },
    { "agg_contract/dense_partitioned_topn", test_dense_partitioned_topn, contract_setup, contract_teardown },
    { "agg_contract/dense_unordered_take", test_dense_unordered_take, contract_setup, contract_teardown },
    { "agg_contract/first_n_take", test_first_n_take, contract_setup, contract_teardown },
    { "agg_contract/first_n_take_where", test_first_n_take_where, contract_setup, contract_teardown },
    { "agg_contract/first_n_take_key_where_parted", test_first_n_take_key_where_parted, contract_setup, contract_teardown },
    { "agg_contract/group_where_order_dependent", test_group_where_order_dependent, contract_setup, contract_teardown },
    { "agg_contract/first_n_take_running_input", test_first_n_take_running_input, contract_setup, contract_teardown },
    { "agg_contract/group_bridge_lambda_aggregate", test_group_bridge_lambda_aggregate, contract_setup, contract_teardown },
    { "agg_contract/radix_topn_waves", test_radix_topn_waves, contract_setup, contract_teardown },
    { "agg_contract/radix_topn_waves_gen2", test_radix_topn_waves_gen2, contract_setup, contract_teardown },
    { "agg_contract/timespan_rank_admission", test_timespan_rank_admission, contract_setup, contract_teardown },
    { "agg_contract/timespan_rank_slice", test_timespan_rank_slice, contract_setup, contract_teardown },
    { "agg_contract/rank_widths_nulls_slices", test_rank_widths_nulls_and_slices, contract_setup, contract_teardown },
    { "agg_contract/nullable_differential", test_nullable_differential, contract_setup, contract_teardown },
    { "agg_contract/wide_key_routes", test_wide_key_routes, contract_setup, contract_teardown },
    { "agg_contract/fused_typed_comparisons", test_fused_typed_comparisons, contract_setup, contract_teardown },
    { "agg_contract/count_distinct_typed_routes", test_count_distinct_typed_routes, contract_setup, contract_teardown },
    { "agg_contract/count_distinct_adjacent_runs", test_count_distinct_adjacent_runs, contract_setup, contract_teardown },
    { "agg_contract/cd_sample_rows_in_bounds", test_cd_sample_rows_in_bounds, contract_setup, contract_teardown },
    { "agg_contract/indexed_parallel_layout", test_indexed_parallel_layout, contract_setup, contract_teardown },
    { "agg_contract/wide_count_distinct", test_wide_count_distinct, contract_setup, contract_teardown },
    { "agg_contract/parallel_wide_consumers", test_parallel_wide_consumers, contract_setup, contract_teardown },
    { "agg_contract/parallel_rank_dominant", test_parallel_rank_dominant, contract_setup, contract_teardown },
    { "agg_contract/parallel_float_oracle", test_parallel_float_oracle, contract_setup, contract_teardown },
    { "agg_contract/parallel_selected_composite", test_parallel_selected_composite, contract_setup, contract_teardown },
    { "agg_contract/parallel_native_gather", test_parallel_native_gather, contract_setup, contract_teardown },
    { "agg_contract/parallel_dominant_consumers", test_parallel_dominant_consumers, contract_setup, contract_teardown },
    { "agg_contract/cancelled_group", test_cancelled_group, contract_setup, contract_teardown },
#if defined(__linux__)
    { "agg_contract/select_mapped_kept_counts", test_select_mapped_kept_counts, contract_setup, contract_teardown },
    { "agg_contract/select_read_ahead_mapped", test_select_read_ahead_mapped, contract_setup, contract_teardown },
    { "agg_contract/select_read_ahead_sparse_filter", test_select_read_ahead_sparse_filter, contract_setup, contract_teardown },
    { "agg_contract/agg_topk_ask_ahead", test_agg_topk_ask_ahead, contract_setup, contract_teardown },
    { "agg_contract/cd_gate_read_ahead", test_cd_gate_read_ahead, contract_setup, contract_teardown },
    { "agg_contract/cd_few_groups_kept_rows", test_cd_few_groups_kept_rows, contract_setup, contract_teardown },
#endif
    { "agg_contract/comoment_large_magnitude_a", test_comoment_large_magnitude_a, contract_setup, contract_teardown },
    { "agg_contract/comoment_large_magnitude_b", test_comoment_large_magnitude_b, contract_setup, contract_teardown },
    { "agg_contract/comoment_large_magnitude_c", test_comoment_large_magnitude_c, contract_setup, contract_teardown },
    { "agg_contract/comoment_large_magnitude_d", test_comoment_large_magnitude_d, contract_setup, contract_teardown },
    { "agg_contract/comoment_alloc_fail", test_comoment_alloc_fail, contract_setup, contract_teardown },
    { "agg_contract/comoment_random_search", test_comoment_random_search, contract_setup, contract_teardown },
    { "agg_contract/comoment_outside_search", test_comoment_outside_search, contract_setup, contract_teardown },
    { NULL, NULL, NULL, NULL },
};
