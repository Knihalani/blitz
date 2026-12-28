#ifndef BLITZ_H
#define BLITZ_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <limits.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifdef __APPLE__
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#define BLITZ_ST_MTIME_SEC(st)  ((st).st_mtimespec.tv_sec)
#define BLITZ_ST_MTIME_NSEC(st) ((st).st_mtimespec.tv_nsec)
static inline void *blitz_memrchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s + n;
    while (n--) {
        if (*--p == (unsigned char)c) return (void *)p;
    }
    return NULL;
}
#define memrchr blitz_memrchr
#else
#define BLITZ_ST_MTIME_SEC(st)  ((st).st_mtim.tv_sec)
#define BLITZ_ST_MTIME_NSEC(st) ((st).st_mtim.tv_nsec)
#endif

#define BLITZ_MAGIC   0x395A4C42U /* "BLZ9" — zero-arena + CSR call graph + compact postings */
#define BLITZ_VERSION 9U
#define DELTA_MAGIC   0x31544C44U /* "DLT1" */

/* Alignment helper */
static inline size_t align_up(size_t n, size_t align) {
    return (n + align - 1) & ~(align - 1);
}

/* Fast wyhash-inspired 64-bit hash */
static inline uint64_t blitz_mum(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}

static inline uint64_t blitz_hash64(const void *key, size_t len) {
    const uint8_t *p = (const uint8_t *)key;
    uint64_t h = 0xa0761d6478bd642fULL ^ (uint64_t)len;
    while (len >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = blitz_mum(h ^ v, 0xe7037ed1a0b428dbULL);
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        h = blitz_mum(h ^ v, 0x8ebc6af09c88c6e3ULL);
        p += 4;
        len -= 4;
    }
    while (len--) {
        h = blitz_mum(h ^ *p++, 0x589965cc75374cc3ULL);
    }
    return blitz_mum(h, h ^ 0x1d8e4e27c47d124fULL);
}

/* Fast ASCII tolower */
static inline uint8_t ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c | 0x20) : c;
}

static inline bool is_word_char(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* =========================================================================
 * Binary mmap index format (zero-copy, cache-line aligned)
 * ========================================================================= */

typedef struct __attribute__((aligned(64))) {
    uint32_t magic;
    uint32_t version;
    uint64_t generation;      /* atomic generation counter */
    uint64_t root_hash;
    uint64_t total_bytes;     /* sum of source file sizes */
    uint64_t file_size;       /* total mmap file size */

    uint32_t num_files;
    uint32_t num_chunks;
    uint32_t num_lines;
    uint32_t num_syms;
    uint32_t tri_mask;        /* power-of-2 - 1 for trigram hash table */
    uint32_t tri_count;       /* distinct trigrams */
    uint32_t root_len;
    uint32_t chunk_bitset_words; /* uint64_t words per chunk bitset */

    uint64_t off_root;        /* null-terminated root path */
    uint64_t off_files;       /* FileEntry[num_files] sorted by path */
    uint64_t off_chunks;      /* ChunkEntry[num_chunks] sorted by (file_id, byte_off) */
    uint64_t off_paths;       /* packed null-terminated relative paths */
    uint64_t off_arena;       /* 64B-aligned file contents + 32B zero pad each */
    uint64_t off_lines;       /* uint32_t[num_lines + num_files] line start offsets */
    uint64_t off_tri_table;   /* TriSlot[tri_mask + 1] */
    uint64_t off_postings;    /* delta-varint posting lists (chunk IDs) */
    uint64_t off_bitsets;     /* raw uint64_t bitsets for dense trigrams (chunk IDs) */
    uint64_t off_syms_by_hash;/* SymEntry[num_syms] sorted by (name_hash, file_id, start_line) */
    uint64_t off_syms_by_file;/* uint32_t[num_files + 1] -> indices into syms_file_order */
    uint64_t off_syms_file;   /* SymEntry[num_syms] sorted by (file_id, start_line) */
    uint64_t off_sym_names;   /* packed null-terminated symbol names */
    uint64_t off_tombstones;  /* uint64_t[(num_files + 63)/64] atomic tombstone bitset */
    uint64_t off_bigrams;     /* uint64_t[4096 * bigram_words] */
    uint32_t bigram_words;    /* uint64_t words per bigram bucket */
    uint32_t ident_mask;      /* power-of-2 - 1 for exact identifier hash table */
    uint32_t ident_count;     /* distinct identifiers */
    uint32_t reserved;        /* header flags (BLITZ_HDR_LINES_COMP = 1) */
#define BLITZ_HDR_LINES_COMP 1u
    uint64_t off_ident_table; /* IdentSlot[ident_mask + 1] */
    uint64_t off_ident_posts; /* delta-varint chunk ID postings for identifiers */
    uint64_t off_call_offsets;/* uint32_t[num_syms + 1] CSR caller offsets */
    uint64_t off_call_edges;  /* uint32_t[num_call_edges] CSR caller sym_idx into syms_file */
    uint32_t num_call_edges;
    uint32_t reserved2;
} BlitzHeader;

/* Language IDs */
enum {
    LANG_OTHER = 0,
    LANG_C     = 1,
    LANG_CPP   = 2,
    LANG_RUST  = 3,
    LANG_PY    = 4,
    LANG_JS    = 5,
    LANG_TS    = 6,
    LANG_GO    = 7,
    LANG_JAVA  = 8,
    LANG_SH    = 9,
    LANG_MD    = 10,
    LANG_JSON  = 11,
};

/* Symbol kinds */
enum {
    SYM_FN     = 1,
    SYM_METHOD = 2,
    SYM_CLASS  = 3,
    SYM_STRUCT = 4,
    SYM_ENUM   = 5,
    SYM_TRAIT  = 6,
    SYM_TYPE   = 7,
    SYM_CONST  = 8,
};

typedef struct {
    uint32_t path_off;       /* offset into paths blob */
    uint16_t path_len;
    uint8_t  lang;
    uint8_t  flags;
    uint64_t arena_off;      /* offset into arena blob */
    uint32_t size;           /* byte length of file */
    uint32_t line_off;       /* starting index in lines[] */
    uint32_t num_lines;      /* number of lines */
    uint32_t mtime_sec;      /* file mtime seconds */
    uint32_t mtime_nsec;     /* file mtime nanoseconds */
    uint32_t dir_len;        /* length of directory prefix including '/' (0 if root) */
    uint32_t comp_size;      /* 0 = raw uncompressed in arena; >0 = LZ4-compressed byte length */
} FileEntry; /* 48 bytes */

/* Per-chunk structural char-class bitmask (fits in ChunkEntry's 4-byte padding = 0 extra RAM!) */
#define BLITZ_CM_DIGIT2   (1U << 0) /* >=2 consecutive ASCII digits */
#define BLITZ_CM_DIGIT4   (1U << 1) /* >=4 consecutive ASCII digits */
#define BLITZ_CM_DATE_ISO (1U << 2) /* dddd-dd (ISO year-month prefix) */
#define BLITZ_CM_UPPER4   (1U << 3) /* >=4 consecutive [A-Z_] with >=1 [A-Z] */
#define BLITZ_CM_HEX8     (1U << 4) /* >=8 consecutive ASCII hex digits */

typedef struct {
    uint32_t file_id;
    uint32_t byte_off;   /* line-aligned start offset within file */
    uint32_t byte_len;   /* byte length of chunk */
    uint32_t first_line; /* 0-based first line number in chunk */
    uint32_t num_lines;  /* number of lines in this chunk */
    uint32_t class_mask; /* BLITZ_CM_* structural class presence bitmask */
    uint64_t upper_bloom;/* 64-bit Bloom filter of 3-byte windows with >=1 ASCII uppercase byte */
} ChunkEntry; /* 32 bytes (same size, zero RAM overhead!) */

static inline uint32_t blitz_chunk_class_mask(const uint8_t *s, size_t len) {
    uint32_t cm = 0;
    uint32_t d_run = 0, u_run = 0, u_alpha = 0, h_run = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = s[i];
        bool is_d = (c >= '0' && c <= '9');
        bool is_u = (c >= 'A' && c <= 'Z');
        bool is_h = is_d || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (is_d) {
            d_run++;
            if (d_run == 2) cm |= BLITZ_CM_DIGIT2;
            else if (d_run == 4) {
                cm |= BLITZ_CM_DIGIT4;
                if (i + 3 < len && s[i + 1] == '-' &&
                    s[i + 2] >= '0' && s[i + 2] <= '9' &&
                    s[i + 3] >= '0' && s[i + 3] <= '9') {
                    cm |= BLITZ_CM_DATE_ISO;
                }
            }
        } else {
            d_run = 0;
        }
        if (is_u || c == '_') {
            u_run++;
            if (is_u) u_alpha = 1;
            if (u_run >= 4 && u_alpha) cm |= BLITZ_CM_UPPER4;
        } else {
            u_run = 0; u_alpha = 0;
        }
        if (is_h) {
            h_run++;
            if (h_run == 8) cm |= BLITZ_CM_HEX8;
        } else {
            h_run = 0;
        }
    }
    return cm;
}

static inline uint64_t blitz_upper_bloom_bits(const uint8_t *s, size_t len) {
    uint64_t m = 0;
    if (len < 3) return 0;
    for (size_t i = 0; i + 2 < len; i++) {
        uint8_t a = s[i], b = s[i + 1], c = s[i + 2];
        if ((a >= 'A' && a <= 'Z') || (b >= 'A' && b <= 'Z') || (c >= 'A' && c <= 'Z')) {
            uint32_t h = (((uint32_t)a * 31U) + (uint32_t)b) * 31U + (uint32_t)c;
            m |= (1ULL << (h & 63U));
        }
    }
    return m;
}

/* 16-byte trigram hash slot: 4 slots per 64-byte cache line!
 * tag: 0=empty, 1..3=inline chunk IDs, 254=raw bitset, 255=delta-varint */
typedef struct {
    uint32_t key_tag;
    union {
        uint32_t inline_cids[3];
        struct {
            uint32_t doc_freq;
            uint32_t post_off; /* offset in postings[] (tag 255) or bitsets[] (tag 254) */
            uint32_t post_len; /* byte length for tag 255, unused for tag 254 */
        } ext;
    };
} TriSlot; /* 16 bytes */

/* 24-byte exact identifier slot: O(1) whole-word lookup + instant PageRank file_df!
 * df == 0: empty; df <= 2: post_off & post_len store inline chunk IDs; df > 2: delta-varint */
typedef struct {
    uint64_t hash;
    uint32_t df;
    uint32_t file_df;
    uint32_t post_off;
    uint32_t post_len;
} IdentSlot;

typedef struct {
    uint64_t name_hash;
    uint32_t name_off;
    uint16_t name_len;
    uint8_t  kind;
    uint8_t  pad;
    uint32_t file_id;
    uint32_t start_line; /* 1-based */
    uint32_t end_line;   /* 1-based inclusive */
    uint32_t sig_off;    /* byte offset within file */
    uint16_t sig_len;
    uint16_t pad2;
} SymEntry; /* 36 bytes */

/* Delta overlay for instant (<30us) real-time file edits without rebuilding base index */
#define DELTA_MAX_FILES 256
#define DELTA_ARENA_CAP (1024 * 1024) /* 1 MB sparse delta arena (8x leaner /dev/shm!) */
#define DELTA_PATH_CAP  (64 * 1024)

typedef struct {
    uint32_t path_off;
    uint16_t path_len;
    uint8_t  lang;
    uint8_t  deleted;     /* 1 if file was deleted */
    uint32_t arena_off;
    uint32_t size;
    uint32_t mtime_sec;
    uint32_t mtime_nsec;
    int32_t  base_fid;    /* >=0 if replaces base file, -1 if brand new file */
    uint32_t dir_len;
} DeltaEntry;

typedef struct __attribute__((aligned(64))) {
    uint32_t magic;
    uint32_t updating;     /* atomic: 1 while daemon is mutating */
    uint64_t gen;          /* atomic sequence counter */
    uint64_t base_gen;     /* base index generation this delta applies to */
    uint32_t count;        /* number of valid DeltaEntry items */
    uint32_t arena_used;
    uint32_t paths_used;
    uint32_t daemon_pid;
    DeltaEntry entries[DELTA_MAX_FILES];
    char paths[DELTA_PATH_CAP];
    /* followed by DELTA_ARENA_CAP bytes of file data */
} DeltaRegion;

/* =========================================================================
 * Zero-allocation buffered stdout writer (flushes in large chunks via write())
 * ========================================================================= */
#define OUTBUF_CAP (64 * 1024)

typedef struct {
    int fd;
    size_t pos;
    char buf[OUTBUF_CAP];
} OutBuf;

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    size_t limit; /* 0 = unlimited */
    bool   truncated;
} BlitzMemCapture;

extern _Thread_local BlitzMemCapture *g_blitz_capture;

static inline void blitz_cap_append(BlitzMemCapture *c, const char *s, size_t n) {
    if (n == 0) return;
    if (c->limit > 0 && c->len >= c->limit) { c->truncated = true; return; }
    if (c->limit > 0 && c->len + n > c->limit) { n = c->limit - c->len; c->truncated = true; }
    if (c->len + n + 1 > c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 8192;
        while (nc < c->len + n + 1) nc *= 2;
        char *nd = (char *)realloc(c->data, nc);
        if (!nd) return;
        c->data = nd;
        c->cap = nc;
    }
    memcpy(c->data + c->len, s, n);
    c->len += n;
    c->data[c->len] = '\0';
}

static inline void out_init(OutBuf *o, int fd) {
    o->fd = fd;
    o->pos = 0;
}

static inline void out_flush(OutBuf *o) {
    if (__builtin_expect(o->fd == 1 && g_blitz_capture != NULL, 0)) {
        blitz_cap_append(g_blitz_capture, o->buf, o->pos);
        o->pos = 0;
        return;
    }
    size_t written = 0;
    while (written < o->pos) {
        ssize_t r = write(o->fd, o->buf + written, o->pos - written);
        if (r <= 0) break;
        written += (size_t)r;
    }
    o->pos = 0;
}

static inline void out_bytes(OutBuf *o, const char *s, size_t n) {
    if (__builtin_expect(o->pos + n <= OUTBUF_CAP, 1)) {
        memcpy(o->buf + o->pos, s, n);
        o->pos += n;
        return;
    }
    out_flush(o);
    if (n >= OUTBUF_CAP) {
        if (__builtin_expect(o->fd == 1 && g_blitz_capture != NULL, 0)) {
            blitz_cap_append(g_blitz_capture, s, n);
            return;
        }
        size_t w = 0;
        while (w < n) {
            ssize_t r = write(o->fd, s + w, n - w);
            if (r <= 0) break;
            w += (size_t)r;
        }
    } else {
        memcpy(o->buf, s, n);
        o->pos = n;
    }
}

static inline void out_str(OutBuf *o, const char *s) {
    out_bytes(o, s, strlen(s));
}

static inline void out_char(OutBuf *o, char c) {
    if (__builtin_expect(o->pos >= OUTBUF_CAP, 0)) out_flush(o);
    o->buf[o->pos++] = c;
}

/* Fast integer-to-ASCII (zero snprintf overhead!) */
static inline void out_u64(OutBuf *o, uint64_t v) {
    char tmp[24];
    int i = 24;
    if (v == 0) {
        out_char(o, '0');
        return;
    }
    while (v > 0) {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    out_bytes(o, tmp + i, (size_t)(24 - i));
}

#endif /* BLITZ_H */
