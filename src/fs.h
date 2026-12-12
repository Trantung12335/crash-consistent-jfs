/* JFS1: a small journaling file system inside one image file.
 * Layering: fs operations -> transaction (journal.c) -> disk (disk.c).
 */
#ifndef FS_H
#define FS_H
#include <pthread.h>
#include <stdint.h>
#include "disk.h"
#include "layout.h"

#define TX_BUF_BLOCKS 192u   /* in-memory transaction buffer (data blocks need not be journaled) */

struct txn {
    int active;
    uint32_t n;
    uint32_t blk[TX_BUF_BLOCKS];
    uint8_t is_data[TX_BUF_BLOCKS];
    uint8_t data[TX_BUF_BLOCKS][BS];
};

enum { JR_NONE = 0, JR_REPLAYED = 1, JR_DISCARDED = 2 };

struct fs {
    struct disk d;
    struct superblock sb;
    int jmode;               /* JM_NONE / JM_METADATA / JM_DATA, from the superblock */
    int barriers;            /* 0 = ablation: never flush (ordering not enforced) */
    uint32_t seq;            /* next transaction id (copy of journal superblock) */
    int recovered;           /* JR_* result of recovery at mount */
    long last_commit_write;  /* write number at which the last transaction became durable */
    uint64_t ntx, nreplay;
    struct txn tx;
    pthread_mutex_t mu;      /* one operation at a time (assumption A3) */
};

struct fs_stat { uint32_t ino; int type; uint32_t size; uint32_t nblocks; };

/* ---- lifecycle (fs_core.c) ---- */
int fs_mkfs(const char *path, uint32_t nblocks, int jmode, int force);
int fs_mount(struct fs *fs, const char *path, const struct fault_cfg *f, int barriers);
void fs_unmount(struct fs *fs);
int sb_valid(const struct superblock *sb, uint32_t disk_blocks);
uint32_t sb_crc(const struct superblock *sb);
const char *region_name(const struct superblock *sb, uint32_t b);

/* ---- transactions (journal.c) ---- */
void tx_begin(struct fs *fs, const char *opname);
int tx_read(struct fs *fs, uint32_t b, void *buf);
int tx_write(struct fs *fs, uint32_t b, const void *buf, int is_data);
int tx_commit(struct fs *fs);
void tx_abort(struct fs *fs);
int journal_recover(struct fs *fs);   /* JR_* or -errno */

/* ---- allocation and inodes (fs_core.c), only inside a transaction ---- */
int balloc(struct fs *fs, uint32_t *out);        /* zeroes nothing; caller writes the block */
int bfree(struct fs *fs, uint32_t b);
int ialloc(struct fs *fs, int type, uint32_t *ino);
int ifree(struct fs *fs, uint32_t ino);
int iget(struct fs *fs, uint32_t ino, struct dinode *out);
int iput(struct fs *fs, uint32_t ino, const struct dinode *in);
int bitmap_test(struct fs *fs, uint32_t start, uint32_t bit);

/* ---- operations (fs_ops.c). Return 0 or -errno; on error nothing is written. ---- */
int fs_create(struct fs *fs, const char *path);
int fs_mkdir(struct fs *fs, const char *path);
int fs_write(struct fs *fs, const char *path, uint32_t off, const void *buf, uint32_t len);
int fs_append(struct fs *fs, const char *path, const void *buf, uint32_t len);
int fs_read(struct fs *fs, const char *path, uint32_t off, void *buf, uint32_t len); /* bytes read */
int fs_rename(struct fs *fs, const char *from, const char *to);
int fs_unlink(struct fs *fs, const char *path);
int fs_rmdir(struct fs *fs, const char *path);
int fs_stat(struct fs *fs, const char *path, struct fs_stat *st);
typedef int (*readdir_cb)(void *arg, const char *name, uint32_t ino, int type);
int fs_readdir(struct fs *fs, const char *path, readdir_cb cb, void *arg);
/* Block number holding byte offset `off` of an inode (0 if none). Used by fsck-free tools. */
int fs_bmap(struct fs *fs, const struct dinode *ip, uint32_t idx, uint32_t *out);

#endif
