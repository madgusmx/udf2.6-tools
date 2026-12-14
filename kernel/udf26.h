/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26.h - udf26 glue for Linux: in-RAM super block and inode data.
 * The on-disk format is handled by the portable core (core/udf26_core.h).
 */
#ifndef UDF26_H
#define UDF26_H

#include <linux/fs.h>
#include <linux/types.h>
#include "udf26_core.h"
#include "udf26_compat.h"
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 16)
#include <linux/mutex.h>
#endif

#define UDF26_MAGIC         0x15013346u     /* s_magic: the in-tree udf's value (same format) */

struct udf26_sb_info {
	struct u26_vol vol;
	u32     root_lbn;
	u16     root_pref;
	u64     free_blocks, total_blocks;
	kuid_t  uid;                /* for files without an owner */
	kgid_t  gid;
	char    volume_id[64];
	char   *source;             /* on a packet device: the drive it was mounted from */
	/* writing (K2) */
	struct mutex lock;          /* every change and every extent lookup */
	struct u26_io io;
	struct u26_rw rw;
	int     writable;           /* rw set up: bitmaps loaded, volume marked open */
	u8     *scratch;            /* one block for the core, under lock */
	u16     fe_pref;            /* where new entries and directories go (metadata map or physical) */
	u16     data_pref;          /* where file data goes (physical) */
};

struct udf26_inode_info {
#ifdef U26_NO_I_LINK
	char   *link;               /* a symbolic link's target */
#endif
	struct u26_node node;       /* lbn, pref, type, extents (node.f), embedded data (node.idata) */
	struct inode vfs_inode;
};

static inline struct udf26_sb_info *UDF26_SB(struct super_block *sb) { return sb->s_fs_info; }
static inline struct udf26_inode_info *UDF26_I(struct inode *in)
{
	return container_of(in, struct udf26_inode_info, vfs_inode);
}

/* the target of a symbolic link: the VFS has a place for it from 4.2 on */
#ifdef U26_NO_I_LINK
#define u26_link(in) (UDF26_I(in)->link)
#else
#define u26_link(in) ((in)->i_link)
#endif

/* super.c */
int  udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block);
unsigned long udf26_ino(struct super_block *sb, u16 pref, u32 lbn);
int  udf26_errno(int core_err);

/* inode.c */
struct inode *udf26_iget(struct super_block *sb, u16 pref, u32 lbn);
struct inode *udf26_new_inode(struct inode *dir, umode_t mode, u8 ftype);
void udf26_set_ops(struct inode *in);
int  udf26_read_contents(struct inode *in, u8 **out);
int  udf26_ext_room(struct udf26_inode_info *ui, u32 more);
void udf26_node_from_vfs(struct inode *in);
int  udf26_write_inode(struct inode *in, struct writeback_control *wbc);
void udf26_evict_inode(struct inode *in);
int  udf26_fsync(struct file *file, loff_t start, loff_t end, int datasync);
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
#define U26_GETATTR
int  udf26_getattr(struct vfsmount *mnt, struct dentry *de, struct kstat *st);
#endif
#ifdef U26_FSYNC_DENTRY
int  udf26_fsync_old(struct file *file, struct dentry *de, int datasync);
#define U26_FSYNC udf26_fsync_old
#else
#define U26_FSYNC udf26_fsync
#endif
int  udf26_setattr(U26_IDMAP_ARG struct dentry *de, struct iattr *attr);
extern const struct address_space_operations udf26_aops;
extern const struct file_operations udf26_file_ops;
extern const struct inode_operations udf26_file_iops;
extern const struct inode_operations udf26_symlink_iops;

/* dir.c */
extern const struct file_operations udf26_dir_ops;
extern const struct inode_operations udf26_dir_iops;

#endif /* UDF26_H */
