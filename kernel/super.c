// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * super.c - udf26: mount (anchors, volume descriptors, partition maps,
 * file set), the block mapping, the module.
 *
 * K1: read-only.
 */
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/crc-itu-t.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include "udf26.h"

static struct kmem_cache *udf26_inode_cache;

bool udf26_tag_ok(const u8 *b, unsigned bs, int ident, u32 loc)
{
	u8 sum = 0;
	for (int i = 0; i < TAG_SIZE; i++)
		if (i != TAG_CHECKSUM)
			sum += b[i];
	if (sum != b[TAG_CHECKSUM])
		return false;
	if (ident >= 0 && g16(b, TAG_IDENT) != ident)
		return false;
	if (g32(b, TAG_LOCATION) != loc)
		return false;
	u16 crclen = g16(b, TAG_CRC_LEN);
	if (TAG_SIZE + crclen > bs)
		return false;
	return crc_itu_t(0, b + TAG_SIZE, crclen) == g16(b, TAG_CRC);
}

/* Partition block to device block. */
int udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_pmap *pm;

	if (pref >= sbi->npmaps)
		return -EIO;
	pm = &sbi->pmaps[pref];
	switch (pm->kind) {
	case PM_PHYS:
	case PM_SPAR:               /* K1: spared packets not followed yet */
		if (lbn >= pm->length)
			return -EIO;
		*block = (sector_t)pm->start + lbn;
		return 0;
	case PM_META: {
		struct udf26_pmap *ph = &sbi->pmaps[pm->phys];
		u32 pos = 0;
		for (u32 i = 0; i < pm->nmeta; i++) {
			if (lbn < pos + pm->meta[i].len) {
				*block = (sector_t)ph->start + pm->meta[i].lbn + (lbn - pos);
				return 0;
			}
			pos += pm->meta[i].len;
		}
		return -EIO;
	}
	default:
		return -EOPNOTSUPP;
	}
}

/* The extents of the metadata (or mirror) file, at lbn of the physical partition. */
static int load_meta_file(struct super_block *sb, struct udf26_pmap *pm, u32 lbn)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct udf26_pmap *ph = &sbi->pmaps[pm->phys];
	struct buffer_head *bh = sb_bread(sb, ph->start + lbn);
	int err = -EIO;

	if (!bh)
		return -EIO;
	const u8 *b = (const u8 *)bh->b_data;
	u16 id = g16(b, TAG_IDENT);
	if ((id == TID_FE || id == TID_EFE) && udf26_tag_ok(b, sb->s_blocksize, id, lbn)) {
		bool efe = id == TID_EFE;
		u32 ea = g32(b, efe ? EFE_EA_LEN : FE_EA_LEN), ad = g32(b, efe ? EFE_AD_LEN : FE_AD_LEN);
		u32 off = (efe ? EFE_SIZE : FE_SIZE) + ea;
		if ((g16(b, ICB_FLAGS) & 7) == AD_SHORT && off + ad <= sb->s_blocksize) {
			u32 n = ad / 8;
			pm->meta = kcalloc(n ? n : 1, sizeof(*pm->meta), GFP_KERNEL);
			if (pm->meta) {
				pm->nmeta = 0;
				for (u32 i = 0; i < n; i++) {
					u32 l = g32(b, off + i * 8);
					if (!(l & EXT_LEN_MASK) || (l >> 30) != EXT_RECORDED)
						break;
					pm->meta[pm->nmeta++] = (struct udf26_ext){
						.lbn = g32(b, off + i * 8 + 4),
						.len = ((l & EXT_LEN_MASK) + sb->s_blocksize - 1) >> sb->s_blocksize_bits,
					};
				}
				err = 0;
			} else {
				err = -ENOMEM;
			}
		}
	}
	brelse(bh);
	return err;
}

static void dstring(char *dst, int dlen, const u8 *src, int slen)
{
	int n = src[slen - 1];      /* recorded length */
	int r = n > 1 && n <= slen - 1 ? udf26_cs0_to_utf8(src, n, dst, dlen - 1) : 0;
	dst[r > 0 ? r : 0] = 0;
}

struct vds {
	u8  lvd[2048];
	bool have_lvd;
	struct { u16 num; u32 start, length; bool set; } pd[UDF26_MAX_PMAPS];
	int npd;
	u32 pvd_num;
	u8  volid[32];
};

static int read_vds(struct super_block *sb, u32 loc, u32 bytes, struct vds *v)
{
	u32 n = bytes >> sb->s_blocksize_bits;

	for (u32 i = 0; i < n && i < 512; i++) {
		struct buffer_head *bh = sb_bread(sb, loc + i);
		if (!bh)
			return -EIO;
		const u8 *b = (const u8 *)bh->b_data;
		int id = g16(b, TAG_IDENT);
		if (!udf26_tag_ok(b, sb->s_blocksize, -1, loc + i)) {
			brelse(bh);
			return v->have_lvd ? 0 : -EIO;
		}
		switch (id) {
		case TID_PVD:
			if (g32(b, 16) >= v->pvd_num) {
				v->pvd_num = g32(b, 16);
				memcpy(v->volid, b + PVD_VOLUME_ID, 32);
			}
			break;
		case TID_PD:
			if (v->npd < UDF26_MAX_PMAPS) {
				v->pd[v->npd].num = g16(b, PD_NUMBER);
				v->pd[v->npd].start = g32(b, PD_START);
				v->pd[v->npd].length = g32(b, PD_LENGTH);
				v->pd[v->npd].set = true;
				v->npd++;
			}
			break;
		case TID_LVD:
			memcpy(v->lvd, b, min_t(unsigned, sb->s_blocksize, sizeof(v->lvd)));
			v->have_lvd = true;
			break;
		}
		brelse(bh);
		if (id == TID_TD)
			break;
	}
	return v->have_lvd ? 0 : -EIO;
}

static int parse_maps(struct super_block *sb, struct vds *v)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	const u8 *l = v->lvd;
	u32 nmaps = g32(l, LVD_NUM_PMAPS), off = LVD_PMAPS;

	if (g32(l, LVD_BLOCK_SIZE) != sb->s_blocksize) {
		pr_err("udf26: logical block size %u, device block size %lu\n", g32(l, LVD_BLOCK_SIZE),
		       sb->s_blocksize);
		return -EINVAL;
	}
	for (u32 i = 0; i < nmaps && i < UDF26_MAX_PMAPS; i++) {
		const u8 *m = l + off;
		struct udf26_pmap *pm = &sbi->pmaps[i];
		u16 partnum;

		if (off + 2 > sizeof(v->lvd) || off + m[PMAP_LEN] > sizeof(v->lvd) || !m[PMAP_LEN])
			return -EIO;
		if (m[PMAP_TYPE] == 1) {
			pm->kind = PM_PHYS;
			partnum = g16(m, PM1_PARTNUM);
		} else if (m[PMAP_TYPE] == 2) {
			partnum = g16(m, PM2_PARTNUM);
			if (!memcmp(m + PM2_IDENT, "*UDF Metadata Partition", 23))
				pm->kind = PM_META;
			else if (!memcmp(m + PM2_IDENT, "*UDF Virtual Partition", 22))
				pm->kind = PM_VIRT;
			else if (!memcmp(m + PM2_IDENT, "*UDF Sparable Partition", 23))
				pm->kind = PM_SPAR;
			else
				return -EOPNOTSUPP;
		} else {
			return -EIO;
		}
		pm->partnum = partnum;
		int k;
		for (k = 0; k < v->npd && v->pd[k].num != partnum; k++)
			;
		if (k == v->npd) {
			pr_err("udf26: no partition descriptor for partition %u\n", partnum);
			return -EIO;
		}
		pm->start = v->pd[k].start;
		pm->length = v->pd[k].length;
		off += m[PMAP_LEN];
	}
	sbi->npmaps = min_t(u32, nmaps, UDF26_MAX_PMAPS);

	/* metadata partitions: their file's extents, or the mirror's */
	for (int i = 0; i < sbi->npmaps; i++) {
		struct udf26_pmap *pm = &sbi->pmaps[i];
		const u8 *m;
		int j, err;
		u32 o = LVD_PMAPS;

		if (pm->kind == PM_VIRT) {
			pr_err("udf26: write-once (VAT) volumes are not supported yet\n");
			return -EOPNOTSUPP;
		}
		if (pm->kind != PM_META)
			continue;
		for (int k = 0; k < i; k++)
			o += l[o + PMAP_LEN];
		m = l + o;
		for (j = 0; j < sbi->npmaps; j++)
			if (sbi->pmaps[j].kind == PM_PHYS && sbi->pmaps[j].partnum == pm->partnum)
				break;
		if (j == sbi->npmaps)
			return -EIO;
		pm->phys = j;
		err = load_meta_file(sb, pm, g32(m, PMM_META_FILE));
		if (err) {
			pr_warn("udf26: metadata file unreadable (%d), using its mirror\n", err);
			err = load_meta_file(sb, pm, g32(m, PMM_MIRROR_FILE));
		}
		if (err)
			return err;
	}
	return 0;
}

static void read_lvid(struct super_block *sb, struct vds *v)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	u32 len = g32(v->lvd, LVD_INTEGRITY_SEQ) >> sb->s_blocksize_bits;
	u32 loc = g32(v->lvd, LVD_INTEGRITY_SEQ + 4);

	for (u32 i = 0; i < len && i < 64; i++) {
		struct buffer_head *bh = sb_bread(sb, loc + i);
		if (!bh)
			break;
		const u8 *b = (const u8 *)bh->b_data;
		if (!udf26_tag_ok(b, sb->s_blocksize, TID_LVID, loc + i)) {
			brelse(bh);
			break;
		}
		u32 np = g32(b, LVID_NUM_PARTS);
		sbi->free_blocks = sbi->total_blocks = 0;
		for (u32 p = 0; p < np && LVID_TABLES + 8 * np <= sb->s_blocksize; p++) {
			if (p < sbi->npmaps && sbi->pmaps[p].kind == PM_META)
				continue;       /* metadata blocks are part of the physical partition */
			u32 f = g32(b, LVID_TABLES + 4 * p), s = g32(b, LVID_TABLES + 4 * (np + p));
			if (f != 0xFFFFFFFF)
				sbi->free_blocks += f;
			if (s != 0xFFFFFFFF)
				sbi->total_blocks += s;
		}
		brelse(bh);
	}
}

static int find_anchor(struct super_block *sb, u32 *main_loc, u32 *main_len, u32 *res_loc, u32 *res_len)
{
	static const unsigned sizes[] = { 2048, 512, 1024, 4096 };
	unsigned lbs = bdev_logical_block_size(sb->s_bdev);

	for (int s = 0; s < ARRAY_SIZE(sizes); s++) {
		if (sizes[s] < lbs || !sb_set_blocksize(sb, sizes[s]))
			continue;
		u64 n = bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits;
		u64 cand[3] = { UDF26_ANCHOR, n > 256 ? n - 1 - 256 : 0, n ? n - 1 : 0 };
		for (int c = 0; c < 3; c++) {
			if (!cand[c] || cand[c] >= n)
				continue;
			struct buffer_head *bh = sb_bread(sb, cand[c]);
			if (!bh)
				continue;
			bool ok = udf26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, TID_AVDP, (u32)cand[c]);
			if (ok) {
				*main_len = g32(bh->b_data, AVDP_MAIN_VDS);
				*main_loc = g32(bh->b_data, AVDP_MAIN_VDS + 4);
				*res_len = g32(bh->b_data, AVDP_RESERVE_VDS);
				*res_loc = g32(bh->b_data, AVDP_RESERVE_VDS + 4);
			}
			brelse(bh);
			if (ok)
				return 0;
		}
	}
	return -EINVAL;
}

static int udf26_statfs(struct dentry *d, struct kstatfs *st)
{
	struct super_block *sb = d->d_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);

	st->f_type = UDF26_MAGIC;
	st->f_bsize = sb->s_blocksize;
	st->f_blocks = sbi->total_blocks;
	st->f_bfree = st->f_bavail = sbi->free_blocks;
	st->f_namelen = 255 * 3;    /* 255 characters, UTF-8 */
	st->f_files = st->f_ffree = 0;
	return 0;
}

static struct inode *udf26_alloc_inode(struct super_block *sb)
{
	struct udf26_inode_info *ui = alloc_inode_sb(sb, udf26_inode_cache, GFP_KERNEL);
	if (!ui)
		return NULL;
	ui->idata = NULL;
	ui->ext = NULL;
	ui->next = ui->cap = 0;
	ui->vfs_inode.i_link = NULL;
	return &ui->vfs_inode;
}

static void udf26_free_inode(struct inode *in)
{
	struct udf26_inode_info *ui = UDF26_I(in);
	kfree(ui->idata);
	kfree(ui->ext);
	if (S_ISLNK(in->i_mode))
		kfree(in->i_link);
	kmem_cache_free(udf26_inode_cache, ui);
}

static void udf26_put_super(struct super_block *sb)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	for (int i = 0; i < sbi->npmaps; i++)
		kfree(sbi->pmaps[i].meta);
	kfree(sbi);
	sb->s_fs_info = NULL;
}

static const struct super_operations udf26_sops = {
	.alloc_inode = udf26_alloc_inode,
	.free_inode  = udf26_free_inode,
	.put_super   = udf26_put_super,
	.statfs      = udf26_statfs,
};

static int udf26_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct udf26_sb_info *sbi;
	struct vds *v;
	struct inode *root;
	u32 ml, mn, rl, rn;
	int err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!sbi || !v) {
		kfree(sbi);
		kfree(v);
		return -ENOMEM;
	}
	sb->s_fs_info = sbi;
	sb->s_flags |= SB_RDONLY;                   /* K1 */
	sb->s_magic = UDF26_MAGIC;
	sb->s_op = &udf26_sops;
	sb->s_time_gran = 1000;
	sbi->uid = current_fsuid();
	sbi->gid = current_fsgid();

	err = find_anchor(sb, &ml, &mn, &rl, &rn);
	if (err) {
		if (!(fc->sb_flags & SB_SILENT))
			pr_info("udf26: no anchor volume descriptor pointer (not a UDF volume?)\n");
		goto fail;
	}
	err = read_vds(sb, ml, mn, v);
	if (err) {
		pr_warn("udf26: main volume descriptor sequence unusable, trying the reserve\n");
		memset(v, 0, sizeof(*v));
		err = read_vds(sb, rl, rn, v);
	}
	if (err)
		goto fail;
	err = parse_maps(sb, v);
	if (err)
		goto fail;
	read_lvid(sb, v);
	dstring(sbi->volume_id, sizeof(sbi->volume_id), v->volid, 32);

	/* file set descriptor */
	sbi->fsd_lbn = g32(v->lvd, LVD_CONTENTS_USE + 4);
	sbi->fsd_pref = g16(v->lvd, LVD_CONTENTS_USE + 8);
	{
		sector_t blk;
		struct buffer_head *bh;
		err = udf26_map(sb, sbi->fsd_pref, sbi->fsd_lbn, &blk);
		if (err)
			goto fail;
		bh = sb_bread(sb, blk);
		err = -EIO;
		if (!bh)
			goto fail;
		if (!udf26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, TID_FSD, sbi->fsd_lbn)) {
			brelse(bh);
			pr_err("udf26: cannot read the file set descriptor\n");
			goto fail;
		}
		sbi->root_lbn = g32(bh->b_data, FSD_ROOT_ICB + 4);
		sbi->root_pref = g16(bh->b_data, FSD_ROOT_ICB + 8);
		brelse(bh);
	}
	root = udf26_iget(sb, sbi->root_pref, sbi->root_lbn);
	if (IS_ERR(root)) {
		err = PTR_ERR(root);
		goto fail;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto fail;
	}
	kfree(v);
	pr_info("udf26: mounted '%s' read-only (block size %lu)\n", sbi->volume_id, sb->s_blocksize);
	return 0;
fail:
	kfree(v);
	for (int i = 0; i < sbi->npmaps; i++)
		kfree(sbi->pmaps[i].meta);
	kfree(sbi);
	sb->s_fs_info = NULL;
	return err;
}

static int udf26_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, udf26_fill_super);
}

static const struct fs_context_operations udf26_ctx_ops = {
	.get_tree = udf26_get_tree,
};

static int udf26_init_fs_context(struct fs_context *fc)
{
	fc->ops = &udf26_ctx_ops;
	return 0;
}

static struct file_system_type udf26_fs_type = {
	.owner           = THIS_MODULE,
	.name            = "udf26",
	.init_fs_context = udf26_init_fs_context,
	.kill_sb         = kill_block_super,
	.fs_flags        = FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("udf26");

static void init_once(void *p)
{
	struct udf26_inode_info *ui = p;
	inode_init_once(&ui->vfs_inode);
}

static int __init udf26_init(void)
{
	int err;
	udf26_inode_cache = kmem_cache_create("udf26_inode_cache", sizeof(struct udf26_inode_info), 0,
					      SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, init_once);
	if (!udf26_inode_cache)
		return -ENOMEM;
	err = register_filesystem(&udf26_fs_type);
	if (err)
		kmem_cache_destroy(udf26_inode_cache);
	return err;
}

static void __exit udf26_exit(void)
{
	unregister_filesystem(&udf26_fs_type);
	rcu_barrier();              /* inodes freed by RCU callbacks */
	kmem_cache_destroy(udf26_inode_cache);
}

module_init(udf26_init);
module_exit(udf26_exit);
MODULE_DESCRIPTION("UDF 2.01/2.50/2.60 file system");
MODULE_LICENSE("GPL");
