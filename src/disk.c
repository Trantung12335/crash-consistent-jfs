/* Block device layer with deterministic power-failure injection. See disk.h. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "disk.h"

void fault_default(struct fault_cfg *f) {
    memset(f, 0, sizeof *f);
    f->crash_after = -1;
}

int disk_path_ok(const char *path) {
    if (!path || !*path) return -EINVAL;
    if (strncmp(path, "/dev/", 5) == 0 || strncmp(path, "/proc/", 6) == 0 ||
        strncmp(path, "/sys/", 5) == 0) return -EPERM;
    struct stat st;
    if (stat(path, &st) == 0 && !S_ISREG(st.st_mode)) return -EPERM;
    return 0;
}

int disk_create(const char *path, uint32_t nblocks, int force) {
    int r = disk_path_ok(path);
    if (r) return r;
    if (nblocks == 0 || nblocks > MAX_BLOCKS) return -EINVAL;
    int fd = open(path, O_RDWR | O_CREAT | (force ? O_TRUNC : O_EXCL), 0644);
    if (fd < 0) return -errno;
    if (ftruncate(fd, (off_t)nblocks * BS) != 0) { r = -errno; close(fd); return r; }
    close(fd);
    return 0;
}

int disk_open(struct disk *d, const char *path, const struct fault_cfg *f) {
    memset(d, 0, sizeof *d);
    int r = disk_path_ok(path);
    if (r) return r;
    d->fd = open(path, O_RDWR);
    if (d->fd < 0) return -errno;
    struct stat st;
    if (fstat(d->fd, &st) != 0 || st.st_size <= 0 || st.st_size % BS != 0 ||
        st.st_size / BS > MAX_BLOCKS) {
        close(d->fd);
        return -EINVAL;
    }
    d->nblocks = (uint32_t)(st.st_size / BS);
    if (f) d->f = *f; else fault_default(&d->f);
    d->cur_op = "-";
    d->cur_txn = -1;
    return 0;
}

static const char *region_of(const struct disk *d, uint32_t b) {
    return d->region ? d->region(d, b) : "?";
}

void disk_event(struct disk *d, const char *ev, long block) {
    if (!d->f.trace) return;
    fprintf(d->f.trace, "{\"seq\":%llu,\"ev\":\"%s\",\"block\":%ld,\"region\":\"%s\",\"op\":\"%s\",\"txn\":%ld}\n",
            (unsigned long long)d->nwrites, ev, block,
            block >= 0 ? region_of(d, (uint32_t)block) : "-", d->cur_op ? d->cur_op : "-", d->cur_txn);
}

static int raw_write(struct disk *d, uint32_t b, const void *buf, size_t len) {
    ssize_t w = pwrite(d->fd, buf, len, (off_t)b * BS);
    return w == (ssize_t)len ? 0 : -EIO;
}

/* Deterministic coin flip per (seed, write number): does this cached write survive? */
static int survives(uint32_t seed, uint64_t seq) {
    uint64_t x = seq * 0x9E3779B97F4A7C15ull ^ ((uint64_t)seed << 32 | seed);
    x ^= x >> 31; x *= 0xBF58476D1CE4E5B9ull; x ^= x >> 29; x *= 0x94D049BB133111EBull; x ^= x >> 32;
    return (int)(x & 1);
}

/* Power failure right before write number nwrites+1. Never returns. */
static void crash_now(struct disk *d, uint32_t b, const void *buf) {
    long kept = 0, lost = 0;
    if (d->f.cache) {
        for (size_t i = 0; i < d->npend; i++) {
            if (survives(d->f.seed, d->pend[i].seq)) { raw_write(d, d->pend[i].block, d->pend[i].data, BS); kept++; }
            else lost++;
        }
    }
    if (d->f.torn) raw_write(d, b, buf, SECTOR);
    if (d->f.trace) {
        fprintf(d->f.trace, "{\"seq\":%llu,\"ev\":\"crash\",\"block\":%u,\"region\":\"%s\",\"op\":\"%s\",\"txn\":%ld,"
                "\"torn\":%d,\"cache_kept\":%ld,\"cache_lost\":%ld}\n",
                (unsigned long long)d->nwrites, b, region_of(d, b), d->cur_op, d->cur_txn, d->f.torn, kept, lost);
        fflush(d->f.trace);
    }
    _exit(CRASH_EXIT_CODE);
}

int disk_write(struct disk *d, uint32_t b, const void *buf) {
    if (b >= d->nblocks) return -EINVAL;
    if (d->f.crash_after >= 0 && (long)(d->nwrites + 1) > d->f.crash_after) crash_now(d, b, buf);
    d->nwrites++;
    d->bytes_written += BS;
    if (d->log_writes) {
        if (d->wlog_n == d->wlog_cap) {
            size_t nc = d->wlog_cap ? d->wlog_cap * 2 : 256;
            uint32_t *nw = realloc(d->wlog, nc * sizeof *nw);
            if (!nw) return -ENOMEM;
            d->wlog = nw; d->wlog_cap = nc;
        }
        d->wlog[d->wlog_n++] = b;
    }
    disk_event(d, "write", b);
    if (!d->f.cache) return raw_write(d, b, buf, BS);
    if (d->npend == d->cappend) {
        size_t nc = d->cappend ? d->cappend * 2 : 64;
        struct pending *np = realloc(d->pend, nc * sizeof *np);
        if (!np) return -ENOMEM;
        d->pend = np; d->cappend = nc;
    }
    struct pending *p = &d->pend[d->npend++];
    p->block = b; p->seq = d->nwrites;
    memcpy(p->data, buf, BS);
    return 0;
}

int disk_read(struct disk *d, uint32_t b, void *buf) {
    if (b >= d->nblocks) return -EINVAL;
    d->nreads++;
    for (size_t i = d->npend; i-- > 0;)
        if (d->pend[i].block == b) { memcpy(buf, d->pend[i].data, BS); return 0; }
    ssize_t r = pread(d->fd, buf, BS, (off_t)b * BS);
    return r == (ssize_t)BS ? 0 : -EIO;
}

int disk_flush(struct disk *d) {
    int r = 0;
    d->nflushes++;
    for (size_t i = 0; i < d->npend && !r; i++) r = raw_write(d, d->pend[i].block, d->pend[i].data, BS);
    d->npend = 0;
    if (!r && d->f.real_fsync && fsync(d->fd) != 0) r = -errno;
    disk_event(d, "flush", -1);
    return r;
}

void disk_close(struct disk *d) {
    if (d->fd <= 0) return;
    for (size_t i = 0; i < d->npend; i++) raw_write(d, d->pend[i].block, d->pend[i].data, BS);
    free(d->pend);
    d->pend = NULL; d->npend = d->cappend = 0;
    free(d->wlog);                /* callers that need it take the pointer and set wlog = NULL first */
    d->wlog = NULL; d->wlog_n = d->wlog_cap = 0;
    if (d->f.trace) fflush(d->f.trace);
    close(d->fd);
    d->fd = -1;
}
