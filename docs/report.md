# JFS1: a crash-consistent journaling file system with power-failure injection

Technical report — course project 9 (file systems). All numbers in this report come from
`scripts/experiments.sh`; the raw data is in `results/` and the exact environment is in
`results/environment.txt`.

## 1. Goal and summary

We built a small file system that lives inside one regular file used as a virtual disk. It
supports directories, create, write/append, rename/move, delete and crash recovery. A
write-ahead journal makes every operation atomic. A fault injector stops the system right
before any chosen low-level block write, and a crash tester does this for **every** write of a
workload, then runs recovery, an integrity checker and an oracle.

Main results (details in §6):

- **Journaled modes are consistent at every crash point.** 3,824 crash points in the main
  matrix and fault variants (plus 2,382 crashes injected *inside recovery*) and 57,216 crash
  points in a wide sweep of 20 random workloads × {plain, volatile cache, torn writes}:
  **0 failures** in `data` and `metadata` mode.
- **Controlled baseline failure:** without a journal (`none`), 243 of 355 crash points (68 %)
  break an invariant or lose data. 77 of them pass `fsck` but contain wrong file content.
- **Ordering matters:** with a volatile write cache and no flush barriers, the *same* journal
  fails at 178 of 184 crash points (97 %). The barriers, not the log format alone, make it safe.
- **Cost (stretch goal):** for 8 KiB appends, write amplification is 1.39 (none), 2.16
  (metadata) and 3.16 (data); with real `fsync`, throughput is 498, 201 and 161 ops/s.

## 2. Architecture

```
 jfs CLI / crashtest / bench / tests          (user programs)
        │  fs_create, fs_write, fs_rename, ...
 fs_ops.c   operations: path lookup, directories, block mapping       ─┐
 fs_core.c  mkfs, mount, bitmap + inode allocation                     │ "file system"
 journal.c  transaction buffer, commit protocol, recovery             ─┘
        │  disk_read / disk_write / disk_flush        (the only I/O path)
 disk.c     block device on a regular file: write counter, crash injection,
            volatile-cache simulation, torn writes, JSON-lines trace
        │  pread / pwrite / fsync                     (real system calls)
 host kernel + image file

 independent checkers:  fsck.c (raw image, invariants I1–I6)   model.c + canon.c (oracle)
```

**User/kernel boundary.** The file system runs in user space; `disk.c` plays the role of the
block layer and the disk. Only `disk.c` makes system calls on the image (`pread`, `pwrite`,
`fsync`). This lets us cut power at an exact write, deterministically, without root rights
and without risk to the host.

**Concurrency.** One global mutex in `struct fs` serializes operations (assumption A3).
`test_concurrency` runs 4 threads in parallel and compares the result with 4 models; built
without the mutex, the same test fails 30 of 50 checks, so the test does detect races.

## 3. On-disk structures

Block size 1024 B. Default image 2048 blocks (2 MiB); `mkfs` accepts 256–65536 blocks.

| Region | Blocks | Contents |
|---|---|---|
| superblock | 0 | magic `JFS1`, version, geometry, journal mode, CRC32 |
| journal | 1–128 | block 1: journal superblock (`seq`, CRC, inside the first sector); 2–128: log |
| inode bitmap | 129 | 1 bit per inode (inode 0 reserved) |
| block bitmap | 130… | 1 bit per block (metadata blocks always set) |
| inode table | 8 blocks | 128 inodes × 64 B: type, size, 10 direct, 1 indirect pointer |
| data | rest | file data, directory blocks (32-B entries: inode + 27-char name), indirect blocks |

Limits: file ≤ 266 KiB (10 + 256 blocks), name ≤ 27 chars, write call ≤ 32 KiB, 126 usable
inodes, 125 blocks per transaction. Each limit returns an error code and writes nothing.

## 4. Invariants

Checked by `fsck` on the raw image, without using any file-system code:

| Id | Invariant |
|---|---|
| I1 | superblock: magic, version, CRC and geometry are valid |
| I2 | free space: a block is marked used **iff** it is metadata or referenced by exactly one inode (no leak, dangling or double use, no out-of-range pointer) |
| I3 | inodes: bitmap bit set **iff** type ≠ free; every inode except root has exactly one directory entry and is reachable from root (no orphans, no cycles) |
| I4 | directory entries: point to allocated inodes; names valid and unique per directory; directory size is a multiple of 32 |
| I5 | file length: blocks = ⌈size/1024⌉, no pointer past the end, indirect block iff size > 10 KiB |
| I6 | journal: after recovery, no transaction with the expected id is left in the log |

Every invariant has a negative test that corrupts an image by hand and expects that exact
invariant id (`tests/test_fsck.c`).

## 5. Journaling: transactions, ordering, recovery

**Transaction boundary.** One operation = one transaction. During an operation, every
changed block goes into an in-memory buffer; reads see the buffer. An error anywhere aborts
the buffer, so a failed operation writes nothing. Each transaction is checkpointed and the
journal cleared before the next starts, so the journal holds at most one transaction and no
revoke records are needed.

**Commit protocol** (`tx_commit` in `src/journal.c`; *flush* = ordering barrier = `fsync`):

| Step | data mode | metadata mode (ordered) | none |
|---|---|---|---|
| 0 | — | write file data blocks home; flush | — |
| 1 | descriptor + copies of all changed blocks; flush | descriptor + copies of metadata blocks; flush | write all blocks home in ascending block order; flush |
| 2 | **commit block** (CRC over descriptor + copies); flush — *durability point* | same | — |
| 3 | checkpoint: blocks home; flush | same | — |
| 4 | journal superblock `seq+1` (journal empty); flush | same | — |

**Recovery** (every mount): read the journal superblock; if the log holds a descriptor with
id = `seq` and a commit block with the same id, count and CRC, replay it (write the copies
home), else discard it; then write `seq+1`. Replay is idempotent, so a crash during recovery
is repaired by the next recovery.

**Ordering assumptions** (each one is attacked by a test):
- A1: a 512-byte sector write is atomic. The journal superblock and the commit record lie in
  the first sector of their blocks. Attacked by `--torn`.
- A2: after a flush returns, all earlier writes are durable. Attacked by `--no-barrier --cache`.
- A3: one operation at a time. Attacked by the no-mutex build of `test_concurrency`.

## 6. Evaluation

### 6.1 Method

*Crash injection.* `crashtest` creates a template image, computes the model states S₀…Sₙ of
the workload, and makes one golden run that records for each operation *j* the numbers of its
first write, last write and commit write. Then, for each crash point N = 0 … total−1, it forks
a child that runs the whole workload on a fresh copy and calls `_exit()` right before write
N+1. The parent mounts the image (= recovery), runs `fsck`, reads the whole tree and compares
it with the model:

- data and none modes: pass iff fsck is clean and the state equals S_j (crash before the
  commit write of operation *j*) or S_{j+1} (at or after it);
- metadata mode: as above for names, types and sizes; file content may mix old and new
  512-byte sectors of the running operation.

Fault variants: `--cache` (unflushed writes survive by a seeded coin flip), `--torn` (the cut
write is half written), `--recovery-crash` (recovery itself is crashed after every possible
number of writes, then recovered again), `--no-barrier` (ablation). Workloads: a fixed list
of 16 operations that covers every operation type, and seeded random workloads with about 1 in
8 operations invalid on purpose (wrong type, existing name, holes, non-empty directory).

*Performance.* `bench` runs the same seeds in every mode on a fresh image per repetition
(5 repetitions), with and without real `fsync`, for a random workload (small writes) and a
bulk workload (8 KiB appends). Counts of writes and flushes are deterministic; times are
mean ± standard deviation.

### 6.2 Crash consistency

![crash consistency](../results/charts/crash_consistency.svg)

Every crash point of each workload (raw rows: `results/crash_points.csv`; summaries:
`results/crash_summary.csv`). *old/new* = recovered state equals the state before/after the
interrupted operation; *mixed* = metadata-mode state with old and new sectors in one file.

| mode | workload | fault variant | crash points | pass | fail | old | new | mixed | neither |
|---|---|---|---|---|---|---|---|---|---|
| none | fixed + rand:1..3:40 | – | 355 | 112 | **243** | 251 | 0 | 9 | 95 |
| metadata | fixed + rand:1..3:40 | – | 911 | 911 | 0 | 504 | 377 | 30 | 0 |
| data | fixed + rand:1..3:40 | – | 1001 | 1001 | 0 | 549 | 452 | 0 | 0 |
| metadata | rand:1:40 | cache | 263 | 263 | 0 | 149 | 104 | 10 | 0 |
| metadata | rand:2:40 | torn | 181 | 181 | 0 | 80 | 95 | 6 | 0 |
| metadata | fixed, rand:3:40 | recovery-crash | 467 (+908 in recovery) | 467 | 0 | 256 | 198 | 13 | 0 |
| data | rand:1:40 | cache | 290 | 290 | 0 | 159 | 131 | 0 | 0 |
| data | rand:2:40 | torn | 192 | 192 | 0 | 86 | 106 | 0 | 0 |
| data | fixed, rand:3:40 | recovery-crash | 519 (+1474 in recovery) | 519 | 0 | 284 | 235 | 0 | 0 |
| data | fixed | cache, **no barrier** | 184 | 6 | **178** | 21 | 1 | 0 | 162 |
| metadata | fixed | cache, **no barrier** | 164 | 6 | **158** | 21 | 1 | 0 | 142 |

Wide sweep (`results/sweep_summary.csv`): seeds 10–29, 60 operations each, modes data and
metadata, each with no fault variant, `--cache` and `--torn`: 120 runs, **57,216 crash points,
0 failures**.

### 6.3 Controlled baseline failure: no journal

What the checker finds first at the 243 failing crash points of mode `none`:

| failure | crash points | meaning |
|---|---|---|
| fsck clean, wrong content | 77 | e.g. size updated, data blocks never written: the file reads zeros |
| I3 bitmap/type mismatch | 68 | inode bit set but the inode was not written (or the reverse) |
| I3 orphan | 45 | inode allocated, directory entry never written |
| I2 leak | 30 | blocks marked used, no inode owns them |
| I4 entry to free inode | 12 | `unlink`: entry still points to an inode already freed |
| I5 size/blocks | 9 | size grew but block pointers are missing |
| I3 two entries | 2 | `rename`: new entry written, old one not yet removed |

**Why it happens (trace evidence).** Without a journal, an operation's blocks are written home
one by one (ascending block number: bitmaps, then inodes, then data). A crash between two of
those writes leaves a state that no correct sequence of operations can produce.
`scripts/baseline_demo.sh` (output in `results/baseline_demo.txt`) shows it step by step:

```
mode none — append 3000 bytes, crash after write 1
{"seq":1,"ev":"write","block":130,"region":"bbitmap","op":"append","txn":1}
{"seq":1,"ev":"crash","block":131,"region":"itable","op":"append","txn":1,...}
fsck: {"ok":false,"nviol":3,...[{"inv":"I2","msg":"block 141 marked used but unreferenced (leak)"},...]}

mode data — same crash point
{"seq":1,"ev":"write","block":2,"region":"jlog","op":"append","txn":3}     <- journal descriptor
{"seq":1,"ev":"crash","block":3,"region":"jlog",...}
recover: {"recovered":"discarded",...}   fsck: {"ok":true,...}   file unchanged
```

A crash after write 2 in mode `none` is worse: `fsck` is clean, but the 3000-byte file reads
as zeros. This is why the crash tester compares with the model and does not rely on `fsck`.
Traces of 40 failing crash points are kept in `results/evidence/`.

### 6.4 Negative tests against our own assumptions

| assumption | attack | result |
|---|---|---|
| A2: a flush orders writes | `--cache --no-barrier` | **fails** at 97 % of crash points (above) |
| A1: sector writes are atomic; commit record in sector 1 | `--torn` (cut write half written) | 0 failures; a torn commit write still commits (`test_torn_commit_write_is_still_a_complete_commit`) |
| replay is idempotent | `--recovery-crash`: crash recovery after every possible write, recover again | 0 failures in 2,382 nested crashes |
| CRC detects a bad journal | corrupt a logged block after commit | transaction discarded (`test_commit_with_bad_crc_is_discarded`) |
| A3: one operation at a time | build without the mutex | `test_concurrency` fails 30 of 50 checks |
| failed operations write nothing | disk full, inode table full, 28-char names, holes, writes > 32 KiB | 0 writes, fsck clean (`test_fs`, `test_fsck`) |

Evidence for the barrier failure (`results/evidence/data_fixed_N10.trace.jsonl`): the
transaction for `mkdir /docs` issued its commit block (write 6) and its checkpoint writes
(7–10), but with no flush the volatile cache kept only 6 of the 10 writes
(`"cache_kept":6,"cache_lost":4`). Recovery found a commit with a bad CRC (a logged copy was
lost) and discarded the transaction, while some checkpoint writes had already reached their
home blocks — a leak (I2). At crash point 6, the commit block itself was lost although the
operation had returned: a durability violation.

### 6.5 Performance and overhead (stretch goal: metadata vs data journaling)

![write amplification](../results/charts/write_amplification.svg)
![throughput](../results/charts/throughput_fsync.svg)

200 operations per run, 5 runs per cell, mean ± standard deviation. *Write amplification* =
bytes written to the device / bytes the user asked to write.

| workload | fsync | mode | ops/s | device writes/op | flushes/op | write amplification |
|---|---|---|---|---|---|---|
| bulk 8 KiB appends | on | none | 498 ± 6 | 10.69 | 1.00 | 1.39 |
| bulk 8 KiB appends | on | metadata | 201 ± 5 | 16.66 | 5.00 | 2.16 |
| bulk 8 KiB appends | on | data | 161 ± 12 | 24.38 | 4.00 | 3.16 |
| random (small writes) | on | none | 1339 ± 105 | 3.07 | 0.79 | 5.12 |
| random (small writes) | on | metadata | 289 ± 17 | 7.66 | 3.94 | 12.79 |
| random (small writes) | on | data | 304 ± 20 | 8.51 | 3.16 | 14.21 |
| bulk 8 KiB appends | off | none / metadata / data | 18438 / 14191 / 10014 | | | |
| random | off | none / metadata / data | 64061 / 34363 / 33701 | | | |

Device writes, flushes and amplification are exact counts (sd = 0 for the bulk workload,
whose operations do not depend on the seed).

### 6.6 Recovery time

![recovery time](../results/charts/recovery_time.svg)

| blocks in the committed transaction | 1 | 8 | 32 | 64 | 125 |
|---|---|---|---|---|---|
| recovery writes | 2 | 9 | 33 | 65 | 126 |
| time without fsync (µs) | 134 ± 29 | 166 ± 8 | 367 ± 119 | 613 ± 161 | 833 ± 107 |
| time with fsync (µs) | 3806 ± 754 | 3388 ± 460 | 3805 ± 291 | 4609 ± 693 | 5204 ± 389 |

Recovery work is bounded by the journal size (at most 125 replayed blocks + 1), because the
journal never holds more than one transaction.

## 7. Discussion

**Correctness.** The journaled modes passed every crash point we could generate, including
crashes inside recovery, a volatile cache with seeded loss of unflushed writes, and torn
writes. The failures we *did* produce are exactly the ones the design predicts: no journal
(mode `none`) and no ordering (no barriers). Together they show that both parts of the
write-ahead rule are needed: the log *and* the flush between "log is durable" and "home
blocks change".

**What the oracle added.** 77 of the 243 baseline failures passed `fsck`. A structural checker
alone would have called them consistent. The model comparison caught them because it knows
what the file must contain. While building the oracle, the crash tester also showed us two
mistakes in our *own* expectations (not in the file system): a torn commit write still
commits (the record is inside one sector), and in metadata mode an operation that overwrites
the end of a file and extends it leaves new bytes inside the old size before the commit. We
fixed the oracle, documented both as guarantees, and added tests for them.

**Metadata vs data journaling.** Data journaling writes every data block twice, so for large
writes it costs 46 % more device bytes than metadata journaling (3.16 vs 2.16) and is 20 %
slower with `fsync` (161 vs 201 ops/s). In exchange it gives the stronger guarantee (file
contents are atomic too). Metadata mode needs one more flush per operation (the data blocks
must be durable *before* the commit), so for small writes, where the flush count dominates,
the two modes have about the same throughput (289 vs 304 ops/s). On this machine one `fsync`
costs far more than writing one more block: the number of flushes, not the number of bytes,
decides the speed of small operations.

**Overhead of crash safety.** With `fsync`, journaling costs 2.5–4.6× throughput against
`none`. Most of it comes from our simple protocol: 4–5 flushes per operation and a checkpoint
after every commit. Group commit and lazy checkpointing (as in ext4/jbd2) would cut this, at
the price of a more complex recovery and a bigger window of operations lost at a crash.

**Measurement limitations.** The timings come from one machine under WSL 2 (ext4 inside a
virtual disk on Windows, `results/environment.txt`), so `fsync` cost includes the
virtualization layer. Runs without `fsync` mostly measure CPU and the host page cache. We
therefore base the comparison on the deterministic counts (writes, flushes, bytes) and use
times only to compare modes with each other on the same machine.

## 8. Limitations

- User-space simulator: no page cache, no real disk firmware, no kernel VFS. The crash model
  is process death plus an optional simulated volatile cache.
- Sector atomicity (A1) is assumed, not proven for real hardware; a tear inside a sector is
  not modeled.
- One transaction at a time and a checkpoint after every commit: simple and easy to verify,
  but slow (5 flushes per operation). Real journals batch transactions (group commit).
- Crash tests are single-threaded; concurrency is tested separately and without crashes.
- No permissions, timestamps, hard links, symlinks, truncate or sparse files.
- Timing numbers come from one machine (see `results/environment.txt`); under WSL the
  `fsync` cost depends on the Windows host, so compare modes with each other, not with other
  systems.
- The random workloads keep total data under 300 KB so the model never has to predict
  "disk full"; disk-full behaviour is covered by functional tests instead.

## 9. Mapping to the course outline

| Course concept | Where in this project |
|---|---|
| file-system layout | §3, `src/layout.h`, `fs_mkfs` |
| allocation, free-space management | bitmaps + first fit, `balloc`/`ialloc` in `src/fs_core.c`; invariant I2/I3 |
| directories, path lookup | `src/fs_ops.c` (`split`, `walk`, `dir_add`), invariant I4 |
| file length / block mapping | direct + indirect pointers, `inode_block`, invariant I5 |
| journaling, write-ahead logging | `src/journal.c`, §5 |
| crash recovery | `journal_recover`, idempotent replay, `--recovery-crash` |
| I/O ordering, barriers, disk caches | `disk_flush`, `--cache`, `--no-barrier`, §6 |
| user/kernel boundary | §2; `disk.c` is the only code doing system calls |
| synchronization | global mutex, `test_concurrency` |
| fault injection and testing | `crashtest`, model oracle, negative tests |

## 10. Reproduction

```bash
scripts/setup.sh           # on a clean Ubuntu VM: installs build-essential + python3, builds, tests
scripts/run_all.sh         # everything in this report; ~10 minutes
scripts/baseline_demo.sh   # the controlled baseline failure with evidence
```
