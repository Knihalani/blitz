#ifndef BLITZ_SYMBOLS_H
#define BLITZ_SYMBOLS_H

#include "blitz.h"

typedef struct {
    char     name[96];
    uint16_t name_len;
    uint8_t  kind;
    uint32_t start_line; /* 1-based */
    uint32_t end_line;   /* 1-based inclusive */
    uint32_t sig_off;
    uint16_t sig_len;
} RawSym;

/* Detect language ID from file path extension */
uint8_t blitz_detect_lang(const char *path, size_t len);

/* Short 2-3 char kind label ("fn", "cls", "str", "enm", "trt", "typ", "mth", "cst") */
const char *blitz_sym_kind_str(uint8_t kind);

/* Extract top-level and nested declarations from a source buffer in one fast pass.
 * Returns number of symbols written to out (up to max_out). */
uint32_t blitz_extract_symbols(const uint8_t *buf, size_t len, uint8_t lang,
                               const uint32_t *line_starts, uint32_t num_lines,
                               RawSym *out, uint32_t max_out);

#endif /* BLITZ_SYMBOLS_H */
