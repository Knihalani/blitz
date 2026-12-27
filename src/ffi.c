#include "blitz_abi.h"
#include "blitz.h"
#include "cmds.h"
#include "shell.h"
#include "shm_bus.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static int ffi_tokenize(char *buf, char **argv, int max_args) {
    int argc = 0;
    char *p = buf;
    while (*p && argc < max_args) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char q = 0;
        if (*p == '\'' || *p == '"') { q = *p++; }
        argv[argc++] = p;
        char *w = p;
        while (*p) {
            if (q) {
                if (*p == q) { p++; break; }
                *w++ = *p++;
            } else {
                if (isspace((unsigned char)*p)) { p++; break; }
                *w++ = *p++;
            }
        }
        *w = '\0';
    }
    return argc;
}

__attribute__((visibility("default")))
int blitz_ffi_exec(const char *cmd_line, char *out_buf, size_t out_cap, int *exit_code_out) {
    if (!cmd_line || !cmd_line[0]) {
        if (exit_code_out) *exit_code_out = 2;
        return -2;
    }
    char local[4096];
    size_t clen = strlen(cmd_line);
    if (clen >= sizeof(local)) clen = sizeof(local) - 1;
    memcpy(local, cmd_line, clen);
    local[clen] = '\0';

    char *argv[128];
    int argc = ffi_tokenize(local, argv, 128);
    if (argc == 0 || !argv[0][0]) {
        if (exit_code_out) *exit_code_out = 2;
        return -2;
    }

    BlitzMemCapture cap = {0};
    BlitzMemCapture *prev = g_blitz_capture;
    g_blitz_capture = &cap;
    int rc = blitz_dispatch(argv[0][0], argc, argv);
    g_blitz_capture = prev;

    if (exit_code_out) *exit_code_out = rc;
    size_t copied = 0;
    if (out_buf && out_cap > 0) {
        copied = cap.len < (out_cap - 1) ? cap.len : (out_cap - 1);
        if (copied > 0 && cap.data) memcpy(out_buf, cap.data, copied);
        out_buf[copied] = '\0';
    }
    free(cap.data);
    return (int)copied;
}

__attribute__((visibility("default")))
int blitz_ffi_sh(const char *script, char *out_buf, size_t out_cap, int *exit_code_out) {
    if (!script || !script[0]) {
        if (exit_code_out) *exit_code_out = 0;
        if (out_buf && out_cap > 0) out_buf[0] = '\0';
        return 0;
    }
    static _Thread_local BlitzShell tls_sh;
    static _Thread_local bool tls_sh_init = false;
    if (!tls_sh_init) { blitz_shell_init(&tls_sh); tls_sh_init = true; }
    tls_sh.should_exit = false;

    char *data = NULL;
    size_t len = 0;
    int rc = blitz_shell_eval_capture(&tls_sh, script, &data, &len);
    if (exit_code_out) *exit_code_out = rc;
    size_t copied = 0;
    if (out_buf && out_cap > 0) {
        copied = len < (out_cap - 1) ? len : (out_cap - 1);
        if (copied > 0 && data) memcpy(out_buf, data, copied);
        out_buf[copied] = '\0';
    }
    free(data);
    return (int)copied;
}

struct BlitzAbiConn {
    BlitzShmBus *bus;
};

__attribute__((visibility("default")))
BlitzAbiConn *blitz_abi_open(const char *bus_name) {
    if (!bus_name || !bus_name[0]) return NULL;
    BlitzShmBus *b = blitz_bus_open(bus_name, false);
    if (!b) return NULL;
    BlitzAbiConn *c = (BlitzAbiConn *)malloc(sizeof(BlitzAbiConn));
    if (!c) { munmap(b, sizeof(BlitzShmBus)); return NULL; }
    c->bus = b;
    return c;
}

__attribute__((visibility("default")))
int blitz_abi_call(BlitzAbiConn *c, const char *cmd_line, char *out_buf, size_t out_cap, int *exit_code_out) {
    if (!c || !c->bus || !cmd_line) return -2;
    BlitzShmBus *bus = c->bus;
    size_t cl = strlen(cmd_line);
    if (cl >= BLITZ_BUS_REQ_CAP) cl = BLITZ_BUS_REQ_CAP - 1;
    memcpy(bus->req_buf, cmd_line, cl);
    bus->req_buf[cl] = '\0';
    bus->req_len = (uint32_t)cl;
    uint32_t seq = __atomic_load_n(&bus->req_seq, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&bus->req_seq, seq, __ATOMIC_RELEASE);
    bus_futex_wake(&bus->req_seq);
    while (__atomic_load_n(&bus->resp_seq, __ATOMIC_ACQUIRE) < seq) {
        bus_futex_wait(&bus->resp_seq, seq - 1);
    }
    if (exit_code_out) *exit_code_out = bus->resp_rc;
    size_t copied = 0;
    if (out_buf && out_cap > 0) {
        copied = bus->resp_len < (out_cap - 1) ? bus->resp_len : (out_cap - 1);
        if (copied > 0) memcpy(out_buf, bus->resp_buf, copied);
        out_buf[copied] = '\0';
    }
    return (int)copied;
}

__attribute__((visibility("default")))
void blitz_abi_close(BlitzAbiConn *c) {
    if (!c) return;
    if (c->bus) munmap(c->bus, sizeof(BlitzShmBus));
    free(c);
}
