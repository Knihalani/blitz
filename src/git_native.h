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
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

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

/* Scan all `.git/objects/pack` v2 packfiles natively in C (OBJ_BLOB + OBJ_OFS_DELTA + OBJ_REF_DELTA)! */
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
        if (fstat(fd, &st) != 0 || st.st_size < 32 || st.st_size > 64 * 1024 * 1024) { close(fd); continue; }
        size_t sz = (size_t)st.st_size;
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (!buf) { close(fd); continue; }
        size_t got = 0;
        while (got < sz) { ssize_t r = read(fd, buf + got, sz - got); if (r <= 0) break; got += (size_t)r; }
        close(fd);
        if (got < 32 || memcmp(buf, "PACK", 4) != 0) { free(buf); continue; }
        uint32_t ver = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
        uint32_t nobj = ((uint32_t)buf[8] << 24) | ((uint32_t)buf[9] << 16) | ((uint32_t)buf[10] << 8) | buf[11];
        if (ver != 2 || nobj == 0 || nobj > 200000) { free(buf); continue; }

        PackObjRec *recs = (PackObjRec *)calloc(nobj, sizeof(PackObjRec));
        uint32_t nrec = 0;
        uint8_t *obuf = (uint8_t *)malloc(1024 * 1024);
        uint8_t *dbuf = (uint8_t *)malloc(1024 * 1024);
        if (!recs || !obuf || !dbuf) { free(recs); free(obuf); free(dbuf); free(buf); continue; }

        size_t pos = 12;
        for (uint32_t i = 0; i < nobj && pos + 2 < got - 20; i++) {
            size_t entry_off = pos;
            uint8_t b = buf[pos++];
            uint8_t type = (b >> 4) & 7;
            uint64_t obj_sz = b & 0x0F;
            int sh = 4;
            while ((b & 0x80) && pos < got - 20) {
                b = buf[pos++];
                obj_sz |= (uint64_t)(b & 0x7F) << sh;
                sh += 7;
            }
            size_t base_off = 0;
            if (type == 6) { /* OBJ_OFS_DELTA */
                b = buf[pos++];
                uint64_t neg = b & 0x7F;
                while ((b & 0x80) && pos < got - 20) {
                    b = buf[pos++];
                    neg = ((neg + 1) << 7) | (b & 0x7F);
                }
                base_off = (neg <= entry_off) ? (entry_off - (size_t)neg) : 0;
            } else if (type == 7) { /* OBJ_REF_DELTA */
                if (pos + 20 > got - 20) break;
                pos += 20;
            }
            if (obj_sz > 1024 * 1024 - 1) break;
            size_t consumed = 0;
            size_t ilen = blitz_zlib_inflate(buf + pos, (got - 20) - pos, obuf, 1024 * 1024 - 1, &consumed);
            if (consumed == 0 || pos + consumed > got - 20) break;
            pos += consumed;

            if (type == 3 && ilen > 0) { /* OBJ_BLOB */
                char oid[48];
                snprintf(oid, sizeof(oid), "pack@%zx", entry_off);
                cb(oid, obuf, ilen, ctx);
                scanned++;
                if (ilen <= 256 * 1024 && nrec < nobj) {
                    uint8_t *cp = (uint8_t *)malloc(ilen);
                    if (cp) { memcpy(cp, obuf, ilen); recs[nrec++] = (PackObjRec){ entry_off, 3, cp, ilen }; }
                }
            } else if (type == 6 && base_off > 0 && ilen > 0) { /* OBJ_OFS_DELTA */
                /* Binary search base_off in sorted recs[0..nrec) */
                uint32_t l = 0, r = nrec;
                while (l < r) {
                    uint32_t m = l + ((r - l) >> 1);
                    if (recs[m].off < base_off) l = m + 1; else r = m;
                }
                if (l < nrec && recs[l].off == base_off && recs[l].type == 3) {
                    size_t rlen = blitz_git_apply_delta(recs[l].data, recs[l].len, obuf, ilen, dbuf, 1024 * 1024 - 1);
                    if (rlen > 0) {
                        char oid[48];
                        snprintf(oid, sizeof(oid), "delta@%zx", entry_off);
                        cb(oid, dbuf, rlen, ctx);
                        scanned++;
                        if (rlen <= 256 * 1024 && nrec < nobj) {
                            uint8_t *cp = (uint8_t *)malloc(rlen);
                            if (cp) { memcpy(cp, dbuf, rlen); recs[nrec++] = (PackObjRec){ entry_off, 3, cp, rlen }; }
                        }
                    }
                }
            } else if (type == 7 && ilen > 0) { /* OBJ_REF_DELTA: scan literal inserts directly */
                char oid[48];
                snprintf(oid, sizeof(oid), "refdelta@%zx", entry_off);
                cb(oid, obuf, ilen, ctx);
                scanned++;
            }
        }
        for (uint32_t i = 0; i < nrec; i++) free(recs[i].data);
        free(recs); free(obuf); free(dbuf); free(buf);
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

#endif /* BLITZ_GIT_NATIVE_H */
