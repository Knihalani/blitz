#include "cmds.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Simple shell-like tokenizer for --repl and --mcp */
static int split_cmdline(char *line, char **argv, int max_argv) {
    int argc = 0;
    char *p = line;
    while (*p && argc < max_argv - 1) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            argv[argc++] = p;
            char *w = p;
            while (*p && *p != q) {
                if (*p == '\\' && q == '"' && p[1]) p++;
                *w++ = *p++;
            }
            if (*p == q) p++;
            *w = '\0';
        } else {
            argv[argc++] = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = '\0';
        }
    }
    argv[argc] = NULL;
    return argc;
}

/* Persistent zero-fork REPL (`blitz --repl`): ~3-10 us per command! */
static int run_repl(void) {
    char line[8192];
    char *argv[128];
    while (fgets(line, sizeof(line), stdin)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0) break;
        int argc = split_cmdline(line, argv, 128);
        if (argc > 0 && argv[0][0] && argv[0][1] == '\0') {
            blitz_dispatch(argv[0][0], argc, argv);
        }
        (void)write(1, "\x1e\n", 2);
    }
    return 0;
}

/* Write JSON-escaped string to stdout */
static void json_write_escaped(const char *s, size_t n) {
    putchar('"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') fputs("\\\"", stdout);
        else if (c == '\\') fputs("\\\\", stdout);
        else if (c == '\n') fputs("\\n", stdout);
        else if (c == '\r') fputs("\\r", stdout);
        else if (c == '\t') fputs("\\t", stdout);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

/* Extract JSON string field `"key":"value"` (minimal zero-dep parser) */
static bool json_extract_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (*p != '"') return false;
    p++;
    size_t w = 0;
    while (*p && *p != '"' && w + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[w++] = '\n';
            else if (*p == 't') out[w++] = '\t';
            else out[w++] = *p;
            p++;
        } else {
            out[w++] = *p++;
        }
    }
    out[w] = '\0';
    return true;
}

/* Extract JSON id token (integer or quoted string) */
static void json_extract_id(const char *json, char *out, size_t cap) {
    const char *p = strstr(json, "\"id\"");
    if (!p) { snprintf(out, cap, "null"); return; }
    p += 4;
    while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    size_t w = 0;
    if (*p == '"') {
        out[w++] = *p++;
        while (*p && *p != '"' && w + 2 < cap) out[w++] = *p++;
        if (*p == '"') out[w++] = *p;
    } else {
        while (*p && (isdigit((unsigned char)*p) || *p == '-') && w + 1 < cap) out[w++] = *p++;
    }
    out[w] = '\0';
    if (w == 0) snprintf(out, cap, "null");
}

/* Persistent JSON-RPC 2.0 MCP stdio server (`blitz --mcp`) */
static int run_mcp(void) {
    char line[32768];
    while (fgets(line, sizeof(line), stdin)) {
        char id[128], method[128];
        json_extract_id(line, id, sizeof(id));
        if (!json_extract_str(line, "method", method, sizeof(method))) continue;

        if (strcmp(method, "initialize") == 0) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":\"2024-11-05\","
                   "\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"blitz\",\"version\":\"4.0.0\"}}}\n", id);
            fflush(stdout);
        } else if (strcmp(method, "tools/list") == 0) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"tools\":[{\"name\":\"blitz\","
                   "\"description\":\"Run ultra-fast 1-token blitz command (q/f/v/o/k/n/u/b/z/w/g/j/t/e) in-process at microsecond latency.\","
                   "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"cmd\":{\"type\":\"string\"}},\"required\":[\"cmd\"]}}]}}\n", id);
            fflush(stdout);
        } else if (strcmp(method, "tools/call") == 0) {
            char cmd[8192];
            if (!json_extract_str(line, "cmd", cmd, sizeof(cmd))) {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"missing cmd\"}}\n", id);
                fflush(stdout);
                continue;
            }
            /* Capture stdout of blitz_dispatch via memfd/tmpfile */
            FILE *tmp = tmpfile();
            int saved_out = dup(1);
            if (tmp && saved_out >= 0) {
                fflush(stdout);
                dup2(fileno(tmp), 1);
                char *argv[128];
                int argc = split_cmdline(cmd, argv, 128);
                if (argc > 0 && argv[0][0] && argv[0][1] == '\0') {
                    blitz_dispatch(argv[0][0], argc, argv);
                }
                dup2(saved_out, 1);
                close(saved_out);
                long sz = ftell(tmp);
                if (sz < 0) sz = 0;
                char *buf = (char *)malloc((size_t)sz + 1);
                rewind(tmp);
                size_t got = buf ? fread(buf, 1, (size_t)sz, tmp) : 0;
                fclose(tmp);
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"content\":[{\"type\":\"text\",\"text\":", id);
                json_write_escaped(buf ? buf : "", got);
                fputs("}]}}\n", stdout);
                fflush(stdout);
                free(buf);
            }
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *prog = argv[0];
    const char *slash = strrchr(prog, '/');
    const char *base = slash ? slash + 1 : prog;

    /* Single-letter symlink dispatch (q, f, v, o, k, n, u, b, z, w, g, j, t, e) */
    if (base[0] != '\0' && base[1] == '\0') {
        return blitz_dispatch(base[0], argc, argv);
    }

    if (argc >= 2 && strcmp(argv[1], "--repl") == 0) return run_repl();
    if (argc >= 2 && strcmp(argv[1], "--mcp") == 0)  return run_mcp();

    /* Invoked as `blitz <cmd> ...` */
    if (argc >= 2 && argv[1][0] != '\0' && argv[1][1] == '\0') {
        return blitz_dispatch(argv[1][0], argc - 1, argv + 1);
    }
    return blitz_dispatch(0, argc, argv);
}
