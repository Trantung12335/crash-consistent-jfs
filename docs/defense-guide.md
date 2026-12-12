# Oral-defense study guide

Each team member must be able to explain 3 things: the **user/kernel boundary**, the
**resource-management mechanism**, and the **failure (protection) invariant**. This guide gives
the short answer, where it is in the code, and the questions an examiner is likely to ask.
Read `docs/report.md` first; then run `scripts/baseline_demo.sh` once yourself.

---

## 1. The user/kernel boundary

**Short answer.** In a real system, a program calls `write()`; the call crosses into the
kernel, the file system (ext4) updates its in-memory caches, and later the block layer sends
blocks to the disk. Our project moves the file system *out* of the kernel, into a normal
program. The "disk" is a regular file. Our file system talks to it only through 3 calls in
`src/disk.c`: `disk_read`, `disk_write`, `disk_flush`. Those 3 functions use the real system
calls `pread`, `pwrite` and `fsync`, which do cross into the kernel.

| Real OS | This project |
|---|---|
| system call `write()` from a user program | `fs_write()` in `src/fs_ops.c` |
| kernel file system (ext4, jbd2 journal) | `src/fs_ops.c`, `src/journal.c` |
| block layer + disk driver | `src/disk.c` |
| disk write cache, `FLUSH`/FUA command | `--cache` mode, `disk_flush()` |
| power failure | `_exit(77)` before write N+1, unflushed cache entries dropped |

**Why `fsync`/flush matters.** A disk (and the OS page cache) may keep writes in a volatile
cache and write them in any order. `fsync` is the only way user space can say "everything
before this point must be durable before anything after it". Our journal uses a flush as an
**ordering barrier** between its steps. The `--no-barrier --cache` experiment removes the
barriers and the journal breaks (see report §6.4) — that proves why the barrier is needed.

**Likely questions**
- *Why not a kernel module or FUSE?* — A user-space simulator lets us kill the "system" at an
  exact write number, thousands of times, deterministically, without root and without risk to
  the host. FUSE would add a kernel boundary but no new crash behaviour to test.
- *What does a crash look like here?* — `disk_write` counts every block write. When the count
  would pass `crash_after`, it calls `_exit(77)`: no buffers are flushed, no cleanup code runs.
  With `--cache`, writes that were not flushed are lost or kept by a deterministic coin flip.
- *Is the page cache of the host a problem?* — For crash tests, no: the child process dies,
  the host OS does not; what reached `pwrite` is in the file. We model the disk cache
  ourselves with `--cache`. For timing, yes — that is why we report runs with real `fsync`.

## 2. Resource management (allocation and free space)

**Short answer.** Disk space is divided into fixed regions (report §2). Free space is tracked
by two **bitmaps**: one bit per inode, one bit per block. Allocation is **first fit**: scan
the bitmap from the start of the data region, take the first 0 bit, set it to 1
(`balloc`/`ialloc` in `src/fs_core.c`). Freeing clears the bit. Each file has 10 direct block
pointers and 1 indirect block of 256 pointers, so the largest file is 266 KiB.

Other limited resources and their caps:
- inode table: 128 inodes (126 usable) → `-ENOSPC`
- journal: 125 blocks per transaction → `-E2BIG` *before* anything is written
- one write call: 32 KiB → `-E2BIG`; file size 266 KiB → `-EFBIG`
- image size 64 MiB; crash points per run 5000; 20 s per child process; 20 saved failures

**Important detail.** Allocation changes the bitmap *inside the transaction*. If the
operation fails half-way (e.g. the disk is full after 10 of 32 blocks), `tx_abort` throws the
whole buffer away, so nothing leaks. Test: `test_disk_full_is_enospc_without_leak`,
`test_enospc_leaves_image_clean`.

**Likely questions**
- *Why first fit?* — Simple and deterministic: the same workload uses the same block numbers
  every run, which the crash tester needs. Fragmentation is not a goal here.
- *What happens to a freed block that is reused?* — Each transaction is checkpointed and the
  journal is emptied before the next one starts, so a freed block can never be overwritten by
  an old journal replay. That is why we need no "revoke" records (ext3 needs them).
- *Why do directories never shrink?* — Deleting an entry leaves an empty slot that the next
  create reuses. It keeps the invariant simple (size = number of slots × 32).

## 3. The failure invariant (what recovery guarantees)

**The write-ahead rule.** No block reaches its home location before a complete, checksummed
copy of the whole transaction is durable in the journal. In code (`tx_commit`, `src/journal.c`):

1. write descriptor + block copies to the journal → **flush**
2. write the commit block (CRC over descriptor + copies) → **flush** ← *commit point*
3. checkpoint: copy blocks home → **flush**
4. mark the journal empty (journal superblock `seq+1`) → **flush**

**Recovery** (on every mount): if the journal holds a transaction with the expected id and a
valid commit block, copy its blocks home (replay); otherwise discard it. Replay writes the
same bytes to the same places, so it is **idempotent**: a crash during recovery is fixed by
running recovery again (tested with `--recovery-crash`).

**Structural invariants (fsck, `src/fsck.c`)** — learn these by number:
- I1 superblock valid
- I2 a block is marked used **iff** exactly one inode references it (no leak, no dangling, no double use)
- I3 inode bitmap matches inode types; every inode except root has exactly one directory entry
- I4 directory entries point to allocated inodes and have valid, unique names
- I5 file size matches the allocated blocks
- I6 the journal is empty after recovery

**The consistency model (what the oracle checks).**
- *data mode:* every operation is atomic. Crash before its commit block → the state before
  the operation; after → the state after it. Exact, including file contents.
- *metadata mode:* names, sizes and tree are atomic the same way; file contents may mix old
  and new 512-byte sectors of the operation that was running (never garbage, never another
  file's data).
- *none:* no guarantee; it is our baseline failure.

**Likely questions**
- *Where exactly is the commit point?* — The moment write number `commit_write` (the commit
  block) completes. The golden run records this number for each operation; the oracle uses it.
- *What if the commit block itself is torn?* — The commit record is 16 bytes in the first
  512-byte sector. We assume a sector write is atomic (A1), so a torn commit write still
  writes the whole record. Test: `test_torn_commit_write_is_still_a_complete_commit`.
- *What if the journal copy is corrupted?* — The CRC in the commit block does not match, so the
  transaction is discarded (`test_commit_with_bad_crc_is_discarded`).
- *Why is fsck not enough?* — The baseline demo shows a crash where fsck says "ok" but the file
  contains zeros instead of data. Only the oracle (comparison with the model) catches it.
- *Why is metadata mode weaker?* — Data blocks are written home *before* the commit (ordered
  mode, like ext4 `data=ordered`). New blocks are invisible until the commit, but an in-place
  overwrite can be partly new after a crash. It costs fewer writes (report §7).

## 4. Running the demonstration

```bash
scripts/baseline_demo.sh
```
1. Mode `none`: crash after write 1 of an append. The trace shows only the bitmap write
   happened. fsck reports I2 leaks: blocks marked used that no file owns.
2. Mode `data`: same crash point. Write 1 was the journal descriptor; recovery discards the
   uncommitted transaction; fsck is clean; the file is unchanged.
3. Mode `none`, crash after write 2: fsck is clean, but the file reads as zeros — silent data
   loss.

## 5. Numbers to remember

Get them from `results/summary.md` after running the experiments (the report lists them too):
crash points tested, failures per mode, write amplification per mode, recovery time.
