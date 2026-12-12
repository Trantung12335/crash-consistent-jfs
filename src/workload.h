/* Deterministic workloads (operation lists) and how to apply them to the real FS. */
#ifndef WORKLOAD_H
#define WORKLOAD_H
#include <stddef.h>
#include <stdint.h>
#include "fs.h"

enum { OP_CREATE, OP_MKDIR, OP_WRITE, OP_APPEND, OP_RENAME, OP_UNLINK, OP_RMDIR, OP__COUNT };

#define OP_PATH 128
struct op {
    int kind;
    char a[OP_PATH], b[OP_PATH];   /* path, and rename target */
    uint32_t off, len, dseed;      /* write/append: offset, length, data seed */
};

const char *op_name(int kind);
void op_format(const struct op *o, char *buf, size_t n);          /* "append /a len=700" */
void op_data(const struct op *o, uint8_t *buf);                   /* o->len deterministic bytes */
int workload_fixed(struct op *out, int max);                      /* returns number of ops */
int workload_random(uint32_t seed, int nops, struct op *out);     /* returns nops */
/* Parse "fixed" or "rand:SEED:NOPS". Returns number of ops or -EINVAL. */
int workload_parse(const char *spec, struct op *out, int max);
int fs_apply(struct fs *fs, const struct op *o);                  /* 0 or -errno */

#endif
