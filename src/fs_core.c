/* mkfs, mount, superblock checks, bitmap and inode allocation. */
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include "crc32.h"
#include "fs.h"

uint32_t sb_crc(const struct superblock *sb) { return crc32(sb, offsetof(struct superblock, crc)); }

static void sb_layout(struct superblock *sb, uint32_t n, int jmode) {
    memset(sb, 0, sizeof *sb);
    sb->magic = FS_MAGIC;
    sb->version = FS_VERSION;
    sb->total_blocks = n;
    sb->journal_start = 1;
    sb->journal_blocks = JOURNAL_BLOCKS;
    sb->ibitmap_start = sb->journal_start + JOURNAL_BLOCKS;
    sb->bbitmap_start = sb->ibitmap_start + 1;
    sb->bbitmap_blocks = (n + BS * 8 - 1) / (BS * 8);
    sb->itable_start = sb->bbitmap_start + sb->bbitmap_blocks;
    sb->itable_blocks = ITABLE_BLOCKS;
    sb->data_start = sb->itable_start + ITABLE_BLOCKS;
    sb->ninodes = NINODES;
    sb->jmode = (uint32_t)jmode;
    sb->crc = sb_crc(sb);
}

int sb_valid(const struct superblock *sb, uint32_t disk_blocks) {
    if (sb->magic != FS_MAGIC || sb->version != FS_VERSION || sb->crc != sb_crc(sb)) return 0;
    if (sb->total_blocks != disk_blocks || sb->jmode > JM_DATA) return 0;
    struct superblock want;
    sb_layout(&want, sb->total_blocks, (int)sb->jmode);
    return memcmp(&want, sb, sizeof want) == 0;
}

const char *region_name(const struct superblock *sb, uint32_t b) {
    if (b == 0) return "super";
    if (b == sb->journal_start) return "jsb";
    if (b < sb->ibitmap_start) return "jlog";
    if (b < sb->bbitmap_start) return "ibitmap";
    if (b < sb->itable_start) return "bbitmap";
    if (b < sb->data_start) return "itable";
    return "data";
}

static const char *region_cb(const struct disk *d, uint32_t b) { return region_name(d->region_ctx, b); }

static void set_bit(uint8_t *blk, uint32_t i, int v) {
    if (v) blk[i / 8] |= (uint8_t)(1u << (i % 8)); else blk[i / 8] &= (uint8_t)~(1u << (i % 8));
}
static int get_bit(const uint8_t *blk, uint32_t i) { return (blk[i / 8] >> (i % 8)) & 1; }

int fs_mkfs(const char *path, uint32_t n, int jmode, int force) {
    if (n < MIN_BLOCKS || n > MAX_BLOCKS || jmode < JM_NONE || jmode > JM_DATA) return -EINVAL;
    int r = disk_create(path, n, force);
    if (r) return r;
    struct disk d; struct fault_cfg f; fault_default(&f);
    if ((r = disk_open(&d, path, &f))) return r;
    uint8_t b[BS];
    struct superblock sb;
    sb_layout(&sb, n, jmode);
    memset(b, 0, BS); memcpy(b, &sb, sizeof sb);
    r |= disk_write(&d, 0, b);
    struct jsb j = { JSB_MAGIC, 1, 0 };
    j.crc = crc32(&j, offsetof(struct jsb, crc));
    memset(b, 0, BS); memcpy(b, &j, sizeof j);
    r |= disk_write(&d, sb.journal_start, b);
    memset(b, 0, BS); set_bit(b, 0, 1); set_bit(b, ROOT_INO, 1);
    r |= disk_write(&d, sb.ibitmap_start, b);
    for (uint32_t k = 0; k < sb.bbitmap_blocks; k++) {
        memset(b, 0, BS);
        for (uint32_t i = 0; i < BS * 8; i++) {
            uint32_t blk = k * BS * 8 + i;
            if (blk < sb.data_start) set_bit(b, i, 1);
        }
        r |= disk_write(&d, sb.bbitmap_start + k, b);
    }
    memset(b, 0, BS);
    struct dinode root = { .type = T_DIR };
    memcpy(b + ROOT_INO * INODE_SIZE, &root, sizeof root);
    r |= disk_write(&d, sb.itable_start, b);
    memset(b, 0, BS);
    for (uint32_t k = 1; k < ITABLE_BLOCKS; k++) r |= disk_write(&d, sb.itable_start + k, b);
    r |= disk_flush(&d);
    disk_close(&d);
    return r ? -EIO : 0;
}

int fs_mount(struct fs *fs, const char *path, const struct fault_cfg *f, int barriers) {
    memset(fs, 0, sizeof *fs);
    int r = disk_open(&fs->d, path, f);
    if (r) return r;
    uint8_t b[BS];
    if (disk_read(&fs->d, 0, b)) { disk_close(&fs->d); return -EIO; }
    memcpy(&fs->sb, b, sizeof fs->sb);
    if (!sb_valid(&fs->sb, fs->d.nblocks)) { disk_close(&fs->d); return -EIO; }
    fs->jmode = (int)fs->sb.jmode;
    fs->barriers = barriers;
    fs->d.region = region_cb;
    fs->d.region_ctx = &fs->sb;
    pthread_mutex_init(&fs->mu, NULL);
    fs->d.cur_op = "mount";
    r = journal_recover(fs);
    fs->d.cur_op = "-";
    if (r < 0) { disk_close(&fs->d); return r; }
    fs->recovered = r;
    return 0;
}

void fs_unmount(struct fs *fs) {
    disk_close(&fs->d);
    pthread_mutex_destroy(&fs->mu);
}

/* ---- bitmaps ---- */

int bitmap_test(struct fs *fs, uint32_t start, uint32_t bit) {
    uint8_t b[BS];
    if (tx_read(fs, start + bit / (BS * 8), b)) return -EIO;
    return get_bit(b, bit % (BS * 8));
}

static int bitmap_set(struct fs *fs, uint32_t start, uint32_t bit, int v) {
    uint8_t b[BS];
    uint32_t blk = start + bit / (BS * 8);
    int r = tx_read(fs, blk, b);
    if (r) return r;
    set_bit(b, bit % (BS * 8), v);
    return tx_write(fs, blk, b, 0);
}

/* First-fit search; deterministic so crash runs replay the exact same block numbers. */
static int bitmap_find_free(struct fs *fs, uint32_t start, uint32_t from, uint32_t to, uint32_t *out) {
    uint8_t b[BS];
    uint32_t cur = UINT32_MAX;
    for (uint32_t i = from; i < to; i++) {
        uint32_t blk = start + i / (BS * 8);
        if (blk != cur) { if (tx_read(fs, blk, b)) return -EIO; cur = blk; }
        if (!get_bit(b, i % (BS * 8))) { *out = i; return 0; }
    }
    return -ENOSPC;
}

int balloc(struct fs *fs, uint32_t *out) {
    int r = bitmap_find_free(fs, fs->sb.bbitmap_start, fs->sb.data_start, fs->sb.total_blocks, out);
    return r ? r : bitmap_set(fs, fs->sb.bbitmap_start, *out, 1);
}

int bfree(struct fs *fs, uint32_t b) {
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks) return -EIO;
    return bitmap_set(fs, fs->sb.bbitmap_start, b, 0);
}

/* ---- inodes ---- */

int iget(struct fs *fs, uint32_t ino, struct dinode *out) {
    if (ino == 0 || ino >= NINODES) return -EIO;
    uint8_t b[BS];
    int r = tx_read(fs, fs->sb.itable_start + ino / INODES_PER_BLOCK, b);
    if (r) return r;
    memcpy(out, b + (ino % INODES_PER_BLOCK) * INODE_SIZE, INODE_SIZE);
    return 0;
}

int iput(struct fs *fs, uint32_t ino, const struct dinode *in) {
    if (ino == 0 || ino >= NINODES) return -EIO;
    uint8_t b[BS];
    uint32_t blk = fs->sb.itable_start + ino / INODES_PER_BLOCK;
    int r = tx_read(fs, blk, b);
    if (r) return r;
    memcpy(b + (ino % INODES_PER_BLOCK) * INODE_SIZE, in, INODE_SIZE);
    return tx_write(fs, blk, b, 0);
}

int ialloc(struct fs *fs, int type, uint32_t *ino) {
    int r = bitmap_find_free(fs, fs->sb.ibitmap_start, 1, NINODES, ino);
    if (r) return r;
    if ((r = bitmap_set(fs, fs->sb.ibitmap_start, *ino, 1))) return r;
    struct dinode di;
    memset(&di, 0, sizeof di);
    di.type = (uint32_t)type;
    return iput(fs, *ino, &di);
}

int ifree(struct fs *fs, uint32_t ino) {
    if (ino <= ROOT_INO || ino >= NINODES) return -EIO;
    struct dinode di;
    memset(&di, 0, sizeof di);
    int r = iput(fs, ino, &di);
    return r ? r : bitmap_set(fs, fs->sb.ibitmap_start, ino, 0);
}
