#include <errno.h>
#include "test.h"
#include "fs.h"

static struct fs F;
static const char *IMG;

static void fresh(uint32_t blocks, int mode) {
    IMG = tpath("fs.img");
    fs_mkfs(IMG, blocks, mode, 1);
    struct fault_cfg f; fault_default(&f);
    if (fs_mount(&F, IMG, &f, 1)) { fprintf(stderr, "mount failed\n"); exit(1); }
}
static void done(void) { fs_unmount(&F); unlink(IMG); }

static uint32_t free_blocks(void) {
    uint32_t n = 0;
    for (uint32_t b = F.sb.data_start; b < F.sb.total_blocks; b++) n += !bitmap_test(&F, F.sb.bbitmap_start, b);
    return n;
}

static void pattern(uint8_t *b, uint32_t n, int seed) { for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)(i * 7 + seed); }

static int count_cb(void *arg, const char *name, uint32_t ino, int type) {
    (void)name; (void)ino; (void)type; (*(int *)arg)++; return 0;
}

static void test_create_and_stat(void) {
    fresh(2048, JM_DATA);
    struct fs_stat st;
    CHECK_EQ(fs_create(&F, "/a"), 0);
    CHECK_EQ(fs_stat(&F, "/a", &st), 0);
    CHECK_EQ(st.type, T_FILE);
    CHECK_EQ(st.size, 0);
    CHECK_EQ(fs_create(&F, "/a"), -EEXIST);
    CHECK_EQ(fs_stat(&F, "/", &st), 0);
    CHECK_EQ(st.ino, ROOT_INO);
    CHECK_EQ(fs_stat(&F, "/zz", &st), -ENOENT);
    done();
}

static void test_mkdir_nested_and_readdir(void) {
    fresh(2048, JM_METADATA);
    CHECK_EQ(fs_mkdir(&F, "/d"), 0);
    CHECK_EQ(fs_mkdir(&F, "/d/e"), 0);
    CHECK_EQ(fs_create(&F, "/d/e/f"), 0);
    CHECK_EQ(fs_create(&F, "/d/g"), 0);
    int n = 0;
    CHECK_EQ(fs_readdir(&F, "/d", count_cb, &n), 0);
    CHECK_EQ(n, 2);
    CHECK_EQ(fs_create(&F, "/x/y"), -ENOENT);
    CHECK_EQ(fs_create(&F, "/d/g/h"), -ENOTDIR);
    CHECK_EQ(fs_readdir(&F, "/d/g", count_cb, &n), -ENOTDIR);
    done();
}

static void test_write_read_roundtrip_with_partial_overwrite(void) {
    fresh(2048, JM_DATA);
    uint8_t w[3000], r[3000];
    pattern(w, 3000, 1);
    fs_create(&F, "/f");
    CHECK_EQ(fs_write(&F, "/f", 0, w, 3000), 0);
    uint8_t patch[100]; memset(patch, 0xEE, 100);
    CHECK_EQ(fs_write(&F, "/f", 1000, patch, 100), 0);   /* crosses no new block */
    memcpy(w + 1000, patch, 100);
    CHECK_EQ(fs_read(&F, "/f", 0, r, 3000), 3000);
    CHECK(memcmp(w, r, 3000) == 0);
    CHECK_EQ(fs_read(&F, "/f", 2990, r, 100), 10);     /* short read at EOF */
    CHECK_EQ(fs_read(&F, "/f", 3000, r, 10), 0);
    CHECK_EQ(fs_read(&F, "/f", 3001, r, 10), -EINVAL);
    done();
}

static void test_append_extends_file(void) {
    fresh(2048, JM_METADATA);
    uint8_t a[700], r[1400];
    pattern(a, 700, 3);
    fs_create(&F, "/f");
    CHECK_EQ(fs_append(&F, "/f", a, 700), 0);
    CHECK_EQ(fs_append(&F, "/f", a, 700), 0);
    struct fs_stat st; fs_stat(&F, "/f", &st);
    CHECK_EQ(st.size, 1400);
    CHECK_EQ(st.nblocks, 2);
    CHECK_EQ(fs_read(&F, "/f", 0, r, 1400), 1400);
    CHECK(memcmp(r, a, 700) == 0 && memcmp(r + 700, a, 700) == 0);
    done();
}

static void test_file_crosses_into_indirect_block(void) {
    fresh(2048, JM_DATA);
    static uint8_t w[20000], r[20000];
    pattern(w, sizeof w, 5);
    fs_create(&F, "/big");
    CHECK_EQ(fs_append(&F, "/big", w, 9000), 0);
    CHECK_EQ(fs_append(&F, "/big", w + 9000, 11000), 0);
    CHECK_EQ(fs_read(&F, "/big", 0, r, 20000), 20000);
    CHECK(memcmp(w, r, 20000) == 0);
    struct fs_stat st; fs_stat(&F, "/big", &st);
    CHECK_EQ(st.nblocks, 20);
    done();
}

static void test_max_file_size_then_efbig(void) {
    fresh(2048, JM_METADATA);
    static uint8_t w[MAX_WRITE];
    pattern(w, MAX_WRITE, 9);
    fs_create(&F, "/m");
    uint32_t sz = 0;
    while (sz < MAX_FILE_SIZE) {
        uint32_t n = MAX_FILE_SIZE - sz < MAX_WRITE ? MAX_FILE_SIZE - sz : MAX_WRITE;
        CHECK_EQ(fs_append(&F, "/m", w, n), 0);
        sz += n;
    }
    CHECK_EQ(fs_append(&F, "/m", w, 1), -EFBIG);
    struct fs_stat st; fs_stat(&F, "/m", &st);
    CHECK_EQ(st.size, MAX_FILE_SIZE);
    done();
}

static void test_too_large_write_and_hole_are_rejected(void) {
    fresh(2048, JM_DATA);
    static uint8_t w[MAX_WRITE + 1];
    fs_create(&F, "/f");
    uint64_t before = F.d.nwrites;
    CHECK_EQ(fs_write(&F, "/f", 0, w, MAX_WRITE + 1), -E2BIG);
    CHECK_EQ(fs_write(&F, "/f", 1, w, 10), -EINVAL);      /* would leave a hole */
    CHECK_EQ(fs_write(&F, "/", 0, w, 10), -EISDIR);
    CHECK_EQ(fs_write(&F, "/f", 0, w, 0), 0);             /* empty write: no transaction */
    CHECK_EQ(F.d.nwrites, before);
    done();
}

static void test_rename_cases(void) {
    fresh(2048, JM_DATA);
    fs_mkdir(&F, "/a"); fs_mkdir(&F, "/b"); fs_create(&F, "/a/f"); fs_mkdir(&F, "/a/sub");
    uint8_t w[10] = "0123456789", r[10];
    fs_write(&F, "/a/f", 0, w, 10);
    CHECK_EQ(fs_rename(&F, "/a/f", "/a/g"), 0);                /* same directory */
    CHECK_EQ(fs_rename(&F, "/a/g", "/b/h"), 0);                /* across directories */
    CHECK_EQ(fs_read(&F, "/b/h", 0, r, 10), 10);
    CHECK(memcmp(w, r, 10) == 0);
    CHECK_EQ(fs_stat(&F, "/a/g", &(struct fs_stat){0}), -ENOENT);
    CHECK_EQ(fs_rename(&F, "/b/h", "/a/sub"), -EEXIST);         /* target exists */
    CHECK_EQ(fs_rename(&F, "/a", "/a/sub/x"), -EINVAL);         /* into own subtree */
    CHECK_EQ(fs_rename(&F, "/a", "/a"), -EEXIST);
    CHECK_EQ(fs_rename(&F, "/nope", "/x"), -ENOENT);
    CHECK_EQ(fs_rename(&F, "/", "/x"), -EINVAL);
    CHECK_EQ(fs_rename(&F, "/a", "/b/a2"), 0);                  /* move a directory */
    CHECK_EQ(fs_stat(&F, "/b/a2/sub", &(struct fs_stat){0}), 0);
    CHECK_EQ(fs_rename(&F, "/ab", "/abc"), -ENOENT);
    done();
}

static void test_rename_prefix_name_is_not_subtree(void) {
    fresh(2048, JM_DATA);
    fs_mkdir(&F, "/a");
    CHECK_EQ(fs_rename(&F, "/a", "/ab"), 0);   /* "/ab" starts with "/a" but is not inside it */
    done();
}

static void test_unlink_and_rmdir(void) {
    fresh(2048, JM_METADATA);
    static uint8_t w[15000];
    fs_mkdir(&F, "/d");
    uint32_t free0 = free_blocks();   /* after mkdir: the root dir keeps its block (dirs never shrink) */
    fs_create(&F, "/d/f");
    fs_append(&F, "/d/f", w, sizeof w);
    CHECK(free_blocks() < free0);
    CHECK_EQ(fs_rmdir(&F, "/d"), -ENOTEMPTY);
    CHECK_EQ(fs_unlink(&F, "/d"), -EISDIR);
    CHECK_EQ(fs_rmdir(&F, "/d/f"), -ENOTDIR);
    CHECK_EQ(fs_unlink(&F, "/d/f"), 0);
    CHECK_EQ(fs_unlink(&F, "/d/f"), -ENOENT);
    CHECK_EQ(fs_rmdir(&F, "/d"), 0);
    CHECK_EQ(fs_rmdir(&F, "/"), -EINVAL);
    CHECK_EQ(free_blocks(), free0);                 /* every block came back, no leak */
    done();
}

static void test_directory_spans_several_blocks(void) {
    fresh(2048, JM_DATA);
    char p[40];
    for (int i = 0; i < 70; i++) { snprintf(p, sizeof p, "/file_%02d", i); CHECK_EQ(fs_create(&F, p), 0); }
    int n = 0; fs_readdir(&F, "/", count_cb, &n);
    CHECK_EQ(n, 70);
    struct fs_stat st; fs_stat(&F, "/", &st);
    CHECK_EQ(st.nblocks, 3);
    fs_unlink(&F, "/file_05");
    CHECK_EQ(fs_create(&F, "/again"), 0);           /* reuses the empty slot */
    fs_stat(&F, "/", &st);
    CHECK_EQ(st.size, 70 * DIRENT_SIZE);
    done();
}

static void test_path_edge_cases_write_nothing(void) {
    fresh(2048, JM_DATA);
    fs_create(&F, "/f");
    uint64_t before = F.d.nwrites;
    CHECK_EQ(fs_create(&F, ""), -EINVAL);
    CHECK_EQ(fs_create(&F, "a"), -EINVAL);
    CHECK_EQ(fs_create(&F, "/"), -EINVAL);
    CHECK_EQ(fs_create(&F, "//a"), -EINVAL);
    CHECK_EQ(fs_create(&F, "/a/"), -EINVAL);
    CHECK_EQ(fs_mkdir(&F, "/."), -EINVAL);
    CHECK_EQ(fs_mkdir(&F, "/.."), -EINVAL);
    CHECK_EQ(fs_create(&F, "/f/x"), -ENOTDIR);
    CHECK_EQ(fs_create(&F, "/abcdefghijklmnopqrstuvwxyz12"), -ENAMETOOLONG);  /* 28 chars */
    CHECK_EQ(F.d.nwrites, before);
    CHECK_EQ(fs_create(&F, "/abcdefghijklmnopqrstuvwxyz1"), 0);               /* 27 chars */
    done();
}

static void test_disk_full_is_enospc_without_leak(void) {
    fresh(MIN_BLOCKS, JM_METADATA);
    static uint8_t w[MAX_WRITE];
    fs_create(&F, "/f1");
    int r = 0, i = 0;
    char name[16];
    for (i = 0; i < 20 && r == 0; i++) {           /* 117 data blocks: fills up quickly */
        snprintf(name, sizeof name, "/f%d", i / 8 + 1);
        if (i % 8 == 0) fs_create(&F, name);
        uint32_t fb = free_blocks();
        r = fs_append(&F, name, w, MAX_WRITE);
        if (r) CHECK_EQ(free_blocks(), fb);       /* failed op changed nothing */
    }
    CHECK_EQ(r, -ENOSPC);
    done();
}

static void test_inode_table_full(void) {
    fresh(2048, JM_DATA);
    char p[16]; int r = 0, n = 0;
    while ((r = fs_create(&F, (snprintf(p, sizeof p, "/i%d", n), p))) == 0) n++;
    CHECK_EQ(r, -ENOSPC);
    CHECK_EQ(n, NINODES - 2);                       /* inode 0 reserved, 1 is root */
    done();
}

static void test_data_survives_remount_in_each_mode(void) {
    for (int mode = JM_NONE; mode <= JM_DATA; mode++) {
        fresh(2048, mode);
        uint8_t w[5000], r[5000]; pattern(w, 5000, mode);
        fs_mkdir(&F, "/d"); fs_create(&F, "/d/f"); fs_append(&F, "/d/f", w, 5000);
        fs_unmount(&F);
        struct fault_cfg f; fault_default(&f);
        CHECK_EQ(fs_mount(&F, IMG, &f, 1), 0);
        CHECK_EQ(fs_read(&F, "/d/f", 0, r, 5000), 5000);
        CHECK(memcmp(w, r, 5000) == 0);
        done();
    }
}

int main(void) {
    RUN(test_create_and_stat);
    RUN(test_mkdir_nested_and_readdir);
    RUN(test_write_read_roundtrip_with_partial_overwrite);
    RUN(test_append_extends_file);
    RUN(test_file_crosses_into_indirect_block);
    RUN(test_max_file_size_then_efbig);
    RUN(test_too_large_write_and_hole_are_rejected);
    RUN(test_rename_cases);
    RUN(test_rename_prefix_name_is_not_subtree);
    RUN(test_unlink_and_rmdir);
    RUN(test_directory_spans_several_blocks);
    RUN(test_path_edge_cases_write_nothing);
    RUN(test_disk_full_is_enospc_without_leak);
    RUN(test_inode_table_full);
    RUN(test_data_survives_remount_in_each_mode);
    TEST_EXIT();
}
