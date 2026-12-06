// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dir.c - udf26: directories (File Identifier Descriptors, 4/14.4).
 *
 * readdir positions: 0 and 1 are "." and "..", then 2 + the byte offset
 * of each FID in the directory's contents.
 */
#include <linux/slab.h>
#include "udf26.h"

#define NAME_MAX_UTF8 (255 * 4)

/* Length of the FID at d[o] (multiple of 4), or 0 if none is there. */
static u32 fid_len(const u8 *d, loff_t o, loff_t n)
{
	if (o + 38 > n || g16(d + o, TAG_IDENT) != TID_FID)
		return 0;
	u32 l = (38 + g16(d + o, FID_IU_LEN) + d[o + FID_NAME_LEN] + 3) & ~3u;
	return o + l <= n ? l : 0;
}

/* The FID's name in UTF-8 (in `buf`), its length, or < 0. */
static int fid_name(const u8 *f, char *buf)
{
	return udf26_cs0_to_utf8(f + FID_IU + g16(f, FID_IU_LEN), f[FID_NAME_LEN], buf, NAME_MAX_UTF8);
}

static int udf26_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	char *name;
	u8 *d;
	int err;

	if (!dir_emit_dots(file, ctx))
		return 0;
	err = udf26_read_contents(dir, &d);
	if (err)
		return err;
	name = kmalloc(NAME_MAX_UTF8, GFP_KERNEL);
	if (!name) {
		kvfree(d);
		return -ENOMEM;
	}
	for (loff_t o = ctx->pos - 2, l; (l = fid_len(d, o, dir->i_size)); o += l, ctx->pos = o + 2) {
		const u8 *f = d + o;
		if (f[FID_CHARS] & (FIDC_DELETED | FIDC_PARENT))
			continue;
		int n = fid_name(f, name);
		if (n <= 0)
			continue;
		u16 pref = g16(f, FID_ICB + 8);
		u32 lbn = g32(f, FID_ICB + 4);
		unsigned long ino = ((unsigned long)pref << 32 | lbn) + 1;
		if (!dir_emit(ctx, name, n, ino, (f[FID_CHARS] & FIDC_DIRECTORY) ? DT_DIR : DT_UNKNOWN))
			break;
	}
	kfree(name);
	kvfree(d);
	return 0;
}

static struct dentry *udf26_lookup(struct inode *dir, struct dentry *de, unsigned int flags)
{
	struct inode *in = NULL;
	char *name;
	u8 *d;
	int err;

	if (de->d_name.len > NAME_MAX_UTF8)
		return ERR_PTR(-ENAMETOOLONG);
	err = udf26_read_contents(dir, &d);
	if (err)
		return ERR_PTR(err);
	name = kmalloc(NAME_MAX_UTF8, GFP_KERNEL);
	if (!name) {
		kvfree(d);
		return ERR_PTR(-ENOMEM);
	}
	for (loff_t o = 0, l; (l = fid_len(d, o, dir->i_size)); o += l) {
		const u8 *f = d + o;
		if (f[FID_CHARS] & (FIDC_DELETED | FIDC_PARENT))
			continue;
		int n = fid_name(f, name);
		if (n != de->d_name.len || memcmp(name, de->d_name.name, n))
			continue;
		in = udf26_iget(dir->i_sb, g16(f, FID_ICB + 8), g32(f, FID_ICB + 4));
		break;
	}
	kfree(name);
	kvfree(d);
	return d_splice_alias(in, de);
}

const struct file_operations udf26_dir_ops = {
	.llseek         = generic_file_llseek,
	.read           = generic_read_dir,
	.iterate_shared = udf26_iterate,
};

const struct inode_operations udf26_dir_iops = {
	.lookup = udf26_lookup,
};
