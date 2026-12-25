#include "cmds.h"
#include "blitz.h"
#include "simd.h"
#include "index.h"
#include "regex.h"
#include "symbols.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <limits.h>

/* =========================================================================
 * COMMAND `w`: Reference-Ranked Repo Map (Aider-style in < 2ms via BLZ3!)
 * ========================================================================= */
typedef struct {
    uint32_t fid;
    uint32_t score;
    uint32_t nsyms;
} FileRank;

typedef struct {
    uint32_t sym_idx;
    uint32_t score;
} SymRank;

static int cmp_file_rank(const void *a, const void *b) {
    const FileRank *fa = (const FileRank *)a;
    const FileRank *fb = (const FileRank *)b;
    if (fa->score != fb->score) return (fb->score > fa->score) ? 1 : -1;
    if (fa->nsyms != fb->nsyms) return (fb->nsyms > fa->nsyms) ? 1 : -1;
    return (fa->fid < fb->fid) ? -1 : 1;
}

static int cmp_sym_rank(const void *a, const void *b) {
    const SymRank *sa = (const SymRank *)a;
    const SymRank *sb = (const SymRank *)b;
    if (sa->score != sb->score) return (sb->score > sa->score) ? 1 : -1;
    return (sa->sym_idx < sb->sym_idx) ? -1 : 1;
}

static bool is_test_or_doc_path(const char *p, size_t len) {
    if (len >= 3 && memcmp(p + len - 3, ".md", 3) == 0) return true;
    if (strstr(p, "test") || strstr(p, "spec") || strstr(p, "mock") || strstr(p, "__tests__")) return true;
    return false;
}

int cmd_w(int argc, char **argv) {
    int max_files = 20;
    int max_syms_per_file = 6;
    int token_budget = 0;
    bool include_tests = false;
    const char *dir = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'a') include_tests = true;
                else if (a[j] == 'm') { max_files = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "20")); break; }
                else if (a[j] == 's') { max_syms_per_file = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "6")); break; }
                else if (a[j] == 'T') { token_budget = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "500")); break; }
            }
        } else if (!dir) {
            dir = a;
        }
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    uint32_t lo = 0, hi = idx->hdr->num_files;
    if (dir && dir[0]) {
        char dp[PATH_MAX + 2];
        size_t dl = strlen(dir);
        while (dl > 0 && dir[dl - 1] == '/') dl--;
        snprintf(dp, sizeof(dp), "%.*s/", (int)dl, dir);
        blitz_path_prefix_range(idx, dp, strlen(dp), &lo, &hi);
    }

    uint32_t nf = hi - lo;
    if (nf == 0) return 0;

    FileRank *ranks = (FileRank *)malloc(nf * sizeof(FileRank));
    uint32_t nr = 0;

    for (uint32_t fid = lo; fid < hi; fid++) {
        if (blitz_is_tombstoned(idx, fid)) continue;
        const FileEntry *fe = &idx->files[fid];
        const char *fpath = idx->paths + fe->path_off;
        if (!include_tests && is_test_or_doc_path(fpath, fe->path_len)) continue;

        uint32_t s0 = idx->syms_by_file[fid];
        uint32_t s1 = idx->syms_by_file[fid + 1];
        if (s0 == s1) continue;

        uint32_t score = 0;
        for (uint32_t si = s0; si < s1; si++) {
            const SymEntry *se = &idx->syms_file[si];
            const IdentSlot *isl = blitz_ident_lookup(idx, idx->sym_names + se->name_off, se->name_len);
            uint32_t ref_files = (isl && isl->file_df > 1) ? (isl->file_df - 1) : 0;
            /* Cap per-symbol contribution to avoid generic names like 'init'/'run' dominating */
            if (ref_files > 40) ref_files = 40;
            score += ref_files + 1;
        }
        ranks[nr].fid = fid;
        ranks[nr].score = score;
        ranks[nr].nsyms = s1 - s0;
        nr++;
    }

    if (nr > 1) qsort(ranks, nr, sizeof(FileRank), cmp_file_rank);

    OutBuf ob;
    out_init(&ob, 1);

    /* 1-line repo header */
    out_str(&ob, "# map ");
    out_u64(&ob, idx->hdr->num_files);
    out_str(&ob, "f ");
    out_u64(&ob, idx->hdr->num_lines);
    out_str(&ob, "L ");
    out_u64(&ob, idx->hdr->num_syms);
    out_str(&ob, "sym (top ");
    uint32_t show_n = (uint32_t)max_files < nr ? (uint32_t)max_files : nr;
    out_u64(&ob, show_n);
    out_str(&ob, " by cross-file refs)\n");

    size_t byte_budget = token_budget > 0 ? (size_t)token_budget * 4 : 0;
    SymRank sbuf[256];

    for (uint32_t i = 0; i < show_n; i++) {
        if (byte_budget > 0 && ob.pos >= byte_budget) break;
        uint32_t fid = ranks[i].fid;
        const FileEntry *fe = &idx->files[fid];
        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
        out_str(&ob, " (");
        out_u64(&ob, fe->num_lines);
        out_str(&ob, "L, r=");
        out_u64(&ob, ranks[i].score);
        out_str(&ob, "): ");

        uint32_t s0 = idx->syms_by_file[fid];
        uint32_t s1 = idx->syms_by_file[fid + 1];
        uint32_t ns = 0;
        for (uint32_t si = s0; si < s1 && ns < 256; si++) {
            const SymEntry *se = &idx->syms_file[si];
            const IdentSlot *isl = blitz_ident_lookup(idx, idx->sym_names + se->name_off, se->name_len);
            sbuf[ns].sym_idx = si;
            sbuf[ns].score = isl ? isl->file_df : 0;
            ns++;
        }
        if (ns > 1) qsort(sbuf, ns, sizeof(SymRank), cmp_sym_rank);
        uint32_t emit_s = (uint32_t)max_syms_per_file < ns ? (uint32_t)max_syms_per_file : ns;
        for (uint32_t k = 0; k < emit_s; k++) {
            const SymEntry *se = &idx->syms_file[sbuf[k].sym_idx];
            if (k > 0) out_str(&ob, ", ");
            out_bytes(&ob, idx->sym_names + se->name_off, se->name_len);
            out_char(&ob, ':');
            out_u64(&ob, se->start_line);
        }
        if (ns > emit_s) {
            out_str(&ob, " +");
            out_u64(&ob, ns - emit_s);
        }
        out_char(&ob, '\n');
    }

    free(ranks);
    out_flush(&ob);
    return 0;
}

/* =========================================================================
 * COMMAND `g`: Call-Graph (Callers + Callees) & Reverse-Import Impact (`-i`)
 * ========================================================================= */
int cmd_g(int argc, char **argv) {
    bool import_mode = false;
    int max_callers = 30;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'i') import_mode = true;
                else if (a[j] == 'm') { max_callers = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "30")); break; }
            }
        } else if (!target) {
            target = a;
        }
    }
    if (!target) {
        const char *u = "usage: g [-i] [-m N] <symbol|file>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    OutBuf ob;
    out_init(&ob, 1);

    /* Reverse-import impact mode: `g -i <file>` */
    if (import_mode) {
        const char *base = strrchr(target, '/');
        base = base ? base + 1 : target;
        char stem[256];
        strncpy(stem, base, sizeof(stem) - 1);
        stem[sizeof(stem) - 1] = '\0';
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        size_t slen = strlen(stem);
        if (slen < 2) { out_flush(&ob); return 1; }

        BlitzPattern pat;
        blitz_pattern_compile(&pat, stem, true, false, false);
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        int32_t nc = blitz_query_chunks(idx, &pat, 0, idx->hdr->num_files, cands);

        out_str(&ob, "# imported-by ");
        out_str(&ob, target);
        out_char(&ob, '\n');

        uint32_t last_fid = UINT32_MAX;
        int found = 0;
        for (int32_t i = 0; i < nc && found < max_callers; i++) {
            const ChunkEntry *ch = &idx->chunks[cands[i]];
            if (ch->file_id == last_fid) continue;
            const FileEntry *fe = &idx->files[ch->file_id];
            const char *fpath = idx->paths + fe->path_off;
            if (strstr(fpath, target)) continue;
            const uint8_t *fbuf = idx->arena + fe->arena_off;
            const uint32_t *flines = idx->lines + fe->line_off;

            for (uint32_t rl = 0; rl < ch->num_lines; rl++) {
                uint32_t ln = ch->first_line + rl;
                uint32_t ls = flines[ln], le = flines[ln + 1];
                while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                const uint8_t *lp = fbuf + ls;
                size_t ll = le - ls;
                if (ll < slen + 4) continue;
                if (!simd_memmem(lp, ll, (const uint8_t *)stem, slen)) continue;
                if (simd_memmem(lp, ll, (const uint8_t *)"import", 6) ||
                    simd_memmem(lp, ll, (const uint8_t *)"require", 7) ||
                    simd_memmem(lp, ll, (const uint8_t *)"#include", 8) ||
                    simd_memmem(lp, ll, (const uint8_t *)"from ", 5) ||
                    simd_memmem(lp, ll, (const uint8_t *)"use ", 4)) {
                    out_bytes(&ob, fpath, fe->path_len);
                    out_char(&ob, ':');
                    out_u64(&ob, ln + 1);
                    out_char(&ob, '\n');
                    last_fid = ch->file_id;
                    found++;
                    break;
                }
            }
        }
        free(cands);
        blitz_pattern_free(&pat);
        out_flush(&ob);
        return found > 0 ? 0 : 1;
    }

    /* Symbol call-graph mode: Definitions + Callers (<=) + Callees (=>) */
    size_t tlen = strlen(target);
    uint64_t thash = blitz_hash64(target, tlen);
    uint32_t nsyms = idx->hdr->num_syms;
    uint32_t lo = 0, hi = nsyms;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (idx->syms_by_hash[mid].name_hash < thash) lo = mid + 1;
        else hi = mid;
    }

    const SymEntry *first_def = NULL;
    uint32_t ndefs = 0;
    for (uint32_t si = lo; si < nsyms && idx->syms_by_hash[si].name_hash == thash; si++) {
        const SymEntry *se = &idx->syms_by_hash[si];
        if (se->name_len != tlen || memcmp(idx->sym_names + se->name_off, target, tlen) != 0) continue;
        if (blitz_is_tombstoned(idx, se->file_id)) continue;
        const FileEntry *fe = &idx->files[se->file_id];
        if (!first_def) first_def = se;
        out_str(&ob, "D ");
        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
        out_char(&ob, ':');
        out_u64(&ob, se->start_line);
        out_char(&ob, '-');
        out_u64(&ob, se->end_line);
        out_char(&ob, ' ');
        out_str(&ob, blitz_sym_kind_str(se->kind));
        out_char(&ob, '\n');
        ndefs++;
    }

    /* Callers (<=): use O(1) BLZ3 IdentSlot to find all chunks referencing target, then map to enclosing symbol! */
    uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
    int32_t nc = blitz_query_ident_chunks(idx, target, tlen, 0, idx->hdr->num_files, cands);

    const SymEntry *seen_callers[64];
    int ncallers = 0;
    for (int32_t i = 0; i < nc && ncallers < max_callers && ncallers < 64; i++) {
        const ChunkEntry *ch = &idx->chunks[cands[i]];
        const FileEntry *fe = &idx->files[ch->file_id];
        const uint8_t *fbuf = idx->arena + fe->arena_off;
        const uint32_t *flines = idx->lines + fe->line_off;
        const uint8_t *cbuf = fbuf + ch->byte_off;

        size_t pos = 0;
        while (pos + tlen <= ch->byte_len) {
            const uint8_t *m = simd_memmem(cbuf + pos, ch->byte_len - pos, (const uint8_t *)target, tlen);
            if (!m) break;
            uint32_t roff = (uint32_t)(m - cbuf);
            uint32_t aoff = ch->byte_off + roff;
            bool l_ok = (aoff == 0) || !is_word_char(fbuf[aoff - 1]);
            bool r_ok = (roff + tlen >= ch->byte_len) || !is_word_char(cbuf[roff + tlen]);
            if (l_ok && r_ok) {
                uint32_t rln = blitz_offset_to_line(flines + ch->first_line, ch->num_lines, aoff);
                uint32_t l1 = ch->first_line + rln + 1;
                const SymEntry *enc = blitz_enclosing_sym(idx, ch->file_id, l1);
                if (enc && !(enc->name_len == tlen && memcmp(idx->sym_names + enc->name_off, target, tlen) == 0)) {
                    bool dup = false;
                    for (int k = 0; k < ncallers; k++) {
                        if (seen_callers[k] == enc) { dup = true; break; }
                    }
                    if (!dup) {
                        seen_callers[ncallers++] = enc;
                        out_str(&ob, "<= ");
                        out_bytes(&ob, idx->sym_names + enc->name_off, enc->name_len);
                        out_char(&ob, ' ');
                        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                        out_char(&ob, ':');
                        out_u64(&ob, l1);
                        out_char(&ob, '\n');
                        if (ncallers >= max_callers || ncallers >= 64) break;
                    }
                }
            }
            pos = roff + tlen;
        }
    }
    free(cands);

    /* Callees (=>): scan first definition's body for identifiers that exist in syms_by_hash! */
    if (first_def && first_def->end_line >= first_def->start_line) {
        const FileEntry *fe = &idx->files[first_def->file_id];
        const uint8_t *fbuf = idx->arena + fe->arena_off;
        const uint32_t *flines = idx->lines + fe->line_off;
        uint32_t s_ln = first_def->start_line > 0 ? first_def->start_line - 1 : 0;
        uint32_t e_ln = first_def->end_line < fe->num_lines ? first_def->end_line : fe->num_lines;
        uint32_t b_start = flines[s_ln];
        uint32_t b_end = flines[e_ln];

        uint64_t seen_callees[32];
        int ncallees = 0;
        uint32_t p = b_start;
        while (p < b_end && ncallees < 20) {
            uint8_t c = fbuf[p];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                uint32_t st = p++;
                while (p < b_end && is_word_char(fbuf[p])) p++;
                uint32_t il = p - st;
                /* Check if followed by '(' (call site!) */
                uint32_t q = p;
                while (q < b_end && (fbuf[q] == ' ' || fbuf[q] == '\t')) q++;
                if (q < b_end && fbuf[q] == '(' && il >= 3 && il <= 64) {
                    uint64_t ih = blitz_hash64(fbuf + st, il);
                    if (ih != thash) {
                        bool dup = false;
                        for (int k = 0; k < ncallees; k++) if (seen_callees[k] == ih) { dup = true; break; }
                        if (!dup) {
                            /* Binary search in syms_by_hash */
                            uint32_t slo = 0, shi = nsyms;
                            while (slo < shi) {
                                uint32_t mid = slo + ((shi - slo) >> 1);
                                if (idx->syms_by_hash[mid].name_hash < ih) slo = mid + 1;
                                else shi = mid;
                            }
                            if (slo < nsyms && idx->syms_by_hash[slo].name_hash == ih &&
                                idx->syms_by_hash[slo].name_len == il &&
                                memcmp(idx->sym_names + idx->syms_by_hash[slo].name_off, fbuf + st, il) == 0) {
                                seen_callees[ncallees++] = ih;
                                const SymEntry *ce = &idx->syms_by_hash[slo];
                                const FileEntry *cfe = &idx->files[ce->file_id];
                                out_str(&ob, "=> ");
                                out_bytes(&ob, (const char *)(fbuf + st), il);
                                out_char(&ob, ' ');
                                out_bytes(&ob, idx->paths + cfe->path_off, cfe->path_len);
                                out_char(&ob, ':');
                                out_u64(&ob, ce->start_line);
                                out_char(&ob, '\n');
                            }
                        }
                    }
                }
            } else {
                p++;
            }
        }
    }

    out_flush(&ob);
    return (ndefs > 0 || ncallers > 0) ? 0 : 1;
}

/* =========================================================================
 * COMMAND `j`: Zero-Startup Native JSON Structural Explorer & Path Query
 * ========================================================================= */
typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} JParse;

static void j_ws(JParse *jp) {
    while (jp->pos < jp->len && (jp->s[jp->pos] == ' ' || jp->s[jp->pos] == '\t' ||
           jp->s[jp->pos] == '\n' || jp->s[jp->pos] == '\r')) jp->pos++;
}

static void j_skip_str(JParse *jp) {
    if (jp->pos < jp->len && jp->s[jp->pos] == '"') jp->pos++;
    while (jp->pos < jp->len) {
        if (jp->s[jp->pos] == '\\' && jp->pos + 1 < jp->len) { jp->pos += 2; continue; }
        if (jp->s[jp->pos] == '"') { jp->pos++; break; }
        jp->pos++;
    }
}

static void j_skip_val(JParse *jp) {
    j_ws(jp);
    if (jp->pos >= jp->len) return;
    char c = jp->s[jp->pos];
    if (c == '"') { j_skip_str(jp); return; }
    if (c == '{' || c == '[') {
        char close_c = (c == '{') ? '}' : ']';
        int depth = 1;
        jp->pos++;
        while (jp->pos < jp->len && depth > 0) {
            if (jp->s[jp->pos] == '"') { j_skip_str(jp); continue; }
            if (jp->s[jp->pos] == c) depth++;
            else if (jp->s[jp->pos] == close_c) depth--;
            jp->pos++;
        }
        return;
    }
    while (jp->pos < jp->len && jp->s[jp->pos] != ',' && jp->s[jp->pos] != '}' &&
           jp->s[jp->pos] != ']' && !isspace((unsigned char)jp->s[jp->pos])) jp->pos++;
}

static void j_summarize(JParse *jp, OutBuf *ob, int depth, int max_depth) {
    j_ws(jp);
    if (jp->pos >= jp->len) return;
    char c = jp->s[jp->pos];
    if (c == '"') {
        size_t st = jp->pos;
        j_skip_str(jp);
        size_t sl = jp->pos - st;
        if (sl > 80) {
            out_bytes(ob, jp->s + st, 77);
            out_str(ob, "…\"");
        } else {
            out_bytes(ob, jp->s + st, sl);
        }
        return;
    }
    if (c == '{') {
        if (depth >= max_depth) {
            /* Count keys */
            JParse tmp = *jp;
            tmp.pos++;
            int nk = 0;
            j_ws(&tmp);
            while (tmp.pos < tmp.len && tmp.s[tmp.pos] != '}') {
                if (tmp.s[tmp.pos] == '"') {
                    j_skip_str(&tmp); j_ws(&tmp);
                    if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ':') { tmp.pos++; j_skip_val(&tmp); nk++; }
                }
                j_ws(&tmp);
                if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ',') tmp.pos++;
                j_ws(&tmp);
            }
            j_skip_val(jp);
            out_char(ob, '{'); out_u64(ob, (uint64_t)nk); out_str(ob, " keys}");
            return;
        }
        jp->pos++;
        j_ws(jp);
        if (jp->pos < jp->len && jp->s[jp->pos] == '}') { jp->pos++; out_str(ob, "{}"); return; }
        int count = 0;
        while (jp->pos < jp->len && jp->s[jp->pos] != '}') {
            j_ws(jp);
            if (jp->s[jp->pos] != '"') break;
            size_t ks = jp->pos + 1;
            j_skip_str(jp);
            size_t ke = jp->pos - 1;
            j_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ':') jp->pos++;
            if (count > 0) out_char(ob, '\n');
            for (int d = 0; d < depth; d++) out_str(ob, "  ");
            out_bytes(ob, jp->s + ks, ke - ks);
            out_str(ob, ": ");
            j_summarize(jp, ob, depth + 1, max_depth);
            count++;
            j_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ',') jp->pos++;
            j_ws(jp);
        }
        if (jp->pos < jp->len && jp->s[jp->pos] == '}') jp->pos++;
        return;
    }
    if (c == '[') {
        JParse tmp = *jp;
        tmp.pos++;
        int ni = 0;
        j_ws(&tmp);
        while (tmp.pos < tmp.len && tmp.s[tmp.pos] != ']') {
            j_skip_val(&tmp); ni++;
            j_ws(&tmp);
            if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ',') tmp.pos++;
            j_ws(&tmp);
        }
        if (ni <= 4 && depth < max_depth) {
            jp->pos++;
            out_char(ob, '[');
            int k = 0;
            j_ws(jp);
            while (jp->pos < jp->len && jp->s[jp->pos] != ']') {
                if (k > 0) out_str(ob, ", ");
                j_summarize(jp, ob, depth + 1, max_depth);
                k++;
                j_ws(jp);
                if (jp->pos < jp->len && jp->s[jp->pos] == ',') jp->pos++;
                j_ws(jp);
            }
            if (jp->pos < jp->len && jp->s[jp->pos] == ']') jp->pos++;
            out_char(ob, ']');
        } else {
            j_skip_val(jp);
            out_char(ob, '['); out_u64(ob, (uint64_t)ni); out_str(ob, " items]");
        }
        return;
    }
    size_t st = jp->pos;
    j_skip_val(jp);
    out_bytes(ob, jp->s + st, jp->pos - st);
}

int cmd_j(int argc, char **argv) {
    int max_depth = 2;
    const char *fpath = NULL;
    const char *qpath = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == 'd') {
            max_depth = atoi(a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : "2"));
        } else if (!fpath) fpath = a;
        else if (!qpath) qpath = a;
    }
    if (!fpath) {
        const char *u = "usage: j [-d depth] <file.json> [dot.path]\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    int fd = open(fpath, O_RDONLY);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return 1; }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';

    JParse jp = { .s = buf, .len = got, .pos = 0 };
    if (qpath) {
        char *copy = strdup(qpath);
        char *tok = copy;
        bool ok = true;
        while (tok && *tok && ok) {
            char *dot = strchr(tok, '.');
            if (dot) *dot = '\0';
            j_ws(&jp);
            if (jp.pos < jp.len && jp.s[jp.pos] == '{') {
                jp.pos++;
                bool found = false;
                while (jp.pos < jp.len && jp.s[jp.pos] != '}') {
                    j_ws(&jp);
                    if (jp.s[jp.pos] != '"') break;
                    size_t ks = jp.pos + 1;
                    j_skip_str(&jp);
                    size_t ke = jp.pos - 1;
                    j_ws(&jp);
                    if (jp.pos < jp.len && jp.s[jp.pos] == ':') jp.pos++;
                    if (ke - ks == strlen(tok) && memcmp(jp.s + ks, tok, ke - ks) == 0) {
                        found = true;
                        break;
                    }
                    j_skip_val(&jp);
                    j_ws(&jp);
                    if (jp.pos < jp.len && jp.s[jp.pos] == ',') jp.pos++;
                }
                if (!found) ok = false;
            } else {
                ok = false;
            }
            tok = dot ? dot + 1 : NULL;
        }
        free(copy);
        if (!ok) { free(buf); return 1; }
    }

    OutBuf ob;
    out_init(&ob, 1);
    j_summarize(&jp, &ob, 0, max_depth);
    out_char(&ob, '\n');
    out_flush(&ob);
    free(buf);
    return 0;
}

/* =========================================================================
 * COMMAND `t`: Token-Compressed Test & Build Runner (85-97% token savings!)
 * ========================================================================= */
static size_t strip_ansi(const char *in, size_t len, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (in[i] == '\x1b' && i + 1 < len && in[i + 1] == '[') {
            i += 2;
            while (i < len && !((in[i] >= 'A' && in[i] <= 'Z') || (in[i] >= 'a' && in[i] <= 'z'))) i++;
            continue;
        }
        if (in[i] == '\r') continue;
        out[o++] = in[i];
    }
    out[o] = '\0';
    return o;
}

int cmd_t(int argc, char **argv) {
    if (argc < 2) {
        const char *u = "usage: t <test-or-build-command...>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    char cmd[4096];
    size_t pos = 0;
    for (int i = 1; i < argc && pos + 8 < sizeof(cmd); i++) {
        if (i > 1) cmd[pos++] = ' ';
        const char *a = argv[i];
        bool need_q = (strchr(a, ' ') != NULL || strchr(a, '*') != NULL);
        if (need_q) cmd[pos++] = '\'';
        size_t al = strlen(a);
        if (pos + al + 16 < sizeof(cmd)) { memcpy(cmd + pos, a, al); pos += al; }
        if (need_q) cmd[pos++] = '\'';
    }
    memcpy(cmd + pos, " 2>&1", 6);

    FILE *fp = popen(cmd, "r");
    if (!fp) return 1;

    char **lines = NULL;
    size_t nlines = 0, cap = 0;
    char raw[4096], clean[4096];
    while (fgets(raw, sizeof(raw), fp)) {
        size_t cl = strip_ansi(raw, strlen(raw), clean);
        while (cl > 0 && (clean[cl - 1] == '\n' || clean[cl - 1] == ' ' || clean[cl - 1] == '\t')) clean[--cl] = '\0';
        if (nlines >= cap) {
            cap = cap ? cap * 2 : 256;
            lines = (char **)realloc(lines, cap * sizeof(char *));
        }
        lines[nlines++] = strdup(clean);
    }
    int status = pclose(fp);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

    OutBuf ob;
    out_init(&ob, 1);

    if (rc == 0) {
        out_str(&ob, "PASS (exit 0, ");
        out_u64(&ob, nlines);
        out_str(&ob, " lines)\n");
        /* Print final summary line if informative */
        for (size_t i = nlines; i > 0; i--) {
            if (lines[i - 1][0] != '\0') {
                out_str(&ob, lines[i - 1]);
                out_char(&ob, '\n');
                break;
            }
        }
    } else {
        out_str(&ob, "FAIL (exit ");
        out_u64(&ob, (uint64_t)rc);
        out_str(&ob, ", ");
        out_u64(&ob, nlines);
        out_str(&ob, " lines -> filtered)\n");
        size_t emitted = 0;
        for (size_t i = 0; i < nlines && emitted < 80; i++) {
            const char *l = lines[i];
            if (!l[0]) continue;
            bool keep = (strstr(l, "FAIL") || strstr(l, "ERROR") || strstr(l, "error:") ||
                         strstr(l, "Error") || strstr(l, "AssertionError") || strstr(l, "assert") ||
                         strstr(l, "panic:") || strstr(l, "Expected") || strstr(l, "Received") ||
                         strstr(l, "expected") || strstr(l, "actual") || strstr(l, "failed") ||
                         l[0] == 'E' || l[0] == '>' || (i + 3 >= nlines));
            if (keep) {
                out_str(&ob, l);
                out_char(&ob, '\n');
                emitted++;
            }
        }
    }

    for (size_t i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    out_flush(&ob);
    return rc;
}

/* =========================================================================
 * COMMAND `e`: Surgical 1-Token In-Place Editor
 * ========================================================================= */
int cmd_e(int argc, char **argv) {
    bool sub_mode = false, replace_all = false;
    const char *old_s = NULL, *new_s = NULL, *fpath = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-s") == 0) { sub_mode = true; }
        else if (strcmp(a, "-a") == 0) { sub_mode = true; replace_all = true; }
        else if (sub_mode && !old_s) old_s = a;
        else if (sub_mode && !new_s) new_s = a;
        else if (!fpath) fpath = a;
    }

    if (!sub_mode || !old_s || !new_s || !fpath) {
        const char *u = "usage: e -s|-a <old> <new> <file>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    int fd = open(fpath, O_RDONLY);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return 1; }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 64);
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    memset(buf + got, 0, 64);

    size_t olen = strlen(old_s);
    size_t nlen = strlen(new_s);
    if (olen == 0) { free(buf); return 2; }

    size_t out_cap = got + nlen * 8 + 256;
    char *out = (char *)malloc(out_cap);
    size_t o = 0, p = 0;
    int count = 0;
    uint32_t first_line = 0;

    while (p + olen <= got) {
        const uint8_t *m = simd_memmem((const uint8_t *)(buf + p), got - p, (const uint8_t *)old_s, olen);
        if (!m) break;
        size_t pos = (size_t)((const char *)m - buf);
        if (count == 0) first_line = simd_count_newlines((const uint8_t *)buf, pos) + 1;
        size_t chunk = pos - p;
        if (o + chunk + nlen + 16 > out_cap) {
            out_cap = (o + chunk + nlen + 256) * 2;
            out = (char *)realloc(out, out_cap);
        }
        memcpy(out + o, buf + p, chunk); o += chunk;
        memcpy(out + o, new_s, nlen); o += nlen;
        p = pos + olen;
        count++;
        if (!replace_all) break;
    }
    if (count == 0) {
        free(buf); free(out);
        const char *e = "not found\n";
        (void)write(2, e, strlen(e));
        return 1;
    }
    if (o + (got - p) + 16 > out_cap) {
        out_cap = o + (got - p) + 64;
        out = (char *)realloc(out, out_cap);
    }
    memcpy(out + o, buf + p, got - p);
    o += (got - p);

    int wfd = open(fpath, O_WRONLY | O_TRUNC);
    if (wfd < 0) { free(buf); free(out); return 1; }
    size_t wr = 0;
    while (wr < o) {
        ssize_t r = write(wfd, out + wr, o - wr);
        if (r <= 0) break;
        wr += (size_t)r;
    }
    close(wfd);
    free(buf);
    free(out);

    OutBuf ob;
    out_init(&ob, 1);
    out_str(&ob, "OK ");
    out_str(&ob, fpath);
    out_char(&ob, ':');
    out_u64(&ob, first_line);
    out_str(&ob, " (");
    out_u64(&ob, (uint64_t)count);
    out_str(&ob, "x)\n");
    out_flush(&ob);
    return 0;
}
