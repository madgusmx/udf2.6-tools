/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * inode.c - udf26 for Linux 2.4: file entries, block mapping, file contents
 * (through the page cache), symbolic links.
 */
#include "udf26l24.h"

struct where {                                  /* what iget4 hands to node_read */
	u16 pref;
	u32 lbn;
};

static unsigned long node_ino(struct super_block *sb, u16 pref, u32 lbn)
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
static struct file_operations file_ops;

static void set_ops(struct inode *in)
{
	in->i_blksize = PAGE_CACHE_SIZE;
	if (S_ISDIR(in->i_mode)) {
		in->i_op = &udf26_dir_iops;
		in->i_fop = &udf26_dir_ops;
	} else if (S_ISLNK(in->i_mode)) {
		in->i_op = &symlink_iops;
	} else if (S_ISREG(in->i_mode)) {
		in->i_op = &file_iops;
		in->i_fop = &file_ops;
		in->i_mapping->a_ops = &udf26_aops;
	}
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
		init_special_inode(in, S_IFBLK | mode, 0);
		break;
	case U26_FT_CHARDEV:
		init_special_inode(in, S_IFCHR | mode, 0);
		break;
	case U26_FT_FIFO:
		init_special_inode(in, S_IFIFO | mode, 0);
		break;
	case U26_FT_SOCKET:
		init_special_inode(in, S_IFSOCK | mode, 0);
		break;
	default:
		in->i_mode = S_IFREG | mode;
		break;
	}
	set_ops(in);
	return 0;
}

/* super_operations.read_inode2 */
void node_read(struct inode *in, void *which)
{
	struct super_block *sb = in->i_sb;
	struct where *w = which;
	struct buffer_head *bh = NULL;
	struct u26_fe fe;
	int err = -EIO;
	u64 blk;

	in->u.generic_ip = w ? big_alloc(sizeof(struct ninfo), GFP_KERNEL) : NULL;
	if (in->u.generic_ip && !vol_map(sb, w->pref, w->lbn, &blk) && (bh = vol_bread(sb, blk))) {
		err = u26_parse_fe((u8 *)bh->b_data, sb->s_blocksize, w->lbn, &fe);
		if (err)
			printk(KERN_ERR "udf26: bad file entry at %u:%u\n", w->pref, w->lbn);
		else
			err = fill(in, (u8 *)bh->b_data, &fe, w->pref, w->lbn);
	}
	if (bh)
		brelse(bh);
	if (err)
		make_bad_inode(in);
}

struct inode *node_iget(struct super_block *sb, u16 pref, u32 lbn)
{
	struct where w;
	struct inode *in;

	w.pref = pref;
	w.lbn = lbn;
	in = iget4(sb, node_ino(sb, pref, lbn), NULL, &w);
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
	struct inode *in = new_inode(sb);
	struct ninfo *ni;
	u32 lbn, got;
	int err = -ENOMEM;

	if (!in)
		return ERR_PTR(-ENOMEM);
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
	make_bad_inode(in);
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

#ifndef U26_PAGE_DIRTY
static int udf26_writepage(struct page *page);

/* The pages that writepage() left for later: dirty, but not in the list of
 * dirty ones, that a sync goes through */
static void write_postponed(struct inode *in)
{
	struct address_space *m = in->i_mapping;
	unsigned long i, n = (unsigned long)((in->i_size + PAGE_CACHE_SIZE - 1) >> PAGE_CACHE_SHIFT);

	NI(in)->postponed = 0;
	for (i = 0; i < n; i++) {
		struct page *page = find_get_page(m, i);

		if (!page)
			continue;
		if (PageDirty(page)) {
			lock_page(page);
			if (page->mapping == m && PageDirty(page)) {
				ClearPageDirty(page);
				udf26_writepage(page);
			} else {
				UnlockPage(page);
			}
			wait_on_page(page);
		}
		page_cache_release(page);
	}
}
#endif

void node_write(struct inode *in, int wait)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	int err;

	if (!s->writable || !ni || is_bad_inode(in) || ni->node.readonly)
		return;
#ifndef U26_PAGE_DIRTY
	if (ni->postponed && s->owner != current)
		write_postponed(in);
#endif
	vol_lock(s);
	node_from_vfs(in);
	err = u26_node_store(&s->vol, &s->io, &ni->node, s->scratch, 0);
	vol_unlock(s);
	in->i_sb->s_dirt = 1;
	if (err)
		printk(KERN_ERR "udf26: cannot write file entry %u:%u (%d)\n", ni->node.pref, ni->node.lbn, err);
}

/* The last link and the last user are gone: the blocks and the entry go back */
void node_delete(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);

	if (ni && !is_bad_inode(in) && s->writable && !ni->node.readonly) {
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
	clear_inode(in);
}

void node_clear(struct inode *in)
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

static int get_block(struct inode *in, long iblock, struct buffer_head *bh, int create)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	struct u26_node *n = &ni->node;
	struct u26_ext m;
	u32 lbn, got;
	u64 blk;
	int err = 0;

	if (iblock < 0)
		return -EFBIG;
	vol_lock(s);
	if (u26_file_map(&n->f, (u32)iblock, &m) && m.type == U26_EXT_RECORDED) {
		err = vol_map(in->i_sb, m.pref, m.lbn, &blk);
		if (!err && blk >> 32)
			err = -EFBIG;
		if (err) {
			static int told;

			if (told++ < 8)
				printk(KERN_WARNING "udf26: block %ld of inode %lu: partition %u, block %u: not mapped (%d)\n",
				       iblock, in->i_ino, m.pref, m.lbn, err);
			goto out;
		}
		bh->b_dev = s->dev;
		bh->b_blocknr = (unsigned long)blk;
		set_bit(BH_Mapped, &bh->b_state);
		goto out;
	}
	if (!create)
		goto out;                       /* a hole, or past the end: zeros */
	err = !s->writable ? -EROFS : n->readonly || n->inicb ? -EOPNOTSUPP : node_room(ni, 4);
	if (err)
		goto out;
	if ((err = u26_node_reserve(&s->vol, &s->io, n, 4)) ||
	    (err = u26_file_alloc(&n->f, &s->rw.sp, in->i_sb->s_blocksize, (u32)iblock, 1, &lbn, &got)) ||
	    (err = vol_map(in->i_sb, n->f.dpref, lbn, &blk)))
		goto dirty;
	bh->b_dev = s->dev;
	bh->b_blocknr = (unsigned long)blk;
	bh->b_state |= 1UL << BH_Mapped | 1UL << BH_New;
	in->i_blocks = (unsigned long)u26_file_recorded(&n->f) << (in->i_sb->s_blocksize_bits - 9);
dirty:
	vol_unlock(s);
	in->i_sb->s_dirt = 1;
	mark_inode_dirty(in);
	return err;
out:
	vol_unlock(s);
	return err;
}

/*
 * Embedded contents out to a block of their own, before the file is written
 * as blocks (the size changes only after this). They go through the file's
 * page 0, in pg if the caller has it locked.
 */
static int unembed(struct inode *in, struct page *pg)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct u26_node *n = &NI(in)->node;
	struct page *mine = NULL;
	unsigned len;
	char *p;
	int err = 0;

	if (!n->inicb)                          /* never embedded again */
		return 0;
	if (!pg || pg->index)
		pg = mine = grab_cache_page(in->i_mapping, 0);         /* (the volume is not locked here) */
	if (!pg)
		return -ENOMEM;
	vol_lock(s);
	if (!n->inicb) {
		vol_unlock(s);
		goto out;
	}
	len = (unsigned)in->i_size;
	p = kmap(pg);
	memcpy(p, n->idata, len);
	memset(p + len, 0, PAGE_CACHE_SIZE - len);
	flush_dcache_page(pg);
	SetPageUptodate(pg);
	n->inicb = 0;
	vol_unlock(s);
	kunmap(pg);
	if (len) {
		err = block_prepare_write(pg, 0, len, get_block);
		if (!err)
			err = generic_commit_write(NULL, pg, 0, len);
	}
	if (err) {
		vol_lock(s);
		u26_file_truncate(&n->f, &s->rw.sp, in->i_sb->s_blocksize, 0);
		n->f.n = 0;
		n->inicb = 1;
		vol_unlock(s);
	}
	mark_inode_dirty(in);
out:
	if (mine) {
		UnlockPage(mine);
		page_cache_release(mine);
	}
	return err;
}

static int udf26_readpage(struct file *f, struct page *page)
{
	struct inode *in = page->mapping->host;
	struct sbinfo *s = SBI(in->i_sb);
	struct u26_node *n = &NI(in)->node;

	if (n->inicb) {
		vol_lock(s);
		if (n->inicb) {
			unsigned len = page->index ? 0 : (unsigned)in->i_size;
			char *p = kmap(page);

			memcpy(p, n->idata, len);
			memset(p + len, 0, PAGE_CACHE_SIZE - len);
			kunmap(page);
			vol_unlock(s);
			flush_dcache_page(page);
			SetPageUptodate(page);
			UnlockPage(page);
			return 0;
		}
		vol_unlock(s);
	}
	return block_read_full_page(page, get_block);
}

static int udf26_writepage(struct page *page)
{
	if (SBI(page->mapping->host->i_sb)->owner == current) {
		/* memory is short while we change the volume: not now */
#ifdef U26_PAGE_DIRTY
		set_page_dirty(page);
#else
		SetPageDirty(page);
		NI(page->mapping->host)->postponed = 1;
		mark_inode_dirty(page->mapping->host);
#endif
		UnlockPage(page);
		return 0;
	}
	return block_write_full_page(page, get_block);
}

static int udf26_prepare_write(struct file *file, struct page *page, unsigned from, unsigned to)
{
	struct inode *in = page->mapping->host;
	int err;

	if (NI(in)->node.readonly)
		return -EOPNOTSUPP;
	if ((err = unembed(in, page)))
		return err;
	return block_prepare_write(page, from, to, get_block);
}

static int udf26_bmap(struct address_space *m, long block)
{
	return generic_block_bmap(m, block, get_block);
}

struct address_space_operations udf26_aops = {
	readpage:       udf26_readpage,
	writepage:      udf26_writepage,
	sync_page:      block_sync_page,
	prepare_write:  udf26_prepare_write,
	commit_write:   generic_commit_write,
	bmap:           udf26_bmap,
};

/* Blocks past the size given back, or a hole up to it (the size and the page cache are done) */
static void udf26_truncate(struct inode *in)
{
	struct sbinfo *s = SBI(in->i_sb);
	struct ninfo *ni = NI(in);
	int err;

	if (!S_ISREG(in->i_mode) || !s->writable || ni->node.readonly || ni->node.inicb)
		return;
	block_truncate_page(in->i_mapping, in->i_size, get_block);
	vol_lock(s);
	err = node_room(ni, 2);
	if (!err)
		err = u26_file_truncate(&ni->node.f, &s->rw.sp, in->i_sb->s_blocksize, in->i_size);
	in->i_blocks = (unsigned long)u26_file_recorded(&ni->node.f) << (in->i_sb->s_blocksize_bits - 9);
	vol_unlock(s);
	if (err)
		printk(KERN_ERR "udf26: cannot set the size of file %u:%u (%d)\n", ni->node.pref, ni->node.lbn, err);
	in->i_mtime = in->i_ctime = CURRENT_TIME;
	in->i_sb->s_dirt = 1;
	mark_inode_dirty(in);
}

int node_setattr(struct dentry *de, struct iattr *attr)
{
	struct inode *in = de->d_inode;
	int err = inode_change_ok(in, attr);

	if (!err && attr->ia_valid & ATTR_SIZE && attr->ia_size != in->i_size) {
		if (!S_ISREG(in->i_mode))
			err = -EINVAL;
		else if (NI(in)->node.readonly)
			err = -EOPNOTSUPP;
		else
			err = unembed(in, NULL);
	}
	return err ? err : inode_setattr(in, attr);
}

/* The file's data, its entry, and the volume's changed structures to the medium */
int node_fsync(struct file *file, struct dentry *de, int datasync)
{
	struct inode *in = de->d_inode;
	int err = 0, e;

	if (S_ISREG(in->i_mode)) {
		filemap_fdatasync(in->i_mapping);
		filemap_fdatawait(in->i_mapping);
	}
	write_inode_now(in, 1);
	e = vol_flush(in->i_sb);
	return err ? err : e;
}

/* A shared mapping that can be written: the contents leave the entry now */
static int udf26_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *in = file->f_dentry->d_inode;
	int err;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYWRITE)) == (VM_SHARED | VM_MAYWRITE)) {
		if (NI(in)->node.readonly)
			return -EOPNOTSUPP;
		if ((err = unembed(in, NULL)))
			return err;
	}
	return generic_file_mmap(file, vma);
}

static struct file_operations file_ops = {
	llseek:         generic_file_llseek,
	read:           generic_file_read,
	write:          generic_file_write,
	mmap:           udf26_mmap,
	open:           generic_file_open,
	fsync:          node_fsync,
};

static struct inode_operations file_iops = {
	truncate:       udf26_truncate,
	setattr:        node_setattr,
};

static int udf26_readlink(struct dentry *de, char *buf, int len)
{
	return vfs_readlink(de, buf, len, NI(de->d_inode)->link);
}

static int udf26_follow_link(struct dentry *de, struct nameidata *nd)
{
	return vfs_follow_link(nd, NI(de->d_inode)->link);
}

static struct inode_operations symlink_iops = {
	readlink:       udf26_readlink,
	follow_link:    udf26_follow_link,
	setattr:        node_setattr,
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
