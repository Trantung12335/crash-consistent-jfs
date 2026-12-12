#include <errno.h>
#include <sys/wait.h>
#include "test.h"
#include "fs.h"
#include "fsck.h"

static struct fs F;
static struct fsck_report R;
static const char *IMG;

static void build(int mode) {
    IMG = tpath("k.img");
    fs_mkfs(IMG, 2048, mode, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, IMG, &f, 1);
    static uint8_t w[15000];
    memset(w, 0x33, sizeof w);
    fs_mkdir(&F, "/d"); fs_create(&F, "/d/a"); fs_create(&F, "/b");
    fs_append(&F, "/d/a", w, sizeof w);          /* uses the indirect block */
    fs_append(&F, "/b", w, 2500);
    fs_create(&F, "/tmp"); fs_unlink(&F, "/tmp");
    fs_rename(&F, "/b", "/d/b2");
}
static uint32_t ino_of(const char *p) { struct fs_stat st; fs_stat(&F, p, &st); return st.ino; }
static void close_fs(void) { fs_unmount(&F); }

/* raw patch helpers (bypass the file system) */
static void raw_rw(uint32_t blk, void (*patch)(uint8_t *, void *), void *arg) {
    struct disk d; struct fault_cfg f; fault_default(&f);
    disk_open(&d, IMG, &f);
    uint8_t b[BS]; disk_read(&d, blk, b); patch(b, arg); disk_write(&d, blk, b);
    disk_close(&d);
}
static void flip_bit(uint8_t *b, void *arg) { uint32_t i = *(uint32_t *)arg % (BS * 8); b[i / 8] ^= (uint8_t)(1u << (i % 8)); }
static void flip_byte(uint8_t *b, void *arg) { b[*(uint32_t *)arg] ^= 0xFF; }

static int has(const char *inv) {
    for (int i = 0; i < R.nviol && i < FSCK_MAXV; i++) if (!strcmp(R.v[i].inv, inv)) return 1;
    return 0;
}

static void test_fresh_image_is_clean(void) {
    IMG = tpath("k0.img");
    fs_mkfs(IMG, 2048, JM_DATA, 1);
    CHECK_EQ(fsck_image(IMG, &R), 0);
    CHECK(R.ok);
    CHECK_EQ(R.dirs, 1);
    CHECK_EQ(R.files, 0);
    unlink(IMG);
}

static void test_image_after_workload_is_clean(void) {
    for (int m = JM_NONE; m <= JM_DATA; m++) {
        build(m); close_fs();
        CHECK_EQ(fsck_image(IMG, &R), 0);
        CHECK(R.ok);
        CHECK_EQ(R.files, 2);
        CHECK_EQ(R.dirs, 2);
        CHECK_EQ(R.used_blocks, 15 + 1 + 3 + 1 + 1);   /* a: 15 + indirect, b2: 3, root + /d dir blocks */
        unlink(IMG);
    }
}

static void test_enospc_leaves_image_clean(void) {
    IMG = tpath("k1.img");
    fs_mkfs(IMG, MIN_BLOCKS, JM_METADATA, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, IMG, &f, 1);
    static uint8_t w[MAX_WRITE];
    fs_create(&F, "/f");
    int r = 0;
    for (int i = 0; i < 10 && !r; i++) r = fs_append(&F, "/f", w, MAX_WRITE);
    CHECK_EQ(r, -ENOSPC);
    close_fs();
    fsck_image(IMG, &R);
    CHECK(R.ok);
    unlink(IMG);
}

static void test_cleared_used_bit_is_dangling(void) {
    build(JM_DATA);
    uint32_t bit = F.sb.data_start + 3, blk = F.sb.bbitmap_start;
    close_fs();
    raw_rw(blk, flip_bit, &bit);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I2"));
    unlink(IMG);
}

static void test_set_free_bit_is_leak(void) {
    build(JM_DATA);
    uint32_t bit = F.sb.total_blocks - 1, blk = F.sb.bbitmap_start;
    close_fs();
    raw_rw(blk, flip_bit, &bit);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I2"));
    CHECK(strstr(R.v[0].msg, "leak") != NULL);
    unlink(IMG);
}

static void test_orphan_inode_is_reported(void) {
    build(JM_DATA);
    uint32_t a = ino_of("/d/a");
    uint32_t dblk = F.sb.data_start + 1;            /* /d's directory block (2nd allocation) */
    struct fs_stat st; fs_stat(&F, "/d", &st);
    close_fs();
    /* zero the first entry of /d (that is "a") -> inode a is still allocated but unreachable */
    struct disk d; struct fault_cfg f; fault_default(&f); disk_open(&d, IMG, &f);
    uint8_t b[BS]; disk_read(&d, dblk, b);
    struct dirent_ *e = (struct dirent_ *)b;
    CHECK_EQ(e->ino, a);
    memset(e, 0, sizeof *e); disk_write(&d, dblk, b); disk_close(&d);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I3"));
    unlink(IMG);
}

static void test_duplicate_name_is_reported(void) {
    build(JM_DATA);
    uint32_t dblk = F.sb.data_start + 1;
    close_fs();
    struct disk d; struct fault_cfg f; fault_default(&f); disk_open(&d, IMG, &f);
    uint8_t b[BS]; disk_read(&d, dblk, b);
    struct dirent_ *e = (struct dirent_ *)b;
    strcpy(e[1].name, e[0].name);                   /* "b2" renamed to "a" */
    disk_write(&d, dblk, b); disk_close(&d);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I4"));
    unlink(IMG);
}

static void test_size_mismatch_is_reported(void) {
    build(JM_DATA);
    uint32_t ino = ino_of("/d/b2");
    uint32_t blk = F.sb.itable_start + ino / INODES_PER_BLOCK, off = (ino % INODES_PER_BLOCK) * INODE_SIZE + 5;
    close_fs();
    raw_rw(blk, flip_byte, &off);                   /* size grows, blocks do not */
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I5"));
    unlink(IMG);
}

static void test_bad_superblock_is_reported(void) {
    build(JM_DATA); close_fs();
    uint32_t off = 12;
    raw_rw(0, flip_byte, &off);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I1"));
    unlink(IMG);
}

static void test_unrecovered_journal_is_reported_then_clean(void) {
    build(JM_DATA); close_fs();
    pid_t p = fork();
    if (p == 0) {   /* crash right after the commit block of "create /new" */
        struct fault_cfg f; fault_default(&f); f.crash_after = 5;   /* desc + 3 copies + commit */
        fs_mount(&F, IMG, &f, 1); fs_create(&F, "/new"); _exit(0);
    }
    int st; waitpid(p, &st, 0);
    CHECK_EQ(WEXITSTATUS(st), CRASH_EXIT_CODE);
    fsck_image(IMG, &R);
    CHECK(!R.ok);
    CHECK(has("I6"));
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, IMG, &f, 1);
    CHECK_EQ(F.recovered, JR_REPLAYED);
    CHECK_EQ(fs_stat(&F, "/new", &(struct fs_stat){0}), 0);
    close_fs();
    fsck_image(IMG, &R);
    CHECK(R.ok);
    unlink(IMG);
}

static void test_json_report_lists_violations(void) {
    build(JM_DATA); close_fs();
    uint32_t off = 12;
    raw_rw(0, flip_byte, &off);
    fsck_image(IMG, &R);
    char buf[4096] = {0};
    FILE *m = fmemopen(buf, sizeof buf - 1, "w");
    fsck_print_json(m, &R);
    fclose(m);
    CHECK(strstr(buf, "\"ok\":false") != NULL);
    CHECK(strstr(buf, "\"inv\":\"I1\"") != NULL);
    unlink(IMG);
}

int main(void) {
    RUN(test_fresh_image_is_clean);
    RUN(test_image_after_workload_is_clean);
    RUN(test_enospc_leaves_image_clean);
    RUN(test_cleared_used_bit_is_dangling);
    RUN(test_set_free_bit_is_leak);
    RUN(test_orphan_inode_is_reported);
    RUN(test_duplicate_name_is_reported);
    RUN(test_size_mismatch_is_reported);
    RUN(test_bad_superblock_is_reported);
    RUN(test_unrecovered_journal_is_reported_then_clean);
    RUN(test_json_report_lists_violations);
    TEST_EXIT();
}
