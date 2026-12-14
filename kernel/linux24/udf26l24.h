/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26l24.h - the udf26 module for Linux 2.4: what its files share.
 *
 * Linux 2.6 and later have their own module one directory up. This one is
 * small and separate because nearly everything around it is different there
 * (buffer heads, no block devices in /sys, times in seconds, drives that the
 * block layer never writes); the format on the disc is the same code, the
 * portable core in ../core. For compilers as old as gcc 2.95.
 */
#ifndef UDF26L24_H
#define UDF26L24_H

#include <linux/config.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/locks.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/semaphore.h>
#include <asm/uaccess.h>
#include "../core/udf26_core.h"

#ifndef GFP_NOFS
#define GFP_NOFS GFP_BUFFER
#endif
#ifndef min_t
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#endif
#define NAME_UTF8 (255 * 4)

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
};

struct ninfo {
	struct u26_node node;
	char   *link;                   /* a symbolic link's target */
};

#define SBI(sb) ((struct sbinfo *)(sb)->u.generic_sbp)
#define NI(in)  ((struct ninfo *)(in)->u.generic_ip)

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

/* super.c */
void *big_alloc(u32 bytes, int gfp);            /* zeroed */
void big_free(void *p);
u64 device_size(struct block_device *b);
struct buffer_head *vol_bread(struct super_block *sb, u64 block);
int vol_map(struct super_block *sb, u16 pref, u32 lbn, u64 *block);
int vol_flush(struct super_block *sb);          /* everything to the medium */

/* inode.c */
extern struct address_space_operations udf26_aops;
struct inode *node_iget(struct super_block *sb, u16 pref, u32 lbn);
struct inode *node_new(struct inode *dir, int mode, u8 ftype);
void node_read(struct inode *in, void *which);
void node_write(struct inode *in, int wait);
void node_delete(struct inode *in);
void node_clear(struct inode *in);
void node_from_vfs(struct inode *in);
int node_room(struct ninfo *ni, u32 more);
int node_contents(struct inode *in, u8 **out);
int node_fsync(struct file *file, struct dentry *de, int datasync);
int node_setattr(struct dentry *de, struct iattr *attr);

/* dir.c */
extern struct file_operations udf26_dir_ops;
extern struct inode_operations udf26_dir_iops;

/* xts.c */
struct xts {
	int rounds;
	u32 ek[60], dk[60], tk[60];
};
void xts_key(struct xts *x, const u8 *key, u32 keylen);        /* 32 or 64 bytes */
void xts_unit(const struct xts *x, int encrypt, u64 sector, u8 *p, unsigned n);

/* An encrypted medium, as udf26-unlock tells of it (all of it little endian) */
struct keyblob {
	char magic[8];                  /* "UDF26KEY" */
	u32 version, key_size, sector_size, reserved;
	u64 data_offset, data_size, iv_tweak;   /* bytes, bytes (0: to the end), 512-byte sectors */
	u8 key[64];
};

/* pkt.c: optical discs, written and read by commands */
int pkt_init(void);
void pkt_exit(void);
int pkt_optical(struct block_device *b);
/* NULL: not for this disc. With key, for any device: it shows what is inside the encryption */
struct pkt *pkt_attach(struct super_block *sb, int write, const struct keyblob *key, kdev_t *dev);
int pkt_writable(struct pkt *p);
int pkt_write(struct pkt *p);                   /* mounted read-only until now */
u32 pkt_blocks(struct pkt *p);
void pkt_know(struct pkt *p, u32 block);
int pkt_flush(struct pkt *p);
int pkt_detach(struct pkt *p);
#endif
