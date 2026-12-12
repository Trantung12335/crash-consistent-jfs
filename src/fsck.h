/* Integrity checker. Reads the raw image (no recovery, no fs_* calls) and checks invariants:
 *  I1 superblock valid            I2 block bitmap == referenced blocks (no leak/dangling/double use)
 *  I3 inode bitmap == inode types; every inode except root has exactly one directory entry
 *  I4 directory entries valid      I5 file length matches allocated blocks
 *  I6 journal empty (no transaction waiting for recovery)
 */
#ifndef FSCK_H
#define FSCK_H
#include <stdint.h>
#include <stdio.h>

#define FSCK_MAXV 64

struct fsck_report {
    int ok;
    int nviol;                       /* may exceed FSCK_MAXV; only the first FSCK_MAXV are kept */
    struct { char inv[4]; char msg[120]; } v[FSCK_MAXV];
    uint32_t files, dirs, used_blocks, free_blocks;
};

int fsck_image(const char *path, struct fsck_report *rep);   /* 0 = ran (see rep->ok), <0 = cannot open */
void fsck_print_json(FILE *out, const struct fsck_report *rep);
int fs_dump(FILE *out, const char *path);                    /* human-readable state snapshot */

#endif
