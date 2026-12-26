#include "cmds.h"
#include <stdlib.h>

/* GNU Bash 5.x loadable builtin ABI (zero fork, zero exec, in-process execution!) */
typedef struct word_desc {
    char *word;
    int flags;
} WORD_DESC;

typedef struct word_list {
    struct word_list *next;
    WORD_DESC *word;
} WORD_LIST;

typedef int sh_builtin_func_t(WORD_LIST *);

struct builtin {
    char *name;
    sh_builtin_func_t *function;
    int flags;
    char * const *long_doc;
    const char *short_doc;
    char *handle;
};

#define BUILTIN_ENABLED 0x01

static int run_builtin(char cmd, const char *name, WORD_LIST *list) {
    char *stack_argv[64];
    int argc = 1;
    stack_argv[0] = (char *)name;

    int extra = 0;
    for (WORD_LIST *l = list; l; l = l->next) extra++;

    char **argv = stack_argv;
    if (extra + 1 >= 64) {
        argv = (char **)malloc((size_t)(extra + 2) * sizeof(char *));
        if (!argv) return 2;
        argv[0] = (char *)name;
    }

    for (WORD_LIST *l = list; l; l = l->next) {
        argv[argc++] = l->word->word;
    }
    argv[argc] = NULL;

    int rc = blitz_dispatch(cmd, argc, argv);
    if (argv != stack_argv) free(argv);
    return rc;
}

#define DEFINE_BLITZ_BUILTIN(C, SHORT_DOC) \
    static int C##_builtin(WORD_LIST *list) { return run_builtin(#C[0], #C, list); } \
    static char *C##_doc[] = { SHORT_DOC, (char *)0 }; \
    __attribute__((visibility("default"))) \
    struct builtin C##_struct = { #C, C##_builtin, BUILTIN_ENABLED, C##_doc, SHORT_DOC, (char *)0 };

DEFINE_BLITZ_BUILTIN(q, "q [-iwFclS] [-C N] [-m N] [-T TOK] [-g GLOB] [-W N] [--raw] PATTERN [PATH]")
DEFINE_BLITZ_BUILTIN(f, "f [-c1s] [-e EXT] [-m N] [PATTERN] [DIR]")
DEFINE_BLITZ_BUILTIN(v, "v [-sdn] [-p N] [-W N] FILE[:RANGES]...")
DEFINE_BLITZ_BUILTIN(o, "o [-tc] [-m TERM] [-k KIND] [PATH]")
DEFINE_BLITZ_BUILTIN(k, "k [-b] [-r0|-rN] [-d0] SYMBOL [PATH]")
DEFINE_BLITZ_BUILTIN(n, "n [-ic] TERM1,TERM2,... [PATH]")
DEFINE_BLITZ_BUILTIN(u, "u [-L|-p]")
DEFINE_BLITZ_BUILTIN(b, "b CMD1 ARGS :: CMD2 ARGS ...")
DEFINE_BLITZ_BUILTIN(z, "z [-r|-s|-k|-p|-b [PAT]]")
DEFINE_BLITZ_BUILTIN(w, "w [-a] [-m N] [-s N] [-T TOK] [DIR]")
DEFINE_BLITZ_BUILTIN(g, "g [-i] [-m N] SYMBOL|FILE")
DEFINE_BLITZ_BUILTIN(j, "j [-d DEPTH] FILE.json [DOT.PATH]")
DEFINE_BLITZ_BUILTIN(t, "t TEST_OR_BUILD_CMD...")
DEFINE_BLITZ_BUILTIN(e, "e -s|-a OLD NEW FILE")
