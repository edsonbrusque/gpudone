#!/usr/bin/env bash
# check-help.sh — Verify README.md's usage block still matches --help
#
# Usage:
#   ./check-help.sh [path-to-binary]
#
# Default: bin/linux/gpudone
#
# README.md repeats the help text by hand, so the two drift silently whenever
# a flag, default, or range changes. Both sides are compared from the first
# option line onward, which skips the parts the README block deliberately
# omits: the "Usage: <argv[0]>" line (whose text depends on how the binary was
# invoked), the description sentence, and the "Options:" header.

set -euo pipefail

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [path-to-binary]"
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
BINARY="${1:-$REPO_ROOT/bin/linux/gpudone}"
README="$REPO_ROOT/README.md"

if [ ! -x "$BINARY" ]; then
    echo "check-help: no binary at $BINARY (run ./build.sh linux first)" >&2
    exit 1
fi

# The first fenced code block under the "## Usage" heading.
extract_readme_block() {
    awk '
        /^## Usage$/ {
            in_section = 1
            next
        }
        in_section && /^```/ {
            if (in_block) {
                exit
            }
            in_block = 1
            next
        }
        in_block {
            print
        }
    ' "$README"
}

# Everything from the first option line to the end.
from_first_option() {
    sed -n '/^  -/,$p'
}

help_text="$("$BINARY" --help | from_first_option)"
readme_text="$(extract_readme_block | from_first_option)"

if [ -z "$readme_text" ]; then
    echo "check-help: no usage block found under '## Usage' in README.md" >&2
    exit 1
fi

if [ "$help_text" != "$readme_text" ]; then
    echo "check-help: README.md usage block is out of sync with --help" >&2
    diff -u --label "README.md" --label "$BINARY --help" \
        <(printf '%s\n' "$readme_text") <(printf '%s\n' "$help_text") >&2 || true
    exit 1
fi

echo "==> README usage block matches --help"
