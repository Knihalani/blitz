#ifndef BLITZ_ROARING_H
#define BLITZ_ROARING_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#endif

/* =========================================================================
 * Frontier 3: Roaring 16-Bit Chunk Containers (AVX2 vpand 256 chunks/cycle)
 * + AVX2 SwissTable 16-way H2 Control-Byte Probing
 * ========================================================================= */

/* 65,536-bit dense Roaring container (8 KiB = 1024 x uint64_t = 256 x __m256i) */
typedef struct __attribute__((aligned(32))) {
    uint64_t bits[1024];
} RoaringDense;

static inline void roaring_set(RoaringDense *r, uint16_t id) {
    r->bits[id >> 6] |= 1ULL << (id & 63);
}

static inline bool roaring_test(const RoaringDense *r, uint16_t id) {
    return (r->bits[id >> 6] & (1ULL << (id & 63))) != 0;
}

/* Intersect two 65,536-bit Roaring containers at 256 chunks/cycle via AVX2 vpand.
 * Returns number of surviving bits (popcnt). */
static inline uint32_t roaring_and_avx2(RoaringDense *dst, const RoaringDense *a,
                                        const RoaringDense *b) {
    uint32_t pop = 0;
#ifdef __AVX2__
    for (int i = 0; i < 1024; i += 4) {
        __m256i va = _mm256_load_si256((const __m256i *)(a->bits + i));
        __m256i vb = _mm256_load_si256((const __m256i *)(b->bits + i));
        __m256i vc = _mm256_and_si256(va, vb);
        _mm256_store_si256((__m256i *)(dst->bits + i), vc);
        pop += (uint32_t)__builtin_popcountll(dst->bits[i + 0]);
        pop += (uint32_t)__builtin_popcountll(dst->bits[i + 1]);
        pop += (uint32_t)__builtin_popcountll(dst->bits[i + 2]);
        pop += (uint32_t)__builtin_popcountll(dst->bits[i + 3]);
    }
#else
    for (int i = 0; i < 1024; i++) {
        uint64_t v = a->bits[i] & b->bits[i];
        dst->bits[i] = v;
        pop += (uint32_t)__builtin_popcountll(v);
    }
#endif
    return pop;
}

/* Extract set bits from RoaringDense into sorted uint32_t output array. */
static inline uint32_t roaring_extract(const RoaringDense *r, uint32_t base_hi,
                                       uint32_t *out, uint32_t cap) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < 1024 && n < cap; i++) {
        uint64_t w = r->bits[i];
        while (w && n < cap) {
            uint32_t bit = (uint32_t)__builtin_ctzll(w);
            w &= w - 1;
            out[n++] = base_hi | (i << 6) | bit;
        }
    }
    return n;
}

/* AVX2/SSE2 SwissTable 16-way parallel H2 control-byte probe (1 cache line!)
 * ctrl points to 16 control bytes; h2 is 7-bit tag (0x00..0x7F), 0x80 = EMPTY. */
static inline uint16_t swiss_match_h2(const uint8_t ctrl[16], uint8_t h2) {
#if defined(__AVX2__) || defined(__SSE2__)
    __m128i g = _mm_loadu_si128((const __m128i *)ctrl);
    __m128i t = _mm_set1_epi8((char)h2);
    return (uint16_t)_mm_movemask_epi8(_mm_cmpeq_epi8(g, t));
#else
    uint16_t m = 0;
    for (int i = 0; i < 16; i++) {
        if (ctrl[i] == h2) m |= (uint16_t)(1U << i);
    }
    return m;
#endif
}

#endif /* BLITZ_ROARING_H */
