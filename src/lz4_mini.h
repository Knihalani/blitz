#ifndef BLITZ_LZ4_MINI_H
#define BLITZ_LZ4_MINI_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* =========================================================================
 * Frontier 3: Zero-Dependency Inline LZ4 Block Codec (for 4 KiB Chunk Arena)
 * Pure C, ~100 lines, >2 GB/s decompression into L1 scratch.
 * ========================================================================= */

static inline uint32_t lz4_rd32(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4); return v;
}
static inline uint16_t lz4_rd16(const uint8_t *p) {
    uint16_t v; memcpy(&v, p, 2); return v;
}
static inline void lz4_wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* Compress src[0..src_len) into dst[0..dst_cap). Returns compressed size, or 0 on overflow. */
static inline size_t lz4_mini_compress(const uint8_t *src, size_t src_len,
                                       uint8_t *dst, size_t dst_cap) {
    uint32_t htab[8192];
    memset(htab, 0, sizeof(htab));
    const uint8_t *ip = src, *anchor = src;
    const uint8_t *iend = src + src_len;
    const uint8_t *mflimit = (src_len > 12) ? (iend - 12) : src;
    const uint8_t *matchlimit = (src_len > 5) ? (iend - 5) : src;
    uint8_t *op = dst, *oend = dst + dst_cap;

    if (src_len > 12) {
        ip++;
        while (ip < mflimit) {
            uint32_t seq = lz4_rd32(ip);
            uint32_t h = (seq * 2654435761U) >> 19;
            const uint8_t *ref = src + htab[h];
            htab[h] = (uint32_t)(ip - src);
            size_t dist = (size_t)(ip - ref);
            if (dist == 0 || dist > 65535 || lz4_rd32(ref) != seq) {
                ip++;
                continue;
            }
            /* Emit literal run + match */
            size_t lit_len = (size_t)(ip - anchor);
            if (op + 1 + lit_len + (lit_len / 255) + 8 >= oend) return 0;
            uint8_t *tok = op++;
            if (lit_len >= 15) {
                *tok = 0xF0;
                size_t rem = lit_len - 15;
                while (rem >= 255) { *op++ = 255; rem -= 255; }
                *op++ = (uint8_t)rem;
            } else {
                *tok = (uint8_t)(lit_len << 4);
            }
            memcpy(op, anchor, lit_len);
            op += lit_len;
            lz4_wr16(op, (uint16_t)dist);
            op += 2;

            ip += 4; ref += 4;
            const uint8_t *mstart = ip;
            while (ip < matchlimit && *ip == *ref) { ip++; ref++; }
            size_t mlen = (size_t)(ip - mstart);
            if (mlen >= 15) {
                *tok |= 0x0F;
                size_t rem = mlen - 15;
                while (rem >= 255) { if (op >= oend) return 0; *op++ = 255; rem -= 255; }
                if (op >= oend) return 0;
                *op++ = (uint8_t)rem;
            } else {
                *tok |= (uint8_t)mlen;
            }
            anchor = ip;
        }
    }
    /* Final literals */
    size_t last_lit = (size_t)(iend - anchor);
    if (op + 1 + last_lit + (last_lit / 255) + 2 > oend) return 0;
    uint8_t *tok = op++;
    if (last_lit >= 15) {
        *tok = 0xF0;
        size_t rem = last_lit - 15;
        while (rem >= 255) { *op++ = 255; rem -= 255; }
        *op++ = (uint8_t)rem;
    } else {
        *tok = (uint8_t)(last_lit << 4);
    }
    memcpy(op, anchor, last_lit);
    op += last_lit;
    return (size_t)(op - dst);
}

/* Decompress LZ4 block src[0..src_len) into dst[0..dst_cap). Returns decompressed bytes, or 0 on error. */
static inline size_t lz4_mini_decompress(const uint8_t *src, size_t src_len,
                                         uint8_t *dst, size_t dst_cap) {
    const uint8_t *ip = src, *iend = src + src_len;
    uint8_t *op = dst, *oend = dst + dst_cap;
    while (ip < iend) {
        uint8_t tok = *ip++;
        size_t lit_len = (size_t)(tok >> 4);
        if (lit_len == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                lit_len += s;
            } while (s == 255);
        }
        if (ip + lit_len > iend || op + lit_len > oend) return 0;
        memcpy(op, ip, lit_len);
        ip += lit_len;
        op += lit_len;
        if (ip >= iend) break;

        if (ip + 2 > iend) return 0;
        uint16_t off = lz4_rd16(ip);
        ip += 2;
        if (off == 0 || (size_t)(op - dst) < off) return 0;
        const uint8_t *ref = op - off;

        size_t mlen = (size_t)(tok & 0x0F) + 4;
        if ((tok & 0x0F) == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                mlen += s;
            } while (s == 255);
        }
        if (op + mlen > oend) return 0;
        if (off >= mlen) {
            memcpy(op, ref, mlen);
        } else if (off >= 8) {
            size_t k = 0;
            for (; k + 8 <= mlen; k += 8) memcpy(op + k, ref + k, 8);
            for (; k < mlen; k++) op[k] = ref[k];
        } else {
            for (size_t k = 0; k < mlen; k++) op[k] = ref[k];
        }
        op += mlen;
    }
    return (size_t)(op - dst);
}

#endif /* BLITZ_LZ4_MINI_H */
