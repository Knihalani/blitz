#include "cmds.h"
#include "blitz.h"
#include "shell.h"
#include "shm_bus.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/socket.h>
#include <sys/un.h>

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

/* Breakthrough 8: Idle-Time Markov Query Speculator + L2 Prefetch Cache for `--mcp` */
typedef struct {
    uint64_t prev_hash;
    char     next_cmd[256];
} MarkovEdge;

static int run_mcp(void) {
    char line[32768];
    MarkovEdge markov[32];
    memset(markov, 0, sizeof(markov));
    uint64_t prev_cmd_hash = 0;
    char spec_cmd[256] = "";
    char *spec_data = NULL;
    size_t spec_len = 0;
    int spec_rc = 0;
    BlitzShell mcp_sh;
    blitz_shell_init(&mcp_sh);
    while (fgets(line, sizeof(line), stdin)) {
        char id[128], method[128];
        json_extract_id(line, id, sizeof(id));
        if (!json_extract_str(line, "method", method, sizeof(method))) continue;

        if (strncmp(method, "notifications/", 12) == 0) {
            continue; /* MCP notifications expect no response */
        } else if (strcmp(method, "ping") == 0) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
            fflush(stdout);
        } else if (strcmp(method, "initialize") == 0) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":\"2024-11-05\","
                   "\"capabilities\":{\"tools\":{},\"resources\":{}},\"serverInfo\":{\"name\":\"blitz\",\"version\":\"5.0.0\"}}}\n", id);
            fflush(stdout);
        } else if (strcmp(method, "tools/list") == 0) {
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"tools\":["
                   "{\"name\":\"blitz\","
                   "\"description\":\"Run ultra-fast 1-token blitz command (q/f/v/o/k/n/u/b/z/w/g/j/t/e) in-process at microsecond latency.\","
                   "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"cmd\":{\"type\":\"string\"}},\"required\":[\"cmd\"]}},"
                   "{\"name\":\"shell\","
                   "\"description\":\"Run a persistent stateful blitz shell command (pipes, redirects, &&/||, cd, export, and zero-fork acceleration for grep/rg/find/cat/head/tail/wc/sort/uniq/ls/git status).\","
                   "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"cmd\":{\"type\":\"string\"}},\"required\":[\"cmd\"]}}"
                   "]}}\n", id);
            fflush(stdout);
        } else if (strcmp(method, "resources/read") == 0) {
            char uri[1024];
            if (!json_extract_str(line, "uri", uri, sizeof(uri))) {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"missing uri\"}}\n", id);
                fflush(stdout);
                continue;
            }
            char cmd[1200];
            if (strncmp(uri, "blitz://sym/", 12) == 0) snprintf(cmd, sizeof(cmd), "v :%s", uri + 12);
            else if (strncmp(uri, "blitz://file/", 13) == 0) snprintf(cmd, sizeof(cmd), "v %s", uri + 13);
            else snprintf(cmd, sizeof(cmd), "v %s", uri);
            BlitzMemCapture cap = {0};
            g_blitz_capture = &cap;
            char *argv[64];
            int argc = split_cmdline(cmd, argv, 64);
            if (argc > 0) blitz_dispatch(argv[0][0], argc, argv);
            g_blitz_capture = NULL;
            printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"contents\":[{\"uri\":", id);
            json_write_escaped(uri, strlen(uri));
            fputs(",\"mimeType\":\"text/plain\",\"text\":", stdout);
            json_write_escaped(cap.data ? cap.data : "", cap.len);
            fputs("}]}}\n", stdout);
            fflush(stdout);
            free(cap.data);
        } else if (strcmp(method, "tools/call") == 0) {
            char cmd[8192];
            if (!json_extract_str(line, "cmd", cmd, sizeof(cmd))) {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"missing cmd\"}}\n", id);
                fflush(stdout);
                continue;
            }
            char cmd_copy[256];
            snprintf(cmd_copy, sizeof(cmd_copy), "%s", cmd);
            uint64_t chash = blitz_hash64(cmd_copy, strlen(cmd_copy));
            bool is_ro = (cmd[0] == 'q' || cmd[0] == 'f' || cmd[0] == 'v' || cmd[0] == 'o' || cmd[0] == 'k' || cmd[0] == 'g' || cmd[0] == 'w');

            if (is_ro && spec_data && strcmp(cmd, spec_cmd) == 0) {
                printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"isError\":%s,\"content\":[{\"type\":\"text\",\"text\":",
                       id, spec_rc != 0 ? "true" : "false");
                json_write_escaped(spec_data, spec_len);
                fputs("}]}}\n", stdout);
                fflush(stdout);
            } else {
                char tool_name[64] = "";
                json_extract_str(line, "name", tool_name, sizeof(tool_name));
                bool use_shell = (strcmp(tool_name, "shell") == 0) ||
                                 (strpbrk(cmd, "|&;<>") != NULL) ||
                                 !(cmd[0] && (cmd[1] == ' ' || cmd[1] == '\0'));
                if (use_shell) {
                    char *sdata = NULL;
                    size_t slen = 0;
                    mcp_sh.should_exit = false;
                    int rc = blitz_shell_eval_capture(&mcp_sh, cmd, &sdata, &slen);
                    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"isError\":%s,\"content\":[{\"type\":\"text\",\"text\":",
                           id, rc != 0 ? "true" : "false");
                    json_write_escaped(sdata ? sdata : "", slen);
                    fputs("}]}}\n", stdout);
                    fflush(stdout);
                    free(sdata);
                } else {
                    BlitzMemCapture cap = {0};
                    g_blitz_capture = &cap;
                    char *argv[128];
                    int argc = split_cmdline(cmd, argv, 128);
                    int rc = 2;
                    if (argc > 0 && argv[0][0] && argv[0][1] == '\0') {
                        rc = blitz_dispatch(argv[0][0], argc, argv);
                    }
                    g_blitz_capture = NULL;
                    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"isError\":%s,\"content\":[{\"type\":\"text\",\"text\":",
                           id, rc != 0 ? "true" : "false");
                    json_write_escaped(cap.data ? cap.data : "", cap.len);
                    fputs("}]}}\n", stdout);
                    fflush(stdout);
                    free(cap.data);
                }
            }

            if (prev_cmd_hash && is_ro) {
                uint32_t sl = (uint32_t)(prev_cmd_hash & 31U);
                markov[sl].prev_hash = prev_cmd_hash;
                snprintf(markov[sl].next_cmd, sizeof(markov[sl].next_cmd), "%s", cmd_copy);
            }
            if (!is_ro) { free(spec_data); spec_data = NULL; spec_cmd[0] = '\0'; }
            else {
                uint32_t nsl = (uint32_t)(chash & 31U);
                if (markov[nsl].prev_hash == chash && markov[nsl].next_cmd[0] && strcmp(markov[nsl].next_cmd, spec_cmd) != 0) {
                    char pcmd[256];
                    snprintf(pcmd, sizeof(pcmd), "%s", markov[nsl].next_cmd);
                    BlitzMemCapture scap = {0};
                    g_blitz_capture = &scap;
                    char *sargv[64];
                    int sargc = split_cmdline(pcmd, sargv, 64);
                    int src = 2;
                    if (sargc > 0 && sargv[0][0] && sargv[0][1] == '\0') src = blitz_dispatch(sargv[0][0], sargc, sargv);
                    g_blitz_capture = NULL;
                    free(spec_data);
                    spec_data = scap.data; spec_len = scap.len; spec_rc = src;
                    snprintf(spec_cmd, sizeof(spec_cmd), "%s", markov[nsl].next_cmd);
                }
            }
            prev_cmd_hash = chash;
        }
    }
    free(spec_data);
    blitz_shell_destroy(&mcp_sh);
    return 0;
}

/* Persistent stateful Unix-socket shell server (`blitz --sh-serve <sock>`) */
static int run_sh_serve(const char *sock_path, bool compact, bool delta, bool safe) {
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    unlink(sock_path);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 32) != 0) {
        close(srv);
        return 1;
    }
    BlitzShell sh;
    blitz_shell_init(&sh);
    if (compact) sh.compact_ext = true;
    if (delta)   sh.delta_mode = true;
    if (safe)    sh.safe_mode = true;
    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) continue;
        char req[32768];
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n > 0) {
            req[n] = '\0';
            while (n > 0 && (req[n - 1] == '\n' || req[n - 1] == '\r')) req[--n] = '\0';
            if (strcmp(req, "__QUIT__") == 0) { close(cfd); break; }
            char *sdata = NULL;
            size_t slen = 0;
            sh.should_exit = false;
            int rc = blitz_shell_eval_capture(&sh, req, &sdata, &slen);
            uint32_t hdr[2] = { (uint32_t)rc, (uint32_t)slen };
            (void)write(cfd, hdr, sizeof(hdr));
            size_t off = 0;
            while (off < slen) {
                ssize_t w = write(cfd, sdata + off, slen - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
            free(sdata);
        }
        close(cfd);
    }
    blitz_shell_destroy(&sh);
    close(srv);
    unlink(sock_path);
    return 0;
}

static int run_sh_call(const char *sock_path, const char *script) {
    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (cfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(cfd);
        return 1;
    }
    size_t sl = strlen(script);
    (void)write(cfd, script, sl);
    (void)write(cfd, "\n", 1);
    uint32_t hdr[2] = {1, 0};
    if (read(cfd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr)) {
        char buf[16384];
        ssize_t r;
        while ((r = read(cfd, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)r);
    }
    close(cfd);
    return (int)hdr[0];
}

/* Persistent Unix-socket server (`blitz --serve /tmp/blitz.sock`) for <0.5ms cross-shell dispatch! */
static int run_serve(const char *sock_path) {
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    unlink(sock_path);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 32) != 0) {
        close(srv);
        return 1;
    }
    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) continue;
        char req[16384];
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n > 0) {
            req[n] = '\0';
            while (n > 0 && (req[n - 1] == '\n' || req[n - 1] == '\r')) req[--n] = '\0';
            if (strcmp(req, "__QUIT__") == 0) { close(cfd); break; }
            BlitzMemCapture cap = {0};
            g_blitz_capture = &cap;
            char *argv[128];
            int argc = split_cmdline(req, argv, 128);
            int rc = 2;
            if (argc > 0 && argv[0][0] && argv[0][1] == '\0') {
                rc = blitz_dispatch(argv[0][0], argc, argv);
            }
            g_blitz_capture = NULL;
            uint32_t hdr[2] = { (uint32_t)rc, (uint32_t)cap.len };
            (void)write(cfd, hdr, sizeof(hdr));
            size_t off = 0;
            while (off < cap.len) {
                ssize_t w = write(cfd, cap.data + off, cap.len - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
            free(cap.data);
        }
        close(cfd);
    }
    close(srv);
    unlink(sock_path);
    return 0;
}

static int run_connect(const char *sock_path, int argc, char **argv) {
    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (cfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(cfd);
        return 1;
    }
    char req[16384];
    size_t pos = 0;
    for (int i = 0; i < argc && pos + 8 < sizeof(req); i++) {
        if (i > 0) req[pos++] = ' ';
        bool q = (strchr(argv[i], ' ') != NULL);
        if (q) req[pos++] = '"';
        size_t l = strlen(argv[i]);
        if (pos + l + 4 < sizeof(req)) { memcpy(req + pos, argv[i], l); pos += l; }
        if (q) req[pos++] = '"';
    }
    req[pos++] = '\n';
    (void)write(cfd, req, pos);
    uint32_t hdr[2] = {1, 0};
    if (read(cfd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr)) {
        char buf[8192];
        ssize_t r;
        while ((r = read(cfd, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)r);
    }
    close(cfd);
    return (int)hdr[0];
}

/* Frontier 4: Lock-free /dev/shm SPSC futex bus server & client */
static int run_bus_serve(const char *name) {
    BlitzShmBus *bus = blitz_bus_open(name, true);
    if (!bus) return 1;
    uint32_t seen = 0;
    for (;;) {
        while (__atomic_load_n(&bus->req_seq, __ATOMIC_ACQUIRE) == seen) {
            bus_futex_wait(&bus->req_seq, seen);
        }
        seen = __atomic_load_n(&bus->req_seq, __ATOMIC_ACQUIRE);
        uint32_t rlen = bus->req_len;
        if (rlen >= BLITZ_BUS_REQ_CAP) rlen = BLITZ_BUS_REQ_CAP - 1;
        bus->req_buf[rlen] = '\0';
        if (strcmp(bus->req_buf, "__QUIT__") == 0) {
            bus->resp_rc = 0; bus->resp_len = 0;
            __atomic_store_n(&bus->resp_seq, seen, __ATOMIC_RELEASE);
            bus_futex_wake(&bus->resp_seq);
            break;
        }
        char *argv[64];
        int argc = split_cmdline(bus->req_buf, argv, 64);
        BlitzMemCapture cap = {0};
        cap.limit = BLITZ_BUS_RESP_CAP - 1;
        int rc = 0;
        if (argc > 0 && argv[0][0]) {
            g_blitz_capture = &cap;
            rc = blitz_dispatch(argv[0][0], argc, argv);
            g_blitz_capture = NULL;
        }
        uint32_t out_n = (uint32_t)(cap.len < BLITZ_BUS_RESP_CAP ? cap.len : BLITZ_BUS_RESP_CAP);
        if (out_n > 0 && cap.data) memcpy(bus->resp_buf, cap.data, out_n);
        bus->resp_rc = rc;
        bus->resp_len = out_n;
        free(cap.data);
        __atomic_store_n(&bus->resp_seq, seen, __ATOMIC_RELEASE);
        bus_futex_wake(&bus->resp_seq);
    }
    blitz_bus_close(bus);
    char path[256];
    snprintf(path, sizeof(path), "/dev/shm/blitz-bus-%u-%s.shm", getuid(), name);
    unlink(path);
    return 0;
}

static int run_bus_call(const char *name, int argc, char **argv) {
    BlitzShmBus *bus = blitz_bus_open(name, false);
    if (!bus) return 1;
    size_t pos = 0;
    for (int i = 0; i < argc && pos + 8 < BLITZ_BUS_REQ_CAP; i++) {
        if (i > 0) bus->req_buf[pos++] = ' ';
        bool q = (strchr(argv[i], ' ') != NULL);
        if (q) bus->req_buf[pos++] = '"';
        size_t l = strlen(argv[i]);
        if (pos + l + 4 < BLITZ_BUS_REQ_CAP) { memcpy(bus->req_buf + pos, argv[i], l); pos += l; }
        if (q) bus->req_buf[pos++] = '"';
    }
    bus->req_buf[pos] = '\0';
    bus->req_len = (uint32_t)pos;
    uint32_t next = __atomic_load_n(&bus->req_seq, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&bus->req_seq, next, __ATOMIC_RELEASE);
    bus_futex_wake(&bus->req_seq);
    while (__atomic_load_n(&bus->resp_seq, __ATOMIC_ACQUIRE) != next) {
        bus_futex_wait(&bus->resp_seq, next - 1);
    }
    if (bus->resp_len > 0) (void)write(1, bus->resp_buf, bus->resp_len);
    int rc = bus->resp_rc;
    blitz_bus_close(bus);
    return rc;
}

static bool append_idempotent(const char *path, const char *marker, const char *block) {
    FILE *fp = fopen(path, "r");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        if (sz > 0 && sz < 1024 * 1024) {
            rewind(fp);
            char *buf = (char *)malloc((size_t)sz + 1);
            if (buf) {
                size_t r = fread(buf, 1, (size_t)sz, fp);
                buf[r] = '\0';
                bool has = (strstr(buf, marker) != NULL);
                free(buf);
                if (has) { fclose(fp); return false; }
            }
        }
        fclose(fp);
    }
    fp = fopen(path, "a");
    if (!fp) return false;
    fputs(block, fp);
    fclose(fp);
    return true;
}

static int run_init(int argc, char **argv) {
    bool do_all = (argc <= 2);
    bool do_shell = do_all, do_claude = do_all, do_codex = do_all, do_cursor = do_all, do_mcp = do_all;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0)    do_shell = do_claude = do_codex = do_cursor = do_mcp = true;
        else if (strcmp(argv[i], "--shell") == 0)  do_shell = true;
        else if (strcmp(argv[i], "--claude") == 0) do_claude = true;
        else if (strcmp(argv[i], "--codex") == 0)  do_codex = true;
        else if (strcmp(argv[i], "--cursor") == 0) do_cursor = true;
        else if (strcmp(argv[i], "--mcp") == 0)    do_mcp = true;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            puts("usage: blitz init [--all|--shell|--claude|--codex|--cursor|--mcp]\n"
                 "  Auto-configures zero-fork shell builtins, CLAUDE.md, AGENTS.md, .cursorrules, and .mcp.json.");
            return 0;
        }
    }

    const char *home = getenv("HOME");
    if (!home) home = "/root";

    static const char *AGENT_BLOCK =
        "\n<!-- blitz:start -->\n"
        "## Blitz Fast Agent Tools (1-token, zero-fork, token-compressed)\n"
        "Prefer Blitz 1-token commands over grep/find/cat/git-status:\n"
        "- `w [-d] [-m N]` : PageRank repo map (`-d`: 1-call workspace diag: perms/CRLF/shebang)\n"
        "- `q [-iwflcK] [-R] [-T tok] PAT [dir]` : indexed search (`-R` BM25F NL, `-K` secret/entropy scan)\n"
        "- `f [-d N] [pat] [dir]` : fast files (smart dir auto-detect, auto-capped flat dirs)\n"
        "- `v [-s|-c|-D] file[:L1-L2|:Sym]` : view range/symbol (`-s` skeleton, `-c` compact, `-D` @seen)\n"
        "- `o [path]` / `k SYM` / `g [-i] SYM|FILE` : outline, defs+refs, call graph & reverse imports\n"
        "- `n T1,T2,... [PATH|FILE...]` : multi-term counts (indexed OR direct log files)\n"
        "- `j [-t key|-s c1,c2] FILE` : JSON/JSONL/CSV/TSV schema, value tally (`-t`), TOON table (`-s`)\n"
        "- `e -s|-a [-c] [-t CMD] OLD NEW FILE` : atomic edit (`-c` syntax guard, `-t` verify cmd)\n"
        "- `t CMD...` / `u [-L|-p]` / `b [-e] C1 :: C2` : compact test runner, native git status, batching\n"
        "<!-- blitz:end -->\n";

    if (do_shell) {
        char bashrc[512];
        snprintf(bashrc, sizeof(bashrc), "%s/.bashrc", home);
        char sh_block[512];
        snprintf(sh_block, sizeof(sh_block),
                 "\n# blitz:start\n"
                 "export PATH=\"$HOME/.local/bin:$PATH\"\n"
                 "[ -f \"$HOME/.local/lib/blitz/env.sh\" ] && export BASH_ENV=\"$HOME/.local/lib/blitz/env.sh\" && source \"$HOME/.local/lib/blitz/env.sh\"\n"
                 "# blitz:end\n");
        bool added = append_idempotent(bashrc, "# blitz:start", sh_block);
        printf("  [shell]  %s (%s)\n", bashrc, added ? "configured" : "already configured");
    }
    if (do_claude) {
        bool added = append_idempotent("CLAUDE.md", "<!-- blitz:start -->", AGENT_BLOCK);
        printf("  [claude] CLAUDE.md (%s)\n", added ? "configured" : "already configured");
    }
    if (do_codex) {
        bool added = append_idempotent("AGENTS.md", "<!-- blitz:start -->", AGENT_BLOCK);
        printf("  [codex]  AGENTS.md (%s)\n", added ? "configured" : "already configured");
    }
    if (do_cursor) {
        bool added = append_idempotent(".cursorrules", "<!-- blitz:start -->", AGENT_BLOCK);
        printf("  [cursor] .cursorrules (%s)\n", added ? "configured" : "already configured");
    }
    if (do_mcp) {
        FILE *fp = fopen(".mcp.json", "r");
        if (fp) {
            fclose(fp);
            printf("  [mcp]    .mcp.json (exists — add {\"blitz\":{\"command\":\"blitz\",\"args\":[\"--mcp\"]}})\n");
        } else {
            fp = fopen(".mcp.json", "w");
            if (fp) {
                fputs("{\n  \"mcpServers\": {\n    \"blitz\": {\n      \"command\": \"blitz\",\n      \"args\": [\"--mcp\"]\n    }\n  }\n}\n", fp);
                fclose(fp);
                printf("  [mcp]    .mcp.json (created)\n");
            }
        }
    }
    puts("Blitz ready. Run `source ~/.bashrc` (or set BASH_ENV=~/.local/lib/blitz/env.sh) for zero-fork builtins.");
    return 0;
}

/* Frontier 9: Multi-Repo Federated Execution (`blitz --federate dir1,dir2,... <cmd...>`) */
static int run_federate(const char *dirs_csv, int argc, char **argv) {
    if (argc <= 0) return 2;
    char orig_cwd[PATH_MAX];
    if (!getcwd(orig_cwd, sizeof(orig_cwd))) orig_cwd[0] = '\0';
    char *copy = strdup(dirs_csv);
    int any_ok = 0;
    for (char *p = copy; p && *p; ) {
        char *c = strchr(p, ',');
        if (c) *c = '\0';
        if (*p && chdir(p) == 0) {
            BlitzMemCapture cap = {0};
            g_blitz_capture = &cap;
            int rc = blitz_dispatch(argv[0][0], argc, argv);
            g_blitz_capture = NULL;
            if (cap.len > 0 && cap.data) {
                printf("== %s ==\n", p);
                fwrite(cap.data, 1, cap.len, stdout);
                fflush(stdout);
            }
            free(cap.data);
            if (rc == 0) any_ok = 1;
        }
        p = c ? c + 1 : NULL;
    }
    if (orig_cwd[0]) (void)chdir(orig_cwd);
    free(copy);
    return any_ok ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *prog = argv[0];
    const char *slash = strrchr(prog, '/');
    const char *base = slash ? slash + 1 : prog;

    /* Single-letter symlink dispatch (q, f, v, o, k, n, u, b, z, w, g, j, t, e) */
    if (base[0] != '\0' && base[1] == '\0') {
        return blitz_dispatch(base[0], argc, argv);
    }

    if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("blitz 1.8.0\n");
        return 0;
    }

    /* Invoked as `blitz-sh` (drop-in POSIX-practical agent shell) */
    if (strcmp(base, "blitz-sh") == 0) {
        BlitzShell sh;
        blitz_shell_init(&sh);
        bool framed = false;
        bool want_eval = false;
        int ai = 1;
        while (ai < argc && argv[ai][0] == '-') {
            if (strcmp(argv[ai], "-c") == 0) { want_eval = true; ai++; break; }
            else if (strcmp(argv[ai], "-C") == 0) { sh.compact_ext = true; want_eval = true; ai++; }
            else if (strcmp(argv[ai], "-D") == 0) { sh.delta_mode = true; want_eval = true; ai++; }
            else if (strcmp(argv[ai], "-S") == 0) { sh.safe_mode = true; want_eval = true; ai++; }
            else if (strcmp(argv[ai], "--framed") == 0) { framed = true; ai++; }
            else if (strcmp(argv[ai], "--delta") == 0) { sh.delta_mode = true; ai++; }
            else if (strcmp(argv[ai], "--safe") == 0) { sh.safe_mode = true; ai++; }
            else if (strcmp(argv[ai], "--compact") == 0) { sh.compact_ext = true; ai++; }
            else if (strcmp(argv[ai], "--") == 0) { ai++; break; }
            else break;
        }
        if (want_eval && ai < argc) {
            int rc = blitz_shell_eval(&sh, argv[ai]);
            blitz_shell_destroy(&sh);
            return rc;
        }
        if (!want_eval && ai < argc && argv[ai][0] != '-') {
            FILE *fp = fopen(argv[ai], "rb");
            if (!fp) { perror(argv[ai]); blitz_shell_destroy(&sh); return 127; }
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            rewind(fp);
            char *buf = (char *)malloc((size_t)(sz > 0 ? sz : 0) + 1);
            if (!buf) { fclose(fp); blitz_shell_destroy(&sh); return 1; }
            size_t r = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
            buf[r] = '\0';
            fclose(fp);
            int rc = blitz_shell_eval(&sh, buf);
            free(buf);
            blitz_shell_destroy(&sh);
            return rc;
        }
        int rc = blitz_shell_run_stream(&sh, framed);
        blitz_shell_destroy(&sh);
        return rc;
    }

    if (argc >= 3 && (strcmp(argv[1], "-c") == 0 || strcmp(argv[1], "-C") == 0 ||
                      strcmp(argv[1], "-D") == 0 || strcmp(argv[1], "-S") == 0)) {
        BlitzShell sh;
        blitz_shell_init(&sh);
        int ai = 1;
        while (ai < argc && argv[ai][0] == '-') {
            if (strcmp(argv[ai], "-c") == 0) { ai++; break; }
            else if (strcmp(argv[ai], "-C") == 0) { sh.compact_ext = true; ai++; }
            else if (strcmp(argv[ai], "-D") == 0) { sh.delta_mode = true; ai++; }
            else if (strcmp(argv[ai], "-S") == 0) { sh.safe_mode = true; ai++; }
            else break;
        }
        int rc = (ai < argc) ? blitz_shell_eval(&sh, argv[ai]) : 0;
        blitz_shell_destroy(&sh);
        return rc;
    }
    if (argc >= 2 && strcmp(argv[1], "--sh") == 0) {
        BlitzShell sh;
        blitz_shell_init(&sh);
        bool framed = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--framed") == 0) framed = true;
            else if (strcmp(argv[i], "--compact") == 0) sh.compact_ext = true;
            else if (strcmp(argv[i], "--delta") == 0) sh.delta_mode = true;
            else if (strcmp(argv[i], "--safe") == 0) sh.safe_mode = true;
        }
        int rc = blitz_shell_run_stream(&sh, framed);
        blitz_shell_destroy(&sh);
        return rc;
    }
    if (argc >= 3 && strcmp(argv[1], "--sh-serve") == 0) {
        bool compact = false, delta = false, safe = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--compact") == 0) compact = true;
            else if (strcmp(argv[i], "--delta") == 0) delta = true;
            else if (strcmp(argv[i], "--safe") == 0) safe = true;
        }
        return run_sh_serve(argv[2], compact, delta, safe);
    }
    if (argc >= 4 && strcmp(argv[1], "--sh-call") == 0) {
        return run_sh_call(argv[2], argv[3]);
    }

    if (argc >= 2 && strcmp(argv[1], "init") == 0)   return run_init(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--repl") == 0) return run_repl();
    if (argc >= 2 && strcmp(argv[1], "--mcp") == 0)  return run_mcp();
    if (argc >= 3 && strcmp(argv[1], "--serve") == 0) return run_serve(argv[2]);
    if (argc >= 4 && strcmp(argv[1], "--connect") == 0) return run_connect(argv[2], argc - 3, argv + 3);
    if (argc >= 3 && strcmp(argv[1], "--bus-serve") == 0) return run_bus_serve(argv[2]);
    if (argc >= 4 && strcmp(argv[1], "--bus-call") == 0) return run_bus_call(argv[2], argc - 3, argv + 3);
    if (argc >= 4 && strcmp(argv[1], "--federate") == 0) return run_federate(argv[2], argc - 3, argv + 3);

    /* Invoked as `blitz <cmd> ...` */
    if (argc >= 2 && argv[1][0] != '\0' && argv[1][1] == '\0') {
        return blitz_dispatch(argv[1][0], argc - 1, argv + 1);
    }
    return blitz_dispatch(0, argc, argv);
}
