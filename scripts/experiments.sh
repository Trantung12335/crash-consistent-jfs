#!/usr/bin/env bash
# Full experiment set. Regenerates everything under results/.
#   scripts/experiments.sh          full run (about 5-10 minutes)
#   scripts/experiments.sh --quick  smaller sweep and fewer repetitions (about 1 minute)
set -uo pipefail
source "$(dirname "$0")/common.sh"
QUICK=0; [ "${1:-}" = "--quick" ] && QUICK=1
CT="$BIN/crashtest --work $JFS_WORK --quiet"
SUM="$RESULTS/crash_summary.csv"
PTS="$RESULTS/crash_points.csv"
EV="$RESULTS/evidence"
rm -f "$SUM" "$PTS" "$RESULTS/sweep_summary.csv" "$RESULTS/bench.csv" "$RESULTS/recovery.csv"
rm -rf "$EV"; mkdir -p "$EV"

echo "== environment"
{
    echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel: $(uname -srm)"
    echo "gcc: $(gcc --version | head -1)"
    echo "cpu: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
    echo "cores: $(nproc)"
    echo "work dir: $JFS_WORK ($(df -T "$JFS_WORK" | awk 'NR==2{print $2}'))"
    echo "git: $(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo n/a)"
} > "$RESULTS/environment.txt"
cat "$RESULTS/environment.txt"

run() { $CT --summary "$SUM" "$@" >/dev/null 2>>"$RESULTS/crash_stderr.log"; echo "  $* -> exit $?"; }
: > "$RESULTS/crash_stderr.log"

echo "== 1. crash matrix (every crash point, per-point CSV)"
for mode in none metadata data; do
    for wl in fixed rand:1:40 rand:2:40 rand:3:40; do
        run --mode $mode --workload $wl --csv "$PTS"
    done
done

echo "== 2. fault variants on journaled modes"
for mode in metadata data; do
    run --mode $mode --workload rand:1:40 --cache --seed 7 --csv "$PTS"
    run --mode $mode --workload rand:2:40 --torn --csv "$PTS"
    run --mode $mode --workload fixed --recovery-crash --csv "$PTS"
    run --mode $mode --workload rand:3:40 --recovery-crash --csv "$PTS"
done

echo "== 3. baselines with evidence (traces of failing points in results/evidence)"
$CT --mode none --workload fixed --save-dir "$EV" >/dev/null 2>>"$RESULTS/crash_stderr.log"   # traces only (no summary row: same as matrix run)
run --mode data --workload fixed --cache --no-barrier --seed 7 --save-dir "$EV" --csv "$PTS"
run --mode metadata --workload fixed --cache --no-barrier --seed 7 --csv "$PTS"
rm -f "$EV"/*.img    # images are large; the traces are the evidence (re-create with crashtest)

echo "== 4. wide sweep (random seeds, summary only)"
if [ $QUICK -eq 1 ]; then SEEDS="10 11 12"; else SEEDS="$(seq 10 29)"; fi
for s in $SEEDS; do
    for mode in metadata data; do
        for fl in "" "--cache --seed $s" "--torn"; do
            $CT --summary "$RESULTS/sweep_summary.csv" --mode $mode --workload rand:$s:60 $fl >/dev/null 2>>"$RESULTS/crash_stderr.log"
        done
    done
done
echo "  sweep rows: $(($(wc -l < "$RESULTS/sweep_summary.csv") - 1))"

echo "== 5. performance (same seeds for every mode)"
REPS=5; [ $QUICK -eq 1 ] && REPS=2
for fs in "" "--fsync"; do
    for mode in none metadata data; do
        "$BIN/bench" --work "$JFS_WORK" --mode $mode --ops 200 --reps $REPS $fs --csv "$RESULTS/bench.csv"
        "$BIN/bench" --work "$JFS_WORK" --mode $mode --ops 200 --reps $REPS --bulk 8192 $fs --csv "$RESULTS/bench.csv"
    done
    "$BIN/bench" --work "$JFS_WORK" --recovery --reps $REPS $fs --csv "$RESULTS/recovery.csv"
done

echo "== 6. charts"
python3 "$ROOT/scripts/plot.py" "$RESULTS" || echo "  (chart step skipped: python3 missing?)"
python3 "$ROOT/scripts/summarize.py" "$RESULTS" | tee "$RESULTS/summary.md"
python3 "$ROOT/scripts/results_page.py" "$RESULTS"   # results/README.md: plain-words page with charts
