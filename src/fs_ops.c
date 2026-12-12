/* File-system operations. Each mutating operation is exactly one transaction:
 * lock -> tx_begin -> validate + modify blocks through tx_read/tx_write -> tx_commit (or tx_abort on error).
 * On any error the transaction is aborted, so a failed operation writes nothing.
 */
#include <errno.h>
#include <string.h>
#include "fs.h"

#define MAX_DEPTH 32
#define MAX_PATH  255
typedef char name_t[NAME_MAX_LEN + 1];

static uint32_t nblocks_of(uint32_t size) { return (size + BS - 1) / BS; }

/* ---- paths ---- */

static int check_name(const char *s, size_t len) {
    if (len == 0) return -EINVAL;
    if (len > NAME_MAX_LEN) return -ENAMETOOLONG;
    if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) return -EINVAL;
    return 0;
}

/* Absolute, canonical paths only: "/", "/a", "/a/b". No empty components, no trailing slash. */
static int split(const char *path, name_t *comp) {
    if (!path || path[0] != '/') return -EINVAL;
    if (strlen(path) > MAX_PATH) return -ENAMETOOLONG;
    if (path[1] == 0) return 0;
    int n = 0;
    const char *p = path + 1;
    for (;;) {
        const char *q = strchr(p, '/');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        int r = check_name(p, len);
        if (r) return r;
        if (n == MAX_DEPTH) return -ENAMETOOLONG;
        memcpy(comp[n], p, len);
        comp[n][len] = 0;
        n++;
        if (!q) return n;
        p = q + 1;
    }
}

/* ---- block mapping ---- */

/* Find (and with alloc, create) the block for file block index idx. *out = 0 if absent.
 * *fresh = 1 if a new block was allocated (caller must write it). Caller must iput(ip). */
static int inode_block(struct fs *fs, struct dinode *ip, uint32_t idx, int alloc, uint32_t *out, int *fresh) {
    int r;
    *out = 0;
    if (fresh) *fresh = 0;
    if (idx >= NDIRECT + NINDIRECT) return -EFBIG;
    if (idx < NDIRECT) {
        if (!ip->direct[idx] && alloc) {
            if ((r = balloc(fs, &ip->direct[idx]))) return r;
            if (fresh) *fresh = 1;
        }
        *out = ip->direct[idx];
        return 0;
    }
    uint32_t ind[NINDIRECT];
    if (!ip->indirect) {
        if (!alloc) return 0;
        if ((r = balloc(fs, &ip->indirect))) return r;
        memset(ind, 0, BS);
        if ((r = tx_write(fs, ip->indirect, ind, 0))) return r;
    } else if ((r = tx_read(fs, ip->indirect, ind))) return r;
    uint32_t *slot = &ind[idx - NDIRECT];
    if (!*slot && alloc) {
        if ((r = balloc(fs, slot))) return r;
        if ((r = tx_write(fs, ip->indirect, ind, 0))) return r;
        if (fresh) *fresh = 1;
    }
    *out = *slot;
    return 0;
}

int fs_bmap(struct fs *fs, const struct dinode *ip, uint32_t idx, uint32_t *out) {
    struct dinode copy = *ip;
    return inode_block(fs, &copy, idx, 0, out, NULL);
}

static int free_file_blocks(struct fs *fs, const struct dinode *ip) {
    int r = 0;
    for (uint32_t i = 0; i < nblocks_of(ip->size) && !r; i++) {
        uint32_t b;
        if ((r = fs_bmap(fs, ip, i, &b))) return r;
        if (b) r = bfree(fs, b);
    }
    if (!r && ip->indirect) r = bfree(fs, ip->indirect);
    return r;
}

/* ---- directories ---- */

/* Look `name` up in directory dino. Returns 0 and the inode + slot index, or -ENOENT/-ENOTDIR. */
static int dir_lookup(struct fs *fs, uint32_t dino, const char *name, uint32_t *ino, uint32_t *slot) {
    struct dinode d;
    int r = iget(fs, dino, &d);
    if (r) return r;
    if (d.type != T_DIR) return -ENOTDIR;
    struct dirent_ ents[DIRENTS_PER_BLOCK];
    uint32_t nent = d.size / DIRENT_SIZE;
    for (uint32_t i = 0; i < nent; i++) {
        if (i % DIRENTS_PER_BLOCK == 0) {
            uint32_t b;
            if ((r = fs_bmap(fs, &d, i / DIRENTS_PER_BLOCK, &b))) return r;
            if (!b || (r = tx_read(fs, b, ents))) return -EIO;
        }
        struct dirent_ *e = &ents[i % DIRENTS_PER_BLOCK];
        if (e->ino && strncmp(e->name, name, NAME_MAX_LEN + 1) == 0) {
            if (ino) *ino = e->ino;
            if (slot) *slot = i;
            return 0;
        }
    }
    return -ENOENT;
}

static int walk(struct fs *fs, name_t *comp, int n, uint32_t *ino) {
    uint32_t cur = ROOT_INO;
    for (int i = 0; i < n; i++) {
        int r = dir_lookup(fs, cur, comp[i], &cur, NULL);
        if (r) return r;
    }
    *ino = cur;
    return 0;
}

static int resolve(struct fs *fs, const char *path, uint32_t *ino) {
    name_t comp[MAX_DEPTH];
    int n = split(path, comp);
    return n < 0 ? n : walk(fs, comp, n, ino);
}

/* Resolve the parent directory of path; copy the last component to name. Root has no parent. */
static int resolve_parent(struct fs *fs, const char *path, uint32_t *pino, char *name) {
    name_t comp[MAX_DEPTH];
    int n = split(path, comp);
    if (n < 0) return n;
    if (n == 0) return -EINVAL;
    int r = walk(fs, comp, n - 1, pino);
    if (r) return r;
    struct dinode d;
    if ((r = iget(fs, *pino, &d))) return r;
    if (d.type != T_DIR) return -ENOTDIR;
    strcpy(name, comp[n - 1]);
    return 0;
}

static int dir_set_slot(struct fs *fs, struct dinode *d, uint32_t slot, const struct dirent_ *e, int alloc) {
    uint32_t b; int fresh, r;
    uint8_t blk[BS];
    if ((r = inode_block(fs, d, slot / DIRENTS_PER_BLOCK, alloc, &b, &fresh))) return r;
    if (!b) return -EIO;
    if (fresh) memset(blk, 0, BS);
    else if ((r = tx_read(fs, b, blk))) return r;
    memcpy(blk + (slot % DIRENTS_PER_BLOCK) * DIRENT_SIZE, e, DIRENT_SIZE);
    return tx_write(fs, b, blk, 0);
}

static int dir_add(struct fs *fs, uint32_t dino, const char *name, uint32_t ino) {
    struct dinode d;
    int r = iget(fs, dino, &d);
    if (r) return r;
    struct dirent_ e;
    memset(&e, 0, sizeof e);
    e.ino = ino;
    strncpy(e.name, name, NAME_MAX_LEN);
    /* reuse the first empty slot, else append */
    struct dirent_ ents[DIRENTS_PER_BLOCK];
    uint32_t nent = d.size / DIRENT_SIZE, slot = nent;
    for (uint32_t i = 0; i < nent && slot == nent; i++) {
        if (i % DIRENTS_PER_BLOCK == 0) {
            uint32_t b;
            if ((r = fs_bmap(fs, &d, i / DIRENTS_PER_BLOCK, &b))) return r;
            if (!b || (r = tx_read(fs, b, ents))) return -EIO;
        }
        if (ents[i % DIRENTS_PER_BLOCK].ino == 0) slot = i;
    }
    if ((r = dir_set_slot(fs, &d, slot, &e, 1))) return r;
    if (slot == nent) d.size += DIRENT_SIZE;
    return iput(fs, dino, &d);
}

static int dir_remove(struct fs *fs, uint32_t dino, uint32_t slot) {
    struct dinode d;
    int r = iget(fs, dino, &d);
    if (r) return r;
    struct dirent_ e;
    memset(&e, 0, sizeof e);
    return dir_set_slot(fs, &d, slot, &e, 0);
}

static int dir_is_empty(struct fs *fs, const struct dinode *d) {
    struct dirent_ ents[DIRENTS_PER_BLOCK];
    for (uint32_t i = 0; i < d->size / DIRENT_SIZE; i++) {
        if (i % DIRENTS_PER_BLOCK == 0) {
            uint32_t b;
            if (fs_bmap(fs, d, i / DIRENTS_PER_BLOCK, &b) || !b || tx_read(fs, b, ents)) return -EIO;
        }
        if (ents[i % DIRENTS_PER_BLOCK].ino) return 0;
    }
    return 1;
}

/* ---- operations ---- */

static void begin(struct fs *fs, const char *op) { pthread_mutex_lock(&fs->mu); tx_begin(fs, op); }

static int finish(struct fs *fs, int r) {
    if (r) tx_abort(fs);
    else r = tx_commit(fs);
    pthread_mutex_unlock(&fs->mu);
    return r;
}

static int create_node(struct fs *fs, const char *path, int type) {
    begin(fs, type == T_DIR ? "mkdir" : "create");
    uint32_t pino, ino;
    name_t name;
    int r = resolve_parent(fs, path, &pino, name);
    if (!r) {
        r = dir_lookup(fs, pino, name, NULL, NULL);
        r = r == 0 ? -EEXIST : r == -ENOENT ? 0 : r;
    }
    if (!r) r = ialloc(fs, type, &ino);
    if (!r) r = dir_add(fs, pino, name, ino);
    return finish(fs, r);
}

int fs_create(struct fs *fs, const char *path) { return create_node(fs, path, T_FILE); }
int fs_mkdir(struct fs *fs, const char *path) { return create_node(fs, path, T_DIR); }

static int write_at(struct fs *fs, const char *path, uint32_t off, const void *buf, uint32_t len, int append) {
    if (len > MAX_WRITE) return -E2BIG;
    begin(fs, append ? "append" : "write");
    uint32_t ino;
    struct dinode d;
    int r = resolve(fs, path, &ino);
    if (!r) r = iget(fs, ino, &d);
    if (!r && d.type == T_DIR) r = -EISDIR;
    if (!r && append) off = d.size;
    if (!r && off > d.size) r = -EINVAL;                       /* no holes */
    if (!r && (uint64_t)off + len > MAX_FILE_SIZE) r = -EFBIG;
    const uint8_t *src = buf;
    for (uint32_t pos = off; !r && pos < off + len;) {
        uint32_t b, in = pos % BS, n = BS - in;
        int fresh;
        uint8_t blk[BS];
        if (n > off + len - pos) n = off + len - pos;
        if ((r = inode_block(fs, &d, pos / BS, 1, &b, &fresh))) break;
        if (fresh) memset(blk, 0, BS);
        else if ((r = tx_read(fs, b, blk))) break;
        memcpy(blk + in, src + (pos - off), n);
        r = tx_write(fs, b, blk, 1);
        pos += n;
    }
    if (!r && len) {
        if (off + len > d.size) d.size = off + len;
        r = iput(fs, ino, &d);
    }
    return finish(fs, r);
}

int fs_write(struct fs *fs, const char *path, uint32_t off, const void *buf, uint32_t len) {
    return write_at(fs, path, off, buf, len, 0);
}
int fs_append(struct fs *fs, const char *path, const void *buf, uint32_t len) {
    return write_at(fs, path, 0, buf, len, 1);
}

int fs_read(struct fs *fs, const char *path, uint32_t off, void *buf, uint32_t len) {
    pthread_mutex_lock(&fs->mu);
    uint32_t ino;
    struct dinode d;
    int r = resolve(fs, path, &ino);
    if (!r) r = iget(fs, ino, &d);
    if (!r && d.type == T_DIR) r = -EISDIR;
    if (!r && off > d.size) r = -EINVAL;
    uint32_t total = 0;
    if (!r) {
        if (len > d.size - off) len = d.size - off;
        uint8_t *dst = buf, blk[BS];
        for (uint32_t pos = off; pos < off + len && !r;) {
            uint32_t b, in = pos % BS, n = BS - in;
            if (n > off + len - pos) n = off + len - pos;
            if ((r = fs_bmap(fs, &d, pos / BS, &b))) break;
            if (!b) { r = -EIO; break; }
            if ((r = tx_read(fs, b, blk))) break;
            memcpy(dst + (pos - off), blk + in, n);
            pos += n;
            total += n;
        }
    }
    pthread_mutex_unlock(&fs->mu);
    return r ? r : (int)total;
}

int fs_rename(struct fs *fs, const char *from, const char *to) {
    begin(fs, "rename");
    uint32_t fp, tp, ino, slot;
    name_t fname, tname;
    int r = resolve_parent(fs, from, &fp, fname);
    if (!r) r = dir_lookup(fs, fp, fname, &ino, &slot);
    if (!r) r = resolve_parent(fs, to, &tp, tname);
    if (!r) {
        r = dir_lookup(fs, tp, tname, NULL, NULL);
        r = r == 0 ? -EEXIST : r == -ENOENT ? 0 : r;
    }
    if (!r) {   /* paths are canonical, so "inside the subtree" == "has from + '/' as prefix" */
        size_t fl = strlen(from);
        if (strncmp(to, from, fl) == 0 && to[fl] == '/') r = -EINVAL;
    }
    if (!r) r = dir_add(fs, tp, tname, ino);
    if (!r) r = dir_remove(fs, fp, slot);
    return finish(fs, r);
}

static int remove_node(struct fs *fs, const char *path, int want_dir) {
    begin(fs, want_dir ? "rmdir" : "unlink");
    uint32_t pino, ino, slot;
    name_t name;
    struct dinode d;
    int r = resolve_parent(fs, path, &pino, name);
    if (!r) r = dir_lookup(fs, pino, name, &ino, &slot);
    if (!r) r = iget(fs, ino, &d);
    if (!r && want_dir && d.type != T_DIR) r = -ENOTDIR;
    if (!r && !want_dir && d.type == T_DIR) r = -EISDIR;
    if (!r && want_dir) { int e = dir_is_empty(fs, &d); r = e < 0 ? e : e ? 0 : -ENOTEMPTY; }
    if (!r) r = free_file_blocks(fs, &d);
    if (!r) r = ifree(fs, ino);
    if (!r) r = dir_remove(fs, pino, slot);
    return finish(fs, r);
}

int fs_unlink(struct fs *fs, const char *path) { return remove_node(fs, path, 0); }
int fs_rmdir(struct fs *fs, const char *path) { return remove_node(fs, path, 1); }

int fs_stat(struct fs *fs, const char *path, struct fs_stat *st) {
    pthread_mutex_lock(&fs->mu);
    uint32_t ino;
    struct dinode d;
    int r = resolve(fs, path, &ino);
    if (!r) r = iget(fs, ino, &d);
    if (!r) { st->ino = ino; st->type = (int)d.type; st->size = d.size; st->nblocks = nblocks_of(d.size); }
    pthread_mutex_unlock(&fs->mu);
    return r;
}

/* The callback runs with the FS lock held: it must not call fs_* functions. */
int fs_readdir(struct fs *fs, const char *path, readdir_cb cb, void *arg) {
    pthread_mutex_lock(&fs->mu);
    uint32_t ino;
    struct dinode d;
    int r = resolve(fs, path, &ino);
    if (!r) r = iget(fs, ino, &d);
    if (!r && d.type != T_DIR) r = -ENOTDIR;
    struct dirent_ ents[DIRENTS_PER_BLOCK];
    for (uint32_t i = 0; !r && i < d.size / DIRENT_SIZE; i++) {
        if (i % DIRENTS_PER_BLOCK == 0) {
            uint32_t b;
            if ((r = fs_bmap(fs, &d, i / DIRENTS_PER_BLOCK, &b))) break;
            if (!b || (r = tx_read(fs, b, ents))) { r = -EIO; break; }
        }
        struct dirent_ *e = &ents[i % DIRENTS_PER_BLOCK];
        if (!e->ino) continue;
        struct dinode c;
        if ((r = iget(fs, e->ino, &c))) break;
        char nm[NAME_MAX_LEN + 1];
        memcpy(nm, e->name, NAME_MAX_LEN); nm[NAME_MAX_LEN] = 0;
        if (cb(arg, nm, e->ino, (int)c.type)) break;
    }
    pthread_mutex_unlock(&fs->mu);
    return r;
}
