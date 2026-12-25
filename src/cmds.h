#ifndef BLITZ_CMDS_H
#define BLITZ_CMDS_H

/* Dispatch any of the 14 single-token commands:
 *   q, f, v, o, k, n, u, b, z, w, g, j, t, e
 * Returns shell exit code (0 = ok/found, 1 = no match, 2 = error). */
int blitz_dispatch(char cmd, int argc, char **argv);

int cmd_w(int argc, char **argv);
int cmd_g(int argc, char **argv);
int cmd_j(int argc, char **argv);
int cmd_t(int argc, char **argv);
int cmd_e(int argc, char **argv);
int cmd_q_bm25f(const char *query, const char *dir_prefix, int max_files, int token_budget);

#endif /* BLITZ_CMDS_H */
