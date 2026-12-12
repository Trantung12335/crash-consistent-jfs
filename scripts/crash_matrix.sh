#!/usr/bin/env bash
# Quick bounded crash matrix (used by `make crash`). Exit 1 if a journaled mode fails.
set -uo pipefail
source "$(dirname "$0")/common.sh"
CT="$BIN/crashtest --work $JFS_WORK --quiet"
bad=0
for mode in data metadata; do
    for wl in fixed rand:1:40; do
        out=$($CT --mode "$mode" --workload "$wl") || bad=1
        echo "$out"
    done
done
echo "-- baseline (expected to fail):"
$CT --mode none --workload fixed || true
[ $bad -eq 0 ] && echo "crash matrix: journaled modes consistent at every crash point" || echo "crash matrix: FAILURES"
exit $bad
