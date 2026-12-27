#ifndef BLITZ_SHELL_H
#define BLITZ_SHELL_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int  last_rc;
    bool should_exit;
    int  exit_code;
    bool compact_ext; /* collapse noisy external command output (pip/npm/cargo/etc.) */
    bool accel_unix;  /* transparently accelerate grep/rg/find/cat/head/tail/wc/sort/uniq/ls */
} BlitzShell;

void blitz_shell_init(BlitzShell *sh);
int  blitz_shell_eval(BlitzShell *sh, const char *script);
int  blitz_shell_eval_capture(BlitzShell *sh, const char *script,
                              char **out_data, size_t *out_len);
int  blitz_shell_run_stream(BlitzShell *sh, bool framed);

#endif
