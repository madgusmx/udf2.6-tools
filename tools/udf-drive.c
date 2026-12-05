/*
 * udf-drive.c - Show what the driver learns from an optical drive: profile,
 * formatting, track 1, and the write unit it will use.
 *
 *   udf-drive /dev/sr0
 *   udf-drive --close /dev/sr0
 *   udf-drive --reopen /dev/sr0
 *
 * A DVD-RW quick-formatted to restricted overwrite is written in order, and
 * while it is open the drive reports no readable capacity: only udf26fs
 * reads it. --close closes the session: the drive completes the disc (a
 * short one is padded to the minimum size, about 127 MB, which takes a
 * minute) and every system reads it. --reopen makes a closed disc writable
 * again (quick grow, seconds); udf26fs does it by itself when it mounts a
 * closed disc read-write. Nothing written is lost either way.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "udf_mmc.h"

static double mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int close_or_reopen(const char *path, bool do_close)
{
    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "udf-drive: %s: %s\n", path, strerror(errno));
        return 1;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    if (!err && m.write_once && do_close) {
        /* DVD±R, BD-R: close the open track and the session */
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
    if (do_close)
        printf("  (on Linux, the kernel sees the new size after: "
               "echo 1 > /sys/block/srN/device/rescan, or reinserting the disc)\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && (!strcmp(argv[1], "--close") || !strcmp(argv[1], "--reopen"))) {
        int r = close_or_reopen(argv[2], !strcmp(argv[1], "--close"));
        if (r)
            return r;
        argv[1] = argv[2];
        printf("\n");
    } else if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: udf-drive [--close|--reopen] DEVICE\n");
        return 2;
    }
    int fd = open(argv[1], O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "udf-drive: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    close(fd);
    if (err) {
        fprintf(stderr, "udf-drive: %s: not an MMC drive (%s)\n", argv[1], strerror(-err));
        return 1;
    }
    static const char *ds[] = { "empty", "incomplete", "complete", "other" };
    static const char *ss[] = { "empty", "incomplete", "reserved/damaged", "complete" };
    static const char *ft[] = { "?", "unformatted", "formatted", "no medium" };
    printf("profile          %04Xh %s\n", m.profile, udf_mmc_profile_name(m.profile));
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
    printf("write unit       %u blocks, aligned from LBA %u\n", m.write_unit, m.align_base);
    if (m.profile == MMC_PROF_DVD_RW_RO)
        printf("quick grow       %s\n", m.quick_grow ? "offered (a closed disc can reopen)" : "not offered");
    printf("writable         %s%s%s\n", m.writable ? "yes" : "no", m.why_not ? ": " : "",
           m.why_not ? m.why_not : "");
    return 0;
}
