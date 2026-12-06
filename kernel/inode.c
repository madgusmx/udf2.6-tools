// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * inode.c - udf26 glue for Linux 6.x: file entries, block mapping, file
 * contents, symbolic links. Parsing by the portable core.
 */
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include "udf26.h"

static struct timespec64 udf_time(const u8 *t)
{
	s64 s;
	long ns;
	u26_time(t, &s, &ns);
	return (struct timespec64){ .tv_sec = s, .tv_nsec = ns };
}

static int add_ext(void *ctx, const struct u26_ext *e)
{
	struct udf26_inode_info *ui = ctx;
	if (ui->next == ui->cap) {
		u32 cap = ui->cap ? ui->cap * 2 : 8;
		struct u26_ext *n = krealloc_array(ui->ext, cap, sizeof(*n), GFP_KERNEL);
		if (!n)
			return -ENOMEM;
		ui->ext = n;
		ui->cap = cap;
	}
	ui->ext[ui->next++] = *e;
	return 0;
}

/* The allocation descriptors of an entry, following allocation extent descriptors. */
static int load_extents(struct super_block *sb, struct udf26_inode_info *ui, const u8 *b, u32 off, u32 len)
{
	struct buffer_head *bh = NULL;
	struct u26_ext next;
	int r, depth = 0;

	while ((r = u26_parse_ads(b, off, len, ui->adtype, ui->pref, sb->s_blocksize, add_ext, ui, &next)) == 1) {
		sector_t blk;
		brelse(bh);
		bh = NULL;
		if (++depth > 4096 || udf26_map(sb, next.pref, next.lbn, &blk))
			return -EIO;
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
	in->i_link = p;
	in->i_size = n;                 /* what readlink returns */
	return 0;
}

static int fill_inode(struct inode *in, const u8 *b, const struct u26_fe *fe)
{
	struct super_block *sb = in->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	umode_t mode = u26_mode_bits(fe->perms, fe->icbflags);
	int err;

	ui->ftype = fe->ftype;
	ui->adtype = fe->adtype;
	in->i_size = fe->size;
	in->i_blocks = fe->blocks << (sb->s_blocksize_bits - 9);
	set_nlink(in, max_t(u16, fe->links, 1));
	in->i_uid = fe->uid == 0xFFFFFFFF ? sbi->uid : make_kuid(&init_user_ns, fe->uid);
	in->i_gid = fe->gid == 0xFFFFFFFF ? sbi->gid : make_kgid(&init_user_ns, fe->gid);
	inode_set_atime_to_ts(in, udf_time(fe->atime));
	inode_set_mtime_to_ts(in, udf_time(fe->mtime));
	inode_set_ctime_to_ts(in, udf_time(fe->ctime));

	if (fe->adtype == U26_AD_IN_ICB) {
		ui->idata = kmemdup(b + fe->ad_off, fe->size ? fe->size : 1, GFP_KERNEL);
		if (!ui->idata)
			return -ENOMEM;
	} else if ((err = load_extents(sb, ui, b, fe->ad_off, fe->ad_len)) < 0) {
		return err;
	}

	switch (fe->ftype) {
	case U26_FT_DIR:
	case U26_FT_STREAMDIR:
		in->i_mode = S_IFDIR | mode;
		in->i_op = &udf26_dir_iops;
		in->i_fop = &udf26_dir_ops;
		in->i_mapping->a_ops = &udf26_aops;
		break;
	case U26_FT_SYMLINK:
		in->i_mode = S_IFLNK | 0777;
		in->i_op = &udf26_symlink_iops;
		in->i_mapping->a_ops = &udf26_aops;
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
		in->i_fop = &udf26_file_ops;
		in->i_mapping->a_ops = &udf26_aops;
		break;
	}
	return 0;
}

struct inode *udf26_iget(struct super_block *sb, u16 pref, u32 lbn)
{
	struct inode *in = iget_locked(sb, udf26_ino(pref, lbn));
	struct buffer_head *bh;
	struct u26_fe fe;
	sector_t blk;
	int err;

	if (!in)
		return ERR_PTR(-ENOMEM);
	if (!(in->i_state & I_NEW))
		return in;
	UDF26_I(in)->pref = pref;
	UDF26_I(in)->lbn = lbn;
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
		err = fill_inode(in, (u8 *)bh->b_data, &fe);
	brelse(bh);
	if (err)
		goto fail;
	unlock_new_inode(in);
	return in;
fail:
	iget_failed(in);
	return ERR_PTR(err);
}

static int udf26_get_block(struct inode *in, sector_t iblock, struct buffer_head *bh, int create)
{
	struct udf26_inode_info *ui = UDF26_I(in);
	sector_t pos = 0;

	if (create)
		return -EROFS;
	for (u32 i = 0; i < ui->next; i++) {
		struct u26_ext *e = &ui->ext[i];
		if (iblock < pos + e->len) {
			sector_t blk;
			int err;
			if (e->type != U26_EXT_RECORDED)
				return 0;           /* not recorded: reads as zeros */
			err = udf26_map(in->i_sb, e->pref, e->lbn + (u32)(iblock - pos), &blk);
			if (err)
				return err;
			map_bh(bh, in->i_sb, blk);
			return 0;
		}
		pos += e->len;
	}
	return 0;                       /* past the extents: a hole */
}

static int udf26_read_folio(struct file *f, struct folio *folio)
{
	struct inode *in = folio->mapping->host;
	struct udf26_inode_info *ui = UDF26_I(in);

	if (ui->adtype == U26_AD_IN_ICB) {
		size_t n = folio_pos(folio) == 0 ? min_t(loff_t, in->i_size, folio_size(folio)) : 0;
		void *p = kmap_local_folio(folio, 0);
		memcpy(p, ui->idata, n);
		memset(p + n, 0, folio_size(folio) - n);
		kunmap_local(p);
		folio_mark_uptodate(folio);
		folio_unlock(folio);
		return 0;
	}
	return block_read_full_folio(folio, udf26_get_block);
}

static void udf26_readahead(struct readahead_control *rac)
{
	if (UDF26_I(rac->mapping->host)->adtype == U26_AD_IN_ICB)
		return;                     /* read_folio copies it */
	mpage_readahead(rac, udf26_get_block);
}

static sector_t udf26_bmap(struct address_space *m, sector_t block)
{
	return generic_block_bmap(m, block, udf26_get_block);
}

const struct address_space_operations udf26_aops = {
	.read_folio = udf26_read_folio,
	.readahead  = udf26_readahead,
	.bmap       = udf26_bmap,
};

const struct file_operations udf26_file_ops = {
	.llseek      = generic_file_llseek,
	.read_iter   = generic_file_read_iter,
	.mmap        = generic_file_readonly_mmap,
	.splice_read = filemap_splice_read,
};

const struct inode_operations udf26_symlink_iops = {
	.get_link = simple_get_link,
};

/* The whole contents of a small file (directory, symlink). */
int udf26_read_contents(struct inode *in, u8 **out)
{
	struct udf26_inode_info *ui = UDF26_I(in);
	struct super_block *sb = in->i_sb;
	unsigned bs = sb->s_blocksize;
	loff_t size = in->i_size;
	u8 *d;

	if (size > (64 << 20))
		return -EFBIG;
	d = kvmalloc(size ? size : 1, GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	if (ui->adtype == U26_AD_IN_ICB) {
		memcpy(d, ui->idata, size);
		*out = d;
		return 0;
	}
	for (loff_t o = 0; o < size; o += bs) {
		struct buffer_head map = { .b_size = bs };
		struct buffer_head *bh;
		size_t n = min_t(loff_t, bs, size - o);
		int err = udf26_get_block(in, o >> sb->s_blocksize_bits, &map, 0);
		if (err) {
			kvfree(d);
			return err;
		}
		if (!buffer_mapped(&map)) {
			memset(d + o, 0, n);
			continue;
		}
		bh = sb_bread(sb, map.b_blocknr);
		if (!bh) {
			kvfree(d);
			return -EIO;
		}
		memcpy(d + o, bh->b_data, n);
		brelse(bh);
	}
	*out = d;
	return 0;
}
