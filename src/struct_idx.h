#ifndef BLITZ_STRUCT_IDX_H
#define BLITZ_STRUCT_IDX_H

#include "simd.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

/* =========================================================================
 * Frontier 2: SIMDJSON-style PCLMULQDQ Stage-1 Structural Indexer
 * Classifies 64 bytes/iter using AVX2 + PCLMULQDQ carryless-multiply
 * prefix-XOR for branchless quote/string masks in JSON, RFC-4180 CSV,
 * and source-code lexing.
 * ========================================================================= */

/* Compute bitmask of odd-length backslash escapes in a 64-byte block.
 * Bit i is 1 iff byte i is escaped by an odd number of preceding '\'. */
static inline uint64_t sidx_escaped_mask64(uint64_t bs_bits, uint64_t *prev_escaped) {
    uint64_t prev = *prev_escaped;
    if (bs_bits == 0) {
        *prev_escaped = 0;
        return prev;
    }
    uint64_t start_edges = bs_bits & ~(bs_bits << 1);
    uint64_t even_start_mask = 0x5555555555555555ULL;
    uint64_t odd_start_mask  = 0xAAAAAAAAAAAAAAAAULL;
    uint64_t even_starts = start_edges & even_start_mask;
    uint64_t odd_starts  = start_edges & odd_start_mask;
    uint64_t even_carries = bs_bits + even_starts;
    uint64_t odd_carries;
    bool overflow = __builtin_add_overflow(bs_bits, odd_starts, &odd_carries);
    odd_carries |= prev;
    uint64_t even_carry_ends = even_carries & ~bs_bits;
    uint64_t odd_carry_ends  = odd_carries  & ~bs_bits;
    uint64_t escaped = (even_carry_ends & odd_start_mask) | (odd_carry_ends & even_start_mask);
    /* If the last byte is a backslash with an odd run, carry into next block */
    *prev_escaped = (overflow || ((even_carries < bs_bits) && (bs_bits >> 63))) ? 1ULL : 0ULL;
    return escaped;
}

/* Compute 64-byte in-string mask using PCLMULQDQ prefix-XOR (`simd_prefix_xor`).
 * Bit i is 1 iff byte i is inside quotes (including opening quote, excluding closing quote). */
static inline uint64_t sidx_string_mask64(const uint8_t *block, uint64_t *prev_in_str,
                                          uint64_t *prev_escaped, bool backslash_escapes) {
    uint64_t quotes = simd_eq_mask64(block, '"');
    if (backslash_escapes) {
        uint64_t bs = simd_eq_mask64(block, '\\');
        uint64_t esc = sidx_escaped_mask64(bs, prev_escaped);
        quotes &= ~esc;
    }
    uint64_t in_str = simd_prefix_xor(quotes) ^ *prev_in_str;
    *prev_in_str = (uint64_t)((int64_t)in_str >> 63); /* sign-extend bit 63 to all 64 bits */
    return in_str;
}

/* RFC-4180 compliant SIMD CSV/TSV row splitter (handles quoted commas & "" escapes).
 * Returns number of columns extracted. Pointers point directly into `line` (zero-copy);
 * surrounding quotes are stripped from the returned slice. */
static inline int sidx_csv_split_row(const char *line, size_t len, char delim,
                                     const char **cols, size_t *clens, int max_cols) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
    int nc = 0;
    size_t start = 0;
    uint64_t prev_in = 0, prev_esc = 0;
    size_t i = 0;
    while (i + 64 <= len && nc < max_cols - 1) {
        const uint8_t *blk = (const uint8_t *)(line + i);
        uint64_t in_q = sidx_string_mask64(blk, &prev_in, &prev_esc, false);
        uint64_t delims = simd_eq_mask64(blk, (uint8_t)delim) & ~in_q;
        while (delims && nc < max_cols - 1) {
            int bit = __builtin_ctzll(delims);
            delims &= delims - 1;
            size_t pos = i + (size_t)bit;
            const char *cs = line + start;
            size_t cl = pos - start;
            if (cl >= 2 && cs[0] == '"' && cs[cl - 1] == '"') { cs++; cl -= 2; }
            cols[nc] = cs; clens[nc] = cl; nc++;
            start = pos + 1;
        }
        i += 64;
    }
    bool in_q = (prev_in != 0);
    for (; i < len && nc < max_cols - 1; i++) {
        if (line[i] == '"') {
            if (in_q && i + 1 < len && line[i + 1] == '"') { i++; continue; }
            in_q = !in_q;
        } else if (line[i] == delim && !in_q) {
            const char *cs = line + start;
            size_t cl = i - start;
            if (cl >= 2 && cs[0] == '"' && cs[cl - 1] == '"') { cs++; cl -= 2; }
            cols[nc] = cs; clens[nc] = cl; nc++;
            start = i + 1;
        }
    }
    if (nc < max_cols) {
        const char *cs = line + start;
        size_t cl = len - start;
        if (cl >= 2 && cs[0] == '"' && cs[cl - 1] == '"') { cs++; cl -= 2; }
        cols[nc] = cs; clens[nc] = cl; nc++;
    }
    return nc;
}

/* Strict depth-aware JSON object field extractor with dot-path support (e.g. "user.address.city").
 * Never collides with nested keys of the same name! Returns true if found. */
static inline bool sidx_json_get_path(const char *s, size_t len, const char *dotpath,
                                      char *out, size_t out_cap) {
    if (!s || !dotpath || !dotpath[0] || out_cap == 0) return false;
    const char *seg = dotpath;
    const char *cur = s;
    size_t clen = len;

    while (seg && *seg) {
        const char *dot = strchr(seg, '.');
        size_t slen = dot ? (size_t)(dot - seg) : strlen(seg);

        /* Advance to opening '{' */
        size_t p = 0;
        while (p < clen && (cur[p] == ' ' || cur[p] == '\t' || cur[p] == '\r' || cur[p] == '\n')) p++;
        if (p >= clen || cur[p] != '{') return false;
        p++;

        bool found = false;
        int depth = 1;
        while (p < clen && depth > 0) {
            while (p < clen && (cur[p] == ' ' || cur[p] == '\t' || cur[p] == '\r' || cur[p] == '\n' || cur[p] == ',')) p++;
            if (p >= clen) break;
            if (cur[p] == '}') { depth--; p++; break; }
            if (cur[p] != '"') { p++; continue; }

            /* Parse key string */
            size_t ks = p + 1;
            p++;
            while (p < clen && cur[p] != '"') {
                if (cur[p] == '\\' && p + 1 < clen) p += 2;
                else p++;
            }
            size_t ke = p;
            if (p < clen) p++; /* skip closing '"' */
            while (p < clen && (cur[p] == ' ' || cur[p] == '\t' || cur[p] == '\r' || cur[p] == '\n')) p++;
            if (p >= clen || cur[p] != ':') continue;
            p++;
            while (p < clen && (cur[p] == ' ' || cur[p] == '\t' || cur[p] == '\r' || cur[p] == '\n')) p++;

            /* Locate value span (respecting nested {}/[] and strings) */
            size_t vs = p, ve = p;
            if (p < clen && cur[p] == '"') {
                p++;
                while (p < clen && cur[p] != '"') {
                    if (cur[p] == '\\' && p + 1 < clen) p += 2;
                    else p++;
                }
                if (p < clen) p++;
                ve = p;
            } else if (p < clen && (cur[p] == '{' || cur[p] == '[')) {
                int vd = 0;
                bool in_s = false;
                while (p < clen) {
                    char c = cur[p++];
                    if (in_s) {
                        if (c == '\\' && p < clen) p++;
                        else if (c == '"') in_s = false;
                    } else {
                        if (c == '"') in_s = true;
                        else if (c == '{' || c == '[') vd++;
                        else if (c == '}' || c == ']') { vd--; if (vd == 0) break; }
                    }
                }
                ve = p;
            } else {
                while (p < clen && cur[p] != ',' && cur[p] != '}' && cur[p] != ']' &&
                       cur[p] != ' ' && cur[p] != '\t' && cur[p] != '\r' && cur[p] != '\n') p++;
                ve = p;
            }

            if (depth == 1 && (ke - ks) == slen && memcmp(cur + ks, seg, slen) == 0) {
                cur = cur + vs;
                clen = ve - vs;
                found = true;
                break;
            }
        }
        if (!found) return false;
        seg = dot ? dot + 1 : NULL;
    }

    /* Strip surrounding quotes on final string scalar */
    if (clen >= 2 && cur[0] == '"' && cur[clen - 1] == '"') { cur++; clen -= 2; }
    size_t n = clen < out_cap - 1 ? clen : out_cap - 1;
    memcpy(out, cur, n);
    out[n] = '\0';
    return true;
}

#endif /* BLITZ_STRUCT_IDX_H */
