// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dir.c - udf26 glue for Linux: directories. FIDs, names and the
 * changes to a directory's contents are the portable core's.
 *
 * readdir positions: 0 and 1 are "." and "..", then 2 + the byte offset of
 * each FID in the directory's contents.
 */
#include <linux/buffer_head.h>
#include <linux/slab.h>
#include "udf26.h"

#define NAME_MAX_UTF8 (255 * 4)

static int udf26_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 l, o;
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
	for (o = ctx->pos - 2; (l = u26_fid(d, o, dir->i_size, &f)); o += l, ctx->pos = o + 2) {
		int n;
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = u26_cs0_to_utf8(f.name, f.name_len, name, NAME_MAX_UTF8);
		if (n <= 0)
			continue;
		if (!dir_emit(ctx, name, n, udf26_ino(dir->i_sb, f.pref, f.lbn),
			      (f.chars & U26_FIDC_DIRECTORY) ? DT_DIR : DT_UNKNOWN))
			break;
	}
	kfree(name);
	kvfree(d);
	return 0;
}

#ifdef U26_READDIR
static int udf26_readdir(struct file *file, void *to, filldir_t actor)
{
	struct dir_context ctx = { .actor = actor, .to = to, .pos = file->f_pos };
	int err = udf26_iterate(file, &ctx);

	file->f_pos = ctx.pos;
	return err;
}
#endif

/* name in contents d[0, n): its FID's offset (live entries only) */
static int find_entry(const u8 *d, u32 n, const struct qstr *q, char *buf, u32 *off, struct u26_fid *out)
{
	u32 o = 0, l;
	struct u26_fid f;

	while ((l = u26_fid(d, o, n, &f)) != 0) {
		if (!(f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))) {
			int len = u26_cs0_to_utf8(f.name, f.name_len, buf, NAME_MAX_UTF8);
			if (len == (int)q->len && !memcmp(buf, q->name, len)) {
				*off = o;
				*out = f;
				return 1;
			}
		}
		o += l;
	}
	return 0;
}

static struct dentry *udf26_lookup(struct inode *dir, struct dentry *de, U26_LOOKUP_ARG)
{
	struct inode *in = NULL;
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 o;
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
	if (find_entry(d, dir->i_size, &de->d_name, name, &o, &f))
		in = udf26_iget(dir->i_sb, f.pref, f.lbn);
	kfree(name);
	kvfree(d);
	return d_splice_alias(in, de);
}

/* ---- changes (sbi->lock held) ---- */

/* a directory's contents with room for `extra` more bytes, in whole blocks */
static int load_dir(struct inode *dir, u32 extra, u8 **d, u32 *cap)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	unsigned bs = dir->i_sb->s_blocksize;
	int err;

	if (dir->i_size > (64 << 20))
		return -EFBIG;
	*cap = (u32)round_up(dir->i_size + extra, bs) + bs;
	*d = kvzalloc(*cap, GFP_NOFS);
	if (!*d)
		return -ENOMEM;
	err = u26_dir_load(&sbi->vol, &sbi->io, &UDF26_I(dir)->node, *d, *cap);
	if (err) {
		kvfree(*d);
		return udf26_errno(err);
	}
	return 0;
}

static void dir_changed(struct inode *dir)
{
	struct u26_node *n = &UDF26_I(dir)->node;

	i_size_write(dir, n->f.size);
	dir->i_blocks = (n->inicb ? 0 : u26_file_recorded(&n->f)) << (dir->i_sb->s_blocksize_bits - 9);
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
}

static int dir_add(struct inode *dir, const struct qstr *q, u8 chars, struct inode *in)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	struct udf26_inode_info *dui = UDF26_I(dir);
	struct u26_node *n = &UDF26_I(in)->node;
	u8 cs[256];
	u8 *d;
	u32 cap;
	int len, err;

	if (dui->node.readonly)
		return -EOPNOTSUPP;
	len = u26_utf8_to_cs0(q->name, q->len, cs, sizeof(cs) - 1);
	if (len < 0)
		return udf26_errno(len);
	if ((err = udf26_ext_room(dui, 4)) || (err = load_dir(dir, u26_fid_len(len), &d, &cap)))
		return err;
	udf26_node_from_vfs(dir);
	err = u26_dir_insert(&sbi->vol, &sbi->io, &sbi->rw.sp, &dui->node, d, cap, cs, (u8)len, chars, n->lbn, n->pref,
			     (u32)n->unique, sbi->scratch);
	kvfree(d);
	if (!err)
		dir_changed(dir);
	return udf26_errno(err);
}

/* remove the entry named q; *f: what it named */
static int dir_del(struct inode *dir, const struct qstr *q, struct u26_fid *f)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	struct u26_node *dn = &UDF26_I(dir)->node;
	char *name;
	u8 *d;
	u32 cap, off;
	int err;

	if (dn->readonly)
		return -EOPNOTSUPP;
	name = kmalloc(NAME_MAX_UTF8, GFP_NOFS);
	if (!name)
		return -ENOMEM;
	err = load_dir(dir, 0, &d, &cap);
	if (err) {
		kfree(name);
		return err;
	}
	if (!find_entry(d, dir->i_size, q, name, &off, f))
		err = -ENOENT;
	else {
		udf26_node_from_vfs(dir);
		err = udf26_errno(u26_dir_remove(&sbi->vol, &sbi->io, dn, d, cap, off, sbi->scratch));
	}
	kvfree(d);
	kfree(name);
	if (!err)
		dir_changed(dir);
	return err;
}

static int dir_is_empty(struct inode *in)
{
	u8 *d;
	u32 cap;
	int err = load_dir(in, 0, &d, &cap), r;

	if (err)
		return err;
	r = u26_dir_empty(d, in->i_size);
	kvfree(d);
	return r ? 0 : -ENOTEMPTY;
}

/* a new entry named q in dir */
static int add_new(struct inode *dir, struct dentry *de, struct inode *in, u8 chars)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	int err;

	mutex_lock(&sbi->lock);
	err = dir_add(dir, &de->d_name, chars, in);
	mutex_unlock(&sbi->lock);
	if (err) {
		clear_nlink(in);            /* evict gives the entry back */
		discard_new_inode(in);
		return err;
	}
	mark_inode_dirty(dir);
	mark_inode_dirty(in);
	d_instantiate_new(de, in);
	return 0;
}

static int udf26_create(U26_IDMAP_ARG struct inode *dir, struct dentry *de, u26_umode mode U26_CREATE_EXCL)
{
	struct inode *in = udf26_new_inode(dir, S_IFREG | (mode & 07777), U26_FT_FILE);

	if (IS_ERR(in))
		return PTR_ERR(in);
	return add_new(dir, de, in, 0);
}

static u26_mkdir_ret udf26_mkdir(U26_IDMAP_ARG struct inode *dir, struct dentry *de, u26_umode mode)
{
	struct inode *in = udf26_new_inode(dir, S_IFDIR | (mode & 07777), U26_FT_DIR);
	int err;

	if (IS_ERR(in))
		return U26_MKDIR_RET(PTR_ERR(in));
	err = add_new(dir, de, in, U26_FIDC_DIRECTORY);
	if (!err) {
		inc_nlink(dir);             /* the new directory's parent entry */
		mark_inode_dirty(dir);
	}
	return U26_MKDIR_RET(err);
}

static int udf26_symlink(U26_IDMAP_ARG struct inode *dir, struct dentry *de, const char *target)
{
	struct super_block *sb = dir->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct inode *in;
	struct u26_node *n;
	unsigned bs = sb->s_blocksize;
	int tl = strlen(target), len, err;
	u8 *enc;

	if (tl >= PATH_MAX)
		return -ENAMETOOLONG;
	enc = kmalloc(3 * PATH_MAX, GFP_KERNEL);   /* each name byte takes at most 3 (16-bit CS0, per component) */
	if (!enc)
		return -ENOMEM;
	len = u26_symlink_encode(target, tl, enc, 3 * PATH_MAX);
	if (len < 0) {
		kfree(enc);
		return udf26_errno(len);
	}
	in = udf26_new_inode(dir, S_IFLNK | 0777, U26_FT_SYMLINK);
	if (IS_ERR(in)) {
		kfree(enc);
		return PTR_ERR(in);
	}
	n = &UDF26_I(in)->node;
	u26_link(in) = kstrdup(target, GFP_KERNEL);
	in->i_size = tl;
	mutex_lock(&sbi->lock);
	n->f.size = len;
	if ((u32)len <= bs - (n->efe ? 216 : 176)) {
		memcpy(n->idata, enc, len);     /* embedded in the entry */
		err = u26_link(in) ? 0 : -ENOMEM;
	} else {
		/* in blocks of their own */
		u32 nb = DIV_ROUND_UP(len, bs), fb, lbn, got;
		u64 blk;
		n->inicb = 0;
		err = udf26_ext_room(UDF26_I(in), nb + 2);
		for (fb = 0; fb < nb && !err; fb++) {
			u32 part = min_t(u32, bs, len - fb * bs);
			if ((err = u26_file_alloc(&n->f, &sbi->rw.sp, bs, fb, 1, &lbn, &got)) ||
			    (err = u26_map(&sbi->vol, n->f.dpref, lbn, &blk)))
				break;
			memset(sbi->scratch, 0, bs);
			memcpy(sbi->scratch, enc + fb * bs, part);
			err = sbi->io.write(sbi->io.ctx, blk, sbi->scratch);
		}
		in->i_blocks = (blkcnt_t)nb << (sb->s_blocksize_bits - 9);
	}
	udf26_node_from_vfs(in);
	n->f.size = len;
	if (!err)
		err = u26_node_store(&sbi->vol, &sbi->io, n, sbi->scratch, 0);
	mutex_unlock(&sbi->lock);
	kfree(enc);
	if (err) {
		clear_nlink(in);
		discard_new_inode(in);
		return udf26_errno(err);
	}
	return add_new(dir, de, in, 0);
}

static int udf26_link(struct dentry *old, struct inode *dir, struct dentry *de)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	struct inode *in = d_inode(old);
	int err;

	mutex_lock(&sbi->lock);
	err = dir_add(dir, &de->d_name, 0, in);
	mutex_unlock(&sbi->lock);
	if (err)
		return err;
	inc_nlink(in);
	inode_set_ctime_current(in);
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	ihold(in);
	d_instantiate(de, in);
	return 0;
}

static int udf26_unlink(struct inode *dir, struct dentry *de)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	struct inode *in = d_inode(de);
	struct u26_fid f;
	int err;

	mutex_lock(&sbi->lock);
	err = dir_del(dir, &de->d_name, &f);
	mutex_unlock(&sbi->lock);
	if (err)
		return err;
	inode_set_ctime_to_ts(in, inode_get_ctime(dir));
	drop_nlink(in);
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	return 0;
}

static int udf26_rmdir(struct inode *dir, struct dentry *de)
{
	struct udf26_sb_info *sbi = UDF26_SB(dir->i_sb);
	struct inode *in = d_inode(de);
	struct u26_fid f;
	int err;

	mutex_lock(&sbi->lock);
	err = dir_is_empty(in);
	if (!err)
		err = dir_del(dir, &de->d_name, &f);
	mutex_unlock(&sbi->lock);
	if (err)
		return err;
	clear_nlink(in);
	drop_nlink(dir);                    /* its parent entry is gone */
	inode_set_ctime_to_ts(in, inode_get_ctime(dir));
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	return 0;
}

static int udf26_rename(U26_IDMAP_ARG struct inode *old_dir, struct dentry *old_de, struct inode *new_dir,
			struct dentry *new_de, unsigned int flags)
{
	struct udf26_sb_info *sbi = UDF26_SB(old_dir->i_sb);
	struct inode *in = d_inode(old_de), *target = d_inode(new_de);
	int isdir = S_ISDIR(in->i_mode);
	struct u26_fid f;
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	mutex_lock(&sbi->lock);
	if (target) {
		err = S_ISDIR(target->i_mode) ? dir_is_empty(target) : 0;
		if (!err)
			err = dir_del(new_dir, &new_de->d_name, &f);
		if (err)
			goto out;
	}
	err = dir_add(new_dir, &new_de->d_name, isdir ? U26_FIDC_DIRECTORY : 0, in);
	if (err)
		goto out;
	err = dir_del(old_dir, &old_de->d_name, &f);
	if (err)
		goto out;
	if (isdir && old_dir != new_dir) {
		/* its parent entry names the new parent */
		struct u26_node *nd = &UDF26_I(new_dir)->node;
		u8 *d;
		u32 cap;
		err = load_dir(in, 0, &d, &cap);
		if (!err) {
			err = udf26_errno(u26_dir_set_parent(&sbi->vol, &sbi->io, &UDF26_I(in)->node, d, cap, nd->lbn,
							      nd->pref, (u32)nd->unique, sbi->scratch));
			kvfree(d);
		}
	}
out:
	mutex_unlock(&sbi->lock);
	if (err)
		return err;
	if (target) {
		inode_set_ctime_current(target);
		if (S_ISDIR(target->i_mode)) {
			clear_nlink(target);
			drop_nlink(new_dir);
		} else {
			drop_nlink(target);
		}
		mark_inode_dirty(target);
	}
	if (isdir && old_dir != new_dir) {
		drop_nlink(old_dir);
		inc_nlink(new_dir);
	}
	inode_set_ctime_current(in);
	mark_inode_dirty(in);
	mark_inode_dirty(old_dir);
	mark_inode_dirty(new_dir);
	return 0;
}

#ifdef U26_RENAME_ALONE
static int udf26_rename_alone(struct inode *old_dir, struct dentry *old_de, struct inode *new_dir,
			      struct dentry *new_de)
{
	return udf26_rename(old_dir, old_de, new_dir, new_de, 0);
}
#endif

const struct file_operations udf26_dir_ops = {
	.llseek         = generic_file_llseek,
	.read           = generic_read_dir,
#ifdef U26_READDIR
	.readdir        = udf26_readdir,
#else
	.U26_ITERATE    = udf26_iterate,
#endif
	.fsync          = U26_FSYNC,
#ifndef U26_NO_SETLEASE
	.setlease       = generic_setlease,
#endif
};

const struct inode_operations udf26_dir_iops = {
	.lookup  = udf26_lookup,
	.create  = udf26_create,
	.mkdir   = udf26_mkdir,
	.symlink = udf26_symlink,
	.link    = udf26_link,
	.unlink  = udf26_unlink,
	.rmdir   = udf26_rmdir,
#ifdef U26_RENAME
	.U26_RENAME = udf26_rename,
#endif
#ifdef U26_RENAME_ALONE
	.rename  = udf26_rename_alone,
#endif
#ifdef U26_GETATTR
	.getattr = udf26_getattr,
#endif
	.setattr = udf26_setattr,
};
