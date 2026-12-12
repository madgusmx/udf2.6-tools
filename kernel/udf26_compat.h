/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_compat.h - one source for the kernels udf26 is built on: what moved
 * in the VFS and the block layer between Linux 6.1 (Debian 12) and the
 * current kernels is named once here.
 *
 * Supported: 6.1 or later, without gaps (tests/vm/build-matrix.sh builds it
 * against every version).
 */
#ifndef UDF26_COMPAT_H
#define UDF26_COMPAT_H

#include <linux/version.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#include <linux/filelock.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
#error "udf26: Linux 6.1 or later is needed by this branch"
#endif

/* ---- the VFS ---- */

/* 6.3: the id mapping of the mount is a struct mnt_idmap; 7.4: a const one */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
typedef const struct mnt_idmap u26_idmap;
#define U26_NOP_IDMAP (&nop_mnt_idmap)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
typedef struct mnt_idmap u26_idmap;
#define U26_NOP_IDMAP (&nop_mnt_idmap)
#else
typedef struct user_namespace u26_idmap;
#define U26_NOP_IDMAP (&init_user_ns)
#endif

/* the ctime accessors: 6.6, and whatever stable kernel took them (Kbuild looks) */
#ifndef U26_HAVE_CTIME
static inline struct timespec64 inode_get_ctime(const struct inode *in) { return in->i_ctime; }
static inline struct timespec64 inode_set_ctime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_ctime = ts;
	return ts;
}
static inline struct timespec64 inode_set_ctime_current(struct inode *in)
{
	return inode_set_ctime_to_ts(in, current_time(in));
}
#endif

/* the same for atime and mtime: 6.7, and 6.6.y */
#ifndef U26_HAVE_AMTIME
static inline struct timespec64 inode_get_atime(const struct inode *in) { return in->i_atime; }
static inline struct timespec64 inode_get_mtime(const struct inode *in) { return in->i_mtime; }
static inline struct timespec64 inode_set_atime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_atime = ts;
	return ts;
}
static inline struct timespec64 inode_set_mtime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_mtime = ts;
	return ts;
}
static inline struct timespec64 simple_inode_init_ts(struct inode *in)
{
	struct timespec64 ts = inode_set_ctime_current(in);

	in->i_atime = ts;
	in->i_mtime = ts;
	return ts;
}
#endif

/* 6.12: write_begin hands over a folio */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
typedef struct folio u26_wbpage;
#else
typedef struct page u26_wbpage;
#endif

/* 6.15: mkdir returns a dentry (NULL: the one it was given) or an error */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
typedef struct dentry *u26_mkdir_ret;
#define U26_MKDIR_RET(err) ERR_PTR(err)
#else
typedef int u26_mkdir_ret;
#define U26_MKDIR_RET(err) (err)
#endif

/* 7.3: create lost its "must be new" argument */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
#define U26_CREATE_EXCL
#else
#define U26_CREATE_EXCL , bool excl
#endif

/* 6.17: write_begin takes the kiocb in place of the file */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
typedef const struct kiocb u26_wbfile;
#else
typedef struct file u26_wbfile;
#endif

/* 6.19: i_state only through accessors */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
#define u26_inode_is_new(in) (inode_state_read_once(in) & I_NEW)
#else
#define u26_inode_is_new(in) ((in)->i_state & I_NEW)
#endif

/* 6.5: filemap_splice_read */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0)
#define filemap_splice_read generic_file_splice_read
#endif

/* ---- the block layer ---- */

/* 6.5: blk_mode_t and BLK_OPEN_* in place of fmode_t and FMODE_* */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0)
typedef fmode_t blk_mode_t;
#define BLK_OPEN_READ   FMODE_READ
#define BLK_OPEN_WRITE  FMODE_WRITE
#define BLK_OPEN_NDELAY FMODE_NDELAY
#define BLK_OPEN_EXCL   FMODE_EXCL
#endif

/*
 * The drive below the packet device, held exclusively: a struct file from
 * 6.9 on, a bdev_handle in 6.7 and 6.8, the block device itself before
 * (closed with its holder in 6.5 and 6.6, with the mode it was opened with
 * up to 6.4).
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
typedef struct file *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return file_bdev(h); }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? bdev_file_open_by_path(path, mode, holder, NULL) : bdev_file_open_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { bdev_fput(h); }
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
typedef struct bdev_handle *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h->bdev; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? bdev_open_by_path(path, mode, holder, NULL) : bdev_open_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { bdev_release(h); }
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
typedef struct block_device *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? blkdev_get_by_path(path, mode, holder, NULL) : blkdev_get_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { blkdev_put(h, holder); }
#else
typedef struct block_device *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? blkdev_get_by_path(path, mode, holder) : blkdev_get_by_dev(dev, mode, holder);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { blkdev_put(h, mode); }
#endif

/* 6.6: disk_force_media_change takes only the disk */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
#define u26_force_media_change(disk) disk_force_media_change(disk, DISK_EVENT_MEDIA_CHANGE)
#else
#define u26_force_media_change(disk) disk_force_media_change(disk)
#endif

/* 6.16: the request says which queue */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define u26_rq_map_kern(rq, buf, len, gfp) blk_rq_map_kern(rq, buf, len, gfp)
#else
#define u26_rq_map_kern(rq, buf, len, gfp) blk_rq_map_kern((rq)->q, rq, buf, len, gfp)
#endif

/* 6.5: release lost its mode argument */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
#define U26_RELEASE_ARGS struct gendisk *disk
#else
#define U26_RELEASE_ARGS struct gendisk *disk, fmode_t mode_unused
#endif

/* 6.4: class attributes take const pointers */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define U26_CLASS_CONST const
#else
#define U26_CLASS_CONST
#endif

#endif /* UDF26_COMPAT_H */
