/*
 * mkudf26 - Create a UDF 2.01 / 2.50 / 2.60 file system
 *
 * Named mkudf26 so it never collides with mkudffs (udftools) or other mkudf
 * programs in distributions.
 *
 *   mkudf26 [options] DEVICE|IMAGE [BLOCKS]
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
#include <sys/sysmacros.h>

#include "udf_dev.h"
#include "udf_mkfs.h"

#ifndef UDF_VERSION
#define UDF_VERSION "0.3.0-dev"
#endif

static void usage(FILE *f)
{
    fprintf(f,
        "Usage: mkudf26 [options] DEVICE|IMAGE [BLOCKS]\n"
        "Create an empty UDF file system on a disk, USB stick, memory card or image file.\n"
        "\n"
        "  -r, --udfrev REV       UDF revision: 2.01, 2.50 or 2.60 (default 2.60)\n"
        "  -b, --blocksize SIZE   logical block size: 512, 1024, 2048, 4096\n"
        "                         (default: the device's sector size; 2048 for images)\n"
        "  -l, --label TEXT       volume label (default \"UDF Volume\")\n"
        "  -d, --dup-metadata     2.50+: keep a separate copy of all metadata (mirror)\n"
        "  -m, --meta-blocks N    2.50+: metadata partition size in blocks (default ~0.1%%)\n"
        "  -s, --speed N          optical write speed: the fastest offered up to Nx\n"
        "                         (default: the slowest offered, at most 4x on DVD and BD)\n"
        "      --improve[=N]      N steps (default 1) above the slowest speed offered\n"
        "  -w, --write-once       write-once layout (BD-R, DVD-R, DVD+R): a virtual partition\n"
        "                         and a VAT; every change is appended, nothing is rewritten\n"
        "  -S, --sparable         sparable partition (CD-RW, DVD-RW; what Windows uses there):\n"
        "                         spare packets that replace packets that fail to write\n"
        "      --spare-blocks N   size of the spare area (default 1024 blocks, 32 packets)\n"
        "  -u, --uid UID          owner of the root directory (default: unspecified)\n"
        "  -g, --gid GID          group of the root directory (default: unspecified)\n"
        "  -n, --dry-run          show the layout, write nothing\n"
        "  -f, --force            format even if the device is mounted (dangerous)\n"
        "  -q, --quiet            print nothing but errors\n"
        "  -V, --version          print the version\n"
        "  -h, --help             this help\n"
        "\n"
        "BLOCKS: size of the file system; for an IMAGE that does not exist yet (or a\n"
        "regular file) the image is created or resized to BLOCKS blocks.\n");
}

static int parse_rev(const char *s, uint16_t *rev)
{
    if (!strcmp(s, "2.01") || !strcmp(s, "201") || !strcasecmp(s, "0x0201"))
        *rev = 0x0201;
    else if (!strcmp(s, "2.50") || !strcmp(s, "2.5") || !strcmp(s, "250") || !strcasecmp(s, "0x0250"))
        *rev = 0x0250;
    else if (!strcmp(s, "2.60") || !strcmp(s, "2.6") || !strcmp(s, "260") || !strcasecmp(s, "0x0260"))
        *rev = 0x0260;
    else
        return -1;
    return 0;
}

static int parse_u64(const char *s, uint64_t *v)
{
    char *end;
    errno = 0;
    unsigned long long x = strtoull(s, &end, 0);
    if (errno || end == s || *end || s[0] == '-')
        return -1;
    *v = x;
    return 0;
}

/* Is the block device `path` (or a partition of it) mounted? */
static const char *mounted_on(const char *path)
{
    static char where[PATH_MAX];
    struct stat st, ms;
    if (stat(path, &st) < 0 || !S_ISBLK(st.st_mode))
        return NULL;
    FILE *f = setmntent("/proc/self/mounts", "r");
    if (!f)
        return NULL;
    struct mntent *e;
    const char *res = NULL;
    while ((e = getmntent(f))) {
        if (stat(e->mnt_fsname, &ms) == 0 && S_ISBLK(ms.st_mode) &&
            (ms.st_rdev == st.st_rdev ||
             (major(ms.st_rdev) == major(st.st_rdev) && minor(st.st_rdev) % 16 == 0 &&
              minor(ms.st_rdev) / 16 == minor(st.st_rdev) / 16))) {
            snprintf(where, sizeof(where), "%s (%s)", e->mnt_dir, e->mnt_fsname);
            res = where;
            break;
        }
    }
    endmntent(f);
    return res;
}

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        { "udfrev", required_argument, 0, 'r' }, { "blocksize", required_argument, 0, 'b' },
        { "label", required_argument, 0, 'l' }, { "dup-metadata", no_argument, 0, 'd' },
        { "meta-blocks", required_argument, 0, 'm' }, { "uid", required_argument, 0, 'u' },
        { "gid", required_argument, 0, 'g' }, { "dry-run", no_argument, 0, 'n' },
        { "write-once", no_argument, 0, 'w' }, { "speed", required_argument, 0, 's' },
        { "improve", optional_argument, 0, 'I' },
        { "sparable", no_argument, 0, 'S' }, { "spare-blocks", required_argument, 0, 'P' },
        { "force", no_argument, 0, 'f' }, { "quiet", no_argument, 0, 'q' },
        { "version", no_argument, 0, 'V' }, { "help", no_argument, 0, 'h' }, { 0, 0, 0, 0 },
    };
    udf_mkfs_opts_t o = { .udf_rev = 0x0260, .uid = UINT32_MAX, .gid = UINT32_MAX };
    bool force = false, quiet = false;
    uint64_t v;
    int c;
    while ((c = getopt_long(argc, argv, "r:b:l:dm:u:g:nws:SfqVh", lo, NULL)) != -1) {
        switch (c) {
        case 'r':
            if (parse_rev(optarg, &o.udf_rev) < 0) {
                fprintf(stderr, "mkudf26: unsupported UDF revision '%s' (2.01, 2.50, 2.60)\n", optarg);
                return 2;
            }
            break;
        case 'b':
            if (parse_u64(optarg, &v) < 0 || v > 4096) {
                fprintf(stderr, "mkudf26: bad block size '%s'\n", optarg);
                return 2;
            }
            o.block_size = (uint32_t)v;
            break;
        case 'l': o.label = optarg; break;
        case 'd': o.dup_metadata = true; break;
        case 'm':
            if (parse_u64(optarg, &v) < 0 || v > UINT32_MAX) {
                fprintf(stderr, "mkudf26: bad metadata size '%s'\n", optarg);
                return 2;
            }
            o.meta_blocks = (uint32_t)v;
            break;
        case 'u':
        case 'g':
            if (parse_u64(optarg, &v) < 0 || v > UINT32_MAX) {
                fprintf(stderr, "mkudf26: bad id '%s'\n", optarg);
                return 2;
            }
            *(c == 'u' ? &o.uid : &o.gid) = (uint32_t)v;
            break;
        case 'n': o.dry_run = true; break;
        case 'w': o.write_once = true; break;
        case 'S': o.sparable = true; break;
        case 'P':
            if (parse_u64(optarg, &v) < 0 || v < 32 || v > (1u << 21)) {
                fprintf(stderr, "mkudf26: bad spare area size '%s'\n", optarg);
                return 2;
            }
            o.spare_blocks = (uint32_t)v;
            o.sparable = true;
            break;
        case 's':
            if (parse_u64(optarg, &v) < 0 || v > 64) {
                fprintf(stderr, "mkudf26: bad speed '%s'\n", optarg);
                return 2;
            }
            udf_dev_write_speed_x = (unsigned)v;
            udf_dev_write_speed_auto = false;
            break;
        case 'I':
            if (optarg && (parse_u64(optarg, &v) < 0 || v < 1 || v > 15)) {
                fprintf(stderr, "mkudf26: bad --improve '%s' (1-15)\n", optarg);
                return 2;
            }
            udf_dev_write_speed_improve = optarg ? (unsigned)v : 1;
            break;
        case 'f': force = true; break;
        case 'q': quiet = true; break;
        case 'V': printf("mkudf26 %s\n", UDF_VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind >= argc || argc - optind > 2) {
        usage(stderr);
        return 2;
    }
    const char *path = argv[optind];
    if (argc - optind == 2) {
        if (parse_u64(argv[optind + 1], &o.blocks) < 0 || !o.blocks) {
            fprintf(stderr, "mkudf26: bad block count '%s'\n", argv[optind + 1]);
            return 2;
        }
        struct stat st;
        o.create = stat(path, &st) < 0 ? errno == ENOENT : S_ISREG(st.st_mode);
    }
    if ((o.dup_metadata || o.meta_blocks) && o.udf_rev < 0x0250) {
        fprintf(stderr, "mkudf26: --dup-metadata and --meta-blocks need UDF 2.50 or later\n");
        return 2;
    }
    const char *mnt = mounted_on(path);
    if (mnt && !force && !o.dry_run) {
        fprintf(stderr, "mkudf26: %s is mounted on %s; unmount it first\n", path, mnt);
        return 1;
    }

    udf_mkfs_layout_t L;
    int err = udf_mkfs(path, &o, &L);
    if (err)
        return 1;
    if (!quiet) {
        bool meta = o.udf_rev >= 0x0250;
        printf("%s UDF %x.%02x on %s: %llu blocks of %u bytes (%.1f MiB)\n",
               o.dry_run ? "Would create" : "Created", o.udf_rev >> 8, o.udf_rev & 0xFF, path,
               (unsigned long long)L.blocks, L.bs, (double)L.blocks * L.bs / 1048576.0);
        if (L.write_once) {
            printf("  volume descriptors  main %u, reserve %u, integrity %u, anchor 256\n", L.mvds, L.rvds,
                   L.lvid);
            printf("  write-once          partition blocks %u..%u (%u), virtual partition + VAT;\n"
                   "                      %llu blocks written, the rest is appended as it is used\n",
                   L.part_start, L.part_start + L.part_len - 1, L.part_len, (unsigned long long)L.written);
            return 0;
        }
        printf("  volume descriptors  main %u, reserve %u, integrity %u, anchors 256 and %u\n",
               L.mvds, L.rvds, L.lvid, L.anchor2);
        if (L.open_end)
            printf("  medium written in order (quick-formatted DVD-RW): it fills as it is used;\n"
                   "  other systems read it once it is written to the end\n");
        if (L.sparable)
            printf("  sparable            %u spare packets of 32 blocks at %u; sparing tables at %u and %u\n",
                   L.spare_blocks / 32, L.spare_start, L.stable_loc[0], L.stable_loc[1]);
        printf("  partition           blocks %u..%u (%u), space bitmap %u blocks\n", L.part_start,
               L.part_start + L.part_len - 1, L.part_len, L.sbd_blocks);
        if (meta)
            printf("  metadata partition  %u blocks at %u, file %u, mirror %u%s, bitmap %u%s\n",
                   L.meta_len, L.meta_start, L.meta_fe, L.mirror_fe,
                   o.dup_metadata ? " (separate copy)" : "", L.bitmap_fe,
                   L.bitmap_data_blocks ? "" : " (embedded)");
        printf("  free                %u blocks (%.1f MiB)%s\n", L.phys_free,
               (double)L.phys_free * L.bs / 1048576.0, meta ? "" : "");
        if (meta)
            printf("  free metadata       %u blocks\n", L.meta_free);
    }
    return 0;
}
