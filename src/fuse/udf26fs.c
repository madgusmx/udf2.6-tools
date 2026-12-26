/*
 * udf26fs.c - Mount a UDF 2.01/2.50/2.60 volume read-write with FUSE
 *
 *   udf26fs [options] DEVICE|IMAGE MOUNTPOINT
 *
 * A thin adapter from the FUSE low-level API to udf_fs.h. Changes are kept
 * in RAM and committed in the background (see docs/WRITE_ENGINE.md); a
 * clean unmount (fusermount3 -u, umount) or SIGTERM writes everything and
 * marks the volume closed.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef FUSE_USE_VERSION            /* the Makefile says: 32 before libfuse 3.12, 26 with libfuse 2, 25 with its 2.5 */
#define FUSE_USE_VERSION 312
#endif

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#if defined(__clang__) || __GNUC__ * 100 + __GNUC_MINOR__ >= 408
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"   /* stray semicolons in the libfuse headers */
#include <fuse_lowlevel.h>
#pragma GCC diagnostic pop
#else
#include <fuse_lowlevel.h>
#endif
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "udf_dev.h"
#include "udf_fs.h"
#include "udf_mon.h"
#if FUSE_USE_VERSION < 30
#include "fuse2.h"
#endif

#ifndef UDF_VERSION
#define UDF_VERSION "0.4.0"
#endif
#define UDF26FS_VERSION UDF_VERSION
#if FUSE_VERSION < 27
#define SUBTYPE ""              /* (it came with 2.7) the mount is of type "fuse" */
#else
#define SUBTYPE "subtype=udf26,"
#endif
#define TIMEOUT 3600.0          /* we are the only writer: the kernel may cache long */
#define MAX_IO  (1u << 20)

static udf_fs_t *g_fs;

/* errors counted for udf26top (a name not found is an answer, not an error) */
static int mon_reply_err(fuse_req_t req, int err)
{
    if (err && err != ENOENT && err != ENODATA)
        atomic_fetch_add_explicit(&udf_mon_op_errors, 1, memory_order_relaxed);
    return fuse_reply_err(req, err);
}
#define fuse_reply_err mon_reply_err

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static uint64_t ino_in(fuse_ino_t ino) { return ino == FUSE_ROOT_ID ? UDF_FS_ROOT_INO : ino; }

static void reply_entry(fuse_req_t req, int err, const struct stat *st)
{
    if (err) {
        fuse_reply_err(req, -err);
        return;
    }
    struct fuse_entry_param e;
    memset(&e, 0, sizeof(e));
    e.ino = st->st_ino;
    e.attr = *st;
    e.attr_timeout = TIMEOUT;
    e.entry_timeout = TIMEOUT;
    fuse_reply_entry(req, &e);
}

static udf_fs_ctx_t req_ctx(fuse_req_t req)
{
    const struct fuse_ctx *c = fuse_req_ctx(req);
#if FUSE_VERSION >= 28
    udf_fs_ctx_t x = { c->uid, c->gid, c->umask };
#else
    udf_fs_ctx_t x = { c->uid, c->gid, 0 };         /* (the kernel applied it already) */
#endif
    return x;
}

/* ------------------------------------------------------------------------- */
/* operations                                                                */
/* ------------------------------------------------------------------------- */

static bool g_sync_read;            /* -o sync_read: one read of a file at a time from the kernel */

#if FUSE_USE_VERSION < 26
static void op_init(void *userdata) { (void)userdata; }     /* nothing to choose */
#else
static void op_init(void *userdata, struct fuse_conn_info *conn)
{
    (void)userdata;
#ifdef FUSE_CAP_SPLICE_READ             /* libfuse 2.8.5 */
    if (conn->capable & FUSE_CAP_SPLICE_READ)
        conn->want &= ~FUSE_CAP_SPLICE_READ;
#endif
    conn->max_write = MAX_IO;
    conn->max_readahead = MAX_IO;
#if FUSE_USE_VERSION < 30
#ifdef FUSE_CAP_BIG_WRITES              /* libfuse 2.8 */
    conn->want |= conn->capable & FUSE_CAP_BIG_WRITES;      /* always so in libfuse 3 */
#endif
    conn->async_read = !g_sync_read;
#endif
#ifdef FUSE_CAP_ASYNC_READ
    if (g_sync_read)
        conn->want &= ~FUSE_CAP_ASYNC_READ;
    else if (conn->capable & FUSE_CAP_ASYNC_READ)
        conn->want |= FUSE_CAP_ASYNC_READ;
#endif
}
#endif

static void op_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    udf_mon_op(MON_LOOKUP);
    struct stat st;
    int err = udf_fs_lookup(g_fs, ino_in(parent), name, &st);
    if (err == -ENOENT) {
        /* negative entry, cached by the kernel */
        struct fuse_entry_param e;
        memset(&e, 0, sizeof(e));
        e.entry_timeout = TIMEOUT;
        fuse_reply_entry(req, &e);
        return;
    }
    reply_entry(req, err, &st);
}

#if FUSE_USE_VERSION < 30
typedef unsigned long forget_t;
#else
typedef uint64_t forget_t;
#endif

static void op_forget(fuse_req_t req, fuse_ino_t ino, forget_t n)
{
    udf_mon_op(MON_FORGET);
    udf_fs_forget(g_fs, ino_in(ino), n);
    fuse_reply_none(req);
}

#if FUSE_VERSION >= 29
static void op_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *f)
{
    udf_mon_op(MON_FORGET);
    for (size_t i = 0; i < count; i++)
        udf_fs_forget(g_fs, ino_in(f[i].ino), f[i].nlookup);
    fuse_reply_none(req);
}
#endif

static void op_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_GETATTR);
    (void)fi;
    struct stat st;
    int err = udf_fs_getattr(g_fs, ino_in(ino), &st);
    if (err)
        fuse_reply_err(req, -err);
    else
        fuse_reply_attr(req, &st, TIMEOUT);
}

static void op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
                       struct fuse_file_info *fi)
{
    udf_mon_op(MON_SETATTR);
    (void)fi;
    int set = 0;
    if (to_set & FUSE_SET_ATTR_MODE)      set |= UDF_SET_MODE;
    if (to_set & FUSE_SET_ATTR_UID)       set |= UDF_SET_UID;
    if (to_set & FUSE_SET_ATTR_GID)       set |= UDF_SET_GID;
    if (to_set & FUSE_SET_ATTR_SIZE)      set |= UDF_SET_SIZE;
    if (to_set & FUSE_SET_ATTR_ATIME)     set |= UDF_SET_ATIME;
    if (to_set & FUSE_SET_ATTR_MTIME)     set |= UDF_SET_MTIME;
#ifdef FUSE_SET_ATTR_ATIME_NOW          /* libfuse 2.8 */
    if (to_set & FUSE_SET_ATTR_ATIME_NOW) set |= UDF_SET_ATIME_NOW;
    if (to_set & FUSE_SET_ATTR_MTIME_NOW) set |= UDF_SET_MTIME_NOW;
#endif
    struct stat st;
    int err = udf_fs_setattr(g_fs, ino_in(ino), attr, set, &st);
    if (err)
        fuse_reply_err(req, -err);
    else
        fuse_reply_attr(req, &st, TIMEOUT);
}

static void op_readlink(fuse_req_t req, fuse_ino_t ino)
{
    udf_mon_op(MON_READLINK);
    char buf[PATH_MAX + 1];
    int err = udf_fs_readlink(g_fs, ino_in(ino), buf, sizeof(buf));
    if (err)
        fuse_reply_err(req, -err);
    else
        fuse_reply_readlink(req, buf);
}

static void op_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t rdev)
{
    udf_mon_op(MON_MKNOD);
    (void)rdev;
    udf_fs_ctx_t c = req_ctx(req);
    struct stat st;
    reply_entry(req, udf_fs_mknod(g_fs, &c, ino_in(parent), name, mode, &st), &st);
}

static void op_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode)
{
    udf_mon_op(MON_MKDIR);
    udf_fs_ctx_t c = req_ctx(req);
    struct stat st;
    reply_entry(req, udf_fs_mkdir(g_fs, &c, ino_in(parent), name, mode, &st), &st);
}

static void op_symlink(fuse_req_t req, const char *target, fuse_ino_t parent, const char *name)
{
    udf_mon_op(MON_SYMLINK);
    udf_fs_ctx_t c = req_ctx(req);
    struct stat st;
    reply_entry(req, udf_fs_symlink(g_fs, &c, ino_in(parent), name, target, &st), &st);
}

static void op_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname)
{
    udf_mon_op(MON_LINK);
    struct stat st;
    reply_entry(req, udf_fs_link(g_fs, ino_in(ino), ino_in(newparent), newname, &st), &st);
}

static void op_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    udf_mon_op(MON_UNLINK);
    fuse_reply_err(req, -udf_fs_unlink(g_fs, ino_in(parent), name));
}

static void op_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    udf_mon_op(MON_RMDIR);
    fuse_reply_err(req, -udf_fs_rmdir(g_fs, ino_in(parent), name));
}

static void op_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent,
                      const char *newname, unsigned int flags)
{
    udf_mon_op(MON_RENAME);
    fuse_reply_err(req, -udf_fs_rename(g_fs, ino_in(parent), name, ino_in(newparent), newname, flags));
}
#if FUSE_USE_VERSION < 30
static void op_rename2(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent, const char *newname)
{
    op_rename(req, parent, name, newparent, newname, 0);
}
#define op_rename op_rename2
#endif

static void op_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_OPEN);
    int err = udf_fs_open(g_fs, ino_in(ino), (fi->flags & O_TRUNC) != 0);
    if (err) {
        fuse_reply_err(req, -err);
        return;
    }
    fi->keep_cache = 1;
    fuse_reply_open(req, fi);
}

static void op_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
                      struct fuse_file_info *fi)
{
    udf_mon_op(MON_CREATE);
    udf_fs_ctx_t c = req_ctx(req);
    struct stat st;
    int err = udf_fs_mknod(g_fs, &c, ino_in(parent), name, (mode & ~S_IFMT) | S_IFREG, &st);
    if (err == -EEXIST && !(fi->flags & O_EXCL))
        err = udf_fs_lookup(g_fs, ino_in(parent), name, &st);
    if (!err && (err = udf_fs_open(g_fs, st.st_ino, (fi->flags & O_TRUNC) != 0))) {
        udf_fs_forget(g_fs, st.st_ino, 1);
    }
    if (err) {
        fuse_reply_err(req, -err);
        return;
    }
    struct fuse_entry_param e;
    memset(&e, 0, sizeof(e));
    e.ino = st.st_ino;
    udf_fs_getattr(g_fs, st.st_ino, &e.attr);
    e.attr_timeout = e.entry_timeout = TIMEOUT;
    fi->keep_cache = 1;
    if (fuse_reply_create(req, &e, fi) == -ENOENT) {
        /* the caller went away: undo the open and the lookup */
        udf_fs_release(g_fs, st.st_ino);
        udf_fs_forget(g_fs, st.st_ino, 1);
    }
}

static void op_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi)
{
    udf_mon_op(MON_READ);
    (void)fi;
    if (size > MAX_IO)
        size = MAX_IO;
    char *buf = malloc(size ? size : 1);
    if (!buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    ssize_t n = udf_fs_read(g_fs, ino_in(ino), buf, size, off);
    if (n < 0)
        fuse_reply_err(req, (int)-n);
    else {
        atomic_fetch_add_explicit(&udf_mon_app_read, (uint64_t)n, memory_order_relaxed);
        fuse_reply_buf(req, buf, (size_t)n);
    }
    free(buf);
}

static void op_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size, off_t off,
                     struct fuse_file_info *fi)
{
    udf_mon_op(MON_WRITE);
    (void)fi;
    ssize_t n = udf_fs_write(g_fs, ino_in(ino), buf, size, off);
    if (n < 0)
        fuse_reply_err(req, (int)-n);
    else {
        atomic_fetch_add_explicit(&udf_mon_app_written, (uint64_t)n, memory_order_relaxed);
        fuse_reply_write(req, (size_t)n);
    }
}

static void op_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_FLUSH);
    (void)ino;
    (void)fi;
    fuse_reply_err(req, 0);         /* close(2) does not commit; fsync and unmount do */
}

static void op_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_RELEASE);
    (void)fi;
    fuse_reply_err(req, -udf_fs_release(g_fs, ino_in(ino)));
}

static void op_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi)
{
    udf_mon_op(MON_FSYNC);
    (void)ino;
    (void)datasync;
    (void)fi;
    fuse_reply_err(req, -udf_fs_sync(g_fs));
}

static void op_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_OPENDIR);
    struct stat st;
    int err = udf_fs_getattr(g_fs, ino_in(ino), &st);
    if (!err && !S_ISDIR(st.st_mode))
        err = -ENOTDIR;
    if (err) {
        fuse_reply_err(req, -err);
        return;
    }
#if FUSE_VERSION >= 35
    fi->cache_readdir = 1;
#endif
    fi->keep_cache = 1;
    fuse_reply_open(req, fi);
}

typedef struct dirbuf {
    fuse_req_t req;
    char      *buf;
    size_t     size, used;
} dirbuf_t;

static int fill_entry(void *ctx, const char *name, const struct stat *st, off_t next)
{
    dirbuf_t *d = ctx;
    size_t need = fuse_add_direntry(d->req, d->buf + d->used, d->size - d->used, name, st, next);
    if (need > d->size - d->used)
        return 1;
    d->used += need;
    return 0;
}

static void op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info *fi)
{
    udf_mon_op(MON_READDIR);
    (void)fi;
    dirbuf_t d = { req, malloc(size), size, 0 };
    if (!d.buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    int err = udf_fs_readdir(g_fs, ino_in(ino), off, fill_entry, &d);
    if (err)
        fuse_reply_err(req, -err);
    else
        fuse_reply_buf(req, d.buf, d.used);
    free(d.buf);
}

static void op_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    udf_mon_op(MON_RELEASEDIR);
    (void)ino;
    (void)fi;
    fuse_reply_err(req, 0);
}

static void op_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi)
{
    udf_mon_op(MON_FSYNC);
    op_fsync(req, ino, datasync, fi);
}

#if FUSE_USE_VERSION < 26
static void op_statfs(fuse_req_t req)
#else
static void op_statfs(fuse_req_t req, fuse_ino_t ino)
#endif
{
#if FUSE_USE_VERSION >= 26
    (void)ino;
#endif
    udf_mon_op(MON_STATFS);
    struct statvfs sv;
    int err = udf_fs_statfs(g_fs, &sv);
    if (err)
        fuse_reply_err(req, -err);
    else
        fuse_reply_statfs(req, &sv);
}

static const struct fuse_lowlevel_ops OPS = {
    .init         = op_init,
    .lookup       = op_lookup,
    .forget       = op_forget,
#if FUSE_VERSION >= 29
    .forget_multi = op_forget_multi,
#endif
    .getattr      = op_getattr,
    .setattr      = op_setattr,
    .readlink     = op_readlink,
    .mknod        = op_mknod,
    .mkdir        = op_mkdir,
    .unlink       = op_unlink,
    .rmdir        = op_rmdir,
    .symlink      = op_symlink,
    .rename       = op_rename,
    .link         = op_link,
    .open         = op_open,
    .read         = op_read,
    .write        = op_write,
    .flush        = op_flush,
    .release      = op_release,
    .fsync        = op_fsync,
    .opendir      = op_opendir,
    .readdir      = op_readdir,
    .releasedir   = op_releasedir,
    .fsyncdir     = op_fsyncdir,
    .statfs       = op_statfs,
    .create       = op_create,
};

/* ------------------------------------------------------------------------- */
/* options                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct opts {
    char    *device;
    int      speed, improve, verify, save_speed;    /* verify: 0 default, 1 on, 2 off, 3 on error */
    int      ro, force, close_disc, show_help, show_version, foreground, debug, single;
    int      uid, gid;
    unsigned commit;                /* seconds */
    unsigned cache_mb;
    int      read_turns;            /* 0 default, 1 on, 2 off */
    int      sync_read;
    unsigned read_slice, read_idle, read_ahead_mb, read_near_mb;
    char    *spill;
    char    *log;
    char    *keyfile;
    int      wait_medium;           /* seconds; -1: default */
} opts_t;

#define OPT(t, p) { t, offsetof(opts_t, p), 1 }
static const struct fuse_opt OPT_SPEC[] = {
    OPT("ro", ro),
    OPT("force", force),
    OPT("close", close_disc),
    OPT("speed=%d", speed),
    OPT("improve=%d", improve),
    OPT("save_speed", save_speed),
    { "improve", offsetof(opts_t, improve), 1 },
    { "verify", offsetof(opts_t, verify), 1 },
    { "noverify", offsetof(opts_t, verify), 2 },
    { "verify=onerror", offsetof(opts_t, verify), 3 },
    OPT("uid=%d", uid),
    OPT("gid=%d", gid),
    OPT("commit=%u", commit),
    OPT("cache=%u", cache_mb),
    { "read_turns", offsetof(opts_t, read_turns), 1 },
    { "noread_turns", offsetof(opts_t, read_turns), 2 },
    OPT("sync_read", sync_read),
    OPT("read_slice=%u", read_slice),
    OPT("read_idle=%u", read_idle),
    OPT("read_ahead=%u", read_ahead_mb),
    OPT("read_near=%u", read_near_mb),
    OPT("spill=%s", spill),
    OPT("log=%s", log),
    OPT("keyfile=%s", keyfile),
    OPT("wait_medium=%d", wait_medium),
    OPT("-h", show_help),
    OPT("--help", show_help),
    OPT("-V", show_version),
    OPT("--version", show_version),
    OPT("-f", foreground),
    OPT("-d", debug),
    OPT("debug", debug),
    OPT("-s", single),
    FUSE_OPT_END
};

#if FUSE_USE_VERSION >= 30
static char *g_mountpoint;
#endif

static int opt_proc(void *data, const char *arg, int key, struct fuse_args *outargs)
{
    opts_t *o = data;
    (void)outargs;
    if (key == FUSE_OPT_KEY_NONOPT) {
        if (!o->device) {
            o->device = realpath(arg, NULL);
            if (!o->device) {
                fprintf(stderr, "udf26fs: %s: %s\n", arg, strerror(errno));
                return -1;
            }
            return 0;
        }
        if (!g_mountpoint) {
            g_mountpoint = strdup(arg);
            return 0;
        }
        fprintf(stderr, "udf26fs: unexpected argument '%s'\n", arg);
        return -1;
    }
    return 1;                       /* keep for FUSE (-o allow_other, ...) */
}

static void usage(void)
{
    printf("usage: udf26fs [options] DEVICE|IMAGE MOUNTPOINT\n"
           "\n"
           "Mount a UDF 2.01, 2.50 or 2.60 volume read-write.\n"
           "\n"
           "options:\n"
           "  -o ro            mount read-only\n"
           "  -o force         mount read-write even if the volume was not closed cleanly\n"
           "  -o close         DVD-RW, BD-R, DVD-R, DVD+R: close the session at unmount so that other systems read it\n"
           "  -o noverify      do not read writes back to check them (default: checked on optical discs)\n"
           "  -o verify        read writes back to check them on any medium\n"
           "  -o verify=onerror  only after a write fails (new, good media: faster; a bad write\n"
           "                   the drive reports as done is not caught)\n"
           "  -o speed=N       optical write speed: the fastest the disc offers up to Nx (default: the\n"
           "                   slowest it offers; 0 = the drive's choice)\n"
           "  -o improve[=N]   N steps (default 1) above the slowest speed offered\n"
           "  -o save_speed    after an unmount with no failed or wrong write, discs with the same\n"
           "                   media ID (udf-drive shows it) are written at this speed by themselves\n"
           "                   (~/.config/udf26/media-speeds); a failure under it takes it out\n"
           "  -o uid=N,gid=N   owner shown for files with no owner recorded (default: you; under\n"
           "                   sudo, the user who ran sudo)\n"
           "  -o commit=SEC    commit changes at most SEC seconds after they are made (default 30)\n"
           "  -o cache=MB      changes kept in RAM before writes wait for a commit (default 512)\n"
           "  -o spill=DIR     let changes beyond the RAM limit overflow into a file in DIR\n"
           "  -o noread_turns  optical: files read at once share the drive freely (default: in turns)\n"
           "  -o read_turns    take turns on any medium\n"
           "  -o sync_read     the kernel asks for one piece of a file at a time (default: several at once)\n"
           "  -o read_slice=SEC  longest turn of one stream of reads (default 10)\n"
           "  -o read_idle=MS    a stream that stops before the end of its file loses its turn after this long (default 1000)\n"
           "  -o read_ahead=MB   read ahead by the stream holding the drive (default 4)\n"
           "  -o read_near=MB    a read this close to where a stream ended continues it (default 2)\n"
           "  -o log=FILE      append messages to FILE (they are discarded in the background)\n"
           "  -o keyfile=FILE  an encrypted medium (LUKS2): the passphrase is FILE's whole contents\n"
           "  -o wait_medium=S a disc taken out (or a drive unplugged) is waited for this long, then\n"
           "                   writes fail (default 3600; 0: no limit); the same disc put back, in\n"
           "                   this or another drive, goes on where it was\n"
           "                   (default: asked at the terminal)\n"
           "  -o allow_other   let other users access the mount (see fuse(8); always when run as root)\n"
           "  -f               stay in the foreground\n"
           "  -d               debug: foreground, print every FUSE request\n"
           "  -s               single-threaded\n"
           "  -V, --version    print the version\n"
           "  -h, --help       this help\n"
           "\n"
           "Changes are kept in RAM and written in the background; unmount with\n"
           "'fusermount3 -u MOUNTPOINT' (or umount) to write everything and close the volume.\n");
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    opts_t o = { .uid = -1, .gid = -1, .speed = -1, .wait_medium = -1 };
    if (fuse_opt_parse(&args, &o, OPT_SPEC, opt_proc) == -1)
        return 2;
    if (o.show_version) {
        printf("udf26fs %s (libfuse %s)\n", UDF26FS_VERSION, fuse_pkgversion());
        return 0;
    }
    if (o.show_help) {
        usage();
        return 0;
    }
    if (!o.device || !g_mountpoint) {
        usage();
        return 2;
    }
    if (o.debug) {
        o.foreground = 1;
        fuse_opt_add_arg(&args, "-d");
    }
    char fsname[PATH_MAX + 16];
    snprintf(fsname, sizeof(fsname), "-ofsname=udf26:%s," SUBTYPE "default_permissions", o.device);
    fuse_opt_add_arg(&args, fsname);
    /* Mounted by root (sudo udf26fs ...): everyone may enter, as with any
     * disk (the kernel still checks each file's permissions), and files
     * with no owner recorded belong to the user who ran sudo. */
    if (geteuid() == 0) {
        fuse_opt_add_arg(&args, "-oallow_other");
        const char *su = getenv("SUDO_UID"), *sg = getenv("SUDO_GID");
        if (o.uid < 0 && su && *su)
            o.uid = atoi(su);
        if (o.gid < 0 && sg && *sg)
            o.gid = atoi(sg);
    }
    if (o.ro)
        fuse_opt_add_arg(&args, "-oro");
    if (o.speed >= 0)
        udf_dev_write_speed_x = (unsigned)o.speed, udf_dev_write_speed_auto = false;
    if (o.improve > 0)
        udf_dev_write_speed_improve = (unsigned)o.improve;
    udf_dev_save_speed = o.save_speed;

    /*
     * An encrypted medium: the passphrase is asked for here, at the terminal
     * (the background process has none); the volume key found stays in this
     * process for the mount below.
     */
    if (udf_dev_unlock(o.device, o.keyfile)) {
        fprintf(stderr, "udf26fs: cannot open %s: %s\n", o.device, udf_dev_crypt_why());
        return 1;
    }

    /*
     * The block cache starts a writer thread, which a fork would lose: go to
     * the background first, and let the parent report how the mount went.
     */
    char *mp_abs = realpath(g_mountpoint, NULL);     /* before the background process leaves for / */
    int pfd[2] = { -1, -1 };
    if (!o.foreground) {
        if (pipe(pfd)) {
            perror("udf26fs: pipe");
            return 1;
        }
        pid_t pid = fork();
        if (pid < 0) {
            perror("udf26fs: fork");
            return 1;
        }
        if (pid > 0) {
            close(pfd[1]);
            char status = 1;
            if (read(pfd[0], &status, 1) != 1)
                status = 1;
            if (status)
                waitpid(pid, NULL, 0);
            return status;
        }
        close(pfd[0]);
        setsid();
    }

    udf_bc_config_t cache;
    udf_bc_default_config(&cache);
    if (o.verify)
        cache.verify = o.verify == 1 ? 1 : o.verify == 3 ? UDF_BC_VERIFY_ONERROR : 0;
    if (o.commit) {
        cache.max_age_ms = o.commit * 1000;
        if (cache.idle_ms > cache.max_age_ms)
            cache.idle_ms = cache.max_age_ms;
    }
    if (o.cache_mb)
        cache.ram_limit = (size_t)o.cache_mb << 20;
    if (o.spill)
        cache.spill_dir = o.spill;
    if (o.read_turns)
        cache.read_turns = o.read_turns == 1;
    g_sync_read = o.sync_read;
    if (o.read_slice)
        cache.read_slice_ms = o.read_slice * 1000;
    if (o.read_idle)
        cache.read_idle_ms = o.read_idle;
    if (o.read_ahead_mb)
        cache.read_turn_ahead = (size_t)o.read_ahead_mb << 20;
    if (o.read_near_mb)
        cache.read_near = (size_t)o.read_near_mb << 20;
    udf_fs_options_t fo = { .read_only = o.ro, .force = o.force, .close_disc = o.close_disc, .cache = &cache,
                            .uid = o.uid >= 0 ? (uid_t)o.uid : getuid(),
                            .gid = o.gid >= 0 ? (gid_t)o.gid : getgid() };
    int rc = 1;
    int err = udf_fs_mount(o.device, &fo, &g_fs);
    if (err) {
        fprintf(stderr, "udf26fs: cannot mount %s: %s\n", o.device,
                udf_dev_crypt_why()[0] ? udf_dev_crypt_why() : strerror(-err));
        goto report;
    }
    if (o.wait_medium >= 0)
        udf_fs_set_wait_medium(g_fs, (unsigned)o.wait_medium);
    if (!o.ro && !udf_fs_writable(g_fs))
        fprintf(stderr, "udf26fs: %s is mounted read-only (see the messages above)\n", o.device);
    if (!udf_fs_writable(g_fs))
        fuse_opt_add_arg(&args, "-oro");

    struct fuse_session *se = fuse_session_new(&args, &OPS, sizeof(OPS), NULL);
    if (!se)
        goto unmount_udf;
    if (fuse_set_signal_handlers(se))
        goto destroy;
    if (fuse_session_mount(se, g_mountpoint))
        goto signals;

    if (!o.foreground) {
        char ok = 0;
        if (write(pfd[1], &ok, 1) != 1)
            perror("udf26fs: write");
        close(pfd[1]);
        pfd[1] = -1;
        if (chdir("/"))
            perror("udf26fs: chdir");
        int nul = open("/dev/null", O_RDWR);
        int logfd = o.log ? open(o.log, O_WRONLY | O_CREAT | O_APPEND, 0644) : -1;
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(logfd >= 0 ? logfd : nul, 2);
            if (nul > 2)
                close(nul);
        }
        if (logfd > 2)
            close(logfd);
    }

    /* after the messages found their place: udf26top follows them from here */
    if (udf_mon_start(g_fs, o.device, mp_abs ? mp_abs : g_mountpoint, fo.uid))
        fprintf(stderr, "udf26fs: udf26top will not see this mount\n");

    if (o.single) {
        rc = fuse_session_loop(se);
    } else {
#if FUSE_USE_VERSION >= 312
        struct fuse_loop_config *lc = fuse_loop_cfg_create();
        fuse_loop_cfg_set_clone_fd(lc, 0);
        fuse_loop_cfg_set_max_threads(lc, 16);
        rc = fuse_session_loop_mt(se, lc);
        fuse_loop_cfg_destroy(lc);
#elif FUSE_USE_VERSION < 30
        rc = fuse_session_loop_mt(se);
#else
        struct fuse_loop_config lc = { .clone_fd = 0, .max_idle_threads = 10 };
        rc = fuse_session_loop_mt(se, &lc);
#endif
    }
    /* why it ends: for who finds the mount gone */
    if (rc > 0)
        fprintf(stderr, "udf26fs: told to stop by signal %d: writing what is left\n", rc);
    else if (rc < 0)
        fprintf(stderr, "udf26fs: FUSE failed (%s): writing what is left\n", strerror(-rc));
    else
        fprintf(stderr, "udf26fs: unmounted: writing what is left\n");
    rc = rc ? 1 : 0;
    fuse_session_unmount(se);
signals:
    fuse_remove_signal_handlers(se);
destroy:
    fuse_session_destroy(se);
unmount_udf:
    udf_fs_stop_waiting(g_fs);              /* a disc taken out: 5 more minutes, then give up */
    err = udf_fs_unmount(g_fs);             /* writes everything, closes the volume */
    if (err) {
        fprintf(stderr, "udf26fs: final commit of %s failed: %s\n", o.device, strerror(-err));
        rc = 1;
    }
report:
    udf_mon_stop();
    if (pfd[1] >= 0) {
        char st = 1;
        if (write(pfd[1], &st, 1) != 1)
            rc = 1;
        close(pfd[1]);
    }
    fuse_opt_free_args(&args);
    free(o.device);
    free(g_mountpoint);
    free(mp_abs);
    return rc;
}
