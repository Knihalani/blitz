#!/usr/bin/env bash
set -euo pipefail

# One-command installer for blitz (Linux x86-64/ARM64 & macOS Apple Silicon)
# Works both from a local clone (builds from source) and via:
#   curl -fsSL https://raw.githubusercontent.com/Knihalani/blitz/main/install.sh | bash
REPO="${BLITZ_REPO:-Knihalani/blitz}"
INSTALL_DIR="${BLITZ_INSTALL_DIR:-$HOME/.local/bin}"
SCRIPT_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi

PORTABLE=0
FROM_RELEASE=0
NO_INIT=0
INIT_ARGS=()
for arg in "$@"; do
    case "$arg" in
        --portable) PORTABLE=1 ;;
        --release)  FROM_RELEASE=1 ;;
        --no-init)  NO_INIT=1 ;;
        *)          INIT_ARGS+=("$arg") ;;
    esac
done

install_symlinks() {
    local dir="$1"
    for c in q f v o k n u b z w g j t e blitz-sh; do
        ln -sf blitz "$dir/$c"
    done
}

if [ "$FROM_RELEASE" -eq 0 ] && [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/Makefile" ]; then
    cd "$SCRIPT_DIR"
    if ! command -v make >/dev/null 2>&1; then
        echo "blitz: 'make' is required to build from source (or pass --release)" >&2
        exit 1
    fi
    if ! command -v gcc >/dev/null 2>&1 && ! command -v clang >/dev/null 2>&1; then
        echo "blitz: a C compiler (gcc or clang) is required to build from source (or pass --release)" >&2
        exit 1
    fi
    mkdir -p "$INSTALL_DIR"
    if [ "$PORTABLE" -eq 1 ]; then
        make -s portable
        cp -f bin/blitz-portable "$INSTALL_DIR/blitz"
        install_symlinks "$INSTALL_DIR"
    elif [ "$INSTALL_DIR" = "$HOME/.local/bin" ]; then
        make -s all && make -s install
    else
        make -s all
        cp -f bin/blitz "$INSTALL_DIR/blitz"
        install_symlinks "$INSTALL_DIR"
    fi
else
    OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
    ARCH="$(uname -m)"
    case "$ARCH" in
        x86_64|amd64)  ARCH="x86_64" ;;
        aarch64|arm64) ARCH="arm64" ;;
        *) echo "blitz: unsupported arch '$ARCH'" >&2; exit 1 ;;
    esac
    ASSET="blitz-${OS}-${ARCH}.tar.gz"
    BASE_URL="https://github.com/${REPO}/releases/latest/download"
    TMP="$(mktemp -d)"
    trap 'rm -rf "$TMP"' EXIT
    echo "Downloading ${ASSET} from ${REPO}..."
    curl -fsSL "${BASE_URL}/${ASSET}" -o "$TMP/${ASSET}"
    curl -fsSL "${BASE_URL}/${ASSET}.sha256" -o "$TMP/${ASSET}.sha256"
    if command -v sha256sum >/dev/null 2>&1; then
        (cd "$TMP" && sha256sum -c "${ASSET}.sha256" >/dev/null)
    elif command -v shasum >/dev/null 2>&1; then
        (cd "$TMP" && shasum -a 256 -c "${ASSET}.sha256" >/dev/null)
    fi
    mkdir -p "$INSTALL_DIR"
    tar -xzf "$TMP/${ASSET}" -C "$TMP"
    cp -f "$TMP/blitz" "$INSTALL_DIR/blitz"
    chmod +x "$INSTALL_DIR/blitz"
    install_symlinks "$INSTALL_DIR"
    echo "Installed blitz (${OS}-${ARCH}) to $INSTALL_DIR/blitz"
fi

if [ "$NO_INIT" -eq 0 ]; then
    if [ "${#INIT_ARGS[@]}" -gt 0 ]; then
        "$INSTALL_DIR/blitz" init "${INIT_ARGS[@]}"
    else
        "$INSTALL_DIR/blitz" init --shell
    fi
fi
