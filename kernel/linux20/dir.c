/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dir.c - udf26 for Linux 2.0: directories. Their entries, names and changes
 * are the portable core's (as ../linux22/dir.c).
 *
 * 2.0 has no dentries: each operation gets a name, finds its entry itself,
 * and gives back (iput) every inode it is handed, the directory too. Nor
 * does the VFS look for the name before mkdir, link or symlink: they say
 * EEXIST here. "." and ".." are this file system's to look up; ".." is the
 * parent entry of the directory's contents.
 *
 * readdir positions: 0 and 1 are "." and "..", then 2 + the byte offset of
 * each entry in the directory's contents.
 */
#include "udf26l20.h"

/* The parent entry of a directory (the root's names itself) */
static int parent_of(struct inode *dir, u16 *pref, u32 *lbn)
{
	struct u26_fid f;
	u8 *d;
	u32 o, l;
	int err = node_contents(dir, &d);

	if (err)
		return err;
	err = -ENOENT;
	for (o = 0; (l = u26_fid(d, o, (u32)dir->i_size, &f)); o += l)
		if (f.chars & U26_FIDC_PARENT && !(f.chars & U26_FIDC_DELETED)) {
			*pref = f.pref;
			*lbn = f.lbn;
			err = 0;
			break;
		}
	big_free(d);
	if (err) {
		*pref = SBI(dir->i_sb)->root_pref;      /* (none: as the root's) */
		*lbn = SBI(dir->i_sb)->root_lbn;
		err = 0;
	}
	return err;
}

static int udf26_readdir(struct inode *dir, struct file *file, void *to, filldir_t put)
{
	struct u26_fid f;
	char *name;
	u8 *d;
	u32 l, o;
	int err;

	if (!dir || !S_ISDIR(dir->i_mode))
		return -EBADF;
	if (file->f_pos == 0) {
		if (put(to, ".", 1, 0, dir->i_ino) < 0)
			return 0;
		file->f_pos = 1;
	}
	if (file->f_pos == 1) {
		u16 pref;
		u32 lbn;

		if ((err = parent_of(dir, &pref, &lbn)))
			return err;
		if (put(to, "..", 2, 1, node_ino(dir->i_sb, pref, lbn)) < 0)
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

		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = u26_cs0_to_utf8(f.name, f.name_len, name, NAME_UTF8);
		if (n <= 0)
			continue;
		if (put(to, name, n, o + 2, node_ino(dir->i_sb, f.pref, f.lbn)) < 0)
			break;
	}
	kfree(name);
	big_free(d);
	return 0;
}

/* name[0, len) in contents d[0, n): its entry's offset (live entries only) */
static int find_entry(const u8 *d, u32 n, const char *nm, int len, char *buf, u32 *off, struct u26_fid *out)
{
	u32 o, l;
	struct u26_fid f;

	for (o = 0; (l = u26_fid(d, o, n, &f)); o += l) {
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT) ||
		    u26_cs0_to_utf8(f.name, f.name_len, buf, NAME_UTF8) != len || memcmp(buf, nm, len))
			continue;
		*off = o;
		*out = f;
		return 1;
	}
	return 0;
}

/* Is there an entry named nm in dir? 1 yes (*f), 0 no, or an error (the volume not locked) */
static int dir_find(struct inode *dir, const char *nm, int len, struct u26_fid *f)
{
	char *name;
	u8 *d;
	u32 o;
	int err;

	if (len > NAME_UTF8)
		return -ENAMETOOLONG;
	if ((err = node_contents(dir, &d)))
		return err;
	if (!(name = kmalloc(NAME_UTF8, GFP_KERNEL))) {
		big_free(d);
		return -ENOMEM;
	}
	err = find_entry(d, (u32)dir->i_size, nm, len, name, &o, f);
	kfree(name);
	big_free(d);
	return err;
}

/* The inode an entry of dir names (NULL: none; or an error) */
static struct inode *entry_iget(struct inode *dir, const char *nm, int len)
{
	struct u26_fid f;
	int r = dir_find(dir, nm, len, &f);

	if (r < 0)
		return ERR_PTR(r);
	return r ? node_iget(dir->i_sb, f.pref, f.lbn) : NULL;
}

static int udf26_lookup(struct inode *dir, const char *nm, int len, struct inode **result)
{
	struct inode *in;

	*result = NULL;
	if (!dir)
		return -ENOENT;
	if (!S_ISDIR(dir->i_mode)) {
		iput(dir);
		return -ENOTDIR;
	}
	if (len == 1 && nm[0] == '.') {
		*result = dir;                  /* (its reference goes with it) */
		return 0;
	}
	if (len == 2 && nm[0] == '.' && nm[1] == '.') {
		u16 pref;
		u32 lbn;
		int err = parent_of(dir, &pref, &lbn);

		in = err ? ERR_PTR(err) : node_iget(dir->i_sb, pref, lbn);
	} else {
		in = entry_iget(dir, nm, len);
	}
	iput(dir);
	if (!in)
		return -ENOENT;
	if (IS_ERR(in))
		return PTR_ERR(in);
	*result = in;
	return 0;
}

/* ---- changes ---- */

/* a directory's contents with room for `extra` more bytes, in whole blocks (the volume locked) */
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
	dir->i_dirt = 1;
}

/* the entry nm for in (the volume locked) */
static int dir_add(struct inode *dir, const char *nm, int nlen, u8 chars, struct inode *in)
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
	len = u26_utf8_to_cs0(nm, nlen, cs, sizeof(cs) - 1);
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

/* remove the entry nm (the volume locked) */
static int dir_del(struct inode *dir, const char *nm, int len)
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
		if (find_entry(d, (u32)dir->i_size, nm, len, name, &off, &f)) {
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

/* (the volume locked) */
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

/* Before a new name in dir: may it be written, and is the name free? */
static int name_free(struct inode *dir, const char *nm, int len)
{
	struct u26_fid f;
	int r;

	if (!SBI(dir->i_sb)->writable)
		return -EROFS;
	r = dir_find(dir, nm, len, &f);
	return r < 0 ? r : r ? -EEXIST : 0;
}

/* the new inode in, as nm in dir; the reference to in stays the caller's */
static int add_new(struct inode *dir, const char *nm, int len, struct inode *in, u8 chars)
{
	struct sbinfo *s = SBI(dir->i_sb);
	int err;

	vol_lock(s);
	err = dir_add(dir, nm, len, chars, in);
	vol_unlock(s);
	if (err) {
		in->i_nlink = 0;                /* node_put gives the entry back */
		return err;
	}
	if (chars & U26_FIDC_DIRECTORY)
		dir->i_nlink++;                 /* the new directory's parent entry */
	dir->i_dirt = 1;
	in->i_dirt = 1;
	return 0;
}

static int udf26_create(struct inode *dir, const char *nm, int len, int mode, struct inode **result)
{
	struct inode *in;
	int err;

	*result = NULL;
	if (!dir)
		return -ENOENT;
	err = name_free(dir, nm, len);
	in = err ? ERR_PTR(err) : node_new(dir, S_IFREG | (mode & 07777), U26_FT_FILE);
	if (IS_ERR(in)) {
		iput(dir);
		return PTR_ERR(in);
	}
	err = add_new(dir, nm, len, in, 0);
	iput(dir);
	if (err) {
		iput(in);
		return err;
	}
	*result = in;
	return 0;
}

static int udf26_mkdir(struct inode *dir, const char *nm, int len, int mode)
{
	struct inode *in;
	int err = name_free(dir, nm, len);

	in = err ? ERR_PTR(err) : node_new(dir, S_IFDIR | (mode & 07777), U26_FT_DIR);
	if (IS_ERR(in)) {
		iput(dir);
		return PTR_ERR(in);
	}
	err = add_new(dir, nm, len, in, U26_FIDC_DIRECTORY);
	iput(in);
	iput(dir);
	return err;
}

static int udf26_symlink(struct inode *dir, const char *nm, int nlen, const char *target)
{
	struct super_block *sb = dir->i_sb;
	struct sbinfo *s = SBI(sb);
	u32 bs = sb->s_blocksize, nb, fb, lbn, got;
	int tl = strlen(target), len, err;
	struct u26_node *n;
	struct inode *in;
	u64 blk;
	u8 *enc = NULL;

	err = tl >= PATH_MAX ? -ENAMETOOLONG : name_free(dir, nm, nlen);
	if (!err && !(enc = kmalloc(3 * PATH_MAX, GFP_KERNEL)))   /* each name byte takes at most 3 */
		err = -ENOMEM;
	len = err ? err : u26_symlink_encode(target, tl, enc, 3 * PATH_MAX);
	in = len < 0 ? ERR_PTR(len) : node_new(dir, S_IFLNK | 0777, U26_FT_SYMLINK);
	if (IS_ERR(in)) {
		if (enc)
			kfree(enc);
		iput(dir);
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
	if (err)
		in->i_nlink = 0;
	else
		err = add_new(dir, nm, nlen, in, 0);
	iput(in);
	iput(dir);
	return err;
}

static int udf26_link(struct inode *in, struct inode *dir, const char *nm, int len)
{
	struct sbinfo *s = SBI(dir->i_sb);
	int err = S_ISDIR(in->i_mode) ? -EPERM : name_free(dir, nm, len);

	if (!err) {
		vol_lock(s);
		err = dir_add(dir, nm, len, 0, in);
		vol_unlock(s);
	}
	if (!err) {
		in->i_nlink++;
		in->i_ctime = CURRENT_TIME;
		in->i_dirt = 1;
		dir->i_dirt = 1;
	}
	iput(in);
	iput(dir);
	return err;
}

/* may the current process take the entry of in out of dir (the sticky bit)? */
static int may_delete(struct inode *dir, struct inode *in)
{
	return !(dir->i_mode & S_ISVTX) || fsuser() || current->fsuid == in->i_uid || current->fsuid == dir->i_uid;
}

static int udf26_unlink(struct inode *dir, const char *nm, int len)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct inode *in = entry_iget(dir, nm, len);
	int err = !in ? -ENOENT : IS_ERR(in) ? PTR_ERR(in) : 0;

	if (err) {
		iput(dir);
		return err;
	}
	if (!SBI(dir->i_sb)->writable)
		err = -EROFS;
	else if (S_ISDIR(in->i_mode) || !may_delete(dir, in))
		err = -EPERM;
	if (!err) {
		vol_lock(s);
		err = dir_del(dir, nm, len);
		vol_unlock(s);
	}
	if (!err) {
		in->i_ctime = dir->i_ctime;
		if (in->i_nlink)
			in->i_nlink--;
		in->i_dirt = 1;
	}
	iput(in);
	iput(dir);
	return err;
}

static int udf26_rmdir(struct inode *dir, const char *nm, int len)
{
	struct sbinfo *s = SBI(dir->i_sb);
	struct inode *in = entry_iget(dir, nm, len);
	int err = !in ? -ENOENT : IS_ERR(in) ? PTR_ERR(in) : 0;

	if (err) {
		iput(dir);
		return err;
	}
	if (!SBI(dir->i_sb)->writable)
		err = -EROFS;
	else if (in->i_dev != dir->i_dev || in->i_count > 1)
		err = -EBUSY;                   /* a mount point, or in use (a current directory) */
	else if (in == dir || !may_delete(dir, in))
		err = -EPERM;
	else if (!S_ISDIR(in->i_mode))
		err = -ENOTDIR;
	if (!err) {
		vol_lock(s);
		err = dir_is_empty(in);
		if (!err)
			err = dir_del(dir, nm, len);
		vol_unlock(s);
	}
	if (!err) {
		in->i_nlink = 0;
		dir->i_nlink--;                 /* its parent entry is gone */
		in->i_ctime = dir->i_ctime;
		in->i_dirt = 1;
	}
	iput(in);
	iput(dir);
	return err;
}

/* Is directory dir in (below) the directory node `of`? (a directory moved there would be cut off) */
static int below(struct inode *dir, struct inode *of)
{
	struct super_block *sb = dir->i_sb;
	struct u26_node *o = &NI(of)->node;
	u16 pref = NI(dir)->node.pref;
	u32 lbn = NI(dir)->node.lbn;
	int depth;

	for (depth = 0; depth < 1024; depth++) {
		struct inode *up;
		u16 p;
		u32 l;
		int err;

		if (pref == o->pref && lbn == o->lbn)
			return 1;
		if (pref == SBI(sb)->root_pref && lbn == SBI(sb)->root_lbn)
			return 0;
		up = node_iget(sb, pref, lbn);
		if (IS_ERR(up))
			return 1;               /* (cannot tell: no) */
		err = parent_of(up, &p, &l);
		iput(up);
		if (err || (p == pref && l == lbn))
			return err ? 1 : 0;
		pref = p, lbn = l;
	}
	return 1;
}

static int udf26_rename(struct inode *old_dir, const char *old_nm, int old_len,
			struct inode *new_dir, const char *new_nm, int new_len, int must_be_dir)
{
	struct sbinfo *s = SBI(old_dir->i_sb);
	struct inode *in = entry_iget(old_dir, old_nm, old_len), *target = NULL;
	int isdir = 0, err = !in ? -ENOENT : IS_ERR(in) ? PTR_ERR(in) : 0;

	if (err)
		in = NULL;
	if (!err && !s->writable)
		err = -EROFS;
	if (!err) {
		isdir = S_ISDIR(in->i_mode);
		if (in->i_dev != old_dir->i_dev)
			err = -EBUSY;
		else if (must_be_dir && !isdir)
			err = -ENOTDIR;
		else if (!may_delete(old_dir, in))
			err = -EPERM;
	}
	if (!err && (target = entry_iget(new_dir, new_nm, new_len)) && IS_ERR(target)) {
		err = PTR_ERR(target);
		target = NULL;
	}
	if (!err && target == in)
		goto out;                       /* (another name of the same: nothing to do) */
	if (!err && target) {
		if (target->i_dev != new_dir->i_dev || (S_ISDIR(target->i_mode) && target->i_count > 1))
			err = -EBUSY;
		else if (S_ISDIR(target->i_mode) && !isdir)
			err = -EISDIR;
		else if (!S_ISDIR(target->i_mode) && isdir)
			err = -ENOTDIR;
		else if (!may_delete(new_dir, target))
			err = -EPERM;
	}
	if (!err && isdir && old_dir != new_dir && below(new_dir, in))
		err = -EINVAL;
	if (err)
		goto out;

	vol_lock(s);
	if (target) {
		if (S_ISDIR(target->i_mode))
			err = dir_is_empty(target);
		if (!err)
			err = dir_del(new_dir, new_nm, new_len);
	}
	if (!err)
		err = dir_add(new_dir, new_nm, new_len, isdir ? U26_FIDC_DIRECTORY : 0, in);
	if (!err)
		err = dir_del(old_dir, old_nm, old_len);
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
		goto out;
	if (target) {
		target->i_ctime = CURRENT_TIME;
		if (S_ISDIR(target->i_mode)) {
			target->i_nlink = 0;
			new_dir->i_nlink--;
		} else if (target->i_nlink) {
			target->i_nlink--;
		}
		target->i_dirt = 1;
	}
	if (isdir && old_dir != new_dir) {
		old_dir->i_nlink--;
		new_dir->i_nlink++;
	}
	in->i_ctime = CURRENT_TIME;
	in->i_dirt = 1;
	old_dir->i_dirt = 1;
	new_dir->i_dirt = 1;
out:
	iput(target);
	iput(in);
	iput(old_dir);
	iput(new_dir);
	return err;
}

static int dir_read(struct inode *in, struct file *f, char *buf, int n)
{
	return -EISDIR;
}

struct file_operations udf26_dir_ops = {
	read:           dir_read,
	readdir:        udf26_readdir,
	fsync:          node_fsync,
};

struct inode_operations udf26_dir_iops = {
	default_file_ops: &udf26_dir_ops,
	create:         udf26_create,
	lookup:         udf26_lookup,
	link:           udf26_link,
	unlink:         udf26_unlink,
	symlink:        udf26_symlink,
	mkdir:          udf26_mkdir,
	rmdir:          udf26_rmdir,
	rename:         udf26_rename,
};
