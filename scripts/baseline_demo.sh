#!/usr/bin/env bash
# Controlled baseline failure, step by step, with trace and state evidence.
# The same crash point is run on an unjournaled image (mode none) and a journaled one (mode data).
set -uo pipefail
source "$(dirname "$0")/common.sh"
J="$BIN/jfs"
D="$JFS_WORK/demo"
rm -rf "$D"; mkdir -p "$D"
bytes() { head -c "$1" /dev/zero | tr '\0' 'A'; }

for mode in none data; do
    IMG="$D/$mode.img"
    echo "=================== mode: $mode ==================="
    $J mkfs "$IMG" --blocks 1024 --mode $mode >/dev/null
    $J mkdir "$IMG" /docs 2>/dev/null
    $J create "$IMG" /docs/a 2>/dev/null
    echo "--- append 3000 bytes to /docs/a, power failure after low-level write 1"
    bytes 3000 | $J --trace "$D/$mode.trace.jsonl" --crash-after 1 append "$IMG" /docs/a
    echo "exit code $? (77 = injected crash)"
    echo "--- trace of the interrupted operation:"
    grep -v txn_begin "$D/$mode.trace.jsonl"
    echo "--- recovery (mount):"
    $J recover "$IMG"
    echo "--- fsck after recovery:"
    $J fsck "$IMG"
    echo "--- state snapshot:"
    $J dump "$IMG" | grep -E "journal|bitmap|inode 3"
    echo
done

echo "=================== silent data loss (mode none, crash after write 2) ==================="
IMG="$D/none2.img"
$J mkfs "$IMG" --blocks 1024 --mode none >/dev/null
$J create "$IMG" /f 2>/dev/null
bytes 3000 | $J --crash-after 2 append "$IMG" /f
echo "fsck says:"; $J fsck "$IMG"
echo "but the file has size 3000 and its first bytes are:"
$J cat "$IMG" /f | head -c 16 | od -c | head -2
echo "(zeros, not 'A': the inode was written before the data blocks; fsck cannot see this, the model oracle can)"
