# BLZ5 Deep Research & Complete Improvement List

## 1. Empirical Bottleneck Analysis (Eden + 3-Arm Terminal-Bench Traces + All 241 T-Bench Tasks)

### Terminal-Bench 241-Task Skill Taxonomy
- `edit/script`: 176/241 (73%) | `c/cpp/build`: 88/241 (37%) | `logs/text`: 76/241 (32%)
- `python`: 73/241 (30%) | `json/yaml/csv`: 69/241 (29%) | `debug/fix`: 67/241 (28%)
- `sysadmin/perms`: 30/241 (12%) | `git`: 13/241 (5%)

### Key Findings from Frontier Literature
1. **Terminal-Bench (ICLR 2026) & Terminus-4B (2026)**: Episode count (turns) and verbose output tokens dominate real agent wall time & cost; keeping noisy outputs out of the main agent context cuts tokens ~30% with equal or better solve rate.
2. **The Complexity Trap (arXiv:2508.21433)**: Simple observation masking cuts SWE-bench agent cost by 51–57% while improving solve rate (+2.6% to +8.5%) — proving tool-boundary compaction & `@seen` deduplication beats complex summarization.
3. **simdjson Stage 1 Structural Indexing (arXiv:1902.08318)**: Branchless structural scanning + direct field tallying/projection eliminates full-DOM overhead for JSON/JSONL inspection (where COPS `116`/`117` beat BLZ4 `j` on `jq-data-processing`: 239 vs 407 tokens).
4. **Scry (Stanford 2026) & Zoekt Bloom Filters (PR #126)**: Case-folded trigram indexes suffer severe false-positive chunk explosions on uppercase literals (`TODO|FIXME`: 5.8 ms vs `pushGate|BM25`: 175 us = 33x gap). A 64-bit per-chunk uppercase trigram Bloom filter (8 bytes/chunk = 0.2% overhead) rejects 99%+ false-positive chunks in 1 cycle.

### Real Trace Bottlenecks Observed in 5-Task Terminal-Bench Eval
1. **Small-repo cold start**: `fix-git` cmd 1 took **352.9 ms** vs normal shell's **87.8 ms** due to full index build + `inotify` daemon socket wait loop on a < 20-file repo.
2. **Repeated `enable -f` prefix**: 11 commands x 18 tokens = **198 wasted command tokens** (26% of Blitz input tokens) because `BASH_ENV` was not set.
3. **Arg-order friction**: `f /app/logs` failed because `f` treated `/app/logs` as `pattern` instead of `dir`.
4. **Missing JSON tally/table modes**: `j` lacked value-tally (`-t`) and TOON column projection (`-s`) + JSONL support.
5. **Multi-turn edit->test loops**: Agents spent separate turns for inspect -> edit -> verify.

---

## 2. Complete BLZ5 Master Upgrade List (All 12 Items)

| # | Upgrade | Bottleneck Addressed | Target Gain |
|---|---------|---------------------|-------------|
| 1 | **Fast Cold-Start / Async Daemon** (`src/daemon.c`, `src/index.c`) | 353 ms small-repo cold start | **~50-100x faster first call** |
| 2 | **64-bit Per-Chunk Uppercase Trigram Bloom Filter (`BLZ5`)** (`src/blitz.h`, `src/index.c`, `src/cmds.c`) | `TODO\|FIXME` 5.8 ms false-positive chunks | **~50x faster uppercase search** |
| 3 | **Smart `f <dir>` Auto-Detection + Outside-Root Fallback** (`src/cmds.c`) | `f /app/logs` arg-order retry | **0 retries, works anywhere** |
| 4 | **`j -t <key>` Value Tally + `j -s <cols>` TOON Sample + JSONL** (`src/cmds_extra.c`) | JSON/JSONL token bloat (29% of T-Bench!) | **2x fewer tokens, 100x faster than Python** |
| 5 | **Direct-File AVX2 `n` Multi-Literal Counter** (`src/cmds.c`) | Log/file counting outside git repos (32% of T-Bench!) | **1-cmd, < 30 tok log summaries** |
| 6 | **Compound `e -c -t "<test_cmd>"` Atomic Edit+Guard+Test** (`src/cmds_extra.c`) | Separate edit + verify LLM turns | **-1 LLM turn per fix** |
| 7 | **1-Call Diagnostic Orient Bundle (`w -d`)** (`src/cmds_extra.c`) | Multi-turn env/perm/CRLF/shebang/git discovery | **-1 to -2 LLM turns on sysadmin/debug tasks** |
| 8 | **Zero-`lstat` Cached `.git/index` Clean Set in `u`** (`src/cmds.c`) | 296 binary/ignored `lstat` calls in `u` (567 us) | **~7x faster `u` (~80 us)** |
| 9 | **Conditional Batch Chaining (`b -e`)** (`src/cmds.c`) | Unsafe blind batching of edit+test chains | **Safe 1-turn compound workflows** |
| 10 | **`BASH_ENV` Auto-Enable (`env.sh`)** (`Makefile`) | 198 wasted `enable -f` tokens per eval | **0 boilerplate tokens** |
| 11 | **Updated `z -p` Agent Cheat Sheet** (`src/cmds.c`) | Agent discoverability of BLZ5 flags | **Higher first-try accuracy** |
| 12 | **15-Task 3-Arm Terminal-Bench Eval** | Small 5-task sample size | **45 Dockerized real-agent runs** |
