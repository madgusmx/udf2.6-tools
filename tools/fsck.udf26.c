/*
 * fsck.udf26 - Check a UDF 2.01 / 2.50 / 2.60 volume and repair it
 *
 *   fsck.udf26 [options] DEVICE|IMAGE
 *
 * fsck(8) finds it as /sbin/fsck.udf26. The work is in src/fs/check.c.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <mntent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "udf_check.h"
#ifdef _WIN32
#include "../src/win/udf_win.h"
#endif
#include "udf_dev.h"

#ifndef UDF_VERSION
#define UDF_VERSION "0.5.20"
#endif

/* fsck(8)'s exit codes */
enum { EXIT_OK = 0, EXIT_REPAIRED = 1, EXIT_LEFT = 4, EXIT_ERROR = 8, EXIT_USAGE = 16 };

static void usage(FILE *f)
{
    fprintf(f,
        "Usage: fsck.udf26 [options] DEVICE|IMAGE\n"
        "Check a UDF volume; repair it if asked to. It must not be mounted.\n"
        "\n"
        "Without options it only reads, says what is wrong and, at a terminal, asks\n"
        "whether to repair it.\n"
        "\n"
        "  -n, --no-repair        only check, ask nothing\n"
        "  -y, --repair           repair without asking\n"
        "  -a, -p, --auto         repair without asking, and only if the volume was not closed\n"
        "                         (what fsck does when the system starts)\n"
        "  -f, --force            with -a: check it even if it was closed\n"
        "  -l, --list             list the damaged zones set aside and the files they touch\n"
        "      --scan             read every block in use; with -y, what fails is set aside and\n"
        "                         the files there are moved (what cannot be read becomes zeros)\n"
        "      --drop-unreadable  with -y: remove the names of files whose entry the medium cannot\n"
        "                         read (without it they stay: another drive may read them)\n"
        "  -s, --speed N          optical write speed: the fastest offered up to Nx\n"
        "      --key-file FILE    the passphrase of an encrypted medium (- for standard input)\n"
        "  -q, --quiet            print only the problems\n"
        "  -V, --version          print the version\n"
        "  -h, --help             this help\n"
        "\n"
        "Exit code: 0 no problems, 1 repaired, 4 problems left, 8 it could not be checked\n"
        "or repaired, 16 wrong usage.\n");
}

#ifdef _WIN32
/* Windows lets go of the volume: what its file system still had in memory is
 * written and the volume closed. false: something is open on it. */
static bool let_go(const char *path)
{
    int kind = UDF_WIN_IMAGE, err = 0;
    uint64_t bytes;
    unsigned kb;
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return true;                    /* (udf_check says what is wrong) */
    if (!udf_win_classify(fd, &kind, &bytes, &kb) && kind == UDF_WIN_BLOCK)
        err = udf_win_claim_disk(fd);
    else if (kind == UDF_WIN_OPTICAL)
        udf_win_lock_volume(fd);
    close(fd);
    return !err;
}
#endif

/* Where is this device or image mounted? NULL: nowhere we can see. */
static const char *mounted_on(const char *path)
{
    static char where[PATH_MAX + 64];
    struct stat st, ms;
    FILE *f;
    struct mntent *e;
    const char *res = NULL;
    if (stat(path, &st) < 0 || !(f = setmntent("/proc/self/mounts", "r")))
        return NULL;
    while (!res && (e = getmntent(f))) {
        bool same = !strcmp(e->mnt_fsname, path);
        if (!same && e->mnt_fsname[0] == '/' && !stat(e->mnt_fsname, &ms))
            same = S_ISBLK(st.st_mode) ? S_ISBLK(ms.st_mode) && ms.st_rdev == st.st_rdev
                                       : S_ISREG(ms.st_mode) && ms.st_dev == st.st_dev && ms.st_ino == st.st_ino;
        if (same) {
            snprintf(where, sizeof(where), "%s", e->mnt_dir);
            res = where;
        }
    }
    endmntent(f);
    return res;
}

static bool ask(const char *q)
{
    char a[16];
    fprintf(stderr, "%s [y/N] ", q);
    fflush(stderr);
    return fgets(a, sizeof(a), stdin) && (a[0] == 'y' || a[0] == 'Y' || a[0] == 's' || a[0] == 'S');
}

static void summary(const char *path, const udf_check_result_t *r)
{
    printf("%s: %u files, %u directories, ", path, r->files, r->dirs);
    if (!r->write_once)
        printf("%llu free blocks: ", (unsigned long long)r->free_blocks);
    if (!r->problems)
        printf("no problems\n");
    else
        printf("%u problem%s%s\n", r->problems, r->problems == 1 ? "" : "s",
               r->unfixable == r->problems ? ", none of which can be repaired"
               : r->unfixable ? ", some of which cannot be repaired" : "");
}

static int failed(const char *path, int err)
{
    fprintf(stderr, "fsck.udf26: %s: %s\n", path,
            err == -EINVAL ? "no UDF volume that this program knows" : strerror(-err));
    return EXIT_ERROR;
}

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        { "no-repair", no_argument, 0, 'n' }, { "repair", no_argument, 0, 'y' }, { "auto", no_argument, 0, 'a' },
        { "force", no_argument, 0, 'f' }, { "list", no_argument, 0, 'l' }, { "scan", no_argument, 0, 1001 },
        { "drop-unreadable", no_argument, 0, 1002 }, { "speed", required_argument, 0, 's' },
        { "key-file", required_argument, 0, 1003 }, { "quiet", no_argument, 0, 'q' },
        { "version", no_argument, 0, 'V' }, { "help", no_argument, 0, 'h' }, { 0, 0, 0, 0 },
    };
    udf_check_opts_t o = { 0 };
    bool no = false, yes = false, aut = false, force = false;
    const char *keyfile = NULL;
    int c;
    /* -C N: fsck(8)'s progress descriptor; -v, -r, -t: accepted, nothing to do */
    while ((c = getopt_long(argc, argv, "nyapflqs:C:vrVh", lo, NULL)) != -1) {
        switch (c) {
        case 'n': no = true; break;
        case 'y': yes = true; break;
        case 'a': case 'p': aut = true; break;
        case 'f': force = true; break;
        case 'l': o.list = true; break;
        case 'q': o.quiet = true; break;
        case 1001: o.scan = true; break;
        case 1002: o.drop_unreadable = true; break;
        case 1003: keyfile = optarg; break;
        case 's': {
            char *end;
            unsigned long v = strtoul(optarg, &end, 10);
            if (*end == 'x' || *end == 'X')
                end++;
            if (!*optarg || *end || !v || v > 100) {
                fprintf(stderr, "fsck.udf26: bad speed '%s'\n", optarg);
                return EXIT_USAGE;
            }
            udf_dev_write_speed_x = (unsigned)v;
            udf_dev_write_speed_auto = false;
            break;
        }
        case 'C': case 'v': case 'r': break;
        case 'V': printf("fsck.udf26 %s\n", UDF_VERSION); return EXIT_OK;
        case 'h': usage(stdout); return EXIT_OK;
        default: usage(stderr); return EXIT_USAGE;
        }
    }
    if (argc - optind != 1 || no + yes + aut > 1) {
        if (no + yes + aut > 1)
            fprintf(stderr, "fsck.udf26: only one of -n, -y and -a\n");
        else
            usage(stderr);
        return EXIT_USAGE;
    }
    const char *path = argv[optind];
    const char *at = mounted_on(path);
    if (at && !no) {
        fprintf(stderr, "fsck.udf26: %s is mounted on %s: unmount it first%s\n", path, at,
                yes || aut ? "" : " (or only look, with -n)");
        return EXIT_ERROR;
    }
    if (at)
        fprintf(stderr, "fsck.udf26: %s is mounted on %s: what is being written shows as problems\n", path, at);
#ifdef _WIN32
    if (!no && !let_go(path)) {
        fprintf(stderr, "fsck.udf26: %s is in use by Windows: close what is open on it (or only look, with -n)\n", path);
        return EXIT_ERROR;
    }
#endif
    if (udf_dev_unlock(path, keyfile)) {
        fprintf(stderr, "fsck.udf26: %s: %s\n", path, udf_dev_crypt_why());
        return EXIT_ERROR;
    }
    if (aut && !force) {
        int closed = udf_check_closed(path);
        if (closed > 0) {
            printf("%s: clean\n", path);
            return EXIT_OK;
        }
    }

    udf_check_result_t r;
    int tty = isatty(0) && isatty(2);
    o.progress = isatty(2) && !o.quiet;
    o.repair = yes || aut;
    int err = udf_check(path, &o, &r);
    if (err && !(o.repair && r.problems))
        return failed(path, err);
    if (!o.quiet || r.problems)
        summary(path, &r);
    if (!r.problems)
        return EXIT_OK;
    if (!o.repair) {
        if (no || !tty || r.unfixable == r.problems) {
            if (r.unfixable < r.problems)
                printf("repair it with: fsck.udf26 -y %s\n", path);
            return EXIT_LEFT;
        }
        fflush(stdout);
        if (!ask("Repair it?"))
            return EXIT_LEFT;
#ifdef _WIN32
        FILE *null = fopen("NUL", "w");             /* said already */
#else
        FILE *null = fopen("/dev/null", "w");
#endif
        o.repair = true;
        o.out = null;
        err = udf_check(path, &o, &r);
        o.out = NULL;
        if (null)
            fclose(null);
    }
    if (err) {
        fprintf(stderr, "fsck.udf26: the repairs were not recorded: %s\n", strerror(-err));
        return EXIT_ERROR;
    }
    if (!r.repaired)
        return EXIT_LEFT;
    /* read it again, from the medium */
    printf("repaired; checking again\n");
    fflush(stdout);
    bool left = r.left > 0;
    o.repair = o.scan = o.list = false;
    if ((err = udf_check(path, &o, &r)))
        return failed(path, err);
    summary(path, &r);
    return r.problems || left ? EXIT_LEFT : EXIT_REPAIRED;
}
