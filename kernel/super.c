// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * super.c - udf26 glue for Linux 6.x: mount, block mapping, the module.
 * The on-disk format is parsed by the portable core (core/udf26_core.c).
 *
 * K1: read-only.
 */
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/cdrom.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include "udf26.h"

static struct kmem_cache *udf26_inode_cache;

int udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block)
{
	u64 b;
	int err = u26_map(&UDF26_SB(sb)->vol, pref, lbn, &b);
	if (!err)
		*block = b;
	return err;
}

/* The extents of the metadata (or mirror) file whose entry is at lbn of the physical partition. */
static int load_meta_file(struct super_block *sb, struct u26_pmap *pm, u32 lbn)
{
	struct u26_vol *vol = &UDF26_SB(sb)->vol;
	struct buffer_head *bh = sb_bread(sb, vol->pmaps[pm->phys].start + lbn);
	u32 max = sb->s_blocksize / 8;
	int err;

	if (!bh)
		return -EIO;
	kfree(pm->meta);
	pm->meta = kcalloc(max, sizeof(*pm->meta), GFP_KERNEL);
	err = pm->meta ? u26_meta_extents((u8 *)bh->b_data, sb->s_blocksize, lbn, pm->meta, max, &pm->nmeta)
		       : -ENOMEM;
	brelse(bh);
	return err;
}

/* The last recorded block: the drive's last written address, or the device's end. */
static u64 last_block(struct super_block *sb)
{
	struct cdrom_device_info *cdi = disk_to_cdi(sb->s_bdev->bd_disk);
	long lw = 0;

	if (cdi && !cdrom_get_last_written(cdi, &lw) && lw > 0)
		return (u64)lw - 1;
	return (bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits) - 1;
}

/* Start of the last session of a multi-session disc (0: none). */
static u64 last_session(struct super_block *sb)
{
	struct cdrom_device_info *cdi = disk_to_cdi(sb->s_bdev->bd_disk);
	struct cdrom_multisession ms = { .addr_format = CDROM_LBA };

	if (cdi && !cdrom_multisession(cdi, &ms) && ms.xa_flag)
		return ms.addr.lba;
	return 0;
}

struct ext_list {
	struct u26_ext e[64];
	int n;
};

static int ext_list_add(void *ctx, const struct u26_ext *e)
{
	struct ext_list *l = ctx;
	if (l->n == ARRAY_SIZE(l->e))
		return -EFBIG;
	l->e[l->n++] = *e;
	return 0;
}

/* Write-once volume: the Virtual Allocation Table, near the last recorded block. */
static int load_vat(struct super_block *sb, struct u26_pmap *pm)
{
	struct u26_vol *vol = &UDF26_SB(sb)->vol;
	const struct u26_pmap *ph = &vol->pmaps[pm->phys];
	u64 last = last_block(sb);
	unsigned bs = sb->s_blocksize;

	for (u64 b = last; b + 32 > last && b >= ph->start; b--) {
		struct buffer_head *bh = sb_bread(sb, b);
		u32 lbn = (u32)(b - ph->start), first, n;
		struct u26_fe fe;
		struct ext_list *l;
		u8 *v;
		int err;

		if (!bh)
			continue;
		if (!u26_is_vat_fe((u8 *)bh->b_data, bs, lbn) || u26_parse_fe((u8 *)bh->b_data, bs, lbn, &fe) ||
		    fe.size > (64 << 20)) {
			brelse(bh);
			continue;
		}
		v = kvmalloc(fe.size + bs, GFP_KERNEL);
		l = kzalloc(sizeof(*l), GFP_KERNEL);
		err = v && l ? 0 : -ENOMEM;
		if (!err && fe.adtype == U26_AD_IN_ICB) {
			memcpy(v, bh->b_data + fe.ad_off, fe.size);
		} else if (!err) {
			struct u26_ext next;
			u64 off = 0;
			int r = u26_parse_ads((u8 *)bh->b_data, fe.ad_off, fe.ad_len, fe.adtype, pm->phys, bs,
					      ext_list_add, l, &next);
			err = r < 0 ? r : r == 1 ? -EOPNOTSUPP : 0;     /* a VAT in one entry */
			for (int i = 0; !err && i < l->n && off < fe.size; i++)
				for (u32 k = 0; !err && k < l->e[i].len && off < fe.size; k++, off += bs) {
					sector_t blk;
					struct buffer_head *d;
					err = udf26_map(sb, l->e[i].pref, l->e[i].lbn + k, &blk);
					if (err)
						break;
					d = sb_bread(sb, blk);
					if (!d) {
						err = -EIO;
						break;
					}
					memcpy(v + off, d->b_data, bs);
					brelse(d);
				}
			if (!err && off < fe.size)
				err = -EIO;
		}
		brelse(bh);
		kfree(l);
		if (!err)
			err = u26_vat_entries(v, fe.size, &first, &n);
		if (!err) {
			pm->vat = kvmalloc_array(n ? n : 1, sizeof(u32), GFP_KERNEL);
			if (!pm->vat)
				err = -ENOMEM;
		}
		if (!err) {
			for (u32 i = 0; i < n; i++)
				pm->vat[i] = U26_G32(v, first + 4 * i);
			pm->nvat = n;
		}
		kvfree(v);
		if (!err)
			pr_info("udf26: virtual allocation table at block %llu, %u entries\n",
				(unsigned long long)b, n);
		return err;
	}
	pr_err("udf26: no virtual allocation table near the last recorded block (%llu)\n",
	       (unsigned long long)last);
	return -EIO;
}

/* Sparable partition: the first readable copy of its sparing table. */
static int load_sparing(struct super_block *sb, struct u26_pmap *pm)
{
	unsigned bs = sb->s_blocksize;
	u32 nb = (pm->table_size + bs - 1) / bs, max;

	if (!pm->table_size || pm->table_size > (1 << 20) || !pm->ntables)
		return -EIO;
	max = pm->table_size / 8;
	pm->spare = kvmalloc_array(2 * max, sizeof(u32), GFP_KERNEL);
	if (!pm->spare)
		return -ENOMEM;
	for (int t = 0; t < pm->ntables; t++) {
		u8 *buf = kvmalloc((size_t)nb * bs, GFP_KERNEL);
		int err = buf ? 0 : -ENOMEM;
		for (u32 i = 0; !err && i < nb; i++) {
			struct buffer_head *bh = sb_bread(sb, pm->table_loc[t] + i);
			if (!bh) {
				err = -EIO;
				break;
			}
			memcpy(buf + (size_t)i * bs, bh->b_data, bs);
			brelse(bh);
		}
		if (!err)
			err = u26_sparing_table(buf, nb * bs, bs, pm->table_loc[t], pm->spare, max, &pm->nspare);
		kvfree(buf);
		if (!err) {
			if (pm->nspare)
				pr_info("udf26: %u packet(s) relocated by the drive's writer (sparing table)\n", pm->nspare);
			return 0;
		}
		if (err == -ENOMEM)
			return err;
		pr_warn("udf26: sparing table copy %d unreadable\n", t + 1);
	}
	return -EIO;
}

static int read_vds(struct super_block *sb, u32 loc, u32 bytes, struct u26_vds *v)
{
	u32 n = bytes >> sb->s_blocksize_bits;
	int r = 0;

	memset(v, 0, sizeof(*v));
	for (u32 i = 0; i < n && i < 512 && r == 0; i++) {
		struct buffer_head *bh = sb_bread(sb, loc + i);
		if (!bh)
			return -EIO;
		r = u26_vds_add(v, (u8 *)bh->b_data, sb->s_blocksize, loc + i);
		brelse(bh);
	}
	return r < 0 ? r : v->have_lvd ? 0 : -EIO;
}

static void read_lvid(struct super_block *sb)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	struct u26_vol *vol = &sbi->vol;

	/* the last valid descriptor of the sequence is the current one */
	for (u32 i = 0; i < vol->lvid_len && i < 64; i++) {
		struct buffer_head *bh = sb_bread(sb, vol->lvid_loc + i);
		bool ok;
		if (!bh)
			break;
		ok = u26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, U26_LVID, vol->lvid_loc + i) &&
		     !u26_lvid_space(vol, (u8 *)bh->b_data, sb->s_blocksize, &sbi->free_blocks, &sbi->total_blocks);
		brelse(bh);
		if (!ok)
			break;
	}
}

static int find_anchor(struct super_block *sb, u32 *ml, u32 *mn, u32 *rl, u32 *rn)
{
	static const unsigned sizes[] = { 2048, 512, 1024, 4096 };
	unsigned lbs = bdev_logical_block_size(sb->s_bdev);

	for (int s = 0; s < ARRAY_SIZE(sizes); s++) {
		if (sizes[s] < lbs || !sb_set_blocksize(sb, sizes[s]))
			continue;
		u64 n = bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits, ss = last_session(sb), lb = last_block(sb);
		/* the last session's (multi-session discs), the first, near the recorded end, the device's end */
		u64 cand[5] = { ss ? ss + U26_ANCHOR : 0, U26_ANCHOR, lb > 256 ? lb - 256 : 0,
				n > 257 ? n - 1 - 256 : 0, n ? n - 1 : 0 };
		for (int c = 0; c < ARRAY_SIZE(cand); c++) {
			struct buffer_head *bh;
			bool ok;
			if (!cand[c] || cand[c] >= n)
				continue;
			bh = sb_bread(sb, cand[c]);
			if (!bh)
				continue;
			ok = u26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, U26_AVDP, (u32)cand[c]);
			if (ok)
				u26_avdp((u8 *)bh->b_data, ml, mn, rl, rn);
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

static void free_sbi(struct udf26_sb_info *sbi)
{
	for (int i = 0; i < sbi->vol.npmaps; i++) {
		kfree(sbi->vol.pmaps[i].meta);
		kvfree(sbi->vol.pmaps[i].vat);
		kvfree(sbi->vol.pmaps[i].spare);
	}
	kfree(sbi);
}

static void udf26_put_super(struct super_block *sb)
{
	free_sbi(UDF26_SB(sb));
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
	struct u26_vol *vol;
	struct u26_vds *v;
	struct inode *root;
	struct buffer_head *bh;
	sector_t blk;
	u32 ml, mn, rl, rn;
	int err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!sbi || !v) {
		kfree(sbi);
		kfree(v);
		return -ENOMEM;
	}
	vol = &sbi->vol;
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
	vol->bs = sb->s_blocksize;
	vol->bits = sb->s_blocksize_bits;
	err = read_vds(sb, ml, mn, v);
	if (err) {
		pr_warn("udf26: main volume descriptor sequence unusable, trying the reserve\n");
		err = read_vds(sb, rl, rn, v);
	}
	if (!err)
		err = u26_parse_lvd(vol, v, sb->s_blocksize);
	if (err) {
		pr_err("udf26: unusable logical volume descriptor (%d)\n", err);
		goto fail;
	}
	for (int i = 0; i < vol->npmaps; i++) {
		struct u26_pmap *pm = &vol->pmaps[i];
		if (pm->kind == U26_PM_VIRT) {
			if ((err = load_vat(sb, pm)))
				goto fail;
			continue;
		}
		if (pm->kind == U26_PM_SPAR) {
			if ((err = load_sparing(sb, pm)))
				goto fail;
			continue;
		}
		if (pm->kind != U26_PM_META)
			continue;
		err = load_meta_file(sb, pm, pm->meta_file);
		if (err) {
			pr_warn("udf26: metadata file unreadable (%d), using its mirror\n", err);
			err = load_meta_file(sb, pm, pm->mirror_file);
		}
		if (err)
			goto fail;
	}
	read_lvid(sb);
	u26_dstring(v->volid, 32, sbi->volume_id, sizeof(sbi->volume_id));

	err = udf26_map(sb, vol->fsd_pref, vol->fsd_lbn, &blk);
	if (err)
		goto fail;
	err = -EIO;
	bh = sb_bread(sb, blk);
	if (!bh)
		goto fail;
	err = u26_fsd_root((u8 *)bh->b_data, sb->s_blocksize, vol->fsd_lbn, &sbi->root_lbn, &sbi->root_pref);
	brelse(bh);
	if (err) {
		pr_err("udf26: cannot read the file set descriptor\n");
		goto fail;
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
	free_sbi(sbi);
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
