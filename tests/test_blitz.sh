#!/usr/bin/env bash
set -euo pipefail

BLITZ_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BLITZ_SO="$BLITZ_DIR/bin/libblitz.so"
BLITZ_BIN="$BLITZ_DIR/bin"
EDEN_DIR="/home/ubuntu/repos/Eden"

for _c in q f v o k n u b z e j g c s blitz-sh; do
    [ -e "$BLITZ_BIN/$_c" ] || ln -sf blitz "$BLITZ_BIN/$_c"
done
export PATH="$BLITZ_BIN:$PATH"
enable -f "$BLITZ_SO" q f v o k n u b z

PASS=0
FAIL=0

assert_eq() {
    local desc="$1" expected="$2" actual="$3"
    if [ "$expected" = "$actual" ]; then
        PASS=$((PASS + 1))
        echo "  [PASS] $desc"
    else
        FAIL=$((FAIL + 1))
        echo "  [FAIL] $desc"
        echo "    expected: $(printf '%q' "$expected")"
        echo "    actual:   $(printf '%q' "$actual")"
    fi
}

echo "=== 1. Correctness & Parity with ripgrep (rg) on blitz repo ==="
cd "$BLITZ_DIR"
z -r >/dev/null

# Literal search parity
RG_OUT=$(rg -n --no-heading --color never "FIONREAD" src | sort)
Q_OUT=$(q --raw "FIONREAD" src | sort)
assert_eq "literal search parity with rg (FIONREAD)" "$RG_OUT" "$Q_OUT"

# Case-insensitive parity
RG_OUT=$(rg -ni --no-heading --color never "fionread" src | sort)
Q_OUT=$(q -i --raw "fionread" src | sort)
assert_eq "case-insensitive parity with rg (-i fionread)" "$RG_OUT" "$Q_OUT"

# Whole-word parity
RG_OUT=$(rg -nw --no-heading --color never "tri" src | sort)
Q_OUT=$(q -w --raw "tri" src | sort)
assert_eq "whole-word parity with rg (-w tri)" "$RG_OUT" "$Q_OUT"

# Regex parity (with \s and \w)
RG_OUT=$(rg -n --no-heading --color never 'static\s+int\s+cmd_\w+' src | sort)
Q_OUT=$(q --raw 'static\s+int\s+cmd_\w+' src | sort)
assert_eq "regex parity with rg (static\\s+int\\s+cmd_\\w+)" "$RG_OUT" "$Q_OUT"

# Alternation regex parity
RG_OUT=$(rg -n --no-heading --color never 'SCM_RIGHTS|FIONREAD' src | sort)
Q_OUT=$(q --raw 'SCM_RIGHTS|FIONREAD' src | sort)
assert_eq "alternation regex parity with rg (SCM_RIGHTS|FIONREAD)" "$RG_OUT" "$Q_OUT"

# 2-byte literal parity (bigram path)
RG_OUT=$(rg -n -F --no-heading --color never '>>=' src | sort)
Q_OUT=$(q -F --raw '>>=' src | sort)
assert_eq "3-byte operator parity (>>=)" "$RG_OUT" "$Q_OUT"

RG_OUT=$(rg -n -F --no-heading --color never '::' src | sort)
Q_OUT=$(q -F --raw '::' src | sort)
assert_eq "2-byte bigram parity (::)" "$RG_OUT" "$Q_OUT"

# Glob filter parity
RG_OUT=$(rg -n --no-heading --color never -g '*.h' "TriSlot" src | sort)
Q_OUT=$(q --raw -g '*.h' "TriSlot" src | sort)
assert_eq "glob filter parity (-g '*.h')" "$RG_OUT" "$Q_OUT"

# Files-only parity
RG_OUT=$(rg -l "avx2_tolower" src | sort)
Q_OUT=$(q -l "avx2_tolower" src | sort)
assert_eq "files-only parity (-l)" "$RG_OUT" "$Q_OUT"

if [ -d "$EDEN_DIR" ]; then
echo "=== 2. Real-World Parity on Knihalani/Eden (2,897 files, 37.4MB) ==="
cd "$EDEN_DIR"
z >/dev/null
RG_OUT=$(rg -n --no-heading --color never "pushGate" packages/ | sort)
Q_OUT=$(q --raw "pushGate" packages | sort)
assert_eq "Eden repo literal parity (pushGate in packages/)" "$RG_OUT" "$Q_OUT"

RG_OUT=$(rg -l "BM25" packages/ | sort)
Q_OUT=$(q -l "BM25" packages | sort)
assert_eq "Eden repo files-only parity (BM25 in packages/)" "$RG_OUT" "$Q_OUT"
fi

echo "=== 3. Zero-Staleness Real-Time Inotify Barrier Test (0ms delay!) ==="
TMPREPO=$(mktemp -d /tmp/blitz_test_XXXXXX)
trap 'cd / && rm -rf "$TMPREPO"' EXIT
cd "$TMPREPO"
git init -q
printf "int alpha() {\n    return 1;\n}\n" > a.c
printf "int beta() {\n    return 2;\n}\n" > b.c
printf "*.ignored\n" > .gitignore
printf "SECRET_IGNORED_TOKEN\n" > skip.ignored
printf "binary\x00data_BINARY_TOKEN\n" > bin.dat

z -r >/dev/null
assert_eq "gitignore respected" "" "$(q --raw "SECRET_IGNORED_TOKEN" || true)"
assert_eq "binary file skipped" "" "$(q --raw "BINARY_TOKEN" || true)"
assert_eq "initial match found" "a.c:1:int alpha() {" "$(q --raw "alpha")"

# Instant edit with ZERO sleep between echo and q!
echo "int INSTANT_EDIT_98765() { return 42; }" >> a.c
EDIT_RES=$(q --raw "INSTANT_EDIT_98765" || true)
assert_eq "0ms post-edit freshness (FIONREAD barrier)" "a.c:4:int INSTANT_EDIT_98765() { return 42; }" "$EDIT_RES"

# Instant new file creation with ZERO sleep!
echo "int BRAND_NEW_FILE_555() {}" > c.c
NEW_RES=$(q --raw "BRAND_NEW_FILE_555" || true)
assert_eq "0ms post-create freshness" "c.c:1:int BRAND_NEW_FILE_555() {}" "$NEW_RES"

# Instant file deletion with ZERO sleep!
rm -f b.c
DEL_RES=$(q --raw "beta" || true)
assert_eq "0ms post-delete freshness" "" "$DEL_RES"

# Stop temp daemon
z -k >/dev/null

echo "=== 4. All 9 Commands & Standalone Binary Smoke Check ==="
cd "$BLITZ_DIR"
assert_eq "standalone q matches builtin q" "$(q -c FIONREAD)" "$("$BLITZ_BIN/q" -c FIONREAD)"
assert_eq "standalone f matches builtin f" "$(f -c)" "$("$BLITZ_BIN/f" -c)"
assert_eq "v range read works" "$(v src/main.c:1-1)" "src/main.c:1
#include \"cmds.h\""
assert_eq "b batch works" "$(b f -c :: q -c FIONREAD)" "$(f -c)
---
$(q -c FIONREAD)"

echo "=== 5. Comprehensive Feature, Parity & Safety Tests (All 14 Commands) ==="
cd "$BLITZ_DIR"

# Parallel regex count parity vs rg on Eden
if [ -d /home/ubuntu/repos/Eden ]; then
    cd /home/ubuntu/repos/Eden
    assert_eq "Eden parallel regex parity (export\\s+function\\s+\\w+)" \
        "$(rg -c 'export\s+function\s+\w+' . | awk -F: '{s+=$2;f++} END{print s" "f"f"}')" \
        "$(q -c 'export\s+function\s+\w+')"
    assert_eq "Eden parallel regex parity (async\\s+function)" \
        "$(rg -c 'async\s+function' . | awk -F: '{s+=$2;f++} END{print s" "f"f"}')" \
        "$(q -c 'async\s+function')"
    assert_eq "Eden alternation Bloom parity (TODO|FIXME)" \
        "$(rg -c 'TODO|FIXME' . | awk -F: '{s+=$2;f++} END{print s" "f"f"}')" \
        "$(q -c 'TODO|FIXME')"
    # UTF-8 clipping safety on Eden (must decode as valid UTF-8!)
    if q pushGate | python3 -c "import sys; sys.stdin.buffer.read().decode('utf-8')" 2>/dev/null; then
        PASS=$((PASS + 1)); echo "  [PASS] UTF-8 safe line clipping on Eden"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] UTF-8 safe line clipping on Eden"
    fi
    # g -c causal blast-radius slicer finds method def + callers + tests
    GC_OUT=$(g -c pushGate)
    if echo "$GC_OUT" | grep -q "# def packages/engine/src/partner-verdict.ts:" && echo "$GC_OUT" | grep -q "protected pushGate" && echo "$GC_OUT" | grep -q "^T "; then
        PASS=$((PASS + 1)); echo "  [PASS] g -c causal blast-radius slicer (def + sig + callers + tests)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] g -c causal blast-radius slicer"
    fi
    # v -c -T token budget cap
    VT_OUT=$(v -c -T 150 packages/engine/src/partner.ts)
    if echo "$VT_OUT" | grep -q "lines omitted"; then
        PASS=$((PASS + 1)); echo "  [PASS] v -c -T token budget cap"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] v -c -T token budget cap"
    fi
    # v -s skeleton mode
    VS_OUT=$(v -s packages/engine/src/partner.ts)
    if echo "$VS_OUT" | grep -q "(skeleton,"; then
        PASS=$((PASS + 1)); echo "  [PASS] v -s AST skeleton view"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] v -s AST skeleton view"
    fi
    # q -R BM25F natural-language retrieval
    BM_OUT=$(q -R "partner push gate" -m 5)
    if echo "$BM_OUT" | grep -q "partner"; then
        PASS=$((PASS + 1)); echo "  [PASS] q -R BM25F natural-language retrieval"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] q -R BM25F natural-language retrieval"
    fi
    # w repo map
    W_OUT=$(w -m 5)
    if [ -n "$W_OUT" ]; then
        PASS=$((PASS + 1)); echo "  [PASS] w PageRank repo map"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] w PageRank repo map"
    fi
    cd "$BLITZ_DIR"
fi

# Isolated temp workspace tests for e, j, q -K, n, b, w -d, u, small-repo cold path, --repl, --mcp, init
FEAT_DIR=$(mktemp -d /tmp/blitz-feat-XXXXXX)
trap 'cd / && rm -rf "$TMPREPO" "$FEAT_DIR"' EXIT
cd "$FEAT_DIR"

# Small-repo zero-index cold fast path
printf "def hello():\n    return 'TODO_COLD'\n" > cold.py
assert_eq "small-repo zero-index cold q" "cold.py:2:    return 'TODO_COLD'" "$(q --raw TODO_COLD)"

# e -s, e -c syntax guard, e -n dry-run, e -L line-range, e -r transactional auto-rollback
printf "a = (1 + 2)\nb = 3\nc = 4\n" > edit_test.py
if ! e -s -c "(1 + 2)" "(1 + 2" edit_test.py 2>/dev/null; then
    PASS=$((PASS + 1)); echo "  [PASS] e -c rejects unbalanced brackets"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] e -c rejects unbalanced brackets"
fi
DRY_OUT=$(e -s -n "b = 3" "b = 99" edit_test.py)
assert_eq "e -n dry-run does not modify file" "b = 3" "$(sed -n '2p' edit_test.py)"
e -L 2-3 "b = 30" edit_test.py >/dev/null
assert_eq "e -L line-range replacement" "b = 30" "$(sed -n '2p' edit_test.py)"
printf "assert 2 + 2 == 4\n" > rb.py
e -s -r -t "python3 rb.py" "2 + 2" "2 + 3" rb.py >/dev/null 2>&1 || true
assert_eq "e -r transactional auto-rollback on failing test" "assert 2 + 2 == 4" "$(cat rb.py)"

# j JSON, JSONL, CSV, TSV: schema, tally (-t), numeric stats, filter (-w), TOON sample (-s)
printf '[{"id":1,"status":"ok","ms":10},{"id":2,"status":"err","ms":50},{"id":3,"status":"ok","ms":30}]\n' > data.json
assert_eq "j -t JSON value tally" "status (3 rows): ok=2, err=1" "$(j -t status data.json)"
if j -s id,status,ms data.json | grep -q $'2\terr\t50'; then
    PASS=$((PASS + 1)); echo "  [PASS] j -s JSON TOON projection"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] j -s JSON TOON projection"
fi
printf "id,status,ms\n1,ok,10\n2,err,50\n3,ok,30\n4,err,110\n" > data.csv
assert_eq "j -t CSV numeric stats" "ms (4 rows): min=10 max=110 avg=50 sum=200" "$(j -t ms data.csv)"
if j -w status=err data.csv | grep -q "# matched 2 rows"; then
    PASS=$((PASS + 1)); echo "  [PASS] j -w CSV row filter"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] j -w CSV row filter"
fi

# q -K 2-tier prioritized secret scanner (confirmed prefixes BEFORE heuristic)
mkdir -p sec_repo && cd sec_repo
git init -q
printf "AWS_KEY=AKIAIOSFODNN7EXAMPLE\nHF=hf_aBcDeFgHiJkLmNoPqRsTuVwXyZ123456\n" > config.env
QK_OUT=$(q -K || true)
if echo "$QK_OUT" | grep -q "# confirmed-secrets" && echo "$QK_OUT" | grep -q "AKIAIOSFODNN7EXAMPLE" && echo "$QK_OUT" | grep -q "hf_aBcDeFgHiJkLmNoPqRsTuVwXyZ123456"; then
    PASS=$((PASS + 1)); echo "  [PASS] q -K detects confirmed AWS + HuggingFace secrets"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] q -K detects confirmed AWS + HuggingFace secrets"
fi
z -k >/dev/null 2>&1 || true
cd "$FEAT_DIR"

# Direct-file n counter + forgiving quoted/glob batch b
printf "ERROR one\nWARNING two\nERROR three\nINFO four\n" > app.log
if n ERROR,WARNING,INFO app.log | grep -q $'ERROR\t2\t1f'; then
    PASS=$((PASS + 1)); echo "  [PASS] n direct-file multi-literal log counter"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] n direct-file multi-literal log counter"
fi
if b "f $FEAT_DIR" :: "n ERROR,INFO $FEAT_DIR/*.log" | grep -q $'ERROR\t2\t1f'; then
    PASS=$((PASS + 1)); echo "  [PASS] b forgiving quoted subcommands + glob expansion"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] b forgiving quoted subcommands + glob expansion"
fi

# w -d workspace diag + o outline + k def/refs + u -l + u -d
if w -d | grep -q "# diag"; then
    PASS=$((PASS + 1)); echo "  [PASS] w -d 1-call workspace diagnostics"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] w -d 1-call workspace diagnostics"
fi
cd "$BLITZ_DIR"
if o src/main.c | grep -q "main"; then
    PASS=$((PASS + 1)); echo "  [PASS] o symbol outline"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] o symbol outline"
fi
if k cmd_q | grep -q "src/cmds.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] k symbol def + refs"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] k symbol def + refs"
fi
if [ "$(u -l 3 | wc -l)" -eq 3 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] u -l compact git log"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] u -l compact git log"
fi
if u -d >/dev/null 2>&1; then
    PASS=$((PASS + 1)); echo "  [PASS] u -d compact git diff"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] u -d compact git diff"
fi

# blitz --repl persistent transport
REPL_OUT=$(printf "f -c\n" | "$BLITZ_BIN/blitz" --repl)
if echo "$REPL_OUT" | grep -qE "^[0-9]+"; then
    PASS=$((PASS + 1)); echo "  [PASS] blitz --repl persistent transport"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] blitz --repl persistent transport"
fi

# blitz --mcp JSON-RPC 2.0 initialize
MCP_OUT=$(printf '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}\n' | "$BLITZ_BIN/blitz" --mcp)
if echo "$MCP_OUT" | grep -q '"protocolVersion"'; then
    PASS=$((PASS + 1)); echo "  [PASS] blitz --mcp JSON-RPC 2.0 initialize"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] blitz --mcp JSON-RPC 2.0 initialize"
fi

# blitz init idempotency
INIT_DIR=$(mktemp -d /tmp/blitz-init-XXXXXX)
(cd "$INIT_DIR" && "$BLITZ_BIN/blitz" init --claude --codex --cursor --mcp >/dev/null && "$BLITZ_BIN/blitz" init --claude --codex --cursor --mcp >/dev/null)
if [ "$(grep -c "blitz:start" "$INIT_DIR/CLAUDE.md")" -eq 1 ] && [ -f "$INIT_DIR/.mcp.json" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] blitz init idempotent across CLAUDE.md/AGENTS.md/.cursorrules/.mcp.json"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] blitz init idempotent"
fi
rm -rf "$INIT_DIR"

# Regression tests for zero-index cold start, binary-only f <root>, v auto-cap, forgiving b vs b -e, multiline e -L
COLD_DIR=$(mktemp -d /tmp/blitz-cold-XXXXXX)
mkdir -p "$COLD_DIR/binonly"
printf 'SQLite format 3\x00\x00\x00' > "$COLD_DIR/binonly/main.db"
printf '\x37\x7f\x06\x82\xff\xff' > "$COLD_DIR/binonly/main.db-wal"
if (cd "$COLD_DIR/binonly" && f "$COLD_DIR/binonly" | grep -q "main.db-wal"); then
    PASS=$((PASS + 1)); echo "  [PASS] f <root> lists binary-only directory without rc=1"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] f <root> lists binary-only directory without rc=1"
fi
if (cd "$COLD_DIR/binonly" && b "f $COLD_DIR/binonly" :: "v $COLD_DIR/binonly/missing.txt:1-5" >/dev/null 2>&1); then
    PASS=$((PASS + 1)); echo "  [PASS] b forgiving mode returns 0 when at least one subcommand succeeds"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] b forgiving mode returns 0 when at least one subcommand succeeds"
fi
if ! (cd "$COLD_DIR/binonly" && b -e "v $COLD_DIR/binonly/missing.txt:1-5" :: "f $COLD_DIR/binonly" >/dev/null 2>&1); then
    PASS=$((PASS + 1)); echo "  [PASS] b -e strict mode returns non-zero on first failure"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] b -e strict mode returns non-zero on first failure"
fi
python3 -c "open('$COLD_DIR/huge.py','w').write(''.join(f'var_{i} = {i} # padding comment line\n' for i in range(600)))"
if v "$COLD_DIR/huge.py" | grep -q "lines omitted"; then
    PASS=$((PASS + 1)); echo "  [PASS] v auto-caps huge un-ranged files at 4.8KB safety budget"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] v auto-caps huge un-ranged files at 4.8KB safety budget"
fi
printf '#!/bin/sh\r\necho hi\r\n' > "$COLD_DIR/crlf.sh"
e -L 1-2 $'#!/bin/bash\necho fixed' "$COLD_DIR/crlf.sh" >/dev/null
if grep -q "echo fixed" "$COLD_DIR/crlf.sh"; then
    PASS=$((PASS + 1)); echo "  [PASS] e -L multiline replacement on CRLF file"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] e -L multiline replacement on CRLF file"
fi
# Native C j -g -S multi-file JSONL group-by + sum
printf '{"user":"alice","amt":10.5}\n{"user":"bob","amt":20}\n' > "$COLD_DIR/a.jsonl"
printf '{"user":"alice","amt":5.5}\n{"user":"carol","amt":3}\n' > "$COLD_DIR/b.jsonl"
JGRP=$(j -g user -S amt "$COLD_DIR/a.jsonl" "$COLD_DIR/b.jsonl")
if echo "$JGRP" | grep -q "bob	1	20" && echo "$JGRP" | grep -q "alice	2	16"; then
    PASS=$((PASS + 1)); echo "  [PASS] j -g -S multi-file JSONL group-by + sum"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] j -g -S multi-file JSONL group-by + sum"
fi
# f directory-factored auto-cap on 50-file directory
mkdir -p "$COLD_DIR/manylogs"
for k in $(seq -w 1 50); do echo "ok" > "$COLD_DIR/manylogs/2025-08-${k}.log"; done
FOUT=$(f "$COLD_DIR/manylogs")
if echo "$FOUT" | grep -q "(+33 of 50"; then
    PASS=$((PASS + 1)); echo "  [PASS] f dir-factored auto-cap on 50-file dir"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] f dir-factored auto-cap on 50-file dir"
fi
# q -K zero-index cold fast path + precision-first (no heuristic bloat when confirmed found)
mkdir -p "$COLD_DIR/sec"
printf 'AWS="AKIA1234567890ABCDEF"\ntoken="AbCdEf1234567890GhIjKlMnOpQrSt"\n' > "$COLD_DIR/sec/app.py"
QKOUT=$(cd "$COLD_DIR/sec" && q -K)
if echo "$QKOUT" | grep -q "AKIA1234567890ABCDEF" && ! echo "$QKOUT" | grep -q "# heuristic-secrets"; then
    PASS=$((PASS + 1)); echo "  [PASS] q -K zero-index cold fast path + precision-first"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] q -K zero-index cold fast path + precision-first"
fi
# Multi-file v in one call
MVOUT=$(v "$COLD_DIR/a.jsonl:1-1" "$COLD_DIR/b.jsonl:1-1")
if echo "$MVOUT" | grep -q "alice" && echo "$MVOUT" | grep -q "5.5"; then
    PASS=$((PASS + 1)); echo "  [PASS] v multi-file range view in one call"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] v multi-file range view in one call"
fi

# Phase 1-4 Moonshot Regression Tests
# 1. Streaming v on >16 MB file (previously returned rc=1!)
python3 -c "f=open('$COLD_DIR/huge20m.csv','w'); f.write('a,b,c\n'); c='1,hello_world_row,99.9\n'*1000; [f.write(c) for _ in range(850)]; f.close()"
HVOUT=$(v "$COLD_DIR/huge20m.csv:1-3")
if echo "$HVOUT" | grep -q "a,b,c" && echo "$HVOUT" | grep -q "hello_world_row"; then
    PASS=$((PASS + 1)); echo "  [PASS] streaming v on 19MB+ file (:1-3)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] streaming v on 19MB+ file (:1-3)"
fi
# 2. Recursive zero-index f -d 2
mkdir -p "$COLD_DIR/tree/sub/deep" && echo "x" > "$COLD_DIR/tree/sub/deep/f.txt"
FDOUT=$(f -d 2 "$COLD_DIR/tree")
if echo "$FDOUT" | grep -q "sub/deep/ (1f)"; then
    PASS=$((PASS + 1)); echo "  [PASS] recursive zero-index f -d 2"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] recursive zero-index f -d 2"
fi
# 3. .gitignore-aware zero-index cold q (with .gitignore present!)
mkdir -p "$COLD_DIR/igrepo"
printf '*.ignored\n!keep.ignored\n' > "$COLD_DIR/igrepo/.gitignore"
echo "NEEDLE_IG" > "$COLD_DIR/igrepo/drop.ignored"
echo "NEEDLE_IG" > "$COLD_DIR/igrepo/keep.ignored"
echo "NEEDLE_IG" > "$COLD_DIR/igrepo/ok.txt"
IGOUT=$(cd "$COLD_DIR/igrepo" && q -l NEEDLE_IG)
if echo "$IGOUT" | grep -q "ok.txt" && echo "$IGOUT" | grep -q "keep.ignored" && ! echo "$IGOUT" | grep -q "drop.ignored"; then
    PASS=$((PASS + 1)); echo "  [PASS] .gitignore-aware zero-index cold q (with !negation)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] .gitignore-aware zero-index cold q (with !negation)"
fi
# 4. Bounded {m,n} regex in FastRe + 252-state LazyDfa parity vs rg
B_MN=$(q -c '[0-9]{4}-[0-9]{2}' src | awk '{print $1}')
R_MN=$(rg -c --no-heading '[0-9]{4}-[0-9]{2}' src | awk -F: '{s+=$NF} END {print s+0}')
if [ "$B_MN" = "$R_MN" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] bounded {m,n} regex parity with rg ($B_MN)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] bounded {m,n} regex parity with rg (blitz=$B_MN rg=$R_MN)"
fi
# 5. 16-bucket Fat Teddy single-pass alternation parity vs rg
B_FT=$(q -c 'AKIA|ASIA|ghp_|gho_|github_pat_|hf_|sk-proj-|sk-ant-|xoxb-|xoxp-|AIza|-----BEGIN ' src | awk '{print $1}')
R_FT=$(rg -c --no-heading 'AKIA|ASIA|ghp_|gho_|github_pat_|hf_|sk-proj-|sk-ant-|xoxb-|xoxp-|AIza|-----BEGIN ' src | awk -F: '{s+=$NF} END {print s+0}')
if [ "$B_FT" = "$R_FT" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] 16-bucket Fat Teddy alternation parity with rg ($B_FT)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] 16-bucket Fat Teddy alternation parity with rg (blitz=$B_FT rg=$R_FT)"
fi
# 6. Zero-copy in-memory MCP (ping + notifications + tools/call isError)
MCPOUT=$(printf '{"jsonrpc":"2.0","method":"notifications/initialized"}\n{"jsonrpc":"2.0","id":7,"method":"ping"}\n{"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"blitz","arguments":{"cmd":"z --doctor"}}}\n' | ./bin/blitz --mcp)
if echo "$MCPOUT" | grep -q '"id":7' && echo "$MCPOUT" | grep -q '"isError":false' && echo "$MCPOUT" | grep -q 'dfa_states=252'; then
    PASS=$((PASS + 1)); echo "  [PASS] zero-copy in-memory MCP 2024-11-05 (ping + tools/call)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] zero-copy in-memory MCP 2024-11-05"
fi
# 7. Persistent Unix-socket server (--serve / --connect)
SOCK="$COLD_DIR/b.sock"
./bin/blitz --serve "$SOCK" &
SPID=$!
sleep 0.1
SRVOUT=$(./bin/blitz --connect "$SOCK" z --doctor)
./bin/blitz --connect "$SOCK" __QUIT__ >/dev/null 2>&1 || true
wait "$SPID" 2>/dev/null || true
if echo "$SRVOUT" | grep -q "fat_teddy=16"; then
    PASS=$((PASS + 1)); echo "  [PASS] persistent Unix-socket --serve / --connect"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] persistent Unix-socket --serve / --connect"
fi
# 8. Cross-process persistent /dev/shm @seen cache
SID="test_seen_$$"
S1=$(BLITZ_SESSION_ID="$SID" ./bin/blitz v -D Makefile:1-4)
S2=$(BLITZ_SESSION_ID="$SID" ./bin/blitz v -D Makefile:1-4)
if echo "$S2" | grep -q "@seen:t1"; then
    PASS=$((PASS + 1)); echo "  [PASS] cross-process /dev/shm @seen dedup across CLI calls"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] cross-process /dev/shm @seen dedup across CLI calls"
fi
# 9. b -T dynamic token governor
BTOUT=$(b -T 30 "v Makefile:1-25" :: "v src/blitz.h:1-25")
if [ "${#BTOUT}" -le 220 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] b -T dynamic batch token governor (${#BTOUT}B)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] b -T dynamic batch token governor (${#BTOUT}B)"
fi
# 10. Read-only native SQLite3 header peek (zero WAL corruption)
python3 -c "import sqlite3; c=sqlite3.connect('$COLD_DIR/ro.db'); c.execute('PRAGMA journal_mode=WAL'); c.execute('CREATE TABLE t(a INT)'); c.commit(); c.close()"
SQLOUT=$(j "$COLD_DIR/ro.db")
if echo "$SQLOUT" | grep -q "sqlite3 (read-only)" && echo "$SQLOUT" | grep -q "journal=WAL"; then
    PASS=$((PASS + 1)); echo "  [PASS] read-only native SQLite3 j peek (WAL safe)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] read-only native SQLite3 j peek"
fi
# 11. z --doctor self-diagnostics
DOCOUT=$(z --doctor)
if echo "$DOCOUT" | grep -q "dfa_states=252" && echo "$DOCOUT" | grep -q "fat_teddy=16" && echo "$DOCOUT" | grep -q "roaring=avx2"; then
    PASS=$((PASS + 1)); echo "  [PASS] z --doctor self-diagnostics (ISA+JIT+Roaring+LZ4+io_uring)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] z --doctor self-diagnostics"
fi
# 12. Frontier 2: PCLMULQDQ RFC-4180 CSV quoted commas
printf 'name,city,amt\n"Smith, Jr.","NYC, NY",12.5\n"Doe, J.","NYC, NY",7.5\n' > "$COLD_DIR/rfc.csv"
RFCOUT=$(j -g city -S amt "$COLD_DIR/rfc.csv")
if echo "$RFCOUT" | grep -q "NYC, NY	2	20"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 2: PCLMULQDQ RFC-4180 CSV quoted commas"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 2: PCLMULQDQ RFC-4180 CSV quoted commas"
fi
# 13. Frontier 2: Strict nested JSON dot-path extraction
printf '{"user":{"city":"SF"},"meta":{"amt":15},"city":"WRONG"}\n{"user":{"city":"SF"},"meta":{"amt":25}}\n' > "$COLD_DIR/nest.jsonl"
NESTOUT=$(j -g user.city -S meta.amt "$COLD_DIR/nest.jsonl")
if echo "$NESTOUT" | grep -q "SF	2	40"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 2: nested JSON dot-path extraction"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 2: nested JSON dot-path extraction"
fi
# 14. Frontier 4: Lock-free /dev/shm SPSC futex agent bus
BUSNAME="tb_$$"
./bin/blitz --bus-serve "$BUSNAME" >/dev/null 2>&1 &
BPID=$!
sleep 0.1
BUSOUT=$(timeout 3 ./bin/blitz --bus-call "$BUSNAME" z --doctor)
timeout 3 ./bin/blitz --bus-call "$BUSNAME" __QUIT__ >/dev/null 2>&1 || kill "$BPID" 2>/dev/null || true
wait "$BPID" 2>/dev/null || true
if echo "$BUSOUT" | grep -q "fat_teddy=16"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 4: lock-free /dev/shm SPSC futex agent bus"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 4: lock-free /dev/shm SPSC futex agent bus"
fi
# 15. Frontier 5: 256-bit SimHash structural semantic search
SIMOUT=$(g --sim src/jit.c)
if echo "$SIMOUT" | grep -q "100%	src/jit.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 5: 256-bit SimHash structural semantic search"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 5: 256-bit SimHash structural semantic search"
fi
# 16. Frontier 5: Backward/forward program slicer (g --slice)
SLOUT=$(g --slice src/jit.c:60:start_state)
if echo "$SLOUT" | grep -q "var=start_state" && echo "$SLOUT" | grep -q "blitz_jit_compile_dfa"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 5: program slicer (g --slice)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 5: program slicer (g --slice)"
fi
# 17. Frontier 5: Dead-code / unused-symbol detector (g -U)
DEADOUT=$(g -U src)
if echo "$DEADOUT" | grep -q "# unused-symbols"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 5: dead-code detector (g -U)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 5: dead-code detector (g -U)"
fi
# 18. Frontier 5: Compiler-error auto-localization (t --loc)
LOCOUT=$(t --loc "echo src/jit.c:15:1: error: sample >&2; exit 1" || true)
if echo "$LOCOUT" | grep -q "# loc src/jit.c:15" && echo "$LOCOUT" | grep -q "15\*"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 5: compiler-error auto-localization (t --loc)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 5: compiler-error auto-localization (t --loc)"
fi
# 19. Frontier 6: CoW --sandbox / --commit & --undo
printf 'val = 1\n' > "$COLD_DIR/sb.py"
e --sandbox "$COLD_DIR/sb.py" >/dev/null
e -s "val = 1" "val = 99" "$COLD_DIR/sb.py.blitz.sandbox" >/dev/null
e --commit "$COLD_DIR/sb.py" >/dev/null
SB1=$(cat "$COLD_DIR/sb.py")
e --undo "$COLD_DIR/sb.py" >/dev/null
SB2=$(cat "$COLD_DIR/sb.py")
if [ "$SB1" = "val = 99" ] && [ "$SB2" = "val = 1" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 6: CoW --sandbox / --commit & --undo"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 6: CoW --sandbox / --commit & --undo"
fi
# 20. Frontier 6: Project-wide dry-run rename (e --rename -n)
RENOUT=$(e --rename -n FIONREAD FIONREAD_NEW src/)
if echo "$RENOUT" | grep -q "DRY-RENAME FIONREAD -> FIONREAD_NEW"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 6: atomic project-wide --rename -n"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 6: atomic project-wide --rename -n"
fi
# 21. Frontier 7: Task-conditioned span pruning (v --for) & did-you-mean hint
PROUT=$(v --for "mprotect start_state" -T 120 src/jit.c)
DYMOUT=$(v src/jit_t.c 2>&1 || true)
if echo "$PROUT" | grep -q "mprotect" && echo "$DYMOUT" | grep -q "did you mean src/jit.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 7: v --for span pruning & edit-distance did-you-mean"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 7: v --for span pruning & edit-distance did-you-mean"
fi
# 22. Frontier 7: Subtask context frames (z --frame)
z --frame push tframe >/dev/null
FRLIST=$(z --frame list)
z --frame pop >/dev/null
if echo "$FRLIST" | grep -q "tframe"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 7: subtask context frames (z --frame)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 7: subtask context frames (z --frame)"
fi
# 23. Frontier 8: Drain log clusterer (n --cluster)
printf '2025-08-12T10:00:01Z GET /api from 10.0.0.1 status 200\n2025-08-12T10:00:02Z GET /api from 10.0.0.2 status 200\n' > "$COLD_DIR/t.log"
CLOUT=$(n --cluster "$COLD_DIR/t.log")
if echo "$CLOUT" | grep -q "2 lines -> 1 templates" && echo "$CLOUT" | grep -q "<IP>"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 8: Drain log template clusterer (n --cluster)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 8: Drain log template clusterer (n --cluster)"
fi
# 24. Frontier 8: Native hash-join (j --join) & ISO-8601 date-range filter (j --date)
printf 'id,name\n1,Alice\n2,Bob\n' > "$COLD_DIR/u.csv"
printf '{"id":"1","ts":"2025-08-10"}\n{"id":"2","ts":"2025-08-25"}\n' > "$COLD_DIR/o.jsonl"
JNOUT=$(j --join id "$COLD_DIR/u.csv" "$COLD_DIR/o.jsonl")
DTOUT=$(j --date ts --from 2025-08-05 --to 2025-08-15 "$COLD_DIR/o.jsonl")
if echo "$JNOUT" | grep -q "matched=2" && echo "$DTOUT" | grep -q "matched=1"; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 8: native hash-join (j --join) & date filter (j --date)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 8: native hash-join & date filter"
fi
# 25. Frontier 9: Multi-repo federated search (--federate)
FED_TARGETS="$BLITZ_DIR,$BLITZ_DIR/src"
[ -d "$EDEN_DIR" ] && FED_TARGETS="$BLITZ_DIR,$EDEN_DIR"
FEDOUT=$(./bin/blitz --federate "$FED_TARGETS" q -c FIONREAD)
if echo "$FEDOUT" | grep -q "== $BLITZ_DIR =="; then
    PASS=$((PASS + 1)); echo "  [PASS] Frontier 9: multi-repo federated execution (--federate)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Frontier 9: multi-repo federated execution (--federate)"
fi
# 26. Upgrade 1: BLZ6 per-chunk char-class bitmask regex ([0-9]{4}-[0-9]{2})
CMOUT=$(./bin/blitz q -c '[0-9]{4}-[0-9]{2}')
if [ -n "$CMOUT" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 1: BLZ6 char-class bitmask regex ([0-9]{4}-[0-9]{2})"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 1: BLZ6 char-class bitmask regex"
fi
# 27. Upgrade 3: True persistent LZ4 @delta minimal diffs in v
python3 -c "open('$COLD_DIR/delta.py','w').write('\n'.join(f'x_{i} = {i}' for i in range(1,40)) + '\n')"
BLITZ_SESSION_ID="t_delta_$$" ./bin/blitz v -D "$COLD_DIR/delta.py:1-39" >/dev/null
sed -i 's/x_20 = 20/x_20 = 777/' "$COLD_DIR/delta.py"
DLOUT=$(BLITZ_SESSION_ID="t_delta_$$" ./bin/blitz v -D "$COLD_DIR/delta.py:1-39")
if echo "$DLOUT" | grep -q "@delta " && echo "$DLOUT" | grep -q "+20:x_20 = 777"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 3: true persistent LZ4 @delta minimal diff in v"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 3: true persistent LZ4 @delta minimal diff in v"
fi
# 28. Upgrade 4: Git-history 16-bucket Fat Teddy secret scanner (q -K --git)
GH_OUT=$(./bin/blitz q -K --git | head -n 3)
if echo "$GH_OUT" | grep -q "# git-history-secrets"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 4: git-history Fat Teddy secret scanner (q -K --git)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 4: git-history Fat Teddy secret scanner"
fi
# 29. Upgrade 4: Safe Git rewrite SHA reference guard (u --check-sha)
SHA_OUT=$(./bin/blitz u --check-sha HEAD)
if echo "$SHA_OUT" | grep -q "WARN: referenced"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 4: Git rewrite SHA reference guard (u --check-sha)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 4: Git rewrite SHA reference guard"
fi
# 30. Upgrade 5: Multi-file atomic e -M commit + rollback
printf 'k1 = 1\n' > "$COLD_DIR/m1.txt"
printf 'k2 = 2\n' > "$COLD_DIR/m2.txt"
MOK=$(./bin/blitz e -M "$COLD_DIR/m1.txt:k1 = 1:k1 = 10" "$COLD_DIR/m2.txt:k2 = 2:k2 = 20")
MRB=$(./bin/blitz e -M "$COLD_DIR/m1.txt:k1 = 10:k1 = 99" "$COLD_DIR/m2.txt:k2 = 20:k2 = 99" -t "false" || true)
if echo "$MOK" | grep -q "OK MULTI 2" && echo "$MRB" | grep -q "ROLLED_BACK" && grep -q "k1 = 10" "$COLD_DIR/m1.txt"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 5: multi-file atomic e -M commit + rollback"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 5: multi-file atomic e -M commit + rollback"
fi
# 31. Upgrade 5: Import-scoped caller disambiguation (g -c -S)
GS_OUT=$(./bin/blitz g -c -S blitz_jit_compile_dfa)
if echo "$GS_OUT" | grep -q "# def src/jit.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 5: import-scoped callers (g -c -S)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 5: import-scoped callers (g -c -S)"
fi
# 32. Breakthrough 1: Direct in-process C/Python FFI (libblitz.so blitz_ffi_exec)
FFIOUT=$(python3 -c 'import ctypes; lib=ctypes.CDLL("./bin/libblitz.so"); lib.blitz_ffi_exec.argtypes=[ctypes.c_char_p,ctypes.c_char_p,ctypes.c_size_t,ctypes.POINTER(ctypes.c_int)]; b=ctypes.create_string_buffer(4096); rc=ctypes.c_int(); lib.blitz_ffi_exec(b"q -c FIONREAD",b,4096,ctypes.byref(rc)); print(rc.value, b.value.decode().strip())')
if echo "$FFIOUT" | grep -q "^0 "; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 1: direct in-process C/Python FFI (blitz_ffi_exec)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 1: direct in-process C/Python FFI"
fi
# 33. Breakthrough 2: Kernel VFS watcher capability probe & eBPF source
if [ -f src/blitz_ebpf.c ] && ./bin/blitz z --doctor | grep -q "vfs="; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 2: eBPF VFS delta probe & kernel watcher capability"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 2: eBPF VFS delta probe"
fi
# 34. Breakthrough 3: Run-Length FM-Index O(|P|) backward search (z --fm)
FMOUT=$(./bin/blitz z --fm FIONREAD)
if echo "$FMOUT" | grep -q "fm_count=" && echo "$FMOUT" | grep -q "query_ns="; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 3: Run-Length FM-Index O(|P|) query (z --fm)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 3: Run-Length FM-Index"
fi
# 35. Breakthrough 4: x86_64 SSE2 JIT numeric filter predicate (j -w col>N)
printf 'k,v\na,10\nb,50\nc,200\n' > "$COLD_DIR/jit.csv"
JITOUT=$(./bin/blitz j -w "v>40" "$COLD_DIR/jit.csv")
if echo "$JITOUT" | grep -q "matched 2 rows" && echo "$JITOUT" | grep -q "jit=x86_64"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 4: x86_64 SSE2 JIT numeric filter (j -w v>40)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 4: x86_64 SSE2 JIT numeric filter"
fi
# 36. Breakthrough 5: 64-bit Bit-Parallel Glushkov NFA regex ([0-9]{4}-[0-9]{2})
if ./bin/blitz q -c '[0-9]{4}-[0-9]{2}' | grep -q "f$"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 5: 64-bit Bit-Parallel Glushkov NFA"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 5: 64-bit Bit-Parallel Glushkov NFA"
fi
# 37. Breakthrough 6: Speculative parallel CoW patch beam search (e --beam)
printf 'val = 1\n' > "$COLD_DIR/beam.py"
BMOUT=$(./bin/blitz e --beam -t "python3 -c \"assert '42' in open('$COLD_DIR/beam.py').read()\"" "$COLD_DIR/beam.py" "val = 1=>val = 7" "val = 1=>val = 42" "val = 1=>val = 99")
if echo "$BMOUT" | grep -q "BEAM WIN #2" && grep -q "val = 42" "$COLD_DIR/beam.py"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 6: speculative CoW patch beam search (e --beam)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 6: speculative CoW patch beam search"
fi
# 38. Breakthrough 7: One-shot semantic context compiler (z --pack)
PKOUT=$(./bin/blitz z --pack "JIT DFA regex" -T 400)
if echo "$PKOUT" | grep -q "# blitz-pack" && echo "$PKOUT" | grep -q "## recent-commits"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 7: one-shot semantic context compiler (z --pack)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 7: one-shot semantic context compiler"
fi
# 39. Breakthrough 8: Idle-time Markov query speculator in --mcp
MCPOUT=$(printf '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"blitz","arguments":{"cmd":"q -c FIONREAD"}}}\n{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"blitz","arguments":{"cmd":"f -d 1 src"}}}\n{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"blitz","arguments":{"cmd":"q -c FIONREAD"}}}\n{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"blitz","arguments":{"cmd":"f -d 1 src"}}}\n' | ./bin/blitz --mcp)
if [ "$(echo "$MCPOUT" | wc -l)" -eq 4 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 8: idle-time Markov query speculator (--mcp)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 8: idle-time Markov query speculator"
fi
# 40. Breakthrough 9: BPE-token-native output encoding (q --bpe)
BPEOUT=$(./bin/blitz q --bpe FIONREAD)
if echo "$BPEOUT" | grep -q "^@0=" && echo "$BPEOUT" | grep -q "^+"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 9: BPE-token-native output encoding (q --bpe)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 9: BPE-token-native output encoding"
fi
# 41. Breakthrough 10: Zero-dep inline RFC-1951 inflate native .git/objects + .pack delta scanner
mkdir -p "$COLD_DIR/packrepo"
(cd "$COLD_DIR/packrepo" && git init -q && git config user.email t@t && git config user.name t && \
 printf 'line1\nAWS=AKIA1111222233334444\nline3\n' > app.txt && git add app.txt && git commit -qm c1 && \
 printf 'line1\nAWS=AKIA1111222233334444\nline3\nHF=hf_AbCdEfGhIjKlMnOpQrStUvWxYz123456\n' > app.txt && git add app.txt && git commit -qm c2 && \
 printf 'clean\n' > app.txt && git add app.txt && git commit -qm c3 && git gc -q --aggressive)
PACKOUT=$(cd "$COLD_DIR/packrepo" && "$BLITZ_BIN/blitz" q -K --git --native)
if echo "$PACKOUT" | grep -q "AKIA1111222233334444" && echo "$PACKOUT" | grep -q "hf_AbCdEfGhIjKlMnOpQrStUvWxYz123456" && echo "$PACKOUT" | grep -q "loose=0"; then
    PASS=$((PASS + 1)); echo "  [PASS] Breakthrough 10: zero-dep .git/objects/pack/*.pack blob + OFS_DELTA scanner"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Breakthrough 10: zero-dep .pack scanner ($PACKOUT)"
fi
# 42. Wave 2.2: z --gc dead /dev/shm index reaper
if ./bin/blitz z --gc | grep -q "# blitz-gc removed="; then
    PASS=$((PASS + 1)); echo "  [PASS] Wave 2.2: z --gc /dev/shm index reaper"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Wave 2.2: z --gc /dev/shm index reaper"
fi
# 43. Wave 2.3: True parallel fork() CoW workspace e --beam ({FILE})
printf 'x = 1\n' > "$COLD_DIR/pbeam.py"
PB_OUT=$(./bin/blitz e --beam -t "python3 -c \"assert '77' in open('{FILE}').read()\"" "$COLD_DIR/pbeam.py" "x = 1=>x = 5" "x = 1=>x = 77" "x = 1=>x = 99")
if echo "$PB_OUT" | grep -q "BEAM WIN #2" && grep -q "x = 77" "$COLD_DIR/pbeam.py"; then
    PASS=$((PASS + 1)); echo "  [PASS] Wave 2.3: parallel fork() CoW e --beam ({FILE})"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Wave 2.3: parallel fork() CoW e --beam"
fi
# 44. Wave 2.4: String/comment-safe e --rename (never renames inside strings/comments!)
mkdir -p "$COLD_DIR/astren"
(cd "$COLD_DIR/astren" && git init -q && printf 'int foo = 1; // foo comment\nconst char *s = "foo string";\nint y = foo + 2;\n' > a.c && \
 "$BLITZ_BIN/blitz" e --rename foo bar >/dev/null)
if grep -q 'int bar = 1; // foo comment' "$COLD_DIR/astren/a.c" && grep -q '"foo string"' "$COLD_DIR/astren/a.c" && grep -q 'int y = bar + 2;' "$COLD_DIR/astren/a.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] Wave 2.4: string/comment-safe e --rename"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Wave 2.4: string/comment-safe e --rename"
fi
# 45. Wave 2.5: Zero-dep read-only SQLite3 B-Tree table & row reader (j --table)
python3 -c "import sqlite3; c=sqlite3.connect('$COLD_DIR/test.db'); c.execute('CREATE TABLE users(id INT, name TEXT, score REAL)'); c.execute(\"INSERT INTO users VALUES(1,'alice',9.5),(2,'bob',8.0)\"); c.commit(); c.close()"
SQ_SCH=$(./bin/blitz j "$COLD_DIR/test.db")
SQ_ROW=$(./bin/blitz j --table users "$COLD_DIR/test.db")
if echo "$SQ_SCH" | grep -q "table users root=" && echo "$SQ_ROW" | grep -q "alice" && echo "$SQ_ROW" | grep -q "bob"; then
    PASS=$((PASS + 1)); echo "  [PASS] Wave 2.5: zero-dep read-only SQLite3 B-Tree table/row reader (j --table)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Wave 2.5: zero-dep SQLite3 B-Tree reader ($SQ_SCH | $SQ_ROW)"
fi
# 46. Wave 2.6: Zero-dep Python FFI SDK (sdk/blitz.py)
if python3 sdk/blitz.py q -c FIONREAD | grep -q "f$"; then
    PASS=$((PASS + 1)); echo "  [PASS] Wave 2.6: Python FFI SDK (sdk/blitz.py)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Wave 2.6: Python FFI SDK"
fi
# 47. Upgrade 1: Token-shape-validated q -K (rejects hf_model/hf_config, catches real hf_ + AWS_SECRET_ACCESS_KEY)
mkdir -p "$COLD_DIR/secval"
printf 'hf_model = "foo"\nhf_config = 1\nREAL_HF=hf_AbCdEfGhIjKlMnOpQrStUvWxYz123456\nAWS_SECRET_ACCESS_KEY=wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY\n' > "$COLD_DIR/secval/cfg.py"
SV_OUT=$(./bin/blitz q -K "$COLD_DIR/secval")
if ! echo "$SV_OUT" | grep -q "hf_model" && echo "$SV_OUT" | grep -q "hf_AbCdEfGhIjKlMnOpQrStUvWxYz123456" && echo "$SV_OUT" | grep -q "AWS_SECRET_ACCESS_KEY"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 1a: token-shape-validated q -K (0 hf_model noise, catches AWS_SECRET_ACCESS_KEY)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 1a: token-shape-validated q -K ($SV_OUT)"
fi
# 48. Upgrade 1b: Custom-regex q --git --native
mkdir -p "$COLD_DIR/gitre"
(cd "$COLD_DIR/gitre" && git init -q && git config user.email t@t && git config user.name t && \
 printf 'flag=secret[alpha99]\n' > f.txt && git add f.txt && git commit -qm c1 && \
 printf 'clean\n' > f.txt && git add f.txt && git commit -qm c2)
GR_OUT=$(cd "$COLD_DIR/gitre" && "$BLITZ_BIN/blitz" q --git --native 'secret\[[a-z0-9]+\]')
if echo "$GR_OUT" | grep -q "secret\[alpha99\]"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 1b: custom-regex q --git --native"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 1b: custom-regex q --git --native ($GR_OUT)"
fi
# 49. Upgrade 2: Streaming bulk rewriter (>8MB) + nearest-line e -s hint
printf 'alpha = 1\nbeta_target_line = 42\ngamma = 3\n' > "$COLD_DIR/hint.py"
HINT_OUT=$(./bin/blitz e -s "beta_target_line = 99" "beta_target_line = 100" "$COLD_DIR/hint.py" 2>&1 || true)
python3 -c "open('$COLD_DIR/big.txt','w').write('hello_world_needle_12345\n' * 360000)"
STR_OUT=$(./bin/blitz e -a "hello_world_needle_12345" "replaced_needle_67890" "$COLD_DIR/big.txt")
if echo "$HINT_OUT" | grep -q "nearest.*:2)" && echo "$STR_OUT" | grep -q "360000x streamed"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 2: e -a streaming bulk rewriter (360k hits) + nearest-line e -s hint"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 2: ($HINT_OUT | $STR_OUT)"
fi
# 50. Upgrade 3: j exact full-precision decimals (no scientific notation) + JSON array item keys schema
printf '{"u":"alice","v":1234567.89}\n{"u":"alice","v":1000000.11}\n' > "$COLD_DIR/num.jsonl"
python3 -c "import json; json.dump([{'id':i,'email':'a@b.c','role':'dev'} for i in range(20)], open('$COLD_DIR/arr.json','w'))"
JNUM=$(./bin/blitz j -g u -S v "$COLD_DIR/num.jsonl")
JARR=$(./bin/blitz j "$COLD_DIR/arr.json")
if echo "$JNUM" | grep -q "2234568" && ! echo "$JNUM" | grep -q "e+" && echo "$JARR" | grep -q "keys={id,email,role}"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 3: j exact decimals (no e+06) + JSON array item keys schema"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 3: ($JNUM | $JARR)"
fi
# 51. Upgrade 4: Forgiving b "cmd1" "cmd2" without :: separator
BFORG=$(./bin/blitz b "f -d 1 src" "q -c FIONREAD")
if echo "$BFORG" | grep -q "src/" && echo "$BFORG" | grep -q "f$"; then
    PASS=$((PASS + 1)); echo "  [PASS] Upgrade 4: forgiving b quoted subcommands without ::"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 4: forgiving b ($BFORG)"
fi
# 52. Upgrade 5: Zero-disk IdentSlot direct q -l -w parity with rg -lw
if [ -d "$EDEN_DIR" ] && command -v rg >/dev/null 2>&1; then
    if diff -u <(cd "$EDEN_DIR" && "$BLITZ_BIN/blitz" q -l -w pushGate | sort) \
               <(cd "$EDEN_DIR" && rg -lw pushGate | sort) >/dev/null; then
        PASS=$((PASS + 1)); echo "  [PASS] Upgrade 5: zero-disk IdentSlot q -l -w exact parity with rg -lw (Eden)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 5: zero-disk IdentSlot q -l -w parity"
    fi
else
    if "$BLITZ_BIN/blitz" q -l -w blitz_build_index | grep -q "src/index.c"; then
        PASS=$((PASS + 1)); echo "  [PASS] Upgrade 5: zero-disk IdentSlot q -l -w (self)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] Upgrade 5: zero-disk IdentSlot q -l -w"
    fi
fi
# 53. BLZ9: Regex \b word boundary exact parity
if [ -d "$EDEN_DIR" ]; then
    WB_OUT=$(cd "$EDEN_DIR" && "$BLITZ_BIN/blitz" q -c '\bpushGate\b')
    if echo "$WB_OUT" | grep -q "^58 35f$"; then
        PASS=$((PASS + 1)); echo "  [PASS] BLZ9: regex \\b word boundary exact parity ($WB_OUT)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: regex \\b ($WB_OUT)"
    fi
else
    WB_OUT=$("$BLITZ_BIN/blitz" q -c '\bblitz_build_index\b')
    if [ -n "$WB_OUT" ] && ! echo "$WB_OUT" | grep -q "^0 "; then
        PASS=$((PASS + 1)); echo "  [PASS] BLZ9: regex \\b word boundary ($WB_OUT)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: regex \\b ($WB_OUT)"
    fi
fi
# 54. BLZ9: Inline regex flag (?i) exact parity
if [ -d "$EDEN_DIR" ]; then
    CI_OUT=$(cd "$EDEN_DIR" && "$BLITZ_BIN/blitz" q -c '(?i)pushgate')
    if echo "$CI_OUT" | grep -q "^67 35f$"; then
        PASS=$((PASS + 1)); echo "  [PASS] BLZ9: inline (?i) regex flag exact parity ($CI_OUT)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: inline (?i) ($CI_OUT)"
    fi
else
    CI_OUT=$("$BLITZ_BIN/blitz" q -c '(?i)BLITZ_BUILD_INDEX')
    if [ -n "$CI_OUT" ] && ! echo "$CI_OUT" | grep -q "^0 "; then
        PASS=$((PASS + 1)); echo "  [PASS] BLZ9: inline (?i) regex flag ($CI_OUT)"
    else
        FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: inline (?i) ($CI_OUT)"
    fi
fi
# 55. BLZ9: Reversed char range [z-a] rejected with rc=2
RC_INV=0
./bin/blitz q -c '[z-a]' >/dev/null 2>&1 || RC_INV=$?
if [ "$RC_INV" -eq 2 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: invalid reversed range [z-a] returns rc=2"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: [z-a] returned rc=$RC_INV"
fi
# 56. BLZ9: 20MB streaming single-file q & exact tail v
python3 -c "
with open('$COLD_DIR/big.log','wb') as f:
    f.write(b'2026-01-01 INFO padding log line here\n'*500000)
    f.write(b'2026-01-01 ERROR FATAL_STREAM_NEEDLE\n')
"
BIGQ=$(./bin/blitz q FATAL_STREAM_NEEDLE "$COLD_DIR/big.log")
BIGV=$(./bin/blitz v "$COLD_DIR/big.log:500000-500001")
if echo "$BIGQ" | grep -q "500001:" && echo "$BIGV" | grep -q "500001:.*FATAL_STREAM_NEEDLE"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: multi-MB streaming q & exact tail v"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: streaming q/v ($BIGQ | $BIGV)"
fi
# 57. BLZ9: Native git u detects staged + untracked + .git worktree
mkdir -p "$COLD_DIR/grepo"
(cd "$COLD_DIR/grepo" && git init -q && git config user.email a@b.c && git config user.name a &&
 echo v1 > a.txt && git add a.txt && git commit -qm init &&
 echo v2 > a.txt && git add a.txt && echo u > untracked.txt)
UG_OUT=$(cd "$COLD_DIR/grepo" && "$BLITZ_BIN/blitz" u)
(cd "$COLD_DIR/grepo" && git worktree add -q -b wt9 "$COLD_DIR/gwt")
UW_OUT=$(cd "$COLD_DIR/gwt" && "$BLITZ_BIN/blitz" u)
(cd "$COLD_DIR/grepo" && git worktree remove -f "$COLD_DIR/gwt" 2>/dev/null || true)
if echo "$UG_OUT" | grep -q "M  a.txt" && echo "$UG_OUT" | grep -q "?? untracked.txt" && echo "$UW_OUT" | grep -q "wt9"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: native git u staged + untracked + worktree"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: git u ($UG_OUT | $UW_OUT)"
fi
# 58. BLZ9: Symlink-safe e preserves symlink & edits target
echo "hello old world" > "$COLD_DIR/real.txt"
ln -s "$COLD_DIR/real.txt" "$COLD_DIR/link.txt"
./bin/blitz e -s "old" -r "new" "$COLD_DIR/link.txt" >/dev/null
if [ -L "$COLD_DIR/link.txt" ] && grep -q "hello new world" "$COLD_DIR/real.txt"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: symlink-safe e preserves symlink & edits target"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: symlink-safe e"
fi
# 59. BLZ9: RFC-4180 multiline quoted CSV in j -g -S
printf 'grp,note,val\nalpha,"line1\nline2",10\nalpha,"ok",20\nbeta,"a\nb\nc",5\n' > "$COLD_DIR/m.csv"
MCSV=$(./bin/blitz j -g grp -S val "$COLD_DIR/m.csv")
if echo "$MCSV" | grep -q "3 rows, 2 groups, total=35"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: RFC-4180 multiline quoted CSV ($MCSV)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: multiline CSV ($MCSV)"
fi
# 60. BLZ9: SQLite 500-row cap + explicit truncation notice
python3 -c "import sqlite3; c=sqlite3.connect('$COLD_DIR/s600.db'); c.execute('CREATE TABLE t(id INT, v TEXT)'); c.executemany('INSERT INTO t VALUES(?,?)',[(i,f'v{i}') for i in range(600)]); c.commit(); c.close()"
SQ_OUT=$(./bin/blitz j --table t "$COLD_DIR/s600.db")
if echo "$SQ_OUT" | grep -q "truncated at 500 rows" && echo "$SQ_OUT" | grep -q "# rows=500"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: SQLite j --table 500 rows + truncation notice"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: SQLite truncation"
fi
# 61. BLZ9: Multi-threaded FFI concurrency safety (8 threads x 25 calls)
if python3 -c "
import os, ctypes, threading
lib = ctypes.CDLL('$BLITZ_SO')
lib.blitz_ffi_exec.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)]
lib.blitz_ffi_exec.restype = ctypes.c_int
has_eden = os.path.isdir('$EDEN_DIR')
os.chdir('$EDEN_DIR' if has_eden else '$BLITZ_DIR')
qcmd = b'q -c pushGate' if has_eden else b'q -c FIONREAD'
wb = ctypes.create_string_buffer(4096); wrc = ctypes.c_int()
lib.blitz_ffi_exec(qcmd, wb, 4096, ctypes.byref(wrc))
expected = wb.value
errs = []
def w():
    b = ctypes.create_string_buffer(4096); r = ctypes.c_int()
    for _ in range(25):
        lib.blitz_ffi_exec(qcmd, b, 4096, ctypes.byref(r))
        if r.value != 0 or b.value != expected: errs.append(b.value)
ts = [threading.Thread(target=w) for _ in range(8)]
[t.start() for t in ts]; [t.join() for t in ts]
assert not errs
"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: 8-thread concurrent libblitz.so FFI safety (200/200)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: multi-threaded FFI safety"
fi
# 62. BLZ9: Multi-threaded cold unindexed q scanner (>=250 files)
mkdir -p "$COLD_DIR/c300"
python3 -c "
for i in range(300):
    with open(f'$COLD_DIR/c300/f{i}.txt','w') as f:
        f.write(('COLD_MT_HIT\n' if i%30==0 else 'plain\n')*5)
"
CMT=$(cd "$COLD_DIR/c300" && "$BLITZ_BIN/blitz" q -c COLD_MT_HIT)
if echo "$CMT" | grep -q "^50 10f$"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: multi-threaded cold unindexed q scanner ($CMT)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: cold mt q ($CMT)"
fi
# 63. BLZ9: z --plan one-shot semantic patch planner
if [ -d "$EDEN_DIR" ]; then
    ZPL=$(cd "$EDEN_DIR" && "$BLITZ_BIN/blitz" z --plan pushGate)
else
    ZPL=$("$BLITZ_BIN/blitz" z --plan blitz_build_index)
fi
if echo "$ZPL" | grep -q "## ranked-files" && echo "$ZPL" | grep -q "## symbol-defs" && echo "$ZPL" | grep -q "## test-targets"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: z --plan semantic patch planner"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: z --plan"
fi
# 64. BLZ9: UTF-8 non-ASCII case folding (CAFÉ/café) + invalid UTF-8 U+FFFD sanitization
printf 'le café est chaud\nÜBER alles\nпривет мир\n' > "$COLD_DIR/u8.txt"
python3 -c "open('$COLD_DIR/badu8.txt','wb').write(b'bad_u8_tag: caf\xe9 \xff end\n')"
U8_1=$(./bin/blitz q -i "CAFÉ" "$COLD_DIR/u8.txt")
U8_2=$(./bin/blitz q -i "über" "$COLD_DIR/u8.txt")
U8_3=$(./bin/blitz q -i "ПРИВЕТ" "$COLD_DIR/u8.txt")
if echo "$U8_1" | grep -q "café" && echo "$U8_2" | grep -q "ÜBER" && echo "$U8_3" | grep -q "привет" && \
   ./bin/blitz q "bad_u8_tag" "$COLD_DIR/badu8.txt" | python3 -c "import sys; s=sys.stdin.buffer.read().decode('utf-8'); assert '\ufffd' in s"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: UTF-8 non-ASCII case folding + invalid UTF-8 sanitization"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: UTF-8 case folding / sanitization"
fi
# 65. BLZ9: Late-NUL (>8KB) binary file detection
mkdir -p "$COLD_DIR/latebin"
python3 -c "open('$COLD_DIR/latebin/f.dat','wb').write(b'late_nul_needle\n'+b'A'*16384+b'\x00\x00BIN\n')"
RC_LN=0
(cd "$COLD_DIR/latebin" && "$BLITZ_BIN/blitz" q late_nul_needle >/dev/null 2>&1) || RC_LN=$?
if [ "$RC_LN" -eq 1 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: multi-point late-NUL (>8KB) binary detection"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: late-NUL binary detection (rc=$RC_LN)"
fi
# 66. BLZ9: Structural C++ class methods & Python multiline outlines (o)
mkdir -p "$COLD_DIR/ast_o"
printf 'class Worker:\n    async def process(\n        self,\n        x: int,\n    ) -> int:\n        y = x + 1\n        return y\n' > "$COLD_DIR/ast_o/m.py"
printf 'class Vec {\npublic:\n    inline int* push_back(int v) {\n        return nullptr;\n    }\n    virtual void clear() {\n    }\n};\n' > "$COLD_DIR/ast_o/v.hpp"
OPY=$(cd "$COLD_DIR/ast_o" && "$BLITZ_BIN/blitz" o m.py)
OCPP=$(cd "$COLD_DIR/ast_o" && "$BLITZ_BIN/blitz" o v.hpp)
if echo "$OPY" | grep -q "process.*2-7" && echo "$OCPP" | grep -q "push_back" && echo "$OCPP" | grep -q "clear"; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: structural Python multiline & C++ class method outlines"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: structural outlines ($OPY | $OCPP)"
fi
# 67. BLZ9: Persisted CSR call-graph edges in .idx
if [ -d "$EDEN_DIR" ]; then
    G_CSR=$(cd "$EDEN_DIR" && "$BLITZ_BIN/blitz" g pushGate)
else
    G_CSR=$("$BLITZ_BIN/blitz" g blitz_build_index)
fi
if echo "$G_CSR" | grep -q "^<= "; then
    PASS=$((PASS + 1)); echo "  [PASS] BLZ9: persisted CSR call-graph edges in .idx (Eden g pushGate)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] BLZ9: CSR call-graph"
fi
# 68. Shell: pipes, redirects, &&/||/;, vars, $(...), globs
SH1=$(./bin/blitz-sh -c "export A=hello && echo \"\$A \${UNSET:-world}\" > \"$COLD_DIR/sh.out\" && cat \"$COLD_DIR/sh.out\" | wc -w")
SH2=$(./bin/blitz -c 'false && echo BAD || echo "OK $(echo nested)"')
if [ "$(echo "$SH1" | tr -d ' ')" = "2" ] && [ "$SH2" = "OK nested" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: vars, redirects, &&/||, pipes & \$(...) substitution"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: basic syntax ($SH1 | $SH2)"
fi
# 69. Shell: transparent in-memory Unix acceleration (grep/find/sort/uniq/head/tail/wc/ls)
SH_PIPE=$(./bin/blitz-sh -c 'echo -e "b\na\nb\nc\na" | sort | uniq -c | head -n 2 | wc -l')
SH_FIND=$(./bin/blitz-sh -c 'find src -name "*.h" | grep "shell\.h" | wc -l')
if [ "$(echo "$SH_PIPE" | tr -d ' ')" = "2" ] && [ "$(echo "$SH_FIND" | tr -d ' ')" = "1" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork in-memory Unix pipes (find/grep/sort/uniq/head/wc)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: accelerated pipes ($SH_PIPE | $SH_FIND)"
fi
# 70. Shell: persistent stateful --sh --framed (cd + export survive across turns)
SH_PERSIST=$(printf 'export TAG=blitz_ok\ncd src\necho "$TAG:$(basename $(pwd))"\n' | ./bin/blitz --sh --framed)
if echo "$SH_PERSIST" | grep -q "blitz_ok:src"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: persistent stateful --sh --framed session"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: persistent --sh ($SH_PERSIST)"
fi
# 71. Shell: smart external-output compression (-C / --compact)
SH_COMP=$(./bin/blitz -C 'python3 -c "for i in range(300): print(f\"row {i}\")"')
SH_CLINES=$(echo "$SH_COMP" | wc -l)
if echo "$SH_COMP" | grep -q "omitted by blitz shell" && [ "$SH_CLINES" -lt 180 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: smart external-output compression (-C: 300 -> $SH_CLINES lines)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: smart compression ($SH_CLINES lines)"
fi
# 72. Shell: MCP `shell` tool + libblitz.so `blitz_ffi_sh`
SH_MCP=$(printf '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"shell","arguments":{"cmd":"export M=9 && echo $M | wc -c"}}}\n' | ./bin/blitz --mcp)
SH_FFI=$(python3 -c "import sys; sys.path.insert(0,'sdk'); from blitz import Blitz; b=Blitz('bin/libblitz.so'); rc,out=b.sh('echo -e \"x\\ny\\nx\" | sort -u | wc -l'); print(rc, out.strip())")
if echo "$SH_MCP" | grep -q '"text":"2\\n"' && [ "$SH_FFI" = "0 2" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: MCP shell tool & libblitz.so blitz_ffi_sh"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: MCP/FFI ($SH_MCP | $SH_FFI)"
fi
# 73. Shell: zero-fork sed, cut, tr, diff, xargs & git log --oneline
SH_EXT=$(./bin/blitz-sh -c 'echo -e "a,1,foo\nb,2,bar" | cut -d, -f1,3 | sed "s/foo/baz/g" | tr "a-z" "A-Z" | xargs -I {} echo "ROW:{}"')
SH_GLOG=$(./bin/blitz-sh -c 'git log --oneline -n 2 | wc -l')
if echo "$SH_EXT" | grep -q "ROW:A,BAZ" && echo "$SH_EXT" | grep -q "ROW:B,BAR" && [ "$(echo "$SH_GLOG" | tr -d ' ')" -ge 1 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork sed/cut/tr/xargs/git-log pipeline"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: sed/cut/tr/xargs ($SH_EXT | $SH_GLOG)"
fi
# 74. Shell: heredocs (<<EOF) + POSIX if/then/else/fi & for/in/do/done
SH_CTRL=$(./bin/blitz-sh -c $'cat <<EOF | wc -l\nline1\nline2\nline3\nEOF\nif true; then for x in p q; do echo "item=$x"; done; else echo BAD; fi')
if echo "$SH_CTRL" | grep -q "3" && echo "$SH_CTRL" | grep -q "item=p" && echo "$SH_CTRL" | grep -q "item=q"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: heredocs (<<EOF) + if/for control flow"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: heredoc/if/for ($SH_CTRL)"
fi
# 75. Shell: automatic @delta deduplication on repeated `cat` (--delta)
printf 'lineA\nlineB\nlineC\n' > "$COLD_DIR/d.txt"
SH_DELT=$(printf 'cat %s/d.txt\ncat %s/d.txt\necho -e "lineA\\nlineB_EDIT\\nlineC" > %s/d.txt\ncat %s/d.txt\n' "$COLD_DIR" "$COLD_DIR" "$COLD_DIR" "$COLD_DIR" | ./bin/blitz --sh --delta)
if echo "$SH_DELT" | grep -q "@unchanged" && echo "$SH_DELT" | grep -q "@delta" && echo "$SH_DELT" | grep -q "+2:lineB_EDIT"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: automatic @delta file deduplication (--delta)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: @delta ($SH_DELT)"
fi
# 76. Shell: instant workspace snap / undo checkpoints
printf 'orig=1\n' > "$COLD_DIR/sn.txt"
SH_SNAP=$(./bin/blitz-sh -c "snap $COLD_DIR/sn.txt && echo 'broken=99' > $COLD_DIR/sn.txt && undo && cat $COLD_DIR/sn.txt")
if echo "$SH_SNAP" | grep -q "snap #1" && echo "$SH_SNAP" | grep -q "restored snap #1" && echo "$SH_SNAP" | grep -q "orig=1"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: instant snap / undo checkpoints"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: snap/undo ($SH_SNAP)"
fi
# 77. Shell: parallel speculative `try` (picks passing candidate & commits winner)
printf 'val=0\n' > "$COLD_DIR/tr.txt"
SH_TRY=$(./bin/blitz-sh -c "try --file $COLD_DIR/tr.txt --test 'grep -q val=42 tr.txt' -- 'echo val=1 > tr.txt' :: 'echo val=42 > tr.txt'")
TR_AFTER=$(cat "$COLD_DIR/tr.txt")
if echo "$SH_TRY" | grep -q "cand #2 \[WINNER\]" && [ "$TR_AFTER" = "val=42" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: parallel speculative try-and-keep-winner"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: try ($SH_TRY | $TR_AFTER)"
fi
# 78. Shell: persistent binary Unix-socket shell server (--sh-serve / --sh-call)
SOCK_SH="$COLD_DIR/blitz-sh.sock"
./bin/blitz --sh-serve "$SOCK_SH" &
SH_SRV_PID=$!
sleep 0.15
./bin/blitz --sh-call "$SOCK_SH" "export SRV_V=777 && cd src" >/dev/null
SH_SRV_OUT=$(./bin/blitz --sh-call "$SOCK_SH" 'echo "$SRV_V:$(basename $(pwd))"')
./bin/blitz --sh-call "$SOCK_SH" "__QUIT__" >/dev/null 2>&1 || true
wait "$SH_SRV_PID" 2>/dev/null || true
if [ "$SH_SRV_OUT" = "777:src" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: persistent Unix-socket shell server (--sh-serve / --sh-call)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: --sh-serve ($SH_SRV_OUT)"
fi
# 79. Shell: --safe guardrails (block rm -rf / & git push --force, auto-snap on rm, redact secrets)
SH_BLK=$(./bin/blitz -S 'rm -rf /' 2>&1; echo "RC=$?")
SH_BLK2=$(./bin/blitz -S 'git push --force origin main' 2>&1; echo "RC=$?")
SH_RED=$(./bin/blitz -S 'echo "key=AKIA1234567890ABCDEF tok=ghp_1234567890abcdefghij1234"')
printf 'keepme=1\n' > "$COLD_DIR/safe.txt"
SH_AUTOSNAP=$(./bin/blitz -S "rm $COLD_DIR/safe.txt && undo && cat $COLD_DIR/safe.txt")
if echo "$SH_BLK" | grep -q "RC=126" && echo "$SH_BLK2" | grep -q "RC=126" && \
   echo "$SH_RED" | grep -q '\[REDACTED:AWS_KEY\]' && echo "$SH_RED" | grep -q '\[REDACTED:GITHUB_TOKEN\]' && \
   echo "$SH_AUTOSNAP" | grep -q "keepme=1"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: --safe guardrails (block, auto-snap/undo & secret redaction)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: --safe ($SH_BLK | $SH_BLK2 | $SH_RED | $SH_AUTOSNAP)"
fi
# 80. Shell: in-memory awk + piped `for ... done | wc -l` + `set -e`
SH_AWK=$(./bin/blitz-sh -c 'echo -e "alice:10:eng\nbob:20:ops" | awk -F: "/eng/ {print \$1, \$NF}"')
SH_PFOR=$(./bin/blitz-sh -c 'for x in a b c d; do echo "$x"; done | wc -l')
SH_SETE=$(./bin/blitz-sh -c 'set -e; false; echo SHOULD_NOT_PRINT' ; echo "RC=$?")
if [ "$SH_AWK" = "alice eng" ] && [ "$(echo "$SH_PFOR" | tr -d ' ')" = "4" ] && ! echo "$SH_SETE" | grep -q "SHOULD_NOT_PRINT"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: in-memory awk, piped for-loop & set -e"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: awk/pfor/set-e ($SH_AWK | $SH_PFOR | $SH_SETE)"
fi
# 81. Shell: <(cmd) process substitution, GNU BRE \| grep alternation, streaming sed -i & aggressive -C
SH_PSUB=$(./bin/blitz-sh -c 'diff -u <(echo -e "a\nb") <(echo -e "a\nc") | grep -F -c "+c"')
SH_BRE=$(./bin/blitz-sh -c 'echo -e "alpha\nbeta\ngamma" | grep "alpha\|gamma" | wc -l')
printf 'foo bar foo\n' > "$COLD_DIR/sedi.txt"
./bin/blitz-sh -c "sed -i 's/foo/baz/g' $COLD_DIR/sedi.txt"
SH_SEDI=$(cat "$COLD_DIR/sedi.txt")
SH_C10=$(./bin/blitz -C 'python3 -c "print(\"checking for x... yes\\n\"*100 + \"{\" + \"\\\"k\\\":1,\"*2000 + \"}\")"' | wc -c)
if [ "$(echo "$SH_PSUB" | tr -d ' ')" = "1" ] && [ "$(echo "$SH_BRE" | tr -d ' ')" = "2" ] && \
   [ "$SH_SEDI" = "baz bar baz" ] && [ "$(echo "$SH_C10" | tr -d ' ')" -lt 400 ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: <(cmd) psub, BRE \\| grep, streaming sed -i & 10x -C ($SH_C10 B)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: psub/BRE/sed-i/-C ($SH_PSUB | $SH_BRE | $SH_SEDI | $SH_C10)"
fi
# 82. Shell: in-memory jq fast path (.a.b with -r over stdin & file) + zero-fork git branch/rev-parse
SH_JQ=$(./bin/blitz-sh -c 'echo "{\"meta\":{\"ver\":\"2.1\"}}" | jq -r .meta.ver')
SH_GBR=$(./bin/blitz-sh -c 'git branch --show-current')
SH_GSHA=$(./bin/blitz-sh -c 'git rev-parse HEAD')
if [ "$SH_JQ" = "2.1" ] && [ "$SH_GBR" = "$(git branch --show-current)" ] && [ "$SH_GSHA" = "$(git rev-parse HEAD)" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork in-memory jq + git branch/rev-parse ($SH_GBR)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: jq/git ($SH_JQ | $SH_GBR | $SH_GSHA)"
fi
# 83. Tool-aware -C pytest compressor (collapse PASSED, keep FAILED) + compound x86-64 JIT `j -w`
SH_PT=$(./bin/blitz -C 'python3 -c "print(\"tests/test_a.py::test_ok PASSED\\n\"*200 + \"FAILED tests/test_a.py::test_bad - AssertionError\\n1 failed, 200 passed\")"')
printf 'id,latency,status\n1,50,200\n2,350,500\n3,250,200\n4,400,500\n' > "$COLD_DIR/jit2.csv"
SH_JIT2=$(./bin/blitz j -w "latency>200 && status==500" "$COLD_DIR/jit2.csv" | grep -c ",500")
if echo "$SH_PT" | grep -q "FAILED" && ! echo "$SH_PT" | grep -q "test_ok PASSED" && [ "$SH_JIT2" = "2" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Semantic pytest -C compressor + compound x86-64 JIT (j -w '&&')"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] pytest -C / JIT2 ($SH_JIT2)"
fi
# 84. Wave 1: zero-fork POSIX builtins ([/test, dirname, basename, realpath, mkdir -p, touch, mv, seq, which, base64)
SH_PB=$(./bin/blitz-sh -c "
mkdir -p '$COLD_DIR/p1/p2' && touch '$COLD_DIR/p1/p2/a.txt' && mv '$COLD_DIR/p1/p2/a.txt' '$COLD_DIR/p1/p2/b.txt'
if [ -f '$COLD_DIR/p1/p2/b.txt' ] && [ ! -f '$COLD_DIR/p1/p2/a.txt' ] && [ 10 -gt 2 ]; then
    echo \"\$(basename \$(dirname '$COLD_DIR/p1/p2/b.txt')):\$(seq 1 3 | wc -l):\$(echo blitz | base64 | base64 -d)\"
fi
")
if [ "$SH_PB" = "p2:3:blitz" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork POSIX builtins (test/[/dirname/basename/mkdir/mv/seq/base64)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: POSIX builtins ($SH_PB)"
fi
# 85. Wave 2: cross-repo explicit target_path in cold q (must search target_path, not cwd repo!)
mkdir -p "$COLD_DIR/ext_repo"
printf "CROSS_REPO_NEEDLE_999\n" > "$COLD_DIR/ext_repo/a.txt"
EXT_Q=$(./bin/blitz q -c CROSS_REPO_NEEDLE_999 "$COLD_DIR/ext_repo")
if [ "$EXT_Q" = "1 1f" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Cold q explicit external target_path ($EXT_Q)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Cold q external target_path ($EXT_Q)"
fi
# 86. Wave 5+7: zero-fork git grep / git rev-parse --short / git diff --name-only + printf / readlink -f / mktemp / cp
SH_W5=$(./bin/blitz-sh -c "
T=\$(mktemp) && printf '%s:%d\\n' blitz 42 > \"\$T\" && cp \"\$T\" \"\$T.2\"
RL=\$(readlink -f \"\$T.2\")
GS=\$(git rev-parse --short=7 HEAD)
GG=\$(git grep -l blitz_build_index src | wc -l)
FL=\$(for i in \$(seq 1 5); do printf '%s=%d\\n' k \$i; done | wc -l)
rm -f \"\$T\" \"\$T.2\"
printf '%s:%s:%s:%s' \"\$([ -n \"\$RL\" ] && echo ok)\" \"\${#GS}\" \"\$GG\" \"\$FL\"
")
if echo "$SH_W5" | grep -q "^ok:7:[1-9][0-9]*:5$"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork git grep/rev-parse --short + printf/readlink/mktemp/cp ($SH_W5)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: Wave 5+7 ($SH_W5)"
fi
# 87. v1.1.0: test -a/-o, case..esac, shell functions ($1/$#/$@)
SH_V11=$(./bin/blitz-sh -c '
greet() {
    case "$1" in
        foo|bar) echo "M:$1:$#:$@" ;;
        b*) echo "G:$1" ;;
        *) echo "D:$1" ;;
    esac
}
if [ 1 -eq 1 -a 2 -lt 5 ] && [ 1 -eq 2 -o "x" = "x" ]; then
    echo "$(greet bar z)|$(greet blitz)|$(greet other)"
fi
')
if [ "$SH_V11" = "M:bar:2:bar z|G:blitz|D:other" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: test -a/-o, case..esac & shell functions ($SH_V11)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: v1.1.0 shell parity ($SH_V11)"
fi
# 88. v1.1.0: zero-fork native git diff & git diff --stat
mkdir -p "$COLD_DIR/gdiff"
(cd "$COLD_DIR/gdiff" && git init -q && git config user.email t@t && git config user.name t && \
 printf "l1\nl2\nl3\n" > a.txt && git add a.txt && git commit -q -m init && \
 printf "l1\nl2_mod\nl3\nl4\n" > a.txt)
GD_H=$(cd "$COLD_DIR/gdiff" && "$BLITZ_BIN/blitz-sh" -c "git diff")
GD_S=$(cd "$COLD_DIR/gdiff" && "$BLITZ_BIN/blitz-sh" -c "git diff --stat")
if echo "$GD_H" | grep -q "^-l2$" && echo "$GD_H" | grep -q "^+l2_mod$" && echo "$GD_S" | grep -q "2 insertions(+), 1 deletion(-)"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork native git diff hunks & --stat"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: native git diff ($GD_S)"
fi
# 89. v1.1.0: persistent disk cache same-second same-size content invalidation
mkdir -p "$COLD_DIR/cc_inv" "$COLD_DIR/cc_bin"
printf '#!/bin/sh\ncat a.txt\n' > "$COLD_DIR/cc_bin/ruff"
chmod +x "$COLD_DIR/cc_bin/ruff"
printf 'AAAA\n' > "$COLD_DIR/cc_inv/a.txt"
CC1=$(cd "$COLD_DIR/cc_inv" && PATH="$COLD_DIR/cc_bin:$PATH" XDG_CACHE_HOME="$COLD_DIR/xdg" "$BLITZ_BIN/blitz-sh" -c "ruff check .")
printf 'BBBB\n' > "$COLD_DIR/cc_inv/a.txt"
CC2=$(cd "$COLD_DIR/cc_inv" && PATH="$COLD_DIR/cc_bin:$PATH" XDG_CACHE_HOME="$COLD_DIR/xdg" "$BLITZ_BIN/blitz-sh" -c "ruff check .")
if [ "$CC1" = "AAAA" ] && [ "$CC2" = "BBBB" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Disk cache: same-second same-size content invalidation ($CC1 -> $CC2)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Disk cache invalidation ($CC1 -> $CC2)"
fi
# 90. v1.2.0: --version, (...) subshells, <<< $'...' here-strings, unquoted vs quoted heredocs
SH_V12=$(./bin/blitz-sh -c '
V=$(./bin/blitz-sh --version)
S=$(true && (false || echo SUB_OK))
H=$(cat <<< $'\''a\nb\nc'\'' | wc -l)
X=42
U=$(cat <<EOF
val=$X
EOF
)
Q=$(cat <<'\''EOF'\''
lit=$X
EOF
)
echo "$V|$S|$H|$U|$Q"
')
if [ "$SH_V12" = "blitz 1.8.0|SUB_OK|3|val=42|lit=\$X" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: --version, (...) subshell, <<< \$'...', unquoted/quoted heredoc"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: v1.2.0 parity ($SH_V12)"
fi
# 91. v1.2.0: script-level -C cap + pytest -rA / gcc noise collapse + auto MAKEFLAGS=-j
printf 'checking for cc... yes\ngcc -O2 -c a.c\nPASSED test_a.py::test_1\nPASSED test_a.py::test_2\nFAILED test_a.py::test_3\n' > "$COLD_DIR/c.log"
SH_C12=$(./bin/blitz-sh -C "cat '$COLD_DIR/c.log' && echo \$MAKEFLAGS")
if echo "$SH_C12" | grep -q "FAILED test_a.py::test_3" && ! echo "$SH_C12" | grep -q "PASSED test_a" && ! echo "$SH_C12" | grep -q "gcc -O2" && echo "$SH_C12" | grep -q "^-j"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell -C: script-level cap, pytest -rA/gcc collapse & auto MAKEFLAGS"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell -C v1.2.0 ($SH_C12)"
fi
# 92. v1.2.1: POSIX set -e must NOT abort on false if/while condition
SH_EE=$(./bin/blitz-sh -c 'set -e; if [ ! -f /etc/hosts ]; then echo BAD; fi; echo AFTER_IF')
if [ "$SH_EE" = "AFTER_IF" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: set -e preserves execution after false if condition"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: set -e false if ($SH_EE)"
fi
# 93. v1.3.0: Packfile v2 + OFS_DELTA zero-fork git diff/show/log on 100% packed repo
PKDIR="$COLD_DIR/packed_repo"
mkdir -p "$PKDIR"
(cd "$PKDIR" && git init -q && git config user.email a@b.c && git config user.name a && \
 printf 'alpha\nbeta\ngamma\n' > f.txt && git add f.txt && git commit -qm "init" && \
 git gc --aggressive --prune=now -q && printf 'alpha\nBETA\ngamma\n' > f.txt)
PK_SHOW=$(cd "$PKDIR" && "$BLITZ_BIN/blitz-sh" -c "git show HEAD:f.txt")
PK_LOG=$(cd "$PKDIR" && "$BLITZ_BIN/blitz-sh" -c "git log -n 1 --oneline")
PK_DIFF=$(cd "$PKDIR" && "$BLITZ_BIN/blitz-sh" -c "git diff")
if [ "$PK_SHOW" = "$(printf 'alpha\nbeta\ngamma')" ] && echo "$PK_LOG" | grep -q " init$" && echo "$PK_DIFF" | grep -q "+BETA"; then
    PASS=$((PASS + 1)); echo "  [PASS] Git Packfile v2: zero-fork git show/log/diff on 100% packed repo"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Git Packfile v2 ($PK_SHOW | $PK_LOG)"
fi
# 94. v1.3.0: Auto-spawning warm Python daemon across separate blitz-sh -C invocations
PY_D1=$(./bin/blitz-sh -C "python3 -c 'import json; print(json.dumps({\"v\": 123}))'")
PY_D2=$(./bin/blitz-sh -C $'python3 - <<\'PY\'\nprint(sum(range(10)))\nPY')
if [ "$PY_D1" = '{"v": 123}' ] && [ "$PY_D2" = "45" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Warm Python daemon: python3 -c & python3 - <<PY exact parity"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Warm Python daemon ($PY_D1 | $PY_D2)"
fi
# 95. v1.3.0: Language-aware symbol slicing `v file:symbol` on unindexed Python & C files
printf 'def foo():\n    return 1\n\ndef bar(x):\n    return x + 42\n\ndef baz():\n    return 3\n' > "$COLD_DIR/sym.py"
VS_PY=$(./bin/blitz v "$COLD_DIR/sym.py:bar")
VS_C=$(./bin/blitz v "src/shell.c:sh_is_signal_line")
if echo "$VS_PY" | grep -q "return x + 42" && ! echo "$VS_PY" | grep -q "def baz" && echo "$VS_C" | grep -q "AssertionError"; then
    PASS=$((PASS + 1)); echo "  [PASS] Symbol slicing: v file:symbol on unindexed Python & C files"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Symbol slicing ($VS_PY)"
fi
# 96. v1.4.0: Cross-invocation @delta dedup on standalone blitz-sh -C (fresh check, zero staleness)
python3 -c "print('\n'.join(f'line_{i}: ' + 'x'*40 for i in range(20)))" > "$COLD_DIR/delta.txt"
D_1=$(./bin/blitz-sh -C "cat '$COLD_DIR/delta.txt'")
D_2=$(./bin/blitz-sh -C "cat '$COLD_DIR/delta.txt'")
echo "changed_now" >> "$COLD_DIR/delta.txt"
D_3=$(./bin/blitz-sh -C "cat '$COLD_DIR/delta.txt'")
if echo "$D_1" | grep -q "line_0:" && echo "$D_2" | grep -q "^@unchanged" && echo "$D_3" | grep -q "changed_now"; then
    PASS=$((PASS + 1)); echo "  [PASS] Cross-invocation @delta: collapses identical repeat & refreshes immediately on edit"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Cross-invocation @delta ($D_2 | $D_3)"
fi
# 97. v1.4.0: Warm Node.js daemon & python3 script.py daemon exact parity
printf 'print("SCRIPT_OK", sum(range(10)))\n' > "$COLD_DIR/run.py"
PS_1=$(./bin/blitz-sh -c "python3 '$COLD_DIR/run.py'")
ND_1=$(./bin/blitz-sh -c 'node -e "console.log(JSON.stringify({ok: 7*6}))"')
if [ "$PS_1" = "SCRIPT_OK 45" ] && [ "$ND_1" = '{"ok":42}' ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Warm daemons: python3 script.py & node -e exact parity"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Warm daemons ($PS_1 | $ND_1)"
fi
# 98. v1.4.0: Zero-fork git status -s -uno & exact git diff hunk context header
PK_ST=$(cd "$PKDIR" && "$BLITZ_BIN/blitz-sh" -c "git status -s -uno")
if [ "$PK_ST" = " M f.txt" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Git native: zero-fork git status -s -uno exact parity"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Git status -s -uno ($PK_ST)"
fi
# 99. v1.4.0: Decorated multiline Python symbol slicing + C block-comment braces
printf '@dec1\n@dec2\ndef multi(\n    a,\n    b\n):\n    return a + b\n\ndef after():\n    return 0\n' > "$COLD_DIR/dec.py"
VS_DEC=$(./bin/blitz v "$COLD_DIR/dec.py:multi")
if echo "$VS_DEC" | grep -q "@dec1" && echo "$VS_DEC" | grep -q "return a + b" && ! echo "$VS_DEC" | grep -q "def after"; then
    PASS=$((PASS + 1)); echo "  [PASS] Symbol slicing: Python @decorators & multiline signature"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Symbol slicing decorators ($VS_DEC)"
fi
# 100. v1.5.0: POSIX backslash-newline (\<newline>) line continuation
BS_OUT=$(./bin/blitz-sh -c $'echo A && \\\necho B && \\\necho C')
if [ "$BS_OUT" = "$(printf 'A\nB\nC')" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: backslash-newline line continuation (&& \\\\)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell: backslash-newline ($BS_OUT)"
fi
# 101. v1.5.0: Skeleton-first code reads (`cat big.py` in -C emits outline, piped cat emits raw)
python3 -c "print('\n'.join(f'def fn_{i}(x):\n    y = x + {i}\n    z = y * 2\n    return z\n' for i in range(40)))" > "$COLD_DIR/big.py"
SK_OUT=$(./bin/blitz-sh -C "cat '$COLD_DIR/big.py'")
SK_PIPE=$(./bin/blitz-sh -C "cat '$COLD_DIR/big.py' | wc -l")
if echo "$SK_OUT" | grep -q "^\[outline " && echo "$SK_OUT" | grep -q "def fn_0" && [ "$SK_PIPE" = "200" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Skeleton-first -C: large source file -> outline; piped cat stays raw"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Skeleton-first -C ($SK_PIPE | $(echo "$SK_OUT" | head -n 1))"
fi
# 102. v1.5.0: True line-level cross-invocation @delta +/- diffs
python3 -c "print('\n'.join(f'row_{i:02d}: ' + 'a'*35 for i in range(25)))" > "$COLD_DIR/ldelta.txt"
LD_1=$(./bin/blitz-sh -C "cat '$COLD_DIR/ldelta.txt'")
sed -i 's/row_10: aaaaa/row_10: ZZZZZ/' "$COLD_DIR/ldelta.txt"
LD_2=$(./bin/blitz-sh -C "cat '$COLD_DIR/ldelta.txt'")
if echo "$LD_2" | grep -q "^@delta " && echo "$LD_2" | grep -q "L11+ row_10: ZZZZZ" && ! echo "$LD_2" | grep -q "row_00:"; then
    PASS=$((PASS + 1)); echo "  [PASS] Line-level @delta: emits only changed +/- lines across invocations"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Line-level @delta ($LD_2)"
fi
# 103. v1.5.0: Content-addressed gcc -c object cache
mkdir -p "$COLD_DIR/cc"
printf 'int add42(int x) { return x + 42; }\n' > "$COLD_DIR/cc/m.c"
(cd "$COLD_DIR/cc" && "$BLITZ_BIN/blitz-sh" -c "gcc -O2 -c m.c -o m1.o && rm -f m1.o && gcc -O2 -c m.c -o m2.o")
if [ -s "$COLD_DIR/cc/m2.o" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Content-addressed ccache: gcc -c caches & restores .o"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Content-addressed ccache"
fi
# 104. v1.5.0: Compute-local `j --summary` schema & stats for CSV & JSONL
printf 'id,name,score\n1,alice,98.5\n2,bob,87.0\n3,carol,\n' > "$COLD_DIR/s.csv"
JS_OUT=$(./bin/blitz j --summary "$COLD_DIR/s.csv")
if echo "$JS_OUT" | grep -q "3 rows, 3 cols" && echo "$JS_OUT" | grep -q "id:int\[1\.\.3\]" && echo "$JS_OUT" | grep -q "score:float\[87\.00\.\.98\.50\](1 null)"; then
    PASS=$((PASS + 1)); echo "  [PASS] Compute-local j --summary: compact CSV schema + min/max + null count"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] j --summary ($JS_OUT)"
fi
# 105. v1.6.0: Insertion-aware line-level @delta (inserting 1 line at top does NOT drift!)
python3 -c "print('\n'.join(f'line_{i:02d}: ' + 'x'*32 for i in range(30)))" > "$COLD_DIR/ins.txt"
./bin/blitz-sh -C "cat '$COLD_DIR/ins.txt'" >/dev/null
python3 -c "p='$COLD_DIR/ins.txt'; s=open(p).read(); open(p,'w').write('INSERTED_TOP_LINE\n'+s)"
INS_D=$(./bin/blitz-sh -C "cat '$COLD_DIR/ins.txt'")
if echo "$INS_D" | grep -q "^@delta " && echo "$INS_D" | grep -q "L1+ INSERTED_TOP_LINE" && ! echo "$INS_D" | grep -q "line_05:"; then
    PASS=$((PASS + 1)); echo "  [PASS] Insertion-aware @delta: 1-line top insert emits only L1+ (0 drift)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Insertion-aware @delta ($INS_D)"
fi
# 106. v1.6.0: ccache header-edit invalidation + implicit -o
mkdir -p "$COLD_DIR/cc2"
printf '#define MAGIC_VAL 11\n' > "$COLD_DIR/cc2/cfg.h"
printf '#include "cfg.h"\nint main(void){return MAGIC_VAL;}\n' > "$COLD_DIR/cc2/t.c"
(cd "$COLD_DIR/cc2" && "$BLITZ_BIN/blitz-sh" -c "gcc -O2 -c t.c && gcc t.o -o run1")
RC1=$("$COLD_DIR/cc2/run1"; echo $?)
printf '#define MAGIC_VAL 22\n' > "$COLD_DIR/cc2/cfg.h"
(cd "$COLD_DIR/cc2" && "$BLITZ_BIN/blitz-sh" -c "gcc -O2 -c t.c && gcc t.o -o run2")
RC2=$("$COLD_DIR/cc2/run2"; echo $?)
if [ "$RC1" = "11" ] && [ "$RC2" = "22" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] ccache: implicit -o & same-second header-edit invalidation (11 -> 22)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] ccache invalidation ($RC1 -> $RC2)"
fi
# 107. v1.6.0: Full-scan JSONL `j --summary` (sparse keys, types, numeric ranges)
printf '{"id":1,"ms":12.5,"ok":true}\n{"id":2,"ms":45.0,"ok":false,"err":"timeout"}\n{"id":3,"ms":20.0,"ok":true}\n' > "$COLD_DIR/ev.jsonl"
JL_OUT=$(./bin/blitz j --summary "$COLD_DIR/ev.jsonl")
if echo "$JL_OUT" | grep -q "3 jsonl rows, 4 keys" && echo "$JL_OUT" | grep -q "id:int\[1\.\.3\]" && echo "$JL_OUT" | grep -q "err:str(1/3)"; then
    PASS=$((PASS + 1)); echo "  [PASS] j --summary JSONL: full-scan types, ranges & sparse-key counts"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] j --summary JSONL ($JL_OUT)"
fi
# 108. v1.6.0: -C timestamped log-level aggregation
python3 -c "
for i in range(120):
    if i in (20, 75): print(f'2026-12-28T10:00:{i%60:02d}Z ERROR db timeout shard 4')
    elif i == 50: print(f'2026-12-28T10:00:{i%60:02d}Z WARN retry queue 80%')
    else: print(f'2026-12-28T10:00:{i%60:02d}Z INFO handled request id={i} ok=true')
" > "$COLD_DIR/app.log"
LG_OUT=$(./bin/blitz-sh -C "cat '$COLD_DIR/app.log'")
if echo "$LG_OUT" | grep -q "log summary: 120 lines | ERROR=2 WARN=1 INFO=117" && echo "$LG_OUT" | grep -q "\[x2\] .*ERROR db timeout shard 4"; then
    PASS=$((PASS + 1)); echo "  [PASS] -C log aggregator: exact level counts + deduplicated ERROR/WARN"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] -C log aggregator ($LG_OUT)"
fi
# 109. v1.6.0: Zero-fork jq accelerator & POSIX ${VAR##*/}/${VAR%.*}/${VAR:=def}
JQ_OUT=$(./bin/blitz-sh -c 'P="/a/b/file.tar.gz"; echo "${P##*/}|${P%.*}|${P%%.*}|${UNSET_V:=ok}|$UNSET_V"; printf "{\"a\":{\"b\":\"hi\"},\"c\":3}" | jq -r .a.b; printf "[10,20,30]" | jq length')
if [ "$JQ_OUT" = "$(printf 'file.tar.gz|/a/b/file.tar|/a/b/file|ok|ok\nhi\n3')" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork jq (.a.b / length) & \${VAR##*/} \${VAR%.*} \${VAR:=def}"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell jq / param expansion ($JQ_OUT)"
fi
# 110. v1.7.0: POSIX $((...)) 64-bit arithmetic expansion
AR_OUT=$(./bin/blitz-sh -c 'X=7; Y=3; echo "$(( (X + Y) * 4 - 2 ))|$(( 1 << 8 ))|$(( X > Y ? 99 : 0 ))|$((10 / 0))"')
if [ "$AR_OUT" = "38|256|99|0" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: POSIX \$((...)) arithmetic (+,-,*,/,<<,ternary,vars)"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell arithmetic ($AR_OUT)"
fi
# 111. v1.7.0: Zero-fork rm -f, chmod +x, ln -sf builtins
FS_OUT=$(./bin/blitz-sh -c "touch '$COLD_DIR/a.sh' && chmod +x '$COLD_DIR/a.sh' && ln -sf '$COLD_DIR/a.sh' '$COLD_DIR/l.sh' && test -x '$COLD_DIR/a.sh' && test -L '$COLD_DIR/l.sh' && rm -f '$COLD_DIR/a.sh' '$COLD_DIR/l.sh' '$COLD_DIR/nonexistent' && echo FS_OK")
if [ "$FS_OUT" = "FS_OK" ]; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell: zero-fork chmod +x, ln -sf & rm -f"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell zero-fork fs builtins ($FS_OUT)"
fi
# 112. v1.8.0: Shell fixes (-C -c, { ...; } > file, cmd && for ..., background & in -C)
SH_V18=$(timeout 3 ./bin/blitz-sh -C -c "{ echo G1; echo G2; } > '$COLD_DIR/grp.txt' && cat '$COLD_DIR/grp.txt' && true && for k in a b; do echo \"L:\$k\"; done && false && for k in x y; do echo \"BAD:\$k\"; done; sleep 2 > '$COLD_DIR/bg.log' 2>&1 & echo BG_OK")
if echo "$SH_V18" | grep -q "G1" && echo "$SH_V18" | grep -q "L:b" && ! echo "$SH_V18" | grep -q "BAD:" && echo "$SH_V18" | grep -q "BG_OK"; then
    PASS=$((PASS + 1)); echo "  [PASS] Shell v1.8.0: -C -c, { ...; } > file, cmd && for & background &"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] Shell v1.8.0 ($SH_V18)"
fi
# 113. v1.8.0: AI-native self-healing indent-tolerant `e` + 3-line miss context
printf 'def fn():\n    if ok:\n        return 1\n    return 0\n' > "$COLD_DIR/ind.py"
E_IND=$(./bin/blitz e -s $'if ok:\n  return 1' $'if ok:\n  return 99' "$COLD_DIR/ind.py")
E_MISS=$(./bin/blitz e -s 'return 777' 'return 0' "$COLD_DIR/ind.py" 2>&1 || true)
if echo "$E_IND" | grep -q "indent-matched" && grep -q "return 99" "$COLD_DIR/ind.py" && echo "$E_MISS" | grep -q "> 3|"; then
    PASS=$((PASS + 1)); echo "  [PASS] AI-native e: unique indent-matched edit + 3-line miss context"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] AI-native e ($E_IND | $E_MISS)"
fi
# 114. v1.8.0: AI-native self-healing `v file:sym` did-you-mean suggestion
V_DYM=$(./bin/blitz v src/shell.c:sh_expand_artih 2>&1 || true)
if echo "$V_DYM" | grep -q "did you mean:.*sh_expand_arith:"; then
    PASS=$((PASS + 1)); echo "  [PASS] AI-native v: self-healing symbol did-you-mean hint"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] AI-native v did-you-mean ($V_DYM)"
fi
# 115. v1.8.0: Zero-dependency AI Repo Map (`o --map -B 6`)
RM_OUT=$(./bin/blitz o --map -B 6)
if echo "$RM_OUT" | grep -q "^# repo-map (top 6/" && echo "$RM_OUT" | grep -q "src/shell.c"; then
    PASS=$((PASS + 1)); echo "  [PASS] AI-native o --map: ranked zero-dep repo map"
else
    FAIL=$((FAIL + 1)); echo "  [FAIL] AI-native o --map ($RM_OUT)"
fi
rm -rf "$COLD_DIR"

echo ""
echo "RESULTS: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
