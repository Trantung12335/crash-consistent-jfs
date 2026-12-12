/* crashtest: deterministic power-failure injection over every write of a workload.
 *
 *  1. mkfs a template image; compute the model states S_0..S_n of the workload.
 *  2. Golden run (no crash): record for each op j its first write, last write and commit write.
 *  3. For each crash point N (0 .. total-1): fork a child that runs the workload and dies right
 *     before write N+1 (_exit, no cleanup). The parent then mounts (= recovery), runs fsck,
 *     builds the canonical state and compares it with S_j / S_j+1 (oracle, see design §7).
 *  4. One CSV row per crash point; summary line; failing points are re-run with a trace and saved.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "canon.h"
#include "fsck.h"
#include "model.h"
#include "workload.h"

#define MAX_OPS 400
#define CHILD_TIMEOUT_S 20
#define MAX_SAVED 20

static struct fs CF;                 /* the child's / checker's fs (large struct, keep static) */
static struct op OPS[MAX_OPS];

struct cfg {
    int mode, cache, torn, barriers, recovery_crash, quiet;
    uint32_t seed, blocks;
    long max_points;
    const char *workload, *csv, *summary, *save_dir, *work;
} C = { JM_DATA, 0, 0, 1, 0, 0, 1, DEFAULT_BLOCKS, 5000, "fixed", NULL, NULL, NULL, "work" };

static const char *MODES[] = { "none", "metadata", "data" };

struct golden { long first, last, commit; int rc; };

/* template image kept in memory: only non-zero blocks are copied (images are sparse) */
static uint8_t *TPL;
static char TPL_PATH[512], IMG[512], REC[512];

static void die(const char *msg) { fprintf(stderr, "crashtest: %s\n", msg); exit(2); }

static void write_image(const char *path, const uint8_t *img, uint32_t blocks) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)blocks * BS)) die("cannot create work image");
    static const uint8_t zero[BS];
    for (uint32_t b = 0; b < blocks; b++)
        if (memcmp(img + (size_t)b * BS, zero, BS) && pwrite(fd, img + (size_t)b * BS, BS, (off_t)b * BS) != BS)
            die("write image");
    close(fd);
}

static uint8_t *read_image(const char *path, uint32_t blocks) {
    uint8_t *m = malloc((size_t)blocks * BS);
    int fd = open(path, O_RDONLY);
    if (!m || fd < 0 || pread(fd, m, (size_t)blocks * BS, 0) != (ssize_t)blocks * BS) die("read image");
    close(fd);
    return m;
}

static void fault_for(struct fault_cfg *f, long crash_after, FILE *trace) {
    fault_default(f);
    f->crash_after = crash_after;
    f->cache = C.cache;
    f->torn = C.torn;
    f->seed = C.seed;
    f->trace = trace;
}

/* Child: run the workload on img, dying before write crash_after+1. Returns exit code. */
static int run_child(const char *img, long crash_after, int nops, const char *trace_path) {
    fflush(NULL);
    pid_t p = fork();
    if (p < 0) die("fork");
    if (p == 0) {
        alarm(CHILD_TIMEOUT_S);
        FILE *tr = trace_path ? fopen(trace_path, "w") : NULL;
        struct fault_cfg f; fault_for(&f, crash_after, tr);
        if (fs_mount(&CF, img, &f, C.barriers)) _exit(3);
        for (int j = 0; j < nops; j++) fs_apply(&CF, &OPS[j]);
        fs_unmount(&CF);
        if (tr) fclose(tr);
        _exit(0);
    }
    int st;
    waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return WEXITSTATUS(st);
}

/* Recovery itself crashes after m writes (in a child). Returns child exit code. */
static int run_recovery_child(const char *img, long m) {
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        alarm(CHILD_TIMEOUT_S);
        struct fault_cfg f; fault_for(&f, m, NULL);
        f.torn = 0;
        if (fs_mount(&CF, img, &f, C.barriers)) _exit(3);
        fs_unmount(&CF);
        _exit(0);
    }
    int st;
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
}

enum { ST_OLD, ST_NEW, ST_MIXED, ST_NEITHER, ST_UNMOUNTABLE };
static const char *STATES[] = { "old", "new", "mixed", "neither", "unmountable" };

struct check { int state, fsck_ok, nviol, recovered, shape_expected; char viol[160], diff[200]; };

/* Mount (recovery), fsck and classify the state of img against S_j (old) and S_j+1 (new). */
static void check_image(const char *img, const struct canon *old, const struct canon *nw, int expect_new, struct check *k) {
    memset(k, 0, sizeof *k);
    struct fault_cfg f; fault_default(&f);
    if (fs_mount(&CF, img, &f, 1)) {
        k->state = ST_UNMOUNTABLE;
        snprintf(k->diff, sizeof k->diff, "mount failed");
    } else {
        k->recovered = CF.recovered;
        struct canon got;
        int r = canon_fs(&CF, &got);
        fs_unmount(&CF);
        k->shape_expected = !r && canon_same_shape(&got, expect_new ? nw : old);
        if (r) k->state = ST_NEITHER;
        else if (canon_eq(&got, old)) k->state = ST_OLD;
        else if (canon_eq(&got, nw)) k->state = ST_NEW;
        else if (canon_eq_relaxed(&got, old, nw)) k->state = ST_MIXED;
        else k->state = ST_NEITHER;
        if (k->state >= ST_MIXED) canon_diff(&got, expect_new ? nw : old, k->diff, sizeof k->diff);
        if (r) snprintf(k->diff, sizeof k->diff, "tree unreadable (%s)", strerror(-r));
        canon_free(&got);
    }
    struct fsck_report rep;
    if (fsck_image(img, &rep) == 0) {
        k->fsck_ok = rep.ok;
        k->nviol = rep.nviol;
        if (rep.nviol) snprintf(k->viol, sizeof k->viol, "%s: %s", rep.v[0].inv, rep.v[0].msg);
    }
}

/* Pass rule (design §7). All modes: fsck clean.
 *  data / none: the recovered state is exactly the expected one (S_j before the commit point, S_j+1 after).
 *  metadata:    names, types and sizes are exactly the expected ones; each file block holds its old
 *               or its new content (data is written in place before the metadata commit). */
static int passes(const struct check *k, int expect_new) {
    if (!k->fsck_ok) return 0;
    if (C.mode == JM_METADATA) return k->shape_expected && k->state <= ST_MIXED;
    return k->state == (expect_new ? ST_NEW : ST_OLD);
}

static void csv_field(FILE *o, const char *s) {
    fputc('"', o);
    for (; *s; s++) { if (*s == '"') fputc('"', o); fputc(*s, o); }
    fputc('"', o);
}

static void usage(void) {
    fprintf(stderr,
        "usage: crashtest [--mode none|metadata|data] [--workload fixed|rand:SEED:NOPS]\n"
        "                 [--cache] [--torn] [--no-barrier] [--recovery-crash] [--seed S]\n"
        "                 [--blocks N] [--max-points N] [--csv FILE] [--summary FILE]\n"
        "                 [--save-dir DIR] [--work DIR] [--quiet]\n");
    exit(2);
}

static void parse_args(int argc, char **argv) {
    static struct option lo[] = {
        {"mode", 1, 0, 'm'}, {"workload", 1, 0, 'w'}, {"cache", 0, 0, 'c'}, {"torn", 0, 0, 't'},
        {"no-barrier", 0, 0, 'B'}, {"recovery-crash", 0, 0, 'R'}, {"seed", 1, 0, 's'},
        {"blocks", 1, 0, 'b'}, {"max-points", 1, 0, 'p'}, {"csv", 1, 0, 'o'}, {"summary", 1, 0, 'S'},
        {"save-dir", 1, 0, 'd'}, {"work", 1, 0, 'W'}, {"quiet", 0, 0, 'q'}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 'm':
            if (!strcmp(optarg, "none")) C.mode = JM_NONE;
            else if (!strcmp(optarg, "metadata")) C.mode = JM_METADATA;
            else if (!strcmp(optarg, "data")) C.mode = JM_DATA;
            else usage();
            break;
        case 'w': C.workload = optarg; break;
        case 'c': C.cache = 1; break;
        case 't': C.torn = 1; break;
        case 'B': C.barriers = 0; break;
        case 'R': C.recovery_crash = 1; break;
        case 's': C.seed = (uint32_t)strtoul(optarg, 0, 10); break;
        case 'b': C.blocks = (uint32_t)strtoul(optarg, 0, 10); break;
        case 'p': C.max_points = strtol(optarg, 0, 10); break;
        case 'o': C.csv = optarg; break;
        case 'S': C.summary = optarg; break;
        case 'd': C.save_dir = optarg; break;
        case 'W': C.work = optarg; break;
        case 'q': C.quiet = 1; break;
        default: usage();
        }
    }
    if (C.max_points < 1 || C.max_points > 100000) die("--max-points must be 1..100000");
    if (C.blocks < MIN_BLOCKS || C.blocks > MAX_BLOCKS) die("--blocks out of range");
}

int main(int argc, char **argv) {
    parse_args(argc, argv);
    int nops = workload_parse(C.workload, OPS, MAX_OPS);
    if (nops <= 0) die("bad --workload (fixed or rand:SEED:NOPS, NOPS <= 400)");
    char flags[64];
    snprintf(flags, sizeof flags, "%s%s%s%s", C.cache ? "cache " : "", C.torn ? "torn " : "",
             C.barriers ? "" : "no-barrier ", C.recovery_crash ? "recovery-crash " : "");
    if (flags[0]) flags[strlen(flags) - 1] = 0; else strcpy(flags, "-");

    mkdir(C.work, 0755);
    snprintf(TPL_PATH, sizeof TPL_PATH, "%s/ct_%d_tpl.img", C.work, (int)getpid());
    snprintf(IMG, sizeof IMG, "%s/ct_%d_crash.img", C.work, (int)getpid());
    snprintf(REC, sizeof REC, "%s/ct_%d_rec.img", C.work, (int)getpid());
    if (fs_mkfs(TPL_PATH, C.blocks, C.mode, 1)) die("mkfs failed (check --work path)");
    TPL = read_image(TPL_PATH, C.blocks);

    /* model states S_0..S_n and expected return codes */
    struct canon *S = calloc((size_t)nops + 1, sizeof *S);
    int *mrc = calloc((size_t)nops, sizeof *mrc);
    struct model *m = model_new();
    canon_model(m, &S[0]);
    for (int j = 0; j < nops; j++) { mrc[j] = model_apply(m, &OPS[j]); canon_model(m, &S[j + 1]); }
    model_free(m);

    /* golden run: record write numbers per op */
    struct golden *g = calloc((size_t)nops, sizeof *g);
    write_image(IMG, TPL, C.blocks);
    struct fault_cfg f; fault_for(&f, -1, NULL);
    if (fs_mount(&CF, IMG, &f, C.barriers)) die("golden mount failed");
    CF.d.log_writes = 1;
    for (int j = 0; j < nops; j++) {
        g[j].first = (long)CF.d.nwrites + 1;
        CF.last_commit_write = -1;
        g[j].rc = fs_apply(&CF, &OPS[j]);
        g[j].last = (long)CF.d.nwrites;
        g[j].commit = g[j].last >= g[j].first ? CF.last_commit_write : -1;
        if (g[j].rc != mrc[j]) {
            char s[300]; op_format(&OPS[j], s, sizeof s);
            fprintf(stderr, "crashtest: golden run disagrees with model at op %d (%s): fs=%d model=%d\n", j, s, g[j].rc, mrc[j]);
            exit(2);
        }
    }
    long total = (long)CF.d.nwrites;
    uint32_t *wlog = CF.d.wlog;
    CF.d.wlog = NULL;
    fs_unmount(&CF);
    struct check gk;
    check_image(IMG, &S[nops], &S[nops], 1, &gk);
    if (gk.state > ST_NEW || !gk.fsck_ok)   /* old == new here, so either label */ die("golden run final state is wrong (bug outside crash handling)");

    struct superblock sb;
    memcpy(&sb, TPL, sizeof sb);
    FILE *csv = NULL;
    if (C.csv) {
        struct stat st;
        int fresh = stat(C.csv, &st) != 0;
        csv = fopen(C.csv, "a");
        if (!csv) die("cannot open --csv");
        if (fresh) fprintf(csv, "mode,workload,flags,crash_after,op_index,op,write_region,expected,state,recovered,fsck_ok,nviol,pass,first_violation,state_diff\n");
    }

    long stride = total > C.max_points ? (total + C.max_points - 1) / C.max_points : 1;
    long points = 0, npass = 0, nfail = 0, nharness = 0, saved = 0, rec_points = 0;
    long by_state[5] = {0};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (long N = 0; N < total; N += stride) {
        int j = 0;
        while (j < nops && !(g[j].first <= N + 1 && N + 1 <= g[j].last)) j++;
        if (j == nops) continue;                       /* cannot happen: every write belongs to an op */
        /* Committed if the commit block was written. With --torn, the cut write N+1 is half-written;
         * the commit record lies in the first sector, so a torn commit write still commits (A1). */
        int expect_new = g[j].commit >= 0 && (N >= g[j].commit || (C.torn && N + 1 == g[j].commit));

        write_image(IMG, TPL, C.blocks);
        int ec = run_child(IMG, N, nops, NULL);
        points++;
        if (ec != CRASH_EXIT_CODE) { nharness++; fprintf(stderr, "crash point %ld: child exit %d\n", N, ec); continue; }

        struct check k;
        int ok = 1;
        if (C.recovery_crash) {
            /* crash recovery after m writes, for every m until recovery completes, then recover and check */
            uint8_t *crashed = read_image(IMG, C.blocks);
            for (long mw = 0; mw < 64; mw++) {
                write_image(REC, crashed, C.blocks);
                int rc = run_recovery_child(REC, mw);
                if (rc == 0) break;                    /* recovery needed fewer than mw+1 writes */
                if (rc != CRASH_EXIT_CODE) { nharness++; break; }
                check_image(REC, &S[j], &S[j + 1], expect_new, &k);
                rec_points++;
                if (!passes(&k, expect_new)) {
                    ok = 0;
                    if (!C.quiet) fprintf(stderr, "FAIL N=%ld recovery-crash m=%ld: %s %s\n", N, mw, STATES[k.state], k.viol);
                }
            }
            free(crashed);
        }
        check_image(IMG, &S[j], &S[j + 1], expect_new, &k);
        ok = ok && passes(&k, expect_new);
        by_state[k.state]++;
        if (ok) npass++; else nfail++;

        char opdesc[300];
        op_format(&OPS[j], opdesc, sizeof opdesc);
        if (csv) {
            fprintf(csv, "%s,%s,%s,%ld,%d,", MODES[C.mode], C.workload, flags, N, j);
            csv_field(csv, opdesc);
            fprintf(csv, ",%s,%s,%s,%d,%d,%d,%d,", region_name(&sb, wlog[N]), expect_new ? "new" : "old",
                    STATES[k.state], k.recovered, k.fsck_ok, k.nviol, ok);
            csv_field(csv, k.viol); fputc(',', csv); csv_field(csv, k.diff); fputc('\n', csv);
        }
        if (!ok && !C.quiet && nfail <= 10)
            fprintf(stderr, "FAIL N=%ld op %d (%s) cut write -> %s: state=%s expected=%s fsck=%s %s | %s\n", N, j, opdesc,
                    region_name(&sb, wlog[N]), STATES[k.state], expect_new ? "new" : "old", k.fsck_ok ? "ok" : "BAD", k.viol, k.diff);
        if (!ok && C.save_dir && saved < MAX_SAVED) {
            /* deterministic: re-run the same crash point with a trace and keep the crashed image */
            char base[600], tr[700], im[700];
            mkdir(C.save_dir, 0755);
            snprintf(base, sizeof base, "%s/%s_%s_N%ld", C.save_dir, MODES[C.mode], C.workload, N);
            for (char *p = base + strlen(C.save_dir) + 1; *p; p++) if (*p == ':' || *p == ' ') *p = '_';
            snprintf(tr, sizeof tr, "%s.trace.jsonl", base);
            snprintf(im, sizeof im, "%s.img", base);
            write_image(im, TPL, C.blocks);
            run_child(im, N, nops, tr);
            saved++;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;

    printf("{\"mode\":\"%s\",\"workload\":\"%s\",\"flags\":\"%s\",\"ops\":%d,\"writes\":%ld,\"stride\":%ld,"
           "\"points\":%ld,\"pass\":%ld,\"fail\":%ld,\"harness_errors\":%ld,\"old\":%ld,\"new\":%ld,\"mixed\":%ld,"
           "\"neither\":%ld,\"unmountable\":%ld,\"recovery_crash_points\":%ld,\"seconds\":%.2f}\n",
           MODES[C.mode], C.workload, flags, nops, total, stride, points, npass, nfail, nharness, by_state[0],
           by_state[1], by_state[2], by_state[3], by_state[4], rec_points, secs);
    if (C.summary) {
        struct stat st;
        int fresh = stat(C.summary, &st) != 0;
        FILE *s = fopen(C.summary, "a");
        if (s) {
            if (fresh) fprintf(s, "mode,workload,flags,ops,writes,stride,points,pass,fail,harness_errors,old,new,mixed,neither,unmountable,recovery_crash_points,seconds\n");
            fprintf(s, "%s,%s,%s,%d,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%.2f\n", MODES[C.mode], C.workload, flags,
                    nops, total, stride, points, npass, nfail, nharness, by_state[0], by_state[1], by_state[2],
                    by_state[3], by_state[4], rec_points, secs);
            fclose(s);
        }
    }
    if (csv) fclose(csv);
    unlink(TPL_PATH); unlink(IMG); unlink(REC);
    for (int j = 0; j <= nops; j++) canon_free(&S[j]);
    free(S); free(mrc); free(g); free(wlog); free(TPL);
    return nharness ? 2 : nfail ? 1 : 0;
}
