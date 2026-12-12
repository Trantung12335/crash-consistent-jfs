#!/usr/bin/env bash
# Remove build output and scratch images. Results under results/ are kept unless --results is given.
set -euo pipefail
source "$(dirname "$0")/common.sh"
make -C "$ROOT" clean >/dev/null
rm -rf "$JFS_WORK"
[ "${1:-}" = "--results" ] && rm -rf "$RESULTS"
echo "cleaned build/ and $JFS_WORK"
