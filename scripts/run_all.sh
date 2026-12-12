#!/usr/bin/env bash
# One command from a fresh clone: build, all tests, crash matrix, experiments, charts, demo.
#   scripts/run_all.sh [--quick]
set -euo pipefail
cd "$(dirname "$0")/.."
make -j"$(nproc)"
make test
scripts/crash_matrix.sh
scripts/experiments.sh "${1:-}"
scripts/baseline_demo.sh > results/baseline_demo.txt 2>&1 || true
echo "done: see results/summary.md, results/charts/, results/baseline_demo.txt"
