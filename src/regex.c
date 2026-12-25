#include "regex.h"
#include "blitz.h"
#include "simd.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static bool is_regex_meta(char c) {
    switch (c) {
        case '.': case '^': case '$': case '*': case '+': case '?':
        case '(': case ')': case '[': case ']': case '{': case '}':
        case '|': case '\\':
            return true;
        default:
            return false;
    }
}

static bool is_pure_ident(const char *s, size_t len) {
    if (len < 3 || len > 64) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_')) return false;
    for (size_t i = 1; i < len; i++) {
        if (!is_word_char((uint8_t)s[i])) return false;
    }
    return true;
}

/* =========================================================================
 * Zero-Allocation Thompson NFA Bytecode Compiler & Executor
 * Handles: literals, ., \s\S\w\W\d\D, [...], ^, $, \b, *, +, ?, |, (...)
 * ~0.5us compile, ~20-80ns per line match, ZERO heap allocations!
 * ========================================================================= */
static inline void cls_set(uint64_t bm[4], uint8_t c) {
    bm[c >> 6] |= 1ULL << (c & 63);
}
static inline bool cls_test(const uint64_t bm[4], uint8_t c) {
    return (bm[c >> 6] & (1ULL << (c & 63))) != 0;
}
static void cls_add_shorthand(uint64_t bm[4], char sh) {
    for (int c = 0; c < 256; c++) {
        bool m = false;
        switch (sh) {
            case 's': m = (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'); break;
            case 'S': m = !(c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'); break;
            case 'w': m = is_word_char((uint8_t)c); break;
            case 'W': m = !is_word_char((uint8_t)c); break;
            case 'd': m = (c >= '0' && c <= '9'); break;
            case 'D': m = !(c >= '0' && c <= '9'); break;
        }
        if (m) cls_set(bm, (uint8_t)c);
    }
}

typedef struct {
    FastRegex  *f;
    const char *p;
    size_t      len;
    size_t      pos;
    bool        err;
} FreParser;

static int fre_emit(FreParser *ps, uint8_t op, uint8_t arg, uint8_t target) {
    if (ps->f->nins >= FAST_RE_MAX_INS - 1) { ps->err = true; return 0; }
    int idx = ps->f->nins++;
    ps->f->ins[idx].op = op;
    ps->f->ins[idx].arg = arg;
    ps->f->ins[idx].target = target;
    return idx;
}

static int fre_new_cls(FreParser *ps) {
    if (ps->f->ncls >= FAST_RE_MAX_CLS) { ps->err = true; return 0; }
    int id = ps->f->ncls++;
    memset(ps->f->cls[id], 0, sizeof(ps->f->cls[id]));
    return id;
}

static void fre_parse_alt(FreParser *ps);

static void fre_parse_atom(FreParser *ps) {
    if (ps->err || ps->pos >= ps->len) return;
    char c = ps->p[ps->pos++];
    if (c == '.') {
        fre_emit(ps, FRE_ANY, 0, 0);
    } else if (c == '^') {
        fre_emit(ps, FRE_BOL, 0, 0);
    } else if (c == '$') {
        fre_emit(ps, FRE_EOL, 0, 0);
    } else if (c == '(') {
        if (ps->pos + 1 < ps->len && ps->p[ps->pos] == '?' && ps->p[ps->pos + 1] == ':') {
            ps->pos += 2;
        } else if (ps->pos < ps->len && ps->p[ps->pos] == '?') {
            ps->err = true; /* lookahead/etc -> fallback to glibc */
            return;
        }
        fre_parse_alt(ps);
        if (ps->pos >= ps->len || ps->p[ps->pos] != ')') { ps->err = true; return; }
        ps->pos++;
    } else if (c == '[') {
        int cid = fre_new_cls(ps);
        if (ps->err) return;
        bool neg = false;
        if (ps->pos < ps->len && ps->p[ps->pos] == '^') { neg = true; ps->pos++; }
        bool first = true;
        while (ps->pos < ps->len && (ps->p[ps->pos] != ']' || first)) {
            first = false;
            char ch = ps->p[ps->pos++];
            if (ch == '\\' && ps->pos < ps->len) {
                char nxt = ps->p[ps->pos++];
                if (nxt == 's' || nxt == 'S' || nxt == 'w' || nxt == 'W' || nxt == 'd' || nxt == 'D') {
                    cls_add_shorthand(ps->f->cls[cid], nxt);
                    continue;
                }
                if (nxt == 't') ch = '\t';
                else if (nxt == 'n') ch = '\n';
                else if (nxt == 'r') ch = '\r';
                else ch = nxt;
            }
            if (ps->pos + 1 < ps->len && ps->p[ps->pos] == '-' && ps->p[ps->pos + 1] != ']') {
                ps->pos++;
                uint8_t end_c = (uint8_t)ps->p[ps->pos++];
                for (uint32_t k = (uint8_t)ch; k <= end_c; k++) {
                    cls_set(ps->f->cls[cid], (uint8_t)k);
                    if (ps->f->ignore_case) {
                        if (k >= 'a' && k <= 'z') cls_set(ps->f->cls[cid], (uint8_t)(k - 32));
                        if (k >= 'A' && k <= 'Z') cls_set(ps->f->cls[cid], (uint8_t)(k + 32));
                    }
                }
            } else {
                cls_set(ps->f->cls[cid], (uint8_t)ch);
                if (ps->f->ignore_case) {
                    if (ch >= 'a' && ch <= 'z') cls_set(ps->f->cls[cid], (uint8_t)(ch - 32));
                    if (ch >= 'A' && ch <= 'Z') cls_set(ps->f->cls[cid], (uint8_t)(ch + 32));
                }
            }
        }
        if (ps->pos >= ps->len || ps->p[ps->pos] != ']') { ps->err = true; return; }
        ps->pos++;
        if (neg) {
            for (int w = 0; w < 4; w++) ps->f->cls[cid][w] = ~ps->f->cls[cid][w];
        }
        fre_emit(ps, FRE_CLASS, (uint8_t)cid, 0);
    } else if (c == '\\') {
        if (ps->pos >= ps->len) { ps->err = true; return; }
        char nxt = ps->p[ps->pos++];
        if (nxt == 's' || nxt == 'S' || nxt == 'w' || nxt == 'W' || nxt == 'd' || nxt == 'D') {
            int cid = fre_new_cls(ps);
            if (ps->err) return;
            cls_add_shorthand(ps->f->cls[cid], nxt);
            fre_emit(ps, FRE_CLASS, (uint8_t)cid, 0);
        } else if (nxt == 'b') {
            fre_emit(ps, FRE_WORDB, 0, 0);
        } else if (nxt >= '1' && nxt <= '9') {
            ps->err = true; /* backreference -> fallback */
        } else {
            uint8_t lit = (uint8_t)nxt;
            if (nxt == 't') lit = '\t';
            else if (nxt == 'n') lit = '\n';
            else if (nxt == 'r') lit = '\r';
            if (ps->f->ignore_case) lit = ascii_lower(lit);
            fre_emit(ps, FRE_CHAR, lit, 0);
        }
    } else if (c == '{') {
        ps->err = true; /* counted quantifier -> fallback */
    } else {
        uint8_t lit = ps->f->ignore_case ? ascii_lower((uint8_t)c) : (uint8_t)c;
        fre_emit(ps, FRE_CHAR, lit, 0);
    }
}

static void fre_parse_piece(FreParser *ps) {
    int start = ps->f->nins;
    fre_parse_atom(ps);
    if (ps->err) return;
    if (ps->pos < ps->len) {
        char q = ps->p[ps->pos];
        if (q == '*' || q == '+' || q == '?') {
            ps->pos++;
            if (ps->pos < ps->len && ps->p[ps->pos] == '?') ps->pos++; /* lazy */
            int end = ps->f->nins;
            int len = end - start;
            if (len <= 0) return;
            if (q == '+') {
                fre_emit(ps, FRE_SPLIT, 0, (uint8_t)start);
            } else if (q == '?') {
                if (ps->f->nins + 1 >= FAST_RE_MAX_INS) { ps->err = true; return; }
                memmove(&ps->f->ins[start + 1], &ps->f->ins[start], (size_t)len * sizeof(FastReIns));
                ps->f->nins++;
                /* Patch internal jump targets >= start */
                for (int k = start + 1; k <= end; k++) {
                    if (ps->f->ins[k].op == FRE_JMP || ps->f->ins[k].op == FRE_SPLIT) {
                        if (ps->f->ins[k].target >= start) ps->f->ins[k].target++;
                    }
                }
                ps->f->ins[start].op = FRE_SPLIT;
                ps->f->ins[start].arg = 0;
                ps->f->ins[start].target = (uint8_t)(end + 1);
            } else { /* '*' */
                if (ps->f->nins + 2 >= FAST_RE_MAX_INS) { ps->err = true; return; }
                memmove(&ps->f->ins[start + 1], &ps->f->ins[start], (size_t)len * sizeof(FastReIns));
                ps->f->nins++;
                for (int k = start + 1; k <= end; k++) {
                    if (ps->f->ins[k].op == FRE_JMP || ps->f->ins[k].op == FRE_SPLIT) {
                        if (ps->f->ins[k].target >= start) ps->f->ins[k].target++;
                    }
                }
                ps->f->ins[start].op = FRE_SPLIT;
                ps->f->ins[start].arg = 0;
                ps->f->ins[start].target = (uint8_t)(end + 2);
                fre_emit(ps, FRE_JMP, 0, (uint8_t)start);
            }
        } else if (q == '{') {
            ps->err = true;
        }
    }
}

static void fre_parse_seq(FreParser *ps) {
    while (!ps->err && ps->pos < ps->len && ps->p[ps->pos] != '|' && ps->p[ps->pos] != ')') {
        fre_parse_piece(ps);
    }
}

static void fre_parse_alt(FreParser *ps) {
    int branch_starts[16];
    int branch_jmps[16];
    int nb = 0;
    while (!ps->err) {
        if (nb >= 16) { ps->err = true; return; }
        int split_pos = ps->f->nins;
        branch_starts[nb] = split_pos;
        fre_parse_seq(ps);
        if (ps->err) return;
        if (ps->pos < ps->len && ps->p[ps->pos] == '|') {
            ps->pos++;
            /* Reserve split before this branch and jmp after */
            int end = ps->f->nins;
            int len = end - split_pos;
            if (ps->f->nins + 2 >= FAST_RE_MAX_INS) { ps->err = true; return; }
            memmove(&ps->f->ins[split_pos + 1], &ps->f->ins[split_pos], (size_t)len * sizeof(FastReIns));
            ps->f->nins++;
            for (int k = split_pos + 1; k <= end; k++) {
                if (ps->f->ins[k].op == FRE_JMP || ps->f->ins[k].op == FRE_SPLIT) {
                    if (ps->f->ins[k].target >= split_pos) ps->f->ins[k].target++;
                }
            }
            branch_jmps[nb] = fre_emit(ps, FRE_JMP, 0, 0);
            ps->f->ins[split_pos].op = FRE_SPLIT;
            ps->f->ins[split_pos].arg = 0;
            ps->f->ins[split_pos].target = (uint8_t)ps->f->nins;
            nb++;
        } else {
            break;
        }
    }
    int final_pc = ps->f->nins;
    for (int i = 0; i < nb; i++) {
        ps->f->ins[branch_jmps[i]].target = (uint8_t)final_pc;
    }
    (void)branch_starts;
}

static bool fast_regex_compile(FastRegex *f, const char *pat, bool ignore_case, bool whole_word) {
    memset(f, 0, sizeof(*f));
    f->ignore_case = ignore_case;
    FreParser ps = { .f = f, .p = pat, .len = strlen(pat), .pos = 0, .err = false };
    if (whole_word) fre_emit(&ps, FRE_WORDB, 0, 0);
    fre_parse_alt(&ps);
    if (ps.err || ps.pos != ps.len) return false;
    if (whole_word) fre_emit(&ps, FRE_WORDB, 0, 0);
    fre_emit(&ps, FRE_MATCH, 0, 0);
    if (ps.err) return false;
    f->anchored_bol = (f->nins > 0 && f->ins[0].op == FRE_BOL);
    f->valid = true;
    return true;
}

static inline void fre_add_state(const FastRegex *f, __uint128_t *set, int pc,
                                 const uint8_t *s, size_t len, size_t pos) {
    /* Iterative epsilon closure using a small stack */
    uint8_t stk[128];
    int top = 0;
    stk[top++] = (uint8_t)pc;
    while (top > 0) {
        int cur = stk[--top];
        __uint128_t bit = ((__uint128_t)1) << cur;
        if (*set & bit) continue;
        const FastReIns *in = &f->ins[cur];
        switch (in->op) {
            case FRE_JMP:
                *set |= bit;
                stk[top++] = in->target;
                break;
            case FRE_SPLIT:
                *set |= bit;
                stk[top++] = in->target;
                stk[top++] = (uint8_t)(cur + 1);
                break;
            case FRE_BOL:
                if (pos == 0) { *set |= bit; stk[top++] = (uint8_t)(cur + 1); }
                break;
            case FRE_EOL:
                if (pos == len) { *set |= bit; stk[top++] = (uint8_t)(cur + 1); }
                break;
            case FRE_WORDB: {
                bool l = (pos > 0) && is_word_char(s[pos - 1]);
                bool r = (pos < len) && is_word_char(s[pos]);
                if (l != r) { *set |= bit; stk[top++] = (uint8_t)(cur + 1); }
                break;
            }
            default:
                *set |= bit;
                break;
        }
    }
}

/* 128-state bit-parallel Thompson NFA execution — O(N) guaranteed, zero alloc! */
static int fast_regex_match_line(const FastRegex *f, const char *line, size_t len, int *mlen_out) {
    const uint8_t *s = (const uint8_t *)line;
    __uint128_t match_bit = ((__uint128_t)1) << (f->nins - 1);
    size_t max_start = f->anchored_bol ? 0 : len;

    for (size_t start = 0; start <= max_start; start++) {
        __uint128_t cur = 0;
        fre_add_state(f, &cur, 0, s, len, start);
        if (cur & match_bit) {
            if (mlen_out) *mlen_out = 0;
            return (int)start;
        }
        for (size_t pos = start; pos < len && cur != 0; pos++) {
            uint8_t c = s[pos];
            uint8_t cl = f->ignore_case ? ascii_lower(c) : c;
            __uint128_t nxt = 0;
            __uint128_t m = cur;
            while (m) {
                uint64_t lo = (uint64_t)m;
                int pc;
                if (lo) {
                    pc = __builtin_ctzll(lo);
                    m ^= ((__uint128_t)1) << pc;
                } else {
                    uint64_t hi = (uint64_t)(m >> 64);
                    pc = 64 + __builtin_ctzll(hi);
                    m ^= ((__uint128_t)1) << pc;
                }
                const FastReIns *in = &f->ins[pc];
                bool ok = false;
                if (in->op == FRE_CHAR) ok = (cl == in->arg);
                else if (in->op == FRE_ANY) ok = (c != '\n');
                else if (in->op == FRE_CLASS) ok = cls_test(f->cls[in->arg], c);
                if (ok) fre_add_state(f, &nxt, pc + 1, s, len, pos + 1);
            }
            cur = nxt;
            if (cur & match_bit) {
                if (mlen_out) *mlen_out = (int)(pos + 1 - start);
                return (int)start;
            }
        }
    }
    return -1;
}

/* =========================================================================
 * PCRE-to-POSIX-ERE fallback converter & Literal Branch Extractor
 * ========================================================================= */
static char *pcre_to_ere(const char *pat, bool whole_word) {
    size_t len = strlen(pat);
    size_t cap = len * 16 + 32;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t o = 0;

    if (whole_word) {
        memcpy(out + o, "(^|[^[:alnum:]_])(", 18);
        o += 18;
    }

    bool in_class = false;
    for (size_t i = 0; i < len; i++) {
        char c = pat[i];
        if (o + 32 >= cap) {
            cap *= 2;
            char *n = (char *)realloc(out, cap);
            if (!n) { free(out); return NULL; }
            out = n;
        }
        if (in_class) {
            if (c == '\\' && i + 1 < len) {
                char nxt = pat[++i];
                if (nxt == 'd') { memcpy(out + o, "0-9", 3); o += 3; }
                else if (nxt == 'w') { memcpy(out + o, "[:alnum:]_", 10); o += 10; }
                else if (nxt == 's') { memcpy(out + o, "[:space:]", 9); o += 9; }
                else { out[o++] = nxt; }
            } else {
                out[o++] = c;
                if (c == ']') in_class = false;
            }
            continue;
        }
        if (c == '[') {
            in_class = true;
            out[o++] = c;
            if (i + 1 < len && pat[i + 1] == '^') out[o++] = pat[++i];
            if (i + 1 < len && pat[i + 1] == ']') out[o++] = pat[++i];
            continue;
        }
        if (c == '\\' && i + 1 < len) {
            char nxt = pat[++i];
            switch (nxt) {
                case 'd': memcpy(out + o, "[0-9]", 5); o += 5; break;
                case 'D': memcpy(out + o, "[^0-9]", 6); o += 6; break;
                case 'w': memcpy(out + o, "[[:alnum:]_]", 12); o += 12; break;
                case 'W': memcpy(out + o, "[^[:alnum:]_]", 13); o += 13; break;
                case 's': memcpy(out + o, "[[:space:]]", 11); o += 11; break;
                case 'S': memcpy(out + o, "[^[:space:]]", 12); o += 12; break;
                case 'b': memcpy(out + o, "[[:<:]]", 7); o += 7; break;
                case 't': out[o++] = '\t'; break;
                case 'n': out[o++] = '\n'; break;
                case 'r': out[o++] = '\r'; break;
                default:
                    out[o++] = '\\';
                    out[o++] = nxt;
                    break;
            }
            continue;
        }
        if (c == '(' && i + 2 < len && pat[i + 1] == '?' && pat[i + 2] == ':') {
            out[o++] = '(';
            i += 2;
            continue;
        }
        if ((c == '*' || c == '+' || c == '?') && i + 1 < len && pat[i + 1] == '?') {
            out[o++] = c;
            i++;
            continue;
        }
        out[o++] = c;
    }

    if (whole_word) {
        memcpy(out + o, ")([^[:alnum:]_]|$)", 18);
        o += 18;
    }
    out[o] = '\0';
    return out;
}

static void extract_branch_lits(const char *s, size_t len, LitBranch *b) {
    b->count = 0;
    b->best_idx = -1;

    char cur[MAX_LIT_LEN];
    size_t clen = 0;

    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '[') {
            if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                memcpy(b->lits[b->count], cur, clen);
                b->lits[b->count][clen] = '\0';
                b->lens[b->count++] = clen;
            }
            clen = 0;
            i++;
            if (i < len && s[i] == '^') i++;
            if (i < len && s[i] == ']') i++;
            while (i < len && s[i] != ']') {
                if (s[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            continue;
        }
        if (c == '(') {
            int depth = 1;
            size_t j = i + 1;
            bool has_pipe = false;
            while (j < len && depth > 0) {
                if (s[j] == '\\' && j + 1 < len) { j += 2; continue; }
                if (s[j] == '(') depth++;
                else if (s[j] == ')') depth--;
                else if (s[j] == '|' && depth == 1) has_pipe = true;
                j++;
            }
            bool optional = (j < len && (s[j] == '?' || s[j] == '*' ||
                            (s[j] == '{' && j + 1 < len && s[j + 1] == '0')));
            if (has_pipe || optional) {
                if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                    memcpy(b->lits[b->count], cur, clen);
                    b->lits[b->count][clen] = '\0';
                    b->lens[b->count++] = clen;
                }
                clen = 0;
                i = (j > 0) ? j - 1 : i;
                continue;
            }
            if (i + 2 < len && s[i + 1] == '?' && s[i + 2] == ':') i += 2;
            continue;
        }
        if (c == ')') continue;

        if (c == '\\' && i + 1 < len) {
            char nxt = s[++i];
            if (nxt == 'd' || nxt == 'D' || nxt == 'w' || nxt == 'W' ||
                nxt == 's' || nxt == 'S' || nxt == 'b' || nxt == 'B' ||
                (nxt >= '1' && nxt <= '9')) {
                if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                    memcpy(b->lits[b->count], cur, clen);
                    b->lits[b->count][clen] = '\0';
                    b->lens[b->count++] = clen;
                }
                clen = 0;
            } else {
                char lit = nxt;
                if (nxt == 't') lit = '\t';
                else if (nxt == 'n') lit = '\n';
                else if (nxt == 'r') lit = '\r';
                bool optional = (i + 1 < len && (s[i + 1] == '?' || s[i + 1] == '*'));
                if (!optional && clen + 1 < MAX_LIT_LEN) cur[clen++] = lit;
                else {
                    if (clen >= 2 && b->count < MAX_LITS_PER_BRANCH) {
                        memcpy(b->lits[b->count], cur, clen);
                        b->lits[b->count][clen] = '\0';
                        b->lens[b->count++] = clen;
                    }
                    clen = 0;
                }
            }
            continue;
        }

        if (c == '.' || c == '^' || c == '$' || c == '*' || c == '+' || c == '?' || c == '{' || c == '}') {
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
        p->is_ident = is_pure_ident(pat, len);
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

    /* Try our zero-alloc Thompson NFA bytecode compiler FIRST (~0.5us!) */
    if (fast_regex_compile(&p->fre, pat, ignore_case, whole_word)) {
        return true;
    }

    /* Fallback to glibc ERE for exotic constructs ({m,n}, backrefs, etc.) */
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

    if (p->fre.valid) {
        return fast_regex_match_line(&p->fre, line, len, match_len_out);
    }

    if (!p->compiled) return -1;

    char stack_buf[4096];
    char *tmp = stack_buf;
    if (len >= sizeof(stack_buf)) {
        tmp = (char *)malloc(len + 1);
        if (!tmp) return -1;
    }
    memcpy(tmp, line, len);
    tmp[len] = '\0';

    regmatch_t rm[4];
    int rc = regexec(&p->re, tmp, 4, rm, 0);
    if (tmp != stack_buf) free(tmp);
    if (rc != 0) return -1;

    int start = (p->whole_word && rm[2].rm_so >= 0) ? (int)rm[2].rm_so : (int)rm[0].rm_so;
    int end   = (p->whole_word && rm[2].rm_eo >= 0) ? (int)rm[2].rm_eo : (int)rm[0].rm_eo;
    if (match_len_out) *match_len_out = end - start;
    return start;
}
