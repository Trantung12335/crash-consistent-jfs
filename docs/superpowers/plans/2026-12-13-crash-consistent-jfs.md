# Crash-Consistent Journaling FS Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A user-space C file system inside one image file, with a write-ahead journal,
deterministic fork-based crash injection, an fsck + reference-model oracle, experiments
and a report.

**Architecture:** Layers: `disk` (block I/O, write counter, fault injection, trace) →
`journal` (transaction buffer, commit protocol, recovery) → `fs` (allocation, inodes,
directories, operations). Independent checkers: `fsck` (structural invariants on the raw
image) and `model` (in-memory reference FS). `workload` drives both; `crashtest` enumerates
crash points with `fork()`.

**Tech Stack:** C11, gcc, make, bash, pthreads, Linux (WSL Ubuntu 24.04 / clean Ubuntu VM).
Python 3 stdlib only for SVG charts.

**Spec:** `docs/superpowers/specs/2026-12-13-crash-consistent-jfs-design.md`

## Global Constraints
- Block size `BS = 1024`; default disk 2048 blocks; mkfs range 256..65536 blocks.
- Journal 128 blocks (1 jsb + 127 log); max blocks per transaction 125.
- 128 inodes x 64 B; 10 direct + 1 indirect (256 ptrs); max file 272384 B; names 1..27.
- Max single write 32768 B → `-E2BIG`.
- Errors are negative errno values: ENOENT EEXIST ENOTDIR EISDIR ENOTEMPTY ENOSPC E2BIG
  EFBIG ENAMETOOLONG EINVAL EIO.
- Crash exit code 77. Saved failure images capped at 20. Disk size cap 64 MiB.
- Programs refuse image paths in `/dev/` and paths that are not regular files/new files.
- All shell scripts LF line endings (`.gitattributes`).
- No dependencies beyond build-essential + python3.

## Review Focus
1. Path edge cases (`/`, trailing `/`, `//`, empty name, 28-char name) → clean errors, no writes.
2. Rename of a directory into its own subtree → `-EINVAL`, no change.
3. Disk or inode table full mid-operation → error, nothing written, fsck clean (no leak).
4. Write at offset > size (hole) → `-EINVAL` (no sparse files).
5. Crash during recovery → second recovery still gives the same state.
Each has a test in Task 3 (1–4) or Task 6 (5).

---

### Task 1: Scaffolding, CRC32, disk layer with fault injection

**Files:** Create `.gitattributes`, `.gitignore`, `Makefile`, `src/crc32.[ch]`,
`src/disk.[ch]`, `src/layout.h`, `tests/test.h`, `tests/test_disk.c`.

**Interfaces (produces):**
- `uint32_t crc32(const void *p, size_t n)`, `uint32_t crc32_update(uint32_t c, const void *p, size_t n)`.
- `layout.h`: `struct superblock`, `struct dinode` (64 B), `struct dirent_` (32 B),
  `struct jsb`, `struct jdesc`, `struct jcommit`, constants above, `enum {JM_NONE, JM_METADATA, JM_DATA}`.
- `struct fault_cfg { long crash_after; int cache; int torn; uint32_t seed; int real_fsync; FILE *trace; }`
  (`crash_after < 0` = off).
- `int disk_open(struct disk *d, const char *path, const struct fault_cfg *f)`,
  `int disk_read(struct disk*, uint32_t b, void*)`, `int disk_write(struct disk*, uint32_t b, const void*)`,
  `int disk_flush(struct disk*)`, `void disk_close(struct disk*)`,
  `void disk_event(struct disk*, const char *ev, long block)`, counters
  `nwrites, nflushes, nreads, bytes_written`, labels `cur_op`, `cur_txn`.
- Crash rule: write number k = nwrites+1; if `crash_after >= 0 && k > crash_after` → (torn: write
  first 512 B) → (cache: apply deterministic subset of pending writes, `hash(seed,k) & 1`) →
  trace `crash` → `_exit(77)`.

- [ ] Tests (`test_disk`): crc32("123456789") == 0xCBF43926; write/read round trip;
  counter increments; child with `crash_after=2` that writes 5 blocks exits 77 and the image
  has blocks 0,1 written and 2..4 zero; torn mode leaves block 2 with first 512 B new, rest old;
  cache mode: unflushed writes visible to reads, lost or kept deterministically after crash
  (same seed → same image).
- [ ] Implement, `make test` green, commit.

### Task 2: Journal + mkfs/mount/recovery

**Files:** `src/fs.h`, `src/fs_core.c` (mkfs, mount, alloc helpers), `src/journal.c`, `tests/test_journal.c`.

**Interfaces:**
- `struct fs { struct disk d; struct superblock sb; int jmode; int barriers; struct txn tx; pthread_mutex_t mu; long last_commit_write; ... }`
- `int fs_mkfs(const char *path, uint32_t nblocks, int jmode, int force)`
- `int fs_mount(struct fs*, const char *path, const struct fault_cfg*, int barriers)` (runs recovery; returns replayed flag via `fs->recovered`)
- `void fs_unmount(struct fs*)`
- `void tx_begin(struct fs*)`, `int tx_read(struct fs*, uint32_t b, void*)`,
  `int tx_write(struct fs*, uint32_t b, const void*, int is_data)`, `int tx_commit(struct fs*)`,
  `void tx_abort(struct fs*)`, `int journal_recover(struct fs*)` (returns 1 replayed, 0 none, <0 error).
- Commit protocol exactly as spec 6.2; `flush` skipped when `barriers == 0`.
  `last_commit_write` = write number of the commit block (none mode: last home write).

- [ ] Tests: mkfs geometry (256 and 65536 ok, 255 → -EINVAL); mount clean image writes 0 blocks;
  a committed transaction (crash right after commit write) is replayed on mount; an uncommitted
  one (crash before commit) is discarded; commit block with bad CRC is discarded;
  corrupted superblock → mount returns -EIO.
- [ ] Implement, tests green, commit.

### Task 3: File system operations

**Files:** `src/fs_ops.c`, `tests/test_fs.c`.

**Interfaces:** `fs_create, fs_mkdir, fs_unlink, fs_rmdir (struct fs*, const char*)`,
`fs_write(fs*, path, uint32_t off, const void*, uint32_t len)` (off <= size),
`fs_append(fs*, path, const void*, uint32_t len)`, `fs_read(fs*, path, off, void*, len)` → bytes,
`fs_rename(fs*, from, to)` (target must not exist), `fs_stat(fs*, path, struct fs_stat*)`,
`fs_readdir(fs*, path, int (*cb)(void*, const char*, uint32_t ino, int type), void*)`.
Every mutating op: lock mutex → `tx_begin` → work through `tx_read/tx_write` → `tx_commit`
or `tx_abort` on error (nothing written on error).

- [ ] Tests: each op happy path; >32 entries in one dir; file crossing 10 KiB boundary
  (indirect); max file size then one more byte → -EFBIG; 32769-byte write → -E2BIG;
  ENOSPC (fill disk) leaves fsck clean (after Task 4); inode table full → -ENOSPC;
  Review Focus 1–4.
- [ ] Implement, tests green, commit.

### Task 4: fsck and dump

**Files:** `src/fsck.[ch]`, `tests/test_fsck.c`.

**Interfaces:** `struct fsck_report { int ok; int nviol; struct { char inv[4]; char msg[120]; } v[64]; uint32_t files, dirs, used_blocks, free_blocks; }`;
`int fsck_image(const char *path, struct fsck_report*)` (raw read, no recovery);
`void fsck_print_json(FILE*, const struct fsck_report*)`; `void fs_dump(FILE*, const char *path)`.

- [ ] Tests: fresh and post-workload images are ok; corrupt by hand and expect the id:
  clear a used bit → I2 dangling; set a free bit → I2 leak; orphan inode → I3;
  duplicate name → I4; size/blocks mismatch → I5; bad superblock CRC → I1.
- [ ] Implement, tests green, commit.

### Task 5: Reference model, workloads, canonical state

**Files:** `src/model.[ch]`, `src/workload.[ch]`, `src/canon.[ch]`, `tests/test_model.c`.

**Interfaces:**
- `struct op { int kind; char a[128], b[128]; uint32_t off, len, dseed; }`, kinds
  `OP_CREATE OP_MKDIR OP_WRITE OP_APPEND OP_RENAME OP_UNLINK OP_RMDIR`.
- `void op_data(const struct op*, uint8_t *buf)` (deterministic bytes from dseed).
- `int workload_fixed(struct op *out, int max)`; `int workload_random(uint32_t seed, int nops, struct op *out)`.
- `struct model* model_new(void)`, `int model_apply(struct model*, const struct op*)`, `model_free`.
- `int fs_apply(struct fs*, const struct op*)`.
- `struct canon` (sorted entries: path, type, size, per-block CRCs);
  `int canon_fs(struct fs*, struct canon*)`, `void canon_model(struct model*, struct canon*)`,
  `int canon_eq(const struct canon*, const struct canon*)`,
  `int canon_eq_relaxed(const struct canon *got, const struct canon *old, const struct canon *new_)`
  (structure equals old or new; each block of each file equals old or new block).

- [ ] Tests: differential: for seeds 1..20 x 60 ops, `fs_apply` and `model_apply` return the same
  code for every op and final canons are equal; random workloads include failing ops.
- [ ] Implement, tests green, commit.

### Task 6: Crash tester

**Files:** `src/crashtest.c`.

CLI: `crashtest --mode none|metadata|data --workload fixed|rand:SEED:NOPS [--cache] [--torn]
[--no-barrier] [--recovery-crash] [--max-points N] [--csv FILE] [--save-dir DIR] [--seed S]`.
Golden run records per op `first_write`, `commit_write`, `last_write`; model gives S_0..S_n.
For each N in 0..total-1 (bounded): copy template, fork child (`crash_after=N`), wait (alarm 10 s),
mount (recovery) in parent, fsck, canon, classify `S_prev | S_new | neither`, expected per spec 7,
CSV row `mode,workload,flags,N,op,op_kind,region,fsck_ok,state,expected,pass,violations`.
`--recovery-crash`: for points inside a committed-not-cleared window, crash recovery at every
recovery write M, then recover again and check. Summary line + exit code 0 iff all pass
(none mode and no-barrier: exit 0, failures are the expected result, flagged `baseline`).

- [ ] Run fixed workload in all 3 modes; data and metadata: 0 failures; none: failures shown.
- [ ] Commit.

### Task 7: CLI, bench, concurrency test

**Files:** `src/jfs.c`, `src/bench.c`, `tests/test_concurrency.c`.
- `jfs mkfs IMG [--blocks N] [--mode M] [--force]`, `ls cat write append mkdir mv rm rmdir IMG PATH...`,
  `fsck IMG` (JSON, exit 1 if not ok), `dump IMG`, `recover IMG`. Safety checks per constraints.
- `bench --mode M --ops N --reps R [--fsync] --csv FILE`: writes/op, bytes/op, flushes/op, ops/s;
  `bench --recovery --reps R`: recovery time vs transaction size.
- Concurrency: 4 threads x 50 ops in own directories; final fsck ok and each thread's files present.
- [ ] Implement, tests green, commit.

### Task 8: Scripts, experiments, report

**Files:** `scripts/setup.sh`, `scripts/run_all.sh`, `scripts/experiments.sh`, `scripts/plot.py`,
`scripts/clean.sh`, `README.md`, `docs/report.md`, `docs/defense-guide.md`, `results/`.
- [ ] experiments.sh: crash matrix (3 modes x {fixed, rand:1:40, rand:2:40, rand:3:40}) +
  cache, torn, no-barrier, recovery-crash variants; bench 5 reps; all CSV to `results/`.
- [ ] Run everything, write report with real numbers, commit.
