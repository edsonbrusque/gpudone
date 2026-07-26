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

# Oldest glibc the Linux binary must load on: RHEL 9, Ubuntu 22.04,
# Debian 12. See the glibc-floor gotcha in CLAUDE.md.
GLIBC_FLOOR="2.34"

# The Linux binary is built against whatever glibc this machine ships, so a
# single call versioned above the floor raises it silently and only fails
# for whoever downloads the release. Checked at build time rather than in
# CI alone, so the mistake surfaces where it is made.
check_linux_abi() {
    local binary="$1"
    local needed highest lib odd

    # Both checks below test a captured string rather than a grep exit
    # status: "grep -q" combined with "-v" is not portable across greps, and
    # a guard that fails open is worse than no guard at all.

    # Any library beyond libc brings its own versioned symbols - libstdc++
    # would add GLIBCXX_*, which the GLIBC_ scan below cannot see. libdl is
    # allowed because glibc folded it into libc only in 2.34: on an older
    # build host - the documented way to lower the floor further - the same
    # -ldl still produces a second NEEDED entry.
    #
    # LC_ALL=C on every readelf call: binutils translates its output labels,
    # and "Shared library:" is matched as text here.
    needed="$(LC_ALL=C readelf -d "$binary" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p')"
    while IFS= read -r lib; do
        case "$lib" in
            libc.so.6 | libdl.so.2) ;;
            *)
                echo "ERROR: unexpected shared library dependency: ${lib:-none}" >&2
                echo "       expected libc.so.6, plus libdl.so.2 when built on glibc < 2.34" >&2
                return 1
                ;;
        esac
    done <<< "$needed"

    # Not every glibc dependency is a version number: -z pack-relative-relocs
    # adds GLIBC_ABI_DT_RELR, a marker meaning "refuse to load below 2.36".
    # The numeric scan below reduces such a name to an empty string and drops
    # it, so an unrecognized dependency has to fail here or it passes as 2.34.
    odd="$(LC_ALL=C readelf -V "$binary" | grep -oE 'GLIBC_[A-Za-z_0-9.]+' | sort -u | grep -vE '^GLIBC_[0-9.]+$' || true)"
    if [ -n "$odd" ]; then
        echo "ERROR: non-numeric glibc version dependency: $(tr '\n' ' ' <<< "$odd")" >&2
        echo "       (GLIBC_ABI_DT_RELR means DT_RELR relocations, which need glibc 2.36)" >&2
        return 1
    fi

    # A no-match grep would abort the whole script under set -e before any of
    # these messages could print, so the pipeline is allowed to fail and the
    # empty result is rejected here - an unknown version must not pass as one
    # below the floor.
    # At least one digit is required: 'GLIBC_[0-9.]*' also matches a bare
    # GLIBC_ on a name like GLIBC_ABI_DT_RELR, which then reduces to an empty
    # version. The odd-name check above rejects those first, so this pattern
    # states the contract rather than leaning on that ordering to hold.
    highest="$(LC_ALL=C readelf -V "$binary" | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)*' | sed 's/GLIBC_//' | sort -V | tail -1 || true)"
    if [ -z "$highest" ]; then
        echo "ERROR: no GLIBC_ version references found in $binary" >&2
        echo "       expected a dynamically linked binary; check readelf is present" >&2
        return 1
    fi

    # Passes only when the two are already in version order, i.e. highest <= floor.
    if ! printf '%s\n%s\n' "$highest" "$GLIBC_FLOOR" | sort -V -C; then
        echo "ERROR: glibc floor rose to $highest (must stay at or below $GLIBC_FLOOR)" >&2
        echo "       find the symbol with: readelf -sW --dyn-syms $binary" >&2
        return 1
    fi

    echo "==> Linux ABI: $(tr '\n' ' ' <<< "$needed")| glibc $highest (floor $GLIBC_FLOOR)"
}

build_linux() {
    echo "==> Building Linux..."
    mkdir -p "$REPO_ROOT/bin/linux"
    # --as-needed explicitly, not by distro default: the g++ driver always
    # appends -lstdc++ -lm, and check_linux_abi() below rejects those. Ubuntu
    # patches --as-needed into GCC's link spec and upstream binutils does not,
    # so without this the same source builds only on some distros.
    g++ $CXXFLAGS -Wl,--as-needed -o "$REPO_ROOT/bin/linux/$NAME" "$REPO_ROOT/src/$NAME.cpp" -ldl
    echo "==> Linux binary: bin/linux/$NAME ($(du -sh "$REPO_ROOT/bin/linux/$NAME" | cut -f1))"
    check_linux_abi "$REPO_ROOT/bin/linux/$NAME"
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
