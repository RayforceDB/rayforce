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

#include "core/tz.h"
#include "mem/heap.h"
#include "ops/temporal.h"
#include "table/sym.h"
#include "core/pool.h"
#include "core/runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

static void tz_setup(void)    { ray_heap_init(); }
static void tz_teardown(void) { ray_heap_destroy(); }

/* ---- A TZif file built in memory ------------------------------------------ */

static uint8_t* put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return p + 4;
}

static uint8_t* put_header(uint8_t* p, char version, uint32_t leap, uint32_t ntime, uint32_t ntype) {
    memset(p, 0, 44);
    memcpy(p, "TZif", 4);
    p[4] = (uint8_t)version;
    put32(p + 28, leap);
    put32(p + 32, ntime);
    put32(p + 36, ntype);
    put32(p + 40, 1);   /* one abbreviation byte */
    return p + 44;
}

/* Version `version`: an empty 32-bit block, then `ntime` changes at[] (Unix
 * seconds) into the types idx[], whose offsets are utoff[], then the footer. */
static size_t tzif(uint8_t* out, char version, uint32_t leap, const int64_t* at, const uint8_t* idx,
                   uint32_t ntime, const int32_t* utoff, uint32_t ntype, const char* footer) {
    uint8_t* p = put_header(out, version, 0, 0, 1);
    memset(p, 0, 7);   /* one type, one abbreviation byte */
    p = put_header(p + 7, version, leap, ntime, ntype);
    for (uint32_t i = 0; i < ntime; i++) {
        p = put32(p, (uint32_t)((uint64_t)at[i] >> 32));
        p = put32(p, (uint32_t)(uint64_t)at[i]);
    }
    for (uint32_t i = 0; i < ntime; i++) *p++ = idx[i];
    for (uint32_t i = 0; i < ntype; i++) {
        p = put32(p, (uint32_t)utoff[i]);
        *p++ = 0;
        *p++ = 0;
    }
    *p++ = 0;
    memset(p, 0, (size_t)leap * 12);
    p += (size_t)leap * 12;
    if (footer) {
        size_t n = strlen(footer);
        *p++ = '\n';
        memcpy(p, footer, n);
        p += n;
        *p++ = '\n';
    }
    return (size_t)(p - out);
}

#define U2000 946684800LL

/* The zone's offset in seconds at `sec` seconds from 2000 plus `ns`. */
static int64_t off_at(const ray_tz_t* z, int64_t sec, int64_t ns) {
    return z->off[ray_tz_find(z, sec * 1000000000LL + ns)] / 1000000000LL;
}

/* New York: local mean time, then the two changes of 2006, then the rule. */
static ray_tz_t* new_york(void) {
    static const int64_t at[] = {1143961200, 1162101600};   /* 2006.04.02D07, 2006.10.29D06 */
    static const uint8_t idx[] = {1, 2};
    static const int32_t utoff[] = {-17762, -14400, -18000};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, at, idx, 2, utoff, 3, "EST5EDT,M3.2.0,M11.1.0");
    return ray_tz_parse(buf, n);
}

/* ---- Tests ----------------------------------------------------------------- */

static test_result_t test_tz_name(void) {
    TEST_ASSERT_TRUE(ray_tz_name_ok("UTC", 3));
    TEST_ASSERT_TRUE(ray_tz_name_ok("America/New_York", 16));
    TEST_ASSERT_TRUE(ray_tz_name_ok("America/Argentina/Buenos_Aires", 30));
    TEST_ASSERT_TRUE(ray_tz_name_ok("Etc/GMT+5", 9));
    TEST_ASSERT_TRUE(ray_tz_name_ok("Etc/GMT-14", 10));
    TEST_ASSERT_FALSE(ray_tz_name_ok("", 0));
    TEST_ASSERT_FALSE(ray_tz_name_ok("/etc/passwd", 11));
    TEST_ASSERT_FALSE(ray_tz_name_ok("../UTC", 6));
    TEST_ASSERT_FALSE(ray_tz_name_ok("America/../UTC", 14));
    TEST_ASSERT_FALSE(ray_tz_name_ok("America/", 8));
    TEST_ASSERT_FALSE(ray_tz_name_ok("America//New_York", 17));
    TEST_ASSERT_FALSE(ray_tz_name_ok("zone.tab", 8));
    TEST_ASSERT_FALSE(ray_tz_name_ok("A B", 3));
    TEST_ASSERT_FALSE(ray_tz_name_ok("A\\B", 3));
    TEST_ASSERT_FALSE(ray_tz_name_ok("UTC\0x", 5));
    char longname[80];
    memset(longname, 'a', sizeof(longname));
    TEST_ASSERT_FALSE(ray_tz_name_ok(longname, sizeof(longname)));
    PASS();
}

static test_result_t test_tz_listed_changes(void) {
    ray_tz_t* z = new_york();
    TEST_ASSERT_NOT_NULL(z);
    /* before the first change: type 0, local mean time */
    TEST_ASSERT_EQ_I(off_at(z, -3155673600LL, 0), -17762);          /* 1900.01.01 */
    TEST_ASSERT_EQ_I(off_at(z, 1143961200 - U2000, -1), -17762);
    TEST_ASSERT_EQ_I(off_at(z, 1143961200 - U2000, 0), -14400);     /* a change holds from its instant */
    TEST_ASSERT_EQ_I(off_at(z, 1162101600 - U2000, -1), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 1162101600 - U2000, 0), -18000);
    ray_tz_free(z);
    PASS();
}

static test_result_t test_tz_rule_unrolled(void) {
    ray_tz_t* z = new_york();
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, 757382400, 0), -18000);    /* 2024.01.01 */
    TEST_ASSERT_EQ_I(off_at(z, 763369200, -1), -18000);   /* 2024.03.10D07:00, second Sunday of March */
    TEST_ASSERT_EQ_I(off_at(z, 763369200, 0), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 773107200, 0), -14400);    /* 2024.07.01 */
    TEST_ASSERT_EQ_I(off_at(z, 783928800, -1), -14400);   /* 2024.11.03D06:00, first Sunday of November */
    TEST_ASSERT_EQ_I(off_at(z, 783928800, 0), -18000);
    /* 2100 is not a leap year */
    TEST_ASSERT_EQ_I(off_at(z, 3162006000LL, -1), -18000);   /* 2100.03.14D07:00 */
    TEST_ASSERT_EQ_I(off_at(z, 3162006000LL, 0), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 3182565600LL, -1), -14400);   /* 2100.11.07D06:00 */
    TEST_ASSERT_EQ_I(off_at(z, 3182565600LL, 0), -18000);
    /* the last TIMESTAMP is still inside the table */
    int64_t last = off_at(z, 9223372036LL, 0);
    TEST_ASSERT_TRUE(last == -18000 || last == -14400);
    for (int32_t i = 1; i < z->n; i++) TEST_ASSERT_TRUE(z->at[i - 1] < z->at[i]);
    ray_tz_free(z);
    PASS();
}

/* Sydney's rule and no listed change: DST runs over the new year, ends at
 * 03:00 on DST, and the offset is east of UTC. */
static test_result_t test_tz_southern_rule(void) {
    static const int32_t utoff[] = {36000};
    uint8_t buf[256];
    size_t n = tzif(buf, '3', 0, NULL, NULL, 0, utoff, 1, "AEST-10AEDT,M10.1.0,M4.1.0/3");
    ray_tz_t* z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, 757382400, 0), 39600);    /* 2024.01.01 */
    TEST_ASSERT_EQ_I(off_at(z, 765734400, -1), 39600);   /* 2024.04.06D16:00 */
    TEST_ASSERT_EQ_I(off_at(z, 765734400, 0), 36000);
    TEST_ASSERT_EQ_I(off_at(z, 773107200, 0), 36000);    /* 2024.07.01 */
    TEST_ASSERT_EQ_I(off_at(z, 781459200, -1), 36000);   /* 2024.10.05D16:00 */
    TEST_ASSERT_EQ_I(off_at(z, 781459200, 0), 39600);
    for (int32_t i = 1; i < z->n; i++) TEST_ASSERT_TRUE(z->at[i - 1] < z->at[i]);
    ray_tz_free(z);
    PASS();
}

static test_result_t test_tz_fixed_offset(void) {
    static const int32_t utoff[] = {19800};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, NULL, NULL, 0, utoff, 1, "IST-5:30");
    ray_tz_t* z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(z->n, 0);
    TEST_ASSERT_EQ_I(off_at(z, 757382400, 0), 19800);
    ray_tz_free(z);

    /* a quoted name, and no footer at all */
    n = tzif(buf, '2', 0, NULL, NULL, 0, utoff, 1, "<+0530>-5:30");
    z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    ray_tz_free(z);
    n = tzif(buf, '2', 0, NULL, NULL, 0, utoff, 1, "");
    z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, 0, 0), 19800);
    ray_tz_free(z);
    PASS();
}

/* `Jn` never counts 29 February and `n` does: in 2024 J60 is 1 March and
 * day 300 is 300 days after 1 January. */
static test_result_t test_tz_julian_rules(void) {
    static const int32_t utoff[] = {0};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, NULL, NULL, 0, utoff, 1, "XXX0YYY,J60,300/1");
    ray_tz_t* z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, 762573600, -1), 0);      /* 2024.03.01D02:00 */
    TEST_ASSERT_EQ_I(off_at(z, 762573600, 0), 3600);
    TEST_ASSERT_EQ_I(off_at(z, 783302400, -1), 3600);   /* day 300 at 01:00 on DST */
    TEST_ASSERT_EQ_I(off_at(z, 783302400, 0), 0);
    ray_tz_free(z);
    PASS();
}

/* DST all year round is written as a rule whose DST ends each year at the
 * instant the next year's starts (RFC 8536 3.3.1).  The zone is on DST at
 * every instant, the shared one included. */
static test_result_t test_tz_dst_all_year(void) {
    static const int32_t utoff[] = {-18000};
    uint8_t buf[256];
    size_t n = tzif(buf, '3', 0, NULL, NULL, 0, utoff, 1, "EST5EDT,0/0,J365/25");
    ray_tz_t* z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    for (int32_t i = 0; i <= z->n; i++) TEST_ASSERT_FMT(z->off[i] == -14400LL * 1000000000LL, "offset %d is not DST", i);
    TEST_ASSERT_EQ_I(off_at(z, 0, 0), -14400);            /* 2000.01.01 */
    TEST_ASSERT_EQ_I(off_at(z, 18000, -1), -14400);       /* 2000.01.01D05:00, where one year's DST meets the next */
    TEST_ASSERT_EQ_I(off_at(z, 18000, 0), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 773107200, 0), -14400);    /* 2024.07.01 */
    TEST_ASSERT_EQ_I(off_at(z, -3155673600LL, 0), -14400);   /* 1900.01.01 */
    for (int32_t i = 1; i < z->n; i++) TEST_ASSERT_TRUE(z->at[i - 1] < z->at[i]);
    ray_tz_free(z);

    /* a listed change at the instant a rule's change falls on keeps one entry */
    static const int64_t at[] = {1173596400};   /* 2007.03.11D07:00, the rule's own start that year */
    static const uint8_t idx[] = {1};
    static const int32_t two[] = {-18000, -14400};
    n = tzif(buf, '2', 0, at, idx, 1, two, 2, "EST5EDT,M3.2.0,M11.1.0");
    z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, 1173596400 - U2000, -1), -18000);
    TEST_ASSERT_EQ_I(off_at(z, 1173596400 - U2000, 0), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 763369200, 0), -14400);    /* 2024.03.10D07:00 */
    for (int32_t i = 1; i < z->n; i++) TEST_ASSERT_TRUE(z->at[i - 1] < z->at[i]);
    ray_tz_free(z);
    PASS();
}

/* The instant of a wall-clock time.  Around New York's two changes of 2024
 * a wall time has two candidate instants, an hour apart; anywhere else one. */
static int64_t instant(const ray_tz_t* z, int64_t wall_sec, bool later) {
    int32_t k = 0;
    int64_t out = 0;
    return ray_tz_instant(z, wall_sec * 1000000000LL, later, &k, &out) ? out / 1000000000LL : INT64_MIN;
}

static test_result_t test_tz_instant(void) {
    ray_tz_t* z = new_york();
    TEST_ASSERT_NOT_NULL(z);
    /* 2024.07.01D08:00 on the wall is 12:00 UTC, whichever is asked for */
    TEST_ASSERT_EQ_I(instant(z, 773107200 - 14400, false), 773107200);
    TEST_ASSERT_EQ_I(instant(z, 773107200 - 14400, true), 773107200);

    /* autumn: 2024.11.03D01:30 was read twice, at 05:30 and at 06:30 UTC */
    int64_t fall = 783928800;                       /* 06:00 UTC, the change */
    int64_t w = fall - 14400 - 1800;                /* 01:30 on the wall */
    TEST_ASSERT_EQ_I(instant(z, w, false), fall - 1800);
    TEST_ASSERT_EQ_I(instant(z, w, true), fall + 1800);
    /* the repeated hour is [01:00, 02:00): its ends are read once */
    TEST_ASSERT_EQ_I(instant(z, fall - 14400 - 3600 - 1, false), fall - 3600 - 1);
    TEST_ASSERT_EQ_I(instant(z, fall - 14400 - 3600 - 1, true), fall - 3600 - 1);
    TEST_ASSERT_EQ_I(instant(z, fall - 14400 - 3600, false), fall - 3600);
    TEST_ASSERT_EQ_I(instant(z, fall - 14400 - 3600, true), fall);
    TEST_ASSERT_EQ_I(instant(z, fall - 14400, false), fall + 3600);   /* 02:00, standard time only */
    TEST_ASSERT_EQ_I(instant(z, fall - 14400, true), fall + 3600);

    /* spring: 2024.03.10D02:30 was never read.  Earlier is the reading with
     * the offset after the change, 06:30 UTC; later the one before, 07:30. */
    int64_t spring = 763369200;                     /* 07:00 UTC, the change */
    w = spring - 18000 + 1800;                      /* 02:30 on the wall */
    TEST_ASSERT_EQ_I(instant(z, w, false), spring - 1800);
    TEST_ASSERT_EQ_I(instant(z, w, true), spring + 1800);
    /* the skipped hour is [02:00, 03:00) */
    TEST_ASSERT_EQ_I(instant(z, spring - 18000 - 1, false), spring - 1);
    TEST_ASSERT_EQ_I(instant(z, spring - 18000 - 1, true), spring - 1);
    TEST_ASSERT_EQ_I(instant(z, spring - 18000, false), spring - 3600);
    TEST_ASSERT_EQ_I(instant(z, spring - 18000, true), spring);
    TEST_ASSERT_EQ_I(instant(z, spring - 18000 + 3600, false), spring);   /* 03:00, daylight time */
    TEST_ASSERT_EQ_I(instant(z, spring - 18000 + 3600, true), spring);

    /* every instant comes back from its own wall clock under one choice or
     * the other, and a hint carried from row to row changes no answer */
    int32_t k = 0;
    for (int64_t t = spring - 4 * 86400; t < fall + 4 * 86400; t += 977) {
        int64_t ts = t * 1000000000LL, a = 0, b = 0;
        int64_t wall = ts + z->off[ray_tz_find(z, ts)];
        TEST_ASSERT_TRUE(ray_tz_instant(z, wall, false, &k, &a) && ray_tz_instant(z, wall, true, &k, &b));
        TEST_ASSERT_FMT(a == ts || b == ts, "instant %lld is neither reading of its wall clock", (long long)t);
        TEST_ASSERT_FMT(a <= b, "at %lld the earlier reading is the later", (long long)t);
        int32_t fresh = 0;
        int64_t c = 0;
        TEST_ASSERT_TRUE(ray_tz_instant(z, wall, false, &fresh, &c) && c == a);
    }
    /* the same within two days of the spring change, where the hint holds a
     * window with the change in it, a few seconds a step */
    k = 0;
    for (int64_t t = spring - 3 * 86400; t < spring + 3 * 86400; t += 7) {
        int64_t wall = (t - 18000) * 1000000000LL, a = 0, b = 0, c = 0, d = 0;
        int32_t fresh = 0;
        TEST_ASSERT_TRUE(ray_tz_instant(z, wall, false, &k, &a) && ray_tz_instant(z, wall, true, &k, &b));
        TEST_ASSERT_TRUE(ray_tz_instant(z, wall, false, &fresh, &c) && ray_tz_instant(z, wall, true, &fresh, &d));
        TEST_ASSERT_FMT(a == c && b == d, "a carried hint changes the answer at wall %lld", (long long)t);
    }

    /* the null is no wall clock, and a reading past the range is no instant:
     * INT64_MAX on New York's clock is hours beyond the type */
    int64_t out = 0;
    k = 0;
    TEST_ASSERT_FALSE(ray_tz_instant(z, INT64_MIN, false, &k, &out));
    TEST_ASSERT_FALSE(ray_tz_instant(z, INT64_MAX, true, &k, &out));
    TEST_ASSERT_FALSE(ray_tz_instant(z, INT64_MAX, false, &k, &out));
    /* but a wall clock near either end whose reading is a TIMESTAMP answers
     * it: New York is behind UTC, so its readings are later than its clock */
    int64_t ny_lo = INT64_MIN + 1;
    TEST_ASSERT_TRUE(ray_tz_instant(z, ny_lo, false, &k, &out));
    TEST_ASSERT_EQ_I(out, ny_lo - z->off[0]);
    ray_tz_free(z);

    /* a zone with no change has one reading everywhere */
    static const int32_t utoff[] = {19800};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, NULL, NULL, 0, utoff, 1, "IST-5:30");
    z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(instant(z, 773107200 + 19800, false), 773107200);
    TEST_ASSERT_EQ_I(instant(z, 773107200 + 19800, true), 773107200);

    /* near the ends of the range: an answer is refused only when it is not
     * a TIMESTAMP.  The reading is wall - 5:30. */
    const int64_t ist = 19800LL * 1000000000LL;
    struct { int64_t wall, want; bool ok; } edge[] = {
        { INT64_MAX,           INT64_MAX - ist,     true  },
        { INT64_MAX - 1,       INT64_MAX - 1 - ist, true  },
        { INT64_MIN + ist + 1, INT64_MIN + 1,       true  },   /* the first instant */
        { INT64_MIN + ist,     0,                   false },   /* the null */
        { INT64_MIN + 1,       0,                   false },   /* below the range */
    };
    for (size_t e = 0; e < sizeof(edge) / sizeof(edge[0]); e++) {
        for (int later = 0; later < 2; later++) {
            int32_t ek = 0;
            int64_t got = 0;
            bool ok = ray_tz_instant(z, edge[e].wall, later, &ek, &got);
            TEST_ASSERT_FMT(ok == edge[e].ok, "edge %zu: answered %d, want %d", e, ok, edge[e].ok);
            if (ok) TEST_ASSERT_EQ_I(got, edge[e].want);
        }
    }
    ray_tz_free(z);

    /* a zone at UTC answers every TIMESTAMP with itself, the ends too */
    static const int32_t utc0[] = {0};
    n = tzif(buf, '2', 0, NULL, NULL, 0, utc0, 1, "UTC0");
    z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    const int64_t ids[] = { INT64_MAX, INT64_MAX - 1, INT64_MIN + 1, INT64_MIN + 2, 0 };
    for (size_t e = 0; e < sizeof(ids) / sizeof(ids[0]); e++) {
        for (int later = 0; later < 2; later++) {
            int32_t ek = 0;
            int64_t got = 0;
            TEST_ASSERT_TRUE(ray_tz_instant(z, ids[e], later, &ek, &got));
            TEST_ASSERT_EQ_I(got, ids[e]);
        }
    }
    int32_t ek = 0;
    int64_t got = 0;
    TEST_ASSERT_FALSE(ray_tz_instant(z, INT64_MIN, false, &ek, &got));
    ray_tz_free(z);
    PASS();
}

/* A change outside the TIMESTAMP range is folded into what holds before the
 * table, or dropped past its end. */
static test_result_t test_tz_out_of_range_changes(void) {
    static const int64_t at[] = {INT64_MIN, 1143961200, INT64_MAX};
    static const uint8_t idx[] = {1, 2, 0};
    static const int32_t utoff[] = {100, 200, 300};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, at, idx, 3, utoff, 3, "");
    ray_tz_t* z = ray_tz_parse(buf, n);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(z->n, 1);
    TEST_ASSERT_EQ_I(off_at(z, 0, 0), 200);
    TEST_ASSERT_EQ_I(off_at(z, 757382400, 0), 300);
    ray_tz_free(z);
    PASS();
}

static test_result_t test_tz_malformed(void) {
    static const int64_t at[] = {1143961200, 1162101600};
    static const uint8_t idx[] = {1, 2};
    static const int32_t utoff[] = {-17762, -14400, -18000};
    uint8_t buf[256];
    size_t n = tzif(buf, '2', 0, at, idx, 2, utoff, 3, "EST5EDT,M3.2.0,M11.1.0");
    size_t footer = n - strlen("\nEST5EDT,M3.2.0,M11.1.0\n");

    /* every truncation: cut inside the blocks or inside the footer */
    for (size_t k = 0; k < n; k++) {
        ray_tz_t* z = ray_tz_parse(buf, k);
        if (k != footer) TEST_ASSERT_FMT(z == NULL, "a file cut at %zu of %zu parsed", k, n);
        ray_tz_free(z);
    }
    TEST_ASSERT_NULL(ray_tz_parse(NULL, 0));

    uint8_t bad[256];
    memcpy(bad, buf, n); bad[0] = 'X';
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* magic */
    n = tzif(bad, '1', 0, at, idx, 2, utoff, 3, "EST5EDT,M3.2.0,M11.1.0");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* no 64-bit block */
    n = tzif(bad, '\0', 0, at, idx, 2, utoff, 3, "EST5EDT,M3.2.0,M11.1.0");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));
    n = tzif(bad, '2', 1, at, idx, 2, utoff, 3, "EST5EDT,M3.2.0,M11.1.0");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* leap seconds */

    static const uint8_t idx_out[] = {1, 3};
    n = tzif(bad, '2', 0, at, idx_out, 2, utoff, 3, "");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* a type the file lacks */
    static const int64_t at_back[] = {1162101600, 1143961200};
    n = tzif(bad, '2', 0, at_back, idx, 2, utoff, 3, "");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* changes out of order */
    static const int32_t utoff_far[] = {-17762, 999999, -18000};
    n = tzif(bad, '2', 0, at, idx, 2, utoff_far, 3, "");
    TEST_ASSERT_NULL(ray_tz_parse(bad, n));                 /* an offset of eleven days */

    static const char* footers[] = {
        "EST5EDT",                   /* DST with no rule */
        "EST5EDT,M3.2.0",            /* one rule */
        "EST5EDT,M13.2.0,M11.1.0",   /* month 13 */
        "EST5EDT,M3.6.0,M11.1.0",    /* week 6 */
        "EST5EDT,M3.2.7,M11.1.0",    /* weekday 7 */
        "EST5EDT,J0,J365",           /* J counts from 1 */
        "EST5EDT,M3.2.0,M11.1.0x",   /* trailing byte */
        "ES5",                       /* a two-letter name */
        "EST",                       /* no offset */
        "EST25",                     /* 25 hours */
        "<+05",                      /* an open quote */
        "EST5EDT,M3.2.0/200,M11.1.0" /* a time past 167 hours */
    };
    for (size_t i = 0; i < sizeof(footers) / sizeof(footers[0]); i++) {
        n = tzif(bad, '2', 0, at, idx, 2, utoff, 3, footers[i]);
        TEST_ASSERT_FMT(ray_tz_parse(bad, n) == NULL, "footer \"%s\" parsed", footers[i]);
    }
    PASS();
}

/* ---- The database built in ------------------------------------------------- */

static ray_tz_t* builtin(const char* name) {
    int32_t i = ray_tzdata_index(name, strlen(name));
    return i < 0 ? NULL : ray_tz_parse(ray_tzdata_blob + ray_tzdata_zones[i].at, ray_tzdata_zones[i].len);
}

/* Every zone of the index is found by its name, parses, and the index is in
 * the order the lookup searches. */
static test_result_t test_tzdata_every_zone_parses(void) {
    TEST_ASSERT_TRUE(strlen(ray_tzdata_version) >= 5);
    TEST_ASSERT_TRUE(ray_tzdata_count > 300);
    for (int32_t i = 0; i < ray_tzdata_count; i++) {
        const char* name = ray_tzdata_zones[i].name;
        if (i) TEST_ASSERT_FMT(strcmp(ray_tzdata_zones[i - 1].name, name) < 0, "%s is out of order", name);
        TEST_ASSERT_FMT(ray_tzdata_index(name, strlen(name)) == i, "%s is not found by its name", name);
        ray_tz_t* z = ray_tz_parse(ray_tzdata_blob + ray_tzdata_zones[i].at, ray_tzdata_zones[i].len);
        TEST_ASSERT_FMT(z != NULL, "%s does not parse", name);
        for (int32_t k = 1; k < z->n; k++)
            TEST_ASSERT_FMT(z->at[k - 1] < z->at[k], "%s: changes out of order", name);
        ray_tz_free(z);
    }
    PASS();
}

static test_result_t test_tzdata_lookup(void) {
    TEST_ASSERT_TRUE(ray_tzdata_count <= RAY_TZDATA_MAX);
    TEST_ASSERT_EQ_I(ray_tzdata_index("Mars/Olympus_Mons", 17), -1);
    TEST_ASSERT_EQ_I(ray_tzdata_index("America/New_Yor", 15), -1);
    TEST_ASSERT_EQ_I(ray_tzdata_index("America/New_York1", 17), -1);
    TEST_ASSERT_EQ_I(ray_tzdata_index("../etc/passwd", 13), -1);
    TEST_ASSERT_EQ_I(ray_tzdata_index("", 0), -1);
    /* an old name is the same file as the zone it links to */
    int32_t a = ray_tzdata_index("America/New_York", 16);
    int32_t b = ray_tzdata_index("US/Eastern", 10);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0 && a != b);
    TEST_ASSERT_TRUE(ray_tzdata_zones[a].at == ray_tzdata_zones[b].at && ray_tzdata_zones[a].len == ray_tzdata_zones[b].len);
    PASS();
}

/* Offsets no release of the database has changed, read from the real zones. */
static test_result_t test_tzdata_known_offsets(void) {
    ray_tz_t* z = builtin("America/New_York");
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_EQ_I(off_at(z, -4733510400LL, 0), -17762);   /* 1850.01.01, local mean time */
    TEST_ASSERT_EQ_I(off_at(z, -3155673600LL, 0), -18000);   /* 1900.01.01, standard time since 1883 */
    TEST_ASSERT_EQ_I(off_at(z, 763369200, -1), -18000);      /* 2024.03.10D07:00 */
    TEST_ASSERT_EQ_I(off_at(z, 763369200, 0), -14400);
    TEST_ASSERT_EQ_I(off_at(z, 783928800, -1), -14400);      /* 2024.11.03D06:00 */
    TEST_ASSERT_EQ_I(off_at(z, 783928800, 0), -18000);
    ray_tz_free(z);

    static const struct { const char* name; int64_t jan, jul; } zones[] = {   /* 2024.01.01, 2024.07.01 */
        { "UTC",                 0,     0     },
        { "Etc/GMT+5",           -18000, -18000 },
        { "Asia/Kolkata",        19800, 19800 },
        { "Asia/Kathmandu",      20700, 20700 },   /* a quarter-hour zone */
        { "Europe/London",       0,     3600  },
        { "Europe/Dublin",       0,     3600  },   /* its rule has winter as the DST */
        { "Australia/Sydney",    39600, 36000 },
        { "Australia/Lord_Howe", 39600, 37800 },   /* DST of half an hour */
        { "America/Sao_Paulo",   -10800, -10800 },
    };
    for (size_t i = 0; i < sizeof(zones) / sizeof(zones[0]); i++) {
        z = builtin(zones[i].name);
        TEST_ASSERT_FMT(z != NULL, "%s is not built in", zones[i].name);
        TEST_ASSERT_FMT(off_at(z, 757382400, 0) == zones[i].jan, "%s in January: %lld", zones[i].name,
                        (long long)off_at(z, 757382400, 0));
        TEST_ASSERT_FMT(off_at(z, 773107200, 0) == zones[i].jul, "%s in July: %lld", zones[i].name,
                        (long long)off_at(z, 773107200, 0));
        ray_tz_free(z);
    }
    PASS();
}

/* The first use of a zone from several threads at once: each parses it, one
 * publishes its table by compare-and-swap, and the others free theirs and
 * take the winner's.  Every thread gets the zone; the sanitizers (make
 * tsan-test TSAN_FILTER=tz/) watch the publication itself. */
#define TZ_RACERS 4
static atomic_int g_tz_go;
static int64_t    g_tz_sym;

static void* tz_first_use(void* out) {
    while (!atomic_load(&g_tz_go)) {}
    *(int32_t*)out = ray_temporal_tz_index(g_tz_sym);
    return NULL;
}

static test_result_t test_tz_concurrent_first_use(void) {
    g_tz_sym = ray_sym_intern("America/New_York", 16);
    int32_t want = ray_tzdata_index("America/New_York", 16);
    TEST_ASSERT_TRUE(want >= 0);
    for (int round = 0; round < 50; round++) {
        pthread_t th[TZ_RACERS];
        int32_t   got[TZ_RACERS];
        ray_temporal_tz_reset();   /* so that this round's use is the first */
        atomic_store(&g_tz_go, 0);
        for (int i = 0; i < TZ_RACERS; i++)
            TEST_ASSERT_EQ_I(pthread_create(&th[i], NULL, tz_first_use, &got[i]), 0);
        atomic_store(&g_tz_go, 1);
        for (int i = 0; i < TZ_RACERS; i++) pthread_join(th[i], NULL);
        for (int i = 0; i < TZ_RACERS; i++) TEST_ASSERT_EQ_I(got[i], want);
    }
    ray_temporal_tz_reset();
    PASS();
}

/* A cancel during the conversion of a column is an error, never a vector
 * with the rows the cancel skipped: local, offset and utc share the run.
 * Two ways in: the interrupt raised before the call (a dispatch then skips
 * every task, and the serial path stops early), and a cancel the pool finds
 * at its first dispatch (ray_pool_test_cancel_at). */
static ray_runtime_t* g_tz_rt;
static void tz_rt_setup(void)    { g_tz_rt = ray_runtime_create(0, NULL); }
static void tz_rt_teardown(void) { ray_test_hooks_off(); ray_clear_interrupt(); ray_runtime_destroy(g_tz_rt); }

static ray_t* tz_conv(int which, ray_t* zone, ray_t* x) {
    if (which == 0) return ray_tz_local_fn(zone, x);
    if (which == 1) return ray_tz_offset_fn(zone, x);
    int64_t e = ray_sym_intern("earlier", 7);
    ray_t* choice = ray_sym(e);
    ray_t* args[3] = { zone, choice, x };
    ray_t* r = ray_tz_utc_fn(args, 3);
    ray_release(choice);
    return r;
}

static bool tz_is_cancel(ray_t* r) {
    bool c = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "cancel") == 0;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return c;
}

static test_result_t test_tz_cancel(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    const int64_t len = 262144;
    ray_t* x = ray_vec_new(RAY_TIMESTAMP, len);
    TEST_ASSERT_TRUE(x && !RAY_IS_ERR(x));
    x->len = len;
    int64_t* p = (int64_t*)ray_data(x);
    for (int64_t i = 0; i < len; i++) p[i] = 757382400000000000LL + i * 1000000000LL;   /* 2024 */
    ray_t* zone = ray_sym(ray_sym_intern("America/New_York", 16));

    for (int which = 0; which < 3; which++) {
        /* warm: the zone loads, and the answer is whole */
        ray_t* r = tz_conv(which, zone, x);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->len == len);
        ray_release(r);

        ray_request_interrupt();
        r = tz_conv(which, zone, x);
        ray_clear_interrupt();
        TEST_ASSERT_FMT(tz_is_cancel(r), "conversion %d under an interrupt answered no cancel", which);

        ray_pool_test_cancel_at(1, false);
        r = tz_conv(which, zone, x);
        ray_pool_test_cancel_at(0, false);
        ray_clear_interrupt();
        TEST_ASSERT_FMT(tz_is_cancel(r), "conversion %d with its dispatch cancelled answered no cancel", which);

        /* the pool's own flag alone, as ray_cancel sets it */
        ray_pool_test_cancel_at(1, true);
        r = tz_conv(which, zone, x);
        ray_pool_test_cancel_at(0, false);
        ray_clear_interrupt();
        TEST_ASSERT_FMT(tz_is_cancel(r), "conversion %d with the pool cancelled answered no cancel", which);

        /* and after the cancels, whole again */
        r = tz_conv(which, zone, x);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->len == len);
        ray_release(r);
    }
    ray_release(zone);
    ray_release(x);
    PASS();
}

static void tz_sym_setup(void)    { ray_heap_init(); (void)ray_sym_init(); }
static void tz_sym_teardown(void) { ray_sym_destroy(); ray_heap_destroy(); }

const test_entry_t tz_entries[] = {
    { "tz/name",                 test_tz_name,                 NULL,     NULL },
    { "tz/listed_changes",       test_tz_listed_changes,       tz_setup, tz_teardown },
    { "tz/rule_unrolled",        test_tz_rule_unrolled,        tz_setup, tz_teardown },
    { "tz/southern_rule",        test_tz_southern_rule,        tz_setup, tz_teardown },
    { "tz/fixed_offset",         test_tz_fixed_offset,         tz_setup, tz_teardown },
    { "tz/julian_rules",         test_tz_julian_rules,         tz_setup, tz_teardown },
    { "tz/dst_all_year",         test_tz_dst_all_year,         tz_setup, tz_teardown },
    { "tz/instant",              test_tz_instant,              tz_setup, tz_teardown },
    { "tz/out_of_range_changes", test_tz_out_of_range_changes, tz_setup, tz_teardown },
    { "tz/malformed",            test_tz_malformed,            tz_setup, tz_teardown },
    { "tz/data/every_zone_parses", test_tzdata_every_zone_parses, tz_setup, tz_teardown },
    { "tz/data/lookup",          test_tzdata_lookup,           NULL,     NULL },
    { "tz/data/known_offsets",   test_tzdata_known_offsets,    tz_setup, tz_teardown },
    { "tz/concurrent_first_use", test_tz_concurrent_first_use, tz_sym_setup, tz_sym_teardown },
    { "tz/cancel",               test_tz_cancel,               tz_rt_setup,  tz_rt_teardown },
    { NULL, NULL, NULL, NULL },
};
