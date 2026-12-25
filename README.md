# blitz

Single-token, zero-fork, AVX2-accelerated shell commands for coding agents.

## Commands (1 token each)

| Cmd | Role | Replaces |
|-----|------|----------|
| `q` | Search code (literal, `-i`, `-w`, `-F`, regex, `-C/-A/-B`, `-c`, `-l`, `-S`, `-g`) | `grep`, `rg` |
| `f` | Find files (substring/glob, `-e ext`, `-c`, directory-factored output) | `find`, `fd`, `rg --files` |
| `v` | Read file line ranges (`v a.c:10-40 b.c:1-20`, `-n` line numbers, `-W` clip) | `sed`, `head`, `cat` |
| `o` | Code outline (indexed definitions: functions, structs, classes, traits, types) | `ctags`, `tree-sitter` |
| `k` | Jump to symbol definitions (`D`) + references (`R`) in one call | LSP / grep chains |
| `n` | Multi-literal frequency counter (`n foo,bar,baz`) with one example each | repeated `rg -c` |
| `u` | Compact git status + diff (`u`, `u -d`, `u -s`) | `git status`, `git diff` |
| `b` | Batch multiple commands in one call (`b f -c :: q foo :: k bar`) | multiple shell calls |
| `z` | Index status (`z`), rebuild (`z -r`), stop daemon (`z -k`), microbench (`z -b pat`) | — |

## Architecture

1. **Zero-fork Bash loadable builtin (`libblitz.so`)** — loads all 9 commands directly into Bash's address space (`enable -f ~/.local/lib/blitz/libblitz.so q f v o k n u b z`), eliminating `fork`/`exec`/dynamic-linker overhead. Standalone CLI symlinks (`~/.local/bin/{q,f,v,o,k,n,u,b,z}`) are also installed for subshells/non-Bash use.
2. **Zero-copy `/dev/shm` binary mmap index (`BLZ2`)** — stores source arena (64B-aligned, 32B-padded for safe AVX2 reads), pre-computed line-offset tables, 4 KiB line-aligned chunks, 3-tier hybrid trigram index (inline IDs for `df <= 3`, raw chunk bitsets for dense trigrams, delta-varint postings otherwise), 4096-bucket bigram bitsets for 2-byte queries, and a hash-sorted symbol table.
3. **Zero-staleness real-time daemon (`inotify` + `SCM_RIGHTS` + `FIONREAD`)** — background daemon watches the repo and writes edits to a lock-free `/dev/shm` delta overlay. Clients receive the daemon's `inotify` fd via `SCM_RIGHTS` and run a single ~0.3 µs `ioctl(FIONREAD)` barrier before every query, guaranteeing 0 ms staleness after edits, creates, and deletes.
4. **AVX2 SIMD kernels** — custom `simd_memmem`, `simd_memcasemem`, newline indexer, and NUL detector using rarest-byte anchor selection and ordered multi-literal regex prefiltering.
5. **Token-efficient output** — directory-prefix factoring (`@dir/`), merged context windows, single-token command names, and optional enclosing symbol headers (`-S`).

## Install & Usage

```bash
make && make install

# Load zero-fork builtins into your Bash session (add to ~/.bashrc):
enable -f ~/.local/lib/blitz/libblitz.so q f v o k n u b z
```

## Benchmarks (`Knihalani/Eden`: 2,897 files, 565,650 lines, 37.4 MB source)

| Query | `grep -rn` | `rg` | `blitz` CLI | `blitz` builtin | vs `rg` | vs `grep` |
|-------|-----------:|-----:|------------:|----------------:|--------:|----------:|
| `pushGate` (58 hits) | 69,793 µs | 27,095 µs | 1,071 µs | **30.0 µs** (11.1 µs C) | **903x** | **2,327x** |
| `BM25` (181 hits) | 56,206 µs | 29,492 µs | 1,226 µs | **44.1 µs** (22.6 µs C) | **668x** | **1,274x** |
| `computeAttention` (0 hits) | 59,046 µs | 27,773 µs | 1,021 µs | **36.8 µs** (23.6 µs C) | **755x** | **1,605x** |
| `EDEN_MEMDEBUG` (0 hits) | 49,321 µs | 28,922 µs | 900 µs | **17.6 µs** (0.56 µs C) | **1,641x** | **2,799x** |
| `f` (list 2,897 files) | 126,157 µs (`find`) | 12,437 µs | — | **53.5 µs** | **232x** | **2,356x** |

*Note: `grep` and `rg` scale $O(N)$ with repository size, while `blitz` scales $O(\text{matches})$.*

- **Token savings vs `rg`**: **47.7%** fewer tokens on `q -C2 pushGate packages`, **57.2%** fewer tokens on `f '' packages`.
- **Memory**: **6.25 MB** peak CLI RSS vs `rg`'s **8.00 MB**; total shared `/dev/shm` index is **55.84 MB** (1.49x raw source size, shared across all shells via `MAP_SHARED`).
- **Verification**: `bash tests/test_blitz.sh` (21/21 passing — exact `rg` parity + 0 ms post-edit/create/delete freshness).
