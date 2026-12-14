/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_compat26.h - the rest of udf26_compat.h, for Linux 2.6: what is not
 * in 2.6.18 (Debian 4) to 2.6.36 of what the glue asks. Included by udf26_compat.h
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
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 18)
#include "udf26_compat8.h"
#endif

/*
 * Before 2.6.26 (Debian 4 and openSUSE 10.2: 2.6.18; openSUSE 10.3: 2.6.22)
 */
#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif
#ifndef ACCESS_ONCE
#define ACCESS_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#endif
#ifndef pr_err
#define pr_err(fmt, ...) printk(KERN_ERR fmt, ## __VA_ARGS__)
#define pr_warning(fmt, ...) printk(KERN_WARNING fmt, ## __VA_ARGS__)
#define pr_notice(fmt, ...) printk(KERN_NOTICE fmt, ## __VA_ARGS__)
#endif
#ifndef __printf
#define __printf(a, b) __attribute__((format(printf, a, b)))
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 19)
typedef _Bool bool;
enum { false = 0, true = 1 };
static inline void inc_nlink(struct inode *in) { in->i_nlink++; }
static inline void drop_nlink(struct inode *in) { in->i_nlink--; }
static inline void clear_nlink(struct inode *in) { in->i_nlink = 0; }
#define U26_OPS(p) ((void *)(p))                /* an inode's are not const */
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 20)
struct delayed_work { struct work_struct work; };       /* (all have a timer) */
#define DECLARE_DELAYED_WORK(n, f) \
	struct delayed_work n = { .work = __WORK_INITIALIZER((n).work, (void (*)(void *))(f), NULL) }
static inline int u26_schedule_delayed(struct delayed_work *w, unsigned long t) { return schedule_delayed_work(&w->work, t); }
static inline int u26_cancel_delayed(struct delayed_work *w) { return cancel_delayed_work(&w->work); }
#define schedule_delayed_work(w, t) u26_schedule_delayed(w, t)
#define cancel_delayed_work(w) u26_cancel_delayed(w)
#define delayed_work_pending(w) test_bit(0, &(w)->work.pending)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 23)
/* (it may put itself back while it is waited for) */
static inline int cancel_delayed_work_sync(struct delayed_work *w)
{
	int was = 0;

	do {
		was |= cancel_delayed_work(w);
		flush_scheduled_work();
	} while (delayed_work_pending(w));
	return was;
}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 24)
#define U26_PREPARE_WRITE                       /* a page is given, locked, not asked for */
#define U26_SENDFILE
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 23)
#define U26_NO_SETLEASE
#define kmem_cache_create(name, size, align, flags, ctor) kmem_cache_create(name, size, align, flags, ctor, NULL)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 25)
#define U26_ND_DENTRY(nd) ((nd).dentry)
#define U26_ND_PUT(nd) path_release(&(nd))
static inline void iget_failed(struct inode *in)
{
	make_bad_inode(in);
	remove_inode_hash(in);                  /* looked for again, not found bad */
	unlock_new_inode(in);
	iput(in);
}
#ifndef ERR_CAST
#define ERR_CAST(p) ((void *)(p))
#endif
static inline int is_vmalloc_addr(const void *p)
{
	return (unsigned long)p >= VMALLOC_START && (unsigned long)p < VMALLOC_END;
}
static inline int strict_strtol(const char *s, unsigned int base, long *n)
{
	char *end;

	*n = simple_strtol(s, &end, base);
	if (end != s && *end == '\n')
		end++;
	return end == s || *end ? -EINVAL : 0;
}
#else
#define U26_ND_DENTRY(nd) ((nd).path.dentry)
#define U26_ND_PUT(nd) path_put(&(nd).path)
#endif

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

/*
 * Before 2.6.32 (Debian 5: 2.6.26; SuSE 11: 2.6.27)
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 28)
typedef unsigned int fmode_t;
#define FMODE_NDELAY 0x40                       /* (taken out again where the kernel is told) */
#define FMODE_EXCL   0x80
#define current_fsuid() (current->fsuid)
#define current_fsgid() (current->fsgid)
#define U26_OLD_BDEV_OPEN                       /* blkdev_put and the others without a mode */
#define U26_NO_S_MODE
#define disk_to_dev(d) (&(d)->dev)
#define disk_devt(d) MKDEV((d)->major, (d)->first_minor)
/* a new inode, not seen by anybody yet: nobody else can have its number */
static inline int insert_inode_locked(struct inode *in)
{
#ifdef I_SYNC
	in->i_state |= I_LOCK | I_NEW;
#else
	/* One bit for "new" and "being written" there, and an inode marked
	 * dirty under it is never put in the list of those to write. */
#define U26_NEW_UNLOCKED
#endif
	insert_inode_hash(in);
	return 0;
}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 27)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 24)  /* a slab constructor is told the slab */
#define U26_CTOR_CACHE struct kmem_cache *cache, void *p
#else
#define U26_CTOR_CACHE void *p, struct kmem_cache *cache, unsigned long flags
#endif
#define U26_NO_PARTIALLY_UPTODATE
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 29)
/* nothing freezes a device made here: there it was a lock held while frozen */
#define u26_freeze_lock(b) do { } while (0)
#define u26_freeze_unlock(b) do { } while (0)
#define u26_frozen(b) 0
/* a list of bios (drivers/md had one of its own) */
struct bio_list { struct bio *head, *tail; };
#define BIO_EMPTY_LIST { NULL, NULL }
static inline void bio_list_init(struct bio_list *l) { l->head = l->tail = NULL; }
static inline int bio_list_empty(const struct bio_list *l) { return l->head == NULL; }
static inline void bio_list_add(struct bio_list *l, struct bio *b)
{
	b->bi_next = NULL;
	if (l->tail)
		l->tail->bi_next = b;
	else
		l->head = b;
	l->tail = b;
}
static inline void bio_list_merge(struct bio_list *l, struct bio_list *m)
{
	if (!m->head)
		return;
	if (l->tail)
		l->tail->bi_next = m->head;
	else
		l->head = m->head;
	l->tail = m->tail;
}
static inline struct bio *bio_list_peek(struct bio_list *l) { return l->head; }
static inline struct bio *bio_list_pop(struct bio_list *l)
{
	struct bio *b = l->head;

	if (b) {
		l->head = b->bi_next;
		if (!l->head)
			l->tail = NULL;
		b->bi_next = NULL;
	}
	return b;
}
#endif
#ifndef BIO_POOL_SIZE
#define BIO_POOL_SIZE 2
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 31)
static inline void deactivate_locked_super(struct super_block *s)
{
	up_write(&s->s_umount);
	deactivate_super(s);
}
static inline int sync_filesystem(struct super_block *sb) { return 0; }                 /* (the remount did it before it called us) */
#define bdev_logical_block_size(b) bdev_hardsect_size(b)
#define blk_queue_logical_block_size(q, n) blk_queue_hardsect_size(q, n)
#define blk_queue_physical_block_size(q, n) do { } while (0)
#define blk_queue_io_min(q, n) do { } while (0)
#define blk_queue_io_opt(q, n) do { } while (0)
#ifdef U26_OLD_REQUEST
#define queue_max_hw_sectors(q) ((q)->max_sectors)
#else
#define queue_max_hw_sectors(q) ((q)->max_hw_sectors)
#endif
struct queue_limits { unsigned int logical_block_size, physical_block_size, io_min, io_opt, max_hw_sectors; };
/* 2.6.30 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 25)
#define dev_set_uevent_suppress(dev, v) ((dev)->uevent_suppress = (v))
#else
#define dev_set_uevent_suppress(dev, v) do { } while (0)        /* (a disk was no device yet) */
#endif
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 32)
#define U26_NO_S_BDI
#define U26_NO_ERROR_REMOVE_PAGE
static inline void u26_truncate_pagecache(struct inode *in, loff_t old, loff_t size)
{
	unmap_mapping_range(in->i_mapping, size + PAGE_SIZE - 1, 0, 1);
	truncate_inode_pages(in->i_mapping, size);
	unmap_mapping_range(in->i_mapping, size + PAGE_SIZE - 1, 0, 1);
}
#define truncate_pagecache(in, size) u26_truncate_pagecache(in, (loff_t)-1, size)
#endif

/* ---- inodes ---- */

#define U26_NO_I_RCU                            /* 2.6.38: no walk without references */
#define U26_DELETE_INODE                        /* 2.6.36: evict_inode */
#define U26_WRITE_INODE_WAIT                    /* 2.6.34: write_inode with a writeback_control */
#define U26_FSYNC_DENTRY                        /* 2.6.35: fsync without it (3.1: with a range) */

static inline void set_nlink(struct inode *in, unsigned int n) { in->i_nlink = n; }
static inline void ihold(struct inode *in) { atomic_inc(&in->i_count); }
#ifdef U26_WRITE_INODE_VOID
static inline int sync_inode_metadata(struct inode *in, int wait) { write_inode_now(in, wait); return 0; }
#else
static inline int sync_inode_metadata(struct inode *in, int wait) { return write_inode_now(in, wait); }
#endif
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
	i_size_write(in, size);
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 32)
	truncate_pagecache(in, size);
#else
	truncate_pagecache(in, (loff_t)-1, size);
#endif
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
#ifdef U26_OLD_GET_SB
	struct super_block *sb = get_sb_bdev(type, flags, dev, data, fill);

	return IS_ERR(sb) ? ERR_PTR(PTR_ERR(sb)) : dget(sb->s_root);
#else
	struct vfsmount m = { .mnt_sb = NULL };
	int err = get_sb_bdev(type, flags, dev, data, fill, &m);

	return err ? ERR_PTR(err) : m.mnt_root;
#endif
}

/* ---- block devices ---- */

/* 2.6.38: held exclusively with a flag of the mode; before, by other functions */
#ifdef U26_OLD_BDEV_OPEN
static inline int u26_lookup_bdev(const char *path, dev_t *dev);
/* (by number: open_by_devnum and open_bdev_excl do not pass on O_NONBLOCK, and
 * without it the cdrom layer opens no DVD-RW for writing) */
static inline struct block_device *blkdev_get_by_dev(dev_t dev, fmode_t mode, void *holder)
{
	struct block_device *b = bdget(dev);
	int err = b ? blkdev_get(b, mode & (FMODE_READ | FMODE_WRITE), mode & FMODE_NDELAY ? O_NONBLOCK : 0) : -ENOMEM;

	if (err)                                /* (it gave the reference back) */
		return ERR_PTR(err);
	if ((mode & FMODE_EXCL) && (err = bd_claim(b, holder))) {
		blkdev_put(b);
		return ERR_PTR(err);
	}
	return b;
}
static inline struct block_device *blkdev_get_by_path(const char *path, fmode_t mode, void *holder)
{
	dev_t dev = 0;
	int err = u26_lookup_bdev(path, &dev);

	return err ? ERR_PTR(err) : blkdev_get_by_dev(dev, mode, holder);
}
static inline void u26_blkdev_put(struct block_device *b, fmode_t mode)
{
	if (mode & FMODE_EXCL)
		bd_release(b);
	blkdev_put(b);
}
#else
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
#endif
#define blkdev_put(b, mode) u26_blkdev_put(b, mode)

/* 2.6.36: flushes and writes through the cache; before, barriers are both */
#undef REQ_FUA                                  /* (of a request there, not of a bio) */
#define REQ_WRITE (1 << BIO_RW)
#define REQ_FLUSH (1 << BIO_RW_BARRIER)
#define REQ_FUA   (1 << BIO_RW_BARRIER)
#ifndef blk_queue_flush
#define blk_queue_flush(q, flags) blk_queue_ordered(q, (flags) ? QUEUE_ORDERED_DRAIN : QUEUE_ORDERED_NONE, NULL)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 24)
int udf26_issue_flush(struct block_device *b);  /* (asked of a function of the queue, not with an empty bio) */
#define u26_issue_flush(b) udf26_issue_flush(b)
#else
#define u26_issue_flush(b) blkdev_issue_flush(b, NULL)
#endif

/* 2.6.34: both limits, what the hardware takes and what is sent */
#define blk_queue_max_hw_sectors(q, n) blk_queue_max_sectors(q, n)

#endif /* UDF26_COMPAT26_H */
