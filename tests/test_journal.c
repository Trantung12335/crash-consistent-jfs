#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include "test.h"
#include "fs.h"

static struct fs F;   /* struct fs is large; keep it off the stack */

/* In a child: mount, put `nmeta` metadata blocks (value 0x5A) into one transaction, commit.
 * Crash injection per `crash_after`. Returns the child's exit code. */
static int torn_mode;
static int child_txn(const char *img, long crash_after, int nmeta, int ndata) {
    pid_t p = fork();
    if (p == 0) {
        struct fault_cfg f; fault_default(&f); f.crash_after = crash_after; f.torn = torn_mode;
        if (fs_mount(&F, img, &f, 1)) _exit(2);
        uint8_t b[BS];
        tx_begin(&F, "test");
        for (int i = 0; i < ndata; i++) { memset(b, 0xD0 + i, BS); tx_write(&F, F.sb.data_start + 50 + i, b, 1); }
        for (int i = 0; i < nmeta; i++) { memset(b, 0x5A, BS); tx_write(&F, F.sb.data_start + 5 + i, b, 0); }
        int r = tx_commit(&F);
        fs_unmount(&F);
        _exit(r == 0 ? 0 : 3);
    }
    int st; waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int block_byte(const char *img, uint32_t b) {
    struct disk d; struct fault_cfg f; fault_default(&f);
    disk_open(&d, img, &f);
    uint8_t buf[BS]; disk_read(&d, b, buf);
    disk_close(&d);
    return buf[0];
}

static void corrupt_byte(const char *img, long off) {
    int fd = open(img, O_RDWR); uint8_t c;
    if (pread(fd, &c, 1, off) == 1) { c ^= 0xFF; if (pwrite(fd, &c, 1, off) != 1) c = 0; }
    close(fd);
}

static void test_mkfs_geometry_bounds(void) {
    const char *p = tpath("j1.img");
    CHECK_EQ(fs_mkfs(p, MIN_BLOCKS, JM_DATA, 1), 0);
    CHECK_EQ(fs_mkfs(p, MIN_BLOCKS - 1, JM_DATA, 1), -EINVAL);
    CHECK_EQ(fs_mkfs(p, MAX_BLOCKS + 1, JM_DATA, 1), -EINVAL);
    CHECK_EQ(fs_mkfs(p, 2048, 7, 1), -EINVAL);
    CHECK_EQ(fs_mkfs(p, 2048, JM_DATA, 0), -EEXIST);   /* non-destructive default */
    CHECK_EQ(fs_mkfs(p, 20000, JM_METADATA, 1), 0);    /* 3 bitmap blocks */
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    CHECK_EQ(F.sb.bbitmap_blocks, 3);
    CHECK_EQ(F.sb.data_start, 1 + JOURNAL_BLOCKS + 1 + 3 + ITABLE_BLOCKS);
    CHECK_EQ(F.jmode, JM_METADATA);
    fs_unmount(&F);
    unlink(p);
}

static void test_mount_of_clean_image_writes_nothing(void) {
    const char *p = tpath("j2.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    CHECK_EQ(F.d.nwrites, 0);
    CHECK_EQ(F.recovered, JR_NONE);
    CHECK_EQ(F.seq, 1);
    fs_unmount(&F);
    unlink(p);
}

static void test_commit_write_number_data_mode(void) {
    const char *p = tpath("j3.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, p, &f, 1);
    uint8_t b[BS]; memset(b, 1, BS);
    tx_begin(&F, "t");
    tx_write(&F, F.sb.data_start, b, 0);
    CHECK_EQ(tx_commit(&F), 0);
    CHECK_EQ(F.last_commit_write, 3);   /* descriptor, copy, commit */
    CHECK_EQ(F.d.nwrites, 5);           /* + checkpoint + journal clear */
    CHECK_EQ(F.seq, 2);
    fs_unmount(&F);
    unlink(p);
}

static void test_commit_write_number_metadata_mode(void) {
    const char *p = tpath("j4.img");
    fs_mkfs(p, 2048, JM_METADATA, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, p, &f, 1);
    uint8_t b[BS]; memset(b, 1, BS);
    tx_begin(&F, "t");
    tx_write(&F, F.sb.data_start, b, 0);
    tx_write(&F, F.sb.data_start + 1, b, 1);
    CHECK_EQ(tx_commit(&F), 0);
    CHECK_EQ(F.last_commit_write, 4);   /* data home, descriptor, metadata copy, commit */
    CHECK_EQ(F.d.nwrites, 6);
    fs_unmount(&F);
    unlink(p);
}

static void test_committed_txn_is_replayed(void) {
    const char *p = tpath("j5.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    CHECK_EQ(child_txn(p, 3, 1, 0), CRASH_EXIT_CODE);  /* crash right after commit block */
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    uint32_t target = F.sb.data_start + 5;
    CHECK_EQ(F.recovered, JR_REPLAYED);
    CHECK_EQ(F.seq, 2);
    fs_unmount(&F);
    CHECK_EQ(block_byte(p, target), 0x5A);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);               /* journal is empty now */
    CHECK_EQ(F.recovered, JR_NONE);
    CHECK_EQ(F.d.nwrites, 0);
    fs_unmount(&F);
    unlink(p);
}

static void test_uncommitted_txn_is_discarded(void) {
    const char *p = tpath("j6.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    CHECK_EQ(child_txn(p, 2, 1, 0), CRASH_EXIT_CODE);  /* descriptor + copy, no commit */
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    uint32_t target = F.sb.data_start + 5;
    CHECK_EQ(F.recovered, JR_DISCARDED);
    fs_unmount(&F);
    CHECK_EQ(block_byte(p, target), 0);
    unlink(p);
}

static void test_commit_with_bad_crc_is_discarded(void) {
    const char *p = tpath("j7.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    CHECK_EQ(child_txn(p, 3, 1, 0), CRASH_EXIT_CODE);
    corrupt_byte(p, (long)(1 + 2) * BS + 100);         /* the logged copy (log block 1) */
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    uint32_t target = F.sb.data_start + 5;
    CHECK_EQ(F.recovered, JR_DISCARDED);
    fs_unmount(&F);
    CHECK_EQ(block_byte(p, target), 0);
    unlink(p);
}

static void test_crash_during_replay_then_replay_again(void) {
    const char *p = tpath("j8.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    CHECK_EQ(child_txn(p, 5, 3, 0), CRASH_EXIT_CODE);  /* desc + 3 copies + commit */
    for (long m = 0; m < 4; m++) {                     /* crash after m recovery writes */
        pid_t c = fork();
        if (c == 0) {
            struct fault_cfg g; fault_default(&g); g.crash_after = m;
            fs_mount(&F, p, &g, 1); fs_unmount(&F); _exit(0);
        }
        int st; waitpid(c, &st, 0);
        CHECK_EQ(WEXITSTATUS(st), CRASH_EXIT_CODE);
    }
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    uint32_t t = F.sb.data_start + 5;
    CHECK_EQ(F.recovered, JR_REPLAYED);
    fs_unmount(&F);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(block_byte(p, t + i), 0x5A);
    unlink(p);
}

static void test_corrupt_superblock_refuses_mount(void) {
    const char *p = tpath("j9.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    corrupt_byte(p, 8);
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), -EIO);
    unlink(p);
}

static void test_oversized_txn_is_rejected_before_any_write(void) {
    const char *p = tpath("j10.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, p, &f, 1);
    uint8_t b[BS]; memset(b, 1, BS);
    tx_begin(&F, "big");
    for (uint32_t i = 0; i <= TX_MAX_BLOCKS; i++) tx_write(&F, F.sb.data_start + i, b, 0);
    CHECK_EQ(tx_commit(&F), -E2BIG);
    CHECK_EQ(F.d.nwrites, 0);
    CHECK_EQ(F.tx.active, 0);
    fs_unmount(&F);
    unlink(p);
}

static void test_none_mode_writes_home_in_block_order(void) {
    const char *p = tpath("j11.img");
    fs_mkfs(p, 2048, JM_NONE, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, p, &f, 1);
    uint8_t b[BS]; memset(b, 7, BS);
    tx_begin(&F, "t");
    tx_write(&F, F.sb.data_start + 9, b, 1);
    tx_write(&F, F.sb.data_start + 2, b, 0);
    CHECK_EQ(tx_commit(&F), 0);
    CHECK_EQ(F.d.nwrites, 2);
    CHECK_EQ(F.last_commit_write, 2);
    fs_unmount(&F);
    unlink(p);
}

static void test_torn_commit_write_is_still_a_complete_commit(void) {
    /* The commit record (16 bytes) lies in the first sector, so a torn commit write (first
     * sector only) still commits. This is why assumption A1 (sector atomicity) is enough. */
    const char *p = tpath("j12.img");
    fs_mkfs(p, 2048, JM_DATA, 1);
    torn_mode = 1;
    CHECK_EQ(child_txn(p, 2, 1, 0), CRASH_EXIT_CODE);   /* write 3 (commit) is torn */
    torn_mode = 0;
    struct fault_cfg f; fault_default(&f);
    CHECK_EQ(fs_mount(&F, p, &f, 1), 0);
    CHECK_EQ(F.recovered, JR_REPLAYED);
    fs_unmount(&F);
    unlink(p);
}

int main(void) {
    RUN(test_mkfs_geometry_bounds);
    RUN(test_mount_of_clean_image_writes_nothing);
    RUN(test_commit_write_number_data_mode);
    RUN(test_commit_write_number_metadata_mode);
    RUN(test_committed_txn_is_replayed);
    RUN(test_uncommitted_txn_is_discarded);
    RUN(test_commit_with_bad_crc_is_discarded);
    RUN(test_crash_during_replay_then_replay_again);
    RUN(test_corrupt_superblock_refuses_mount);
    RUN(test_oversized_txn_is_rejected_before_any_write);
    RUN(test_none_mode_writes_home_in_block_order);
    RUN(test_torn_commit_write_is_still_a_complete_commit);
    TEST_EXIT();
}
