// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * super.c - udf26 glue for Linux 6.x: mount, block mapping, the module.
 * The on-disk format is parsed by the portable core (core/udf26_core.c).
 *
 * K1: read-only.
 */
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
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
		u64 n = bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits;
		u64 cand[3] = { U26_ANCHOR, n > 257 ? n - 1 - 256 : 0, n ? n - 1 : 0 };
		for (int c = 0; c < 3; c++) {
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
	for (int i = 0; i < sbi->vol.npmaps; i++)
		kfree(sbi->vol.pmaps[i].meta);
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
			pr_err("udf26: write-once (VAT) volumes are not supported yet\n");
			err = -EOPNOTSUPP;
			goto fail;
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
