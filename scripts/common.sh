# Sourced by the other scripts. Sets ROOT, JFS_WORK (scratch images) and RESULTS.
# Images go to ./work, except when the repo sits on a Windows drive under WSL (/mnt/c/...):
# that file system is slow for thousands of small writes, so a Linux-native folder is used.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ -z "${JFS_WORK:-}" ]; then
    case "$ROOT" in
        /mnt/*) JFS_WORK="${TMPDIR:-/tmp}/jfs-work-$(id -u)" ;;
        *)      JFS_WORK="$ROOT/work" ;;
    esac
fi
RESULTS="${JFS_RESULTS:-$ROOT/results}"
mkdir -p "$JFS_WORK" "$RESULTS"
BIN="$ROOT/build"
