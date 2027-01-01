/*
 * dev.c - Block device layer (see include/udf_dev.h)
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <mntent.h>
#include <linux/cdrom.h>
#include <pthread.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stddef.h>     /* (sg.h uses size_t, and before glibc 2.14 does not say from where) */
#include <scsi/sg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "udf_dev.h"

#if !defined(_WIN32) && !defined(__DJGPP__)
#undef BLKGETSIZE64             /* (the header of Linux 2.4 uses a type that only the kernel knows) */
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif

#if defined(__linux__)
/* The size of a block device where BLKGETSIZE64 is not known (Linux 2.2,
 * and 2.4 before 2.4.18): in 512-byte sectors. 0, or -1 with errno */
static int block_sectors(int fd, uint64_t *bytes)
{
    unsigned long sectors;
    if (ioctl(fd, BLKGETSIZE, &sectors) < 0)
        return -1;
    *bytes = (uint64_t)sectors << 9;
    return 0;
}
#elif !defined(_WIN32)
static int block_sectors(int fd, uint64_t *bytes)
{
    (void)fd, (void)bytes;
    return -1;
}
#endif
#ifdef _WIN32
#include "../win/udf_win.h"
#endif
#ifdef UDF_USBHOST
#include "udf_usbhost.h"
#endif

#define SCSI_MAJOR_CDROM    11      /* /dev/srN */
#define SCSI_MAJOR_SG       21      /* /dev/sgN */
#define MMC_RW_TIMEOUT      (120 * 1000)  /* ms per READ/WRITE (10) */
#define SYNC_CACHE_TIMEOUT  (180 * 1000)  /* ms; a drive may take long to flush */
#define MEDIUM_MIN_TRIES    6     /* looks for a medium that went away, however long it took */
#define RETRY_PAUSE_MS      200

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
    struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

unsigned udf_dev_write_speed_x = 4;
unsigned udf_dev_test_link_gap;
bool     udf_dev_write_speed_auto = true;
unsigned udf_dev_write_speed_improve = 0;

/*
 * Never write faster than `x` times the base speed: drive firmware may take
 * a disc for faster than it is and burn it too fast, ruining it. The drive
 * rounds a requested speed to one it offers for the disc, possibly upward,
 * so pick the fastest offered speed within the limit, then check what the
 * drive selected. Refuses (-EROFS) when it cannot stay within the limit.
 */
static int limit_speed(int fd, udf_mmc_info_t *m, unsigned x, bool speed_auto, unsigned improve);

int udf_dev_limit_write_speed(int fd, udf_mmc_info_t *m, unsigned x)
{
    return limit_speed(fd, m, x, udf_dev_write_speed_auto, udf_dev_write_speed_improve);
}

bool udf_dev_save_speed;

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_WIN32)
/* the user's file (to write), and the one for everyone */
static bool speeds_path(char *p, size_t n, bool dir_only)
{
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    int k;
    if (x && *x)
        k = snprintf(p, n, "%s/udf26%s", x, dir_only ? "" : "/media-speeds");
    else if (h && *h)
        k = snprintf(p, n, "%s/.config/udf26%s", h, dir_only ? "" : "/media-speeds");
    else
        return false;
    return k > 0 && (size_t)k < n;
}

/* SPEC: "slowest", "improve N", "up to N" (Nx), "drive" (the drive's choice) */
static bool speed_parse(const char *spec, unsigned *x, bool *a, unsigned *imp)
{
    unsigned v;
    if (!strncmp(spec, "slowest", 7))
        *x = 64, *a = true, *imp = 0;
    else if (sscanf(spec, "improve %u", &v) == 1 && v > 0 && v < 16)
        *x = 64, *a = true, *imp = v;
    else if (sscanf(spec, "up to %u", &v) == 1 && v > 0 && v < 100)
        *x = v, *a = false, *imp = 0;
    else if (!strncmp(spec, "drive", 5))
        *x = 0, *a = false, *imp = 0;
    else
        return false;
    return true;
}

static bool speed_lookup(const char *file, const char *id, unsigned *x, bool *a, unsigned *imp)
{
    FILE *f = fopen(file, "r");
    char line[160];
    size_t n = strlen(id);
    bool got = false;
    while (f && !got && fgets(line, sizeof(line), f))
        if (line[0] != '#' && !strncmp(line, id, n) && line[n] == '\t')
            got = speed_parse(line + n + 1, x, a, imp);
    if (f)
        fclose(f);
    return got;
}

/* the speed rule for DEV's disc: the saved one, when none was chosen */
static void speed_for_disc(udf_dev_t *dev)
{
    char p[PATH_MAX];
    dev->spd_x = udf_dev_write_speed_x;
    dev->spd_auto = udf_dev_write_speed_auto;
    dev->spd_improve = udf_dev_write_speed_improve;
    dev->spd_saved = false;
    if (!dev->media_id[0] || !udf_dev_write_speed_auto || udf_dev_write_speed_improve || !udf_dev_write_speed_x)
        return;
    if ((speeds_path(p, sizeof(p), false) && speed_lookup(p, dev->media_id, &dev->spd_x, &dev->spd_auto,
                                                         &dev->spd_improve)) ||
        speed_lookup("/etc/udf26/media-speeds", dev->media_id, &dev->spd_x, &dev->spd_auto, &dev->spd_improve)) {
        static char said[sizeof(dev->media_id)];
        dev->spd_saved = true;
        if (strcmp(said, dev->media_id))      /* (once: the drive is opened more than once) */
            fprintf(stderr, "udf: the speed saved for discs like this one (%s)\n", dev->media_id);
        snprintf(said, sizeof(said), "%s", dev->media_id);
    }
}

/* writes the user's file again with ID's line set to SPEC (NULL: taken out); 1 changed, 0 nothing to do */
static int speed_store(const char *id, const char *spec)
{
    char p[PATH_MAX], t[PATH_MAX + 8], line[160];
    size_t n = strlen(id);
    bool had = false;
    if (!speeds_path(p, sizeof(p), true))
        return -ENOENT;
    char *s = p + strlen(p);
    while (s > p && s[-1] != '/')
        s--;
    if (s > p) {                        /* ~/.config, then ~/.config/udf26 */
        s[-1] = 0;
        mkdir(p, 0755);
        s[-1] = '/';
    }
    mkdir(p, 0755);
    speeds_path(p, sizeof(p), false);
    snprintf(t, sizeof(t), "%s.new", p);
    FILE *in = fopen(p, "r"), *out = fopen(t, "w");
    if (!out) {
        if (in)
            fclose(in);
        return -errno;
    }
    if (!in)
        fprintf(out, "# udf26: write speeds by media ID (udf-drive shows a disc's). MEDIA-ID<tab>slowest |"
                     " improve N | up to N | drive\n");
    while (in && fgets(line, sizeof(line), in)) {
        if (line[0] != '#' && !strncmp(line, id, n) && line[n] == '\t') {
            had = true;
            if (spec && !strncmp(line + n + 1, spec, strlen(spec)) && line[n + 1 + strlen(spec)] == '\n') {
                fclose(in);
                fclose(out);
                unlink(t);
                return 0;               /* (the same already) */
            }
            continue;
        }
        fputs(line, out);
    }
    if (in)
        fclose(in);
    if (spec)
        fprintf(out, "%s\t%s\n", id, spec);
    if (fclose(out) || (!spec && !had)) {
        unlink(t);
        return had || spec ? -EIO : 0;
    }
    return rename(t, p) ? -errno : 1;
}

void udf_dev_media_speed_done(const udf_dev_t *dev)
{
    udf_dev_t *d = (udf_dev_t *)(uintptr_t)dev;
    if (dev->kind != UDF_DEV_OPTICAL || dev->read_only || !dev->media_id[0] ||
        (!atomic_load(&d->writes) && !atomic_load(&d->errors)))     /* (nothing was written, or tried) */
        return;
    if (!dev->spd_saved && !udf_dev_save_speed)
        return;
    bool bad = atomic_load(&d->errors) || atomic_load(&d->verify_errors);
    if (!bad && !udf_dev_save_speed)
        return;                         /* a saved speed that went well: kept as it is */
    char spec[24], p[PATH_MAX];
    if (dev->spd_improve)
        snprintf(spec, sizeof(spec), "improve %u", dev->spd_improve);
    else if (dev->spd_auto)
        snprintf(spec, sizeof(spec), "slowest");
    else if (dev->spd_x)
        snprintf(spec, sizeof(spec), "up to %u", dev->spd_x);
    else
        snprintf(spec, sizeof(spec), "drive");
    int e = speed_store(dev->media_id, bad ? NULL : spec);
    if (bad && e == 1)
        fprintf(stderr, "udf: a write failed or read back wrong: the speed saved for %s is taken out"
                        " (the next disc like it is written at the slowest speed)\n", dev->media_id);
    else if (bad && udf_dev_save_speed)
        fprintf(stderr, "udf: a write failed or read back wrong: the speed (%s) is not saved for %s\n", spec,
                dev->media_id);
    else if (!bad && e == 1)
        fprintf(stderr, "udf: speed (%s) saved for discs like this one (%s), in %s\n", spec, dev->media_id,
                speeds_path(p, sizeof(p), false) ? p : "~/.config/udf26/media-speeds");
    else if (e < 0 && (bad || udf_dev_save_speed))
        fprintf(stderr, "udf: cannot write the media speeds file: %s\n", strerror(-e));
}
#else
static void speed_for_disc(udf_dev_t *dev)
{
    dev->spd_x = udf_dev_write_speed_x;
    dev->spd_auto = udf_dev_write_speed_auto;
    dev->spd_improve = udf_dev_write_speed_improve;
    dev->spd_saved = false;
}

void udf_dev_media_speed_done(const udf_dev_t *dev)
{
    (void)dev;
}
#endif

static int limit_speed(int fd, udf_mmc_info_t *m, unsigned x, bool speed_auto, unsigned improve)
{
    unsigned base = udf_mmc_base_kbs(m->profile), sp[16], pick = 0, steps = 0;
    int n = udf_mmc_write_speeds(fd, sp, 16);
    /* By default: the slowest offered, whatever it is (a drive that offers
     * only fast speeds for a disc knows the disc takes them); a drive that
     * reports no speeds is asked for 4x on DVD and BD */
    unsigned fallback = base * (base == udf_mmc_base_kbs(MMC_PROF_CD_R) ? 64 : 4);
    if (speed_auto)
        x = 64, fallback = fallback < base * 64 ? fallback : base * 64;
    else
        fallback = base * x;
    unsigned limit = base * x + base / 10;
    if (improve) {
        /* N steps above the slowest offered (within a chosen speed) */
        unsigned c[16];
        int k = 0;
        for (int i = 0; i < n; i++)                 /* the distinct speeds within the limit */
            if (sp[i] <= limit) {
                int j = 0;
                while (j < k && c[j] != sp[i])
                    j++;
                if (j == k)
                    c[k++] = sp[i];
            }
        for (int i = 1; i < k; i++)                 /* ascending */
            for (int j = i; j > 0 && c[j - 1] > c[j]; j--) {
                unsigned t = c[j];
                c[j] = c[j - 1];
                c[j - 1] = t;
            }
        if (k) {
            steps = improve < (unsigned)k ? improve : (unsigned)k - 1;
            pick = c[steps];
        }
    } else {
        /* default: the slowest offered (a disc rated 2x may be offered at 2x
         * and 4x by firmware that misreads it); chosen: the fastest within it */
        for (int i = 0; i < n; i++)
            if (sp[i] <= limit && (!pick || (speed_auto ? sp[i] < pick : sp[i] > pick)))
                pick = sp[i];
    }
    if (n > 0 && !pick) {
        unsigned lo = sp[0];
        for (int i = 1; i < n; i++)
            if (sp[i] < lo)
                lo = sp[i];
        fprintf(stderr, "udf: the drive cannot write this disc at %ux or slower (slowest offered: %.1fx);"
                " not writing. To accept that speed: -o speed=%u (mkudf26 --speed %u)\n", x, (double)lo / base,
                (lo - base / 10 + base - 1) / base, (lo - base / 10 + base - 1) / base);   /* the limit allows base / 10 more */
        m->why_not = "the drive cannot write this disc within the speed limit";
        return -EROFS;
    }
    uint8_t sk[3] = { 0 };
    int e = udf_mmc_set_write_speed_kbs(fd, m, pick ? pick : fallback, sk);
    if (e) {
        fprintf(stderr, "udf: cannot set the write speed (sense %02X/%02X/%02X): not writing\n", sk[0], sk[1], sk[2]);
        m->why_not = "the write speed could not be set";
        return -EROFS;
    }
    unsigned cur = 0;
    if (!udf_mmc_write_speed(fd, &cur) && cur > limit) {
        fprintf(stderr, "udf: asked for %ux, the drive selected %.1fx: not writing (-o speed=N to choose)\n", x,
                (double)cur / base);
        m->why_not = "the drive selected a write speed above the limit";
        return -EROFS;
    }
    double got = (double)(cur ? cur : pick ? pick : fallback) / base;
    if (improve)
        fprintf(stderr, "udf: write speed %.1fx (%u step%s above the slowest offered%s)\n", got, steps,
                steps == 1 ? "" : "s", steps < improve ? ", the fastest" : "");
    else if (speed_auto && x == 64)
        fprintf(stderr, "udf: write speed %.1fx (the slowest offered)\n", got);
    else
        fprintf(stderr, "udf: write speed %.1fx (%s %ux)\n", got,
                speed_auto ? "the slowest offered, at most" : "at most", x);
    return 0;
}

static void faults_from_env(udf_dev_t *dev);

/* A drive that just took a disc in (tray closed, USB plugged) answers its
 * questions with zeros until it is ready: wait while it says it is becoming
 * ready, or reports the change, at most `seconds`. */
static void wait_ready(int fd, unsigned seconds)
{
    uint64_t end = mono_ns() + (uint64_t)seconds * 1000000000ull;
    for (;;) {
        uint8_t cdb[6] = { 0, 0, 0, 0, 0, 0 }, sense[3] = { 0 };     /* TEST UNIT READY */
        int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 0, NULL, 0, 10000, sense);
        if (!err)
            return;
        bool coming = err == -EIO && ((sense[0] == 2 && sense[1] == 0x04) || sense[0] == 6);
        if (!coming || mono_ns() >= end)
            return;
        sleep_ns(500 * 1000000ull);
    }
}
static int crypt_attach(udf_dev_t *dev, const char *path);

/* the queue's max_hw_sectors_kb of a block device (0 unknown); /dev/sgN
 * of an optical drive: that of its block device */
#if !defined(_WIN32) && !defined(__DJGPP__)
static unsigned read_uint(const char *path)
{
    FILE *f = fopen(path, "r");
    unsigned v = 0;
    if (f) {
        if (fscanf(f, "%u", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v;
}

#endif
#ifdef _WIN32
static unsigned win_xfer_kb;          /* the adapter's, from udf_win_classify */
static unsigned hw_sectors_kb(dev_t rdev) { (void)rdev; return win_xfer_kb; }
static bool optical_name(dev_t rdev, char name[16]) { (void)rdev; name[0] = 0; return false; }
#elif defined(__DJGPP__)        /* MS-DOS: images, and the drives of src/dos (the callback's) */
static unsigned hw_sectors_kb(dev_t rdev) { (void)rdev; return 0; }
static bool optical_name(dev_t rdev, char name[16]) { (void)rdev; name[0] = 0; return false; }
#else
/* The kernel's name of the optical drive with this number: "srN", or "hdX" of
 * the IDE layer Linux had before 5.14 (ide-cd; the hard disks on those cables
 * share the numbers: /proc/ide says what each one is). False: none. */
static bool optical_name(dev_t rdev, char name[16])
{
    static const unsigned char ide[] = { 3, 22, 33, 34, 56, 57, 88, 89, 90, 91 };
    if (major(rdev) == SCSI_MAJOR_CDROM) {
        snprintf(name, 16, "sr%u", (unsigned)minor(rdev));
        return true;
    }
    for (unsigned i = 0; i < sizeof(ide); i++) {
        if (major(rdev) != ide[i] || minor(rdev) % 64 || minor(rdev) > 64)
            continue;
        char p[32], media[16] = "";
        snprintf(name, 16, "hd%c", (char)('a' + 2 * i + minor(rdev) / 64));
        snprintf(p, sizeof(p), "/proc/ide/%s/media", name);
        FILE *f = fopen(p, "r");
        bool cd = f && fgets(media, sizeof(media), f) && !strncmp(media, "cdrom", 5);
        if (f)
            fclose(f);
        return cd;
    }
    return false;
}

static unsigned hw_sectors_kb(dev_t rdev)
{
    char p[512], name[16];
    if (major(rdev) != SCSI_MAJOR_SG) {
        snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/queue/max_hw_sectors_kb", major(rdev), minor(rdev));
        unsigned v = read_uint(p);
        if (!v && optical_name(rdev, name)) {        /* Linux before 2.6.27 has no /sys/dev */
            snprintf(p, sizeof(p), "/sys/block/%s/queue/max_hw_sectors_kb", name);
            v = read_uint(p);
        }
        return v;
    }
    char dir[128];
    snprintf(dir, sizeof(dir), "/sys/dev/char/%u:%u/device/block", major(rdev), minor(rdev));
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    unsigned v = 0;
    struct dirent *e;
    while (!v && (e = readdir(d)))
        if (e->d_name[0] != '.' && strlen(e->d_name) < 64) {
            snprintf(p, sizeof(p), "%s/%s/queue/max_hw_sectors_kb", dir, e->d_name);
            v = read_uint(p);
        }
    closedir(d);
    return v;
}
#endif

int udf_dev_open(udf_dev_t *dev, const char *path, bool read_only, uint32_t block_size)
{
    struct stat st;

    memset(dev, 0, sizeof(*dev));
    dev->fd = -1;
    if (!path || block_size < 512 || (block_size & (block_size - 1)))
        return -EINVAL;

#ifdef UDF_USBHOST
    bool usbhost = udf_usbhost_path(path);   /* the app's own drive: no device node */
    int fd = usbhost ? udf_usbhost_open() : open(path, (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
#else
    int fd = open(path, (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
#endif
    /* An optical drive refuses O_RDWR unless the kernel itself can write the
     * medium (not a DVD-RW in restricted overwrite, for one); we write it with
     * SG_IO, which needs only an open descriptor (and CAP_SYS_RAWIO when that
     * descriptor is read-only). */
    if (fd < 0 && (errno == EROFS || errno == EACCES) && !read_only)
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    /* ... and claims there is no medium when it finds nothing it can read
     * (a quick-formatted DVD-RW): O_NONBLOCK opens the drive regardless; the
     * MMC probe below then says what is really there. */
    if (fd < 0 && errno == ENOMEDIUM)
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
#ifndef _WIN32                 /* (msvcrt's fstat refuses device handles: udf_win_classify) */
    if (fstat(fd, &st) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
#else
    memset(&st, 0, sizeof(st));
#endif

    uint64_t bytes = 0;
#ifdef _WIN32
    int wk = 0;
    int werr = udf_win_classify(fd, &wk, &bytes, &win_xfer_kb);
    if (werr) {
        close(fd);
        return werr;
    }
    dev->kind = wk == UDF_WIN_OPTICAL ? UDF_DEV_OPTICAL : wk == UDF_WIN_BLOCK ? UDF_DEV_BLOCK : UDF_DEV_IMAGE;
    /* Windows' own file system lets go of a disc or disk to be written */
    if (!read_only && dev->kind == UDF_DEV_OPTICAL)
        udf_win_lock_volume(fd);
    if (!read_only && dev->kind == UDF_DEV_BLOCK && (werr = udf_win_claim_disk(fd))) {
        fprintf(stderr, "udf: %s is in use by Windows: close what is open on it (the disk Windows runs from "
                "is never written)\n", path);
        close(fd);
        return werr;
    }
#else
#ifdef UDF_USBHOST
    if (usbhost)
        dev->kind = UDF_DEV_OPTICAL;
    else
#endif
    if (S_ISBLK(st.st_mode)) {
        char drive[16];
        if (optical_name(st.st_rdev, drive)) {
            dev->kind = UDF_DEV_OPTICAL;            /* size from the drive, below */
        } else if (ioctl(fd, BLKGETSIZE64, &bytes) < 0 && block_sectors(fd, &bytes)) {
            int err = -errno;
            close(fd);
            return err;
        } else {
            dev->kind = UDF_DEV_BLOCK;
        }
    } else if (S_ISCHR(st.st_mode) && major(st.st_rdev) == SCSI_MAJOR_SG) {
        dev->kind = UDF_DEV_OPTICAL;                /* /dev/sgN of an optical drive */
    } else if (S_ISREG(st.st_mode)) {
        bytes = (uint64_t)st.st_size;
        dev->kind = UDF_DEV_IMAGE;
    } else {
        close(fd);
        return -ENODEV;
    }
#endif

    dev->fd = fd;
    dev->read_only = read_only;
    dev->block_size = block_size;
    dev->total_blocks = bytes / block_size;
    dev->write_unit = 1;
    dev->max_retries = 2;

    if (dev->kind == UDF_DEV_OPTICAL) {
        wait_ready(fd, 60);
        int err = udf_mmc_probe(fd, &dev->mmc);
        if (err || block_size != 2048) {
            close(fd);
            dev->fd = -1;
            return err ? err : -EINVAL;     /* optical media use 2048-byte blocks */
        }
        dev->have_mmc = true;
        udf_mmc_info_t *m = &dev->mmc;
        /* A DVD-RW closed after a quick format (readable everywhere) is
         * reopened for writing; it stays readable by udf26fs only until it
         * is closed again (udf26fs -o close, or udf-drive --close). */
        if (!read_only && m->profile == MMC_PROF_DVD_RW_RO && m->disc_status == 2 && m->quick_grow &&
            !m->fully_formatted) {
            uint8_t sk[3] = { 0 };
            fprintf(stderr, "udf: reopening the closed DVD-RW for writing (quick grow)\n");
            if ((err = udf_mmc_quick_grow(fd, sk)) || (err = udf_mmc_probe(fd, m))) {
                fprintf(stderr, "udf: cannot reopen the DVD-RW: %s (sense %02X/%02X/%02X)\n", strerror(-err),
                        sk[0], sk[1], sk[2]);
                close(fd);
                dev->fd = -1;
                return err;
            }
        }
        udf_mmc_drive_name(fd, dev->drive, sizeof(dev->drive));
        udf_mmc_media_id(fd, m->profile, dev->media_id, sizeof(dev->media_id));
        dev->write_unit = m->write_unit ? m->write_unit : 1;
        dev->align_shift = (dev->write_unit - m->align_base % dev->write_unit) % dev->write_unit;
        /* Size: what the drive can read, or for a DVD-RW in restricted
         * overwrite the whole track (a quick format formats only its start;
         * the rest is formatted as it is written). */
        uint64_t n = m->capacity;
        if (m->profile == MMC_PROF_DVD_RW_RO && m->track_start + (uint64_t)m->track_size > n)
            n = m->track_start + (uint64_t)m->track_size;
        /* (a CD-RW in fixed packets: the format descriptor counts raw blocks,
         * link blocks included; the capacity is what can be addressed) */
        if (m->formatted_type == 2 && m->formatted_blocks > n &&
            !(m->profile == MMC_PROF_CD_RW && m->fixed_packet))
            n = m->formatted_blocks;
        /* a CD-RW in fixed packets: Windows reads one packet less than the
         * capacity (the last packet is not readable there); a volume that
         * ends a packet earlier keeps its anchor and reserve descriptors
         * where every system reads them */
        if (m->profile == MMC_PROF_CD_RW && m->fixed_packet && m->packet_size && m->disc_status == 2 &&
            n > m->packet_size)
            n -= m->packet_size;
        dev->total_blocks = n;
        /* As much per command as the host adapter takes: SG_IO is bounded by
         * the queue's hardware limit (max_hw_sectors_kb, 1 MiB behind most
         * USB bridges), not by the smaller limit the kernel uses for its own
         * requests (max_sectors_kb, which BLKSECTGET gives). Fewer, larger
         * commands: a FUA read waits for the disc to come round once per
         * command. A drive that takes less refuses, and the size shrinks. */
        uint32_t chunk = 32;
        int maxsect = 0;
        unsigned hwkb = hw_sectors_kb(st.st_rdev);
#ifdef UDF_USBHOST
        if (udf_usbhost_fd(fd))
            hwkb = udf_usbhost_max_kb();
#endif
        if (hwkb)
            chunk = hwkb / 2u;
        else if (ioctl(fd, BLKSECTGET, &maxsect) == 0 && maxsect > 0)
            chunk = (uint32_t)maxsect * 512u / 2048u;
        if (chunk > 1024)
            chunk = 1024;
        /* a power of two: whole ECC blocks and packets (16, 32 blocks), and
         * halving on a refusal stays on them (1024, 512, ..., 64) */
        while (chunk & (chunk - 1))
            chunk &= chunk - 1;
        if (chunk >= dev->write_unit)
            chunk -= chunk % dev->write_unit;
        /* tests: a smaller limit, as behind a USB 2 bridge (UDF_MAX_XFER=32) */
        const char *mx = getenv("UDF_MAX_XFER");
        if (mx && atoi(mx) > 0 && (uint32_t)atoi(mx) < chunk)
            chunk = (uint32_t)atoi(mx);
        atomic_store(&dev->max_xfer, chunk ? chunk : 1);
        /* A quick-formatted DVD-RW (restricted overwrite, intermediate state)
         * is written in order: anything below the next writable address may
         * be rewritten, the area can only be extended from that address on. */
        if (m->profile == MMC_PROF_DVD_RW_RO && m->disc_status != 2 && m->nwa_valid &&
            m->next_writable < m->track_start + (uint64_t)m->track_size) {
            dev->seq_grow = true;
            atomic_store(&dev->seq_end, m->next_writable);
        }
        if (!read_only && m->writable && !m->cd_packet && m->profile == MMC_PROF_CD_RW &&
            m->fixed_packet && m->packet_size) {
            /* a CD-RW formatted in fixed packets: the drive takes packet
             * writes only in that recording mode, and it does not keep
             * it (the formatting tool's setting is gone after a reset) */
            uint8_t sk[3] = { 0 };
            int e = udf_mmc_set_incremental(fd, m->packet_size, sk);
            if (e) {
                fprintf(stderr, "udf: cannot select fixed-packet recording: %s (sense %02X/%02X/%02X)\n",
                        strerror(-e), sk[0], sk[1], sk[2]);
                m->writable = false;
                m->why_not = "the drive refused fixed-packet recording";
            }
        }
        /* Write-once disc: recorded up to the next writable address; the
         * open track may grow to its end. Reads past what is recorded give
         * zeros, rewrites are refused (see udf_dev_set_write_once). */
        if (m->write_once && m->nwa_valid && m->disc_status != 2) {
            uint64_t end = m->track_start + (uint64_t)m->track_size;
            udf_dev_set_write_once(dev, m->next_writable, end);
            dev->write_end = end;
            dev->session_start = m->track_start;
            /* what was recorded last: in the open track, or (the track still
             * empty) the end of the previous session, as READ CAPACITY says */
            dev->last_recorded = m->next_writable > m->track_start ? m->next_writable : m->capacity;
            dev->ngaps = m->track > 1 ? (unsigned)udf_mmc_track_gaps(fd, m->track, dev->gaps, 99) : 0;
            if (!read_only && m->writable && (m->profile == MMC_PROF_DVD_R || m->profile == MMC_PROF_DVD_R_DL)) {
                /* a DVD-R drive without lossless linking skips a linking
                 * block (one ECC block) when it starts again after it
                 * stopped (after SYNCHRONIZE CACHE): room for it */
                dev->link_gap = 16;
                uint8_t sk[3] = { 0 };
                int e = udf_mmc_set_incremental(fd, 0, sk);
                if (e)
                    fprintf(stderr, "udf: cannot select incremental recording: %s (sense %02X/%02X/%02X)\n",
                            strerror(-e), sk[0], sk[1], sk[2]);
            }
            if (!read_only && m->writable && m->cd_packet) {
                /* CD: fixed packets, or the addresses would not be contiguous;
                 * without them the disc is not written */
                uint8_t sk[3] = { 0 };
                int e = udf_mmc_set_incremental(fd, m->cd_packet, sk);
                if (e) {
                    fprintf(stderr, "udf: cannot select fixed-packet recording: %s (sense %02X/%02X/%02X)\n",
                            strerror(-e), sk[0], sk[1], sk[2]);
                    m->writable = false;
                    m->why_not = "the drive refused fixed-packet recording";
                } else {
                    /* drives report the room left in the open track by the
                     * write parameters last set: in user blocks once in fixed
                     * packets, else in raw blocks. Each packet of 32 blocks
                     * takes 7 link blocks: at most this much, from the
                     * disc's physical end */
                    uint64_t room = m->free_blocks;
                    if (m->cd_leadout > m->next_writable && !m->fixed_packet) {
                        uint64_t most = (m->cd_leadout - m->next_writable) / (m->cd_packet + 7) * m->cd_packet;
                        if (most < room)
                            room = most;
                    }
                    dev->write_end = m->next_writable + room;
                }
            }
        }
        speed_for_disc(dev);
        if (!read_only && m->writable && dev->spd_x) {
            int e = limit_speed(fd, m, dev->spd_x, dev->spd_auto, dev->spd_improve);
            if (e) {
                close(fd);
                dev->fd = -1;
                return e;
            }
        }
        if (!read_only && !m->writable) {
            close(fd);
            dev->fd = -1;
            return -EROFS;      /* caller reports dev->mmc.why_not */
        }
    }
    dev->path = strdup(path);
    dev->absent_mu_ok = pthread_mutex_init(&dev->absent_mu, NULL) == 0;
    dev->wait_medium_s = 3600;
    dev->wait_read_s = 120;
    faults_from_env(dev);
    return crypt_attach(dev, path);
}

int udf_dev_close_disc(udf_dev_t *dev)
{
    bool wo = dev->have_mmc && dev->write_once && dev->mmc.write_once;
    if (!dev->have_mmc || (!dev->seq_grow && !wo))
        return 0;                   /* nothing to close */
    if (wo && atomic_load(&dev->seq_end) == dev->session_start)
        return 0;                   /* the open track is empty */
    int err = udf_dev_sync(dev);
    if (!err)
        err = wo ? udf_mmc_close_track_session(dev->fd, dev->mmc.track, dev->last_sense)
                 : udf_mmc_close_session(dev->fd, dev->last_sense);
    if (!err) {
        dev->seq_grow = false;
        udf_mmc_probe(dev->fd, &dev->mmc);
    }
    return err;
}

void udf_dev_close(udf_dev_t *dev)
{
    if (dev && dev->fd >= 0) {
        close(dev->fd);
        dev->fd = -1;
    }
    if (dev) {
        free(dev->path);
        dev->path = NULL;
        if (dev->absent_mu_ok)
            pthread_mutex_destroy(&dev->absent_mu);
        dev->absent_mu_ok = false;
        udf_xts_free(dev->xts);
        dev->xts = NULL;
        free(dev->zones);
        dev->zones = NULL;
        dev->nzones = dev->zones_cap = 0;
    }
}

/*
 * Optical drives: READ (10) / WRITE (10) through SG_IO, in pieces the drive's
 * host adapter accepts. A drive still busy with an earlier write (NOT READY,
 * long write in progress) is waited for; a medium error is -EIO.
 */
struct per_thread {
    bool fua;           /* set by udf_dev_verify: reads go to the disc, not the drive's buffer (Force Unit Access) */
    bool rescue;        /* set by udf_dev_rescue_read: one attempt, allowed inside damaged zones */
    bool patient;       /* writes, and reads made for them (verification, gap filling), wait the long
                         * time for a medium gone; an application's read the short one */
    bool raw_open;      /* udf_dev_open without unlocking (writing a header) */
    uint64_t bad_lba;
    uint8_t sense[3];   /* (key, ASC, ASCQ) of the last failed command */
    char name[PATH_MAX];        /* what udf_dev_sr_name gave */
};
#ifndef UDF_NO_TLS
static __thread struct per_thread per_thread_data = { .bad_lba = UINT64_MAX };
/* (a function, never inlined: gcc 3.3 breaks down on the address of a field of it) */
static __attribute__((noinline)) struct per_thread *per_thread(void) { return &per_thread_data; }
#else   /* the C library of Linux 2.4 sets up no __thread variables: a program that has one crashes */
static pthread_key_t per_thread_key;
static void per_thread_init(void)
{
    if (pthread_key_create(&per_thread_key, free))
        abort();
}
static struct per_thread *per_thread(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, per_thread_init);
    struct per_thread *t = pthread_getspecific(per_thread_key);
    if (!t) {
        if (!(t = calloc(1, sizeof(*t))) || pthread_setspecific(per_thread_key, t))
            abort();
        t->bad_lba = UINT64_MAX;
    }
    return t;
}
#endif
#define this_thread (*per_thread())
#define tls_fua      this_thread.fua
#define tls_rescue   this_thread.rescue
#define tls_patient  this_thread.patient
#define tls_raw_open this_thread.raw_open
#define tls_bad_lba  this_thread.bad_lba
#define tls_sense    this_thread.sense

uint64_t udf_dev_bad_lba(void) { return tls_bad_lba; }

static void set_sense(udf_dev_t *dev, uint8_t k, uint8_t asc, uint8_t ascq)
{
    dev->last_sense[0] = tls_sense[0] = k;
    dev->last_sense[1] = tls_sense[1] = asc;
    dev->last_sense[2] = tls_sense[2] = ascq;
}
void udf_dev_thread_sense(uint8_t out[3]) { memcpy(out, tls_sense, 3); }

int udf_dev_failure_kind(const uint8_t s[3])
{
    if (s[0] == 3 || s[0] == 4)
        return UDF_FAIL_MEDIUM;     /* medium or hardware error: the disc there */
    if (s[0] == 5 || s[0] == 8 || s[0] == 7)
        return UDF_FAIL_REFUSED;    /* illegal request, blank check, data protect: not damage */
    return UDF_FAIL_OTHER;
}

static int mmc_xfer_raw(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, uint8_t *p)
{
    while (count > 0) {
        uint32_t mx = atomic_load(&dev->max_xfer);
        uint32_t n = count < mx ? count : mx;
        uint8_t cdb[10] = { write ? 0x2A : 0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16),
                            (uint8_t)(lba >> 8), (uint8_t)lba, 0, (uint8_t)(n >> 8), (uint8_t)n, 0 };
        if (!write && tls_fua)
            cdb[1] |= 0x08;
        uint8_t sense[3];
        int err;
        for (int busy = 0;; busy++) {
            memset(sense, 0, sizeof(sense));
            err = udf_mmc_cmd(dev->fd, cdb, sizeof(cdb), write ? 2 : 1, p,
                              (size_t)n * dev->block_size, MMC_RW_TIMEOUT, sense);
            /* 02/04/07 operation in progress, 02/04/08 long write in progress,
             * 02/04/01 becoming ready (a disc just put in), 02/04/04 format in
             * progress (a DVD+RW's background format): wait, up to a minute */
            if (err == -EIO && sense[0] == 2 && sense[1] == 4 &&
                (sense[2] == 7 || sense[2] == 8 || sense[2] == 1 || sense[2] == 4) && busy < 600) {
                sleep_ns(100 * 1000000ull);
                continue;
            }
            break;
        }
        /* The command is longer than this drive takes (05/24/00 Invalid field
         * in CDB) or than the host adapter takes (EINVAL): halve the piece
         * (it starts as a power of two, so it stays on whole ECC blocks:
         * pieces that are not make the drive read partial blocks, measured
         * 2.6 times slower on a DVD+RW), remember it, and try again. */
        uint32_t step = write && dev->write_unit > 1 ? dev->write_unit : 1;
        if (((err == -EIO && sense[0] == 5 && sense[1] == 0x24 && sense[2] == 0) || err == -EINVAL) &&
            n > step) {
            uint32_t half = n / 2 / step * step;
            atomic_store(&dev->max_xfer, half ? half : step);
            continue;
        }
        if (err) {
            set_sense(dev, sense[0], sense[1], sense[2]);
            return err == -EIO && sense[0] == 2 ? -EAGAIN : err;
        }
        lba += n;
        count -= n;
        p += (size_t)n * dev->block_size;
    }
    return 0;
}

/* Files and block devices: pread/pwrite with EINTR/short-transfer handling. */
static int file_xfer_raw(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, uint8_t *buf)
{
    size_t len = (size_t)count * dev->block_size;
    off_t off = (off_t)(lba * dev->block_size);
    uint8_t *p = buf;
    if (!write && dev->read_delay_us)
        sleep_ns((uint64_t)dev->read_delay_us * 1000);

    while (len > 0) {
        ssize_t n = write ? pwrite(dev->fd, p, len, off) : pread(dev->fd, p, len, off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;            /* past end of medium */
        p += n;
        off += n;
        len -= (size_t)n;
    }
    return 0;
}

uint64_t udf_dev_zone_blocks(const udf_dev_t *dev)
{
    uint64_t n = 0;
    for (unsigned z = 0; z < dev->nzones; z++)
        n += dev->zones[z].len;
    return n;
}

uint32_t udf_dev_skip_unit(const udf_dev_t *dev)
{
    uint64_t bytes = 1u << 20;                          /* CD, disks, images */
    if (dev->have_mmc && dev->mmc.profile >= 0x40)
        bytes = 25u << 20;                              /* BD */
    else if (dev->have_mmc && dev->mmc.profile >= 0x10)
        bytes = 6u << 20;                               /* DVD */
    uint32_t n = (uint32_t)(bytes / dev->block_size), wu = dev->write_unit ? dev->write_unit : 1;
    return n < wu ? wu : n / wu * wu;
}

uint64_t udf_dev_unit_start(const udf_dev_t *dev, uint64_t lba)
{
    uint64_t u = udf_dev_skip_unit(dev), base = (dev->write_unit - dev->align_shift) % (dev->write_unit ? dev->write_unit : 1);
    /* units are aligned like write units (the medium's own grid) */
    return lba < base ? 0 : (lba - base) / u * u + base;
}

int udf_dev_add_zone(udf_dev_t *dev, uint64_t start, uint64_t len)
{
    if (!len)
        return 0;
    uint64_t end = start + len;
    unsigned i = 0;
    while (i < dev->nzones && dev->zones[i].start + dev->zones[i].len < start)
        i++;
    /* merge every zone touching [start, end) */
    unsigned j = i;
    while (j < dev->nzones && dev->zones[j].start <= end) {
        if (dev->zones[j].start < start)
            start = dev->zones[j].start;
        if (dev->zones[j].start + dev->zones[j].len > end)
            end = dev->zones[j].start + dev->zones[j].len;
        j++;
    }
    if (j == i) {                                       /* insert at i */
        if (dev->nzones == dev->zones_cap) {
            unsigned cap = dev->zones_cap ? dev->zones_cap * 2 : 16;
            struct udf_zone *z = realloc(dev->zones, cap * sizeof(*z));
            if (!z)
                return -ENOMEM;
            dev->zones = z;
            dev->zones_cap = cap;
        }
        memmove(dev->zones + i + 1, dev->zones + i, (dev->nzones - i) * sizeof(*dev->zones));
        dev->nzones++;
    } else if (j > i + 1) {                             /* i absorbs i+1 .. j-1 */
        memmove(dev->zones + i + 1, dev->zones + j, (dev->nzones - j) * sizeof(*dev->zones));
        dev->nzones -= j - i - 1;
    }
    dev->zones[i] = (struct udf_zone){ start, end - start };
    return 0;
}

bool udf_dev_in_zone(const udf_dev_t *dev, uint64_t lba, uint64_t count)
{
    unsigned lo = 0, hi = dev->nzones;
    while (lo < hi) {                                   /* first zone ending past lba */
        unsigned mid = (lo + hi) / 2;
        if (dev->zones[mid].start + dev->zones[mid].len <= lba)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < dev->nzones && dev->zones[lo].start < lba + count;
}

int udf_dev_add_fault(udf_dev_t *dev, uint64_t start, uint32_t len, uint32_t period, uint32_t count, uint8_t ops)
{
    if (dev->nfaults >= UDF_DEV_MAX_FAULTS)
        return -ENOSPC;
    dev->faults[dev->nfaults++] = (udf_fault_t){ start, len ? len : 1, period, count ? count : 1, ops };
    return 0;
}

/* UDF_FAULTS="r:100+8,w:5000+4/40x50,c:9000+16" */
static void faults_from_env(udf_dev_t *dev)
{
    const char *g = getenv("UDF_TEST_GONE");    /* WRITES:SECONDS[:other] */
    if (g && *g) {
        unsigned long long w = 0;
        unsigned s = 0;
        char other[8] = "";
        if (sscanf(g, "%llu:%u:%7s", &w, &s, other) >= 2) {
            dev->sim_gone_after = w;
            dev->sim_gone_s = s;
            dev->sim_gone_other = !strcmp(other, "other");
        }
    }
    const char *e = getenv("UDF_FAULTS");
    if (!e || !*e)
        return;
    char *copy = strdup(e), *save = NULL;
    for (char *t = copy ? strtok_r(copy, ",", &save) : NULL; t; t = strtok_r(NULL, ",", &save)) {
        uint8_t ops = 0;
        char *c = strchr(t, ':');
        if (!c)
            continue;
        for (char *o = t; o < c; o++)
            ops |= *o == 'r' ? UDF_FAULT_READ : *o == 'w' ? UDF_FAULT_WRITE : *o == 'c' ? UDF_FAULT_CORRUPT
                   : *o == 't' ? UDF_FAULT_TORN : 0;
        unsigned long long start = 0;
        unsigned len = 1, period = 0, count = 1;
        if (sscanf(c + 1, "%llu+%u/%ux%u", &start, &len, &period, &count) >= 1 && ops)
            udf_dev_add_fault(dev, start, len, period, count, ops);
    }
    free(copy);
    if (dev->nfaults)
        fprintf(stderr, "udf: %u injected fault(s) from UDF_FAULTS\n", dev->nfaults);
}

/* Does [lba, lba+count) touch a fault with one of `ops`? The first block hit,
 * or UINT64_MAX. */
static uint64_t fault_hit(const udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t ops)
{
    uint64_t first = UINT64_MAX;
    for (unsigned i = 0; i < dev->nfaults; i++) {
        const udf_fault_t *f = &dev->faults[i];
        if (!(f->ops & ops))
            continue;
        for (uint32_t k = 0; k < f->count; k++) {
            uint64_t s = f->start + (uint64_t)k * f->period, e = s + f->len;
            if (s >= lba + count)
                break;
            if (e > lba && s < lba + count) {
                uint64_t h = s > lba ? s : lba;
                if (h < first)
                    first = h;
                break;
            }
            if (!f->period)
                break;
        }
    }
    return first;
}

/*
 * The medium itself. On an encrypted medium the block number moves past the
 * LUKS2 header and the data is encrypted on the way out (into a copy: the
 * caller's buffer stays as it is) and decrypted on the way in. Everything
 * above sees the decrypted area as the medium.
 */
static int medium_xfer(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, uint8_t *p)
{
    if (!dev->xts)
        return dev->have_mmc ? mmc_xfer_raw(dev, write, lba, count, p) : file_xfer_raw(dev, write, lba, count, p);
    size_t len = (size_t)count * dev->block_size;
    uint64_t sector = lba * (dev->block_size / 512) + dev->crypt_tweak;
    uint64_t at = lba + dev->crypt_off;
    int err;
    if (write) {
        uint8_t *q = malloc(len);
        if (!q)
            return -ENOMEM;
        memcpy(q, p, len);
        err = udf_xts_crypt(dev->xts, 1, sector, dev->crypt_unit, q, len);
        if (!err)
            err = dev->have_mmc ? mmc_xfer_raw(dev, true, at, count, q) : file_xfer_raw(dev, true, at, count, q);
        udf_crypt_wipe(q, len);
        free(q);
        return err;
    }
    err = dev->have_mmc ? mmc_xfer_raw(dev, false, at, count, p) : file_xfer_raw(dev, false, at, count, p);
    if (!err)
        err = udf_xts_crypt(dev->xts, 0, sector, dev->crypt_unit, p, len);
    return err;
}

static int raw_xfer(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, uint8_t *p)
{
    if (dev->sim_gone_s) {
        uint64_t now = mono_ns();
        if (!dev->sim_gone_until && atomic_load(&dev->writes) >= dev->sim_gone_after)
            dev->sim_gone_until = now + (uint64_t)dev->sim_gone_s * 1000000000ull;
        if (dev->sim_gone_until && now < dev->sim_gone_until)
            return -ENODEV;
    }
    if (dev->nfaults) {
        uint64_t hit = fault_hit(dev, lba, count, write ? UDF_FAULT_WRITE : UDF_FAULT_READ | UDF_FAULT_TORN);
        for (unsigned i = 0; write && i < dev->nfaults; i++)
            if (dev->faults[i].ops == UDF_FAULT_TORN && dev->faults[i].start >= lba &&
                dev->faults[i].start + dev->faults[i].len <= lba + count)
                dev->faults[i].ops = 0;
        if (hit != UINT64_MAX) {
            atomic_fetch_add(&dev->fault_hits, 1);
            tls_bad_lba = hit;
            /* unrecovered read error 03/11/00, write error 03/0C/00 */
            set_sense(dev, 3, write ? 0x0C : 0x11, 0);
            return -EIO;
        }
        if (write && fault_hit(dev, lba, count, UDF_FAULT_CORRUPT) != UINT64_MAX) {
            /* the drive reports success, but blocks in the fault hold other data */
            size_t bs = dev->block_size;
            uint8_t *q = malloc((size_t)count * bs);
            if (!q)
                return -ENOMEM;
            memcpy(q, p, (size_t)count * bs);
            for (uint32_t i = 0; i < count; i++)
                if (fault_hit(dev, lba + i, 1, UDF_FAULT_CORRUPT) != UINT64_MAX)
                    for (size_t b = 0; b < bs; b += 64)
                        q[(size_t)i * bs + b] ^= 0x5A;
            atomic_fetch_add(&dev->fault_hits, 1);
            int err = medium_xfer(dev, true, lba, count, q);
            free(q);
            return err;
        }
    }
    return medium_xfer(dev, write, lba, count, p);
}

/*
 * Media written in order (seq_grow, write_once): blocks at or past seq_end were never
 * written and read as zeros without asking the drive; a write past seq_end
 * first fills the gap with zeros, in order, at the drive's speed.
 */
/* The drive says the block was never recorded: LBA out of range, or blank check. */
static bool unrecorded_sense(const udf_dev_t *dev)
{
    return (dev->last_sense[0] == 5 && dev->last_sense[1] == 0x21) || dev->last_sense[0] == 8;
}

/* Blocks [lba, lba + count) that start in a gap between sessions: how many
 * of them are gap (0: lba is not in one; *run: how many from lba are
 * outside any gap, when it is not) */
static uint32_t in_gap(const udf_dev_t *dev, uint64_t lba, uint32_t count, uint32_t *run)
{
    uint64_t at = lba + dev->crypt_off;
    *run = count;
    for (unsigned i = 0; i < dev->ngaps; i++) {
        uint64_t s = dev->gaps[i][0], e = dev->gaps[i][1];
        if (at >= s && at < e)
            return e - at < count ? (uint32_t)(e - at) : count;
        if (s > at && s - at < *run)
            *run = (uint32_t)(s - at);
    }
    return 0;
}

static int seq_read(udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *p);
static int seq_write(udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *p, uint64_t end);

static int seq_xfer(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, uint8_t *p)
{
    uint64_t end = atomic_load(&dev->seq_end), jump = atomic_load(&dev->nwa_jump);
    if (write && dev->write_once && jump > end && lba == end) {
        /* the disc came back having recorded part of this write: what it
         * holds there must be exactly what is being written (then it is
         * written already); otherwise it is damage, set aside as such */
        uint32_t k = jump - lba < count ? (uint32_t)(jump - lba) : count;
        uint8_t *q = malloc((size_t)k * dev->block_size);
        if (!q)
            return -ENOMEM;
        int err = raw_xfer(dev, false, lba, k, q);
        bool same = !err && !memcmp(q, p, (size_t)k * dev->block_size);
        free(q);
        if (!same) {
            fprintf(stderr, "udf: blocks %llu-%llu recorded before the disc went do not hold what was being written\n",
                    (unsigned long long)lba, (unsigned long long)(lba + k - 1));
            set_sense(dev, 3, 0x0C, 0);     /* write error, every time: handled as damage */
            if (tls_bad_lba == UINT64_MAX)
                tls_bad_lba = lba;
            return -EIO;
        }
        fprintf(stderr, "udf: blocks %llu-%llu were recorded before the disc went, and are right\n",
                (unsigned long long)lba, (unsigned long long)(lba + k - 1));
        atomic_store(&dev->seq_end, lba + k);
        if (lba + k >= jump)
            atomic_store(&dev->nwa_jump, 0);
        if (k == count)
            return 0;
        lba += k, p += (size_t)k * dev->block_size, count -= k;
        end = lba;
    }
    if (write && dev->write_once && lba < end) {
        /* write-once: a block once written can never be written again */
        set_sense(dev, 5, 0x21, 2);
        return -EPERM;              /* a bug in the caller, not the medium: no retries */
    }
    if (!write) {
        uint32_t have = lba >= end ? 0 : (uint32_t)(end - lba < count ? end - lba : count);
        if (have < count)
            memset(p + (size_t)have * dev->block_size, 0, (size_t)(count - have) * dev->block_size);
        /* the gaps between sessions (run-out, lead-out, lead-in) read as
         * zeros without asking: Linux 2.4.10's usb-storage never comes
         * back from a read that starts there */
        int err = 0;
        while (have && !err) {
            uint32_t run, g = in_gap(dev, lba, have, &run);
            if (g)
                memset(p, 0, (size_t)g * dev->block_size);
            else
                err = seq_read(dev, lba, run, p);
            uint32_t n = g ? g : run;
            lba += n, p += (size_t)n * dev->block_size, have -= n;
        }
        return err;
    }
    return seq_write(dev, lba, count, p, end);
}

/* a recorded run of a write-once disc (no gap between sessions in it) */
static int seq_read(udf_dev_t *dev, uint64_t lba, uint32_t have, uint8_t *p)
{
    {
        int err = raw_xfer(dev, false, lba, have, p);
        if (err && dev->write_once && dev->have_mmc && unrecorded_sense(dev)) {
            /* a write-once disc has unreadable link blocks between recorded
             * runs (and before the next writable address): those read as
             * zeros, any other error stays an error */
            err = 0;
            for (uint32_t i = 0; i < have && !err; i++) {
                uint8_t *q = p + (size_t)i * dev->block_size;
                err = raw_xfer(dev, false, lba + i, 1, q);
                if (err && unrecorded_sense(dev)) {
                    memset(q, 0, dev->block_size);
                    err = 0;
                }
            }
        }
        return err;
    }
}

static int seq_write(udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *p, uint64_t end)
{
    if (lba > end && dev->write_once && dev->have_mmc) {
        /* the gap may be where the drive already put a linking block: then
         * it continues after it, and those blocks stay unrecorded (they
         * read as zeros) */
        uint32_t nwa;
        if (udf_mmc_next_writable(dev->fd, dev->mmc.track, &nwa) == 0 && nwa >= dev->crypt_off &&
            nwa - dev->crypt_off > end && nwa - dev->crypt_off <= lba) {
            if (!dev->link_said)
                fprintf(stderr, "udf: the drive left blocks %llu-%llu unrecorded (linking): writing goes on after them\n",
                        (unsigned long long)end, (unsigned long long)(nwa - dev->crypt_off - 1));
            dev->link_said = true;
            end = nwa - dev->crypt_off;
            atomic_store(&dev->seq_end, end);
        }
    }
    if (lba > end) {
        uint32_t zn = atomic_load(&dev->max_xfer);
        if (zn == 0)
            zn = 256;                       /* files and block devices */
        uint8_t *z = calloc(zn, dev->block_size);
        if (!z)
            return -ENOMEM;
        int err = 0;
        while (end < lba && !err) {
            uint32_t n = lba - end < zn ? (uint32_t)(lba - end) : zn;
            err = raw_xfer(dev, true, end, n, z);
            if (err && tls_bad_lba == UINT64_MAX)
                tls_bad_lba = end;          /* the gap: written in order, so the failure is at its start */
            if (!err) {
                end += n;
                atomic_store(&dev->seq_end, end);
                atomic_fetch_add(&dev->blocks_filled, n);
            }
        }
        free(z);
        if (err)
            return err;
    }
    int err = raw_xfer(dev, true, lba, count, p);
    if (!err && lba + count > end)
        atomic_store(&dev->seq_end, lba + count);
    return err;
}

/* One full transfer. Returns 0 or -errno. */
static int xfer_once(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, void *buf)
{
    if (dev->seq_grow || dev->write_once)
        return seq_xfer(dev, write, lba, count, buf);
    return raw_xfer(dev, write, lba, count, buf);
}

/* ------------------------------------------------------------------------- */
/* The medium gone, and back                                                 */
/* ------------------------------------------------------------------------- */

void udf_dev_set_identity(udf_dev_t *dev, uint64_t lba, const void *block)
{
    udf_sha256(block, dev->block_size, dev->ident);
    dev->ident_lba = lba;
    dev->have_ident = true;
}

void udf_dev_stop_waiting(udf_dev_t *dev)
{
    atomic_store(&dev->stop_waiting, true);
}

void udf_dev_thread_patient(bool on)
{
    tls_patient = on;
}

/* The error says the medium or the drive went away, not that the disc is bad. */
static bool gone_error(udf_dev_t *dev, int err)
{
    if (err == -ENODEV || err == -ENXIO || err == -ESHUTDOWN || err == -ENOMEDIUM ||
        err == -ENOTTY || err == -EBADF)
        return true;
    if (dev->have_mmc && (err == -EAGAIN || err == -EIO)) {
        const uint8_t *s = dev->last_sense;
        if (s[0] == 2 && s[1] == 0x3A)                  /* medium not present */
            return true;
        if (s[0] == 6 && (s[1] == 0x28 || s[1] == 0x29)) /* medium may have changed, reset */
            return true;
    }
    if (dev->kind == UDF_DEV_BLOCK && err == -EIO && dev->path) {
#ifdef _WIN32
        if (!udf_win_present(dev->fd))
            return true;
#else
        /* a disk unplugged: its node is gone or is another device now */
        struct stat a, b;
        if (stat(dev->path, &a) < 0 || fstat(dev->fd, &b) < 0 || a.st_rdev != b.st_rdev)
            return true;
#endif
    }
    return false;
}

/* Let the drive go: its tray opens again (the kernel locks it while the
 * drive is open), a USB drive can be unplugged and plugged back. Other
 * threads' commands meanwhile fail at once and wait here too. */
static void release_drive(udf_dev_t *dev)
{
    if (dev->have_mmc) {
        uint8_t cdb[6] = { 0x1E, 0, 0, 0, 0, 0 }, sense[3];     /* ALLOW MEDIUM REMOVAL */
        udf_mmc_cmd(dev->fd, cdb, sizeof(cdb), 0, NULL, 0, 5000, sense);
    }
    int nul = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (nul >= 0) {
        dup2(nul, dev->fd);
        close(nul);
    }
}

/* Is the medium in fd the one that went away? Its primary volume
 * descriptor, read (and decrypted) as the volume layer read it. */
static bool same_medium(udf_dev_t *dev, int fd, bool mmc)
{
    if (dev->sim_gone_other)
        return false;
    if (!dev->have_ident)
        return true;            /* nothing to compare yet (opening): the same path only */
    uint32_t bs = dev->block_size;
    uint8_t *b = malloc(bs), h[32];
    uint64_t at = dev->ident_lba + dev->crypt_off;
    int err;
    if (!b)
        return false;
    if (mmc) {
        uint8_t cdb[10] = { 0x28, 0, (uint8_t)(at >> 24), (uint8_t)(at >> 16), (uint8_t)(at >> 8), (uint8_t)at,
                            0, 0, 1, 0 }, sense[3];
        err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, b, bs, MMC_RW_TIMEOUT, sense);
    } else {
        err = pread(fd, b, bs, (off_t)(at * bs)) == (ssize_t)bs ? 0 : -EIO;
    }
    if (!err && dev->xts)
        err = udf_xts_crypt(dev->xts, 0, dev->ident_lba * (bs / 512) + dev->crypt_tweak, dev->crypt_unit, b, bs);
    if (!err)
        udf_sha256(b, bs, h);
    free(b);
    return !err && !memcmp(h, dev->ident, 32);
}

/* One look for the medium: at its path, then (an optical drive that came
 * back under another name) in every optical drive. 0: back. */
static int try_reopen(udf_dev_t *dev)
{
    if (dev->sim_gone_s && mono_ns() < dev->sim_gone_until)
        return -ENODEV;
    char cand[24], drive[16];
    for (int i = -1; i < 84; i++) {
        const char *p = dev->path;
        if (i >= 0) {
            if (dev->kind != UDF_DEV_OPTICAL)
                break;
            if (i < 64)
                snprintf(cand, sizeof(cand), i < 32 ? "/dev/sr%d" : "/dev/scd%d", i % 32);  /* (scdN: before 2010) */
            else
                snprintf(cand, sizeof(cand), "/dev/hd%c", 'a' + i - 64);                    /* (ide-cd) */
            p = cand;
        }
        int fd = open(p, (dev->read_only || dev->kind == UDF_DEV_OPTICAL ? O_RDONLY : O_RDWR) |
                         (dev->kind == UDF_DEV_OPTICAL ? O_NONBLOCK : 0) | O_CLOEXEC);
        if (fd < 0)
            continue;
        struct stat st;
        bool ok = fstat(fd, &st) == 0;
        udf_mmc_info_t m;
        if (ok && dev->kind == UDF_DEV_OPTICAL) {
            wait_ready(fd, 60);
            memset(&m, 0, sizeof(m));
            ok = S_ISBLK(st.st_mode) && optical_name(st.st_rdev, drive) &&
                 udf_mmc_probe(fd, &m) == 0 && m.profile != MMC_PROF_NONE;
        }
        if (ok && i >= 0 && !dev->have_ident)
            ok = false;         /* another drive: only with a fingerprint to compare */
        if (ok && !same_medium(dev, fd, dev->kind == UDF_DEV_OPTICAL)) {
            if (i < 0 && !dev->other_said)
                fprintf(stderr, "udf: %s holds another disc: still waiting for this one\n", p);
            if (i < 0)
                dev->other_said = true;
            ok = false;
        }
        if (!ok) {
            close(fd);
            continue;
        }
        if (dev->kind == UDF_DEV_OPTICAL && !dev->read_only) {
            if (dev->spd_x)
                limit_speed(fd, &m, dev->spd_x, dev->spd_auto, dev->spd_improve);
            uint64_t nwa = m.nwa_valid && m.next_writable > dev->crypt_off ? m.next_writable - dev->crypt_off : 0;
            uint64_t end = atomic_load(&dev->seq_end);
            if ((dev->write_once || dev->seq_grow) && nwa > end) {
                /* the drive recorded part of the interrupted write before
                 * the disc went: a DVD-RW in order may write there again;
                 * on a write-once disc those blocks are read back and
                 * compared with what was being written (seq_xfer) */
                fprintf(stderr, "udf: the disc recorded blocks %llu-%llu before it went: %s\n",
                        (unsigned long long)end, (unsigned long long)(nwa - 1),
                        dev->write_once ? "they are checked against what was being written"
                                        : "they are written again");
                if (dev->write_once)
                    atomic_store(&dev->nwa_jump, nwa);
                else
                    atomic_store(&dev->seq_end, nwa);
            }
        }
        dup2(fd, dev->fd);
        close(fd);
        snprintf(dev->node, sizeof(dev->node), "%s", i >= 0 ? p : "");
        if (dev->kind == UDF_DEV_OPTICAL)
            udf_mmc_drive_name(dev->fd, dev->drive, sizeof(dev->drive));
        if (i >= 0)
            fprintf(stderr, "udf: the disc is now in %s\n", p);
        return 0;
    }
    return -ENODEV;
}

/*
 * The medium went away under a command: release the drive and wait for the
 * same medium, looking every two seconds. 0: it is back, the command can be
 * sent again; otherwise the error to give (after the wait).
 */
static int wait_medium(udf_dev_t *dev, unsigned gen, int err)
{
    if (!dev->absent_mu_ok || atomic_load(&dev->abandoned))
        return err;
    bool patient = tls_patient || tls_fua;
    unsigned limit = patient ? dev->wait_medium_s : dev->wait_read_s;
    uint64_t t0 = mono_ns(), deadline = limit ? t0 + (uint64_t)limit * 1000000000ull : UINT64_MAX;
    unsigned tries = 0;
    for (;;) {
        pthread_mutex_lock(&dev->absent_mu);
        if (atomic_load(&dev->generation) != gen) {     /* another thread saw it back */
            pthread_mutex_unlock(&dev->absent_mu);
            return 0;
        }
        if (!atomic_load(&dev->absent)) {
            atomic_store(&dev->absent, true);
            atomic_fetch_add(&dev->absences, 1);
            release_drive(dev);
            fprintf(stderr, "udf: the %s is gone (%s, sense %02X/%02X/%02X): the drive is released; "
                    "waiting for the same %s (writes kept)\n",
                    dev->kind == UDF_DEV_OPTICAL ? "disc" : "medium", strerror(-err), dev->last_sense[0],
                    dev->last_sense[1], dev->last_sense[2], dev->kind == UDF_DEV_OPTICAL ? "disc" : "medium");
        }
        int r = try_reopen(dev);
        tries++;
        bool other = dev->other_said;
        if (r == 0) {
            dev->other_said = false;
            atomic_store(&dev->absent, false);
            atomic_fetch_add(&dev->generation, 1);
            atomic_fetch_add(&dev->comebacks, 1);
            fprintf(stderr, "udf: the same %s is back (after %llu s): going on\n",
                    dev->kind == UDF_DEV_OPTICAL ? "disc" : "medium",
                    (unsigned long long)((mono_ns() - t0) / 1000000000ull));
        }
        pthread_mutex_unlock(&dev->absent_mu);
        if (r == 0)
            return 0;
        /* Give up when both the time and a few looks have passed, whichever
         * comes last: after a suspend or hibernation the time may be gone
         * with the drive not yet back. Past the time, the last looks are
         * spaced out to let the drive recover. */
        uint64_t now = mono_ns();
        bool overtime = now >= deadline ||
                        (atomic_load(&dev->stop_waiting) && now - t0 > 300 * 1000000000ull);
        if (overtime && tries >= MEDIUM_MIN_TRIES) {
            if (atomic_load(&dev->stop_waiting) && !atomic_load(&dev->abandoned)) {
                atomic_store(&dev->abandoned, true);
                fprintf(stderr, "udf: the %s did not come back: giving up\n",
                        dev->kind == UDF_DEV_OPTICAL ? "disc" : "medium");
            }
            return err;
        }
        /* Each look asks every drive something. After a minute, or with
         * another disc in the drive, who uses it now is left alone more. */
        sleep_ns((overtime ? 20000 : other || tries > 30 ? 10000 : 2000) * 1000000ull);
    }
}

static int xfer(udf_dev_t *dev, bool write, uint64_t lba, uint32_t count, void *buf)
{
    if (dev->fd < 0 || !buf || count == 0)
        return -EINVAL;
    if (write && dev->read_only)
        return -EROFS;
    if (lba + count > dev->total_blocks)
        return -ENOSPC;
    if (dev->nzones && !(tls_rescue && !write) && udf_dev_in_zone(dev, lba, count)) {
        /* a damaged zone: never send the drive back into it */
        atomic_fetch_add(&dev->zone_refusals, 1);
        set_sense(dev, 3, write ? 0x0C : 0x11, 0);
        return -EIO;
    }

    int err = 0;
    uint64_t t0 = mono_ns();
    unsigned retries = tls_rescue ? 0 : dev->max_retries;
again:;
    unsigned gen = atomic_load(&dev->generation);
    tls_bad_lba = UINT64_MAX;
    memset(tls_sense, 0, sizeof(tls_sense));
    for (unsigned attempt = 0; attempt <= retries; attempt++) {
        if (attempt > 0)
            sleep_ns(RETRY_PAUSE_MS * 1000000ull);

        if (write && dev->fault_end > dev->fault_start &&
            lba < dev->fault_end && lba + count > dev->fault_start)
            err = -EIO;     /* injected fault */
        else
            err = xfer_once(dev, write, lba, count, buf);

        if (err == 0 || (err != -EIO && err != -EAGAIN))
            break;          /* success, or an error that retrying will not fix */
        if (gone_error(dev, err))
            break;          /* not the disc's fault: waited for below */
    }
    if (err && gone_error(dev, err) && wait_medium(dev, gen, err) == 0)
        goto again;

    atomic_fetch_add(write ? &dev->ns_write : &dev->ns_read, mono_ns() - t0);
    if (err) {
        atomic_fetch_add(&dev->errors, 1);
    } else if (write) {
        atomic_fetch_add(&dev->writes, 1);
        atomic_fetch_add(&dev->blocks_written, count);
        if (dev->sim_write_bps)
            sleep_ns((uint64_t)count * dev->block_size * 1000000000ull / dev->sim_write_bps);
    } else {
        atomic_fetch_add(&dev->reads, 1);
        atomic_fetch_add(&dev->blocks_read, count);
    }

    if (dev->trace && err == 0)
        dev->trace(dev->trace_arg, write ? UDF_DEV_OP_WRITE : UDF_DEV_OP_READ, lba, count, buf);
    return err;
}

/*
 * A read of an optical disc failed with a medium error: old discs often give
 * a weak sector back if asked again, slowly. The range is read again block
 * by block, each up to READ_RESCUE_TRIES times with a pause, with the drive
 * reading at the medium's base speed meanwhile. Stops at the first block
 * that never comes back (a dead stretch costs one block's attempts, not
 * the whole range's).
 */
#define READ_RESCUE_TRIES 8
#define READ_RESCUE_PAUSE_MS 1000

static pthread_mutex_t unreadable_lock = PTHREAD_MUTEX_INITIALIZER;

static bool known_unreadable(udf_dev_t *dev, uint64_t lba)
{
    bool r = false;
    pthread_mutex_lock(&unreadable_lock);
    for (unsigned i = 0; i < dev->nunreadable && !r; i++)
        r = dev->unreadable[i] == lba;
    pthread_mutex_unlock(&unreadable_lock);
    return r;
}

static void note_unreadable(udf_dev_t *dev, uint64_t lba)
{
    pthread_mutex_lock(&unreadable_lock);
    unsigned n = sizeof(dev->unreadable) / sizeof(dev->unreadable[0]);
    dev->unreadable[dev->nunreadable < n ? dev->nunreadable++ : (unsigned)(lba % n)] = lba;
    pthread_mutex_unlock(&unreadable_lock);
}

static int read_rescue(udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *buf)
{
    unsigned wk = 0, recovered = 0;
    uint8_t s[3];
    if (udf_mmc_write_speed(dev->fd, &wk) || !wk)
        wk = 0xFFFF;
    bool slowed = udf_mmc_set_speeds_kbs(dev->fd, &dev->mmc, udf_mmc_base_kbs(dev->mmc.profile), wk, s) == 0;
    int err = 0;
    uint64_t bad = 0;
    for (uint32_t i = 0; i < count && !err; i++) {
        int e = -EIO, t = 0;
        if (known_unreadable(dev, lba + i)) {
            err = -EIO;
            bad = lba + i;
            break;
        }
        for (t = 0; t < READ_RESCUE_TRIES && e; t++) {
            if (t)
                sleep_ns(READ_RESCUE_PAUSE_MS * 1000000ull);
            e = udf_dev_rescue_read(dev, lba + i, buf + (size_t)i * dev->block_size);
        }
        if (e) {
            err = e;
            bad = lba + i;
            note_unreadable(dev, bad);
        } else if (t > 1) {
            recovered++;
        }
    }
    if (slowed)
        udf_mmc_set_speeds_kbs(dev->fd, &dev->mmc, 0xFFFFFFFF, wk, s);
    if (err)
        fprintf(stderr, "udf: block %llu unreadable after %d slow attempts\n", (unsigned long long)bad,
                READ_RESCUE_TRIES);
    else
        fprintf(stderr, "udf: blocks %llu-%llu read on a second, slower pass (%u weak block(s) recovered)\n",
                (unsigned long long)lba, (unsigned long long)(lba + count - 1), recovered);
    return err;
}

int udf_dev_read(udf_dev_t *dev, uint64_t lba, uint32_t count, void *buf)
{
    int err = xfer(dev, false, lba, count, buf);
    uint8_t s[3];
    udf_dev_thread_sense(s);
    if (err == -EIO && dev->have_mmc && s[0] && udf_dev_failure_kind(s) == UDF_FAIL_MEDIUM &&
        !(dev->nzones && udf_dev_in_zone(dev, lba, count))) {
        fprintf(stderr, "udf: read of blocks %llu-%llu failed (sense %02X/%02X/%02X: medium error); reading them again, slowly\n",
                (unsigned long long)lba, (unsigned long long)(lba + count - 1), s[0], s[1], s[2]);
        err = read_rescue(dev, lba, count, buf);
        if (!err)
            return 0;
        udf_dev_thread_sense(s);
        return err;
    }
    if (err && dev->nzones && udf_dev_in_zone(dev, lba, count))
        fprintf(stderr, "udf: read of blocks %llu-%llu not sent to the drive: inside a damaged zone\n",
                (unsigned long long)lba, (unsigned long long)(lba + count - 1));
    else if (err && s[0])       /* the drive answered with an error */
        fprintf(stderr, "udf: read of blocks %llu-%llu failed (sense %02X/%02X/%02X: %s)\n",
                (unsigned long long)lba, (unsigned long long)(lba + count - 1), s[0], s[1], s[2],
                udf_dev_failure_kind(s) == UDF_FAIL_MEDIUM ? "medium error"
                : udf_dev_failure_kind(s) == UDF_FAIL_REFUSED ? "refused by the drive" : strerror(-err));
    return err;
}

int udf_dev_read_once(udf_dev_t *dev, uint64_t lba, uint32_t count, void *buf)
{
    tls_rescue = true;
    int err = xfer(dev, false, lba, count, buf);
    tls_rescue = false;
    return err;
}

int udf_dev_rescue_read(udf_dev_t *dev, uint64_t lba, void *buf)
{
    return udf_dev_read_once(dev, lba, 1, buf);
}

/* Read [lba, lba+count) for a read-modify-write; blocks never written (blank,
 * or past the formatted part of a quick-formatted DVD-RW) read as zeros. */
static int rmw_read(udf_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *p)
{
    if (count == 0)
        return 0;
    int err = xfer(dev, false, lba, count, p);
    if (err && (dev->last_sense[0] == 8 ||                          /* BLANK CHECK */
                (dev->last_sense[0] == 5 && dev->last_sense[1] == 0x21) || /* LBA out of range */
                (dev->last_sense[0] == 3 && dev->last_sense[1] == 0x11 &&
                 dev->mmc.profile == MMC_PROF_DVD_RW_RO))) {        /* unrecorded packet */
        memset(p, 0, (size_t)count * dev->block_size);
        err = 0;
    }
    if (err == -EIO && dev->fill_unreadable) {
        for (uint32_t i = 0; i < count; i++) {
            uint8_t *q = p + (size_t)i * dev->block_size;
            if (udf_dev_rescue_read(dev, lba + i, q) && udf_dev_rescue_read(dev, lba + i, q)) {
                memset(q, 0, dev->block_size);
                fprintf(stderr, "udf: block %llu cannot be read: written as zeros\n", (unsigned long long)(lba + i));
            }
        }
        err = 0;
    }
    return err;
}

int udf_dev_write(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *buf)
{
    uint64_t wu = dev->write_unit, sh = dev->align_shift;
    if (!dev->have_mmc || wu <= 1 || count == 0 || dev->read_only)
        return xfer(dev, true, lba, count, (void *)buf);

    /* Optical media take whole write units only: complete a partial one from
     * the medium. Callers are single writers per unit (the block cache's
     * writer thread, mkudf26), so no unit is modified twice at once. */
    uint64_t a = (lba + sh) / wu * wu, b = ((lba + count - 1 + sh) / wu + 1) * wu - sh;
    a = a >= sh ? a - sh : 0;
    if (b > dev->total_blocks)
        b = dev->total_blocks;
    if (a == lba && b == lba + count)
        return xfer(dev, true, lba, count, (void *)buf);

    uint8_t *t = malloc((size_t)(b - a) * dev->block_size);
    if (!t)
        return -ENOMEM;
    int err = rmw_read(dev, a, (uint32_t)(lba - a), t);
    if (!err)
        err = rmw_read(dev, lba + count, (uint32_t)(b - lba - count), t + (lba + count - a) * dev->block_size);
    if (!err) {
        memcpy(t + (lba - a) * dev->block_size, buf, (size_t)count * dev->block_size);
        err = xfer(dev, true, a, (uint32_t)(b - a), t);
    }
    free(t);
    return err;
}

int udf_dev_verify(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *expect, uint8_t *scratch,
                   uint64_t *bad)
{
    return udf_dev_verify_ex(dev, lba, count, expect, scratch, bad, true);
}

/* fua false: plain reads, for blocks written long enough ago to have left
 * the drive's buffer. FUA costs a disc revolution per command on some drives
 * (measured on a Panasonic UJ260: 64 KiB reads 1.27 MB/s with FUA, 5.1 MB/s
 * without), and behind a USB 2 bridge commands are that small. */
int udf_dev_verify_ex(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *expect, uint8_t *scratch,
                      uint64_t *bad, bool fua)
{
    tls_fua = dev->have_mmc && fua;
    int err = xfer(dev, false, lba, count, scratch);
    tls_fua = false;
    *bad = lba;
    if (err)
        return err;
    size_t bs = dev->block_size;
    for (uint32_t i = 0; i < count; i++)
        if (memcmp(scratch + i * bs, (const uint8_t *)expect + i * bs, bs)) {
            *bad = tls_bad_lba = lba + i;
            const uint8_t *x = (const uint8_t *)expect + i * bs, *g = scratch + i * bs;
            size_t first = 0, ndiff = 0;
            for (size_t k = bs; k-- > 0;)
                if (x[k] != g[k])
                    first = k, ndiff++;
            fprintf(stderr, "udf: verify: block %llu (in a run of %u from %llu): %zu bytes differ, the first at %zu"
                    " (written %02X, read %02X)\n", (unsigned long long)(lba + i), count, (unsigned long long)lba,
                    ndiff, first, x[first], g[first]);
            const char *dump = getenv("UDF_VERIFY_DUMP");
            if (dump) {
                FILE *f = fopen(dump, "ab");
                if (f) {
                    fwrite(x, 1, bs, f);
                    fwrite(g, 1, bs, f);
                    fclose(f);
                }
            }
            atomic_fetch_add(&dev->verify_errors, 1);
            set_sense(dev, 3, 0x0C, 0);
            return -EIO;
        }
    atomic_fetch_add(&dev->blocks_verified, count);
    return 0;
}

/* SCSI SYNCHRONIZE CACHE (10): flush the drive's internal write buffer. */
static int scsi_sync_cache(int fd)
{
    uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t sk[3] = { 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 0, NULL, 0, SYNC_CACHE_TIMEOUT, sk);
    if (err)
        return err;
    /* Some drives answer it at once and keep writing (a DVD-RAM, which the
     * drive verifies): a read then gets 02/04/08 long write in progress, which
     * Linux 2.6.8 to 2.6.11 fail without retrying. Wait until the drive is
     * ready, up to a minute, so that whoever reads next reads. */
    for (int i = 0; i < 600; i++) {
        uint8_t tur[6] = { 0 }, s[3] = { 0 };
        if (udf_mmc_cmd(fd, tur, sizeof(tur), 0, NULL, 0, 10000, s) == 0 ||
            !(s[0] == 2 && s[1] == 4 && (s[2] == 7 || s[2] == 8)))
            break;
        sleep_ns(100 * 1000000ull);
    }
    return 0;
}

int udf_dev_sync(udf_dev_t *dev)
{
    if (dev->fd < 0)
        return -EINVAL;
    if (dev->read_only)
        return 0;

    int err = 0;
    uint64_t t0 = mono_ns();
    if (!dev->have_mmc && fsync(dev->fd) < 0)
        err = -errno;
    if (!err && dev->kind == UDF_DEV_OPTICAL)
        err = scsi_sync_cache(dev->fd);
    atomic_fetch_add(&dev->ns_sync, mono_ns() - t0);

    if (err)
        atomic_fetch_add(&dev->errors, 1);
    else
        atomic_fetch_add(&dev->syncs, 1);
    if (dev->trace && err == 0)
        dev->trace(dev->trace_arg, UDF_DEV_OP_SYNC, 0, 0, NULL);
    return err;
}

void udf_dev_stats(const udf_dev_t *dev, char *buf, size_t len)
{
    uint64_t bs = dev->block_size;
    udf_dev_t *d = (udf_dev_t *)(uintptr_t)dev;         /* (read only: atomic_load of a const is not in every compiler) */
#define N(x) ((unsigned long long)atomic_load(&d->x))
    snprintf(buf, len,
             "reads %llu (%.1f MB, %.1f s), writes %llu (%.1f MB, %.1f s), syncs %llu (%.1f s), "
             "gap fill %.1f MB, verified %.1f MB (%llu wrong), errors %llu, max blocks/command %u",
             N(reads), (double)N(blocks_read) * bs / 1e6, (double)N(ns_read) / 1e9,
             N(writes), (double)N(blocks_written) * bs / 1e6, (double)N(ns_write) / 1e9,
             N(syncs), (double)N(ns_sync) / 1e9, (double)N(blocks_filled) * bs / 1e6,
             (double)N(blocks_verified) * bs / 1e6, N(verify_errors),
             N(errors), (unsigned)atomic_load(&d->max_xfer));
#undef N
}

void udf_dev_set_write_once(udf_dev_t *dev, uint64_t written, uint64_t total_blocks)
{
    dev->write_once = true;
    if (!dev->have_mmc && udf_dev_test_link_gap)
        dev->link_gap = udf_dev_test_link_gap;
    atomic_store(&dev->seq_end, written);
    if (total_blocks > dev->total_blocks)
        dev->total_blocks = total_blocks;
}

/* ---------- encrypted media (LUKS2) ---------- */

static pthread_mutex_t crypt_lock = PTHREAD_MUTEX_INITIALIZER;
static char *crypt_pass;
static size_t crypt_pass_len;
static char crypt_why[256];

/* volume keys found in this process, by medium */
#define KEY_CACHE 4
static struct key_cache { char path[4096]; udf_luks2_t l; } key_cache[KEY_CACHE];
static unsigned key_cache_n;

void udf_dev_set_passphrase(const char *pass, size_t len)
{
    pthread_mutex_lock(&crypt_lock);
    if (crypt_pass) {
        udf_crypt_wipe(crypt_pass, crypt_pass_len);
        free(crypt_pass);
    }
    crypt_pass = NULL;
    crypt_pass_len = 0;
    if (pass && (crypt_pass = malloc(len + 1))) {
        memcpy(crypt_pass, pass, len);
        crypt_pass_len = len;
    }
    pthread_mutex_unlock(&crypt_lock);
}

const char *udf_dev_crypt_why(void) { return crypt_why; }

void udf_dev_set_raw(bool raw) { tls_raw_open = raw; }

/* bytes of the medium as it is (no decryption), through the usual transfers */
static int dev_bytes(udf_dev_t *dev, bool write, uint64_t off, void *buf, size_t len)
{
    uint32_t bs = dev->block_size;
    uint64_t first = off / bs, last = (off + len + bs - 1) / bs;
    uint32_t n = (uint32_t)(last - first);
    uint8_t *t = malloc((size_t)n * bs);
    int err = 0;
    if (!t)
        return -ENOMEM;
    if (!write || off % bs || len % bs)
        err = udf_dev_read(dev, first, n, t);
    if (!err) {
        if (write) {
            memcpy(t + (off - first * bs), buf, len);
            err = udf_dev_write(dev, first, n, t);     /* whole packets on packet media */
        } else {
            memcpy(buf, t + (off - first * bs), len);
        }
    }
    free(t);
    return err;
}

static int luks_read(void *arg, uint64_t off, void *buf, size_t len) { return dev_bytes(arg, false, off, buf, len); }

static void cache_put(const char *rp, const udf_luks2_t *l)
{
    unsigned i;
    for (i = 0; i < key_cache_n && strcmp(key_cache[i].path, rp); i++)
        ;
    if (i == KEY_CACHE)
        i = KEY_CACHE - 1;
    else if (i == key_cache_n)
        key_cache_n++;
    snprintf(key_cache[i].path, sizeof(key_cache[i].path), "%s", rp);
    key_cache[i].l = *l;
}

/* the medium is a LUKS2 container: open it and show its encrypted area */
static int crypt_attach(udf_dev_t *dev, const char *path)
{
    char rp[4096];
    udf_luks2_t l;
    uint32_t bs = dev->block_size;
    unsigned i;
    int err = 0, found = 0;

    if (tls_raw_open || !udf_luks2_probe(luks_read, dev))
        return 0;
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    pthread_mutex_lock(&crypt_lock);
    crypt_why[0] = 0;
    for (i = 0; i < key_cache_n && !found; i++)
        if (!strcmp(key_cache[i].path, rp)) {
            l = key_cache[i].l;
            found = 1;
        }
    if (!found) {
        if (!crypt_pass) {
            snprintf(crypt_why, sizeof(crypt_why), "the medium is encrypted (LUKS2): a passphrase is needed");
            err = -ENOKEY;
        } else {
            err = udf_luks2_open(luks_read, dev, crypt_pass, crypt_pass_len, &l, crypt_why, sizeof(crypt_why));
            if (!err)
                cache_put(rp, &l);
        }
    }
    pthread_mutex_unlock(&crypt_lock);

    if (!err && (l.data_offset % bs || l.sector_size > bs || bs % l.sector_size)) {
        snprintf(crypt_why, sizeof(crypt_why),
                 "the encryption unit (%u bytes) or the data offset does not fit blocks of %u bytes",
                 l.sector_size, bs);
        err = -ENOTSUP;
    }
    if (!err && l.data_offset / bs >= dev->total_blocks) {
        snprintf(crypt_why, sizeof(crypt_why), "the encrypted area starts past the end of the medium");
        err = -EINVAL;
    }
    if (!err && !(dev->xts = udf_xts_new(l.key, l.key_size, &err)))
        snprintf(crypt_why, sizeof(crypt_why), "AES-XTS is not available from the system: %s", strerror(-err));
    if (err) {
        udf_crypt_wipe(&l, sizeof(l));
        close(dev->fd);
        dev->fd = -1;
        return err;
    }

    uint64_t off = l.data_offset / bs;
    dev->crypt_off = off;
    dev->crypt_unit = l.sector_size;
    dev->crypt_tweak = l.iv_tweak;
    dev->total_blocks -= off;
    if (l.data_size && l.data_size / bs < dev->total_blocks)
        dev->total_blocks = l.data_size / bs;
#define SHIFT(x) ((x) = (x) > off ? (x) - off : 0)
    if (dev->write_end)
        SHIFT(dev->write_end);
    if (dev->mmc.cd_leadout)
        SHIFT(dev->mmc.cd_leadout);
    if (dev->last_recorded)
        SHIFT(dev->last_recorded);
    SHIFT(dev->session_start);
#undef SHIFT
    uint64_t se = atomic_load(&dev->seq_end);
    atomic_store(&dev->seq_end, se > off ? se - off : 0);
    if (dev->write_unit > 1)
        dev->align_shift = (uint32_t)((dev->align_shift + off) % dev->write_unit);
    udf_crypt_wipe(&l, sizeof(l));
    return 0;
}

int udf_dev_is_encrypted(const char *path)
{
    udf_dev_t d;
    int err, r;
    tls_raw_open = true;
    err = udf_dev_open(&d, path, true, 2048);
    tls_raw_open = false;
    if (err)
        return err;
    r = udf_luks2_probe(luks_read, &d);
    udf_dev_close(&d);
    return r;
}

int udf_dev_open_ask(udf_dev_t *dev, const char *path, bool read_only, uint32_t block_size, const char *keyfile)
{
    int err = udf_dev_open(dev, path, read_only, block_size), tries = 0;
    while ((err == -ENOKEY || (err == -EACCES && !keyfile && tries > 0)) && tries < 3) {
        char pass[1024];
        int n;
        if (err == -EACCES)
            fprintf(stderr, "No key slot opens with this passphrase.\n");
        n = udf_crypt_read_pass(keyfile, "Passphrase for the encrypted medium: ", 0, pass, sizeof(pass));
        if (n < 0) {
            snprintf(crypt_why, sizeof(crypt_why), "the medium is encrypted and no passphrase could be read (%s)",
                     strerror(-n));
            return -ENOKEY;
        }
        udf_dev_set_passphrase(pass, (size_t)n);
        udf_crypt_wipe(pass, sizeof(pass));
        err = udf_dev_open(dev, path, read_only, block_size);
        tries++;
        if (keyfile)
            break;
    }
    return err;
}

static int key_cached(const char *path)
{
    char rp[4096];
    unsigned i;
    int r = 0;
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    pthread_mutex_lock(&crypt_lock);
    for (i = 0; i < key_cache_n && !r; i++)
        r = !strcmp(key_cache[i].path, rp);
    pthread_mutex_unlock(&crypt_lock);
    return r;
}

int udf_dev_volume_key(const char *path, udf_luks2_t *out)
{
    char rp[4096];
    unsigned i;
    int err = -ENOKEY;
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    pthread_mutex_lock(&crypt_lock);
    for (i = 0; i < key_cache_n && err; i++)
        if (!strcmp(key_cache[i].path, rp)) {
            *out = key_cache[i].l;
            err = 0;
        }
    pthread_mutex_unlock(&crypt_lock);
    return err;
}

int udf_dev_unlock(const char *path, const char *keyfile)
{
    static const uint32_t sizes[] = { 2048, 4096, 512 };   /* a drive takes 2048 only */
    int enc = udf_dev_is_encrypted(path), err = 0;
    if (enc <= 0)
        return enc;
    for (unsigned i = 0; i < 3 && !key_cached(path); i++) {
        udf_dev_t d;
        err = udf_dev_open_ask(&d, path, true, sizes[i], keyfile);
        if (err == 0)
            udf_dev_close(&d);
        if (err == -ENOKEY || err == -EACCES)
            return err;             /* the passphrase, not the block size */
        if (err && err != -EINVAL && err != -ENOTSUP)
            break;                  /* memory, I/O: another block size will not help, and its
                                     * error would hide this one */
    }
    if (key_cached(path))
        return 0;
    if (!crypt_why[0])
        snprintf(crypt_why, sizeof(crypt_why), "cannot open the medium: %s", strerror(-err));
    return err ? err : -EIO;
}

/* the header area is built in memory and written once, in order: a
 * write-once disc takes nothing else */
struct hdr_buf { uint8_t *p; size_t len; };

static int hdr_write(void *arg, uint64_t off, const void *buf, size_t len)
{
    struct hdr_buf *h = arg;
    if (off + len > h->len)
        return -ENOSPC;
    memcpy(h->p + off, buf, len);
    return 0;
}

int udf_dev_encrypt(const char *path, uint32_t block_size, const udf_luks2_params_t *prm, uint64_t *data_off)
{
    udf_dev_t d;
    udf_luks2_t l;
    udf_luks2_params_t p = *prm;
    char rp[4096];
    int err;

    crypt_why[0] = 0;
    if (!crypt_pass) {
        snprintf(crypt_why, sizeof(crypt_why), "no passphrase given");
        return -ENOKEY;
    }
    tls_raw_open = true;
    err = udf_dev_open(&d, path, false, block_size);
    tls_raw_open = false;
    if (err) {
        snprintf(crypt_why, sizeof(crypt_why), "cannot open the medium: %s",
                 err == -EROFS && d.mmc.why_not ? d.mmc.why_not : strerror(-err));
        return err;
    }
    if (d.write_once && atomic_load(&d.seq_end) != 0) {
        udf_dev_close(&d);
        snprintf(crypt_why, sizeof(crypt_why), "the write-once disc is already recorded");
        return -EROFS;
    }
    if (!p.sector_size)
        p.sector_size = block_size < 4096 ? block_size : 4096;
    if (!p.argon_memory_kib) {
        /* 1 GiB as cryptsetup, but at most half the memory: the medium must
         * open on the machine that made it (a 486 with 8 MB: 4 MB) */
        long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
        uint64_t half = pages > 0 && psz > 0 ? (uint64_t)pages * (uint64_t)psz / 2 / 1024 : 1048576;
        p.argon_memory_kib = half < 1048576 ? (uint32_t)half : 1048576;
        if (p.argon_memory_kib < 1024)
            p.argon_memory_kib = 1024;
    }
    if (!p.argon_lanes) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        p.argon_lanes = n >= 4 ? 4 : (n > 0 ? (uint32_t)n : 1);
    }
    struct hdr_buf hb = { calloc(1, UDF_LUKS2_DATA_OFF), UDF_LUKS2_DATA_OFF };
    if (!hb.p) {
        udf_dev_close(&d);
        return -ENOMEM;
    }
    pthread_mutex_lock(&crypt_lock);
    err = udf_luks2_format(hdr_write, &hb, d.total_blocks * block_size, &p, crypt_pass, crypt_pass_len, &l,
                           crypt_why, sizeof(crypt_why));
    pthread_mutex_unlock(&crypt_lock);
    /* the whole area before the encrypted data, in one ordered write: also
     * what a disc written in order needs before the volume, and old headers
     * there are gone */
    if (!err)
        err = udf_dev_write(&d, 0, (uint32_t)(l.data_offset / block_size), hb.p);
    udf_crypt_wipe(hb.p, hb.len);
    free(hb.p);
    if (!err)
        err = udf_dev_sync(&d);
    udf_dev_close(&d);
    if (err) {
        if (!crypt_why[0])
            snprintf(crypt_why, sizeof(crypt_why), "writing the LUKS2 header failed: %s", strerror(-err));
        udf_crypt_wipe(&l, sizeof(l));
        return err;
    }
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    pthread_mutex_lock(&crypt_lock);
    cache_put(rp, &l);
    pthread_mutex_unlock(&crypt_lock);
    *data_off = l.data_offset / block_size;
    udf_crypt_wipe(&l, sizeof(l));
    return 0;
}

/* ---- the kernel's view of an optical disc after it changed ---- */

#if !defined(_WIN32) && !defined(__DJGPP__)
/* The kernel's name of an optical drive (srN, hdX), whatever its node is
 * called (/dev/scdN in systems of before 2010). False: PATH is none. */
static bool sr_of(const char *path, char *name)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISBLK(st.st_mode) && optical_name(st.st_rdev, name);
}
#endif

const char *udf_dev_sr_name(const char *path)
{
    char *real = this_thread.name;
#if !defined(_WIN32) && !defined(__DJGPP__)
    if (sr_of(path, real))
        return real;
#endif
    if (!realpath(path, real))
        snprintf(real, PATH_MAX, "%s", path);
    return strrchr(real, '/') ? strrchr(real, '/') + 1 : real;
}
#define sr_name udf_dev_sr_name

#if !defined(_WIN32) && !defined(__DJGPP__)
static bool put_sys(const char *file, const char *what)
{
    int fd = open(file, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool ok = write(fd, what, strlen(what)) == (ssize_t)strlen(what);
    close(fd);
    return ok;
}
#endif

#ifdef _WIN32
static bool optical_path(const char *path)
{
    int fd = open(path, O_RDONLY), kind = 0;
    uint64_t b;
    unsigned kb;
    if (fd < 0)
        return false;
    bool opt = !udf_win_classify(fd, &kind, &b, &kb) && kind == UDF_WIN_OPTICAL;
    close(fd);
    return opt;
}

int udf_dev_kernel_reread(const char *path, uint64_t *bytes, unsigned *host)
{
    if (host)
        *host = 0;
    if (!optical_path(path))
        return -ENOTSUP;
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return errno == EACCES ? -EACCES : -errno;
    uint64_t b = 0;
    udf_win_lock_volume(fd);
    int err = udf_win_reread(fd, &b);
    close(fd);
    if (bytes)
        *bytes = err ? 0 : b;
    return err == -EACCES ? -EACCES : 0;
}

int udf_dev_packet_device(const char *path)
{
    (void)path;
    return -1;
}

int udf_dev_eject(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    int err = udf_win_eject(fd);
    close(fd);
    return err;
}
#elif defined(__DJGPP__)
/* MS-DOS: what names a drive is the callback's (src/dos); nothing else keeps
 * what the disc held, so there is nothing to read anew */
static bool optical_path(const char *path)
{
    return udf_usbhost_path(path);
}

int udf_dev_kernel_reread(const char *path, uint64_t *bytes, unsigned *host)
{
    if (host)
        *host = 0;
    if (bytes)
        *bytes = 0;
    return optical_path(path) ? 0 : -ENOTSUP;
}

int udf_dev_packet_device(const char *path)
{
    (void)path;
    return -1;
}

int udf_dev_eject(const char *path)
{
    static const uint8_t eject[6] = { 0x1B, 0, 0, 0, 2, 0 };       /* START STOP UNIT: eject */
    uint8_t sense[3];
    if (!optical_path(path))
        return -ENOTSUP;
    int fd = udf_usbhost_open();
    if (fd < 0)
        return -errno;
    int err = udf_mmc_cmd(fd, eject, sizeof(eject), 0, NULL, 0, 60000, sense);
    close(fd);
    return err;
}
#else
static bool optical_path(const char *path)
{
    char name[16];
    return sr_of(path, name);
}

/* The same on Linux 2.4, which has no /sys */
static int reread_24(const char *path, uint64_t *bytes, unsigned *host)
{
    struct { int id, unique; } at;
    int bus = 0;
    unsigned long sectors = 0;
    char what[80];
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    bool ok = !ioctl(fd, 0x5382 /* SCSI_IOCTL_GET_IDLUN */, &at) &&
              !ioctl(fd, 0x5386 /* SCSI_IOCTL_GET_BUS_NUMBER */, &bus);
    close(fd);
    if (!ok)
        return -ENOTSUP;                        /* (an IDE drive) */
    if (host)
        *host = (unsigned)bus;
    /* a drive on USB: usb-storage of Linux 2.4 does not take it back once it is
     * removed (it is gone until it is plugged in again), so it is left alone */
    DIR *ps = opendir("/proc/scsi");
    struct dirent *e;
    bool usb = false;
    while (ps && !usb && (e = readdir(ps))) {
        char f[300];
        snprintf(f, sizeof(f), "/proc/scsi/%s/%d", e->d_name, bus);
        usb = !strncmp(e->d_name, "usb-storage", 11) && !access(f, F_OK);
    }
    if (ps)
        closedir(ps);
    if (usb)
        return -ENOTSUP;
    for (int add = 0; add < 2; add++) {
        snprintf(what, sizeof(what), "scsi %s-single-device %d %d %d %d\n", add ? "add" : "remove",
                 bus, at.id >> 16 & 0xFF, at.id & 0xFF, at.id >> 8 & 0xFF);
        if (!put_sys("/proc/scsi/scsi", what) && !add)
            return errno == EBUSY ? -EBUSY : -EACCES;
        sleep(2);
    }
    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int err = -errno;
        fprintf(stderr, "udf: %s: the kernel did not take the drive back (%s): it comes back when it is\n"
                "  unplugged and plugged in again, or with: echo 'scsi add-single-device %d %d %d %d' > /proc/scsi/scsi\n",
                path, strerror(-err), bus, at.id >> 16 & 0xFF, at.id & 0xFF, at.id >> 8 & 0xFF);
        return err;
    }
    if (ioctl(fd, BLKGETSIZE, &sectors) < 0)
        sectors = 0;
    close(fd);
    if (bytes)
        *bytes = (uint64_t)sectors << 9;
    return 0;
}

/* The packet device (pktwrite, of the udf26 module) that is on this drive: its number, or -1 */
int udf_dev_packet_device(const char *path)
{
    char name[16], on[32], line[512];
    int n, found = -1;
    FILE *f;
    if (!sr_of(path, name) || !(f = fopen("/sys/class/pktwrite/devices", "r")))
        return -1;
    while (found < 0 && fgets(line, sizeof(line), f))
        if (sscanf(line, "pktwrite%d %31s", &n, on) == 2 && !strcmp(on, name))
            found = n;
    fclose(f);
    return found;
}

int udf_dev_kernel_reread(const char *path, uint64_t *bytes, unsigned *host)
{
    char name[16], link[PATH_MAX], file[PATH_MAX + 64];
    if (!sr_of(path, name))
        return -ENOTSUP;
    if (access("/sys/block", F_OK) && !access("/proc/scsi/scsi", F_OK))
        return reread_24(path, bytes, host);
    /* taking the drive out of the kernel under its packet device can hang an old kernel for good */
    if (udf_dev_packet_device(path) >= 0)
        return -EBUSY;
    snprintf(file, sizeof(file), "/sys/block/%s/device", name);
    char *h = realpath(file, link) ? strstr(link, "/host") : NULL;
    unsigned hn;
    if (!h || sscanf(h, "/host%u", &hn) != 1)
        return -ENOTSUP;
    if (host)
        *host = hn;
    snprintf(file, sizeof(file), "/sys/block/%s/device/delete", name);
    if (!put_sys(file, "1"))
        return -EACCES;
    sleep(2);
    snprintf(file, sizeof(file), "/sys/class/scsi_host/host%u/scan", hn);
    put_sys(file, "- - -");
    for (int i = 0; i < 60 && access(path, F_OK); i++)
        usleep(500000);
    sleep(2);                                   /* udev names it */
    if (bytes) {
        *bytes = 0;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            if (ioctl(fd, BLKGETSIZE64, bytes) < 0 && block_sectors(fd, bytes))
                *bytes = 0;
            close(fd);
        }
    }
    return 0;
}

int udf_dev_eject(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    ioctl(fd, CDROM_LOCKDOOR, 0);
    int err = ioctl(fd, CDROMEJECT, 0) < 0 ? -errno : 0;
    close(fd);
    return err;
}
#endif

int udf_dev_remove_spare(const char *path, const char *who)
{
#ifdef UDF_USBHOST
    bool usbhost = udf_usbhost_path(path);     /* the app's own drive (Android) */
#else
    bool usbhost = false;
#endif
    if (!usbhost && !optical_path(path))
        return 0;                               /* not an optical drive (the caller says what is wrong) */
#ifdef UDF_USBHOST
    int fd = usbhost ? udf_usbhost_open() : open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
#else
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
#endif
    if (fd < 0)
        return 0;
    udf_mmc_info_t m;
    if (!udf_mmc_probe(fd, &m) && m.profile == MMC_PROF_DVD_RW_SEQ) {
        fprintf(stderr, "%s: %s: this DVD-RW is in sequential mode (written once, like a DVD-R): it is\n"
                        "  quick-formatted to restricted overwrite (seconds), to be rewritten in place.\n",
                who, path);
        uint8_t sk[3] = { 0 };
        int err = udf_mmc_format_dvdrw_quick(fd, sk);
        /* some drives go on seeing the old mode until the disc is put in again */
        bool stale = !err && !udf_mmc_probe(fd, &m) && m.profile == MMC_PROF_DVD_RW_SEQ;
        close(fd);
        if (stale) {
            fprintf(stderr, "%s: %s: quick-formatted, but the drive still sees it in sequential mode: take the\n"
                            "  disc out, put it back and run this again (or try another drive)\n", who, path);
            return -EAGAIN;
        }
        if (err) {
            fprintf(stderr, "%s: %s: quick format failed: %s (drive sense %02X/%02X/%02X)\n", who, path,
                    strerror(-err), sk[0], sk[1], sk[2]);
            return err;
        }
        fprintf(stderr, "%s: %s: quick-formatted to restricted overwrite\n", who, path);
        return 1;
    }
    if (m.profile == MMC_PROF_DVD_PLUS_RW && !m.writable) {
        fprintf(stderr, "%s: %s: this DVD+RW was never formatted: it is formatted now (the drive finishes\n"
                        "  in the background while it writes).\n", who, path);
        uint8_t sk[3] = { 0 };
        int err = udf_mmc_format_dvdplusrw(fd, sk);
        bool ok = !err && !udf_mmc_probe(fd, &m) && m.writable;
        close(fd);
        if (!ok) {
            fprintf(stderr, "%s: %s: the format did not start: %s (drive sense %02X/%02X/%02X)\n", who, path,
                    err ? strerror(-err) : "the drive still says it is not formatted", sk[0], sk[1], sk[2]);
            return err ? err : -EIO;
        }
        fprintf(stderr, "%s: %s: formatting in the background: it can be written now\n", who, path);
        return 1;
    }
    if (!m.spare_areas) {
        close(fd);
        return 0;
    }
    fprintf(stderr,
            "%s: %s: this BD-RE has spare areas (the drive's defect table, %.2f GB set aside): the\n"
            "  drive then verifies every write itself, at half the speed, on top of this driver's own\n"
            "  verification, which also sets damaged zones aside. They are removed (format 31h, quick).\n",
            who, path, (m.nospare_blocks - m.formatted_blocks) * 2048.0 / 1e9);
    uint8_t sk[3] = { 0 };
    uint32_t n = 0;
    int err = udf_mmc_format_bd_nospare(fd, &n, sk);
    close(fd);
    if (err) {
        fprintf(stderr, "%s: %s: format 31h failed: %s (drive sense %02X/%02X/%02X)\n", who, path,
                err == -EOPNOTSUPP ? "the drive offers no format 31h" : strerror(-err), sk[0], sk[1], sk[2]);
        return err;
    }
    fprintf(stderr, "%s: %s: spare areas removed: %u blocks (%.2f GB)\n", who, path, n, n * 2048.0 / 1e9);
    return 1;
}

int udf_dev_format_full(const char *path, const char *who)
{
#ifdef UDF_USBHOST
    bool usbhost = udf_usbhost_path(path);
#else
    bool usbhost = false;
#endif
    if (!usbhost && !optical_path(path))
        return 0;
#ifdef UDF_USBHOST
    int fd = usbhost ? udf_usbhost_open() : open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
#else
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
#endif
    if (fd < 0)
        return 0;
    udf_mmc_info_t m;
    uint8_t sk[3] = { 0 };
    uint32_t n = 0;
    int err;
    const char *what;
    if (udf_mmc_probe(fd, &m)) {
        close(fd);
        return 0;
    }
    uint64_t t0 = mono_ns();
    switch (m.profile) {
    case MMC_PROF_BD_RE:
    case MMC_PROF_DVD_RAM:
        what = m.profile == MMC_PROF_BD_RE ? "BD-RE" : "DVD-RAM";
        fprintf(stderr, "%s: %s: full format of the %s with certification (00h: the drive writes and verifies\n"
                        "  the whole surface; hours)...\n", who, path, what);
        err = udf_mmc_format_full_certified(fd, &n, sk);
        if (!err && m.profile == MMC_PROF_BD_RE) {
            fprintf(stderr, "%s: %s: certified; now without spare areas (31h)...\n", who, path);
            err = udf_mmc_format_bd_nospare(fd, &n, sk);
        }
        break;
    case MMC_PROF_DVD_PLUS_RW:
        what = "DVD+RW";
        fprintf(stderr, "%s: %s: full format of the DVD+RW (26h, until the drive has written all of it; up to 2 hours)...\n",
                who, path);
        err = udf_mmc_format_dvdplusrw_full(fd, 3 * 3600, sk);
        break;
    case MMC_PROF_DVD_RW_SEQ:
    case MMC_PROF_DVD_RW_RO:
        what = "DVD-RW";
        fprintf(stderr, "%s: %s: full format of the DVD-RW to restricted overwrite (the whole disc is written once;\n"
                        "  15-30 min)...\n", who, path);
        err = udf_mmc_format_packets(fd, 16, sk);
        if (err) {                              /* an old disc can fail at the very end and still be formatted */
            udf_mmc_info_t m2;
            sleep_ns(5000000000ull);
            if (!udf_mmc_probe(fd, &m2) && m2.fully_formatted)
                err = 0;
        }
        break;
    case MMC_PROF_CD_RW:
        what = "CD-RW";
        fprintf(stderr, "%s: %s: format of the CD-RW in fixed packets of 32 blocks (the whole disc; ~20 min)...\n",
                who, path);
        err = udf_mmc_format_packets(fd, 32, sk);
        break;
    default:
        close(fd);
        fprintf(stderr, "%s: %s: --full-format is for BD-RE, DVD-RAM, DVD+RW, DVD-RW and CD-RW\n", who, path);
        return -EINVAL;
    }
    close(fd);
    if (err) {
        fprintf(stderr, "%s: %s: the full format failed: %s (drive sense %02X/%02X/%02X)\n", who, path,
                err == -EOPNOTSUPP ? "the drive offers no full format for this disc" : strerror(-err), sk[0], sk[1],
                sk[2]);
        return err;
    }
    fprintf(stderr, "%s: %s: %s fully formatted in %.0f min\n", who, path, what, (mono_ns() - t0) / 60e9);
    return 1;
}

int udf_dev_spare_done(const char *path, const char *who, bool noeject)
{
    /* first make the kernel read it anew (root); only when that cannot be
     * done is the user asked to take the disc out and put it back */
    uint64_t bytes = 0;
    unsigned host = 0;
    int err = udf_dev_kernel_reread(path, &bytes, &host);
    if (!err) {
        fprintf(stderr, "%s: %s: the kernel read the disc anew: %llu bytes\n", who, path,
                (unsigned long long)bytes);
        return 0;
    }
    if (!noeject) {
        int e = udf_dev_eject(path);
        if (!e) {
            fprintf(stderr, "%s: %s: the disc was ejected: put it back in. Its size and the place of its\n"
                            "  blocks changed, and the system reads them anew only then.\n", who, path);
            return -1;
        }
        fprintf(stderr, "%s: %s: cannot eject the disc (%s)\n", who, path, strerror(-e));
    }
    fprintf(stderr, "%s: %s: the system still has the old size and the old place of every block: before\n"
                    "  anything else reads or writes the disc, take it out and put it back", who, path);
    if (err == -EACCES)
        fprintf(stderr, ", or as root:\n  echo 1 > /sys/block/%s/device/delete; "
                        "echo '- - -' > /sys/class/scsi_host/host%u/scan\n", sr_name(path), host);
    else
        fprintf(stderr, "\n");
    return -1;
}

#if defined(_WIN32) || defined(__DJGPP__)
int udf_dev_mounted_on(const char *path, int release, char *where, size_t size)
{
    (void)path; (void)release; (void)where; (void)size;
    return 0;                   /* (there the volume is locked, or not) */
}
#else
extern int umount(const char *dir);               /* (<sys/mount.h> and <linux/fs.h> do not mix in old systems) */

/* Is part a partition of the disk whole? */
static int is_partition(dev_t part, dev_t whole)
{
    char p[96], line[32] = "";
    unsigned ma, mi;
    struct stat st;
    FILE *f;

    if (major(whole) == 11)                     /* sr0, sr1...: drives, not partitions of sr0 */
        return 0;
    snprintf(p, sizeof(p), "/sys/dev/block/%u:%u", major(part), minor(part));
    if (stat(p, &st) == 0) {                    /* Linux 2.6.27 and later */
        snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/partition", major(part), minor(part));
        if (stat(p, &st) < 0)
            return 0;
        snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/../dev", major(part), minor(part));
        if (!(f = fopen(p, "r")))
            return 0;
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
        return sscanf(line, "%u:%u", &ma, &mi) == 2 && ma == (unsigned)major(whole) && mi == (unsigned)minor(whole);
    }
    {
        /* hda and its kin have room for 63 partitions, the others for 15 */
        unsigned m = (unsigned)major(whole), per = m == 3 || m == 22 || m == 33 || m == 34 || m == 56 || m == 57 ? 64 : 16;
        return (unsigned)major(part) == m && minor(whole) % per == 0 && minor(part) / per == minor(whole) / per;
    }
}

int udf_dev_mounted_on(const char *path, int release, char *where, size_t size)
{
    struct stat st, ms;
    struct mntent *e;
    FILE *f;
    int res = 0, again;

    if (stat(path, &st) < 0)
        return 0;
    do {
        again = 0;
        if (!(f = setmntent("/proc/self/mounts", "r")))
            return 0;
        while (!res && !again && (e = getmntent(f))) {
            int same = !strcmp(e->mnt_fsname, path);
            if (!same && e->mnt_fsname[0] == '/' && !stat(e->mnt_fsname, &ms))
                same = S_ISBLK(st.st_mode)
                           ? S_ISBLK(ms.st_mode) && (ms.st_rdev == st.st_rdev || is_partition(ms.st_rdev, st.st_rdev))
                           : S_ISREG(ms.st_mode) && ms.st_dev == st.st_dev && ms.st_ino == st.st_ino;
            if (!same)
                continue;
            if (!strcmp(e->mnt_type, "subfs") || !strcmp(e->mnt_type, "supermount")) {
                if (!release)
                    continue;
                if (umount(e->mnt_dir) == 0) {
                    again = 1;                  /* (the list has changed) */
                    continue;
                }
            }
            snprintf(where, size, "%s (%s)", e->mnt_dir, e->mnt_fsname);
            res = 1;
        }
        endmntent(f);
    } while (again);
    if (!res && release) {
        /* not mounted, but the module's packet device is still on it: it goes
         * away just after the unmount, unless someone else looks into it */
        int n = -1;
        for (int i = 0; i < 20 && (n = udf_dev_packet_device(path)) >= 0; i++)
            usleep(500000);
        if (n >= 0) {
            snprintf(where, size, "/dev/pktwrite%d, its packet device (echo %d > /sys/class/pktwrite/remove)", n, n);
            res = 1;
        }
    }
    return res;
}
#endif
