/* On-disk format of JFS1. All integers are little-endian uint32_t.
 *
 *  block 0                superblock
 *  1 .. J                 journal (block 1 = journal superblock, 2..J = log)
 *  ibitmap_start          inode bitmap (1 block)
 *  bbitmap_start ..       block bitmap (bbitmap_blocks blocks)
 *  itable_start ..        inode table (itable_blocks blocks, 16 inodes per block)
 *  data_start .. end      data blocks (file data, directory blocks, indirect blocks)
 */
#ifndef LAYOUT_H
#define LAYOUT_H
#include <stdint.h>

#define BS               1024u          /* block size in bytes */
#define SECTOR           512u           /* assumed atomic write unit (assumption A1) */
#define FS_MAGIC         0x4A465331u    /* "JFS1" */
#define FS_VERSION       1u
#define JSB_MAGIC        0x4A534231u
#define JDESC_MAGIC      0x4A444553u
#define JCOMMIT_MAGIC    0x4A434D54u

#define MIN_BLOCKS       256u
#define MAX_BLOCKS       65536u         /* 64 MiB cap */
#define DEFAULT_BLOCKS   2048u
#define JOURNAL_BLOCKS   128u           /* 1 journal superblock + 127 log blocks */
#define TX_MAX_BLOCKS    (JOURNAL_BLOCKS - 3u)  /* minus jsb, descriptor, commit = 125 */

#define NINODES          128u
#define INODE_SIZE       64u
#define INODES_PER_BLOCK (BS / INODE_SIZE)
#define ITABLE_BLOCKS    (NINODES / INODES_PER_BLOCK)
#define ROOT_INO         1u

#define NDIRECT          10u
#define NINDIRECT        (BS / 4u)      /* 256 pointers */
#define MAX_FILE_SIZE    ((NDIRECT + NINDIRECT) * BS)   /* 272384 bytes */
#define MAX_WRITE        32768u

#define DIRENT_SIZE      32u
#define DIRENTS_PER_BLOCK (BS / DIRENT_SIZE)
#define NAME_MAX_LEN     27u

enum { JM_NONE = 0, JM_METADATA = 1, JM_DATA = 2 };
enum { T_FREE = 0, T_FILE = 1, T_DIR = 2 };

struct superblock {
    uint32_t magic, version, total_blocks;
    uint32_t journal_start, journal_blocks;
    uint32_t ibitmap_start;
    uint32_t bbitmap_start, bbitmap_blocks;
    uint32_t itable_start, itable_blocks;
    uint32_t data_start;
    uint32_t ninodes;
    uint32_t jmode;
    uint32_t crc;                 /* CRC32 of all fields above */
};

struct dinode {
    uint32_t type;
    uint32_t size;
    uint32_t direct[NDIRECT];
    uint32_t indirect;
    uint32_t pad[3];
};

struct dirent_ {
    uint32_t ino;                 /* 0 = empty slot */
    char name[NAME_MAX_LEN + 1];  /* NUL-terminated */
};

struct jsb {                      /* journal superblock; lives in the first sector of block 1 */
    uint32_t magic;
    uint32_t seq;                 /* id of the next transaction expected in the log */
    uint32_t crc;
};

#define JDESC_MAX ((BS - 12u) / 4u)
struct jdesc {                    /* first log block of a transaction */
    uint32_t magic, txn_id, n;
    uint32_t targets[JDESC_MAX];  /* home block number of each logged block */
};

struct jcommit {                  /* log block after the n data copies */
    uint32_t magic, txn_id, n;
    uint32_t crc;                 /* CRC32 over descriptor block + n data blocks */
};

_Static_assert(sizeof(struct dinode) == INODE_SIZE, "inode size");
_Static_assert(sizeof(struct dirent_) == DIRENT_SIZE, "dirent size");
_Static_assert(sizeof(struct jdesc) <= BS, "descriptor fits in a block");
_Static_assert(TX_MAX_BLOCKS <= JDESC_MAX, "descriptor can list a full transaction");

#endif
