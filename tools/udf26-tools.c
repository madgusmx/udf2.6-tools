/*
 * udf26-tools - read and write a UDF disc or image from user space, without
 * the kernel module or FUSE: for systems where neither reads the disc.
 *
 * One program; it acts by the name it is called with (like busybox and
 * mtools), through symlinks:
 *
 *   udf26-ls    [-l] [-a] [-R] [-d] [-h] PATH...       list
 *   udf26-cat   PATH...                                 write files to stdout
 *   udf26-cp    [-r] [-v] SRC... DEST                   copy, either way
 *   udf26-add   [-v] FILE|DIR... [DISC]                 copy into the disc (its root by
 *                                                       default): on a write-once disc,
 *                                                       one more session
 *   udf26-find  PATH [-name PAT] [-type f|d|l] [-ls]    find
 *   udf26-mkdir [-p] PATH...                            make directories
 *   udf26-rm    [-r] [-f] PATH...                       remove
 *   udf26-rmdir PATH...                                 remove empty directories
 *   udf26-mv    SRC DEST                                rename on the disc
 *   udf26-df    DISC...                                 free space
 *   udf26-info  DISC...                                 what it is (write-once yes|no)
 *
 * or "udf26-tools COMMAND ARGS", or "udf26-tools --command COMMAND ARGS" (where
 * symlinks cannot be made, as on a read-only medium). A path on the disc is DEVICE:/PATH (a device
 * or an image that exists: /dev/sr0:/photos, disc.img:/), or ::/PATH for the
 * device given with -d DEVICE or in $UDF26_DEVICE (default /dev/sr0). Any
 * other argument is a local file.
 *
 * Changes are written when the command ends (the disc is unmounted and
 * closed), as udf26fs writes them.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#if !defined(_WIN32) && !defined(__DJGPP__)
#include <fnmatch.h>
#endif
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "udf_fs.h"
#ifdef __DJGPP__
#include "../src/dos/udf_dos.h"
#endif

/* Windows and MS-DOS: \ in paths, names in either case, PROG.EXE */
#if defined(_WIN32) || defined(__DJGPP__)
#define DOS_PATHS 1
#endif

#ifdef DOS_PATHS
/* fnmatch for -name: * ? and [...] (no flags) */
static int fnmatch(const char *p, const char *s, int flags)
{
    (void)flags;
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (p[1] == '*')
                p++;
            for (const char *t = s;; t++) {
                if (!fnmatch(p + 1, t, 0))
                    return 0;
                if (!*t)
                    return 1;
            }
        }
        if (!*s)
            return 1;
        if (*p == '?')
            continue;
        if (*p == '[') {
            const char *q = p + 1;
            bool neg = *q == '!' || *q == '^', ok = false;
            if (neg)
                q++;
            for (; *q && (*q != ']' || q == p + 1 + neg); q++)
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    ok |= tolower((unsigned char)*s) >= tolower((unsigned char)*q) &&
                          tolower((unsigned char)*s) <= tolower((unsigned char)q[2]);
                    q += 2;
                } else
                    ok |= tolower((unsigned char)*s) == tolower((unsigned char)*q);
            if (!*q || ok == neg)
                return 1;
            p = q;
            continue;
        }
        if (tolower((unsigned char)*p) != tolower((unsigned char)*s))
            return 1;                       /* (names on Windows and DOS: either case) */
    }
    return *s != 0;
}
#ifdef _WIN32
#define lstat stat
#define mkdir(p, m) mkdir(p)
#define getgid() 0
#endif
#define LOCAL_TIME(st, x) ((struct timespec){ (st)->st_##x##time, 0 })
#define DAY "%d"
#else
#define LOCAL_TIME(st, x) UDF_ST_TIME(st, x)
#define DAY "%e"
#endif

#ifndef UDF_VERSION
#define UDF_VERSION "?"
#endif

#define CHUNK (256 * 1024)

static const char *me = "udf26-tools";
static const char *default_dev;
static int verbose;

/* ---- the disc ---- */

/* One disc open at a time (a copy from one disc to another goes through two). */
typedef struct disc {
    char dev[PATH_MAX];
    udf_fs_t *fs;
    bool rw;
} disc_t;

static disc_t discs[2];
static int ndiscs;
static int failed;

static void say(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s: ", me);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void fail(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s: ", me);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    failed = 1;
}

static disc_t *disc_open(const char *dev, bool rw)
{
    for (int i = 0; i < ndiscs; i++)
        if (!strcmp(discs[i].dev, dev)) {
            if (rw && !discs[i].rw) {
                say("%s: already open read-only", dev);
                return NULL;
            }
            return &discs[i];
        }
    if (ndiscs == 2) {
        say("at most two discs at a time");
        return NULL;
    }
    disc_t *d = &discs[ndiscs];
    snprintf(d->dev, sizeof(d->dev), "%s", dev);
    /* an encrypted medium: its passphrase first, from $UDF26_KEY_FILE (its
     * whole contents) or asked at the terminal */
    if (udf_dev_is_encrypted(dev) == 1) {
        int e = udf_dev_unlock(dev, getenv("UDF26_KEY_FILE"));
        if (e) {
            say("cannot open %s: %s", dev, udf_dev_crypt_why()[0] ? udf_dev_crypt_why() : strerror(-e));
            return NULL;
        }
    }
    udf_bc_config_t cache;
    udf_bc_default_config(&cache);
    udf_fs_options_t o = { .read_only = !rw, .cache = &cache, .uid = getuid(), .gid = getgid() };
    int err = udf_fs_mount(dev, &o, &d->fs);
    if (err) {
        say("cannot open %s: %s", dev, strerror(-err));
        return NULL;
    }
    if (rw && !udf_fs_writable(d->fs)) {
        say("%s cannot be written (see the messages above)", dev);
        udf_fs_unmount(d->fs);
        return NULL;
    }
    d->rw = rw;
    ndiscs++;
    return d;
}

static void discs_close(void)
{
    for (int i = 0; i < ndiscs; i++) {
        if (discs[i].rw && verbose)
            say("writing %s", discs[i].dev);
        int err = udf_fs_unmount(discs[i].fs);
        if (err)
            fail("%s: %s", discs[i].dev, strerror(-err));
    }
    ndiscs = 0;
}

/* Is it a path on a disc? Then *dev (static) and *path. */
static bool on_disc(const char *arg, const char **dev, const char **path)
{
    static char buf[2][PATH_MAX];
    static int turn;
    if (!strncmp(arg, "::", 2)) {
        *dev = default_dev;
        *path = arg[2] ? arg + 2 : "/";
#ifdef DOS_PATHS
        goto slashes;
#endif
        return true;
    }
#ifdef __DJGPP__
    /* a drive udf26 reaches by itself: IDE1:\photos, ASPI0:\ */
    {
        const char *c = strchr(arg, ':');
        size_t n = c ? (size_t)(c - arg) : 0;
        if (n >= 4 && n < 8) {
            char *b = buf[turn];
            memcpy(b, arg, n);
            b[n] = 0;
            for (char *t = b; *t; t++)
                *t = (char)toupper((unsigned char)*t);
            if ((!strncmp(b, "IDE", 3) || !strncmp(b, "ASPI", 4)) && udf_dos_drive(b)) {
                *dev = b;
                *path = c[1] ? c + 1 : "/";
                goto slashes;
            }
        }
    }
#endif
#ifdef _WIN32
    /* the letter of a CD, DVD or BD drive is the disc: E:\photos */
    if (isalpha((unsigned char)arg[0]) && arg[1] == ':') {
        char root[4] = { arg[0], ':', '\\', 0 };
        if (GetDriveTypeA(root) == DRIVE_CDROM) {
            char *b = buf[turn];
            snprintf(b, PATH_MAX, "%c:", toupper((unsigned char)arg[0]));
            *dev = b;
            *path = arg[2] ? arg + 2 : "/";
            goto slashes;
        }
    }
#endif
    const char *c = strchr(arg, ':');
    while (c) {
        size_t n = (size_t)(c - arg);
        if (n && n < PATH_MAX) {
            char *b = buf[turn];
            memcpy(b, arg, n);
            b[n] = 0;
            struct stat st;
            if (!stat(b, &st) && (S_ISBLK(st.st_mode) || S_ISREG(st.st_mode) || S_ISCHR(st.st_mode))) {
                *dev = b;
                *path = c[1] ? c + 1 : "/";
#ifdef DOS_PATHS
                goto slashes;
#endif
                turn ^= 1;
                return true;
            }
        }
        c = strchr(c + 1, ':');
    }
    return false;
#ifdef DOS_PATHS
slashes:                                    /* \ on the disc is / (in place: as shown, too) */
    for (char *t = (char *)*path; *t; t++)
        if (*t == '\\')
            *t = '/';
    if (**path != '/') {
        static char pb[2][PATH_MAX];
        char *q = pb[turn];
        snprintf(q, PATH_MAX, "%s%s", **path == '/' || **path == '\\' ? "" : "/", *path);
        for (char *t = q; *t; t++)
            if (*t == '\\')
                *t = '/';
        *path = q;
    }
    turn ^= 1;
    return true;
#endif
}

/* The inode of a path (one reference: put it back with udf_fs_forget). */
#ifdef DOS_PATHS
static int case_name(udf_fs_t *fs, uint64_t dir, char part[256]);
#endif

static int resolve(udf_fs_t *fs, const char *path, uint64_t *ino, udf_stat_t *st)
{
    char part[256];
    uint64_t cur = UDF_FS_ROOT_INO;
    int err = udf_fs_getattr(fs, cur, st);
    bool ref = false;
    while (!err) {
        while (*path == '/')
            path++;
        if (!*path)
            break;
        size_t n = strcspn(path, "/");
        if (n >= sizeof(part))
            return -ENAMETOOLONG;
        memcpy(part, path, n);
        part[n] = 0;
        path += n;
        if (!strcmp(part, "."))
            continue;
        if (!S_ISDIR(st->st_mode)) {
            err = -ENOTDIR;
            break;
        }
        uint64_t next;
        err = udf_fs_lookup(fs, cur, part, st);
#ifdef DOS_PATHS
        if (err == -ENOENT && !case_name(fs, cur, part))   /* HELLO.TXT is hello.txt there */
            err = udf_fs_lookup(fs, cur, part, st);
#endif
        next = st->st_ino;
        if (ref)
            udf_fs_forget(fs, cur, 1);
        if (err)
            return err;
        cur = next;
        ref = true;
    }
    if (err) {
        if (ref)
            udf_fs_forget(fs, cur, 1);
        return err;
    }
    *ino = cur;
    if (!ref)
        st->st_ino = UDF_FS_ROOT_INO;
    return 0;
}

static void put(udf_fs_t *fs, uint64_t ino)
{
    if (ino != UDF_FS_ROOT_INO)
        udf_fs_forget(fs, ino, 1);
}

/* The parent directory of a path and its last name (in name, at most 255 bytes). */
static int resolve_parent(udf_fs_t *fs, const char *path, uint64_t *parent, char *name)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = 0;
    char *slash = strrchr(dir, '/');
    const char *base = slash ? slash + 1 : dir;
    if (!*base || !strcmp(base, ".") || !strcmp(base, ".."))
        return -EINVAL;
    if (strlen(base) > 255)
        return -ENAMETOOLONG;
    strcpy(name, base);
    if (slash)
        slash[slash == dir ? 1 : 0] = 0;
    else
        strcpy(dir, "/");
    udf_stat_t st;
    int err = resolve(fs, dir, parent, &st);
    if (!err && !S_ISDIR(st.st_mode)) {
        put(fs, *parent);
        err = -ENOTDIR;
    }
#ifdef DOS_PATHS
    /* a name there but for case is that one (to replace it, remove it, move it) */
    if (!err && udf_fs_lookup(fs, *parent, name, &st) == -ENOENT)
        case_name(fs, *parent, name);
    else if (!err)
        put(fs, st.st_ino);
#endif
    return err;
}

/* ---- directory listings ---- */

typedef struct entry {
    char *name;
    udf_stat_t st;
} entry_t;

typedef struct list {
    entry_t *e;
    size_t n, cap;
    off_t next;
    bool full;
} list_t;

static int fill(void *ctx, const char *name, const udf_stat_t *st, off_t next)
{
    list_t *l = ctx;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        entry_t *e = realloc(l->e, cap * sizeof(*e));
        if (!e) {
            l->full = true;
            return 1;
        }
        l->e = e;
        l->cap = cap;
    }
    l->e[l->n].name = strdup(name);
    l->e[l->n].st = *st;
    l->n++;
    l->next = next;
    return 0;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const entry_t *)a)->name, ((const entry_t *)b)->name);
}

/* Every entry of a directory but "." and "..", sorted by name. */
static int list_dir(udf_fs_t *fs, uint64_t ino, list_t *l)
{
    memset(l, 0, sizeof(*l));
    off_t off = 0;
    for (;;) {
        size_t before = l->n;
        int err = udf_fs_readdir(fs, ino, off, fill, l);
        if (err)
            return err;
        if (l->full)
            return -ENOMEM;
        if (l->n == before)
            break;
        off = l->next;
    }
    size_t k = 0;
    for (size_t i = 0; i < l->n; i++) {
        if (!strcmp(l->e[i].name, ".") || !strcmp(l->e[i].name, "..")) {
            free(l->e[i].name);
            continue;
        }
        l->e[k++] = l->e[i];
    }
    l->n = k;
    qsort(l->e, l->n, sizeof(*l->e), by_name);
    return 0;
}

static void list_free(list_t *l)
{
    for (size_t i = 0; i < l->n; i++)
        free(l->e[i].name);
    free(l->e);
    memset(l, 0, sizeof(*l));
}

#ifdef DOS_PATHS
/* Windows and DOS names are in either case: the one name of the directory that
 * is PART but for case (two such names: none is taken) */
static int case_name(udf_fs_t *fs, uint64_t dir, char part[256])
{
    list_t l;
    int found = -1, err = list_dir(fs, dir, &l);
    if (err)
        return err;
    for (size_t i = 0; i < l.n; i++)
        if (!strcasecmp(l.e[i].name, part)) {
            if (found >= 0) {
                found = -2;
                break;
            }
            found = (int)i;
        }
    if (found >= 0)
        snprintf(part, 256, "%s", l.e[found].name);
    list_free(&l);
    return found >= 0 ? 0 : -ENOENT;
}
#endif

/* ---- ls ---- */

static bool ls_long, ls_all, ls_recursive, ls_dir, ls_human;

static void mode_string(mode_t m, char *s)
{
    s[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' :
           S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        s[1 + i] = m & (0400 >> i) ? rwx[i] : '-';
    if (m & S_ISUID)
        s[3] = m & 0100 ? 's' : 'S';
    if (m & S_ISGID)
        s[6] = m & 0010 ? 's' : 'S';
    if (m & S_ISVTX)
        s[9] = m & 0001 ? 't' : 'T';
    s[10] = 0;
}

static void size_string(long long n, char *s, size_t len)
{
    if (!ls_human || n < 1024) {
        snprintf(s, len, "%lld", n);
        return;
    }
    const char *u = "KMGTP";
    double v = (double)n;
    int i = -1;
    while (v >= 1024 && i < 4) {
        v /= 1024;
        i++;
    }
    snprintf(s, len, v < 10 ? "%.1f%c" : "%.0f%c", v, u[i]);
}

static void ls_one(udf_fs_t *fs, uint64_t ino, const char *name, const udf_stat_t *st)
{
    if (!ls_long) {
        printf("%s\n", name);
        return;
    }
    char mode[11], size[32], when[32], target[PATH_MAX];
    mode_string(st->st_mode, mode);
    size_string((long long)st->st_size, size, sizeof(size));
    time_t t = UDF_ST_TIME(st, m).tv_sec;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, sizeof(when), time(NULL) - t < 180 * 86400 && t <= time(NULL) ? "%b " DAY " %H:%M" : "%b " DAY "  %Y", &tm);
    printf("%s %3lu %5lu %5lu %8s %s %s", mode, (unsigned long)st->st_nlink, (unsigned long)st->st_uid,
           (unsigned long)st->st_gid, size, when, name);
    if (S_ISLNK(st->st_mode) && udf_fs_readlink(fs, ino, target, sizeof(target)) >= 0)
        printf(" -> %s", target);
    putchar('\n');
}

static void ls_dir_contents(udf_fs_t *fs, uint64_t ino, const char *shown, bool header)
{
    list_t l;
    int err = list_dir(fs, ino, &l);
    if (err) {
        fail("%s: %s", shown, strerror(-err));
        return;
    }
    if (header)
        printf("%s:\n", shown);
    for (size_t i = 0; i < l.n; i++) {
        if (!ls_all && l.e[i].name[0] == '.')
            continue;
        udf_stat_t st;
        if (ls_long && !udf_fs_lookup(fs, ino, l.e[i].name, &st)) {    /* (readdir gives the type only) */
            ls_one(fs, st.st_ino, l.e[i].name, &st);
            udf_fs_forget(fs, st.st_ino, 1);
        } else
            ls_one(fs, l.e[i].st.st_ino, l.e[i].name, &l.e[i].st);
    }
    if (ls_recursive)
        for (size_t i = 0; i < l.n; i++) {
            if (!S_ISDIR(l.e[i].st.st_mode) || (!ls_all && l.e[i].name[0] == '.'))
                continue;
            char sub[PATH_MAX];
            snprintf(sub, sizeof(sub), "%s%s%s", shown, shown[strlen(shown) - 1] == '/' ? "" : "/", l.e[i].name);
            udf_stat_t st;
            uint64_t child;
            if (udf_fs_lookup(fs, ino, l.e[i].name, &st)) {
                fail("%s: cannot be read", sub);
                continue;
            }
            child = st.st_ino;
            putchar('\n');
            ls_dir_contents(fs, child, sub, true);
            udf_fs_forget(fs, child, 1);
        }
    list_free(&l);
}

static int cmd_ls(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "laRdh1")) != -1)
        switch (c) {
        case 'l': ls_long = true; break;
        case 'a': ls_all = true; break;
        case 'R': ls_recursive = true; break;
        case 'd': ls_dir = true; break;
        case 'h': ls_human = true; break;
        case '1': break;
        default: return 2;
        }
    char *dflt[] = { "::/", NULL };
    char **args = optind < argc ? argv + optind : dflt;
    int n = optind < argc ? argc - optind : 1;
    for (int i = 0; i < n; i++) {
        const char *dev, *path;
        if (!on_disc(args[i], &dev, &path)) {
            fail("%s: not a path on a disc (DEVICE:/PATH or ::/PATH)", args[i]);
            continue;
        }
        disc_t *d = disc_open(dev, false);
        if (!d) {
            failed = 1;
            continue;
        }
        uint64_t ino;
        udf_stat_t st;
        int err = resolve(d->fs, path, &ino, &st);
        if (err) {
            fail("%s: %s", args[i], strerror(-err));
            continue;
        }
        if (S_ISDIR(st.st_mode) && !ls_dir) {
            if (n > 1 && i)
                putchar('\n');
            ls_dir_contents(d->fs, ino, n > 1 || ls_recursive ? args[i] : path, n > 1 || ls_recursive);
        } else
            ls_one(d->fs, ino, args[i], &st);
        put(d->fs, ino);
    }
    return failed;
}

/* ---- cat ---- */

static int copy_out(udf_fs_t *fs, uint64_t ino, int fd, const char *shown)
{
    char *buf = malloc(CHUNK);
    if (!buf)
        return -ENOMEM;
    int err = udf_fs_open(fs, ino, false);
    off_t off = 0;
    while (!err) {
        ssize_t n = udf_fs_read(fs, ino, buf, CHUNK, off);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (!n)
            break;
        for (ssize_t w = 0; w < n; ) {
            ssize_t k = write(fd, buf + w, (size_t)(n - w));
            if (k < 0) {
                if (errno == EINTR)
                    continue;
                err = -errno;
                break;
            }
            w += k;
        }
        off += n;
    }
    udf_fs_release(fs, ino);
    free(buf);
    if (err)
        fail("%s: %s", shown, strerror(-err));
    return err;
}

static int cmd_cat(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: udf26-cat DEVICE:/PATH...\n");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        const char *dev, *path;
        if (!on_disc(argv[i], &dev, &path)) {
            fail("%s: not a path on a disc", argv[i]);
            continue;
        }
        disc_t *d = disc_open(dev, false);
        uint64_t ino;
        udf_stat_t st;
        int err = d ? resolve(d->fs, path, &ino, &st) : -EIO;
        if (err) {
            if (d)
                fail("%s: %s", argv[i], strerror(-err));
            failed = 1;
            continue;
        }
        if (S_ISDIR(st.st_mode))
            fail("%s: is a directory", argv[i]);
        else
            copy_out(d->fs, ino, 1, argv[i]);
        put(d->fs, ino);
    }
    return failed;
}

/* ---- copies ---- */

static bool cp_recursive;

/* One end of a copy: a local path or one on a disc. */
typedef struct end {
    disc_t *d;              /* NULL: local */
    char path[PATH_MAX];
    char shown[PATH_MAX];
} end_t;

static void join(char *out, const char *dir, const char *name)
{
    size_t n = strlen(dir);
    snprintf(out, PATH_MAX, "%s%s%s", dir, n && dir[n - 1] == '/' ? "" : "/", name);
}

static void child(end_t *out, const end_t *in, const char *name)
{
    out->d = in->d;
    join(out->path, in->path, name);
    join(out->shown, in->shown, name);
}

static int end_stat(const end_t *e, udf_stat_t *st)
{
    if (!e->d) {
        struct stat s;
        if (lstat(e->path, &s))
            return -errno;
        memset(st, 0, sizeof(*st));
        st->st_mode = s.st_mode;
#ifdef DOS_PATHS
        st->st_mode &= ~022u;               /* Windows and DOS say rw for all */
#endif
        st->st_size = s.st_size;
        UDF_ST_SET_TIME(st, m, LOCAL_TIME(&s, m));
        UDF_ST_SET_TIME(st, a, LOCAL_TIME(&s, a));
        return 0;
    }
    uint64_t ino;
    int err = resolve(e->d->fs, e->path, &ino, st);
    if (!err)
        put(e->d->fs, ino);
    return err;
}

/* A file from src (stat sst) to dst, which does not exist or is replaced. */
static int copy_file(const end_t *src, const udf_stat_t *sst, const end_t *dst)
{
    int err = 0, in = -1, out = -1;
    uint64_t sino = 0, dino = 0;
    udf_stat_t st;
    char *buf = malloc(CHUNK);
    if (!buf)
        return -ENOMEM;

    if (src->d) {
        err = resolve(src->d->fs, src->path, &sino, &st);
        if (!err && (err = udf_fs_open(src->d->fs, sino, false))) {
            put(src->d->fs, sino);
            sino = 0;
        }
    } else if ((in = open(src->path, O_RDONLY)) < 0)
        err = -errno;
    if (err)
        goto out;

    if (dst->d) {
        uint64_t parent;
        char name[256];
        udf_fs_ctx_t ctx = { getuid(), getgid(), 022 };
        err = resolve_parent(dst->d->fs, dst->path, &parent, name);
        if (!err) {
            err = udf_fs_lookup(dst->d->fs, parent, name, &st);
            if (!err) {
                dino = st.st_ino;
                if (S_ISDIR(st.st_mode))
                    err = -EISDIR;
                else
                    err = udf_fs_open(dst->d->fs, dino, true);
            } else if (err == -ENOENT) {
                err = udf_fs_mknod(dst->d->fs, &ctx, parent, name, S_IFREG | (sst->st_mode & 0777), &st);
                if (!err) {
                    dino = st.st_ino;
                    err = udf_fs_open(dst->d->fs, dino, false);
                }
            }
            put(dst->d->fs, parent);
        }
        if (err && dino) {
            udf_fs_forget(dst->d->fs, dino, 1);
            dino = 0;
        }
    } else if ((out = open(dst->path, O_WRONLY | O_CREAT | O_TRUNC, sst->st_mode & 0777)) < 0)
        err = -errno;
    if (err)
        goto out;

    for (off_t off = 0;;) {
        ssize_t n = src->d ? udf_fs_read(src->d->fs, sino, buf, CHUNK, off) : read(in, buf, CHUNK);
        if (n < 0) {
            if (!src->d && errno == EINTR)
                continue;
            err = src->d ? (int)n : -errno;
            break;
        }
        if (!n)
            break;
        for (ssize_t w = 0; w < n; ) {
            ssize_t k = dst->d ? udf_fs_write(dst->d->fs, dino, buf + w, (size_t)(n - w), off + w) :
                                 write(out, buf + w, (size_t)(n - w));
            if (k < 0) {
                if (!dst->d && errno == EINTR)
                    continue;
                err = dst->d ? (int)k : -errno;
                break;
            }
            w += k;
        }
        if (err)
            break;
        off += n;
    }
    if (!err && dst->d) {           /* the source's times */
        udf_stat_t t;
        memset(&t, 0, sizeof(t));
        UDF_ST_SET_TIME(&t, m, UDF_ST_TIME(sst, m));
        UDF_ST_SET_TIME(&t, a, UDF_ST_TIME(sst, a));
        udf_fs_setattr(dst->d->fs, dino, &t, UDF_SET_MTIME | UDF_SET_ATIME, NULL);
    }
out:
    if (sino) {
        udf_fs_release(src->d->fs, sino);
        put(src->d->fs, sino);
    }
    if (dino) {
        udf_fs_release(dst->d->fs, dino);
        udf_fs_forget(dst->d->fs, dino, 1);
    }
    if (in >= 0)
        close(in);
    if (out >= 0 && close(out) && !err)
        err = -errno;
    free(buf);
    if (err)
        fail("%s -> %s: %s", src->shown, dst->shown, strerror(-err));
    else if (verbose)
        printf("%s -> %s\n", src->shown, dst->shown);
    return err;
}

static int make_dir(const end_t *e, mode_t mode)
{
    int err;
    if (!e->d)
        err = mkdir(e->path, mode) ? -errno : 0;
    else {
        uint64_t parent;
        char name[256];
        udf_fs_ctx_t ctx = { getuid(), getgid(), 022 };
        udf_stat_t st;
        err = resolve_parent(e->d->fs, e->path, &parent, name);
        if (!err) {
            err = udf_fs_mkdir(e->d->fs, &ctx, parent, name, mode, &st);
            if (!err)
                udf_fs_forget(e->d->fs, st.st_ino, 1);
            put(e->d->fs, parent);
        }
    }
    return err;
}

/* The names in a directory (local or on a disc), for a recursive copy. */
static int names(const end_t *e, char ***out, size_t *count)
{
    *out = NULL;
    *count = 0;
    if (e->d) {
        uint64_t ino;
        udf_stat_t st;
        list_t l;
        int err = resolve(e->d->fs, e->path, &ino, &st);
        if (err)
            return err;
        err = list_dir(e->d->fs, ino, &l);
        put(e->d->fs, ino);
        if (err)
            return err;
        *out = malloc((l.n + 1) * sizeof(char *));
        for (size_t i = 0; *out && i < l.n; i++)
            (*out)[i] = l.e[i].name;
        *count = *out ? l.n : 0;
        if (!*out)
            list_free(&l);
        else
            free(l.e);
        return *out ? 0 : -ENOMEM;
    }
    DIR *dir = opendir(e->path);
    if (!dir)
        return -errno;
    size_t cap = 0;
    struct dirent *de;
    while ((de = readdir(dir))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (*count == cap) {
            cap = cap ? cap * 2 : 64;
            char **p = realloc(*out, cap * sizeof(char *));
            if (!p)
                break;
            *out = p;
        }
        (*out)[(*count)++] = strdup(de->d_name);
    }
    closedir(dir);
    return 0;
}

static int copy_any(const end_t *src, const end_t *dst)
{
    udf_stat_t st, dt;
    int err = end_stat(src, &st);
    if (err) {
        fail("%s: %s", src->shown, strerror(-err));
        return err;
    }
    if (S_ISREG(st.st_mode))
        return copy_file(src, &st, dst);
    if (!S_ISDIR(st.st_mode)) {
        say("%s: skipped (not a file or a directory)", src->shown);
        return 0;
    }
    if (!cp_recursive) {
        fail("%s: a directory (use -r)", src->shown);
        return -EISDIR;
    }
    err = end_stat(dst, &dt);
    if (err == -ENOENT)
        err = make_dir(dst, st.st_mode & 07777 ? st.st_mode & 07777 : 0755);
    else if (!err && !S_ISDIR(dt.st_mode))
        err = -ENOTDIR;
    if (err) {
        fail("%s: %s", dst->shown, strerror(-err));
        return err;
    }
    if (verbose)
        printf("%s/ -> %s/\n", src->shown, dst->shown);
    char **list;
    size_t n;
    err = names(src, &list, &n);
    if (err) {
        fail("%s: %s", src->shown, strerror(-err));
        return err;
    }
    for (size_t i = 0; i < n; i++) {
        end_t s, d;
        child(&s, src, list[i]);
        child(&d, dst, list[i]);
        copy_any(&s, &d);
        free(list[i]);
    }
    free(list);
    return 0;
}

static const char *base_name(const char *p)
{
    static char b[PATH_MAX];
    snprintf(b, sizeof(b), "%s", p);
    size_t n = strlen(b);
#ifdef DOS_PATHS
    /* C:\dir\file and C:file: the backslash and the drive's colon end a name too */
    for (char *c = b; *c; c++)
        if (*c == '\\')
            *c = '/';
    while (n > 1 && b[n - 1] == '/')
        b[--n] = 0;
    const char *s = strrchr(b, '/');
    if (!s && b[0] && b[1] == ':')
        s = b + 1;
#else
    while (n > 1 && b[n - 1] == '/')
        b[--n] = 0;
    const char *s = strrchr(b, '/');
#endif
    return s ? s + 1 : b;
}

static int end_set(end_t *e, const char *arg, bool rw)
{
    const char *dev, *path;
    snprintf(e->shown, sizeof(e->shown), "%s", arg);
    if (on_disc(arg, &dev, &path)) {
        e->d = disc_open(dev, rw);
        if (!e->d)
            return -EIO;
        snprintf(e->path, sizeof(e->path), "%s", path);
    } else {
        e->d = NULL;
        snprintf(e->path, sizeof(e->path), "%s", arg);
    }
    return 0;
}

/* cp SRC... DEST (and add: DEST on a disc, its root by default) */
static int copy_main(int nsrc, char **srcs, const char *dest)
{
    end_t dst;
    if (end_set(&dst, dest, true))
        return 1;
    udf_stat_t dt;
    int derr = end_stat(&dst, &dt);
    bool into = !derr && S_ISDIR(dt.st_mode);
    if (nsrc > 1 && !into) {
        fail("%s: not a directory", dest);
        return 1;
    }
    for (int i = 0; i < nsrc; i++) {
        end_t src, d;
        if (end_set(&src, srcs[i], false))
            continue;
        if (src.d && src.d == dst.d) {      /* within one disc: not into itself */
            size_t n = strlen(src.path);
            while (n > 1 && src.path[n - 1] == '/')
                n--;
            const char *to = dst.path;
            if (!strncmp(to, src.path, n) && (to[n] == '/' || !to[n])) {
                fail("%s: cannot copy a directory into itself", srcs[i]);
                continue;
            }
        }
        if (into)
            child(&d, &dst, base_name(src.path));
        else
            d = dst;
        copy_any(&src, &d);
    }
    return failed;
}

static int cmd_cp(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "rRvpa")) != -1)
        switch (c) {
        case 'r': case 'R': case 'a': cp_recursive = true; break;
        case 'v': verbose = 1; break;
        case 'p': break;            /* times are always kept */
        default: return 2;
        }
    if (argc - optind < 2) {
        fprintf(stderr, "usage: udf26-cp [-r] [-v] SRC... DEST   (a path on a disc: DEVICE:/PATH or ::/PATH)\n");
        return 2;
    }
    return copy_main(argc - optind - 1, argv + optind, argv[argc - 1]);
}

static int cmd_add(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "v")) != -1)
        switch (c) {
        case 'v': verbose = 1; break;
        default: return 2;
        }
    int n = argc - optind;
    if (n < 1) {
        fprintf(stderr, "usage: udf26-add [-v] FILE|DIR... [DEVICE:/PATH]   (default ::/, the root of -d or $UDF26_DEVICE)\n");
        return 2;
    }
    const char *dev, *path, *dest = "::/";
    if (n > 1 && on_disc(argv[argc - 1], &dev, &path)) {
        dest = argv[argc - 1];
        n--;
    }
    cp_recursive = true;
    return copy_main(n, argv + optind, dest);
}

/* ---- find ---- */

static const char *find_name;
static char find_type;
static bool find_ls;

static void find_walk(udf_fs_t *fs, uint64_t ino, const char *shown, const udf_stat_t *st)
{
    const char *b = strrchr(shown, '/');
    b = b && b[1] ? b + 1 : shown;
    bool type_ok = !find_type || (find_type == 'f' && S_ISREG(st->st_mode)) ||
                   (find_type == 'd' && S_ISDIR(st->st_mode)) || (find_type == 'l' && S_ISLNK(st->st_mode));
    if (type_ok && (!find_name || !fnmatch(find_name, b, 0))) {
        if (find_ls) {
            bool keep = ls_long;
            ls_long = true;
            ls_one(fs, ino, shown, st);
            ls_long = keep;
        } else
            printf("%s\n", shown);
    }
    if (!S_ISDIR(st->st_mode))
        return;
    list_t l;
    int err = list_dir(fs, ino, &l);
    if (err) {
        fail("%s: %s", shown, strerror(-err));
        return;
    }
    for (size_t i = 0; i < l.n; i++) {
        char sub[PATH_MAX];
        join(sub, shown, l.e[i].name);
        if (S_ISDIR(l.e[i].st.st_mode)) {
            udf_stat_t cst;
            if (udf_fs_lookup(fs, ino, l.e[i].name, &cst)) {
                fail("%s: cannot be read", sub);
                continue;
            }
            find_walk(fs, cst.st_ino, sub, &cst);
            udf_fs_forget(fs, cst.st_ino, 1);
        } else if (find_ls || find_type) {    /* (readdir may not give even the type) */
            udf_stat_t cst;
            if (udf_fs_lookup(fs, ino, l.e[i].name, &cst)) {
                fail("%s: cannot be read", sub);
                continue;
            }
            find_walk(fs, cst.st_ino, sub, &cst);
            udf_fs_forget(fs, cst.st_ino, 1);
        } else
            find_walk(fs, l.e[i].st.st_ino, sub, &l.e[i].st);
    }
    list_free(&l);
}

static int cmd_find(int argc, char **argv)
{
    int i = 1;
    const char *start = "::/";
    if (i < argc && argv[i][0] != '-')
        start = argv[i++];
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-name") && i + 1 < argc)
            find_name = argv[++i];
        else if (!strcmp(argv[i], "-type") && i + 1 < argc && strchr("fdl", argv[i + 1][0]))
            find_type = argv[++i][0];
        else if (!strcmp(argv[i], "-ls"))
            find_ls = true;
        else {
            fprintf(stderr, "usage: udf26-find [DEVICE:/PATH] [-name PATTERN] [-type f|d|l] [-ls]\n");
            return 2;
        }
    }
    const char *dev, *path;
    if (!on_disc(start, &dev, &path)) {
        fail("%s: not a path on a disc", start);
        return 1;
    }
    disc_t *d = disc_open(dev, false);
    if (!d)
        return 1;
    uint64_t ino;
    udf_stat_t st;
    int err = resolve(d->fs, path, &ino, &st);
    if (err) {
        fail("%s: %s", start, strerror(-err));
        return 1;
    }
    find_walk(d->fs, ino, start, &st);
    put(d->fs, ino);
    return failed;
}

/* ---- mkdir, rm, rmdir, mv, df ---- */

static int disc_arg(const char *arg, bool rw, disc_t **d, const char **path)
{
    const char *dev;
    if (!on_disc(arg, &dev, path)) {
        fail("%s: not a path on a disc (DEVICE:/PATH or ::/PATH)", arg);
        return -EINVAL;
    }
    *d = disc_open(dev, rw);
    if (!*d) {
        failed = 1;
        return -EIO;
    }
    return 0;
}

static int cmd_mkdir(int argc, char **argv)
{
    bool parents = false;
    int c;
    while ((c = getopt(argc, argv, "pv")) != -1)
        switch (c) {
        case 'p': parents = true; break;
        case 'v': verbose = 1; break;
        default: return 2;
        }
    for (int i = optind; i < argc; i++) {
        disc_t *d;
        const char *path;
        if (disc_arg(argv[i], true, &d, &path))
            continue;
        end_t e;
        memset(&e, 0, sizeof(e));
        e.d = d;
        snprintf(e.path, sizeof(e.path), "%s", path);
        if (parents) {      /* each part that is missing */
            char part[PATH_MAX];
            for (const char *p = path; ; p++)
                if (*p == '/' || !*p) {
                    size_t n = (size_t)(p - path);
                    memcpy(part, path, n);
                    part[n] = 0;
                    end_t pe;
                    memset(&pe, 0, sizeof(pe));
                    pe.d = d;
                    udf_stat_t st;
                    snprintf(pe.path, sizeof(pe.path), "%s", part);
                    if (n && end_stat(&pe, &st) == -ENOENT) {
                        int err = make_dir(&pe, 0755);
                        if (err) {
                            fail("%s: %s", argv[i], strerror(-err));
                            break;
                        }
                    }
                    if (!*p)
                        break;
                }
            continue;
        }
        int err = make_dir(&e, 0755);
        if (err)
            fail("%s: %s", argv[i], strerror(-err));
    }
    return failed;
}

static bool rm_recursive, rm_force;

static int remove_in(udf_fs_t *fs, uint64_t parent, const char *name, const char *shown)
{
    udf_stat_t st;
    int err = udf_fs_lookup(fs, parent, name, &st);
    if (err)
        return err;
    uint64_t ino = st.st_ino;
    if (S_ISDIR(st.st_mode)) {
        if (!rm_recursive) {
            udf_fs_forget(fs, ino, 1);
            return -EISDIR;
        }
        list_t l;
        err = list_dir(fs, ino, &l);
        for (size_t i = 0; !err && i < l.n; i++) {
            char sub[PATH_MAX];
            join(sub, shown, l.e[i].name);
            int e2 = remove_in(fs, ino, l.e[i].name, sub);
            if (e2)
                fail("%s: %s", sub, strerror(-e2));
        }
        list_free(&l);
        udf_fs_forget(fs, ino, 1);
        err = err ? err : udf_fs_rmdir(fs, parent, name);
    } else {
        udf_fs_forget(fs, ino, 1);
        err = udf_fs_unlink(fs, parent, name);
    }
    if (!err && verbose)
        printf("removed %s\n", shown);
    return err;
}

static int cmd_rm(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "rRfv")) != -1)
        switch (c) {
        case 'r': case 'R': rm_recursive = true; break;
        case 'f': rm_force = true; break;
        case 'v': verbose = 1; break;
        default: return 2;
        }
    for (int i = optind; i < argc; i++) {
        disc_t *d;
        const char *path;
        uint64_t parent;
        char name[256];
        if (disc_arg(argv[i], true, &d, &path))
            continue;
        int err = resolve_parent(d->fs, path, &parent, name);
        if (!err) {
            err = remove_in(d->fs, parent, name, argv[i]);
            put(d->fs, parent);
        }
        if (err && !(rm_force && err == -ENOENT))
            fail("%s: %s", argv[i], strerror(-err));
    }
    return failed;
}

static int cmd_rmdir(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        disc_t *d;
        const char *path;
        uint64_t parent;
        char name[256];
        if (disc_arg(argv[i], true, &d, &path))
            continue;
        int err = resolve_parent(d->fs, path, &parent, name);
        if (!err) {
            err = udf_fs_rmdir(d->fs, parent, name);
            put(d->fs, parent);
        }
        if (err)
            fail("%s: %s", argv[i], strerror(-err));
    }
    return failed;
}

static int cmd_mv(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: udf26-mv DEVICE:/OLD DEVICE:/NEW   (on one disc)\n");
        return 2;
    }
    disc_t *d, *d2;
    const char *from, *to;
    if (disc_arg(argv[1], true, &d, &from) || disc_arg(argv[2], true, &d2, &to))
        return 1;
    if (d != d2) {
        fail("udf26-mv renames on one disc; to move between discs, udf26-cp and udf26-rm");
        return 1;
    }
    uint64_t p1, p2;
    char n1[256], n2[256];
    int err = resolve_parent(d->fs, from, &p1, n1);
    if (!err) {
        udf_stat_t st;
        uint64_t ino;
        if (!resolve(d->fs, to, &ino, &st)) {       /* into a directory */
            put(d->fs, ino);
            if (S_ISDIR(st.st_mode)) {
                char t[PATH_MAX];
                join(t, to, n1);
                err = resolve_parent(d->fs, t, &p2, n2);
            } else
                err = resolve_parent(d->fs, to, &p2, n2);
        } else
            err = resolve_parent(d->fs, to, &p2, n2);
        if (!err) {
            err = udf_fs_rename(d->fs, p1, n1, p2, n2, 0);
            put(d->fs, p2);
        }
        put(d->fs, p1);
    }
    if (err)
        fail("%s -> %s: %s", argv[1], argv[2], strerror(-err));
    return failed;
}

static int cmd_df(int argc, char **argv)
{
    char *dflt[] = { "::/", NULL };
    char **args = argc > 1 ? argv + 1 : dflt;
    int n = argc > 1 ? argc - 1 : 1;
    printf("%-24s %12s %12s %12s %5s\n", "Disc", "1K-blocks", "Used", "Available", "Use%");
    for (int i = 0; i < n; i++) {
        disc_t *d;
        const char *path;
        char a[PATH_MAX];
        const char *dv, *pp;                /* DISC, or DISC:/ (C:\\disc.img too) */
        snprintf(a, sizeof(a), "%s%s", args[i], on_disc(args[i], &dv, &pp) ? "" : ":/");
        if (disc_arg(a, false, &d, &path))
            continue;
        struct statvfs s;
        int err = udf_fs_statfs(d->fs, &s);
        if (err) {
            fail("%s: %s", args[i], strerror(-err));
            continue;
        }
        unsigned long long k = s.f_frsize / 1024 ? s.f_frsize / 1024 : 1;
        unsigned long long tot = s.f_blocks * k, av = s.f_bavail * k, used = (s.f_blocks - s.f_bfree) * k;
        printf("%-24s %12llu %12llu %12llu %4llu%%\n", d->dev, tot, used, av, tot ? (used * 100 + tot - 1) / tot : 0);
    }
    return failed;
}

/* What a disc is: "key value" lines (write-once yes|no: each change is one more session) */
/* save-key DEVICE OUT: the volume key of an encrypted medium, asked with its passphrase */
static int cmd_save_key(int argc, char **argv)
{
    udf_luks2_t l;
    int e;
    if (argc != 3) {
        fprintf(stderr, "usage: udf26-tools save-key DEVICE OUT   (OUT: a new file; the passphrase is asked,\n"
                        "       or read from $UDF26_KEY_FILE)\n");
        return 2;
    }
    if (udf_dev_is_encrypted(argv[1]) != 1) {
        say("%s: not an encrypted medium", argv[1]);
        return 1;
    }
    if ((e = udf_dev_unlock(argv[1], getenv("UDF26_KEY_FILE")))) {
        say("cannot open %s: %s", argv[1], udf_dev_crypt_why()[0] ? udf_dev_crypt_why() : strerror(-e));
        return 1;
    }
    if (udf_dev_volume_key(argv[1], &l)) {
        say("%s: no volume key", argv[1]);
        return 1;
    }
    e = udf_luks2_save_volume_key(argv[2], &l);
    udf_crypt_wipe(&l, sizeof(l));
    if (e) {
        say("%s: %s", argv[2], strerror(-e));
        return 1;
    }
    printf("the volume key of %s is in %s: give it in place of the passphrase ($UDF26_KEY_FILE,\n"
           "--key-file) where there is little memory; whoever has it opens the medium\n", argv[1], argv[2]);
    return 0;
}

static int cmd_info(int argc, char **argv)
{
    char *dflt[] = { "::/", NULL };
    char **args = argc > 1 ? argv + 1 : dflt;
    int n = argc > 1 ? argc - 1 : 1;
    static char buf[16384];
    for (int i = 0; i < n; i++) {
        disc_t *d;
        const char *path;
        char a[PATH_MAX];
        const char *dv, *pp;                /* DISC, or DISC:/ (C:\\disc.img too) */
        snprintf(a, sizeof(a), "%s%s", args[i], on_disc(args[i], &dv, &pp) ? "" : ":/");
        if (disc_arg(a, false, &d, &path))
            continue;
        udf_fs_monitor(d->fs, buf, sizeof(buf));
        const char *want[] = { "label", "medium", "udf_rev", "total_blocks", "free_blocks" };
        int wo = 0;
        for (char *l = buf; *l; ) {
            char *e = strchr(l, '\n');
            size_t len = e ? (size_t)(e - l) : strlen(l);
            for (size_t k = 0; k < sizeof(want) / sizeof(want[0]); k++) {
                size_t kl = strlen(want[k]);
                if (len > kl && !strncmp(l, want[k], kl) && l[kl] == ' ')
                    printf("%.*s\n", (int)len, l);
            }
            if ((len == 12 && !strncmp(l, "write_once 1", 12)) || (len == 5 && !strncmp(l, "vat 1", 5)))
                wo = 1;
            l += len + (e ? 1 : 0);
        }
        printf("write-once %s\n", wo ? "yes" : "no");
    }
    return failed;
}

#ifdef __DJGPP__
static void say_drive(const char *name, const char *model)
{
    printf("%-6s %s\n", name, model);
}

/* MS-DOS: the drives udf26 reaches by itself */
static int cmd_drives(int argc, char **argv)
{
    (void)argc, (void)argv;
    if (!udf_dos_list(say_drive, NULL, 0)) {
        printf("no CD, DVD or BD drive found: none on the IDE channels (ports 1F0h, 170h), and no ASPI manager\n"
               "(a SCSI adapter's, or USBASPI.SYS for USB) in CONFIG.SYS, or none of its drives is one\n");
        return 1;
    }
    return 0;
}

/*
 * format: mkudf26 in the same program (DOS has no room to spare for two):
 * its options as they are, then the drive or image, always named (it
 * erases). "IDE1:" and "IDE1:\" are the drive IDE1.
 */
int udf_mkudf26_main(int argc, char **argv);

static int cmd_format(int argc, char **argv)
{
    static const char takes[] = "rblLmugsP";       /* mkudf26's options with a value */
    static const char *const takes_long[] = { "udfrev", "blocksize", "label", "meta-blocks", "uid", "gid", "speed",
                                              "spare-blocks", "key-file", "luks-sector", "argon-memory", NULL };
    char **a = calloc((size_t)argc + 2, sizeof(*a));
    char dev[PATH_MAX];
    int n = 0;
    bool have_dev = false;
    if (!a)
        return 1;
    a[n++] = "udf26-format";
    for (int i = 1; i < argc; i++) {
        char *w = argv[i];
        a[n++] = w;
        if (!strcmp(w, "--")) {
            have_dev = i + 1 < argc;
            for (i++; i < argc; i++)
                a[n++] = argv[i];
            break;
        }
        if (w[0] == '-' && w[1] == '-') {
            for (int k = 0; takes_long[k]; k++)
                if (!strcmp(w + 2, takes_long[k]) && i + 1 < argc)
                    a[n++] = argv[++i];
            continue;
        }
        if (w[0] == '-' && w[1]) {
            /* -abc: a letter with a value takes the rest of the word, or the next word */
            for (char *c = w + 1; *c; c++)
                if (strchr(takes, *c)) {
                    if (!c[1] && i + 1 < argc)
                        a[n++] = argv[++i];
                    break;
                }
            continue;
        }
        if (!have_dev) {                /* the device: "IDE1:" or "IDE1:\" is IDE1 */
            snprintf(dev, sizeof(dev), "%s", w);
            size_t l = strlen(dev);
            if (l > 2 && (dev[l - 1] == '\\' || dev[l - 1] == '/') && dev[l - 2] == ':')
                dev[--l] = 0;
            if (l > 2 && dev[l - 1] == ':')
                dev[--l] = 0;
            a[n - 1] = dev;
            have_dev = true;
        }
    }
    if (!have_dev) {                    /* (it erases: never a drive it chose itself) */
        fprintf(stderr, "udf26-format: name the drive or image to format: UDF26 format IDE2 (UDF26 drives lists"
                        " the drives)\n");
        free(a);
        return 2;
    }
    a[n] = NULL;
    optind = 0;                         /* mkudf26's options from the start */
    int r = udf_mkudf26_main(n, a);
    free(a);
    return r;
}

#endif
/* ---- the name it is called with ---- */

static const struct {
    const char *name;
    int (*fn)(int, char **);
    const char *what;
} cmds[] = {
#ifdef __DJGPP__
    { "drives", cmd_drives, "the CD, DVD and BD drives found (MS-DOS)" },
    { "format", cmd_format, "make a UDF volume (the options of mkudf26: -l LABEL, -r 2.01, -w, --encrypt...)" },
#endif
    { "ls", cmd_ls, "list (-l -a -R -d -h)" },
    { "cat", cmd_cat, "write files to stdout" },
    { "cp", cmd_cp, "copy to or from a disc (-r -v)" },
    { "add", cmd_add, "copy files and directories into a disc (a new session on a write-once disc)" },
    { "find", cmd_find, "find (-name PATTERN -type f|d|l -ls)" },
    { "mkdir", cmd_mkdir, "make directories (-p)" },
    { "rm", cmd_rm, "remove (-r -f)" },
    { "rmdir", cmd_rmdir, "remove empty directories" },
    { "mv", cmd_mv, "rename on a disc" },
    { "df", cmd_df, "free space" },
    { "info", cmd_info, "what a disc is (write-once yes|no, label, medium)" },
    { "save-key", cmd_save_key, "save an encrypted disc's volume key to a file (opens it with no passphrase)" },
};

static void usage(void)
{
    printf("udf26-tools %s: read and write a UDF disc or image without the kernel module or FUSE\n\n"
           "usage: udf26-tools [-d DEVICE] COMMAND ARGS\n"
           "       udf26-tools [-d DEVICE] --command COMMAND ARGS\n"
           "       udf26-COMMAND ARGS (a symlink to udf26-tools)\n\n", UDF_VERSION);
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
        printf("  %-6s %s\n", cmds[i].name, cmds[i].what);
#ifdef __DJGPP__
    printf("\nA path on a disc: IDE0:\\PATH to IDE3:\\PATH (an ATAPI drive: first or second IDE channel,\n"
           "master or slave), ASPI0:\\PATH... (a drive of an ASPI manager: SCSI, USB with USBASPI.SYS),\n"
           "DISC.IMG:\\PATH (an image), or ::\\PATH for the drive of -d DRIVE or %%UDF26_DEVICE%% (default\n"
           "the first drive found; udf26 drives lists them). Changes are written when the command ends.\n");
#elif defined(_WIN32)
    printf("\nA path on a disc: E:\\PATH (the letter of a CD, DVD or BD drive), disc.img:\\PATH (an image),\n"
           "or ::\\PATH for the device of -d DEVICE or %%UDF26_DEVICE%% (default the first such drive).\n"
           "Changes are written when the command ends.\n");
#else
    printf("\nA path on a disc: DEVICE:/PATH (/dev/sr0:/photos, disc.img:/), or ::/PATH for the device\n"
           "of -d DEVICE or $UDF26_DEVICE (default /dev/sr0). Changes are written when the command ends.\n");
#endif
}

int main(int argc, char **argv)
{
    const char *b = strrchr(argv[0], '/');
    b = b ? b + 1 : argv[0];
#ifdef DOS_PATHS
    /* C:\udf26\udf26-ls.exe is udf26-ls (a copy, or a link, of udf26-tools.exe) */
    static char prog[64];
    const char *bs = strrchr(b, '\\');
    snprintf(prog, sizeof(prog), "%s", bs ? bs + 1 : b);
    size_t pl = strlen(prog);
    if (pl > 4 && !strcasecmp(prog + pl - 4, ".exe"))
        prog[pl - 4] = 0;
    for (char *t = prog; *t; t++)
        *t = (char)tolower((unsigned char)*t);
    b = prog;
#endif
    default_dev = getenv("UDF26_DEVICE");
#ifdef __DJGPP__
    static char first_drive[8];
    if (!default_dev && udf_dos_list(NULL, first_drive, sizeof(first_drive)))
        default_dev = first_drive;          /* the first CD, DVD or BD drive found */
#endif
#ifdef _WIN32
    static char first_cd[3];
    if (!default_dev)                       /* the first CD, DVD or BD drive */
        for (char l = 'D'; l <= 'Z' && !default_dev; l++) {
            char root[4] = { l, ':', '\\', 0 };
            if (GetDriveTypeA(root) == DRIVE_CDROM) {
                first_cd[0] = l, first_cd[1] = ':';
                default_dev = first_cd;
            }
        }
#endif
    if (!default_dev || !*default_dev)
        default_dev = "/dev/sr0";

    const char *cmd = NULL;
    if (!strncmp(b, "udf26-", 6) && strcmp(b, "udf26-tools"))
        cmd = b + 6;
    else {
        int i = 1;
        while (i < argc && argv[i][0] == '-') {
            if (!strcmp(argv[i], "-d") && i + 1 < argc) {
                default_dev = argv[i + 1];
                i += 2;
            } else if (!strcmp(argv[i], "--command") && i + 1 < argc) {
                /* where symlinks cannot be made (a read-only medium) */
                cmd = argv[i + 1];
                argv[i + 1] = argv[0];
                i++;
                break;
            } else if (!strncmp(argv[i], "--command=", 10)) {
                cmd = argv[i] + 10;
                argv[i] = argv[0];
                break;
            } else if (!strcmp(argv[i], "--version")) {
                printf("udf26-tools %s\n", UDF_VERSION);
                return 0;
            } else {
                usage();
                return strcmp(argv[i], "-h") && strcmp(argv[i], "--help") ? 2 : 0;
            }
        }
        if (cmd) {                  /* argv[i]: the command's argv[0] */
        } else if (i >= argc) {
            usage();
            return 2;
        } else
            cmd = argv[i];
        argv += i;
        argc -= i;
    }
    /* -d DEVICE before the command's own options (udf26-ls -d disc.img -l) */
    if (argc > 2 && !strcmp(argv[1], "-d")) {
        default_dev = argv[2];
        argv[2] = argv[0];
        argv += 2;
        argc -= 2;
    }
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
        if (!strcmp(cmd, cmds[i].name)) {
            static char name[64];
            snprintf(name, sizeof(name), "udf26-%s", cmds[i].name);
            me = name;
            optind = 1;
            int rc = cmds[i].fn(argc, argv);
            discs_close();
            return rc == 2 ? 2 : failed ? 1 : rc;
        }
    fprintf(stderr, "udf26-tools: unknown command %s\n\n", cmd);
    usage();
    return 2;
}
