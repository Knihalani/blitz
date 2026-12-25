#ifndef BLITZ_REGEX_H
#define BLITZ_REGEX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <regex.h>

#define MAX_LIT_BRANCHES 8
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

typedef struct {
    bool      valid;
    bool      ignore_case;
    bool      anchored_bol;
    uint8_t   nins;
    uint8_t   ncls;
    FastReIns ins[FAST_RE_MAX_INS];
    uint64_t  cls[FAST_RE_MAX_CLS][4]; /* 256-bit ASCII char class bitmaps */
} FastRegex;

typedef struct {
    char lits[MAX_LITS_PER_BRANCH][MAX_LIT_LEN];
    size_t lens[MAX_LITS_PER_BRANCH];
    int count;
    int best_idx; /* longest literal for AVX2 line anchoring */
} LitBranch;

typedef struct {
    bool is_literal;       /* pure literal: no regex needed at all */
    bool is_ident;         /* pure [A-Za-z_][A-Za-z0-9_]{2,} identifier */
    bool ignore_case;
    bool whole_word;
    bool compiled;
    regex_t re;
    FastRegex fre;
    /* Union of branches (top-level |); within each branch, AND of literals */
    LitBranch branches[MAX_LIT_BRANCHES];
    int num_branches;      /* 0 means cannot prune with trigrams (scan all files) */
    char raw_lit[512];
    size_t raw_lit_len;
    char raw_lit_lower[512];
} BlitzPattern;

/* Compile pattern. If force_fixed is true, treats as pure literal (-F). */
bool blitz_pattern_compile(BlitzPattern *p, const char *pat, bool force_fixed,
                           bool ignore_case, bool whole_word);

void blitz_pattern_free(BlitzPattern *p);

/* Match a single line (no trailing \n). Returns match column >= 0, or -1. */
int blitz_pattern_match_line(const BlitzPattern *p, const char *line, size_t len,
                             int *match_len_out);

#endif /* BLITZ_REGEX_H */
