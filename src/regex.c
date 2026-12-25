#include "regex.h"
#include "blitz.h"
#include "simd.h"
#include <stdlib.h>
#include <string.h>

static bool is_regex_meta(char c) {
    switch (c) {
        case '.': case '*': case '+': case '?': case '^': case '$':
        case '[': case ']': case '(': case ')': case '{': case '}':
        case '|': case '\\':
            return true;
        default:
            return false;
    }
}

/* Convert PCRE-style shorthand escapes (\d, \w, \s, \b) to POSIX ERE for glibc regcomp */
static char *pcre_to_ere(const char *pat, bool whole_word) {
    size_t len = strlen(pat);
    size_t cap = len * 16 + 32;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t j = 0;

    if (whole_word) {
        memcpy(out + j, "\\<(", 3);
        j += 3;
    }

    bool in_class = false;
    for (size_t i = 0; i < len; i++) {
        if (pat[i] == '[' && !in_class) {
            in_class = true;
            out[j++] = '[';
            if (i + 1 < len && pat[i + 1] == '^') out[j++] = pat[++i];
            if (i + 1 < len && pat[i + 1] == ']') out[j++] = pat[++i];
            continue;
        }
        if (pat[i] == ']' && in_class) {
            in_class = false;
            out[j++] = ']';
            continue;
        }
        if (pat[i] == '\\' && i + 1 < len) {
            char next = pat[i + 1];
            if (next == 'd') {
                const char *r = in_class ? "[:digit:]" : "[[:digit:]]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 'D' && !in_class) {
                const char *r = "[^[:digit:]]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 'w') {
                const char *r = in_class ? "[:alnum:]_" : "[[:alnum:]_]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 'W' && !in_class) {
                const char *r = "[^[:alnum:]_]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 's') {
                const char *r = in_class ? "[:space:]" : "[[:space:]]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 'S' && !in_class) {
                const char *r = "[^[:space:]]";
                size_t rl = strlen(r);
                memcpy(out + j, r, rl); j += rl; i++; continue;
            } else if (next == 't') {
                out[j++] = '\t'; i++; continue;
            } else if (next == 'n') {
                out[j++] = '\n'; i++; continue;
            }
        }
        /* Handle non-capturing (?:...) -> (...) */
        if (!in_class && pat[i] == '(' && i + 2 < len && pat[i + 1] == '?' && pat[i + 2] == ':') {
            out[j++] = '(';
            i += 2;
            continue;
        }
        /* Handle lazy quantifiers *?, +?, ?? -> *, +, ? */
        if (!in_class && (pat[i] == '*' || pat[i] == '+' || pat[i] == '?') &&
            i + 1 < len && pat[i + 1] == '?') {
            out[j++] = pat[i];
            i++;
            continue;
        }
        out[j++] = pat[i];
    }

    if (whole_word) {
        memcpy(out + j, ")\\>", 3);
        j += 3;
    }
    out[j] = '\0';
    return out;
}

/* Extract required literal substrings from one regex branch (no top-level '|'). */
static void extract_branch_lits(const char *s, size_t len, LitBranch *b) {
    b->count = 0;
    b->best_idx = -1;

    char cur[MAX_LIT_LEN];
    size_t clen = 0;

    int paren_depth = 0;
    bool in_class = false;

    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (in_class) {
            if (c == '\\' && i + 1 < len) { i++; continue; }
            if (c == ']') in_class = false;
            continue;
        }
        if (c == '(') {
            if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                memcpy(b->lits[b->count], cur, clen);
                b->lits[b->count][clen] = '\0';
                b->lens[b->count++] = clen;
            }
            clen = 0;
            paren_depth++;
            continue;
        }
        if (c == ')') {
            if (paren_depth > 0) paren_depth--;
            clen = 0;
            continue;
        }
        if (paren_depth > 0) continue;

        if (c == '[') {
            if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                memcpy(b->lits[b->count], cur, clen);
                b->lits[b->count][clen] = '\0';
                b->lens[b->count++] = clen;
            }
            clen = 0;
            in_class = true;
            if (i + 1 < len && s[i + 1] == '^') i++;
            if (i + 1 < len && s[i + 1] == ']') i++;
            continue;
        }

        if (c == '\\' && i + 1 < len) {
            char next = s[i + 1];
            /* Shorthand classes break literal runs */
            if (next == 'd' || next == 'D' || next == 'w' || next == 'W' ||
                next == 's' || next == 'S' || next == 'b' || next == 'B' ||
                next == '<' || next == '>' || (next >= '1' && next <= '9')) {
                if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                    memcpy(b->lits[b->count], cur, clen);
                    b->lits[b->count][clen] = '\0';
                    b->lens[b->count++] = clen;
                }
                clen = 0;
                i++;
                continue;
            }
            /* Escaped literal char */
            char lit_c = (next == 't') ? '\t' : (next == 'n') ? '\n' : next;
            i++;
            /* Check if followed by ? or * or {0,...} */
            bool optional = (i + 1 < len && (s[i + 1] == '?' || s[i + 1] == '*' ||
                            (s[i + 1] == '{' && i + 2 < len && s[i + 2] == '0')));
            if (optional) {
                if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                    memcpy(b->lits[b->count], cur, clen);
                    b->lits[b->count][clen] = '\0';
                    b->lens[b->count++] = clen;
                }
                clen = 0;
            } else if (clen + 1 < MAX_LIT_LEN) {
                cur[clen++] = lit_c;
            }
            continue;
        }

        if (c == '.' || c == '^' || c == '$' || c == '*' || c == '+' || c == '?' || c == '{' || c == '}') {
            /* If quantifier is ? or * or {0,...}, the previous char was optional! */
            if ((c == '?' || c == '*' || (c == '{' && i + 1 < len && s[i + 1] == '0')) && clen > 0) {
                clen--;
            }
            if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                memcpy(b->lits[b->count], cur, clen);
                b->lits[b->count][clen] = '\0';
                b->lens[b->count++] = clen;
            }
            clen = 0;
            if (c == '{') {
                while (i < len && s[i] != '}') i++;
            }
            continue;
        }

        /* Plain literal char */
        bool optional = (i + 1 < len && (s[i + 1] == '?' || s[i + 1] == '*' ||
                        (s[i + 1] == '{' && i + 2 < len && s[i + 2] == '0')));
        if (optional) {
            if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                memcpy(b->lits[b->count], cur, clen);
                b->lits[b->count][clen] = '\0';
                b->lens[b->count++] = clen;
            }
            clen = 0;
        } else if (clen + 1 < MAX_LIT_LEN) {
            cur[clen++] = c;
        }
    }

    if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
        memcpy(b->lits[b->count], cur, clen);
        b->lits[b->count][clen] = '\0';
        b->lens[b->count++] = clen;
    }

    size_t best_len = 0;
    for (int k = 0; k < b->count; k++) {
        if (b->lens[k] > best_len) {
            best_len = b->lens[k];
            b->best_idx = k;
        }
    }
}

bool blitz_pattern_compile(BlitzPattern *p, const char *pat, bool force_fixed,
                           bool ignore_case, bool whole_word) {
    memset(p, 0, sizeof(*p));
    p->ignore_case = ignore_case;
    p->whole_word = whole_word;

    size_t len = strlen(pat);
    if (len == 0) return false;

    bool has_meta = false;
    if (!force_fixed) {
        for (size_t i = 0; i < len; i++) {
            if (is_regex_meta(pat[i])) { has_meta = true; break; }
        }
    }

    if (!has_meta && len < sizeof(p->raw_lit)) {
        p->is_literal = true;
        memcpy(p->raw_lit, pat, len + 1);
        p->raw_lit_len = len;
        for (size_t i = 0; i < len; i++) p->raw_lit_lower[i] = (char)ascii_lower((uint8_t)pat[i]);
        p->raw_lit_lower[len] = '\0';

        if (len >= 2) {
            p->num_branches = 1;
            p->branches[0].count = 1;
            p->branches[0].best_idx = 0;
            size_t cl = len < MAX_LIT_LEN - 1 ? len : MAX_LIT_LEN - 1;
            memcpy(p->branches[0].lits[0], pat, cl);
            p->branches[0].lits[0][cl] = '\0';
            p->branches[0].lens[0] = cl;
        }
        return true;
    }

    /* Regex mode: split on top-level '|' to extract trigram literals per branch */
    int depth = 0;
    bool in_cls = false;
    size_t start = 0;
    bool all_branches_have_lits = true;
    int nb = 0;

    for (size_t i = 0; i <= len; i++) {
        char c = (i < len) ? pat[i] : '|';
        if (i < len && c == '\\') { i++; continue; }
        if (i < len && in_cls) {
            if (c == ']') in_cls = false;
            continue;
        }
        if (i < len && c == '[') { in_cls = true; continue; }
        if (i < len && c == '(') { depth++; continue; }
        if (i < len && c == ')') { if (depth > 0) depth--; continue; }

        if ((i == len || (c == '|' && depth == 0))) {
            if (nb >= MAX_LIT_BRANCHES) {
                all_branches_have_lits = false;
                break;
            }
            extract_branch_lits(pat + start, i - start, &p->branches[nb]);
            if (p->branches[nb].count == 0) {
                all_branches_have_lits = false;
            }
            nb++;
            start = i + 1;
        }
    }
    p->num_branches = all_branches_have_lits ? nb : 0;

    char *ere = pcre_to_ere(pat, whole_word);
    if (!ere) return false;
    int flags = REG_EXTENDED | (ignore_case ? REG_ICASE : 0);
    int rc = regcomp(&p->re, ere, flags);
    free(ere);
    if (rc != 0) return false;
    p->compiled = true;
    return true;
}

void blitz_pattern_free(BlitzPattern *p) {
    if (p->compiled) {
        regfree(&p->re);
        p->compiled = false;
    }
}

int blitz_pattern_match_line(const BlitzPattern *p, const char *line, size_t len,
                             int *match_len_out) {
    if (p->is_literal) {
        const uint8_t *base = (const uint8_t *)line;
        size_t pos = 0;
        while (pos + p->raw_lit_len <= len) {
            const uint8_t *hit = p->ignore_case
                ? simd_memcasemem(base + pos, len - pos, (const uint8_t *)p->raw_lit_lower, p->raw_lit_len)
                : simd_memmem(base + pos, len - pos, (const uint8_t *)p->raw_lit, p->raw_lit_len);
            if (!hit) return -1;
            size_t col = (size_t)(hit - base);
            if (p->whole_word) {
                bool left_ok = (col == 0) || !is_word_char(base[col - 1]);
                bool right_ok = (col + p->raw_lit_len >= len) || !is_word_char(base[col + p->raw_lit_len]);
                if (!left_ok || !right_ok) {
                    pos = col + 1;
                    continue;
                }
            }
            if (match_len_out) *match_len_out = (int)p->raw_lit_len;
            return (int)col;
        }
        return -1;
    }

    /* Fast line-level SIMD anchor pre-filter for single-branch regexes */
    if (p->num_branches == 1 && p->branches[0].best_idx >= 0) {
        const LitBranch *b = &p->branches[0];
        const char *anchor = b->lits[b->best_idx];
        size_t alen = b->lens[b->best_idx];
        if (p->ignore_case) {
            uint8_t lower[MAX_LIT_LEN];
            for (size_t i = 0; i < alen; i++) lower[i] = ascii_lower((uint8_t)anchor[i]);
            if (!simd_memcasemem((const uint8_t *)line, len, lower, alen)) return -1;
        } else {
            if (!simd_memmem((const uint8_t *)line, len, (const uint8_t *)anchor, alen)) return -1;
        }
    }

    /* Execute compiled POSIX ERE using REG_STARTEND (zero copy, no null-termination needed!) */
    regmatch_t rm;
    rm.rm_so = 0;
    rm.rm_eo = (regoff_t)len;
    if (regexec(&p->re, line, 1, &rm, REG_STARTEND) == 0) {
        if (match_len_out) *match_len_out = (int)(rm.rm_eo - rm.rm_so);
        return (int)rm.rm_so;
    }
    return -1;
}
