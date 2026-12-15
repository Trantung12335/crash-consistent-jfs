# JFS1 — a crash-consistent journaling file system with power-failure injection

Operating Systems course project 9 (file systems), written in C11.

JFS1 is a small file system that lives inside one regular file (the *virtual disk*). It has a
write-ahead journal, a deterministic crash injector that stops the program before **any**
numbered block write, an independent integrity checker (`fsck`), and a model (the *oracle*)
that says exactly which state recovery must produce.

**Team:** [Name 1] · [Name 2] · [Name 3] · [Name 4] · [Name 5]

## Main results

| Experiment | Crash points | Failures |
|---|---|---|
| journal on (`data` and `metadata` modes), incl. volatile cache and torn writes | 3,824 | **0** |
| crashes injected *inside* recovery | 2,382 | **0** |
| wide sweep: 20 random workloads × 60 operations × {plain, cache, torn} | 57,216 | **0** |
| controlled baseline: **no journal** (`none`) | 355 | **243 (68 %)** — 77 of them pass `fsck` but hold wrong data |
| ablation: journal **without flush barriers** (volatile cache) | 184 | **178 (97 %)** |

Cost (stretch goal, 8 KiB appends): write amplification 1.39 (`none`) · 2.16 (`metadata`) ·
3.16 (`data`); throughput with real `fsync` 498 · 201 · 161 operations per second.

![crash consistency](results/charts/crash_consistency.svg)

**Easiest way to see the results:** [`results/README.md`](results/README.md) — every result
in plain words, with the charts. All numbers come from `scripts/run_all.sh`; the raw data is in
[`results/`](results/).

## Documents

| Document | What it is |
|---|---|
| [`docs/report.md`](docs/report.md) | technical report: design, invariants, journal protocol, evaluation, limitations |
| [`docs/defense-guide.md`](docs/defense-guide.md) | oral-defense study guide: user/kernel boundary, resource management, failure invariant |
| [`docs/presentation/Slides_Project9_Journaling_FS.pptx`](docs/presentation/Slides_Project9_Journaling_FS.pptx) | 19 editable slides with speaker notes |
| [`docs/presentation/Presentation_Script_Project9.docx`](docs/presentation/Presentation_Script_Project9.docx) | speaker script for 5 speakers + defense Q&A |
| [`results/README.md`](results/README.md) | **results at a glance**: plain words + charts, generated |
| [`results/summary.md`](results/summary.md) | all result tables, generated |
| [`results/baseline_demo.txt`](results/baseline_demo.txt) | output of the baseline-failure demo |

## Quick start (clean Ubuntu 22.04 / 24.04, VM or WSL)

```bash
git clone https://github.com/Trantung12335/crash-consistent-jfs.git jfs && cd jfs
scripts/setup.sh            # apt install build-essential python3, build, run all tests
scripts/run_all.sh          # tests + crash matrix + experiments + charts + baseline demo (about 5-10 min)
scripts/baseline_demo.sh    # the controlled baseline failure, step by step (a few seconds)
```

- Already have gcc, make and python3? Use `scripts/setup.sh --no-install`.
- `scripts/run_all.sh --quick` runs a smaller sweep (about 2 min).
- Verified on a fresh Ubuntu 22.04 (gcc 11.4) and on Ubuntu 24.04 (gcc 13.3): 0 compiler
  warnings, all 444 unit checks and 17 CLI tests pass, crash results identical on both.

## How it works (short)

```
 jfs CLI / crashtest / bench / tests          user programs
        │  fs_create, fs_write, fs_rename, ...
 fs_ops.c, fs_core.c, journal.c               the file system (runs in user space)
        │  disk_read / disk_write / disk_flush
 disk.c                                       "block layer + disk": write counter, crash
        │  pread / pwrite / fsync              injection, volatile cache, torn writes, trace
 host kernel + image file                     <- the real user/kernel boundary
```

- **Journal:** one transaction per operation. Commit = (1) log the blocks → flush,
  (2) commit block with CRC32 → flush (*commit point*), (3) checkpoint home → flush,
  (4) mark the journal empty → flush. Recovery replays a committed transaction and
  discards an uncommitted one; replay is idempotent.
- **Modes:** `data` (all blocks journaled, operations fully atomic), `metadata` (ordered
  mode like ext4 `data=ordered`), `none` (no journal: the baseline).
- **Crash testing:** for every crash point N, a child process runs the workload and calls
  `_exit(77)` before write N+1; the parent recovers, runs `fsck` (invariants I1–I6) and
  compares the whole tree with the model.

Details: [`docs/report.md`](docs/report.md).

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

## Repository layout

```
src/      disk.c (block device + fault injection + trace)  journal.c (WAL + recovery)
          fs_core.c (mkfs, mount, allocation)  fs_ops.c (operations)  fsck.c (checker)
          model.c (reference model)  canon.c (state comparison)  workload.c
          jfs.c  crashtest.c  bench.c (programs)
tests/    test_*.c (C tests), test_cli.sh
scripts/  setup, run_all, experiments, crash_matrix, baseline_demo, clean, plot.py, summarize.py
results/  generated: README.md (results page), crash_summary.csv, crash_points.csv, sweep_summary.csv, bench.csv,
          recovery.csv, evidence/*.trace.jsonl, charts/*.svg, summary.md, environment.txt
docs/     report.md, defense-guide.md, presentation/ (slides + script),
          superpowers/ (design spec and implementation plan)
```
