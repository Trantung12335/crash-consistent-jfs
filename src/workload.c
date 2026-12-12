/* Deterministic workloads. The random generator keeps a shadow model so that most
 * operations are valid, and deliberately mixes in invalid ones (about 1 in 8). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "model.h"
#include "workload.h"

static const char *NAMES[OP__COUNT] = { "create", "mkdir", "write", "append", "rename", "unlink", "rmdir" };
const char *op_name(int k) { return k >= 0 && k < OP__COUNT ? NAMES[k] : "?"; }

void op_format(const struct op *o, char *buf, size_t n) {
    switch (o->kind) {
    case OP_RENAME: snprintf(buf, n, "rename %s %s", o->a, o->b); break;
    case OP_WRITE:  snprintf(buf, n, "write %s off=%u len=%u", o->a, o->off, o->len); break;
    case OP_APPEND: snprintf(buf, n, "append %s len=%u", o->a, o->len); break;
    default:        snprintf(buf, n, "%s %s", op_name(o->kind), o->a);
    }
}

static uint32_t xs(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return *s = x; }

void op_data(const struct op *o, uint8_t *buf) {
    uint32_t s = o->dseed * 2654435761u + 0x9E3779B9u;
    if (!s) s = 1;
    for (uint32_t i = 0; i < o->len; i++) buf[i] = (uint8_t)(xs(&s) >> 24);
}

static struct op mk(int kind, const char *a, const char *b, uint32_t off, uint32_t len, uint32_t dseed) {
    struct op o;
    memset(&o, 0, sizeof o);
    o.kind = kind;
    snprintf(o.a, sizeof o.a, "%.127s", a);
    if (b) snprintf(o.b, sizeof o.b, "%.127s", b);
    o.off = off; o.len = len; o.dseed = dseed;
    return o;
}

int workload_fixed(struct op *out, int max) {
    struct op ops[] = {
        mk(OP_MKDIR,  "/docs", 0, 0, 0, 0),
        mk(OP_CREATE, "/docs/a", 0, 0, 0, 0),
        mk(OP_APPEND, "/docs/a", 0, 0, 3000, 1),
        mk(OP_MKDIR,  "/docs/sub", 0, 0, 0, 0),
        mk(OP_CREATE, "/b", 0, 0, 0, 0),
        mk(OP_WRITE,  "/b", 0, 0, 1500, 2),
        mk(OP_APPEND, "/docs/a", 0, 0, 9000, 3),         /* crosses into the indirect block */
        mk(OP_RENAME, "/b", "/docs/sub/b", 0, 0, 0),      /* move across directories */
        mk(OP_WRITE,  "/docs/a", 0, 500, 2000, 4),        /* overwrite in place */
        mk(OP_CREATE, "/c", 0, 0, 0, 0),
        mk(OP_UNLINK, "/c", 0, 0, 0, 0),
        mk(OP_RENAME, "/docs/sub", "/s2", 0, 0, 0),       /* move a directory */
        mk(OP_APPEND, "/s2/b", 0, 0, 700, 5),
        mk(OP_UNLINK, "/docs/a", 0, 0, 0, 0),
        mk(OP_RMDIR,  "/docs", 0, 0, 0, 0),
        mk(OP_MKDIR,  "/z", 0, 0, 0, 0),
    };
    int n = (int)(sizeof ops / sizeof ops[0]);
    if (n > max) return -EINVAL;
    memcpy(out, ops, sizeof ops);
    return n;
}

static int pick(const struct model *m, int type, uint32_t *s) {
    int idx[512], k = 0;
    for (int i = 1; i < m->count && k < 512; i++) if (m->n[i].type == type) idx[k++] = i;
    return k ? idx[xs(s) % (uint32_t)k] : -1;
}

static void child_path(char *out, const char *dir, const char *prefix, int id) {
    if (!strcmp(dir, "/") || strlen(dir) > 80) snprintf(out, OP_PATH, "/%s%d", prefix, id);
    else snprintf(out, OP_PATH, "%.100s/%s%d", dir, prefix, id);
}

static uint32_t total_bytes(const struct model *m) {
    uint32_t t = 0;
    for (int i = 0; i < m->count; i++) t += m->n[i].size;
    return t;
}

int workload_random(uint32_t seed, int nops, struct op *out) {
    uint32_t s = seed * 2654435761u + 1u;
    if (!s) s = 1;
    struct model *m = model_new();
    int id = 0;
    for (int i = 0; i < nops; i++) {
        uint32_t roll = xs(&s) % 100;
        int bad = xs(&s) % 8 == 0;                         /* deliberately invalid variant */
        int dir = pick(m, T_DIR, &s), file = pick(m, T_FILE, &s);
        const char *dpath = dir < 0 ? "/" : m->n[dir].path;
        char p[OP_PATH], q[OP_PATH];
        struct op o;
        uint32_t len = 1 + xs(&s) % 3000;
        if (xs(&s) % 8 == 0) len = 1 + xs(&s) % 12000;     /* sometimes cross the indirect boundary */
        if (total_bytes(m) > 300000 && roll >= 18 && roll < 53) roll = 80;   /* keep the disk from filling */

        if (roll < 18 || (roll < 53 && file < 0)) {        /* create (or a file is needed first) */
            child_path(p, dpath, "f", id++);
            if (bad && file >= 0) snprintf(p, sizeof p, "%.127s", m->n[file].path);   /* EEXIST */
            o = mk(OP_CREATE, p, 0, 0, 0, 0);
        } else if (roll < 28) {
            child_path(p, dpath, "d", id++);
            if (bad && file >= 0) child_path(p, m->n[file].path, "x", id);         /* ENOTDIR */
            o = mk(OP_MKDIR, p, 0, 0, 0, 0);
        } else if (roll < 43) {
            uint32_t size = m->n[file].size;
            uint32_t off = xs(&s) % (size + 1);
            if (bad) off = size + 1;                                                /* hole: EINVAL */
            o = mk(OP_WRITE, m->n[file].path, 0, off, len, xs(&s));
        } else if (roll < 63) {
            o = mk(OP_APPEND, file >= 0 ? m->n[file].path : "/", 0, 0, len, xs(&s));
            if (bad && dir >= 0) snprintf(o.a, sizeof o.a, "%.127s", m->n[dir].path);  /* EISDIR */
        } else if (roll < 75 && (file >= 0 || dir >= 0)) {
            int src = (xs(&s) % 3 == 0 && dir >= 0) ? dir : (file >= 0 ? file : dir);
            int tdir = pick(m, T_DIR, &s);
            child_path(q, tdir < 0 ? "/" : m->n[tdir].path, "r", id++);
            if (bad) snprintf(q, sizeof q, "%.127s", m->n[src].path);                  /* EEXIST */
            o = mk(OP_RENAME, m->n[src].path, q, 0, 0, 0);
        } else if (roll < 88) {
            if (file >= 0 && !bad) o = mk(OP_UNLINK, m->n[file].path, 0, 0, 0, 0);
            else if (dir >= 0) o = mk(OP_UNLINK, m->n[dir].path, 0, 0, 0, 0);    /* EISDIR */
            else { child_path(p, "/", "gone", id++); o = mk(OP_UNLINK, p, 0, 0, 0, 0); }   /* ENOENT */
        } else {
            if (dir < 0) { child_path(p, "/", "d", id++); o = mk(OP_MKDIR, p, 0, 0, 0, 0); }
            else o = mk(OP_RMDIR, m->n[dir].path, 0, 0, 0, 0);                       /* may be ENOTEMPTY */
        }
        out[i] = o;
        model_apply(m, &o);
    }
    model_free(m);
    return nops;
}

int workload_parse(const char *spec, struct op *out, int max) {
    if (!strcmp(spec, "fixed")) return workload_fixed(out, max);
    unsigned seed, n;
    char extra;
    if (sscanf(spec, "rand:%u:%u%c", &seed, &n, &extra) != 2) return -EINVAL;
    if (n == 0 || (int)n > max) return -EINVAL;
    return workload_random(seed, (int)n, out);
}

int fs_apply(struct fs *fs, const struct op *o) {
    uint8_t *buf;
    int r;
    switch (o->kind) {
    case OP_CREATE: return fs_create(fs, o->a);
    case OP_MKDIR:  return fs_mkdir(fs, o->a);
    case OP_RENAME: return fs_rename(fs, o->a, o->b);
    case OP_UNLINK: return fs_unlink(fs, o->a);
    case OP_RMDIR:  return fs_rmdir(fs, o->a);
    case OP_WRITE: case OP_APPEND:
        buf = malloc(o->len ? o->len : 1);
        if (!buf) return -ENOMEM;
        op_data(o, buf);
        r = o->kind == OP_WRITE ? fs_write(fs, o->a, o->off, buf, o->len) : fs_append(fs, o->a, buf, o->len);
        free(buf);
        return r;
    }
    return -EINVAL;
}
