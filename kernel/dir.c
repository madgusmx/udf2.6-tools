// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dir.c - udf26 glue for Linux 6.x: directories. FIDs and names are parsed
 * by the portable core.
 *
 * readdir positions: 0 and 1 are "." and "..", then 2 + the byte offset of
 * each FID in the directory's contents.
 */
#include <linux/slab.h>
#include "udf26.h"

#define NAME_MAX_UTF8 (255 * 4)

static int udf26_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 l;
	int err;

	if (!dir_emit_dots(file, ctx))
		return 0;
	if (ctx->pos - 2 >= dir->i_size)
		return 0;
	err = udf26_read_contents(dir, &d);
	if (err)
		return err;
	name = kmalloc(NAME_MAX_UTF8, GFP_KERNEL);
	if (!name) {
		kvfree(d);
		return -ENOMEM;
	}
	for (u32 o = ctx->pos - 2; (l = u26_fid(d, o, dir->i_size, &f)); o += l, ctx->pos = o + 2) {
		int n;
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = u26_cs0_to_utf8(f.name, f.name_len, name, NAME_MAX_UTF8);
		if (n <= 0)
			continue;
		if (!dir_emit(ctx, name, n, udf26_ino(f.pref, f.lbn),
			      (f.chars & U26_FIDC_DIRECTORY) ? DT_DIR : DT_UNKNOWN))
			break;
	}
	kfree(name);
	kvfree(d);
	return 0;
}

static struct dentry *udf26_lookup(struct inode *dir, struct dentry *de, unsigned int flags)
{
	struct inode *in = NULL;
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 l;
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
	for (u32 o = 0; (l = u26_fid(d, o, dir->i_size, &f)); o += l) {
		int n;
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = u26_cs0_to_utf8(f.name, f.name_len, name, NAME_MAX_UTF8);
		if (n != de->d_name.len || memcmp(name, de->d_name.name, n))
			continue;
		in = udf26_iget(dir->i_sb, f.pref, f.lbn);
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
