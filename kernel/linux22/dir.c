/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dir.c - udf26 for Linux 2.2: directories. Their entries, names and changes
 * are the portable core's.
 *
 * readdir positions: 0 and 1 are "." and "..", then 2 + the byte offset of
 * each entry in the directory's contents.
 */
#include "udf26l22.h"

static int udf26_readdir(struct file *file, void *to, filldir_t put)
{
	struct dentry *de = file->f_dentry;
	struct inode *dir = de->d_inode;
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 l, o;
	int err;

	if (file->f_pos == 0) {
		if (put(to, ".", 1, 0, dir->i_ino) < 0)
			return 0;
		file->f_pos = 1;
	}
	if (file->f_pos == 1) {
		if (put(to, "..", 2, 1, de->d_parent->d_inode->i_ino) < 0)
			return 0;
		file->f_pos = 2;
	}
	if (file->f_pos - 2 >= dir->i_size)
		return 0;
	if ((err = node_contents(dir, &d)))
		return err;
	if (!(name = kmalloc(NAME_UTF8, GFP_KERNEL))) {
		big_free(d);
		return -ENOMEM;
	}
	for (o = (u32)file->f_pos - 2; (l = u26_fid(d, o, (u32)dir->i_size, &f)); o += l, file->f_pos = o + 2) {
		int n;
		u64 b;

		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = u26_cs0_to_utf8(f.name, f.name_len, name, NAME_UTF8);
		if (n <= 0)
			continue;
		if (vol_map(dir->i_sb, f.pref, f.lbn, &b))
			b = f.lbn;
		if (put(to, name, n, o + 2, (ino_t)b + 1) < 0)
			break;
	}
	kfree(name);
	big_free(d);
	return 0;
}

/* name in contents d[0, n): its entry's offset (live entries only) */
static int find_entry(const u8 *d, u32 n, const struct qstr *q, char *buf, u32 *off, struct u26_fid *out)
{
	u32 o, l;
	struct u26_fid f;

	for (o = 0; (l = u26_fid(d, o, n, &f)); o += l) {
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT) ||
		    u26_cs0_to_utf8(f.name, f.name_len, buf, NAME_UTF8) != (int)q->len || memcmp(buf, q->name, q->len))
			continue;
		*off = o;
		*out = f;
		return 1;
	}
	return 0;
}

static struct dentry *udf26_lookup(struct inode *dir, struct dentry *de)
{
	struct inode *in = NULL;
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 o;
	int err;

	if (de->d_name.len > NAME_UTF8)
		return ERR_PTR(-ENAMETOOLONG);
	if ((err = node_contents(dir, &d)))
		return ERR_PTR(err);
	if (!(name = kmalloc(NAME_UTF8, GFP_KERNEL))) {
		big_free(d);
		return ERR_PTR(-ENOMEM);
	}
	if (find_entry(d, (u32)dir->i_size, &de->d_name, name, &o, &f))
		in = node_iget(dir->i_sb, f.pref, f.lbn);
	kfree(name);
	big_free(d);
	if (IS_ERR(in))
		return ERR_PTR(PTR_ERR(in));
	d_add(de, in);
	return NULL;
}

/* ---- changes (the volume locked) ---- */

/* a directory's contents with room for `extra` more bytes, in whole blocks */
static int load_dir(struct inode *dir, u32 extra, u8 **d, u32 *cap)
{
	struct sbinfo *s = SBI(dir->i_sb);
	u32 bs = dir->i_sb->s_blocksize;
	int err;

	if (dir->i_size > (64 << 20))
		return -EFBIG;
	*cap = (((u32)dir->i_size + extra + bs - 1) & ~(bs - 1)) + bs;
	if (!(*d = big_alloc(*cap, GFP_NOFS)))
		return -ENOMEM;
	err = u26_dir_load(&s->vol, &s->io, &NI(dir)->node, *d, *cap);
	if (err)
		big_free(*d);
	return err;
}

static void dir_changed(struct inode *dir)
{
	struct u26_node *n = &NI(dir)->node;

	dir->i_size = n->f.size;
	dir->i_blocks = n->inicb ? 0 : (unsigned long)u26_file_recorded(&n->f) << (dir->i_sb->s_blocksize_bits - 9);
	dir->i_mtime = dir->i_ctime = CURRENT_TIME;
	dir->i_sb->s_dirt = 1;
}

static int dir_add(struct inode *dir, const struct qstr *q, u8 chars, struct inode *in)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct ninfo *di = NI(dir);
	struct u26_node *n = &NI(in)->node;
	u8 cs[256];
	u8 *d;
	u32 cap;
	int len, err;

	if (di->node.readonly)
		return -EOPNOTSUPP;
	len = u26_utf8_to_cs0(q->name, q->len, cs, sizeof(cs) - 1);
	if (len < 0)
		return len;
	if ((err = node_room(di, 4)) || (err = load_dir(dir, u26_fid_len(len), &d, &cap)))
		return err;
	node_from_vfs(dir);
	err = u26_dir_insert(&s->vol, &s->io, &s->rw.sp, &di->node, d, cap, cs, (u8)len, chars, n->lbn, n->pref,
			     (u32)n->unique, s->scratch);
	big_free(d);
	if (!err)
		dir_changed(dir);
	return err;
}

/* remove the entry named q */
static int dir_del(struct inode *dir, const struct qstr *q)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct u26_node *dn = &NI(dir)->node;
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 cap, off;
	int err;

	if (dn->readonly)
		return -EOPNOTSUPP;
	if (!(name = kmalloc(NAME_UTF8, GFP_NOFS)))
		return -ENOMEM;
	err = load_dir(dir, 0, &d, &cap);
	if (!err) {
		if (find_entry(d, (u32)dir->i_size, q, name, &off, &f)) {
			node_from_vfs(dir);
			err = u26_dir_remove(&s->vol, &s->io, dn, d, cap, off, s->scratch);
		} else {
			err = -ENOENT;
		}
		big_free(d);
	}
	kfree(name);
	if (!err)
		dir_changed(dir);
	return err;
}

static int dir_is_empty(struct inode *in)
{
	u8 *d;
	u32 cap;
	int err = load_dir(in, 0, &d, &cap), empty;

	if (err)
		return err;
	empty = u26_dir_empty(d, (u32)in->i_size);
	big_free(d);
	return empty ? 0 : -ENOTEMPTY;
}

/* the new inode in, as de in dir */
static int add_new(struct inode *dir, struct dentry *de, struct inode *in, u8 chars)
{
	struct sbinfo *s = SBI(dir->i_sb);
	int err;

	if (IS_ERR(in))
		return PTR_ERR(in);
	vol_lock(s);
	err = dir_add(dir, &de->d_name, chars, in);
	vol_unlock(s);
	if (err) {
		in->i_nlink = 0;                /* node_delete gives the entry back */
		iput(in);
		return err;
	}
	if (chars & U26_FIDC_DIRECTORY)
		dir->i_nlink++;                 /* the new directory's parent entry */
	mark_inode_dirty(dir);
	mark_inode_dirty(in);
	d_instantiate(de, in);
	return 0;
}

static int udf26_create(struct inode *dir, struct dentry *de, int mode)
{
	return add_new(dir, de, node_new(dir, S_IFREG | (mode & 07777), U26_FT_FILE), 0);
}

static int udf26_mkdir(struct inode *dir, struct dentry *de, int mode)
{
	return add_new(dir, de, node_new(dir, S_IFDIR | (mode & 07777), U26_FT_DIR), U26_FIDC_DIRECTORY);
}

static int udf26_symlink(struct inode *dir, struct dentry *de, const char *target)
{
	struct super_block *sb = dir->i_sb;
	struct sbinfo *s = SBI(sb);
	u32 bs = sb->s_blocksize, nb, fb, lbn, got;
	int tl = strlen(target), len, err;
	struct u26_node *n;
	struct inode *in;
	u64 blk;
	u8 *enc;

	if (tl >= PATH_MAX)
		return -ENAMETOOLONG;
	enc = kmalloc(3 * PATH_MAX, GFP_KERNEL);        /* each name byte takes at most 3 */
	if (!enc)
		return -ENOMEM;
	len = u26_symlink_encode(target, tl, enc, 3 * PATH_MAX);
	in = len < 0 ? ERR_PTR(len) : node_new(dir, S_IFLNK | 0777, U26_FT_SYMLINK);
	if (IS_ERR(in)) {
		kfree(enc);
		return PTR_ERR(in);
	}
	n = &NI(in)->node;
	err = -ENOMEM;
	if ((NI(in)->link = kmalloc(tl + 1, GFP_KERNEL))) {
		memcpy(NI(in)->link, target, tl + 1);
		err = 0;
	}
	in->i_size = tl;
	vol_lock(s);
	n->f.size = len;
	if ((u32)len <= bs - (n->efe ? 216 : 176)) {
		memcpy(n->idata, enc, len);             /* embedded in the entry */
	} else {
		nb = (len + bs - 1) / bs;
		n->inicb = 0;
		if (!err)
			err = node_room(NI(in), nb + 2);
		for (fb = 0; fb < nb && !err; fb++) {
			u32 part = min_t(u32, bs, len - fb * bs);

			if ((err = u26_file_alloc(&n->f, &s->rw.sp, bs, fb, 1, &lbn, &got)) ||
			    (err = u26_map(&s->vol, n->f.dpref, lbn, &blk)))
				break;
			memset(s->scratch, 0, bs);
			memcpy(s->scratch, enc + fb * bs, part);
			err = s->io.write(s->io.ctx, blk, s->scratch);
		}
		in->i_blocks = nb << (sb->s_blocksize_bits - 9);
	}
	node_from_vfs(in);
	n->f.size = len;
	if (!err)
		err = u26_node_store(&s->vol, &s->io, n, s->scratch, 0);
	vol_unlock(s);
	kfree(enc);
	if (err) {
		in->i_nlink = 0;
		iput(in);
		return err;
	}
	return add_new(dir, de, in, 0);
}

static int udf26_link(struct dentry *old, struct inode *dir, struct dentry *de)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct inode *in = old->d_inode;
	int err;

	if (S_ISDIR(in->i_mode))
		return -EPERM;
	vol_lock(s);
	err = dir_add(dir, &de->d_name, 0, in);
	vol_unlock(s);
	if (err)
		return err;
	in->i_nlink++;
	in->i_ctime = CURRENT_TIME;
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	in->i_count++;
	d_instantiate(de, in);
	return 0;
}

static int udf26_unlink(struct inode *dir, struct dentry *de)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct inode *in = de->d_inode;
	int err;

	vol_lock(s);
	err = dir_del(dir, &de->d_name);
	vol_unlock(s);
	if (err)
		return err;
	in->i_ctime = dir->i_ctime;
	in->i_nlink--;
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	return 0;
}

static int udf26_rmdir(struct inode *dir, struct dentry *de)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct inode *in = de->d_inode;
	int err;

	vol_lock(s);
	err = dir_is_empty(in);
	if (!err)
		err = dir_del(dir, &de->d_name);
	vol_unlock(s);
	if (err)
		return err;
	in->i_nlink = 0;
	dir->i_nlink--;                         /* its parent entry is gone */
	in->i_ctime = dir->i_ctime;
	mark_inode_dirty(in);
	mark_inode_dirty(dir);
	return 0;
}

static int udf26_rename(struct inode *old_dir, struct dentry *old_de, struct inode *new_dir, struct dentry *new_de)
{
	struct sbinfo *s = SBI(old_dir->i_sb);
	struct inode *in = old_de->d_inode, *target = new_de->d_inode;
	int isdir = S_ISDIR(in->i_mode), err = 0;

	vol_lock(s);
	if (target) {
		if (S_ISDIR(target->i_mode))
			err = dir_is_empty(target);
		if (!err)
			err = dir_del(new_dir, &new_de->d_name);
	}
	if (!err)
		err = dir_add(new_dir, &new_de->d_name, isdir ? U26_FIDC_DIRECTORY : 0, in);
	if (!err)
		err = dir_del(old_dir, &old_de->d_name);
	if (!err && isdir && old_dir != new_dir) {
		/* its parent entry names the new parent */
		struct u26_node *nd = &NI(new_dir)->node;
		u8 *d;
		u32 cap;

		err = load_dir(in, 0, &d, &cap);
		if (!err) {
			err = u26_dir_set_parent(&s->vol, &s->io, &NI(in)->node, d, cap, nd->lbn, nd->pref,
						 (u32)nd->unique, s->scratch);
			big_free(d);
		}
	}
	vol_unlock(s);
	if (err)
		return err;
	if (target) {
		target->i_ctime = CURRENT_TIME;
		if (S_ISDIR(target->i_mode)) {
			target->i_nlink = 0;
			new_dir->i_nlink--;
		} else {
			target->i_nlink--;
		}
		mark_inode_dirty(target);
	}
	if (isdir && old_dir != new_dir) {
		old_dir->i_nlink--;
		new_dir->i_nlink++;
	}
	in->i_ctime = CURRENT_TIME;
	mark_inode_dirty(in);
	mark_inode_dirty(old_dir);
	mark_inode_dirty(new_dir);
	return 0;
}

static ssize_t dir_read(struct file *f, char *buf, size_t n, loff_t *pos)
{
	return -EISDIR;
}

struct file_operations udf26_dir_ops = {
	NULL,                   /* llseek */
	dir_read,               /* read */
	NULL,                   /* write */
	udf26_readdir,          /* readdir */
	NULL,                   /* poll */
	NULL,                   /* ioctl */
	NULL,                   /* mmap */
	NULL,                   /* open */
	NULL,                   /* flush */
	NULL,                   /* release */
	node_fsync,             /* fsync */
};

struct inode_operations udf26_dir_iops = {
	&udf26_dir_ops,         /* default_file_ops */
	udf26_create,
	udf26_lookup,
	udf26_link,
	udf26_unlink,
	udf26_symlink,
	udf26_mkdir,
	udf26_rmdir,
	NULL,                   /* mknod */
	udf26_rename,
};
