#ifndef BLITZ_INDEX_H
#define BLITZ_INDEX_H

#include "blitz.h"
#include "regex.h"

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
    const SymEntry   *syms_by_hash;
    const uint32_t   *syms_by_file;
    const SymEntry   *syms_file;
    const char       *sym_names;
    uint64_t         *tombstones;
    const uint64_t   *bigrams;

    /* Persistent daemon connection for 0.3us FIONREAD freshness barrier */
    int sock_fd;
    int inotify_fd;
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

/* Lookup a single 24-bit case-folded trigram in hash table */
static inline const TriSlot *blitz_tri_lookup(const BlitzIndex *idx, uint32_t tri) {
    uint32_t mask = idx->hdr->tri_mask;
    uint32_t h = (tri * 2654435761U) & mask;
    const TriSlot *tbl = idx->tri_table;
    while (1) {
        uint32_t kt = tbl[h].key_tag;
        if (kt == 0) return NULL;
        if ((kt & 0xFFFFFFU) == tri) return &tbl[h];
        h = (h + 1) & mask;
    }
}

/* Compute 12-bit bigram bucket from 2 case-folded bytes */
static inline uint32_t blitz_bigram_bucket(uint8_t a, uint8_t b) {
    uint32_t x = (uint32_t)(a & 0x3F);
    uint32_t y = (uint32_t)(b & 0x3F);
    return (x << 6) | y;
}

/* Check if base file_id is tombstoned (modified or deleted in delta) */
static inline bool blitz_is_tombstoned(const BlitzIndex *idx, uint32_t fid) {
    if (!idx->tombstones) return false;
    uint64_t word = __atomic_load_n(&idx->tombstones[fid >> 6], __ATOMIC_ACQUIRE);
    return (word & (1ULL << (fid & 63))) != 0;
}

/* O(1) exact identifier hash-table lookup */
static inline const IdentSlot *blitz_ident_lookup(const BlitzIndex *idx, const char *name, size_t len) {
    if (!idx->ident_table || idx->hdr->ident_mask == 0) return NULL;
    uint64_t hash = blitz_hash64(name, len);
    if (hash == 0) hash = 1;
    uint32_t mask = idx->hdr->ident_mask;
    uint32_t h = (uint32_t)(hash & mask);
    const IdentSlot *tbl = idx->ident_table;
    while (1) {
        uint64_t kh = tbl[h].hash;
        if (kh == 0) return NULL;
        if (kh == hash) return &tbl[h];
        h = (h + 1) & mask;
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

/* File gitignore helper (reused by daemon) */
bool blitz_is_ignored_name(const char *name, bool is_dir);

#endif /* BLITZ_INDEX_H */
