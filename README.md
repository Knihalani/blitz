# blitz

**A single ~460 KB, zero-dependency shell and command suite built for coding agents.**

`blitz` works both as a **full POSIX-practical agent shell** (`blitz-sh` / `blitz -c` / `blitz --sh`) that transparently accelerates standard Unix pipelines (`grep`, `rg`, `find`, `cat`, `head`, `tail`, `wc`, `sort`, `uniq`, `ls`, `git status -s`) in-memory with zero forks, and as **14 single-token commands** backed by a compact memory-mapped index, SIMD search/analytics, and token-budgeted output. Run it as a drop-in shell, standalone CLI, zero-fork Bash builtins (`libblitz.so` / `libblitz.dylib`), a persistent JSON-RPC 2.0 MCP server (`blitz --mcp`), or directly from Python/Node FFI (`sdk/blitz.py`, `sdk/blitz.mjs`).

## Full Agent Shell (`blitz-sh`)

```bash
blitz-sh -c 'find packages -name "*.ts" | grep gate | sort | head -n 5 | wc -l'  # zero-fork in-memory pipe
blitz -C 'pip install ...'       # smart-compresses progress bars & >200-line noisy external output
blitz --sh --framed --compact    # persistent stateful shell (keeps cwd, env & warm index across turns)
```

On `Knihalani/Eden` (2,897 files, 565k lines, 37.4 MB) with exact `bash` parity:
- `grep -rn "pushGate" packages | wc -l`: **1.81 ms** (`blitz-sh -c`) / **22.2 µs** (FFI `b.sh`) vs **48.94 ms** (`bash -c`) — **27x CLI / 2,204x FFI**
- `find packages -name "*.ts" | grep gate | sort | head -n 5 | wc -l`: **1.36 ms** CLI / **42.0 µs** FFI vs **10.02 ms** (`bash -c`) — **238x FFI**
- `git status -s | wc -l`: **1.53 ms** CLI / **19.9 µs** FFI vs **8.31 ms** (`bash -c`) — **418x FFI**

## Install (Linux x86-64 / ARM64 & macOS Apple Silicon / Intel)

```bash
./install.sh          # builds & installs to ~/.local/bin + ~/.local/lib/blitz
./install.sh --all    # also configures Claude Code, Codex/Devin, Cursor, MCP & Bash builtins
```

Or configure individual agents:

```bash
blitz init --claude   # Claude Code (CLAUDE.md)
blitz init --codex    # OpenAI Codex / Devin (AGENTS.md)
blitz init --cursor   # Cursor (.cursorrules)
blitz init --mcp      # MCP stdio server (.mcp.json -> `blitz --mcp`)
blitz init --shell    # Zero-fork Bash builtins (~/.bashrc + BASH_ENV)
```

### Python & Node SDKs (microsecond in-process calls, zero shell spawn)

```python
from sdk.blitz import Blitz
b = Blitz()
rc, out = b.run("q -l -w QuerySet")
rc, out = b.sh('grep -rn "QuerySet" django | wc -l')  # persistent stateful shell
```

```js
import { BlitzClient } from "./sdk/blitz.mjs";
const b = new BlitzClient();
const out = await b.run("g QuerySet");
const shOut = await b.sh("git status -s | wc -l");
```

## The 14 Single-Token Commands

| Cmd | Purpose | Key Flags |
|-----|---------|-----------|
| `q` | Indexed + cold multi-threaded literal/regex/UTF-8 search | `-i`, `-w`, `-l`, `-c`, `-R` (BM25F), `-K` (secret scan), `--git --native`, `-T tok` |
| `f` | Fast file finder with directory collapsing | `-d N`, `-e ext`, `-T tok` |
| `v` | Exact range & symbol viewer (`v :Sym`, multi-GB streaming) | `-s` (skeleton), `-c` (compact), `-D` (symbol-scoped delta), `-T tok` |
| `o` | Structural multi-language symbol outline | `-k kind` (supports C/C++/Rust/Go/Python/TS/JS/Java/Shell) |
| `k` | Symbol definitions (`D`) + references (`R`) | `-b` (brief) |
| `g` | Persisted call graph & blast-radius slicer | `-c SYM` (def + callers + tests), `-i FILE`, `-U` (dead code), `--slice` |
| `n` | Multi-literal counter & Drain log clusterer | `n ERR,WARN *.log`, `--cluster` |
| `j` | Native JSON/JSONL/CSV/TSV/SQLite analytics | `-g col -S val` (group+sum), `-w` (filter), `-t` (tally), `--table`, `--join`, `--date` |
| `e` | Atomic symlink-safe surgical & streaming edits | `-s`, `-a` (streaming >8 MB), `-L A-B`, `-n`, `-c` (bracket guard), `-r` (rollback), `--rename` |
| `t` | Token-compressed test & build runner | `--loc` (compiler-error localization) |
| `u` | Native `.git` status (staged, untracked, worktrees) | `-l N` (compact log), `-d` (compact diff), `--check-sha` |
| `b` | Batch multiple commands in 1 tool call | Forgiving quoted subcommands, `-e` (strict), `-T tok` |
| `w` | PageRank repo map & workspace diagnostics | `-d` (perms/CRLF/shebangs), `-m N`, `-T tok` |
| `z` | Index status/rebuild, context compiler & planner | `-r`, `-s`, `--plan "goal"`, `--pack "goal"`, `--gc`, `--doctor` |

## Verified Open-Source Benchmarks (100% Exact Parity vs `rg` & `git`)

Measured on real open-source repositories across Python, C, Rust, and TypeScript (`bin/blitz` = **427 KB**, `bin/blitz-portable` = **415 KB**, `bin/libblitz.so` = **412 KB**, 126/126 tests + ASan/UBSan passing):

| Repository | Scale | Index Size | `q -l -w` (FFI) vs `rg` | `g <sym>` (FFI) | `u` (FFI) vs `git status` |
|------------|-------|-----------:|------------------------:|----------------:|--------------------------:|
| **Django** (Python) | 5,676 files, 1.13M lines | 24.5 MB | **13.0 µs** vs 31.1 ms (**2,390x**) | **19.3 µs** | **23.7 µs** vs 209.3 ms (**8,830x**) |
| **Redis** (C) | 1,904 files, 687k lines | 13.6 MB | **8.8 µs** vs 11.5 ms (**1,310x**) | **5.1 µs** | **23.2 µs** vs 112.8 ms (**4,860x**) |
| **ripgrep** (Rust) | 211 files, 79k lines | 2.5 MB | **7.5 µs** vs 7.2 ms (**957x**) | **4.9 µs** | **17.9 µs** vs 13.2 ms (**735x**) |
| **Eden** (TS/Full-stack) | 2,897 files, 565k lines | 16.6 MB | **7.5 µs** vs 15.7 ms (**2,100x**) | **8.0 µs** | **16.9 µs** vs 8.3 ms (**492x**) |

Cold unindexed search (`2,000` files, zero index): **7.9 ms** vs `rg` **8.3 ms**. 100 MB single-file streaming `q`: **33.0 ms** (`3.1 GB/s`, 4 MB RAM). 200k-row CSV group-by+sum (`j`): **11.8 ms**.

## Building from Source

```bash
make all        # native binary + shared library + static library
make pgo        # profile-guided optimization build
make portable   # portable x86-64-v2 / armv8-a binary
bash tests/test_blitz.sh
```
