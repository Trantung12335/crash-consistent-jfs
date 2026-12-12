/* jfs: command-line tool for a JFS1 image.
 *
 *   jfs [global options] COMMAND IMAGE [ARGS]
 *   global options: --trace FILE  --crash-after N  --no-barrier  --cache  --torn  --fsync
 *   commands: mkfs IMG [--blocks N] [--mode none|metadata|data] [--force]
 *             ls IMG PATH | cat IMG PATH | stat IMG PATH
 *             create|mkdir|rm|rmdir IMG PATH | mv IMG FROM TO
 *             write IMG PATH OFFSET   (data from stdin, max 32768 bytes; creates the file if missing)
 *             append IMG PATH         (data from stdin)
 *             fsck IMG (JSON; exit 1 if not ok) | dump IMG | recover IMG
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fsck.h"
#include "fs.h"

static struct fs FS;

static int usage(void) {
    fprintf(stderr,
        "usage: jfs [--trace FILE] [--crash-after N] [--no-barrier] [--cache] [--torn] [--fsync] COMMAND IMG [ARGS]\n"
        "  mkfs IMG [--blocks N] [--mode none|metadata|data] [--force]\n"
        "  ls|cat|stat|create|mkdir|rm|rmdir IMG PATH    mv IMG FROM TO\n"
        "  write IMG PATH OFFSET  (stdin)    append IMG PATH  (stdin)\n"
        "  fsck IMG    dump IMG    recover IMG\n");
    return 2;
}

static int fail(const char *what, int r) {
    fprintf(stderr, "jfs: %s: %s\n", what, strerror(-r));
    return 1;
}

static int ls_cb(void *arg, const char *name, uint32_t ino, int type) {
    (void)arg;
    printf("%s%s\tino=%u\n", name, type == 2 ? "/" : "", ino);
    return 0;
}

static uint32_t read_stdin(uint8_t *buf, uint32_t cap) {
    uint32_t n = 0;
    ssize_t r;
    while (n < cap && (r = read(0, buf + n, cap - n)) > 0) n += (uint32_t)r;
    return n;
}

int main(int argc, char **argv) {
    struct fault_cfg f;
    fault_default(&f);
    int barriers = 1, i = 1;
    FILE *trace = NULL;
    for (; i < argc && !strncmp(argv[i], "--", 2); i++) {
        if (!strcmp(argv[i], "--trace") && i + 1 < argc) {
            trace = fopen(argv[++i], "a");
            if (!trace) return fail("--trace", -errno);
            f.trace = trace;
        } else if (!strcmp(argv[i], "--crash-after") && i + 1 < argc) f.crash_after = strtol(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--no-barrier")) barriers = 0;
        else if (!strcmp(argv[i], "--cache")) f.cache = 1;
        else if (!strcmp(argv[i], "--torn")) f.torn = 1;
        else if (!strcmp(argv[i], "--fsync")) f.real_fsync = 1;
        else return usage();
    }
    if (argc - i < 2) return usage();
    const char *cmd = argv[i], *img = argv[i + 1];
    char **a = argv + i + 2;
    int na = argc - i - 2, r;

    int ok = disk_path_ok(img);
    if (ok) return fail(img, ok);

    if (!strcmp(cmd, "mkfs")) {
        uint32_t blocks = DEFAULT_BLOCKS;
        int mode = JM_DATA, force = 0;
        for (int k = 0; k < na; k++) {
            if (!strcmp(a[k], "--blocks") && k + 1 < na) blocks = (uint32_t)strtoul(a[++k], 0, 10);
            else if (!strcmp(a[k], "--mode") && k + 1 < na) {
                k++;
                mode = !strcmp(a[k], "none") ? JM_NONE : !strcmp(a[k], "metadata") ? JM_METADATA :
                       !strcmp(a[k], "data") ? JM_DATA : -1;
            } else if (!strcmp(a[k], "--force")) force = 1;
            else return usage();
        }
        if ((r = fs_mkfs(img, blocks, mode, force))) return fail("mkfs", r);
        printf("mkfs: %s blocks=%u mode=%d\n", img, blocks, mode);
        return 0;
    }
    if (!strcmp(cmd, "fsck")) {
        struct fsck_report rep;
        if ((r = fsck_image(img, &rep))) return fail("fsck", r);
        fsck_print_json(stdout, &rep);
        return rep.ok ? 0 : 1;
    }
    if (!strcmp(cmd, "dump")) return (r = fs_dump(stdout, img)) ? fail("dump", r) : 0;

    if ((r = fs_mount(&FS, img, &f, barriers))) return fail("mount", r);
    const char *rec[] = { "none", "replayed", "discarded" };
    if (FS.recovered && strcmp(cmd, "recover")) fprintf(stderr, "jfs: recovery: %s\n", rec[FS.recovered]);
    r = 0;
    if (!strcmp(cmd, "recover")) {
        printf("{\"recovered\":\"%s\",\"seq\":%u,\"writes\":%llu}\n", rec[FS.recovered], FS.seq,
               (unsigned long long)FS.d.nwrites);
    } else if (na < 1) {
        r = -EINVAL;
    } else if (!strcmp(cmd, "ls")) {
        r = fs_readdir(&FS, a[0], ls_cb, NULL);
    } else if (!strcmp(cmd, "stat")) {
        struct fs_stat st;
        if (!(r = fs_stat(&FS, a[0], &st)))
            printf("ino=%u type=%s size=%u blocks=%u\n", st.ino, st.type == T_DIR ? "dir" : "file", st.size, st.nblocks);
    } else if (!strcmp(cmd, "cat")) {
        struct fs_stat st;
        uint8_t *buf = malloc(MAX_FILE_SIZE);
        if (!(r = fs_stat(&FS, a[0], &st)) && (r = fs_read(&FS, a[0], 0, buf, st.size)) >= 0) {
            fwrite(buf, 1, (size_t)r, stdout);
            r = 0;
        }
        free(buf);
    } else if (!strcmp(cmd, "create")) r = fs_create(&FS, a[0]);
    else if (!strcmp(cmd, "mkdir")) r = fs_mkdir(&FS, a[0]);
    else if (!strcmp(cmd, "rm")) r = fs_unlink(&FS, a[0]);
    else if (!strcmp(cmd, "rmdir")) r = fs_rmdir(&FS, a[0]);
    else if (!strcmp(cmd, "mv") && na >= 2) r = fs_rename(&FS, a[0], a[1]);
    else if ((!strcmp(cmd, "write") && na >= 2) || !strcmp(cmd, "append")) {
        static uint8_t buf[MAX_WRITE + 1];
        uint32_t n = read_stdin(buf, sizeof buf);
        if (n > MAX_WRITE) r = -E2BIG;
        else if (!strcmp(cmd, "append")) r = fs_append(&FS, a[0], buf, n);
        else {
            struct fs_stat st;
            if (fs_stat(&FS, a[0], &st) == -ENOENT) r = fs_create(&FS, a[0]);
            if (!r) r = fs_write(&FS, a[0], (uint32_t)strtoul(a[1], 0, 10), buf, n);
        }
    } else {
        fs_unmount(&FS);
        return usage();
    }
    fprintf(stderr, "jfs: writes=%llu flushes=%llu bytes=%llu txns=%llu\n", (unsigned long long)FS.d.nwrites,
            (unsigned long long)FS.d.nflushes, (unsigned long long)FS.d.bytes_written, (unsigned long long)FS.ntx);
    fs_unmount(&FS);
    if (trace) fclose(trace);
    return r ? fail(cmd, r) : 0;
}
