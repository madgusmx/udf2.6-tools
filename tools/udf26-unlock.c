/*
 * udf26-unlock - mount an encrypted medium (LUKS2) with the udf26 kernel module
 *
 * Opens the LUKS2 header here, in userspace (passphrase from the terminal
 * or a key file, Argon2id), hands the volume key to the kernel in a logon
 * key (the kernel keeps it; no process can read it back), and mounts the
 * medium with -o key=udf26:UUID. The module decrypts below its packet
 * layer, so the drive keeps being driven by our code. The key is
 * invalidated once the mount has it.
 *
 *   udf26-unlock [--key-file FILE] [-o OPTIONS] DEVICE MOUNTPOINT
 *
 * Installed as /sbin/mount.udf26 it is what mount(8) runs for -t udf26:
 * one `mount -t udf26 /dev/sr0 /mnt` (or an fstab line) asks for the
 * passphrase of an encrypted medium and mounts any other directly.
 *
 *   mount.udf26 DEVICE MOUNTPOINT [-sfnv] [-o OPTIONS] [-t udf26]
 *
 * Options it takes itself: keyfile=FILE, and the generic mount flags (ro,
 * noexec, noatime...); the rest goes to the module. Without a terminal
 * (at boot) the passphrase is asked through systemd-ask-password. An image
 * file is attached to a loop device that goes away at unmount.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 5, 68)
#include <linux/loop.h>
#else                                /* the header of those is the kernel's only, and knows no loop_info64 */
#define LO_NAME_SIZE      64
#define LO_FLAGS_READ_ONLY 1
#define LOOP_SET_FD       0x4C00
#define LOOP_CLR_FD       0x4C01
#define LOOP_SET_STATUS   0x4C02
#define LOOP_GET_STATUS   0x4C03
#define LOOP_SET_STATUS64 0x4C04
#define LOOP_GET_STATUS64 0x4C05
struct loop_info {
    int lo_number;
    unsigned short lo_device;
    unsigned long lo_inode;
    unsigned short lo_rdevice;
    int lo_offset, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
    char lo_name[LO_NAME_SIZE];
    unsigned char lo_encrypt_key[32];
    unsigned long lo_init[2];
    char reserved[4];
};
struct loop_info64 {
    unsigned long long lo_device, lo_inode, lo_rdevice, lo_offset, lo_sizelimit;
    unsigned lo_number, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
    unsigned char lo_file_name[LO_NAME_SIZE], lo_crypt_name[LO_NAME_SIZE], lo_encrypt_key[32];
    unsigned long long lo_init[2];
};
#endif
#ifndef LO_FLAGS_AUTOCLEAR           /* Linux 2.6.25 */
#define LO_FLAGS_AUTOCLEAR 4
#endif
#include <mntent.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MS_LAZYTIME                      /* glibc before 2.24 */
#define MS_LAZYTIME (1 << 25)
#endif
#ifndef MS_DIRSYNC                       /* glibc before 2.12 */
#define MS_DIRSYNC 128
#endif
#ifndef MS_RELATIME
#define MS_RELATIME (1 << 21)
#endif
#ifndef MS_STRICTATIME
#define MS_STRICTATIME (1 << 24)
#endif
#ifndef LOOP_CTL_GET_FREE                /* Linux 3.1 */
#define LOOP_CTL_GET_FREE 0x4C82
#endif
#include "udf_crypt.h"
#include "udf_dev.h"

#ifndef SYS_add_key             /* (headers before Linux 2.6.10; the kernel says ENOSYS) */
#ifdef __x86_64__
#define SYS_add_key 248
#define SYS_keyctl  250
#else
#define SYS_add_key 286
#define SYS_keyctl  288
#endif
#endif
#define KEY_SPEC_PROCESS_KEYRING (-2)
#define KEYCTL_INVALIDATE 21
#define KEYCTL_REVOKE 3
#define KEYCTL_SETPERM 5
#define KEY_POS_VIEW_SEARCH_SETATTR 0x29000000

/* what the module reads from the key (kernel/super.c, struct udf26_keyblob) */
struct keyblob {
    char     magic[8];
    uint32_t version, key_size, sector_size, reserved;
    uint64_t data_offset, data_size, iv_tweak;
    uint8_t  key[64];
};
typedef char keyblob_size_is_the_modules[sizeof(struct keyblob) == 112 ? 1 : -1];

static void le32(uint32_t *d, uint32_t v)
{
    uint8_t *p = (uint8_t *)d;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void le64(uint64_t *d, uint64_t v)
{
    uint8_t *p = (uint8_t *)d;
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* the generic options mount(8) turns into flags; NULL flag: dropped
 * (mount(8)'s own, fstab's) */
static const struct { const char *name; unsigned long set, clear; int drop; } generic[] = {
    { "ro", MS_RDONLY, 0, 0 },          { "rw", 0, MS_RDONLY, 0 },
    { "nosuid", MS_NOSUID, 0, 0 },      { "suid", 0, MS_NOSUID, 0 },
    { "nodev", MS_NODEV, 0, 0 },        { "dev", 0, MS_NODEV, 0 },
    { "noexec", MS_NOEXEC, 0, 0 },      { "exec", 0, MS_NOEXEC, 0 },
    { "sync", MS_SYNCHRONOUS, 0, 0 },   { "async", 0, MS_SYNCHRONOUS, 0 },
    { "dirsync", MS_DIRSYNC, 0, 0 },    { "noatime", MS_NOATIME, 0, 0 },
    { "atime", 0, MS_NOATIME, 0 },      { "nodiratime", MS_NODIRATIME, 0, 0 },
    { "relatime", MS_RELATIME, 0, 0 },  { "strictatime", MS_STRICTATIME, 0, 0 },
    { "lazytime", MS_LAZYTIME, 0, 0 },  { "remount", MS_REMOUNT, 0, 0 },
    { "defaults", 0, 0, 1 }, { "auto", 0, 0, 1 }, { "noauto", 0, 0, 1 }, { "user", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0, 1 },
    { "users", MS_NOSUID | MS_NODEV | MS_NOEXEC, 0, 1 }, { "nouser", 0, 0, 1 }, { "owner", MS_NOSUID | MS_NODEV, 0, 1 },
    { "nofail", 0, 0, 1 }, { "_netdev", 0, 0, 1 }, { "loop", 0, 0, 1 },
};

/* mount(2) with the magic number Linux before 2.4 wants in the top bits of the
 * flags: without it 2.2 and 2.0 drop the options (the volume key among them)
 * and the flags; every mount(8) sets it, later kernels ignore it */
#ifndef MS_MGC_VAL
#define MS_MGC_VAL 0xC0ED0000UL
#endif
static int mount_k(const char *dev, const char *mnt, unsigned long flags, const void *data)
{
    return mount(dev, mnt, "udf26", flags | MS_MGC_VAL, data);
}

/* a loop device that does not go away by itself at the unmount (Linux before
 * 2.6.25): umount(8) detaches it when /etc/mtab says so */
static char loop_to_detach[64];

/* ask the loop device to go away with the mount */
static void loop_autoclear(const char *dev)
{
    struct loop_info64 li;
    int fd = open(dev, O_RDONLY | O_CLOEXEC), gone = 0;
    if (fd < 0)
        return;
    if (ioctl(fd, LOOP_GET_STATUS64, &li) == 0) {
        li.lo_flags |= LO_FLAGS_AUTOCLEAR;
        ioctl(fd, LOOP_SET_STATUS64, &li);
        gone = ioctl(fd, LOOP_GET_STATUS64, &li) == 0 && (li.lo_flags & LO_FLAGS_AUTOCLEAR);
    }
    close(fd);
    if (!gone)
        snprintf(loop_to_detach, sizeof(loop_to_detach), "%s", dev);
}

/* the device of mount -o loop, when mount(8) attached it before it ran us
 * (util-linux before 2.20 passes it on and leaves the rest to us) */
static char mounts_loop[64];

/* split OPTIONS: flags, keyfile=, the rest for the module */
static void parse_opts(const char *opts, unsigned long *flags, char **keyfile, char *data, size_t size)
{
    char *copy = strdup(opts ? opts : ""), *save = NULL, *tok;
    size_t n = strlen(data);
    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        size_t g;
        for (g = 0; g < sizeof(generic) / sizeof(generic[0]) && strcmp(tok, generic[g].name); g++)
            ;
        if (g < sizeof(generic) / sizeof(generic[0])) {
            *flags = (*flags | generic[g].set) & ~generic[g].clear;
            continue;
        }
        if (!strncmp(tok, "loop=", 5)) {
            snprintf(mounts_loop, sizeof(mounts_loop), "%s", tok + 5);
        } else if (!strncmp(tok, "keyfile=", 8)) {
            free(*keyfile);
            *keyfile = strdup(tok + 8);
        } else if (*tok && strncmp(tok, "x-", 2) && strncmp(tok, "comment=", 8) && strncmp(tok, "helper=", 7) &&
                   n + strlen(tok) + 2 < size) {
            n += (size_t)snprintf(data + n, size - n, "%s%s", n ? "," : "", tok);
        }
    }
    free(copy);
}

/* does the open loop device hold nothing? (Linux 2.4 knows only the older question) */
static int loop_is_free(int fd)
{
    struct loop_info64 li;
    struct loop_info old;

    if (ioctl(fd, LOOP_GET_STATUS64, &li) == 0)
        return 0;
    return errno == ENXIO || (ioctl(fd, LOOP_GET_STATUS, &old) < 0 && errno == ENXIO);
}

static int loop_free(void)
{
    int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC), nr, fd;
    char name[32];
    struct stat st;
    if (ctl >= 0) {
        nr = ioctl(ctl, LOOP_CTL_GET_FREE);
        if (nr < 0)
            nr = -errno;
        close(ctl);
        return nr;
    }
    /* Linux before 3.1: the first one that holds nothing */
    if (stat("/dev/loop0", &st) < 0 && system("modprobe -q loop") != 0) { /* (it says so below) */ }
    for (nr = 0; nr < 256; nr++) {
        snprintf(name, sizeof(name), "/dev/loop%d", nr);
        for (int wait = 0; nr == 0 && wait < 20 && stat(name, &st) < 0; wait++)
            usleep(100000);             /* (udev makes them) */
        fd = open(name, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return errno == ENOENT && nr ? -EBUSY : -errno;
        if (loop_is_free(fd)) {
            close(fd);
            return nr;
        }
        close(fd);
    }
    return -EBUSY;
}

/* an image file: a loop device that goes away when it is unmounted; the
 * caller keeps *keep open until the mount holds the device (with autoclear,
 * the last close detaches it) */
static int loop_attach(const char *file, int ro, char *out, size_t size, int *keep)
{
    int fd, lfd, nr = loop_free();
    struct loop_info64 li;
    if (nr < 0)
        return nr;
    snprintf(out, size, "/dev/loop%d", nr);
    fd = open(file, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    lfd = open(out, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    if (fd < 0 || lfd < 0 || ioctl(lfd, LOOP_SET_FD, fd) < 0) {
        int e = -errno;
        if (fd >= 0) close(fd);
        if (lfd >= 0) close(lfd);
        return e;
    }
    memset(&li, 0, sizeof(li));
    li.lo_flags = LO_FLAGS_AUTOCLEAR | (ro ? LO_FLAGS_READ_ONLY : 0);
    snprintf((char *)li.lo_file_name, sizeof(li.lo_file_name), "%s", file);
    if (ioctl(lfd, LOOP_SET_STATUS64, &li) < 0) {       /* Linux 2.4: it moves nothing until it is told this */
        struct loop_info old;
        memset(&old, 0, sizeof(old));
        snprintf(old.lo_name, sizeof(old.lo_name), "%s", file);
        ioctl(lfd, LOOP_SET_STATUS, &old);
    }
    if (ioctl(lfd, LOOP_GET_STATUS64, &li) < 0 || !(li.lo_flags & LO_FLAGS_AUTOCLEAR))
        snprintf(loop_to_detach, sizeof(loop_to_detach), "%s", out);
    close(fd);
    *keep = lfd;
    return 0;
}

/* no terminal (an fstab mount at boot): systemd asks, on the console or
 * in the desktop; the answer reaches the key-file reader through a pipe */
static int ask_systemd(const char *dev)
{
    char cmd[512], pass[1024];
    int p[2];
    snprintf(cmd, sizeof(cmd), "systemd-ask-password --timeout=300 'Passphrase for %s:' 2>/dev/null", dev);
    FILE *f = popen(cmd, "r");
    if (!f)
        return -1;
    size_t n = fread(pass, 1, sizeof(pass) - 1, f);
    int st = pclose(f);
    while (n && (pass[n - 1] == '\n' || pass[n - 1] == '\r'))
        n--;
    if (st != 0 || !n || pipe(p) < 0) {
        udf_crypt_wipe(pass, sizeof(pass));
        return -1;
    }
    if (write(p[1], pass, n) != (ssize_t)n) { /* fits in a pipe */ }
    udf_crypt_wipe(pass, sizeof(pass));
    close(p[1]);
    dup2(p[0], 0);
    close(p[0]);
    return 0;
}

static void usage(FILE *f)
{
    fprintf(f, "usage: udf26-unlock [--key-file FILE] [-o OPTIONS] DEVICE MOUNTPOINT\n"
               "       udf26-unlock [--key-file FILE] --save-volume-key OUT DEVICE\n"
               "Mount an encrypted medium (LUKS2, made by mkudf26 --encrypt or cryptsetup) with the\n"
               "udf26 kernel module. The passphrase is asked at the terminal unless --key-file\n"
               "(whole contents of FILE; - for standard input). OPTIONS: ro, and the module's.\n"
               "As mount.udf26 (a link) it is what mount -t udf26 runs: encrypted or not, one mount.\n"
               "--save-volume-key OUT: writes the medium's volume key to the new file OUT (mode 600);\n"
               "given to --key-file (or $UDF26_KEY_FILE) in place of the passphrase it opens that\n"
               "medium at once and with no memory (no Argon2id), as on a small machine. Whoever has\n"
               "the file opens the medium: keep it as you would the passphrase.\n");
}

static const char *prog = "udf26-unlock";

static int save_volume_key(const char *dev, const char *keyfile, const char *out)
{
    udf_luks2_t l;
    int bad;

    if ((bad = udf_dev_unlock(dev, keyfile))) {
        fprintf(stderr, "%s: %s: %s\n", prog, dev, udf_dev_crypt_why()[0] ? udf_dev_crypt_why() : strerror(-bad));
        return 32;
    }
    if (udf_dev_volume_key(dev, &l)) {
        fprintf(stderr, "%s: %s: not an encrypted medium\n", prog, dev);
        return 32;
    }
    bad = udf_luks2_save_volume_key(out, &l);
    udf_crypt_wipe(&l, sizeof(l));
    if (bad) {
        fprintf(stderr, "%s: %s: %s\n", prog, out, strerror(-bad));
        return 1;
    }
    printf("%s: the volume key of %s is in %s: give it to --key-file or UDF26_KEY_FILE\n"
           "in place of the passphrase (for example on a machine with little memory)\n", prog, dev, out);
    return 0;
}

/*
 * mount(8) of before 2007 does not say that the loop device it runs us with
 * is its own (-o loop): it is if neither its command line nor /etc/fstab
 * names the device.
 */
static int loop_of_mount(const char *dev)
{
    char path[64], line[4096], *p;
    size_t n;
    FILE *f;

    if (strncmp(dev, "/dev/loop", 9))
        return 0;
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)getppid());
    f = fopen(path, "r");
    if (!f)
        return 0;
    n = fread(line, 1, sizeof(line) - 1, f);
    fclose(f);
    line[n] = 0;
    p = strrchr(line, '/');
    if (strcmp(p ? p + 1 : line, "mount"))
        return 0;
    for (p = line; p < line + n; p += strlen(p) + 1)
        if (!strcmp(p, dev))
            return 0;
    f = fopen("/etc/fstab", "r");
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, dev, strlen(dev)) && strchr(" \t", line[strlen(dev)])) {
            fclose(f);
            return 0;
        }
    if (f)
        fclose(f);
    return 1;
}

static int mount_one(const char *dev, const char *mnt, const char *opts, char *keyfile, int helper);

static int mount_it(const char *dev, const char *mnt, const char *opts, char *keyfile, int helper)
{
    unsigned long flags = 0;
    char data[1024] = "", *kf = NULL, loopdev[32];
    struct stat st;
    int keep = -1, r;

    parse_opts(opts, &flags, &kf, data, sizeof(data));
    free(kf);
    if (flags & MS_REMOUNT) {
        /* mount -o remount[,rw|ro...] DIR: the mount exists (its key, if
         * any, is in the module already); only its flags change */
        if (mount_k(dev, mnt, flags, data[0] ? data : NULL) < 0) {
            fprintf(stderr, "%s: cannot remount %s: %s\n", prog, mnt, strerror(errno));
            return 32;
        }
        return 0;
    }
    if (stat(dev, &st) == 0 && S_ISREG(st.st_mode)) {
        /* read-write when the file allows it, even for a read-only mount:
         * mount -o remount,rw can then make it writable */
        int e = loop_attach(dev, access(dev, W_OK) != 0, loopdev, sizeof(loopdev), &keep);
        if (e) {
            fprintf(stderr, "%s: cannot attach %s to a loop device: %s\n", prog, dev, strerror(-e));
            return 32;
        }
        dev = loopdev;
    }
    if (helper && !mounts_loop[0] && keep < 0 && loop_of_mount(dev))
        snprintf(mounts_loop, sizeof(mounts_loop), "%s", dev);
    r = mount_one(dev, mnt, opts, keyfile, helper);
    if (r == 0 && (keep >= 0 || mounts_loop[0]))
        loop_autoclear(keep >= 0 ? loopdev : mounts_loop);
    if (r && keep >= 0 && loop_to_detach[0])
        ioctl(keep, LOOP_CLR_FD, 0);    /* (it would stay) */
    if (keep >= 0)
        close(keep);        /* mounted: the mount holds it; failed: it goes away */
    return r;
}

/* why a mount(2) failed, beyond its errno: the two cases dmesg says nothing of */
static const char *mount_hint(const char *mnt)
{
    static char hint[400];
    char line[128];
    struct utsname u;
    struct stat st;
    int known = 0;
    FILE *f;

    if (stat(mnt, &st) || !S_ISDIR(st.st_mode))
        return " (the mount point is not an existing directory)";
    f = fopen("/proc/filesystems", "r");
    while (f && fgets(line, sizeof(line), f))
        if (strstr(line, "\tudf26\n"))
            known = 1;
    if (f)
        fclose(f);
    if (f && !known) {
        uname(&u);
        snprintf(hint, sizeof(hint),
                 "\n  the udf26 kernel module is not there for this kernel (%s): install its headers"
                 "\n  (linux-headers-%s) and reinstall the package; or mount without it: udf26fs DEVICE DIRECTORY",
                 u.release, u.release);
        return hint;
    }
    return " (see dmesg)";
}

/* Linux 2.4, 2.2 and 2.0: an optical drive can only be opened to read, also
 * by mount(2): the module is told by an option that it may write, and does it
 * by commands */
static int mount_24(const char *dev, const char *mnt, unsigned long flags, const char *data)
{
    struct utsname u;
    struct mntent *m;
    char all[1100], *dir;
    int ro = 1;
    FILE *f;

    if (uname(&u) || u.release[0] != '2' || u.release[1] != '.' || !strchr("0124", u.release[2]) ||
        !u.release[2] || u.release[3] != '.')
        return 1;
    snprintf(all, sizeof(all), "%s%swrite", data ? data : "", data && *data ? "," : "");
    if (mount_k(dev, mnt, flags | MS_RDONLY, all))
        return -1;
    dir = realpath(mnt, NULL);
    f = setmntent("/proc/mounts", "r");
    while (f && (m = getmntent(f)))
        if (!strcmp(m->mnt_dir, dir ? dir : mnt))
            ro = !hasmntopt(m, "rw");
    if (f)
        endmntent(f);
    free(dir);
    if (ro)
        fprintf(stderr, "%s: %s cannot be written: mounted read-only\n", prog, dev);
    return 0;
}

/* mount(2); what cannot be written (a CD-ROM, a finished disc, a disk with its
 * write protection on) is mounted read-only, as mount(8) does by itself */
static int mount_once(const char *dev, const char *mnt, unsigned long flags, const char *data)
{
    if (mount_k(dev, mnt, flags, data) == 0)
        return 0;
    if ((errno != EROFS && errno != EACCES) || (flags & MS_RDONLY))
        return -1;
    int r = mount_24(dev, mnt, flags, data);
    if (r <= 0)
        return r;
    if (mount_k(dev, mnt, flags | MS_RDONLY, data))
        return -1;
    fprintf(stderr, "%s: %s cannot be written: mounted read-only\n", prog, dev);
    return 0;
}

/* The same, when something else has the device for a moment: the desktop of
 * SuSE 9.x mounts every disc by itself (subfs: let go of here), and a volume
 * just unmounted may take a little to close */
static int mount_rw_or_ro(const char *dev, const char *mnt, unsigned long flags, const char *data)
{
    char where[PATH_MAX + 64];
    int i, r, e;

    for (i = 0; ; i++) {
        r = mount_once(dev, mnt, flags, data);
        e = errno;
        if (r == 0 || e != EBUSY || i == 5 || udf_dev_mounted_on(dev, 1, where, sizeof(where)))
            break;
        sleep(1);
    }
    errno = e;
    return r;
}

static int mount_one(const char *dev, const char *mnt, const char *opts, char *keyfile, int helper)
{
    unsigned long flags = 0;
    char data[1024] = "";

    parse_opts(opts, &flags, &keyfile, data, sizeof(data));
    if (udf_dev_is_encrypted(dev) != 1) {
        if (!helper) {
            fprintf(stderr, "%s: %s is not encrypted (mount it with mount -t udf26)\n", prog, dev);
            return 1;
        }
        if (mount_rw_or_ro(dev, mnt, flags, data[0] ? data : NULL)) {
            int e = errno;
            fprintf(stderr, "%s: cannot mount %s on %s: %s%s\n", prog, dev, mnt, strerror(e),
                    mount_hint(mnt));
            return 32;
        }
        return 0;
    }
    if (!keyfile) {
        int tty = open("/dev/tty", O_RDWR | O_CLOEXEC);
        if (tty >= 0)
            close(tty);
        else if (!ask_systemd(dev))
            keyfile = strdup("-");
    }
    if (udf_dev_unlock(dev, keyfile)) {
        fprintf(stderr, "%s: %s: %s\n", prog, dev, udf_dev_crypt_why());
        return 32;
    }
    udf_luks2_t l;
    if (udf_dev_volume_key(dev, &l)) {
        fprintf(stderr, "%s: %s: no volume key\n", prog, dev);
        return 32;
    }

    struct keyblob kb;
    memset(&kb, 0, sizeof(kb));
    memcpy(kb.magic, "UDF26KEY", 8);
    le32(&kb.version, 1);
    le32(&kb.key_size, l.key_size);
    le32(&kb.sector_size, l.sector_size);
    le64(&kb.data_offset, l.data_offset);
    le64(&kb.data_size, l.data_size);
    le64(&kb.iv_tweak, l.iv_tweak);
    memcpy(kb.key, l.key, l.key_size);
    char desc[64], all[1100];
    snprintf(desc, sizeof(desc), "udf26:%s", l.uuid[0] ? l.uuid : "volume");
    udf_crypt_wipe(&l, sizeof(l));
    long key = syscall(SYS_add_key, "logon", desc, &kb, sizeof(kb), KEY_SPEC_PROCESS_KEYRING);
    if (key < 0 && errno == ENODEV) {           /* before Linux 3.4: a user's key, made unreadable */
        key = syscall(SYS_add_key, "user", desc, &kb, sizeof(kb), KEY_SPEC_PROCESS_KEYRING);
        if (key >= 0)
            syscall(SYS_keyctl, KEYCTL_SETPERM, key, KEY_POS_VIEW_SEARCH_SETATTR);
    }
    int nokeys = key < 0 && errno == ENOSYS;    /* before Linux 2.6.10: in the call itself */
    if (nokeys) {
        int n = snprintf(all, sizeof(all), "key=hex:");
        for (size_t i = 0; i < sizeof(kb); i++)
            n += snprintf(all + n, sizeof(all) - n, "%02x", ((unsigned char *)&kb)[i]);
        snprintf(all + n, sizeof(all) - n, "%s%s", data[0] ? "," : "", data);
    }
    udf_crypt_wipe(&kb, sizeof(kb));
    if (key < 0 && !nokeys) {
        fprintf(stderr, "%s: cannot hand the key to the kernel: %s\n", prog, strerror(errno));
        return 32;
    }
    if (!nokeys)
        snprintf(all, sizeof(all), "key=%s%s%s", desc, data[0] ? "," : "", data);
    int err = mount_rw_or_ro(dev, mnt, flags, all);
    int e = errno;
    if (nokeys)
        udf_crypt_wipe(all, sizeof(all));
    else if (syscall(SYS_keyctl, KEYCTL_INVALIDATE, key) < 0)
        syscall(SYS_keyctl, KEYCTL_REVOKE, key);        /* before 3.5 */
    if (err) {
        fprintf(stderr, "%s: cannot mount %s on %s: %s%s\n", prog, dev, mnt, strerror(e),
                mount_hint(mnt));
        return 32;
    }
    return 0;
}

/*
 * Where /etc/mtab is a file (Debian 6 and older; later, a link to
 * /proc/mounts) who mounts writes it there, the helpers of mount(8) too: what
 * the kernel says of it. umount(8) takes it out.
 */
static void note_in_mtab(const char *mnt)
{
    static const char lock[] = "/etc/mtab~", tmp[] = "/etc/mtab.udf26";
    char *dir = NULL, buf[4096];
    struct mntent m, *e;
    struct stat st;
    FILE *in, *out;
    int fd = -1, ok = 0;

    if (lstat("/etc/mtab", &st) || !S_ISREG(st.st_mode) || !(dir = realpath(mnt, NULL)))
        return;
    in = setmntent("/proc/mounts", "r");
    while (in && (e = getmntent_r(in, &m, buf, sizeof(buf))))
        if (!strcmp(e->mnt_dir, dir))
            ok = 1;
    if (in)
        endmntent(in);
    for (int i = 0; ok && i < 50 && (fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600)) < 0; i++)
        usleep(100000);                                             /* mount(8) is at it */
    if (fd >= 0) {
        /* the same list without this directory (a remount), and then with it as it is now */
        ok = 0;
        in = setmntent("/etc/mtab", "r");
        out = setmntent(tmp, "w");
        if (in && out) {
            ok = 1;
            while ((e = getmntent_r(in, &m, buf, sizeof(buf)))) {
                char *loop = strcmp(e->mnt_dir, dir) ? NULL : hasmntopt(e, "loop");
                if (loop && !strncmp(loop, "loop=", 5) && !loop_to_detach[0])    /* (a remount does not know) */
                    snprintf(loop_to_detach, sizeof(loop_to_detach), "%.*s", (int)strcspn(loop + 5, ","), loop + 5);
                if (strcmp(e->mnt_dir, dir) && addmntent(out, e))
                    ok = 0;
            }
            endmntent(in);
            in = setmntent("/proc/mounts", "r");
            while (in && (e = getmntent_r(in, &m, buf, sizeof(buf))))
                if (!strcmp(e->mnt_dir, dir)) {
                    char opts[4200];
                    snprintf(opts, sizeof(opts), "%s%s%s", e->mnt_opts, loop_to_detach[0] ? ",loop=" : "", loop_to_detach);
                    e->mnt_opts = opts;
                    if (addmntent(out, e))
                        ok = 0;
                }
        }
        if (in)
            endmntent(in);
        if (out && (fchmod(fileno(out), st.st_mode & 07777) || fflush(out) || fsync(fileno(out))))
            ok = 0;
        if (out)
            endmntent(out);
        if (!ok || rename(tmp, "/etc/mtab"))
            unlink(tmp);
        close(fd);
        unlink(lock);
    }
    free(dir);
}

int main(int argc, char **argv)
{
    char *keyfile = NULL;
    const char *opts = "", *pos[2], *save = NULL;
    int i, npos = 0, mtab = 1;
    int helper = !strncmp(basename(argv[0]), "mount.", 6);

    if (helper)
        prog = "mount.udf26";
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--key-file") && i + 1 < argc)
            keyfile = strdup(argv[++i]);
        else if (!helper && !strcmp(a, "--save-volume-key") && i + 1 < argc)
            save = argv[++i];
        else if (!strcmp(a, "-o") && i + 1 < argc)
            opts = argv[++i];
        else if ((!strcmp(a, "-t") || !strcmp(a, "-N")) && i + 1 < argc)
            i++;                                    /* mount(8): type, namespace */
        else if (helper && !strcmp(a, "-n"))
            mtab = 0;
        else if (helper && a[0] == '-' && strchr("sfvr", a[1]) && !a[2])
            ;                                       /* sloppy, fake, verbose */
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
            printf("%s %s\n", prog, UDF_VERSION);
            return 0;
        } else if (a[0] == '-' && a[1]) {
            usage(stderr);
            return 2;
        } else if (npos < 2) {
            pos[npos++] = a;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (save && npos == 1)
        return save_volume_key(pos[0], keyfile, save);
    if (npos != 2 || save) {
        usage(stderr);
        return 2;
    }
    i = mount_it(pos[0], pos[1], opts, keyfile, helper);
    if (i == 0 && mtab)
        note_in_mtab(pos[1]);
    return i;
}
