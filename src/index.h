#ifndef BLITZ_INDEX_H
#define BLITZ_INDEX_H

#include <fcntl.h>
#include "blitz.h"
#include "regex.h"
#include "lz4_mini.h"
#include "bp32.h"

typedef struct {
    char     root[4096];
    uint64_t root_hash;
    char     idx_path[256];
    char     delta_path[256];
    char     sock_path[256];

    void    *base_map;
    size_t   base_size;
    const BlitzHeader *hdr;

    void    *delta_map;
    size_t   delta_size;
    DeltaRegion *delta;

    /* Convenience pointers into base_map */
    const FileEntry  *files;
    const ChunkEntry *chunks;
    const char       *paths;
    const uint8_t    *arena;
    const uint32_t   *lines;
    const TriSlot    *tri_table;
    const uint8_t    *postings;
    const uint64_t   *bitsets;
    const IdentSlot  *ident_table;
    const uint8_t    *ident_posts;
    const uint32_t   *sym_hash_idx;
    const uint32_t   *syms_by_file;
    const SymEntry   *syms_file;
    const char       *sym_names;
    uint64_t         *tombstones;
    const uint64_t   *bigrams;
    const uint32_t   *call_offsets;
    const uint32_t   *call_edges;

    /* Persistent daemon connection & root dirfd for zero-arena OS page-cache pread() */
    int sock_fd;
    int inotify_fd;
    int root_fd;
    bool loaded;
} BlitzIndex;

/* Resolve repo root from cwd (walks up for .git, else cwd) */
bool blitz_find_root(const char *start_dir, char *out_root, size_t cap);

/* Format /dev/shm paths for a root hash */
void blitz_shm_paths(uint64_t root_hash, char *idx_path, char *delta_path, char *sock_path);

/* Build full index for root and atomically publish to /dev/shm.
 * Returns true on success. */
bool blitz_build_index(const char *root, bool quiet);

/* Open/refresh the persistent in-process cached index for root.
 * Auto-builds + spawns daemon if not yet indexed.
 * Performs FIONREAD freshness barrier so results are 100% up-to-date. */
BlitzIndex *blitz_get_index(const char *root, bool auto_build);

/* Force reload of base mmap (e.g., after compaction or rebuild) */
void blitz_invalidate_cache(void);

/* Lookup a single 24-bit case-folded trigram in 85%-load Lemire fastrange32 hash table */
static inline const TriSlot *blitz_tri_lookup(const BlitzIndex *idx, uint32_t tri) {
    uint32_t cap = idx->hdr->tri_mask;
    if (cap == 0) return NULL;
    uint32_t h = (uint32_t)(((uint64_t)(tri * 2654435761U) * (uint64_t)cap) >> 32);
    const TriSlot *tbl = idx->tri_table;
    while (1) {
        uint32_t kt = tbl[h].key_tag;
        if (kt == 0) return NULL;
        if ((kt & 0xFFFFFFU) == tri) return &tbl[h];
        if (++h == cap) h = 0;
    }
}

/* Compute 10-bit bigram bucket (1024 buckets = 4x leaner bigrams) from 2 case-folded bytes */
static inline uint32_t blitz_bigram_bucket(uint8_t a, uint8_t b) {
    uint32_t x = (uint32_t)(a & 0x1F);
    uint32_t y = (uint32_t)(b & 0x1F);
    return (x << 5) | y;
}

/* Check if base file_id is tombstoned (modified or deleted in delta) */
static inline bool blitz_is_tombstoned(const BlitzIndex *idx, uint32_t fid) {
    if (!idx->tombstones) return false;
    uint64_t word = __atomic_load_n(&idx->tombstones[fid >> 6], __ATOMIC_ACQUIRE);
    return (word & (1ULL << (fid & 63))) != 0;
}

/* O(1) exact identifier 85%-load Lemire fastrange32 hash-table lookup */
static inline const IdentSlot *blitz_ident_lookup(const BlitzIndex *idx, const char *name, size_t len) {
    if (!idx->ident_table || idx->hdr->ident_mask == 0) return NULL;
    uint64_t hash = blitz_hash64(name, len);
    if (hash == 0) hash = 1;
    uint32_t cap = idx->hdr->ident_mask;
    uint32_t h = (uint32_t)(((uint64_t)(uint32_t)(hash ^ (hash >> 32)) * (uint64_t)cap) >> 32);
    const IdentSlot *tbl = idx->ident_table;
    while (1) {
        uint64_t kh = tbl[h].hash;
        if (kh == 0) return NULL;
        if (kh == hash) return &tbl[h];
        if (++h == cap) h = 0;
    }
}

/* Query exact identifier chunks in [file_lo, file_hi). Returns count >= 0. */
int32_t blitz_query_ident_chunks(const BlitzIndex *idx, const char *name, size_t len,
                                 uint32_t file_lo, uint32_t file_hi, uint32_t *out_cids);

/* Find sorted candidate CHUNK IDs matching pattern whose file_id is in [file_lo, file_hi).
 * Writes candidate chunk_ids into out_cids (capacity >= hdr->num_chunks).
 * Returns count of candidate chunks, or -1 if caller should scan all chunks in [file_lo, file_hi). */
int32_t blitz_query_chunks(const BlitzIndex *idx, const BlitzPattern *pat,
                           uint32_t file_lo, uint32_t file_hi,
                           uint32_t *out_cids);

/* Narrow file range [lo, hi) by path prefix via O(log F) binary search */
void blitz_path_prefix_range(const BlitzIndex *idx, const char *prefix, size_t plen,
                             uint32_t *lo_out, uint32_t *hi_out);

/* Exact path lookup via O(log F) binary search; returns file_id or -1 */
int32_t blitz_find_file(const BlitzIndex *idx, const char *rel_path);

/* Binary search line number (0-based) for byte offset within a file */
uint32_t blitz_offset_to_line(const uint32_t *line_starts, uint32_t num_lines, uint32_t byte_off);

/* Find enclosing symbol for a 1-based line number in base file_id, or NULL */
const SymEntry *blitz_enclosing_sym(const BlitzIndex *idx, uint32_t fid, uint32_t line_1);

/* Deduplicated symbol lookup by hash-sorted index */
static inline const SymEntry *blitz_sym_hash(const BlitzIndex *idx, uint32_t i) {
    return &idx->syms_file[idx->sym_hash_idx[i]];
}

/* BLZ8 Zero-Arena OS Page-Cache file reader + byte-budgeted _Thread_local LRU cache:
 * - 0 bytes of source duplicated in /dev/shm .idx (cuts .idx by 17 MB on Eden!)
 * - 0 B TLS RSS when untouched (e.g. `u`, `f`)
 * - 48-slot LRU cache (2 MB total cap) + 2-slot >256 KB cache for ~15 us FFI hits */
#define BLITZ_LZ4_MIN_FILE   1024U
#define BLITZ_LZ4_LARGE_FILE (256U * 1024U)
#define BLITZ_LZ4_MAX_FILE   (16U * 1024U * 1024U)
#define BLITZ_LZ4_SLOTS      48U
#define BLITZ_LZ4_LRU_BUDGET (2U * 1024U * 1024U)

static inline void blitz_read_file_into(const BlitzIndex *idx, const FileEntry *fe, uint8_t *dst) {
    if (idx->hdr->off_lines > idx->hdr->off_arena) {
        if (fe->comp_size > 0) {
            size_t got = lz4_mini_decompress(idx->arena + fe->arena_off, fe->comp_size, dst, fe->size);
            if (got != fe->size) memset(dst, 0, fe->size);
        } else {
            memcpy(dst, idx->arena + fe->arena_off, fe->size);
        }
    } else if (idx->root_fd >= 0 && fe->size > 0) {
        int fd = openat(idx->root_fd, idx->paths + fe->path_off, O_RDONLY);
        if (fd >= 0) {
            size_t got = 0;
            while (got < fe->size) {
                ssize_t r = pread(fd, dst + got, fe->size - got, (off_t)got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            close(fd);
            if (got < fe->size) memset(dst + got, 0, fe->size - got);
        } else {
            memset(dst, 0, fe->size);
        }
    } else if (fe->size > 0) {
        memset(dst, 0, fe->size);
    }
    memset(dst + fe->size, 0, 32); /* AVX2 32B zero pad */
}

static inline const uint8_t *blitz_file_data(const BlitzIndex *idx, uint32_t fid) {
    const FileEntry *fe = &idx->files[fid];
    if (idx->hdr->off_lines > idx->hdr->off_arena && fe->comp_size == 0) {
        return idx->arena + fe->arena_off;
    }
    if (fe->size == 0 || fe->size > BLITZ_LZ4_MAX_FILE) {
        static const uint8_t empty_pad[64] = {0};
        return empty_pad;
    }
    typedef struct { uint8_t *buf; size_t cap; uint64_t gen; uint32_t fid; uint32_t age; } Lz4Slot;
    uint64_t gen = idx->hdr->generation;
    if (fe->size > BLITZ_LZ4_LARGE_FILE) {
        static _Thread_local Lz4Slot big[2] = {{0},{0}};
        static _Thread_local uint32_t btick = 0;
        for (int bi = 0; bi < 2; bi++) {
            if (big[bi].buf && big[bi].gen == gen && big[bi].fid == fid) {
                big[bi].age = ++btick; return big[bi].buf;
            }
        }
        int bi = (big[0].age <= big[1].age) ? 0 : 1;
        size_t need = (size_t)fe->size + 64U;
        if (big[bi].cap < need) {
            uint8_t *nb = (uint8_t *)realloc(big[bi].buf, need);
            if (!nb) { static const uint8_t empty_pad[64] = {0}; return empty_pad; }
            big[bi].buf = nb; big[bi].cap = need;
        }
        blitz_read_file_into(idx, fe, big[bi].buf);
        big[bi].gen = gen; big[bi].fid = fid; big[bi].age = ++btick;
        return big[bi].buf;
    }
    static _Thread_local Lz4Slot  slots[BLITZ_LZ4_SLOTS];
    static _Thread_local size_t   lru_bytes = 0;
    static _Thread_local uint32_t tick = 0;
    uint32_t best = 0;
    uint32_t oldest = UINT32_MAX;
    for (uint32_t i = 0; i < BLITZ_LZ4_SLOTS; i++) {
        if (slots[i].buf && slots[i].gen == gen && slots[i].fid == fid) {
            slots[i].age = ++tick;
            return slots[i].buf;
        }
        if (slots[i].age < oldest) { oldest = slots[i].age; best = i; }
    }
    Lz4Slot *s = &slots[best];
    size_t need = (size_t)fe->size + 64U;
    if (s->cap < need) {
        while (lru_bytes + need > BLITZ_LZ4_LRU_BUDGET) {
            uint32_t ev = UINT32_MAX; uint32_t ev_age = UINT32_MAX;
            for (uint32_t i = 0; i < BLITZ_LZ4_SLOTS; i++) {
                if (i != best && slots[i].buf && slots[i].age < ev_age) { ev_age = slots[i].age; ev = i; }
            }
            if (ev == UINT32_MAX) break;
            free(slots[ev].buf);
            lru_bytes -= slots[ev].cap;
            memset(&slots[ev], 0, sizeof(slots[ev]));
        }
        uint8_t *nb = (uint8_t *)realloc(s->buf, need);
        if (!nb) { static const uint8_t empty_pad[64] = {0}; return empty_pad; }
        lru_bytes += (need - s->cap);
        s->buf = nb; s->cap = need;
    }
    blitz_read_file_into(idx, fe, s->buf);
    s->gen = gen;
    s->fid = fid;
    s->age = ++tick;
    return s->buf;
}

/* 1-byte line-length stream + 64-line checkpoints decoder (BLITZ_HDR_LINES_COMP):
 * - O(1) random line offset via 64-line checkpoints (`blitz_line_start`)
 * - Thread-local 16-slot LRU full-file decoder (`blitz_file_lines`)
 * - 100% backwards-compatible with uncompressed uint32_t line tables */
static inline uint32_t blitz_line_start(const BlitzIndex *idx, uint32_t fid, uint32_t line0) {
    const FileEntry *fe = &idx->files[fid];
    if (!(idx->hdr->reserved & BLITZ_HDR_LINES_COMP)) {
        return idx->lines[fe->line_off + line0];
    }
    if (line0 == 0 || fe->num_lines == 0) return 0;
    if (line0 > fe->num_lines) line0 = fe->num_lines;
    const uint8_t *base = (const uint8_t *)idx->lines + fe->line_off;
    uint32_t n_ckpts = (fe->num_lines + 63u) >> 6;
    const uint32_t *ckpt_byte = (const uint32_t *)base;
    const uint32_t *ckpt_str  = ckpt_byte + n_ckpts;
    const uint8_t  *stream    = (const uint8_t *)(ckpt_str + n_ckpts);
    uint32_t k = (line0 - 1u) >> 6;
    if (k >= n_ckpts) k = n_ckpts - 1u;
    uint32_t cur = ckpt_byte[k];
    const uint8_t *p = stream + ckpt_str[k];
    uint32_t rem = line0 - (k << 6);
    for (uint32_t i = 0; i < rem; i++) {
        uint8_t b = *p++;
        if (__builtin_expect(b < 255, 1)) cur += b;
        else { uint32_t d; memcpy(&d, p, 4); p += 4; cur += d; }
    }
    return cur;
}

static inline const uint32_t *blitz_file_lines(const BlitzIndex *idx, uint32_t fid) {
    const FileEntry *fe = &idx->files[fid];
    if (!(idx->hdr->reserved & BLITZ_HDR_LINES_COMP)) {
        return idx->lines + fe->line_off;
    }
    static const uint32_t empty_lines[2] = {0, 0};
    if (fe->num_lines == 0) return empty_lines;
    typedef struct { uint32_t *buf; uint32_t cap; uint64_t gen; uint32_t fid; uint32_t age; } LineSlot;
    static _Thread_local LineSlot lslots[16];
    static _Thread_local uint32_t ltick = 0;
    uint64_t gen = idx->hdr->generation;
    uint32_t best = 0, oldest = UINT32_MAX;
    for (uint32_t i = 0; i < 16; i++) {
        if (lslots[i].buf && lslots[i].gen == gen && lslots[i].fid == fid) {
            lslots[i].age = ++ltick;
            return lslots[i].buf;
        }
        if (lslots[i].age < oldest) { oldest = lslots[i].age; best = i; }
    }
    LineSlot *s = &lslots[best];
    uint32_t need = fe->num_lines + 1u;
    if (s->cap < need) {
        uint32_t *nb = (uint32_t *)realloc(s->buf, (size_t)need * sizeof(uint32_t));
        if (!nb) return empty_lines;
        s->buf = nb; s->cap = need;
    }
    const uint8_t *base = (const uint8_t *)idx->lines + fe->line_off;
    uint32_t n_ckpts = (fe->num_lines + 63u) >> 6;
    const uint8_t *p = base + (size_t)n_ckpts * 8u;
    uint32_t *dst = s->buf;
    uint32_t cur = 0;
    dst[0] = 0;
    for (uint32_t i = 0; i < fe->num_lines; i++) {
        uint8_t b = *p++;
        if (__builtin_expect(b < 255, 1)) cur += b;
        else { uint32_t d; memcpy(&d, p, 4); p += 4; cur += d; }
        dst[i + 1] = cur;
    }
    s->gen = gen;
    s->fid = fid;
    s->age = ++ltick;
    return dst;
}

/* File gitignore helper (reused by daemon) */
bool blitz_is_ignored_name(const char *name, bool is_dir);

#endif /* BLITZ_INDEX_H */
