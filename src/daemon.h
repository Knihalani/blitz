#ifndef BLITZ_DAEMON_H
#define BLITZ_DAEMON_H

#include <stdint.h>
#include <stdbool.h>

/* Spawn detached background inotify daemon for repo root.
 * Waits briefly (up to 100ms) for the Unix socket to come up. */
void blitz_spawn_daemon(const char *root, uint64_t root_hash);

/* Stop running daemon for repo root (if any). Returns true if stopped. */
bool blitz_stop_daemon(uint64_t root_hash);

/* Check if daemon is alive for repo root */
bool blitz_daemon_alive(uint64_t root_hash);

/* Entry point when running as daemon process */
int blitz_run_daemon(const char *root, uint64_t root_hash);

#endif /* BLITZ_DAEMON_H */
