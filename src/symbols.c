#include "symbols.h"
#include <string.h>

uint8_t blitz_detect_lang(const char *path, size_t len) {
    const char *dot = NULL;
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '.') { dot = path + i; break; }
        if (path[i - 1] == '/') break;
    }
    if (!dot) return LANG_OTHER;
    size_t elen = (size_t)((path + len) - dot);
    if (elen == 1) {
        if (dot[0] == 'c' || dot[0] == 'h') return LANG_C;
    } else if (elen == 2) {
        if (memcmp(dot, "py", 2) == 0) return LANG_PY;
        if (memcmp(dot, "rs", 2) == 0) return LANG_RUST;
        if (memcmp(dot, "ts", 2) == 0) return LANG_TS;
        if (memcmp(dot, "js", 2) == 0) return LANG_JS;
        if (memcmp(dot, "go", 2) == 0) return LANG_GO;
        if (memcmp(dot, "cc", 2) == 0 || memcmp(dot, "hh", 2) == 0) return LANG_CPP;
        if (memcmp(dot, "sh", 2) == 0) return LANG_SH;
        if (memcmp(dot, "md", 2) == 0) return LANG_MD;
    } else if (elen == 3) {
        if (memcmp(dot, "cpp", 3) == 0 || memcmp(dot, "hpp", 3) == 0 || memcmp(dot, "cxx", 3) == 0) return LANG_CPP;
        if (memcmp(dot, "tsx", 3) == 0 || memcmp(dot, "mts", 3) == 0 || memcmp(dot, "cts", 3) == 0) return LANG_TS;
        if (memcmp(dot, "jsx", 3) == 0 || memcmp(dot, "mjs", 3) == 0 || memcmp(dot, "cjs", 3) == 0) return LANG_JS;
        if (memcmp(dot, "pyi", 3) == 0) return LANG_PY;
    } else if (elen == 4) {
        if (memcmp(dot, "java", 4) == 0) return LANG_JAVA;
        if (memcmp(dot, "json", 4) == 0) return LANG_JSON;
        if (memcmp(dot, "bash", 4) == 0) return LANG_SH;
    }
    return LANG_OTHER;
}

const char *blitz_sym_kind_str(uint8_t kind) {
    switch (kind) {
        case SYM_FN:     return "fn";
        case SYM_METHOD: return "mth";
        case SYM_CLASS:  return "cls";
        case SYM_STRUCT: return "str";
        case SYM_ENUM:   return "enm";
        case SYM_TRAIT:  return "trt";
        case SYM_TYPE:   return "typ";
        case SYM_CONST:  return "cst";
        default:         return "sym";
    }
}

static inline bool is_ident_start(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static inline bool is_ident_char(uint8_t c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static inline bool kw_match(const uint8_t *p, const uint8_t *end, const char *kw, size_t klen) {
    if ((size_t)(end - p) < klen) return false;
    if (memcmp(p, kw, klen) != 0) return false;
    if ((size_t)(end - p) > klen && is_ident_char(p[klen])) return false;
    return true;
}

static inline const uint8_t *skip_ws(const uint8_t *p, const uint8_t *end) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p;
}

static uint16_t read_ident(const uint8_t *p, const uint8_t *end, char *dst, size_t cap) {
    if (p >= end || !is_ident_start(*p)) return 0;
    size_t n = 0;
    while (p + n < end && is_ident_char(p[n]) && n + 1 < cap) {
        dst[n] = (char)p[n];
        n++;
    }
    dst[n] = '\0';
    return (uint16_t)n;
}

/* Estimate end_line for brace-delimited languages by scanning braces from start_line */
static uint32_t find_brace_end(const uint8_t *buf, size_t len,
                               const uint32_t *line_starts, uint32_t num_lines,
                               uint32_t start_line_0) {
    size_t off = line_starts[start_line_0];
    int depth = 0;
    bool seen_open = false;
    uint32_t cur_line = start_line_0;
    uint32_t max_scan_lines = 2000;
    uint32_t end_limit = (start_line_0 + max_scan_lines < num_lines) ? start_line_0 + max_scan_lines : num_lines;
    size_t byte_limit = line_starts[end_limit];
    if (byte_limit > len) byte_limit = len;

    bool in_str = false;
    bool in_block_comment = false;
    uint8_t quote = 0;
    for (size_t i = off; i < byte_limit; i++) {
        uint8_t c = buf[i];
        if (c == '\n') {
            cur_line++;
            if (!seen_open && !in_block_comment && cur_line > start_line_0 + 6) return start_line_0 + 1;
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && i + 1 < byte_limit && buf[i + 1] == '/') {
                in_block_comment = false;
                i++;
            }
            continue;
        }
        if (in_str) {
            if (c == '\\') { i++; continue; }
            if (c == quote) in_str = false;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') { in_str = true; quote = c; continue; }
        if (c == '/' && i + 1 < byte_limit && buf[i + 1] == '/') {
            while (i < byte_limit && buf[i] != '\n') i++;
            if (i < byte_limit && buf[i] == '\n') cur_line++;
            continue;
        }
        if (c == '/' && i + 1 < byte_limit && buf[i + 1] == '*') {
            in_block_comment = true;
            i++;
            continue;
        }
        if (c == '{') {
            depth++;
            seen_open = true;
        } else if (c == '}') {
            if (depth > 0) depth--;
            if (seen_open && depth == 0) return cur_line + 1;
        } else if (c == ';' && !seen_open) {
            return cur_line + 1;
        }
    }
    return start_line_0 + 1;
}

/* Python indentation-based end_line finder (tracks multiline signature parens!) */
static uint32_t find_py_end(const uint8_t *buf, const uint32_t *line_starts,
                            uint32_t num_lines, uint32_t start_line_0, int base_indent) {
    uint32_t last_nonempty = start_line_0;
    int paren_depth = 0;
    bool in_sig = true;
    for (uint32_t ln = start_line_0; ln < num_lines; ln++) {
        const uint8_t *p = buf + line_starts[ln];
        const uint8_t *e = buf + line_starts[ln + 1];
        if (in_sig) {
            for (const uint8_t *c = p; c < e; c++) {
                if (*c == '#') break;
                if (*c == '(' || *c == '[' || *c == '{') paren_depth++;
                else if ((*c == ')' || *c == ']' || *c == '}') && paren_depth > 0) paren_depth--;
                else if (*c == ':' && paren_depth == 0) { in_sig = false; break; }
            }
            last_nonempty = ln;
            continue;
        }
        int ind = 0;
        while (p < e && (*p == ' ' || *p == '\t')) {
            ind += (*p == '\t') ? 4 : 1;
            p++;
        }
        if (p == e || *p == '\n' || *p == '\r' || *p == '#') continue;
        if (ind <= base_indent) break;
        last_nonempty = ln;
    }
    return last_nonempty + 1;
}

uint32_t blitz_extract_symbols(const uint8_t *buf, size_t len, uint8_t lang,
                               const uint32_t *line_starts, uint32_t num_lines,
                               RawSym *out, uint32_t max_out) {
    if (lang == LANG_OTHER || lang == LANG_JSON || lang == LANG_MD || num_lines == 0) return 0;
    uint32_t count = 0;

    for (uint32_t ln = 0; ln < num_lines && count < max_out; ln++) {
        size_t s_off = line_starts[ln];
        size_t e_off = line_starts[ln + 1];
        while (e_off > s_off && (buf[e_off - 1] == '\n' || buf[e_off - 1] == '\r')) e_off--;
        if (e_off <= s_off) continue;

        const uint8_t *line = buf + s_off;
        const uint8_t *end = buf + e_off;
        const uint8_t *p = line;
        int indent = 0;
        while (p < end && (*p == ' ' || *p == '\t')) {
            indent += (*p == '\t') ? 4 : 1;
            p++;
        }
        if (p >= end) continue;
        /* Skip comments */
        if (*p == '#' || (*p == '/' && p + 1 < end && (p[1] == '/' || p[1] == '*')) || *p == '*') continue;

        char name[96];
        uint16_t nlen = 0;
        uint8_t kind = 0;

        if (lang == LANG_PY) {
            const uint8_t *q = p;
            if (kw_match(q, end, "async", 5)) q = skip_ws(q + 5, end);
            if (kw_match(q, end, "def", 3)) {
                q = skip_ws(q + 3, end);
                nlen = read_ident(q, end, name, sizeof(name));
                kind = (indent > 0) ? SYM_METHOD : SYM_FN;
            } else if (kw_match(q, end, "class", 5)) {
                q = skip_ws(q + 5, end);
                nlen = read_ident(q, end, name, sizeof(name));
                kind = SYM_CLASS;
            }
            if (nlen > 0) {
                RawSym *sym = &out[count++];
                memcpy(sym->name, name, nlen + 1);
                sym->name_len = nlen;
                sym->kind = kind;
                sym->start_line = ln + 1;
                sym->end_line = find_py_end(buf, line_starts, num_lines, ln, indent);
                sym->sig_off = (uint32_t)(p - buf);
                size_t slen = (size_t)(end - p);
                sym->sig_len = (uint16_t)(slen > 160 ? 160 : slen);
            }
            continue;
        }

        if (lang == LANG_RUST) {
            const uint8_t *q = p;
            /* Skip pub(...) / async / unsafe / const / extern */
            for (int iter = 0; iter < 4; iter++) {
                if (kw_match(q, end, "pub", 3)) {
                    q += 3;
                    if (q < end && *q == '(') { while (q < end && *q != ')') q++; if (q < end) q++; }
                    q = skip_ws(q, end);
                } else if (kw_match(q, end, "async", 5)) { q = skip_ws(q + 5, end); }
                else if (kw_match(q, end, "unsafe", 6)) { q = skip_ws(q + 6, end); }
                else if (kw_match(q, end, "const", 5)) { q = skip_ws(q + 5, end); }
                else break;
            }
            if (kw_match(q, end, "fn", 2)) { q = skip_ws(q + 2, end); nlen = read_ident(q, end, name, sizeof(name)); kind = (indent > 0) ? SYM_METHOD : SYM_FN; }
            else if (kw_match(q, end, "struct", 6)) { q = skip_ws(q + 6, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_STRUCT; }
            else if (kw_match(q, end, "enum", 4)) { q = skip_ws(q + 4, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_ENUM; }
            else if (kw_match(q, end, "trait", 5)) { q = skip_ws(q + 5, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_TRAIT; }
            else if (kw_match(q, end, "type", 4)) { q = skip_ws(q + 4, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_TYPE; }
            else if (kw_match(q, end, "impl", 4)) {
                q = skip_ws(q + 4, end);
                if (q < end && *q == '<') { while (q < end && *q != '>') q++; if (q < end) q = skip_ws(q + 1, end); }
                nlen = read_ident(q, end, name, sizeof(name));
                kind = SYM_STRUCT;
            }
        } else if (lang == LANG_TS || lang == LANG_JS) {
            const uint8_t *q = p;
            if (kw_match(q, end, "import", 6)) continue;
            for (int iter = 0; iter < 4; iter++) {
                if (kw_match(q, end, "export", 6)) q = skip_ws(q + 6, end);
                else if (kw_match(q, end, "default", 7)) q = skip_ws(q + 7, end);
                else if (kw_match(q, end, "declare", 7)) q = skip_ws(q + 7, end);
                else if (kw_match(q, end, "async", 5)) q = skip_ws(q + 5, end);
                else if (kw_match(q, end, "abstract", 8)) q = skip_ws(q + 8, end);
                else break;
            }
            if (kw_match(q, end, "function", 8)) { q = skip_ws(q + 8, end); if (q < end && *q == '*') q = skip_ws(q + 1, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_FN; }
            else if (kw_match(q, end, "class", 5)) { q = skip_ws(q + 5, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_CLASS; }
            else if (kw_match(q, end, "interface", 9)) { q = skip_ws(q + 9, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_TRAIT; }
            else if (kw_match(q, end, "type", 4)) {
                const uint8_t *r = skip_ws(q + 4, end);
                char tmp[96];
                uint16_t tl = read_ident(r, end, tmp, sizeof(tmp));
                if (tl > 0) {
                    const uint8_t *after = skip_ws(r + tl, end);
                    /* Require `type Foo =` or `type Foo<...>` — never match `import { type Foo,`! */
                    if (after < end && (*after == '=' || *after == '<')) {
                        memcpy(name, tmp, tl + 1);
                        nlen = tl;
                        kind = SYM_TYPE;
                    }
                }
            }
            else if (kw_match(q, end, "enum", 4)) { q = skip_ws(q + 4, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_ENUM; }
            else if (indent == 0 && (kw_match(q, end, "const", 5) || kw_match(q, end, "let", 3))) {
                const uint8_t *r = skip_ws(q + (q[0] == 'c' ? 5 : 3), end);
                char tmp[96];
                uint16_t tl = read_ident(r, end, tmp, sizeof(tmp));
                if (tl > 0) {
                    /* Check if arrow function `= (...) =>` or `= async (...) =>` */
                    if (memmem(r + tl, (size_t)(end - (r + tl)), "=>", 2) != NULL) {
                        memcpy(name, tmp, tl + 1);
                        nlen = tl;
                        kind = SYM_FN;
                    }
                }
            } else if (indent > 0) {
                /* Class method: `[public|private|protected|static|async|override|readonly|get|set] name[<...>](...)` */
                const uint8_t *mq = p;
                for (int miter = 0; miter < 5; miter++) {
                    if (kw_match(mq, end, "public", 6)) mq = skip_ws(mq + 6, end);
                    else if (kw_match(mq, end, "private", 7)) mq = skip_ws(mq + 7, end);
                    else if (kw_match(mq, end, "protected", 9)) mq = skip_ws(mq + 9, end);
                    else if (kw_match(mq, end, "static", 6)) mq = skip_ws(mq + 6, end);
                    else if (kw_match(mq, end, "async", 5)) mq = skip_ws(mq + 5, end);
                    else if (kw_match(mq, end, "override", 8)) mq = skip_ws(mq + 8, end);
                    else if (kw_match(mq, end, "readonly", 8)) mq = skip_ws(mq + 8, end);
                    else if (kw_match(mq, end, "abstract", 8)) mq = skip_ws(mq + 8, end);
                    else if (kw_match(mq, end, "get", 3)) mq = skip_ws(mq + 3, end);
                    else if (kw_match(mq, end, "set", 3)) mq = skip_ws(mq + 3, end);
                    else break;
                }
                char tmp[96];
                uint16_t tl = read_ident(mq, end, tmp, sizeof(tmp));
                if (tl >= 2) {
                    const uint8_t *after = mq + tl;
                    /* Skip optional generic params `<T>` */
                    if (after < end && *after == '<') {
                        int gdepth = 0;
                        while (after < end) {
                            if (*after == '<') gdepth++;
                            else if (*after == '>') { gdepth--; if (gdepth == 0) { after++; break; } }
                            after++;
                        }
                    }
                    if (after < end && *after == '(') {
                        /* Exclude control-flow keywords and require method body/signature marker */
                        bool is_kw = (tl == 2 && memcmp(tmp, "if", 2) == 0) ||
                                     (tl == 3 && (memcmp(tmp, "for", 3) == 0 || memcmp(tmp, "new", 3) == 0)) ||
                                     (tl == 4 && memcmp(tmp, "else", 4) == 0) ||
                                     (tl == 5 && (memcmp(tmp, "while", 5) == 0 || memcmp(tmp, "catch", 5) == 0 ||
                                                  memcmp(tmp, "super", 5) == 0 || memcmp(tmp, "await", 5) == 0 ||
                                                  memcmp(tmp, "throw", 5) == 0)) ||
                                     (tl == 6 && (memcmp(tmp, "switch", 6) == 0 || memcmp(tmp, "return", 6) == 0 ||
                                                  memcmp(tmp, "typeof", 6) == 0 || memcmp(tmp, "delete", 6) == 0));
                        uint8_t last_ch = end[-1];
                        if (!is_kw && (memchr(after, '{', (size_t)(end - after)) != NULL ||
                                       last_ch == ')' || last_ch == '{')) {
                            if (last_ch != ';' && last_ch != ',') {
                                memcpy(name, tmp, tl + 1);
                                nlen = tl;
                                kind = SYM_METHOD;
                            }
                        }
                    }
                }
            }
        } else if (lang == LANG_GO) {
            const uint8_t *q = p;
            if (kw_match(q, end, "func", 4)) {
                q = skip_ws(q + 4, end);
                if (q < end && *q == '(') {
                    /* Method receiver: func (r *Recv) Name(...) */
                    while (q < end && *q != ')') q++;
                    if (q < end) q = skip_ws(q + 1, end);
                    nlen = read_ident(q, end, name, sizeof(name));
                    kind = SYM_METHOD;
                } else {
                    nlen = read_ident(q, end, name, sizeof(name));
                    kind = SYM_FN;
                }
            } else if (kw_match(q, end, "type", 4)) {
                q = skip_ws(q + 4, end);
                nlen = read_ident(q, end, name, sizeof(name));
                kind = SYM_TYPE;
            }
        } else if (lang == LANG_C || lang == LANG_CPP || lang == LANG_JAVA) {
            bool allow_line = (indent == 0) || ((lang == LANG_CPP || lang == LANG_JAVA) && indent <= 12);
            if (allow_line && *p != '#' && *p != '{' && *p != '}' && !kw_match(p, end, "public", 6) &&
                !kw_match(p, end, "private", 7) && !kw_match(p, end, "protected", 9)) {
                const uint8_t *q = p;
                if (indent == 0 && kw_match(q, end, "struct", 6)) { q = skip_ws(q + 6, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_STRUCT; }
                else if (indent == 0 && kw_match(q, end, "class", 5)) { q = skip_ws(q + 5, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_CLASS; }
                else if (indent == 0 && kw_match(q, end, "enum", 4)) { q = skip_ws(q + 4, end); if (kw_match(q, end, "class", 5)) q = skip_ws(q + 5, end); nlen = read_ident(q, end, name, sizeof(name)); kind = SYM_ENUM; }
                else {
                    /* Detect C/C++/Java function or class method: `... name(...) {` or `... name(...)` */
                    const uint8_t *lparen = (const uint8_t *)memchr(p, '(', (size_t)(end - p));
                    if (lparen && lparen > p && !memchr(p, '=', (size_t)(lparen - p))) {
                        bool has_brace = (memchr(lparen, '{', (size_t)(end - lparen)) != NULL);
                        bool has_semi = (memchr(lparen, ';', (size_t)(end - lparen)) != NULL);
                        if (!has_semi || has_brace) {
                            const uint8_t *nm_end = lparen;
                            while (nm_end > p && (nm_end[-1] == ' ' || nm_end[-1] == '\t')) nm_end--;
                            const uint8_t *nm_start = nm_end;
                            while (nm_start > p && is_ident_char(nm_start[-1])) nm_start--;
                            /* For indented C++/Java methods, require a return type/modifier before nm_start */
                            bool has_prefix = (indent == 0) || (nm_start > p);
                            size_t nl = (size_t)(nm_end - nm_start);
                            if (has_prefix && nl > 0 && nl < sizeof(name) && is_ident_start(*nm_start)) {
                                if (!kw_match(nm_start, nm_end, "if", 2) &&
                                    !kw_match(nm_start, nm_end, "for", 3) &&
                                    !kw_match(nm_start, nm_end, "while", 5) &&
                                    !kw_match(nm_start, nm_end, "switch", 6) &&
                                    !kw_match(nm_start, nm_end, "catch", 5) &&
                                    !kw_match(nm_start, nm_end, "return", 6) &&
                                    !kw_match(nm_start, nm_end, "sizeof", 6)) {
                                    memcpy(name, nm_start, nl);
                                    name[nl] = '\0';
                                    nlen = (uint16_t)nl;
                                    kind = (indent > 0) ? SYM_METHOD : SYM_FN;
                                }
                            }
                        }
                    }
                }
            }
        } else if (lang == LANG_SH) {
            const uint8_t *q = p;
            if (kw_match(q, end, "function", 8)) {
                q = skip_ws(q + 8, end);
                nlen = read_ident(q, end, name, sizeof(name));
                kind = SYM_FN;
            } else if (indent == 0 && is_ident_start(*q)) {
                char tmp[96];
                uint16_t tl = read_ident(q, end, tmp, sizeof(tmp));
                const uint8_t *r = skip_ws(q + tl, end);
                if (tl > 0 && r + 1 < end && r[0] == '(' && r[1] == ')') {
                    memcpy(name, tmp, tl + 1);
                    nlen = tl;
                    kind = SYM_FN;
                }
            }
        }

        if (nlen > 0) {
            RawSym *sym = &out[count++];
            memcpy(sym->name, name, nlen + 1);
            sym->name_len = nlen;
            sym->kind = kind;
            sym->start_line = ln + 1;
            sym->end_line = find_brace_end(buf, len, line_starts, num_lines, ln);
            sym->sig_off = (uint32_t)(p - buf);
            size_t slen = (size_t)(end - p);
            sym->sig_len = (uint16_t)(slen > 160 ? 160 : slen);
        }
    }

    return count;
}
