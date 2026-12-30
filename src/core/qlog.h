/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   qlog — in-memory query-statistics ring.
 *
 *   Ambient, server-side per-query statistics: one summary row per completed
 *   query, held in a fixed-capacity ring and exposed as an ordinary table via
 *   `(.sys.querylog)`.  The model is a server-side query_log system table — the
 *   stats are read back with normal queries, no extra protocol — but in its
 *   simplest, durable-free form.  A later phase may flush the ring to a
 *   date-partitioned table; that is out of scope here.
 *
 *   Zero cost when disabled: the capture hook checks one relaxed flag and takes
 *   a predicted-not-taken branch.  When enabled, capture runs once per query at
 *   the single-threaded eval boundary — an O(1) struct write into the ring, no
 *   allocation, no per-row work.  The ring needs no lock because only the eval
 *   thread writes it.
 *
 *   Every row carries `seq`, its number among all rows logged since start
 *   (#1159).  The slot and the number are claimed in one step, an atomic add
 *   on `logged`, so the numbers are gap-free and strictly increasing however
 *   many writers there are; a reader asks for the rows from a number on.
 */

#ifndef RAY_QLOG_H
#define RAY_QLOG_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>

#include <rayforce.h>
#include "core/qmeasure.h"

/* Ring capacity (power of two so the write index masks cleanly) and the inline
 * caps for the two variable-length fields — both bounded so the ring is a
 * fixed static with no per-row allocation. */
#define RAY_QLOG_CAP        4096u
#define RAY_QLOG_QUERY_MAX  256u   /* source text, longer is truncated       */
#define RAY_QLOG_STATUS_MAX 8u     /* "ok", "error" or an error's code, which
                                    * is at most 7 bytes (runtime.c)        */

/* One completed query's summary.  POD, fixed size — written by value into the
 * ring, so no ownership or lifetime concerns. */
typedef struct {
    int64_t  seq;           /* 1 for the first row logged since start, +1 each */
    int64_t  time_ns;       /* wall-clock finish time (RAY_TIMESTAMP units)  */
    double   duration_ms;   /* total wall time                               */
    int64_t  result_rows;   /* rows in the result (atom => 1)                */
    double   memory_kib;    /* net system-allocation delta over the query    */
    double   parallelism;   /* qstats busy_ns / wall                         */
    /* Receive timing (#2810), written for every row so a reused slot never
     * keeps an older request's: arrived_ns is when the kernel received the
     * request's final byte (RAY_TIMESTAMP units), 0 when not known (receive
     * timing off, not a timed TCP request, no or unusable kernel stamp);
     * queued_ns is from then to the server taking the request up. */
    int64_t  arrived_ns;
    int64_t  queued_ns;
    /* `access` errors made while the request ran restricted, caught or not
     * (#1962); written for every row, 0 for none.  It takes the 8 bytes
     * `status` never used (a code is at most 7), so a row is no larger
     * than it was without it (qlog.c checks). */
    int64_t  refused;
    int32_t  workers;      /* qstats distinct workers                       */
    uint16_t query_len;
    uint8_t  status_len;
    char     query[RAY_QLOG_QUERY_MAX];
    char     status[RAY_QLOG_STATUS_MAX];
} ray_qlog_row_t;

typedef struct {
    _Atomic(uint8_t) enabled;   /* dedicated switch, default 0               */
    _Atomic(uint64_t) logged;   /* rows ever logged: the last row's seq; its
                                 * slot is (seq - 1) mod CAP                 */
    ray_qlog_row_t   slot[RAY_QLOG_CAP];
} ray_qlog_t;

/* Single global instance (defined in qlog.c). */
extern ray_qlog_t g_qlog;

static inline bool ray_qlog_enabled(void) {
    return atomic_load_explicit(&g_qlog.enabled, memory_order_relaxed) != 0;
}

static inline void ray_qlog_set_enabled(bool on) {
    atomic_store_explicit(&g_qlog.enabled, on ? 1u : 0u, memory_order_relaxed);
}

/* Logging off and no row logged, as at start (ray_runtime_destroy). */
static inline void ray_qlog_reset(void) {
    ray_qlog_set_enabled(false);
    atomic_store_explicit(&g_qlog.logged, 0, memory_order_relaxed);
}

/* Query logging wraps the same measurement scope used by `.mem.ts`.
 * arrived_ns / started_ns: the request's receive timing (#2810), 0 for
 * none; begin clears them, the IPC server sets them after begin. */
typedef struct {
    ray_query_measure_t measure;
    int64_t arrived_ns;
    int64_t started_ns;
} ray_qlog_ctx_t;

static inline void ray_qlog_begin(ray_qlog_ctx_t* c) {
    c->measure = (ray_query_measure_t){0};
    c->arrived_ns = 0;
    c->started_ns = 0;
    if (ray_qlog_enabled()) ray_query_measure_begin(&c->measure);
}

/* Close a query and append its summary row.  No-op when logging was off at
 * begin.  `src` is the query source (truncated to RAY_QLOG_QUERY_MAX); `result`
 * is the final, materialized result (an error object sets a non-ok status).
 * `dropped` is the code of an error the caller freed rather than return (an
 * `.ipc.on.async` hook's, #1962), NULL for none; it sets the status as
 * `result` would have.  The row's refusal count is read here, after the
 * check above, from the thread's VM (ray_eval_refused, #1962). */
void ray_qlog_end(ray_qlog_ctx_t* c, const char* src, size_t src_len,
                  ray_t* result, const char* dropped);

/* Materialize the ring into a fresh table (oldest row first).  Returns an
 * empty, well-formed table when the ring is empty. */
/* The kept rows with seq >= from (every kept row for from <= 1), oldest
 * first, as a table; and {next dropped capacity}. */
ray_t* ray_qlog_table(int64_t from);
/* The same kept rows with seq >= from, as {seq arrived queued-ms}: each
 * one's receive timing (#2810), null where it is not known.  A view of its
 * own, joined to the one above on seq, so that table keeps its columns. */
ray_t* ray_qlog_timing_table(int64_t from);
/* The same kept rows with seq >= from, as {seq refused}: the `access`
 * errors each request made while restricted, caught or not, 0 for none
 * (#1962).  A view of its own for the same reason as the one above. */
ray_t* ray_qlog_refusals_table(int64_t from);
/* A table of n columns named `names`, taking `cols` over whatever they are:
 * a vector, an error a failed ray_vec_new answered, or NULL.  Any but a
 * vector, a name that cannot be interned or an allocation that fails gives
 * an error, with every column released (the first column error is the one
 * answered); `what` names the view in the errors it makes. */
ray_t* ray_qlog_view(int n, ray_t** cols, const char* const* names, const char* what);
ray_t* ray_qlog_stats(void);

#endif /* RAY_QLOG_H */
