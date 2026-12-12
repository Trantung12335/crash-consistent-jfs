#!/usr/bin/env bash
# Clean-machine setup: install the toolchain (Ubuntu/Debian), build, run all tests.
#   scripts/setup.sh              install packages with apt (asks for sudo), build, test
#   scripts/setup.sh --no-install skip apt (toolchain already present)
set -euo pipefail
cd "$(dirname "$0")/.."

if [ "${1:-}" != "--no-install" ]; then
    if command -v apt-get >/dev/null; then
        echo "== installing build-essential and python3 (needs sudo)"
        sudo apt-get update -qq
        sudo apt-get install -y -qq build-essential python3
    else
        echo "apt-get not found: install gcc, make and python3 yourself, then run: scripts/setup.sh --no-install"
        exit 1
    fi
fi

echo "== toolchain"
gcc --version | head -1
make --version | head -1
python3 --version

echo "== build"
make clean >/dev/null
make -j"$(nproc)"

echo "== tests"
make test
echo "setup OK. Next: scripts/run_all.sh  (or scripts/baseline_demo.sh for the demonstration)"
