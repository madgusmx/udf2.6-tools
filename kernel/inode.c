// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * inode.c - udf26 glue for Linux: file entries, block mapping, file
 * contents (read and written through the page cache), symbolic links.
 * The on-disk format and the allocation are the portable core's.
 *
 * Locking: sbi->lock covers every change of the volume and every look at a
 * node's extents (they are reallocated as they grow).
 */
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/writeback.h>
#include "udf26.h"

static struct timespec64 udf_time(s64 s, long ns)
{
	return (struct timespec64){ .tv_sec = s, .tv_nsec = ns };
}

int udf26_ext_room(struct udf26_inode_info *ui, u32 more)
{
	struct u26_file *f = &ui->node.f;
	struct u26_ext *n;
	u32 cap;

	if (f->n + more <= f->cap)
		return 0;
	cap = max_t(u32, f->cap * 2, f->n + more + 8);
	n = kcalloc(cap, sizeof(*n), GFP_NOFS);
	if (!n)
		return -ENOMEM;
	if (f->n)
		memcpy(n, f->ext, f->n * sizeof(*n));
	kfree(f->ext);
	f->ext = n;
	f->cap = cap;
	return 0;
}

static int add_ext(void *ctx, const struct u26_ext *e)
{
	struct udf26_inode_info *ui = ctx;
	int err = udf26_ext_room(ui, 1);

	if (err)
		return err;
	ui->node.f.ext[ui->node.f.n++] = *e;
	return 0;
}

/* The allocation descriptors of an entry, following allocation extent
 * descriptors (their blocks are kept, to be rewritten in place). */
static int load_extents(struct super_block *sb, struct udf26_inode_info *ui, const u8 *b, u32 off, u32 len,
			int adtype)
{
	struct buffer_head *bh = NULL;
	struct u26_ext next;
	int r, depth = 0;

	while ((r = u26_parse_ads(b, off, len, adtype, ui->node.pref, sb->s_blocksize, add_ext, ui, &next)) == 1) {
		sector_t blk;
		brelse(bh);
		bh = NULL;
		if (++depth > 4096 || udf26_map(sb, next.pref, next.lbn, &blk))
			return -EIO;
		if ((r = u26_node_aed_push(&UDF26_SB(sb)->io, &ui->node, next.lbn)) < 0)
			return r;
		bh = sb_bread(sb, blk);
		if (!bh)
			return -EIO;
		b = (u8 *)bh->b_data;
		if ((r = u26_aed(b, sb->s_blocksize, next.lbn, &off, &len)) < 0)
			break;
	}
	brelse(bh);
	return r;
}

static int load_symlink(struct inode *in)
{
	u8 *d;
	char *p;
	int n, err = udf26_read_contents(in, &d);

	if (err)
		return err;
	p = kmalloc(PATH_MAX, GFP_KERNEL);
	n = p ? u26_symlink(d, in->i_size, p, PATH_MAX) : -ENOMEM;
	kvfree(d);
	if (n < 0) {
		kfree(p);
		return n;
	}
	u26_link(in) = p;
	in->i_size = n;                 /* what readlink returns */
	return 0;
}

void udf26_set_ops(struct inode *in)
{
	switch (UDF26_I(in)->node.ftype) {
	case U26_FT_DIR:
	case U26_FT_STREAMDIR:
		in->i_op = U26_OPS(&udf26_dir_iops);
		in->i_fop = U26_FOPS(&udf26_dir_ops);
		in->i_mapping->a_ops = U26_FOPS(&udf26_aops);
		break;
	case U26_FT_SYMLINK:
		in->i_op = U26_OPS(&udf26_symlink_iops);
		in->i_mapping->a_ops = U26_FOPS(&udf26_aops);
		break;
	case U26_FT_BLOCKDEV:
	case U26_FT_CHARDEV:
	case U26_FT_FIFO:
	case U26_FT_SOCKET:
		break;
	default:
		in->i_op = U26_OPS(&udf26_file_iops);
		in->i_fop = U26_FOPS(&udf26_file_ops);
		in->i_mapping->a_ops = U26_FOPS(&udf26_aops);
		break;
	}
}

static int fill_inode(struct inode *in, const u8 *b, const struct u26_fe *fe, u16 pref, u32 lbn)
{
	struct super_block *sb = in->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	struct u26_node *n = &ui->node;
	umode_t mode = u26_mode_bits(fe->perms, fe->icbflags);
	int err;

	u26_node_meta(&sbi->vol, n, b, fe, pref, lbn);
	n->f.dpref = (fe->ftype == U26_FT_DIR || fe->ftype == U26_FT_STREAMDIR) ? pref : sbi->data_pref;
	in->i_size = fe->size;
	in->i_blocks = fe->blocks << (sb->s_blocksize_bits - 9);
	/* on disk a directory counts the entries naming it, not "." */
	set_nlink(in, max_t(u16, fe->links, 1) + (fe->ftype == U26_FT_DIR ? 1 : 0));
	in->i_uid = fe->uid == 0xFFFFFFFF ? sbi->uid : make_kuid(&init_user_ns, fe->uid);
	in->i_gid = fe->gid == 0xFFFFFFFF ? sbi->gid : make_kgid(&init_user_ns, fe->gid);
	inode_set_atime_to_ts(in, udf_time(n->atime, n->atime_ns));
	inode_set_mtime_to_ts(in, udf_time(n->mtime, n->mtime_ns));
	inode_set_ctime_to_ts(in, udf_time(n->ctime, n->ctime_ns));

	n->idata = kzalloc(sb->s_blocksize, GFP_KERNEL);
	if (!n->idata)
		return -ENOMEM;
	if (n->inicb)
		memcpy(n->idata, b + fe->ad_off, fe->size);
	else if ((err = load_extents(sb, ui, b, fe->ad_off, fe->ad_len, fe->adtype)) < 0)
		return err;

	switch (fe->ftype) {
	case U26_FT_DIR:
	case U26_FT_STREAMDIR:
		in->i_mode = S_IFDIR | mode;
		break;
	case U26_FT_SYMLINK:
		in->i_mode = S_IFLNK | 0777;
		udf26_set_ops(in);
		return load_symlink(in);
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
	udf26_set_ops(in);
	return 0;
}

struct inode *udf26_iget(struct super_block *sb, u16 pref, u32 lbn)
{
	struct inode *in = iget_locked(sb, udf26_ino(sb, pref, lbn));
	struct buffer_head *bh;
	struct u26_fe fe;
	sector_t blk;
	int err;

	if (!in)
		return ERR_PTR(-ENOMEM);
	if (!u26_inode_is_new(in))
		return in;
	err = udf26_map(sb, pref, lbn, &blk);
	if (err)
		goto fail;
	err = -EIO;
	bh = sb_bread(sb, blk);
	if (!bh)
		goto fail;
	err = u26_parse_fe((u8 *)bh->b_data, sb->s_blocksize, lbn, &fe);
	if (err)
		pr_err("udf26: bad file entry at %u:%u\n", pref, lbn);
	else
		err = fill_inode(in, (u8 *)bh->b_data, &fe, pref, lbn);
	brelse(bh);
	if (err)
		goto fail;
	unlock_new_inode(in);
	return in;
fail:
	iget_failed(in);
	return ERR_PTR(udf26_errno(err));
}

/* A new entry next to its directory's (sbi->lock not held). */
struct inode *udf26_new_inode(struct inode *dir, umode_t mode, u8 ftype)
{
	struct super_block *sb = dir->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct u26_node *dn = &UDF26_I(dir)->node, *n;
	struct inode *in;
	u32 lbn, got;
	int err;

	in = new_inode(sb);
	if (!in)
		return ERR_PTR(-ENOMEM);
	n = &UDF26_I(in)->node;
	n->idata = kzalloc(sb->s_blocksize, GFP_NOFS);
	n->f.ext = kcalloc(8, sizeof(*n->f.ext), GFP_NOFS);
	if (!n->idata || !n->f.ext) {
		iput(in);
		return ERR_PTR(-ENOMEM);
	}
	n->f.cap = 8;
	u26_init_owner(in, dir, mode);
	simple_inode_init_ts(in);

	mutex_lock(&sbi->lock);
	err = u26_space_alloc(&sbi->rw.sp, sbi->fe_pref, dn->lbn, 1, &lbn, &got);
	if (err) {
		mutex_unlock(&sbi->lock);
		make_bad_inode(in);
		iput(in);
		return ERR_PTR(udf26_errno(err));
	}
	n->lbn = lbn;
	n->pref = sbi->fe_pref;
	n->efe = dn->efe;
	n->tagver = dn->tagver;
	n->ftype = ftype;
	n->unique = u26_rw_unique(&sbi->rw);
	n->parent_lbn = dn->lbn;
	n->parent_pref = dn->pref;
	n->f.dpref = ftype == U26_FT_DIR ? sbi->fe_pref : sbi->data_pref;
	n->f.goal = lbn;
	n->f.n = 0;
	n->links = 1;
	if (ftype == U26_FT_DIR) {
		/* contents: the parent entry, embedded */
		n->inicb = 1;
		n->f.size = u26_put_fid(n->idata, n->tagver, lbn, U26_FIDC_DIRECTORY | U26_FIDC_PARENT, NULL, 0,
					dn->lbn, dn->pref, (u32)dn->unique, sb->s_blocksize);
		set_nlink(in, 2);
		sbi->rw.lv.ndirs++;
	} else {
		n->inicb = ftype == U26_FT_SYMLINK;
		n->f.size = 0;
		sbi->rw.lv.nfiles++;
	}
	in->i_ino = udf26_ino(sb, n->pref, lbn);
	in->i_size = n->f.size;
	in->i_blocks = 0;
	udf26_node_from_vfs(in);
	err = u26_node_store(&sbi->vol, &sbi->io, n, sbi->scratch, 1);
	mutex_unlock(&sbi->lock);
	if (err) {
		make_bad_inode(in);
		iput(in);
		return ERR_PTR(udf26_errno(err));
	}
	udf26_set_ops(in);
	if (insert_inode_locked(in) < 0) {
		make_bad_inode(in);
		iput(in);
		return ERR_PTR(-EIO);
	}
	return in;
}

/* The VFS's view of an inode into its node (sizes, owner, mode, links, times). */
void udf26_node_from_vfs(struct inode *in)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;
	struct timespec64 t;

	n->sp = sbi->writable ? &sbi->rw.sp : NULL;
	n->uid = i_uid_read(in);
	n->gid = i_gid_read(in);
	u26_mode_to_perms(in->i_mode & 07777, &n->perms, &n->icbflags);
	n->links = (u16)(S_ISDIR(in->i_mode) ? max_t(unsigned, in->i_nlink, 2) - 1 : in->i_nlink);
	if (!S_ISLNK(in->i_mode))
		n->f.size = in->i_size;
	t = inode_get_atime(in);
	n->atime = t.tv_sec;
	n->atime_ns = t.tv_nsec;
	t = inode_get_mtime(in);
	n->mtime = t.tv_sec;
	n->mtime_ns = t.tv_nsec;
	t = inode_get_ctime(in);
	n->ctime = t.tv_sec;
	n->ctime_ns = t.tv_nsec;
}

int udf26_write_inode(struct inode *in, struct writeback_control *wbc)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;
	int err;

	if (!sbi->writable || n->readonly)
		return 0;
	mutex_lock(&sbi->lock);
	udf26_node_from_vfs(in);
	err = u26_node_store(&sbi->vol, &sbi->io, n, sbi->scratch, 0);
	mutex_unlock(&sbi->lock);
	if (err)
		pr_err("udf26: cannot write file entry %u:%u (%d)\n", n->pref, n->lbn, err);
	return udf26_errno(err);
}

void udf26_evict_inode(struct inode *in)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;

	truncate_inode_pages_final(&in->i_data);
	if (!in->i_nlink && !is_bad_inode(in) && sbi->writable && !n->readonly) {
		/* the last link is gone: the blocks and the entry go back */
		mutex_lock(&sbi->lock);
		n->sp = &sbi->rw.sp;
		u26_node_free_space(n, in->i_sb->s_blocksize);
		if (S_ISDIR(in->i_mode)) {
			if (sbi->rw.lv.ndirs)
				sbi->rw.lv.ndirs--;
		} else if (sbi->rw.lv.nfiles) {
			sbi->rw.lv.nfiles--;
		}
		mutex_unlock(&sbi->lock);
	}
	clear_inode(in);
}

static int udf26_get_block(struct inode *in, sector_t iblock, struct buffer_head *bh, int create)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	struct u26_node *n = &ui->node;
	struct u26_ext m;
	unsigned bits = in->i_sb->s_blocksize_bits;
	u32 lbn, got;
	sector_t blk;
	int err = 0;

	if (iblock >> 32)
		return -EFBIG;
	mutex_lock(&sbi->lock);
	if (u26_file_map(&n->f, (u32)iblock, &m) && m.type == U26_EXT_RECORDED) {
		err = udf26_map(in->i_sb, m.pref, m.lbn, &blk);
		if (!err) {
			map_bh(bh, in->i_sb, blk);
			bh->b_size = min_t(u64, bh->b_size, (u64)m.len << bits);
		}
		goto out;
	}
	if (!create)
		goto out;                   /* a hole, or past the end: zeros */
	if (!sbi->writable) {
		err = -EROFS;
		goto out;
	}
	if (n->readonly || n->inicb) {
		err = -EOPNOTSUPP;
		goto out;
	}
	if ((err = udf26_ext_room(ui, 4)))
		goto out;
	got = n->naed;
	err = u26_node_reserve(&sbi->vol, &sbi->io, n, 4);
	if (n->naed != got)
		mark_inode_dirty(in);
	if (err)
		goto out;
	err = u26_file_alloc(&n->f, &sbi->rw.sp, in->i_sb->s_blocksize, (u32)iblock,
			     max_t(u32, 1, bh->b_size >> bits), &lbn, &got);
	if (err)
		goto out;
	err = udf26_map(in->i_sb, n->f.dpref, lbn, &blk);
	if (err)
		goto out;
	map_bh(bh, in->i_sb, blk);
	bh->b_size = (size_t)min_t(u64, bh->b_size, (u64)got << bits);
	set_buffer_new(bh);
	in->i_blocks = u26_file_recorded(&n->f) << (bits - 9);
	mutex_unlock(&sbi->lock);
	mark_inode_dirty(in);
	return 0;
out:
	mutex_unlock(&sbi->lock);
	return udf26_errno(err);
}

/* The first page of the file's cache, locked (its only one while embedded) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
typedef struct folio *u26_page0;
static u26_page0 page0_lock(struct address_space *m)
{
	struct folio *f = __filemap_get_folio(m, 0, FGP_LOCK | FGP_ACCESSED | FGP_CREAT, mapping_gfp_mask(m));

	return IS_ERR(f) ? NULL : f;
}
static void page0_dirty(u26_page0 f, const u8 *d, size_t len)
{
	if (!folio_test_uptodate(f)) {
		void *p = kmap_local_folio(f, 0);

		memcpy(p, d, len);
		memset(p + len, 0, PAGE_SIZE - len);
		kunmap_local(p);
		if (folio_size(f) > PAGE_SIZE)
			folio_zero_range(f, PAGE_SIZE, folio_size(f) - PAGE_SIZE);
		flush_dcache_folio(f);
		folio_mark_uptodate(f);
	}
	folio_mark_dirty(f);
}
static void page0_unlock(u26_page0 f)
{
	folio_unlock(f);
	folio_put(f);
}
#else
typedef struct page *u26_page0;
static u26_page0 page0_lock(struct address_space *m)
{
	return find_or_create_page(m, 0, mapping_gfp_mask(m));
}
static void page0_dirty(u26_page0 pg, const u8 *d, size_t len)
{
	if (!PageUptodate(pg)) {
		void *p = kmap_atomic(pg);

		memcpy(p, d, len);
		memset(p + len, 0, PAGE_SIZE - len);
		kunmap_atomic(p);
		flush_dcache_page(pg);
		SetPageUptodate(pg);
	}
	set_page_dirty(pg);
}
static void page0_unlock(u26_page0 pg)
{
	unlock_page(pg);
	put_page(pg);
}
#endif

/*
 * Embedded contents out to a block of their own, before the file is written
 * as blocks (i_rwsem held, or from mmap: the size changes only after this).
 * They go through the file's own page cache, as any other write: in the
 * device's they would be a second copy of the block, not seen by a read of
 * the file and written over it at some moment.
 */
static int unembed(struct inode *in)
{
	struct super_block *sb = in->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	struct u26_node *n = &ui->node;
	u26_page0 pg;
	u32 lbn, got;
	sector_t blk;
	int err = 0;

	if (!READ_ONCE(n->inicb))               /* never embedded again */
		return 0;
	pg = page0_lock(in->i_mapping);         /* the page, then sbi->lock: as reading it does */
	if (!pg)
		return -ENOMEM;
	mutex_lock(&sbi->lock);
	if (!n->inicb)
		goto out;
	if (in->i_size) {
		if ((err = udf26_ext_room(ui, 4)) ||
		    (err = u26_file_alloc(&n->f, &sbi->rw.sp, sb->s_blocksize, 0, 1, &lbn, &got)) ||
		    (err = udf26_map(sb, n->f.dpref, lbn, &blk)))
			goto out;
		clean_bdev_aliases(sb->s_bdev, blk, 1);     /* what was there before */
		page0_dirty(pg, n->idata, in->i_size);
	}
	n->inicb = 0;
	in->i_blocks = u26_file_recorded(&n->f) << (sb->s_blocksize_bits - 9);
out:
	mutex_unlock(&sbi->lock);
	page0_unlock(pg);
	if (!err)
		mark_inode_dirty(in);
	return udf26_errno(err);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
static int udf26_read_folio(struct file *f, struct folio *folio)
{
	struct inode *in = folio->mapping->host;
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;

	mutex_lock(&sbi->lock);
	if (n->inicb) {
		size_t len = folio_pos(folio) == 0 ? min_t(loff_t, in->i_size, folio_size(folio)) : 0;
		void *p = kmap_local_folio(folio, 0);
		memcpy(p, n->idata, len);
		memset(p + len, 0, folio_size(folio) - len);
		kunmap_local(p);
		mutex_unlock(&sbi->lock);
		folio_mark_uptodate(folio);
		folio_unlock(folio);
		return 0;
	}
	mutex_unlock(&sbi->lock);
	return block_read_full_folio(folio, udf26_get_block);
}
#else
static int udf26_readpage(struct file *f, struct page *page)
{
	struct inode *in = page->mapping->host;
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;

	mutex_lock(&sbi->lock);
	if (n->inicb) {
		size_t len = page->index == 0 ? min_t(loff_t, in->i_size, PAGE_SIZE) : 0;
		void *p = kmap_atomic(page);

		memcpy(p, n->idata, len);
		memset(p + len, 0, PAGE_SIZE - len);
		kunmap_atomic(p);
		mutex_unlock(&sbi->lock);
		flush_dcache_page(page);
		SetPageUptodate(page);
		unlock_page(page);
		return 0;
	}
	mutex_unlock(&sbi->lock);
	return block_read_full_page(page, udf26_get_block);
}
#endif

#ifdef U26_READAHEAD
static void udf26_readahead(struct readahead_control *rac)
{
	if (UDF26_I(rac->mapping->host)->node.inicb)
		return;                     /* read_folio copies it */
	mpage_readahead(rac, udf26_get_block);
}
#else
static int udf26_readpages(struct file *file, struct address_space *m, struct list_head *pages, unsigned int n)
{
	if (UDF26_I(m->host)->node.inicb) {     /* readpage copies it */
		while (!list_empty(pages)) {    /* (old kernels panic if they get them back) */
			struct page *page = list_entry(pages->next, struct page, lru);

			list_del(&page->lru);
			put_page(page);
		}
		return 0;
	}
	return mpage_readpages(m, pages, n, udf26_get_block);
}
#endif

static int udf26_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	if (UDF26_I(mapping->host)->node.inicb)
		return 0;                   /* embedded: written with the entry */
	return mpage_writepages(mapping, wbc, udf26_get_block);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
/* what mpage_writepages calls for a page it cannot put in one request */
static int udf26_writepage(struct page *page, struct writeback_control *wbc)
{
	return block_write_full_page(page, udf26_get_block, wbc);
}
#endif

#ifndef U26_PREPARE_WRITE
/* blocks allocated for a write that failed, past the size: given back */
static void write_failed(struct inode *in, loff_t to)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);

	if (to <= in->i_size)
		return;
	truncate_pagecache(in, in->i_size);
	mutex_lock(&sbi->lock);
	u26_file_truncate(&UDF26_I(in)->node.f, &sbi->rw.sp, in->i_sb->s_blocksize, in->i_size);
	mutex_unlock(&sbi->lock);
}
#endif

#ifdef U26_PREPARE_WRITE
/* before 2.6.24: the page is there, locked */
static int udf26_prepare_write(struct file *file, struct page *page, unsigned int from, unsigned int to)
{
	struct inode *in = page->mapping->host;
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	int err;

	if (UDF26_I(in)->node.readonly)
		return -EOPNOTSUPP;
#ifndef U26_UNEMBED_FIRST
	if (READ_ONCE(UDF26_I(in)->node.inicb)) {
		unlock_page(page);              /* the contents go out through page 0, which may be this one */
		err = unembed(in);
		if (!err)
			return AOP_TRUNCATED_PAGE;      /* "ask again" */
		lock_page(page);
		return err;
	}
#endif
	err = block_prepare_write(page, from, to, udf26_get_block);
	if (err) {                              /* (the caller cuts the pages past the size) */
		mutex_lock(&sbi->lock);
		u26_file_truncate(&UDF26_I(in)->node.f, &sbi->rw.sp, in->i_sb->s_blocksize, in->i_size);
		mutex_unlock(&sbi->lock);
	}
	return err;
}
#else
static int udf26_write_begin(u26_wbfile *file, struct address_space *mapping, loff_t pos, unsigned len,
			     U26_WB_FLAGS u26_wbpage **foliop, void **fsdata)
{
	struct inode *in = mapping->host;
	int err;

	if (UDF26_I(in)->node.readonly)
		return -EOPNOTSUPP;
	if ((err = unembed(in)))
		return err;
	err = u26_block_write_begin(mapping, pos, len, flags, foliop, udf26_get_block);
	if (err)
		write_failed(in, pos + len);
	return err;
}
#endif

static sector_t udf26_bmap(struct address_space *m, sector_t block)
{
	return generic_block_bmap(m, block, udf26_get_block);
}

const struct address_space_operations udf26_aops = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
	.read_folio          = udf26_read_folio,
#else
	.readpage            = udf26_readpage,
#endif
#ifdef U26_READAHEAD
	.readahead           = udf26_readahead,
#else
	.readpages           = udf26_readpages,
#endif
	.writepages          = udf26_writepages,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
	.writepage           = udf26_writepage,
#endif
#ifndef U26_PREPARE_WRITE
	.write_begin         = udf26_write_begin,
	.write_end           = generic_write_end,
#else
	.prepare_write       = udf26_prepare_write,
	.commit_write        = generic_commit_write,
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	.dirty_folio         = block_dirty_folio,
	.invalidate_folio    = block_invalidate_folio,
#else
	.set_page_dirty      = __set_page_dirty_buffers,
	.invalidatepage      = block_invalidatepage,
#endif
#if defined(U26_NO_MIGRATEPAGE)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0)
	.migrate_folio       = buffer_migrate_folio,
#else
	.migratepage         = buffer_migrate_page,
#endif
#ifndef U26_NO_PARTIALLY_UPTODATE
	.is_partially_uptodate = block_is_partially_uptodate,
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
	.error_remove_folio  = generic_error_remove_folio,
#elif !defined(U26_NO_ERROR_REMOVE_PAGE)
	.error_remove_page   = generic_error_remove_page,
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 39)
	.sync_page           = block_sync_page,     /* who waits for a page starts what the queue holds back */
#endif
	.bmap                = udf26_bmap,
};

int udf26_setattr(U26_IDMAP_ARG struct dentry *de, struct iattr *attr)
{
	struct inode *in = d_inode(de);
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	int err = u26_setattr_prepare(idmap, de, attr);

	if (err)
		return err;
	if ((attr->ia_valid & ATTR_SIZE) && attr->ia_size != in->i_size) {
		if (!S_ISREG(in->i_mode))
			return -EINVAL;
		if (ui->node.readonly)
			return -EOPNOTSUPP;
		if ((err = unembed(in)))
			return err;
		if (attr->ia_size < in->i_size &&
		    (err = block_truncate_page(in->i_mapping, attr->ia_size, udf26_get_block)))
			return err;
		truncate_setsize(in, attr->ia_size);
		mutex_lock(&sbi->lock);
		err = udf26_ext_room(ui, 2);
		if (!err)
			err = u26_file_truncate(&ui->node.f, &sbi->rw.sp, in->i_sb->s_blocksize, attr->ia_size);
		in->i_blocks = u26_file_recorded(&ui->node.f) << (in->i_sb->s_blocksize_bits - 9);
		mutex_unlock(&sbi->lock);
		if (err)
			return udf26_errno(err);
		inode_set_mtime_to_ts(in, inode_set_ctime_current(in));
	}
	u26_setattr_copy(idmap, in, attr);
	mark_inode_dirty(in);
	return 0;
}

/*
 * The file's data, its entry, and the volume's changed metadata (the blocks
 * that say where the data is, the directories naming it) to the medium.
 */
int udf26_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *in = file_inode(file);
	struct block_device *bdev = in->i_sb->s_bdev;
	int err = file_write_and_wait_range(file, start, end), e;

	e = sync_inode_metadata(in, 1);
	if (!err)
		err = e;
	e = sync_blockdev(bdev);
	if (!err)
		err = e;
	e = u26_issue_flush(bdev);
	if (!err && e != -EOPNOTSUPP)
		err = e;
	return err;
}

#ifdef U26_FSYNC_DENTRY
int udf26_fsync_old(struct file *file, struct dentry *de, int datasync)
{
	return udf26_fsync(file, 0, LLONG_MAX, datasync);
}
#endif

/* A shared mapping that can be written: the pages go to blocks, so the
 * contents leave the entry now (unembed takes sbi->lock, as a page fault does). */
static int udf26_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *in = file_inode(file);
	int err;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYWRITE)) == (VM_SHARED | VM_MAYWRITE)) {
		if (UDF26_I(in)->node.readonly)
			return -EOPNOTSUPP;
		if ((err = unembed(in)))
			return err;
	}
	return generic_file_mmap(file, vma);
}

#ifdef U26_UNEMBED_FIRST
/* before 2.6.16: a page cannot be let go once it is given to be written */
static ssize_t udf26_write(struct file *file, const char __user *buf, size_t n, loff_t *pos)
{
	int err = UDF26_I(file_inode(file))->node.readonly ? -EOPNOTSUPP : unembed(file_inode(file));

	return err ? err : generic_file_write(file, buf, n, pos);
}
#endif

const struct file_operations udf26_file_ops = {
	.llseek       = generic_file_llseek,
#ifdef U26_SYNC_READ_WRITE
#ifdef U26_AIO_READ_WRITE
#ifdef U26_UNEMBED_FIRST
	.read         = generic_file_read,
	.write        = udf26_write,
#else
	.read         = do_sync_read,
	.write        = do_sync_write,
	.aio_read     = generic_file_aio_read,
	.aio_write    = generic_file_aio_write,
#endif
#else
	.read         = new_sync_read,
	.write        = new_sync_write,
#endif
#endif
#ifndef U26_AIO_READ_WRITE
	.read_iter    = generic_file_read_iter,
	.write_iter   = generic_file_write_iter,
#endif
	.mmap         = udf26_mmap,
	.fsync        = U26_FSYNC,
#ifndef U26_NO_SETLEASE
	.setlease     = generic_setlease,
#endif
#ifdef U26_SENDFILE
	.sendfile     = generic_file_sendfile,      /* what a loop device reads with */
#endif
#ifndef U26_NO_SPLICE
	.splice_read  = filemap_splice_read,
#ifdef U26_AIO_READ_WRITE
	.splice_write = generic_file_splice_write,
#else
	.splice_write = iter_file_splice_write,
#endif
#endif
};

/*
 * The times as they are kept, to the microsecond: these kernels do not round
 * to a granularity finer than a tick, and a file would show other times after
 * it is read again.
 */
#ifdef U26_GETATTR
int udf26_getattr(struct vfsmount *mnt, struct dentry *de, struct kstat *st)
{
	generic_fillattr(d_inode(de), st);
	st->atime.tv_nsec -= st->atime.tv_nsec % 1000;
	st->mtime.tv_nsec -= st->mtime.tv_nsec % 1000;
	st->ctime.tv_nsec -= st->ctime.tv_nsec % 1000;
	return 0;
}
#endif

const struct inode_operations udf26_file_iops = {
#ifdef U26_GETATTR
	.getattr = udf26_getattr,
#endif
	.setattr = udf26_setattr,
};

/* 4.5: get_link; from 4.2 on what is followed is returned, before put in the nameidata */
#ifdef U26_FOLLOW_LINK
#ifdef U26_VFS_LINK
static int udf26_readlink(struct dentry *de, char __user *buf, int len)
{
	return vfs_readlink(de, buf, len, u26_link(d_inode(de)));
}

static int udf26_follow_link(struct dentry *de, struct nameidata *nd)
{
	return vfs_follow_link(nd, u26_link(d_inode(de)));
}
#elif defined(U26_FOLLOW_LINK_INT)
static int udf26_follow_link(struct dentry *de, struct nameidata *nd)
{
	return nd_set_link(nd, u26_link(d_inode(de))), 0;
}
#elif defined(U26_NO_I_LINK)
static void *udf26_follow_link(struct dentry *de, struct nameidata *nd)
{
	nd_set_link(nd, u26_link(d_inode(de)));
	return NULL;
}
#else
#define udf26_follow_link simple_follow_link
#endif
#endif

const struct inode_operations udf26_symlink_iops = {
#ifdef U26_FOLLOW_LINK
	.follow_link = udf26_follow_link,
#else
	.get_link = simple_get_link,
#endif
#ifdef U26_VFS_LINK
	.readlink = udf26_readlink,
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 10, 0)
	.readlink = generic_readlink,   /* what readlink(2) does by itself later */
#endif
#ifdef U26_GETATTR
	.getattr  = udf26_getattr,
#endif
	.setattr  = udf26_setattr,
};

/* The whole contents of a small file (directory, symlink). */
int udf26_read_contents(struct inode *in, u8 **out)
{
	struct udf26_sb_info *sbi = UDF26_SB(in->i_sb);
	struct u26_node *n = &UDF26_I(in)->node;
	struct super_block *sb = in->i_sb;
	unsigned bs = sb->s_blocksize;
	loff_t size = in->i_size, o;
	u8 *d;

	if (size > (64 << 20))
		return -EFBIG;
	d = kvmalloc(size ? size : 1, GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	mutex_lock(&sbi->lock);
	if (n->inicb) {
		memcpy(d, n->idata, size);
		mutex_unlock(&sbi->lock);
		*out = d;
		return 0;
	}
	mutex_unlock(&sbi->lock);
	for (o = 0; o < size; o += bs) {
		struct buffer_head map = { .b_size = bs };
		struct buffer_head *bh;
		size_t len = min_t(loff_t, bs, size - o);
		int err = udf26_get_block(in, o >> sb->s_blocksize_bits, &map, 0);
		if (err) {
			kvfree(d);
			return err;
		}
		if (!buffer_mapped(&map)) {
			memset(d + o, 0, len);
			continue;
		}
		bh = sb_bread(sb, map.b_blocknr);
		if (!bh) {
			kvfree(d);
			return -EIO;
		}
		memcpy(d + o, bh->b_data, len);
		brelse(bh);
	}
	*out = d;
	return 0;
}
