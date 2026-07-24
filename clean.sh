#!/usr/bin/env bash
# clean.sh — Remove build outputs

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
rm -rf "$REPO_ROOT/bin"
echo "Cleaned bin/"
