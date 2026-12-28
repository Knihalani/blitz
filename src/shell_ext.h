#ifndef BLITZ_SHELL_EXT_H
#define BLITZ_SHELL_EXT_H

#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include "git_native.h"

static inline void shbuf_puts(ShBuf *b, const char *s) {
    if (s) shbuf_push(b, s, strlen(s));
}

/* Included by src/shell.c after ShBuf, ShCmd, sh_read_file, write_all, blitz_shell_eval */

/* =========================================================================
 * 1. Generation-Keyed Command Memoization (~1 us repeat answers)
 * ========================================================================= */
static uint64_t sh_current_gen(BlitzShell *sh) {
    if (sh->eval_depth > 1 && sh->cached_gen != 0) return sh->cached_gen;
    uint64_t g = sh->mut_gen * 0x9e3779b97f4a7c15ULL;
    struct stat st;
    if (stat(".git/index", &st) == 0) {
        g ^= ((uint64_t)st.st_mtime << 20) ^ (uint64_t)st.st_size;
    }
    sh->cached_gen = g ? g : 1ULL;
    return sh->cached_gen;
}

static bool sh_is_readonly_cmd_name(const char *name) {
    if (!name || !name[0]) return false;
    if (name[1] == '\0') {
        return strchr("qfvoknuwgj", name[0]) != NULL;
    }
    return strcmp(name, "grep") == 0 || strcmp(name, "rg") == 0 ||
           strcmp(name, "find") == 0 || strcmp(name, "head") == 0 ||
           strcmp(name, "tail") == 0 || strcmp(name, "wc") == 0 ||
           strcmp(name, "sort") == 0 || strcmp(name, "uniq") == 0 ||
           strcmp(name, "ls") == 0   || strcmp(name, "cut") == 0 ||
           strcmp(name, "tr") == 0   || strcmp(name, "sed") == 0 ||
           strcmp(name, "awk") == 0  || strcmp(name, "jq") == 0 ||
           strcmp(name, "diff") == 0 || strcmp(name, "pwd") == 0 ||
           strcmp(name, "echo") == 0 || strcmp(name, "cat") == 0;
}

static bool sh_memo_lookup(BlitzShell *sh, uint64_t key, uint64_t gen,
                           int *rc_out, ShBuf *out) {
    if (!sh->memo_enabled) return false;
    ShMemoSlot *s = &sh->memo[key & (SH_MEMO_SLOTS - 1)];
    if (s->key_hash == key && s->gen == gen && s->data != NULL) {
        sh->memo_hits++;
        *rc_out = s->rc;
        if (s->len > 0) shbuf_push(out, s->data, s->len);
        return true;
    }
    return false;
}

static void sh_memo_store(BlitzShell *sh, uint64_t key, uint64_t gen,
                          int rc, const char *data, size_t len) {
    if (!sh->memo_enabled || len > 512 * 1024) return;
    ShMemoSlot *s = &sh->memo[key & (SH_MEMO_SLOTS - 1)];
    free(s->data);
    s->data = (char *)malloc(len + 1);
    if (!s->data) { s->key_hash = 0; s->len = 0; return; }
    if (len > 0 && data) memcpy(s->data, data, len);
    s->data[len] = '\0';
    s->len = len;
    s->key_hash = key;
    s->gen = gen;
    s->rc = rc;
}

/* =========================================================================
 * 2. Automatic Shell-Level @delta Deduplication for `cat`
 * ========================================================================= */
static void sh_cat_with_delta(BlitzShell *sh, const char *path,
                              const char *data, size_t len, ShBuf *out) {
    char rp[PATH_MAX];
    const char *key = realpath(path, rp) ? rp : path;
    uint64_t h = blitz_hash64(data, len);

    ShDeltaSlot *slot = NULL;
    for (int i = 0; i < sh->delta_count; i++) {
        if (sh->delta[i].path && strcmp(sh->delta[i].path, key) == 0) {
            slot = &sh->delta[i];
            break;
        }
    }

    if (!slot) {
        int idx = (sh->delta_count < SH_DELTA_SLOTS) ? sh->delta_count++ : (int)(h % SH_DELTA_SLOTS);
        slot = &sh->delta[idx];
        free(slot->path);
        free(slot->data);
        slot->path = strdup(key);
        slot->hash = h;
        slot->data = (char *)malloc(len + 1);
        if (slot->data) {
            if (len > 0) memcpy(slot->data, data, len);
            slot->data[len] = '\0';
            slot->len = len;
        } else {
            slot->len = 0;
        }
        shbuf_push(out, data, len);
        return;
    }

    if (slot->hash == h && slot->len == len) {
        uint32_t nl = simd_count_newlines((const uint8_t *)data, len);
        char msg[PATH_MAX + 64];
        int ml = snprintf(msg, sizeof(msg), "@unchanged %s (%u lines)\n", path, nl);
        if (ml > 0) shbuf_push(out, msg, (size_t)ml);
        return;
    }

    /* Emit compact line-level @delta between slot->data and data */
    uint32_t old_nl = simd_count_newlines((const uint8_t *)slot->data, slot->len);
    uint32_t new_nl = simd_count_newlines((const uint8_t *)data, len);
    char hdr[PATH_MAX + 64];
    int hl = snprintf(hdr, sizeof(hdr), "@delta %s (%u -> %u lines)\n", path, old_nl, new_nl);
    if (hl > 0) shbuf_push(out, hdr, (size_t)hl);

    size_t op = 0, np = 0;
    uint32_t lno = 0;
    while (op < slot->len || np < len) {
        lno++;
        const char *onl = op < slot->len ? (const char *)memchr(slot->data + op, '\n', slot->len - op) : NULL;
        const char *nnl = np < len ? (const char *)memchr(data + np, '\n', len - np) : NULL;
        size_t olen = op < slot->len ? (onl ? (size_t)(onl - (slot->data + op)) : (slot->len - op)) : 0;
        size_t nlen = np < len ? (nnl ? (size_t)(nnl - (data + np)) : (len - np)) : 0;
        bool has_o = (op < slot->len);
        bool has_n = (np < len);
        if (!(has_o && has_n && olen == nlen && memcmp(slot->data + op, data + np, olen) == 0)) {
            char lb[32];
            if (has_o) {
                int ll = snprintf(lb, sizeof(lb), "-%u:", lno);
                shbuf_push(out, lb, (size_t)ll);
                shbuf_push(out, slot->data + op, olen);
                shbuf_putc(out, '\n');
            }
            if (has_n) {
                int ll = snprintf(lb, sizeof(lb), "+%u:", lno);
                shbuf_push(out, lb, (size_t)ll);
                shbuf_push(out, data + np, nlen);
                shbuf_putc(out, '\n');
            }
        }
        if (has_o) op = onl ? (size_t)(onl - slot->data) + 1 : slot->len;
        if (has_n) np = nnl ? (size_t)(nnl - data) + 1 : len;
    }

    free(slot->data);
    slot->data = (char *)malloc(len + 1);
    if (slot->data) {
        if (len > 0) memcpy(slot->data, data, len);
        slot->data[len] = '\0';
        slot->len = len;
    } else {
        slot->len = 0;
    }
    slot->hash = h;
}

/* Cross-invocation @delta dedup for standalone `blitz-sh -C`.
 * Runs the command fresh every time (zero staleness), then checks whether
 * (cwd, script) produced the exact same >=384B output within the last 180s.
 * Disable with BLITZ_DELTA=0 or BLITZ_RAW=1. */
static bool sh_cross_delta_try_collapse(const char *script, const char *data, size_t len, int rc, ShBuf *stub_out) {
    if (rc != 0 || len < 384 || !script || !data) return false;
    const char *ed = getenv("BLITZ_DELTA");
    if (ed && ed[0] == '0') return false;
    const char *er = getenv("BLITZ_RAW");
    if (er && er[0] == '1') return false;

    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) return false;
    uint64_t k = blitz_hash64(cwd, strlen(cwd)) ^ (blitz_hash64(script, strlen(script)) * 0x9e3779b97f4a7c15ULL);
    uint64_t h = blitz_hash64(data, len);
    uint32_t nlines = 0;
    for (size_t i = 0; i < len; i++) if (data[i] == '\n') nlines++;
    if (len > 0 && data[len - 1] != '\n') nlines++;

    char ddir[96], fpath[144], ppath[152];
    snprintf(ddir, sizeof(ddir), "/tmp/blitz-delta-%u", (unsigned)getuid());
    mkdir(ddir, 0700);
    snprintf(fpath, sizeof(fpath), "%s/%016llx.h", ddir, (unsigned long long)k);
    snprintf(ppath, sizeof(ppath), "%s/%016llx.prev", ddir, (unsigned long long)k);

    typedef struct { uint64_t hash; uint64_t ts; uint32_t lines; uint32_t bytes; } ShCrossDeltaRec;
    uint64_t now = (uint64_t)time(NULL);
    bool unchanged = false;
    bool try_line_delta = false;
    uint64_t dt = 0;

    int fd = open(fpath, O_RDONLY);
    if (fd >= 0) {
        ShCrossDeltaRec prev;
        if (read(fd, &prev, sizeof(prev)) == (ssize_t)sizeof(prev)) {
            if (now >= prev.ts && (now - prev.ts) <= 180) {
                dt = now - prev.ts;
                if (prev.hash == h && prev.bytes == (uint32_t)len) unchanged = true;
                else if (len >= 512 && len <= 32768 && prev.bytes >= 512 && prev.bytes <= 32768)
                    try_line_delta = true;
            }
        }
        close(fd);
    }

    bool emitted_delta = false;
    if (try_line_delta) {
        ShBuf prev_buf = {0};
        if (sh_read_file(ppath, &prev_buf) && prev_buf.len >= 512 && prev_buf.len <= 32768) {
            typedef struct { const char *p; size_t l; uint64_t h; } DeltaLine;
            size_t oc = 0, nc = 0, ocap = 64, ncap = 64;
            DeltaLine *ol = (DeltaLine *)malloc(ocap * sizeof(DeltaLine));
            DeltaLine *nl = (DeltaLine *)malloc(ncap * sizeof(DeltaLine));
            if (ol && nl) {
                for (size_t pos = 0; pos < prev_buf.len; ) {
                    const char *e = (const char *)memchr(prev_buf.data + pos, '\n', prev_buf.len - pos);
                    size_t ll = e ? (size_t)(e - (prev_buf.data + pos)) : (prev_buf.len - pos);
                    if (oc == ocap) { ocap *= 2; ol = (DeltaLine *)realloc(ol, ocap * sizeof(DeltaLine)); }
                    ol[oc++] = (DeltaLine){ prev_buf.data + pos, ll, blitz_hash64(prev_buf.data + pos, ll) };
                    pos = e ? (size_t)(e - prev_buf.data) + 1 : prev_buf.len;
                }
                for (size_t pos = 0; pos < len; ) {
                    const char *e = (const char *)memchr(data + pos, '\n', len - pos);
                    size_t ll = e ? (size_t)(e - (data + pos)) : (len - pos);
                    if (nc == ncap) { ncap *= 2; nl = (DeltaLine *)realloc(nl, ncap * sizeof(DeltaLine)); }
                    nl[nc++] = (DeltaLine){ data + pos, ll, blitz_hash64(data + pos, ll) };
                    pos = e ? (size_t)(e - data) + 1 : len;
                }
                /* O(N) common prefix & suffix trim + 32-line lookahead alignment (handles insertions/deletions) */
                size_t pref = 0;
                while (pref < oc && pref < nc && ol[pref].h == nl[pref].h && ol[pref].l == nl[pref].l &&
                       (ol[pref].l == 0 || memcmp(ol[pref].p, nl[pref].p, ol[pref].l) == 0)) pref++;
                size_t suff = 0;
                while (suff < (oc - pref) && suff < (nc - pref) &&
                       ol[oc - 1 - suff].h == nl[nc - 1 - suff].h &&
                       ol[oc - 1 - suff].l == nl[nc - 1 - suff].l &&
                       (ol[oc - 1 - suff].l == 0 || memcmp(ol[oc - 1 - suff].p, nl[nc - 1 - suff].p, ol[oc - 1 - suff].l) == 0)) suff++;

                ShBuf diff = {0};
                size_t same = pref + suff;
                size_t oi = pref, oe = oc - suff;
                size_t ni = pref, ne = nc - suff;
                while (oi < oe || ni < ne) {
                    if (oi < oe && ni < ne && ol[oi].h == nl[ni].h && ol[oi].l == nl[ni].l &&
                        (ol[oi].l == 0 || memcmp(ol[oi].p, nl[ni].p, ol[oi].l) == 0)) {
                        same++; oi++; ni++;
                        continue;
                    }
                    /* Lookahead up to 32 lines to resync after insertions or deletions */
                    size_t ins_k = 0, del_k = 0;
                    if (oi < oe && ni < ne) {
                        for (size_t k = 1; k <= 32; k++) {
                            if (ni + k < ne && ol[oi].h == nl[ni + k].h && ol[oi].l == nl[ni + k].l &&
                                (ol[oi].l == 0 || memcmp(ol[oi].p, nl[ni + k].p, ol[oi].l) == 0)) {
                                ins_k = k; break;
                            }
                            if (oi + k < oe && ol[oi + k].h == nl[ni].h && ol[oi + k].l == nl[ni].l &&
                                (ol[oi + k].l == 0 || memcmp(ol[oi + k].p, nl[ni].p, ol[oi + k].l) == 0)) {
                                del_k = k; break;
                            }
                        }
                    }
                    char lb[32];
                    if (ins_k > 0) {
                        for (size_t k = 0; k < ins_k; k++) {
                            int lbn = snprintf(lb, sizeof(lb), "L%zu+ ", ni + 1);
                            if (lbn > 0) shbuf_push(&diff, lb, (size_t)lbn);
                            shbuf_push(&diff, nl[ni].p, nl[ni].l);
                            shbuf_putc(&diff, '\n');
                            ni++;
                        }
                    } else if (del_k > 0) {
                        for (size_t k = 0; k < del_k; k++) {
                            int lbn = snprintf(lb, sizeof(lb), "L%zu- ", oi + 1);
                            if (lbn > 0) shbuf_push(&diff, lb, (size_t)lbn);
                            shbuf_push(&diff, ol[oi].p, ol[oi].l);
                            shbuf_putc(&diff, '\n');
                            oi++;
                        }
                    } else {
                        if (oi < oe) {
                            int lbn = snprintf(lb, sizeof(lb), "L%zu- ", oi + 1);
                            if (lbn > 0) shbuf_push(&diff, lb, (size_t)lbn);
                            shbuf_push(&diff, ol[oi].p, ol[oi].l);
                            shbuf_putc(&diff, '\n');
                            oi++;
                        }
                        if (ni < ne) {
                            int lbn = snprintf(lb, sizeof(lb), "L%zu+ ", ni + 1);
                            if (lbn > 0) shbuf_push(&diff, lb, (size_t)lbn);
                            shbuf_push(&diff, nl[ni].p, nl[ni].l);
                            shbuf_putc(&diff, '\n');
                            ni++;
                        }
                    }
                }
                size_t total = oc > nc ? oc : nc;
                if (total > 0 && same * 100 >= total * 65 && diff.len > 0 && diff.len + 128 < len / 2) {
                    char msg[192];
                    int mn = snprintf(msg, sizeof(msg),
                        "@delta (changed lines vs %llus ago; %zu/%zu lines unchanged; BLITZ_RAW=1 for full)\n",
                        (unsigned long long)dt, same, total);
                    if (mn > 0) shbuf_push(stub_out, msg, (size_t)mn);
                    shbuf_push(stub_out, diff.data, diff.len);
                    emitted_delta = true;
                }
                shbuf_free(&diff);
            }
            free(ol);
            free(nl);
        }
        shbuf_free(&prev_buf);
    }

    ShCrossDeltaRec cur = { h, now, nlines, (uint32_t)len };
    int wfd = open(fpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (wfd >= 0) {
        ssize_t wr = write(wfd, &cur, sizeof(cur));
        (void)wr;
        close(wfd);
    }
    if (!unchanged && len <= 32768) {
        int pfd = open(ppath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (pfd >= 0) {
            ssize_t wr = write(pfd, data, len);
            (void)wr;
            close(pfd);
        }
    }

    if (unchanged) {
        char msg[160];
        int mn = snprintf(msg, sizeof(msg),
            "@unchanged (%u lines, %u bytes identical to %llus ago; BLITZ_RAW=1 for full)\n",
            nlines, (unsigned)len, (unsigned long long)dt);
        if (mn > 0) shbuf_push(stub_out, msg, (size_t)mn);
        return true;
    }
    return emitted_delta;
}

/* Skeleton-first structural outline for large (>120 lines) source files in -C mode.
 * Emits 1-line-per-symbol `L<num>: <signature>` map (~15x-20x fewer tokens than raw cat). */
static bool sh_try_source_outline(const char *path, const char *buf, size_t len, ShBuf *out) {
    if (!path || !buf || len < 1024) return false;
    const char *er = getenv("BLITZ_RAW");
    if (er && er[0] == '1') return false;
    const char *eo = getenv("BLITZ_OUTLINE");
    if (eo && eo[0] == '0') return false;
    size_t pl = strlen(path);
    bool is_py = (pl >= 3 && (strcmp(path + pl - 3, ".py") == 0 || strcmp(path + pl - 3, ".rb") == 0));
    bool is_lisp = (pl >= 4 && (strcmp(path + pl - 4, ".scm") == 0 || strcmp(path + pl - 4, ".clj") == 0)) ||
                   (pl >= 3 && strcmp(path + pl - 3, ".el") == 0);
    bool is_brace = (pl >= 2 && (strcmp(path + pl - 2, ".c") == 0 || strcmp(path + pl - 2, ".h") == 0)) ||
                    (pl >= 3 && (strcmp(path + pl - 3, ".js") == 0 || strcmp(path + pl - 3, ".ts") == 0 ||
                                 strcmp(path + pl - 3, ".go") == 0 || strcmp(path + pl - 3, ".rs") == 0 ||
                                 strcmp(path + pl - 3, ".cc") == 0 || strcmp(path + pl - 3, ".sh") == 0)) ||
                    (pl >= 4 && (strcmp(path + pl - 4, ".cpp") == 0 || strcmp(path + pl - 4, ".hpp") == 0 ||
                                 strcmp(path + pl - 4, ".tsx") == 0 || strcmp(path + pl - 4, ".jsx") == 0 ||
                                 strcmp(path + pl - 4, ".php") == 0)) ||
                    (pl >= 5 && (strcmp(path + pl - 5, ".java") == 0 || strcmp(path + pl - 5, ".bash") == 0));
    if (!is_py && !is_lisp && !is_brace) return false;

    uint32_t total_lines = 0;
    for (size_t i = 0; i < len; i++) if (buf[i] == '\n') total_lines++;
    if (total_lines <= 120) return false;

    ShBuf sk = {0};
    uint32_t nsyms = 0, ln_no = 0;
    size_t pos = 0;
    while (pos < len) {
        ln_no++;
        const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
        size_t end = nl ? (size_t)(nl - buf) : len;
        size_t ll = end - pos;
        while (ll > 0 && buf[pos + ll - 1] == '\r') ll--;
        const char *ln = buf + pos;
        size_t ind = 0;
        while (ind < ll && (ln[ind] == ' ' || ln[ind] == '\t')) ind++;
        const char *tr = ln + ind;
        size_t trl = ll - ind;

        bool keep = false;
        if (trl > 0) {
            if (is_py) {
                keep = (trl > 4 && memcmp(tr, "def ", 4) == 0) ||
                       (trl > 10 && memcmp(tr, "async def ", 10) == 0) ||
                       (trl > 6 && memcmp(tr, "class ", 6) == 0);
            } else if (is_lisp) {
                keep = (trl > 8 && memcmp(tr, "(define ", 8) == 0) ||
                       (trl > 7 && memcmp(tr, "(defun ", 7) == 0);
            } else {
                if (ind == 0 && tr[0] != '/' && tr[0] != '*' && tr[0] != '#' && tr[0] != '}' &&
                    (memchr(tr, '(', trl) || (trl > 6 && memcmp(tr, "struct ", 7) == 0) ||
                     (trl > 5 && memcmp(tr, "class ", 6) == 0) ||
                     (trl > 8 && memcmp(tr, "function ", 9) == 0) ||
                     (trl > 6 && memcmp(tr, "export ", 7) == 0) ||
                     (trl > 3 && memcmp(tr, "fn ", 3) == 0) ||
                     (trl > 5 && memcmp(tr, "func ", 5) == 0)) &&
                    tr[trl - 1] != ';') {
                    keep = true;
                }
            }
        }
        if (keep) {
            char lb[32];
            int lbn = snprintf(lb, sizeof(lb), "L%u: ", ln_no);
            if (lbn > 0) shbuf_push(&sk, lb, (size_t)lbn);
            size_t cap = ll > 140 ? 140 : ll;
            shbuf_push(&sk, ln, cap);
            shbuf_putc(&sk, '\n');
            nsyms++;
        }
        pos = nl ? end + 1 : len;
    }
    if (nsyms < 2) { shbuf_free(&sk); return false; }

    char hdr[256];
    int hn = snprintf(hdr, sizeof(hdr),
        "[outline %s: %u lines, %u symbols — use `blitz v %s:<symbol>` or BLITZ_RAW=1 for full]\n",
        path, total_lines, nsyms, path);
    if (hn > 0) shbuf_push(out, hdr, (size_t)hn);
    shbuf_push(out, sk.data, sk.len);
    shbuf_free(&sk);
    return true;
}

/* =========================================================================
 * 3. Expanded Zero-Fork Unix Accelerators: sed, cut, tr, diff, xargs, git
 * ========================================================================= */
static int accel_sed(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool quiet = false;
    bool inplace = false;
    const char *expr = NULL;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-n") == 0) quiet = true;
        else if (strcmp(a, "-i") == 0) inplace = true;
        else if (strcmp(a, "-e") == 0 && i + 1 < argc) {
            if (expr) return -1;
            expr = argv[++i];
        } else if (a[0] == '-') {
            return -1; /* -E, -r, -i.bak, etc. -> fallback to real sed */
        } else if (!expr) {
            expr = a;
        } else if (!file) {
            file = a;
        } else {
            return -1;
        }
    }
    if (!expr) return -1;

    /* Streaming SIMD fast path for `sed -i 's/old/new/g' <file>` -> blitz `e -a` (3 GB/s, 8 MB RAM!) */
    if (inplace) {
        if (quiet || !file || expr[0] != 's' || expr[1] == '\0') return -1;
        char delim = expr[1];
        const char *p = expr + 2;
        const char *old_s = p;
        while (*p && *p != delim) {
            if (*p == '\\' || *p == '.' || *p == '*' || *p == '[' || *p == '^' || *p == '$' || *p == '+') return -1;
            p++;
        }
        if (*p != delim || p == old_s) return -1;
        size_t old_len = (size_t)(p - old_s);
        p++;
        const char *new_s = p;
        while (*p && *p != delim) {
            if (*p == '&' || *p == '\\') return -1;
            p++;
        }
        if (*p != delim) return -1;
        size_t new_len = (size_t)(p - new_s);
        p++;
        if (strcmp(p, "g") != 0) return -1; /* only global literal replace -> `e -a` */
        char *old_c = strndup(old_s, old_len);
        char *new_c = strndup(new_s, new_len);
        char *eargv[6] = { (char *)"e", (char *)"-a", old_c, new_c, (char *)file, NULL };
        BlitzMemCapture cap = {0};
        BlitzMemCapture *prev = g_blitz_capture;
        g_blitz_capture = &cap;
        int erc = blitz_dispatch('e', 5, eargv);
        g_blitz_capture = prev;
        free(cap.data);
        free(old_c);
        free(new_c);
        return (erc == 0 || erc == 1) ? 0 : -1;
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

    /* Case A: `sed -n 'N,Mp'` or `sed -n 'Np'` or `sed 'Nd'` or `sed 'N,Md'` */
    if (isdigit((unsigned char)expr[0])) {
        char *ep = NULL;
        unsigned long l1 = strtoul(expr, &ep, 10);
        unsigned long l2 = l1;
        if (*ep == ',') {
            ep++;
            if (*ep == '$') { l2 = 0xFFFFFFFFUL; ep++; }
            else l2 = strtoul(ep, &ep, 10);
        }
        if ((quiet && strcmp(ep, "p") == 0) || (!quiet && strcmp(ep, "d") == 0)) {
            bool is_del = (*ep == 'd');
            size_t pos = 0;
            unsigned long lno = 0;
            while (pos < len) {
                lno++;
                const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
                size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
                bool in_rng = (lno >= l1 && lno <= l2);
                if ((!is_del && in_rng) || (is_del && !in_rng)) {
                    shbuf_push(out, buf + pos, llen);
                    if (nl) shbuf_putc(out, '\n');
                }
                pos = nl ? (size_t)(nl - buf) + 1 : len;
            }
            shbuf_free(&fbuf);
            return 0;
        }
        shbuf_free(&fbuf);
        return -1;
    }

    /* Case B: `sed 's/old/new/[g][i]'` (literal substitution, any delimiter) */
    if (!quiet && expr[0] == 's' && expr[1] != '\0') {
        char delim = expr[1];
        const char *p = expr + 2;
        const char *old_s = p;
        while (*p && *p != delim) {
            if (*p == '\\') { shbuf_free(&fbuf); return -1; } /* regex escape -> fallback */
            if (*p == '.' || *p == '*' || *p == '[' || *p == '^' || *p == '$' || *p == '+') {
                shbuf_free(&fbuf); return -1;
            }
            p++;
        }
        if (*p != delim) { shbuf_free(&fbuf); return -1; }
        size_t old_len = (size_t)(p - old_s);
        if (old_len == 0) { shbuf_free(&fbuf); return -1; }
        p++;
        const char *new_s = p;
        while (*p && *p != delim) {
            if (*p == '&' || *p == '\\') { shbuf_free(&fbuf); return -1; }
            p++;
        }
        if (*p != delim) { shbuf_free(&fbuf); return -1; }
        size_t new_len = (size_t)(p - new_s);
        p++;
        bool global = false, icase = false;
        for (; *p; p++) {
            if (*p == 'g') global = true;
            else if (*p == 'i' || *p == 'I') icase = true;
            else { shbuf_free(&fbuf); return -1; }
        }

        size_t pos = 0;
        while (pos < len) {
            const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
            size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
            const char *line = buf + pos;
            size_t cur = 0;
            bool replaced = false;
            while (cur < llen) {
                if (!global && replaced) break;
                const uint8_t *m = icase
                    ? simd_memcasemem((const uint8_t *)line + cur, llen - cur, (const uint8_t *)old_s, old_len)
                    : simd_memmem((const uint8_t *)line + cur, llen - cur, (const uint8_t *)old_s, old_len);
                if (!m) break;
                size_t off = (size_t)(m - (const uint8_t *)line);
                shbuf_push(out, line + cur, off - cur);
                shbuf_push(out, new_s, new_len);
                cur = off + old_len;
                replaced = true;
            }
            shbuf_push(out, line + cur, llen - cur);
            if (nl) shbuf_putc(out, '\n');
            pos = nl ? (size_t)(nl - buf) + 1 : len;
        }
        shbuf_free(&fbuf);
        return 0;
    }

    shbuf_free(&fbuf);
    return -1;
}

static int accel_cut(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    char delim = '\t';
    const char *fields = NULL;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-d") == 0 && i + 1 < argc) {
            if (strlen(argv[i + 1]) != 1) return -1;
            delim = argv[++i][0];
        } else if (strncmp(a, "-d", 2) == 0 && a[2] && !a[3]) {
            delim = a[2];
        } else if (strcmp(a, "-f") == 0 && i + 1 < argc) {
            fields = argv[++i];
        } else if (strncmp(a, "-f", 2) == 0 && a[2]) {
            fields = a + 2;
        } else if (a[0] == '-') {
            return -1;
        } else if (!file) {
            file = a;
        } else {
            return -1;
        }
    }
    if (!fields) return -1;

    /* Parse field mask up to 64 fields */
    uint64_t fmask = 0;
    int open_from = 0;
    const char *fp = fields;
    while (*fp) {
        char *ep = NULL;
        long f1 = strtol(fp, &ep, 10);
        if (ep == fp || f1 < 1 || f1 > 64) return -1;
        long f2 = f1;
        if (*ep == '-') {
            ep++;
            if (isdigit((unsigned char)*ep)) {
                f2 = strtol(ep, &ep, 10);
                if (f2 < f1 || f2 > 64) return -1;
            } else {
                open_from = (int)f1;
                f2 = 64;
            }
        }
        for (long k = f1; k <= f2; k++) fmask |= (1ULL << (k - 1));
        if (*ep == ',') ep++;
        else if (*ep != '\0') return -1;
        fp = ep;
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
    while (pos < len) {
        const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
        size_t llen = nl ? (size_t)(nl - (buf + pos)) : (len - pos);
        const char *line = buf + pos;
        if (!memchr(line, delim, llen)) {
            shbuf_push(out, line, llen);
            shbuf_putc(out, '\n');
        } else {
            int fno = 0;
            bool emitted = false;
            size_t cur = 0;
            while (cur <= llen) {
                fno++;
                const char *d = (const char *)memchr(line + cur, delim, llen - cur);
                size_t flen = d ? (size_t)(d - (line + cur)) : (llen - cur);
                bool keep = (fno <= 64 && ((fmask >> (fno - 1)) & 1ULL)) || (open_from > 0 && fno >= open_from);
                if (keep) {
                    if (emitted) shbuf_putc(out, delim);
                    shbuf_push(out, line + cur, flen);
                    emitted = true;
                }
                if (!d) break;
                cur = (size_t)(d - line) + 1;
            }
            shbuf_putc(out, '\n');
        }
        pos = nl ? (size_t)(nl - buf) + 1 : len;
    }
    shbuf_free(&fbuf);
    return 0;
}

static size_t tr_expand_set(const char *s, uint8_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; s[i] && n < cap; ) {
        if (strncmp(s + i, "[:lower:]", 9) == 0) {
            for (int c = 'a'; c <= 'z' && n < cap; c++) out[n++] = (uint8_t)c;
            i += 9;
        } else if (strncmp(s + i, "[:upper:]", 9) == 0) {
            for (int c = 'A'; c <= 'Z' && n < cap; c++) out[n++] = (uint8_t)c;
            i += 9;
        } else if (strncmp(s + i, "[:digit:]", 9) == 0) {
            for (int c = '0'; c <= '9' && n < cap; c++) out[n++] = (uint8_t)c;
            i += 9;
        } else if (s[i] == '\\' && s[i + 1]) {
            char c = s[i + 1];
            if (c == 'n') out[n++] = '\n';
            else if (c == 't') out[n++] = '\t';
            else if (c == 'r') out[n++] = '\r';
            else out[n++] = (uint8_t)c;
            i += 2;
        } else if (s[i + 1] == '-' && s[i + 2]) {
            uint8_t a = (uint8_t)s[i], b = (uint8_t)s[i + 2];
            for (int c = a; c <= b && n < cap; c++) out[n++] = (uint8_t)c;
            i += 3;
        } else {
            out[n++] = (uint8_t)s[i++];
        }
    }
    return n;
}

static int accel_tr(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    if (!has_in) return -1;
    bool del = false, squeeze = false;
    const char *s1 = NULL, *s2 = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-d") == 0) del = true;
        else if (strcmp(a, "-s") == 0) squeeze = true;
        else if (a[0] == '-') return -1;
        else if (!s1) s1 = a;
        else if (!s2) s2 = a;
        else return -1;
    }
    if (!s1) return -1;
    uint8_t set1[256], set2[256];
    size_t n1 = tr_expand_set(s1, set1, sizeof(set1));
    size_t n2 = s2 ? tr_expand_set(s2, set2, sizeof(set2)) : 0;

    if (del && !squeeze && !s2) {
        bool rm[256] = {0};
        for (size_t i = 0; i < n1; i++) rm[set1[i]] = true;
        for (size_t i = 0; i < in_len; i++) {
            if (!rm[(uint8_t)in[i]]) shbuf_putc(out, in[i]);
        }
        return 0;
    }
    if (!del && !squeeze && s2 && n2 > 0) {
        uint8_t map[256];
        for (int i = 0; i < 256; i++) map[i] = (uint8_t)i;
        for (size_t i = 0; i < n1; i++) map[set1[i]] = set2[i < n2 ? i : n2 - 1];
        for (size_t i = 0; i < in_len; i++) shbuf_putc(out, (char)map[(uint8_t)in[i]]);
        return 0;
    }
    if (!del && squeeze && !s2) {
        bool sq[256] = {0};
        for (size_t i = 0; i < n1; i++) sq[set1[i]] = true;
        int prev = -1;
        for (size_t i = 0; i < in_len; i++) {
            uint8_t c = (uint8_t)in[i];
            if (sq[c] && prev == (int)c) continue;
            shbuf_putc(out, (char)c);
            prev = (int)c;
        }
        return 0;
    }
    return -1;
}

static int accel_diff(int argc, char **argv, ShBuf *out) {
    bool unified = false;
    const char *f1 = NULL, *f2 = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-u") == 0) unified = true;
        else if (argv[i][0] == '-') return -1;
        else if (!f1) f1 = argv[i];
        else if (!f2) f2 = argv[i];
        else return -1;
    }
    if (!f1 || !f2) return -1;
    ShBuf b1 = {0}, b2 = {0};
    if (!sh_read_file(f1, &b1) || !sh_read_file(f2, &b2)) {
        shbuf_free(&b1); shbuf_free(&b2);
        return -1;
    }
    if (b1.len == b2.len && (b1.len == 0 || memcmp(b1.data, b2.data, b1.len) == 0)) {
        shbuf_free(&b1); shbuf_free(&b2);
        return 0;
    }
    if (unified) {
        char h[PATH_MAX * 2 + 16];
        int hl = snprintf(h, sizeof(h), "--- %s\n+++ %s\n", f1, f2);
        if (hl > 0) shbuf_push(out, h, (size_t)hl);
    }
    size_t p1 = 0, p2 = 0;
    uint32_t lno = 0;
    while (p1 < b1.len || p2 < b2.len) {
        lno++;
        const char *n1 = p1 < b1.len ? (const char *)memchr(b1.data + p1, '\n', b1.len - p1) : NULL;
        const char *n2 = p2 < b2.len ? (const char *)memchr(b2.data + p2, '\n', b2.len - p2) : NULL;
        size_t l1 = p1 < b1.len ? (n1 ? (size_t)(n1 - (b1.data + p1)) : (b1.len - p1)) : 0;
        size_t l2 = p2 < b2.len ? (n2 ? (size_t)(n2 - (b2.data + p2)) : (b2.len - p2)) : 0;
        bool h1 = (p1 < b1.len), h2 = (p2 < b2.len);
        if (!(h1 && h2 && l1 == l2 && memcmp(b1.data + p1, b2.data + p2, l1) == 0)) {
            if (h1) { shbuf_putc(out, '-'); shbuf_push(out, b1.data + p1, l1); shbuf_putc(out, '\n'); }
            if (h2) { shbuf_putc(out, '+'); shbuf_push(out, b2.data + p2, l2); shbuf_putc(out, '\n'); }
        }
        if (h1) p1 = n1 ? (size_t)(n1 - b1.data) + 1 : b1.len;
        if (h2) p2 = n2 ? (size_t)(n2 - b2.data) + 1 : b2.len;
    }
    shbuf_free(&b1);
    shbuf_free(&b2);
    return 1;
}

static int accel_xargs(BlitzShell *sh, int argc, char **argv,
                       bool has_in, const char *in, size_t in_len, ShBuf *out) {
    if (!has_in) return -1;
    const char *repl = NULL;
    int max_args = 0;
    int cmd_start = 1;
    while (cmd_start < argc && argv[cmd_start][0] == '-') {
        if (strcmp(argv[cmd_start], "-I") == 0 && cmd_start + 1 < argc) {
            repl = argv[cmd_start + 1];
            cmd_start += 2;
        } else if (strcmp(argv[cmd_start], "-n") == 0 && cmd_start + 1 < argc) {
            max_args = atoi(argv[cmd_start + 1]);
            cmd_start += 2;
        } else {
            return -1;
        }
    }

    /* Split stdin into tokens */
    char **items = NULL;
    int nitems = 0, cap = 0;
    size_t pos = 0;
    while (pos < in_len) {
        while (pos < in_len && (repl ? (in[pos] == '\n' || in[pos] == '\r') : isspace((unsigned char)in[pos]))) pos++;
        if (pos >= in_len) break;
        size_t start = pos;
        while (pos < in_len && (repl ? (in[pos] != '\n' && in[pos] != '\r') : !isspace((unsigned char)in[pos]))) pos++;
        if (nitems == cap) {
            cap = cap ? cap * 2 : 32;
            items = (char **)realloc(items, (size_t)cap * sizeof(char *));
        }
        items[nitems++] = strndup(in + start, pos - start);
    }
    if (nitems == 0) { free(items); return 0; }

    int last_rc = 0;
    if (repl) {
        for (int i = 0; i < nitems; i++) {
            ShBuf cmd = {0};
            for (int j = cmd_start; j < argc; j++) {
                if (j > cmd_start) shbuf_putc(&cmd, ' ');
                const char *p = argv[j];
                size_t rlen = strlen(repl);
                while (*p) {
                    const char *m = strstr(p, repl);
                    if (!m) { shbuf_push(&cmd, p, strlen(p)); break; }
                    shbuf_push(&cmd, p, (size_t)(m - p));
                    shbuf_push(&cmd, items[i], strlen(items[i]));
                    p = m + rlen;
                }
            }
            char *sub_out = NULL; size_t sub_len = 0;
            last_rc = blitz_shell_eval_capture(sh, cmd.data ? cmd.data : "", &sub_out, &sub_len);
            if (sub_out && sub_len > 0) shbuf_push(out, sub_out, sub_len);
            free(sub_out);
            shbuf_free(&cmd);
        }
    } else {
        int step = (max_args > 0) ? max_args : nitems;
        for (int i = 0; i < nitems; i += step) {
            ShBuf cmd = {0};
            if (cmd_start >= argc) {
                shbuf_push(&cmd, "echo", 4);
            } else {
                for (int j = cmd_start; j < argc; j++) {
                    if (j > cmd_start) shbuf_putc(&cmd, ' ');
                    shbuf_push(&cmd, argv[j], strlen(argv[j]));
                }
            }
            for (int k = i; k < i + step && k < nitems; k++) {
                shbuf_putc(&cmd, ' ');
                shbuf_putc(&cmd, '\'');
                shbuf_push(&cmd, items[k], strlen(items[k]));
                shbuf_putc(&cmd, '\'');
            }
            char *sub_out = NULL; size_t sub_len = 0;
            last_rc = blitz_shell_eval_capture(sh, cmd.data ? cmd.data : "", &sub_out, &sub_len);
            if (sub_out && sub_len > 0) shbuf_push(out, sub_out, sub_len);
            free(sub_out);
            shbuf_free(&cmd);
        }
    }

    for (int i = 0; i < nitems; i++) free(items[i]);
    free(items);
    return last_rc;
}

/* =========================================================================
 * 4. Instant Workspace Snapshots (`snap` / `undo`) + Parallel Speculative `try`
 * ========================================================================= */
static int sh_builtin_snap(BlitzShell *sh, int argc, char **argv, ShBuf *out) {
    if (argc < 2) {
        for (int i = 0; i < sh->snap_count; i++) {
            char line[64];
            int l = snprintf(line, sizeof(line), "snap #%d (%d files)\n",
                             sh->snaps[i].id, sh->snaps[i].nfiles);
            shbuf_push(out, line, (size_t)l);
        }
        return 0;
    }
    if (sh->snap_count >= SH_SNAP_MAX) {
        /* Evict oldest snapshot */
        ShSnapshot *old = &sh->snaps[0];
        for (int i = 0; i < old->nfiles; i++) { free(old->paths[i]); free(old->backups[i]); }
        free(old->paths); free(old->backups); free(old->lens);
        memmove(&sh->snaps[0], &sh->snaps[1], (SH_SNAP_MAX - 1) * sizeof(ShSnapshot));
        sh->snap_count--;
    }

    ShSnapshot *s = &sh->snaps[sh->snap_count];
    memset(s, 0, sizeof(*s));
    s->id = ++sh->snap_next_id;
    int nf = argc - 1;
    s->paths   = (char **)calloc((size_t)nf, sizeof(char *));
    s->backups = (char **)calloc((size_t)nf, sizeof(char *));
    s->lens    = (size_t *)calloc((size_t)nf, sizeof(size_t));
    for (int i = 1; i < argc; i++) {
        ShBuf fb = {0};
        if (sh_read_file(argv[i], &fb)) {
            s->paths[s->nfiles] = strdup(argv[i]);
            s->backups[s->nfiles] = fb.data ? fb.data : strdup("");
            s->lens[s->nfiles] = fb.len;
            s->nfiles++;
        }
    }
    sh->snap_count++;
    char msg[64];
    int ml = snprintf(msg, sizeof(msg), "snap #%d (%d files)\n", s->id, s->nfiles);
    shbuf_push(out, msg, (size_t)ml);
    return 0;
}

static int sh_builtin_undo(BlitzShell *sh, int argc, char **argv, ShBuf *out) {
    if (sh->snap_count == 0) {
        fprintf(stderr, "undo: no snapshots available\n");
        return 1;
    }
    int target_idx = sh->snap_count - 1;
    if (argc >= 2) {
        int want = atoi(argv[1]);
        target_idx = -1;
        for (int i = sh->snap_count - 1; i >= 0; i--) {
            if (sh->snaps[i].id == want) { target_idx = i; break; }
        }
        if (target_idx < 0) {
            fprintf(stderr, "undo: snap #%d not found\n", want);
            return 1;
        }
    }
    ShSnapshot *s = &sh->snaps[target_idx];
    for (int i = 0; i < s->nfiles; i++) {
        int fd = open(s->paths[i], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all(fd, s->backups[i], s->lens[i]);
            close(fd);
        }
    }
    sh->mut_gen++;
    char msg[64];
    int ml = snprintf(msg, sizeof(msg), "restored snap #%d (%d files)\n", s->id, s->nfiles);
    shbuf_push(out, msg, (size_t)ml);
    return 0;
}

/* Parallel speculative execution:
 *   try --file <path> --test "<test_cmd>" -- "<fix1>" :: "<fix2>" [:: "<fix3>" ...]
 * Runs all candidate fixes in parallel isolated directories, tests each, and atomically
 * commits the first passing winner back into the workspace! */
static int sh_builtin_try(BlitzShell *sh, int argc, char **argv, ShBuf *out) {
    const char *test_cmd = NULL;
    const char *files[16];
    int nfiles = 0;
    const char *cands[8];
    int ncands = 0;

    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
            test_cmd = argv[++i];
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc && nfiles < 16) {
            files[nfiles++] = argv[++i];
        } else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else {
            break;
        }
        i++;
    }
    for (; i < argc && ncands < 8; i++) {
        if (strcmp(argv[i], "::") == 0) continue;
        cands[ncands++] = argv[i];
    }
    if (!test_cmd || ncands == 0) {
        fprintf(stderr, "usage: try [--file F]... --test \"TEST\" -- \"FIX1\" :: \"FIX2\" ...\n");
        return 2;
    }

    char orig_cwd[PATH_MAX];
    if (!getcwd(orig_cwd, sizeof(orig_cwd))) return 1;

    char dirs[8][256];
    pid_t pids[8];
    int rcs[8];
    memset(pids, 0, sizeof(pids));
    for (int c = 0; c < ncands; c++) rcs[c] = 1;

    /* Fork parallel isolated workers */
    for (int c = 0; c < ncands; c++) {
        snprintf(dirs[c], sizeof(dirs[c]), "/tmp/blitz-try-%d-%d", (int)getpid(), c);
        mkdir(dirs[c], 0700);
        for (int f = 0; f < nfiles; f++) {
            ShBuf fb = {0};
            if (sh_read_file(files[f], &fb)) {
                char dst[512];
                const char *bn = strrchr(files[f], '/');
                snprintf(dst, sizeof(dst), "%s/%s", dirs[c], bn ? bn + 1 : files[f]);
                int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd >= 0) { write_all(fd, fb.data ? fb.data : "", fb.len); close(fd); }
                shbuf_free(&fb);
            }
        }
        pid_t pid = fork();
        if (pid == 0) {
            if (chdir(dirs[c]) != 0) _exit(127);
            BlitzShell wsh;
            blitz_shell_init(&wsh);
            int rc1 = blitz_shell_eval(&wsh, cands[c]);
            int rc2 = (rc1 == 0) ? blitz_shell_eval(&wsh, test_cmd) : rc1;
            blitz_shell_destroy(&wsh);
            _exit(rc2 == 0 ? 0 : 1);
        }
        pids[c] = pid;
    }

    int winner = -1;
    for (int c = 0; c < ncands; c++) {
        if (pids[c] > 0) {
            int st = 0;
            while (waitpid(pids[c], &st, 0) < 0 && errno == EINTR) {}
            rcs[c] = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            if (rcs[c] == 0 && winner < 0) winner = c;
        }
    }

    /* Commit winner's modified files atomically back to workspace */
    if (winner >= 0) {
        for (int f = 0; f < nfiles; f++) {
            char src[512];
            const char *bn = strrchr(files[f], '/');
            snprintf(src, sizeof(src), "%s/%s", dirs[winner], bn ? bn + 1 : files[f]);
            ShBuf wb = {0};
            if (sh_read_file(src, &wb)) {
                int fd = open(files[f], O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd >= 0) { write_all(fd, wb.data ? wb.data : "", wb.len); close(fd); }
                shbuf_free(&wb);
            }
        }
        sh->mut_gen++;
    }

    /* Cleanup temp dirs */
    for (int c = 0; c < ncands; c++) {
        for (int f = 0; f < nfiles; f++) {
            char p[512];
            const char *bn = strrchr(files[f], '/');
            snprintf(p, sizeof(p), "%s/%s", dirs[c], bn ? bn + 1 : files[f]);
            unlink(p);
        }
        rmdir(dirs[c]);
    }

    for (int c = 0; c < ncands; c++) {
        char line[256];
        int l = snprintf(line, sizeof(line), "cand #%d [%s]: %s\n",
                         c + 1, rcs[c] == 0 ? (c == winner ? "WINNER" : "PASS") : "FAIL", cands[c]);
        shbuf_push(out, line, (size_t)l);
    }
    return winner >= 0 ? 0 : 1;
}

/* =========================================================================
 * 5. Agent Guardrails & Secret-Redacting Shell (`--safe` / `BLITZ_SAFE=1`)
 * ========================================================================= */
static bool sh_is_tok_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '-';
}

static bool sh_redact_secrets(const char *data, size_t len, ShBuf *out) {
    if (!data || len == 0) return false;
    bool changed = false;
    size_t i = 0;
    while (i < len) {
        const char *tag = NULL;
        size_t match_len = 0;
        size_t rem = len - i;
        if (rem >= 20 && memcmp(data + i, "AKIA", 4) == 0) {
            size_t j = 4;
            while (j < 20 && (isupper((unsigned char)data[i + j]) || isdigit((unsigned char)data[i + j]))) j++;
            if (j == 20) { tag = "[REDACTED:AWS_KEY]"; match_len = 20; }
        } else if (rem >= 24 && memcmp(data + i, "ghp_", 4) == 0) {
            size_t j = 4;
            while (i + j < len && isalnum((unsigned char)data[i + j])) j++;
            if (j >= 24) { tag = "[REDACTED:GITHUB_TOKEN]"; match_len = j; }
        } else if (rem >= 30 && memcmp(data + i, "github_pat_", 11) == 0) {
            size_t j = 11;
            while (i + j < len && (isalnum((unsigned char)data[i + j]) || data[i + j] == '_')) j++;
            if (j >= 30) { tag = "[REDACTED:GITHUB_TOKEN]"; match_len = j; }
        } else if (rem >= 23 && memcmp(data + i, "sk-", 3) == 0) {
            size_t j = 3;
            while (i + j < len && sh_is_tok_char((unsigned char)data[i + j])) j++;
            if (j >= 23) { tag = "[REDACTED:API_KEY]"; match_len = j; }
        } else if (rem >= 23 && memcmp(data + i, "hf_", 3) == 0) {
            size_t j = 3;
            while (i + j < len && isalnum((unsigned char)data[i + j])) j++;
            if (j >= 23) { tag = "[REDACTED:HF_TOKEN]"; match_len = j; }
        } else if (rem >= 16 && memcmp(data + i, "xox", 3) == 0 &&
                   (data[i + 3] == 'b' || data[i + 3] == 'p' || data[i + 3] == 'a') && data[i + 4] == '-') {
            size_t j = 5;
            while (i + j < len && sh_is_tok_char((unsigned char)data[i + j])) j++;
            if (j >= 16) { tag = "[REDACTED:SLACK_TOKEN]"; match_len = j; }
        } else if (rem >= 27 && memcmp(data + i, "-----BEGIN ", 11) == 0) {
            const char *pk = (const char *)memmem(data + i, rem < 64 ? rem : 64, "PRIVATE KEY-----", 16);
            if (pk) {
                const char *epk = (const char *)memmem(pk + 16, len - (size_t)(pk + 16 - data), "-----END ", 9);
                if (epk) {
                    const char *nl = (const char *)memchr(epk, '\n', len - (size_t)(epk - data));
                    match_len = nl ? (size_t)(nl - (data + i)) : (len - i);
                } else {
                    match_len = (size_t)((pk + 16) - (data + i));
                }
                tag = "[REDACTED:PRIVATE_KEY]";
            }
        }
        if (tag) {
            shbuf_push(out, tag, strlen(tag));
            i += match_len;
            changed = true;
        } else {
            shbuf_putc(out, data[i++]);
        }
    }
    return changed;
}

/* Returns 0 if allowed, 126 if blocked by --safe guardrails */
static int sh_safe_check_cmd(BlitzShell *sh, int argc, char **argv) {
    if (!sh->safe_mode || argc <= 0) return 0;
    const char *name = argv[0];

    /* Block catastrophic rm -rf targets */
    if (strcmp(name, "rm") == 0) {
        bool has_r = false, has_f = false;
        const char *home = getenv("HOME");
        for (int i = 1; i < argc; i++) {
            if (argv[i][0] == '-') {
                if (strchr(argv[i], 'r') || strchr(argv[i], 'R')) has_r = true;
                if (strchr(argv[i], 'f')) has_f = true;
                continue;
            }
            const char *t = argv[i];
            if ((has_r && has_f) &&
                (strcmp(t, "/") == 0 || strcmp(t, "/*") == 0 || strcmp(t, ".") == 0 ||
                 strcmp(t, "..") == 0 || strcmp(t, "~") == 0 ||
                 strcmp(t, "/home") == 0 || strcmp(t, "/etc") == 0 ||
                 strcmp(t, "/usr") == 0 || strcmp(t, "/var") == 0 ||
                 (home && strcmp(t, home) == 0))) {
                fprintf(stderr, "[blitz --safe] blocked catastrophic rm on '%s'\n", t);
                return 126;
            }
        }
        /* Auto-snapshot regular files before rm so `undo` can recover them! */
        char *snap_av[32];
        int snap_ac = 1;
        snap_av[0] = (char *)"snap";
        for (int i = 1; i < argc && snap_ac < 31; i++) {
            if (argv[i][0] == '-') continue;
            struct stat st;
            if (stat(argv[i], &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= (4 * 1024 * 1024)) {
                snap_av[snap_ac++] = argv[i];
            }
        }
        if (snap_ac > 1) {
            ShBuf tmp = {0};
            sh_builtin_snap(sh, snap_ac, snap_av, &tmp);
            shbuf_free(&tmp);
        }
    }

    /* Block git push --force / -f and git reset --hard */
    if (strcmp(name, "git") == 0 && argc >= 2) {
        if (strcmp(argv[1], "push") == 0) {
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) {
                    fprintf(stderr, "[blitz --safe] blocked destructive 'git push --force'\n");
                    return 126;
                }
            }
        } else if (strcmp(argv[1], "reset") == 0) {
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--hard") == 0) {
                    fprintf(stderr, "[blitz --safe] blocked destructive 'git reset --hard'\n");
                    return 126;
                }
            }
        }
    }

    if (strncmp(name, "mkfs", 4) == 0) {
        fprintf(stderr, "[blitz --safe] blocked '%s'\n", name);
        return 126;
    }
    return 0;
}

/* =========================================================================
 * 6. In-Memory `awk` Accelerator (common agent idioms: -F, /pat/, {print $N})
 * ========================================================================= */
static int accel_awk(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    char sep = 0; /* 0 = whitespace */
    const char *prog = NULL;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-F") == 0 && i + 1 < argc) {
            sep = argv[++i][0];
            if (argv[i][1] != '\0') return -1;
        } else if (strncmp(argv[i], "-F", 2) == 0) {
            if (argv[i][2] == '\0' || argv[i][3] != '\0') return -1;
            sep = argv[i][2];
        } else if (argv[i][0] == '-') {
            return -1;
        } else if (!prog) {
            prog = argv[i];
        } else if (!file) {
            file = argv[i];
        } else {
            return -1;
        }
    }
    if (!prog) return -1;

    /* Parse optional /pattern/ followed by { print ... } */
    const char *p = prog;
    while (*p && isspace((unsigned char)*p)) p++;
    char pat[256] = {0};
    bool has_pat = false;
    if (*p == '/') {
        p++;
        const char *pe = strchr(p, '/');
        if (!pe || (size_t)(pe - p) >= sizeof(pat)) return -1;
        memcpy(pat, p, (size_t)(pe - p));
        pat[pe - p] = '\0';
        has_pat = true;
        p = pe + 1;
        while (*p && isspace((unsigned char)*p)) p++;
    }
    if (*p != '{') return -1;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (strncmp(p, "print", 5) != 0) return -1;
    p += 5;
    if (*p && !isspace((unsigned char)*p) && *p != '}' && *p != '$') return -1;

    /* Parse print arguments: $0, $1..$32, $NF, "literal" */
    typedef struct { int field; char lit[64]; bool is_lit; bool is_nf; } AwkArg;
    AwkArg args[16];
    int nargs = 0;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == '}') { p++; break; }
        if (*p == ';') { p++; continue; }
        if (nargs >= 16) return -1;
        if (*p == '$') {
            p++;
            if (strncmp(p, "NF", 2) == 0 && !isalnum((unsigned char)p[2])) {
                args[nargs++] = (AwkArg){ .field = -1, .is_lit = false, .is_nf = true };
                p += 2;
            } else if (isdigit((unsigned char)*p)) {
                int fn = 0;
                while (isdigit((unsigned char)*p)) fn = fn * 10 + (*p++ - '0');
                args[nargs++] = (AwkArg){ .field = fn, .is_lit = false, .is_nf = false };
            } else {
                return -1;
            }
        } else if (*p == '"') {
            p++;
            size_t li = 0;
            while (*p && *p != '"' && li + 1 < 64) args[nargs].lit[li++] = *p++;
            if (*p != '"') return -1;
            p++;
            args[nargs].lit[li] = '\0';
            args[nargs].is_lit = true;
            args[nargs].is_nf = false;
            nargs++;
        } else {
            return -1;
        }
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '\0') return -1;

    ShBuf fbuf = {0};
    if (file) {
        if (!sh_read_file(file, &fbuf)) return 1;
        in = fbuf.data ? fbuf.data : "";
        in_len = fbuf.len;
    } else if (!has_in) {
        return -1;
    }

    const char *cur = in, *end = in + in_len;
    while (cur < end) {
        const char *nl = (const char *)memchr(cur, '\n', (size_t)(end - cur));
        size_t llen = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
        if (!has_pat || memmem(cur, llen, pat, strlen(pat)) != NULL) {
            if (nargs == 0) {
                shbuf_push(out, cur, llen);
                shbuf_putc(out, '\n');
            } else {
                const char *fs[64];
                size_t fl[64];
                int nf = 0;
                if (sep == 0) {
                    const char *q = cur, *le = cur + llen;
                    while (q < le && nf < 64) {
                        while (q < le && (*q == ' ' || *q == '\t')) q++;
                        if (q >= le) break;
                        fs[nf] = q;
                        while (q < le && *q != ' ' && *q != '\t') q++;
                        fl[nf] = (size_t)(q - fs[nf]);
                        nf++;
                    }
                } else {
                    const char *q = cur, *le = cur + llen;
                    while (nf < 64) {
                        fs[nf] = q;
                        const char *sp = (const char *)memchr(q, sep, (size_t)(le - q));
                        fl[nf] = sp ? (size_t)(sp - q) : (size_t)(le - q);
                        nf++;
                        if (!sp) break;
                        q = sp + 1;
                    }
                }
                for (int a = 0; a < nargs; a++) {
                    if (a > 0 && !args[a].is_lit && !args[a - 1].is_lit) shbuf_putc(out, ' ');
                    if (args[a].is_lit) {
                        shbuf_push(out, args[a].lit, strlen(args[a].lit));
                    } else if (args[a].is_nf) {
                        if (nf > 0) shbuf_push(out, fs[nf - 1], fl[nf - 1]);
                    } else if (args[a].field == 0) {
                        shbuf_push(out, cur, llen);
                    } else if (args[a].field >= 1 && args[a].field <= nf) {
                        shbuf_push(out, fs[args[a].field - 1], fl[args[a].field - 1]);
                    }
                }
                shbuf_putc(out, '\n');
            }
        }
        cur = nl ? nl + 1 : end;
    }
    shbuf_free(&fbuf);
    return 0;
}

/* =========================================================================
 * 7. In-Memory `jq` Fast Path (zero-fork `.a.b` / `-r` over files OR stdin)
 * ========================================================================= */
static const char *jq_skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *jq_skip_val(const char *p, const char *end) {
    p = jq_skip_ws(p, end);
    if (p >= end) return end;
    if (*p == '"') {
        p++;
        while (p < end) {
            if (*p == '\\' && p + 1 < end) { p += 2; continue; }
            if (*p == '"') return p + 1;
            p++;
        }
        return end;
    }
    if (*p == '{' || *p == '[') {
        char open_c = *p, close_c = (*p == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (p < end && depth > 0) {
            if (*p == '"') { p = jq_skip_val(p, end); continue; }
            if (*p == open_c) depth++;
            else if (*p == close_c) depth--;
            p++;
        }
        return p;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

static int accel_jq(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool raw = false;
    const char *filter = NULL;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--raw-output") == 0) raw = true;
        else if (argv[i][0] == '-') return -1;
        else if (!filter) filter = argv[i];
        else if (!file) file = argv[i];
        else return -1;
    }
    if (!filter || filter[0] != '.' || filter[1] == '\0') return -1;
    for (const char *p = filter + 1; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.' && *p != '-') return -1;
    }
    ShBuf fbuf = {0};
    const char *buf = in;
    size_t blen = in_len;
    if (file) {
        if (!sh_read_file(file, &fbuf)) return -1;
        buf = fbuf.data; blen = fbuf.len;
    } else if (!has_in) {
        return -1;
    }
    const char *cur = jq_skip_ws(buf, buf + blen);
    const char *end = buf + blen;
    const char *kp = filter + 1;
    while (*kp) {
        const char *dot = strchr(kp, '.');
        size_t klen = dot ? (size_t)(dot - kp) : strlen(kp);
        if (cur >= end || *cur != '{') { shbuf_free(&fbuf); return -1; }
        cur++;
        bool found = false;
        while (cur < end) {
            cur = jq_skip_ws(cur, end);
            if (cur >= end || *cur == '}') break;
            if (*cur != '"') { shbuf_free(&fbuf); return -1; }
            const char *ks = cur + 1;
            const char *ke = jq_skip_val(cur, end);
            if (ke <= ks) { shbuf_free(&fbuf); return -1; }
            size_t found_klen = (size_t)((ke - 1) - ks);
            cur = jq_skip_ws(ke, end);
            if (cur >= end || *cur != ':') { shbuf_free(&fbuf); return -1; }
            cur = jq_skip_ws(cur + 1, end);
            const char *vs = cur;
            const char *ve = jq_skip_val(vs, end);
            if (found_klen == klen && memcmp(ks, kp, klen) == 0) {
                cur = vs;
                end = ve;
                found = true;
                break;
            }
            cur = jq_skip_ws(ve, end);
            if (cur < end && *cur == ',') cur++;
        }
        if (!found) {
            shbuf_push(out, "null\n", 5);
            shbuf_free(&fbuf);
            return 0;
        }
        kp = dot ? dot + 1 : kp + klen;
    }
    if (raw && cur < end && *cur == '"' && end - cur >= 2 && *(end - 1) == '"') {
        /* Unescape simple JSON string or fall back if complex \u escape */
        for (const char *s = cur + 1; s < end - 1; s++) {
            if (*s == '\\' && s + 1 < end - 1) {
                char nc = *(++s);
                if (nc == 'n') shbuf_putc(out, '\n');
                else if (nc == 't') shbuf_putc(out, '\t');
                else if (nc == 'r') shbuf_putc(out, '\r');
                else if (nc == '"' || nc == '\\' || nc == '/') shbuf_putc(out, nc);
                else { shbuf_free(&fbuf); return -1; }
            } else {
                shbuf_putc(out, *s);
            }
        }
        shbuf_putc(out, '\n');
    } else if (cur < end && (*cur == '{' || *cur == '[')) {
        shbuf_free(&fbuf);
        return -1; /* pretty-printing objects/arrays -> let real jq format */
    } else {
        shbuf_push(out, cur, (size_t)(end - cur));
        shbuf_putc(out, '\n');
    }
    shbuf_free(&fbuf);
    return 0;
}

/* =========================================================================
 * 8. Persistent Warm Python3 Worker (~100x faster `python3 -c "..."`)
 *    + Content-Addressed External Build/Test Cache (`pytest`/`tsc`/`mypy`)
 * ========================================================================= */
static bool sh_read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return true;
}

static void sh_py_worker_stop(BlitzShell *sh) {
    if (sh->py_in_fd >= 0)  { close(sh->py_in_fd);  sh->py_in_fd = -1; }
    if (sh->py_out_fd >= 0) { close(sh->py_out_fd); sh->py_out_fd = -1; }
    if (sh->py_pid > 0) {
        int st = 0;
        waitpid((pid_t)sh->py_pid, &st, WNOHANG);
        sh->py_pid = 0;
    }
}

static bool sh_py_worker_start(BlitzShell *sh) {
    if (sh->py_pid > 0 && sh->py_in_fd >= 0 && sh->py_out_fd >= 0) return true;
    int to_py[2], from_py[2];
    if (pipe(to_py) != 0) return false;
    if (pipe(from_py) != 0) { close(to_py[0]); close(to_py[1]); return false; }

    static const char *worker_code =
        "import io,os,struct,sys,traceback\n"
        "rb=sys.stdin.buffer; wb=sys.stdout.buffer\n"
        "while True:\n"
        " hdr=rb.read(8)\n"
        " if len(hdr)<8: break\n"
        " cl,kl=struct.unpack('<II',hdr)\n"
        " cwd=rb.read(cl).decode('utf-8','replace')\n"
        " code=rb.read(kl).decode('utf-8','replace')\n"
        " out=io.StringIO(); rc=0\n"
        " old_o,old_e=sys.stdout,sys.stderr\n"
        " sys.stdout=out; sys.stderr=out\n"
        " try:\n"
        "  os.chdir(cwd)\n"
        "  exec(compile(code,'<blitz-py>','exec'),{'__name__':'__main__'})\n"
        " except SystemExit as e:\n"
        "  rc=e.code if isinstance(e.code,int) else (0 if e.code is None else 1)\n"
        " except Exception:\n"
        "  traceback.print_exc(); rc=1\n"
        " finally:\n"
        "  sys.stdout=old_o; sys.stderr=old_e\n"
        " b=out.getvalue().encode('utf-8','replace')\n"
        " wb.write(struct.pack('<iI',rc,len(b))); wb.write(b); wb.flush()\n";

    pid_t pid = fork();
    if (pid < 0) {
        close(to_py[0]); close(to_py[1]); close(from_py[0]); close(from_py[1]);
        return false;
    }
    if (pid == 0) {
        dup2(to_py[0], 0);
        dup2(from_py[1], 1);
        for (int fd = 3; fd < 128; fd++) close(fd);
        execlp("python3", "python3", "-u", "-c", worker_code, (char *)NULL);
        _exit(127);
    }
    close(to_py[0]);
    close(from_py[1]);
    fcntl(to_py[1], F_SETFD, FD_CLOEXEC);
    fcntl(from_py[0], F_SETFD, FD_CLOEXEC);
    sh->py_pid = (int)pid;
    sh->py_in_fd = to_py[1];
    sh->py_out_fd = from_py[0];
    return true;
}

static bool sh_write_exact(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return false;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return true;
}

/* Auto-spawning cross-process warm Python daemon (/tmp/blitz-py-<uid>.sock).
 * Accelerates standalone `blitz-sh -c`/`-C` invocations of `python3 -c` and
 * `python3 - <<'PY'` by 20x-30x (~1.5 ms vs ~35 ms cold start) with 60s idle auto-exit. */
static int sh_try_py_daemon(const char *code, size_t code_len, ShBuf *out) {
    const char *env_pd = getenv("BLITZ_PY_DAEMON");
    if (env_pd && env_pd[0] == '0') return -1;
    if (getenv("VIRTUAL_ENV") || getenv("PYTHONPATH")) return -1;
    if (code_len == 0 || code_len > 256 * 1024) return -1;
    if (strstr(code, "os._exit") || strstr(code, "os.fork") ||
        strstr(code, "sys.stdin") || strstr(code, "input(") || strstr(code, "sys.argv"))
        return -1;

    char spath[64];
    snprintf(spath, sizeof(spath), "/tmp/blitz-py-%u.sock", (unsigned)getuid());

    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, spath, strlen(spath) + 1);

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        /* Spawn detached 60s-idle-timeout daemon in background; return -1 so call #1 has 0 wait */
        pid_t p = fork();
        if (p == 0) {
            if (fork() == 0) {
                setsid();
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
                for (int fd = 3; fd < 64; fd++) close(fd);
                static const char *DAEMON_PY =
                    "import os,sys,io,socket,struct,traceback,re,json,math,glob,collections,itertools,pathlib,subprocess\n"
                    "sp=sys.argv[1]\n"
                    "try: os.unlink(sp)\n"
                    "except OSError: pass\n"
                    "os.umask(0o177)\n"
                    "srv=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)\n"
                    "srv.bind(sp)\n"
                    "srv.listen(16)\n"
                    "srv.settimeout(60.0)\n"
                    "def rx(c,n):\n"
                    " b=bytearray()\n"
                    " while len(b)<n:\n"
                    "  k=c.recv(n-len(b))\n"
                    "  if not k: return None\n"
                    "  b.extend(k)\n"
                    " return bytes(b)\n"
                    "try:\n"
                    " while True:\n"
                    "  try: c,_=srv.accept()\n"
                    "  except socket.timeout: break\n"
                    "  try:\n"
                    "   h=rx(c,8)\n"
                    "   if not h: continue\n"
                    "   cl,kl=struct.unpack('<II',h)\n"
                    "   cwd=rx(c,cl).decode('utf-8','replace')\n"
                    "   code=rx(c,kl).decode('utf-8','replace')\n"
                    "   os.chdir(cwd)\n"
                    "   buf=io.StringIO(); rc=0; o1,o2=sys.stdout,sys.stderr\n"
                    "   sys.stdout=buf; sys.stderr=buf\n"
                    "   try: exec(compile(code,'<blitz>','exec'),{'__name__':'__main__'})\n"
                    "   except SystemExit as e:\n"
                    "    rc=e.code if isinstance(e.code,int) else (0 if e.code is None else 1)\n"
                    "   except BaseException:\n"
                    "    rc=1; traceback.print_exc()\n"
                    "   finally: sys.stdout,sys.stderr=o1,o2\n"
                    "   res=buf.getvalue().encode('utf-8','replace')\n"
                    "   c.sendall(struct.pack('<iI',rc,len(res))+res)\n"
                    "  except Exception: pass\n"
                    "  finally: c.close()\n"
                    "finally:\n"
                    " srv.close()\n"
                    " try: os.unlink(sp)\n"
                    " except OSError: pass\n";
                char *args[] = { "python3", "-S", "-c", (char *)DAEMON_PY, spath, NULL };
                /* Use normal python3 so stdlib site-packages (pandas/yaml/etc) are available */
                args[1] = "-c"; args[2] = (char *)DAEMON_PY; args[3] = spath; args[4] = NULL;
                execvp("python3", args);
                _exit(127);
            }
            _exit(0);
        } else if (p > 0) {
            int st = 0;
            waitpid(p, &st, 0);
        }
        return -1;
    }

    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, ".");
    uint32_t hdr[2] = { (uint32_t)strlen(cwd), (uint32_t)code_len };
    if (!sh_write_exact(s, hdr, 8) ||
        !sh_write_exact(s, cwd, hdr[0]) ||
        !sh_write_exact(s, code, hdr[1])) {
        close(s);
        return -1;
    }
    uint8_t rhdr[8];
    if (!sh_read_exact(s, rhdr, 8)) { close(s); return -1; }
    int32_t rc = 0; uint32_t olen = 0;
    memcpy(&rc, rhdr, 4);
    memcpy(&olen, rhdr + 4, 4);
    if (olen > 16U * 1024U * 1024U) { close(s); return -1; }
    if (olen > 0) {
        char *rb = (char *)malloc(olen);
        if (!rb || !sh_read_exact(s, rb, olen)) { free(rb); close(s); return -1; }
        shbuf_push(out, rb, olen);
        free(rb);
    }
    close(s);
    return (int)rc;
}

/* Accelerate `python3 <script.py>` via the cross-process warm Python daemon */
static int sh_try_py_script_daemon(const char *path, ShBuf *out) {
    if (!path) return -1;
    size_t plen = strlen(path);
    if (plen < 4 || strcmp(path + plen - 3, ".py") != 0) return -1;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 128 * 1024)
        return -1;
    ShBuf src = {0};
    if (!sh_read_file(path, &src)) { shbuf_free(&src); return -1; }
    if (memchr(src.data, 0, src.len) != NULL ||
        strstr(src.data, "os._exit") || strstr(src.data, "os.fork") ||
        strstr(src.data, "sys.stdin") || strstr(src.data, "input(") ||
        strstr(src.data, "sys.argv") || strstr(src.data, "multiprocessing") ||
        strstr(src.data, "threading")) {
        shbuf_free(&src);
        return -1;
    }
    char abs_p[PATH_MAX];
    const char *use_p = realpath(path, abs_p) ? abs_p : path;
    /* Wrap with __file__ and sys.path cleanup */
    ShBuf wrapped = {0};
    shbuf_puts(&wrapped, "import os as _bo, sys as _bs\n__file__ = ");
    shbuf_putc(&wrapped, '\'');
    for (const char *c = use_p; *c; c++) {
        if (*c == '\'' || *c == '\\') shbuf_putc(&wrapped, '\\');
        shbuf_putc(&wrapped, *c);
    }
    shbuf_puts(&wrapped, "'\n_bd = _bo.path.dirname(__file__)\n_bp = _bd not in _bs.path\nif _bp: _bs.path.insert(0, _bd)\ntry:\n");
    /* Run via compile() so indentation of script is untouched */
    shbuf_puts(&wrapped, "    exec(compile(open(__file__,'r',encoding='utf-8').read(), __file__, 'exec'), {'__name__':'__main__','__file__':__file__})\n");
    shbuf_puts(&wrapped, "finally:\n    if _bp and _bd in _bs.path: _bs.path.remove(_bd)\n");
    shbuf_free(&src);
    int rc = sh_try_py_daemon(wrapped.data, wrapped.len, out);
    shbuf_free(&wrapped);
    return rc;
}

/* Auto-spawning cross-process warm Node.js daemon (/tmp/blitz-node-<uid>.sock). */
static int sh_try_node_daemon(const char *code, size_t code_len, ShBuf *out) {
    const char *dis = getenv("BLITZ_NODE_DAEMON");
    if (dis && dis[0] == '0') return -1;
    if (code_len == 0 || code_len > 256 * 1024) return -1;
    if (strstr(code, "process.exit") || strstr(code, "process.stdin") ||
        strstr(code, "setTimeout") || strstr(code, "setInterval") ||
        strstr(code, "child_process") || strstr(code, "async ") ||
        strstr(code, "await ")) return -1;

    char spath[64];
    snprintf(spath, sizeof(spath), "/tmp/blitz-node-%u.sock", (unsigned)getuid());

    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, spath, strlen(spath) + 1);

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        pid_t p = fork();
        if (p == 0) {
            if (fork() == 0) {
                setsid();
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
                for (int fd = 3; fd < 64; fd++) close(fd);
                static const char *DAEMON_JS =
                    "const fs=require('fs'),net=require('net'),vm=require('vm'),util=require('util');\n"
                    "const sp=process.argv[1];\n"
                    "try{fs.unlinkSync(sp);}catch(e){}\n"
                    "let timer=null;\n"
                    "const srv=net.createServer((c)=>{\n"
                    " if(timer) clearTimeout(timer);\n"
                    " let buf=Buffer.alloc(0);\n"
                    " c.on('data',(ch)=>{\n"
                    "  buf=Buffer.concat([buf,ch]);\n"
                    "  if(buf.length<8) return;\n"
                    "  const cl=buf.readUInt32LE(0), kl=buf.readUInt32LE(4);\n"
                    "  if(buf.length<8+cl+kl) return;\n"
                    "  const cwd=buf.subarray(8,8+cl).toString('utf8');\n"
                    "  const code=buf.subarray(8+cl,8+cl+kl).toString('utf8');\n"
                    "  let out='', rc=0;\n"
                    "  const origW=process.stdout.write.bind(process.stdout);\n"
                    "  const origE=process.stderr.write.bind(process.stderr);\n"
                    "  const cap=(s)=>{out+=typeof s==='string'?s:s.toString('utf8');return true;};\n"
                    "  const con={log:(...a)=>{out+=util.format(...a)+'\\n';},error:(...a)=>{out+=util.format(...a)+'\\n';},warn:(...a)=>{out+=util.format(...a)+'\\n';}};\n"
                    "  try{\n"
                    "   process.chdir(cwd);\n"
                    "   process.stdout.write=cap; process.stderr.write=cap;\n"
                    "   vm.runInNewContext(code,{require,process,console:con,Buffer,URL,URLSearchParams,TextEncoder,TextDecoder});\n"
                    "  }catch(e){ rc=1; out+=(e&&e.stack?e.stack:String(e))+'\\n'; }\n"
                    "  finally{ process.stdout.write=origW; process.stderr.write=origE; }\n"
                    "  const rb=Buffer.from(out,'utf8');\n"
                    "  const rh=Buffer.alloc(8); rh.writeInt32LE(rc,0); rh.writeUInt32LE(rb.length,4);\n"
                    "  c.end(Buffer.concat([rh,rb]));\n"
                    "  timer=setTimeout(()=>{srv.close();try{fs.unlinkSync(sp);}catch(e){}process.exit(0);},60000);\n"
                    " });\n"
                    "});\n"
                    "srv.listen(sp,()=>{try{fs.chmodSync(sp,0o600);}catch(e){}});\n"
                    "timer=setTimeout(()=>{srv.close();try{fs.unlinkSync(sp);}catch(e){}process.exit(0);},60000);\n";
                char *args[] = { "node", "-e", (char *)DAEMON_JS, spath, NULL };
                execvp("node", args);
                _exit(127);
            }
            _exit(0);
        } else if (p > 0) {
            int st = 0;
            waitpid(p, &st, 0);
        }
        return -1;
    }

    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, ".");
    uint32_t hdr[2] = { (uint32_t)strlen(cwd), (uint32_t)code_len };
    if (!sh_write_exact(s, hdr, 8) ||
        !sh_write_exact(s, cwd, hdr[0]) ||
        !sh_write_exact(s, code, hdr[1])) {
        close(s);
        return -1;
    }
    uint8_t rhdr[8];
    if (!sh_read_exact(s, rhdr, 8)) { close(s); return -1; }
    int32_t rc = 0; uint32_t olen = 0;
    memcpy(&rc, rhdr, 4);
    memcpy(&olen, rhdr + 4, 4);
    if (olen > 16U * 1024U * 1024U) { close(s); return -1; }
    if (olen > 0) {
        char *rb = (char *)malloc(olen);
        if (!rb || !sh_read_exact(s, rb, olen)) { free(rb); close(s); return -1; }
        shbuf_push(out, rb, olen);
        free(rb);
    }
    close(s);
    return (int)rc;
}

static int sh_try_warm_python(BlitzShell *sh, int argc, char **argv, ShBuf *out) {
    if (!sh->accel_unix || argc != 3) return -1;
    if (strcmp(argv[0], "python3") != 0 && strcmp(argv[0], "python") != 0) return -1;
    if (strcmp(argv[1], "-c") != 0) return -1;
    const char *env_wp = getenv("BLITZ_WARM_PY");
    if (env_wp && env_wp[0] == '0') return -1;
    const char *code = argv[2];
    /* Skip worker if snippet uses os._exit, fork, or reads stdin directly */
    if (strstr(code, "os._exit") || strstr(code, "os.fork") || strstr(code, "sys.stdin") || strstr(code, "input(")) {
        return -1;
    }
    /* If no in-shell worker is running yet, try cross-process warm daemon first (zero startup!) */
    if (sh->py_pid <= 0) {
        int drc = sh_try_py_daemon(code, strlen(code), out);
        if (drc >= 0) return drc;
    }
    if (!sh_py_worker_start(sh)) return -1;
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, ".");
    uint32_t hdr[2] = { (uint32_t)strlen(cwd), (uint32_t)strlen(code) };
    if (!sh_write_exact(sh->py_in_fd, hdr, 8) ||
        !sh_write_exact(sh->py_in_fd, cwd, hdr[0]) ||
        !sh_write_exact(sh->py_in_fd, code, hdr[1])) {
        sh_py_worker_stop(sh);
        return -1;
    }
    int32_t rc = 0;
    uint32_t olen = 0;
    uint8_t rhdr[8];
    if (!sh_read_exact(sh->py_out_fd, rhdr, 8)) {
        sh_py_worker_stop(sh);
        return -1;
    }
    memcpy(&rc, rhdr, 4);
    memcpy(&olen, rhdr + 4, 4);
    if (olen > 16U * 1024U * 1024U) {
        sh_py_worker_stop(sh);
        return -1;
    }
    if (olen > 0) {
        char *rb = (char *)malloc(olen);
        if (!rb || !sh_read_exact(sh->py_out_fd, rb, olen)) {
            free(rb);
            sh_py_worker_stop(sh);
            return -1;
        }
        shbuf_push(out, rb, olen);
        free(rb);
    }
    return (int)rc;
}

static bool sh_is_cacheable_ext_tool(const char *cmd) {
    return strcmp(cmd, "pytest") == 0 || strcmp(cmd, "tsc") == 0 ||
           strcmp(cmd, "mypy") == 0   || strcmp(cmd, "ruff") == 0 ||
           strcmp(cmd, "eslint") == 0 || strcmp(cmd, "flake8") == 0;
}

static uint64_t sh_tree_fingerprint(const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    uint64_t h = 0xcbf29ce484222325ULL;
    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(d)) != NULL && count < 512) {
        if (ent->d_name[0] == '.') continue;
        if (strcmp(ent->d_name, "node_modules") == 0 || strcmp(ent->d_name, "__pycache__") == 0 ||
            strcmp(ent->d_name, "target") == 0 || strcmp(ent->d_name, "dist") == 0) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        h ^= blitz_hash64(ent->d_name, strlen(ent->d_name));
        h ^= ((uint64_t)BLITZ_ST_MTIME_SEC(st) << 32) ^ (uint64_t)BLITZ_ST_MTIME_NSEC(st);
        h ^= ((uint64_t)st.st_size << 13) ^ (uint64_t)st.st_ino;
        if (S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 8192 && count < 32) {
            int ffd = open(path, O_RDONLY);
            if (ffd >= 0) {
                char sb[128];
                ssize_t nr = read(ffd, sb, sizeof(sb));
                if (nr > 0) h ^= blitz_hash64(sb, (size_t)nr);
                if (st.st_size > 128) {
                    ssize_t tr = pread(ffd, sb, 64, st.st_size - 64);
                    if (tr > 0) h ^= blitz_hash64(sb, (size_t)tr) * 0x9e3779b97f4a7c15ULL;
                }
                close(ffd);
            }
        }
        h *= 0x100000001b3ULL;
        count++;
        if (depth > 0 && S_ISDIR(st.st_mode)) {
            h ^= sh_tree_fingerprint(path, depth - 1);
        }
    }
    closedir(d);
    return h;
}

/* =========================================================================
 * Persistent On-Disk Content-Addressed Cache for pytest/tsc/mypy/ruff/eslint
 * Works across separate `blitz-sh -c` invocations! (~0.5ms vs 2-30s)
 * ========================================================================= */
static bool sh_disk_cache_path(uint64_t key, uint64_t fp, char *out, size_t cap) {
    const char *dis = getenv("BLITZ_CACHE");
    if (dis && strcmp(dis, "0") == 0) return false;
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char dir[PATH_MAX];
    if (xdg && xdg[0]) {
        mkdir(xdg, 0755);
        snprintf(dir, sizeof(dir), "%s/blitz", xdg);
        mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/blitz/exec", xdg);
        mkdir(dir, 0755);
    } else if (home && home[0]) {
        snprintf(dir, sizeof(dir), "%s/.cache", home);
        mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/.cache/blitz", home);
        mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/.cache/blitz/exec", home);
        mkdir(dir, 0755);
    } else {
        return false;
    }
    snprintf(out, cap, "%s/%016llx_%016llx.bin", dir,
             (unsigned long long)key, (unsigned long long)fp);
    return true;
}

static bool sh_disk_cache_get(uint64_t key, uint64_t fp, int *rc_out, ShBuf *out) {
    char path[PATH_MAX];
    if (!sh_disk_cache_path(key, fp, path, sizeof(path))) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint32_t hdr[3];
    if (!sh_read_exact(fd, hdr, sizeof(hdr)) || hdr[0] != 0x31435A42U || hdr[2] > 262144U) {
        close(fd);
        return false;
    }
    *rc_out = (int)(int32_t)hdr[1];
    uint32_t len = hdr[2];
    if (len > 0) {
        char *buf = (char *)malloc(len);
        if (!buf || !sh_read_exact(fd, buf, len)) {
            free(buf);
            close(fd);
            return false;
        }
        shbuf_push(out, buf, len);
        free(buf);
    }
    close(fd);
    return true;
}

static void sh_disk_cache_put(uint64_t key, uint64_t fp, int rc, const char *data, size_t len) {
    if (len > 262144U) return;
    char path[PATH_MAX], tmp[PATH_MAX + 32];
    if (!sh_disk_cache_path(key, fp, path, sizeof(path))) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    uint32_t hdr[3] = { 0x31435A42U, (uint32_t)(int32_t)rc, (uint32_t)len };
    bool ok = sh_write_exact(fd, hdr, sizeof(hdr)) &&
              (len == 0 || sh_write_exact(fd, data, len));
    close(fd);
    if (ok) rename(tmp, path);
    else unlink(tmp);
}

/* =========================================================================
 * Warm Persistent Node.js Worker (`node -e "..."`, ~350x faster than cold node)
 * ========================================================================= */
static void sh_node_worker_stop(BlitzShell *sh) {
    if (sh->node_in_fd >= 0)  { close(sh->node_in_fd);  sh->node_in_fd = -1; }
    if (sh->node_out_fd >= 0) { close(sh->node_out_fd); sh->node_out_fd = -1; }
    if (sh->node_pid > 0) {
        int st = 0;
        if (waitpid((pid_t)sh->node_pid, &st, WNOHANG) == 0) {
            kill((pid_t)sh->node_pid, SIGTERM);
            waitpid((pid_t)sh->node_pid, &st, 0);
        }
        sh->node_pid = 0;
    }
}

static bool sh_node_worker_start(BlitzShell *sh) {
    if (sh->node_pid > 0 && sh->node_in_fd >= 0 && sh->node_out_fd >= 0) return true;
    sh_node_worker_stop(sh);
    int to_n[2], from_n[2];
    if (pipe(to_n) != 0) return false;
    if (pipe(from_n) != 0) { close(to_n[0]); close(to_n[1]); return false; }
    static const char *node_worker_js =
        "const fs=require('fs'),vm=require('vm'),util=require('util');"
        "const origW=process.stdout.write.bind(process.stdout);"
        "function rd(n){const b=Buffer.allocUnsafe(n);let o=0;while(o<n){"
        "try{const r=fs.readSync(0,b,o,n-o,null);if(r===0)return null;o+=r;}"
        "catch(e){if(e.code==='EAGAIN')continue;return null;}}return b;}"
        "while(true){"
        "const h=rd(8);if(!h)break;"
        "const cl=h.readUInt32LE(0),kl=h.readUInt32LE(4);"
        "const cw=rd(cl),cd=rd(kl);if(!cw||!cd)break;"
        "let out=[],rc=0;"
        "const cap=(...a)=>{out.push(util.format(...a)+'\\n');};"
        "const origLog=console.log,origErr=console.error,origWarn=console.warn;"
        "const origOut=process.stdout.write,origErrW=process.stderr.write;"
        "console.log=cap;console.error=cap;console.warn=cap;"
        "process.stdout.write=(s)=>{out.push(String(s));return true;};"
        "process.stderr.write=(s)=>{out.push(String(s));return true;};"
        "try{process.chdir(cw.toString('utf8'));"
        "vm.runInThisContext(cd.toString('utf8'));}"
        "catch(e){out.push((e&&e.stack?e.stack:String(e))+'\\n');rc=1;}"
        "finally{console.log=origLog;console.error=origErr;console.warn=origWarn;"
        "process.stdout.write=origOut;process.stderr.write=origErrW;}"
        "const pay=Buffer.from(out.join(''),'utf8');"
        "const rh=Buffer.allocUnsafe(8);rh.writeInt32LE(rc,0);rh.writeUInt32LE(pay.length,4);"
        "origW(rh);if(pay.length)origW(pay);}";
    pid_t pid = fork();
    if (pid < 0) {
        close(to_n[0]); close(to_n[1]); close(from_n[0]); close(from_n[1]);
        return false;
    }
    if (pid == 0) {
        dup2(to_n[0], 0);
        dup2(from_n[1], 1);
        for (int fd = 3; fd < 128; fd++) close(fd);
        execlp("node", "node", "-e", node_worker_js, (char *)NULL);
        _exit(127);
    }
    close(to_n[0]);
    close(from_n[1]);
    fcntl(to_n[1], F_SETFD, FD_CLOEXEC);
    fcntl(from_n[0], F_SETFD, FD_CLOEXEC);
    sh->node_pid = (int)pid;
    sh->node_in_fd = to_n[1];
    sh->node_out_fd = from_n[0];
    return true;
}

static int sh_try_warm_node(BlitzShell *sh, int argc, char **argv, ShBuf *out) {
    const char *dis = getenv("BLITZ_WARM_NODE");
    if (dis && strcmp(dis, "0") == 0) return -1;
    if (argc != 3) return -1;
    if (strcmp(argv[0], "node") != 0) return -1;
    if (strcmp(argv[1], "-e") != 0) return -1;
    const char *code = argv[2];
    if (strstr(code, "process.exit") || strstr(code, "process.stdin") ||
        strstr(code, "setTimeout") || strstr(code, "setInterval") ||
        strstr(code, "child_process") || strstr(code, "async ")) return -1;
    if (sh->node_pid <= 0) {
        int drc = sh_try_node_daemon(code, strlen(code), out);
        if (drc >= 0) return drc;
    }
    if (!sh_node_worker_start(sh)) return -1;
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, ".");
    uint32_t cl = (uint32_t)strlen(cwd), kl = (uint32_t)strlen(code);
    uint8_t hdr[8];
    memcpy(hdr, &cl, 4);
    memcpy(hdr + 4, &kl, 4);
    if (!sh_write_exact(sh->node_in_fd, hdr, 8) ||
        !sh_write_exact(sh->node_in_fd, cwd, cl) ||
        !sh_write_exact(sh->node_in_fd, code, kl)) {
        sh_node_worker_stop(sh);
        return -1;
    }
    uint8_t rhdr[8];
    int32_t rc = 0;
    uint32_t olen = 0;
    if (!sh_read_exact(sh->node_out_fd, rhdr, 8)) {
        sh_node_worker_stop(sh);
        return -1;
    }
    memcpy(&rc, rhdr, 4);
    memcpy(&olen, rhdr + 4, 4);
    if (olen > 16U * 1024U * 1024U) {
        sh_node_worker_stop(sh);
        return -1;
    }
    if (olen > 0) {
        char *rb = (char *)malloc(olen);
        if (!rb || !sh_read_exact(sh->node_out_fd, rb, olen)) {
            free(rb);
            sh_node_worker_stop(sh);
            return -1;
        }
        shbuf_push(out, rb, olen);
        free(rb);
    }
    return (int)rc;
}

/* =========================================================================
 * Zero-Fork POSIX & Coreutils Builtins (test/[, dirname, basename, realpath,
 * mkdir, touch, mv, seq, which, base64) — 100x-1000x faster than forking!
 * ========================================================================= */
static int sh_mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) return -1;
    memcpy(tmp, path, n + 1);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int sh_try_posix_builtin(BlitzShell *sh, int argc, char **argv,
                                bool has_in, const char *in_buf, size_t in_len,
                                ShBuf *out) {
    const char *name = argv[0];

    /* 1. test / [ ... ] — zero-fork conditionals with !, -a (AND), -o (OR)! */
    if (strcmp(name, "test") == 0 || strcmp(name, "[") == 0) {
        int end = argc;
        if (name[0] == '[') {
            if (argc < 2 || strcmp(argv[argc - 1], "]") != 0) return 2;
            end = argc - 1;
        }
        if (end <= 1) return 1;
        int i = 1;
        bool or_res = false;
        while (i < end) {
            bool and_res = true;
            while (i < end && strcmp(argv[i], "-o") != 0) {
                if (strcmp(argv[i], "-a") == 0) { i++; continue; }
                bool neg = false;
                while (i < end && strcmp(argv[i], "!") == 0) { neg = !neg; i++; }
                int j = i;
                while (j < end && strcmp(argv[j], "-a") != 0 && strcmp(argv[j], "-o") != 0) j++;
                int rem = j - i;
                bool res = false;
                if (rem == 0) {
                    res = false;
                } else if (rem == 1) {
                    res = (argv[i][0] != '\0');
                } else if (rem == 2 && argv[i][0] == '-' && argv[i][2] == '\0') {
                    const char *a = argv[i + 1];
                    struct stat st;
                    switch (argv[i][1]) {
                        case 'z': res = (a[0] == '\0'); break;
                        case 'n': res = (a[0] != '\0'); break;
                        case 'e': res = (stat(a, &st) == 0); break;
                        case 'f': res = (stat(a, &st) == 0 && S_ISREG(st.st_mode)); break;
                        case 'd': res = (stat(a, &st) == 0 && S_ISDIR(st.st_mode)); break;
                        case 'L': case 'h': res = (lstat(a, &st) == 0 && S_ISLNK(st.st_mode)); break;
                        case 's': res = (stat(a, &st) == 0 && st.st_size > 0); break;
                        case 'r': res = (access(a, R_OK) == 0); break;
                        case 'w': res = (access(a, W_OK) == 0); break;
                        case 'x': res = (access(a, X_OK) == 0); break;
                        default: return -1;
                    }
                } else if (rem == 3) {
                    const char *lhs = argv[i], *op = argv[i + 1], *rhs = argv[i + 2];
                    if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) res = (strcmp(lhs, rhs) == 0);
                    else if (strcmp(op, "!=") == 0) res = (strcmp(lhs, rhs) != 0);
                    else if (strcmp(op, "-eq") == 0) res = (strtoll(lhs, NULL, 10) == strtoll(rhs, NULL, 10));
                    else if (strcmp(op, "-ne") == 0) res = (strtoll(lhs, NULL, 10) != strtoll(rhs, NULL, 10));
                    else if (strcmp(op, "-lt") == 0) res = (strtoll(lhs, NULL, 10) <  strtoll(rhs, NULL, 10));
                    else if (strcmp(op, "-le") == 0) res = (strtoll(lhs, NULL, 10) <= strtoll(rhs, NULL, 10));
                    else if (strcmp(op, "-gt") == 0) res = (strtoll(lhs, NULL, 10) >  strtoll(rhs, NULL, 10));
                    else if (strcmp(op, "-ge") == 0) res = (strtoll(lhs, NULL, 10) >= strtoll(rhs, NULL, 10));
                    else return -1;
                } else {
                    return -1;
                }
                if (neg) res = !res;
                and_res = and_res && res;
                i = j;
            }
            or_res = or_res || and_res;
            if (i < end && strcmp(argv[i], "-o") == 0) i++;
        }
        return or_res ? 0 : 1;
    }

    /* 2. dirname */
    if (strcmp(name, "dirname") == 0 && argc == 2 && argv[1][0] != '-') {
        const char *p = argv[1];
        size_t n = strlen(p);
        while (n > 1 && p[n - 1] == '/') n--;
        while (n > 0 && p[n - 1] != '/') n--;
        while (n > 1 && p[n - 1] == '/') n--;
        if (n == 0) shbuf_push(out, ".\n", 2);
        else { shbuf_push(out, p, n); shbuf_putc(out, '\n'); }
        return 0;
    }

    /* 3. basename */
    if (strcmp(name, "basename") == 0 && (argc == 2 || argc == 3) && argv[1][0] != '-') {
        const char *p = argv[1];
        size_t n = strlen(p);
        while (n > 1 && p[n - 1] == '/') n--;
        size_t s = n;
        while (s > 0 && p[s - 1] != '/') s--;
        const char *b = p + s;
        size_t bl = n - s;
        if (argc == 3) {
            size_t sl = strlen(argv[2]);
            if (bl > sl && memcmp(b + bl - sl, argv[2], sl) == 0) bl -= sl;
        }
        if (bl == 0 && n > 0) { shbuf_push(out, "/\n", 2); }
        else { shbuf_push(out, b, bl); shbuf_putc(out, '\n'); }
        return 0;
    }

    /* 4. realpath */
    if (strcmp(name, "realpath") == 0 && argc == 2 && argv[1][0] != '-') {
        char rp[PATH_MAX];
        if (!realpath(argv[1], rp)) return 1;
        shbuf_push(out, rp, strlen(rp));
        shbuf_putc(out, '\n');
        return 0;
    }

    /* 5. mkdir [-p] <dirs...> */
    if (strcmp(name, "mkdir") == 0 && argc >= 2) {
        bool pflag = false;
        int start = 1;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-p") == 0) { pflag = true; start = i + 1; }
            else if (argv[i][0] == '-') return -1;
            else break;
        }
        if (start >= argc) return 1;
        for (int i = start; i < argc; i++) {
            int r = pflag ? sh_mkdir_p(argv[i]) : mkdir(argv[i], 0755);
            if (r != 0) return 1;
        }
        sh->mut_gen++;
        return 0;
    }

    /* 6. touch <files...> */
    if (strcmp(name, "touch") == 0 && argc >= 2) {
        for (int i = 1; i < argc; i++) if (argv[i][0] == '-') return -1;
        for (int i = 1; i < argc; i++) {
            int fd = open(argv[i], O_WRONLY | O_CREAT, 0666);
            if (fd < 0) return 1;
            close(fd);
            utimensat(AT_FDCWD, argv[i], NULL, 0);
        }
        sh->mut_gen++;
        return 0;
    }

    /* 7. mv <src> <dst> (simple 2-arg rename) */
    if (strcmp(name, "mv") == 0 && argc == 3 && argv[1][0] != '-' && argv[2][0] != '-') {
        struct stat st;
        if (stat(argv[2], &st) == 0 && S_ISDIR(st.st_mode)) return -1; /* dir target -> fallback */
        if (rename(argv[1], argv[2]) != 0) return -1; /* EXDEV -> fallback */
        sh->mut_gen++;
        return 0;
    }

    /* 8. seq [FIRST [INCR]] LAST */
    if (strcmp(name, "seq") == 0 && argc >= 2 && argc <= 4) {
        for (int i = 1; i < argc; i++) {
            const char *s = argv[i];
            if (*s == '-') s++;
            if (!*s) return -1;
            while (*s) { if (*s < '0' || *s > '9') return -1; s++; }
        }
        long long first = 1, incr = 1, last = 0;
        if (argc == 2) last = strtoll(argv[1], NULL, 10);
        else if (argc == 3) { first = strtoll(argv[1], NULL, 10); last = strtoll(argv[2], NULL, 10); }
        else { first = strtoll(argv[1], NULL, 10); incr = strtoll(argv[2], NULL, 10); last = strtoll(argv[3], NULL, 10); }
        if (incr == 0) return 1;
        char nb[32];
        if (incr > 0) {
            for (long long v = first; v <= last; v += incr) {
                int n = snprintf(nb, sizeof(nb), "%lld\n", v);
                shbuf_push(out, nb, (size_t)n);
            }
        } else {
            for (long long v = first; v >= last; v += incr) {
                int n = snprintf(nb, sizeof(nb), "%lld\n", v);
                shbuf_push(out, nb, (size_t)n);
            }
        }
        return 0;
    }

    /* 9. which <cmd> */
    if (strcmp(name, "which") == 0 && argc == 2 && argv[1][0] != '-') {
        const char *q = argv[1];
        if (strchr(q, '/')) {
            if (access(q, X_OK) == 0) { shbuf_push(out, q, strlen(q)); shbuf_putc(out, '\n'); return 0; }
            return 1;
        }
        const char *path = getenv("PATH");
        if (!path) return 1;
        const char *p = path;
        while (*p) {
            const char *c = strchr(p, ':');
            size_t dl = c ? (size_t)(c - p) : strlen(p);
            char cand[PATH_MAX];
            if (dl > 0 && dl + 1 + strlen(q) < sizeof(cand)) {
                memcpy(cand, p, dl);
                cand[dl] = '/';
                strcpy(cand + dl + 1, q);
                struct stat st;
                if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
                    shbuf_push(out, cand, strlen(cand));
                    shbuf_putc(out, '\n');
                    return 0;
                }
            }
            if (!c) break;
            p = c + 1;
        }
        return 1;
    }

    /* 10. base64 [-d] [file] */
    if (strcmp(name, "base64") == 0 && argc <= 3) {
        bool dec = false;
        const char *fpath = NULL;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--decode") == 0) dec = true;
            else if (argv[i][0] == '-') return -1;
            else fpath = argv[i];
        }
        ShBuf fdata = {0};
        const uint8_t *src = (const uint8_t *)in_buf;
        size_t slen = in_len;
        if (fpath) {
            if (!sh_read_file(fpath, &fdata)) return 1;
            src = (const uint8_t *)fdata.data;
            slen = fdata.len;
        } else if (!has_in) {
            return -1;
        }
        if (!dec) {
            static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            size_t col = 0;
            for (size_t i = 0; i < slen; i += 3) {
                uint32_t v = ((uint32_t)src[i] << 16) |
                             (i + 1 < slen ? ((uint32_t)src[i + 1] << 8) : 0) |
                             (i + 2 < slen ? (uint32_t)src[i + 2] : 0);
                char o[4] = {
                    B64[(v >> 18) & 63], B64[(v >> 12) & 63],
                    (i + 1 < slen) ? B64[(v >> 6) & 63] : '=',
                    (i + 2 < slen) ? B64[v & 63] : '='
                };
                for (int k = 0; k < 4; k++) {
                    shbuf_putc(out, o[k]);
                    if (++col == 76) { shbuf_putc(out, '\n'); col = 0; }
                }
            }
            if (col > 0) shbuf_putc(out, '\n');
        } else {
            static int8_t dt[256];
            static bool dinit = false;
            if (!dinit) {
                memset(dt, -1, sizeof(dt));
                for (int i = 0; i < 26; i++) { dt['A' + i] = (int8_t)i; dt['a' + i] = (int8_t)(26 + i); }
                for (int i = 0; i < 10; i++) dt['0' + i] = (int8_t)(52 + i);
                dt['+'] = 62; dt['/'] = 63;
                dinit = true;
            }
            uint32_t acc = 0; int bits = 0;
            for (size_t i = 0; i < slen; i++) {
                uint8_t c = src[i];
                if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
                int8_t v = dt[c];
                if (v < 0) { shbuf_free(&fdata); return 1; }
                acc = (acc << 6) | (uint32_t)v;
                bits += 6;
                if (bits >= 8) { bits -= 8; shbuf_putc(out, (char)((acc >> bits) & 0xFF)); }
            }
        }
        shbuf_free(&fdata);
        return 0;
    }

    /* 11. printf FORMAT [ARGS...] (common specifiers %s %d %i %u %x %X %c %%, escapes \n \t \r \\) */
    if (strcmp(name, "printf") == 0 && argc >= 2) {
        const char *fmt = argv[1];
        /* Pre-scan: fall back to external printf on width/precision/float/octal specifiers */
        for (const char *p = fmt; *p; p++) {
            if (*p == '%') {
                p++;
                if (*p == '\0') return -1;
                if (*p != '%' && *p != 's' && *p != 'd' && *p != 'i' && *p != 'u' &&
                    *p != 'x' && *p != 'X' && *p != 'c') return -1;
            } else if (*p == '\\') {
                p++;
                if (*p == '\0') break;
                if (*p != 'n' && *p != 't' && *p != 'r' && *p != '\\' && *p != '"' && *p != '\'') return -1;
            }
        }
        int ai = 2;
        do {
            int start_ai = ai;
            for (const char *p = fmt; *p; p++) {
                if (*p == '\\' && p[1]) {
                    p++;
                    switch (*p) {
                        case 'n': shbuf_putc(out, '\n'); break;
                        case 't': shbuf_putc(out, '\t'); break;
                        case 'r': shbuf_putc(out, '\r'); break;
                        default:  shbuf_putc(out, *p); break;
                    }
                } else if (*p == '%' && p[1]) {
                    p++;
                    if (*p == '%') { shbuf_putc(out, '%'); continue; }
                    const char *arg = (ai < argc) ? argv[ai++] : "";
                    char nb[64];
                    if (*p == 's') { shbuf_push(out, arg, strlen(arg)); }
                    else if (*p == 'c') { if (arg[0]) shbuf_putc(out, arg[0]); }
                    else if (*p == 'd' || *p == 'i') {
                        int n = snprintf(nb, sizeof(nb), "%lld", (long long)strtoll(arg, NULL, 0));
                        if (n > 0) shbuf_push(out, nb, (size_t)n);
                    } else if (*p == 'u') {
                        int n = snprintf(nb, sizeof(nb), "%llu", (unsigned long long)strtoull(arg, NULL, 0));
                        if (n > 0) shbuf_push(out, nb, (size_t)n);
                    } else if (*p == 'x' || *p == 'X') {
                        int n = snprintf(nb, sizeof(nb), (*p == 'x') ? "%llx" : "%llX",
                                         (unsigned long long)strtoull(arg, NULL, 0));
                        if (n > 0) shbuf_push(out, nb, (size_t)n);
                    }
                } else {
                    shbuf_putc(out, *p);
                }
            }
            if (ai == start_ai) break; /* format consumed no args */
        } while (ai < argc);
        return 0;
    }

    /* 12. readlink -f PATH */
    if (strcmp(name, "readlink") == 0 && argc == 3 && strcmp(argv[1], "-f") == 0) {
        char rp[PATH_MAX];
        if (!realpath(argv[2], rp)) return 1;
        shbuf_push(out, rp, strlen(rp));
        shbuf_putc(out, '\n');
        return 0;
    }

    /* 13. mktemp [-d] */
    if (strcmp(name, "mktemp") == 0 && (argc == 1 || (argc == 2 && strcmp(argv[1], "-d") == 0))) {
        bool is_dir = (argc == 2);
        const char *tmpd = getenv("TMPDIR");
        if (!tmpd || !tmpd[0]) tmpd = "/tmp";
        char tmpl[PATH_MAX];
        snprintf(tmpl, sizeof(tmpl), "%s/tmp.XXXXXX", tmpd);
        if (is_dir) {
            if (!mkdtemp(tmpl)) return 1;
        } else {
            int fd = mkstemp(tmpl);
            if (fd < 0) return 1;
            close(fd);
        }
        shbuf_push(out, tmpl, strlen(tmpl));
        shbuf_putc(out, '\n');
        sh->mut_gen++;
        return 0;
    }

    /* 14. cp SRC DST (simple 2-arg regular-file copy) */
    if (strcmp(name, "cp") == 0 && argc == 3 && argv[1][0] != '-' && argv[2][0] != '-') {
        struct stat st_s, st_d;
        if (stat(argv[1], &st_s) != 0 || !S_ISREG(st_s.st_mode)) return -1;
        if (stat(argv[2], &st_d) == 0 && S_ISDIR(st_d.st_mode)) return -1;
        int sfd = open(argv[1], O_RDONLY);
        if (sfd < 0) return 1;
        int dfd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, st_s.st_mode & 0777);
        if (dfd < 0) { close(sfd); return 1; }
        char cbuf[65536];
        ssize_t r;
        int rc = 0;
        while ((r = read(sfd, cbuf, sizeof(cbuf))) > 0) {
            if (!sh_write_exact(dfd, cbuf, (size_t)r)) { rc = 1; break; }
        }
        if (r < 0) rc = 1;
        close(sfd);
        close(dfd);
        if (rc == 0) sh->mut_gen++;
        return rc;
    }

    /* 15. rm [-f] FILE... (non-recursive fast path; -r/-rf falls back to real rm + safe check) */
    if (strcmp(name, "rm") == 0 && argc >= 2) {
        bool force = false;
        int fi = 1;
        while (fi < argc && argv[fi][0] == '-' && argv[fi][1] != '\0') {
            if (strcmp(argv[fi], "-f") == 0 || strcmp(argv[fi], "--force") == 0) { force = true; fi++; }
            else return -1; /* -r/-i/-v -> fall back */
        }
        if (fi >= argc) return force ? 0 : 1;
        int rc = 0;
        for (int i = fi; i < argc; i++) {
            if (unlink(argv[i]) != 0) {
                if (!(force && errno == ENOENT)) rc = 1;
            }
        }
        sh->mut_gen++;
        return rc;
    }

    /* 16. chmod <octal|+x> FILE... */
    if (strcmp(name, "chmod") == 0 && argc >= 3 && argv[1][0] != '-') {
        const char *m = argv[1];
        bool plus_x = (strcmp(m, "+x") == 0 || strcmp(m, "a+x") == 0 || strcmp(m, "u+x") == 0);
        bool is_oct = !plus_x && m[0] >= '0' && m[0] <= '7';
        for (const char *q = m; is_oct && *q; q++) if (*q < '0' || *q > '7') is_oct = false;
        if (!plus_x && !is_oct) return -1;
        mode_t oct_mode = is_oct ? (mode_t)strtol(m, NULL, 8) : 0;
        int rc = 0;
        for (int i = 2; i < argc; i++) {
            mode_t target = oct_mode;
            if (plus_x) {
                struct stat st;
                if (stat(argv[i], &st) != 0) { rc = 1; continue; }
                target = (st.st_mode & 07777) | (m[0] == 'u' ? 0100 : 0111);
            }
            if (chmod(argv[i], target) != 0) rc = 1;
        }
        sh->mut_gen++;
        return rc;
    }

    /* 17. ln -s / -sf TARGET LINK */
    if (strcmp(name, "ln") == 0 && argc == 4 &&
        (strcmp(argv[1], "-s") == 0 || strcmp(argv[1], "-sf") == 0 || strcmp(argv[1], "-fs") == 0)) {
        if (argv[1][2] != '\0') unlink(argv[3]);
        int rc = (symlink(argv[2], argv[3]) == 0) ? 0 : 1;
        if (rc == 0) sh->mut_gen++;
        return rc;
    }

    return -1;
}

/* =========================================================================
 * Zero-Fork Native `git diff [--stat] [file]`, `git show <rev>:<path>`,
 * and `git log --oneline [-n N]` using Loose + Packfile v2 + OFS/REF_DELTA!
 * ========================================================================= */
static bool sh_git_read_loose_blob(const uint8_t sha[20], char **out_buf, size_t *out_len) {
    uint8_t type = 0;
    uint8_t *raw = NULL;
    size_t blen = 0;
    if (!blitz_git_read_object(".git", sha, &type, &raw, &blen)) return false;
    if (type != 3 || (blen > 0 && memchr(raw, 0, blen) != NULL)) { free(raw); return false; }
    *out_buf = (char *)raw;
    *out_len = blen;
    return true;
}

static int sh_try_native_git_show(int argc, char **argv, ShBuf *out) {
    if (argc != 3 || argv[2][0] == '-') return -1;
    const char *colon = strchr(argv[2], ':');
    if (!colon || colon == argv[2] || !colon[1]) return -1;
    char rev[256];
    size_t rlen = (size_t)(colon - argv[2]);
    if (rlen >= sizeof(rev)) return -1;
    memcpy(rev, argv[2], rlen);
    rev[rlen] = '\0';
    const char *fpath = colon + 1;
    while (*fpath == '/') fpath++;
    if (!*fpath) return -1;

    uint8_t csha[20];
    if (!blitz_git_resolve_rev(".git", rev, csha)) return -1;
    uint8_t type = 0;
    uint8_t *cdata = NULL;
    size_t clen = 0;
    if (!blitz_git_read_object(".git", csha, &type, &cdata, &clen) || type != 1 || clen < 45 ||
        memcmp(cdata, "tree ", 5) != 0) {
        free(cdata);
        return -1;
    }
    uint8_t cur_sha[20];
    bool ok = blitz_git_hex_to_sha((const char *)cdata + 5, cur_sha);
    free(cdata);
    if (!ok) return -1;

    /* Walk tree components */
    const char *p = fpath;
    while (*p) {
        const char *sl = strchr(p, '/');
        size_t cl = sl ? (size_t)(sl - p) : strlen(p);
        uint8_t ttype = 0;
        uint8_t *tdata = NULL;
        size_t tlen = 0;
        if (!blitz_git_read_object(".git", cur_sha, &ttype, &tdata, &tlen) || ttype != 2) {
            free(tdata);
            return -1;
        }
        bool found = false;
        size_t pos = 0;
        while (pos < tlen) {
            const uint8_t *sp = (const uint8_t *)memchr(tdata + pos, ' ', tlen - pos);
            if (!sp) break;
            size_t nstart = (size_t)(sp - tdata) + 1;
            const uint8_t *nul = (const uint8_t *)memchr(tdata + nstart, 0, tlen - nstart);
            if (!nul) break;
            size_t nlen = (size_t)(nul - (tdata + nstart));
            size_t sha_off = (size_t)(nul - tdata) + 1;
            if (sha_off + 20 > tlen) break;
            if (nlen == cl && memcmp(tdata + nstart, p, cl) == 0) {
                memcpy(cur_sha, tdata + sha_off, 20);
                found = true;
                break;
            }
            pos = sha_off + 20;
        }
        free(tdata);
        if (!found) return -1;
        if (!sl) break;
        p = sl + 1;
        while (*p == '/') p++;
    }

    uint8_t btype = 0;
    uint8_t *bdata = NULL;
    size_t blen = 0;
    if (!blitz_git_read_object(".git", cur_sha, &btype, &bdata, &blen) || btype != 3) {
        free(bdata);
        return -1;
    }
    if (blen > 0) shbuf_push(out, (const char *)bdata, blen);
    free(bdata);
    return 0;
}

static int sh_try_native_git_log(int argc, char **argv, ShBuf *out) {
    bool oneline = false;
    int limit = 20;
    const char *rev = "HEAD";
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--oneline") == 0) oneline = true;
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            limit = atoi(argv[++i]);
            if (limit <= 0) return -1;
        } else if (argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
            limit = atoi(argv[i] + 1);
            if (limit <= 0) return -1;
        } else if (argv[i][0] == '-') {
            return -1;
        } else {
            rev = argv[i];
        }
    }
    if (!oneline || limit > 200) return -1;
    uint8_t sha[20];
    if (!blitz_git_resolve_rev(".git", rev, sha)) return -1;

    ShBuf tmp = {0};
    for (int k = 0; k < limit; k++) {
        uint8_t type = 0;
        uint8_t *cdata = NULL;
        size_t clen = 0;
        if (!blitz_git_read_object(".git", sha, &type, &cdata, &clen) || type != 1) {
            free(cdata);
            if (k == 0) { shbuf_free(&tmp); return -1; }
            break;
        }
        char hex[41];
        blitz_git_sha_to_hex(sha, hex);
        const char *s = (const char *)cdata;
        const char *msg = strstr(s, "\n\n");
        const char *subj = msg ? msg + 2 : "";
        const char *eol = strchr(subj, '\n');
        size_t slen = eol ? (size_t)(eol - subj) : strlen(subj);
        shbuf_push(&tmp, hex, 7);
        shbuf_putc(&tmp, ' ');
        shbuf_push(&tmp, subj, slen);
        shbuf_putc(&tmp, '\n');

        /* Find first parent */
        const char *par = strstr(s, "\nparent ");
        bool has_parent = false;
        if (par && (!msg || par < msg) && strlen(par + 8) >= 40) {
            has_parent = blitz_git_hex_to_sha(par + 8, sha);
        }
        free(cdata);
        if (!has_parent) break;
    }
    if (tmp.len > 0) shbuf_push(out, tmp.data, tmp.len);
    shbuf_free(&tmp);
    return 0;
}

typedef struct { const char *p; size_t n; uint64_t h; } ShDiffLine;

static size_t sh_split_diff_lines(const char *s, size_t len, ShDiffLine **out) {
    size_t cap = 64, n = 0;
    ShDiffLine *arr = (ShDiffLine *)malloc(cap * sizeof(ShDiffLine));
    size_t pos = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(s + pos, '\n', len - pos);
        size_t end = nl ? (size_t)(nl - s) : len;
        if (n == cap) { cap *= 2; arr = (ShDiffLine *)realloc(arr, cap * sizeof(ShDiffLine)); }
        size_t ln = end - pos;
        arr[n++] = (ShDiffLine){ s + pos, ln, blitz_hash64(s + pos, ln) };
        pos = nl ? end + 1 : len;
    }
    *out = arr;
    return n;
}

static int sh_try_native_git_diff(int argc, char **argv, ShBuf *out) {
    bool stat_only = false;
    const char *filter_path = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--stat") == 0) stat_only = true;
        else if (argv[i][0] == '-') return -1; /* unsupported flag -> real git */
        else if (!filter_path) filter_path = argv[i];
        else return -1;
    }
    struct stat idx_st;
    uint32_t idx_mtime = (stat(".git/index", &idx_st) == 0) ? (uint32_t)BLITZ_ST_MTIME_SEC(idx_st) : 0;
    ShBuf idx = {0};
    if (!sh_read_file(".git/index", &idx) || idx.len < 12) { shbuf_free(&idx); return -1; }
    const uint8_t *b = (const uint8_t *)idx.data;
    if (memcmp(b, "DIRC", 4) != 0) { shbuf_free(&idx); return -1; }
    uint32_t ver = git_be32(b + 4);
    if (ver != 2 && ver != 3) { shbuf_free(&idx); return -1; }
    uint32_t nent = git_be32(b + 8);
    size_t off = 12;

    ShBuf tmp_out = {0};
    int files_changed = 0;
    size_t tot_ins = 0, tot_del = 0;

    for (uint32_t e = 0; e < nent && off + 62 <= idx.len; e++) {
        uint32_t mtime_s = git_be32(b + off + 8);
        uint32_t fsize   = git_be32(b + off + 36);
        const uint8_t *sha = b + off + 40;
        uint16_t flags   = (uint16_t)((b[off + 60] << 8) | b[off + 61]);
        size_t name_off  = off + 62;
        if (ver == 3 && (flags & 0x4000)) name_off += 2;
        if (name_off >= idx.len) break;
        const char *name = (const char *)(b + name_off);
        size_t nlen = strnlen(name, idx.len - name_off);
        size_t entry_len = (name_off - off) + nlen + 1;
        entry_len = (entry_len + 7) & ~(size_t)7;
        off += entry_len;
        if ((flags >> 12) & 3) continue; /* merge conflict stage */
        if (filter_path && strcmp(name, filter_path) != 0) continue;

        struct stat st;
        if (lstat(name, &st) != 0) {
            /* Deleted tracked file -> fall back to git for exact deleted diff */
            shbuf_free(&tmp_out); shbuf_free(&idx); return -1;
        }
        if (!S_ISREG(st.st_mode)) continue;
        /* Respect Git's racy-git rule: never trust stat-cache if entry mtime >= .git/index mtime */
        if ((uint32_t)st.st_size == fsize && (uint32_t)BLITZ_ST_MTIME_SEC(st) == mtime_s &&
            mtime_s < idx_mtime) continue;

        /* Potential modification: load worktree + loose index blob */
        if (st.st_size > 262144) { shbuf_free(&tmp_out); shbuf_free(&idx); return -1; }
        ShBuf cur = {0};
        if (!sh_read_file(name, &cur)) { shbuf_free(&tmp_out); shbuf_free(&idx); return -1; }
        if (memchr(cur.data, 0, cur.len) != NULL) { shbuf_free(&cur); shbuf_free(&tmp_out); shbuf_free(&idx); return -1; }
        char *old_data = NULL; size_t old_len = 0;
        if (!sh_git_read_loose_blob(sha, &old_data, &old_len)) {
            shbuf_free(&cur); shbuf_free(&tmp_out); shbuf_free(&idx); return -1;
        }
        if (old_len == cur.len && (old_len == 0 || memcmp(old_data, cur.data, old_len) == 0)) {
            free(old_data); shbuf_free(&cur); continue; /* stat-dirty but identical content */
        }

        ShDiffLine *la = NULL, *lb = NULL;
        size_t na = sh_split_diff_lines(old_data, old_len, &la);
        size_t nb = sh_split_diff_lines(cur.data, cur.len, &lb);
        size_t pre = 0;
        while (pre < na && pre < nb && la[pre].h == lb[pre].h &&
               la[pre].n == lb[pre].n && memcmp(la[pre].p, lb[pre].p, la[pre].n) == 0) pre++;
        size_t suf = 0;
        while (suf < na - pre && suf < nb - pre &&
               la[na - 1 - suf].h == lb[nb - 1 - suf].h &&
               la[na - 1 - suf].n == lb[nb - 1 - suf].n &&
               memcmp(la[na - 1 - suf].p, lb[nb - 1 - suf].p, la[na - 1 - suf].n) == 0) suf++;
        size_t ma = na - pre - suf;
        size_t mb = nb - pre - suf;
        if (ma > 400 || mb > 400) {
            free(la); free(lb); free(old_data); shbuf_free(&cur);
            shbuf_free(&tmp_out); shbuf_free(&idx); return -1;
        }

        /* Simple LCS DP over middle window [pre .. na-suf) x [pre .. nb-suf) */
        uint16_t *dp = (uint16_t *)calloc((ma + 1) * (mb + 1), sizeof(uint16_t));
        for (size_t i = ma; i-- > 0; ) {
            for (size_t j = mb; j-- > 0; ) {
                if (la[pre + i].h == lb[pre + j].h && la[pre + i].n == lb[pre + j].n &&
                    memcmp(la[pre + i].p, lb[pre + j].p, la[pre + i].n) == 0) {
                    dp[i * (mb + 1) + j] = (uint16_t)(1 + dp[(i + 1) * (mb + 1) + (j + 1)]);
                } else {
                    uint16_t d1 = dp[(i + 1) * (mb + 1) + j];
                    uint16_t d2 = dp[i * (mb + 1) + (j + 1)];
                    dp[i * (mb + 1) + j] = d1 >= d2 ? d1 : d2;
                }
            }
        }
        size_t lcs = dp[0];
        size_t f_del = ma - lcs, f_ins = mb - lcs;
        files_changed++;
        tot_del += f_del;
        tot_ins += f_ins;

        if (stat_only) {
            char line[PATH_MAX + 64];
            size_t tot = f_ins + f_del;
            int n = snprintf(line, sizeof(line), " %s | %zu ", name, tot);
            if (n > 0) shbuf_push(&tmp_out, line, (size_t)n);
            size_t p_bars = f_ins > 40 ? 40 : f_ins;
            size_t m_bars = f_del > 40 ? 40 : f_del;
            for (size_t k = 0; k < p_bars; k++) shbuf_putc(&tmp_out, '+');
            for (size_t k = 0; k < m_bars; k++) shbuf_putc(&tmp_out, '-');
            shbuf_putc(&tmp_out, '\n');
        } else {
            char hdr[PATH_MAX * 2 + 64];
            int hn = snprintf(hdr, sizeof(hdr), "diff --git a/%s b/%s\n--- a/%s\n+++ b/%s\n", name, name, name, name);
            if (hn > 0) shbuf_push(&tmp_out, hdr, (size_t)hn);
            size_t ctx_pre = pre > 3 ? 3 : pre;
            size_t ctx_suf = suf > 3 ? 3 : suf;
            size_t h_a0 = pre - ctx_pre + 1;
            size_t h_ac = ctx_pre + ma + ctx_suf;
            size_t h_b0 = pre - ctx_pre + 1;
            size_t h_bc = ctx_pre + mb + ctx_suf;
            /* Match Git's default xdiff hunk-context header: nearest non-indented identifier line above hunk */
            const char *ctx_p = NULL;
            size_t ctx_n = 0;
            for (size_t k = pre - ctx_pre; k-- > 0; ) {
                if (la[k].n > 0) {
                    unsigned char c0 = (unsigned char)la[k].p[0];
                    if (isalpha(c0) || c0 == '_' || c0 == '$') {
                        ctx_p = la[k].p;
                        ctx_n = la[k].n > 80 ? 80 : la[k].n;
                        while (ctx_n > 0 && (ctx_p[ctx_n - 1] == '\r' || ctx_p[ctx_n - 1] == ' ' || ctx_p[ctx_n - 1] == '\t'))
                            ctx_n--;
                        break;
                    }
                }
            }
            int ln = snprintf(hdr, sizeof(hdr), "@@ -%zu,%zu +%zu,%zu @@", h_a0, h_ac, h_b0, h_bc);
            if (ln > 0) shbuf_push(&tmp_out, hdr, (size_t)ln);
            if (ctx_p && ctx_n > 0) {
                shbuf_putc(&tmp_out, ' ');
                shbuf_push(&tmp_out, ctx_p, ctx_n);
            }
            shbuf_putc(&tmp_out, '\n');
            for (size_t k = pre - ctx_pre; k < pre; k++) {
                shbuf_putc(&tmp_out, ' '); shbuf_push(&tmp_out, la[k].p, la[k].n); shbuf_putc(&tmp_out, '\n');
            }
            size_t i = 0, j = 0;
            while (i < ma || j < mb) {
                if (i < ma && j < mb && la[pre + i].h == lb[pre + j].h &&
                    la[pre + i].n == lb[pre + j].n &&
                    memcmp(la[pre + i].p, lb[pre + j].p, la[pre + i].n) == 0) {
                    shbuf_putc(&tmp_out, ' '); shbuf_push(&tmp_out, la[pre + i].p, la[pre + i].n); shbuf_putc(&tmp_out, '\n');
                    i++; j++;
                } else if (i < ma && (j == mb || dp[(i + 1) * (mb + 1) + j] >= dp[i * (mb + 1) + (j + 1)])) {
                    shbuf_putc(&tmp_out, '-'); shbuf_push(&tmp_out, la[pre + i].p, la[pre + i].n); shbuf_putc(&tmp_out, '\n');
                    i++;
                } else {
                    shbuf_putc(&tmp_out, '+'); shbuf_push(&tmp_out, lb[pre + j].p, lb[pre + j].n); shbuf_putc(&tmp_out, '\n');
                    j++;
                }
            }
            for (size_t k = na - suf; k < na - suf + ctx_suf; k++) {
                shbuf_putc(&tmp_out, ' '); shbuf_push(&tmp_out, la[k].p, la[k].n); shbuf_putc(&tmp_out, '\n');
            }
        }
        free(dp); free(la); free(lb); free(old_data); shbuf_free(&cur);
    }

    if (stat_only && files_changed > 0) {
        char sum[128];
        int sn = snprintf(sum, sizeof(sum), " %d file%s changed", files_changed, files_changed == 1 ? "" : "s");
        if (sn > 0) shbuf_push(&tmp_out, sum, (size_t)sn);
        if (tot_ins > 0) {
            sn = snprintf(sum, sizeof(sum), ", %zu insertion%s(+)", tot_ins, tot_ins == 1 ? "" : "s");
            if (sn > 0) shbuf_push(&tmp_out, sum, (size_t)sn);
        }
        if (tot_del > 0) {
            sn = snprintf(sum, sizeof(sum), ", %zu deletion%s(-)", tot_del, tot_del == 1 ? "" : "s");
            if (sn > 0) shbuf_push(&tmp_out, sum, (size_t)sn);
        }
        shbuf_putc(&tmp_out, '\n');
    }
    if (tmp_out.len > 0) shbuf_push(out, tmp_out.data, tmp_out.len);
    shbuf_free(&tmp_out);
    shbuf_free(&idx);
    return 0;
}

/* Zero-fork `git status -s -uno` / `--short -uno` / `--porcelain -uno` (tracked modifications & deletions). */
static int sh_try_native_git_status_short(int argc, char **argv, ShBuf *out) {
    bool is_short = false, no_untracked = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--short") == 0 ||
            strcmp(argv[i], "--porcelain") == 0) is_short = true;
        else if (strcmp(argv[i], "-uno") == 0 || strcmp(argv[i], "--untracked-files=no") == 0)
            no_untracked = true;
        else return -1;
    }
    if (!is_short || !no_untracked) return -1;
    struct stat idx_st;
    uint32_t idx_mtime = (stat(".git/index", &idx_st) == 0) ? (uint32_t)BLITZ_ST_MTIME_SEC(idx_st) : 0;
    ShBuf idx = {0};
    if (!sh_read_file(".git/index", &idx) || idx.len < 12) { shbuf_free(&idx); return -1; }
    const uint8_t *b = (const uint8_t *)idx.data;
    if (memcmp(b, "DIRC", 4) != 0) { shbuf_free(&idx); return -1; }
    uint32_t ver = git_be32(b + 4);
    if (ver != 2 && ver != 3) { shbuf_free(&idx); return -1; }
    uint32_t nent = git_be32(b + 8);
    size_t off = 12;

    ShBuf tmp = {0};
    for (uint32_t e = 0; e < nent && off + 62 <= idx.len; e++) {
        uint32_t mtime_s = git_be32(b + off + 8);
        uint32_t fsize   = git_be32(b + off + 36);
        const uint8_t *sha = b + off + 40;
        uint16_t flags   = (uint16_t)((b[off + 60] << 8) | b[off + 61]);
        size_t name_off  = off + 62;
        if (ver == 3 && (flags & 0x4000)) name_off += 2;
        if (name_off >= idx.len) break;
        const char *name = (const char *)(b + name_off);
        size_t nlen = strnlen(name, idx.len - name_off);
        size_t entry_len = (name_off - off) + nlen + 1;
        entry_len = (entry_len + 7) & ~(size_t)7;
        off += entry_len;
        if ((flags >> 12) & 3) { shbuf_free(&tmp); shbuf_free(&idx); return -1; }

        struct stat st;
        if (lstat(name, &st) != 0) {
            shbuf_puts(&tmp, " D ");
            shbuf_push(&tmp, name, nlen);
            shbuf_putc(&tmp, '\n');
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if ((uint32_t)st.st_size == fsize && (uint32_t)BLITZ_ST_MTIME_SEC(st) == mtime_s &&
            mtime_s < idx_mtime) continue;
        /* Verify content against index blob */
        ShBuf cur = {0};
        if (!sh_read_file(name, &cur)) { shbuf_free(&tmp); shbuf_free(&idx); return -1; }
        char *old_data = NULL; size_t old_len = 0;
        if (!sh_git_read_loose_blob(sha, &old_data, &old_len)) {
            shbuf_free(&cur); shbuf_free(&tmp); shbuf_free(&idx); return -1;
        }
        bool changed = (old_len != cur.len) || (old_len > 0 && memcmp(old_data, cur.data, old_len) != 0);
        free(old_data); shbuf_free(&cur);
        if (changed) {
            shbuf_puts(&tmp, " M ");
            shbuf_push(&tmp, name, nlen);
            shbuf_putc(&tmp, '\n');
        }
    }
    if (tmp.len > 0) shbuf_push(out, tmp.data, tmp.len);
    shbuf_free(&tmp);
    shbuf_free(&idx);
    return 0;
}

/* Content-addressed C/C++ object compiler cache (`gcc/cc/clang/g++ -c ... -o out.o`).
 * Keyed on compiler + flags + full source file content + local tree fingerprint.
 * Disable with BLITZ_CCACHE=0. */
/* Fingerprint only .h/.hpp header files (including content hash for <=64KB headers
 * so same-second/same-size header edits always invalidate, while .o outputs never do) */
static uint64_t sh_header_fingerprint(const char *dir, int depth) {
    if (depth < 0) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    uint64_t h = 0xcbf29ce484222325ULL;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char sub[PATH_MAX];
        int sn = snprintf(sub, sizeof(sub), "%s/%s", dir, ent->d_name);
        if (sn <= 0 || (size_t)sn >= sizeof(sub)) continue;
        struct stat st;
        if (lstat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) h ^= sh_header_fingerprint(sub, depth - 1) * 0x9e3779b97f4a7c15ULL;
        } else if (S_ISREG(st.st_mode)) {
            size_t nl = strlen(ent->d_name);
            if ((nl >= 2 && strcmp(ent->d_name + nl - 2, ".h") == 0) ||
                (nl >= 4 && strcmp(ent->d_name + nl - 4, ".hpp") == 0)) {
                h ^= blitz_hash64(ent->d_name, nl);
                h ^= ((uint64_t)BLITZ_ST_MTIME_SEC(st) << 20) ^ (uint64_t)st.st_size;
                if (st.st_size > 0 && st.st_size <= 65536) {
                    ShBuf hb = {0};
                    if (sh_read_file(sub, &hb) && hb.len > 0)
                        h ^= blitz_hash64(hb.data, hb.len) * 0x517cc1b727220a95ULL;
                    shbuf_free(&hb);
                }
                h *= 0x100000001b3ULL;
            }
        }
    }
    closedir(d);
    return h;
}

static bool sh_ccache_prepare(int argc, char **argv, char cache_path[160], char obj_path_out[PATH_MAX]) {
    const char *dis = getenv("BLITZ_CCACHE");
    if (dis && dis[0] == '0') return false;
    if (argc < 3) return false;
    const char *cc = argv[0];
    if (strcmp(cc, "gcc") != 0 && strcmp(cc, "cc") != 0 &&
        strcmp(cc, "clang") != 0 && strcmp(cc, "g++") != 0 && strcmp(cc, "c++") != 0)
        return false;
    bool has_c = false;
    const char *src_path = NULL;
    const char *obj_path = NULL;
    const char *inc_dirs[16];
    int n_inc = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-c") == 0) { has_c = true; continue; }
        if (strcmp(a, "-o") == 0 && i + 1 < argc) { obj_path = argv[++i]; continue; }
        if (strcmp(a, "-I") == 0 && i + 1 < argc) {
            if (n_inc < 16) inc_dirs[n_inc++] = argv[++i];
            else i++;
            continue;
        }
        if (strncmp(a, "-I", 2) == 0 && a[2] != '\0') {
            if (n_inc < 16) inc_dirs[n_inc++] = a + 2;
            continue;
        }
        if (strcmp(a, "-E") == 0 || strcmp(a, "-S") == 0 ||
            strcmp(a, "-MD") == 0 || strcmp(a, "-MMD") == 0 ||
            strcmp(a, "-M") == 0 || strcmp(a, "-MM") == 0) return false;
        if (a[0] != '-') {
            if (src_path) return false; /* multiple sources */
            size_t al = strlen(a);
            if ((al >= 2 && strcmp(a + al - 2, ".c") == 0) ||
                (al >= 3 && strcmp(a + al - 3, ".cc") == 0) ||
                (al >= 4 && strcmp(a + al - 4, ".cpp") == 0))
                src_path = a;
            else return false;
        }
    }
    if (!has_c || !src_path) return false;
    if (obj_path) {
        snprintf(obj_path_out, PATH_MAX, "%s", obj_path);
    } else {
        /* Implicit output: basename(src) with extension replaced by .o */
        const char *base = strrchr(src_path, '/');
        base = base ? base + 1 : src_path;
        const char *dot = strrchr(base, '.');
        size_t stem = dot ? (size_t)(dot - base) : strlen(base);
        if (stem == 0 || stem + 3 >= PATH_MAX) return false;
        snprintf(obj_path_out, PATH_MAX, "%.*s.o", (int)stem, base);
    }
    ShBuf src = {0};
    if (!sh_read_file(src_path, &src) || src.len == 0 || src.len > 4 * 1024 * 1024) {
        shbuf_free(&src);
        return false;
    }
    ShBuf kb = {0};
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) { i++; continue; }
        shbuf_puts(&kb, argv[i]);
        shbuf_putc(&kb, '\0');
    }
    uint64_t h = blitz_hash64(kb.data, kb.len);
    h ^= blitz_hash64(src.data, src.len) * 0x9e3779b97f4a7c15ULL;
    h ^= sh_header_fingerprint(".", 2) * 0xbf58476d1ce4e5b9ULL;
    for (int i = 0; i < n_inc; i++) {
        h ^= sh_header_fingerprint(inc_dirs[i], 2) * (0x94d049bb133111ebULL + (uint64_t)i);
    }
    shbuf_free(&kb);
    shbuf_free(&src);

    char cdir[96];
    snprintf(cdir, sizeof(cdir), "/tmp/blitz-ccache-%u", (unsigned)getuid());
    mkdir(cdir, 0700);
    snprintf(cache_path, 160, "%s/%016llx.o", cdir, (unsigned long long)h);
    return true;
}

/* Atomic binary-safe object copy via temp file + rename (safe under parallel make -j) */
static bool sh_ccache_copy(const char *src, const char *dst) {
    ShBuf b = {0};
    if (!sh_read_file(src, &b) || b.len == 0 || b.len > 16 * 1024 * 1024) {
        shbuf_free(&b);
        return false;
    }
    char tmp_dst[PATH_MAX];
    int tn = snprintf(tmp_dst, sizeof(tmp_dst), "%s.btmp.%d", dst, (int)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_dst)) { shbuf_free(&b); return false; }
    int fd = open(tmp_dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { shbuf_free(&b); return false; }
    bool ok = sh_write_exact(fd, b.data, b.len);
    close(fd);
    shbuf_free(&b);
    if (!ok) { unlink(tmp_dst); return false; }
    if (rename(tmp_dst, dst) != 0) { unlink(tmp_dst); return false; }
    return true;
}

/* Zero-fork in-process `jq` accelerator for the most common agent JSON queries:
 *   jq [-r] '.key' / '.a.b.c' [file]
 *   jq 'length' [file]
 *   jq 'keys' [file]
 *   jq [-r] '.[]' [file]
 * Returns -1 to fall back seamlessly to the real `jq` binary for complex filters. */
static const char *sh_jq_skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *sh_jq_skip_val(const char *p, const char *end) {
    p = sh_jq_skip_ws(p, end);
    if (p >= end) return end;
    if (*p == '"') {
        p++;
        while (p < end && *p != '"') { if (*p == '\\' && p + 1 < end) p++; p++; }
        return p < end ? p + 1 : end;
    }
    if (*p == '{' || *p == '[') {
        int depth = 1;
        p++;
        while (p < end && depth > 0) {
            if (*p == '"') {
                p++;
                while (p < end && *p != '"') { if (*p == '\\' && p + 1 < end) p++; p++; }
                if (p < end) p++;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') depth--;
            p++;
        }
        return p;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    return p;
}

static void sh_jq_emit_val(const char *vs, const char *ve, bool raw, ShBuf *out) {
    while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\n' || ve[-1] == '\r')) ve--;
    if (raw && ve >= vs + 2 && vs[0] == '"' && ve[-1] == '"') {
        for (const char *p = vs + 1; p < ve - 1; p++) {
            if (*p == '\\' && p + 1 < ve - 1) {
                p++;
                if (*p == 'n') shbuf_putc(out, '\n');
                else if (*p == 't') shbuf_putc(out, '\t');
                else if (*p == 'r') shbuf_putc(out, '\r');
                else shbuf_putc(out, *p);
            } else shbuf_putc(out, *p);
        }
        shbuf_putc(out, '\n');
    } else {
        shbuf_push(out, vs, (size_t)(ve - vs));
        shbuf_putc(out, '\n');
    }
}

static int sh_jq_cmp_str(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int accel_jq_v16(int argc, char **argv, bool has_in, const char *in, size_t in_len, ShBuf *out) {
    bool raw = false;
    const char *expr = NULL;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-r") == 0 || strcmp(a, "--raw-output") == 0) { raw = true; continue; }
        if (a[0] == '-') return -1;
        if (!expr) expr = a;
        else if (!file) file = a;
        else return -1;
    }
    if (!expr) return -1;
    ShBuf fbuf = {0};
    const char *src = in;
    size_t slen = in_len;
    if (file) {
        if (!sh_read_file(file, &fbuf)) return 2;
        src = fbuf.data ? fbuf.data : "";
        slen = fbuf.len;
    } else if (!has_in) return -1;

    const char *end = src + slen;
    const char *p = sh_jq_skip_ws(src, end);
    if (p >= end) { shbuf_free(&fbuf); return -1; }

    /* Mode 1: `length` */
    if (strcmp(expr, "length") == 0) {
        uint64_t cnt = 0;
        if (*p == '{' || *p == '[') {
            char close_ch = (*p == '{') ? '}' : ']';
            p = sh_jq_skip_ws(p + 1, end);
            while (p < end && *p != close_ch) {
                if (close_ch == '}') {
                    if (*p != '"') { shbuf_free(&fbuf); return -1; }
                    p = sh_jq_skip_val(p, end);
                    p = sh_jq_skip_ws(p, end);
                    if (p >= end || *p != ':') { shbuf_free(&fbuf); return -1; }
                    p++;
                }
                p = sh_jq_skip_val(p, end);
                cnt++;
                p = sh_jq_skip_ws(p, end);
                if (p < end && *p == ',') p = sh_jq_skip_ws(p + 1, end);
            }
            if (p >= end || *p != close_ch) { shbuf_free(&fbuf); return -1; }
            p = sh_jq_skip_ws(p + 1, end);
            if (p < end) { shbuf_free(&fbuf); return -1; } /* multiple JSON docs -> fallback */
            char nb[32];
            int nl = snprintf(nb, sizeof(nb), "%llu\n", (unsigned long long)cnt);
            if (nl > 0) shbuf_push(out, nb, (size_t)nl);
            shbuf_free(&fbuf);
            return 0;
        }
        shbuf_free(&fbuf);
        return -1;
    }

    /* Mode 2: `keys` on top-level object */
    if (strcmp(expr, "keys") == 0 && *p == '{') {
        char *keys[128];
        int nk = 0;
        p = sh_jq_skip_ws(p + 1, end);
        while (p < end && *p != '}') {
            if (*p != '"' || nk >= 128) { for (int i = 0; i < nk; i++) free(keys[i]); shbuf_free(&fbuf); return -1; }
            const char *ks = p;
            const char *ke = sh_jq_skip_val(p, end);
            keys[nk++] = strndup(ks, (size_t)(ke - ks));
            p = sh_jq_skip_ws(ke, end);
            if (p >= end || *p != ':') { for (int i = 0; i < nk; i++) free(keys[i]); shbuf_free(&fbuf); return -1; }
            p = sh_jq_skip_val(p + 1, end);
            p = sh_jq_skip_ws(p, end);
            if (p < end && *p == ',') p = sh_jq_skip_ws(p + 1, end);
        }
        if (p >= end || *p != '}' || sh_jq_skip_ws(p + 1, end) < end) {
            for (int i = 0; i < nk; i++) free(keys[i]);
            shbuf_free(&fbuf);
            return -1;
        }
        qsort(keys, (size_t)nk, sizeof(char *), sh_jq_cmp_str);
        if (nk == 0) {
            shbuf_puts(out, "[]\n");
        } else {
            shbuf_puts(out, "[\n");
            for (int i = 0; i < nk; i++) {
                shbuf_puts(out, "  ");
                shbuf_puts(out, keys[i]);
                shbuf_puts(out, (i + 1 < nk) ? ",\n" : "\n");
                free(keys[i]);
            }
            shbuf_puts(out, "]\n");
        }
        shbuf_free(&fbuf);
        return 0;
    }

    /* Mode 3: `.[]` on flat JSON array */
    if (strcmp(expr, ".[]") == 0 && *p == '[') {
        p = sh_jq_skip_ws(p + 1, end);
        ShBuf tmp = {0};
        while (p < end && *p != ']') {
            const char *vs = p;
            const char *ve = sh_jq_skip_val(p, end);
            if (*vs == '{' || *vs == '[') { shbuf_free(&tmp); shbuf_free(&fbuf); return -1; }
            sh_jq_emit_val(vs, ve, raw, &tmp);
            p = sh_jq_skip_ws(ve, end);
            if (p < end && *p == ',') p = sh_jq_skip_ws(p + 1, end);
        }
        if (p >= end || *p != ']' || sh_jq_skip_ws(p + 1, end) < end) {
            shbuf_free(&tmp); shbuf_free(&fbuf); return -1;
        }
        shbuf_push(out, tmp.data, tmp.len);
        shbuf_free(&tmp);
        shbuf_free(&fbuf);
        return 0;
    }

    /* Mode 4: `.key` or `.a.b.c` dotted object path */
    if (expr[0] == '.' && expr[1] != '\0' && *p == '{') {
        for (const char *c = expr + 1; *c; c++) {
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || *c == '_' || *c == '.' || *c == '-')) {
                shbuf_free(&fbuf);
                return -1;
            }
        }
        /* Ensure single JSON doc */
        const char *doc_end = sh_jq_skip_val(p, end);
        if (sh_jq_skip_ws(doc_end, end) < end) { shbuf_free(&fbuf); return -1; }

        const char *cur = p, *cur_end = doc_end;
        const char *ep = expr + 1;
        while (*ep) {
            const char *dot = strchr(ep, '.');
            size_t seg_len = dot ? (size_t)(dot - ep) : strlen(ep);
            if (seg_len == 0) { shbuf_free(&fbuf); return -1; }
            cur = sh_jq_skip_ws(cur, cur_end);
            if (cur >= cur_end || *cur != '{') {
                shbuf_puts(out, "null\n");
                shbuf_free(&fbuf);
                return 0;
            }
            const char *q = sh_jq_skip_ws(cur + 1, cur_end);
            bool found = false;
            while (q < cur_end && *q != '}') {
                if (*q != '"') { shbuf_free(&fbuf); return -1; }
                const char *ks = q + 1;
                const char *ke = sh_jq_skip_val(q, cur_end);
                size_t kl = (ke >= ks + 1) ? (size_t)(ke - 1 - ks) : 0;
                q = sh_jq_skip_ws(ke, cur_end);
                if (q >= cur_end || *q != ':') { shbuf_free(&fbuf); return -1; }
                const char *vs = sh_jq_skip_ws(q + 1, cur_end);
                const char *ve = sh_jq_skip_val(vs, cur_end);
                if (kl == seg_len && memcmp(ks, ep, seg_len) == 0) {
                    cur = vs;
                    cur_end = ve;
                    found = true;
                    break;
                }
                q = sh_jq_skip_ws(ve, cur_end);
                if (q < cur_end && *q == ',') q = sh_jq_skip_ws(q + 1, cur_end);
            }
            if (!found) {
                shbuf_puts(out, "null\n");
                shbuf_free(&fbuf);
                return 0;
            }
            ep = dot ? dot + 1 : ep + seg_len;
        }
        /* For nested object/array leaf, fall back to real jq for pretty-printing */
        if (cur < cur_end && (*cur == '{' || *cur == '[')) {
            shbuf_free(&fbuf);
            return -1;
        }
        sh_jq_emit_val(cur, cur_end, raw, out);
        shbuf_free(&fbuf);
        return 0;
    }

    shbuf_free(&fbuf);
    return -1;
}

#endif /* BLITZ_SHELL_EXT_H */
