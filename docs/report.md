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

RESULTS_SUMMARY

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

RESULTS_TABLES

## 7. Discussion

DISCUSSION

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
