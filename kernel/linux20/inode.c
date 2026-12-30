/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * inode.c - udf26 for Linux 2.0: file entries, block mapping, file contents
 * (read through the page cache, written through the buffer cache, as 2.0's
 * ext2), symbolic links. ../linux22/inode.c in the interfaces of 2.0.
 */
#include "udf26l20.h"

unsigned long node_ino(struct super_block *sb, u16 pref, u32 lbn)
{
	u64 b;

	if (vol_map(sb, pref, lbn, &b) || b >= 0xFFFFFFFFull)
		b = lbn;                        /* not on the medium: not read anyway */
	return (unsigned long)b + 1;            /* 0 is not a valid inode number */
}

int node_room(struct ninfo *ni, u32 more)
{
	struct u26_file *f = &ni->node.f;
	struct u26_ext *n;
	u32 cap;

	if (f->n + more <= f->cap)
		return 0;
	cap = max_t(u32, f->cap * 2, f->n + more + 8);
	n = big_alloc(cap * sizeof(*n), GFP_NOFS);
	if (!n)
		return -ENOMEM;
	if (f->n)
		memcpy(n, f->ext, f->n * sizeof(*n));
	big_free(f->ext);
	f->ext = n;
	f->cap = cap;
	return 0;
}

static int add_ext(void *ctx, const struct u26_ext *e)
{
	struct ninfo *ni = ctx;
	int err = node_room(ni, 1);

	if (err)
		return err;
	ni->node.f.ext[ni->node.f.n++] = *e;
	return 0;
}

/* The allocation descriptors of an entry, following allocation extent descriptors */
static int load_extents(struct super_block *sb, struct ninfo *ni, const u8 *b, u32 off, u32 len, int adtype)
{
	struct buffer_head *bh = NULL;
	struct u26_ext next;
	int r, depth = 0;

	while ((r = u26_parse_ads(b, off, len, adtype, ni->node.pref, sb->s_blocksize, add_ext, ni, &next)) == 1) {
		u64 blk;

		if (bh)
			brelse(bh);
		bh = NULL;
		if (++depth > 4096 || vol_map(sb, next.pref, next.lbn, &blk))
			return -EIO;
		if ((r = u26_node_aed_push(&SBI(sb)->io, &ni->node, next.lbn)) < 0)
			return r;
		if (!(bh = vol_bread(sb, blk)))
			return -EIO;
		b = (u8 *)bh->b_data;
		if ((r = u26_aed(b, sb->s_blocksize, next.lbn, &off, &len)) < 0)
			break;
	}
	if (bh)
		brelse(bh);
	return r;
}

static struct inode_operations file_iops, symlink_iops;

static void set_ops(struct inode *in)
{
	in->i_blksize = PAGE_SIZE;
	if (S_ISDIR(in->i_mode))
		in->i_op = &udf26_dir_iops;
	else if (S_ISLNK(in->i_mode))
		in->i_op = &symlink_iops;
	else if (S_ISREG(in->i_mode))
		in->i_op = &file_iops;
	else if (S_ISCHR(in->i_mode))
		in->i_op = &chrdev_inode_operations;
	else if (S_ISBLK(in->i_mode))
		in->i_op = &blkdev_inode_operations;
	else if (S_ISFIFO(in->i_mode))
		init_fifo(in);
}

static int load_symlink(struct inode *in)
{
	u8 *d;
	char *p;
	int n, err = node_contents(in, &d);

	if (err)
		return err;
	p = kmalloc(PATH_MAX, GFP_KERNEL);
	n = p ? u26_symlink(d, (u32)in->i_size, p, PATH_MAX) : -ENOMEM;
	big_free(d);
	if (n < 0) {
		if (p)
			kfree(p);
		return n;
	}
	NI(in)->link = p;
	in->i_size = n;                         /* what readlink returns */
	return 0;
}

static int fill(struct inode *in, const u8 *b, const struct u26_fe *fe, u16 pref, u32 lbn)
{
	struct super_block *sb = in->i_sb;
	struct sbinfo *s = SBI(sb);
	struct u26_node *n = &NI(in)->node;
	unsigned mode = u26_mode_bits(fe->perms, fe->icbflags);
	int err, dir = fe->ftype == U26_FT_DIR || fe->ftype == U26_FT_STREAMDIR;

	u26_node_meta(&s->vol, n, b, fe, pref, lbn);
	n->f.dpref = dir ? pref : s->data_pref;
	in->i_size = fe->size;
	in->i_blocks = (unsigned long)fe->blocks << (sb->s_blocksize_bits - 9);
	/* on disk a directory counts the entries naming it, not "." */
	in->i_nlink = (fe->links ? fe->links : 1) + (fe->ftype == U26_FT_DIR ? 1 : 0);
	in->i_uid = fe->uid == 0xFFFFFFFF ? s->uid : fe->uid;
	in->i_gid = fe->gid == 0xFFFFFFFF ? s->gid : fe->gid;
	in->i_atime = (time_t)n->atime;
	in->i_mtime = (time_t)n->mtime;
	in->i_ctime = (time_t)n->ctime;

	if (!(n->idata = big_alloc(sb->s_blocksize, GFP_KERNEL)))
		return -ENOMEM;
	if (n->inicb)
		memcpy(n->idata, b + fe->ad_off, (size_t)fe->size);
	else if ((err = load_extents(sb, NI(in), b, fe->ad_off, fe->ad_len, fe->adtype)) < 0)
		return err;

	switch (fe->ftype) {
	case U26_FT_DIR:
	case U26_FT_STREAMDIR:
		in->i_mode = S_IFDIR | mode;
		break;
	case U26_FT_SYMLINK:
		in->i_mode = S_IFLNK | 0777;
		if ((err = load_symlink(in)))
			return err;
		break;
	case U26_FT_BLOCKDEV:
		in->i_mode = S_IFBLK | mode;
		break;
	case U26_FT_CHARDEV:
		in->i_mode = S_IFCHR | mode;
		break;
	case U26_FT_FIFO:
		in->i_mode = S_IFIFO | mode;
		break;
	case U26_FT_SOCKET:
		in->i_mode = S_IFSOCK | mode;
		break;
	default:
		in->i_mode = S_IFREG | mode;
		break;
	}
	set_ops(in);
	return 0;
}

/* super_operations.read_inode: the entry's address is what node_iget() left */
void node_read(struct inode *in)
{
	struct super_block *sb = in->i_sb;
	struct sbinfo *s = SBI(sb);
	struct buffer_head *bh = NULL;
	struct u26_fe fe;
	int err = -EIO;
	u64 blk;

	in->u.generic_ip = s->iget_set ? big_alloc(sizeof(struct ninfo), GFP_KERNEL) : NULL;
	if (in->u.generic_ip && !vol_map(sb, s->iget_pref, s->iget_lbn, &blk) && (bh = vol_bread(sb, blk))) {
		err = u26_parse_fe((u8 *)bh->b_data, sb->s_blocksize, s->iget_lbn, &fe);
		if (err)
			printk(KERN_ERR "udf26: bad file entry at %u:%u\n", s->iget_pref, s->iget_lbn);
		else
			err = fill(in, (u8 *)bh->b_data, &fe, s->iget_pref, s->iget_lbn);
	}
	if (bh)
		brelse(bh);
	if (err && NI(in))
		NI(in)->bad = 1;                /* node_iget gives it back */
}

struct inode *node_iget(struct super_block *sb, u16 pref, u32 lbn)
{
	struct sbinfo *s = SBI(sb);
	struct inode *in;

	down(&s->iget_lock);
	s->iget_pref = pref;
	s->iget_lbn = lbn;
	s->iget_set = 1;
	in = iget(sb, node_ino(sb, pref, lbn));
	s->iget_set = 0;
	up(&s->iget_lock);
	if (!in)
		return ERR_PTR(-ENOMEM);
	if (is_bad_inode(in)) {
		iput(in);
		return ERR_PTR(-EIO);
	}
	return in;
}

/* A new entry next to its directory's (the volume not locked) */
struct inode *node_new(struct inode *dir, int mode, u8 ftype)
{
	struct super_block *sb = dir->i_sb;
	struct sbinfo *s = SBI(sb);
	struct u26_node *dn = &NI(dir)->node, *n;
	struct inode *in = get_empty_inode();
	struct ninfo *ni;
	u32 lbn, got;
	int err = -ENOMEM;

	if (!in)
		return ERR_PTR(-ENOMEM);
	in->i_sb = sb;
	in->i_dev = sb->s_dev;
	in->i_flags = sb->s_flags;
	in->u.generic_ip = ni = big_alloc(sizeof(*ni), GFP_NOFS);
	if (!ni)
		goto fail;
	n = &ni->node;
	n->idata = big_alloc(sb->s_blocksize, GFP_NOFS);
	if (!n->idata || (err = node_room(ni, 8)))
		goto fail;
	in->i_uid = current->fsuid;
	if (dir->i_mode & S_ISGID) {
		in->i_gid = dir->i_gid;
		if (S_ISDIR(mode))
			mode |= S_ISGID;
	} else {
		in->i_gid = current->fsgid;
	}
	in->i_mode = mode;
	in->i_atime = in->i_mtime = in->i_ctime = CURRENT_TIME;

	vol_lock(s);
	err = u26_space_alloc(&s->rw.sp, s->fe_pref, dn->lbn, 1, &lbn, &got);
	if (err) {
		vol_unlock(s);
		goto fail;
	}
	n->lbn = lbn;
	n->pref = s->fe_pref;
	n->efe = dn->efe;
	n->tagver = dn->tagver;
	n->ftype = ftype;
	n->unique = u26_rw_unique(&s->rw);
	n->parent_lbn = dn->lbn;
	n->parent_pref = dn->pref;
	n->f.dpref = ftype == U26_FT_DIR ? s->fe_pref : s->data_pref;
	n->f.goal = lbn;
	n->f.n = 0;
	n->links = 1;
	in->i_nlink = 1;
	if (ftype == U26_FT_DIR) {
		/* contents: the parent entry, embedded */
		n->inicb = 1;
		n->f.size = u26_put_fid(n->idata, n->tagver, lbn, U26_FIDC_DIRECTORY | U26_FIDC_PARENT, NULL, 0, dn->lbn,
					dn->pref, (u32)dn->unique, sb->s_blocksize);
		in->i_nlink = 2;
		s->rw.lv.ndirs++;
	} else {
		n->inicb = ftype == U26_FT_SYMLINK;
		n->f.size = 0;
		s->rw.lv.nfiles++;
	}
	in->i_ino = node_ino(sb, n->pref, lbn);
	in->i_size = n->f.size;
	in->i_blocks = 0;
	node_from_vfs(in);
	err = u26_node_store(&s->vol, &s->io, n, s->scratch, 1);
	vol_unlock(s);
	if (err)
		goto fail;
	sb->s_dirt = 1;
	set_ops(in);
	insert_inode_hash(in);
	return in;
fail:
	in->i_nlink = 0;
	if (NI(in))
		NI(in)->bad = 1;                /* node_put gives back only memory */
	iput(in);
	return ERR_PTR(err);
}

/* The kernel's view of an inode into its node (its times are in seconds: what a file has finer is kept) */
void node_from_vfs(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct u26_node *n = &NI(in)->node;

	n->sp = s->writable ? &s->rw.sp : NULL;
	n->uid = in->i_uid;
	n->gid = in->i_gid;
	u26_mode_to_perms(in->i_mode & 07777, &n->perms, &n->icbflags);
	n->links = (u16)(S_ISDIR(in->i_mode) ? max_t(unsigned, in->i_nlink, 2) - 1 : in->i_nlink);
	if (!S_ISLNK(in->i_mode))
		n->f.size = in->i_size;
	if (n->atime != in->i_atime)
		n->atime = in->i_atime, n->atime_ns = 0;
	if (n->mtime != in->i_mtime)
		n->mtime = in->i_mtime, n->mtime_ns = 0;
	if (n->ctime != in->i_ctime)
		n->ctime = in->i_ctime, n->ctime_ns = 0;
}

void node_write(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	int err;

	in->i_dirt = 0;                         /* (2.0: the file system says it is written) */
	if (!s->writable || !ni || is_bad_inode(in) || ni->node.readonly)
		return;
	vol_lock(s);
	node_from_vfs(in);
	err = u26_node_store(&s->vol, &s->io, &ni->node, s->scratch, 0);
	vol_unlock(s);
	in->i_sb->s_dirt = 1;
	if (err)
		printk(KERN_ERR "udf26: cannot write file entry %u:%u (%d)\n", ni->node.pref, ni->node.lbn, err);
}

static void node_clear(struct inode *in);

/*
 * super_operations.put_inode, at the last iput: the inode is given back
 * whole (its next iget reads the entry again). With its last link gone too,
 * its blocks and its entry go back.
 */
void node_put(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);

	if (in->i_nlink && in->i_dirt)
		node_write(in);
	if (!in->i_nlink && ni && !is_bad_inode(in) && s->writable && !ni->node.readonly) {
		vol_lock(s);
		ni->node.sp = &s->rw.sp;
		u26_node_free_space(&ni->node, in->i_sb->s_blocksize);
		if (S_ISDIR(in->i_mode)) {
			if (s->rw.lv.ndirs)
				s->rw.lv.ndirs--;
		} else if (s->rw.lv.nfiles) {
			s->rw.lv.nfiles--;
		}
		vol_unlock(s);
		in->i_sb->s_dirt = 1;
	}
	node_clear(in);
	clear_inode(in);                        /* (and iput is done with it: i_nlink is 0 now) */
}

static void node_clear(struct inode *in)
{
	struct ninfo *ni = NI(in);

	if (!ni)
		return;
	big_free(ni->node.f.ext);
	big_free(ni->node.idata);
	big_free(ni->node.aed);
	if (ni->link)
		kfree(ni->link);
	big_free(ni);
	in->u.generic_ip = NULL;
}

/* ---- blocks ---- */

/*
 * The device block of file block iblock (0: a hole, or past the end). With
 * create, a block is found for it; *fresh says that it holds nothing yet.
 */
static int map_block(struct inode *in, u32 iblock, int create, u64 *blk, int *fresh)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	struct u26_node *n = &ni->node;
	struct u26_ext m;
	u32 lbn, got;
	int err = 0, grown = 0;

	*blk = 0;
	if (fresh)
		*fresh = 0;
	vol_lock(s);
	if (u26_file_map(&n->f, iblock, &m) && m.type == U26_EXT_RECORDED) {
		err = vol_map(in->i_sb, m.pref, m.lbn, blk);
		goto out;
	}
	if (!create)
		goto out;                       /* a hole, or past the end: zeros */
	err = !s->writable ? -EROFS : n->readonly || n->inicb ? -EOPNOTSUPP : node_room(ni, 4);
	if (err)
		goto out;
	grown = 1;
	if ((err = u26_node_reserve(&s->vol, &s->io, n, 4)) ||
	    (err = u26_file_alloc(&n->f, &s->rw.sp, in->i_sb->s_blocksize, iblock, 1, &lbn, &got)) ||
	    (err = vol_map(in->i_sb, n->f.dpref, lbn, blk)))
		goto out;
	if (fresh)
		*fresh = 1;
	in->i_blocks = (unsigned long)u26_file_recorded(&n->f) << (in->i_sb->s_blocksize_bits - 9);
out:
	vol_unlock(s);
	if (grown) {
		in->i_sb->s_dirt = 1;
		mark_inode_dirty(in);
	}
	if (!err && *blk >> 32)
		err = -EFBIG;
	return err;
}

/* inode_operations.bmap, for generic_readpage(): 0 is a hole (zeros) */
static int udf26_bmap(struct inode *in, int block)
{
	u64 blk;

	if (block < 0 || NI(in)->node.inicb || map_block(in, (u32)block, 0, &blk, NULL))
		return 0;
	return (int)blk;
}

/* generic_readpage, from the device the volume is read on (SBI(sb)->dev: a packet device, maybe) */
static int udf26_readpage(struct inode *in, struct page *page)
{
	struct sbinfo *s = SBI(in->i_sb);
	int nr[PAGE_SIZE / 512], i, nb = PAGE_SIZE >> in->i_sb->s_blocksize_bits;
	unsigned long block = page->offset >> in->i_sb->s_blocksize_bits;
	struct u26_node *n = &NI(in)->node;

	if (n->inicb) {
		vol_lock(s);
		if (n->inicb) {
			unsigned len = U26_PAGE_POS(page) ? 0 : (unsigned)in->i_size;
			char *p = (char *)page_address(page);

			memcpy(p, n->idata, len);
			memset(p + len, 0, PAGE_SIZE - len);
			vol_unlock(s);
			set_bit(PG_uptodate, &page->flags);
			return 0;
		}
		vol_unlock(s);
	}
	page->count++;
	set_bit(PG_locked, &page->flags);
	set_bit(PG_free_after, &page->flags);
	for (i = 0; i < nb; i++)
		nr[i] = udf26_bmap(in, (int)(block + i));
	brw_page(READ, page, s->dev, nr, in->i_sb->s_blocksize, 1);
	return 0;
}

/* A block of the device in the buffer cache, to be written whole or in part */
static struct buffer_head *block_for_write(struct inode *in, u64 blk, int fresh, int whole)
{
	struct super_block *sb = in->i_sb;
	struct buffer_head *bh = getblk(SBI(sb)->dev, (int)blk, sb->s_blocksize);

	if (!bh)
		return NULL;
	if (fresh) {
		memset(bh->b_data, 0, sb->s_blocksize);         /* never what a block held before */
		mark_buffer_uptodate(bh, 1);
	} else if (!buffer_uptodate(bh) && !whole) {
		ll_rw_block(READ, 1, &bh);
		wait_on_buffer(bh);
		if (!buffer_uptodate(bh)) {
			brelse(bh);
			return NULL;
		}
	}
	return bh;
}

/*
 * Embedded contents out to a block of their own, before the file is written
 * as blocks (the size changes only after this).
 */
static int unembed(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct u26_node *n = &NI(in)->node;
	u32 bs = in->i_sb->s_blocksize;
	struct buffer_head *bh;
	unsigned len;
	u8 *copy;
	u64 blk;
	int err = 0, fresh;

	if (!n->inicb)                          /* never embedded again */
		return 0;
	if (!(copy = kmalloc(bs, GFP_KERNEL)))
		return -ENOMEM;
	vol_lock(s);
	if (!n->inicb) {
		vol_unlock(s);
		kfree(copy);
		return 0;
	}
	len = (unsigned)in->i_size;
	memcpy(copy, n->idata, len);
	n->inicb = 0;
	vol_unlock(s);
	if (len) {
		err = map_block(in, 0, 1, &blk, &fresh);
		if (!err && !(bh = block_for_write(in, blk, 1, 1)))
			err = -EIO;
		if (!err) {
			memcpy(bh->b_data, copy, len);
			mark_buffer_uptodate(bh, 1);
			mark_buffer_dirty(bh, 0);
			brelse(bh);
		}
	}
	if (err) {
		vol_lock(s);
		u26_file_truncate(&n->f, &s->rw.sp, bs, 0);
		n->f.n = 0;
		n->inicb = 1;
		vol_unlock(s);
	}
	kfree(copy);
	mark_inode_dirty(in);
	return err;
}

/* write(2): block by block through the buffer cache, the page cache kept the same (as 2.0's ext2) */
static int udf26_file_write(struct inode *in, struct file *file, const char *buf, int count)
{
	struct super_block *sb = in->i_sb;
	u32 bs = sb->s_blocksize, bits = sb->s_blocksize_bits;
	int written = 0;
	long pos;
	int err;

	if (!SBI(sb)->writable)
		return -EROFS;
	if (NI(in)->node.readonly)
		return -EOPNOTSUPP;
	pos = file->f_flags & O_APPEND ? in->i_size : file->f_pos;
	if (pos < 0)
		return -EINVAL;
	if (pos >= 0x7FFFFFFF)                  /* (the size of a file is an off_t here) */
		return -EFBIG;
	if (count > 0x7FFFFFFF - pos)
		count = 0x7FFFFFFF - pos;
	if (!count)
		return 0;
	if ((err = unembed(in)))
		return err;
	while (count) {
		u32 off = (u32)pos & (bs - 1), c = min_t(u32, bs - off, count), left;
		struct buffer_head *bh;
		int fresh;
		u64 blk;

		if ((err = map_block(in, (u32)(pos >> bits), 1, &blk, &fresh)))
			break;
		if (!(bh = block_for_write(in, blk, fresh, off == 0 && c == bs))) {
			err = -EIO;
			break;
		}
		left = copy_from_user(bh->b_data + off, buf, c);
		c -= left;
		if (c) {
			update_vm_cache(in, (unsigned long)pos, bh->b_data + off, c);
			mark_buffer_uptodate(bh, 1);
			mark_buffer_dirty(bh, 0);
		}
		brelse(bh);
		pos += c;
		buf += c;
		count -= c;
		written += c;
		if (pos > in->i_size)
			in->i_size = (off_t)pos;
		if (left) {
			err = -EFAULT;
			break;
		}
	}
	if (written) {
		file->f_pos = pos;
		in->i_mtime = in->i_ctime = CURRENT_TIME;
		sb->s_dirt = 1;
		mark_inode_dirty(in);
		if (file->f_flags & O_SYNC)
			node_fsync(in, file);
	}
	return written ? written : err;
}

/* Blocks past the size given back, the last one's tail zeroed (the size is set already) */
static void udf26_truncate(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	u32 bs = in->i_sb->s_blocksize, tail = (u32)in->i_size & (bs - 1);
	u64 blk;
	int err;

	if (!S_ISREG(in->i_mode) || !s->writable || ni->node.readonly || ni->node.inicb)
		return;
	if (tail && !map_block(in, (u32)(in->i_size >> in->i_sb->s_blocksize_bits), 0, &blk, NULL) && blk) {
		struct buffer_head *bh = block_for_write(in, blk, 0, 0);

		if (bh) {
			memset(bh->b_data + tail, 0, bs - tail);
			mark_buffer_dirty(bh, 0);
			brelse(bh);
		}
	}
	vol_lock(s);
	err = node_room(ni, 2);
	if (!err)
		err = u26_file_truncate(&ni->node.f, &s->rw.sp, bs, in->i_size);
	in->i_blocks = (unsigned long)u26_file_recorded(&ni->node.f) << (in->i_sb->s_blocksize_bits - 9);
	vol_unlock(s);
	if (err)
		printk(KERN_ERR "udf26: cannot set the size of file %u:%u (%d)\n", ni->node.pref, ni->node.lbn, err);
	in->i_mtime = in->i_ctime = CURRENT_TIME;
	in->i_sb->s_dirt = 1;
	mark_inode_dirty(in);
}

/* super_operations.notify_change */
int node_setattr(struct inode *in, struct iattr *attr)
{
	int err = inode_change_ok(in, attr);

	if (!err && attr->ia_valid & ATTR_SIZE && attr->ia_size != in->i_size) {
		if (!S_ISREG(in->i_mode))
			err = -EINVAL;
		else if (NI(in)->node.readonly)
			err = -EOPNOTSUPP;
		else
			err = unembed(in);
	}
	if (!err)
		inode_setattr(in, attr);
	return err;
}

/* The file's entry and the volume's changed structures, with every block, to the medium */
int node_fsync(struct inode *in, struct file *file)
{
	node_write(in);
	return vol_flush(in->i_sb);
}

static struct file_operations file_ops = {
	read:   generic_file_read,
	write:  udf26_file_write,
	mmap:   generic_file_mmap,      /* (no writepage: a shared mapping cannot be written) */
	fsync:  node_fsync,
};

static struct inode_operations file_iops = {
	default_file_ops: &file_ops,
	readpage:       udf26_readpage,
	bmap:           udf26_bmap,
	truncate:       udf26_truncate,
};

/* (2.0: these two give back the inodes they are handed) */
static int udf26_readlink(struct inode *in, char *buf, int len)
{
	const char *link = NI(in)->link;
	int n = strlen(link);

	if (n > len)
		n = len;
	memcpy_tofs(buf, link, n);
	iput(in);
	return n;
}

static int udf26_follow_link(struct inode *dir, struct inode *in, int flag, int mode, struct inode **res)
{
	int err;

	*res = NULL;
	if (!dir) {
		dir = current->fs->root;
		dir->i_count++;
	}
	if (!in) {
		iput(dir);
		return -ENOENT;
	}
	if (!S_ISLNK(in->i_mode)) {
		iput(dir);
		*res = in;
		return 0;
	}
	if (current->link_count > 5) {
		iput(dir);
		iput(in);
		return -ELOOP;
	}
	current->link_count++;
	err = open_namei(NI(in)->link, flag, mode, res, dir);   /* (it gives dir back) */
	current->link_count--;
	iput(in);
	return err;
}

static struct inode_operations symlink_iops = {
	readlink:       udf26_readlink,
	follow_link:    udf26_follow_link,
};

/* The whole contents of a small file (directory, symbolic link) */
int node_contents(struct inode *in, u8 **out)
{
	struct sbinfo *s = SBI(in->i_sb);
	u32 bs = in->i_sb->s_blocksize, cap;
	u8 *d;
	int err;

	if (in->i_size > (64 << 20))
		return -EFBIG;
	vol_lock(s);
	cap = ((u32)in->i_size + bs) & ~(bs - 1);
	d = big_alloc(cap, GFP_NOFS);
	err = d ? u26_dir_load(&s->vol, &s->io, &NI(in)->node, d, cap) : -ENOMEM;
	vol_unlock(s);
	if (err) {
		big_free(d);
		return err;
	}
	*out = d;
	return 0;
}
