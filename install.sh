#!/usr/bin/env bash
set -euo pipefail

# One-command installer for blitz (builds binaries, zero-fork Bash builtins, and configures coding agents)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

make -s && make -s install
"$HOME/.local/bin/blitz" init "$@"
