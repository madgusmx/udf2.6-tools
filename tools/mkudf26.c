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
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <mntent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "udf_bcache.h"
#include "udf_crypt.h"
#include "udf_dev.h"
#include "udf_mkfs.h"
#include "udf_surface.h"
#include "udf_vol.h"

#ifndef UDF_VERSION
#define UDF_VERSION "0.4.0"
#endif

/*
 * Encrypted media get 2048-byte blocks, as a disc has: the encryption unit
 * and the UDF block then agree, the kernel module (which maps 2048-byte
 * blocks) mounts them, and a disk loses nothing by it. Only a disk whose
 * sectors are larger (4096) gets its own size. Also a cryptsetup mapping
 * (dm-crypt), whose sectors are often 512.
 */
static uint32_t crypt_block_size(const char *path)
{
    struct stat st;
    int ss = 0, fd;
    if (stat(path, &st) || !S_ISBLK(st.st_mode))
        return 2048;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (ioctl(fd, BLKSSZGET, &ss) < 0)
            ss = 0;
        close(fd);
    }
    return ss > 2048 ? (uint32_t)ss : 2048;
}

static bool is_dm_crypt(const char *path)
{
    struct stat st;
    char sys[96], uuid[128] = "";
    FILE *f;
    if (stat(path, &st) || !S_ISBLK(st.st_mode))
        return false;
    snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u/dm/uuid", major(st.st_rdev), minor(st.st_rdev));
    f = fopen(sys, "r");
    if (!f)
        return false;
    if (!fgets(uuid, sizeof(uuid), f))
        uuid[0] = 0;
    fclose(f);
    return !strncmp(uuid, "CRYPT-", 6);
}

static void usage(FILE *f)
{
    fprintf(f,
        "Usage: mkudf26 [options] DEVICE|IMAGE [BLOCKS]\n"
        "Create an empty UDF file system on a disk, USB stick, memory card or image file.\n"
        "\n"
        "  -r, --udfrev REV       UDF revision: 2.01, 2.50 or 2.60 (default 2.60)\n"
        "  -b, --blocksize SIZE   logical block size: 512, 1024, 2048, 4096\n"
        "                         (default: the device's sector size; 2048 for images)\n"
        "  -l, -L, --label TEXT   volume label (default \"UDF Volume\"; -L as in other mkfs.*)\n"
        "  -d, --dup-metadata     2.50+: keep a separate copy of all metadata (mirror)\n"
        "  -m, --meta-blocks N    2.50+: metadata partition size in blocks (default ~0.1%%)\n"
        "  -s, --speed N          optical write speed: the fastest offered up to Nx\n"
        "                         (default: the slowest offered)\n"
        "      --improve[=N]      N steps (default 1) above the slowest speed offered\n"
        "      --save-speed       with no failed or wrong write, discs with the same media ID\n"
        "                         are written at this speed by themselves (udf26fs -o save_speed)\n"
        "  -w, --write-once       write-once layout (BD-R, DVD-R, DVD+R): a virtual partition\n"
        "                         and a VAT; every change is appended, nothing is rewritten\n"
        "  -S, --sparable         sparable partition (CD-RW, DVD-RW; what Windows uses there):\n"
        "                         spare packets that replace packets that fail to write\n"
        "      --spare-blocks N   size of the spare area (default 1024 blocks, 32 packets)\n"
        "  -u, --uid UID          owner of the root directory (default: unspecified)\n"
        "  -g, --gid GID          group of the root directory (default: unspecified)\n"
        "      --check            test-write the surface first and set damaged stretches aside\n"
        "                         (default on rewritable optical discs written in any order;\n"
        "                         a damaged end shortens the volume)\n"
        "      --no-check         do not test the surface\n"
        "  -e, --encrypt          encrypt the whole medium (LUKS2, AES-256-XTS, Argon2id); the UDF\n"
        "                         volume goes inside; asks for a passphrase. Opens with udf26fs,\n"
        "                         and with cryptsetup on any Linux. On an encrypted medium without\n"
        "                         --encrypt the volume is made again inside the same encryption\n"
        "      --plain            format without encryption even if the medium is encrypted:\n"
        "                         its encryption (and everything in it) is erased\n"
        "      --key-file FILE    the passphrase is the whole contents of FILE (- for standard input)\n"
        "      --low-entropy[=S]  FOR TESTS: wait at most S seconds (default 10) for the kernel to have\n"
        "                         enough randomness for the key; never use it for real data\n"
        "      --luks-sector N    encryption unit in bytes (default 2048, as the blocks of an encrypted\n"
        "                         medium; 4096 on a disk with 4096-byte sectors)\n"
        "      --argon-memory MB  memory of the passphrase derivation (default 1024, at most half\n"
        "                         of this machine's memory). The medium needs it to open: on a\n"
        "                         smaller machine it opens only slowly (from a file on disk), or\n"
        "                         with its volume key file (udf26-tools save-key). Below 64 MB a\n"
        "                         guessed passphrase costs less to try\n"
        "  -n, --dry-run          show the layout, write nothing\n"
        "      --full-format      a rewritable disc formatted whole first, the drive writing every\n"
        "                         block once (it can bring a worn disc back): BD-RE and DVD-RAM\n"
        "                         certified (hours), DVD+RW and DVD-RW written all over (up to\n"
        "                         2 hours), CD-RW in fixed packets (~20 min). Without it the\n"
        "                         quick format is used, as always\n"
        "  -f, --force            format even if the device is mounted (dangerous)\n"
        "      --noeject          a BD-RE with spare areas (removed: the driver verifies and sets\n"
        "                         damaged zones aside itself): never eject it afterwards, when the\n"
        "                         kernel cannot be made to read it anew (drives that throw the tray)\n"
        );
    fprintf(f,
        "      --w9x-compat       with -w: close the first session afterwards (the disc stays\n"
        "                         appendable): Windows 98 and ME fault on a write-once disc with\n"
        "                         no table of contents, which some drives give while its first\n"
        "                         session is open. Costs about 4 MB on a DVD+R, 180 MB on a DVD-R\n"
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

/* Test-write the surface (it is formatted afterwards: nothing is lost that
 * was not lost anyway). A damaged stretch at the very end shortens the
 * volume (o->blocks); the others are returned to be set aside. *full: the
 * medium's size when damage was found, else 0. */
static int surface(const char *path, udf_mkfs_opts_t *o, bool forced, bool quiet, udf_surface_range_t *r,
                   size_t max, size_t *n, uint64_t *full)
{
    udf_dev_t d;
    uint32_t bs = o->block_size ? o->block_size : 2048;
    if (udf_dev_open(&d, path, false, bs) < 0)
        return 0;                               /* udf_mkfs says why */
    bool any_order = d.have_mmc && !d.seq_grow && !d.write_once && d.mmc.erasable;
    if (!forced && !any_order) {
        udf_dev_close(&d);
        return 0;
    }
    uint64_t blocks = o->blocks && o->blocks < d.total_blocks ? o->blocks : d.total_blocks;
    uint64_t unit = udf_dev_skip_unit(&d);
    if (!quiet)
        fprintf(stderr, "mkudf26: checking the surface (a test write every %llu MB; Ctrl-C stops it)\n",
                (unsigned long long)(4 * unit * bs >> 20));
    int err = udf_surface_check(&d, blocks, r, max, n, !quiet);
    udf_dev_close(&d);
    if (err) {
        fprintf(stderr, "mkudf26: surface check failed: %s; format without it with --no-check\n",
                err == -E2BIG ? "too many damaged stretches" : strerror(-err));
        return -1;
    }
    if (!*n)
        return 0;
    *full = blocks;
    if (r[0].start < 2 * unit) {
        fprintf(stderr, "mkudf26: the disc is damaged at its start (blocks %llu-%llu), where the volume begins:"
                " it cannot be used\n", (unsigned long long)r[0].start,
                (unsigned long long)(r[0].start + r[0].len - 1));
        return -1;
    }
    udf_surface_range_t *last = &r[*n - 1];
    if (last->start + last->len + 2 * unit > blocks) {
        /* the end anchors live there: the volume ends before the damage */
        o->blocks = last->start;
        (*n)--;
        if (!quiet)
            fprintf(stderr, "mkudf26: the end of the disc is damaged: the volume ends at block %llu\n",
                    (unsigned long long)o->blocks);
    }
    return 0;
}

static const char *size_str(char *b, uint64_t bytes)
{
    if (bytes >= 1000000000ull)
        snprintf(b, 32, "%.2f GB", (double)bytes / 1e9);
    else
        snprintf(b, 32, "%llu MB", (unsigned long long)(bytes >> 20));
    return b;
}

static bool overlaps(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    return blen && a < b + blen && b < a + alen;
}

/* Record the damaged stretches in the new volume ("*UDF Non-Allocatable
 * Space": every UDF implementation leaves that space alone). */
static int set_aside(const char *path, const udf_mkfs_layout_t *L, const udf_surface_range_t *r, size_t n)
{
    uint64_t ps = L->part_start;
    for (size_t i = 0; i < n; i++) {
        /* the volume's own structures must not fall there */
        if (overlaps(r[i].start, r[i].len, ps, L->sbd_blocks) || overlaps(r[i].start, r[i].len, L->mvds, 16) ||
            overlaps(r[i].start, r[i].len, L->rvds, 16) || overlaps(r[i].start, r[i].len, L->lvid, 1) ||
            overlaps(r[i].start, r[i].len, ps + L->meta_start, L->meta_len) ||
            overlaps(r[i].start, r[i].len, ps + L->mirror_start, L->mirror_start ? L->meta_len : 0) ||
            overlaps(r[i].start, r[i].len, ps + L->fsd_lbn, 2)) {
            fprintf(stderr, "mkudf26: the damage at blocks %llu-%llu falls on the volume's own structures;"
                    " give a smaller size (BLOCKS) to end the volume before it\n", (unsigned long long)r[i].start,
                    (unsigned long long)(r[i].start + r[i].len - 1));
            return -1;
        }
    }
    udf_vol_options_t vo = { 0 };
    udf_vol_t *v;
    int err = udf_vol_open(path, &vo, &v);
    if (err) {
        fprintf(stderr, "mkudf26: cannot open the new volume to set the damage aside: %s\n", strerror(-err));
        return -1;
    }
    for (size_t i = 0; i < n && !err; i++)
        err = udf_vol_add_damaged(v, r[i].start, r[i].len);
    if (!err)
        err = udf_bc_sync(v->bc);
    int e2 = udf_vol_close(v);
    if (err || e2) {
        fprintf(stderr, "mkudf26: cannot record the damaged stretches: %s\n", strerror(-(err ? err : e2)));
        return -1;
    }
    return 0;
}

/* a BD-RE whose spare areas were removed: eject it (or, with --noeject,
 * make the kernel read it anew) once mkudf26 is done with it, also on error */
static bool g_noeject;
static bool g_w9x;                              /* --w9x-compat */
static bool g_full_format;                      /* --full-format */

/* Write-once, --w9x-compat: the first session closed, so that the disc has a table of contents. */
static int close_first_session(const char *path, bool quiet)
{
    int fd = open(path, O_RDWR | O_NONBLOCK);
    udf_mmc_info_t m;
    uint8_t sk[3] = { 0 };
    int err;

    if (fd < 0) {
        fprintf(stderr, "mkudf26: %s: %s\n", path, strerror(errno));
        return 1;
    }
    err = udf_mmc_probe(fd, &m);
    if (!err && m.write_once && m.nwa_valid && m.next_writable != m.track_start) {
        if (!quiet) {
            printf("%s: closing the first session (for Windows 98 and ME)...\n", path);
            fflush(stdout);
        }
        err = udf_mmc_close_track_session(fd, m.track, sk);
    }
    close(fd);
    if (err) {
        fprintf(stderr, "mkudf26: %s: the first session cannot be closed: %s (drive sense %02X/%02X/%02X);\n"
                "  the volume is made, and udf-drive --close closes it later\n", path, strerror(-err), sk[0], sk[1], sk[2]);
        return 1;
    }
    return 0;
}
#if !defined(UDF_MKUDF26_ENTRY) || defined(__DJGPP__)
static const char *g_spare_path;
static void spare_done(void)
{
    udf_dev_spare_done(g_spare_path, "mkudf26", g_noeject);
}
#endif

/* The Android app runs this same program as a function (UDF_MKUDF26_ENTRY names it): it
 * then leaves the process alone at the end, and the next mount reads the disc anew. */
#ifdef UDF_MKUDF26_ENTRY
#define main UDF_MKUDF26_ENTRY
int main(int argc, char **argv);
#endif
int main(int argc, char **argv)
{
    static const struct option lo[] = {
        { "udfrev", required_argument, 0, 'r' }, { "blocksize", required_argument, 0, 'b' },
        { "label", required_argument, 0, 'l' }, { "dup-metadata", no_argument, 0, 'd' },
        { "meta-blocks", required_argument, 0, 'm' }, { "uid", required_argument, 0, 'u' },
        { "gid", required_argument, 0, 'g' }, { "dry-run", no_argument, 0, 'n' },
        { "write-once", no_argument, 0, 'w' }, { "speed", required_argument, 0, 's' },
        { "improve", optional_argument, 0, 'I' }, { "save-speed", no_argument, 0, 2002 },
        { "sparable", no_argument, 0, 'S' }, { "spare-blocks", required_argument, 0, 'P' },
        { "check", no_argument, 0, 'C' }, { "no-check", no_argument, 0, 'N' },
        { "encrypt", no_argument, 0, 'e' }, { "plain", no_argument, 0, 'p' }, { "key-file", required_argument, 0, 'K' }, { "low-entropy", optional_argument, 0, 2001 },
        { "luks-sector", required_argument, 0, 1001 }, { "argon-memory", required_argument, 0, 'M' },
        { "force", no_argument, 0, 'f' }, { "quiet", no_argument, 0, 'q' },
        { "noeject", no_argument, 0, 1002 }, { "w9x-compat", no_argument, 0, 1003 },
        { "full-format", no_argument, 0, 1004 },
        { "version", no_argument, 0, 'V' }, { "help", no_argument, 0, 'h' }, { 0, 0, 0, 0 },
    };
    udf_mkfs_opts_t o = { .udf_rev = 0x0260, .uid = UINT32_MAX, .gid = UINT32_MAX };
    bool force = false, quiet = false, encrypt = false, plain = false;
    const char *keyfile = NULL;
    udf_luks2_params_t lp = { 0 };
    int check = -1;                             /* -1: on optical discs written in any order */
    uint64_t v;
    int c;
    while ((c = getopt_long(argc, argv, "r:b:l:L:dm:u:g:nws:SfqVhe", lo, NULL)) != -1) {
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
        case 'l': case 'L': o.label = optarg; break;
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
        case 'e': encrypt = true; break;
        case 2002: udf_dev_save_speed = true; break;
        case 2001: udf_crypt_random_wait_s = optarg ? atoi(optarg) : 10; break;
        case 'p': plain = true; break;
        case 'K': keyfile = optarg; break;
        case 1002:
            g_noeject = true;
            break;
        case 1003:
            g_w9x = true;
            break;
        case 1004:
            g_full_format = true;
            break;
        case 1001:
            if (parse_u64(optarg, &v) < 0 || v < 512 || v > 4096 || (v & (v - 1))) {
                fprintf(stderr, "mkudf26: bad encryption unit '%s' (512, 1024, 2048 or 4096)\n", optarg);
                return 2;
            }
            lp.sector_size = (uint32_t)v;
            break;
        case 'M':
            if (parse_u64(optarg, &v) < 0 || v < 1 || v > 4096) {
                fprintf(stderr, "mkudf26: bad memory '%s' (1 to 4096 MB)\n", optarg);
                return 2;
            }
            if (v < 64)
                fprintf(stderr, "mkudf26: note: with %u MB a guessed passphrase costs less to try than "
                        "with 64 MB or more: choose a long one\n", (unsigned)v);
            lp.argon_memory_kib = (uint32_t)(v * 1024);
            break;
        case 'C': check = 1; break;
        case 'N': check = 0; break;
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
    char mnt[PATH_MAX + 64];
    if (!force && !o.dry_run && udf_dev_mounted_on(path, 1, mnt, sizeof(mnt))) {
        fprintf(stderr, "mkudf26: %s is mounted on %s; unmount it first\n", path, mnt);
        return 1;
    }

    if (!o.block_size && !plain && !o.dry_run &&
        (encrypt || is_dm_crypt(path) || (!o.create && udf_dev_is_encrypted(path) == 1)))
        o.block_size = crypt_block_size(path);
    if (plain && !encrypt && !o.dry_run && !o.create && udf_dev_is_encrypted(path) == 1) {
        /* both LUKS2 header copies live in the first 32 KiB: zeros there */
        udf_dev_t d;
        uint32_t bs = o.block_size ? o.block_size : 2048;
        udf_dev_set_raw(true);
        int e = udf_dev_open(&d, path, false, bs);
        udf_dev_set_raw(false);
        uint8_t *z = calloc(32768 / bs ? 32768 / bs : 1, bs);
        if (!e && z)
            e = udf_dev_write(&d, 0, 32768 / bs ? 32768 / bs : 1, z);
        if (!e)
            e = udf_dev_sync(&d);
        free(z);
        if (d.fd >= 0)
            udf_dev_close(&d);
        if (e) {
            fprintf(stderr, "mkudf26: cannot erase the encryption of %s: %s\n", path, strerror(-e));
            return 1;
        }
        if (!quiet)
            fprintf(stderr, "mkudf26: %s: encryption erased\n", path);
    }
    if (encrypt && o.dry_run) {
        fprintf(stderr, "mkudf26: --encrypt does not go with --dry-run\n");
        return 2;
    }
    char pass[1024];
    int plen = -1;
    if (encrypt) {
        plen = udf_crypt_read_pass(keyfile, "New passphrase for the medium: ", 1, pass, sizeof(pass));
        if (plen == -EAGAIN) {
            fprintf(stderr, "mkudf26: the passphrases differ\n");
            return 1;
        }
        if (plen <= 0) {
            fprintf(stderr, "mkudf26: no passphrase%s%s\n", plen < 0 ? ": " : " (empty)", plen < 0 ? strerror(-plen) : "");
            return 1;
        }
        udf_dev_set_passphrase(pass, (size_t)plen);
        udf_crypt_wipe(pass, sizeof(pass));
        if (o.create) {                 /* an image to make: BLOCKS is its whole size, header included */
            uint32_t bs = o.block_size ? o.block_size : 2048;
            int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd < 0 || ftruncate(fd, (off_t)(o.blocks * bs)) < 0) {
                fprintf(stderr, "mkudf26: %s: cannot make the image: %s\n", path, strerror(errno));
                return 1;
            }
            close(fd);
            o.create = false;
            o.blocks = 0;
        }
    }

    if (g_w9x && !o.write_once) {
        fprintf(stderr, "mkudf26: --w9x-compat is for write-once discs (with -w)\n");
        return 2;
    }
    if (g_full_format && (o.write_once || o.create)) {
        fprintf(stderr, "mkudf26: --full-format is for rewritable discs (not with -w, nor for an image)\n");
        return 2;
    }
    if (!o.dry_run && !o.create && !o.write_once) {
        int r = g_full_format ? udf_dev_format_full(path, "mkudf26") : udf_dev_remove_spare(path, "mkudf26");
        if (r < 0)
            return 1;
#if !defined(UDF_MKUDF26_ENTRY) || defined(__DJGPP__)   /* (MS-DOS: the program ends with the command) */
        if (r > 0) {
            g_spare_path = path;
            atexit(spare_done);
        }
#endif
    }

    udf_surface_range_t dmg[64];
    size_t ndmg = 0;
    uint64_t full = 0;
    udf_dev_set_raw(encrypt);           /* a new encryption: test the bare disc */
    if (check && !o.dry_run && !o.create && !o.write_once && surface(path, &o, check > 0, quiet, dmg, 64, &ndmg, &full))
        return 1;
    udf_dev_set_raw(false);

    if (encrypt) {
        uint64_t off = 0;
        uint32_t bs = o.block_size ? o.block_size : 2048;
        if (!quiet)
            fprintf(stderr, "mkudf26: writing the encryption header (deriving the key takes a few seconds)\n");
        if (udf_dev_encrypt(path, bs, &lp, &off)) {
            fprintf(stderr, "mkudf26: cannot encrypt %s: %s\n", path, udf_dev_crypt_why());
            return 1;
        }
        /* the surface check counted blocks of the bare disc */
        for (size_t i = 0; i < ndmg; i++) {
            if (dmg[i].start < off) {
                fprintf(stderr, "mkudf26: the disc is damaged in its first %llu blocks, where the encryption"
                        " header goes: it cannot be encrypted\n", (unsigned long long)off);
                return 1;
            }
            dmg[i].start -= off;
        }
        if (o.blocks)
            o.blocks = o.blocks > off ? o.blocks - off : 0;
    } else if (!o.create && !o.dry_run && udf_dev_is_encrypted(path) == 1) {
        if (udf_dev_unlock(path, keyfile)) {
            fprintf(stderr, "mkudf26: %s: %s\n", path, udf_dev_crypt_why());
            return 1;
        }
        if (!quiet)
            fprintf(stderr, "mkudf26: %s is encrypted: the volume is made inside the same encryption\n", path);
    }

    udf_mkfs_layout_t L;
    int err = udf_mkfs(path, &o, &L);
    if (err) {
        if (udf_dev_crypt_why()[0])
            fprintf(stderr, "mkudf26: %s\n", udf_dev_crypt_why());
        return 1;
    }
    if (ndmg && set_aside(path, &L, dmg, ndmg))
        return 1;
    if (g_w9x && L.write_once && !o.dry_run && close_first_session(path, quiet))
        return 1;
    if (!quiet) {
        bool meta = o.udf_rev >= 0x0250;
        printf("%s UDF %x.%02x on %s: %llu blocks of %u bytes (%.1f MiB)\n",
               o.dry_run ? "Would create" : "Created", o.udf_rev >> 8, o.udf_rev & 0xFF, path,
               (unsigned long long)L.blocks, L.bs, (double)L.blocks * L.bs / 1048576.0);
        if (encrypt)
            printf("  encrypted           LUKS2 (aes-xts-plain64, Argon2id): the volume above is inside it;\n"
                   "                      also opens with cryptsetup open %s NAME\n", path);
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
                   "  other systems and drives may take it for an unfinished sequential disc until\n"
                   "  its session is closed: udf-drive --close %s (or udf26fs -o close)\n", path);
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
    if (full && !quiet) {
        uint64_t z = 0;
        char sa[32], sb[32];
        for (size_t i = 0; i < ndmg; i++)
            z += dmg[i].len;
        char sz[32];
        printf("WARNING: this disc is damaged: %s%s%s; %s of %s remain usable.\n",
               z ? size_str(sz, z * L.bs) : "", z ? " set aside" : "",
               L.blocks < full ? (z ? ", and the volume ends before its damaged end" : "the volume ends before its damaged end") : "",
               size_str(sa, (L.blocks - z) * L.bs), size_str(sb, full * L.bs));
    }
    return 0;
}
