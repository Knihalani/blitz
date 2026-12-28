#include "shell.h"
#include "blitz.h"
#include "cmds.h"
#include "simd.h"
#include "regex.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* =========================================================================
 * Dynamic byte buffer
 * ========================================================================= */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} ShBuf;

static void shbuf_push(ShBuf *b, const char *s, size_t n) {
    if (n == 0) return;
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n + 1) nc *= 2;
        char *nd = (char *)realloc(b->data, nc);
        if (!nd) return;
        b->data = nd;
        b->cap = nc;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void shbuf_putc(ShBuf *b, char c) {
    shbuf_push(b, &c, 1);
}

static void shbuf_free(ShBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
}

/* Emit output either to active BlitzMemCapture (if fd==1) or to fd */
static void sh_emit(int fd, const char *buf, size_t len) {
    if (len == 0) return;
    if (fd == 1 && g_blitz_capture != NULL) {
        blitz_cap_append(g_blitz_capture, buf, len);
    } else {
        write_all(fd, buf, len);
    }
}

/* =========================================================================
 * Helper: read whole file into ShBuf
 * ========================================================================= */
static bool sh_read_file(const char *path, ShBuf *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char tmp[16384];
    ssize_t r;
    while ((r = read(fd, tmp, sizeof(tmp))) > 0) {
        shbuf_push(out, tmp, (size_t)r);
    }
    close(fd);
    return true;
}

/* =========================================================================
 * Smart external-output compression (progress bars + long noisy logs)
 * ========================================================================= */
/* Check if a line is noisy build/installer boilerplate safe to collapse in -C mode */
static bool sh_is_noise_line(const char *s, size_t n) {
    while (n > 0 && (*s == ' ' || *s == '\t')) { s++; n--; }
    static const char *const prefs[] = {
        "checking for ", "checking whether ", "checking if ", "checking how ",
        "Setting up ", "Unpacking ", "Selecting previously ", "Preparing to unpack ",
        "Reading package lists", "Building dependency tree", "Reading state information",
        "Get:", "Hit:", "Ign:", "Fetched ", "Downloading ", "Downloaded ", "Requirement already satisfied:",
        "Installing collected packages:", "Collecting ", "Using cached ", "Resolved ", "Prepared ", "Installed ",
        "Processing triggers for ", "Updating certificates in ", "Removing intermediate container",
        "note: in expansion of", "note: expanded from macro", "note: candidate ",
        "PASSED ", "SKIPPED ", "XFAIL ", "XPASS ",
        "gcc ", "cc ", "clang ", "g++ ", "c++ ", "libtool:", "ar ", "ranlib ",
        "config.status:", "make[", "Compiling ", "Updating crates.io"
    };
    for (size_t i = 0; i < sizeof(prefs) / sizeof(prefs[0]); i++) {
        size_t pl = strlen(prefs[i]);
        if (n >= pl && memcmp(s, prefs[i], pl) == 0) return true;
    }
    /* Collapse passing test lines in pytest / cargo test / go test / unittest */
    if (n >= 6 && memmem(s, n, " PASSED", 7) != NULL) return true;
    if (n >= 6 && memcmp(s, "test ", 5) == 0 && memmem(s, n, "... ok", 6) != NULL) return true;
    if (n >= 9 && memcmp(s, "--- PASS:", 9) == 0) return true;
    return false;
}

static bool sh_is_signal_line(const char *s, size_t n) {
    if (n < 4) return false;
    return memmem(s, n, "error:", 6) || memmem(s, n, "ERROR", 5) ||
           memmem(s, n, "FAIL", 4) || memmem(s, n, "Traceback", 9) ||
           memmem(s, n, "fatal:", 6) || memmem(s, n, "AssertionError", 14);
}

/* Timestamped log-level aggregator for -C: collapses >80 lines of structured INFO/DEBUG/WARN/ERROR
 * logs into exact level counts + deduplicated ERROR/WARN messages (0 lost errors). */
static bool sh_try_log_aggregate(const char *in, size_t in_len, ShBuf *out) {
    if (in_len < 3072) return false;
    const char *er = getenv("BLITZ_RAW");
    if (er && er[0] == '1') return false;
    /* Quick sample of first 40 lines to confirm structured log format */
    size_t pos = 0, sample = 0, log_like = 0;
    while (pos < in_len && sample < 40) {
        const char *nl = (const char *)memchr(in + pos, '\n', in_len - pos);
        size_t ll = nl ? (size_t)(nl - (in + pos)) : (in_len - pos);
        const char *s = in + pos;
        sample++;
        bool has_ts = (ll >= 19 && s[0] == '2' && s[1] == '0' && s[4] == '-' && s[7] == '-') ||
                      (ll >= 12 && s[0] == '[' && s[1] >= '0' && s[1] <= '9');
        bool has_lvl = (memmem(s, ll, " INFO ", 6) || memmem(s, ll, " WARN ", 6) ||
                        memmem(s, ll, " ERROR ", 7) || memmem(s, ll, " DEBUG ", 7) ||
                        memmem(s, ll, "[INFO]", 6) || memmem(s, ll, "[WARN]", 6) ||
                        memmem(s, ll, "[ERROR]", 7) || memmem(s, ll, "WARNING", 7));
        if (has_ts && has_lvl) log_like++;
        pos = nl ? (size_t)(nl - in) + 1 : in_len;
    }
    if (sample < 30 || log_like * 100 < sample * 70) return false;

    typedef struct { uint64_t h; uint32_t cnt; size_t off, len; } LogUniq;
    LogUniq uniq[16];
    int n_uniq = 0;
    uint64_t total = 0, n_err = 0, n_warn = 0, n_info = 0, n_dbg = 0;
    pos = 0;
    while (pos < in_len) {
        const char *nl = (const char *)memchr(in + pos, '\n', in_len - pos);
        size_t ll = nl ? (size_t)(nl - (in + pos)) : (in_len - pos);
        if (ll > 0 && in[pos + ll - 1] == '\r') ll--;
        const char *s = in + pos;
        if (ll > 0) {
            total++;
            bool is_err = (memmem(s, ll, " ERROR ", 7) || memmem(s, ll, "[ERROR]", 7) ||
                           memmem(s, ll, " FATAL ", 7) || memmem(s, ll, "[FATAL]", 7));
            bool is_warn = !is_err && (memmem(s, ll, " WARN ", 6) || memmem(s, ll, "[WARN]", 6) ||
                                       memmem(s, ll, "WARNING", 7));
            bool is_dbg = !is_err && !is_warn && (memmem(s, ll, " DEBUG ", 7) || memmem(s, ll, "[DEBUG]", 7));
            if (is_err) n_err++;
            else if (is_warn) n_warn++;
            else if (is_dbg) n_dbg++;
            else n_info++;

            if (is_err || is_warn) {
                /* Deduplicate on message payload after timestamp (skip first whitespace-delimited token) */
                const char *msg = s;
                size_t ml = ll;
                const char *sp = (const char *)memchr(s, ' ', ll);
                if (sp && (size_t)(sp - s) < 32) { msg = sp + 1; ml = ll - (size_t)(msg - s); }
                uint64_t mh = blitz_hash64(msg, ml);
                int idx = -1;
                for (int u = 0; u < n_uniq; u++) {
                    if (uniq[u].h == mh) { idx = u; break; }
                }
                if (idx >= 0) uniq[idx].cnt++;
                else if (n_uniq < 16) {
                    uniq[n_uniq++] = (LogUniq){ mh, 1, pos, ll > 220 ? 220 : ll };
                }
            }
        }
        pos = nl ? (size_t)(nl - in) + 1 : in_len;
    }
    if (total <= 80) return false;
    char hdr[192];
    int hn = snprintf(hdr, sizeof(hdr),
        "[log summary: %llu lines | ERROR=%llu WARN=%llu INFO=%llu DEBUG=%llu | BLITZ_RAW=1 for full]\n",
        (unsigned long long)total, (unsigned long long)n_err, (unsigned long long)n_warn,
        (unsigned long long)n_info, (unsigned long long)n_dbg);
    if (hn > 0) shbuf_push(out, hdr, (size_t)hn);
    for (int u = 0; u < n_uniq; u++) {
        char pfx[32];
        int pn = snprintf(pfx, sizeof(pfx), "[x%u] ", uniq[u].cnt);
        if (pn > 0) shbuf_push(out, pfx, (size_t)pn);
        shbuf_push(out, in + uniq[u].off, uniq[u].len);
        shbuf_putc(out, '\n');
    }
    return true;
}

static void sh_compress_output(const char *in, size_t in_len, ShBuf *out) {
    if (!in || in_len == 0) return;
    if (sh_try_log_aggregate(in, in_len, out)) return;
    /* Surgical noise-first limits: collapse build/test/minified spam aggressively,
     * but never clip normal <=100-line / <=6KB code or query inspections (clipping
     * targeted reads forces extra agent retry turns and increases total tokens). */
    uint32_t max_lines = 100;
    size_t max_line_len = 280;
    size_t max_bytes = 6000;
    const char *env_ml = getenv("BLITZ_MAX_LINES");
    if (env_ml && atoi(env_ml) >= 10) max_lines = (uint32_t)atoi(env_ml);
    const char *env_ll = getenv("BLITZ_MAX_LINE_LEN");
    if (env_ll && atoi(env_ll) >= 60) max_line_len = (size_t)atoi(env_ll);
    const char *env_mb = getenv("BLITZ_MAX_BYTES");
    if (env_mb && atoi(env_mb) >= 400) max_bytes = (size_t)atoi(env_mb);

    /* Pass 1: strip CR progress fragments, collapse installer/build noise, cap long lines */
    typedef struct { size_t off, len; bool sig; } LineSpan;
    ShBuf clean = {0};
    LineSpan *spans = NULL;
    size_t nspans = 0, scap = 0;
    uint32_t noise_collapsed = 0;

    size_t pos = 0;
    while (pos < in_len) {
        const char *nl = (const char *)memchr(in + pos, '\n', in_len - pos);
        size_t lstart = pos;
        size_t lend = nl ? (size_t)(nl - in) : in_len;
        size_t eff_end = lend;
        if (eff_end > lstart && in[eff_end - 1] == '\r') eff_end--;
        const char *last_cr = NULL;
        for (size_t i = lstart; i < eff_end; i++) {
            if (in[i] == '\r') last_cr = in + i;
        }
        size_t s = last_cr ? (size_t)(last_cr - in + 1) : lstart;
        size_t llen = eff_end - s;
        if (sh_is_noise_line(in + s, llen) && !sh_is_signal_line(in + s, llen)) {
            noise_collapsed++;
            pos = nl ? lend + 1 : in_len;
            continue;
        }
        if (nspans > 0 && !sh_is_signal_line(in + s, llen)) {
            /* Collapse runs of consecutive identical or 48-byte-prefix-identical lines */
            const char *prev_s = clean.data + spans[nspans - 1].off;
            size_t prev_l = spans[nspans - 1].len;
            if (prev_l > 0 && prev_s[prev_l - 1] == '\n') prev_l--;
            size_t cmp_l = (llen < prev_l ? llen : prev_l);
            bool same = (llen == prev_l && memcmp(prev_s, in + s, llen) == 0) ||
                        (cmp_l >= 48 && memcmp(prev_s, in + s, 48) == 0);
            if (same) {
                noise_collapsed++;
                pos = nl ? lend + 1 : in_len;
                continue;
            }
        }
        size_t dst_off = clean.len;
        if (llen > max_line_len) {
            size_t keep = max_line_len > 30 ? max_line_len - 20 : max_line_len;
            shbuf_push(&clean, in + s, keep);
            char tail[48];
            int tl = snprintf(tail, sizeof(tail), " ... [+%zu chars]", llen - keep);
            if (tl > 0) shbuf_push(&clean, tail, (size_t)tl);
        } else {
            shbuf_push(&clean, in + s, llen);
        }
        if (nl) shbuf_putc(&clean, '\n');
        if (nspans == scap) {
            scap = scap ? scap * 2 : 64;
            spans = (LineSpan *)realloc(spans, scap * sizeof(LineSpan));
        }
        spans[nspans++] = (LineSpan){ dst_off, clean.len - dst_off, sh_is_signal_line(in + s, llen) };
        pos = nl ? lend + 1 : in_len;
    }

    if (noise_collapsed > 0) {
        char nb[64];
        int nl = snprintf(nb, sizeof(nb), "[+%u noise lines]\n", noise_collapsed);
        if (nl > 0) shbuf_push(out, nb, (size_t)nl);
    }

    if (nspans <= max_lines && clean.len <= max_bytes) {
        if (clean.len > 0) shbuf_push(out, clean.data, clean.len);
        free(spans);
        shbuf_free(&clean);
        return;
    }

    /* Deduplicate consecutive identical lines first if over budget */
    uint32_t keep_head = max_lines * 35 / 100;
    uint32_t keep_tail = max_lines - keep_head;
    if (keep_head < 4) keep_head = 4;
    if (keep_tail < 4) keep_tail = 4;
    /* Shrink head/tail to stay within max_bytes (~600 tok cap) */
    size_t avg_line = nspans > 0 ? (clean.len / nspans) : 64;
    if (avg_line > 80 && (keep_head + keep_tail) * avg_line > max_bytes) {
        uint32_t fit = (uint32_t)(max_bytes / avg_line);
        if (fit < 8) fit = 8;
        keep_head = fit * 35 / 100;
        if (keep_head < 3) keep_head = 3;
        keep_tail = fit - keep_head;
        if (keep_tail < 3) keep_tail = 3;
    }
    if (keep_head + keep_tail >= nspans) {
        if (clean.len > max_bytes) {
            shbuf_push(out, clean.data, max_bytes / 2);
            char m[80];
            int ml = snprintf(m, sizeof(m), "\n[... %zu bytes omitted by blitz shell ...]\n", clean.len - max_bytes);
            if (ml > 0) shbuf_push(out, m, (size_t)ml);
            shbuf_push(out, clean.data + clean.len - (max_bytes / 2), max_bytes / 2);
        } else {
            shbuf_push(out, clean.data, clean.len);
        }
        free(spans);
        shbuf_free(&clean);
        return;
    }

    for (size_t i = 0; i < keep_head; i++) {
        shbuf_push(out, clean.data + spans[i].off, spans[i].len);
    }
    uint32_t mid_sigs = 0;
    for (size_t i = keep_head; i + keep_tail < nspans && mid_sigs < 8; i++) {
        if (spans[i].sig) {
            shbuf_push(out, clean.data + spans[i].off, spans[i].len);
            mid_sigs++;
        }
    }
    uint32_t omitted = (uint32_t)(nspans - keep_head - keep_tail - mid_sigs);
    char marker[128];
    int mlen = snprintf(marker, sizeof(marker), "[... %u lines omitted by blitz shell ...]\n", omitted);
    if (mlen > 0) shbuf_push(out, marker, (size_t)mlen);
    for (size_t i = nspans - keep_tail; i < nspans; i++) {
        shbuf_push(out, clean.data + spans[i].off, spans[i].len);
    }
    free(spans);
    shbuf_free(&clean);
}

/* =========================================================================
 * AST structures for parsed commands / pipelines / lists
 * ========================================================================= */
typedef enum {
    REDIR_IN = 0,
    REDIR_OUT_TRUNC,
    REDIR_OUT_APPEND,
    REDIR_ERR_TRUNC,
    REDIR_ERR_APPEND,
    REDIR_ERR_TO_OUT,
    REDIR_BOTH_TRUNC,
    REDIR_HEREDOC,
    REDIR_HEREDOC_EXP,
    REDIR_HERESTRING,
} RedirKind;

typedef struct {
    RedirKind kind;
    char     *path;
} ShRedir;

typedef struct {
    char *key;
    char *val;
} ShAssign;

typedef struct {
    char    **argv;
    int       argc;
    int       cap;
    ShRedir  *redirs;
    int       nredirs;
    ShAssign *assigns;
    int       nassigns;
} ShCmd;

static void shcmd_free(ShCmd *c) {
    for (int i = 0; i < c->argc; i++) free(c->argv[i]);
    free(c->argv);
    for (int i = 0; i < c->nredirs; i++) free(c->redirs[i].path);
    free(c->redirs);
    for (int i = 0; i < c->nassigns; i++) {
        free(c->assigns[i].key);
        free(c->assigns[i].val);
    }
    free(c->assigns);
    memset(c, 0, sizeof(*c));
}

static void shcmd_add_arg(ShCmd *c, char *s) {
    if (c->argc + 2 > c->cap) {
        int nc = c->cap ? c->cap * 2 : 16;
        char **na = (char **)realloc(c->argv, (size_t)nc * sizeof(char *));
        if (!na) { free(s); return; }
        c->argv = na;
        c->cap = nc;
    }
    c->argv[c->argc++] = s;
    c->argv[c->argc] = NULL;
}

static void shcmd_add_redir(ShCmd *c, RedirKind kind, char *path) {
    ShRedir *nr = (ShRedir *)realloc(c->redirs, (size_t)(c->nredirs + 1) * sizeof(ShRedir));
    if (!nr) { free(path); return; }
    c->redirs = nr;
    c->redirs[c->nredirs].kind = kind;
    c->redirs[c->nredirs].path = path;
    c->nredirs++;
}

static void shcmd_add_assign(ShCmd *c, char *key, char *val) {
    ShAssign *na = (ShAssign *)realloc(c->assigns, (size_t)(c->nassigns + 1) * sizeof(ShAssign));
    if (!na) { free(key); free(val); return; }
    c->assigns = na;
    c->assigns[c->nassigns].key = key;
    c->assigns[c->nassigns].val = val;
    c->nassigns++;
}

#include "shell_ext.h"

/* =========================================================================
 * Transparent In-Process Unix Command Acceleration
 * ========================================================================= */
static bool is_blitz_cmd(const char *name) {
    if (!name || !name[0] || name[1] != '\0') return false;
    static const char *cmds = "qfvoknubzwgjte";
    return strchr(cmds, name[0]) != NULL;
}

/* In-memory grep/rg over piped stdin buffer */
/* Lower GNU BRE `\|` alternation to ERE `|` when not in fixed-string mode */
static char *sh_lower_bre_alt(const char *pat, bool fixed) {
    if (fixed || !pat || !strstr(pat, "\\|")) return NULL;
    size_t n = strlen(pat);
    char *out = (char *)malloc(n + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (pat[i] == '\\' && i + 1 < n && pat[i + 1] == '|') {
            out[j++] = '|';
            i++;
        } else {
            out[j++] = pat[i];
        }
    }
    out[j] = '\0';
    return out;
}

static int accel_grep_mem(int argc, char **argv, const char *in, size_t in_len, ShBuf *out) {
    bool icase = false, invert = false, count_only = false, fixed = false, whole_word = false, line_nums = false;
    int max_hits = 0;
    const char *pat = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0' && strcmp(a, "--") != 0) {
            if (strcmp(a, "-m") == 0 && i + 1 < argc) { max_hits = atoi(argv[++i]); continue; }
            for (const char *f = a + 1; *f; f++) {
                if (*f == 'i') icase = true;
                else if (*f == 'v') invert = true;
                else if (*f == 'c') count_only = true;
                else if (*f == 'F') fixed = true;
                else if (*f == 'E') { /* extended regex supported */ }
                else if (*f == 'w') whole_word = true;
                else if (*f == 'n') line_nums = true;
                else if (*f == 'r' || *f == 'R' || *f == 'H' || *f == 'h') { /* ignore on stdin */ }
                else return -1; /* unsupported flag -> fallback to external */
            }
        } else {
            if (!pat) pat = a;
            else return -1; /* extra file arg with stdin -> fallback */
        }
    }
    if (!pat) return -1;

    char *bre_pat = sh_lower_bre_alt(pat, fixed);
    BlitzPattern bp;
    if (!blitz_pattern_compile(&bp, bre_pat ? bre_pat : pat, fixed, icase, whole_word)) {
        free(bre_pat);
        return -1;
    }
    free(bre_pat);

    size_t pos = 0;
    uint32_t lineno = 0;
    uint32_t hits = 0;
    while (pos < in_len) {
        lineno++;
        const char *nl = (const char *)memchr(in + pos, '\n', in_len - pos);
        size_t llen = nl ? (size_t)(nl - (in + pos)) : (in_len - pos);
        const char *line = in + pos;

        bool matched = (blitz_pattern_match_line(&bp, line, llen, NULL) >= 0);
        if (invert) matched = !matched;
        if (matched) {
            hits++;
            if (!count_only) {
                if (line_nums) {
                    char nb[32];
                    int nlen = snprintf(nb, sizeof(nb), "%u:", lineno);
                    shbuf_push(out, nb, (size_t)nlen);
                }
                shbuf_push(out, line, llen);
                shbuf_putc(out, '\n');
            }
            if (max_hits > 0 && (int)hits >= max_hits) break;
        }
        pos = nl ? (size_t)(nl - in) + 1 : in_len;
    }

    blitz_pattern_free(&bp);
    if (count_only) {
        char cb[32];
        int clen = snprintf(cb, sizeof(cb), "%u\n", hits);
        shbuf_push(out, cb, (size_t)clen);
    }
    return hits > 0 ? 0 : 1;
}

/* Translate grep/rg on files/dirs to blitz `q` */
static int accel_grep_files(int argc, char **argv, ShBuf *out) {
    bool icase = false, whole_word = false, files_only = false, count_only = false, fixed = false;
    bool recursive = (strcmp(argv[0], "rg") == 0);
    const char *max_str = NULL;
    const char *pat = NULL;
    const char *target = NULL;
    int target_count = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0' && strcmp(a, "--") != 0) {
            if (strcmp(a, "-m") == 0 && i + 1 < argc) { max_str = argv[++i]; continue; }
            if (strcmp(a, "--files-with-matches") == 0) { files_only = true; continue; }
            if (strcmp(a, "--count") == 0) { count_only = true; continue; }
            if (strcmp(a, "--ignore-case") == 0) { icase = true; continue; }
            if (strcmp(a, "--fixed-strings") == 0) { fixed = true; continue; }
            if (strcmp(a, "--word-regexp") == 0) { whole_word = true; continue; }
            if (a[1] == '-') return -1;
            for (const char *f = a + 1; *f; f++) {
                if (*f == 'i') icase = true;
                else if (*f == 'w') whole_word = true;
                else if (*f == 'l') files_only = true;
                else if (*f == 'c') count_only = true;
                else if (*f == 'F') fixed = true;
                else if (*f == 'E') { /* regex default */ }
                else if (*f == 'n' || *f == 'H') { /* blitz q prints file:line */ }
                else if (*f == 'r' || *f == 'R') recursive = true;
                else return -1; /* unsupported flag -> fallback */
            }
        } else {
            if (!pat) pat = a;
            else { target = a; target_count++; }
        }
    }
    if (!pat || target_count > 1) return -1;
    /* Only accelerate grep -r or rg (single non-recursive grep on one file has different format without filename) */
    if (!recursive && target_count == 1) {
        struct stat st;
        if (stat(target, &st) == 0 && S_ISREG(st.st_mode)) {
            /* Run in-memory grep on this single file for exact grep format! */
            ShBuf fbuf = {0};
            if (!sh_read_file(target, &fbuf)) return -1;
            /* Rebuild argv without the filename */
            char *sub_argv[64];
            int sub_argc = 0;
            for (int i = 0; i < argc && sub_argc < 63; i++) {
                if (argv[i] == target) continue;
                sub_argv[sub_argc++] = argv[i];
            }
            sub_argv[sub_argc] = NULL;
            int rc = accel_grep_mem(sub_argc, sub_argv, fbuf.data ? fbuf.data : "", fbuf.len, out);
            shbuf_free(&fbuf);
            return rc;
        }
        return -1;
    }

    /* Build `q` argv */
    char *qargv[16];
    int qargc = 0;
    qargv[qargc++] = "q";
    if (icase)      qargv[qargc++] = "-i";
    if (whole_word) qargv[qargc++] = "-w";
    if (files_only) qargv[qargc++] = "-l";
    if (count_only) qargv[qargc++] = "-c";
    if (fixed)      qargv[qargc++] = "-F";
    if (max_str)  { qargv[qargc++] = "-m"; qargv[qargc++] = (char *)max_str; }
    else if (!files_only && !count_only) { qargv[qargc++] = "-m"; qargv[qargc++] = "100000"; }
    char *bre_pat = sh_lower_bre_alt(pat, fixed);
    qargv[qargc++] = bre_pat ? bre_pat : (char *)pat;
    if (target)     qargv[qargc++] = (char *)target;
    qargv[qargc] = NULL;

    BlitzMemCapture cap = {0};
    BlitzMemCapture *prev = g_blitz_capture;
    g_blitz_capture = &cap;
    int rc = blitz_dispatch('q', qargc, qargv);
    g_blitz_capture = prev;
    free(bre_pat);
    if (cap.len > 0 && cap.data) {
        if (files_only || count_only) {
            shbuf_push(out, cap.data, cap.len);
        } else {
            /* Convert blitz `q` dir-factored format (`dir/\n+file\nline:text\n:next_line`) -> `dir/file:line:text` */
            const char *cur_dir = NULL, *cur_file = NULL;
            size_t cur_dlen = 0, cur_flen = 0;
            uint64_t cur_line = 0;
            size_t pos = 0;
            while (pos < cap.len) {
                const char *nl = (const char *)memchr(cap.data + pos, '\n', cap.len - pos);
                size_t llen = nl ? (size_t)(nl - (cap.data + pos)) : (cap.len - pos);
                const char *line = cap.data + pos;
                if (llen == 0) {
                    /* skip */
                } else if (line[0] == '#' && (llen == 1 || line[1] == ' ')) {
                    /* skip blitz footer */
                } else if (line[0] == ':') {
                    cur_line++;
                    if (cur_dir) shbuf_push(out, cur_dir, cur_dlen);
                    if (cur_file) { shbuf_push(out, cur_file, cur_flen); shbuf_putc(out, ':'); }
                    char lnb[32];
                    int lnl = snprintf(lnb, sizeof(lnb), "%llu", (unsigned long long)cur_line);
                    shbuf_push(out, lnb, (size_t)lnl);
                    shbuf_push(out, line, llen);
                    shbuf_putc(out, '\n');
                } else if (line[llen - 1] == '/' && !memchr(line, ':', llen)) {
                    cur_dir = line; cur_dlen = llen;
                } else if (line[0] == '+' && !memchr(line, ':', llen)) {
                    cur_file = line + 1; cur_flen = llen - 1;
                    cur_line = 0;
                } else if (isdigit((unsigned char)line[0]) && memchr(line, ':', llen)) {
                    cur_line = strtoull(line, NULL, 10);
                    if (cur_dir) shbuf_push(out, cur_dir, cur_dlen);
                    if (cur_file) {
                        shbuf_push(out, cur_file, cur_flen);
                        shbuf_putc(out, ':');
                    }
                    shbuf_push(out, line, llen);
                    shbuf_putc(out, '\n');
                } else {
                    cur_dir = NULL; cur_dlen = 0;
                    cur_file = line; cur_flen = llen;
                    cur_line = 0;
                }
                pos = nl ? (size_t)(nl - cap.data) + 1 : cap.len;
            }
        }
    }
    free(cap.data);
    return rc;
}

/* Accelerate `find [dir] [-maxdepth N] [-name|-iname PAT] [-type f]` via blitz `f` */
static int accel_find(int argc, char **argv, ShBuf *out) {
    const char *dir = NULL;
    const char *depth = NULL;
    const char *name_pat = NULL;
    bool case_sens = true;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-maxdepth") == 0 && i + 1 < argc) { depth = argv[++i]; }
        else if (strcmp(a, "-name") == 0 && i + 1 < argc) { name_pat = argv[++i]; case_sens = true; }
        else if (strcmp(a, "-iname") == 0 && i + 1 < argc) { name_pat = argv[++i]; case_sens = false; }
        else if (strcmp(a, "-type") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "f") != 0) return -1;
        } else if (a[0] == '-') {
            return -1; /* complex predicate -> fallback to real find */
        } else {
            if (!dir) dir = a;
            else return -1;
        }
    }
    char *fargv[16];
    int fargc = 0;
    fargv[fargc++] = "f";
    fargv[fargc++] = "-1";
    fargv[fargc++] = "-a";
    if (case_sens) fargv[fargc++] = "-s";
    if (depth && !dir) { fargv[fargc++] = "-d"; fargv[fargc++] = (char *)depth; }
    /* Simple `*.ext` pattern -> use `-e ext` for exact suffix match */
    if (name_pat && name_pat[0] == '*' && name_pat[1] == '.' && !strpbrk(name_pat + 2, "*?[")) {
        fargv[fargc++] = "-e";
        fargv[fargc++] = (char *)(name_pat + 2);
        name_pat = NULL;
    } else if (name_pat && strpbrk(name_pat, "*?[")) {
        return -1; /* complex glob -> fallback to real find for exact fnmatch */
    }
    if (name_pat) fargv[fargc++] = (char *)name_pat;
    if (dir && strcmp(dir, ".") != 0) fargv[fargc++] = (char *)dir;
    fargv[fargc] = NULL;

    BlitzMemCapture cap = {0};
    BlitzMemCapture *prev = g_blitz_capture;
    g_blitz_capture = &cap;
    int rc = blitz_dispatch('f', fargc, fargv);
    g_blitz_capture = prev;
    if (cap.len > 0 && cap.data) shbuf_push(out, cap.data, cap.len);
    free(cap.data);
    return rc;
}

/* Accelerate `cat [files...]` (with automatic @delta deduplication when sh->delta_mode) */
static int accel_cat(BlitzShell *sh, int argc, char **argv, bool has_in, const char *in, size_t in_len, bool is_piped_out, ShBuf *out) {
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') return -1;
    }
    if (argc == 1) {
        if (has_in) { shbuf_push(out, in, in_len); return 0; }
        return -1;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-") == 0) {
            if (!has_in) return -1;
            shbuf_push(out, in, in_len);
        } else {
            ShBuf fb = {0};
            if (!sh_read_file(argv[i], &fb)) {
                fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
                return 1;
            }
            if (sh->in_compact_script && !is_piped_out && argc == 2 &&
                sh_try_source_outline(argv[i], fb.data, fb.len, out)) {
                shbuf_free(&fb);
                continue;
            }
            if (sh->delta_mode) {
                sh_cat_with_delta(sh, argv[i], fb.data ? fb.data : "", fb.len, out);
            } else if (fb.len > 0) {
                shbuf_push(out, fb.data, fb.len);
            }
            shbuf_free(&fb);
        }
    }
    return 0;
}

/* Accelerate `head [-n N | -N] [file]` and `tail [-n N | -N] [file]` */
static int accel_head_tail(bool is_tail, int argc, char **argv,
                           bool has_in, const char *in, size_t in_len, ShBuf *out) {
    int n = 10;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-n") == 0 && i + 1 < argc) {
            const char *ns = argv[++i];
            if (ns[0] == '+') return -1; /* +N offset -> fallback */
            n = atoi(ns);
        } else if (a[0] == '-' && isdigit((unsigned char)a[1])) {
            n = atoi(a + 1);
        } else if (a[0] == '-') {
            return -1;
        } else {
            if (!file) file = a;
            else return -1; /* multi-file headers -> fallback */
        }
    }
    if (n < 0) n = 0;

    ShBuf fbuf = {0};
    const char *buf = in;
    size_t len = in_len;
    if (file) {
        /* O(1) seek fast path for head/tail on regular files (avoids reading multi-GB files!) */
        int fd = open(file, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], file, strerror(errno));
            return 1;
        }
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 65536 && n > 0) {
            if (!is_tail) {
                char chunk[65536];
                int seen = 0;
                ssize_t nr;
                while (seen < n && (nr = read(fd, chunk, sizeof(chunk))) > 0) {
                    size_t end = (size_t)nr;
                    for (size_t i = 0; i < (size_t)nr; i++) {
                        if (chunk[i] == '\n' && ++seen == n) { end = i + 1; break; }
                    }
                    shbuf_push(out, chunk, end);
                }
                close(fd);
                return 0;
            } else {
                size_t win = 65536;
                while (win < (size_t)st.st_size) {
                    off_t off = (off_t)((size_t)st.st_size - win);
                    if (lseek(fd, off, SEEK_SET) != off) break;
                    char *tb = (char *)malloc(win);
                    if (!tb) break;
                    ssize_t nr = read(fd, tb, win);
                    if (nr <= 0) { free(tb); break; }
                    size_t scan = (size_t)nr;
                    if (scan > 0 && tb[scan - 1] == '\n') scan--;
                    int seen = 0;
                    size_t start = 0;
                    bool found = false;
                    for (size_t i = scan; i > 0; i--) {
                        if (tb[i - 1] == '\n' && ++seen == n) { start = i; found = true; break; }
                    }
                    if (found) {
                        shbuf_push(out, tb + start, (size_t)nr - start);
                        free(tb);
                        close(fd);
                        return 0;
                    }
                    free(tb);
                    win *= 4;
                    if (win > 16 * 1024 * 1024) break;
                }
            }
        }
        close(fd);
        if (!sh_read_file(file, &fbuf)) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], file, strerror(errno));
            return 1;
        }
        buf = fbuf.data ? fbuf.data : "";
        len = fbuf.len;
    } else if (!has_in) {
        return -1;
    }

    if (n > 0 && len > 0) {
        if (!is_tail) {
            int seen = 0;
            size_t end = len;
            for (size_t i = 0; i < len; i++) {
                if (buf[i] == '\n') {
                    seen++;
                    if (seen == n) { end = i + 1; break; }
                }
            }
            shbuf_push(out, buf, end);
        } else {
            int seen = 0;
            size_t start = 0;
            size_t scan = len;
            if (scan > 0 && buf[scan - 1] == '\n') scan--;
            for (size_t i = scan; i > 0; i--) {
                if (buf[i - 1] == '\n') {
                    seen++;
                    if (seen == n) { start = i; break; }
                }
            }
            shbuf_push(out, buf + start, len - start);
        }
    }
    shbuf_free(&fbuf);
    return 0;
}

/* Accelerate `wc [-l|-w|-c] [file]` */
static int accel_wc(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool fl = false, fw = false, fc = false;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (const char *f = a + 1; *f; f++) {
                if (*f == 'l') fl = true;
                else if (*f == 'w') fw = true;
                else if (*f == 'c') fc = true;
                else return -1;
            }
        } else {
            if (!file) file = a;
            else return -1;
        }
    }
    ShBuf fbuf = {0};
    const char *buf = in;
    size_t len = in_len;
    if (file) {
        if (!fl && !fw && fc) {
            /* O(1) stat() fast path for `wc -c <file>` */
            struct stat st;
            if (stat(file, &st) == 0 && S_ISREG(st.st_mode)) {
                char res[128];
                int n = snprintf(res, sizeof(res), "%llu %s\n", (unsigned long long)st.st_size, file);
                if (n > 0) shbuf_push(out, res, (size_t)n);
                return 0;
            }
        }
        if (fl && !fw && !fc) {
            /* Zero-alloc 256 KB streaming AVX2 newline counter for `wc -l <file>` (~8 GB/s!) */
            int fd = open(file, O_RDONLY);
            if (fd < 0) {
                fprintf(stderr, "wc: %s: %s\n", file, strerror(errno));
                return 1;
            }
            uint8_t *sbuf = (uint8_t *)malloc(262144);
            if (sbuf) {
                uint64_t lines = 0;
                ssize_t nr;
                while ((nr = read(fd, sbuf, 262144)) > 0) {
                    lines += simd_count_newlines(sbuf, (size_t)nr);
                }
                free(sbuf);
                close(fd);
                char res[128];
                int n = snprintf(res, sizeof(res), "%llu %s\n", (unsigned long long)lines, file);
                if (n > 0) shbuf_push(out, res, (size_t)n);
                return 0;
            }
            close(fd);
        }
        if (!sh_read_file(file, &fbuf)) {
            fprintf(stderr, "wc: %s: %s\n", file, strerror(errno));
            return 1;
        }
        buf = fbuf.data ? fbuf.data : "";
        len = fbuf.len;
    } else if (!has_in) {
        return -1;
    }

    if (!fl && !fw && !fc) fl = fw = fc = true;
    uint64_t lines = fl ? simd_count_newlines((const uint8_t *)buf, len) : 0;
    uint64_t words = 0;
    if (fw) {
        bool in_w = false;
        for (size_t i = 0; i < len; i++) {
            bool sp = (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n' || buf[i] == '\r' || buf[i] == '\v' || buf[i] == '\f');
            if (!sp && !in_w) { words++; in_w = true; }
            else if (sp) in_w = false;
        }
    }
    char res[128];
    int n = 0;
    if (fl && !fw && !fc) n = snprintf(res, sizeof(res), "%llu%s%s\n", (unsigned long long)lines, file ? " " : "", file ? file : "");
    else if (!fl && fw && !fc) n = snprintf(res, sizeof(res), "%llu%s%s\n", (unsigned long long)words, file ? " " : "", file ? file : "");
    else if (!fl && !fw && fc) n = snprintf(res, sizeof(res), "%llu%s%s\n", (unsigned long long)len, file ? " " : "", file ? file : "");
    else n = snprintf(res, sizeof(res), "%llu %llu %llu%s%s\n",
                      (unsigned long long)lines, (unsigned long long)words, (unsigned long long)len,
                      file ? " " : "", file ? file : "");
    if (n > 0) shbuf_push(out, res, (size_t)n);
    shbuf_free(&fbuf);
    return 0;
}

typedef struct { const char *p; size_t n; } LineSlice;
static bool g_sort_rev = false;
static bool g_sort_num = false;

static int cmp_line_slice(const void *a, const void *b) {
    const LineSlice *la = (const LineSlice *)a;
    const LineSlice *lb = (const LineSlice *)b;
    int r = 0;
    if (g_sort_num) {
        double da = strtod(la->p, NULL);
        double db = strtod(lb->p, NULL);
        r = (da < db) ? -1 : (da > db ? 1 : 0);
    }
    if (r == 0) {
        size_t m = la->n < lb->n ? la->n : lb->n;
        r = memcmp(la->p, lb->p, m);
        if (r == 0) r = (la->n < lb->n) ? -1 : (la->n > lb->n ? 1 : 0);
    }
    return g_sort_rev ? -r : r;
}

/* Accelerate `sort [-r] [-u] [-n] [file]` */
static int accel_sort(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool rev = false, uniq = false, num = false;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (const char *f = a + 1; *f; f++) {
                if (*f == 'r') rev = true;
                else if (*f == 'u') uniq = true;
                else if (*f == 'n') num = true;
                else return -1;
            }
        } else {
            if (!file) file = a;
            else return -1;
        }
    }
    ShBuf fbuf = {0};
    const char *buf = in;
    size_t len = in_len;
    if (file) {
        if (!sh_read_file(file, &fbuf)) return 1;
        buf = fbuf.data ? fbuf.data : "";
        len = fbuf.len;
    } else if (!has_in) {
        return -1;
    }

    size_t cap = 64, nlines = 0;
    LineSlice *ls = (LineSlice *)malloc(cap * sizeof(LineSlice));
    if (!ls) { shbuf_free(&fbuf); return -1; }
    size_t pos = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
        size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
        if (nlines == cap) {
            cap *= 2;
            LineSlice *nls = (LineSlice *)realloc(ls, cap * sizeof(LineSlice));
            if (!nls) { free(ls); shbuf_free(&fbuf); return -1; }
            ls = nls;
        }
        ls[nlines].p = buf + pos;
        ls[nlines].n = llen;
        nlines++;
        pos = nl ? (size_t)(nl - buf) + 1 : len;
    }

    g_sort_rev = rev;
    g_sort_num = num;
    qsort(ls, nlines, sizeof(LineSlice), cmp_line_slice);
    for (size_t i = 0; i < nlines; i++) {
        if (uniq && i > 0 && ls[i].n == ls[i - 1].n && memcmp(ls[i].p, ls[i - 1].p, ls[i].n) == 0) continue;
        shbuf_push(out, ls[i].p, ls[i].n);
        shbuf_putc(out, '\n');
    }
    free(ls);
    shbuf_free(&fbuf);
    return 0;
}

/* Accelerate `uniq [-c] [file]` */
static int accel_uniq(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool count = false;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0) count = true;
        else if (argv[i][0] == '-') return -1;
        else if (!file) file = argv[i];
        else return -1;
    }
    ShBuf fbuf = {0};
    const char *buf = in;
    size_t len = in_len;
    if (file) {
        if (!sh_read_file(file, &fbuf)) return 1;
        buf = fbuf.data ? fbuf.data : "";
        len = fbuf.len;
    } else if (!has_in) {
        return -1;
    }

    size_t pos = 0;
    const char *prev = NULL;
    size_t prev_n = 0;
    uint64_t cnt = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
        size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
        const char *cur = buf + pos;
        if (prev && llen == prev_n && memcmp(cur, prev, llen) == 0) {
            cnt++;
        } else {
            if (prev) {
                if (count) {
                    char cb[32];
                    int cl = snprintf(cb, sizeof(cb), "%7llu ", (unsigned long long)cnt);
                    shbuf_push(out, cb, (size_t)cl);
                }
                shbuf_push(out, prev, prev_n);
                shbuf_putc(out, '\n');
            }
            prev = cur;
            prev_n = llen;
            cnt = 1;
        }
        pos = nl ? (size_t)(nl - buf) + 1 : len;
    }
    if (prev) {
        if (count) {
            char cb[32];
            int cl = snprintf(cb, sizeof(cb), "%7llu ", (unsigned long long)cnt);
            shbuf_push(out, cb, (size_t)cl);
        }
        shbuf_push(out, prev, prev_n);
        shbuf_putc(out, '\n');
    }
    shbuf_free(&fbuf);
    return 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Accelerate simple `ls [-1] [-a] [dir]` */
static int accel_ls(int argc, char **argv, ShBuf *out) {
    bool show_all = false;
    const char *dir = ".";
    int ndirs = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (const char *f = a + 1; *f; f++) {
                if (*f == 'a') show_all = true;
                else if (*f == '1') { /* one per line */ }
                else return -1;
            }
        } else {
            dir = a;
            ndirs++;
        }
    }
    if (ndirs > 1) return -1;
    DIR *dp = opendir(dir);
    if (!dp) return -1;
    size_t cap = 64, n = 0;
    char **names = (char **)malloc(cap * sizeof(char *));
    if (!names) { closedir(dp); return -1; }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!show_all && de->d_name[0] == '.') continue;
        if (n == cap) {
            cap *= 2;
            char **nn = (char **)realloc(names, cap * sizeof(char *));
            if (!nn) break;
            names = nn;
        }
        names[n++] = strdup(de->d_name);
    }
    closedir(dp);
    qsort(names, n, sizeof(char *), cmp_cstr_ptr);
    for (size_t i = 0; i < n; i++) {
        shbuf_push(out, names[i], strlen(names[i]));
        shbuf_putc(out, '\n');
        free(names[i]);
    }
    free(names);
    return 0;
}

/* Accelerate `git status -s/--short`, `git log --oneline [-n N]`, `git diff [--stat]` via native `u` */
static int accel_git_status(int argc, char **argv, ShBuf *out) {
    if (argc >= 3 && strcmp(argv[1], "status") == 0 &&
        argc == 3 && (strcmp(argv[2], "-s") == 0 || strcmp(argv[2], "--short") == 0)) {
        char *uargv[2] = { "u", NULL };
        BlitzMemCapture cap = {0};
        BlitzMemCapture *prev = g_blitz_capture;
        g_blitz_capture = &cap;
        int rc = blitz_dispatch('u', 1, uargv);
        g_blitz_capture = prev;
        if (rc != 0) { free(cap.data); return -1; }
        const char *p = cap.data ? cap.data : "";
        size_t len = cap.len;
        if (len >= 3 && p[0] == '#' && p[1] == '#' && p[2] == ' ') {
            const char *nl = (const char *)memchr(p, '\n', len);
            if (nl) { size_t skip = (size_t)(nl - p) + 1; p += skip; len -= skip; }
            else len = 0;
        }
        if (len > 0) shbuf_push(out, p, len);
        free(cap.data);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "status") == 0) {
        int strc = sh_try_native_git_status_short(argc, argv, out);
        if (strc >= 0) return strc;
    }
    if (argc >= 3 && strcmp(argv[1], "log") == 0) {
        int lrc = sh_try_native_git_log(argc, argv, out);
        if (lrc >= 0) return lrc;
    }
    if (argc == 3 && strcmp(argv[1], "show") == 0) {
        int src = sh_try_native_git_show(argc, argv, out);
        if (src >= 0) return src;
    }
    if ((argc == 3 && strcmp(argv[1], "branch") == 0 && strcmp(argv[2], "--show-current") == 0) ||
        (argc == 4 && strcmp(argv[1], "rev-parse") == 0 && strcmp(argv[2], "--abbrev-ref") == 0 && strcmp(argv[3], "HEAD") == 0) ||
        (argc == 3 && strcmp(argv[1], "rev-parse") == 0 && strcmp(argv[2], "HEAD") == 0) ||
        (argc == 4 && strcmp(argv[1], "rev-parse") == 0 && strncmp(argv[2], "--short=", 8) == 0 && strcmp(argv[3], "HEAD") == 0)) {
        bool short_sha = (argc == 4 && strncmp(argv[2], "--short=", 8) == 0);
        size_t sha_len = 40;
        if (short_sha) {
            int req = atoi(argv[2] + 8);
            if (req < 4 || req > 40) return -1;
            sha_len = (size_t)req;
        }
        ShBuf hbuf = {0};
        if (sh_read_file(".git/HEAD", &hbuf) && hbuf.len > 0) {
            size_t hl = hbuf.len;
            while (hl > 0 && (hbuf.data[hl - 1] == '\n' || hbuf.data[hl - 1] == '\r')) hl--;
            hbuf.data[hl] = '\0';
            if (strcmp(argv[1], "rev-parse") == 0 && (argc == 3 || short_sha)) {
                if (strncmp(hbuf.data, "ref: ", 5) == 0) {
                    char rpath[PATH_MAX];
                    snprintf(rpath, sizeof(rpath), ".git/%s", hbuf.data + 5);
                    ShBuf rbuf = {0};
                    if (sh_read_file(rpath, &rbuf) && rbuf.len >= 40) {
                        shbuf_push(out, rbuf.data, sha_len);
                        shbuf_putc(out, '\n');
                        shbuf_free(&rbuf); shbuf_free(&hbuf);
                        return 0;
                    }
                    shbuf_free(&rbuf);
                } else if (hl >= 40) {
                    shbuf_push(out, hbuf.data, sha_len);
                    shbuf_putc(out, '\n');
                    shbuf_free(&hbuf);
                    return 0;
                }
            } else if (strncmp(hbuf.data, "ref: refs/heads/", 16) == 0) {
                shbuf_push(out, hbuf.data + 16, hl - 16);
                shbuf_putc(out, '\n');
                shbuf_free(&hbuf);
                return 0;
            }
        }
        shbuf_free(&hbuf);
        return -1;
    }
    /* Zero-fork git diff --name-only (tracked modified/deleted worktree files via native u) */
    if (argc == 3 && strcmp(argv[1], "diff") == 0 && strcmp(argv[2], "--name-only") == 0) {
        char *uargv[2] = { (char *)"u", NULL };
        BlitzMemCapture cap = {0};
        BlitzMemCapture *prev = g_blitz_capture;
        g_blitz_capture = &cap;
        int rc = blitz_dispatch('u', 1, uargv);
        g_blitz_capture = prev;
        if (rc != 0) { free(cap.data); return -1; }
        if (cap.data && cap.len > 0) {
            const char *p = cap.data, *end = cap.data + cap.len;
            while (p < end) {
                const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
                size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
                if (llen > 2 && p[0] != '#' && p[0] != '?' && (p[0] == 'M' || p[0] == 'D' || p[1] == 'M' || p[1] == 'D')) {
                    const char *fn = p + 1;
                    while (fn < p + llen && (*fn == ' ' || *fn == 'M' || *fn == 'D')) fn++;
                    if (fn < p + llen) {
                        shbuf_push(out, fn, (size_t)(p + llen - fn));
                        shbuf_putc(out, '\n');
                    }
                }
                p = nl ? nl + 1 : end;
            }
        }
        free(cap.data);
        return 0;
    }
    /* Zero-fork git diff [--stat] [file] (native .git/index + loose blob LCS diff) */
    if (argc >= 2 && strcmp(argv[1], "diff") == 0) {
        int drc = sh_try_native_git_diff(argc, argv, out);
        if (drc >= 0) return drc;
    }
    /* Zero-fork git grep [flags] <pat> [path] -> route to blitz q */
    if (argc >= 3 && strcmp(argv[1], "grep") == 0) {
        char *qargv[32];
        int qargc = 0;
        qargv[qargc++] = (char *)"q";
        bool only_files = false, count_only = false;
        int pos = 0;
        for (int i = 2; i < argc && qargc < 30; i++) {
            const char *a = argv[i];
            if (a[0] == '-' && pos == 0) {
                if (strcmp(a, "-l") == 0 || strcmp(a, "--name-only") == 0 || strcmp(a, "--files-with-matches") == 0) {
                    only_files = true; qargv[qargc++] = (char *)"-l";
                } else if (strcmp(a, "-c") == 0 || strcmp(a, "--count") == 0) {
                    count_only = true; qargv[qargc++] = (char *)"-c";
                } else if (strcmp(a, "-i") == 0 || strcmp(a, "-w") == 0 || strcmp(a, "-F") == 0 || strcmp(a, "-E") == 0) {
                    qargv[qargc++] = (char *)a;
                } else if (strcmp(a, "-n") == 0) {
                    /* blitz q already outputs line numbers */
                } else {
                    return -1; /* unsupported git grep flag -> real git */
                }
            } else {
                qargv[qargc++] = (char *)a;
                pos++;
            }
        }
        (void)only_files; (void)count_only;
        if (pos < 1 || pos > 2) return -1;
        BlitzMemCapture cap = {0};
        BlitzMemCapture *prev = g_blitz_capture;
        g_blitz_capture = &cap;
        int rc = blitz_dispatch('q', qargc, qargv);
        g_blitz_capture = prev;
        if (cap.len > 0 && cap.data) shbuf_push(out, cap.data, cap.len);
        free(cap.data);
        return rc;
    }
    return -1;
}

/* =========================================================================
 * Builtin + Blitz + Accelerated Command Dispatch (returns -1 if external)
 * ========================================================================= */
static int run_inprocess_cmd(BlitzShell *sh, ShCmd *cmd,
                             bool has_in, const char *in_buf, size_t in_len,
                             bool is_pipe_out, ShBuf *out_buf) {
    if (cmd->argc == 0) return 0;
    const char *name = cmd->argv[0];

    /* Shell builtins */
    if (strcmp(name, ":") == 0 || strcmp(name, "true") == 0) return 0;
    if (strcmp(name, "false") == 0) return 1;
    if (strcmp(name, "exit") == 0) {
        sh->should_exit = true;
        sh->exit_code = (cmd->argc >= 2) ? atoi(cmd->argv[1]) : sh->last_rc;
        return sh->exit_code;
    }
    if (strcmp(name, "pwd") == 0) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd))) {
            shbuf_push(out_buf, cwd, strlen(cwd));
            shbuf_putc(out_buf, '\n');
            return 0;
        }
        return 1;
    }
    if (strcmp(name, "cd") == 0) {
        const char *dest = (cmd->argc >= 2) ? cmd->argv[1] : getenv("HOME");
        if (!dest) dest = "/";
        if (strcmp(dest, "-") == 0) {
            dest = getenv("OLDPWD");
            if (!dest) { fprintf(stderr, "cd: OLDPWD not set\n"); return 1; }
            shbuf_push(out_buf, dest, strlen(dest));
            shbuf_putc(out_buf, '\n');
        }
        char old[PATH_MAX];
        bool has_old = (getcwd(old, sizeof(old)) != NULL);
        if (chdir(dest) != 0) {
            fprintf(stderr, "cd: %s: %s\n", dest, strerror(errno));
            return 1;
        }
        sh->cached_cwd[0] = '\0';
        sh->cached_gen = 0;
        if (has_old) setenv("OLDPWD", old, 1);
        char nw[PATH_MAX];
        if (getcwd(nw, sizeof(nw))) setenv("PWD", nw, 1);
        sh->mut_gen++;
        return 0;
    }
    if (strcmp(name, "snap") == 0) return sh_builtin_snap(sh, cmd->argc, cmd->argv, out_buf);
    if (strcmp(name, "undo") == 0) return sh_builtin_undo(sh, cmd->argc, cmd->argv, out_buf);
    if (strcmp(name, "try") == 0)  return sh_builtin_try(sh, cmd->argc, cmd->argv, out_buf);
    if (strcmp(name, "export") == 0) {
        for (int i = 1; i < cmd->argc; i++) {
            char *eq = strchr(cmd->argv[i], '=');
            if (eq) {
                *eq = '\0';
                setenv(cmd->argv[i], eq + 1, 1);
                *eq = '=';
            }
        }
        return 0;
    }
    if (strcmp(name, "unset") == 0) {
        for (int i = 1; i < cmd->argc; i++) unsetenv(cmd->argv[i]);
        return 0;
    }
    if (strcmp(name, "echo") == 0) {
        int i = 1;
        bool no_nl = false, esc = false;
        while (i < cmd->argc && cmd->argv[i][0] == '-' && cmd->argv[i][1] != '\0') {
            bool valid = true;
            for (const char *f = cmd->argv[i] + 1; *f; f++) {
                if (*f != 'n' && *f != 'e' && *f != 'E') { valid = false; break; }
            }
            if (!valid) break;
            for (const char *f = cmd->argv[i] + 1; *f; f++) {
                if (*f == 'n') no_nl = true;
                else if (*f == 'e') esc = true;
                else if (*f == 'E') esc = false;
            }
            i++;
        }
        int first = i;
        for (; i < cmd->argc; i++) {
            if (i > first) shbuf_putc(out_buf, ' ');
            const char *s = cmd->argv[i];
            if (!esc) {
                shbuf_push(out_buf, s, strlen(s));
            } else {
                for (; *s; s++) {
                    if (*s == '\\' && s[1]) {
                        s++;
                        if (*s == 'n') shbuf_putc(out_buf, '\n');
                        else if (*s == 't') shbuf_putc(out_buf, '\t');
                        else if (*s == 'r') shbuf_putc(out_buf, '\r');
                        else if (*s == '\\') shbuf_putc(out_buf, '\\');
                        else { shbuf_putc(out_buf, '\\'); shbuf_putc(out_buf, *s); }
                    } else {
                        shbuf_putc(out_buf, *s);
                    }
                }
            }
        }
        if (!no_nl) shbuf_putc(out_buf, '\n');
        return 0;
    }

    /* Native 1-token blitz commands */
    if (is_blitz_cmd(name)) {
        if (name[0] == 'e' || name[0] == 't' || name[0] == 'b' || name[0] == 'z') sh->mut_gen++;
        /* Save/restore inline assignments */
        BlitzMemCapture cap = {0};
        BlitzMemCapture *prev = g_blitz_capture;
        g_blitz_capture = &cap;
        int rc = blitz_dispatch(name[0], cmd->argc, cmd->argv);
        g_blitz_capture = prev;
        if (cap.len > 0 && cap.data) shbuf_push(out_buf, cap.data, cap.len);
        free(cap.data);
        return rc;
    }

    /* Transparent Unix command acceleration (returns -1 to fall back to real binary) */
    if (sh->accel_unix) {
        if (strcmp(name, "grep") == 0 || strcmp(name, "rg") == 0) {
            if (has_in) return accel_grep_mem(cmd->argc, cmd->argv, in_buf, in_len, out_buf);
            return accel_grep_files(cmd->argc, cmd->argv, out_buf);
        }
        if (strcmp(name, "find") == 0 && !has_in) return accel_find(cmd->argc, cmd->argv, out_buf);
        if (strcmp(name, "cat") == 0)  return accel_cat(sh, cmd->argc, cmd->argv, has_in, in_buf, in_len, is_pipe_out || cmd->nredirs > 0, out_buf);
        if (strcmp(name, "head") == 0) return accel_head_tail(false, cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "tail") == 0) return accel_head_tail(true,  cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "wc") == 0)   return accel_wc(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "sort") == 0) return accel_sort(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "uniq") == 0) return accel_uniq(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "sed") == 0)  return accel_sed(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "cut") == 0)  return accel_cut(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "tr") == 0)   return accel_tr(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "diff") == 0 && !has_in) return accel_diff(cmd->argc, cmd->argv, out_buf);
        if (strcmp(name, "xargs") == 0) return accel_xargs(sh, cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "awk") == 0)   return accel_awk(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (strcmp(name, "jq") == 0) {
            int jqrc = accel_jq_v16(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
            if (jqrc >= 0) return jqrc;
            return accel_jq(cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        }
        if (strcmp(name, "ls") == 0 && !has_in) return accel_ls(cmd->argc, cmd->argv, out_buf);
        if (strcmp(name, "git") == 0 && !has_in) return accel_git_status(cmd->argc, cmd->argv, out_buf);
        int pb_rc = sh_try_posix_builtin(sh, cmd->argc, cmd->argv, has_in, in_buf, in_len, out_buf);
        if (pb_rc >= 0) return pb_rc;
    }
    /* User-defined shell functions (`fname() { ...; }`) */
    for (int fi = 0; fi < sh->func_count; fi++) {
        if (strcmp(sh->funcs[fi].name, name) == 0) {
            if (sh->eval_depth >= 32) return 1;
            char *saved_args[10];
            int saved_argc = sh->pos_argc;
            memcpy(saved_args, sh->pos_args, sizeof(saved_args));
            sh->pos_argc = (cmd->argc - 1 > 9) ? 9 : (cmd->argc - 1);
            for (int k = 0; k < 10; k++) sh->pos_args[k] = NULL;
            for (int k = 1; k <= sh->pos_argc; k++) sh->pos_args[k] = strdup(cmd->argv[k]);
            char *fbody = strdup(sh->funcs[fi].body);
            char *fout = NULL; size_t flen = 0;
            int frc = blitz_shell_eval_capture(sh, fbody, &fout, &flen);
            if (fout && flen > 0) shbuf_push(out_buf, fout, flen);
            free(fout);
            free(fbody);
            for (int k = 1; k <= sh->pos_argc; k++) free(sh->pos_args[k]);
            memcpy(sh->pos_args, saved_args, sizeof(saved_args));
            sh->pos_argc = saved_argc;
            return frc;
        }
    }
    if (strcmp(name, "set") == 0) {
        for (int i = 1; i < cmd->argc; i++) {
            if (cmd->argv[i][0] == '-' && strchr(cmd->argv[i], 'e')) sh->errexit = true;
            if (cmd->argv[i][0] == '+' && strchr(cmd->argv[i], 'e')) sh->errexit = false;
        }
        return 0;
    }

    return -1; /* external command */
}

/* =========================================================================
 * External Command Execution (bridges cleanly with in-memory pipes)
 * ========================================================================= */
static int run_external_cmd(BlitzShell *sh, ShCmd *cmd,
                            bool has_in, const char *in_buf, size_t in_len,
                            bool capture_out, ShBuf *out_buf) {
    /* Fast path 1: persistent warm python3 / node workers (`python3 -c`, `python3 - <<PY`, `node -e`) */
    if (cmd->nassigns == 0 &&
        ((!has_in && cmd->nredirs == 0 && (cmd->argc == 3 ||
          (cmd->argc == 2 && (strcmp(cmd->argv[0], "python3") == 0 || strcmp(cmd->argv[0], "python") == 0)))) ||
         (cmd->nredirs == 1 && cmd->argc == 2 &&
          (strcmp(cmd->argv[0], "python3") == 0 || strcmp(cmd->argv[0], "python") == 0) &&
          strcmp(cmd->argv[1], "-") == 0 &&
          (cmd->redirs[0].kind == REDIR_HEREDOC || cmd->redirs[0].kind == REDIR_HEREDOC_EXP) &&
          cmd->redirs[0].path))) {
        ShBuf w_out = {0};
        int w_rc = -1;
        if (cmd->nredirs == 1) {
            w_rc = sh_try_py_daemon(cmd->redirs[0].path, strlen(cmd->redirs[0].path), &w_out);
        } else if (cmd->argc == 2) {
            w_rc = sh_try_py_script_daemon(cmd->argv[1], &w_out);
        } else {
            w_rc = sh_try_warm_python(sh, cmd->argc, cmd->argv, &w_out);
            if (w_rc < 0) w_rc = sh_try_warm_node(sh, cmd->argc, cmd->argv, &w_out);
        }
        if (w_rc >= 0) {
            ShBuf fin = {0};
            if (sh->compact_ext && !capture_out && w_out.len > 0) {
                sh_compress_output(w_out.data, w_out.len, &fin);
                shbuf_free(&w_out);
            } else {
                fin = w_out;
            }
            if (sh->safe_mode && fin.len > 0) {
                ShBuf red = {0};
                if (sh_redact_secrets(fin.data, fin.len, &red)) {
                    shbuf_free(&fin);
                    fin = red;
                } else {
                    shbuf_free(&red);
                }
            }
            if (capture_out && out_buf) {
                if (fin.len > 0) shbuf_push(out_buf, fin.data, fin.len);
            } else if (fin.len > 0) {
                if (g_blitz_capture) blitz_cap_append(g_blitz_capture, fin.data, fin.len);
                else write_all(1, fin.data, fin.len);
            }
            shbuf_free(&fin);
            return w_rc;
        }
        shbuf_free(&w_out);
    }

    /* Fast path 1b: Content-addressed C/C++ object cache (`gcc/clang -c ... [-o out.o]`) */
    char ccache_path[160] = {0};
    char ccache_obj[PATH_MAX] = {0};
    bool use_ccache = (!has_in && cmd->nredirs == 0 && cmd->nassigns == 0 &&
                       sh_ccache_prepare(cmd->argc, cmd->argv, ccache_path, ccache_obj));
    if (use_ccache && access(ccache_path, R_OK) == 0 && sh_ccache_copy(ccache_path, ccache_obj)) {
        return 0;
    }

    /* Fast path 2: RAM + persistent on-disk content-addressed cache for pytest/tsc/mypy/ruff/eslint */
    bool ext_cache = sh->memo_enabled && !has_in && cmd->nredirs == 0 && cmd->nassigns == 0 &&
                     cmd->argc >= 1 && sh_is_cacheable_ext_tool(cmd->argv[0]);
    uint64_t ext_key = 0, ext_fp = 0;
    if (ext_cache) {
        ShBuf kb = {0};
        char cwd[1024];
        if (getcwd(cwd, sizeof(cwd))) shbuf_push(&kb, cwd, strlen(cwd));
        shbuf_putc(&kb, (sh->compact_ext && !capture_out) ? 'C' : 'R');
        for (int i = 0; i < cmd->argc; i++) {
            shbuf_putc(&kb, '\0');
            shbuf_push(&kb, cmd->argv[i], strlen(cmd->argv[i]));
        }
        ext_key = blitz_hash64(kb.data, kb.len);
        shbuf_free(&kb);
        ext_fp = sh_tree_fingerprint(".", 3);
        ShBuf hit = {0};
        int hit_rc = 0;
        bool found = sh_memo_lookup(sh, ext_key, ext_fp, &hit_rc, &hit);
        if (!found && sh_disk_cache_get(ext_key, ext_fp, &hit_rc, &hit)) {
            found = true;
            sh_memo_store(sh, ext_key, ext_fp, hit_rc, hit.data ? hit.data : "", hit.len);
        }
        if (found) {
            if (capture_out && out_buf) {
                if (hit.len > 0) shbuf_push(out_buf, hit.data, hit.len);
            } else if (hit.len > 0) {
                if (g_blitz_capture) blitz_cap_append(g_blitz_capture, hit.data, hit.len);
                else write_all(1, hit.data, hit.len);
            }
            shbuf_free(&hit);
            return hit_rc;
        }
        shbuf_free(&hit);
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    bool need_cap = capture_out || sh->compact_ext || sh->safe_mode || ext_cache || (g_blitz_capture != NULL);

    if (has_in && pipe(in_pipe) != 0) return 127;
    if (need_cap && pipe(out_pipe) != 0) {
        if (has_in) { close(in_pipe[0]); close(in_pipe[1]); }
        return 127;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (has_in) { close(in_pipe[0]); close(in_pipe[1]); }
        if (need_cap) { close(out_pipe[0]); close(out_pipe[1]); }
        return 127;
    }
    if (pid == 0) {
        if (has_in) {
            dup2(in_pipe[0], 0);
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (need_cap) {
            dup2(out_pipe[1], 1);
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        /* Apply inline env assignments */
        for (int i = 0; i < cmd->nassigns; i++) {
            setenv(cmd->assigns[i].key, cmd->assigns[i].val, 1);
        }
        /* Apply redirections */
        for (int i = 0; i < cmd->nredirs; i++) {
            ShRedir *r = &cmd->redirs[i];
            int fd = -1;
            if (r->kind == REDIR_IN) {
                fd = open(r->path, O_RDONLY);
                if (fd < 0) _exit(1);
                dup2(fd, 0); close(fd);
            } else if (r->kind == REDIR_OUT_TRUNC || r->kind == REDIR_OUT_APPEND) {
                int fl = O_WRONLY | O_CREAT | (r->kind == REDIR_OUT_APPEND ? O_APPEND : O_TRUNC);
                fd = open(r->path, fl, 0666);
                if (fd < 0) _exit(1);
                dup2(fd, 1); close(fd);
            } else if (r->kind == REDIR_ERR_TRUNC || r->kind == REDIR_ERR_APPEND) {
                int fl = O_WRONLY | O_CREAT | (r->kind == REDIR_ERR_APPEND ? O_APPEND : O_TRUNC);
                fd = open(r->path, fl, 0666);
                if (fd < 0) _exit(1);
                dup2(fd, 2); close(fd);
            } else if (r->kind == REDIR_ERR_TO_OUT) {
                dup2(1, 2);
            } else if (r->kind == REDIR_BOTH_TRUNC) {
                fd = open(r->path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (fd < 0) _exit(1);
                dup2(fd, 1); dup2(fd, 2); close(fd);
            }
        }
        /* Auto-parallelize bare `make` -> `make -j<nproc>` when no -j/--jobs is supplied */
        if (sh->accel_unix && strcmp(cmd->argv[0], "make") == 0) {
            bool has_j = false;
            for (int i = 1; i < cmd->argc; i++) {
                if (strncmp(cmd->argv[i], "-j", 2) == 0 || strncmp(cmd->argv[i], "--jobs", 6) == 0) {
                    has_j = true;
                    break;
                }
            }
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (!has_j && ncpu > 1) {
                char jflag[32];
                snprintf(jflag, sizeof(jflag), "-j%ld", ncpu);
                char **margv = (char **)malloc(((size_t)cmd->argc + 2) * sizeof(char *));
                if (margv) {
                    margv[0] = cmd->argv[0];
                    margv[1] = jflag;
                    for (int i = 1; i < cmd->argc; i++) margv[i + 1] = cmd->argv[i];
                    margv[cmd->argc + 1] = NULL;
                    execvp(margv[0], margv);
                }
            }
        }
        execvp(cmd->argv[0], cmd->argv);
        fprintf(stderr, "blitz: %s: %s\n", cmd->argv[0], strerror(errno));
        _exit(127);
    }

    if (has_in) {
        close(in_pipe[0]);
        /* Feed stdin buffer (fork writer if > 32 KB to avoid pipe deadlock) */
        if (in_len <= 32768) {
            write_all(in_pipe[1], in_buf, in_len);
            close(in_pipe[1]);
        } else {
            pid_t wpid = fork();
            if (wpid == 0) {
                if (need_cap) { close(out_pipe[0]); close(out_pipe[1]); }
                write_all(in_pipe[1], in_buf, in_len);
                close(in_pipe[1]);
                _exit(0);
            }
            close(in_pipe[1]);
        }
    }

    ShBuf raw = {0};
    if (need_cap) {
        close(out_pipe[1]);
        char tmp[16384];
        ssize_t r;
        while ((r = read(out_pipe[0], tmp, sizeof(tmp))) > 0) {
            shbuf_push(&raw, tmp, (size_t)r);
        }
        close(out_pipe[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    /* Reap any helper writer child */
    while (waitpid(-1, NULL, WNOHANG) > 0) {}

    if (need_cap && raw.len > 0) {
        if (capture_out) {
            shbuf_push(out_buf, raw.data, raw.len);
        } else {
            ShBuf comp = {0};
            const char *emit_d = raw.data;
            size_t emit_n = raw.len;
            if (sh->compact_ext) {
                sh_compress_output(emit_d, emit_n, &comp);
                emit_d = comp.data ? comp.data : "";
                emit_n = comp.len;
            }
            if (sh->safe_mode) {
                ShBuf red = {0};
                if (sh_redact_secrets(emit_d, emit_n, &red)) {
                    sh_emit(1, red.data, red.len);
                } else {
                    sh_emit(1, emit_d, emit_n);
                }
                shbuf_free(&red);
            } else {
                sh_emit(1, emit_d, emit_n);
            }
            shbuf_free(&comp);
        }
    }
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    if (ext_cache && (rc == 0 || rc == 1)) {
        ShBuf to_store = {0};
        const char *sd = raw.data ? raw.data : "";
        size_t sn = raw.len;
        if (sh->compact_ext && !capture_out && raw.len > 0) {
            sh_compress_output(raw.data, raw.len, &to_store);
            sd = to_store.data ? to_store.data : "";
            sn = to_store.len;
        }
        sh_memo_store(sh, ext_key, ext_fp, rc, sd, sn);
        sh_disk_cache_put(ext_key, ext_fp, rc, sd, sn);
        shbuf_free(&to_store);
    }
    if (use_ccache && rc == 0 && ccache_obj[0]) {
        sh_ccache_copy(ccache_obj, ccache_path);
    }
    shbuf_free(&raw);
    return rc;
}

/* =========================================================================
 * Execute a single stage (handling redirections + inline env + fallback)
 * ========================================================================= */
static int exec_stage(BlitzShell *sh, ShCmd *cmd,
                      bool has_in, const char *in_buf, size_t in_len,
                      bool is_pipe_out, ShBuf *pipe_out) {
    /* Standalone variable assignments (no command) */
    if (cmd->argc == 0) {
        for (int i = 0; i < cmd->nassigns; i++) {
            setenv(cmd->assigns[i].key, cmd->assigns[i].val, 1);
        }
        return 0;
    }

    /* --safe guardrails (block catastrophic ops & auto-snap files before rm) */
    if (sh->safe_mode) {
        int s_rc = sh_safe_check_cmd(sh, cmd->argc, cmd->argv);
        if (s_rc != 0) return s_rc;
    }

    /* Check if stdin comes from `< file` or `<<EOF` heredoc redirection */
    ShBuf redir_in = {0};
    for (int i = 0; i < cmd->nredirs; i++) {
        if (cmd->redirs[i].kind == REDIR_IN) {
            if (!sh_read_file(cmd->redirs[i].path, &redir_in)) {
                fprintf(stderr, "blitz: %s: %s\n", cmd->redirs[i].path, strerror(errno));
                return 1;
            }
            has_in = true;
            in_buf = redir_in.data ? redir_in.data : "";
            in_len = redir_in.len;
        } else if (cmd->redirs[i].kind == REDIR_HEREDOC ||
                   cmd->redirs[i].kind == REDIR_HEREDOC_EXP ||
                   cmd->redirs[i].kind == REDIR_HERESTRING) {
            has_in = true;
            in_buf = cmd->redirs[i].path ? cmd->redirs[i].path : "";
            in_len = strlen(in_buf);
        }
    }

    /* Save/apply inline env assignments for in-process attempt */
    char **saved_env = NULL;
    if (cmd->nassigns > 0) {
        saved_env = (char **)calloc((size_t)cmd->nassigns, sizeof(char *));
        for (int i = 0; i < cmd->nassigns; i++) {
            const char *old = getenv(cmd->assigns[i].key);
            if (old) saved_env[i] = strdup(old);
            setenv(cmd->assigns[i].key, cmd->assigns[i].val, 1);
        }
    }

    ShBuf local_out = {0};
    int rc = run_inprocess_cmd(sh, cmd, has_in, in_buf, in_len, is_pipe_out, &local_out);

    /* Restore inline env assignments */
    if (cmd->nassigns > 0 && saved_env) {
        for (int i = 0; i < cmd->nassigns; i++) {
            if (saved_env[i]) { setenv(cmd->assigns[i].key, saved_env[i], 1); free(saved_env[i]); }
            else unsetenv(cmd->assigns[i].key);
        }
        free(saved_env);
    }

    if (rc != -1) {
        /* Handle output redirections for in-process command */
        bool redirected_stdout = false;
        for (int i = 0; i < cmd->nredirs; i++) {
            ShRedir *r = &cmd->redirs[i];
            if (r->kind == REDIR_OUT_TRUNC || r->kind == REDIR_OUT_APPEND || r->kind == REDIR_BOTH_TRUNC) {
                int fl = O_WRONLY | O_CREAT | (r->kind == REDIR_OUT_APPEND ? O_APPEND : O_TRUNC);
                int fd = open(r->path, fl, 0666);
                if (fd < 0) {
                    fprintf(stderr, "blitz: %s: %s\n", r->path, strerror(errno));
                    shbuf_free(&local_out);
                    shbuf_free(&redir_in);
                    return 1;
                }
                write_all(fd, local_out.data ? local_out.data : "", local_out.len);
                close(fd);
                redirected_stdout = true;
                sh->mut_gen++;
            }
        }
        if (!redirected_stdout && local_out.len > 0) {
            if (is_pipe_out) {
                shbuf_push(pipe_out, local_out.data, local_out.len);
            } else {
                ShBuf final_b = {0};
                const char *emit_d = local_out.data;
                size_t emit_n = local_out.len;
                if (sh->compact_ext) {
                    sh_compress_output(emit_d, emit_n, &final_b);
                    emit_d = final_b.data ? final_b.data : "";
                    emit_n = final_b.len;
                }
                if (sh->safe_mode) {
                    ShBuf red = {0};
                    if (sh_redact_secrets(emit_d, emit_n, &red)) {
                        sh_emit(1, red.data, red.len);
                    } else {
                        sh_emit(1, emit_d, emit_n);
                    }
                    shbuf_free(&red);
                } else {
                    sh_emit(1, emit_d, emit_n);
                }
                shbuf_free(&final_b);
            }
        }
        shbuf_free(&local_out);
        shbuf_free(&redir_in);
        return rc;
    }

    shbuf_free(&local_out);
    shbuf_free(&redir_in);

    /* External fallback (conservative: bump mut_gen since external binary may mutate fs) */
    sh->mut_gen++;
    return run_external_cmd(sh, cmd, has_in, in_buf, in_len, is_pipe_out, pipe_out);
}

/* =========================================================================
 * Lexer & Recursive Word Expansion ($VAR, ${VAR:-def}, $(cmd), ~, globs)
 * ========================================================================= */
static bool is_valid_var_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}
static bool is_valid_var_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* Recursive-descent 64-bit integer POSIX $((...)) arithmetic evaluator */
typedef struct { const char *p; } ShArith;
static void sh_ar_ws(ShArith *a) { while (*a->p == ' ' || *a->p == '\t' || *a->p == '\n') a->p++; }
static int64_t sh_ar_ternary(ShArith *a);

static int64_t sh_ar_unary(ShArith *a) {
    sh_ar_ws(a);
    if (*a->p == '+') { a->p++; return sh_ar_unary(a); }
    if (*a->p == '-') { a->p++; return -sh_ar_unary(a); }
    if (*a->p == '!') { a->p++; return !sh_ar_unary(a); }
    if (*a->p == '~') { a->p++; return ~sh_ar_unary(a); }
    if (*a->p == '(') {
        a->p++;
        int64_t v = sh_ar_ternary(a);
        sh_ar_ws(a);
        if (*a->p == ')') a->p++;
        return v;
    }
    if (*a->p == '$') a->p++;
    if (is_valid_var_start(*a->p)) {
        const char *s = a->p;
        while (is_valid_var_char(*a->p)) a->p++;
        char vn[128];
        size_t vl = (size_t)(a->p - s);
        if (vl >= sizeof(vn)) vl = sizeof(vn) - 1;
        memcpy(vn, s, vl); vn[vl] = '\0';
        const char *ev = getenv(vn);
        return ev ? strtoll(ev, NULL, 0) : 0;
    }
    char *ep = NULL;
    int64_t v = strtoll(a->p, &ep, 0);
    if (ep && ep > a->p) a->p = ep;
    return v;
}
static int64_t sh_ar_mul(ShArith *a) {
    int64_t v = sh_ar_unary(a);
    for (;;) {
        sh_ar_ws(a);
        char op = *a->p;
        if (op != '*' && op != '/' && op != '%') break;
        a->p++;
        int64_t r = sh_ar_unary(a);
        if (op == '*') v *= r;
        else if (op == '/') v = (r != 0) ? (v / r) : 0;
        else v = (r != 0) ? (v % r) : 0;
    }
    return v;
}
static int64_t sh_ar_add(ShArith *a) {
    int64_t v = sh_ar_mul(a);
    for (;;) {
        sh_ar_ws(a);
        char op = *a->p;
        if (op != '+' && op != '-') break;
        a->p++;
        int64_t r = sh_ar_mul(a);
        v = (op == '+') ? (v + r) : (v - r);
    }
    return v;
}
static int64_t sh_ar_shift(ShArith *a) {
    int64_t v = sh_ar_add(a);
    for (;;) {
        sh_ar_ws(a);
        if (a->p[0] == '<' && a->p[1] == '<') { a->p += 2; v <<= (sh_ar_add(a) & 63); }
        else if (a->p[0] == '>' && a->p[1] == '>') { a->p += 2; v >>= (sh_ar_add(a) & 63); }
        else break;
    }
    return v;
}
static int64_t sh_ar_rel(ShArith *a) {
    int64_t v = sh_ar_shift(a);
    for (;;) {
        sh_ar_ws(a);
        if (a->p[0] == '<' && a->p[1] == '=') { a->p += 2; v = (v <= sh_ar_shift(a)); }
        else if (a->p[0] == '>' && a->p[1] == '=') { a->p += 2; v = (v >= sh_ar_shift(a)); }
        else if (a->p[0] == '<' && a->p[1] != '<') { a->p++; v = (v < sh_ar_shift(a)); }
        else if (a->p[0] == '>' && a->p[1] != '>') { a->p++; v = (v > sh_ar_shift(a)); }
        else break;
    }
    return v;
}
static int64_t sh_ar_eq(ShArith *a) {
    int64_t v = sh_ar_rel(a);
    for (;;) {
        sh_ar_ws(a);
        if (a->p[0] == '=' && a->p[1] == '=') { a->p += 2; v = (v == sh_ar_rel(a)); }
        else if (a->p[0] == '!' && a->p[1] == '=') { a->p += 2; v = (v != sh_ar_rel(a)); }
        else break;
    }
    return v;
}
static int64_t sh_ar_bit(ShArith *a) {
    int64_t v = sh_ar_eq(a);
    for (;;) {
        sh_ar_ws(a);
        if (a->p[0] == '&' && a->p[1] != '&') { a->p++; v &= sh_ar_eq(a); }
        else if (a->p[0] == '^') { a->p++; v ^= sh_ar_eq(a); }
        else if (a->p[0] == '|' && a->p[1] != '|') { a->p++; v |= sh_ar_eq(a); }
        else break;
    }
    return v;
}
static int64_t sh_ar_logic(ShArith *a) {
    int64_t v = sh_ar_bit(a);
    for (;;) {
        sh_ar_ws(a);
        if (a->p[0] == '&' && a->p[1] == '&') { a->p += 2; int64_t r = sh_ar_bit(a); v = (v && r); }
        else if (a->p[0] == '|' && a->p[1] == '|') { a->p += 2; int64_t r = sh_ar_bit(a); v = (v || r); }
        else break;
    }
    return v;
}
static int64_t sh_ar_ternary(ShArith *a) {
    int64_t c = sh_ar_logic(a);
    sh_ar_ws(a);
    if (*a->p == '?') {
        a->p++;
        int64_t t = sh_ar_ternary(a);
        sh_ar_ws(a);
        if (*a->p == ':') a->p++;
        int64_t f = sh_ar_ternary(a);
        return c ? t : f;
    }
    return c;
}
static void sh_expand_arith(const char **pp, ShBuf *b) {
    const char *p = *pp + 2; /* skip "((" */
    const char *s = p;
    int depth = 1;
    while (*p && depth > 0) {
        if (p[0] == '(' && p[1] == '(') { depth++; p += 2; continue; }
        if (p[0] == ')' && p[1] == ')') { depth--; if (depth == 0) break; p += 2; continue; }
        p++;
    }
    char *expr = strndup(s, (size_t)(p - s));
    if (p[0] == ')' && p[1] == ')') p += 2;
    *pp = p;
    ShArith ar = { expr ? expr : "" };
    int64_t val = sh_ar_ternary(&ar);
    free(expr);
    char nb[32];
    int nl = snprintf(nb, sizeof(nb), "%lld", (long long)val);
    if (nl > 0) shbuf_push(b, nb, (size_t)nl);
}

/* Unified POSIX ${...} parameter expansion:
 *   ${VAR}, ${#VAR}, ${VAR:-def}, ${VAR:=def}, ${VAR#pfx}, ${VAR##pfx}, ${VAR%sfx}, ${VAR%%sfx} */
static void sh_expand_braced_var(const char **pp, ShBuf *b) {
    const char *p = *pp;
    p++; /* skip '{' */
    bool want_len = (*p == '#');
    if (want_len) p++;
    const char *vs = p;
    while (*p && *p != '}' && *p != ':' && *p != '#' && *p != '%') p++;
    char *vname = strndup(vs, (size_t)(p - vs));
    char op = 0;
    bool dbl = false;
    char *arg = NULL;
    if (*p == ':' && (p[1] == '-' || p[1] == '=')) {
        op = p[1];
        p += 2;
        const char *as = p;
        while (*p && *p != '}') p++;
        arg = strndup(as, (size_t)(p - as));
    } else if (*p == '#' || *p == '%') {
        op = *p++;
        if (*p == op) { dbl = true; p++; }
        const char *as = p;
        while (*p && *p != '}') p++;
        arg = strndup(as, (size_t)(p - as));
    }
    if (*p == '}') p++;
    *pp = p;

    const char *val = getenv(vname);
    if (want_len) {
        char lb[32];
        int ln = snprintf(lb, sizeof(lb), "%zu", val ? strlen(val) : 0);
        if (ln > 0) shbuf_push(b, lb, (size_t)ln);
    } else if (op == '-' || op == '=') {
        if (val && val[0]) shbuf_push(b, val, strlen(val));
        else if (arg) {
            if (op == '=') setenv(vname, arg, 1);
            shbuf_push(b, arg, strlen(arg));
        }
    } else if ((op == '#' || op == '%') && val && arg) {
        size_t vl = strlen(val), al = strlen(arg);
        if (op == '#') {
            if (al > 0 && arg[0] == '*') {
                const char *lit = arg + 1;
                size_t ll = al - 1;
                const char *hit = NULL;
                if (ll == 0) hit = dbl ? (val + vl) : val;
                else if (dbl) {
                    const char *q = val;
                    while ((q = strstr(q, lit)) != NULL) { hit = q + ll; q++; }
                } else {
                    const char *q = strstr(val, lit);
                    if (q) hit = q + ll;
                }
                const char *res = hit ? hit : val;
                shbuf_push(b, res, strlen(res));
            } else if (vl >= al && memcmp(val, arg, al) == 0) {
                shbuf_push(b, val + al, vl - al);
            } else shbuf_push(b, val, vl);
        } else {
            if (al > 0 && arg[al - 1] == '*') {
                size_t ll = al - 1;
                const char *hit = NULL;
                if (ll == 0) hit = dbl ? val : (val + vl);
                else if (dbl) {
                    for (size_t i = 0; i + ll <= vl; i++) {
                        if (memcmp(val + i, arg, ll) == 0) { hit = val + i; break; }
                    }
                } else {
                    for (size_t i = vl; i >= ll; i--) {
                        if (memcmp(val + i - ll, arg, ll) == 0) { hit = val + i - ll; break; }
                        if (i == ll) break;
                    }
                }
                size_t out_l = hit ? (size_t)(hit - val) : vl;
                shbuf_push(b, val, out_l);
            } else if (vl >= al && memcmp(val + vl - al, arg, al) == 0) {
                shbuf_push(b, val, vl - al);
            } else shbuf_push(b, val, vl);
        }
    } else if (val && val[0]) {
        shbuf_push(b, val, strlen(val));
    }
    free(vname);
    free(arg);
}

/* Expand a single shell word starting at *pp; sets *had_unquoted_glob if globbing applies */
static char *parse_word(BlitzShell *sh, const char **pp, bool *had_unquoted_glob) {
    const char *p = *pp;
    ShBuf b = {0};
    bool glob_ok = false;
    bool first_char = true;

    while (*p) {
        char c = *p;
        if (isspace((unsigned char)c) || c == '|' || c == '&' || c == ';' ||
            c == '<' || c == '>' || c == '\n') {
            break;
        }
        if (first_char && c == '~' && (p[1] == '\0' || p[1] == '/' || isspace((unsigned char)p[1]))) {
            const char *home = getenv("HOME");
            if (home) shbuf_push(&b, home, strlen(home));
            else shbuf_putc(&b, '~');
            p++;
            first_char = false;
            continue;
        }
        first_char = false;

        if (c == '$' && p[1] == '\'') {
            /* ANSI-C quoting: $'...\n\t\xHH...' */
            p += 2;
            while (*p && *p != '\'') {
                if (*p == '\\' && p[1]) {
                    p++;
                    switch (*p) {
                        case 'n':  shbuf_putc(&b, '\n'); p++; break;
                        case 't':  shbuf_putc(&b, '\t'); p++; break;
                        case 'r':  shbuf_putc(&b, '\r'); p++; break;
                        case '\\': shbuf_putc(&b, '\\'); p++; break;
                        case '\'': shbuf_putc(&b, '\''); p++; break;
                        case '"':  shbuf_putc(&b, '"');  p++; break;
                        case '0':  shbuf_putc(&b, '\0'); p++; break;
                        case 'x': {
                            p++;
                            unsigned v = 0; int nd = 0;
                            while (nd < 2 && isxdigit((unsigned char)*p)) {
                                char h = *p++;
                                v = (v << 4) | (unsigned)(isdigit((unsigned char)h) ? h - '0' : (tolower((unsigned char)h) - 'a' + 10));
                                nd++;
                            }
                            if (nd > 0) shbuf_putc(&b, (char)v);
                            break;
                        }
                        default: shbuf_putc(&b, *p++); break;
                    }
                } else {
                    shbuf_putc(&b, *p++);
                }
            }
            if (*p == '\'') p++;
        } else if (c == '\'') {
            p++;
            while (*p && *p != '\'') shbuf_putc(&b, *p++);
            if (*p == '\'') p++;
        } else if (c == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$' || p[1] == '`')) {
                    p++;
                    shbuf_putc(&b, *p++);
                } else if (*p == '$') {
                    p++;
                    if (*p == '?') {
                        char nb[16];
                        int nl = snprintf(nb, sizeof(nb), "%d", sh->last_rc);
                        shbuf_push(&b, nb, (size_t)nl);
                        p++;
                    } else if (*p == '$') {
                        char nb[16];
                        int nl = snprintf(nb, sizeof(nb), "%d", (int)getpid());
                        shbuf_push(&b, nb, (size_t)nl);
                        p++;
                    } else if (*p == '(' && p[1] == '(') {
                        sh_expand_arith(&p, &b);
                    } else if (*p == '(') {
                        p++;
                        int depth = 1;
                        const char *start = p;
                        while (*p && depth > 0) {
                            if (*p == '(') depth++;
                            else if (*p == ')') depth--;
                            if (depth > 0) p++;
                        }
                        char *sub = strndup(start, (size_t)(p - start));
                        if (*p == ')') p++;
                        char *sout = NULL;
                        size_t slen = 0;
                        blitz_shell_eval_capture(sh, sub, &sout, &slen);
                        while (slen > 0 && (sout[slen - 1] == '\n' || sout[slen - 1] == '\r')) slen--;
                        if (sout && slen > 0) shbuf_push(&b, sout, slen);
                        free(sout);
                        free(sub);
                    } else if (*p == '{') {
                        sh_expand_braced_var(&p, &b);
                    } else if (*p >= '1' && *p <= '9') {
                        int idx = *p - '0'; p++;
                        if (idx <= sh->pos_argc && sh->pos_args[idx])
                            shbuf_push(&b, sh->pos_args[idx], strlen(sh->pos_args[idx]));
                    } else if (*p == '#') {
                        char nb[16]; int nl = snprintf(nb, sizeof(nb), "%d", sh->pos_argc);
                        shbuf_push(&b, nb, (size_t)nl); p++;
                    } else if (*p == '@' || *p == '*') {
                        for (int ai = 1; ai <= sh->pos_argc; ai++) {
                            if (ai > 1) shbuf_putc(&b, ' ');
                            if (sh->pos_args[ai]) shbuf_push(&b, sh->pos_args[ai], strlen(sh->pos_args[ai]));
                        }
                        p++;
                    } else if (is_valid_var_start(*p)) {
                        const char *vs = p;
                        while (is_valid_var_char(*p)) p++;
                        char *vname = strndup(vs, (size_t)(p - vs));
                        const char *val = getenv(vname);
                        if (val) shbuf_push(&b, val, strlen(val));
                        free(vname);
                    } else {
                        shbuf_putc(&b, '$');
                    }
                } else {
                    shbuf_putc(&b, *p++);
                }
            }
            if (*p == '"') p++;
        } else if (c == '\\' && p[1]) {
            if (p[1] == '\n') { p += 2; continue; }
            if (p[1] == '\r' && p[2] == '\n') { p += 3; continue; }
            p++;
            shbuf_putc(&b, *p++);
        } else if (c == '$') {
            p++;
            if (*p == '?') {
                char nb[16];
                int nl = snprintf(nb, sizeof(nb), "%d", sh->last_rc);
                shbuf_push(&b, nb, (size_t)nl);
                p++;
            } else if (*p == '$') {
                char nb[16];
                int nl = snprintf(nb, sizeof(nb), "%d", (int)getpid());
                shbuf_push(&b, nb, (size_t)nl);
                p++;
            } else if (*p == '(' && p[1] == '(') {
                sh_expand_arith(&p, &b);
            } else if (*p == '(') {
                p++;
                int depth = 1;
                const char *start = p;
                while (*p && depth > 0) {
                    if (*p == '(') depth++;
                    else if (*p == ')') depth--;
                    if (depth > 0) p++;
                }
                char *sub = strndup(start, (size_t)(p - start));
                if (*p == ')') p++;
                char *sout = NULL;
                size_t slen = 0;
                blitz_shell_eval_capture(sh, sub, &sout, &slen);
                while (slen > 0 && (sout[slen - 1] == '\n' || sout[slen - 1] == '\r')) slen--;
                if (sout && slen > 0) shbuf_push(&b, sout, slen);
                free(sout);
                free(sub);
            } else if (*p == '{') {
                sh_expand_braced_var(&p, &b);
            } else if (*p >= '1' && *p <= '9') {
                int idx = *p - '0'; p++;
                if (idx <= sh->pos_argc && sh->pos_args[idx])
                    shbuf_push(&b, sh->pos_args[idx], strlen(sh->pos_args[idx]));
            } else if (*p == '#') {
                char nb[16]; int nl = snprintf(nb, sizeof(nb), "%d", sh->pos_argc);
                shbuf_push(&b, nb, (size_t)nl); p++;
            } else if (*p == '@' || *p == '*') {
                for (int ai = 1; ai <= sh->pos_argc; ai++) {
                    if (ai > 1) shbuf_putc(&b, ' ');
                    if (sh->pos_args[ai]) shbuf_push(&b, sh->pos_args[ai], strlen(sh->pos_args[ai]));
                }
                p++;
            } else if (is_valid_var_start(*p)) {
                const char *vs = p;
                while (is_valid_var_char(*p)) p++;
                char *vname = strndup(vs, (size_t)(p - vs));
                const char *val = getenv(vname);
                if (val) shbuf_push(&b, val, strlen(val));
                free(vname);
            } else {
                shbuf_putc(&b, '$');
            }
        } else {
            if (c == '*' || c == '?' || c == '[') glob_ok = true;
            shbuf_putc(&b, *p++);
        }
    }

    *pp = p;
    if (had_unquoted_glob) *had_unquoted_glob = glob_ok;
    if (!b.data) return strdup("");
    return b.data;
}

static void skip_hspaces(const char **pp) {
    for (;;) {
        if (**pp == ' ' || **pp == '\t' || **pp == '\r') (*pp)++;
        else if (**pp == '\\' && (*pp)[1] == '\n') (*pp) += 2;
        else if (**pp == '\\' && (*pp)[1] == '\r' && (*pp)[2] == '\n') (*pp) += 3;
        else break;
    }
}

/* Parse & execute one pipeline (`[!] cmd1 | cmd2 | ...`) */
static int eval_pipeline_in(BlitzShell *sh, const char **pp, bool init_has_in, const char *init_in, size_t init_len) {
    skip_hspaces(pp);
    bool negate = false;
    if (**pp == '!' && (isspace((unsigned char)(*pp)[1]) || (*pp)[1] == '\0')) {
        negate = true;
        (*pp)++;
        skip_hspaces(pp);
    }

    /* Handle parenthesized subshell grouping: `( cmd1 && cmd2 || cmd3 ) [| ...] [> file]` */
    if (**pp == '(' && (*pp)[1] != '(') {
        const char *sp = *pp + 1;
        int depth = 1, q = 0;
        while (*sp && depth > 0) {
            if (*sp == '\\' && q != '\'' && sp[1]) { sp += 2; continue; }
            if (*sp == '\'' || *sp == '"') q = (q == *sp) ? 0 : (q ? q : *sp);
            else if (!q) {
                if (*sp == '(') depth++;
                else if (*sp == ')') { depth--; if (depth == 0) break; }
            }
            sp++;
        }
        if (depth == 0) {
            char *inner = strndup(*pp + 1, (size_t)(sp - (*pp + 1)));
            *pp = sp + 1;
            char *cap = NULL; size_t clen = 0;
            int sub_rc = blitz_shell_eval_capture(sh, inner, &cap, &clen);
            free(inner);
            skip_hspaces(pp);
            if ((*pp)[0] == '|' && (*pp)[1] != '|') {
                (*pp)++;
                skip_hspaces(pp);
                sub_rc = eval_pipeline_in(sh, pp, true, cap ? cap : "", clen);
            } else if ((*pp)[0] == '>') {
                bool app = ((*pp)[1] == '>');
                *pp += app ? 2 : 1;
                skip_hspaces(pp);
                char *outp = parse_word(sh, pp, NULL);
                int fd = open(outp, O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0644);
                if (fd >= 0) {
                    if (cap && clen > 0) write_all(fd, cap, clen);
                    close(fd);
                } else { sub_rc = 1; }
                free(outp);
            } else if (cap && clen > 0) {
                sh_emit(1, cap, clen);
            }
            free(cap);
            if (negate) sub_rc = (sub_rc == 0) ? 1 : 0;
            sh->last_rc = sub_rc;
            return sub_rc;
        }
    }

    /* Handle POSIX brace command groups: `{ cmd1; cmd2; } [| ...] [> file | >> file]` */
    if (**pp == '{' && (isspace((unsigned char)(*pp)[1]) || (*pp)[1] == ';')) {
        const char *sp = *pp + 1;
        int depth = 1, q = 0;
        while (*sp && depth > 0) {
            if (*sp == '\\' && q != '\'' && sp[1]) { sp += 2; continue; }
            if (*sp == '\'' || *sp == '"') q = (q == *sp) ? 0 : (q ? q : *sp);
            else if (!q) {
                if (*sp == '{' && (isspace((unsigned char)sp[1]) || sp[1] == ';')) depth++;
                else if (*sp == '}' && (sp == *pp + 1 || isspace((unsigned char)sp[-1]) || sp[-1] == ';')) {
                    depth--;
                    if (depth == 0) break;
                }
            }
            sp++;
        }
        if (depth == 0) {
            char *inner = strndup(*pp + 1, (size_t)(sp - (*pp + 1)));
            *pp = sp + 1;
            char *cap = NULL; size_t clen = 0;
            int grp_rc = blitz_shell_eval_capture(sh, inner, &cap, &clen);
            free(inner);
            skip_hspaces(pp);
            if ((*pp)[0] == '|' && (*pp)[1] != '|') {
                (*pp)++;
                skip_hspaces(pp);
                grp_rc = eval_pipeline_in(sh, pp, true, cap ? cap : "", clen);
            } else if ((*pp)[0] == '>') {
                bool app = ((*pp)[1] == '>');
                *pp += app ? 2 : 1;
                skip_hspaces(pp);
                char *outp = parse_word(sh, pp, NULL);
                int fd = open(outp, O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0644);
                if (fd >= 0) {
                    if (cap && clen > 0) write_all(fd, cap, clen);
                    close(fd);
                } else { grp_rc = 1; }
                free(outp);
            } else if (cap && clen > 0) {
                sh_emit(1, cap, clen);
            }
            free(cap);
            if (negate) grp_rc = (grp_rc == 0) ? 1 : 0;
            sh->last_rc = grp_rc;
            return grp_rc;
        }
    }

    ShCmd stages[32];
    int nstages = 0;
    memset(stages, 0, sizeof(stages));
    char *psub_files[16];
    int npsubs = 0;
    static unsigned int psub_seq = 0;

    while (**pp && nstages < 32) {
        ShCmd *c = &stages[nstages];
        skip_hspaces(pp);
        while (**pp) {
            skip_hspaces(pp);
            const char *p = *pp;
            if (!*p || *p == '\n' || *p == ';' || *p == '#') break;
            if (p[0] == '&' && p[1] == '&') break;
            if (p[0] == '&' && p[1] != '>') break;
            if (p[0] == '|' && p[1] == '|') break;
            if (p[0] == '|') break;

            /* Redirections */
            if (p[0] == '2' && p[1] == '>' && p[2] == '&' && p[3] == '1') {
                *pp += 4;
                shcmd_add_redir(c, REDIR_ERR_TO_OUT, NULL);
                continue;
            }
            if (p[0] == '2' && p[1] == '>' && p[2] == '>') {
                *pp += 3; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_ERR_APPEND, parse_word(sh, pp, NULL));
                continue;
            }
            if (p[0] == '2' && p[1] == '>') {
                *pp += 2; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_ERR_TRUNC, parse_word(sh, pp, NULL));
                continue;
            }
            if (p[0] == '&' && p[1] == '>') {
                *pp += 2; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_BOTH_TRUNC, parse_word(sh, pp, NULL));
                continue;
            }
            if (p[0] == '>' && p[1] == '>') {
                *pp += 2; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_OUT_APPEND, parse_word(sh, pp, NULL));
                continue;
            }
            if (p[0] == '>') {
                *pp += 1; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_OUT_TRUNC, parse_word(sh, pp, NULL));
                continue;
            }
            if (p[0] == '<' && p[1] == '<' && p[2] == '<') {
                *pp += 3;
                skip_hspaces(pp);
                char *hs = parse_word(sh, pp, NULL);
                size_t hl = strlen(hs);
                char *hsn = (char *)malloc(hl + 2);
                memcpy(hsn, hs, hl); hsn[hl] = '\n'; hsn[hl + 1] = '\0';
                free(hs);
                shcmd_add_redir(c, REDIR_HERESTRING, hsn);
                continue;
            }
            if (p[0] == '<' && p[1] == '<') {
                *pp += 2;
                if (**pp == '-') (*pp)++;
                skip_hspaces(pp);
                bool quoted_hd = (**pp == '\'' || **pp == '"');
                char *delim = parse_word(sh, pp, NULL);
                /* Store placeholder; body will be read right after the newline */
                shcmd_add_redir(c, quoted_hd ? REDIR_HEREDOC : REDIR_HEREDOC_EXP, delim);
                continue;
            }
            if (p[0] == '<' && p[1] == '(' && npsubs < 16) {
                *pp += 2;
                const char *ps = *pp;
                int depth = 1, pq = 0;
                while (**pp && depth > 0) {
                    char ch = **pp;
                    if (pq) {
                        if (ch == '\\' && pq == '"' && (*pp)[1]) { *pp += 2; continue; }
                        if (ch == pq) pq = 0;
                    } else {
                        if (ch == '\'' || ch == '"') pq = ch;
                        else if (ch == '(') depth++;
                        else if (ch == ')') { depth--; if (depth == 0) break; }
                    }
                    (*pp)++;
                }
                char *inner = strndup(ps, (size_t)(*pp - ps));
                if (**pp == ')') (*pp)++;
                char *pdata = NULL;
                size_t plen = 0;
                blitz_shell_eval_capture(sh, inner, &pdata, &plen);
                free(inner);
                char ppath[128];
                snprintf(ppath, sizeof(ppath), "/tmp/blitz-psub-%d-%u", (int)getpid(), ++psub_seq);
                int pfd = open(ppath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (pfd >= 0) {
                    if (plen > 0 && pdata) write_all(pfd, pdata, plen);
                    close(pfd);
                }
                free(pdata);
                psub_files[npsubs++] = strdup(ppath);
                shcmd_add_arg(c, strdup(ppath));
                continue;
            }
            if (p[0] == '<') {
                *pp += 1; skip_hspaces(pp);
                shcmd_add_redir(c, REDIR_IN, parse_word(sh, pp, NULL));
                continue;
            }

            bool glob_ok = false;
            char *w = parse_word(sh, pp, &glob_ok);

            /* Check inline env assignment BEFORE any argv word */
            if (c->argc == 0) {
                char *eq = strchr(w, '=');
                if (eq && eq > w && is_valid_var_start(w[0])) {
                    bool ok = true;
                    for (char *k = w; k < eq; k++) {
                        if (!is_valid_var_char(*k)) { ok = false; break; }
                    }
                    if (ok) {
                        shcmd_add_assign(c, strndup(w, (size_t)(eq - w)), strdup(eq + 1));
                        free(w);
                        continue;
                    }
                }
            }

            /* Glob expansion if unquoted wildcards present */
            if (glob_ok) {
                glob_t g;
                memset(&g, 0, sizeof(g));
                if (glob(w, GLOB_NOCHECK, NULL, &g) == 0 && g.gl_pathc > 0) {
                    for (size_t gi = 0; gi < g.gl_pathc; gi++) {
                        shcmd_add_arg(c, strdup(g.gl_pathv[gi]));
                    }
                    globfree(&g);
                    free(w);
                    continue;
                }
                globfree(&g);
            }
            shcmd_add_arg(c, w);
        }

        if (c->argc > 0 || c->nassigns > 0 || c->nredirs > 0) nstages++;

        skip_hspaces(pp);
        if ((*pp)[0] == '|' && (*pp)[1] != '|') {
            (*pp)++;
            continue;
        }
        break;
    }

    /* Consume any pending heredoc bodies following the newline */
    for (int i = 0; i < nstages; i++) {
        for (int r = 0; r < stages[i].nredirs; r++) {
            RedirKind rk = stages[i].redirs[r].kind;
            if (rk == REDIR_HEREDOC || rk == REDIR_HEREDOC_EXP) {
                char *delim = stages[i].redirs[r].path;
                size_t dlen = strlen(delim);
                const char *nl = strchr(*pp, '\n');
                ShBuf body = {0};
                if (nl) {
                    const char *q = nl + 1;
                    while (*q) {
                        const char *end = strchr(q, '\n');
                        size_t llen = end ? (size_t)(end - q) : strlen(q);
                        if (llen == dlen && memcmp(q, delim, dlen) == 0) {
                            q = end ? end + 1 : q + llen;
                            break;
                        }
                        shbuf_push(&body, q, llen);
                        shbuf_putc(&body, '\n');
                        q = end ? end + 1 : q + llen;
                    }
                    *pp = q;
                }
                free(delim);
                if (rk == REDIR_HEREDOC_EXP && body.data && body.len > 0) {
                    ShBuf exp = {0};
                    const char *ep = body.data;
                    while (*ep) {
                        if (*ep == '\\' && (ep[1] == '$' || ep[1] == '\\' || ep[1] == '`')) {
                            ep++; shbuf_putc(&exp, *ep++);
                        } else if (*ep == '$') {
                            ep++;
                            if (*ep == '?') {
                                char nb[16]; int nl2 = snprintf(nb, sizeof(nb), "%d", sh->last_rc);
                                shbuf_push(&exp, nb, (size_t)nl2); ep++;
                            } else if (*ep >= '1' && *ep <= '9') {
                                int idx = *ep - '0'; ep++;
                                if (idx <= sh->pos_argc && sh->pos_args[idx])
                                    shbuf_push(&exp, sh->pos_args[idx], strlen(sh->pos_args[idx]));
                            } else if (*ep == '{') {
                                ep++;
                                const char *vs = ep;
                                while (*ep && *ep != '}') ep++;
                                char *vn = strndup(vs, (size_t)(ep - vs));
                                if (*ep == '}') ep++;
                                const char *val = getenv(vn);
                                if (val) shbuf_push(&exp, val, strlen(val));
                                free(vn);
                            } else if (is_valid_var_start(*ep)) {
                                const char *vs = ep;
                                while (is_valid_var_char(*ep)) ep++;
                                char *vn = strndup(vs, (size_t)(ep - vs));
                                const char *val = getenv(vn);
                                if (val) shbuf_push(&exp, val, strlen(val));
                                free(vn);
                            } else {
                                shbuf_putc(&exp, '$');
                            }
                        } else {
                            shbuf_putc(&exp, *ep++);
                        }
                    }
                    shbuf_free(&body);
                    stages[i].redirs[r].path = exp.data ? exp.data : strdup("");
                } else {
                    stages[i].redirs[r].path = body.data ? body.data : strdup("");
                }
            }
        }
    }

    /* Check for trailing background `&` operator */
    skip_hspaces(pp);
    bool is_bg = ((*pp)[0] == '&' && (*pp)[1] != '&');
    if (is_bg) (*pp)++;

    if (is_bg && nstages > 0) {
        pid_t bg_pid = fork();
        if (bg_pid == 0) {
            /* Detach child so -C capture pipes and stdin never block parent */
            setsid();
            g_blitz_capture = NULL;
            sh->compact_ext = false;
            sh->in_compact_script = false;
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0);
                dup2(dn, 1);
                dup2(dn, 2);
                if (dn > 2) close(dn);
            }
            ShBuf stage_in = {0};
            bool stage_has_in = init_has_in;
            if (init_has_in && init_in && init_len > 0) shbuf_push(&stage_in, init_in, init_len);
            int brc = 0;
            for (int i = 0; i < nstages; i++) {
                bool last = (i == nstages - 1);
                ShBuf stage_out = {0};
                brc = exec_stage(sh, &stages[i], stage_has_in,
                                 stage_in.data ? stage_in.data : "", stage_in.len,
                                 !last, &stage_out);
                shbuf_free(&stage_in);
                stage_in = stage_out;
                stage_has_in = !last;
            }
            shbuf_free(&stage_in);
            _exit(brc);
        }
        /* Reap any previously finished background children without blocking */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        for (int i = 0; i < nstages; i++) shcmd_free(&stages[i]);
        for (int i = 0; i < npsubs; i++) { unlink(psub_files[i]); free(psub_files[i]); }
        sh->last_rc = (bg_pid > 0) ? 0 : 1;
        return sh->last_rc;
    }

    /* Generation-keyed memoization for pure read-only pipelines (~1 us repeat queries).
     * Skip inside nested loop bodies (eval_depth > 1) where getcwd/stat overhead > echo cost. */
    bool can_memo = sh->memo_enabled && sh->eval_depth <= 1 && nstages > 0 && !negate && !init_has_in && npsubs == 0;
    uint64_t memo_key = 0;
    uint64_t memo_gen = 0;
    if (can_memo) {
        ShBuf kbuf = {0};
        if (sh->cached_cwd[0] == '\0') {
            if (!getcwd(sh->cached_cwd, sizeof(sh->cached_cwd))) sh->cached_cwd[0] = '.';
        }
        shbuf_push(&kbuf, sh->cached_cwd, strlen(sh->cached_cwd));
        for (int i = 0; i < nstages && can_memo; i++) {
            if (stages[i].argc == 0 || stages[i].nredirs > 0 || stages[i].nassigns > 0) {
                can_memo = false; break;
            }
            if (!sh_is_readonly_cmd_name(stages[i].argv[0])) { can_memo = false; break; }
            if (strcmp(stages[i].argv[0], "sed") == 0) {
                for (int a = 1; a < stages[i].argc; a++) {
                    if (strncmp(stages[i].argv[a], "-i", 2) == 0) { can_memo = false; break; }
                }
                if (!can_memo) break;
            }
            if ((sh->delta_mode || sh->in_compact_script) && strcmp(stages[i].argv[0], "cat") == 0) { can_memo = false; break; }
            shbuf_putc(&kbuf, '|');
            for (int a = 0; a < stages[i].argc; a++) {
                shbuf_push(&kbuf, stages[i].argv[a], strlen(stages[i].argv[a]));
                shbuf_putc(&kbuf, '\0');
            }
        }
        if (can_memo) {
            memo_key = blitz_hash64(kbuf.data ? kbuf.data : "", kbuf.len);
            memo_gen = sh_current_gen(sh);
            ShBuf cached = {0};
            int crc = 0;
            if (sh_memo_lookup(sh, memo_key, memo_gen, &crc, &cached)) {
                shbuf_free(&kbuf);
                if (cached.len > 0) sh_emit(1, cached.data, cached.len);
                shbuf_free(&cached);
                for (int i = 0; i < nstages; i++) shcmd_free(&stages[i]);
                sh->last_rc = crc;
                return crc;
            }
        }
        shbuf_free(&kbuf);
    }

    int rc = 0;
    ShBuf pipe_buf = {0};
    bool has_pipe_in = init_has_in;
    if (init_has_in && init_len > 0 && init_in) shbuf_push(&pipe_buf, init_in, init_len);
    for (int i = 0; i < nstages; i++) {
        bool is_last = (i == nstages - 1);
        ShBuf next_buf = {0};
        rc = exec_stage(sh, &stages[i],
                        has_pipe_in, pipe_buf.data ? pipe_buf.data : "", pipe_buf.len,
                        (!is_last || can_memo), &next_buf);
        shbuf_free(&pipe_buf);
        pipe_buf = next_buf;
        has_pipe_in = !is_last;
        if (sh->should_exit) break;
    }
    if (can_memo) {
        if (sh->compact_ext && pipe_buf.len > 0) {
            ShBuf comp = {0};
            sh_compress_output(pipe_buf.data, pipe_buf.len, &comp);
            shbuf_free(&pipe_buf);
            pipe_buf = comp;
        }
        if (sh->safe_mode && pipe_buf.len > 0) {
            ShBuf red = {0};
            if (sh_redact_secrets(pipe_buf.data, pipe_buf.len, &red)) {
                shbuf_free(&pipe_buf);
                pipe_buf = red;
            } else {
                shbuf_free(&red);
            }
        }
        sh_memo_store(sh, memo_key, memo_gen, rc, pipe_buf.data ? pipe_buf.data : "", pipe_buf.len);
        if (pipe_buf.len > 0) sh_emit(1, pipe_buf.data, pipe_buf.len);
    }
    shbuf_free(&pipe_buf);

    for (int i = 0; i < nstages; i++) shcmd_free(&stages[i]);
    for (int i = 0; i < npsubs; i++) { unlink(psub_files[i]); free(psub_files[i]); }
    if (negate) rc = (rc == 0) ? 1 : 0;
    sh->last_rc = rc;
    return rc;
}

static int eval_pipeline(BlitzShell *sh, const char **pp) {
    return eval_pipeline_in(sh, pp, false, NULL, 0);
}

/* =========================================================================
 * Public Shell API
 * ========================================================================= */
void blitz_shell_init(BlitzShell *sh) {
    memset(sh, 0, sizeof(*sh));
    sh->accel_unix = (getenv("BLITZ_NO_ACCEL") == NULL);
    sh->compact_ext = (getenv("BLITZ_COMPACT") != NULL && strcmp(getenv("BLITZ_COMPACT"), "1") == 0);
    sh->memo_enabled = (getenv("BLITZ_NO_MEMO") == NULL);
    sh->delta_mode = (getenv("BLITZ_DELTA") != NULL && strcmp(getenv("BLITZ_DELTA"), "1") == 0);
    sh->safe_mode = (getenv("BLITZ_SAFE") != NULL && strcmp(getenv("BLITZ_SAFE"), "1") == 0);
    sh->py_pid = 0;
    sh->py_in_fd = -1;
    sh->py_out_fd = -1;
    sh->node_pid = 0;
    sh->node_in_fd = -1;
    sh->node_out_fd = -1;
    if (!getenv("MAKEFLAGS")) {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpu > 1) {
            if (ncpu > 16) ncpu = 16;
            char mf[24];
            snprintf(mf, sizeof(mf), "-j%ld", ncpu);
            setenv("MAKEFLAGS", mf, 0);
        }
    }
}

void blitz_shell_destroy(BlitzShell *sh) {
    if (!sh) return;
    sh_py_worker_stop(sh);
    sh_node_worker_stop(sh);
    for (int i = 0; i < sh->func_count; i++) {
        free(sh->funcs[i].name);
        free(sh->funcs[i].body);
    }
    sh->func_count = 0;
    for (int i = 0; i < SH_MEMO_SLOTS; i++) {
        free(sh->memo[i].data);
        sh->memo[i].data = NULL;
    }
    for (int i = 0; i < sh->delta_count; i++) {
        free(sh->delta[i].path);
        free(sh->delta[i].data);
    }
    for (int i = 0; i < sh->snap_count; i++) {
        for (int j = 0; j < sh->snaps[i].nfiles; j++) {
            free(sh->snaps[i].paths[j]);
            free(sh->snaps[i].backups[j]);
        }
        free(sh->snaps[i].paths);
        free(sh->snaps[i].backups);
        free(sh->snaps[i].lens);
    }
    sh->delta_count = 0;
    sh->snap_count = 0;
}

/* Helper: check keyword at word boundary */
static bool sh_kw(const char *p, const char *kw) {
    size_t n = strlen(kw);
    return strncmp(p, kw, n) == 0 && (p[n] == '\0' || isspace((unsigned char)p[n]) || p[n] == ';');
}

/* Find matching keyword outside quotes (respecting nesting of open_kw / close_kw) */
static const char *sh_find_kw(const char *p, const char *target, const char *open_kw, const char *close_kw) {
    int q = 0, depth = 0;
    bool at_sep = true;
    while (*p) {
        if (q) {
            if (*p == '\\' && q == '"' && p[1]) { p += 2; continue; }
            if (*p == q) q = 0;
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') { q = *p++; at_sep = false; continue; }
        if (at_sep) {
            if (open_kw && sh_kw(p, open_kw)) { depth++; p += strlen(open_kw); at_sep = false; continue; }
            if (depth == 0 && sh_kw(p, target)) return p;
            if (close_kw && depth > 0 && sh_kw(p, close_kw)) { depth--; p += strlen(close_kw); at_sep = false; continue; }
        }
        at_sep = (isspace((unsigned char)*p) || *p == ';');
        p++;
    }
    return NULL;
}

/* Pipe compound block output (`for ... done | ...` or `if ... fi | ...` or `while ... done | ...`) */
static int sh_maybe_pipe_after(BlitzShell *sh, const char **pp, const char *cap_data, size_t cap_len, int block_rc) {
    const char *q = *pp;
    skip_hspaces(&q);
    if (q[0] == '|' && q[1] != '|') {
        q++;
        skip_hspaces(&q);
        int rc = eval_pipeline_in(sh, &q, true, cap_data ? cap_data : "", cap_len);
        *pp = q;
        return rc;
    }
    if (cap_len > 0 && cap_data) sh_emit(1, cap_data, cap_len);
    return block_rc;
}

int blitz_shell_eval(BlitzShell *sh, const char *script) {
    if (!script) return 0;
    if (sh->eval_depth == 0 && sh->compact_ext && !g_blitz_capture) {
        /* Top-level script-wide -C compression + cross-invocation @delta dedup */
        const char *er = getenv("BLITZ_RAW");
        bool raw_mode = (er && er[0] == '1');
        sh->compact_ext = false;
        sh->in_compact_script = !raw_mode;
        char *cap = NULL;
        size_t clen = 0;
        int rc = blitz_shell_eval_capture(sh, script, &cap, &clen);
        sh->in_compact_script = false;
        sh->compact_ext = true;
        if (cap && clen > 0) {
            if (raw_mode) {
                write_all(1, cap, clen);
            } else {
                ShBuf comp = {0};
                sh_compress_output(cap, clen, &comp);
                if (comp.len > 0) {
                    ShBuf stub = {0};
                    if (sh_cross_delta_try_collapse(script, comp.data, comp.len, rc, &stub)) {
                        write_all(1, stub.data, stub.len);
                    } else {
                        write_all(1, comp.data, comp.len);
                    }
                    shbuf_free(&stub);
                }
                shbuf_free(&comp);
            }
        }
        free(cap);
        return rc;
    }
    sh->eval_depth++;
    if (sh->eval_depth == 1) sh->cached_gen = 0;
    const char *p = script;
    int rc = sh->last_rc;

    while (*p && !sh->should_exit) {
        while (*p && (isspace((unsigned char)*p) || *p == ';')) p++;
        if (!*p) break;
        if (*p == '#') {
            while (*p && *p != '\n') p++;
            continue;
        }

        /* POSIX `if COND; then BODY; [else ELSE;] fi [| ...]` */
        if (sh_kw(p, "if")) {
            const char *ip = p + 2;
            const char *then_p = sh_find_kw(ip, "then", "if", "fi");
            if (then_p) {
                const char *fi_p = sh_find_kw(then_p + 4, "fi", "if", "fi");
                if (fi_p) {
                    const char *else_p = sh_find_kw(then_p + 4, "else", "if", "fi");
                    if (else_p && else_p > fi_p) else_p = NULL;
                    const char *after = fi_p + 2;
                    const char *chk = after; skip_hspaces(&chk);
                    bool piped = (chk[0] == '|' && chk[1] != '|');
                    BlitzMemCapture cap = {0};
                    BlitzMemCapture *prev_cap = g_blitz_capture;
                    if (piped) g_blitz_capture = &cap;
                    char *cond = strndup(ip, (size_t)(then_p - ip));
                    bool saved_ee = sh->errexit;
                    sh->errexit = false;
                    int crc = blitz_shell_eval(sh, cond);
                    sh->errexit = saved_ee;
                    free(cond);
                    if (crc == 0) {
                        const char *bend = else_p ? else_p : fi_p;
                        char *body = strndup(then_p + 4, (size_t)(bend - (then_p + 4)));
                        rc = blitz_shell_eval(sh, body);
                        free(body);
                    } else if (else_p) {
                        char *ebody = strndup(else_p + 4, (size_t)(fi_p - (else_p + 4)));
                        rc = blitz_shell_eval(sh, ebody);
                        free(ebody);
                    } else {
                        rc = 0;
                    }
                    if (piped) {
                        g_blitz_capture = prev_cap;
                        p = after;
                        rc = sh_maybe_pipe_after(sh, &p, cap.data, cap.len, rc);
                        free(cap.data);
                    } else {
                        p = after;
                    }
                    sh->last_rc = rc;
                    continue;
                }
            }
        }

        /* POSIX `while COND; do BODY; done [| ...]` */
        if (sh_kw(p, "while")) {
            const char *wp = p + 5;
            const char *do_p = sh_find_kw(wp, "do", "while", "done");
            const char *done_p = do_p ? sh_find_kw(do_p + 2, "done", "while", "done") : NULL;
            if (do_p && done_p) {
                char *cond = strndup(wp, (size_t)(do_p - wp));
                char *body = strndup(do_p + 2, (size_t)(done_p - (do_p + 2)));
                const char *after = done_p + 4;
                const char *chk = after; skip_hspaces(&chk);
                bool piped = (chk[0] == '|' && chk[1] != '|');
                BlitzMemCapture cap = {0};
                BlitzMemCapture *prev_cap = g_blitz_capture;
                if (piped) g_blitz_capture = &cap;
                rc = 0;
                int iters = 0;
                while (!sh->should_exit && iters++ < 100000) {
                    bool saved_ee = sh->errexit;
                    sh->errexit = false;
                    int wrc = blitz_shell_eval(sh, cond);
                    sh->errexit = saved_ee;
                    if (wrc != 0) break;
                    rc = blitz_shell_eval(sh, body);
                }
                free(cond);
                free(body);
                if (piped) {
                    g_blitz_capture = prev_cap;
                    p = after;
                    rc = sh_maybe_pipe_after(sh, &p, cap.data, cap.len, rc);
                    free(cap.data);
                } else {
                    p = after;
                }
                sh->last_rc = rc;
                continue;
            }
        }

        /* POSIX `for VAR in WORD...; do BODY; done [| ...]` */
        if (sh_kw(p, "for")) {
            const char *fp = p + 3;
            skip_hspaces(&fp);
            const char *vs = fp;
            while (is_valid_var_char(*fp)) fp++;
            if (fp > vs) {
                char *vname = strndup(vs, (size_t)(fp - vs));
                skip_hspaces(&fp);
                if (sh_kw(fp, "in")) {
                    fp += 2;
                    const char *do_p = sh_find_kw(fp, "do", "for", "done");
                    const char *done_p = do_p ? sh_find_kw(do_p + 2, "done", "for", "done") : NULL;
                    if (do_p && done_p) {
                        char **items = NULL;
                        int nitems = 0, cap_i = 0;
                        const char *lp = fp;
                        while (lp < do_p) {
                            while (lp < do_p && (isspace((unsigned char)*lp) || *lp == ';')) lp++;
                            if (lp >= do_p) break;
                            bool gok = false;
                            bool unquoted = (*lp != '"' && *lp != '\'');
                            char *w = parse_word(sh, &lp, &gok);
                            if (gok) {
                                glob_t g; memset(&g, 0, sizeof(g));
                                if (glob(w, GLOB_NOCHECK, NULL, &g) == 0 && g.gl_pathc > 0) {
                                    for (size_t gi = 0; gi < g.gl_pathc; gi++) {
                                        if (nitems == cap_i) { cap_i = cap_i ? cap_i * 2 : 16; items = (char **)realloc(items, (size_t)cap_i * sizeof(char *)); }
                                        items[nitems++] = strdup(g.gl_pathv[gi]);
                                    }
                                    globfree(&g); free(w); continue;
                                }
                                globfree(&g);
                            }
                            if (unquoted && (strchr(w, ' ') || strchr(w, '\t') || strchr(w, '\n'))) {
                                const char *sp = w;
                                while (*sp) {
                                    while (*sp == ' ' || *sp == '\t' || *sp == '\n' || *sp == '\r') sp++;
                                    if (!*sp) break;
                                    const char *st = sp;
                                    while (*sp && *sp != ' ' && *sp != '\t' && *sp != '\n' && *sp != '\r') sp++;
                                    if (nitems == cap_i) { cap_i = cap_i ? cap_i * 2 : 16; items = (char **)realloc(items, (size_t)cap_i * sizeof(char *)); }
                                    items[nitems++] = strndup(st, (size_t)(sp - st));
                                }
                                free(w);
                                continue;
                            }
                            if (nitems == cap_i) { cap_i = cap_i ? cap_i * 2 : 16; items = (char **)realloc(items, (size_t)cap_i * sizeof(char *)); }
                            items[nitems++] = w;
                        }
                        char *body = strndup(do_p + 2, (size_t)(done_p - (do_p + 2)));
                        const char *after = done_p + 4;
                        const char *chk = after; skip_hspaces(&chk);
                        bool piped = (chk[0] == '|' && chk[1] != '|');
                        BlitzMemCapture cap = {0};
                        BlitzMemCapture *prev_cap = g_blitz_capture;
                        if (piped) g_blitz_capture = &cap;
                        for (int ii = 0; ii < nitems && !sh->should_exit; ii++) {
                            setenv(vname, items[ii], 1);
                            rc = blitz_shell_eval(sh, body);
                        }
                        free(body);
                        for (int ii = 0; ii < nitems; ii++) free(items[ii]);
                        free(items);
                        free(vname);
                        if (piped) {
                            g_blitz_capture = prev_cap;
                            p = after;
                            rc = sh_maybe_pipe_after(sh, &p, cap.data, cap.len, rc);
                            free(cap.data);
                        } else {
                            p = after;
                        }
                        sh->last_rc = rc;
                        continue;
                    }
                }
                free(vname);
            }
        }

        /* Handle `case WORD in PAT) BODY ;; ... esac` */
        if (sh_kw(p, "case")) {
            const char *cp = p + 4;
            while (*cp && isspace((unsigned char)*cp)) cp++;
            bool g_ign = false;
            char *word = parse_word(sh, &cp, &g_ign);
            while (*cp && isspace((unsigned char)*cp)) cp++;
            if (sh_kw(cp, "in")) {
                cp += 2;
                const char *esac_p = sh_find_kw(cp, "esac", "case", "esac");
                if (esac_p) {
                    const char *scan = cp;
                    bool matched = false;
                    rc = 0;
                    while (scan < esac_p && !matched) {
                        while (scan < esac_p && (isspace((unsigned char)*scan) || *scan == ';')) scan++;
                        if (scan >= esac_p) break;
                        if (*scan == '(') scan++;
                        const char *rp = scan;
                        int q = 0;
                        while (rp < esac_p) {
                            if (*rp == '\'' || *rp == '"') { q = (q == *rp) ? 0 : (q ? q : *rp); }
                            else if (!q && *rp == ')') break;
                            rp++;
                        }
                        if (rp >= esac_p) break;
                        char *pats = strndup(scan, (size_t)(rp - scan));
                        scan = rp + 1;
                        const char *end_b = scan;
                        q = 0;
                        while (end_b < esac_p) {
                            if (*end_b == '\'' || *end_b == '"') { q = (q == *end_b) ? 0 : (q ? q : *end_b); }
                            else if (!q && end_b + 1 < esac_p && end_b[0] == ';' && end_b[1] == ';') break;
                            end_b++;
                        }
                        char *pp = pats;
                        while (pp && !matched) {
                            char *bar = strchr(pp, '|');
                            if (bar) *bar = '\0';
                            while (*pp && isspace((unsigned char)*pp)) pp++;
                            size_t pl = strlen(pp);
                            while (pl > 0 && isspace((unsigned char)pp[pl - 1])) pp[--pl] = '\0';
                            if (pl >= 2 && ((pp[0] == '"' && pp[pl - 1] == '"') || (pp[0] == '\'' && pp[pl - 1] == '\''))) {
                                pp[pl - 1] = '\0'; pp++;
                            }
                            if (fnmatch(pp, word, 0) == 0) matched = true;
                            pp = bar ? bar + 1 : NULL;
                        }
                        free(pats);
                        if (matched) {
                            char *cbody = strndup(scan, (size_t)(end_b - scan));
                            rc = blitz_shell_eval(sh, cbody);
                            free(cbody);
                        }
                        scan = (end_b + 1 < esac_p && end_b[0] == ';' && end_b[1] == ';') ? end_b + 2 : end_b;
                    }
                    free(word);
                    p = esac_p + 4;
                    sh->last_rc = rc;
                    continue;
                }
            }
            free(word);
        }

        /* Handle shell function definition: `name() { BODY; }` */
        if (is_valid_var_start(*p)) {
            const char *fp = p;
            while (is_valid_var_char(*fp)) fp++;
            const char *fn_end = fp;
            while (*fp == ' ' || *fp == '\t') fp++;
            if (fp[0] == '(' && fp[1] == ')') {
                fp += 2;
                while (*fp && isspace((unsigned char)*fp)) fp++;
                if (*fp == '{') {
                    fp++;
                    const char *bstart = fp;
                    int depth = 1, q = 0;
                    while (*fp && depth > 0) {
                        if (*fp == '\'' || *fp == '"') { q = (q == *fp) ? 0 : (q ? q : *fp); }
                        else if (!q) {
                            if (*fp == '{') depth++;
                            else if (*fp == '}') { depth--; if (depth == 0) break; }
                        }
                        fp++;
                    }
                    if (depth == 0) {
                        char *fname = strndup(p, (size_t)(fn_end - p));
                        char *fbody = strndup(bstart, (size_t)(fp - bstart));
                        int slot = -1;
                        for (int fi = 0; fi < sh->func_count; fi++) {
                            if (strcmp(sh->funcs[fi].name, fname) == 0) { slot = fi; break; }
                        }
                        if (slot >= 0) {
                            free(sh->funcs[slot].body);
                            sh->funcs[slot].body = fbody;
                            free(fname);
                        } else if (sh->func_count < SH_FUNC_MAX) {
                            sh->funcs[sh->func_count].name = fname;
                            sh->funcs[sh->func_count].body = fbody;
                            sh->func_count++;
                        } else {
                            free(fname); free(fbody);
                        }
                        p = fp + 1;
                        rc = 0;
                        sh->last_rc = 0;
                        continue;
                    }
                }
            }
        }

        rc = eval_pipeline(sh, &p);
        if (sh->should_exit) break;

        /* Handle chained && / || */
        while (*p && !sh->should_exit) {
            skip_hspaces(&p);
            if (p[0] == '&' && p[1] == '&') {
                p += 2;
                skip_hspaces(&p);
                if (rc == 0) {
                    if (sh_kw(p, "for") || sh_kw(p, "if") || sh_kw(p, "while") || sh_kw(p, "case")) {
                        break; /* let outer loop execute the compound statement */
                    }
                    rc = eval_pipeline(sh, &p);
                } else {
                    /* Skip next statement (compound or pipeline) without executing */
                    if (sh_kw(p, "for")) {
                        const char *dp = sh_find_kw(p + 3, "done", "for", "done");
                        if (dp) { p = dp + 4; continue; }
                    } else if (sh_kw(p, "while")) {
                        const char *dp = sh_find_kw(p + 5, "done", "while", "done");
                        if (dp) { p = dp + 4; continue; }
                    } else if (sh_kw(p, "if")) {
                        const char *fp = sh_find_kw(p + 2, "fi", "if", "fi");
                        if (fp) { p = fp + 2; continue; }
                    } else if (sh_kw(p, "case")) {
                        const char *ep = sh_find_kw(p + 4, "esac", "case", "esac");
                        if (ep) { p = ep + 4; continue; }
                    }
                    int dummy_q = 0;
                    while (*p) {
                        if (*p == '\'' || *p == '"') {
                            if (dummy_q == 0) dummy_q = *p;
                            else if (dummy_q == *p) dummy_q = 0;
                        } else if (dummy_q == 0) {
                            if (*p == '\n' || *p == ';' || (p[0] == '|' && p[1] == '|') || (p[0] == '&' && p[1] == '&')) break;
                        }
                        p++;
                    }
                }
            } else if (p[0] == '|' && p[1] == '|') {
                p += 2;
                skip_hspaces(&p);
                if (rc != 0) {
                    if (sh_kw(p, "for") || sh_kw(p, "if") || sh_kw(p, "while") || sh_kw(p, "case")) {
                        break; /* let outer loop execute the compound statement */
                    }
                    rc = eval_pipeline(sh, &p);
                } else {
                    if (sh_kw(p, "for")) {
                        const char *dp = sh_find_kw(p + 3, "done", "for", "done");
                        if (dp) { p = dp + 4; continue; }
                    } else if (sh_kw(p, "while")) {
                        const char *dp = sh_find_kw(p + 5, "done", "while", "done");
                        if (dp) { p = dp + 4; continue; }
                    } else if (sh_kw(p, "if")) {
                        const char *fp = sh_find_kw(p + 2, "fi", "if", "fi");
                        if (fp) { p = fp + 2; continue; }
                    } else if (sh_kw(p, "case")) {
                        const char *ep = sh_find_kw(p + 4, "esac", "case", "esac");
                        if (ep) { p = ep + 4; continue; }
                    }
                    int dummy_q = 0;
                    while (*p) {
                        if (*p == '\'' || *p == '"') {
                            if (dummy_q == 0) dummy_q = *p;
                            else if (dummy_q == *p) dummy_q = 0;
                        } else if (dummy_q == 0) {
                            if (*p == '\n' || *p == ';' || (p[0] == '&' && p[1] == '&') || (p[0] == '|' && p[1] == '|')) break;
                        }
                        p++;
                    }
                }
            } else {
                break;
            }
        }
        if (sh->errexit && rc != 0) {
            sh->should_exit = true;
            sh->exit_code = rc;
            break;
        }
    }
    sh->eval_depth--;
    return sh->should_exit ? sh->exit_code : rc;
}

int blitz_shell_eval_capture(BlitzShell *sh, const char *script,
                             char **out_data, size_t *out_len) {
    BlitzMemCapture cap = {0};
    BlitzMemCapture *prev = g_blitz_capture;
    g_blitz_capture = &cap;
    int rc = blitz_shell_eval(sh, script);
    g_blitz_capture = prev;
    if (out_data) *out_data = cap.data;
    else free(cap.data);
    if (out_len) *out_len = cap.len;
    return rc;
}

int blitz_shell_run_stream(BlitzShell *sh, bool framed) {
    char line[32768];
    bool is_tty = isatty(0) && !framed;
    for (;;) {
        if (is_tty) {
            fputs("blitz$ ", stdout);
            fflush(stdout);
        }
        if (!fgets(line, sizeof(line), stdin)) break;
        int rc = blitz_shell_eval(sh, line);
        if (framed) {
            char fbuf[32];
            int fl = snprintf(fbuf, sizeof(fbuf), "\x1e%d\n", rc);
            write_all(1, fbuf, (size_t)fl);
        }
        if (sh->should_exit) return sh->exit_code;
    }
    return sh->last_rc;
}
