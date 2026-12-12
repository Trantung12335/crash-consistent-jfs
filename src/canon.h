/* Canonical state: sorted list of (path, type, size, CRC32 of each 1 KiB block).
 * Used to compare the recovered FS against the model's S_{j-1} and S_j. */
#ifndef CANON_H
#define CANON_H
#include <stdint.h>
#include "fs.h"
#include "model.h"

struct centry {
    char path[256];
    int type;
    uint32_t size, nblk;
    uint32_t crc[NDIRECT + NINDIRECT];   /* CRC of bytes [k*BS, min(size,(k+1)*BS)) */
};
struct canon { int n, cap; struct centry *e; };

int canon_fs(struct fs *fs, struct canon *c);            /* 0 or -errno (an error = unreadable tree) */
void canon_model(const struct model *m, struct canon *c);
void canon_free(struct canon *c);
int canon_eq(const struct canon *a, const struct canon *b);
/* Same names/types/sizes as old or new, and every file block equals the old or the new block. */
int canon_eq_relaxed(const struct canon *got, const struct canon *old, const struct canon *new_);
/* One-line text description of the first difference (for logs). */
void canon_diff(const struct canon *got, const struct canon *want, char *buf, size_t n);

#endif
