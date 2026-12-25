#include "cmds.h"
#include <string.h>

int main(int argc, char **argv) {
    const char *prog = argv[0];
    const char *slash = strrchr(prog, '/');
    const char *base = slash ? slash + 1 : prog;

    /* Single-letter symlink dispatch (q, f, v, o, k, n, u, b, z) */
    if (base[0] != '\0' && base[1] == '\0') {
        return blitz_dispatch(base[0], argc, argv);
    }

    /* Invoked as `blitz <cmd> ...` */
    if (argc >= 2 && argv[1][0] != '\0' && argv[1][1] == '\0') {
        return blitz_dispatch(argv[1][0], argc - 1, argv + 1);
    }
    return blitz_dispatch(0, argc, argv);
}
