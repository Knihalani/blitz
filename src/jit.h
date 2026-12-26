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

#endif /* BLITZ_JIT_H */
