/*
 * blitz_abi.h — Breakthrough 1: Zero-Process Shared-Memory & In-Process C/Python/TS FFI ABI
 *
 * Exposes two sub-10-microsecond zero-fork agent transports:
 *   1. Direct in-process zero-copy FFI: `blitz_ffi_exec("q -c pushGate", out, cap)`
 *      Callable from Python ctypes, Bun FFI, Node N-API, Rust, Go, or C — 0 forks, 0 pipes, 0 JSON!
 *   2. Binary `/dev/shm` SPSC ring client: `blitz_abi_open` / `blitz_abi_call` / `blitz_abi_close`
 *      for cross-process sandboxed agents talking to `blitz --bus-serve <name>`.
 */
#ifndef BLITZ_ABI_H
#define BLITZ_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Direct in-process execution into caller-owned buffer.
 * Returns >= 0: number of bytes written to `out_buf` (always NUL-terminated if out_cap > 0).
 * Returns < 0: negative exit code (e.g. -1 for no match, -2 for usage error).
 * Note: if exit code == 0 and output is 0 bytes, returns 0. */
int blitz_ffi_exec(const char *cmd_line, char *out_buf, size_t out_cap, int *exit_code_out);
int blitz_ffi_sh(const char *script, char *out_buf, size_t out_cap, int *exit_code_out);

/* Cross-process `/dev/shm` lock-free binary ring handle */
typedef struct BlitzAbiConn BlitzAbiConn;
BlitzAbiConn *blitz_abi_open(const char *bus_name);
int           blitz_abi_call(BlitzAbiConn *c, const char *cmd_line, char *out_buf, size_t out_cap, int *exit_code_out);
void          blitz_abi_close(BlitzAbiConn *c);

#ifdef __cplusplus
}
#endif

#endif /* BLITZ_ABI_H */
