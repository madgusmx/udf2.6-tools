/*
 * fuse2.h - libfuse 2.9 under the names of libfuse 3, for the systems that
 * have no other (Debian 9 and older). Included by udf26fs.c after
 * fuse_lowlevel.h: there a mount comes before its session, here the session
 * mounts; a rename has no flags; a forget counts in unsigned long. And
 * libfuse 2.5 (Debian 4), where a mount is a file descriptor.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */
#ifndef UDF26_FUSE2_H
#define UDF26_FUSE2_H

#if FUSE_VERSION < 27            /* (it came with 2.7) */
#define fuse_version() FUSE_VERSION
#endif

static char *g_mountpoint;

/* systems of before 2009 load the fuse module only when asked */
static void fuse2_module(void)
{
    if (access("/dev/fuse", F_OK) == 0 || geteuid() != 0)
        return;
    if (system("PATH=/sbin:/usr/sbin:/bin:/usr/bin modprobe fuse >/dev/null 2>&1") != 0)
        return;
    for (int i = 0; i < 50 && access("/dev/fuse", F_OK) != 0; i++)
        usleep(100000);                     /* udev makes the node a moment later */
}

#if FUSE_USE_VERSION < 26
#include <poll.h>

static int g_fuse2_fd = -1;

static void fuse2_unmount(struct fuse_session *se)
{
    struct pollfd p = { .fd = g_fuse2_fd, .events = 0 };
    (void)se;
    if (g_fuse2_fd < 0)
        return;
    if (poll(&p, 1, 0) != 1 || !(p.revents & POLLERR))      /* else fusermount did it already */
        fuse_unmount(g_mountpoint);
    g_fuse2_fd = -1;                        /* (closed with the session) */
}

static struct fuse_session *fuse2_session_new(struct fuse_args *args, const struct fuse_lowlevel_ops *ops, size_t size)
{
    struct fuse_session *se = NULL;
    struct fuse_chan *ch;

    fuse2_module();
    g_fuse2_fd = fuse_mount(g_mountpoint, args);
    if (g_fuse2_fd < 0)
        return NULL;
    ch = fuse_kern_chan_new(g_fuse2_fd);
    if (ch && (se = fuse_lowlevel_new(args, ops, size, NULL)))
        fuse_session_add_chan(se, ch);
    else
        fuse2_unmount(NULL);
    return se;
}

static const char *fuse2_version(void) { return "2.5"; }

static size_t fuse2_add_direntry(char *buf, size_t size, const char *name, const struct stat *st, off_t off)
{
    size_t need = fuse_dirent_size(strlen(name));
    if (need <= size)
        fuse_add_dirent(buf, name, st, off);
    return need;
}
#define fuse_add_direntry(req, buf, size, name, st, off) fuse2_add_direntry(buf, size, name, st, off)
#else
static struct fuse_chan *g_fuse2_chan;

static void fuse2_unmount(struct fuse_session *se)
{
    if (!g_fuse2_chan)
        return;
    if (se)
        fuse_session_remove_chan(g_fuse2_chan);
    fuse_unmount(g_mountpoint, g_fuse2_chan);
    g_fuse2_chan = NULL;
}

/* mounted first: fuse_mount takes the options of the mount out of args */
static struct fuse_session *fuse2_session_new(struct fuse_args *args, const struct fuse_lowlevel_ops *ops, size_t size)
{
    struct fuse_session *se;

    fuse2_module();
    g_fuse2_chan = fuse_mount(g_mountpoint, args);
    if (!g_fuse2_chan)
        return NULL;
    se = fuse_lowlevel_new(args, ops, size, NULL);
    if (se)
        fuse_session_add_chan(se, g_fuse2_chan);
    else
        fuse2_unmount(NULL);
    return se;
}

static const char *fuse2_version(void)
{
    static char v[16];

    snprintf(v, sizeof(v), "%d.%d", fuse_version() / 10, fuse_version() % 10);
    return v;
}
#endif

static void fuse2_session_destroy(struct fuse_session *se)
{
    fuse2_unmount(se);
    fuse_session_destroy(se);
}

#define fuse_session_new(args, ops, size, data) fuse2_session_new(args, ops, size)
#define fuse_session_mount(se, mountpoint)      0       /* done */
#define fuse_session_unmount(se)                fuse2_unmount(se)
#define fuse_session_destroy(se)                fuse2_session_destroy(se)
#define fuse_pkgversion()                       fuse2_version()

#endif /* UDF26_FUSE2_H */
