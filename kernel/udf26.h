/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26.h - udf26 glue for Linux 6.x: in-RAM super block and inode data.
 * The on-disk format is handled by the portable core (core/udf26_core.h).
 */
#ifndef UDF26_H
#define UDF26_H

#include <linux/fs.h>
#include <linux/types.h>
#include "udf26_core.h"

#define UDF26_MAGIC         0x15013346u     /* s_magic: the in-tree udf's value (same format) */

struct udf26_sb_info {
	struct u26_vol vol;
	u32     root_lbn;
	u16     root_pref;
	u64     free_blocks, total_blocks;
	kuid_t  uid;                /* for files without an owner */
	kgid_t  gid;
	char    volume_id[64];
};

struct udf26_inode_info {
	u32  lbn;                   /* the file entry */
	u16  pref;
	u8   ftype;
	u8   adtype;
	u8  *idata;                 /* embedded contents (i_size bytes) */
	struct u26_ext *ext;
	u32  next, cap;
	struct inode vfs_inode;
};

static inline struct udf26_sb_info *UDF26_SB(struct super_block *sb) { return sb->s_fs_info; }
static inline struct udf26_inode_info *UDF26_I(struct inode *in)
{
	return container_of(in, struct udf26_inode_info, vfs_inode);
}
static inline unsigned long udf26_ino(u16 pref, u32 lbn)
{
	return ((unsigned long)pref << 32 | lbn) + 1;   /* 0 is not a valid inode number */
}

/* super.c */
int  udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block);

/* inode.c */
struct inode *udf26_iget(struct super_block *sb, u16 pref, u32 lbn);
int  udf26_read_contents(struct inode *in, u8 **out);
extern const struct address_space_operations udf26_aops;
extern const struct file_operations udf26_file_ops;
extern const struct inode_operations udf26_symlink_iops;

/* dir.c */
extern const struct file_operations udf26_dir_ops;
extern const struct inode_operations udf26_dir_iops;

#endif /* UDF26_H */
