/*
 * k-shortest over one generated graph: build, save/load and queries, timed
 * apart.  See README.md.  Uses only what src/ops/ops.h declares, so the same
 * file builds against any revision that has ray_k_shortest.
 */
#define _POSIX_C_SOURCE 200809L
#include <rayforce.h>
#include "ops/ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NODES 100000
#define MAX_REPS 15

static const char* g_kind;
static long long g_edges;

/* Thread CPU time in ms: the runs are pinned to one CPU of a shared machine. */
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec * 1e-6;
}

static void report(const char* what, double ms, const char* outcome) {
    printf("%s\t%lld\t%s\t%.4f\t%s\n", g_kind, g_edges, what, ms, outcome);
    fflush(stdout);
}

static void die(const char* what) {
    fprintf(stderr, "k_shortest bench: %s failed\n", what);
    exit(1);
}

static uint64_t next_rand(uint64_t* s) {   /* xorshift64 */
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s >> 11;
}

static double query(ray_rel_t* rel, int64_t src, int64_t dst, int k, const char** outcome) {
    ray_graph_t* g = ray_graph_new(NULL);
    ray_op_t* op = ray_k_shortest(g, ray_const_i64(g, src), ray_const_i64(g, dst), rel,
                                  "weight", (uint16_t)k);
    double t = now();
    ray_t* res = ray_execute(g, op);
    t = now() - t;
    *outcome = "ok";
    if (RAY_IS_ERR(res)) { *outcome = ray_err_code(res); ray_error_free(res); }
    else ray_release(res);
    ray_graph_free(g);
    return t;
}

static int cmp_double(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}

/* The first query after the props are attached, then the median of `reps`
 * more on the same graph. */
static void queries(const char* name, ray_rel_t* rel, ray_t* props,
                    int64_t src, int64_t dst, int k, int reps) {
    char what[64];
    const char* outcome;
    double ms[MAX_REPS];
    ray_rel_set_props(rel, props);
    double first = query(rel, src, dst, k, &outcome);
    snprintf(what, sizeof what, "%s k%d first", name, k);
    report(what, first, outcome);
    for (int i = 0; i < reps; i++) ms[i] = query(rel, src, dst, k, &outcome);
    qsort(ms, (size_t)reps, sizeof *ms, cmp_double);
    snprintf(what, sizeof what, "%s k%d repeat", name, k);
    report(what, ms[reps / 2], outcome);
}

static int by_src(const void* a, const void* b) {
    const int64_t *x = a, *y = b;
    if (x[0] != y[0]) return x[0] < y[0] ? -1 : 1;
    return x[3] < y[3] ? -1 : 1;
}

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4 || atoll(argv[2]) < 10) {
        fprintf(stderr, "usage: %s hub|chain|shuffled|ordered[-dropped|-retained] EDGES [DIR]\n", argv[0]);
        return 2;
    }
    g_kind = argv[1];
    g_edges = atoll(argv[2]);
    int64_t m = g_edges, n = NODES;
    int64_t* src = malloc((size_t)(m + 1) * sizeof *src);
    int64_t* dst = malloc((size_t)(m + 1) * sizeof *dst);
    double*  wts = malloc((size_t)(m + 1) * sizeof *wts);
    if (!src || !dst || !wts) die("malloc");

    int hub = strcmp(g_kind, "hub") == 0, chain = strcmp(g_kind, "chain") == 0;
    if (hub) {            /* parallel edges 0 -> 1, then 0 -> 2 -> 3 and 1 -> 3 */
        n = 4;
        for (int64_t i = 0; i < m - 3; i++) { src[i] = 0; dst[i] = 1; wts[i] = (double)(1 + i % 7); }
        src[m - 3] = 0; dst[m - 3] = 2; wts[m - 3] = 0.5;
        src[m - 2] = 2; dst[m - 2] = 3; wts[m - 2] = 0.25;
        src[m - 1] = 1; dst[m - 1] = 3; wts[m - 1] = 1.0;
    } else if (chain) {   /* one path of every node */
        n = m + 1;
        for (int64_t i = 0; i < m; i++) { src[i] = i; dst[i] = i + 1; wts[i] = (double)(1 + i % 7); }
    } else {
        /* random endpoints, weights 1..1000; the first edge weighs 0, so a
         * search between its ends stops after one hop */
        uint64_t seed = 88172645463325252ULL;
        for (int64_t i = 0; i < m; i++) {
            src[i] = (int64_t)(next_rand(&seed) % NODES);
            dst[i] = (int64_t)(next_rand(&seed) % NODES);
            wts[i] = i == 0 ? 0.0 : (double)(1 + next_rand(&seed) % 1000);
        }
    }
    int64_t near_src = src[0], near_dst = dst[0];
    if (strncmp(g_kind, "ordered", 7) == 0) {   /* the same edges, by source */
        int64_t* e = malloc((size_t)m * 4 * sizeof *e);
        if (!e) die("malloc");
        for (int64_t i = 0; i < m; i++) {
            e[4 * i] = src[i]; e[4 * i + 1] = dst[i]; e[4 * i + 3] = i;
            memcpy(&e[4 * i + 2], &wts[i], sizeof *wts);
        }
        qsort(e, (size_t)m, 4 * sizeof *e, by_src);
        for (int64_t i = 0; i < m; i++) {
            src[i] = e[4 * i]; dst[i] = e[4 * i + 1];
            memcpy(&wts[i], &e[4 * i + 2], sizeof *wts);
        }
        free(e);
    }
    int64_t rows = m;
    if (strstr(g_kind, "-dropped")) {           /* a negative on a row the build drops */
        src[m] = -1; dst[m] = 0; wts[m] = -1.0; rows++;
    } else if (strstr(g_kind, "-retained")) {   /* one on an edge no search reaches */
        src[m] = n; dst[m] = n + 1; wts[m] = -1.0; rows++; n += 2;
    }

    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    if (!rt) die("ray_runtime_create");
    ray_t* sv = ray_vec_from_raw(RAY_I64, src, rows);
    ray_t* dv = ray_vec_from_raw(RAY_I64, dst, rows);
    ray_t* wv = ray_vec_from_raw(RAY_F64, wts, rows);
    free(src); free(dst); free(wts);
    ray_t* edges = ray_table_new(2);
    edges = ray_table_add_col(edges, ray_sym_intern("src", 3), sv); ray_release(sv);
    edges = ray_table_add_col(edges, ray_sym_intern("dst", 3), dv); ray_release(dv);
    ray_t* props = ray_table_new(1);
    props = ray_table_add_col(props, ray_sym_intern("weight", 6), wv); ray_release(wv);
    if (RAY_IS_ERR(edges) || RAY_IS_ERR(props)) die("table");

    double t = now();
    ray_rel_t* rel = ray_rel_from_edges(edges, "src", "dst", n, n, true);
    t = now() - t;
    if (!rel) die("ray_rel_from_edges");
    report("build", t, "ok");
    ray_release(edges);

    if (hub || chain) {
        queries("ends", rel, props, 0, hub ? 3 : m, 1, 7);
        queries("ends", rel, props, 0, hub ? 3 : m, 2, hub ? 7 : 3);
    } else {
        queries("adjacent", rel, props, near_src, near_dst, 1, MAX_REPS);
        queries("distant", rel, props, 0, NODES - 1, 1, 5);
        if (m <= 1000000) queries("distant", rel, props, 0, NODES - 1, 3, 3);
    }

    if (argc == 4) {
        if (ray_rel_save(rel, argv[3]) != RAY_OK) die("ray_rel_save");
        for (int map = 0; map < 2; map++) {
            ray_rel_free(rel);
            t = now();
            rel = map ? ray_rel_mmap(argv[3]) : ray_rel_load(argv[3]);
            t = now() - t;
            if (!rel) die("load");
            report(map ? "mmap" : "load", t, "ok");
            if (hub || chain)
                queries(map ? "mapped ends" : "loaded ends", rel, props, 0, hub ? 3 : m, 1, 7);
            else
                queries(map ? "mapped adjacent" : "loaded adjacent", rel, props, near_src, near_dst, 1, 7);
        }
    }
    ray_rel_free(rel);
    ray_release(props);
    ray_runtime_destroy(rt);
    return 0;
}
