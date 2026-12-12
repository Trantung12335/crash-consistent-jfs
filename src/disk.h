/* Block device layer: the ONLY code that touches the image file.
 * It numbers every block write (1, 2, 3, ...), and can inject a crash
 * ("power failure") right before write number crash_after+1.
 */
#ifndef DISK_H
#define DISK_H
#include <stdint.h>
#include <stdio.h>
#include "layout.h"

#define CRASH_EXIT_CODE 77

struct fault_cfg {
    long crash_after;   /* <0: off. Otherwise writes 1..crash_after happen, then the process dies */
    int cache;          /* simulate a volatile write cache: writes are durable only after flush */
    int torn;           /* the write that hits the crash point is half-written (first sector) */
    uint32_t seed;      /* decides which unflushed cached writes survive a crash */
    int real_fsync;     /* disk_flush also calls fsync(2) on the image */
    FILE *trace;        /* JSON-lines event trace, or NULL */
};

void fault_default(struct fault_cfg *f);

struct pending { uint32_t block; uint64_t seq; uint8_t data[BS]; };

struct disk;
typedef const char *(*region_fn)(const struct disk *d, uint32_t block);

struct disk {
    int fd;
    uint32_t nblocks;
    struct fault_cfg f;
    uint64_t nwrites, nflushes, nreads, bytes_written;
    struct pending *pend;       /* cache mode: writes not yet flushed, in issue order */
    size_t npend, cappend;
    const char *cur_op;         /* label for traces (set by upper layers) */
    long cur_txn;
    region_fn region;           /* names the region of a block in traces */
    int log_writes;             /* record the block number of every write in wlog */
    uint32_t *wlog;             /* wlog[k] = block of write number k+1 */
    size_t wlog_n, wlog_cap;
    const void *region_ctx;
};

/* Refuse device nodes and anything that exists but is not a regular file. 0 = ok, -errno otherwise. */
int disk_path_ok(const char *path);
/* Create a zero-filled image of nblocks blocks. -EEXIST if it exists and !force. */
int disk_create(const char *path, uint32_t nblocks, int force);
int disk_open(struct disk *d, const char *path, const struct fault_cfg *f);
int disk_read(struct disk *d, uint32_t b, void *buf);
int disk_write(struct disk *d, uint32_t b, const void *buf);
int disk_flush(struct disk *d);
void disk_close(struct disk *d);
/* Append one trace event (seq = current write count). */
void disk_event(struct disk *d, const char *ev, long block);

#endif
