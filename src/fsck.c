/* Independent integrity checker and state dump. Reads raw blocks only; shares no code with fs_ops.c. */
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "crc32.h"
#include "disk.h"
#include "fs.h"
#include "fsck.h"

struct img {
    struct disk d;
    struct superblock sb;
    uint8_t *bbm;                  /* whole block bitmap */
    uint8_t ibm[BS];
    struct dinode ino[NINODES];
};

static void viol(struct fsck_report *r, const char *inv, const char *fmt, ...) {
    r->ok = 0;
    if (r->nviol < FSCK_MAXV) {
        snprintf(r->v[r->nviol].inv, sizeof r->v[0].inv, "%s", inv);
        va_list ap; va_start(ap, fmt);
        vsnprintf(r->v[r->nviol].msg, sizeof r->v[0].msg, fmt, ap);
        va_end(ap);
    }
    r->nviol++;
}

static int bit(const uint8_t *m, uint32_t i) { return (m[i / 8] >> (i % 8)) & 1; }

static int load(struct img *m, const char *path, struct fsck_report *r) {
    struct fault_cfg f; fault_default(&f);
    int e = disk_open(&m->d, path, &f);
    if (e) return e;
    uint8_t b[BS];
    disk_read(&m->d, 0, b);
    memcpy(&m->sb, b, sizeof m->sb);
    if (!sb_valid(&m->sb, m->d.nblocks)) { viol(r, "I1", "superblock invalid (magic/version/crc/geometry)"); return 1; }
    m->bbm = calloc(m->sb.bbitmap_blocks, BS);
    if (!m->bbm) return -ENOMEM;
    for (uint32_t k = 0; k < m->sb.bbitmap_blocks; k++) disk_read(&m->d, m->sb.bbitmap_start + k, m->bbm + k * BS);
    disk_read(&m->d, m->sb.ibitmap_start, m->ibm);
    for (uint32_t k = 0; k < ITABLE_BLOCKS; k++) {
        disk_read(&m->d, m->sb.itable_start + k, b);
        memcpy(&m->ino[k * INODES_PER_BLOCK], b, BS);
    }
    return 0;
}

static void check_journal(struct img *m, struct fsck_report *r) {
    uint8_t b[BS];
    struct jsb j;
    disk_read(&m->d, m->sb.journal_start, b);
    memcpy(&j, b, sizeof j);
    if (j.magic != JSB_MAGIC || j.crc != crc32(&j, offsetof(struct jsb, crc))) {
        viol(r, "I6", "journal superblock invalid");
        return;
    }
    struct jdesc dsc;
    disk_read(&m->d, m->sb.journal_start + 1, b);
    memcpy(&dsc, b, sizeof dsc);
    if (dsc.magic == JDESC_MAGIC && dsc.txn_id == j.seq)
        viol(r, "I6", "journal holds transaction %u (%u blocks) that recovery has not processed", j.seq, dsc.n);
}

/* Count every block an inode references (I2) and check the shape of its block map (I5). */
static void check_inode_blocks(struct img *m, uint32_t i, uint16_t *refs, struct fsck_report *r) {
    struct dinode *ip = &m->ino[i];
    if (ip->size > MAX_FILE_SIZE) { viol(r, "I5", "inode %u size %u > max", i, ip->size); return; }
    if (ip->type == T_DIR && ip->size % DIRENT_SIZE) viol(r, "I4", "dir inode %u size %u not a multiple of %u", i, ip->size, DIRENT_SIZE);
    uint32_t nb = (ip->size + BS - 1) / BS;
    uint32_t data_lo = m->sb.data_start, hi = m->sb.total_blocks;
#define REF(b, what) do { if ((b) < data_lo || (b) >= hi) viol(r, "I2", "inode %u %s block %u out of data range", i, what, (b)); \
                          else refs[(b)]++; } while (0)
    for (uint32_t k = 0; k < NDIRECT; k++) {
        if (k < nb && !ip->direct[k]) viol(r, "I5", "inode %u size %u but direct[%u] missing", i, ip->size, k);
        if (k >= nb && ip->direct[k]) viol(r, "I5", "inode %u direct[%u]=%u beyond size %u", i, k, ip->direct[k], ip->size);
        if (ip->direct[k]) REF(ip->direct[k], "direct");
    }
    int need_ind = nb > NDIRECT;
    if (need_ind != (ip->indirect != 0))
        viol(r, "I5", "inode %u size %u: indirect block %s", i, ip->size, need_ind ? "missing" : "present but unused");
    if (!ip->indirect) return;
    REF(ip->indirect, "indirect");
    if (ip->indirect < data_lo || ip->indirect >= hi) return;
    uint32_t ind[NINDIRECT];
    disk_read(&m->d, ip->indirect, ind);
    for (uint32_t k = 0; k < NINDIRECT; k++) {
        uint32_t idx = NDIRECT + k;
        if (idx < nb && !ind[k]) viol(r, "I5", "inode %u size %u but block %u missing", i, ip->size, idx);
        if (idx >= nb && ind[k]) viol(r, "I5", "inode %u block %u=%u beyond size %u", i, idx, ind[k], ip->size);
        if (ind[k]) REF(ind[k], "data");
    }
#undef REF
}

static int name_ok(const char *n) {
    size_t len = strnlen(n, NAME_MAX_LEN + 1);
    if (len == 0 || len > NAME_MAX_LEN) return 0;
    if (memchr(n, '/', len) || !strcmp(n, ".") || !strcmp(n, "..")) return 0;
    return 1;
}

/* Walk the tree from root; count how many directory entries reference each inode. */
static void walk_tree(struct img *m, uint16_t *links, struct fsck_report *r) {
    uint32_t queue[NINODES], qh = 0, qt = 0;
    uint8_t seen[NINODES] = {0};
    queue[qt++] = ROOT_INO; seen[ROOT_INO] = 1;
    while (qh < qt) {
        uint32_t di = queue[qh++];
        struct dinode *d = &m->ino[di];
        uint32_t nent = d->size / DIRENT_SIZE;
        struct dirent_ ents[DIRENTS_PER_BLOCK];
        char (*names)[NAME_MAX_LEN + 1] = calloc(nent ? nent : 1, NAME_MAX_LEN + 1);
        uint32_t nnames = 0;
        for (uint32_t e = 0; e < nent; e++) {
            uint32_t idx = e / DIRENTS_PER_BLOCK;
            if (e % DIRENTS_PER_BLOCK == 0) {
                uint32_t b = 0;
                if (idx < NDIRECT) b = d->direct[idx];
                else if (d->indirect && d->indirect < m->sb.total_blocks) {
                    uint32_t ind[NINDIRECT]; disk_read(&m->d, d->indirect, ind); b = ind[idx - NDIRECT];
                }
                if (!b || b >= m->sb.total_blocks) { e += DIRENTS_PER_BLOCK - 1; continue; }  /* reported as I5 */
                disk_read(&m->d, b, ents);
            }
            struct dirent_ *x = &ents[e % DIRENTS_PER_BLOCK];
            if (!x->ino) continue;
            char nm[NAME_MAX_LEN + 2];
            memcpy(nm, x->name, NAME_MAX_LEN + 1); nm[NAME_MAX_LEN + 1] = 0;
            if (!name_ok(x->name)) viol(r, "I4", "dir %u entry %u has an invalid name", di, e);
            if (x->ino >= NINODES || m->ino[x->ino].type == T_FREE) {
                viol(r, "I4", "dir %u entry '%s' -> inode %u which is not allocated", di, nm, x->ino);
                continue;
            }
            for (uint32_t o = 0; o < nnames; o++)
                if (!strncmp(names[o], x->name, NAME_MAX_LEN + 1)) viol(r, "I4", "dir %u has duplicate name '%s'", di, nm);
            if (names) memcpy(names[nnames++], x->name, NAME_MAX_LEN + 1);
            links[x->ino]++;
            if (m->ino[x->ino].type == T_DIR && !seen[x->ino]) { seen[x->ino] = 1; queue[qt++] = x->ino; }
        }
        free(names);
    }
}

int fsck_image(const char *path, struct fsck_report *r) {
    memset(r, 0, sizeof *r);
    r->ok = 1;
    struct img *m = calloc(1, sizeof *m);
    if (!m) return -ENOMEM;
    int e = load(m, path, r);
    if (e < 0) { free(m); return e; }
    if (e > 0) goto out;                                         /* I1 failed: nothing else is trustworthy */

    check_journal(m, r);
    uint32_t n = m->sb.total_blocks;
    uint16_t *refs = calloc(n, sizeof *refs);
    uint16_t links[NINODES] = {0};
    if (!refs) { e = -ENOMEM; goto out; }

    /* I3: inode bitmap vs types */
    if (!bit(m->ibm, 0)) viol(r, "I3", "reserved inode 0 not marked used");
    if (m->ino[ROOT_INO].type != T_DIR) viol(r, "I3", "root inode is not a directory");
    for (uint32_t i = 1; i < NINODES; i++) {
        uint32_t t = m->ino[i].type;
        if (t > T_DIR) { viol(r, "I3", "inode %u has bad type %u", i, t); continue; }
        if (bit(m->ibm, i) != (t != T_FREE))
            viol(r, "I3", "inode %u bitmap=%d but type=%u", i, bit(m->ibm, i), t);
        if (t == T_FREE) continue;
        if (t == T_FILE) r->files++; else r->dirs++;
        check_inode_blocks(m, i, refs, r);
    }
    /* I2: block bitmap vs references */
    for (uint32_t b = 0; b < n; b++) {
        int used = bit(m->bbm, b);
        if (b < m->sb.data_start) {
            if (!used) viol(r, "I2", "metadata block %u not marked used", b);
            continue;
        }
        if (used) r->used_blocks++; else r->free_blocks++;
        if (refs[b] > 1) viol(r, "I2", "block %u referenced %u times (double use)", b, refs[b]);
        else if (refs[b] == 1 && !used) viol(r, "I2", "block %u in use but marked free (dangling)", b);
        else if (refs[b] == 0 && used) viol(r, "I2", "block %u marked used but unreferenced (leak)", b);
    }
    /* I3/I4: tree structure */
    walk_tree(m, links, r);
    if (links[ROOT_INO]) viol(r, "I3", "root directory is referenced by an entry");
    for (uint32_t i = ROOT_INO + 1; i < NINODES; i++) {
        if (m->ino[i].type == T_FREE || m->ino[i].type > T_DIR) continue;
        if (links[i] == 0) viol(r, "I3", "inode %u is allocated but unreachable (orphan)", i);
        else if (links[i] > 1) viol(r, "I3", "inode %u has %u directory entries", i, links[i]);
    }
    free(refs);
    e = 0;
out:
    disk_close(&m->d);
    free(m->bbm);
    free(m);
    return e;
}

static void json_str(FILE *o, const char *s) {
    fputc('"', o);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(o, "\\%c", c);
        else if (c < 0x20 || c >= 0x7F) fprintf(o, "\\u%04x", c);
        else fputc(c, o);
    }
    fputc('"', o);
}

void fsck_print_json(FILE *o, const struct fsck_report *r) {
    fprintf(o, "{\"ok\":%s,\"nviol\":%d,\"files\":%u,\"dirs\":%u,\"used_blocks\":%u,\"free_blocks\":%u,\"violations\":[",
            r->ok ? "true" : "false", r->nviol, r->files, r->dirs, r->used_blocks, r->free_blocks);
    for (int i = 0; i < r->nviol && i < FSCK_MAXV; i++) {
        fprintf(o, "%s{\"inv\":\"%s\",\"msg\":", i ? "," : "", r->v[i].inv);
        json_str(o, r->v[i].msg);
        fputc('}', o);
    }
    fprintf(o, "]}\n");
}

static void dump_ranges(FILE *o, const uint8_t *m, uint32_t from, uint32_t to) {
    long start = -1;
    for (uint32_t i = from; i <= to; i++) {
        int u = i < to && bit(m, i);
        if (u && start < 0) start = i;
        if (!u && start >= 0) { fprintf(o, " %ld-%u", start, i - 1); start = -1; }
    }
    fputc('\n', o);
}

int fs_dump(FILE *o, const char *path) {
    struct fsck_report r = {0};
    struct img *m = calloc(1, sizeof *m);
    if (!m) return -ENOMEM;
    int e = load(m, path, &r);
    if (e < 0) { free(m); return e; }
    if (e > 0) { fprintf(o, "superblock invalid\n"); goto out; }
    const char *modes[] = { "none", "metadata", "data" };
    struct superblock *s = &m->sb;
    fprintf(o, "superblock: blocks=%u journal=%u+%u ibitmap=%u bbitmap=%u+%u itable=%u+%u data=%u.. mode=%s\n",
            s->total_blocks, s->journal_start, s->journal_blocks, s->ibitmap_start, s->bbitmap_start,
            s->bbitmap_blocks, s->itable_start, s->itable_blocks, s->data_start, modes[s->jmode]);
    uint8_t b[BS]; struct jsb j; struct jdesc dsc;
    disk_read(&m->d, s->journal_start, b); memcpy(&j, b, sizeof j);
    disk_read(&m->d, s->journal_start + 1, b); memcpy(&dsc, b, sizeof dsc);
    fprintf(o, "journal: seq=%u log=%s\n", j.seq,
            dsc.magic == JDESC_MAGIC && dsc.txn_id == j.seq ? "HOLDS A TRANSACTION" : "empty");
    fprintf(o, "inode bitmap used:"); dump_ranges(o, m->ibm, 0, NINODES);
    fprintf(o, "block bitmap used:"); dump_ranges(o, m->bbm, 0, s->total_blocks);
    for (uint32_t i = 1; i < NINODES; i++) {
        struct dinode *ip = &m->ino[i];
        if (ip->type == T_FREE) continue;
        fprintf(o, "inode %u: %s size=%u blocks=[", i, ip->type == T_DIR ? "dir" : "file", ip->size);
        for (uint32_t k = 0; k < NDIRECT; k++) if (ip->direct[k]) fprintf(o, "%s%u", k ? "," : "", ip->direct[k]);
        fprintf(o, "] indirect=%u\n", ip->indirect);
        if (ip->type != T_DIR) continue;
        for (uint32_t k = 0; k < NDIRECT && k * BS < ip->size; k++) {
            if (!ip->direct[k] || ip->direct[k] >= s->total_blocks) continue;
            struct dirent_ ents[DIRENTS_PER_BLOCK];
            disk_read(&m->d, ip->direct[k], ents);
            for (uint32_t x = 0; x < DIRENTS_PER_BLOCK && k * BS + x * DIRENT_SIZE < ip->size; x++)
                if (ents[x].ino) fprintf(o, "    %.27s -> %u\n", ents[x].name, ents[x].ino);
        }
    }
out:
    disk_close(&m->d);
    free(m->bbm);
    free(m);
    return 0;
}
