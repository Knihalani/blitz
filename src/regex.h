#ifndef BLITZ_REGEX_H
#define BLITZ_REGEX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <regex.h>
#include "nfa_simd.h"

#define MAX_LIT_BRANCHES 16
#define MAX_LITS_PER_BRANCH 8
#define MAX_LIT_LEN 128

/* Zero-allocation Thompson NFA bytecode engine for 99% of agent regexes */
#define FAST_RE_MAX_INS 128
#define FAST_RE_MAX_CLS 16

enum {
    FRE_MATCH = 0,
    FRE_CHAR,       /* match literal byte (respects ignore_case) */
    FRE_ANY,        /* '.' (any byte except '\n') */
    FRE_CLASS,      /* 256-bit bitmap cls[arg] */
    FRE_BOL,        /* '^' */
    FRE_EOL,        /* '$' */
    FRE_WORDB,      /* '\b' */
    FRE_JMP,        /* unconditional jump to target */
    FRE_SPLIT,      /* split to next (pc+1) and target */
};

typedef struct {
    uint8_t op;
    uint8_t arg;
    uint8_t target;
} FastReIns;

#define LAZY_DFA_MAX_STATES 252
#define LAZY_DFA_DEAD       0xFFU
#define LAZY_DFA_UNKNOWN    0xFEU

typedef struct {
    __uint128_t states[LAZY_DFA_MAX_STATES];
    uint8_t     trans[LAZY_DFA_MAX_STATES][256];
    uint8_t     accept[LAZY_DFA_MAX_STATES];
    uint8_t     nstates;
    uint8_t     start_state;
    uint8_t     prefix[16];
    uint8_t     prefix_len;
    bool        overflowed;
    uint8_t     flushes;
} LazyDfa;

/* AVX2 16-Pattern Fat Teddy multi-literal SIMD matcher (up to 16 literal branches in 1 SIMD pass!) */
typedef struct {
    bool     valid;
    bool     ignore_case;
    int      n_lits;
    uint8_t  lo_mask0[16]; /* byte 0 low-nibble -> 8-bit bucket mask */
    uint8_t  hi_mask0[16]; /* byte 0 high-nibble -> 8-bit bucket mask */
    uint8_t  lo_mask1[16]; /* byte 1 low-nibble -> 8-bit bucket mask */
    uint8_t  hi_mask1[16]; /* byte 1 high-nibble -> 8-bit bucket mask */
    uint16_t bucket_lits[8]; /* bitmask of pattern indices (0..15) assigned to bucket 0..7 */
    char     lits[MAX_LIT_BRANCHES][MAX_LIT_LEN];
    char     lits_lo[MAX_LIT_BRANCHES][MAX_LIT_LEN];
    size_t   lens[MAX_LIT_BRANCHES];
    size_t   min_len;
} TeddyMatcher;

typedef struct {
    bool      valid;
    bool      ignore_case;
    bool      anchored_bol;
    bool      dfa_eligible;
    uint8_t   nins;
    uint8_t   ncls;
    int8_t    dfa_slot;                /* 0..3 = TLS pool slot, -1 = heap */
    FastReIns ins[FAST_RE_MAX_INS];
    uint64_t  cls[FAST_RE_MAX_CLS][4]; /* 256-bit ASCII char class bitmaps */
    LazyDfa  *dfa;                     /* lazily determinized 252-state flush-on-overflow DFA */
} FastRegex;

typedef struct {
    char lits[MAX_LITS_PER_BRANCH][MAX_LIT_LEN];
    size_t lens[MAX_LITS_PER_BRANCH];
    int count;
    int best_idx; /* longest literal for AVX2 line anchoring */
} LitBranch;

typedef struct {
    bool is_literal;       /* pure literal: no regex needed at all */
    bool is_lit_alt;       /* pure literal alternation A|B|C (uses AVX2 Teddy!) */
    bool is_ident;         /* pure [A-Za-z_][A-Za-z0-9_]{2,} identifier */
    bool ignore_case;
    bool whole_word;
    bool compiled;
    bool has_gnfa;
    BlitzGlushkovNfa gnfa;
    regex_t re;
    FastRegex fre;
    TeddyMatcher teddy;
    /* Union of branches (top-level |); within each branch, AND of literals */
    LitBranch branches[MAX_LIT_BRANCHES];
    int num_branches;      /* 0 means cannot prune with trigrams (scan all files) */
    char raw_lit[512];
    size_t raw_lit_len;
    char raw_lit_lower[512];
} BlitzPattern;

/* AVX2 Teddy scan: returns pointer to earliest matching literal in [buf, buf+len), or NULL */
const uint8_t *blitz_teddy_find(const TeddyMatcher *tm, const uint8_t *buf, size_t len,
                                bool whole_word, size_t *match_len_out);

/* Compile pattern. If force_fixed is true, treats as pure literal (-F). */
bool blitz_pattern_compile(BlitzPattern *p, const char *pat, bool force_fixed,
                           bool ignore_case, bool whole_word);

void blitz_pattern_free(BlitzPattern *p);

/* Match a single line (no trailing \n). Returns match column >= 0, or -1. */
int blitz_pattern_match_line(const BlitzPattern *p, const char *line, size_t len,
                             int *match_len_out);

#endif /* BLITZ_REGEX_H */
