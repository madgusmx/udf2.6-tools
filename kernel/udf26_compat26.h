/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_compat26.h - the rest of udf26_compat.h, for Linux 2.6: what is not
 * in 2.6.32 (Debian 6) of what the glue asks. Included by udf26_compat.h
 * after the kernel's own headers.
 */
#ifndef UDF26_COMPAT26_H
#define UDF26_COMPAT26_H

#include <linux/backing-dev.h>
#include <linux/buffer_head.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/rcupdate.h>

#ifndef SIZE_MAX
#define SIZE_MAX (~(size_t)0)
#endif
#ifndef round_up
#define round_up(x, y) ((((x) - 1) | ((__typeof__(x))((y) - 1))) + 1)
#endif
#ifndef pr_warn
#define pr_warn pr_warning
#endif
#ifndef MS_NOSEC
#define MS_NOSEC 0
#endif

#ifndef U26_HAVE_MEMZERO_EXPLICIT
static inline void memzero_explicit(void *p, size_t n)
{
	memset(p, 0, n);
	__asm__ __volatile__("" : : "r" (p) : "memory");
}
#endif

/* 2.6.39 */
static inline int u26_kstrtoint(const char *s, unsigned int base, int *n)
{
	long v;

	if (strict_strtol(s, base, &v) || v != (int)v)
		return -EINVAL;
	*n = (int)v;
	return 0;
}
#define kstrtoint(s, base, n) u26_kstrtoint(s, base, n)

/* 2.6.37: which of the processor's mappings need not be said */
static inline void *u26_kmap_atomic(struct page *page) { return kmap_atomic(page, KM_USER0); }
static inline void u26_kunmap_atomic(void *p) { kunmap_atomic(p, KM_USER0); }
#undef kmap_atomic
#undef kunmap_atomic
#define kmap_atomic(page) u26_kmap_atomic(page)
#define kunmap_atomic(p) u26_kunmap_atomic(p)

/* ---- inodes ---- */

#define U26_NO_I_RCU                            /* 2.6.38: no walk without references */
#define U26_DELETE_INODE                        /* 2.6.36: evict_inode */
#define U26_WRITE_INODE_WAIT                    /* 2.6.34: write_inode with a writeback_control */
#define U26_FSYNC_DENTRY                        /* 2.6.35: fsync without it (3.1: with a range) */

static inline void set_nlink(struct inode *in, unsigned int n) { in->i_nlink = n; }
static inline void ihold(struct inode *in) { atomic_inc(&in->i_count); }
static inline int sync_inode_metadata(struct inode *in, int wait) { return write_inode_now(in, wait); }
static inline void inode_init_owner(struct inode *in, const struct inode *dir, int mode)
{
	in->i_uid = current_fsuid();
	if (dir && (dir->i_mode & S_ISGID)) {
		in->i_gid = dir->i_gid;
		if (S_ISDIR(mode))
			mode |= S_ISGID;
	} else {
		in->i_gid = current_fsgid();
	}
	in->i_mode = mode;
}
static inline void truncate_setsize(struct inode *in, loff_t size)
{
	loff_t old = in->i_size;

	i_size_write(in, size);
	(truncate_pagecache)(in, old, size);
}
static inline void setattr_copy(struct inode *in, const struct iattr *a)
{
	if (a->ia_valid & ATTR_UID)
		in->i_uid = a->ia_uid;
	if (a->ia_valid & ATTR_GID)
		in->i_gid = a->ia_gid;
	if (a->ia_valid & ATTR_ATIME)
		in->i_atime = timespec_trunc(a->ia_atime, in->i_sb->s_time_gran);
	if (a->ia_valid & ATTR_MTIME)
		in->i_mtime = timespec_trunc(a->ia_mtime, in->i_sb->s_time_gran);
	if (a->ia_valid & ATTR_CTIME)
		in->i_ctime = timespec_trunc(a->ia_ctime, in->i_sb->s_time_gran);
	if (a->ia_valid & ATTR_MODE) {
		umode_t mode = a->ia_mode;

		if (!in_group_p(in->i_gid) && !capable(CAP_FSETID))
			mode &= ~S_ISGID;
		in->i_mode = mode;
	}
}
/* (told the file, and gives what it keeps between begin and end) */
#define u26_block_write_begin(m, pos, len, flags, p, gb) \
	(*(p) = NULL, block_write_begin(file, m, pos, len, flags, p, fsdata, gb))

/* ---- mounts ---- */

/* 2.6.37: a file system gives its root; before, it fills a vfsmount */
#define U26_GET_SB
#define U26_NO_SHOW_DEVNAME                     /* 2.6.39 */
static inline struct dentry *mount_bdev(struct file_system_type *type, int flags, const char *dev, void *data,
					int (*fill)(struct super_block *, void *, int))
{
	struct vfsmount m = { .mnt_sb = NULL };
	int err = get_sb_bdev(type, flags, dev, data, fill, &m);

	return err ? ERR_PTR(err) : m.mnt_root;
}

/* ---- block devices ---- */

/* 2.6.38: held exclusively with a flag of the mode; before, by other functions */
static inline struct block_device *blkdev_get_by_path(const char *path, fmode_t mode, void *holder)
{
	return open_bdev_exclusive(path, mode & ~FMODE_EXCL, holder);
}
static inline struct block_device *blkdev_get_by_dev(dev_t dev, fmode_t mode, void *holder)
{
	struct block_device *b = open_by_devnum(dev, mode & ~FMODE_EXCL);
	int err;

	if (!IS_ERR(b) && (mode & FMODE_EXCL) && (err = bd_claim(b, holder))) {
		blkdev_put(b, mode & ~FMODE_EXCL);
		return ERR_PTR(err);
	}
	return b;
}
static inline void u26_blkdev_put(struct block_device *b, fmode_t mode)
{
	if (mode & FMODE_EXCL)
		close_bdev_exclusive(b, mode & ~FMODE_EXCL);
	else
		blkdev_put(b, mode);
}
#define blkdev_put(b, mode) u26_blkdev_put(b, mode)

/* 2.6.36: flushes and writes through the cache; before, barriers are both */
#undef REQ_FUA                                  /* (of a request there, not of a bio) */
#define REQ_WRITE (1 << BIO_RW)
#define REQ_FLUSH (1 << BIO_RW_BARRIER)
#define REQ_FUA   (1 << BIO_RW_BARRIER)
#define blk_queue_flush(q, flags) blk_queue_ordered(q, (flags) ? QUEUE_ORDERED_DRAIN : QUEUE_ORDERED_NONE, NULL)
#define u26_issue_flush(b) blkdev_issue_flush(b, NULL)

/* 2.6.34: both limits, what the hardware takes and what is sent */
#define blk_queue_max_hw_sectors(q, n) blk_queue_max_sectors(q, n)

#endif /* UDF26_COMPAT26_H */
