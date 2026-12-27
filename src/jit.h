#ifndef BLITZ_JIT_H
#define BLITZ_JIT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "regex.h"

/* Zero-dependency native x86_64 machine-code JIT for LazyDfa.
 * Returns:  1 = matched, 0 = dead/no-match, -1 = hit LAZY_DFA_UNKNOWN (caller materializes state). */
typedef int (*BlitzJitDfaFn)(const uint8_t *line, size_t len,
                             const uint8_t *trans, const uint8_t *accept);

typedef struct {
    void          *mem;
    size_t         size;
    BlitzJitDfaFn  fn;
    uint8_t        start_state;
} BlitzJitCode;

/* Compile a LazyDfa hot loop into executable x86_64 machine code (mmap RW -> mprotect RX).
 * Safe no-op (returns false) on non-x86_64 or if W^X mmap is disallowed. */
bool blitz_jit_compile_dfa(BlitzJitCode *out, uint8_t start_state);

void blitz_jit_free(BlitzJitCode *jc);

/* Global shared JIT DFA runner (compiled once per process, zero per-query mmap overhead!) */
BlitzJitDfaFn blitz_jit_get_dfa_runner(uint8_t start_state);

/* Breakthrough 4: Native x86_64 SSE2 JIT for `j -w` numeric filter predicates
 * op: 0:>, 1:>=, 2:<, 3:<=, 4:==, 5:!= */
typedef int (*BlitzJitNumPredFn)(double val);
typedef struct {
    void             *mem;
    size_t            size;
    BlitzJitNumPredFn fn;
} BlitzJitNumPred;
bool blitz_jit_compile_num_pred(BlitzJitNumPred *out, int op, double threshold);
void blitz_jit_free_num_pred(BlitzJitNumPred *jp);

/* Compound 2-clause native x86_64 SSE2 JIT: (v0 op0 t0) [&& / ||] (v1 op1 t1)
 * comb: 0 = AND (&&), 1 = OR (||) */
typedef int (*BlitzJitNumPred2Fn)(double v0, double v1);
typedef struct {
    void              *mem;
    size_t             size;
    BlitzJitNumPred2Fn fn;
} BlitzJitNumPred2;
bool blitz_jit_compile_num_pred2(BlitzJitNumPred2 *out, int op0, double t0, int comb, int op1, double t1);
void blitz_jit_free_num_pred2(BlitzJitNumPred2 *jp);

#endif /* BLITZ_JIT_H */
