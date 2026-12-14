/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_compat8.h - the rest of udf26_compat26.h, for the first Linux 2.6:
 * what came between 2.6.4 (SuSE 9.1) and 2.6.18 of what the glue asks.
 * Included by udf26_compat26.h after the kernel's own headers.
 */
#ifndef UDF26_COMPAT8_H
#define UDF26_COMPAT8_H

#include <linux/string.h>
#include <linux/time.h>
#include <asm/semaphore.h>

/* types.h took these and the attribute at the same time */
#ifndef __bitwise
typedef __u16 __le16;
typedef __u32 __le32;
typedef __u64 __le64;
#endif

/* 2.6.7, 2.6.8 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 8)
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/stringify.h>
#define U26_VFS_LINK                            /* a link is followed by the VFS with its text */
#define unmap_mapping_range(m, start, len, even_cows) invalidate_mmap_range(m, start, len)
static inline unsigned int u26_jiffies_to_msecs(unsigned long j)
{
	return j / HZ * 1000 + j % HZ * 1000 / HZ;
}
#define jiffies_to_msecs(j) u26_jiffies_to_msecs(j)
static inline void u26_msleep(unsigned int ms)
{
	long left = (ms / 1000) * HZ + (ms % 1000 * HZ + 999) / 1000 + 1;

	while (left > 0) {
		set_current_state(TASK_UNINTERRUPTIBLE);
		left = schedule_timeout(left);
	}
}
#define msleep(ms) u26_msleep(ms)
#define U26_OWN_THREADS                         /* kthread_run() is there, but not for modules */
#define __ATTR(_name, _mode, _show, _store) { \
	.attr = { .name = __stringify(_name), .mode = _mode, .owner = THIS_MODULE }, .show = _show, .store = _store }
#define __ATTR_RO(_name) { \
	.attr = { .name = __stringify(_name), .mode = 0444, .owner = THIS_MODULE }, .show = _name##_show }
#endif

/* 2.6.14 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 14)
typedef int gfp_t;
static inline void *u26_kzalloc(size_t size, gfp_t gfp)
{
	void *p = kmalloc(size, gfp);

	if (p)
		memset(p, 0, size);
	return p;
}
#define kzalloc(size, gfp) u26_kzalloc(size, gfp)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 9)
static inline void *u26_kcalloc(size_t n, size_t size, gfp_t gfp)
{
	return size && n > ~(size_t)0 / size ? NULL : u26_kzalloc(n * size, gfp);
}
#define kcalloc(n, size, gfp) u26_kcalloc(n, size, gfp)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 13)
static inline char *u26_kstrdup(const char *s, gfp_t gfp)
{
	size_t n = s ? strlen(s) + 1 : 0;
	char *p = s ? kmalloc(n, gfp) : NULL;

	if (p)
		memcpy(p, s, n);
	return p;
}
#define kstrdup(s, gfp) u26_kstrdup(s, gfp)
#endif

/* 2.6.16: mutexes; before, semaphores for one */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 16)
struct mutex { struct semaphore s; };
#define DEFINE_MUTEX(m) struct mutex m = { __SEMAPHORE_INITIALIZER((m).s, 1) }
#define mutex_init(m) sema_init(&(m)->s, 1)
#define mutex_lock(m) down(&(m)->s)
#define mutex_unlock(m) up(&(m)->s)
/* a page is not asked for again: the contents leave the entry before the write */
#define U26_UNEMBED_FIRST
#define U26_NO_MIGRATEPAGE
#endif

/* 2.6.17: splice; tables of operations in read-only memory */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 17)
#define U26_NO_SPLICE
#define U26_FOPS(p) ((void *)(p))
#endif

/* 2.6.18: statfs by dentry, get_sb with a vfsmount to fill */
#define U26_OLD_GET_SB

/* (getnstimeofday is not for modules in some of them) */
static inline struct timespec u26_now(void)
{
	struct timeval v;
	struct timespec t;

	do_gettimeofday(&v);
	t.tv_sec = v.tv_sec;
	t.tv_nsec = v.tv_usec * 1000;
	return t;
}
#define getnstimeofday(t) (*(t) = u26_now())

/* 2.6.11: a file system says how fine its times are */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 11)
#define U26_NO_TIME_GRAN
static inline struct timespec u26_trunc_us(struct timespec t)
{
	t.tv_nsec -= t.tv_nsec % 1000;
	return t;
}
#define timespec_trunc(t, gran) u26_trunc_us(t)
#define current_fs_time(sb) u26_now()
#endif

#ifndef MS_SILENT
#define MS_SILENT MS_VERBOSE
#endif

/* 2.6.10: keys of the kernel's (and not in every kernel: SuSE 9.3) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 10) || !defined(CONFIG_KEYS)
#define U26_NO_KEYS
#endif

/* 2.6.15: the cache has a name of its own (a typedef of another struct before) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 15)
#define kmem_cache kmem_cache_s
#endif

/* 2.6.12: buffers of the kernel's in a request; 2.6.9: flushes */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 12)
#include <linux/blkdev.h>
#define U26_OLD_REQUEST
static inline int blk_rq_map_kern(struct request_queue *q, struct request *rq, void *buf, unsigned int len, gfp_t gfp)
{
	rq->data = buf;
	rq->data_len = len;
	return 0;
}
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 9)
#define blkdev_issue_flush(b, sector) (-EOPNOTSUPP)
#define blk_queue_flush(q, flags) do { } while (0)
#elif LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 16)
/* (ordered by its tags: the barriers come through as they are, as in later kernels) */
#define blk_queue_flush(q, flags) blk_queue_ordered(q, (flags) ? QUEUE_ORDERED_TAG : QUEUE_ORDERED_NONE)
#endif

/* 2.6.13 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 13)
#define U26_FOLLOW_LINK_INT                     /* it returned an errno */
#define U26_NO_CLASS_OWNER
#endif

/* 2.6.16: its size in blocks has a type; what it waits for, more names */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 16)
#define blkcnt_t unsigned long
#define rcu_barrier() synchronize_kernel()
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 11)
#define U26_WRITE_INODE_VOID
#endif
static inline int u26_write_and_wait(struct address_space *m)
{
	int err = filemap_fdatawrite(m), e = filemap_fdatawait(m);

	return err ? err : e;
}
#define filemap_write_and_wait(m) u26_write_and_wait(m)
#endif
#ifndef LLONG_MAX
#define LLONG_MAX ((long long)(~0ULL >> 1))
#endif

#endif /* UDF26_COMPAT8_H */
