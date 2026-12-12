#include <errno.h>
#include "test.h"
#include "canon.h"
#include "fsck.h"
#include "model.h"
#include "workload.h"

static struct fs F;
static struct op OPS[400];

static void mount_fresh(const char *img, int mode) {
    fs_mkfs(img, 2048, mode, 1);
    struct fault_cfg f; fault_default(&f);
    fs_mount(&F, img, &f, 1);
}

/* Apply ops to FS and model side by side. Returns number of mismatches. */
static int differential(int nops, int mode, int canon_every_op) {
    const char *img = tpath("m.img");
    mount_fresh(img, mode);
    struct model *m = model_new();
    int bad = 0;
    for (int i = 0; i < nops; i++) {
        int rf = fs_apply(&F, &OPS[i]), rm = model_apply(m, &OPS[i]);
        if (rf != rm) {
            char s[300]; op_format(&OPS[i], s, sizeof s);
            fprintf(stderr, "  op %d %s: fs=%d model=%d\n", i, s, rf, rm);
            bad++;
        }
        if (canon_every_op || i == nops - 1) {
            struct canon a = {0}, b = {0};
            canon_fs(&F, &a); canon_model(m, &b);
            if (!canon_eq(&a, &b)) {
                char s[300]; canon_diff(&a, &b, s, sizeof s);
                fprintf(stderr, "  state differs after op %d: %s\n", i, s);
                bad++;
            }
            canon_free(&a); canon_free(&b);
        }
    }
    fs_unmount(&F);
    struct fsck_report r; fsck_image(img, &r);
    if (!r.ok) { fprintf(stderr, "  fsck: %s %s\n", r.v[0].inv, r.v[0].msg); bad++; }
    model_free(m);
    unlink(img);
    return bad;
}

static void test_fixed_workload_matches_model_in_every_mode(void) {
    int n = workload_fixed(OPS, 400);
    CHECK(n >= 15);
    for (int mode = JM_NONE; mode <= JM_DATA; mode++) CHECK_EQ(differential(n, mode, 1), 0);
}

static void test_random_workloads_match_model(void) {
    for (uint32_t seed = 1; seed <= 20; seed++) {
        int n = workload_random(seed, 60, OPS);
        CHECK_EQ(n, 60);
        CHECK_EQ(differential(n, (int)(seed % 3), seed <= 5), 0);
    }
}

static void test_random_workload_is_deterministic_and_has_failing_ops(void) {
    static struct op again[60];
    workload_random(7, 60, OPS);
    workload_random(7, 60, again);
    CHECK(memcmp(OPS, again, sizeof again) == 0);
    struct model *m = model_new();
    int failing = 0, kinds[OP__COUNT] = {0};
    for (int i = 0; i < 60; i++) { if (model_apply(m, &OPS[i])) failing++; kinds[OPS[i].kind]++; }
    CHECK(failing > 0);
    for (int k = 0; k < OP__COUNT; k++) CHECK(kinds[k] > 0);
    model_free(m);
}

static void test_workload_parse(void) {
    CHECK(workload_parse("fixed", OPS, 400) >= 15);
    CHECK_EQ(workload_parse("rand:3:40", OPS, 400), 40);
    CHECK_EQ(workload_parse("rand:3", OPS, 400), -EINVAL);
    CHECK_EQ(workload_parse("rand:3:5000", OPS, 400), -EINVAL);
    CHECK_EQ(workload_parse("bogus", OPS, 400), -EINVAL);
}

static void test_model_rename_moves_subtree(void) {
    struct model *m = model_new();
    struct op o = {0};
    o.kind = OP_MKDIR; strcpy(o.a, "/a"); CHECK_EQ(model_apply(m, &o), 0);
    strcpy(o.a, "/a/b"); CHECK_EQ(model_apply(m, &o), 0);
    o.kind = OP_CREATE; strcpy(o.a, "/a/b/f"); CHECK_EQ(model_apply(m, &o), 0);
    o.kind = OP_RENAME; strcpy(o.a, "/a"); strcpy(o.b, "/z"); CHECK_EQ(model_apply(m, &o), 0);
    CHECK(model_find(m, "/z/b/f") != NULL);
    CHECK(model_find(m, "/a/b") == NULL);
    strcpy(o.a, "/z"); strcpy(o.b, "/z/b/q"); CHECK_EQ(model_apply(m, &o), -EINVAL);
    model_free(m);
}

/* one file entry whose content is `size` bytes: bytes [0,cut) = a, rest = b */
static void put(struct canon *c, const char *p, uint32_t size, uint32_t cut, uint8_t a, uint8_t b) {
    c->e = realloc(c->e, sizeof *c->e * (size_t)(c->n + 1));
    c->cap = c->n + 1;
    struct centry *e = &c->e[c->n++];
    memset(e, 0, sizeof *e);
    strcpy(e->path, p); e->type = T_FILE; e->size = size;
    e->data = malloc(size);
    for (uint32_t i = 0; i < size; i++) e->data[i] = i < cut ? a : b;
    canon_finish_entry(e);
}

static void test_relaxed_compare_allows_old_or_new_blocks_only(void) {
    struct canon old = {0}, nw = {0}, got = {0}, bad = {0};
    put(&old, "/f", 2048, 2048, 1, 1);
    put(&nw, "/f", 2048, 2048, 2, 2);
    put(&got, "/f", 2048, 1024, 2, 1);   /* first block new, second old: allowed */
    put(&bad, "/f", 2048, 1024, 9, 1);   /* garbage block: not allowed */
    CHECK(canon_eq_relaxed(&got, &old, &nw));
    CHECK(!canon_eq_relaxed(&bad, &old, &nw));
    CHECK(!canon_eq(&got, &nw));
    CHECK(canon_eq(&nw, &nw));
    canon_free(&old); canon_free(&nw); canon_free(&got); canon_free(&bad);
}

static void test_relaxed_compare_overwrite_that_also_extends(void) {
    /* old: 1500 bytes of 1. op: write at 1100, 1400 bytes of 2 -> new size 2500.
     * metadata mode, crash before commit: size is still 1500 but bytes 1100..1499 may be new. */
    struct canon old = {0}, nw = {0}, got = {0};
    put(&old, "/f", 1500, 1500, 1, 1);
    put(&nw, "/f", 2500, 1100, 1, 2);
    put(&got, "/f", 1500, 1100, 1, 2);
    CHECK(canon_eq_relaxed(&got, &old, &nw));
    canon_free(&old); canon_free(&nw); canon_free(&got);
}

int main(void) {
    RUN(test_fixed_workload_matches_model_in_every_mode);
    RUN(test_random_workloads_match_model);
    RUN(test_random_workload_is_deterministic_and_has_failing_ops);
    RUN(test_workload_parse);
    RUN(test_model_rename_moves_subtree);
    RUN(test_relaxed_compare_allows_old_or_new_blocks_only);
    RUN(test_relaxed_compare_overwrite_that_also_extends);
    TEST_EXIT();
}
