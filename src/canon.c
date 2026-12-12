/* Canonical state of the real FS or of the model, and comparison rules used by the oracle. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "canon.h"
#include "crc32.h"

static struct centry *push(struct canon *c) {
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 32;
        c->e = realloc(c->e, sizeof *c->e * (size_t)c->cap);
    }
    struct centry *e = &c->e[c->n++];
    memset(e, 0, sizeof *e);
    return e;
}

void canon_finish_entry(struct centry *e) {
    e->nblk = (e->size + BS - 1) / BS;
    for (uint32_t k = 0; k < e->nblk && k < NDIRECT + NINDIRECT; k++) {
        uint32_t end = (k + 1) * BS < e->size ? (k + 1) * BS : e->size;
        e->crc[k] = crc32(e->data + k * BS, end - k * BS);
    }
}

static void set_data(struct centry *e, const uint8_t *src) {
    e->data = malloc(e->size ? e->size : 1);
    if (e->size) memcpy(e->data, src, e->size);
    canon_finish_entry(e);
}

static int cmp_entry(const void *a, const void *b) {
    return strcmp(((const struct centry *)a)->path, ((const struct centry *)b)->path);
}

void canon_free(struct canon *c) {
    for (int i = 0; i < c->n; i++) free(c->e[i].data);
    free(c->e);
    memset(c, 0, sizeof *c);
}

struct kid { char name[NAME_MAX_LEN + 1]; int type; };
struct kids { struct kid k[NINODES]; int n; };
static int collect(void *arg, const char *name, uint32_t ino, int type) {
    (void)ino;
    struct kids *ks = arg;
    if (ks->n == (int)NINODES) return 1;
    strcpy(ks->k[ks->n].name, name);
    ks->k[ks->n++].type = type;
    return 0;
}

static int walk_fs(struct fs *fs, const char *dir, struct canon *c, uint8_t *buf, int depth) {
    if (depth > 40) return -ELOOP;
    struct kids *ks = calloc(1, sizeof *ks);
    int r = fs_readdir(fs, dir, collect, ks);
    for (int i = 0; !r && i < ks->n; i++) {
        struct centry *e = push(c);
        if (!strcmp(dir, "/")) snprintf(e->path, sizeof e->path, "/%s", ks->k[i].name);
        else snprintf(e->path, sizeof e->path, "%s/%s", dir, ks->k[i].name);
        e->type = ks->k[i].type;
        char path[256];
        strcpy(path, e->path);
        if (e->type == T_DIR) { r = walk_fs(fs, path, c, buf, depth + 1); continue; }
        struct fs_stat st;
        if ((r = fs_stat(fs, path, &st))) break;
        e->size = st.size;
        int got = fs_read(fs, path, 0, buf, st.size);
        if (got < 0 || (uint32_t)got != st.size) { r = got < 0 ? got : -EIO; break; }
        set_data(e, buf);
    }
    free(ks);
    return r;
}

int canon_fs(struct fs *fs, struct canon *c) {
    memset(c, 0, sizeof *c);
    uint8_t *buf = malloc(MAX_FILE_SIZE);
    int r = walk_fs(fs, "/", c, buf, 0);
    free(buf);
    qsort(c->e, (size_t)c->n, sizeof *c->e, cmp_entry);
    return r;
}

void canon_model(const struct model *m, struct canon *c) {
    memset(c, 0, sizeof *c);
    for (int i = 1; i < m->count; i++) {    /* node 0 is the root */
        struct centry *e = push(c);
        snprintf(e->path, sizeof e->path, "%s", m->n[i].path);
        e->type = m->n[i].type;
        e->size = m->n[i].size;
        if (e->type == T_FILE) set_data(e, m->n[i].data);
    }
    qsort(c->e, (size_t)c->n, sizeof *c->e, cmp_entry);
}

static int same_shape(const struct canon *a, const struct canon *b) {
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++)
        if (strcmp(a->e[i].path, b->e[i].path) || a->e[i].type != b->e[i].type || a->e[i].size != b->e[i].size) return 0;
    return 1;
}

int canon_same_shape(const struct canon *a, const struct canon *b) { return same_shape(a, b); }

int canon_eq(const struct canon *a, const struct canon *b) {
    if (!same_shape(a, b)) return 0;
    for (int i = 0; i < a->n; i++)
        if (memcmp(a->e[i].crc, b->e[i].crc, sizeof(uint32_t) * a->e[i].nblk)) return 0;
    return 1;
}

static const struct centry *find(const struct canon *c, const char *path) {
    for (int i = 0; i < c->n; i++) if (!strcmp(c->e[i].path, path)) return &c->e[i];
    return NULL;
}

/* Do bytes [a,b) of g equal the same bytes of e? (only if e has all of them) */
static int range_from(const struct centry *e, const struct centry *g, uint32_t a, uint32_t b) {
    return e && e->type == T_FILE && e->size >= b && memcmp(e->data + a, g->data + a, b - a) == 0;
}

int canon_eq_relaxed(const struct canon *got, const struct canon *old, const struct canon *new_) {
    if (!same_shape(got, old) && !same_shape(got, new_)) return 0;
    for (int i = 0; i < got->n; i++) {
        const struct centry *g = &got->e[i];
        if (g->type != T_FILE) continue;
        const struct centry *o = find(old, g->path), *n = find(new_, g->path);
        for (uint32_t a = 0; a < g->size; a += SECTOR) {
            uint32_t b = a + SECTOR < g->size ? a + SECTOR : g->size;
            if (!range_from(o, g, a, b) && !range_from(n, g, a, b)) return 0;
        }
    }
    return 1;
}

void canon_diff(const struct canon *got, const struct canon *want, char *buf, size_t n) {
    for (int i = 0; i < want->n; i++) {
        const struct centry *w = &want->e[i], *g = find(got, w->path);
        if (!g) { snprintf(buf, n, "missing %s", w->path); return; }
        if (g->type != w->type) { snprintf(buf, n, "%s type %d want %d", w->path, g->type, w->type); return; }
        if (g->size != w->size) { snprintf(buf, n, "%s size %u want %u", w->path, g->size, w->size); return; }
        for (uint32_t k = 0; k < w->nblk; k++)
            if (g->crc[k] != w->crc[k]) { snprintf(buf, n, "%s block %u content differs", w->path, k); return; }
    }
    for (int i = 0; i < got->n; i++)
        if (!find(want, got->e[i].path)) { snprintf(buf, n, "extra %s", got->e[i].path); return; }
    snprintf(buf, n, "equal");
}
