#ifndef BLITZ_CMDS_H
#define BLITZ_CMDS_H

/* Dispatch any of the 9 single-token commands: q, f, v, o, k, n, u, b, z.
 * argc/argv are standard C style (argv[0] is the command name).
 * Returns exit status (0 = ok/match, 1 = no match, 2 = error). */
int blitz_dispatch(char cmd, int argc, char **argv);

#endif /* BLITZ_CMDS_H */
