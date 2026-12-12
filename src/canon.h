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
    uint8_t *data;                       /* file content (size bytes), owned by the canon */
};
struct canon { int n, cap; struct centry *e; };

int canon_fs(struct fs *fs, struct canon *c);            /* 0 or -errno (an error = unreadable tree) */
void canon_model(const struct model *m, struct canon *c);
void canon_free(struct canon *c);
/* Compute nblk and the block CRCs of an entry from its data. */
void canon_finish_entry(struct centry *e);
int canon_eq(const struct canon *a, const struct canon *b);
/* Same paths, types and sizes (file contents not compared). */
int canon_same_shape(const struct canon *a, const struct canon *b);
/* Same names/types/sizes as old or new, and every 512-byte sector of every file equals the
 * same bytes of the old or of the new content (sector = assumed atomic write unit). */
int canon_eq_relaxed(const struct canon *got, const struct canon *old, const struct canon *new_);
/* One-line text description of the first difference (for logs). */
void canon_diff(const struct canon *got, const struct canon *want, char *buf, size_t n);

#endif
