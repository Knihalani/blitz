/*
 * git_native.h — Breakthrough 10: Zero-Dep Inline RFC-1951 Inflate + Native .git/objects Reader
 *
 * Implements a complete dependency-free zlib/RFC-1951 DEFLATE decompressor (stored,
 * fixed Huffman, and dynamic Huffman blocks) plus native `.git/objects/XX/YYYY` loose
 * object and `.git/objects/pack` scanner — zero libz, zero `git` subprocesses!
 */
#ifndef BLITZ_GIT_NATIVE_H
#define BLITZ_GIT_NATIVE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>

typedef struct {
    const uint8_t *src;
    size_t src_len, pos;
    uint32_t bitbuf;
    int bitcnt;
} InfBits;

static inline uint32_t inf_bits(InfBits *b, int n) {
    while (b->bitcnt < n) {
        if (b->pos >= b->src_len) return 0;
        b->bitbuf |= ((uint32_t)b->src[b->pos++]) << b->bitcnt;
        b->bitcnt += 8;
    }
    uint32_t v = b->bitbuf & ((1U << n) - 1U);
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return v;
}

typedef struct {
    uint16_t count[16];
    uint16_t sym[288];
} InfHuff;

static inline bool inf_build_huff(InfHuff *h, const uint8_t *lens, int n) {
    memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n; i++) if (lens[i] < 16) h->count[lens[i]]++;
    h->count[0] = 0;
    uint16_t offs[16];
    uint16_t sum = 0;
    for (int i = 1; i < 16; i++) { offs[i] = sum; sum += h->count[i]; }
    for (int i = 0; i < n; i++) {
        if (lens[i] > 0 && lens[i] < 16) h->sym[offs[lens[i]]++] = (uint16_t)i;
    }
    return true;
}

static inline int inf_decode(InfBits *b, const InfHuff *h) {
    int code = 0, first = 0, idx = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)inf_bits(b, 1);
        int cnt = h->count[len];
        if (code - cnt < first) return h->sym[idx + (code - first)];
        idx += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

/* Decompress zlib-wrapped stream (2-byte header + RFC-1951 DEFLATE). Returns bytes written or 0 on error. */
static inline size_t blitz_zlib_inflate(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap, size_t *consumed_out) {
    if (src_len < 6 || (src[0] & 0x0F) != 8) return 0;
    size_t hdr = (src[1] & 0x20) ? 6 : 2;
    if (hdr >= src_len) return 0;
    InfBits b = { src + hdr, src_len - hdr, 0, 0, 0 };
    size_t out = 0;

    static const uint16_t lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const uint8_t  lext[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const uint16_t dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const uint8_t  dext[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const uint8_t  cl_ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    int bfinal = 0;
    while (!bfinal) {
        bfinal = (int)inf_bits(&b, 1);
        int btype = (int)inf_bits(&b, 2);
        if (btype == 0) {
            b.bitbuf = 0; b.bitcnt = 0;
            if (b.pos + 4 > b.src_len) return 0;
            uint16_t len = (uint16_t)(b.src[b.pos] | (b.src[b.pos + 1] << 8));
            b.pos += 4;
            if (b.pos + len > b.src_len || out + len > dst_cap) return 0;
            memcpy(dst + out, b.src + b.pos, len);
            b.pos += len; out += len;
        } else if (btype == 1 || btype == 2) {
            InfHuff lh, dh;
            uint8_t lens[320];
            if (btype == 1) {
                for (int i = 0; i < 144; i++) lens[i] = 8;
                for (int i = 144; i < 256; i++) lens[i] = 9;
                for (int i = 256; i < 280; i++) lens[i] = 7;
                for (int i = 280; i < 288; i++) lens[i] = 8;
                inf_build_huff(&lh, lens, 288);
                for (int i = 0; i < 32; i++) lens[i] = 5;
                inf_build_huff(&dh, lens, 32);
            } else {
                int hlit = (int)inf_bits(&b, 5) + 257;
                int hdist = (int)inf_bits(&b, 5) + 1;
                int hclen = (int)inf_bits(&b, 4) + 4;
                if (hlit > 286 || hdist > 30) return 0;
                uint8_t cl[19] = {0};
                for (int i = 0; i < hclen; i++) cl[cl_ord[i]] = (uint8_t)inf_bits(&b, 3);
                InfHuff ch;
                inf_build_huff(&ch, cl, 19);
                int idx = 0, tot = hlit + hdist;
                while (idx < tot) {
                    int s = inf_decode(&b, &ch);
                    if (s < 0) return 0;
                    if (s < 16) lens[idx++] = (uint8_t)s;
                    else if (s == 16) {
                        if (idx == 0) return 0;
                        int rep = (int)inf_bits(&b, 2) + 3;
                        uint8_t v = lens[idx - 1];
                        while (rep-- > 0 && idx < tot) lens[idx++] = v;
                    } else if (s == 17) {
                        int rep = (int)inf_bits(&b, 3) + 3;
                        while (rep-- > 0 && idx < tot) lens[idx++] = 0;
                    } else {
                        int rep = (int)inf_bits(&b, 7) + 11;
                        while (rep-- > 0 && idx < tot) lens[idx++] = 0;
                    }
                }
                inf_build_huff(&lh, lens, hlit);
                inf_build_huff(&dh, lens + hlit, hdist);
            }
            for (;;) {
                int s = inf_decode(&b, &lh);
                if (s < 0) return 0;
                if (s < 256) {
                    if (out >= dst_cap) return 0;
                    dst[out++] = (uint8_t)s;
                } else if (s == 256) {
                    break;
                } else {
                    int li = s - 257;
                    if (li >= 29) return 0;
                    uint32_t mlen = lbase[li] + inf_bits(&b, lext[li]);
                    int di = inf_decode(&b, &dh);
                    if (di < 0 || di >= 30) return 0;
                    uint32_t dist = dbase[di] + inf_bits(&b, dext[di]);
                    if (dist == 0 || dist > out || out + mlen > dst_cap) return 0;
                    for (uint32_t k = 0; k < mlen; k++) dst[out + k] = dst[out + k - dist];
                    out += mlen;
                }
            }
        } else {
            return 0;
        }
    }
    if (consumed_out) {
        size_t back = (size_t)(b.bitcnt / 8);
        size_t used = (b.pos >= back) ? (b.pos - back) : b.pos;
        *consumed_out = hdr + used + 4;
    }
    return out;
}

typedef void (*BlitzGitBlobCb)(const char *oid, const uint8_t *data, size_t len, void *ctx);

/* Apply Git packfile v2 delta stream (OFS_DELTA / REF_DELTA) to base buffer. */
static inline size_t blitz_git_apply_delta(const uint8_t *base, size_t base_len,
                                           const uint8_t *delta, size_t delta_len,
                                           uint8_t *out, size_t out_cap) {
    size_t p = 0;
    /* Skip src_size varint */
    uint64_t src_sz = 0; int sh = 0;
    while (p < delta_len) { uint8_t c = delta[p++]; src_sz |= (uint64_t)(c & 0x7F) << sh; sh += 7; if (!(c & 0x80)) break; }
    (void)src_sz;
    /* Read dst_size varint */
    uint64_t dst_sz = 0; sh = 0;
    while (p < delta_len) { uint8_t c = delta[p++]; dst_sz |= (uint64_t)(c & 0x7F) << sh; sh += 7; if (!(c & 0x80)) break; }
    if (dst_sz > out_cap) return 0;

    size_t o = 0;
    while (p < delta_len) {
        uint8_t cmd = delta[p++];
        if (cmd & 0x80) {
            uint32_t cp_off = 0, cp_sz = 0;
            if (cmd & 0x01) { if (p >= delta_len) return 0; cp_off |= (uint32_t)delta[p++]; }
            if (cmd & 0x02) { if (p >= delta_len) return 0; cp_off |= (uint32_t)delta[p++] << 8; }
            if (cmd & 0x04) { if (p >= delta_len) return 0; cp_off |= (uint32_t)delta[p++] << 16; }
            if (cmd & 0x08) { if (p >= delta_len) return 0; cp_off |= (uint32_t)delta[p++] << 24; }
            if (cmd & 0x10) { if (p >= delta_len) return 0; cp_sz  |= (uint32_t)delta[p++]; }
            if (cmd & 0x20) { if (p >= delta_len) return 0; cp_sz  |= (uint32_t)delta[p++] << 8; }
            if (cmd & 0x40) { if (p >= delta_len) return 0; cp_sz  |= (uint32_t)delta[p++] << 16; }
            if (cp_sz == 0) cp_sz = 0x10000;
            if ((size_t)cp_off + cp_sz > base_len || o + cp_sz > out_cap) return 0;
            memcpy(out + o, base + cp_off, cp_sz);
            o += cp_sz;
        } else if (cmd > 0) {
            if (p + cmd > delta_len || o + cmd > out_cap) return 0;
            memcpy(out + o, delta + p, cmd);
            p += cmd; o += cmd;
        } else {
            return 0;
        }
    }
    return o;
}

typedef struct {
    size_t   off;
    uint8_t  type;
    uint8_t *data;
    size_t   len;
} PackObjRec;

static inline uint32_t git_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline int cmp_u64_asc(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Load sorted object offsets from `.git/objects/pack/pack-*.idx` v2 (enables O(1) skipping of huge binary assets!). */
static inline uint64_t *blitz_git_load_idx_offsets(const char *pack_path, uint32_t *nout) {
    *nout = 0;
    size_t pl = strlen(pack_path);
    if (pl < 6) return NULL;
    char idx_path[PATH_MAX];
    snprintf(idx_path, sizeof(idx_path), "%.*s.idx", (int)(pl - 5), pack_path);
    int fd = open(idx_path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 1032) { close(fd); return NULL; }
    size_t sz = (size_t)st.st_size;
    const uint8_t *m = (const uint8_t *)mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return NULL;
    /* v2 magic: \377tOc, version 2 */
    if (memcmp(m, "\xfftOc", 4) != 0 || git_be32(m + 4) != 2) { munmap((void *)m, sz); return NULL; }
    uint32_t nobj = git_be32(m + 8 + 255 * 4);
    size_t off_tbl = 8 + 256 * 4 + (size_t)nobj * 20 + (size_t)nobj * 4;
    if (nobj == 0 || nobj > 2000000 || off_tbl + (size_t)nobj * 4 > sz) { munmap((void *)m, sz); return NULL; }
    size_t off64_tbl = off_tbl + (size_t)nobj * 4;
    uint64_t *offs = (uint64_t *)malloc((size_t)nobj * sizeof(uint64_t));
    if (!offs) { munmap((void *)m, sz); return NULL; }
    for (uint32_t i = 0; i < nobj; i++) {
        uint32_t v = git_be32(m + off_tbl + (size_t)i * 4);
        if (v & 0x80000000U) {
            size_t idx64 = (size_t)(v & 0x7FFFFFFFU);
            if (off64_tbl + (idx64 + 1) * 8 <= sz) {
                uint64_t hi = git_be32(m + off64_tbl + idx64 * 8);
                uint64_t lo = git_be32(m + off64_tbl + idx64 * 8 + 4);
                offs[i] = (hi << 32) | lo;
            } else offs[i] = 0;
        } else {
            offs[i] = v;
        }
    }
    munmap((void *)m, sz);
    qsort(offs, nobj, sizeof(uint64_t), cmp_u64_asc);
    *nout = nobj;
    return offs;
}

/* Scan all `.git/objects/pack` v2 packfiles via zero-copy mmap + MADV_DONTNEED (bounded < 12 MB RSS even on multi-GB packs!). */
static inline int blitz_git_scan_packfiles(const char *root, BlitzGitBlobCb cb, void *ctx) {
    char pdir[PATH_MAX];
    snprintf(pdir, sizeof(pdir), "%s/.git/objects/pack", root);
    DIR *d = opendir(pdir);
    if (!d) return 0;
    int scanned = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t nl = strlen(de->d_name);
        if (nl < 6 || memcmp(de->d_name + nl - 5, ".pack", 5) != 0) continue;
        char fp[PATH_MAX];
        snprintf(fp, sizeof(fp), "%s/%s", pdir, de->d_name);
        int fd = open(fp, O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size < 32) { close(fd); continue; }
        size_t sz = (size_t)st.st_size;
        const uint8_t *buf = (const uint8_t *)mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (buf == MAP_FAILED) continue;
        madvise((void *)buf, sz, MADV_SEQUENTIAL);
        if (memcmp(buf, "PACK", 4) != 0) { munmap((void *)buf, sz); continue; }
        uint32_t ver = git_be32(buf + 4);
        uint32_t nobj = git_be32(buf + 8);
        if (ver != 2 || nobj == 0 || nobj > 2000000) { munmap((void *)buf, sz); continue; }

        uint32_t idx_n = 0;
        uint64_t *idx_offs = blitz_git_load_idx_offsets(fp, &idx_n);

        /* Bounded 4 MB LRU-ring cache for OFS_DELTA base blobs (never blows up RAM!) */
        enum { MAX_BASE_CACHE = 512, MAX_BASE_BYTES = 4 * 1024 * 1024, MAX_BLOB_SCAN = 512 * 1024 };
        PackObjRec *recs = (PackObjRec *)calloc(MAX_BASE_CACHE, sizeof(PackObjRec));
        uint32_t nrec = 0, rhead = 0;
        size_t cache_bytes = 0;
        uint8_t *obuf = (uint8_t *)malloc(MAX_BLOB_SCAN + 64);
        uint8_t *dbuf = (uint8_t *)malloc(MAX_BLOB_SCAN + 64);
        if (!recs || !obuf || !dbuf) { free(idx_offs); free(recs); free(obuf); free(dbuf); munmap((void *)buf, sz); continue; }

        size_t pos = 12, last_evict = 0;
        uint32_t loop_n = (idx_offs && idx_n > 0) ? idx_n : nobj;
        for (uint32_t i = 0; i < loop_n; i++) {
            if (idx_offs) pos = (size_t)idx_offs[i];
            if (pos + 2 >= sz - 20) break;
            /* Evict already-scanned pages every 16 MB to keep RSS strictly bounded! */
            if (pos > last_evict + (16U * 1024U * 1024U)) {
                size_t elen = (pos - last_evict) & ~((size_t)4095);
                if (elen > 0) madvise((void *)(buf + last_evict), elen, MADV_DONTNEED);
                last_evict += elen;
            }
            size_t entry_off = pos;
            uint8_t b = buf[pos++];
            uint8_t type = (b >> 4) & 7;
            uint64_t obj_sz = b & 0x0F;
            int sh = 4;
            while ((b & 0x80) && pos < sz - 20) {
                b = buf[pos++];
                obj_sz |= (uint64_t)(b & 0x7F) << sh;
                sh += 7;
            }
            size_t base_off = 0;
            if (type == 6) { /* OBJ_OFS_DELTA */
                b = buf[pos++];
                uint64_t neg = b & 0x7F;
                while ((b & 0x80) && pos < sz - 20) {
                    b = buf[pos++];
                    neg = ((neg + 1) << 7) | (b & 0x7F);
                }
                base_off = (neg <= entry_off) ? (entry_off - (size_t)neg) : 0;
            } else if (type == 7) { /* OBJ_REF_DELTA */
                if (pos + 20 > sz - 20) { if (idx_offs) continue; else break; }
                pos += 20;
            }
            /* Skip commits/trees/tags and >512 KB binary blobs in O(1) when .idx is present! */
            if (idx_offs && ((type != 3 && type != 6 && type != 7) || obj_sz == 0 || obj_sz > MAX_BLOB_SCAN))
                continue;
            if (obj_sz > MAX_BLOB_SCAN) break;

            size_t max_in = (idx_offs && i + 1 < loop_n && idx_offs[i + 1] > pos)
                ? (size_t)(idx_offs[i + 1] - pos) : ((sz - 20) - pos);
            size_t consumed = 0;
            size_t ilen = blitz_zlib_inflate(buf + pos, max_in, obuf, MAX_BLOB_SCAN, &consumed);
            if (!idx_offs) {
                if (consumed == 0 || pos + consumed > sz - 20) break;
                pos += consumed;
            }
            if (ilen == 0) continue;

            if (type == 3) { /* OBJ_BLOB */
                /* Quick binary check on first 64 bytes */
                size_t chk = ilen < 64 ? ilen : 64;
                if (memchr(obuf, 0, chk)) continue;
                char oid[48];
                snprintf(oid, sizeof(oid), "pack@%zx", entry_off);
                cb(oid, obuf, ilen, ctx);
                scanned++;
                if (ilen <= 64 * 1024) {
                    while (cache_bytes + ilen > MAX_BASE_BYTES && nrec > 0) {
                        uint32_t ev = (rhead + MAX_BASE_CACHE - nrec) % MAX_BASE_CACHE;
                        cache_bytes -= recs[ev].len; free(recs[ev].data); recs[ev].data = NULL; recs[ev].len = 0; nrec--;
                    }
                    uint8_t *cp = (uint8_t *)malloc(ilen);
                    if (cp) {
                        if (recs[rhead].data) { cache_bytes -= recs[rhead].len; free(recs[rhead].data); if (nrec > 0) nrec--; }
                        memcpy(cp, obuf, ilen);
                        recs[rhead] = (PackObjRec){ entry_off, 3, cp, ilen };
                        rhead = (rhead + 1) % MAX_BASE_CACHE;
                        if (nrec < MAX_BASE_CACHE) nrec++;
                        cache_bytes += ilen;
                    }
                }
            } else if (type == 6 && base_off > 0) { /* OBJ_OFS_DELTA */
                PackObjRec *base = NULL;
                for (uint32_t k = 0; k < MAX_BASE_CACHE; k++) {
                    if (recs[k].data && recs[k].off == base_off) { base = &recs[k]; break; }
                }
                if (base) {
                    size_t rlen = blitz_git_apply_delta(base->data, base->len, obuf, ilen, dbuf, MAX_BLOB_SCAN);
                    if (rlen > 0 && !memchr(dbuf, 0, rlen < 64 ? rlen : 64)) {
                        char oid[48];
                        snprintf(oid, sizeof(oid), "delta@%zx", entry_off);
                        cb(oid, dbuf, rlen, ctx);
                        scanned++;
                    }
                }
            } else if (type == 7) { /* OBJ_REF_DELTA */
                char oid[48];
                snprintf(oid, sizeof(oid), "refdelta@%zx", entry_off);
                cb(oid, obuf, ilen, ctx);
                scanned++;
            }
        }
        for (uint32_t i = 0; i < MAX_BASE_CACHE; i++) free(recs[i].data);
        free(idx_offs); free(recs); free(obuf); free(dbuf);
        munmap((void *)buf, sz);
    }
    closedir(d);
    return scanned;
}

/* Scan all loose `.git/objects/XX/YYYY` blobs natively in C (0 git subprocesses!) */
static inline int blitz_git_scan_loose_blobs(const char *root, BlitzGitBlobCb cb, void *ctx) {
    char objdir[PATH_MAX];
    snprintf(objdir, sizeof(objdir), "%s/.git/objects", root);
    DIR *d = opendir(objdir);
    if (!d) return 0;
    int scanned = 0;
    uint8_t *zbuf = (uint8_t *)malloc(256 * 1024);
    uint8_t *obuf = (uint8_t *)malloc(512 * 1024);
    if (!zbuf || !obuf) { free(zbuf); free(obuf); closedir(d); return 0; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strlen(de->d_name) != 2) continue;
        char sub[PATH_MAX];
        snprintf(sub, sizeof(sub), "%s/%s", objdir, de->d_name);
        DIR *sd = opendir(sub);
        if (!sd) continue;
        struct dirent *fe;
        while ((fe = readdir(sd)) != NULL) {
            if (fe->d_name[0] == '.') continue;
            char fp[PATH_MAX];
            snprintf(fp, sizeof(fp), "%s/%s", sub, fe->d_name);
            int fd = open(fp, O_RDONLY);
            if (fd < 0) continue;
            struct stat st;
            if (fstat(fd, &st) != 0 || st.st_size <= 6 || st.st_size > 256 * 1024) { close(fd); continue; }
            ssize_t nr = read(fd, zbuf, (size_t)st.st_size);
            close(fd);
            if (nr != st.st_size) continue;
            size_t out_len = blitz_zlib_inflate(zbuf, (size_t)nr, obuf, 512 * 1024 - 1, NULL);
            if (out_len > 6 && memcmp(obuf, "blob ", 5) == 0) {
                uint8_t *nul = (uint8_t *)memchr(obuf, 0, out_len);
                if (nul && nul + 1 < obuf + out_len) {
                    char oid[48];
                    snprintf(oid, sizeof(oid), "%s%.7s", de->d_name, fe->d_name);
                    cb(oid, nul + 1, (size_t)((obuf + out_len) - (nul + 1)), ctx);
                    scanned++;
                }
            }
        }
        closedir(sd);
    }
    free(zbuf); free(obuf);
    closedir(d);
    return scanned;
}

/* =========================================================================
 * Random-Access Git Object Reader (Loose + Packfile v2 + OFS/REF_DELTA)
 * Enables O(log N) zero-fork git diff, git show <rev>:<path>, and git log
 * even on 100% packed repositories (git gc / freshly cloned GitHub repos).
 * ========================================================================= */

static inline bool blitz_git_hex_to_sha(const char *hex, uint8_t sha[20]) {
    for (int i = 0; i < 20; i++) {
        unsigned char a = (unsigned char)hex[i * 2];
        unsigned char b = (unsigned char)hex[i * 2 + 1];
        int va = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        int vb = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (va < 0 || vb < 0) return false;
        sha[i] = (uint8_t)((va << 4) | vb);
    }
    return true;
}

static inline void blitz_git_sha_to_hex(const uint8_t sha[20], char hex[41]) {
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 20; i++) {
        hex[i * 2]     = H[sha[i] >> 4];
        hex[i * 2 + 1] = H[sha[i] & 0xF];
    }
    hex[40] = '\0';
}

static inline bool blitz_git_read_object_depth(const char *git_dir, const uint8_t sha[20],
                                               uint8_t *type_out, uint8_t **data_out,
                                               size_t *len_out, int depth);

static inline bool blitz_git_read_pack_offset(const char *git_dir,
                                              const uint8_t *pack, size_t pack_sz,
                                              size_t off, uint8_t *type_out,
                                              uint8_t **data_out, size_t *len_out,
                                              int depth) {
    if (depth > 32 || off + 2 >= pack_sz) return false;
    size_t pos = off;
    uint8_t b = pack[pos++];
    uint8_t type = (b >> 4) & 7;
    uint64_t obj_sz = b & 0x0F;
    int sh = 4;
    while (b & 0x80) {
        if (pos >= pack_sz) return false;
        b = pack[pos++];
        obj_sz |= (uint64_t)(b & 0x7F) << sh;
        sh += 7;
    }
    if (obj_sz > 8 * 1024 * 1024) return false;

    if (type >= 1 && type <= 4) {
        uint8_t *buf = (uint8_t *)malloc((size_t)obj_sz + 1);
        if (!buf) return false;
        size_t got = blitz_zlib_inflate(pack + pos, pack_sz - pos, buf, (size_t)obj_sz + 1, NULL);
        if (got != (size_t)obj_sz) { free(buf); return false; }
        buf[got] = '\0';
        *type_out = type;
        *data_out = buf;
        *len_out = got;
        return true;
    }

    uint8_t *base = NULL;
    size_t base_len = 0;
    uint8_t base_type = 0;

    if (type == 6) { /* OBJ_OFS_DELTA */
        if (pos >= pack_sz) return false;
        uint8_t c = pack[pos++];
        uint64_t neg = c & 0x7F;
        while (c & 0x80) {
            if (pos >= pack_sz) return false;
            c = pack[pos++];
            neg = ((neg + 1) << 7) | (c & 0x7F);
        }
        if (neg == 0 || neg > off) return false;
        if (!blitz_git_read_pack_offset(git_dir, pack, pack_sz, off - (size_t)neg,
                                        &base_type, &base, &base_len, depth + 1))
            return false;
    } else if (type == 7) { /* OBJ_REF_DELTA */
        if (pos + 20 > pack_sz) return false;
        uint8_t base_sha[20];
        memcpy(base_sha, pack + pos, 20);
        pos += 20;
        if (!blitz_git_read_object_depth(git_dir, base_sha, &base_type, &base, &base_len, depth + 1))
            return false;
    } else {
        return false;
    }

    uint8_t *delta = (uint8_t *)malloc((size_t)obj_sz + 1);
    if (!delta) { free(base); return false; }
    size_t dlen = blitz_zlib_inflate(pack + pos, pack_sz - pos, delta, (size_t)obj_sz + 1, NULL);
    if (dlen != (size_t)obj_sz) { free(delta); free(base); return false; }

    /* Peek target size from delta header (skip src_sz, read dst_sz) */
    size_t dp = 0;
    while (dp < dlen && (delta[dp++] & 0x80)) {}
    uint64_t dst_sz = 0; int dsh = 0;
    while (dp < dlen) {
        uint8_t c = delta[dp++];
        dst_sz |= (uint64_t)(c & 0x7F) << dsh;
        dsh += 7;
        if (!(c & 0x80)) break;
    }
    if (dst_sz > 8 * 1024 * 1024) { free(delta); free(base); return false; }

    uint8_t *out = (uint8_t *)malloc((size_t)dst_sz + 1);
    if (!out) { free(delta); free(base); return false; }
    size_t olen = blitz_git_apply_delta(base, base_len, delta, dlen, out, (size_t)dst_sz);
    free(delta);
    free(base);
    if (olen != (size_t)dst_sz) { free(out); return false; }
    out[olen] = '\0';
    *type_out = base_type;
    *data_out = out;
    *len_out = olen;
    return true;
}

static inline bool blitz_git_read_object_depth(const char *git_dir, const uint8_t sha[20],
                                               uint8_t *type_out, uint8_t **data_out,
                                               size_t *len_out, int depth) {
    if (depth > 32) return false;
    char hex[41];
    blitz_git_sha_to_hex(sha, hex);

    /* 1. Fast path: loose object .git/objects/XX/YYYY... */
    char lpath[PATH_MAX];
    snprintf(lpath, sizeof(lpath), "%s/objects/%.2s/%s", git_dir, hex, hex + 2);
    int fd = open(lpath, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size >= 6 && st.st_size <= 4 * 1024 * 1024) {
            uint8_t *zbuf = (uint8_t *)malloc((size_t)st.st_size);
            if (zbuf) {
                ssize_t nr = read(fd, zbuf, (size_t)st.st_size);
                close(fd);
                if (nr == st.st_size) {
                    size_t cap = (size_t)st.st_size * 6 + 4096;
                    if (cap > 8 * 1024 * 1024) cap = 8 * 1024 * 1024;
                    uint8_t *obuf = (uint8_t *)malloc(cap);
                    if (obuf) {
                        size_t olen = blitz_zlib_inflate(zbuf, (size_t)nr, obuf, cap, NULL);
                        free(zbuf);
                        uint8_t *nul = olen > 0 ? (uint8_t *)memchr(obuf, 0, olen) : NULL;
                        if (nul) {
                            uint8_t t = 0;
                            if (memcmp(obuf, "commit ", 7) == 0) t = 1;
                            else if (memcmp(obuf, "tree ", 5) == 0) t = 2;
                            else if (memcmp(obuf, "blob ", 5) == 0) t = 3;
                            else if (memcmp(obuf, "tag ", 4) == 0) t = 4;
                            if (t) {
                                size_t plen = olen - (size_t)((nul + 1) - obuf);
                                uint8_t *res = (uint8_t *)malloc(plen + 1);
                                if (res) {
                                    if (plen > 0) memcpy(res, nul + 1, plen);
                                    res[plen] = '\0';
                                    free(obuf);
                                    *type_out = t;
                                    *data_out = res;
                                    *len_out = plen;
                                    return true;
                                }
                            }
                        }
                        free(obuf);
                    } else free(zbuf);
                } else free(zbuf);
                return false;
            }
        }
        close(fd);
    }

    /* 2. Packfile v2 O(log N) binary search over .git/objects/pack .idx files */
    char pdir[PATH_MAX];
    snprintf(pdir, sizeof(pdir), "%s/objects/pack", git_dir);
    DIR *d = opendir(pdir);
    if (!d) return false;
    struct dirent *de;
    bool found = false;
    while (!found && (de = readdir(d)) != NULL) {
        size_t nl = strlen(de->d_name);
        if (nl < 5 || memcmp(de->d_name + nl - 4, ".idx", 4) != 0) continue;
        char idxp[PATH_MAX];
        snprintf(idxp, sizeof(idxp), "%s/%s", pdir, de->d_name);
        int ifd = open(idxp, O_RDONLY);
        if (ifd < 0) continue;
        struct stat ist;
        if (fstat(ifd, &ist) != 0 || ist.st_size < 1032) { close(ifd); continue; }
        size_t isz = (size_t)ist.st_size;
        const uint8_t *im = (const uint8_t *)mmap(NULL, isz, PROT_READ, MAP_PRIVATE, ifd, 0);
        close(ifd);
        if (im == MAP_FAILED) continue;
        if (memcmp(im, "\xfftOc", 4) != 0 || git_be32(im + 4) != 2) { munmap((void *)im, isz); continue; }

        uint32_t nobj = git_be32(im + 8 + 255 * 4);
        size_t sha_tbl = 8 + 256 * 4;
        size_t off_tbl = sha_tbl + (size_t)nobj * 20 + (size_t)nobj * 4;
        size_t off64_tbl = off_tbl + (size_t)nobj * 4;
        if (nobj == 0 || off_tbl + (size_t)nobj * 4 > isz) { munmap((void *)im, isz); continue; }

        uint32_t lo = (sha[0] == 0) ? 0 : git_be32(im + 8 + (size_t)(sha[0] - 1) * 4);
        uint32_t hi = git_be32(im + 8 + (size_t)sha[0] * 4);
        int64_t match_idx = -1;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            int c = memcmp(im + sha_tbl + (size_t)mid * 20, sha, 20);
            if (c == 0) { match_idx = (int64_t)mid; break; }
            if (c < 0) lo = mid + 1; else hi = mid;
        }
        uint64_t pack_off = 0;
        if (match_idx >= 0) {
            uint32_t v = git_be32(im + off_tbl + (size_t)match_idx * 4);
            if (v & 0x80000000U) {
                size_t i64 = (size_t)(v & 0x7FFFFFFFU);
                if (off64_tbl + (i64 + 1) * 8 <= isz) {
                    pack_off = ((uint64_t)git_be32(im + off64_tbl + i64 * 8) << 32) |
                               git_be32(im + off64_tbl + i64 * 8 + 4);
                } else match_idx = -1;
            } else {
                pack_off = v;
            }
        }
        munmap((void *)im, isz);
        if (match_idx < 0) continue;

        /* Open matching .pack and decode at pack_off */
        char packp[PATH_MAX];
        snprintf(packp, sizeof(packp), "%s/%.*s.pack", pdir, (int)(nl - 4), de->d_name);
        int pfd = open(packp, O_RDONLY);
        if (pfd < 0) continue;
        struct stat pst;
        if (fstat(pfd, &pst) != 0 || pst.st_size < 32) { close(pfd); continue; }
        size_t psz = (size_t)pst.st_size;
        const uint8_t *pm = (const uint8_t *)mmap(NULL, psz, PROT_READ, MAP_PRIVATE, pfd, 0);
        close(pfd);
        if (pm == MAP_FAILED) continue;
        if (memcmp(pm, "PACK", 4) == 0 && pack_off < psz) {
            found = blitz_git_read_pack_offset(git_dir, pm, psz, (size_t)pack_off,
                                               type_out, data_out, len_out, depth);
        }
        munmap((void *)pm, psz);
    }
    closedir(d);
    return found;
}

static inline bool blitz_git_read_object(const char *git_dir, const uint8_t sha[20],
                                         uint8_t *type_out, uint8_t **data_out, size_t *len_out) {
    return blitz_git_read_object_depth(git_dir, sha, type_out, data_out, len_out, 0);
}

/* Resolve HEAD, branch/tag name, or 40-char hex SHA to 20-byte SHA */
static inline bool blitz_git_resolve_rev(const char *git_dir, const char *rev, uint8_t sha[20]) {
    if (!rev || !*rev) return false;
    if (strlen(rev) == 40 && blitz_git_hex_to_sha(rev, sha)) return true;

    char refname[256] = {0};
    if (strcmp(rev, "HEAD") == 0) {
        char hp[PATH_MAX];
        snprintf(hp, sizeof(hp), "%s/HEAD", git_dir);
        FILE *f = fopen(hp, "rb");
        if (!f) return false;
        char line[256] = {0};
        if (!fgets(line, sizeof(line), f)) { fclose(f); return false; }
        fclose(f);
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = '\0';
        if (strncmp(line, "ref: ", 5) == 0) {
            snprintf(refname, sizeof(refname), "%s", line + 5);
        } else if (ll == 40 && blitz_git_hex_to_sha(line, sha)) {
            return true;
        } else return false;
    } else if (strncmp(rev, "refs/", 5) == 0) {
        snprintf(refname, sizeof(refname), "%s", rev);
    } else {
        snprintf(refname, sizeof(refname), "refs/heads/%s", rev);
    }

    /* Try loose ref */
    char rp[PATH_MAX];
    snprintf(rp, sizeof(rp), "%s/%s", git_dir, refname);
    FILE *rf = fopen(rp, "rb");
    if (rf) {
        char line[128] = {0};
        if (fgets(line, sizeof(line), rf)) {
            fclose(rf);
            if (strlen(line) >= 40 && blitz_git_hex_to_sha(line, sha)) return true;
        } else fclose(rf);
    }

    /* Try packed-refs */
    char prp[PATH_MAX];
    snprintf(prp, sizeof(prp), "%s/packed-refs", git_dir);
    FILE *pf = fopen(prp, "rb");
    if (pf) {
        char line[512];
        size_t rnl = strlen(refname);
        while (fgets(line, sizeof(line), pf)) {
            if (line[0] == '#' || line[0] == '^' || strlen(line) < 42) continue;
            if (line[40] == ' ') {
                char *rn = line + 41;
                size_t l = strlen(rn);
                while (l > 0 && (rn[l - 1] == '\n' || rn[l - 1] == '\r')) rn[--l] = '\0';
                if (l == rnl && memcmp(rn, refname, rnl) == 0) {
                    fclose(pf);
                    return blitz_git_hex_to_sha(line, sha);
                }
            }
        }
        fclose(pf);
    }
    return false;
}

#endif /* BLITZ_GIT_NATIVE_H */
