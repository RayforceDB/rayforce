/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 */

/*
 * Iterative glob matcher.  Replaces three pre-existing implementations
 * that diverged in syntax (eval used *,?,[abc]; DAG used SQL %,_) and
 * one of which (strop.c::str_glob) blew up exponentially on patterns
 * like "a*a*a*…a*b" against an a-only string.  This single file is
 * the only matcher; both call sites delegate here.
 */

#include "ops/glob.h"

#define _GNU_SOURCE
#include <string.h>
#include <stdint.h>
#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

/* Lowercase an ASCII byte; non-ASCII passes through unchanged. */
static inline char to_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* Match a single character against a class `[ ... ]`.  On entry *pi
 * points at the byte after `[`.  On return *pi points one past `]`.
 * Recognises `[abc]`, `[a-z]`, leading `!` for negation, embedded
 * `]` is allowed as the first char (after optional `!`). */
static bool match_class(const char* p, size_t pn, size_t* pi, char c, bool ci) {
    size_t i = *pi;
    bool neg = false;
    if (i < pn && p[i] == '!') { neg = true; i++; }
    bool matched = false;
    bool first = true;
    char ch = ci ? to_lower(c) : c;
    while (i < pn && (first || p[i] != ']')) {
        char lo = ci ? to_lower(p[i]) : p[i];
        if (i + 2 < pn && p[i + 1] == '-' && p[i + 2] != ']') {
            char hi = ci ? to_lower(p[i + 2]) : p[i + 2];
            if (ch >= lo && ch <= hi) matched = true;
            i += 3;
        } else {
            if (ch == lo) matched = true;
            i++;
        }
        first = false;
    }
    if (i < pn && p[i] == ']') i++;  /* consume closing bracket */
    *pi = i;
    return neg ? !matched : matched;
}

static bool glob_impl(const char* s, size_t sn,
                     const char* p, size_t pn, bool ci) {
    size_t si = 0, pi = 0;
    size_t star_pi = (size_t)-1, star_si = 0;

    while (si < sn) {
        if (pi < pn && p[pi] == '*') {
            star_pi = pi++;        /* remember star, skip it */
            star_si = si;
        } else if (pi < pn && p[pi] == '?') {
            pi++;
            si++;
        } else if (pi < pn && p[pi] == '[') {
            size_t cls_pi = pi + 1;
            if (match_class(p, pn, &cls_pi, s[si], ci)) {
                pi = cls_pi;
                si++;
            } else if (star_pi != (size_t)-1) {
                pi = star_pi + 1;
                si = ++star_si;
            } else {
                return false;
            }
        } else if (pi < pn) {
            char a = ci ? to_lower(s[si]) : s[si];
            char b = ci ? to_lower(p[pi]) : p[pi];
            if (a == b) {
                pi++;
                si++;
            } else if (star_pi != (size_t)-1) {
                pi = star_pi + 1;
                si = ++star_si;
            } else {
                return false;
            }
        } else if (star_pi != (size_t)-1) {
            pi = star_pi + 1;
            si = ++star_si;
        } else {
            return false;
        }
    }
    /* Consumed all of input — pattern must be at end, modulo trailing stars. */
    while (pi < pn && p[pi] == '*') pi++;
    return pi == pn;
}

bool ray_glob_match(const char* s, size_t sn, const char* p, size_t pn) {
    return glob_impl(s, sn, p, pn, false);
}

bool ray_glob_match_ci(const char* s, size_t sn, const char* p, size_t pn) {
    return glob_impl(s, sn, p, pn, true);
}

static const char* strpat_memmem(const char* s, size_t sn,
                                 const char* needle, size_t needle_len);

static bool lit_contains_from(const char* s, size_t sn, const char* lit, size_t L, size_t i);

/* Whether the literal lit[0, L) (L >= 2) occurs in s[0, sn) (sn >= L) at
 * a start from i on.  The candidate starts are tested a vector at a time
 * on their first and last bytes, and only those that agree on both compare
 * the bytes between; the starts left past the last whole vector are tested
 * one by one.  No load reaches past s[sn - 1].  On periodic data (a run of
 * one byte, the literal that byte but one) nearly every start agrees on
 * both ends and its compare runs long: the search would cost sn * L.  So
 * the first compare that fails hands the rest to the `budget` instance
 * (lit_contains_from, out of line, so the common search keeps its lean
 * frame), which charges each failed compare L + LIT_MISS_COST and, once
 * they have cost more than 2 * sn, leaves the rest of s to strpat_memmem
 * (the libc's memmem, linear in sn, where there is one). */
#define LIT_MISS_COST 16
#define LIT_TRY(pos) do {                                                   \
        if (memcmp(s + (pos) + 1, lit + 1, L - 2) == 0) return true;      \
        if (!budget) return lit_contains_from(s, sn, lit, L, (pos) + 1);   \
        spent += L + LIT_MISS_COST;                                        \
        if (spent > cap) return strpat_memmem(s + i, sn - i, lit, L) != NULL; \
    } while (0)
static inline __attribute__((always_inline))
bool lit_scan(const char* s, size_t sn, const char* lit, size_t L, size_t i, const bool budget) {
    const size_t last = sn - L;          /* the last candidate start */
    const char c0 = lit[0], c1 = lit[L - 1];
    const size_t cap = 2 * sn;
    size_t spent = 0;
#if defined(__AVX2__)
    {
        const __m256i f = _mm256_set1_epi8(c0), l = _mm256_set1_epi8(c1);
        for (; i + 32 <= last + 1; i += 32) {
            const __m256i a = _mm256_loadu_si256((const __m256i*)(const void*)(s + i));
            const __m256i b = _mm256_loadu_si256((const __m256i*)(const void*)(s + i + L - 1));
            uint32_t m = (uint32_t)_mm256_movemask_epi8(
                _mm256_and_si256(_mm256_cmpeq_epi8(a, f), _mm256_cmpeq_epi8(b, l)));
            for (; m; m &= m - 1) LIT_TRY(i + (unsigned)__builtin_ctz(m));
        }
    }
#endif
#if defined(__SSE2__)
    {
        const __m128i f = _mm_set1_epi8(c0), l = _mm_set1_epi8(c1);
        for (; i + 16 <= last + 1; i += 16) {
            const __m128i a = _mm_loadu_si128((const __m128i*)(const void*)(s + i));
            const __m128i b = _mm_loadu_si128((const __m128i*)(const void*)(s + i + L - 1));
            uint32_t m = (uint32_t)_mm_movemask_epi8(
                _mm_and_si128(_mm_cmpeq_epi8(a, f), _mm_cmpeq_epi8(b, l)));
            for (; m; m &= m - 1) LIT_TRY(i + (unsigned)__builtin_ctz(m));
        }
    }
#elif defined(__aarch64__)
    {
        const uint8x16_t f = vdupq_n_u8((uint8_t)c0), l = vdupq_n_u8((uint8_t)c1);
        for (; i + 16 <= last + 1; i += 16) {
            const uint8x16_t a = vld1q_u8((const uint8_t*)s + i);
            const uint8x16_t b = vld1q_u8((const uint8_t*)s + i + L - 1);
            const uint8x16_t eq = vandq_u8(vceqq_u8(a, f), vceqq_u8(b, l));
            /* four bits a byte */
            uint64_t m = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            while (m) {
                const unsigned k = (unsigned)__builtin_ctzll(m) >> 2;
                m &= ~(0xFULL << (4 * k));
                LIT_TRY(i + k);
            }
        }
    }
#endif
    for (; i <= last; i++)
        if (s[i] == c0 && s[i + L - 1] == c1) LIT_TRY(i);
    return false;
}
#undef LIT_TRY

static __attribute__((noinline))
bool lit_contains_from(const char* s, size_t sn, const char* lit, size_t L, size_t i) {
    return lit_scan(s, sn, lit, L, i, true);
}

static bool lit_contains(const char* s, size_t sn, const char* lit, size_t L) {
    return lit_scan(s, sn, lit, L, 0, false);
}

ray_glob_compiled_t ray_glob_compile(const char* p, size_t pn) {
    ray_glob_compiled_t c = { RAY_GLOB_SHAPE_NONE, NULL, 0 };

    if (pn == 0) {
        c.shape = RAY_GLOB_SHAPE_EXACT;
        c.lit = p; c.lit_len = 0;
        return c;
    }

    /* Strip a single leading and trailing '*'; classify by the residual
     * pattern.  Any other glob metachar (`?`, `[`, or interior `*`)
     * forces the general matcher. */
    size_t lo = 0, hi = pn;
    bool leading_star  = (p[0] == '*');
    bool trailing_star = (pn > 0 && p[pn - 1] == '*' &&
                          /* don't double-count single '*' as both */
                          (pn > 1 || !leading_star));
    if (leading_star)  lo = 1;
    if (trailing_star) hi = pn - 1;

    /* Ensure the residual has no glob metacharacters. */
    for (size_t i = lo; i < hi; i++) {
        char ch = p[i];
        if (ch == '*' || ch == '?' || ch == '[') {
            c.shape = RAY_GLOB_SHAPE_NONE;
            return c;
        }
    }

    c.lit     = p + lo;
    c.lit_len = hi - lo;

    if (leading_star && trailing_star) {
        c.shape = (c.lit_len == 0) ? RAY_GLOB_SHAPE_ANY
                                   : RAY_GLOB_SHAPE_CONTAINS;
    } else if (leading_star) {
        c.shape = RAY_GLOB_SHAPE_SUFFIX;
    } else if (trailing_star) {
        c.shape = RAY_GLOB_SHAPE_PREFIX;
    } else {
        c.shape = RAY_GLOB_SHAPE_EXACT;
    }
    return c;
}

bool ray_glob_match_compiled(const ray_glob_compiled_t* c,
                             const char* s, size_t sn) {
    switch (c->shape) {
    case RAY_GLOB_SHAPE_ANY:
        return true;
    case RAY_GLOB_SHAPE_EXACT:
        return sn == c->lit_len &&
               (c->lit_len == 0 || memcmp(s, c->lit, c->lit_len) == 0);
    case RAY_GLOB_SHAPE_PREFIX:
        return sn >= c->lit_len &&
               (c->lit_len == 0 || memcmp(s, c->lit, c->lit_len) == 0);
    case RAY_GLOB_SHAPE_SUFFIX:
        return sn >= c->lit_len &&
               (c->lit_len == 0 ||
                memcmp(s + sn - c->lit_len, c->lit, c->lit_len) == 0);
    case RAY_GLOB_SHAPE_CONTAINS:
        if (c->lit_len == 0) return true;
        if (sn < c->lit_len) return false;
        if (c->lit_len == 1) return memchr(s, c->lit[0], sn) != NULL;
        return lit_contains(s, sn, c->lit, c->lit_len);
    case RAY_GLOB_SHAPE_NONE:
    default:
        /* Caller contract violation — fall through to false rather than
         * silently matching everything. */
        return false;
    }
}

static const char* strpat_memmem(const char* s, size_t sn,
                                 const char* needle, size_t needle_len) {
    if (needle_len == 0) return s;
    if (needle_len > sn) return NULL;
    if (needle_len == 1) return (const char*)memchr(s, needle[0], sn);
#if defined(__GLIBC__) || defined(__APPLE__) || defined(__FreeBSD__)
    return (const char*)memmem(s, sn, needle, needle_len);
#else
    const char first = needle[0];
    const char* hay = s;
    size_t remaining = sn;
    while (remaining >= needle_len) {
        const char* hit = (const char*)memchr(hay, first,
                                              remaining - needle_len + 1);
        if (!hit) return NULL;
        if (memcmp(hit, needle, needle_len) == 0) return hit;
        size_t adv = (size_t)(hit - hay) + 1;
        hay = hit + 1;
        remaining -= adv;
    }
    return NULL;
#endif
}

bool ray_str_find_literal(const char* s, size_t sn, const char* nd, size_t nl,
                          size_t* out_pos) {
    const char* hit = strpat_memmem(s, sn, nd, nl);
    if (!hit) return false;
    if (out_pos) *out_pos = (size_t)(hit - s);
    return true;
}
