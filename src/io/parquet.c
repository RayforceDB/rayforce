/* Copyright (c) 2026 Anton Kundenko. MIT license; see LICENSE.
 * Native Parquet reader. Format references (not implementation dependencies):
 * parquet.apache.org/docs/file-format, Apache Thrift Compact Protocol, and
 * google/snappy format_description.txt. No third-party code or libraries.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "core/termesc.h"   /* column names in traces printed escaped (#1935) */
#include "parquet.h"
#include "core/platform.h"
#include "core/pool.h"
#include "core/crc32.h"
#include "core/profile.h"
#include "core/runtime.h"   /* ray_error_msg: a pool task's error message */
#include "mem/heap.h"
#include "table/table.h"
#include "mem/sys.h"        /* ray_sys_free: the grouped import's redo list */
#include "table/sym.h"
#include "table/domain.h"
#include "table/dict.h"     /* ray_dict_find_sym: the scan descriptor key */
#include "table/symimp.h"   /* ray_symimp_stats_t: RAY_CSV_TRACE */
#include "table/symgrp.h"   /* the grouped symbol import */
#include "vec/str.h"
#include "vec/vec.h"
#include "ops/idxop.h"
#include "ops/hash.h"
#include "ops/glob.h"
#include "ops/agg_registry.h"
#include "ops/temporal.h"     /* the date and time part accessors */
#include "store/splay.h"
#include "store/stream.h"
#include "store/col.h"
#include "store/colrange.h"
#include "store/fileio.h"
#include "store/enc.h"
#include "lang/eval.h"
#include "lang/internal.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifndef RAY_OS_WINDOWS
#include <unistd.h>
#endif
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#define PQ_BATCH 65536
/* The OPTIONAL certification prepass is admitted only when the caller's
 * request can pull at least this many rows from the page: below that the
 * per-value path measured cheaper on the probe workload (200k/65k single-
 * column pages: crossover near 18,700 and 6,500 rows respectively). The
 * threshold is a workload heuristic - the crossing scales with page rows,
 * so no fixed value is a universal amortization bound. */
#define PQ_CERT_MIN 16384
#define PQ_MAX_PART_ROWS 1048576
#define PQ_MAX_COLS 4096
#define PQ_MAX_PAGE (64u * 1024u * 1024u)
/* Decoded STR batches: the reader sizes each row group's batches to keep a
 * column's string pool near PQ_POOL_TARGET (pq_group_batch); PQ_POOL_MAX is
 * the pool's real capacity (32-bit offsets), the backstop when a group's
 * metadata underestimates its strings. */
#define PQ_POOL_TARGET (64u * 1024u * 1024u)
#define PQ_POOL_MAX    ((uint64_t)UINT32_MAX)
#define PQ_ARENA_MIN   ((uint64_t)1 << 20)   /* pq_arena_limit's floor */
#define PQ_MAX_FOOTER (64u * 1024u * 1024u)
#define PQ_EPOCH_DAYS 10957
#define PQ_EPOCH_NS INT64_C(946684800000000000)

/* A compact-protocol value is a borrowed, bounded span into the mapping. */
typedef struct { const uint8_t *p, *end; uint8_t type; } pq_span;
typedef struct { const uint8_t *p, *end; bool bad; } pq_cur;
static uint32_t pq_u32(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static uint64_t pq_u64(const uint8_t* p) { return pq_u32(p) | (uint64_t)pq_u32(p+4)<<32; }
static uint32_t pq_be32(const uint8_t* p) { return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3]; }
static uint8_t pq_byte(pq_cur* c) {
    if (c->p == c->end) { c->bad = true; return 0; }
    return *c->p++;
}
static bool pq_take(pq_cur* c, uint64_t n, const uint8_t** out) {
    if (n > (uint64_t)(c->end - c->p)) { c->bad = true; return false; }
    if (out) *out = c->p;
    c->p += (size_t)n;
    return true;
}
static uint64_t pq_var(pq_cur* c) {
    uint64_t v = 0;
    for (unsigned s = 0; s < 64; s += 7) {
        uint8_t b = pq_byte(c);
        if (c->bad || (s == 63 && b > 1)) { c->bad = true; return 0; }
        v |= (uint64_t)(b & 127) << s;
        if (!(b & 128)) return v;
    }
    c->bad = true; return 0;
}
static int64_t pq_int(pq_cur* c) {
    uint64_t u = pq_var(c);
    return (int64_t)(u >> 1) ^ -(int64_t)(u & 1);
}
static uint64_t pq_list(pq_cur* c, uint8_t* type) {
    uint8_t h = pq_byte(c); *type = h & 15;
    uint64_t n = h >> 4;
    if (n == 15) n = pq_var(c);
    /* Every collection element occupies at least one byte. */
    if (!*type || *type > 12 || n > (uint64_t)(c->end-c->p)) c->bad = true;
    return n;
}
static bool pq_skip(pq_cur* c, uint8_t t, unsigned depth, bool collection) {
    if (depth > 32 || c->bad) { c->bad = true; return false; }
    switch (t) {
    case 1: case 2:
        if (collection) { uint8_t b = pq_byte(c); if (b != 1 && b != 2) c->bad = true; }
        break;
    case 3: pq_byte(c); break;
    case 4: case 5: case 6: pq_var(c); break;
    case 7: pq_take(c, 8, NULL); break;
    case 8: { uint64_t n = pq_var(c); pq_take(c, n, NULL); break; }
    case 9: case 10: {
        uint8_t et; uint64_t n = pq_list(c, &et);
        for (uint64_t i = 0; i < n && !c->bad; i++) pq_skip(c, et, depth+1, true);
        break;
    }
    case 11: {
        uint64_t n = pq_var(c);
        if (n > (uint64_t)(c->end-c->p)/2) { c->bad = true; break; }
        uint8_t h = n ? pq_byte(c) : 0;
        for (uint64_t i = 0; i < n && !c->bad; i++) {
            pq_skip(c, h>>4, depth+1, true); pq_skip(c, h&15, depth+1, true);
        }
        break;
    }
    case 12:
        while (!c->bad) {
            uint8_t h = pq_byte(c);
            if (!h) break;
            if (!(h>>4)) pq_int(c);
            pq_skip(c, h&15, depth+1, false);
        }
        break;
    default: c->bad = true;
    }
    return !c->bad;
}
static bool pq_fields(pq_span s, pq_span* out, size_t n) {
    memset(out, 0, n*sizeof(*out));
    if (s.type != 12) return false;
    pq_cur c = {s.p, s.end, false}; int64_t id = 0;
    while (!c.bad) {
        uint8_t h = pq_byte(&c);
        if (!h) return !c.bad && c.p == c.end;
        id = h>>4 ? id + (h>>4) : pq_int(&c);
        if (id <= 0 || id > INT16_MAX) return false;
        const uint8_t* p = c.p;
        if (!pq_skip(&c, h&15, 0, false)) return false;
        if ((uint64_t)id < n) {
            if (out[id].type) return false;
            out[id] = (pq_span){p, c.p, h&15};
        }
    }
    return false;
}
static bool pq_num(pq_span s, int64_t* v) {
    if (s.type < 4 || s.type > 6) return false;
    pq_cur c = {s.p, s.end, false}; *v = pq_int(&c);
    return !c.bad && c.p == c.end &&
           (s.type != 4 || (*v >= INT16_MIN && *v <= INT16_MAX)) &&
           (s.type != 5 || (*v >= INT32_MIN && *v <= INT32_MAX));
}
static int64_t pq_get(pq_span s, int64_t fallback) {
    int64_t v; return pq_num(s, &v) ? v : fallback;
}
static bool pq_binary(pq_span s, const uint8_t** p, size_t* n) {
    if (s.type != 8) return false;
    pq_cur c = {s.p, s.end, false}; uint64_t len = pq_var(&c);
    if (c.bad || !pq_take(&c, len, p) || c.p != c.end) return false;
    *n = (size_t)len; return true;
}
static bool pq_element(pq_cur* c, uint8_t t, pq_span* s) {
    const uint8_t* start = c->p;
    if (!pq_skip(c, t, 0, true)) return false;
    *s = (pq_span){start, c->p, t}; return true;
}
/* The reader's messages for a failed allocation (#1918).  Each failure
 * site answers one of these constants, and an error made from one takes the
 * class oom: pq_msg_oom compares the message's address with the table, never
 * its text, so a constant reworded keeps its class.  Any other message, the
 * conversion failure PQ_PUT_FAIL included, is about the file: parquet. */
static const char PQ_OOM_ROW_GROUP[] = "row group allocation failed";
static const char PQ_OOM_VALUE[] = "value allocation failed";
static const char PQ_OOM_SYM_SCRATCH[] = "symbol scratch allocation failed";
static const char PQ_OOM_SYM_VECTOR[] = "symbol vector allocation failed";
static const char PQ_OOM_SYM_SEED[] = "symbol seed allocation failed";
static const char PQ_OOM_SYM_DOMAIN[] = "symbol domain allocation failed";
static const char PQ_OOM_VECTOR[] = "vector allocation failed";
static const char PQ_OOM_SYMBOL[] = "symbol allocation failed";
static const char PQ_OOM_TASK[] = "task allocation failed";
static const char PQ_OOM_SELECTION[] = "selection allocation failed";
static const char PQ_OOM_TABLE[] = "table allocation failed";
static const char PQ_OOM_SYM_DICT[] = "symbol dictionary allocation failed";
static const char PQ_OOM_SYM_DEDUPE[] = "symbol dedupe allocation failed";
static const char PQ_OOM_SYM_STAGING[] = "symbol staging allocation failed";
static const char PQ_OOM_SYM_CODE[] = "symbol code allocation failed";
static const char PQ_OOM_PAGE[] = "page allocation failed";
static const char PQ_OOM_DELTA_REBUILD[] = "delta byte array allocation failed";
static const char* const pq_oom_msgs[] = {
    PQ_OOM_ROW_GROUP,
    PQ_OOM_VALUE,
    PQ_OOM_SYM_SCRATCH,
    PQ_OOM_SYM_VECTOR,
    PQ_OOM_SYM_SEED,
    PQ_OOM_SYM_DOMAIN,
    PQ_OOM_VECTOR,
    PQ_OOM_SYMBOL,
    PQ_OOM_TASK,
    PQ_OOM_SELECTION,
    PQ_OOM_TABLE,
    PQ_OOM_SYM_DICT,
    PQ_OOM_SYM_DEDUPE,
    PQ_OOM_SYM_STAGING,
    PQ_OOM_SYM_CODE,
    PQ_OOM_PAGE,
    PQ_OOM_DELTA_REBUILD,
};
static bool pq_msg_oom(const char* msg) {
    for (size_t i = 0; i < sizeof pq_oom_msgs / sizeof *pq_oom_msgs; i++)
        if (msg == pq_oom_msgs[i]) return true;
    return false;
}
static ray_t* pq_error(const char* msg) { return ray_error(pq_msg_oom(msg) ? "oom" : "parquet", "%s", msg); }
/* A value no symbol holds (table/sym.h): a failed intern of strings, one
 * with a NUL byte among them, is this refusal, not an allocation's failure. */
static const char PQ_SYM_NUL[] = "a value holds a NUL byte, which a symbol cannot; read the column as STR";
static bool pq_any_nul(const char* const* strs, const size_t* lens, int64_t n) {
    for (int64_t i = 0; i < n; i++) if (ray_sym_has_nul(strs[i], lens[i])) return true;
    return false;
}

/* An LZ77 match: n bytes at d copied from d-off, 0 < off <= bytes already
 * written. Only initialized, nonoverlapping spans are copied; a repeat
 * shorter than the match doubles its span, so libc's vector copy applies. */
static void pq_copy_match(uint8_t* d, size_t off, size_t n) {
    size_t copied = 0;
    while (copied < n) {
        size_t step = n-copied < off ? n-copied : off;
        memcpy(d+copied,d+copied-off,step);
        copied += step;
        if (copied >= off) off += off;
    }
}

bool ray_parquet_snappy(const uint8_t* src, size_t len, uint8_t* dst, size_t size) {
    pq_cur c = {src, src+len, false}; uint64_t expected = pq_var(&c); size_t at = 0;
    if (c.bad || expected != size) return false;
    while (c.p < c.end && at < size) {
        uint8_t tag = pq_byte(&c); size_t n, off;
        if (!(tag&3)) {
            n = tag>>2;
            if (n < 60) n++;
            else {
                unsigned nb = (unsigned)n-59; const uint8_t* p;
                if (!pq_take(&c, nb, &p)) return false;
                uint32_t x = 0;
                for (unsigned i = 0; i < nb; i++) x |= (uint32_t)p[i] << (8*i);
                n = (size_t)x+1;
            }
            const uint8_t* p;
            if (n > size-at || !pq_take(&c, n, &p)) return false;
            memcpy(dst+at, p, n); at += n;
        } else {
            if ((tag&3) == 1) { n = 4+((tag>>2)&7); off = ((size_t)(tag&224)<<3) | pq_byte(&c); }
            else {
                const uint8_t* p; unsigned nb = (tag&3) == 2 ? 2 : 4;
                if (!pq_take(&c, nb, &p)) return false;
                off = nb == 2 ? (size_t)p[0] | (size_t)p[1]<<8 : pq_u32(p);
                n = 1+(tag>>2);
            }
            if (c.bad || !off || off > at || n > size-at) return false;
            pq_copy_match(dst+at,off,n);
            at += n;
        }
    }
    return !c.bad && at == size && c.p == c.end;
}

/* A literal or match length that continues in extra bytes: 255 adds on and
 * asks for another byte, anything less ends it. A length above a page
 * (PQ_MAX_PAGE) cannot be valid and is refused as it grows, so the sum never
 * wraps, whatever the width of size_t. */
static bool pq_lz4_extend(const uint8_t** ip, const uint8_t* end, size_t* n) {
    uint8_t b;
    do {
        if (*ip == end) return false;
        b = *(*ip)++;
        *n += b;
        if (*n > PQ_MAX_PAGE) return false;
    } while (b == 255);
    return true;
}

/* Raw LZ4 block (Parquet LZ4_RAW), lz4_Block_format.md: sequences of a token
 * (literal count in the high nibble, match length - 4 in the low one, 15
 * continuing in extra bytes), the literals, a 2-byte little-endian offset
 * and the match; the last sequence holds literals only. Exact input and
 * output lengths required, like ray_parquet_snappy. */
bool ray_parquet_lz4(const uint8_t* src, size_t len, uint8_t* dst, size_t size) {
    if (!len) return !size;
    const uint8_t* ip = src, *end = src+len; size_t at = 0;
    for (;;) {
        if (ip == end) return false;
        unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15 && !pq_lz4_extend(&ip,end,&lit)) return false;
        if (lit > (size_t)(end-ip) || lit > size-at) return false;
        if (lit) memcpy(dst+at,ip,lit);
        ip += lit; at += lit;
        if (ip == end) return at == size;
        if (end-ip < 2) return false;
        size_t off = (size_t)ip[0] | (size_t)ip[1] << 8, n = token & 15;
        ip += 2;
        if (n == 15 && !pq_lz4_extend(&ip,end,&n)) return false;
        n += 4;
        if (!off || off > at || n > size-at) return false;
        pq_copy_match(dst+at,off,n);
        at += n;
    }
}

/* Parquet's deprecated LZ4 codec (5): Hadoop's framing, a big-endian
 * uncompressed size and a big-endian compressed size before each raw block,
 * repeated to the end of the page. One compressed chunk per frame only: the
 * framing also allows several [compressed size][chunk] pairs under one
 * uncompressed size (a write larger than the writer's buffer), but the size
 * each chunk decodes to is not stored, so that needs a decoder that returns
 * the length it produced. Such a frame is refused (pq_lz4_multichunk names it). */
bool ray_parquet_lz4_hadoop(const uint8_t* src, size_t len, uint8_t* dst, size_t size) {
    size_t at = 0;
    while (len) {
        if (len < 8) return false;
        size_t usize = (size_t)pq_be32(src), csize = (size_t)pq_be32(src+4);
        src += 8; len -= 8;
        if (csize > len || usize > size-at || !ray_parquet_lz4(src,csize,dst+at,usize)) return false;
        at += usize; src += csize; len -= csize;
    }
    return at == size;
}

/* Does this look like a frame of several chunks: the first chunk ends short
 * of the page and another [compressed size][chunk] pair fills it exactly? */
static bool pq_lz4_multichunk(const uint8_t* src, size_t len) {
    if (len < 12) return false;
    size_t csize = (size_t)pq_be32(src+4);
    if (csize > len-12) return false;
    size_t rest = len-8-csize;   /* >= 4 */
    return (size_t)pq_be32(src+8+csize) == rest-4 && rest > 4;
}

/* Page and dictionary compression by Parquet's CompressionCodec: 0 none,
 * 1 Snappy, 5 LZ4 (Hadoop framing, with the raw block some writers store
 * under that name accepted too), 7 LZ4_RAW. */
#define PQ_MULTICHUNK_ERR "LZ4 page is a multi-chunk Hadoop frame (not supported)"
/* A page that failed to read: an allocation's failure as oom (pq_msg_oom),
 * a multi-chunk LZ4 frame by name, else `msg` about its bytes. */
#define PQ_PAGE_ERR(c, msg) ((c)->oom ? PQ_OOM_PAGE : (c)->sym_nul ? PQ_SYM_NUL : \
                             (c)->lz4_multichunk ? PQ_MULTICHUNK_ERR : (msg))
#define PQ_CODEC_ERR "unsupported compression codec (supported: uncompressed, Snappy, LZ4)"
static bool pq_codec_supported(int64_t codec) { return codec == 0 || codec == 1 || codec == 5 || codec == 7; }
static bool pq_decompress(int codec, const uint8_t* src, size_t len, uint8_t* dst, size_t size) {
    switch (codec) {
    case 1: return ray_parquet_snappy(src,len,dst,size);
    case 5: return ray_parquet_lz4_hadoop(src,len,dst,size) || ray_parquet_lz4(src,len,dst,size);
    case 7: return ray_parquet_lz4(src,len,dst,size);
    default: return false;
    }
}

/* Hybrid RLE/bit-packed streams, resumed across batch boundaries. */
typedef struct {
    pq_cur c;
    uint64_t left, bit;
    const uint8_t* packed;
    uint32_t value;
    unsigned width;
} pq_rle;
/* DELTA_BINARY_PACKED decode state. The raw code stays in c->encoding; this
 * state is reset at every data page and advances one value at a time. */
typedef struct {
    pq_cur c;                 /* the value stream, advanced as bodies are taken */
    const uint8_t* widths;    /* the current block's miniblock width bytes */
    const uint8_t* body;      /* the current miniblock body */
    uint64_t block_size, miniblocks, per_block;
    uint64_t total, read;     /* header count, values produced */
    uint64_t block_left;      /* deltas left in this block */
    uint64_t mini;            /* next miniblock in this block */
    uint64_t body_left, bit;  /* position in the current miniblock body */
    int64_t last, min_delta;
    unsigned width;
    bool active;
} pq_delta;
static bool pq_rle_next(pq_rle* r, uint32_t* out) {
    if (!r->left) {
        uint64_t h = pq_var(&r->c);
        if (r->c.bad || !h || r->width > 32) return false;
        if (h&1) {
            uint64_t groups = h>>1;
            if (!groups || groups > INT32_MAX/8) return false;
            r->left = groups*8; r->bit = 0;
            if (!pq_take(&r->c, groups*r->width, &r->packed)) return false;
        } else {
            r->left = h>>1; r->packed = NULL; r->value = 0;
            if (r->left > INT32_MAX) return false;
            for (unsigned i = 0; i < (r->width+7)/8; i++) r->value |= (uint32_t)pq_byte(&r->c)<<(8*i);
            if (r->c.bad || (r->width < 32 && r->value >= (UINT32_C(1)<<r->width))) return false;
        }
    }
    if (r->packed) {
        uint64_t v = 0; unsigned shift = (unsigned)(r->bit&7);
        unsigned nb = (shift+r->width+7)/8;
        for (unsigned i = 0; i < nb; i++) v |= (uint64_t)r->packed[r->bit/8+i]<<(8*i);
        *out = (uint32_t)((v>>shift) & (r->width == 32 ? UINT32_MAX : (UINT32_C(1)<<r->width)-1));
        r->bit += r->width;
    } else *out = r->value;
    r->left--; return true;
}
/* A page's stream is complete once its values are taken: every byte read
 * and no run left over, except the rest of a final bit-packed run, whose
 * bytes were all inside the stream when it began (pq_take).  The format
 * lets a writer pad that run to its whole length, any number of groups,
 * so its unused values are ignored (#1658).  An RLE run longer than the
 * values, a run of no values (pq_rle_next) and any run after the values
 * are complete stay refused. */
static bool pq_rle_done(const pq_rle* r) {
    return !r->c.bad && r->c.p == r->c.end && (!r->left || r->packed);
}
#if defined(DEBUG)
/* Test seams for the certification phase: the nth coarse checkpoint from now
 * on requests an interrupt (0 disables), and the last scan's certified level
 * count lets a test verify the scan stopped early. Debug builds only. */
static _Atomic(int64_t) g_cert_interrupt_after;
static _Atomic(int64_t) g_cert_levels;
void ray_parquet_test_cert_interrupt_after(int64_t nth) {
    atomic_store_explicit(&g_cert_interrupt_after,nth,memory_order_relaxed);
}
int64_t ray_parquet_test_cert_levels(void) {
    return atomic_load_explicit(&g_cert_levels,memory_order_relaxed);
}
/* Test seams for the DELTA value phase: the nth coarse checkpoint from now
 * on requests an interrupt (0 disables), and the last interrupted phase's
 * decoded count shows how far it ran. Debug builds only. */
static _Atomic(int64_t) g_delta_interrupt_after;
static _Atomic(int64_t) g_delta_values;
void ray_parquet_test_delta_interrupt_after(int64_t nth) {
    atomic_store_explicit(&g_delta_interrupt_after,nth,memory_order_relaxed);
}
int64_t ray_parquet_test_delta_values(void) {
    return atomic_load_explicit(&g_delta_values,memory_order_relaxed);
}
#endif
/* Every one of the next `n` definition levels is present. The cursor advances
 * exactly as pq_rle_next would; the caller restores its saved copy on false.
 * Coarse checkpoints bound the scan's work between interrupts; an interrupted
 * scan reports through the reader's error path. */
static const char* pq_levels_present(pq_rle* defs, int64_t n, bool* all) {
    int64_t i = 0;
    for (; i < n; i++) {
        if (!(i & 4095)) {
            if (ray_interrupted()) {
#if defined(DEBUG)
                atomic_store_explicit(&g_cert_levels,i,memory_order_relaxed);
#endif
                return "scan interrupted";
            }
#if defined(DEBUG)
            int64_t k = atomic_load_explicit(&g_cert_interrupt_after,memory_order_relaxed);
            while (k > 0 && !atomic_compare_exchange_weak(&g_cert_interrupt_after,&k,k-1)) {}
            if (k == 1) ray_request_interrupt();
#endif
        }
        uint32_t present;
        if (!pq_rle_next(defs,&present) || present != 1) {
#if defined(DEBUG)
            atomic_store_explicit(&g_cert_levels,i,memory_order_relaxed);
#endif
            *all = false;
            return NULL;
        }
    }
#if defined(DEBUG)
    atomic_store_explicit(&g_cert_levels,n,memory_order_relaxed);
#endif
    *all = true;
    return NULL;
}

typedef struct {
    int64_t name;
    int physical, optional, converted, type;
    int tlen;       /* FIXED_LEN_BYTE_ARRAY: bytes per value */
    int leaves;     /* leaf column chunks per row group (1 unless nested) */
    int64_t scale; /* TIMESTAMP multiplier to ns */
    double dec_div; /* DECIMAL: 10^scale, the divisor of the stored integer */
    bool native_symbol, strict;
    const char* refusal; /* why the column cannot be read, else NULL */
    ray_sym_domain_t* import_domain; /* borrowed from import or scan owner */
} pq_schema;
typedef struct { const uint8_t* p; uint32_t n; } pq_string;
typedef struct {
    const char* strings[8192];
    size_t lengths[8192];
    size_t aoffs[8192];      /* DELTA_BYTE_ARRAY: offsets into the column arena */
    uint64_t hashes[8192];   /* ray_hash_bytes, all 64 bits */
    int64_t ids[8192], positions[8192];
} pq_symbol_scratch;
typedef struct {
    pq_span metadata;
    pq_cur chunk, values;
    pq_rle defs, ids;
    uint8_t *page, *dict;
    size_t page_cap, dict_cap;
    pq_string* strings;
    int64_t* symbol_ids;
    pq_symbol_scratch* symbols;
    int64_t dict_count, page_left, chunk_left, page_nulls, expected_nulls, pages_skipped;
    uint64_t bool_bit;
    int codec, encoding;
    bool have_dict, optional;
    bool lz4_multichunk;   /* the last page failed to unpack and looks like a multi-chunk LZ4 frame */
    bool oom;              /* the last page failed for an allocation, not for its bytes (#1918) */
    bool sym_nul;          /* the last dictionary page holds a value no symbol holds (PQ_SYM_NUL) */
    bool bool_rle;   /* BOOLEAN values RLE-encoded (encoding 3), in `ids` */
    bool page_all_present; /* OPTIONAL PLAIN page whose definition levels are all present */
    bool dict_borrowed;    /* dict, strings and symbol_ids are a pq_shared_dict's, not freed here */
    struct pq_seed_list* seed;   /* the seeding's (pq_seed_read): strings collected, rows given entries */
    const uint32_t* pre;   /* the chunk's rows' positions, seeded (pq_shared_dict.rows): copied, no page read */
    uint64_t arena_limit; /* the DELTA_BYTE_ARRAY collection arena's ceiling (pq_arena_limit) */
    pq_delta delta;
    /* DELTA_LENGTH_BYTE_ARRAY and DELTA_BYTE_ARRAY state, reset at every data
     * page.  `dlen` holds the lengths (DLBA) or the suffix lengths (DBA),
     * `dpre` the DBA prefix lengths; `payload` walks the concatenated bytes.
     * `rebuild` is the cursor's previous-value buffer for DBA (the returned
     * batch owns its own copy); `sym_arena` holds one collection's direct
     * symbol copies, because the 8,192 collected pointers cannot all point
     * at `rebuild`. */
    pq_delta dlen, dpre;
    pq_cur payload;
    const uint8_t *payload_start, *suffix_start;
    uint8_t* rebuild;
    size_t rebuild_cap, rebuild_len;
    uint64_t rebuild_total; /* this page's reconstructed bytes, capped at PQ_MAX_PAGE */
    uint8_t* sym_arena;
    size_t sym_arena_cap, sym_arena_len;
    size_t last_aoff;       /* the previous value's copy in sym_arena */
    bool last_aoff_valid;
    int str_delta;       /* 0, or the page's DELTA byte-array code (6, 7) */
} pq_column;

#define PQ_DELTA_SUPPORTED "unsupported value encoding (supported: plain, dictionary, RLE booleans, delta binary packed, delta length byte array, delta byte array)"
/* Read one value from the page's DELTA_BINARY_PACKED stream, reconstructing
 * the two's-complement wrapping values of the physical type.  The stream is
 * consumed lazily: only the miniblocks whose values are asked for are read.
 * Coarse checkpoints every 4096 values bound the work between interrupts.
 *
 * A writer may encode an INT32 stream in 64-bit arithmetic (its min delta and
 * bit widths then exceed 32 bits), so every value is reconstructed in 64 bits
 * and an INT32 or byte-array value truncates to 32 bits, as the format's
 * wrapping arithmetic requires. */
static const char* pq_delta_next(pq_delta* d, const pq_schema* s, int64_t* out) {
    if (d->read >= d->total) return "delta value count exceeds the stream header";
    if (!(d->read & 4095)) {
        if (ray_interrupted()) return "scan interrupted";
#if defined(DEBUG)
        int64_t k = atomic_load_explicit(&g_delta_interrupt_after,memory_order_relaxed);
        while (k > 0 && !atomic_compare_exchange_weak(&g_delta_interrupt_after,&k,k-1)) {}
        if (k == 1) ray_request_interrupt();
#endif
        if (ray_interrupted()) {
#if defined(DEBUG)
            atomic_store_explicit(&g_delta_values,d->read,memory_order_relaxed);
#endif
            return "scan interrupted";
        }
    }
    if (d->read++ == 0) { *out = d->last; return NULL; }
    if (!d->block_left) {
        d->min_delta = pq_int(&d->c);
        if (d->c.bad) return "truncated delta block header";
        if (!pq_take(&d->c,d->miniblocks,&d->widths)) return "truncated delta miniblock widths";
        d->block_left = d->block_size; d->mini = 0; d->body_left = 0;
    }
    if (!d->body_left) {
        if (d->mini >= d->miniblocks) return "truncated delta miniblock";
        d->width = d->widths[d->mini++];
        if (d->width > 64) return "invalid delta bit width";
        uint64_t bytes = ((uint64_t)d->width*d->per_block + 7)/8;
        if (!pq_take(&d->c,bytes,&d->body)) return "truncated delta miniblock";
        d->body_left = d->per_block; d->bit = 0;
    }
    uint64_t rem = 0;
    if (d->width) {
        const uint8_t* p = d->body + (d->bit >> 3);
        unsigned off = (unsigned)(d->bit & 7);
        unsigned nb = (off + d->width + 7)/8;
        uint64_t lo = 0;
        for (unsigned i = 0; i < nb && i < 8; i++) lo |= (uint64_t)p[i] << (8*i);
        rem = lo >> off;
        if (nb > 8) rem |= (uint64_t)p[8] << (64 - off);
        if (d->width < 64) rem &= (UINT64_C(1) << d->width) - 1;
    }
    d->bit += d->width; d->body_left--; d->block_left--;
    uint64_t delta = (uint64_t)d->min_delta + rem;
    uint64_t v = (uint64_t)d->last + delta;
    d->last = (s->physical == 1 || s->physical == 6) ? (int32_t)(uint32_t)v : (int64_t)v;
    *out = d->last;
    return NULL;
}
/* The page's stream header: block size, miniblock count, total value count
 * and the first value. The bodies are read on demand. */
static const char* pq_delta_init(pq_delta* d, const pq_schema* s, pq_cur* v) {
    memset(d,0,sizeof(*d));
    d->c = *v;
    uint64_t block = pq_var(&d->c), minis = pq_var(&d->c), total = pq_var(&d->c);
    d->last = pq_int(&d->c);
    if (d->c.bad) return "truncated delta header";
    if (!block || block % 128 || block > INT32_MAX || !minis || minis > block ||
        block % minis || !(block/minis) || (block/minis) % 32) return "invalid delta block size";
    d->block_size = block; d->miniblocks = minis; d->per_block = block/minis;
    d->total = total; d->active = true;
    if (s->physical != 1 && s->physical != 2 && s->physical != 6) return PQ_DELTA_SUPPORTED;
    return NULL;
}
/* Page exhaustion: the decoded count is the header's total (the present
 * values), and the stream ends at the page boundary after the permitted
 * miniblock padding. */
static const char* pq_delta_done(pq_column* c) {
    pq_delta* d = &c->delta;
    if (!d->active) return NULL;
    c->values = d->c;
    if (d->read != d->total)
        return d->read < d->total ? "truncated delta values" : "delta value count exceeds the stream header";
    if (c->values.p != c->values.end) return "excess delta values";
    return NULL;
}
static bool pq_reserve(uint8_t** buf, size_t* cap, size_t n);
/* A DELTA byte-array data page. The page-local walk locates the payload
 * bytes (the lengths streams end where the payload begins), then both
 * streams are reset and decoded lazily, one value per present row. The walk
 * is interruptible through pq_delta_next's 4,096-value checkpoints and is
 * bounded by the page's row count. */
static const char* pq_str_delta_page(pq_column* c, const pq_schema* s, int enc, int64_t count) {
    pq_cur start = c->values, suffix = start;
    const char* err = NULL;
    int64_t x;
    if (s->physical != 6) return PQ_DELTA_SUPPORTED;
    if (enc == 7) {
        err = pq_delta_init(&c->dpre,s,&start);
        if (err) return err;
        if (c->dpre.total > (uint64_t)count) return "invalid delta length count";
        for (uint64_t i = 0; i < c->dpre.total && !err; i++) {
            err = pq_delta_next(&c->dpre,s,&x);
            if (!err && x < 0) err = "invalid delta length";
        }
        if (err) return err;
        suffix = c->dpre.c;
    }
    err = pq_delta_init(&c->dlen,s,&suffix);
    if (err) return err;
    if (c->dlen.total > (uint64_t)count ||
        (enc == 7 && c->dlen.total != c->dpre.total)) return "invalid delta length count";
    for (uint64_t i = 0; i < c->dlen.total && !err; i++) {
        err = pq_delta_next(&c->dlen,s,&x);
        if (!err && x < 0) err = "invalid delta length";
    }
    if (err) return err;
    c->payload = c->dlen.c;
    c->payload.end = start.end;
    if (c->payload.p > c->payload.end) return "invalid delta length count";
    c->payload_start = c->payload.p;
    c->suffix_start = enc == 7 ? suffix.p : NULL;
    /* Re-read the streams one value at a time: the walk above consumed them. */
    if (enc == 7) {
        err = pq_delta_init(&c->dpre,s,&start);
        if (!err) err = pq_delta_init(&c->dlen,s,&suffix);
    } else err = pq_delta_init(&c->dlen,s,&start);
    if (err) return err;
    c->str_delta = enc; c->rebuild_len = 0; c->rebuild_total = 0;
    return NULL;
}
/* One present value from the page's streams: a DLBA length plus payload
 * slice, or a DBA prefix plus suffix reconstruction.  The returned pointer
 * is page- or cursor-owned; callers copy it into their own storage.  `same`
 * reports that the value equals the previous one (the whole previous value as
 * its prefix, no suffix), so a caller holding that copy need not make
 * another. */
static const char* pq_str_delta_next(pq_column* c, const pq_schema* s, const uint8_t** p, uint32_t* len, bool* same) {
    int64_t x;
    const char* err;
    if (same) *same = false;
    if (c->str_delta == 6) {
        err = pq_delta_next(&c->dlen,s,&x);
        if (err) return err;
        if (x < 0) return "invalid delta length";
        uint64_t n = (uint64_t)x;
        if (n > (uint64_t)(c->payload.end - c->payload.p)) return "delta length exceeds the page";
        *p = c->payload.p; *len = (uint32_t)n;
        c->payload.p += n;
        return NULL;
    }
    /* DBA: the prefix lengths are the first stream, the suffix lengths the
     * second (a DELTA_LENGTH_BYTE_ARRAY stream over the suffixes). */
    int64_t pre, suf;
    err = pq_delta_next(&c->dpre,s,&pre);
    if (err) return err;
    err = pq_delta_next(&c->dlen,s,&suf);
    if (err) return err;
    if (pre < 0 || suf < 0) return "invalid delta length";
    if ((uint64_t)pre > c->rebuild_len) return "delta prefix exceeds the previous value";
    uint64_t n = (uint64_t)pre + (uint64_t)suf;
    bool repeated = (uint64_t)pre == c->rebuild_len && !suf;
    if ((uint64_t)suf > (uint64_t)(c->payload.end - c->payload.p))
        return "delta length exceeds the page";
    /* A page's prefix expansion is its reconstructed total, which gets the
     * same bound a PLAIN page's decoded size has. */
    c->rebuild_total += n;
    if (c->rebuild_total > PQ_MAX_PAGE)
        return "delta byte array page expands past the 64 MiB page limit";
    if (!pq_reserve(&c->rebuild,&c->rebuild_cap,(size_t)n)) return PQ_OOM_DELTA_REBUILD;
    if (suf) memcpy(c->rebuild + pre,c->payload.p,(size_t)suf);
    c->payload.p += suf; c->rebuild_len = (size_t)n;
    if (same) *same = repeated;
    *p = c->rebuild; *len = (uint32_t)n;
    return NULL;
}
/* Page exhaustion for the byte-array codecs: both streams consumed exactly,
 * the payload walked exactly, and the counts match the present rows. */
static const char* pq_str_delta_done(pq_column* c) {
    if (c->dlen.c.bad) return "truncated delta values";
    if (c->dlen.read != c->dlen.total)
        return c->dlen.read < c->dlen.total ? "truncated delta values" : "delta value count exceeds the stream header";
    if (c->str_delta == 7 && c->dpre.read != c->dpre.total)
        return c->dpre.read < c->dpre.total ? "truncated delta values" : "delta value count exceeds the stream header";
    if (c->dlen.c.p != c->payload_start) return "truncated delta values";
    if (c->str_delta == 7 && c->dpre.c.p != c->suffix_start) return "truncated delta values";
    if (c->payload.p != c->payload.end) return "excess delta values";
    return NULL;
}
/* The direct symbol read's collection arena: one collected batch of
 * reconstructed DELTA_BYTE_ARRAY values, copied because their pointers must
 * all survive until interning and a single rebuild buffer cannot provide
 * that.  Its ceiling is the string pool's own (PQ_POOL_MAX) but no more than
 * a sixteenth of the memory the engine was given (ray_heap_mem_budget: the
 * -m budget when the user set one, else the machine's limit): prefix
 * expansion makes a valid page decode to a collection far larger than the
 * page's encoded size, so the growth follows what the user allowed the
 * engine to use, not the format's ceiling alone (review probe: one long
 * suffix, then thousands of prefix-only rows).  The cap is per column cursor
 * and resets with each row group; the vocabulary curb below divides the
 * machine limit instead, so the two sixteenths agree only when -m is unset.
 * PQ_ARENA_MIN keeps a budget below 16 bytes from returning 0, which the
 * arena would otherwise read as unset. */
static uint64_t pq_arena_limit(void) {
    int64_t budget = ray_heap_mem_budget();
    if (budget <= 0) return PQ_POOL_MAX;
    uint64_t cap = (uint64_t)budget/16;
    if (cap < PQ_ARENA_MIN) cap = PQ_ARENA_MIN;
    return cap > PQ_POOL_MAX ? PQ_POOL_MAX : cap;
}
static bool pq_reserve_arena(uint8_t** buf, size_t* cap, uint64_t limit, size_t n) {
    if (n > limit) return false;
    if (!n) n = 1;
    if (n <= *cap) return true;
    size_t nc = *cap ? *cap : 4096;
    while (nc < n) nc = nc > (size_t)limit/2 ? (size_t)limit : nc*2;
    void* p = ray_realloc_raw(*buf, nc);
    if (!p) return false;
    *buf = p; *cap = nc; return true;
}
/* One reconstructed DBA value copied into that arena.  The floor makes a
 * stored limit always at least PQ_ARENA_MIN, so it is authoritative. */
static const char* pq_sym_arena_put(pq_column* c, const uint8_t* p, uint32_t len, size_t* off) {
    uint64_t limit = c->arena_limit;
    if ((uint64_t)c->sym_arena_len + len > limit) return "delta byte array expansion exceeds the memory budget";
    if (!pq_reserve_arena(&c->sym_arena,&c->sym_arena_cap,limit,c->sym_arena_len + len)) return PQ_OOM_SYM_SCRATCH;
    *off = c->sym_arena_len;
    if (len) memcpy(c->sym_arena + c->sym_arena_len,p,len);
    c->sym_arena_len += len;
    return NULL;
}
/* A cursor is used by one decoder at a time. Flush each PLAIN batch before
 * advancing pages, so dictionary decoding may reuse the same heap scratch. */
static pq_symbol_scratch* pq_symbols(pq_column* c) {
    if (!c->symbols) c->symbols = ray_alloc_raw(sizeof(*c->symbols));
    return c->symbols;
}
/* A symbol column chunk with PLAIN pages as the seeding reads it
 * (pq_seed_read_values): every string the decoder meets, in order (its
 * dictionary page's entries, then its rows'), each with the position its
 * domain already gives it (looked up without the domain's lock), or -1 and
 * its bytes copied out of the page for the in-order interning
 * (pq_seed_intern), which gives repeats their first one's position. */
typedef struct pq_seed_list {
    char* bytes; size_t used, bcap;
    uint64_t* off; uint64_t* hash; uint32_t* len; int64_t* pos;
    int64_t n, cap;
    ray_sym_domain_t* dom;
} pq_seed_list;
static void pq_seed_list_free(pq_seed_list* l) {
    ray_free_raw(l->bytes); ray_free_raw(l->off); ray_free_raw(l->hash); ray_free_raw(l->len); ray_free_raw(l->pos);
    memset(l,0,sizeof(*l));
}
/* Up to 8192 strings met, in order; entry: each one's entry. */
static bool pq_seed_add(pq_seed_list* l, int64_t n, const char* const* strs, const size_t* lens, const uint64_t* hashes,
                        int64_t* entry) {
    if (l->n+n > l->cap) {
        int64_t cap = l->cap ? l->cap : 8192;
        while (cap < l->n+n) cap *= 2;
        uint64_t* off = ray_alloc_raw((size_t)cap*sizeof(*off)); uint64_t* hash = ray_alloc_raw((size_t)cap*sizeof(*hash));
        uint32_t* len = ray_alloc_raw((size_t)cap*sizeof(*len)); int64_t* pos = ray_alloc_raw((size_t)cap*sizeof(*pos));
        if (!off || !hash || !len || !pos) { ray_free_raw(off); ray_free_raw(hash); ray_free_raw(len); ray_free_raw(pos); return false; }
        if (l->n) {
            memcpy(off,l->off,(size_t)l->n*sizeof(*off)); memcpy(hash,l->hash,(size_t)l->n*sizeof(*hash));
            memcpy(len,l->len,(size_t)l->n*sizeof(*len)); memcpy(pos,l->pos,(size_t)l->n*sizeof(*pos));
        }
        ray_free_raw(l->off); ray_free_raw(l->hash); ray_free_raw(l->len); ray_free_raw(l->pos);
        l->off = off; l->hash = hash; l->len = len; l->pos = pos; l->cap = cap;
    }
    int64_t* found = l->pos+l->n;
    if (!ray_sym_domain_find_batch64(l->dom,n,strs,lens,hashes,found))
        for (int64_t i = 0; i < n; i++) found[i] = -1;
    size_t need = 0;
    for (int64_t i = 0; i < n; i++) {
        if (strs[i] && lens[i] > UINT32_MAX) return false;
        if (found[i] < 0 && strs[i]) need += lens[i];
    }
    if (l->used+need > l->bcap) {
        size_t cap = l->bcap ? l->bcap : 1 << 16;
        while (cap < l->used+need) cap *= 2;
        char* b = ray_alloc_raw(cap);
        if (!b) return false;
        if (l->used) memcpy(b,l->bytes,l->used);
        ray_free_raw(l->bytes); l->bytes = b; l->bcap = cap;
    }
    for (int64_t i = 0; i < n; i++) {
        int64_t e = l->n+i;
        size_t len = strs[i] ? lens[i] : 0;
        l->len[e] = (uint32_t)len; l->hash[e] = hashes[i]; l->off[e] = l->used;
        if (found[i] < 0 && len) { memcpy(l->bytes+l->used,strs[i],len); l->used += len; }
        entry[i] = e;
    }
    l->n += n;
    return true;
}
/* A cursor's budget-derived state, set when the reader (or a forked reader)
 * is created: the DELTA_BYTE_ARRAY arena's ceiling. */
static void pq_cursor_budget(pq_column* c) {
    c->arena_limit = pq_arena_limit();
}
typedef struct { int64_t lo, hi; } pq_interval;
struct ray_parquet {
    uint8_t* map;
    size_t size, data_end;
    pq_schema* schema;
    pq_span* groups;
    int32_t *selected;
    pq_column* cursors;
    ray_sym_domain_t* scan_domain;
    ray_t* text_pattern;
    int64_t text_pos;
    int64_t ncols, nleaves, ngroups, nselected, noutput, rows, group, group_left, batch_rows;
    int64_t group_batch;  /* batch_rows, capped for this group's STR columns */
    int64_t filter_pos, filter_lo, filter_hi, skipped;
    pq_interval* excluded;
    int64_t nexcluded, exclude_pos, group_rows, bloom_skipped, parallel_batches;
    bool failed, emitted, borrowed, filter_nulls;
    uint8_t compress;     /* the import's compress option (ray_compress_t; 0 = absent) */
    bool symcol;          /* a symbol file per column (symfile 'column) */
    bool symfile;         /* the import gave a symfile option */
    bool reproducible;    /* the import's reproducible option: chunks with PLAIN pages seeded too (#1706) */
};
static bool pq_reserve(uint8_t** buf, size_t* cap, size_t n) {
    if (n > PQ_MAX_PAGE) return false;
    if (!n) n = 1;
    if (n <= *cap) return true;
    size_t nc = *cap ? *cap : 4096;
    while (nc < n) nc *= 2;
    void* p = ray_realloc_raw(*buf, nc);
    if (!p) return false;
    *buf = p; *cap = nc; return true;
}
static bool pq_utf8(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n;) {
        uint32_t c = p[i++]; unsigned more; uint32_t min;
        if (c < 0x80) continue;
        if (c >= 0xc2 && c <= 0xdf) { more = 1; min = 0x80; c &= 31; }
        else if (c >= 0xe0 && c <= 0xef) { more = 2; min = 0x800; c &= 15; }
        else if (c >= 0xf0 && c <= 0xf4) { more = 3; min = 0x10000; c &= 7; }
        else return false;
        if (more > n-i) return false;
        while (more--) { uint8_t b = p[i++]; if ((b&0xc0) != 0x80) return false; c = (c<<6)|(b&63); }
        if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return false;
    }
    return true;
}
bool ray_parquet_utf8_valid(const uint8_t* p, size_t n) { return pq_utf8(p,n); }
/* Bytes of one PLAIN value of a fixed-width column (and of a dictionary entry). */
/* A column read as strings (a byte-array DECIMAL is read as numbers). */
#define PQ_STRCOL(s) ((s)->physical == 6 && (s)->type == RAY_STR)
static size_t pq_width(const pq_schema* s) {
    return s->physical == 7 ? (size_t)s->tlen : s->physical == 1 || s->physical == 4 ? 4 : 8;
}
/* A DECIMAL stored on a byte array (FIXED_LEN_BYTE_ARRAY or BYTE_ARRAY). */
static bool pq_byte_decimal(const pq_schema* s) { return s->converted == 5 && (s->physical == 6 || s->physical == 7); }
/* The unscaled integer of a big-endian two's complement byte string of at most
 * 16 bytes, as the double nearest to it (ties to even), then divided by 10^scale.
 * The conversion is exact up to 2^53; the division is correctly rounded as well
 * when 10^scale is exact, which holds up to scale 22. */
static double pq_decimal_bytes(const uint8_t* p, size_t n, double div) {
    unsigned __int128 u = n && (p[0]&0x80) ? ~(unsigned __int128)0 : 0;
    for (size_t i = 0; i < n; i++) u = u<<8 | p[i];     /* sign-extended to 128 bits */
    bool neg = n && (p[0]&0x80);
    if (neg) u = ~u+1;                                   /* the magnitude, 2^127 included */
    double m;
    if (u>>64 == 0) m = (double)(uint64_t)u;
    else {
        int bits = 128-(int)(u>>64 ? __builtin_clzll((uint64_t)(u>>64)) : 64+__builtin_clzll((uint64_t)u));
        int sh = bits-53;                                /* keep 53 bits, round to nearest even */
        uint64_t mant = (uint64_t)(u>>sh);
        bool half = (u>>(sh-1))&1, sticky = (u & (((unsigned __int128)1<<(sh-1))-1)) != 0;
        if (half && (sticky || (mant&1))) mant++;
        m = ldexp((double)mant, sh);                     /* mant <= 2^53: exact */
    }
    return (neg ? -m : m) / div;
}
static bool pq_schema_type(pq_schema* s, pq_span* f) {
    int64_t phys, rep;
    if (!pq_num(f[1], &phys) || !pq_num(f[3], &rep) || f[5].type) return false;
    s->physical = (int)phys; s->optional = rep == 1; s->leaves = 1;
    s->tlen = (int)pq_get(f[2], -1);
    if (rep < 0 || rep > 2) return false;
    if (rep == 2) { s->refusal = "repeated column"; return false; }
    s->converted = (int)pq_get(f[6], -1); s->scale = 1; s->dec_div = 1;
    int64_t dscale = pq_get(f[7], -1), dprec = pq_get(f[8], -1); /* DECIMAL annotation */
    switch (phys) {
    case 0: s->type = rep ? RAY_I16 : RAY_BOOL; break;
    case 1: s->type = RAY_I32; break;
    case 2: s->type = RAY_I64; break;
    case 4: s->type = RAY_F32; break;
    case 5: s->type = RAY_F64; break;
    case 6: s->type = RAY_STR; break;
    case 3: s->refusal = "INT96 is not supported"; return false;
    case 7: s->type = RAY_STR; break;   /* read as a DECIMAL only, below */
    default: s->refusal = "unsupported physical type"; return false;
    }
    int conv = s->converted;
    if (f[10].type) {
        pq_span logical[20];
        if (!pq_fields(f[10], logical, 20)) return false;
        int found = 0;
        for (int i = 1; i < 20; i++) if (logical[i].type) { if (found) return false; found = i; }
        if (found == 1) conv = 0;
        else if (found == 6) conv = 6;
        else if (found == 10) {
            pq_span ints[3]; int64_t bits;
            if (!pq_fields(logical[10], ints, 3) || ints[1].type != 3 || ints[1].end-ints[1].p != 1) return false;
            bits = *ints[1].p;
            if (bits != 8 && bits != 16 && bits != 32 && bits != 64) return false;
            if (ints[2].type != 1 && ints[2].type != 2) return false;
            conv = (ints[2].type == 1 ? 15 : 11) + (bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : 3);
        } else if (found == 8) {
            pq_span ts[3], unit[4];
            if (!pq_fields(logical[8], ts, 3) || (ts[1].type != 1 && ts[1].type != 2) ||
                !pq_fields(ts[2], unit, 4) || phys != 2) return false;
            int units = !!unit[1].type + !!unit[2].type + !!unit[3].type;
            if (units != 1) return false;
            s->scale = unit[1].type ? 1000000 : unit[2].type ? 1000 : 1;
            conv = -2; s->type = RAY_TIMESTAMP;
        } else if (found == 5) {
            pq_span dec[3];
            if (!pq_fields(logical[5], dec, 3) || !pq_num(dec[1], &dscale) || !pq_num(dec[2], &dprec)) return false;
            conv = 5;
        } else return false;
    }
    if (phys == 7 && conv != 5) { s->refusal = "FIXED_LEN_BYTE_ARRAY is read as a DECIMAL only"; return false; }
    if (conv == 0) { if (phys != 6) return false; }
    else if (conv == 6) { if (phys != 1) return false; s->type = RAY_DATE; }
    else if (conv == 5) {
        /* DECIMAL reads as F64: the stored integer divided by 10^scale. On INT32
         * and INT64 that is one correctly rounded division of an exactly converted
         * integer, so exact up to 2^53; on a byte array the integer is first
         * rounded to the nearest double (pq_decimal_bytes). */
        bool bytes = phys == 6 || phys == 7;
        if (phys != 1 && phys != 2 && !bytes) { s->refusal = "DECIMAL is read on INT32, INT64, BYTE_ARRAY and FIXED_LEN_BYTE_ARRAY columns only"; return false; }
        if (dscale < 0 || dscale > dprec) { s->refusal = "DECIMAL scale must be between 0 and its precision"; return false; }
        if (dprec < 1 || dprec > (phys == 1 ? 9 : phys == 2 ? 18 : 38)) { s->refusal = "DECIMAL precision is beyond its physical type (9 digits on INT32, 18 on INT64, 38 on a byte array)"; return false; }
        if (phys == 7 && (s->tlen < 1 || s->tlen > 16)) { s->refusal = "DECIMAL on a FIXED_LEN_BYTE_ARRAY is read up to 16 bytes"; return false; }
        s->type = RAY_F64;
        char text[16]; snprintf(text, sizeof text, "1e%d", (int)dscale);
        s->dec_div = strtod(text, NULL);                /* the nearest double to 10^scale */
    } else if (conv == 9 || conv == 10) {
        if (phys != 2) return false;
        s->type = RAY_TIMESTAMP; s->scale = conv == 9 ? 1000000 : 1000;
    } else if (conv >= 11 && conv <= 18) {
        if (phys != (conv == 14 || conv == 18 ? 2 : 1)) return false;
        /* UINT64 reads as I64; a value above INT64_MAX has no native
         * representation and fails the read (pq_put_value, pq_u64_fits). */
        if (conv == 13) s->type = RAY_I64;
        else if (conv == 11 || conv == 15) s->type = RAY_I16;
        /* I16 annotation stays I32: preserve -32768 without a sentinel collision. */
    } else if (conv != -1 && conv != -2) return false;
    s->converted = conv;
    return true;
}
void ray_parquet_close(ray_parquet_t* r) {
    if (!r) return;
    if (r->cursors) for (int64_t i = 0; i < r->nselected; i++) {
        ray_free_raw(r->cursors[i].page);
        if (!r->cursors[i].dict_borrowed) {
            ray_free_raw(r->cursors[i].dict);
            ray_free_raw(r->cursors[i].strings); ray_free_raw(r->cursors[i].symbol_ids);
        }
        ray_free_raw(r->cursors[i].symbols);
        ray_free_raw(r->cursors[i].rebuild); ray_free_raw(r->cursors[i].sym_arena);
    }
    ray_free_raw(r->cursors); ray_free_raw(r->selected); ray_free_raw(r->excluded);
    if (!r->borrowed) {
        if (r->scan_domain) ray_sym_domain_release(r->scan_domain);
        if (r->text_pattern) ray_release(r->text_pattern);
        ray_free_raw(r->schema); ray_free_raw(r->groups);
        if (r->map) ray_vm_unmap_file(r->map, r->size);
    }
    ray_free_raw(r);
}
/* The error for selecting a column the reader cannot read, or NULL. */
static ray_t* pq_check_selected(const ray_parquet_t* r) {
    for (int64_t i = 0; i < r->nselected; i++) {
        const pq_schema* s = &r->schema[r->selected[i]];
        if (!s->refusal) continue;
        ray_t* name = ray_sym_str(s->name);
        return ray_error("parquet","column %s: %s",name ? ray_str_ptr(name) : "?",s->refusal);
    }
    return NULL;
}
/* Skip the schema elements below a group, counting its leaf columns. */
static bool pq_subtree(pq_cur* sc, unsigned depth, int64_t* leaves) {
    pq_span se, sf[11]; int64_t kids;
    if (depth > 32 || !pq_element(sc,12,&se) || !pq_fields(se,sf,11)) return false;
    if (!sf[5].type) { (*leaves)++; return true; }
    if (!pq_num(sf[5],&kids) || kids < 0 || kids > PQ_MAX_COLS) return false;
    for (int64_t k = 0; k < kids; k++) if (!pq_subtree(sc,depth+1,leaves)) return false;
    return true;
}
static ray_t* pq_open_impl(const char* path, ray_t* columns, int64_t batch_rows, ray_parquet_t** out, bool lenient);
ray_t* ray_parquet_open(const char* path, ray_t* columns, int64_t batch_rows, ray_parquet_t** out) {
    return pq_open_impl(path,columns,batch_rows,out,false);
}
/* `lenient`: columns the reader cannot read stay in the schema, marked with
 * their refusal, and selecting one is not an error here (the caller decides
 * which columns it reads, then calls pq_check_selected). */
static ray_t* pq_open_impl(const char* path, ray_t* columns, int64_t batch_rows, ray_parquet_t** out, bool lenient) {
    *out = NULL;
    if (batch_rows < 1 || batch_rows > PQ_BATCH) return pq_error("batch size must be 1..65536");
    if (columns && (columns->type != RAY_SYM || !columns->len)) return pq_error("columns must be a nonempty symbol vector");
    ray_parquet_t* r = ray_calloc_raw(sizeof(*r));
    if (!r) return ray_error("oom", NULL);
    const char* err = "invalid Parquet footer";
    r->batch_rows = batch_rows; r->group = -1; r->filter_pos = -1;
    r->map = ray_vm_map_file(path, &r->size);
    if (!r->map) { ray_parquet_close(r); return ray_error("io", "parquet: cannot map %s", path); }
    if (r->size < 12 || memcmp(r->map, "PAR1", 4) || memcmp(r->map+r->size-4, "PAR1", 4)) goto fail;
    uint32_t flen = pq_u32(r->map+r->size-8);
    if (flen > r->size-12 || flen > PQ_MAX_FOOTER) goto fail;
    r->data_end = r->size-8-flen;
    pq_span f[10];
    if (!pq_fields((pq_span){r->map+r->data_end,r->map+r->size-8,12}, f, 10) ||
        pq_get(f[1], -1) < 1 || !pq_num(f[3], &r->rows) || r->rows < 0 || f[2].type != 9 || f[4].type != 9 || f[8].type || f[9].type) goto fail;
    pq_cur sc = {f[2].p,f[2].end,false}; uint8_t st;
    uint64_t ns = pq_list(&sc, &st);
    if (sc.bad || st != 12 || ns < 2 || ns > 8*PQ_MAX_COLS) goto fail;
    pq_span root, sf[11];
    if (!pq_element(&sc, 12, &root) || !pq_fields(root,sf,11) || sf[1].type ||
        !pq_num(sf[5],&r->ncols) || r->ncols < 1 || r->ncols > PQ_MAX_COLS) goto fail;
    r->schema = ray_calloc_raw((size_t)r->ncols*sizeof(*r->schema));
    if (!r->schema) goto oom;
    err = "malformed schema";
    for (int64_t i = 0; i < r->ncols; i++) {
        pq_span se; const uint8_t* name; size_t len;
        if (!pq_element(&sc,12,&se) || !pq_fields(se,sf,11) || !pq_binary(sf[4],&name,&len) ||
            !len || len > 1024) goto fail;
        if (memchr(name,0,len)) { err = "a column name holds a NUL byte, which a symbol cannot"; goto fail; }
        pq_schema* col = &r->schema[i];
        if (sf[5].type) {            /* a group: list, map or struct; its leaves are skipped */
            int64_t kids, leaves = 0;
            if (!pq_num(sf[5],&kids) || kids < 1 || kids > PQ_MAX_COLS) goto fail;
            for (int64_t k = 0; k < kids; k++) if (!pq_subtree(&sc,1,&leaves)) goto fail;
            col->physical = -1; col->leaves = (int)leaves;
            int64_t conv = pq_get(sf[6],-1);
            col->refusal = conv == 3 ? "nested type LIST is not supported" :
                           conv == 1 || conv == 2 ? "nested type MAP is not supported" :
                           "nested type STRUCT is not supported";
        } else if (!pq_schema_type(col,sf)) {
            if (!col->refusal) col->refusal = "unsupported column type";
            col->leaves = 1;
        }
        r->nleaves += col->leaves;
        r->schema[i].name = ray_sym_intern((const char*)name,len);
        if (r->schema[i].name < 0) goto oom;   /* the interning's allocation failed */
        for (int64_t j = 0; j < i; j++) if (r->schema[j].name == r->schema[i].name) goto fail;
    }
    if (sc.p != sc.end) goto fail;
    pq_cur gc = {f[4].p,f[4].end,false}; uint8_t gt;
    uint64_t ng = pq_list(&gc,&gt);
    if (gc.bad || gt != 12 || ng > PQ_MAX_FOOTER/sizeof(pq_span)) goto fail;
    r->ngroups = (int64_t)ng;
    r->groups = ray_calloc_raw((size_t)(ng ? ng : 1)*sizeof(*r->groups));
    if (!r->groups) goto oom;
    int64_t total = 0;
    err = "invalid row group metadata";
    for (uint64_t i = 0; i < ng; i++) {
        pq_span gf[8]; int64_t nr;
        if (!pq_element(&gc,12,&r->groups[i]) || !pq_fields(r->groups[i],gf,8) ||
            !pq_num(gf[3],&nr) || nr < 0 || nr > r->rows-total || gf[1].type != 9) goto fail;
        pq_cur chunks = {gf[1].p,gf[1].end,false}; uint8_t chunk_type;
        if (pq_list(&chunks,&chunk_type) != (uint64_t)r->nleaves || chunks.bad || chunk_type != 12) goto fail;
        total += nr;
    }
    if (gc.p != gc.end || total != r->rows) goto fail;
    r->nselected = columns ? columns->len : r->ncols;
    r->noutput = r->nselected;
    if (r->nselected > r->ncols) goto fail;
    r->selected = ray_alloc_raw((size_t)r->ncols*sizeof(*r->selected));
    r->cursors = ray_calloc_raw((size_t)r->ncols*sizeof(*r->cursors));
    if (!r->selected || !r->cursors) goto oom;
    for (int64_t i = 0; i < r->ncols; i++) pq_cursor_budget(&r->cursors[i]);
    err = "unknown or duplicate projection column";
    for (int64_t i = 0; i < r->nselected; i++) {
        ray_t* cs = columns ? ray_sym_vec_cell(columns,i) : NULL;
        int64_t name = columns ? (cs ? ray_sym_find(ray_str_ptr(cs),ray_str_len(cs)) : -1) : r->schema[i].name;
        int64_t j = 0;
        while (j < r->ncols && r->schema[j].name != name) j++;
        if (j == r->ncols) goto fail;
        for (int64_t k = 0; k < i; k++) if (r->selected[k] == j) goto fail;
        r->selected[i] = (int32_t)j;
    }
    if (!lenient) {
        ray_t* refused = pq_check_selected(r);
        if (refused) { ray_parquet_close(r); return refused; }
    }
    *out = r; return NULL;
fail:
    ray_parquet_close(r); return pq_error(err);
oom:   /* an allocation failed: oom, not a message about the file (#1918) */
    ray_parquet_close(r); return ray_error("oom",NULL);
}

ray_t* ray_parquet_range(ray_parquet_t* r, int64_t column, int64_t lo, int64_t hi) {
    if (!r || r->group != -1 || r->emitted || r->filter_pos >= 0 || lo > hi)
        return pq_error("range must be configured once before scanning, with lo <= hi");
    int64_t c = 0;
    while (c < r->ncols && r->schema[c].name != column) c++;
    if (c == r->ncols) return pq_error("unknown range column");
    pq_schema* s = &r->schema[c];
    if (s->refusal) return ray_error("parquet","column %s: %s",ray_str_ptr(ray_sym_str(s->name)),s->refusal);
    if ((s->type != RAY_I16 && s->type != RAY_I32 && s->type != RAY_I64) ||
        (s->converted != -1 && (s->converted < 15 || s->converted > 18)))
        return pq_error("range requires a signed integer column");
    int64_t pos = 0;
    while (pos < r->nselected && r->selected[pos] != c) pos++;
    if (pos == r->nselected) r->selected[r->nselected++] = (int32_t)c;
    r->filter_pos = pos; r->filter_lo = lo; r->filter_hi = hi;
    return NULL;
}
int64_t ray_parquet_groups_skipped(const ray_parquet_t* r) { return r ? r->skipped : 0; }

static bool pq_disjoint(ray_parquet_t* r, pq_span metadata) {
    pq_span mf[17], stats[10];
    if (!pq_fields(metadata,mf,17) || !pq_fields(mf[12],stats,10)) return false;
    const uint8_t *minp, *maxp; size_t minn, maxn;
    /* Legacy bounds have signed ordering. Modern bounds for the eligible
     * signed integer types have the same ordering. Missing bounds => scan. */
    pq_span low = stats[6].type ? stats[6] : stats[2];
    pq_span high = stats[5].type ? stats[5] : stats[1];
    if (!pq_binary(low,&minp,&minn) || !pq_binary(high,&maxp,&maxn)) return false;
    int physical = r->schema[r->selected[r->filter_pos]].physical;
    size_t width = physical == 1 ? 4 : 8;
    if (minn != width || maxn != width) return false;
    int64_t lo = width == 4 ? (int32_t)pq_u32(minp) : (int64_t)pq_u64(minp);
    int64_t hi = width == 4 ? (int32_t)pq_u32(maxp) : (int64_t)pq_u64(maxp);
    return lo <= hi && (hi < r->filter_lo || lo > r->filter_hi);
}

/* Optional metadata is advisory: unsupported or malformed indexes never
 * exclude rows. Only the signed integer ordering admitted by range() is used. */
static bool pq_bounds_disjoint(ray_parquet_t* r, pq_span low, pq_span high) {
    const uint8_t *a, *b; size_t an, bn;
    size_t width = r->schema[r->selected[r->filter_pos]].physical == 1 ? 4 : 8;
    if (!pq_binary(low,&a,&an) || !pq_binary(high,&b,&bn) || an != width || bn != width) return false;
    int64_t lo = width == 4 ? (int32_t)pq_u32(a) : (int64_t)pq_u64(a);
    int64_t hi = width == 4 ? (int32_t)pq_u32(b) : (int64_t)pq_u64(b);
    return lo <= hi && (hi < r->filter_lo || lo > r->filter_hi);
}
static bool pq_index_span(ray_parquet_t* r, pq_span off, pq_span len, pq_span* out) {
    int64_t o, n;
    if (!pq_num(off,&o) || !pq_num(len,&n) || o < 4 || n <= 0 || n > PQ_MAX_FOOTER ||
        (uint64_t)o > r->data_end || (uint64_t)n > r->data_end-(size_t)o) return false;
    *out = (pq_span){r->map+o,r->map+o+n,12}; return true;
}
/* XXH64, seed zero, specialized to the 4/8 byte PLAIN integer encodings.
 * Derived from the public algorithm specification; no library implementation. */
static uint64_t pq_rot(uint64_t x, unsigned n) { return (x<<n) | (x>>(64-n)); }
static uint64_t pq_integer_hash(uint64_t x, unsigned width) {
    const uint64_t p1 = UINT64_C(11400714785074694791), p2 = UINT64_C(14029467366897019727);
    const uint64_t p3 = UINT64_C(1609587929392839161), p4 = UINT64_C(9650029242287828579);
    uint64_t h = UINT64_C(2870177450012600261)+width;
    if (width == 8) { h ^= pq_rot(x*p2,31)*p1; h = pq_rot(h,27)*p1+p4; }
    else { h ^= (uint64_t)(uint32_t)x*p1; h = pq_rot(h,23)*p2+p3; }
    h ^= h>>33; h *= p2; h ^= h>>29; h *= p3; return h ^ (h>>32);
}
static bool pq_bloom_absent(ray_parquet_t* r, pq_span metadata) {
    if (r->filter_lo != r->filter_hi) return false;
    pq_span m[17], f[5]; int64_t offset;
    if (!pq_fields(metadata,m,17) || !pq_num(m[14],&offset) || offset < 4 ||
        (uint64_t)offset >= r->data_end) return false;
    size_t avail = r->data_end-(size_t)offset;
    if (avail > PQ_MAX_PAGE+1024) avail = PQ_MAX_PAGE+1024;
    int64_t length;
    if (m[15].type) {
        if (!pq_num(m[15],&length) || length <= 0 || (uint64_t)length > avail) return false;
        avail = (size_t)length;
    }
    pq_cur c = {r->map+offset,r->map+offset+avail,false};
    const uint8_t* start = c.p;
    if (!pq_skip(&c,12,0,false) || !pq_fields((pq_span){start,c.p,12},f,5)) return false;
    int64_t n = pq_get(f[1],-1);
    if (n < 32 || n > PQ_MAX_PAGE || n%32 || (uint64_t)n > (uint64_t)(c.end-c.p)) return false;
    if (m[15].type && n != c.end-c.p) return false;
    /* Each supported union is exactly {1: empty struct}. Unknown variants
     * (including future compression/hash strategies) require a normal scan. */
    for (int i = 2; i <= 4; i++) {
        static const uint8_t supported[] = {0x1c,0,0};
        if (f[i].type != 12 || f[i].end-f[i].p != 3 || memcmp(f[i].p,supported,3)) return false;
    }
    unsigned width = r->schema[r->selected[r->filter_pos]].physical == 1 ? 4 : 8;
    if (width == 4 && (r->filter_lo < INT32_MIN || r->filter_lo > INT32_MAX)) return true;
    uint64_t h = pq_integer_hash((uint64_t)r->filter_lo,width);
    const uint8_t* block = c.p+(((h>>32)*(uint64_t)(n/32))>>32)*32;
    static const uint32_t salt[8] = {0x47b6137b,0x44974d91,0x8824ad5b,0xa2b7289d,0x705495c7,0x2df1424b,0x9efc4947,0x5c6bfb31};
    for (int i = 0; i < 8; i++)
        if (!(pq_u32(block+4*i) & (UINT32_C(1)<<(((uint32_t)h*salt[i])>>27)))) return true;
    return false;
}
static void pq_page_intervals(ray_parquet_t* r, pq_span chunk) {
    pq_span cf[10], os, cs, of[3], f[9];
    if (!r->group_rows || !pq_fields(chunk,cf,10) ||
        !pq_index_span(r,cf[4],cf[5],&os) || !pq_index_span(r,cf[6],cf[7],&cs) ||
        !pq_fields(os,of,3) || !pq_fields(cs,f,9) || of[1].type != 9 ||
        f[1].type != 9 || f[2].type != 9 || f[3].type != 9 || pq_get(f[4],-1) < 0 || pq_get(f[4],3) > 2) return;
    pq_cur loc = {of[1].p,of[1].end,false}, nulls = {f[1].p,f[1].end,false};
    pq_cur min = {f[2].p,f[2].end,false}, max = {f[3].p,f[3].end,false};
    uint8_t lt, nt, at, bt;
    uint64_t n = pq_list(&loc,&lt), nn = pq_list(&nulls,&nt), na = pq_list(&min,&at), nb = pq_list(&max,&bt);
    if (loc.bad || nulls.bad || min.bad || max.bad || !n || n > PQ_MAX_FOOTER/sizeof(pq_interval) ||
        n != nn || n != na || n != nb || lt != 12 || nt != 1 || at != 8 || bt != 8) return;
    pq_interval* ranges = ray_alloc_raw((size_t)n*sizeof(*ranges));
    if (!ranges) return; /* Optional optimization. */
    int64_t expected_row = 0, nranges = 0;
    const pq_column* col = &r->cursors[r->filter_pos];
    const uint8_t* expected_page = NULL;
    for (uint64_t i = 0; i < n; i++) {
        pq_span ls, lf[4], low, high, hf[10], dh[9];
        if (!pq_element(&loc,12,&ls) || !pq_fields(ls,lf,4) ||
            !pq_element(&min,8,&low) || !pq_element(&max,8,&high)) goto invalid;
        uint8_t isnull = pq_byte(&nulls);
        int64_t off = pq_get(lf[1],-1), bytes = pq_get(lf[2],-1), row = pq_get(lf[3],-1);
        if ((isnull != 1 && isnull != 2) || row != expected_row || off < 4 || bytes <= 0 ||
            (uint64_t)off > r->data_end || (uint64_t)bytes > r->data_end-(size_t)off) goto invalid;
        const uint8_t* p = r->map+off;
        if (p < col->chunk.p || p+bytes > col->chunk.end || (expected_page && p != expected_page)) goto invalid;
        if (!i) {
            pq_span mf[17];
            if (!pq_fields(col->metadata,mf,17) || off != pq_get(mf[9],-1)) goto invalid;
        }
        pq_cur page = {p,p+bytes,false};
        if (!pq_skip(&page,12,0,false) || !pq_fields((pq_span){p,page.p,12},hf,10)) goto invalid;
        int64_t kind = pq_get(hf[1],-1), count;
        if ((kind != 0 && kind != 3) || pq_get(hf[3],-1) != page.end-page.p ||
            !pq_fields(hf[kind == 0 ? 5 : 8],dh,9) || !pq_num(dh[1],&count) || count <= 0 ||
            count > r->group_rows-row) goto invalid;
        expected_row += count; expected_page = page.end;
        if (isnull == 1 || pq_bounds_disjoint(r,low,high)) {
            if (nranges && ranges[nranges-1].hi == row) ranges[nranges-1].hi += count;
            else ranges[nranges++] = (pq_interval){row,row+count};
        }
    }
    if (expected_row != r->group_rows || expected_page != col->chunk.end || loc.p != loc.end ||
        nulls.bad || nulls.p != nulls.end || min.p != min.end || max.p != max.end) goto invalid;
    r->excluded = ranges; r->nexcluded = nranges; return;
invalid:
    ray_free_raw(ranges);
}

static bool pq_group_columns(ray_parquet_t* r, int64_t g, pq_span* cols, int64_t* rows, pq_span* filter_chunk) {
    pq_span gf[8];
    if (!pq_fields(r->groups[g],gf,8) || !pq_num(gf[3],rows) || gf[1].type != 9) return false;
    pq_cur c = {gf[1].p,gf[1].end,false}; uint8_t type;
    if (pq_list(&c,&type) != (uint64_t)r->nleaves || c.bad || type != 12) return false;
    for (int64_t i = 0; i < r->ncols; i++) {
        pq_span ch, cf[10], mf[17];
        if (r->schema[i].refusal) {      /* not read: its chunks are only stepped over */
            for (int k = 0; k < r->schema[i].leaves; k++) if (!pq_element(&c,12,&ch)) return false;
            cols[i] = (pq_span){0};
            continue;
        }
        if (!pq_element(&c,12,&ch) || !pq_fields(ch,cf,10) || cf[1].type || cf[8].type || cf[9].type ||
            !pq_fields(cf[3],mf,17) || pq_get(mf[1],-1) != r->schema[i].physical ||
            pq_get(mf[5],-1) != *rows || mf[3].type != 9) return false;
        pq_cur path = {mf[3].p,mf[3].end,false}; uint8_t pt; pq_span ps; const uint8_t* p; size_t n;
        if (pq_list(&path,&pt) != 1 || pt != 8 || !pq_element(&path,pt,&ps) ||
            !pq_binary(ps,&p,&n) || path.p != path.end) return false;
        const char* name = ray_str_ptr(ray_sym_str(r->schema[i].name));
        if (!name || strlen(name) != n || memcmp(name,p,n)) return false;
        cols[i] = cf[3];
        if (filter_chunk && i == r->selected[r->filter_pos]) *filter_chunk = ch;
    }
    return c.p == c.end;
}
/* Longest entry in a BYTE_ARRAY column chunk's dictionary page, 0 when it
 * has none (or it cannot be read here; the decoder reports that later).
 * Every dictionary-encoded row copies one entry into the batch pool, and
 * the chunk's uncompressed size (dictionary + indices) says nothing about
 * how many times a long entry repeats. */
static int64_t pq_dict_max_len(ray_parquet_t* r, pq_span meta) {
    pq_span mf[17];
    if (!pq_fields(meta,mf,17)) return 0;
    int64_t dict = pq_get(mf[11],-1), codec = pq_get(mf[4],-1);
    if (dict < 4 || (uint64_t)dict >= r->data_end) return 0;
    pq_cur c = {r->map+dict,r->map+r->data_end,false};
    const uint8_t* start = c.p;
    if (!pq_skip(&c,12,0,false)) return 0;
    pq_span f[10];
    if (!pq_fields((pq_span){start,c.p,12},f,10) || pq_get(f[1],-1) != 2) return 0;
    int64_t raw = pq_get(f[2],-1), size = pq_get(f[3],-1);
    if (raw < 0 || raw > PQ_MAX_PAGE || size < 0 || size > PQ_MAX_PAGE ||
        (uint64_t)size > (uint64_t)(c.end-c.p)) return 0;
    const uint8_t* p = c.p; uint8_t* buf = NULL;
    if (codec && pq_codec_supported(codec)) {
        buf = ray_alloc_raw((size_t)(raw ? raw : 1));
        if (!buf || !pq_decompress((int)codec,c.p,(size_t)size,buf,(size_t)raw)) { ray_free_raw(buf); return 0; }
        p = buf;
    } else if (raw != size) return 0;
    int64_t max = 0;
    for (const uint8_t* q = p, *end = p+raw; end-q >= 4; ) {
        uint32_t len = pq_u32(q); q += 4;
        if (len > (uint64_t)(end-q)) break;
        if ((int64_t)len > max) max = len;
        q += len;
    }
    ray_free_raw(buf);
    return max;
}

/* Rows per batch for row group g: batch_rows, lowered so each selected STR
 * column's pool stays near PQ_POOL_TARGET.  Bytes per row are bounded by
 * the larger of the chunk's uncompressed bytes per value (PLAIN pages hold
 * every value's bytes; a 4 MB file of 11 KB documents decodes 86 MB of
 * strings, and one fixed 65,536-row batch would hold all of it) and the
 * longest dictionary entry (dictionary pages; each row may repeat it).
 * PQ_POOL_MAX remains the hard limit.  Deterministic from the file, so the
 * partitioned writer can count partitions with it before decoding.  `cols`
 * is the group's column chunk metadata (pq_group_columns). */
static int64_t pq_cols_batch(ray_parquet_t* r, const pq_span* cols) {
    int64_t batch = r->batch_rows;
    for (int64_t i = 0; i < r->nselected; i++) {
        const pq_schema* sc = &r->schema[r->selected[i]];
        if (sc->physical != 6 || sc->type != RAY_STR || sc->import_domain) continue;
        pq_span mf[17];
        if (!pq_fields(cols[r->selected[i]],mf,17)) continue;
        int64_t values = pq_get(mf[5],-1), bytes = pq_get(mf[6],-1);
        if (values <= 0 || bytes <= 0) continue;
        int64_t per_row = bytes/values + 1;
        int64_t longest = pq_dict_max_len(r,cols[r->selected[i]]) + 1;
        if (longest > per_row) per_row = longest;
        int64_t cap = (int64_t)PQ_POOL_TARGET/per_row;
        if (cap < 1) cap = 1;
        if (cap < batch) batch = cap;
    }
    return batch;
}
static int64_t pq_group_batch(ray_parquet_t* r, int64_t g) {
    int64_t batch = r->batch_rows, rows;
    pq_span* cols = ray_alloc_raw((size_t)r->ncols*sizeof(*cols));
    if (!cols) return batch;
    if (pq_group_columns(r,g,cols,&rows,NULL)) batch = pq_cols_batch(r,cols);
    ray_free_raw(cols);
    return batch;
}
/* An error of schema column c (-1: of none), named as the decoder names a
 * column's: "<reason> (column <name>)". */
static ray_t* pq_col_error(const ray_parquet_t* r, const char* err, int64_t c) {
    if (c < 0) return pq_error(err);
    ray_t* name = ray_sym_str(r->schema[c].name);
    return ray_error(pq_msg_oom(err) ? "oom" : "parquet","%s (column %s)",err,name ? ray_str_ptr(name) : "?");
}
/* *bad: the schema column a column's error is of, -1 for the group's own. */
static const char* pq_start_group(ray_parquet_t* r, int64_t* bad) {
    *bad = -1;
    pq_span* cols = ray_alloc_raw((size_t)r->ncols*sizeof(*cols));
    if (!cols) return PQ_OOM_ROW_GROUP;
    pq_span filter_chunk = {0};
    ray_free_raw(r->excluded); r->excluded = NULL; r->nexcluded = r->exclude_pos = 0;
    if (!pq_group_columns(r,r->group,cols,&r->group_left,r->filter_pos >= 0 ? &filter_chunk : NULL)) { ray_free_raw(cols); return "invalid column chunk metadata"; }
    /* A zero-row group has nothing to decode.  Writers still emit its
     * chunks, with a dictionary page and data_page_offset 0, which the
     * chunk checks below would reject. */
    if (r->group_left == 0) { ray_free_raw(cols); return NULL; }
    r->group_batch = pq_cols_batch(r,cols);   /* the metadata just read, not read again */
    /* Bounds and Bloom filters describe non-null values. A WHERE accepting
     * nulls must decode these groups/pages, including native null sentinels
     * in required columns. Explicit read ranges still exclude nulls. */
    if (r->filter_pos >= 0 && !r->filter_nulls && pq_disjoint(r,cols[r->selected[r->filter_pos]])) {
        r->group_left = 0; r->skipped++; ray_free_raw(cols); return NULL;
    }
    if (r->filter_pos >= 0 && !r->filter_nulls && pq_bloom_absent(r,cols[r->selected[r->filter_pos]])) {
        r->group_left = 0; r->skipped++; r->bloom_skipped++; ray_free_raw(cols); return NULL;
    }
    r->group_rows = r->group_left;
    const char* err = NULL;
    for (int64_t i = 0; i < r->nselected; i++) {
        pq_column* c = &r->cursors[i]; pq_span mf[17];
        c->metadata = cols[r->selected[i]];
        *bad = r->selected[i];
        if (!pq_fields(c->metadata,mf,17)) { err = "invalid column metadata"; break; }
        int64_t offset = pq_get(mf[9],-1), dict = pq_get(mf[11],-1), bytes = pq_get(mf[7],-1);
        int64_t codec = pq_get(mf[4],-1);
        if (!pq_codec_supported(codec)) { err = PQ_CODEC_ERR; break; }
        if (dict >= 0) { if (dict > offset) { err = "dictionary follows data"; break; } offset = dict; }
        if (offset < 4 || bytes < 0 || (uint64_t)offset > r->data_end || (uint64_t)bytes > r->data_end-(size_t)offset) {
            err = "column chunk outside file data"; break;
        }
        c->chunk = (pq_cur){r->map+offset,r->map+offset+bytes,false};
        c->codec = (int)codec; c->page_left = 0; c->chunk_left = r->group_left;
        c->have_dict = false; c->dict_count = 0; c->optional = r->schema[r->selected[i]].optional;
        c->delta.active = false;
        c->str_delta = 0; c->rebuild_len = 0; c->rebuild_total = 0; c->sym_arena_len = 0;
        c->last_aoff_valid = false;
        c->payload_start = NULL; c->suffix_start = NULL;
        ray_free_raw(c->strings); c->strings = NULL;
        ray_free_raw(c->symbol_ids); c->symbol_ids = NULL;
    }
    if (!err && r->filter_pos >= 0 && !r->filter_nulls) pq_page_intervals(r,filter_chunk);
    if (!err) *bad = -1;
    ray_free_raw(cols); return err;
}
static bool pq_unpack(pq_column* c, const uint8_t* p, size_t n, size_t decoded, bool compressed, const uint8_t** out) {
    c->oom = false; c->sym_nul = false;
    if (decoded > PQ_MAX_PAGE) return false;
    if (!compressed || !c->codec) { if (n != decoded) return false; *out = p; return true; }
    if (!pq_reserve(&c->page,&c->page_cap,decoded)) { c->oom = true; return false; }   /* within the bound above */
    if (!pq_decompress(c->codec,p,n,c->page,decoded)) {
        c->lz4_multichunk = c->codec == 5 && pq_lz4_multichunk(p,n);
        return false;
    }
    *out = c->page; return true;
}
/* A dictionary page of `size` bytes in the file, `n` decoded: decompressed
 * straight into c->dict (not through c->page and a copy), or copied there
 * when stored. */
static bool pq_dictionary(pq_column* c, pq_schema* s, const uint8_t* payload, size_t size, size_t n, int64_t count) {
    c->oom = false; c->sym_nul = false;
    if (c->have_dict || count < 0 || (uint64_t)count > PQ_MAX_PAGE/sizeof(pq_string)) return false;
    if (!pq_reserve(&c->dict,&c->dict_cap,n)) { c->oom = n <= PQ_MAX_PAGE; return false; }
    if (c->codec) {
        if (!pq_decompress(c->codec,payload,size,c->dict,n)) {
            c->lz4_multichunk = c->codec == 5 && pq_lz4_multichunk(payload,size);
            return false;
        }
    }
    else if (size != n) return false;
    else if (n) memcpy(c->dict,payload,n);
    c->dict_count = count; c->have_dict = true;
    if (s->physical == 6) {
        c->strings = ray_calloc_raw((size_t)(count ? count : 1)*sizeof(*c->strings));
        if (!c->strings) { c->oom = true; return false; }
        pq_cur p = {c->dict,c->dict+n,false};
        for (int64_t i = 0; i < count; i++) {
            const uint8_t* len; const uint8_t* str;
            if (!pq_take(&p,4,&len)) return false;
            uint32_t size = pq_u32(len);
            if (!pq_take(&p,size,&str)) return false;
            if (s->strict && s->converted == 0 && !pq_utf8(str,size)) return false;
            c->strings[i] = (pq_string){str,size};
        }
        if (p.p != p.end) return false;
        if (s->import_domain) {
            c->symbol_ids = ray_alloc_raw((size_t)(count ? count : 1)*sizeof(*c->symbol_ids));
            if (!c->symbol_ids) { c->oom = true; return false; }
            pq_symbol_scratch* scratch = pq_symbols(c);
            if (!scratch) { c->oom = true; return false; }
            const char** strings = scratch->strings; size_t* lengths = scratch->lengths;
            uint64_t* hashes = scratch->hashes;
            for (int64_t off = 0; off < count; off += 8192) {
                int64_t n = count-off < 8192 ? count-off : 8192;
                for (int64_t i = 0; i < n; i++) {
                    strings[i] = (const char*)c->strings[off+i].p; lengths[i] = c->strings[off+i].n;
                    hashes[i] = ray_hash_bytes(strings[i],lengths[i]);
                }
                if (c->seed) {   /* collected: an entry's id is its entry + 1 (0: null) */
                    if (!pq_seed_add(c->seed,n,strings,lengths,hashes,c->symbol_ids+off)) { c->oom = true; return false; }
                    for (int64_t i = 0; i < n; i++) c->symbol_ids[off+i]++;
                } else if (!ray_sym_domain_intern_batch64(s->import_domain,n,strings,lengths,hashes,c->symbol_ids+off)) {
                    c->sym_nul = pq_any_nul(strings,lengths,n); c->oom = !c->sym_nul; return false;
                }
            }
        }
        return true;
    }
    return s->physical != 0 && (uint64_t)count*pq_width(s) == n;
}
/* The steps of reading a page that the decoder (pq_page) and the seeding
 * of a grouped import's direct columns (pq_seed_dicts) share, so that the
 * seeding takes only what the decoder would.  A page at the cursor: its
 * header's fields into f[10], its sizes checked, its payload taken past
 * it. */
static const char* pq_page_take(pq_cur* cur, pq_span* f, int64_t* raw, int64_t* size, const uint8_t** payload) {
    const uint8_t* start = cur->p;
    if (!pq_skip(cur,12,0,false)) return "invalid page header";
    if (!pq_fields((pq_span){start,cur->p,12},f,10)) return "invalid page fields";
    *raw = pq_get(f[2],-1); *size = pq_get(f[3],-1);
    if (*raw < 0 || *raw > PQ_MAX_PAGE || *size < 0 || *size > PQ_MAX_PAGE) return "invalid or oversized page (limit 64 MiB)";
    if (!pq_take(cur,(uint64_t)*size,payload)) return "truncated page";
    return NULL;
}
/* Its checksum, when the header has one: the ordinary CRC-32 over the
 * compressed page body. */
static const char* pq_page_crc(const pq_span* f, const uint8_t* payload, int64_t size) {
    if (!f[4].type) return NULL;
    int64_t expected;
    if (!pq_num(f[4],&expected)) return "invalid page checksum";
    if (ray_crc32(0,payload,(size_t)size) != (uint32_t)expected) return "page checksum mismatch";
    return NULL;
}
/* A dictionary page's header (PLAIN or PLAIN_DICTIONARY values) and its
 * values into the cursor (pq_dictionary); *count its entries.  False when
 * either cannot be read: "invalid dictionary page". */
static bool pq_dict_page(pq_column* c, pq_schema* s, const pq_span* f, const uint8_t* payload, int64_t size, int64_t raw,
                         int64_t* count) {
    pq_span h[9];
    if (!pq_fields(f[7],h,9) || !pq_num(h[1],count)) return false;
    int64_t encoding = pq_get(h[2],-1);
    return (encoding == 0 || encoding == 2) && pq_dictionary(c,s,payload,(size_t)size,(size_t)raw,*count);
}
/* The PLAIN layouts the OPTIONAL bulk gate copies without conversion: the
 * existing integer bulk path's pairs plus DOUBLE. */
static bool pq_optional_bulk(const pq_schema* s) {
    return (s->physical == 1 && s->type == RAY_I32 && (s->converted == -1 || s->converted == 17)) ||
           (s->physical == 2 && s->type == RAY_I64) ||
           (s->physical == 5 && s->type == RAY_F64);
}
static const char* pq_page(pq_column* c, pq_schema* s, int64_t* skip, int64_t admit) {
    while (c->chunk.p < c->chunk.end) {
        pq_span f[10];
        c->page_all_present = false;
        c->delta.active = false;
        c->str_delta = 0; c->rebuild_len = 0; c->rebuild_total = 0;
        c->payload_start = NULL; c->suffix_start = NULL;
        c->sym_arena_len = 0; c->last_aoff_valid = false;
        int64_t raw, size;
        const uint8_t* payload;
        const char* perr = pq_page_take(&c->chunk,f,&raw,&size,&payload);
        if (perr) return perr;
        int64_t kind = pq_get(f[1],-1);
        if (skip && (kind == 0 || kind == 3)) {
            pq_span h[9]; int64_t count;
            if (!pq_fields(f[kind == 0 ? 5 : 8],h,9) || !pq_num(h[1],&count) ||
                count <= 0 || count > c->chunk_left) return "invalid skipped page row count";
            if (count <= *skip) {
                *skip -= count; c->chunk_left -= count; c->pages_skipped++;
                if (!c->chunk_left && c->chunk.p != c->chunk.end) return "excess column pages";
                if (!*skip) return NULL;
                continue;
            }
        }
        if ((perr = pq_page_crc(f,payload,size))) return perr;
        if (kind == 1) continue; /* legacy index page */
        const uint8_t* data = NULL; pq_span h[9]; int64_t count, encoding;
        c->bool_bit = 0; c->bool_rle = false; c->page_nulls = 0; c->expected_nulls = -1;
        if (kind == 2) {
            if (!pq_dict_page(c,s,f,payload,size,raw,&count)) return PQ_PAGE_ERR(c,"invalid dictionary page");
            continue;
        }
        if (kind == 0) {
            if (!pq_fields(f[5],h,9) || !pq_num(h[1],&count) || !pq_num(h[2],&encoding) ||
                (c->optional && pq_get(h[3],-1) != 3) ||
                !pq_unpack(c,payload,(size_t)size,(size_t)raw,true,&data)) return PQ_PAGE_ERR(c,"invalid v1 data page");
            c->values = (pq_cur){data,data+raw,false};
            if (c->optional) {
                const uint8_t* p; const uint8_t* levels;
                if (!pq_take(&c->values,4,&p) || !pq_take(&c->values,pq_u32(p),&levels)) return "truncated definition levels";
                c->defs = (pq_rle){.c={levels,c->values.p,false},.width=1};
            }
        } else if (kind == 3) {
            int64_t dl, rl, nulls, nr;
            if (!pq_fields(f[8],h,9) || !pq_num(h[1],&count) || !pq_num(h[2],&nulls) ||
                !pq_num(h[3],&nr) || nr != count || nulls < 0 || nulls > count ||
                (!c->optional && nulls) || !pq_num(h[4],&encoding) || !pq_num(h[5],&dl) ||
                !pq_num(h[6],&rl) || dl < 0 || rl != 0 || dl > size || dl > raw ||
                (!c->optional && dl) || (h[7].type && h[7].type != 1 && h[7].type != 2)) return "invalid v2 data page";
            c->defs = (pq_rle){.c={payload,payload+dl,false},.width=1};
            if (!pq_unpack(c,payload+dl,(size_t)(size-dl),(size_t)(raw-dl),h[7].type != 2,&data)) return PQ_PAGE_ERR(c,"invalid v2 compressed values");
            c->values = (pq_cur){data,data+raw-dl,false};
            c->expected_nulls = nulls;
        } else return "unsupported page type";
        if (count <= 0 || count > c->chunk_left) return "invalid page row count";
        if (encoding == 3 && s->physical == 0) {
            /* RLE booleans (the v2 default of common writers): a 4-byte
             * little-endian length, then a bit-width-1 hybrid stream. */
            const uint8_t* lp; const uint8_t* body;
            if (!pq_take(&c->values,4,&lp) || !pq_take(&c->values,pq_u32(lp),&body) ||
                c->values.p != c->values.end) return "invalid RLE boolean data";
            c->ids = (pq_rle){.c={body,c->values.end,false},.width=1};
            c->bool_rle = true; c->encoding = 0; c->page_left = count;
            return NULL;
        }
        /* DELTA_BINARY_PACKED on INT32/INT64; the byte-array encodings on
         * BYTE_ARRAY.  The raw code stays in c->encoding. */
        bool delta = encoding == 5;
        bool dstr = encoding == 6 || encoding == 7;
        if (delta && s->physical != 1 && s->physical != 2) return PQ_DELTA_SUPPORTED;
        if (dstr && s->physical != 6) return PQ_DELTA_SUPPORTED;
        if (encoding != 0 && encoding != 2 && encoding != 8 && !delta && !dstr) return PQ_DELTA_SUPPORTED;
        c->encoding = (int)encoding; c->page_left = count;
        if (delta) {
            const char* derr = pq_delta_init(&c->delta,s,&c->values);
            if (derr) return derr;
            return NULL;
        }
        if (dstr) {
            const char* derr = pq_str_delta_page(c,s,(int)encoding,count);
            if (derr) return derr;
            return NULL;
        }
        if (!encoding && c->optional && pq_optional_bulk(s)) {
            int64_t reach = skip ? *skip : admit;
            if (reach > count) reach = count;
            if (reach >= PQ_CERT_MIN) {
                pq_rle saved = c->defs;
                const char* lerr = pq_levels_present(&c->defs,count,&c->page_all_present);
                if (lerr) { c->defs = saved; return lerr; }
                if (!c->page_all_present) c->defs = saved;
            }
        }
        if (encoding) {
            if (!c->have_dict || s->physical == 0) return "missing or invalid dictionary";
            unsigned width = pq_byte(&c->values);
            if (c->values.bad || width > 32) return "invalid dictionary bit width";
            c->ids = (pq_rle){.c=c->values,.width=width};
        }
        return NULL;
    }
    return "missing data page";
}

#define PQ_PUT_FAIL "value conversion or allocation failed"
#define PQ_U64_RANGE "UINT64 value above INT64_MAX has no native representation"
/* After a bulk copy into I64 slots [row, row+n): an unsigned value above
 * INT64_MAX reads as a negative one. */
static bool pq_u64_fits(const ray_t* v, int64_t row, int64_t n) {
    const int64_t* x = (const int64_t*)ray_data((ray_t*)v)+row;
    int64_t any = 0;
    for (int64_t i = 0; i < n; i++) any |= x[i];
    return any >= 0;
}
/* Convert one value into row `row`; NULL, or the reason it failed. */
static const char* pq_put_value(ray_t** vp, int64_t row, pq_schema* s, const uint8_t* p, uint32_t len) {
    ray_t* v = *vp;
    switch (s->physical) {
    case 0:
        if (v->type == RAY_BOOL) ((uint8_t*)ray_data(v))[row] = *p;
        else ((int16_t*)ray_data(v))[row] = *p;
        break;
    case 1: case 2: {
        int64_t x = s->physical == 1 ? (int32_t)pq_u32(p) : (int64_t)pq_u64(p);
        if (s->physical == 1 && s->converted >= 11 && s->converted <= 13) x = pq_u32(p);
        if ((s->converted == 11 && x > UINT8_MAX) ||
            (s->converted == 12 && x > UINT16_MAX) ||
            (s->converted == 15 && (x < INT8_MIN || x > INT8_MAX)) ||
            (s->converted == 16 && (x < INT16_MIN || x > INT16_MAX))) return PQ_PUT_FAIL;
        if (s->converted == 5) { ((double*)ray_data(v))[row] = (double)x / s->dec_div; break; }
        if (s->converted == 14 && x < 0) return PQ_U64_RANGE;
        if (s->type == RAY_DATE && __builtin_sub_overflow(x,PQ_EPOCH_DAYS,&x)) return PQ_PUT_FAIL;
        int64_t raw = x;
        if (s->type == RAY_TIMESTAMP &&
            (__builtin_sub_overflow(x,PQ_EPOCH_NS/s->scale,&x) || __builtin_mul_overflow(x,s->scale,&x))) {
            /* Outside the native nanosecond range, e.g. a 9999-12-31 "end
             * of time" sentinel at ms precision.  Clamp to the nearest
             * representable instant so comparisons keep their meaning (a
             * null would sort below every timestamp and read as expired);
             * strict mode rejects the value instead. */
            if (s->strict) return "timestamp outside the native nanosecond range (strict mode)";
            x = raw >= PQ_EPOCH_NS/s->scale ? INT64_MAX : INT64_MIN+1;
        }
        if (s->type == RAY_I16) {
            if (x < INT16_MIN || x > INT16_MAX) return PQ_PUT_FAIL;
            ((int16_t*)ray_data(v))[row] = (int16_t)x;
        } else if (s->type == RAY_I64 || s->type == RAY_TIMESTAMP) ((int64_t*)ray_data(v))[row] = x;
        else {
            if (x < INT32_MIN || x > INT32_MAX) return PQ_PUT_FAIL;
            ((int32_t*)ray_data(v))[row] = (int32_t)x;
        }
        break;
    }
    case 4: { uint32_t u = pq_u32(p); memcpy((float*)ray_data(v)+row,&u,4); break; }
    case 5: { uint64_t u = pq_u64(p); memcpy((double*)ray_data(v)+row,&u,8); break; }
    case 6: case 7: {
        if (pq_byte_decimal(s)) {
            size_t n = s->physical == 7 ? (size_t)s->tlen : len;
            if (n < 1 || n > 16) return "DECIMAL value is empty or wider than 16 bytes";
            ((double*)ray_data(v))[row] = pq_decimal_bytes(p,n,s->dec_div);
            break;
        }
        if (s->physical == 7) return PQ_PUT_FAIL;
        if (s->strict && s->converted == 0 && !pq_utf8(p,len)) return PQ_PUT_FAIL;
        ray_t* next = ray_str_vec_set(v,row,(const char*)p,len);
        if (!next || RAY_IS_ERR(next)) { if (next) ray_error_free(next); return PQ_OOM_VALUE; }
        *vp = v = next; break;
    }
    default: return PQ_PUT_FAIL;
    }
    uint8_t attrs = v->attrs;
    v->attrs |= RAY_ATTR_HAS_NULLS;
    if (!ray_vec_is_null(v,row)) v->attrs = attrs;
    else if (s->strict) return PQ_PUT_FAIL;
    return NULL;
}
/* A PLAIN BYTE_ARRAY value into a batch-owned STR vector, without the
 * public setter's per-value COW and bounds checks.  `v` is the vector this
 * decode call just allocated: refcount 1, no slice view, and a string pool
 * that no other vector references, so there is nothing to copy or share.
 * The descriptor and pool are built exactly as ray_str_vec_set builds them -
 * same union layout, 4-byte prefix, cached hash, pool growth through
 * ray_str_pool_reserve - which is what keeps the bytes private to the batch
 * and valid after the next read and after the reader closes.  `elem` was
 * zeroed by the caller, so an empty value is already the canonical STR null.
 * A failed reservation returns the caller's conversion-failure text, as the
 * public setter's failure does through pq_put_value. */
static ray_err_t pq_str_plain_put(ray_t* v, int64_t row, const uint8_t* p, uint32_t len) {
    ray_str_t* elem = &((ray_str_t*)ray_data(v))[row];
    if (len <= RAY_STR_INLINE_MAX) {
        elem->len = len;
        if (len) memcpy(elem->data, p, len);
        return RAY_OK;
    }
    int64_t off = 0;
    ray_err_t pe = ray_str_pool_reserve(&v->str_pool, len, &off);
    if (pe != RAY_OK) return pe;
    char* pool_base = (char*)ray_data(v->str_pool);
    memcpy(pool_base + off, p, len);
    elem->len = len;
    memcpy(elem->prefix, p, 4);
    elem->pool_off = (uint32_t)off;
    ray_str_t_cache_hash(elem, pool_base);
    v->str_pool->len = off + (int64_t)len;
    return RAY_OK;
}
/* PLAIN signed integers can go straight into native blocks. SSE2 handles
 * copy and sentinel detection together; scalar code also handles big endian. */
static bool pq_plain_int(ray_t* v, int64_t row, const uint8_t* p, int64_t n) {
    int64_t i = 0;
    bool nulls = false;
    size_t width = v->type == RAY_I32 ? 4 : 8;
    uint8_t* dst = (uint8_t*)ray_data(v)+(size_t)row*width;
#if defined(__SSE2__)
    __m128i sentinel = width == 4 ? _mm_set1_epi32(INT32_MIN) : _mm_set_epi32(INT32_MIN,0,INT32_MIN,0);
    for (; i+16/(int64_t)width <= n; i += 16/(int64_t)width) {
        __m128i x = _mm_loadu_si128((const __m128i*)(p+(size_t)i*width));
        _mm_storeu_si128((__m128i*)(dst+(size_t)i*width),x);
        int mask = _mm_movemask_epi8(_mm_cmpeq_epi32(x,sentinel));
        if ((width == 4 && mask) || (width == 8 && ((mask&255) == 255 || (mask>>8) == 255))) {
            v->attrs |= RAY_ATTR_HAS_NULLS; nulls = true;
        }
    }
#endif
    for (; i < n; i++) {
        if (width == 4) {
            int32_t x = (int32_t)pq_u32(p+(size_t)i*4); memcpy(dst+(size_t)i*4,&x,4);
            if (x == INT32_MIN) { v->attrs |= RAY_ATTR_HAS_NULLS; nulls = true; }
        } else {
            int64_t x = (int64_t)pq_u64(p+(size_t)i*8); memcpy(dst+(size_t)i*8,&x,8);
            if (x == INT64_MIN) { v->attrs |= RAY_ATTR_HAS_NULLS; nulls = true; }
        }
    }
    return nulls;
}
/* PLAIN doubles copy straight into native blocks; a NaN is the native null
 * sentinel, so the copied values decide the attribute and the strict check. */
static bool pq_plain_double(ray_t* v, int64_t row, const uint8_t* p, int64_t n) {
    double* dst = (double*)ray_data(v)+(size_t)row;
    bool nulls = false;
#if defined(__SSE2__)
    memcpy(dst,p,(size_t)n*sizeof(double));
#else
    for (int64_t i = 0; i < n; i++) {
        uint64_t u = pq_u64(p+(size_t)i*8);
        memcpy(dst+i,&u,sizeof(u));
    }
#endif
    for (int64_t i = 0; i < n; i++) {
        uint64_t bits;
        memcpy(&bits,dst+i,sizeof(bits));
        if ((bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
            (bits & UINT64_C(0x000fffffffffffff))) { nulls = true; break; }
    }
    if (nulls) v->attrs |= RAY_ATTR_HAS_NULLS;
    return nulls;
}
/* Native dictionary ids go directly to file-domain symbol positions. PLAIN
 * pages intern bounded batches before their decompression buffer is reused. */
static const char* pq_decode_symbols(pq_column* c, pq_schema* s, ray_t** out, int64_t rows) {
    pq_symbol_scratch* scratch = pq_symbols(c);
    if (!scratch) return PQ_OOM_SYM_SCRATCH;
    ray_t* v = ray_sym_vec_new(RAY_SYM_W32,rows);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); return PQ_OOM_SYM_VECTOR; }
    v->sym_domain = s->import_domain; ray_sym_domain_retain(v->sym_domain);
    v->len = rows; *out = v; uint32_t* dst = ray_data(v);
    if (c->pre) {   /* seeded: the rows' positions, the pages read already */
        memcpy(dst,c->pre,(size_t)rows*sizeof(*dst));
        for (int64_t i = 0; i < rows; i++) if (!dst[i]) { v->attrs |= RAY_ATTR_HAS_NULLS; break; }
        c->pre += rows;
        return NULL;
    }
    const char** strings = scratch->strings; size_t* lengths = scratch->lengths;
    uint64_t* hashes = scratch->hashes;
    int64_t* ids = scratch->ids; int64_t* positions = scratch->positions;
    for (int64_t at = 0; at < rows;) {
        if (ray_interrupted()) return "scan interrupted";
        if (!c->page_left) { const char* err = pq_page(c,s,NULL,rows-at); if (err) return err; }
        int64_t n = rows-at < c->page_left ? rows-at : c->page_left, count = 0;
        if (n > 8192) n = 8192;
        for (int64_t i = 0; i < n; i++) {
            if (c->delta.active) {
                uint32_t present = 1;
                if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
                if (!present) { dst[at+i] = 0; v->attrs |= RAY_ATTR_HAS_NULLS; c->page_nulls++; continue; }
                /* DELTA_BINARY_PACKED is a numeric encoding only; the page
                 * gate refuses it on a symbol column. */
                return "unsupported value encoding (delta binary packed on a symbol column)";
            }
            if (c->str_delta) {
                uint32_t present = 1;
                if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
                if (!present) { dst[at+i] = 0; v->attrs |= RAY_ATTR_HAS_NULLS; c->page_nulls++; continue; }
                const uint8_t* p; uint32_t len;
                bool same;
                const char* derr = pq_str_delta_next(c,s,&p,&len,&same);
                if (derr) return derr;
                if (s->strict && (!len || (s->converted == 0 && !pq_utf8(p,len))))
                    return "nonnull text is empty or invalid UTF-8";
                if (c->str_delta == 7) {
                    size_t off;
                    if (same && c->last_aoff_valid) {
                        /* The page repeats the previous value: the arena copy
                         * already holds these bytes. */
                        off = c->last_aoff;
                    } else {
                        const char* aerr = pq_sym_arena_put(c,p,len,&off);
                        if (aerr) return aerr;
                        c->last_aoff = off; c->last_aoff_valid = true;
                    }
                    scratch->aoffs[count] = off;
                    strings[count] = NULL;   /* filled from the arena before interning */
                } else strings[count] = (const char*)p;
                lengths[count] = len;
                hashes[count] = ray_hash_bytes((const char*)p,len);
                positions[count++] = at+i;
                continue;
            }
            if (!c->optional && c->encoding && c->ids.left && !c->ids.packed) {
                uint32_t id = c->ids.value;
                if (id >= c->dict_count || !c->symbol_ids) return "invalid symbol dictionary index";
                int64_t pos = c->symbol_ids[id];
                if (pos < 0 || (uint64_t)pos >= UINT32_MAX) return "symbol domain exceeds W32";
                if (!pos && s->strict) return "nonnull empty text collides with native null";
                int64_t count = n-i < (int64_t)c->ids.left ? n-i : (int64_t)c->ids.left;
                for (int64_t j = 0; j < count; j++) dst[at+i+j] = (uint32_t)pos;
                if (!pos) v->attrs |= RAY_ATTR_HAS_NULLS;
                c->ids.left -= (uint64_t)count; i += count-1; continue;
            }
            uint32_t present = 1;
            if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
            if (!present) { dst[at+i] = 0; v->attrs |= RAY_ATTR_HAS_NULLS; c->page_nulls++; continue; }
            if (c->encoding) {
                uint32_t id;
                if (!pq_rle_next(&c->ids,&id) || id >= c->dict_count || !c->symbol_ids) return "invalid symbol dictionary index";
                int64_t pos = c->symbol_ids[id];
                if (pos < 0 || (uint64_t)pos >= UINT32_MAX) return "symbol domain exceeds W32";
                if (!pos && s->strict) return "nonnull empty text collides with native null";
                dst[at+i] = (uint32_t)pos;
                if (!pos) v->attrs |= RAY_ATTR_HAS_NULLS;
            } else {
                const uint8_t *lp, *p;
                if (!pq_take(&c->values,4,&lp)) return "truncated string length";
                uint32_t len = pq_u32(lp);
                if (!pq_take(&c->values,len,&p)) return "truncated string data";
                if (s->strict && (!len || (s->converted == 0 && !pq_utf8(p,len))))
                    return "nonnull text is empty or invalid UTF-8";
                strings[count] = (const char*)p; lengths[count] = len;
                hashes[count] = ray_hash_bytes(p,len); positions[count++] = at+i;
            }
        }
        if (count && c->str_delta == 7)   /* the arena moved as it grew */
            for (int64_t j = 0; j < count; j++) strings[j] = (const char*)(c->sym_arena + scratch->aoffs[j]);
        if (count && c->seed) {   /* collected: a row's id is its entry + 1 */
            if (!pq_seed_add(c->seed,count,strings,lengths,hashes,ids)) return PQ_OOM_SYM_SEED;
            for (int64_t i = 0; i < count; i++) dst[positions[i]] = (uint32_t)ids[i]+1;
        } else if (count) {
            if (!ray_sym_domain_intern_batch64(s->import_domain,count,strings,lengths,hashes,ids))
                return pq_any_nul(strings,lengths,count) ? PQ_SYM_NUL : PQ_OOM_SYM_DOMAIN;
            for (int64_t i = 0; i < count; i++) {
                if (ids[i] < 0 || (uint64_t)ids[i] >= UINT32_MAX) return "symbol domain exceeds W32";
                dst[positions[i]] = (uint32_t)ids[i]; if (!ids[i]) v->attrs |= RAY_ATTR_HAS_NULLS;
            }
        }
        c->sym_arena_len = 0;   /* interned, so this collection's copies can go */
        c->last_aoff_valid = false;
        at += n; c->page_left -= n; c->chunk_left -= n;
        if (!c->page_left) {
            if (c->optional && !pq_rle_done(&c->defs)) return "excess definition levels";
            if (c->expected_nulls >= 0 && c->page_nulls != c->expected_nulls) return "v2 null count mismatch";
            if (c->str_delta) { const char* derr = pq_str_delta_done(c); if (derr) return derr; }
            else if (c->delta.active) { const char* derr = pq_delta_done(c); if (derr) return derr; }
            else if (c->encoding) { if (!pq_rle_done(&c->ids)) return "excess dictionary indices"; }
            else if (c->values.p != c->values.end) return "excess string values";
            if (!c->chunk_left && c->chunk.p != c->chunk.end) return "excess column pages";
        }
    }
    return NULL;
}
static const char* pq_decode(pq_column* c, pq_schema* s, ray_t** out, int64_t rows) {
    if (s->import_domain) return pq_decode_symbols(c,s,out,rows);
    ray_t* v = ray_vec_new((int8_t)s->type,rows);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); return PQ_OOM_VECTOR; }
    v->len = rows; *out = v;
    if (v->type == RAY_STR) memset(ray_data(v),0,(size_t)rows*sizeof(ray_str_t));
    for (int64_t i = 0; i < rows; i++) {
        if (!(i&1023) && ray_interrupted()) return "scan interrupted";
        if (!c->page_left) { const char* err = pq_page(c,s,NULL,rows-i); if (err) return err; }
        if (c->delta.active) {
            uint32_t present = 1;
            if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
            if (!present) {
                if (ray_vec_set_null_checked(v,i,true) != RAY_OK) return "unrepresentable null";
                c->page_nulls++;
            } else {
                int64_t x;
                const char* derr = pq_delta_next(&c->delta,s,&x);
                if (derr) return derr;
                uint8_t buf[8];
                if (s->physical == 1) { int32_t y = (int32_t)x; memcpy(buf,&y,4); }
                else memcpy(buf,&x,8);
                const char* perr = pq_put_value(&v,i,s,buf,s->physical == 1 ? 4 : 8);
                if (perr) return perr;
                *out = v;
            }
        } else if (c->str_delta) {
            uint32_t present = 1;
            if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
            if (!present) {
                if (ray_vec_set_null_checked(v,i,true) != RAY_OK) return "unrepresentable null";
                c->page_nulls++;
            } else {
                const uint8_t* p; uint32_t len;
                const char* derr = pq_str_delta_next(c,s,&p,&len,NULL);
                if (derr) return derr;
                if (len > PQ_MAX_PAGE) return PQ_PUT_FAIL;
                /* DELTA pages bypass the per-value PLAIN arm that carries
                 * the batch pool bound. */
                if (PQ_STRCOL(s) && v->str_pool && (uint64_t)v->str_pool->len+len > PQ_POOL_MAX) return "batch string pool exceeds 4 GiB";
                const char* perr = pq_put_value(&v,i,s,p,len);
                if (perr) return perr;
                *out = v;
            }
        } else if (!c->optional && c->encoding && c->ids.left && !c->ids.packed) {
            uint32_t id = c->ids.value;
            if (id >= c->dict_count) return "dictionary index out of range";
            int64_t n = rows-i < c->page_left ? rows-i : c->page_left;
            if ((uint64_t)n > c->ids.left) n = (int64_t)c->ids.left;
            if (n > 4096) n = 4096;
            const uint8_t* p = s->physical == 6 ? c->strings[id].p :
                c->dict+(size_t)id*pq_width(s);
            uint32_t len = s->physical == 6 ? c->strings[id].n : 0;
            if (len > PQ_MAX_PAGE || (PQ_STRCOL(s) && v->str_pool && (uint64_t)v->str_pool->len+len > PQ_POOL_MAX)) return PQ_PUT_FAIL;
            const char* perr = pq_put_value(&v,i,s,p,len);
            if (perr) return perr;
            *out = v;
            /* Convert once, fill native values. STR descriptors may safely
             * share the same immutable bytes within this batch's pool. */
            if (ray_elem_size(v->type) == 2) {
                int16_t* dst = ray_data(v); int16_t x = dst[i];
                for (int64_t j = 1; j < n; j++) dst[i+j] = x;
            } else if (ray_elem_size(v->type) == 4) {
                uint32_t* dst = ray_data(v); uint32_t x; memcpy(&x,dst+i,4);
                for (int64_t j = 1; j < n; j++) memcpy(dst+i+j,&x,4);
            } else if (ray_elem_size(v->type) == 8) {
                uint64_t* dst = ray_data(v); uint64_t x; memcpy(&x,dst+i,8);
                for (int64_t j = 1; j < n; j++) memcpy(dst+i+j,&x,8);
            } else {
                size_t width = ray_elem_size(v->type); uint8_t* dst = ray_data(v);
                for (int64_t j = 1; j < n; j++) memcpy(dst+(size_t)(i+j)*width,dst+(size_t)i*width,width);
            }
            c->ids.left -= (uint64_t)n; c->page_left -= n-1; c->chunk_left -= n-1; i += n-1;
        } else if (!c->optional && !c->encoding &&
            ((s->physical == 1 && s->type == RAY_I32 && (s->converted == -1 || s->converted == 17)) ||
             (s->physical == 2 && s->type == RAY_I64))) {
            int64_t n = rows-i < c->page_left ? rows-i : c->page_left;
            if (n > 4096) n = 4096; /* Keep cancellation responsive. */
            const uint8_t* p;
            if (!pq_take(&c->values,(uint64_t)n*(s->physical == 1 ? 4 : 8),&p)) return "truncated numeric data";
            pq_plain_int(v,i,p,n);
            if (s->converted == 14 && !pq_u64_fits(v,i,n)) return PQ_U64_RANGE;
            if (s->strict && (v->attrs & RAY_ATTR_HAS_NULLS)) return "nonnull integer collides with native null";
            c->page_left -= n-1; c->chunk_left -= n-1; i += n-1;
        } else if (c->optional && c->page_all_present) {
            int64_t n = rows-i < c->page_left ? rows-i : c->page_left;
            if (n > 4096) n = 4096; /* Keep cancellation responsive. */
            const uint8_t* p;
            if (!pq_take(&c->values,(uint64_t)n*(s->physical == 1 ? 4 : 8),&p)) return "truncated numeric data";
            bool collides = s->physical == 5 ? pq_plain_double(v,i,p,n) : pq_plain_int(v,i,p,n);
            if (s->converted == 14 && !pq_u64_fits(v,i,n)) return PQ_U64_RANGE;
            if (s->strict && collides) return PQ_PUT_FAIL;
            c->page_left -= n-1; c->chunk_left -= n-1; i += n-1;
        } else {
            uint32_t present = 1;
            if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
            if (!present) {
                if (ray_vec_set_null_checked(v,i,true) != RAY_OK) return "unrepresentable null";
                c->page_nulls++;
            } else {
                const uint8_t* p; uint32_t len = 0; uint8_t b = 0;
                if (c->encoding) {
                    uint32_t id;
                    if (!pq_rle_next(&c->ids,&id) || id >= c->dict_count) return "dictionary index out of range";
                    if (s->physical == 6) { p = c->strings[id].p; len = c->strings[id].n; }
                    else p = c->dict+(size_t)id*pq_width(s);
                } else if (c->bool_rle) {
                    uint32_t bit;
                    if (!pq_rle_next(&c->ids,&bit)) return "truncated RLE boolean data";
                    b = (uint8_t)bit; p = &b;
                } else if (s->physical == 0) {
                    if (c->bool_bit/8 >= (uint64_t)(c->values.end-c->values.p)) return "truncated boolean data";
                    b = (c->values.p[c->bool_bit/8]>>(c->bool_bit&7))&1; c->bool_bit++; p = &b;
                } else if (s->physical == 6) {
                    const uint8_t* lp;
                    if (!pq_take(&c->values,4,&lp)) return "truncated string length";
                    len = pq_u32(lp);
                    if (!pq_take(&c->values,len,&p)) return "truncated string data";
                } else if (!pq_take(&c->values,pq_width(s),&p)) return "truncated numeric data";
                if (PQ_STRCOL(s) && v->str_pool && (uint64_t)v->str_pool->len+len > PQ_POOL_MAX) return "batch string pool exceeds 4 GiB";
                if (len > PQ_MAX_PAGE) return PQ_PUT_FAIL;
                if (PQ_STRCOL(s) && !c->encoding) {
                    /* PLAIN bytes land in the batch directly; definition
                     * traversal, null/empty and strict rules are unchanged. */
                    if (s->strict && s->converted == 0 && !pq_utf8(p,len)) return PQ_PUT_FAIL;
                    ray_err_t pe = pq_str_plain_put(v,i,p,len);
                    if (pe != RAY_OK) return pe == RAY_ERR_OOM ? PQ_OOM_VALUE : PQ_PUT_FAIL;
                    if (!len) {
                        v->attrs |= RAY_ATTR_HAS_NULLS;
                        if (s->strict) return PQ_PUT_FAIL;
                    }
                } else {
                    const char* perr = pq_put_value(&v,i,s,p,len);
                    if (perr) return perr;
                }
                *out = v;
            }
        }
        c->page_left--; c->chunk_left--;
        if (!c->page_left) {
            if (c->optional && !pq_rle_done(&c->defs)) return "excess definition levels";
            if (c->expected_nulls >= 0 && c->page_nulls != c->expected_nulls) return "v2 null count mismatch";
            if (c->str_delta) { const char* derr = pq_str_delta_done(c); if (derr) return derr; }
            else if (c->delta.active) { const char* derr = pq_delta_done(c); if (derr) return derr; }
            else if (c->encoding) { if (!pq_rle_done(&c->ids)) return "excess dictionary indices"; }
            else if (c->bool_rle) { if (!pq_rle_done(&c->ids)) return "excess RLE boolean data"; }
            else if (s->physical == 0) { if ((c->bool_bit+7)/8 != (uint64_t)(c->values.end-c->values.p)) return "excess boolean data"; }
            else if (c->values.p != c->values.end) return "excess plain data";
            if (!c->chunk_left && c->chunk.p != c->chunk.end) return "excess column pages";
        }
    }
    /* A FLOAT or DOUBLE infinity is the float null (#1769), whatever page
     * encoding wrote it; under strict import it collides with the null, as
     * a NaN does. */
    if ((s->physical == 4 || s->physical == 5) && *out &&
        ray_vec_float_noinf(*out, 0, rows) && s->strict)
        return PQ_PUT_FAIL;
    return NULL;
}
static const char* pq_discard(pq_column* c, pq_schema* s, int64_t rows) {
    /* seeded rows' positions (pq_shared_dict.rows) stand for the chunk's
     * pages: stepping over rows steps over theirs, no page read */
    if (c->pre) { c->pre += rows; return NULL; }
    while (rows) {
        if (ray_interrupted()) return "scan interrupted";
        if (!c->page_left) {
            const char* err = pq_page(c,s,&rows,rows);
            if (err) return err;
            if (!rows) break;
        }
        int64_t n = rows < c->page_left ? rows : c->page_left;
        if (n > PQ_BATCH) n = PQ_BATCH;
        ray_t* discard = NULL;
        const char* err = pq_decode(c,s,&discard,n);
        if (discard) ray_release(discard);
        if (err) return err;
        rows -= n;
    }
    return NULL;
}
typedef struct {
    ray_parquet_t* reader;
    ray_t** columns;
    const char** errors;
    int64_t rows;
} pq_work;
static const char* pq_decode_column(ray_parquet_t* r, int64_t i, ray_t** out, int64_t rows) {
    pq_schema schema = r->schema[r->selected[i]];
    /* Filter before interning: rejected text must not grow the query domain. */
    if (r->filter_pos >= 0 || r->text_pattern) schema.import_domain = NULL;
    return pq_decode(&r->cursors[i],&schema,out,rows);
}
static const char* pq_intern_selected(pq_column* c, ray_t** vector, ray_sym_domain_t* domain) {
    pq_symbol_scratch* scratch = pq_symbols(c);
    if (!scratch) return PQ_OOM_SYM_SCRATCH;
    ray_t* src = *vector;
    ray_t* dst = ray_sym_vec_new(RAY_SYM_W32,src->len);
    if (!dst || RAY_IS_ERR(dst)) { if (dst) ray_error_free(dst); return PQ_OOM_SYMBOL; }
    dst->sym_domain = domain; ray_sym_domain_retain(domain); dst->len = src->len;
    const char** strings = scratch->strings; size_t* lengths = scratch->lengths;
    uint64_t* hashes = scratch->hashes; int64_t* ids = scratch->ids;
    for (int64_t at = 0; at < src->len; at += 8192) {
        int64_t n = src->len-at < 8192 ? src->len-at : 8192;
        for (int64_t i = 0; i < n; i++) {
            strings[i] = ray_str_vec_get(src,at+i,&lengths[i]);
            hashes[i] = ray_hash_bytes(strings[i],lengths[i]);
        }
        if (!ray_sym_domain_intern_batch64(domain,n,strings,lengths,hashes,ids)) {
            ray_release(dst); return pq_any_nul(strings,lengths,n) ? PQ_SYM_NUL : PQ_OOM_SYM_DOMAIN;
        }
        for (int64_t i = 0; i < n; i++) {
            if (ids[i] < 0 || (uint64_t)ids[i] >= UINT32_MAX) { ray_release(dst); return "symbol domain exceeds W32"; }
            ((uint32_t*)ray_data(dst))[at+i] = (uint32_t)ids[i];
            if (!ids[i]) dst->attrs |= RAY_ATTR_HAS_NULLS;
        }
    }
    ray_release(src); *vector = dst; return NULL;
}
static void pq_decode_task(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker;
    pq_work* w = ptr; ray_parquet_t* r = w->reader;
    for (int64_t i = start; i < end; i++) if (!w->columns[i])
        w->errors[i] = pq_decode_column(r,i,&w->columns[i],w->rows);
}
int64_t ray_parquet_pages_skipped(const ray_parquet_t* r) {
    int64_t n = 0;
    if (r) for (int64_t i = 0; i < r->nselected; i++) n += r->cursors[i].pages_skipped;
    return n;
}
int64_t ray_parquet_bloom_skipped(const ray_parquet_t* r) { return r ? r->bloom_skipped : 0; }
int64_t ray_parquet_parallel_batches(const ray_parquet_t* r) { return r ? r->parallel_batches : 0; }

ray_t* ray_parquet_next(ray_parquet_t* r) {
    if (!r || r->failed) return pq_error("reader is closed or failed");
    if (ray_interrupted()) { r->failed = true; return ray_error("cancel","parquet scan interrupted"); }
    const char* err = NULL;
    int64_t rows;
    for (;;) {
        while (!r->group_left && r->group+1 < r->ngroups) {
            r->group++;
            int64_t bad;
            err = pq_start_group(r,&bad);
            if (err) { r->failed = true; return pq_col_error(r,err,bad); }
        }
        if (!r->group_left && r->emitted) return NULL;
        int64_t cap = r->group_batch > 0 ? r->group_batch : r->batch_rows;
        rows = r->group_left < cap ? r->group_left : cap;
        if (r->group_left && r->exclude_pos < r->nexcluded) {
            pq_interval range = r->excluded[r->exclude_pos];
            int64_t at = r->group_rows-r->group_left;
            if (at == range.lo) {
                for (int64_t i = 0; i < r->nselected; i++) {
                    pq_schema schema = r->schema[r->selected[i]]; schema.import_domain = NULL;
                    err = pq_discard(&r->cursors[i],&schema,range.hi-range.lo);
                    if (err) { r->failed = true; return pq_error(err); }
                }
                r->group_left -= range.hi-range.lo; r->exclude_pos++;
                continue;
            }
            if (rows > range.lo-at) rows = range.lo-at;
        }
        break;
    }
    ray_t* tbl = ray_table_new(r->noutput);
    if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : ray_error("oom",NULL);
    ray_t** cols = ray_calloc_raw((size_t)r->nselected*sizeof(*cols));
    uint8_t* keep = NULL;
    const char** errors = NULL;
    int64_t bad_col = -1;
    if (!cols) { ray_release(tbl); r->failed = true; return ray_error("oom",NULL); }
    ray_pool_t* pool = rows >= 4096 && r->nselected > 1 ? ray_pool_get() : NULL;
    if (ray_pool_par_dispatch_ok(pool,rows,4096)) {
        errors = ray_calloc_raw((size_t)r->nselected*sizeof(*errors));
        if (!errors) { err = PQ_OOM_TASK; goto fail; }
        pq_work work = {r,cols,errors,rows};
        ray_pool_dispatch_n(pool,pq_decode_task,&work,(uint32_t)r->nselected);
        r->parallel_batches++;
        for (int64_t i = 0; i < r->nselected; i++) {
            if (errors[i] || !cols[i]) { err = errors[i] ? errors[i] : "scan interrupted"; bad_col = i; goto fail; }
        }
    } else for (int64_t i = 0; i < r->nselected; i++) {
        err = pq_decode_column(r,i,&cols[i],rows);
        if (err) { bad_col = i; goto fail; }
    }
    int64_t kept = rows;
    if (r->filter_pos >= 0 && rows) {
        keep = ray_alloc_raw((size_t)rows);
        if (!keep) { err = PQ_OOM_SELECTION; goto fail; }
        ray_t* f = cols[r->filter_pos]; kept = 0;
        for (int64_t i = 0; i < rows; i++) {
            int64_t value = f->type == RAY_I16 ? ((int16_t*)ray_data(f))[i] :
                            f->type == RAY_I32 ? ((int32_t*)ray_data(f))[i] : ((int64_t*)ray_data(f))[i];
            keep[i] = ray_vec_is_null(f,i) ? r->filter_nulls : value >= r->filter_lo && value <= r->filter_hi;
            kept += keep[i];
        }
    }
    if (r->text_pattern && rows) {
        if (!keep) keep = ray_alloc_raw((size_t)rows);
        if (!keep) { err = PQ_OOM_SELECTION; goto fail; }
        const char* pat = ray_str_ptr(r->text_pattern); size_t pn = ray_str_len(r->text_pattern);
        ray_glob_compiled_t compiled = ray_glob_compile(pat,pn);
        kept = 0;
        for (int64_t i = 0; i < rows; i++) {
            size_t len; const char* str = ray_str_vec_get(cols[r->text_pos],i,&len);
            keep[i] = compiled.shape == RAY_GLOB_SHAPE_NONE ? ray_glob_match(str,len,pat,pn) :
                ray_glob_match_compiled(&compiled,str,len);
            kept += keep[i];
        }
    }
    for (int64_t c = 0; c < r->noutput; c++) {
        ray_t* v = cols[c];
        if (kept != rows) {
            size_t esz = ray_sym_elem_size(v->type,v->attrs); uint8_t* data = ray_data(v); int64_t dst = 0;
            for (int64_t i = 0; i < rows; i++) if (keep[i]) {
                if (dst != i) memcpy(data+(size_t)dst*esz,data+(size_t)i*esz,esz);
                dst++;
            }
            v->len = kept;
        }
        if (v->type == RAY_STR && r->schema[r->selected[c]].import_domain) {
            err = pq_intern_selected(&r->cursors[c],&cols[c],r->schema[r->selected[c]].import_domain);
            if (err) goto fail;
            v = cols[c];
        }
        tbl = ray_table_add_col(tbl,r->schema[r->selected[c]].name,v);
        if (!tbl || RAY_IS_ERR(tbl)) { err = PQ_OOM_TABLE; goto fail; }
    }
    r->group_left -= rows; r->emitted = true;
    for (int64_t c = 0; c < r->nselected; c++) ray_release(cols[c]);
    ray_free_raw(cols); ray_free_raw(keep); ray_free_raw(errors);
    return tbl;
fail:
    for (int64_t c = 0; c < r->nselected; c++) if (cols[c]) ray_release(cols[c]);
    ray_free_raw(cols); ray_free_raw(keep); ray_free_raw(errors);
    if (tbl && RAY_IS_ERR(tbl)) ray_error_free(tbl);   /* a failed add_col: its error, the table consumed */
    else if (tbl) ray_release(tbl);
    r->failed = true;
    if (ray_interrupted()) return ray_error("cancel","parquet scan interrupted");
    return pq_col_error(r,err,bad_col >= 0 ? r->selected[bad_col] : -1);
}

/* Optional Rayfall scan settings: {columns: [x y] range: {column: k min: 1 max: 9}}.
 * The C cursor also exposes the same range directly, without language objects. */
static ray_t* pq_option(ray_t* options, const char* name) {
    ray_t* key = ray_sym(ray_sym_intern(name,strlen(name)));
    if (!key || RAY_IS_ERR(key)) return key;
    ray_t* result = ray_dict_get(options,key); ray_release(key); return result;
}
/* An option's value let go: a value released, or the error of a failed key
 * allocation freed (a release leaves an error, #1916). */
static void pq_drop(ray_t* v) {
    if (v && RAY_IS_ERR(v)) ray_error_free(v);
    else if (v) ray_release(v);
}
static ray_t* pq_import_types(ray_parquet_t* r, ray_t* types);
static ray_t* pq_strict_option(ray_parquet_t* r, ray_t* options) {
    ray_t* strict = pq_option(options,"strict");
    if (!strict) return NULL;
    if (RAY_IS_ERR(strict)) return strict;   /* the lookup itself failed: its error, owned here */
    bool valid = strict->type == -RAY_BOOL;
    if (valid) for (int64_t c = 0; c < r->ncols; c++) r->schema[c].strict = strict->b8 != 0;
    ray_release(strict);
    return valid ? NULL : pq_error("strict must be a boolean");
}
static ray_t* pq_scan_types(ray_parquet_t* r, ray_t* types) {
    if (types && types->type != RAY_SYM) return pq_error("types must be a symbol vector");
    ray_t* err = pq_import_types(r,types);
    if (err) return err;
    for (int64_t c = 0; c < r->ncols; c++) if (r->schema[c].native_symbol) {
        if (!r->scan_domain) r->scan_domain = ray_sym_domain_new();
        if (!r->scan_domain) return ray_error("oom",NULL);
        r->schema[c].import_domain = r->scan_domain;
    }
    return NULL;
}
static ray_t* pq_open_options(const char* path, ray_t* options, ray_parquet_t** out) {
    if (!options || options->type != RAY_DICT) return ray_parquet_open(path,options,PQ_BATCH,out);
    *out = NULL;
    ray_t* keys = ray_dict_keys(options);
    if (!keys || keys->type != RAY_SYM) return pq_error("scan option keys must be symbols");
    for (int64_t i = 0; i < keys->len; i++) {
        ray_t* key = ray_sym_vec_cell(keys,i); const char* k = key ? ray_str_ptr(key) : NULL;
        if (!k || (strcmp(k,"columns") && strcmp(k,"range") && strcmp(k,"types") && strcmp(k,"strict"))) return pq_error("unknown scan option");
    }
    ray_t* columns = pq_option(options,"columns");
    ray_t* range = pq_option(options,"range");
    ray_t* types = pq_option(options,"types");
    ray_t* err = NULL;
    /* a lookup that failed answers its own error (oom), not one about the
     * options (#1918) */
    ray_t** got[] = { &columns, &range, &types };
    for (int i = 0; i < 3; i++)
        if (*got[i] && RAY_IS_ERR(*got[i])) {
            if (!err) err = *got[i]; else ray_error_free(*got[i]);
            *got[i] = NULL;
        }
    if (err) goto done;
    err = ray_parquet_open(path,columns,PQ_BATCH,out);
    if (!err) err = pq_scan_types(*out,types);
    if (!err) err = pq_strict_option(*out,options);
    if (err || !range) goto done;
    if (range->type != RAY_DICT) { err = pq_error("range must be {column: name min: lo max: hi}"); goto done; }
    ray_t* name = pq_option(range,"column"); ray_t* lo = pq_option(range,"min"); ray_t* hi = pq_option(range,"max");
    ray_t** rgot[] = { &name, &lo, &hi };
    for (int i = 0; i < 3; i++)   /* a failed lookup: its own error, as above */
        if (*rgot[i] && RAY_IS_ERR(*rgot[i])) {
            if (!err) err = *rgot[i]; else ray_error_free(*rgot[i]);
            *rgot[i] = NULL;
        }
    if (err) {}
    else if (!name || !lo || !hi || name->type != -RAY_SYM || lo->type != -RAY_I64 || hi->type != -RAY_I64)
        err = pq_error("range expects a symbol column and two I64 bounds");
    else err = ray_parquet_range(*out,name->i64,lo->i64,hi->i64);
    pq_drop(name); pq_drop(lo); pq_drop(hi);
done:
    pq_drop(columns); pq_drop(range); pq_drop(types);
    if (err && *out) { ray_parquet_close(*out); *out = NULL; }
    return err;
}

/* Row-group tasks share only immutable mapping/schema data. Each task owns its
 * cursors, page buffers, dictionary and selection. The parent outlives the join.
 * Cursors for the first `nselected` of the parent's selected columns (all of
 * them, or the one column a direct import task sets). */
static ray_parquet_t* pq_group_reader(const ray_parquet_t* parent, int64_t group, int64_t nselected) {
    ray_parquet_t* r = ray_calloc_raw(sizeof(*r));
    if (!r) return NULL;
    r->borrowed = true; r->map = parent->map; r->size = parent->size; r->data_end = parent->data_end;
    r->schema = parent->schema; r->groups = parent->groups; r->ncols = parent->ncols; r->nleaves = parent->nleaves;
    r->ngroups = group+1; r->group = group-1; r->batch_rows = parent->batch_rows;
    r->nselected = nselected; r->noutput = parent->noutput;
    r->filter_pos = parent->filter_pos; r->filter_lo = parent->filter_lo; r->filter_hi = parent->filter_hi;
    r->filter_nulls = parent->filter_nulls;
    r->compress = parent->compress;
    r->symcol = parent->symcol;
    r->reproducible = parent->reproducible;
    r->text_pattern = parent->text_pattern; r->text_pos = parent->text_pos;
    r->selected = ray_alloc_raw((size_t)r->nselected*sizeof(*r->selected));
    r->cursors = ray_calloc_raw((size_t)r->nselected*sizeof(*r->cursors));
    if (!r->selected || !r->cursors) { ray_parquet_close(r); return NULL; }
    for (int64_t i = 0; i < r->nselected; i++) pq_cursor_budget(&r->cursors[i]);
    memcpy(r->selected,parent->selected,(size_t)r->nselected*sizeof(*r->selected));
    return r;
}
static ray_pool_t* pq_group_pool(ray_parquet_t* r) {
    ray_pool_t* pool = r->ngroups > 1 ? ray_pool_get() : NULL;
    return ray_pool_par_dispatch_ok(pool,r->ngroups,2) ? pool : NULL;
}
static ray_t* pq_append_table(ray_t** vectors, ray_t* batch, int64_t ncols) {
    int64_t nr = ray_table_nrows(batch);
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* src = ray_table_col_idx(batch,c);
        if (src && RAY_IS_ERR(src)) return src;
        if (src->type == RAY_STR) {
            for (int64_t i = 0; i < nr; i++) {
                size_t n; const char* p = ray_str_vec_get(src,i,&n);
                ray_t* v = ray_str_vec_append(vectors[c],p,n);
                if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom",NULL);
                vectors[c] = v;
            }
        } else {
            /* unscanned: the flag is raised from src's own below */
            ray_t* v = ray_vec_append_raw_unmarked(vectors[c],ray_data(src),nr);
            if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom",NULL);
            vectors[c] = v;
        }
        vectors[c]->attrs |= src->attrs & RAY_ATTR_HAS_NULLS;
    }
    return NULL;
}
/* An error object carries its code; its message is the raising thread's
 * (ray_error_msg, thread local).  A pool task that fails on a worker notes
 * that message here, the lowest failed task's kept, and the thread that
 * reports the task's error raises it again with it (pq_task_msg_raise):
 * otherwise only the code reached the caller. */
typedef struct {
    _Atomic(bool) busy;   /* a spin lock, taken only on a failure */
    int64_t task;         /* the lowest failed task noted, INT64_MAX: none */
    char msg[256];
} pq_task_msg;
static void pq_task_msg_reset(pq_task_msg* m) {
    atomic_init(&m->busy,false); m->task = INT64_MAX; m->msg[0] = 0;
}
/* After `task` failed with an error raised on this thread. */
static void pq_task_msg_note(pq_task_msg* m, int64_t task) {
    if (!m) return;
    const char* s = ray_error_msg();
    while (atomic_exchange_explicit(&m->busy,true,memory_order_acquire)) RAY_CPU_RELAX();
    if (task < m->task) { m->task = task; snprintf(m->msg,sizeof(m->msg),"%s",s ? s : ""); }
    atomic_store_explicit(&m->busy,false,memory_order_release);
}
/* `task`'s error `e`, reported on this thread, the tasks joined: raised again
 * with the message noted for it (none when it had none). */
static ray_t* pq_task_msg_raise(pq_task_msg* m, int64_t task, ray_t* e) {
    if (!m || !e || !RAY_IS_ERR(e) || m->task != task) return e;
    char code[8];
    snprintf(code,sizeof(code),"%s",ray_err_code(e));
    ray_t* again = m->msg[0] ? ray_error(code,"%s",m->msg) : ray_error(code,NULL);
    ray_error_free(e);
    return again;
}
static ray_t* pq_materialize(ray_parquet_t* r);
typedef struct { ray_parquet_t* parent; int64_t first; ray_t** tables; pq_task_msg* emsg; } pq_read_work;
static void pq_read_group(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; pq_read_work* w = ptr;
    for (int64_t i = start; i < end; i++) {
        ray_parquet_t* r = pq_group_reader(w->parent,w->first+i,w->parent->nselected);
        w->tables[i] = r ? pq_materialize(r) : ray_error("oom",NULL);
        if (w->tables[i] && RAY_IS_ERR(w->tables[i])) pq_task_msg_note(w->emsg,i);
    }
}
static ray_t* pq_materialize(ray_parquet_t* r) {
    ray_t* err = NULL;
    ray_t** vectors = ray_calloc_raw((size_t)r->noutput*sizeof(*vectors));
    if (!vectors) { ray_parquet_close(r); return ray_error("oom",NULL); }
    for (int64_t c = 0; c < r->noutput; c++) {
        pq_schema* schema = &r->schema[r->selected[c]];
        vectors[c] = schema->import_domain ? ray_sym_vec_new(RAY_SYM_W32,0) : ray_vec_new((int8_t)schema->type,0);
        if (!vectors[c] || RAY_IS_ERR(vectors[c])) {
            err = vectors[c] ? vectors[c] : ray_error("oom",NULL); vectors[c] = NULL; goto done;
        }
        if (schema->import_domain) {
            vectors[c]->sym_domain = schema->import_domain;
            ray_sym_domain_retain(schema->import_domain);
        }
    }
    ray_pool_t* pool = pq_group_pool(r);
    if (pool) {
        /* Bound temporary materialized output to one wave, retain source order. */
        uint32_t width = ray_pool_total_workers(pool);
        if (width > RAY_POOL_INIT_TASKS) width = RAY_POOL_INIT_TASKS;
        ray_t** tables = ray_calloc_raw((size_t)width*sizeof(*tables));
        if (!tables) { err = ray_error("oom",NULL); goto done; }
        pq_task_msg emsg;   /* the failed groups' messages, a wave at a time */
        for (int64_t first = 0; first < r->ngroups && !err; first += width) {
            uint32_t n = r->ngroups-first < width ? (uint32_t)(r->ngroups-first) : width;
            memset(tables,0,(size_t)n*sizeof(*tables));
            pq_task_msg_reset(&emsg);
            pq_read_work work = {r,first,tables,&emsg};
            ray_pool_dispatch_n(pool,pq_read_group,&work,n);
            for (uint32_t i = 0; i < n; i++) {
                ray_t* batch = tables[i];
                if (!err) {
                    if (!batch) err = ray_error("cancel","parquet scan interrupted");
                    else if (RAY_IS_ERR(batch)) { err = pq_task_msg_raise(&emsg,i,batch); batch = NULL; }
                    else err = pq_append_table(vectors,batch,r->noutput);
                }
                /* an error past the one reported: freed (release leaves errors) */
                if (batch) { if (RAY_IS_ERR(batch)) ray_error_free(batch); else ray_release(batch); }
            }
        }
        ray_free_raw(tables);
        if (err) goto done;
    } else for (;;) {
        ray_t* batch = ray_parquet_next(r);
        if (!batch) break;
        if (RAY_IS_ERR(batch)) { err = batch; goto done; }
        err = pq_append_table(vectors,batch,r->noutput);
        ray_release(batch);
        if (err) goto done;
    }
    err = ray_table_new(r->noutput);
    for (int64_t c = 0; c < r->noutput && err && !RAY_IS_ERR(err); c++)
        err = ray_table_add_col(err,r->schema[r->selected[c]].name,vectors[c]);
done:
    for (int64_t c = 0; c < r->noutput; c++) if (vectors[c]) ray_release(vectors[c]);
    ray_free_raw(vectors); ray_parquet_close(r);
    return err ? err : ray_error("oom",NULL);
}

ray_t* ray_parquet_read(const char* path, ray_t* columns) {
    ray_parquet_t* r = NULL;
    ray_t* err = pq_open_options(path,columns,&r);
    return err ? err : pq_materialize(r);
}

ray_t* ray_parquet_metadata(const char* path) {
    ray_parquet_t* r = NULL; ray_t* err = pq_open_impl(path,NULL,PQ_BATCH,&r,true);
    if (err) return err;
    const char* names[] = {"row_group","column","physical_type","ray_type","codec","rows","compressed_bytes","uncompressed_bytes","statistics","page_index","bloom_filter","unsupported"};
    enum { N = 12 };
    ray_t* v[N] = {0}; pq_span* cols = NULL;
    int64_t count = r->ngroups*r->ncols;
    if ((uint64_t)count > PQ_MAX_FOOTER/(N*sizeof(int64_t))) {
        ray_parquet_close(r); return pq_error("metadata result exceeds 64 MiB");
    }
    for (int i = 0; i < N; i++) {
        v[i] = i == 1 || i == 3 || i == 11 ? ray_sym_vec_new(RAY_SYM_W64,count) : ray_vec_new(RAY_I64,count);
        if (!v[i] || RAY_IS_ERR(v[i])) { err = v[i]; v[i] = NULL; goto done; }
        v[i]->len = count;
    }
    cols = ray_alloc_raw((size_t)r->ncols*sizeof(*cols));
    if (!cols) goto done;
    for (int64_t g = 0; g < r->ngroups; g++) {
        int64_t nr;
        if (!pq_group_columns(r,g,cols,&nr,NULL)) { err = pq_error("invalid row group metadata"); goto done; }
        pq_span gf[8];
        if (!pq_fields(r->groups[g],gf,8)) { err = pq_error("invalid row group"); goto done; }
        pq_cur cc = {gf[1].p,gf[1].end,false}; uint8_t ct; pq_list(&cc,&ct);
        for (int64_t c = 0; c < r->ncols; c++) {
            int64_t row = g*r->ncols+c; pq_span mf[17], ch, cf[10];
            const pq_schema* sc = &r->schema[c];
            if (sc->refusal) {      /* described, not read: only the reason and the row count are known */
                int64_t cells[N] = {g,sc->name,sc->physical,0,0,nr,0,0,0,0,0,ray_sym_intern(sc->refusal,strlen(sc->refusal))};
                const char* tn = "unsupported"; cells[3] = ray_sym_intern(tn,strlen(tn));
                for (int i = 0; i < N; i++) ((int64_t*)ray_data(v[i]))[row] = cells[i];
                for (int k = 0; k < sc->leaves; k++) if (!pq_element(&cc,12,&ch)) { err = pq_error("invalid column metadata"); goto done; }
                if (sc->physical < 0 && ray_vec_set_null_checked(v[2],row,true) != RAY_OK) { err = pq_error("unrepresentable null"); goto done; }
                for (int i = 4; i < 8; i++) if (i != 5 && ray_vec_set_null_checked(v[i],row,true) != RAY_OK) { err = pq_error("unrepresentable null"); goto done; }
                continue;
            }
            if (!pq_fields(cols[c],mf,17) || !pq_element(&cc,12,&ch) || !pq_fields(ch,cf,10)) {
                err = pq_error("invalid column metadata"); goto done;
            }
            const char* tn = ray_type_name((int8_t)r->schema[c].type);
            int64_t cells[N] = {g,r->schema[c].name,r->schema[c].physical,ray_sym_intern(tn,strlen(tn)),
                pq_get(mf[4],-1),nr,pq_get(mf[7],-1),pq_get(mf[6],-1),!!mf[12].type,
                !!cf[4].type && !!cf[6].type,!!mf[14].type,0};
            for (int i = 0; i < N; i++) ((int64_t*)ray_data(v[i]))[row] = cells[i];
            if (ray_vec_set_null_checked(v[11],row,true) != RAY_OK) { err = pq_error("unrepresentable null"); goto done; }
        }
    }
    err = ray_table_new(N);
    for (int i = 0; i < N && err && !RAY_IS_ERR(err); i++)
        err = ray_table_add_col(err,ray_sym_intern(names[i],strlen(names[i])),v[i]);
done:
    for (int i = 0; i < N; i++) if (v[i]) ray_release(v[i]);
    ray_free_raw(cols); ray_parquet_close(r);
    return err ? err : ray_error("oom",NULL);
}

static bool pq_safe_name(const char* s) {
    if (!s || !*s || *s == '.') return false;
    for (; *s; s++) if (*s == '/' || *s == '\\' || *s == ':') return false;
    return true;
}
/* Import schemas are positional, like CSV schemas. Unannotated integer dates
 * and timestamps require explicit UNIX_* units rather than guessing epochs. */
static ray_t* pq_import_types(ray_parquet_t* r, ray_t* types) {
    if (!types) return NULL;
    if (types->type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(types);
        if (!keys || keys->type != RAY_SYM) return pq_error("import option keys must be symbols");
        for (int64_t i = 0; i < keys->len; i++) {
            ray_t* key = ray_sym_vec_cell(keys,i); const char* k = key ? ray_str_ptr(key) : NULL;
            if (!k || (strcmp(k,"types") && strcmp(k,"strict") && strcmp(k,"rows") && strcmp(k,"compress") && strcmp(k,"symfile") &&
                       strcmp(k,"reproducible"))) return pq_error("unknown import option");
        }
        ray_t* err = pq_strict_option(r,types);
        ray_t* rows = pq_option(types,"rows");
        if (rows && RAY_IS_ERR(rows)) {          /* the lookup itself failed */
            if (!err) err = rows; else ray_error_free(rows);
            rows = NULL;
        }
        if (!err && rows) {
            if (rows->type != -RAY_I64 || rows->i64 < 1 || rows->i64 > PQ_MAX_PART_ROWS)
                err = pq_error("partition rows must be 1..1048576");
            else r->batch_rows = rows->i64;
        }
        if (rows) ray_release(rows);
        ray_t* cmp = pq_option(types,"compress");
        if (cmp && RAY_IS_ERR(cmp)) {            /* the lookup itself failed */
            if (!err) err = cmp; else ray_error_free(cmp);
            cmp = NULL;
        }
        if (!err && cmp) {
            if (cmp->type != -RAY_BOOL) err = ray_error("domain","parquet: compress must be true or false");
            else r->compress = cmp->b8 ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF;
        }
        if (cmp) ray_release(cmp);
        ray_t* rep = pq_option(types,"reproducible");
        if (rep && RAY_IS_ERR(rep)) {            /* the lookup itself failed */
            if (!err) err = rep; else ray_error_free(rep);
            rep = NULL;
        }
        if (!err && rep) {
            if (rep->type != -RAY_BOOL) err = ray_error("domain","parquet: reproducible must be true or false");
            else r->reproducible = rep->b8;
        }
        if (rep) ray_release(rep);
        if (!err) {
            ray_symfile_t layout;
            err = ray_symfile_opt_parse(types,&layout);
            if (!err) r->symcol = layout == RAY_SYMFILE_COLUMN;
            ray_t* sf = err ? NULL : pq_option(types,"symfile");
            if (sf && !RAY_IS_ERR(sf)) r->symfile = true;
            pq_drop(sf);
        }
        ray_t* schema = pq_option(types,"types");
        if (schema && RAY_IS_ERR(schema)) {      /* the lookup itself failed */
            if (!err) err = schema; else ray_error_free(schema);
            schema = NULL;
        }
        if (!err && schema && schema->type != RAY_SYM) err = pq_error("types must be a symbol vector");
        if (!err) err = pq_import_types(r,schema);
        if (schema) ray_release(schema);
        return err;
    }
    if (types->type != RAY_SYM || types->len != r->ncols) return pq_error("import types must match the Parquet columns");
    for (int64_t c = 0; c < r->ncols; c++) {
        ray_t* atom = ray_sym_vec_cell(types,c); const char* name = atom ? ray_str_ptr(atom) : NULL;
        pq_schema* s = &r->schema[c];
        if (!name) return pq_error("invalid import type");
        if (s->refusal) continue;      /* not readable: its type is moot */
        if (!strcmp(name,"SYM") && s->type == RAY_STR) { s->native_symbol = true; continue; }
        if (!strcmp(name,ray_type_name((int8_t)s->type))) continue;
        bool integer = (s->type == RAY_I16 || s->type == RAY_I32 || s->type == RAY_I64);
        if (!integer) return pq_error("unsupported import type conversion");
        if (!strcmp(name,"I16")) s->type = RAY_I16;
        else if (!strcmp(name,"I32")) s->type = RAY_I32;
        else if (!strcmp(name,"I64")) s->type = RAY_I64;
        else if (!strcmp(name,"UNIX_DATE")) s->type = RAY_DATE;
        else {
            int64_t scale = !strcmp(name,"UNIX_SECONDS") ? 1000000000 :
                !strcmp(name,"UNIX_MILLIS") ? 1000000 : !strcmp(name,"UNIX_MICROS") ? 1000 :
                !strcmp(name,"UNIX_NANOS") ? 1 : 0;
            if (!scale) return pq_error("unsupported import type; raw integer timestamps require explicit UNIX_* units");
            s->type = RAY_TIMESTAMP; s->scale = scale;
        }
    }
    return NULL;
}
/* The row groups of one or several readers, written as a single list of tasks so
 * that the groups of many small files run in parallel, not file by file. */
/* A unit of work is one partition, or several of one row group, or, for small
 * groups, the whole groups [a,b) (positions in the batch's flat list of row
 * groups, across files) packed into one partition, or a slice of a large
 * group: its rows [lo, lo+rows), from partition part on. A reader without a
 * row group is a unit of its own with a == b. */
typedef struct { int f; int64_t a, b, part, lo, rows; } pq_unit;   /* rows > 0: a slice (pq_write_slice) */
typedef struct {
    ray_parquet_t* const* parents; /* the readers */
    const int64_t* starts;         /* per reader: its first flat group; nparents+1 entries */
    const pq_unit* units;
    int nparents;
    const char *root, *table;
    ray_t** errors;                /* per unit */
    bool durable;
    pq_task_msg* emsg;             /* the failed units' messages */
    int64_t* fail_at;              /* per packed unit: the flat group it failed in, else -1 */
    struct pq_dicts* dicts;        /* the groups' dictionaries read before the tasks (slices, seeding), or NULL */
} pq_native_work;
/* A column chunk's dictionary page, decoded and interned once before the
 * tasks run, for every reader of the group to borrow (pq_lend_dicts). */
typedef struct {
    uint8_t* dict; pq_string* strings; int64_t* symbol_ids;
    int64_t count;
    const uint8_t *at, *after; /* the page's start and the chunk past it; NULL: none, read as before */
    uint32_t* rows;            /* or the chunk's rows' positions (seeded, PLAIN pages), from `at` to `after` */
} pq_shared_dict;
static void pq_dicts_free_one(pq_shared_dict* d) {
    ray_free_raw(d->dict); ray_free_raw(d->strings); ray_free_raw(d->symbol_ids); ray_free_raw(d->rows);
    memset(d,0,sizeof(*d));
}
typedef struct pq_dicts {
    int64_t nsel;
    pq_shared_dict* d;      /* [flat group * nsel + selected column] */
    _Atomic(int64_t)* refs; /* per flat group: the units yet to finish with it */
    int64_t* counts;        /* the domain's count before the groups and after each, or NULL */
} pq_dicts;
/* Whether a symbol column chunk (its metadata fields mf) holds strings
 * outside its dictionary page: data pages not of dictionary ids, by its
 * encoding stats, or no stats to say. */
static int pq_value_pages(pq_span stats);
static bool pq_chunk_values(const pq_span* mf) {
    int64_t dict = pq_get(mf[11],-1), data = pq_get(mf[9],-1);
    return dict < 4 || dict >= data || pq_value_pages(mf[13]) != 0;
}
/* The seeding (#1681): the dictionary pages of an import's symbol column
 * chunks taken into their domains in the order one worker meets them,
 * before the tasks that decode the chunks, so that every task finds its
 * dictionary's strings there and the positions are the same at any worker
 * count.  A chunk whose strings are all its dictionary page's (the
 * encoding stats say so: pq_chunk_values) is seeded by that page.  One with
 * strings outside it (PLAIN pages) is seeded only under the reproducible
 * option (#1706), by decoding it whole: every string the decoder meets
 * looked up, those not found copied out in order (pq_seed_list), each row
 * given its entry; without the option its tasks intern its strings as they
 * meet them, as before.  The chunks are read,
 * hashed and looked up (against an import dictionary) in parallel, a
 * window at a time, against the domain as the earlier windows left it, and
 * their strings not found then interned in chunk order.  A page's ids, then
 * its positions, or a decoded chunk's rows' positions (4 bytes a row), may
 * be kept (`lend`) for the chunk's tasks to borrow instead of reading the
 * chunk's pages again (within a sixty-fourth of memory, freed as the tasks
 * finish with them); a symbol column's decode reads nothing else of them. */
typedef struct {
    ray_parquet_t* r; int64_t c;   /* the reader and the schema column */
    pq_span meta; int64_t rows;    /* the chunk and its group's rows */
    bool values;                   /* strings outside its dictionary page (the reproducible option): decoded whole */
    bool lend;                     /* its ids kept as the positions, in `dict` (no strings), or its rows' */
    int64_t count;                 /* the domain's count once its strings are in */
    pq_shared_dict dict;           /* the page read (symbol_ids: the positions, -1 not found yet) */
    const char** strs; size_t* lens; uint64_t* hashes;   /* its strings, while seeding */
    const char* err;               /* the decoder's reason the page cannot be read, or NULL */
    int64_t dict_entries;          /* its page's entries, or its strings met (the trace's) */
    pq_seed_list* list;            /* values: its strings met, in order */
    uint32_t* rowpos;              /* values: its rows' entries + 1 (0: null), then their positions */
} pq_seed_job;
static void pq_seed_job_scratch_free(pq_seed_job* j) {
    ray_free_raw(j->strs); ray_free_raw(j->lens); ray_free_raw(j->hashes);
    j->strs = NULL; j->lens = NULL; j->hashes = NULL;
    if (j->list) { pq_seed_list_free(j->list); ray_free_raw(j->list); j->list = NULL; }
}
/* A chunk with PLAIN pages decoded whole as the decoder decodes it, its
 * strings into j->list (pq_seed_list) and its rows' entries into j->rowpos:
 * j->err on failure, the decoder's reason. */
static void pq_seed_read_values(pq_seed_job* j, int64_t offset, int64_t bytes, int64_t codec) {
    ray_parquet_t* r = j->r;
    pq_column col;
    memset(&col,0,sizeof(col));
    pq_cursor_budget(&col);   /* the DBA arena's ceiling, as every reader cursor has */
    col.metadata = j->meta;
    col.chunk = (pq_cur){r->map+offset,r->map+offset+bytes,false};
    col.codec = (int)codec; col.chunk_left = j->rows; col.optional = r->schema[j->c].optional;
    pq_schema s = r->schema[j->c];
    j->list = ray_calloc_raw(sizeof(*j->list));
    j->rowpos = ray_alloc_raw((size_t)(j->rows ? j->rows : 1)*sizeof(*j->rowpos));
    if (!j->list || !j->rowpos) { j->err = PQ_OOM_SYM_SEED; return; }
    j->list->dom = s.import_domain;
    col.seed = j->list;
    j->dict.at = col.chunk.p; j->dict.after = col.chunk.end;   /* the whole chunk, when lent */
    const char* err = NULL;
    /* every page decoded (pq_discard would step over whole pages unread) */
    for (int64_t at = 0; at < j->rows && !err;) {
        int64_t n = j->rows-at < PQ_BATCH ? j->rows-at : PQ_BATCH;
        ray_t* v = NULL;
        err = ray_interrupted() ? "scan interrupted" : pq_decode(&col,&s,&v,n);
        if (!err) {
            const uint32_t* e = ray_data(v);
            memcpy(j->rowpos+at,e,(size_t)n*sizeof(*e));
            /* the decoder's check on a position 0 that is no null: a
             * dictionary entry "" (PLAIN pages check their own) */
            for (int64_t i = 0; s.strict && i < n && !err; i++)
                if (e[i] && !j->list->len[e[i]-1]) err = "nonnull empty text collides with native null";
        }
        if (v) ray_release(v);
        at += n;
    }
    j->dict_entries = j->list->n;
    ray_free_raw(col.rebuild); ray_free_raw(col.sym_arena);
    ray_free_raw(col.page); ray_free_raw(col.symbols);
    ray_free_raw(col.dict); ray_free_raw(col.strings); ray_free_raw(col.symbol_ids);
    if (err) j->err = err;
}
/* A chunk's dictionary page read as the decoder reads it (pq_page), its
 * strings hashed and looked up in the domain: j->err on failure. */
static void pq_seed_read(pq_seed_job* j) {
    ray_parquet_t* r = j->r;
    pq_span mf[17];
    if (ray_interrupted()) { j->err = "scan interrupted"; return; }
    if (!pq_fields(j->meta,mf,17)) { j->err = "invalid column metadata"; return; }
    int64_t offset = pq_get(mf[9],-1), dict = pq_get(mf[11],-1), bytes = pq_get(mf[7],-1);
    int64_t codec = pq_get(mf[4],-1);
    if (!pq_codec_supported(codec)) { j->err = PQ_CODEC_ERR; return; }
    if (dict >= 0) { if (dict > offset) { j->err = "dictionary follows data"; return; } offset = dict; }
    if (offset < 4 || bytes < 0 || (uint64_t)offset > r->data_end || (uint64_t)bytes > r->data_end-(size_t)offset) {
        j->err = "column chunk outside file data"; return;
    }
    if (j->values) { pq_seed_read_values(j,offset,bytes,codec); return; }
    pq_column col;
    memset(&col,0,sizeof(col));
    col.codec = (int)codec;
    pq_schema s = r->schema[j->c];
    ray_sym_domain_t* dom = s.import_domain;
    s.import_domain = NULL;   /* the strings only: interned in order by pq_seed_chunks */
    pq_cur chunk = {r->map+offset,r->map+offset+bytes,false};
    pq_span f[10]; int64_t raw, size, count = 0;
    const uint8_t* payload;
    const char* err;
    if (!(err = pq_page_take(&chunk,f,&raw,&size,&payload)) && !(err = pq_page_crc(f,payload,size))) {
        if (pq_get(f[1],-1) != 2) err = "invalid dictionary page";
        else if (!pq_dict_page(&col,&s,f,payload,size,raw,&count))
            err = PQ_PAGE_ERR(&col,"invalid dictionary page");
    }
    j->dict = (pq_shared_dict){col.dict,col.strings,NULL,col.dict_count,r->map+offset,chunk.p,NULL};
    ray_free_raw(col.page); ray_free_raw(col.symbols);
    if (err) { j->err = err; return; }
    j->dict_entries = count;
    size_t n = (size_t)(count ? count : 1);
    j->dict.symbol_ids = ray_alloc_raw(n*sizeof(int64_t));
    j->strs = ray_alloc_raw(n*sizeof(*j->strs)); j->lens = ray_alloc_raw(n*sizeof(*j->lens));
    j->hashes = ray_alloc_raw(n*sizeof(*j->hashes));
    if (!j->dict.symbol_ids || !j->strs || !j->lens || !j->hashes) { j->err = PQ_OOM_SYM_SEED; return; }
    for (int64_t i = 0; i < count; i++) {
        j->strs[i] = (const char*)j->dict.strings[i].p; j->lens[i] = j->dict.strings[i].n;
        j->hashes[i] = ray_hash_bytes(j->strs[i],j->lens[i]);
    }
    /* an import dictionary takes the strings in order one at a time
     * (pq_seed_intern): the ones it holds already, looked up here across
     * the pool, are not taken again (nothing found when it cannot be looked
     * up); a file domain's batch looks its strings up across the pool itself */
    ray_symimp_t* imp = ray_sym_domain_import(dom);
    if (!count || !imp || !ray_symimp_find_batch(imp,count,j->strs,j->lens,j->hashes,j->dict.symbol_ids))
        for (int64_t i = 0; i < count; i++) j->dict.symbol_ids[i] = -1;
}
/* What the in-order interning keeps between chunks: its scratch arrays
 * (grown to the largest chunk) and the first failure. */
typedef struct {
    int64_t cap; const char** strs; size_t* lens; uint64_t* hashes; uint32_t* h32; int64_t* ids;
    int64_t* miss; int64_t* added;   /* an import dictionary's: the strings still not found, their positions */
    const char* err; int64_t bad;
} pq_seed_state;
/* An import dictionary's lookups of a chunk's strings, across the pool. */
typedef struct { ray_symimp_t* imp; const char* const* strs; const size_t* lens; const uint64_t* hashes; int64_t* ids; } pq_seed_find;
static void pq_seed_find_task(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; pq_seed_find* f = ptr;
    if (!ray_symimp_find_batch(f->imp,end-start,f->strs+start,f->lens+start,f->hashes+start,f->ids+start))
        for (int64_t i = start; i < end; i++) f->ids[i] = -1;
}
/* A chunk's strings not found into its domain, in the page's order: as one
 * batch, which a file domain probes, deduplicates and appends across the
 * pool (from the coordinator), positions in batch order; an import
 * dictionary takes it in its own batches. */
static bool pq_seed_intern(pq_seed_job* j, pq_seed_state* st) {
    ray_sym_domain_t* dom = j->r->schema[j->c].import_domain;
    pq_seed_list* l = j->list;
    int64_t* pos = l ? l->pos : j->dict.symbol_ids, cnt = l ? l->n : j->dict.count, m = 0;
    for (int64_t i = 0; i < cnt; i++) m += pos[i] < 0;
    if (!m) return true;
    if (m > st->cap) {
        ray_free_raw(st->strs); ray_free_raw(st->lens); ray_free_raw(st->hashes); ray_free_raw(st->h32); ray_free_raw(st->ids);
        ray_free_raw(st->miss); ray_free_raw(st->added);
        st->strs = ray_alloc_raw((size_t)m*sizeof(*st->strs)); st->lens = ray_alloc_raw((size_t)m*sizeof(*st->lens));
        st->hashes = ray_alloc_raw((size_t)m*sizeof(*st->hashes)); st->h32 = ray_alloc_raw((size_t)m*sizeof(*st->h32));
        st->ids = ray_alloc_raw((size_t)m*sizeof(*st->ids));
        st->miss = ray_alloc_raw((size_t)m*sizeof(*st->miss)); st->added = ray_alloc_raw((size_t)m*sizeof(*st->added));
        st->cap = st->strs && st->lens && st->hashes && st->h32 && st->ids && st->miss && st->added ? m : 0;
        if (!st->cap) return false;
    }
    for (int64_t i = 0, k = 0; i < cnt; i++) {
        if (pos[i] >= 0) continue;
        st->strs[k] = l ? (l->bytes ? l->bytes+l->off[i] : "") : j->strs[i];
        st->lens[k] = l ? l->len[i] : j->lens[i];
        st->hashes[k] = l ? l->hash[i] : j->hashes[i];
        st->h32[k] = (uint32_t)st->hashes[k]; k++;
    }
    ray_symimp_t* imp = ray_sym_domain_import(dom);
    bool ok;
    if (imp && j->values) {
        /* looked up again, across the pool, against what the chunks before
         * it added since the window was read; only the rest taken in order
         * under the dictionary's lock */
        pq_seed_find f = {imp,st->strs,st->lens,st->hashes,st->ids};
        ray_pool_t* pool = ray_pool_get();
        uint64_t skips = ray_pool_skips(pool);
        if (ray_pool_par_dispatch_ok(pool,m,16384)) ray_pool_dispatch(pool,pq_seed_find_task,&f,m);
        else pq_seed_find_task(&f,0,0,m);
        /* a skipped task looked up nothing: its ids are unwritten (#2210) */
        if (ray_pool_skipped(pool,skips)) { st->err = "scan interrupted"; return false; }
        int64_t q = 0;
        for (int64_t k = 0; k < m; k++) if (st->ids[k] < 0) {
            st->miss[q] = k; st->strs[q] = st->strs[k]; st->lens[q] = st->lens[k]; st->hashes[q] = st->hashes[k]; q++;
        }
        ok = !q || ray_symimp_add_batch(imp,q,st->strs,st->lens,st->hashes,st->added);
        for (int64_t k = 0; ok && k < q; k++) st->ids[st->miss[k]] = st->added[k];
    } else if (imp) ok = ray_symimp_add_batch(imp,m,st->strs,st->lens,st->hashes,st->ids);
    else ok = ray_sym_domain_intern_batch(dom,m,st->strs,st->lens,st->h32,st->ids);
    if (!ok && pq_any_nul(st->strs,st->lens,m)) st->err = PQ_SYM_NUL;
    for (int64_t i = 0, k = 0; ok && i < cnt; i++) if (pos[i] < 0) pos[i] = st->ids[k++];
    return ok;
}
/* The chunks jobs[b0, b1) interned in order, until the first failure. */
static void pq_seed_commit(pq_seed_job* jobs, int64_t b0, int64_t b1, pq_seed_state* st) {
    for (int64_t t = b0; !st->err && t < b1; t++) {
        pq_seed_job* j = &jobs[t];
        if (j->err) { st->err = j->err; st->bad = t; break; }
        if (!pq_seed_intern(j,st)) { if (!st->err) st->err = PQ_OOM_SYM_DOMAIN; st->bad = t; break; }
        j->count = ray_sym_domain_count(j->r->schema[j->c].import_domain);
        if (j->values) {   /* the rows' entries to their positions */
            const int64_t* pos = j->list->pos;
            bool fits = true;
            for (int64_t i = 0; i < j->rows; i++) {
                int64_t p = j->rowpos[i] ? pos[j->rowpos[i]-1] : 0;
                fits &= p >= 0 && (uint64_t)p < UINT32_MAX;
                j->rowpos[i] = (uint32_t)p;
            }
            pq_seed_job_scratch_free(j);
            if (!fits) { st->err = "symbol domain exceeds W32"; st->bad = t; break; }
            if (j->lend) { j->dict.rows = j->rowpos; j->rowpos = NULL; }
            else { ray_free_raw(j->rowpos); j->rowpos = NULL; pq_dicts_free_one(&j->dict); }
            continue;
        }
        pq_seed_job_scratch_free(j);
        if (!j->lend) { pq_dicts_free_one(&j->dict); continue; }
        /* lent: its ids, now the positions, are all a symbol column's
         * decode reads of it (pq_decode_symbols); the page's strings go */
        ray_free_raw(j->dict.dict); ray_free_raw(j->dict.strings);
        j->dict.dict = NULL; j->dict.strings = NULL;
    }
}
/* One dispatch of the seeding: the pages of jobs[a0, a0 + na) read, and,
 * as its first task, the window before them interned (jobs[b0, b1)). */
typedef struct {
    pq_seed_job* jobs;
    int64_t a0, b0, b1;
    pq_seed_state* st;
} pq_seed_work;
static void pq_seed_task(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; pq_seed_work* w = ptr;
    bool commit = w->b1 > w->b0;
    for (int64_t t = start; t < end; t++) {
        if (commit && t == 0) pq_seed_commit(w->jobs,w->b0,w->b1,w->st);
        else pq_seed_read(&w->jobs[w->a0+t-commit]);
    }
}
/* Seed the n chunks of jobs[], in order: each job's count set, and its page
 * kept in its dict when it lends, else freed.  The pages are read a window
 * at a time across the pool; a file domain interns each window once it is
 * read (its batches use the pool themselves), the import dictionaries
 * while the pool reads the next one, their lookups taking no lock (a page
 * read meanwhile finds what was interned before, or interns it again, to
 * the same position).  NULL, or the reason the chunk *bad cannot be read
 * (or "scan interrupted"); the pages are then all freed. */
static const char* pq_seed_chunks(pq_seed_job* jobs, int64_t n, int64_t* bad) {
    *bad = -1;
    ray_pool_t* pool = ray_pool_get();
    int64_t win = pool ? 2*(int64_t)ray_pool_total_workers(pool) : 1;
    if (win < 1) win = 1;
    /* import dictionaries: interned while the pool reads the next window,
     * unless a chunk with PLAIN pages is seeded (the reproducible option):
     * then on the coordinator, which looks the strings up again across the
     * pool before taking them in order (pq_seed_intern) */
    bool pipe = pool != NULL;
    for (int64_t t = 0; t < n && pipe; t++)
        pipe = !jobs[t].values && ray_sym_domain_import(jobs[t].r->schema[jobs[t].c].import_domain) != NULL;
    pq_seed_state st = {0};
    st.bad = -1;
    const char* err = NULL;
    for (int64_t base = 0, pb = 0, pk = 0; !st.err; ) {
        int64_t k = n-base < win ? n-base : win;
        if (!k && !pk) break;
        pq_seed_work work = {jobs,base,pb,pipe ? pb+pk : pb,&st};
        int64_t tasks = k + (pipe && pk > 0);
        uint64_t skips = ray_pool_skips(pool);
        if (tasks > 1 && ray_pool_par_dispatch_ok(pool,tasks,1)) ray_pool_dispatch_n(pool,pq_seed_task,&work,(uint32_t)tasks);
        else pq_seed_task(&work,0,0,tasks);
        /* a skipped task read no page, and the window is committed below
         * or by the next dispatch (#2210) */
        if (ray_pool_skipped(pool,skips) || ray_interrupted()) { err = "scan interrupted"; *bad = base; break; }
        if (!pipe) pq_seed_commit(jobs,base,base+k,&st);
        pb = base; pk = pipe ? k : 0; base += k;
    }
    if (!err && st.err) { err = st.err; *bad = st.bad; }
    for (int64_t t = 0; t < n; t++) {
        pq_seed_job_scratch_free(&jobs[t]);
        ray_free_raw(jobs[t].rowpos); jobs[t].rowpos = NULL;
        if (err) pq_dicts_free_one(&jobs[t].dict);
    }
    ray_free_raw(st.ids); ray_free_raw(st.strs); ray_free_raw(st.lens); ray_free_raw(st.hashes); ray_free_raw(st.h32);
    ray_free_raw(st.miss); ray_free_raw(st.added);
    return err;
}
static void pq_dicts_free_group(pq_dicts* ds, int64_t t) {
    for (int64_t i = 0; i < ds->nsel; i++) pq_dicts_free_one(&ds->d[t*ds->nsel+i]);
}
/* A unit is done with the groups [a,b): the last one frees them. */
static void pq_dicts_done(pq_dicts* ds, int64_t a, int64_t b) {
    if (ds) for (int64_t t = a; t < b; t++)
        if (atomic_fetch_sub_explicit(&ds->refs[t],1,memory_order_acq_rel) == 1) pq_dicts_free_group(ds,t);
}
/* The count a unit's partitions stamp in their SYM columns: the domain's
 * after the unit's last group, as one worker leaves it then; 0, the
 * domain's count at the write, without the pre-read. */
static int64_t pq_unit_stamp(const pq_native_work* w, const pq_unit* u) {
    return w->dicts && w->dicts->counts ? w->dicts->counts[u->b] : 0;
}
/* The group's borrowed dictionaries into a started reader's cursors: each
 * at its chunk's start steps past the page, as reading it would. */
static void pq_lend_dicts(const pq_native_work* w, ray_parquet_t* r, int64_t t) {
    if (!w->dicts) return;
    for (int64_t i = 0; i < r->nselected; i++) {
        const pq_shared_dict* d = &w->dicts->d[t*w->dicts->nsel+i];
        pq_column* c = &r->cursors[i];
        if (!d->after || c->have_dict || c->chunk.p != d->at || d->after > c->chunk.end) continue;
        if (d->rows) { c->pre = d->rows; continue; }   /* its rows' positions: no page read */
        c->chunk.p = d->after;
        c->dict = d->dict; c->dict_cap = 0; c->strings = d->strings; c->symbol_ids = d->symbol_ids;
        c->dict_count = d->count; c->have_dict = true; c->dict_borrowed = true;
    }
}
/* A reader of flat group t (of reader f), started, with the borrowed
 * dictionaries; NULL with *e on failure, as the reader's first batch
 * would fail.  Without borrowed dictionaries the group starts at the first
 * batch, as before. */
static ray_parquet_t* pq_unit_reader(const pq_native_work* w, int f, int64_t t, ray_t** e) {
    ray_parquet_t* p = w->parents[f];
    ray_parquet_t* r = pq_group_reader(p,t-w->starts[f],p->nselected);
    *e = NULL;
    if (!r) { *e = ray_error("oom",NULL); return NULL; }
    if (!w->dicts) return r;
    int64_t bad;
    r->group++;
    const char* err = pq_start_group(r,&bad);
    if (err) { r->failed = true; *e = pq_col_error(r,err,bad); ray_parquet_close(r); return NULL; }
    pq_lend_dicts(w,r,t);
    return r;
}
/* These partitions are private to the import staging directory. Persist the
 * shared vocabulary once after all workers join, before publishing the root.
 * Flushing it here rewrites the growing dictionary for every partition. */
static ray_err_t pq_save_partition(ray_parquet_t* r, ray_t* batch, const char* leaf,
                                   const char* sym, bool durable, ray_compress_t mode, int64_t stamp) {
    ray_sym_domain_t* domain = NULL;
    for (int64_t c = 0; c < r->ncols; c++) if (r->schema[c].import_domain) domain = r->schema[c].import_domain;
    /* No import domain means no SYM column, so the vocabulary is untouched.
     * The non-durable callers (the splayed spool and parted partitions) write
     * private leaves under the import's staging root, published by renaming
     * the whole tree: write them as a bare staged save, without the writer
     * lock, generation handling or index pass that publishing a live table
     * needs.  The spool then deletes exactly the files it wrote. */
    if (!domain) return durable ? ray_splay_save_mode(batch,leaf,sym,mode)
                                : ray_splay_save_staged_bulk_mode(batch,leaf,sym,mode);
    ray_err_t e = ray_mkdir_p(leaf); if (e != RAY_OK) return e;
    ray_t* schema = ray_vec_new(RAY_STR,r->ncols);
    if (!schema || RAY_IS_ERR(schema)) { if (schema) ray_error_free(schema); return RAY_ERR_OOM; }
    char path[1600];
    for (int64_t c = 0; c < r->ncols; c++) {
        ray_t* name = ray_sym_str(r->schema[c].name);
        int n = snprintf(path,sizeof(path),"%s/%s",leaf,ray_str_ptr(name));
        if (n < 0 || (size_t)n >= sizeof(path)) { e = RAY_ERR_RANGE; break; }
        /* a decoded batch: plain columns, SYM over the import domain; the
         * leaf is fresh, so there is no destination to inherit from */
        ray_t* col = ray_table_col_idx(batch,c);
        if (col && RAY_IS_ERR(col)) { e = ray_err_from_obj(col); ray_error_free(col); break; }
        ray_col_write_t cw; memset(&cw,0,sizeof cw);
        ray_t* berr = ray_col_src_bind(col,&cw.src);
        if (berr) { e = ray_err_from_obj(berr); ray_error_free(berr); break; }
        cw.name = ray_str_ptr(name);
        e = ray_col_resolve_gen_err(mode,col,NULL,ray_str_ptr(name),ray_str_len(name),&cw.gen);
        cw.target_dom = col->type == RAY_SYM ? domain : NULL;
        cw.sym_count = stamp;   /* 0: the domain's count now */
        cw.durable = durable;
        if (e == RAY_OK) e = ray_col_save_ctx(&cw,path);
        ray_col_src_release(&cw.src);
        if (e != RAY_OK) break;
        ray_t* next = ray_str_vec_append(schema,ray_str_ptr(name),ray_str_len(name));
        if (!next || RAY_IS_ERR(next)) { if (next) ray_error_free(next); e = RAY_ERR_OOM; break; }
        schema = next;
    }
    if (e == RAY_OK) {
        int n = snprintf(path,sizeof(path),"%s/.d",leaf);
        e = n < 0 || (size_t)n >= sizeof(path) ? RAY_ERR_RANGE :
            durable ? ray_col_save(schema,path) : ray_col_save_bulk(schema,path);
    }
    ray_release(schema); return e;
}
/* One decoded batch as the partition `part` of the staged table. */
static ray_t* pq_write_batch(ray_parquet_t* r, ray_t* batch, const char* root, const char* table,
                             int64_t part, bool durable, int64_t stamp) {
    char sym[1200]; snprintf(sym,sizeof(sym),"%s/.sym",root);
    /* Native zones are built while the bounded decoded batch is resident. */
    if (durable) for (int64_t c = 0; c < r->ncols; c++) {
        ray_t* col = ray_table_col_idx(batch,c);
        if (col && RAY_IS_ERR(col)) return col;
        if (col->type == RAY_STR || col->type == RAY_SYM || col->type == RAY_F32) continue;
        ray_retain(col);
        ray_t* e = col->len >= PQ_BATCH ? ray_index_attach_chunk_zone(&col,16) : ray_index_attach_zone(&col);
        if (e && RAY_IS_ERR(e)) { ray_release(col); return e; }
        ray_err_t se = ray_table_set_col_idx(batch,c,col); ray_release(col);
        if (se != RAY_OK) return ray_error("oom", NULL);   /* the column not replaced is the failure (#1864) */
    }
    char leaf[1400];
    int n = snprintf(leaf,sizeof(leaf),"%s/%lld/%s",root,(long long)part,table);
    /* All leaves are private staging output. Sync them together after
     * the workers finish, avoiding a directory fsync per column rename. */
    ray_err_t e = n < 0 || (size_t)n >= sizeof(leaf) ? RAY_ERR_RANGE :
        pq_save_partition(r,batch,leaf,sym,false,
                          durable ? (ray_compress_t)r->compress : RAY_COMPRESS_OFF,stamp);
    if (e != RAY_OK) return ray_error(ray_err_code_str(e),"parquet: native partition write failed");
    return NULL;
}
static ray_t* pq_write_reader(ray_parquet_t* r, const char* root, const char* table,
                              int64_t part, bool durable, int64_t stamp) {
    for (;;) {
        ray_t* batch = ray_parquet_next(r);
        if (!batch || RAY_IS_ERR(batch)) return batch;
        ray_t* err = pq_write_batch(r,batch,root,table,part++,durable,stamp);
        ray_release(batch);
        if (err) return err;
    }
}
/* The reader of flat group t, searching from reader f. */
static int pq_flat_reader(const pq_native_work* w, int f, int64_t t) {
    while (t >= w->starts[f+1]) f++;
    return f;
}
/* Whole row groups, decoded and appended into one partition. */
static ray_t* pq_write_pack(const pq_native_work* w, const pq_unit* u, int64_t* fail_at) {
    ray_parquet_t* p0 = w->parents[u->f];
    int64_t nout = p0->noutput;
    ray_t* err = NULL;
    /* The pack's rows are known from the footers: size the vectors once, so
     * appending neither regrows them (up to 2x slack) nor copies them. */
    int64_t total = 0;
    for (int64_t t = u->a, f = u->f; t < u->b; t++) {
        f = pq_flat_reader(w,(int)f,t);
        pq_span gf[8]; int64_t nr;
        if (!pq_fields(w->parents[f]->groups[t-w->starts[f]],gf,8) || !pq_num(gf[3],&nr) || nr < 0 ||
            nr > INT64_MAX-total) return pq_error("invalid row group row count");
        total += nr;
    }
    ray_t** vectors = ray_calloc_raw((size_t)nout*sizeof(*vectors));
    if (!vectors) return ray_error("oom",NULL);
    for (int64_t c = 0; c < nout; c++) {
        pq_schema* schema = &p0->schema[p0->selected[c]];
        vectors[c] = schema->import_domain ? ray_sym_vec_new(RAY_SYM_W32,total) : ray_vec_new((int8_t)schema->type,total);
        if (!vectors[c] || RAY_IS_ERR(vectors[c])) {
            err = vectors[c] ? vectors[c] : ray_error("oom",NULL); vectors[c] = NULL; goto done;
        }
        if (schema->import_domain) {
            vectors[c]->sym_domain = schema->import_domain;
            ray_sym_domain_retain(schema->import_domain);
        }
    }
    int f = u->f;
    for (int64_t t = u->a; t < u->b && !err; t++) {
        f = pq_flat_reader(w,f,t);
        *fail_at = t;     /* a failure from here on is this group's, so its file is named */
        ray_parquet_t* r = pq_unit_reader(w,f,t,&err);
        if (!r) break;
        for (;;) {
            ray_t* batch = ray_parquet_next(r);
            if (!batch) break;
            if (RAY_IS_ERR(batch)) { err = batch; break; }
            err = pq_append_table(vectors,batch,nout);
            ray_release(batch);
            if (err) break;
        }
        ray_parquet_close(r);
    }
    if (err) goto done;
    ray_t* tbl = ray_table_new(nout);
    for (int64_t c = 0; c < nout && tbl && !RAY_IS_ERR(tbl); c++)
        tbl = ray_table_add_col(tbl,p0->schema[p0->selected[c]].name,vectors[c]);
    if (!tbl || RAY_IS_ERR(tbl)) { err = tbl ? tbl : ray_error("oom",NULL); goto done; }
    *fail_at = u->a;
    err = pq_write_batch(p0,tbl,w->root,w->table,u->part,w->durable,pq_unit_stamp(w,u));
    ray_release(tbl);
done:
    for (int64_t c = 0; c < nout; c++) if (vectors[c]) ray_release(vectors[c]);
    ray_free_raw(vectors);
    return err;
}
/* One slice of a large row group: its own reader steps over the rows before
 * the slice (whole pages by their headers, as an excluded range is stepped
 * over, then the rest of the page the slice starts in), then writes the
 * slice's rows as its partitions, in the batches the whole group's reader
 * would make.  Every page is read in full by the slice it starts in or the
 * one before, and the last slice ends the chunks, so the checks are the
 * whole group's. */
static ray_t* pq_write_slice(const pq_native_work* w, const pq_unit* u) {
    ray_parquet_t* p = w->parents[u->f];
    ray_parquet_t* r = pq_group_reader(p,u->a-w->starts[u->f],p->nselected);
    if (!r) return ray_error("oom",NULL);
    int64_t bad;
    r->group++;
    const char* err = pq_start_group(r,&bad);
    ray_t* e = NULL;
    if (!err) pq_lend_dicts(w,r,u->a);
    if (!err && (r->nexcluded || r->group_left < u->lo+u->rows)) err = "invalid row group row count";
    for (int64_t i = 0; !err && u->lo && i < r->nselected; i++) {
        /* with the import domain: the dictionary page read here is the one
         * the slice's own rows decode with */
        err = pq_discard(&r->cursors[i],&r->schema[r->selected[i]],u->lo);
        if (err) bad = r->selected[i];
    }
    if (err) { r->failed = true; e = pq_col_error(r,err,bad); }
    else {
        r->group_left = u->rows;
        e = pq_write_reader(r,w->root,w->table,u->part,w->durable,pq_unit_stamp(w,u));
    }
    ray_parquet_close(r);
    return e;
}
static void pq_write_group(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; pq_native_work* w = ptr;
    for (int64_t t = start; t < end; t++) {
        const pq_unit* u = &w->units[t];
        if (u->b-u->a > 1) w->errors[t] = pq_write_pack(w,u,&w->fail_at[t]);
        else if (u->a == u->b) w->errors[t] = pq_write_reader(w->parents[u->f],w->root,w->table,u->part,w->durable,pq_unit_stamp(w,u));
        else if (u->rows) w->errors[t] = pq_write_slice(w,u);
        else {
            ray_parquet_t* r = pq_unit_reader(w,u->f,u->a,&w->errors[t]);
            if (r) {
                w->errors[t] = pq_write_reader(r,w->root,w->table,u->part,w->durable,pq_unit_stamp(w,u));
                ray_parquet_close(r);
            }
        }
        pq_dicts_done(w->dicts,u->a,u->b);
        if (w->errors[t]) pq_task_msg_note(w->emsg,t);
    }
}
static int64_t pq_chunk_vocab(ray_parquet_t* r, pq_span* mf, bool* dict_only);
static bool pq_dict_header(ray_parquet_t* r, int64_t dict, int64_t* raw, int64_t* entries);
static inline int64_t pq_sat_add(int64_t a, int64_t b);
static inline int64_t pq_sat_mul(int64_t a, int64_t b);
/* Test seams (debug builds only): slicing off, and the slice units
 * planned.  Without them slicing is always on and nothing is counted. */
#if defined(DEBUG)
static bool pq_test_no_slices;
static int64_t pq_test_sliced;
void ray_parquet_test_slices(bool on) { pq_test_no_slices = !on; pq_test_sliced = 0; }
int64_t ray_parquet_test_sliced(void) { return pq_test_sliced; }
#define PQ_TEST_NO_SLICES pq_test_no_slices
#define PQ_TEST_SLICED(n) (pq_test_sliced += (n))
#else
#define PQ_TEST_NO_SLICES false
#define PQ_TEST_SLICED(n) ((void)0)
#endif
/* Whether group g's partitions may be written by slices: a plain import (no
 * row filter), and every symbol column's strings its dictionary page's, so
 * the domain receives them in the dictionary's order whichever slice reads
 * it first, as when one task reads the whole group. */
static bool pq_sliceable(ray_parquet_t* r, int64_t g) {
    if (r->filter_pos >= 0 || r->text_pattern) return false;
    pq_span* cols = ray_alloc_raw((size_t)r->ncols*sizeof(*cols));
    int64_t rows;
    bool ok = cols && pq_group_columns(r,g,cols,&rows,NULL);
    for (int64_t i = 0; ok && i < r->nselected; i++) {
        if (!r->schema[r->selected[i]].import_domain) continue;
        pq_span mf[17]; bool dict_only;
        ok = pq_fields(cols[r->selected[i]],mf,17);
        if (ok) { pq_chunk_vocab(r,mf,&dict_only); ok = dict_only; }
    }
    ray_free_raw(cols);
    return ok;
}
/* Plan the partitions, numbered from base, of the readers' row groups taken in
 * order: a group over its batch size gets several partitions, the others are
 * packed with their neighbours (across files) into partitions of up to the
 * batch size (the `rows` option), so many small files do not make as many tiny
 * partitions. A pack never crosses the readers handed in, and the caller ends a batch
 * of readers at PQ_FILE_BATCH files or PQ_BATCH_PARTS*rows rows, so the layout
 * depends on those two constants as well as on `rows`: deterministic, but a batch
 * boundary can cost one partition more than a single batch would make. A group
 * over its batch size is one unit, or with `slices` up to that many slice
 * units of whole partitions.  units NULL: only *nunits is counted, for the
 * caller to size units; starts has nrs+1 entries. On failure, *failed is the
 * reader at fault. */
static ray_t* pq_plan_units(ray_parquet_t* const* rs, int nrs, int64_t base, pq_unit* units,
                            int64_t* nunits, int64_t* starts, int64_t* parts, int* failed, int64_t slices) {
    int64_t nu = 0, flat = 0, packrows = 0, packlimit = 0; bool open = false;
    *parts = 0; starts[0] = 0;
    for (int f = 0; f < nrs; f++) {
        ray_parquet_t* r = rs[f];
        starts[f+1] = starts[f]+r->ngroups;
        *failed = f;
        if (!r->ngroups) {   /* its one, empty, partition */
            open = false;
            if (units) units[nu] = (pq_unit){f,flat,flat,base+*parts,0,0};
            nu++; (*parts)++;
            continue;
        }
        for (int64_t g = 0; g < r->ngroups; g++, flat++) {
            pq_span fields[8];
            if (!pq_fields(r->groups[g],fields,8)) return pq_error("invalid row group");
            int64_t rows = pq_get(fields[3],-1);
            if (rows < 0) return pq_error("invalid row group row count");
            int64_t limit = pq_group_batch(r,g);
            int64_t n = rows > limit ? 1+(rows-1)/limit : 1;
            if (base > INT64_MAX-*parts || *parts > INT64_MAX-base-n) return pq_error("too many partitions");
            int64_t per = slices ? (n+slices-1)/slices : 0;
            if (rows > limit && per && per < n) {
                for (int64_t k = 0; k < n; k += per) {
                    int64_t lo = k*limit, len = rows-lo < per*limit ? rows-lo : per*limit;
                    if (units) units[nu] = (pq_unit){f,flat,flat+1,base+*parts+k,lo,len};
                    nu++;
                }
                *parts += n; open = false;
            } else if (rows > limit) {
                if (units) units[nu] = (pq_unit){f,flat,flat+1,base+*parts,0,0};
                nu++; *parts += n; open = false;
            } else if (open && rows <= (limit < packlimit ? limit : packlimit)-packrows) {
                if (units) units[nu-1].b = flat+1;
                packrows += rows;
                if (limit < packlimit) packlimit = limit;
            } else {
                if (units) units[nu] = (pq_unit){f,flat,flat+1,base+*parts,0,0};
                nu++; (*parts)++;
                open = true; packrows = rows; packlimit = limit;
            }
        }
    }
    *nunits = nu;
    return NULL;
}
/* Slices of several groups would read their groups' dictionary pages in
 * whatever order the workers reach them, and the symbol domain takes the
 * strings in that order; each slice would also decode its group's
 * dictionary again.  So, when there are slices, every dictionary page of
 * the readers' groups is read here once, group by group in file order and
 * by column within a group, as one worker reaches them; the units borrow
 * the decoded pages (pq_lend_dicts), and counts[] keeps the domain's size
 * after each group for the partitions' headers (pq_unit_stamp).  The
 * decoder's own steps read each page.  A chunk without a dictionary is
 * passed over; a page that cannot be read stops the reading, its unit and
 * the later ones read their pages as before (and report the bad one), and
 * the counts are not kept.  NULL when out of memory: the units read their
 * pages themselves. */
static pq_dicts* pq_read_dicts(ray_parquet_t* const* rs, int nrs, int64_t nflat) {
    int64_t nsel = rs[0]->nselected;
    ray_sym_domain_t* domain = NULL;
    for (int64_t i = 0; i < nsel; i++)
        if (rs[0]->schema[rs[0]->selected[i]].import_domain) domain = rs[0]->schema[rs[0]->selected[i]].import_domain;
    pq_dicts* ds = ray_calloc_raw(sizeof(*ds));
    if (!ds) return NULL;
    ds->nsel = nsel;
    ds->d = ray_calloc_raw((size_t)(nflat ? nflat : 1)*(size_t)(nsel ? nsel : 1)*sizeof(*ds->d));
    ds->refs = ray_calloc_raw((size_t)(nflat ? nflat : 1)*sizeof(*ds->refs));
    ds->counts = domain ? ray_alloc_raw((size_t)(nflat+1)*sizeof(*ds->counts)) : NULL;
    if (!ds->d || !ds->refs || (domain && !ds->counts)) {
        ray_free_raw(ds->d); ray_free_raw(ds->refs); ray_free_raw(ds->counts); ray_free_raw(ds);
        return NULL;
    }
    if (ds->counts) ds->counts[0] = ray_sym_domain_count(domain);
    bool ok = true;
    for (int f = 0, t = 0; f < nrs; f++) {
        ray_parquet_t* r = rs[f];
        pq_span* cols = ok ? ray_calloc_raw((size_t)r->ncols*sizeof(*cols)) : NULL;
        if (!cols) ok = false;
        for (int64_t g = 0; g < r->ngroups; g++, t++) {
            int64_t rows = 0;
            if (ok && !pq_group_columns(r,g,cols,&rows,NULL)) ok = false;
            for (int64_t i = 0; ok && rows && i < nsel; i++) {
                int64_t c = r->selected[i]; pq_span mf[17];
                if (!pq_fields(cols[c],mf,17)) { ok = false; break; }
                int64_t dict = pq_get(mf[11],-1), data = pq_get(mf[9],-1), codec = pq_get(mf[4],-1);
                int64_t bytes = pq_get(mf[7],-1);
                if (dict < 4 || dict >= data) continue;   /* no dictionary page */
                if (!pq_codec_supported(codec) || bytes < 0 || (uint64_t)dict > r->data_end ||
                    (uint64_t)bytes > r->data_end-(uint64_t)dict) { ok = false; break; }
                pq_cur cur = {r->map+dict,r->map+dict+bytes,false};
                pq_span pf[10]; int64_t raw, size, count;
                const uint8_t* payload;
                if (pq_page_take(&cur,pf,&raw,&size,&payload) || pq_page_crc(pf,payload,size) ||
                    pq_get(pf[1],-1) != 2) { ok = false; break; }
                pq_column col = {0};
                col.codec = (int)codec;
                pq_schema sch = r->schema[c];
                ok = pq_dict_page(&col,&sch,pf,payload,size,raw,&count);
                ray_free_raw(col.symbols);
                if (!ok) { ray_free_raw(col.dict); ray_free_raw(col.strings); ray_free_raw(col.symbol_ids); break; }
                ds->d[t*nsel+i] = (pq_shared_dict){col.dict,col.strings,col.symbol_ids,col.dict_count,r->map+dict,cur.p,NULL};
            }
            if (ds->counts) ds->counts[t+1] = ray_sym_domain_count(domain);
        }
        ray_free_raw(cols);
    }
    if (!ok && ds->counts) { ray_free_raw(ds->counts); ds->counts = NULL; }
    return ds;
}
/* Without slices (pq_read_dicts): the dictionary pages of the readers'
 * groups seeded before the tasks (pq_seed_chunks), group by group in file
 * order and by column within a group, as one worker meets them, and lent
 * to the tasks within a share of memory (the others read their pages
 * again, finding every string there).  counts[] keeps the domain's size
 * after each group for the partitions' headers (pq_unit_stamp), as one
 * worker leaves it, unless a chunk has strings outside its dictionary page
 * (its tasks intern them as they meet them) or a page cannot be read (the
 * seeding stops there, and the tasks report it).  NULL when out of memory:
 * as without the seeding. */
static pq_dicts* pq_seed_groups(ray_parquet_t* const* rs, int nrs, int64_t nflat) {
    int64_t nsel = rs[0]->nselected, njobs = 0;
    ray_sym_domain_t* domain = NULL;
    for (int64_t i = 0; i < nsel; i++)
        if (rs[0]->schema[rs[0]->selected[i]].import_domain) { domain = rs[0]->schema[rs[0]->selected[i]].import_domain; njobs += nflat; }
    pq_dicts* ds = ray_calloc_raw(sizeof(*ds));
    pq_seed_job* jobs = ray_alloc_raw((size_t)(njobs ? njobs : 1)*sizeof(*jobs));
    int64_t* last = ray_alloc_raw((size_t)(nflat ? nflat : 1)*sizeof(*last));   /* per group: its last job, or -1 */
    int64_t* slot = ray_alloc_raw((size_t)(njobs ? njobs : 1)*sizeof(*slot));   /* per job: its ds->d entry */
    int64_t ram = ray_sys_ram_limit();
    int64_t budget = ram > 0 ? ram/64 : (int64_t)64 << 20, lent = 0;   /* the positions lent */
    if (ds) {
        ds->nsel = nsel;
        ds->d = ray_calloc_raw((size_t)(nflat ? nflat : 1)*(size_t)(nsel ? nsel : 1)*sizeof(*ds->d));
        ds->refs = ray_calloc_raw((size_t)(nflat ? nflat : 1)*sizeof(*ds->refs));
        ds->counts = ray_alloc_raw((size_t)(nflat+1)*sizeof(*ds->counts));
    }
    if (!ds || !jobs || !last || !slot || !ds->d || !ds->refs || !ds->counts || !domain) {
        if (ds) { ray_free_raw(ds->d); ray_free_raw(ds->refs); ray_free_raw(ds->counts); ray_free_raw(ds); }
        ray_free_raw(jobs); ray_free_raw(last); ray_free_raw(slot);
        return NULL;
    }
    ds->counts[0] = ray_sym_domain_count(domain);
    bool ok = true, plain = false;
    int64_t n = 0;
    for (int f = 0, t = 0; ok && f < nrs; f++) {
        ray_parquet_t* r = rs[f];
        pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
        if (!cols) ok = false;
        for (int64_t g = 0; ok && g < r->ngroups; g++, t++) {
            int64_t rows = 0;
            last[t] = -1;
            if (!pq_group_columns(r,g,cols,&rows,NULL)) { ok = false; break; }
            for (int64_t i = 0; rows && i < nsel; i++) {
                int64_t c = r->selected[i]; pq_span mf[17];
                if (!r->schema[c].import_domain) continue;
                if (!pq_fields(cols[c],mf,17)) { ok = false; break; }
                /* its positions kept for its tasks (a page's ids, or a
                 * chunk with PLAIN pages its rows') while those kept stay
                 * within a share of memory */
                bool values = pq_chunk_values(mf);
                /* strings outside the dictionary page without the option:
                 * interned by the tasks as they meet them, so no header
                 * counts are kept */
                if (values && !r->reproducible) { plain = true; continue; }
                int64_t draw = 0, entries = 0, dict = pq_get(mf[11],-1);
                int64_t keep = values ? rows*(int64_t)sizeof(uint32_t)
                             : pq_dict_header(r,dict,&draw,&entries) ? entries*(int64_t)sizeof(int64_t) : INT64_MAX;
                bool lend = keep <= budget - lent;
                if (lend) lent += keep;
                jobs[n] = (pq_seed_job){.r = r, .c = c, .meta = cols[c], .rows = rows, .values = values, .lend = lend};
                slot[n] = t*nsel+i;
                last[t] = n++;
            }
        }
        ray_free_raw(cols);
    }
    int64_t bad;
    if (ok && pq_seed_chunks(jobs,n,&bad)) ok = false;
    for (int64_t t = 0; ok && t < nflat; t++) ds->counts[t+1] = last[t] >= 0 ? jobs[last[t]].count : ds->counts[t];
    /* the kept pages to the tasks; none after a failure (they read as before) */
    for (int64_t k = 0; k < n; k++) {
        if (ok && jobs[k].dict.after) ds->d[slot[k]] = jobs[k].dict;
        else pq_dicts_free_one(&jobs[k].dict);
    }
    if (!ok || plain) { ray_free_raw(ds->counts); ds->counts = NULL; }
    ray_free_raw(jobs); ray_free_raw(last); ray_free_raw(slot);
    return ds;
}
static void pq_dicts_free(pq_dicts* ds, int64_t nflat) {
    if (!ds) return;
    for (int64_t t = 0; t < nflat; t++) pq_dicts_free_group(ds,t);
    ray_free_raw(ds->d); ray_free_raw(ds->refs); ray_free_raw(ds->counts); ray_free_raw(ds);
}
/* Whether slicing the readers' large groups pays.  Only when the units of
 * one per group are fewer than the workers (else the pool is busy anyway),
 * every group may be sliced (pq_sliceable), and the estimate, in decoded
 * values, of the sliced import (every dictionary entry read once before
 * the tasks, PQ_DICT_ENTRY_COST values each, then all the rows across the
 * workers) is under three quarters of the import of one task a group
 * (the largest group: its rows and its own dictionaries). */
#define PQ_DICT_ENTRY_COST 4
static bool pq_slicing_pays(ray_parquet_t* const* rs, int nrs, int64_t units, uint32_t workers) {
    if (workers < 2 || units >= (int64_t)workers) return false;
    int64_t entries = 0, values = 0, largest = 0;
    for (int f = 0; f < nrs; f++) {
        ray_parquet_t* r = rs[f];
        pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
        if (!cols) return false;
        for (int64_t g = 0; g < r->ngroups; g++) {
            int64_t rows = 0, own = 0;
            if (!pq_group_columns(r,g,cols,&rows,NULL)) { ray_free_raw(cols); return false; }
            if (!rows) continue;   /* nothing to read, as the decoder skips it */
            if (!pq_sliceable(r,g)) { ray_free_raw(cols); return false; }
            for (int64_t i = 0; i < r->nselected; i++) {
                pq_span mf[17]; int64_t raw, n;
                if (!pq_fields(cols[r->selected[i]],mf,17)) continue;
                int64_t dict = pq_get(mf[11],-1), data = pq_get(mf[9],-1);
                if (dict >= 4 && dict < data && pq_dict_header(r,dict,&raw,&n)) own = pq_sat_add(own,n);
            }
            int64_t v = pq_sat_mul(rows,r->nselected);
            entries = pq_sat_add(entries,own); values = pq_sat_add(values,v);
            int64_t cost = pq_sat_add(v,pq_sat_mul(own,PQ_DICT_ENTRY_COST));
            if (cost > largest) largest = cost;
        }
        ray_free_raw(cols);
    }
    int64_t sliced = pq_sat_add(pq_sat_mul(entries,PQ_DICT_ENTRY_COST),values/(int64_t)workers);
    return sliced < largest/4*3;
}
/* Plan and write the row groups of nrs readers, in parallel across all of them,
 * as partitions from `base`; *parts is how many. On failure, *failed is the reader
 * owning the first failed unit. */
static ray_t* pq_write_readers(ray_parquet_t* const* rs, int nrs, const char* root, const char* table,
                               bool durable, int64_t base, int64_t* parts, int* failed) {
    *failed = -1;
    int64_t* starts = ray_alloc_raw((size_t)(nrs+1)*sizeof(*starts));
    if (!starts) return ray_error("oom",NULL);
    /* A group of many partitions is split into about two slices a worker,
     * so a file of a few large groups keeps the pool busy as one of many
     * small groups does.  Without workers to share them, one unit a group. */
    uint32_t workers = PQ_TEST_NO_SLICES ? 0 : ray_pool_size();
    int64_t nunits = 0, slices = 0, nflat = 0;
    for (int f = 0; f < nrs; f++) nflat += rs[f]->ngroups;
    ray_t* err = pq_plan_units(rs,nrs,base,NULL,&nunits,starts,parts,failed,0);
    if (!err && pq_slicing_pays(rs,nrs,nunits,workers)) {
        slices = 2*(int64_t)workers;
        err = pq_plan_units(rs,nrs,base,NULL,&nunits,starts,parts,failed,slices);
    }
    pq_unit* units = err ? NULL : ray_alloc_raw((size_t)(nunits ? nunits : 1)*sizeof(*units));
    if (!err && !units) err = ray_error("oom",NULL);
    if (!err) err = pq_plan_units(rs,nrs,base,units,&nunits,starts,parts,failed,slices);
    int64_t nsliced = 0;
    for (int64_t t = 0; !err && t < nunits; t++) nsliced += units[t].rows > 0;
    PQ_TEST_SLICED(nsliced);
    /* The dictionaries interned before the tasks: the slices'
     * (pq_read_dicts), else the seeding's (pq_seed_groups), unless a row
     * filter decides which strings are kept or there are none. */
    bool seed = false;
    for (int64_t i = 0; i < rs[0]->nselected; i++) if (rs[0]->schema[rs[0]->selected[i]].import_domain) seed = true;
    for (int f = 0; f < nrs; f++) if (rs[f]->filter_pos >= 0 || rs[f]->text_pattern) seed = false;
    pq_dicts* dicts = err ? NULL : nsliced ? pq_read_dicts(rs,nrs,nflat) : seed ? pq_seed_groups(rs,nrs,nflat) : NULL;
    for (int64_t t = 0; dicts && t < nunits; t++)
        for (int64_t g = units[t].a; g < units[t].b; g++) atomic_fetch_add_explicit(&dicts->refs[g],1,memory_order_relaxed);
    ray_t** errors = err ? NULL : ray_calloc_raw((size_t)(nunits+1)*sizeof(*errors));
    int64_t* fail_at = err || !errors ? NULL : ray_alloc_raw((size_t)(nunits+1)*sizeof(*fail_at));
    if (!err && !fail_at) err = ray_error("oom",NULL);
    if (err) { pq_dicts_free(dicts,nflat); ray_free_raw(units); ray_free_raw(starts); ray_free_raw(errors); return err; }
    for (int64_t t = 0; t <= nunits; t++) fail_at[t] = -1;
    *failed = -1;
    pq_task_msg emsg;
    pq_task_msg_reset(&emsg);
    pq_native_work work = {rs,starts,units,nrs,root,table,errors,durable,&emsg,fail_at,dicts};
    ray_pool_t* pool = nunits > 1 ? ray_pool_get() : NULL;
    if (!ray_pool_par_dispatch_ok(pool,nunits,2)) pool = NULL;
    if (pool) {
        /* dispatch uses a bounded ring; tasks claim units dynamically. */
        ray_pool_dispatch_n(pool,pq_write_group,&work,(uint32_t)nunits);
    } else pq_write_group(&work,0,0,nunits);
    for (int64_t t = 0; t < nunits; t++) if (errors[t]) {
        if (!err) {
            *failed = units[t].a == units[t].b ? units[t].f :
                pq_flat_reader(&work,units[t].f,fail_at[t] >= 0 ? fail_at[t] : units[t].a);
            err = pq_task_msg_raise(&emsg,t,errors[t]);
        } else ray_error_free(errors[t]);
    }
    if (!err && ray_interrupted()) err = ray_error("cancel","parquet conversion interrupted");
    pq_dicts_free(dicts,nflat);   /* what an interrupted or failed unit left */
    ray_free_raw(fail_at); ray_free_raw(errors); ray_free_raw(starts); ray_free_raw(units);
    return err;
}
static ray_t* pq_write_groups(ray_parquet_t* r, const char* root, const char* table,
                              bool durable, int64_t base, int64_t* parts) {
    int failed;
    return pq_write_readers(&r,1,root,table,durable,base,parts,&failed);
}
/* The destination without trailing separators, as .csv.parted takes it:
 * "out/" must stage in "out.parquet-partial", not "out/.parquet-partial". */
static bool pq_dest(const char* in, char* out, size_t size) {
    size_t len = in ? strlen(in) : 0;
    while (len > 1 && (in[len-1] == '/' || in[len-1] == '\\')) len--;
    if (!len || len >= size) return false;
    memcpy(out,in,len); out[len] = 0;
    return true;
}
static ray_t* pq_stage(ray_parquet_t* r, const char* root, char* staging, size_t size, bool parted) {
    struct stat st;
    int n = snprintf(staging,size,"%s.parquet-partial",root);
    if (n < 0 || (size_t)n >= size || stat(root,&st) == 0)
        return pq_error("destination exists or path is too long");
    for (int64_t c = 0; c < r->ncols; c++) {
        const char* name = ray_str_ptr(ray_sym_str(r->schema[c].name));
        if (!pq_safe_name(name) || (parted && !strcmp(name,"part")))
            return pq_error("column name is unsafe or conflicts with native partition key 'part'");
    }
#ifdef RAY_OS_WINDOWS
    bool created = CreateDirectoryA(staging,NULL) != 0;
#else
    bool created = mkdir(staging,0755) == 0;
#endif
    return created ? NULL : ray_error("parquet","cannot create staging directory %s (the parent must exist; one left by an earlier failed import is not overwritten, remove it to retry)",staging);
}
/* A failed import leaves nothing (#1298), as .csv.splayed does: the staging
 * directory it created goes on every error exit, once its files are closed.
 * Nothing in it is usable on its own: a splayed table is one unit, and a
 * parted import's partitions are written by row group in any order and name
 * a symbol file flushed only before publication, so none could be read; a
 * leftover would also block every later import into the destination
 * (pq_stage).  If the directory cannot be removed, the error names it. */
#if defined(DEBUG)
/* Test seam: the next failed imports keep their staging directory, as if
 * its removal failed (pq_unstage).  Debug builds only. */
static _Atomic(int) g_unstage_keep;
void ray_parquet_test_unstage_keep(bool keep) {
    atomic_store_explicit(&g_unstage_keep,keep ? 1 : 0,memory_order_relaxed);
}
#endif
static ray_t* pq_unstage(ray_t* err, const char* staging) {
#if defined(DEBUG)
    if (!atomic_load_explicit(&g_unstage_keep,memory_order_relaxed))
#endif
    ray_splay_remove_tree(staging);
    struct stat st;
    if (stat(staging,&st) != 0) return err;
    const char* code = ray_err_code(err);
    const char* msg = ray_err_msg(err);
    ray_t* left = ray_error(code && *code ? code : "io","%s%sstaging directory %s is left: remove it to retry",
                            msg ? msg : "",msg && *msg ? "; " : "",staging);
    ray_error_free(err);
    return left;
}
#if defined(DEBUG)
/* Test seam: the next publications fail the destination's directory sync
 * after their rename (pq_publish), with a directory made at the vacated
 * staging name meanwhile, as another process could.  Debug builds only. */
static _Atomic(int) g_publish_sync_fail;
void ray_parquet_test_publish_sync_fail(bool fail) {
    atomic_store_explicit(&g_publish_sync_fail,fail ? 1 : 0,memory_order_relaxed);
}
#endif
/* Renames the staging directory into place.  *staged is cleared the moment
 * the rename succeeds: the staging name is vacated, and nothing after it
 * (a failed sync of the destination) may remove what is there then. */
static ray_t* pq_publish(const char* staging, const char* root, int64_t rows, bool* staged) {
    struct stat st;
    if (ray_interrupted()) return ray_error("cancel","parquet conversion interrupted");
    char child[1100];
    int n = snprintf(child,sizeof(child),"%s/.d",staging);
    if (n < 0 || (size_t)n >= sizeof(child) || ray_file_sync_dir(child) != RAY_OK)
        return pq_error("cannot sync staging directory; native destination not published");
    if (stat(root,&st) == 0 || ray_file_rename_new(staging,root) != RAY_OK)
        return pq_error("cannot publish native destination");
    *staged = false;
    bool synced = ray_file_sync_dir(root) == RAY_OK;
#if defined(DEBUG)
    /* and a directory made at the vacated staging name in the meantime */
    if (atomic_load_explicit(&g_publish_sync_fail,memory_order_relaxed)) { synced = false; (void)ray_mkdir(staging); }
#endif
    if (!synced) return pq_error("native destination published but directory sync failed");
    return ray_i64(rows);
}
/* Make the staged tree durable before it is published. `tree` is the handle
 * ray_file_sync_tree_begin gave when staging began, before any write: one flush of
 * the staged tree where the host has one (a table of many small files otherwise
 * spends its time in thousands of sequential fsyncs: 14,900 for 16 million rows in
 * 1,145 files, about 55 s), else, or if that flush fails, every file and directory
 * synced in turn, which finds a failed write itself. The flush is not a check that
 * every column file exists, nor is it interruptible: the writers report their own
 * errors and cancellation. Publication still syncs the staging root and renames it
 * into place. The handle is consumed. */
static ray_t* pq_sync_partitions(ray_parquet_t* r, const char* root, const char* table, int64_t parts, int* tree) {
    int handle = *tree;
    *tree = RAY_SYNC_TREE_NONE;
    if (ray_file_sync_tree_end(handle)) return NULL;
    char path[1600], leaf[1400];
    for (int64_t part = 0; part < parts; part++) {
        if (ray_interrupted()) return ray_error("cancel","parquet conversion interrupted");
        int n = snprintf(leaf,sizeof(leaf),"%s/%lld/%s",root,(long long)part,table);
        if (n < 0 || (size_t)n >= sizeof(leaf)) return pq_error("partition path is too long");
        for (int64_t c = 0; c <= r->ncols; c++) {
            const char* name = c == r->ncols ? ".d" : ray_str_ptr(ray_sym_str(r->schema[c].name));
            n = snprintf(path,sizeof(path),"%s/%s",leaf,name);
            if (n < 0 || (size_t)n >= sizeof(path)) return pq_error("column path is too long");
            ray_fd_t fd = ray_file_open(path,RAY_OPEN_READ | RAY_OPEN_WRITE);
            if (fd == RAY_FD_INVALID) return pq_error("cannot open staged column for sync");
            ray_err_t e = ray_file_sync(fd); ray_file_close(fd);
            if (e != RAY_OK) return ray_error(ray_err_code_str(e),"parquet: staged column sync failed");
        }
        /* path names .d, so sync its parent (leaf), then leaf's parent
         * (partition). pq_publish persists the staging root before rename. */
        if (ray_file_sync_dir(path) != RAY_OK || ray_file_sync_dir(leaf) != RAY_OK)
            return pq_error("cannot sync partition directories");
    }
    return NULL;
}
/* The files of one import share a table: the same columns, in order, with the
 * same native types after the import's type conversions. */
static ray_t* pq_same_ncols(const ray_parquet_t* a, const ray_parquet_t* b) {
    if (a->ncols != b->ncols)
        return ray_error("parquet","%lld columns, the first file has %lld",(long long)b->ncols,(long long)a->ncols);
    return NULL;
}
static ray_t* pq_same_schema(const ray_parquet_t* a, const ray_parquet_t* b) {
    ray_t* e = pq_same_ncols(a,b);
    if (e) return e;
    for (int64_t c = 0; c < a->ncols; c++) {
        const pq_schema* x = &a->schema[c]; const pq_schema* y = &b->schema[c];
        const char* what = x->name != y->name ? "name" : x->type != y->type ? "type" : x->native_symbol != y->native_symbol ? "import type" : NULL;
        if (!what) continue;
        const char* yn = ray_str_ptr(ray_sym_str(y->name));
        if (!strcmp(what,"name"))
            return ray_error("parquet","column %lld is %s, the first file has %s",
                             (long long)c+1,yn,ray_str_ptr(ray_sym_str(x->name)));
        if (!strcmp(what,"type"))
            return ray_error("parquet","column %lld (%s): type %s, the first file has %s",
                             (long long)c+1,yn,ray_type_name(y->type),ray_type_name(x->type));
        return ray_error("parquet","column %lld (%s): imported as %s, the first file has it as %s",
                         (long long)c+1,yn,y->native_symbol ? "SYM" : "a string",x->native_symbol ? "SYM" : "a string");
    }
    return NULL;
}
/* A failure in a file after the first names the file; the first file is the
 * import itself. */
static void pq_name_file(ray_t** err, size_t i, const char* path) {
    if (!*err || !i) return;
    char code[32], msg[512];
    snprintf(code,sizeof code,"%s",ray_err_code(*err));
    const char* inner = ray_err_msg(*err) ? ray_err_msg(*err) : "";
    if (!strncmp(inner,"parquet: ",9)) inner += 9;   /* the code supplies it */
    snprintf(msg,sizeof msg,"%s",inner);
    ray_error_free(*err);
    *err = ray_error(code,"file %zu (%s): %s",i+1,path,msg);
}
/* Files opened together by one multi-file import: bounded, so a very long list
 * keeps few files and mappings open at once. */
#define PQ_FILE_BATCH 256
/* ... and a batch ends once it holds this many partitions' worth of rows, enough
 * to keep every worker busy once small row groups are packed together. */
#define PQ_BATCH_PARTS 64
ray_t* ray_parquet_parted_files(const char* const* paths, size_t npaths, const char* root, const char* table, ray_t* types) {
#ifdef RAY_FUZZING
    return ray_error("restricted","Parquet imports disabled under fuzzing");
#endif
    if (!npaths) return pq_error("no file to import");
    if (!pq_safe_name(table)) return pq_error("invalid destination table name");
    char dest[1024];
    if (!pq_dest(root,dest,sizeof(dest))) return pq_error("invalid or too long destination path");
    root = dest;
    ray_parquet_t* first = NULL; ray_t* err = NULL;
    char staging[1100] = "", sym[1200] = ""; int64_t parts = 0, rows = 0;
    bool staged = false;   /* this import made `staging` */
    int tree = RAY_SYNC_TREE_NONE;   /* the flush of the staged tree, opened before its first write */
    ray_sym_domain_t* domain = NULL;
    /* The files go in batches: a batch's readers are open together and the row
     * groups of all of them run as one list of tasks, so many small files (one
     * row group each) keep every worker busy instead of one file at a time. The
     * batch is bounded so that files and mappings stay few. */
    size_t i0 = 0, nb = 0;
    for (; i0 < npaths && !err; i0 += nb) {
        int64_t batch_rows = 0;
        ray_parquet_t* rs[PQ_FILE_BATCH] = {0};
        size_t opened = 0;
        for (nb = 0; i0+nb < npaths && nb < PQ_FILE_BATCH && !err &&
                    (!nb || batch_rows < PQ_BATCH_PARTS*rs[0]->batch_rows); ) {
            size_t k = nb++, i = i0+k;
            ray_parquet_t* r = NULL;
            err = ray_parquet_open(paths[i],NULL,PQ_BATCH,&r);
            rs[k] = r; if (r) opened = k+1;
            if (!i) first = r;
            /* A different column count is the file's fault, whatever the types
             * vector says: name it before the vector is checked against it. */
            if (!err && i) err = pq_same_ncols(first,r);
            if (!err) err = pq_import_types(r,types);
            if (!err && r->symcol) err = ray_error("domain","parquet: symfile 'column is supported by .parquet.splayed only");
            if (!err && !i) {
                err = pq_stage(r,root,staging,sizeof(staging),true);
                if (!err) { staged = true; tree = ray_file_sync_tree_begin(staging); }
            }
            if (!err && i) err = pq_same_schema(first,r);
            if (!err) {
                /* Global runtime interning is not worker-safe. Decode symbols
                 * straight into the shared, synchronized file domain, as in direct
                 * splayed loads: one for all the files, so their ids agree. */
                for (int64_t c = 0; c < r->ncols; c++) if (r->schema[c].native_symbol) {
                    if (!domain) {
                        snprintf(sym,sizeof(sym),"%s/.sym",staging);
                        domain = ray_sym_domain_open_or_create(sym);
                        if (!domain || ray_sym_domain_intern(domain,"",0) != 0) { err = ray_error("oom",NULL); break; }
                    }
                    r->schema[c].import_domain = domain;
                }
            }
            if (!err) {
                if (r->rows > INT64_MAX-rows) err = pq_error("too many rows");
                else { rows += r->rows; batch_rows += r->rows; }
            }
            if (err) pq_name_file(&err,i,paths[i]);
        }
        if (!err) {
            int failed; int64_t n = 0;
            err = pq_write_readers(rs,(int)nb,staging,table,true,parts,&n,&failed);
            if (err && failed >= 0) pq_name_file(&err,i0+(size_t)failed,paths[i0+(size_t)failed]);
            if (!err) parts += n;
        }
        for (size_t k = 0; k < opened; k++) if (rs[k] && rs[k] != first) ray_parquet_close(rs[k]);
    }
    if (!err && domain) {
        /* Every partition header must be covered by the final vocabulary
         * before publication, including symbols added by other group tasks. */
        ray_err_t e = ray_sym_domain_flush(domain,true);
        if (e != RAY_OK) err = ray_error(ray_err_code_str(e),"parquet: cannot flush symbol file");
    }
    if (!err) err = pq_sync_partitions(first,staging,table,parts,&tree);
    ray_file_sync_tree_abort(tree);   /* still open: an error before the flush */
    if (!err) err = pq_publish(staging,root,rows,&staged);
    if (domain) ray_sym_domain_release(domain);
    if (first) ray_parquet_close(first);
    if (err && RAY_IS_ERR(err) && staged) err = pq_unstage(err,staging);
    return err;
}
ray_t* ray_parquet_parted_typed(const char* path, const char* root, const char* table, ray_t* types) {
    return ray_parquet_parted_files(&path,1,root,table,types);
}
ray_t* ray_parquet_parted(const char* path, const char* root, const char* table) {
    return ray_parquet_parted_typed(path,root,table,NULL);
}
static bool pq_remove_dir(const char* path) {
#ifdef RAY_OS_WINDOWS
    return RemoveDirectoryA(path) != 0;
#else
    return rmdir(path) == 0;
#endif
}
/* Column by column below this many times the output's bytes of memory
 * (see pq_write_direct). */
#define PQ_COLWISE_RATIO 2

/* A chunked column's chunks on their way from the tasks to its file
 * (ray_col_stream_chunked_begin): the task that holds a chunk's last rows
 * encodes it, a chunk that crosses row groups gathered in `edge` first;
 * whoever holds `lock` puts the encoded parts in chunk order, so no task
 * waits for another and the payload is never staged whole. */
typedef struct {
    ray_col_stream_t* s;           /* NULL: the pass column is not chunked */
    ray_encw_t tmpl;               /* the trained writer as training left it: tasks encode from it while puts move s->ew */
    int64_t n_chunks;
    size_t esz;
    ray_encw_part_t** part;        /* [n_chunks] encoded, not yet put */
    _Atomic(uint8_t)* ready;       /* [n_chunks] part[c] is set */
    _Atomic(uint8_t*)* edge;       /* [n_chunks] the rows gathered of a chunk that crosses row groups */
    _Atomic(int64_t)* filled;      /* [n_chunks] how many */
    _Atomic(int64_t) next;         /* the chunk to put next */
    atomic_flag lock;
    _Atomic(int) err;              /* the first put's error (ray_err_t) */
} pq_chunked;

/* A worker's decode buffer for the chunked tasks, grown and kept for the
 * import. */
typedef struct { uint8_t* p; size_t cap; } pq_cbuf;

typedef struct {
    ray_parquet_t* parent;
    ray_col_stream_t* writers;
    int64_t* offsets;
    _Atomic uint32_t* nulls;
    _Atomic uint32_t* locks;
    ray_t** errors;
    const int64_t* pass;           /* the columns of the current pass */
    int64_t npass;
    const int64_t* chunk_lo;       /* [ngroups * ncols] byte range of each column chunk, */
    const int64_t* chunk_hi;       /*   lo < 0 when the metadata does not give one */
    _Atomic uint8_t* prefetched;   /* [ngroups * ncols]: read-ahead already requested */
    int64_t prefetch;              /* row groups requested ahead of the one starting */
    int64_t ahead_bytes;           /* cap on what one task requests past its own chunk */
    bool writeback;                /* start each written chunk's writeback (one-pass layout) */
    pq_column* spare;              /* [nspare] each worker's buffers between its tasks */
    int64_t nspare;
    bool reverse;                  /* debug: the row groups last to first (RAY_PQ_DIRECT_REVERSE) */
    pq_task_msg* emsg;             /* the failed tasks' messages (errors[]'s) */
    int64_t task0;                 /* the dispatch's first task: a window of row groups starts at task0 / npass */
    pq_chunked* chunked;           /* [npass] the pass's columns, or NULL: none chunked */
    pq_cbuf* cbuf;                 /* [nspare] */
    bool trace;                   /* converter phase trace, selected once by the coordinator */
    pq_shared_dict* dicts;         /* [ngroups * ncols] the seeded pages' positions to borrow, or NULL */
} pq_direct_work;

/* Trade a task cursor's page, dictionary and symbol buffers with its
 * worker's spare ones: a worker grows them once for all its tasks, instead
 * of each task allocating and doubling its own.  Buffers past PQ_SPARE_MAX
 * (large pages or dictionaries of one column) are freed when the pass that
 * grew them ends, not held to the end of the import. */
#define PQ_SPARE_MAX ((size_t)4 << 20)
static void pq_trade_buffers(pq_column* c, pq_column* spare) {
    uint8_t* page = c->page; size_t page_cap = c->page_cap;
    pq_symbol_scratch* symbols = c->symbols;
    c->page = spare->page; c->page_cap = spare->page_cap;
    c->symbols = spare->symbols;
    spare->page = page; spare->page_cap = page_cap;
    spare->symbols = symbols;
    if (c->dict_borrowed) return;   /* a seeded page's (pq_direct_lend), not the worker's */
    uint8_t* dict = c->dict; size_t dict_cap = c->dict_cap;
    c->dict = spare->dict; c->dict_cap = spare->dict_cap;
    spare->dict = dict; spare->dict_cap = dict_cap;
}
/* A direct task's reader of chunk (g, c), its buffers the worker's
 * (spare, or NULL): started, with the chunk's seeded dictionary page
 * (pq_seed_direct) lent, the worker's own dictionary buffer back in spare.
 * Nothing when there is none to lend: the reader starts the group itself.
 * NULL, or the reason the group cannot start (*bad its column). */
static const char* pq_direct_lend(const pq_direct_work* w, ray_parquet_t* r, int64_t g, int64_t c,
                                  pq_column* spare, int64_t* bad) {
    *bad = -1;
    const pq_shared_dict* d = w->dicts ? &w->dicts[g*w->parent->ncols+c] : NULL;
    if (!d || !d->after) return NULL;
    r->group++;
    const char* err = pq_start_group(r,bad);
    if (err) { r->failed = true; return err; }
    pq_column* k = &r->cursors[0];
    if (k->have_dict || k->chunk.p != d->at || d->after > k->chunk.end) return NULL;
    if (d->rows) { k->pre = d->rows; return NULL; }   /* its rows' positions: no page read */
    if (spare) { ray_free_raw(spare->dict); spare->dict = k->dict; spare->dict_cap = k->dict_cap; }
    else ray_free_raw(k->dict);
    k->chunk.p = d->after;
    k->dict = d->dict; k->dict_cap = 0; k->strings = d->strings; k->symbol_ids = d->symbol_ids;
    k->dict_count = d->count; k->have_dict = true; k->dict_borrowed = true;
    return NULL;
}

/* Byte range of every column chunk — from its dictionary page (or first
 * data page) for total_compressed bytes — and each column's uncompressed
 * total, INT64_MAX when a chunk of rows has no size (missing or not
 * positive: its text unbounded, so an import of it is not taken for small).
 * False when a row group's metadata cannot be read. */
static bool pq_chunk_ranges(ray_parquet_t* r, int64_t* lo, int64_t* hi, int64_t* col_bytes) {
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    bool ok = cols != NULL;
    for (int64_t g = 0; ok && g < r->ngroups; g++) {
        int64_t rows = 0;
        if (!pq_group_columns(r,g,cols,&rows,NULL)) { ok = false; break; }
        for (int64_t c = 0; c < r->ncols; c++) {
            int64_t i = g*r->ncols+c; pq_span mf[17];
            lo[i] = hi[i] = -1;
            if (!pq_fields(cols[c],mf,17)) continue;
            int64_t data = pq_get(mf[9],-1), dict = pq_get(mf[11],-1), bytes = pq_get(mf[7],-1);
            int64_t raw = pq_get(mf[6],-1), start = dict > 0 && dict < data ? dict : data;
            if (raw > 0) col_bytes[c] = raw > INT64_MAX - col_bytes[c] ? INT64_MAX : col_bytes[c] + raw;
            else if (rows > 0) col_bytes[c] = INT64_MAX;   /* rows of no size: unbounded (pq_chunk_vocab's unsure) */
            if (start < 0 || bytes < 0 || start > (int64_t)r->size || bytes > (int64_t)r->size - start) continue;
            lo[i] = start; hi[i] = start + bytes;
        }
    }
    ray_free_raw(cols);
    return ok;
}

/* What the direct import holds a distinct string by, beyond its bytes: its
 * record's offset, its slot in the shard tables at their load factor, the
 * tables' doubling. */
#define PQ_DIRECT_STRING_COST 48
/* A chunk's dictionary page header: its decoded bytes (every entry's
 * length prefix and bytes) and its entries.  False when it cannot be read
 * here. */
static bool pq_dict_header(ray_parquet_t* r, int64_t dict, int64_t* raw, int64_t* entries) {
    if (dict < 4 || (uint64_t)dict >= r->data_end) return false;
    pq_cur c = {r->map+dict,r->map+r->data_end,false};
    const uint8_t* start = c.p;
    if (!pq_skip(&c,12,0,false)) return false;
    pq_span f[10], h[4];
    if (!pq_fields((pq_span){start,c.p,12},f,10) || pq_get(f[1],-1) != 2 || !pq_fields(f[7],h,4)) return false;
    *raw = pq_get(f[2],-1); *entries = pq_get(h[1],-1);
    return *raw >= 0 && *entries >= 0;
}
/* From a chunk's encoding stats (ColumnMetaData 13): 1 when one of its data
 * pages is not dictionary-encoded (a writer's PLAIN fallback, or another
 * encoding of the values themselves), 0 when none is, -1 when there are no
 * stats or they cannot be read. */
static int pq_value_pages(pq_span stats) {
    if (stats.type != 9) return -1;
    pq_cur c = {stats.p,stats.end,false};
    uint8_t et; uint64_t n = pq_list(&c,&et);
    if (c.bad || et != 12) return -1;
    int any = 0;
    for (uint64_t i = 0; i < n; i++) {
        pq_span e, f[4];
        if (!pq_element(&c,et,&e) || !pq_fields(e,f,4)) return -1;
        int64_t kind = pq_get(f[1],-1), enc = pq_get(f[2],-1), count = pq_get(f[3],-1);
        if (kind < 0 || enc < 0) return -1;
        if ((kind == 0 || kind == 3) && enc != 2 && enc != 8 && count != 0) any = 1;
    }
    return any;
}
#if defined(DEBUG)
/* Test seam: the import decision's chosen mode, and per column the value
 * encoding its chunk metadata names and whether the column went grouped.
 * Filled where the mode is final (before any pass); debug builds only. */
typedef struct { int64_t mode, encoding, grouped; } pq_imp_probe;
static pq_imp_probe g_imp_probe[PQ_MAX_COLS];
static _Atomic(int64_t) g_imp_probe_n;
void ray_parquet_test_import_seam(int64_t col, int64_t* mode, int64_t* encoding, int64_t* grouped) {
    int64_t n = atomic_load_explicit(&g_imp_probe_n,memory_order_relaxed);
    if (!mode || !encoding || !grouped) return;
    if (col < 0 || col >= n) { *mode = *encoding = *grouped = -1; return; }
    *mode = g_imp_probe[col].mode; *encoding = g_imp_probe[col].encoding; *grouped = g_imp_probe[col].grouped;
}
#endif
/* A column chunk's `encodings` list (ColumnMetaData field 2, required
 * list<Encoding>, element type I32). */
static bool pq_meta_encodings(pq_span meta, pq_cur* p, uint64_t* n) {
    pq_span mf[17];
    if (!pq_fields(meta,mf,17) || mf[2].type != 9) return false;
    *p = (pq_cur){mf[2].p,mf[2].end,false};
    uint8_t et;
    *n = pq_list(p,&et);
    return !p->bad && et == 5;
}
/* Whether the chunk names value encoding `code` in that list. */
static bool pq_meta_names(pq_span meta, int64_t code) {
    pq_cur p; uint64_t n;
    if (!pq_meta_encodings(meta,&p,&n)) return false;
    for (uint64_t i = 0; i < n && !p.bad; i++)
        if (pq_int(&p) == code) return true;
    return false;
}
/* The value encoding named by the chunk's `encodings` list: the first code
 * that is not a PLAIN, dictionary or level encoding. -1 when it cannot be
 * read. Page headers are parsed later, so the footer's list is what the
 * import-decision seam can see. */
static int64_t pq_meta_value_encoding(pq_span meta) {
    pq_cur p; uint64_t n;
    if (!pq_meta_encodings(meta,&p,&n)) return -1;
    for (uint64_t i = 0; i < n && !p.bad; i++) {
        int64_t e = pq_int(&p);
        /* 0 PLAIN, 2 PLAIN_DICTIONARY, 3 RLE, 4 BIT_PACKED (a deprecated
         * level encoding) and 8 RLE_DICTIONARY say nothing about the value
         * encoding. */
        if (e != 0 && e != 2 && e != 3 && e != 4 && e != 8) return e;
    }
    return -1;
}
/* Which of the symbol columns order[from, to) have a row group whose chunk
 * names value encoding `code` in its required `encodings` list: in `found`,
 * one flag per schema column. The import decision uses it for
 * DELTA_BYTE_ARRAY, whose prefix expansion breaks the direct import's
 * vocabulary bound. ONE pass over the row groups: each group's column chunk
 * metadata is parsed once (pq_group_columns) and every column still to decide
 * reads its own encodings list from that array, so the cost is
 * O(row groups x cols) rather than O(symbol cols x row groups x cols).
 * `enc0`, when asked for, receives every column's value encoding from row
 * group 0 - the debug seam's per-column report, computed here so it does not
 * re-parse the group per column, and -1 when group 0 is never read, as the
 * deleted per-column parse reported. Zero-row groups are groups the decoder
 * leaves out; their chunks do not decide the mode. */
static void pq_chunk_names(ray_parquet_t* r, const int64_t* order, int64_t from, int64_t to,
                           int64_t code, uint8_t* found, int64_t* enc0) {
    if (enc0) for (int64_t c = 0; c < r->ncols; c++) enc0[c] = -1;
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    if (!cols) return;
    int64_t left = 0;
    for (int64_t i = from; i < to; i++) if (!found[order[i]]) left++;
    for (int64_t g = 0; g < r->ngroups && left; g++) {
        int64_t rows = 0;
        if (!pq_group_columns(r,g,cols,&rows,NULL)) break;
        if (!g && enc0)
            for (int64_t c = 0; c < r->ncols; c++) enc0[c] = pq_meta_value_encoding(cols[c]);
        if (rows == 0) continue;
        for (int64_t i = from; i < to && left; i++) {
            int64_t c = order[i];
            if (found[c] || !pq_meta_names(cols[c],code)) continue;
            found[c] = 1; left--;
        }
    }
    ray_free_raw(cols);
}
/* Sums and products of a footer's sizes, which are the file's word: never
 * negative, saturating at INT64_MAX instead of wrapping. */
static inline int64_t pq_sat_add(int64_t a, int64_t b) {
    if (a < 0) a = 0;
    if (b < 0) b = 0;
    return a > INT64_MAX - b ? INT64_MAX : a + b;
}
static inline int64_t pq_sat_mul(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) return 0;
    return a > INT64_MAX / b ? INT64_MAX : a * b;
}
/* An upper bound on the memory the direct import would hold for a symbol
 * chunk's distinct strings: their bytes and PQ_DIRECT_STRING_COST each.  A
 * dictionary page counts its decoded bytes and entries (from its header);
 * the data pages count only when they may hold the values themselves: no
 * dictionary, the encoding stats naming such a page, or no stats at all
 * (unsure: then every data byte may be a string's, a string at least the 4
 * bytes of its length prefix).  An unreadable dictionary header counts the
 * whole chunk so; a chunk of no size (missing or not positive) is unsure,
 * unbounded.  Asked only for a chunk of rows (pq_vocab_bounds leaves out
 * the zero-row groups, as the decoder does).  Saturating, never negative. */
static int64_t pq_chunk_vocab(ray_parquet_t* r, pq_span* mf, bool* dict_only) {
    int64_t raw = pq_get(mf[6],-1), values = pq_get(mf[5],-1);
    int64_t data = pq_get(mf[9],-1), dict = pq_get(mf[11],-1);
    *dict_only = false;
    if (raw <= 0) return INT64_MAX;
    if (values < 0 || values > raw) values = raw;
    int64_t draw, entries, rest = raw, bound = 0;
    if (dict > 0 && dict < data && pq_dict_header(r,dict,&draw,&entries)) {
        bound = pq_sat_add(draw,pq_sat_mul(PQ_DIRECT_STRING_COST,entries));
        *dict_only = pq_value_pages(mf[13]) == 0;
        rest = *dict_only ? 0 : raw > draw ? raw - draw : raw;
    }
    int64_t n = rest / 4 < values ? rest / 4 : values;
    return pq_sat_add(pq_sat_add(bound,rest),pq_sat_mul(PQ_DIRECT_STRING_COST,n));
}
/* The symbol columns' bounds (pq_chunk_vocab), summed over the row groups,
 * into vocab[c] for the columns order[from, to), and in dict_only[c]
 * whether every chunk's strings are its dictionary page's (the encoding
 * stats say no data page holds values), zero-row groups left out.  The
 * dictionary page headers are asked for all at once first (one small read
 * each, in flight together) and then parsed. */
static void pq_vocab_bounds(ray_parquet_t* r, const int64_t* order, int64_t from, int64_t to, int64_t* vocab,
                            uint8_t* dict_only) {
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    for (int64_t i = from; i < to; i++) { vocab[order[i]] = cols ? 0 : INT64_MAX; dict_only[order[i]] = cols != NULL; }
    if (!cols) return;
    for (int pass = 0; pass < 2; pass++)
        for (int64_t g = 0; g < r->ngroups; g++) {
            int64_t rows = 0;
            bool ok = pq_group_columns(r,g,cols,&rows,NULL);
            if (ok && rows == 0) continue;   /* nothing decoded (pq_start_group), whatever its chunks say */
            for (int64_t i = from; i < to; i++) {
                int64_t c = order[i]; pq_span mf[17];
                if (!ok || !pq_fields(cols[c],mf,17)) { if (pass) { vocab[c] = INT64_MAX; dict_only[c] = 0; } continue; }
                if (!pass) {
                    int64_t dict = pq_get(mf[11],-1);
                    if (dict >= 4 && (uint64_t)dict < r->data_end)
                        ray_vm_advise_willneed(r->map + dict,(size_t)(r->data_end - (uint64_t)dict < 256 ? r->data_end - (uint64_t)dict : 256));
                    continue;
                }
                bool only;
                int64_t v = pq_chunk_vocab(r,mf,&only);
                vocab[c] = pq_sat_add(vocab[c],v);
                if (!only) dict_only[c] = 0;
            }
        }
    ray_free_raw(cols);
}
/* An upper bound on the bytes of a symbol column's symbol file, from the
 * footer: 12 of header and 4 of "" (position 0), then a record (4 bytes of
 * length and the string) a distinct string, summed over the row groups
 * with rows.  A dictionary page decodes to exactly such records (its
 * header's uncompressed size) and holds a chunk's distinct strings; data
 * pages count only when they may hold the values themselves (as in
 * pq_chunk_vocab): PLAIN takes 4 + len a value, DELTA_LENGTH_BYTE_ARRAY
 * less, so their uncompressed bytes and 4 a value bound them.  -1, no
 * bound: a chunk naming DELTA_BYTE_ARRAY (a value's prefix is the previous
 * value's, so its bytes can pass the pages'), a chunk of no size, or an
 * `encodings` list that cannot be read.  The symbol file's mapping takes
 * it (ray_sym_domain_create_import); one that falls short, for sizes the
 * file got wrong, only maps the file again. */
static void pq_symfile_bounds(ray_parquet_t* r, int64_t* bound) {
    for (int64_t c = 0; c < r->ncols; c++) bound[c] = r->schema[c].native_symbol ? 16 : 0;
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    for (int64_t g = 0; g < r->ngroups; g++) {
        int64_t rows = 0;
        bool ok = cols && pq_group_columns(r,g,cols,&rows,NULL);
        if (ok && rows == 0) continue;   /* nothing decoded (pq_start_group) */
        for (int64_t c = 0; c < r->ncols; c++) {
            if (!r->schema[c].native_symbol || bound[c] < 0) continue;
            pq_span mf[17]; pq_cur ep; uint64_t ne;
            if (!ok || !pq_fields(cols[c],mf,17) || !pq_meta_encodings(cols[c],&ep,&ne) || pq_meta_names(cols[c],7)) {
                bound[c] = -1; continue;
            }
            int64_t raw = pq_get(mf[6],-1), values = pq_get(mf[5],-1);
            int64_t data = pq_get(mf[9],-1), dict = pq_get(mf[11],-1), draw = 0, entries = 0;
            if (raw <= 0) { bound[c] = -1; continue; }
            if (values < 0 || values > raw) values = raw;
            int64_t rest = raw, b = 0;
            if (dict > 0 && dict < data && pq_dict_header(r,dict,&draw,&entries)) {
                b = draw;
                rest = pq_value_pages(mf[13]) == 0 ? 0 : raw > draw ? raw - draw : raw;
            }
            if (rest) b = pq_sat_add(b,pq_sat_add(rest,pq_sat_mul(4,values)));
            bound[c] = pq_sat_add(bound[c],b);
        }
    }
    ray_free_raw(cols);
}
/* A direct column of a grouped import: the dictionary pages of its chunks
 * interned in row-group order before its pass (its chunks are dictionary
 * pages and ids only, pq_vocab_bounds' dict_only), so the parallel pass
 * finds every string there and the positions do not depend on the workers.
 * The pages are asked for together first.  NULL, or the reason a page
 * cannot be read: the decoder's own, so the import reports what the pass
 * itself would have, and in *bad_col the column it is of (-1: none). */
static const char* pq_seed_dicts(ray_parquet_t* r, const int64_t* order, int64_t from, int64_t to, int64_t* entries,
                                 int64_t* bad_col) {
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    *bad_col = -1;
    if (!cols) return PQ_OOM_SYM_DICT;
    const char* err = NULL;
    for (int pass = 0; !err && pass < 2; pass++)
        for (int64_t g = 0; !err && g < r->ngroups; g++) {
            int64_t rows = 0;
            if (!pq_group_columns(r,g,cols,&rows,NULL)) { err = "invalid row group"; *bad_col = -1; break; }
            if (rows == 0) continue;   /* no rows: pq_vocab_bounds and the decoder skip it too */
            for (int64_t i = from; !err && i < to; i++) {
                int64_t c = order[i]; pq_span mf[17];
                *bad_col = c;   /* its errors name the column, as the decoder's do */
                if (!pq_fields(cols[c],mf,17)) { err = "invalid column metadata"; break; }
                int64_t dict = pq_get(mf[11],-1), data = pq_get(mf[9],-1), codec = pq_get(mf[4],-1);
                int64_t bytes = pq_get(mf[7],-1);
                if (!pq_codec_supported(codec)) { err = PQ_CODEC_ERR; break; }
                /* the decoder's bounds (pq_start_group): the chunk from its
                 * dictionary page for total_compressed_size bytes, whatever
                 * data_page_offset says past it */
                if (dict > data) { err = "dictionary follows data"; break; }
                if (dict < 4 || bytes < 0 || (uint64_t)dict > r->data_end || (uint64_t)bytes > r->data_end-(uint64_t)dict) {
                    err = "column chunk outside file data"; break;
                }
                if (!pass) {
                    /* the dictionary page: to the first data page where that
                     * lies within the chunk, else the chunk */
                    ray_vm_advise_willneed(r->map + dict,(size_t)(data > dict && data - dict <= bytes ? data - dict : bytes));
                    continue;
                }
                /* the decoder's steps (pq_page): a page gone bad is refused
                 * before any of its strings is interned */
                pq_cur cur = {r->map+dict,r->map+dict+bytes,false};
                pq_span f[10];
                int64_t raw, size, count = 0;
                const uint8_t* payload;
                if ((err = pq_page_take(&cur,f,&raw,&size,&payload))) break;
                if ((err = pq_page_crc(f,payload,size))) break;
                if (pq_get(f[1],-1) != 2) { err = "invalid dictionary page"; break; }
                pq_column col = {0};
                col.codec = (int)codec;
                pq_schema sch = r->schema[c];
                if (!sch.import_domain) err = "symbol column without an import dictionary";
                else if (!pq_dict_page(&col,&sch,f,payload,size,raw,&count)) err = PQ_PAGE_ERR(&col,"invalid dictionary page");
                else *entries += count;
                ray_free_raw(col.dict); ray_free_raw(col.strings); ray_free_raw(col.symbol_ids); ray_free_raw(col.symbols);
            }
        }
    if (!err) *bad_col = -1;
    ray_free_raw(cols);
    return err;
}

/* The direct import's symbol columns order[from, to): their chunks'
 * dictionary pages seeded (pq_seed_chunks), row group by row group and by
 * column in that order, so the parallel passes find their strings there
 * and the positions are one worker's at any worker count (a chunk with
 * strings outside its dictionary page is left to its task, as before).
 * The positions kept within a share of memory go into *dicts [ngroups *
 * ncols] for the tasks to borrow (pq_direct_lend), else *dicts is NULL.  NULL, or
 * the reason a page cannot be read, in *bad_col its column (-1: none). */
static const char* pq_seed_direct(ray_parquet_t* r, const int64_t* order, int64_t from, int64_t to, int64_t* entries,
                                  int64_t* bad_col, pq_shared_dict** dicts) {
    *bad_col = -1; *dicts = NULL;
    int64_t per = to-from, nd = r->ngroups*r->ncols;
    pq_span* cols = ray_calloc_raw((size_t)r->ncols*sizeof(*cols));
    pq_seed_job* jobs = ray_alloc_raw((size_t)(r->ngroups*per > 0 ? r->ngroups*per : 1)*sizeof(*jobs));
    int64_t* slot = ray_alloc_raw((size_t)(r->ngroups*per > 0 ? r->ngroups*per : 1)*sizeof(*slot));
    pq_shared_dict* ds = ray_calloc_raw((size_t)(nd > 0 ? nd : 1)*sizeof(*ds));   /* best effort */
    const char* err = !cols || !jobs || !slot ? PQ_OOM_SYM_DICT : NULL;
    int64_t ram = ray_sys_ram_limit();
    int64_t budget = ram > 0 ? ram/64 : (int64_t)64 << 20, lent = 0;   /* the positions lent */
    int64_t n = 0;
    for (int64_t g = 0; !err && g < r->ngroups; g++) {
        int64_t rows = 0;
        if (!pq_group_columns(r,g,cols,&rows,NULL)) { err = "invalid row group"; break; }
        if (rows == 0) continue;   /* no rows: the decoder skips it too */
        for (int64_t i = from; i < to; i++) {
            int64_t c = order[i]; pq_span mf[17];
            if (!pq_fields(cols[c],mf,17)) { err = "invalid column metadata"; *bad_col = c; break; }
            if (!r->schema[c].import_domain) { err = "symbol column without an import dictionary"; *bad_col = c; break; }
            /* its positions kept for its task (a page's ids, or a chunk with
             * PLAIN pages its rows') while those kept stay within a share
             * of memory */
            bool values = pq_chunk_values(mf);
            if (values && !r->reproducible) continue;   /* its tasks intern its strings as they meet them */
            int64_t draw = 0, entries = 0;
            int64_t keep = values ? rows*(int64_t)sizeof(uint32_t)
                         : pq_dict_header(r,pq_get(mf[11],-1),&draw,&entries) ? entries*(int64_t)sizeof(int64_t) : INT64_MAX;
            bool lend = ds && keep <= budget - lent;
            if (lend) lent += keep;
            slot[n] = g*r->ncols+c;
            jobs[n++] = (pq_seed_job){.r = r, .c = c, .meta = cols[c], .rows = rows, .values = values, .lend = lend};
        }
    }
    int64_t bad;
    if (!err && (err = pq_seed_chunks(jobs,n,&bad)) && bad >= 0) *bad_col = jobs[bad].c;
    for (int64_t k = 0; k < n; k++) {
        if (!err) *entries += jobs[k].dict_entries;
        if (!err && ds && jobs[k].dict.after) ds[slot[k]] = jobs[k].dict;
        else pq_dicts_free_one(&jobs[k].dict);
    }
    if (err || !lent) { ray_free_raw(ds); ds = NULL; }
    *dicts = ds;
    ray_free_raw(cols); ray_free_raw(jobs); ray_free_raw(slot);
    return err;
}

/* A mapped column chunk is read on first touch, one fault at a time per
 * worker, so a worker has a single read in flight; on storage with a high
 * per-request latency (a network block device) that bounds the import.  A
 * task asks the kernel for its whole chunk and for the same column's chunks
 * of the next `prefetch` row groups (up to `ahead_bytes`), so the reads are
 * in flight together while it decodes.  RAY_PQ_PREFETCH sets the depth
 * (default 2, 0 turns it off). */
/* A chunked column's cell in the tasks' buffers: a SYM column's positions
 * at W32. */
static size_t pq_chunked_esz(int8_t type) { return type == RAY_SYM ? 4 : ray_elem_size(type); }

static void pq_prefetch_chunks(pq_direct_work* w, int64_t g, int64_t c) {
    ray_parquet_t* r = w->parent;
    int64_t ahead = 0;
    for (int64_t k = 0; k <= w->prefetch && g + k < r->ngroups; k++) {
        int64_t i = (g+k)*r->ncols+c, lo = w->chunk_lo[i], hi = w->chunk_hi[i];
        if (lo < 0) continue;
        if (k > 0 && (ahead += hi - lo) > w->ahead_bytes) break;
        uint8_t z = 0;
        if (!atomic_compare_exchange_strong_explicit(&w->prefetched[i],&z,1,
                memory_order_relaxed,memory_order_relaxed)) continue;
        ray_vm_advise_willneed(r->map + lo,(size_t)(hi-lo));
    }
}
/* Row group g of column c decoded into dst, room for `cap` rows: NULL, or
 * the task's error.  *got: the rows; *flagged: a batch flagged HAS_NULLS
 * (ray_col_stream_append's rule). */
/* Full-group callers keep the strict cap/EOF check. Training may stop at
 * its prefix; cap both the configured and cached group batch before next
 * so it does not decode a tail which it would merely discard. */
RAY_INLINE ray_t* pq_decode_rows_mode(pq_direct_work* w, pq_column* spare, int64_t g, int64_t c,
                             uint8_t* dst, int64_t cap, bool prefix, int64_t* got, bool* flagged) {
    *got = 0;
    if (w->prefetched) pq_prefetch_chunks(w,g,c);
    ray_parquet_t* r = pq_group_reader(w->parent,g,1);
    if (!r) return ray_error("oom",NULL);
    r->selected[0] = (int32_t)c; r->nselected = r->noutput = 1;
    if (spare) pq_trade_buffers(&r->cursors[0],spare);
    int8_t type = w->writers[c].type;
    size_t esz = pq_chunked_esz(type);
    ray_t* err = NULL;
    int64_t bad;
    const char* le = pq_direct_lend(w,r,g,c,spare,&bad);
    if (le) err = pq_col_error(r,le,bad);
    for (; !err;) {
        if (prefix) {
            int64_t left = cap - *got;
            if (!left) break;
            if (r->batch_rows > left) r->batch_rows = left;
            if (r->group_batch > left) r->group_batch = left;
        }
        ray_t* batch = ray_parquet_next(r);
        if (!batch) break;
        if (RAY_IS_ERR(batch)) { err = batch; break; }
        ray_t* bcol = ray_table_col_idx(batch,0);
        if (bcol && RAY_IS_ERR(bcol)) { err = bcol; ray_release(batch); break; }
        if (!bcol || bcol->type != type || (bcol->attrs & RAY_ATTR_SLICE) ||
            (type == RAY_SYM && (ray_sym_vec_domain(bcol) != w->writers[c].dom ||
                                 (bcol->attrs & RAY_SYM_W_MASK) != RAY_SYM_W32))) {
            err = ray_error(ray_err_code_str(RAY_ERR_TYPE),"parquet: direct column write failed");
            ray_release(batch); break;
        }
        if (bcol->len > cap - *got) {
            err = pq_error("row group holds more rows than its metadata gives");
            ray_release(batch); break;
        }
        if (bcol->len) memcpy(dst + (size_t)*got * esz, ray_data(bcol), (size_t)bcol->len * esz);
        if (bcol->attrs & RAY_ATTR_HAS_NULLS) *flagged = true;
        *got += bcol->len;
        ray_release(batch);
    }
    if (spare) pq_trade_buffers(&r->cursors[0],spare);
    ray_parquet_close(r);
    return err;
}
/* Keep mode state out of the normal full-group loop/caller frame. */
static __attribute__((noinline)) ray_t* pq_decode_rows(pq_direct_work* w, pq_column* spare, int64_t g, int64_t c,
                             uint8_t* dst, int64_t cap, int64_t* got, bool* flagged) {
    return pq_decode_rows_mode(w,spare,g,c,dst,cap,false,got,flagged);
}
static __attribute__((noinline)) ray_t* pq_decode_prefix(pq_direct_work* w, pq_column* spare, int64_t g, int64_t c,
                             uint8_t* dst, int64_t cap, int64_t* got, bool* flagged) {
    return pq_decode_rows_mode(w,spare,g,c,dst,cap,true,got,flagged);
}


/* Put the chunked column's ready parts in chunk order.  The lock is only
 * tried: its holder puts what is ready and looks again after letting go, so
 * a part made ready meanwhile is put by one of the two (the ready flags, the
 * lock and that second look are sequentially consistent).  After a put
 * fails, or once the conversion is cancelled, the parts are freed unput. */
static bool pq_g_inject(const char* step);
/* The suite's cancel of a chunked column (RAY_PQ_SYM_INJECT): "train"
 * after prefix decode, "chunk" after chunk 0, "flush" before a task puts
 * its parts; training, encoding or putting after it fails. */
static bool pq_chunked_late(void) {
    return (pq_g_inject("train") || pq_g_inject("chunk") || pq_g_inject("flush")) && ray_interrupted();
}
static void pq_chunked_flush(pq_chunked* k) {
    while (!atomic_flag_test_and_set(&k->lock)) {
        int64_t c = atomic_load_explicit(&k->next,memory_order_relaxed);
        while (c < k->n_chunks && atomic_load(&k->ready[c])) {
            ray_encw_part_t* p = k->part[c];
            if (atomic_load_explicit(&k->err,memory_order_relaxed) == RAY_OK && !ray_interrupted()) {
                ray_err_t e = pq_chunked_late() ? RAY_ERR_DOMAIN : ray_encw_put(k->s->ew,p);
                if (e != RAY_OK) atomic_store_explicit(&k->err,(int)e,memory_order_relaxed);
            }
            ray_encw_part_free(p); ray_free_raw(p); k->part[c] = NULL;
            c++;
        }
        atomic_store_explicit(&k->next,c,memory_order_relaxed);
        atomic_flag_clear(&k->lock);
        if (!(c < k->n_chunks && atomic_load(&k->ready[c]))) return;
    }
}

static ray_err_t pq_chunked_encode(pq_chunked* k, int64_t ch, const uint8_t* data, bool* nulls) {
    if (pq_chunked_late()) return RAY_ERR_DOMAIN;
    ray_encw_part_t* p = ray_calloc_raw(sizeof(*p));
    if (!p) return RAY_ERR_OOM;
    ray_err_t e = ray_encw_encode(&k->tmpl,ch,data,p);
    if (e != RAY_OK) { ray_encw_part_free(p); ray_free_raw(p); return e; }
    if (p->de.null_count) *nulls = true;
    k->part[ch] = p;
    atomic_store(&k->ready[ch],1);
    return RAY_OK;
}

/* A chunked column's row group: decoded into the worker's buffer, its whole
 * chunks encoded from there, its rows of a chunk shared with a neighbouring
 * row group added to that chunk's edge (the task that completes an edge
 * encodes it); then the ready parts go to the file.  A cancel stops it at
 * the next chunk. */
static void pq_chunked_task(pq_direct_work* w, uint32_t worker, pq_column* spare,
                            int64_t g, int64_t i, int64_t task) {
    pq_chunked* k = &w->chunked[i];
    int64_t c = w->pass[i], rows = w->parent->rows;
    int64_t r0 = w->offsets[g], r1 = w->offsets[g+1], n = r1 - r0;
    if (n <= 0) return;
    size_t esz = k->esz, need = (size_t)n * esz;
    pq_cbuf own = {0};
    pq_cbuf* b = w->cbuf && (int64_t)worker < w->nspare ? &w->cbuf[worker] : &own;
    if (b->cap < need) {
        ray_free_raw(b->p);
        b->p = ray_alloc_raw(need); b->cap = b->p ? need : 0;
        if (!b->p) { w->errors[task] = ray_error("oom",NULL); return; }
    }
    int64_t got = 0;
    bool flagged = false, nulls = false;
    ray_t* e = pq_decode_rows(w,spare,g,c,b->p,n,&got,&flagged);
    if (!e && got != n) e = pq_error("row group ended before its assigned output range");
    ray_err_t ee = RAY_OK;
    for (int64_t ch = r0 / RAY_ENC_CHUNK; !e && ee == RAY_OK && ch * RAY_ENC_CHUNK < r1; ch++) {
        if (ray_interrupted()) { e = ray_error("cancel","parquet conversion interrupted"); break; }
        int64_t cs = ch * RAY_ENC_CHUNK, cz = cs + RAY_ENC_CHUNK < rows ? cs + RAY_ENC_CHUNK : rows;
        int64_t a = cs > r0 ? cs : r0, z = cz < r1 ? cz : r1;
        const uint8_t* src = b->p + (size_t)(a - r0) * esz;
        if (a == cs && z == cz) {
            ee = pq_chunked_encode(k,ch,src,&nulls);
            if (ee == RAY_OK && ch == 0 && pq_g_inject("chunk")) ray_request_interrupt();
            continue;
        }
        uint8_t* eb = atomic_load(&k->edge[ch]);
        if (!eb) {
            uint8_t* nb = ray_alloc_raw((size_t)(cz - cs) * esz);
            if (!nb) { ee = RAY_ERR_OOM; break; }
            if (atomic_compare_exchange_strong(&k->edge[ch],&eb,nb)) eb = nb;
            else ray_free_raw(nb);
        }
        memcpy(eb + (size_t)(a - cs) * esz, src, (size_t)(z - a) * esz);
        if (atomic_fetch_add(&k->filled[ch],z - a) + (z - a) == cz - cs) {
            ee = pq_chunked_encode(k,ch,eb,&nulls);
            atomic_store(&k->edge[ch],NULL);
            ray_free_raw(eb);
        }
    }
    if (!e && ee != RAY_OK) e = ray_error(ray_err_code_str(ee),"parquet: column chunk encode failed");
    if (e) w->errors[task] = e;
    /* HAS_NULLS as the staged path: the batch flag, or a null cell where
     * the column keeps a zone (its saw_null) */
    if (flagged || (nulls && w->writers[c].zone)) atomic_store_explicit(&w->nulls[c],1,memory_order_relaxed);
    if (b == &own) ray_free_raw(own.p);
    if (pq_g_inject("flush")) ray_request_interrupt();
    pq_chunked_flush(k);
}

/* Each chunked pass column trained on its first chunk's rows (ray_encw_train),
 * decoded from the row groups holding them; their own tasks decode those rows
 * again.  A failure is the error of the column's task in row group 0. */
static void pq_chunked_train(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    pq_direct_work* w = ptr;
    pq_column* spare = (int64_t)worker < w->nspare ? &w->spare[worker] : NULL;
    for (int64_t i = start; i < end; i++) {
        pq_chunked* k = &w->chunked[i];
        if (!k->s || !k->n_chunks) continue;
        int64_t want = w->parent->rows < RAY_ENC_CHUNK ? w->parent->rows : RAY_ENC_CHUNK;
        int64_t ng = 0;
        while (w->offsets[ng] < want) ng++;           /* row groups [0, ng) hold rows [0, want) */
        int64_t cap = want, at = 0;
        uint8_t* buf = ray_alloc_raw((size_t)cap * k->esz);
        ray_t* e = buf ? NULL : ray_error("oom",NULL);
        for (int64_t g = 0; g < ng && !e; g++) {
            int64_t got = 0; bool fl = false;
            if (w->offsets[g+1] > want)
                e = pq_decode_prefix(w,spare,g,w->pass[i],buf + (size_t)at * k->esz,cap - at,&got,&fl);
            else
                e = pq_decode_rows(w,spare,g,w->pass[i],buf + (size_t)at * k->esz,cap - at,&got,&fl);
            at += got;
        }
        if (!e && at < want) e = pq_error("row group ended before its assigned output range");
#if defined(DEBUG)
        if (!e && pq_g_inject("train")) ray_request_interrupt();
#endif
        /* A prefix can finish without next's EOF/cancel poll. */
        if (!e && ray_interrupted()) e = ray_error("cancel",NULL);
        if (!e) {
            ray_err_t te = pq_chunked_late() ? RAY_ERR_DOMAIN : ray_encw_train(k->s->ew,buf,want);
            if (te != RAY_OK) e = ray_error(ray_err_code_str(te),"parquet: column chunk encode failed");
            else k->tmpl = *k->s->ew;   /* no put runs before the windows */
        }
        if (w->trace && !e)
            fprintf(stderr,"parquet train: col=%lld train_rows=%lld train_buf_bytes=%zu\n",
                    (long long)w->pass[i],(long long)at,(size_t)cap*k->esz);
        ray_free_raw(buf);
        if (e) { w->errors[i] = e; pq_task_msg_note(w->emsg,i); }
    }
}

static void pq_write_direct_group(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    pq_direct_work* w = ptr;
    pq_column* spare = (int64_t)worker < w->nspare ? &w->spare[worker] : NULL;
    for (int64_t task = w->task0 + start; task < w->task0 + end; task++) {
        /* Row groups outermost within a pass: a worker reads one group's
         * chunks of the pass's columns side by side. */
        int64_t g = task/w->npass, c = w->pass[task%w->npass];
        if (w->reverse) g = w->parent->ngroups-1-g;
        if (w->chunked && w->chunked[task%w->npass].s) {
            pq_chunked_task(w,worker,spare,g,task%w->npass,task);
            if (w->errors[task]) pq_task_msg_note(w->emsg,task);
            continue;
        }
        if (w->prefetched) pq_prefetch_chunks(w,g,c);
        ray_parquet_t* r = pq_group_reader(w->parent,g,1);
        if (!r) { w->errors[task] = ray_error("oom",NULL); goto next; }
        /* A task is one column chunk, so both groups and columns can occupy
         * workers. Narrow schemas still get one task per row group. */
        r->selected[0] = (int32_t)c; r->nselected = r->noutput = 1;
        if (spare) pq_trade_buffers(&r->cursors[0],spare);
        {
            int64_t bad;
            const char* le = pq_direct_lend(w,r,g,c,spare,&bad);
            if (le) {
                w->errors[task] = pq_col_error(r,le,bad);
                if (spare) pq_trade_buffers(&r->cursors[0],spare);
                ray_parquet_close(r); goto next;
            }
        }
        int64_t row = w->offsets[g];
        ray_col_stream_t local = {0};
        local.type = w->writers[c].type; local.dom = w->writers[c].dom;
        size_t size = local.type == RAY_SYM ? 4 : ray_elem_size(local.type);
        local.fp = fopen(w->writers[c].stage_path,"r+b");
        if (!local.fp) {
            w->errors[task] = pq_error("cannot open native column");
            if (spare) pq_trade_buffers(&r->cursors[0],spare);
            ray_parquet_close(r); goto next;
        }
        int64_t offset = 32+row*(int64_t)size;
#ifdef RAY_OS_WINDOWS
        bool seek = _fseeki64(local.fp,offset,SEEK_SET) == 0;
#else
        bool seek = fseeko(local.fp,(off_t)offset,SEEK_SET) == 0;
#endif
        if (!seek) w->errors[task] = pq_error("cannot seek native output range");
        if (!w->errors[task]) {
            ray_err_t ie = ray_col_stream_index_begin(&local,row);
            if (ie != RAY_OK) w->errors[task] = ray_error(ray_err_code_str(ie),"parquet: zone accumulator");
        }
        while (!w->errors[task]) {
            ray_t* batch = ray_parquet_next(r);
            if (!batch) break;
            if (RAY_IS_ERR(batch)) { w->errors[task] = batch; break; }
            ray_t* bcol = ray_table_col_idx(batch,0);
            if (bcol && RAY_IS_ERR(bcol)) { w->errors[task] = bcol; ray_release(batch); break; }
            ray_err_t err = ray_col_stream_append(&local,bcol);
            row += ray_table_nrows(batch); ray_release(batch);
            if (err != RAY_OK) { w->errors[task] = ray_error(ray_err_code_str(err),"parquet: direct column write failed"); break; }
        }
        /* Fold this row group's chunk partials into the column's zone. */
        if (local.zone && !w->errors[task]) {
            while (atomic_exchange_explicit(&w->locks[c],1,memory_order_acquire)) RAY_CPU_RELAX();
            ray_err_t me = ray_col_stream_index_merge(&w->writers[c],&local);
            atomic_store_explicit(&w->locks[c],0,memory_order_release);
            if (me != RAY_OK && !w->errors[task]) w->errors[task] = ray_error(ray_err_code_str(me),"parquet: zone merge");
        }
        /* Unmerged accumulator (task error): ray_col_stream_abort would
         * fclose local.fp a second time, so free the zone directly. */
        if (local.zone) { ray_zone_acc_free(local.zone); ray_free_raw(local.zone); local.zone = NULL; }
        /* Start this chunk's writeback now: the pages leave while the
         * import goes on, instead of all at the final sync.  A failed flush
         * has dropped its buffer, and the close after it may well succeed:
         * it is the task's error.  A generation-2 column's staged payload
         * is encoded and dropped at its close: none of it is written back. */
        if (w->writeback && w->writers[c].gen != 2 && !w->errors[task]) {
            if (fflush(local.fp) != 0) w->errors[task] = pq_error("native column write failed");
            else ray_file_writeback_start(fileno(local.fp),32+w->offsets[g]*(int64_t)size,
                                          (row-w->offsets[g])*(int64_t)size);
        }
        if (fclose(local.fp) && !w->errors[task]) w->errors[task] = pq_error("native column close failed");
        /* The task's writer owns no file of its own (tmp_path is the
         * column's, left unset here): abort only frees what an append may
         * have made, such as the runtime id cache of a runtime-domain
         * chunk. */
        local.fp = NULL;
        ray_col_stream_abort(&local);
        if (local.had_nulls) atomic_store_explicit(&w->nulls[c],1,memory_order_relaxed);
        if (!w->errors[task] && row != w->offsets[g+1]) w->errors[task] = pq_error("row group ended before its assigned output range");
        if (spare) pq_trade_buffers(&r->cursors[0],spare);
        ray_parquet_close(r);
        /* the chunk's one task is done with its seeded positions */
        if (w->dicts) pq_dicts_free_one(&w->dicts[g*w->parent->ncols+c]);
    next:
        if (w->errors[task]) pq_task_msg_note(w->emsg,task);
    }
}

/* While the passes run, a background thread appends the file domain's new
 * entries to the symbol file every quarter second (and starts their
 * writeback), so the final flush writes only the tail and its sync finds
 * the rest on disk. */
typedef struct {
    ray_sym_domain_t* dom;     /* the first (the shared one, for the trace) */
    ray_sym_domain_t** doms;   /* every symbol file's domain: one, or one a column (symfile 'column) */
    int64_t ndoms;
    _Atomic(bool) stop; _Atomic(int) err;
} pq_symflush_t;
static void pq_symflush_fn(void* arg) {
    pq_symflush_t* s = arg;
    while (!atomic_load_explicit(&s->stop,memory_order_acquire)) {
        for (int64_t i = 0; i < s->ndoms; i++) {
            ray_err_t e = ray_sym_domain_flush_append(s->doms[i],false);
            if (e != RAY_OK) { atomic_store_explicit(&s->err,(int)e,memory_order_release); return; }
        }
        /* in slices, so the import's end does not wait out the interval */
        for (int i = 0; i < 25 && !atomic_load_explicit(&s->stop,memory_order_acquire); i++)
            ray_sleep_ms(10);
    }
}

/* ---- the grouped symbol import (table/symgrp.h) ---------------------------
 * A symbol column whose strings would make the import dictionary too big to
 * probe at random goes in two decodes of its chunks: the first deduplicates
 * each chunk and stages its distinct strings' hashes and lengths, the
 * dictionary then gives them verdicts one hash group at a time, and the
 * second decode writes the new strings, compares every candidate's bytes
 * with its record and writes the codes.  No string is kept between the two;
 * the symbol file is only appended to and read in position order. */
typedef enum { PQ_SYM_AUTO, PQ_SYM_DIRECT, PQ_SYM_GROUPED } pq_sym_mode;

/* One chunk's exact dedupe: local ids by first occurrence (0 is the null
 * and "" row), a repeat found by length, then hash, then bytes.  The bytes
 * of the generation's strings sit in an arena; when it is full the table
 * starts over, so a later repeat gets an id of its own, which the
 * dictionary links to the first.  Both decodes make the same ids. */
typedef struct {
    ray_symgrp_fp_t* fp;        /* local id i + 1 at fp[i] */
    uint32_t* cnt;              /* FREQ: rows per local id */
    int64_t n, cap;
    uint32_t* slot; uint64_t mask;
    int64_t* aoff;              /* arena offset, by local id - first */
    char* arena; int64_t abytes, acap, first, gens;
    int64_t alim;               /* a generation's arena bytes (the pass's; the
                                 * arena may have grown past it for one string) */
} pq_dedup;

static void pq_dedup_free(pq_dedup* d) {
    ray_free_raw(d->fp); ray_free_raw(d->cnt); ray_free_raw(d->slot);
    ray_free_raw(d->aoff); ray_free_raw(d->arena);
    memset(d,0,sizeof(*d));
}
/* The arena starts small and doubles up to a generation's bytes: a worker
 * whose chunks are small never holds the generation limit's memory. */
#define PQ_DEDUP_ARENA0 ((int64_t)64 << 10)
static bool pq_dedup_init(pq_dedup* d, int64_t alim, bool counts) {
    memset(d,0,sizeof(*d));
    d->alim = alim; d->acap = alim < PQ_DEDUP_ARENA0 ? alim : PQ_DEDUP_ARENA0;
    d->first = 1; d->cap = 1024; d->mask = 2047;
    d->fp = ray_alloc_raw((size_t)d->cap*sizeof(*d->fp));
    d->aoff = ray_alloc_raw((size_t)d->cap*sizeof(*d->aoff));
    d->slot = ray_calloc_raw((size_t)(d->mask+1)*sizeof(*d->slot));
    d->arena = ray_alloc_raw((size_t)(d->acap > 0 ? d->acap : 1));
    if (counts) d->cnt = ray_calloc_raw((size_t)(d->cap+1)*sizeof(*d->cnt));
    bool ok = d->fp && d->aoff && d->slot && d->arena && (!counts || d->cnt);
    /* a part allocated is freed: the next reset inits again (no fp) and
     * clears the struct, which kept the other buffers' last pointers */
    if (!ok) pq_dedup_free(d);
    return ok;
}
/* A worker's dedupe for its next chunk, the buffers its earlier chunks grew
 * kept (warm pages, no allocation a task).  The ids depend only on the
 * chunk and the generation limit, so both decodes still agree. */
static bool pq_dedup_reset(pq_dedup* d, int64_t alim, bool counts) {
    if (!d->fp) return pq_dedup_init(d,alim,counts);
    d->n = 0; d->first = 1; d->abytes = 0; d->gens = 0; d->alim = alim;
    memset(d->slot,0,(size_t)(d->mask+1)*sizeof(*d->slot));
    if (counts && !d->cnt) d->cnt = ray_alloc_raw((size_t)(d->cap+1)*sizeof(*d->cnt));
    if (counts && !d->cnt) return false;
    if (d->cnt) memset(d->cnt,0,(size_t)(d->cap+1)*sizeof(*d->cnt));
    return true;
}
static bool pq_dedup_rehash(pq_dedup* d, uint64_t cap) {
    uint32_t* s = ray_calloc_raw((size_t)cap*sizeof(*s));
    if (!s) return false;
    ray_free_raw(d->slot); d->slot = s; d->mask = cap-1;
    for (int64_t id = d->first; id <= d->n; id++) {
        uint64_t i = d->fp[id-1].h & d->mask;
        while (d->slot[i]) i = (i+1) & d->mask;
        d->slot[i] = (uint32_t)id;
    }
    return true;
}
/* The local id of a non-empty string; *fresh when it is its first
 * occurrence (of the generation).  0 on allocation failure. */
static uint32_t pq_dedup_id(pq_dedup* d, uint64_t h, const char* s, uint32_t len, bool* fresh) {
    uint64_t i = h & d->mask;
    for (uint32_t v; (v = d->slot[i]); i = (i+1) & d->mask) {
        const ray_symgrp_fp_t* f = &d->fp[v-1];
        if (f->len == len && f->h == h && !memcmp(d->arena+d->aoff[v-d->first],s,len)) { *fresh = false; return v; }
    }
    *fresh = true;
    if (d->n >= UINT32_MAX-1) return 0;
    if (d->abytes+len > d->alim && d->n >= d->first) {
        /* a new generation */
        memset(d->slot,0,(size_t)(d->mask+1)*sizeof(*d->slot));
        d->abytes = 0; d->first = d->n+1; d->gens++;
        i = h & d->mask;
    }
    if (d->n == d->cap) {
        int64_t nc = d->cap*2;
        ray_symgrp_fp_t* fp = ray_realloc_raw(d->fp,(size_t)nc*sizeof(*fp));
        if (!fp) return 0;
        d->fp = fp;
        if (d->cnt) {
            uint32_t* c = ray_realloc_raw(d->cnt,(size_t)(nc+1)*sizeof(*c));
            if (!c) return 0;
            memset(c+d->cap+1,0,(size_t)(nc-d->cap)*sizeof(*c));
            d->cnt = c;
        }
        d->cap = nc;
    }
    if (d->n+1-d->first >= (int64_t)(d->mask+1)/2) {
        int64_t* ao = ray_realloc_raw(d->aoff,(size_t)(d->mask+1)*sizeof(*ao));
        if (!ao || (d->aoff = ao, !pq_dedup_rehash(d,(d->mask+1)*2))) return 0;
        i = h & d->mask;
        while (d->slot[i]) i = (i+1) & d->mask;
    }
    if (d->abytes+len > d->acap) {
        /* doubled up to the generation's bytes (past them by one string at
         * most) */
        int64_t need = d->abytes+len, nc = d->acap*2;
        if (nc > d->alim) nc = d->alim;
        if (nc < need) nc = need;
        char* a = ray_realloc_raw(d->arena,(size_t)nc);
        if (!a) return 0;
        d->arena = a; d->acap = nc;
    }
    if (len) memcpy(d->arena+d->abytes,s,len);
    d->aoff[d->n+1-d->first] = d->abytes; d->abytes += len;
    d->fp[d->n] = (ray_symgrp_fp_t){h,len,(uint32_t)(d->n+1)};
    d->slot[i] = (uint32_t)(++d->n);
    return (uint32_t)d->n;
}

/* A grouped symbol column's string-prefix bounds by column vector (the
 * column writer's RAY_ENC_SYM_PFX, ray_encw_set_sym_bounds), made by its
 * second decode from the strings it walks, so its close reads no string of
 * the dictionary; the tasks of neighbouring row groups share the vectors at
 * their edges.  has[v]: vector v holds a non-null row. */
typedef struct {
    _Atomic(uint32_t)* mn;
    _Atomic(uint32_t)* mx;
    _Atomic(uint8_t)* has;
    int64_t n;
} pq_symb;

/* A worker's buffers for the pass's chunks, kept from one chunk to the
 * next: grown once, their pages warm, freed with the pass. */
typedef struct {
    pq_dedup d;
    uint32_t* dmap; int64_t dcap;            /* dictionary index -> local id */
    ray_symgrp_res_t* res; uint32_t* map; int64_t rcap;
    uint32_t* pfx;                           /* [rcap] second: string prefixes by local id */
    ray_t* vec;                              /* a batch of codes */
    char* wbuf;                              /* records on their way to the file, 2 PQ_GWBUF */
} pq_gscratch;
#define PQ_GWBUF ((int64_t)1 << 20)

/* The trace's split of the second decode: verdicts, walk, finish (per
 * task, summed over the workers) and the windows' load and settle. */
enum { PQ_GS_VERDICTS, PQ_GS_WALK, PQ_GS_FINISH, PQ_GS_LOAD, PQ_GS_SETTLE, PQ_GS_N };
typedef struct { int64_t ns, majflt, rd, wr; } pq_tio_t;

typedef struct {
    pq_direct_work* dw;
    int64_t c;                   /* the column */
    ray_symgrp_t* g;
    ray_symimp_t* imp;
    int64_t ta, tb;              /* the window of the second decode */
    int64_t acap;                /* dedupe arena per task */
    uint64_t hmask;              /* the hashes kept (all but in a collision test) */
    bool counts, redo, trace;
    pq_gscratch* ws;             /* [nws], by worker */
    pq_symb* sb;                 /* the column's vector bounds, or NULL: its writer reads the dictionary */
    int64_t nws;
    _Atomic(int64_t) rows, gens;
    _Atomic(int64_t) split[PQ_GS_N][4];
} pq_gwork;

/* One chunk's walk, either decode. */
typedef struct {
    pq_gwork* w;
    int64_t t;
    uint32_t worker;
    pq_dedup d;
    uint32_t* dmap;              /* dictionary index -> local id */
    int64_t dcap;
    bool dmapped;
    bool second;
    int64_t nres;                /* second: local ids the first decode made */
    ray_symgrp_res_t* res;       /* second: verdicts by local id */
    uint32_t* map;               /* second: positions by local id */
    uint32_t* pfx;               /* second, w->sb: string prefixes by local id */
    int64_t row;                 /* second: the column row the next code is */
    int64_t bv;                  /* second, w->sb: the vector being bounded (-1 none), */
    uint32_t bmn, bmx; bool bhave;   /*   its bounds so far */
    /* second, ROWS*: the task's records in two runs, [1] those later tasks
     * meet again, [0] the others (ray_symgrp_task_off) */
    int64_t cursor[2];           /* the next record's offset */
    char* wbuf[2];               /* records not yet written, */
    int64_t wlen[2], woff[2];    /*   wlen bytes for file offset woff on */
    uint32_t* codes; int64_t ncodes;
    ray_t* vec; ray_col_stream_t* out;
    int64_t cmp, cmpb;
    const char* err;
} pq_gtask;

static bool pq_g_inject(const char* step);
/* Records to the symbol file (RAY_PQ_SYM_INJECT=write fails them). */
static bool pq_g_write(pq_gtask* k, int64_t off, const void* p, size_t n) {
    return !pq_g_inject("write") && ray_symimp_write(k->w->imp,off,p,n);
}
/* The task's buffered records of run `a` to the file. */
static bool pq_g_wflush1(pq_gtask* k, int a) {
    if (!k->wlen[a]) return true;
    bool ok = pq_g_write(k,k->woff[a],k->wbuf[a],(size_t)k->wlen[a]);
    k->woff[a] += k->wlen[a]; k->wlen[a] = 0;
    return ok;
}
static bool pq_g_wflush(pq_gtask* k) { return pq_g_wflush1(k,0) && pq_g_wflush1(k,1); }
/* ROWS*: record `pos` at `off`, run a's next: through the run's buffer,
 * written to the file in large pieces (ray_symimp_write). */
static bool pq_g_record(pq_gtask* k, int a, int64_t pos, int64_t off, const char* s, uint32_t len) {
    ray_symimp_place(k->w->imp,pos,off);
    if (k->wlen[a] && k->woff[a] + k->wlen[a] != off && !pq_g_wflush1(k,a)) return false;
    if (k->wlen[a] + 4 + (int64_t)len > PQ_GWBUF && !pq_g_wflush1(k,a)) return false;
    if (!k->wlen[a]) k->woff[a] = off;
    if (4 + (int64_t)len > PQ_GWBUF)   /* past the buffer: straight to the file */
        return pq_g_write(k,off,&len,4) && pq_g_write(k,off+4,s,len) &&
               (k->woff[a] = off + 4 + len, true);
    memcpy(k->wbuf[a] + k->wlen[a],&len,4);
    if (len) memcpy(k->wbuf[a] + k->wlen[a] + 4,s,len);
    k->wlen[a] += 4 + (int64_t)len;
    return true;
}
/* Whether `s` is this task's own new record at `pos` (maybe still in one
 * of its buffers). */
static bool pq_g_same_own(pq_gtask* k, uint32_t pos, const char* s, uint32_t len) {
    int64_t off = ray_symimp_offset(k->w->imp,pos);
    for (int a = 0; a < 2; a++)
        if (k->wlen[a] && off >= k->woff[a] && off < k->woff[a] + k->wlen[a]) {
            const char* r = k->wbuf[a] + (off - k->woff[a]);
            uint32_t rl; memcpy(&rl,r,4);
            return rl == len && (!len || !memcmp(r + 4,s,len));
        }
    return ray_symgrp_same(k->w->g,pos,s,len);
}

/* A local id's first occurrence in the second decode: its verdict. */
static bool pq_g2_first(pq_gtask* k, uint32_t local, uint64_t h, const char* s, uint32_t len) {
    ray_symgrp_res_t* v = &k->res[local];
    int64_t pos = v->pos;
    if (v->kind == RAY_SYMGRP_NEW) {
        if (ray_sym_has_nul(s,len)) return false;   /* PQ_SYM_NUL */
        /* a redo wrote it already */
        if (v->off < 0) {
            int a = v->again ? 1 : 0;
            int64_t off = k->cursor[a]; k->cursor[a] += 4+(int64_t)len;
            if (!k->w->redo && !pq_g_record(k,a,pos,off,s,len)) return false;
        } else if (!k->w->redo) ray_symimp_put(k->w->imp,pos,v->off,s,len);
    } else if (v->kind == RAY_SYMGRP_OLD || v->kind == RAY_SYMGRP_REF) {
        if (k->w->redo) {
            /* compared in the first run: a mismatch has the position the
             * window's settle gave it */
            int64_t o = ray_symgrp_override(k->w->g,k->t,local);
            if (o >= 0) pos = o;
        } else if (v->kind == RAY_SYMGRP_REF && v->owner != k->t && v->owner >= k->w->ta) {
            /* another task of the window writes the record: compared after it;
             * one with a NUL byte matches no record (PQ_SYM_NUL) */
            if (ray_sym_has_nul(s,len) ||
                !ray_symgrp_defer(k->w->g,k->worker,k->t,local,h,(uint32_t)pos,s,len)) return false;
        } else {
            /* compared now; a mismatch takes its position at the window's
             * end, in an order the workers do not decide (the codes written
             * meanwhile are written again) */
            k->cmp++; k->cmpb += len;
            bool same = v->kind == RAY_SYMGRP_REF && v->owner == k->t ? pq_g_same_own(k,(uint32_t)pos,s,len)
                                                                      : ray_symgrp_same(k->w->g,(uint32_t)pos,s,len);
            if (!same && (ray_sym_has_nul(s,len) ||   /* a new record: PQ_SYM_NUL */
                          !ray_symgrp_mismatch(k->w->g,k->worker,k->t,local,h,s,len))) return false;
        }
    } else return false;
    k->map[local] = (uint32_t)pos;
    if (k->pfx) {   /* encw_pfx4: the first four bytes, big-endian, zero-padded */
        uint32_t x = 0;
        for (uint32_t i = 0; i < 4; i++) x = (x << 8) | (i < len ? (uint8_t)s[i] : 0u);
        k->pfx[local] = x;
    }
    return true;
}

/* A string's local id, first occurrences seen to. */
static bool pq_g_local(pq_gtask* k, const char* s, uint32_t len, uint32_t* local) {
    if (!len) { *local = 0; return true; }
    uint64_t h = ray_hash_bytes(s,len) & k->w->hmask;
    bool fresh;
    uint32_t id = pq_dedup_id(&k->d,h,s,len,&fresh);
    if (!id || (k->second && id > k->nres)) return false;
    if (fresh && k->second && !pq_g2_first(k,id,h,s,len)) return false;
    *local = id;
    return true;
}

static bool pq_g_flush(pq_gtask* k) {
    if (!k->ncodes) return true;
    k->vec->len = k->ncodes;
    ray_err_t e = ray_col_stream_append(k->out,k->vec);
    k->ncodes = 0;
    return e == RAY_OK;
}
/* The task's bounds of vector k->bv into the column's: a vector at a row
 * group's edge is shared with the neighbouring task. */
static void pq_g_bound_merge(pq_gtask* k) {
    pq_symb* b = k->w->sb;
    if (!b || k->bv < 0 || !k->bhave) return;
    uint32_t cur = atomic_load_explicit(&b->mn[k->bv],memory_order_relaxed);
    while (k->bmn < cur && !atomic_compare_exchange_weak_explicit(&b->mn[k->bv],&cur,k->bmn,
               memory_order_relaxed,memory_order_relaxed)) {}
    cur = atomic_load_explicit(&b->mx[k->bv],memory_order_relaxed);
    while (k->bmx > cur && !atomic_compare_exchange_weak_explicit(&b->mx[k->bv],&cur,k->bmx,
               memory_order_relaxed,memory_order_relaxed)) {}
    atomic_store_explicit(&b->has[k->bv],1,memory_order_relaxed);
}

/* `run` rows of local id `local` into the bounds of their vectors (local 0:
 * the null symbol, bounding nothing). */
static void pq_g_bound(pq_gtask* k, uint32_t local, int64_t run) {
    while (run > 0) {
        int64_t v = k->row / RAY_ENC_VEC, m = (v + 1) * RAY_ENC_VEC - k->row;
        if (m > run) m = run;
        if (v != k->bv) { pq_g_bound_merge(k); k->bv = v; k->bhave = false; }
        if (local) {
            uint32_t p = k->pfx[local];
            if (!k->bhave || p < k->bmn) k->bmn = p;
            if (!k->bhave || p > k->bmx) k->bmx = p;
            k->bhave = true;
        }
        k->row += m; run -= m;
    }
}

/* `run` rows of local id `local`. */
static bool pq_g_emit(pq_gtask* k, uint32_t local, int64_t run) {
    if (k->d.cnt) k->d.cnt[local] += (uint32_t)run;
    if (!k->second) return true;
    if (k->pfx) pq_g_bound(k,local,run);
    uint32_t pos = k->map[local];
    while (run > 0) {
        int64_t room = PQ_BATCH-k->ncodes, m = run < room ? run : room;
        for (int64_t i = 0; i < m; i++) k->codes[k->ncodes+i] = pos;
        k->ncodes += m; run -= m;
        if (k->ncodes == PQ_BATCH && !pq_g_flush(k)) return false;
    }
    return true;
}

/* The chunk's rows, as pq_decode_symbols reads them. */
static const char* pq_g_walk(pq_column* c, pq_schema* s, int64_t rows, pq_gtask* k) {
    for (int64_t at = 0; at < rows;) {
        if (ray_interrupted()) return "scan interrupted";
        if (!c->page_left) { const char* err = pq_page(c,s,NULL,rows-at); if (err) return err; }
        if (c->have_dict && !k->dmapped) {
            if (k->dcap < c->dict_count) {
                uint32_t* m = ray_realloc_raw(k->dmap,(size_t)c->dict_count*sizeof(*k->dmap));
                if (!m) return PQ_OOM_SYM_DICT;
                k->dmap = m; k->dcap = c->dict_count;
            }
            k->dmapped = true;
            for (int64_t i = 0; i < c->dict_count; i++)
                if (!pq_g_local(k,(const char*)c->strings[i].p,c->strings[i].n,&k->dmap[i]))
                    return ray_sym_has_nul((const char*)c->strings[i].p,c->strings[i].n) ? PQ_SYM_NUL : PQ_OOM_SYMBOL;
        }
        int64_t n = rows-at < c->page_left ? rows-at : c->page_left;
        for (int64_t i = 0; i < n; i++) {
            uint32_t local;
            if (c->delta.active) {
                uint32_t present = 1;
                if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
                if (!present) { c->page_nulls++; if (!pq_g_emit(k,0,1)) return "symbol code write failed"; continue; }
                /* DELTA_BINARY_PACKED is numeric only; the page gate refuses
                 * it on a symbol column. */
                return "unsupported value encoding (delta binary packed on a symbol column)";
            }
            if (c->str_delta) {
                uint32_t present = 1;
                if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
                if (!present) { c->page_nulls++; if (!pq_g_emit(k,0,1)) return "symbol code write failed"; continue; }
                const uint8_t* p; uint32_t len;
                const char* derr = pq_str_delta_next(c,s,&p,&len,NULL);
                if (derr) return derr;
                if (s->strict && (!len || (s->converted == 0 && !pq_utf8(p,len))))
                    return "nonnull text is empty or invalid UTF-8";
                if (!pq_g_local(k,(const char*)p,len,&local))
                    return ray_sym_has_nul((const char*)p,len) ? PQ_SYM_NUL : PQ_OOM_SYMBOL;
                if (!pq_g_emit(k,local,1)) return "symbol code write failed";
                continue;
            }
            if (!c->optional && c->encoding && c->ids.left && !c->ids.packed) {
                uint32_t id = c->ids.value;
                if (id >= c->dict_count || !k->dmapped) return "invalid symbol dictionary index";
                local = k->dmap[id];
                if (!local && s->strict) return "nonnull empty text collides with native null";
                int64_t run = n-i < (int64_t)c->ids.left ? n-i : (int64_t)c->ids.left;
                if (!pq_g_emit(k,local,run)) return "symbol code write failed";
                c->ids.left -= (uint64_t)run; i += run-1; continue;
            }
            uint32_t present = 1;
            if (c->optional && (!pq_rle_next(&c->defs,&present) || present > 1)) return "invalid definition levels";
            if (!present) { c->page_nulls++; if (!pq_g_emit(k,0,1)) return "symbol code write failed"; continue; }
            if (c->encoding) {
                uint32_t id;
                if (!pq_rle_next(&c->ids,&id) || id >= c->dict_count || !k->dmapped) return "invalid symbol dictionary index";
                local = k->dmap[id];
                if (!local && s->strict) return "nonnull empty text collides with native null";
            } else {
                const uint8_t *lp, *p;
                if (!pq_take(&c->values,4,&lp)) return "truncated string length";
                uint32_t len = pq_u32(lp);
                if (!pq_take(&c->values,len,&p)) return "truncated string data";
                if (s->strict && (!len || (s->converted == 0 && !pq_utf8(p,len))))
                    return "nonnull text is empty or invalid UTF-8";
                if (!pq_g_local(k,(const char*)p,len,&local))
                    return ray_sym_has_nul((const char*)p,len) ? PQ_SYM_NUL : PQ_OOM_SYMBOL;
            }
            if (!pq_g_emit(k,local,1)) return "symbol code write failed";
        }
        at += n; c->page_left -= n; c->chunk_left -= n;
        if (!c->page_left) {
            if (c->optional && !pq_rle_done(&c->defs)) return "excess definition levels";
            if (c->expected_nulls >= 0 && c->page_nulls != c->expected_nulls) return "v2 null count mismatch";
            if (c->str_delta) { const char* derr = pq_str_delta_done(c); if (derr) return derr; }
            else if (c->delta.active) { const char* derr = pq_delta_done(c); if (derr) return derr; }
            else if (c->encoding) { if (!pq_rle_done(&c->ids)) return "excess dictionary indices"; }
            else if (c->values.p != c->values.end) return "excess string values";
            if (!c->chunk_left && c->chunk.p != c->chunk.end) return "excess column pages";
        }
    }
    return NULL;
}

/* Fault injection for the suite: RAY_PQ_SYM_INJECT names the step that
 * fails as out of memory ("r1", "p2", "load", "r2", "settle"; "reload" in
 * table/symgrp.c: a window's load after the first), whose record writes
 * fail ("write"), or is cancelled ("cancel"; a chunked column's "chunk"
 * and "flush", pq_chunked_late); debug builds only. */
static bool pq_g_inject(const char* step) {
#if defined(DEBUG)
    const char* e = getenv("RAY_PQ_SYM_INJECT");
    if (!e || strcmp(e,step) != 0) return false;
    if (!strcmp(step,"cancel")) { ray_request_interrupt(); return false; }
    return true;
#else
    (void)step; return false;
#endif
}

/* A grouped task's error: "cancel" once the import is interrupted (the
 * walks stop on it with an error of their own), as the direct import has it. */
static ray_t* pq_g_error(const ray_parquet_t* r, const char* err, int64_t c) {
    return ray_interrupted() ? ray_error("cancel","parquet conversion interrupted") : pq_col_error(r,err,c);
}

/* The chunk's reader, its cursor holding the worker's buffers. */
static ray_parquet_t* pq_g_reader(pq_gwork* w, int64_t g, uint32_t worker, const char** err, int64_t* bad) {
    pq_direct_work* dw = w->dw;
    ray_parquet_t* r = pq_group_reader(dw->parent,g,1);
    if (!r) { *err = PQ_OOM_ROW_GROUP; return NULL; }
    r->selected[0] = (int32_t)w->c; r->nselected = r->noutput = 1;
    if ((int64_t)worker < dw->nspare) pq_trade_buffers(&r->cursors[0],&dw->spare[worker]);
    r->group++;
    *err = pq_start_group(r,bad);
    return r;
}
static void pq_g_reader_close(pq_gwork* w, ray_parquet_t* r, uint32_t worker) {
    if ((int64_t)worker < w->dw->nspare) pq_trade_buffers(&r->cursors[0],&w->dw->spare[worker]);
    ray_parquet_close(r);
}
/* The chunk read ahead again for the second decode (and the same column's
 * next chunks), whatever the first asked for. */
static void pq_g_prefetch(pq_direct_work* w, int64_t g, int64_t c) {
    if (!w->prefetched) return;
    ray_parquet_t* r = w->parent;
    int64_t ahead = 0;
    for (int64_t k = 0; k <= w->prefetch && g + k < r->ngroups; k++) {
        int64_t i = (g+k)*r->ncols+c, lo = w->chunk_lo[i], hi = w->chunk_hi[i];
        if (lo < 0) continue;
        if (k > 0 && (ahead += hi - lo) > w->ahead_bytes) break;
        ray_vm_advise_willneed(r->map + lo,(size_t)(hi-lo));
    }
}

/* The calling thread's major faults, read and written bytes and time
 * (the trace's split; zero without it). */
static pq_tio_t pq_tio_now(bool on) {
    pq_tio_t io = {0};
    if (!on) return io;
    io.ns = ray_profile_now_ns();
    ray_io_counters_t c;
    ray_io_counters(true,&c);
    io.majflt = c.majflt; io.rd = c.rd; io.wr = c.wr;
    return io;
}
static void pq_tio_add(pq_gwork* w, int part, pq_tio_t a, pq_tio_t b) {
    if (!w->trace) return;
    atomic_fetch_add_explicit(&w->split[part][0],b.ns-a.ns,memory_order_relaxed);
    atomic_fetch_add_explicit(&w->split[part][1],b.majflt-a.majflt,memory_order_relaxed);
    atomic_fetch_add_explicit(&w->split[part][2],b.rd-a.rd,memory_order_relaxed);
    atomic_fetch_add_explicit(&w->split[part][3],b.wr-a.wr,memory_order_relaxed);
}

/* The worker's buffers into the task, and back after it. */
static pq_gscratch* pq_g_scratch(pq_gwork* w, uint32_t worker, pq_gtask* k) {
    pq_gscratch* ws = (int64_t)worker < w->nws ? &w->ws[worker] : NULL;
    if (ws) { k->d = ws->d; k->dmap = ws->dmap; k->dcap = ws->dcap; }
    return ws;
}
static void pq_g_scratch_back(pq_gscratch* ws, pq_gtask* k) {
    if (ws) { ws->d = k->d; ws->dmap = k->dmap; ws->dcap = k->dcap; }
    else { pq_dedup_free(&k->d); ray_free_raw(k->dmap); }
}

/* First decode of row group g: stage its distinct strings. */
static void pq_g1_task(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    pq_gwork* w = ptr; pq_direct_work* dw = w->dw;
    for (int64_t g = start; g < end; g++) {
        if (dw->prefetched) pq_prefetch_chunks(dw,g,w->c);
        pq_gtask k = {.w = w, .t = g, .worker = worker};
        pq_gscratch* ws = pq_g_scratch(w,worker,&k);
        const char* err = NULL;
        int64_t bad = -1;   /* the column, for its decode errors */
        ray_parquet_t* r = pq_g_reader(w,g,worker,&err,&bad);
        if (!err && !pq_dedup_reset(&k.d,w->acap,w->counts)) err = PQ_OOM_SYM_DEDUPE;
        if (!err && pq_g_inject("r1")) err = PQ_OOM_SYM_DEDUPE;
        if (!err && r->group_left) {
            pq_schema schema = r->schema[w->c]; schema.import_domain = NULL;
            err = pq_g_walk(&r->cursors[0],&schema,r->group_left,&k);
            if (err) bad = w->c;
        }
        if (!err) atomic_fetch_add_explicit(&w->rows,r->group_rows,memory_order_relaxed);
        if (!err && !ray_symgrp_stage(w->g,g,k.d.n,k.d.fp,k.d.cnt ? k.d.cnt+1 : NULL))
            err = PQ_OOM_SYM_STAGING;
        atomic_fetch_add_explicit(&w->gens,k.d.gens,memory_order_relaxed);
        if (err && !dw->errors[g]) { dw->errors[g] = pq_g_error(dw->parent,err,bad); pq_task_msg_note(dw->emsg,g); }
        pq_g_scratch_back(ws,&k);
        if (r) pq_g_reader_close(w,r,worker);
    }
}

/* Second decode of row group g: records, comparisons, codes. */
static void pq_g2_task(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    pq_gwork* w = ptr; pq_direct_work* dw = w->dw;
    for (int64_t i = start; i < end; i++) {
        int64_t g = w->redo ? i : w->ta+i;   /* a redo is given its task itself */
        pq_tio_t io0 = pq_tio_now(w->trace), io1 = io0, io2 = io0;
        pq_g_prefetch(dw,g,w->c);
        pq_gtask k = {.w = w, .t = g, .worker = worker, .second = true};
        pq_gscratch* ws = pq_g_scratch(w,worker,&k);
        ray_col_stream_t local = {0};
        const char* err = NULL;
        int64_t n = ray_symgrp_task_size(w->g,g);
        k.nres = n;
        int64_t bad = -1;   /* the column, for its decode errors */
        ray_parquet_t* r = pq_g_reader(w,g,worker,&err,&bad);
        if (ws && ws->rcap < n+1) {
            ray_symgrp_res_t* res = ray_realloc_raw(ws->res,(size_t)(n+1)*sizeof(*res));
            if (res) ws->res = res;
            uint32_t* map = res ? ray_realloc_raw(ws->map,(size_t)(n+1)*sizeof(*map)) : NULL;
            if (map) ws->map = map;
            uint32_t* pfx = map ? ray_realloc_raw(ws->pfx,(size_t)(n+1)*sizeof(*pfx)) : NULL;
            if (pfx) { ws->pfx = pfx; ws->rcap = n+1; }
        }
        if (ws && !ws->vec) {
            ray_t* v = ray_sym_vec_new(RAY_SYM_W32,PQ_BATCH);
            if (v && !RAY_IS_ERR(v)) { v->sym_domain = dw->writers[w->c].dom; ray_sym_domain_retain(v->sym_domain); ws->vec = v; }
            else if (v) ray_error_free(v);
        }
        if (ws && !ws->wbuf) ws->wbuf = ray_alloc_raw((size_t)PQ_GWBUF*2);
        if (ws && ws->rcap >= n+1) { k.res = ws->res; k.map = ws->map; k.pfx = w->sb ? ws->pfx : NULL; }
        k.row = dw->offsets[g]; k.bv = -1;
        if (ws) { k.vec = ws->vec; k.wbuf[0] = ws->wbuf; k.wbuf[1] = ws->wbuf ? ws->wbuf + PQ_GWBUF : NULL; }
        if (!err && (!ws || !k.res || !k.map || !k.vec || !k.wbuf[0] || !pq_dedup_reset(&k.d,w->acap,false)))
            err = PQ_OOM_SYM_CODE;
        if (!err && pq_g_inject("r2")) err = PQ_OOM_SYM_CODE;
        if (!err) (void)pq_g_inject("cancel");   /* the walk below sees it */
        if (!err && !ray_symgrp_task(w->g,g,k.res)) err = "symbol verdicts unavailable";
        io1 = pq_tio_now(w->trace);
        if (!err) {
            k.map[0] = 0;
            k.cursor[0] = ray_symgrp_task_off(w->g,g,false);
            k.cursor[1] = ray_symgrp_task_off(w->g,g,true);
            k.codes = (uint32_t*)ray_data(k.vec);
            k.ncodes = 0;
            local.type = RAY_SYM; local.dom = dw->writers[w->c].dom;
            local.fp = fopen(dw->writers[w->c].stage_path,"r+b");
            if (!local.fp) err = "cannot open native column";
        }
        if (!err) {
            int64_t offset = 32+dw->offsets[g]*4;
#ifdef RAY_OS_WINDOWS
            bool seek = _fseeki64(local.fp,offset,SEEK_SET) == 0;
#else
            bool seek = fseeko(local.fp,(off_t)offset,SEEK_SET) == 0;
#endif
            if (!seek) err = "cannot seek native output range";
        }
        k.out = &local;
        if (!err && r->group_left) {
            pq_schema schema = r->schema[w->c]; schema.import_domain = NULL;
            err = pq_g_walk(&r->cursors[0],&schema,r->group_left,&k);
            if (err) bad = w->c;
        }
        if (!err && !pq_g_wflush(&k)) err = "symbol file write failed";
        if (!err && !w->redo) ray_symgrp_task_written(w->g,g);
        if (!err) pq_g_bound_merge(&k);
        io2 = pq_tio_now(w->trace);
        if (!err && !pq_g_flush(&k)) err = "native column write failed";
        if (!err && dw->writeback && dw->writers[w->c].gen != 2) {
            if (fflush(local.fp) != 0) err = "native column write failed";
            else ray_file_writeback_start(fileno(local.fp),32+dw->offsets[g]*4,(dw->offsets[g+1]-dw->offsets[g])*4);
        }
        if (local.fp && fclose(local.fp) && !err) err = "native column close failed";
        local.fp = NULL;
        ray_col_stream_abort(&local);   /* frees what an append made; no file of its own */
        if (!err && local.rows != dw->offsets[g+1]-dw->offsets[g]) err = "row group ended before its assigned output range";
        if (local.had_nulls) atomic_store_explicit(&dw->nulls[w->c],1,memory_order_relaxed);
        if (err && !dw->errors[g]) { dw->errors[g] = pq_g_error(dw->parent,err,bad); pq_task_msg_note(dw->emsg,g); }
        ray_symgrp_note(w->g,k.cmp,k.cmpb);
        pq_g_scratch_back(ws,&k);
        if (r) pq_g_reader_close(w,r,worker);
        if (w->trace) {
            pq_tio_t io3 = pq_tio_now(true);
            if (!io2.ns) io2 = io3;
            pq_tio_add(w,PQ_GS_VERDICTS,io0,io1);
            pq_tio_add(w,PQ_GS_WALK,io1,io2);
            pq_tio_add(w,PQ_GS_FINISH,io2,io3);
        }
    }
}

/* The process's I/O counters (ray_io_counters), for the trace's phase lines. */
typedef struct { int64_t rd, wr, syscr, syscw, majflt; } pq_io_t;
static pq_io_t pq_io_now(void) {
    ray_io_counters_t c;
    ray_io_counters(false,&c);
    return (pq_io_t){c.rd,c.wr,c.syscr,c.syscw,c.majflt};
}
static void pq_io_print(const char* phase, pq_io_t a, pq_io_t b, int64_t t0, int64_t t1) {
    fprintf(stderr," %s=%.1fms rd=%.1fMB wr=%.1fMB syscr=%lld syscw=%lld majflt=%lld",phase,
            (double)(t1-t0)/1e6,(double)(b.rd-a.rd)/1048576.0,(double)(b.wr-a.wr)/1048576.0,
            (long long)(b.syscr-a.syscr),(long long)(b.syscw-a.syscw),(long long)(b.majflt-a.majflt));
}

/* One symbol column, grouped: errors land in dw->errors by row group. */
static void pq_symb_free(pq_symb* b) {
    ray_free_raw((void*)b->mn); ray_free_raw((void*)b->mx); ray_free_raw((void*)b->has);
    memset(b,0,sizeof(*b));
}

/* Bounds for a column of `rows` rows: false (none, the writer reads them
 * from the dictionary) when out of memory. */
static bool pq_symb_init(pq_symb* b, int64_t rows) {
    memset(b,0,sizeof(*b));
    int64_t n = (rows + RAY_ENC_VEC - 1) / RAY_ENC_VEC;
    b->mn = ray_alloc_raw((size_t)(n+1)*sizeof(*b->mn));
    b->mx = ray_alloc_raw((size_t)(n+1)*sizeof(*b->mx));
    b->has = ray_alloc_raw((size_t)(n+1)*sizeof(*b->has));
    if (!b->mn || !b->mx || !b->has) { pq_symb_free(b); return false; }
    for (int64_t v = 0; v < n; v++) {
        atomic_init(&b->mn[v],UINT32_MAX); atomic_init(&b->mx[v],0); atomic_init(&b->has[v],0);
    }
    b->n = n;
    return true;
}

static void pq_sym_grouped(pq_direct_work* dw, ray_symgrp_t* g, ray_symimp_t* imp, int64_t c,
                           int groups, int par, int64_t budget, int64_t workers, bool trace, pq_symb* sb) {
    ray_parquet_t* r = dw->parent;
    ray_pool_t* pool = ray_pool_get();
    /* a task a cancel skipped wrote nothing the passes after it read: the
     * import answers cancel (#2210) */
    uint64_t skips = ray_pool_skips(pool);
    pq_gwork w = {.dw = dw, .c = c, .g = g, .imp = imp, .hmask = UINT64_MAX, .sb = sb};
    w.acap = budget/4/workers;
    if (w.acap < ((int64_t)4 << 20)) w.acap = (int64_t)4 << 20;
    w.counts = ray_symgrp_order(g) == RAY_SYMGRP_FREQ;
#if defined(DEBUG)
    {
        const char* e = getenv("RAY_PQ_SYM_HASH_BITS");
        if (e && *e) { long b = strtol(e,NULL,10); w.hmask = b <= 0 ? 0 : b >= 64 ? UINT64_MAX : (UINT64_C(1) << b) - 1; }
        /* or its top bits (the hash groups' and logs' own): collisions in
         * every group, not only the first */
        e = getenv("RAY_PQ_SYM_HASH_TOP");
        if (e && *e) { long b = strtol(e,NULL,10); w.hmask = b <= 0 ? 0 : b >= 64 ? UINT64_MAX : ~((UINT64_C(1) << (64 - b)) - 1); }
        e = getenv("RAY_PQ_SYM_ARENA");
        if (e && *e && strtol(e,NULL,10) > 0) w.acap = strtol(e,NULL,10);
    }
#endif
    atomic_init(&w.rows,0); atomic_init(&w.gens,0);
    w.trace = trace;
    for (int p = 0; p < PQ_GS_N; p++) for (int q = 0; q < 4; q++) atomic_init(&w.split[p][q],0);
    int64_t tasks = r->ngroups;
    pq_io_t io0 = {0}, io1 = {0}, io2 = {0}, io3 = {0};
    int64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0;
    if (trace) { io0 = pq_io_now(); t0 = ray_profile_now_ns(); }
    w.ws = (pq_gscratch*)ray_sys_alloc((size_t)workers*sizeof(pq_gscratch));   /* zero-filled */
    w.nws = w.ws ? workers : 0;
    /* the strings earlier direct passes added, into the index first */
    if (!w.ws || !ray_symgrp_adopt(g,w.hmask) || !ray_symgrp_begin(g,tasks,groups,workers)) { dw->errors[0] = ray_error("oom",NULL); goto out; }
    /* first decode */
    if (tasks > 0) {
        if (ray_pool_par_dispatch_ok(pool,tasks,2)) ray_pool_dispatch_n(pool,pq_g1_task,&w,(uint32_t)tasks);
        else pq_g1_task(&w,0,0,tasks);
    }
    for (int64_t t = 0; t < tasks; t++) if (dw->errors[t]) goto out;
    if (ray_pool_skipped(pool,skips) || ray_interrupted()) { dw->errors[0] = ray_error("cancel","parquet conversion interrupted"); goto out; }
    if (trace) { io1 = pq_io_now(); t1 = ray_profile_now_ns(); }
    /* the verdicts, group by group */
    if (pq_g_inject("p2") || !ray_symgrp_resolve(g,par)) {
        dw->errors[0] = ray_pool_skipped(pool,skips) ? ray_error("cancel","parquet conversion interrupted")
                      : ray_symimp_io_failed(imp) ? ray_error("io","parquet: symbol file growth failed")
                      : pq_g_error(dw->parent,"symbol dictionary allocation or file growth failed",-1);
        goto out;
    }
    if (trace) { io2 = pq_io_now(); t2 = ray_profile_now_ns(); }
    /* second decode, window by window: the candidates' records of a window
     * (from earlier passes and windows) in half the budget */
    int64_t store = budget/2 < ((int64_t)16 << 20) ? (int64_t)16 << 20 : budget/2;
#if defined(DEBUG)
    {
        const char* e = getenv("RAY_PQ_SYM_WINDOW");
        if (e && *e && strtol(e,NULL,10) > 0) store = strtol(e,NULL,10);
    }
#endif
    for (int64_t ta = 0; ta < tasks;) {
        int64_t tb = ray_symgrp_window(g,ta,store);
        pq_tio_t la = pq_tio_now(trace);
        if (pq_g_inject("load") || !ray_symgrp_load(g,ta,tb)) { dw->errors[ta] = pq_g_error(dw->parent,"symbol record load failed",-1); goto out; }
        pq_tio_add(&w,PQ_GS_LOAD,la,pq_tio_now(trace));
        w.ta = ta; w.tb = tb; w.redo = false;
        if (ray_pool_par_dispatch_ok(pool,tb-ta,2)) ray_pool_dispatch_n(pool,pq_g2_task,&w,(uint32_t)(tb-ta));
        else pq_g2_task(&w,0,0,tb-ta);
        for (int64_t t = ta; t < tb; t++) if (dw->errors[t]) goto out;
        if (ray_pool_skipped(pool,skips) || ray_interrupted()) { dw->errors[ta] = ray_error("cancel","parquet conversion interrupted"); goto out; }
        int64_t* redo = NULL; int64_t nredo = 0;
        pq_tio_t sa = pq_tio_now(trace);
        if (pq_g_inject("settle") || !ray_symgrp_settle(g,&redo,&nredo)) {
            dw->errors[ta] = ray_symimp_io_failed(imp) ? ray_error("io","parquet: symbol file growth failed")
                                                       : pq_g_error(dw->parent,"symbol comparison failed",-1);
            goto out;
        }
        pq_tio_add(&w,PQ_GS_SETTLE,sa,pq_tio_now(trace));
        /* the tasks whose deferred candidates did not match: their codes again */
        w.redo = true;
        for (int64_t i = 0; i < nredo && !dw->errors[redo[i]]; i++) pq_g2_task(&w,0,redo[i],redo[i]+1);
        ray_sys_free(redo);
        for (int64_t t = ta; t < tb; t++) if (dw->errors[t]) goto out;
        ray_symgrp_writeback(g,ta,tb);   /* the window's records start to disk */
        ta = tb;
    }
    /* the pass written: the header's count, and its records read at random
     * from now on (ray_symimp_sync) */
    (void)ray_symimp_sync(imp,false);
    if (trace) {
        io3 = pq_io_now(); t3 = ray_profile_now_ns();
        ray_symgrp_stats_t st;
        ray_symgrp_stats(g,&st);
        int64_t arena = 0;   /* the workers' dedupe arenas, as grown */
        for (int64_t i = 0; i < w.nws; i++) arena += w.ws[i].d.acap;
        ray_t* nm = ray_sym_str(r->schema[c].name);
        static const char* orders[] = {"rows","shards","freq","rowsflat"};
        ray_esc_fprintf(stderr,"parquet symgrp: col=%.*s order=%s groups=%d windows=%lld rows=%lld gens=%lld staged=%lld stage_mb=%.1f arena_mb=%.1f arena_kb=%lld"
                " owners=%lld again=%lld again_mb=%.1f old=%lld refs=%lld log_loaded=%lld budget_mb=%.0f store_cap_mb=%.0f store_pos=%lld store_spans=%lld store_mb=%.1f"
                " store_read_mb=%.1f store_kept=%lld deferred=%lld settle_read_mb=%.1f compares=%lld cmp_mb=%.1f collisions=%lld redo=%lld entries=%lld rec_bytes=%lld wb_bytes=%lld adopted=%lld imp_index_kb=%lld\n",
                (int)ray_str_len(nm),ray_str_ptr(nm),orders[ray_symgrp_order(g)],groups,(long long)st.windows,
                (long long)atomic_load(&w.rows),(long long)atomic_load(&w.gens),(long long)st.staged,(double)st.stage_bytes/1048576.0,(double)arena/1048576.0,(long long)(arena/1024),
                (long long)st.owners,(long long)st.again,(double)st.again_bytes/1048576.0,(long long)st.old,(long long)st.refs,(long long)st.log_loaded,
                (double)budget/1048576.0,(double)store/1048576.0,
                (long long)st.store_pos,(long long)st.store_spans,(double)st.store_bytes/1048576.0,
                (double)st.store_read/1048576.0,(long long)st.store_kept,
                (long long)st.deferred,(double)st.settle_read/1048576.0,(long long)st.compares,(double)st.cmp_bytes/1048576.0,
                (long long)st.collisions,(long long)st.redo,(long long)ray_symgrp_entries(g),
                (long long)st.rec_bytes,(long long)st.wb_bytes,(long long)st.adopted,
                (long long)(ray_symimp_index_bytes(imp)/1024));
        fprintf(stderr,"parquet symgrp io:");
        pq_io_print("decode1",io0,io1,t0,t1);
        pq_io_print("resolve",io1,io2,t1,t2);
        pq_io_print("decode2",io2,io3,t2,t3);
        fprintf(stderr,"\n");
        /* where decode2's time, faults and bytes go (the tasks' parts summed
         * over the workers; the windows' load and settle on this thread) */
        static const char* parts[PQ_GS_N] = {"verdicts","walk","finish","load","settle"};
        fprintf(stderr,"parquet symgrp split:");
        for (int p = 0; p < PQ_GS_N; p++)
            fprintf(stderr," %s=%.1fms/%lldflt/%.1fMBr/%.1fMBw",parts[p],
                    (double)atomic_load(&w.split[p][0])/1e6,(long long)atomic_load(&w.split[p][1]),
                    (double)atomic_load(&w.split[p][2])/1048576.0,(double)atomic_load(&w.split[p][3])/1048576.0);
        fprintf(stderr,"\n");
    }
out:
    for (int64_t i = 0; i < w.nws; i++) {
        pq_gscratch* s = &w.ws[i];
        pq_dedup_free(&s->d); ray_free_raw(s->dmap); ray_free_raw(s->res); ray_free_raw(s->map); ray_free_raw(s->pfx);
        ray_free_raw(s->wbuf);
        if (s->vec) ray_release(s->vec);
    }
    ray_sys_free(w.ws);
}

/* The import runs in passes, each decoding some columns' chunks from every
 * row group in parallel.  When memory is short next to the output it goes
 * column by column (a pass is one column, or a few when the file has fewer
 * row groups than the pool has workers): one column file is written at a
 * time instead of all of them at once.  Numeric and temporal columns go
 * first and are closed as soon as their pass ends; symbol columns follow in
 * passes of their own, smallest first, so the file domain only grows once
 * the other columns are done.  With memory to spare one pass takes every
 * column, and the columns close together after it, as the
 * row-group import does.  Symbol columns close with the domain, after its
 * flush. */
/* The entries of the import dictionaries of the symbol columns order[from,
 * to), each dictionary counted once (one shared, or one a column under
 * symfile 'column): the trace's seeding counts. */
static int64_t pq_imp_count(ray_col_stream_t* writers, const int64_t* order, int64_t from, int64_t to) {
    int64_t n = 0;
    for (int64_t i = from; i < to; i++) {
        ray_symimp_t* imp = ray_sym_domain_import(writers[order[i]].dom);
        bool seen = false;
        for (int64_t k = from; k < i && !seen; k++) seen = ray_sym_domain_import(writers[order[k]].dom) == imp;
        if (imp && !seen) n += ray_symimp_count(imp);
    }
    return n;
}
/* The raw payload a generation-2 column stages until its close (STR keeps
 * its own files; a chunked column stages none). */
static int64_t pq_stage_bytes(const ray_col_stream_t* s, int64_t rows) {
    if (s->gen != 2 || s->type == RAY_STR || s->ew) return 0;
    return rows*(int64_t)(s->type == RAY_SYM ? 4 : ray_elem_size(s->type));
}

static bool pq_chunked_init(pq_chunked* k, ray_col_stream_t* s) {
    memset(k,0,sizeof(*k));
    atomic_flag_clear(&k->lock);
    int64_t n = s->ew->n_chunks;
    k->s = s; k->n_chunks = n; k->esz = pq_chunked_esz(s->type);
    /* a SYM column's prefix bounds: the positions the domain holds as its
     * pass starts (its strings seeded before the passes) */
    if (s->type == RAY_SYM) ray_encw_set_sym_domain(s->ew,s->dom);
    k->part = ray_calloc_raw((size_t)(n+1)*sizeof(*k->part));
    k->ready = ray_calloc_raw((size_t)(n+1)*sizeof(*k->ready));
    k->edge = ray_calloc_raw((size_t)(n+1)*sizeof(*k->edge));
    k->filled = ray_calloc_raw((size_t)(n+1)*sizeof(*k->filled));
    if (!k->part || !k->ready || !k->edge || !k->filled) return false;
    for (int64_t c = 0; c < n; c++) {
        atomic_init(&k->ready[c],0); atomic_init(&k->edge[c],NULL); atomic_init(&k->filled[c],0);
    }
    atomic_init(&k->next,0); atomic_init(&k->err,(int)RAY_OK);
    return true;
}

/* A chunked pass column's state: an error that left parts unput or edges
 * unfilled frees them here. */
static void pq_chunked_free(pq_chunked* k) {
    for (int64_t c = 0; c < k->n_chunks; c++) {
        if (k->part && k->part[c]) { ray_encw_part_free(k->part[c]); ray_free_raw(k->part[c]); }
        if (k->edge) ray_free_raw(atomic_load(&k->edge[c]));
    }
    ray_free_raw(k->part); ray_free_raw((void*)k->ready); ray_free_raw((void*)k->edge); ray_free_raw((void*)k->filled);
    memset(k,0,sizeof(*k));
}

static ray_t* pq_write_direct(ray_parquet_t* r, ray_col_stream_t* writers) {
    int64_t chunks = r->ngroups*r->ncols;
    if (chunks > UINT32_MAX) return pq_error("too many column chunk tasks");
    int64_t* offsets = ray_calloc_raw((size_t)(r->ngroups+1)*sizeof(*offsets));
    _Atomic uint32_t* nulls = ray_calloc_raw((size_t)r->ncols*sizeof(*nulls));
    _Atomic uint32_t* locks = ray_calloc_raw((size_t)r->ncols*sizeof(*locks));
    ray_t** errors = ray_calloc_raw((size_t)(chunks+1)*sizeof(*errors));
    int64_t* lo = ray_alloc_raw((size_t)(chunks+1)*sizeof(*lo));
    int64_t* hi = ray_alloc_raw((size_t)(chunks+1)*sizeof(*hi));
    int64_t* bytes = ray_calloc_raw((size_t)r->ncols*sizeof(*bytes));
    int64_t* vocab = ray_calloc_raw((size_t)r->ncols*sizeof(*vocab));   /* pq_vocab_bounds */
    uint8_t* donly = ray_calloc_raw((size_t)r->ncols);   /* pq_vocab_bounds */
    uint8_t* pick = ray_calloc_raw((size_t)r->ncols);    /* the direct ones of a grouped import */
    uint8_t* dba = NULL;   /* [ncols] chunks name DELTA_BYTE_ARRAY */
    int64_t* enc0 = NULL;   /* debug builds: every column's row-group-0 value encoding */
    int64_t* order = ray_alloc_raw((size_t)r->ncols*sizeof(*order));
    _Atomic uint8_t* prefetched = NULL;
    pq_column* spare = NULL;   /* pq_direct_work.spare */
    int64_t nspare = 0;
    ray_symgrp_t* sgrp = NULL;   /* the grouped symbol import, or NULL */
    ray_symimp_t* simp = NULL;
    ray_t* err = NULL;
    pq_symflush_t symf = {NULL,NULL,0,false,(int)RAY_OK};
    ray_sym_domain_t** fdoms = NULL;   /* symf.doms: the symbol columns' distinct domains */
    bool grouped = false;              /* grouped symbol passes (sgrp, or one a column under symfile 'column) */
    ray_symgrp_order_t so = RAY_SYMGRP_ROWS;
    ray_thread_t sym_thread = 0;
    bool sym_running = false;
    pq_chunked* chk = NULL;   /* [ncols] the pass's chunked columns (pq_direct_work.chunked) */
    pq_cbuf* cbuf = NULL;     /* [nspare] pq_direct_work.cbuf */
    pq_symb psb = {0};   /* the grouped pass column's vector bounds (pq_symb) */
    int* wbf = NULL;     /* [ncols] the column files written back behind the passes (ray_file_writebehind_begin) */
    int64_t nwbf = 0;
    pq_shared_dict* sdicts = NULL;   /* [ngroups * ncols] the seeded pages the tasks borrow (pq_seed_direct) */
    if (!offsets || !nulls || !locks || !errors || !lo || !hi || !bytes || !vocab || !donly || !pick || !order) { err = ray_error("oom",NULL); goto done; }
    for (int64_t c = 0; c < r->ncols; c++) {
        size_t size = writers[c].type == RAY_SYM ? 4 : ray_elem_size(writers[c].type);
        if (r->rows > (INT64_MAX-32)/(int64_t)size) { err = pq_error("native column exceeds file offset range"); goto done; }
        if (fflush(writers[c].fp)) { err = pq_error("cannot flush column header"); goto done; }
        atomic_init(&nulls[c],0); atomic_init(&locks[c],0);
        if (r->schema[c].native_symbol) r->schema[c].import_domain = writers[c].dom;
    }
    for (int64_t g = 0; g < r->ngroups; g++) {
        pq_span fields[8];
        if (!pq_fields(r->groups[g],fields,8)) { err = pq_error("invalid row group"); goto done; }
        offsets[g+1] = offsets[g]+pq_get(fields[3],0);
    }
    bool ranges = pq_chunk_ranges(r,lo,hi,bytes);
    /* numeric columns in schema order, then symbol columns by size */
    int64_t nnum = 0, n = 0;
    for (int64_t c = 0; c < r->ncols; c++) if (writers[c].type != RAY_SYM) order[n++] = c;
    nnum = n;
    for (int64_t c = 0; c < r->ncols; c++) if (writers[c].type == RAY_SYM) {
        int64_t j = n++;
        for (; j > nnum && bytes[order[j-1]] > bytes[c]; j--) order[j] = order[j-1];
        order[j] = c;
    }
    ray_pool_t* pool = ray_pool_get();
    int64_t workers = pool ? (int64_t)ray_pool_total_workers(pool) : 1;
    /* The pass layout follows memory: physical RAM or the cgroup limit,
     * the page cache the output competes for (not the heap budget of -m).
     * Column by column pays off when the output does not fit it with room
     * to spare: each column is written while it is hot, and
     * only it is.  With plenty of memory one pass over every column keeps
     * all the decode work overlapped with the symbol domain's commits and
     * wins.  RAY_PQ_PASS_COLS forces columns per pass, symbol passes
     * included (r->ncols: one pass). */
    int64_t out_bytes = 0;
    for (int64_t c = 0; c < r->ncols; c++) {
        int64_t b = r->rows*(int64_t)(writers[c].type == RAY_SYM ? 4 : ray_elem_size(writers[c].type));
        out_bytes = b > INT64_MAX - out_bytes ? INT64_MAX : out_bytes + b;
    }
    int64_t ram = ray_sys_ram_limit();
    bool colwise = ram > 0 && ram / PQ_COLWISE_RATIO < out_bytes;
    /* column by column: enough tasks in a pass for the pool, so a file of
     * few row groups still takes several columns at once */
    int64_t width = !colwise ? r->ncols
                  : r->ngroups > 0 ? (2*workers + r->ngroups - 1)/r->ngroups : r->ncols;
    if (width < 1) width = 1;
    bool forced = false;
    {
        const char* e = getenv("RAY_PQ_PASS_COLS");
        if (e && *e && strtol(e,NULL,10) > 0) { width = strtol(e,NULL,10); colwise = width < r->ncols; forced = true; }
    }
    if (width > r->ncols) width = r->ncols;
    /* Generation 2 stages a column's raw payload until its close encodes
     * it: in a memory file, which no filesystem writes back, while a pass's
     * payload takes at most a quarter of memory (ray_col_stream_stage_mem),
     * in the staging file past that.  RAY_PQ_STAGE=file|mem decides for
     * every pass instead. */
    int stage = 0;   /* 'f' file, 'm' memory, 0 by size */
    {
        const char* e = getenv("RAY_PQ_STAGE");
        if (e && !strcmp(e,"file")) stage = 'f';
        else if (e && !strcmp(e,"mem")) stage = 'm';
    }
    /* A numeric or temporal generation-2 column stages nothing: its chunks
     * are encoded in the tasks that decode their rows and written in order
     * as they come (pq_chunked), the memory they wait in bounded by windows
     * of row groups.  RAY_PQ_STAGE stages them as before. */
    int64_t nchunked = 0;
    for (int64_t c = 0; c < r->ncols && !stage; c++) {
        if (writers[c].type == RAY_SYM || !ray_col_stream_chunked_ok(&writers[c])) continue;
        ray_err_t ce = ray_col_stream_chunked_begin(&writers[c],r->rows);
        if (ce != RAY_OK) { err = ray_error(ray_err_code_str(ce),"parquet: column writer"); goto done; }
        nchunked++;
    }
    bool trace = ray_env_flag("RAY_CSV_TRACE");   /* the converters' phase trace */
    spare = ray_calloc_raw((size_t)workers*sizeof(*spare));   /* best effort */
    if (spare) nspare = workers;
    if (nchunked) {
        chk = ray_calloc_raw((size_t)r->ncols*sizeof(*chk));
        cbuf = nspare ? ray_calloc_raw((size_t)nspare*sizeof(*cbuf)) : NULL;   /* best effort, as spare */
        if (!chk) { err = ray_error("oom",NULL); goto done; }
    }
    pq_task_msg emsg;   /* the failed tasks' messages, a pass at a time */
    pq_task_msg_reset(&emsg);
    pq_direct_work work = {r,writers,offsets,nulls,locks,errors,NULL,0,lo,hi,NULL,0,0,true,spare,nspare,false,&emsg,0,NULL,cbuf,trace,NULL};
    /* Starting each chunk's writeback as it is written spares one pass its
     * final sync; column by column the passes end their files anyway and
     * the extra I/O requests only slow the decode. */
    work.writeback = !colwise;
    /* Column by column, a pass's closed columns go to disk while the next
     * pass runs and, once written back, leave the page cache (a pass later),
     * which then keeps the Parquet file's pages that later passes read
     * instead of output that no pass reads again.  Best effort. */
    if (colwise) wbf = ray_alloc_raw((size_t)r->ncols*sizeof(*wbf));
#if defined(DEBUG)
    work.reverse = ray_env_flag("RAY_PQ_DIRECT_REVERSE");   /* the suite: positions not in task order */
#endif
    {
        const char* e = getenv("RAY_PQ_PREFETCH");
        work.prefetch = (e && *e) ? strtol(e,NULL,10) : 2;
        if (work.prefetch > 0 && ranges) {
            prefetched = ray_calloc_raw((size_t)chunks+1);
            if (prefetched) for (int64_t i = 0; i < chunks; i++) atomic_init(&prefetched[i],0);
            work.prefetched = prefetched;
        }
        /* what the workers keep requested ahead together stays a small
         * share of memory */
        int64_t budget = ray_heap_anon_watermark()/16/workers;
        work.ahead_bytes = budget < ((int64_t)1 << 20) ? (int64_t)1 << 20
                         : budget > ((int64_t)64 << 20) ? (int64_t)64 << 20 : budget;
    }
    /* Symbol columns: one by one, smallest first, while memory is short
     * (the domain they share grows and is probed at random, and a column
     * at a time keeps the rest of the working set small); together in one
     * pass from half the output's bytes of memory, where their decode then
     * overlaps. */
    int64_t sym_width = forced ? width : ram > 0 && ram >= out_bytes / 2 ? r->ncols - nnum : 1;
    if (sym_width < 1) sym_width = 1;
    /* The symbol columns go direct (each string probes the import
     * dictionary) unless their strings would make it too big to probe at
     * random: then grouped (table/symgrp.h), column by column.  Decided from
     * their chunks' uncompressed bytes against a quarter of memory (a chunk
     * of no size counting as unbounded: pq_chunk_ranges), and
     * then column by column: a column whose vocabulary (pq_vocab_bounds:
     * what the direct import would hold for it, at most) is a small share
     * of memory still goes direct, decoded once, smallest first while those
     * columns' vocabularies stay within a sixteenth together.  The direct
     * columns go first (the dictionary's index serves only them), the
     * grouped ones after them, which take the direct ones' strings into
     * their own index (ray_symgrp_adopt).  Only a column whose chunks are
     * a dictionary page and ids (the encoding stats say so) goes direct so,
     * its dictionaries interned in row-group order before the passes
     * (pq_seed_dicts): its positions do not depend on the workers, as the
     * grouped ones' do not.  The import direct throughout (its text within a
     * quarter of memory, or RAY_PQ_SYM_MODE=direct) seeds every symbol
     * column's dictionary pages so (pq_seed_direct), lending them to the
     * passes: the positions of a file of dictionary chunks are the
     * one-worker import's at any worker count.
     * RAY_PQ_SYM_MODE=direct|grouped decides for every column instead, and
     * RAY_PQ_SYM_ORDER (rows|shards|freq|rowsflat) and RAY_PQ_SYM_GROUPS set
     * the grouped import's order of new positions and hash groups.  Debug
     * builds: RAY_PQ_SYM_RAM sets the memory these decisions assume, and
     * RAY_PQ_DIRECT_REVERSE runs the direct passes' row groups last to first. */
    pq_sym_mode mode = PQ_SYM_AUTO;
    {
        const char* e = getenv("RAY_PQ_SYM_MODE");
        if (e && !strcmp(e,"direct")) mode = PQ_SYM_DIRECT;
        else if (e && !strcmp(e,"grouped")) mode = PQ_SYM_GROUPED;
    }
    int64_t sram = ram;
#if defined(DEBUG)
    {
        const char* e = getenv("RAY_PQ_SYM_RAM");
        if (e && *e && strtoll(e,NULL,10) > 0) sram = strtoll(e,NULL,10);
    }
#endif
    simp = nnum < r->ncols ? ray_sym_domain_import(writers[order[nnum]].dom) : NULL;
    /* DELTA_BYTE_ARRAY columns go grouped: prefix expansion breaks the direct
     * import's metadata-derived vocabulary bound, and the grouped import's
     * own arena bounds the reconstruction.  A DICTIONARY-only column beside
     * them keeps the direct path, its bound permitting: its dictionary pages
     * are seeded, so its positions do not depend on worker order.  PLAIN
     * columns go grouped because they have no dictionary to seed. */
    bool force_grouped = false;
    dba = ray_calloc_raw((size_t)r->ncols);
#if defined(DEBUG)
    if (simp && dba) enc0 = ray_calloc_raw((size_t)r->ncols*sizeof(*enc0));
#endif
    if (simp && dba) {
        pq_chunk_names(r,order,nnum,r->ncols,7,dba,enc0);
        for (int64_t i = nnum; i < r->ncols; i++) if (dba[order[i]]) force_grouped = true;
    }
    if (simp && !dba) { err = ray_error("oom",NULL); goto done; }
    int64_t nd = r->ncols;   /* order[nnum, nd): direct symbol columns, [nd, ncols): grouped */
    bool bounded = false;    /* vocab[] filled (pq_vocab_bounds) */
    bool seed = false;       /* direct columns of a grouped import: pq_seed_dicts */
    if (force_grouped) {
        mode = PQ_SYM_GROUPED;
        pq_vocab_bounds(r,order,nnum,r->ncols,vocab,donly); bounded = true;
        /* the direct ones among the columns NOT forced grouped: dictionary
         * pages and ids only, so their seeding keeps their positions the
         * workers'.  Unknown memory (sram <= 0) takes every such column, as
         * the AUTO decision goes direct for everything then. */
        int64_t sum = 0, ndirect = 0;
        for (;;) {
            int64_t best = -1;
            for (int64_t i = nnum; i < r->ncols; i++) {
                int64_t c = order[i];
                if (dba[c] || pick[c] || !donly[c]) continue;
                if (best < 0 || vocab[c] < vocab[best]) best = c;
            }
            if (best < 0) break;
            if (sram > 0 && (vocab[best] > sram / 64 || vocab[best] > sram / 16 - sum)) break;
            sum += vocab[best]; pick[best] = 1; ndirect++;
        }
        seed = ndirect > 0;
        /* direct first, each part by size as before (a stable split) */
        int64_t at = nnum;
        for (int64_t i = nnum; i < r->ncols; i++) {
            int64_t c = order[i];
            if (!pick[c]) continue;
            for (int64_t j = i; j > at; j--) order[j] = order[j-1];
            order[at++] = c;
        }
        nd = at;
    } else if (mode == PQ_SYM_AUTO && simp) {
        int64_t text = 0;
        for (int64_t i = nnum; i < r->ncols; i++) text = bytes[order[i]] > INT64_MAX - text ? INT64_MAX : text + bytes[order[i]];
        mode = sram > 0 && text > sram / 4 ? PQ_SYM_GROUPED : PQ_SYM_DIRECT;
        if (mode == PQ_SYM_GROUPED) { pq_vocab_bounds(r,order,nnum,r->ncols,vocab,donly); bounded = true; }
        if (mode == PQ_SYM_GROUPED) {
            /* the direct ones (only columns whose chunks are dictionaries and
             * ids: their dictionaries seeded in row-group order make their
             * positions the workers' no matter), marked in pick[] (the
             * bounds are never negative, saturating at INT64_MAX) */
            int64_t sum = 0, ndirect = 0;
            for (;;) {
                int64_t best = -1;
                for (int64_t i = nnum; i < r->ncols; i++) {
                    int64_t c = order[i];
                    if (!pick[c] && donly[c] && (best < 0 || vocab[c] < vocab[best])) best = c;
                }
                if (best < 0 || vocab[best] > sram / 64 || vocab[best] > sram / 16 - sum) break;
                sum += vocab[best]; pick[best] = 1; ndirect++;
            }
            seed = ndirect > 0;
            if (ndirect == r->ncols - nnum) mode = PQ_SYM_DIRECT;
            else {
                /* direct first, each part by size as before (a stable split) */
                int64_t at = nnum;
                for (int64_t i = nnum; i < r->ncols; i++) {
                    int64_t c = order[i];
                    if (!pick[c]) continue;
                    for (int64_t j = i; j > at; j--) order[j] = order[j-1];
                    order[at++] = c;
                }
                nd = at;
            }
        }
    }
    if (mode == PQ_SYM_GROUPED && simp) {
        const char* e = getenv("RAY_PQ_SYM_ORDER");
        if (e && !strcmp(e,"shards")) so = RAY_SYMGRP_SHARDS;
        else if (e && !strcmp(e,"freq")) so = RAY_SYMGRP_FREQ;
        else if (e && !strcmp(e,"rowsflat")) so = RAY_SYMGRP_ROWS_FLAT;
        /* symfile 'column: every grouped column has a dictionary of its
         * own, and its pass a grouped import over it (made by the pass) */
        if (!r->symcol) {
            sgrp = ray_symgrp_new(simp,so);
            if (!sgrp) { err = ray_error("oom",NULL); goto done; }
        }
        grouped = true;
        if (nd == r->ncols) nd = nnum;   /* forced: every symbol column grouped */
    } else nd = r->ncols;
    /* the columns' trace lines before the seeding, which may fail */
    if (trace && simp && !bounded) pq_vocab_bounds(r,order,nnum,r->ncols,vocab,donly);   /* for the trace */
    if (trace && simp)
        for (int64_t i = nnum; i < r->ncols; i++) {
            ray_t* nm = ray_sym_str(r->schema[order[i]].name);
            ray_esc_fprintf(stderr,"parquet symcol: col=%.*s text_mb=%.3f text_bytes=%lld vocab_mb=%.3f vocab_bytes=%lld dict_only=%d mode=%s\n",
                    (int)ray_str_len(nm),ray_str_ptr(nm),(double)bytes[order[i]]/1048576.0,(long long)bytes[order[i]],
                    (double)vocab[order[i]]/1048576.0,(long long)vocab[order[i]],(int)donly[order[i]],i < nd ? "direct" : "grouped");
        }
#if defined(DEBUG)
    if (simp) {
        for (int64_t i = 0; i < r->ncols && i < PQ_MAX_COLS; i++) {
            g_imp_probe[i].mode = (int64_t)mode;
            g_imp_probe[i].encoding = enc0 ? enc0[i] : -1;
            g_imp_probe[i].grouped = -1;
        }
        /* a symbol column reports the path it took, which a forced-grouped
         * import can differ on from column to column */
        for (int64_t i = nnum; i < r->ncols; i++)
            if (order[i] < PQ_MAX_COLS) {
                g_imp_probe[order[i]].grouped = i < nd ? 0 : 1;
                g_imp_probe[order[i]].mode = i < nd ? PQ_SYM_DIRECT : PQ_SYM_GROUPED;
            }
        atomic_store_explicit(&g_imp_probe_n,r->ncols,memory_order_relaxed);
    } else atomic_store_explicit(&g_imp_probe_n,0,memory_order_relaxed);
#endif
    int64_t seeded = -1, seed0 = 0;   /* the trace's: the dictionary's count after the seeding, and before */
    /* The direct import: every symbol column's dictionary pages seeded so
     * (pq_seed_direct), and kept for the passes to borrow. */
    bool seed_direct = !grouped && nnum < r->ncols;
    if (seed || seed_direct) {
        int64_t ts = trace ? ray_profile_now_ns() : 0, entries = 0;
        int64_t bad_col;
        seed0 = pq_imp_count(writers,order,nnum,r->ncols);
        const char* se = seed_direct ? pq_seed_direct(r,order,nnum,nd,&entries,&bad_col,&sdicts)
                                     : pq_seed_dicts(r,order,nnum,nd,&entries,&bad_col);
        if (se) {
            /* "scan interrupted": a cancel, by a request or by the pool's
             * flag alone (#2210) */
            err = ray_interrupted() || !strcmp(se,"scan interrupted") ? ray_error("cancel","parquet conversion interrupted")
                                                                      : pq_col_error(r,se,bad_col);
            goto done;
        }
        work.dicts = sdicts;
        seeded = pq_imp_count(writers,order,nnum,r->ncols);
        if (trace) fprintf(stderr,"parquet symseed: cols=%lld groups=%lld entries=%lld ms=%.1f\n",(long long)(nd-nnum),
                           (long long)r->ngroups,(long long)entries,(double)(ray_profile_now_ns()-ts)/1e6);
        /* The seeded columns' positions are the dictionary's before their
         * pass: their chunks are encoded in the tasks and written in order
         * as the numeric ones are (pq_chunked), nothing staged. */
        for (int64_t i = nnum; !stage && i < nd; i++) {
            int64_t c = order[i];
            if (!pick[c] || !ray_col_stream_chunked_ok(&writers[c])) continue;
            ray_err_t ce = ray_col_stream_chunked_begin(&writers[c],r->rows);
            if (ce != RAY_OK) { err = ray_error(ray_err_code_str(ce),"parquet: column writer"); goto done; }
            nchunked++;
        }
        if (nchunked && !chk) {
            chk = ray_calloc_raw((size_t)r->ncols*sizeof(*chk));
            cbuf = nspare ? ray_calloc_raw((size_t)nspare*sizeof(*cbuf)) : NULL;   /* best effort, as spare */
            if (!chk) { err = ray_error("oom",NULL); goto done; }
            work.cbuf = cbuf;
        }
    }
    if (!grouped && nnum < r->ncols && writers[order[nnum]].dom) {
        symf.dom = writers[order[nnum]].dom;
        fdoms = ray_alloc_raw((size_t)(r->ncols-nnum)*sizeof(*fdoms));
        if (!fdoms) { err = ray_error("oom",NULL); goto done; }
        for (int64_t i = nnum; i < r->ncols; i++) {
            ray_sym_domain_t* d = writers[order[i]].dom;
            bool seen = false;
            for (int64_t k = 0; k < symf.ndoms && !seen; k++) seen = fdoms[k] == d;
            if (d && !seen) fdoms[symf.ndoms++] = d;
        }
        symf.doms = fdoms;
        if (ray_thread_create(&sym_thread,pq_symflush_fn,&symf) == RAY_OK) sym_running = true;
    }
    ray_symimp_stats_t ist;   /* the import dictionary's counts, per pass */
    if (trace && symf.dom) ray_sym_domain_import_stats(symf.dom,&ist);
    bool all = !colwise && !grouped;
    for (int64_t p = 0; p < r->ncols && !err; p += work.npass) {
        int64_t wd = all ? r->ncols : p < nnum ? width : p < nd ? sym_width : 1;
        int64_t lim = all ? r->ncols : p < nnum ? nnum : p < nd ? nd : r->ncols;
        work.pass = order + p;
        work.npass = lim - p < wd ? lim - p : wd;
        int64_t tasks = r->ngroups*work.npass;
        int64_t t0 = trace ? ray_profile_now_ns() : 0, t1 = 0;
        int64_t raw = 0, in_mem = 0, held = 0;   /* the pass's staged payload (saturating); in memory: columns, bytes */
        ray_t* cerr = NULL;   /* the chunked columns' error, after the tasks' */
        int64_t pchk = 0;     /* the trace's: chunked columns in the pass */
        for (int64_t i = 0; i < work.npass; i++) if (writers[work.pass[i]].ew) pchk++;
        for (int64_t i = 0; i < work.npass; i++) {
            int64_t b = pq_stage_bytes(&writers[work.pass[i]],r->rows);
            raw = b > INT64_MAX - raw ? INT64_MAX : raw + b;
        }
        /* A memory file's pages are not reclaimed as the page cache's are
         * (only swapped, where there is swap): the payload also fits under
         * the heap's watermark beside what is committed when the pass
         * starts, and a grouped pass's budget below leaves it out.  That is
         * the admission, not a reservation: the heap's own spill threshold
         * does not see these bytes, so a direct pass's later allocations
         * (its symbol dictionary) can still take the room the watermark
         * keeps for the page cache, until the pass's closes free them. */
        int64_t swm = ray_heap_anon_watermark();
        if (stage == 'm' || (stage != 'f' && ram > 0 && raw <= ram / 4 &&
                             swm > 0 && raw <= swm - ray_heap_anon_committed()))
            for (int64_t i = 0; i < work.npass; i++)
                if (ray_col_stream_stage_mem(&writers[work.pass[i]])) {
                    in_mem++;
                    held += pq_stage_bytes(&writers[work.pass[i]],r->rows);
                }
        ray_symgrp_t* pg = sgrp;   /* the pass's grouped import */
        ray_symimp_t* pimp = simp;
        if (grouped && p >= nd && r->symcol) {
            /* symfile 'column: the column's own dictionary; one that has
             * none (its file made without one) goes direct */
            pimp = ray_sym_domain_import(writers[work.pass[0]].dom);
            pg = pimp ? ray_symgrp_new(pimp,so) : NULL;
            if (pimp && !pg) { err = ray_error("oom",NULL); break; }
        }
        if (pg && p >= nd) {
            /* memory for the pass: what is left under the anon watermark */
            int64_t wm = ray_heap_anon_watermark();
            int64_t budget = wm > 0 ? wm - ray_heap_anon_committed() - held : (int64_t)1 << 30;
            if (budget < ((int64_t)64 << 20)) budget = (int64_t)64 << 20;
            /* hash groups: a group's index table (~24 B an entry, the
             * column's rows bounding its new strings) within a quarter.  The
             * budget is the memory free when the pass starts, so the groups
             * are too: under RAY_PQ_SYM_ORDER=shards, which numbers the new
             * strings group by group, the positions depend on it (the
             * default order does not) */
            int groups = 1, par = 1;
            const char* e = getenv("RAY_PQ_SYM_GROUPS");
            if (e && *e && strtol(e,NULL,10) > 0) groups = (int)strtol(e,NULL,10);
            else {
                int64_t need = (ray_symgrp_entries(pg) + r->rows) * 24;
                while (groups < RAY_SYMGRP_MAX && need / groups > budget / 4) groups *= 2;
                /* The rows orders resolve their groups side by side
                 * (ray_symgrp_resolve): more of them, so the workers share
                 * them, as many at once as the quarter held one before. */
                if (so == RAY_SYMGRP_ROWS || so == RAY_SYMGRP_ROWS_FLAT) {
                    int mem = groups;
                    while (groups < RAY_SYMGRP_MAX && groups < 4 * workers) groups *= 2;
                    par = groups / mem;
                }
            }
            /* the column's prefix bounds from the strings the second decode
             * walks; RAY_PQ_SYM_BOUNDS=dict leaves them to its writer, which
             * reads each code's string from the dictionary */
            ray_col_stream_t* sw = &writers[work.pass[0]];
            const char* be = getenv("RAY_PQ_SYM_BOUNDS");
            bool bounds = sw->gen == 2 && !(be && !strcmp(be,"dict")) && pq_symb_init(&psb,r->rows);
            pq_sym_grouped(&work,pg,pimp,work.pass[0],groups,par,budget,workers,trace,bounds ? &psb : NULL);
            if (bounds) {
                sw->sym_bmn = (const uint32_t*)psb.mn; sw->sym_bmx = (const uint32_t*)psb.mx;
                sw->sym_bhas = (const uint8_t*)psb.has;
            }
        } else if (tasks > 0) {
            /* the pass's chunked columns, trained before their row groups go */
            int64_t nchk = 0, per = 0, gmax = 0;
            for (int64_t g = 0; g < r->ngroups; g++) if (offsets[g+1]-offsets[g] > gmax) gmax = offsets[g+1]-offsets[g];
            for (int64_t i = 0; chk && i < work.npass && !cerr; i++) {
                if (!writers[work.pass[i]].ew) { memset(&chk[i],0,sizeof(chk[i])); continue; }
                if (!pq_chunked_init(&chk[i],&writers[work.pass[i]])) { cerr = ray_error("oom",NULL); break; }
                nchk++; per += gmax*(int64_t)chk[i].esz;
            }
            if (nchk) {
                work.chunked = chk;
                if (!cerr) {
                    if (ray_pool_par_dispatch_ok(pool,work.npass,2)) ray_pool_dispatch_n(pool,pq_chunked_train,&work,(uint32_t)work.npass);
                    else pq_chunked_train(&work,0,0,work.npass);
                }
            }
            /* Windows of row groups: a window's rows (its parts before they
             * are put, its decode buffers) within a quarter of the memory
             * free under the heap's watermark; one window where it holds
             * them all, as every pass without a chunked column. */
            int64_t wg = r->ngroups;
            if (nchk && per > 0) {
                int64_t wm = ray_heap_anon_watermark();
                int64_t budget = wm > 0 ? (wm - ray_heap_anon_committed()) / 4 : INT64_MAX;
                if (budget < ((int64_t)64 << 20)) budget = (int64_t)64 << 20;
                wg = budget / per;
#if defined(DEBUG)
                const char* e = getenv("RAY_PQ_CHUNK_WINDOW");   /* the suite: row groups a window */
                if (e && *e && strtoll(e,NULL,10) > 0) wg = strtoll(e,NULL,10);
#endif
                if (wg < 1) wg = 1;
                if (wg > r->ngroups) wg = r->ngroups;
            }
            bool failed = cerr != NULL;
            for (int64_t t = 0; nchk && t < work.npass; t++) failed |= errors[t] != NULL;   /* the trainings' */
            for (int64_t g0 = 0; g0 < r->ngroups && !failed; g0 += wg) {
                int64_t ng = r->ngroups - g0 < wg ? r->ngroups - g0 : wg, nt = ng*work.npass;
                work.task0 = g0*work.npass;
                if (ray_pool_par_dispatch_ok(pool,nt,2)) ray_pool_dispatch_n(pool,pq_write_direct_group,&work,(uint32_t)nt);
                else pq_write_direct_group(&work,0,0,nt);
                for (int64_t i = 0; nchk && i < work.npass; i++) if (chk[i].s) pq_chunked_flush(&chk[i]);
                for (int64_t t = work.task0; t < work.task0 + nt; t++) failed |= errors[t] != NULL;
                if (ray_interrupted()) break;
            }
            for (int64_t i = 0; chk && i < work.npass; i++) {
                pq_chunked* k = &chk[i];
                if (!k->s) continue;
                int ke = atomic_load(&k->err);
                if (!cerr && ke != RAY_OK) cerr = ray_error(ray_err_code_str((ray_err_t)ke),"parquet: column chunk write failed");
                else if (!cerr && !failed && !ray_interrupted() && atomic_load(&k->next) != k->n_chunks)
                    cerr = pq_error("column chunks left unwritten");
                pq_chunked_free(k);
            }
            work.chunked = NULL; work.task0 = 0;
        }
        if (pg && pg != sgrp) ray_symgrp_free(pg);   /* a column's own (symfile 'column) */
        /* errors[0] even with no tasks: a grouped pass over a file of no row
         * groups still runs its steps, and reports there */
        for (int64_t t = 0; t < (tasks > 0 ? tasks : 1); t++) if (errors[t]) {
            if (!err) err = pq_task_msg_raise(&emsg,t,errors[t]); else ray_error_free(errors[t]);
            errors[t] = NULL;
        }
        if (cerr) { if (!err) err = cerr; else ray_error_free(cerr); cerr = NULL; }
        pq_task_msg_reset(&emsg);
        if (!err && ray_interrupted()) err = ray_error("cancel","parquet conversion interrupted");
        if (!err && atomic_load_explicit(&symf.err,memory_order_acquire) != RAY_OK)
            err = ray_error(ray_err_code_str((ray_err_t)atomic_load(&symf.err)),"parquet: cannot flush symbol file");
        if (err) break;
        /* a seeded column's strings the seeding did not see (stats that
         * leave out a PLAIN page): their positions are the workers' */
        if (trace && seeded >= 0 && p < nd && p + work.npass >= nd)
            fprintf(stderr,"parquet symdirect: cols=%lld seeded=%lld seed_miss=%lld\n",(long long)(nd-nnum),
                    (long long)(seeded-seed0),(long long)(pq_imp_count(writers,order,nnum,r->ncols)-seeded));
        if (trace) t1 = ray_profile_now_ns();
        for (int64_t i = 0; i < work.npass; i++) {
            int64_t c = work.pass[i];
            writers[c].rows = r->rows;
            writers[c].had_nulls = atomic_load_explicit(&nulls[c],memory_order_relaxed) != 0;
            /* A generation-0 symbol column's raw file is its column file,
             * whose header takes the domain's final count at the end.  A
             * generation-2 one is encoded now, its staged payload dropped
             * with it: the count it saves, the domain's now, covers every
             * position it holds (later passes only append positions), and
             * the staging directory is published after the symbol files
             * all the same. */
            if (all || (writers[c].type == RAY_SYM && writers[c].gen != 2)) continue;
            ray_err_t e = ray_col_stream_close(&writers[c],false);
            writers[c].sym_bmn = writers[c].sym_bmx = NULL; writers[c].sym_bhas = NULL;
            if (e != RAY_OK) { err = ray_error(ray_err_code_str(e),"parquet: column close failed"); break; }
        }
        pq_symb_free(&psb);
        if (wbf && !err) {
            int64_t earlier = nwbf;
            for (int64_t i = 0; i < work.npass; i++) {
                const ray_col_stream_t* w = &writers[work.pass[i]];
                if (w->type == RAY_SYM && w->gen != 2) continue;   /* not closed yet (its header at the end) */
                int fd = ray_file_writebehind_begin(w->path);
                if (fd >= 0) wbf[nwbf++] = fd;
            }
            for (int64_t i = 0; i < earlier; i++) ray_file_writebehind_end(wbf[i]);
            memmove(wbf,wbf+earlier,(size_t)(nwbf-earlier)*sizeof(*wbf));
            nwbf -= earlier;
        }
        /* the workers' page and dictionary buffers grown past PQ_SPARE_MAX
         * for this pass's columns go with the pass */
        for (int64_t i = 0; i < nspare; i++) {
            if (spare[i].page_cap > PQ_SPARE_MAX) { ray_free_raw(spare[i].page); spare[i].page = NULL; spare[i].page_cap = 0; }
            if (spare[i].dict_cap > PQ_SPARE_MAX) { ray_free_raw(spare[i].dict); spare[i].dict = NULL; spare[i].dict_cap = 0; }
        }
        if (trace && !err) {
            ray_t* nm = ray_sym_str(r->schema[work.pass[0]].name);
            ray_esc_fprintf(stderr,"parquet pass: first=%.*s cols=%lld %s decode=%.1fms close=%.1fms mem_staged=%lld chunked=%lld\n",
                    (int)ray_str_len(nm),ray_str_ptr(nm),(long long)work.npass,
                    writers[work.pass[0]].type == RAY_SYM ? "sym" : "num",
                    (double)(t1-t0)/1e6,(double)(ray_profile_now_ns()-t1)/1e6,(long long)in_mem,(long long)pchk);
            if (symf.dom && ray_sym_domain_import_stats(symf.dom,&ist) && ist.strings)
                fprintf(stderr,"parquet symimp: strings=%lld dedup=%lld probes=%lld hits=%lld added=%lld"
                        " slots=%lld false_tags=%lld grows=%lld grow_mb=%.1f"
                        " entries=%lld rec_mb=%.1f tab_mb=%.1f offc_mb=%.1f map_mb=%.1f\n",
                        (long long)ist.strings,(long long)ist.dedup,(long long)ist.probes,
                        (long long)ist.hits,(long long)ist.added,(long long)ist.slots,
                        (long long)ist.false_tags,(long long)ist.grows,(double)ist.grow_bytes/1048576.0,
                        (long long)ist.count,(double)ist.rec_bytes/1048576.0,
                        (double)ist.tab_bytes/1048576.0,(double)ist.off_bytes/1048576.0,
                        (double)ist.map_bytes/1048576.0);
        }
    }
    /* One pass: the columns finish side by side while the symbol file
     * appender is still writing (its writeback can wait on the column
     * data's); a symbol column's header takes the domain's final count,
     * which no longer changes.  The column-by-column passes have closed
     * theirs already.  No hash index is built: converters persist no
     * auto-built hash (index policy), a column keeps its chunk zone. */
    if (all && !err) {
        int64_t tc = trace ? ray_profile_now_ns() : 0;
        ray_err_t e = ray_col_stream_close_all(writers,r->ncols,false,NULL);
        if (e != RAY_OK) err = ray_error(ray_err_code_str(e),"parquet: column close failed");
        if (trace) fprintf(stderr,"parquet phase: close=%.1fms\n",(double)(ray_profile_now_ns()-tc)/1e6);
    }
    if (sym_running) {
        atomic_store_explicit(&symf.stop,true,memory_order_release);
        ray_thread_join(sym_thread);
        if (!err && atomic_load(&symf.err) != RAY_OK)
            err = ray_error(ray_err_code_str((ray_err_t)atomic_load(&symf.err)),"parquet: cannot flush symbol file");
    }
done:
    for (int64_t i = 0; i < nwbf; i++) ray_file_writebehind_end(wbf[i]);
    ray_free_raw(wbf);
    for (int64_t c = 0; c < r->ncols; c++) r->schema[c].import_domain = NULL;
    ray_free_raw(offsets); ray_free_raw(nulls); ray_free_raw(locks); ray_free_raw(errors);
    ray_free_raw(lo); ray_free_raw(hi); ray_free_raw(bytes); ray_free_raw(vocab); ray_free_raw(donly); ray_free_raw(pick); ray_free_raw(order); ray_free_raw(dba); ray_free_raw(enc0);
    if (prefetched) ray_free_raw((void*)prefetched);
    for (int64_t i = 0; i < nspare; i++) {
        ray_free_raw(spare[i].page); ray_free_raw(spare[i].dict); ray_free_raw(spare[i].symbols);
    }
    ray_free_raw(spare);
    for (int64_t i = 0; cbuf && i < nspare; i++) ray_free_raw(cbuf[i].p);
    ray_free_raw(cbuf);
    ray_free_raw(chk);
    ray_free_raw(fdoms);
    ray_symgrp_free(sgrp);
    for (int64_t i = 0; sdicts && i < r->ngroups*r->ncols; i++) pq_dicts_free_one(&sdicts[i]);
    ray_free_raw(sdicts);
    for (int64_t c = 0; c < r->ncols; c++) { writers[c].sym_bmn = writers[c].sym_bmx = NULL; writers[c].sym_bhas = NULL; }
    pq_symb_free(&psb);
    return err;
}
static void pq_release_doms(ray_sym_domain_t** doms, int64_t n) {
    if (!doms) return;
    for (int64_t c = 0; c < n; c++) if (doms[c]) ray_sym_domain_release(doms[c]);
    ray_free_raw(doms);
}
ray_t* ray_parquet_splayed_typed(const char* path, const char* dir, ray_t* types) {
#ifdef RAY_FUZZING
    return ray_error("restricted","Parquet imports disabled under fuzzing");
#endif
    char dest[1024];
    if (!pq_dest(dir,dest,sizeof(dest))) return pq_error("invalid or too long destination path");
    dir = dest;
    ray_parquet_t* r = NULL; ray_t* err = ray_parquet_open(path,NULL,PQ_BATCH,&r);
    if (err) return err;
    char staging[1100], spool[1200], leaf[1500], file[1700];
    ray_col_stream_t* writers = NULL; int64_t opened = 0, parts = 0;
    ray_err_t e = RAY_OK; ray_sym_domain_t* domain = NULL;
    ray_sym_domain_t** cdoms = NULL;   /* symfile 'column: column c's own domain, or NULL */
    int64_t* sbound = NULL;            /* each symbol column's bound on its symbol file's bytes */
    bool staged = false;   /* this import made `staging` */
    int64_t wb_errs = ray_file_writeback_errors();   /* the write-behinds' failures before */
    err = pq_import_types(r,types);
    if (err) goto done;
    /* a symbol file per column unless 'shared is asked: a scan of one
     * column reads that column's strings, not every column's */
    if (!r->symfile) r->symcol = true;
    err = pq_stage(r,dir,staging,sizeof(staging),false);
    if (err) goto done;
    staged = true;
    writers = ray_calloc_raw((size_t)r->ncols*sizeof(*writers));
    if (!writers) { err = ray_error("oom",NULL); goto done; }
    if (r->symcol) {
        cdoms = ray_calloc_raw((size_t)(r->ncols > 0 ? r->ncols : 1)*sizeof(*cdoms));
        if (!cdoms) { err = ray_error("oom",NULL); goto done; }
    }
    /* The direct import (no STR column) builds the symbol file with the
     * import dictionary: strings go straight into the mapped file. */
    bool str_cols = false;
    for (int64_t k = 0; k < r->ncols; k++)
        if (!r->schema[k].native_symbol && r->schema[k].type == RAY_STR) str_cols = true;
    /* each symbol file's bound on its bytes, for its mapping: the column's,
     * or under 'shared the sum of every symbol column's (0: none) */
    sbound = str_cols ? NULL : ray_calloc_raw((size_t)(r->ncols > 0 ? r->ncols : 1)*sizeof(*sbound));
    int64_t sall = 0;
    if (sbound) {
        pq_symfile_bounds(r,sbound);
        for (int64_t c = 0; c < r->ncols && sall >= 0; c++)
            if (r->schema[c].native_symbol) sall = sbound[c] < 0 ? -1 : pq_sat_add(sall,sbound[c]);
    }
    for (int64_t c = 0; c < r->ncols; c++) if (r->schema[c].native_symbol && (cdoms || !domain)) {
        /* shared: one symbol file, `.sym`; symfile 'column: each symbol
         * column's own, `.<col>.sym` (ray_splay_col_sym_path) */
        ray_t* nm = ray_sym_str(r->schema[c].name);
        if (!cdoms) snprintf(file,sizeof(file),"%s/.sym",staging);
        else if (!nm || !ray_splay_col_sym_path(file,sizeof(file),staging,ray_str_ptr(nm),ray_str_len(nm))) {
            err = pq_error("symbol file path is too long"); goto done;
        }
        int64_t sb = !sbound ? 0 : cdoms ? sbound[c] : sall;
        if (sb < 0) sb = 0;
        if (sbound && ray_env_flag("RAY_CSV_TRACE"))
            ray_esc_fprintf(stderr,"parquet symfile: col=%.*s bound=%lld\n",cdoms && nm ? (int)ray_str_len(nm) : 4,
                            cdoms && nm ? ray_str_ptr(nm) : ".sym",(long long)sb);
        ray_sym_domain_t* d = str_cols ? NULL : ray_sym_domain_create_import(file,sb);
        if (!d) d = ray_sym_domain_open_or_create(file);
        if (!d) { err = ray_error("oom",NULL); goto done; }
        if (cdoms) cdoms[c] = d; else domain = d;
        if (ray_sym_domain_intern(d,"",0) != 0) { err = pq_error("cannot initialize native symbol domain"); goto done; }
    }
    for (int64_t c = 0; c < r->ncols; c++) {
        opened++;
        int8_t wt = r->schema[c].native_symbol ? RAY_SYM : (int8_t)r->schema[c].type;
        /* the destination must not exist: nothing to inherit from */
        ray_t* nm = ray_sym_str(r->schema[c].name);
        uint8_t gen = 0;
        e = nm ? ray_col_resolve_gen_type_err((ray_compress_t)r->compress,wt,NULL,
                                              ray_str_ptr(nm),ray_str_len(nm),&gen) : RAY_ERR_CORRUPT;
        if (e == RAY_OK) e = ray_col_stream_open(&writers[c],staging,r->schema[c].name,wt,
                                                 cdoms && cdoms[c] ? cdoms[c] : domain,gen);
        if (e != RAY_OK) goto io_fail;
    }
    for (int64_t c = 0; c < r->ncols; c++) {
        e = ray_col_stream_index_begin(&writers[c],0);
        if (e != RAY_OK) goto io_fail;
    }
    bool direct = true;
    for (int64_t c = 0; c < r->ncols; c++) if (writers[c].type == RAY_STR) direct = false;
    bool trace = ray_env_flag("RAY_CSV_TRACE");
    int64_t tp = trace ? ray_profile_now_ns() : 0;
    if (direct) {
        err = pq_write_direct(r,writers);
        if (err) goto done;
        goto finish_columns;
    }
    /* Parallel decode spools bounded native batches to disk. Their ordered
     * merge never retains an entire row group or the full input in RAM. */
    snprintf(spool,sizeof(spool),"%s/.groups",staging);
    e = ray_mkdir(spool); if (e != RAY_OK) goto io_fail;
    err = pq_write_groups(r,spool,"batch",false,0,&parts);
    if (err) goto done;
    for (int64_t part = 0; part < parts; part++) {
        if (ray_interrupted()) { e = RAY_ERR_CANCEL; goto io_fail; }
        snprintf(leaf,sizeof(leaf),"%s/%lld/batch",spool,(long long)part);
        ray_t* batch = ray_read_splayed(leaf,NULL);
        if (!batch || RAY_IS_ERR(batch)) { err = batch ? batch : ray_error("oom",NULL); goto done; }
        for (int64_t c = 0; c < r->ncols; c++) {
            ray_t* bcol = ray_table_col_idx(batch,c);
            if (bcol && RAY_IS_ERR(bcol)) { e = ray_err_from_obj(bcol); ray_error_free(bcol); break; }
            e = ray_col_stream_append(&writers[c],bcol);
            if (e != RAY_OK) break;
        }
        ray_release(batch);
        if (e != RAY_OK) goto io_fail;
        /* Remove only files created by this import, after their mappings close. */
        for (int64_t c = 0; c <= r->ncols; c++) {
            const char* name = c == r->ncols ? ".d" : ray_str_ptr(ray_sym_str(r->schema[c].name));
            snprintf(file,sizeof(file),"%s/%s",leaf,name);
            if (remove(file)) { e = RAY_ERR_IO; goto io_fail; }
        }
        if (!pq_remove_dir(leaf)) { e = RAY_ERR_IO; goto io_fail; }
        snprintf(leaf,sizeof(leaf),"%s/%lld",spool,(long long)part);
        if (!pq_remove_dir(leaf)) { e = RAY_ERR_IO; goto io_fail; }
    }
    if (!pq_remove_dir(spool)) { e = RAY_ERR_IO; goto io_fail; }
finish_columns:
    if (trace) { fprintf(stderr,"parquet phase: passes=%.1fms\n",(double)(ray_profile_now_ns()-tp)/1e6); tp = ray_profile_now_ns(); }
    /* the direct import appended the symbols as they came: this writes
     * what is left and syncs the file */
    if (domain) { e = ray_sym_domain_flush_append(domain,true); if (e != RAY_OK) goto io_fail; }
    for (int64_t c = 0; cdoms && c < r->ncols; c++)
        if (cdoms[c]) { e = ray_sym_domain_flush_append(cdoms[c],true); if (e != RAY_OK) goto io_fail; }
    if (trace) { fprintf(stderr,"parquet phase: sym flush=%.1fms\n",(double)(ray_profile_now_ns()-tp)/1e6); tp = ray_profile_now_ns(); }
    /* All columns are still under a private staging directory (the direct
     * import has closed them already, but for the symbol columns of its
     * column-by-column passes). Commit their final images together below.  Every
     * column finishes as a pool task; the renames run serially after. */
    e = ray_col_stream_close_all(writers,r->ncols,false,NULL);
    if (e != RAY_OK) goto io_fail;
    /* The persisted domain is flushed and every writer is closed (the zone
     * and dictionary indexes were built inline while streaming). Drop the
     * ingestion hash tables and string arena before the schema is written;
     * reopening needs only the file-backed vocabulary. */
    if (domain || cdoms) {
        if (domain) { ray_sym_domain_release(domain); domain = NULL; }
        pq_release_doms(cdoms,r->ncols); cdoms = NULL;
        for (int64_t c = 0; c < opened; c++) writers[c].dom = NULL;
    }
    if (trace) { fprintf(stderr,"parquet phase: close=%.1fms\n",(double)(ray_profile_now_ns()-tp)/1e6); tp = ray_profile_now_ns(); }
    ray_t* schema = ray_vec_new(RAY_STR,r->ncols);
    if (!schema || RAY_IS_ERR(schema)) { err = schema ? schema : ray_error("oom",NULL); goto done; }
    for (int64_t c = 0; c < r->ncols; c++) {
        ray_t* name = ray_sym_str(r->schema[c].name);
        ray_t* next = ray_str_vec_append(schema,ray_str_ptr(name),ray_str_len(name));
        if (!next || RAY_IS_ERR(next)) { ray_release(schema); err = next ? next : ray_error("oom",NULL); goto done; }
        schema = next;
    }
    snprintf(file,sizeof(file),"%s/.d",staging);
    e = ray_col_save_bulk(schema,file); ray_release(schema);
    if (e != RAY_OK) goto io_fail;
    /* The column files already carry their index regions. Flush the final
     * file images before the directory becomes visible under its published name. */
    for (int64_t c = 0; c <= r->ncols; c++) {
        snprintf(file,sizeof(file),"%s/.d",staging);
        const char* path = c == r->ncols ? file : writers[c].path;
        ray_fd_t fd = ray_file_open(path,RAY_OPEN_READ | RAY_OPEN_WRITE);
        if (fd == RAY_FD_INVALID) { e = RAY_ERR_IO; goto io_fail; }
        e = ray_file_sync(fd); ray_file_close(fd);
        if (e != RAY_OK) goto io_fail;
    }
    /* a write-behind's waits take its file's write error, which the sync
     * above then misses */
    if (ray_file_writeback_errors() != wb_errs) { e = RAY_ERR_IO; goto io_fail; }
    if (trace) { fprintf(stderr,"parquet phase: schema+sync=%.1fms\n",(double)(ray_profile_now_ns()-tp)/1e6); tp = ray_profile_now_ns(); }
    e = ray_file_sync_dir(file);
    if (e != RAY_OK) goto io_fail;
    err = pq_publish(staging,dir,r->rows,&staged);
    goto done;
io_fail:
    err = ray_error(ray_err_code_str(e),"parquet: splayed write failed");
done:
    for (int64_t c = 0; c < opened; c++) ray_col_stream_abort(&writers[c]);
    ray_free_raw(writers); ray_free_raw(sbound); if (domain) ray_sym_domain_release(domain);
    pq_release_doms(cdoms,r ? r->ncols : 0); ray_parquet_close(r);
    if (err && RAY_IS_ERR(err) && staged) err = pq_unstage(err,staging);
    return err;
}

ray_t* ray_parquet_splayed(const char* path, const char* dir) {
    return ray_parquet_splayed_typed(path,dir,NULL);
}
static const char* pq_path_arg(ray_t* arg) {
    if (!arg || arg->type != -RAY_STR) return NULL;
    const char* p = ray_str_ptr(arg); size_t n = ray_str_len(arg);
    return p && n && !memchr(p,0,n) ? p : NULL;
}
ray_t* ray_parquet_metadata_fn(ray_t* path) {
    const char* p = pq_path_arg(path);
    return p ? ray_parquet_metadata(p) : ray_error("type","parquet.meta: path must be a nonempty string");
}
ray_t* ray_parquet_read_fn(ray_t** args, int64_t n) {
    if (n != 1 && n != 2) return ray_error("arity","parquet.read: [columns] path");
    const char* p = pq_path_arg(args[n-1]);
    return p ? ray_parquet_read(p,n == 2 ? args[0] : NULL) : ray_error("type","parquet.read: path must be a nonempty string");
}
ray_t* ray_parquet_splayed_fn(ray_t** args, int64_t n) {
    if (n >= 2 && args[0] && args[0]->type == RAY_DICT && args[1] && args[1]->type == RAY_DICT)
        return ray_error("domain","parquet: a second options dict");
    if (n != 2 && n != 3) return ray_error("arity","parquet.splayed: [types] path directory");
    const char* path = pq_path_arg(args[n-2]); const char* dir = pq_path_arg(args[n-1]);
    return path && dir ? ray_parquet_splayed_typed(path,dir,n == 3 ? args[0] : NULL) : ray_error("type","parquet.splayed: expected two paths");
}
ray_t* ray_parquet_parted_fn(ray_t** args, int64_t n) {
    if (n >= 2 && args[0] && args[0]->type == RAY_DICT && args[1] && args[1]->type == RAY_DICT)
        return ray_error("domain","parquet: a second options dict");
    if (n != 3 && n != 4) return ray_error("arity","parquet.parted: [types] path-or-paths root table-name");
    ray_t* src = args[n-3];
    const char* one = pq_path_arg(src);
    const char* const* paths = &one; size_t np = 1;
    const char** many = NULL;
    if (!one && src && src->type == RAY_LIST && src->len > 0) {
        many = ray_alloc_raw((size_t)src->len*sizeof(*many));
        if (!many) return ray_error("oom",NULL);
        for (int64_t i = 0; i < src->len; i++) {
            many[i] = pq_path_arg(ray_list_get(src,i));
            if (!many[i]) { ray_free_raw(many); return ray_error("type","parquet.parted: every path must be a nonempty string"); }
        }
        paths = (const char* const*)many; np = (size_t)src->len;
    } else if (!one) return ray_error("type","parquet.parted: expected a path or a list of paths");
    const char* root = pq_path_arg(args[n-2]);
    ray_t* name = args[n-1]->type == -RAY_SYM ? ray_sym_str(args[n-1]->i64) : args[n-1];
    const char* table = pq_path_arg(name);
    ray_t* res = root && table ? ray_parquet_parted_files(paths,np,root,table,n == 4 ? args[0] : NULL) : ray_error("type","parquet.parted: expected paths and table name");
    if (many) ray_free_raw(many);
    return res;
}
ray_t* ray_parquet_each_fn(ray_t** args, int64_t n) {
    if (n != 2 && n != 3) return ray_error("arity","parquet.each: [columns] path callback");
    const char* p = pq_path_arg(args[n-2]); ray_t* fn = args[n-1];
    if (!p || (fn->type != RAY_LAMBDA && fn->type != RAY_UNARY && fn->type != RAY_VARY))
        return ray_error("type","parquet.each: expected path and callable");
    ray_parquet_t* r = NULL; ray_t* err = pq_open_options(p,n == 3 ? args[0] : NULL,&r);
    if (err) return err;
    int64_t rows = 0;
    for (;;) {
        ray_t* batch = ray_parquet_next(r);
        if (!batch) break;
        if (RAY_IS_ERR(batch)) { err = batch; break; }
        rows += ray_table_nrows(batch);
        ray_t* result = call_fn1(fn,batch); ray_release(batch);
        if (!result || RAY_IS_ERR(result)) { err = result ? result : ray_error("oom",NULL); break; }
        ray_release(result);
    }
    ray_parquet_close(r); return err ? err : ray_i64(rows);
}

/* Reopenable lazy source. The descriptor contains data only, never a raw
 * pointer; select checks restricted mode again before opening the file. */
ray_t* ray_parquet_scan_fn(ray_t** args, int64_t n) {
    if (n < 1 || n > 2) return ray_error("arity","parquet.scan: [options] path");
    ray_t* path = args[n-1];
    if (!pq_path_arg(path)) return ray_error("type","parquet.scan: path must be a nonempty string");
    if (n == 2) {
        ray_t* opts = args[0];
        ray_t* keys = opts->type == RAY_DICT ? ray_dict_keys(opts) : NULL;
        if (!keys || keys->type != RAY_SYM) return pq_error("lazy scan options must be {types: [...]}");
        for (int64_t i = 0; i < keys->len; i++) {
            ray_t* k = ray_sym_vec_cell(keys,i);
            if (!k || (strcmp(ray_str_ptr(k),"types") && strcmp(ray_str_ptr(k),"strict"))) return pq_error("unknown lazy scan option");
        }
    }
    int64_t names[] = {ray_sym_intern(".parquet.source",15),ray_sym_intern(".parquet.options",16)};
    ray_t* keys = ray_vec_from_raw(RAY_SYM,names,n);
    ray_t* vals = ray_list_new(n);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        /* each is owned here: a vector released, a failed one's error freed */
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else ray_release(keys);
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else ray_release(vals);
        return ray_error("oom",NULL);
    }
    ray_retain(path); ((ray_t**)ray_data(vals))[0] = path; vals->len = 1;
    if (n == 2) { ray_retain(args[0]); ((ray_t**)ray_data(vals))[1] = args[0]; vals->len = 2; }   /* not-a-table */
    return ray_dict_new(keys,vals);
}
/* The function a call's head `x` names, as evaluation resolves it: a
 * parameter or let, else the global; a source column does not hide it
 * (#1814).  NULL for no name, a quoted one or nothing bound. */
static ray_t* pq_head(ray_t* x) {
    if (!x || x->type != -RAY_SYM || (x->attrs & ATTR_QUOTED)) return NULL;
    ray_t* fn = ray_query_head_fn(x->i64);
    return fn && !RAY_IS_ERR(fn) ? fn : NULL;
}
/* What the reader knows of a head, by the builtin it holds, never by its
 * spelling (#1921): an alias of a builtin is that builtin, a name rebound
 * to another function is that function. */
enum { PQ_UNKNOWN, PQ_ROWWISE, PQ_LET, PQ_AND, PQ_WITHIN, PQ_LIKE,
       PQ_EQ, PQ_LT, PQ_LE, PQ_GT, PQ_GE };
static int pq_head_role(ray_t* x) {
    ray_t* fn = pq_head(x);
    if (!fn || (fn->type != RAY_UNARY && fn->type != RAY_BINARY && fn->type != RAY_VARY))
        return PQ_UNKNOWN;
    /* The calls that read only the columns their arguments name. */
    static const struct { const void* fn; int8_t type; uint8_t role; } known[] = {
        { (const void*)ray_add_fn, RAY_BINARY, PQ_ROWWISE }, { (const void*)ray_sub_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_mul_fn, RAY_BINARY, PQ_ROWWISE }, { (const void*)ray_div_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_mod_fn, RAY_BINARY, PQ_ROWWISE }, { (const void*)ray_idiv_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_neq_fn, RAY_BINARY, PQ_ROWWISE }, { (const void*)ray_or_vary_fn, RAY_VARY, PQ_ROWWISE },
        { (const void*)ray_not_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_sum_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_count_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_avg_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_min_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_max_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_first_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_last_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_distinct_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_all_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_any_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_abs_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_sqrt_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_floor_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_ceil_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_round_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_log_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_exp_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_in_eval_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_strlen_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_lower_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_upper_fn, RAY_UNARY, PQ_ROWWISE }, { (const void*)ray_xbar_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_nil_fn, RAY_UNARY, PQ_ROWWISE },
        { (const void*)ray_substr_fn, RAY_VARY, PQ_ROWWISE }, { (const void*)ray_str_find_fn, RAY_BINARY, PQ_ROWWISE },
        { (const void*)ray_let_fn, RAY_BINARY, PQ_LET }, { (const void*)ray_and_vary_fn, RAY_VARY, PQ_AND },
        { (const void*)ray_within_fn, RAY_BINARY, PQ_WITHIN }, { (const void*)ray_like_fn, RAY_BINARY, PQ_LIKE },
        { (const void*)ray_eq_fn, RAY_BINARY, PQ_EQ }, { (const void*)ray_lt_fn, RAY_BINARY, PQ_LT },
        { (const void*)ray_lte_fn, RAY_BINARY, PQ_LE }, { (const void*)ray_gt_fn, RAY_BINARY, PQ_GT },
        { (const void*)ray_gte_fn, RAY_BINARY, PQ_GE },
    };
    const void* f = (const void*)(uintptr_t)fn->i64;
    /* `if`, by either of its entries (ray_cond_rowif_hook) */
    if (fn->type == RAY_VARY && ray_is_cond_fn(f)) return PQ_ROWWISE;
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        if (known[i].fn == f && known[i].type == fn->type) return known[i].role;
    return PQ_UNKNOWN;
}
static bool pq_reserved(const char* k) {
    return !strcmp(k,"from") || !strcmp(k,"where") || !strcmp(k,"by") ||
        !strcmp(k,"asc") || !strcmp(k,"desc") || !strcmp(k,"take") || !strcmp(k,"nearest");
}
static int64_t pq_column_id(ray_parquet_t* r, ray_t* x) {
    if (x && x->type == -RAY_SYM)
        for (int64_t c = 0; c < r->ncols; c++) if (r->schema[c].name == x->i64) return c;
    return -1;
}
/* A date or time part accessor (yyyy, mm, dd, hh, minute, ss, dow, doy), by
 * the function the name `x` holds, not its spelling: it reads only its
 * argument, row by row. */
static bool pq_temporal_part(ray_t* x) {
    ray_t* fn = pq_head(x);
    if (!fn || fn->type != RAY_UNARY) return false;
    ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
    return f == ray_extract_yyyy_fn || f == ray_extract_mm_fn || f == ray_extract_dd_fn ||
           f == ray_extract_hh_fn || f == ray_extract_minute_fn || f == ray_extract_ss_fn ||
           f == ray_extract_dow_fn || f == ray_extract_doy_fn;
}
/* Only statically transparent expressions permit projection. Unknown calls,
 * lambdas and dynamic evaluation may reference columns through local scope. */
static bool pq_references(ray_parquet_t* r, ray_t* e, uint8_t* keep, unsigned depth) {
    if (!e || depth > 64) return false;
    if (e->type == -RAY_SYM) {
        int64_t c = pq_column_id(r,e); if (c >= 0) keep[c] = 1;
        return true;
    }
    if (e->type == RAY_SYM) {
        for (int64_t i = 0; i < e->len; i++) {
            ray_t* cell = ray_sym_vec_cell(e,i);
            const char* name = cell ? ray_str_ptr(cell) : NULL;
            if (!name) return false;
            for (int64_t c = 0; c < r->ncols; c++)
                if (!strcmp(name,ray_str_ptr(ray_sym_str(r->schema[c].name)))) keep[c] = 1;
        }
        return true;
    }
    if (e->type == RAY_DICT) {
        ray_t* vals = ray_dict_vals(e);
        if (!vals || vals->type != RAY_LIST) return false;
        for (int64_t i = 0; i < vals->len; i++)
            if (!pq_references(r,ray_list_get(vals,i),keep,depth+1)) return false;
        return true;
    }
    if (e->type == RAY_LIST) {
        if (!e->len) return true;
        ray_t* head = ray_list_get(e,0);
        int role = pq_head_role(head);
        if (role == PQ_LET) {
            /* The body runs with the binding in scope, which is not in scope
             * here: a binding over a name this walk knows as a function
             * would be read as that function in the body. */
            if (e->len != 4) return false;
            ray_t* binding = ray_list_get(e,1);
            if (!binding || binding->type != -RAY_SYM || (binding->attrs & ATTR_QUOTED) ||
                pq_head_role(binding) != PQ_UNKNOWN || pq_temporal_part(binding)) return false;
            return pq_references(r,ray_list_get(e,2),keep,depth+1) &&
                pq_references(r,ray_list_get(e,3),keep,depth+1);
        }
        if (role == PQ_UNKNOWN && !pq_temporal_part(head)) return false;
        /* A source column of the head's name does not hide the function;
         * it is read all the same, so the projection holds whatever the
         * name is taken for. */
        int64_t hc = pq_column_id(r,head); if (hc >= 0) keep[hc] = 1;
        for (int64_t i = 1; i < e->len; i++)
            if (!pq_references(r,ray_list_get(e,i),keep,depth+1)) return false;
        return true;
    }
    return e->type < RAY_TABLE;
}
/* A pushable WHERE must be entirely row-local comparisons. In particular,
 * prefiltering an aggregate/vector-dependent predicate changes its meaning. */
static bool pq_query_range(ray_parquet_t* r, ray_t* e, int64_t* column, int64_t* lo, int64_t* hi, unsigned depth) {
    if (!e || e->type != RAY_LIST || e->len < 3 || depth > 64) return false;
    int role = pq_head_role(ray_list_get(e,0));
    if (role == PQ_AND) {
        for (int64_t i = 1; i < e->len; i++)
            if (!pq_query_range(r,ray_list_get(e,i),column,lo,hi,depth+1)) return false;
        return true;
    }
    if (e->len != 3) return false;
    ray_t* a = ray_list_get(e,1); ray_t* b = ray_list_get(e,2);
    int64_t c = pq_column_id(r,a); bool reverse = false;
    if (c < 0) { c = pq_column_id(r,b); b = a; reverse = true; }
    bool within = role == PQ_WITHIN && !reverse && b->type == RAY_I64 && b->len == 2;
    if (c < 0 || (!within && (b->type != -RAY_I64 || b->i64 == INT64_MIN))) return false;
    pq_schema* s = &r->schema[c];
    if ((s->type != RAY_I16 && s->type != RAY_I32 && s->type != RAY_I64) ||
        (s->converted != -1 && (s->converted < 15 || s->converted > 18))) return false;
    int64_t l = INT64_MIN, h = INT64_MAX, x = within ? 0 : b->i64;
    if (within) {
        l = ((int64_t*)ray_data(b))[0]; h = ((int64_t*)ray_data(b))[1];
        if (l == INT64_MIN || h == INT64_MIN || l > h) return false;
    } else if (role == PQ_EQ) l = h = x;
    else if (role == (reverse ? PQ_GE : PQ_LE)) h = x;
    else if (role == (reverse ? PQ_GT : PQ_LT)) h = x-1;
    else if (role == (reverse ? PQ_LE : PQ_GE)) l = x;
    else if (role == (reverse ? PQ_LT : PQ_GT)) { if (x == INT64_MAX) return false; l = x+1; }
    else return false;
    if (*column < 0) *column = c;
    if (*column == c) { if (l > *lo) *lo = l; if (h < *hi) *hi = h; }
    return true;
}
/* The existing aggregation registry supplies the same null and type rules as
 * native group execution. This narrow plan has one global group and bounded
 * state; expressions, grouping and ordering retain the general query path. */
typedef struct {
    int64_t name, pos;
    const agg_vtable_t* kernel;
    void* state;
    bool count;
} pq_aggregate;
static bool pq_exact_range(ray_parquet_t* r, ray_t* where) {
    if (!where) return true;
    if (r->filter_pos < 0 || where->type != RAY_LIST) return false;
    if (pq_head_role(ray_list_get(where,0)) == PQ_AND) {
        for (int64_t i = 1; i < where->len; i++) if (!pq_exact_range(r,ray_list_get(where,i))) return false;
        return true;
    }
    int64_t c = r->selected[r->filter_pos];
    return where->len == 3 && (pq_column_id(r,ray_list_get(where,1)) == c || pq_column_id(r,ray_list_get(where,2)) == c);
}
typedef struct { int64_t pos, lo, hi; } pq_predicate;
static bool pq_predicates(ray_parquet_t* r, ray_t* where, pq_predicate* predicates, int64_t* n) {
    if (!where) return true;
    if (where->type != RAY_LIST) return false;
    if (pq_head_role(ray_list_get(where,0)) == PQ_AND) {
        for (int64_t i = 1; i < where->len; i++)
            if (!pq_predicates(r,ray_list_get(where,i),predicates,n)) return false;
        return true;
    }
    int64_t column = -1, lo = INT64_MIN, hi = INT64_MAX, pos = 0;
    if (*n == PQ_MAX_COLS || !pq_query_range(r,where,&column,&lo,&hi,0) || column < 0) return false;
    while (pos < r->noutput && r->selected[pos] != column) pos++;
    if (pos == r->noutput) return false;
    predicates[(*n)++] = (pq_predicate){pos,lo,hi}; return true;
}
/* Compacts the batch's columns in place, dropping rows that fail the integer
 * predicates.  Returns NULL or an owned error. */
static ray_t* pq_filter_integers(ray_t* batch, const pq_predicate* predicates, int64_t n) {
    ray_t* cols = ray_table_cols_inplace(batch);
    if (!cols) return ray_error("type", "parquet: batch holds an encoded column");
    ray_t** cv = (ray_t**)ray_data(cols);
    int64_t rows = ray_table_nrows(batch), dst = 0, nc = ray_table_ncols(batch);
    for (int64_t i = 0; i < rows; i++) {
        bool keep = true;
        for (int64_t p = 0; p < n && keep; p++) {
            ray_t* v = cv[predicates[p].pos];
            int64_t x = v->type == RAY_I16 ? ((int16_t*)ray_data(v))[i] :
                v->type == RAY_I32 ? ((int32_t*)ray_data(v))[i] : ((int64_t*)ray_data(v))[i];
            keep = ray_vec_is_null(v,i) ? predicates[p].lo == INT64_MIN :
                x >= predicates[p].lo && x <= predicates[p].hi;
        }
        if (!keep) continue;
        if (dst != i) for (int64_t c = 0; c < nc; c++) {
            ray_t* v = cv[c]; size_t size = ray_sym_elem_size(v->type,v->attrs);
            memcpy((uint8_t*)ray_data(v)+(size_t)dst*size,(uint8_t*)ray_data(v)+(size_t)i*size,size);
        }
        dst++;
    }
    for (int64_t c = 0; c < nc; c++) cv[c]->len = dst;
    return NULL;
}
static ray_t* pq_accumulate(ray_parquet_t* r, pq_aggregate* aggs, int64_t n,
                            const uint32_t* gids, const pq_predicate* predicates, int64_t np) {
    for (;;) {
        ray_t* batch = ray_parquet_next(r);
        if (!batch || RAY_IS_ERR(batch)) return batch;
        if (np) {
            ray_t* fe = pq_filter_integers(batch,predicates,np);
            if (fe) { ray_release(batch); return fe; }
        }
        int64_t rows = ray_table_nrows(batch);
        for (int64_t a = 0; a < n; a++) {
            ray_t* v = ray_table_col_idx(batch,aggs[a].pos);
            if (v && RAY_IS_ERR(v)) { ray_release(batch); return v; }
            ray_valid_t valid = {ray_data(v),v->type,ray_vec_may_have_nulls(v)};
            aggs[a].kernel->update_batch(aggs[a].state,aggs[a].kernel->state_size,gids,ray_data(v),&valid,rows,NULL);
        }
        ray_release(batch);
    }
}
typedef struct {
    ray_parquet_t* parent;
    int64_t first, n, np;
    pq_aggregate *templates, **states;
    const uint32_t* gids;
    const pq_predicate* predicates;
    ray_t** errors;
    pq_task_msg* emsg;             /* the failed groups' messages */
} pq_aggregate_work;
static void pq_aggregate_group(void* ptr, uint32_t worker, int64_t start, int64_t end) {
    (void)worker; pq_aggregate_work* w = ptr;
    for (int64_t i = start; i < end; i++) {
        ray_parquet_t* r = pq_group_reader(w->parent,w->first+i,w->parent->nselected);
        pq_aggregate* aggs = ray_calloc_raw((size_t)w->n*sizeof(*aggs));
        w->states[i] = aggs;
        if (!r || !aggs) { w->errors[i] = ray_error("oom",NULL); pq_task_msg_note(w->emsg,i); ray_parquet_close(r); continue; }
        for (int64_t a = 0; a < w->n; a++) {
            aggs[a] = w->templates[a]; aggs[a].state = ray_alloc_raw(aggs[a].kernel->state_size);
            if (!aggs[a].state) { w->errors[i] = ray_error("oom",NULL); break; }
            aggs[a].kernel->init(aggs[a].state);
        }
        if (!w->errors[i]) w->errors[i] = pq_accumulate(r,aggs,w->n,w->gids,w->predicates,w->np);
        if (w->errors[i]) pq_task_msg_note(w->emsg,i);
        ray_parquet_close(r);
    }
}
static ray_t* pq_aggregate_groups(ray_parquet_t* r, pq_aggregate* aggs, int64_t n,
                                  const uint32_t* gids, const pq_predicate* predicates, int64_t np) {
    ray_pool_t* pool = pq_group_pool(r);
    if (!pool) return pq_accumulate(r,aggs,n,gids,predicates,np);
    uint32_t width = ray_pool_total_workers(pool);
    if (width > RAY_POOL_INIT_TASKS) width = RAY_POOL_INIT_TASKS;
    pq_aggregate** states = ray_calloc_raw((size_t)width*sizeof(*states));
    ray_t** errors = ray_calloc_raw((size_t)width*sizeof(*errors));
    ray_t* err = NULL;
    if (!states || !errors) { err = ray_error("oom",NULL); goto done; }
    pq_task_msg emsg;   /* the failed groups' messages, a wave at a time */
    for (int64_t first = 0; first < r->ngroups && !err; first += width) {
        uint32_t count = r->ngroups-first < width ? (uint32_t)(r->ngroups-first) : width;
        memset(states,0,(size_t)count*sizeof(*states)); memset(errors,0,(size_t)count*sizeof(*errors));
        pq_task_msg_reset(&emsg);
        pq_aggregate_work work = {r,first,n,np,aggs,states,gids,predicates,errors,&emsg};
        ray_pool_dispatch_n(pool,pq_aggregate_group,&work,count);
        for (uint32_t i = 0; i < count; i++) {
            if (errors[i]) { if (!err) err = pq_task_msg_raise(&emsg,i,errors[i]); else ray_error_free(errors[i]); }
            if (!states[i]) { if (!err) err = ray_error("cancel","parquet scan interrupted"); continue; }
            for (int64_t a = 0; a < n; a++) {
                if (!err) aggs[a].kernel->merge(aggs[a].state,states[i][a].state,NULL);
                ray_free_raw(states[i][a].state);
            }
            ray_free_raw(states[i]);
        }
    }
done:
    ray_free_raw(states); ray_free_raw(errors); return err;
}
static ray_t* pq_stream_aggregates(ray_parquet_t* r, ray_t* query, ray_t* where) {
    /* A configured standalone LIKE is already fully applied by the reader.
     * Otherwise range() proves row-local integer comparisons; other columns
     * remain residual filters. Keep the aggregate row even for zero matches. */
    if (where && r->filter_pos < 0 && !r->text_pattern) return NULL;
    bool residual = !r->text_pattern && !pq_exact_range(r,where);
    pq_predicate predicates[PQ_MAX_COLS]; int64_t np = 0;
    if (residual && !pq_predicates(r,where,predicates,&np)) return NULL;
    ray_t* keys = ray_dict_keys(query); ray_t* vals = ray_dict_vals(query);
    if (!keys || keys->type != RAY_SYM || !vals || vals->type != RAY_LIST || keys->len > PQ_MAX_COLS) return NULL;
    pq_aggregate* aggs = ray_calloc_raw((size_t)keys->len*sizeof(*aggs));
    if (!aggs) return ray_error("oom",NULL);
    int64_t n = 0; bool all_count = true;
    ray_t* result = NULL; uint32_t* gids = NULL;
    for (int64_t i = 0; i < keys->len; i++) {
        ray_t* key = ray_sym_vec_cell(keys,i); const char* k = key ? ray_str_ptr(key) : NULL;
        if (!k) goto done;
        if (!strcmp(k,"from") || !strcmp(k,"where")) continue;
        if (pq_reserved(k)) goto done;
        ray_t* e = ray_list_get(vals,i);
        if (!e || e->type != RAY_LIST || e->len != 2) goto done;
        ray_t* head = ray_list_get(e,0);
        int64_t col = pq_column_id(r,ray_list_get(e,1));
        if (!pq_head(head) || col < 0) goto done;
        uint16_t op = ray_query_agg_opcode(head->i64);
        if (op != OP_COUNT && op != OP_SUM && op != OP_AVG && op != OP_MIN && op != OP_MAX) goto done;
        int8_t type = (int8_t)r->schema[col].type;
        /* Compact dictionary ids are not raw STR slots or runtime SYM ids.
         * Count is representation-independent; lexical extrema use the
         * general executor, which resolves the attached domain. */
        if (r->schema[col].native_symbol) {
            if (op != OP_COUNT) goto done;
            type = RAY_I32;
        }
        /* Floating summation order can differ between engines. Keep that
         * execution choice in the general planner; integer averages are exact. */
        if (!op || ((op == OP_SUM || op == OP_AVG) && type != RAY_I16 && type != RAY_I32 && type != RAY_I64)) goto done;
        const agg_vtable_t* kernel = agg_resolve(op,type);
        if (!kernel || kernel->kind != ACC_STREAMING || !kernel->finalize_value || !kernel->update_batch || !kernel->merge) goto done;
        int64_t pos = 0;
        while (pos < r->noutput && r->selected[pos] != col) pos++;
        if (pos == r->noutput) goto done;
        aggs[n] = (pq_aggregate){ray_sym_intern(k,strlen(k)),pos,kernel,NULL,op == OP_COUNT};
        if (op != OP_COUNT) all_count = false;
        n++;
    }
    if (!n) goto done;
    for (int64_t a = 0; a < n; a++) {
        aggs[a].state = ray_alloc_raw(aggs[a].kernel->state_size);
        if (!aggs[a].state) { result = ray_error("oom",NULL); goto done; }
        aggs[a].kernel->init(aggs[a].state);
    }
    if (!(all_count && !where)) {
        gids = ray_calloc_raw(PQ_BATCH*sizeof(*gids));
        if (!gids) { result = ray_error("oom",NULL); goto done; }
        result = pq_aggregate_groups(r,aggs,n,gids,predicates,np);
        if (result) goto done;
    }
    result = ray_table_new(n);
    if (!result) result = ray_error("oom",NULL);
    if (RAY_IS_ERR(result)) goto done;
    for (int64_t a = 0; a < n; a++) {
        ray_t* v = ray_vec_new(aggs[a].kernel->out_type,1);
        if (!v || RAY_IS_ERR(v)) { ray_release(result); result = v ? v : ray_error("oom",NULL); goto done; }
        v->len = 1;
        if (all_count && !where) ((int64_t*)ray_data(v))[0] = r->rows;
        else if (aggs[a].kernel->finalize_value(aggs[a].state,ray_data(v))) v->attrs |= RAY_ATTR_HAS_NULLS;
        result = ray_table_add_col(result,aggs[a].name,v); ray_release(v);
        if (!result) result = ray_error("oom",NULL);
        if (RAY_IS_ERR(result)) break;
    }
done:
    for (int64_t a = 0; a < n; a++) ray_free_raw(aggs[a].state);
    ray_free_raw(aggs); ray_free_raw(gids);
    return result;
}
/* The runtime id of .parquet.source, interned once per symbol table
 * (ray_sym_epoch) and per thread, with the runtime symbol domain; -1 when
 * it cannot be interned (a frozen table that never held it, or out of
 * memory), and then no dict holds it. */
static _Thread_local int64_t  g_pq_source_id = -1;
static _Thread_local uint64_t g_pq_source_epoch;
static _Thread_local struct ray_sym_domain_s* g_pq_runtime_dom;
static __attribute__((noinline)) int64_t pq_source_sym_intern(uint64_t epoch) {
    int64_t id = ray_sym_intern(".parquet.source",15);
    if (id >= 0) { g_pq_source_id = id; g_pq_runtime_dom = ray_sym_runtime_domain(); g_pq_source_epoch = epoch; }
    return id;
}
static inline int64_t pq_source_sym(void) {
    uint64_t epoch = ray_sym_epoch();
    if (RAY_LIKELY(g_pq_source_epoch == epoch && epoch)) return g_pq_source_id;
    return pq_source_sym_intern(epoch);
}
/* Do a dict's keys hold .parquet.source?  By id, with no atom made, no
 * allocation and no call past the epoch check for an ordinary dict, so
 * one passes through count, take and the rest at the cost of comparing
 * one or two cells.  SYM keys are probed as ray_dict_get probes them: in
 * place over the runtime's symbols, else (a slice, keys over a symbol
 * file, probed by text) through ray_dict_find_sym; LIST keys hold atoms, a
 * symbol one compared by id as atom_eq does; keys of any other type never
 * equal a symbol. */
static inline bool pq_source_key(ray_t* d, ray_t* keys) {
    if (keys->type == RAY_SYM) {
        int64_t id = pq_source_sym();
        if (id < 0) return false;
        if (keys->attrs & RAY_ATTR_SLICE || (keys->sym_domain && keys->sym_domain != g_pq_runtime_dom))
            return ray_dict_find_sym(d,id) >= 0;
        const void* cells = ray_data(keys);
        for (int64_t i = 0; i < keys->len; i++)
            if (ray_read_sym(cells,i,RAY_SYM,keys->attrs) == id) return true;
        return false;
    }
    if (keys->type != RAY_LIST) return false;
    int64_t id = pq_source_sym();
    if (id < 0) return false;
    ray_t** ks = (ray_t**)ray_data(keys);
    for (int64_t i = 0; i < keys->len; i++)
        if (ks[i]->type == -RAY_SYM && ks[i]->i64 == id) return true;
    return false;
}
static __attribute__((noinline)) ray_t* pq_source_lookup(ray_t* source) {
    return pq_option(source,".parquet.source");
}
/* The path a .parquet.scan descriptor names: NULL when source is no
 * descriptor, an error when the lookup itself failed. */
static inline ray_t* pq_source_path(ray_t* source) {
    if (!source || source->type != RAY_DICT) return NULL;
    ray_t* keys = ray_dict_slots(source)[0];
    if (!keys || keys->len < 1 || keys->len > 2 || !pq_source_key(source,keys)) return NULL;
    return pq_source_lookup(source);
}
/* The descriptor's file opened with its options applied; consumes path. */
static ray_t* pq_open_source(ray_t* source, ray_t* path, ray_parquet_t** out) {
    *out = NULL;
    if (ray_eval_get_restricted()) { ray_release(path); return ray_error("access","restricted"); }
    const char* p = pq_path_arg(path);
    if (!p) { ray_release(path); return pq_error("invalid lazy source path"); }
    ray_parquet_t* r = NULL;
    ray_t* err = pq_open_impl(p,NULL,PQ_BATCH,&r,true); ray_release(path);
    if (err) return err;
    ray_t* options = pq_option(source,".parquet.options");
    if (options && RAY_IS_ERR(options)) { ray_parquet_close(r); return options; }   /* the lookup failed */
    if (options) {
        ray_t* types = options->type == RAY_DICT ? pq_option(options,"types") : NULL;
        if (types && RAY_IS_ERR(types)) { err = types; types = NULL; }        /* the lookup failed */
        else err = options->type == RAY_DICT ? pq_scan_types(r,types) : pq_error("invalid lazy scan options");
        if (!err) err = pq_strict_option(r,options);
        if (types) ray_release(types);
        ray_release(options);
        if (err) { ray_parquet_close(r); return err; }
    }
    *out = r; return NULL;
}
/* The rows and the table of a descriptor whose path is in hand, which
 * they consume: apart, so a dict that is no descriptor returns from the
 * entry points below before any of this.  A dict whose .parquet.source is
 * no path (a grouping over symbols that hold the name, say) is no source
 * but the dict it is: NULL. */
static __attribute__((noinline)) ray_t* pq_source_rows(ray_t* source, ray_t* path) {
    if (!pq_path_arg(path)) { ray_release(path); return NULL; }
    ray_parquet_t* r = NULL;
    ray_t* err = pq_open_source(source,path,&r);
    if (err) return err;
    int64_t rows = r->rows;
    ray_parquet_close(r);
    return ray_i64(rows);
}
static __attribute__((noinline)) ray_t* pq_source_table(ray_t* source, ray_t* path) {
    if (!pq_path_arg(path)) { ray_release(path); return NULL; }
    ray_parquet_t* r = NULL;
    ray_t* err = pq_open_source(source,path,&r);
    if (!err) err = pq_check_selected(r);
    if (err) { if (r) ray_parquet_close(r); return err; }
    return pq_materialize(r);
}
/* The number of rows a .parquet.scan descriptor stands for, from the
 * file's footer: count of a scan.  NULL for any other value. */
ray_t* ray_parquet_dict_source_rows(ray_t* source) {
    ray_t* path = pq_source_path(source);
    return !path || RAY_IS_ERR(path) ? path : pq_source_rows(source,path);
}
/* The table a .parquet.scan descriptor stands for, read whole: what a verb
 * over its rows (take, drop, at by position, first, last, filter, reverse,
 * distinct, xasc, xdesc) applies to, as it would to .parquet.read of the
 * file.  NULL for any other value. */
ray_t* ray_parquet_dict_source_table(ray_t* source) {
    ray_t* path = pq_source_path(source);
    return !path || RAY_IS_ERR(path) ? path : pq_source_table(source,path);
}
ray_t* ray_parquet_select_source(ray_t* source, ray_t* query, bool* complete) {
    *complete = false;
    ray_t* path = pq_source_path(source);
    if (!path || RAY_IS_ERR(path)) return path;   /* no descriptor, or the lookup's error */
    ray_parquet_t* r = NULL;
    ray_t* err = pq_open_source(source,path,&r);
    if (err) return err;
    uint8_t* keep = ray_calloc_raw((size_t)r->ncols);
    if (!keep) { ray_parquet_close(r); return ray_error("oom",NULL); }
    ray_t* keys = ray_dict_keys(query); ray_t* vals = ray_dict_vals(query);
    bool project = keys && keys->type == RAY_SYM && vals && vals->type == RAY_LIST;
    bool explicit = false;
    for (int64_t i = 0; project && i < keys->len; i++) {
        ray_t* key = ray_sym_vec_cell(keys,i); const char* k = key ? ray_str_ptr(key) : NULL;
        if (!k) { project = false; break; }
        if (!strcmp(k,"from")) continue;
        if (!pq_reserved(k)) explicit = true;
        project = pq_references(r,ray_list_get(vals,i),keep,0);
    }
    if (project && explicit) {
        int64_t n = 0;
        for (int64_t c = 0; c < r->ncols; c++) if (keep[c]) r->selected[n++] = (int32_t)c;
        /* Keep a column for row cardinality when outputs contain only constants. */
        if (!n) {
            int64_t first = 0;
            while (first < r->ncols && r->schema[first].refusal) first++;
            if (first == r->ncols) first = 0;      /* none readable: reported below */
            r->selected[0] = (int32_t)first; n = 1;
        }
        r->nselected = r->noutput = n;
    }
    ray_free_raw(keep);
    err = pq_check_selected(r);
    if (err) { ray_parquet_close(r); return err; }
    ray_t* where = pq_option(query,"where");
    if (where && RAY_IS_ERR(where)) { ray_parquet_close(r); return where; }   /* the lookup failed */
    int64_t col = -1, lo = INT64_MIN, hi = INT64_MAX;
    if (pq_query_range(r,where,&col,&lo,&hi,0) && col >= 0 && lo <= hi) {
        err = ray_parquet_range(r,r->schema[col].name,lo,hi);
        /* Query bounds use INT64_MIN only for an absent lower bound: literal
         * nulls are rejected by pq_query_range. Rayforce nulls sort first. */
        if (!err) r->filter_nulls = lo == INT64_MIN;
    }
    /* A standalone LIKE is row-local. Retain the ordinary WHERE as well so
     * all later query stages use the same language semantics. */
    if (!err && where && where->type == RAY_LIST && where->len == 3) {
        int64_t c = pq_column_id(r,ray_list_get(where,1));
        ray_t* pat = ray_list_get(where,2);
        if (pq_head_role(ray_list_get(where,0)) == PQ_LIKE && c >= 0 && r->schema[c].type == RAY_STR && pat && pat->type == -RAY_STR) {
            for (int64_t i = 0; i < r->nselected; i++) if (r->selected[i] == c) {
                r->text_pos = i; r->text_pattern = pat; ray_retain(pat); break;
            }
        }
    }
    ray_t* streamed = err ? NULL : pq_stream_aggregates(r,query,where);
    if (where) ray_release(where);
    if (err) { ray_parquet_close(r); return err; }
    if (streamed) { *complete = true; ray_parquet_close(r); return streamed; }
    return pq_materialize(r);
}
