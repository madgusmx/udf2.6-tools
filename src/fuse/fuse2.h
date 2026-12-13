/*
 * fuse2.h - libfuse 2.9 under the names of libfuse 3, for the systems that
 * have no other (Debian 9 and older). Included by udf26fs.c after
 * fuse_lowlevel.h: there a mount comes before its session, here the session
 * mounts; a rename has no flags; a forget counts in unsigned long.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */
#ifndef UDF26_FUSE2_H
#define UDF26_FUSE2_H

static char *g_mountpoint;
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

static void fuse2_session_destroy(struct fuse_session *se)
{
    fuse2_unmount(se);
    fuse_session_destroy(se);
}

static const char *fuse2_version(void)
{
    static char v[16];

    snprintf(v, sizeof(v), "%d.%d", fuse_version() / 10, fuse_version() % 10);
    return v;
}

#define fuse_session_new(args, ops, size, data) fuse2_session_new(args, ops, size)
#define fuse_session_mount(se, mountpoint)      0       /* done */
#define fuse_session_unmount(se)                fuse2_unmount(se)
#define fuse_session_destroy(se)                fuse2_session_destroy(se)
#define fuse_pkgversion()                       fuse2_version()

#endif /* UDF26_FUSE2_H */
