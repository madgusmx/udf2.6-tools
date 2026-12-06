// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * inode.c - udf26: file entries, block mapping, file contents, symlinks.
 */
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/time64.h>
#include "udf26.h"

/* UDF timestamp (1/7.3) to time64. */
static struct timespec64 udf_time(const u8 *t)
{
	struct timespec64 ts = { 0, 0 };
	u16 tz = g16(t, 0);
	int off = tz & 0x0FFF;
	if (off & 0x0800)
		off -= 0x1000;              /* signed 12 bits, minutes */
	if ((tz >> 12) != 1 || off == -2047)
		off = 0;                    /* not local time, or unspecified */
	u16 year = g16(t, 2);
	if (year < 1970 || t[4] < 1 || t[4] > 12)
		return ts;
	ts.tv_sec = mktime64(year, t[4], t[5], t[6], t[7], t[8]) - off * 60;
	ts.tv_nsec = (t[9] * 10000 + t[10] * 100 + t[11]) * 1000;
	return ts;
}

static int add_ext(struct udf26_inode_info *ui, struct udf26_ext e)
{
	if (ui->next == ui->cap) {
		u32 cap = ui->cap ? ui->cap * 2 : 8;
		struct udf26_ext *n = krealloc_array(ui->ext, cap, sizeof(*n), GFP_KERNEL);
		if (!n)
			return -ENOMEM;
		ui->ext = n;
		ui->cap = cap;
	}
	ui->ext[ui->next++] = e;
	return 0;
}

/* Allocation descriptors at b[off, off+len), then the chain of AEDs they lead to. */
static int load_ads(struct super_block *sb, struct udf26_inode_info *ui, const u8 *b, u32 off, u32 len,
		    int depth)
{
	unsigned sz = ui->adtype == AD_SHORT ? 8 : 16;
	unsigned bs = sb->s_blocksize, bits = sb->s_blocksize_bits;

	for (u32 o = 0; o + sz <= len; o += sz) {
		u32 l = g32(b, off + o), lbn = g32(b, off + o + 4);
		u16 pref = ui->adtype == AD_SHORT ? ui->pref : g16(b, off + o + 8);
		u8 type = l >> 30;
		l &= EXT_LEN_MASK;
		if (!l)
			return 0;               /* end of the list */
		if (type == EXT_NEXT) {
			sector_t blk;
			struct buffer_head *bh;
			int err;

			if (depth > 1024 || udf26_map(sb, pref, lbn, &blk))
				return -EIO;
			bh = sb_bread(sb, blk);
			if (!bh)
				return -EIO;
			if (!udf26_tag_ok((u8 *)bh->b_data, bs, TID_AED, lbn) ||
			    AED_SIZE + g32(bh->b_data, AED_AD_LEN) > bs) {
				brelse(bh);
				return -EIO;
			}
			err = load_ads(sb, ui, (u8 *)bh->b_data, AED_SIZE, g32(bh->b_data, AED_AD_LEN), depth + 1);
			brelse(bh);
			return err;
		}
		int err = add_ext(ui, (struct udf26_ext){ .lbn = lbn, .len = (l + bs - 1) >> bits,
							   .pref = pref, .type = type });
		if (err)
			return err;
	}
	return 0;
}

static umode_t udf_mode(u32 perms, u16 icbflags)
{
	umode_t m = (perms & 07) | ((perms >> 2) & 070) | ((perms >> 4) & 0700);
	if (icbflags & ICBF_SETUID)
		m |= S_ISUID;
	if (icbflags & ICBF_SETGID)
		m |= S_ISGID;
	if (icbflags & ICBF_STICKY)
		m |= S_ISVTX;
	return m;
}

static int load_symlink(struct inode *in);

static int fill_inode(struct inode *in, const u8 *b)
{
	struct super_block *sb = in->i_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_inode_info *ui = UDF26_I(in);
	bool efe = g16(b, TAG_IDENT) == TID_EFE;
	u32 ea = g32(b, efe ? EFE_EA_LEN : FE_EA_LEN), ad = g32(b, efe ? EFE_AD_LEN : FE_AD_LEN);
	u32 off = (efe ? EFE_SIZE : FE_SIZE) + ea;
	u16 flags = g16(b, ICB_FLAGS);
	u32 uid = g32(b, FE_UID), gid = g32(b, FE_GID);
	int err;

	if (off + ad > sb->s_blocksize)
		return -EIO;
	ui->ftype = b[ICB_FILE_TYPE];
	ui->adtype = flags & 7;
	in->i_size = g64(b, FE_INFO_LEN);
	in->i_blocks = g64(b, efe ? EFE_BLOCKS : FE_BLOCKS) << (sb->s_blocksize_bits - 9);
	set_nlink(in, max_t(u16, g16(b, FE_LINKS), 1));
	in->i_uid = uid == 0xFFFFFFFF ? sbi->uid : make_kuid(&init_user_ns, uid);
	in->i_gid = gid == 0xFFFFFFFF ? sbi->gid : make_kgid(&init_user_ns, gid);
	inode_set_atime_to_ts(in, udf_time(b + (efe ? EFE_ATIME : FE_ATIME)));
	inode_set_mtime_to_ts(in, udf_time(b + (efe ? EFE_MTIME : FE_MTIME)));
	inode_set_ctime_to_ts(in, udf_time(b + (efe ? EFE_ATTRTIME : FE_ATTRTIME)));

	if (ui->adtype == AD_IN_ICB) {
		if (in->i_size > ad)
			return -EIO;
		ui->idata = kmemdup(b + off, in->i_size ? in->i_size : 1, GFP_KERNEL);
		if (!ui->idata)
			return -ENOMEM;
	} else if (ui->adtype == AD_SHORT || ui->adtype == AD_LONG) {
		if ((err = load_ads(sb, ui, b, off, ad, 0)))
			return err;
	} else {
		return -EOPNOTSUPP;         /* extended ADs: not used by UDF */
	}

	umode_t mode = udf_mode(g32(b, FE_PERMS), flags);
	switch (ui->ftype) {
	case UFT_DIR:
	case UFT_STREAMDIR:
		in->i_mode = S_IFDIR | mode;
		in->i_op = &udf26_dir_iops;
		in->i_fop = &udf26_dir_ops;
		in->i_mapping->a_ops = &udf26_aops;
		break;
	case UFT_SYMLINK:
		in->i_mode = S_IFLNK | 0777;
		in->i_op = &udf26_symlink_iops;
		in->i_mapping->a_ops = &udf26_aops;
		if ((err = load_symlink(in)))
			return err;
		break;
	case UFT_BLOCKDEV:
		init_special_inode(in, S_IFBLK | mode, 0);
		break;
	case UFT_CHARDEV:
		init_special_inode(in, S_IFCHR | mode, 0);
		break;
	case UFT_FIFO:
		init_special_inode(in, S_IFIFO | mode, 0);
		break;
	case UFT_SOCKET:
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
	unsigned long ino = ((unsigned long)pref << 32 | lbn) + 1;   /* 0 is not a valid inode number */
	struct inode *in = iget_locked(sb, ino);
	struct buffer_head *bh;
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
	u16 id = g16(bh->b_data, TAG_IDENT);
	if ((id != TID_FE && id != TID_EFE) || !udf26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, id, lbn)) {
		pr_err("udf26: bad file entry at %u:%u\n", pref, lbn);
		brelse(bh);
		goto fail;
	}
	err = fill_inode(in, (u8 *)bh->b_data);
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
		struct udf26_ext *e = &ui->ext[i];
		if (iblock < pos + e->len) {
			sector_t blk;
			if (e->type != EXT_RECORDED)
				return 0;           /* not recorded: reads as zeros */
			int err = udf26_map(in->i_sb, e->pref, e->lbn + (u32)(iblock - pos), &blk);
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

	if (ui->adtype == AD_IN_ICB) {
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
	if (UDF26_I(rac->mapping->host)->adtype == AD_IN_ICB)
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
	if (ui->adtype == AD_IN_ICB) {
		memcpy(d, ui->idata, size);
	} else {
		for (loff_t o = 0; o < size; o += bs) {
			struct buffer_head map = { .b_size = bs };
			int err = udf26_get_block(in, o >> sb->s_blocksize_bits, &map, 0);
			size_t n = min_t(loff_t, bs, size - o);
			if (err) {
				kvfree(d);
				return err;
			}
			if (!buffer_mapped(&map)) {
				memset(d + o, 0, n);
				continue;
			}
			struct buffer_head *bh = sb_bread(sb, map.b_blocknr);
			if (!bh) {
				kvfree(d);
				return -EIO;
			}
			memcpy(d + o, bh->b_data, n);
			brelse(bh);
		}
	}
	*out = d;
	return 0;
}

/*
 * Symbolic link contents: path components (ECMA-167 4/14.16): 1 and 2 the
 * root, 3 the parent, 4 the directory itself, 5 a name. Decoded once, when
 * the file entry is read; served from memory (i_link).
 */
static int load_symlink(struct inode *in)
{
	u8 *d;
	char *p;
	int o = 0, err;
	const int cap = PATH_MAX;

	err = udf26_read_contents(in, &d);
	if (err)
		return err;
	p = kmalloc(cap, GFP_KERNEL);
	if (!p) {
		kvfree(d);
		return -ENOMEM;
	}
	for (loff_t i = 0; i + 4 <= in->i_size && !err;) {
		u8 type = d[i], len = d[i + 1];
		const u8 *id = d + i + 4;
		if (i + 4 + len > in->i_size) {
			err = -EIO;
			break;
		}
		if (type == 1 || type == 2) {
			o = 0;
			p[o++] = '/';
		} else if (type >= 3 && type <= 5) {
			if (o && p[o - 1] != '/')
				p[o++] = '/';
			if (o + 3 >= cap) {
				err = -ENAMETOOLONG;
			} else if (type == 3) {
				memcpy(p + o, "..", 2);
				o += 2;
			} else if (type == 4) {
				p[o++] = '.';
			} else {
				int n = udf26_cs0_to_utf8(id, len, p + o, cap - o - 1);
				if (n < 0)
					err = n;
				else
					o += n;
			}
		}
		i += 4 + len;
	}
	kvfree(d);
	if (err) {
		kfree(p);
		return err;
	}
	p[o] = 0;
	in->i_link = p;
	in->i_size = o;                 /* what readlink returns */
	return 0;
}

const struct inode_operations udf26_symlink_iops = {
	.get_link = simple_get_link,
};
