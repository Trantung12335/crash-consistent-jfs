# Design: Crash-Consistent Journaling File System with Power-Failure Injection

Date: 2026-12-13. Course project 9 (area: file systems).

## 1. Intent

A graded OS course project. We build a small file system that lives inside one regular
host file (the "virtual disk"), add a write-ahead journal, and prove with automated
crash injection that recovery always restores a well-defined consistency model.

Success = every item of the brief, the minimum acceptance gate, and the submission
package is covered with evidence (code, tests, raw traces, measurements, report), and
every team member can explain the design in the oral defense.

### Goals
- Create, write/append, rename/move, delete (files and empty directories), recovery.
- Explicit on-disk structures and checkable invariants.
- Write-ahead journal with documented transaction boundaries and ordering rules.
- Deterministic crash injection after any numbered low-level write; automatic
  enumeration of all crash points of a workload.
- An integrity checker (fsck) run after every injected crash; it reports structural
  invariants and data/metadata guarantees.
- At least one controlled baseline failure with trace evidence.
- Stretch goal: compare metadata-only (ordered) journaling with full data journaling.
- Quantitative evaluation with repeated runs; negative tests aimed at our own
  assumptions.
- Clean-VM setup script and documented commands.

### Non-goals
- Not a kernel module or FUSE mount. It is a user-space library + CLI.
- No permissions, timestamps, hard links, symlinks, sparse files, or truncate.
- No group commit (one operation = one transaction).
- No fsck repair mode. Recovery must work without manual repair.

### Anti-goals (would be a failure even if it "works")
- Only the demo path works; error paths and edge cases untested.
- Crash tests that are random or unbounded (not reproducible from a seed/number).
- Claims without raw evidence (traces, CSV, fsck JSON).
- Anything that touches files outside the project work directory.

## 2. Constraints
- Language: C (C11), gcc, make, bash. Linux target (Ubuntu in WSL for development,
  fresh Ubuntu VM for the reproduction demo). Optional Python 3 + matplotlib only for
  charts; all results also exist as CSV.
- Must rebuild from a clean VM with one script.

## 3. Approaches considered (decision: A)

| | Approach | Trade-off |
|---|---|---|
| **A (chosen)** | **fork + `_exit()` at write N.** Parent forks a child per crash point; child runs the workload; the device layer calls `_exit()` when write N completes. Parent then runs recovery + fsck. | Matches the brief literally (the system really terminates). Deterministic. Easy to explain. Each crash point re-runs the workload (fine for thousands of points). |
| B | Record all writes once, rebuild a disk image from the first N writes. | Faster and explores reorderings, but nothing really terminates; harder to explain. |
| C | `kill -9` at random times. | Not deterministic. Rejected. |

The user chose A. Optional extension inside A: a simulated volatile write cache
(see 6.3) to test I/O ordering.

## 4. On-disk layout

Block size 1024 bytes (constant `BS`). Default disk 2048 blocks (2 MiB); `mkfs`
accepts 256..65536 blocks. All integers little-endian `uint32_t`.

| Region | Blocks | Contents |
|---|---|---|
| Superblock | 0 | magic `0x4A465331` ("JFS1"), version, total_blocks, region offsets/sizes, journal mode, CRC32 of the struct |
| Journal | 1 .. J (default J = 128) | block 1 = journal superblock; rest = journal log area |
| Inode bitmap | 1 block | bit i = inode i in use (inode 0 reserved, always set) |
| Block bitmap | ceil(total/8192) blocks | bit b = block b in use (all metadata blocks always set) |
| Inode table | 8 blocks | 128 inodes x 64 bytes |
| Data | rest | file and directory blocks |

**Inode (64 bytes):** `type` (0 free, 1 file, 2 dir), `size` (bytes), `direct[10]`,
`indirect` (one block of 256 pointers), padding. Max file size (10+256) x 1 KiB =
266 KiB. Pointer value 0 = "no block" (block 0 is the superblock, never data).

**Directory entry (32 bytes):** `ino` (uint32, 0 = empty slot), `name[28]`
(NUL-terminated, 1..27 chars, no `/`, not `.` or `..`). Root = inode 1. Directory
size is a multiple of 32; deleted entries become empty slots and are reused.

**Journal superblock:** magic, `seq` (id of the next transaction expected), CRC32.
It fits in the first 512 bytes (see sector-atomicity assumption, 6.4).

**Journal transaction (in the log area, starting at block 2):**
1. Descriptor block: magic, `txn_id`, count n, `targets[n]` (home block numbers).
2. n data blocks: full copies of the new block contents.
3. Commit block: magic, `txn_id`, n, CRC32 over descriptor + n data blocks.

## 5. Invariants (checked by fsck)

- **I1 Superblock:** magic, version, CRC, region geometry consistent with disk size.
- **I2 Free space (block bitmap):** a block is marked used **iff** it is a metadata
  block or is referenced by exactly one allocated inode (direct, indirect pointer
  block, or via indirect). Violations: *leak* (marked, unreferenced), *dangling*
  (referenced, not marked), *double use* (referenced twice), *out of range*.
- **I3 Inodes:** inode bitmap bit set **iff** `type != 0`. Every allocated inode except
  root is referenced by exactly one directory entry, and is reachable from root
  (no orphans, no cycles, no directory with two parents).
- **I4 Directory entries:** points to an allocated inode; valid name; names unique
  within a directory; dir size multiple of 32.
- **I5 File length:** number of data blocks = ceil(size/BS); all pointers past that
  are 0; indirect block allocated iff size > 10 x BS; size <= max file size.
- **I6 Journal:** after recovery the journal is empty (`seq` advanced, no valid
  transaction with id `seq` in the log).

fsck output: one JSON object with `ok`, a list of violations (invariant id, object,
detail), and counts (inodes, blocks used, files, dirs).

## 6. Journaling, ordering and recovery

### 6.1 Transaction boundaries
One FS operation (create, mkdir, write, append, rename, unlink, rmdir) = exactly one
transaction. During an operation every modified block goes into an in-memory
transaction buffer (reads see buffered blocks). An operation that would need more
blocks than the journal holds is rejected with `-E2BIG` before anything is written
(a single write call is capped at 32 KiB; the workload generator respects this).

### 6.2 Commit protocol (numbered steps; every `flush` = `fsync` = ordering barrier)

**Mode `data` (full data journaling):**
1. Write descriptor + copies of all dirty blocks (metadata and data) to the log.
2. `flush`.
3. Write the commit block. `flush`. **← commit point: operation is durable.**
4. Checkpoint: write every block to its home location. `flush`.
5. Write journal superblock with `seq+1` (journal now empty). `flush`.

**Mode `metadata` (ordered, like ext3/ext4 `data=ordered`):**
0. Write file data blocks directly to their home locations. `flush`.
1–5. As above, but only metadata blocks go through the journal.

**Mode `none` (baseline):** write dirty blocks directly to home locations in
ascending block-number order (bitmaps first, then inodes, then data — an ordering
no one designed for crash safety), then `flush`. No recovery possible.

**Crash-test setup:** the parent runs `mkfs` without counting writes, then each child
mounts a copy of that image and counts writes from 1. Mounting a clean image writes
nothing, so write numbers are identical in the golden run and in every child.

**Ablation flag `--no-barrier`:** skips all flushes. Used for the I/O-ordering
baseline failure together with the write cache (6.3).

Because each transaction is checkpointed and the journal cleared before the next
one starts, the journal never holds more than one transaction, so no revoke records
are needed (simplification, stated in the report).

### 6.3 Device layer and fault injection
All disk I/O goes through `dev_write(block, buf)`, `dev_read`, `dev_flush`.
- Every `dev_write` gets a sequence number 1, 2, 3, ... (counter per process run).
- `--crash-after N`: when write N has completed, the device calls `_exit(CRASH_CODE)`.
  Write N+1 never happens.
- Optional `--cache` mode: writes go into a volatile list; `dev_flush` makes them
  durable. On crash, the device keeps a deterministic subset of not-yet-flushed
  writes (chosen by a hash of seed + write number) and drops the rest, so writes
  can reach disk out of order.
- Optional `--torn` mode: the write after the crash point is half-written (first
  512 bytes only). Used to attack our sector-atomicity assumption.
- Every event is appended to a trace file (JSON Lines): `{seq, ev, block, region,
  txn, op}` with `ev` in write/flush/txn_begin/commit/checkpoint/journal_clear/
  replay/crash.

### 6.4 Assumptions (stated and tested)
- A1: A 512-byte sector write is atomic; a 1024-byte block write may tear only at
  the sector boundary (tested with `--torn`).
- A2: After `flush` returns, all earlier writes are durable (tested by removing it,
  `--no-barrier`).
- A3: Only one operation runs at a time inside the journal (a global FS mutex).

### 6.5 Recovery (runs on every mount)
1. Validate the superblock (I1).
2. Read the journal superblock (`seq`). Read the descriptor at log start; if its
   magic and `txn_id == seq` match, read the n blocks and the commit block.
3. If the commit block is valid (magic, txn_id, n, CRC) → **replay**: write each
   block to its home location, `flush`.
4. In all cases write the journal superblock with `seq+1` if a transaction was
   found, `flush`.
Replay is idempotent, so a crash during recovery is safe; this is tested by
injecting crashes inside recovery too.

## 7. Consistency model and the oracle

The workload is a deterministic list of operations from a seed. A reference model
(in-memory tree, independent of the FS code) gives the expected state S_j after
operation j.

A golden (no-crash) run records, per operation j, its first write number `first_j`
and its commit-point write number `commit_j` (and the flush after it in cache mode).
For a crash after write N in operation j:
- **data mode:** the recovered state must equal S_{j-1} if N < commit_j, and S_j if
  N >= commit_j (in cache mode: either one inside the unflushed window).
  Strongest guarantee: every operation is atomic and durable at its commit point.
- **metadata mode:** names, types, sizes and tree must equal S_{j-1} or S_j exactly
  as above; file data of untouched files must match exactly; for the in-flight
  file each block must equal its old or its new content (never garbage, never
  another file's data, never stale freed blocks).
- **none mode:** expected to violate invariants; the checker reports which.

Comparison uses a canonical dump: sorted paths with type, size and CRC32 of content.

The crash tester reports, per crash point: N, op j, region of write N,
`fsck_ok`, `state_match` (S_{j-1} / S_j / neither), violations. A failing crash
point keeps its disk image and trace (capped at 20 images).

## 8. Concurrency
A global `pthread_mutex` serializes FS operations (assumption A3). A test runs 4
threads doing random operations in separate directories, then runs fsck and checks
that every completed operation is visible. Crash tests stay single-threaded.

## 9. Programs and repo layout

```
src/   crc32.c disk.c (device, fault injection, trace) journal.c fs.c (alloc,
       inodes, dirs, ops) fsck.c model.c workload.c
       jfs.c (CLI: mkfs ls cat write append mkdir mv rm rmdir fsck recover dump)
       crashtest.c (golden run + enumerate crash points) bench.c
tests/ unit and functional tests (small assert macro, no external framework)
scripts/ setup.sh (clean VM) run_all.sh experiments.sh plot.py (optional)
results/ raw CSV, JSONL traces, fsck JSON (generated)
docs/  report.md, defense-guide.md, this spec
```

`make` builds; `make test` runs functional + negative tests; `make crash` runs the
bounded crash matrix; `scripts/run_all.sh` does everything from a clean clone.

## 10. Tests

**Functional:** every operation, path resolution, directories with >32 entries
(multi-block), files across the direct→indirect boundary, rename across
directories, rename onto an existing name (rejected), delete non-empty dir
(rejected), name length 27 vs 28, disk full (`-ENOSPC`, no leak), inode table full,
max file size, write too large (`-E2BIG`), mkfs geometry bounds, corrupted
superblock (refuse mount).

**Crash matrix (bounded):** modes {none, metadata, data} x workloads {small fixed,
3 seeds of random 40-op} x every crash point N in 1..total_writes, plus crashes
inside recovery for a sample of points. Plus `--cache` and `--torn` variants.
Every run is bounded: max crash points per run (default 5000), per-child timeout
via `alarm()`.

**Negative tests meant to disprove our assumptions:**
- `--no-barrier --cache` in data mode: shows reordering breaks the journal
  (commit reaches disk before its blocks, or the journal is cleared before
  checkpoint blocks are durable).
- `--torn`: torn commit block (should be caught by CRC), torn journal superblock
  (attacks A1).
- Crash during recovery (attacks idempotency).
- Corrupt a journal data block after commit (CRC must reject the transaction).

**Controlled baseline failures:** (1) mode `none` → leaks, dangling blocks, orphan
inodes, shown with trace + fsck JSON; (2) data mode without barriers under cache
mode → see above.

## 11. Evaluation (repeated, with method stated)
- Per mode: device writes per op, bytes written per op (write amplification),
  flushes per op. Deterministic counts.
- Throughput (ops/s) with real `fsync` and with `fsync` disabled; 5 repetitions,
  mean and standard deviation; host, file system and WSL caveats recorded.
- Recovery time vs journal transaction size.
- Crash matrix summary: points tested, consistent, state-match, violations by mode.
All raw data goes to `results/*.csv`; `plot.py` draws charts from it.

## 12. Observability
Trace JSONL (6.3); counters (writes, flushes, bytes, txns, replays) printed by every
program; `jfs dump` prints superblock, bitmaps, inodes and directory entries;
fsck JSON; saved disk images of failing crash points.

## 13. Safety and isolation
- All disk images live under `./work/` (or a path given explicitly); programs
  refuse paths outside the project dir, block devices and `/dev/*`.
- `mkfs` refuses to overwrite an existing file without `--force`.
- Caps: disk size <= 64 MiB, crash points per run, per-child timeout, max 20 saved
  failure images; `make clean` / `scripts/clean.sh` deletes `work/` and generated
  results.

## 14. Deliverables
Source + Makefile, tests, scripts, raw results, `docs/report.md` (architecture,
invariants, experiments, limitations, course-outline mapping: user/kernel boundary,
resource management, failure invariant), `docs/defense-guide.md` (short study
notes per topic for each team member), README with exact commands.

## 15. Calls made by the builder (Claude), not by the user
- C11 + make + bash on Linux; Python only for optional charts.
- Block size 1 KiB, 2 MiB default disk, 128-block journal, 128 inodes, 10 direct +
  1 indirect pointers, 27-char names.
- One operation = one transaction, 32 KiB write cap, no revoke records.
- Global mutex for concurrency.
- Report in English Markdown.

## 16. Left to the builder
Internal function names, exact trace field names, CLI flag spelling, test harness
details, the random workload's operation mix.
