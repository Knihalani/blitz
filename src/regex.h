#ifndef BLITZ_REGEX_H
#define BLITZ_REGEX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <regex.h>

#define MAX_LIT_BRANCHES 8
#define MAX_LITS_PER_BRANCH 8
#define MAX_LIT_LEN 128

typedef struct {
    char lits[MAX_LITS_PER_BRANCH][MAX_LIT_LEN];
    size_t lens[MAX_LITS_PER_BRANCH];
    int count;
    int best_idx; /* longest literal for AVX2 line anchoring */
} LitBranch;

typedef struct {
    bool is_literal;       /* pure literal: no regex needed at all */
    bool ignore_case;
    bool whole_word;
    bool compiled;
    regex_t re;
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

/* Check if a single line [line, line+len) matches pattern; returns match col or -1. */
int blitz_pattern_match_line(const BlitzPattern *p, const char *line, size_t len,
                             int *match_len_out);

#endif /* BLITZ_REGEX_H */
