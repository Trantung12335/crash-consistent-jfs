#include <errno.h>
#include <sys/wait.h>
#include "test.h"
#include "crc32.h"
#include "disk.h"

static void fill(uint8_t *b, int v) { memset(b, v, BS); }

/* Run `nwrites` writes (block i gets byte value i+1) in a child with the given fault config.
 * Returns the child's exit code. */
static int child_writes(const char *path, struct fault_cfg f, int nwrites, int flush_after) {
    pid_t p = fork();
    if (p == 0) {
        struct disk d; uint8_t b[BS];
        if (disk_open(&d, path, &f)) _exit(2);
        for (int i = 0; i < nwrites; i++) {
            fill(b, i + 1);
            disk_write(&d, (uint32_t)i, b);
            if (flush_after == i + 1) disk_flush(&d);
        }
        disk_close(&d);
        _exit(0);
    }
    int st; waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int block_is(struct disk *d, uint32_t b, int v, uint32_t from, uint32_t to) {
    uint8_t buf[BS]; disk_read(d, b, buf);
    for (uint32_t i = from; i < to; i++) if (buf[i] != (uint8_t)v) return 0;
    return 1;
}

static void test_crc32_known_vector(void) {
    CHECK_EQ(crc32("123456789", 9), 0xCBF43926u);
    uint32_t c = crc32_update(0, "1234", 4);
    CHECK_EQ(crc32_update(c, "56789", 5), 0xCBF43926u);
}

static void test_create_refuses_existing_without_force(void) {
    const char *p = tpath("d1.img");
    CHECK_EQ(disk_create(p, 256, 0), 0);
    CHECK_EQ(disk_create(p, 256, 0), -EEXIST);
    CHECK_EQ(disk_create(p, 256, 1), 0);
    CHECK_EQ(disk_create(p, MAX_BLOCKS + 1, 1), -EINVAL);
    unlink(p);
}

static void test_path_refuses_devices(void) {
    CHECK_EQ(disk_path_ok("/dev/sda"), -EPERM);
    CHECK_EQ(disk_path_ok("/dev/null"), -EPERM);
    CHECK_EQ(disk_path_ok("build"), -EPERM);         /* a directory */
    CHECK_EQ(disk_path_ok(tpath("new.img")), 0);
}

static void test_roundtrip_and_counters(void) {
    const char *p = tpath("d2.img");
    struct fault_cfg f; fault_default(&f);
    struct disk d; uint8_t b[BS];
    CHECK_EQ(disk_create(p, 256, 1), 0);
    CHECK_EQ(disk_open(&d, p, &f), 0);
    CHECK_EQ(d.nblocks, 256);
    fill(b, 0xAB);
    CHECK_EQ(disk_write(&d, 7, b), 0);
    CHECK_EQ(disk_write(&d, 256, b), -EINVAL);       /* out of range: rejected, not counted */
    CHECK_EQ(disk_flush(&d), 0);
    CHECK_EQ(d.nwrites, 1);
    CHECK_EQ(d.nflushes, 1);
    CHECK_EQ(d.bytes_written, BS);
    CHECK(block_is(&d, 7, 0xAB, 0, BS));
    disk_close(&d);
    unlink(p);
}

static void test_crash_after_n_writes(void) {
    const char *p = tpath("d3.img");
    struct fault_cfg f; fault_default(&f); f.crash_after = 2;
    disk_create(p, 256, 1);
    CHECK_EQ(child_writes(p, f, 5, 0), CRASH_EXIT_CODE);
    struct disk d; fault_default(&f); disk_open(&d, p, &f);
    CHECK(block_is(&d, 0, 1, 0, BS));
    CHECK(block_is(&d, 1, 2, 0, BS));
    for (uint32_t i = 2; i < 5; i++) CHECK(block_is(&d, i, 0, 0, BS));
    disk_close(&d);
    /* crash point beyond the last write: no crash */
    fault_default(&f); f.crash_after = 5;
    CHECK_EQ(child_writes(p, f, 5, 0), 0);
    unlink(p);
}

static void test_torn_write_keeps_only_first_sector(void) {
    const char *p = tpath("d4.img");
    struct fault_cfg f; fault_default(&f); f.crash_after = 2; f.torn = 1;
    disk_create(p, 256, 1);
    CHECK_EQ(child_writes(p, f, 5, 0), CRASH_EXIT_CODE);
    struct disk d; fault_default(&f); disk_open(&d, p, &f);
    CHECK(block_is(&d, 2, 3, 0, SECTOR));            /* new first half */
    CHECK(block_is(&d, 2, 0, SECTOR, BS));           /* old second half */
    CHECK(block_is(&d, 3, 0, 0, BS));
    disk_close(&d);
    unlink(p);
}

static void test_cache_mode_reads_see_unflushed_writes(void) {
    const char *p = tpath("d5.img");
    struct fault_cfg f; fault_default(&f); f.cache = 1;
    struct disk d; uint8_t b[BS];
    disk_create(p, 256, 1);
    disk_open(&d, p, &f);
    fill(b, 9); disk_write(&d, 3, b);
    CHECK(block_is(&d, 3, 9, 0, BS));
    CHECK_EQ(d.npend, 1);
    disk_flush(&d);
    CHECK_EQ(d.npend, 0);
    disk_close(&d);
    unlink(p);
}

static void test_cache_crash_is_deterministic_and_respects_flush(void) {
    const char *p1 = tpath("d6.img"), *p2 = tpath("d7.img");
    struct fault_cfg f; fault_default(&f); f.cache = 1; f.seed = 42; f.crash_after = 12;
    disk_create(p1, 256, 1); disk_create(p2, 256, 1);
    CHECK_EQ(child_writes(p1, f, 16, 4), CRASH_EXIT_CODE);  /* flush after write 4 */
    CHECK_EQ(child_writes(p2, f, 16, 4), CRASH_EXIT_CODE);
    struct disk a, b; struct fault_cfg g; fault_default(&g);
    disk_open(&a, p1, &g); disk_open(&b, p2, &g);
    int same = 1, kept = 0, lost = 0;
    for (uint32_t i = 0; i < 16; i++) {
        uint8_t x[BS], y[BS];
        disk_read(&a, i, x); disk_read(&b, i, y);
        if (memcmp(x, y, BS)) same = 0;
        if (i >= 4 && i < 12) { if (x[0]) kept++; else lost++; }
    }
    CHECK(same);
    for (uint32_t i = 0; i < 4; i++) CHECK(block_is(&a, i, (int)i + 1, 0, BS));  /* flushed: durable */
    for (uint32_t i = 12; i < 16; i++) CHECK(block_is(&a, i, 0, 0, BS));       /* never issued */
    CHECK(kept > 0);
    CHECK(lost > 0);                                  /* reordering really happens */
    disk_close(&a); disk_close(&b);
    unlink(p1); unlink(p2);
}

static void test_write_log_records_block_of_each_write(void) {
    const char *p = tpath("d8.img");
    struct fault_cfg f; fault_default(&f);
    struct disk d; uint8_t b[BS]; fill(b, 1);
    disk_create(p, 256, 1);
    disk_open(&d, p, &f);
    d.log_writes = 1;
    disk_write(&d, 9, b); disk_write(&d, 3, b); disk_write(&d, 9, b);
    CHECK_EQ(d.wlog_n, 3);
    CHECK_EQ(d.wlog[0], 9); CHECK_EQ(d.wlog[1], 3); CHECK_EQ(d.wlog[2], 9);
    disk_close(&d);
    CHECK(d.wlog == NULL);
    unlink(p);
}

int main(void) {
    RUN(test_crc32_known_vector);
    RUN(test_create_refuses_existing_without_force);
    RUN(test_path_refuses_devices);
    RUN(test_roundtrip_and_counters);
    RUN(test_crash_after_n_writes);
    RUN(test_torn_write_keeps_only_first_sector);
    RUN(test_cache_mode_reads_see_unflushed_writes);
    RUN(test_cache_crash_is_deterministic_and_respects_flush);
    RUN(test_write_log_records_block_of_each_write);
    TEST_EXIT();
}
