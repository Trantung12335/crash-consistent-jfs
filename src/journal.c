/* Write-ahead journal: transaction buffer, commit protocol, recovery.
 *
 * Transaction boundary: one file-system operation = one transaction.
 * Commit protocol ("barrier" = disk_flush, skipped when fs->barriers == 0):
 *   [metadata mode only] 0. write file data blocks home; barrier
 *   1. write descriptor + copies of journaled blocks to the log; barrier
 *   2. write commit block (CRC over descriptor + copies); barrier   <- durability point
 *   3. checkpoint: write journaled blocks home; barrier
 *   4. write journal superblock with seq+1 (journal empty); barrier
 * Journal mode none: write every dirty block home in ascending block order; barrier.
 */
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "crc32.h"
#include "fs.h"

static void barrier(struct fs *fs) { if (fs->barriers) disk_flush(&fs->d); }

static uint32_t log0(const struct fs *fs) { return fs->sb.journal_start + 1; }

static int write_jsb(struct fs *fs, uint32_t seq) {
    uint8_t b[BS];
    struct jsb j = { JSB_MAGIC, seq, 0 };
    j.crc = crc32(&j, offsetof(struct jsb, crc));
    memset(b, 0, BS);
    memcpy(b, &j, sizeof j);
    return disk_write(&fs->d, fs->sb.journal_start, b);
}

void tx_begin(struct fs *fs, const char *opname) {
    fs->tx.active = 1;
    fs->tx.n = 0;
    fs->d.cur_op = opname;
    fs->d.cur_txn = fs->seq;
    disk_event(&fs->d, "txn_begin", -1);
}

static int tx_find(const struct fs *fs, uint32_t b) {
    for (uint32_t i = 0; i < fs->tx.n; i++) if (fs->tx.blk[i] == b) return (int)i;
    return -1;
}

int tx_read(struct fs *fs, uint32_t b, void *buf) {
    int i = fs->tx.active ? tx_find(fs, b) : -1;
    if (i >= 0) { memcpy(buf, fs->tx.data[i], BS); return 0; }
    return disk_read(&fs->d, b, buf);
}

int tx_write(struct fs *fs, uint32_t b, const void *buf, int is_data) {
    if (!fs->tx.active) return -EINVAL;
    if (b < fs->sb.ibitmap_start || b >= fs->sb.total_blocks) return -EIO;  /* never journal the journal */
    int i = tx_find(fs, b);
    if (i < 0) {
        if (fs->tx.n == TX_BUF_BLOCKS) return -E2BIG;
        i = (int)fs->tx.n++;
        fs->tx.blk[i] = b;
    }
    fs->tx.is_data[i] = (uint8_t)is_data;
    memcpy(fs->tx.data[i], buf, BS);
    return 0;
}

void tx_abort(struct fs *fs) {
    disk_event(&fs->d, "txn_abort", -1);
    fs->tx.active = 0;
    fs->tx.n = 0;
    fs->d.cur_op = "-";
}

static const struct fs *sort_fs;
static int cmp_idx(const void *a, const void *b) {
    uint32_t x = sort_fs->tx.blk[*(const uint32_t *)a], y = sort_fs->tx.blk[*(const uint32_t *)b];
    return (x > y) - (x < y);
}

int tx_commit(struct fs *fs) {
    struct txn *t = &fs->tx;
    uint32_t order[TX_BUF_BLOCKS], jl[TX_BUF_BLOCKS], nj = 0;
    for (uint32_t i = 0; i < t->n; i++) order[i] = i;
    sort_fs = fs;                              /* callers hold fs->mu, so this is safe */
    qsort(order, t->n, sizeof order[0], cmp_idx);
    for (uint32_t k = 0; k < t->n; k++)
        if (fs->jmode == JM_DATA || (fs->jmode == JM_METADATA && !t->is_data[order[k]])) jl[nj++] = order[k];
    if (nj > TX_MAX_BLOCKS) { tx_abort(fs); return -E2BIG; }
    if (t->n == 0) { tx_abort(fs); return 0; }

    int r = 0;
    if (fs->jmode == JM_NONE) {
        for (uint32_t k = 0; k < t->n && !r; k++) r = disk_write(&fs->d, t->blk[order[k]], t->data[order[k]]);
        fs->last_commit_write = (long)fs->d.nwrites;
        barrier(fs);
        goto done;
    }
    if (fs->jmode == JM_METADATA) {
        for (uint32_t k = 0; k < t->n && !r; k++)
            if (t->is_data[order[k]]) r = disk_write(&fs->d, t->blk[order[k]], t->data[order[k]]);
        barrier(fs);
    }
    /* 1. descriptor + copies */
    uint8_t blk[BS];
    struct jdesc *dsc = (struct jdesc *)blk;
    memset(blk, 0, BS);
    dsc->magic = JDESC_MAGIC; dsc->txn_id = fs->seq; dsc->n = nj;
    for (uint32_t k = 0; k < nj; k++) dsc->targets[k] = t->blk[jl[k]];
    uint32_t crc = crc32(blk, BS);
    if (!r) r = disk_write(&fs->d, log0(fs), blk);
    for (uint32_t k = 0; k < nj && !r; k++) {
        crc = crc32_update(crc, t->data[jl[k]], BS);
        r = disk_write(&fs->d, log0(fs) + 1 + k, t->data[jl[k]]);
    }
    barrier(fs);
    /* 2. commit block: the durability point */
    struct jcommit *c = (struct jcommit *)blk;
    memset(blk, 0, BS);
    c->magic = JCOMMIT_MAGIC; c->txn_id = fs->seq; c->n = nj; c->crc = crc;
    if (!r) r = disk_write(&fs->d, log0(fs) + 1 + nj, blk);
    fs->last_commit_write = (long)fs->d.nwrites;
    disk_event(&fs->d, "commit", log0(fs) + 1 + nj);
    barrier(fs);
    /* 3. checkpoint */
    for (uint32_t k = 0; k < nj && !r; k++) r = disk_write(&fs->d, t->blk[jl[k]], t->data[jl[k]]);
    disk_event(&fs->d, "checkpoint", -1);
    barrier(fs);
    /* 4. empty the journal */
    if (!r) r = write_jsb(fs, fs->seq + 1);
    disk_event(&fs->d, "journal_clear", fs->sb.journal_start);
    barrier(fs);
    fs->seq++;
done:
    fs->ntx++;
    t->active = 0;
    t->n = 0;
    fs->d.cur_op = "-";
    return r ? -EIO : 0;
}

int journal_recover(struct fs *fs) {
    uint8_t b[BS];
    struct jsb j;
    if (disk_read(&fs->d, fs->sb.journal_start, b)) return -EIO;
    memcpy(&j, b, sizeof j);
    if (j.magic != JSB_MAGIC || j.crc != crc32(&j, offsetof(struct jsb, crc))) return -EIO;
    fs->seq = j.seq;
    fs->d.cur_txn = j.seq;

    uint8_t dblk[BS];
    if (disk_read(&fs->d, log0(fs), dblk)) return -EIO;
    struct jdesc dsc;
    memcpy(&dsc, dblk, sizeof dsc);
    if (dsc.magic != JDESC_MAGIC || dsc.txn_id != fs->seq) return JR_NONE;   /* journal empty */

    int valid = dsc.n > 0 && dsc.n <= TX_MAX_BLOCKS;
    for (uint32_t k = 0; valid && k < dsc.n; k++)
        if (dsc.targets[k] < fs->sb.ibitmap_start || dsc.targets[k] >= fs->sb.total_blocks) valid = 0;
    uint8_t (*copies)[BS] = NULL;
    if (valid) {
        copies = malloc((size_t)dsc.n * BS);
        if (!copies) return -ENOMEM;
        uint32_t crc = crc32(dblk, BS);
        for (uint32_t k = 0; k < dsc.n; k++) {
            if (disk_read(&fs->d, log0(fs) + 1 + k, copies[k])) { free(copies); return -EIO; }
            crc = crc32_update(crc, copies[k], BS);
        }
        struct jcommit c;
        if (disk_read(&fs->d, log0(fs) + 1 + dsc.n, b)) { free(copies); return -EIO; }
        memcpy(&c, b, sizeof c);
        valid = c.magic == JCOMMIT_MAGIC && c.txn_id == fs->seq && c.n == dsc.n && c.crc == crc;
    }
    int r = 0;
    if (valid) {   /* replay: idempotent, so a crash here is fixed by running recovery again */
        disk_event(&fs->d, "replay", -1);
        for (uint32_t k = 0; k < dsc.n && !r; k++) r = disk_write(&fs->d, dsc.targets[k], copies[k]);
        barrier(fs);
        fs->nreplay++;
    } else {
        disk_event(&fs->d, "discard", -1);
    }
    free(copies);
    if (!r) r = write_jsb(fs, fs->seq + 1);
    barrier(fs);
    if (r) return -EIO;
    fs->seq++;
    return valid ? JR_REPLAYED : JR_DISCARDED;
}
