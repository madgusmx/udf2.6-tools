/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26l20.h - udf26 for Linux 2.0: what the files of this module share.
 * The module of ../linux22 in the interfaces of 2.0: there is no dentry
 * cache (a directory's operations get names, and each gives back the inodes
 * it is handed, iput), no end_io of a buffer (a request done marks its
 * buffers and unlocks them), no spinlocks (interrupts off) and no
 * uaccess.h. pkt.c and xts.c are those of ../linux22, built here with this
 * header (it stands for udf26l22.h, whose guard it defines).
 *
 * An inode lives only while it is used: its last iput gives its udf26 part
 * back (put_inode), as 2.0 has no clear_inode for a file system, and the
 * next iget reads its entry again.
 */
#ifndef UDF26L20_H
#define UDF26L20_H
#define UDF26L22_H                      /* (pkt.c and xts.c of ../linux22 include that one) */
#define U26_L20 1

#include <linux/config.h>
#include <linux/version.h>
#ifndef U26_MAIN
#define __NO_VERSION__                  /* the module's version mark: once, in super.c */
#endif
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/locks.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/malloc.h>
#include <linux/string.h>
#include <asm/semaphore.h>
#include <asm/segment.h>
#include <asm/system.h>
#include <asm/pgtable.h>
#include "../core/udf26_core.h"

/* ---- what 2.2 has and 2.0 has not ---- */

typedef unsigned long mm_segment_t;
#define VMALLOC_END (~0UL)              /* (2.0: vmalloc gives addresses from VMALLOC_START on) */
#define GFP_NOFS GFP_BUFFER
#define PF_MEMALLOC 0
#ifndef MS_NOATIME
#define MS_NOATIME 0
#endif
#ifndef MS_NODIRATIME
#define MS_NODIRATIME 0
#endif
#define MODULE_PARM(v, t)
#define EXPORT_NO_SYMBOLS

#define ERR_PTR(e) ((void *)(long)(e))
#define PTR_ERR(p) ((long)(p))
#define IS_ERR(p)  ((unsigned long)(p) > (unsigned long)-1000L)

#ifndef time_after
#define time_after(a, b) ((long)(b) - (long)(a) < 0)
#endif

/* no spinlocks: the interrupts off (one processor; an SMP 2.0 has its kernel lock as well) */
#define spin_lock_irqsave(l, f)      do { save_flags(f); cli(); } while (0)
#define spin_unlock_irqrestore(l, f) restore_flags(f)
#define spin_lock_irq(l)             cli()
#define spin_unlock_irq(l)           sti()

#ifndef __SMP__
#define lock_kernel()   do { } while (0)
#define unlock_kernel() do { } while (0)
#endif

#define sema_init(s, v) (*(s) = (v) ? MUTEX : MUTEX_LOCKED)

static inline long schedule_timeout(long ticks)
{
	current->timeout = jiffies + ticks;
	schedule();
	current->timeout = 0;
	return 0;
}

static inline int copy_to_user(void *to, const void *from, unsigned long n)
{
	memcpy_tofs(to, from, n);       /* (the VFS checked the area: verify_area) */
	return 0;
}

static inline int copy_from_user(void *to, const void *from, unsigned long n)
{
	memcpy_fromfs(to, from, n);
	return 0;
}

#define mark_inode_dirty(in) ((in)->i_dirt = 1)

/* a buffer of a request, done (2.2: bh->b_end_io) */
#ifdef U26_TRACE                        /* (debugging: each step on the console, before a panic) */
#define U26_TR(fmt, args...) printk(KERN_EMERG "udf26: " fmt "\n", ## args)
#else
#define U26_TR(fmt, args...) do { } while (0)
#endif
#define U26_BH_DONE(bh, ok) do { mark_buffer_uptodate((bh), (ok)); unlock_buffer(bh); } while (0)

#ifndef min_t
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#endif
#define NAME_UTF8 (255 * 4)
#define U26_PAGE_POS(pg) ((pg)->offset)

struct pkt;

struct sbinfo {
	struct u26_vol vol;
	kdev_t  dev;                    /* what is read and written: the mounted device, or a packet device on it */
	struct pkt *pkt;
	u32     pvd_loc;
	u32     root_lbn;
	u16     root_pref;
	u64     free_blocks, total_blocks;
	char    volume_id[64];
	uid_t   uid;                    /* for files without an owner */
	gid_t   gid;
	struct semaphore lock;          /* every change of the volume, every look at extents: vol_lock() */
	struct task_struct *owner;      /* who has it */
	struct u26_io io;
	struct u26_rw rw;
	int     writable;               /* rw is set up: bitmaps loaded, volume marked open */
	u8      *scratch;               /* one block for the core, under lock */
	u16     fe_pref, data_pref;     /* where entries and directories go; where file data goes */
	/* iget() gives read_inode() the inode number alone: node_iget() leaves
	 * the entry's address here, under iget_lock, for it */
	struct semaphore iget_lock;
	int     iget_set;
	u16     iget_pref;
	u32     iget_lbn;
};

struct ninfo {
	struct u26_node node;
	char   *link;                   /* a symbolic link's target */
	int     bad;                    /* its entry could not be read */
};

#define SBI(sb) ((struct sbinfo *)(sb)->u.generic_sbp)
#define NI(in)  ((struct ninfo *)(in)->u.generic_ip)

static inline int is_bad_inode(struct inode *in)
{
	return !NI(in) || NI(in)->bad;
}

static inline void vol_lock(struct sbinfo *s)
{
	down(&s->lock);
	s->owner = current;
}

static inline void vol_unlock(struct sbinfo *s)
{
	s->owner = NULL;
	up(&s->lock);
}

extern struct file_operations *get_blkfops(unsigned int major);

/* super.c */
void *big_alloc(u32 bytes, int gfp);            /* zeroed */
void big_free(void *p);
int dev_ioctl(kdev_t dev, unsigned cmd, unsigned long arg);
u64 device_size(kdev_t dev);
struct buffer_head *vol_bread(struct super_block *sb, u64 block);
int vol_map(struct super_block *sb, u16 pref, u32 lbn, u64 *block);
int vol_flush(struct super_block *sb);

/* inode.c */
struct inode *node_iget(struct super_block *sb, u16 pref, u32 lbn);
struct inode *node_new(struct inode *dir, int mode, u8 ftype);
void node_read(struct inode *in);
void node_write(struct inode *in);
void node_put(struct inode *in);
void node_from_vfs(struct inode *in);
int node_room(struct ninfo *ni, u32 more);
int node_contents(struct inode *in, u8 **out);
int node_fsync(struct inode *in, struct file *file);
int node_setattr(struct inode *in, struct iattr *attr);
unsigned long node_ino(struct super_block *sb, u16 pref, u32 lbn);

/* dir.c */
extern struct file_operations udf26_dir_ops;
extern struct inode_operations udf26_dir_iops;

/* xts.c */
struct xts {
	int rounds;
	u32 ek[60], dk[60], tk[60];
};
void xts_key(struct xts *x, const u8 *key, u32 keylen);
void xts_unit(const struct xts *x, int encrypt, u64 sector, u8 *p, unsigned n);

struct keyblob {
	char magic[8];                  /* "UDF26KEY" */
	u32 version, key_size, sector_size, reserved;
	u64 data_offset, data_size, iv_tweak;
	u8 key[64];
};

/* pkt.c */
int pkt_init(void);
void pkt_exit(void);
int pkt_optical(kdev_t dev);
struct pkt *pkt_attach(struct super_block *sb, int write, const struct keyblob *key, kdev_t *dev);
int pkt_writable(struct pkt *p);
int pkt_write(struct pkt *p);
u32 pkt_blocks(struct pkt *p);
void pkt_know(struct pkt *p, u32 block);
int pkt_flush(struct pkt *p);
int pkt_detach(struct pkt *p);
#endif
