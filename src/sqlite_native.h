/*
 * sqlite_native.h — Wave 2.5: Zero-Dep Read-Only SQLite3 B-Tree Leaf Reader
 *
 * Strictly O_RDONLY (WAL-safe, never writes -wal/-shm), reads 1 page at a time
 * (4-64 KB max RAM even on multi-GB databases). Lists tables from sqlite_master
 * (Page 1) and dumps rows from any table via `--table NAME`.
 */
#ifndef BLITZ_SQLITE_NATIVE_H
#define BLITZ_SQLITE_NATIVE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include "blitz.h"

static inline uint16_t sq_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t sq_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline size_t sq_varint(const uint8_t *p, size_t len, uint64_t *val) {
    uint64_t v = 0;
    for (size_t i = 0; i < 9 && i < len; i++) {
        if (i == 8) { *val = (v << 8) | p[i]; return 9; }
        v = (v << 7) | (p[i] & 0x7F);
        if (!(p[i] & 0x80)) { *val = v; return i + 1; }
    }
    *val = v;
    return len < 9 ? len : 9;
}

static inline int64_t sq_sint(const uint8_t *p, int nbytes) {
    uint64_t u = (p[0] & 0x80) ? ~0ULL : 0ULL;
    for (int i = 0; i < nbytes; i++) u = (u << 8) | p[i];
    return (int64_t)u;
}

static inline size_t sq_serial_len(uint64_t st) {
    switch (st) {
        case 0: case 8: case 9: return 0;
        case 1: return 1; case 2: return 2; case 3: return 3;
        case 4: return 4; case 5: return 6; case 6: case 7: return 8;
        default: return (st >= 12) ? (size_t)((st - 12) >> 1) : 0;
    }
}

typedef struct {
    const char *want_table;
    uint32_t    found_root;
    OutBuf     *ob;
    int         row_count;
    int         max_rows;
    bool        schema_mode;
} SqWalkCtx;

static inline void sq_emit_record(const uint8_t *rec, size_t rlen, SqWalkCtx *ctx) {
    uint64_t hlen = 0;
    size_t pos = sq_varint(rec, rlen, &hlen);
    if (hlen == 0 || hlen > rlen) return;
    uint64_t stypes[64];
    int ncols = 0;
    while (pos < (size_t)hlen && ncols < 64) {
        pos += sq_varint(rec + pos, (size_t)hlen - pos, &stypes[ncols++]);
    }
    size_t dpos = (size_t)hlen;
    if (ctx->schema_mode) {
        /* sqlite_master columns: 0=type, 1=name, 2=tbl_name, 3=rootpage, 4=sql */
        const uint8_t *cols[5] = {0}; size_t clen[5] = {0}; uint64_t cst[5] = {0};
        for (int c = 0; c < ncols && c < 5; c++) {
            size_t fl = sq_serial_len(stypes[c]);
            if (dpos + fl > rlen) return;
            cols[c] = rec + dpos; clen[c] = fl; cst[c] = stypes[c];
            dpos += fl;
        }
        if (clen[0] == 5 && memcmp(cols[0], "table", 5) == 0 && clen[1] > 0) {
            uint32_t rpage = 0;
            if (cst[3] >= 1 && cst[3] <= 6) rpage = (uint32_t)sq_sint(cols[3], (int)clen[3]);
            else if (cst[3] == 9) rpage = 1;
            if (ctx->want_table) {
                if (strlen(ctx->want_table) == clen[1] && memcmp(cols[1], ctx->want_table, clen[1]) == 0)
                    ctx->found_root = rpage;
            } else {
                out_str(ctx->ob, "table ");
                out_bytes(ctx->ob, (const char *)cols[1], clen[1]);
                out_str(ctx->ob, " root="); out_u64(ctx->ob, rpage);
                if (clen[4] > 0) {
                    size_t sl = clen[4] > 100 ? 100 : clen[4];
                    out_str(ctx->ob, " | ");
                    for (size_t k = 0; k < sl; k++) {
                        char ch = (char)cols[4][k];
                        out_char(ctx->ob, (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch);
                    }
                }
                out_char(ctx->ob, '\n');
            }
        }
        return;
    }
    ctx->row_count++;
    if (ctx->row_count > ctx->max_rows) return;
    for (int c = 0; c < ncols; c++) {
        size_t fl = sq_serial_len(stypes[c]);
        if (dpos + fl > rlen) break;
        if (c > 0) out_char(ctx->ob, '\t');
        uint64_t st = stypes[c];
        if (st == 0) out_str(ctx->ob, "NULL");
        else if (st == 8) out_char(ctx->ob, '0');
        else if (st == 9) out_char(ctx->ob, '1');
        else if (st >= 1 && st <= 6) {
            int64_t iv = sq_sint(rec + dpos, (int)fl);
            if (iv < 0) { out_char(ctx->ob, '-'); out_u64(ctx->ob, (uint64_t)(-iv)); }
            else out_u64(ctx->ob, (uint64_t)iv);
        } else if (st == 7 && fl == 8) {
            uint64_t bits = ((uint64_t)sq_be32(rec + dpos) << 32) | sq_be32(rec + dpos + 4);
            double dv; memcpy(&dv, &bits, 8);
            char nb[32]; int nl = snprintf(nb, sizeof(nb), "%.6g", dv);
            if (nl > 0) out_bytes(ctx->ob, nb, (size_t)nl);
        } else if (st >= 13 && (st & 1)) {
            size_t sl = fl > 120 ? 120 : fl;
            for (size_t k = 0; k < sl; k++) {
                char ch = (char)rec[dpos + k];
                out_char(ctx->ob, (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch);
            }
        } else {
            out_str(ctx->ob, "<blob:"); out_u64(ctx->ob, fl); out_char(ctx->ob, '>');
        }
        dpos += fl;
    }
    out_char(ctx->ob, '\n');
}

static inline void sq_walk_page(int fd, uint32_t page_no, uint32_t page_sz, int depth, SqWalkCtx *ctx) {
    if (page_no == 0 || depth > 12) return;
    uint8_t *pg = (uint8_t *)malloc(page_sz);
    if (!pg) return;
    off_t off = (off_t)(page_no - 1) * (off_t)page_sz;
    if (pread(fd, pg, page_sz, off) != (ssize_t)page_sz) { free(pg); return; }
    size_t hdr_off = (page_no == 1) ? 100 : 0;
    uint8_t ptype = pg[hdr_off];
    uint16_t ncells = sq_be16(pg + hdr_off + 3);
    if (ptype == 0x0D) { /* Leaf table B-Tree page */
        size_t ptr_off = hdr_off + 8;
        for (uint16_t i = 0; i < ncells; i++) {
            if (ptr_off + (size_t)i * 2 + 2 > page_sz) break;
            uint16_t coff = sq_be16(pg + ptr_off + (size_t)i * 2);
            if (coff >= page_sz) continue;
            uint64_t plen = 0, rowid = 0;
            size_t p = coff;
            p += sq_varint(pg + p, page_sz - p, &plen);
            p += sq_varint(pg + p, page_sz - p, &rowid);
            (void)rowid;
            size_t avail = (p < page_sz) ? (page_sz - p) : 0;
            if (plen > avail) plen = avail; /* local payload */
            if (plen > 0) sq_emit_record(pg + p, (size_t)plen, ctx);
        }
    } else if (ptype == 0x05) { /* Interior table B-Tree page */
        size_t ptr_off = hdr_off + 12;
        uint32_t right_child = sq_be32(pg + hdr_off + 8);
        for (uint16_t i = 0; i < ncells; i++) {
            if (ptr_off + (size_t)i * 2 + 2 > page_sz) break;
            uint16_t coff = sq_be16(pg + ptr_off + (size_t)i * 2);
            if ((uint32_t)coff + 4U <= page_sz)
                sq_walk_page(fd, sq_be32(pg + coff), page_sz, depth + 1, ctx);
        }
        sq_walk_page(fd, right_child, page_sz, depth + 1, ctx);
    }
    free(pg);
}

static inline void blitz_sqlite_inspect(int fd, const uint8_t hdr100[100], const char *table_name, OutBuf *ob) {
    uint32_t psz = ((uint32_t)hdr100[16] << 8) | hdr100[17];
    if (psz == 1) psz = 65536;
    if (psz < 512 || psz > 65536) return;
    if (!table_name) {
        out_str(ob, "format=sqlite3 (read-only WAL-safe B-Tree) page_size=");
        out_u64(ob, psz); out_char(ob, '\n');
        SqWalkCtx ctx = { NULL, 0, ob, 0, 50, true };
        sq_walk_page(fd, 1, psz, 0, &ctx);
    } else {
        SqWalkCtx find = { table_name, 0, ob, 0, 0, true };
        sq_walk_page(fd, 1, psz, 0, &find);
        if (find.found_root == 0) {
            out_str(ob, "# sqlite3: table not found: "); out_str(ob, table_name); out_char(ob, '\n');
            return;
        }
        out_str(ob, "# sqlite3 table="); out_str(ob, table_name);
        out_str(ob, " root="); out_u64(ob, find.found_root); out_char(ob, '\n');
        SqWalkCtx dump = { NULL, 0, ob, 0, 500, false };
        sq_walk_page(fd, find.found_root, psz, 0, &dump);
        if (dump.row_count > dump.max_rows) {
            out_str(ob, "... (truncated at 500 rows)\n");
        }
        out_str(ob, "# rows="); out_u64(ob, (uint64_t)(dump.row_count > dump.max_rows ? dump.max_rows : dump.row_count)); out_char(ob, '\n');
    }
}

#endif /* BLITZ_SQLITE_NATIVE_H */
