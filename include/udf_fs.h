/*
 * udf_fs.h - UDF file system operations on the in-RAM model
 *
 * Every operation changes in-RAM inodes and directories and writes file data
 * into the block cache; nothing waits for the medium. At each commit the
 * cache's snapshot callback serializes the changed file entries and
 * directories (space for them is reserved when the change is made, so a
 * commit never runs out of space). See docs/WRITE_ENGINE.md.
 *
 * The API is independent of FUSE (tools/udf26fs.c maps FUSE low-level
 * requests onto it) so it can be tested directly. Inode numbers: 1 is the
 * root; others are derived from the file entry location. Every lookup or
 * create that returns an inode adds one reference, released by
 * udf_fs_forget(), as in the FUSE low-level protocol.
 *
 * All functions return 0 (or a byte count) on success and -errno on failure.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_FS_H
#define UDF_FS_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include "udf_bcache.h"

/* the times of a struct stat (whole seconds only in glibc before 2.3: SuSE 8.1) */
#if defined(__GLIBC__) && __GLIBC__ * 100 + __GLIBC_MINOR__ < 203
#define UDF_ST_TIME(st, x)        ((struct timespec){ (st)->st_##x##time, 0 })
#define UDF_ST_SET_TIME(st, x, t) ((st)->st_##x##time = (t).tv_sec)
#else
#define UDF_ST_TIME(st, x)        ((st)->st_##x##tim)
#define UDF_ST_SET_TIME(st, x, t) ((st)->st_##x##tim = (t))
#endif

#define UDF_FS_ROOT_INO 1

/* A file's attributes: struct stat on Linux (what FUSE takes); on Windows
 * and MS-DOS, whose struct stat lacks them, the POSIX fields UDF keeps. */
#if defined(_WIN32) || defined(__DJGPP__)
typedef struct udf_stat {
    uint64_t        st_dev, st_ino, st_rdev;
    uint32_t        st_mode, st_nlink;
    uid_t           st_uid;
    gid_t           st_gid;
    int64_t         st_size, st_blocks;
    int32_t         st_blksize;
    struct timespec st_atim, st_mtim, st_ctim;
} udf_stat_t;
#ifdef _WIN32
typedef int64_t blkcnt_t;
#endif
#else
typedef struct stat udf_stat_t;
#endif

typedef struct udf_fs udf_fs_t;

typedef struct udf_fs_options {
    bool             read_only;
    bool             force;         /* read-write even if the volume was not closed cleanly */
    bool             close_disc;    /* DVD-RW written in order: close it at unmount */
    uid_t            uid;           /* reported for files whose owner is unspecified (-1) */
    gid_t            gid;
    udf_bc_config_t *cache;         /* NULL = defaults */
} udf_fs_options_t;

/* Who makes a request (owner of new files). */
typedef struct udf_fs_ctx {
    uid_t uid;
    gid_t gid;
    mode_t umask;
} udf_fs_ctx_t;

/* Attributes to change in udf_fs_setattr() */
enum {
    UDF_SET_MODE  = 1 << 0,
    UDF_SET_UID   = 1 << 1,
    UDF_SET_GID   = 1 << 2,
    UDF_SET_SIZE  = 1 << 3,
    UDF_SET_ATIME = 1 << 4,
    UDF_SET_MTIME = 1 << 5,
    UDF_SET_ATIME_NOW = 1 << 6,
    UDF_SET_MTIME_NOW = 1 << 7,
};

/* readdir callback: return non-zero to stop (buffer full). `next` is the
 * offset to resume after this entry. */
typedef int (*udf_fs_filldir_t)(void *ctx, const char *name, const udf_stat_t *st, off_t next);

int  udf_fs_mount(const char *path, const udf_fs_options_t *opt, udf_fs_t **out);
int  udf_fs_unmount(udf_fs_t *fs);          /* commits everything */
/* A medium that went away: how long writes wait for it (0: no limit), and,
 * unmounting, that it is waited for at most 5 more minutes. */
void udf_fs_set_wait_medium(udf_fs_t *fs, unsigned seconds);
void udf_fs_stop_waiting(udf_fs_t *fs);
bool udf_fs_writable(const udf_fs_t *fs);
/* A disc written in order (a quick-formatted DVD-RW, or a write-once disc) whose session
 * can be closed, so that other systems read it; it stays writable (a new session). */
bool udf_fs_can_close(const udf_fs_t *fs);
/* Mounted read-only because it was not closed cleanly (fsck.udf26 repairs it). */
bool udf_fs_unclean(const udf_fs_t *fs);
/* Close that session when the volume is unmounted (as the mount option close_disc). */
void udf_fs_close_at_unmount(udf_fs_t *fs, bool on);
uint32_t udf_fs_block_size(const udf_fs_t *fs);

int  udf_fs_lookup(udf_fs_t *fs, uint64_t parent, const char *name, udf_stat_t *st);
void udf_fs_forget(udf_fs_t *fs, uint64_t ino, uint64_t nlookup);
int  udf_fs_getattr(udf_fs_t *fs, uint64_t ino, udf_stat_t *st);
int  udf_fs_setattr(udf_fs_t *fs, uint64_t ino, const udf_stat_t *attr, int to_set, udf_stat_t *out);
int  udf_fs_readlink(udf_fs_t *fs, uint64_t ino, char *buf, size_t size);

/* mode: S_IFREG, S_IFDIR, S_IFIFO, S_IFSOCK (+ permissions) */
int  udf_fs_mknod(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                  mode_t mode, udf_stat_t *st);
int  udf_fs_mkdir(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                  mode_t mode, udf_stat_t *st);
int  udf_fs_symlink(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                    const char *target, udf_stat_t *st);
int  udf_fs_link(udf_fs_t *fs, uint64_t ino, uint64_t newparent, const char *newname, udf_stat_t *st);
int  udf_fs_unlink(udf_fs_t *fs, uint64_t parent, const char *name);
int  udf_fs_rmdir(udf_fs_t *fs, uint64_t parent, const char *name);
/* flags: 0 or RENAME_NOREPLACE */
int  udf_fs_rename(udf_fs_t *fs, uint64_t parent, const char *name, uint64_t newparent,
                   const char *newname, unsigned flags);

/* Directory listing from offset `off` (0 = start, with "." and ".."). */
int  udf_fs_readdir(udf_fs_t *fs, uint64_t ino, off_t off, udf_fs_filldir_t fill, void *ctx);

int  udf_fs_open(udf_fs_t *fs, uint64_t ino, bool truncate);
int  udf_fs_release(udf_fs_t *fs, uint64_t ino);
ssize_t udf_fs_read(udf_fs_t *fs, uint64_t ino, void *buf, size_t size, off_t off);
ssize_t udf_fs_write(udf_fs_t *fs, uint64_t ino, const void *buf, size_t size, off_t off);

int  udf_fs_sync(udf_fs_t *fs);             /* commit and wait (fsync) */
int  udf_fs_statfs(udf_fs_t *fs, struct statvfs *st);
/* "key value" lines about the volume, the medium and the cache, for
 * udf26top; never waits for a long operation (the space counts are the
 * last ones seen then) */
void udf_fs_monitor(udf_fs_t *fs, char *buf, size_t len);

#endif /* UDF_FS_H */
