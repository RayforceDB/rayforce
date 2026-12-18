/* Copyright (c) 2026 Anton Kundenko. MIT license; see LICENSE. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L  /* setenv / unsetenv */
#endif
#include "test.h"
#include "io/parquet.h"
#include "core/pool.h"
#include "mem/heap.h"
#include "store/fileio.h"
#include "store/encfmt.h"   /* ray_col_gen_of */
#include "store/enccol.h"   /* ray_enccol_chunk_pfx: SYM prefix bounds */
#include "mem/sys.h"
#include "table/sym.h"
#include "table/table.h"
#include "table/domain.h"   /* ray_sym_domain_path: a column's own symbol file */
#include "store/part.h"
#include "store/splay.h"
#include "ops/idxop.h"
#include "vec/str.h"        /* ray_str_t: the pooled-descriptor checks */
#include "core/runtime.h"   /* ray_error_msg: the skeptic probes */
#include "core/profile.h"   /* ray_profile_now_ns: pq_pool's bounded wait */
#include "core/crc32.h"     /* ray_crc32: page checksums of the made files */
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <assert.h>
#include <sys/stat.h>
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
#include <pthread.h>
#include <sys/wait.h>   /* the skeptic probes' child imports */
#endif

static void pq_setup(void) { ray_heap_init(); (void)ray_sym_init(); }
static void pq_teardown(void) { ray_sym_destroy(); ray_heap_destroy(); }
/* A pool of `cores` workers, every one of them started.  Its workers read
 * the environment as they start (ray_heap_init's getenv), and these tests
 * set and unset variables right after making a pool; ray_pool_init_total
 * waits for the workers itself, and this does not rely on it.  A worker
 * whose heap never shows (its ray_heap_init failed) fails the pool within
 * a bound instead of hanging the test. */
static ray_err_t pq_pool(int cores) {
    ray_pool_destroy();
    ray_err_t e = ray_pool_init_total((uint32_t)cores);
    ray_pool_t* p = ray_pool_get();
    int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
    for (uint32_t i = 0; e == RAY_OK && p && i < p->n_workers; i++)
        while (!atomic_load_explicit(&p->worker_heaps[i], memory_order_acquire)) {
            if (ray_profile_now_ns() > until) {
                fprintf(stderr, "  pq_pool: worker %u of %u has no heap\n", i, p->n_workers);
                return RAY_ERR_OOM;
            }
            RAY_CPU_RELAX();
        }
    return e;
}
#define FIX "test/data/parquet/"
#define DELTA_FIX "test/data/parquet/delta/"

static test_result_t test_pq_snappy(void) {
    uint8_t dst[256];
    /* Literal 'ab' followed by overlapping copies: all three copy tags. */
    const uint8_t b[] = {20,4,'a','b',1,2,14,2,0,39,2,0,0,0};
    TEST_ASSERT_TRUE(ray_parquet_snappy(b,sizeof(b),dst,20));
    for (int i = 0; i < 20; i++) TEST_ASSERT_EQ_I(dst[i],i&1 ? 'b' : 'a');
    for (size_t i = 0; i < sizeof(b); i++) TEST_ASSERT_FALSE(ray_parquet_snappy(b,i,dst,20));
    TEST_ASSERT_FALSE(ray_parquet_snappy(b,sizeof(b),dst,19));
    uint8_t invalid[] = {4,1,0};
    TEST_ASSERT_FALSE(ray_parquet_snappy(invalid,sizeof(invalid),dst,4));
    invalid[2] = 3;
    TEST_ASSERT_FALSE(ray_parquet_snappy(invalid,sizeof(invalid),dst,4));
    const uint8_t empty[] = {0};
    TEST_ASSERT_TRUE(ray_parquet_snappy(empty,1,dst,0));
    /* Exhaust every offset for a 128-byte prefix and all COPY_2 lengths.
     * Includes disjoint and overlapping copies with nonperiodic prefixes. */
    for (int off = 1; off <= 128; off++) for (int n = 1; n <= 64; n++) {
        uint8_t encoded[140], expected[192]; size_t at = 0;
        encoded[at++] = (uint8_t)((128+n)|128); encoded[at++] = 1;
        encoded[at++] = 240; encoded[at++] = 127;
        for (int i = 0; i < 128; i++) encoded[at++] = expected[i] = (uint8_t)(i*31+i/7);
        encoded[at++] = (uint8_t)(((n-1)<<2)|2); encoded[at++] = (uint8_t)off; encoded[at++] = 0;
        for (int i = 0; i < n; i++) expected[128+i] = expected[128+i-off];
        TEST_ASSERT_TRUE(ray_parquet_snappy(encoded,at,dst,128+n));
        TEST_ASSERT_TRUE(!memcmp(expected,dst,128+n));
    }
    PASS();
}
static void pqt_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static test_result_t test_pq_lz4(void) {
    uint8_t dst[512], expect[512];
    /* Literals only. */
    const uint8_t lit[] = {0x50,'h','e','l','l','o'};
    TEST_ASSERT_TRUE(ray_parquet_lz4(lit,sizeof(lit),dst,5));
    TEST_ASSERT_TRUE(!memcmp(dst,"hello",5));
    /* 'ab', then a match at offset 2 whose length continues in an extra byte
     * (4 + 15 + 21 = 40), then the last sequence's 'xyzzy'. */
    const uint8_t ext[] = {0x2F,'a','b',2,0,21, 0x50,'x','y','z','z','y'};
    for (int i = 0; i < 42; i++) expect[i] = i & 1 ? 'b' : 'a';
    memcpy(expect+42,"xyzzy",5);
    TEST_ASSERT_TRUE(ray_parquet_lz4(ext,sizeof(ext),dst,47));
    TEST_ASSERT_TRUE(!memcmp(dst,expect,47));
    uint8_t extout[47]; memcpy(extout,expect,47);
    /* Offset 1: a run of 100 copies of the one byte before it. */
    const uint8_t run[] = {0x1F,'a',1,0,81, 0x50,'1','2','3','4','5'};
    TEST_ASSERT_TRUE(ray_parquet_lz4(run,sizeof(run),dst,106));
    for (int i = 0; i < 101; i++) TEST_ASSERT_EQ_I(dst[i],'a');
    TEST_ASSERT_TRUE(!memcmp(dst+101,"12345",5));
    /* 300 literals: the count continues over 255 + 30. */
    uint8_t big[310], bigout[300];
    big[0] = 0xF0; big[1] = 0xFF; big[2] = 0x1E;
    for (int i = 0; i < 300; i++) big[3+i] = bigout[i] = (uint8_t)(i*7+3);
    TEST_ASSERT_TRUE(ray_parquet_lz4(big,303,dst,300));
    TEST_ASSERT_TRUE(!memcmp(dst,bigout,300));
    /* Every offset up to 128 against every match length 4..68: disjoint and
     * overlapping copies over a nonperiodic 128-byte prefix, with and without
     * the length's extra byte. */
    for (int off = 1; off <= 128; off++) for (int n = 4; n <= 68; n++) {
        uint8_t enc[160]; size_t at = 0;
        enc[at++] = (uint8_t)(0xF0 | (n-4 < 15 ? n-4 : 15)); enc[at++] = 128-15;
        for (int i = 0; i < 128; i++) enc[at++] = expect[i] = (uint8_t)(i*31+i/7);
        enc[at++] = (uint8_t)off; enc[at++] = 0;
        if (n-4 >= 15) enc[at++] = (uint8_t)(n-4-15);
        enc[at++] = 0x10; enc[at++] = 'Z';
        for (int i = 0; i < n; i++) expect[128+i] = expect[128+i-off];
        expect[128+n] = 'Z';
        TEST_ASSERT_TRUE(ray_parquet_lz4(enc,at,dst,(size_t)(129+n)));
        TEST_ASSERT_TRUE(!memcmp(dst,expect,(size_t)(129+n)));
    }
    /* The input and output lengths must both be exact: no proper prefix and
     * no other size decodes. */
    struct { const uint8_t* b; size_t len, size; } valid[] = {{ext,sizeof(ext),47},{run,sizeof(run),106},{big,303,300},{lit,sizeof(lit),5}};
    for (size_t k = 0; k < sizeof(valid)/sizeof(*valid); k++) {
        for (size_t i = 0; i < valid[k].len; i++) TEST_ASSERT_FALSE(ray_parquet_lz4(valid[k].b,i,dst,valid[k].size));
        TEST_ASSERT_FALSE(ray_parquet_lz4(valid[k].b,valid[k].len,dst,valid[k].size-1));
        TEST_ASSERT_FALSE(ray_parquet_lz4(valid[k].b,valid[k].len,dst,valid[k].size+1));
    }
    /* Malformed blocks. */
    const uint8_t zero_offset[] = {0x10,'a',0,0, 0x50,'1','2','3','4','5'};
    TEST_ASSERT_FALSE(ray_parquet_lz4(zero_offset,sizeof(zero_offset),dst,10));
    const uint8_t far_offset[] = {0x10,'a',2,0, 0x50,'1','2','3','4','5'};
    TEST_ASSERT_FALSE(ray_parquet_lz4(far_offset,sizeof(far_offset),dst,10));
    const uint8_t short_literals[] = {0x50,'a','b'};
    TEST_ASSERT_FALSE(ray_parquet_lz4(short_literals,sizeof(short_literals),dst,5));
    const uint8_t no_count[] = {0xF0};
    TEST_ASSERT_FALSE(ray_parquet_lz4(no_count,sizeof(no_count),dst,100));
    const uint8_t cut_count[] = {0xF0,0xFF};
    TEST_ASSERT_FALSE(ray_parquet_lz4(cut_count,sizeof(cut_count),dst,100));
    const uint8_t no_offset[] = {0x10,'a',1};
    TEST_ASSERT_FALSE(ray_parquet_lz4(no_offset,sizeof(no_offset),dst,5));
    const uint8_t ends_on_match[] = {0x10,'a',1,0};   /* no last, literals-only, sequence */
    TEST_ASSERT_FALSE(ray_parquet_lz4(ends_on_match,sizeof(ends_on_match),dst,5));
    /* A count that runs on for the whole input names more than the output holds. */
    uint8_t endless[1001]; endless[0] = 0xF0; memset(endless+1,0xFF,1000);
    TEST_ASSERT_FALSE(ray_parquet_lz4(endless,sizeof(endless),dst,10));
    /* Nothing: no bytes, or one empty sequence. */
    const uint8_t empty[] = {0};
    TEST_ASSERT_TRUE(ray_parquet_lz4(NULL,0,dst,0));
    TEST_ASSERT_TRUE(ray_parquet_lz4(empty,1,dst,0));
    TEST_ASSERT_FALSE(ray_parquet_lz4(NULL,0,dst,1));
    TEST_ASSERT_FALSE(ray_parquet_lz4(empty,1,dst,1));

    /* Hadoop framing: sizes before each block, frames repeated. */
    uint8_t framed[64];
    pqt_be32(framed,47); pqt_be32(framed+4,sizeof(ext)); memcpy(framed+8,ext,sizeof(ext));
    size_t flen = 8+sizeof(ext);
    TEST_ASSERT_TRUE(ray_parquet_lz4_hadoop(framed,flen,dst,47));
    TEST_ASSERT_TRUE(!memcmp(dst,extout,47));
    pqt_be32(framed+flen,5); pqt_be32(framed+flen+4,sizeof(lit)); memcpy(framed+flen+8,lit,sizeof(lit));
    size_t two = flen+8+sizeof(lit);
    TEST_ASSERT_TRUE(ray_parquet_lz4_hadoop(framed,two,dst,52));
    TEST_ASSERT_TRUE(!memcmp(dst+47,"hello",5));
    for (size_t i = 0; i < two; i++) if (i != flen) TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(framed,i,dst,52));
    TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(framed,two,dst,51));
    TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(framed,two,dst,53));
    pqt_be32(framed,46);                                              /* a size that is not the block's */
    TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(framed,flen,dst,46));
    pqt_be32(framed,47); pqt_be32(framed+4,(uint32_t)sizeof(ext)+1);  /* a block size past the page */
    TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(framed,flen,dst,47));
    TEST_ASSERT_FALSE(ray_parquet_lz4_hadoop(ext,sizeof(ext),dst,47)); /* a raw block is no frame */
    TEST_ASSERT_TRUE(ray_parquet_lz4_hadoop(NULL,0,dst,0));
    PASS();
}
/* UINT_64 reads as I64; a value above INT64_MAX (2**64-1, or 2**63, whose
 * pattern is the I64 null sentinel) fails the read on every decode path. */
static test_result_t test_pq_uint64(void) {
    for (int dict = 0; dict < 2; dict++) {
        char path[128]; snprintf(path,sizeof(path),FIX "uint64-%d.parquet",dict);
        for (int batch = 0; batch <= 4; batch++) {  /* 0: whole file; else partial batches */
            ray_parquet_t* r = NULL;
            ray_t* err = ray_parquet_open(path,NULL,batch ? batch*3 : 100,&r);
            TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
            int64_t total = 0;
            for (;;) {
                ray_t* t = ray_parquet_next(r);
                if (!t) break;
                TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),3);
                for (int c = 0; c < 3; c++) TEST_ASSERT_EQ_I(ray_table_get_col_idx(t,c)->type,RAY_I64);
                for (int64_t row = 0; row < ray_table_nrows(t); row++, total++) {
                    int64_t want = total < 9 ? total : INT64_MAX;
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,0)))[row],want);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,1)))[row],want);
                    ray_t* nul = ray_table_get_col_idx(t,2);
                    if (total % 3 == 0) TEST_ASSERT_TRUE(ray_vec_is_null(nul,row));
                    else TEST_ASSERT_EQ_I(((int64_t*)ray_data(nul))[row],want);
                }
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,10);
            ray_parquet_close(r);
        }
        ray_t* t = ray_parquet_read(path,NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),10); ray_release(t);
        const char* kinds[] = {"max","edge"}; const char* shapes[] = {"req","opt","nul"};
        for (int k = 0; k < 2; k++) for (int sh = 0; sh < 3; sh++) {
            snprintf(path,sizeof(path),FIX "uint64-%s-%s-%d.parquet",kinds[k],shapes[sh],dict);
            ray_t* bad = ray_parquet_read(path,NULL);
            if (!RAY_IS_ERR(bad)) fprintf(stderr,"  %s: read without an error\n",path);
            TEST_ASSERT_TRUE(RAY_IS_ERR(bad));
            TEST_ASSERT_TRUE(ray_err_code(bad) && !strcmp(ray_err_code(bad),"parquet"));
            ray_error_free(bad);
        }
    }
    /* Pages of 16384 rows with every value present take the bulk copy; the
     * projection reads the in range column alone, then the failing one. */
    const int64_t ok = ray_sym_intern("ok",2), bad = ray_sym_intern("bad",3);
    ray_t* cols = ray_vec_from_raw(RAY_SYM,&ok,1);
    ray_t* t = ray_parquet_read(FIX "uint64-bulk.parquet",cols);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),3*16384);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,0)))[3*16384-1],3*16384-1);
    ray_release(t); ray_release(cols);
    cols = ray_vec_from_raw(RAY_SYM,&bad,1);
    t = ray_parquet_read(FIX "uint64-bulk.parquet",cols);
    TEST_ASSERT_TRUE(RAY_IS_ERR(t)); ray_error_free(t); ray_release(cols);
    t = ray_parquet_read(FIX "uint64-bulk.parquet",NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(t)); ray_error_free(t);
    PASS();
}
/* DECIMAL on INT32/INT64 reads as F64, stored / 10^scale: as the converted type
 * or the logical type, required or optional, plain or dictionary encoded, at
 * any batch size. Byte-array decimals and a scale above the precision refuse. */
static test_result_t test_pq_decimal(void) {
    const int64_t px[] = {INT64_C(7189430000000),INT64_C(7182430000000),1,-5,0,123456789,INT64_C(1)<<53,-(INT64_C(1)<<53),INT64_C(99999999999999999),5};
    const int32_t qty[] = {246092,70909,0,-7,1,999999999,-999999999,3,4,5};
    for (int logical = 0; logical < 2; logical++) for (int dict = 0; dict < 2; dict++) {
        char path[128]; snprintf(path,sizeof(path),FIX "decimal-%d-%d.parquet",logical,dict);
        for (int batch = 1; batch <= 4; batch++) {
            ray_parquet_t* r = NULL;
            ray_t* err = ray_parquet_open(path,NULL,batch*3,&r);
            TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
            int64_t total = 0;
            for (;;) {
                ray_t* t = ray_parquet_next(r);
                if (!t) break;
                TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),3);
                for (int c = 0; c < 3; c++) TEST_ASSERT_EQ_I(ray_table_get_col_idx(t,c)->type,RAY_F64);
                for (int64_t row = 0; row < ray_table_nrows(t); row++, total++) {
                    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[row] == (double)px[total]/1e9);
                    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,1)))[row] == (double)qty[total]/1e3);
                    ray_t* opt = ray_table_get_col_idx(t,2);
                    if (total % 3 == 0) TEST_ASSERT_TRUE(ray_vec_is_null(opt,row));
                    else TEST_ASSERT_TRUE(((double*)ray_data(opt))[row] == (double)px[total]/1e2);
                }
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,10);
            ray_parquet_close(r);
        }
    }
    /* The price at scale 9 is the decimal itself, not a nearby double. */
    ray_t* t = ray_parquet_read(FIX "decimal-1-0.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[0] == 7189.43);
    ray_release(t);
    /* A scale above the precision refuses, naming the column. */
    ray_t* e = ray_parquet_read(FIX "decimal-bad-scale.parquet",NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e)); TEST_ASSERT_TRUE(strstr(ray_error_msg(),"column d: DECIMAL scale") != NULL);
    ray_error_free(e);
    /* A DECIMAL(10,2) on a BYTE_ARRAY holding the one-byte integers 1 and 2. */
    t = ray_parquet_read(FIX "decimal-binary.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[0] == 0.01);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[1] == 0.02);
    ray_release(t);
    PASS();
}
/* DECIMAL on FIXED_LEN_BYTE_ARRAY (16, 9 and 4 bytes, one nullable) and on a
 * BYTE_ARRAY of varying length: big-endian two's complement, plain and
 * dictionary pages, v1 and v2 pages, any batch size. */
static test_result_t test_pq_decimal_wide(void) {
    const char* wide[] = {"0","0.5","-2","123.45","-1000000000000000000","9999999999999999999","1e-19","7189.43"};
    const int64_t mid[] = {12345678,0,-1,INT64_C(1000000000000000000),0,0,-12345678,7};
    const int64_t narrow[] = {12345,-1,0,99999999,-99999999,1,100,-100};
    const char* var[] = {"0.001","-0.001","0.255","-0.256","1e17","-1e17","0","12345678901234567890.123"};
    for (int dict = 0; dict < 2; dict++) for (int v2 = 0; v2 < 2; v2++) {
        char path[128]; snprintf(path,sizeof(path),FIX "decimal-wide-%d-%d.parquet",dict,v2);
        for (int batch = 1; batch <= 3; batch++) {
            ray_parquet_t* r = NULL;
            TEST_ASSERT_NULL(ray_parquet_open(path,NULL,batch*3,&r));
            int64_t total = 0;
            for (ray_t* t; (t = ray_parquet_next(r)); ) {
                TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),5);
                for (int c = 1; c < 5; c++) TEST_ASSERT_EQ_I(ray_table_get_col_idx(t,c)->type,RAY_F64);
                for (int64_t row = 0; row < ray_table_nrows(t); row++, total++) {
                    const double* w = ray_data(ray_table_get_col_idx(t,1));
                    const double* m = ray_data(ray_table_get_col_idx(t,2));
                    const double* n = ray_data(ray_table_get_col_idx(t,3));
                    const double* x = ray_data(ray_table_get_col_idx(t,4));
                    double ew = strtod(wide[total],NULL), ex = strtod(var[total],NULL);
                    /* the unscaled integer is rounded to a double, then divided: within an ulp or two */
                    TEST_ASSERT_TRUE(fabs(w[row]-ew) <= 4e-16*fabs(ew));
                    TEST_ASSERT_TRUE(fabs(x[row]-ex) <= 4e-16*fabs(ex));
                    TEST_ASSERT_TRUE(n[row] == (double)narrow[total]/1e2);
                    if (total == 1 || total == 5) TEST_ASSERT_TRUE(ray_vec_is_null(ray_table_get_col_idx(t,2),row));
                    else TEST_ASSERT_TRUE(m[row] == (double)mid[total]/1e4);
                }
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,8);
            ray_parquet_close(r);
        }
    }
    PASS();
}
/* The unscaled integer becomes the nearest double, ties to even; the expected
 * values are computed outside Rayforce. */
static test_result_t test_pq_decimal_rounding(void) {
    const double expect[] = {0x1.0000000000000p+53,0x1.0000000000002p+53,-0x1.0000000000000p+53,
        0x1.0000000000000p+100,0x1.0000000000001p+100,-0x1.0000000000001p+100,
        0x1.2ced32a16a1b1p+126,-0x1.2ced32a16a1b1p+126};
    ray_t* t = ray_parquet_read(FIX "decimal-round.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    const double* d = ray_data(ray_table_get_col_idx(t,0));
    for (int i = 0; i < 8; i++) TEST_ASSERT_TRUE(d[i] == expect[i]);
    ray_release(t);
    PASS();
}
/* One column the reader cannot read: an INT96, a FIXED_LEN_BYTE_ARRAY with no
 * DECIMAL annotation, beside readable ones. A projection reads the others, the
 * metadata describes all of them with the reason, and asking for the column
 * itself is the error. */
static test_result_t test_pq_unsupported_columns(void) {
    const char* file = FIX "unsupported-columns.parquet";
    int64_t names[] = {ray_sym_intern("id",2),ray_sym_intern("amount",6)};
    ray_t* cols = ray_vec_from_raw(RAY_SYM,names,2);
    ray_t* t = ray_parquet_read(file,cols);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),2); TEST_ASSERT_EQ_I(ray_table_nrows(t),3);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,1)))[1] == -0.25);
    ray_release(t); ray_release(cols);
    int64_t bad[] = {ray_sym_intern("id",2),ray_sym_intern("i96",3)};
    cols = ray_vec_from_raw(RAY_SYM,bad,2);
    t = ray_parquet_read(file,cols);
    TEST_ASSERT_TRUE(RAY_IS_ERR(t)); TEST_ASSERT_TRUE(strstr(ray_error_msg(),"column i96: INT96") != NULL);
    ray_error_free(t); ray_release(cols);
    t = ray_parquet_read(file,NULL);   /* every column: the first it cannot read is named */
    TEST_ASSERT_TRUE(RAY_IS_ERR(t)); TEST_ASSERT_TRUE(strstr(ray_error_msg(),"column fixed:") != NULL);
    ray_error_free(t);
    t = ray_parquet_metadata(file);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),5);
    ray_t* reason = ray_table_get_col_idx(t,11);
    const int64_t* rs = ray_data(reason);
    for (int i = 0; i < 5; i++) {
        bool unsupported = i >= 3;
        TEST_ASSERT_TRUE(ray_vec_is_null(reason,i) == !unsupported);
        if (unsupported) TEST_ASSERT_TRUE(strlen(ray_str_ptr(ray_sym_str(rs[i]))) > 0);
    }
    TEST_ASSERT_TRUE(strstr(ray_str_ptr(ray_sym_str(rs[4])),"INT96") != NULL);
    ray_release(t);
    PASS();
}
/* Several files import into one partitioned table, in order: partitions
 * continue across the files, the files share one symbol vocabulary, and files
 * with different columns refuse (leaving the staging directory, as any failed
 * import does). */
static void pq_rm_rf(const char* path) {
    DIR* d = opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char child[1400]; snprintf(child,sizeof(child),"%s/%s",path,e->d_name);
        pq_rm_rf(child);
    }
    closedir(d); rmdir(path);
}
static test_result_t test_pq_parted_files(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    const char* two[] = {FIX "flat-1-v1.parquet",FIX "flat-1-v2.parquet"};
    char root[160], sym[200], leaf[220];
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-files-%d",(int)getpid());
    ray_t* n = ray_parquet_parted_files(two,2,root,"hits",types);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n)); TEST_ASSERT_EQ_I(n->i64,36); ray_release(n);
    ray_t* t = ray_read_parted(root,"hits");
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),36); TEST_ASSERT_EQ_I(ray_table_ncols(t),8); /* the seven columns and part */
    ray_release(t);
    /* Partitions continue across the files, and a string of the second file
     * is the symbol the first file's same string got. */
    snprintf(sym,sizeof(sym),"%s/.sym",root);
    int parts = 0; int64_t rows = 0; ray_t* firstname = NULL; ray_t* lastname = NULL;
    for (;; parts++) {
        snprintf(leaf,sizeof(leaf),"%s/%d/hits",root,parts);
        if (access(leaf,F_OK) != 0) break;
        ray_t* p = ray_read_splayed(leaf,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(p));
        rows += ray_table_nrows(p);
        ray_t* col = ray_table_get_col_idx(p,1);
        TEST_ASSERT_EQ_I(col->type,RAY_SYM);
        if (!parts) firstname = ray_sym_vec_cell(col,1);
        lastname = ray_sym_vec_cell(col,ray_table_nrows(p) > 19 ? 19 : 1);   /* row 1 of the second file */
        TEST_ASSERT_TRUE(ray_str_len(firstname) == ray_str_len(lastname));
        ray_release(p);
    }
    TEST_ASSERT_EQ_I(parts,1);   /* the small row groups of both files are packed together */
    TEST_ASSERT_EQ_I(rows,36);
    pq_rm_rf(root);
    /* Files that are not one table refuse. */
    const char* mixed[] = {FIX "flat-1-v1.parquet",FIX "uint64-0.parquet"};
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-files-mixed-%d",(int)getpid());
    n = ray_parquet_parted_files(mixed,2,root,"hits",NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"file 2 (") && strstr(ray_error_msg(),"uint64-0.parquet") &&
                     strstr(ray_error_msg(),"3 columns, the first file has 7"));
    ray_error_free(n);
    TEST_ASSERT_TRUE(access(root,F_OK) != 0);
    char partial[200]; snprintf(partial,sizeof(partial),"%s.parquet-partial",root); pq_rm_rf(partial);
    /* An error opening a later file is not prefixed twice. */
    const char* missing[] = {FIX "flat-1-v1.parquet",FIX "no-such-file.parquet"};
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-files-missing-%d",(int)getpid());
    n = ray_parquet_parted_files(missing,2,root,"hits",types);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"file 2 (") && !strstr(ray_error_msg(),"parquet: file 2") &&
                     !strstr(ray_error_msg(),"): parquet:"));
    ray_error_free(n);
    snprintf(partial,sizeof(partial),"%s.parquet-partial",root); pq_rm_rf(partial);
    /* Same column count, another column: the message names the file and the column. */
    char partial2[200];
    const char* renamed[] = {FIX "decimal-0-0.parquet",FIX "uint64-0.parquet"};
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-files-renamed-%d",(int)getpid());
    n = ray_parquet_parted_files(renamed,2,root,"hits",NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"file 2 (") && strstr(ray_error_msg(),"column 1 is req, the first file has px"));
    ray_error_free(n);
    snprintf(partial2,sizeof(partial2),"%s.parquet-partial",root); pq_rm_rf(partial2);
    /* A types vector does not hide a file with another column count. */
    int64_t three[] = {ray_sym_intern("F64",3),ray_sym_intern("F64",3),ray_sym_intern("F64",3)};
    ray_t* t3 = ray_vec_from_raw(RAY_SYM,three,3);
    const char* counts[] = {FIX "decimal-0-0.parquet",FIX "flat-1-v1.parquet"};
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-files-counts-%d",(int)getpid());
    n = ray_parquet_parted_files(counts,2,root,"hits",t3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"file 2 (") && strstr(ray_error_msg(),"7 columns, the first file has 3"));
    ray_error_free(n); ray_release(t3);
    snprintf(partial2,sizeof(partial2),"%s.parquet-partial",root); pq_rm_rf(partial2);
    /* No files is no import. */
    n = ray_parquet_parted_files(two,0,root,"hits",NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n)); ray_release(n);
    ray_release(types);
    PASS();
}
/* A Hadoop LZ4 frame of several chunks is refused naming the frame, on the
 * data-page path (PLAIN), the dictionary-page path, and the symbol import. */
static test_result_t test_pq_lz4_multichunk(void) {
    const char* files[] = {FIX "multichunk-plain.parquet",FIX "multichunk-dict.parquet"};
    for (int i = 0; i < 2; i++) {
        ray_t* t = ray_parquet_read(files[i],NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(t));
        TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"multi-chunk Hadoop frame"));
        ray_error_free(t);
    }
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    char root[128]; snprintf(root,sizeof(root),"/tmp/rayforce-pq-multichunk-%d",(int)getpid());
    ray_t* n = ray_parquet_parted_files(&files[1],1,root,"hits",types);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(),"multi-chunk Hadoop frame"));
    ray_error_free(n); ray_release(types);
    char partial[200]; snprintf(partial,sizeof(partial),"%s.parquet-partial",root); pq_rm_rf(partial); pq_rm_rf(root);
    PASS();
}
/* A staged tree is flushed with one call where the host has one (Linux syncfs on
 * a local filesystem), opened before the writes. Where it has none, or the
 * filesystem is not one syncfs is known to work on (a container's overlay, a
 * network mount), begin answers NONE and the caller syncs each file: so every
 * answer is accepted here, and each must be consistent. */
static test_result_t test_pq_sync_tree(void) {
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-sync-%d",(int)getpid());
    TEST_ASSERT_EQ_I(mkdir(dir,0755),0);
    int h = ray_file_sync_tree_begin(dir);
    TEST_ASSERT_TRUE(h >= 0 || h == RAY_SYNC_TREE_NONE || h == RAY_SYNC_TREE_SKIP);
    if (h >= 0) { TEST_ASSERT_TRUE(ray_file_sync_tree_end(h)); }
    else if (h == RAY_SYNC_TREE_SKIP) { TEST_ASSERT_TRUE(ray_file_sync_tree_end(h)); }
    else { TEST_ASSERT_FALSE(ray_file_sync_tree_end(h)); }
    /* A handle that is aborted is only closed. */
    h = ray_file_sync_tree_begin(dir);
    ray_file_sync_tree_abort(h);
    /* Nothing to open: the caller syncs each file. */
    TEST_ASSERT_EQ_I(ray_file_sync_tree_begin("/nonexistent-rayforce-dir/x"),RAY_SYNC_TREE_NONE);
    TEST_ASSERT_EQ_I(ray_file_sync_tree_begin(NULL),RAY_SYNC_TREE_NONE);
    TEST_ASSERT_FALSE(ray_file_sync_tree_end(RAY_SYNC_TREE_NONE));
    /* The knob that forces the fallback. */
    ray_file_sync_tree_force_fallback(true);
    TEST_ASSERT_EQ_I(ray_file_sync_tree_begin(dir),RAY_SYNC_TREE_NONE);
    ray_file_sync_tree_force_fallback(false);
    rmdir(dir);
    PASS();
}
/* The per-file fallback of a native import (the only path on other hosts, before
 * Linux 5.8 and on filesystems syncfs is not trusted on) still produces the table:
 * the Linux suite would otherwise only run the single flush. */
static test_result_t test_pq_sync_fallback(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    const char* two[] = {FIX "flat-1-v1.parquet",FIX "flat-1-v2.parquet"};
    char root[160];
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-fallback-%d",(int)getpid());
    ray_file_sync_tree_force_fallback(true);
    ray_t* n = ray_parquet_parted_files(two,2,root,"hits",types);
    ray_file_sync_tree_force_fallback(false);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n)); TEST_ASSERT_EQ_I(n->i64,36); ray_release(n);
    ray_t* t = ray_read_parted(root,"hits");
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),36);
    ray_release(t);
    pq_rm_rf(root);
    ray_release(types);
    PASS();
}
/* Many small files make few partitions: the row groups are packed, in file order,
 * into partitions of up to `rows`, and one table results: every row, partitions
 * in file order, one symbol vocabulary. More files than one batch are reached
 * two ways: PQ_FILE_BATCH (256) files, and PQ_BATCH_PARTS (64) partitions' worth
 * of rows, whichever comes first; packing never crosses a batch boundary, so a
 * boundary can cost one partition more than a single batch would make. */
static test_result_t test_pq_parted_many_files(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    enum { FILES = 400 };
    const char* files[FILES];
    for (int i = 0; i < FILES; i++) files[i] = FIX "flat-1-v2.parquet";
    /* Each file has two 9-row groups (800 groups). Default size: one partition per
     * batch, and the file cap makes batches of 256 and 144 files. rows 100: eleven
     * groups per partition; the file cap again (512 groups -> 47 partitions, then
     * 288 -> 27). rows 50: five groups per partition, and the row cap ends a batch
     * after 178 files (356 groups -> 72, twice, then 88 groups -> 18): 162, where one
     * batch would make 160. rows 17: no two groups fit together. */
    struct { int64_t rows; int parts; } cases[] = {{0,2},{100,74},{50,162},{17,2*FILES}};
    for (size_t k = 0; k < sizeof(cases)/sizeof(cases[0]); k++) {
        ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
        ray_t* arg = types;
        if (cases[k].rows) {
            int64_t keys[] = {ray_sym_intern("types",5),ray_sym_intern("rows",4)};
            ray_t* values = ray_list_new(2);
            ((ray_t**)ray_data(values))[0] = types;
            ((ray_t**)ray_data(values))[1] = ray_i64(cases[k].rows);
            values->len = 2;
            arg = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,2),values);
        }
        char root[160], sym[200], leaf[220];
        snprintf(root,sizeof(root),"/tmp/rayforce-pq-many-%d",(int)getpid());
        ray_t* n = ray_parquet_parted_files(files,FILES,root,"hits",arg);
        TEST_ASSERT_FALSE(RAY_IS_ERR(n)); TEST_ASSERT_EQ_I(n->i64,FILES*18); ray_release(n);
        ray_t* t = ray_read_parted(root,"hits");
        TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),FILES*18); ray_release(t);
        snprintf(sym,sizeof(sym),"%s/.sym",root);
        int parts = 0; int64_t rows = 0;
        for (;; parts++) {
            snprintf(leaf,sizeof(leaf),"%s/%d/hits",root,parts);
            if (access(leaf,F_OK) != 0) break;
            ray_t* p = ray_read_splayed(leaf,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(p));
            rows += ray_table_nrows(p);
            /* The same string in every file is one symbol: its length is the same wherever it landed. */
            for (int64_t i = 1; i < ray_table_nrows(p); i += 18)
                TEST_ASSERT_EQ_I(ray_str_len(ray_sym_vec_cell(ray_table_get_col_idx(p,1),i)),31);
            ray_release(p);
        }
        TEST_ASSERT_EQ_I(parts,cases[k].parts);
        TEST_ASSERT_EQ_I(rows,FILES*18);
        pq_rm_rf(root);
        ray_release(arg);
    }
    PASS();
}
/* A corrupt file in the middle of a pack is named: four small files land in one
 * partition, the third is damaged, and the error says file 3 whatever file the
 * pack began with. Nothing is left behind, as for any failed import (#1298):
 * the staging directory goes, and the good files import after it. */
static test_result_t test_pq_parted_pack_error(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    char dir[160], root[200], partial[240]; static char names[4][220]; const char* files[4];
    snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-packerr-%d",(int)getpid());
    pq_rm_rf(dir); TEST_ASSERT_EQ_I(mkdir(dir,0700),0);
    FILE* in = fopen(FIX "flat-1-v2.parquet","rb"); TEST_ASSERT_NOT_NULL(in);
    static uint8_t buf[1<<16]; size_t len = fread(buf,1,sizeof buf,in); fclose(in);
    TEST_ASSERT_TRUE(len > 100 && len < sizeof buf);
    for (int i = 0; i < 4; i++) {
        snprintf(names[i],sizeof(names[i]),"%s/f%d.parquet",dir,i); files[i] = names[i];
        if (i == 2) buf[60] ^= 0xff;                 /* inside the first column's page */
        FILE* out = fopen(names[i],"wb"); TEST_ASSERT_NOT_NULL(out);
        TEST_ASSERT_EQ_I(fwrite(buf,1,len,out),len); fclose(out);
        if (i == 2) buf[60] ^= 0xff;
    }
    snprintf(root,sizeof(root),"%s/out",dir); snprintf(partial,sizeof(partial),"%s.parquet-partial",root);
    ray_t* n = ray_parquet_parted_files(files,4,root,"hits",types);
    TEST_ASSERT_TRUE(RAY_IS_ERR(n));
    const char* msg = ray_error_msg();
    TEST_ASSERT_TRUE(msg && strstr(msg,"file 3 (") && strstr(msg,"f2.parquet") && !strstr(msg,"file 1 ("));
    ray_error_free(n);
    TEST_ASSERT_TRUE(access(partial,F_OK) != 0);     /* nothing left (#1298) */
    TEST_ASSERT_TRUE(access(root,F_OK) != 0);        /* nothing published */
    /* ...so the same import of the good files can be retried */
    const char* good[] = {files[0],files[1],files[3]};
    n = ray_parquet_parted_files(good,3,root,"hits",types);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n)); TEST_ASSERT_EQ_I(n->i64,54); ray_release(n);
    pq_rm_rf(dir); ray_release(types);
    PASS();
}
static test_result_t test_pq_matrix(void) {
    const char* names[] = {FIX "flat-0-v1.parquet",FIX "flat-0-v2.parquet",FIX "flat-1-v1.parquet",FIX "flat-1-v2.parquet",FIX "legacy.parquet",FIX "v2-uncompressed.parquet",FIX "no-statistics.parquet",
                           FIX "flat-5-v1.parquet",FIX "flat-5-v2.parquet",FIX "flat-7-v1.parquet",FIX "flat-7-v2.parquet",FIX "flat-5raw-v1.parquet",FIX "flat-5raw-v2.parquet"};
    int64_t expect[] = {1,NULL_I32,3,4,5,NULL_I32,7,8,9};
    const char* strings[] = {"alpha","a long string over twelve bytes","","","alpha","beta","gamma","delta","z"};
    for (int file = 0; file < 13; file++) for (int batch = 1; batch <= 11; batch++) {
        ray_parquet_t* r = NULL;
        ray_t* err = ray_parquet_open(names[file],NULL,batch,&r);
        TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
        int64_t total = 0; ray_t* kept = NULL;
        for (;;) {
            ray_t* t = ray_parquet_next(r);
            if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),7);
            int64_t nr = ray_table_nrows(t);
            TEST_ASSERT_TRUE(nr <= batch);
            for (int64_t row = 0; row < nr; row++) {
                int j = (int)((total+row)%9);
                ray_t* x = ray_table_get_col_idx(t,0);
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(x))[row],expect[j]);
                size_t len; const char* str = ray_str_vec_get(ray_table_get_col_idx(t,1),row,&len);
                TEST_ASSERT_EQ_I(len,strlen(strings[j]));
                TEST_ASSERT_TRUE(memcmp(str,strings[j],len) == 0);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,3)))[row],100+j);
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(t,4)))[row],j);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,5)))[row],j*1000);
            }
            total += nr;
            if (!kept) kept = t; else ray_release(t);
        }
        TEST_ASSERT_EQ_I(total,18);
        ray_parquet_close(r);
        /* Results retain no pointers into the reader's mapping or scratch. */
        size_t len; const char* str = ray_str_vec_get(ray_table_get_col_idx(kept,1),0,&len);
        TEST_ASSERT_EQ_I(len,5); TEST_ASSERT_TRUE(memcmp(str,"alpha",5) == 0);
        ray_release(kept);
    }
    PASS();
}
static test_result_t test_pq_read_meta(void) {
    ray_t* m = ray_parquet_metadata(FIX "flat-1-v1.parquet");
    TEST_ASSERT_FALSE(RAY_IS_ERR(m)); TEST_ASSERT_EQ_I(ray_table_nrows(m),14);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(m,4)))[0],1);
    ray_release(m);
    int64_t names[] = {ray_sym_intern("name",4),ray_sym_intern("x",1)};
    ray_t* cols = ray_vec_from_raw(RAY_SYM,names,2);
    ray_t* t = ray_parquet_read(FIX "flat-1-v2.parquet",cols);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_ncols(t),2); TEST_ASSERT_EQ_I(ray_table_nrows(t),18);
    TEST_ASSERT_EQ_I(ray_table_col_name(t,0),names[0]);
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(t,1)))[17],9);
    ray_release(t); ray_release(cols);
    t = ray_parquet_read(FIX "empty.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),0); TEST_ASSERT_EQ_I(ray_table_ncols(t),7); ray_release(t);
    t = ray_parquet_read(FIX "all-null.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),9);
    for (int c = 0; c < 2; c++) for (int i = 0; i < 9; i++) TEST_ASSERT_TRUE(ray_vec_is_null(ray_table_get_col_idx(t,c),i));
    ray_release(t);
    t = ray_parquet_read(FIX "sentinels.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    for (int c = 0; c < 4; c++) TEST_ASSERT_TRUE(ray_vec_is_null(ray_table_get_col_idx(t,c),0));
    ray_release(t);
    t = ray_parquet_read(FIX "bool.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    for (int i = 0; i < 10; i++) TEST_ASSERT_EQ_I(((uint8_t*)ray_data(ray_table_get_col_idx(t,0)))[i],!(i&1));
    ray_release(t);
    PASS();
}
static test_result_t test_pq_corrupt(void) {
    FILE* f = fopen(FIX "flat-1-v2.parquet","rb"); TEST_ASSERT_NOT_NULL(f);
    uint8_t bytes[16384]; size_t n = fread(bytes,1,sizeof(bytes),f); fclose(f);
    TEST_ASSERT_TRUE(n < sizeof(bytes));
    char path[100]; snprintf(path,sizeof(path),"/tmp/rayforce-pq-corrupt-%d.parquet",(int)getpid());
    /* Every truncation must fail without reading outside the mapped file. */
    for (size_t i = 0; i < n; i++) {
        f = fopen(path,"wb"); TEST_ASSERT_NOT_NULL(f); TEST_ASSERT_EQ_I(fwrite(bytes,1,i,f),i); fclose(f);
        ray_t* err = ray_parquet_read(path,NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(err)); ray_release(err);
    }
    /* Corrupt each byte in the first page: checksum/header failures propagate. */
    for (size_t i = 4; i < 30; i++) {
        bytes[i] ^= 0x80;
        f = fopen(path,"wb"); TEST_ASSERT_NOT_NULL(f); TEST_ASSERT_EQ_I(fwrite(bytes,1,n,f),n); fclose(f);
        ray_t* err = ray_parquet_read(path,NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(err)); ray_release(err); bytes[i] ^= 0x80;
    }
    unlink(path);
    int64_t badname = ray_sym_intern("missing",7);
    ray_t* cols = ray_vec_from_raw(RAY_SYM,&badname,1); ray_parquet_t* r = NULL;
    ray_t* err = ray_parquet_open(FIX "flat-1-v1.parquet",cols,16,&r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err)); TEST_ASSERT_NULL(r); ray_release(err); ray_release(cols);
    PASS();
}
static test_result_t test_pq_native(void) {
    char root[128]; snprintf(root,sizeof(root),"/tmp/rayforce-pq-native-%d",(int)getpid());
    ray_t* n = ray_parquet_parted(FIX "flat-1-v2.parquet",root,"hits");
    TEST_ASSERT_FALSE(RAY_IS_ERR(n)); TEST_ASSERT_EQ_I(n->i64,18); ray_release(n);
    ray_t* t = ray_read_parted(root,"hits");
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),18);
    ray_t* x = ray_table_get_col(t,ray_sym_intern("x",1));
    ray_t* seg = ((ray_t**)ray_data(x))[0];
    TEST_ASSERT_TRUE(ray_index_kind(seg) != 0);
    ray_release(t);
    /* Never overwrite an existing native destination. */
    n = ray_parquet_parted(FIX "flat-1-v2.parquet",root,"hits");
    TEST_ASSERT_TRUE(RAY_IS_ERR(n)); ray_release(n);
    const char* names[] = {"x","name","flag","wide","day","ts","f",".d"};
    for (int p = 0; p < 2; p++) {
        char path[200];
        for (int c = 0; c < 8; c++) { snprintf(path,sizeof(path),"%s/%d/hits/%s",root,p,names[c]); unlink(path); }
        snprintf(path,sizeof(path),"%s/%d/hits",root,p); rmdir(path);
        snprintf(path,sizeof(path),"%s/%d",root,p); rmdir(path);
    }
    rmdir(root);
    PASS();
}
static test_result_t test_pq_range(void) {
    int64_t name = ray_sym_intern("name",4), x = ray_sym_intern("x",1);
    ray_t* cols = ray_vec_from_raw(RAY_SYM,&name,1);
    for (int pass = 0; pass < 3; pass++) {
        ray_parquet_t* r = NULL;
        ray_t* err = ray_parquet_open(pass == 2 ? FIX "no-statistics.parquet" : FIX "flat-1-v2.parquet",cols,2,&r);
        TEST_ASSERT_NULL(err);
        err = ray_parquet_range(r,x,pass ? 40 : 4,pass ? 70 : 7);
        TEST_ASSERT_NULL(err);
        int64_t count = 0;
        for (;;) {
            ray_t* t = ray_parquet_next(r);
            if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t));
            TEST_ASSERT_EQ_I(ray_table_ncols(t),1);
            count += ray_table_nrows(t); ray_release(t);
        }
        TEST_ASSERT_EQ_I(count,pass ? 0 : 6);
        TEST_ASSERT_EQ_I(ray_parquet_groups_skipped(r),pass == 1 ? 2 : 0);
        ray_parquet_close(r);
    }
    ray_release(cols);
    PASS();
}
static test_result_t test_pq_indexes(void) {
    int64_t names[] = {ray_sym_intern("name",4),ray_sym_intern("wide",4)};
    int64_t x = ray_sym_intern("x",1);
    ray_t* cols = ray_vec_from_raw(RAY_SYM,names,2);
    const char* files[] = {"indexed-v1.parquet","indexed-v2.parquet","indexed-v1-bad.parquet","indexed-v2-bad.parquet"};
    for (int file = 0; file < 4; file++) for (int batch = 1; batch <= 11; batch++) {
        char path[128]; snprintf(path,sizeof(path),FIX "%s",files[file]);
        ray_parquet_t* r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(path,cols,batch,&r));
        TEST_ASSERT_NULL(ray_parquet_range(r,x,4,5));
        int64_t count = 0;
        for (;;) {
            ray_t* t = ray_parquet_next(r); if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t));
            ray_t* wide = ray_table_get_col_idx(t,1);
            for (int64_t row = 0; row < wide->len; row++,count++) {
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(wide))[row],103+count%2);
                size_t n; const char* p = ray_str_vec_get(ray_table_get_col_idx(t,0),row,&n);
                TEST_ASSERT_EQ_I(n,count%2 ? 5 : 0);
                if (n) TEST_ASSERT_TRUE(!memcmp(p,"alpha",5));
            }
            ray_release(t);
        }
        TEST_ASSERT_EQ_I(count,4);
        TEST_ASSERT_EQ_I(ray_parquet_groups_skipped(r),0);
        if (file < 2) TEST_ASSERT_TRUE(ray_parquet_pages_skipped(r) > 0);
        else TEST_ASSERT_EQ_I(ray_parquet_pages_skipped(r),0);
        ray_parquet_close(r);
    }
    ray_release(cols);
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(FIX "indexed-null.parquet",NULL,2,&r));
    TEST_ASSERT_NULL(ray_parquet_range(r,x,0,10));
    int64_t count = 0;
    for (;;) {
        ray_t* t = ray_parquet_next(r); if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        ray_t* v = ray_table_get_col_idx(t,1);
        for (int64_t i = 0; i < v->len; i++,count++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(v))[i],3+count);
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(count,3); TEST_ASSERT_TRUE(ray_parquet_pages_skipped(r) >= 2);
    ray_parquet_close(r);
    PASS();
}
static test_result_t test_pq_bloom(void) {
    int64_t x = ray_sym_intern("x",1), wide = ray_sym_intern("wide",4);
    for (int bad = 0; bad < 2; bad++) for (int col = 0; col < 2; col++) for (int val = 1; val <= 9; val++) {
        ray_parquet_t* r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(bad ? FIX "bloom-bad.parquet" : FIX "bloom.parquet",NULL,2,&r));
        int64_t target = col ? 99+val : val;
        TEST_ASSERT_NULL(ray_parquet_range(r,col ? wide : x,target,target));
        int64_t count = 0;
        for (;;) {
            ray_t* t = ray_parquet_next(r); if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t)); count += ray_table_nrows(t); ray_release(t);
        }
        bool absent = !col && (val == 2 || val == 6);
        TEST_ASSERT_EQ_I(count,absent ? 0 : 2);
        TEST_ASSERT_EQ_I(ray_parquet_bloom_skipped(r),!bad && absent ? 2 : 0);
        ray_parquet_close(r);
    }
    PASS();
}
static test_result_t test_pq_parallel(void) {
    ray_t* sentinels = ray_parquet_read(FIX "simd-sentinels.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sentinels));
    for (int col = 0; col < 2; col++) {
        ray_t* v = ray_table_get_col_idx(sentinels,col);
        TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_HAS_NULLS);
        for (int i = 0; i < 39; i++) TEST_ASSERT_EQ_I(ray_vec_is_null(v,i),i%(col ? 5 : 7) == 0);
    }
    ray_release(sentinels);
    for (int workers = 1; workers <= 3; workers += 2) {
        TEST_ASSERT_EQ_I(pq_pool(workers), RAY_OK);
        ray_parquet_t* r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(FIX "parallel.parquet",NULL,8192,&r));
        int64_t count = 0; ray_t* retained = NULL;
        for (;;) {
            ray_t* t = ray_parquet_next(r); if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t));
            ray_t* x = ray_table_get_col_idx(t,0); ray_t* y = ray_table_get_col_idx(t,1);
            for (int64_t i = 0; i < x->len; i++,count++) {
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(x))[i],count);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(y))[i],count*INT64_C(10000000001));
                char expect[10]; int n = snprintf(expect,sizeof(expect),"s%lld",(long long)(count%11));
                size_t len; const char* p = ray_str_vec_get(ray_table_get_col_idx(t,2),i,&len);
                TEST_ASSERT_EQ_I(len,n); TEST_ASSERT_TRUE(!memcmp(p,expect,len));
            }
            if (!retained) retained = t; else ray_release(t);
        }
        TEST_ASSERT_EQ_I(count,70003);
        if (workers > 1) TEST_ASSERT_TRUE(ray_parquet_parallel_batches(r) > 0);
        else TEST_ASSERT_EQ_I(ray_parquet_parallel_batches(r),0);
        ray_parquet_close(r);
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(retained,0)))[100],100);
        ray_release(retained);
        ray_pool_destroy();
    }
    PASS();
}
static void pq_remove_native(const char* dir, const char** columns, int n) {
    char path[1024];
    for (int i = 0; i < n; i++) { TEST_PATHF(path, "%s/%s",dir,columns[i]); unlink(path); }
    const char* special[] = {".d",".sym",".sym.lk",".sym.ix",".sym.ixh"};
    for (int i = 0; i < 5; i++) { TEST_PATHF(path, "%s/%s",dir,special[i]); unlink(path); }
    rmdir(dir);
}
/* .parquet.splayed under the shared layout (one `.sym`), which the tests
 * here read and remove: no options, a types vector, or an options dict
 * without a symfile key are given symfile 'shared; anything else (an
 * explicit symfile, a malformed argument) goes as it is. */
static ray_t* pq_splayed(const char* src, const char* dir, ray_t* types) {
    ray_t* key = ray_sym(ray_sym_intern("symfile",7));
    ray_t* shared = ray_sym(ray_sym_intern("shared",6));
    ray_t* opts = NULL;
    if (!types || types->type == RAY_SYM) {
        int64_t keys[2] = {key->i64, ray_sym_intern("types",5)};
        int n = types ? 2 : 1;
        ray_t* values = ray_list_new(n);
        ray_retain(shared);
        ((ray_t**)ray_data(values))[0] = shared;
        if (types) { ray_retain(types); ((ray_t**)ray_data(values))[1] = types; }
        values->len = n;
        opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,n),values);
    } else if (types->type == RAY_DICT && ray_dict_keys(types)->type == RAY_SYM) {
        ray_t* had = ray_dict_get(types,key);
        if (had) ray_release(had);
        else { ray_retain(types); opts = ray_dict_upsert(types,key,shared); }
    }
    ray_release(key); ray_release(shared);
    ray_t* res = ray_parquet_splayed_typed(src,dir,opts ? opts : types);
    if (opts) ray_release(opts);
    return res;
}
/* The direct import picks its pass layout from memory; RAY_PQ_PASS_COLS
 * forces it, so a test covers both: NULL = the default (one pass on any
 * test machine), "1" = column by column. */
static void pq_set_env(const char* name, const char* v) {
#ifdef RAY_OS_WINDOWS
    _putenv_s(name, v ? v : "");
#else
    if (v) setenv(name, v, 1); else unsetenv(name);
#endif
}
static void pq_set_layout(const char* v) { pq_set_env("RAY_PQ_PASS_COLS", v); }
/* The symbol columns' import: NULL = the default (direct on any test
 * file), "grouped" = two decodes and the hash-grouped dictionary
 * (table/symgrp.h), "direct" forced. */
static void pq_set_symmode(const char* v) { pq_set_env("RAY_PQ_SYM_MODE", v); }
/* Every knob of the grouped import back to its default (a failed test can
 * leave one set). */
static void pq_sym_env_clear(void) {
    const char* knobs[] = {"RAY_PQ_SYM_MODE","RAY_PQ_SYM_ORDER","RAY_PQ_SYM_GROUPS","RAY_PQ_SYM_WINDOW",
                           "RAY_PQ_SYM_ARENA","RAY_PQ_SYM_HASH_BITS","RAY_PQ_SYM_INJECT","RAY_PQ_PASS_COLS",
                           "RAY_PQ_SYM_RAM","RAY_PQ_DIRECT_REVERSE","RAY_PQ_SYM_HASH_TOP","RAY_PQ_STAGE"};
    for (size_t i = 0; i < sizeof(knobs)/sizeof(knobs[0]); i++) pq_set_env(knobs[i], NULL);
}

/* A Parquet file for the grouped import's tests: `groups` row groups of
 * x, the row as a required INT32, and s, an optional BYTE_ARRAY (UTF8) that
 * fn gives (NULL for a null); PLAIN, uncompressed, one v1 data page per
 * chunk.  The thrift compact encoding of test/data/parquet/generate.py. */
typedef const char* (*pq_synth_fn)(int64_t row, char* buf, uint32_t* len);
typedef struct { uint8_t* p; size_t n, cap; bool bad; } pq_buf;
static void pb_bytes(pq_buf* b, const void* s, size_t n) {
    if (b->bad) return;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n) cap *= 2;
        uint8_t* p = (uint8_t*)ray_sys_realloc(b->p, cap);
        if (!p) { b->bad = true; return; }
        b->p = p; b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void pb_byte(pq_buf* b, uint8_t v) { pb_bytes(b, &v, 1); }
static void pb_var(pq_buf* b, uint64_t v) {
    while (v > 127) { pb_byte(b, (uint8_t)((v & 127) | 128)); v >>= 7; }
    pb_byte(b, (uint8_t)v);
}
static void pb_zz(pq_buf* b, int64_t v) { pb_var(b, ((uint64_t)v << 1) ^ (uint64_t)(v >> 63)); }
enum { PB_I32 = 5, PB_I64 = 6, PB_BIN = 8, PB_LIST = 9, PB_STRUCT = 12 };
static void pb_field(pq_buf* b, int* last, int id, int type) {
    int d = id - *last;
    if (d > 0 && d < 16) pb_byte(b, (uint8_t)((d << 4) | type));
    else { pb_byte(b, (uint8_t)type); pb_zz(b, id); }
    *last = id;
}
static void pb_i(pq_buf* b, int* last, int id, int type, int64_t v) { pb_field(b, last, id, type); pb_zz(b, v); }
static void pb_bin(pq_buf* b, const char* s, size_t n) { pb_var(b, n); pb_bytes(b, s, n); }
static void pb_list(pq_buf* b, int n, int type) {
    if (n < 15) pb_byte(b, (uint8_t)((n << 4) | type));
    else { pb_byte(b, (uint8_t)(0xf0 | type)); pb_var(b, (uint64_t)n); }
}
/* ColumnMetaData 13, a chunk's encoding stats: a dictionary page, data
 * pages of dictionary ids, data pages of PLAIN values, as given. */
static void pb_enc_stats(pq_buf* f, int* last, bool dict, bool ids, bool plain) {
    pb_field(f, last, 13, PB_LIST); pb_list(f, (int)dict + (int)ids + (int)plain, PB_STRUCT);
    if (dict) { int l = 0; pb_i(f, &l, 1, PB_I32, 2); pb_i(f, &l, 2, PB_I32, 0); pb_i(f, &l, 3, PB_I32, 1); pb_byte(f, 0); }
    if (ids) { int l = 0; pb_i(f, &l, 1, PB_I32, 0); pb_i(f, &l, 2, PB_I32, 8); pb_i(f, &l, 3, PB_I32, 1); pb_byte(f, 0); }
    if (plain) { int l = 0; pb_i(f, &l, 1, PB_I32, 0); pb_i(f, &l, 2, PB_I32, 0); pb_i(f, &l, 3, PB_I32, 1); pb_byte(f, 0); }
}
/* Columns x, s (fn of the row) and t (fn of the row + rows / 2: a
 * vocabulary that meets s's, for the second column's pass).  A test may set
 * pq_synth_t, column t's own function of the row, and pq_synth_dict, the
 * columns (bit c) written dictionary-encoded (a dictionary page of the
 * chunk's distinct strings, then the ids), and resets them after. */
#define PQ_SYNTH_COLS 3
static pq_synth_fn pq_synth_t;
static unsigned pq_synth_dict;
static const char* pq_synth_row(pq_synth_fn fn, int c, int64_t r, int64_t rows, char* buf, uint32_t* len) {
    return c == 2 && pq_synth_t ? pq_synth_t(r, buf, len) : fn(c == 1 ? r : r + rows / 2, buf, len);
}
static bool pq_synth(const char* path, int64_t rows, int64_t groups, pq_synth_fn fn) {
    pq_buf f = {0}, page = {0}, levels = {0}, values = {0}, dict = {0}, doff = {0};
    int64_t* at = (int64_t*)ray_sys_alloc((size_t)groups * PQ_SYNTH_COLS * sizeof(int64_t));
    int64_t* sz = (int64_t*)ray_sys_alloc((size_t)groups * PQ_SYNTH_COLS * sizeof(int64_t));
    int64_t* dat = (int64_t*)ray_sys_alloc((size_t)groups * PQ_SYNTH_COLS * sizeof(int64_t));
    if (!at || !sz || !dat) return false;
    pb_bytes(&f, "PAR1", 4);
    char buf[256];
    for (int64_t g = 0; g < groups; g++) {
        int64_t lo = rows * g / groups, hi = rows * (g + 1) / groups;
        for (int c = 0; c < PQ_SYNTH_COLS; c++) {
            bool dicted = c && (pq_synth_dict >> c & 1);
            levels.n = values.n = page.n = dict.n = doff.n = 0;
            if (c == 0) for (int64_t r = lo; r < hi; r++) { int32_t x = (int32_t)r; pb_bytes(&values, &x, 4); }
            else {
                uint8_t bits = 0;
                int64_t n = hi - lo, groups8 = (n + 7) / 8;
                pb_var(&levels, (uint64_t)(groups8 * 2 + 1));
                pq_buf ids = {0};
                for (int64_t r = lo; r < lo + groups8 * 8; r++) {
                    uint32_t len = 0;
                    const char* s = r < hi ? pq_synth_row(fn, c, r, rows, buf, &len) : NULL;
                    if (s) {
                        bits |= (uint8_t)(1u << ((r - lo) & 7));
                        if (!dicted) { pb_bytes(&values, &len, 4); pb_bytes(&values, s, len); }
                        else {
                            /* the entry's id, the entry added on its first occurrence */
                            uint32_t id = 0, nd = (uint32_t)(doff.n / 4);
                            for (; id < nd; id++) {
                                uint32_t o; memcpy(&o, doff.p + id * 4, 4);
                                uint32_t l; memcpy(&l, dict.p + o, 4);
                                if (l == len && !memcmp(dict.p + o + 4, s, len)) break;
                            }
                            if (id == nd) { uint32_t o = (uint32_t)dict.n; pb_bytes(&doff, &o, 4); pb_bytes(&dict, &len, 4); pb_bytes(&dict, s, len); }
                            pb_bytes(&ids, &id, 4);
                        }
                    }
                    if (((r - lo) & 7) == 7) { pb_byte(&levels, bits); bits = 0; }
                }
                uint32_t ln = (uint32_t)levels.n;
                pb_bytes(&page, &ln, 4); pb_bytes(&page, levels.p, levels.n);
                if (dicted) {
                    /* the ids: their bit width, then a run of one a value */
                    uint32_t nd = (uint32_t)(doff.n / 4), bw = 1;
                    while (bw < 32 && ((uint64_t)1 << bw) < nd) bw++;
                    pb_byte(&values, (uint8_t)bw);
                    for (size_t i = 0; i + 4 <= ids.n; i += 4) {
                        uint32_t id; memcpy(&id, ids.p + i, 4);
                        pb_var(&values, 2);
                        pb_bytes(&values, &id, (bw + 7) / 8);
                    }
                    if (ids.bad) values.bad = true;
                }
                ray_sys_free(ids.p);
            }
            pb_bytes(&page, values.p, values.n);
            int last = 0;
            int64_t start = (int64_t)f.n;
            dat[g * PQ_SYNTH_COLS + c] = -1;
            if (dicted) {
                pb_i(&f, &last, 1, PB_I32, 2);
                pb_i(&f, &last, 2, PB_I32, (int64_t)dict.n);
                pb_i(&f, &last, 3, PB_I32, (int64_t)dict.n);
                pb_field(&f, &last, 7, PB_STRUCT);
                { int l = 0; pb_i(&f, &l, 1, PB_I32, (int64_t)(doff.n / 4)); pb_i(&f, &l, 2, PB_I32, 0); pb_byte(&f, 0); }
                pb_byte(&f, 0);
                pb_bytes(&f, dict.p, dict.n);
                dat[g * PQ_SYNTH_COLS + c] = (int64_t)f.n;
                last = 0;
            }
            pb_i(&f, &last, 1, PB_I32, 0);
            pb_i(&f, &last, 2, PB_I32, (int64_t)page.n);
            pb_i(&f, &last, 3, PB_I32, (int64_t)page.n);
            pb_field(&f, &last, 5, PB_STRUCT);
            int l2 = 0;
            pb_i(&f, &l2, 1, PB_I32, hi - lo); pb_i(&f, &l2, 2, PB_I32, dicted ? 8 : 0);
            pb_i(&f, &l2, 3, PB_I32, 3); pb_i(&f, &l2, 4, PB_I32, 3);
            pb_byte(&f, 0); pb_byte(&f, 0);
            pb_bytes(&f, page.p, page.n);
            at[g * PQ_SYNTH_COLS + c] = start; sz[g * PQ_SYNTH_COLS + c] = (int64_t)f.n - start;
        }
    }
    static const char* cols[PQ_SYNTH_COLS] = {"x","s","t"};
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, PQ_SYNTH_COLS + 1, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, PQ_SYNTH_COLS); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 1); pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "x", 1); pb_byte(&f, 0); }
    for (int c = 1; c < PQ_SYNTH_COLS; c++) {
        int l = 0;
        pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
        pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, cols[c], 1); pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0);
    }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, (int)groups, PB_STRUCT);
    for (int64_t g = 0; g < groups; g++) {
        int64_t n = rows * (g + 1) / groups - rows * g / groups, total = 0;
        int l = 0;
        pb_field(&f, &l, 1, PB_LIST); pb_list(&f, PQ_SYNTH_COLS, PB_STRUCT);
        for (int c = 0; c < PQ_SYNTH_COLS; c++) {
            int64_t i = g * PQ_SYNTH_COLS + c;
            int lc = 0;
            pb_i(&f, &lc, 2, PB_I64, at[i]);
            pb_field(&f, &lc, 3, PB_STRUCT);
            int lm = 0;
            pb_i(&f, &lm, 1, PB_I32, c ? 6 : 1);
            if (dat[i] >= 0) { pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 3, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); pb_zz(&f, 8); }
            else { pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); }
            pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, cols[c], 1);
            pb_i(&f, &lm, 4, PB_I32, 0);
            pb_i(&f, &lm, 5, PB_I64, n);
            pb_i(&f, &lm, 6, PB_I64, sz[i]);
            pb_i(&f, &lm, 7, PB_I64, sz[i]);
            pb_i(&f, &lm, 9, PB_I64, dat[i] >= 0 ? dat[i] : at[i]);
            if (dat[i] >= 0) pb_i(&f, &lm, 11, PB_I64, at[i]);
            if (dat[i] >= 0) pb_enc_stats(&f, &lm, true, true, false);
            pb_byte(&f, 0);   /* meta */
            pb_byte(&f, 0);   /* column chunk */
            total += sz[i];
        }
        pb_i(&f, &l, 2, PB_I64, total);
        pb_i(&f, &l, 3, PB_I64, n);
        pb_byte(&f, 0);
    }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad && !page.bad && !levels.bad && !values.bad && !dict.bad && !doff.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p); ray_sys_free(page.p); ray_sys_free(levels.p); ray_sys_free(values.p);
    ray_sys_free(dict.p); ray_sys_free(doff.p);
    ray_sys_free(at); ray_sys_free(sz); ray_sys_free(dat);
    return ok;
}
/* A Parquet file for the OPTIONAL bulk-decode test: `groups` row groups of
 * a (INT32), b (INT64), c (DOUBLE), every column optional; PLAIN,
 * uncompressed, one v1 data page per chunk.  mode: 0 all present; 1 the
 * second-to-last group has every 17th row null and the last group all null;
 * 2 all null; 3 all present with the native null sentinels at row 0;
 * 4 all present except the last row of group 0. */
static bool pq_synth_optional(const char* path, int64_t rows, int64_t groups, int mode, bool v2) {
    static const char* names[3] = {"a","b","c"};
    static const int phys[3] = {1,2,5};
    pq_buf f = {0}, page = {0}, levels = {0}, values = {0};
    int64_t* at = (int64_t*)ray_sys_alloc((size_t)groups * 3 * sizeof(*at));
    int64_t* sz = (int64_t*)ray_sys_alloc((size_t)groups * 3 * sizeof(*sz));
    if (!at || !sz) { ray_sys_free(at); ray_sys_free(sz); return false; }
    pb_bytes(&f, "PAR1", 4);
    for (int64_t g = 0; g < groups; g++) {
        int64_t lo = rows * g / groups, hi = rows * (g + 1) / groups, n = hi - lo;
        for (int c = 0; c < 3; c++) {
            levels.n = values.n = page.n = 0;
            int64_t nulls = 0;
            int64_t groups8 = (n + 7) / 8;
            pb_var(&levels, (uint64_t)(groups8 * 2 + 1));  /* one bit-packed run */
            uint8_t bits = 0;
            for (int64_t k = 0; k < groups8 * 8; k++) {
                int64_t r = lo + k;
                bool present = k < n;
                if (present && mode == 1 && g == groups-2 && r % 17 == 0) present = false;
                if (present && mode == 1 && g == groups-1) present = false;
                if (mode == 2) present = false;
                if (present && mode == 4 && g == 0 && k == n-1) present = false;
                if (present) {
                    bits |= (uint8_t)(1u << (k & 7));
                    if (c == 0) {
                        int32_t x = mode == 3 && k == 0 ? INT32_MIN : (int32_t)r;
                        pb_bytes(&values, &x, 4);
                    } else if (c == 1) {
                        int64_t x = mode == 3 && k == 0 ? INT64_MIN : (int64_t)r * INT64_C(10000000001);
                        pb_bytes(&values, &x, 8);
                    } else {
                        uint64_t nan = UINT64_C(0x7ff8000000000000), u;
                        double x = (double)r * 0.5;
                        if (mode == 3 && k == 0) memcpy(&x, &nan, 8);
                        memcpy(&u, &x, 8); pb_bytes(&values, &u, 8);
                    }
                }
                if (!present && k < n) nulls++;
                if ((k & 7) == 7) { pb_byte(&levels, bits); bits = 0; }
            }
            uint32_t ln = (uint32_t)levels.n;
            int last = 0; int64_t start = (int64_t)f.n;
            if (v2) {
                int64_t size = (int64_t)levels.n + (int64_t)values.n;
                pb_i(&f, &last, 1, PB_I32, 3);
                pb_i(&f, &last, 2, PB_I32, size);
                pb_i(&f, &last, 3, PB_I32, size);
                pb_field(&f, &last, 8, PB_STRUCT);
                { int l = 0; pb_i(&f, &l, 1, PB_I32, n); pb_i(&f, &l, 2, PB_I32, nulls);
                  pb_i(&f, &l, 3, PB_I32, n); pb_i(&f, &l, 4, PB_I32, 0);
                  pb_i(&f, &l, 5, PB_I32, (int64_t)levels.n); pb_i(&f, &l, 6, PB_I32, 0);
                  pb_field(&f, &l, 7, 2); pb_byte(&f, 0); }
                pb_byte(&f, 0);
                pb_bytes(&f, levels.p, levels.n); pb_bytes(&f, values.p, values.n);
            } else {
                pb_bytes(&page, &ln, 4); pb_bytes(&page, levels.p, levels.n);
                pb_bytes(&page, values.p, values.n);
                pb_i(&f, &last, 1, PB_I32, 0);
                pb_i(&f, &last, 2, PB_I32, (int64_t)page.n);
                pb_i(&f, &last, 3, PB_I32, (int64_t)page.n);
                pb_field(&f, &last, 5, PB_STRUCT);
                { int l = 0; pb_i(&f, &l, 1, PB_I32, n); pb_i(&f, &l, 2, PB_I32, 0);
                  pb_i(&f, &l, 3, PB_I32, 3); pb_i(&f, &l, 4, PB_I32, 3); pb_byte(&f, 0); }
                pb_byte(&f, 0);
                pb_bytes(&f, page.p, page.n);
            }
            at[g * 3 + c] = start; sz[g * 3 + c] = (int64_t)f.n - start;
        }
    }
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 4, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 3); pb_byte(&f, 0); }
    for (int c = 0; c < 3; c++) {
        int l = 0; pb_i(&f, &l, 1, PB_I32, phys[c]); pb_i(&f, &l, 3, PB_I32, 1);
        pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, names[c], 1); pb_byte(&f, 0);
    }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, (int)groups, PB_STRUCT);
    for (int64_t g = 0; g < groups; g++) {
        int64_t n = rows * (g + 1) / groups - rows * g / groups, total = 0;
        int l = 0;
        pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 3, PB_STRUCT);
        for (int c = 0; c < 3; c++) {
            int64_t i = g * 3 + c;
            int lc = 0;
            pb_i(&f, &lc, 2, PB_I64, at[i]);
            pb_field(&f, &lc, 3, PB_STRUCT);
            { int lm = 0; pb_i(&f, &lm, 1, PB_I32, phys[c]);
              pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3);
              pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, names[c], 1);
              pb_i(&f, &lm, 4, PB_I32, 0); pb_i(&f, &lm, 5, PB_I64, n);
              pb_i(&f, &lm, 6, PB_I64, sz[i]); pb_i(&f, &lm, 7, PB_I64, sz[i]);
              pb_i(&f, &lm, 9, PB_I64, at[i]); pb_byte(&f, 0); }
            pb_byte(&f, 0);
            total += sz[i];
        }
        pb_i(&f, &l, 2, PB_I64, total); pb_i(&f, &l, 3, PB_I64, n); pb_byte(&f, 0);
    }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad && !page.bad && !levels.bad && !values.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p); ray_sys_free(page.p); ray_sys_free(levels.p); ray_sys_free(values.p);
    ray_sys_free(at); ray_sys_free(sz);
    return ok;
}
/* The columns s and t of an import as strings: true when every row is
 * fn's (a null and "" both the empty symbol). */
static bool pq_synth_check(const char* dir, int64_t rows, pq_synth_fn fn) {
    char sym[200];
    /* a dir too long for the buffer cannot be checked: fail, never read a
     * truncated path */
    if (snprintf(sym, sizeof(sym), "%s/.sym", dir) >= (int)sizeof(sym)) return false;
    ray_t* t = ray_read_splayed(dir, sym);
    if (!t || RAY_IS_ERR(t)) { if (t) ray_error_free(t); return false; }
    bool ok = ray_table_nrows(t) == rows;
    char buf[256];
    for (int c = 1; ok && c < PQ_SYNTH_COLS; c++) {
        ray_t* s = ray_table_get_col_idx(t, c);
        for (int64_t r = 0; ok && r < rows; r++) {
            uint32_t len = 0;
            const char* want = pq_synth_row(fn, c, r, rows, buf, &len);
            if (!want) len = 0;
            ray_t* text = ray_sym_vec_cell(s, r);
            ok = text && ray_str_len(text) == len && (!len || !memcmp(ray_str_ptr(text), want, len));
            if (ok && ((int32_t*)ray_data(ray_table_get_col_idx(t, 0)))[r] != r) ok = false;
        }
    }
    ray_release(t);
    return ok;
}
/* A whole file's bytes compared with another's. */
static bool pq_same_file(const char* a, const char* b) {
    FILE* fa = fopen(a, "rb"); FILE* fb = fopen(b, "rb");
    bool ok = fa && fb;
    while (ok) {
        char x[4096], y[4096];
        size_t na = fread(x, 1, sizeof(x), fa), nb = fread(y, 1, sizeof(y), fb);
        if (na != nb || memcmp(x, y, na)) ok = false;
        if (!na) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return ok;
}
static test_result_t test_pq_optional_bulk(void) {
    char path[160];
    int64_t batches[] = {1,2,3,7,8,9,16,17,4095,4096,4097,8193,65536};
    int64_t mixed_batches[] = {1,4096,4097,65536};
    /* All-present OPTIONAL pages through every batch and SIMD-width edge,
     * in both the v1 and v2 page layouts. */
    for (int v = 0; v < 2; v++) {
        snprintf(path,sizeof(path),"/tmp/rayforce-pq-opbulk-%d-v%d.parquet",(int)getpid(),v);
        TEST_ASSERT_TRUE(pq_synth_optional(path,8193,2,0,v != 0));
        for (size_t b = 0; b < sizeof(batches)/sizeof(batches[0]); b++) {
            ray_parquet_t* r = NULL;
            ray_t* err = ray_parquet_open(path,NULL,batches[b],&r);
            TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
            int64_t total = 0;
            for (;;) {
                ray_t* t = ray_parquet_next(r);
                if (!t) break;
                TEST_ASSERT_FALSE(RAY_IS_ERR(t));
                int64_t nr = ray_table_nrows(t);
                ray_t* a = ray_table_get_col_idx(t,0);
                ray_t* bb = ray_table_get_col_idx(t,1);
                ray_t* c = ray_table_get_col_idx(t,2);
                TEST_ASSERT_FALSE(a->attrs & RAY_ATTR_HAS_NULLS);
                TEST_ASSERT_FALSE(bb->attrs & RAY_ATTR_HAS_NULLS);
                TEST_ASSERT_FALSE(c->attrs & RAY_ATTR_HAS_NULLS);
                for (int64_t i = 0; i < nr; i++) {
                    int64_t row = total + i;
                    TEST_ASSERT_EQ_I(((int32_t*)ray_data(a))[i],(int32_t)row);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(bb))[i],row*INT64_C(10000000001));
                    TEST_ASSERT_TRUE(((double*)ray_data(c))[i] == (double)row*0.5);
                    TEST_ASSERT_FALSE(ray_vec_is_null(a,i));
                    TEST_ASSERT_FALSE(ray_vec_is_null(bb,i));
                    TEST_ASSERT_FALSE(ray_vec_is_null(c,i));
                }
                total += nr;
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,8193);
            ray_parquet_close(r);
        }
        unlink(path);
    }
    /* One 65,536-row all-present page whose last row is null: the page
     * falls back to the per-value path, and the following page still
     * decodes. Both page layouts. */
    int64_t last_batches[] = {4096,4097,65536};
    for (int v = 0; v < 2; v++) {
        snprintf(path,sizeof(path),"/tmp/rayforce-pq-opbulk-last-%d-v%d.parquet",(int)getpid(),v);
        TEST_ASSERT_TRUE(pq_synth_optional(path,131072,2,4,v != 0));
        for (size_t b = 0; b < sizeof(last_batches)/sizeof(last_batches[0]); b++) {
            ray_parquet_t* r = NULL;
            ray_t* err = ray_parquet_open(path,NULL,last_batches[b],&r);
            TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
            int64_t total = 0;
            for (;;) {
                ray_t* t = ray_parquet_next(r);
                if (!t) break;
                TEST_ASSERT_FALSE(RAY_IS_ERR(t));
                int64_t nr = ray_table_nrows(t);
                bool has_null = total <= 65535 && total + nr > 65535;
                ray_t* a = ray_table_get_col_idx(t,0);
                ray_t* bb = ray_table_get_col_idx(t,1);
                ray_t* c = ray_table_get_col_idx(t,2);
                TEST_ASSERT_EQ_I(!!(a->attrs & RAY_ATTR_HAS_NULLS),has_null);
                TEST_ASSERT_EQ_I(!!(bb->attrs & RAY_ATTR_HAS_NULLS),has_null);
                TEST_ASSERT_EQ_I(!!(c->attrs & RAY_ATTR_HAS_NULLS),has_null);
                for (int64_t i = 0; i < nr; i++) {
                    int64_t row = total + i;
                    bool null = row == 65535;
                    TEST_ASSERT_EQ_I(ray_vec_is_null(a,i),null);
                    TEST_ASSERT_EQ_I(ray_vec_is_null(bb,i),null);
                    TEST_ASSERT_EQ_I(ray_vec_is_null(c,i),null);
                    if (null) continue;
                    TEST_ASSERT_EQ_I(((int32_t*)ray_data(a))[i],(int32_t)row);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(bb))[i],row*INT64_C(10000000001));
                    TEST_ASSERT_TRUE(((double*)ray_data(c))[i] == (double)row*0.5);
                }
                total += nr;
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,131072);
            ray_parquet_close(r);
        }
        unlink(path);
    }
    /* Page 0 all present, page 1 every 17th null, page 2 all null; both
     * page layouts. */
    for (int v = 0; v < 2; v++) {
        snprintf(path,sizeof(path),"/tmp/rayforce-pq-opbulk-mixed-%d-v%d.parquet",(int)getpid(),v);
        TEST_ASSERT_TRUE(pq_synth_optional(path,12291,3,1,v != 0));
        for (size_t b = 0; b < sizeof(mixed_batches)/sizeof(mixed_batches[0]); b++) {
            ray_parquet_t* r = NULL;
            ray_t* err = ray_parquet_open(path,NULL,mixed_batches[b],&r);
            TEST_ASSERT_NULL(err); TEST_ASSERT_NOT_NULL(r);
            int64_t total = 0;
            for (;;) {
                ray_t* t = ray_parquet_next(r);
                if (!t) break;
                TEST_ASSERT_FALSE(RAY_IS_ERR(t));
                int64_t nr = ray_table_nrows(t);
                ray_t* a = ray_table_get_col_idx(t,0);
                ray_t* bb = ray_table_get_col_idx(t,1);
                ray_t* c = ray_table_get_col_idx(t,2);
                for (int64_t i = 0; i < nr; i++) {
                    int64_t row = total + i;
                    bool null = row >= 8194 || (row >= 4097 && row % 17 == 0);
                    TEST_ASSERT_EQ_I(ray_vec_is_null(a,i),null);
                    TEST_ASSERT_EQ_I(ray_vec_is_null(bb,i),null);
                    TEST_ASSERT_EQ_I(ray_vec_is_null(c,i),null);
                    if (null) continue;
                    TEST_ASSERT_EQ_I(((int32_t*)ray_data(a))[i],(int32_t)row);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(bb))[i],row*INT64_C(10000000001));
                    TEST_ASSERT_TRUE(((double*)ray_data(c))[i] == (double)row*0.5);
                }
                total += nr;
                ray_release(t);
            }
            TEST_ASSERT_EQ_I(total,12291);
            ray_parquet_close(r);
        }
        unlink(path);
    }
    /* All-null pages keep the per-value path. */
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-opbulk-null-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth_optional(path,4097,2,2,false));
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,4096,&r));
    int64_t total = 0;
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        int64_t nr = ray_table_nrows(t);
        for (int c = 0; c < 3; c++)
            for (int64_t i = 0; i < nr; i++)
                TEST_ASSERT_TRUE(ray_vec_is_null(ray_table_get_col_idx(t,c),i));
        total += nr; ray_release(t);
    }
    TEST_ASSERT_EQ_I(total,4097);
    ray_parquet_close(r);
    unlink(path);
    /* Sentinel collisions: non-strict yields nulls; strict refuses them.
     * The page must pass admission (>= PQ_CERT_MIN rows) so this exercises
     * the OPTIONAL bulk sentinel/HAS_NULLS route, not the per-value path;
     * the seam counter proves certification actually ran. */
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-opbulk-sentinel-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth_optional(path,20000,1,3,false));
    r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,20000,&r));
#if defined(DEBUG)
    ray_parquet_test_cert_interrupt_after(0);
#endif
    ray_t* t = ray_parquet_next(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_NOT_NULL(t);
#if defined(DEBUG)
    TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(), 20000);
#endif
    for (int c = 0; c < 3; c++) {
        ray_t* v = ray_table_get_col_idx(t,c);
        TEST_ASSERT_TRUE(ray_vec_is_null(v,0));
        TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_HAS_NULLS);
        for (int64_t i = 1; i < 20000; i++) TEST_ASSERT_FALSE(ray_vec_is_null(v,i));
    }
    ray_release(t); ray_parquet_close(r);
    int64_t keys[] = {ray_sym_intern("strict",6)};
    ray_t* vals = ray_list_new(1);
    TEST_ASSERT_NOT_NULL(vals);
    ((ray_t**)ray_data(vals))[0] = ray_bool(true); vals->len = 1;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,1),vals);
    ray_t* strict = ray_parquet_read(path,opts);
    TEST_ASSERT_TRUE(RAY_IS_ERR(strict));
    TEST_ASSERT_TRUE(ray_err_code(strict) && !strcmp(ray_err_code(strict),"parquet"));
    ray_error_free(strict);
    ray_release(opts);
    unlink(path);
    PASS();
}
/* A cancellation requested while the bulk gate certifies a large all-present
 * page is observed inside that scan, before any value is copied: the first
 * read reports "cancel" and the scan stops at the next coarse checkpoint.
 * The request passes the admission rule so certification actually runs. */
static test_result_t test_pq_cert_cancel(void) {
#if !defined(DEBUG)
    SKIP("debug builds expose the certification seam");
#else
    char path[160];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-cert-cancel-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth_optional(path,65536,1,0,false));
    ray_clear_interrupt();
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,65536,&r));
    ray_parquet_test_cert_interrupt_after(1);
    ray_t* res = ray_parquet_next(r);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(res && RAY_IS_ERR(res));
    TEST_ASSERT_TRUE(ray_err_code(res) && !strcmp(ray_err_code(res),"cancel"));
    TEST_ASSERT_TRUE(ray_parquet_test_cert_levels() <= 4096);
    ray_error_free(res);
    ray_parquet_close(r);
    unlink(path);
    PASS();
#endif
}
/* Certification is admitted at the batch boundary only when the request can
 * amortize it. The seam reports the last scan's level count, so a read that
 * skipped certification is distinguishable from one that certified the page. */
static test_result_t test_pq_cert_admission(void) {
#if !defined(DEBUG)
    SKIP("debug builds expose the certification seam");
#else
    char big[160], page[160];
    snprintf(big,sizeof(big),"/tmp/rayforce-pq-cert-admit-big-%d.parquet",(int)getpid());
    snprintf(page,sizeof(page),"/tmp/rayforce-pq-cert-admit-page-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth_optional(big,200000,1,0,false));
    TEST_ASSERT_TRUE(pq_synth_optional(page,65536,1,0,false));
    ray_clear_interrupt();
    /* A known seam value that neither small-batch read below can produce. */
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(page,NULL,65536,&r));
    ray_t* t = ray_parquet_next(r);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t),65536);
    ray_release(t); ray_parquet_close(r);
    TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(),65536);
    /* One row, and one row below the threshold: no certification at all. */
    int64_t small[] = {1,16383};
    for (int k = 0; k < 2; k++) {
        r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(big,NULL,small[k],&r));
        t = ray_parquet_next(r);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_nrows(t),small[k]);
        ray_release(t); ray_parquet_close(r);
        TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(),65536);
    }
    /* At the threshold the same 200000-row page certifies in full. */
    int64_t admitted[] = {16384,65536};
    for (int k = 0; k < 2; k++) {
        r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(big,NULL,admitted[k],&r));
        t = ray_parquet_next(r);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_nrows(t),admitted[k]);
        ray_release(t); ray_parquet_close(r);
        TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(),200000);
    }
    unlink(big); unlink(page);
    PASS();
#endif
}
/* PLAIN OPTIONAL BYTE_ARRAY values through every string representation:
 * null, empty, 3-byte and 12-byte inline, 13-byte and 200-byte pooled. */
static const char* pq_plain_str_widths(int64_t r, char* buf, uint32_t* len) {
    switch (r % 6) {
    case 0: return NULL;
    case 1: *len = 0; return "";
    case 2: memcpy(buf,"abc",3); *len = 3; return buf;
    case 3: memcpy(buf,"twelve-bytes",12); *len = 12; return buf;
    case 4: memcpy(buf,"thirteen-byte",13); *len = 13; return buf;
    default: {
        for (int i = 0; i < 200; i++) buf[i] = (char)('a' + (int)((r + i) % 26));
        *len = 200; return buf;
    }
    }
}
/* Every value present, inline and pooled, valid UTF-8. */
static const char* pq_plain_str_valid(int64_t r, char* buf, uint32_t* len) {
    if (r % 2 == 0) {
        for (int i = 0; i < 200; i++) buf[i] = (char)('a' + (int)((r + i) % 26));
        *len = 200; return buf;
    }
    memcpy(buf,"inline-value",12); *len = 12; return buf;
}
/* A pooled value and an inline one before invalid UTF-8 at row 3, so a
 * strict read fails after the batch's string pool already holds bytes. */
static const char* pq_plain_str_badutf(int64_t r, char* buf, uint32_t* len) {
    uint8_t bad[] = {0xe2,0x82};
    switch (r % 4) {
    case 0: memcpy(buf,"thirteen-byte",13); *len = 13; return buf;
    case 1: memcpy(buf,"abc",3); *len = 3; return buf;
    case 2: memcpy(buf,"twelve-bytes",12); *len = 12; return buf;
    default: memcpy(buf,bad,sizeof(bad)); *len = (uint32_t)sizeof(bad); return buf;
    }
}
/* Every value is the non-null empty string. */
static const char* pq_plain_str_empty(int64_t r, char* buf, uint32_t* len) {
    (void)r; (void)buf; *len = 0; return "";
}
/* Every s-column value of batch t is fn's row `base+i` (a null and "" both
 * read as length 0), and the in-band null test agrees with the length. */
static bool pq_plain_str_batch(ray_t* t, int64_t base, int64_t rows, pq_synth_fn fn) {
    ray_t* s = ray_table_get_col_idx(t,1);
    char buf[256];
    for (int64_t i = 0; i < ray_table_nrows(t); i++) {
        uint32_t len = 0;
        const char* want = pq_synth_row(fn,1,base+i,rows,buf,&len);
        if (!want) len = 0;
        size_t got = 0;
        const char* p = ray_str_vec_get(s,i,&got);
        if (got != len || (len && memcmp(p,want,len))) return false;
        if (ray_vec_is_null(s,i) != (len == 0)) return false;
    }
    return true;
}
static ray_t* pq_strict_options(void) {
    int64_t keys[] = {ray_sym_intern("strict",6)};
    ray_t* vals = ray_list_new(1);
    if (!vals) return NULL;
    ((ray_t**)ray_data(vals))[0] = ray_bool(true); vals->len = 1;
    return ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,1),vals);
}
/* A retained batch keeps inline and pooled strings valid across the next
 * reads and the reader close, and a later mutation of a retained column
 * copy-outs the pool instead of touching the batch's bytes. */
static test_result_t test_pq_plain_str_ownership(void) {
    char path[160];
    const int64_t rows = 4096;
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-plainstr-own-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth(path,rows,2,pq_plain_str_widths));
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,100,&r));
    ray_t* kept = ray_parquet_next(r);
    TEST_ASSERT_TRUE(kept && !RAY_IS_ERR(kept));
    TEST_ASSERT_EQ_I(ray_table_nrows(kept),100);
    TEST_ASSERT_TRUE(pq_plain_str_batch(kept,0,rows,pq_plain_str_widths));
    ray_t* col = ray_table_get_col_idx(kept,1);
    ray_str_t* d = (ray_str_t*)ray_data(col);
    TEST_ASSERT_TRUE(d[4].len == 13 && !ray_str_is_inline(&d[4]));
    TEST_ASSERT_TRUE(d[5].len == 200 && !ray_str_is_inline(&d[5]));
    TEST_ASSERT_NOT_NULL(col->str_pool);
    TEST_ASSERT_TRUE(d[4].hash32 != 0 && d[5].hash32 != 0);
    int64_t total = 100;
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_TRUE(pq_plain_str_batch(t,total,rows,pq_plain_str_widths));
        total += ray_table_nrows(t);
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(total,rows);
    ray_parquet_close(r);
    /* Later reads and the close must not reach the retained batch's bytes. */
    TEST_ASSERT_TRUE(pq_plain_str_batch(kept,0,rows,pq_plain_str_widths));
    /* The retain makes the column refcount > 1, so ray_str_vec_set copies
     * header and pool; the test owns the returned vector, the table keeps
     * the original. */
    ray_retain(col);
    ray_t* mod = ray_str_vec_set(col,4,"replacement-that-is-pooled",26);
    TEST_ASSERT_TRUE(mod && !RAY_IS_ERR(mod));
    TEST_ASSERT_TRUE(mod != col);
    TEST_ASSERT_TRUE(mod->str_pool != col->str_pool);
    size_t n = 0; const char* p = ray_str_vec_get(mod,4,&n);
    TEST_ASSERT_EQ_I(n,26);
    TEST_ASSERT_TRUE(!memcmp(p,"replacement-that-is-pooled",26));
    TEST_ASSERT_TRUE(pq_plain_str_batch(kept,0,rows,pq_plain_str_widths));
    ray_release(mod);
    ray_release(kept);
    unlink(path);
    PASS();
}
/* Null/empty/strict/conversion semantics of the PLAIN string lane across
 * partial batches; a strict rejection happens after the pool is built. */
static test_result_t test_pq_plain_str_semantics(void) {
    char path[160], valid[160], bad[160], empty[160];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-plainstr-sem-%d.parquet",(int)getpid());
    snprintf(valid,sizeof(valid),"/tmp/rayforce-pq-plainstr-valid-%d.parquet",(int)getpid());
    snprintf(bad,sizeof(bad),"/tmp/rayforce-pq-plainstr-badutf-%d.parquet",(int)getpid());
    snprintf(empty,sizeof(empty),"/tmp/rayforce-pq-plainstr-empty-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth(path,4096,2,pq_plain_str_widths));
    int64_t batches[] = {1,7,100,4096};
    for (size_t b = 0; b < sizeof(batches)/sizeof(batches[0]); b++) {
        ray_parquet_t* r = NULL;
        TEST_ASSERT_NULL(ray_parquet_open(path,NULL,batches[b],&r));
        int64_t total = 0;
        for (;;) {
            ray_t* t = ray_parquet_next(r);
            if (!t) break;
            TEST_ASSERT_FALSE(RAY_IS_ERR(t));
            TEST_ASSERT_TRUE(pq_plain_str_batch(t,total,4096,pq_plain_str_widths));
            total += ray_table_nrows(t);
            if (!total || total == ray_table_nrows(t)) {
                TEST_ASSERT_TRUE(ray_table_get_col_idx(t,1)->attrs & RAY_ATTR_HAS_NULLS);
            }
            ray_release(t);
        }
        TEST_ASSERT_EQ_I(total,4096);
        ray_parquet_close(r);
    }
    /* A batch of only empty strings: the in-band null written by the PLAIN
     * path must still mark the vector HAS_NULLS. */
    TEST_ASSERT_TRUE(pq_synth(empty,64,2,pq_plain_str_empty));
    ray_parquet_t* er = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(empty,NULL,7,&er));
    ray_t* et = ray_parquet_next(er);
    TEST_ASSERT_TRUE(et && !RAY_IS_ERR(et));
    TEST_ASSERT_TRUE(ray_table_get_col_idx(et,1)->attrs & RAY_ATTR_HAS_NULLS);
    for (int64_t i = 0; i < ray_table_nrows(et); i++)
        TEST_ASSERT_TRUE(ray_vec_is_null(ray_table_get_col_idx(et,1),i));
    ray_release(et);
    ray_parquet_close(er);
    unlink(empty);
    /* Strict refuses a non-null empty string (the in-band STR null). */
    ray_t* opts = pq_strict_options();
    TEST_ASSERT_NOT_NULL(opts);
    ray_t* e = ray_parquet_read(path,opts);
    TEST_ASSERT_TRUE(e && RAY_IS_ERR(e));
    TEST_ASSERT_TRUE(ray_err_code(e) && !strcmp(ray_err_code(e),"parquet"));
    ray_error_free(e);
    unlink(path);
    /* Strict accepts every present, valid value (inline and pooled). */
    TEST_ASSERT_TRUE(pq_synth(valid,4096,2,pq_plain_str_valid));
    ray_t* t = ray_parquet_read(valid,opts);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(pq_plain_str_batch(t,0,4096,pq_plain_str_valid));
    TEST_ASSERT_FALSE(ray_table_get_col_idx(t,1)->attrs & RAY_ATTR_HAS_NULLS);
    ray_release(t);
    unlink(valid);
    /* Non-strict keeps invalid bytes; strict refuses them after the batch
     * already owns a pooled value. */
    TEST_ASSERT_TRUE(pq_synth(bad,4096,2,pq_plain_str_badutf));
    t = ray_parquet_read(bad,NULL);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(pq_plain_str_batch(t,0,4096,pq_plain_str_badutf));
    ray_release(t);
    e = ray_parquet_read(bad,opts);
    TEST_ASSERT_TRUE(e && RAY_IS_ERR(e));
    TEST_ASSERT_TRUE(ray_err_code(e) && !strcmp(ray_err_code(e),"parquet"));
    ray_error_free(e);
    unlink(bad);
    ray_release(opts);
    PASS();
}
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void* pq_plain_str_cancel_thread(void* p) {
    long ms = (long)(intptr_t)p;
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts,NULL);
    ray_request_interrupt();
    return NULL;
}
/* A cancel requested while a batch of strings decodes is observed at
 * the next next() entry (the first batch completes; mid-decode
 * interruption at the per-1024 checkpoint is unchanged by this patch
 * and not witnessed by this test); the reader then refuses further
 * batches and a fresh reader decodes the whole file. */
static test_result_t test_pq_plain_str_cancel(void) {
    char path[160];
    const int64_t rows = 131072;
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-plainstr-cancel-%d.parquet",(int)getpid());
    TEST_ASSERT_TRUE(pq_synth(path,rows,2,pq_plain_str_valid));
    ray_clear_interrupt();
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,65536,&r));
    pthread_t th;
    TEST_ASSERT_EQ_I(pthread_create(&th,NULL,pq_plain_str_cancel_thread,(void*)(intptr_t)1),0);
    ray_t* t = ray_parquet_next(r);
    pthread_join(th,NULL);
    if (t && RAY_IS_ERR(t)) {
        TEST_ASSERT_TRUE(ray_err_code(t) && !strcmp(ray_err_code(t),"cancel"));
        ray_error_free(t);
    } else {
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_release(t);
        ray_t* t2 = ray_parquet_next(r);
        TEST_ASSERT_TRUE(t2 && RAY_IS_ERR(t2));
        TEST_ASSERT_TRUE(ray_err_code(t2) && !strcmp(ray_err_code(t2),"cancel"));
        ray_error_free(t2);
    }
    ray_clear_interrupt();
    ray_parquet_close(r);
    r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path,NULL,65536,&r));
    int64_t total = 0;
    for (;;) {
        t = ray_parquet_next(r);
        if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_TRUE(pq_plain_str_batch(t,total,rows,pq_plain_str_valid));
        total += ray_table_nrows(t);
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(total,rows);
    ray_parquet_close(r);
    unlink(path);
    PASS();
}
#endif
static test_result_t test_pq_group_native(void) {
    const char* names[] = {"x","y","s"};
    int64_t tids[] = {ray_sym_intern("I32",3),ray_sym_intern("I64",3),ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,tids,3);
    for (int cores = 1; cores <= 8; cores *= 2) {
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        /* 0-3: STR or SYM, one pass or column by column; 5 and 7: SYM
         * through the grouped import */
        for (int run = 0; run < 8; run++) {
            if (run == 4 || run == 6) continue;
            int sym = run & 3;
            pq_set_layout(sym >= 2 ? "1" : NULL);
            pq_set_symmode(run >= 4 ? "grouped" : NULL);
            char dir[160]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-groups-%d-%d-%d",(int)getpid(),cores,run);
            ray_t* result = pq_splayed(FIX "row-groups.parquet",dir,sym & 1 ? types : NULL);
            pq_set_layout(NULL); pq_set_symmode(NULL);
            TEST_ASSERT_FALSE(RAY_IS_ERR(result)); TEST_ASSERT_EQ_I(result->i64,44009); ray_release(result);
            char domain[200]; snprintf(domain,sizeof(domain),"%s/.sym",dir);
            ray_t* table = ray_read_splayed(dir,sym & 1 ? domain : NULL);
            TEST_ASSERT_FALSE(RAY_IS_ERR(table)); TEST_ASSERT_EQ_I(ray_table_nrows(table),44009);
            ray_t* strings = ray_table_get_col_idx(table,2);
            TEST_ASSERT_EQ_I(strings->type,sym & 1 ? RAY_SYM : RAY_STR);
            for (int64_t i = 0; i < 44009; i++) {
                TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(table,0)))[i],i);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(table,1)))[i],i%13 ? i*3 : NULL_I64);
                char expected[64]; int n = snprintf(expected,sizeof(expected),"long pooled string row %lld",(long long)i);
                size_t len; const char* text;
                if (sym & 1) { ray_t* atom = ray_sym_vec_cell(strings,i); text = ray_str_ptr(atom); len = ray_str_len(atom); }
                else text = ray_str_vec_get(strings,i,&len);
                TEST_ASSERT_EQ_I(len,n); TEST_ASSERT_TRUE(!memcmp(text,expected,len));
            }
            ray_release(table); pq_remove_native(dir,names,3);
        }
        ray_t* table = ray_parquet_read(FIX "row-groups.parquet",NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(table)); TEST_ASSERT_EQ_I(ray_table_nrows(table),44009);
        for (int64_t i = 0; i < 44009; i++) TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(table,0)))[i],i);
        ray_release(table);
        ray_pool_destroy();
    }
    ray_release(types);
    const char* unames[] = {"day","ts","s"};
    int64_t units[] = {ray_sym_intern("UNIX_DATE",9),ray_sym_intern("UNIX_SECONDS",12),ray_sym_intern("SYM",3)};
    types = ray_vec_from_raw(RAY_SYM,units,3);
    for (int grouped = 0; grouped < 2; grouped++) {
        char dir[160]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-unix-%d-%d",(int)getpid(),grouped);
        pq_set_symmode(grouped ? "grouped" : NULL);
        ray_t* result = pq_splayed(FIX "unix.parquet",dir,types);
        pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(result)); ray_release(result);
        char domain[200]; snprintf(domain,sizeof(domain),"%s/.sym",dir);
        ray_t* table = ray_read_splayed(dir,domain); TEST_ASSERT_FALSE(RAY_IS_ERR(table));
        TEST_ASSERT_EQ_I(ray_table_get_col_idx(table,0)->type,RAY_DATE);
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(table,0)))[1],1);
        TEST_ASSERT_EQ_I(ray_table_get_col_idx(table,1)->type,RAY_TIMESTAMP);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(table,1)))[1],1000000000);
        ray_t* text = ray_sym_vec_cell(ray_table_get_col_idx(table,2),1);
        TEST_ASSERT_TRUE(text && !strcmp(ray_str_ptr(text),"pooled string number two"));
        ray_release(table); pq_remove_native(dir,unames,3);
    }
    ray_release(types);
    PASS();
}
/* The direct import over dictionary pages, stored (flat-0-v1) and Snappy
 * (flat-1-v2): two row groups whose chunks each hold a dictionary page, two
 * dictionary-encoded data pages and a PLAIN one, with nulls and an empty
 * string (both the SYM null), on one worker and four, in one pass and
 * column by column. */
static test_result_t test_pq_native_dictionary(void) {
    const char* files[] = {FIX "flat-0-v1.parquet",FIX "flat-1-v2.parquet"};
    const char* names[] = {"x","name","flag","wide","day","ts","f"};
    const char* strings[] = {"alpha","a long string over twelve bytes","","","alpha","beta","gamma","delta","z"};
    int64_t expect[] = {1,NULL_I32,3,4,5,NULL_I32,7,8,9};
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    for (int run = 0; run < 16; run++) {   /* 8-15: the grouped import */
        TEST_ASSERT_EQ_I(pq_pool(run & 2 ? 4 : 1), RAY_OK);
        char dir[160]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-dict-%d-%d",(int)getpid(),run);
        pq_set_layout(run & 4 ? "1" : NULL);
        pq_set_symmode(run & 8 ? "grouped" : NULL);
        ray_t* result = pq_splayed(files[run & 1],dir,types);
        pq_set_layout(NULL); pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(result)); TEST_ASSERT_EQ_I(result->i64,18); ray_release(result);
        char sym[200]; snprintf(sym,sizeof(sym),"%s/.sym",dir);
        ray_t* table = ray_read_splayed(dir,sym);
        TEST_ASSERT_FALSE(RAY_IS_ERR(table)); TEST_ASSERT_EQ_I(ray_table_nrows(table),18);
        ray_t* name = ray_table_get_col_idx(table,1);
        TEST_ASSERT_EQ_I(name->type,RAY_SYM);
        TEST_ASSERT_TRUE(name->attrs & RAY_ATTR_HAS_NULLS);
        for (int64_t i = 0; i < 18; i++) {
            int j = (int)(i%9); size_t len = strlen(strings[j]);
            ray_t* text = ray_sym_vec_cell(name,i);
            TEST_ASSERT_TRUE(text != NULL); TEST_ASSERT_EQ_I(ray_str_len(text),len);
            TEST_ASSERT_TRUE(!len || !memcmp(ray_str_ptr(text),strings[j],len));
            TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(table,0)))[i],expect[j]);
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(table,3)))[i],100+j);
        }
        ray_release(table); pq_remove_native(dir,names,7);
        ray_pool_destroy();
    }
    ray_release(types);
    PASS();
}
/* A failed write-behind fails a column-by-column import: its waits take
 * the file's write error, which the sync before publishing then misses,
 * so the import checks the failures counted (the hook fails every
 * request).  Nothing is published, and the same import succeeds without
 * the hook. */
static test_result_t test_pq_writebehind_failed(void) {
#if !defined(DEBUG) || !defined(RAY_OS_LINUX)
    SKIP("a debug-build hook; write-behind is Linux's");
#else
    const char* names[] = {"x","name","flag","wide","day","ts","f"};
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    char dir[160], partial[200];
    snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-wbf-%d",(int)getpid());
    snprintf(partial,sizeof(partial),"%s.parquet-partial",dir);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    pq_set_layout("1");
    ray_file_writeback_test_fail(true);
    ray_t* failed = pq_splayed(FIX "flat-0-v1.parquet",dir,types);
    ray_file_writeback_test_fail(false);
    struct stat st;
    bool published = stat(dir,&st) == 0, staged = stat(partial,&st) == 0;
    (void)ray_test_rm_rf(partial);
    ray_t* result = pq_splayed(FIX "flat-0-v1.parquet",dir,types);
    pq_set_layout(NULL);
    bool ok = result && !RAY_IS_ERR(result) && result->i64 == 18;
    bool err = failed && RAY_IS_ERR(failed);
    if (failed) { if (RAY_IS_ERR(failed)) ray_error_free(failed); else ray_release(failed); }
    if (result) { if (RAY_IS_ERR(result)) ray_error_free(result); else ray_release(result); }
    pq_remove_native(dir,names,7);
    ray_release(types);
    ray_pool_destroy();
    TEST_ASSERT(err, "the import fails");
    TEST_ASSERT(!published, "nothing published");
    TEST_ASSERT(!staged, "no staging directory left (#1298)");
    TEST_ASSERT(ok, "the same import succeeds without the hook");
    PASS();
#endif
}
#if defined(DEBUG)
void ray_table_add_col_fail_for_test(int nth);   /* src/lang/internal.h */
int  ray_table_add_col_fail_left_for_test(void);
/* One import of the sweep below, by `shape`, of flat-1-v2.parquet (18 rows;
 * x, name, flag, wide, day, ts, f), into `dir` when it writes one:
 *   0 a parted import as the file types it (`name` STR);
 *   1 a read into memory;
 *   2 a parted import typed with `name` SYM: the column takes the import
 *     domain, so it decodes as symbols (pq_decode_symbols) and each partition
 *     is written by pq_save_partition with its schema vector;
 *   3 the typed read with a range filter: the domain is dropped at decode
 *     and the kept rows interned after it (pq_intern_selected), 14 rows;
 *   4 a splayed import typed with `name` SYM in the grouped symbol mode,
 *     whose dictionary writer makes a symbol vector per task (pq_g2_task);
 *     on the sweep's one-thread pool its tasks run on this thread, where
 *     the failure is injected;
 *   6 long-names.parquet (4 rows; I32, text), a parted import typed SYM:
 *     its column names pass a string cell's 12 inline bytes, so the
 *     partition's schema of names grows its pool (pq_save_partition's
 *     append), which flat-1-v2's short names never do.
 *   7 the typed parted import of 2 with its types in an options dict,
 *     {types: rows: compress: reproducible:}: pq_import_types' lookups.
 * The answer's row count, or the error. */
static ray_t* pq_afail_run(int shape, const char* dir, ray_t* types, ray_t* opts, int64_t* rows) {
    ray_t* got;
    *rows = 18;
    if (shape == 0) return ray_parquet_parted(FIX "flat-1-v2.parquet",dir,"hits");
    if (shape == 7) return ray_parquet_parted_typed(FIX "flat-1-v2.parquet",dir,"hits",opts);
    if (shape == 6) {
        int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3)};
        ray_t* t2 = ray_vec_from_raw(RAY_SYM,ids,2);
        if (!t2 || RAY_IS_ERR(t2)) return t2 ? t2 : ray_error("oom",NULL);
        *rows = 4;
        got = ray_parquet_parted_typed(FIX "long-names.parquet",dir,"hits",t2);
        ray_release(t2);
        return got;
    }
    if (shape == 1) got = ray_parquet_read(FIX "flat-1-v2.parquet",NULL);
    else if (shape == 2) return ray_parquet_parted_typed(FIX "flat-1-v2.parquet",dir,"hits",types);
    else if (shape == 3) { got = ray_parquet_read(FIX "flat-1-v2.parquet",opts); *rows = 14; }
    else {
        pq_set_symmode("grouped");
        got = ray_parquet_splayed_typed(FIX "flat-1-v2.parquet",dir,types);   /* per-column symbol files */
        pq_set_symmode(NULL);
        return got;
    }
    if (!got || RAY_IS_ERR(got)) return got;
    ray_t* n = ray_i64(ray_table_nrows(got));
    ray_release(got);
    return n;
}
/* A Parquet import under a failure at every position it reaches: each run
 * answers its rows or oom, and keeps no memory.  A failed allocation's
 * error was released, not freed (a release leaves an error), keeping 128
 * bytes a failure (#1916); and many answered a message naming the file, as
 * if it were bad (#1918).  Shapes 0 to 4, 6 and 7 (pq_afail_run) fail each
 * allocation of the calling thread in turn; shape 5 fails each column add
 * of a read's table (ray_table_add_col), whose error the batch builder's
 * failure path then holds in place of the table.  A failed import leaves
 * no <destination>.parquet-partial (#1298). */
static test_result_t test_pq_parted_alloc_fail(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,7);
    /* {types: types range: {column: 'x min: 0 max: 1000}} */
    int64_t rk[] = {ray_sym_intern("column",6),ray_sym_intern("min",3),ray_sym_intern("max",3)};
    ray_t* rv = ray_list_new(3);
    ray_t* items[] = {ray_sym(ray_sym_intern("x",1)),ray_i64(0),ray_i64(1000)};
    for (int i = 0; i < 3; i++) { rv = ray_list_append(rv,items[i]); ray_release(items[i]); }
    ray_t* range = ray_dict_new(ray_vec_from_raw(RAY_SYM,rk,3),rv);
    int64_t ok_[] = {ray_sym_intern("types",5),ray_sym_intern("range",5)};
    ray_t* ov = ray_list_new(2);
    ov = ray_list_append(ov,types); ov = ray_list_append(ov,range); ray_release(range);
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,ok_,2),ov);
    /* {types: types rows: 9 compress: false reproducible: true} */
    int64_t ik[] = {ray_sym_intern("types",5),ray_sym_intern("rows",4),ray_sym_intern("compress",8),
                    ray_sym_intern("reproducible",12)};
    ray_t* iv = ray_list_new(4);
    ray_t* iitems[] = {types,ray_i64(9),ray_bool(false),ray_bool(true)};
    for (int i = 0; i < 4; i++) { iv = ray_list_append(iv,iitems[i]); if (i) ray_release(iitems[i]); }
    ray_t* iopts = ray_dict_new(ray_vec_from_raw(RAY_SYM,ik,4),iv);
    TEST_ASSERT_TRUE(types && !RAY_IS_ERR(types) && opts && !RAY_IS_ERR(opts) && iopts && !RAY_IS_ERR(iopts));
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-afail-%d",(int)getpid());
    char partial[200]; snprintf(partial,sizeof(partial),"%s.parquet-partial",dir);
    /* one thread in all, whatever the machine: every task runs here,
     * where the failure is injected */
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    for (int shape = 0; shape < 8; shape++) {
        pq_rm_rf(dir); pq_rm_rf(partial);
        int64_t ooms = 0, n = 1;
        for (; n <= 100000; n++) {
            ray_heap_gc();
            bool traced = ray_mem_trace_begin();
            int64_t rows = 0;
            ray_t* got;
            bool fired;
            if (shape != 5) {
                ray_alloc_fail_set_for_test(n, 1);
                got = pq_afail_run(shape,dir,types,shape == 7 ? iopts : opts,&rows);
                fired = ray_alloc_fail_armed_for_test() == 0;
                ray_alloc_fail_set_for_test(0, 0);
            } else {
                ray_table_add_col_fail_for_test((int)n);
                got = pq_afail_run(1,dir,types,opts,&rows);
                fired = ray_table_add_col_fail_left_for_test() == 0;
                ray_table_add_col_fail_for_test(0);
            }
            bool ok;
            if (got && RAY_IS_ERR(got)) {
                /* a failed allocation answers oom, not a message naming the
                 * file (#1918) */
                ok = strcmp(ray_err_code(got),"oom") == 0;
                if (!ok) fprintf(stderr,"  shape %d, failure %lld: %s: %s, not oom\n",shape,(long long)n,
                                 ray_err_code(got),ray_err_msg(got) ? ray_err_msg(got) : "");
                ray_error_free(got);
                ooms++;
                /* a failed import leaves no staging directory (#1298) */
                if (ok && access(partial,F_OK) == 0) {
                    fprintf(stderr,"  shape %d, failure %lld: %s left behind\n",shape,(long long)n,partial);
                    ok = false;
                }
            } else {
                ok = got && got->i64 == rows;
                if (!ok) fprintf(stderr,"  shape %d, failure %lld: an answer, not %lld rows\n",shape,(long long)n,(long long)rows);
                if (got) ray_release(got);
            }
            pq_rm_rf(dir); pq_rm_rf(partial);
            ray_heap_gc();
            ray_mem_trace_t tr = {0};
            if (traced) ray_mem_trace_end(&tr);
            if (ok && tr.net_bytes != 0) {
                fprintf(stderr,"  shape %d, failure %lld: %lld bytes kept\n",shape,(long long)n,(long long)tr.net_bytes);
                ok = false;
            }
            TEST_ASSERT_TRUE(ok);
            if (!fired) break;
        }
        TEST_ASSERT_TRUE(ooms > 0);
        fprintf(stderr,"  shape %d: %lld failure positions, %lld answered oom\n",shape,(long long)n,(long long)ooms);
    }
    ray_release(types); ray_release(opts); ray_release(iopts);
    ray_pool_destroy();
    PASS();
}
#endif
static test_result_t test_pq_native_edges(void) {
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("I64",3),ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,3);
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    ray_t* t = ray_parquet_read(FIX "rle-runs.parquet",NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),24597);
    for (int i = 0; i < 24597; i++) {
        bool first = i%8199 < 4099;
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(t,0)))[i],first ? 7 : 9);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t,1)))[i],first ? 11 : 13);
        size_t len; const char* text = ray_str_vec_get(ray_table_get_col_idx(t,2),i,&len);
        TEST_ASSERT_EQ_I(len,first ? 24 : 0);
        if (first) TEST_ASSERT_TRUE(!memcmp(text,"a repeated pooled string",24));
    }
    ray_release(t);
    char dir[160], sym[200];
    for (int grouped = 0; grouped < 2; grouped++) {
        snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-rle-%d-%d",(int)getpid(),grouped);
        pq_set_symmode(grouped ? "grouped" : NULL);
        t = pq_splayed(FIX "rle-runs.parquet",dir,types);
        pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(t)); ray_release(t);
        snprintf(sym,sizeof(sym),"%s/.sym",dir);
        t = ray_read_splayed(dir,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        for (int i = 0; i < 24597; i++) {
            ray_t* text = ray_sym_vec_cell(ray_table_get_col_idx(t,2),i);
            TEST_ASSERT_EQ_I(ray_str_len(text),i%8199 < 4099 ? 24 : 0);
        }
        ray_release(t);
        const char* names[] = {"x","y","s"}; pq_remove_native(dir,names,3);
    }
    ray_release(types);
    int64_t empty_ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    types = ray_vec_from_raw(RAY_SYM,empty_ids,7);
    snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-empty-native-%d",(int)getpid());
    pq_set_symmode("grouped");   /* no row group: the grouped import's empty pass */
    t = pq_splayed(FIX "empty.parquet",dir,types);
    pq_set_symmode(NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(t->i64,0); ray_release(t);
    snprintf(sym,sizeof(sym),"%s/.sym",dir);
    t = ray_read_splayed(dir,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(ray_table_nrows(t),0); ray_release(t);
    const char* enames[] = {"x","name","flag","wide","day","ts","f"}; pq_remove_native(dir,enames,7);
    /* A corrupt worker must join the others and leave the final name absent,
     * and the import nothing behind (#1298). */
    char partial[200];
    for (int grouped = 0; grouped < 2; grouped++) {
        pq_set_symmode(grouped ? "grouped" : NULL);
        t = pq_splayed(FIX "projection.parquet",dir,types);
        pq_set_symmode(NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(t)); ray_release(t); TEST_ASSERT_TRUE(access(dir,F_OK) != 0);
        snprintf(partial,sizeof(partial),"%s.parquet-partial",dir);
        bool left = access(partial,F_OK) == 0;   /* nothing left (#1298) */
        pq_remove_native(partial,enames,7);
        TEST_ASSERT_FALSE(left);
    }
    /* Typed partition import uses the same native epoch/width contract. */
    snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-typed-parts-%d",(int)getpid());
    t = ray_parquet_parted_typed(FIX "flat-1-v2.parquet",dir,"hits",types);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_EQ_I(t->i64,18); ray_release(t);
    t = ray_read_parted(dir,"hits"); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t),18); ray_release(t);
    snprintf(sym,sizeof(sym),"%s/.sym",dir);
    for (int part = 0; part < 1; part++) {   /* the two small row groups are one partition */
        char leaf[200]; snprintf(leaf,sizeof(leaf),"%s/%d/hits",dir,part);
        t = ray_read_splayed(leaf,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_get_col_idx(t,1)->type,RAY_SYM);
        TEST_ASSERT_EQ_I(ray_str_len(ray_sym_vec_cell(ray_table_get_col_idx(t,1),1)),31);
        ray_release(t); pq_remove_native(leaf,enames,7);
        snprintf(leaf,sizeof(leaf),"%s/%d",dir,part); rmdir(leaf);
    }
    pq_remove_native(dir,NULL,0);
    ray_release(types); ray_pool_destroy();
    PASS();
}

static test_result_t test_pq_parted_symbols(void) {
    TEST_ASSERT_EQ_I(pq_pool(8), RAY_OK);
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("I64",3),ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,ids,3);
    char root[160],sym[200],leaf[200];
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-parted-symbols-%d",(int)getpid());
    /* rows 10001: no two of the row groups (5003 to 10001 rows) pack together */
    int64_t okeys[] = {ray_sym_intern("types",5),ray_sym_intern("rows",4)};
    ray_t* ovals = ray_list_new(2);
    ((ray_t**)ray_data(ovals))[0] = types; ((ray_t**)ray_data(ovals))[1] = ray_i64(10001);
    ovals->len = 2;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,okeys,2),ovals);
    ray_t* result = ray_parquet_parted_typed(FIX "row-groups.parquet",root,"hits",opts);
    ray_release(opts);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result)); TEST_ASSERT_EQ_I(result->i64,44009); ray_release(result);
    snprintf(sym,sizeof(sym),"%s/.sym",root);
    const int starts[] = {0,5003,15004,22005,27006,33007,39008,44009};
    const char* names[] = {"x","y","s"};
    /* Each group adds unique symbols concurrently. Reopen every partition
     * after the import domain was released, including late dictionary entries. */
    for (int p = 0; p < 7; p++) {
        snprintf(leaf,sizeof(leaf),"%s/%d/hits",root,p);
        ray_t* t = ray_read_splayed(leaf,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_nrows(t),starts[p+1]-starts[p]);
        ray_t* col = ray_table_get_col_idx(t,2);
        for (int i = starts[p]; i < starts[p+1]; i++) {
            char expected[64]; snprintf(expected,sizeof(expected),"long pooled string row %d",i);
            ray_t* s = ray_sym_vec_cell(col,i-starts[p]); TEST_ASSERT_TRUE(s != NULL);
            TEST_ASSERT_TRUE(!strcmp(ray_str_ptr(s),expected));
        }
        ray_release(t); pq_remove_native(leaf,names,3);
        snprintf(leaf,sizeof(leaf),"%s/%d",root,p); rmdir(leaf);
    }
    pq_remove_native(root,NULL,0); ray_pool_destroy(); PASS();
}
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void* pq_small_stack_worker(void* result) {
    pq_setup();
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("I64",3),ray_sym_intern("SYM",3)};
    int64_t key = ray_sym_intern("types",5);
    ray_t* values = ray_list_new(1);
    ((ray_t**)ray_data(values))[0] = ray_vec_from_raw(RAY_SYM,ids,3); values->len = 1;
    ray_t* options = ray_dict_new(ray_vec_from_raw(RAY_SYM,&key,1),values);
    const char* files[] = {FIX "unix.parquet",FIX "rle-runs.parquet",FIX "row-groups.parquet"};
    const int64_t counts[] = {2,24597,44009};
    bool ok = true;
    /* No pool: every dictionary/PLAIN page and batch is decoded on this
     * deliberately small thread stack, including the nested dictionary path. */
    for (int f = 0; f < 3 && ok; f++) {
        ray_t* t = ray_parquet_read(files[f],options);
        ok = t && !RAY_IS_ERR(t) && ray_table_nrows(t) == counts[f];
        if (ok) {
            ray_t* col = ray_table_get_col_idx(t,2);
            for (int64_t i = 0; i < counts[f] && ok; i++) {
                char expected[64];
                if (f == 0) snprintf(expected,sizeof(expected),"pooled string number %s",i ? "two" : "one");
                else if (f == 1) snprintf(expected,sizeof(expected),"%s",i%8199 < 4099 ? "a repeated pooled string" : "");
                else snprintf(expected,sizeof(expected),"long pooled string row %lld",(long long)i);
                ray_t* text = ray_sym_vec_cell(col,i);
                ok = text && !strcmp(ray_str_ptr(text),expected);
            }
        }
        if (t) ray_release(t);
    }
    ray_release(options); pq_teardown(); *(bool*)result = ok;
    return NULL;
}
#endif
/* Direct path: 7 uneven row groups merge into the whole-column zone; the
 * unclustered column with nulls keeps its zone (no converter HASH). */
static test_result_t test_pq_splayed_inline_indexes(void) {
    const char* names[] = {"x","y"};
    for (int run = 0; run < 4; run++) {
        int cores = run & 1 ? 4 : 1;
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        char dir[160]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-zones-%d-%d",(int)getpid(),run);
        pq_set_layout(run >= 2 ? "1" : NULL);
        ray_t* result = pq_splayed(FIX "zones.parquet",dir,NULL);
        pq_set_layout(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(result)); TEST_ASSERT_EQ_I(result->i64,200000); ray_release(result);
        ray_t* table = ray_read_splayed(dir,NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(table));
        ray_t* x = ray_table_get_col_idx(table,0);
        TEST_ASSERT_EQ_I(ray_index_kind(x),RAY_IDX_CHUNK_ZONE);
        ray_t* plain = ray_vec_from_raw(RAY_I32,ray_data(x),x->len);
        ray_t* want = ray_index_chunk_zone_compute(plain,16);
        TEST_ASSERT_TRUE(want && !RAY_IS_ERR(want));
        const ray_index_t* g = ray_index_payload(x->index);
        const ray_index_t* w = ray_index_payload(want);
        TEST_ASSERT_EQ_I(g->u.chunk_zone.n_chunks,4);
        TEST_ASSERT_EQ_I(memcmp(ray_data(g->u.chunk_zone.mins),ray_data(w->u.chunk_zone.mins),4*8),0);
        TEST_ASSERT_EQ_I(memcmp(ray_data(g->u.chunk_zone.maxs),ray_data(w->u.chunk_zone.maxs),4*8),0);
        TEST_ASSERT_EQ_I(memcmp(ray_data(g->u.chunk_zone.aggs),ray_data(w->u.chunk_zone.aggs),12*8),0);
        TEST_ASSERT_TRUE((g->u.chunk_zone.null_bits != NULL) == (w->u.chunk_zone.null_bits != NULL));
        if (w->u.chunk_zone.null_bits)
            TEST_ASSERT_EQ_I(memcmp(ray_data(g->u.chunk_zone.null_bits),ray_data(w->u.chunk_zone.null_bits),(size_t)((g->u.chunk_zone.n_chunks+7)/8)),0);
        ray_release(want); ray_release(plain);
        /* index policy: the converter persists no HASH of its own */
        { ray_col_meta_t m1; TEST_ASSERT_TRUE(ray_table_col_meta_idx(table,1,&m1));
          TEST_ASSERT_EQ_I(m1.index_kind,RAY_IDX_CHUNK_ZONE);
          TEST_ASSERT_EQ_I(ray_index_kind(ray_table_get_col_idx(table,1)),RAY_IDX_CHUNK_ZONE); }
        ray_release(table); pq_remove_native(dir,names,2);
        ray_pool_destroy();
    }
    PASS();
}

/* Smoke test: the parted Parquet conversion persists no HASH in any segment.
 * zones.parquet's row groups (30-40K rows) are below one chunk, so the auto
 * heuristic cannot fire here; the policy itself is pinned by
 * store/staged_bulk_no_hash, which exercises the save this route uses.  The
 * pin is still live: forcing an explicit hash onto each decoded batch in
 * pq_write_reader makes it fail ("column 1 segment 0"). */
static test_result_t test_pq_parted_no_segment_hash(void) {
    char root[1024];
    TEST_PATHF(root, "%s", ray_test_tmp("/tmp/rayforce-pq-nohash"));
    (void)ray_test_rm_rf(root);
    ray_pool_destroy(); TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_t* r = ray_parquet_parted_typed(FIX "zones.parquet", root, "t", NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r)); TEST_ASSERT_EQ_I(r->i64, 200000); ray_release(r);
    ray_t* t = ray_read_parted(root, "t");
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    int nparted = 0;
    for (int64_t c = 0; c < ray_table_ncols(t); c++) {
        ray_t* w = ray_table_get_col_idx(t, c);
        TEST_ASSERT_TRUE(w != NULL);
        if (!RAY_IS_PARTED(w->type)) continue;       /* the virtual partition-key column */
        nparted++;
        ray_t** segs = (ray_t**)ray_data(w);
        for (int64_t s = 0; s < w->len; s++)
            TEST_ASSERT_FMT(!segs[s] || ray_index_kind(segs[s]) != RAY_IDX_HASH,
                            "column %lld segment %lld", (long long)c, (long long)s);
    }
    TEST_ASSERT_TRUE(nparted >= 2);
    ray_release(t);
    ray_pool_destroy();
    (void)ray_test_rm_rf(root);
    PASS();
}

static test_result_t test_pq_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    ray_pool_destroy();
    pthread_attr_t attr; pthread_t worker; bool ok = false;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr),0);
    int rc = pthread_attr_setstacksize(&attr,256*1024);
    if (!rc) rc = pthread_create(&worker,&attr,pq_small_stack_worker,&ok);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc,0);
    TEST_ASSERT_EQ_I(pthread_join(worker,NULL),0);
    TEST_ASSERT_TRUE(ok);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}
#if defined(__linux__)
#include <signal.h>
#include <sys/resource.h>
/* A row group's chunk ends with a flush of the bytes its stream still
 * buffers (glibc writes whole blocks of a large write at once and keeps the
 * tail).  The file size limit here falls inside that tail of the first
 * chunk of x (rows 0-5002, the first task), so it is the flush that fails:
 * the import must report that chunk's failure, not a later write's, and
 * publish nothing. */
static test_result_t test_pq_chunk_flush_error(void) {
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t tids[] = {ray_sym_intern("I32",3),ray_sym_intern("I64",3),ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,tids,3);
    char dir[160]; snprintf(dir,sizeof(dir),"/tmp/rayforce-pq-flush-%d",(int)getpid());
    struct rlimit old, lim;
    TEST_ASSERT_EQ_I(getrlimit(RLIMIT_FSIZE,&old),0);
    lim = old; lim.rlim_cur = 32 + 5003*4 - 1;
    void (*prev)(int) = signal(SIGXFSZ,SIG_IGN);
    pq_set_layout(NULL);
    TEST_ASSERT_EQ_I(setrlimit(RLIMIT_FSIZE,&lim),0);
    ray_t* result = pq_splayed(FIX "row-groups.parquet",dir,types);
    setrlimit(RLIMIT_FSIZE,&old);
    signal(SIGXFSZ,prev);
    ray_release(types);
    bool failed = RAY_IS_ERR(result);
    const char* code = failed ? ray_err_code(result) : "";
    bool on_chunk = failed && code && strcmp(code,"parquet") == 0;   /* the flush, not a later write */
    if (failed) ray_error_free(result); else ray_release(result);
    struct stat st;
    bool published = stat(dir,&st) == 0;
    char staging[200]; snprintf(staging,sizeof(staging),"%s.parquet-partial",dir);
    const char* names[] = {"x","y","s"};
    pq_remove_native(dir,names,3); pq_remove_native(staging,names,3);
    ray_pool_destroy();
    TEST_ASSERT_TRUE(failed);
    TEST_ASSERT_FALSE(published);
    TEST_ASSERT_TRUE(on_chunk);
    PASS();
}
#endif

/* Rows for the grouped import: repeats inside and across row groups,
 * nulls, "" and strings past the inline bytes. */
static const char* pq_synth_mixed(int64_t r, char* buf, uint32_t* len) {
    if (r % 17 == 0) return NULL;
    if (r % 23 == 0) { *len = 0; return buf; }
    int n = snprintf(buf, 256, "v%lld-%s", (long long)((r * 7919) % 3001),
                     r % 3 ? "s" : "a longer tail past the inline bytes");
    *len = (uint32_t)n;
    return buf;
}
/* 48 strings of one length told apart by one byte: the first, the middle
 * or the last. */
static const char* pq_synth_alike(int64_t r, char* buf, uint32_t* len) {
    if (r % 29 == 0) return NULL;
    memcpy(buf, "abcdefghijklmnopqrstuvwxyz012345", 32);
    int v = (int)((r * 13) % 48), at = v < 16 ? 0 : v < 32 ? 16 : 31;
    buf[at] = (char)('A' + v % 16);
    *len = 32;
    return buf;
}
/* A unique 100-byte string a row. */
static const char* pq_synth_long(int64_t r, char* buf, uint32_t* len) {
    int n = snprintf(buf, 256, "%08lld", (long long)r);
    memset(buf + n, 'x', (size_t)(100 - n));
    *len = 100;
    return buf;
}
/* An import with RAY_CSV_TRACE set, its trace (stderr) kept in buf, which
 * ends with a NUL; buf is empty when stderr cannot be redirected. */
/* Two staged trees alike: the same names under each directory, every file
 * the same bytes (pq_same_file). */
static bool pq_same_tree(const char* a, const char* b) {
    DIR* da = opendir(a);
    if (!da) return !opendir(b) ? pq_same_file(a,b) : false;
    bool ok = true; int na = 0, nb = 0;
    struct dirent* e;
    while (ok && (e = readdir(da))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char x[1400], y[1400];
        snprintf(x,sizeof(x),"%s/%s",a,e->d_name); snprintf(y,sizeof(y),"%s/%s",b,e->d_name);
        ok = pq_same_tree(x,y); na++;
    }
    closedir(da);
    DIR* db = opendir(b);
    if (!db) return false;
    while ((e = readdir(db))) if (strcmp(e->d_name,".") && strcmp(e->d_name,"..")) nb++;
    closedir(db);
    return ok && na == nb;
}
/* A .parquet.parted import of src into root with the `rows` option and
 * types (NULL: the defaults); *msg the error's message, "" on success. */
static ray_t* pq_parted_rows(const char* src, const char* root, int64_t rows, ray_t* types,
                             char* msg, size_t cap) {
    int64_t keys[] = {ray_sym_intern("rows",4),ray_sym_intern("types",5)};
    ray_t* vals = ray_list_new(2);
    ((ray_t**)ray_data(vals))[0] = ray_i64(rows);
    if (types) { ray_retain(types); ((ray_t**)ray_data(vals))[1] = types; }
    vals->len = types ? 2 : 1;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,types ? 2 : 1),vals);
    pq_rm_rf(root);
    ray_t* r = ray_parquet_parted_typed(src,root,"t",opts);
    ray_release(opts);
    snprintf(msg,cap,"%s",r && RAY_IS_ERR(r) ? ray_error_msg() : "");
    return r;
}
/* The same import with the large row groups split into slices and as one
 * task each: the same result or error, and the same files, byte for byte. */
static bool pq_slices_alike(const char* src, int64_t rows, ray_t* types, int64_t* sliced) {
    /* one destination for both, so that the messages name the same paths;
     * the first import's tree is moved aside before the second */
    char a[160], b[160], part[200], ma[512], mb[512];
    snprintf(a,sizeof(a),"/tmp/rayforce-pq-slices-%d",(int)getpid());
    snprintf(b,sizeof(b),"/tmp/rayforce-pq-slices-%d-whole",(int)getpid());
    snprintf(part,sizeof(part),"%s.parquet-partial",a);
    pq_rm_rf(b); pq_rm_rf(part);
    ray_parquet_test_slices(false);
    ray_t* rb = pq_parted_rows(src,a,rows,types,mb,sizeof(mb));
    rename(a,b); pq_rm_rf(part);
    ray_parquet_test_slices(true);
    ray_t* ra = pq_parted_rows(src,a,rows,types,ma,sizeof(ma));
    *sliced = ray_parquet_test_sliced();
    bool ok = ra && rb && RAY_IS_ERR(ra) == RAY_IS_ERR(rb) && !strcmp(ma,mb) &&
              (RAY_IS_ERR(ra) || (ra->i64 == rb->i64 && pq_same_tree(a,b)));
    if (!ok) fprintf(stderr,"  slices differ: %s rows %lld: '%s' vs '%s'\n",src,(long long)rows,ma,mb);
    if (ra) { if (RAY_IS_ERR(ra)) ray_error_free(ra); else ray_release(ra); }
    if (rb) { if (RAY_IS_ERR(rb)) ray_error_free(rb); else ray_release(rb); }
    pq_rm_rf(a); pq_rm_rf(b); pq_rm_rf(part);
    return ok;
}
/* Each group's dictionary in its own order: of the 12000 rows in two
 * groups, column s's first group takes 60 strings forwards, its second 80
 * backwards, 20 of them new; column t the other way round. */
static const char* pq_synth_two_orders(int64_t r, char* buf, uint32_t* len) {
    int64_t k = r < 6000 ? r % 60 : 79 - r % 80;
    *len = (uint32_t)snprintf(buf, 256, "order-%02lld", (long long)k);
    return buf;
}
static const char* pq_synth_two_orders_t(int64_t r, char* buf, uint32_t* len) {
    int64_t k = r < 6000 ? 59 - r % 60 : r % 80;
    *len = (uint32_t)snprintf(buf, 256, "order-%02lld", (long long)k);
    return buf;
}
/* Several sliced groups: their dictionaries reach the symbol file in the
 * groups' order, and each partition's SYM header the symbol count, as
 * with one worker, whatever the workers' timing. */
static test_result_t test_pq_group_slices_order(void) {
    char path[160], a[160], b[160], part[200], msg[512];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-order-%d.parquet",(int)getpid());
    snprintf(a,sizeof(a),"/tmp/rayforce-pq-order-%d",(int)getpid());
    snprintf(b,sizeof(b),"/tmp/rayforce-pq-order-%d-one",(int)getpid());
    snprintf(part,sizeof(part),"%s.parquet-partial",a);
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("SYM",3)};
    ray_t* syms = ray_vec_from_raw(RAY_SYM,ids,3);
    pq_synth_dict = 6; pq_synth_t = pq_synth_two_orders_t;
    TEST_ASSERT_TRUE(pq_synth(path,12000,2,pq_synth_two_orders));
    pq_synth_dict = 0; pq_synth_t = NULL;
    pq_rm_rf(b); pq_rm_rf(part);
    ray_parquet_test_slices(true);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    ray_t* r = pq_parted_rows(path,a,500,syms,msg,sizeof(msg));
    TEST_ASSERT_FALSE(RAY_IS_ERR(r)); TEST_ASSERT_EQ_I(r->i64,12000); ray_release(r);
    TEST_ASSERT_EQ_I(ray_parquet_test_sliced(),0);
    TEST_ASSERT_EQ_I(rename(a,b),0);
    static const int workers[] = {4,8,16};
    bool same = true;
    for (size_t w = 0; same && w < sizeof(workers)/sizeof(*workers); w++) {
        TEST_ASSERT_EQ_I(pq_pool(workers[w]), RAY_OK);
        for (int k = 0; same && k < 8; k++) {
            ray_parquet_test_slices(true);
            r = pq_parted_rows(path,a,500,syms,msg,sizeof(msg));
            TEST_ASSERT_FALSE(RAY_IS_ERR(r)); TEST_ASSERT_EQ_I(r->i64,12000); ray_release(r);
            TEST_ASSERT_TRUE(ray_parquet_test_sliced() >= 2);
            same = pq_same_tree(a,b);
            if (!same) fprintf(stderr,"  symbol order differs at %d workers, run %d\n",workers[w],k);
            pq_rm_rf(a);
        }
    }
    pq_rm_rf(b); pq_rm_rf(part); unlink(path); ray_release(syms);
    ray_pool_destroy();
    TEST_ASSERT_TRUE(same);
    PASS();
}
/* One import of src into dest for test_pq_sym_order: kind 0 partitioned a
 * partition a row group, 1 several partitions a group, 2 splayed; with the
 * reproducible option when asked. */
static ray_t* pq_sym_order_import_opt(int kind, const char* src, const char* dest, ray_t* types, bool reproducible,
                                      bool strict, char* msg, size_t cap) {
    int64_t keys[4]; ray_t* vals = ray_list_new(4); int64_t n = 0;
    keys[n] = ray_sym_intern("types",5); ray_retain(types); ((ray_t**)ray_data(vals))[n++] = types;
    if (kind < 2) { keys[n] = ray_sym_intern("rows",4); ((ray_t**)ray_data(vals))[n++] = ray_i64(kind ? 2500 : 65536); }
    if (reproducible) { keys[n] = ray_sym_intern("reproducible",12); ((ray_t**)ray_data(vals))[n++] = ray_bool(true); }
    if (strict) { keys[n] = ray_sym_intern("strict",6); ((ray_t**)ray_data(vals))[n++] = ray_bool(true); }
    vals->len = n;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,n),vals);
    pq_rm_rf(dest);
    ray_t* r = kind < 2 ? ray_parquet_parted_typed(src,dest,"t",opts) : pq_splayed(src,dest,opts);
    ray_release(opts);
    snprintf(msg,cap,"%s",r && RAY_IS_ERR(r) ? ray_error_msg() : "");
    return r;
}
static ray_t* pq_sym_order_import(int kind, const char* src, const char* dest, ray_t* types, bool reproducible,
                                  char* msg, size_t cap) {
    return pq_sym_order_import_opt(kind,src,dest,types,reproducible,false,msg,cap);
}
/* An import of two symbol columns sharing the symbol file (pq_synth_dict:
 * those written as dictionaries, the others PLAIN), over row groups the
 * pool decodes at once, at 1 worker, then 20 times at 2, 4 and 16: every
 * tree the one-worker tree, byte for byte, partitioned (a partition a
 * group, and several a group) and splayed. */
static bool pq_sym_order_run(unsigned dict, bool reproducible) {
    char path[160], a[160], b[160], part[200], msg[512];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-symorder-%d.parquet",(int)getpid());
    snprintf(a,sizeof(a),"/tmp/rayforce-pq-symorder-%d",(int)getpid());
    snprintf(b,sizeof(b),"/tmp/rayforce-pq-symorder-%d-one",(int)getpid());
    snprintf(part,sizeof(part),"%s.parquet-partial",a);
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("SYM",3)};
    ray_t* syms = ray_vec_from_raw(RAY_SYM,ids,3);
    pq_synth_dict = dict;
    bool made = pq_synth(path,24000,4,pq_synth_mixed);
    pq_synth_dict = 0;
    static const int workers[] = {2,4,16};
    bool same = made;
    for (int kind = 0; same && kind < 3; kind++) {
        pq_rm_rf(b); pq_rm_rf(part);
        ray_t* r = pq_pool(1) == RAY_OK ? pq_sym_order_import(kind,path,a,syms,reproducible,msg,sizeof(msg)) : NULL;
        same = r && !RAY_IS_ERR(r) && r->i64 == 24000 && rename(a,b) == 0;
        if (!same) fprintf(stderr,"  import %d at 1 worker: %s\n",kind,msg);
        if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        for (size_t w = 0; same && w < sizeof(workers)/sizeof(*workers); w++) {
            same = pq_pool(workers[w]) == RAY_OK;
            for (int k = 0; same && k < 20; k++) {
                r = pq_sym_order_import(kind,path,a,syms,reproducible,msg,sizeof(msg));
                same = r && !RAY_IS_ERR(r) && r->i64 == 24000 && pq_same_tree(a,b);
                if (!same) fprintf(stderr,"  import %d differs at %d workers, run %d%s%s\n",kind,workers[w],k,*msg ? ": " : "",msg);
                if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
                pq_rm_rf(a);
            }
        }
    }
    pq_rm_rf(a); pq_rm_rf(b); pq_rm_rf(part); unlink(path); ray_release(syms);
    ray_pool_destroy();
    return same;
}
/* #1681: two symbol columns of dictionary chunks: the same files at any
 * worker count, without an option. */
static test_result_t test_pq_sym_order(void) {
    TEST_ASSERT_TRUE(pq_sym_order_run(6,false));   /* s and t dictionaries */
    PASS();
}
/* #1706: one of them PLAIN (s), the other a dictionary (t), with the
 * reproducible option: the same files at any worker count.  And under
 * strict: true, whose checks the seeding makes as the decoder does (the
 * rows' "" in s's PLAIN pages, t's dictionary entry ""), the import fails
 * with the words it fails with without the option. */
static test_result_t test_pq_sym_order_plain(void) {
    TEST_ASSERT_TRUE(pq_sym_order_run(4,true));
    char path[160], dest[160], m0[512], m1[512];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-symstrict-%d.parquet",(int)getpid());
    snprintf(dest,sizeof(dest),"/tmp/rayforce-pq-symstrict-%d",(int)getpid());
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("SYM",3)};
    ray_t* syms = ray_vec_from_raw(RAY_SYM,ids,3);
    pq_synth_dict = 4;
    bool made = pq_synth(path,24000,4,pq_synth_mixed);
    pq_synth_dict = 0;
    TEST_ASSERT_TRUE(made);
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    for (int kind = 0; kind < 3; kind++) {
        ray_t* r0 = pq_sym_order_import_opt(kind,path,dest,syms,false,true,m0,sizeof(m0));
        bool e0 = r0 && RAY_IS_ERR(r0);
        if (r0) { if (e0) ray_error_free(r0); else ray_release(r0); }
        char part[200]; snprintf(part,sizeof(part),"%s.parquet-partial",dest); pq_rm_rf(part);
        ray_t* r1 = pq_sym_order_import_opt(kind,path,dest,syms,true,true,m1,sizeof(m1));
        bool e1 = r1 && RAY_IS_ERR(r1);
        if (r1) { if (e1) ray_error_free(r1); else ray_release(r1); }
        pq_rm_rf(part); pq_rm_rf(dest);
        if (!e0 || !e1 || strcmp(m0,m1)) fprintf(stderr,"  strict import %d: '%s' vs '%s'\n",kind,m0,m1);
        TEST_ASSERT_TRUE(e0 && e1 && !strcmp(m0,m1));
    }
    unlink(path); ray_release(syms); ray_pool_destroy();
    PASS();
}
/* #1206: a row group of many partitions is written by several tasks, each a
 * slice of its rows, and the import is the one a task per group makes. */
static test_result_t test_pq_group_slices(void) {
    TEST_ASSERT_EQ_I(pq_pool(8), RAY_OK);
    static const char* files[] = {
        "flat-0-v1","flat-0-v2","flat-1-v1","flat-1-v2","flat-5-v1","flat-5-v2","flat-5raw-v1",
        "flat-5raw-v2","flat-7-v1","flat-7-v2","v2-uncompressed","legacy","no-statistics",
        "decimal-0-0","decimal-0-1","decimal-1-0","decimal-1-1","decimal-wide-0-0","decimal-wide-1-1",
        "decimal-round","uint64-0","uint64-1","uint64-bulk","uint64-edge-opt-1","uint64-max-nul-1",
        "rle-runs","parallel","row-groups","zones","sentinels","simd-sentinels","all-null",
        "bool","bool-rle-v1","bool-rle-v2","nested","indexed-v1","indexed-v2","indexed-null",
        "indexed-v1-bad","timestamp-range","unix","multichunk-dict","multichunk-plain",
        "empty-group","empty","projection","bloom","strict-good","unsupported-columns"};
    /* partitions of a few rows, within a page, and of several pages; the
     * large files only of several pages */
    static const int64_t rows[] = {7,100,1000,20000};
    int64_t total = 0, sliced;
    char src[200];
    for (size_t f = 0; f < sizeof(files)/sizeof(*files); f++)
        for (size_t k = 0; k < sizeof(rows)/sizeof(*rows); k++) {
            bool large = strstr(" uint64-bulk rle-runs parallel row-groups zones ",files[f]) != NULL;
            if (large ? rows[k] < 1000 : rows[k] > 1000) continue;
            snprintf(src,sizeof(src),FIX "%s.parquet",files[f]);
            TEST_ASSERT_TRUE(pq_slices_alike(src,rows[k],NULL,&sliced));
            total += sliced;
        }
    TEST_ASSERT_TRUE(total > 0);
    /* A damaged page in any slice, header or body: the import fails, or not,
     * as when one task reads the group, with the same message. */
    char path[160];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-slices-%d.parquet",(int)getpid());
    static const char* damaged[] = {"flat-1-v1","flat-0-v2","flat-5-v1"};
    for (size_t f = 0; f < sizeof(damaged)/sizeof(*damaged); f++) {
        snprintf(src,sizeof(src),FIX "%s.parquet",damaged[f]);
        FILE* in = fopen(src,"rb"); TEST_ASSERT_TRUE(in != NULL);
        uint8_t bytes[8192]; size_t n = fread(bytes,1,sizeof(bytes),in); fclose(in);
        TEST_ASSERT_TRUE(n > 12 && n < sizeof(bytes));
        uint32_t flen; memcpy(&flen,bytes+n-8,4);
        for (size_t at = 4; at + 8 + flen < n; at += 17) {
            bytes[at] ^= 0x5a;
            FILE* out = fopen(path,"wb"); TEST_ASSERT_TRUE(out != NULL);
            TEST_ASSERT_TRUE(fwrite(bytes,1,n,out) == n); fclose(out);
            bytes[at] ^= 0x5a;
            TEST_ASSERT_TRUE(pq_slices_alike(path,7,NULL,&sliced));
        }
    }
    /* One group of 5000 rows: symbols from a dictionary page (sliced, each
     * slice reading the page) or plain (one task: the intern order is the
     * rows'), with nulls. */
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("SYM",3)};
    ray_t* syms = ray_vec_from_raw(RAY_SYM,ids,3);
    pq_synth_dict = 6;
    TEST_ASSERT_TRUE(pq_synth(path,5000,1,pq_synth_mixed));
    TEST_ASSERT_TRUE(pq_slices_alike(path,700,syms,&sliced)); TEST_ASSERT_EQ_I(sliced,8);
    TEST_ASSERT_TRUE(pq_slices_alike(path,700,NULL,&sliced)); TEST_ASSERT_EQ_I(sliced,8);
    pq_synth_dict = 0;
    TEST_ASSERT_TRUE(pq_synth(path,5000,1,pq_synth_mixed));
    TEST_ASSERT_TRUE(pq_slices_alike(path,700,syms,&sliced)); TEST_ASSERT_EQ_I(sliced,0);
    TEST_ASSERT_TRUE(pq_slices_alike(path,700,NULL,&sliced));
    /* the slices' rows, read back: every row in its place */
    char root[160];
    snprintf(root,sizeof(root),"/tmp/rayforce-pq-slices-r-%d",(int)getpid());
    pq_synth_dict = 6;
    TEST_ASSERT_TRUE(pq_synth(path,5000,1,pq_synth_mixed));
    pq_synth_dict = 0;
    ray_parquet_test_slices(true);
    char msg[512];
    ray_t* r = pq_parted_rows(path,root,700,syms,msg,sizeof(msg));
    TEST_ASSERT_FALSE(RAY_IS_ERR(r)); TEST_ASSERT_EQ_I(r->i64,5000); ray_release(r);
    TEST_ASSERT_EQ_I(ray_parquet_test_sliced(),8);
    ray_t* t = ray_read_parted(root,"t"); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t),5000);
    ray_release(t);
    pq_rm_rf(root); unlink(path); ray_release(syms);
    ray_parquet_test_slices(true);
    ray_pool_destroy(); PASS();
}
static ray_t* pq_traced_import(const char* src, const char* dir, ray_t* types, char* buf, size_t cap) {
    char path[160]; snprintf(path, sizeof(path), "/tmp/rayforce-pq-trace-%d.txt", (int)getpid());
    buf[0] = 0;
    fflush(stderr);
    int saved = dup(2), fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    bool redirected = saved >= 0 && fd >= 0 && dup2(fd, 2) >= 0;
    if (fd >= 0) close(fd);
    pq_set_env("RAY_CSV_TRACE", "1");
    ray_t* res = pq_splayed(src, dir, types);
    pq_set_env("RAY_CSV_TRACE", NULL);
    fflush(stderr);
    if (redirected) dup2(saved, 2);
    if (saved >= 0) close(saved);
    FILE* f = redirected ? fopen(path, "rb") : NULL;
    size_t n = f ? fread(buf, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    unlink(path);
    return res;
}
/* The sum of a trace field (" key=value") over the trace's lines, and how
 * many lines have it. */
static double pq_trace_sum(const char* buf, const char* key, int* lines) {
    char pat[64]; snprintf(pat, sizeof(pat), " %s=", key);
    size_t pl = strlen(pat);
    double sum = 0; int n = 0;
    for (const char* p = buf; (p = strstr(p, pat)); p += pl) { sum += strtod(p + pl, NULL); n++; }
    if (lines) *lines = n;
    return sum;
}
/* Whether the trace's first line starting with `line` has `token` in it. */
static bool pq_trace_line_has(const char* buf, const char* line, const char* token) {
    const char* p = strstr(buf, line);
    if (!p) return false;
    const char* e = strchr(p, '\n');
    const char* q = strstr(p, token);
    return q && (!e || q < e);
}
/* A field of the trace's first line starting with `line` (" key=value"),
 * -1 when there is none. */
static double pq_trace_line_num(const char* buf, const char* line, const char* key) {
    const char* p = strstr(buf, line);
    if (!p) return -1;
    const char* e = strchr(p, '\n');
    char pat[64]; snprintf(pat, sizeof(pat), " %s=", key);
    const char* q = strstr(p, pat);
    return q && (!e || q < e) ? strtod(q + strlen(pat), NULL) : -1;
}
/* The entries of an import's symbol file (its header count). */
static int64_t pq_sym_count(const char* dir) {
    char path[200]; snprintf(path, sizeof(path), "%s/.sym", dir);
    FILE* f = fopen(path, "rb");
    uint8_t head[12];
    int64_t count = -1;
    if (f && fread(head, 1, 12, f) == 12) memcpy(&count, head + 4, 8);
    if (f) fclose(f);
    return count;
}

/* The grouped import of a 9-row-group file: every row's string, the same
 * vocabulary as the direct import's, and positions (the symbol file and the
 * column file byte for byte) that do not depend on the worker count, in
 * every order of new positions, over several hash groups and windows.  Its
 * trace: no collision on this data (a comparison that never matched would
 * still give every string a position, through the collision path), and
 * every record's writeback started by the window that wrote it (exactly
 * the records' bytes in the orders that write each window's records side
 * by side). */
static test_result_t test_pq_sym_grouped(void) {
    pq_sym_env_clear();
    char src[160]; snprintf(src, sizeof(src), "/tmp/rayforce-pq-synth-%d.parquet", (int)getpid());
    const int64_t rows = 20000;
    TEST_ASSERT_TRUE(pq_synth(src, rows, 9, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    const char* orders[] = {"rows","shards","freq","rowsflat"};
    char dir[160], ref[160], a[200], b[200];
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-sg-direct-%d", (int)getpid());
    pq_set_symmode("direct");
    ray_t* res = pq_splayed(src, dir, types);
    pq_set_symmode(NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
    TEST_ASSERT_TRUE(pq_synth_check(dir, rows, pq_synth_mixed));
    int64_t words = pq_sym_count(dir);
    TEST_ASSERT_TRUE(words > 1000);
    pq_remove_native(dir, names, 3);
    pq_set_env("RAY_PQ_SYM_GROUPS", "4");
    pq_set_env("RAY_PQ_SYM_WINDOW", "4096");   /* debug builds: several windows */
    for (int o = 0; o < 4; o++) {
        pq_set_env("RAY_PQ_SYM_ORDER", orders[o]);
        snprintf(ref, sizeof(ref), "/tmp/rayforce-pq-sg-%d-%d-1", (int)getpid(), o);
        for (int cores = 1; cores <= 8; cores *= 2) {
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-sg-%d-%d-%d", (int)getpid(), o, cores);
            pq_set_symmode("grouped"); pq_set_layout(cores == 2 ? "1" : NULL);
            res = pq_traced_import(src, dir, types, trace, cap);
            pq_set_symmode(NULL); pq_set_layout(NULL);
            TEST_ASSERT_FALSE(RAY_IS_ERR(res)); TEST_ASSERT_EQ_I(res->i64, rows); ray_release(res);
            TEST_ASSERT_TRUE(pq_synth_check(dir, rows, pq_synth_mixed));
            TEST_ASSERT_EQ_I(pq_sym_count(dir), words);   /* no string twice */
            int passes = 0;
            double windows = pq_trace_sum(trace, "windows", &passes);
            double recb = pq_trace_sum(trace, "rec_bytes", NULL), wbb = pq_trace_sum(trace, "wb_bytes", NULL);
            TEST_ASSERT_EQ_I(passes, 2);
            TEST_ASSERT_TRUE(windows > 2 * passes);
            TEST_ASSERT_TRUE(pq_trace_sum(trace, "collisions", NULL) == 0);
            TEST_ASSERT_TRUE(recb > 0);
            if (o == 0 || o == 3) TEST_ASSERT_TRUE(wbb == recb);
            else TEST_ASSERT_TRUE(wbb >= recb);
            if (cores > 1) {
                snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
                TEST_ASSERT_TRUE(pq_same_file(a, b));
                for (int c = 1; c < 3; c++) {
                    snprintf(a, sizeof(a), "%s/%s", ref, names[c]); snprintf(b, sizeof(b), "%s/%s", dir, names[c]);
                    TEST_ASSERT_TRUE(pq_same_file(a, b));
                }
                pq_remove_native(dir, names, 3);
            }
            ray_pool_destroy();
        }
        pq_remove_native(ref, names, 3);
    }
    pq_set_env("RAY_PQ_SYM_ORDER", NULL); pq_set_env("RAY_PQ_SYM_GROUPS", NULL);
    pq_set_env("RAY_PQ_SYM_WINDOW", NULL);
    ray_sys_free(trace);
    ray_release(types); unlink(src);
    PASS();
}

/* Hash collisions on purpose (a debug build keeps none of the hash's bits):
 * 48 strings of one length that differ only in their first, middle or last
 * byte all share a hash, and the dedupe arena is small enough to start
 * over inside a chunk.  Every candidate is then compared, most mismatch,
 * and each string still gets one position of its own, in every order, on
 * one worker and four; with some of the bits kept (the low ones, or the
 * top ones over several hash groups) the vocabulary is the
 * direct import's. */
static test_result_t test_pq_sym_grouped_collisions(void) {
#if !defined(DEBUG)
    SKIP("hash truncation is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], mix[160], dir[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-alike-%d.parquet", (int)getpid());
    snprintf(mix, sizeof(mix), "/tmp/rayforce-pq-mixed-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_synth(src, 3000, 5, pq_synth_alike));
    TEST_ASSERT_TRUE(pq_synth(mix, 6000, 4, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    const char* orders[] = {"rows","shards","freq","rowsflat"};
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-coll-%d", (int)getpid());
    ray_t* res = pq_splayed(mix, dir, types);   /* direct */
    TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
    int64_t words = pq_sym_count(dir);
    pq_remove_native(dir, names, 3);
    pq_set_env("RAY_PQ_SYM_ARENA", "200");
    /* one window (candidates of other tasks deferred, mismatches redone)
     * or a window a task (candidates compared with records read before) */
    for (int run = 0; run < 16; run++) {
            int o = run % 4, cores = run & 4 ? 4 : 1;
            pq_set_env("RAY_PQ_SYM_WINDOW", run >= 8 ? "64" : NULL);
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            pq_set_env("RAY_PQ_SYM_ORDER", orders[o]);
            pq_set_env("RAY_PQ_SYM_HASH_BITS", "0");
            pq_set_symmode("grouped");
            char trace[8192];
            res = pq_traced_import(src, dir, types, trace, sizeof(trace));
            TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
            TEST_ASSERT_TRUE(pq_synth_check(dir, 3000, pq_synth_alike));
            TEST_ASSERT_EQ_I(pq_sym_count(dir), 49);   /* "" and the 48 */
            /* the trace counts the collisions, and the writeback covers the
             * records they added */
            TEST_ASSERT_TRUE(pq_trace_sum(trace, "collisions", NULL) > 0);
            double recb = pq_trace_sum(trace, "rec_bytes", NULL), wbb = pq_trace_sum(trace, "wb_bytes", NULL);
            TEST_ASSERT_TRUE(o == 0 || o == 3 ? wbb == recb : wbb >= recb);
            /* the second column's pass takes nothing into its index: the
             * first's records are there, those its collisions added too */
            TEST_ASSERT_TRUE(pq_trace_sum(trace, "adopted", NULL) == 0);
            pq_remove_native(dir, names, 3);
            /* six low bits of the hash kept, or (a run in two) its two top
             * bits with four hash groups: collisions in every group, not only
             * the first */
            bool top = (run & 2) != 0;
            pq_set_env("RAY_PQ_SYM_HASH_BITS", top ? NULL : "6");
            pq_set_env("RAY_PQ_SYM_HASH_TOP", top ? "2" : NULL);
            pq_set_env("RAY_PQ_SYM_GROUPS", top ? "4" : NULL);
            res = pq_traced_import(mix, dir, types, trace, sizeof(trace));
            pq_set_env("RAY_PQ_SYM_HASH_TOP", NULL); pq_set_env("RAY_PQ_SYM_GROUPS", NULL);
            TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
            TEST_ASSERT_TRUE(pq_synth_check(dir, 6000, pq_synth_mixed));
            TEST_ASSERT_EQ_I(pq_sym_count(dir), words);
            if (top) TEST_ASSERT_TRUE(pq_trace_sum(trace, "collisions", NULL) > 0);
            TEST_ASSERT_TRUE(pq_trace_sum(trace, "adopted", NULL) == 0);
            pq_remove_native(dir, names, 3);
            ray_pool_destroy();
        }
    pq_set_symmode(NULL);
    pq_set_env("RAY_PQ_SYM_ORDER", NULL); pq_set_env("RAY_PQ_SYM_HASH_BITS", NULL);
    pq_set_env("RAY_PQ_SYM_ARENA", NULL); pq_set_env("RAY_PQ_SYM_WINDOW", NULL);
    ray_release(types); unlink(src); unlink(mix);
    PASS();
#endif
}

/* Strings as a column of addresses has them: half the rows a string of
 * their own, the rest drawn from a few heavy hitters and a long tail
 * (k uniform below m, m uniform in 1..4000), 20 to 119 bytes. */
static const char* pq_synth_zipf(int64_t r, char* buf, uint32_t* len) {
    uint64_t x = (uint64_t)r * UINT64_C(0x9E3779B97F4A7C15);
    x ^= x >> 29; x *= UINT64_C(0xBF58476D1CE4E5B9); x ^= x >> 32;
    uint64_t key = x & 1 ? (uint64_t)r : (x >> 1) % (1 + (x >> 40) % 4000);
    int n = snprintf(buf, 256, "%c%llu/", x & 1 ? 'u' : 'z', (unsigned long long)key);
    int want = 20 + (int)((key * 7919) % 100);
    if (n < want) { memset(buf + n, 'p', (size_t)(want - n)); n = want; }
    *len = (uint32_t)n;
    return buf;
}
/* The positions the grouped import gives a pass's new strings: under
 * "rows" first the strings a later row group meets again, then the others,
 * each part in first-occurrence order; under "rowsflat" all of them in
 * first-occurrence order.  On one worker and four, over several windows
 * (debug builds), the vocabulary the direct import's. */
static test_result_t test_pq_sym_grouped_layout(void) {
    pq_sym_env_clear();
    char src[160], dir[160], sym[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-zipf-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-layout-%d", (int)getpid());
    snprintf(sym, sizeof(sym), "%s/.sym", dir);
    const int64_t rows = 24000, groups = 12;
    TEST_ASSERT_TRUE(pq_synth(src, rows, groups, pq_synth_zipf));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    ray_t* res = pq_splayed(src, dir, types);   /* direct */
    TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
    int64_t words = pq_sym_count(dir);
    pq_remove_native(dir, names, 3);
    pq_set_env("RAY_PQ_SYM_WINDOW", "16384");
    for (int run = 0; run < 4; run++) {
        bool split = run < 2;
        TEST_ASSERT_EQ_I(pq_pool(run & 1 ? 4 : 1), RAY_OK);
        pq_set_env("RAY_PQ_SYM_ORDER", split ? "rows" : "rowsflat");
        pq_set_env("RAY_PQ_SYM_GROUPS", run & 1 ? "64" : NULL);   /* a group table over and over */
        pq_set_symmode("grouped");
        /* a dedupe arena of 100000 bytes a generation: past the 64 KB it
         * starts with, doubled no further than that */
        pq_set_env("RAY_PQ_SYM_ARENA", "100000");
        char trace[8192];
        res = pq_traced_import(src, dir, types, trace, sizeof(trace));
        pq_set_env("RAY_PQ_SYM_ARENA", NULL);
        pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
        TEST_ASSERT_TRUE(pq_synth_check(dir, rows, pq_synth_zipf));
        int gpasses = 0, workers = run & 1 ? 4 : 1;
        double arena = pq_trace_sum(trace, "arena_kb", &gpasses);
        if (arena > gpasses * workers * 98.0 || arena <= gpasses * 64.0) fprintf(stderr, "  layout %d: arenas %.0f KB in %d passes\n", run, arena, gpasses);
        TEST_ASSERT_TRUE(gpasses == 2 && arena > gpasses * 64.0 && arena <= gpasses * workers * 98.0);
        TEST_ASSERT_EQ_I(pq_sym_count(dir), words);
        /* the column of the first pass (the smaller chunks), the one whose
         * strings hold positions 1 to their count: their first row and
         * whether a later row group has them too, by position */
        ray_t* t = ray_read_splayed(dir, sym);
        TEST_ASSERT_FALSE(!t || RAY_IS_ERR(t));
        int64_t* first = (int64_t*)ray_sys_alloc((size_t)words * sizeof(int64_t));
        uint8_t* again = (uint8_t*)ray_sys_alloc((size_t)words);
        TEST_ASSERT_TRUE(first && again);
        int64_t met = 0, others = 0, passes = 0;
        bool order = true, parted = true;
        for (int c = 1; c < 3; c++) {
            ray_t* s = ray_table_get_col_idx(t, c);
            int64_t distinct = 0, run1 = 0;
            for (int64_t p = 0; p < words; p++) { first[p] = -1; again[p] = 0; }
            for (int64_t r = 0; r < rows; r++) {
                int64_t p = ray_read_sym(ray_data(s), r, RAY_SYM, s->attrs);
                if (p <= 0 || p >= words) continue;
                if (first[p] < 0) { first[p] = r; distinct++; }
                else if (first[p] * groups / rows != r * groups / rows) again[p] = 1;
            }
            while (run1 + 1 < words && first[run1 + 1] >= 0) run1++;
            if (run1 != distinct) continue;
            passes++;
            int64_t last[2] = {-1, -1};
            for (int64_t p = 1; p <= run1; p++) {
                int a = split ? again[p] : 0;
                if (first[p] < last[a]) order = false;
                last[a] = first[p];
                if (again[p]) met++; else others++;
                if (split && again[p] && others) parted = false;
            }
        }
        ray_sys_free(first); ray_sys_free(again);
        ray_release(t);
        TEST_ASSERT_EQ_I(passes, 1);
        TEST_ASSERT_TRUE(met > 100 && others > 100);
        TEST_ASSERT_TRUE(order);
        TEST_ASSERT_TRUE(parted);
        pq_remove_native(dir, names, 3);
        ray_pool_destroy();
    }
    pq_set_env("RAY_PQ_SYM_ORDER", NULL); pq_set_env("RAY_PQ_SYM_WINDOW", NULL);
    pq_set_env("RAY_PQ_SYM_GROUPS", NULL);
    ray_release(types); unlink(src);
    PASS();
}

/* A low-cardinality column (40 strings, nulls, dictionary-encoded) and a
 * high-cardinality one: a string of its own a row but every fifth, which
 * is one of the other column's, or (sparse) one in twenty rows, 34 bytes
 * of its own, the rest null: fewer bytes than the other column's, so it
 * comes first by size. */
static const char* pq_synth_lowcard(int64_t r, char* buf, uint32_t* len) {
    if (r % 31 == 0) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "c%02lld", (long long)((r * 7) % 40));
    return buf;
}
static const char* pq_synth_highcard(int64_t r, char* buf, uint32_t* len) {
    if (r % 5 == 0) return pq_synth_lowcard(r + 1, buf, len);
    *len = (uint32_t)snprintf(buf, 256, "u%06lld-high", (long long)r);
    return buf;
}
static const char* pq_synth_sparse(int64_t r, char* buf, uint32_t* len) {
    if (r % 20) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "sparse-%06lld-and-twenty-bytes", (long long)r);
    return buf;
}
/* Grouped or direct, column by column: with symbol text past a quarter of
 * the memory the decision assumes (RAY_PQ_SYM_RAM, debug builds) the
 * low-cardinality column still goes direct, decoded once, ahead of the
 * grouped one (the sparse one included, smaller as it is), which takes its
 * strings into its index: every row's string and the direct import's
 * vocabulary (none twice), on one worker and four the same files (the
 * direct pass's dictionaries seeded in row-group order); the trace
 * tells which column went which way.  Forced grouped, both columns are. */
static test_result_t test_pq_sym_mixed_modes(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-mixmode-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-mixmode-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pq-mixmode-%d-ref", (int)getpid());
    int64_t rows = 20000;
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    int bad = 0;
    for (int v = 0; v < 2; v++) {
        pq_synth_t = v ? pq_synth_sparse : pq_synth_highcard; pq_synth_dict = 1u << 1;
        /* the sparse variant twice the rows in half the row groups: its text
         * past a quarter of memory with s's bound in a sixty-fourth */
        rows = v ? 40000 : 20000;
        bool made = pq_synth(src, rows, v ? 2 : 4, pq_synth_lowcard);
        TEST_ASSERT_TRUE(made);
        TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
        pq_set_symmode("direct");
        ray_t* res = pq_traced_import(src, dir, types, trace, cap);
        pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        TEST_ASSERT_TRUE(pq_synth_check(dir, rows, pq_synth_lowcard));
        int64_t words = pq_sym_count(dir);
        pq_remove_native(dir, names, 3);
        /* the sparse column first by size */
        if (v && !(strstr(trace, "parquet symcol: col=t ") < strstr(trace, "parquet symcol: col=s "))) bad++;
        /* the memory the decision assumes: s's bound just within its
         * sixty-fourth, the symbol text past its quarter, t's bound past
         * its sixty-fourth (the footer's bounds, from the trace) */
        double bs = pq_trace_line_num(trace, "parquet symcol: col=s ", "vocab_bytes");
        double bt = pq_trace_line_num(trace, "parquet symcol: col=t ", "vocab_bytes");
        double text = pq_trace_line_num(trace, "parquet symcol: col=s ", "text_bytes") +
                      pq_trace_line_num(trace, "parquet symcol: col=t ", "text_bytes");
        int64_t sram = (int64_t)bs * 64;
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
        if (bs <= 0 || sram / 4 >= text || bt <= sram / 64) {
            fprintf(stderr, "  %d: no memory size mixes them: s %.0f, t %.0f, text %.0f\n", v, bs, bt, text);
            bad++;
        }
        for (int run = 0; run < 4; run++) {
            /* one worker's files kept for four workers' and for one worker's
             * row groups last to first (a debug knob) */
            const char* out = run ? dir : ref;
            TEST_ASSERT_EQ_I(pq_pool(run == 1 ? 4 : 1), RAY_OK);
            pq_set_env("RAY_PQ_SYM_RAM", ramv);
            pq_set_symmode(run == 3 ? "grouped" : NULL);
            if (run == 2) pq_set_env("RAY_PQ_DIRECT_REVERSE", "1");
            res = pq_traced_import(src, out, types, trace, cap);
            pq_sym_env_clear();
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  %d/%d: import failed: %s\n", v, run, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                char partial[200]; snprintf(partial, sizeof(partial), "%s.parquet-partial", out);
                pq_remove_native(partial, names, 3);
                bad++; continue;
            }
            ray_release(res);
            if (!pq_synth_check(out, rows, pq_synth_lowcard)) { fprintf(stderr, "  %d/%d: rows differ\n", v, run); bad++; }
            if (pq_sym_count(out) != words) { fprintf(stderr, "  %d/%d: %lld symbols, direct %lld\n", v, run, (long long)pq_sym_count(out), (long long)words); bad++; }
            bool s_direct = pq_trace_line_has(trace, "parquet symcol: col=s ", " mode=direct");
            bool t_grouped = pq_trace_line_has(trace, "parquet symcol: col=t ", " mode=grouped");
            int passes = 0;
            double adopted = pq_trace_sum(trace, "adopted", &passes);
            fprintf(stderr, "  %d/%d: s %s, t %s, grouped passes %d, adopted %.0f\n", v, run, s_direct ? "direct" : "grouped",
                    t_grouped ? "grouped" : "direct", passes, adopted);
            /* forced: the second pass adopts nothing, the first's records in its
             * index already */
            if (run < 3 ? !s_direct || !t_grouped || passes != 1 || adopted != 40 : s_direct || !t_grouped || passes != 2 || adopted != 0) bad++;
            /* the direct passes' shard tables freed at the first reservation:
             * none through the grouped passes */
            double tabs = pq_trace_sum(trace, "imp_index_kb", NULL);
            if (tabs != 0) { fprintf(stderr, "  %d/%d: the import dictionary's shard tables kept, %.0f KB\n", v, run, tabs); bad++; }
            if (run == 1 || run == 2) {
                /* the direct pass's positions too: s's dictionaries seeded
                 * in row-group order */
                char a[220], b[220];
                bool same = true;
                snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
                if (!pq_same_file(a, b)) same = false;
                for (int c = 1; c < 3; c++) {
                    snprintf(a, sizeof(a), "%s/%s", ref, names[c]); snprintf(b, sizeof(b), "%s/%s", dir, names[c]);
                    if (!pq_same_file(a, b)) same = false;
                }
                if (!same) { fprintf(stderr, "  %d/%d: files differ from one worker's\n", v, run); bad++; }
                if (run == 2) pq_remove_native(ref, names, 3);
            }
            if (run) pq_remove_native(dir, names, 3);
        }
        unlink(src);
    }
    pq_synth_t = NULL; pq_synth_dict = 0;
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}

/* The grouped import failing: out of memory in each of its steps (a debug
 * build injects it), its record writes failing, cancelled in the middle,
 * and the symbol file unable to grow (the file size limit; the direct
 * import too).  Each reports its error and publishes nothing. */
static test_result_t test_pq_sym_grouped_failures(void) {
    pq_sym_env_clear();
    char src[160], big[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-fail-%d.parquet", (int)getpid());
    snprintf(big, sizeof(big), "/tmp/rayforce-pq-fail-big-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-fail-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_synth(src, 20000, 9, pq_synth_mixed));
    TEST_ASSERT_TRUE(pq_synth(big, 20000, 4, pq_synth_long));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
#if defined(DEBUG)
    const char* steps[] = {"r1","p2","load","reload","r2","write","settle","cancel"};
    for (int i = 0; i < 8; i++) {
        pq_set_symmode("grouped");
        pq_set_env("RAY_PQ_SYM_INJECT", steps[i]);
        pq_set_env("RAY_PQ_SYM_WINDOW", "4096");   /* a window a row group: "reload" fails one */
        ray_t* res = pq_splayed(src, dir, types);
        pq_set_env("RAY_PQ_SYM_INJECT", NULL); pq_set_env("RAY_PQ_SYM_WINDOW", NULL); pq_set_symmode(NULL);
        bool failed = res && RAY_IS_ERR(res);
        bool cancel = failed && !strcmp(ray_err_code(res), "cancel");
        if (res) { if (failed) ray_error_free(res); else ray_release(res); }
        ray_clear_interrupt();
        TEST_ASSERT_TRUE(failed);
        TEST_ASSERT_TRUE(cancel == (i == 7));
        TEST_ASSERT_TRUE(access(dir, F_OK) != 0);
        pq_remove_native(partial, names, 3);
    }
#endif
#if defined(__linux__)
    /* 2 MB of records; the column files are 80 KB */
    for (int grouped = 0; grouped < 2; grouped++) {
        struct rlimit old, lim;
        TEST_ASSERT_EQ_I(getrlimit(RLIMIT_FSIZE, &old), 0);
        lim = old; lim.rlim_cur = 1536 << 10;
        void (*prev)(int) = signal(SIGXFSZ, SIG_IGN);
        pq_set_symmode(grouped ? "grouped" : "direct");
        TEST_ASSERT_EQ_I(setrlimit(RLIMIT_FSIZE, &lim), 0);
        ray_t* res = pq_splayed(big, dir, types);
        setrlimit(RLIMIT_FSIZE, &old);
        signal(SIGXFSZ, prev);
        pq_set_symmode(NULL);
        bool failed = res && RAY_IS_ERR(res);
        if (res) { if (failed) ray_error_free(res); else ray_release(res); }
        TEST_ASSERT_TRUE(failed);
        TEST_ASSERT_TRUE(access(dir, F_OK) != 0);
        pq_remove_native(partial, names, 3);
    }
#endif
    ray_pool_destroy();
    ray_release(types); unlink(src); unlink(big);
    PASS();
}

/* 40009 distinct strings, each row's own up to it: a dictionary page's
 * strings are new to the symbol file past the seed lookup's parallel bound */
static const char* pq_synth_wide(int64_t r, char* buf, uint32_t* len) {
    *len = (uint32_t)snprintf(buf, 256, "w%lld", (long long)((r * 7919) % 40009));
    return buf;
}

/* An import cancelled at each of its dispatches (#2210): by a cancel
 * request, or by the pool's flag alone, which skips the dispatch's tasks
 * without the request.  The grouped symbol import decodes and settles in
 * dispatches, and its passes after them read what the tasks wrote.  Each
 * import either reports cancel and publishes nothing, or gives the file's
 * rows exactly; the direct import, and a file whose symbol columns have
 * dictionary pages (seeded across the pool), as well: one of few strings,
 * and one of many, whose new strings the seed looks up by a dispatch. */
static test_result_t test_pq_cancel_dispatch(void) {
#if defined(DEBUG)
    pq_sym_env_clear();
    char src[3][160], dir[160], partial[200];
    snprintf(src[0], sizeof(src[0]), "/tmp/rayforce-pq-cancel-%d.parquet", (int)getpid());
    snprintf(src[1], sizeof(src[1]), "/tmp/rayforce-pq-cancel-dict-%d.parquet", (int)getpid());
    snprintf(src[2], sizeof(src[2]), "/tmp/rayforce-pq-cancel-wide-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-cancel-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_synth(src[0], 20000, 9, pq_synth_mixed));
    pq_synth_dict = 6;   /* s and t dictionary-encoded: the direct import seeds their pages */
    bool made = pq_synth(src[1], 20000, 9, pq_synth_mixed);
    pq_synth_dict = 0;
    made = made && pq_synth(src[2], 34000, 2, pq_synth_wide);
    TEST_ASSERT_TRUE(made);
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    /* the wide file's PLAIN pages are seeded under the reproducible option */
    int64_t okeys[] = {ray_sym_intern("types",5), ray_sym_intern("reproducible",12)};
    ray_t* ovals = ray_list_new(2);
    ray_retain(types);
    ((ray_t**)ray_data(ovals))[0] = types;
    ((ray_t**)ray_data(ovals))[1] = ray_bool(true);
    ovals->len = 2;
    ray_t* ropts = ray_dict_new(ray_vec_from_raw(RAY_SYM, okeys, 2), ovals);
    const char* names[] = {"x","s","t"};
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    ray_heap_test_scribble(true);
    int cancelled = 0;
    for (int f = 0; f < 3; f++)
        for (int grouped = 0; grouped < 2; grouped++)
            for (int mode = 0; mode < 2; mode++)
                for (uint32_t k = 1; k <= 32; k++) {
                    pq_set_symmode(grouped ? "grouped" : "direct");
                    uint64_t skips = ray_pool_skips(ray_pool_get());
                    ray_pool_test_cancel_at(k, mode == 1);
                    ray_t* res = pq_splayed(src[f], dir, f == 2 ? ropts : types);
                    ray_pool_test_cancel_at(0, false);
                    ray_clear_interrupt();
                    pq_set_symmode(NULL);
                    TEST_ASSERT_NOT_NULL(res);
                    if (RAY_IS_ERR(res)) {
                        bool is_cancel = !strcmp(ray_err_code(res), "cancel");
                        ray_error_free(res);
                        pq_remove_native(partial, names, 3);
                        TEST_ASSERT_FMT(is_cancel, "file %d, grouped %d, mode %d, cancel at dispatch %u: an error other than cancel", f, grouped, mode, k);
                        TEST_ASSERT_FMT(access(dir, F_OK) != 0, "file %d, grouped %d, mode %d, cancel at dispatch %u: published", f, grouped, mode, k);
                        cancelled++;
                        continue;
                    }
                    ray_release(res);
                    bool ok = f == 2 ? pq_synth_check(dir, 34000, pq_synth_wide)
                                     : pq_synth_check(dir, 20000, pq_synth_mixed);
                    pq_remove_native(dir, names, 3);
                    TEST_ASSERT_FMT(ok, "file %d, grouped %d, mode %d, cancel at dispatch %u: not the file's rows", f, grouped, mode, k);
                    /* no task skipped: the import made fewer than k dispatches */
                    if (!ray_pool_skipped(ray_pool_get(), skips)) break;
                }
    ray_heap_test_scribble(false);
    TEST_ASSERT_TRUE(cancelled > 0);
    ray_pool_destroy();
    ray_release(ropts); ray_release(types); unlink(src[0]); unlink(src[1]); unlink(src[2]);
    PASS();
#else
    SKIP("the cancel hook is in debug builds");
#endif
}
/* a failed assertion leaves the cancel hook and the scribble armed */
static void pq_cancel_teardown(void) { ray_test_hooks_off(); pq_teardown(); }

/* Training visits only the first encoding chunk, including when its end
 * falls inside a large group or after several small groups. The remaining
 * full-group conversion keeps its strict reader path. Compare the numeric
 * file with the same codec's forced-file route, not merely loaded rows. */
static test_result_t test_pq_train_prefix(void) {
    pq_sym_env_clear();
    const struct { int64_t rows, groups; int cores; } cases[] = {
        {200000,1,1}, {200000,9,4}, {131072,4,1}, {32767,1,4}
    };
    int64_t tids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM,tids,3);
    int64_t keys[] = {ray_sym_intern("types",5),ray_sym_intern("compress",8),ray_sym_intern("rows",4)};
    ray_t* values = ray_list_new(3);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_bool(true);
    /* A reachable non-chunk-sized batch exercises the cached last-batch cap. */
    ((ray_t**)ray_data(values))[2] = ray_i64(50000);
    values->len = 3;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM,keys,3),values);
    size_t trace_cap = (size_t)1 << 16;
    char* trace = ray_sys_alloc(trace_cap);
    TEST_ASSERT_TRUE(trace != NULL);
    const char* names[] = {"x","s","t"};
    int bad = 0;
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        char src[160], dir[2][180], partial[220], a[220], b[220];
        snprintf(src,sizeof(src),"/tmp/rayforce-pq-prefix-%d-%zu.parquet",(int)getpid(),i);
        for (int k = 0; k < 2; k++)
            snprintf(dir[k],sizeof(dir[k]),"/tmp/rayforce-pq-prefix-%d-%zu-%d",(int)getpid(),i,k);
        if (!pq_synth(src,cases[i].rows,cases[i].groups,pq_synth_mixed)) { bad++; continue; }
        TEST_ASSERT_EQ_I(pq_pool(cases[i].cores),RAY_OK);
        for (int k = 0; k < 2; k++) {
            pq_sym_env_clear();
            pq_set_env("RAY_PQ_STAGE",k ? "file" : NULL);
            ray_t* res = pq_traced_import(src,dir[k],opts,trace,trace_cap);
            pq_sym_env_clear();
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr,"  prefix %zu/%d: import failed: %s\n",i,k,res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                bad++;
            } else {
                ray_release(res);
                int lines = 0;
                double rows = pq_trace_sum(trace,"train_rows",&lines);
                double bytes = pq_trace_sum(trace,"train_buf_bytes",NULL);
                int64_t want = cases[i].rows < RAY_ENC_CHUNK ? cases[i].rows : RAY_ENC_CHUNK;
                if (lines != (k ? 0 : 1) || rows != (k ? 0 : (double)want) ||
                    bytes != (k ? 0 : (double)((size_t)want*sizeof(int32_t)))) {
                    fprintf(stderr,"  prefix %zu/%d: lines=%d rows=%.0f requested bytes=%.0f\n",i,k,lines,rows,bytes);
                    bad++;
                }
                if (!pq_synth_check(dir[k],cases[i].rows,pq_synth_mixed)) bad++;
            }
        }
        snprintf(a,sizeof(a),"%s/x",dir[0]); snprintf(b,sizeof(b),"%s/x",dir[1]);
        if (!pq_same_file(a,b)) bad++;
        for (int k = 0; k < 2; k++) {
            pq_remove_native(dir[k],names,3);
            snprintf(partial,sizeof(partial),"%.179s.parquet-partial",dir[k]);
            pq_remove_native(partial,names,3);
        }
        unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(trace); ray_release(opts);
    TEST_ASSERT_EQ_I(bad,0);
    PASS();
}

/* A cancel during a numeric column's row group stops its chunks: cancelled
 * (a debug build injects it) after the first of the row group's four chunks
 * is encoded, or before the task puts the chunks it encoded, the import
 * encodes and puts no chunk after it (a debug build fails one that is),
 * reports the cancel and publishes nothing. */
static test_result_t test_pq_chunked_cancel(void) {
#if !defined(DEBUG)
    SKIP("debug builds inject the cancel");
#else
    pq_sym_env_clear();
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-chcancel-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-chcancel-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_synth(src, 200000, 1, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    int64_t keys[2] = {ray_sym_intern("types",5), ray_sym_intern("compress",8)};
    ray_t* values = ray_list_new(2);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_bool(true);   /* generation 2: x chunked */
    values->len = 2;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM, keys, 2), values);
    const char* names[] = {"x","s","t"};
    const char* steps[] = {"train","chunk","flush"};
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);   /* the tasks one by one, in order */
    for (int i = 0; i < 3; i++) {
        pq_set_env("RAY_PQ_PASS_COLS", "1");   /* x's pass holds no other task to cancel */
        pq_set_env("RAY_PQ_SYM_INJECT", steps[i]);
        ray_t* res = pq_splayed(src, dir, opts);
        pq_set_env("RAY_PQ_SYM_INJECT", NULL); pq_set_env("RAY_PQ_PASS_COLS", NULL);
        bool failed = res && RAY_IS_ERR(res);
        char code[32] = "";
        if (failed) snprintf(code, sizeof(code), "%s", ray_err_code(res));
        if (res) { if (failed) ray_error_free(res); else ray_release(res); }
        ray_clear_interrupt();
        pq_remove_native(partial, names, 3);
        TEST_ASSERT_TRUE(failed);
        TEST_ASSERT_STR_EQ(code, "cancel");
        TEST_ASSERT_TRUE(access(dir, F_OK) != 0);
    }
    ray_pool_destroy();
    ray_release(opts); unlink(src);
    PASS();
#endif
}

/* One row group of six rows of a required BYTE_ARRAY column s, every row
 * the first entry of a stored (uncompressed) dictionary page of two entries
 * whose header declares `declared` decoded bytes and `count` entries. */
static bool pq_dict_file(const char* path, int64_t declared, int64_t count) {
    pq_buf f = {0}, dict = {0}, data = {0};
    const char* entries[] = {"first", "second-entry-longer"};
    for (int k = 0; k < 2; k++) {
        uint32_t l = (uint32_t)strlen(entries[k]);
        pb_bytes(&dict, &l, 4); pb_bytes(&dict, entries[k], l);
    }
    const int64_t rows = 6;
    pb_byte(&data, 1); pb_var(&data, (uint64_t)rows << 1); pb_byte(&data, 0);   /* width 1, a run of id 0 */
    pb_bytes(&f, "PAR1", 4);
    int64_t start = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 2); pb_i(&f, &last, 2, PB_I32, declared); pb_i(&f, &last, 3, PB_I32, (int64_t)dict.n);
    pb_field(&f, &last, 7, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 1, PB_I32, count); pb_i(&f, &l, 2, PB_I32, 0); pb_byte(&f, 0); }
    pb_byte(&f, 0);
    pb_bytes(&f, dict.p, dict.n);
    int64_t data_off = (int64_t)f.n;
    last = 0;
    pb_i(&f, &last, 1, PB_I32, 0); pb_i(&f, &last, 2, PB_I32, (int64_t)data.n); pb_i(&f, &last, 3, PB_I32, (int64_t)data.n);
    pb_field(&f, &last, 5, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 1, PB_I32, rows); pb_i(&f, &l, 2, PB_I32, 8); pb_i(&f, &l, 3, PB_I32, 3); pb_i(&f, &l, 4, PB_I32, 3); pb_byte(&f, 0); }
    pb_byte(&f, 0);
    pb_bytes(&f, data.p, data.n);
    int64_t chunk = (int64_t)f.n - start, footer = (int64_t)f.n;
    last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "s", 1); pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    {
        int l = 0;
        pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
        int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, start);
        pb_field(&f, &lc, 3, PB_STRUCT);
        int lm = 0;
        pb_i(&f, &lm, 1, PB_I32, 6);
        pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 3, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); pb_zz(&f, 8);
        pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "s", 1);
        pb_i(&f, &lm, 4, PB_I32, 0);
        pb_i(&f, &lm, 5, PB_I64, rows);
        pb_i(&f, &lm, 6, PB_I64, chunk);
        pb_i(&f, &lm, 7, PB_I64, chunk);
        pb_i(&f, &lm, 9, PB_I64, data_off);
        pb_i(&f, &lm, 11, PB_I64, start);
        pb_byte(&f, 0);   /* meta */
        pb_byte(&f, 0);   /* column chunk */
        pb_i(&f, &l, 2, PB_I64, chunk);
        pb_i(&f, &l, 3, PB_I64, rows);
        pb_byte(&f, 0);
    }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad && !dict.bad && !data.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p); ray_sys_free(dict.p); ray_sys_free(data.p);
    return ok;
}
/* A stored dictionary page must decode to exactly the bytes it stores: a
 * header that declares fewer (here just the first entry's, with a count of
 * one, which would parse) or many more (up to the 64 MiB page limit, far
 * past the file) is an invalid page, for the read and for the direct and
 * grouped imports alike; the honest page reads. */
static test_result_t test_pq_dict_page_size(void) {
    pq_sym_env_clear();
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-dictsize-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-dictsize-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    int64_t tid = ray_sym_intern("SYM", 3);
    ray_t* types = ray_vec_from_raw(RAY_SYM, &tid, 1);
    const char* names[] = {"s"};
    const int64_t declared[3] = {4 + 5, (INT64_C(64) << 20) - 1, 4 + 5 + 4 + 19};
    const int64_t counts[3] = {1, 2, 2};
    for (int c = 0; c < 3; c++) {
        bool honest = c == 2;
        TEST_ASSERT_TRUE(pq_dict_file(src, declared[c], counts[c]));
        ray_t* t = ray_parquet_read(src, NULL);
        TEST_ASSERT_TRUE(t != NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(t) != honest);
        if (honest) {
            size_t len; const char* text = ray_str_vec_get(ray_table_get_col_idx(t, 0), 5, &len);
            TEST_ASSERT_TRUE(len == 5 && !memcmp(text, "first", 5));
        }
        if (RAY_IS_ERR(t)) ray_error_free(t); else ray_release(t);
        for (int grouped = 0; grouped < 2; grouped++) {
            pq_set_symmode(grouped ? "grouped" : "direct");
            t = pq_splayed(src, dir, types);
            pq_set_symmode(NULL);
            TEST_ASSERT_TRUE(t != NULL);
            TEST_ASSERT_TRUE(RAY_IS_ERR(t) != honest);
            if (RAY_IS_ERR(t)) ray_error_free(t); else ray_release(t);
            TEST_ASSERT_TRUE((access(dir, F_OK) == 0) == honest);
            pq_remove_native(dir, names, 1); pq_remove_native(partial, names, 1);
        }
    }
    ray_release(types); unlink(src);
    PASS();
}
/* Imports keep no memory after they end: the per-worker buffers the tasks
 * share (pages, dictionaries, symbol scratch) and each pass's state are
 * freed, direct and grouped.  One worker, so the calling thread's heap holds
 * it all; eight imports, the bytes allocated after the second and the last. */
static test_result_t test_pq_import_no_growth(void) {
    pq_sym_env_clear();
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("I64",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","y","s"};
    for (int grouped = 0; grouped < 2; grouped++) {
        size_t base = 0;
        for (int i = 0; i < 8; i++) {
            char dir[160]; snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-growth-%d-%d-%d", (int)getpid(), grouped, i);
            pq_set_symmode(grouped ? "grouped" : "direct");
            ray_t* res = pq_splayed(FIX "row-groups.parquet", dir, types);
            pq_set_symmode(NULL);
            TEST_ASSERT_FALSE(RAY_IS_ERR(res)); ray_release(res);
            pq_remove_native(dir, names, 3);
            ray_mem_stats_t st;
            ray_mem_stats(&st);
            if (i == 1) base = st.bytes_allocated;
            if (i == 7) TEST_ASSERT_TRUE(st.bytes_allocated <= base + (64u << 10));
        }
    }
    ray_release(types);
    ray_pool_destroy();
    PASS();
}
/* Edge inputs for the grouped import, each against the direct import of the
 * same file: strings past the 1 MB record buffer, a 4 MB read piece and the
 * 32 MB read-ahead (equal prefixes, told apart by their last bytes), a
 * string a later row group meets again only in the last one, row groups of
 * no rows, every string unique, every string the same; in every order, one
 * worker and four, one window or a window per row group, all of the hash or
 * none of it.  Every row's string, the vocabulary's size (no string lost
 * or twice), the null flag, and the files byte for byte across the worker
 * counts.  The default run is a subset (PQ_EDGE_FULL=1 runs all of it,
 * PQ_EDGE_ONLY=name one set, the PQ_EDGE_* knobs below change the runs). */
static char* pq_big;
static const char* pq_big_row(uint32_t len, char fill, int64_t key, uint32_t* out) {
    memset(pq_big, fill, len);
    char tail[24]; int n = snprintf(tail, sizeof(tail), "#%lld", (long long)key);
    if ((uint32_t)n <= len) memcpy(pq_big + len - (uint32_t)n, tail, (size_t)n);
    *out = len;
    return pq_big;
}
static const char* pq_synth_huge(int64_t r, char* buf, uint32_t* len) {
    switch (r % 8) {
    case 0: return NULL;
    case 1: *len = 0; return buf;
    case 2: return pq_big_row((1u << 20) - 4, 'b', (r / 8) % 2, len);   /* the 1 MB buffer exactly */
    case 3: return pq_big_row((1u << 20) - 3, 'b', (r / 8) % 3, len);   /* a byte past it */
    case 4: return pq_big_row((4u << 20) + 7, 'c', (r / 8) % 2, len);   /* past a 4 MB piece */
    case 5: *len = (uint32_t)snprintf(buf, 256, "k%lld", (long long)(r % 3)); return buf;
    case 6: return pq_big_row(300000, 'd', r % 5, len);
    default: return r == 15 ? pq_big_row(33u << 20, 'e', 7, len)          /* past the 32 MB read-ahead */
                            : pq_big_row((2u << 20) + 1, 'e', (r / 8) % 2, len);
    }
}
/* 4000 rows in 8 row groups of 500: forty strings of the first group met
 * again only in the last, ten of the fourth met again only in the last,
 * the rest unique. */
static const char* pq_synth_last(int64_t r, char* buf, uint32_t* len) {
    int64_t g = (r % 4000) / 500;
    int n;
    if ((g == 0 || g == 7) && r % 5 == 0) n = snprintf(buf, 256, "again-%lld", (long long)((r / 5) % 40));
    else if ((g == 3 || g == 7) && r % 7 == 1) n = snprintf(buf, 256, "mid-%lld", (long long)((r / 7) % 10));
    else if (r % 97 == 0) return NULL;
    else n = snprintf(buf, 256, "u%06lld", (long long)r);
    *len = (uint32_t)n;
    return buf;
}
static const char* pq_synth_same(int64_t r, char* buf, uint32_t* len) {
    (void)r;
    *len = (uint32_t)snprintf(buf, 256, "one and the same string");
    return buf;
}
/* pq_synth_check, telling the first row that differs. */
static bool pq_edge_check(const char* dir, int64_t rows, pq_synth_fn fn, const char* what, int nulls[2]) {
    char sym[200]; snprintf(sym, sizeof(sym), "%s/.sym", dir);
    ray_t* t = ray_read_splayed(dir, sym);
    if (!t || RAY_IS_ERR(t)) { fprintf(stderr, "  [%s] read failed\n", what); if (t) ray_error_free(t); return false; }
    bool ok = ray_table_nrows(t) == rows;
    if (!ok) fprintf(stderr, "  [%s] rows %lld != %lld\n", what, (long long)ray_table_nrows(t), (long long)rows);
    char buf[256];
    for (int c = 1; ok && c < PQ_SYNTH_COLS; c++) {
        ray_t* s = ray_table_get_col_idx(t, c);
        if (nulls) nulls[c - 1] = (s->attrs & RAY_ATTR_HAS_NULLS) != 0;
        for (int64_t r = 0; ok && r < rows; r++) {
            uint32_t len = 0;
            const char* want = pq_synth_row(fn, c, r, rows, buf, &len);
            if (!want) len = 0;
            ray_t* text = ray_sym_vec_cell(s, r);
            ok = text && ray_str_len(text) == len && (!len || !memcmp(ray_str_ptr(text), want, len));
            if (!ok) fprintf(stderr, "  [%s] col %d row %lld: want len %u, got len %lld pos %lld\n", what, c, (long long)r,
                             len, text ? (long long)ray_str_len(text) : -1LL,
                             (long long)ray_read_sym(ray_data(s), r, RAY_SYM, s->attrs));
        }
    }
    ray_release(t);
    return ok;
}
typedef struct { const char* name; pq_synth_fn fn; int64_t rows, groups; bool big, opt; } pq_edge_set;
static test_result_t test_pq_sym_grouped_edges(void) {
#if !defined(DEBUG)
    SKIP("window and hash knobs are debug-build only");
#else
    pq_sym_env_clear();
    pq_big = (char*)ray_sys_alloc((size_t)34 << 20);
    TEST_ASSERT_TRUE(pq_big != NULL);
    const pq_edge_set sets[] = {
        {"huge", pq_synth_huge, 24, 6, true, false},
        {"last", pq_synth_last, 4000, 8, false, false},
        {"zero", pq_synth_mixed, 7, 10, false, false},
        {"unique", pq_synth_long, 3000, 6, false, false},
        {"same", pq_synth_same, 3000, 5, false, false},
        {"zipf", pq_synth_zipf, 24000, 12, false, true},
        {"mixed", pq_synth_mixed, 20000, 9, false, true},
    };
    const char* e_arena = getenv("PQ_EDGE_ARENA");
    const char* e_bits = getenv("PQ_EDGE_BITS");
    const char* e_groups = getenv("PQ_EDGE_GROUPS");
    const char* e_window = getenv("PQ_EDGE_WINDOW");
    int e_cores = getenv("PQ_EDGE_CORES") ? atoi(getenv("PQ_EDGE_CORES")) : 4;
    bool full = getenv("PQ_EDGE_FULL") != NULL;
    const char* orders[] = {"rows","shards","freq","rowsflat"};
    const char* names[] = {"x","s","t"};
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    char src[160], dir[160], ref[160], a[220], b[220], what[160];
    int fails = 0;
    const char* only = getenv("PQ_EDGE_ONLY");
    for (size_t si = 0; si < sizeof(sets) / sizeof(sets[0]); si++) {
        const pq_edge_set* S = &sets[si];
        if (only ? strcmp(only, S->name) != 0 : S->opt) continue;   /* zipf, mixed: by name only (the other tests cover them) */
        snprintf(src, sizeof(src), "/tmp/rayforce-pq-edge-%d-%s.parquet", (int)getpid(), S->name);
        TEST_ASSERT_TRUE(pq_synth(src, S->rows, S->groups, S->fn));
        snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-edge-%d", (int)getpid());
        TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
        pq_set_symmode("direct");
        ray_t* res = pq_splayed(src, dir, types);
        pq_set_symmode(NULL);
        if (!res || RAY_IS_ERR(res)) {
            fprintf(stderr, "  [%s direct] import failed: %s\n", S->name, res ? ray_err_code(res) : "null");
            if (res) ray_error_free(res);
            fails++; unlink(src); continue;
        }
        ray_release(res);
        int dn[2] = {0, 0};
        snprintf(what, sizeof(what), "%s direct", S->name);
        if (!pq_edge_check(dir, S->rows, S->fn, what, dn)) fails++;
        int64_t words = pq_sym_count(dir);
        pq_remove_native(dir, names, 3);
        for (int o = 0; o < 4; o++) {
            for (int run = 0; run < 8; run++) {
                int cores = run & 1 ? e_cores : 1;
                const char* window = run & 2 ? (e_window ? e_window : "1") : NULL;
                const char* bits = run & 4 ? (e_bits ? e_bits : "0") : NULL;
                /* the default run: the big records in "rows" only and all of the
                 * hash; the truncated hash (every candidate a collision, slow
                 * under the sanitizers) in "rows" with one window.  PQ_EDGE_FULL=1: every
                 * order with every knob, the big records' collisions in "rows" */
                if (S->big && (full ? bits && o != 0 : bits || o != 0)) continue;
                if (!full && bits && (o != 0 || window)) continue;
                snprintf(what, sizeof(what), "%s %s cores=%d window=%s bits=%s", S->name, orders[o], cores,
                         window ? window : "-", bits ? bits : "-");
                TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
                snprintf(ref, sizeof(ref), "/tmp/rayforce-pq-edge-%d-ref-%d", (int)getpid(), run & 6);
                const char* out = cores == 1 ? ref : dir;
                pq_set_symmode("grouped");
                pq_set_env("RAY_PQ_SYM_ORDER", orders[o]);
                pq_set_env("RAY_PQ_SYM_WINDOW", window);
                pq_set_env("RAY_PQ_SYM_HASH_BITS", bits);
                pq_set_env("RAY_PQ_SYM_ARENA", e_arena);
                pq_set_env("RAY_PQ_SYM_GROUPS", e_groups);
                res = pq_splayed(src, out, types);
                pq_sym_env_clear();
                if (!res || RAY_IS_ERR(res)) {
                    fprintf(stderr, "  [%s] import failed: %s\n", what, res ? ray_err_code(res) : "null");
                    if (res) ray_error_free(res);
                    char partial[240]; snprintf(partial, sizeof(partial), "%s.parquet-partial", out);
                    pq_remove_native(partial, names, 3);
                    fails++; continue;
                }
                TEST_ASSERT_EQ_I(res->i64, S->rows); ray_release(res);
                int gn[2] = {0, 0};
                if (!pq_edge_check(out, S->rows, S->fn, what, gn)) fails++;
                if (pq_sym_count(out) != words) {
                    fprintf(stderr, "  [%s] symbols %lld, direct %lld\n", what, (long long)pq_sym_count(out), (long long)words);
                    fails++;
                }
                if (gn[0] != dn[0] || gn[1] != dn[1]) {
                    fprintf(stderr, "  [%s] null flags %d/%d, direct %d/%d\n", what, gn[0], gn[1], dn[0], dn[1]);
                    fails++;
                }
                if (cores > 1) {
                    bool same = true;
                    snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
                    same = pq_same_file(a, b);
                    for (int c = 1; c < 3; c++) {
                        snprintf(a, sizeof(a), "%s/%s", ref, names[c]); snprintf(b, sizeof(b), "%s/%s", dir, names[c]);
                        if (!pq_same_file(a, b)) same = false;
                    }
                    if (!same) { fprintf(stderr, "  [%s] files differ from one worker's\n", what); fails++; }
                    pq_remove_native(dir, names, 3);
                    pq_remove_native(ref, names, 3);
                }
            }
        }
        unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(pq_big); pq_big = NULL;
    ray_release(types);
    TEST_ASSERT_EQ_I(fails, 0);
    PASS();
#endif
}
/* A file of many small row groups (4000 of 2 rows; PQ_RG_GROUPS), grouped
 * (or direct by PQ_RG_MODE): the grouped pass's staged arrays and its
 * workers' dedupe arenas cost memory by the rows, not a few pages a row
 * group or the generation limit (their bytes from the trace).  It prints
 * the process's committed-memory peak too, for the modes compared in
 * separate processes. */
static test_result_t test_pq_sym_grouped_rowgroups(void) {
    pq_sym_env_clear();
    const char* mode = getenv("PQ_RG_MODE");
    int64_t groups = getenv("PQ_RG_GROUPS") ? atoll(getenv("PQ_RG_GROUPS")) : 4000;
    int64_t rows = groups * 2;
    char src[160], dir[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-rg-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-rg-%d", (int)getpid());
    TEST_ASSERT_TRUE(pq_synth(src, rows, groups, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    ray_mem_stats_t st0, st1;
    ray_mem_stats(&st0);
    pq_set_symmode(mode ? mode : "grouped");
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    ray_t* res = pq_traced_import(src, dir, types, trace, cap);
    pq_set_symmode(NULL);
    ray_mem_stats(&st1);
    bool failed = !res || RAY_IS_ERR(res);
    if (failed) fprintf(stderr, "  rowgroups: import failed: %s\n", res ? ray_err_code(res) : "null");
    if (res) { if (failed) ray_error_free(res); else ray_release(res); }
    int passes = 0;
    double stage = pq_trace_sum(trace, "stage_mb", &passes);
    double arena = pq_trace_sum(trace, "arena_mb", NULL);
    ray_sys_free(trace);
    long hwm = -1;
    FILE* f = fopen("/proc/self/status", "r");
    if (f) { char line[256]; while (fgets(line, sizeof(line), f)) if (!strncmp(line, "VmHWM:", 6)) hwm = atol(line + 6); fclose(f); }
    fprintf(stderr, "  rowgroups: mode=%s groups=%lld stage=%.1fMB arenas=%.1fMB in %d passes sys_peak=%.1fMB (before %.1fMB) VmHWM=%ldkB\n",
            mode ? mode : "grouped", (long long)groups, stage, arena, passes, (double)st1.sys_peak / 1048576.0,
            (double)st0.sys_peak / 1048576.0, hwm);
    TEST_ASSERT_FALSE(failed);
    TEST_ASSERT_TRUE(pq_synth_check(dir, rows, pq_synth_mixed));
    if (!mode || !strcmp(mode, "grouped")) {
        TEST_ASSERT_EQ_I(passes, 2);
        TEST_ASSERT_TRUE(stage <= 2.0 * passes * (double)(groups > 4000 ? groups / 4000 : 1));
        TEST_ASSERT_TRUE(arena <= 1.0 * passes);   /* four workers, their arenas grown to the chunks' bytes */
    }
    pq_remove_native(dir, names, 3);
    ray_pool_destroy();
    ray_release(types); unlink(src);
    PASS();
}
/* The grouped import's failures keep no memory: each injected failure run
 * five times on one worker, the heap's and the system allocator's bytes
 * after the second run and after the last. */
static test_result_t test_pq_sym_grouped_fail_leaks(void) {
#if !defined(DEBUG)
    SKIP("failure injection is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-fleak-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-fleak-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    /* three row groups of about 1500 rows: a chunk's dedupe grows past its
     * first 1024 strings, and the I32 column ends in a scalar tail */
    TEST_ASSERT_TRUE(pq_synth(src, 4510, 3, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    const char* steps[] = {"r1","p2","load","reload","r2","write","settle","cancel",NULL};
    int bad = 0;
    for (int i = 0; i < 9; i++) {
        size_t base = 0, sbase = 0;
        for (int k = 0; k < 5; k++) {
            pq_set_symmode("grouped");
            pq_set_env("RAY_PQ_SYM_WINDOW", "4096");
            pq_set_env("RAY_PQ_SYM_HASH_BITS", "6");
            pq_set_env("RAY_PQ_SYM_INJECT", steps[i]);
            ray_t* res = pq_splayed(src, dir, types);
            pq_sym_env_clear();
            bool failed = res && RAY_IS_ERR(res);
            if (res) { if (failed) ray_error_free(res); else ray_release(res); }
            ray_clear_interrupt();
            if (failed != (steps[i] != NULL)) bad++;
            pq_remove_native(partial, names, 3);
            pq_remove_native(dir, names, 3);
            ray_mem_stats_t st; ray_mem_stats(&st);
            if (k == 1) { base = st.bytes_allocated; sbase = st.sys_current; }
            if (k == 4) {
                fprintf(stderr, "  fail_leaks %-6s heap %+lld B sys %+lld B\n", steps[i] ? steps[i] : "none",
                        (long long)st.bytes_allocated - (long long)base, (long long)st.sys_current - (long long)sbase);
                /* a window's copy left behind is a few pages a run, the
                 * row groups' errors past the first a few hundred bytes */
                if (st.bytes_allocated > base + 512 || st.sys_current > sbase + (8u << 10)) bad++;
            }
        }
    }
    ray_pool_destroy();
    ray_release(types); unlink(src);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A cancelled import reports "cancel" whichever symbol import runs, the
 * interrupt seen in the first decode of the grouped one as well. */
static test_result_t test_pq_sym_grouped_cancel_code(void) {
    pq_sym_env_clear();
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-ccode-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-ccode-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_dict_file(src, 4 + 5 + 4 + 19, 2));
    int64_t tid = ray_sym_intern("SYM", 3);
    ray_t* types = ray_vec_from_raw(RAY_SYM, &tid, 1);
    const char* names[] = {"s"};
    char codes[2][32];
    for (int grouped = 0; grouped < 2; grouped++) {
        pq_set_symmode(grouped ? "grouped" : "direct");
        ray_request_interrupt();
        ray_t* res = pq_splayed(src, dir, types);
        ray_clear_interrupt();
        pq_set_symmode(NULL);
        snprintf(codes[grouped], sizeof(codes[grouped]), "%s", res && RAY_IS_ERR(res) ? ray_err_code(res) : "ok");
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        pq_remove_native(dir, names, 1); pq_remove_native(partial, names, 1);
    }
    fprintf(stderr, "  cancel codes: direct=%s grouped=%s\n", codes[0], codes[1]);
    ray_release(types); unlink(src);
    TEST_ASSERT_TRUE(!strcmp(codes[0], "cancel"));
    TEST_ASSERT_TRUE(!strcmp(codes[1], "cancel"));
    PASS();
}
/* Hash collisions resolved in parallel: with none of the hash's bits kept
 * every candidate of one length collides, and the records the collisions
 * add must not take positions in the order the workers reach them.  The
 * symbol file and the columns are the same bytes on one worker, two, four
 * and eight, run after run, in one window (candidates of other tasks
 * deferred) and in a window a task (compared at once), and in another
 * order of new positions. */
static test_result_t test_pq_sym_grouped_collision_determinism(void) {
#if !defined(DEBUG)
    SKIP("hash truncation is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[2][160], a[220], b[220];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-cdet-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_synth(src, 3000, 4, pq_synth_mixed));
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const char* names[] = {"x","s","t"};
    static const int cores[] = {1, 2, 4, 8, 4, 8};
    const int nruns = (int)(sizeof(cores) / sizeof(cores[0]));
    int differ = 0;
    for (int v = 0; v < 3; v++) {
        for (int i = 0; i < nruns; i++) {
            if (v && i && i != 3) continue;   /* the other variants: one worker and eight */
            int d = i ? 1 : 0;
            snprintf(dir[d], sizeof(dir[d]), "/tmp/rayforce-pq-cdet-%d-%d", (int)getpid(), d);
            TEST_ASSERT_EQ_I(pq_pool(cores[i]), RAY_OK);
            pq_set_symmode("grouped");
            pq_set_env("RAY_PQ_SYM_ORDER", v == 2 ? "shards" : "rows");
            pq_set_env("RAY_PQ_SYM_WINDOW", v == 1 ? "1" : NULL);
            pq_set_env("RAY_PQ_SYM_HASH_BITS", "0");
            ray_t* res = pq_splayed(src, dir[d], types);
            pq_sym_env_clear();
            TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
            TEST_ASSERT_TRUE(pq_synth_check(dir[d], 3000, pq_synth_mixed));
            if (!i) continue;
            bool same = true;
            snprintf(a, sizeof(a), "%s/.sym", dir[0]); snprintf(b, sizeof(b), "%s/.sym", dir[1]);
            if (!pq_same_file(a, b)) same = false;
            for (int c = 1; c < 3; c++) {
                snprintf(a, sizeof(a), "%s/%s", dir[0], names[c]); snprintf(b, sizeof(b), "%s/%s", dir[1], names[c]);
                if (!pq_same_file(a, b)) same = false;
            }
            if (!same) { fprintf(stderr, "  variant %d, %d workers: files differ from one worker's\n", v, cores[i]); differ++; }
            pq_remove_native(dir[1], names, 3);
        }
        pq_remove_native(dir[0], names, 3);
    }
    ray_pool_destroy();
    ray_release(types); unlink(src);
    TEST_ASSERT_EQ_I(differ, 0);
    PASS();
#endif
}
/* ---- several symbol columns of their own make (pqx_synth) -----------------
 * x, a required INT32 (the row), then n optional BYTE_ARRAY (UTF8) columns,
 * each from its own function of the row and with its own pages: PQX_DICT a
 * dictionary page of the chunk's distinct strings and RLE ids; PQX_FALLBACK
 * the dictionary for the first half of the chunk's rows only and a PLAIN
 * page for the rest (a writer's fallback); PQX_SNAPPY every page of the
 * column snappy-compressed (a greedy LZ over 2-byte offsets). */
enum { PQX_DICT = 1, PQX_FALLBACK = 2, PQX_SNAPPY = 4, PQX_LATE = 8, PQX_NOSTATS = 16,
       PQX_LIESTATS = 32, PQX_ZSTD = 64, PQX_HUGERAW = 128, PQX_ZERORAW = 256, PQX_BADDICT = 512,
       PQX_FARDATA = 1024, PQX_INDICT = 2048, PQX_CRC = 4096, PQX_CRCFLIP = 8192,
       PQX_LZ4 = 16384, PQX_LZ4H = 32768 };   /* PQX_LZ4: every page of the column an LZ4_RAW block (codec 7);
                                               * PQX_LZ4H: Hadoop-framed (codec 5) */   /* PQX_ZERORAW: total_uncompressed_size 0; PQX_BADDICT: the dictionary page encoded 3 */
                                             /* PQX_CRC: page checksums; PQX_CRCFLIP: and the last row group's dictionary
                                              * page with a byte flipped past its checksum (pqx_page, pqx_crc) */
                                             /* PQX_FARDATA: data_page_offset past the file's data; PQX_INDICT:
                                              * data_page_offset one byte into the dictionary page (skeptic round 4:
                                              * the decoder reads a chunk from its dictionary page for
                                              * total_compressed_size bytes and never uses it) */
                                             /* PQX_LATE: the fallback after 7/8 of the rows; PQX_NOSTATS: no encoding stats;
                                              * PQX_LIESTATS: stats that leave out the PLAIN pages; PQX_ZSTD: codec 6 in the
                                              * footer (pages stored as written); PQX_HUGERAW: total_uncompressed_size
                                              * INT64_MAX - 4096 in the footer (the pages as written) */
static int64_t pqx_rows = 1, pqx_groups = 1;   /* the file the functions describe */
/* pqx_empty >= 0: that row group has no rows (the others share them), its
 * chunks written as pyarrow writes a zero-row group's: a dictionary
 * column's an empty dictionary page and data_page_offset 0 */
static int64_t pqx_empty = -1;
static int64_t pqx_lo(int64_t rows, int64_t groups, int64_t g) {
    if (pqx_empty < 0 || groups < 2) return rows * g / groups;
    return rows * (g > pqx_empty ? g - 1 : g) / (groups - 1);
}
static void pqx_lit(pq_buf* o, const uint8_t* p, size_t n) {
    while (n) {
        size_t k = n < 65536 ? n : 65536;
        if (k <= 60) pb_byte(o, (uint8_t)((k - 1) << 2));
        else if (k <= 256) { pb_byte(o, 60 << 2); pb_byte(o, (uint8_t)(k - 1)); }
        else { pb_byte(o, 61 << 2); uint16_t x = (uint16_t)(k - 1); pb_bytes(o, &x, 2); }
        pb_bytes(o, p, k); p += k; n -= k;
    }
}
static void pqx_snappy(pq_buf* o, const uint8_t* s, size_t n) {
    pb_var(o, n);
    int32_t tab[4096];
    for (int i = 0; i < 4096; i++) tab[i] = -1;
    size_t lit = 0, i = 0;
    while (i + 4 <= n) {
        uint32_t v; memcpy(&v, s + i, 4);
        uint32_t h = (v * 2654435761u) >> 20;
        int32_t c = tab[h]; tab[h] = (int32_t)i;
        if (c >= 0 && i - (size_t)c <= 65535 && !memcmp(s + c, s + i, 4)) {
            pqx_lit(o, s + lit, i - lit);
            size_t len = 4;
            while (len < 64 && i + len < n && s[(size_t)c + len] == s[i + len]) len++;
            pb_byte(o, (uint8_t)(((len - 1) << 2) | 2));
            uint16_t off = (uint16_t)(i - (size_t)c); pb_bytes(o, &off, 2);
            i += len; lit = i;
        } else i++;
    }
    if (n > lit) pqx_lit(o, s + lit, n - lit);   /* no literal of no data (s may be NULL) */
}
/* The LZ4 sequence (lz4_Block_format.md): `nlit` literals and then, unless
 * mlen is 0 (the last sequence), a match of mlen bytes at offset off. */
static void pqx_lz4_len(pq_buf* o, size_t n) {
    while (n >= 255) { pb_byte(o, 255); n -= 255; }
    pb_byte(o, (uint8_t)n);
}
static void pqx_lz4_seq(pq_buf* o, const uint8_t* lit, size_t nlit, size_t off, size_t mlen) {
    size_t m = mlen ? mlen - 4 : 0;
    pb_byte(o, (uint8_t)((nlit < 15 ? nlit : 15) << 4 | (m < 15 ? m : 15)));
    if (nlit >= 15) pqx_lz4_len(o, nlit - 15);
    if (nlit) pb_bytes(o, lit, nlit);
    if (!mlen) return;
    uint16_t x = (uint16_t)off; pb_bytes(o, &x, 2);
    if (m >= 15) pqx_lz4_len(o, m - 15);
}
/* A greedy LZ4 block, matches of 4 bytes or more over 2-byte offsets; like
 * real encoders it starts none in the last 12 bytes and ends the last 5 on
 * literals. */
static void pqx_lz4(pq_buf* o, const uint8_t* s, size_t n) {
    int32_t tab[4096];
    for (int i = 0; i < 4096; i++) tab[i] = -1;
    size_t lit = 0, i = 0;
    while (i + 12 <= n) {
        uint32_t v; memcpy(&v, s + i, 4);
        uint32_t h = (v * 2654435761u) >> 20;
        int32_t c = tab[h]; tab[h] = (int32_t)i;
        if (c >= 0 && i - (size_t)c <= 65535 && !memcmp(s + c, s + i, 4)) {
            size_t len = 4, most = n - 5 - i;
            while (len < most && s[(size_t)c + len] == s[i + len]) len++;
            pqx_lz4_seq(o, s + lit, i - lit, i - (size_t)c, len);
            i += len; lit = i;
        } else i++;
    }
    pqx_lz4_seq(o, n ? s + lit : s, n - lit, 0, 0);
}
/* Hadoop's framing of one block: big-endian uncompressed and compressed sizes. */
static void pqx_lz4_hadoop(pq_buf* o, const uint8_t* s, size_t n) {
    pq_buf z = {0};
    pqx_lz4(&z, s, n);
    uint8_t h[8];
    for (int k = 0; k < 4; k++) { h[k] = (uint8_t)(n >> (24 - 8*k)); h[4+k] = (uint8_t)(z.n >> (24 - 8*k)); }
    pb_bytes(o, h, 8);
    pb_bytes(o, z.p, z.n);
    if (z.bad) o->bad = true;
}
/* A column's footer codec from its PQX_ flags. */
static int pqx_codec(unsigned fl) {
    return (fl & PQX_ZSTD) ? 6 : (fl & PQX_SNAPPY) ? 1 : (fl & PQX_LZ4) ? 7 : (fl & PQX_LZ4H) ? 5 : 0;
}
/* pqx_page's checksums (PQX_CRC, PQX_CRCFLIP): 0 none; 1 each page's
 * CRC-32 in its header (PageHeader 4); 2 that, and a dictionary page's
 * first string has one byte flipped after its checksum was taken (a page
 * gone bad on disk), the string it then reads kept in pqx_flipped; 3 that,
 * and a data page's last byte flipped so.  pqx_xflip: the x column's pages,
 * -2 (the default) without checksums, -1 with them, g >= 0 with them and
 * row group g's flipped.  pqx_pfault[g]: what goes wrong in row group g of
 * the first symbol column (PQX_PF_CRCFLIP its dictionary page flipped past
 * its checksum, the column written PQX_CRC; PQX_PF_BADDICT its dictionary
 * page encoded 3), two of them in different row groups for the order the
 * import reports them in. */
enum { PQX_PF_CRCFLIP = 1, PQX_PF_BADDICT = 2 };
static int64_t pqx_xflip = -2;
static unsigned pqx_pfault[16];
static int pqx_crc = 0;
static char pqx_flipped[256];
static uint32_t pqx_flipped_len = 0;
/* A page (kind 0 a v1 data page, 2 the dictionary): header and payload,
 * compressed when snappy; *raw adds what total_uncompressed_size counts. */
static void pqx_page(pq_buf* f, int kind, const pq_buf* body, int64_t count, int enc, int codec, int64_t* raw) {
    pq_buf z = {0};
    const pq_buf* pay = body;
    if (codec == 1) pqx_snappy(&z, body->p, body->n);
    else if (codec == 7) pqx_lz4(&z, body->p, body->n);
    else if (codec == 5) pqx_lz4_hadoop(&z, body->p, body->n);
    if (codec) { pay = &z; if (z.bad) f->bad = true; }
    size_t h0 = f->n;
    int last = 0;
    pb_i(f, &last, 1, PB_I32, kind);
    pb_i(f, &last, 2, PB_I32, (int64_t)body->n);
    pb_i(f, &last, 3, PB_I32, (int64_t)pay->n);
    if (pqx_crc) pb_i(f, &last, 4, PB_I32, (int32_t)ray_crc32(0, pay->p, pay->n));
    int l = 0;
    if (kind == 2) {
        pb_field(f, &last, 7, PB_STRUCT);
        pb_i(f, &l, 1, PB_I32, count); pb_i(f, &l, 2, PB_I32, enc); pb_byte(f, 0);
    } else {
        pb_field(f, &last, 5, PB_STRUCT);
        pb_i(f, &l, 1, PB_I32, count); pb_i(f, &l, 2, PB_I32, enc);
        pb_i(f, &l, 3, PB_I32, 3); pb_i(f, &l, 4, PB_I32, 3); pb_byte(f, 0);
    }
    pb_byte(f, 0);
    *raw += (int64_t)(f->n - h0) + (int64_t)body->n;
    size_t at = f->n;
    pb_bytes(f, pay->p, pay->n);
    if (pqx_crc == 3 && kind == 0 && pay->n > 0 && !f->bad) f->p[at + pay->n - 1] ^= 0x20;
    if (pqx_crc == 2 && kind == 2 && !codec && pay->n > 5 && !f->bad) {
        uint32_t len; memcpy(&len, pay->p, 4);
        if (len > 0 && len < sizeof(pqx_flipped) && 4 + (size_t)len <= pay->n) {
            f->p[at + 4] ^= 0x20;   /* the first string's first byte, its case flipped */
            memcpy(pqx_flipped, f->p + at + 4, len); pqx_flipped_len = len;
        }
    }
    ray_sys_free(z.p);
}
static uint32_t pqx_dict_id(const pq_buf* dict, const pq_buf* doff, const char* s, uint32_t len) {
    uint32_t nd = (uint32_t)(doff->n / 4), id = 0;
    for (; id < nd; id++) {
        uint32_t o; memcpy(&o, doff->p + id * 4, 4);
        uint32_t l; memcpy(&l, dict->p + o, 4);
        if (l == len && !memcmp(dict->p + o + 4, s, len)) break;
    }
    return id;
}
static bool pqx_synth(const char* path, int64_t rows, int64_t groups, int n, const char* const* names,
                      const pq_synth_fn* fns, const unsigned* flags) {
    pq_buf f = {0};
    int64_t nc = n + 1, cells = groups * nc;
    int64_t* start = (int64_t*)ray_sys_alloc((size_t)cells * sizeof(int64_t));
    int64_t* dpo = (int64_t*)ray_sys_alloc((size_t)cells * sizeof(int64_t));
    int64_t* dio = (int64_t*)ray_sys_alloc((size_t)cells * sizeof(int64_t));
    int64_t* stored = (int64_t*)ray_sys_alloc((size_t)cells * sizeof(int64_t));
    int64_t* rawt = (int64_t*)ray_sys_alloc((size_t)cells * sizeof(int64_t));
    if (!start || !dpo || !dio || !stored || !rawt) return false;
    pqx_rows = rows; pqx_groups = groups;
    pb_bytes(&f, "PAR1", 4);
    char buf[256];
    for (int64_t g = 0; g < groups; g++) {
        int64_t lo = pqx_lo(rows, groups, g), hi = pqx_lo(rows, groups, g + 1);
        for (int64_t c = 0; c < nc; c++) {
            int64_t i = g * nc + c;
            start[i] = (int64_t)f.n; rawt[i] = 0; dio[i] = -1;
            pqx_crc = 0;
            if (c == 0) {
                pq_buf v = {0};
                for (int64_t r = lo; r < hi; r++) { int32_t x = (int32_t)r; pb_bytes(&v, &x, 4); }
                dpo[i] = (int64_t)f.n;
                pqx_crc = pqx_xflip == -2 ? 0 : pqx_xflip == g ? 3 : 1;
                pqx_page(&f, 0, &v, hi - lo, 0, 0, &rawt[i]);
                if (v.bad) f.bad = true;
                ray_sys_free(v.p);
                stored[i] = (int64_t)f.n - start[i];
                continue;
            }
            unsigned fl = flags[c - 1];
            unsigned pf = c == 1 && g < 16 ? pqx_pfault[g] : 0;
            pqx_crc = !(fl & PQX_CRC) ? 0 : ((fl & PQX_CRCFLIP) && g == groups - 1) || (pf & PQX_PF_CRCFLIP) ? 2 : 1;
            int codec = (fl & PQX_ZSTD) ? 0 : pqx_codec(fl);
            bool dicted = (fl & (PQX_DICT | PQX_FALLBACK)) != 0;
            pq_synth_fn fn = fns[c - 1];
            int64_t mid = !dicted ? lo : (fl & PQX_FALLBACK) && hi - lo >= 2 ? lo + (hi - lo) * ((fl & PQX_LATE) ? 7 : 4) / 8 : hi;
            pq_buf dict = {0}, doff = {0};
            if (dicted) {
                for (int64_t r = lo; r < mid; r++) {
                    uint32_t len = 0;
                    const char* s = fn(r, buf, &len);
                    if (!s || pqx_dict_id(&dict, &doff, s, len) < doff.n / 4) continue;
                    uint32_t o = (uint32_t)dict.n; pb_bytes(&doff, &o, 4); pb_bytes(&dict, &len, 4); pb_bytes(&dict, s, len);
                }
                dio[i] = (int64_t)f.n;
                pqx_page(&f, 2, &dict, (int64_t)(doff.n / 4), (fl & PQX_BADDICT) || (pf & PQX_PF_BADDICT) ? 3 : 0, codec, &rawt[i]);
            }
            dpo[i] = (int64_t)f.n;
            for (int part = 0; part < 2; part++) {
                int64_t a = part ? mid : lo, b = part ? hi : mid;
                if (b <= a) continue;
                bool ids = part == 0;
                pq_buf levels = {0}, values = {0}, body = {0};
                int64_t n8 = (b - a + 7) / 8;
                uint8_t bits = 0;
                pb_var(&levels, (uint64_t)(n8 * 2 + 1));
                uint32_t nd = (uint32_t)(doff.n / 4), bw = 1;
                while (bw < 32 && ((uint64_t)1 << bw) < nd) bw++;
                if (ids) pb_byte(&values, (uint8_t)bw);
                for (int64_t r = a; r < a + n8 * 8; r++) {
                    uint32_t len = 0;
                    const char* s = r < b ? fn(r, buf, &len) : NULL;
                    if (s) {
                        bits |= (uint8_t)(1u << ((r - a) & 7));
                        if (!ids) { pb_bytes(&values, &len, 4); pb_bytes(&values, s, len); }
                        else {
                            uint32_t id = pqx_dict_id(&dict, &doff, s, len);
                            pb_var(&values, 2); pb_bytes(&values, &id, (bw + 7) / 8);
                        }
                    }
                    if (((r - a) & 7) == 7) { pb_byte(&levels, bits); bits = 0; }
                }
                uint32_t ln = (uint32_t)levels.n;
                pb_bytes(&body, &ln, 4); pb_bytes(&body, levels.p, levels.n); pb_bytes(&body, values.p, values.n);
                if (levels.bad || values.bad || body.bad) f.bad = true;
                pqx_page(&f, 0, &body, b - a, ids ? 8 : 0, codec, &rawt[i]);
                ray_sys_free(levels.p); ray_sys_free(values.p); ray_sys_free(body.p);
            }
            if (g == pqx_empty && dicted) dpo[i] = 0;   /* no data page: pyarrow writes offset 0 */
            if (dict.bad || doff.bad) f.bad = true;
            ray_sys_free(dict.p); ray_sys_free(doff.p);
            stored[i] = (int64_t)f.n - start[i];
        }
    }
    pqx_crc = 0;
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, (int)nc + 1, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, nc); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 1); pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "x", 1); pb_byte(&f, 0); }
    for (int c = 0; c < n; c++) {
        int l = 0;
        pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
        pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, names[c], strlen(names[c])); pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0);
    }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, (int)groups, PB_STRUCT);
    for (int64_t g = 0; g < groups; g++) {
        int64_t cnt = pqx_lo(rows, groups, g + 1) - pqx_lo(rows, groups, g), total = 0;
        int l = 0;
        pb_field(&f, &l, 1, PB_LIST); pb_list(&f, (int)nc, PB_STRUCT);
        for (int64_t c = 0; c < nc; c++) {
            int64_t i = g * nc + c;
            const char* nm = c ? names[c - 1] : "x";
            int lc = 0, lm = 0;
            pb_i(&f, &lc, 2, PB_I64, start[i]);
            pb_field(&f, &lc, 3, PB_STRUCT);
            pb_i(&f, &lm, 1, PB_I32, c ? 6 : 1);
            if (dio[i] >= 0) { pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 3, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); pb_zz(&f, 8); }
            else { pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); }
            pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, nm, strlen(nm));
            pb_i(&f, &lm, 4, PB_I32, c ? pqx_codec(flags[c - 1]) : 0);
            pb_i(&f, &lm, 5, PB_I64, cnt);
            pb_i(&f, &lm, 6, PB_I64, c && (flags[c - 1] & PQX_HUGERAW) ? INT64_MAX - 4096
                                     : c && (flags[c - 1] & PQX_ZERORAW) ? 0 : rawt[i]);
            pb_i(&f, &lm, 7, PB_I64, stored[i]);
            pb_i(&f, &lm, 9, PB_I64, c && (flags[c - 1] & PQX_FARDATA) && dio[i] >= 0 ? footer + 4096
                                     : c && (flags[c - 1] & PQX_INDICT) && dio[i] >= 0 ? dio[i] + 1 : dpo[i]);
            if (dio[i] >= 0) pb_i(&f, &lm, 11, PB_I64, dio[i]);
            if (c && !(flags[c - 1] & PQX_NOSTATS))
                pb_enc_stats(&f, &lm, dio[i] >= 0, dio[i] >= 0,
                             (!(flags[c - 1] & PQX_DICT) || (flags[c - 1] & PQX_FALLBACK)) && !(flags[c - 1] & PQX_LIESTATS));
            pb_byte(&f, 0);
            pb_byte(&f, 0);
            total += stored[i];
        }
        pb_i(&f, &l, 2, PB_I64, total);
        pb_i(&f, &l, 3, PB_I64, cnt);
        pb_byte(&f, 0);
    }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    ray_sys_free(start); ray_sys_free(dpo); ray_sys_free(dio); ray_sys_free(stored); ray_sys_free(rawt);
    return ok;
}
/* An import of a pqx_synth file: its columns in the file's order, x the
 * row, every symbol row the function's string (a null and "" both the empty
 * symbol), the first difference told; nulls[c] gets column c's null flag. */
static bool pqx_check(const char* dir, int64_t rows, int n, const char* const* names, const pq_synth_fn* fns,
                      const char* what, int* nulls) {
    char sym[200]; snprintf(sym, sizeof(sym), "%s/.sym", dir);
    ray_t* t = ray_read_splayed(dir, sym);
    if (!t || RAY_IS_ERR(t)) { fprintf(stderr, "  [%s] read failed\n", what); if (t) ray_error_free(t); return false; }
    bool ok = ray_table_nrows(t) == rows && ray_table_ncols(t) == n + 1;
    if (!ok) fprintf(stderr, "  [%s] shape %lldx%lld\n", what, (long long)ray_table_nrows(t), (long long)ray_table_ncols(t));
    for (int c = 0; ok && c <= n; c++) {
        const char* nm = c ? names[c - 1] : "x";
        if (ray_table_col_name(t, c) != ray_sym_intern(nm, strlen(nm))) { fprintf(stderr, "  [%s] column %d is not %s\n", what, c, nm); ok = false; }
    }
    for (int64_t r = 0; ok && r < rows; r++)
        if (((int32_t*)ray_data(ray_table_get_col_idx(t, 0)))[r] != r) { fprintf(stderr, "  [%s] x row %lld\n", what, (long long)r); ok = false; }
    char buf[256];
    for (int c = 1; ok && c <= n; c++) {
        ray_t* s = ray_table_get_col_idx(t, c);
        if (nulls) nulls[c - 1] = (s->attrs & RAY_ATTR_HAS_NULLS) != 0;
        for (int64_t r = 0; ok && r < rows; r++) {
            uint32_t len = 0;
            const char* want = fns[c - 1](r, buf, &len);
            if (!want) len = 0;
            ray_t* text = ray_sym_vec_cell(s, r);
            ok = text && ray_str_len(text) == len && (!len || !memcmp(ray_str_ptr(text), want, len));
            if (!ok) fprintf(stderr, "  [%s] col %s row %lld: want %.*s, got %.*s\n", what, names[c - 1], (long long)r,
                             (int)len, want ? want : "", text ? (int)ray_str_len(text) : 0, text ? ray_str_ptr(text) : "");
        }
    }
    ray_release(t);
    return ok;
}
/* The columns of the mixed-column test: a low-cardinality one (dictionary,
 * snappy, long strings of one prefix), a high-cardinality one (PLAIN) that
 * repeats the first's every fifth row, one whose writer fell back to PLAIN
 * mid-chunk and that repeats the second's strings (unique ones too), a hot
 * key whose dictionary grows row group by row group and that meets the
 * first's strings, and long unique strings snappy compresses well; nulls
 * and "" in several. */
static const char* pqx_lowcard(int64_t r, char* buf, uint32_t* len) {
    if (r % 31 == 0) return NULL;
    if (r % 37 == 0) { *len = 0; return buf; }
    *len = (uint32_t)snprintf(buf, 256, "k%02lld-one-prefix-for-the-compressor", (long long)((r * 7) % 40));
    return buf;
}
static const char* pqx_highcard(int64_t r, char* buf, uint32_t* len) {
    if (r % 5 == 0) return pqx_lowcard(r + 1, buf, len);
    if (r % 41 == 0) { *len = 0; return buf; }
    if (r % 43 == 0) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "u%06lld-high", (long long)r);
    return buf;
}
static const char* pqx_fallback(int64_t r, char* buf, uint32_t* len) {
    if (r % 4 == 0) return pqx_highcard(r + 7, buf, len);
    if (r % 53 == 0) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "m%04lld", (long long)((r * 13) % 1500));
    return buf;
}
static const char* pqx_hot(int64_t r, char* buf, uint32_t* len) {
    int64_t g = r * pqx_groups / pqx_rows;
    if (r % 9 == 0) return pqx_lowcard(r, buf, len);
    if (r % 10 < 7) { *len = (uint32_t)snprintf(buf, 256, "HOT"); return buf; }
    *len = (uint32_t)snprintf(buf, 256, "d%lld", (long long)(r % (5 + 60 * g)));
    return buf;
}
static const char* pqx_unique(int64_t r, char* buf, uint32_t* len) {
    int n = snprintf(buf, 256, "e%08lld", (long long)r);
    memset(buf + n, 'z', 80);
    *len = (uint32_t)n + 80;
    return buf;
}
/* The footer's bound on what the direct import holds for a column
 * (pq_vocab_bounds, the trace's vocab_bytes) is an upper bound: at least
 * the symbol file the direct import writes, for a snappy dictionary of long
 * strings that share a prefix (its stored bytes far below its strings'), a
 * writer's PLAIN fallback over the chunk's last eighth of the rows (with
 * the encoding stats, and without them), and PLAIN pages only.  And not a
 * blanket one: a dictionary of forty strings with the stats saying no data
 * page holds values stays small however many rows its ids cover.  The
 * trace says which columns are dictionaries and ids only (dict_only), the
 * only ones a grouped import may still take direct. */
static const char* pqx_prefixed(int64_t r, char* buf, uint32_t* len) {
    memset(buf, 'P', 190);
    *len = 190 + (uint32_t)snprintf(buf + 190, 60, "%09lld", (long long)(r % 1000));
    return buf;
}
static const char* pqx_late(int64_t r, char* buf, uint32_t* len) {
    int64_t at = r % 8000;   /* the row in its row group of 8000 */
    if (at < 7000) { *len = (uint32_t)snprintf(buf, 256, "q%lld", (long long)(r % 10)); return buf; }
    buf[0] = (char)(33 + (r / 8836) % 94); buf[1] = (char)(33 + (r / 94) % 94); buf[2] = (char)(33 + r % 94);
    *len = 3;
    return buf;
}
/* A row in a thousand one of five strings, the rest null. */
static const char* pqx_sparse_fallback(int64_t r, char* buf, uint32_t* len) {
    if (r % 1000) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "z%lld", (long long)((r / 1000) % 5));
    return buf;
}
static test_result_t test_pq_sym_vocab_bound(void) {
    pq_sym_env_clear();
    const char* nm[1] = {"p"};
    const char* fnames[2] = {"x","p"};
    char src[160], dir[160], sym[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqv-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqv-%d", (int)getpid());
    snprintf(sym, sizeof(sym), "%s/.sym", dir);
    int64_t tids[2] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 2);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(2), RAY_OK);
    static const struct { const char* what; pq_synth_fn fn; unsigned flags; int64_t rows; bool small; } cases[] = {
        {"snappy dictionary", pqx_prefixed, PQX_DICT | PQX_SNAPPY, 20000, false},
        {"lz4 dictionary", pqx_prefixed, PQX_DICT | PQX_LZ4, 20000, false},
        {"lz4 hadoop dictionary", pqx_prefixed, PQX_DICT | PQX_LZ4H, 20000, false},
        {"lz4 PLAIN", pqx_late, PQX_LZ4, 16000, false},
        {"late PLAIN fallback", pqx_late, PQX_FALLBACK | PQX_LATE, 16000, false},
        {"late PLAIN fallback, no stats", pqx_late, PQX_FALLBACK | PQX_LATE | PQX_NOSTATS, 16000, false},
        {"PLAIN", pqx_late, 0, 16000, false},
        {"forty strings", pqx_lowcard, PQX_DICT, 40000, true},
    };
    int bad = 0;
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        pq_synth_fn fn[1] = {cases[k].fn};
        unsigned fl[1] = {cases[k].flags};
        TEST_ASSERT_TRUE(pqx_synth(src, cases[k].rows, 2, 1, nm, fn, fl));
        pq_set_symmode("direct");
        ray_t* res = pq_traced_import(src, dir, types, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        TEST_ASSERT_TRUE(pqx_check(dir, cases[k].rows, 1, nm, fn, cases[k].what, NULL));
        FILE* f = fopen(sym, "rb");
        long size = -1;
        if (f) { fseek(f, 0, SEEK_END); size = ftell(f); fclose(f); }
        double bound = pq_trace_sum(trace, "vocab_bytes", NULL);
        fprintf(stderr, "  %s: bound %.0f B, .sym %ld B, %lld symbols\n", cases[k].what, bound, size, (long long)pq_sym_count(dir));
        /* the records' bytes and the direct import's own per string (an
         * offset, a hash slot, at least 40 bytes) */
        if (size <= 0 || bound < (double)size + 40.0 * (double)pq_sym_count(dir)) bad++;
        if (cases[k].small && bound > 64 * 1024) bad++;
        /* dictionary pages and ids only: the stats saying no data page holds values */
        if (pq_trace_line_num(trace, "parquet symcol: col=p ", "dict_only") != (cases[k].flags & PQX_FALLBACK || !(cases[k].flags & PQX_DICT) ? 0 : 1)) {
            fprintf(stderr, "  %s: dict_only %.0f\n", cases[k].what, pq_trace_line_num(trace, "parquet symcol: col=p ", "dict_only"));
            bad++;
        }
        pq_remove_native(dir, fnames, 2);
    }
#if defined(DEBUG)
    /* A column whose chunks hold values in data pages (a fallback, though
     * nearly all its rows are null and its bound small) next to long unique
     * strings, with memory such that its bound is within a sixty-fourth and
     * the text past a quarter: it goes grouped all the same (a direct pass
     * gives such strings positions in the workers' order), the other too. */
    {
        const char* nm2[2] = {"p","q"};
        const char* fn2names[3] = {"x","p","q"};
        pq_synth_fn fn2[2] = {pqx_sparse_fallback, pqx_unique};
        unsigned fl2[2] = {PQX_FALLBACK, 0};
        int64_t tids3[3] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
        ray_t* types3 = ray_vec_from_raw(RAY_SYM, tids3, 3);
        TEST_ASSERT_TRUE(pqx_synth(src, 20000, 2, 2, nm2, fn2, fl2));
        pq_set_symmode("direct");
        ray_t* res = pq_traced_import(src, dir, types3, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        pq_remove_native(dir, fn2names, 3);
        double bp = pq_trace_line_num(trace, "parquet symcol: col=p ", "vocab_bytes");
        double text = pq_trace_line_num(trace, "parquet symcol: col=p ", "text_bytes") +
                      pq_trace_line_num(trace, "parquet symcol: col=q ", "text_bytes");
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)(bp * 64));
        if (bp <= 0 || bp * 64 / 4 >= text) { fprintf(stderr, "  sparse fallback: no memory size fits: p %.0f, text %.0f\n", bp, text); bad++; }
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        res = pq_traced_import(src, dir, types3, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        TEST_ASSERT_TRUE(pqx_check(dir, 20000, 2, nm2, fn2, "sparse fallback", NULL));
        bool p_grouped = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=grouped");
        fprintf(stderr, "  sparse fallback: bound %.0f B, p %s\n", bp, p_grouped ? "grouped" : "direct");
        if (!p_grouped) bad++;
        pq_remove_native(dir, fn2names, 3);
        ray_release(types3);
    }
#endif
    ray_sys_free(trace);
    ray_release(types); unlink(src);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
/* A hundred strings, and ten. */
static const char* pqx_card100(int64_t r, char* buf, uint32_t* len) {
    *len = (uint32_t)snprintf(buf, 256, "m%03lld", (long long)((r * 13) % 100));
    return buf;
}
static const char* pqx_card10(int64_t r, char* buf, uint32_t* len) {
    if (r % 17 == 0) return NULL;
    *len = (uint32_t)snprintf(buf, 256, "w%lld", (long long)((r * 3) % 10));
    return buf;
}
/* The column-by-column decision's caps, with the memory it assumes set from
 * the columns' bounds (RAY_PQ_SYM_RAM, debug builds): a dictionary column
 * whose bound is past a sixty-fourth of memory goes grouped though it would
 * fit the sixteenth the direct ones share; two dictionary columns within
 * both go direct, the whole import then direct (no grouped pass), their
 * dictionaries seeded in row-group order: one worker's files the same with
 * the row groups taken last to first. */
static test_result_t test_pq_sym_direct_caps(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160], a[240], b[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqcap-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqcap-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pqcap-%d-ref", (int)getpid());
    const char* fnames[3] = {"x","p","q"};
    const char* nm[2] = {"p","q"};
    int64_t tids[3] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int bad = 0;
    for (int k = 0; k < 2; k++) {
        /* 0: p a hundred strings, q a string a row; 1: p forty, q ten */
        pq_synth_fn fns[2] = {k ? pqx_lowcard : pqx_card100, k ? pqx_card10 : pqx_highcard};
        unsigned fl[2] = {PQX_DICT, k ? PQX_DICT : 0};
        int64_t rows = k ? 40000 : 20000;
        TEST_ASSERT_TRUE(pqx_synth(src, rows, 2, 2, nm, fns, fl));
        pq_set_symmode("direct");
        ray_t* res = pq_traced_import(src, dir, types, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        int64_t words = pq_sym_count(dir);
        pq_remove_native(dir, fnames, 3);
        double bp = pq_trace_line_num(trace, "parquet symcol: col=p ", "vocab_bytes");
        double bq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
        double text = pq_trace_line_num(trace, "parquet symcol: col=p ", "text_bytes") +
                      pq_trace_line_num(trace, "parquet symcol: col=q ", "text_bytes");
        /* 0: p's bound a thirty-second of memory; 1: the larger one's a
         * sixty-fourth (the two within a sixteenth) */
        double big = bp > bq ? bp : bq;
        int64_t sram = k ? (int64_t)(big * 64) : (int64_t)(bp * 32);
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
        if (bp <= 0 || (double)sram / 4 >= text || (!k && bq <= (double)sram / 16)) {
            fprintf(stderr, "  caps %d: no memory size fits: p %.0f, q %.0f, text %.0f\n", k, bp, bq, text);
            bad++;
        }
        for (int run = 0; run < 2; run++) {
            const char* out = run ? dir : ref;
            pq_set_env("RAY_PQ_SYM_RAM", ramv);
            if (run) pq_set_env("RAY_PQ_DIRECT_REVERSE", "1");
            res = pq_traced_import(src, out, types, trace, cap);
            pq_sym_env_clear();
            TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
            TEST_ASSERT_TRUE(pqx_check(out, rows, 2, nm, fns, k ? "caps 1" : "caps 0", NULL));
            if (pq_sym_count(out) != words) { fprintf(stderr, "  caps %d: %lld symbols, direct %lld\n", k, (long long)pq_sym_count(out), (long long)words); bad++; }
            bool p_direct = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
            bool q_direct = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
            int passes = 0;
            (void)pq_trace_sum(trace, "rec_bytes", &passes);
            bool seeded = strstr(trace, "parquet symseed:") != NULL;
            fprintf(stderr, "  caps %d/%d: p %s, q %s, %d grouped passes%s\n", k, run, p_direct ? "direct" : "grouped",
                    q_direct ? "direct" : "grouped", passes, seeded ? ", seeded" : "");
            if (k ? !p_direct || !q_direct || passes != 0 || !seeded : p_direct || q_direct || passes != 2) bad++;
        }
        if (k) {
            bool same = true;
            snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
            if (!pq_same_file(a, b)) same = false;
            for (int c = 1; c < 3; c++) {
                snprintf(a, sizeof(a), "%s/%s", ref, fnames[c]); snprintf(b, sizeof(b), "%s/%s", dir, fnames[c]);
                if (!pq_same_file(a, b)) same = false;
            }
            if (!same) { fprintf(stderr, "  caps 1: files differ with the row groups reversed\n"); bad++; }
        }
        pq_remove_native(dir, fnames, 3); pq_remove_native(ref, fnames, 3);
        unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Generation 2 with the symbol columns seeded (the caps test's second file,
 * its memory set by RAY_PQ_SYM_RAM): their chunks are encoded in the tasks
 * and written in order (chunked), nothing staged, and the files are the
 * staged ones byte for byte (on one worker), in one pass and column by
 * column, with row groups that cross encoding chunks; every row reads back,
 * on four workers too. */
static test_result_t test_pq_sym_seeded_chunked(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[3][160], a[240], b[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqsc-%d.parquet", (int)getpid());
    for (int k = 0; k < 3; k++) snprintf(dir[k], sizeof(dir[k]), "/tmp/rayforce-pqsc-%d-%d", (int)getpid(), k);
    const char* fnames[3] = {"x","p","q"};
    const char* nm[2] = {"p","q"};
    const char* stage[3] = {NULL, "file", "mem"};
    int64_t tids[3] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    int64_t keys[2] = {ray_sym_intern("types",5), ray_sym_intern("compress",8)};
    ray_t* values = ray_list_new(2);
    ray_retain(types);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_bool(true);
    values->len = 2;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM, keys, 2), values);
    /* p forty strings, q ten, both with nulls */
    pq_synth_fn fns[2] = {pqx_lowcard, pqx_card10};
    unsigned fl[2] = {PQX_DICT, PQX_DICT};
    int64_t rows = 140000;   /* three encoding chunks over five row groups */
    TEST_ASSERT_TRUE(pqx_synth(src, rows, 5, 2, nm, fns, fl));
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    pq_set_symmode("direct");
    ray_t* res = pq_traced_import(src, dir[0], types, trace, cap);
    pq_sym_env_clear();
    TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
    pq_remove_native(dir[0], fnames, 3);
    double bp = pq_trace_line_num(trace, "parquet symcol: col=p ", "vocab_bytes");
    double bq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
    char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)((bp > bq ? bp : bq) * 64));
    int bad = 0;
    for (int run = 0; run < 4; run++) {
        /* bit 0 column by column, bit 1 four workers */
        int cores = run & 2 ? 4 : 1;
        for (int k = 0; k < 3; k++) {
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            if (run & 1) pq_set_layout("1");
            pq_set_env("RAY_PQ_SYM_RAM", ramv);
            pq_set_env("RAY_PQ_STAGE", stage[k]);
            res = pq_traced_import(src, dir[k], opts, trace, cap);
            pq_sym_env_clear();
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  %d/%d: import failed: %s\n", run, k, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                bad++; continue;
            }
            ray_release(res);
            /* by default x, p and q chunked; under RAY_PQ_STAGE none */
            bool seeded = strstr(trace, "parquet symseed:") != NULL;
            double chunked = pq_trace_sum(trace, "chunked", NULL);
            if (!seeded || chunked != (k == 0 ? 3 : 0)) {
                fprintf(stderr, "  %d/%d: %s, %.0f columns chunked\n", run, k, seeded ? "seeded" : "not seeded", chunked);
                bad++;
            }
            int nulls[2] = {-1, -1};   /* HAS_NULLS: both hold nulls */
            if (!pqx_check(dir[k], rows, 2, nm, fns, "seeded chunked", nulls)) bad++;
            if (nulls[0] != 1 || nulls[1] != 1) { fprintf(stderr, "  %d/%d: HAS_NULLS p %d, q %d\n", run, k, nulls[0], nulls[1]); bad++; }
        }
        for (int k = 1; cores == 1 && k < 3; k++)
            for (int f = 0; f < 4; f++) {
                const char* fn = f < 3 ? fnames[f] : ".sym";
                snprintf(a, sizeof(a), "%s/%s", dir[0], fn);
                snprintf(b, sizeof(b), "%s/%s", dir[k], fn);
                if (!pq_same_file(a, b)) { fprintf(stderr, "  %d: %s differs under %s\n", run, fn, stage[k]); bad++; }
            }
        for (int k = 0; k < 3; k++) pq_remove_native(dir[k], fnames, 3);
    }
    unlink(src);
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(opts); ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A file of no row groups, forced grouped: imported, no rows; a step
 * failing (resolve still runs, over no tasks) reports its error, publishes
 * nothing and keeps no memory, run after run. */
/* The end of a hybrid RLE/bit-packed stream through the symbol import
 * (#1658), the direct and the grouped one: a final bit-packed run padded
 * past the page's values imports, as on .parquet.read
 * (rfl/system/parquet_hybrid_end); a run whose bytes end past the stream, an
 * over-long RLE run, a run of no values and a run after the values are
 * refused, publishing nothing.  Dictionary ids of a required column, and the
 * definition levels of an optional one on v1 and v2 pages. */
static test_result_t test_pq_hybrid_end_import(void) {
    pq_sym_env_clear();
    char dir[1024], partial[1024], sym[1024], path[300];
    TEST_PATHF(dir, "%s", ray_test_tmp("/tmp/rayforce-pq-hybrid"));
    TEST_PATHF(partial, "%s.parquet-partial", dir);
    TEST_PATHF(sym, "%s/.sym", dir);
    const char* names[] = {"s"};
    const char* files[] = {"ids-%s.parquet", "defs-%s-v1.parquet", "defs-%s-v2.parquet"};
    const char* shapes[] = {"padded", "truncated", "long-rle", "zero-run", "run-after"};
    const char* ids[] = {"alpha", "beta", "gamma", "beta", "alpha"};
    const char* defs[] = {"one", "", "three", "", "five", "six"};
    int64_t tid = ray_sym_intern("SYM", 3);
    ray_t* types = ray_vec_from_raw(RAY_SYM, &tid, 1);
    pq_remove_native(dir, names, 1); pq_remove_native(partial, names, 1);
    for (int grouped = 0; grouped < 2; grouped++)
        for (int f = 0; f < 3; f++)
            for (int k = 0; k < 5; k++) {
                char name[64];
                snprintf(name, sizeof(name), files[f], shapes[k]);
                snprintf(path, sizeof(path), FIX "hybrid/%s", name);
                pq_set_symmode(grouped ? "grouped" : "direct");
                ray_t* res = pq_splayed(path, dir, types);
                pq_set_symmode(NULL);
                bool failed = !res || RAY_IS_ERR(res);
                if (failed != (k != 0)) {
                    fprintf(stderr, "  %s, %s import: %s\n", name, grouped ? "grouped" : "direct",
                            failed ? (res ? ray_err_code(res) : "null") : "imported");
                    if (res) ray_release(res);
                    pq_remove_native(dir, names, 1); pq_remove_native(partial, names, 1);
                    ray_release(types);
                    FAIL("padded runs import, the other shapes are refused");
                }
#if defined(DEBUG)
                int64_t m = -1, e = -1, g = -1;
                ray_parquet_test_import_seam(0, &m, &e, &g);
                TEST_ASSERT_EQ_I(g, grouped);
#endif
                if (failed) {
                    if (res) ray_release(res);
                    TEST_ASSERT_TRUE(access(dir, F_OK) != 0);
                } else {
                    int64_t n = f ? 6 : 5;
                    TEST_ASSERT_EQ_I(res->i64, n);
                    ray_release(res);
                    ray_t* t = ray_read_splayed(dir, sym);
                    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
                    ray_t* col = ray_table_get_col_idx(t, 0);
                    TEST_ASSERT_EQ_I(col->type, RAY_SYM);
                    for (int64_t i = 0; i < n; i++) {
                        ray_t* text = ray_sym_vec_cell(col, i);
                        const char* want = f ? defs[i] : ids[i];
                        TEST_ASSERT_EQ_I((int64_t)ray_str_len(text), (int64_t)strlen(want));
                        TEST_ASSERT_TRUE(memcmp(ray_str_ptr(text), want, strlen(want)) == 0);
                    }
                    ray_release(t);
                }
                pq_remove_native(dir, names, 1); pq_remove_native(partial, names, 1);
            }
    ray_release(types);
    pq_sym_env_clear();
    PASS();
}
/* A failed import leaves nothing behind (#1298), as .csv.splayed does: the
 * staging directory <destination>.parquet-partial it made goes on every error
 * exit, so the same import can be retried; before, it stayed and refused
 * every later import into the destination.  A page that fails to decode
 * midway (the splayed import, direct and grouped, and the parted one) and an
 * unwritable destination; a staging directory this import did not make is
 * refused and kept, and one that cannot be removed is named in the error.
 * Once the rename has published the destination, a later failure (its
 * directory sync) removes nothing. */
static bool pq_unstage_failed(ray_t* res, const char* code, const char* names) {
    bool ok = res && RAY_IS_ERR(res) && (!code || !strcmp(ray_err_code(res), code));
    const char* msg = ok ? ray_err_msg(res) : NULL;
    if (ok && names) ok = msg && strstr(msg, names) && strstr(msg, "is left");
    else if (ok) ok = !msg || (!strstr(msg, "retained") && !strstr(msg, "is left"));
    if (!ok) fprintf(stderr, "  %s: %s\n", res && RAY_IS_ERR(res) ? ray_err_code(res) : "an answer",
                     res && RAY_IS_ERR(res) && ray_err_msg(res) ? ray_err_msg(res) : "");
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    return ok;
}
static ray_t* pq_unstage_import(int k, const char* src, const char* dir, ray_t* types) {
    pq_set_symmode(k == 1 ? "grouped" : k == 0 ? "direct" : NULL);
    ray_t* res = k < 2 ? pq_splayed(src, dir, types)
                       : ray_parquet_parted_typed(src, dir, "t", types);
    pq_set_symmode(NULL);
    return res;
}
static test_result_t test_pq_failed_import_leaves_nothing(void) {
    pq_sym_env_clear();
    int64_t ids[] = {ray_sym_intern("I32",3),ray_sym_intern("SYM",3),ray_sym_intern("I16",3),
        ray_sym_intern("I64",3),ray_sym_intern("DATE",4),ray_sym_intern("TIMESTAMP",9),ray_sym_intern("F64",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, ids, 7);
    char dir[1024], partial[1024];
    TEST_PATHF(dir, "%s", ray_test_tmp("/tmp/rayforce-pq-unstage"));
    TEST_PATHF(partial, "%s.parquet-partial", dir);
    pq_rm_rf(dir); pq_rm_rf(partial);
    int bad = 0;
    for (int k = 0; k < 3; k++) {   /* splayed direct, splayed grouped, parted */
        if (!pq_unstage_failed(pq_unstage_import(k, FIX "projection.parquet", dir, types), "parquet", NULL)) bad++;
        if (access(partial, F_OK) == 0) { fprintf(stderr, "  import %d: %s left\n", k, partial); bad++; }
        if (access(dir, F_OK) == 0) { fprintf(stderr, "  import %d: published\n", k); bad++; }
        pq_rm_rf(partial);
        /* the retry into the same destination */
        ray_t* res = pq_unstage_import(k, FIX "flat-1-v2.parquet", dir, types);
        if (!res || RAY_IS_ERR(res) || res->i64 != 18) { fprintf(stderr, "  import %d: the retry failed\n", k); bad++; }
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        pq_rm_rf(dir);
    }
    /* a staging directory this import did not make (an earlier failure's,
     * or another import's under way) is refused and kept */
    TEST_ASSERT_EQ_I(mkdir(partial, 0755), 0);
    for (int k = 0; k < 3; k += 2) {
        ray_t* res = pq_unstage_import(k, FIX "flat-1-v2.parquet", dir, types);
        bool named = res && RAY_IS_ERR(res) && ray_err_msg(res) && strstr(ray_err_msg(res), partial);
        if (!named) { fprintf(stderr, "  import %d: a leftover staging directory not named\n", k); bad++; }
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        if (access(partial, F_OK) != 0) { fprintf(stderr, "  import %d: removed a staging directory not its own\n", k); bad++; }
        if (access(dir, F_OK) == 0) { fprintf(stderr, "  import %d: published\n", k); bad++; }
    }
    pq_rm_rf(partial);
#if defined(DEBUG)
    /* a staging directory that cannot be removed is named, with the error's
     * own code and message */
    ray_parquet_test_unstage_keep(true);
    for (int k = 0; k < 3; k++) {
        if (!pq_unstage_failed(pq_unstage_import(k, FIX "projection.parquet", dir, types), "parquet", partial)) bad++;
        if (access(partial, F_OK) != 0) { fprintf(stderr, "  import %d: the kept directory is gone\n", k); bad++; }
        pq_rm_rf(partial);
    }
    ray_parquet_test_unstage_keep(false);
    /* a failure after the rename (the destination's sync): the finished
     * destination stays, and nothing is removed, not even a directory made
     * at the vacated staging name meanwhile (the seam makes one) */
    ray_parquet_test_publish_sync_fail(true);
    for (int k = 0; k < 3; k++) {
        ray_t* res = pq_unstage_import(k, FIX "flat-1-v2.parquet", dir, types);
        bool synced_err = res && RAY_IS_ERR(res) && ray_err_msg(res) && strstr(ray_err_msg(res), "directory sync failed") &&
                          !strstr(ray_err_msg(res), "is left");
        if (!synced_err) { fprintf(stderr, "  import %d: not the sync's error\n", k); bad++; }
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        if (access(partial, F_OK) != 0) { fprintf(stderr, "  import %d: removed a directory after the rename\n", k); bad++; }
        char symp[1024]; TEST_PATHF(symp, "%s/.sym", dir);
        ray_t* t = k < 2 ? ray_read_splayed(dir, symp) : ray_read_parted(dir, "t");
        if (!t || RAY_IS_ERR(t) || ray_table_nrows(t) != 18) { fprintf(stderr, "  import %d: the destination is not intact\n", k); bad++; }
        if (t) { if (RAY_IS_ERR(t)) ray_error_free(t); else ray_release(t); }
        pq_rm_rf(partial); pq_rm_rf(dir);
    }
    ray_parquet_test_publish_sync_fail(false);
#endif
#if !defined(RAY_OS_WINDOWS)
    /* an unwritable destination: nothing is staged, nothing left */
    if (geteuid() != 0) {
        char parent[1024], dest[1024], dpart[1024];
        TEST_PATHF(parent, "%s", ray_test_tmp("/tmp/rayforce-pq-unstage-ro"));
        TEST_PATHF(dest, "%s/out", parent);
        TEST_PATHF(dpart, "%s.parquet-partial", dest);
        pq_rm_rf(parent);
        TEST_ASSERT_EQ_I(mkdir(parent, 0755), 0);
        TEST_ASSERT_EQ_I(chmod(parent, 0555), 0);
        for (int k = 0; k < 3; k++) {
            ray_t* res = pq_unstage_import(k, FIX "flat-1-v2.parquet", dest, types);
            if (!pq_unstage_failed(res, NULL, NULL)) bad++;
            if (access(dpart, F_OK) == 0 || access(dest, F_OK) == 0) { fprintf(stderr, "  import %d: left output\n", k); bad++; }
        }
        TEST_ASSERT_EQ_I(chmod(parent, 0755), 0);
        pq_rm_rf(parent);
    }
#endif
    ray_release(types);
    pq_sym_env_clear();
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
static test_result_t test_pq_sym_grouped_empty(void) {
#if !defined(DEBUG)
    SKIP("failure injection is a debug-build knob");
#else
    pq_sym_env_clear();
    const char* nm[1] = {"p"};
    const char* fn2[2] = {"x","p"};
    pq_synth_fn fn[1] = {pqx_unique};
    unsigned fl[1] = {0};
    char src[160], dir[160], partial[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqe-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqe-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pqx_synth(src, 0, 0, 1, nm, fn, fl));
    int64_t tids[2] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 2);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    const char* steps[] = {NULL, "p2"};
    int bad = 0;
    for (int i = 0; i < 2; i++) {
        size_t base = 0;
        for (int k = 0; k < 4; k++) {
            pq_set_symmode("grouped");
            pq_set_env("RAY_PQ_SYM_INJECT", steps[i]);
            ray_t* res = pq_splayed(src, dir, types);
            pq_sym_env_clear();
            bool failed = !res || RAY_IS_ERR(res);
            bool published = access(dir, F_OK) == 0;
            if (failed != (steps[i] != NULL) || published == failed || (!failed && res->i64 != 0)) {
                fprintf(stderr, "  empty file, inject %s: %s, %s\n", steps[i] ? steps[i] : "none",
                        failed ? (res ? ray_err_code(res) : "null") : "imported", published ? "published" : "nothing published");
                bad++;
            }
            if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
            pq_remove_native(partial, fn2, 2); pq_remove_native(dir, fn2, 2);
            ray_mem_stats_t st; ray_mem_stats(&st);
            if (k == 1) base = st.bytes_allocated;
            if (k == 3 && st.bytes_allocated > base) {
                fprintf(stderr, "  empty file, inject %s: heap %+lld B\n", steps[i] ? steps[i] : "none",
                        (long long)st.bytes_allocated - (long long)base);
                bad++;
            }
        }
    }
    ray_pool_destroy();
    ray_release(types); unlink(src);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Which way each symbol column went, from the trace's symcol lines: 'D' or
 * 'G' in the file's column order, '?' when the trace does not say. */
static void pqx_modes(const char* trace, int n, const char* const* names, char* out) {
    for (int c = 0; c < n; c++) {
        char line[64]; snprintf(line, sizeof(line), "parquet symcol: col=%s ", names[c]);
        out[c] = pq_trace_line_has(trace, line, " mode=direct") ? 'D' : pq_trace_line_has(trace, line, " mode=grouped") ? 'G' : '?';
    }
    out[n] = 0;
}
/* Direct and grouped columns side by side: five symbol columns (pqx_*)
 * whose strings meet across columns, imported with the memory the decision
 * assumes swept (RAY_PQ_SYM_RAM, debug builds) so that different sets go
 * direct, then with every order of new positions, hash groups, windows, a
 * small dedupe arena, none of the hash and column by column, on one worker
 * and four.  Every row as the function has it, the columns in the file's
 * order (the direct ones are imported first), the symbol file the direct
 * import's size (no string twice, none lost), the null flags the direct
 * import's, and every grouped record's writeback started by its window.
 * Mixed or forced grouped, the files do not depend on the workers.  Then each
 * injected failure of a mixed import, and repeated imports keeping no
 * memory.  The default run is a subset of the matrix; PQX_FULL=1 runs all
 * of it (PQX_ROWS, PQX_GROUPS, PQX_RAM, PQX_TRACE change it; PQX_DET runs a
 * probe of its own instead). */
static test_result_t test_pq_symgrp_mixed_columns(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    enum { N = 5 };
    const char* names[N] = {"b","a","e","d","c"};
    const pq_synth_fn fns[N] = {pqx_highcard, pqx_lowcard, pqx_unique, pqx_hot, pqx_fallback};
    const unsigned flags[N] = {0, PQX_DICT | PQX_SNAPPY, PQX_SNAPPY, PQX_DICT | PQX_SNAPPY, PQX_FALLBACK};
    const char* fnames[N + 1] = {"x","b","a","e","d","c"};
    const int64_t rows = getenv("PQX_ROWS") ? atoll(getenv("PQX_ROWS")) : 6000;
    const int64_t groups = getenv("PQX_GROUPS") ? atoll(getenv("PQX_GROUPS")) : 3;
    char src[160], dir[160], ref[160], what[200], a[240], b[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqx-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqx-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pqx-%d-ref", (int)getpid());
    TEST_ASSERT_TRUE(pqx_synth(src, rows, groups, N, names, fns, flags));
    int64_t tids[N + 1];
    tids[0] = ray_sym_intern("I32", 3);
    for (int c = 1; c <= N; c++) tids[c] = ray_sym_intern("SYM", 3);
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, N + 1);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    int bad = 0;
    /* the direct import: the vocabulary's size and the null flags */
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    pq_set_symmode("direct");
    ray_t* res = pq_splayed(src, dir, types);
    pq_sym_env_clear();
    TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
    int dn[N] = {0}, gn[N] = {0};
    TEST_ASSERT_TRUE(pqx_check(dir, rows, N, names, fns, "direct", dn));
    int64_t words = pq_sym_count(dir);
    pq_remove_native(dir, fnames, N + 1);
    /* PQX_DET=1: whether the direct import's files depend on the workers
     * (one worker against four, three times), printed only */
    for (int k = 0; getenv("PQX_DET") && k < 3; k++) {
        for (int cores = 1; cores <= 4; cores += 3) {
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            pq_set_symmode("direct");
            res = pq_splayed(src, cores == 1 ? ref : dir, types);
            pq_sym_env_clear();
            TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        }
        bool same = true;
        snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
        if (!pq_same_file(a, b)) same = false;
        for (int c = 1; c <= N; c++) {
            snprintf(a, sizeof(a), "%s/%s", ref, fnames[c]); snprintf(b, sizeof(b), "%s/%s", dir, fnames[c]);
            if (!pq_same_file(a, b)) same = false;
        }
        fprintf(stderr, "  mixed_columns: direct import, 1 vs 4 workers, try %d: files %s\n", k, same ? "the same" : "differ");
        pq_remove_native(dir, fnames, N + 1); pq_remove_native(ref, fnames, N + 1);
    }
    /* the decision swept: a set of columns direct, the rest grouped (a pool
     * a worker count) */
    char seen[16][N + 1], mixram[16][32];
    int nmix = 0;
    int nseen = 0, mixed = 0;
    /* the default run sweeps on one worker; PQX_FULL=1 on one and four */
    bool full = getenv("PQX_FULL") != NULL;
    for (int cores = 1; cores <= (full ? 4 : 1); cores += 3) {
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        for (int k = 0; k < 28; k++) {   /* half powers of two from 16 KB */
            int64_t m = (int64_t)16384 << (k / 2);
            char ram[32]; snprintf(ram, sizeof(ram), "%lld", (long long)(k & 1 ? m * 181 / 128 : m));
            pq_set_env("RAY_PQ_SYM_RAM", ram);
            res = pq_traced_import(src, dir, types, trace, cap);
            pq_sym_env_clear();
            char modes[N + 1]; pqx_modes(trace, N, names, modes);
            if (getenv("PQX_TRACE") && k == 0 && cores == 1) fprintf(stderr, "%s", trace);
            snprintf(what, sizeof(what), "ram=%s cores=%d modes=%s", ram, cores, modes);
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  [%s] import failed: %s\n", what, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                char partial[240]; snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
                pq_remove_native(partial, fnames, N + 1);
                bad++; continue;
            }
            ray_release(res);
            if (!pqx_check(dir, rows, N, names, fns, what, gn)) bad++;
            if (pq_sym_count(dir) != words) { fprintf(stderr, "  [%s] symbols %lld, direct %lld\n", what, (long long)pq_sym_count(dir), (long long)words); bad++; }
            if (memcmp(gn, dn, sizeof(dn))) { fprintf(stderr, "  [%s] null flags differ from the direct import's\n", what); bad++; }
            int nd = 0, ng = 0;
            for (int c = 0; c < N; c++) { nd += modes[c] == 'D'; ng += modes[c] == 'G'; }
            if (nd && ng) mixed++;
            bool known = false;
            for (int s = 0; s < nseen; s++) if (!strcmp(seen[s], modes)) known = true;
            if (!known && nseen < 16) {
                memcpy(seen[nseen++], modes, N + 1);
                fprintf(stderr, "  mixed_columns: ram=%s modes %s (b a e d c)\n", ram, modes);
                if (nd && ng && nmix < 16) snprintf(mixram[nmix++], sizeof(mixram[0]), "%s", ram);
            }
            pq_remove_native(dir, fnames, N + 1);
        }
    }
    if (mixed < (full ? 4 : 2) || nseen < 3 || !nmix) { fprintf(stderr, "  mixed_columns: %d mixed imports, %d decisions\n", mixed, nseen); bad++; }
    if (!nmix) snprintf(mixram[nmix++], sizeof(mixram[0]), "%s", "1048576");
    /* a mixed decision with every knob of the grouped import, and forced
     * grouped: one worker's files, then four workers' the same bytes */
    const char* orders[] = {"rows","shards","freq","rowsflat"};
    for (int cores = 1; cores <= 4; cores += 3) {
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        for (int run = 0; run < 48; run++) {
            int o = run % 4, knob = (run / 4) % 4;
            bool forced = run >= 32;
            /* the default run: neither none of the hash nor the small arena
             * with six bits of it (the collision tests have them), a window a
             * task with four groups forced grouped only; PQX_FULL=1 all of it */
            if (!full && (knob >= 2 || (!forced && knob == 1))) continue;
            /* the first mixed decision of the sweep, then the last */
            const char* ram_mixed = getenv("PQX_RAM") ? getenv("PQX_RAM") : mixram[run < 16 ? 0 : nmix - 1];
            const char* window = knob & 1 ? "1" : knob == 2 ? "4096" : NULL;
            const char* bits = knob == 2 ? "0" : knob == 3 ? "6" : NULL;
            const char* groupsv = knob & 1 ? "4" : NULL;
            const char* arena = knob == 3 ? "200" : NULL;
            /* one worker's files kept, a run each, for four workers' */
            snprintf(ref, sizeof(ref), "/tmp/rayforce-pqx-%d-ref-%d", (int)getpid(), run);
            const char* out = cores == 1 ? ref : dir;
            pq_set_env("RAY_PQ_SYM_RAM", ram_mixed);
            if (forced) pq_set_symmode("grouped");
            if (o == 1) pq_set_layout("1");   /* column by column, the direct ones too */
            pq_set_env("RAY_PQ_SYM_ORDER", orders[o]);
            pq_set_env("RAY_PQ_SYM_WINDOW", window);
            pq_set_env("RAY_PQ_SYM_HASH_BITS", bits);
            pq_set_env("RAY_PQ_SYM_GROUPS", groupsv);
            pq_set_env("RAY_PQ_SYM_ARENA", arena);
            res = pq_traced_import(src, out, types, trace, cap);
            pq_sym_env_clear();
            char modes[N + 1]; pqx_modes(trace, N, names, modes);
            snprintf(what, sizeof(what), "%s %s window=%s bits=%s groups=%s arena=%s cores=%d modes=%s", forced ? "forced" : "auto",
                     orders[o], window ? window : "-", bits ? bits : "-", groupsv ? groupsv : "-", arena ? arena : "-", cores, modes);
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  [%s] import failed: %s\n", what, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                char partial[240]; snprintf(partial, sizeof(partial), "%s.parquet-partial", out);
                pq_remove_native(partial, fnames, N + 1);
                bad++; continue;
            }
            ray_release(res);
            if (!forced && (!strchr(modes, 'D') || !strchr(modes, 'G'))) { fprintf(stderr, "  [%s] not a mixed decision\n", what); bad++; }
            /* every record's writeback started by its window: exactly the
             * records' bytes where a window's records lie side by side */
            int gpasses = 0;
            double recb = pq_trace_sum(trace, "rec_bytes", &gpasses), wbb = pq_trace_sum(trace, "wb_bytes", NULL);
            if (gpasses < 2 || !(o == 0 || o == 3 ? wbb == recb : wbb >= recb)) {
                fprintf(stderr, "  [%s] %d grouped passes, rec_bytes %.0f, wb_bytes %.0f\n", what, gpasses, recb, wbb);
                bad++;
            }
            if (!pqx_check(out, rows, N, names, fns, what, gn)) bad++;
            if (pq_sym_count(out) != words) { fprintf(stderr, "  [%s] symbols %lld, direct %lld\n", what, (long long)pq_sym_count(out), (long long)words); bad++; }
            if (memcmp(gn, dn, sizeof(dn))) { fprintf(stderr, "  [%s] null flags differ from the direct import's\n", what); bad++; }
            if (cores > 1) {
                bool same = true;
                snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
                if (!pq_same_file(a, b)) same = false;
                for (int c = 1; c <= N; c++) {
                    snprintf(a, sizeof(a), "%s/%s", ref, fnames[c]); snprintf(b, sizeof(b), "%s/%s", dir, fnames[c]);
                    if (!pq_same_file(a, b)) same = false;
                }
                /* the direct passes of a mixed import too: their dictionaries
                 * are interned in row-group order first (pq_seed_dicts) */
                if (!same) { fprintf(stderr, "  [%s] files differ from one worker's\n", what); bad++; }
                pq_remove_native(dir, fnames, N + 1);
                pq_remove_native(ref, fnames, N + 1);
            }
        }
    }
    /* a mixed decision failing in each step of its grouped passes (a direct
     * pass before them): an error, nothing published, and on one worker no
     * memory kept, run after run (the heap's and the system allocator's
     * bytes after the second run and the last: the third, the fifth with
     * PQX_FULL=1); then the import itself as many times */
    const char* steps[] = {"r1","p2","load","reload","r2","write","settle","cancel",NULL};
    char partial[240]; snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    for (int i = 0; i < 9; i++) {
        size_t base = 0, sbase = 0;
        int runs = full ? 5 : 3;   /* the memory compared after the second and the last */
        for (int k = 0; k < runs; k++) {
            pq_set_env("RAY_PQ_SYM_RAM", mixram[nmix - 1]);
            pq_set_env("RAY_PQ_SYM_WINDOW", "1");
            pq_set_env("RAY_PQ_SYM_INJECT", steps[i]);
            res = pq_splayed(src, dir, types);
            pq_sym_env_clear();
            bool failed = !res || RAY_IS_ERR(res);
            bool cancel = failed && res && !strcmp(ray_err_code(res), "cancel");
            if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
            ray_clear_interrupt();
            bool published = access(dir, F_OK) == 0;
            if (failed != (steps[i] != NULL) || (steps[i] && published) || cancel != (i == 7)) {
                fprintf(stderr, "  mixed_columns: inject %s: failed=%d cancel=%d published=%d\n", steps[i] ? steps[i] : "none",
                        failed, cancel, published);
                bad++;
            }
            pq_remove_native(partial, fnames, N + 1);
            pq_remove_native(dir, fnames, N + 1);
            ray_mem_stats_t st; ray_mem_stats(&st);
            if (k == 1) { base = st.bytes_allocated; sbase = st.sys_current; }
            if (k == runs - 1 && (st.bytes_allocated > base + 512 || st.sys_current > sbase + (8u << 10))) {
                fprintf(stderr, "  mixed_columns: inject %s: heap %+lld B sys %+lld B\n", steps[i] ? steps[i] : "none",
                        (long long)st.bytes_allocated - (long long)base, (long long)st.sys_current - (long long)sbase);
                bad++;
            }
        }
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types); unlink(src);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Skeptic probes (pqio round 3).  The column files and .sym of two imports,
 * byte for byte; the ones that differ named. */
static bool sk_files_same(const char* ref, const char* dir, const char* const* fnames, int n) {
    char a[240], b[240];
    snprintf(a, sizeof(a), "%s/.sym", ref); snprintf(b, sizeof(b), "%s/.sym", dir);
    bool same = pq_same_file(a, b);
    if (!same) fprintf(stderr, "    differs: .sym\n");
    for (int c = 0; c < n; c++) {
        snprintf(a, sizeof(a), "%s/%s", ref, fnames[c]); snprintf(b, sizeof(b), "%s/%s", dir, fnames[c]);
        if (!pq_same_file(a, b)) { same = false; fprintf(stderr, "    differs: %s\n", fnames[c]); }
    }
    return same;
}
/* The memory (RAY_PQ_SYM_RAM) that makes p and q (dictionary columns) direct
 * and the import grouped: from a forced direct import's trace, sixty-four
 * times the larger bound, the text past a quarter of it.  0 when none fits. */
static int64_t sk_mixed_ram(const char* src, const char* dir, ray_t* types, const char* const* fnames, int nf,
                            char* trace, size_t cap, int64_t* words) {
    pq_set_symmode("direct");
    ray_t* res = pq_traced_import(src, dir, types, trace, cap);
    pq_sym_env_clear();
    bool ok = res && !RAY_IS_ERR(res);
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    if (words) *words = ok ? pq_sym_count(dir) : -1;
    pq_remove_native(dir, (const char**)fnames, nf);
    double bp = pq_trace_line_num(trace, "parquet symcol: col=p ", "vocab_bytes");
    double bq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
    double text = pq_trace_sum(trace, "text_bytes", NULL);
    /* an unbounded column (a chunk of no size: never direct) sets nothing */
    if (bp >= 0x1p62) bp = 0;
    if (bq >= 0x1p62) bq = 0;
    double big = bp > bq ? bp : bq;
    int64_t sram = (int64_t)(big * 64) + 1024;
    fprintf(stderr, "  sk: bounds p %.0f q %.0f text %.0f -> ram %lld\n", bp, bq, text, (long long)sram);
    return big > 0 && (double)sram / 4 < text ? sram : 0;
}
/* A mixed import (p, q dictionary columns direct and seeded, u grouped) and,
 * without u, an import every column of which qualifies (direct throughout,
 * seeded), on 1, 2, 4 and 8 workers, and with the direct passes' row groups
 * reversed on 1, 4 and 8: every run the same files as one worker's. */
static test_result_t test_pq_sk_mixed_workers(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk3w-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk3w-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-sk3w-%d-ref", (int)getpid());
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_card100, pqx_unique};
    unsigned fl[3] = {PQX_DICT | PQX_SNAPPY, PQX_DICT, 0};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    int bad = 0;
    for (int v = 0; v < 2; v++) {
    int n = v ? 2 : 3;
    /* all-direct: ten times the rows, the ids' text past a quarter of the
     * memory that keeps the dictionaries' bounds within a sixty-fourth */
    const int64_t rows = v ? 240000 : 24000;
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, n + 1);
    TEST_ASSERT_TRUE(pqx_synth(src, rows, 6, n, nm, fns, fl));
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t words = 0;
    int64_t sram = sk_mixed_ram(src, dir, types, fnames, n + 1, trace, cap, &words);
    TEST_ASSERT_TRUE(sram > 0);
    char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
    static const struct { int cores; bool rev; } runs[] = {{1,false},{2,false},{4,false},{8,false},{1,true},{4,true},{8,true}};
    for (size_t k = 0; k < sizeof(runs) / sizeof(runs[0]); k++) {
        const char* out = k ? dir : ref;
        TEST_ASSERT_EQ_I(pq_pool(runs[k].cores), RAY_OK);
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        if (runs[k].rev) pq_set_env("RAY_PQ_DIRECT_REVERSE", "1");
        ray_t* res = pq_traced_import(src, out, types, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        char what[64]; snprintf(what, sizeof(what), "sk workers %s %d%s", v ? "all-direct" : "mixed", runs[k].cores, runs[k].rev ? " rev" : "");
        if (!pqx_check(out, rows, n, nm, fns, what, NULL)) bad++;
        bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
        bool qd = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
        bool ug = v || pq_trace_line_has(trace, "parquet symcol: col=u ", " mode=grouped");
        bool seeded = strstr(trace, "parquet symseed:") != NULL;
        bool same = !k || sk_files_same(ref, out, fnames + 1, n);
        fprintf(stderr, "  [%s] p %s q %s u %s%s, %lld symbols (direct %lld)%s\n", what, pd ? "D" : "G", qd ? "D" : "G",
                v ? "-" : ug ? "G" : "D", seeded ? " seeded" : "", (long long)pq_sym_count(out), (long long)words, same ? "" : ", FILES DIFFER");
        /* honest dictionaries: the seeding saw every string */
        if (pq_trace_line_num(trace, "parquet symdirect:", "seed_miss") != 0) bad++;
        if (!pd || !qd || !ug || !seeded || !same || pq_sym_count(out) != words) bad++;
        if (k) pq_remove_native(dir, fnames, n + 1);
    }
    pq_remove_native(ref, fnames, n + 1);
    unlink(src);
    ray_release(types);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Footers that would make a chunk look dictionary-only when it is not: 1, a
 * total_uncompressed_size of 0, a chunk of rows of no size: unsure, so q
 * goes grouped and every run writes one worker's files; 0, encoding stats
 * that leave out its PLAIN pages (a writer's fallback past the dictionary;
 * malformed, and only the pages themselves would tell): q goes direct and
 * seeded, and the trace counts the strings its passes add that the seeding
 * did not see (seed_miss, their positions the workers').  Values right in
 * both; whether the files differ is printed. */
static test_result_t test_pq_sk_lying_stats(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk3l-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk3l-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-sk3l-%d-ref", (int)getpid());
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    const int64_t rows = 48000;
    int bad = 0;
    for (int v = 0; v < 2; v++) {
    snprintf(src, sizeof(src), "/tmp/rayforce-sk3l-%d-%d.parquet", (int)getpid(), v);
    pq_synth_fn fns[3] = {pqx_lowcard, v ? pqx_hot : pqx_late, pqx_unique};   /* hot: dictionaries that differ by row group */
    unsigned fl[3] = {PQX_DICT | PQX_SNAPPY, v ? PQX_DICT | PQX_ZERORAW : PQX_FALLBACK | PQX_LIESTATS, 0};
    TEST_ASSERT_TRUE(pqx_synth(src, rows, 6, 3, nm, fns, fl));
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t words = 0;
    int64_t sram = sk_mixed_ram(src, dir, types, fnames, 4, trace, cap, &words);
    double bq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
    double donly = pq_trace_line_num(trace, "parquet symcol: col=q ", "dict_only");
    TEST_ASSERT_TRUE(sram > 0);
    char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
    static const struct { int cores; bool rev; } runs[] = {{1,false},{4,false},{8,false},{1,true}};
    int differ = 0;
    for (size_t k = 0; k < sizeof(runs) / sizeof(runs[0]); k++) {
        const char* out = k ? dir : ref;
        TEST_ASSERT_EQ_I(pq_pool(runs[k].cores), RAY_OK);
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        if (runs[k].rev) pq_set_env("RAY_PQ_DIRECT_REVERSE", "1");
        ray_t* res = pq_traced_import(src, out, types, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        char what[64]; snprintf(what, sizeof(what), "sk lying %s %d%s", v ? "raw=0" : "stats", runs[k].cores, runs[k].rev ? " rev" : "");
        if (!pqx_check(out, rows, 3, nm, fns, what, NULL)) bad++;
        bool qd = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
        bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
        double miss = pq_trace_line_num(trace, "parquet symdirect:", "seed_miss");
        bool same = !k || sk_files_same(ref, out, fnames + 1, 3);
        if (!same) differ++;
        char sym[200]; snprintf(sym, sizeof(sym), "%s/.sym", out);
        FILE* f = fopen(sym, "rb"); long size = -1;
        if (f) { fseek(f, 0, SEEK_END); size = ftell(f); fclose(f); }
        fprintf(stderr, "  [%s] q %s (dict_only %.0f, bound %.0f B), seed_miss %.0f, .sym %ld B, %lld symbols%s\n", what,
                qd ? "direct" : "grouped", donly, bq, miss, size, (long long)pq_sym_count(out), same ? "" : ", FILES DIFFER from one worker's");
        if (!pd || pq_sym_count(out) != words) bad++;
        if (v && (qd || donly != 0 || bq < 0x1p62 || miss != 0 || !same)) bad++;   /* unsure: unbounded */
        if (!v && (!qd || miss <= 0)) bad++;
        if (k) pq_remove_native(dir, fnames, 4);
    }
    fprintf(stderr, "  sk lying %s: %d of %d runs differ from one worker's files\n", v ? "raw=0" : "stats", differ,
            (int)(sizeof(runs) / sizeof(runs[0])) - 1);
    pq_remove_native(ref, fnames, 4);
    if (getenv("SK_KEEP")) fprintf(stderr, "  sk lying: kept %s (RAY_PQ_SYM_RAM=%s)\n", src, ramv); else unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A row group of no rows amid the others, written as pyarrow writes one (a
 * dictionary column's chunk an empty dictionary page and data_page_offset
 * 0): nothing to decode, so it neither unbounds a dictionary column nor
 * stops its seeding.  p and q go direct and seeded, u grouped, on one and
 * four workers alike; and a small file of the same make goes direct. */
static test_result_t test_pq_symgrp_empty_group(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqeg-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqeg-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pqeg-%d-ref", (int)getpid());
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_card100, pqx_unique};
    unsigned fl[3] = {PQX_DICT | PQX_SNAPPY, PQX_DICT, 0};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    const int64_t rows = 24000;
    pqx_empty = 3;
    bool made = pqx_synth(src, rows, 7, 3, nm, fns, fl);
    pqx_empty = -1;
    TEST_ASSERT_TRUE(made);
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t words = 0;
    int64_t sram = sk_mixed_ram(src, dir, types, fnames, 4, trace, cap, &words);
    double op = pq_trace_line_num(trace, "parquet symcol: col=p ", "dict_only");
    double oq = pq_trace_line_num(trace, "parquet symcol: col=q ", "dict_only");
    TEST_ASSERT_TRUE(sram > 0);
    int bad = 0;
    if (op != 1 || oq != 1) { fprintf(stderr, "  empty group: dict_only p %.0f q %.0f\n", op, oq); bad++; }
    char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
    static const int cores[] = {1, 4};
    for (size_t k = 0; k < sizeof(cores) / sizeof(cores[0]); k++) {
        const char* out = k ? dir : ref;
        TEST_ASSERT_EQ_I(pq_pool(cores[k]), RAY_OK);
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        ray_error_clear();
        ray_t* res = pq_traced_import(src, out, types, trace, cap);
        pq_sym_env_clear();
        bool ok = res && !RAY_IS_ERR(res);
        if (!ok) fprintf(stderr, "  empty group %d: %s\n", cores[k], ray_error_msg() ? ray_error_msg() : "(no message)");
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        TEST_ASSERT_TRUE(ok);
        char what[64]; snprintf(what, sizeof(what), "empty group %d", cores[k]);
        if (!pqx_check(out, rows, 3, nm, fns, what, NULL)) bad++;
        bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
        bool qd = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
        bool ug = pq_trace_line_has(trace, "parquet symcol: col=u ", " mode=grouped");
        bool seeded = strstr(trace, "parquet symseed:") != NULL;
        double miss = pq_trace_line_num(trace, "parquet symdirect:", "seed_miss");
        bool same = !k || sk_files_same(ref, out, fnames + 1, 3);
        fprintf(stderr, "  [%s] p %s q %s u %s%s, seed_miss %.0f, %lld symbols (direct %lld)%s\n", what, pd ? "D" : "G",
                qd ? "D" : "G", ug ? "G" : "D", seeded ? " seeded" : "", miss, (long long)pq_sym_count(out), (long long)words,
                same ? "" : ", FILES DIFFER");
        if (!pd || !qd || !ug || !seeded || miss != 0 || !same || pq_sym_count(out) != words) bad++;
        if (k) pq_remove_native(dir, fnames, 4);
    }
    pq_remove_native(ref, fnames, 4);
    /* nor does its chunk of u, PLAIN and of no size (no page), make a small
     * file's text unbounded: the import goes direct throughout */
    pqx_empty = 3;
    made = pqx_synth(src, 2400, 7, 3, nm, fns, fl);
    pqx_empty = -1;
    TEST_ASSERT_TRUE(made);
    pq_set_env("RAY_PQ_SYM_RAM", "16777216");
    ray_t* res = pq_traced_import(src, dir, types, trace, cap);
    pq_sym_env_clear();
    TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
    if (!pqx_check(dir, 2400, 3, nm, fns, "empty group, small", NULL)) bad++;
    bool ud = pq_trace_line_has(trace, "parquet symcol: col=u ", " mode=direct");
    if (!ud) { fprintf(stderr, "  empty group, small: u grouped\n"); bad++; }
    pq_remove_native(dir, fnames, 4);
    unlink(src);
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A mixed import over a degenerate hash (RAY_PQ_SYM_HASH_BITS=0: every
 * string of the grouped column in one hash group, each new one compared
 * with those before it): p and q direct and seeded, u grouped (PLAIN, few
 * distinct strings, which keeps the compares few under the sanitizers), on
 * one worker and on two: the same files, every row right. */
static test_result_t test_pq_symgrp_degenerate_hash(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqdh-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pqdh-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pqdh-%d-ref", (int)getpid());
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_card100, pqx_lowcard};
    unsigned fl[3] = {PQX_DICT | PQX_SNAPPY, PQX_DICT, 0};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    const int64_t rows = 18000;
    TEST_ASSERT_TRUE(pqx_synth(src, rows, 6, 3, nm, fns, fl));
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
    int64_t words = 0;
    int64_t sram = sk_mixed_ram(src, dir, types, fnames, 4, trace, cap, &words);
    TEST_ASSERT_TRUE(sram > 0);
    char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
    int bad = 0;
    for (int cores = 1; cores <= 2; cores++) {
        const char* out = cores == 1 ? ref : dir;
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        pq_set_env("RAY_PQ_SYM_HASH_BITS", "0");
        ray_t* res = pq_traced_import(src, out, types, trace, cap);
        pq_sym_env_clear();
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        char what[64]; snprintf(what, sizeof(what), "degenerate hash %d", cores);
        if (!pqx_check(out, rows, 3, nm, fns, what, NULL)) bad++;
        bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
        bool qd = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
        bool ug = pq_trace_line_has(trace, "parquet symcol: col=u ", " mode=grouped");
        bool seeded = strstr(trace, "parquet symseed:") != NULL;
        double collisions = pq_trace_sum(trace, "collisions", NULL);
        bool same = cores == 1 || sk_files_same(ref, out, fnames + 1, 3);
        fprintf(stderr, "  [%s] p %s q %s u %s%s, %.0f collisions, %lld symbols (direct %lld)%s\n", what, pd ? "D" : "G",
                qd ? "D" : "G", ug ? "G" : "D", seeded ? " seeded" : "", collisions, (long long)pq_sym_count(out),
                (long long)words, same ? "" : ", FILES DIFFER");
        if (!pd || !qd || !ug || !seeded || collisions <= 0 || !same || pq_sym_count(out) != words) bad++;
    }
    pq_remove_native(dir, fnames, 4);
    pq_remove_native(ref, fnames, 4);
    unlink(src);
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Whether the file at `path` holds the n bytes `s`: 1, 0, -1 when it
 * cannot be read. */
static int pq_file_has(const char* path, const char* s, size_t n) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    char buf[65536 + 256];
    size_t keep = 0, got;
    int found = 0;
    while (!found && n && (got = fread(buf + keep, 1, sizeof(buf) - keep, f)) > 0) {
        size_t have = keep + got;
        for (size_t i = 0; !found && i + n <= have; i++) found = !memcmp(buf + i, s, n);
        keep = have < n - 1 ? have : n - 1;   /* a match across the read boundary */
        memmove(buf, buf + have - keep, keep);
    }
    fclose(f);
    return found;
}
/* A dictionary column the reader cannot decode: a codec it does not take
 * (ZSTD, 6), a dictionary page of an encoding it does not know (3), or one
 * whose checksum (a file written with page CRCs) its bytes no longer match,
 * a byte of its first string flipped.  The import reports the decoder's own
 * reason and the column, forced direct and as a mixed import whose
 * dictionary column is seeded first (the error then the seeding's, the same
 * words); nothing is published, and the symbol file the failed import
 * leaves in its staging directory holds no string of the page gone bad,
 * but row group 0's (the seeding fails at the bad page, the last row
 * group's).  The direct import on one worker, two and four: the message
 * the same whichever worker read the bad page.  And a
 * dictionary column whose checksums hold imports both ways, the mixed import
 * seeded, every row and the vocabulary the direct import's. */
static test_result_t test_pq_sk_codec_message(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], partial[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk3c-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk3c-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_card100, pqx_unique};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(2), RAY_OK);
    int bad = 0;
    static const struct { unsigned flags; const char* want; } cases[] = {
        {PQX_DICT | PQX_ZSTD, "unsupported compression codec"},
        {PQX_DICT | PQX_BADDICT, "invalid dictionary page"},
        {PQX_DICT | PQX_CRC | PQX_CRCFLIP, "page checksum mismatch"},
        {PQX_DICT | PQX_CRC, NULL},   /* checksums that hold: imported both ways, the mixed one seeded */
    };
    /* the first string of row group 0's dictionary of p (row 0 is null) */
    char g0buf[256]; uint32_t g0len = 0;
    const char* g0 = pqx_lowcard(1, g0buf, &g0len);
    for (size_t v = 0; v < sizeof(cases) / sizeof(cases[0]); v++) {
        unsigned fl[3] = {cases[v].flags, PQX_DICT, 0};
        TEST_ASSERT_TRUE(pqx_synth(src, 24000, 6, 3, nm, fns, fl));
        int64_t words = -1;
        int64_t sram = sk_mixed_ram(src, dir, types, fnames, 4, trace, cap, &words);
        pq_remove_native(partial, fnames, 4);
        TEST_ASSERT_TRUE(sram > 0);
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
        char first[256] = "";
        /* direct on one worker, two and four (the bad page read by any of
         * them), then mixed on two */
        for (int run = 0; run < 4; run++) {
            bool mixed = run == 3;
            int cores = mixed ? 2 : 1 << run;
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            if (mixed) pq_set_env("RAY_PQ_SYM_RAM", ramv); else pq_set_symmode("direct");
            ray_error_clear();
            /* a failed import removes its staging (#1298): the bad page's
             * case keeps it, to read what the seeding put in its .sym */
            if (cases[v].flags & PQX_CRCFLIP) ray_parquet_test_unstage_keep(true);
            ray_t* res = pq_traced_import(src, dir, types, trace, cap);
            ray_parquet_test_unstage_keep(false);
            pq_sym_env_clear();
            const char* msg = ray_error_msg();
            bool failed = !res || RAY_IS_ERR(res);
            bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
            if (!cases[v].want) {
                bool ok = !failed && pqx_check(dir, 24000, 3, nm, fns, mixed ? "sk codec crc mixed" : "sk codec crc direct", NULL);
                bool seeded = strstr(trace, "parquet symseed:") != NULL;
                double entries = pq_trace_line_num(trace, "parquet symseed:", "entries");
                double miss = pq_trace_line_num(trace, "parquet symdirect:", "seed_miss");
                fprintf(stderr, "  sk codec %zu %s %d: %s%s, seeded %.0f entries, seed_miss %.0f, %lld symbols (direct %lld)\n", v,
                        mixed ? "mixed" : "direct", cores, ok ? "imported" : "FAILED: ", ok ? "" : msg ? msg : "(no message)",
                        seeded ? entries : 0.0, miss, (long long)pq_sym_count(dir), (long long)words);
                if (!ok || !pd || pq_sym_count(dir) != words) bad++;
                if (mixed && (!seeded || entries <= 0 || miss != 0)) bad++;
                if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
                pq_remove_native(partial, fnames, 4); pq_remove_native(dir, fnames, 4);
                continue;
            }
            fprintf(stderr, "  sk codec %zu %s %d: %s: %s%s\n", v, mixed ? "mixed" : "direct", cores, failed ? "failed" : "imported",
                    msg ? msg : "(no message)", mixed ? "" : pd ? " (p direct)" : " (p grouped)");
            /* every import fails in its seeding (the direct ones' too, since
             * #1681): the seeding checks what it interns as the decoder would
             * (no page the pass then refuses is interned first: no symseed
             * line) */
            if (!failed || !msg || !strstr(msg, cases[v].want) || !strstr(msg, "(column p)") || (!mixed && !pd)) bad++;
            if (!run && msg) snprintf(first, sizeof(first), "%s", msg);
            if (run && (!msg || strcmp(first, msg))) bad++;   /* the same words on any worker, and seeding */
            if (mixed && strstr(trace, "parquet symseed:")) bad++;
            if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
            if (access(dir, F_OK) == 0) { fprintf(stderr, "  sk codec %zu: published\n", v); bad++; }
            if (cases[v].flags & PQX_CRCFLIP) {
                char sym[300]; snprintf(sym, sizeof(sym), "%s/.sym", partial);
                int has = pqx_flipped_len ? pq_file_has(sym, pqx_flipped, pqx_flipped_len) : 1;
                fprintf(stderr, "  sk codec %zu %s %d: the staged .sym %s\n", v, mixed ? "mixed" : "direct", cores,
                        has < 0 ? "is not there" : has ? "HOLDS the bad page's string" : "holds no string of the bad page");
                if (has > 0) bad++;
                /* and the seeding failed where the bad page is, the last row group:
                 * row group 0's dictionaries, good, went in before it */
                int got0 = mixed && g0 ? pq_file_has(sym, g0, g0len) : 1;
                if (mixed) fprintf(stderr, "  sk codec %zu mixed: row group 0's strings %s\n", v, got0 > 0 ? "seeded" : "NOT seeded");
                if (got0 <= 0) bad++;
            }
            pq_remove_native(partial, fnames, 4); pq_remove_native(dir, fnames, 4);
        }
        if (getenv("SK_KEEP")) fprintf(stderr, "  sk codec: kept %s\n", src); else unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A footer whose total_uncompressed_size is out of all proportion (INT64_MAX
 * - 4096) on a PLAIN symbol column, next to a dictionary column, imported
 * with memory that makes the import grouped: the dictionary column direct
 * and seeded, the PLAIN one grouped, every row right.  Run in a child
 * process of its own (test_child_spawn, a pool of no workers) whose exit
 * says whether the import got through the bound's arithmetic and the
 * decision. */
/* Child (test_child_spawn) of test_pq_sk_huge_raw: import `src` into `dir`
 * with a pool of no worker threads, grouped by the memory assumed (run 0)
 * or forced direct (run 1, the reference), and check every row; 0 when
 * both held. */
int pq_child_sk_huge_raw(int argc, char** argv) {
#if !defined(DEBUG) || defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    (void)argc; (void)argv;
    return 125;
#else
    if (argc != 3) return 2;
    pq_setup();
    pq_sym_env_clear();
    if (pq_pool(1) != RAY_OK) return 2;   /* no worker threads */
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_highcard, pqx_unique};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    int run = atoi(argv[2]);
    if (run) pq_set_symmode("direct"); else pq_set_env("RAY_PQ_SYM_RAM", "1073741824");
    ray_t* res = pq_splayed(argv[0], argv[1], types);
    bool ok = res && !RAY_IS_ERR(res);
    const char* msg = ray_error_msg();
    fprintf(stderr, "  sk huge raw (%s, child): %s%s%s\n", run ? "direct" : "auto, 1 GB", ok ? "imported" : "failed: ",
            ok ? "" : (res ? ray_err_code(res) : "null"), ok ? "" : (msg ? msg : ""));
    if (ok) ok = pqx_check(argv[1], 20000, 3, nm, fns, "sk huge raw", NULL);
    fflush(stderr);
    return ok ? 0 : 1;
#endif
}

static test_result_t test_pq_sk_huge_raw(void) {
#if !defined(DEBUG) || defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    SKIP("the memory the decision assumes is a debug-build knob; fork");
#else
    pq_sym_env_clear();
    char src[160], dir[160], partial[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk3h-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk3h-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_highcard, pqx_unique};
    unsigned fl[3] = {PQX_DICT, PQX_HUGERAW, 0};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    /* five row groups: an odd count of wrapped per-chunk bounds sums negative */
    const int64_t rows = 20000;
    TEST_ASSERT_TRUE(pqx_synth(src, rows, 5, 3, nm, fns, fl));
    int bad = 0;
    for (int run = 0; run < 2; run++) {
        /* 0: grouped by the memory assumed (seeding, the direct caps);
         * 1: forced direct, the reference */
        const char* args[] = { src, dir, run ? "1" : "0", NULL };
        int rc = test_child_run("parquet/sk_huge_raw", args);
        bool clean = rc == 0;
        fprintf(stderr, "  sk huge raw %s: child status %d\n", run ? "direct" : "auto", rc);
        if (!clean) bad++;
        (void)ray_test_rm_rf(partial); (void)ray_test_rm_rf(dir);
        (void)fnames;
    }
    if (getenv("SK_KEEP")) fprintf(stderr, "  sk huge raw: kept %s\n", src); else unlink(src);
    ray_pool_destroy();
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* Skeptic probes (pqio round 4).  A column whose chunks have no size
 * (total_uncompressed_size 0: unsure, unbounded by pq_chunk_vocab) beside a
 * small honest dictionary column, in a file whose sized text is within a
 * quarter of the memory assumed.  The unsure column should go grouped, as
 * the per-column rule has it, whatever the other columns' text: 0, q a
 * dictionary of a hundred strings, 16 MB assumed; 1 and 2, q PLAIN unique
 * 88-byte strings (100,000 rows, 8.8 MB of them), 1 MB assumed, with its
 * sizes honest (1: the control, grouped) and of no size (2). */
static test_result_t test_pq_sk4_unsure_small_text(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk4u-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk4u-%d", (int)getpid());
    const char* fnames[3] = {"x","p","q"};
    const char* nm[2] = {"p","q"};
    int64_t tids[3] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(2), RAY_OK);
    int bad = 0;
    for (int v = 0; v < 3; v++) {
        pq_synth_fn fns[2] = {pqx_lowcard, v ? pqx_unique : pqx_card100};
        unsigned fl[2] = {PQX_DICT | PQX_SNAPPY, v == 0 ? PQX_DICT | PQX_ZERORAW : v == 1 ? 0u : (unsigned)PQX_ZERORAW};
        const int64_t rows = v ? 100000 : 24000;
        const char* ram = v ? "1048576" : "16777216";
        TEST_ASSERT_TRUE(pqx_synth(src, rows, 6, 2, nm, fns, fl));
        pq_set_env("RAY_PQ_SYM_RAM", ram);
        ray_t* res = pq_traced_import(src, dir, types, trace, cap);
        pq_sym_env_clear();
        bool ok = res && !RAY_IS_ERR(res);
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        char what[32]; snprintf(what, sizeof(what), "sk4 unsure %d", v);
        if (!ok || !pqx_check(dir, rows, 2, nm, fns, what, NULL)) bad++;
        bool qg = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=grouped");
        double vq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
        double dq = pq_trace_line_num(trace, "parquet symcol: col=q ", "dict_only");
        double tq = pq_trace_line_num(trace, "parquet symcol: col=q ", "text_bytes");
        double text = pq_trace_sum(trace, "text_bytes", NULL);
        double tab = pq_trace_line_num(trace, "parquet symimp:", "tab_mb");
        double rec = pq_trace_line_num(trace, "parquet symimp:", "rec_mb");
        fprintf(stderr, "  [%s] text %.0f B (q %.0f) of %s B assumed, q vocab %.3g B dict_only %.0f: q %s;"
                " import dictionary tab_mb %.1f rec_mb %.1f\n", what, text, tq, ram, vq, dq,
                qg ? "grouped" : "DIRECT", tab, rec);
        if (!qg) bad++;
        pq_remove_native(dir, fnames, 3);
        if (v == 2 && getenv("SK_KEEP")) fprintf(stderr, "  sk4 unsure: kept %s\n", src); else unlink(src);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A mixed import (p, q direct and seeded, u grouped) and an all-direct one
 * (no u) over a file with a zero-row group (pyarrow's layout) and a row
 * group whose q chunk holds nulls only (an empty dictionary page, ids of no
 * value): on 1, 2, 4 and 8 workers, the direct passes reversed on 1, 4 and
 * 8; every run the same files as one worker's, every row right, the
 * seeding seeing every string. */
static int64_t sk4_null_lo = 0, sk4_null_hi = 0;
static const char* sk4_nullgrp(int64_t r, char* buf, uint32_t* len) {
    if (r >= sk4_null_lo && r < sk4_null_hi) return NULL;
    return pqx_card100(r, buf, len);
}
static test_result_t test_pq_sk4_null_group_workers(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], ref[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk4n-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk4n-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-sk4n-%d-ref", (int)getpid());
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, sk4_nullgrp, pqx_unique};
    unsigned fl[3] = {PQX_DICT | PQX_SNAPPY, PQX_DICT, 0};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    int bad = 0;
    for (int v = 0; v < 2; v++) {
        int n = v ? 2 : 3;
        const int64_t rows = v ? 240000 : 24000;
        /* seven row groups, the fourth (3) of no rows: group 2 is rows [2/6, 3/6) */
        sk4_null_lo = rows * 2 / 6; sk4_null_hi = rows * 3 / 6;
        ray_t* types = ray_vec_from_raw(RAY_SYM, tids, n + 1);
        pqx_empty = 3;
        bool made = pqx_synth(src, rows, 7, n, nm, fns, fl);
        pqx_empty = -1;
        TEST_ASSERT_TRUE(made);
        TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
        int64_t words = 0;
        int64_t sram = sk_mixed_ram(src, dir, types, fnames, n + 1, trace, cap, &words);
        TEST_ASSERT_TRUE(sram > 0);
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
        static const struct { int cores; bool rev; } runs[] = {{1,false},{2,false},{4,false},{8,false},{1,true},{4,true},{8,true}};
        for (size_t k = 0; k < sizeof(runs) / sizeof(runs[0]); k++) {
            const char* out = k ? dir : ref;
            TEST_ASSERT_EQ_I(pq_pool(runs[k].cores), RAY_OK);
            pq_set_env("RAY_PQ_SYM_RAM", ramv);
            if (runs[k].rev) pq_set_env("RAY_PQ_DIRECT_REVERSE", "1");
            ray_t* res = pq_traced_import(src, out, types, trace, cap);
            pq_sym_env_clear();
            bool ok = res && !RAY_IS_ERR(res);
            if (!ok) fprintf(stderr, "  sk4 null group: %s\n", ray_error_msg() ? ray_error_msg() : "(no message)");
            if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
            TEST_ASSERT_TRUE(ok);
            char what[64]; snprintf(what, sizeof(what), "sk4 null group %s %d%s", v ? "all-direct" : "mixed", runs[k].cores, runs[k].rev ? " rev" : "");
            int nulls[3] = {0, 0, 0};
            if (!pqx_check(out, rows, n, nm, fns, what, nulls)) bad++;
            bool pd = pq_trace_line_has(trace, "parquet symcol: col=p ", " mode=direct");
            bool qd = pq_trace_line_has(trace, "parquet symcol: col=q ", " mode=direct");
            bool ug = v || pq_trace_line_has(trace, "parquet symcol: col=u ", " mode=grouped");
            bool seeded = strstr(trace, "parquet symseed:") != NULL;
            double miss = pq_trace_line_num(trace, "parquet symdirect:", "seed_miss");
            bool same = !k || sk_files_same(ref, out, fnames + 1, n);
            /* the grouped pass's first reservation gave the shard tables back
             * (no lookup in flight there): the trace's index bytes are none */
            double ikb = v ? 0 : pq_trace_line_num(trace, "parquet symgrp:", "imp_index_kb");
            fprintf(stderr, "  [%s] p %s q %s u %s%s, seed_miss %.0f, q nulls %d, imp_index_kb %.0f, %lld symbols (direct %lld)%s\n", what,
                    pd ? "D" : "G", qd ? "D" : "G", v ? "-" : ug ? "G" : "D", seeded ? " seeded" : "", miss, nulls[1], ikb,
                    (long long)pq_sym_count(out), (long long)words, same ? "" : ", FILES DIFFER");
            if (!pd || !qd || !ug || !seeded || miss != 0 || !same || !nulls[1] || ikb != 0 || pq_sym_count(out) != words) bad++;
            if (k) pq_remove_native(dir, fnames, n + 1);
        }
        pq_remove_native(ref, fnames, n + 1);
        unlink(src);
        ray_release(types);
    }
    ray_pool_destroy();
    ray_sys_free(trace);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* A dictionary column (p) whose data_page_offset does not point at its
 * first data page: past the file's data (0), one byte into its dictionary
 * page (1).  The decoder reads a chunk from its dictionary page for
 * total_compressed_size bytes and never uses that offset, so the forced
 * direct import takes the file.  The mixed import (p direct and seeded, u
 * grouped) should take it too, or fail as the decoder would. */
static test_result_t test_pq_sk4_data_offset(void) {
#if !defined(DEBUG)
    SKIP("the memory the decision assumes is a debug-build knob");
#else
    pq_sym_env_clear();
    char src[160], dir[160], partial[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk4d-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk4d-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    const char* fnames[4] = {"x","p","q","u"};
    const char* nm[3] = {"p","q","u"};
    pq_synth_fn fns[3] = {pqx_lowcard, pqx_card100, pqx_unique};
    int64_t tids[4] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 4);
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    TEST_ASSERT_EQ_I(pq_pool(2), RAY_OK);
    int bad = 0;
    for (int v = 0; v < 2; v++) {
        unsigned fl[3] = {PQX_DICT | (v ? (unsigned)PQX_INDICT : (unsigned)PQX_FARDATA), PQX_DICT, 0};
        const int64_t rows = 24000;
        TEST_ASSERT_TRUE(pqx_synth(src, rows, 6, 3, nm, fns, fl));
        /* forced direct: no seeding */
        pq_set_symmode("direct");
        ray_error_clear();
        ray_t* res = pq_traced_import(src, dir, types, trace, cap);
        pq_sym_env_clear();
        bool dok = res && !RAY_IS_ERR(res);
        char dmsg[256]; snprintf(dmsg, sizeof(dmsg), "%s", dok ? "imported" : ray_error_msg() ? ray_error_msg() : "(no message)");
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        if (dok && !pqx_check(dir, rows, 3, nm, fns, "sk4 data offset direct", NULL)) dok = false;
        double bp = pq_trace_line_num(trace, "parquet symcol: col=p ", "vocab_bytes");
        double bq = pq_trace_line_num(trace, "parquet symcol: col=q ", "vocab_bytes");
        double text = pq_trace_sum(trace, "text_bytes", NULL);
        pq_remove_native(dir, fnames, 4); pq_remove_native(partial, fnames, 4);
        /* the memory that makes p and q direct and the import grouped (sk_mixed_ram) */
        double big = bp > bq ? bp : bq;
        int64_t sram = (int64_t)(big * 64) + 1024;
        char ramv[32]; snprintf(ramv, sizeof(ramv), "%lld", (long long)sram);
        pq_set_env("RAY_PQ_SYM_RAM", ramv);
        ray_error_clear();
        res = pq_traced_import(src, dir, types, trace, cap);
        pq_sym_env_clear();
        bool mok = res && !RAY_IS_ERR(res);
        char mmsg[256]; snprintf(mmsg, sizeof(mmsg), "%s", mok ? "imported" : ray_error_msg() ? ray_error_msg() : "(no message)");
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        bool seeded = strstr(trace, "parquet symseed:") != NULL;
        fprintf(stderr, "  [sk4 data offset %s] text %.0f ram %lld; direct: %s; mixed%s: %s\n", v ? "in dict" : "past data", text,
                (long long)sram, dmsg, seeded ? " (seeded)" : "", mmsg);
        if (dok && !mok) bad++;
        pq_remove_native(dir, fnames, 4); pq_remove_native(partial, fnames, 4);
        if (getenv("SK_KEEP")) {
            char kept[200]; snprintf(kept, sizeof(kept), "/tmp/rayforce-sk4d-%d-%d.parquet", (int)getpid(), v);
            if (rename(src, kept) == 0) fprintf(stderr, "  sk4 data offset: kept %s (RAY_PQ_SYM_RAM=%s)\n", kept, ramv);
        }
    }
    unlink(src);
    ray_pool_destroy();
    ray_sys_free(trace);
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
#endif
}
/* The same undecodable dictionary page (encoding 3, PQX_BADDICT) in p, the
 * import forced direct and forced grouped: both fail, and the grouped
 * message should carry the decoder's reason and the column as the direct
 * one does.  So too a codec the reader does not take (ZSTD), which the
 * chunk's checks before its pages refuse; and a dictionary page whose
 * checksum fails, in the last row group only, which a pool worker as likely
 * as not reads (its message carried to the thread that reports it), the
 * parted import's row-group tasks too.  And two pages that fail, in row
 * groups 1 and 3 of p, each way round: every run reports row group 1's,
 * whichever task failed first or was noted last. */
static test_result_t test_pq_sk4_grouped_message(void) {
    pq_sym_env_clear();
    char src[160], dir[160], partial[240];
    snprintf(src, sizeof(src), "/tmp/rayforce-sk4g-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-sk4g-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    const char* fnames[3] = {"x","p","q"};
    const char* nm[2] = {"p","q"};
    pq_synth_fn fns[2] = {pqx_lowcard, pqx_card100};
    int64_t tids[3] = {ray_sym_intern("I32", 3), ray_sym_intern("SYM", 3), ray_sym_intern("SYM", 3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    TEST_ASSERT_EQ_I(pq_pool(2), RAY_OK);
    int bad = 0;
    /* f1, f3: the faults of row groups 1 and 3 (pqx_pfault); want: the
     * message every run must report, the lower row group's */
    static const struct { unsigned flags, f1, f3; const char* want; } cases[] = {
        {PQX_DICT | PQX_BADDICT, 0, 0, NULL},
        {PQX_DICT | PQX_ZSTD, 0, 0, NULL},
        {PQX_DICT | PQX_CRC | PQX_CRCFLIP, 0, 0, NULL},
        {PQX_DICT | PQX_CRC, PQX_PF_CRCFLIP, PQX_PF_BADDICT, "page checksum mismatch (column p)"},
        {PQX_DICT | PQX_CRC, PQX_PF_BADDICT, PQX_PF_CRCFLIP, "invalid dictionary page (column p)"},
    };
    for (size_t v = 0; v < sizeof(cases) / sizeof(cases[0]); v++) {
    unsigned fl[2] = {cases[v].flags, PQX_DICT};
    pqx_pfault[1] = cases[v].f1; pqx_pfault[3] = cases[v].f3;
    bool made = pqx_synth(src, 12000, 4, 2, nm, fns, fl);
    pqx_pfault[1] = pqx_pfault[3] = 0;
    TEST_ASSERT_TRUE(made);
    char msgs[4][256];
    static const char* what[4] = {"direct", "grouped", "grouped", "parted"};
    for (int run = 0; run < 4; run++) {   /* direct, grouped on two workers, grouped on four, parted on four */
        int cores = run >= 2 ? 4 : 2;
        TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
        if (run < 3) pq_set_symmode(run ? "grouped" : "direct");
        ray_error_clear();
        ray_t* res = run < 3 ? pq_splayed(src, dir, types) : ray_parquet_parted_typed(src, dir, "t", types);
        pq_sym_env_clear();
        bool failed = !res || RAY_IS_ERR(res);
        const char* msg = ray_error_msg();
        snprintf(msgs[run], sizeof(msgs[run]), "%s", msg ? msg : "(no message)");
        fprintf(stderr, "  [sk4 message %zu %s %d] %s: %s\n", v, what[run], cores, failed ? "failed" : "imported", msgs[run]);
        if (!failed || !strstr(msgs[run], "(column p)") || (cases[v].want && strcmp(msgs[run], cases[v].want))) bad++;
        if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        if (run < 3) { pq_remove_native(dir, fnames, 3); pq_remove_native(partial, fnames, 3); }
        else { (void)ray_test_rm_rf(partial); (void)ray_test_rm_rf(dir); }
    }
    for (int run = 1; run < 4; run++) if (strcmp(msgs[0], msgs[run]) != 0) bad++;
    }
    unlink(src);
    ray_pool_destroy();
    ray_release(types);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
/* A page gone bad (a checksum that fails) in x's chunk of the last row
 * group only, which a pool worker as likely as not reads: the reader
 * (.parquet.read), a scan's projection and its streamed aggregate report
 * the decoder's reason and the column on two workers and four, as on one
 * (the worker's message carried to the thread that reports the error). */
static void pq_lang_setup(void) { ray_runtime_create(0, NULL); }
static void pq_lang_teardown(void) { ray_runtime_destroy(__RUNTIME); }
#if defined(DEBUG)
#include "lang/eval.h"     /* ray_eval_request_end, ray_clear_error_trace, ray_raise_clear */
#include "lang/format.h"   /* ray_fmt */
#include "lang/parse.h"    /* ray_parse */
/* A select over a Parquet source dict (ray_parquet_select_source) under an
 * allocation failure at every position its evaluation reaches: each run
 * answers the unfailed answer or oom, and keeps no memory.  Its
 * lookups of the source's path and options, the options' types and the
 * query's where: (pq_option) answered a failed key allocation's error,
 * which was released (#1916).  The query is parsed once, outside the
 * sweep. */
static test_result_t test_pq_select_source_alloc_fail(void) {
    static const char* const qs[] = {
        "(select {from: {.parquet.source: \"" FIX "flat-1-v2.parquet\"} c: (count x)})",
        "(select {from: {.parquet.source: \"" FIX "flat-1-v2.parquet\" "
        ".parquet.options: {types: ['I32 'SYM 'I16 'I64 'DATE 'TIMESTAMP 'F64]}} c: (count name)})",
        "(select {from: {.parquet.source: \"" FIX "flat-1-v2.parquet\"} c: (count x) where: (> x 2)})",
        "(select {from: {.parquet.source: \"" FIX "flat-1-v2.parquet\" "
        ".parquet.options: {types: ['I32 'SYM 'I16 'I64 'DATE 'TIMESTAMP 'F64]}} n: name where: (> x 2)})",
    };
    TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);   /* every task on this thread, where the failure is injected */
    for (size_t q = 0; q < sizeof qs / sizeof *qs; q++) {
        ray_t* parsed = ray_parse(qs[q]);
        TEST_ASSERT_TRUE(parsed && !RAY_IS_ERR(parsed));
        ray_t* ref = ray_eval(parsed); ray_eval_request_end();
        TEST_ASSERT_FMT(ref && !RAY_IS_ERR(ref), "%s: no reference", qs[q]);
        ray_t* rf = ray_fmt(ref, 1); ray_release(ref);
        TEST_ASSERT_TRUE(rf && !RAY_IS_ERR(rf));
        int64_t n = 1, errs = 0;
        for (; n <= 100000; n++) {
            ray_heap_gc();
            bool traced = ray_mem_trace_begin();
            ray_clear_error_trace(); ray_raise_clear();
            ray_alloc_fail_set_for_test(n, 1);
            ray_t* got = ray_eval(parsed);
            ray_eval_request_end();
            bool fired = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            ray_clear_error_trace();
            bool ok = true;
            if (got && RAY_IS_ERR(got)) {
                /* a failed allocation answers oom (#1918) */
                ok = strcmp(ray_err_code(got), "oom") == 0;
                if (!ok) fprintf(stderr, "  query %zu, failure %lld: %s: %s, not oom\n", q, (long long)n,
                                 ray_err_code(got), ray_err_msg(got) ? ray_err_msg(got) : "");
                ray_error_free(got); errs++;
            }
            else {
                ray_t* gf = got ? ray_fmt(got, 1) : NULL;
                ok = gf && !RAY_IS_ERR(gf) && ray_str_len(gf) == ray_str_len(rf) &&
                     !memcmp(ray_str_ptr(gf), ray_str_ptr(rf), ray_str_len(rf));
                if (!ok) fprintf(stderr, "  query %zu, failure %lld: an answer, not the reference\n", q, (long long)n);
                if (gf && RAY_IS_ERR(gf)) ray_error_free(gf); else if (gf) ray_release(gf);
                if (got) ray_release(got);
            }
            ray_heap_gc();
            ray_mem_trace_t tr = {0};
            if (traced) ray_mem_trace_end(&tr);
            if (ok && tr.net_bytes != 0) {
                fprintf(stderr, "  query %zu, failure %lld: %lld bytes kept\n", q, (long long)n, (long long)tr.net_bytes);
                ok = false;
            }
            TEST_ASSERT_TRUE(ok);
            if (!fired) break;
        }
        TEST_ASSERT_TRUE(errs > 0);
        fprintf(stderr, "  query %zu: %lld failure positions, %lld answered oom\n", q, (long long)n, (long long)errs);
        ray_release(rf); ray_release(parsed);
    }
    ray_pool_destroy();
    PASS();
}
#endif
static test_result_t test_pq_worker_messages(void) {
    char src[160];
    snprintf(src, sizeof(src), "/tmp/rayforce-pqwm-%d.parquet", (int)getpid());
    const char* nm[1] = {"p"};
    pq_synth_fn fns[1] = {pqx_lowcard};
    unsigned fl[1] = {PQX_DICT};
    pqx_xflip = 3;
    bool made = pqx_synth(src, 12000, 4, 1, nm, fns, fl);
    pqx_xflip = -2;
    TEST_ASSERT_TRUE(made);
    char scan[400], agg[400];
    snprintf(scan, sizeof(scan), "(select {from: (.parquet.scan \"%s\") x: x})", src);
    snprintf(agg, sizeof(agg), "(select {from: (.parquet.scan \"%s\") s: (sum x)})", src);
    static const char* what[3] = {"read", "scan", "aggregate"};
    const char* want = "page checksum mismatch (column x)";
    int bad = 0;
    static const int cores[] = {1, 2, 4};
    for (size_t k = 0; k < sizeof(cores) / sizeof(cores[0]); k++) {
        TEST_ASSERT_EQ_I(pq_pool(cores[k]), RAY_OK);
        for (int path = 0; path < 3; path++) {
            ray_error_clear();
            ray_t* res = path == 0 ? ray_parquet_read(src, NULL) : ray_eval_str(path == 1 ? scan : agg);
            const char* msg = ray_error_msg();
            bool failed = !res || RAY_IS_ERR(res);
            fprintf(stderr, "  [worker message %s %d] %s: %s\n", what[path], cores[k], failed ? "failed" : "read",
                    msg ? msg : "(no message)");
            if (!failed || !msg || !strstr(msg, want)) bad++;
            if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
        }
    }
    ray_pool_destroy();
    unlink(src);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
/* The entries of a symbol file (its header count), -1 if it cannot be read. */
static int64_t pq_symfile_count(const char* path) {
    FILE* f = fopen(path, "rb");
    uint8_t head[12];
    int64_t count = -1;
    if (f && fread(head, 1, 12, f) == 12) memcpy(&count, head + 4, 8);
    if (f) fclose(f);
    return count;
}
/* A symbol file written uncompressed ("STRL"), not FSST-coded ("STRZ"). */
static bool pq_symfile_plain(const char* path) {
    FILE* f = fopen(path, "rb");
    char head[4];
    bool plain = f && fread(head, 1, 4, f) == 4 && !memcmp(head, "STRL", 4);
    if (f) fclose(f);
    return plain;
}
/* An import under symfile 'column: its column symbol files too. */
static void pq_remove_symcol(const char* dir, const char** columns, int n) {
    char path[512];
    const char* sfx[] = {"", ".ix", ".ixh", ".lk"};
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) { snprintf(path, sizeof(path), "%s/.%s.sym%s", dir, columns[i], sfx[k]); unlink(path); }
    pq_remove_native(dir, columns, n);
}
/* A file's bytes (ray_sys_free), NULL if it cannot be read. */
static uint8_t* pq_file_bytes(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    struct stat st;
    uint8_t* b = f && fstat(fileno(f), &st) == 0 && st.st_size > 0 ? (uint8_t*)ray_sys_alloc((size_t)st.st_size) : NULL;
    *len = 0;
    if (b && fread(b, 1, (size_t)st.st_size, f) == (size_t)st.st_size) *len = (size_t)st.st_size;
    if (f) fclose(f);
    if (b && !*len) { ray_sys_free(b); b = NULL; }
    return b;
}
/* Whether the hash sidecar an import wrote for `sym` (from the hashes its
 * writers took as they wrote the records) is the one an open derives from
 * the file's records: the sidecar is removed, the open hashes the image
 * once and writes it anew, and the two are the same bytes. */
static bool pq_ixh_is_images(const char* sym) {
    char hp[560];
    snprintf(hp, sizeof(hp), "%s.ixh", sym);
    size_t la = 0, lb = 0;
    uint8_t* a = pq_file_bytes(hp, &la);
    if (!a) return false;
    unlink(hp);
    int64_t h0 = ray_sym_domain_test_ixh_hashed();
    ray_sym_domain_t* d = ray_sym_domain_open(sym);
    bool ok = d && ray_sym_domain_test_ixh_hashed() == h0 + 1;
    if (d) ray_sym_domain_release(d);
    uint8_t* b = pq_file_bytes(hp, &lb);
    ok = ok && b && la == lb && memcmp(a, b, la) == 0;
    ray_sys_free(a);
    ray_sys_free(b);
    return ok;
}
/* {types: [...] symfile: 'column}, with compress: true when asked. */
static ray_t* pq_symcol_opts(ray_t* types, const char* layout, bool compress) {
    int64_t keys[3] = {ray_sym_intern("types",5), ray_sym_intern("symfile",7), ray_sym_intern("compress",8)};
    int n = compress ? 3 : 2;
    ray_t* values = ray_list_new(n);
    ray_retain(types);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_sym(ray_sym_intern(layout, strlen(layout)));
    if (compress) ((ray_t**)ray_data(values))[2] = ray_bool(true);
    values->len = n;
    return ray_dict_new(ray_vec_from_raw(RAY_SYM, keys, n), values);
}
/* The distinct strings of column c of the shared import at `dir` (its
 * positions in the one .sym), with "" counted once: what that column's own
 * symbol file holds. */
static int64_t pq_col_distinct(const char* dir, int c) {
    char sym[200]; snprintf(sym, sizeof(sym), "%s/.sym", dir);
    int64_t words = pq_symfile_count(sym);
    ray_t* t = ray_read_splayed(dir, sym);
    if (words <= 0 || !t || RAY_IS_ERR(t)) { if (t && RAY_IS_ERR(t)) ray_error_free(t); else if (t) ray_release(t); return -1; }
    uint8_t* seen = (uint8_t*)ray_sys_alloc((size_t)words);
    int64_t n = 1;   /* "" at position 0 */
    ray_t* col = ray_table_get_col_idx(t, c);
    if (seen && col) {
        memset(seen, 0, (size_t)words);
        seen[0] = 1;
        for (int64_t r = 0; r < col->len; r++) {
            int64_t pos = ray_read_sym(ray_data(col), r, RAY_SYM, col->attrs);
            if (pos >= 0 && pos < words && !seen[pos]) { seen[pos] = 1; n++; }
        }
    } else n = -1;
    if (seen) ray_sys_free(seen);
    ray_release(t);
    return n;
}
/* The prefix of a string as RAY_ENC_SYM_PFX stores it. */
static uint32_t pq_pfx4(const char* p, size_t n) {
    uint32_t x = 0;
    for (size_t i = 0; i < 4; i++) x = (x << 8) | (i < n ? (uint8_t)p[i] : 0u);
    return x;
}
/* A compressed import writes the string-prefix bounds of its SYM columns
 * (RAY_ENC_SYM_PFX) whichever symbol file the column resolves through: the
 * shared .sym (the import dictionary while the columns are encoded) and its
 * own (symfile 'column).  Every chunk's and vector's bounds are the
 * minimum and maximum prefix of its non-null strings, read back here. */
static test_result_t test_pq_sym_prefix_bounds(void) {
    pq_sym_env_clear();
    char src[160], dir[160], sym[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-pfx-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-pfx-%d", (int)getpid());
    const char* names[] = {"x","s","t"};
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    const int64_t rows = 140000;                       /* three chunks, the last partial */
    pq_synth_t = NULL; pq_synth_dict = 0;
    TEST_ASSERT_TRUE(pq_synth(src, rows, 5, pq_synth_mixed));
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    const char* layouts[] = {"shared", "column"};
    for (int l = 0; l < 2; l++) {
        ray_t* opts = pq_symcol_opts(types, layouts[l], true);
        size_t cap = (size_t)1 << 16;
        char* trace = (char*)ray_sys_alloc(cap);
        TEST_ASSERT_TRUE(trace != NULL);
        ray_t* res = pq_traced_import(src, dir, opts, trace, cap);
        ray_sys_free(trace);
        ray_release(opts);
        TEST_ASSERT_FMT(res && !RAY_IS_ERR(res), "%s: import failed", layouts[l]);
        ray_release(res);
        snprintf(sym, sizeof(sym), "%s/.sym", dir);
        ray_t* t = ray_read_splayed(dir, l == 0 ? sym : NULL);
        TEST_ASSERT_FMT(t && !RAY_IS_ERR(t), "%s: read back", layouts[l]);
        for (int c = 1; c < 3; c++) {
            ray_t* encv = ray_table_get_col_enc_idx(t, c);
            TEST_ASSERT_FMT(encv != NULL, "%s: column %s is not encoded", layouts[l], names[c]);
            ray_enccol_t* e = ray_enccol_of(encv);
            ray_t* col = ray_table_get_col_idx(t, c);
            TEST_ASSERT_TRUE(col && col->type == RAY_SYM && col->len == rows);
            for (int64_t v = 0; v * RAY_ENC_VEC < rows; v++) {
                uint32_t mn = UINT32_MAX, mx = 0; bool have = false;
                for (int64_t r = v * RAY_ENC_VEC; r < rows && r < (v + 1) * RAY_ENC_VEC; r++) {
                    if (ray_read_sym(ray_data(col), r, RAY_SYM, col->attrs) == 0) continue;   /* null */
                    ray_t* a = ray_sym_vec_cell(col, r);
                    uint32_t p = pq_pfx4(ray_str_ptr(a), ray_str_len(a));
                    if (p < mn) mn = p;
                    if (p > mx) mx = p;
                    have = true;
                }
                const ray_enc_desc_t* d = &ray_enccol_descs(e, v / RAY_ENC_VECS_PER_CHUNK)[v % RAY_ENC_VECS_PER_CHUNK];
                TEST_ASSERT_FMT(have == ((d->flags & RAY_ENC_SYM_PFX) != 0), "%s %s vector %lld: bounds %d, values %d",
                                layouts[l], names[c], (long long)v, (d->flags & RAY_ENC_SYM_PFX) != 0, have);
                if (have) TEST_ASSERT_FMT(d->rsv1 == mn && d->rsv2 == mx, "%s %s vector %lld: [%08x %08x], want [%08x %08x]",
                                          layouts[l], names[c], (long long)v, d->rsv1, d->rsv2, mn, mx);
            }
            for (int64_t ch = 0; ch < e->n_chunks; ch++) {
                uint32_t mn, mx;
                TEST_ASSERT_FMT(ray_enccol_chunk_pfx(e, ch, &mn, &mx), "%s %s chunk %lld: no bounds",
                                layouts[l], names[c], (long long)ch);
                TEST_ASSERT_TRUE(mn <= mx);
            }
        }
        ray_release(t);
        if (l == 0) pq_remove_native(dir, names, 3); else pq_remove_symcol(dir, names, 3);
        snprintf(sym, sizeof(sym), "%s/.sym", dir); unlink(sym);
        snprintf(sym, sizeof(sym), "%s/.sym.ix", dir); unlink(sym);
        snprintf(sym, sizeof(sym), "%s/.sym.ixh", dir); unlink(sym);
    }
    unlink(src);
    ray_release(types);
    PASS();
}

/* symfile 'column: each symbol column its own symbol file, `.s.sym` and
 * `.t.sym`, and no `.sym`.  Every row's string is the shared import's; each
 * file holds its column's distinct strings and "" (t's vocabulary meets
 * s's: the shared file holds the common strings once, the column files once
 * each); in every way the import runs: direct in one pass and column by
 * column, grouped (a grouped import over each column's own dictionary), on
 * one worker and four, generation 2 too (the symbol files uncompressed,
 * readable as the import wrote them), (debug builds) mixed: s direct from
 * its seeded dictionaries, t grouped, and with no symfile option: 'column is
 * the default.  'shared writes the one `.sym`; any other value is refused,
 * and so is 'column for .parquet.parted.  Every symbol file's hash sidecar
 * (written for files this small under RAY_SYM_INDEX_MIN 0) holds the hashes
 * of the file's records the import wrote. */
static test_result_t pq_symfile_column_run(void) {
    pq_sym_env_clear();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    char src[160], dir[160], ref[160], path[220];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-symcol-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-symcol-%d", (int)getpid());
    snprintf(ref, sizeof(ref), "/tmp/rayforce-pq-symcol-%d-ref", (int)getpid());
    const char* names[] = {"x","s","t"};
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    int bad = 0;
    for (int data = 0; data < 2; data++) {
        /* data 1: s dictionary-encoded and low-cardinality (pq_sym_mixed_modes'
         * file), for the mixed import */
        pq_synth_t = data ? pq_synth_highcard : NULL; pq_synth_dict = data ? 1u << 1 : 0;
        pq_synth_fn fn = data ? pq_synth_lowcard : pq_synth_mixed;
        int64_t rows = 20000;
        TEST_ASSERT_TRUE(pq_synth(src, rows, data ? 4 : 9, fn));
        TEST_ASSERT_EQ_I(pq_pool(1), RAY_OK);
        ray_t* res = pq_splayed(src, ref, types);   /* the shared layout */
        TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
        int64_t want_s = pq_col_distinct(ref, 1), want_t = pq_col_distinct(ref, 2);
        int64_t words = pq_sym_count(ref);
        TEST_ASSERT_TRUE(want_s > 1 && want_t > 1 && words > 1);
        if (!data) TEST_ASSERT_TRUE(want_s + want_t - 1 > words);   /* the columns share strings */
        char ramv[32] = "";
#if defined(DEBUG)
        if (data) {
            /* the memory that mixes them, as pq_sym_mixed_modes finds it */
            size_t cap = (size_t)1 << 16;
            char* trace = (char*)ray_sys_alloc(cap);
            TEST_ASSERT_TRUE(trace != NULL);
            pq_set_symmode("direct");
            res = pq_traced_import(src, dir, types, trace, cap);
            pq_set_symmode(NULL);
            TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
            pq_remove_native(dir, names, 3);
            double bs = pq_trace_line_num(trace, "parquet symcol: col=s ", "vocab_bytes");
            snprintf(ramv, sizeof(ramv), "%lld", (long long)((int64_t)bs * 64));
            ray_sys_free(trace);
        }
#endif
        for (int run = 0; run < 7; run++) {
            /* 0 one pass, 1 column by column, 2 grouped, 3 grouped on four
             * workers, 4 generation 2, 5 mixed (debug builds, data 1), 6 no
             * symfile option */
            if (run == 5 && !ramv[0]) continue;
            TEST_ASSERT_EQ_I(pq_pool(run == 3 ? 4 : 1), RAY_OK);
            if (run == 1) pq_set_layout("1");
            if (run == 2 || run == 3) pq_set_symmode("grouped");
            if (run == 5) pq_set_env("RAY_PQ_SYM_RAM", ramv);
            ray_t* opts = pq_symcol_opts(types, "column", run == 4);
            size_t cap = (size_t)1 << 16;
            char* trace = (char*)ray_sys_alloc(cap);
            TEST_ASSERT_TRUE(trace != NULL);
            res = run == 6 ? ray_parquet_splayed_typed(src, dir, types)
                           : pq_traced_import(src, dir, opts, trace, cap);
            pq_sym_env_clear();
            ray_release(opts);
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  %d/%d: import failed: %s\n", data, run, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                snprintf(path, sizeof(path), "%s.parquet-partial", dir);
                pq_remove_symcol(path, names, 3);
                ray_sys_free(trace);
                bad++; continue;
            }
            TEST_ASSERT_EQ_I(res->i64, rows); ray_release(res);
            if (run == 5 && !(pq_trace_line_has(trace, "parquet symcol: col=s ", " mode=direct") &&
                              pq_trace_line_has(trace, "parquet symcol: col=t ", " mode=grouped") &&
                              strstr(trace, "parquet symseed:"))) {
                fprintf(stderr, "  %d/%d: not mixed\n", data, run); bad++;
            }
            if ((run == 2 || run == 3) && !pq_trace_line_has(trace, "parquet symcol: col=s ", " mode=grouped")) bad++;
            ray_sys_free(trace);
            struct stat st;
            snprintf(path, sizeof(path), "%s/.sym", dir);
            if (stat(path, &st) == 0) { fprintf(stderr, "  %d/%d: a shared .sym\n", data, run); bad++; }
            snprintf(path, sizeof(path), "%s/.s.sym", dir);
            int64_t ns = pq_symfile_count(path);
            snprintf(path, sizeof(path), "%s/.t.sym", dir);
            int64_t nt = pq_symfile_count(path);
            if (ns != want_s || nt != want_t) {
                fprintf(stderr, "  %d/%d: s %lld (want %lld), t %lld (want %lld)\n", data, run,
                        (long long)ns, (long long)want_s, (long long)nt, (long long)want_t);
                bad++;
            }
            for (int c = 1; c < 3; c++) {
                snprintf(path, sizeof(path), "%s/.%s.sym", dir, names[c]);
                if (!pq_ixh_is_images(path)) { fprintf(stderr, "  %d/%d: %s: sidecar hashes differ\n", data, run, names[c]); bad++; }
                if (!pq_symfile_plain(path)) { fprintf(stderr, "  %d/%d: %s: not a plain symbol file\n", data, run, names[c]); bad++; }
            }
            if (!pq_synth_check(dir, rows, fn)) { fprintf(stderr, "  %d/%d: rows differ\n", data, run); bad++; }
            /* the two columns over two domains, each its own file */
            ray_t* t = ray_read_splayed(dir, NULL);
            if (t && !RAY_IS_ERR(t)) {
                ray_t* a = ray_table_get_col_idx(t, 1);
                ray_t* b = ray_table_get_col_idx(t, 2);
                const char* pa = a ? ray_sym_domain_path(ray_sym_vec_domain(a)) : NULL;
                const char* pb = b ? ray_sym_domain_path(ray_sym_vec_domain(b)) : NULL;
                if (!pa || !pb || !strstr(pa, "/.s.sym") || !strstr(pb, "/.t.sym")) bad++;
                ray_release(t);
            } else { if (t) ray_error_free(t); bad++; }
            /* data 1: every chunk of s a dictionary, so its own file is the
             * same on one worker and on four (runs 2 and 3) */
            char kept[200]; snprintf(kept, sizeof(kept), "%s-s.sym", dir);
            snprintf(path, sizeof(path), "%s/.s.sym", dir);
            if (data && run == 2 && rename(path, kept) != 0) bad++;
            if (data && run == 3) {
                if (!pq_same_file(path, kept)) { fprintf(stderr, "  %d/%d: s's file differs on four workers\n", data, run); bad++; }
                unlink(kept);
            }
            pq_remove_symcol(dir, names, 3);
        }
        pq_remove_native(ref, names, 3);
        unlink(src);
    }
    pq_synth_t = NULL; pq_synth_dict = 0;
    /* 'shared: the single file */
    TEST_ASSERT_TRUE(pq_synth(src, 2000, 2, pq_synth_mixed));
    ray_t* opts = pq_symcol_opts(types, "shared", false);
    ray_t* res = pq_splayed(src, dir, opts);
    ray_release(opts);
    TEST_ASSERT_FALSE(!res || RAY_IS_ERR(res)); ray_release(res);
    snprintf(path, sizeof(path), "%s/.sym", dir);
    TEST_ASSERT_TRUE(pq_ixh_is_images(path));
    unsetenv("RAY_SYM_INDEX_MIN");
    TEST_ASSERT_TRUE(pq_sym_count(dir) > 1);
    snprintf(path, sizeof(path), "%s/.s.sym", dir);
    struct stat st;
    TEST_ASSERT_TRUE(stat(path, &st) != 0);
    pq_remove_native(dir, names, 3);
    /* any other value, and 'column for a parted import */
    opts = pq_symcol_opts(types, "bogus", false);
    res = pq_splayed(src, dir, opts);
    ray_release(opts);
    TEST_ASSERT_TRUE(res && RAY_IS_ERR(res));
    TEST_ASSERT_STR_EQ(ray_err_code(res), "domain");
    ray_error_free(res);
    TEST_ASSERT_TRUE(stat(dir, &st) != 0);
    opts = pq_symcol_opts(types, "column", false);
    res = ray_parquet_parted_typed(src, dir, "hits", opts);
    ray_release(opts);
    TEST_ASSERT_TRUE(res && RAY_IS_ERR(res));
    TEST_ASSERT_STR_EQ(ray_err_code(res), "domain");
    ray_error_free(res);
    snprintf(path, sizeof(path), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(stat(dir, &st) != 0 && stat(path, &st) != 0);
    unlink(src);
    ray_release(types);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* RAY_SYM_INDEX_MIN is cleared whichever way the run ends: an assertion
 * that returns early must not leave it to the next tests of this worker. */
static test_result_t test_pq_symfile_column(void) {
    test_result_t r = pq_symfile_column_run();
    unsetenv("RAY_SYM_INDEX_MIN");
    return r;
}

/* Whether this host has memory files (ray_file_open_mem): optional even on
 * Linux, where a denied memfd or /proc reopen falls back to the file. */
static bool pq_mem_files(void) {
    char path[64];
    ray_fd_t fd = ray_file_open_mem(path, sizeof(path));
    if (fd == RAY_FD_INVALID) return false;
    ray_file_close(fd);
    return true;
}

/* Generation 2 stages each column's raw payload until its close encodes it:
 * in memory by default (where memory files exist and the pass fits the
 * memory admission), in the staging file under RAY_PQ_STAGE=file.
 * Both give the same files, byte for byte (on one worker: the direct
 * import's positions follow its tasks), in one pass and column by column
 * (where a symbol column is encoded at its pass's end, saving the domain's
 * count then), direct and grouped, and every row reads back. */
static test_result_t test_pq_stage_mem(void) {
    pq_sym_env_clear();
    char src[160], dir[3][160], a[220], b[220];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-stage-%d.parquet", (int)getpid());
    for (int k = 0; k < 3; k++) snprintf(dir[k], sizeof(dir[k]), "/tmp/rayforce-pq-stage-%d-%d", (int)getpid(), k);
    const char* names[] = {"x","s","t"};
    const char* stage[] = {NULL, "file", "mem"};
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    int64_t keys[2] = {ray_sym_intern("types",5), ray_sym_intern("compress",8)};
    ray_t* values = ray_list_new(2);
    ray_retain(types);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_bool(true);
    values->len = 2;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM, keys, 2), values);
    int64_t rows = 140000;   /* three encoding chunks */
    TEST_ASSERT_TRUE(pq_synth(src, rows, 9, pq_synth_mixed));
    bool mem_files = pq_mem_files();
    int64_t ram = ray_sys_ram_limit();
    size_t cap = (size_t)1 << 16;
    char* trace = (char*)ray_sys_alloc(cap);
    TEST_ASSERT_TRUE(trace != NULL);
    int bad = 0;
    for (int run = 0; run < 8; run++) {
        /* bit 0 column by column, bit 1 grouped, bit 2 four workers */
        int cores = run & 4 ? 4 : 1;
        for (int k = 0; k < 3; k++) {
            TEST_ASSERT_EQ_I(pq_pool(cores), RAY_OK);
            if (run & 1) pq_set_layout("1");
            if (run & 2) pq_set_symmode("grouped");
            pq_set_env("RAY_PQ_STAGE", stage[k]);
            /* the default decides by memory: give it the headroom, the
             * watermark at the whole RAM limit, whatever the heap holds */
            if (k == 0 && ram > 0) ray_heap_set_anon_watermark(ram);
            ray_t* res = pq_traced_import(src, dir[k], opts, trace, cap);
            ray_heap_set_anon_watermark(0);
            pq_sym_env_clear();
            if (!res || RAY_IS_ERR(res)) {
                fprintf(stderr, "  %d/%d: import failed: %s\n", run, k, res ? ray_err_code(res) : "null");
                if (res) ray_error_free(res);
                bad++; continue;
            }
            ray_release(res);
            /* each of the three columns staged in memory once under 'mem; by
             * default the two SYM ones, numeric x chunked (staging nothing),
             * and none with no memory size to go by (no runtime); none under
             * 'file */
            int lines = 0;
            double staged = pq_trace_sum(trace, "mem_staged", &lines);
            double want = k == 1 || !mem_files || (k == 0 && ram <= 0) ? 0 : k == 0 ? 2 : 3;
            if (!lines || staged != want) {
                fprintf(stderr, "  %d/%d: %.0f columns staged in memory over %d passes (want %.0f)\n",
                        run, k, staged, lines, want);
                bad++;
            }
            double chunked = pq_trace_sum(trace, "chunked", NULL);
            if (chunked != (k == 0 ? 1 : 0)) {
                fprintf(stderr, "  %d/%d: %.0f columns chunked (want %d)\n", run, k, chunked, k == 0);
                bad++;
            }
            if (!pq_synth_check(dir[k], rows, pq_synth_mixed)) { fprintf(stderr, "  %d/%d: rows differ\n", run, k); bad++; }
        }
        const char* files[] = {"x","s","t",".sym"};
        for (int k = 1; cores == 1 && k < 3; k++)
            for (int f = 0; f < 4; f++) {
                snprintf(a, sizeof(a), "%s/%s", dir[0], files[f]);
                snprintf(b, sizeof(b), "%s/%s", dir[k], files[f]);
                if (!pq_same_file(a, b)) { fprintf(stderr, "  %d: %s differs under %s\n", run, files[f], stage[k]); bad++; }
            }
        for (int k = 0; k < 3; k++) pq_remove_native(dir[k], names, 3);
    }
    ray_sys_free(trace);
    unlink(src);
    ray_release(opts); ray_release(types);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* Column t's strings: 500, none of them column s's. */
static const char* pq_synth_late(int64_t r, char* buf, uint32_t* len) {
    *len = (uint32_t)snprintf(buf, 256, "late-%lld", (long long)(r % 500));
    return buf;
}
/* Column by column, a generation-2 symbol column is encoded at its own
 * pass's end with the domain's count then: one whose pass runs before the
 * other's new strings saves a count below the symbol file's final one, and
 * still loads, its rows unchanged.  Both stagings. */
static test_result_t test_pq_stage_early_sym_count(void) {
    pq_sym_env_clear();
    char src[160], dir[160], path[220];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-early-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-early-%d", (int)getpid());
    const char* names[] = {"x","s","t"};
    int64_t tids[] = {ray_sym_intern("I32",3), ray_sym_intern("SYM",3), ray_sym_intern("SYM",3)};
    ray_t* types = ray_vec_from_raw(RAY_SYM, tids, 3);
    int64_t keys[2] = {ray_sym_intern("types",5), ray_sym_intern("compress",8)};
    ray_t* values = ray_list_new(2);
    ray_retain(types);
    ((ray_t**)ray_data(values))[0] = types;
    ((ray_t**)ray_data(values))[1] = ray_bool(true);
    values->len = 2;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM, keys, 2), values);
    int64_t rows = 140000;
    pq_synth_t = pq_synth_late;
    bool made = pq_synth(src, rows, 9, pq_synth_mixed);
    int bad = made ? 0 : 1;
    const char* stage[] = {"file", "mem"};
    for (int k = 0; made && k < 2; k++) {
        if (pq_pool(1) != RAY_OK) { bad++; break; }
        pq_set_layout("1");
        pq_set_symmode("direct");
        pq_set_env("RAY_PQ_STAGE", stage[k]);
        ray_t* res = pq_splayed(src, dir, opts);
        pq_sym_env_clear();
        if (!res || RAY_IS_ERR(res)) {
            fprintf(stderr, "  %s: import failed: %s\n", stage[k], res ? ray_err_code(res) : "null");
            if (res) ray_error_free(res);
            bad++; continue;
        }
        ray_release(res);
        int64_t final = pq_sym_count(dir), saved[2] = {-1, -1};
        for (int c = 0; c < 2; c++) {
            snprintf(path, sizeof(path), "%s/%s", dir, names[1 + c]);
            FILE* f = fopen(path, "rb");
            ray_t hdr;
            if (f && fread(&hdr, 1, 32, f) == 32 && ray_col_gen_of(&hdr) == 2) saved[c] = (int64_t)hdr.rc;
            if (f) fclose(f);
        }
        int64_t lo = saved[0] < saved[1] ? saved[0] : saved[1], hi = saved[0] < saved[1] ? saved[1] : saved[0];
        if (lo < 0 || lo >= final || hi > final) {
            fprintf(stderr, "  %s: saved counts %lld, %lld, symbol file %lld\n", stage[k],
                    (long long)saved[0], (long long)saved[1], (long long)final);
            bad++;
        }
        if (!pq_synth_check(dir, rows, pq_synth_mixed)) { fprintf(stderr, "  %s: rows differ\n", stage[k]); bad++; }
        pq_remove_native(dir, names, 3);
    }
    pq_synth_t = NULL;
    unlink(src);
    ray_release(opts); ray_release(types);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* ===== DELTA encoding fixtures ===== */

/* MD5 (RFC 1321) for the canonical-stream digest. Test-local: the reader
 * itself has no hash dependency. */
typedef struct { uint32_t h[4]; uint64_t bytes; uint8_t buf[64]; size_t n; } pq_md5;
static uint32_t pq_md5_rot(uint32_t x, unsigned c) { return (x << c) | (x >> (32 - c)); }
static void pq_md5_block(pq_md5* m, const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    static const unsigned S[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4*i] | (uint32_t)p[4*i+1]<<8 | (uint32_t)p[4*i+2]<<16 | (uint32_t)p[4*i+3]<<24;
    uint32_t a = m->h[0], b = m->h[1], c = m->h[2], d = m->h[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) { f = (b & c) | (~b & d); g = (uint32_t)i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (uint32_t)(5*i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (uint32_t)(3*i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (uint32_t)(7*i) & 15; }
        uint32_t x = d; d = c; c = b;
        b = b + pq_md5_rot(a + f + K[i] + w[g], S[i]);
        a = x;
    }
    m->h[0] += a; m->h[1] += b; m->h[2] += c; m->h[3] += d;
}
static void pq_md5_init(pq_md5* m) {
    m->h[0] = 0x67452301; m->h[1] = 0xefcdab89; m->h[2] = 0x98badcfe; m->h[3] = 0x10325476;
    m->bytes = 0; m->n = 0;
}
static void pq_md5_update(pq_md5* m, const void* data, size_t n) {
    const uint8_t* p = data;
    m->bytes += n;
    while (n) {
        size_t k = 64 - m->n < n ? 64 - m->n : n;
        memcpy(m->buf + m->n, p, k);
        m->n += k; p += k; n -= k;
        if (m->n == 64) { pq_md5_block(m, m->buf); m->n = 0; }
    }
}
static void pq_md5_final(pq_md5* m, uint8_t out[16]) {
    uint64_t bits = m->bytes * 8;
    uint8_t pad = 0x80;
    pq_md5_update(m, &pad, 1);
    uint8_t zero = 0;
    while (m->n != 56) pq_md5_update(m, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (8*i));
    pq_md5_update(m, len, 8);
    for (int i = 0; i < 4; i++) {
        out[4*i] = (uint8_t)m->h[i];
        out[4*i+1] = (uint8_t)(m->h[i] >> 8);
        out[4*i+2] = (uint8_t)(m->h[i] >> 16);
        out[4*i+3] = (uint8_t)(m->h[i] >> 24);
    }
}
static void pq_md5_hex(const pq_md5* m, char out[33]) {
    static const char* hex = "0123456789abcdef";
    uint8_t d[16];
    pq_md5 copy = *m;
    pq_md5_final(&copy, d);
    for (int i = 0; i < 16; i++) { out[2*i] = hex[d[i] >> 4]; out[2*i+1] = hex[d[i] & 15]; }
    out[32] = '\0';
}
static void pq_md5_token(pq_md5* m, bool first, bool isnull, int64_t v) {
    char tok[32];
    if (!first) pq_md5_update(m, ",", 1);
    if (isnull) pq_md5_update(m, "NULL", 4);
    else {
        int n = snprintf(tok, sizeof(tok), "%lld", (long long)v);
        pq_md5_update(m, tok, (size_t)n);
    }
}

/* One fixture's block in expected.txt. */
typedef struct {
    char name[64];
    char key[40][32];
    char val[40][300];
    int nkv;
    char vval[80][64];
    int nv;
} pq_expect;
static void pq_trim(char* s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}
static bool pq_expect_load(pq_expect* e, const char* fixture) {
    memset(e, 0, sizeof(*e));
    FILE* f = fopen(DELTA_FIX "expected.txt", "rb");
    if (!f) return false;
    char line[512];
    bool in = false;
    bool invals = false;
    while (fgets(line, sizeof(line), f)) {
        pq_trim(line);
        if (!line[0] || line[0] == '#') continue;
        char k[32], v[300], key[64], dir[16], rest[300];
        v[0] = '\0';
        if (sscanf(line, "%31s %299[^\n]", k, v) < 1) continue;
        if (!strcmp(k, "fixture")) {
            if (in) break;
            if (!strcmp(v, fixture)) { in = true; snprintf(e->name, sizeof(e->name), "%.63s", v); }
            continue;
        }
        if (!in) continue;
        if (!strcmp(k, "values")) { invals = true; continue; }
        if (invals) {
            char row[8], vv[64];
            if (sscanf(line, "%7s %63s", row, vv) == 2 && e->nv < 80)
                snprintf(e->vval[e->nv++], sizeof(e->vval[0]), "%.63s", vv);
            continue;
        }
        /* `anchors first|last` and `anchor_suffix first|last` are two-token
         * keys: the direction belongs to the key, not to the value list, so
         * the stored value is the anchor values alone. A non-empty record
         * prefix carries the same shape (`name_anchors first ...`). */
        const char* val = v;
        size_t kl = strlen(k);
        bool is_anchor = !strcmp(k, "anchors") ||
                         (kl > 7 && !strcmp(k + kl - 7, "anchors"));
        bool is_suffix = !strcmp(k, "anchor_suffix") ||
                         (kl > 13 && !strcmp(k + kl - 13, "anchor_suffix"));
        if (is_anchor || is_suffix) {
            if (sscanf(v, "%15s %299[^\n]", dir, rest) != 2) continue;
            snprintf(key, sizeof(key), "%s %.15s", k, dir);
            val = rest;
        } else snprintf(key, sizeof(key), "%.31s", k);
        if (e->nkv < 40) {
            snprintf(e->key[e->nkv], sizeof(e->key[0]), "%.31s", key);
            snprintf(e->val[e->nkv], sizeof(e->val[0]), "%.299s", val);
            e->nkv++;
        }
    }
    fclose(f);
    return e->name[0] != '\0';
}
static const char* pq_expect_get(const pq_expect* e, const char* key) {
    for (int i = 0; i < e->nkv; i++) if (!strcmp(e->key[i], key)) return e->val[i];
    return NULL;
}
static int pq_split_tokens(const char* s, char out[][32], int max) {
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s", s);
    int n = 0;
    char* save = NULL;
    for (char* t = strtok_r(tmp, " ", &save); t && n < max; t = strtok_r(NULL, " ", &save))
        snprintf(out[n++], 32, "%.31s", t);
    return n;
}
static bool pq_tokens_equal(const char* want, char got[][32], int ngot) {
    char w[16][32];
    int nw = pq_split_tokens(want, w, 16);
    if (nw != ngot) return false;
    for (int i = 0; i < nw; i++) if (strcmp(w[i], got[i])) return false;
    return true;
}
static int pq_i64_cmp(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}
/* One heap copy per non-null string, sorted by content for the distinct
 * count (qsort needs a context-free comparator, so each value owns its
 * bytes). */
typedef struct { const char* s; size_t len; } pq_strref;
static int pq_strref_cmp(const void* a, const void* b) {
    const pq_strref* x = (const pq_strref*)a;
    const pq_strref* y = (const pq_strref*)b;
    size_t n = x->len < y->len ? x->len : y->len;
    int c = n ? memcmp(x->s, y->s, n) : 0;
    if (c) return c;
    return x->len < y->len ? -1 : x->len > y->len ? 1 : 0;
}
/* The trailing `width` bytes of a value, or the whole value when shorter:
 * the distinguishing suffix expected.txt records for a long-prefix page. */
static void pq_suffix_token(const char* s, size_t len, size_t width, char out[32]) {
    size_t take = len < width ? len : width;
    if (take) memcpy(out, s + len - take, take);
    out[take] = '\0';
}
/* One string column's reader-visible values against the expected block.
 * `prefix` selects the record-key family: "" reads minlen/maxlen/totallen/
 * distinct/digest, the anchors and the anchor suffix; "name" reads the same
 * families under name_ (the mixed fixture records both columns' anchors).
 * The digest is MD5 over the UTF-8 values in row order,
 * joined by "|", with NULL as the null token. An empty BYTE_ARRAY value is
 * the STR native null (reader null policy), so it hashes as NULL and is
 * outside the length aggregates. */
static bool pq_delta_string_check(const char* fixture, int col, const char* prefix, int64_t batch) {
    pq_expect e;
    if (!pq_expect_load(&e, fixture)) {
        fprintf(stderr, "  delta %s: no expected block\n", fixture);
        return false;
    }
    const char* srows = pq_expect_get(&e, "rows");
    int64_t want_rows = srows ? strtoll(srows, NULL, 10) : -1;
    if (want_rows < 0) { fprintf(stderr, "  delta %s: no rows field\n", fixture); return false; }
    /* dba-prefix-long records the repeated prefix and the per-row suffix
     * instead of a 32-byte anchor token; its anchor rows are checked whole. */
    int64_t long_pre = -1; char long_char = 0;
    { const char* s = pq_expect_get(&e, "prefix_len"); if (s) long_pre = strtoll(s, NULL, 10); }
    { const char* s = pq_expect_get(&e, "prefix_char"); if (s && s[0]) long_char = s[0]; }
    bool long_first[8], long_last[4], long_bad = false;
    memset(long_first, 0, sizeof(long_first)); memset(long_last, 0, sizeof(long_last));
    char pfx[16], key[64];
    snprintf(pfx, sizeof(pfx), "%s%s", prefix, prefix[0] ? "_" : "");
    /* The suffix width is the recorded anchor_suffix token's width. */
    snprintf(key, sizeof(key), "%sanchor_suffix first", pfx);
    size_t suffix_w = 0;
    const char* asf = pq_expect_get(&e, key);
    if (asf) { char tok[16][32]; if (pq_split_tokens(asf, tok, 16) > 0) suffix_w = strlen(tok[0]); }
    char path[256];
    snprintf(path, sizeof(path), "%s%s", DELTA_FIX, fixture);
    ray_parquet_t* r = NULL;
    ray_error_clear();
    ray_t* err = ray_parquet_open(path, NULL, batch, &r);
    if (err || !r) {
        fprintf(stderr, "  delta %s open: %s\n", fixture, err ? ray_err_code(err) : "null");
        if (err) ray_error_free(err);
        return false;
    }
    pq_strref* refs = (pq_strref*)malloc((size_t)(want_rows > 0 ? want_rows : 1) * sizeof(*refs));
    if (!refs) { ray_parquet_close(r); return false; }
    pq_md5 md; pq_md5_init(&md);
    int64_t seen = 0, nulls = 0, nrefs = 0, minlen = 0, maxlen = 0, totallen = 0;
    bool first_tok = true, long_value = false, failed = false;
    enum { PQ_ANCHOR = 8 };
    char af[PQ_ANCHOR][32], al[4][32], sf_first[PQ_ANCHOR][32], sf_last[4][32];
    memset(al, 0, sizeof(al)); memset(sf_last, 0, sizeof(sf_last));
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        if (RAY_IS_ERR(t)) { failed = true; fprintf(stderr, "  delta %s read: %s / %s\n", fixture,
            ray_err_code(t) ? ray_err_code(t) : "(no code)", ray_error_msg() ? ray_error_msg() : "(no message)");
            ray_error_free(t); break; }
        ray_t* colv = ray_table_get_col_idx(t, col);
        int64_t nr = ray_table_nrows(t);
        if (!colv || colv->type != RAY_STR) {
            fprintf(stderr, "  delta %s col %d: not a string column\n", fixture, col);
            failed = true;
        }
        for (int64_t i = 0; !failed && i < nr; i++, seen++) {
            size_t len = 0;
            const char* sp = ray_str_vec_get(colv, i, &len);
            bool isnull = ray_vec_is_null(colv, i);
            if (e.nv) {   /* the full-value section of a small fixture */
                char tok[64];
                if (isnull) snprintf(tok, sizeof(tok), "N");
                else {
                    size_t take = len < sizeof(tok)-1 ? len : sizeof(tok)-1;
                    if (take) memcpy(tok, sp, take);
                    tok[take] = '\0';
                }
                if (seen >= e.nv || strcmp(e.vval[seen], tok)) {
                    fprintf(stderr, "  delta %s value row %lld: %s want %s\n", fixture,
                            (long long)seen, isnull ? "N" : tok,
                            seen < e.nv ? e.vval[seen] : "(none)");
                    failed = true;
                    break;
                }
            }
            if (!first_tok) pq_md5_update(&md, "|", 1);
            first_tok = false;
            if (isnull) { nulls++; pq_md5_update(&md, "NULL", 4); continue; }
            if (!sp) { failed = true; fprintf(stderr, "  delta %s col %d: unreadable value\n", fixture, col); break; }
            pq_md5_update(&md, sp, len);
            if (nrefs == 0) { minlen = maxlen = (int64_t)len; totallen = 0; }
            if ((int64_t)len < minlen) minlen = (int64_t)len;
            if ((int64_t)len > maxlen) maxlen = (int64_t)len;
            totallen += (int64_t)len;
            char* copy = (char*)malloc(len);
            if (!copy) { failed = true; break; }
            memcpy(copy, sp, len);
            if (nrefs < want_rows) {
                refs[nrefs].s = copy; refs[nrefs].len = len; nrefs++;
            } else { free(copy); continue; }   /* a surplus row fails the count check */
            if (long_pre >= 0) {   /* the long-prefix anchor, whole values */
                bool lok = (int64_t)len == long_pre + (int64_t)suffix_w;
                for (int64_t k = 0; lok && k < long_pre; k++) if (sp[k] != long_char) lok = false;
                if (!lok) long_bad = true;
                if (nrefs <= PQ_ANCHOR) long_first[nrefs-1] = lok;
                long_last[nrefs & 3] = lok;
            }
            if (nrefs <= PQ_ANCHOR) {
                if (len <= 31) { memcpy(af[nrefs - 1], sp, len); af[nrefs - 1][len] = '\0'; }
                else long_value = true;
                if (suffix_w) pq_suffix_token(sp, len, suffix_w, sf_first[nrefs - 1]);
            }
            if (suffix_w) pq_suffix_token(sp, len, suffix_w, sf_last[nrefs & 3]);
            if (len <= 31) { memcpy(al[nrefs & 3], sp, len); al[nrefs & 3][len] = '\0'; }
            else al[nrefs & 3][0] = '\0';
        }
        ray_release(t);
    }
    ray_parquet_close(r);
    bool ok = !failed && seen == want_rows;
    if (!ok) fprintf(stderr, "  delta %s batch %lld: rows %lld/%lld failed=%d\n",
                     fixture, (long long)batch, (long long)seen, (long long)want_rows, (int)failed);
    if (ok && !prefix[0]) {
        const char* sn = pq_expect_get(&e, "nulls");
        if (sn) {
            ok = nulls == strtoll(sn, NULL, 10);
            if (!ok) fprintf(stderr, "  delta %s: nulls %lld want %s\n", fixture, (long long)nulls, sn);
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%sminlen", pfx);
        const char* s = pq_expect_get(&e, key);
        if (s && strcmp(s, "-")) {
            ok = minlen == strtoll(s, NULL, 10);
            if (!ok) fprintf(stderr, "  delta %s col %d: %sminlen %lld want %s\n", fixture, col, pfx, (long long)minlen, s);
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%smaxlen", pfx);
        const char* s = pq_expect_get(&e, key);
        if (s && strcmp(s, "-")) {
            ok = maxlen == strtoll(s, NULL, 10);
            if (!ok) fprintf(stderr, "  delta %s col %d: %smaxlen %lld want %s\n", fixture, col, pfx, (long long)maxlen, s);
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%stotallen", pfx);
        const char* s = pq_expect_get(&e, key);
        if (s && strcmp(s, "-")) {
            ok = totallen == strtoll(s, NULL, 10);
            if (!ok) fprintf(stderr, "  delta %s col %d: %stotallen %lld want %s\n", fixture, col, pfx, (long long)totallen, s);
        }
    }
    if (ok && nrefs) {
        qsort(refs, (size_t)nrefs, sizeof(*refs), pq_strref_cmp);
        int64_t distinct = 0;
        for (int64_t i = 0; i < nrefs; i++)
            if (!i || pq_strref_cmp(&refs[i-1], &refs[i])) distinct++;
        snprintf(key, sizeof(key), "%sdistinct", pfx);
        const char* s = pq_expect_get(&e, key);
        ok = s && distinct == strtoll(s, NULL, 10);
        if (!ok) fprintf(stderr, "  delta %s col %d: %sdistinct %lld want %s\n",
                         fixture, col, pfx, (long long)distinct, s ? s : "(none)");
    }
    if (ok) {
        char hex[33]; pq_md5_hex(&md, hex);
        snprintf(key, sizeof(key), "%sdigest", pfx);
        const char* want = pq_expect_get(&e, key);
        ok = want && !strcmp(hex, want);
        if (!ok) fprintf(stderr, "  delta %s col %d: %sdigest %s want %s\n",
                         fixture, col, pfx, hex, want ? want : "(none)");
    }
    if (ok) {
        snprintf(key, sizeof(key), "%sanchors first", pfx);
        const char* a = pq_expect_get(&e, key);
        if (a) {
            char got[PQ_ANCHOR][32];
            int ng = 0;
            if (long_value) {
                ok = false;
                fprintf(stderr, "  delta %s col %d: %sanchors first exceeds the 31-byte token; use anchor_suffix\n", fixture, col, pfx);
            } else {
                for (int i = 0; i < PQ_ANCHOR && i < (int)nrefs; i++) snprintf(got[ng++], 32, "%.31s", af[i]);
                ok = pq_tokens_equal(a, got, ng);
                if (!ok) fprintf(stderr, "  delta %s col %d: %sanchor values (first)\n", fixture, col, pfx);
            }
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%sanchors last", pfx);
        const char* a = pq_expect_get(&e, key);
        if (a) {
            char got[4][32];
            int ng = 0;
            int start = nrefs >= 4 ? (int)((nrefs + 1) & 3) : 0;
            for (int k = 0; k < 4; k++) {
                int idx = (start + k) & 3;
                if (al[idx][0]) snprintf(got[ng++], 32, "%.31s", al[idx]);
            }
            ok = pq_tokens_equal(a, got, ng);
            if (!ok) fprintf(stderr, "  delta %s col %d: %sanchor values (last)\n", fixture, col, pfx);
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%sanchor_suffix first", pfx);
        const char* a = pq_expect_get(&e, key);
        if (a) {
            char got[PQ_ANCHOR][32];
            int ng = 0;
            for (int i = 0; i < PQ_ANCHOR && i < (int)nrefs; i++) snprintf(got[ng++], 32, "%.31s", sf_first[i]);
            ok = pq_tokens_equal(a, got, ng);
            if (!ok) fprintf(stderr, "  delta %s col %d: %sanchor suffix values (first)\n", fixture, col, pfx);
        }
    }
    if (ok) {
        snprintf(key, sizeof(key), "%sanchor_suffix last", pfx);
        const char* a = pq_expect_get(&e, key);
        if (a) {
            char got[4][32];
            int ng = 0;
            int start = nrefs >= 4 ? (int)((nrefs + 1) & 3) : 0;
            for (int k = 0; k < 4; k++) {
                int idx = (start + k) & 3;
                if (sf_last[idx][0]) snprintf(got[ng++], 32, "%.31s", sf_last[idx]);
            }
            ok = pq_tokens_equal(a, got, ng);
            if (!ok) fprintf(stderr, "  delta %s col %d: %sanchor suffix values (last)\n", fixture, col, pfx);
        }
    }
    if (ok && long_pre >= 0) {
        ok = !long_bad;
        for (int i = 0; ok && i < PQ_ANCHOR && i < (int)nrefs; i++) ok = long_first[i];
        if (ok && nrefs >= 4) for (int k = 0; k < 4; k++) if (!long_last[k]) ok = false;
        if (!ok) fprintf(stderr, "  delta %s col %d: long-prefix anchor rows\n", fixture, col);
    }
    for (int64_t i = 0; i < nrefs; i++) free((void*)refs[i].s);
    free(refs);
    return ok;
}
/* Decode one fixture through the reader at `batch` rows and compare every
 * reader-visible aggregate, the canonical digest and the anchors with the
 * expected.txt block. The RAY_STR call is the same comparison over a string
 * column 0, so a Stage 2 string fixture entry reaches the anchor_suffix
 * check without new test code. */
static bool pq_delta_check(const char* fixture, int type, int64_t batch) {
    if (type == RAY_STR) return pq_delta_string_check(fixture, 0, "", batch);
    pq_expect e;
    if (!pq_expect_load(&e, fixture)) {
        fprintf(stderr, "  delta %s: no expected block\n", fixture);
        return false;
    }
    const char* srows = pq_expect_get(&e, "rows");
    int64_t want_rows = srows ? strtoll(srows, NULL, 10) : -1;
    if (want_rows < 0) { fprintf(stderr, "  delta %s: no rows field\n", fixture); return false; }
    ray_parquet_t* r = NULL;
    ray_error_clear();
    char path[256];
    snprintf(path, sizeof(path), "%s%s", DELTA_FIX, fixture);
    ray_t* err = ray_parquet_open(path, NULL, batch, &r);
    if (err || !r) {
        fprintf(stderr, "  delta %s open: %s\n", fixture, err ? ray_err_code(err) : "null");
        if (err) ray_error_free(err);
        return false;
    }
    int64_t* vals = (int64_t*)malloc((size_t)want_rows * sizeof(int64_t));
    if (!vals) { ray_parquet_close(r); return false; }
    pq_md5 md; pq_md5_init(&md);
    int64_t seen = 0, nulls = 0, nvals = 0, min = 0, max = 0, sum = 0;
    char raw_first[8][32], raw_last[4][32], nn_first[8][32], nn_last[4][32];
    int nrawf = 0, nnnf = 0;
    memset(raw_last, 0, sizeof(raw_last)); memset(nn_last, 0, sizeof(nn_last));
    bool failed = false;
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        if (RAY_IS_ERR(t)) { failed = true; fprintf(stderr, "  delta %s read: %s / %s\n", fixture,
            ray_err_code(t) ? ray_err_code(t) : "(no code)", ray_error_msg() ? ray_error_msg() : "(no message)");
            ray_error_free(t); break; }
        ray_t* col = ray_table_get_col_idx(t, 0);
        int64_t nr = ray_table_nrows(t);
        for (int64_t i = 0; i < nr; i++, seen++) {
            bool isnull = ray_vec_is_null(col, i);
            int64_t v = 0;
            if (!isnull) v = type == RAY_I64 ? ((int64_t*)ray_data(col))[i] : ((int32_t*)ray_data(col))[i];
            char tok[32];
            if (isnull) snprintf(tok, sizeof(tok), "N");
            else snprintf(tok, sizeof(tok), "%lld", (long long)v);
            if (e.nv && seen < e.nv && strcmp(e.vval[seen], isnull ? "N" : tok)) {
                fprintf(stderr, "  delta %s value row %lld: %s want %s\n", fixture,
                        (long long)seen, isnull ? "N" : tok, e.vval[seen]);
                failed = true;
            }
            pq_md5_token(&md, seen == 0, isnull, v);
            /* The row-window rings record every row, a null row as "N": the
             * anchor block selects them when its recorded list carries a null
             * token. The anchor blocks are reader-visible by design, carrying
             * recorded first/last values rather than internal metadata. */
            if (nrawf < 8) snprintf(raw_first[nrawf++], 32, "%.31s", tok);
            snprintf(raw_last[seen & 3], 32, "%.31s", tok);
            if (isnull) { nulls++; continue; }
            if (!nvals) { min = max = sum = v; }
            else {
                if (v < min) min = v;
                if (v > max) max = v;
                sum += v;
            }
            if (nvals < want_rows) vals[nvals++] = v;   /* a surplus row fails the count */
            if (nnnf < 8) snprintf(nn_first[nnnf++], 32, "%.31s", tok);
            snprintf(nn_last[nvals & 3], 32, "%.31s", tok);
        }
        ray_release(t);
    }
    ray_parquet_close(r);
    bool ok = !failed && seen == want_rows;
    if (!ok) fprintf(stderr, "  delta %s batch %lld: rows %lld/%lld failed=%d\n",
                     fixture, (long long)batch, (long long)seen, (long long)want_rows, (int)failed);
    if (ok) {
        const char* sn = pq_expect_get(&e, "nulls");
        ok = sn && nulls == strtoll(sn, NULL, 10);
        if (!ok) fprintf(stderr, "  delta %s: nulls %lld\n", fixture, (long long)nulls);
    }
    if (ok) {
        const char* s = pq_expect_get(&e, "min");
        if (s && strcmp(s, "-")) ok = min == strtoll(s, NULL, 10);
        if (ok) { s = pq_expect_get(&e, "max"); if (s && strcmp(s, "-")) ok = max == strtoll(s, NULL, 10); }
        if (ok) { s = pq_expect_get(&e, "sum"); if (s && strcmp(s, "-")) ok = sum == strtoll(s, NULL, 10); }
        if (!ok) fprintf(stderr, "  delta %s: min/max/sum %lld %lld %lld\n",
                         fixture, (long long)min, (long long)max, (long long)sum);
    }
    if (ok) {
        qsort(vals, (size_t)nvals, sizeof(*vals), pq_i64_cmp);
        int64_t distinct = 0;
        for (int64_t i = 0; i < nvals; i++) if (!i || vals[i] != vals[i-1]) distinct++;
        const char* s = pq_expect_get(&e, "distinct");
        ok = s && distinct == strtoll(s, NULL, 10);
        if (!ok) fprintf(stderr, "  delta %s: distinct %lld\n", fixture, (long long)distinct);
    }
    if (ok) {
        char hex[33]; pq_md5_hex(&md, hex);
        const char* want = pq_expect_get(&e, "digest");
        ok = want && !strcmp(hex, want);
        if (!ok) fprintf(stderr, "  delta %s: digest %s want %s\n", fixture, hex, want ? want : "(none)");
    }
    /* Anchors: a list holding N is read row by row; otherwise it is the
     * first/last non-null values, as 6.2 records them. */
    if (ok) {
        const char* a = pq_expect_get(&e, "anchors first");
        if (a) {
            char want[16][32];
            int nw = pq_split_tokens(a, want, 16);
            bool has_null = false;
            for (int i = 0; i < nw; i++) if (!strcmp(want[i], "N")) has_null = true;
            char got[8][32];
            int ng = 0;
            if (has_null) { for (int i = 0; i < nrawf && i < 8; i++) snprintf(got[ng++], 32, "%.31s", raw_first[i]); }
            else { for (int i = 0; i < nnnf && i < 8; i++) snprintf(got[ng++], 32, "%.31s", nn_first[i]); }
            ok = pq_tokens_equal(a, got, ng);
            if (!ok) fprintf(stderr, "  delta %s: first anchors\n", fixture);
        }
    }
    if (ok) {
        const char* a = pq_expect_get(&e, "anchors last");
        if (a) {
            char want[16][32];
            int nw = pq_split_tokens(a, want, 16);
            bool has_null = false;
            for (int i = 0; i < nw; i++) if (!strcmp(want[i], "N")) has_null = true;
            char got[4][32];
            int ng = 0;
            if (has_null) {
                int start = seen >= 4 ? (int)(seen & 3) : 0;
                for (int k = 0; k < 4; k++) {
                    int idx = (start + k) & 3;
                    if (raw_last[idx][0]) snprintf(got[ng++], 32, "%.31s", raw_last[idx]);
                }
            } else {
                /* nn_last is addressed by the 1-based value count, so the
                 * oldest slot of the last four sits at (nvals+1) & 3. */
                int start = nvals >= 4 ? (int)((nvals + 1) & 3) : 0;
                for (int k = 0; k < 4; k++) {
                    int idx = (start + k) & 3;
                    if (nn_last[idx][0]) snprintf(got[ng++], 32, "%.31s", nn_last[idx]);
                }
            }
            ok = pq_tokens_equal(a, got, ng);
            if (!ok) fprintf(stderr, "  delta %s: last anchors\n", fixture);
        }
    }
    free(vals);
    return ok;
}

/* The test writer for delta_errors: one REQUIRED column, one DELTA data page
 * whose value stream is the crafted bytes. The page header stays consistent
 * with the file; only the codec stream is malformed.  The column takes an
 * optional DECIMAL annotation (converted type 5): scale and precision, or -1
 * for an unannotated column. */
static bool pq_delta_synth_full(const char* path, int physical, int encoding,
                                int64_t dec_scale, int64_t dec_prec,
                                const uint8_t* stream, size_t n, int64_t rows) {
    pq_buf f = {0};
    pb_bytes(&f, "PAR1", 4);
    int64_t start = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 0);
    pb_i(&f, &last, 2, PB_I32, (int64_t)n);
    pb_i(&f, &last, 3, PB_I32, (int64_t)n);
    pb_field(&f, &last, 5, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 1, PB_I32, rows); pb_i(&f, &l, 2, PB_I32, encoding);
      pb_i(&f, &l, 3, PB_I32, 3); pb_i(&f, &l, 4, PB_I32, 3); pb_byte(&f, 0); }
    pb_byte(&f, 0);
    pb_bytes(&f, stream, n);
    int64_t size = (int64_t)f.n - start;
    int64_t footer = (int64_t)f.n;
    last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, physical); pb_i(&f, &l, 3, PB_I32, 0);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "id", 2);
      if (dec_scale >= 0) { pb_i(&f, &l, 6, PB_I32, 5);
                            pb_i(&f, &l, 7, PB_I32, dec_scale);
                            pb_i(&f, &l, 8, PB_I32, dec_prec); }
      pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, start);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, physical);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 1, PB_I32); pb_zz(&f, 5);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "id", 2);
          pb_i(&f, &lm, 4, PB_I32, 0);
          pb_i(&f, &lm, 5, PB_I64, rows);
          pb_i(&f, &lm, 6, PB_I64, size);
          pb_i(&f, &lm, 7, PB_I64, size);
          pb_i(&f, &lm, 9, PB_I64, start); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, size); pb_i(&f, &l, 3, PB_I64, rows); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
static bool pq_delta_synth_enc(const char* path, int physical, int encoding, const uint8_t* stream, size_t n, int64_t rows) {
    return pq_delta_synth_full(path,physical,encoding,-1,-1,stream,n,rows);
}
static bool pq_delta_synth(const char* path, int physical, const uint8_t* stream, size_t n, int64_t rows) {
    return pq_delta_synth_enc(path,physical,5,stream,n,rows);
}
/* The v2 counterpart: an OPTIONAL column, definition levels in the page
 * body, and a declared null count the crafted case can make disagree. */
static bool pq_delta_synth_v2(const char* path, int physical, const uint8_t* stream, size_t n,
                              int64_t rows, const uint8_t* levels, size_t levels_n,
                              int64_t declared_nulls) {
    pq_buf f = {0};
    pb_bytes(&f, "PAR1", 4);
    int64_t start = (int64_t)f.n;
    int64_t body_n = (int64_t)levels_n + (int64_t)n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 3);
    pb_i(&f, &last, 2, PB_I32, body_n);
    pb_i(&f, &last, 3, PB_I32, body_n);
    pb_field(&f, &last, 8, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 1, PB_I32, rows); pb_i(&f, &l, 2, PB_I32, declared_nulls);
      pb_i(&f, &l, 3, PB_I32, rows); pb_i(&f, &l, 4, PB_I32, 5);
      pb_i(&f, &l, 5, PB_I32, (int64_t)levels_n); pb_i(&f, &l, 6, PB_I32, 0);
      pb_field(&f, &l, 7, 1); pb_byte(&f, 0); }
    pb_byte(&f, 0);
    pb_bytes(&f, levels, levels_n);
    pb_bytes(&f, stream, n);
    int64_t size = (int64_t)f.n - start;
    int64_t footer = (int64_t)f.n;
    last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, physical); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "id", 2); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, start);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, physical);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 1, PB_I32); pb_zz(&f, 5);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "id", 2);
          pb_i(&f, &lm, 4, PB_I32, 0);
          pb_i(&f, &lm, 5, PB_I64, rows);
          pb_i(&f, &lm, 6, PB_I64, size);
          pb_i(&f, &lm, 7, PB_I64, size);
          pb_i(&f, &lm, 9, PB_I64, start); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, size); pb_i(&f, &l, 3, PB_I64, rows); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
/* A crafted DELTA stream: header (block 128, four miniblocks) and the
 * caller's body bytes. */
static void pq_delta_head(pq_buf* b, uint64_t total) {
    pb_var(b, 128); pb_var(b, 4); pb_var(b, total); pb_zz(b, 0);
}
/* A crafted DELTA stream must be refused with `want` in the message. `enc`
 * names the synthesizer: -1 a DELTA_BINARY_PACKED value page of `physical`
 * (pq_delta_synth); 6 or 7 a DELTA_LENGTH_BYTE_ARRAY / DELTA_BYTE_ARRAY page
 * (pq_delta_synth_enc); `levels` a v2 page whose recorded null count
 * disagrees with its definition levels (pq_delta_synth_v2). */
static bool pq_delta_reject(const char* fixture, int64_t rows, const uint8_t* stream, size_t n,
                            int physical, int encoding, const uint8_t* levels, size_t levels_n,
                            const char* want) {
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-delta-reject-%s-%d.parquet", fixture, (int)getpid());
    bool ok = levels ? pq_delta_synth_v2(path, 1, stream, n, rows, levels, levels_n, 0)
            : encoding >= 0 ? pq_delta_synth_enc(path, physical, encoding, stream, n, rows)
            : pq_delta_synth(path, physical, stream, n, rows);
    if (!ok) return false;
    ray_error_clear();
    ray_parquet_t* r = NULL;
    ray_t* e = ray_parquet_open(path, NULL, 65536, &r);
    ok = !e && r;
    if (e) ray_error_free(e);
    if (ok) {
        ray_t* t = ray_parquet_next(r);
        ok = t && RAY_IS_ERR(t);
        if (t) {
            if (ok) {
                const char* msg = ray_error_msg();
                ok = ray_err_code(t) && !strcmp(ray_err_code(t), "parquet") &&
                     msg && strstr(msg, want) != NULL;
                if (!ok) fprintf(stderr, "  delta reject %s: got %s / %s\n", fixture,
                                 ray_err_code(t) ? ray_err_code(t) : "(no code)", msg ? msg : "(no message)");
            }
            ray_error_free(t);
        }
    }
    if (r) ray_parquet_close(r);
    unlink(path);
    return ok;
}
static test_result_t test_pq_delta_binary_packed(void) {
    static const struct { const char* name; int type; } fixtures[] = {
        {"dbp-i64-v1.parquet", RAY_I64},
        {"dbp-i64-v2page.parquet", RAY_I64},
        {"dbp-i32-v1.parquet", RAY_I32},
        {"dbp-i32-nulls-v2.parquet", RAY_I32},
        {"dbp-i32-date.parquet", RAY_DATE},
        {"dbp-i32-overflow.parquet", RAY_I32},
        {"dbp-allnull.parquet", RAY_I32},
        {"dbp-i64-required.parquet", RAY_I64},
        {"dbp-i64-2page.parquet", RAY_I64},
        {"dbp-i64-multirg.parquet", RAY_I64},
        {"dbp-i64-snappy.parquet", RAY_I64},
    };
    int64_t batches[] = {3, 4096, 65536};
    for (size_t i = 0; i < sizeof(fixtures)/sizeof(fixtures[0]); i++)
        for (size_t b = 0; b < sizeof(batches)/sizeof(batches[0]); b++)
            TEST_ASSERT_TRUE(pq_delta_check(fixtures[i].name, fixtures[i].type, batches[b]));
    /* A one-row batch crosses page and row-group boundaries repeatedly. */
    TEST_ASSERT_TRUE(pq_delta_check("dbp-i64-2page.parquet", RAY_I64, 1));
    TEST_ASSERT_TRUE(pq_delta_check("dbp-i64-multirg.parquet", RAY_I64, 1));
#if defined(DEBUG)
    /* A certifying PLAIN read primes the seam; the DELTA page must not run
     * the certification prepass or its counter would move. */
    char plain[160];
    snprintf(plain, sizeof(plain), "/tmp/rayforce-pq-delta-cert-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_synth_optional(plain, 20000, 1, 0, false));
    ray_parquet_t* pr = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(plain, NULL, 65536, &pr));
    ray_t* pt = ray_parquet_next(pr);
    TEST_ASSERT_TRUE(pt && !RAY_IS_ERR(pt));
    TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(), 20000);
    ray_release(pt); ray_parquet_close(pr); unlink(plain);
    int64_t id = ray_sym_intern("id", 2);
    ray_t* idcols = ray_vec_from_raw(RAY_SYM, &id, 1);
    ray_error_clear();
    ray_parquet_t* dr = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(DELTA_FIX "dbp-i64-v1.parquet", idcols, 65536, &dr));
    ray_t* dt = ray_parquet_next(dr);
    TEST_ASSERT_TRUE(dt && !RAY_IS_ERR(dt));
    TEST_ASSERT_EQ_I(ray_parquet_test_cert_levels(), 20000);
    TEST_ASSERT_EQ_I(ray_table_nrows(dt), 10000);
    ray_release(dt); ray_parquet_close(dr); ray_release(idcols);
#endif
    /* Strict mode refuses the first native sentinel (row 0). */
    ray_error_clear();
    ray_t* opts = pq_strict_options();
    TEST_ASSERT_NOT_NULL(opts);
    ray_t* se = ray_parquet_read(DELTA_FIX "dbp-i32-overflow.parquet", opts);
    ray_release(opts);
    TEST_ASSERT_TRUE(se && RAY_IS_ERR(se));
    TEST_ASSERT_TRUE(ray_err_code(se) && !strcmp(ray_err_code(se), "parquet"));
    const char* msg = ray_error_msg();
    TEST_ASSERT_TRUE(msg && strstr(msg, "value conversion or allocation failed"));
    ray_error_free(se);
#if defined(DEBUG)
    /* The value phase is interruptible between coarse checkpoints; the seam
     * fires at its THIRD checkpoint inside the 10,000-row DELTA page, so the
     * recorded count proves the 4,096-value cadence ran (a reader that checked
     * once at page start records 0 and fails this bound). */
    ray_clear_interrupt();
    ray_parquet_t* cr = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(DELTA_FIX "dbp-i64-v1.parquet", NULL, 65536, &cr));
    ray_parquet_test_delta_interrupt_after(3);
    ray_t* ct = ray_parquet_next(cr);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(ct && RAY_IS_ERR(ct));
    TEST_ASSERT_TRUE(ray_err_code(ct) && !strcmp(ray_err_code(ct), "cancel"));
    TEST_ASSERT_TRUE(ray_parquet_test_delta_values() > 4096 &&
                     ray_parquet_test_delta_values() <= 8192);
    ray_error_free(ct);
    ray_parquet_close(cr);
#endif
    PASS();
}
/* ---- Stage 2: DELTA byte-array streams ------------------------------------
 * A minimal DELTA_BINARY_PACKED encoder, enough to build fixture pages and
 * malformed streams in the test tree. */
static void pq_dpb_head(pq_buf* b, int64_t total, int64_t first) {
    pb_var(b, 128); pb_var(b, 4); pb_var(b, (uint64_t)total); pb_zz(b, first);
}
static unsigned pq_dpb_width(uint64_t x) { unsigned n = 0; while (x) { n++; x >>= 1; } return n; }
/* Least-significant-bit-first packing, one bit at a time.  A 64-bit
 * accumulator cannot hold a wide value shifted by a nonzero bit offset, so
 * widths above 56 dropped their high bits; the offset is unavoidable in a
 * miniblock, so the packer emits bits instead of words. */
static void pq_dpb_pack(pq_buf* b, const uint64_t* v, int n, unsigned width) {
    if (!width) return;
    assert(width <= 64);
    uint64_t acc = 0; unsigned bits = 0;
    for (int i = 0; i < n; i++)
        for (unsigned k = 0; k < width; k++) {
            acc |= (uint64_t)((v[i] >> k) & 1u) << bits;
            if (++bits == 8) { pb_byte(b, (uint8_t)acc); acc = 0; bits = 0; }
        }
    if (bits) pb_byte(b, (uint8_t)acc);
}
static void pq_dpb_write(pq_buf* b, const int64_t* v, int n) {
    pq_dpb_head(b, n, v[0]);
    for (int start = 1; start < n; start += 128) {
        int m = n-start < 128 ? n-start : 128;
        int64_t d[128], mn = INT64_MAX;
        /* Wrapping subtraction: an extreme value pair is representable in the
         * unsigned remainder but not in a signed difference. */
        for (int i = 0; i < m; i++) {
            d[i] = (int64_t)((uint64_t)v[start+i] - (uint64_t)v[start+i-1]);
            if (d[i] < mn) mn = d[i];
        }
        pb_zz(b, mn);
        uint64_t rem[128]; unsigned width[4] = {0,0,0,0};
        for (int i = 0; i < m; i++) rem[i] = (uint64_t)d[i] - (uint64_t)mn;
        for (int mi = 0; mi < 4; mi++) {
            uint64_t mx = 0;
            for (int i = mi*32; i < m && i < mi*32+32; i++) if (rem[i] > mx) mx = rem[i];
            width[mi] = pq_dpb_width(mx); pb_byte(b, (uint8_t)width[mi]);
        }
        for (int mi = 0; mi < 4; mi++) {
            uint64_t v32[32] = {0}; int cnt = 0;
            for (int i = mi*32; i < m && i < mi*32+32; i++) v32[cnt++] = rem[i];
            if (cnt) pq_dpb_pack(b, v32, 32, width[mi]);
        }
    }
}
/* One all-present definition-level stream, 4-byte length prefixed. */
static void pq_levels_all(pq_buf* b, int64_t rows) {
    pq_buf lv = {0};
    pb_var(&lv, (uint64_t)rows << 1); pb_byte(&lv, 1);   /* level 1: present */
    uint32_t n = (uint32_t)lv.n;
    pb_bytes(b, &n, 4); pb_bytes(b, lv.p, lv.n);
    ray_sys_free(lv.p);
}
static void pq_ids_packed(pq_buf* b, const uint8_t* ids, int n, unsigned width) {
    int groups = (n+7)/8;
    pb_var(b, (uint64_t)((groups<<1)|1));
    uint64_t v[8*64]; int cnt = 0;
    for (int g = 0; g < groups; g++)
        for (int i = 0; i < 8; i++) v[cnt++] = ids[g*8+i < n ? g*8+i : n-1];
    pq_dpb_pack(b, v, cnt, width);   /* the bit packer is encoding-agnostic */
}
/* A one-page INT64 DELTA file whose stream the packer builds; the decoded
 * values must match.  Width 63 crosses byte boundaries and width 64 fills a
 * miniblock, so both reach the packer's full-width path. */
static bool pq_dpb_width_case(const char* tag, const int64_t* v, int n, const int64_t* want) {
    pq_buf s = {0};
    pq_dpb_write(&s, v, n);
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-dpb-%s-%d.parquet", tag, (int)getpid());
    bool ok = pq_delta_synth(path, 2, s.p, s.n, n);
    ray_sys_free(s.p);
    ray_error_clear();
    ray_t* t = ok ? ray_parquet_read(path, NULL) : NULL;
    ok = ok && t && !RAY_IS_ERR(t) && ray_table_nrows(t) == n;
    if (ok) {
        ray_t* col = ray_table_get_col_idx(t, 0);
        const int64_t* got = (const int64_t*)ray_data(col);
        for (int i = 0; i < n; i++)
            if (got[i] != want[i]) {
                fprintf(stderr, "  dpb %s row %d: %lld want %lld\n", tag, i,
                        (long long)got[i], (long long)want[i]);
                ok = false;
            }
    } else if (t && RAY_IS_ERR(t)) {
        fprintf(stderr, "  dpb %s: %s / %s\n", tag,
                ray_err_code(t) ? ray_err_code(t) : "(no code)",
                ray_error_msg() ? ray_error_msg() : "(no message)");
    }
    if (t) { if (RAY_IS_ERR(t)) ray_error_free(t); else ray_release(t); }
    unlink(path);
    return ok;
}
static test_result_t test_pq_delta_dpb_width(void) {
    static const int64_t v63[] = {0, 0, INT64_MAX};
    static const int64_t v64[] = {0, INT64_MIN, -1};
    TEST_ASSERT_TRUE(pq_dpb_width_case("w63", v63, 3, v63));
    TEST_ASSERT_TRUE(pq_dpb_width_case("w64", v64, 3, v64));
    PASS();
}
/* INT32 DELTA_BINARY_PACKED streams written in 64-bit arithmetic: alternating
 * values at the INT32 edges give a min delta of -4,294,967,295 and 33-bit
 * miniblocks, and a header whose first value is 2^31.  Both decode; the
 * reconstructed values truncate to 32 bits. */
static test_result_t test_pq_delta_i32_wide(void) {
    enum { N = 100000 };
    int64_t* v = ray_alloc_raw((size_t)N*sizeof(*v));
    TEST_ASSERT_NOT_NULL(v);
    for (int i = 0; i < N; i++) v[i] = (i & 1) ? INT32_MAX : INT32_MIN;
    pq_buf s = {0}; pq_dpb_write(&s, v, N);
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-i32wide-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_delta_synth(path, 1, s.p, s.n, N));
    ray_sys_free(s.p);
    ray_t* t = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(t != NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), N);
    ray_t* col = ray_table_get_col_idx(t, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I32);
    {
        const int32_t* got = (const int32_t*)ray_data(col);
        int bad = 0, first = -1;
        for (int i = 0; i < N; i++) if (got[i] != (int32_t)v[i]) { if (!bad) first = i; bad++; }
        if (bad) fprintf(stderr, "  i32 wide: %d rows differ, first %d: %d\n", bad, first, (int)got[first]);
        TEST_ASSERT_EQ_I(bad, 0);
    }
    ray_release(t);
    unlink(path);
    /* A block min delta outside int32: the second value is 0 + 2^31. */
    pq_buf h = {0};
    pq_delta_head(&h, 2); pb_zz(&h, INT64_C(2147483648));
    pb_byte(&h, 0); pb_byte(&h, 0); pb_byte(&h, 0); pb_byte(&h, 0);
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-i32delta-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_delta_synth(path, 1, h.p, h.n, 2));
    ray_sys_free(h.p);
    t = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(t != NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    {
        const int32_t* got = (const int32_t*)ray_data(ray_table_get_col_idx(t, 0));
        TEST_ASSERT_EQ_I(got[0], 0);
        TEST_ASSERT_EQ_I(got[1], INT32_MIN);
    }
    ray_release(t);
    unlink(path);
    /* A header first value outside int32 truncates the same way. */
    pq_buf f = {0};
    pq_dpb_head(&f, 1, INT64_C(2147483648));
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-i32first-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_delta_synth(path, 1, f.p, f.n, 1));
    ray_sys_free(f.p);
    t = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(t != NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(((const int32_t*)ray_data(ray_table_get_col_idx(t, 0)))[0], INT32_MIN);
    ray_release(t);
    unlink(path);
    ray_free_raw(v);
    PASS();
}
/* A BYTE_ARRAY DECIMAL read through the DELTA string arms: the batch vector
 * is F64, so the arm's string-pool bound must be guarded by PQ_STRCOL. */
static test_result_t test_pq_delta_decimal(void) {
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-ddec-%d.parquet", (int)getpid());
    /* DELTA_LENGTH_BYTE_ARRAY: two big-endian integers, 1 and 2. */
    pq_buf s = {0};
    int64_t len[] = {2,2};
    pq_dpb_write(&s, len, 2);
    static const uint8_t lbody[] = {0,1,0,2};
    pb_bytes(&s, lbody, sizeof(lbody));
    TEST_ASSERT_TRUE(pq_delta_synth_full(path, 6, 6, 2, 10, s.p, s.n, 2));
    s.n = 0;
    ray_t* t = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(t != NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, 0)->type, RAY_F64);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[0] == 1/1e2);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[1] == 2/1e2);
    ray_release(t);
    unlink(path);
    /* DELTA_BYTE_ARRAY: the second value is the first byte of the first plus
     * one suffix byte, so the two integers are again 1 and 2. */
    int64_t pre[] = {0,1}, suf[] = {2,1};
    pq_dpb_write(&s, pre, 2);
    pq_dpb_write(&s, suf, 2);
    static const uint8_t d0[] = {0,1}, d1[] = {2};
    pb_bytes(&s, d0, sizeof(d0)); pb_bytes(&s, d1, sizeof(d1));
    TEST_ASSERT_TRUE(pq_delta_synth_full(path, 6, 7, 2, 10, s.p, s.n, 2));
    ray_sys_free(s.p);
    t = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(t != NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, 0)->type, RAY_F64);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[0] == 1/1e2);
    TEST_ASSERT_TRUE(((double*)ray_data(ray_table_get_col_idx(t,0)))[1] == 2/1e2);
    ray_release(t);
    unlink(path);
    PASS();
}
static void pq_page_v1(pq_buf* f, const pq_buf* body, int encoding, int64_t rows) {
    int last = 0;
    pb_i(f, &last, 1, PB_I32, 0);
    pb_i(f, &last, 2, PB_I32, (int64_t)body->n);
    pb_i(f, &last, 3, PB_I32, (int64_t)body->n);
    pb_field(f, &last, 5, PB_STRUCT);
    { int l = 0; pb_i(f, &l, 1, PB_I32, rows); pb_i(f, &l, 2, PB_I32, encoding);
      pb_i(f, &l, 3, PB_I32, 3); pb_i(f, &l, 4, PB_I32, 3); pb_byte(f, 0); }
    pb_byte(f, 0);
    pb_bytes(f, body->p, body->n);
}
static void pq_page_dict(pq_buf* f, const pq_buf* body, int64_t entries) {
    int last = 0;
    pb_i(f, &last, 1, PB_I32, 2);
    pb_i(f, &last, 2, PB_I32, (int64_t)body->n);
    pb_i(f, &last, 3, PB_I32, (int64_t)body->n);
    pb_field(f, &last, 7, PB_STRUCT);
    { int l = 0; pb_i(f, &l, 1, PB_I32, entries); pb_i(f, &l, 2, PB_I32, 0); pb_byte(f, 0); }
    pb_byte(f, 0);
    pb_bytes(f, body->p, body->n);
}
static void pq_plain_str(pq_buf* b, const char* s) {
    uint32_t n = (uint32_t)strlen(s);
    pb_bytes(b, &n, 4); pb_bytes(b, s, n);
}
/* A one-column file whose single chunk holds a dictionary page and the given
 * v1 data pages in order: dictionary, PLAIN, DELTA_LENGTH_BYTE_ARRAY,
 * DELTA_BYTE_ARRAY, dictionary again, then PLAIN, so the DELTA string codecs'
 * shared length stream is re-initialised across the 6 -> 7 boundary. */
static bool pq_write_transitions(const char* path) {
    pq_buf f = {0}; pb_bytes(&f, "PAR1", 4);
    int64_t dict_off = (int64_t)f.n;
    { pq_buf d = {0}; pq_plain_str(&d, "alpha"); pq_plain_str(&d, "beta");
      pq_page_dict(&f, &d, 2); ray_sys_free(d.p); }
    int64_t data_off = (int64_t)f.n;
    { pq_buf b = {0}; pq_levels_all(&b, 4); pb_byte(&b, 1);
      static const uint8_t ids[] = {0,1,0,1}; pq_ids_packed(&b, ids, 4, 1);
      pq_page_v1(&f, &b, 8, 4); ray_sys_free(b.p); }
    { pq_buf b = {0}; pq_levels_all(&b, 4);
      pq_plain_str(&b, "plain"); pq_plain_str(&b, "x"); pq_plain_str(&b, "plain"); pq_plain_str(&b, "x");
      pq_page_v1(&f, &b, 0, 4); ray_sys_free(b.p); }
    /* A DLBA page immediately before the DBA page: both codecs share `dlen`,
     * but here it holds whole lengths rather than suffix lengths, so a stale
     * stream would surface in the next page's reconstruction. */
    { pq_buf b = {0}; pq_levels_all(&b, 4);
      int64_t len[] = {1,2,3,4};
      pq_dpb_write(&b, len, 4);
      pb_bytes(&b, "a", 1); pb_bytes(&b, "bb", 2); pb_bytes(&b, "ccc", 3); pb_bytes(&b, "dddd", 4);
      pq_page_v1(&f, &b, 6, 4); ray_sys_free(b.p); }
    { pq_buf b = {0}; pq_levels_all(&b, 4);
      int64_t pre[] = {0,5,0,4}, suf[] = {6,1,5,1};
      pq_dpb_write(&b, pre, 4); pq_dpb_write(&b, suf, 4);
      pb_bytes(&b, "alphaX", 6); pb_bytes(&b, "Y", 1); pb_bytes(&b, "betaZ", 5); pb_bytes(&b, "W", 1);
      pq_page_v1(&f, &b, 7, 4); ray_sys_free(b.p); }
    /* A dictionary data page after the DELTA page: leaving DELTA state for the
     * seeded dictionary ids. */
    { pq_buf b = {0}; pq_levels_all(&b, 4); pb_byte(&b, 1);
      static const uint8_t ids[] = {1,0,1,0}; pq_ids_packed(&b, ids, 4, 1);
      pq_page_v1(&f, &b, 8, 4); ray_sys_free(b.p); }
    { pq_buf b = {0}; pq_levels_all(&b, 2);
      pq_plain_str(&b, "tail1"); pq_plain_str(&b, "tail2");
      pq_page_v1(&f, &b, 0, 2); ray_sys_free(b.p); }
    int64_t size = (int64_t)f.n - dict_off;
    int64_t footer = (int64_t)f.n, rows = 22;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "name", 4);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, data_off);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 5, PB_I32);
          pb_zz(&f, 0); pb_zz(&f, 2); pb_zz(&f, 8); pb_zz(&f, 7); pb_zz(&f, 6);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "name", 4);
          pb_i(&f, &lm, 4, PB_I32, 0);
          pb_i(&f, &lm, 5, PB_I64, rows);
          pb_i(&f, &lm, 6, PB_I64, size);
          pb_i(&f, &lm, 7, PB_I64, size);
          pb_i(&f, &lm, 9, PB_I64, data_off);
          pb_i(&f, &lm, 11, PB_I64, dict_off); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, size); pb_i(&f, &l, 3, PB_I64, rows); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
static test_result_t test_pq_delta_errors(void) {
    pq_buf b = {0};
    /* Truncated header varint. */
    pb_byte(&b, 0x80);
    TEST_ASSERT_TRUE(pq_delta_reject("header", 1, b.p, b.n, 2, -1, NULL, 0, "truncated delta header"));
    b.n = 0;
    /* Truncated block header varint. */
    pq_delta_head(&b, 2); pb_byte(&b, 0x80);
    TEST_ASSERT_TRUE(pq_delta_reject("block", 2, b.p, b.n, 2, -1, NULL, 0, "truncated delta block header"));
    b.n = 0;
    /* Truncated miniblock body. */
    pq_delta_head(&b, 2); pb_zz(&b, 0); pb_byte(&b, 8); pb_byte(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("body", 2, b.p, b.n, 2, -1, NULL, 0, "truncated delta miniblock"));
    b.n = 0;
    /* A width above 64 is outside the format for every physical type. */
    pq_delta_head(&b, 2); pb_zz(&b, 0); pb_byte(&b, 65); pb_byte(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("width", 2, b.p, b.n, 1, -1, NULL, 0, "invalid delta bit width"));
    b.n = 0;
    /* The header count is below the values the rows require. */
    pq_delta_head(&b, 1);
    TEST_ASSERT_TRUE(pq_delta_reject("count", 2, b.p, b.n, 2, -1, NULL, 0, "delta value count exceeds the stream header"));
    b.n = 0;
    /* Trailing body bytes after the last decoded value. */
    pq_delta_head(&b, 2); pb_zz(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0); pb_byte(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("trail", 2, b.p, b.n, 2, -1, NULL, 0, "excess delta values"));
    b.n = 0;
    /* A block size that is not a multiple of 128. */
    pb_var(&b, 100); pb_var(&b, 4); pb_var(&b, 2); pb_zz(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("block-size", 2, b.p, b.n, 2, -1, NULL, 0, "invalid delta block size"));
    b.n = 0;
    /* A miniblock count that divides the block but not into 32-value units. */
    pb_var(&b, 128); pb_var(&b, 8); pb_var(&b, 2); pb_zz(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("minis", 2, b.p, b.n, 2, -1, NULL, 0, "invalid delta block size"));
    b.n = 0;
    /* A truncated miniblock-widths array: the block header's widths are cut. */
    pq_delta_head(&b, 2); pb_zz(&b, 0);
    TEST_ASSERT_TRUE(pq_delta_reject("widths", 2, b.p, b.n, 2, -1, NULL, 0, "truncated delta miniblock widths"));
    b.n = 0;
    /* DELTA on a physical type outside INT32/INT64 is refused at the page gate. */
    pq_delta_head(&b, 2);
    TEST_ASSERT_TRUE(pq_delta_reject("physical", 2, b.p, b.n, 5, -1, NULL, 0, "unsupported value encoding"));
    /* The INT32-range cells moved to parquet/delta_i32_wide: the header's
     * first value and a block's min delta are read as 64-bit values now. */
    /* A v2 page whose declared null count disagrees with the levels. */
    b.n = 0;
    {
        static const uint8_t levels[] = {0x03, 0x02};   /* one group, row 1 present */
        pq_buf s = {0};
        pq_delta_head(&s, 1);
        TEST_ASSERT_TRUE(pq_delta_reject("nulls", 2, s.p, s.n, 1, -1, levels, sizeof(levels), "v2 null count mismatch"));
        ray_sys_free(s.p);
    }
    ray_sys_free(b.p);
    /* DELTA_LENGTH_BYTE_ARRAY / DELTA_BYTE_ARRAY stream defects. */
    {
        pq_buf s = {0};
        pb_byte(&s, 0x80);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-header", 1, s.p, s.n, 6, 6, NULL, 0, "truncated delta header"));
        s.n = 0;
        pq_dpb_head(&s, 2, 0); pb_zz(&s, 1); pb_byte(&s, 8); pb_byte(&s, 0); pb_byte(&s, 0); pb_byte(&s, 0);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-body", 2, s.p, s.n, 6, 6, NULL, 0, "truncated delta miniblock"));
        s.n = 0;
        pq_dpb_head(&s, 2, 0); pb_zz(&s, 0); pb_byte(&s, 65); pb_byte(&s, 0); pb_byte(&s, 0); pb_byte(&s, 0);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-width", 2, s.p, s.n, 6, 6, NULL, 0, "invalid delta bit width"));
        s.n = 0;
        pq_dpb_head(&s, 1, 100);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-length", 1, s.p, s.n, 6, 6, NULL, 0, "delta length exceeds the page"));
        s.n = 0;
        pq_dpb_head(&s, 1, 0); pb_byte(&s, 0x7f);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-trail", 1, s.p, s.n, 6, 6, NULL, 0, "excess delta values"));
        s.n = 0;
        pq_dpb_head(&s, 1, 0);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-count", 2, s.p, s.n, 6, 6, NULL, 0, "delta value count exceeds the stream header"));
        ray_sys_free(s.p);
    }
    {
        pq_buf s = {0};
        pq_dpb_head(&s, 1, 1); pq_dpb_head(&s, 1, 0);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-prefix", 1, s.p, s.n, 6, 7, NULL, 0, "delta prefix exceeds the previous value"));
        s.n = 0;
        pq_dpb_head(&s, 1, 0); pb_byte(&s, 0x80);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-suffix-header", 1, s.p, s.n, 6, 7, NULL, 0, "truncated delta header"));
        s.n = 0;
        pq_dpb_head(&s, 1, 0); pq_dpb_head(&s, 2, 0);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-counts", 2, s.p, s.n, 6, 7, NULL, 0, "invalid delta length count"));
        /* A stream header whose total exceeds the page row count: the
         * load-time dpre/dlen count checks, one case each. */
        s.n = 0;
        pq_delta_head(&s, 2);
        TEST_ASSERT_TRUE(pq_delta_reject("dlba-over", 1, s.p, s.n, 6, 6, NULL, 0, "invalid delta length count"));
        s.n = 0;
        pq_delta_head(&s, 2);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-pre-over", 1, s.p, s.n, 6, 7, NULL, 0, "invalid delta length count"));
        s.n = 0;
        pq_delta_head(&s, 1); pq_delta_head(&s, 2);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-suf-over", 1, s.p, s.n, 6, 7, NULL, 0, "invalid delta length count"));
        s.n = 0;
        pq_dpb_head(&s, 1, 0); pq_dpb_head(&s, 1, 0); pb_byte(&s, 0x7f);
        TEST_ASSERT_TRUE(pq_delta_reject("dba-trail", 1, s.p, s.n, 6, 7, NULL, 0, "excess delta values"));
        ray_sys_free(s.p);
    }
    PASS();
}
static test_result_t test_pq_delta_refusal(void) {
    ray_error_clear();
    ray_parquet_t* r = NULL;
    ray_t* e = ray_parquet_open(DELTA_FIX "unsupported-bss.parquet", NULL, 65536, &r);
    TEST_ASSERT_NULL(e);
    TEST_ASSERT_NOT_NULL(r);
    ray_t* t = ray_parquet_next(r);
    TEST_ASSERT_TRUE(t && RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(ray_err_code(t) && !strcmp(ray_err_code(t), "parquet"));
    const char* msg = ray_error_msg();
    TEST_ASSERT_TRUE(msg && !strncmp(msg, "unsupported value encoding", 26));
    TEST_ASSERT_TRUE(!strstr(msg, "parquet: "));
    ray_error_free(t);
    ray_parquet_close(r);
    PASS();
}

/* The transitions file's values, in file order. */
static bool pq_transitions_check(int64_t batch) {
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-transitions-%d.parquet", (int)getpid());
    if (!pq_write_transitions(path)) return false;
    static const char* want[] = {"alpha","beta","alpha","beta","plain","x","plain","x",
                                 "a","bb","ccc","dddd",
                                 "alphaX","alphaY","betaZ","betaW",
                                 "beta","alpha","beta","alpha","tail1","tail2"};
    ray_parquet_t* r = NULL;
    ray_t* err = ray_parquet_open(path, NULL, batch, &r);
    bool ok = !err;
    if (err) ray_error_free(err);
    int64_t at = 0;
    while (ok) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        if (RAY_IS_ERR(t)) {
            fprintf(stderr, "  transitions read: %s / %s\n", ray_err_code(t), ray_error_msg());
            ray_error_free(t); ok = false; break;
        }
        ray_t* col = ray_table_get_col_idx(t, 0);
        for (int64_t i = 0; ok && i < ray_table_nrows(t); i++, at++) {
            size_t n = 0; const char* p = ray_str_vec_get(col, i, &n);
            if (at >= 22 || n != strlen(want[at]) || (n && memcmp(p, want[at], n))) {
                fprintf(stderr, "  transitions row %lld: %.*s want %s\n", (long long)at,
                        (int)n, p ? p : "", at < 22 ? want[at] : "?");
                ok = false;
            }
        }
        ray_release(t);
    }
    if (ok && at != 22) { fprintf(stderr, "  transitions rows %lld/22\n", (long long)at); ok = false; }
    if (r) ray_parquet_close(r);
    unlink(path);
    return ok;
}
static test_result_t test_pq_delta_transitions(void) {
    int64_t batches[] = {1, 3, 5, 14, 65536};
    for (size_t i = 0; i < sizeof(batches)/sizeof(batches[0]); i++)
        TEST_ASSERT_TRUE(pq_transitions_check(batches[i]));
    PASS();
}
/* The batch path owns its strings: a retained batch survives the next read
 * and the reader close (section 3.3).  The long-prefix family's values are
 * above the 12-byte STR inline limit, so its retained batch is pool-backed. */
static bool pq_keep_value(const char* fixture, int64_t row, const char* p, size_t len) {
    if (!strcmp(fixture, "dba-prefix-long.parquet")) {
        char tail[16]; int tn = snprintf(tail, sizeof(tail), "%04d", (int)row);
        if (len != 65540 || memcmp(p+65536, tail, (size_t)tn)) return false;
        for (size_t i = 0; i < 65536; i++) if (p[i] != 'P') return false;
        return true;
    }
    char want[32]; int wn = snprintf(want, sizeof(want), "track_%03d", (int)(row % 500));
    return (int)len == wn && !memcmp(p, want, len);
}
static bool pq_delta_keep_batch(const char* fixture, int64_t batch) {
    char path[220];
    snprintf(path, sizeof(path), "%s%s", DELTA_FIX, fixture);
    ray_parquet_t* r = NULL;
    ray_error_clear();
    ray_t* err = ray_parquet_open(path, NULL, batch, &r);
    if (err || !r) { if (err) ray_error_free(err); return false; }
    ray_t* kept = ray_parquet_next(r);
    bool ok = kept && !RAY_IS_ERR(kept);
    if (ok) {
        ray_t* next = ray_parquet_next(r);
        if (next && RAY_IS_ERR(next)) { ray_error_free(next); ok = false; }
        else if (next) ray_release(next);
    }
    ray_parquet_close(r);
    if (ok) {
        ray_t* col = ray_table_get_col_idx(kept, 0);
        for (int64_t i = 0; ok && i < ray_table_nrows(kept); i++) {
            size_t len = 0; const char* p = ray_str_vec_get(col, i, &len);
            if (!pq_keep_value(fixture, i, p, len)) {
                fprintf(stderr, "  delta lifetime %s row %lld: bad value\n",
                        fixture, (long long)i);
                ok = false;
            }
        }
    }
    if (kept) ray_release(kept);
    return ok;
}
static test_result_t test_pq_delta_strings(void) {
    static const char* fixtures[] = {
        "dlba-v1.parquet", "dlba-v2page.parquet", "dba-v1.parquet",
        "dba-v2page.parquet", "dba-nulls-v2.parquet", "dba-empty.parquet",
        "dba-prefix-long.parquet",
    };
    int64_t batches[] = {3, 4096, 65536};
    for (size_t i = 0; i < sizeof(fixtures)/sizeof(fixtures[0]); i++)
        for (size_t b = 0; b < sizeof(batches)/sizeof(batches[0]); b++)
            TEST_ASSERT_TRUE(pq_delta_check(fixtures[i], RAY_STR, batches[b]));
    TEST_ASSERT_TRUE(pq_delta_check("dba-v1.parquet", RAY_STR, 1));
    TEST_ASSERT_TRUE(pq_delta_check("dba-nulls-v2.parquet", RAY_STR, 7));
    /* Strict mode refuses the first empty BYTE_ARRAY value (PQ_PUT_FAIL). */
    ray_error_clear();
    ray_t* opts = pq_strict_options();
    TEST_ASSERT_NOT_NULL(opts);
    ray_t* se = ray_parquet_read(DELTA_FIX "dba-empty.parquet", opts);
    ray_release(opts);
    TEST_ASSERT_TRUE(se && RAY_IS_ERR(se));
    TEST_ASSERT_TRUE(ray_err_code(se) && !strcmp(ray_err_code(se), "parquet"));
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(), "value conversion or allocation failed"));
    ray_error_free(se);
    /* The returned strings stay valid after the next read and after close. */
    TEST_ASSERT_TRUE(pq_delta_keep_batch("dlba-v1.parquet", 1000));
    TEST_ASSERT_TRUE(pq_delta_keep_batch("dba-v1.parquet", 1000));
    TEST_ASSERT_TRUE(pq_delta_keep_batch("dba-prefix-long.parquet", 64));
#if defined(DEBUG)
    /* The page-local lengths walk is interruptible at its 4,096-value cadence:
     * the third checkpoint stops a 10,000-value DBA page at 8,192 lengths
     * (the trimmed dlba pair is 1,000 values, below the cadence). */
    ray_clear_interrupt();
    ray_parquet_t* cr = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(DELTA_FIX "dba-v1.parquet", NULL, 65536, &cr));
    ray_parquet_test_delta_interrupt_after(3);
    ray_t* ct = ray_parquet_next(cr);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(ct && RAY_IS_ERR(ct));
    TEST_ASSERT_TRUE(ray_err_code(ct) && !strcmp(ray_err_code(ct), "cancel"));
    TEST_ASSERT_TRUE(ray_parquet_test_delta_values() > 4096 &&
                     ray_parquet_test_delta_values() <= 8192);
    ray_error_free(ct);
    ray_parquet_close(cr);
#endif
    PASS();
}
/* The symbol import's decision for a DELTA string column: DELTA_BYTE_ARRAY is
 * grouped regardless of the forced mode; DELTA_LENGTH_BYTE_ARRAY takes either. */
static test_result_t test_pq_delta_symbol_import(void) {
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    struct { const char* fix; const char* mode; int enc; int grouped; int64_t rows; } runs[] = {
        {"dba-v1.parquet","direct",7,1,10000},
        {"dba-v1.parquet","grouped",7,1,10000},
        {"dba-prefix-long.parquet","grouped",7,1,512},
        {"dlba-v1.parquet","direct",6,0,1000},
        {"dlba-v1.parquet","grouped",6,1,1000},
    };
    const char* names[] = {"name"};
    for (size_t i = 0; i < sizeof(runs)/sizeof(runs[0]); i++) {
        char src[220], dir[200], domain[220];
        snprintf(src, sizeof(src), "%s%s", DELTA_FIX, runs[i].fix);
        snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-dsym-%d-%zu", (int)getpid(), i);
        snprintf(domain, sizeof(domain), "%s/.sym", dir);
        pq_set_symmode(runs[i].mode);
        ray_t* res = pq_splayed(src, dir, types);
        pq_set_symmode(NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, runs[i].rows);
        ray_release(res);
#if defined(DEBUG)
        int64_t m = -1, e = -1, g = -1;
        ray_parquet_test_import_seam(0, &m, &e, &g);
        TEST_ASSERT_EQ_I(e, runs[i].enc);
        TEST_ASSERT_EQ_I(g, runs[i].grouped);
        TEST_ASSERT_EQ_I(m, runs[i].grouped ? 2 : 1);
#endif
        ray_t* tbl = ray_read_splayed(dir, domain);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
        TEST_ASSERT_EQ_I(ray_table_nrows(tbl), runs[i].rows);
        ray_t* col = ray_table_get_col_idx(tbl, 0);
        TEST_ASSERT_EQ_I(col->type, RAY_SYM);
        int64_t spots[] = {0, runs[i].rows/2, runs[i].rows-1};
        for (int k = 0; k < 3; k++) {
            int64_t row = spots[k];
            ray_t* atom = ray_sym_vec_cell(col, row);
            TEST_ASSERT_NOT_NULL(atom);
            const char* text = ray_str_ptr(atom); size_t len = ray_str_len(atom);
            if (runs[i].enc == 7 && runs[i].rows == 512) {
                char tail[16]; int tn = snprintf(tail, sizeof(tail), "%04d", (int)row);
                TEST_ASSERT_EQ_I(len, 65540);
                TEST_ASSERT_TRUE(!memcmp(text, "PPPP", 4) && !memcmp(text+65532, "PPPP", 4));
                TEST_ASSERT_TRUE(!memcmp(text+65536, tail, (size_t)tn));
            } else {
                char want[32]; int wn = snprintf(want, sizeof(want), "track_%03d", (int)(row % 500));
                TEST_ASSERT_EQ_I(len, (size_t)wn);
                TEST_ASSERT_TRUE(!memcmp(text, want, (size_t)wn));
            }
        }
        ray_release(tbl);
        pq_remove_native(dir, names, 1);
    }
    ray_release(types);
    PASS();
}
/* A DELTA_BYTE_ARRAY page of `rows` values of `value_len` bytes; row 0 carries
 * the whole value and each later row either repeats it exactly (prefix = the
 * whole previous value, no suffix) or extends the value's leading bytes with a
 * four-digit suffix, so every row is a distinct value.  The footer lists only
 * PLAIN, so the import decision cannot see the encoding and the column takes
 * the direct path; the page's reconstructed total is rows x value_len. */
static bool pq_dba_synth(const char* path, int64_t rows, int64_t value_len, bool repeat) {
    if (rows < 1 || value_len < 4) return false;
    pq_buf s = {0};
    int64_t* pre = ray_alloc_raw((size_t)rows*sizeof(*pre));
    int64_t* suf = ray_alloc_raw((size_t)rows*sizeof(*suf));
    if (!pre || !suf) { ray_free_raw(pre); ray_free_raw(suf); return false; }
    pre[0] = 0; suf[0] = value_len;
    for (int64_t i = 1; i < rows; i++) {
        pre[i] = repeat ? value_len : value_len-4; suf[i] = repeat ? 0 : 4;
    }
    pq_dpb_write(&s, pre, (int)rows);
    pq_dpb_write(&s, suf, (int)rows);
    for (int64_t i = 0; i < value_len; i++) pb_byte(&s, 'P');
    if (!repeat) {
        char tail[8];
        for (int64_t i = 1; i < rows; i++) {
            int tn = snprintf(tail, sizeof(tail), "%04d", (int)(i % 10000));
            pb_bytes(&s, tail, (size_t)tn);
        }
    }
    bool ok = pq_delta_synth_enc(path, 6, 7, s.p, s.n, rows);
    ray_sys_free(s.p); ray_free_raw(pre); ray_free_raw(suf);
    return ok;
}
#define PQ_DBA_PAGE_CAP "delta byte array page expands past the 64 MiB page limit"
/* One symbol import of `src` in a forced mode; the refusal must carry `want`. */
static bool pq_dba_import_refused(const char* src, const char* mode, const char* want) {
    char dir[160], partial[200];
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-dba-page-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    pq_set_symmode(mode);
    ray_t* res = pq_splayed(src, dir, types);
    pq_set_symmode(NULL);
    bool ok = res && RAY_IS_ERR(res) &&
              ray_err_code(res) && !strcmp(ray_err_code(res), "parquet") &&
              ray_error_msg() && strstr(ray_error_msg(), want) != NULL;
    if (!ok && res) fprintf(stderr, "  dba import %s: %s / %s\n", mode,
                            ray_err_code(res) ? ray_err_code(res) : "(no code)",
                            ray_error_msg() ? ray_error_msg() : "(no message)");
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    pq_rm_rf(dir); pq_rm_rf(partial);
    ray_release(types);
    return ok;
}
/* The DELTA_BYTE_ARRAY page cap: a page whose prefix expansion would rebuild
 * past the 64 MiB page bound is refused, on .parquet.read and on both symbol
 * import paths, before the expansion is allocated.  A page that reconstructs
 * exactly 64 MiB still reads. */
static test_result_t test_pq_delta_dba_page_cap(void) {
    char big[160], edge[160];
    snprintf(big, sizeof(big), "/tmp/rayforce-pq-pagecap-%d.parquet", (int)getpid());
    snprintf(edge, sizeof(edge), "/tmp/rayforce-pq-pageedge-%d.parquet", (int)getpid());
    /* 3,000 rows of 1 MiB: ~3 GiB reconstructed from a ~1 MiB page. */
    TEST_ASSERT_TRUE(pq_dba_synth(big, 3000, INT64_C(1)<<20, true));
    ray_t* t = ray_parquet_read(big, NULL);
    TEST_ASSERT_TRUE(t && RAY_IS_ERR(t));
    TEST_ASSERT_TRUE(ray_err_code(t) && !strcmp(ray_err_code(t), "parquet"));
    if (t && RAY_IS_ERR(t) && ray_error_msg())
        TEST_ASSERT_TRUE(strstr(ray_error_msg(), PQ_DBA_PAGE_CAP) != NULL);
    if (t) { if (RAY_IS_ERR(t)) ray_error_free(t); else ray_release(t); }
    TEST_ASSERT_TRUE(pq_dba_import_refused(big, "direct", PQ_DBA_PAGE_CAP));
    TEST_ASSERT_TRUE(pq_dba_import_refused(big, "grouped", PQ_DBA_PAGE_CAP));
    unlink(big);
    /* 64 rows of 1 MiB reconstruct exactly the bound: the read succeeds. */
    TEST_ASSERT_TRUE(pq_dba_synth(edge, 64, INT64_C(1)<<20, true));
    t = ray_parquet_read(edge, NULL);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 64);
    {
        ray_t* col = ray_table_get_col_idx(t, 0);
        TEST_ASSERT_EQ_I(col->type, RAY_STR);
        const char* pool = col->str_pool ? (const char*)ray_data(col->str_pool) : NULL;
        const ray_str_t* elems = (const ray_str_t*)ray_data(col);
        for (int64_t row = 0; row < 64; row++) {
            const ray_str_t* e = &elems[row];
            TEST_ASSERT_EQ_I((int64_t)e->len, INT64_C(1)<<20);
            const char* p = ray_str_t_ptr(e, pool);
            TEST_ASSERT_TRUE(!memcmp(p, "PPPP", 4));
            TEST_ASSERT_TRUE(!memcmp(p + e->len - 4, "PPPP", 4));
        }
    }
    ray_release(t);
    unlink(edge);
    PASS();
}
/* The direct symbol path reuses the previous value's arena copy when the page
 * repeats the value (prefix = the previous length, no suffix).  One distinct
 * 1 MiB-scale value repeated across a page stays inside a small memory budget
 * that the per-value copy would exceed. */
static test_result_t test_pq_delta_symbol_repeat(void) {
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-repeat-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-repeat-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_dba_synth(src, 512, 65540, true));
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    ray_heap_set_anon_watermark(64 << 20);
    ray_t* res = pq_splayed(src, dir, types);
    ray_heap_set_anon_watermark(0);
    bool loaded = res && !RAY_IS_ERR(res);
    if (!loaded && res && RAY_IS_ERR(res))
        fprintf(stderr, "  repeat import: %s: %s\n", ray_err_code(res), ray_error_msg());
    if (res && RAY_IS_ERR(res)) ray_error_free(res);
    TEST_ASSERT_TRUE(loaded);
    TEST_ASSERT_EQ_I(res->i64, 512);
    ray_release(res);
    /* The 512 rows intern to one symbol holding the repeated value. */
    char domain[220]; snprintf(domain, sizeof(domain), "%s/.sym", dir);
    ray_t* tbl = ray_read_splayed(dir, domain);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_table_nrows(tbl), 512);
    ray_t* col = ray_table_get_col_idx(tbl, 0);
    for (int64_t row = 0; row < 512; row += 255) {
        ray_t* atom = ray_sym_vec_cell(col, row);
        TEST_ASSERT_NOT_NULL(atom);
        TEST_ASSERT_EQ_I((int64_t)ray_str_len(atom), 65540);
        const char* text = ray_str_ptr(atom);
        TEST_ASSERT_TRUE(!memcmp(text, "PPPP", 4) && !memcmp(text + 65532, "PPPP", 4));
    }
    ray_release(tbl);
    pq_rm_rf(dir); pq_rm_rf(partial);
    unlink(src);
    ray_release(types);
    PASS();
}
/* The collection arena is bounded by the memory budget the engine was given
 * (-m; here the heap watermark): 512 distinct 65,540-byte values are ~32 MiB,
 * and a 64 MiB budget allows the arena a sixteenth of it, so the import
 * refuses the expansion instead of committing up to the 4 GiB pool ceiling.
 * The page's reconstruction (33.5 MiB) stays under the page cap, so this path
 * is the arena's own bound. Every value is distinct, so a repeated offset
 * cannot stand in for the copy.  The unconstrained read of a long-prefix page
 * is dba-prefix-long's. */
static test_result_t test_pq_delta_arena_bound(void) {
    char src[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-arena-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-arena-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    TEST_ASSERT_TRUE(pq_dba_synth(src, 512, 65540, false));
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    ray_heap_set_anon_watermark(64 << 20);
    ray_t* res = pq_splayed(src, dir, types);
    ray_heap_set_anon_watermark(0);
    bool refused = res && RAY_IS_ERR(res) &&
                   ray_err_code(res) && !strcmp(ray_err_code(res), "parquet") &&
                   ray_error_msg() &&
                   strstr(ray_error_msg(), "delta byte array expansion exceeds the memory budget");
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    /* A failed import stages into <destination>.parquet-partial and
     * removes it (#1298): nothing is left behind. */
    bool left = access(partial, F_OK) == 0;
    pq_rm_rf(dir);
    pq_rm_rf(partial);
    unlink(src);
    ray_release(types);
    TEST_ASSERT_TRUE(refused);
    TEST_ASSERT_FALSE(left);
    PASS();
}
/* The arena floor: a budget below 16 bytes divides to 0, which must not read as
 * "unset" and restore the 4 GiB pool ceiling. The floor is 1 MiB, so a 15-byte
 * budget still refuses a ~32 MiB expansion and still admits the half-megabyte
 * one. */
static test_result_t test_pq_delta_arena_floor(void) {
    char src[160], small[160], dir[160], partial[200];
    snprintf(src, sizeof(src), "/tmp/rayforce-pq-floor-%d.parquet", (int)getpid());
    snprintf(small, sizeof(small), "/tmp/rayforce-pq-floor-small-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-floor-%d", (int)getpid());
    snprintf(partial, sizeof(partial), "%s.parquet-partial", dir);
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    TEST_ASSERT_TRUE(pq_dba_synth(src, 512, 65540, false));
    ray_heap_set_anon_watermark(15);
    ray_t* res = pq_splayed(src, dir, types);
    ray_heap_set_anon_watermark(0);
    bool refused = res && RAY_IS_ERR(res) &&
                   ray_err_code(res) && !strcmp(ray_err_code(res), "parquet") &&
                   ray_error_msg() &&
                   strstr(ray_error_msg(), "delta byte array expansion exceeds the memory budget");
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    bool left = access(partial, F_OK) == 0;   /* nothing left (#1298) */
    pq_rm_rf(dir);
    pq_rm_rf(partial);
    TEST_ASSERT_TRUE(refused);
    TEST_ASSERT_FALSE(left);
    TEST_ASSERT_TRUE(pq_dba_synth(small, 8, 65540, false));
    ray_heap_set_anon_watermark(15);
    res = pq_splayed(small, dir, types);
    ray_heap_set_anon_watermark(0);
    bool loaded = res && !RAY_IS_ERR(res);
    if (!loaded && res && RAY_IS_ERR(res))
        fprintf(stderr, "  floor load: %s: %s\n", ray_err_code(res), ray_error_msg());
    if (res) { if (RAY_IS_ERR(res)) ray_error_free(res); else ray_release(res); }
    pq_rm_rf(dir);
    pq_rm_rf(partial);
    unlink(src); unlink(small);
    ray_release(types);
    TEST_ASSERT_TRUE(loaded);
    PASS();
}
/* A two-column file of ten 1,000-row v1 data pages per chunk: `id` INT64
 * DELTA_BINARY_PACKED (with a ColumnIndex/OffsetIndex so a range excludes
 * whole pages) and `name` BYTE_ARRAY DELTA_BYTE_ARRAY on a 700-row page grid.
 * A range read skips pages without decoding, then decodes intermediate pages,
 * so both codecs' page state resets across the skipped pages; the off-grid
 * `name` pages make pq_discard drop a PARTIAL page, advancing DBA history.
 * Each name page starts a chain and every later value reuses a nonzero
 * prefix of the previous one, so a decoder that loses the chain across that
 * partial discard yields wrong text (or a prefix error). */

/* Row i's value in that chain: the previous value's first k bytes plus a
 * four-digit suffix, with k a function of i.  `page_first` resets the chain
 * (its value has prefix 0).  Writes through val and returns the new length;
 * `pre` and `suf` are what the DELTA streams record. */
static int pq_skip_step(int64_t i, int64_t page_first, char* val, size_t prev_len,
                        int64_t* pre, int64_t* suf) {
    int k = i == page_first ? 0 : 6 + (int)(i % 9);
    if ((size_t)k > prev_len) k = (int)prev_len;
    char suffix[8];
    int sl = snprintf(suffix, sizeof(suffix), "%04d", (int)(i % 10000));
    memcpy(val + k, suffix, (size_t)sl);
    *pre = k; *suf = sl;
    return k + sl;
}
/* The value a correct reader returns for row `row` of that chain. */
static bool pq_skip_row_value(int64_t row, char* out, size_t cap, size_t* out_len) {
    int64_t first = row - row % 700;   /* the fixture's name page grid */
    char val[32]; size_t len = 0;
    for (int64_t i = first; i <= row; i++) {
        int64_t k, sl;
        len = (size_t)pq_skip_step(i, first, val, len, &k, &sl);
    }
    if (len + 1 > cap) return false;
    memcpy(out, val, len); out[len] = 0; *out_len = len;
    return true;
}
static bool pq_write_skip(const char* path) {
    enum { PAGES = 10, ROWS = 1000, TOTAL = PAGES*ROWS };
    int64_t page_off[PAGES], page_sz[PAGES];
    pq_buf f = {0}; pb_bytes(&f, "PAR1", 4);
    int64_t id_off = (int64_t)f.n;
    for (int p = 0; p < PAGES; p++) {
        int64_t v[ROWS];
        for (int i = 0; i < ROWS; i++) v[i] = p*ROWS+i;
        pq_buf body = {0}; pq_dpb_write(&body, v, ROWS);
        page_off[p] = (int64_t)f.n; pq_page_v1(&f, &body, 5, ROWS);
        page_sz[p] = (int64_t)f.n - page_off[p];
        ray_sys_free(body.p);
    }
    int64_t id_size = (int64_t)f.n - id_off;
    int64_t name_off = (int64_t)f.n;
    /* 700-row pages, deliberately not the id column's 1,000: an interval on
     * the id grid then discards a PARTIAL byte-array page, so pq_discard
     * decodes and drops part of a page and the DBA history still advances. */
    for (int64_t first = 0; first < TOTAL; ) {
        int64_t n = TOTAL-first < 700 ? TOTAL-first : 700;
        int64_t pre[700], suf[700];
        pq_buf body = {0};
        char val[32]; size_t len = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t k, sl;
            len = (size_t)pq_skip_step(first+i, first, val, len, &k, &sl);
            pre[i] = k; suf[i] = sl;
        }
        pq_dpb_write(&body, pre, (int)n); pq_dpb_write(&body, suf, (int)n);
        len = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t k, sl;
            len = (size_t)pq_skip_step(first+i, first, val, len, &k, &sl);
            pb_bytes(&body, val+k, (size_t)sl);
        }
        pq_page_v1(&f, &body, 7, n);
        ray_sys_free(body.p);
        first += n;
    }
    int64_t name_size = (int64_t)f.n - name_off;
    int64_t oi_off = (int64_t)f.n;
    { pq_buf oi = {0}; int last = 0;
      pb_field(&oi, &last, 1, PB_LIST); pb_list(&oi, PAGES, PB_STRUCT);
      for (int p = 0; p < PAGES; p++) {
          int l = 0; pb_i(&oi, &l, 1, PB_I64, page_off[p]);
          pb_i(&oi, &l, 2, PB_I32, page_sz[p]);
          pb_i(&oi, &l, 3, PB_I64, p*ROWS); pb_byte(&oi, 0);
      }
      pb_byte(&oi, 0);
      pb_bytes(&f, oi.p, oi.n); ray_sys_free(oi.p); }
    int64_t oi_len = (int64_t)f.n - oi_off;
    int64_t ci_off = (int64_t)f.n;
    { pq_buf ci = {0}; int last = 0;
      pb_field(&ci, &last, 1, PB_LIST); pb_list(&ci, PAGES, 1);
      for (int p = 0; p < PAGES; p++) pb_byte(&ci, 2);   /* compact bool false */
      pb_field(&ci, &last, 2, PB_LIST); pb_list(&ci, PAGES, PB_BIN);
      for (int p = 0; p < PAGES; p++) { int64_t mn = p*ROWS; pb_bin(&ci, (const char*)&mn, 8); }
      pb_field(&ci, &last, 3, PB_LIST); pb_list(&ci, PAGES, PB_BIN);
      for (int p = 0; p < PAGES; p++) { int64_t mx = p*ROWS+ROWS-1; pb_bin(&ci, (const char*)&mx, 8); }
      pb_i(&ci, &last, 4, PB_I32, 1);
      pb_byte(&ci, 0);
      pb_bytes(&f, ci.p, ci.n); ray_sys_free(ci.p); }
    int64_t ci_len = (int64_t)f.n - ci_off;
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 3, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 2); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 2); pb_i(&f, &l, 3, PB_I32, 0);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "id", 2); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 0);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "name", 4);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, TOTAL);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 2, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, id_off);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 2);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 1, PB_I32); pb_zz(&f, 5);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "id", 2);
          pb_i(&f, &lm, 4, PB_I32, 0); pb_i(&f, &lm, 5, PB_I64, TOTAL);
          pb_i(&f, &lm, 6, PB_I64, id_size); pb_i(&f, &lm, 7, PB_I64, id_size);
          pb_i(&f, &lm, 9, PB_I64, id_off); pb_byte(&f, 0); }
        pb_i(&f, &lc, 4, PB_I64, oi_off); pb_i(&f, &lc, 5, PB_I32, oi_len);
        pb_i(&f, &lc, 6, PB_I64, ci_off); pb_i(&f, &lc, 7, PB_I32, ci_len);
        pb_byte(&f, 0); }
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, name_off);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 1, PB_I32); pb_zz(&f, 7);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "name", 4);
          pb_i(&f, &lm, 4, PB_I32, 0); pb_i(&f, &lm, 5, PB_I64, TOTAL);
          pb_i(&f, &lm, 6, PB_I64, name_size); pb_i(&f, &lm, 7, PB_I64, name_size);
          pb_i(&f, &lm, 9, PB_I64, name_off); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, id_size+name_size); pb_i(&f, &l, 3, PB_I64, TOTAL); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
static test_result_t test_pq_delta_skip(void) {
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-dskip-%d.parquet", (int)getpid());
    TEST_ASSERT_TRUE(pq_write_skip(path));
    int64_t id = ray_sym_intern("id",2);
    ray_parquet_t* r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path, NULL, 65536, &r));
    TEST_ASSERT_NULL(ray_parquet_range(r, id, 2500, 3499));
    int64_t count = 0;
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        ray_t* idc = ray_table_get_col_idx(t, 0);
        ray_t* nmc = ray_table_get_col_idx(t, 1);
        for (int64_t i = 0; i < ray_table_nrows(t); i++, count++) {
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(idc))[i], 2500+count);
            char want[32]; size_t wn = 0;
            TEST_ASSERT_TRUE(pq_skip_row_value(2500+count, want, sizeof(want), &wn));
            size_t len = 0; const char* s = ray_str_vec_get(nmc, i, &len);
            TEST_ASSERT_EQ_I(len, wn);
            TEST_ASSERT_TRUE(!memcmp(s, want, wn));
        }
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(count, 1000);
    TEST_ASSERT_TRUE(ray_parquet_pages_skipped(r) >= 8);
    TEST_ASSERT_EQ_I(ray_parquet_groups_skipped(r), 0);
    ray_parquet_close(r);
    /* A whole-file read proves the per-page DELTA reset after the skips. */
    r = NULL;
    TEST_ASSERT_NULL(ray_parquet_open(path, NULL, 777, &r));
    count = 0;
    for (;;) {
        ray_t* t = ray_parquet_next(r);
        if (!t) break;
        TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        ray_t* idc = ray_table_get_col_idx(t, 0);
        ray_t* nmc = ray_table_get_col_idx(t, 1);
        for (int64_t i = 0; i < ray_table_nrows(t); i++, count++) {
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(idc))[i], count);
            char want[32]; size_t wn = 0;
            TEST_ASSERT_TRUE(pq_skip_row_value(count, want, sizeof(want), &wn));
            size_t len = 0; const char* s = ray_str_vec_get(nmc, i, &len);
            TEST_ASSERT_EQ_I(len, wn);
            TEST_ASSERT_TRUE(!memcmp(s, want, wn));
        }
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(count, 10000);
    ray_parquet_close(r);
    unlink(path);
    PASS();
}
/* A 2,000-value DELTA_BYTE_ARRAY page whose values share a 40,960-byte
 * prefix plus a ten-byte suffix: one collected batch reconstructs 81,940,000
 * bytes from a ~90 KB encoded page (prefix expansion).  A valid page per the
 * format (2,000 rows, length 40,970); the native SYM scan must not refuse it at
 * the 64 MiB page bound. */
static bool pq_write_bigprefix(const char* path, int64_t rows, int64_t P) {
    pq_buf f = {0}; pb_bytes(&f, "PAR1", 4);
    int64_t data_off = (int64_t)f.n;
    pq_buf b = {0};
    pq_levels_all(&b, rows);
    int64_t* pre = (int64_t*)ray_sys_alloc((size_t)rows*sizeof(int64_t));
    int64_t* suf = (int64_t*)ray_sys_alloc((size_t)rows*sizeof(int64_t));
    char* val = (char*)ray_sys_alloc((size_t)(P+10));
    bool ok = pre && suf && val;
    if (ok) {
        for (int64_t i = 0; i < rows; i++) { pre[i] = i ? P : 0; suf[i] = i ? 10 : P+10; }
        pq_dpb_write(&b, pre, (int)rows);
        pq_dpb_write(&b, suf, (int)rows);
        memset(val, 'P', (size_t)P);
        for (int64_t i = 0; i < rows; i++) {
            char tail[24]; snprintf(tail, sizeof(tail), "%010lld", (long long)i);
            memcpy(val+P, tail, 10);
            if (i == 0) pb_bytes(&b, val, (size_t)(P+10));
            else pb_bytes(&b, val+P, 10);
        }
        pq_page_v1(&f, &b, 7, rows);
    }
    ray_sys_free(val); ray_sys_free(pre); ray_sys_free(suf); ray_sys_free(b.p);
    if (!ok) { ray_sys_free(f.p); return false; }
    int64_t size = (int64_t)f.n - data_off;
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "name", 4);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, data_off);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 7);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "name", 4);
          pb_i(&f, &lm, 4, PB_I32, 0);
          pb_i(&f, &lm, 5, PB_I64, rows);
          pb_i(&f, &lm, 6, PB_I64, size);
          pb_i(&f, &lm, 7, PB_I64, size);
          pb_i(&f, &lm, 9, PB_I64, data_off); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, size); pb_i(&f, &l, 3, PB_I64, rows); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
/* Every byte of every value, against the writer's own composition: a 'P'
 * prefix of P bytes plus the ten-digit zero-padded row index.  Comparing a
 * head and tail window leaves the middle unread; this compares it all. */
static bool pq_bigprefix_values(ray_t* t, int64_t rows, int64_t P) {
    ray_t* col = ray_table_get_col_idx(t, 0);
    char* want = (char*)ray_sys_alloc((size_t)(P+10));
    if (!want) return false;
    memset(want, 'P', (size_t)P);
    int64_t bad = 0;
    for (int64_t i = 0; i < rows; i++) {
        size_t len = 0; const char* p = NULL; ray_t* atom = NULL;
        if (col->type == RAY_SYM) {
            atom = ray_sym_vec_cell(col, i);
            if (atom) { p = ray_str_ptr(atom); len = ray_str_len(atom); }
        } else p = ray_str_vec_get(col, i, &len);
        char tail[24]; int tn = snprintf(tail, sizeof(tail), "%010lld", (long long)i);
        memcpy(want+P, tail, (size_t)tn);
        if (!p || len != (size_t)(P+10) || memcmp(p, want, (size_t)(P+10))) bad++;
        if (atom) ray_release(atom);
    }
    ray_sys_free(want);
    if (bad) fprintf(stderr, "  delta bigprefix: %lld bad values\n", (long long)bad);
    return bad == 0;
}
static test_result_t test_pq_delta_bigprefix(void) {
    char path[160];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-dbig-%d.parquet", (int)getpid());
    /* 1,000 rows of 40,970 bytes rebuild to ~39 MiB, inside the page bound. */
    const int64_t rows = 1000, P = 40960;
    TEST_ASSERT_TRUE(pq_write_bigprefix(path, rows, P));
    ray_error_clear();
    /* The plain batch read fills its pool: the control. */
    ray_t* plain = ray_parquet_read(path, NULL);
    TEST_ASSERT_FALSE(RAY_IS_ERR(plain));
    TEST_ASSERT_EQ_I(ray_table_nrows(plain), rows);
    TEST_ASSERT_TRUE(pq_bigprefix_values(plain, rows, P));
    ray_release(plain);
    /* The failing path: the typed native SYM scan. Its collection arena must
     * admit the prefix-expanded batch. */
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM, &sym, 1);
    int64_t key = ray_sym_intern("types",5);
    ray_t* vals = ray_list_new(1);
    TEST_ASSERT_NOT_NULL(vals);
    ((ray_t**)ray_data(vals))[0] = types; vals->len = 1;
    ray_t* opts = ray_dict_new(ray_vec_from_raw(RAY_SYM, &key, 1), vals);
    TEST_ASSERT_NOT_NULL(opts);
    ray_t* scan = ray_parquet_read(path, opts);
    ray_release(opts);
    TEST_ASSERT_FALSE(RAY_IS_ERR(scan));
    TEST_ASSERT_EQ_I(ray_table_nrows(scan), rows);
    TEST_ASSERT_TRUE(pq_bigprefix_values(scan, rows, P));
    ray_release(scan);
    unlink(path);
    PASS();
}
/* A two-column file for the import decision: `dba` is DELTA_BYTE_ARRAY
 * (shared prefix plus a four-digit suffix, values of 18 bytes) and `dict` is
 * RLE_DICTIONARY over 200 entries.  The DELTA column must go grouped; the
 * dictionary column's metadata bound holds, so it keeps the direct path and
 * its dictionary is seeded.  Both columns are optional, one v1 page each. */
static bool pq_write_mixed(const char* path) {
    enum { ROWS = 4000, ENTRIES = 200, WIDTH = 8 };
    pq_buf f = {0}; pb_bytes(&f, "PAR1", 4);
    int64_t dba_off = (int64_t)f.n;
    { pq_buf b = {0}; pq_levels_all(&b, ROWS);
      int64_t pre[ROWS], suf[ROWS];
      for (int64_t i = 0; i < ROWS; i++) {
          if (i == 0) { pre[i] = 0; suf[i] = 18; }
          else { pre[i] = 14; suf[i] = 4; }
      }
      pq_dpb_write(&b, pre, ROWS); pq_dpb_write(&b, suf, ROWS);
      char val[32];
      for (int64_t i = 0; i < ROWS; i++) {
          int n = snprintf(val, sizeof(val), "shared-prefix-%04d", (int)(i % 10000));
          if (i == 0) pb_bytes(&b, val, (size_t)n);
          else pb_bytes(&b, val+14, 4);
      }
      pq_page_v1(&f, &b, 7, ROWS); ray_sys_free(b.p); }
    int64_t dba_size = (int64_t)f.n - dba_off;
    int64_t dict_off = (int64_t)f.n;
    { pq_buf d = {0};
      for (int i = 0; i < ENTRIES; i++) {
          char s[16]; snprintf(s, sizeof(s), "dict-%03d", i);
          pq_plain_str(&d, s);
      }
      pq_page_dict(&f, &d, ENTRIES); ray_sys_free(d.p); }
    int64_t data_off = (int64_t)f.n;
    { pq_buf b = {0}; pq_levels_all(&b, ROWS); pb_byte(&b, WIDTH);
      uint8_t* ids = (uint8_t*)ray_sys_alloc(ROWS);
      bool ok = ids != NULL;
      for (int64_t i = 0; ok && i < ROWS; i++) ids[i] = (uint8_t)(i % ENTRIES);
      /* pq_ids_packed packs one run of at most 512 values (its stack array):
       * successive bit-packed runs are legal in one hybrid stream. */
      for (int64_t at = 0; ok && at < ROWS; at += 512) {
          int cnt = ROWS-at < 512 ? (int)(ROWS-at) : 512;
          pq_ids_packed(&b, ids+at, cnt, WIDTH);
      }
      ray_sys_free(ids);
      pq_page_v1(&f, &b, 8, ROWS); ray_sys_free(b.p);
      if (!ok) { ray_sys_free(f.p); return false; } }
    int64_t data_size = (int64_t)f.n - data_off;
    int64_t dict_size = data_off - dict_off;
    int64_t chunk_size = data_size + dict_size;
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 3, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 2); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "dba", 3);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "dict", 4);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, ROWS);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, 1, PB_STRUCT);
    { int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 2, PB_STRUCT);
      { int lc = 0; pb_i(&f, &lc, 2, PB_I64, dba_off); pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 7);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "dba", 3);
          pb_i(&f, &lm, 4, PB_I32, 0); pb_i(&f, &lm, 5, PB_I64, ROWS);
          pb_i(&f, &lm, 6, PB_I64, dba_size); pb_i(&f, &lm, 7, PB_I64, dba_size);
          pb_i(&f, &lm, 9, PB_I64, dba_off);
          /* encoding_stats: a DATA_PAGE carrying DELTA_BYTE_ARRAY values */
          pb_field(&f, &lm, 13, PB_LIST); pb_list(&f, 1, PB_STRUCT);
          { int le = 0; pb_i(&f, &le, 1, PB_I32, 0); pb_i(&f, &le, 2, PB_I32, 7);
            pb_i(&f, &le, 3, PB_I32, 1); pb_byte(&f, 0); }
          pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      { int lc = 0; pb_i(&f, &lc, 2, PB_I64, dict_off); pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 3, PB_I32); pb_zz(&f, 0); pb_zz(&f, 3); pb_zz(&f, 8);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "dict", 4);
          pb_i(&f, &lm, 4, PB_I32, 0); pb_i(&f, &lm, 5, PB_I64, ROWS);
          pb_i(&f, &lm, 6, PB_I64, chunk_size); pb_i(&f, &lm, 7, PB_I64, chunk_size);
          pb_i(&f, &lm, 9, PB_I64, data_off); pb_i(&f, &lm, 11, PB_I64, dict_off);
          /* encoding_stats: the dictionary page and a dictionary-encoded
           * data page say no data page holds values itself */
          pb_field(&f, &lm, 13, PB_LIST); pb_list(&f, 2, PB_STRUCT);
          { int le = 0; pb_i(&f, &le, 1, PB_I32, 2); pb_i(&f, &le, 2, PB_I32, 0);
            pb_i(&f, &le, 3, PB_I32, 1); pb_byte(&f, 0); }
          { int le = 0; pb_i(&f, &le, 1, PB_I32, 0); pb_i(&f, &le, 2, PB_I32, 8);
            pb_i(&f, &le, 3, PB_I32, 1); pb_byte(&f, 0); }
          pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, chunk_size + dba_size);
      pb_i(&f, &l, 3, PB_I64, ROWS); pb_byte(&f, 0); }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    bool ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
static bool pq_mixed_cell(ray_t* col, int64_t row, const char* want, int wn) {
    size_t len = 0; const char* p = NULL; ray_t* atom = NULL;
    if (col->type == RAY_SYM) {
        atom = ray_sym_vec_cell(col, row);
        if (atom) { p = ray_str_ptr(atom); len = ray_str_len(atom); }
    } else p = ray_str_vec_get(col, row, &len);
    bool ok = p && len == (size_t)wn && !memcmp(p, want, (size_t)wn);
    if (atom) ray_release(atom);
    return ok;
}
static test_result_t test_pq_delta_symbol_mixed(void) {
    char path[160], dir[200], domain[220];
    snprintf(path, sizeof(path), "/tmp/rayforce-pq-dmix-%d.parquet", (int)getpid());
    snprintf(dir, sizeof(dir), "/tmp/rayforce-pq-dmix-%d", (int)getpid());
    snprintf(domain, sizeof(domain), "%s/.sym", dir);
    TEST_ASSERT_TRUE(pq_write_mixed(path));
    int64_t sym = ray_sym_intern("SYM",3);
    int64_t types2[2] = {sym, sym};
    ray_t* types = ray_vec_from_raw(RAY_SYM, types2, 2);
    pq_set_symmode(NULL);
    ray_t* res = pq_splayed(path, dir, types);
    pq_set_symmode(NULL);
    if (res && RAY_IS_ERR(res))
        fprintf(stderr, "  delta mixed import: %s / %s\n",
                ray_err_code(res) ? ray_err_code(res) : "(no code)",
                ray_error_msg() ? ray_error_msg() : "(no message)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->i64, 4000);
    ray_release(res);
#if defined(DEBUG)
    /* Per-column decision: the DELTA column grouped, the dictionary column
     * direct (seeded), which the pre-fix whole-import grouping could not do. */
    int64_t m = -1, e = -1, g = -1;
    ray_parquet_test_import_seam(0, &m, &e, &g);
    TEST_ASSERT_EQ_I(g, 1);
    TEST_ASSERT_EQ_I(m, 2);
    TEST_ASSERT_EQ_I(e, 7);
    ray_parquet_test_import_seam(1, &m, &e, &g);
    TEST_ASSERT_EQ_I(g, 0);
    TEST_ASSERT_EQ_I(m, 1);
    TEST_ASSERT_EQ_I(e, -1);
#endif
    ray_t* tbl = ray_read_splayed(dir, domain);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_table_nrows(tbl), 4000);
    ray_t* a = ray_table_get_col_idx(tbl, 0);
    ray_t* b = ray_table_get_col_idx(tbl, 1);
    for (int64_t i = 0; i < 4000; i++) {
        char want[32];
        int wn = snprintf(want, sizeof(want), "shared-prefix-%04d", (int)(i % 10000));
        TEST_ASSERT_TRUE(pq_mixed_cell(a, i, want, wn));
        wn = snprintf(want, sizeof(want), "dict-%03d", (int)(i % 200));
        TEST_ASSERT_TRUE(pq_mixed_cell(b, i, want, wn));
    }
    ray_release(tbl);
    const char* names[] = {"dba","dict"};
    pq_remove_native(dir, names, 2);
    unlink(path);
    PASS();
}
/* A one-column file of `groups` row groups, each one optional v1
 * DELTA_BYTE_ARRAY page of `rows` values with no shared prefix; group g's
 * values ("g<g>-<i>", i read in a stride) are its own, so the symbol domain's
 * order is the order the groups' strings are interned in. */
static bool pq_write_dba_groups(const char* path, int groups, int64_t rows) {
    pq_buf f = {0}; pb_bytes(&f, "PAR1", 4);
    int64_t off[8], size[8];
    if (groups < 1 || groups > 8) return false;
    int64_t* pre = (int64_t*)ray_sys_alloc((size_t)rows*sizeof(int64_t));
    int64_t* suf = (int64_t*)ray_sys_alloc((size_t)rows*sizeof(int64_t));
    bool ok = pre && suf;
    for (int g = 0; ok && g < groups; g++) {
        off[g] = (int64_t)f.n;
        pq_buf b = {0};
        pq_levels_all(&b, rows);
        char val[32];
        for (int64_t i = 0; i < rows; i++) {
            pre[i] = 0;
            suf[i] = snprintf(val, sizeof(val), "g%d-%05lld", g, (long long)((i*7919) % rows));
        }
        pq_dpb_write(&b, pre, (int)rows);
        pq_dpb_write(&b, suf, (int)rows);
        for (int64_t i = 0; i < rows; i++) {
            int n = snprintf(val, sizeof(val), "g%d-%05lld", g, (long long)((i*7919) % rows));
            pb_bytes(&b, val, (size_t)n);
        }
        pq_page_v1(&f, &b, 7, rows);
        ray_sys_free(b.p);
        size[g] = (int64_t)f.n - off[g];
    }
    ray_sys_free(pre); ray_sys_free(suf);
    if (!ok) { ray_sys_free(f.p); return false; }
    int64_t footer = (int64_t)f.n;
    int last = 0;
    pb_i(&f, &last, 1, PB_I32, 1);
    pb_field(&f, &last, 2, PB_LIST); pb_list(&f, 2, PB_STRUCT);
    { int l = 0; pb_i(&f, &l, 3, PB_I32, 0); pb_field(&f, &l, 4, PB_BIN);
      pb_bin(&f, "schema", 6); pb_i(&f, &l, 5, PB_I32, 1); pb_byte(&f, 0); }
    { int l = 0; pb_i(&f, &l, 1, PB_I32, 6); pb_i(&f, &l, 3, PB_I32, 1);
      pb_field(&f, &l, 4, PB_BIN); pb_bin(&f, "s", 1);
      pb_i(&f, &l, 6, PB_I32, 0); pb_byte(&f, 0); }
    pb_i(&f, &last, 3, PB_I64, rows*groups);
    pb_field(&f, &last, 4, PB_LIST); pb_list(&f, groups, PB_STRUCT);
    for (int g = 0; g < groups; g++) {
      int l = 0;
      pb_field(&f, &l, 1, PB_LIST); pb_list(&f, 1, PB_STRUCT);
      { int lc = 0;
        pb_i(&f, &lc, 2, PB_I64, off[g]);
        pb_field(&f, &lc, 3, PB_STRUCT);
        { int lm = 0; pb_i(&f, &lm, 1, PB_I32, 6);
          pb_field(&f, &lm, 2, PB_LIST); pb_list(&f, 2, PB_I32); pb_zz(&f, 0); pb_zz(&f, 7);
          pb_field(&f, &lm, 3, PB_LIST); pb_list(&f, 1, PB_BIN); pb_bin(&f, "s", 1);
          pb_i(&f, &lm, 4, PB_I32, 0);
          pb_i(&f, &lm, 5, PB_I64, rows);
          pb_i(&f, &lm, 6, PB_I64, size[g]);
          pb_i(&f, &lm, 7, PB_I64, size[g]);
          pb_i(&f, &lm, 9, PB_I64, off[g]); pb_byte(&f, 0); }
        pb_byte(&f, 0); }
      pb_i(&f, &l, 2, PB_I64, size[g]); pb_i(&f, &l, 3, PB_I64, rows); pb_byte(&f, 0);
    }
    pb_field(&f, &last, 6, PB_BIN); pb_bin(&f, "rayforce test", 13);
    pb_byte(&f, 0);
    uint32_t flen = (uint32_t)(f.n - (size_t)footer);
    pb_bytes(&f, &flen, 4); pb_bytes(&f, "PAR1", 4);
    ok = !f.bad;
    FILE* out = ok ? fopen(path, "wb") : NULL;
    ok = out && fwrite(f.p, 1, f.n, out) == f.n;
    if (out && fclose(out)) ok = false;
    ray_sys_free(f.p);
    return ok;
}
/* pq_same_tree but for the symbol index files (.ix, .ixh), which record
 * their file's identity and so differ between two imports alike. */
static bool pq_same_tree_noix(const char* a, const char* b) {
    DIR* da = opendir(a);
    if (!da) return !opendir(b) ? pq_same_file(a,b) : false;
    bool ok = true; int na = 0, nb = 0;
    struct dirent* e;
    while (ok && (e = readdir(da))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        size_t l = strlen(e->d_name);
        if ((l > 3 && !strcmp(e->d_name+l-3,".ix")) || (l > 4 && !strcmp(e->d_name+l-4,".ixh"))) continue;
        char x[1400], y[1400];
        snprintf(x,sizeof(x),"%s/%s",a,e->d_name); snprintf(y,sizeof(y),"%s/%s",b,e->d_name);
        ok = pq_same_tree_noix(x,y); na++;
    }
    closedir(da);
    DIR* db = opendir(b);
    if (!db) return false;
    while ((e = readdir(db))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        size_t l = strlen(e->d_name);
        if ((l > 3 && !strcmp(e->d_name+l-3,".ix")) || (l > 4 && !strcmp(e->d_name+l-4,".ixh"))) continue;
        nb++;
    }
    closedir(db);
    return ok && na == nb;
}
/* The reproducible import's seeding (pq_seed_read_values) decodes a
 * DELTA_BYTE_ARRAY symbol chunk with a column of its own: that column takes
 * the arena's ceiling (pq_cursor_budget) and frees the DELTA buffers.  It did
 * neither, so every DBA chunk was refused and left to the tasks: the symbol
 * file depended on the worker count, and each import kept a buffer. */
static test_result_t test_pq_delta_reproducible_seed(void) {
    char path[160], a[160], b[160], msg[512];
    snprintf(path,sizeof(path),"/tmp/rayforce-pq-dbaseed-%d.parquet",(int)getpid());
    snprintf(a,sizeof(a),"/tmp/rayforce-pq-dbaseed-%d",(int)getpid());
    snprintf(b,sizeof(b),"/tmp/rayforce-pq-dbaseed-%d-one",(int)getpid());
    TEST_ASSERT_TRUE(pq_write_dba_groups(path,6,20000));
    int64_t sym = ray_sym_intern("SYM",3);
    ray_t* types = ray_vec_from_raw(RAY_SYM,&sym,1);
    /* the same files at 1 and at 4 workers, partitioned a group a partition
     * and splayed */
    bool same = true;
    for (int kind = 0; same && kind < 3; kind += 2) {
        pq_rm_rf(b);
        ray_t* r = pq_pool(1) == RAY_OK ? pq_sym_order_import(kind,path,a,types,true,msg,sizeof(msg)) : NULL;
        same = r && !RAY_IS_ERR(r) && r->i64 == 120000 && rename(a,b) == 0;
        if (!same) fprintf(stderr,"  import %d at 1 worker: %s\n",kind,msg);
        if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        for (int k = 0; same && k < 5; k++) {
            same = pq_pool(4) == RAY_OK;
            r = same ? pq_sym_order_import(kind,path,a,types,true,msg,sizeof(msg)) : NULL;
            same = r && !RAY_IS_ERR(r) && r->i64 == 120000 && pq_same_tree_noix(a,b);
            if (!same) fprintf(stderr,"  import %d differs at 4 workers, run %d%s%s\n",kind,k,*msg ? ": " : "",msg);
            if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
            pq_rm_rf(a);
        }
    }
    pq_rm_rf(a); pq_rm_rf(b);
    TEST_ASSERT_TRUE(same);
    /* and two reproducible imports of a DBA fixture keep no memory */
    TEST_ASSERT_EQ_I(pq_pool(4), RAY_OK);
    ray_heap_gc();
    bool traced = ray_mem_trace_begin();
    for (int k = 0; k < 2; k++) {
        ray_t* r = pq_sym_order_import(0,"test/data/parquet/delta/dba-v1.parquet",a,types,true,msg,sizeof(msg));
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        pq_rm_rf(a);
    }
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    if (traced) ray_mem_trace_end(&tr);
    if (tr.net_bytes != 0) fprintf(stderr,"  two reproducible DBA imports kept %lld bytes\n",(long long)tr.net_bytes);
    TEST_ASSERT_EQ_I(tr.net_bytes,0);
    ray_release(types); unlink(path);
    ray_pool_destroy();
    PASS();
}
/* ===== .parquet.write (#1954) ===== */

static ray_t* pqw_f64(const uint64_t* bits, int64_t n) {
    ray_t* v = ray_vec_new(RAY_F64, n);
    if (!v || RAY_IS_ERR(v)) return NULL;
    memcpy(ray_data(v), bits, (size_t)n * 8); v->len = n;   /* raw bits; no HAS_NULLS */
    return v;
}
static ray_t* pqw_i64(const int64_t* x, int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n);
    if (!v || RAY_IS_ERR(v)) return NULL;
    memcpy(ray_data(v), x, (size_t)n * 8); v->len = n;
    return v;
}
static ray_t* pqw_str(const char* const* s, const size_t* len, int64_t n) {
    ray_t* v = ray_vec_new(RAY_STR, n);
    for (int64_t i = 0; v && !RAY_IS_ERR(v) && i < n; i++) v = ray_str_vec_append(v, s[i], len[i]);
    return v && !RAY_IS_ERR(v) ? v : NULL;
}
static ray_t* pqw_table1(const char* name, ray_t* col) {
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern(name, strlen(name)), col);
    ray_release(col);
    return t;
}
static uint8_t* pqw_slurp(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* b = malloc(sz > 0 ? (size_t)sz : 1);
    *n = b ? fread(b, 1, (size_t)sz, f) : 0;
    fclose(f);
    return b;
}

/* -0.0, subnormals, DBL_MAX and every INT64 but INT64_MIN read back
 * bit-exact; NaN in any bit pattern (and an infinity) is a null at its row,
 * whether or not the vector says it has nulls.  Several row groups and pages. */
static test_result_t test_pqw_bits(void) {
    const char* path = ray_test_tmp("/tmp/rayforce-pqw-bits.parquet");
    uint64_t fb[] = {
        0x8000000000000000ull, 0, 1, 0x0010000000000000ull, 0x7fefffffffffffffull,
        0xffefffffffffffffull, 0x3fd5555555555555ull,
        0x7ff8000000000000ull, 0xfff8000000000000ull, 0x7ff8000000000123ull, 0x7ff0000000000001ull,
        0x7ff4000000000000ull, 0x7fffffffffffffffull, 0xfff0000000000001ull, 0xffffffffffffffffull,
        0x7ff0000000000000ull, 0xfff0000000000000ull, 0x4022000000000000ull };
    enum { N = sizeof(fb) / sizeof(fb[0]) };
    int64_t ib[N];
    for (int64_t i = 0; i < N; i++) ib[i] = i % 4 == 0 ? INT64_MIN : i % 4 == 1 ? INT64_MIN + 1 + i : i % 4 == 2 ? INT64_MAX - i : -i;
    ray_t* t = ray_table_new(2);
    ray_t* fc = pqw_f64(fb, N); ray_t* ic = pqw_i64(ib, N);
    TEST_ASSERT_TRUE(fc && ic);
    TEST_ASSERT_TRUE(!(fc->attrs & RAY_ATTR_HAS_NULLS));
    t = ray_table_add_col(t, ray_sym_intern("f", 1), fc); ray_release(fc);
    t = ray_table_add_col(t, ray_sym_intern("i", 1), ic); ray_release(ic);
    ray_t* w = ray_parquet_write(t, path, 5, 2);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w) && w->i64 == N);
    ray_release(w); ray_release(t);
    /* strict: a NaN or INT64_MIN stored as a value (not as a null) would
     * fail the read, so this tells a written null from a written NaN */
    ray_t* opts = pq_strict_options();
    ray_t* r = ray_parquet_read(path, opts);
    ray_release(opts);
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && ray_table_nrows(r) == N, "%s", r && RAY_IS_ERR(r) ? ray_err_msg(r) : "");
    ray_t* rf = ray_table_col_idx(r, 0); ray_t* ri = ray_table_col_idx(r, 1);
    TEST_ASSERT_TRUE(rf && rf->type == RAY_F64 && ri && ri->type == RAY_I64);
    const uint64_t* gf = ray_data(rf); const int64_t* gi = ray_data(ri);
    for (int64_t i = 0; i < N; i++) {
        double x; memcpy(&x, &fb[i], 8);
        bool null = x != x || isinf(x);
        double g; memcpy(&g, &gf[i], 8);
        TEST_ASSERT_FMT(null ? g != g : gf[i] == fb[i], "f row %lld: %016llx", (long long)i, (unsigned long long)gf[i]);
        TEST_ASSERT_FMT(gi[i] == ib[i], "i row %lld", (long long)i);   /* INT64_MIN reads as NULL_I64 */
    }
    ray_t* m = ray_parquet_metadata(path);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && ray_table_nrows(m) == 8);   /* 4 groups x 2 columns */
    ray_release(m); ray_release(r);
    unlink(path);
    PASS();
}

/* STRING/UTF8 is in the footer only when every cell is valid UTF-8; an
 * all-null or empty column is labelled.  The schema element of an
 * unlabelled column ends right after its name; a labelled one carries
 * converted_type UTF8 (field 6) and logicalType {STRING} (field 10). */
static test_result_t test_pqw_utf8_label(void) {
    const char* path = ray_test_tmp("/tmp/rayforce-pqw-utf8.parquet");
    static const char* bad[] = {"\x80", "\xc0\x80", "\xe0\x80\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80",
                                "\xf5\x80\x80\x80", "\xe2\x82", "\xe2x\x80"};
    static const uint8_t label[] = {0x25, 0x00, 0x4c, 0x1c, 0x00, 0x00, 0x00};
    for (int k = -2; k < 8; k++) {
        /* k = -2: valid (with U+10FFFF and a NUL byte); -1: all null; 0..7: one invalid cell */
        const char* cells[4] = {"ok", "a\0b", "\xf4\x8f\xbf\xbf", k == -1 ? "" : k >= 0 ? bad[k] : "\xc2\xa2"};
        size_t lens[4] = {2, 3, 4, strlen(cells[3])};
        if (k == -1) { cells[0] = cells[1] = cells[2] = ""; lens[0] = lens[1] = lens[2] = 0; }
        ray_t* t = pqw_table1("sname", pqw_str(cells, lens, 4));
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_t* w = ray_parquet_write(t, path, 1048576, 65536);
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
        ray_release(w);
        size_t n = 0; uint8_t* b = pqw_slurp(path, &n);
        TEST_ASSERT_TRUE(b && n > 12);
        uint32_t flen = (uint32_t)b[n-8] | (uint32_t)b[n-7] << 8 | (uint32_t)b[n-6] << 16 | (uint32_t)b[n-5] << 24;
        const uint8_t* foot = b + n - 8 - flen;
        const uint8_t* at = NULL;
        for (size_t i = 0; i + 6 <= flen; i++) if (!memcmp(foot + i, "\x05sname", 6)) { at = foot + i + 6; break; }
        TEST_ASSERT_TRUE(at != NULL);
        bool labelled = (size_t)(foot + flen - at) >= sizeof(label) && !memcmp(at, label, sizeof(label));
        TEST_ASSERT_FMT(labelled == (k < 0), "case %d: labelled=%d", k, (int)labelled);
        if (!labelled) TEST_ASSERT_FMT(at[0] == 0, "case %d: unexpected field after the name", k);
        free(b);
        /* the bytes come back unchanged */
        ray_t* r = ray_parquet_read(path, NULL);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_table_nrows(r) == 4);
        ray_t* c = ray_table_col_idx(r, 0);
        for (int64_t i = 0; i < 4; i++) {
            size_t gl = 0; const char* g = ray_str_vec_get(c, i, &gl);
            TEST_ASSERT_FMT(gl == lens[i] && (!gl || !memcmp(g, cells[i], gl)), "case %d row %lld", k, (long long)i);
        }
        ray_release(r); ray_release(t);
    }
    unlink(path);
    PASS();
}

/* The names in dir other than "." and "..": how many, and whether any ends
 * in ".tmp" other than `keep`. */
static int pqw_dir_entries(const char* dir, const char* keep, bool* stray_tmp) {
    DIR* d = opendir(dir);
    if (!d) return -1;
    int n = 0; *stray_tmp = false;
    for (struct dirent* e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        n++;
        size_t l = strlen(e->d_name);
        if (l >= 4 && !strcmp(e->d_name + l - 4, ".tmp") && strcmp(e->d_name, keep)) *stray_tmp = true;
    }
    closedir(d);
    return n;
}

/* A failure at any write of the export (the seam fails the nth) leaves the
 * existing destination byte for byte and removes its own temp file, and only
 * that: a file of the user's at `<path>.tmp` is never opened or removed. */
static test_result_t test_pqw_fail_midway(void) {
#if !defined(DEBUG)
    SKIP("failure injection is a debug-build knob");
#else
    char dir[512], path[600], tmp[700];
    TEST_PATHF(dir, "%s-%d", ray_test_tmp("/tmp/rayforce-pqw-fail"), (int)getpid());
    TEST_ASSERT_TRUE(mkdir(dir, 0755) == 0 || errno == EEXIST);
    TEST_PATHF(path, "%s/out.parquet", dir);
    TEST_PATHF(tmp, "%s.tmp", path);
    static const char precious[] = "precious user data";
    { FILE* f = fopen(tmp, "wb"); TEST_ASSERT_TRUE(f != NULL); fwrite(precious, 1, sizeof precious - 1, f); fclose(f); }
    int64_t one = 7;
    ray_t* old = pqw_table1("old", pqw_i64(&one, 1));
    ray_t* w = ray_parquet_write(old, path, 1048576, 65536);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w)); ray_release(w); ray_release(old);
    size_t n0 = 0; uint8_t* before = pqw_slurp(path, &n0);
    TEST_ASSERT_TRUE(before && n0 > 0);
    enum { N = 40 };
    int64_t iv[N]; const char* sv[N]; size_t sl[N];
    for (int64_t i = 0; i < N; i++) { iv[i] = i % 5 ? i : INT64_MIN; sv[i] = i % 3 ? "row" : ""; sl[i] = strlen(sv[i]); }
    ray_t* t = ray_table_new(2);
    ray_t* a = pqw_i64(iv, N); ray_t* s = pqw_str(sv, sl, N);
    t = ray_table_add_col(t, ray_sym_intern("i", 1), a); ray_release(a);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s); ray_release(s);
    int64_t failures = 0;
    /* every I/O step fails in turn: each write, then flush, close, the sync
     * re-open, fsync and rename */
    static const char* const sites[] = {"write", "flush", "close", "open", "sync", "rename"};
    bool seen[sizeof sites / sizeof *sites] = {0};
    for (int64_t nth = 1; nth < 1000; nth++) {
        ray_parquet_test_write_fail_after(nth);
        ray_t* res = ray_parquet_write(t, path, 16, 5);
        const char* site = ray_parquet_test_write_fail_site();
        ray_parquet_test_write_fail_after(0);
        if (res && !RAY_IS_ERR(res)) { TEST_ASSERT_TRUE(site == NULL); ray_release(res); break; }   /* nth is past the last step */
        TEST_ASSERT_FMT(site != NULL, "step %lld failed without the seam firing", (long long)nth);
        for (size_t k = 0; k < sizeof sites / sizeof *sites; k++) if (!strcmp(site, sites[k])) seen[k] = true;
        failures++;
        TEST_ASSERT_FMT(res && !strcmp(ray_err_code(res), "io"), "step %lld (%s): %s", (long long)nth, site, res ? ray_err_code(res) : "null");
        ray_error_free(res);
        bool stray = false;
        TEST_ASSERT_FMT(pqw_dir_entries(dir, "out.parquet.tmp", &stray) == 2 && !stray, "step %lld (%s): temp file left", (long long)nth, site);
        size_t n1 = 0; uint8_t* after = pqw_slurp(path, &n1);
        TEST_ASSERT_FMT(after && n1 == n0 && !memcmp(after, before, n0), "step %lld (%s): destination changed", (long long)nth, site);
        free(after);
    }
    TEST_ASSERT_TRUE(failures > 20);   /* 3 groups x 2 columns x pages, each a header and a body */
    for (size_t k = 0; k < sizeof sites / sizeof *sites; k++)
        TEST_ASSERT_FMT(seen[k], "no failure was injected at %s", sites[k]);
    ray_t* r = ray_parquet_read(path, NULL);   /* the run past the last write published */
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_table_nrows(r) == N);
    ray_release(r); ray_release(t); free(before);
    /* the user's <path>.tmp went through every write untouched */
    size_t np = 0; uint8_t* kept = pqw_slurp(tmp, &np);
    TEST_ASSERT_TRUE(kept && np == sizeof precious - 1 && !memcmp(kept, precious, np));
    free(kept);
    bool stray = false;
    TEST_ASSERT_TRUE(pqw_dir_entries(dir, "out.parquet.tmp", &stray) == 2 && !stray);
    unlink(tmp); unlink(path); rmdir(dir);
    PASS();
#endif
}

/* The default bounds: 2^20 + 1 rows make two row groups; STR pages are cut
 * by bytes as well as rows, and long values come back whole. */
static test_result_t test_pqw_bounds(void) {
    const char* path = ray_test_tmp("/tmp/rayforce-pqw-bounds.parquet");
    int64_t n = 1048577;
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
    int64_t* d = ray_data(v);
    for (int64_t i = 0; i < n; i++) d[i] = i % 1000 ? i : INT64_MIN;
    v->len = n;
    ray_t* t = pqw_table1("i", v);
    ray_t* w = ray_parquet_write(t, path, 1048576, 65536);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w) && w->i64 == n);
    ray_release(w);
    ray_t* m = ray_parquet_metadata(path);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && ray_table_nrows(m) == 2);
    ray_release(m);
    ray_t* r = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_table_nrows(r) == n);
    const int64_t* g = ray_data(ray_table_col_idx(r, 0));
    TEST_ASSERT_TRUE(!memcmp(g, d, (size_t)n * 8));
    ray_release(r); ray_release(t);

    size_t big = 700000;
    char* blob = malloc(big);
    TEST_ASSERT_TRUE(blob != NULL);
    size_t lens[5];
    for (int i = 0; i < 5; i++) lens[i] = big - (size_t)i;
    ray_t* sv = ray_vec_new(RAY_STR, 5);
    for (int i = 0; i < 5; i++) { memset(blob, 'a' + i, big); sv = ray_str_vec_append(sv, blob, lens[i]); }
    TEST_ASSERT_TRUE(sv && !RAY_IS_ERR(sv));
    t = pqw_table1("s", sv);
    w = ray_parquet_write(t, path, 1048576, 65536);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w) && w->i64 == 5);
    ray_release(w);
    r = ray_parquet_read(path, NULL);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && ray_table_nrows(r) == 5);
    ray_t* c = ray_table_col_idx(r, 0);
    for (int i = 0; i < 5; i++) {
        size_t gl = 0; const char* gs = ray_str_vec_get(c, i, &gl);
        TEST_ASSERT_TRUE(gl == lens[i] && gs[0] == 'a' + i && gs[gl-1] == 'a' + i);
    }
    ray_release(r); ray_release(t); free(blob);
    unlink(path);
    PASS();
}

const test_entry_t parquet_entries[] = {
    {"parquet/delta_binary_packed",test_pq_delta_binary_packed,pq_setup,pq_teardown},
    {"parquet/delta_dpb_width",test_pq_delta_dpb_width,pq_setup,pq_teardown},
    {"parquet/delta_strings",test_pq_delta_strings,pq_setup,pq_teardown},
    {"parquet/delta_transitions",test_pq_delta_transitions,pq_setup,pq_teardown},
    {"parquet/delta_symbol_import",test_pq_delta_symbol_import,pq_setup,pq_teardown},
    {"parquet/delta_skip",test_pq_delta_skip,pq_setup,pq_teardown},
    {"parquet/delta_bigprefix",test_pq_delta_bigprefix,pq_setup,pq_teardown},
    {"parquet/delta_symbol_mixed",test_pq_delta_symbol_mixed,pq_setup,pq_teardown},
    {"parquet/delta_errors",test_pq_delta_errors,pq_setup,pq_teardown},
    {"parquet/delta_arena_bound",test_pq_delta_arena_bound,pq_setup,pq_teardown},
    {"parquet/delta_arena_floor",test_pq_delta_arena_floor,pq_setup,pq_teardown},
    {"parquet/delta_dba_page_cap",test_pq_delta_dba_page_cap,pq_setup,pq_teardown},
    {"parquet/delta_symbol_repeat",test_pq_delta_symbol_repeat,pq_setup,pq_teardown},
    {"parquet/delta_i32_wide",test_pq_delta_i32_wide,pq_setup,pq_teardown},
    {"parquet/delta_decimal",test_pq_delta_decimal,pq_setup,pq_teardown},
    {"parquet/delta_refusal",test_pq_delta_refusal,pq_setup,pq_teardown},
    {"parquet/sk4_grouped_message",test_pq_sk4_grouped_message,pq_setup,pq_teardown},
    {"parquet/worker_messages",test_pq_worker_messages,pq_lang_setup,pq_lang_teardown},
    {"parquet/sk4_unsure_small_text",test_pq_sk4_unsure_small_text,pq_setup,pq_teardown},
    {"parquet/sk4_data_offset",test_pq_sk4_data_offset,pq_setup,pq_teardown},
    {"parquet/sk4_null_group_workers",test_pq_sk4_null_group_workers,pq_setup,pq_teardown},
    {"parquet/sk_huge_raw",test_pq_sk_huge_raw,pq_setup,pq_teardown},
    {"parquet/sk_mixed_workers",test_pq_sk_mixed_workers,pq_setup,pq_teardown},
    {"parquet/sk_lying_stats",test_pq_sk_lying_stats,pq_setup,pq_teardown},
    {"parquet/symgrp_empty_group",test_pq_symgrp_empty_group,pq_setup,pq_teardown},
    {"parquet/symgrp_degenerate_hash",test_pq_symgrp_degenerate_hash,pq_setup,pq_teardown},
    {"parquet/sk_codec_message",test_pq_sk_codec_message,pq_setup,pq_teardown},
    {"parquet/small_stack",test_pq_small_stack,NULL,NULL},
    {"parquet/parted_symbols",test_pq_parted_symbols,pq_setup,pq_teardown},
    {"parquet/snappy",test_pq_snappy,pq_setup,pq_teardown},
    {"parquet/lz4",test_pq_lz4,pq_setup,pq_teardown},
    {"parquet/uint64",test_pq_uint64,pq_setup,pq_teardown},
    {"parquet/decimal",test_pq_decimal,pq_setup,pq_teardown},
    {"parquet/decimal-wide",test_pq_decimal_wide,pq_setup,pq_teardown},
    {"parquet/decimal-rounding",test_pq_decimal_rounding,pq_setup,pq_teardown},
    {"parquet/unsupported-columns",test_pq_unsupported_columns,pq_setup,pq_teardown},
    {"parquet/parted_files",test_pq_parted_files,pq_setup,pq_teardown},
    {"parquet/group_slices",test_pq_group_slices,pq_setup,pq_teardown},
    {"parquet/group_slices_order",test_pq_group_slices_order,pq_setup,pq_teardown},
    {"parquet/sym_order",test_pq_sym_order,pq_setup,pq_teardown},
    {"parquet/sym_order_plain",test_pq_sym_order_plain,pq_setup,pq_teardown},
    {"parquet/parted_many_files",test_pq_parted_many_files,pq_setup,pq_teardown},
    {"parquet/parted_pack_error",test_pq_parted_pack_error,pq_setup,pq_teardown},
    {"parquet/lz4_multichunk",test_pq_lz4_multichunk,pq_setup,pq_teardown},
    {"parquet/sync_tree",test_pq_sync_tree,pq_setup,pq_teardown},
    {"parquet/sync_fallback",test_pq_sync_fallback,pq_setup,pq_teardown},
    {"parquet/batch_matrix",test_pq_matrix,pq_setup,pq_teardown},
    {"parquet/optional_bulk",test_pq_optional_bulk,pq_setup,pq_teardown},
    {"parquet/cert_cancel",test_pq_cert_cancel,pq_setup,pq_teardown},
    {"parquet/cert_admission",test_pq_cert_admission,pq_setup,pq_teardown},
    {"parquet/plain_str_ownership",test_pq_plain_str_ownership,pq_setup,pq_teardown},
    {"parquet/plain_str_semantics",test_pq_plain_str_semantics,pq_setup,pq_teardown},
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    {"parquet/plain_str_cancel",test_pq_plain_str_cancel,pq_setup,pq_teardown},
#endif
    {"parquet/read_metadata",test_pq_read_meta,pq_setup,pq_teardown},
    {"parquet/corrupt",test_pq_corrupt,pq_setup,pq_teardown},
    {"parquet/native",test_pq_native,pq_setup,pq_teardown},
#if defined(DEBUG)
    {"parquet/parted_alloc_fail",test_pq_parted_alloc_fail,pq_setup,pq_teardown},
    {"parquet/select_source_alloc_fail",test_pq_select_source_alloc_fail,pq_lang_setup,pq_lang_teardown},
#endif
    {"parquet/indexes",test_pq_indexes,pq_setup,pq_teardown},
    {"parquet/bloom",test_pq_bloom,pq_setup,pq_teardown},
    {"parquet/native_edges",test_pq_native_edges,pq_setup,pq_teardown},
    {"parquet/native_dictionary",test_pq_native_dictionary,pq_setup,pq_teardown},
    {"parquet/group_native",test_pq_group_native,pq_setup,pq_teardown},
    {"parquet/sym_prefix_bounds",test_pq_sym_prefix_bounds,pq_setup,pq_teardown},
    {"parquet/sym_grouped",test_pq_sym_grouped,pq_setup,pq_teardown},
    {"parquet/sym_grouped_collisions",test_pq_sym_grouped_collisions,pq_setup,pq_teardown},
    {"parquet/sym_grouped_layout",test_pq_sym_grouped_layout,pq_setup,pq_teardown},
    {"parquet/sym_mixed_modes",test_pq_sym_mixed_modes,pq_setup,pq_teardown},
    {"parquet/symfile_column",test_pq_symfile_column,pq_setup,pq_teardown},
    {"parquet/stage_mem",test_pq_stage_mem,pq_setup,pq_teardown},
    {"parquet/stage_early_sym_count",test_pq_stage_early_sym_count,pq_setup,pq_teardown},
    {"parquet/sym_grouped_failures",test_pq_sym_grouped_failures,pq_setup,pq_teardown},
    {"parquet/cancel_dispatch",test_pq_cancel_dispatch,pq_setup,pq_cancel_teardown},
    {"parquet/train_prefix",test_pq_train_prefix,pq_setup,pq_teardown},
    {"parquet/chunked_cancel",test_pq_chunked_cancel,pq_setup,pq_teardown},
    {"parquet/dict_page_size",test_pq_dict_page_size,pq_setup,pq_teardown},
    {"parquet/import_no_growth",test_pq_import_no_growth,pq_setup,pq_teardown},
    {"parquet/symgrp_collision_determinism",test_pq_sym_grouped_collision_determinism,pq_setup,pq_teardown},
    {"parquet/symgrp_cancel_code",test_pq_sym_grouped_cancel_code,pq_setup,pq_teardown},
    {"parquet/symgrp_edges",test_pq_sym_grouped_edges,pq_setup,pq_teardown},
    {"parquet/symgrp_fail_leaks",test_pq_sym_grouped_fail_leaks,pq_setup,pq_teardown},
    {"parquet/symgrp_rowgroups",test_pq_sym_grouped_rowgroups,pq_setup,pq_teardown},
    {"parquet/symgrp_mixed_columns",test_pq_symgrp_mixed_columns,pq_setup,pq_teardown},
    {"parquet/sym_vocab_bound",test_pq_sym_vocab_bound,pq_setup,pq_teardown},
    {"parquet/sym_grouped_empty",test_pq_sym_grouped_empty,pq_setup,pq_teardown},
    {"parquet/hybrid_end_import",test_pq_hybrid_end_import,pq_setup,pq_teardown},
    {"parquet/failed_import_leaves_nothing",test_pq_failed_import_leaves_nothing,pq_setup,pq_teardown},
    {"parquet/sym_direct_caps",test_pq_sym_direct_caps,pq_setup,pq_teardown},
    {"parquet/sym_seeded_chunked",test_pq_sym_seeded_chunked,pq_setup,pq_teardown},
    {"parquet/writebehind_failed",test_pq_writebehind_failed,pq_setup,pq_teardown},
#if defined(__linux__)
    {"parquet/chunk_flush_error",test_pq_chunk_flush_error,pq_setup,pq_teardown},
#endif
    {"parquet/splayed_inline_indexes",test_pq_splayed_inline_indexes,pq_setup,pq_teardown},
    {"parquet/parted_no_segment_hash",test_pq_parted_no_segment_hash,pq_setup,pq_teardown},
    {"parquet/parallel",test_pq_parallel,pq_setup,pq_teardown},
    {"parquet/range",test_pq_range,pq_setup,pq_teardown},
    {"parquet/delta_reproducible_seed",test_pq_delta_reproducible_seed,pq_setup,pq_teardown},
    {"parquet/write_bits",test_pqw_bits,pq_setup,pq_teardown},
    {"parquet/write_utf8_label",test_pqw_utf8_label,pq_setup,pq_teardown},
    {"parquet/write_fail_midway",test_pqw_fail_midway,pq_setup,pq_teardown},
    {"parquet/write_bounds",test_pqw_bounds,pq_setup,pq_teardown},
    {NULL,NULL,NULL,NULL}
};
