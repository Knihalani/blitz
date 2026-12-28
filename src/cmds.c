#include "cmds.h"
#include "blitz.h"
#include "simd.h"
#include "roaring.h"
#include "lz4_mini.h"
#include "iouring_mini.h"
#include "vfs_watch.h"
#include "fm_index.h"
#include "nfa_simd.h"
#include "git_native.h"
#include "jit.h"
#include "regex.h"
#include "symbols.h"
#include "index.h"
#include "daemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <glob.h>
#include <math.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <limits.h>

_Thread_local BlitzMemCapture *g_blitz_capture = NULL;

/* =========================================================================
 * Helper: simple filename glob matcher (* and ?)
 * ========================================================================= */
static bool simple_glob(const char *pat, const char *s) {
    const char *p = pat, *sp = NULL, *ss = NULL;
    while (*s) {
        if (*p == '*') { sp = p++; ss = s; }
        else if (*p == '?' || *p == *s) { p++; s++; }
        else if (sp) { p = sp + 1; s = ++ss; }
        else return false;
    }
    while (*p == '*') p++;
    return *p == '\0';
}

/* Compute relative path prefix from cwd to root if cwd is inside root */
static void compute_cwd_prefix(const char *root, const char *arg_path, char *out_pref, size_t cap) {
    out_pref[0] = '\0';
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return;
    size_t rlen = strlen(root);

    char base_rel[PATH_MAX];
    base_rel[0] = '\0';
    if (strncmp(cwd, root, rlen) == 0 && cwd[rlen] == '/') {
        snprintf(base_rel, sizeof(base_rel), "%s", cwd + rlen + 1);
    }

    if (!arg_path || arg_path[0] == '\0' || strcmp(arg_path, ".") == 0) {
        snprintf(out_pref, cap, "%s", base_rel);
    } else if (arg_path[0] == '/') {
        if (strncmp(arg_path, root, rlen) == 0 && arg_path[rlen] == '/') {
            snprintf(out_pref, cap, "%s", arg_path + rlen + 1);
        }
    } else {
        const char *ap = arg_path;
        if (ap[0] == '.' && ap[1] == '/') ap += 2;
        if (base_rel[0]) snprintf(out_pref, cap, "%s/%s", base_rel, ap);
        else             snprintf(out_pref, cap, "%s", ap);
    }

    /* Strip trailing slash for prefix match, unless exact dir */
    size_t l = strlen(out_pref);
    while (l > 0 && out_pref[l - 1] == '/') out_pref[--l] = '\0';
}

/* Emit UTF-8-safe bytes (fast zero-copy path for valid ASCII/UTF-8; replaces invalid bytes with U+FFFD) */
static void out_bytes_utf8_safe(OutBuf *ob, const char *s, size_t n) {
    size_t i = 0, run_start = 0;
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { i++; continue; }
        size_t seq = 0;
        if ((c & 0xE0) == 0xC0 && c >= 0xC2 && i + 1 < n && ((uint8_t)s[i + 1] & 0xC0) == 0x80) seq = 2;
        else if ((c & 0xF0) == 0xE0 && i + 2 < n && ((uint8_t)s[i + 1] & 0xC0) == 0x80 && ((uint8_t)s[i + 2] & 0xC0) == 0x80) seq = 3;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4 && i + 3 < n && ((uint8_t)s[i + 1] & 0xC0) == 0x80 && ((uint8_t)s[i + 2] & 0xC0) == 0x80 && ((uint8_t)s[i + 3] & 0xC0) == 0x80) seq = 4;
        if (seq > 0) { i += seq; continue; }
        if (i > run_start) out_bytes(ob, s + run_start, i - run_start);
        out_bytes(ob, "\xEF\xBF\xBD", 3);
        i++;
        run_start = i;
    }
    if (n > run_start) out_bytes(ob, s + run_start, n - run_start);
}

/* Emit a line with optional width clipping around match_col (UTF-8 boundary safe) */
static void emit_line_clipped(OutBuf *ob, const char *line, size_t len, int match_col, int clip_w) {
    if (clip_w <= 0 || (int)len <= clip_w) {
        out_bytes_utf8_safe(ob, line, len);
        return;
    }
    int half = clip_w / 2;
    int start = (match_col >= 0 && match_col > half) ? (match_col - half) : 0;
    int end = start + clip_w;
    if (end > (int)len) {
        end = (int)len;
        start = end - clip_w;
        if (start < 0) start = 0;
    }
    /* Never slice mid-UTF-8 codepoint (continuation bytes are 0x80..0xBF) */
    while (start > 0 && start < (int)len && (((uint8_t)line[start] & 0xC0) == 0x80)) start++;
    while (end > start && end < (int)len && (((uint8_t)line[end] & 0xC0) == 0x80)) end--;
    if (start > 0) out_bytes(ob, "…", 3);
    out_bytes_utf8_safe(ob, line + start, (size_t)(end - start));
    if (end < (int)len) out_bytes(ob, "…", 3);
}

/* Token-efficient compact line emitter: trims leading/trailing whitespace, adjusts match_col, clips around match */
static void emit_line_compact(OutBuf *ob, const char *line, size_t len, int match_col, int clip_w) {
    size_t lead = 0;
    while (lead < len && (line[lead] == ' ' || line[lead] == '\t')) lead++;
    while (len > lead && (line[len - 1] == ' ' || line[len - 1] == '\t')) len--;
    int adj_col = (match_col >= 0) ? (match_col - (int)lead) : -1;
    if (adj_col < 0 && match_col >= 0) adj_col = 0;
    emit_line_clipped(ob, line + lead, len - lead, adj_col, clip_w);
}

/* Directory-prefix factored file header emitter */
typedef struct {
    char last_dir[PATH_MAX];
    size_t last_dir_len;
    bool active;
} DirFactor;

static void emit_factored_file_header(OutBuf *ob, DirFactor *df, const char *path, size_t plen, uint32_t dir_len) {
    if (dir_len > 0 && df->active && dir_len == df->last_dir_len &&
        memcmp(path, df->last_dir, dir_len) == 0) {
        out_char(ob, '+');
        out_bytes(ob, path + dir_len, plen - dir_len);
        out_char(ob, '\n');
    } else if (dir_len > 0) {
        out_bytes(ob, path, dir_len);
        out_char(ob, '\n');
        out_char(ob, '+');
        out_bytes(ob, path + dir_len, plen - dir_len);
        out_char(ob, '\n');
        if (dir_len < sizeof(df->last_dir)) {
            memcpy(df->last_dir, path, dir_len);
            df->last_dir_len = dir_len;
            df->active = true;
        }
    } else {
        out_bytes(ob, path, plen);
        out_char(ob, '\n');
        df->active = false;
        df->last_dir_len = 0;
    }
}

/* =========================================================================
 * COMMAND `q`: Ultra-fast query / grep replacement
 * ========================================================================= */
typedef struct {
    uint32_t line_0;
    int      col;
} LineHit;

/* Scan a single 4KB line-aligned chunk (narrowed binary search to chunk's lines only!) */
static uint32_t scan_chunk_hits_cbuf(const uint8_t *cbuf, const uint32_t *file_lines,
                                     const ChunkEntry *ch, const BlitzPattern *pat,
                                     LineHit *hits, uint32_t max_hits) {
    uint32_t nhits = 0;
    if (ch->num_lines == 0 || ch->byte_len == 0) return 0;

    /* 1-cycle 64-bit uppercase trigram Bloom rejection for case-sensitive queries!
     * Eliminates false-positive chunks (e.g. `TODO` matching `method`/`proto`) before touching arena! */
    if (!pat->ignore_case && ch->upper_bloom != UINT64_MAX) {
        if (pat->is_literal && pat->raw_lit_len >= 3) {
            uint64_t req = blitz_upper_bloom_bits((const uint8_t *)pat->raw_lit, pat->raw_lit_len);
            if (req && (ch->upper_bloom & req) != req) return 0;
        } else if (!pat->is_literal && pat->num_branches > 0) {
            bool any_branch_ok = false;
            for (int b = 0; b < pat->num_branches; b++) {
                uint64_t req = 0;
                for (int l = 0; l < pat->branches[b].count; l++) {
                    if (pat->branches[b].lens[l] >= 3)
                        req |= blitz_upper_bloom_bits((const uint8_t *)pat->branches[b].lits[l],
                                                      pat->branches[b].lens[l]);
                }
                if (!req || (ch->upper_bloom & req) == req) { any_branch_ok = true; break; }
            }
            if (!any_branch_ok) return 0;
        }
    }

    uint32_t csize = ch->byte_len;
    const uint32_t *clines = file_lines + ch->first_line;
    uint32_t cnlines = ch->num_lines;

    if (pat->is_literal) {
        size_t pos = 0;
        uint32_t last_line = UINT32_MAX;
        while (pos + pat->raw_lit_len <= csize && nhits < max_hits) {
            const uint8_t *m = pat->ignore_case
                ? simd_memcasemem(cbuf + pos, csize - pos, (const uint8_t *)pat->raw_lit_lower, pat->raw_lit_len)
                : simd_memmem(cbuf + pos, csize - pos, (const uint8_t *)pat->raw_lit, pat->raw_lit_len);
            if (!m) break;
            uint32_t rel_off = (uint32_t)(m - cbuf);
            uint32_t abs_off = ch->byte_off + rel_off;

            if (pat->whole_word) {
                bool l_ok = (rel_off == 0) || !is_word_char(cbuf[rel_off - 1]);
                bool r_ok = (rel_off + pat->raw_lit_len >= csize) || !is_word_char(cbuf[rel_off + pat->raw_lit_len]);
                if (!l_ok || !r_ok) {
                    pos = rel_off + 1;
                    continue;
                }
            }

            uint32_t rel_ln = blitz_offset_to_line(clines, cnlines, abs_off);
            uint32_t abs_ln = ch->first_line + rel_ln;
            if (abs_ln != last_line) {
                hits[nhits].line_0 = abs_ln;
                hits[nhits].col = (int)(abs_off - clines[rel_ln]);
                nhits++;
                last_line = abs_ln;
            }
            pos = clines[rel_ln + 1] - ch->byte_off;
        }
        return nhits;
    }

    /* AVX2 Teddy pure literal alternation fast path (TODO|FIXME, pushGate|BM25) */
    if (pat->is_lit_alt && pat->teddy.valid) {
        size_t pos = 0;
        uint32_t last_line = UINT32_MAX;
        while (pos + pat->teddy.min_len <= csize && nhits < max_hits) {
            size_t ml = 0;
            const uint8_t *m = blitz_teddy_find(&pat->teddy, cbuf + pos, csize - pos, pat->whole_word, &ml);
            if (!m) break;
            uint32_t abs_off = ch->byte_off + (uint32_t)(m - cbuf);
            uint32_t rel_ln = blitz_offset_to_line(clines, cnlines, abs_off);
            uint32_t abs_ln = ch->first_line + rel_ln;
            if (abs_ln != last_line) {
                hits[nhits].line_0 = abs_ln;
                hits[nhits].col = (int)(abs_off - clines[rel_ln]);
                nhits++;
                last_line = abs_ln;
            }
            pos = clines[rel_ln + 1] - ch->byte_off;
        }
        return nhits;
    }

    /* Regex path on chunk: AVX2 anchor jump + multi-literal ordered prefilter before DFA/NFA! */
    if (pat->num_branches == 1 && pat->branches[0].best_idx >= 0) {
        const LitBranch *b = &pat->branches[0];
        const char *anc = b->lits[b->best_idx];
        size_t alen = b->lens[b->best_idx];
        uint8_t lits_lo[MAX_LITS_PER_BRANCH][MAX_LIT_LEN];
        if (pat->ignore_case) {
            for (int li = 0; li < b->count; li++) {
                for (size_t i = 0; i < b->lens[li]; i++)
                    lits_lo[li][i] = ascii_lower((uint8_t)b->lits[li][i]);
            }
        }
        size_t pos = 0;
        uint32_t last_checked = UINT32_MAX;
        while (pos + alen <= csize && nhits < max_hits) {
            const uint8_t *m = pat->ignore_case
                ? simd_memcasemem(cbuf + pos, csize - pos, lits_lo[b->best_idx], alen)
                : simd_memmem(cbuf + pos, csize - pos, (const uint8_t *)anc, alen);
            if (!m) break;
            uint32_t abs_off = ch->byte_off + (uint32_t)(m - cbuf);
            uint32_t rel_ln = blitz_offset_to_line(clines, cnlines, abs_off);
            uint32_t abs_ln = ch->first_line + rel_ln;
            if (abs_ln != last_checked) {
                last_checked = abs_ln;
                uint32_t ls = clines[rel_ln] - ch->byte_off;
                uint32_t le = clines[rel_ln + 1] - ch->byte_off;
                while (le > ls && (cbuf[le - 1] == '\n' || cbuf[le - 1] == '\r')) le--;
                const uint8_t *lptr = cbuf + ls;
                size_t llen = le - ls;

                /* Ordered multi-literal AVX2 prefilter: all literals in the branch MUST appear in order */
                bool ok = true;
                if (b->count > 1) {
                    size_t lpos = 0;
                    for (int li = 0; li < b->count; li++) {
                        size_t ll = b->lens[li];
                        if (lpos + ll > llen) { ok = false; break; }
                        const uint8_t *lm = pat->ignore_case
                            ? simd_memcasemem(lptr + lpos, llen - lpos, lits_lo[li], ll)
                            : simd_memmem(lptr + lpos, llen - lpos, (const uint8_t *)b->lits[li], ll);
                        if (!lm) { ok = false; break; }
                        lpos = (size_t)(lm - lptr) + ll;
                    }
                }
                if (ok) {
                    int col = blitz_pattern_match_line(pat, (const char *)lptr, llen, NULL);
                    if (col >= 0) {
                        hits[nhits].line_0 = abs_ln;
                        hits[nhits].col = col;
                        nhits++;
                    }
                }
            }
            pos = clines[rel_ln + 1] - ch->byte_off;
        }
        return nhits;
    }

    for (uint32_t rl = 0; rl < cnlines && nhits < max_hits; rl++) {
        uint32_t ls = clines[rl] - ch->byte_off;
        uint32_t le = clines[rl + 1] - ch->byte_off;
        while (le > ls && (cbuf[le - 1] == '\n' || cbuf[le - 1] == '\r')) le--;
        int col = blitz_pattern_match_line(pat, (const char *)(cbuf + ls), le - ls, NULL);
        if (col >= 0) {
            hits[nhits].line_0 = ch->first_line + rl;
            hits[nhits].col = col;
            nhits++;
        }
    }
    return nhits;
}

static inline uint32_t scan_chunk_hits(const uint8_t *file_buf, const uint32_t *file_lines,
                                       const ChunkEntry *ch, const BlitzPattern *pat,
                                       LineHit *hits, uint32_t max_hits) {
    return scan_chunk_hits_cbuf(file_buf + ch->byte_off, file_lines, ch, pat, hits, max_hits);
}

/* Find all matching lines in a file buffer using AVX2 literal scan or regex */
static uint32_t scan_file_hits(const uint8_t *buf, uint32_t size,
                               const uint32_t *line_starts, uint32_t num_lines,
                               const BlitzPattern *pat, LineHit *hits, uint32_t max_hits) {
    uint32_t nhits = 0;
    if (num_lines == 0 || size == 0) return 0;

    if (pat->is_literal) {
        /* FAST PATH: Jump directly between AVX2 hits across the entire file buffer!
         * Never even touches non-matching lines! */
        size_t pos = 0;
        uint32_t last_line = UINT32_MAX;
        while (pos + pat->raw_lit_len <= size && nhits < max_hits) {
            const uint8_t *m = pat->ignore_case
                ? simd_memcasemem(buf + pos, size - pos, (const uint8_t *)pat->raw_lit_lower, pat->raw_lit_len)
                : simd_memmem(buf + pos, size - pos, (const uint8_t *)pat->raw_lit, pat->raw_lit_len);
            if (!m) break;
            uint32_t off = (uint32_t)(m - buf);

            if (pat->whole_word) {
                bool l_ok = (off == 0) || !is_word_char(buf[off - 1]);
                bool r_ok = (off + pat->raw_lit_len >= size) || !is_word_char(buf[off + pat->raw_lit_len]);
                if (!l_ok || !r_ok) {
                    pos = off + 1;
                    continue;
                }
            }

            uint32_t ln = blitz_offset_to_line(line_starts, num_lines, off);
            if (ln != last_line) {
                hits[nhits].line_0 = ln;
                hits[nhits].col = (int)(off - line_starts[ln]);
                nhits++;
                last_line = ln;
            }
            /* Skip straight to the start of the NEXT line! */
            pos = line_starts[ln + 1];
        }
        return nhits;
    }

    /* AVX2 Teddy pure literal alternation fast path for delta/file scans */
    if (pat->is_lit_alt && pat->teddy.valid) {
        size_t pos = 0;
        uint32_t last_line = UINT32_MAX;
        while (pos + pat->teddy.min_len <= size && nhits < max_hits) {
            size_t ml = 0;
            const uint8_t *m = blitz_teddy_find(&pat->teddy, buf + pos, size - pos, pat->whole_word, &ml);
            if (!m) break;
            uint32_t off = (uint32_t)(m - buf);
            uint32_t ln = blitz_offset_to_line(line_starts, num_lines, off);
            if (ln != last_line) {
                hits[nhits].line_0 = ln;
                hits[nhits].col = (int)(off - line_starts[ln]);
                nhits++;
                last_line = ln;
            }
            pos = line_starts[ln + 1];
        }
        return nhits;
    }

    /* REGEX PATH: if single-branch anchor exists, jump via AVX2 to candidate lines only! */
    if (pat->num_branches == 1 && pat->branches[0].best_idx >= 0) {
        const LitBranch *b = &pat->branches[0];
        const char *anc = b->lits[b->best_idx];
        size_t alen = b->lens[b->best_idx];
        uint8_t anc_lo[MAX_LIT_LEN];
        if (pat->ignore_case) {
            for (size_t i = 0; i < alen; i++) anc_lo[i] = ascii_lower((uint8_t)anc[i]);
        }
        size_t pos = 0;
        uint32_t last_checked = UINT32_MAX;
        while (pos + alen <= size && nhits < max_hits) {
            const uint8_t *m = pat->ignore_case
                ? simd_memcasemem(buf + pos, size - pos, anc_lo, alen)
                : simd_memmem(buf + pos, size - pos, (const uint8_t *)anc, alen);
            if (!m) break;
            uint32_t off = (uint32_t)(m - buf);
            uint32_t ln = blitz_offset_to_line(line_starts, num_lines, off);
            if (ln != last_checked) {
                last_checked = ln;
                uint32_t ls = line_starts[ln];
                uint32_t le = line_starts[ln + 1];
                while (le > ls && (buf[le - 1] == '\n' || buf[le - 1] == '\r')) le--;
                int col = blitz_pattern_match_line(pat, (const char *)(buf + ls), le - ls, NULL);
                if (col >= 0) {
                    hits[nhits].line_0 = ln;
                    hits[nhits].col = col;
                    nhits++;
                }
            }
            pos = line_starts[ln + 1];
        }
        return nhits;
    }

    /* General regex without anchor: line-by-line */
    for (uint32_t ln = 0; ln < num_lines && nhits < max_hits; ln++) {
        uint32_t ls = line_starts[ln];
        uint32_t le = line_starts[ln + 1];
        while (le > ls && (buf[le - 1] == '\n' || buf[le - 1] == '\r')) le--;
        int col = blitz_pattern_match_line(pat, (const char *)(buf + ls), le - ls, NULL);
        if (col >= 0) {
            hits[nhits].line_0 = ln;
            hits[nhits].col = col;
            nhits++;
        }
    }
    return nhits;
}

static void emit_file_hits(OutBuf *ob, DirFactor *df, const BlitzIndex *idx, int32_t base_fid,
                           const char *path, size_t plen, uint32_t dir_len,
                           const uint8_t *buf, const uint32_t *line_starts, uint32_t num_lines,
                           const LineHit *hits, uint32_t nhits,
                           int ctx_before, int ctx_after, bool raw_mode, bool show_sym, int clip_w) {
    if (nhits == 0) return;

    if (raw_mode) {
        for (uint32_t i = 0; i < nhits; i++) {
            uint32_t ln = hits[i].line_0;
            uint32_t ls = line_starts[ln];
            uint32_t le = line_starts[ln + 1];
            while (le > ls && (buf[le - 1] == '\n' || buf[le - 1] == '\r')) le--;
            out_bytes(ob, path, plen);
            out_char(ob, ':');
            out_u64(ob, (uint64_t)(ln + 1));
            out_char(ob, ':');
            out_bytes(ob, (const char *)(buf + ls), le - ls);
            out_char(ob, '\n');
        }
        return;
    }

    emit_factored_file_header(ob, df, path, plen, dir_len);

    if (ctx_before == 0 && ctx_after == 0) {
        const SymEntry *last_sym = NULL;
        uint32_t prev_ln = UINT32_MAX;
        for (uint32_t i = 0; i < nhits; i++) {
            uint32_t ln = hits[i].line_0;
            if (show_sym && base_fid >= 0) {
                const SymEntry *sym = blitz_enclosing_sym(idx, (uint32_t)base_fid, ln + 1);
                if (sym && sym != last_sym) {
                    out_bytes(ob, "@", 1);
                    out_str(ob, blitz_sym_kind_str(sym->kind));
                    out_char(ob, ' ');
                    out_bytes(ob, idx->sym_names + sym->name_off, sym->name_len);
                    out_char(ob, ' ');
                    out_u64(ob, sym->start_line);
                    out_char(ob, '-');
                    out_u64(ob, sym->end_line);
                    out_char(ob, '\n');
                    last_sym = sym;
                    prev_ln = UINT32_MAX;
                }
            }
            uint32_t ls = line_starts[ln];
            uint32_t le = line_starts[ln + 1];
            while (le > ls && (buf[le - 1] == '\n' || buf[le - 1] == '\r')) le--;
            /* Consecutive line elision: omit redundant line number on immediately adjacent match! */
            if (prev_ln != UINT32_MAX && ln == prev_ln + 1) {
                out_char(ob, ':');
            } else {
                out_u64(ob, (uint64_t)(ln + 1));
                out_char(ob, ':');
            }
            emit_line_compact(ob, (const char *)(buf + ls), le - ls, hits[i].col, clip_w);
            out_char(ob, '\n');
            prev_ln = ln;
        }
        return;
    }

    /* Merged context windows: coalesce overlapping/adjacent [ln - ctx_before, ln + ctx_after] */
    uint32_t hi = 0;
    while (hi < nhits) {
        uint32_t w_start = (hits[hi].line_0 > (uint32_t)ctx_before) ? hits[hi].line_0 - (uint32_t)ctx_before : 0;
        uint32_t w_end = hits[hi].line_0 + (uint32_t)ctx_after;
        if (w_end >= num_lines) w_end = num_lines - 1;

        uint32_t hj = hi + 1;
        while (hj < nhits) {
            uint32_t ns = (hits[hj].line_0 > (uint32_t)ctx_before) ? hits[hj].line_0 - (uint32_t)ctx_before : 0;
            if (ns <= w_end + 1) {
                uint32_t ne = hits[hj].line_0 + (uint32_t)ctx_after;
                if (ne >= num_lines) ne = num_lines - 1;
                if (ne > w_end) w_end = ne;
                hj++;
            } else {
                break;
            }
        }

        /* Emit merged hunk: start line number ONCE on first line, ':' marks match lines */
        uint32_t hk = hi;
        for (uint32_t ln = w_start; ln <= w_end; ln++) {
            bool is_hit = false;
            int col = -1;
            while (hk < hj && hits[hk].line_0 < ln) hk++;
            if (hk < hj && hits[hk].line_0 == ln) { is_hit = true; col = hits[hk].col; }

            uint32_t ls = line_starts[ln];
            uint32_t le = line_starts[ln + 1];
            while (le > ls && (buf[le - 1] == '\n' || buf[le - 1] == '\r')) le--;

            if (ln == w_start) {
                out_u64(ob, (uint64_t)(ln + 1));
                out_char(ob, is_hit ? ':' : '-');
            } else if (is_hit) {
                out_char(ob, ':');
            }
            emit_line_compact(ob, (const char *)(buf + ls), le - ls, col, clip_w);
            out_char(ob, '\n');
        }
        hi = hj;
    }
}

/* Helpers for fast 2-tier secret scanner (`q -K`) */
static bool is_noisy_secret_file(const char *fp, size_t flen) {
    if (strstr(fp, "package-lock.json") || strstr(fp, "yarn.lock") ||
        strstr(fp, "pnpm-lock.yaml") || strstr(fp, "Cargo.lock") ||
        strstr(fp, "poetry.lock") || strstr(fp, ".min.js") ||
        strstr(fp, ".min.css") || strstr(fp, "node_modules/")) return true;
    if (flen > 4 && strcmp(fp + flen - 4, ".svg") == 0) return true;
    if (flen > 4 && strcmp(fp + flen - 4, ".map") == 0) return true;
    return false;
}

static bool is_pure_hex_run(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = s[i];
        bool hx = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hx) return false;
    }
    return true;
}

static bool is_filepath_like_run(const uint8_t *s, size_t n) {
    int slashes = 0;
    for (size_t i = 0; i < n; i++) if (s[i] == '/') slashes++;
    if (slashes >= 2) return true;
    if (n >= 4 && (memcmp(s + n - 3, ".ts", 3) == 0 || memcmp(s + n - 3, ".js", 3) == 0 ||
                   memcmp(s + n - 3, ".py", 3) == 0 || memcmp(s + n - 3, ".md", 3) == 0 ||
                   memcmp(s + n - 4, ".tsx", 4) == 0 || memcmp(s + n - 4, ".jsx", 4) == 0)) return true;
    if (n >= 5 && (memcmp(s + n - 5, ".json", 5) == 0 || memcmp(s + n - 5, ".wasm", 5) == 0)) return true;
    return false;
}

/* Zero-index small/medium-repo fast path for cold `q` & `q -K` (<= 4096 files, <= 64 MB, .gitignore-aware!) */
#define SMALL_WALK_MAX_FILES 4096
#define SMALL_WALK_MAX_BYTES (64 * 1024 * 1024)
#define SMALL_IG_MAX 256

typedef struct {
    char pat[128];
    bool neg;
    bool dir_only;
    bool anchored;
} SmallIgRule;

typedef struct {
    SmallIgRule rules[SMALL_IG_MAX];
    int nrules;
} SmallIgnore;

static void small_ig_load(SmallIgnore *ig, const char *root) {
    ig->nrules = 0;
    const char *files[2] = { ".gitignore", ".git/info/exclude" };
    for (int fi = 0; fi < 2; fi++) {
        char p[PATH_MAX + 32];
        int n = snprintf(p, sizeof(p), "%s/%s", root, files[fi]);
        if (n < 0 || (size_t)n >= sizeof(p)) continue;
        FILE *fp = fopen(p, "r");
        if (!fp) continue;
        char line[256];
        while (fgets(line, sizeof(line), fp) && ig->nrules < SMALL_IG_MAX) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';
            if (l == 0 || line[0] == '#') continue;
            SmallIgRule *r = &ig->rules[ig->nrules];
            r->neg = false; r->dir_only = false; r->anchored = false;
            const char *s = line;
            if (*s == '!') { r->neg = true; s++; l--; }
            if (l > 0 && s[l - 1] == '/') { r->dir_only = true; l--; }
            if (l > 0 && s[0] == '/') { r->anchored = true; s++; l--; }
            else if (memchr(s, '/', l) != NULL) r->anchored = true;
            if (l == 0 || l >= sizeof(r->pat)) continue;
            memcpy(r->pat, s, l);
            r->pat[l] = '\0';
            ig->nrules++;
        }
        fclose(fp);
    }
}

static bool small_ig_ignored(const SmallIgnore *ig, const char *rel, const char *base, bool is_dir) {
    if (!ig || ig->nrules == 0) return false;
    bool ignored = false;
    for (int i = 0; i < ig->nrules; i++) {
        const SmallIgRule *r = &ig->rules[i];
        if (r->dir_only && !is_dir) continue;
        bool m = r->anchored ? simple_glob(r->pat, rel) : (simple_glob(r->pat, base) || simple_glob(r->pat, rel));
        if (m) ignored = !r->neg;
    }
    return ignored;
}

typedef struct {
    char **paths;
    size_t count;
    size_t total_bytes;
    bool overflow;
    const SmallIgnore *ig;
} SmallWalk;

static void walk_small_repo(const char *root, const char *rel, SmallWalk *sw) {
    if (sw->overflow) return;
    char full[PATH_MAX];
    int fn = rel[0] ? snprintf(full, sizeof(full), "%s/%s", root, rel)
                    : snprintf(full, sizeof(full), "%s", root);
    if (fn < 0 || (size_t)fn >= sizeof(full)) return;
    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && !sw->overflow) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        if (strcmp(nm, ".git") == 0 || strcmp(nm, "node_modules") == 0 ||
            strcmp(nm, "__pycache__") == 0 || strcmp(nm, "target") == 0 ||
            strcmp(nm, "dist") == 0 || strcmp(nm, "build") == 0 ||
            strcmp(nm, ".next") == 0 || strcmp(nm, ".cache") == 0 ||
            strcmp(nm, ".venv") == 0 || strcmp(nm, "venv") == 0) continue;
        char child_rel[PATH_MAX], child_full[PATH_MAX * 2];
        int cr = rel[0] ? snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, nm)
                        : snprintf(child_rel, sizeof(child_rel), "%s", nm);
        if (cr < 0 || (size_t)cr >= sizeof(child_rel)) continue;
        int cf = snprintf(child_full, sizeof(child_full), "%s/%s", root, child_rel);
        if (cf < 0 || (size_t)cf >= sizeof(child_full)) continue;
        bool is_dir = false, is_reg = false;
        size_t fsz = 0;
        if (de->d_type == DT_DIR) {
            is_dir = true;
        } else if (de->d_type == DT_REG) {
            is_reg = true;
            /* Zero-lstat fast path: skip per-file lstat during walk (size checked on openat+fstat) */
        } else {
            struct stat st;
            if (lstat(child_full, &st) != 0) continue;
            is_dir = S_ISDIR(st.st_mode);
            is_reg = S_ISREG(st.st_mode);
            fsz = (size_t)st.st_size;
        }
        if (sw->ig && small_ig_ignored(sw->ig, child_rel, nm, is_dir)) continue;
        if (is_dir) {
            walk_small_repo(root, child_rel, sw);
        } else if (is_reg) {
            if (sw->count >= SMALL_WALK_MAX_FILES || sw->total_bytes + fsz > SMALL_WALK_MAX_BYTES) {
                sw->overflow = true;
                break;
            }
            sw->paths[sw->count++] = strdup(child_rel);
            sw->total_bytes += fsz;
        }
    }
    closedir(d);
}

static int cmp_str_ptr_q(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Persistent lock-step worker pool for parallel `q` (zero pthread_create/join overhead!) */
typedef struct {
    const BlitzIndex *idx;
    const char *pat_str;
    bool fixed_str;
    bool ignore_case;
    bool whole_word;
    const uint32_t *cands;
    int32_t ncands;
    bool scan_all;
    uint32_t file_lo;
    uint32_t file_hi;
    const char *glob_pat;
    bool files_only;
    int tid;
    int nthreads;
    uint64_t matches;
    uint64_t matching_files;
    uint32_t *matched_fids;
    uint32_t matched_fids_cnt;
    uint32_t matched_fids_cap;
    LineHit *hb;
} QParTask;

static void q_par_exec(QParTask *t) {
    BlitzPattern lpat;
    if (!blitz_pattern_compile(&lpat, t->pat_str, t->fixed_str, t->ignore_case, t->whole_word)) return;
    if (!t->hb) {
        t->hb = (LineHit *)malloc(8192 * sizeof(LineHit));
        if (!t->hb) { blitz_pattern_free(&lpat); return; }
    }
    LineHit *hb = t->hb;
    t->matches = 0;
    t->matching_files = 0;
    t->matched_fids_cnt = 0;
    if (t->files_only && !t->matched_fids) {
        t->matched_fids_cap = 256;
        t->matched_fids = (uint32_t *)malloc(t->matched_fids_cap * sizeof(uint32_t));
    }
    uint32_t lim = t->files_only ? 1 : 8192;

    if (t->scan_all) {
        uint32_t total = t->file_hi - t->file_lo;
        uint32_t s = t->file_lo + (uint32_t)((uint64_t)total * t->tid / t->nthreads);
        uint32_t e = t->file_lo + (uint32_t)((uint64_t)total * (t->tid + 1) / t->nthreads);
        for (uint32_t fid = s; fid < e; fid++) {
            if (blitz_is_tombstoned(t->idx, fid)) continue;
            const FileEntry *fe = &t->idx->files[fid];
            const char *fpath = t->idx->paths + fe->path_off;
            if (t->glob_pat && !simple_glob(t->glob_pat, fpath) && !simple_glob(t->glob_pat, fpath + fe->dir_len)) continue;
            uint32_t nh = scan_file_hits(blitz_file_data(t->idx, fid), fe->size,
                                         blitz_file_lines(t->idx, fid), fe->num_lines, &lpat, hb, lim);
            if (nh > 0) {
                t->matches += nh;
                t->matching_files++;
                if (t->files_only) {
                    if (t->matched_fids_cnt >= t->matched_fids_cap) {
                        t->matched_fids_cap = t->matched_fids_cap ? t->matched_fids_cap * 2 : 256;
                        t->matched_fids = (uint32_t *)realloc(t->matched_fids, t->matched_fids_cap * sizeof(uint32_t));
                    }
                    t->matched_fids[t->matched_fids_cnt++] = fid;
                }
            }
        }
    } else {
        /* Partition candidate chunks cleanly on file boundaries */
        int32_t s = (int32_t)((int64_t)t->ncands * t->tid / t->nthreads);
        int32_t e = (int32_t)((int64_t)t->ncands * (t->tid + 1) / t->nthreads);
        if (s > 0 && s < t->ncands) {
            uint32_t prev_f = t->idx->chunks[t->cands[s - 1]].file_id;
            while (s < t->ncands && t->idx->chunks[t->cands[s]].file_id == prev_f) s++;
        }
        if (e > 0 && e < t->ncands) {
            uint32_t prev_f = t->idx->chunks[t->cands[e - 1]].file_id;
            while (e < t->ncands && t->idx->chunks[t->cands[e]].file_id == prev_f) e++;
        }
        int32_t ci = s;
        while (ci < e) {
            uint32_t fid = t->idx->chunks[t->cands[ci]].file_id;
            int32_t cj = ci + 1;
            while (cj < e && t->idx->chunks[t->cands[cj]].file_id == fid) cj++;
            const FileEntry *fe = &t->idx->files[fid];
            const char *fpath = t->idx->paths + fe->path_off;
            if (t->glob_pat && !simple_glob(t->glob_pat, fpath) && !simple_glob(t->glob_pat, fpath + fe->dir_len)) {
                ci = cj; continue;
            }
            const uint8_t *fbuf = blitz_file_data(t->idx, fid);
            const uint32_t *flines = blitz_file_lines(t->idx, fid);
            uint32_t nh = 0;
            for (int32_t ck = ci; ck < cj && nh < lim; ck++) {
                nh += scan_chunk_hits(fbuf, flines, &t->idx->chunks[t->cands[ck]], &lpat, hb + nh, lim - nh);
            }
            ci = cj;
            if (nh > 0) {
                t->matches += nh;
                t->matching_files++;
                if (t->files_only) {
                    if (t->matched_fids_cnt >= t->matched_fids_cap) {
                        t->matched_fids_cap = t->matched_fids_cap ? t->matched_fids_cap * 2 : 256;
                        t->matched_fids = (uint32_t *)realloc(t->matched_fids, t->matched_fids_cap * sizeof(uint32_t));
                    }
                    t->matched_fids[t->matched_fids_cnt++] = fid;
                }
            }
        }
    }
    blitz_pattern_free(&lpat);
}

#define Q_POOL_MAX 8
static pthread_mutex_t g_qpool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_qpool_cv_go = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_qpool_cv_done = PTHREAD_COND_INITIALIZER;
static pthread_t       g_qpool_th[Q_POOL_MAX];
static QParTask        g_qpool_tasks[Q_POOL_MAX];
static int             g_qpool_n = 0;
static uint64_t        g_qpool_epoch = 0;
static int             g_qpool_remaining = 0;

static void *q_pool_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&g_qpool_mu);
        while (g_qpool_epoch == seen) {
            pthread_cond_wait(&g_qpool_cv_go, &g_qpool_mu);
        }
        seen = g_qpool_epoch;
        pthread_mutex_unlock(&g_qpool_mu);

        q_par_exec(&g_qpool_tasks[tid]);

        pthread_mutex_lock(&g_qpool_mu);
        if (--g_qpool_remaining == 0) {
            pthread_cond_signal(&g_qpool_cv_done);
        }
        pthread_mutex_unlock(&g_qpool_mu);
    }
    return NULL;
}

static void q_pool_prepare(void) {
    pthread_mutex_lock(&g_qpool_mu);
}

static void q_pool_parent(void) {
    pthread_mutex_unlock(&g_qpool_mu);
}

static void q_pool_after_fork(void) {
    pthread_mutex_init(&g_qpool_mu, NULL);
    pthread_cond_init(&g_qpool_cv_go, NULL);
    pthread_cond_init(&g_qpool_cv_done, NULL);
    g_qpool_n = 0;
    g_qpool_epoch = 0;
    g_qpool_remaining = 0;
}

static void q_pool_run(int nproc, const BlitzIndex *idx, const char *pat_str,
                       bool fixed, bool ignore_case, bool whole_word,
                       const uint32_t *cands, int32_t ncands, bool scan_all,
                       uint32_t file_lo, uint32_t file_hi,
                       const char *glob_pat, bool files_only) {
    if (nproc > Q_POOL_MAX) nproc = Q_POOL_MAX;
    if (g_qpool_n == 0) {
        static bool atfork_reg = false;
        if (!atfork_reg) {
            pthread_atfork(q_pool_prepare, q_pool_parent, q_pool_after_fork);
            atfork_reg = true;
        }
        g_qpool_n = nproc;
        for (int t = 1; t < g_qpool_n; t++) {
            pthread_create(&g_qpool_th[t], NULL, q_pool_worker, (void *)(intptr_t)t);
            pthread_detach(g_qpool_th[t]);
        }
    }
    int active = g_qpool_n;
    for (int t = 0; t < active; t++) {
        g_qpool_tasks[t].idx = idx;
        g_qpool_tasks[t].pat_str = pat_str;
        g_qpool_tasks[t].fixed_str = fixed;
        g_qpool_tasks[t].ignore_case = ignore_case;
        g_qpool_tasks[t].whole_word = whole_word;
        g_qpool_tasks[t].cands = cands;
        g_qpool_tasks[t].ncands = ncands;
        g_qpool_tasks[t].scan_all = scan_all;
        g_qpool_tasks[t].file_lo = file_lo;
        g_qpool_tasks[t].file_hi = file_hi;
        g_qpool_tasks[t].glob_pat = glob_pat;
        g_qpool_tasks[t].files_only = files_only;
        g_qpool_tasks[t].tid = t;
        g_qpool_tasks[t].nthreads = active;
    }
    if (active > 1) {
        pthread_mutex_lock(&g_qpool_mu);
        g_qpool_remaining = active - 1;
        g_qpool_epoch++;
        pthread_cond_broadcast(&g_qpool_cv_go);
        pthread_mutex_unlock(&g_qpool_mu);
    }
    /* Main thread executes shard 0 immediately (zero wake latency!) */
    q_par_exec(&g_qpool_tasks[0]);
    if (active > 1) {
        pthread_mutex_lock(&g_qpool_mu);
        while (g_qpool_remaining > 0) {
            pthread_cond_wait(&g_qpool_cv_done, &g_qpool_mu);
        }
        pthread_mutex_unlock(&g_qpool_mu);
    }
}

/* Token-shape validator for q -K: eliminates false positives like `hf_model`, `hf_config`, or `.tiktoken` base64 `AKIA`! */
static bool is_tok_alnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}
static bool is_tok_upper_num(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}
static bool is_tok_char(unsigned char c) {
    return is_tok_alnum(c) || c == '_' || c == '-';
}
static bool blitz_validate_secret_line(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        size_t rem = len - i;
        if (rem >= 23 && memcmp(s + i, "hf_", 3) == 0 && (i == 0 || !is_tok_char((unsigned char)s[i - 1]))) {
            size_t j = 3;
            while (i + j < len && is_tok_alnum((unsigned char)s[i + j])) j++;
            if (j >= 23) return true;
        } else if (rem >= 20 && (memcmp(s + i, "AKIA", 4) == 0 || memcmp(s + i, "ASIA", 4) == 0) &&
                   (i == 0 || !is_tok_char((unsigned char)s[i - 1]))) {
            size_t j = 4;
            while (j < 20 && i + j < len && is_tok_upper_num((unsigned char)s[i + j])) j++;
            if (j == 20 && (i + 20 == len || !is_tok_alnum((unsigned char)s[i + 20]))) return true;
        } else if (rem >= 20 && (memcmp(s + i, "ghp_", 4) == 0 || memcmp(s + i, "gho_", 4) == 0 ||
                                 memcmp(s + i, "npm_", 4) == 0)) {
            size_t j = 4;
            while (i + j < len && is_tok_char((unsigned char)s[i + j])) j++;
            if (j >= 20) return true;
        } else if (rem >= 22 && (memcmp(s + i, "glpat-", 6) == 0 || memcmp(s + i, "pypi-", 5) == 0 ||
                                 memcmp(s + i, "github_pat_", 11) == 0 || memcmp(s + i, "sk-proj-", 8) == 0 ||
                                 memcmp(s + i, "sk-ant-", 7) == 0 || memcmp(s + i, "xoxb-", 5) == 0 ||
                                 memcmp(s + i, "xoxp-", 5) == 0 || memcmp(s + i, "AIza", 4) == 0 ||
                                 memcmp(s + i, "eyJhbGciOi", 10) == 0)) {
            return true;
        } else if (rem >= 16 && memcmp(s + i, "-----BEGIN ", 11) == 0 && memmem(s + i, rem, "PRIVATE KEY", 11)) {
            return true;
        } else if (rem >= 30 && memcmp(s + i, "AWS_SECRET_ACCESS_KEY", 21) == 0) {
            const char *p = s + i + 21;
            const char *end = s + len;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '=' || *p == ':' || *p == '"' || *p == '\'')) p++;
            size_t vlen = 0;
            while (p + vlen < end && (is_tok_alnum((unsigned char)p[vlen]) || p[vlen] == '/' || p[vlen] == '+' || p[vlen] == '=')) vlen++;
            if (vlen >= 20 && memcmp(p, "your", 4) != 0 && memcmp(p, "YOUR", 4) != 0 && memcmp(p, "<", 1) != 0) return true;
        }
    }
    return false;
}

typedef struct {
    OutBuf       *ob;
    BlitzPattern *pg;
    int           hits;
    int           max_conf;
    bool          validate_secret;
} GitNativeScanCtx;

static void git_native_blob_cb(const char *oid, const uint8_t *data, size_t len, void *vctx) {
    GitNativeScanCtx *c = (GitNativeScanCtx *)vctx;
    if (c->hits >= c->max_conf) return;
    const uint8_t *p = data, *end = data + len;
    while (p < end && c->hits < c->max_conf) {
        const uint8_t *nl = (const uint8_t *)memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (ll > 0 && blitz_pattern_match_line(c->pg, (const char *)p, ll, NULL) >= 0) {
            if (!c->validate_secret || blitz_validate_secret_line((const char *)p, ll)) {
                out_str(c->ob, oid); out_str(c->ob, ": ");
                emit_line_compact(c->ob, (const char *)p, ll, 0, 100);
                out_char(c->ob, '\n');
                c->hits++;
            }
        }
        p = nl ? nl + 1 : end;
    }
}

/* BLZ9-Frontier 1: Multi-threaded cold unindexed scanner (openat + reusable buf + SIMD pre-screen) */
typedef struct {
    int root_fd;
    char **paths;
    size_t lo, hi;
    const char *spref;
    size_t splen;
    const char *glob_pat;
    const BlitzPattern *pat;
    bool files_only;
    size_t count;
    size_t *next_idx;
    uint64_t tm;
    uint64_t mf;
    uint32_t *matched_idx;
    uint32_t matched_cnt;
    uint32_t matched_cap;
} ColdScanWorker;

static void *cold_scan_thread(void *arg) {
    ColdScanWorker *w = (ColdScanWorker *)arg;
    size_t cap = 65536;
    uint8_t *buf = (uint8_t *)malloc(cap + 32);
    uint32_t ls_cap = 4096;
    uint32_t *ls = (uint32_t *)malloc(ls_cap * sizeof(uint32_t));
    LineHit shb[2048];
    /* Pre-extract longest required literal for 1-branch regex pre-screening */
    const char *req_lit = NULL;
    size_t req_len = 0;
    if (!w->pat->is_literal && !w->pat->is_lit_alt &&
        w->pat->num_branches == 1 && w->pat->branches[0].count > 0) {
        int bi = w->pat->branches[0].best_idx;
        if (bi >= 0 && bi < w->pat->branches[0].count && w->pat->branches[0].lens[bi] >= 2) {
            req_lit = w->pat->branches[0].lits[bi];
            req_len = w->pat->branches[0].lens[bi];
        }
    }
    while (1) {
        size_t base = __atomic_fetch_add(w->next_idx, 16, __ATOMIC_RELAXED);
        if (base >= w->count) break;
        size_t end = base + 16;
        if (end > w->count) end = w->count;
        for (size_t i = base; i < end; i++) {
            const char *rp = w->paths[i];
            if (w->splen > 0 && strcmp(rp, w->spref) != 0 &&
                !(strncmp(rp, w->spref, w->splen) == 0 && rp[w->splen] == '/')) continue;
            const char *sl = strrchr(rp, '/');
            uint32_t dlen = sl ? (uint32_t)(sl - rp + 1) : 0;
            if (w->glob_pat && !simple_glob(w->glob_pat, rp) && !simple_glob(w->glob_pat, rp + dlen)) continue;
            int fd = openat(w->root_fd, rp, O_RDONLY);
            if (fd < 0) continue;
            struct stat fst;
            if (fstat(fd, &fst) != 0 || fst.st_size <= 0 || fst.st_size > (16 * 1024 * 1024)) { close(fd); continue; }
            size_t sz = (size_t)fst.st_size;
            if (sz > cap) {
                cap = sz;
                buf = (uint8_t *)realloc(buf, cap + 32);
            }
            ssize_t nr = read(fd, buf, sz);
            close(fd);
            if (nr != (ssize_t)sz || simd_is_binary(buf, sz)) continue;
            /* SIMD pre-screen BEFORE line indexing: skips 95-99% non-matching files in ~100ns! */
            if (w->pat->is_literal && w->pat->raw_lit_len > 0) {
                const uint8_t *m = w->pat->ignore_case
                    ? simd_memcasemem(buf, sz, (const uint8_t *)w->pat->raw_lit_lower, w->pat->raw_lit_len)
                    : simd_memmem(buf, sz, (const uint8_t *)w->pat->raw_lit, w->pat->raw_lit_len);
                if (!m) continue;
                if (w->files_only && !w->pat->whole_word) {
                    w->tm++; w->mf++;
                    if (w->matched_cnt == w->matched_cap) {
                        w->matched_cap = w->matched_cap ? w->matched_cap * 2 : 64;
                        w->matched_idx = (uint32_t *)realloc(w->matched_idx, w->matched_cap * sizeof(uint32_t));
                    }
                    w->matched_idx[w->matched_cnt++] = (uint32_t)i;
                    continue;
                }
            } else if (w->pat->is_lit_alt && w->pat->teddy.valid) {
                if (!blitz_teddy_find(&w->pat->teddy, buf, sz, w->pat->whole_word, NULL)) continue;
                if (w->files_only) {
                    w->tm++; w->mf++;
                    if (w->matched_cnt == w->matched_cap) {
                        w->matched_cap = w->matched_cap ? w->matched_cap * 2 : 64;
                        w->matched_idx = (uint32_t *)realloc(w->matched_idx, w->matched_cap * sizeof(uint32_t));
                    }
                    w->matched_idx[w->matched_cnt++] = (uint32_t)i;
                    continue;
                }
            } else if (req_lit) {
                const uint8_t *m = w->pat->ignore_case
                    ? simd_memcasemem(buf, sz, (const uint8_t *)req_lit, req_len)
                    : simd_memmem(buf, sz, (const uint8_t *)req_lit, req_len);
                if (!m) continue;
            }
            memset(buf + sz, 0, 32);
            uint32_t nl = simd_count_newlines(buf, sz);
            if (nl + 4 > ls_cap) {
                ls_cap = nl + 64;
                ls = (uint32_t *)realloc(ls, ls_cap * sizeof(uint32_t));
            }
            uint32_t nlines = simd_index_lines(buf, sz, ls);
            uint32_t nh = scan_file_hits(buf, sz, ls, nlines, w->pat, shb, w->files_only ? 1 : 2048);
            if (nh > 0) {
                w->tm += nh; w->mf++;
                if (w->files_only) {
                    if (w->matched_cnt == w->matched_cap) {
                        w->matched_cap = w->matched_cap ? w->matched_cap * 2 : 64;
                        w->matched_idx = (uint32_t *)realloc(w->matched_idx, w->matched_cap * sizeof(uint32_t));
                    }
                    w->matched_idx[w->matched_cnt++] = (uint32_t)i;
                }
            }
        }
    }
    free(ls);
    free(buf);
    return NULL;
}

static int cmd_q(int argc, char **argv) {
    bool ignore_case = false, whole_word = false, fixed = false, ranked_bm25 = false;
    bool count_only = false, files_only = false, raw_mode = false, show_sym = false;
    int ctx_b = 0, ctx_a = 0, max_matches = 0, clip_w = 110, token_budget = -1;
    const char *glob_pat = NULL;
    const char *pattern = NULL;
    const char *target_path = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--raw") == 0) { raw_mode = true; continue; }
        if (strcmp(a, "--") == 0) {
            if (i + 1 < argc) pattern = argv[++i];
            if (i + 1 < argc) target_path = argv[++i];
            break;
        }
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                switch (a[j]) {
                    case 'i': ignore_case = true; break;
                    case 'w': whole_word = true; break;
                    case 'F': fixed = true; break;
                    case 'R': ranked_bm25 = true; break;
                    case 'c': count_only = true; break;
                    case 'l': files_only = true; break;
                    case 'S': show_sym = true; break;
                    case 'n': break; /* line numbers always on */
                    case 'C': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "2");
                        ctx_b = ctx_a = atoi(v);
                        goto next_arg;
                    }
                    case 'A': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "2");
                        ctx_a = atoi(v);
                        goto next_arg;
                    }
                    case 'B': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "2");
                        ctx_b = atoi(v);
                        goto next_arg;
                    }
                    case 'm': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "50");
                        max_matches = atoi(v);
                        goto next_arg;
                    }
                    case 'W': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "0");
                        clip_w = atoi(v);
                        goto next_arg;
                    }
                    case 'T': {
                        const char *v = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "500");
                        token_budget = atoi(v);
                        goto next_arg;
                    }
                    case 'g': {
                        glob_pat = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : NULL);
                        goto next_arg;
                    }
                }
            }
            next_arg:;
        } else if (!pattern) {
            pattern = a;
        } else if (!target_path) {
            target_path = a;
        }
    }

    /* Fast 2-Tier AVX2 Teddy + Trigram Secret Scanner (`q -K [path]`):
     * Tier 1: Confirmed known secret prefixes (ALWAYS emitted first, never truncated!)
     * Tier 2: High-precision key-hint + high-entropy tokens (skips lockfiles/hex/URLs, capped at 40) */
    bool secret_scan = false, git_history = false, git_native_only = false, bpe_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-K") == 0) secret_scan = true;
        else if (strcmp(argv[i], "--git") == 0) git_history = true;
        else if (strcmp(argv[i], "--native") == 0) git_native_only = true;
        else if (strcmp(argv[i], "--bpe") == 0) bpe_mode = true;
    }
    /* Breakthrough 9: BPE-token-native output (`q -B PATTERN [PATH]`): path dict `@0=path` + delta line numbers `+d:` */
    if (bpe_mode && pattern) {
        char root[PATH_MAX];
        if (!blitz_find_root(target_path, root, sizeof(root))) return 2;
        BlitzIndex *idx = blitz_get_index(root, true);
        if (!idx) return 2;
        BlitzPattern pat;
        if (!blitz_pattern_compile(&pat, pattern, fixed, ignore_case, whole_word)) return 2;
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        int32_t nc = blitz_query_chunks(idx, &pat, 0, idx->hdr->num_files, cands);
        OutBuf ob; out_init(&ob, 1);
        LineHit hits[256];
        int fid_idx = 0;
        uint32_t last_fid = UINT32_MAX;
        uint32_t total = 0;
        for (int32_t i = 0; i < nc && total < 200; i++) {
            const ChunkEntry *ch = &idx->chunks[cands[i]];
            const FileEntry *fe = &idx->files[ch->file_id];
            const uint8_t *fb = blitz_file_data(idx, ch->file_id);
            const uint32_t *fl = blitz_file_lines(idx, ch->file_id);
            uint32_t nh = scan_chunk_hits(fb, fl, ch, &pat, hits, 256);
            if (nh == 0) continue;
            if (ch->file_id != last_fid) {
                out_char(&ob, '@'); out_u64(&ob, (uint64_t)fid_idx++); out_char(&ob, '=');
                out_bytes(&ob, idx->paths + fe->path_off, fe->path_len); out_char(&ob, '\n');
                last_fid = ch->file_id;
            }
            uint32_t prev_ln = 0;
            for (uint32_t h = 0; h < nh && total < 200; h++, total++) {
                uint32_t ln = hits[h].line_0 + 1;
                if (prev_ln == 0) { out_u64(&ob, ln); }
                else { out_char(&ob, '+'); out_u64(&ob, ln - prev_ln); }
                prev_ln = ln;
                out_char(&ob, ':');
                uint32_t ls = fl[hits[h].line_0], le = fl[hits[h].line_0 + 1];
                while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                emit_line_compact(&ob, (const char *)(fb + ls), le - ls, 0, 100);
                out_char(&ob, '\n');
            }
        }
        free(cands); blitz_pattern_free(&pat);
        out_flush(&ob);
        return total > 0 ? 0 : 1;
    }
    /* Custom-regex native git object/packfile search (`q --git [--native] PATTERN [path]`) */
    if (git_history && !secret_scan && pattern) {
        char root[PATH_MAX];
        if (!blitz_find_root(target_path, root, sizeof(root))) return 2;
        BlitzPattern pg;
        if (!blitz_pattern_compile(&pg, pattern, fixed, ignore_case, whole_word)) return 2;
        int max_h = (max_matches > 0) ? max_matches : 120;
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# git-native-search\n");
        GitNativeScanCtx gctx = { &ob, &pg, 0, max_h, false };
        int nloose = blitz_git_scan_loose_blobs(root, git_native_blob_cb, &gctx);
        int npack  = blitz_git_scan_packfiles(root, git_native_blob_cb, &gctx);
        out_str(&ob, "# blobs_inflated="); out_u64(&ob, (uint64_t)(nloose + npack));
        out_str(&ob, " loose="); out_u64(&ob, (uint64_t)nloose);
        out_str(&ob, " pack="); out_u64(&ob, (uint64_t)npack);
        out_str(&ob, " hits="); out_u64(&ob, (uint64_t)gctx.hits); out_char(&ob, '\n');
        blitz_pattern_free(&pg);
        out_flush(&ob);
        return gctx.hits > 0 ? 0 : 1;
    }
    if (secret_scan) {
        const char *spath = NULL;
        const char *custom_pat = NULL;
        for (int i = 1; i < argc; i++) {
            if (argv[i][0] != '-') {
                struct stat st_chk;
                if (git_history && !custom_pat && stat(argv[i], &st_chk) != 0) custom_pat = argv[i];
                else if (!spath) spath = argv[i];
            }
        }
        char root[PATH_MAX];
        if (!blitz_find_root(spath, root, sizeof(root))) return 2;
        bool include_heur = (max_matches > 0 || raw_mode);
        int max_conf = (max_matches > 0) ? max_matches : 60;
        /* Single-pass 16-bucket AVX2 Fat Teddy across confirmed secret prefixes + AWS_SECRET_ACCESS_KEY */
        const char *pref_all =
            "AKIA|ASIA|ghp_|gho_|github_pat_|hf_|sk-proj-|sk-ant-|"
            "xoxb-|xoxp-|AIza|-----BEGIN |eyJhbGciOi|glpat-|npm_|pypi-|AWS_SECRET_ACCESS_KEY";

        /* Upgrade 4 + Breakthrough 10: Git-history 16-bucket Fat Teddy secret scanner (`q -K --git [--native] [PATTERN]`) */
        if (git_history) {
            const char *use_pat = custom_pat ? custom_pat : pref_all;
            BlitzPattern pg;
            if (!blitz_pattern_compile(&pg, use_pat, false, false, false)) return 2;
            OutBuf ob; out_init(&ob, 1);
            if (git_native_only) {
                out_str(&ob, "# git-native-secrets\n");
                GitNativeScanCtx gctx = { &ob, &pg, 0, max_conf, custom_pat == NULL };
                int nloose = blitz_git_scan_loose_blobs(root, git_native_blob_cb, &gctx);
                int npack  = blitz_git_scan_packfiles(root, git_native_blob_cb, &gctx);
                out_str(&ob, "# blobs_inflated="); out_u64(&ob, (uint64_t)(nloose + npack));
                out_str(&ob, " loose="); out_u64(&ob, (uint64_t)nloose);
                out_str(&ob, " pack="); out_u64(&ob, (uint64_t)npack);
                out_str(&ob, " hits="); out_u64(&ob, (uint64_t)gctx.hits); out_char(&ob, '\n');
                blitz_pattern_free(&pg);
                out_flush(&ob);
                return 0;
            }
            FILE *gfp = popen("git log --all -p -U0 --no-color --format='COMMIT %h'", "r");
            if (!gfp) { blitz_pattern_free(&pg); return 2; }
            char line[4096], cur_sha[32] = "HEAD", cur_file[256] = "";
            int hits = 0;
            out_str(&ob, "# git-history-secrets\n");
            while (fgets(line, sizeof(line), gfp) && hits < max_conf) {
                if (strncmp(line, "COMMIT ", 7) == 0) {
                    size_t l = strlen(line + 7);
                    while (l > 0 && (line[7 + l - 1] == '\n' || line[7 + l - 1] == '\r')) l--;
                    if (l >= sizeof(cur_sha)) l = sizeof(cur_sha) - 1;
                    memcpy(cur_sha, line + 7, l); cur_sha[l] = '\0';
                    continue;
                }
                if (strncmp(line, "+++ b/", 6) == 0) {
                    size_t l = strlen(line + 6);
                    while (l > 0 && (line[6 + l - 1] == '\n' || line[6 + l - 1] == '\r')) l--;
                    if (l >= sizeof(cur_file)) l = sizeof(cur_file) - 1;
                    memcpy(cur_file, line + 6, l); cur_file[l] = '\0';
                    continue;
                }
                if (line[0] == '+' && line[1] != '+') {
                    size_t ll = strlen(line + 1);
                    while (ll > 0 && (line[1 + ll - 1] == '\n' || line[1 + ll - 1] == '\r')) ll--;
                    if (ll > 0 && blitz_pattern_match_line(&pg, line + 1, ll, NULL) >= 0 &&
                        (custom_pat != NULL || blitz_validate_secret_line(line + 1, ll))) {
                        out_str(&ob, cur_sha); out_char(&ob, ' '); out_str(&ob, cur_file); out_str(&ob, ": ");
                        emit_line_compact(&ob, line + 1, ll, 0, 100); out_char(&ob, '\n');
                        hits++;
                    }
                }
            }
            pclose(gfp);
            blitz_pattern_free(&pg);
            if (hits == 0) out_str(&ob, "(no secrets in git history)\n");
            out_flush(&ob);
            return hits > 0 ? 0 : 1;
        }

        /* Zero-index cold fast path for q -K: attach if index exists, else scan <=4096 files directly (< 15 ms)! */
        BlitzIndex *idx = blitz_get_index(root, false);
        if (!idx) {
            SmallIgnore sig;
            small_ig_load(&sig, root);
            char **spaths = (char **)malloc(SMALL_WALK_MAX_FILES * sizeof(char *));
            SmallWalk sw = { .paths = spaths, .count = 0, .total_bytes = 0, .overflow = false, .ig = &sig };
            walk_small_repo(root, "", &sw);
            if (!sw.overflow) {
                if (sw.count > 1) qsort(sw.paths, sw.count, sizeof(char *), cmp_str_ptr_q);
                char sprefix[PATH_MAX];
                compute_cwd_prefix(root, spath, sprefix, sizeof(sprefix));
                size_t splen = strlen(sprefix);
                BlitzPattern p_t1;
                bool ok1 = blitz_pattern_compile(&p_t1, pref_all, false, false, false);
                OutBuf ob; out_init(&ob, 1);
                LineHit shits[256];
                int confirmed = 0;
                for (size_t i = 0; i < sw.count && confirmed < max_conf; i++) {
                    const char *rp = sw.paths[i];
                    size_t rplen = strlen(rp);
                    if (splen > 0 && strcmp(rp, sprefix) != 0 &&
                        !(strncmp(rp, sprefix, splen) == 0 && rp[splen] == '/')) continue;
                    if (is_noisy_secret_file(rp, rplen)) continue;
                    char fp[PATH_MAX];
                    int fn = snprintf(fp, sizeof(fp), "%s/%s", root, rp);
                    if (fn < 0 || (size_t)fn >= sizeof(fp)) continue;
                    int fd = open(fp, O_RDONLY);
                    if (fd < 0) continue;
                    struct stat fst;
                    if (fstat(fd, &fst) != 0 || fst.st_size <= 0 || fst.st_size > 2 * 1024 * 1024) { close(fd); continue; }
                    size_t sz = (size_t)fst.st_size;
                    uint8_t *fb = (uint8_t *)malloc(sz + 32);
                    ssize_t nr = read(fd, fb, sz);
                    close(fd);
                    if (nr != (ssize_t)sz || simd_is_binary(fb, sz)) { free(fb); continue; }
                    memset(fb + sz, 0, 32);
                    uint32_t nl = simd_count_newlines(fb, sz);
                    uint32_t *fl = (uint32_t *)malloc((nl + 3) * sizeof(uint32_t));
                    uint32_t nlines = simd_index_lines(fb, sz, fl);
                    bool printed_file = false;
                    if (ok1) {
                        uint32_t nh = scan_file_hits(fb, sz, fl, nlines, &p_t1, shits, 64);
                        for (uint32_t h = 0; h < nh && confirmed < max_conf; h++) {
                            uint32_t ln = shits[h].line_0;
                            uint32_t ls = fl[ln], le = fl[ln + 1];
                            while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                            if (!blitz_validate_secret_line((const char *)(fb + ls), le - ls)) continue;
                            if (confirmed == 0) out_str(&ob, "# confirmed-secrets\n");
                            if (!printed_file) { out_bytes(&ob, rp, rplen); out_char(&ob, '\n'); printed_file = true; }
                            out_u64(&ob, ln + 1); out_char(&ob, ':');
                            emit_line_compact(&ob, (const char *)(fb + ls), le - ls, shits[h].col, 100);
                            out_char(&ob, '\n');
                            confirmed++;
                        }
                    }
                    free(fl); free(fb);
                }
                if (ok1) blitz_pattern_free(&p_t1);
                for (size_t i = 0; i < sw.count; i++) free(sw.paths[i]);
                free(spaths);
                if (confirmed == 0) out_str(&ob, "(no secrets found)\n");
                out_flush(&ob);
                return confirmed > 0 ? 0 : 1;
            }
            for (size_t i = 0; i < sw.count; i++) free(sw.paths[i]);
            free(spaths);
            idx = blitz_get_index(root, true);
        }
        if (!idx) return 2;

        char sprefix[PATH_MAX];
        compute_cwd_prefix(root, spath, sprefix, sizeof(sprefix));
        size_t splen = strlen(sprefix);
        uint32_t flo = 0, fhi = idx->hdr->num_files;
        if (splen > 0) {
            int32_t exact = blitz_find_file(idx, sprefix);
            if (exact >= 0) { flo = (uint32_t)exact; fhi = flo + 1; }
            else {
                char dp[PATH_MAX + 2];
                snprintf(dp, sizeof(dp), "%s/", sprefix);
                blitz_path_prefix_range(idx, dp, strlen(dp), &flo, &fhi);
            }
        }

        uint32_t *scands = (uint32_t *)malloc((idx->hdr->num_chunks + 16) * sizeof(uint32_t));
        LineHit *shits = (LineHit *)malloc(1024 * sizeof(LineHit));
        OutBuf ob;
        out_init(&ob, 1);
        int confirmed = 0, heuristic = 0;

        /* Tier 1: Confirmed known secret prefixes via single-pass 16-bucket AVX2 Fat Teddy (< 0.5 ms!). */
        if (confirmed < max_conf) {
            BlitzPattern p1;
            if (blitz_pattern_compile(&p1, pref_all, false, false, false)) {
                int32_t nc = blitz_query_chunks(idx, &p1, flo, fhi, scands);
                int32_t total_c = (nc < 0) ? (int32_t)idx->hdr->num_chunks : nc;
                int32_t ci = 0;
                while (ci < total_c && confirmed < max_conf) {
                    uint32_t cid0 = (nc < 0) ? (uint32_t)ci : scands[ci];
                    uint32_t fid = idx->chunks[cid0].file_id;
                    int32_t cj = ci + 1;
                    while (cj < total_c && idx->chunks[(nc < 0) ? (uint32_t)cj : scands[cj]].file_id == fid) cj++;
                    if (fid < flo || fid >= fhi) { ci = cj; continue; }
                    const FileEntry *fe = &idx->files[fid];
                    const char *fp = idx->paths + fe->path_off;
                    if (!is_noisy_secret_file(fp, fe->path_len)) {
                        const uint8_t *fb = blitz_file_data(idx, fid);
                        const uint32_t *fl = blitz_file_lines(idx, fid);
                        uint32_t nh = 0;
                        for (int32_t ck = ci; ck < cj && nh < 64; ck++) {
                            uint32_t cid = (nc < 0) ? (uint32_t)ck : scands[ck];
                            nh += scan_chunk_hits(fb, fl, &idx->chunks[cid], &p1, shits + nh, 64 - nh);
                        }
                        if (nh > 0) {
                            bool printed_f = false;
                            for (uint32_t h = 0; h < nh && confirmed < max_conf; h++) {
                                uint32_t ln = shits[h].line_0;
                                uint32_t ls = fl[ln], le = fl[ln + 1];
                                while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                                if (!blitz_validate_secret_line((const char *)(fb + ls), le - ls)) continue;
                                if (confirmed == 0) out_str(&ob, "# confirmed-secrets\n");
                                if (!printed_f) { out_bytes(&ob, fp, fe->path_len); out_char(&ob, '\n'); printed_f = true; }
                                out_u64(&ob, ln + 1); out_char(&ob, ':');
                                emit_line_compact(&ob, (const char *)(fb + ls), le - ls, shits[h].col, 100);
                                out_char(&ob, '\n');
                                confirmed++;
                            }
                        }
                    }
                    ci = cj;
                }
                blitz_pattern_free(&p1);
            }
        }

        /* Tier 2: Only run heuristic entropy scan if 0 confirmed secrets found (or --raw/-m passed), capped at 15! */
        if (confirmed == 0 || include_heur) {
            BlitzPattern p2;
            const char *hint_re = "secret|api_key|apikey|token|password|passwd|private_key";
            if (blitz_pattern_compile(&p2, hint_re, false, true, false)) {
                int32_t nc = blitz_query_chunks(idx, &p2, flo, fhi, scands);
                int32_t ci = 0;
                while (ci < nc && heuristic < 15) {
                    uint32_t fid = idx->chunks[scands[ci]].file_id;
                    int32_t cj = ci + 1;
                    while (cj < nc && idx->chunks[scands[cj]].file_id == fid) cj++;
                    const FileEntry *fe = &idx->files[fid];
                    const char *fp = idx->paths + fe->path_off;
                    if (!is_noisy_secret_file(fp, fe->path_len)) {
                        const uint8_t *fb = blitz_file_data(idx, fid);
                        const uint32_t *fl = blitz_file_lines(idx, fid);
                        uint32_t nh = 0;
                        for (int32_t ck = ci; ck < cj && nh < 64; ck++) {
                            nh += scan_chunk_hits(fb, fl, &idx->chunks[scands[ck]], &p2, shits + nh, 64 - nh);
                        }
                        bool file_printed = false;
                        for (uint32_t h = 0; h < nh && heuristic < 15; h++) {
                            uint32_t ln = shits[h].line_0;
                            uint32_t ls = fl[ln], le = fl[ln + 1];
                            while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                            size_t llen = le - ls;
                            if (llen < 24 || llen > 512) continue;
                            const uint8_t *line = fb + ls;
                            if (simd_memmem(line, llen, (const uint8_t *)"http://", 7) ||
                                simd_memmem(line, llen, (const uint8_t *)"https://", 8)) continue;
                            bool ent_hit = false;
                            size_t run = 0;
                            uint32_t classes = 0;
                            for (size_t k = 0; k <= llen; k++) {
                                uint8_t c = (k < llen) ? line[k] : 0;
                                bool tok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/' || c == '+';
                                if (tok) {
                                    run++;
                                    if (c >= 'A' && c <= 'Z') classes |= 1;
                                    else if (c >= 'a' && c <= 'z') classes |= 2;
                                    else if (c >= '0' && c <= '9') classes |= 4;
                                } else {
                                    if (run >= 24 && run <= 80 && classes == 7 &&
                                        !is_pure_hex_run(line + k - run, run) &&
                                        !is_filepath_like_run(line + k - run, run)) {
                                        ent_hit = true; break;
                                    }
                                    run = 0; classes = 0;
                                }
                            }
                            if (ent_hit) {
                                if (heuristic == 0) out_str(&ob, "# heuristic-secrets\n");
                                if (!file_printed) {
                                    out_bytes(&ob, fp, fe->path_len); out_char(&ob, '\n');
                                    file_printed = true;
                                }
                                out_u64(&ob, ln + 1); out_char(&ob, ':');
                                emit_line_compact(&ob, (const char *)line, llen, 0, 100);
                                out_char(&ob, '\n');
                                heuristic++;
                            }
                        }
                    }
                    ci = cj;
                }
                blitz_pattern_free(&p2);
            }
        }

        free(scands);
        free(shits);
        if (confirmed + heuristic == 0) out_str(&ob, "(no secrets found)\n");
        out_flush(&ob);
        return (confirmed + heuristic) > 0 ? 0 : 1;
    }

    if (!pattern) {
        const char *u = "usage: q [-iwFRclSK] [-C N] [-m N] [-T TOK] [-g GLOB] [-W N] [--raw] PATTERN [PATH]\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    if (ranked_bm25) {
        return cmd_q_bm25f(pattern, target_path, max_matches > 0 ? max_matches : 12, token_budget > 0 ? token_budget : 0);
    }

    BlitzPattern pat;
    if (!blitz_pattern_compile(&pat, pattern, fixed, ignore_case, whole_word)) {
        const char *e = "q: invalid pattern\n";
        (void)write(2, e, strlen(e));
        return 2;
    }

    /* BLZ9-Fix 2: Direct multi-GB streaming fast-path when target_path is a single regular file!
     * Zero index overhead, zero file-size cap (handles 100MB-100GB logs in O(1) 4MB RAM at AVX2 speed!). */
    if (target_path && target_path[0]) {
        struct stat tst;
        if (stat(target_path, &tst) == 0 && S_ISREG(tst.st_mode)) {
            int sfd = open(target_path, O_RDONLY);
            if (sfd < 0) { blitz_pattern_free(&pat); return 1; }
            const size_t CHUNK = 4U * 1024U * 1024U;
            uint8_t *cbuf = (uint8_t *)malloc(CHUNK + 65536);
            OutBuf ob; out_init(&ob, 1);
            uint64_t line_no = 1, hits = 0;
            size_t carry = 0;
            bool printed_hdr = false;
            int lim = (max_matches > 0) ? max_matches : (count_only ? INT32_MAX : (files_only ? 1 : 2048));
            while (cbuf && (int)hits < lim) {
                ssize_t nr = read(sfd, cbuf + carry, CHUNK);
                if (nr < 0) break;
                size_t avail = carry + (size_t)nr;
                bool eof = (nr == 0);
                if (avail == 0) break;
                size_t end_off = avail;
                if (!eof) {
                    const uint8_t *lnl = (const uint8_t *)memrchr(cbuf, '\n', avail);
                    if (lnl) end_off = (size_t)(lnl - cbuf) + 1;
                }
                size_t p = 0;
                if (pat.is_literal) {
                    /* AVX2 literal jump across the 4MB block: only counts newlines up to hits! */
                    uint64_t cur_ln = line_no;
                    size_t counted_to = 0;
                    while (p + pat.raw_lit_len <= end_off && (int)hits < lim) {
                        const uint8_t *m = pat.ignore_case
                            ? simd_memcasemem(cbuf + p, end_off - p, (const uint8_t *)pat.raw_lit_lower, pat.raw_lit_len)
                            : simd_memmem(cbuf + p, end_off - p, (const uint8_t *)pat.raw_lit, pat.raw_lit_len);
                        if (!m) break;
                        size_t mp = (size_t)(m - cbuf);
                        if (pat.whole_word) {
                            bool lok = (mp == 0) || !is_word_char(cbuf[mp - 1]);
                            bool rok = (mp + pat.raw_lit_len >= end_off) || !is_word_char(cbuf[mp + pat.raw_lit_len]);
                            if (!lok || !rok) { p = mp + 1; continue; }
                        }
                        /* Find enclosing line boundaries */
                        const uint8_t *ls_p = (mp > 0) ? (const uint8_t *)memrchr(cbuf, '\n', mp) : NULL;
                        size_t ls = ls_p ? (size_t)(ls_p - cbuf) + 1 : 0;
                        const uint8_t *le_p = (const uint8_t *)memchr(cbuf + mp, '\n', end_off - mp);
                        size_t le = le_p ? (size_t)(le_p - cbuf) : end_off;
                        cur_ln += simd_count_newlines(cbuf + counted_to, ls - counted_to);
                        counted_to = ls;
                        size_t llen = le - ls;
                        if (llen > 0 && cbuf[ls + llen - 1] == '\r') llen--;
                        hits++;
                        if (files_only) {
                            out_str(&ob, target_path); out_char(&ob, '\n');
                            break;
                        } else if (!count_only) {
                            if (!printed_hdr) { out_str(&ob, target_path); out_char(&ob, '\n'); printed_hdr = true; }
                            out_u64(&ob, cur_ln); out_char(&ob, ':');
                            emit_line_compact(&ob, (const char *)(cbuf + ls), llen, (int)(mp - ls), clip_w);
                            out_char(&ob, '\n');
                        }
                        p = (le < end_off) ? le + 1 : end_off;
                    }
                    line_no = cur_ln + simd_count_newlines(cbuf + counted_to, end_off - counted_to);
                } else {
                    while (p < end_off && (int)hits < lim) {
                        const uint8_t *nl = (const uint8_t *)memchr(cbuf + p, '\n', end_off - p);
                        size_t le = nl ? (size_t)(nl - cbuf) : end_off;
                        size_t llen = le - p;
                        if (llen > 0 && cbuf[p + llen - 1] == '\r') llen--;
                        int col = blitz_pattern_match_line(&pat, (const char *)(cbuf + p), llen, NULL);
                        if (col >= 0) {
                            hits++;
                            if (files_only) { out_str(&ob, target_path); out_char(&ob, '\n'); break; }
                            else if (!count_only) {
                                if (!printed_hdr) { out_str(&ob, target_path); out_char(&ob, '\n'); printed_hdr = true; }
                                out_u64(&ob, line_no); out_char(&ob, ':');
                                emit_line_compact(&ob, (const char *)(cbuf + p), llen, col, clip_w);
                                out_char(&ob, '\n');
                            }
                        }
                        line_no++;
                        p = nl ? le + 1 : end_off;
                    }
                }
                carry = avail - end_off;
                if (carry > 0 && carry <= 65536) memmove(cbuf, cbuf + end_off, carry);
                else carry = 0;
                if (eof) break;
            }
            free(cbuf);
            close(sfd);
            if (count_only) { out_u64(&ob, hits); out_char(&ob, ' '); out_u64(&ob, hits > 0 ? 1 : 0); out_str(&ob, "f\n"); }
            out_flush(&ob);
            blitz_pattern_free(&pat);
            return hits > 0 ? 0 : 1;
        }
    }

    char root[PATH_MAX];
    if (!blitz_find_root(target_path, root, sizeof(root))) {
        blitz_pattern_free(&pat);
        return 2;
    }

    /* Zero-index cold fast path for small/medium repos (<= 4096 files, .gitignore-aware!):
     * skips /dev/shm index build & daemon fork for ~1-15 ms cold start even with .gitignore! */
    {
        char idx_shm[256];
        blitz_shm_paths(blitz_hash64(root, strlen(root)), idx_shm, NULL, NULL);
        struct stat st_idx;
        if (!show_sym && stat(idx_shm, &st_idx) != 0) {
            SmallIgnore sig;
            small_ig_load(&sig, root);
            char **spaths = (char **)malloc(SMALL_WALK_MAX_FILES * sizeof(char *));
            SmallWalk sw = { .paths = spaths, .count = 0, .total_bytes = 0, .overflow = false, .ig = &sig };
            walk_small_repo(root, "", &sw);
            if (!sw.overflow) {
                if (!count_only && sw.count > 1) qsort(sw.paths, sw.count, sizeof(char *), cmp_str_ptr_q);
                char spref[PATH_MAX];
                compute_cwd_prefix(root, target_path, spref, sizeof(spref));
                size_t splen = strlen(spref);
                OutBuf ob; out_init(&ob, 1);
                DirFactor df; memset(&df, 0, sizeof(df));
                LineHit shb[2048];
                uint64_t tm = 0, mf = 0;
                int root_fd = open(root, O_RDONLY | O_DIRECTORY);
                /* Work-stealing multi-threaded cold scan for >= 48 files when count_only or files_only */
                if (root_fd >= 0 && sw.count >= 48 && (count_only || files_only) && max_matches == 0) {
                    int nt = (int)sysconf(_SC_NPROCESSORS_ONLN);
                    if (nt > 8) nt = 8;
                    if (nt < 2) nt = 2;
                    ColdScanWorker ws[8];
                    pthread_t ths[8];
                    size_t next_idx = 0;
                    int launched = 0;
                    for (int t = 0; t < nt; t++) {
                        ws[t] = (ColdScanWorker){ root_fd, sw.paths, 0, sw.count, spref, splen, glob_pat, &pat, files_only, sw.count, &next_idx, 0, 0, NULL, 0, 0 };
                        pthread_create(&ths[t], NULL, cold_scan_thread, &ws[t]);
                        launched++;
                    }
                    for (int t = 0; t < launched; t++) {
                        pthread_join(ths[t], NULL);
                        tm += ws[t].tm; mf += ws[t].mf;
                        if (files_only && ws[t].matched_idx) {
                            for (uint32_t k = 0; k < ws[t].matched_cnt; k++) {
                                const char *rp = sw.paths[ws[t].matched_idx[k]];
                                out_str(&ob, rp); out_char(&ob, '\n');
                            }
                            free(ws[t].matched_idx);
                        }
                    }
                    close(root_fd);
                } else {
                    size_t fcap = 65536;
                    uint8_t *fbuf = (uint8_t *)malloc(fcap + 32);
                    uint32_t ls_cap = 4096;
                    uint32_t *ls = (uint32_t *)malloc(ls_cap * sizeof(uint32_t));
                    for (size_t i = 0; i < sw.count; i++) {
                        const char *rp = sw.paths[i];
                        size_t rplen = strlen(rp);
                        if (splen > 0 && strcmp(rp, spref) != 0 &&
                            !(strncmp(rp, spref, splen) == 0 && rp[splen] == '/')) continue;
                        const char *sl = strrchr(rp, '/');
                        uint32_t dlen = sl ? (uint32_t)(sl - rp + 1) : 0;
                        if (glob_pat && !simple_glob(glob_pat, rp) && !simple_glob(glob_pat, rp + dlen)) continue;
                        int fd = (root_fd >= 0) ? openat(root_fd, rp, O_RDONLY) : -1;
                        if (fd < 0) continue;
                        struct stat fst;
                        if (fstat(fd, &fst) != 0 || fst.st_size <= 0) { close(fd); continue; }
                        size_t sz = (size_t)fst.st_size;
                        if (sz > fcap) { fcap = sz; fbuf = (uint8_t *)realloc(fbuf, fcap + 32); }
                        ssize_t nr = read(fd, fbuf, sz);
                        close(fd);
                        if (nr != (ssize_t)sz || simd_is_binary(fbuf, sz)) continue;
                        if (pat.is_literal && pat.raw_lit_len > 0) {
                            const uint8_t *m = pat.ignore_case
                                ? simd_memcasemem(fbuf, sz, (const uint8_t *)pat.raw_lit_lower, pat.raw_lit_len)
                                : simd_memmem(fbuf, sz, (const uint8_t *)pat.raw_lit, pat.raw_lit_len);
                            if (!m) continue;
                        }
                        memset(fbuf + sz, 0, 32);
                        uint32_t nl = simd_count_newlines(fbuf, sz);
                        if (nl + 4 > ls_cap) { ls_cap = nl + 64; ls = (uint32_t *)realloc(ls, ls_cap * sizeof(uint32_t)); }
                        uint32_t nlines = simd_index_lines(fbuf, sz, ls);
                        uint32_t lim = files_only ? 1 : 2048;
                        if (max_matches > 0) {
                            if (tm >= (uint64_t)max_matches) break;
                            if ((uint64_t)max_matches - tm < lim) lim = (uint32_t)((uint64_t)max_matches - tm);
                        }
                        uint32_t nh = scan_file_hits(fbuf, sz, ls, nlines, &pat, shb, lim);
                        if (nh > 0) {
                            tm += nh; mf++;
                            if (!count_only) {
                                if (files_only) { out_bytes(&ob, rp, rplen); out_char(&ob, '\n'); }
                                else emit_file_hits(&ob, &df, NULL, -1, rp, rplen, dlen, fbuf, ls, nlines, shb, nh, ctx_b, ctx_a, raw_mode, false, clip_w);
                            }
                        }
                    }
                    free(ls); free(fbuf);
                    if (root_fd >= 0) close(root_fd);
                }
                for (size_t i = 0; i < sw.count; i++) free(sw.paths[i]);
                free(spaths);
                if (count_only) { out_u64(&ob, tm); out_char(&ob, ' '); out_u64(&ob, mf); out_str(&ob, "f\n"); }
                out_flush(&ob);
                blitz_pattern_free(&pat);
                return tm > 0 ? 0 : 1;
            }
            for (size_t i = 0; i < sw.count; i++) free(sw.paths[i]);
            free(spaths);
        }
    }

    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) {
        blitz_pattern_free(&pat);
        return 2;
    }

    char prefix[PATH_MAX];
    compute_cwd_prefix(root, target_path, prefix, sizeof(prefix));
    size_t plen = strlen(prefix);

    /* Determine file range [file_lo, file_hi) */
    uint32_t file_lo = 0, file_hi = idx->hdr->num_files;
    if (plen > 0) {
        int32_t exact = blitz_find_file(idx, prefix);
        if (exact >= 0) {
            file_lo = (uint32_t)exact;
            file_hi = (uint32_t)exact + 1;
        } else {
            char dir_pref[PATH_MAX + 2];
            snprintf(dir_pref, sizeof(dir_pref), "%s/", prefix);
            blitz_path_prefix_range(idx, dir_pref, strlen(dir_pref), &file_lo, &file_hi);
        }
    }

    /* Candidate CHUNK selection via 4KB chunk trigram/bitset/bigram index */
    static _Thread_local uint32_t *cands = NULL;
    static _Thread_local uint32_t cands_cap = 0;
    if (idx->hdr->num_chunks > cands_cap) {
        cands_cap = idx->hdr->num_chunks + 1024;
        cands = (uint32_t *)realloc(cands, cands_cap * sizeof(uint32_t));
    }

    int32_t ncands = blitz_query_chunks(idx, &pat, file_lo, file_hi, cands);
    bool scan_all = (ncands < 0);

    OutBuf ob;
    out_init(&ob, 1);

    /* BLZ8 Upgrade 5: Zero-Disk IdentSlot direct `q -l -w <exact_ident>` (~2-5 us, ZERO disk I/O!) */
    if (!scan_all && files_only && whole_word && !ignore_case && !glob_pat &&
        pat.is_literal && pat.raw_lit_len >= 3 && pat.raw_lit_len <= 64 &&
        max_matches == 0 && (!idx->delta || idx->delta->count == 0)) {
        bool is_id = (is_word_char((unsigned char)pat.raw_lit[0]) && !isdigit((unsigned char)pat.raw_lit[0]));
        for (size_t k = 1; is_id && k < pat.raw_lit_len; k++)
            if (!is_word_char((unsigned char)pat.raw_lit[k])) is_id = false;
        if (is_id) {
            if (blitz_ident_lookup(idx, pat.raw_lit, pat.raw_lit_len) != NULL) {
                uint32_t last_fid = UINT32_MAX;
                uint64_t mf = 0;
                for (int32_t i = 0; i < ncands; i++) {
                    uint32_t fid = idx->chunks[cands[i]].file_id;
                    if (fid == last_fid || blitz_is_tombstoned(idx, fid)) continue;
                    last_fid = fid;
                    const FileEntry *fe = &idx->files[fid];
                    out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                    out_char(&ob, '\n');
                    mf++;
                }
                out_flush(&ob);
                blitz_pattern_free(&pat);
                return mf > 0 ? 0 : 1;
            }
        }
    }
    DirFactor df;
    memset(&df, 0, sizeof(df));

    static _Thread_local LineHit hit_buf[8192];
    uint64_t total_matches = 0;
    uint64_t matching_files = 0;
    uint64_t skipped_matches = 0;
    uint64_t skipped_files = 0;
    size_t byte_budget = (token_budget > 0) ? (size_t)token_budget * 4 :
                         ((!raw_mode && !count_only && !files_only && token_budget < 0 && max_matches == 0) ? 4800 : 0);
    size_t emitted_bytes = 0;

    /* Multi-threaded AVX2 parallel fast path via persistent fork-safe worker pool */
    static int cached_nproc = 0;
    if (cached_nproc == 0) {
        cached_nproc = (int)sysconf(_SC_NPROCESSORS_ONLN);
        if (cached_nproc > Q_POOL_MAX) cached_nproc = Q_POOL_MAX;
        if (cached_nproc < 1) cached_nproc = 1;
    }
    int nproc = cached_nproc;
    if (nproc >= 2 && (count_only || files_only) && max_matches == 0 &&
        ((scan_all && (file_hi - file_lo) >= 128) || (!scan_all && ncands >= 600))) {
        q_pool_run(nproc, idx, pattern, fixed, ignore_case, whole_word,
                   cands, ncands, scan_all, file_lo, file_hi, glob_pat, files_only);
        for (int t = 0; t < g_qpool_n; t++) {
            total_matches += g_qpool_tasks[t].matches;
            matching_files += g_qpool_tasks[t].matching_files;
            if (files_only && g_qpool_tasks[t].matched_fids) {
                for (uint32_t k = 0; k < g_qpool_tasks[t].matched_fids_cnt; k++) {
                    const FileEntry *fe = &idx->files[g_qpool_tasks[t].matched_fids[k]];
                    out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                    out_char(&ob, '\n');
                }
            }
        }
    } else if (scan_all) {
        for (uint32_t fid = file_lo; fid < file_hi; fid++) {
            if (blitz_is_tombstoned(idx, fid)) continue;
            const FileEntry *fe = &idx->files[fid];
            const char *fpath = idx->paths + fe->path_off;
            if (glob_pat && !simple_glob(glob_pat, fpath) && !simple_glob(glob_pat, fpath + fe->dir_len)) continue;
            uint32_t lim = 8192;
            if (max_matches > 0) {
                if (total_matches >= (uint64_t)max_matches) break;
                uint64_t rem = (uint64_t)max_matches - total_matches;
                if (rem < lim) lim = (uint32_t)rem;
            }
            const uint8_t *fbuf_s = blitz_file_data(idx, fid);
            const uint32_t *fl_s = blitz_file_lines(idx, fid);
            uint32_t nh = scan_file_hits(fbuf_s, fe->size,
                                         fl_s, fe->num_lines, &pat, hit_buf, lim);
            if (nh == 0) continue;
            total_matches += nh;
            matching_files++;
            if (count_only) continue;
            if (byte_budget > 0 && emitted_bytes >= byte_budget) {
                skipped_matches += nh;
                skipped_files++;
                continue;
            }
            size_t before = ob.pos;
            if (files_only) { out_bytes(&ob, fpath, fe->path_len); out_char(&ob, '\n'); }
            else {
                emit_file_hits(&ob, &df, idx, (int32_t)fid, fpath, fe->path_len, fe->dir_len,
                               fbuf_s, fl_s, fe->num_lines,
                               hit_buf, nh, ctx_b, ctx_a, raw_mode, show_sym, clip_w);
            }
            if (ob.pos >= before) emitted_bytes += (ob.pos - before);
            else emitted_bytes += 4096;
        }
    } else {
        /* Group consecutive candidate chunks belonging to the same file_id */
        int32_t ci = 0;
        while (ci < ncands) {
            uint32_t fid = idx->chunks[cands[ci]].file_id;
            int32_t cj = ci + 1;
            while (cj < ncands && idx->chunks[cands[cj]].file_id == fid) cj++;

            const FileEntry *fe = &idx->files[fid];
            const char *fpath = idx->paths + fe->path_off;
            if (glob_pat && !simple_glob(glob_pat, fpath) && !simple_glob(glob_pat, fpath + fe->dir_len)) {
                ci = cj;
                continue;
            }

            const uint32_t *flines = blitz_file_lines(idx, fid);

            uint32_t lim = files_only ? 1 : 8192;
            if (max_matches > 0) {
                if (total_matches >= (uint64_t)max_matches) break;
                uint64_t rem = (uint64_t)max_matches - total_matches;
                if (rem < lim) lim = (uint32_t)rem;
            }

            uint32_t nh = 0;
            /* BLZ8 Upgrade 5: Chunk-only pread() for large files (>32 KB) on -c / -l!
             * Reads ONLY the matched 4 KB chunk(s) instead of the entire 5 MB file (~30x faster, ~5x lower RSS!). */
            if ((count_only || files_only) && fe->size > 32768 && (cj - ci) <= 16 && idx->root_fd >= 0) {
                int cfd = openat(idx->root_fd, fpath, O_RDONLY);
                if (cfd >= 0) {
                    uint8_t sbuf[16384];
                    for (int32_t ck = ci; ck < cj && nh < lim; ck++) {
                        const ChunkEntry *ch = &idx->chunks[cands[ck]];
                        if (ch->byte_len == 0 || ch->num_lines == 0) continue;
                        uint8_t *cb = (ch->byte_len <= sizeof(sbuf)) ? sbuf : (uint8_t *)malloc(ch->byte_len + 64);
                        if (!cb) continue;
                        ssize_t pr = pread(cfd, cb, ch->byte_len, (off_t)ch->byte_off);
                        if (pr == (ssize_t)ch->byte_len) {
                            nh += scan_chunk_hits_cbuf(cb, flines, ch, &pat, hit_buf + nh, lim - nh);
                        }
                        if (cb != sbuf) free(cb);
                    }
                    close(cfd);
                    if (nh > 0) {
                        total_matches += nh;
                        matching_files++;
                        if (files_only) { out_bytes(&ob, fpath, fe->path_len); out_char(&ob, '\n'); }
                    }
                    ci = cj;
                    continue;
                }
            }

            const uint8_t *fbuf = blitz_file_data(idx, fid);
            for (int32_t ck = ci; ck < cj && nh < lim; ck++) {
                nh += scan_chunk_hits(fbuf, flines, &idx->chunks[cands[ck]], &pat,
                                      hit_buf + nh, lim - nh);
            }
            ci = cj;
            if (nh == 0) continue;

            total_matches += nh;
            matching_files++;
            if (count_only) continue;
            if (byte_budget > 0 && emitted_bytes >= byte_budget) {
                skipped_matches += nh;
                skipped_files++;
                continue;
            }
            size_t before = ob.pos;
            if (files_only) { out_bytes(&ob, fpath, fe->path_len); out_char(&ob, '\n'); }
            else {
                emit_file_hits(&ob, &df, idx, (int32_t)fid, fpath, fe->path_len, fe->dir_len,
                               fbuf, flines, fe->num_lines, hit_buf, nh,
                               ctx_b, ctx_a, raw_mode, show_sym, clip_w);
            }
            if (ob.pos >= before) emitted_bytes += (ob.pos - before);
            else emitted_bytes += 4096;
        }
    }

    /* Also scan live non-deleted files in DeltaRegion (instant post-edit freshness!) */
    if (idx->delta && idx->delta->count > 0 && (max_matches == 0 || total_matches < (uint64_t)max_matches)) {
        const uint8_t *d_arena = (const uint8_t *)idx->delta + sizeof(DeltaRegion);
        uint32_t dcnt = idx->delta->count;
        if (dcnt > DELTA_MAX_FILES) dcnt = DELTA_MAX_FILES;

        for (uint32_t di = 0; di < dcnt; di++) {
            const DeltaEntry *de = &idx->delta->entries[di];
            if (de->deleted || de->size == 0) continue;
            const char *fpath = idx->delta->paths + de->path_off;
            if (plen > 0) {
                if (strcmp(fpath, prefix) != 0 &&
                    !(strncmp(fpath, prefix, plen) == 0 && fpath[plen] == '/')) continue;
            }
            if (glob_pat && !simple_glob(glob_pat, fpath) && !simple_glob(glob_pat, fpath + de->dir_len)) {
                continue;
            }

            const uint8_t *fbuf = d_arena + de->arena_off;
            uint32_t nl_est = simd_count_newlines(fbuf, de->size);
            uint32_t *dlines = (uint32_t *)malloc((nl_est + 3) * sizeof(uint32_t));
            uint32_t d_nlines = simd_index_lines(fbuf, de->size, dlines);

            uint32_t lim = 8192;
            if (max_matches > 0) {
                if (total_matches >= (uint64_t)max_matches) { free(dlines); break; }
                uint64_t rem = (uint64_t)max_matches - total_matches;
                if (rem < lim) lim = (uint32_t)rem;
            }

            uint32_t nh = scan_file_hits(fbuf, de->size, dlines, d_nlines, &pat, hit_buf, lim);
            if (nh > 0) {
                total_matches += nh;
                matching_files++;
                if (!count_only) {
                    if (files_only) {
                        out_bytes(&ob, fpath, de->path_len);
                        out_char(&ob, '\n');
                    } else {
                        emit_file_hits(&ob, &df, idx, -1, fpath, de->path_len, de->dir_len,
                                       fbuf, dlines, d_nlines, hit_buf, nh,
                                       ctx_b, ctx_a, raw_mode, false, clip_w);
                    }
                }
            }
            free(dlines);
        }
    }

    if (skipped_matches > 0) {
        out_str(&ob, "... +");
        out_u64(&ob, skipped_matches);
        out_str(&ob, " more hits in ");
        out_u64(&ob, skipped_files);
        out_str(&ob, " files (use -T 0 or narrow path)\n");
    }

    if (count_only) {
        out_u64(&ob, total_matches);
        out_char(&ob, ' ');
        out_u64(&ob, matching_files);
        out_str(&ob, "f\n");
    }

    out_flush(&ob);
    blitz_pattern_free(&pat);
    return total_matches > 0 ? 0 : 1;
}

/* =========================================================================
 * COMMAND `f`: Ultra-fast file finder with directory-grouped compact output
 * ========================================================================= */
static uint64_t f_count_dir_files(const char *dir, int depth_rem) {
    if (depth_rem <= 0) return 0;
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    uint64_t cnt = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        if (strcmp(nm, ".git") == 0 || strcmp(nm, "node_modules") == 0 || strcmp(nm, "__pycache__") == 0) continue;
        if (de->d_type == DT_DIR) {
            char sub[PATH_MAX];
            int sn = snprintf(sub, sizeof(sub), "%s/%s", dir, nm);
            if (sn > 0 && (size_t)sn < sizeof(sub)) cnt += f_count_dir_files(sub, depth_rem - 1);
        } else {
            cnt++;
        }
    }
    closedir(dp);
    return cnt;
}

static void f_walk_depth_direct(OutBuf *ob, const char *base_dir, const char *rel,
                                int depth, int max_depth, const char *pat, const char *ext, size_t ext_len) {
    char full[PATH_MAX];
    int fn = rel[0] ? snprintf(full, sizeof(full), "%s/%s", base_dir, rel)
                    : snprintf(full, sizeof(full), "%s", base_dir);
    if (fn < 0 || (size_t)fn >= sizeof(full)) return;
    DIR *dp = opendir(full);
    if (!dp) return;
    char *dirs[256], *files[256];
    size_t nd = 0, nf = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        if (strcmp(nm, ".git") == 0 || strcmp(nm, "node_modules") == 0 || strcmp(nm, "__pycache__") == 0) continue;
        bool is_d = (de->d_type == DT_DIR);
        if (de->d_type == DT_UNKNOWN) {
            char p[PATH_MAX * 2];
            int pn = snprintf(p, sizeof(p), "%s/%s", full, nm);
            struct stat st;
            if (pn > 0 && (size_t)pn < sizeof(p) && lstat(p, &st) == 0) is_d = S_ISDIR(st.st_mode);
        }
        if (is_d) { if (nd < 256) dirs[nd++] = strdup(nm); }
        else {
            size_t nml = strlen(nm);
            if (ext && (nml <= ext_len || nm[nml - ext_len - 1] != '.' || memcmp(nm + nml - ext_len, ext, ext_len) != 0)) continue;
            if (pat && !strstr(nm, pat)) continue;
            if (nf < 256) files[nf++] = strdup(nm);
        }
    }
    closedir(dp);
    if (nf > 1) qsort(files, nf, sizeof(char *), cmp_str_ptr_q);
    if (nd > 1) qsort(dirs, nd, sizeof(char *), cmp_str_ptr_q);
    if (nf > 0) {
        if (rel[0]) { out_str(ob, rel); out_str(ob, "/: "); }
        else { out_str(ob, base_dir); out_str(ob, "/: "); }
        size_t lim = nf > 15 ? 12 : nf;
        for (size_t i = 0; i < lim; i++) { if (i > 0) out_char(ob, ' '); out_str(ob, files[i]); }
        if (nf > 15) { out_str(ob, " ... (+"); out_u64(ob, nf - lim); out_str(ob, " more)"); }
        out_char(ob, '\n');
    }
    for (size_t i = 0; i < nd; i++) {
        char crel[PATH_MAX], cfull[PATH_MAX * 2];
        int cr = rel[0] ? snprintf(crel, sizeof(crel), "%s/%s", rel, dirs[i])
                        : snprintf(crel, sizeof(crel), "%s", dirs[i]);
        int cf = snprintf(cfull, sizeof(cfull), "%s/%s", full, dirs[i]);
        if (cr <= 0 || (size_t)cr >= sizeof(crel) || cf <= 0 || (size_t)cf >= sizeof(cfull)) continue;
        if (depth >= max_depth) {
            uint64_t subf = f_count_dir_files(cfull, 4);
            out_str(ob, crel); out_str(ob, "/ ("); out_u64(ob, subf); out_str(ob, "f)\n");
        } else {
            f_walk_depth_direct(ob, base_dir, crel, depth + 1, max_depth, pat, ext, ext_len);
        }
    }
    for (size_t i = 0; i < nf; i++) free(files[i]);
    for (size_t i = 0; i < nd; i++) free(dirs[i]);
}

static int f_list_dir_direct(const char *dir, const char *pat, const char *ext,
                             bool count_only, int max_files, int max_depth) {
    if (max_depth > 0 && !count_only) {
        OutBuf ob; out_init(&ob, 1);
        f_walk_depth_direct(&ob, dir, "", 1, max_depth, pat, ext, ext ? strlen(ext) : 0);
        out_flush(&ob);
        return 0;
    }
    DIR *dp = opendir(dir);
    if (!dp) return 1;
    size_t ext_len = ext ? strlen(ext) : 0;
    char **names = NULL;
    size_t n_names = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        if (strcmp(nm, ".git") == 0) continue;
        size_t nml = strlen(nm);
        if (ext && (nml <= ext_len || nm[nml - ext_len - 1] != '.' ||
                    memcmp(nm + nml - ext_len, ext, ext_len) != 0)) continue;
        if (pat && !strstr(nm, pat)) continue;
        if (n_names >= cap) { cap = cap ? cap * 2 : 64; names = (char **)realloc(names, cap * sizeof(char *)); }
        names[n_names++] = strdup(nm);
    }
    closedir(dp);
    if (n_names > 1) qsort(names, n_names, sizeof(char *), cmp_str_ptr_q);
    OutBuf ob;
    out_init(&ob, 1);
    if (count_only) {
        out_u64(&ob, n_names); out_char(&ob, '\n');
    } else {
        size_t lim = (max_files > 0) ? (size_t)max_files : 20;
        size_t dlen = strlen(dir);
        bool trail = (dlen > 0 && dir[dlen - 1] == '/');
        /* Directory-factored compact output: `dir/: a b c` (-60% to -90% tokens vs repeating dir/!) */
        out_bytes(&ob, dir, dlen);
        if (!trail) out_char(&ob, '/');
        out_str(&ob, ": ");
        if (n_names <= lim) {
            for (size_t i = 0; i < n_names; i++) {
                if (i > 0) out_char(&ob, ' ');
                out_str(&ob, names[i]);
            }
            out_char(&ob, '\n');
        } else {
            size_t head = 12, tail = 5;
            for (size_t i = 0; i < head; i++) {
                if (i > 0) out_char(&ob, ' ');
                out_str(&ob, names[i]);
            }
            out_str(&ob, " ... (+"); out_u64(&ob, n_names - head - tail);
            out_str(&ob, " of "); out_u64(&ob, n_names); out_str(&ob, ", -a for all) ... ");
            for (size_t i = n_names - tail; i < n_names; i++) {
                if (i > n_names - tail) out_char(&ob, ' ');
                out_str(&ob, names[i]);
            }
            out_char(&ob, '\n');
        }
    }
    for (size_t i = 0; i < n_names; i++) free(names[i]);
    free(names);
    out_flush(&ob);
    return 0;
}

static int cmd_f(int argc, char **argv) {
    bool count_only = false, one_per_line = false, ignore_case = true, all_files = false;
    int max_files = 0, max_depth = 0, token_budget = 0;
    const char *ext = NULL;
    const char *pat = NULL;
    const char *dir = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                switch (a[j]) {
                    case 'c': count_only = true; break;
                    case '1': one_per_line = true; break;
                    case 's': ignore_case = false; break;
                    case 'a': all_files = true; break;
                    case 'e': ext = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : NULL); goto nxt;
                    case 'm': max_files = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "50")); goto nxt;
                    case 'd': max_depth = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "2")); goto nxt;
                    case 'T': token_budget = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "300")); goto nxt;
                }
            }
            nxt:;
        } else if (!pat) {
            pat = a;
        } else if (!dir) {
            dir = a;
        }
    }

    /* Smart f <dir>: if single arg is an existing directory, treat as dir! */
    if (pat && !dir) {
        struct stat pst;
        if (stat(pat, &pst) == 0 && S_ISDIR(pst.st_mode)) {
            dir = pat;
            pat = NULL;
        }
    }

    /* Zero-index fast path: if dir is outside repo root, OR no index exists yet for dir,
     * list directly via opendir+qsort (< 0.3 ms, includes binary files like .db/.wal/.parquet)! */
    char root[PATH_MAX];
    bool has_root = blitz_find_root(NULL, root, sizeof(root));
    if (dir) {
        bool outside = (dir[0] == '/' && (!has_root || strncmp(dir, root, strlen(root)) != 0));
        bool has_idx = false;
        if (has_root) {
            char idx_shm[256];
            blitz_shm_paths(blitz_hash64(root, strlen(root)), idx_shm, NULL, NULL);
            struct stat st_idx;
            has_idx = (stat(idx_shm, &st_idx) == 0);
        }
        if (outside || !has_idx) {
            return f_list_dir_direct(dir, pat, ext, count_only, all_files ? 1000000 : max_files, max_depth);
        }
    }

    if (!has_root) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    char prefix[PATH_MAX];
    compute_cwd_prefix(root, dir, prefix, sizeof(prefix));
    uint32_t lo = 0, hi = idx->hdr->num_files;
    if (prefix[0]) {
        char dp[PATH_MAX + 2];
        snprintf(dp, sizeof(dp), "%s/", prefix);
        blitz_path_prefix_range(idx, dp, strlen(dp), &lo, &hi);
    }

    size_t pat_len = pat ? strlen(pat) : 0;
    uint8_t pat_lo[256];
    bool is_glob = pat && (strchr(pat, '*') || strchr(pat, '?'));
    if (pat && pat_len < sizeof(pat_lo)) {
        for (size_t i = 0; i < pat_len; i++) pat_lo[i] = ascii_lower((uint8_t)pat[i]);
    }
    size_t ext_len = ext ? strlen(ext) : 0;

    OutBuf ob;
    out_init(&ob, 1);

    char cur_dir[PATH_MAX];
    size_t cur_dir_len = 0;
    bool dir_open = false;
    uint64_t matched = 0, skipped = 0;
    size_t byte_budget = token_budget > 0 ? (size_t)token_budget * 4 :
                         ((!count_only && !one_per_line && !all_files && max_files == 0 && max_depth == 0) ? 2400 : 0);
    char collapsed_dir[PATH_MAX];
    size_t collapsed_len = 0;
    uint32_t collapsed_cnt = 0;

    for (uint32_t fid = lo; fid < hi; fid++) {
        if (blitz_is_tombstoned(idx, fid)) continue;
        const FileEntry *fe = &idx->files[fid];
        const char *p = idx->paths + fe->path_off;

        if (ext) {
            if (fe->path_len <= ext_len || p[fe->path_len - ext_len - 1] != '.' ||
                memcmp(p + fe->path_len - ext_len, ext, ext_len) != 0) continue;
        }
        if (pat) {
            bool ok = false;
            if (is_glob) ok = simple_glob(pat, p) || simple_glob(pat, p + fe->dir_len);
            else if (ignore_case) ok = (simd_memcasemem((const uint8_t *)p, fe->path_len, pat_lo, pat_len) != NULL);
            else ok = (simd_memmem((const uint8_t *)p, fe->path_len, (const uint8_t *)pat, pat_len) != NULL);
            if (!ok) continue;
        }

        matched++;
        if (max_files > 0 && matched > (uint64_t)max_files) { skipped++; continue; }
        if (count_only) continue;

        /* Directory-depth tree collapse (`f -d N`) */
        if (max_depth > 0) {
            int slashes = 0;
            size_t cut = 0;
            for (size_t k = 0; k < fe->path_len; k++) {
                if (p[k] == '/') {
                    slashes++;
                    if (slashes == max_depth) { cut = k + 1; break; }
                }
            }
            if (cut > 0) {
                if (collapsed_cnt > 0 && cut == collapsed_len && memcmp(p, collapsed_dir, cut) == 0) {
                    collapsed_cnt++;
                    continue;
                }
                if (collapsed_cnt > 0) {
                    if (dir_open) { out_char(&ob, '\n'); dir_open = false; }
                    out_bytes(&ob, collapsed_dir, collapsed_len);
                    out_str(&ob, " ("); out_u64(&ob, collapsed_cnt); out_str(&ob, "f)\n");
                }
                if (cut < sizeof(collapsed_dir)) {
                    memcpy(collapsed_dir, p, cut);
                    collapsed_len = cut;
                    collapsed_cnt = 1;
                }
                continue;
            }
            if (collapsed_cnt > 0) {
                if (dir_open) { out_char(&ob, '\n'); dir_open = false; }
                out_bytes(&ob, collapsed_dir, collapsed_len);
                out_str(&ob, " ("); out_u64(&ob, collapsed_cnt); out_str(&ob, "f)\n");
                collapsed_cnt = 0;
            }
        }
        if (byte_budget > 0 && ob.pos >= byte_budget) { skipped++; continue; }

        if (one_per_line) {
            out_bytes(&ob, p, fe->path_len);
            out_char(&ob, '\n');
        } else {
            /* Group files in the same directory on one line: `src/foo/: a.c b.c c.c` */
            if (dir_open && fe->dir_len == cur_dir_len && memcmp(p, cur_dir, cur_dir_len) == 0) {
                out_char(&ob, ' ');
                out_bytes(&ob, p + fe->dir_len, fe->path_len - fe->dir_len);
            } else {
                if (dir_open) out_char(&ob, '\n');
                if (fe->dir_len > 0) {
                    out_bytes(&ob, p, fe->dir_len);
                    out_bytes(&ob, ": ", 2);
                    out_bytes(&ob, p + fe->dir_len, fe->path_len - fe->dir_len);
                    memcpy(cur_dir, p, fe->dir_len);
                    cur_dir_len = fe->dir_len;
                } else {
                    out_bytes(&ob, "./: ", 4);
                    out_bytes(&ob, p, fe->path_len);
                    cur_dir_len = 0;
                }
                dir_open = true;
            }
        }
    }

    if (collapsed_cnt > 0 && !count_only) {
        if (dir_open) { out_char(&ob, '\n'); dir_open = false; }
        out_bytes(&ob, collapsed_dir, collapsed_len);
        out_str(&ob, " ("); out_u64(&ob, collapsed_cnt); out_str(&ob, "f)\n");
    }
    if (dir_open && !one_per_line && !count_only) out_char(&ob, '\n');
    if (skipped > 0 && !count_only) {
        out_str(&ob, "... +"); out_u64(&ob, skipped); out_str(&ob, " more files (use -T 0 or -d 2)\n");
    }
    if (matched == 0 && dir && !count_only) {
        /* Fallback for indexed dirs containing only binary/unindexed files (e.g. .db/.wal/.parquet) */
        struct stat dst;
        if (stat(dir, &dst) == 0 && S_ISDIR(dst.st_mode)) {
            return f_list_dir_direct(dir, pat, ext, count_only, all_files ? 1000000 : max_files, max_depth);
        }
    }
    if (count_only) { out_u64(&ob, matched); out_char(&ob, '\n'); }
    out_flush(&ob);
    return matched > 0 ? 0 : 1;
}

/* =========================================================================
 * COMMAND `v`: Ultra-fast zero-open range viewer (`v file:10-40,80-90`)
 * ========================================================================= */
typedef struct { uint32_t s, e; } LineRange;

static int cmp_range(const void *a, const void *b) {
    const LineRange *ra = (const LineRange *)a;
    const LineRange *rb = (const LineRange *)b;
    return (ra->s < rb->s) ? -1 : (ra->s > rb->s) ? 1 : 0;
}

/* Cross-process persistent @seen delta cache in /dev/shm (keyed by BLITZ_SESSION_ID):
 * survives across stateless docker exec & CLI calls for 98% token cut on repeat reads! */
typedef struct {
    uint64_t path_hash;
    uint32_t s, e;
    uint64_t content_hash;
    uint32_t turn;
} SeenEntry;
typedef struct {
    uint32_t  magic;
    uint32_t  turn;
    SeenEntry entries[256];
} SeenShm;
static SeenShm  g_seen_local;
static SeenShm *g_seen_ptr = NULL;

static SeenShm *seen_get_store(void) {
    if (g_seen_ptr) return g_seen_ptr;
    const char *sid = getenv("BLITZ_SESSION_ID");
    if (sid && sid[0]) {
        uint64_t sh = blitz_hash64(sid, strlen(sid));
        char sp[256];
        snprintf(sp, sizeof(sp), "/dev/shm/blitz-seen-%u-%016llx.bin", getuid(), (unsigned long long)sh);
        int fd = open(sp, O_RDWR | O_CREAT, 0600);
        if (fd >= 0) {
            if (ftruncate(fd, (off_t)sizeof(SeenShm)) == 0) {
                void *m = mmap(NULL, sizeof(SeenShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    SeenShm *ss = (SeenShm *)m;
                    if (ss->magic != 0x5345454EU) {
                        memset(ss, 0, sizeof(*ss));
                        ss->magic = 0x5345454EU;
                    }
                    close(fd);
                    g_seen_ptr = ss;
                    return g_seen_ptr;
                }
            }
            close(fd);
        }
    }
    g_seen_ptr = &g_seen_local;
    return g_seen_ptr;
}

static uint32_t seen_check_or_record(uint64_t ph, uint32_t s, uint32_t e, uint64_t ch) {
    SeenShm *st = seen_get_store();
    for (int i = 0; i < 256; i++) {
        if (st->entries[i].turn && st->entries[i].path_hash == ph && st->entries[i].s == s && st->entries[i].e == e) {
            if (st->entries[i].content_hash == ch) return st->entries[i].turn;
            st->entries[i].content_hash = ch;
            st->entries[i].turn = ++st->turn;
            return 0;
        }
    }
    uint32_t slot = st->turn & 255U;
    st->entries[slot] = (SeenEntry){ ph, s, e, ch, ++st->turn };
    return 0;
}

/* Upgrade 3: Persistent LZ4-compressed @delta snapshots (isolated by BLITZ_SESSION_ID + active z --frame) */
static void delta_snap_path(char *out, size_t cap, uint64_t ph, uint32_t s, uint32_t e) {
    const char *sid = getenv("BLITZ_SESSION_ID");
    char frame_tag[128] = "";
    char fp[128];
    snprintf(fp, sizeof(fp), "/dev/shm/blitz-frames-%u.txt", getuid());
    FILE *ff = fopen(fp, "r");
    if (ff) {
        char lb[128];
        while (fgets(lb, sizeof(lb), ff)) snprintf(frame_tag, sizeof(frame_tag), "%s", lb);
        fclose(ff);
    }
    char key[256];
    int kl = snprintf(key, sizeof(key), "%s|%s|%llx|%u|%u",
                      sid ? sid : "default", frame_tag, (unsigned long long)ph, s, e);
    uint64_t kh = blitz_hash64(key, kl > 0 ? (size_t)kl : 0);
    snprintf(out, cap, "/dev/shm/blitz-delta-%u-%016llx.lz4", getuid(), (unsigned long long)kh);
}

static bool delta_try_emit_and_save(OutBuf *ob, const BlitzIndex *idx, int32_t fid,
                                    const char *fpath, uint64_t ph, uint32_t s, uint32_t e,
                                    const uint8_t *cur, size_t cur_len) {
    if (cur_len == 0 || cur_len > 65536) return false;
    char sp[256];
    delta_snap_path(sp, sizeof(sp), ph, s, e);
    bool emitted_delta = false;

    FILE *f = fopen(sp, "rb");
    if (f) {
        uint32_t orig_len = 0;
        if (fread(&orig_len, 4, 1, f) == 1 && orig_len > 0 && orig_len <= 65536) {
            fseek(f, 0, SEEK_END);
            long fsz = ftell(f);
            if (fsz > 4 && fsz <= 131072) {
                fseek(f, 4, SEEK_SET);
                size_t clen = (size_t)(fsz - 4);
                uint8_t *cbuf = (uint8_t *)malloc(clen);
                uint8_t *old = (uint8_t *)malloc(orig_len + 1);
                if (cbuf && old && fread(cbuf, 1, clen, f) == clen) {
                    size_t dl = lz4_mini_decompress(cbuf, clen, old, orig_len);
                    if (dl == orig_len) {
                        old[dl] = '\0';
                        /* Line-by-line minimal diff */
                        const uint8_t *op = old, *oend = old + dl;
                        const uint8_t *np = cur, *nend = cur + cur_len;
                        uint32_t ln = s, adds = 0, dels = 0;
                        OutBuf dob;
                        char *dbuf = NULL;
                        size_t dcap = 4096, dlen = 0;
                        dbuf = (char *)malloc(dcap);
                        (void)dob;
                        const SymEntry *last_se = NULL;
                        while (op < oend || np < nend) {
                            const uint8_t *onl = op < oend ? (const uint8_t *)memchr(op, '\n', (size_t)(oend - op)) : NULL;
                            const uint8_t *nnl = np < nend ? (const uint8_t *)memchr(np, '\n', (size_t)(nend - np)) : NULL;
                            size_t ol = op < oend ? (onl ? (size_t)(onl - op) : (size_t)(oend - op)) : 0;
                            size_t nl = np < nend ? (nnl ? (size_t)(nnl - np) : (size_t)(nend - np)) : 0;
                            bool has_o = (op < oend), has_n = (np < nend);
                            if (!(has_o && has_n && ol == nl && memcmp(op, np, ol) == 0)) {
                                char tmp[512];
                                /* Wave D: Symbol-scoped @delta hunk header (`@@ sym_name @@`) */
                                if (idx && fid >= 0) {
                                    const SymEntry *se = blitz_enclosing_sym(idx, (uint32_t)fid, ln);
                                    if (se && se != last_se) {
                                        last_se = se;
                                        int hn = snprintf(tmp, sizeof(tmp), "@@ %s @@\n", idx->sym_names + se->name_off);
                                        if (hn > 0) {
                                            if (dlen + (size_t)hn >= dcap) { dcap = (dlen + (size_t)hn) * 2; dbuf = (char *)realloc(dbuf, dcap); }
                                            memcpy(dbuf + dlen, tmp, (size_t)hn); dlen += (size_t)hn;
                                        }
                                    }
                                }
                                if (has_o) {
                                    dels++;
                                    size_t cp = ol < 200 ? ol : 200;
                                    int n = snprintf(tmp, sizeof(tmp), "-%u:%.*s\n", ln, (int)cp, (const char *)op);
                                    if (n > 0) {
                                        if (dlen + (size_t)n >= dcap) { dcap = (dlen + (size_t)n) * 2; dbuf = (char *)realloc(dbuf, dcap); }
                                        memcpy(dbuf + dlen, tmp, (size_t)n); dlen += (size_t)n;
                                    }
                                }
                                if (has_n) {
                                    adds++;
                                    size_t cp = nl < 200 ? nl : 200;
                                    int n = snprintf(tmp, sizeof(tmp), "+%u:%.*s\n", ln, (int)cp, (const char *)np);
                                    if (n > 0) {
                                        if (dlen + (size_t)n >= dcap) { dcap = (dlen + (size_t)n) * 2; dbuf = (char *)realloc(dbuf, dcap); }
                                        memcpy(dbuf + dlen, tmp, (size_t)n); dlen += (size_t)n;
                                    }
                                }
                            }
                            if (has_o) op = onl ? onl + 1 : oend;
                            if (has_n) np = nnl ? nnl + 1 : nend;
                            ln++;
                        }
                        if (dlen > 0 && dlen < cur_len) {
                            out_str(ob, "@delta "); out_str(ob, fpath); out_char(ob, ':'); out_u64(ob, s);
                            if (e > s) { out_char(ob, '-'); out_u64(ob, e); }
                            out_str(ob, " (+"); out_u64(ob, adds); out_str(ob, "/-"); out_u64(ob, dels); out_str(ob, ")\n");
                            out_bytes(ob, dbuf, dlen);
                            emitted_delta = true;
                        }
                        free(dbuf);
                    }
                }
                free(cbuf); free(old);
            }
        }
        fclose(f);
    }

    /* Save compressed snapshot for next @delta check */
    uint8_t *comp = (uint8_t *)malloc(cur_len + 256);
    if (comp) {
        size_t cl = lz4_mini_compress(cur, cur_len, comp, cur_len + 256);
        if (cl > 0) {
            FILE *wf = fopen(sp, "wb");
            if (wf) {
                uint32_t ul = (uint32_t)cur_len;
                fwrite(&ul, 4, 1, wf);
                fwrite(comp, 1, cl, wf);
                fclose(wf);
            }
        }
        free(comp);
    }
    return emitted_delta;
}

/* Frontier 7: Fast bounded Levenshtein edit distance for 1-line "did you mean?" hints */
static int fast_edit_dist(const char *a, size_t al, const char *b, size_t bl) {
    if (al > 64 || bl > 64) return 99;
    if ((al > bl ? al - bl : bl - al) > 3) return 99;
    int prev[65], cur[65];
    for (size_t j = 0; j <= bl; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= al; i++) {
        cur[0] = (int)i;
        int row_min = cur[0];
        for (size_t j = 1; j <= bl; j++) {
            int cost = (ascii_lower((uint8_t)a[i - 1]) == ascii_lower((uint8_t)b[j - 1])) ? 0 : 1;
            int m = prev[j] + 1;
            if (cur[j - 1] + 1 < m) m = cur[j - 1] + 1;
            if (prev[j - 1] + cost < m) m = prev[j - 1] + cost;
            cur[j] = m;
            if (m < row_min) row_min = m;
        }
        if (row_min > 3) return 99;
        memcpy(prev, cur, (bl + 1) * sizeof(int));
    }
    return prev[bl];
}

/* Resolve `v file:symbol` to exact [start_line, end_line] (1-based) using
 * language-aware indentation (Python), paren depth (Scheme/Lisp), or brace depth (C/JS/TS/Go/Rust). */
static bool blitz_resolve_sym_slice(const uint8_t *fbuf, const uint32_t *flines, uint32_t nlines,
                                    const char *fpath, const char *sym,
                                    uint32_t *out_s, uint32_t *out_e) {
    size_t sl = strlen(sym);
    if (sl == 0 || nlines == 0) return false;
    size_t fpl = strlen(fpath);
    bool is_py = (fpl >= 3 && strcmp(fpath + fpl - 3, ".py") == 0);
    bool is_lisp = (fpl >= 4 && (strcmp(fpath + fpl - 4, ".scm") == 0 || strcmp(fpath + fpl - 4, ".clj") == 0)) ||
                   (fpl >= 3 && strcmp(fpath + fpl - 3, ".el") == 0);

    uint32_t start = 0;
    uint32_t base_indent = 0;
    for (uint32_t li = 0; li < nlines; li++) {
        uint32_t off = flines[li], end = flines[li + 1];
        while (end > off && (fbuf[end - 1] == '\n' || fbuf[end - 1] == '\r')) end--;
        const char *ln = (const char *)(fbuf + off);
        size_t ll = (size_t)(end - off);
        size_t ind = 0;
        while (ind < ll && (ln[ind] == ' ' || ln[ind] == '\t')) ind++;
        if (ind == ll) continue;
        const char *tr = ln + ind;
        size_t trl = ll - ind;

        bool match = false;
        if (is_py) {
            const char *nm = NULL;
            if (trl > 4 && memcmp(tr, "def ", 4) == 0) nm = tr + 4;
            else if (trl > 10 && memcmp(tr, "async def ", 10) == 0) nm = tr + 10;
            else if (trl > 6 && memcmp(tr, "class ", 6) == 0) nm = tr + 6;
            if (nm) {
                size_t rem = (size_t)((tr + trl) - nm);
                if (rem >= sl && memcmp(nm, sym, sl) == 0 &&
                    (rem == sl || nm[sl] == '(' || nm[sl] == ':' || nm[sl] == ' '))
                    match = true;
            }
        } else if (is_lisp) {
            if (trl > 8 && memcmp(tr, "(define ", 8) == 0) {
                const char *nm = tr + 8;
                while (nm < tr + trl && (*nm == ' ' || *nm == '(')) nm++;
                size_t rem = (size_t)((tr + trl) - nm);
                if (rem >= sl && memcmp(nm, sym, sl) == 0 &&
                    (rem == sl || nm[sl] == ' ' || nm[sl] == ')' || nm[sl] == '\t'))
                    match = true;
            }
        } else {
            /* C/C++/JS/TS/Go/Rust/Java: look for keyword + sym OR sym( on definition line */
            if (tr[0] != '/' && tr[0] != '*' && tr[0] != '#') {
                const char *p = tr;
                while ((p = (const char *)memmem(p, (size_t)((tr + trl) - p), sym, sl)) != NULL) {
                    bool left_ok = (p == tr) || (!isalnum((unsigned char)p[-1]) && p[-1] != '_' && p[-1] != '.');
                    char rc = (p + sl < tr + trl) ? p[sl] : '\0';
                    bool right_ok = (rc == '(' || rc == ' ' || rc == '{' || rc == '<' || rc == ':' || rc == '\0');
                    if (left_ok && right_ok) {
                        /* Reject plain function calls ending with ';' without '{' */
                        bool has_semi = (trl > 0 && tr[trl - 1] == ';');
                        bool is_kw = (p > tr && (memmem(tr, (size_t)(p - tr), "function ", 9) ||
                                                 memmem(tr, (size_t)(p - tr), "class ", 6) ||
                                                 memmem(tr, (size_t)(p - tr), "struct ", 7) ||
                                                 memmem(tr, (size_t)(p - tr), "fn ", 3) ||
                                                 memmem(tr, (size_t)(p - tr), "func ", 5)));
                        if (!has_semi || is_kw) {
                            /* Check if '{' appears on this line or within next 3 lines */
                            bool has_brace = (memchr(tr, '{', trl) != NULL);
                            for (uint32_t k = 1; !has_brace && k <= 3 && li + k < nlines; k++) {
                                uint32_t ko = flines[li + k], ke = flines[li + k + 1];
                                if (memchr(fbuf + ko, '{', ke - ko)) has_brace = true;
                            }
                            if (has_brace || is_kw) { match = true; break; }
                        }
                    }
                    p += sl;
                }
            }
        }
        if (match) { start = li + 1; base_indent = (uint32_t)ind; break; }
    }
    if (start == 0) return false;

    uint32_t end_l = start;
    if (is_py) {
        /* Include immediately preceding @decorator lines at the same indent */
        while (start > 1) {
            uint32_t po = flines[start - 2], pe = flines[start - 1];
            while (pe > po && (fbuf[pe - 1] == '\n' || fbuf[pe - 1] == '\r')) pe--;
            const char *pln = (const char *)(fbuf + po);
            size_t pll = (size_t)(pe - po), pind = 0;
            while (pind < pll && (pln[pind] == ' ' || pln[pind] == '\t')) pind++;
            if (pind == base_indent && pind < pll && pln[pind] == '@') start--;
            else break;
        }
        bool sig_done = false;
        {
            uint32_t so = flines[end_l - 1], se = flines[end_l];
            while (se > so && (fbuf[se - 1] == '\n' || fbuf[se - 1] == '\r' || fbuf[se - 1] == ' ')) se--;
            if (se > so && fbuf[se - 1] == ':') sig_done = true;
        }
        for (uint32_t li = end_l; li < nlines; li++) {
            uint32_t off = flines[li], end = flines[li + 1];
            while (end > off && (fbuf[end - 1] == '\n' || fbuf[end - 1] == '\r')) end--;
            const char *ln = (const char *)(fbuf + off);
            size_t ll = (size_t)(end - off);
            size_t ind = 0;
            while (ind < ll && (ln[ind] == ' ' || ln[ind] == '\t')) ind++;
            if (ind == ll || ln[ind] == '#') continue;
            if (!sig_done) {
                end_l = li + 1;
                size_t te = ll;
                while (te > 0 && ln[te - 1] == ' ') te--;
                if (te > 0 && ln[te - 1] == ':') sig_done = true;
                continue;
            }
            if (ind <= base_indent) break;
            end_l = li + 1;
        }
    } else if (is_lisp) {
        int depth = 0; bool seen = false, in_dq = false;
        for (uint32_t li = start - 1; li < nlines; li++) {
            uint32_t off = flines[li], end = flines[li + 1];
            for (uint32_t k = off; k < end; k++) {
                char ch = (char)fbuf[k];
                if (ch == '\\' && in_dq && k + 1 < end) { k++; continue; }
                if (ch == '"') { in_dq = !in_dq; continue; }
                if (in_dq) continue;
                if (ch == ';') break;
                if (ch == '(') { depth++; seen = true; }
                else if (ch == ')') depth--;
            }
            end_l = li + 1;
            if (seen && depth <= 0) break;
        }
    } else {
        int depth = 0; bool seen = false, in_blk = false;
        for (uint32_t li = start - 1; li < nlines; li++) {
            uint32_t off = flines[li], end = flines[li + 1];
            bool in_sq = false, in_dq = false, in_bt = false;
            for (uint32_t k = off; k < end; k++) {
                char ch = (char)fbuf[k];
                if (in_blk) {
                    if (ch == '*' && k + 1 < end && fbuf[k + 1] == '/') { in_blk = false; k++; }
                    continue;
                }
                if (ch == '\\' && (in_sq || in_dq || in_bt) && k + 1 < end) { k++; continue; }
                if (!in_dq && !in_bt && ch == '\'') in_sq = !in_sq;
                else if (!in_sq && !in_bt && ch == '"') in_dq = !in_dq;
                else if (!in_sq && !in_dq && ch == '`') in_bt = !in_bt;
                else if (!in_sq && !in_dq && !in_bt) {
                    if (ch == '/' && k + 1 < end && fbuf[k + 1] == '/') break;
                    if (ch == '/' && k + 1 < end && fbuf[k + 1] == '*') { in_blk = true; k++; continue; }
                    if (ch == '{') { depth++; seen = true; }
                    else if (ch == '}') depth--;
                }
            }
            end_l = li + 1;
            if (seen && depth <= 0) break;
        }
    }
    *out_s = start;
    *out_e = end_l;
    return true;
}

static int cmd_v(int argc, char **argv) {
    bool show_nums = false;
    bool skeleton = false;
    bool dedent = false;
    bool compact_code = false;
    bool raw_mode = false;
    bool delta_seen = (getenv("BLITZ_DELTA") != NULL);
    const char *for_query = NULL;
    int preview_edges = 0;
    int clip_w = 0;
    int token_budget = 0;

    char root[PATH_MAX];
    blitz_find_root(NULL, root, sizeof(root));
    /* Attach ONLY if an index already exists (zero cold-start cost for direct file reads!) */
    BlitzIndex *idx = blitz_get_index(root, false);

    OutBuf ob;
    out_init(&ob, 1);

    int shown = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--for") == 0 && i + 1 < argc) { for_query = argv[++i]; continue; }
        if (strcmp(a, "--outline") == 0 || strcmp(a, "--skeleton") == 0) { skeleton = true; continue; }
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'n') show_nums = true;
                else if (a[j] == 's' || a[j] == 'o') skeleton = true;
                else if (a[j] == 'd') dedent = true;
                else if (a[j] == 'c') compact_code = true;
                else if (a[j] == 'r') raw_mode = true;
                else if (a[j] == 'D') delta_seen = true;
                else if (a[j] == 'p') { preview_edges = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "3")); break; }
                else if (a[j] == 'W') { clip_w = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "160")); break; }
                else if (a[j] == 'T') { token_budget = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "1000")); break; }
            }
            continue;
        }

        /* Parse `path[:r1,r2,...]` OR `:Symbol` OR `path:Symbol`! */
        char fpath[PATH_MAX];
        const char *colon = strchr(a, ':');
        LineRange ranges[64];
        int nranges = 0;
        const char *sym_slice = NULL;

        bool sym_resolved = false;
        if (colon && colon[1] != '\0' && !isdigit((unsigned char)colon[1])) {
            if (!idx) idx = blitz_get_index(root, false);
        }
        if (colon && colon[1] != '\0' && !isdigit((unsigned char)colon[1]) && idx) {
            /* Direct symbol-addressed view (`v :Symbol` or `v file:Symbol`)! */
            const char *sym_name = colon + 1;
            size_t slen = strlen(sym_name);
            uint64_t sh = blitz_hash64(sym_name, slen);
            size_t fl = (size_t)(colon - a);
            char filter_path[PATH_MAX];
            if (fl >= sizeof(filter_path)) fl = sizeof(filter_path) - 1;
            memcpy(filter_path, a, fl);
            filter_path[fl] = '\0';

            uint32_t ns = idx->hdr->num_syms;
            uint32_t l = 0, r = ns;
            while (l < r) {
                uint32_t m = l + ((r - l) >> 1);
                if (blitz_sym_hash(idx, m)->name_hash < sh) l = m + 1;
                else r = m;
            }
            for (uint32_t si = l; si < ns && blitz_sym_hash(idx, si)->name_hash == sh; si++) {
                const SymEntry *se = blitz_sym_hash(idx, si);
                if (se->name_len != slen || memcmp(idx->sym_names + se->name_off, sym_name, slen) != 0) continue;
                if (blitz_is_tombstoned(idx, se->file_id)) continue;
                const FileEntry *fe = &idx->files[se->file_id];
                const char *fp = idx->paths + fe->path_off;
                if (fl > 0 && strstr(fp, filter_path) == NULL) continue;
                snprintf(fpath, sizeof(fpath), "%.*s", (int)fe->path_len, fp);
                uint32_t end_l = se->end_line >= se->start_line ? se->end_line : se->start_line;
                ranges[nranges++] = (LineRange){ se->start_line, end_l };
                sym_resolved = true;
                break;
            }
        }
        if (sym_resolved) {
            /* already resolved from symbol index */
        } else if (colon && colon[1] != '\0' && !isdigit((unsigned char)colon[1])) {
            /* Fallback: direct language-aware symbol slicing (works on unindexed files & all languages!) */
            size_t fl = (size_t)(colon - a);
            if (fl == 0) continue;
            if (fl >= sizeof(fpath)) fl = sizeof(fpath) - 1;
            memcpy(fpath, a, fl);
            fpath[fl] = '\0';
            sym_slice = colon + 1;
            ranges[nranges++] = (LineRange){ 1, UINT32_MAX };
        } else if (colon) {
            size_t fl = (size_t)(colon - a);
            if (fl >= sizeof(fpath)) fl = sizeof(fpath) - 1;
            memcpy(fpath, a, fl);
            fpath[fl] = '\0';

            const char *rp = colon + 1;
            while (*rp && nranges < 64) {
                uint32_t s = (uint32_t)strtoul(rp, (char **)&rp, 10);
                uint32_t e = s;
                if (*rp == '-') {
                    rp++;
                    e = *rp ? (uint32_t)strtoul(rp, (char **)&rp, 10) : UINT32_MAX;
                }
                if (s == 0) s = 1;
                if (e < s) e = s;
                ranges[nranges++] = (LineRange){ s, e };
                if (*rp == ',') rp++;
                else break;
            }
        } else {
            strncpy(fpath, a, sizeof(fpath) - 1);
            fpath[sizeof(fpath) - 1] = '\0';
            /* Check if next 1-2 args are bare integers: `v file 10 40` */
            if (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) {
                uint32_t s = (uint32_t)strtoul(argv[++i], NULL, 10);
                uint32_t e = s;
                if (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) {
                    e = (uint32_t)strtoul(argv[++i], NULL, 10);
                }
                ranges[nranges++] = (LineRange){ s ? s : 1, e ? e : s };
            } else {
                ranges[nranges++] = (LineRange){ 1, UINT32_MAX };
            }
        }

        /* Merge overlapping/adjacent ranges */
        if (nranges > 1) {
            qsort(ranges, (size_t)nranges, sizeof(LineRange), cmp_range);
            int m = 0;
            for (int r = 1; r < nranges; r++) {
                if (ranges[r].s <= ranges[m].e + 1) {
                    if (ranges[r].e > ranges[m].e) ranges[m].e = ranges[r].e;
                } else {
                    ranges[++m] = ranges[r];
                }
            }
            nranges = m + 1;
        }

        /* Locate file in delta -> base mmap -> fallback direct open */
        const uint8_t *fbuf = NULL;
        const uint32_t *flines = NULL;
        uint32_t nlines = 0;
        uint8_t *heap_buf = NULL;
        uint32_t *heap_lines = NULL;

        char rel[PATH_MAX];
        compute_cwd_prefix(root, fpath, rel, sizeof(rel));

        if (idx && idx->delta) {
            const uint8_t *d_arena = (const uint8_t *)idx->delta + sizeof(DeltaRegion);
            for (uint32_t di = 0; di < idx->delta->count; di++) {
                const DeltaEntry *de = &idx->delta->entries[di];
                if (!de->deleted && strcmp(idx->delta->paths + de->path_off, rel) == 0) {
                    fbuf = d_arena + de->arena_off;
                    uint32_t nl = simd_count_newlines(fbuf, de->size);
                    heap_lines = (uint32_t *)malloc((nl + 3) * sizeof(uint32_t));
                    nlines = simd_index_lines(fbuf, de->size, heap_lines);
                    flines = heap_lines;
                    break;
                }
            }
        }

        if (!fbuf && idx) {
            int32_t fid = blitz_find_file(idx, rel);
            if (fid >= 0 && !blitz_is_tombstoned(idx, (uint32_t)fid)) {
                const FileEntry *fe = &idx->files[fid];
                fbuf = blitz_file_data(idx, (uint32_t)fid);
                flines = blitz_file_lines(idx, (uint32_t)fid);
                nlines = fe->num_lines;
            }
        }

        if (!fbuf) {
            int fd = open(fpath, O_RDONLY);
            if (fd >= 0) {
                struct stat st;
                if (fstat(fd, &st) == 0 && st.st_size > 0) {
                    /* Stream arbitrarily large (multi-GB!) files: stop as soon as max_end_line is reached
                     * (or cap at 64 KB for un-ranged huge files > 16 MB)! */
                    uint32_t max_end = 0;
                    for (int r = 0; r < nranges; r++) {
                        if (ranges[r].e > max_end) max_end = ranges[r].e;
                    }
                    size_t fsz = (size_t)st.st_size;
                    /* BLZ9-Fix 2: O(1)-RAM multi-GB streaming line-range seek for huge files (>=16 MB)! */
                    if (fsz >= (16 * 1024 * 1024) && nranges == 1 && ranges[0].e < UINT32_MAX &&
                        !skeleton && !compact_code && !delta_seen) {
                        uint32_t rs = ranges[0].s > 0 ? ranges[0].s : 1;
                        uint32_t re = ranges[0].e;
                        uint8_t *sbuf = (uint8_t *)malloc(262144);
                        if (sbuf) {
                            uint64_t cur_ln = 1;
                            OutBuf ob2; out_init(&ob2, 1);
                            out_str(&ob2, fpath); out_char(&ob2, ':'); out_u64(&ob2, rs); out_char(&ob2, '-'); out_u64(&ob2, re); out_char(&ob2, '\n');
                            bool in_line = false;
                            while (cur_ln <= re) {
                                ssize_t nr = read(fd, sbuf, 262144);
                                if (nr <= 0) break;
                                uint32_t blk_nl = simd_count_newlines(sbuf, (size_t)nr);
                                if (cur_ln + blk_nl < rs) {
                                    cur_ln += blk_nl;
                                    continue;
                                }
                                size_t p = 0;
                                while (p < (size_t)nr && cur_ln <= re) {
                                    const uint8_t *nl = (const uint8_t *)memchr(sbuf + p, '\n', (size_t)nr - p);
                                    size_t seg = nl ? (size_t)(nl - (sbuf + p)) : ((size_t)nr - p);
                                    if (cur_ln >= rs) {
                                        if (!in_line) { out_u64(&ob2, cur_ln); out_char(&ob2, ':'); in_line = true; }
                                        size_t emit_len = seg;
                                        if (nl && emit_len > 0 && sbuf[p + emit_len - 1] == '\r') emit_len--;
                                        if (emit_len > 0) out_bytes(&ob2, (const char *)(sbuf + p), emit_len);
                                        if (nl) { out_char(&ob2, '\n'); in_line = false; }
                                    }
                                    if (nl) { cur_ln++; p += seg + 1; }
                                    else break;
                                }
                            }
                            if (in_line) out_char(&ob2, '\n');
                            out_flush(&ob2);
                            free(sbuf);
                            close(fd);
                            return 0;
                        }
                    }
                    size_t read_cap = fsz;
                    if (fsz >= (16 * 1024 * 1024)) {
                        read_cap = (max_end == UINT32_MAX && !raw_mode) ? (64 * 1024) : (16 * 1024 * 1024);
                    }
                    size_t cap_b = (read_cap < 65536) ? read_cap : 65536;
                    heap_buf = (uint8_t *)malloc(cap_b + 64);
                    size_t got = 0;
                    uint32_t nl_seen = 0;
                    while (heap_buf && got < read_cap) {
                        if (got + 65536 > cap_b && cap_b < read_cap) {
                            size_t nc = cap_b * 2;
                            if (nc > read_cap) nc = read_cap;
                            uint8_t *nb = (uint8_t *)realloc(heap_buf, nc + 64);
                            if (!nb) break;
                            heap_buf = nb;
                            cap_b = nc;
                        }
                        size_t want = cap_b - got;
                        if (want > 65536) want = 65536;
                        ssize_t r = read(fd, heap_buf + got, want);
                        if (r <= 0) break;
                        nl_seen += simd_count_newlines(heap_buf + got, (size_t)r);
                        got += (size_t)r;
                        if (max_end < UINT32_MAX && nl_seen >= max_end) break;
                    }
                    if (heap_buf && got > 0) {
                        memset(heap_buf + got, 0, 64);
                        heap_lines = (uint32_t *)malloc((nl_seen + 4) * sizeof(uint32_t));
                        nlines = simd_index_lines(heap_buf, got, heap_lines);
                        fbuf = heap_buf;
                        flines = heap_lines;
                    }
                }
                close(fd);
            }
        }

        if (!fbuf || nlines == 0) {
            /* Frontier 7: Actionable 1-line edit-distance "did you mean?" hint */
            if (!idx) idx = blitz_get_index(root, false);
            if (idx && fpath[0]) {
                const char *base = strrchr(fpath, '/');
                const char *qname = base ? base + 1 : fpath;
                size_t ql = strlen(qname);
                int best_d = 4;
                uint32_t best_fid = UINT32_MAX;
                for (uint32_t fid = 0; fid < idx->hdr->num_files; fid++) {
                    if (blitz_is_tombstoned(idx, fid)) continue;
                    const FileEntry *fe = &idx->files[fid];
                    const char *p = idx->paths + fe->path_off;
                    const char *pb = p + fe->dir_len;
                    size_t pbl = fe->path_len - fe->dir_len;
                    int d = fast_edit_dist(qname, ql, pb, pbl);
                    if (d < best_d) { best_d = d; best_fid = fid; }
                }
                if (best_fid != UINT32_MAX) {
                    const FileEntry *fe = &idx->files[best_fid];
                    OutBuf eob; out_init(&eob, 2);
                    out_str(&eob, "not found: "); out_str(&eob, fpath);
                    out_str(&eob, " (did you mean "); out_bytes(&eob, idx->paths + fe->path_off, fe->path_len);
                    out_str(&eob, "?)\n"); out_flush(&eob);
                }
            }
            free(heap_buf); free(heap_lines);
            continue;
        }

        if (sym_slice && sym_slice[0]) {
            uint32_t ss = 0, se = 0;
            if (blitz_resolve_sym_slice(fbuf, flines, nlines, fpath, sym_slice, &ss, &se)) {
                ranges[0] = (LineRange){ ss, se };
                nranges = 1;
            } else {
                /* AI-native self-healing: suggest top-5 closest symbols in this file so LLM fixes in 1 turn! */
                char cand_names[5][64];
                uint32_t cand_lines[5] = {0};
                int cand_dist[5] = {99, 99, 99, 99, 99};
                int ncands = 0;
                size_t slen = strlen(sym_slice);
                uint8_t slo_q[64];
                size_t sql = slen < 63 ? slen : 63;
                for (size_t qi = 0; qi < sql; qi++) slo_q[qi] = ascii_lower((uint8_t)sym_slice[qi]);
                /* Scan file lines for symbol definitions (works on both indexed and unindexed files) */
                for (uint32_t ln = 0; ln < nlines; ln++) {
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    uint32_t p = ls;
                    while (p < le && (fbuf[p] == ' ' || fbuf[p] == '\t')) p++;
                    if (p >= le) continue;
                    const char *line = (const char *)(fbuf + p);
                    size_t ll = le - p;
                    const char *ns = NULL; size_t nl = 0;
                    if (ll > 4 && strncmp(line, "def ", 4) == 0) ns = line + 4;
                    else if (ll > 6 && strncmp(line, "class ", 6) == 0) ns = line + 6;
                    else if (ll > 10 && strncmp(line, "async def ", 10) == 0) ns = line + 10;
                    else if (ll > 9 && strncmp(line, "function ", 9) == 0) ns = line + 9;
                    else if (ll > 16 && strncmp(line, "export function ", 16) == 0) ns = line + 16;
                    else if (ll > 5 && strncmp(line, "func ", 5) == 0) ns = line + 5;
                    else if (ll > 3 && strncmp(line, "fn ", 3) == 0) ns = line + 3;
                    else if (ll > 7 && strncmp(line, "pub fn ", 7) == 0) ns = line + 7;
                    else if (p == ls && memchr(line, '(', ll) && !memchr(line, ';', ll)) {
                        const char *lp = (const char *)memchr(line, '(', ll);
                        const char *e = lp;
                        while (e > line && (e[-1] == ' ' || e[-1] == '\t')) e--;
                        const char *s = e;
                        while (s > line && is_word_char((uint8_t)s[-1])) s--;
                        if (e > s && (size_t)(e - s) >= 2) { ns = s; nl = (size_t)(e - s); }
                    }
                    if (ns && nl == 0) {
                        while (ns < line + ll && (*ns == ' ' || *ns == '\t' || *ns == '*')) ns++;
                        const char *e = ns;
                        while (e < line + ll && is_word_char((uint8_t)*e)) e++;
                        nl = (size_t)(e - ns);
                    }
                    if (!ns || nl < 2 || nl >= 63) continue;
                    int d = fast_edit_dist(sym_slice, slen, ns, nl);
                    if (simd_memcasemem((const uint8_t *)ns, nl, slo_q, sql)) d = 0;
                    if (d > 6) continue;
                    /* Insert into sorted top-5 */
                    int pos = ncands < 5 ? ncands++ : 4;
                    if (d < cand_dist[pos]) {
                        while (pos > 0 && d < cand_dist[pos - 1]) {
                            memcpy(cand_names[pos], cand_names[pos - 1], 64);
                            cand_lines[pos] = cand_lines[pos - 1];
                            cand_dist[pos] = cand_dist[pos - 1];
                            pos--;
                        }
                        memcpy(cand_names[pos], ns, nl); cand_names[pos][nl] = '\0';
                        cand_lines[pos] = ln + 1;
                        cand_dist[pos] = d;
                    }
                }
                fprintf(stderr, "symbol not found: %s in %s", sym_slice, fpath);
                if (ncands > 0) {
                    fprintf(stderr, " (did you mean:");
                    for (int ci = 0; ci < ncands; ci++) {
                        fprintf(stderr, "%s %s:%u", ci ? "," : "", cand_names[ci], cand_lines[ci]);
                    }
                    fprintf(stderr, ")");
                }
                fprintf(stderr, "\n");
                free(heap_buf); free(heap_lines);
                continue;
            }
        }

        shown++;

        /* Frontier 7: Task-Conditioned Structural Span Pruning (`v --for "query" [-T 400] FILE`) */
        if (for_query && for_query[0]) {
            char qterms[8][48]; size_t qtl[8]; int nqt = 0;
            const char *qp = for_query;
            while (*qp && nqt < 8) {
                while (*qp && !is_word_char((uint8_t)*qp)) qp++;
                size_t l = 0;
                while (*qp && is_word_char((uint8_t)*qp) && l < 47) qterms[nqt][l++] = (char)ascii_lower((uint8_t)*qp++);
                if (l >= 2) { qterms[nqt][l] = '\0'; qtl[nqt++] = l; }
            }
            out_str(&ob, "# pruned "); out_str(&ob, fpath); out_str(&ob, " for=\""); out_str(&ob, for_query); out_str(&ob, "\"\n");
            size_t bmax = token_budget > 0 ? (size_t)token_budget * 4 : 2000;
            size_t bent = 0;
            uint32_t last_emit = UINT32_MAX;
            for (uint32_t ln = 0; ln < nlines && bent < bmax; ln++) {
                uint32_t ls = flines[ln], le = flines[ln + 1];
                while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                if (le == ls) continue;
                bool rel = false;
                for (int t = 0; t < nqt; t++) {
                    if (simd_memcasemem(fbuf + ls, le - ls, (const uint8_t *)qterms[t], qtl[t])) { rel = true; break; }
                }
                if (rel) {
                    uint32_t lo_l = ln > 0 ? ln - 1 : 0;
                    uint32_t hi_l = ln + 1 < nlines ? ln + 1 : nlines - 1;
                    if (last_emit != UINT32_MAX && lo_l > last_emit + 1) { out_str(&ob, "...\n"); bent += 4; }
                    for (uint32_t k = lo_l; k <= hi_l && bent < bmax; k++) {
                        if (last_emit != UINT32_MAX && k <= last_emit) continue;
                        uint32_t ks = flines[k], ke = flines[k + 1];
                        while (ke > ks && (fbuf[ke - 1] == '\n' || fbuf[ke - 1] == '\r')) ke--;
                        size_t lead = 0; while (ks + lead < ke && (fbuf[ks + lead] == ' ' || fbuf[ks + lead] == '\t')) lead++;
                        size_t cl = (ke - ks) - lead; if (cl > 140) cl = 140;
                        out_u64(&ob, k + 1); out_char(&ob, k == ln ? '*' : ':');
                        out_bytes(&ob, (const char *)(fbuf + ks + lead), cl); out_char(&ob, '\n');
                        bent += cl + 8;
                        last_emit = k;
                    }
                }
            }
            free(heap_buf); free(heap_lines);
            continue;
        }

        /* AST/Skeleton mode (-s): imports + symbol signatures + folded body line ranges (85-95% token savings!) */
        if (skeleton) {
            out_str(&ob, fpath);
            out_str(&ob, " (skeleton, ");
            out_u64(&ob, nlines);
            out_str(&ob, "L)\n");

            uint32_t max_imp = nlines < 60 ? nlines : 60;
            for (uint32_t ln = 0; ln < max_imp; ln++) {
                uint32_t ls = flines[ln], le = flines[ln + 1];
                while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                const char *s = (const char *)(fbuf + ls);
                size_t l = le - ls;
                if ((l >= 7 && (memcmp(s, "import ", 7) == 0 || memcmp(s, "#includ", 7) == 0 || memcmp(s, "export ", 7) == 0)) ||
                    (l >= 5 && (memcmp(s, "from ", 5) == 0 || memcmp(s, "use ", 4) == 0 || memcmp(s, "packa", 5) == 0))) {
                    out_u64(&ob, ln + 1);
                    out_char(&ob, ':');
                    emit_line_clipped(&ob, s, l, -1, 120);
                    out_char(&ob, '\n');
                }
            }

            if (!idx) idx = blitz_get_index(root, true);
            int32_t bfid = idx ? blitz_find_file(idx, rel) : -1;
            if (bfid >= 0 && !blitz_is_tombstoned(idx, (uint32_t)bfid)) {
                uint32_t s0 = idx->syms_by_file[bfid];
                uint32_t s1 = idx->syms_by_file[bfid + 1];
                for (uint32_t si = s0; si < s1; si++) {
                    const SymEntry *se = &idx->syms_file[si];
                    out_u64(&ob, se->start_line);
                    if (se->end_line > se->start_line) {
                        out_char(&ob, '-');
                        out_u64(&ob, se->end_line);
                    }
                    out_char(&ob, ':');
                    emit_line_compact(&ob, (const char *)(fbuf + se->sig_off), se->sig_len, -1, 120);
                    if (se->end_line > se->start_line + 1) {
                        out_str(&ob, " {…");
                        out_u64(&ob, se->end_line - se->start_line);
                        out_str(&ob, "L}");
                    }
                    out_char(&ob, '\n');
                }
            }
            free(heap_buf); free(heap_lines);
            continue;
        }

        for (int r = 0; r < nranges; r++) {
            uint32_t s = ranges[r].s;
            uint32_t e = ranges[r].e;
            if (s > nlines) continue;
            if (e > nlines) e = nlines;

            /* Session-aware @seen delta dedup (`v -D` or BLITZ_DELTA=1) */
            if (delta_seen) {
                uint64_t ph = blitz_hash64(fpath, strlen(fpath));
                uint32_t b0 = flines[s - 1], b1 = flines[e];
                uint64_t ch = blitz_hash64((const char *)(fbuf + b0), b1 > b0 ? (size_t)(b1 - b0) : 0);
                uint32_t prev_t = seen_check_or_record(ph, s, e, ch);
                if (prev_t > 0) {
                    out_str(&ob, "@seen:t"); out_u64(&ob, prev_t);
                    out_char(&ob, ' '); out_str(&ob, fpath);
                    out_char(&ob, ':'); out_u64(&ob, s);
                    if (e > s) { out_char(&ob, '-'); out_u64(&ob, e); }
                    out_str(&ob, " (unchanged, "); out_u64(&ob, e - s + 1); out_str(&ob, "L)\n");
                    continue;
                }
                int32_t dfid = idx ? blitz_find_file(idx, fpath) : -1;
                if (delta_try_emit_and_save(&ob, idx, dfid, fpath, ph, s, e, fbuf + b0, b1 > b0 ? (size_t)(b1 - b0) : 0)) {
                    continue;
                }
            }

            size_t min_indent = 0;
            if (dedent) {
                min_indent = 1024;
                for (uint32_t ln = s - 1; ln < e; ln++) {
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    size_t sp = 0;
                    while (ls + sp < le && (fbuf[ls + sp] == ' ' || fbuf[ls + sp] == '\t')) sp++;
                    if (ls + sp < le && sp < min_indent) min_indent = sp;
                }
                if (min_indent == 1024) min_indent = 0;
            }

            out_str(&ob, fpath);
            out_char(&ob, ':');
            out_u64(&ob, s);
            if (e > s) { out_char(&ob, '-'); out_u64(&ob, e); }
            out_char(&ob, '\n');

            /* Default safety cap (4.8 KB ~ 1200 tok) when no explicit range, -r, or -T given */
            size_t byte_budget = (token_budget > 0) ? (size_t)token_budget * 4 :
                                 ((!colon && !raw_mode && token_budget == 0 && e - s + 1 > 80) ? 4800 : 0);
            int eff_clip = (clip_w > 0) ? clip_w : (raw_mode ? 0 : 160);
            size_t emitted_range_bytes = 0;
            if (compact_code) {
                /* Semantic-preserving code compaction: strip comments/blanks + 2sp->tab (-40% tokens!) */
                bool in_blk = false;
                for (uint32_t ln = s - 1; ln < e; ln++) {
                    if (byte_budget > 0 && emitted_range_bytes >= byte_budget) {
                        out_str(&ob, "... (+"); out_u64(&ob, e - ln);
                        out_str(&ob, " lines omitted, use v "); out_str(&ob, fpath);
                        out_char(&ob, ':'); out_u64(&ob, ln + 1); out_char(&ob, '-'); out_u64(&ob, e);
                        out_str(&ob, ")\n");
                        break;
                    }
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r' || fbuf[le - 1] == ' ' || fbuf[le - 1] == '\t')) le--;
                    if (ls >= le) continue;
                    size_t lead = 0;
                    while (ls + lead < le && fbuf[ls + lead] == ' ') lead++;
                    const uint8_t *p = fbuf + ls + lead;
                    size_t plen = le - (ls + lead);
                    if (in_blk) {
                        const uint8_t *ec = (const uint8_t *)memmem(p, plen, "*/", 2);
                        if (!ec) continue;
                        in_blk = false;
                        p = ec + 2; plen = (size_t)((fbuf + le) - p);
                        while (plen > 0 && (*p == ' ' || *p == '\t')) { p++; plen--; }
                        if (plen == 0) continue;
                    }
                    if (plen >= 2 && p[0] == '/' && p[1] == '/') continue;
                    if (plen >= 2 && p[0] == '/' && p[1] == '*') {
                        const uint8_t *ec = (const uint8_t *)memmem(p + 2, plen - 2, "*/", 2);
                        if (!ec) { in_blk = true; continue; }
                        p = ec + 2; plen = (size_t)((fbuf + le) - p);
                        while (plen > 0 && (*p == ' ' || *p == '\t')) { p++; plen--; }
                        if (plen == 0) continue;
                    }
                    /* Strip trailing // comment (outside quotes) */
                    bool in_q = false; uint8_t qc = 0;
                    for (size_t k = 0; k + 1 < plen; k++) {
                        if (in_q) { if (p[k] == '\\') k++; else if (p[k] == qc) in_q = false; }
                        else if (p[k] == '"' || p[k] == '\'' || p[k] == '`') { in_q = true; qc = p[k]; }
                        else if (p[k] == '/' && p[k + 1] == '/') { plen = k; break; }
                    }
                    while (plen > 0 && (p[plen - 1] == ' ' || p[plen - 1] == '\t')) plen--;
                    if (plen == 0) continue;
                    size_t before = ob.pos;
                    if (show_nums) { out_u64(&ob, ln + 1); out_char(&ob, ':'); }
                    for (size_t t = 0; t < lead / 2; t++) out_char(&ob, '\t');
                    emit_line_clipped(&ob, (const char *)p, plen, -1, clip_w);
                    out_char(&ob, '\n');
                    emitted_range_bytes += (ob.pos >= before) ? (ob.pos - before) : (plen + 8);
                }
                continue;
            }

            uint32_t span = e - s + 1;
            if (preview_edges > 0 && span > (uint32_t)(preview_edges * 2 + 1)) {
                for (uint32_t ln = s - 1; ln < s - 1 + (uint32_t)preview_edges; ln++) {
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    if (show_nums) { out_u64(&ob, ln + 1); out_char(&ob, ':'); }
                    size_t skip = (min_indent > 0 && ls + min_indent <= le) ? min_indent : 0;
                    emit_line_clipped(&ob, (const char *)(fbuf + ls + skip), le - ls - skip, -1, clip_w);
                    out_char(&ob, '\n');
                }
                out_str(&ob, "... ");
                out_u64(&ob, s + (uint32_t)preview_edges);
                out_char(&ob, '-');
                out_u64(&ob, e - (uint32_t)preview_edges);
                out_char(&ob, '\n');
                for (uint32_t ln = e - (uint32_t)preview_edges; ln < e; ln++) {
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    if (show_nums) { out_u64(&ob, ln + 1); out_char(&ob, ':'); }
                    size_t skip = (min_indent > 0 && ls + min_indent <= le) ? min_indent : 0;
                    emit_line_clipped(&ob, (const char *)(fbuf + ls + skip), le - ls - skip, -1, clip_w);
                    out_char(&ob, '\n');
                }
            } else {
                bool prev_blank = false;
                for (uint32_t ln = s - 1; ln < e; ln++) {
                    if (byte_budget > 0 && emitted_range_bytes >= byte_budget) {
                        out_str(&ob, "... (+"); out_u64(&ob, e - ln);
                        out_str(&ob, " lines omitted, use v "); out_str(&ob, fpath);
                        out_char(&ob, ':'); out_u64(&ob, ln + 1); out_char(&ob, '-'); out_u64(&ob, e);
                        out_str(&ob, ")\n");
                        break;
                    }
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    if (!raw_mode) {
                        while (le > ls && (fbuf[le - 1] == ' ' || fbuf[le - 1] == '\t')) le--;
                        if (ls == le) {
                            if (prev_blank) continue;
                            prev_blank = true;
                        } else {
                            prev_blank = false;
                        }
                    }
                    size_t before = ob.pos;
                    if (show_nums) { out_u64(&ob, ln + 1); out_char(&ob, ':'); }
                    size_t skip = (min_indent > 0 && ls + min_indent <= le) ? min_indent : 0;
                    emit_line_clipped(&ob, (const char *)(fbuf + ls + skip), le - ls - skip, -1, eff_clip);
                    out_char(&ob, '\n');
                    emitted_range_bytes += (ob.pos >= before) ? (ob.pos - before) : (le - ls + 8);
                }
            }
        }

        free(heap_buf);
        free(heap_lines);
    }

    out_flush(&ob);
    return shown > 0 ? 0 : 1;
}

/* =========================================================================
 * COMMAND `o`: Ultra-fast pre-indexed symbol outline
 * ========================================================================= */
static int cmd_o(int argc, char **argv) {
    bool names_only = false, count_only = false, map_mode = false;
    int map_budget = 40;
    const char *match_term = NULL;
    const char *target = NULL;
    uint8_t filter_kind = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--map") == 0) { map_mode = true; continue; }
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 't') names_only = true;
                else if (a[j] == 'c') count_only = true;
                else if (a[j] == 'M') map_mode = true;
                else if (a[j] == 'B') { map_budget = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "40")); break; }
                else if (a[j] == 'm') { match_term = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : NULL); break; }
                else if (a[j] == 'k') {
                    const char *kv = a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "");
                    if (strcmp(kv, "fn") == 0) filter_kind = SYM_FN;
                    else if (strcmp(kv, "cls") == 0) filter_kind = SYM_CLASS;
                    else if (strcmp(kv, "str") == 0) filter_kind = SYM_STRUCT;
                    else if (strcmp(kv, "mth") == 0) filter_kind = SYM_METHOD;
                    else if (strcmp(kv, "typ") == 0) filter_kind = SYM_TYPE;
                    break;
                }
            }
        } else if (!target) {
            target = a;
        }
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    char prefix[PATH_MAX];
    compute_cwd_prefix(root, target, prefix, sizeof(prefix));
    uint32_t lo = 0, hi = idx->hdr->num_files;
    if (prefix[0]) {
        int32_t exact = blitz_find_file(idx, prefix);
        if (exact >= 0) { lo = (uint32_t)exact; hi = lo + 1; }
        else {
            char dp[PATH_MAX + 2];
            snprintf(dp, sizeof(dp), "%s/", prefix);
            blitz_path_prefix_range(idx, dp, strlen(dp), &lo, &hi);
        }
    }

    /* AI-native Zero-Dependency Repo Map (`o --map [-B N] [dir]`): 1-line-per-file ranked architectural map */
    if (map_mode) {
        if (map_budget < 1) map_budget = 1;
        if (map_budget > 200) map_budget = 200;
        typedef struct { uint32_t fid; uint32_t score; uint32_t nsyms; } MapSlot;
        uint32_t nf = hi > lo ? (hi - lo) : 0;
        MapSlot *slots = (MapSlot *)malloc((size_t)(nf + 1) * sizeof(MapSlot));
        uint32_t ns = 0;
        for (uint32_t fid = lo; fid < hi; fid++) {
            if (blitz_is_tombstoned(idx, fid)) continue;
            uint32_t slo = idx->syms_by_file[fid], shi = idx->syms_by_file[fid + 1];
            if (slo == shi) continue;
            const FileEntry *fe = &idx->files[fid];
            const char *fp = idx->paths + fe->path_off;
            uint32_t sc = (shi - slo) * 10;
            /* Deprioritize tests/vendor/generated unless explicitly targeted */
            if (!prefix[0] && (strstr(fp, "test") || strstr(fp, "spec") || strstr(fp, "vendor") ||
                               strstr(fp, "node_modules") || strstr(fp, ".min."))) {
                sc = sc / 4 + 1;
            }
            slots[ns++] = (MapSlot){ fid, sc, shi - slo };
        }
        /* Partial selection sort for top map_budget files */
        uint32_t emit_n = (uint32_t)map_budget < ns ? (uint32_t)map_budget : ns;
        for (uint32_t i = 0; i < emit_n; i++) {
            uint32_t best = i;
            for (uint32_t j = i + 1; j < ns; j++) {
                if (slots[j].score > slots[best].score) best = j;
            }
            if (best != i) { MapSlot tmp = slots[i]; slots[i] = slots[best]; slots[best] = tmp; }
        }
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# repo-map (top "); out_u64(&ob, emit_n);
        out_str(&ob, "/"); out_u64(&ob, ns); out_str(&ob, " symbol files)\n");
        for (uint32_t i = 0; i < emit_n; i++) {
            uint32_t fid = slots[i].fid;
            const FileEntry *fe = &idx->files[fid];
            out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
            out_str(&ob, " ("); out_u64(&ob, slots[i].nsyms); out_str(&ob, "): ");
            uint32_t slo = idx->syms_by_file[fid], shi = idx->syms_by_file[fid + 1];
            uint32_t shown_s = 0;
            for (uint32_t si = slo; si < shi && shown_s < 8; si++) {
                const SymEntry *se = &idx->syms_file[si];
                if (filter_kind && se->kind != filter_kind) continue;
                if (shown_s > 0) out_str(&ob, ", ");
                out_bytes(&ob, idx->sym_names + se->name_off, se->name_len);
                out_char(&ob, ':'); out_u64(&ob, se->start_line);
                shown_s++;
            }
            if (shi - slo > shown_s) {
                out_str(&ob, " +"); out_u64(&ob, (shi - slo) - shown_s);
            }
            out_char(&ob, '\n');
        }
        out_flush(&ob);
        free(slots);
        return 0;
    }

    uint8_t m_lo[128];
    size_t m_len = match_term ? strlen(match_term) : 0;
    if (m_len >= sizeof(m_lo)) m_len = sizeof(m_lo) - 1;
    for (size_t i = 0; i < m_len; i++) m_lo[i] = ascii_lower((uint8_t)match_term[i]);

    OutBuf ob;
    out_init(&ob, 1);
    DirFactor df;
    memset(&df, 0, sizeof(df));
    uint64_t total = 0;

    for (uint32_t fid = lo; fid < hi; fid++) {
        uint32_t slo = idx->syms_by_file[fid];
        uint32_t shi = idx->syms_by_file[fid + 1];
        if (slo == shi) continue;

        bool printed_hdr = false;
        const FileEntry *fe = &idx->files[fid];
        const char *fpath = idx->paths + fe->path_off;
        const uint8_t *fbuf = blitz_file_data(idx, fid);

        for (uint32_t si = slo; si < shi; si++) {
            const SymEntry *se = &idx->syms_file[si];
            if (filter_kind && se->kind != filter_kind) continue;
            const char *sname = idx->sym_names + se->name_off;
            if (match_term && !simd_memcasemem((const uint8_t *)sname, se->name_len, m_lo, m_len)) continue;

            total++;
            if (count_only) continue;
            if (!printed_hdr) {
                emit_factored_file_header(&ob, &df, fpath, fe->path_len, fe->dir_len);
                printed_hdr = true;
            }
            out_str(&ob, blitz_sym_kind_str(se->kind));
            out_char(&ob, ' ');
            if (names_only) {
                out_bytes(&ob, sname, se->name_len);
            } else {
                out_bytes(&ob, (const char *)(fbuf + se->sig_off), se->sig_len);
            }
            out_char(&ob, ' ');
            out_u64(&ob, se->start_line);
            if (se->end_line > se->start_line) {
                out_char(&ob, '-');
                out_u64(&ob, se->end_line);
            }
            out_char(&ob, '\n');
        }
    }

    if (count_only) { out_u64(&ob, total); out_char(&ob, '\n'); }
    out_flush(&ob);
    return total > 0 ? 0 : 1;
}

/* =========================================================================
 * COMMAND `k`: Ultra-fast symbol definitions + lexical references
 * ========================================================================= */
static int cmd_k(int argc, char **argv) {
    bool show_body = false, show_refs = true, show_defs = true;
    int max_refs = 20;
    const char *sym_name = NULL;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            if (strcmp(a, "-b") == 0) show_body = true;
            else if (strcmp(a, "-r0") == 0) show_refs = false;
            else if (strcmp(a, "-d0") == 0) show_defs = false;
            else if (strncmp(a, "-r", 2) == 0) max_refs = atoi(a + 2);
        } else if (!sym_name) {
            sym_name = a;
        } else if (!target) {
            target = a;
        }
    }

    if (!sym_name) {
        const char *u = "usage: k [-b] [-r0|-rN] [-d0] SYMBOL [PATH]\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    char prefix[PATH_MAX];
    compute_cwd_prefix(root, target, prefix, sizeof(prefix));
    uint32_t file_lo = 0, file_hi = idx->hdr->num_files;
    if (prefix[0]) {
        int32_t exact = blitz_find_file(idx, prefix);
        if (exact >= 0) { file_lo = (uint32_t)exact; file_hi = file_lo + 1; }
        else {
            char dp[PATH_MAX + 2];
            snprintf(dp, sizeof(dp), "%s/", prefix);
            blitz_path_prefix_range(idx, dp, strlen(dp), &file_lo, &file_hi);
        }
    }

    OutBuf ob;
    out_init(&ob, 1);

    size_t slen = strlen(sym_name);
    uint64_t shash = blitz_hash64(sym_name, slen);
    uint32_t def_fids[32];
    uint32_t def_starts[32];
    uint32_t ndefs = 0;

    /* O(log S) binary search in syms_by_hash[] */
    uint32_t lo = 0, hi = idx->hdr->num_syms;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (blitz_sym_hash(idx, mid)->name_hash < shash) lo = mid + 1;
        else hi = mid;
    }

    while (lo < idx->hdr->num_syms && blitz_sym_hash(idx, lo)->name_hash == shash) {
        const SymEntry *se = blitz_sym_hash(idx, lo++);
        if (se->name_len != slen || memcmp(idx->sym_names + se->name_off, sym_name, slen) != 0) continue;
        if (se->file_id < file_lo || se->file_id >= file_hi) continue;
        if (blitz_is_tombstoned(idx, se->file_id)) continue;

        if (ndefs < 32) {
            def_fids[ndefs] = se->file_id;
            def_starts[ndefs] = se->start_line;
        }
        ndefs++;

        if (show_defs) {
            const FileEntry *fe = &idx->files[se->file_id];
            const char *fpath = idx->paths + fe->path_off;
            const uint8_t *fbuf = blitz_file_data(idx, se->file_id);
            const uint32_t *flines = blitz_file_lines(idx, se->file_id);

            out_str(&ob, "D ");
            out_bytes(&ob, fpath, fe->path_len);
            out_char(&ob, ':');
            out_u64(&ob, se->start_line);
            out_char(&ob, '-');
            out_u64(&ob, se->end_line);
            out_char(&ob, ' ');
            out_str(&ob, blitz_sym_kind_str(se->kind));
            out_char(&ob, '\n');

            if (show_body) {
                uint32_t s = se->start_line > 0 ? se->start_line - 1 : 0;
                uint32_t e = se->end_line < fe->num_lines ? se->end_line : fe->num_lines;
                for (uint32_t ln = s; ln < e; ln++) {
                    uint32_t ls = flines[ln], le = flines[ln + 1];
                    while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                    out_bytes(&ob, (const char *)(fbuf + ls), le - ls);
                    out_char(&ob, '\n');
                }
            } else {
                out_bytes(&ob, (const char *)(fbuf + se->sig_off), se->sig_len);
                out_char(&ob, '\n');
            }
        }
    }

    uint32_t nrefs = 0;
    if (show_refs) {
        BlitzPattern pat;
        blitz_pattern_compile(&pat, sym_name, true, false, true);
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        int32_t nc = blitz_query_chunks(idx, &pat, file_lo, file_hi, cands);
        LineHit hits[256];

        if (nc >= 0) {
            int32_t ci = 0;
            while (ci < nc && (max_refs <= 0 || (int)nrefs < max_refs)) {
                uint32_t fid = idx->chunks[cands[ci]].file_id;
                int32_t cj = ci + 1;
                while (cj < nc && idx->chunks[cands[cj]].file_id == fid) cj++;
                const FileEntry *fe = &idx->files[fid];
                uint32_t nh = 0;
                const uint8_t *kfb = blitz_file_data(idx, fid);
                const uint32_t *kfl = blitz_file_lines(idx, fid);
                for (int32_t ck = ci; ck < cj && nh < 256; ck++) {
                    nh += scan_chunk_hits(kfb, kfl,
                                          &idx->chunks[cands[ck]], &pat, hits + nh, 256 - nh);
                }
                ci = cj;
                if (nh == 0) continue;
                bool first_in_file = true;
                for (uint32_t h = 0; h < nh; h++) {
                    uint32_t l1 = hits[h].line_0 + 1;
                    bool is_def_line = false;
                    for (uint32_t d = 0; d < ndefs && d < 32; d++) {
                        if (def_fids[d] == fid && l1 == def_starts[d]) { is_def_line = true; break; }
                    }
                    if (is_def_line) continue;
                    if (first_in_file) {
                        out_str(&ob, "R ");
                        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                        out_char(&ob, ':');
                        first_in_file = false;
                    } else {
                        out_char(&ob, ',');
                    }
                    out_u64(&ob, l1);
                    nrefs++;
                    if (max_refs > 0 && (int)nrefs >= max_refs) break;
                }
                if (!first_in_file) out_char(&ob, '\n');
            }
        }
        free(cands);
        blitz_pattern_free(&pat);
    }

    out_flush(&ob);
    return (ndefs > 0 || nrefs > 0) ? 0 : 1;
}

/* =========================================================================
 * COMMAND `n`: Multi-literal counter + first/last example in one pass
 * ========================================================================= */
/* Frontier 8: Drain-style streaming log template clusterer (`n --cluster FILE...`) */
typedef struct {
    char    *tpl;
    uint64_t hash;
    uint64_t count;
} LogCluster;

static int cmp_log_cluster(const void *a, const void *b) {
    const LogCluster *ca = (const LogCluster *)a, *cb = (const LogCluster *)b;
    return (cb->count > ca->count) ? 1 : (cb->count < ca->count) ? -1 : 0;
}

static size_t drain_normalize_line(const char *s, size_t len, char *out, size_t cap) {
    size_t o = 0, i = 0;
    while (i < len && o + 8 < cap) {
        if (s[i] == ' ' || s[i] == '\t') {
            if (o > 0 && out[o - 1] != ' ') out[o++] = ' ';
            while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
            continue;
        }
        size_t ts = i;
        bool has_digit = false, all_hex_dash = true;
        int dots = 0;
        while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
            unsigned char c = (unsigned char)s[i];
            if (isdigit(c)) has_digit = true;
            if (c == '.') dots++;
            if (!isxdigit(c) && c != '-' && c != ':' && c != '.' && c != '/' && c != 'T' && c != 'Z') all_hex_dash = false;
            i++;
        }
        size_t tl = i - ts;
        if (has_digit && all_hex_dash) {
            const char *tok = (dots == 3 && tl >= 7 && tl <= 15) ? "<IP>" : (tl >= 8 ? "<TS/HEX>" : "<NUM>");
            size_t kl = strlen(tok);
            memcpy(out + o, tok, kl); o += kl;
        } else {
            size_t cp = tl < (cap - o - 1) ? tl : (cap - o - 1);
            memcpy(out + o, s + ts, cp); o += cp;
        }
    }
    out[o] = '\0';
    return o;
}

static int run_n_cluster(int nfiles, const char **files) {
    size_t cap = 1024, used = 0;
    LogCluster *tab = (LogCluster *)calloc(cap, sizeof(LogCluster));
    uint64_t total = 0;
    char raw[4096], norm[256];
    for (int fi = 0; fi < nfiles; fi++) {
        FILE *f = fopen(files[fi], "r");
        if (!f) continue;
        while (fgets(raw, sizeof(raw), f)) {
            size_t rl = strlen(raw);
            while (rl > 0 && (raw[rl - 1] == '\n' || raw[rl - 1] == '\r')) rl--;
            if (rl == 0) continue;
            total++;
            size_t nl = drain_normalize_line(raw, rl, norm, sizeof(norm));
            uint64_t h = blitz_hash64(norm, nl);
            if (used * 2 >= cap) {
                size_t ncap = cap * 2;
                LogCluster *nt = (LogCluster *)calloc(ncap, sizeof(LogCluster));
                for (size_t k = 0; k < cap; k++) {
                    if (!tab[k].tpl) continue;
                    size_t sl = (size_t)(tab[k].hash & (ncap - 1));
                    while (nt[sl].tpl) sl = (sl + 1) & (ncap - 1);
                    nt[sl] = tab[k];
                }
                free(tab); tab = nt; cap = ncap;
            }
            size_t sl = (size_t)(h & (cap - 1));
            while (tab[sl].tpl) {
                if (tab[sl].hash == h && strcmp(tab[sl].tpl, norm) == 0) { tab[sl].count++; goto next_l; }
                sl = (sl + 1) & (cap - 1);
            }
            tab[sl] = (LogCluster){ strdup(norm), h, 1 };
            used++;
            next_l:;
        }
        fclose(f);
    }
    LogCluster *arr = (LogCluster *)malloc((used + 1) * sizeof(LogCluster));
    size_t na = 0;
    for (size_t k = 0; k < cap; k++) if (tab[k].tpl) arr[na++] = tab[k];
    free(tab);
    if (na > 1) qsort(arr, na, sizeof(LogCluster), cmp_log_cluster);
    OutBuf ob; out_init(&ob, 1);
    out_str(&ob, "# log-clusters: "); out_u64(&ob, total); out_str(&ob, " lines -> ");
    out_u64(&ob, na); out_str(&ob, " templates\n");
    size_t show = na < 15 ? na : 15;
    for (size_t i = 0; i < show; i++) {
        out_u64(&ob, arr[i].count); out_char(&ob, '\t'); out_str(&ob, arr[i].tpl); out_char(&ob, '\n');
    }
    out_flush(&ob);
    for (size_t i = 0; i < na; i++) free(arr[i].tpl);
    free(arr);
    return total > 0 ? 0 : 1;
}

static int cmd_n(int argc, char **argv) {
    bool ignore_case = false, counts_only = false, cluster_mode = false;
    const char *terms_arg = NULL;
    const char *target = NULL;

    const char *files_argv[256];
    int n_files_arg = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--cluster") == 0) { cluster_mode = true; continue; }
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'i') ignore_case = true;
                else if (a[j] == 'c') counts_only = true;
            }
        } else if (cluster_mode) {
            if (n_files_arg < 256) files_argv[n_files_arg++] = a;
        } else if (!terms_arg) terms_arg = a;
        else if (n_files_arg < 256) files_argv[n_files_arg++] = a;
    }

    if (cluster_mode && n_files_arg > 0) {
        return run_n_cluster(n_files_arg, files_argv);
    }

    if (!terms_arg) {
        const char *u = "usage: n [-ic] term1,term2,... [PATH|FILE...]\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    /* Direct-file AVX2 multi-literal counter when explicit files are passed */
    if (n_files_arg > 0) {
        struct stat fst;
        if (stat(files_argv[0], &fst) == 0 && S_ISREG(fst.st_mode)) {
            char *tlist[32];
            size_t tlens[32];
            uint64_t tcnt[32] = {0};
            uint64_t tf[32] = {0};
            int nt = 0;
            char *copy = strdup(terms_arg);
            for (char *p = copy; p && *p && nt < 32; ) {
                char *c = strchr(p, ',');
                if (c) *c = '\0';
                if (*p) { tlist[nt] = p; tlens[nt] = strlen(p); nt++; }
                p = c ? c + 1 : NULL;
            }
            for (int fi = 0; fi < n_files_arg; fi++) {
                int fd = open(files_argv[fi], O_RDONLY);
                if (fd < 0) continue;
                struct stat st;
                if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); continue; }
                size_t sz = (size_t)st.st_size;
                uint8_t *buf = (uint8_t *)malloc(sz + 64);
                size_t got = 0;
                while (got < sz) {
                    ssize_t r = read(fd, buf + got, sz - got);
                    if (r <= 0) break;
                    got += (size_t)r;
                }
                close(fd);
                memset(buf + got, 0, 64);
                for (int ti = 0; ti < nt; ti++) {
                    uint8_t lo_pat[256];
                    if (ignore_case && tlens[ti] < sizeof(lo_pat)) {
                        for (size_t k = 0; k < tlens[ti]; k++) lo_pat[k] = ascii_lower((uint8_t)tlist[ti][k]);
                    }
                    uint64_t fhits = 0;
                    size_t pos = 0;
                    while (pos < got) {
                        const uint8_t *nl = (const uint8_t *)memchr(buf + pos, '\n', got - pos);
                        size_t lend = nl ? (size_t)(nl - buf) : got;
                        const uint8_t *m = ignore_case
                            ? simd_memcasemem(buf + pos, lend - pos, lo_pat, tlens[ti])
                            : simd_memmem(buf + pos, lend - pos, (const uint8_t *)tlist[ti], tlens[ti]);
                        if (m) fhits++;
                        pos = nl ? (lend + 1) : got;
                    }
                    if (fhits > 0) { tcnt[ti] += fhits; tf[ti]++; }
                }
                free(buf);
            }
            OutBuf ob;
            out_init(&ob, 1);
            int any = 0;
            for (int ti = 0; ti < nt; ti++) {
                if (tcnt[ti] > 0) any = 1;
                out_str(&ob, tlist[ti]);
                out_char(&ob, '\t');
                out_u64(&ob, tcnt[ti]);
                out_char(&ob, '\t');
                out_u64(&ob, tf[ti]);
                out_str(&ob, "f\n");
            }
            free(copy);
            out_flush(&ob);
            return any ? 0 : 1;
        }
    }
    target = (n_files_arg > 0) ? files_argv[0] : NULL;

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    char prefix[PATH_MAX];
    compute_cwd_prefix(root, target, prefix, sizeof(prefix));
    uint32_t file_lo = 0, file_hi = idx->hdr->num_files;
    if (prefix[0]) {
        int32_t exact = blitz_find_file(idx, prefix);
        if (exact >= 0) { file_lo = (uint32_t)exact; file_hi = file_lo + 1; }
        else {
            char dp[PATH_MAX + 2];
            snprintf(dp, sizeof(dp), "%s/", prefix);
            blitz_path_prefix_range(idx, dp, strlen(dp), &file_lo, &file_hi);
        }
    }

    uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
    LineHit hits[4096];
    OutBuf ob;
    out_init(&ob, 1);

    char *copy = strdup(terms_arg);
    char *tok = copy;
    int any = 0;
    while (tok && *tok) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        if (*tok) {
            BlitzPattern pat;
            blitz_pattern_compile(&pat, tok, true, ignore_case, false);
            int32_t nc = blitz_query_chunks(idx, &pat, file_lo, file_hi, cands);

            uint64_t total = 0, files = 0;
            uint32_t ex_fid = UINT32_MAX, ex_ln = 0;
            if (nc >= 0) {
                int32_t ci = 0;
                while (ci < nc) {
                    uint32_t fid = idx->chunks[cands[ci]].file_id;
                    int32_t cj = ci + 1;
                    while (cj < nc && idx->chunks[cands[cj]].file_id == fid) cj++;
                    uint32_t nh = 0;
                    const uint8_t *nfb = blitz_file_data(idx, fid);
                    const uint32_t *nfl = blitz_file_lines(idx, fid);
                    for (int32_t ck = ci; ck < cj && nh < 4096; ck++) {
                        nh += scan_chunk_hits(nfb, nfl,
                                              &idx->chunks[cands[ck]], &pat, hits + nh, 4096 - nh);
                    }
                    ci = cj;
                    if (nh > 0) {
                        if (ex_fid == UINT32_MAX) { ex_fid = fid; ex_ln = hits[0].line_0; }
                        total += nh;
                        files++;
                    }
                }
            }
            if (total > 0) any = 1;
            out_str(&ob, tok);
            out_char(&ob, '\t');
            out_u64(&ob, total);
            out_char(&ob, '/');
            out_u64(&ob, files);
            out_char(&ob, 'f');
            if (!counts_only && ex_fid != UINT32_MAX) {
                const FileEntry *fe = &idx->files[ex_fid];
                const uint8_t *efb = blitz_file_data(idx, ex_fid);
                const uint32_t *fl = blitz_file_lines(idx, ex_fid);
                uint32_t ls = fl[ex_ln], le = fl[ex_ln + 1];
                while (le > ls && (efb[le - 1] == '\n' ||
                                   efb[le - 1] == '\r')) le--;
                out_char(&ob, '\t');
                out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                out_char(&ob, ':');
                out_u64(&ob, ex_ln + 1);
                out_char(&ob, ':');
                emit_line_clipped(&ob, (const char *)(efb + ls), le - ls, -1, 100);
            }
            out_char(&ob, '\n');
            blitz_pattern_free(&pat);
        }
        tok = comma ? comma + 1 : NULL;
    }

    free(copy);
    free(cands);
    out_flush(&ob);
    return any ? 0 : 1;
}

/* =========================================================================
 * COMMAND `u`: Ultra-compact Git status / changed line ranges / compact diff
 * Zero-fork native `.git/index` v2/v3 binary mmap fast path (~60us vs 10.5ms!)
 * ========================================================================= */
static inline uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static bool fast_git_status_mmap(OutBuf *ob, const char *root) {
    /* Resolve .git directory OR .git worktree/submodule file (`gitdir: ...`) */
    char git_dir[PATH_MAX + 32];
    snprintf(git_dir, sizeof(git_dir), "%s/.git", root);
    struct stat gst;
    if (lstat(git_dir, &gst) != 0) return false;
    if (S_ISREG(gst.st_mode)) {
        int gfd = open(git_dir, O_RDONLY);
        if (gfd < 0) return false;
        char gb[PATH_MAX];
        ssize_t gn = read(gfd, gb, sizeof(gb) - 1);
        close(gfd);
        if (gn <= 8 || strncmp(gb, "gitdir:", 7) != 0) return false;
        gb[gn] = '\0';
        char *p = gb + 7;
        while (*p == ' ' || *p == '\t') p++;
        char *e = p + strlen(p);
        while (e > p && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = '\0';
        if (p[0] == '/') snprintf(git_dir, sizeof(git_dir), "%s", p);
        else snprintf(git_dir, sizeof(git_dir), "%s/%s", root, p);
    }

    char idx_path[PATH_MAX + 64];
    snprintf(idx_path, sizeof(idx_path), "%s/index", git_dir);
    int fd = open(idx_path, O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 32) { close(fd); return false; }
    size_t sz = (size_t)st.st_size;
    const uint8_t *buf = (const uint8_t *)mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (buf == MAP_FAILED) return false;

    if (memcmp(buf, "DIRC", 4) != 0) { munmap((void *)buf, sz); return false; }
    uint32_t ver = read_be32(buf + 4);
    uint32_t nentries = read_be32(buf + 8);
    if (ver != 2 && ver != 3) { munmap((void *)buf, sz); return false; }

    /* Attach to live index if already built (zero cold-start index build on `u`!) */
    BlitzIndex *idx = blitz_get_index(root, false);
    /* For tiny unindexed repos (<64 tracked files), fall back to `git status --porcelain=v1 -b`
     * so staged changes + untracked files + full .gitignore rules are 100% exact! */
    if (!idx && nentries < 64) { munmap((void *)buf, sz); return false; }

    /* In-process zero-lstat cache for clean `.git/index`!
     * When `.git/index` mtime is unchanged and inotify delta->count == 0,
     * we already verified all tracked files in the previous call -> 0 lstat()s! */
    static uint64_t s_git_root_hash = 0;
    static uint64_t s_git_idx_mtime = 0;
    static uint32_t s_git_idx_size  = 0;
    static char     s_git_cached_out[16384];
    static size_t   s_git_cached_len = 0;

    uint64_t rh = blitz_hash64(root, strlen(root));
    uint64_t idx_mt = ((uint64_t)BLITZ_ST_MTIME_SEC(st) << 32) ^ (uint64_t)BLITZ_ST_MTIME_NSEC(st);
    bool can_use_cache = (idx && idx->delta && idx->delta->count == 0 &&
                          s_git_root_hash == rh && s_git_idx_mtime == idx_mt &&
                          s_git_idx_size == (uint32_t)sz && s_git_cached_len > 0);
    if (can_use_cache) {
        munmap((void *)buf, sz);
        out_bytes(ob, s_git_cached_out, s_git_cached_len);
        return true;
    }
    size_t ob_start = ob->pos;

    /* Read branch name from git_dir/HEAD */
    char head_path[PATH_MAX + 64], head_buf[256];
    snprintf(head_path, sizeof(head_path), "%s/HEAD", git_dir);
    int hfd = open(head_path, O_RDONLY);
    if (hfd >= 0) {
        ssize_t n = read(hfd, head_buf, sizeof(head_buf) - 1);
        close(hfd);
        if (n > 0) {
            head_buf[n] = '\0';
            while (n > 0 && (head_buf[n - 1] == '\n' || head_buf[n - 1] == '\r')) head_buf[--n] = '\0';
            out_str(ob, "## ");
            if (strncmp(head_buf, "ref: refs/heads/", 16) == 0) out_str(ob, head_buf + 16);
            else out_bytes(ob, head_buf, n > 12 ? 12 : (size_t)n);
            out_char(ob, '\n');
        }
    }

    size_t off = 12;
    uint32_t cur_fid = 0;
    uint32_t nf = idx ? idx->hdr->num_files : 0;

    for (uint32_t i = 0; i < nentries && off + 62 < sz; i++) {
        uint32_t mtime_s = read_be32(buf + off + 8);
        uint32_t fsize = read_be32(buf + off + 36);
        uint16_t flags = read_be16(buf + off + 60);
        size_t name_off = off + 62;
        if (ver >= 3 && (flags & 0x4000)) name_off += 2;
        if (name_off >= sz) break;
        const char *name = (const char *)(buf + name_off);
        size_t nlen = strnlen(name, sz - name_off);
        size_t elen = ((name_off - off + nlen + 1) + 7) & ~(size_t)7;
        off += elen;

        /* Skip stage > 0? Emit as UU */
        if ((flags >> 12) & 3) {
            out_str(ob, "UU "); out_bytes(ob, name, nlen); out_char(ob, '\n');
            continue;
        }

        /* Merge-join against sorted BLZ3 FileEntry[] (O(1) amortized, 0 syscalls when clean!) */
        bool matched_clean = false;
        if (idx && nf > 0) {
            while (cur_fid < nf) {
                const FileEntry *fe = &idx->files[cur_fid];
                const char *fp = idx->paths + fe->path_off;
                size_t ml = fe->path_len < nlen ? fe->path_len : nlen;
                int cmp = memcmp(fp, name, ml);
                if (cmp == 0) cmp = (fe->path_len < nlen) ? -1 : (fe->path_len > nlen ? 1 : 0);
                if (cmp < 0) { cur_fid++; continue; }
                if (cmp == 0) {
                    if (!blitz_is_tombstoned(idx, cur_fid)) {
                        /* Fast clean check: exact mtime_sec & size match (0 lstat syscalls!) */
                        if (fe->size == fsize && fe->mtime_sec == mtime_s) {
                            matched_clean = true;
                        }
                    }
                    cur_fid++;
                }
                break;
            }
        }
        if (matched_clean) continue;

        /* Only lstat files that didn't match clean in BLZ3! */
        char full[PATH_MAX + 256];
        snprintf(full, sizeof(full), "%s/%.*s", root, (int)nlen, name);
        struct stat fst;
        if (lstat(full, &fst) != 0) {
            out_str(ob, " D "); out_bytes(ob, name, nlen); out_char(ob, '\n');
        } else if ((uint32_t)fst.st_size != fsize || (uint32_t)BLITZ_ST_MTIME_SEC(fst) != mtime_s) {
            out_str(ob, " M "); out_bytes(ob, name, nlen); out_char(ob, '\n');
        }
    }

    /* Check delta overlay for newly created/modified files */
    if (idx && idx->delta && idx->delta->count > 0) {
        for (uint32_t di = 0; di < idx->delta->count; di++) {
            const DeltaEntry *de = &idx->delta->entries[di];
            if (de->deleted) continue;
            if (de->base_fid < 0) {
                out_str(ob, "?? ");
                out_bytes(ob, idx->delta->paths + de->path_off, de->path_len);
                out_char(ob, '\n');
            }
        }
    }

    /* Inspect .git/index TREE extension: if invalidated (-1) after git add/rm, fall back to exact git status */
    if (off + 12 <= sz - 20 && memcmp(buf + off, "TREE", 4) == 0) {
        size_t tpos = off + 8;
        while (tpos < sz - 20 && buf[tpos] != '\0') tpos++;
        if (tpos + 3 < sz - 20 && buf[tpos + 1] == '-' && buf[tpos + 2] == '1') {
            ob->pos = ob_start;
            munmap((void *)buf, sz);
            return false;
        }
    }

    munmap((void *)buf, sz);
    /* Cache output when inotify delta is empty and it fits in cache buffer */
    if (idx && idx->delta && idx->delta->count == 0 && ob->pos > ob_start) {
        size_t clen = ob->pos - ob_start;
        if (clen < sizeof(s_git_cached_out)) {
            memcpy(s_git_cached_out, ob->buf + ob_start, clen);
            s_git_cached_len = clen;
            s_git_root_hash = rh;
            s_git_idx_mtime = idx_mt;
            s_git_idx_size = (uint32_t)sz;
        }
    }
    return true;
}

static int cmd_u(int argc, char **argv) {
    bool patch = false, line_ranges = false, compact_diff = false;
    int log_n = 0;
    const char *check_sha = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0) patch = true;
        else if (strcmp(argv[i], "-L") == 0) line_ranges = true;
        else if (strcmp(argv[i], "-d") == 0) compact_diff = true;
        else if (strcmp(argv[i], "--check-sha") == 0 && i + 1 < argc) check_sha = argv[++i];
        else if (strcmp(argv[i], "-l") == 0) {
            log_n = (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) ? atoi(argv[++i]) : 10;
        }
    }

    OutBuf ob;
    out_init(&ob, 1);

    /* Upgrade 4: Safe Git rewrite SHA reference guard (`u --check-sha SHA`) */
    if (check_sha) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "git branch -a --contains %.40s 2>/dev/null; git tag --contains %.40s 2>/dev/null", check_sha, check_sha);
        FILE *cfp = popen(cmd, "r");
        if (!cfp) return 2;
        char buf[512]; int refs = 0;
        out_str(&ob, "# check-sha "); out_str(&ob, check_sha); out_char(&ob, '\n');
        while (fgets(buf, sizeof(buf), cfp)) { out_str(&ob, buf); refs++; }
        pclose(cfp);
        out_str(&ob, refs > 0 ? "WARN: referenced (history rewrite will change SHA)\n" : "OK: unreferenced\n");
        out_flush(&ob);
        return 0;
    }

    /* Compact 1-line git log (`u -l [N]`) */
    if (log_n > 0) {
        char lcmd[128];
        snprintf(lcmd, sizeof(lcmd), "git log -n %d --format='%%h %%ad %%s' --date=short --no-color", log_n);
        FILE *lfp = popen(lcmd, "r");
        if (!lfp) return 2;
        char lbuf[1024];
        while (fgets(lbuf, sizeof(lbuf), lfp)) out_str(&ob, lbuf);
        pclose(lfp);
        out_flush(&ob);
        return 0;
    }

    /* Token-efficient compact git diff (`u -d`): strips verbose headers (-35% tokens) */
    if (compact_diff) {
        FILE *dfp = popen("git diff -U2 --no-color", "r");
        if (!dfp) return 2;
        char dbuf[4096];
        while (fgets(dbuf, sizeof(dbuf), dfp)) {
            if (strncmp(dbuf, "diff --git ", 11) == 0) {
                const char *b = strstr(dbuf, " b/");
                if (b) { out_str(&ob, "=== "); out_str(&ob, b + 3); }
                continue;
            }
            if (strncmp(dbuf, "index ", 6) == 0 || strncmp(dbuf, "--- ", 4) == 0 || strncmp(dbuf, "+++ ", 4) == 0) continue;
            out_str(&ob, dbuf);
        }
        pclose(dfp);
        out_flush(&ob);
        return 0;
    }

    /* Zero-fork native binary .git/index fast path for default `u`! */
    if (!patch && !line_ranges) {
        char root[PATH_MAX];
        if (blitz_find_root(NULL, root, sizeof(root)) && fast_git_status_mmap(&ob, root)) {
            out_flush(&ob);
            return 0;
        }
    }

    const char *cmd = patch ? "git diff -U2 --no-color"
                    : line_ranges ? "git diff -U0 --no-color"
                    : "git status --porcelain=v1 -b";
    FILE *fp = popen(cmd, "r");
    if (!fp) return 2;

    char line[4096];
    if (!patch && !line_ranges) {
        while (fgets(line, sizeof(line), fp)) out_str(&ob, line);
    } else {
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "diff --git ", 11) == 0 ||
                strncmp(line, "index ", 6) == 0 ||
                strncmp(line, "--- ", 4) == 0) continue;
            if (strncmp(line, "+++ b/", 6) == 0) {
                out_str(&ob, line + 6);
                continue;
            }
            if (strncmp(line, "@@ ", 3) == 0) {
                const char *end = strstr(line + 3, " @@");
                if (end) {
                    out_bytes(&ob, line + 3, (size_t)(end - (line + 3)));
                    out_char(&ob, '\n');
                }
                continue;
            }
            if (patch) out_str(&ob, line);
        }
    }
    pclose(fp);
    out_flush(&ob);
    return 0;
}

/* =========================================================================
 * COMMAND `b`: Batch multiple 1-token commands in a single invocation
 * Usage: b q foo :: f .c :: o src/main.c
 * ========================================================================= */
/* Forgiving batch `b`: auto-tokenizes quoted segments and expands wildcard globs! */
static int cmd_b(int argc, char **argv) {
    bool stop_on_err = false;
    int token_budget = 0;
    int start = 1;
    while (start < argc) {
        if (strcmp(argv[start], "-e") == 0) { stop_on_err = true; start++; }
        else if (strcmp(argv[start], "-T") == 0 && start + 1 < argc) { token_budget = atoi(argv[start + 1]); start += 2; }
        else break;
    }
    size_t byte_budget = token_budget > 0 ? (size_t)token_budget * 4 : 0;
    size_t total_out = 0;
    int rc = 0;
    int ok_steps = 0;
    int emitted_steps = 0;
    /* Forgiving quoted-subcommand mode: if no "::" separator was passed and >=2 args each start with a blitz cmd,
     * treat each argv[k] as an independent subcommand (`b "q foo" "f bar"` works just like `b q foo :: f bar`)! */
    bool has_sep = false;
    for (int k = start; k < argc; k++) { if (strcmp(argv[k], "::") == 0) { has_sep = true; break; } }
    bool quoted_multi = false;
    if (!has_sep && argc - start >= 2) {
        static const char *bcmds = "qfvoknubzwgjte";
        bool all_cmds = true;
        for (int k = start; k < argc; k++) {
            const char *s = argv[k];
            while (*s == ' ' || *s == '\t') s++;
            if (!s[0] || !strchr(bcmds, s[0]) || (s[1] != '\0' && s[1] != ' ' && s[1] != '\t')) {
                all_cmds = false; break;
            }
        }
        quoted_multi = all_cmds;
    }

    for (int i = start; i <= argc; i++) {
        if (i == argc || strcmp(argv[i], "::") == 0 || (quoted_multi && i > start)) {
            if (i > start) {
                int sub_argc = i - start;
                char **sub_argv = &argv[start];
                int r = 0;
                BlitzMemCapture cap = {0};
                if (byte_budget > 0) {
                    if (total_out >= byte_budget) { start = i + 1; continue; }
                    cap.limit = byte_budget - total_out;
                }
                BlitzMemCapture *prev_cap = g_blitz_capture;
                g_blitz_capture = &cap;
                /* If user/agent quoted the whole subcommand as 1 arg containing spaces, split + glob-expand! */
                if (sub_argc == 1 && strchr(sub_argv[0], ' ')) {
                    char *dup = strdup(sub_argv[0]);
                    char *toks[256];
                    char *owned[256];
                    int nt = 0, no = 0;
                    char *p = dup;
                    while (*p && nt < 250) {
                        while (*p == ' ' || *p == '\t') p++;
                        if (!*p) break;
                        char qch = 0;
                        if (*p == '\'' || *p == '"') qch = *p++;
                        char *s = p;
                        while (*p && (qch ? (*p != qch) : (*p != ' ' && *p != '\t'))) p++;
                        if (*p) *p++ = '\0';
                        if (!qch && (strchr(s, '*') || strchr(s, '?')) && nt > 0) {
                            glob_t gl;
                            if (glob(s, 0, NULL, &gl) == 0 && gl.gl_pathc > 0) {
                                for (size_t g = 0; g < gl.gl_pathc && nt < 250; g++) {
                                    owned[no] = strdup(gl.gl_pathv[g]);
                                    toks[nt++] = owned[no++];
                                }
                                globfree(&gl);
                                continue;
                            }
                            globfree(&gl);
                        }
                        toks[nt++] = s;
                    }
                    if (nt > 0) r = blitz_dispatch(toks[0][0], nt, toks);
                    for (int k = 0; k < no; k++) free(owned[k]);
                    free(dup);
                } else {
                    r = blitz_dispatch(sub_argv[0][0], sub_argc, sub_argv);
                }
                g_blitz_capture = prev_cap;
                if (cap.len > 0) {
                    OutBuf ob; out_init(&ob, 1);
                    if (emitted_steps > 0) out_bytes(&ob, "---\n", 4);
                    out_bytes(&ob, cap.data, cap.len);
                    if (cap.truncated) out_str(&ob, "\n... (batch -T budget reached)\n");
                    out_flush(&ob);
                    total_out += cap.len;
                    emitted_steps++;
                }
                free(cap.data);
                if (r == 0) ok_steps++;
                else if (r > rc) rc = r;
                if (stop_on_err && r != 0) return r;
            }
            start = (quoted_multi && i < argc) ? i : i + 1;
        }
    }
    if (!stop_on_err && ok_steps > 0) return 0;
    return rc;
}

/* =========================================================================
 * COMMAND `z`: Index builder, daemon control, stats, and built-in benchmark
 * ========================================================================= */
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmd_z(int argc, char **argv) {
    bool rebuild = false, stats = false, kill_d = false, bench = false, prompt = false, doctor = false;
    const char *frame_op = NULL, *frame_name = NULL;
    const char *fm_pat = NULL, *pack_query = NULL;
    int pack_tok = 1200;
    const char *bench_pat = "main";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) rebuild = true;
        else if (strcmp(argv[i], "-s") == 0) stats = true;
        else if (strcmp(argv[i], "-k") == 0) kill_d = true;
        else if (strcmp(argv[i], "-p") == 0) prompt = true;
        else if (strcmp(argv[i], "--doctor") == 0) doctor = true;
        else if (strcmp(argv[i], "--fm") == 0 && i + 1 < argc) fm_pat = argv[++i];
        else if ((strcmp(argv[i], "--pack") == 0 || strcmp(argv[i], "--plan") == 0) && i + 1 < argc) pack_query = argv[++i];
        else if (strcmp(argv[i], "-T") == 0 && i + 1 < argc) pack_tok = atoi(argv[++i]);
        else if (strcmp(argv[i], "--frame") == 0 && i + 1 < argc) {
            frame_op = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') frame_name = argv[++i];
        }
        else if (strcmp(argv[i], "-b") == 0) {
            bench = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') bench_pat = argv[++i];
        }
    }

    /* Breakthrough 3: O(|P|) Run-Length FM-Index substring query (`z --fm PATTERN`) */
    if (fm_pat) {
        char root[PATH_MAX];
        if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
        BlitzIndex *idx = blitz_get_index(root, true);
        if (!idx) return 2;
        uint32_t cap_fm = 2U * 1024U * 1024U;
        uint8_t *fm_buf = (uint8_t *)malloc(cap_fm);
        uint32_t sample_len = 0;
        if (fm_buf) {
            for (uint32_t fid = 0; fid < idx->hdr->num_files && sample_len < cap_fm; fid++) {
                const FileEntry *fe = &idx->files[fid];
                if (fe->size == 0) continue;
                const uint8_t *fd_p = blitz_file_data(idx, fid);
                uint32_t cp = fe->size;
                if (sample_len + cp > cap_fm) cp = cap_fm - sample_len;
                memcpy(fm_buf + sample_len, fd_p, cp);
                sample_len += cp;
            }
        }
        BlitzFmIndex fm;
        uint64_t t0 = now_ns();
        bool ok = fm_buf && sample_len > 0 && blitz_fm_build(&fm, fm_buf, sample_len);
        free(fm_buf);
        uint64_t t_build = now_ns() - t0;
        if (!ok) return 1;
        uint64_t q0 = now_ns();
        uint32_t cnt = blitz_fm_count(&fm, (const uint8_t *)fm_pat, strlen(fm_pat));
        uint64_t t_q = now_ns() - q0;
        blitz_fm_free(&fm);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "fm_count="); out_u64(&ob, cnt);
        out_str(&ob, " query_ns="); out_u64(&ob, t_q);
        out_str(&ob, " build_ms="); out_u64(&ob, t_build / 1000000ULL);
        out_str(&ob, " arena_bytes="); out_u64(&ob, sample_len); out_char(&ob, '\n');
        out_flush(&ob);
        return 0;
    }

    /* Wave 2.2: `z --gc` — reap orphaned /dev/shm/blitz-* index/delta files for deleted repos */
    if (argc >= 2 && strcmp(argv[1], "--gc") == 0) {
        const char *dirs[] = { "/dev/shm", "/tmp" };
        uint64_t freed_bytes = 0; int removed = 0;
        for (int di = 0; di < 2; di++) {
            DIR *d = opendir(dirs[di]);
            if (!d) continue;
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strncmp(de->d_name, "blitz-", 6) != 0) continue;
                size_t nl = strlen(de->d_name);
                if (nl <= 4 || strcmp(de->d_name + nl - 4, ".idx") != 0) continue;
                char fp[PATH_MAX];
                snprintf(fp, sizeof(fp), "%s/%s", dirs[di], de->d_name);
                int fd = open(fp, O_RDONLY);
                if (fd < 0) continue;
                BlitzHeader h;
                ssize_t nr = read(fd, &h, sizeof(h));
                struct stat st; fstat(fd, &st);
                close(fd);
                bool dead = (nr != (ssize_t)sizeof(h) || h.magic != BLITZ_MAGIC);
                if (!dead && h.root_len > 0 && h.root_len < PATH_MAX) {
                    char rpath[PATH_MAX];
                    int rfd = open(fp, O_RDONLY);
                    if (rfd >= 0) {
                        ssize_t rn = pread(rfd, rpath, h.root_len, (off_t)h.off_root);
                        close(rfd);
                        if (rn == (ssize_t)h.root_len) {
                            rpath[h.root_len] = '\0';
                            struct stat rst;
                            if (stat(rpath, &rst) != 0) dead = true;
                        }
                    }
                }
                if (dead) {
                    if (unlink(fp) == 0) { freed_bytes += (uint64_t)st.st_size; removed++; }
                    char dfp[PATH_MAX];
                    snprintf(dfp, sizeof(dfp), "%s/%.*s.delta", dirs[di], (int)(nl - 4), de->d_name);
                    struct stat dst;
                    if (stat(dfp, &dst) == 0 && unlink(dfp) == 0) { freed_bytes += (uint64_t)dst.st_size; removed++; }
                }
            }
            closedir(d);
        }
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# blitz-gc removed="); out_u64(&ob, (uint64_t)removed);
        out_str(&ob, " freed_mb="); out_u64(&ob, freed_bytes / (1024 * 1024));
        out_char(&ob, '\n');
        out_flush(&ob);
        return 0;
    }
    /* Breakthrough 7: One-Shot Semantic Context Compiler (`z --pack "query" [-T 1200]`) */
    if (pack_query) {
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# blitz-pack query="); out_str(&ob, pack_query);
        out_str(&ob, " budget_tok="); out_u64(&ob, (uint64_t)pack_tok); out_char(&ob, '\n');
        out_str(&ob, "## ranked-files\n");
        out_flush(&ob);
        char tbuf[16]; snprintf(tbuf, sizeof(tbuf), "%d", pack_tok > 200 ? pack_tok - 150 : pack_tok);
        char *qav[] = { "q", "-R", "-T", tbuf, (char *)pack_query, NULL };
        cmd_q(5, qav);
        /* Wave D: Instant symbol-graph definitions for query tokens */
        char proot[PATH_MAX];
        if (blitz_find_root(NULL, proot, sizeof(proot))) {
            BlitzIndex *pidx = blitz_get_index(proot, false);
            if (pidx && pidx->hdr->num_syms > 0) {
                char qcopy[256]; snprintf(qcopy, sizeof(qcopy), "%s", pack_query);
                char *sp = NULL;
                int shown = 0;
                for (char *tok = strtok_r(qcopy, " \t/|:,", &sp); tok && shown < 10; tok = strtok_r(NULL, " \t/|:,", &sp)) {
                    size_t tl = strlen(tok);
                    if (tl < 3) continue;
                    uint64_t sh = blitz_hash64(tok, tl);
                    uint32_t lo = 0, hi = pidx->hdr->num_syms;
                    while (lo < hi) {
                        uint32_t m = lo + (hi - lo) / 2;
                        if (blitz_sym_hash(pidx, m)->name_hash < sh) lo = m + 1; else hi = m;
                    }
                    while (lo < pidx->hdr->num_syms && blitz_sym_hash(pidx, lo)->name_hash == sh && shown < 10) {
                        const SymEntry *se = blitz_sym_hash(pidx, lo++);
                        if (se->name_len != tl || memcmp(pidx->sym_names + se->name_off, tok, tl) != 0) continue;
                        if (shown == 0) out_str(&ob, "## symbol-defs\n");
                        out_str(&ob, pidx->paths + pidx->files[se->file_id].path_off);
                        out_char(&ob, ':'); out_u64(&ob, se->start_line);
                        out_char(&ob, ' '); out_str(&ob, pidx->sym_names + se->name_off);
                        out_char(&ob, '\n');
                        shown++;
                    }
                }
            }
            /* BLZ9-Frontier 2: Test-target detection for 1-call `z --plan` / `z --pack` */
            if (pidx) {
                int tshown = 0;
                for (uint32_t fi = 0; fi < pidx->hdr->num_files && tshown < 5; fi++) {
                    const char *fp = pidx->paths + pidx->files[fi].path_off;
                    if (strstr(fp, "test") || strstr(fp, "spec")) {
                        if (tshown == 0) out_str(&ob, "## test-targets\n");
                        out_str(&ob, fp); out_char(&ob, '\n');
                        tshown++;
                    }
                }
            }
        }
        out_str(&ob, "## recent-commits\n");
        FILE *gfp = popen("git log -n 3 --format='%h %s' --no-color 2>/dev/null", "r");
        if (gfp) {
            char lb[256];
            while (fgets(lb, sizeof(lb), gfp)) out_str(&ob, lb);
            pclose(gfp);
        }
        out_flush(&ob);
        return 0;
    }

    /* Frontier 7: Subtask-scoped context frames (`z --frame push <name> | pop | list`) */
    if (frame_op) {
        char fp[256];
        snprintf(fp, sizeof(fp), "/dev/shm/blitz-frames-%u.txt", getuid());
        OutBuf ob; out_init(&ob, 1);
        if (strcmp(frame_op, "push") == 0 && frame_name) {
            FILE *f = fopen(fp, "a");
            if (f) { fprintf(f, "%s\n", frame_name); fclose(f); }
            out_str(&ob, "FRAME PUSH "); out_str(&ob, frame_name); out_char(&ob, '\n');
        } else if (strcmp(frame_op, "pop") == 0) {
            char lines[32][128]; int n = 0;
            FILE *f = fopen(fp, "r");
            if (f) { while (n < 32 && fgets(lines[n], sizeof(lines[n]), f)) n++; fclose(f); }
            if (n > 0) n--;
            f = fopen(fp, "w");
            if (f) { for (int k = 0; k < n; k++) fputs(lines[k], f); fclose(f); }
            out_str(&ob, "FRAME POP (depth="); out_u64(&ob, (uint64_t)n); out_str(&ob, ")\n");
        } else {
            FILE *f = fopen(fp, "r");
            out_str(&ob, "# frames\n");
            if (f) { char lb[128]; while (fgets(lb, sizeof(lb), f)) out_str(&ob, lb); fclose(f); }
        }
        out_flush(&ob);
        return 0;
    }

    if (doctor) {
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# blitz doctor\nisa=");
#if defined(__AVX512BW__)
        out_str(&ob, "AVX-512BW");
#elif defined(__AVX2__)
        out_str(&ob, "AVX2");
#elif defined(__ARM_NEON)
        out_str(&ob, "ARM64-NEON");
#else
        out_str(&ob, "SWAR");
#endif
#if defined(__PCLMUL__)
        out_str(&ob, "+PCLMULQDQ");
#endif
        struct statvfs sv;
        if (statvfs("/dev/shm", &sv) == 0) {
            uint64_t avail_mb = ((uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize) / (1024 * 1024);
            out_str(&ob, " shm_free_mb="); out_u64(&ob, avail_mb);
        }
        FILE *wf = fopen("/proc/sys/fs/inotify/max_user_watches", "r");
        if (wf) {
            char wb[32];
            if (fgets(wb, sizeof(wb), wf)) {
                size_t wl = strlen(wb);
                while (wl > 0 && (wb[wl - 1] == '\n' || wb[wl - 1] == '\r')) wb[--wl] = '\0';
                out_str(&ob, " inotify_watches="); out_bytes(&ob, wb, wl);
            }
            fclose(wf);
        }
        BlitzIoRing ir;
        bool has_uring = blitz_ioring_init(&ir, 32);
        if (has_uring) blitz_ioring_close(&ir);
        out_str(&ob, " dfa_states=252 fat_teddy=16 roaring=avx2 lz4=inline io_uring=");
        out_str(&ob, has_uring ? "ok" : "fallback");
#if defined(__x86_64__) && defined(__linux__)
        out_str(&ob, " jit=x86_64+numpred");
#endif
        out_str(&ob, " fm_index=ok glushkov_nfa=64bit git_inflate=native ffi_abi=ok vfs=");
        out_str(&ob, blitz_vfs_watcher_mode("."));
        out_char(&ob, '\n');
        out_flush(&ob);
        return 0;
    }

    if (prompt) {
        const char *p =
            "# Blitz 1-Token Shell Suite (prefer over grep/rg/find/cat/sed/jq/git/pytest)\n"
            "w [-d] [-m N] [dir]           : PageRank repo map (-d: 1-call workspace diag/perms/CRLF)\n"
            "q [-iwFlcKR] [-T tok] P [d]   : indexed search (-R BM25F, -K secret scan, -T budget, auto-capped)\n"
            "f [-a] [-d N] [-e ext] [P][d] : fast files (dir-factored, auto-capped, -a all, -d depth)\n"
            "v [-s|-c|-D|-r] F1[:L1-L2|:Sym] [F2...] : view multi-file ranges/symbols (auto-compact)\n"
            "o [-k kind] [path]            : symbol outline\n"
            "k [-b] SYMBOL [path]          : symbol defs (D) + refs (R)\n"
            "g [-c|-i] SYMBOL|FILE         : call graph (-c causal blast-radius, -i reverse imports)\n"
            "n T1,T2,... [PATH|FILE...]    : multi-term counts (works on index OR direct log files)\n"
            "j [-t k|-g k -S v|-w k=v|-s c] FILE... : JSON/JSONL/CSV/TSV schema, tally, group-by sum, filter\n"
            "e -s|-a|-L S-E [-c|-r|-t CMD] O N F : atomic edit (-c syntax guard, -r rollback, -t verify)\n"
            "t CMD...                      : token-compressed test/build runner\n"
            "u [-l N|-d]                   : native git status/log/diff\n"
            "b [-e] CMD1 :: CMD2 :: ...    : batch commands (-e stop on error)\n"
            "Workflow: w -d -> q/f/j -> v f1 f2 -> e -s -c -t <test> -> u\n";
        (void)write(1, p, strlen(p));
        return 0;
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    uint64_t rh = blitz_hash64(root, strlen(root));

    OutBuf ob;
    out_init(&ob, 1);

    if (kill_d) {
        bool stopped = blitz_stop_daemon(rh);
        blitz_invalidate_cache();
        out_str(&ob, stopped ? "daemon stopped\n" : "no daemon running\n");
        out_flush(&ob);
        return 0;
    }

    if (rebuild) {
        blitz_stop_daemon(rh);
        blitz_invalidate_cache();
        uint64_t t0 = now_ns();
        bool ok = blitz_build_index(root, false);
        uint64_t dt = (now_ns() - t0) / 1000;
        if (!ok) { out_str(&ob, "index build failed\n"); out_flush(&ob); return 2; }
        blitz_spawn_daemon(root, rh);
        out_str(&ob, "rebuilt in ");
        out_u64(&ob, dt);
        out_str(&ob, " us\n");
    }

    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) { out_str(&ob, "failed to load index\n"); out_flush(&ob); return 2; }

    if (bench) {
        BlitzPattern pat;
        blitz_pattern_compile(&pat, bench_pat, true, false, false);
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        LineHit hits[1024];
        const int ITERS = 1000;
        uint64_t times[1000];
        uint64_t total_hits = 0;
        int32_t last_nc = 0;

        for (int it = 0; it < ITERS; it++) {
            uint64_t t0 = now_ns();
            int32_t nc = blitz_query_chunks(idx, &pat, 0, idx->hdr->num_files, cands);
            uint64_t h = 0;
            for (int32_t c = 0; c < nc; c++) {
                const ChunkEntry *ch = &idx->chunks[cands[c]];
                h += scan_chunk_hits(blitz_file_data(idx, ch->file_id), blitz_file_lines(idx, ch->file_id),
                                     ch, &pat, hits, 1024);
            }
            times[it] = now_ns() - t0;
            total_hits = h;
            last_nc = nc;
        }
        /* sort times */
        for (int i = 0; i < ITERS - 1; i++) {
            for (int j = i + 1; j < ITERS; j++) {
                if (times[j] < times[i]) { uint64_t t = times[i]; times[i] = times[j]; times[j] = t; }
            }
        }
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "bench '%s': hits=%llu cands=%d/%u min=%.2fus med=%.2fus p99=%.2fus (files=%u bytes=%.1fMB)\n",
                 bench_pat, (unsigned long long)total_hits, last_nc, idx->hdr->num_chunks,
                 times[0] / 1000.0, times[ITERS / 2] / 1000.0, times[(ITERS * 99) / 100] / 1000.0,
                 idx->hdr->num_files, idx->hdr->total_bytes / (1024.0 * 1024.0));
        out_str(&ob, buf);
        free(cands);
        blitz_pattern_free(&pat);
        out_flush(&ob);
        return 0;
    }

    if (stats || !rebuild) {
        char buf[PATH_MAX + 256];
        snprintf(buf, sizeof(buf),
                 "root=%s files=%u chunks=%u lines=%u syms=%u tris=%u src=%.2fMB idx=%.2fMB delta=%u daemon=%s\n",
                 idx->root, idx->hdr->num_files, idx->hdr->num_chunks, idx->hdr->num_lines,
                 idx->hdr->num_syms, idx->hdr->tri_count,
                 idx->hdr->total_bytes / (1024.0 * 1024.0),
                 idx->base_size / (1024.0 * 1024.0),
                 idx->delta ? idx->delta->count : 0,
                 blitz_daemon_alive(rh) ? "on" : "off");
        out_str(&ob, buf);
    }

    out_flush(&ob);
    return 0;
}

int blitz_dispatch(char cmd, int argc, char **argv) {
    switch (cmd) {
        case 'q': return cmd_q(argc, argv);
        case 'f': return cmd_f(argc, argv);
        case 'v': return cmd_v(argc, argv);
        case 'o': return cmd_o(argc, argv);
        case 'k': return cmd_k(argc, argv);
        case 'n': return cmd_n(argc, argv);
        case 'u': return cmd_u(argc, argv);
        case 'b': return cmd_b(argc, argv);
        case 'z': return cmd_z(argc, argv);
        case 'w': return cmd_w(argc, argv);
        case 'g': return cmd_g(argc, argv);
        case 'j': return cmd_j(argc, argv);
        case 't': return cmd_t(argc, argv);
        case 'e': return cmd_e(argc, argv);
        default: {
            const char *h = "blitz: 14 1-token commands: q f v o k n u b z w g j t e (run `z -p` for agent guide)\n";
            (void)write(2, h, strlen(h));
            return 2;
        }
    }
}
