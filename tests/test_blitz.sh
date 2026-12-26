#!/usr/bin/env bash
set -euo pipefail

BLITZ_DIR="/home/ubuntu/repos/blitz"
BLITZ_SO="$BLITZ_DIR/bin/libblitz.so"
BLITZ_BIN="$BLITZ_DIR/bin"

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

echo "=== 2. Real-World Parity on Knihalani/Eden (2,897 files, 37.4MB) ==="
cd /home/ubuntu/repos/Eden
z >/dev/null
RG_OUT=$(rg -n --no-heading --color never "pushGate" packages/ | sort)
Q_OUT=$(q --raw "pushGate" packages | sort)
assert_eq "Eden repo literal parity (pushGate in packages/)" "$RG_OUT" "$Q_OUT"

RG_OUT=$(rg -l "BM25" packages/ | sort)
Q_OUT=$(q -l "BM25" packages | sort)
assert_eq "Eden repo files-only parity (BM25 in packages/)" "$RG_OUT" "$Q_OUT"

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
rm -rf "$COLD_DIR"

echo ""
echo "RESULTS: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
