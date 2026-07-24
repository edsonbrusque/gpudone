#!/usr/bin/env bash
# build.sh — Build gpudone
#
# Usage:
#   ./build.sh [linux|windows|all]
#
# Default: all

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
TARGET="${1:-all}"

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [linux|windows|all]"
    exit 1
fi

# Program name; also the source file stem and both binary names.
NAME="gpudone"
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra"

build_linux() {
    echo "==> Building Linux..."
    mkdir -p "$REPO_ROOT/bin/linux"
    g++ $CXXFLAGS -o "$REPO_ROOT/bin/linux/$NAME" "$REPO_ROOT/src/$NAME.cpp" -ldl
    echo "==> Linux binary: bin/linux/$NAME ($(du -sh "$REPO_ROOT/bin/linux/$NAME" | cut -f1))"
}

build_windows() {
    echo "==> Building Windows..."
    mkdir -p "$REPO_ROOT/bin/windows"
    x86_64-w64-mingw32-g++ $CXXFLAGS -static -static-libgcc -static-libstdc++ \
        -o "$REPO_ROOT/bin/windows/$NAME.exe" "$REPO_ROOT/src/$NAME.cpp"
    echo "==> Windows binary: bin/windows/$NAME.exe ($(du -sh "$REPO_ROOT/bin/windows/$NAME.exe" | cut -f1))"
}

case "$TARGET" in
    linux)
        build_linux
        ;;
    windows)
        build_windows
        ;;
    all)
        build_linux
        build_windows
        ;;
    *)
        echo "Usage: $0 [linux|windows|all]"
        exit 1
        ;;
esac
