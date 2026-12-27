#!/usr/bin/env bash
set -euo pipefail

# One-command installer for blitz (Linux x86-64/ARM64 & macOS Apple Silicon/Intel)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

if ! command -v make >/dev/null 2>&1; then
    echo "blitz: 'make' is required to build from source" >&2
    exit 1
fi
if ! command -v gcc >/dev/null 2>&1 && ! command -v clang >/dev/null 2>&1; then
    echo "blitz: a C compiler (gcc or clang) is required to build from source" >&2
    exit 1
fi

PORTABLE=0
INIT_ARGS=()
for arg in "$@"; do
    if [ "$arg" = "--portable" ]; then
        PORTABLE=1
    else
        INIT_ARGS+=("$arg")
    fi
done

if [ "$PORTABLE" -eq 1 ]; then
    make -s portable
    mkdir -p "$HOME/.local/bin"
    cp -f bin/blitz-portable "$HOME/.local/bin/blitz"
    for c in q f v o k n u b z w g j t e; do ln -sf blitz "$HOME/.local/bin/$c"; done
    ln -sf blitz "$HOME/.local/bin/blitz-sh"
else
    make -s all && make -s install
fi

if [ "${#INIT_ARGS[@]}" -gt 0 ]; then
    "$HOME/.local/bin/blitz" init "${INIT_ARGS[@]}"
else
    "$HOME/.local/bin/blitz" init --shell
fi
