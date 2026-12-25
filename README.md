# blitz

**14 single-token, zero-fork, AVX2-accelerated shell commands built specifically for coding agents.**

`blitz` replaces slow, token-bloated Unix chains (`grep`, `find`, `cat`, `git status`, `jq`) with an in-RAM `/dev/shm` trigram + identifier + symbol index, real-time `inotify` freshness, SIMD search/regex engines, and token-compressed output — runnable as standalone binaries, **zero-fork Bash loadable builtins**, a persistent `--repl`, or a **JSON-RPC 2.0 MCP server (`blitz --mcp`)**.

## 1-Command Setup for Coding Agents

```bash
./install.sh
```

Or selectively configure any agent in one command:

```bash
blitz init --all      # Bash zero-fork builtins + CLAUDE.md + AGENTS.md + .cursorrules + .mcp.json
blitz init --claude   # Claude Code (CLAUDE.md)
blitz init --codex    # OpenAI Codex / Devin (AGENTS.md)
blitz init --cursor   # Cursor (.cursorrules)
blitz init --mcp      # MCP stdio server (.mcp.json -> `blitz --mcp`)
blitz init --shell    # Zero-fork Bash builtins (~/.bashrc + BASH_ENV)
```

## The 14 Single-Token Commands

| Cmd | Purpose | High-Leverage Flags |
|-----|---------|---------------------|
| `w` | IDF-weighted PageRank repo map | `-d` 1-call workspace diag (perms/CRLF/shebangs), `-m N`, `-T tok` |
| `q` | Indexed AVX2 / Teddy / Lazy-DFA / 8-thread parallel search | `-i`, `-w`, `-l`, `-c`, `-R` (BM25F NL), `-K` (2-tier confirmed+entropy secret scan), `-T tok` |
| `f` | Fast file finder (smart dir auto-detect) | `-d N` (dir collapse), `-T tok`, `-e ext`, auto-capped flat dirs |
| `v` | Range & direct symbol viewer (`v :Sym`) | `-s` (AST skeleton), `-c` (compact code), `-T tok` (token budget), `-D` (`@seen` delta) |
| `o` | Symbol outline | `-k kind` |
| `k` | Symbol definitions (`D`) + references (`R`) | `-b` (brief) |
| `g` | Call graph & impact analysis | `-c SYM` (causal blast-radius: def + source callers + tests), `-i FILE` (reverse imports) |
| `n` | Multi-literal AVX2 counter | Works on indexed repos OR direct log files (`n ERR,WARN,INFO *.log`) |
| `j` | Structured data explorer (JSON/JSONL/CSV/TSV) | `-t key` (value tally + min/max/avg/sum), `-w col=val` (filter), `-s c1,c2` (TOON table) |
| `e` | Surgical atomic in-place edit | `-s`, `-L A-B` (line-range), `-n` (dry-run), `-c` (syntax guard), `-t CMD`, `-r` (auto-rollback) |
| `t` | Token-compressed test & build runner | Strips ANSI/progress noise, surfaces failures + summary |
| `u` | Native `.git/index` binary `mmap` status | Zero-`lstat` clean cache (~46 µs), `-l N` (compact log), `-d` (compact diff), `-L`, `-p` |
| `b` | Batch multiple commands in 1 tool call | `-e` (stop on error), forgiving quoted segments + glob expansion |
| `z` | Index status, rebuild (`-r`), agent prompt (`-p`) | `-b PAT` (built-in benchmark), `-k` (stop daemon) |

## Verified Performance (`Knihalani/Eden` — 2,897 files, 565,650 lines, 37.4 MB)

| Operation | `blitz` | `rg` / `git` / Unix | Speedup |
|-----------|--------:|--------------------:|--------:|
| `q pushGate` (58 hits, builtin) | **28.5 µs** (9.2 µs C) | 24,148 µs (`rg`) / 82,903 µs (`grep`) | **849x vs `rg`, 2,914x vs `grep`** |
| `q -c "TODO\|FIXME"` (uppercase Bloom) | **94.2 µs** | 2,200+ µs (`rg`) | **23x+ vs `rg`** |
| `u` (native `.git/index` mmap) | **46.3 µs** | 10,508 µs (`git status`) | **227x vs `git status`** |
| 6-step batched agent workflow | **0.90 ms** | 67.84 ms (`rg`/`git`) / 231.82 ms (Unix) | **75x vs `rg`, 258x vs Unix** |
| 324 MB scale test (absent ident, C core) | **0.39 µs** | 203,118 µs (`rg`) / 616,990 µs (`grep`) | **520,815x vs `rg`, 1.58Mx vs `grep`** |
