/* Reference model of the file system (flat list of full paths). Independent of fs_ops.c. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "model.h"

#define MDEPTH 32

struct model *model_new(void) {
    struct model *m = calloc(1, sizeof *m);
    m->cap = 16;
    m->n = calloc((size_t)m->cap, sizeof *m->n);
    strcpy(m->n[0].path, "/");
    m->n[0].type = T_DIR;
    m->count = 1;
    return m;
}

struct model *model_clone(const struct model *src) {
    struct model *m = calloc(1, sizeof *m);
    m->cap = src->cap;
    m->count = src->count;
    m->n = calloc((size_t)m->cap, sizeof *m->n);
    for (int i = 0; i < src->count; i++) {
        m->n[i] = src->n[i];
        if (src->n[i].size) {
            m->n[i].data = malloc(src->n[i].size);
            memcpy(m->n[i].data, src->n[i].data, src->n[i].size);
        } else m->n[i].data = NULL;
    }
    return m;
}

void model_free(struct model *m) {
    if (!m) return;
    for (int i = 0; i < m->count; i++) free(m->n[i].data);
    free(m->n);
    free(m);
}

static int find_idx(const struct model *m, const char *path) {
    for (int i = 0; i < m->count; i++) if (!strcmp(m->n[i].path, path)) return i;
    return -1;
}

const struct mnode *model_find(const struct model *m, const char *path) {
    int i = find_idx(m, path);
    return i < 0 ? NULL : &m->n[i];
}

/* Same path rules as the FS: absolute, components 1..27 chars, not "." or "..", no empty components. */
static int parse(const char *p, char comp[][NAME_MAX_LEN + 1]) {
    if (!p || p[0] != '/') return -EINVAL;
    if (strlen(p) > 255) return -ENAMETOOLONG;
    if (!strcmp(p, "/")) return 0;
    int n = 0;
    const char *s = p + 1;
    while (1) {
        const char *e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == 0) return -EINVAL;
        if (len > NAME_MAX_LEN) return -ENAMETOOLONG;
        if ((len == 1 && s[0] == '.') || (len == 2 && !strncmp(s, "..", 2))) return -EINVAL;
        if (n == MDEPTH) return -ENAMETOOLONG;
        memcpy(comp[n], s, len); comp[n][len] = 0; n++;
        if (!e) return n;
        s = e + 1;
    }
}

static void join(char *out, const char *dir, const char *name) {
    if (!strcmp(dir, "/")) snprintf(out, OP_PATH * 2, "/%s", name);
    else snprintf(out, OP_PATH * 2, "%s/%s", dir, name);
}

/* Walk the first k components. Returns node index or -errno. */
static int walk(const struct model *m, char comp[][NAME_MAX_LEN + 1], int k) {
    int cur = 0;
    char path[OP_PATH * 2];
    for (int i = 0; i < k; i++) {
        if (m->n[cur].type != T_DIR) return -ENOTDIR;
        join(path, m->n[cur].path, comp[i]);
        cur = find_idx(m, path);
        if (cur < 0) return -ENOENT;
    }
    return cur;
}

/* Parent index + full child path. Root has no parent (-EINVAL). */
static int parent_of(const struct model *m, const char *p, char *child) {
    char comp[MDEPTH][NAME_MAX_LEN + 1];
    int n = parse(p, comp);
    if (n < 0) return n;
    if (n == 0) return -EINVAL;
    int par = walk(m, comp, n - 1);
    if (par < 0) return par;
    if (m->n[par].type != T_DIR) return -ENOTDIR;
    join(child, m->n[par].path, comp[n - 1]);
    return par;
}

static int resolve(const struct model *m, const char *p) {
    char comp[MDEPTH][NAME_MAX_LEN + 1];
    int n = parse(p, comp);
    return n < 0 ? n : walk(m, comp, n);
}

static int is_under(const char *path, const char *dir) {
    size_t l = strlen(dir);
    return !strncmp(path, dir, l) && path[l] == '/';
}

static int add(struct model *m, const char *path, int type) {
    if (m->count - 1 >= (int)NINODES - 2) return -ENOSPC;   /* inode table full */
    if (m->count == m->cap) { m->cap *= 2; m->n = realloc(m->n, sizeof *m->n * (size_t)m->cap); }
    struct mnode *x = &m->n[m->count++];
    memset(x, 0, sizeof *x);
    strcpy(x->path, path);
    x->type = type;
    return 0;
}

static void del(struct model *m, int i) {
    free(m->n[i].data);
    m->n[i] = m->n[--m->count];
}

int model_apply(struct model *m, const struct op *o) {
    char child[OP_PATH * 2], tchild[OP_PATH * 2];
    int r, i;
    switch (o->kind) {
    case OP_CREATE: case OP_MKDIR:
        if ((r = parent_of(m, o->a, child)) < 0) return r;
        if (find_idx(m, child) >= 0) return -EEXIST;
        return add(m, child, o->kind == OP_MKDIR ? T_DIR : T_FILE);
    case OP_WRITE: case OP_APPEND: {
        if (o->len > MAX_WRITE) return -E2BIG;
        if ((i = resolve(m, o->a)) < 0) return i;
        struct mnode *x = &m->n[i];
        if (x->type == T_DIR) return -EISDIR;
        uint32_t off = o->kind == OP_APPEND ? x->size : o->off;
        if (off > x->size) return -EINVAL;
        if ((uint64_t)off + o->len > MAX_FILE_SIZE) return -EFBIG;
        if (!o->len) return 0;
        if (off + o->len > x->size) { x->data = realloc(x->data, off + o->len); x->size = off + o->len; }
        op_data(o, x->data + off);
        return 0;
    }
    case OP_RENAME: {
        if ((r = parent_of(m, o->a, child)) < 0) return r;
        if ((i = find_idx(m, child)) < 0) return -ENOENT;
        if ((r = parent_of(m, o->b, tchild)) < 0) return r;
        if (find_idx(m, tchild) >= 0) return -EEXIST;
        if (is_under(o->b, o->a)) return -EINVAL;
        size_t fl = strlen(child);
        for (int k = 0; k < m->count; k++) {
            if (k == i || is_under(m->n[k].path, child)) {
                char np[OP_PATH * 2];
                snprintf(np, sizeof np, "%s%s", tchild, m->n[k].path + fl);
                strcpy(m->n[k].path, np);
            }
        }
        return 0;
    }
    case OP_UNLINK: case OP_RMDIR:
        if ((r = parent_of(m, o->a, child)) < 0) return r;
        if ((i = find_idx(m, child)) < 0) return -ENOENT;
        if (o->kind == OP_RMDIR && m->n[i].type != T_DIR) return -ENOTDIR;
        if (o->kind == OP_UNLINK && m->n[i].type == T_DIR) return -EISDIR;
        if (o->kind == OP_RMDIR)
            for (int k = 0; k < m->count; k++) if (is_under(m->n[k].path, child)) return -ENOTEMPTY;
        del(m, i);
        return 0;
    }
    return -EINVAL;
}
