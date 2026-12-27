#ifndef BLITZ_BP32_H
#define BLITZ_BP32_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* =========================================================================
 * BLZ8 Wave B: BP32 Bit-Packed Delta Posting Codec
 * Encodes sorted monotonic uint32_t chunk IDs in 32-element bit-packed blocks:
 *   - 1 header byte = bit_width w (0..32)
 *   - ceil(32 * w / 8) = 4 * w bytes of tightly packed w-bit deltas
 *   - Tail (<32 remaining) encoded with standard 7-bit LEB128 varint
 * Compresses typical trigram/ident postings 2x-3.5x smaller than varint!
 * ========================================================================= */

static inline size_t bp32_varint_enc(uint32_t v, uint8_t *out) {
    size_t n = 0;
    while (v >= 0x80U) { out[n++] = (uint8_t)((v & 0x7FU) | 0x80U); v >>= 7; }
    out[n++] = (uint8_t)v;
    return n;
}

static inline size_t bp32_varint_dec(const uint8_t *in, uint32_t *v_out) {
    uint32_t v = 0;
    size_t shift = 0, n = 0;
    for (;;) {
        uint8_t b = in[n++];
        v |= (uint32_t)(b & 0x7FU) << shift;
        if (!(b & 0x80U)) break;
        shift += 7;
    }
    *v_out = v;
    return n;
}

/* Encode `count` sorted uint32_t IDs into `out` (caller ensures cap >= count*5 + 32).
 * Returns exact bytes written. */
static inline size_t bp32_encode_sorted(const uint32_t *ids, uint32_t count, uint8_t *out) {
    size_t pos = 0;
    uint32_t prev = 0;
    uint32_t i = 0;
    uint32_t deltas[32];

    while (i + 32U <= count) {
        uint32_t or_all = 0;
        for (uint32_t k = 0; k < 32U; k++) {
            uint32_t id = ids[i + k];
            uint32_t d = (i + k == 0) ? id : (id - prev);
            deltas[k] = d;
            or_all |= d;
            prev = id;
        }
        uint8_t w = or_all ? (uint8_t)(32 - __builtin_clz(or_all)) : 0;
        out[pos++] = w;
        if (w > 0) {
            uint32_t nbytes = (uint32_t)w * 4U;
            memset(out + pos, 0, nbytes);
            uint64_t bitpos = 0;
            for (uint32_t k = 0; k < 32U; k++) {
                uint64_t val = deltas[k];
                size_t byte_i = (size_t)(bitpos >> 3);
                unsigned bit_off = (unsigned)(bitpos & 7U);
                uint64_t acc = val << bit_off;
                /* Write up to 5 bytes safely (nbytes + slack covered by caller cap) */
                out[pos + byte_i]     |= (uint8_t)(acc);
                if (byte_i + 1 < nbytes) out[pos + byte_i + 1] |= (uint8_t)(acc >> 8);
                if (byte_i + 2 < nbytes) out[pos + byte_i + 2] |= (uint8_t)(acc >> 16);
                if (byte_i + 3 < nbytes) out[pos + byte_i + 3] |= (uint8_t)(acc >> 24);
                if (byte_i + 4 < nbytes) out[pos + byte_i + 4] |= (uint8_t)(acc >> 32);
                bitpos += w;
            }
            pos += nbytes;
        }
        i += 32U;
    }
    while (i < count) {
        uint32_t id = ids[i];
        uint32_t d = (i == 0) ? id : (id - prev);
        pos += bp32_varint_enc(d, out + pos);
        prev = id;
        i++;
    }
    return pos;
}

/* Decode `count` sorted uint32_t IDs from `in` into `out_ids`. Returns bytes read. */
static inline size_t bp32_decode_sorted(const uint8_t *in, uint32_t count, uint32_t *out_ids) {
    size_t pos = 0;
    uint32_t prev = 0;
    uint32_t i = 0;

    while (i + 32U <= count) {
        uint8_t w = in[pos++];
        if (w == 0) {
            for (uint32_t k = 0; k < 32U; k++) out_ids[i + k] = prev;
        } else {
            uint32_t nbytes = (uint32_t)w * 4U;
            uint64_t mask = (w == 32U) ? 0xFFFFFFFFULL : ((1ULL << w) - 1ULL);
            uint64_t bitpos = 0;
            const uint8_t *blk = in + pos;
            for (uint32_t k = 0; k < 32U; k++) {
                size_t byte_i = (size_t)(bitpos >> 3);
                unsigned bit_off = (unsigned)(bitpos & 7U);
                uint64_t raw = (uint64_t)blk[byte_i];
                if (byte_i + 1 < nbytes) raw |= (uint64_t)blk[byte_i + 1] << 8;
                if (byte_i + 2 < nbytes) raw |= (uint64_t)blk[byte_i + 2] << 16;
                if (byte_i + 3 < nbytes) raw |= (uint64_t)blk[byte_i + 3] << 24;
                if (byte_i + 4 < nbytes) raw |= (uint64_t)blk[byte_i + 4] << 32;
                uint32_t d = (uint32_t)((raw >> bit_off) & mask);
                prev = (i + k == 0) ? d : (prev + d);
                out_ids[i + k] = prev;
                bitpos += w;
            }
            pos += nbytes;
        }
        i += 32U;
    }
    while (i < count) {
        uint32_t d = 0;
        pos += bp32_varint_dec(in + pos, &d);
        prev = (i == 0) ? d : (prev + d);
        out_ids[i++] = prev;
    }
    return pos;
}

#endif /* BLITZ_BP32_H */
