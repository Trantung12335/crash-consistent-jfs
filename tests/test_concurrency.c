/* Assumption A3: the global FS mutex serializes operations. 4 threads run random operations in
 * their own directories at the same time; afterwards fsck must be clean and each directory must
 * match that thread's own model exactly. */
#include <errno.h>
#include <pthread.h>
#include "test.h"
#include "canon.h"
#include "fsck.h"
#include "model.h"

#define NTHREADS 4
#define NOPS 60

static struct fs F;
struct worker { int id; struct model *m; int mismatches; };

static void *run(void *arg) {
    struct worker *w = arg;
    uint32_t s = 1234u + (uint32_t)w->id * 77u;
    char dir[16], p[64], q[64];
    snprintf(dir, sizeof dir, "/t%d", w->id);
    for (int i = 0; i < NOPS; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        struct op o; memset(&o, 0, sizeof o);
        int f = (int)(s % 6);
        snprintf(p, sizeof p, "%s/f%u", dir, (s >> 8) % 6);
        snprintf(q, sizeof q, "%s/f%u", dir, (s >> 12) % 6);
        switch (s % 4) {
        case 0: o.kind = OP_CREATE; break;
        case 1: o.kind = OP_APPEND; o.len = 100 + (s >> 4) % 2000; o.dseed = s; break;
        case 2: o.kind = OP_RENAME; strcpy(o.b, q); break;
        default: o.kind = f ? OP_APPEND : OP_UNLINK; o.len = 300; o.dseed = s; break;
        }
        strcpy(o.a, p);
        int rf = fs_apply(&F, &o), rm = model_apply(w->m, &o);
        if (rf != rm) w->mismatches++;
    }
    return NULL;
}

static void test_threads_in_separate_dirs_stay_consistent(void) {
    const char *img = tpath("conc.img");
    fs_mkfs(img, 4096, JM_DATA, 1);
    struct fault_cfg fc; fault_default(&fc);
    fs_mount(&F, img, &fc, 1);
    struct worker w[NTHREADS];
    pthread_t th[NTHREADS];
    for (int i = 0; i < NTHREADS; i++) {
        char d[16]; snprintf(d, sizeof d, "/t%d", i);
        CHECK_EQ(fs_mkdir(&F, d), 0);
        w[i].id = i; w[i].mismatches = 0; w[i].m = model_new();
        struct op o; memset(&o, 0, sizeof o); o.kind = OP_MKDIR; strcpy(o.a, d);
        model_apply(w[i].m, &o);
    }
    for (int i = 0; i < NTHREADS; i++) pthread_create(&th[i], NULL, run, &w[i]);
    for (int i = 0; i < NTHREADS; i++) pthread_join(th[i], NULL);

    /* the union of the 4 models is the expected whole tree */
    struct model *all = model_new();
    for (int i = 0; i < NTHREADS; i++) {
        CHECK_EQ(w[i].mismatches, 0);
        for (int k = 1; k < w[i].m->count; k++) {
            const struct mnode *n = &w[i].m->n[k];
            struct op o; memset(&o, 0, sizeof o);
            strcpy(o.a, n->path);
            o.kind = n->type == T_DIR ? OP_MKDIR : OP_CREATE;
            model_apply(all, &o);
        }
    }
    for (int k = 1; k < all->count; k++) {   /* copy file contents */
        for (int i = 0; i < NTHREADS; i++) {
            const struct mnode *n = model_find(w[i].m, all->n[k].path);
            if (n && n->size) { all->n[k].data = malloc(n->size); memcpy(all->n[k].data, n->data, n->size); all->n[k].size = n->size; }
        }
    }
    struct canon got, want;
    canon_fs(&F, &got); canon_model(all, &want);
    CHECK(canon_eq(&got, &want));
    canon_free(&got); canon_free(&want);
    fs_unmount(&F);
    struct fsck_report r;
    fsck_image(img, &r);
    CHECK(r.ok);
    for (int i = 0; i < NTHREADS; i++) model_free(w[i].m);
    model_free(all);
    unlink(img);
}

int main(void) {
    for (int rep = 0; rep < 5; rep++) RUN(test_threads_in_separate_dirs_stay_consistent);
    TEST_EXIT();
}
