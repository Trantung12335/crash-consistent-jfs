# JFS1 — a crash-consistent journaling file system with power-failure injection

Course project 9 (file systems). A small file system that lives inside one regular file
(the *virtual disk*), with a write-ahead journal, a deterministic crash injector that can
stop the program after **any** numbered block write, an independent integrity checker, and
an oracle that says exactly which state recovery must produce.

- Design and invariants: [`docs/report.md`](docs/report.md) (the technical report)
- Oral-defense study notes: [`docs/defense-guide.md`](docs/defense-guide.md)
- Raw results: [`results/`](results/) (CSV, JSON-lines traces, charts)

## Quick start (clean Ubuntu 22.04/24.04 VM or WSL)

```bash
git clone <this repo> jfs && cd jfs
scripts/setup.sh            # apt install build-essential python3, build, run all tests
scripts/run_all.sh          # tests + crash matrix + experiments + charts + baseline demo (~10 min)
scripts/run_all.sh --quick  # same, smaller sweep (~2 min)
```

Already have gcc/make/python3? `scripts/setup.sh --no-install`.

## Commands

| Command | What it does |
|---|---|
| `make` | build `build/jfs`, `build/crashtest`, `build/bench` and the test binaries |
| `make test` | unit, functional, negative, concurrency and CLI tests |
| `make crash` | quick bounded crash matrix (exit 1 if a journaled mode is ever inconsistent) |
| `scripts/experiments.sh [--quick]` | full experiment set, writes `results/` |
| `scripts/baseline_demo.sh` | the controlled baseline failure, with trace + fsck + state dump |
| `scripts/clean.sh [--results]` | delete `build/` and scratch images (and results) |

### The `jfs` tool

```bash
J=build/jfs; IMG=work/disk.img; mkdir -p work
$J mkfs $IMG --blocks 2048 --mode data        # modes: none | metadata | data
$J mkdir $IMG /docs
echo "hello" | $J write $IMG /docs/a.txt 0    # stdin, max 32 KiB; a missing file is created first (own transaction)
echo "more"  | $J append $IMG /docs/a.txt
$J cat $IMG /docs/a.txt ; $J ls $IMG /docs ; $J stat $IMG /docs/a.txt
$J mv $IMG /docs/a.txt /a.txt ; $J rm $IMG /a.txt ; $J rmdir $IMG /docs
$J fsck $IMG        # JSON report, exit 1 if an invariant is broken
$J dump $IMG        # superblock, journal state, bitmaps, inodes, directory entries
# power failure after low-level write 5, then recovery:
$J --crash-after 5 --trace work/t.jsonl create $IMG /x ; $J recover $IMG ; $J fsck $IMG
```

Global options: `--crash-after N`, `--trace FILE`, `--cache` (volatile write cache),
`--torn` (torn write at the crash point), `--no-barrier` (no flushes), `--fsync`.

### The crash tester

```bash
build/crashtest --mode data --workload fixed                 # every crash point of the fixed workload
build/crashtest --mode metadata --workload rand:7:60 --cache --seed 3
build/crashtest --mode data --workload fixed --recovery-crash # also crash recovery itself
build/crashtest --mode none --workload fixed --save-dir results/evidence   # baseline, keep traces
```

Output: one JSON summary line; `--csv` adds one row per crash point; `--summary` appends the
summary as CSV. Exit code 0 = every crash point consistent, 1 = some failed, 2 = harness error.

## Safety

All images are regular files that the tools create (default `./work`, or a Linux temp folder
when the repo sits on a Windows drive under WSL). The tools refuse `/dev`, `/proc`, `/sys` and
anything that is not a regular file; `mkfs` refuses to overwrite without `--force`. Sizes are
capped (64 MiB images, 5000 crash points per run by default, 20 s per child, 20 saved failure
images). `scripts/clean.sh` removes everything generated.

## Layout

```
src/      disk.c (block device + fault injection + trace)  journal.c (WAL + recovery)
          fs_core.c (mkfs, mount, allocation)  fs_ops.c (operations)  fsck.c (checker)
          model.c (reference model)  canon.c (state comparison)  workload.c
          jfs.c  crashtest.c  bench.c (programs)
tests/    test_*.c (C tests), test_cli.sh
scripts/  setup, run_all, experiments, crash_matrix, baseline_demo, clean, plot.py, summarize.py
results/  generated: crash_summary.csv, crash_points.csv, sweep_summary.csv, bench.csv,
          recovery.csv, evidence/*.trace.jsonl, charts/*.svg, summary.md, environment.txt
docs/     report.md, defense-guide.md, superpowers/ (design spec and plan)
```
