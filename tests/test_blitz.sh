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

echo ""
echo "RESULTS: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
