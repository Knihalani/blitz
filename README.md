# blitz

14 single-token, zero-fork, AVX2-accelerated shell commands for coding agents.

## Commands (1 token each)

| Cmd | Role | Replaces |
|-----|------|----------|
| `w` | PageRank / cross-file reference-ranked repo map (`w -m 20`, `w -T 500`) | manual repo exploration / Aider map |
| `q` | Indexed code search (`-iwFclS`, `-C/-A/-B`, `-T <tokens>`, `-g`, `--raw`) | `grep`, `rg` |
| `f` | Directory-factored file finder (`-c`, `-1`, `-e ext`, `-m N`) | `find`, `fd`, `rg --files` |
| `v` | File range viewer (`v a.c:10-40`, `-s` AST skeleton, `-d` dedent, `-n`) | `cat`, `sed`, `head` |
| `o` | Symbol outline (`-k kind`, `-m term`, `-c`) | `ctags`, `tree-sitter` |
| `k` | Symbol definitions (`D`) + references (`R`) in one call | LSP / grep chains |
| `g` | Call graph (`<=` callers, `=>` callees) & reverse-import impact (`g -i file`) | static analysis / grep chains |
| `n` | Multi-literal frequency counter (`n foo,bar,baz`) + 1 example each | repeated `rg -c` |
| `j` | Native zero-startup JSON schema explorer & dot-path query (`j package.json scripts`) | `jq`, `cat` |
| `e` | Surgical in-place editor (`e -s\|-a OLD NEW FILE`) | `sed`, python one-liners |
| `t` | Token-compressed test/build runner (strips ANSI + passing noise) | raw `pytest`/`bun test`/`make` |
| `u` | Compact git status + diff (`u`, `u -L`, `u -p`) | `git status`, `git diff` |
| `b` | Batch multiple commands in 1 tool call (`b w -m 10 :: g foo :: v -s a.ts`) | multiple shell tool calls |
| `z` | Index status (`z`), rebuild (`z -r`), stop (`z -k`), agent prompt (`z -p`), bench (`z -b`) | — |

## Architecture (`BLZ3`)

1. **Zero-fork Bash loadable builtin (`libblitz.so`)** — loads all 14 commands directly into Bash's address space (`enable -f ~/.local/lib/blitz/libblitz.so q f v o k n u b z w g j t e`), eliminating `fork`/`exec`/linker overhead. Standalone symlinks are also installed in `~/.local/bin`.
2. **Zero-copy `/dev/shm` `BLZ3` mmap index** — 64B-aligned source arena (+32B pad for safe AVX2 loads), pre-indexed line offsets, 4 KiB line-aligned chunks, 3-tier hybrid trigram index (inline IDs for `df <= 3`, AVX2 256-bit raw chunk bitsets for dense trigrams, delta-varint otherwise), 4096-bucket bigram bitsets, $O(1)$ exact-identifier inverted index (`IdentSlot` with cross-file `file_df` for instant PageRank), and hash-sorted symbol table.
3. **Zero-staleness `inotify` daemon** — background daemon maintains a lock-free `/dev/shm` delta overlay and passes its `inotify` fd via `SCM_RIGHTS` for a ~0.3 µs `ioctl(FIONREAD)` barrier before every query (0 ms staleness on edits, creates, deletes).
4. **Custom SIMD + Regex engine** — AVX2 `simd_memmem`/`simd_memcasemem`, 256-bit `_mm256_and_si256` chunk-bitset intersection, ordered multi-literal regex prefiltering, and a zero-allocation 128-state bit-parallel Thompson NFA bytecode regex engine.
5. **Frontier token compression** — directory-prefix factoring, leading/trailing whitespace dedent, match-centered clipping, AST skeleton folding (`v -s`), token-budget packing (`q -T <tokens>`), JSON schema summarization (`j`), and test noise stripping (`t`).

## Install & Usage

```bash
make && make install
enable -f ~/.local/lib/blitz/libblitz.so q f v o k n u b z w g j t e
z -p   # prints ~180-token agent system prompt
```

## Benchmarks (`bench/bench_frontier.py`)

### 1. Real Production Repo (`Knihalani/Eden`: 2,897 files, 565,650 lines, 37.4 MB)

| Query | `grep` | `rg` | `cops` | `blitz` builtin | `blitz` C core | vs `rg` | vs `grep` |
|-------|-------:|-----:|-------:|----------------:|---------------:|--------:|----------:|
| `pushGate` (58 hits) | 82,903 µs | 24,148 µs | 6,881 µs | 28.5 µs | 9.16 µs | 849x | 2,914x |
| `pushGate -w` ($O(1)$ ident) | 66,258 µs | 23,864 µs | 6,383 µs | 27.5 µs | 9.41 µs | 868x | 2,411x |
| `BM25` (181 hits) | 51,195 µs | 27,564 µs | 5,940 µs | 45.6 µs | 21.57 µs | 604x | 1,122x |
| `EDEN_MEMDEBUG` (0 hits) | 74,348 µs | 29,344 µs | 30,410 µs | 19.7 µs | 0.49 µs | 1,489x | 3,772x |
| `regex: export\s+function\s+\w+` | 79,632 µs | 34,242 µs | 6,764 µs | 4,499 µs | — | 8x | 18x |

### 2. Large-Scale Monorepo Proof (32,410 files, 6,435,606 lines, 324.4 MB real source)

| Query | `grep -rnF` | `rg` | `blitz` builtin | `blitz` C core | C vs `rg` | C vs `grep` |
|-------|------------:|-----:|----------------:|---------------:|----------:|------------:|
| Rare needle (1 hit) | 504,642 µs | 226,050 µs | 31.5 µs | 12.06 µs | **18,744x** | **41,844x** |
| Absent ident (0 hits) | 616,990 µs | 203,118 µs | 19.2 µs | **0.39 µs** | **520,815x** | **1,582,025x** |

### 3. 6-Step Coding Agent Workflow on `Knihalani/Eden`

*Orient -> find `pushGate` callers -> inspect `partner-core.ts` -> search `BM25` with `-C2` -> inspect `package.json` scripts -> `git status`*

| Agent Stack | Tool Calls | Total Latency | Total Tokens | Speedup | Token Cut |
|-------------|-----------:|--------------:|-------------:|--------:|----------:|
| Standard Unix (`grep`/`find`/`cat`/`git`) | 6 | 231.82 ms | 61,980 | 20x | 96.5% |
| Frontier CLI (`rg`/`cat`/`git`) | 6 | 67.84 ms | 47,478 | 6x | 95.4% |
| COPS (`rg \| context_output` + `sed`) | 6 | 37.35 ms | 2,977 | 3x | 26.6% |
| **BLITZ** (`b w :: g :: v -s :: q -T :: j :: u`) | **1** | **11.48 ms** | **2,184** | baseline | baseline |
