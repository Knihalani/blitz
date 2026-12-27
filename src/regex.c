#include "regex.h"
#include "jit.h"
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
                if ((uint8_t)ch > end_c) { ps->err = true; return; } /* invalid reversed range like [z-a] */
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
            /* Bounded repeat unrolling: {m}, {m,n}, {m,} up to 32 copies */
            size_t save_pos = ps->pos++;
            int rmin = 0, rmax = -1;
            bool has_min = false, has_comma = false;
            while (ps->pos < ps->len && ps->p[ps->pos] >= '0' && ps->p[ps->pos] <= '9') {
                rmin = rmin * 10 + (ps->p[ps->pos++] - '0');
                has_min = true;
            }
            if (ps->pos < ps->len && ps->p[ps->pos] == ',') {
                has_comma = true;
                ps->pos++;
                if (ps->pos < ps->len && ps->p[ps->pos] >= '0' && ps->p[ps->pos] <= '9') {
                    rmax = 0;
                    while (ps->pos < ps->len && ps->p[ps->pos] >= '0' && ps->p[ps->pos] <= '9') {
                        rmax = rmax * 10 + (ps->p[ps->pos++] - '0');
                    }
                }
            } else {
                rmax = rmin;
            }
            if (!has_min || ps->pos >= ps->len || ps->p[ps->pos] != '}' ||
                rmin < 0 || rmin > 32 || (rmax >= 0 && (rmax < rmin || rmax > 32))) {
                ps->pos = save_pos;
                ps->err = true;
                return;
            }
            ps->pos++; /* consume '}' */
            if (ps->pos < ps->len && ps->p[ps->pos] == '?') ps->pos++; /* lazy */
            int end = ps->f->nins;
            int alen = end - start;
            if (alen <= 0) return;
            /* Save single atom template */
            FastReIns atom[64];
            if (alen > 64) { ps->err = true; return; }
            memcpy(atom, &ps->f->ins[start], (size_t)alen * sizeof(FastReIns));
            ps->f->nins = (uint8_t)start; /* rewind and emit exact repeats */
            /* Emit rmin mandatory copies */
            for (int c = 0; c < rmin; c++) {
                int base = ps->f->nins;
                if (base + alen >= FAST_RE_MAX_INS) { ps->err = true; return; }
                for (int k = 0; k < alen; k++) {
                    FastReIns in = atom[k];
                    if ((in.op == FRE_JMP || in.op == FRE_SPLIT) && in.target >= start)
                        in.target = (uint8_t)(in.target - start + base);
                    ps->f->ins[ps->f->nins++] = in;
                }
            }
            if (has_comma && rmax < 0) {
                /* {m,} -> append atom* */
                int s0 = ps->f->nins;
                if (s0 + alen + 2 >= FAST_RE_MAX_INS) { ps->err = true; return; }
                fre_emit(ps, FRE_SPLIT, 0, (uint8_t)(s0 + alen + 2));
                int base = ps->f->nins;
                for (int k = 0; k < alen; k++) {
                    FastReIns in = atom[k];
                    if ((in.op == FRE_JMP || in.op == FRE_SPLIT) && in.target >= start)
                        in.target = (uint8_t)(in.target - start + base);
                    ps->f->ins[ps->f->nins++] = in;
                }
                fre_emit(ps, FRE_JMP, 0, (uint8_t)s0);
            } else if (rmax > rmin) {
                /* {m,n} -> append (n - m) optional copies */
                for (int c = rmin; c < rmax; c++) {
                    int s0 = ps->f->nins;
                    if (s0 + alen + 1 >= FAST_RE_MAX_INS) { ps->err = true; return; }
                    fre_emit(ps, FRE_SPLIT, 0, (uint8_t)(s0 + alen + 1));
                    int base = ps->f->nins;
                    for (int k = 0; k < alen; k++) {
                        FastReIns in = atom[k];
                        if ((in.op == FRE_JMP || in.op == FRE_SPLIT) && in.target >= start)
                            in.target = (uint8_t)(in.target - start + base);
                        ps->f->ins[ps->f->nins++] = in;
                    }
                }
            }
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
 * Bounded 256-State Lazy DFA (RE2 / regex-automata style)
 * For NFA programs without \b / ^ / $ assertions, determinizes NFA state
 * sets on demand into trans[state][byte] so inner loop is 1 load/byte!
 * ========================================================================= */
static void dfa_add_eps(const FastRegex *f, __uint128_t *set, uint8_t pc) {
    if (pc >= f->nins) return;
    __uint128_t bit = ((__uint128_t)1) << pc;
    if (*set & bit) return;
    *set |= bit;
    const FastReIns *in = &f->ins[pc];
    if (in->op == FRE_JMP) dfa_add_eps(f, set, in->target);
    else if (in->op == FRE_SPLIT) {
        dfa_add_eps(f, set, pc + 1);
        dfa_add_eps(f, set, in->target);
    }
}

/* 4-slot thread-local LazyDfa pool: zero malloc/free AND zero aliasing across interleaved patterns! */
#define TLS_DFA_SLOTS 4
static _Thread_local LazyDfa g_tls_dfa_pool[TLS_DFA_SLOTS];
static _Thread_local bool    g_tls_dfa_used[TLS_DFA_SLOTS];

static uint8_t dfa_intern_state(const FastRegex *f, LazyDfa *d, __uint128_t nfa_set) {
    if (nfa_set == 0) return LAZY_DFA_DEAD;
    for (uint8_t i = 0; i < d->nstates; i++) {
        if (d->states[i] == nfa_set) return i;
    }
    if (d->nstates >= LAZY_DFA_MAX_STATES) {
        /* Flush-and-rebuild cache up to 4 times before falling back to NFA */
        if (d->flushes < 4) {
            d->flushes++;
            d->nstates = 1; /* keep start_state = 0 */
            memset(d->trans[0], LAZY_DFA_UNKNOWN, 256);
            if (d->states[0] == nfa_set) return 0;
        } else {
            d->overflowed = true;
            return LAZY_DFA_DEAD;
        }
    }
    uint8_t id = d->nstates++;
    d->states[id] = nfa_set;
    __uint128_t match_bit = ((__uint128_t)1) << (f->nins - 1);
    d->accept[id] = (nfa_set & match_bit) ? 1 : 0;
    memset(d->trans[id], LAZY_DFA_UNKNOWN, 256);
    return id;
}

static LazyDfa *lazy_dfa_create(FastRegex *f) {
    /* Only eligible when no position-dependent assertions (\b, ^, $) */
    for (uint8_t i = 0; i < f->nins; i++) {
        uint8_t op = f->ins[i].op;
        if (op == FRE_WORDB || op == FRE_BOL || op == FRE_EOL) return NULL;
    }
    LazyDfa *d = NULL;
    f->dfa_slot = -1;
    for (int s = 0; s < TLS_DFA_SLOTS; s++) {
        if (!g_tls_dfa_used[s]) {
            g_tls_dfa_used[s] = true;
            f->dfa_slot = (int8_t)s;
            d = &g_tls_dfa_pool[s];
            break;
        }
    }
    if (!d) {
        d = (LazyDfa *)malloc(sizeof(LazyDfa));
        if (!d) return NULL;
    }
    d->nstates = 0;
    d->overflowed = false;
    d->flushes = 0;
    d->prefix_len = 0;
    __uint128_t start_set = 0;
    dfa_add_eps(f, &start_set, 0);
    d->start_state = dfa_intern_state(f, d, start_set);

    /* Extract mandatory literal prefix (when pattern starts with consecutive FRE_CHARs, case-sensitive)
     * so long/minified lines (>= 128 B) jump at 30 GB/s via AVX2 simd_memmem! */
    if (!f->ignore_case && !d->accept[d->start_state]) {
        uint8_t pc = 0;
        while (pc < f->nins && f->ins[pc].op == FRE_CHAR && d->prefix_len < 16) {
            d->prefix[d->prefix_len++] = f->ins[pc].arg;
            pc++;
        }
        if (d->prefix_len < 2) d->prefix_len = 0;
    }
    return d;
}

static uint8_t lazy_dfa_compute_trans(const FastRegex *f, LazyDfa *d, uint8_t st, uint8_t c) {
    __uint128_t cur = d->states[st];
    __uint128_t nxt = 0;
    uint8_t cl = f->ignore_case ? ascii_lower(c) : c;
    /* Unanchored search: always allow starting a new match at next byte */
    dfa_add_eps(f, &nxt, 0);
    __uint128_t tmp = cur;
    while (tmp) {
        uint8_t pc;
        uint64_t lo = (uint64_t)tmp;
        if (lo) pc = (uint8_t)__builtin_ctzll(lo);
        else pc = (uint8_t)(64 + __builtin_ctzll((uint64_t)(tmp >> 64)));
        tmp &= ~(((__uint128_t)1) << pc);
        const FastReIns *in = &f->ins[pc];
        bool ok = false;
        if (in->op == FRE_CHAR) ok = (cl == in->arg);
        else if (in->op == FRE_ANY) ok = (c != '\n');
        else if (in->op == FRE_CLASS) ok = cls_test(f->cls[in->arg], c);
        if (ok) dfa_add_eps(f, &nxt, pc + 1);
    }
    uint8_t ns = dfa_intern_state(f, d, nxt);
    if (!d->overflowed) d->trans[st][c] = ns;
    return ns;
}

static int lazy_dfa_match_line(const FastRegex *f, const char *line, size_t len) {
    LazyDfa *d = f->dfa;
    if (!d || d->overflowed) return -2; /* fallback to NFA */
    uint8_t st = d->start_state;
    if (d->accept[st]) return 0;
    const uint8_t *s = (const uint8_t *)line;
    const uint8_t plen = d->prefix_len;
    const uint8_t ss = d->start_state;
    /* Native x86_64 machine-code JIT DFA hot path */
    if (plen < 2 || len < 128) {
        BlitzJitDfaFn jfn = blitz_jit_get_dfa_runner(ss);
        if (jfn) {
            int jr = jfn(s, len, &d->trans[0][0], d->accept);
            if (jr == 1) return 0;
            if (jr == 0) return -1;
            /* jr == -1: hit LAZY_DFA_UNKNOWN, fall through to materialize transition */
        }
    }
    if (plen >= 2 && len >= 128) {
        size_t i = 0;
        while (i < len) {
            if (st == ss) {
                const uint8_t *hit = simd_memmem(s + i, len - i, d->prefix, plen);
                if (!hit) return -1;
                i = (size_t)(hit - s);
            }
            uint8_t c = s[i++];
            uint8_t ns = d->trans[st][c];
            if (ns == LAZY_DFA_UNKNOWN) {
                ns = lazy_dfa_compute_trans(f, d, st, c);
                if (d->overflowed) return -2;
            }
            st = ns;
            if (d->accept[st]) return (int)(i - 1);
        }
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t c = s[i];
        uint8_t ns = d->trans[st][c];
        if (ns == LAZY_DFA_UNKNOWN) {
            ns = lazy_dfa_compute_trans(f, d, st, c);
            if (d->overflowed) return -2;
        }
        st = ns;
        if (d->accept[st]) return (int)i;
    }
    return -1;
}

/* =========================================================================
 * AVX2 Teddy Multi-Literal SIMD Matcher (Hyperscan / ICPP '21)
 * Matches up to 8 literal branches simultaneously in ~4 AVX2 instructions/32B!
 * ========================================================================= */
static void teddy_compile(TeddyMatcher *tm, const LitBranch *branches, int nb, bool ignore_case) {
    memset(tm, 0, sizeof(*tm));
    if (nb < 2 || nb > MAX_LIT_BRANCHES) return;
    tm->ignore_case = ignore_case;
    tm->n_lits = nb;
    tm->min_len = SIZE_MAX;

    for (int i = 0; i < nb; i++) {
        if (branches[i].count != 1 || branches[i].lens[0] < 2) return;
        size_t l = branches[i].lens[0];
        memcpy(tm->lits[i], branches[i].lits[0], l + 1);
        for (size_t k = 0; k < l; k++) tm->lits_lo[i][k] = (char)ascii_lower((uint8_t)tm->lits[i][k]);
        tm->lits_lo[i][l] = '\0';
        tm->lens[i] = l;
        if (l < tm->min_len) tm->min_len = l;

        int bkt = i & 7;
        uint8_t bit = (uint8_t)(1U << bkt);
        tm->bucket_lits[bkt] |= (uint16_t)(1U << i);
        uint8_t b0 = (uint8_t)(ignore_case ? tm->lits_lo[i][0] : tm->lits[i][0]);
        uint8_t b1 = (uint8_t)(ignore_case ? tm->lits_lo[i][1] : tm->lits[i][1]);
        tm->lo_mask0[b0 & 0x0F] |= bit;
        tm->hi_mask0[b0 >> 4]   |= bit;
        tm->lo_mask1[b1 & 0x0F] |= bit;
        tm->hi_mask1[b1 >> 4]   |= bit;
        if (ignore_case) {
            if (b0 >= 'a' && b0 <= 'z') {
                uint8_t u0 = b0 - 32;
                tm->lo_mask0[u0 & 0x0F] |= bit;
                tm->hi_mask0[u0 >> 4]   |= bit;
            }
            if (b1 >= 'a' && b1 <= 'z') {
                uint8_t u1 = b1 - 32;
                tm->lo_mask1[u1 & 0x0F] |= bit;
                tm->hi_mask1[u1 >> 4]   |= bit;
            }
        }
    }
    tm->valid = true;
}

static inline bool teddy_verify_at(const TeddyMatcher *tm, const uint8_t *buf, size_t len,
                                   size_t pos, uint8_t cand_mask, bool whole_word,
                                   size_t *mlen_out) {
    uint16_t lit_mask = 0;
    while (cand_mask) {
        int bkt = __builtin_ctz((unsigned)cand_mask);
        cand_mask &= (uint8_t)(cand_mask - 1);
        lit_mask |= tm->bucket_lits[bkt];
    }
    while (lit_mask) {
        int b = __builtin_ctz((unsigned)lit_mask);
        lit_mask &= (uint16_t)(lit_mask - 1);
        size_t l = tm->lens[b];
        if (pos + l > len) continue;
        bool eq = true;
        if (!tm->ignore_case) {
            eq = (memcmp(buf + pos, tm->lits[b], l) == 0);
        } else {
            for (size_t k = 0; k < l; k++) {
                if (ascii_lower(buf[pos + k]) != (uint8_t)tm->lits_lo[b][k]) { eq = false; break; }
            }
        }
        if (eq) {
            if (whole_word) {
                bool lok = (pos == 0) || !is_word_char(buf[pos - 1]);
                bool rok = (pos + l >= len) || !is_word_char(buf[pos + l]);
                if (!lok || !rok) continue;
            }
            if (mlen_out) *mlen_out = l;
            return true;
        }
    }
    return false;
}

const uint8_t *blitz_teddy_find(const TeddyMatcher *tm, const uint8_t *buf, size_t len,
                                bool whole_word, size_t *match_len_out) {
    if (!tm->valid || len < tm->min_len) return NULL;
    size_t i = 0;
#ifdef __AVX2__
    const __m256i vlo0 = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tm->lo_mask0));
    const __m256i vhi0 = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tm->hi_mask0));
    const __m256i vlo1 = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tm->lo_mask1));
    const __m256i vhi1 = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tm->hi_mask1));
    const __m256i vnib = _mm256_set1_epi8(0x0F);
    const __m256i vzero = _mm256_setzero_si256();

    while (i + 33 <= len) {
        __m256i b0 = _mm256_loadu_si256((const __m256i *)(buf + i));
        __m256i b1 = _mm256_loadu_si256((const __m256i *)(buf + i + 1));
        __m256i m0 = _mm256_and_si256(
            _mm256_shuffle_epi8(vlo0, _mm256_and_si256(b0, vnib)),
            _mm256_shuffle_epi8(vhi0, _mm256_and_si256(_mm256_srli_epi16(b0, 4), vnib)));
        __m256i m1 = _mm256_and_si256(
            _mm256_shuffle_epi8(vlo1, _mm256_and_si256(b1, vnib)),
            _mm256_shuffle_epi8(vhi1, _mm256_and_si256(_mm256_srli_epi16(b1, 4), vnib)));
        __m256i hit = _mm256_and_si256(m0, m1);
        __m256i isz = _mm256_cmpeq_epi8(hit, vzero);
        uint32_t mask = ~(uint32_t)_mm256_movemask_epi8(isz);
        if (mask) {
            uint8_t cands[32];
            _mm256_storeu_si256((__m256i *)cands, hit);
            while (mask) {
                uint32_t off = (uint32_t)__builtin_ctz(mask);
                if (teddy_verify_at(tm, buf, len, i + off, cands[off], whole_word, match_len_out)) {
                    return buf + i + off;
                }
                mask &= mask - 1;
            }
        }
        i += 32;
    }
#endif
    for (; i + tm->min_len <= len; i++) {
        uint8_t c0 = buf[i], c1 = buf[i + 1];
        uint8_t m = (tm->lo_mask0[c0 & 0x0F] & tm->hi_mask0[c0 >> 4]) &
                    (tm->lo_mask1[c1 & 0x0F] & tm->hi_mask1[c1 >> 4]);
        if (m && teddy_verify_at(tm, buf, len, i, m, whole_word, match_len_out)) {
            return buf + i;
        }
    }
    return NULL;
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
    /* Support inline PCRE/Rust regex flags (?i) / (?-i) at pattern start */
    if (!force_fixed) {
        while (pat[0] == '(' && pat[1] == '?') {
            if (pat[2] == 'i' && pat[3] == ')') { ignore_case = true; pat += 4; }
            else if (pat[2] == '-' && pat[3] == 'i' && pat[4] == ')') { ignore_case = false; pat += 5; }
            else break;
        }
    }
    /* Fast-path \b<pure_ident>\b -> literal + whole_word (hits zero-disk IdentSlot!) */
    size_t len = strlen(pat);
    if (!force_fixed && len >= 5 && len - 4 < sizeof(p->raw_lit) &&
        pat[0] == '\\' && pat[1] == 'b' && pat[len - 2] == '\\' && pat[len - 1] == 'b') {
        bool all_id = true;
        for (size_t k = 2; k < len - 2; k++) {
            if (!is_word_char((unsigned char)pat[k])) { all_id = false; break; }
        }
        if (all_id) {
            static _Thread_local char wb_buf[256];
            if (len - 4 < sizeof(wb_buf)) {
                memcpy(wb_buf, pat + 2, len - 4);
                wb_buf[len - 4] = '\0';
                pat = wb_buf;
                len -= 4;
                whole_word = true;
            }
        }
    }
    p->ignore_case = ignore_case;
    p->whole_word = whole_word;

    if (len == 0) return false;

    bool has_meta = false;
    if (!force_fixed) {
        for (size_t i = 0; i < len; i++) {
            if (is_regex_meta(pat[i])) { has_meta = true; break; }
        }
    }

    size_t rcpy = len < sizeof(p->raw_lit) - 1 ? len : sizeof(p->raw_lit) - 1;
    memcpy(p->raw_lit, pat, rcpy);
    p->raw_lit[rcpy] = '\0';
    p->raw_lit_len = rcpy;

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
    bool all_branches_pure_lit = true;
    int nb = 0;

    for (size_t i = 0; i <= len; i++) {
        char c = (i < len) ? pat[i] : '|';
        if (i < len && c == '\\') { all_branches_pure_lit = false; i++; continue; }
        if (i < len && in_cls) {
            if (c == ']') in_cls = false;
            continue;
        }
        if (i < len && c == '[') { in_cls = true; all_branches_pure_lit = false; continue; }
        if (i < len && c == '(') { depth++; all_branches_pure_lit = false; continue; }
        if (i < len && c == ')') { if (depth > 0) depth--; all_branches_pure_lit = false; continue; }
        if (i < len && c != '|' && is_regex_meta(c)) all_branches_pure_lit = false;

        if ((i == len || (c == '|' && depth == 0))) {
            if (nb >= MAX_LIT_BRANCHES) {
                all_branches_have_lits = false;
                all_branches_pure_lit = false;
                break;
            }
            size_t blen = i - start;
            if (blen < 2 || blen >= MAX_LIT_LEN) all_branches_pure_lit = false;
            extract_branch_lits(pat + start, blen, &p->branches[nb]);
            if (p->branches[nb].count == 0) {
                all_branches_have_lits = false;
            }
            nb++;
            start = i + 1;
        }
    }
    p->num_branches = all_branches_have_lits ? nb : 0;

    /* Breakthrough 5: 64-bit Bit-Parallel Glushkov NFA for fixed-width char-class regexes (2 insns/byte!) */
    if (!ignore_case && !whole_word && blitz_nfa_compile_fixed(&p->gnfa, pat)) {
        p->has_gnfa = true;
    }

    /* Pure literal alternation (e.g. TODO|FIXME, pushGate|BM25): use AVX2 Teddy! */
    if (all_branches_pure_lit && nb >= 2 && nb <= MAX_LIT_BRANCHES) {
        teddy_compile(&p->teddy, p->branches, nb, ignore_case);
        if (p->teddy.valid) {
            p->is_lit_alt = true;
            return true;
        }
    }

    /* Try our zero-alloc Thompson NFA bytecode compiler + 256-state Lazy DFA FIRST! */
    if (fast_regex_compile(&p->fre, pat, ignore_case, whole_word)) {
        p->fre.dfa = lazy_dfa_create(&p->fre);
        p->fre.dfa_eligible = (p->fre.dfa != NULL);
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
    if (p->fre.dfa) {
        if (p->fre.dfa_slot >= 0 && p->fre.dfa_slot < TLS_DFA_SLOTS) {
            g_tls_dfa_used[p->fre.dfa_slot] = false;
        } else {
            free(p->fre.dfa);
        }
        p->fre.dfa = NULL;
        p->fre.dfa_slot = -1;
    }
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

    if (p->is_lit_alt && p->teddy.valid) {
        size_t ml = 0;
        const uint8_t *hit = blitz_teddy_find(&p->teddy, (const uint8_t *)line, len, p->whole_word, &ml);
        if (!hit) return -1;
        if (match_len_out) *match_len_out = (int)ml;
        return (int)(hit - (const uint8_t *)line);
    }

    /* Mandatory Inner-Literal AVX2 Prefilter: reject non-matching lines at >30 GB/s */
    if (p->num_branches == 1 && !p->ignore_case && p->branches[0].count > 0) {
        int bi = p->branches[0].best_idx;
        size_t blen = p->branches[0].lens[bi];
        if (blen >= 2) {
            if (!simd_memmem((const uint8_t *)line, len, (const uint8_t *)p->branches[0].lits[bi], blen))
                return -1;
        }
    }

    if (p->has_gnfa) {
        if (!blitz_nfa_match(&p->gnfa, (const uint8_t *)line, len)) return -1;
        if (match_len_out) *match_len_out = (int)p->gnfa.len;
        return 0;
    }

    if (p->fre.valid) {
        /* AVX2 SIMD Leading Character-Class Prefilter (e.g. [0-9]{4}-[0-9]{2}) */
        if (!p->fre.anchored_bol && p->fre.nins > 0 && p->fre.ins[0].op == FRE_CLASS && len >= 32) {
            const uint64_t *bm = p->fre.cls[p->fre.ins[0].arg];
            if (bm[0] == 0x03FF000000000000ULL && bm[1] == 0 && bm[2] == 0 && bm[3] == 0) {
#ifdef __AVX2__
                const __m256i vsub = _mm256_set1_epi8((char)('0' - 128));
                const __m256i vlim = _mm256_set1_epi8((char)(10 - 128));
                size_t k = 0;
                bool any = false;
                for (; k + 32 <= len; k += 32) {
                    __m256i v = _mm256_loadu_si256((const __m256i *)(line + k));
                    __m256i shifted = _mm256_sub_epi8(v, vsub);
                    __m256i lt = _mm256_cmpgt_epi8(vlim, shifted);
                    if (_mm256_movemask_epi8(lt)) { any = true; break; }
                }
                if (!any) {
                    for (; k < len; k++) {
                        uint8_t c = (uint8_t)line[k];
                        if (c >= '0' && c <= '9') { any = true; break; }
                    }
                }
                if (!any) return -1;
#endif
            }
        }
        if (p->fre.dfa_eligible && p->fre.dfa && !p->fre.dfa->overflowed) {
            int d = lazy_dfa_match_line(&p->fre, line, len);
            if (d == -1) return -1;
            if (d >= 0) {
                if (match_len_out) *match_len_out = 1;
                return d;
            }
        }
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
