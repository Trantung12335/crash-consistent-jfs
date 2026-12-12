/* bench: performance and overhead measurements.
 *
 *  bench --mode M --ops N --reps R [--fsync] [--csv FILE] [--work DIR]
 *      Runs workload rand:(1000+rep):N on a fresh image per repetition (same seeds for every
 *      mode, so modes are comparable). Reports device writes, flushes, bytes and time.
 *  bench ... --bulk SIZE: instead, appends of SIZE bytes (large sequential writes)
 *  bench --recovery --reps R [--fsync] [--csv FILE] [--work DIR]
 *      Time of recovery (mount) for a committed, not checkpointed transaction of 1..125 blocks.
 */
#include <errno.h>
#include <getopt.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "workload.h"

static struct fs FS;
static struct op OPS[400];

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static FILE *open_csv(const char *path, const char *header) {
    if (!path) return stdout;
    struct stat st;
    int fresh = stat(path, &st) != 0;
    FILE *f = fopen(path, "a");
    if (!f) { perror(path); exit(2); }
    if (fresh) fprintf(f, "%s\n", header);
    return f;
}

/* Bulk pattern: appends of `size` bytes, a new file every `per_file` appends (stays under max file size). */
static void bulk_ops(int nops, uint32_t size, uint32_t seed) {
    int per_file = (int)(MAX_FILE_SIZE / size) - 1, fileno = 0, k = 0;
    for (int j = 0; j < nops; j++) {
        memset(&OPS[j], 0, sizeof OPS[j]);
        if (j == 0 || k == per_file) {
            OPS[j].kind = OP_CREATE;
            snprintf(OPS[j].a, OP_PATH, "/bulk%d", ++fileno);
            k = 0;
            continue;
        }
        OPS[j].kind = OP_APPEND;
        snprintf(OPS[j].a, OP_PATH, "/bulk%d", fileno);
        OPS[j].len = size;
        OPS[j].dseed = seed + (uint32_t)j;
        k++;
    }
}

static int bench_workload(int mode, int nops, int reps, int fsync_on, const char *csv, const char *work, uint32_t bulk) {
    static const char *M[] = { "none", "metadata", "data" };
    char img[512];
    snprintf(img, sizeof img, "%s/bench_%d.img", work, (int)getpid());
    FILE *o = open_csv(csv, "mode,workload,rep,seed,ops,fsync,seconds,ops_per_sec,writes,flushes,bytes_written,user_bytes,"
                            "writes_per_op,flushes_per_op,write_amplification");
    for (int rep = 0; rep < reps; rep++) {
        uint32_t seed = 1000u + (uint32_t)rep;
        if (bulk) bulk_ops(nops, bulk, seed); else workload_random(seed, nops, OPS);
        if (fs_mkfs(img, bulk ? 65536 : 4096, mode, 1)) { fprintf(stderr, "mkfs failed\n"); return 2; }
        struct fault_cfg f; fault_default(&f); f.real_fsync = fsync_on;
        if (fs_mount(&FS, img, &f, 1)) { fprintf(stderr, "mount failed\n"); return 2; }
        uint64_t user = 0;
        double t0 = now();
        for (int j = 0; j < nops; j++) {
            int r = fs_apply(&FS, &OPS[j]);
            if (!r && (OPS[j].kind == OP_WRITE || OPS[j].kind == OP_APPEND)) user += OPS[j].len;
        }
        double dt = now() - t0;
        char wl[32];
        if (bulk) snprintf(wl, sizeof wl, "bulk%u", bulk); else snprintf(wl, sizeof wl, "random");
        fprintf(o, "%s,%s,%d,%u,%d,%d,%.6f,%.1f,%llu,%llu,%llu,%llu,%.2f,%.2f,%.3f\n", M[mode], wl, rep, seed, nops, fsync_on, dt,
                nops / dt, (unsigned long long)FS.d.nwrites, (unsigned long long)FS.d.nflushes,
                (unsigned long long)FS.d.bytes_written, (unsigned long long)user, (double)FS.d.nwrites / nops,
                (double)FS.d.nflushes / nops, user ? (double)FS.d.bytes_written / (double)user : 0.0);
        fs_unmount(&FS);
    }
    unlink(img);
    if (o != stdout) fclose(o);
    return 0;
}

static int bench_recovery(int reps, int fsync_on, const char *csv, const char *work) {
    static const uint32_t sizes[] = { 1, 8, 32, 64, TX_MAX_BLOCKS };
    char img[512];
    snprintf(img, sizeof img, "%s/benchrec_%d.img", work, (int)getpid());
    FILE *o = open_csv(csv, "txn_blocks,rep,fsync,usec,recovered,recovery_writes");
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        uint32_t k = sizes[s];
        for (int rep = 0; rep < reps; rep++) {
            fs_mkfs(img, 4096, JM_DATA, 1);
            pid_t p = fork();
            if (p == 0) {   /* commit a k-block transaction, die before the checkpoint */
                struct fault_cfg f; fault_default(&f); f.crash_after = 1 + k + 1;
                if (fs_mount(&FS, img, &f, 1)) _exit(3);
                uint8_t b[BS];
                tx_begin(&FS, "bench");
                for (uint32_t i = 0; i < k; i++) { memset(b, (int)i, BS); tx_write(&FS, FS.sb.data_start + i, b, 0); }
                tx_commit(&FS);
                _exit(0);
            }
            int st;
            waitpid(p, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st) != CRASH_EXIT_CODE) { fprintf(stderr, "setup crash failed\n"); return 2; }
            struct fault_cfg f; fault_default(&f); f.real_fsync = fsync_on;
            double t0 = now();
            int r = fs_mount(&FS, img, &f, 1);
            double dt = now() - t0;
            if (r) { fprintf(stderr, "mount failed\n"); return 2; }
            fprintf(o, "%u,%d,%d,%.1f,%s,%llu\n", k, rep, fsync_on, dt * 1e6,
                    FS.recovered == JR_REPLAYED ? "replayed" : "NOT_REPLAYED", (unsigned long long)FS.d.nwrites);
            fs_unmount(&FS);
        }
    }
    unlink(img);
    if (o != stdout) fclose(o);
    return 0;
}

int main(int argc, char **argv) {
    static struct option lo[] = {
        {"mode", 1, 0, 'm'}, {"ops", 1, 0, 'n'}, {"reps", 1, 0, 'r'}, {"fsync", 0, 0, 'f'},
        {"csv", 1, 0, 'o'}, {"work", 1, 0, 'w'}, {"recovery", 0, 0, 'R'}, {"bulk", 1, 0, 'b'}, {0, 0, 0, 0}};
    int mode = JM_DATA, nops = 200, reps = 5, fs_on = 0, rec = 0, c;
    uint32_t bulk = 0;
    const char *csv = NULL, *work = "work";
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 'm': mode = !strcmp(optarg, "none") ? JM_NONE : !strcmp(optarg, "metadata") ? JM_METADATA : JM_DATA; break;
        case 'n': nops = atoi(optarg); break;
        case 'r': reps = atoi(optarg); break;
        case 'f': fs_on = 1; break;
        case 'o': csv = optarg; break;
        case 'w': work = optarg; break;
        case 'R': rec = 1; break;
        case 'b': bulk = (uint32_t)atoi(optarg); break;
        default:
            fprintf(stderr, "usage: bench [--mode M] [--ops N<=400] [--reps R<=50] [--fsync] [--csv F] [--work D] [--bulk SIZE] | --recovery\n");
            return 2;
        }
    }
    if (nops < 1 || nops > 400 || reps < 1 || reps > 50) { fprintf(stderr, "bench: --ops 1..400, --reps 1..50\n"); return 2; }
    if (bulk > MAX_WRITE) { fprintf(stderr, "bench: --bulk max %u\n", MAX_WRITE); return 2; }
    mkdir(work, 0755);
    return rec ? bench_recovery(reps, fs_on, csv, work) : bench_workload(mode, nops, reps, fs_on, csv, work, bulk);
}
