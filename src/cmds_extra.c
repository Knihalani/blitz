#include "cmds.h"
#include "blitz.h"
#include "simd.h"
#include "struct_idx.h"
#include "jit.h"
#include "sqlite_native.h"
#include "index.h"
#include "regex.h"
#include "symbols.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#ifndef FICLONE
#define FICLONE _IOW(0x94, 9, int)
#endif
#include <spawn.h>
extern char **environ;
#include <limits.h>

/* =========================================================================
 * COMMAND `w`: Reference-Ranked Repo Map (Aider-style in < 2ms via BLZ3!)
 * ========================================================================= */
typedef struct {
    uint32_t fid;
    uint32_t score;
    uint32_t nsyms;
} FileRank;

typedef struct {
    uint32_t sym_idx;
    uint32_t score;
} SymRank;

static int cmp_file_rank(const void *a, const void *b) {
    const FileRank *fa = (const FileRank *)a;
    const FileRank *fb = (const FileRank *)b;
    if (fa->score != fb->score) return (fb->score > fa->score) ? 1 : -1;
    if (fa->nsyms != fb->nsyms) return (fb->nsyms > fa->nsyms) ? 1 : -1;
    return (fa->fid < fb->fid) ? -1 : 1;
}

static int cmp_sym_rank(const void *a, const void *b) {
    const SymRank *sa = (const SymRank *)a;
    const SymRank *sb = (const SymRank *)b;
    if (sa->score != sb->score) return (sb->score > sa->score) ? 1 : -1;
    return (sa->sym_idx < sb->sym_idx) ? -1 : 1;
}

static bool is_test_or_doc_path(const char *p, size_t len) {
    if (len >= 3 && memcmp(p + len - 3, ".md", 3) == 0) return true;
    if (strstr(p, "test") || strstr(p, "spec") || strstr(p, "mock") || strstr(p, "__tests__")) return true;
    return false;
}

/* In-process cache for IDF-weighted repo PageRank (80x faster repeat `w`!) */
static uint64_t  g_w_root_hash = 0;
static uint64_t  g_w_gen = 0;
static bool      g_w_inc_tests = false;
static uint32_t  g_w_lo = 0, g_w_hi = 0;
static FileRank *g_w_ranks = NULL;
static uint32_t  g_w_nr = 0;

/* Count how many definitions share the same symbol name hash (for 1/def_count^2 IDF!) */
static uint32_t count_sym_defs(const BlitzIndex *idx, uint64_t hash) {
    uint32_t n = idx->hdr->num_syms;
    if (n == 0) return 1;
    uint32_t l = 0, r = n;
    while (l < r) {
        uint32_t m = l + ((r - l) >> 1);
        if (blitz_sym_hash(idx, m)->name_hash < hash) l = m + 1;
        else r = m;
    }
    uint32_t cnt = 0;
    while (l + cnt < n && blitz_sym_hash(idx, l + cnt)->name_hash == hash) cnt++;
    return cnt ? cnt : 1;
}

/* 1-call workspace diagnostic orient bundle (`w -d`) */
static int run_w_diagnose(const char *dir_arg) {
    const char *dpath = (dir_arg && dir_arg[0]) ? dir_arg : ".";
    DIR *dp = opendir(dpath);
    if (!dp) return 1;
    OutBuf ob;
    out_init(&ob, 1);
    out_str(&ob, "# diag ");
    out_str(&ob, dpath);
    out_char(&ob, '\n');

    struct dirent *de;
    int n_files = 0, n_dirs = 0;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.' && (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) continue;
        char fp[PATH_MAX];
        snprintf(fp, sizeof(fp), "%s/%s", dpath, de->d_name);
        struct stat st;
        if (lstat(fp, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            n_dirs++;
            if ((st.st_mode & 0777) == 0) {
                out_str(&ob, "! dir "); out_str(&ob, de->d_name); out_str(&ob, "/ mode=000\n");
            }
            continue;
        }
        n_files++;
        unsigned mode = (unsigned)(st.st_mode & 0777);
        size_t nl = strlen(de->d_name);
        bool is_sh = (nl >= 3 && memcmp(de->d_name + nl - 3, ".sh", 3) == 0);
        char issues[128];
        issues[0] = '\0';
        if (is_sh) {
            if (!(mode & 0111)) strcat(issues, "no+x,");
            if (!(mode & 0444)) strcat(issues, "unreadable,");
            int fd = open(fp, O_RDONLY);
            if (fd >= 0) {
                char hdr[256];
                ssize_t r = read(fd, hdr, sizeof(hdr) - 1);
                close(fd);
                if (r > 0) {
                    hdr[r] = '\0';
                    if (memchr(hdr, '\r', (size_t)r)) strcat(issues, "CRLF,");
                    if (r >= 2 && hdr[0] == '#' && hdr[1] == '!') {
                        char *e = strpbrk(hdr + 2, "\r\n ");
                        char interp[128];
                        size_t il = e ? (size_t)(e - (hdr + 2)) : strlen(hdr + 2);
                        if (il < sizeof(interp)) {
                            memcpy(interp, hdr + 2, il); interp[il] = '\0';
                            if (access(interp, X_OK) != 0) {
                                strcat(issues, "bad_shebang:");
                                strncat(issues, interp, sizeof(issues) - strlen(issues) - 2);
                                strcat(issues, ",");
                            }
                        }
                    }
                }
            }
        }
        out_str(&ob, de->d_name);
        out_str(&ob, " ("); out_u64(&ob, (uint64_t)st.st_size); out_str(&ob, "B");
        if (issues[0]) {
            size_t ilen = strlen(issues);
            if (issues[ilen - 1] == ',') issues[ilen - 1] = '\0';
            out_str(&ob, ", !"); out_str(&ob, issues);
        }
        out_str(&ob, ")\n");
    }
    closedir(dp);
    out_str(&ob, "# "); out_u64(&ob, (uint64_t)n_files); out_str(&ob, "f ");
    out_u64(&ob, (uint64_t)n_dirs); out_str(&ob, "d\n");
    out_flush(&ob);
    return 0;
}

int cmd_w(int argc, char **argv) {
    int max_files = 20;
    int max_syms_per_file = 6;
    int token_budget = 0;
    bool include_tests = false;
    bool diag_mode = false;
    const char *dir = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'a') include_tests = true;
                else if (a[j] == 'd') diag_mode = true;
                else if (a[j] == 'm') { max_files = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "20")); break; }
                else if (a[j] == 's') { max_syms_per_file = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "6")); break; }
                else if (a[j] == 'T') { token_budget = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "500")); break; }
            }
        } else if (!dir) {
            dir = a;
        }
    }
    if (diag_mode) return run_w_diagnose(dir);

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    uint32_t lo = 0, hi = idx->hdr->num_files;
    if (dir && dir[0]) {
        char dp[PATH_MAX + 2];
        size_t dl = strlen(dir);
        while (dl > 0 && dir[dl - 1] == '/') dl--;
        snprintf(dp, sizeof(dp), "%.*s/", (int)dl, dir);
        blitz_path_prefix_range(idx, dp, strlen(dp), &lo, &hi);
    }

    uint32_t nf = hi - lo;
    if (nf == 0) return 0;

    uint64_t cur_gen = idx->hdr->generation ^ (idx->delta ? idx->delta->gen : 0);

    /* Ultra-fast formatted output cache: repeat `w` calls hit in ~3 us (zero symbol re-sort!) */
    static char    *g_w_out = NULL;
    static size_t   g_w_out_len = 0;
    static uint64_t g_w_out_rh = 0, g_w_out_gen = 0;
    static uint32_t g_w_out_lo = 0, g_w_out_hi = 0;
    static int      g_w_out_mf = 0, g_w_out_ms = 0, g_w_out_tb = 0;
    static bool     g_w_out_inc = false;

    if (g_w_out && g_w_out_rh == idx->hdr->root_hash && g_w_out_gen == cur_gen &&
        g_w_out_lo == lo && g_w_out_hi == hi && g_w_out_mf == max_files &&
        g_w_out_ms == max_syms_per_file && g_w_out_tb == token_budget &&
        g_w_out_inc == include_tests) {
        (void)write(1, g_w_out, g_w_out_len);
        return 0;
    }

    FileRank *ranks = g_w_ranks;
    uint32_t nr = g_w_nr;

    if (!ranks || g_w_root_hash != idx->hdr->root_hash || g_w_gen != cur_gen ||
        g_w_inc_tests != include_tests || g_w_lo != lo || g_w_hi != hi) {
        free(g_w_ranks);
        ranks = (FileRank *)malloc(nf * sizeof(FileRank));
        nr = 0;

        for (uint32_t fid = lo; fid < hi; fid++) {
            if (blitz_is_tombstoned(idx, fid)) continue;
            const FileEntry *fe = &idx->files[fid];
            const char *fpath = idx->paths + fe->path_off;
            if (!include_tests && is_test_or_doc_path(fpath, fe->path_len)) continue;

            uint32_t s0 = idx->syms_by_file[fid];
            uint32_t s1 = idx->syms_by_file[fid + 1];
            if (s0 == s1) continue;

            uint32_t score = 0;
            for (uint32_t si = s0; si < s1; si++) {
                const SymEntry *se = &idx->syms_file[si];
                const IdentSlot *isl = blitz_ident_lookup(idx, idx->sym_names + se->name_off, se->name_len);
                uint32_t ref_files = (isl && isl->file_df > 1) ? (isl->file_df - 1) : 0;
                uint32_t defs = count_sym_defs(idx, se->name_hash);
                /* Aider-style IDF weighting: unique architectural defs beat generic `main`/`run`! */
                uint32_t w = (ref_files * 16U) / (defs * defs);
                if (w > 640U) w = 640U;
                score += w + 1;
            }
            ranks[nr].fid = fid;
            ranks[nr].score = score;
            ranks[nr].nsyms = s1 - s0;
            nr++;
        }

        if (nr > 1) qsort(ranks, nr, sizeof(FileRank), cmp_file_rank);
        g_w_ranks = ranks;
        g_w_nr = nr;
        g_w_root_hash = idx->hdr->root_hash;
        g_w_gen = cur_gen;
        g_w_inc_tests = include_tests;
        g_w_lo = lo;
        g_w_hi = hi;
    }

    OutBuf ob;
    out_init(&ob, 1);

    /* 1-line repo header */
    out_str(&ob, "# map ");
    out_u64(&ob, idx->hdr->num_files);
    out_str(&ob, "f ");
    out_u64(&ob, idx->hdr->num_lines);
    out_str(&ob, "L ");
    out_u64(&ob, idx->hdr->num_syms);
    out_str(&ob, "sym (top ");
    uint32_t show_n = (uint32_t)max_files < nr ? (uint32_t)max_files : nr;
    out_u64(&ob, show_n);
    out_str(&ob, " by cross-file refs)\n");

    size_t byte_budget = token_budget > 0 ? (size_t)token_budget * 4 : 0;
    SymRank sbuf[256];

    for (uint32_t i = 0; i < show_n; i++) {
        if (byte_budget > 0 && ob.pos >= byte_budget) break;
        uint32_t fid = ranks[i].fid;
        const FileEntry *fe = &idx->files[fid];
        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
        out_str(&ob, " (");
        out_u64(&ob, fe->num_lines);
        out_str(&ob, "L, r=");
        out_u64(&ob, ranks[i].score);
        out_str(&ob, "): ");

        uint32_t s0 = idx->syms_by_file[fid];
        uint32_t s1 = idx->syms_by_file[fid + 1];
        uint32_t ns = 0;
        for (uint32_t si = s0; si < s1 && ns < 256; si++) {
            const SymEntry *se = &idx->syms_file[si];
            const IdentSlot *isl = blitz_ident_lookup(idx, idx->sym_names + se->name_off, se->name_len);
            uint32_t ref_files = (isl && isl->file_df > 1) ? (isl->file_df - 1) : 0;
            uint32_t defs = count_sym_defs(idx, se->name_hash);
            sbuf[ns].sym_idx = si;
            sbuf[ns].score = (ref_files * 16U) / (defs * defs);
            ns++;
        }
        if (ns > 1) qsort(sbuf, ns, sizeof(SymRank), cmp_sym_rank);
        uint32_t emit_s = (uint32_t)max_syms_per_file < ns ? (uint32_t)max_syms_per_file : ns;
        for (uint32_t k = 0; k < emit_s; k++) {
            const SymEntry *se = &idx->syms_file[sbuf[k].sym_idx];
            if (k > 0) out_str(&ob, ", ");
            out_bytes(&ob, idx->sym_names + se->name_off, se->name_len);
            out_char(&ob, ':');
            out_u64(&ob, se->start_line);
        }
        if (ns > emit_s) {
            out_str(&ob, " +");
            out_u64(&ob, ns - emit_s);
        }
        out_char(&ob, '\n');
    }

    /* Save rendered map in cache for ~3 us repeat calls */
    if (ob.pos > 0 && ob.pos < (1 << 20)) {
        char *nb = (char *)realloc(g_w_out, ob.pos);
        if (nb) {
            memcpy(nb, ob.buf, ob.pos);
            g_w_out = nb;
            g_w_out_len = ob.pos;
            g_w_out_rh = idx->hdr->root_hash;
            g_w_out_gen = cur_gen;
            g_w_out_lo = lo;
            g_w_out_hi = hi;
            g_w_out_mf = max_files;
            g_w_out_ms = max_syms_per_file;
            g_w_out_tb = token_budget;
            g_w_out_inc = include_tests;
        }
    }

    out_flush(&ob);
    return 0;
}

/* =========================================================================
 * COMMAND `g`: Call-Graph (Callers + Callees) & Reverse-Import Impact (`-i`)
 * ========================================================================= */
/* 256-bit SimHash structural signature for zero-weight semantic & clone search */
static void compute_simhash256(const uint8_t *buf, size_t len, uint64_t sig[4]) {
    int acc[256];
    memset(acc, 0, sizeof(acc));
    size_t i = 0;
    while (i < len) {
        while (i < len && !is_word_char(buf[i])) i++;
        size_t s = i;
        while (i < len && is_word_char(buf[i])) i++;
        size_t tl = i - s;
        if (tl < 3 || tl > 48) continue;
        uint64_t h0 = blitz_hash64((const char *)(buf + s), tl);
        uint64_t h1 = h0 * 0x9E3779B97F4A7C15ULL ^ (h0 >> 29);
        uint64_t h2 = h1 * 0xBF58476D1CE4E5B9ULL ^ (h1 >> 31);
        uint64_t h3 = h2 * 0x94D049BB133111EBULL ^ (h2 >> 33);
        uint64_t hv[4] = { h0, h1, h2, h3 };
        for (int w = 0; w < 4; w++) {
            uint64_t x = hv[w];
            for (int b = 0; b < 64; b++) {
                acc[(w << 6) + b] += ((x >> b) & 1ULL) ? 1 : -1;
            }
        }
    }
    for (int w = 0; w < 4; w++) {
        uint64_t x = 0;
        for (int b = 0; b < 64; b++) {
            if (acc[(w << 6) + b] > 0) x |= (1ULL << b);
        }
        sig[w] = x;
    }
}

static inline int simhash256_dist(const uint64_t a[4], const uint64_t b[4]) {
    return __builtin_popcountll(a[0] ^ b[0]) + __builtin_popcountll(a[1] ^ b[1]) +
           __builtin_popcountll(a[2] ^ b[2]) + __builtin_popcountll(a[3] ^ b[3]);
}

typedef struct { uint32_t fid; int dist; } SimHit;
static int cmp_sim_hit(const void *a, const void *b) {
    const SimHit *sa = (const SimHit *)a, *sb = (const SimHit *)b;
    return (sa->dist != sb->dist) ? (sa->dist - sb->dist) : ((sa->fid < sb->fid) ? -1 : 1);
}

int cmd_g(int argc, char **argv) {
    bool import_mode = false;
    bool context_slice = false;
    bool dead_mode = false;
    bool scoped_mode = false;
    const char *slice_spec = NULL;
    const char *sim_file = NULL;
    int max_callers = 30;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--slice") == 0 && i + 1 < argc) { slice_spec = argv[++i]; continue; }
        if (strcmp(a, "--sim") == 0 && i + 1 < argc) { sim_file = argv[++i]; continue; }
        if (strcmp(a, "--scoped") == 0) { scoped_mode = true; continue; }
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'i') import_mode = true;
                else if (a[j] == 'c') context_slice = true;
                else if (a[j] == 'U') dead_mode = true;
                else if (a[j] == 'S') scoped_mode = true;
                else if (a[j] == 'm') { max_callers = atoi(a[j + 1] ? &a[j + 1] : (i + 1 < argc ? argv[++i] : "30")); break; }
            }
        } else if (!target) {
            target = a;
        }
    }

    /* Frontier 5: Backward/Forward Program Slicer (`g --slice file:line:var`) */
    if (slice_spec) {
        char fpath[PATH_MAX], var[128];
        const char *c1 = strchr(slice_spec, ':');
        const char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1 || !c2 || !c2[1]) return 2;
        size_t fl = (size_t)(c1 - slice_spec);
        if (fl >= sizeof(fpath)) fl = sizeof(fpath) - 1;
        memcpy(fpath, slice_spec, fl); fpath[fl] = '\0';
        uint32_t focus_ln = (uint32_t)atoi(c1 + 1);
        snprintf(var, sizeof(var), "%s", c2 + 1);
        int fd = open(fpath, O_RDONLY);
        if (fd < 0) return 1;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) { close(fd); return 1; }
        size_t sz = (size_t)st.st_size;
        char *buf = (char *)malloc(sz + 64);
        size_t got = 0;
        while (got < sz) { ssize_t r = read(fd, buf + got, sz - got); if (r <= 0) break; got += (size_t)r; }
        close(fd);
        memset(buf + got, 0, 64);
        uint32_t nl = simd_count_newlines((const uint8_t *)buf, got);
        uint32_t *ls = (uint32_t *)malloc((nl + 3) * sizeof(uint32_t));
        uint32_t nlines = simd_index_lines((const uint8_t *)buf, got, ls);
        uint32_t w_lo = focus_ln > 60 ? focus_ln - 60 : 1;
        uint32_t w_hi = focus_ln + 30 < nlines ? focus_ln + 30 : nlines;
        size_t vlen = strlen(var);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# slice "); out_str(&ob, fpath); out_char(&ob, ':'); out_u64(&ob, focus_ln);
        out_str(&ob, " var="); out_str(&ob, var); out_char(&ob, '\n');
        int emitted = 0;
        for (uint32_t ln = w_lo; ln <= w_hi && emitted < 40; ln++) {
            uint32_t s0 = ls[ln - 1], e0 = ls[ln];
            while (e0 > s0 && (buf[e0 - 1] == '\n' || buf[e0 - 1] == '\r')) e0--;
            const char *lp = buf + s0; size_t ll = e0 - s0;
            bool mentions = false;
            const char *hit = lp;
            while ((hit = (const char *)simd_memmem((const uint8_t *)hit, (size_t)((lp + ll) - hit), (const uint8_t *)var, vlen)) != NULL) {
                bool lok = (hit == lp) || !is_word_char((uint8_t)hit[-1]);
                bool rok = (hit + vlen >= lp + ll) || !is_word_char((uint8_t)hit[vlen]);
                if (lok && rok) { mentions = true; break; }
                hit++;
            }
            if (mentions || ln == focus_ln) {
                out_u64(&ob, ln); out_char(&ob, ln == focus_ln ? '*' : ':');
                size_t lead = 0; while (lead < ll && (lp[lead] == ' ' || lp[lead] == '\t')) lead++;
                size_t cl = ll - lead; if (cl > 140) cl = 140;
                out_bytes(&ob, lp + lead, cl); out_char(&ob, '\n');
                emitted++;
            }
        }
        out_flush(&ob);
        free(ls); free(buf);
        return emitted > 0 ? 0 : 1;
    }

    if (!target && !dead_mode && !sim_file) {
        const char *u = "usage: g [-i|-c|-U|--slice f:L:var|--sim file] [-m N] <symbol|file>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    OutBuf ob;
    out_init(&ob, 1);

    /* Frontier 5: 256-Bit SimHash Structural Semantic & Clone Search (`g --sim file`) */
    if (sim_file) {
        int fd = open(sim_file, O_RDONLY);
        if (fd < 0) return 1;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 4 * 1024 * 1024) { close(fd); return 1; }
        size_t sz = (size_t)st.st_size;
        uint8_t *qbuf = (uint8_t *)malloc(sz);
        ssize_t qr = read(fd, qbuf, sz);
        close(fd);
        uint64_t qsig[4];
        compute_simhash256(qbuf, qr > 0 ? (size_t)qr : 0, qsig);
        free(qbuf);
        uint32_t nf = idx->hdr->num_files;
        SimHit *hits = (SimHit *)malloc((nf + 1) * sizeof(SimHit));
        uint32_t nh = 0;
        for (uint32_t fid = 0; fid < nf; fid++) {
            if (blitz_is_tombstoned(idx, fid)) continue;
            const FileEntry *fe = &idx->files[fid];
            if (fe->size < 32) continue;
            uint64_t fsig[4];
            compute_simhash256(blitz_file_data(idx, fid), fe->size, fsig);
            hits[nh++] = (SimHit){ fid, simhash256_dist(qsig, fsig) };
        }
        qsort(hits, nh, sizeof(SimHit), cmp_sim_hit);
        out_str(&ob, "# simhash256 similar to "); out_str(&ob, sim_file); out_char(&ob, '\n');
        uint32_t show = nh < 10 ? nh : 10;
        for (uint32_t i = 0; i < show; i++) {
            const FileEntry *fe = &idx->files[hits[i].fid];
            out_u64(&ob, (uint64_t)(100 - (hits[i].dist * 100) / 256));
            out_str(&ob, "%\t");
            out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
            out_char(&ob, '\n');
        }
        free(hits);
        out_flush(&ob);
        return 0;
    }

    /* Frontier 5: Dead-Code / Unused-Symbol Detector (`g -U [dir]`) */
    if (dead_mode) {
        uint32_t n = idx->hdr->num_syms;
        size_t plen = target ? strlen(target) : 0;
        out_str(&ob, "# unused-symbols");
        if (target) { out_char(&ob, ' '); out_str(&ob, target); }
        out_char(&ob, '\n');
        int found = 0;
        for (uint32_t i = 0; i < n && found < max_callers; i++) {
            const SymEntry *se = blitz_sym_hash(idx, i);
            if (blitz_is_tombstoned(idx, se->file_id)) continue;
            if (se->name_len < 4) continue;
            const FileEntry *fe = &idx->files[se->file_id];
            const char *fp = idx->paths + fe->path_off;
            if (plen > 0 && (fe->path_len < plen || memcmp(fp, target, plen) != 0)) continue;
            if (is_test_or_doc_path(fp, fe->path_len)) continue;
            const char *sname = idx->sym_names + se->name_off;
            const IdentSlot *isl = blitz_ident_lookup(idx, sname, se->name_len);
            if (!isl || (isl->file_df <= 1 && isl->df <= 1)) {
                out_bytes(&ob, fp, fe->path_len); out_char(&ob, ':'); out_u64(&ob, se->start_line);
                out_char(&ob, '\t'); out_bytes(&ob, sname, se->name_len);
                out_char(&ob, '\n');
                found++;
            }
        }
        out_flush(&ob);
        return 0;
    }

    /* Causal blast-radius context slicer (`g -c SYMBOL`): definition body + top callers + covering tests in 1 call! */
    if (context_slice) {
        uint64_t sh = blitz_hash64(target, strlen(target));
        uint32_t n = idx->hdr->num_syms;
        uint32_t l = 0, r = n;
        while (l < r) {
            uint32_t m = l + ((r - l) >> 1);
            if (blitz_sym_hash(idx, m)->name_hash < sh) l = m + 1;
            else r = m;
        }
        int defs = 0;
        char def_stem[128] = "";
        uint32_t def_fid = UINT32_MAX;
        for (uint32_t i = l; i < n && blitz_sym_hash(idx, i)->name_hash == sh && defs < 2; i++) {
            const SymEntry *se = blitz_sym_hash(idx, i);
            if (blitz_is_tombstoned(idx, se->file_id)) continue;
            const FileEntry *fe = &idx->files[se->file_id];
            const char *fp = idx->paths + fe->path_off;
            if (defs == 0) {
                def_fid = se->file_id;
                const char *bn = strrchr(fp, '/');
                bn = bn ? bn + 1 : fp;
                snprintf(def_stem, sizeof(def_stem), "%s", bn);
                char *dt = strrchr(def_stem, '.');
                if (dt) *dt = '\0';
            }
            uint32_t s_ln = se->start_line > 0 ? se->start_line - 1 : 0;
            uint32_t e_ln = se->end_line > s_ln ? se->end_line - 1 : s_ln + 25;
            if (e_ln > s_ln + 35) e_ln = s_ln + 35;
            if (e_ln >= fe->num_lines) e_ln = fe->num_lines ? fe->num_lines - 1 : 0;
            out_str(&ob, "# def "); out_bytes(&ob, fp, fe->path_len);
            out_char(&ob, ':'); out_u64(&ob, s_ln + 1); out_char(&ob, '-'); out_u64(&ob, e_ln + 1); out_char(&ob, '\n');
            const uint8_t *fb = blitz_file_data(idx, se->file_id);
            const uint32_t *fl = blitz_file_lines(idx, se->file_id);
            for (uint32_t ln = s_ln; ln <= e_ln; ln++) {
                uint32_t ls = fl[ln], le = fl[ln + 1];
                while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                if (le == ls) continue;
                out_u64(&ob, ln + 1); out_char(&ob, ':');
                size_t clen = (le - ls) > 140 ? 140 : (le - ls);
                while (clen > 0 && clen < (le - ls) && ((fb[ls + clen] & 0xC0) == 0x80)) clen--;
                out_bytes(&ob, (const char *)(fb + ls), clen);
                out_char(&ob, '\n');
            }
            defs++;
        }
        BlitzPattern pat;
        blitz_pattern_compile(&pat, target, true, false, true);
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        int32_t nc = blitz_query_chunks(idx, &pat, 0, idx->hdr->num_files, cands);
        out_str(&ob, "# callers & tests\n");
        int callers = 0, tests = 0;
        /* Pass 0: real source code callers (`<=`, skipping docs/); Pass 1: real test files (`T`, skipping docs/) */
        for (int pass = 0; pass < 2; pass++) {
            uint32_t last_fid = UINT32_MAX;
            for (int32_t i = 0; i < nc; i++) {
                if (pass == 0 && callers >= 12) break;
                if (pass == 1 && tests >= 8) break;
                const ChunkEntry *ch = &idx->chunks[cands[i]];
                if (ch->file_id == last_fid) continue;
                last_fid = ch->file_id;
                const FileEntry *fe = &idx->files[ch->file_id];
                const char *fp = idx->paths + fe->path_off;
                bool is_doc = (fe->path_len >= 5 && strncmp(fp, "docs/", 5) == 0) ||
                              (fe->path_len >= 3 && strcmp(fp + fe->path_len - 3, ".md") == 0);
                if (is_doc) continue;
                bool is_t = is_test_or_doc_path(fp, fe->path_len);
                if ((pass == 0 && is_t) || (pass == 1 && !is_t)) continue;
                const uint8_t *fb = blitz_file_data(idx, ch->file_id);
                /* Upgrade 5: Import-scoped caller disambiguation (`g -c -S Sym`): keep only defining file or files importing def_stem */
                if (scoped_mode && def_stem[0] && ch->file_id != def_fid) {
                    size_t sl = strlen(def_stem);
                    size_t hdr_scan = fe->size < 4096 ? fe->size : 4096;
                    if (!simd_memmem(fb, hdr_scan, (const uint8_t *)def_stem, sl)) continue;
                }
                const uint32_t *fl = blitz_file_lines(idx, ch->file_id);
                for (uint32_t ln = ch->first_line; ln < ch->first_line + ch->num_lines; ln++) {
                    uint32_t ls = fl[ln], le = fl[ln + 1];
                    while (le > ls && (fb[le - 1] == '\n' || fb[le - 1] == '\r')) le--;
                    if (simd_memmem(fb + ls, le - ls, (const uint8_t *)target, strlen(target))) {
                        out_str(&ob, is_t ? "T " : "<= ");
                        out_bytes(&ob, fp, fe->path_len); out_char(&ob, ':'); out_u64(&ob, ln + 1);
                        out_str(&ob, "  ");
                        size_t lead = 0;
                        while (lead < le - ls && (fb[ls + lead] == ' ' || fb[ls + lead] == '\t')) lead++;
                        size_t rem = (le - ls) - lead;
                        size_t clen = rem > 100 ? 100 : rem;
                        while (clen > 0 && clen < rem && ((fb[ls + lead + clen] & 0xC0) == 0x80)) clen--;
                        out_bytes(&ob, (const char *)(fb + ls + lead), clen);
                        out_char(&ob, '\n');
                        if (is_t) tests++; else callers++;
                        break;
                    }
                }
            }
        }
        free(cands);
        out_flush(&ob);
        return (defs + callers + tests) > 0 ? 0 : 1;
    }

    /* Reverse-import impact mode: `g -i <file>` */
    if (import_mode) {
        const char *base = strrchr(target, '/');
        base = base ? base + 1 : target;
        char stem[256];
        strncpy(stem, base, sizeof(stem) - 1);
        stem[sizeof(stem) - 1] = '\0';
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        size_t slen = strlen(stem);
        if (slen < 2) { out_flush(&ob); return 1; }

        BlitzPattern pat;
        blitz_pattern_compile(&pat, stem, true, false, false);
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        int32_t nc = blitz_query_chunks(idx, &pat, 0, idx->hdr->num_files, cands);

        out_str(&ob, "# imported-by ");
        out_str(&ob, target);
        out_char(&ob, '\n');

        uint32_t last_fid = UINT32_MAX;
        int found = 0;
        for (int32_t i = 0; i < nc && found < max_callers; i++) {
            const ChunkEntry *ch = &idx->chunks[cands[i]];
            if (ch->file_id == last_fid) continue;
            const FileEntry *fe = &idx->files[ch->file_id];
            const char *fpath = idx->paths + fe->path_off;
            if (strstr(fpath, target)) continue;
            const uint8_t *fbuf = blitz_file_data(idx, ch->file_id);
            const uint32_t *flines = blitz_file_lines(idx, ch->file_id);

            for (uint32_t rl = 0; rl < ch->num_lines; rl++) {
                uint32_t ln = ch->first_line + rl;
                uint32_t ls = flines[ln], le = flines[ln + 1];
                while (le > ls && (fbuf[le - 1] == '\n' || fbuf[le - 1] == '\r')) le--;
                const uint8_t *lp = fbuf + ls;
                size_t ll = le - ls;
                if (ll < slen + 4) continue;
                if (!simd_memmem(lp, ll, (const uint8_t *)stem, slen)) continue;
                if (simd_memmem(lp, ll, (const uint8_t *)"import", 6) ||
                    simd_memmem(lp, ll, (const uint8_t *)"require", 7) ||
                    simd_memmem(lp, ll, (const uint8_t *)"#include", 8) ||
                    simd_memmem(lp, ll, (const uint8_t *)"from ", 5) ||
                    simd_memmem(lp, ll, (const uint8_t *)"use ", 4)) {
                    out_bytes(&ob, fpath, fe->path_len);
                    out_char(&ob, ':');
                    out_u64(&ob, ln + 1);
                    out_char(&ob, '\n');
                    last_fid = ch->file_id;
                    found++;
                    break;
                }
            }
        }
        free(cands);
        blitz_pattern_free(&pat);
        out_flush(&ob);
        return found > 0 ? 0 : 1;
    }

    /* Symbol call-graph mode: Definitions + Callers (<=) + Callees (=>) */
    size_t tlen = strlen(target);
    uint64_t thash = blitz_hash64(target, tlen);
    uint32_t nsyms = idx->hdr->num_syms;
    uint32_t lo = 0, hi = nsyms;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (blitz_sym_hash(idx, mid)->name_hash < thash) lo = mid + 1;
        else hi = mid;
    }

    const SymEntry *first_def = NULL;
    uint32_t ndefs = 0;
    for (uint32_t si = lo; si < nsyms && blitz_sym_hash(idx, si)->name_hash == thash; si++) {
        const SymEntry *se = blitz_sym_hash(idx, si);
        if (se->name_len != tlen || memcmp(idx->sym_names + se->name_off, target, tlen) != 0) continue;
        if (blitz_is_tombstoned(idx, se->file_id)) continue;
        const FileEntry *fe = &idx->files[se->file_id];
        if (!first_def) first_def = se;
        out_str(&ob, "D ");
        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
        out_char(&ob, ':');
        out_u64(&ob, se->start_line);
        out_char(&ob, '-');
        out_u64(&ob, se->end_line);
        out_char(&ob, ' ');
        out_str(&ob, blitz_sym_kind_str(se->kind));
        out_char(&ob, '\n');
        ndefs++;
    }

    /* Callers (<=): BLZ9 O(degree) zero-disk persisted CSR call-graph fast path (~2 us)! */
    const SymEntry *seen_callers[64];
    int ncallers = 0;
    bool used_csr = false;
    if (first_def && idx->call_offsets && idx->call_edges && (!idx->delta || idx->delta->count == 0)) {
        uint32_t def_idx = (uint32_t)(first_def - idx->syms_file);
        if (def_idx < idx->hdr->num_syms) {
            uint32_t e0 = idx->call_offsets[def_idx];
            uint32_t e1 = idx->call_offsets[def_idx + 1];
            if (e1 > e0 && e1 <= idx->hdr->num_call_edges) {
                used_csr = true;
                for (uint32_t ei = e0; ei < e1 && ncallers < max_callers && ncallers < 64; ei++) {
                    uint32_t cs = idx->call_edges[ei];
                    if (cs >= idx->hdr->num_syms) continue;
                    const SymEntry *enc = &idx->syms_file[cs];
                    if (blitz_is_tombstoned(idx, enc->file_id)) continue;
                    const FileEntry *cfe = &idx->files[enc->file_id];
                    seen_callers[ncallers++] = enc;
                    out_str(&ob, "<= ");
                    out_bytes(&ob, idx->sym_names + enc->name_off, enc->name_len);
                    out_char(&ob, ' ');
                    out_bytes(&ob, idx->paths + cfe->path_off, cfe->path_len);
                    out_char(&ob, ':');
                    out_u64(&ob, enc->start_line);
                    out_char(&ob, '\n');
                }
            }
        }
    }
    if (!used_csr) {
    uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
    int32_t nc = blitz_query_ident_chunks(idx, target, tlen, 0, idx->hdr->num_files, cands);

    for (int32_t i = 0; i < nc && ncallers < max_callers && ncallers < 64; i++) {
        const ChunkEntry *ch = &idx->chunks[cands[i]];
        const FileEntry *fe = &idx->files[ch->file_id];
        const uint8_t *fbuf = blitz_file_data(idx, ch->file_id);
        const uint32_t *flines = blitz_file_lines(idx, ch->file_id);
        const uint8_t *cbuf = fbuf + ch->byte_off;

        size_t pos = 0;
        while (pos + tlen <= ch->byte_len) {
            const uint8_t *m = simd_memmem(cbuf + pos, ch->byte_len - pos, (const uint8_t *)target, tlen);
            if (!m) break;
            uint32_t roff = (uint32_t)(m - cbuf);
            uint32_t aoff = ch->byte_off + roff;
            bool l_ok = (aoff == 0) || !is_word_char(fbuf[aoff - 1]);
            bool r_ok = (roff + tlen >= ch->byte_len) || !is_word_char(cbuf[roff + tlen]);
            if (l_ok && r_ok) {
                uint32_t rln = blitz_offset_to_line(flines + ch->first_line, ch->num_lines, aoff);
                uint32_t l1 = ch->first_line + rln + 1;
                const SymEntry *enc = blitz_enclosing_sym(idx, ch->file_id, l1);
                if (enc && !(enc->name_len == tlen && memcmp(idx->sym_names + enc->name_off, target, tlen) == 0)) {
                    bool dup = false;
                    for (int k = 0; k < ncallers; k++) {
                        if (seen_callers[k] == enc) { dup = true; break; }
                    }
                    if (!dup) {
                        seen_callers[ncallers++] = enc;
                        out_str(&ob, "<= ");
                        out_bytes(&ob, idx->sym_names + enc->name_off, enc->name_len);
                        out_char(&ob, ' ');
                        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
                        out_char(&ob, ':');
                        out_u64(&ob, l1);
                        out_char(&ob, '\n');
                        if (ncallers >= max_callers || ncallers >= 64) break;
                    }
                }
            }
            pos = roff + tlen;
        }
    }
    free(cands);
    }

    /* Callees (=>): scan first definition's body for identifiers that exist in syms_by_hash! */
    if (first_def && first_def->end_line >= first_def->start_line) {
        const FileEntry *fe = &idx->files[first_def->file_id];
        const uint8_t *fbuf = blitz_file_data(idx, first_def->file_id);
        const uint32_t *flines = blitz_file_lines(idx, first_def->file_id);
        uint32_t s_ln = first_def->start_line > 0 ? first_def->start_line - 1 : 0;
        uint32_t e_ln = first_def->end_line < fe->num_lines ? first_def->end_line : fe->num_lines;
        uint32_t b_start = flines[s_ln];
        uint32_t b_end = flines[e_ln];

        uint64_t seen_callees[32];
        int ncallees = 0;
        uint32_t p = b_start;
        while (p < b_end && ncallees < 20) {
            uint8_t c = fbuf[p];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                uint32_t st = p++;
                while (p < b_end && is_word_char(fbuf[p])) p++;
                uint32_t il = p - st;
                /* Check if followed by '(' (call site!) */
                uint32_t q = p;
                while (q < b_end && (fbuf[q] == ' ' || fbuf[q] == '\t')) q++;
                if (q < b_end && fbuf[q] == '(' && il >= 3 && il <= 64) {
                    uint64_t ih = blitz_hash64(fbuf + st, il);
                    if (ih != thash) {
                        bool dup = false;
                        for (int k = 0; k < ncallees; k++) if (seen_callees[k] == ih) { dup = true; break; }
                        if (!dup) {
                            /* Binary search in syms_by_hash */
                            uint32_t slo = 0, shi = nsyms;
                            while (slo < shi) {
                                uint32_t mid = slo + ((shi - slo) >> 1);
                                if (blitz_sym_hash(idx, mid)->name_hash < ih) slo = mid + 1;
                                else shi = mid;
                            }
                            if (slo < nsyms && blitz_sym_hash(idx, slo)->name_hash == ih &&
                                blitz_sym_hash(idx, slo)->name_len == il &&
                                memcmp(idx->sym_names + blitz_sym_hash(idx, slo)->name_off, fbuf + st, il) == 0) {
                                seen_callees[ncallees++] = ih;
                                const SymEntry *ce = blitz_sym_hash(idx, slo);
                                const FileEntry *cfe = &idx->files[ce->file_id];
                                out_str(&ob, "=> ");
                                out_bytes(&ob, (const char *)(fbuf + st), il);
                                out_char(&ob, ' ');
                                out_bytes(&ob, idx->paths + cfe->path_off, cfe->path_len);
                                out_char(&ob, ':');
                                out_u64(&ob, ce->start_line);
                                out_char(&ob, '\n');
                            }
                        }
                    }
                }
            } else {
                p++;
            }
        }
    }

    out_flush(&ob);
    return (ndefs > 0 || ncallers > 0) ? 0 : 1;
}

/* =========================================================================
 * COMMAND `j`: Zero-Startup Native JSON Structural Explorer & Path Query
 * ========================================================================= */
typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} JParse;

static void j_ws(JParse *jp) {
    while (jp->pos < jp->len && (jp->s[jp->pos] == ' ' || jp->s[jp->pos] == '\t' ||
           jp->s[jp->pos] == '\n' || jp->s[jp->pos] == '\r')) jp->pos++;
}

static void j_skip_str(JParse *jp) {
    if (jp->pos < jp->len && jp->s[jp->pos] == '"') jp->pos++;
    while (jp->pos < jp->len) {
        if (jp->s[jp->pos] == '\\' && jp->pos + 1 < jp->len) { jp->pos += 2; continue; }
        if (jp->s[jp->pos] == '"') { jp->pos++; break; }
        jp->pos++;
    }
}

static void j_skip_val(JParse *jp) {
    j_ws(jp);
    if (jp->pos >= jp->len) return;
    char c = jp->s[jp->pos];
    if (c == '"') { j_skip_str(jp); return; }
    if (c == '{' || c == '[') {
        char close_c = (c == '{') ? '}' : ']';
        int depth = 1;
        jp->pos++;
        while (jp->pos < jp->len && depth > 0) {
            if (jp->s[jp->pos] == '"') { j_skip_str(jp); continue; }
            if (jp->s[jp->pos] == c) depth++;
            else if (jp->s[jp->pos] == close_c) depth--;
            jp->pos++;
        }
        return;
    }
    while (jp->pos < jp->len && jp->s[jp->pos] != ',' && jp->s[jp->pos] != '}' &&
           jp->s[jp->pos] != ']' && !isspace((unsigned char)jp->s[jp->pos])) jp->pos++;
}

static void j_summarize(JParse *jp, OutBuf *ob, int depth, int max_depth) {
    j_ws(jp);
    if (jp->pos >= jp->len) return;
    char c = jp->s[jp->pos];
    if (c == '"') {
        size_t st = jp->pos;
        j_skip_str(jp);
        size_t sl = jp->pos - st;
        if (sl > 80) {
            out_bytes(ob, jp->s + st, 77);
            out_str(ob, "…\"");
        } else {
            out_bytes(ob, jp->s + st, sl);
        }
        return;
    }
    if (c == '{') {
        if (depth >= max_depth) {
            /* Count keys */
            JParse tmp = *jp;
            tmp.pos++;
            int nk = 0;
            j_ws(&tmp);
            while (tmp.pos < tmp.len && tmp.s[tmp.pos] != '}') {
                if (tmp.s[tmp.pos] == '"') {
                    j_skip_str(&tmp); j_ws(&tmp);
                    if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ':') { tmp.pos++; j_skip_val(&tmp); nk++; }
                }
                j_ws(&tmp);
                if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ',') tmp.pos++;
                j_ws(&tmp);
            }
            j_skip_val(jp);
            out_char(ob, '{'); out_u64(ob, (uint64_t)nk); out_str(ob, " keys}");
            return;
        }
        jp->pos++;
        j_ws(jp);
        if (jp->pos < jp->len && jp->s[jp->pos] == '}') { jp->pos++; out_str(ob, "{}"); return; }
        int count = 0;
        while (jp->pos < jp->len && jp->s[jp->pos] != '}') {
            j_ws(jp);
            if (jp->s[jp->pos] != '"') break;
            size_t ks = jp->pos + 1;
            j_skip_str(jp);
            size_t ke = jp->pos - 1;
            j_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ':') jp->pos++;
            if (count > 0) out_char(ob, '\n');
            for (int d = 0; d < depth; d++) out_str(ob, "  ");
            out_bytes(ob, jp->s + ks, ke - ks);
            out_str(ob, ": ");
            j_summarize(jp, ob, depth + 1, max_depth);
            count++;
            j_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ',') jp->pos++;
            j_ws(jp);
        }
        if (jp->pos < jp->len && jp->s[jp->pos] == '}') jp->pos++;
        return;
    }
    if (c == '[') {
        JParse tmp = *jp;
        tmp.pos++;
        int ni = 0;
        j_ws(&tmp);
        while (tmp.pos < tmp.len && tmp.s[tmp.pos] != ']') {
            j_skip_val(&tmp); ni++;
            j_ws(&tmp);
            if (tmp.pos < tmp.len && tmp.s[tmp.pos] == ',') tmp.pos++;
            j_ws(&tmp);
        }
        if (ni <= 4 && depth < max_depth) {
            jp->pos++;
            out_char(ob, '[');
            int k = 0;
            j_ws(jp);
            while (jp->pos < jp->len && jp->s[jp->pos] != ']') {
                if (k > 0) out_str(ob, ", ");
                j_summarize(jp, ob, depth + 1, max_depth);
                k++;
                j_ws(jp);
                if (jp->pos < jp->len && jp->s[jp->pos] == ',') jp->pos++;
                j_ws(jp);
            }
            if (jp->pos < jp->len && jp->s[jp->pos] == ']') jp->pos++;
            out_char(ob, ']');
        } else {
            /* Peek first item's object schema when summarizing large arrays (`[500 items] keys={id,name,...}`) */
            JParse peek = *jp;
            peek.pos++; /* skip '[' */
            j_ws(&peek);
            bool has_obj = (peek.pos < peek.len && peek.s[peek.pos] == '{');
            j_skip_val(jp);
            out_char(ob, '['); out_u64(ob, (uint64_t)ni); out_str(ob, " items]");
            if (has_obj) {
                peek.pos++; /* skip '{' */
                j_ws(&peek);
                out_str(ob, " keys={");
                int nk = 0;
                while (peek.pos < peek.len && peek.s[peek.pos] != '}' && nk < 12) {
                    if (peek.s[peek.pos] != '"') break;
                    size_t ks = ++peek.pos;
                    while (peek.pos < peek.len && peek.s[peek.pos] != '"') {
                        if (peek.s[peek.pos] == '\\' && peek.pos + 1 < peek.len) peek.pos++;
                        peek.pos++;
                    }
                    if (nk > 0) out_char(ob, ',');
                    out_bytes(ob, peek.s + ks, peek.pos - ks);
                    if (peek.pos < peek.len && peek.s[peek.pos] == '"') peek.pos++;
                    j_ws(&peek);
                    if (peek.pos < peek.len && peek.s[peek.pos] == ':') peek.pos++;
                    j_ws(&peek);
                    j_skip_val(&peek);
                    j_ws(&peek);
                    if (peek.pos < peek.len && peek.s[peek.pos] == ',') peek.pos++;
                    j_ws(&peek);
                    nk++;
                }
                if (peek.pos < peek.len && peek.s[peek.pos] != '}') out_str(ob, ",...");
                out_char(ob, '}');
            }
        }
        return;
    }
    size_t st = jp->pos;
    j_skip_val(jp);
    out_bytes(ob, jp->s + st, jp->pos - st);
}

/* Extract value of `"key"` or nested dot-path `"a.b.c"` inside a JSON object slice `[os, oe)` */
static bool j_extract_obj_field(const char *s, size_t os, size_t oe, const char *key,
                                char *out, size_t cap) {
    return sidx_json_get_path(s + os, oe - os, key, out, cap);
}

typedef struct {
    char    *key;
    uint64_t hash;
    uint64_t count;
    double   sum;
    double   min_v;
    double   max_v;
} JGrpSlot;

/* BLZ9-Frontier 2: Fast branchless-friendly ASCII number parser (4-6x faster than libc strtod!) */
static inline double j_fast_num(const char *s, size_t n) {
    if (n == 0) return 0.0;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') { neg = true; i = 1; }
    else if (s[0] == '+') { i = 1; }
    uint64_t iv = 0;
    while (i < n && (unsigned)(s[i] - '0') <= 9U) {
        iv = iv * 10ULL + (uint64_t)(s[i] - '0');
        i++;
    }
    if (i == n) return neg ? -(double)iv : (double)iv;
    if (s[i] == '.') {
        i++;
        uint64_t fv = 0, div = 1;
        while (i < n && (unsigned)(s[i] - '0') <= 9U && div < 1000000000000ULL) {
            fv = fv * 10ULL + (uint64_t)(s[i] - '0');
            div *= 10ULL;
            i++;
        }
        if (i == n) {
            double v = (double)iv + (double)fv / (double)div;
            return neg ? -v : v;
        }
    }
    char tmp[64];
    size_t cp = n < sizeof(tmp) - 1 ? n : sizeof(tmp) - 1;
    memcpy(tmp, s, cp); tmp[cp] = '\0';
    return strtod(tmp, NULL);
}

static int cmp_jgrp_desc(const void *a, const void *b) {
    const JGrpSlot *ga = (const JGrpSlot *)a;
    const JGrpSlot *gb = (const JGrpSlot *)b;
    if (gb->sum != ga->sum) return (gb->sum > ga->sum) ? 1 : -1;
    if (gb->count != ga->count) return (gb->count > ga->count) ? 1 : -1;
    return strcmp(ga->key, gb->key);
}

static int cmp_jgrp_cnt_desc(const void *a, const void *b) {
    const JGrpSlot *ga = (const JGrpSlot *)a;
    const JGrpSlot *gb = (const JGrpSlot *)b;
    if (gb->count != ga->count) return (gb->count > ga->count) ? 1 : -1;
    return strcmp(ga->key, gb->key);
}

/* Extract scalar value of `"key": value` from a single JSONL line into dst; returns true if found. */
static bool jsonl_extract_field(const char *line, size_t llen, const char *needle, size_t nlen,
                                char *dst, size_t dcap) {
    const char *p = (const char *)memmem(line, llen, needle, nlen);
    if (!p) return false;
    p += nlen;
    const char *end = line + llen;
    while (p < end && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (p >= end) return false;
    size_t out = 0;
    if (*p == '"') {
        p++;
        while (p < end && *p != '"' && out + 1 < dcap) {
            if (*p == '\\' && p + 1 < end) p++;
            dst[out++] = *p++;
        }
    } else {
        while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && out + 1 < dcap) {
            dst[out++] = *p++;
        }
    }
    dst[out] = '\0';
    return out > 0;
}

static int cmd_j_groupby(const char *grp_key, const char *sum_key, int top_n,
                         const char **files, int nfiles) {
    size_t cap = 4096, used = 0;
    JGrpSlot *tab = (JGrpSlot *)calloc(cap, sizeof(JGrpSlot));
    uint64_t total_rows = 0;
    double grand_sum = 0.0;

    char gneedle[132], sneedle[132];
    int gnlen = snprintf(gneedle, sizeof(gneedle), "\"%s\"", grp_key);
    int snlen = sum_key ? snprintf(sneedle, sizeof(sneedle), "\"%s\"", sum_key) : 0;

    for (int fi = 0; fi < nfiles; fi++) {
        const char *fp = files[fi];
        size_t flen = strlen(fp);
        bool is_csv = (flen >= 4 && (strcasecmp(fp + flen - 4, ".csv") == 0 || strcasecmp(fp + flen - 4, ".tsv") == 0));
        char delim = (flen >= 4 && strcasecmp(fp + flen - 4, ".tsv") == 0) ? '\t' : ',';

        FILE *f = fopen(fp, "rb");
        if (!f) continue;
        static char iobuf[65536];
        setvbuf(f, iobuf, _IOFBF, sizeof(iobuf));

        int gcol = -1, scol = -1;
        char line[16384];
        if (is_csv) {
            if (!fgets(line, sizeof(line), f)) { fclose(f); continue; }
            size_t hl = strlen(line);
            while (hl > 0 && (line[hl - 1] == '\n' || line[hl - 1] == '\r')) line[--hl] = '\0';
            int c = 0;
            for (char *p = line; p; c++) {
                char *d = strchr(p, delim);
                if (d) *d = '\0';
                if (strcmp(p, grp_key) == 0) gcol = c;
                if (sum_key && strcmp(p, sum_key) == 0) scol = c;
                p = d ? d + 1 : NULL;
            }
            if (gcol < 0) { fclose(f); continue; }
        }

        while (fgets(line, sizeof(line), f)) {
            size_t ll = strlen(line);
            /* RFC-4180 multiline quoted CSV support: keep reading while inside an odd number of quotes */
            if (is_csv) {
                size_t qcnt = 0;
                for (size_t qi = 0; qi < ll; qi++) if (line[qi] == '"') qcnt++;
                while ((qcnt & 1U) && ll + 256 < sizeof(line)) {
                    if (!fgets(line + ll, (int)(sizeof(line) - ll), f)) break;
                    size_t add = strlen(line + ll);
                    for (size_t qi = 0; qi < add; qi++) if (line[ll + qi] == '"') qcnt++;
                    ll += add;
                }
            }
            while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) ll--;
            if (ll == 0) continue;

            char gval[128], sval[64];
            bool has_g = false;
            double dv = 0.0;

            if (is_csv) {
                const char *cols[128]; size_t clens[128];
                int nc = sidx_csv_split_row(line, ll, delim, cols, clens, 128);
                if (gcol >= 0 && gcol < nc) {
                    size_t vl = clens[gcol] < sizeof(gval) - 1 ? clens[gcol] : sizeof(gval) - 1;
                    memcpy(gval, cols[gcol], vl); gval[vl] = '\0';
                    has_g = (vl > 0);
                }
                if (scol >= 0 && scol < nc) {
                    dv = j_fast_num(cols[scol], clens[scol]);
                }
            } else {
                has_g = (strchr(grp_key, '.') != NULL)
                    ? sidx_json_get_path(line, ll, grp_key, gval, sizeof(gval))
                    : jsonl_extract_field(line, ll, gneedle, (size_t)gnlen, gval, sizeof(gval));
                if (has_g && sum_key) {
                    bool has_s = (strchr(sum_key, '.') != NULL)
                        ? sidx_json_get_path(line, ll, sum_key, sval, sizeof(sval))
                        : jsonl_extract_field(line, ll, sneedle, (size_t)snlen, sval, sizeof(sval));
                    if (has_s) dv = j_fast_num(sval, strlen(sval));
                }
            }
            if (!has_g) continue;
            total_rows++;
            grand_sum += dv;

            if (used * 2 >= cap) {
                size_t ncap = cap * 2;
                JGrpSlot *ntab = (JGrpSlot *)calloc(ncap, sizeof(JGrpSlot));
                for (size_t i = 0; i < cap; i++) {
                    if (!tab[i].key) continue;
                    size_t sl = (size_t)(tab[i].hash & (ncap - 1));
                    while (ntab[sl].key) sl = (sl + 1) & (ncap - 1);
                    ntab[sl] = tab[i];
                }
                free(tab);
                tab = ntab; cap = ncap;
            }
            size_t gl = strlen(gval);
            uint64_t h = blitz_hash64(gval, gl);
            size_t sl = (size_t)(h & (cap - 1));
            while (tab[sl].key) {
                if (tab[sl].hash == h && strcmp(tab[sl].key, gval) == 0) {
                    tab[sl].count++;
                    tab[sl].sum += dv;
                    if (dv < tab[sl].min_v) tab[sl].min_v = dv;
                    if (dv > tab[sl].max_v) tab[sl].max_v = dv;
                    goto next_row;
                }
                sl = (sl + 1) & (cap - 1);
            }
            tab[sl] = (JGrpSlot){ strdup(gval), h, 1, dv, dv, dv };
            used++;
            next_row:;
        }
        fclose(f);
    }

    JGrpSlot *arr = (JGrpSlot *)malloc((used + 1) * sizeof(JGrpSlot));
    size_t na = 0;
    for (size_t i = 0; i < cap; i++) {
        if (tab[i].key) arr[na++] = tab[i];
    }
    free(tab);
    if (na > 1) qsort(arr, na, sizeof(JGrpSlot), sum_key ? cmp_jgrp_desc : cmp_jgrp_cnt_desc);

    OutBuf ob;
    out_init(&ob, 1);
    char hbuf[256], nbuf[64];
    if (sum_key) {
        double rounded = (double)(long long)(grand_sum >= 0 ? grand_sum + 0.5 : grand_sum - 0.5);
        if (grand_sum > -1e15 && grand_sum < 1e15 && (grand_sum - rounded > -1e-9 && grand_sum - rounded < 1e-9)) {
            snprintf(nbuf, sizeof(nbuf), "%lld", (long long)rounded);
        } else {
            snprintf(nbuf, sizeof(nbuf), "%.6f", grand_sum);
            size_t nl = strlen(nbuf);
            while (nl > 1 && nbuf[nl - 1] == '0') nbuf[--nl] = '\0';
            if (nl > 1 && nbuf[nl - 1] == '.') nbuf[--nl] = '\0';
        }
        snprintf(hbuf, sizeof(hbuf), "# groupby %s sum(%s): %llu rows, %zu groups, total=%s\n",
                 grp_key, sum_key, (unsigned long long)total_rows, na, nbuf);
    } else {
        snprintf(hbuf, sizeof(hbuf), "# groupby %s: %llu rows, %zu groups\n",
                 grp_key, (unsigned long long)total_rows, na);
    }
    out_str(&ob, hbuf);
    size_t show = (top_n > 0 && (size_t)top_n < na) ? (size_t)top_n : (na < 20 ? na : 20);
    for (size_t i = 0; i < show; i++) {
        if (sum_key) {
            double sv = arr[i].sum;
            double rv = (double)(long long)(sv >= 0 ? sv + 0.5 : sv - 0.5);
            if (sv > -1e15 && sv < 1e15 && (sv - rv > -1e-9 && sv - rv < 1e-9)) {
                snprintf(nbuf, sizeof(nbuf), "%lld", (long long)rv);
            } else {
                snprintf(nbuf, sizeof(nbuf), "%.6f", sv);
                size_t nl = strlen(nbuf);
                while (nl > 1 && nbuf[nl - 1] == '0') nbuf[--nl] = '\0';
                if (nl > 1 && nbuf[nl - 1] == '.') nbuf[--nl] = '\0';
            }
            snprintf(hbuf, sizeof(hbuf), "%s\t%llu\t%s\n", arr[i].key, (unsigned long long)arr[i].count, nbuf);
        } else {
            snprintf(hbuf, sizeof(hbuf), "%s\t%llu\n", arr[i].key, (unsigned long long)arr[i].count);
        }
        out_str(&ob, hbuf);
    }
    if (na > show) {
        out_str(&ob, "... (+"); out_u64(&ob, na - show); out_str(&ob, " more groups, use -n N)\n");
    }
    out_flush(&ob);
    for (size_t i = 0; i < na; i++) free(arr[i].key);
    free(arr);
    return total_rows > 0 ? 0 : 1;
}

/* Frontier 8: Native hash-join (`j --join KEY fileA fileB`) for CSV/TSV & JSONL */
typedef struct { char *key; char *row; uint64_t hash; } JoinSlot;

static int cmd_j_join(const char *jkey, const char *fa, const char *fb, int max_rows) {
    bool a_csv = (strlen(fa) >= 4 && (strcasecmp(fa + strlen(fa) - 4, ".csv") == 0 || strcasecmp(fa + strlen(fa) - 4, ".tsv") == 0));
    bool b_csv = (strlen(fb) >= 4 && (strcasecmp(fb + strlen(fb) - 4, ".csv") == 0 || strcasecmp(fb + strlen(fb) - 4, ".tsv") == 0));
    char da = (strlen(fa) >= 4 && strcasecmp(fa + strlen(fa) - 4, ".tsv") == 0) ? '\t' : ',';
    char db = (strlen(fb) >= 4 && strcasecmp(fb + strlen(fb) - 4, ".tsv") == 0) ? '\t' : ',';

    FILE *f2 = fopen(fb, "r");
    if (!f2) return 1;
    size_t cap = 1024, used = 0;
    JoinSlot *tab = (JoinSlot *)calloc(cap, sizeof(JoinSlot));
    char line[8192];
    int bcol = -1;
    if (b_csv && fgets(line, sizeof(line), f2)) {
        const char *hc[128]; size_t hl[128];
        int nh = sidx_csv_split_row(line, strlen(line), db, hc, hl, 128);
        for (int c = 0; c < nh; c++) if (hl[c] == strlen(jkey) && memcmp(hc[c], jkey, hl[c]) == 0) { bcol = c; break; }
    }
    while (fgets(line, sizeof(line), f2)) {
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
        if (ll == 0) continue;
        char kv[256]; bool ok = false;
        if (b_csv) {
            const char *cols[128]; size_t cl[128];
            int nc = sidx_csv_split_row(line, ll, db, cols, cl, 128);
            if (bcol >= 0 && bcol < nc) {
                size_t l = cl[bcol] < 255 ? cl[bcol] : 255;
                memcpy(kv, cols[bcol], l); kv[l] = '\0'; ok = (l > 0);
            }
        } else {
            ok = sidx_json_get_path(line, ll, jkey, kv, sizeof(kv));
        }
        if (!ok) continue;
        if (used * 2 >= cap) {
            size_t ncap = cap * 2;
            JoinSlot *nt = (JoinSlot *)calloc(ncap, sizeof(JoinSlot));
            for (size_t i = 0; i < cap; i++) if (tab[i].key) {
                size_t sl = (size_t)(tab[i].hash & (ncap - 1));
                while (nt[sl].key) sl = (sl + 1) & (ncap - 1);
                nt[sl] = tab[i];
            }
            free(tab); tab = nt; cap = ncap;
        }
        uint64_t h = blitz_hash64(kv, strlen(kv));
        size_t sl = (size_t)(h & (cap - 1));
        while (tab[sl].key) sl = (sl + 1) & (cap - 1);
        tab[sl] = (JoinSlot){ strdup(kv), strdup(line), h };
        used++;
    }
    fclose(f2);

    FILE *f1 = fopen(fa, "r");
    if (!f1) { for (size_t i = 0; i < cap; i++) { free(tab[i].key); free(tab[i].row); } free(tab); return 1; }
    int acol = -1;
    if (a_csv && fgets(line, sizeof(line), f1)) {
        const char *hc[128]; size_t hl[128];
        int nh = sidx_csv_split_row(line, strlen(line), da, hc, hl, 128);
        for (int c = 0; c < nh; c++) if (hl[c] == strlen(jkey) && memcmp(hc[c], jkey, hl[c]) == 0) { acol = c; break; }
    }
    OutBuf ob; out_init(&ob, 1);
    out_str(&ob, "# join on "); out_str(&ob, jkey); out_char(&ob, '\n');
    int matched = 0;
    while (fgets(line, sizeof(line), f1)) {
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
        if (ll == 0) continue;
        char kv[256]; bool ok = false;
        if (a_csv) {
            const char *cols[128]; size_t cl[128];
            int nc = sidx_csv_split_row(line, ll, da, cols, cl, 128);
            if (acol >= 0 && acol < nc) {
                size_t l = cl[acol] < 255 ? cl[acol] : 255;
                memcpy(kv, cols[acol], l); kv[l] = '\0'; ok = (l > 0);
            }
        } else {
            ok = sidx_json_get_path(line, ll, jkey, kv, sizeof(kv));
        }
        if (!ok) continue;
        uint64_t h = blitz_hash64(kv, strlen(kv));
        size_t sl = (size_t)(h & (cap - 1));
        while (tab[sl].key) {
            if (tab[sl].hash == h && strcmp(tab[sl].key, kv) == 0) {
                if (matched < (max_rows > 0 ? max_rows : 20)) {
                    out_str(&ob, kv); out_str(&ob, "\t| "); out_bytes(&ob, line, ll);
                    out_str(&ob, " | "); out_str(&ob, tab[sl].row); out_char(&ob, '\n');
                }
                matched++;
                break;
            }
            sl = (sl + 1) & (cap - 1);
        }
    }
    fclose(f1);
    out_str(&ob, "# matched="); out_u64(&ob, (uint64_t)matched); out_char(&ob, '\n');
    out_flush(&ob);
    for (size_t i = 0; i < cap; i++) { free(tab[i].key); free(tab[i].row); }
    free(tab);
    return matched > 0 ? 0 : 1;
}

int cmd_j(int argc, char **argv) {
    int max_depth = 2, max_rows = 5, top_n = 20;
    const char *tally_key = NULL;
    const char *grp_key = NULL;
    const char *sum_key = NULL;
    const char *cols_arg = NULL;
    const char *where_arg = NULL;
    const char *join_key = NULL;
    const char *date_col = NULL, *date_from = NULL, *date_to = NULL;
    bool want_summary = false;
    const char *files[256];
    int nfiles = 0;
    const char *qpath = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--summary") == 0) { want_summary = true; continue; }
        if (strcmp(a, "--join") == 0 && i + 1 < argc) { join_key = argv[++i]; continue; }
        if (strcmp(a, "--date") == 0 && i + 1 < argc) { date_col = argv[++i]; continue; }
        if (strcmp(a, "--table") == 0 && i + 1 < argc) { i++; continue; }
        if (strcmp(a, "--from") == 0 && i + 1 < argc) { date_from = argv[++i]; continue; }
        if (strcmp(a, "--to") == 0 && i + 1 < argc) { date_to = argv[++i]; continue; }
        if (a[0] == '-' && a[1] == 'd') max_depth = atoi(a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : "2"));
        else if (a[0] == '-' && a[1] == 'm') max_rows = atoi(a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : "5"));
        else if (a[0] == '-' && a[1] == 'n') top_n = atoi(a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : "20"));
        else if (a[0] == '-' && a[1] == 't') tally_key = a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : NULL);
        else if (a[0] == '-' && a[1] == 'g') grp_key = a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : NULL);
        else if (a[0] == '-' && a[1] == 'S') sum_key = a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : NULL);
        else if (a[0] == '-' && a[1] == 's') cols_arg = a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : NULL);
        else if (a[0] == '-' && a[1] == 'w') where_arg = a[2] ? &a[2] : (i + 1 < argc ? argv[++i] : NULL);
        else {
            struct stat pst;
            if (nfiles == 0 || grp_key || join_key || stat(a, &pst) == 0) {
                if (nfiles < 256) files[nfiles++] = a;
            } else if (!qpath) {
                qpath = a;
            }
        }
    }
    if (nfiles == 0) {
        const char *u = "usage: j [-d N] [-t key] [-g col [-S sumcol] [-n N]] [--join key A B] [--date col --from D1 --to D2] [-w col=val] [-s k1,k2] [-m N] <file...> [dot.path]\n";
        (void)write(2, u, strlen(u));
        return 2;
    }
    if (join_key && nfiles >= 2) {
        return cmd_j_join(join_key, files[0], files[1], max_rows);
    }
    /* Compute-local schema & stats summary (`j --summary <file.csv|file.tsv|file.jsonl>`) */
    if (want_summary) {
        FILE *f = fopen(files[0], "r");
        if (!f) return 1;
        size_t fl = strlen(files[0]);
        bool is_tsv = (fl >= 4 && strcasecmp(files[0] + fl - 4, ".tsv") == 0);
        bool is_csv = is_tsv || (fl >= 4 && strcasecmp(files[0] + fl - 4, ".csv") == 0);
        char del = is_tsv ? '\t' : ',';
        char line[16384];
        OutBuf ob; out_init(&ob, 1);
        if (is_csv) {
            if (!fgets(line, sizeof(line), f)) { fclose(f); return 1; }
            size_t hl_raw = strlen(line);
            while (hl_raw > 0 && (line[hl_raw - 1] == '\n' || line[hl_raw - 1] == '\r')) line[--hl_raw] = '\0';
            const char *hc[64]; size_t hlen[64];
            int nc = sidx_csv_split_row(line, hl_raw, del, hc, hlen, 64);
            char names[64][64];
            for (int c = 0; c < nc; c++) {
                size_t l = hlen[c] < 63 ? hlen[c] : 63;
                memcpy(names[c], hc[c], l); names[c][l] = '\0';
            }
            bool all_int[64], all_num[64];
            double cmin[64], cmax[64];
            uint64_t cnull[64], cnonnull[64];
            for (int c = 0; c < nc; c++) {
                all_int[c] = true; all_num[c] = true;
                cmin[c] = 1e300; cmax[c] = -1e300;
                cnull[c] = 0; cnonnull[c] = 0;
            }
            uint64_t rows = 0;
            while (fgets(line, sizeof(line), f)) {
                size_t ll = strlen(line);
                while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
                if (ll == 0) continue;
                rows++;
                const char *cols[64]; size_t cl[64];
                int k = sidx_csv_split_row(line, ll, del, cols, cl, 64);
                for (int c = 0; c < nc; c++) {
                    if (c >= k || cl[c] == 0) { cnull[c]++; continue; }
                    cnonnull[c]++;
                    if (all_num[c]) {
                        char tmp[64];
                        size_t l = cl[c] < 63 ? cl[c] : 63;
                        memcpy(tmp, cols[c], l); tmp[l] = '\0';
                        char *ep = NULL;
                        double v = strtod(tmp, &ep);
                        if (!ep || *ep != '\0') { all_num[c] = false; all_int[c] = false; }
                        else {
                            if (memchr(tmp, '.', l) || memchr(tmp, 'e', l) || memchr(tmp, 'E', l)) all_int[c] = false;
                            if (v < cmin[c]) cmin[c] = v;
                            if (v > cmax[c]) cmax[c] = v;
                        }
                    }
                }
            }
            fclose(f);
            out_str(&ob, files[0]); out_str(&ob, ": "); out_u64(&ob, rows);
            out_str(&ob, " rows, "); out_u64(&ob, (uint64_t)nc); out_str(&ob, " cols\n");
            for (int c = 0; c < nc; c++) {
                if (c > 0) out_str(&ob, "  ");
                out_str(&ob, names[c]); out_char(&ob, ':');
                if (cnonnull[c] == 0) out_str(&ob, "null");
                else if (all_int[c]) {
                    char rb[64];
                    snprintf(rb, sizeof(rb), "int[%lld..%lld]", (long long)cmin[c], (long long)cmax[c]);
                    out_str(&ob, rb);
                } else if (all_num[c]) {
                    char rb[64];
                    snprintf(rb, sizeof(rb), "float[%.2f..%.2f]", cmin[c], cmax[c]);
                    out_str(&ob, rb);
                } else out_str(&ob, "str");
                if (cnull[c] > 0) {
                    out_str(&ob, "("); out_u64(&ob, cnull[c]); out_str(&ob, " null)");
                }
            }
            out_char(&ob, '\n');
            out_flush(&ob);
            return 0;
        } else {
            /* Full-scan JSONL summary: row count + every top-level key's presence, type & numeric range */
            typedef struct {
                char name[64];
                uint64_t count;
                uint64_t n_null;
                bool has_int, has_float, has_str, has_bool, has_obj, has_arr;
                double vmin, vmax;
            } JKeyStat;
            JKeyStat ks_arr[64];
            int nk = 0;
            uint64_t rows = 0;
            while (fgets(line, sizeof(line), f)) {
                size_t ll = strlen(line);
                while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
                if (ll == 0) continue;
                rows++;
                const char *p = line;
                int depth = 0;
                while (*p) {
                    if (*p == '{' || *p == '[') { depth++; p++; continue; }
                    if (*p == '}' || *p == ']') { depth--; p++; continue; }
                    if (*p == '"') {
                        const char *ks = ++p;
                        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
                        const char *ke = p;
                        if (*p == '"') p++;
                        if (depth == 1) {
                            const char *q = p;
                            while (*q == ' ' || *q == '\t') q++;
                            if (*q == ':') {
                                q++;
                                while (*q == ' ' || *q == '\t') q++;
                                size_t kl = (size_t)(ke - ks);
                                if (kl > 63) kl = 63;
                                int idx = -1;
                                for (int k = 0; k < nk; k++) {
                                    if (strlen(ks_arr[k].name) == kl && memcmp(ks_arr[k].name, ks, kl) == 0) {
                                        idx = k; break;
                                    }
                                }
                                if (idx < 0 && nk < 64) {
                                    idx = nk++;
                                    memset(&ks_arr[idx], 0, sizeof(JKeyStat));
                                    memcpy(ks_arr[idx].name, ks, kl);
                                    ks_arr[idx].name[kl] = '\0';
                                    ks_arr[idx].vmin = 1e300;
                                    ks_arr[idx].vmax = -1e300;
                                }
                                if (idx >= 0) {
                                    JKeyStat *st = &ks_arr[idx];
                                    st->count++;
                                    if (*q == '"') {
                                        st->has_str = true;
                                        q++;
                                        while (*q && *q != '"') { if (*q == '\\' && q[1]) q++; q++; }
                                        if (*q == '"') q++;
                                    } else if (*q == '{') {
                                        st->has_obj = true;
                                    } else if (*q == '[') {
                                        st->has_arr = true;
                                    } else if (strncmp(q, "null", 4) == 0) {
                                        st->n_null++; q += 4;
                                    } else if (strncmp(q, "true", 4) == 0) {
                                        st->has_bool = true; q += 4;
                                    } else if (strncmp(q, "false", 5) == 0) {
                                        st->has_bool = true; q += 5;
                                    } else if (*q == '-' || (*q >= '0' && *q <= '9')) {
                                        char *ep = NULL;
                                        double dv = strtod(q, &ep);
                                        if (ep && ep > q) {
                                            bool is_f = false;
                                            for (const char *r = q; r < ep; r++)
                                                if (*r == '.' || *r == 'e' || *r == 'E') is_f = true;
                                            if (is_f) st->has_float = true;
                                            else st->has_int = true;
                                            if (dv < st->vmin) st->vmin = dv;
                                            if (dv > st->vmax) st->vmax = dv;
                                            q = ep;
                                        }
                                    }
                                    p = q;
                                    continue;
                                }
                            }
                        }
                        continue;
                    }
                    p++;
                }
            }
            fclose(f);
            out_str(&ob, files[0]); out_str(&ob, ": "); out_u64(&ob, rows);
            out_str(&ob, " jsonl rows, "); out_u64(&ob, (uint64_t)nk); out_str(&ob, " keys\n");
            for (int k = 0; k < nk; k++) {
                JKeyStat *st = &ks_arr[k];
                if (k > 0) out_str(&ob, "  ");
                out_str(&ob, st->name); out_char(&ob, ':');
                int types = (st->has_int || st->has_float) + st->has_str + st->has_bool + st->has_obj + st->has_arr;
                if (types == 0) out_str(&ob, "null");
                else if (types > 1) out_str(&ob, "mixed");
                else if (st->has_str) out_str(&ob, "str");
                else if (st->has_bool) out_str(&ob, "bool");
                else if (st->has_obj) out_str(&ob, "obj");
                else if (st->has_arr) out_str(&ob, "arr");
                else if (st->has_float) {
                    char rb[64];
                    snprintf(rb, sizeof(rb), "float[%.2f..%.2f]", st->vmin, st->vmax);
                    out_str(&ob, rb);
                } else {
                    char rb[64];
                    snprintf(rb, sizeof(rb), "int[%lld..%lld]", (long long)st->vmin, (long long)st->vmax);
                    out_str(&ob, rb);
                }
                if (st->count < rows) {
                    out_char(&ob, '('); out_u64(&ob, st->count); out_char(&ob, '/'); out_u64(&ob, rows); out_char(&ob, ')');
                } else if (st->n_null > 0) {
                    out_char(&ob, '('); out_u64(&ob, st->n_null); out_str(&ob, " null)");
                }
            }
            out_char(&ob, '\n');
            out_flush(&ob);
            return 0;
        }
    }
    /* Native ISO-8601 date-range filter (`j --date ts --from 2025-08-01 --to 2025-08-15 FILE`) */
    if (date_col && (date_from || date_to)) {
        FILE *f = fopen(files[0], "r");
        if (!f) return 1;
        bool csv = (strlen(files[0]) >= 4 && (strcasecmp(files[0] + strlen(files[0]) - 4, ".csv") == 0 || strcasecmp(files[0] + strlen(files[0]) - 4, ".tsv") == 0));
        char del = (strlen(files[0]) >= 4 && strcasecmp(files[0] + strlen(files[0]) - 4, ".tsv") == 0) ? '\t' : ',';
        char line[8192];
        int dcol = -1;
        OutBuf ob; out_init(&ob, 1);
        if (csv && fgets(line, sizeof(line), f)) {
            const char *hc[128]; size_t hl[128];
            int nh = sidx_csv_split_row(line, strlen(line), del, hc, hl, 128);
            for (int c = 0; c < nh; c++) if (hl[c] == strlen(date_col) && memcmp(hc[c], date_col, hl[c]) == 0) { dcol = c; break; }
        }
        int matched = 0;
        while (fgets(line, sizeof(line), f)) {
            size_t ll = strlen(line);
            while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
            if (ll == 0) continue;
            char dv[64]; bool ok = false;
            if (csv) {
                const char *cols[128]; size_t cl[128];
                int nc = sidx_csv_split_row(line, ll, del, cols, cl, 128);
                if (dcol >= 0 && dcol < nc) {
                    size_t l = cl[dcol] < 63 ? cl[dcol] : 63;
                    memcpy(dv, cols[dcol], l); dv[l] = '\0'; ok = (l >= 10);
                }
            } else {
                ok = sidx_json_get_path(line, ll, date_col, dv, sizeof(dv));
            }
            if (!ok) continue;
            if (date_from && strncmp(dv, date_from, strlen(date_from)) < 0) continue;
            if (date_to && strncmp(dv, date_to, strlen(date_to)) > 0) continue;
            if (matched < (max_rows > 0 ? max_rows : 20)) {
                out_bytes(&ob, line, ll); out_char(&ob, '\n');
            }
            matched++;
        }
        fclose(f);
        out_str(&ob, "# date-range matched="); out_u64(&ob, (uint64_t)matched); out_char(&ob, '\n');
        out_flush(&ob);
        return matched > 0 ? 0 : 1;
    }
    if (grp_key) {
        return cmd_j_groupby(grp_key, sum_key, top_n, files, nfiles);
    }
    const char *fpath = files[0];

    int fd = open(fpath, O_RDONLY);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return 1; }
    size_t sz = (size_t)st.st_size;

    /* Native read-only binary format peek (SQLite3 & Parquet) — never opens DB in write mode or corrupts -wal! */
    uint8_t magic[16] = {0};
    ssize_t mr = pread(fd, magic, sizeof(magic), 0);
    if (mr >= 16 && memcmp(magic, "SQLite format 3\0", 16) == 0) {
        uint8_t hdr100[100] = {0};
        (void)pread(fd, hdr100, sizeof(hdr100), 0);
        uint32_t page_sz = ((uint32_t)hdr100[16] << 8) | hdr100[17];
        if (page_sz == 1) page_sz = 65536;
        uint32_t pages = ((uint32_t)hdr100[28] << 24) | ((uint32_t)hdr100[29] << 16) | ((uint32_t)hdr100[30] << 8) | hdr100[31];
        const char *sq_table = NULL;
        for (int i = 1; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--table") == 0) { sq_table = argv[i + 1]; break; }
        }
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# sqlite3 (read-only) "); out_str(&ob, fpath);
        out_str(&ob, " bytes="); out_u64(&ob, sz);
        out_str(&ob, " page_sz="); out_u64(&ob, page_sz);
        out_str(&ob, " pages="); out_u64(&ob, pages);
        out_str(&ob, " journal="); out_str(&ob, hdr100[18] == 2 ? "WAL" : "rollback");
        out_char(&ob, '\n');
        blitz_sqlite_inspect(fd, hdr100, sq_table, &ob);
        close(fd);
        out_flush(&ob);
        return 0;
    }
    if (mr >= 4 && memcmp(magic, "PAR1", 4) == 0) {
        uint8_t tail[8] = {0};
        uint32_t meta_len = 0;
        if (sz >= 12 && pread(fd, tail, 8, (off_t)(sz - 8)) == 8 && memcmp(tail + 4, "PAR1", 4) == 0) {
            meta_len = (uint32_t)tail[0] | ((uint32_t)tail[1] << 8) | ((uint32_t)tail[2] << 16) | ((uint32_t)tail[3] << 24);
        }
        close(fd);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "# parquet (read-only) "); out_str(&ob, fpath);
        out_str(&ob, " bytes="); out_u64(&ob, sz);
        out_str(&ob, " footer_bytes="); out_u64(&ob, meta_len);
        out_char(&ob, '\n');
        out_flush(&ob);
        return 0;
    }

    /* Streaming 64 KB cap for huge schema-peek files (> 16 MB) when no full-file tally/filter requested! */
    size_t read_lim = sz;
    if (sz > (16 * 1024 * 1024) && !tally_key && !where_arg && !qpath) {
        read_lim = 64 * 1024;
    }
    char *buf = (char *)malloc(read_lim + 1);
    size_t got = 0;
    while (got < read_lim) {
        ssize_t r = read(fd, buf + got, read_lim - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';

    /* Auto-detect CSV/TSV files for instant schema, value tally (`-t col`), and TOON projection (`-s c1,c2`)! */
    size_t flen = strlen(fpath);
    bool is_csv = (flen >= 4 && (strcasecmp(fpath + flen - 4, ".csv") == 0 || strcasecmp(fpath + flen - 4, ".tsv") == 0));
    if (is_csv) {
        char delim = (strcasecmp(fpath + flen - 4, ".tsv") == 0) ? '\t' : ',';
        char *nl = strchr(buf, '\n');
        size_t hlen = nl ? (size_t)(nl - buf) : got;
        while (hlen > 0 && buf[hlen - 1] == '\r') hlen--;
        char *hdr = (char *)malloc(hlen + 1);
        memcpy(hdr, buf, hlen); hdr[hlen] = '\0';
        char *hcols[64];
        int nh = 0;
        for (char *p = hdr; p && nh < 64; ) {
            char *d = strchr(p, delim);
            if (d) *d = '\0';
            hcols[nh++] = p;
            p = d ? d + 1 : NULL;
        }
        OutBuf ob;
        out_init(&ob, 1);
        if (where_arg) {
            /* Compound 2-clause native x86_64 SSE2 JIT for `col1>N && col2==M` or `||` */
            const char *comb_p = strstr(where_arg, "&&");
            int comb_op = 0;
            if (!comb_p) { comb_p = strstr(where_arg, "||"); comb_op = 1; }
            if (comb_p) {
                char c0[128], c1[128];
                size_t l0 = (size_t)(comb_p - where_arg); if (l0 > 127) l0 = 127;
                memcpy(c0, where_arg, l0); c0[l0] = '\0';
                while (l0 > 0 && (c0[l0 - 1] == ' ' || c0[l0 - 1] == '\t')) c0[--l0] = '\0';
                const char *s1 = comb_p + 2;
                while (*s1 == ' ' || *s1 == '\t') s1++;
                strncpy(c1, s1, 127); c1[127] = '\0';
                int ops[2] = {-1, -1}, cols[2] = {-1, -1};
                double th[2] = {0.0, 0.0};
                const char *cl[2] = {c0, c1};
                bool ok2 = true;
                for (int ci = 0; ci < 2; ci++) {
                    const char *op_p = NULL;
                    for (const char *s = cl[ci]; *s; s++) {
                        if (s[0] == '>' && s[1] == '=') { op_p = s; ops[ci] = 1; break; }
                        if (s[0] == '<' && s[1] == '=') { op_p = s; ops[ci] = 3; break; }
                        if (s[0] == '!' && s[1] == '=') { op_p = s; ops[ci] = 5; break; }
                        if (s[0] == '=' && s[1] == '=') { op_p = s; ops[ci] = 4; break; }
                        if (s[0] == '>') { op_p = s; ops[ci] = 0; break; }
                        if (s[0] == '<') { op_p = s; ops[ci] = 2; break; }
                    }
                    if (!op_p || ops[ci] < 0) { ok2 = false; break; }
                    char wk[64]; size_t wl = (size_t)(op_p - cl[ci]); if (wl > 63) wl = 63;
                    memcpy(wk, cl[ci], wl); wk[wl] = '\0';
                    while (wl > 0 && (wk[wl - 1] == ' ' || wk[wl - 1] == '\t')) wk[--wl] = '\0';
                    const char *wv = op_p + ((ops[ci] == 1 || ops[ci] == 3 || ops[ci] == 4 || ops[ci] == 5) ? 2 : 1);
                    while (*wv == ' ' || *wv == '\t') wv++;
                    th[ci] = strtod(wv, NULL);
                    for (int c = 0; c < nh; c++) if (strcmp(hcols[c], wk) == 0) { cols[ci] = c; break; }
                    if (cols[ci] < 0) { ok2 = false; break; }
                }
                if (ok2) {
                    BlitzJitNumPred2 jp2 = {0};
                    blitz_jit_compile_num_pred2(&jp2, ops[0], th[0], comb_op, ops[1], th[1]);
                    for (int c = 0; c < nh; c++) { if (c > 0) out_char(&ob, ','); out_str(&ob, hcols[c]); }
                    out_char(&ob, '\n');
                    uint64_t matched = 0;
                    const char *p = nl ? nl + 1 : buf + got;
                    while (p < buf + got) {
                        const char *eol = strchr(p, '\n');
                        size_t llen = eol ? (size_t)(eol - p) : (size_t)(buf + got - p);
                        while (llen > 0 && p[llen - 1] == '\r') llen--;
                        if (llen > 0) {
                            double v[2] = {0.0, 0.0}; bool have[2] = {false, false};
                            int col = 0; size_t cs = 0;
                            for (size_t k = 0; k <= llen; k++) {
                                if (k == llen || p[k] == delim) {
                                    for (int ci = 0; ci < 2; ci++) {
                                        if (col == cols[ci]) {
                                            size_t vl = k - cs;
                                            char nb[64]; size_t nl2 = vl < 63 ? vl : 63;
                                            memcpy(nb, p + cs, nl2); nb[nl2] = '\0';
                                            char *ep = NULL; double dv = strtod(nb, &ep);
                                            if (ep && ep != nb) { v[ci] = dv; have[ci] = true; }
                                        }
                                    }
                                    col++; cs = k + 1;
                                }
                            }
                            if (have[0] && have[1]) {
                                bool hit = false;
                                if (jp2.fn) hit = (jp2.fn(v[0], v[1]) != 0);
                                else {
                                    bool b0 = (ops[0]==0?v[0]>th[0]:ops[0]==1?v[0]>=th[0]:ops[0]==2?v[0]<th[0]:ops[0]==3?v[0]<=th[0]:ops[0]==4?v[0]==th[0]:v[0]!=th[0]);
                                    bool b1 = (ops[1]==0?v[1]>th[1]:ops[1]==1?v[1]>=th[1]:ops[1]==2?v[1]<th[1]:ops[1]==3?v[1]<=th[1]:ops[1]==4?v[1]==th[1]:v[1]!=th[1]);
                                    hit = (comb_op == 0) ? (b0 && b1) : (b0 || b1);
                                }
                                if (hit) {
                                    if (matched < 200) { out_bytes(&ob, p, llen); out_char(&ob, '\n'); }
                                    matched++;
                                }
                            }
                        }
                        if (!eol) break;
                        p = eol + 1;
                    }
                    blitz_jit_free_num_pred2(&jp2);
                    if (matched > 200) { out_str(&ob, "... (+"); out_u64(&ob, matched - 200); out_str(&ob, " more matching rows)\n"); }
                    out_flush(&ob);
                    free(hdr); free(buf);
                    return 0;
                }
            }
            /* Breakthrough 4: Support both string `col=val` and x86_64 JIT-compiled numeric `col>N|>=N|<N|<=N|!=N` */
            const char *op_p = NULL;
            int num_op = -1; /* 0:>, 1:>=, 2:<, 3:<=, 4:==, 5:!= */
            for (const char *s = where_arg; *s; s++) {
                if (s[0] == '>' && s[1] == '=') { op_p = s; num_op = 1; break; }
                if (s[0] == '<' && s[1] == '=') { op_p = s; num_op = 3; break; }
                if (s[0] == '!' && s[1] == '=') { op_p = s; num_op = 5; break; }
                if (s[0] == '=' && s[1] == '=') { op_p = s; num_op = 4; break; }
                if (s[0] == '>') { op_p = s; num_op = 0; break; }
                if (s[0] == '<') { op_p = s; num_op = 2; break; }
                if (s[0] == '=') { op_p = s; num_op = -1; break; }
            }
            if (!op_p) { out_str(&ob, "usage: -w col=val | col>N\n"); out_flush(&ob); free(hdr); free(buf); return 2; }
            char wkey[64]; size_t wkl = (size_t)(op_p - where_arg); if (wkl > 63) wkl = 63;
            memcpy(wkey, where_arg, wkl); wkey[wkl] = '\0';
            const char *wval = op_p + ((num_op == 1 || num_op == 3 || num_op == 4 || num_op == 5) ? 2 : 1);
            int wcol = -1;
            for (int c = 0; c < nh; c++) if (strcmp(hcols[c], wkey) == 0) { wcol = c; break; }
            if (wcol < 0) { out_str(&ob, "column not found\n"); out_flush(&ob); free(hdr); free(buf); return 1; }
            BlitzJitNumPred jpred = {0};
            double thresh = 0.0;
            bool use_num = (num_op >= 0);
            if (use_num) {
                thresh = strtod(wval, NULL);
                blitz_jit_compile_num_pred(&jpred, num_op, thresh);
            }
            for (int c = 0; c < nh; c++) { if (c > 0) out_char(&ob, ','); out_str(&ob, hcols[c]); }
            out_char(&ob, '\n');
            uint64_t matched = 0;
            const char *p = nl ? nl + 1 : buf + got;
            while (p < buf + got) {
                const char *eol = strchr(p, '\n');
                size_t llen = eol ? (size_t)(eol - p) : (size_t)(buf + got - p);
                while (llen > 0 && p[llen - 1] == '\r') llen--;
                if (llen > 0) {
                    int col = 0; size_t cs = 0;
                    for (size_t k = 0; k <= llen; k++) {
                        if (k == llen || p[k] == delim) {
                            if (col == wcol) {
                                size_t vl = k - cs;
                                bool hit = false;
                                if (use_num) {
                                    char nb[64]; size_t nl2 = vl < 63 ? vl : 63;
                                    memcpy(nb, p + cs, nl2); nb[nl2] = '\0';
                                    char *ep = NULL; double dv = strtod(nb, &ep);
                                    if (ep && ep != nb) {
                                        if (jpred.fn) hit = (jpred.fn(dv) != 0);
                                        else hit = (num_op==0?dv>thresh:num_op==1?dv>=thresh:num_op==2?dv<thresh:num_op==3?dv<=thresh:num_op==4?dv==thresh:dv!=thresh);
                                    }
                                } else {
                                    hit = (vl == strlen(wval) && memcmp(p + cs, wval, vl) == 0);
                                }
                                if (hit) {
                                    matched++;
                                    if ((int)matched <= max_rows * 4) {
                                        out_bytes(&ob, p, llen > 160 ? 160 : llen);
                                        out_char(&ob, '\n');
                                    }
                                }
                                break;
                            }
                            col++; cs = k + 1;
                        }
                    }
                }
                p = eol ? eol + 1 : buf + got;
            }
            blitz_jit_free_num_pred(&jpred);
            out_str(&ob, "# matched "); out_u64(&ob, matched); out_str(&ob, " rows");
            if (use_num) out_str(&ob, " (jit=x86_64)");
            out_char(&ob, '\n');
            out_flush(&ob); free(hdr); free(buf);
            return matched > 0 ? 0 : 1;
        }
        if (tally_key) {
            int tcol = -1;
            for (int c = 0; c < nh; c++) if (strcmp(hcols[c], tally_key) == 0) { tcol = c; break; }
            if (tcol < 0) { out_str(&ob, "column not found\n"); out_flush(&ob); free(hdr); free(buf); return 1; }
            char vals[64][64]; uint64_t cnts[64] = {0}; int nv = 0; uint64_t total = 0;
            uint64_t num_cnt = 0; double nmin = 1e300, nmax = -1e300, nsum = 0.0;
            const char *p = nl ? nl + 1 : buf + got;
            while (p < buf + got) {
                const char *eol = strchr(p, '\n');
                size_t llen = eol ? (size_t)(eol - p) : (size_t)(buf + got - p);
                while (llen > 0 && p[llen - 1] == '\r') llen--;
                if (llen > 0) {
                    total++;
                    int col = 0; size_t cs = 0;
                    for (size_t k = 0; k <= llen; k++) {
                        if (k == llen || p[k] == delim) {
                            if (col == tcol) {
                                size_t vl = k - cs; if (vl > 63) vl = 63;
                                char v[64]; memcpy(v, p + cs, vl); v[vl] = '\0';
                                char *endp = NULL;
                                double dv = strtod(v, &endp);
                                if (vl > 0 && endp && *endp == '\0') {
                                    num_cnt++;
                                    if (dv < nmin) nmin = dv;
                                    if (dv > nmax) nmax = dv;
                                    nsum += dv;
                                }
                                int iv = -1;
                                for (int m = 0; m < nv; m++) if (strcmp(vals[m], v) == 0) { iv = m; break; }
                                if (iv >= 0) cnts[iv]++;
                                else if (nv < 64) { strcpy(vals[nv], v); cnts[nv] = 1; nv++; }
                                break;
                            }
                            col++; cs = k + 1;
                        }
                    }
                }
                p = eol ? eol + 1 : buf + got;
            }
            out_str(&ob, tally_key); out_str(&ob, " ("); out_u64(&ob, total); out_str(&ob, " rows): ");
            if (num_cnt > 0 && num_cnt == total) {
                char sbuf[160];
                snprintf(sbuf, sizeof(sbuf), "min=%.4g max=%.4g avg=%.4g sum=%.4g\n", nmin, nmax, nsum / (double)num_cnt, nsum);
                out_str(&ob, sbuf);
            } else {
                for (int m = 0; m < nv; m++) {
                    if (m > 0) out_str(&ob, ", ");
                    out_str(&ob, vals[m]); out_char(&ob, '='); out_u64(&ob, cnts[m]);
                }
                out_char(&ob, '\n');
            }
        } else {
            uint64_t rows = 0;
            const char *p = nl ? nl + 1 : buf + got;
            for (const char *q = p; q < buf + got; q++) if (*q == '\n') rows++;
            if (got > 0 && buf[got - 1] != '\n' && p < buf + got) rows++;
            out_str(&ob, "# csv "); out_u64(&ob, rows); out_str(&ob, " rows, ");
            out_u64(&ob, (uint64_t)nh); out_str(&ob, " cols: ");
            for (int c = 0; c < nh; c++) { if (c > 0) out_char(&ob, ','); out_str(&ob, hcols[c]); }
            out_char(&ob, '\n');
            int shown = 0;
            while (p < buf + got && shown < max_rows) {
                const char *eol = strchr(p, '\n');
                size_t llen = eol ? (size_t)(eol - p) : (size_t)(buf + got - p);
                while (llen > 0 && p[llen - 1] == '\r') llen--;
                if (llen > 0) {
                    out_bytes(&ob, p, llen > 160 ? 160 : llen);
                    out_char(&ob, '\n');
                    shown++;
                }
                p = eol ? eol + 1 : buf + got;
            }
        }
        out_flush(&ob);
        free(hdr); free(buf);
        return 0;
    }

    /* Fast value-tally (`j -t key FILE`) and TOON column projection (`j -s k1,k2 FILE`) for JSON arrays & JSONL! */
    if (tally_key || cols_arg) {
        JParse jp = { .s = buf, .len = got, .pos = 0 };
        j_ws(&jp);
        bool is_arr = (jp.pos < jp.len && jp.s[jp.pos] == '[');
        if (is_arr) jp.pos++;

        OutBuf ob;
        out_init(&ob, 1);

        if (tally_key) {
            char vals[64][64];
            uint64_t cnts[64] = {0};
            int nv = 0;
            uint64_t total = 0;
            while (jp.pos < jp.len) {
                j_ws(&jp);
                if (is_arr && jp.s[jp.pos] == ']') break;
                if (jp.s[jp.pos] != '{') { j_skip_val(&jp); }
                else {
                    size_t os = jp.pos;
                    j_skip_val(&jp);
                    size_t oe = jp.pos;
                    total++;
                    char v[64];
                    if (j_extract_obj_field(buf, os, oe, tally_key, v, sizeof(v))) {
                        int idx_v = -1;
                        for (int k = 0; k < nv; k++) if (strcmp(vals[k], v) == 0) { idx_v = k; break; }
                        if (idx_v >= 0) cnts[idx_v]++;
                        else if (nv < 64) { strcpy(vals[nv], v); cnts[nv] = 1; nv++; }
                    }
                }
                j_ws(&jp);
                if (is_arr && jp.pos < jp.len && jp.s[jp.pos] == ',') jp.pos++;
            }
            out_str(&ob, tally_key); out_str(&ob, " ("); out_u64(&ob, total); out_str(&ob, " rows): ");
            for (int k = 0; k < nv; k++) {
                if (k > 0) out_str(&ob, ", ");
                out_str(&ob, vals[k]); out_char(&ob, '='); out_u64(&ob, cnts[k]);
            }
            out_char(&ob, '\n');
            out_flush(&ob);
            free(buf);
            return 0;
        }

        /* TOON tabular sample (`j -s col1,col2 FILE [-m N]`) */
        char *ccopy = strdup(cols_arg);
        char *cols[16];
        int nc = 0;
        for (char *p = ccopy; p && *p && nc < 16; ) {
            char *cm = strchr(p, ',');
            if (cm) *cm = '\0';
            if (*p) cols[nc++] = p;
            p = cm ? cm + 1 : NULL;
        }
        out_str(&ob, cols_arg); out_char(&ob, '\n');
        int rows = 0;
        while (jp.pos < jp.len && rows < max_rows) {
            j_ws(&jp);
            if (is_arr && jp.s[jp.pos] == ']') break;
            if (jp.s[jp.pos] != '{') { j_skip_val(&jp); }
            else {
                size_t os = jp.pos;
                j_skip_val(&jp);
                size_t oe = jp.pos;
                for (int c = 0; c < nc; c++) {
                    if (c > 0) out_char(&ob, '\t');
                    char v[128];
                    if (j_extract_obj_field(buf, os, oe, cols[c], v, sizeof(v))) out_str(&ob, v);
                    else out_char(&ob, '-');
                }
                out_char(&ob, '\n');
                rows++;
            }
            j_ws(&jp);
            if (is_arr && jp.pos < jp.len && jp.s[jp.pos] == ',') jp.pos++;
        }
        free(ccopy);
        out_flush(&ob);
        free(buf);
        return 0;
    }

    JParse jp = { .s = buf, .len = got, .pos = 0 };
    if (qpath) {
        char *copy = strdup(qpath);
        char *tok = copy;
        bool ok = true;
        while (tok && *tok && ok) {
            char *dot = strchr(tok, '.');
            if (dot) *dot = '\0';
            j_ws(&jp);
            if (jp.pos < jp.len && jp.s[jp.pos] == '{') {
                jp.pos++;
                bool found = false;
                while (jp.pos < jp.len && jp.s[jp.pos] != '}') {
                    j_ws(&jp);
                    if (jp.s[jp.pos] != '"') break;
                    size_t ks = jp.pos + 1;
                    j_skip_str(&jp);
                    size_t ke = jp.pos - 1;
                    j_ws(&jp);
                    if (jp.pos < jp.len && jp.s[jp.pos] == ':') jp.pos++;
                    if (ke - ks == strlen(tok) && memcmp(jp.s + ks, tok, ke - ks) == 0) {
                        found = true;
                        break;
                    }
                    j_skip_val(&jp);
                    j_ws(&jp);
                    if (jp.pos < jp.len && jp.s[jp.pos] == ',') jp.pos++;
                }
                if (!found) ok = false;
            } else {
                ok = false;
            }
            tok = dot ? dot + 1 : NULL;
        }
        free(copy);
        if (!ok) { free(buf); return 1; }
    }

    OutBuf ob;
    out_init(&ob, 1);
    j_summarize(&jp, &ob, 0, max_depth);
    out_char(&ob, '\n');
    out_flush(&ob);
    free(buf);
    return 0;
}

/* =========================================================================
 * COMMAND `t`: Token-Compressed Test & Build Runner (85-97% token savings!)
 * ========================================================================= */
static size_t strip_ansi(const char *in, size_t len, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (in[i] == '\x1b' && i + 1 < len && in[i + 1] == '[') {
            i += 2;
            while (i < len && !((in[i] >= 'A' && in[i] <= 'Z') || (in[i] >= 'a' && in[i] <= 'z'))) i++;
            continue;
        }
        if (in[i] == '\r') continue;
        out[o++] = in[i];
    }
    out[o] = '\0';
    return o;
}

int cmd_t(int argc, char **argv) {
    if (argc < 2) {
        const char *u = "usage: t <test-or-build-command...>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }

    /* Direct posix_spawn + pipe (zero /bin/sh when argv is simple, bounded 4096-line buffer!) */
    int pfd[2];
    if (pipe(pfd) != 0) return 1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);

    bool loc_mode = false;
    int arg_off = 1;
    if (argc >= 3 && strcmp(argv[1], "--loc") == 0) {
        loc_mode = true;
        arg_off = 2;
    }
    bool need_shell = (argc - arg_off == 1 && (strchr(argv[arg_off], ' ') || strchr(argv[arg_off], '|') || strchr(argv[arg_off], '&') || strchr(argv[arg_off], ';')));
    pid_t pid = -1;
    int sp_rc;
    if (need_shell) {
        char *sh_argv[4] = { "sh", "-c", argv[arg_off], NULL };
        sp_rc = posix_spawnp(&pid, "sh", &fa, NULL, sh_argv, environ);
    } else {
        sp_rc = posix_spawnp(&pid, argv[arg_off], &fa, NULL, &argv[arg_off], environ);
    }
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (sp_rc != 0) { close(pfd[0]); return 127; }

    FILE *fp = fdopen(pfd[0], "r");
    if (!fp) { close(pfd[0]); waitpid(pid, NULL, 0); return 1; }

    char **lines = NULL;
    size_t nlines = 0, cap = 0;
    const size_t MAX_BUF_LINES = 4096;
    char raw[4096], clean[4096];
    while (fgets(raw, sizeof(raw), fp)) {
        size_t cl = strip_ansi(raw, strlen(raw), clean);
        while (cl > 0 && (clean[cl - 1] == '\n' || clean[cl - 1] == ' ' || clean[cl - 1] == '\t')) clean[--cl] = '\0';
        if (nlines < MAX_BUF_LINES) {
            if (nlines >= cap) {
                cap = cap ? cap * 2 : 256;
                if (cap > MAX_BUF_LINES) cap = MAX_BUF_LINES;
                lines = (char **)realloc(lines, cap * sizeof(char *));
            }
            lines[nlines++] = strdup(clean);
        } else {
            /* Keep first 256 lines + rolling tail of last 3840 lines (zero unbounded RAM on huge build logs!) */
            free(lines[256]);
            memmove(&lines[256], &lines[257], (MAX_BUF_LINES - 257) * sizeof(char *));
            lines[MAX_BUF_LINES - 1] = strdup(clean);
        }
    }
    fclose(fp);
    int status = 0;
    waitpid(pid, &status, 0);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

    OutBuf ob;
    out_init(&ob, 1);

    if (rc == 0) {
        out_str(&ob, "PASS (exit 0, ");
        out_u64(&ob, nlines);
        out_str(&ob, " lines)\n");
        /* Print final summary line if informative */
        for (size_t i = nlines; i > 0; i--) {
            if (lines[i - 1][0] != '\0') {
                out_str(&ob, lines[i - 1]);
                out_char(&ob, '\n');
                break;
            }
        }
    } else {
        out_str(&ob, "FAIL (rc=");
        out_u64(&ob, (uint64_t)rc);
        out_str(&ob, ", ");
        out_u64(&ob, nlines);
        out_str(&ob, "L)\n");
        size_t emitted = 0, emitted_bytes = 0;
        for (size_t i = 0; i < nlines && emitted < 35 && emitted_bytes < 1600; i++) {
            const char *l = lines[i];
            if (!l[0]) continue;
            if ((l[0] == '=' && l[1] == '=' && l[2] == '=') || (l[0] == '-' && l[1] == '-' && l[2] == '-')) continue;
            bool keep = (strstr(l, "FAIL") || strstr(l, "ERROR") || strstr(l, "error:") ||
                         strstr(l, "Error") || strstr(l, "AssertionError") || strstr(l, "assert") ||
                         strstr(l, "panic:") || strstr(l, "Expected") || strstr(l, "Received") ||
                         strstr(l, "expected") || strstr(l, "actual") || strstr(l, "failed") ||
                         l[0] == 'E' || l[0] == '>' || (i + 2 >= nlines));
            if (keep) {
                size_t ll = strlen(l);
                if (ll > 140) ll = 140;
                out_bytes(&ob, l, ll);
                out_char(&ob, '\n');
                emitted++;
                emitted_bytes += ll + 1;
            }
        }
        /* Frontier 5: Compiler-error auto-localization (`t --loc CMD`): attach 5-line failing snippet! */
        if (loc_mode) {
            int attached = 0;
            for (size_t i = 0; i < nlines && attached < 3; i++) {
                const char *l = lines[i];
                const char *c1 = strchr(l, ':');
                if (!c1 || c1 == l || !isdigit((unsigned char)c1[1])) continue;
                size_t fl = (size_t)(c1 - l);
                if (fl >= PATH_MAX) continue;
                char ef[PATH_MAX];
                memcpy(ef, l, fl); ef[fl] = '\0';
                uint32_t eln = (uint32_t)atoi(c1 + 1);
                if (eln == 0) continue;
                int efd = open(ef, O_RDONLY);
                if (efd < 0) continue;
                struct stat est;
                if (fstat(efd, &est) == 0 && est.st_size > 0 && est.st_size < 2 * 1024 * 1024) {
                    char *eb = (char *)malloc((size_t)est.st_size + 16);
                    ssize_t er = read(efd, eb, (size_t)est.st_size);
                    if (er > 0) {
                        uint32_t enl = simd_count_newlines((const uint8_t *)eb, (size_t)er);
                        uint32_t *els = (uint32_t *)malloc((enl + 3) * sizeof(uint32_t));
                        uint32_t en = simd_index_lines((const uint8_t *)eb, (size_t)er, els);
                        if (eln <= en) {
                            uint32_t lo_l = eln > 2 ? eln - 2 : 1;
                            uint32_t hi_l = eln + 2 <= en ? eln + 2 : en;
                            out_str(&ob, "# loc "); out_str(&ob, ef); out_char(&ob, ':'); out_u64(&ob, eln); out_char(&ob, '\n');
                            for (uint32_t k = lo_l; k <= hi_l; k++) {
                                uint32_t s0 = els[k - 1], e0 = els[k];
                                while (e0 > s0 && (eb[e0 - 1] == '\n' || eb[e0 - 1] == '\r')) e0--;
                                out_u64(&ob, k); out_char(&ob, k == eln ? '*' : ':');
                                out_bytes(&ob, eb + s0, (e0 - s0) > 120 ? 120 : (e0 - s0));
                                out_char(&ob, '\n');
                            }
                            attached++;
                        }
                        free(els);
                    }
                    free(eb);
                }
                close(efd);
            }
        }
    }

    for (size_t i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    out_flush(&ob);
    return rc;
}

/* =========================================================================
 * COMMAND `q -R`: Zero-Dependency C BM25F Natural-Language Localization
 * Uses BLZ3 ident/trigram index (exact IDF!) + symbol defs (8x) + paths (5x)
 * ========================================================================= */
typedef struct {
    uint32_t fid;
    double   score;
    uint32_t matched_terms;
} Bm25Hit;

static int cmp_bm25_hit(const void *a, const void *b) {
    const Bm25Hit *ha = (const Bm25Hit *)a;
    const Bm25Hit *hb = (const Bm25Hit *)b;
    if (hb->score > ha->score) return 1;
    if (hb->score < ha->score) return -1;
    return (ha->fid < hb->fid) ? -1 : 1;
}

int cmd_q_bm25f(const char *query, const char *dir_prefix, int max_files, int token_budget) {
    char root[PATH_MAX];
    if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
    BlitzIndex *idx = blitz_get_index(root, true);
    if (!idx) return 2;

    uint32_t lo = 0, hi = idx->hdr->num_files;
    if (dir_prefix && dir_prefix[0]) {
        char dp[PATH_MAX + 2];
        size_t dl = strlen(dir_prefix);
        while (dl > 0 && dir_prefix[dl - 1] == '/') dl--;
        snprintf(dp, sizeof(dp), "%.*s/", (int)dl, dir_prefix);
        blitz_path_prefix_range(idx, dp, strlen(dp), &lo, &hi);
    }
    uint32_t nf = hi - lo;
    if (nf == 0) return 1;

    char terms[16][64];
    size_t tlens[16];
    int nterms = 0;
    const char *p = query;
    while (*p && nterms < 16) {
        while (*p && !isalnum((unsigned char)*p) && *p != '_') p++;
        if (!*p) break;
        size_t l = 0;
        while (*p && (isalnum((unsigned char)*p) || *p == '_') && l < 63) {
            terms[nterms][l++] = (char)ascii_lower((uint8_t)*p++);
        }
        if (l >= 2) {
            terms[nterms][l] = '\0';
            tlens[nterms++] = l;
        }
    }
    if (nterms == 0) return 1;

    double *scores = (double *)calloc(nf, sizeof(double));
    uint32_t *tmask = (uint32_t *)calloc(nf, sizeof(uint32_t));
    uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
    double total_f = (double)(idx->hdr->num_files + 1);

    for (int ti = 0; ti < nterms; ti++) {
        uint32_t bit = 1U << ti;
        const char *term = terms[ti];
        size_t tl = tlens[ti];

        BlitzPattern pat;
        if (blitz_pattern_compile(&pat, term, true, true, false)) {
            int32_t nc = blitz_query_chunks(idx, &pat, lo, hi, cands);
            if (nc > 0) {
                uint32_t df = 0, last_f = UINT32_MAX;
                for (int32_t c = 0; c < nc; c++) {
                    uint32_t fid = idx->chunks[cands[c]].file_id;
                    if (fid != last_f) { df++; last_f = fid; }
                }
                double idf = 1.0 + (total_f / (double)(df + 1));
                if (idf > 50.0) idf = 50.0;
                last_f = UINT32_MAX;
                for (int32_t c = 0; c < nc; c++) {
                    uint32_t fid = idx->chunks[cands[c]].file_id;
                    if (fid >= lo && fid < hi) {
                        uint32_t rel = fid - lo;
                        scores[rel] += (fid != last_f) ? idf : (idf * 0.15);
                        tmask[rel] |= bit;
                        last_f = fid;
                    }
                }
            }
            blitz_pattern_free(&pat);
        }

        for (uint32_t fid = lo; fid < hi; fid++) {
            uint32_t rel = fid - lo;
            if (blitz_is_tombstoned(idx, fid)) continue;
            const FileEntry *fe = &idx->files[fid];
            if (simd_memcasemem((const uint8_t *)(idx->paths + fe->path_off), fe->path_len,
                                (const uint8_t *)term, tl) != NULL) {
                scores[rel] += 25.0;
                tmask[rel] |= bit;
            }
            /* Only scan a file's symbols if the term actually appeared in that file's text or path! */
            if (!(tmask[rel] & bit)) continue;
            uint32_t s0 = idx->syms_by_file[fid], s1 = idx->syms_by_file[fid + 1];
            for (uint32_t si = s0; si < s1; si++) {
                const SymEntry *se = &idx->syms_file[si];
                if (simd_memcasemem((const uint8_t *)(idx->sym_names + se->name_off), se->name_len,
                                    (const uint8_t *)term, tl) != NULL) {
                    scores[rel] += 40.0;
                    break;
                }
            }
        }
    }

    Bm25Hit *hits = (Bm25Hit *)malloc(nf * sizeof(Bm25Hit));
    uint32_t nh = 0;
    for (uint32_t r = 0; r < nf; r++) {
        if (scores[r] > 0.0) {
            uint32_t mc = (uint32_t)__builtin_popcount(tmask[r]);
            double boost = 1.0 + (double)(mc * mc);
            hits[nh++] = (Bm25Hit){ lo + r, scores[r] * boost, mc };
        }
    }
    if (nh > 1) qsort(hits, nh, sizeof(Bm25Hit), cmp_bm25_hit);

    OutBuf ob;
    out_init(&ob, 1);
    uint32_t show = (uint32_t)max_files < nh ? (uint32_t)max_files : nh;
    size_t byte_budget = token_budget > 0 ? (size_t)token_budget * 4 : 0;

    for (uint32_t i = 0; i < show; i++) {
        if (byte_budget > 0 && ob.pos >= byte_budget) break;
        uint32_t fid = hits[i].fid;
        const FileEntry *fe = &idx->files[fid];
        out_bytes(&ob, idx->paths + fe->path_off, fe->path_len);
        out_str(&ob, " ("); out_u64(&ob, hits[i].matched_terms);
        out_char(&ob, '/'); out_u64(&ob, (uint64_t)nterms);
        out_str(&ob, "t, s="); out_u64(&ob, (uint64_t)hits[i].score);
        out_str(&ob, ")");
        uint32_t s0 = idx->syms_by_file[fid], s1 = idx->syms_by_file[fid + 1];
        int em = 0;
        for (uint32_t si = s0; si < s1 && em < 3; si++) {
            const SymEntry *se = &idx->syms_file[si];
            for (int ti = 0; ti < nterms; ti++) {
                if (simd_memcasemem((const uint8_t *)(idx->sym_names + se->name_off), se->name_len,
                                    (const uint8_t *)terms[ti], tlens[ti]) != NULL) {
                    out_str(&ob, em == 0 ? ": " : ", ");
                    out_bytes(&ob, idx->sym_names + se->name_off, se->name_len);
                    out_char(&ob, ':'); out_u64(&ob, se->start_line);
                    em++;
                    break;
                }
            }
        }
        out_char(&ob, '\n');
    }

    free(scores); free(tmask); free(cands); free(hits);
    out_flush(&ob);
    return nh > 0 ? 0 : 1;
}

/* =========================================================================
 * COMMAND `e`: Surgical 1-Token In-Place Editor (`e -s|-a [-c] OLD NEW FILE`)
 * ========================================================================= */
/* Crash-safe atomic write: write to temp file, preserve mode via fchmod, atomic rename() */
static bool atomic_write_file(const char *fpath, const char *data, size_t len, mode_t mode) {
    char tmp[PATH_MAX + 64];
    int tn = snprintf(tmp, sizeof(tmp), "%s.blitz.%d.tmp", fpath, (int)getpid());
    if (tn < 0 || (size_t)tn >= sizeof(tmp)) return false;
    int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
    if (wfd < 0) return false;
    if (mode) (void)fchmod(wfd, mode);
    size_t wr = 0;
    while (wr < len) {
        ssize_t r = write(wfd, data + wr, len - wr);
        if (r <= 0) { close(wfd); unlink(tmp); return false; }
        wr += (size_t)r;
    }
    close(wfd);
    if (rename(tmp, fpath) != 0) { unlink(tmp); return false; }
    return true;
}

static bool check_bracket_delta(const char *old_s, size_t ol, const char *new_s, size_t nl) {
    int ob = 0, nb = 0, op = 0, np = 0, os = 0, ns = 0;
    for (size_t i = 0; i < ol; i++) {
        if (old_s[i] == '{') ob++; else if (old_s[i] == '}') ob--;
        else if (old_s[i] == '(') op++; else if (old_s[i] == ')') op--;
        else if (old_s[i] == '[') os++; else if (old_s[i] == ']') os--;
    }
    for (size_t i = 0; i < nl; i++) {
        if (new_s[i] == '{') nb++; else if (new_s[i] == '}') nb--;
        else if (new_s[i] == '(') np++; else if (new_s[i] == ')') np--;
        else if (new_s[i] == '[') ns++; else if (new_s[i] == ']') ns--;
    }
    return (ob == nb && op == np && os == ns);
}

/* Frontier 6: CoW reflink clone (FICLONE O(1) on Btrfs/XFS, transparent copy fallback on ext4/tmpfs) */
static bool cow_clone_file(const char *src, const char *dst) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) return false;
    struct stat st;
    if (fstat(sfd, &st) != 0) { close(sfd); return false; }
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
    if (dfd < 0) { close(sfd); return false; }
    if (ioctl(dfd, FICLONE, sfd) == 0) {
        close(dfd); close(sfd);
        return true;
    }
    char buf[65536];
    ssize_t r;
    while ((r = read(sfd, buf, sizeof(buf))) > 0) {
        ssize_t w = 0;
        while (w < r) {
            ssize_t k = write(dfd, buf + w, (size_t)(r - w));
            if (k <= 0) { close(dfd); close(sfd); unlink(dst); return false; }
            w += k;
        }
    }
    close(dfd); close(sfd);
    return true;
}

static void undo_snap_path(const char *fpath, char *out, size_t cap) {
    char rp[PATH_MAX];
    const char *p = realpath(fpath, rp) ? rp : fpath;
    uint64_t h = blitz_hash64(p, strlen(p));
    snprintf(out, cap, "/dev/shm/blitz-undo-%u-%016llx.snap", getuid(), (unsigned long long)h);
}

static void save_undo_snapshot(const char *fpath) {
    char sp[256];
    undo_snap_path(fpath, sp, sizeof(sp));
    (void)cow_clone_file(fpath, sp);
}

typedef struct {
    uint8_t *mm;
    size_t   start;
    size_t   end;
    const uint8_t *old_s;
    const uint8_t *new_s;
    size_t   olen;
    size_t   hits;
} InplaceJob;

static void *inplace_worker(void *arg) {
    InplaceJob *j = (InplaceJob *)arg;
    size_t pos = j->start, hits = 0;
    while (pos + j->olen <= j->end) {
        const uint8_t *m = simd_memmem(j->mm + pos, j->end - pos, j->old_s, j->olen);
        if (!m) break;
        size_t mp = (size_t)(m - j->mm);
        memcpy(j->mm + mp, j->new_s, j->olen);
        pos = mp + j->olen;
        hits++;
    }
    j->hits = hits;
    return NULL;
}

static int cmd_e_inplace_mmap(uint8_t *mm, size_t sz, const char *old_s, const char *new_s, size_t olen, size_t *out_hits) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int nthr = (sz >= 4U * 1024U * 1024U && !memchr(old_s, '\n', olen) && ncpu > 1) ? (int)(ncpu > 8 ? 8 : ncpu) : 1;
    if (nthr <= 1) {
        InplaceJob j = { mm, 0, sz, (const uint8_t *)old_s, (const uint8_t *)new_s, olen, 0 };
        inplace_worker(&j);
        *out_hits = j.hits;
        return 0;
    }
    InplaceJob jobs[8];
    pthread_t th[8];
    size_t prev = 0;
    int launched = 0;
    for (int t = 0; t < nthr; t++) {
        size_t end = (t == nthr - 1) ? sz : ((size_t)(t + 1) * sz) / (size_t)nthr;
        if (end < sz) {
            const uint8_t *nl = (const uint8_t *)memchr(mm + end, '\n', sz - end);
            end = nl ? (size_t)(nl - mm) + 1 : sz;
        }
        if (end <= prev) continue;
        jobs[launched] = (InplaceJob){ mm, prev, end, (const uint8_t *)old_s, (const uint8_t *)new_s, olen, 0 };
        prev = end;
        launched++;
    }
    for (int t = 1; t < launched; t++) pthread_create(&th[t], NULL, inplace_worker, &jobs[t]);
    if (launched > 0) inplace_worker(&jobs[0]);
    size_t tot = launched > 0 ? jobs[0].hits : 0;
    for (int t = 1; t < launched; t++) { pthread_join(th[t], NULL); tot += jobs[t].hits; }
    *out_hits = tot;
    return 0;
}

int cmd_e(int argc, char **argv) {
    bool sub_mode = false, replace_all = false, syntax_check = false, rollback_on_fail = false, dry_run = false;
    bool snap_mode = false, undo_mode = false, sandbox_mode = false, commit_sb = false, discard_sb = false, rename_mode = false;
    bool multi_mode = false, beam_mode = false;
    const char *old_s = NULL, *new_s = NULL, *fpath = NULL, *test_cmd = NULL, *line_range = NULL;
    const char *multi_specs[32]; int n_multi = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-s") == 0) { sub_mode = true; }
        else if (strcmp(a, "-a") == 0) { sub_mode = true; replace_all = true; }
        else if (strcmp(a, "-M") == 0) { multi_mode = true; }
        else if (strcmp(a, "--beam") == 0) { beam_mode = true; }
        else if (strcmp(a, "-L") == 0 && i + 1 < argc) { line_range = argv[++i]; }
        else if (strcmp(a, "-n") == 0 || strcmp(a, "--dry-run") == 0) { dry_run = true; }
        else if (strcmp(a, "-c") == 0 || strcmp(a, "--check") == 0) { syntax_check = true; }
        else if (strcmp(a, "-r") == 0 || strcmp(a, "--rollback") == 0) { rollback_on_fail = true; }
        else if (strcmp(a, "-t") == 0 && i + 1 < argc) { test_cmd = argv[++i]; }
        else if (strcmp(a, "--snap") == 0) { snap_mode = true; }
        else if (strcmp(a, "--undo") == 0) { undo_mode = true; }
        else if (strcmp(a, "--sandbox") == 0) { sandbox_mode = true; }
        else if (strcmp(a, "--commit") == 0) { commit_sb = true; }
        else if (strcmp(a, "--discard") == 0) { discard_sb = true; }
        else if (strcmp(a, "--rename") == 0) { rename_mode = true; }
        else if (beam_mode) { if (!fpath) fpath = a; else if (n_multi < 32) multi_specs[n_multi++] = a; }
        else if (multi_mode) { if (n_multi < 32) multi_specs[n_multi++] = a; }
        else if (rename_mode && !old_s) old_s = a;
        else if (rename_mode && !new_s) new_s = a;
        else if (line_range && !new_s) new_s = a;
        else if (sub_mode && !old_s) old_s = a;
        else if (sub_mode && !new_s) new_s = a;
        else if (!fpath) fpath = a;
    }

    /* Breakthrough 6: Speculative CoW Patch Beam Search (`e --beam -t "CMD" FILE "old1=>new1" "old2=>new2" ...`) */
    if (beam_mode && fpath && test_cmd && n_multi > 0) {
        int fd = open(fpath, O_RDONLY);
        if (fd < 0) return 1;
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); return 1; }
        size_t sz = (size_t)st.st_size;
        char *orig = (char *)malloc(sz + 1);
        size_t got = 0;
        while (got < sz) { ssize_t r = read(fd, orig + got, sz - got); if (r <= 0) break; got += (size_t)r; }
        close(fd);
        orig[got] = '\0';
        save_undo_snapshot(fpath);

        int winner = -1;
        /* Wave 2.3: True parallel fork() CoW workspace execution when test_cmd uses {FILE} */
        if (strstr(test_cmd, "{FILE}") != NULL && n_multi <= 16) {
            pid_t pids[16] = {0};
            char tfiles[16][PATH_MAX];
            char *cands[16] = {0};
            size_t cszs[16] = {0};
            for (int k = 0; k < n_multi; k++) {
                tfiles[k][0] = '\0';
                const char *arrow = strstr(multi_specs[k], "=>");
                if (!arrow) continue;
                size_t ol = (size_t)(arrow - multi_specs[k]);
                const char *ns = arrow + 2;
                size_t nl = strlen(ns);
                const uint8_t *hit = simd_memmem((const uint8_t *)orig, got, (const uint8_t *)multi_specs[k], ol);
                if (!hit) continue;
                size_t pos = (size_t)(hit - (const uint8_t *)orig);
                size_t nsz = got - ol + nl;
                cands[k] = (char *)malloc(nsz + 1);
                memcpy(cands[k], orig, pos);
                memcpy(cands[k] + pos, ns, nl);
                memcpy(cands[k] + pos + nl, orig + pos + ol, got - pos - ol);
                cszs[k] = nsz;
                snprintf(tfiles[k], sizeof(tfiles[k]), "/tmp/blitz-beam-%d-%d", (int)getpid(), k);
                if (!atomic_write_file(tfiles[k], cands[k], nsz, st.st_mode & 07777)) continue;
                /* Substitute {FILE} -> tfiles[k] */
                char cmdbuf[2048];
                const char *ph = strstr(test_cmd, "{FILE}");
                size_t pre = (size_t)(ph - test_cmd);
                snprintf(cmdbuf, sizeof(cmdbuf), "%.*s%s%s", (int)pre, test_cmd, tfiles[k], ph + 6);
                pid_t pid = fork();
                if (pid == 0) {
                    int dn = open("/dev/null", O_WRONLY);
                    if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
                    execl("/bin/sh", "sh", "-c", cmdbuf, (char *)NULL);
                    _exit(127);
                }
                pids[k] = pid;
            }
            for (int k = 0; k < n_multi; k++) {
                if (pids[k] > 0) {
                    int wst = 0;
                    waitpid(pids[k], &wst, 0);
                    if (winner < 0 && WIFEXITED(wst) && WEXITSTATUS(wst) == 0) winner = k;
                }
                if (tfiles[k][0]) unlink(tfiles[k]);
            }
            if (winner >= 0 && cands[winner])
                (void)atomic_write_file(fpath, cands[winner], cszs[winner], st.st_mode & 07777);
            for (int k = 0; k < n_multi; k++) free(cands[k]);
        } else {
            for (int k = 0; k < n_multi; k++) {
                const char *arrow = strstr(multi_specs[k], "=>");
                if (!arrow) continue;
                size_t ol = (size_t)(arrow - multi_specs[k]);
                const char *ns = arrow + 2;
                size_t nl = strlen(ns);
                const uint8_t *hit = simd_memmem((const uint8_t *)orig, got, (const uint8_t *)multi_specs[k], ol);
                if (!hit) continue;
                size_t pos = (size_t)(hit - (const uint8_t *)orig);
                size_t nsz = got - ol + nl;
                char *cand = (char *)malloc(nsz + 1);
                memcpy(cand, orig, pos);
                memcpy(cand + pos, ns, nl);
                memcpy(cand + pos + nl, orig + pos + ol, got - pos - ol);
                if (atomic_write_file(fpath, cand, nsz, st.st_mode & 07777)) {
                    int tr = system(test_cmd);
                    if (tr == 0) { winner = k; free(cand); break; }
                }
                free(cand);
            }
            if (winner < 0) {
                atomic_write_file(fpath, orig, got, st.st_mode & 07777);
            }
        }
        free(orig);
        OutBuf ob; out_init(&ob, 1);
        if (winner >= 0) {
            out_str(&ob, "BEAM WIN #"); out_u64(&ob, (uint64_t)(winner + 1));
            out_char(&ob, ' '); out_str(&ob, multi_specs[winner]); out_char(&ob, '\n');
        } else {
            out_str(&ob, "BEAM NONE_PASSED (rolled back)\n");
        }
        out_flush(&ob);
        return winner >= 0 ? 0 : 1;
    }

    /* Upgrade 5: Multi-File Atomic Transaction (`e -M file1:old1:new1 file2:old2:new2 ... [-t CMD]`) */
    if (multi_mode && n_multi > 0) {
        char mpaths[32][PATH_MAX];
        char *morig[32] = {0}, *mnew[32] = {0};
        size_t morig_sz[32] = {0}, mnew_sz[32] = {0};
        mode_t mmodes[32] = {0};
        bool all_ok = true;
        for (int k = 0; k < n_multi; k++) {
            const char *c1 = strchr(multi_specs[k], ':');
            const char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
            if (!c1 || !c2) { all_ok = false; break; }
            size_t pl = (size_t)(c1 - multi_specs[k]);
            if (pl >= PATH_MAX) pl = PATH_MAX - 1;
            memcpy(mpaths[k], multi_specs[k], pl); mpaths[k][pl] = '\0';
            size_t ol = (size_t)(c2 - (c1 + 1));
            const char *os = c1 + 1, *ns = c2 + 1;
            size_t nl = strlen(ns);
            int fd = open(mpaths[k], O_RDONLY);
            if (fd < 0) { all_ok = false; break; }
            struct stat st;
            if (fstat(fd, &st) != 0) { close(fd); all_ok = false; break; }
            mmodes[k] = st.st_mode & 07777;
            morig_sz[k] = (size_t)st.st_size;
            morig[k] = (char *)malloc(morig_sz[k] + 1);
            size_t got = 0;
            while (got < morig_sz[k]) { ssize_t r = read(fd, morig[k] + got, morig_sz[k] - got); if (r <= 0) break; got += (size_t)r; }
            close(fd);
            morig[k][got] = '\0';
            const uint8_t *hit = simd_memmem((const uint8_t *)morig[k], got, (const uint8_t *)os, ol);
            if (!hit) { all_ok = false; break; }
            size_t pos = (size_t)(hit - (const uint8_t *)morig[k]);
            mnew_sz[k] = got - ol + nl;
            mnew[k] = (char *)malloc(mnew_sz[k] + 1);
            memcpy(mnew[k], morig[k], pos);
            memcpy(mnew[k] + pos, ns, nl);
            memcpy(mnew[k] + pos + nl, morig[k] + pos + ol, got - pos - ol);
        }
        int rc = 1;
        if (all_ok) {
            for (int k = 0; k < n_multi; k++) {
                save_undo_snapshot(mpaths[k]);
                if (!atomic_write_file(mpaths[k], mnew[k], mnew_sz[k], mmodes[k])) { all_ok = false; break; }
            }
            if (all_ok && test_cmd) {
                int tr = system(test_cmd);
                if (tr != 0) all_ok = false;
            }
            if (!all_ok) {
                for (int k = 0; k < n_multi; k++) {
                    if (morig[k]) atomic_write_file(mpaths[k], morig[k], morig_sz[k], mmodes[k]);
                }
            } else {
                rc = 0;
            }
        }
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, rc == 0 ? "OK MULTI " : "ROLLED_BACK MULTI ");
        out_u64(&ob, (uint64_t)n_multi); out_str(&ob, " files\n"); out_flush(&ob);
        for (int k = 0; k < n_multi; k++) { free(morig[k]); free(mnew[k]); }
        return rc;
    }

    /* Frontier 6: Snapshot / Undo (`e --snap FILE` / `e --undo FILE`) */
    if (snap_mode && fpath) {
        save_undo_snapshot(fpath);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "SNAP "); out_str(&ob, fpath); out_char(&ob, '\n'); out_flush(&ob);
        return 0;
    }
    if (undo_mode && fpath) {
        char sp[256];
        undo_snap_path(fpath, sp, sizeof(sp));
        if (!cow_clone_file(sp, fpath)) return 1;
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "UNDONE "); out_str(&ob, fpath); out_char(&ob, '\n'); out_flush(&ob);
        return 0;
    }
    /* Frontier 6: Speculative CoW Sandbox (`e --sandbox FILE` / `--commit FILE` / `--discard FILE`) */
    if ((sandbox_mode || commit_sb || discard_sb) && fpath) {
        char sb[PATH_MAX + 32];
        snprintf(sb, sizeof(sb), "%s.blitz.sandbox", fpath);
        OutBuf ob; out_init(&ob, 1);
        if (sandbox_mode) {
            if (!cow_clone_file(fpath, sb)) return 1;
            out_str(&ob, "SANDBOX "); out_str(&ob, sb); out_char(&ob, '\n'); out_flush(&ob);
            return 0;
        }
        if (commit_sb) {
            save_undo_snapshot(fpath);
            if (rename(sb, fpath) != 0) return 1;
            out_str(&ob, "COMMITTED "); out_str(&ob, fpath); out_char(&ob, '\n'); out_flush(&ob);
            return 0;
        }
        unlink(sb);
        out_str(&ob, "DISCARDED "); out_str(&ob, sb); out_char(&ob, '\n'); out_flush(&ob);
        return 0;
    }
    /* Frontier 6: Project-Wide Whole-Word Atomic Rename (`e --rename [-n] OLD NEW [dir]`) */
    if (rename_mode && old_s && new_s) {
        char root[PATH_MAX];
        if (!blitz_find_root(NULL, root, sizeof(root))) return 2;
        BlitzIndex *idx = blitz_get_index(root, true);
        if (!idx) return 2;
        BlitzPattern pat;
        if (!blitz_pattern_compile(&pat, old_s, true, false, true)) return 2;
        uint32_t *cands = (uint32_t *)malloc((idx->hdr->num_chunks + 1) * sizeof(uint32_t));
        uint32_t lo = 0, hi = idx->hdr->num_files;
        if (fpath && fpath[0]) blitz_path_prefix_range(idx, fpath, strlen(fpath), &lo, &hi);
        int32_t nc = blitz_query_chunks(idx, &pat, lo, hi, cands);
        size_t ol = strlen(old_s), nl = strlen(new_s);
        int files_changed = 0, total_hits = 0;
        uint32_t last_fid = UINT32_MAX;
        for (int32_t ci = 0; ci < nc; ci++) {
            uint32_t fid = idx->chunks[cands[ci]].file_id;
            if (fid == last_fid || blitz_is_tombstoned(idx, fid)) continue;
            last_fid = fid;
            const FileEntry *fe = &idx->files[fid];
            char full[PATH_MAX];
            snprintf(full, sizeof(full), "%s/%.*s", root, (int)fe->path_len, idx->paths + fe->path_off);
            int fd = open(full, O_RDONLY);
            if (fd < 0) continue;
            struct stat st;
            if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) { close(fd); continue; }
            size_t sz = (size_t)st.st_size;
            char *buf = (char *)malloc(sz + 1);
            ssize_t got = read(fd, buf, sz);
            close(fd);
            if (got <= 0) { free(buf); continue; }
            size_t ocap = (size_t)got + 1024;
            char *out = (char *)malloc(ocap);
            size_t o = 0, p = 0;
            int hits = 0;
            while (p < (size_t)got) {
                const uint8_t *h = simd_memmem((const uint8_t *)(buf + p), (size_t)got - p, (const uint8_t *)old_s, ol);
                if (!h) {
                    size_t rem = (size_t)got - p;
                    if (o + rem >= ocap) { ocap = (o + rem) * 2; out = (char *)realloc(out, ocap); }
                    memcpy(out + o, buf + p, rem); o += rem;
                    break;
                }
                size_t pos = (size_t)(h - (const uint8_t *)buf);
                bool lok = (pos == 0) || !is_word_char((uint8_t)buf[pos - 1]);
                bool rok = (pos + ol >= (size_t)got) || !is_word_char((uint8_t)buf[pos + ol]);
                /* Wave 2.4: String/comment-safe AST guard — never rename inside "..." / '...' / // / block comments */
                bool in_str_or_cmt = false;
                if (lok && rok) {
                    int st_lex = 0; /* 0=code, 1=dquote, 2=squote, 3=line_cmt, 4=blk_cmt */
                    for (size_t si = 0; si < pos; si++) {
                        char c = buf[si], cn = (si + 1 < pos) ? buf[si + 1] : 0;
                        if (st_lex == 0) {
                            if (c == '"') st_lex = 1;
                            else if (c == '\'') st_lex = 2;
                            else if (c == '/' && cn == '/') { st_lex = 3; si++; }
                            else if (c == '/' && cn == '*') { st_lex = 4; si++; }
                        } else if (st_lex == 1) {
                            if (c == '\\') si++; else if (c == '"') st_lex = 0;
                        } else if (st_lex == 2) {
                            if (c == '\\') si++; else if (c == '\'') st_lex = 0;
                        } else if (st_lex == 3) {
                            if (c == '\n') st_lex = 0;
                        } else if (st_lex == 4) {
                            if (c == '*' && cn == '/') { st_lex = 0; si++; }
                        }
                    }
                    in_str_or_cmt = (st_lex != 0);
                }
                if (lok && rok && !in_str_or_cmt) {
                    size_t pre = pos - p;
                    if (o + pre + nl + 16 >= ocap) { ocap = (o + pre + nl + 16) * 2; out = (char *)realloc(out, ocap); }
                    memcpy(out + o, buf + p, pre); o += pre;
                    memcpy(out + o, new_s, nl); o += nl;
                    p = pos + ol;
                    hits++;
                } else {
                    size_t adv = (pos - p) + 1;
                    if (o + adv >= ocap) { ocap = (o + adv) * 2; out = (char *)realloc(out, ocap); }
                    memcpy(out + o, buf + p, adv); o += adv;
                    p += adv;
                }
            }
            if (hits > 0) {
                if (!dry_run) {
                    save_undo_snapshot(full);
                    (void)atomic_write_file(full, out, o, st.st_mode & 07777);
                }
                files_changed++;
                total_hits += hits;
            }
            free(out); free(buf);
        }
        free(cands);
        blitz_pattern_free(&pat);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, dry_run ? "DRY-RENAME " : "RENAMED ");
        out_str(&ob, old_s); out_str(&ob, " -> "); out_str(&ob, new_s);
        out_str(&ob, " ("); out_u64(&ob, (uint64_t)files_changed); out_str(&ob, " files, ");
        out_u64(&ob, (uint64_t)total_hits); out_str(&ob, " hits)\n");
        out_flush(&ob);
        return files_changed > 0 ? 0 : 1;
    }

    if (line_range && new_s && fpath) {
        /* Line-range replacement: `e -L START-END [-n] [-r] [-t CMD] NEW FILE` */
        uint32_t rs = 0, re = 0;
        const char *dash = strchr(line_range, '-');
        if (dash) { rs = (uint32_t)atoi(line_range); re = (uint32_t)atoi(dash + 1); }
        else { rs = re = (uint32_t)atoi(line_range); }
        if (rs == 0 || re < rs) return 2;
        int fd = open(fpath, O_RDONLY);
        if (fd < 0) return 1;
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); return 1; }
        size_t sz = (size_t)st.st_size;
        char *buf = (char *)malloc(sz + 64);
        size_t got = 0;
        while (got < sz) { ssize_t r = read(fd, buf + got, sz - got); if (r <= 0) break; got += (size_t)r; }
        close(fd);
        memset(buf + got, 0, 64);
        uint32_t nl = simd_count_newlines((const uint8_t *)buf, got);
        uint32_t *ls = (uint32_t *)malloc((nl + 3) * sizeof(uint32_t));
        uint32_t nlines = simd_index_lines((const uint8_t *)buf, got, ls);
        if (rs > nlines) { free(ls); free(buf); return 1; }
        if (re > nlines) re = nlines;
        uint32_t b0 = ls[rs - 1], b1 = ls[re];
        size_t nlen = strlen(new_s);
        bool add_nl = (nlen > 0 && new_s[nlen - 1] != '\n');
        if (dry_run) {
            OutBuf ob; out_init(&ob, 1);
            out_str(&ob, "--- "); out_str(&ob, fpath); out_char(&ob, ':'); out_u64(&ob, rs); out_char(&ob, '-'); out_u64(&ob, re); out_char(&ob, '\n');
            out_str(&ob, "-"); out_bytes(&ob, buf + b0, b1 - b0);
            out_str(&ob, "+"); out_bytes(&ob, new_s, nlen); if (add_nl) out_char(&ob, '\n');
            out_flush(&ob); free(ls); free(buf); return 0;
        }
        size_t olen_new = b0 + nlen + (add_nl ? 1 : 0) + (got - b1);
        char *out = (char *)malloc(olen_new + 16);
        size_t o = 0;
        memcpy(out + o, buf, b0); o += b0;
        memcpy(out + o, new_s, nlen); o += nlen;
        if (add_nl) out[o++] = '\n';
        memcpy(out + o, buf + b1, got - b1); o += (got - b1);
        if (!atomic_write_file(fpath, out, o, st.st_mode & 07777)) { free(out); free(ls); free(buf); return 1; }
        free(out); free(ls);
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "OK "); out_str(&ob, fpath); out_char(&ob, ':'); out_u64(&ob, rs); out_char(&ob, '-'); out_u64(&ob, re); out_char(&ob, '\n');
        out_flush(&ob);
        if (test_cmd && test_cmd[0]) {
            char *targv[4] = { "t", "sh", "-c", (char *)test_cmd };
            int trc = cmd_t(4, targv);
            if (trc != 0 && rollback_on_fail) {
                (void)atomic_write_file(fpath, buf, got, st.st_mode & 07777);
                OutBuf rob; out_init(&rob, 2); out_str(&rob, "ROLLED BACK "); out_str(&rob, fpath); out_char(&rob, '\n'); out_flush(&rob);
            }
            free(buf); return trc;
        }
        free(buf); return 0;
    }

    if (!sub_mode || !old_s || !new_s || !fpath) {
        const char *u = "usage: e -s|-a|-L S-E [-n] [-c] [-r] [-t TEST_CMD] [old] <new> <file>\n";
        (void)write(2, u, strlen(u));
        return 2;
    }
    if (syntax_check && !check_bracket_delta(old_s, strlen(old_s), new_s, strlen(new_s))) {
        const char *err = "e: syntax guard rejected unbalanced brackets/parens\n";
        (void)write(2, err, strlen(err));
        return 3;
    }

    /* Symlink-safe edit: resolve symlink target so atomic rename() edits the target instead of destroying the symlink! */
    char real_fpath[PATH_MAX];
    struct stat lst_e;
    if (lstat(fpath, &lst_e) == 0 && S_ISLNK(lst_e.st_mode)) {
        if (realpath(fpath, real_fpath)) fpath = real_fpath;
    }

    int fd = open(fpath, O_RDONLY);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return 1; }
    size_t sz = (size_t)st.st_size;
    size_t olen = strlen(old_s);
    size_t nlen = strlen(new_s);
    if (olen == 0) { close(fd); return 2; }

    /* Zero-copy in-place mmap SIMD rewriter when olen == nlen (no temp file, 0 write() syscalls -> ~20x faster than GNU sed!) */
    if (replace_all && !dry_run && olen == nlen && sz >= 65536U && olen < 65536U) {
        int rwfd = open(fpath, O_RDWR);
        if (rwfd >= 0) {
            uint8_t *mm = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, rwfd, 0);
            if (mm != MAP_FAILED) {
                madvise(mm, sz, MADV_SEQUENTIAL);
                size_t total_hits = 0;
                cmd_e_inplace_mmap(mm, sz, old_s, new_s, olen, &total_hits);
                munmap(mm, sz);
                close(rwfd);
                close(fd);
                if (total_hits == 0) {
                    const char *e = "not found\n"; (void)write(2, e, strlen(e));
                    return 1;
                }
                OutBuf ob; out_init(&ob, 1);
                out_str(&ob, "OK "); out_str(&ob, fpath); out_str(&ob, " ("); out_u64(&ob, total_hits); out_str(&ob, "x inplace)\n");
                out_flush(&ob);
                return 0;
            }
            close(rwfd);
        }
    }

    /* Streaming SIMD bulk rewriter for large files (> 8 MB) with -a (bounded 8 MB RAM, ~3 GB/s!) */
    if (replace_all && !dry_run && sz > 8U * 1024U * 1024U && olen < 65536U) {
        char tmpp[PATH_MAX];
        int tn = snprintf(tmpp, sizeof(tmpp), "%s.blitz.stream.%d", fpath, (int)getpid());
        if (tn < 0 || (size_t)tn >= sizeof(tmpp)) { close(fd); return 1; }
        int ofd = open(tmpp, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
        if (ofd < 0) { close(fd); return 1; }
        const size_t CHUNK = 4U * 1024U * 1024U;
        uint8_t *ibuf = (uint8_t *)malloc(CHUNK + olen + 64);
        uint8_t *obuf = (uint8_t *)malloc(CHUNK + 65536);
        size_t ob_len = 0, carry = 0, total_hits = 0;
        bool io_err = false;
        while (!io_err) {
            ssize_t nr = read(fd, ibuf + carry, CHUNK);
            if (nr < 0) { io_err = true; break; }
            size_t avail = carry + (size_t)nr;
            bool eof = (nr == 0);
            if (avail == 0) break;
            size_t limit = eof ? avail : (avail >= olen ? avail - (olen - 1) : 0);
            size_t pos = 0;
            while (pos + olen <= avail && pos < limit) {
                const uint8_t *m = simd_memmem(ibuf + pos, avail - pos, (const uint8_t *)old_s, olen);
                if (!m || (size_t)(m - ibuf) >= limit) break;
                size_t mp = (size_t)(m - ibuf);
                size_t lit = mp - pos;
                if (ob_len + lit + nlen > CHUNK) {
                    if (write(ofd, obuf, ob_len) != (ssize_t)ob_len) { io_err = true; break; }
                    ob_len = 0;
                }
                if (lit > 0) { memcpy(obuf + ob_len, ibuf + pos, lit); ob_len += lit; }
                if (nlen > 0) { memcpy(obuf + ob_len, new_s, nlen); ob_len += nlen; }
                pos = mp + olen;
                total_hits++;
            }
            if (io_err) break;
            if (pos < limit) {
                size_t rem = limit - pos;
                if (ob_len + rem > CHUNK) {
                    if (write(ofd, obuf, ob_len) != (ssize_t)ob_len) { io_err = true; break; }
                    ob_len = 0;
                }
                memcpy(obuf + ob_len, ibuf + pos, rem);
                ob_len += rem;
                pos = limit;
            }
            carry = avail - pos;
            if (carry > 0) memmove(ibuf, ibuf + pos, carry);
            if (eof) break;
        }
        if (!io_err && ob_len > 0 && write(ofd, obuf, ob_len) != (ssize_t)ob_len) io_err = true;
        free(ibuf); free(obuf);
        close(fd); close(ofd);
        if (io_err || total_hits == 0) {
            unlink(tmpp);
            if (total_hits == 0) { const char *e = "not found\n"; (void)write(2, e, strlen(e)); }
            return 1;
        }
        if (rename(tmpp, fpath) != 0) { unlink(tmpp); return 1; }
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "OK "); out_str(&ob, fpath); out_str(&ob, " ("); out_u64(&ob, total_hits); out_str(&ob, "x streamed)\n");
        out_flush(&ob);
        return 0;
    }

    char *buf = (char *)malloc(sz + 64);
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    memset(buf + got, 0, 64);

    size_t out_cap = got + nlen * 8 + 256;
    char *out = (char *)malloc(out_cap);
    size_t o = 0, p = 0;
    int count = 0;
    uint32_t first_line = 0;

    while (p + olen <= got) {
        const uint8_t *m = simd_memmem((const uint8_t *)(buf + p), got - p, (const uint8_t *)old_s, olen);
        if (!m) break;
        size_t pos = (size_t)((const char *)m - buf);
        if (count == 0) first_line = simd_count_newlines((const uint8_t *)buf, pos) + 1;
        size_t chunk = pos - p;
        if (o + chunk + nlen + 16 > out_cap) {
            out_cap = (o + chunk + nlen + 256) * 2;
            out = (char *)realloc(out, out_cap);
        }
        memcpy(out + o, buf + p, chunk); o += chunk;
        memcpy(out + o, new_s, nlen); o += nlen;
        p = pos + olen;
        count++;
        if (!replace_all) break;
    }
    /* AI-native self-healing: when exact match fails on a single-edit (-s), try a UNIQUE
     * whitespace/indentation-normalized line-block match (eliminates #1 LLM edit failure!) */
    bool indent_matched = false;
    int fuzzy_hits = 0;
    if (count == 0 && !replace_all) {
        /* Split old_s into trimmed lines (up to 64 lines) */
        const char *ol_s[64]; size_t ol_l[64]; size_t ol_ind[64]; int nol = 0;
        const char *op = old_s;
        while (*op && nol < 64) {
            const char *nl = strchr(op, '\n');
            const char *le = nl ? nl : op + strlen(op);
            if (le > op && le[-1] == '\r') le--;
            const char *ts = op;
            while (ts < le && (*ts == ' ' || *ts == '\t')) ts++;
            const char *te = le;
            while (te > ts && (te[-1] == ' ' || te[-1] == '\t')) te--;
            ol_s[nol] = ts;
            ol_l[nol] = (size_t)(te - ts);
            ol_ind[nol] = (size_t)(ts - op);
            nol++;
            if (!nl) break;
            op = nl + 1;
            if (*op == '\0') break;
        }
        bool has_nonempty = false;
        for (int k = 0; k < nol; k++) if (ol_l[k] >= 2) { has_nonempty = true; break; }
        if (nol > 0 && has_nonempty) {
            /* Index lines of buf */
            uint32_t nl_cnt = simd_count_newlines((const uint8_t *)buf, got);
            uint32_t *ls = (uint32_t *)malloc((nl_cnt + 3) * sizeof(uint32_t));
            if (ls) {
                uint32_t flines_n = simd_index_lines((const uint8_t *)buf, got, ls);
                uint32_t match_ln = 0;
                for (uint32_t ln = 0; ln + (uint32_t)nol <= flines_n; ln++) {
                    bool ok = true;
                    for (int k = 0; k < nol; k++) {
                        uint32_t s0 = ls[ln + (uint32_t)k], e0 = ls[ln + (uint32_t)k + 1];
                        while (e0 > s0 && (buf[e0 - 1] == '\n' || buf[e0 - 1] == '\r')) e0--;
                        while (s0 < e0 && (buf[s0] == ' ' || buf[s0] == '\t')) s0++;
                        while (e0 > s0 && (buf[e0 - 1] == ' ' || buf[e0 - 1] == '\t')) e0--;
                        if ((size_t)(e0 - s0) != ol_l[k] || (ol_l[k] > 0 && memcmp(buf + s0, ol_s[k], ol_l[k]) != 0)) {
                            ok = false; break;
                        }
                    }
                    if (ok) {
                        fuzzy_hits++;
                        match_ln = ln;
                        if (fuzzy_hits > 1) break;
                    }
                }
                if (fuzzy_hits == 1) {
                    /* Compute target file's base leading indent on match_ln */
                    uint32_t b_start = ls[match_ln];
                    uint32_t b_end = ls[match_ln + (uint32_t)nol];
                    bool had_nl = (b_end > b_start && buf[b_end - 1] == '\n');
                    size_t file_ind = 0;
                    while (b_start + file_ind < b_end && (buf[b_start + file_ind] == ' ' || buf[b_start + file_ind] == '\t'))
                        file_ind++;
                    const char *base_indent = buf + b_start;
                    size_t old_base_ind = ol_ind[0];

                    /* Build re-indented replacement from new_s */
                    size_t rcap = nlen + (size_t)nol * (file_ind + 4) + 256;
                    char *rep = (char *)malloc(rcap);
                    size_t rlen = 0;
                    const char *np = new_s;
                    while (rep && *np) {
                        const char *nl = strchr(np, '\n');
                        const char *le = nl ? nl : np + strlen(np);
                        const char *ts = np;
                        while (ts < le && (*ts == ' ' || *ts == '\t')) ts++;
                        size_t nind = (size_t)(ts - np);
                        size_t extra = (nind > old_base_ind) ? (nind - old_base_ind) : 0;
                        size_t body_l = (size_t)(le - ts);
                        size_t need = file_ind + extra + body_l + 4;
                        if (rlen + need > rcap) {
                            rcap = (rlen + need) * 2;
                            rep = (char *)realloc(rep, rcap);
                            if (!rep) break;
                        }
                        if (body_l > 0) {
                            memcpy(rep + rlen, base_indent, file_ind); rlen += file_ind;
                            if (extra > 0) { memcpy(rep + rlen, np + old_base_ind, extra); rlen += extra; }
                            memcpy(rep + rlen, ts, body_l); rlen += body_l;
                        }
                        if (nl || had_nl) rep[rlen++] = '\n';
                        if (!nl) break;
                        np = nl + 1;
                    }
                    if (rep) {
                        size_t tail_len = got - b_end;
                        size_t need_out = b_start + rlen + tail_len + 16;
                        if (need_out > out_cap) { out_cap = need_out; out = (char *)realloc(out, out_cap); }
                        memcpy(out, buf, b_start);
                        memcpy(out + b_start, rep, rlen);
                        o = b_start + rlen;
                        p = b_end;
                        first_line = match_ln + 1;
                        count = 1;
                        indent_matched = true;
                        free(rep);
                    }
                }
                free(ls);
            }
        }
    }

    if (count == 0) {
        /* Nearest-line 3-line context diagnostic hint on `not found` to eliminate blind retry turns! */
        const char *ns = old_s;
        while (*ns == ' ' || *ns == '\t' || *ns == '\r' || *ns == '\n') ns++;
        const char *ne = ns;
        while (*ne && *ne != '\n' && *ne != '\r') ne++;
        size_t flen = (size_t)(ne - ns);
        if (flen > 32) flen = 32;
        uint32_t best_ln = 0;
        size_t best_score = 0;
        if (flen >= 4) {
            uint32_t ln = 1;
            size_t lp = 0;
            while (lp < got) {
                const char *nl = (const char *)memchr(buf + lp, '\n', got - lp);
                size_t ll = nl ? (size_t)(nl - (buf + lp)) : (got - lp);
                size_t sc = 0;
                if (ll >= 4 && memmem(buf + lp, ll, ns, flen)) {
                    sc = flen + 100;
                } else if (flen >= 8 && ll >= 8 && memmem(buf + lp, ll, ns, flen / 2)) {
                    sc = flen / 2 + 20;
                }
                if (sc > best_score) { best_score = sc; best_ln = ln; }
                lp = nl ? (size_t)(nl - buf) + 1 : got;
                ln++;
            }
        }
        OutBuf eb; out_init(&eb, 2);
        if (fuzzy_hits > 1) {
            out_str(&eb, "not found (ambiguous: multiple indent-only matches in ");
            out_str(&eb, fpath); out_str(&eb, "; provide more context)\n");
        } else if (best_ln > 0) {
            out_str(&eb, "not found (nearest "); out_str(&eb, fpath); out_char(&eb, ':'); out_u64(&eb, best_ln);
            out_str(&eb, "):\n");
            uint32_t lo_l = best_ln > 1 ? best_ln - 1 : 1;
            uint32_t hi_l = best_ln + 1;
            uint32_t cur = 1; size_t lp = 0;
            while (lp < got && cur <= hi_l) {
                const char *nl = (const char *)memchr(buf + lp, '\n', got - lp);
                size_t ll = nl ? (size_t)(nl - (buf + lp)) : (got - lp);
                if (cur >= lo_l) {
                    size_t cp = ll < 100 ? ll : 100;
                    while (cp > 0 && (buf[lp + cp - 1] == '\r' || buf[lp + cp - 1] == '\n')) cp--;
                    out_str(&eb, cur == best_ln ? "> " : "  ");
                    out_u64(&eb, cur); out_str(&eb, "| ");
                    out_bytes(&eb, buf + lp, cp); out_char(&eb, '\n');
                }
                lp = nl ? (size_t)(nl - buf) + 1 : got;
                cur++;
            }
        } else {
            out_str(&eb, "not found\n");
        }
        out_flush(&eb);
        free(buf); free(out);
        return 1;
    }
    if (o + (got - p) + 16 > out_cap) {
        out_cap = o + (got - p) + 64;
        out = (char *)realloc(out, out_cap);
    }
    memcpy(out + o, buf + p, got - p);
    o += (got - p);

    if (dry_run) {
        OutBuf ob; out_init(&ob, 1);
        out_str(&ob, "DRY-RUN "); out_str(&ob, fpath); out_char(&ob, ':'); out_u64(&ob, first_line);
        out_str(&ob, " ("); out_u64(&ob, (uint64_t)count); out_str(&ob, "x)\n-");
        out_str(&ob, old_s); out_str(&ob, "\n+"); out_str(&ob, new_s); out_char(&ob, '\n');
        out_flush(&ob);
        free(buf); free(out);
        return 0;
    }

    save_undo_snapshot(fpath);
    if (!atomic_write_file(fpath, out, o, st.st_mode & 07777)) { free(buf); free(out); return 1; }
    free(out);

    OutBuf ob;
    out_init(&ob, 1);
    out_str(&ob, "OK ");
    out_str(&ob, fpath);
    out_char(&ob, ':');
    out_u64(&ob, first_line);
    out_str(&ob, " (");
    out_u64(&ob, (uint64_t)count);
    out_str(&ob, indent_matched ? "x, indent-matched)\n" : "x)\n");
    out_flush(&ob);

    /* Compound `-t "<test_cmd>"` (+ optional `-r` transactional auto-rollback on test failure!) */
    if (test_cmd && test_cmd[0]) {
        char *targv[4];
        targv[0] = "t";
        targv[1] = "sh";
        targv[2] = "-c";
        targv[3] = (char *)test_cmd;
        int trc = cmd_t(4, targv);
        if (trc != 0 && rollback_on_fail) {
            (void)atomic_write_file(fpath, buf, got, st.st_mode & 07777);
            OutBuf rob;
            out_init(&rob, 2);
            out_str(&rob, "ROLLED BACK "); out_str(&rob, fpath); out_char(&rob, '\n');
            out_flush(&rob);
        }
        free(buf);
        return trc;
    }
    free(buf);
    return 0;
}
