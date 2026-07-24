#!/usr/bin/env bash
# build.sh — Build gpu_monitor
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
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra"

build_linux() {
    echo "==> Building Linux..."
    mkdir -p "$REPO_ROOT/bin/linux"
    g++ $CXXFLAGS -o "$REPO_ROOT/bin/linux/gpu_monitor" "$REPO_ROOT/src/gpu_monitor.cpp" -ldl
    echo "==> Linux binary: bin/linux/gpu_monitor ($(du -sh "$REPO_ROOT/bin/linux/gpu_monitor" | cut -f1))"
}

build_windows() {
    echo "==> Building Windows..."
    mkdir -p "$REPO_ROOT/bin/windows"
    x86_64-w64-mingw32-g++ $CXXFLAGS -static -static-libgcc -static-libstdc++ \
        -o "$REPO_ROOT/bin/windows/gpu_monitor.exe" "$REPO_ROOT/src/gpu_monitor.cpp"
    echo "==> Windows binary: bin/windows/gpu_monitor.exe ($(du -sh "$REPO_ROOT/bin/windows/gpu_monitor.exe" | cut -f1))"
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
