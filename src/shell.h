#ifndef BLITZ_SHELL_H
#define BLITZ_SHELL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SH_MEMO_SLOTS  32
#define SH_DELTA_SLOTS 64
#define SH_SNAP_MAX    32
#define SH_FUNC_MAX    64

typedef struct {
    char *name;
    char *body;
} ShFunc;

typedef struct {
    uint64_t key_hash;
    uint64_t gen;
    int      rc;
    char    *data;
    size_t   len;
} ShMemoSlot;

typedef struct {
    char    *path;
    uint64_t hash;
    char    *data;
    size_t   len;
} ShDeltaSlot;

typedef struct {
    int    id;
    char **paths;
    char **backups;
    size_t *lens;
    int    nfiles;
} ShSnapshot;

typedef struct {
    int      last_rc;
    bool     should_exit;
    int      exit_code;
    bool     compact_ext;  /* collapse noisy external command output */
    bool     in_compact_script; /* true inside top-level -C capture (enables skeleton-first reads) */
    bool     accel_unix;   /* transparently accelerate Unix commands in-memory */
    bool     memo_enabled; /* generation-keyed read-only pipeline memoization */
    bool     delta_mode;   /* automatic @delta deduplication on repeated cat reads */
    bool     safe_mode;    /* guardrails: block catastrophic ops, auto-snap, redact secrets */
    bool     errexit;      /* POSIX set -e */
    uint64_t mut_gen;      /* incremented on any mutating command */
    int      eval_depth;   /* nested eval depth (skip redundant stat/getcwd in loops) */
    uint64_t cached_gen;
    char     cached_cwd[1024];

    ShMemoSlot  memo[SH_MEMO_SLOTS];
    uint64_t    memo_hits;

    ShDeltaSlot delta[SH_DELTA_SLOTS];
    int         delta_count;

    ShSnapshot  snaps[SH_SNAP_MAX];
    int         snap_count;
    int         snap_next_id;

    int         py_pid;       /* persistent warm python3 worker pid (0 if not started) */
    int         py_in_fd;     /* pipe to worker stdin (-1 if closed) */
    int         py_out_fd;    /* pipe from worker stdout (-1 if closed) */

    int         node_pid;     /* persistent warm node worker pid (0 if not started) */
    int         node_in_fd;   /* pipe to node worker stdin (-1 if closed) */
    int         node_out_fd;  /* pipe from node worker stdout (-1 if closed) */

    ShFunc      funcs[SH_FUNC_MAX];
    int         func_count;
    char       *pos_args[10]; /* $1..$9 for active shell function */
    int         pos_argc;
} BlitzShell;

void blitz_shell_init(BlitzShell *sh);
void blitz_shell_destroy(BlitzShell *sh);
int  blitz_shell_eval(BlitzShell *sh, const char *script);
int  blitz_shell_eval_capture(BlitzShell *sh, const char *script,
                              char **out_data, size_t *out_len);
int  blitz_shell_run_stream(BlitzShell *sh, bool framed);

#endif
