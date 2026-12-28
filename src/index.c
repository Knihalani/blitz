#include "index.h"
#include "simd.h"
#include "symbols.h"
#include "roaring.h"
#include "iouring_mini.h"
#include "daemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <limits.h>

#define MAX_FILE_SIZE (8 * 1024 * 1024) /* skip giant >8MB generated files */

/* Persistent in-process cache (survives across bash builtin calls!) */
static BlitzIndex g_idx;

/* =========================================================================
 * Repo root & /dev/shm path helpers
 * ========================================================================= */
bool blitz_find_root(const char *start_dir, char *out_root, size_t cap) {
    static _Thread_local char cached_cur[PATH_MAX] = {0};
    static _Thread_local char cached_root[PATH_MAX] = {0};

    char cur[PATH_MAX];
    if (start_dir && start_dir[0]) {
        if (!realpath(start_dir, cur)) {
            strncpy(cur, start_dir, sizeof(cur) - 1);
            cur[sizeof(cur) - 1] = '\0';
        }
    } else {
        if (!getcwd(cur, sizeof(cur))) return false;
    }

    if (cached_cur[0] && strcmp(cur, cached_cur) == 0) {
        strncpy(out_root, cached_root, cap - 1);
        out_root[cap - 1] = '\0';
        return true;
    }

    char probe[PATH_MAX];
    strncpy(probe, cur, sizeof(probe) - 1);
    probe[sizeof(probe) - 1] = '\0';

    while (1) {
        char git_path[PATH_MAX + 16];
        snprintf(git_path, sizeof(git_path), "%s/.git", probe);
        struct stat st;
        if (stat(git_path, &st) == 0) {
            strncpy(cached_cur, cur, sizeof(cached_cur) - 1);
            strncpy(cached_root, probe, sizeof(cached_root) - 1);
            strncpy(out_root, probe, cap - 1);
            out_root[cap - 1] = '\0';
            return true;
        }
        char *slash = strrchr(probe, '/');
        if (!slash || slash == probe) break;
        *slash = '\0';
    }

    /* Not in a git repo: use start_dir / cwd */
    snprintf(cached_cur, sizeof(cached_cur), "%s", cur);
    snprintf(cached_root, sizeof(cached_root), "%s", cur);
    snprintf(out_root, cap, "%s", cur);
    return true;
}

static const char *blitz_shm_dir(void) {
    static char dir[128] = "";
    if (dir[0]) return dir;
    const char *override = getenv("BLITZ_SHM_DIR");
    if (override && override[0]) {
        snprintf(dir, sizeof(dir), "%s", override);
        return dir;
    }
    struct statvfs sv;
    /* Use /dev/shm if writable and >= 32 MB free; otherwise fall back to XDG_RUNTIME_DIR or /tmp (avoids 64MB Docker cliff!) */
    if (statvfs("/dev/shm", &sv) == 0 && access("/dev/shm", W_OK) == 0) {
        uint64_t avail = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        if (avail >= (32ULL * 1024 * 1024)) {
            snprintf(dir, sizeof(dir), "/dev/shm");
            return dir;
        }
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] && access(xdg, W_OK) == 0) {
        snprintf(dir, sizeof(dir), "%s", xdg);
        return dir;
    }
    snprintf(dir, sizeof(dir), "/tmp");
    return dir;
}

void blitz_shm_paths(uint64_t root_hash, char *idx_path, char *delta_path, char *sock_path) {
    uid_t uid = getuid();
    const char *base = blitz_shm_dir();
    if (idx_path)   snprintf(idx_path,   256, "%s/blitz-%u-%016llx.idx",   base, uid, (unsigned long long)root_hash);
    if (delta_path) snprintf(delta_path, 256, "%s/blitz-%u-%016llx.delta", base, uid, (unsigned long long)root_hash);
    if (sock_path)  snprintf(sock_path,  256, "%s/blitz-%u-%016llx.sock",  base, uid, (unsigned long long)root_hash);
}

/* =========================================================================
 * Fast .gitignore matcher (supports *, ?, /, trailing /, leading /, negation)
 * ========================================================================= */
typedef struct {
    char  pat[256];
    bool  negated;
    bool  dir_only;
    bool  anchored; /* contains '/' other than trailing */
} IgnoreRule;

typedef struct {
    IgnoreRule *rules;
    size_t count;
    size_t cap;
} IgnoreList;

static bool glob_match(const char *pat, const char *str) {
    const char *p = pat, *s = str;
    const char *star_p = NULL, *star_s = NULL;
    while (*s) {
        if (*p == '*') {
            if (p[1] == '*') {
                /* ** matches across '/' */
                p += 2;
                if (*p == '/') p++;
                star_p = p - 1; /* sentinel */
                star_s = s;
                /* simple recursive match for ** */
                while (*s) {
                    if (glob_match(p, s)) return true;
                    s++;
                }
                return glob_match(p, s);
            }
            star_p = p++;
            star_s = s;
        } else if ((*p == '?' && *s != '/') || *p == *s) {
            p++; s++;
        } else if (star_p && *star_s != '/') {
            p = star_p + 1;
            s = ++star_s;
        } else {
            return false;
        }
    }
    while (*p == '*') p++;
    return *p == '\0';
}

static void ignore_load_file(IgnoreList *il, const char *filepath) {
    FILE *f = fopen(filepath, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' '))
            line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;

        if (il->count >= il->cap) {
            il->cap = il->cap ? il->cap * 2 : 64;
            il->rules = (IgnoreRule *)realloc(il->rules, il->cap * sizeof(IgnoreRule));
        }
        IgnoreRule *r = &il->rules[il->count++];
        memset(r, 0, sizeof(*r));
        const char *s = line;
        if (*s == '!') { r->negated = true; s++; len--; }
        if (len > 0 && s[len - 1] == '/') { r->dir_only = true; len--; }
        if (*s == '/') { r->anchored = true; s++; len--; }
        if (len >= sizeof(r->pat)) len = sizeof(r->pat) - 1;
        memcpy(r->pat, s, len);
        r->pat[len] = '\0';
        if (strchr(r->pat, '/') != NULL) r->anchored = true;
    }
    fclose(f);
}

bool blitz_is_ignored_name(const char *name, bool is_dir) {
    if (name[0] == '.') return true; /* skip hidden files & dirs (.git, .venv, etc.) like rg */
    if (is_dir) {
        if (strcmp(name, "node_modules") == 0 ||
            strcmp(name, "__pycache__") == 0) return true;
    }
    return false;
}

static bool ignore_check(const IgnoreList *il, const char *rel_path, const char *basename, bool is_dir) {
    if (blitz_is_ignored_name(basename, is_dir)) return true;
    bool ignored = false;
    for (size_t i = 0; i < il->count; i++) {
        const IgnoreRule *r = &il->rules[i];
        if (r->dir_only && !is_dir) continue;
        bool matched = r->anchored ? glob_match(r->pat, rel_path) : glob_match(r->pat, basename);
        if (matched) ignored = !r->negated;
    }
    return ignored;
}

/* =========================================================================
 * Index Builder Data Structures
 * ========================================================================= */
#define CHUNK_TARGET_BYTES 16384

typedef struct {
    uint32_t  byte_off;
    uint32_t  byte_len;
    uint32_t  first_line;
    uint32_t  num_lines;
    uint32_t *trigrams;
    uint32_t  num_trigrams;
    uint64_t *idents;
    uint32_t  num_idents;
    uint32_t  class_mask;
    uint64_t  upper_bloom;
} BuildChunk;

typedef struct {
    char       *rel_path;
    uint16_t    path_len;
    uint16_t    dir_len;
    uint8_t     lang;
    uint32_t    size;
    uint32_t    comp_size;
    uint32_t    mtime_sec;
    uint32_t    mtime_nsec;
    uint8_t    *data;
    uint32_t   *line_starts;
    uint32_t    num_lines;
    RawSym     *syms;
    uint32_t    num_syms;
    BuildChunk *chunks;
    uint32_t    num_chunks;
    uint64_t    bigram_mask[16]; /* 1024 bits = 128 bytes per file (temporary during build) */
} BuildFile;

typedef struct {
    BuildFile *items;
    size_t count;
    size_t cap;
} FileVec;

static void walk_dir(const char *root, const char *rel, const IgnoreList *il, FileVec *fv) {
    char dirpath[PATH_MAX];
    if (rel[0]) snprintf(dirpath, sizeof(dirpath), "%s/%s", root, rel);
    else        snprintf(dirpath, sizeof(dirpath), "%s", root);

    DIR *d = opendir(dirpath);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        char child_rel[PATH_MAX];
        if (rel[0]) snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, name);
        else        snprintf(child_rel, sizeof(child_rel), "%s", name);

        bool is_dir = false;
        bool is_reg = false;
        if (de->d_type == DT_DIR) {
            is_dir = true;
        } else if (de->d_type == DT_REG) {
            is_reg = true;
        } else if (de->d_type == DT_UNKNOWN) {
            char full[PATH_MAX * 2];
            int n = snprintf(full, sizeof(full), "%s/%s", root, child_rel);
            if (n < 0 || (size_t)n >= sizeof(full)) continue;
            struct stat st;
            if (lstat(full, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) is_dir = true;
            else if (S_ISREG(st.st_mode)) is_reg = true;
            else continue;
        } else {
            continue; /* skip symlinks, sockets, fifos */
        }

        if (ignore_check(il, child_rel, name, is_dir)) continue;

        if (is_dir) {
            walk_dir(root, child_rel, il, fv);
        } else if (is_reg) {
            if (fv->count >= fv->cap) {
                fv->cap = fv->cap ? fv->cap * 2 : 1024;
                fv->items = (BuildFile *)realloc(fv->items, fv->cap * sizeof(BuildFile));
            }
            BuildFile *bf = &fv->items[fv->count++];
            memset(bf, 0, sizeof(*bf));
            size_t plen = strlen(child_rel);
            bf->rel_path = (char *)malloc(plen + 1);
            memcpy(bf->rel_path, child_rel, plen + 1);
            bf->path_len = (uint16_t)plen;
            const char *last_slash = strrchr(child_rel, '/');
            bf->dir_len = last_slash ? (uint16_t)(last_slash - child_rel + 1) : 0;
            bf->lang = blitz_detect_lang(child_rel, plen);
        }
    }
    closedir(d);
}

static int cmp_build_file(const void *a, const void *b) {
    const BuildFile *fa = (const BuildFile *)a;
    const BuildFile *fb = (const BuildFile *)b;
    return strcmp(fa->rel_path, fb->rel_path);
}

/* Worker thread: reads files, checks binary, builds line_starts, extracts symbols & unique trigrams */
typedef struct {
    const char *root;
    BuildFile  *files;
    size_t      count;
    size_t      next_idx;
} BuildCtx;

/* Fast per-thread trigram deduplicator using L1/L2-friendly stamped hash table */
#define TRI_LOCAL_BITS 14
#define TRI_LOCAL_SIZE (1U << TRI_LOCAL_BITS) /* 16384 entries = 64 KB */
#define TRI_LOCAL_MASK (TRI_LOCAL_SIZE - 1)

static void *build_worker(void *arg) {
    BuildCtx *ctx = (BuildCtx *)arg;
    uint32_t *tri_tbl = (uint32_t *)calloc(TRI_LOCAL_SIZE, sizeof(uint32_t));
    uint32_t *tri_gen = (uint32_t *)calloc(TRI_LOCAL_SIZE, sizeof(uint32_t));
    uint32_t *tri_out = (uint32_t *)malloc(65536 * sizeof(uint32_t));
    size_t tri_out_cap = 65536;
    uint64_t *id_htbl = (uint64_t *)calloc(4096, sizeof(uint64_t));
    uint32_t *id_hgen = (uint32_t *)calloc(4096, sizeof(uint32_t));
    uint64_t *id_out  = (uint64_t *)malloc(2048 * sizeof(uint64_t));
    size_t id_out_cap = 2048;
    uint32_t id_gen = 0;
    RawSym *sym_tmp = (RawSym *)malloc(4096 * sizeof(RawSym));
    uint32_t gen = 1;
    BlitzIoRing ioring;
    blitz_ioring_init(&ioring, 32);

    while (1) {
        size_t base_idx = __atomic_fetch_add(&ctx->next_idx, 16, __ATOMIC_RELAXED);
        if (base_idx >= ctx->count) break;
        size_t batch_n = ctx->count - base_idx;
        if (batch_n > 16) batch_n = 16;

        /* Upgrade 2: Batched Linux io_uring async reads (16 files / 1 kernel submit, pread fallback) */
        int bfds[16];
        void *bbufs[16];
        size_t bszs[16];
        ssize_t bres[16];
        int n_io = 0;
        int io_map[16];
        for (size_t bi = 0; bi < batch_n; bi++) {
            bfds[bi] = -1; bbufs[bi] = NULL; bszs[bi] = 0;
            BuildFile *bf = &ctx->files[base_idx + bi];
            char full[PATH_MAX];
            snprintf(full, sizeof(full), "%s/%s", ctx->root, bf->rel_path);
            int fd = open(full, O_RDONLY);
            if (fd < 0) continue;
            struct stat st;
            if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > MAX_FILE_SIZE) {
                close(fd); continue;
            }
            size_t sz = (size_t)st.st_size;
            bf->mtime_sec = (uint32_t)BLITZ_ST_MTIME_SEC(st);
            bf->mtime_nsec = (uint32_t)BLITZ_ST_MTIME_NSEC(st);
            uint8_t *buf = (uint8_t *)malloc(sz + 64);
            if (!buf) { close(fd); continue; }
            bfds[n_io] = fd;
            bbufs[n_io] = buf;
            bszs[n_io] = sz;
            bres[n_io] = 0;
            io_map[n_io] = (int)bi;
            n_io++;
        }
        if (n_io > 0) {
            blitz_ioring_read_batch(&ioring, bfds, bbufs, bszs, bres, n_io);
        }
        for (int ii = 0; ii < n_io; ii++) {
            int bi = io_map[ii];
            BuildFile *bf = &ctx->files[base_idx + (size_t)bi];
            int fd = bfds[ii];
            uint8_t *buf = (uint8_t *)bbufs[ii];
            size_t sz = bszs[ii];
            size_t got = bres[ii] > 0 ? (size_t)bres[ii] : 0;
            while (got < sz) {
                ssize_t r = pread(fd, buf + got, sz - got, (off_t)got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            close(fd);
            memset(buf + got, 0, 64); /* zero pad for safe AVX2 32B loads */
            sz = got;

        /* Skip binary files (multi-point head + middle + tail AVX2 NUL check) */
        if (simd_is_binary(buf, sz)) {
            free(buf);
            continue;
        }

        bf->data = buf;
        bf->size = (uint32_t)sz;

        /* AVX2 line indexing */
        uint32_t nl_cnt = simd_count_newlines(buf, sz);
        bf->line_starts = (uint32_t *)malloc((nl_cnt + 3) * sizeof(uint32_t));
        bf->num_lines = simd_index_lines(buf, sz, bf->line_starts);

        /* Symbol extraction */
        uint32_t nsym = blitz_extract_symbols(buf, sz, bf->lang, bf->line_starts, bf->num_lines, sym_tmp, 4096);
        if (nsym > 0) {
            bf->syms = (RawSym *)malloc(nsym * sizeof(RawSym));
            memcpy(bf->syms, sym_tmp, nsym * sizeof(RawSym));
            bf->num_syms = nsym;
        }

        /* Split file into line-aligned ~4KB chunks and extract unique case-folded trigrams per chunk */
        if (bf->num_lines > 0 && sz > 0) {
            /* Update file-level bigrams for 2-byte query pruning */
            if (sz >= 2) {
                uint8_t b0 = ascii_lower(buf[0]);
                for (size_t i = 1; i < sz; i++) {
                    uint8_t b1 = ascii_lower(buf[i]);
                    uint32_t bg = blitz_bigram_bucket(b0, b1);
                    bf->bigram_mask[bg >> 6] |= (1ULL << (bg & 63));
                    b0 = b1;
                }
            }

            uint32_t est_chunks = (uint32_t)(sz / CHUNK_TARGET_BYTES) + 2;
            bf->chunks = (BuildChunk *)calloc(est_chunks, sizeof(BuildChunk));
            uint32_t c_cap = est_chunks;
            uint32_t nc = 0;

            uint32_t ln = 0;
            while (ln < bf->num_lines) {
                uint32_t start_ln = ln;
                uint32_t start_off = bf->line_starts[start_ln];
                ln++;
                while (ln < bf->num_lines && (bf->line_starts[ln] - start_off) < CHUNK_TARGET_BYTES) {
                    ln++;
                }
                uint32_t end_off = bf->line_starts[ln];
                uint32_t clen = end_off - start_off;

                if (nc >= c_cap) {
                    c_cap *= 2;
                    bf->chunks = (BuildChunk *)realloc(bf->chunks, c_cap * sizeof(BuildChunk));
                }
                BuildChunk *bc = &bf->chunks[nc++];
                bc->byte_off = start_off;
                bc->byte_len = clen;
                bc->first_line = start_ln;
                bc->num_lines = ln - start_ln;
                bc->trigrams = NULL;
                bc->num_trigrams = 0;
                bc->class_mask = 0;
                bc->upper_bloom = 0;

                if (clen >= 3) {
                    const uint8_t *cbuf = buf + start_off;
                    bc->class_mask = blitz_chunk_class_mask(cbuf, clen);
                    bc->upper_bloom = blitz_upper_bloom_bits(cbuf, clen);
                    uint8_t c0 = ascii_lower(cbuf[0]);
                    uint8_t c1 = ascii_lower(cbuf[1]);
                    uint32_t ntri = 0;
                    gen++;
                    if (gen == 0) { memset(tri_gen, 0, TRI_LOCAL_SIZE * sizeof(uint32_t)); gen = 1; }

                    for (uint32_t i = 2; i < clen; i++) {
                        uint8_t c2 = ascii_lower(cbuf[i]);
                        uint32_t tri = (uint32_t)c0 | ((uint32_t)c1 << 8) | ((uint32_t)c2 << 16);
                        uint32_t h = (tri * 2654435761U) & TRI_LOCAL_MASK;
                        bool found = false;
                        uint32_t probes = 0;
                        while (probes < 64) {
                            if (tri_gen[h] != gen) {
                                tri_gen[h] = gen;
                                tri_tbl[h] = tri;
                                if (ntri >= tri_out_cap) {
                                    tri_out_cap *= 2;
                                    tri_out = (uint32_t *)realloc(tri_out, tri_out_cap * sizeof(uint32_t));
                                }
                                tri_out[ntri++] = tri;
                                found = true;
                                break;
                            }
                            if (tri_tbl[h] == tri) { found = true; break; }
                            h = (h + 1) & TRI_LOCAL_MASK;
                            probes++;
                        }
                        if (!found) {
                            if (ntri >= tri_out_cap) {
                                tri_out_cap *= 2;
                                tri_out = (uint32_t *)realloc(tri_out, tri_out_cap * sizeof(uint32_t));
                            }
                            tri_out[ntri++] = tri;
                        }
                        c0 = c1;
                        c1 = c2;
                    }
                    if (ntri > 0) {
                        bc->trigrams = (uint32_t *)malloc(ntri * sizeof(uint32_t));
                        memcpy(bc->trigrams, tri_out, ntri * sizeof(uint32_t));
                        bc->num_trigrams = ntri;
                    }
                }

                /* Extract ALL unique exact identifiers [A-Za-z_][A-Za-z0-9_]{2,63} in this chunk (no silent cap!) */
                id_gen++;
                if (id_gen == 0) { memset(id_hgen, 0, 4096 * sizeof(uint32_t)); id_gen = 1; }
                uint32_t nid = 0;
                uint32_t p = bc->byte_off;
                uint32_t p_end = bc->byte_off + bc->byte_len;
                while (p < p_end) {
                    uint8_t ch = buf[p];
                    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_') {
                        uint32_t st = p++;
                        while (p < p_end && is_word_char(buf[p])) p++;
                        uint32_t ilen = p - st;
                        if (ilen >= 3 && ilen <= 64) {
                            uint64_t ih = blitz_hash64(buf + st, ilen);
                            if (ih == 0) ih = 1;
                            uint32_t slot = (uint32_t)(ih & 4095U);
                            bool dup = false;
                            uint32_t probes = 0;
                            while (probes < 64 && id_hgen[slot] == id_gen) {
                                if (id_htbl[slot] == ih) { dup = true; break; }
                                slot = (slot + 1) & 4095U;
                                probes++;
                            }
                            if (!dup) {
                                if (probes < 64) {
                                    id_hgen[slot] = id_gen;
                                    id_htbl[slot] = ih;
                                }
                                if (nid >= id_out_cap) {
                                    id_out_cap *= 2;
                                    id_out = (uint64_t *)realloc(id_out, id_out_cap * sizeof(uint64_t));
                                }
                                id_out[nid++] = ih;
                            }
                        }
                    } else {
                        p++;
                    }
                }
                if (nid > 0) {
                    bc->idents = (uint64_t *)malloc(nid * sizeof(uint64_t));
                    memcpy(bc->idents, id_out, nid * sizeof(uint64_t));
                    bc->num_idents = nid;
                }
            }
            bf->num_chunks = nc;
        }
        /* BLZ8 Zero-Arena: free raw file buffer immediately after indexing!
         * Saves 100% of arena in /dev/shm AND 100% of source RAM during build! */
        free(bf->data);
        bf->data = NULL;
        bf->comp_size = 0;
        }
    }

    blitz_ioring_close(&ioring);
    free(tri_tbl);
    free(tri_gen);
    free(tri_out);
    free(id_htbl);
    free(id_hgen);
    free(id_out);
    free(sym_tmp);
    return NULL;
}

typedef struct {
    uint64_t hash;
    uint32_t cid;
    uint32_t fid;
} IdentPair;

static int cmp_ident_pair(const void *a, const void *b) {
    const IdentPair *pa = (const IdentPair *)a;
    const IdentPair *pb = (const IdentPair *)b;
    if (pa->hash != pb->hash) return (pa->hash < pb->hash) ? -1 : 1;
    if (pa->cid != pb->cid) return (pa->cid < pb->cid) ? -1 : 1;
    return 0;
}

typedef struct {
    uint32_t tri;
    uint32_t fid;
} TriPair;

static int cmp_tri_pair(const void *a, const void *b) {
    const TriPair *pa = (const TriPair *)a;
    const TriPair *pb = (const TriPair *)b;
    if (pa->tri != pb->tri) return (pa->tri < pb->tri) ? -1 : 1;
    if (pa->fid != pb->fid) return (pa->fid < pb->fid) ? -1 : 1;
    return 0;
}

/* O(N) 2-pass 12-bit LSD radix sort for TriPair (stable -> preserves monotonic cid!) */
static void radix_sort_tri_pairs(TriPair *a, size_t n) {
    if (n <= 64) { qsort(a, n, sizeof(TriPair), cmp_tri_pair); return; }
    TriPair *tmp = (TriPair *)malloc(n * sizeof(TriPair));
    if (!tmp) { qsort(a, n, sizeof(TriPair), cmp_tri_pair); return; }
    uint32_t cnt[4096];
    /* Pass 0: bits 0..11 */
    memset(cnt, 0, sizeof(cnt));
    for (size_t i = 0; i < n; i++) cnt[a[i].tri & 0xFFFU]++;
    uint32_t sum = 0;
    for (size_t b = 0; b < 4096; b++) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }
    for (size_t i = 0; i < n; i++) tmp[cnt[a[i].tri & 0xFFFU]++] = a[i];
    /* Pass 1: bits 12..23 */
    memset(cnt, 0, sizeof(cnt));
    for (size_t i = 0; i < n; i++) cnt[(tmp[i].tri >> 12) & 0xFFFU]++;
    sum = 0;
    for (size_t b = 0; b < 4096; b++) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }
    for (size_t i = 0; i < n; i++) a[cnt[(tmp[i].tri >> 12) & 0xFFFU]++] = tmp[i];
    free(tmp);
}

/* O(N) 6-pass 11-bit LSD radix sort for IdentPair (L1-resident 8KB histogram, stable!) */
static void radix_sort_ident_pairs(IdentPair *a, size_t n) {
    if (n <= 64) { qsort(a, n, sizeof(IdentPair), cmp_ident_pair); return; }
    IdentPair *tmp = (IdentPair *)malloc(n * sizeof(IdentPair));
    if (!tmp) { qsort(a, n, sizeof(IdentPair), cmp_ident_pair); return; }
    uint32_t cnt[2048];
    IdentPair *src = a, *dst = tmp;
    for (int pass = 0; pass < 6; pass++) {
        int shift = pass * 11;
        memset(cnt, 0, sizeof(cnt));
        for (size_t i = 0; i < n; i++) cnt[(src[i].hash >> shift) & 0x7FFU]++;
        uint32_t sum = 0;
        for (size_t b = 0; b < 2048; b++) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }
        for (size_t i = 0; i < n; i++) dst[cnt[(src[i].hash >> shift) & 0x7FFU]++] = src[i];
        IdentPair *sw = src; src = dst; dst = sw;
    }
    /* 6 passes (even) -> result is already back in `a`! */
    free(tmp);
}

typedef struct {
    IdentPair *ipairs;
    size_t ipi;
} IdentSortArg;

static void *ident_sort_thread(void *arg) {
    IdentSortArg *ia = (IdentSortArg *)arg;
    radix_sort_ident_pairs(ia->ipairs, ia->ipi);
    return NULL;
}

static int cmp_sym_by_hash(const void *a, const void *b) {
    const SymEntry *sa = (const SymEntry *)a;
    const SymEntry *sb = (const SymEntry *)b;
    if (sa->name_hash != sb->name_hash) return (sa->name_hash < sb->name_hash) ? -1 : 1;
    if (sa->file_id != sb->file_id) return (sa->file_id < sb->file_id) ? -1 : 1;
    if (sa->start_line != sb->start_line) return (sa->start_line < sb->start_line) ? -1 : 1;
    return 0;
}

bool blitz_build_index(const char *root, bool quiet) {
    (void)quiet;
    IgnoreList il = {0};
    char ig_path[PATH_MAX];
    snprintf(ig_path, sizeof(ig_path), "%s/.gitignore", root);
    ignore_load_file(&il, ig_path);
    snprintf(ig_path, sizeof(ig_path), "%s/.git/info/exclude", root);
    ignore_load_file(&il, ig_path);

    FileVec fv = {0};
    walk_dir(root, "", &il, &fv);
    free(il.rules);

    /* Sort files lexicographically by relative path */
    if (fv.count > 1) qsort(fv.items, fv.count, sizeof(BuildFile), cmp_build_file);

    /* Parallel read + SIMD line/trigram/symbol extraction */
    BuildCtx bctx = { .root = root, .files = fv.items, .count = fv.count, .next_idx = 0 };
    int nthreads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nthreads < 1) nthreads = 1;
    if (nthreads > 8) nthreads = 8;
    if (fv.count < 64) nthreads = 1;

    pthread_t th[8];
    for (int t = 0; t < nthreads; t++) pthread_create(&th[t], NULL, build_worker, &bctx);
    for (int t = 0; t < nthreads; t++) pthread_join(th[t], NULL);

    /* Compact out skipped/binary/unreadable files */
    size_t valid = 0;
    for (size_t i = 0; i < fv.count; i++) {
        if (fv.items[i].line_starts != NULL) {
            if (valid != i) fv.items[valid] = fv.items[i];
            valid++;
        } else {
            free(fv.items[i].rel_path);
        }
    }
    fv.count = valid;

    /* Aggregate sizes */
    uint32_t num_files = (uint32_t)fv.count;
    uint32_t num_chunks = 0;
    size_t paths_bytes = 0;
    uint32_t total_lines = 0;
    uint32_t total_syms = 0;
    size_t total_tri_pairs = 0;
    size_t total_ident_pairs = 0;
    uint64_t total_src_bytes = 0;

    for (uint32_t i = 0; i < num_files; i++) {
        BuildFile *bf = &fv.items[i];
        paths_bytes += bf->path_len + 1;
        /* BLZ8 Zero-Arena: arena_bytes stays 0 (reads directly from OS page cache via root_fd!) */
        total_lines += bf->num_lines + 1;
        total_syms += bf->num_syms;
        num_chunks += bf->num_chunks;
        for (uint32_t c = 0; c < bf->num_chunks; c++) {
            total_tri_pairs += bf->chunks[c].num_trigrams;
            total_ident_pairs += bf->chunks[c].num_idents;
        }
        total_src_bytes += bf->size;
    }

    /* BLZ8 Wave C: Pass 1 — Build ChunkEntry[] + IdentTable FIRST, freeing bc->idents immediately */
    ChunkEntry *chunk_entries = num_chunks ? (ChunkEntry *)malloc((size_t)num_chunks * sizeof(ChunkEntry)) : NULL;
    IdentPair *ipairs = total_ident_pairs ? (IdentPair *)malloc(total_ident_pairs * sizeof(IdentPair)) : NULL;
    size_t ipi = 0;
    uint32_t cid = 0;
    size_t tri_bucket_cnt[16];
    memset(tri_bucket_cnt, 0, sizeof(tri_bucket_cnt));
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        for (uint32_t c = 0; c < bf->num_chunks; c++) {
            BuildChunk *bc = &bf->chunks[c];
            chunk_entries[cid].file_id = fid;
            chunk_entries[cid].byte_off = bc->byte_off;
            chunk_entries[cid].byte_len = bc->byte_len;
            chunk_entries[cid].first_line = bc->first_line;
            chunk_entries[cid].num_lines = bc->num_lines;
            chunk_entries[cid].class_mask = bc->class_mask;
            chunk_entries[cid].upper_bloom = bc->upper_bloom;
            for (uint32_t k = 0; k < bc->num_trigrams; k++) {
                tri_bucket_cnt[(bc->trigrams[k] >> 20) & 0xFU]++;
            }
            for (uint32_t k = 0; k < bc->num_idents; k++) {
                ipairs[ipi].hash = bc->idents[k];
                ipairs[ipi].cid = cid;
                ipairs[ipi].fid = fid;
                ipi++;
            }
            free(bc->idents);
            bc->idents = NULL;
            cid++;
        }
    }
    if (ipi > 1) radix_sort_ident_pairs(ipairs, ipi);

    /* Build O(1) IdentSlot hash table + delta-varint chunk postings + file_df */
    uint32_t distinct_idents = 0;
    uint64_t prev_ih = 0;
    for (size_t i = 0; i < ipi; i++) {
        if (ipairs[i].hash != prev_ih) { distinct_idents++; prev_ih = ipairs[i].hash; }
    }
    uint32_t ident_cap = (uint32_t)(((uint64_t)distinct_idents * 118ULL) / 100ULL) + 16U;
    uint32_t ident_mask = ident_cap; /* BLZ8: Lemire fastrange32 capacity */
    IdentSlot *ident_table = (IdentSlot *)calloc(ident_cap, sizeof(IdentSlot));
    size_t ipost_cap = ipi * 2 + 1024;
    uint8_t *ipost_buf = (uint8_t *)malloc(ipost_cap);
    size_t ipost_len = 0;
    uint32_t *bp_tmp = (uint32_t *)malloc((size_t)(num_chunks + 64) * sizeof(uint32_t));

    size_t ii = 0;
    while (ii < ipi) {
        uint64_t ih = ipairs[ii].hash;
        size_t j = ii + 1;
        while (j < ipi && ipairs[j].hash == ih) j++;
        uint32_t df = (uint32_t)(j - ii);
        uint32_t fdf = 0, last_f = UINT32_MAX;
        for (size_t k = ii; k < j; k++) {
            if (ipairs[k].fid != last_f) { fdf++; last_f = ipairs[k].fid; }
        }
        uint32_t h = (uint32_t)(((uint64_t)(uint32_t)(ih ^ (ih >> 32)) * (uint64_t)ident_cap) >> 32);
        while (ident_table[h].hash != 0) { if (++h == ident_cap) h = 0; }
        ident_table[h].hash = ih;
        ident_table[h].df = df;
        ident_table[h].file_df = fdf;
        if (df == 1) {
            ident_table[h].post_off = ipairs[ii].cid;
            ident_table[h].post_len = 0;
        } else if (df == 2) {
            ident_table[h].post_off = ipairs[ii].cid;
            ident_table[h].post_len = ipairs[ii + 1].cid;
        } else {
            if (ipost_len + (size_t)df * 5 + 64 > ipost_cap) {
                ipost_cap = (ipost_len + (size_t)df * 5 + 1024) * 2;
                ipost_buf = (uint8_t *)realloc(ipost_buf, ipost_cap);
            }
            uint32_t start_off = (uint32_t)ipost_len;
            for (uint32_t k = 0; k < df; k++) bp_tmp[k] = ipairs[ii + k].cid;
            ipost_len += bp32_encode_sorted(bp_tmp, df, ipost_buf + ipost_len);
            ident_table[h].post_off = start_off;
            ident_table[h].post_len = (uint32_t)(ipost_len - start_off);
        }
        ii = j;
    }
    free(ipairs);
    /* Free per-chunk ident arrays immediately after Pass 1 to slash build peak RSS */
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        for (uint32_t c = 0; c < bf->num_chunks; c++) {
            free(bf->chunks[c].idents);
            bf->chunks[c].idents = NULL;
            bf->chunks[c].num_idents = 0;
        }
    }

    /* BLZ8 Wave C: Pass 2 — 16-Bucket Streaming Trigram Builder!
     * Processes 1/16th of trigrams at a time (cuts sort peak RAM by ~16x!).
     * First count exact distinct trigrams via 2MB bitset (16M bits = 2 MB fixed, exact!). */
    uint8_t *tri_seen = (uint8_t *)calloc(1U << 21, 1); /* 2^24 bits = 2 MB */
    uint32_t distinct_tris = 0;
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        for (uint32_t c = 0; c < bf->num_chunks; c++) {
            BuildChunk *bc = &bf->chunks[c];
            for (uint32_t k = 0; k < bc->num_trigrams; k++) {
                uint32_t t = bc->trigrams[k] & 0xFFFFFFU;
                if (!(tri_seen[t >> 3] & (uint8_t)(1U << (t & 7)))) {
                    tri_seen[t >> 3] |= (uint8_t)(1U << (t & 7));
                    distinct_tris++;
                }
            }
        }
    }
    free(tri_seen);

    /* Size trigram open-addressed hash table via Lemire fastrange32 (~85% load = 2x leaner!) */
    uint32_t tri_cap = (uint32_t)(((uint64_t)distinct_tris * 118ULL) / 100ULL) + 16U;
    uint32_t tri_mask = tri_cap; /* BLZ8: Lemire fastrange32 capacity */
    TriSlot *tri_table = (TriSlot *)calloc(tri_cap, sizeof(TriSlot));

    /* Hybrid 3-tier postings:
     *   df <= 3 -> INLINE inside 16B TriSlot (0 pointer chase!)
     *   df >= bitset_thresh -> RAW BITSET (O(1) bit test + AVX2 vpand!)
     *   else -> BP32 BIT-PACKED DELTA POSTINGS! */
    uint32_t chunk_bs_words = (num_chunks + 63) / 64;
    if (chunk_bs_words == 0) chunk_bs_words = 1;
    size_t bs_bytes = (size_t)chunk_bs_words * sizeof(uint64_t);
    uint32_t bitset_thresh = num_chunks / 10;
    if (bitset_thresh < 256) bitset_thresh = 256;

    size_t post_cap = total_tri_pairs / 5 + 4096;
    uint8_t *post_buf = (uint8_t *)malloc(post_cap);
    size_t post_len = 0;

    size_t bs_cap = 256 * bs_bytes;
    uint8_t *bs_buf = (uint8_t *)malloc(bs_cap);
    size_t bs_len = 0;

    for (uint32_t bkt = 0; bkt < 16U; bkt++) {
        size_t bcnt = tri_bucket_cnt[bkt];
        if (bcnt == 0) continue;
        TriPair *pairs = (TriPair *)malloc(bcnt * sizeof(TriPair));
        size_t pi = 0;
        uint32_t ccid = 0;
        for (uint32_t fid = 0; fid < num_files; fid++) {
            BuildFile *bf = &fv.items[fid];
            for (uint32_t c = 0; c < bf->num_chunks; c++) {
                BuildChunk *bc = &bf->chunks[c];
                for (uint32_t k = 0; k < bc->num_trigrams; k++) {
                    uint32_t t = bc->trigrams[k];
                    if (((t >> 20) & 0xFU) == bkt) {
                        pairs[pi].tri = t;
                        pairs[pi].fid = ccid;
                        pi++;
                    }
                }
                ccid++;
            }
        }
        if (pi > 1) radix_sort_tri_pairs(pairs, pi);

        size_t unique_pairs = 0;
        uint32_t prev_tri = 0xFFFFFFFFU, prev_fid = 0xFFFFFFFFU;
        for (size_t i = 0; i < pi; i++) {
            if (pairs[i].tri == prev_tri && pairs[i].fid == prev_fid) continue;
            prev_tri = pairs[i].tri;
            prev_fid = pairs[i].fid;
            pairs[unique_pairs++] = pairs[i];
        }

        size_t idx_p = 0;
        while (idx_p < unique_pairs) {
            uint32_t tri = pairs[idx_p].tri;
            size_t j = idx_p + 1;
            while (j < unique_pairs && pairs[j].tri == tri) j++;
            uint32_t df = (uint32_t)(j - idx_p);

            uint32_t h = (uint32_t)(((uint64_t)(tri * 2654435761U) * (uint64_t)tri_cap) >> 32);
            while (tri_table[h].key_tag != 0) { if (++h == tri_cap) h = 0; }

            if (df <= 3) {
                tri_table[h].key_tag = (tri & 0xFFFFFFU) | (df << 24);
                for (uint32_t k = 0; k < df; k++) {
                    tri_table[h].inline_cids[k] = pairs[idx_p + k].fid;
                }
            } else if (df >= bitset_thresh) {
                if (bs_len + bs_bytes > bs_cap) {
                    bs_cap = (bs_len + bs_bytes) * 2;
                    bs_buf = (uint8_t *)realloc(bs_buf, bs_cap);
                }
                uint64_t *dst = (uint64_t *)(bs_buf + bs_len);
                memset(dst, 0, bs_bytes);
                for (uint32_t k = 0; k < df; k++) {
                    uint32_t c = pairs[idx_p + k].fid;
                    dst[c >> 6] |= (1ULL << (c & 63));
                }
                tri_table[h].key_tag = (tri & 0xFFFFFFU) | (254U << 24);
                tri_table[h].ext.doc_freq = df;
                tri_table[h].ext.post_off = (uint32_t)bs_len;
                tri_table[h].ext.post_len = (uint32_t)bs_bytes;
                bs_len += bs_bytes;
            } else {
                if (post_len + df * 5 + 64 > post_cap) {
                    post_cap = (post_len + df * 5 + 64) * 2;
                    post_buf = (uint8_t *)realloc(post_buf, post_cap);
                }
                uint32_t start_off = (uint32_t)post_len;
                for (uint32_t k = 0; k < df; k++) bp_tmp[k] = pairs[idx_p + k].fid;
                post_len += bp32_encode_sorted(bp_tmp, df, post_buf + post_len);
                tri_table[h].key_tag = (tri & 0xFFFFFFU) | (255U << 24);
                tri_table[h].ext.doc_freq = df;
                tri_table[h].ext.post_off = start_off;
                tri_table[h].ext.post_len = (uint32_t)(post_len - start_off);
            }
            idx_p = j;
        }
        free(pairs);
    }
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        for (uint32_t c = 0; c < bf->num_chunks; c++) free(bf->chunks[c].trigrams);
        free(bf->chunks);
        bf->chunks = NULL;
    }
    free(bp_tmp);

    /* Build symbol tables */
    size_t sym_names_cap = total_syms * 24 + 64;
    char *sym_names = (char *)malloc(sym_names_cap);
    size_t sym_names_len = 0;
    SymEntry *syms_file = total_syms ? (SymEntry *)malloc(total_syms * sizeof(SymEntry)) : NULL;
    uint32_t *syms_by_file = (uint32_t *)malloc((num_files + 1) * sizeof(uint32_t));
    uint32_t si = 0;
    for (uint32_t fid = 0; fid < num_files; fid++) {
        syms_by_file[fid] = si;
        BuildFile *bf = &fv.items[fid];
        for (uint32_t k = 0; k < bf->num_syms; k++) {
            RawSym *rs = &bf->syms[k];
            if (sym_names_len + rs->name_len + 2 > sym_names_cap) {
                sym_names_cap = (sym_names_len + rs->name_len + 64) * 2;
                sym_names = (char *)realloc(sym_names, sym_names_cap);
            }
            uint32_t noff = (uint32_t)sym_names_len;
            memcpy(sym_names + sym_names_len, rs->name, rs->name_len + 1);
            sym_names_len += rs->name_len + 1;

            SymEntry *se = &syms_file[si++];
            se->name_hash = blitz_hash64(rs->name, rs->name_len);
            se->name_off = noff;
            se->name_len = rs->name_len;
            se->kind = rs->kind;
            se->pad = 0;
            se->file_id = fid;
            se->start_line = rs->start_line;
            se->end_line = rs->end_line;
            se->sig_off = rs->sig_off;
            se->sig_len = rs->sig_len;
            se->pad2 = 0;
        }
        free(bf->syms);
        bf->syms = NULL;
    }
    syms_by_file[num_files] = si;

    /* BLZ8 Deduplicated symbols: store compact uint32_t[num_syms] hash-sorted permutation instead of duplicating SymEntry[] */
    uint32_t *sym_hash_idx = total_syms ? (uint32_t *)malloc(total_syms * sizeof(uint32_t)) : NULL;
    if (total_syms && sym_hash_idx) {
        for (uint32_t i = 0; i < total_syms; i++) sym_hash_idx[i] = i;
        /* Sort permutation by (name_hash, file_id, start_line) using merge/qsort via inline static ctx */
        typedef struct { uint64_t h; uint32_t fid; uint32_t sl; uint32_t idx; } SymKey;
        SymKey *sk = (SymKey *)malloc(total_syms * sizeof(SymKey));
        if (sk) {
            for (uint32_t i = 0; i < total_syms; i++) {
                sk[i].h = syms_file[i].name_hash;
                sk[i].fid = syms_file[i].file_id;
                sk[i].sl = syms_file[i].start_line;
                sk[i].idx = i;
            }
            /* Simple radix/shell sort by (h, fid, sl) — zero global state, thread-safe, O(N log N) */
            for (size_t gap = total_syms >> 1; gap > 0; gap >>= 1) {
                for (size_t i = gap; i < total_syms; i++) {
                    SymKey tmp = sk[i];
                    size_t j = i;
                    while (j >= gap) {
                        const SymKey *p = &sk[j - gap];
                        bool gt = (p->h > tmp.h) || (p->h == tmp.h && (p->fid > tmp.fid || (p->fid == tmp.fid && p->sl > tmp.sl)));
                        if (!gt) break;
                        sk[j] = *p;
                        j -= gap;
                    }
                    sk[j] = tmp;
                }
            }
            for (uint32_t i = 0; i < total_syms; i++) sym_hash_idx[i] = sk[i].idx;
            free(sk);
        }
    }

    /* Build persisted CSR caller graph (sym_idx -> caller sym_idx[]) directly from IdentSlot + syms_file! */
    uint32_t *call_offsets = (uint32_t *)calloc(total_syms + 1, sizeof(uint32_t));
    size_t call_edges_cap = (size_t)total_syms * 4 + 64;
    uint32_t *call_edges = (uint32_t *)malloc(call_edges_cap * sizeof(uint32_t));
    uint32_t num_call_edges = 0;
    if (call_offsets && call_edges && total_syms > 0 && ident_cap > 0) {
        uint32_t *c_dec = (uint32_t *)malloc((num_chunks + 64) * sizeof(uint32_t));
        for (uint32_t s = 0; s < total_syms; s++) {
            call_offsets[s] = num_call_edges;
            const SymEntry *se = &syms_file[s];
            if (se->name_len < 3) continue;
            uint64_t ih = se->name_hash;
            if (ih == 0) continue;
            uint32_t sl = (uint32_t)(((uint64_t)((uint32_t)(ih ^ (ih >> 32))) * (uint64_t)ident_cap) >> 32);
            const IdentSlot *found = NULL;
            for (uint32_t pr = 0; pr < 128; pr++) {
                const IdentSlot *is = &ident_table[sl];
                if (is->hash == 0) break;
                if (is->hash == ih) { found = is; break; }
                if (++sl == ident_cap) sl = 0;
            }
            if (!found || found->df == 0 || found->df > 128) continue;
            uint32_t nc = 0;
            if (found->df == 1) {
                c_dec[nc++] = found->post_off;
            } else if (found->df == 2) {
                c_dec[nc++] = found->post_off;
                c_dec[nc++] = found->post_len;
            } else if (c_dec) {
                bp32_decode_sorted(ipost_buf + found->post_off, found->df, c_dec);
                nc = found->df;
            }
            uint32_t added[16];
            uint32_t nadd = 0;
            const char *sname = sym_names + se->name_off;
            for (uint32_t ci = 0; ci < nc && nadd < 16; ci++) {
                uint32_t cid = c_dec[ci];
                if (cid >= num_chunks) continue;
                const ChunkEntry *ch = &chunk_entries[cid];
                uint32_t c_s = ch->first_line + 1;
                uint32_t c_e = ch->first_line + ch->num_lines;
                uint32_t fs0 = syms_by_file[ch->file_id];
                uint32_t fs1 = syms_by_file[ch->file_id + 1];
                for (uint32_t cs = fs0; cs < fs1 && nadd < 16; cs++) {
                    if (cs == s) continue;
                    const SymEntry *ce = &syms_file[cs];
                    if (ce->start_line > c_e) break;
                    if (ce->end_line < c_s) continue;
                    if (ce->name_len == se->name_len && memcmp(sym_names + ce->name_off, sname, se->name_len) == 0) continue;
                    bool dup = false;
                    for (uint32_t k = 0; k < nadd; k++) if (added[k] == cs) { dup = true; break; }
                    if (!dup) added[nadd++] = cs;
                }
            }
            if (num_call_edges + nadd > call_edges_cap) {
                call_edges_cap = (num_call_edges + nadd) * 2 + 64;
                call_edges = (uint32_t *)realloc(call_edges, call_edges_cap * sizeof(uint32_t));
            }
            if (call_edges && nadd > 0) {
                memcpy(call_edges + num_call_edges, added, nadd * sizeof(uint32_t));
                num_call_edges += nadd;
            }
        }
        call_offsets[total_syms] = num_call_edges;
        free(c_dec);
    }

    /* Compute section offsets */
    uint32_t root_len = (uint32_t)strlen(root);
    uint32_t tomb_words = (num_files + 63) / 64;
    if (tomb_words == 0) tomb_words = 1;
    uint32_t bigram_words = tomb_words;

    BlitzHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = BLITZ_MAGIC;
    hdr.version = BLITZ_VERSION;
    hdr.generation = (uint64_t)time(NULL) * 1000000ULL + (uint64_t)getpid();
    hdr.root_hash = blitz_hash64(root, root_len);
    hdr.total_bytes = total_src_bytes;
    hdr.num_files = num_files;
    hdr.num_chunks = num_chunks;
    hdr.num_lines = total_lines;
    hdr.num_syms = total_syms;
    hdr.tri_mask = tri_mask;
    hdr.tri_count = distinct_tris;
    hdr.root_len = root_len;
    hdr.chunk_bitset_words = chunk_bs_words;
    hdr.bigram_words = bigram_words;
    hdr.ident_mask = ident_mask;
    hdr.ident_count = distinct_idents;
    hdr.num_call_edges = num_call_edges;
    hdr.reserved = BLITZ_HDR_LINES_COMP;

    /* Compute compressed 1-byte line-length stream + 64-line checkpoints size */
    size_t lines_comp_bytes = 0;
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        uint32_t nl = bf->num_lines;
        if (nl == 0) { lines_comp_bytes += 4; continue; }
        uint32_t n_ckpts = (nl + 63u) >> 6;
        size_t slen = 0;
        for (uint32_t i = 0; i < nl; i++) {
            uint32_t d = bf->line_starts[i + 1] - bf->line_starts[i];
            slen += (d < 255u) ? 1u : 5u;
        }
        lines_comp_bytes += (((size_t)n_ckpts * 8u + slen + 3u) & ~(size_t)3u);
    }

    size_t off = align_up(sizeof(BlitzHeader), 64);
    hdr.off_root = off;          off = align_up(off + root_len + 1, 64);
    hdr.off_files = off;         off = align_up(off + (size_t)num_files * sizeof(FileEntry), 64);
    hdr.off_chunks = off;        off = align_up(off + (size_t)num_chunks * sizeof(ChunkEntry), 64);
    hdr.off_paths = off;         off = align_up(off + paths_bytes + 1, 64);
    hdr.off_arena = off;         /* BLZ8 Zero-Arena: off_lines == off_arena! */
    hdr.off_lines = off;         off = align_up(off + lines_comp_bytes + 16, 64);
    hdr.off_tri_table = off;     off = align_up(off + (size_t)tri_cap * sizeof(TriSlot), 64);
    hdr.off_postings = off;      off = align_up(off + post_len + 16, 64);
    hdr.off_bitsets = off;       off = align_up(off + bs_len + 64, 64);
    hdr.off_ident_table = off;   off = align_up(off + (size_t)ident_cap * sizeof(IdentSlot), 64);
    hdr.off_ident_posts = off;   off = align_up(off + ipost_len + 16, 64);
    hdr.off_syms_by_hash = off;  off = align_up(off + (size_t)total_syms * sizeof(uint32_t), 64);
    hdr.off_syms_by_file = off;  off = align_up(off + (size_t)(num_files + 1) * sizeof(uint32_t), 64);
    hdr.off_syms_file = off;     off = align_up(off + (size_t)total_syms * sizeof(SymEntry), 64);
    hdr.off_sym_names = off;     off = align_up(off + sym_names_len + 1, 64);
    hdr.off_tombstones = off;    off = align_up(off + (size_t)tomb_words * sizeof(uint64_t), 64);
    hdr.off_bigrams = off;       off = align_up(off + (size_t)1024 * bigram_words * sizeof(uint64_t), 64);
    hdr.off_call_offsets = off;  off = align_up(off + (size_t)(total_syms + 1) * sizeof(uint32_t), 64);
    hdr.off_call_edges = off;    off = align_up(off + (size_t)(num_call_edges + 1) * sizeof(uint32_t), 64);
    hdr.file_size = off;

    /* Map new file in /dev/shm and populate directly (zero intermediate copy!) */
    char idx_path[256], delta_path[256], tmp_path[300];
    blitz_shm_paths(hdr.root_hash, idx_path, delta_path, NULL);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", idx_path, (int)getpid());

    int fd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(tri_table); free(post_buf); free(sym_names);
        free(syms_file); free(syms_by_file); free(sym_hash_idx);
        for (size_t i = 0; i < fv.count; i++) {
            free(fv.items[i].rel_path); free(fv.items[i].data); free(fv.items[i].line_starts);
        }
        free(fv.items);
        return false;
    }
    if (ftruncate(fd, (off_t)hdr.file_size) != 0) {
        close(fd); unlink(tmp_path);
        return false;
    }
    uint8_t *out = (uint8_t *)mmap(NULL, hdr.file_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (out == MAP_FAILED) { unlink(tmp_path); return false; }

    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + hdr.off_root, root, root_len + 1);

    FileEntry *fe_out = (FileEntry *)(out + hdr.off_files);
    char *paths_out = (char *)(out + hdr.off_paths);
    uint8_t *lines_out = (uint8_t *)(out + hdr.off_lines);
    uint64_t *bigrams_out = (uint64_t *)(out + hdr.off_bigrams);

    size_t p_off = 0;
    size_t l_off = 0;
    for (uint32_t fid = 0; fid < num_files; fid++) {
        BuildFile *bf = &fv.items[fid];
        fe_out[fid].path_off = (uint32_t)p_off;
        fe_out[fid].path_len = bf->path_len;
        fe_out[fid].lang = bf->lang;
        fe_out[fid].flags = 0;
        fe_out[fid].arena_off = 0;
        fe_out[fid].size = bf->size;
        fe_out[fid].line_off = (uint32_t)l_off;
        fe_out[fid].num_lines = bf->num_lines;
        fe_out[fid].mtime_sec = bf->mtime_sec;
        fe_out[fid].mtime_nsec = bf->mtime_nsec;
        fe_out[fid].dir_len = bf->dir_len;
        fe_out[fid].comp_size = 0;

        memcpy(paths_out + p_off, bf->rel_path, bf->path_len + 1);
        p_off += bf->path_len + 1;

        uint32_t nl = bf->num_lines;
        if (nl == 0) {
            memset(lines_out + l_off, 0, 4);
            l_off += 4;
        } else {
            uint32_t n_ckpts = (nl + 63u) >> 6;
            uint32_t *ckpt_byte = (uint32_t *)(lines_out + l_off);
            uint32_t *ckpt_str  = ckpt_byte + n_ckpts;
            uint8_t  *stream    = (uint8_t *)(ckpt_str + n_ckpts);
            uint32_t spos = 0;
            for (uint32_t i = 0; i < nl; i++) {
                if ((i & 63u) == 0) {
                    uint32_t k = i >> 6;
                    ckpt_byte[k] = bf->line_starts[i];
                    ckpt_str[k]  = spos;
                }
                uint32_t d = bf->line_starts[i + 1] - bf->line_starts[i];
                if (d < 255u) {
                    stream[spos++] = (uint8_t)d;
                } else {
                    stream[spos++] = 255u;
                    memcpy(stream + spos, &d, 4);
                    spos += 4;
                }
            }
            size_t fbytes = (((size_t)n_ckpts * 8u + spos + 3u) & ~(size_t)3u);
            l_off += fbytes;
        }

        /* Scatter file's bigram bits into [bucket * bigram_words + (fid>>6)] */
        uint32_t widx = fid >> 6;
        uint64_t wbit = 1ULL << (fid & 63);
        for (int w = 0; w < 16; w++) {
            uint64_t m = bf->bigram_mask[w];
            while (m) {
                int bit = __builtin_ctzll(m);
                uint32_t bucket = (uint32_t)(w * 64 + bit);
                bigrams_out[(size_t)bucket * bigram_words + widx] |= wbit;
                m &= m - 1;
            }
        }

        free(bf->rel_path);
        free(bf->data);
        free(bf->line_starts);
    }
    free(fv.items);

    if (num_chunks) memcpy(out + hdr.off_chunks, chunk_entries, (size_t)num_chunks * sizeof(ChunkEntry));
    /* Copy sections into mmap and free each heap buffer immediately to keep peak RSS low */
    memcpy(out + hdr.off_tri_table, tri_table, (size_t)tri_cap * sizeof(TriSlot));
    free(tri_table); tri_table = NULL;
    if (post_len) memcpy(out + hdr.off_postings, post_buf, post_len);
    free(post_buf); post_buf = NULL;
    if (bs_len) memcpy(out + hdr.off_bitsets, bs_buf, bs_len);
    free(bs_buf); bs_buf = NULL;
    memcpy(out + hdr.off_ident_table, ident_table, (size_t)ident_cap * sizeof(IdentSlot));
    free(ident_table); ident_table = NULL;
    if (ipost_len) memcpy(out + hdr.off_ident_posts, ipost_buf, ipost_len);
    free(ipost_buf); ipost_buf = NULL;
    if (total_syms) {
        memcpy(out + hdr.off_syms_by_hash, sym_hash_idx, (size_t)total_syms * sizeof(uint32_t));
        memcpy(out + hdr.off_syms_file, syms_file, (size_t)total_syms * sizeof(SymEntry));
    }
    memcpy(out + hdr.off_syms_by_file, syms_by_file, (size_t)(num_files + 1) * sizeof(uint32_t));
    if (sym_names_len) memcpy(out + hdr.off_sym_names, sym_names, sym_names_len);
    if (call_offsets) memcpy(out + hdr.off_call_offsets, call_offsets, (size_t)(total_syms + 1) * sizeof(uint32_t));
    if (call_edges && num_call_edges) memcpy(out + hdr.off_call_edges, call_edges, (size_t)num_call_edges * sizeof(uint32_t));

    free(chunk_entries); free(tri_table); free(post_buf); free(bs_buf);
    free(ident_table); free(ipost_buf); free(sym_names);
    free(syms_file); free(syms_by_file); free(sym_hash_idx);
    free(call_offsets); free(call_edges);

    munmap(out, hdr.file_size);

    /* Atomically publish new base index */
    if (rename(tmp_path, idx_path) != 0) {
        unlink(tmp_path);
        return false;
    }

    /* Reset delta region for this new base generation */
    size_t dsize = sizeof(DeltaRegion) + DELTA_ARENA_CAP;
    int dfd = open(delta_path, O_RDWR | O_CREAT, 0600);
    if (dfd >= 0) {
        if (ftruncate(dfd, (off_t)dsize) == 0) {
            DeltaRegion *dr = (DeltaRegion *)mmap(NULL, dsize, PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
            if (dr != MAP_FAILED) {
                dr->magic = DELTA_MAGIC;
                dr->updating = 0;
                dr->base_gen = hdr.generation;
                dr->count = 0;
                dr->arena_used = 0;
                dr->paths_used = 0;
                __atomic_fetch_add(&dr->gen, 1, __ATOMIC_RELEASE);
                munmap(dr, dsize);
            }
        }
        close(dfd);
    }

    return true;
}

/* =========================================================================
 * Persistent Zero-Copy Reader + FIONREAD Freshness Barrier
 * ========================================================================= */
void blitz_invalidate_cache(void) {
    if (g_idx.base_map && g_idx.base_map != MAP_FAILED) {
        munmap(g_idx.base_map, g_idx.base_size);
    }
    if (g_idx.delta_map && g_idx.delta_map != MAP_FAILED) {
        munmap(g_idx.delta_map, g_idx.delta_size);
    }
    if (g_idx.sock_fd >= 0) close(g_idx.sock_fd);
    if (g_idx.inotify_fd >= 0) close(g_idx.inotify_fd);
    if (g_idx.root_fd >= 0) close(g_idx.root_fd);
    memset(&g_idx, 0, sizeof(g_idx));
    g_idx.sock_fd = -1;
    g_idx.inotify_fd = -1;
    g_idx.root_fd = -1;
}

static bool map_base_index(BlitzIndex *idx) {
    int fd = open(idx->idx_path, O_RDWR);
    if (fd < 0) fd = open(idx->idx_path, O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(BlitzHeader)) {
        close(fd);
        return false;
    }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return false;
#ifdef MADV_HUGEPAGE
    if ((size_t)st.st_size >= (2U << 20)) {
        (void)madvise(m, (size_t)st.st_size, MADV_HUGEPAGE);
    }
#endif

    const BlitzHeader *h = (const BlitzHeader *)m;
    if (h->magic != BLITZ_MAGIC || h->version != BLITZ_VERSION || h->file_size != (uint64_t)st.st_size) {
        munmap(m, (size_t)st.st_size);
        return false;
    }

    if (idx->base_map && idx->base_map != MAP_FAILED) {
        munmap(idx->base_map, idx->base_size);
    }
    idx->base_map = m;
    idx->base_size = (size_t)st.st_size;
    idx->hdr = h;

    const uint8_t *b = (const uint8_t *)m;
    idx->files        = (const FileEntry *)(b + h->off_files);
    idx->chunks       = (const ChunkEntry *)(b + h->off_chunks);
    idx->paths        = (const char *)(b + h->off_paths);
    idx->arena        = b + h->off_arena;
    idx->lines        = (const uint32_t *)(b + h->off_lines);
    idx->tri_table    = (const TriSlot *)(b + h->off_tri_table);
    idx->postings     = b + h->off_postings;
    idx->bitsets      = (const uint64_t *)(b + h->off_bitsets);
    idx->ident_table  = (const IdentSlot *)(b + h->off_ident_table);
    idx->ident_posts  = b + h->off_ident_posts;
    idx->sym_hash_idx = (const uint32_t *)(b + h->off_syms_by_hash);
    idx->syms_by_file = (const uint32_t *)(b + h->off_syms_by_file);
    idx->syms_file    = (const SymEntry *)(b + h->off_syms_file);
    idx->sym_names    = (const char *)(b + h->off_sym_names);
    idx->tombstones   = (uint64_t *)(b + h->off_tombstones);
    idx->bigrams      = (const uint64_t *)(b + h->off_bigrams);
    idx->call_offsets = h->off_call_offsets ? (const uint32_t *)(b + h->off_call_offsets) : NULL;
    idx->call_edges   = h->off_call_edges   ? (const uint32_t *)(b + h->off_call_edges)   : NULL;
    if (idx->root_fd < 0 && idx->root[0]) {
        idx->root_fd = open(idx->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    return true;
}

static void map_delta(BlitzIndex *idx) {
    if (idx->delta_map && idx->delta_map != MAP_FAILED) return;
    int fd = open(idx->delta_path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(DeltaRegion)) {
        void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            idx->delta_map = m;
            idx->delta_size = (size_t)st.st_size;
            idx->delta = (DeltaRegion *)m;
        }
    }
    close(fd);
}

static void connect_daemon(BlitzIndex *idx) {
    if (idx->sock_fd >= 0) return;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, idx->sock_path, sizeof(addr.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        return;
    }

    /* Receive inotify_fd via SCM_RIGHTS for 0.3us FIONREAD barrier */
    char dummy = 0;
    struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    struct timeval tv = { .tv_sec = 0, .tv_usec = 50000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t r = recvmsg(s, &msg, 0);
    if (r > 0) {
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int ifd = -1;
            memcpy(&ifd, CMSG_DATA(cm), sizeof(int));
            idx->inotify_fd = ifd;
            idx->sock_fd = s;
            return;
        }
    }
    close(s);
}

static void ensure_fresh(BlitzIndex *idx) {
    if (idx->sock_fd < 0) {
        connect_daemon(idx);
    }
    if (idx->sock_fd >= 0 && idx->inotify_fd >= 0) {
        int pending = 0;
        bool need_sync = false;
        if (ioctl(idx->inotify_fd, FIONREAD, &pending) == 0 && pending > 0) {
            need_sync = true;
        }
        if (idx->delta && __atomic_load_n(&idx->delta->updating, __ATOMIC_ACQUIRE) != 0) {
            need_sync = true;
        }
        if (need_sync) {
            char req = 'S', rep = 0;
            if (write(idx->sock_fd, &req, 1) == 1 && read(idx->sock_fd, &rep, 1) == 1 && rep == 'K') {
                /* Check if daemon compacted a brand new base index */
                if (idx->delta && idx->delta->base_gen != idx->hdr->generation) {
                    map_base_index(idx);
                }
            } else {
                /* Daemon died; close and reconnect later */
                close(idx->sock_fd); idx->sock_fd = -1;
                close(idx->inotify_fd); idx->inotify_fd = -1;
            }
        } else if (idx->delta && idx->delta->base_gen != idx->hdr->generation) {
            map_base_index(idx);
        }
    }
}

static pthread_mutex_t g_idx_mu = PTHREAD_MUTEX_INITIALIZER;

BlitzIndex *blitz_get_index(const char *root, bool auto_build) {
    pthread_mutex_lock(&g_idx_mu);
    static bool init_done = false;
    if (!init_done) {
        g_idx.sock_fd = -1;
        g_idx.inotify_fd = -1;
        g_idx.root_fd = -1;
        init_done = true;
    }

    uint64_t rh = blitz_hash64(root, strlen(root));
    if (g_idx.loaded && g_idx.root_hash == rh) {
        ensure_fresh(&g_idx);
        pthread_mutex_unlock(&g_idx_mu);
        return &g_idx;
    }

    blitz_invalidate_cache();
    strncpy(g_idx.root, root, sizeof(g_idx.root) - 1);
    g_idx.root_hash = rh;
    blitz_shm_paths(rh, g_idx.idx_path, g_idx.delta_path, g_idx.sock_path);

    if (!map_base_index(&g_idx)) {
        if (!auto_build) { pthread_mutex_unlock(&g_idx_mu); return NULL; }
        if (!blitz_build_index(root, true)) { pthread_mutex_unlock(&g_idx_mu); return NULL; }
        if (!map_base_index(&g_idx)) { pthread_mutex_unlock(&g_idx_mu); return NULL; }
        blitz_spawn_daemon(root, rh);
    } else {
        /* Ensure daemon is running if socket doesn't respond */
        connect_daemon(&g_idx);
        if (g_idx.sock_fd < 0 && auto_build) {
            blitz_spawn_daemon(root, rh);
            connect_daemon(&g_idx);
        }
    }

    map_delta(&g_idx);
    g_idx.loaded = true;
    ensure_fresh(&g_idx);
    pthread_mutex_unlock(&g_idx_mu);
    return &g_idx;
}

/* =========================================================================
 * Query Planner: Rare-First Trigram Intersection + Bigram Fallback
 * ========================================================================= */
typedef struct {
    const TriSlot *slot;
    uint32_t df;
} TriCand;

static uint32_t slot_df(const TriSlot *s) {
    uint32_t tag = s->key_tag >> 24;
    return (tag <= 3) ? tag : s->ext.doc_freq;
}

static uint32_t decode_slot(const BlitzIndex *idx, const TriSlot *s, uint32_t *out) {
    uint32_t tag = s->key_tag >> 24;
    if (tag <= 3) {
        for (uint32_t i = 0; i < tag; i++) out[i] = s->inline_cids[i];
        return tag;
    }
    if (tag == 254) {
        const uint64_t *bits = (const uint64_t *)((const uint8_t *)idx->bitsets + s->ext.post_off);
        uint32_t words = idx->hdr->chunk_bitset_words;
        uint32_t n = 0;
        for (uint32_t w = 0; w < words; w++) {
            uint64_t m = bits[w];
            while (m) {
                out[n++] = (w << 6) + (uint32_t)__builtin_ctzll(m);
                m &= m - 1;
            }
        }
        return n;
    }
    bp32_decode_sorted(idx->postings + s->ext.post_off, s->ext.doc_freq, out);
    return s->ext.doc_freq;
}

int32_t blitz_query_ident_chunks(const BlitzIndex *idx, const char *name, size_t len,
                                 uint32_t file_lo, uint32_t file_hi, uint32_t *out_cids) {
    const IdentSlot *sl = blitz_ident_lookup(idx, name, len);
    if (!sl || sl->df == 0) return 0;
    uint32_t out_n = 0;
    if (sl->df <= 2) {
        uint32_t tmp[2] = { sl->post_off, sl->post_len };
        for (uint32_t i = 0; i < sl->df; i++) {
            uint32_t fid = idx->chunks[tmp[i]].file_id;
            if (fid >= file_lo && fid < file_hi && !blitz_is_tombstoned(idx, fid)) {
                out_cids[out_n++] = tmp[i];
            }
        }
        return (int32_t)out_n;
    }
    uint32_t stack_ids[256];
    uint32_t *ids = (sl->df <= 256) ? stack_ids : (uint32_t *)malloc(sl->df * sizeof(uint32_t));
    bp32_decode_sorted(idx->ident_posts + sl->post_off, sl->df, ids);
    for (uint32_t i = 0; i < sl->df; i++) {
        uint32_t cid = ids[i];
        uint32_t fid = idx->chunks[cid].file_id;
        if (fid >= file_lo && fid < file_hi && !blitz_is_tombstoned(idx, fid)) {
            out_cids[out_n++] = cid;
        }
    }
    if (ids != stack_ids) free(ids);
    return (int32_t)out_n;
}

static uint32_t blitz_required_class_mask(const BlitzPattern *pat) {
    if (!pat || pat->is_literal || pat->ignore_case || !pat->raw_lit[0]) return 0;
    const char *p = pat->raw_lit;
    /* Only apply when there is no alternation (sound necessary condition) */
    if (strchr(p, '|')) return 0;
    uint32_t req = 0;
    if (strstr(p, "[0-9]{4}-[0-9]{2}") || strstr(p, "\\d{4}-\\d{2}"))
        req |= BLITZ_CM_DATE_ISO | BLITZ_CM_DIGIT4 | BLITZ_CM_DIGIT2;
    else if (strstr(p, "[0-9]{4") || strstr(p, "\\d{4"))
        req |= BLITZ_CM_DIGIT4 | BLITZ_CM_DIGIT2;
    else if (strstr(p, "[0-9]{2") || strstr(p, "[0-9]{3") || strstr(p, "\\d{2") || strstr(p, "\\d{3"))
        req |= BLITZ_CM_DIGIT2;
    if (strstr(p, "[A-Z_]{4") || strstr(p, "[A-Z_]{5") || strstr(p, "[A-Z_]{6") ||
        strstr(p, "[A-Z_]{7") || strstr(p, "[A-Z_]{8") || strstr(p, "[A-Z]{4") || strstr(p, "[A-Z]{5"))
        req |= BLITZ_CM_UPPER4;
    if (strstr(p, "[0-9a-f]{8") || strstr(p, "[0-9A-Fa-f]{8") || strstr(p, "[0-9a-fA-F]{8"))
        req |= BLITZ_CM_HEX8;
    return req;
}

int32_t blitz_query_chunks(const BlitzIndex *idx, const BlitzPattern *pat,
                           uint32_t file_lo, uint32_t file_hi,
                           uint32_t *out_cids) {
    uint32_t nc = idx->hdr->num_chunks;
    if (nc == 0 || file_lo >= file_hi) return 0;
    if (pat->num_branches <= 0) {
        uint32_t req_cm = blitz_required_class_mask(pat);
        if (req_cm == 0) return -1;
        uint32_t out_n = 0;
        for (uint32_t c = 0; c < nc; c++) {
            const ChunkEntry *ce = &idx->chunks[c];
            if ((ce->class_mask & req_cm) != req_cm) continue;
            if (ce->file_id >= file_lo && ce->file_id < file_hi && !blitz_is_tombstoned(idx, ce->file_id)) {
                out_cids[out_n++] = c;
            }
        }
        return (int32_t)out_n;
    }

    /* ULTRA-FAST O(1) EXACT-IDENTIFIER PATH: 1 hash probe (~15ns), ZERO trigram intersection! */
    if (pat->is_literal && pat->is_ident && pat->whole_word && !pat->ignore_case) {
        return blitz_query_ident_chunks(idx, pat->raw_lit, pat->raw_lit_len, file_lo, file_hi, out_cids);
    }

    static _Thread_local uint32_t *scratch_a = NULL;
    static _Thread_local uint32_t *scratch_b = NULL;
    static _Thread_local uint32_t *scratch_u = NULL;
    static _Thread_local uint32_t scratch_cap = 0;
    if (nc > scratch_cap) {
        scratch_cap = nc + 1024;
        scratch_a = (uint32_t *)realloc(scratch_a, scratch_cap * sizeof(uint32_t));
        scratch_b = (uint32_t *)realloc(scratch_b, scratch_cap * sizeof(uint32_t));
        scratch_u = (uint32_t *)realloc(scratch_u, scratch_cap * sizeof(uint32_t));
    }

    uint32_t union_cnt = 0;
    for (int br = 0; br < pat->num_branches; br++) {
        const LitBranch *b = &pat->branches[br];

        /* Collect ALL unique trigrams across all literals in this branch (up to 64)! */
        TriCand cands[64];
        int ncands = 0;
        bool has_tri = false;
        bool impossible = false;

        for (int li = 0; li < b->count && !impossible; li++) {
            const char *s = b->lits[li];
            size_t slen = b->lens[li];
            if (slen < 3) continue;
            has_tri = true;
            for (size_t i = 0; i + 2 < slen; i++) {
                uint32_t tri = (uint32_t)ascii_lower((uint8_t)s[i]) |
                               ((uint32_t)ascii_lower((uint8_t)s[i + 1]) << 8) |
                               ((uint32_t)ascii_lower((uint8_t)s[i + 2]) << 16);
                const TriSlot *sl = blitz_tri_lookup(idx, tri);
                if (!sl) {
                    impossible = true;
                    break;
                }
                bool dup = false;
                for (int k = 0; k < ncands; k++) {
                    if (cands[k].slot == sl) { dup = true; break; }
                }
                if (dup || ncands >= 64) continue;
                uint32_t df = slot_df(sl);
                int pos = ncands++;
                while (pos > 0 && df < cands[pos - 1].df) {
                    cands[pos] = cands[pos - 1];
                    pos--;
                }
                cands[pos].slot = sl;
                cands[pos].df = df;
            }
        }

        if (impossible) continue; /* 0 matches for this branch in ~50ns! */

        uint32_t br_cnt = 0;
        if (has_tri && ncands > 0) {
            /* If ALL trigrams are dense bitsets (tag 254), AVX2 256-bit vpand 4 words (256 chunks) at a time! */
            if ((cands[0].slot->key_tag >> 24) == 254) {
                uint32_t words = idx->hdr->chunk_bitset_words;
                const uint64_t *ptrs[64];
                int nbs = 0;
                for (int k = 0; k < ncands; k++) {
                    if ((cands[k].slot->key_tag >> 24) == 254) {
                        ptrs[nbs++] = (const uint64_t *)((const uint8_t *)idx->bitsets + cands[k].slot->ext.post_off);
                    }
                }
                uint32_t w = 0;
#ifdef __AVX2__
                for (; w + 4 <= words; w += 4) {
                    __m256i v = _mm256_loadu_si256((const __m256i *)(ptrs[0] + w));
                    for (int k = 1; k < nbs; k++) {
                        v = _mm256_and_si256(v, _mm256_loadu_si256((const __m256i *)(ptrs[k] + w)));
                        if (_mm256_testz_si256(v, v)) goto next_vec;
                    }
                    if (!_mm256_testz_si256(v, v)) {
                        uint64_t lanes[4];
                        _mm256_storeu_si256((__m256i *)lanes, v);
                        for (int l = 0; l < 4; l++) {
                            uint64_t m = lanes[l];
                            while (m) {
                                scratch_a[br_cnt++] = ((w + (uint32_t)l) << 6) + (uint32_t)__builtin_ctzll(m);
                                m &= m - 1;
                            }
                        }
                    }
                next_vec:;
                }
#endif
                for (; w < words; w++) {
                    uint64_t m = ptrs[0][w];
                    for (int k = 1; k < nbs && m != 0; k++) m &= ptrs[k][w];
                    while (m) {
                        scratch_a[br_cnt++] = (w << 6) + (uint32_t)__builtin_ctzll(m);
                        m &= m - 1;
                    }
                }
            } else {
                /* Start from rarest trigram (inline or varint) and intersect ALL remaining trigrams! */
                br_cnt = decode_slot(idx, cands[0].slot, scratch_a);
                for (int k = 1; k < ncands && br_cnt > 0; k++) {
                    uint32_t tag = cands[k].slot->key_tag >> 24;
                    if (tag == 254) {
                        /* O(1) bitset filter: ZERO varint decoding! ~5ns! */
                        const uint64_t *bits = (const uint64_t *)((const uint8_t *)idx->bitsets + cands[k].slot->ext.post_off);
                        uint32_t out_n = 0;
                        for (uint32_t i = 0; i < br_cnt; i++) {
                            uint32_t c = scratch_a[i];
                            if (bits[c >> 6] & (1ULL << (c & 63))) scratch_a[out_n++] = c;
                        }
                        br_cnt = out_n;
                    } else {
                        uint32_t nb = decode_slot(idx, cands[k].slot, scratch_b);
                        br_cnt = intersect_sorted_u32(scratch_a, br_cnt, scratch_b, nb, scratch_a);
                    }
                }
            }
        } else {
            /* 2-byte literal: filter via 12-bit file bigram bitset, then expand to chunks */
            uint32_t bw = idx->hdr->bigram_words;
            const uint64_t *bits = NULL;
            for (int li = 0; li < b->count; li++) {
                if (b->lens[li] < 2) continue;
                uint32_t bucket = blitz_bigram_bucket(
                    ascii_lower((uint8_t)b->lits[li][0]),
                    ascii_lower((uint8_t)b->lits[li][1]));
                bits = idx->bigrams + (size_t)bucket * bw;
                break;
            }
            if (!bits) return -1;
            for (uint32_t c = 0; c < nc; c++) {
                uint32_t fid = idx->chunks[c].file_id;
                if (fid >= file_lo && fid < file_hi && (bits[fid >> 6] & (1ULL << (fid & 63)))) {
                    scratch_a[br_cnt++] = c;
                }
            }
        }

        if (pat->num_branches == 1) {
            uint32_t out_n = 0;
            for (uint32_t i = 0; i < br_cnt; i++) {
                uint32_t c = scratch_a[i];
                uint32_t fid = idx->chunks[c].file_id;
                if (fid >= file_lo && fid < file_hi && !blitz_is_tombstoned(idx, fid)) {
                    out_cids[out_n++] = c;
                }
            }
            return (int32_t)out_n;
        }

        uint32_t i = 0, j = 0, k = 0;
        while (i < union_cnt && j < br_cnt) {
            if (scratch_u[i] == scratch_a[j]) { out_cids[k++] = scratch_u[i++]; j++; }
            else if (scratch_u[i] < scratch_a[j]) { out_cids[k++] = scratch_u[i++]; }
            else { out_cids[k++] = scratch_a[j++]; }
        }
        while (i < union_cnt) out_cids[k++] = scratch_u[i++];
        while (j < br_cnt) out_cids[k++] = scratch_a[j++];
        memcpy(scratch_u, out_cids, k * sizeof(uint32_t));
        union_cnt = k;
    }

    uint32_t out_n = 0;
    for (uint32_t i = 0; i < union_cnt; i++) {
        uint32_t c = scratch_u[i];
        uint32_t fid = idx->chunks[c].file_id;
        if (fid >= file_lo && fid < file_hi && !blitz_is_tombstoned(idx, fid)) {
            out_cids[out_n++] = c;
        }
    }
    return (int32_t)out_n;
}

/* =========================================================================
 * O(log F) Path & Line & Symbol Lookups
 * ========================================================================= */
void blitz_path_prefix_range(const BlitzIndex *idx, const char *prefix, size_t plen,
                             uint32_t *lo_out, uint32_t *hi_out) {
    uint32_t nf = idx->hdr->num_files;
    if (plen == 0 || nf == 0) { *lo_out = 0; *hi_out = nf; return; }

    /* Lower bound */
    uint32_t lo = 0, hi = nf;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const char *p = idx->paths + idx->files[mid].path_off;
        if (strncmp(p, prefix, plen) < 0) lo = mid + 1;
        else hi = mid;
    }
    *lo_out = lo;

    /* Upper bound */
    hi = nf;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const char *p = idx->paths + idx->files[mid].path_off;
        if (strncmp(p, prefix, plen) <= 0) lo = mid + 1;
        else hi = mid;
    }
    *hi_out = lo;
}

int32_t blitz_find_file(const BlitzIndex *idx, const char *rel_path) {
    uint32_t lo = 0, hi = idx->hdr->num_files;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        int c = strcmp(idx->paths + idx->files[mid].path_off, rel_path);
        if (c == 0) return (int32_t)mid;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

uint32_t blitz_offset_to_line(const uint32_t *line_starts, uint32_t num_lines, uint32_t byte_off) {
    uint32_t lo = 0, hi = num_lines;
    while (lo + 1 < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (line_starts[mid] <= byte_off) lo = mid;
        else hi = mid;
    }
    return lo;
}

const SymEntry *blitz_enclosing_sym(const BlitzIndex *idx, uint32_t fid, uint32_t line_1) {
    uint32_t lo = idx->syms_by_file[fid];
    uint32_t hi = idx->syms_by_file[fid + 1];
    const SymEntry *best = NULL;
    for (uint32_t i = lo; i < hi; i++) {
        const SymEntry *s = &idx->syms_file[i];
        if (s->start_line <= line_1 && line_1 <= s->end_line) {
            /* Prefer innermost (smallest span) */
            if (!best || (s->end_line - s->start_line) <= (best->end_line - best->start_line)) {
                best = s;
            }
        }
    }
    return best;
}
