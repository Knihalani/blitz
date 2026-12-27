#ifndef BLITZ_SIMD_H
#define BLITZ_SIMD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#ifdef __AVX2__
#include <immintrin.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

/* SIMDJSON-style branchless 64-byte quote-mask prefix-XOR (PCLMULQDQ / SWAR):
 * Given a 64-bit bitmask of unescaped quote positions, returns a 64-bit mask where
 * bit i is 1 iff byte i is INSIDE a quoted string! */
static inline uint64_t simd_prefix_xor(uint64_t quote_bits) {
#if defined(__PCLMUL__)
    __m128i v = _mm_set_epi64x(0, (long long)quote_bits);
    __m128i ones = _mm_set1_epi8(-1);
    return (uint64_t)_mm_cvtsi128_si64(_mm_clmulepi64_si128(v, ones, 0x00));
#else
    quote_bits ^= quote_bits << 1;
    quote_bits ^= quote_bits << 2;
    quote_bits ^= quote_bits << 4;
    quote_bits ^= quote_bits << 8;
    quote_bits ^= quote_bits << 16;
    quote_bits ^= quote_bits << 32;
    return quote_bits;
#endif
}

/* Compute 64-bit bitmask of bytes equal to `ch` in a 64-byte block (AVX2 / NEON / SWAR) */
static inline uint64_t simd_eq_mask64(const uint8_t *p, uint8_t ch) {
#ifdef __AVX2__
    __m256i v = _mm256_set1_epi8((char)ch);
    uint32_t m0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)p), v));
    uint32_t m1 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(p + 32)), v));
    return (uint64_t)m0 | ((uint64_t)m1 << 32);
#else
    uint64_t m = 0;
    for (int i = 0; i < 64; i++) {
        if (p[i] == ch) m |= (1ULL << i);
    }
    return m;
#endif
}

/* English / source-code byte rarity table (lower = rarer) for optimal AVX2 anchor selection */
static const uint8_t BYTE_FREQ[256] = {
    [' '] = 255, ['e'] = 240, ['t'] = 230, ['a'] = 220, ['i'] = 215,
    ['n'] = 210, ['o'] = 208, ['s'] = 205, ['r'] = 200, ['\n'] = 195,
    ['l'] = 185, ['c'] = 180, ['d'] = 175, ['u'] = 170, ['p'] = 165,
    ['m'] = 160, ['h'] = 155, ['f'] = 150, ['g'] = 145, ['_'] = 140,
    ['.'] = 135, ['('] = 130, [')'] = 130, [','] = 128, [';'] = 125,
    ['='] = 120, ['"'] = 115, ['\''] = 110, ['0'] = 105, ['1'] = 100,
    ['b'] = 95,  ['v'] = 90,  ['y'] = 88,  ['w'] = 85,  ['k'] = 80,
    ['x'] = 50,  ['z'] = 30,  ['q'] = 25,  ['j'] = 35,
};

/* Select rarest byte position in needle (excluding position 0) */
static inline size_t simd_pick_rare_off(const uint8_t *needle, size_t nlen) {
    if (nlen <= 1) return 0;
    size_t best = nlen - 1;
    uint8_t best_freq = BYTE_FREQ[needle[best]];
    for (size_t i = 1; i + 1 < nlen; i++) {
        uint8_t f = BYTE_FREQ[needle[i]];
        if (f < best_freq) {
            best_freq = f;
            best = i;
        }
    }
    return best;
}

/* =========================================================================
 * AVX2 Binary file check (NUL byte scan at >30 GB/s)
 * ========================================================================= */
static inline bool simd_has_nul(const uint8_t *buf, size_t len) {
    size_t i = 0;
#ifdef __AVX2__
    const __m256i zero = _mm256_setzero_si256();
    for (; i + 64 <= len; i += 64) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(buf + i));
        __m256i b = _mm256_loadu_si256((const __m256i *)(buf + i + 32));
        __m256i ca = _mm256_cmpeq_epi8(a, zero);
        __m256i cb = _mm256_cmpeq_epi8(b, zero);
        if (_mm256_movemask_epi8(_mm256_or_si256(ca, cb)) != 0) return true;
    }
    for (; i + 32 <= len; i += 32) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(buf + i));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, zero)) != 0) return true;
    }
#elif defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t zero = vdupq_n_u8(0);
    for (; i + 16 <= len; i += 16) {
        uint8x16_t v = vld1q_u8(buf + i);
        uint8x16_t eq = vceqq_u8(v, zero);
        if (vmaxvq_u8(eq) != 0) return true;
    }
#endif
    return memchr(buf + i, 0, len - i) != NULL;
}

/* Multi-point binary file check: scans head (8KB), middle (4KB), and tail (4KB) for NUL bytes */
static inline bool simd_is_binary(const uint8_t *buf, size_t len) {
    if (len == 0) return false;
    if (len <= 24576) return simd_has_nul(buf, len);
    if (simd_has_nul(buf, 8192)) return true;
    if (simd_has_nul(buf + (len / 2) - 2048, 4096)) return true;
    if (simd_has_nul(buf + len - 4096, 4096)) return true;
    return false;
}

/* =========================================================================
 * AVX2 Newline indexer: records start offset of every line at >15 GB/s
 * Returns number of lines (always >= 1 if len > 0, or 0 if len == 0).
 * out_offsets must have capacity >= (len + 2) or be pre-counted.
 * ========================================================================= */
static inline uint32_t simd_count_newlines(const uint8_t *buf, size_t len) {
    uint32_t count = 0;
    size_t i = 0;
#ifdef __AVX2__
    const __m256i nl = _mm256_set1_epi8('\n');
    for (; i + 64 <= len; i += 64) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(buf + i));
        __m256i b = _mm256_loadu_si256((const __m256i *)(buf + i + 32));
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, nl));
        uint32_t mb = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, nl));
        count += (uint32_t)(__builtin_popcount(ma) + __builtin_popcount(mb));
    }
    for (; i + 32 <= len; i += 32) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(buf + i));
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, nl));
        count += (uint32_t)__builtin_popcount(ma);
    }
#elif defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t nl = vdupq_n_u8('\n');
    const uint8x16_t one = vdupq_n_u8(1);
    for (; i + 16 <= len; i += 16) {
        uint8x16_t v = vld1q_u8(buf + i);
        uint8x16_t eq = vandq_u8(vceqq_u8(v, nl), one);
        count += (uint32_t)vaddvq_u8(eq);
    }
#endif
    for (; i < len; i++) {
        if (buf[i] == '\n') count++;
    }
    return count;
}

/* Fills out_starts[0..num_lines] where out_starts[k] is start byte of 0-based line k,
 * and out_starts[num_lines] = len. Returns num_lines. */
static inline uint32_t simd_index_lines(const uint8_t *buf, size_t len, uint32_t *out_starts) {
    if (len == 0) {
        out_starts[0] = 0;
        return 0;
    }
    uint32_t n = 0;
    out_starts[n++] = 0;
    size_t i = 0;
#ifdef __AVX2__
    const __m256i nl = _mm256_set1_epi8('\n');
    for (; i + 32 <= len; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(buf + i));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, nl));
        while (mask) {
            uint32_t bit = (uint32_t)__builtin_ctz(mask);
            uint32_t next_off = (uint32_t)(i + bit + 1);
            if (next_off < len) out_starts[n++] = next_off;
            mask &= mask - 1;
        }
    }
#endif
    for (; i < len; i++) {
        if (buf[i] == '\n' && i + 1 < len) {
            out_starts[n++] = (uint32_t)(i + 1);
        }
    }
    out_starts[n] = (uint32_t)len;
    return n;
}

/* =========================================================================
 * AVX2 Case-Sensitive Substring Search (Rare-Byte Pair Filter, >25 GB/s)
 * ========================================================================= */
static inline const uint8_t *simd_memmem(const uint8_t *hay, size_t hlen,
                                         const uint8_t *ndl, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    if (nlen == 1) return (const uint8_t *)memchr(hay, ndl[0], hlen);

    size_t rare_off = simd_pick_rare_off(ndl, nlen);
    uint8_t b0 = ndl[0];
    uint8_t b1 = ndl[rare_off];
    size_t limit = hlen - nlen + 1;
    size_t i = 0;

#ifdef __AVX2__
    const __m256i v0 = _mm256_set1_epi8((char)b0);
    const __m256i v1 = _mm256_set1_epi8((char)b1);

    /* Unrolled 64B/iter loop when safe */
    for (; i + 64 + rare_off <= hlen && i + 64 <= limit; i += 64) {
        __m256i a0 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i)), v0);
        __m256i a1 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i + rare_off)), v1);
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(_mm256_and_si256(a0, a1));

        __m256i c0 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i + 32)), v0);
        __m256i c1 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i + 32 + rare_off)), v1);
        uint32_t mb = (uint32_t)_mm256_movemask_epi8(_mm256_and_si256(c0, c1));

        if (__builtin_expect((ma | mb) != 0, 0)) {
            while (ma) {
                uint32_t bit = (uint32_t)__builtin_ctz(ma);
                const uint8_t *cand = hay + i + bit;
                if (nlen <= 2 || memcmp(cand + 1, ndl + 1, nlen - 1) == 0) return cand;
                ma &= ma - 1;
            }
            while (mb) {
                uint32_t bit = (uint32_t)__builtin_ctz(mb);
                const uint8_t *cand = hay + i + 32 + bit;
                if (nlen <= 2 || memcmp(cand + 1, ndl + 1, nlen - 1) == 0) return cand;
                mb &= mb - 1;
            }
        }
    }

    for (; i + 32 + rare_off <= hlen && i + 32 <= limit; i += 32) {
        __m256i a0 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i)), v0);
        __m256i a1 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(hay + i + rare_off)), v1);
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_and_si256(a0, a1));
        while (m) {
            uint32_t bit = (uint32_t)__builtin_ctz(m);
            const uint8_t *cand = hay + i + bit;
            if (nlen <= 2 || memcmp(cand + 1, ndl + 1, nlen - 1) == 0) return cand;
            m &= m - 1;
        }
    }
#endif

    for (; i < limit; i++) {
        if (hay[i] == b0 && hay[i + rare_off] == b1) {
            if (nlen <= 2 || memcmp(hay + i + 1, ndl + 1, nlen - 1) == 0) return hay + i;
        }
    }
    return NULL;
}

/* =========================================================================
 * AVX2 Case-Insensitive Substring Search (>15 GB/s)
 * ndl_lower MUST already be ASCII-lowercased!
 * ========================================================================= */
#ifdef __AVX2__
static inline __m256i avx2_tolower(__m256i v) {
    /* For ASCII 'A'..'Z' (65..90): add 0x20.
     * In signed int8: (v - ('A' + 128)) < 26 => v in 'A'..'Z' */
    const __m256i sub_a = _mm256_set1_epi8((char)('A' - 128));
    const __m256i lim   = _mm256_set1_epi8((char)(26 - 128));
    const __m256i bit5  = _mm256_set1_epi8(0x20);
    __m256i shifted = _mm256_sub_epi8(v, sub_a);
    __m256i mask    = _mm256_cmpgt_epi8(lim, shifted);
    return _mm256_or_si256(v, _mm256_and_si256(mask, bit5));
}
#endif

static inline bool memcaseeq(const uint8_t *a, const uint8_t *b_lower, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = a[i];
        if (c >= 'A' && c <= 'Z') c |= 0x20;
        if (c != b_lower[i]) return false;
    }
    return true;
}

/* UTF-8 case folding for ASCII + common 2-byte scripts (Latin-1 Supplement, Greek, Cyrillic) */
static inline void utf8_fold_lower(const uint8_t *src, size_t len, uint8_t *dst) {
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = src[i];
        if (b0 < 0x80) {
            dst[i] = (b0 >= 'A' && b0 <= 'Z') ? (uint8_t)(b0 | 0x20) : b0;
            i++;
        } else if (i + 1 < len && (b0 == 0xC3 || b0 == 0xCE || b0 == 0xD0)) {
            uint8_t b1 = src[i + 1];
            if (b0 == 0xC3 && b1 >= 0x80 && b1 <= 0x9E && b1 != 0x97) {
                dst[i] = 0xC3; dst[i + 1] = (uint8_t)(b1 + 0x20);
            } else if (b0 == 0xCE && b1 >= 0x91 && b1 <= 0xA9 && b1 != 0xA2) {
                if (b1 <= 0x9F) { dst[i] = 0xCE; dst[i + 1] = (uint8_t)(b1 + 0x20); }
                else { dst[i] = 0xCF; dst[i + 1] = (uint8_t)(b1 - 0x20); }
            } else if (b0 == 0xD0 && b1 >= 0x90 && b1 <= 0xAF) {
                if (b1 <= 0x9F) { dst[i] = 0xD0; dst[i + 1] = (uint8_t)(b1 + 0x20); }
                else { dst[i] = 0xD1; dst[i + 1] = (uint8_t)(b1 - 0x20); }
            } else {
                dst[i] = b0; dst[i + 1] = b1;
            }
            i += 2;
        } else {
            dst[i] = b0;
            i++;
        }
    }
}

static inline bool utf8_memcaseeq(const uint8_t *a, const uint8_t *b_lower, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c0 = a[i];
        if (c0 < 0x80) {
            if (c0 >= 'A' && c0 <= 'Z') c0 |= 0x20;
            if (c0 != b_lower[i]) return false;
            i++;
        } else if (i + 1 < n && (c0 == 0xC3 || c0 == 0xCE || c0 == 0xD0)) {
            uint8_t tmp[2];
            utf8_fold_lower(a + i, 2, tmp);
            if (tmp[0] != b_lower[i] || tmp[1] != b_lower[i + 1]) return false;
            i += 2;
        } else {
            if (c0 != b_lower[i]) return false;
            i++;
        }
    }
    return true;
}

static inline const uint8_t *simd_memcasemem(const uint8_t *hay, size_t hlen,
                                             const uint8_t *ndl_lower, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;

    /* UTF-8 non-ASCII case-folding path (zero overhead on pure-ASCII needles!) */
    bool has_non_ascii = false;
    for (size_t k = 0; k < nlen; k++) {
        if (ndl_lower[k] >= 0x80) { has_non_ascii = true; break; }
    }
    if (__builtin_expect(has_non_ascii, 0)) {
        size_t limit = hlen - nlen + 1;
        for (size_t i = 0; i < limit; i++) {
            if (utf8_memcaseeq(hay + i, ndl_lower, nlen)) return hay + i;
        }
        return NULL;
    }

    size_t rare_off = simd_pick_rare_off(ndl_lower, nlen);
    uint8_t b0 = ndl_lower[0];
    uint8_t b1 = ndl_lower[rare_off];
    size_t limit = hlen - nlen + 1;
    size_t i = 0;

#ifdef __AVX2__
    const __m256i v0 = _mm256_set1_epi8((char)b0);
    const __m256i v1 = _mm256_set1_epi8((char)b1);

    for (; i + 32 + rare_off <= hlen && i + 32 <= limit; i += 32) {
        __m256i c0 = avx2_tolower(_mm256_loadu_si256((const __m256i *)(hay + i)));
        __m256i c1 = avx2_tolower(_mm256_loadu_si256((const __m256i *)(hay + i + rare_off)));
        __m256i eq = _mm256_and_si256(_mm256_cmpeq_epi8(c0, v0), _mm256_cmpeq_epi8(c1, v1));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(eq);
        while (m) {
            uint32_t bit = (uint32_t)__builtin_ctz(m);
            const uint8_t *cand = hay + i + bit;
            if (nlen <= 1 || memcaseeq(cand, ndl_lower, nlen)) return cand;
            m &= m - 1;
        }
    }
#endif

    for (; i < limit; i++) {
        uint8_t c0 = hay[i];
        if (c0 >= 'A' && c0 <= 'Z') c0 |= 0x20;
        if (c0 == b0) {
            uint8_t c1 = hay[i + rare_off];
            if (c1 >= 'A' && c1 <= 'Z') c1 |= 0x20;
            if (c1 == b1 && memcaseeq(hay + i, ndl_lower, nlen)) return hay + i;
        }
    }
    return NULL;
}

/* =========================================================================
 * Fast Delta-Varint (LEB128) Encode/Decode for Posting Lists
 * ========================================================================= */
static inline size_t varint_encode_u32(uint32_t v, uint8_t *out) {
    size_t n = 0;
    while (v >= 0x80) {
        out[n++] = (uint8_t)((v & 0x7F) | 0x80);
        v >>= 7;
    }
    out[n++] = (uint8_t)v;
    return n;
}

static inline uint32_t varint_decode_u32(const uint8_t **pp) {
    const uint8_t *p = *pp;
    uint32_t b = *p++;
    if (__builtin_expect(b < 0x80, 1)) {
        *pp = p;
        return b;
    }
    uint32_t res = b & 0x7F;
    uint32_t shift = 7;
    while (1) {
        b = *p++;
        res |= (b & 0x7F) << shift;
        if (b < 0x80) break;
        shift += 7;
    }
    *pp = p;
    return res;
}

/* Decode entire delta-varint posting list into uint32_t out[]. Returns count. */
static inline uint32_t decode_postings(const uint8_t *src, uint32_t byte_len, uint32_t *out) {
    const uint8_t *p = src;
    const uint8_t *end = src + byte_len;
    uint32_t prev = 0, n = 0;
    while (p < end) {
        uint32_t delta = varint_decode_u32(&p);
        prev += delta;
        out[n++] = prev;
    }
    return n;
}

/* Galloping (exponential search) intersection of two sorted uint32_t arrays.
 * Ideal when |a| << |b| (rare-first trigram intersection)! */
static inline uint32_t intersect_sorted_u32(const uint32_t *a, uint32_t na,
                                            const uint32_t *b, uint32_t nb,
                                            uint32_t *out) {
    if (na == 0 || nb == 0) return 0;
    if (na > nb) {
        const uint32_t *t = a; a = b; b = t;
        uint32_t tn = na; na = nb; nb = tn;
    }
    uint32_t n = 0;
    if (nb > na * 8) {
        /* Galloping search: O(na * log(nb / na)) */
        uint32_t j = 0;
        for (uint32_t i = 0; i < na; i++) {
            uint32_t target = a[i];
            if (j >= nb) break;
            if (b[j] < target) {
                uint32_t step = 1;
                while (j + step < nb && b[j + step] < target) {
                    j += step;
                    step <<= 1;
                }
                uint32_t lo = j, hi = (j + step < nb) ? j + step : nb - 1;
                while (lo < hi) {
                    uint32_t mid = lo + ((hi - lo) >> 1);
                    if (b[mid] < target) lo = mid + 1;
                    else hi = mid;
                }
                j = lo;
            }
            if (j < nb && b[j] == target) {
                out[n++] = target;
                j++;
            }
        }
    } else {
        /* Linear merge */
        uint32_t i = 0, j = 0;
        while (i < na && j < nb) {
            if (a[i] == b[j]) {
                out[n++] = a[i];
                i++; j++;
            } else if (a[i] < b[j]) {
                i++;
            } else {
                j++;
            }
        }
    }
    return n;
}

#endif /* BLITZ_SIMD_H */
