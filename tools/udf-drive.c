/*
 * udf-drive.c - Show what the driver learns from an optical drive: profile,
 * formatting, track 1, and the write unit it will use.
 *
 *   udf-drive /dev/sr0
 *   udf-drive --close /dev/sr0
 *   udf-drive --reopen /dev/sr0
 *   udf-drive --reread /dev/sr0      (make the kernel read the disc anew: size, blocks)
 *   udf-drive --noeject --format /dev/sr0
 *                                    (BD-RE with spare areas: after removing them the
 *                                     kernel is made to read the disc anew; when it cannot
 *                                     be (not root) the disc is ejected, to be put back,
 *                                     unless --noeject: drives that throw the tray, tests)
 *   udf-drive --blank /dev/sr0       (CD-RW: erase, seconds)
 *   udf-drive --format /dev/sr0      (CD-RW: format in fixed packets, ~20 min;
 *                                     BD-RE: format 31h, the whole capacity without
 *                                     spare areas, quick)
 *   udf-drive --format-full /dev/sr0 (BD-RE, DVD-RAM: certified format 00h, hours; the
 *                                     BD-RE then without spare areas. DVD+RW: 26h until
 *                                     the drive has written it all. CD-RW: as --format.
 *                                     DVD-RW: full format to restricted overwrite;
 *                                     the laser writes the whole disc once, ~15-30 min.
 *                                     Afterwards every block can be rewritten in any
 *                                     order, so damaged areas that appear later can be
 *                                     stepped over; mkudf26 then never formats again.
 *                                     An old disc may fail at the end and still come out
 *                                     fully formatted: it says so, and mkudf26 then tests
 *                                     the surface and sets damaged stretches aside)
 *
 * A DVD-RW quick-formatted to restricted overwrite is written in order, and
 * while it is open the drive reports no readable capacity: only udf26fs
 * reads it. --close closes the session: the drive completes the disc (a
 * short one is padded to the minimum size, about 127 MB, which takes a
 * minute) and every system reads it. --reopen makes a closed disc writable
 * again (quick grow, seconds); udf26fs does it by itself when it mounts a
 * closed disc read-write. Nothing written is lost either way.
 *
 * A CD-RW is written either like a CD-R (blank it, then mkudf26 makes a
 * write-once volume: every change is appended) or, formatted in fixed
 * packets with --format (a full format; the drive offers no quick one),
 * in place like a DVD-RW. --blank and --format ERASE the disc.
 *
 * A BD-RE formatted with spare areas (most come so from the factory) has
 * the drive verify every write itself, at half the speed, on top of the
 * driver's own verification; udf-drive says so, and --format removes them.
 *
 * After every action that changes what the disc holds (--format,
 * --format-full, --blank, --close, --reopen) the kernel still has the old
 * size, and after a format 31h the blocks are no longer where they were (a
 * BD-RE DL kept a spare area in the middle of each layer): the kernel's
 * udf, the udf26 module, blkid and the page cache would use the old
 * geometry, and what they write is lost once the disc is read again.
 * udf-drive then removes the SCSI device and scans its host again (no
 * eject: some USB drives throw the tray), which makes the kernel read the
 * disc anew; without root it says what to do.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include "udf_dev.h"
#include "udf_mmc.h"

static bool mounted(const char *path)
{
    char where[PATH_MAX + 64];
    if (!udf_dev_mounted_on(path, 1, where, sizeof(where)))
        return false;
    fprintf(stderr, "udf-drive: %s is in use: %s\n", path, where);
    return true;
}

static bool noeject;                            /* --noeject: drives that throw the tray, tests */
static bool reread_done;                        /* the action took care of the kernel's view */
#define sr_name udf_dev_sr_name

/* make the kernel read the disc anew: remove the SCSI device, scan its host */
static void kernel_reread(const char *path)
{
    uint64_t bytes = 0;
    unsigned host = 0;
    int err = udf_dev_kernel_reread(path, &bytes, &host);
    if (!err)
        printf("  the kernel read the disc anew (%s): %llu bytes\n", path, (unsigned long long)bytes);
    else if (err == -EACCES && access("/sys/block", F_OK))     /* Linux 2.4 */
        printf("  the kernel still has the old size and the old blocks: before anything else reads or\n"
               "  writes the disc, as root, remove the drive and add it again in /proc/scsi/scsi\n"
               "  (scsi remove-single-device, then add-single-device), or take the disc out and put it back\n");
    else if (err == -EACCES)
        printf("  the kernel still has the old size and the old blocks: before anything else reads or\n"
               "  writes the disc, as root: echo 1 > /sys/block/%s/device/delete; "
               "echo '- - -' > /sys/class/scsi_host/host%u/scan\n"
               "  (or take the disc out and put it back)\n", sr_name(path), host);
    else
        printf("  (the kernel may still have the old size: take the disc out and put it back)\n");
}

static double mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* O_RDWR, or O_RDONLY where the kernel refuses it for the medium (Linux 2.4 with a CD-R, a
 * DVD-RW in restricted overwrite): the drive's commands need only an open descriptor. */
static int open_drive(const char *path)
{
    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0 && (errno == EROFS || errno == EACCES))
        fd = open(path, O_RDONLY | O_NONBLOCK);
    return fd;
}

static int close_or_reopen(const char *path, bool do_close)
{
    int fd = open_drive(path);
    if (fd < 0) {
        fprintf(stderr, "udf-drive: %s: %s\n", path, strerror(errno));
        return 1;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    if (!err && m.write_once && do_close) {
        /* DVD-R, DVD+R, BD-R: close the open track and the session */
        if (!m.nwa_valid || m.next_writable == m.track_start) {
            printf("%s: nothing to close (the open track is empty)\n", path);
            close(fd);
            return 0;
        }
        uint8_t sk[3] = { 0 };
        double t0 = mono();
        printf("%s: closing track %u and the session...\n", path, m.track);
        fflush(stdout);
        err = udf_mmc_close_track_session(fd, m.track, sk);
        close(fd);
        if (err) {
            fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path, strerror(-err),
                    sk[0], sk[1], sk[2]);
            return 1;
        }
        printf("%s: closed in %.0f s; the disc stays appendable\n", path, mono() - t0);
        return 0;
    }
    if (err || m.profile != MMC_PROF_DVD_RW_RO) {
        fprintf(stderr, "udf-drive: %s: not a DVD-RW in restricted overwrite%s\n", path,
                do_close ? " nor a write-once disc" : "");
        close(fd);
        return 1;
    }
    if (do_close && m.disc_status == 2) {
        printf("%s: already closed\n", path);
        close(fd);
        return 0;
    }
    if (!do_close && m.disc_status != 2) {
        printf("%s: already open for writing\n", path);
        close(fd);
        return 0;
    }
    if (m.fully_formatted) {
        printf("%s: fully formatted: written in any order, nothing to %s\n", path, do_close ? "close" : "reopen");
        close(fd);
        return 0;
    }
    if (!do_close && !m.quick_grow) {
        fprintf(stderr, "udf-drive: %s: the drive offers no quick grow (format 13h) for this disc\n", path);
        close(fd);
        return 1;
    }
    uint8_t sk[3] = { 0 };
    double t0 = mono();
    printf("%s: %s...\n", path, do_close ? "closing the session" : "reopening (quick grow)");
    fflush(stdout);
    err = do_close ? udf_mmc_close_session(fd, sk) : udf_mmc_quick_grow(fd, sk);
    close(fd);
    if (err) {
        fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path, strerror(-err), sk[0],
                sk[1], sk[2]);
        return 1;
    }
    printf("%s: %s in %.0f s\n", path, do_close ? "closed" : "reopened", mono() - t0);
    return 0;
}

/* One line rewritten in place while the drive works (only at a terminal) */
static double wait_t0;
static bool wait_shown;

static void show_wait(int done)
{
    int s = (int)(mono() - wait_t0);
    if (s < 2)
        return;
    if (done > 0) {
        int left = (int)(s * (65536.0 - done) / done);
        printf("\r  %3d%%  %d:%02d", done * 100 / 65536, s / 60, s % 60);
        if (s >= 10 && done >= 655)
            printf(", about %d:%02d left", left / 60, left % 60);
    } else {
        printf("\r  working  %d:%02d", s / 60, s % 60);
    }
    printf("        ");
    fflush(stdout);
    wait_shown = true;
}

static void wait_begin(void)
{
    wait_t0 = mono();
    wait_shown = false;
    udf_mmc_on_wait = isatty(1) ? show_wait : NULL;
}

static void wait_end(void)
{
    udf_mmc_on_wait = NULL;
    if (wait_shown)
        printf("\r%50s\r", "");
    fflush(stdout);
}

/* BD-RE: format 31h, without spare areas (ERASES the disc) */
static int format_bd(int fd, const char *path, bool had_spare)
{
    uint8_t sk[3] = { 0 };
    uint32_t n = 0;
    double t0 = mono();
    if (had_spare)
        printf("%s: this BD-RE has spare areas (the drive's defect table): the drive then verifies every\n"
               "  write itself, at half the speed, on top of this driver's own verification, which also\n"
               "  sets damaged zones aside. They are removed.\n", path);
    printf("%s: formatting the BD-RE without spare areas (format 31h, no certification)...\n", path);
    fflush(stdout);
    wait_begin();
    int err = udf_mmc_format_bd_nospare(fd, &n, sk);
    wait_end();
    close(fd);
    if (err) {
        fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path,
                err == -EOPNOTSUPP ? "the drive offers no format 31h" : strerror(-err), sk[0], sk[1], sk[2]);
        return 1;
    }
    printf("%s: formatted in %.0f s: %u blocks (%.2f GB), no spare areas; now mkudf26\n", path, mono() - t0, n,
           n * 2048.0 / 1e9);
    if (had_spare) {
        fflush(stdout);
        reread_done = true;
        if (udf_dev_spare_done(path, "udf-drive", noeject))
            exit(0);                            /* ejected (or the user must act): nothing more to show */
    }
    return 0;
}

/* --format-full on a BD-RE, DVD-RAM or DVD+RW: the whole surface written
 * (and, on BD-RE and DVD-RAM, verified by the drive) once, which can bring a
 * worn disc back; a BD-RE is then quick-formatted without spare areas, as
 * --format leaves it. ERASES the disc. Hours. */
static int format_full(int fd, const char *path, uint16_t profile)
{
    uint8_t sk[3] = { 0 };
    uint32_t n = 0;
    double t0 = mono();
    int err;
    if (profile == MMC_PROF_DVD_PLUS_RW) {
        printf("%s: full format of the DVD+RW (26h, waiting for the whole disc; up to 2 hours)...\n", path);
        fflush(stdout);
        wait_begin();
        err = udf_mmc_format_dvdplusrw_full(fd, 3 * 3600, sk);
    } else {
        printf("%s: full format with certification (00h: the drive writes and verifies the whole surface;\n"
               "  a BD-RE takes hours)...\n", path);
        fflush(stdout);
        wait_begin();
        err = udf_mmc_format_full_certified(fd, &n, sk);
    }
    wait_end();
    if (err) {
        close(fd);
        fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path,
                err == -EOPNOTSUPP ? "the drive offers no full format (00h) for this disc" : strerror(-err),
                sk[0], sk[1], sk[2]);
        return 1;
    }
    printf("%s: fully formatted in %.0f s%s\n", path, mono() - t0,
           profile == MMC_PROF_BD_RE ? "; now without spare areas:" : ": mkudf26 next");
    if (profile == MMC_PROF_BD_RE)
        return format_bd(fd, path, false);      /* (closes fd) */
    close(fd);
    return 0;
}

/* CD-RW: blank (minimal) or format in fixed packets of 32 blocks;
 * DVD-RW (full): format 10h in packets of 16 blocks, the whole disc */
static int blank_or_format(const char *path, bool format, bool full)
{
    int fd = open_drive(path);
    if (fd < 0) {
        fprintf(stderr, "udf-drive: %s: %s\n", path, strerror(errno));
        return 1;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    bool dvdrw = !err && (m.profile == MMC_PROF_DVD_RW_RO || m.profile == MMC_PROF_DVD_RW_SEQ);
    if (!err && format && !full && m.profile == MMC_PROF_BD_RE)
        return format_bd(fd, path, m.spare_areas);
    if (!err && full && (m.profile == MMC_PROF_BD_RE || m.profile == MMC_PROF_DVD_RAM ||
                         m.profile == MMC_PROF_DVD_PLUS_RW))
        return format_full(fd, path, m.profile);
    if (!err && format && m.profile == MMC_PROF_DVD_PLUS_RW) {
        if (m.writable) {
            printf("%s: this DVD+RW is formatted already: mkudf26 next\n", path);
            close(fd);
            return 0;
        }
        uint8_t sp[3] = { 0 };
        printf("%s: DVD+RW never formatted: formatting (26h; the drive finishes in the background)...\n", path);
        fflush(stdout);
        int e = udf_mmc_format_dvdplusrw(fd, sp);
        close(fd);
        if (e) {
            fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path, strerror(-e), sp[0],
                    sp[1], sp[2]);
            return 1;
        }
        printf("%s: formatting in the background: it can be written now (mkudf26 next)\n", path);
        return 0;
    }
    if (!err && format && !full && m.profile == MMC_PROF_DVD_RW_SEQ) {
        uint8_t sq[3] = { 0 };
        double tq = mono();
        printf("%s: DVD-RW in sequential mode: quick format to restricted overwrite (15h)...\n", path);
        fflush(stdout);
        wait_begin();
        int e = udf_mmc_format_dvdrw_quick(fd, sq);
        wait_end();
        close(fd);
        if (e) {
            fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path, strerror(-e), sq[0],
                    sq[1], sq[2]);
            return 1;
        }
        printf("%s: quick-formatted in %.0f s: written in order, extended as it fills; now mkudf26\n"
               "  (udf-drive --format-full writes the whole disc once instead: then any order)\n", path,
               mono() - tq);
        return 0;
    }
    /* blank: CD-RW, or a DVD-RW (a minimal blank leaves it in sequential mode) */
    if (err || (m.profile != MMC_PROF_CD_RW && !((full || !format) && dvdrw))) {
        fprintf(stderr, "udf-drive: %s: not a %s\n", path,
                (full || !format) ? "CD-RW or DVD-RW" : "CD-RW, DVD+RW, BD-RE or sequential DVD-RW");
        close(fd);
        return 1;
    }
    if (udf_dev_write_speed_x && udf_dev_limit_write_speed(fd, &m, udf_dev_write_speed_x)) {
        close(fd);
        return 1;                               /* the message says which speed to accept */
    }
    uint8_t sk[3] = { 0 };
    double t0 = mono();
    printf("%s: %s...\n", path, !format ? "blanking" : dvdrw
           ? "full format to restricted overwrite (the whole disc is written once; 15-30 min)"
           : "formatting in fixed packets of 32 blocks (a full format)");
    fflush(stdout);
    wait_begin();
    err = format ? udf_mmc_format_packets(fd, dvdrw ? 16 : 32, sk) : udf_mmc_blank(fd, sk);
    wait_end();
    if (err && format && dvdrw && full) {
        /* an old disc can fail at the very end (closing the format) and
         * still come out fully formatted: then it is usable */
        udf_mmc_info_t m2;
        sleep(5);
        if (!udf_mmc_probe(fd, &m2) && m2.fully_formatted) {
            close(fd);
            printf("%s: the drive reported an error at the end of the format (sense %02X/%02X/%02X), but the disc\n"
                   "  came out fully formatted (%.0f s). It may be damaged: mkudf26 tests its surface and sets\n"
                   "  damaged stretches aside.\n", path, sk[0], sk[1], sk[2], mono() - t0);
            return 0;
        }
    }
    close(fd);
    if (err) {
        fprintf(stderr, "udf-drive: %s: failed: %s (drive sense %02X/%02X/%02X)\n", path, strerror(-err), sk[0],
                sk[1], sk[2]);
        return 1;
    }
    printf("%s: %s in %.0f s\n", path, format ? "formatted" : "blank", mono() - t0);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--improve")) {
        char *e;
        long v = strtol(argv[2], &e, 10);
        if (*e || v < 1 || v > 15) {
            fprintf(stderr, "udf-drive: --improve: steps above the slowest speed, 1-15\n");
            return 2;
        }
        udf_dev_write_speed_improve = (unsigned)v;
        argv += 2;
        argc -= 2;
    }
    if (argc >= 3 && !strcmp(argv[1], "--speed")) {
        char *e;
        long v = strtol(argv[2], &e, 10);
        if (*e || v < 0 || v > 64) {
            fprintf(stderr, "udf-drive: --speed: a number of times the base speed, 0-64\n");
            return 2;
        }
        udf_dev_write_speed_x = (unsigned)v;
        udf_dev_write_speed_auto = false;
        argv += 2;
        argc -= 2;
    }
    if (argc >= 3 && !strcmp(argv[1], "--noeject")) {
        noeject = true;
        argv++;
        argc--;
    }
    if (argc == 3 && (!strcmp(argv[1], "--blank") || !strcmp(argv[1], "--format") ||
                      !strcmp(argv[1], "--format-full"))) {
        if (mounted(argv[2]))
            return 1;
        int r = blank_or_format(argv[2], strcmp(argv[1], "--blank") != 0, !strcmp(argv[1], "--format-full"));
        if (r)
            return r;
        if (!reread_done)
            kernel_reread(argv[2]);
        argv[1] = argv[2];
        printf("\n");
    } else if (argc == 3 && (!strcmp(argv[1], "--close") || !strcmp(argv[1], "--reopen"))) {
        int r = close_or_reopen(argv[2], !strcmp(argv[1], "--close"));
        if (r)
            return r;
        if (!mounted(argv[2]))
            kernel_reread(argv[2]);
        argv[1] = argv[2];
        printf("\n");
    } else if (argc == 3 && !strcmp(argv[1], "--reread")) {
        if (mounted(argv[2]))
            return 1;
        kernel_reread(argv[2]);
        argv[1] = argv[2];
        printf("\n");
    } else if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: udf-drive [--improve N] [--speed N] [--noeject] [--close|--reopen|--blank|--format|--format-full|--reread] DEVICE\n");
        return 2;
    }
    int fd = open(argv[1], O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "udf-drive: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    char id[40] = "";
    if (!err)
        udf_mmc_media_id(fd, m.profile, id, sizeof(id));
    close(fd);
    if (err) {
        fprintf(stderr, "udf-drive: %s: not an MMC drive (%s)\n", argv[1], strerror(-err));
        return 1;
    }
    static const char *ds[] = { "empty", "incomplete", "complete", "other" };
    static const char *ss[] = { "empty", "incomplete", "reserved/damaged", "complete" };
    static const char *ft[] = { "?", "unformatted", "formatted", "no medium" };
    printf("profile          %04Xh %s\n", m.profile, udf_mmc_profile_name(m.profile));
    if (id[0])
        printf("media id         %s\n", id);
    printf("features         random-writable %s, restricted-overwrite %s\n",
           m.random_writable ? "yes" : "no", m.restricted_ovw ? "yes" : "no");
    printf("disc             %s, last session %s, %serasable, background format %u, %u session(s)\n",
           ds[m.disc_status], ss[m.last_session_state], m.erasable ? "" : "not ", m.bg_format_status,
           m.sessions);
    printf("track %-10u start %u, size %u, free %u, %s%s, packet size %u", m.track,
           m.track_start, m.track_size, m.free_blocks, m.packet ? "packet" : "not packet",
           m.fixed_packet ? " fixed" : "", m.packet_size);
    if (m.nwa_valid)
        printf(", next writable %u", m.next_writable);
    printf("\n");
    printf("capacity         %u blocks readable; format descriptor: %u blocks, %s\n",
           m.capacity, m.formatted_blocks, ft[m.formatted_type]);
    if (m.profile == MMC_PROF_BD_RE && m.formatted_type == 2)
        printf("spare areas      %s\n", m.spare_areas
               ? "ON: the drive verifies every write itself (half the speed, on top of the driver's\n"
                 "                 verification); udf-drive --format removes them (ERASES the disc)"
               : m.nospare_blocks ? "none (the whole capacity)" : "unknown (the drive offers no format 31h)");
    if (m.spare_areas)
        printf("                 %u blocks (%.2f GB) set aside for them\n", m.nospare_blocks - m.formatted_blocks,
               (m.nospare_blocks - m.formatted_blocks) * 2048.0 / 1e9);
    printf("write unit       %u blocks, aligned from LBA %u\n", m.write_unit, m.align_base);
    if (m.profile == MMC_PROF_DVD_RW_RO)
        printf("quick grow       %s\n", m.fully_formatted ? "not needed (fully formatted: written in any order)"
                                         : m.quick_grow ? "offered (a closed disc can reopen)" : "not offered");
    printf("writable         %s%s%s\n", m.writable ? "yes" : "no", m.why_not ? ": " : "",
           m.why_not ? m.why_not : "");
    return 0;
}
