// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * super.c - udf26 glue for Linux: mount, block mapping, the module.
 * The on-disk format is parsed by the portable core (core/udf26_core.c).
 *
 * K1 read; K2 writes (images, disks, and optical media the drive rewrites
 * in place: DVD+RW, BD-RE, DVD-RAM).
 */
#include <linux/blkdev.h>
#include <linux/backing-dev.h>
#include <linux/buffer_head.h>
#include <linux/cdrom.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/writeback.h>
#include "udf26.h"
#include "pktwrite.h"
#ifndef U26_NO_KEYS
#include <linux/key.h>
#include <keys/user-type.h>
#endif

/*
 * The mount API of 5.1 is complete for this driver in 5.10. Before, the file
 * system gets flags, device and options as arguments; they are put in a small
 * structure of the same shape, so that the code below is one.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#else
#define U26_OLD_MOUNT
#define fs_context u26_fs_context
struct fs_context {
	struct file_system_type *fs_type;
	const char              *source;
	void                    *fs_private;    /* the key's name */
	void                    *sget_key;
	struct dentry           *root;
	unsigned int             sb_flags;
};
#define invalfc(fc, fmt, ...) ({ pr_err("udf26: " fmt "\n", ## __VA_ARGS__); -EINVAL; })
#endif

static struct kmem_cache *udf26_inode_cache;

/* The core's error codes are the Linux errno values (negated). */
int udf26_errno(int core_err)
{
	return core_err;
}

/* ---- block I/O for the core: whole blocks through the buffer cache ---- */

static int io_read(void *ctx, u64 block, u8 *buf)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh = sb_bread(sb, block);

	if (!bh)
		return -EIO;
	memcpy(buf, bh->b_data, sb->s_blocksize);
	brelse(bh);
	return 0;
}

static int io_write(void *ctx, u64 block, const u8 *buf)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh = sb_getblk(sb, block);

	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memcpy(bh->b_data, buf, sb->s_blocksize);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	brelse(bh);
	return 0;
}

static void *io_alloc(void *ctx, u32 bytes)
{
	return kvzalloc(bytes, GFP_NOFS);
}

static void io_free(void *ctx, void *p)
{
	kvfree(p);
}

int udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block)
{
	u64 b;
	int err = u26_map(&UDF26_SB(sb)->vol, pref, lbn, &b);
	if (!err)
		*block = b;
	return err;
}

/*
 * The inode number of the entry at lbn of partition pref: both together
 * where an unsigned long has 64 bits; with 32, the block it is in on the
 * medium (as the in-tree udf does), which no other entry shares.
 */
unsigned long udf26_ino(struct super_block *sb, u16 pref, u32 lbn)
{
#if BITS_PER_LONG >= 64
	return ((unsigned long)pref << 32 | lbn) + 1;   /* 0 is not a valid inode number */
#else
	u64 b;

	if (u26_map(&UDF26_SB(sb)->vol, pref, lbn, &b) || b >= 0xFFFFFFFFull)
		b = lbn;                                /* not on the medium: not read anyway */
	return (unsigned long)b + 1;
#endif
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
	pm->meta_cap = max;
	err = pm->meta ? u26_meta_extents((u8 *)bh->b_data, sb->s_blocksize, lbn, pm->meta, max, &pm->nmeta)
		       : -ENOMEM;
	brelse(bh);
	return err;
}

/* What the cdrom layer knows of the disc; an error on any other device.
 * Before 5.8 it is asked as a program asks, and not for the profile. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
static int u26_last_written(struct block_device *b, long *lw)
{
	struct cdrom_device_info *cdi = disk_to_cdi(b->bd_disk);

	return cdi ? cdrom_get_last_written(cdi, lw) : -ENOTTY;
}
static int u26_multisession(struct block_device *b, struct cdrom_multisession *ms)
{
	struct cdrom_device_info *cdi = disk_to_cdi(b->bd_disk);

	return cdi ? cdrom_multisession(cdi, ms) : -ENOTTY;
}
static int u26_profile(struct block_device *b)
{
	struct cdrom_device_info *cdi = disk_to_cdi(b->bd_disk);

	return cdi ? cdi->mmc3_profile : -ENOTTY;
}
#else
static int u26_last_written(struct block_device *b, long *lw)
{
	if (!strncmp(b->bd_disk->disk_name, "pktwrite", 8))
		return -ENOTTY;          /* (as 5.8 and later: pktwrite asks the drive itself) */
	return ioctl_by_bdev(b, CDROM_LAST_WRITTEN, (unsigned long)lw);
}
static int u26_multisession(struct block_device *b, struct cdrom_multisession *ms)
{
	if (!strncmp(b->bd_disk->disk_name, "pktwrite", 8))
		return -ENOTTY;          /* (as 5.8 and later: pktwrite asks the drive itself) */
	return ioctl_by_bdev(b, CDROMMULTISESSION, (unsigned long)ms);
}
#define u26_profile(b) udf26_pkt_profile(b)
#endif

/* The last recorded block: the drive's last written address, or the device's end. */
static u64 last_block(struct super_block *sb)
{
	long lw = 0;

	if (!u26_last_written(sb->s_bdev, &lw) && lw > 0)
		return (u64)lw - 1;
	return (bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits) - 1;
}

/* Start of the last session of a multi-session disc (0: none). */
static u64 last_session(struct super_block *sb)
{
	struct cdrom_multisession ms = { .addr_format = CDROM_LBA };

	if (!u26_multisession(sb->s_bdev, &ms) && ms.xa_flag)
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
	u64 b;

	for (b = last; b + 32 > last && b >= ph->start; b--) {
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
			u32 k;
			int i, r = u26_parse_ads((u8 *)bh->b_data, fe.ad_off, fe.ad_len, fe.adtype, pm->phys, bs,
					      ext_list_add, l, &next);
			err = r < 0 ? r : r == 1 ? -EOPNOTSUPP : 0;     /* a VAT in one entry */
			for (i = 0; !err && i < l->n && off < fe.size; i++)
				for (k = 0; !err && k < l->e[i].len && off < fe.size; k++, off += bs) {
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
			u32 i;

			for (i = 0; i < n; i++)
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
	u32 nb = (pm->table_size + bs - 1) / bs, max, i;
	int t;

	if (!pm->table_size || pm->table_size > (1 << 20) || !pm->ntables)
		return -EIO;
	max = pm->table_size / 8;
	pm->spare = kvmalloc_array(2 * max, sizeof(u32), GFP_KERNEL);
	if (!pm->spare)
		return -ENOMEM;
	for (t = 0; t < pm->ntables; t++) {
		u8 *buf = kvmalloc((size_t)nb * bs, GFP_KERNEL);
		int err = buf ? 0 : -ENOMEM;
		for (i = 0; !err && i < nb; i++) {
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
	u32 n = bytes >> sb->s_blocksize_bits, i;
	int r = 0;

	memset(v, 0, sizeof(*v));
	for (i = 0; i < n && i < 512 && r == 0; i++) {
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
	u32 i;

	/* the last valid descriptor of the sequence is the current one */
	for (i = 0; i < vol->lvid_len && i < 64; i++) {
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
	int s, c;

	for (s = 0; s < ARRAY_SIZE(sizes); s++) {
		u64 n, ss, lb, cand[5];

		if (sizes[s] < lbs || !sb_set_blocksize(sb, sizes[s]))
			continue;
		n = bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits;
		ss = last_session(sb);
		lb = last_block(sb);
		/* the last session's (multi-session discs), the first, near the recorded end, the device's end */
		cand[0] = ss ? ss + U26_ANCHOR : 0;
		cand[1] = U26_ANCHOR;
		cand[2] = lb > 256 ? lb - 256 : 0;
		cand[3] = n > 257 ? n - 1 - 256 : 0;
		cand[4] = n ? n - 1 : 0;
		for (c = 0; c < ARRAY_SIZE(cand); c++) {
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

#ifdef U26_OLD_GET_SB
static int udf26_statfs(struct super_block *sb, struct kstatfs *st)
{
#else
static int udf26_statfs(struct dentry *d, struct kstatfs *st)
{
	struct super_block *sb = d->d_sb;
#endif
	struct udf26_sb_info *sbi = UDF26_SB(sb);

	st->f_type = UDF26_MAGIC;
	st->f_bsize = sb->s_blocksize;
	st->f_blocks = sbi->total_blocks;
	st->f_bfree = st->f_bavail = sbi->free_blocks;
	if (sbi->writable) {
		int p;

		mutex_lock(&sbi->lock);
		st->f_bfree = 0;
		for (p = 0; p < sbi->vol.npmaps; p++)
			if (sbi->vol.pmaps[p].kind == U26_PM_PHYS && sbi->rw.bm[p].loaded)
				st->f_bfree += sbi->rw.bm[p].bm.nfree;
		st->f_bavail = st->f_bfree;
		mutex_unlock(&sbi->lock);
	}
	st->f_namelen = 255 * 3;    /* 255 characters, UTF-8 */
	return 0;
}

static struct inode *udf26_alloc_inode(struct super_block *sb)
{
	struct udf26_inode_info *ui = alloc_inode_sb(sb, udf26_inode_cache, GFP_KERNEL);
	if (!ui)
		return NULL;
	memset(&ui->node, 0, sizeof(ui->node));
	u26_link(&ui->vfs_inode) = NULL;
	return &ui->vfs_inode;
}

static void udf26_free_inode(struct inode *in)
{
	struct udf26_inode_info *ui = UDF26_I(in);
	kfree(ui->node.idata);
	kfree(ui->node.f.ext);
	kvfree(ui->node.aed);
	if (S_ISLNK(in->i_mode))
		kfree(u26_link(in));
	kmem_cache_free(udf26_inode_cache, ui);
}
#ifdef U26_NO_I_RCU
#define udf26_destroy_inode udf26_free_inode
#elif !defined(U26_FREE_INODE)
static void udf26_free_rcu(struct rcu_head *h)
{
	struct inode *in = container_of(h, struct inode, i_rcu);

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 3, 0)
	INIT_LIST_HEAD(&in->i_dentry);  /* the same memory as i_rcu, and the next inode takes it as it is */
#endif
	udf26_free_inode(in);
}
static void udf26_destroy_inode(struct inode *in)
{
	call_rcu(&in->i_rcu, udf26_free_rcu);
}
#endif

static void free_sbi(struct udf26_sb_info *sbi)
{
	int i;

	kfree(sbi->source);
	for (i = 0; i < sbi->vol.npmaps; i++) {
		kfree(sbi->vol.pmaps[i].meta);
		kvfree(sbi->vol.pmaps[i].vat);
		kvfree(sbi->vol.pmaps[i].spare);
	}
	kfree(sbi);
}

static void now(s64 *sec, long *nsec)
{
	struct timespec64 t;

	ktime_get_real_ts64(&t);
	*sec = t.tv_sec;
	*nsec = t.tv_nsec;
}

/* Is the medium one this module may write? Optical: only what the drive
 * rewrites in place, block by block (DVD-RW needs aligned packets: later). */
static const char *medium_refused(struct super_block *sb)
{
	int profile = u26_profile(sb->s_bdev);

	if (profile == -ENOTTY)
		return NULL;                    /* not an optical drive */
	switch (profile) {
	case 0x12:                      /* DVD-RAM */
	case 0x1A:                      /* DVD+RW */
	case 0x43:                      /* BD-RE */
		return NULL;
	case 0x13:                      /* DVD-RW, restricted overwrite */
	case 0x0A:                      /* CD-RW in fixed packets */
		return "this disc takes whole packets only, and no packet device could be set up for it";
	default:
		return "this optical medium is not rewritable in place (use udf26fs)";
	}
}

/* Does the metadata mirror have blocks of its own (a copy to keep up to date)? */
static int mirror_is_copy(struct super_block *sb, struct u26_pmap *pm)
{
	struct u26_vol *vol = &UDF26_SB(sb)->vol;
	struct buffer_head *bh;
	struct u26_ext *m;
	u32 n, max = sb->s_blocksize / 8;
	int copy = 1;

	if (pm->mirror_file == pm->meta_file)
		return 0;
	bh = sb_bread(sb, vol->pmaps[pm->phys].start + pm->mirror_file);
	m = kcalloc(max, sizeof(*m), GFP_KERNEL);
	if (bh && m && !u26_meta_extents((u8 *)bh->b_data, sb->s_blocksize, pm->mirror_file, m, max, &n) &&
	    n == pm->nmeta) {
		u32 i;

		copy = 0;
		for (i = 0; i < n; i++)
			if (m[i].lbn != pm->meta[i].lbn || m[i].len != pm->meta[i].len)
				copy = 1;
	}
	kfree(m);
	brelse(bh);
	return copy;
}

static int start_writing(struct super_block *sb)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	const char *why = medium_refused(sb);
	s64 sec;
	long ns;
	int p, err;

	if (why) {
		pr_notice("udf26: %s; mounting read-only\n", why);
		return -EROFS;
	}
	for (p = 0; p < sbi->vol.npmaps; p++)
		if (sbi->vol.pmaps[p].kind == U26_PM_META)
			sbi->vol.pmaps[p].dup = mirror_is_copy(sb, &sbi->vol.pmaps[p]);
	if (!sbi->scratch && !(sbi->scratch = kmalloc(sb->s_blocksize, GFP_KERNEL)))
		return -ENOMEM;
	mutex_lock(&sbi->lock);
	err = u26_rw_setup(&sbi->rw, &sbi->vol, &sbi->io);
	if (!err) {
		now(&sec, &ns);
		err = u26_rw_sync(&sbi->rw, &sbi->vol, &sbi->io, 0, sec, ns);     /* marked open */
	}
	if (err)
		u26_rw_release(&sbi->rw, &sbi->io);
	else
		sbi->writable = 1;
	mutex_unlock(&sbi->lock);
	if (err == -EUCLEAN)
		pr_notice("udf26: the volume was not closed cleanly (repair it with fsck.udf26); mounting read-only\n");
	else if (err == -EROFS)
		pr_notice("udf26: this volume cannot be written yet (write-once, sparable, read-only partition or a separate metadata mirror); mounting read-only\n");
	else if (err)
		pr_err("udf26: cannot prepare the volume for writing (%d); mounting read-only\n", err);
	if (!err)
		sync_blockdev(sb->s_bdev);
	return err;
}

/* write everything back and mark the volume closed */
static void stop_writing(struct super_block *sb)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	s64 sec;
	long ns;
	int err;

	if (!sbi->writable)
		return;
	mutex_lock(&sbi->lock);
	now(&sec, &ns);
	err = u26_rw_sync(&sbi->rw, &sbi->vol, &sbi->io, 1, sec, ns);
	if (err)
		pr_err("udf26: cannot close the volume (%d)\n", err);
	u26_rw_release(&sbi->rw, &sbi->io);
	sbi->writable = 0;
	mutex_unlock(&sbi->lock);
	sync_blockdev(sb->s_bdev);
}

static int udf26_sync_fs(struct super_block *sb, int wait)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);
	s64 sec;
	long ns;
	int err = 0;

	if (!sbi->writable)
		return 0;
	mutex_lock(&sbi->lock);
	now(&sec, &ns);
	err = u26_rw_sync(&sbi->rw, &sbi->vol, &sbi->io, 0, sec, ns);
	mutex_unlock(&sbi->lock);
	return udf26_errno(err);
}

static void udf26_put_super(struct super_block *sb)
{
	struct udf26_sb_info *sbi = UDF26_SB(sb);

	stop_writing(sb);
	kfree(sbi->scratch);
	free_sbi(sbi);
	sb->s_fs_info = NULL;
}

#ifndef U26_NO_SHOW_DEVNAME
/*
 * On a packet device the mount shows its drive as "udf26:/dev/sr0", not as
 * "/dev/sr0": systemd ties a mount of a device path to that device and
 * unmounts it when the disc is taken out, while the packet layer is waiting
 * for that very disc to come back.
 */
static int udf26_show_devname(struct seq_file *m, U26_SHOW_ARG)
{
	struct super_block *sb = U26_SHOW_ROOT()->d_sb;
	struct udf26_sb_info *sbi = UDF26_SB(sb);

	if (!sbi || !sbi->source) {     /* a disk, a loop device: its node, as usual */
		seq_puts(m, "/dev/");
		seq_escape(m, sb->s_id, " \t\n\\");
		return 0;
	}
	seq_puts(m, "udf26:");
	seq_escape(m, sbi->source, " \t\n\\");
	return 0;
}
#endif

#ifdef U26_OLD_MOUNT
static int udf26_remount_fs(struct super_block *sb, int *flags, char *data);
#endif

#ifdef U26_WRITE_INODE_WAIT
#ifdef U26_WRITE_INODE_VOID
static void udf26_write_inode_old(struct inode *in, int wait) { udf26_write_inode(in, NULL); }
#else
static int udf26_write_inode_old(struct inode *in, int wait) { return udf26_write_inode(in, NULL); }
#endif
#endif

static const struct super_operations udf26_sops = {
#ifndef U26_NO_SHOW_DEVNAME
	.show_devname = udf26_show_devname,
#endif
	.alloc_inode = udf26_alloc_inode,
#ifdef U26_FREE_INODE
	.free_inode  = udf26_free_inode,
#else
	.destroy_inode = udf26_destroy_inode,
#endif
#ifdef U26_OLD_MOUNT
	.remount_fs  = udf26_remount_fs,
#endif
#ifdef U26_WRITE_INODE_WAIT
	.write_inode = udf26_write_inode_old,
#else
	.write_inode = udf26_write_inode,
#endif
#ifdef U26_DELETE_INODE
	.delete_inode = udf26_evict_inode,      /* those without links; the others need nothing */
#else
	.evict_inode = udf26_evict_inode,
#endif
	.put_super   = udf26_put_super,
	.sync_fs     = udf26_sync_fs,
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
	int i, err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!sbi || !v) {
		kfree(sbi);
		kfree(v);
		return -ENOMEM;
	}
	vol = &sbi->vol;
	sb->s_fs_info = sbi;
	mutex_init(&sbi->lock);
	sbi->io = (struct u26_io){ sb, io_read, io_write, io_alloc, io_free };
	sb->s_magic = UDF26_MAGIC;
	sb->s_op = U26_OPS(&udf26_sops);
#ifndef U26_NO_TIME_GRAN
	sb->s_time_gran = 1000;
#endif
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
	for (i = 0; i < vol->npmaps; i++) {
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
	sbi->fe_pref = sbi->data_pref = 0;
	for (i = vol->npmaps - 1; i >= 0; i--)
		if (vol->pmaps[i].kind == U26_PM_PHYS)
			sbi->data_pref = sbi->fe_pref = i;
	for (i = 0; i < vol->npmaps; i++)
		if (vol->pmaps[i].kind == U26_PM_META)
			sbi->fe_pref = i;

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
	if (!sb_rdonly(sb) && start_writing(sb))
		sb->s_flags |= SB_RDONLY;
	pr_info("udf26: mounted '%s' %s (block size %lu)\n", sbi->volume_id, sb_rdonly(sb) ? "read-only" : "read-write",
		sb->s_blocksize);
	return 0;
fail:
	kfree(v);
	free_sbi(sbi);
	sb->s_fs_info = NULL;
	return err;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
/* What get_tree_bdev did before 6.6 (sget_dev, setup_bdev_super), for a dev_t */
static int u26_test_bdev(struct super_block *s, struct fs_context *fc)
{
	return s->s_bdev == fc->sget_key;
}

static int u26_set_bdev(struct super_block *s, struct fs_context *fc)
{
	s->s_bdev = fc->sget_key;
	s->s_dev = s->s_bdev->bd_dev;
#ifndef U26_NO_S_BDI
	s->s_bdi = u26_bdev_bdi(s->s_bdev);
#endif
#ifndef U26_NO_SB_STABLE_WRITES
	if (bdev_stable_writes(s->s_bdev))
		s->s_iflags |= SB_I_STABLE_WRITES;
#endif
	return 0;
}

/* the holder of a mount's device: the file system type up to 6.4 (closed with
 * the mode it was opened with) and in 6.5 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
#define u26_sb_bdev_get(dev, mode, fc) blkdev_get_by_dev(dev, mode, (fc)->fs_type, NULL)
#define u26_sb_bdev_put(bdev, mode, fc) blkdev_put(bdev, (fc)->fs_type)
#else
#define u26_sb_bdev_get(dev, mode, fc) blkdev_get_by_dev(dev, mode, (fc)->fs_type)
#define u26_sb_bdev_put(bdev, mode, fc) blkdev_put(bdev, mode)
#endif

#ifdef U26_OLD_MOUNT
static int u26_test_data(struct super_block *s, void *fc) { return u26_test_bdev(s, fc); }
static int u26_set_data(struct super_block *s, void *fc) { return u26_set_bdev(s, fc); }
#define u26_sget(fc) u26_sget_flags((fc)->fs_type, u26_test_data, u26_set_data, (fc)->sb_flags, fc)
#else
#define u26_sget(fc) sget_fc(fc, u26_test_bdev, u26_set_bdev)
#endif

#ifndef u26_freeze_lock                         /* (2.6.28 and older: udf26_compat26.h) */
#define u26_freeze_lock(b) mutex_lock(&(b)->bd_fsfreeze_mutex)
#define u26_freeze_unlock(b) mutex_unlock(&(b)->bd_fsfreeze_mutex)
#define u26_frozen(b) ((b)->bd_fsfreeze_count > 0)
#endif

static struct super_block *u26_sget_dev(struct fs_context *fc, dev_t dev)
{
	blk_mode_t mode = BLK_OPEN_READ | BLK_OPEN_EXCL;
	struct block_device *bdev;
	struct super_block *s;

	if (!(fc->sb_flags & SB_RDONLY))
		mode |= BLK_OPEN_WRITE;
	bdev = u26_sb_bdev_get(dev, mode, fc);
	if (IS_ERR(bdev))
		return ERR_CAST(bdev);
	if (bdev_read_only(bdev) && !(fc->sb_flags & SB_RDONLY)) {
		u26_sb_bdev_put(bdev, mode, fc);
		return ERR_PTR(-EACCES);
	}
	u26_freeze_lock(bdev);
	if (u26_frozen(bdev)) {
		u26_freeze_unlock(bdev);
		u26_sb_bdev_put(bdev, mode, fc);
		return ERR_PTR(-EBUSY);
	}
	fc->sb_flags |= SB_NOSEC;
	fc->sget_key = bdev;
	s = u26_sget(fc);
	u26_freeze_unlock(bdev);
	if (IS_ERR(s)) {
		u26_sb_bdev_put(bdev, mode, fc);
		return s;
	}
	if (s->s_root) {                /* cannot happen: a new device per mount */
		u26_sb_bdev_put(bdev, mode, fc);
		return s;
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0) && !defined(U26_NO_S_MODE)
	s->s_mode = mode;               /* kill_block_super puts it with this */
#endif
#ifdef U26_SGET_NO_FLAGS
	s->s_flags = fc->sb_flags;
#endif
	u26_bdev_name(bdev, s->s_id);
	sb_set_blocksize(s, block_size(bdev));
	return s;
}
#endif

/* Mount on a device made here (the packet device), as get_tree_bdev does for a path */
static int get_tree_on(struct fs_context *fc, dev_t dev)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	struct super_block *s = sget_dev(fc, dev);
#else
	struct super_block *s = u26_sget_dev(fc, dev);
#endif
	int err = 0;

	if (IS_ERR(s))
		return PTR_ERR(s);
	if (s->s_root) {                /* cannot happen: a new device per mount */
		deactivate_locked_super(s);
		return -EBUSY;
	}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	err = setup_bdev_super(s, fc->sb_flags, fc);
#endif
	if (!err)
		err = udf26_fill_super(s, fc);
	if (!err && fc->source)         /* shown as udf26:SOURCE (see udf26_show_devname) */
		UDF26_SB(s)->source = kstrdup(fc->source, GFP_KERNEL);
	if (err) {
		deactivate_locked_super(s);     /* kill_sb removes the packet device */
		return err;
	}
	s->s_flags |= SB_ACTIVE;
	fc->root = dget(s->s_root);
	return 0;
}

/*
 * An encrypted medium: udf26-unlock opened the LUKS2 header in userspace
 * (passphrase, Argon2id) and put the volume key in a logon key, which no
 * process can read back; the mount names it: -o key=udf26:UUID.
 */
struct udf26_keyblob {
	char   magic[8];                /* "UDF26KEY" */
	__le32 version;                 /* 1 */
	__le32 key_size;
	__le32 sector_size;
	__le32 reserved;
	__le64 data_offset;
	__le64 data_size;
	__le64 iv_tweak;
	u8     key[64];
};

static int key_from_blob(const struct udf26_keyblob *kb, struct udf26_crypt *c)
{
	if (memcmp(kb->magic, "UDF26KEY", 8) || le32_to_cpu(kb->version) != 1 ||
	    le32_to_cpu(kb->key_size) > sizeof(c->key))
		return -EINVAL;
	memcpy(c->key, kb->key, sizeof(c->key));
	c->key_size = le32_to_cpu(kb->key_size);
	c->sector_size = le32_to_cpu(kb->sector_size);
	c->data_offset = le64_to_cpu(kb->data_offset);
	c->data_size = le64_to_cpu(kb->data_size);
	c->iv_tweak = le64_to_cpu(kb->iv_tweak);
	return 0;
}

#ifdef U26_NO_KEYS
/* Before 2.6.10 the kernel keeps no keys: udf26-unlock gives the same bytes in
 * the call itself, key=hex:DIGITS, which nothing shows afterwards. */
static int udf26_load_key(struct fs_context *fc, const char *desc, struct udf26_crypt *c)
{
	struct udf26_keyblob kb;
	unsigned int i;
	int err = -EINVAL;

	if (!strncmp(desc, "hex:", 4) && strlen(desc += 4) == 2 * sizeof(kb)) {
		for (i = 0; i < sizeof(kb); i++) {
			char two[3] = { desc[2 * i], desc[2 * i + 1], 0 };

			((u8 *)&kb)[i] = simple_strtoul(two, NULL, 16);
		}
		memset((char *)desc, 0, 2 * sizeof(kb));        /* (the copy made of the options) */
		err = key_from_blob(&kb, c);
		memzero_explicit(&kb, sizeof(kb));
	}
	return err ? invalfc(fc, "not a udf26 volume key (udf26-unlock gives it)") : 0;
}
#else
static int udf26_load_key(struct fs_context *fc, const char *desc, struct udf26_crypt *c)
{
	const struct user_key_payload *up;
	struct key *key;
	int err = -EINVAL;

	key = request_key(&key_type_logon, desc, NULL);
	if (IS_ERR(key))
		return invalfc(fc, "no key '%s' (made by udf26-unlock): %ld", desc, PTR_ERR(key));
	down_read(&key->sem);
	up = user_key_payload_locked(key);
	if (up && up->datalen == sizeof(struct udf26_keyblob))
		err = key_from_blob((const struct udf26_keyblob *)up->data, c);
	up_read(&key->sem);
	key_put(key);
	if (err)
		return invalfc(fc, "key '%s' is not a udf26 volume key", desc);
	return 0;
}
#endif

#ifdef U26_OLD_MOUNT
static int u26_fill_old(struct super_block *sb, void *data, int silent)
{
	struct fs_context fc = { .sb_flags = sb->s_flags | (silent ? SB_SILENT : 0) };

	return udf26_fill_super(sb, &fc);
}

static int get_tree_bdev(struct fs_context *fc, int (*fill)(struct super_block *, struct fs_context *))
{
	fc->root = mount_bdev(fc->fs_type, fc->sb_flags, fc->source, NULL, u26_fill_old);
	return PTR_ERR_OR_ZERO(fc->root);
}
#endif

static int udf26_get_tree(struct fs_context *fc)
{
	const char *keydesc = fc->fs_private;
	bool ro = fc->sb_flags & SB_RDONLY;
	dev_t pkt;

	if (keydesc) {
		struct udf26_crypt c;
		int err;

		if (!fc->source)
			return invalfc(fc, "no device");
		err = udf26_load_key(fc, keydesc, &c);
		/* read-write below when the medium allows it, even for a read-only
		 * mount (nothing is written then): a remount can make it writable */
		if (!err)
			err = udf26_pkt_attach(fc->source, &pkt, &c, false);
		if (err == -EROFS || err == -EACCES)
			err = udf26_pkt_attach(fc->source, &pkt, &c, true);
		memzero_explicit(&c, sizeof(c));
		if (err)
			return err == -EINVAL || err == -ENODEV ? invalfc(fc, "cannot open the encrypted medium (%d)", err)
								 : err;
		return get_tree_on(fc, pkt);
	}
	/* a DVD-RW or CD-RW that takes whole packets only: through pktwrite; also
	 * to read a DVD-RW not closed yet, whose size the drive does not tell */
	if (fc->source && udf26_pkt_attach(fc->source, &pkt, NULL, ro) == 0)
		return get_tree_on(fc, pkt);
	return get_tree_bdev(fc, udf26_fill_super);
}

#ifndef U26_OLD_MOUNT
enum { Opt_key };

static const struct fs_parameter_spec udf26_params[] = {
	fsparam_string("key", Opt_key),
	{}
};

static int udf26_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct fs_parse_result r;
	int opt = fs_parse(fc, udf26_params, param, &r);

	if (opt < 0)
		return opt;
	if (opt == Opt_key) {
		kfree(fc->fs_private);
		fc->fs_private = param->string;
		param->string = NULL;
	}
	return 0;
}

static void udf26_free_fc(struct fs_context *fc)
{
	kfree(fc->fs_private);
}
#endif

static void udf26_kill_sb(struct super_block *sb)
{
	dev_t dev = sb->s_dev;

	kill_block_super(sb);
	udf26_pkt_detach(dev);
}

static int udf26_remount(struct super_block *sb, int ro)
{
	sync_filesystem(sb);
	if (ro == sb_rdonly(sb))
		return 0;
	if (ro) {
		stop_writing(sb);
		return 0;
	}
	return start_writing(sb) ? -EROFS : 0;
}

#ifdef U26_OLD_MOUNT
static int udf26_remount_fs(struct super_block *sb, int *flags, char *data)
{
	return udf26_remount(sb, !!(*flags & SB_RDONLY));
}

static struct dentry *udf26_mount(struct file_system_type *type, int flags, const char *dev, void *data)
{
	struct fs_context fc = { .fs_type = type, .source = dev, .sb_flags = flags };
	char *opts = data, *p;
	int err;

	while ((p = strsep(&opts, ","))) {
		if (!strncmp(p, "key=", 4))
			fc.fs_private = p + 4;
		else if (*p)
			return ERR_PTR(invalfc(&fc, "unknown option '%s'", p));
	}
	err = udf26_get_tree(&fc);
	return err ? ERR_PTR(err) : fc.root;
}

#if defined(U26_OLD_GET_SB)
static struct super_block *udf26_get_sb(struct file_system_type *type, int flags, const char *dev, void *data)
{
	struct dentry *root = udf26_mount(type, flags, dev, data);
	struct super_block *sb;

	if (IS_ERR(root))
		return ERR_PTR(PTR_ERR(root));
	sb = root->d_sb;
	dput(root);                     /* (the caller takes one of its own) */
	return sb;
}
#elif defined(U26_GET_SB)
static int udf26_get_sb(struct file_system_type *type, int flags, const char *dev, void *data, struct vfsmount *mnt)
{
	struct dentry *root = udf26_mount(type, flags, dev, data);

	if (IS_ERR(root))
		return PTR_ERR(root);
	mnt->mnt_sb = root->d_sb;
	mnt->mnt_root = root;
	return 0;
}
#endif
#else
static int udf26_reconfigure(struct fs_context *fc)
{
	return udf26_remount(fc->root->d_sb, !!(fc->sb_flags & SB_RDONLY));
}

static const struct fs_context_operations udf26_ctx_ops = {
	.get_tree    = udf26_get_tree,
	.reconfigure = udf26_reconfigure,
	.parse_param = udf26_parse_param,
	.free        = udf26_free_fc,
};

static int udf26_init_fs_context(struct fs_context *fc)
{
	fc->ops = &udf26_ctx_ops;
	return 0;
}
#endif

static struct file_system_type udf26_fs_type = {
	.owner           = THIS_MODULE,
	.name            = "udf26",
#ifdef U26_OLD_MOUNT
#ifdef U26_GET_SB
	.get_sb          = udf26_get_sb,
#else
	.mount           = udf26_mount,
#endif
#else
	.init_fs_context = udf26_init_fs_context,
	.parameters      = udf26_params,
#endif
	.kill_sb         = udf26_kill_sb,
	.fs_flags        = FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("udf26");

#ifdef U26_CTOR_CACHE
static void init_once(U26_CTOR_CACHE)
#else
static void init_once(void *p)
#endif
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
	err = udf26_pkt_init();
	if (err) {
		kmem_cache_destroy(udf26_inode_cache);
		return err;
	}
	err = register_filesystem(&udf26_fs_type);
	if (err) {
		udf26_pkt_exit();
		kmem_cache_destroy(udf26_inode_cache);
	}
	return err;
}

static void __exit udf26_exit(void)
{
	unregister_filesystem(&udf26_fs_type);
	udf26_pkt_exit();
	rcu_barrier();              /* inodes freed by RCU callbacks */
	kmem_cache_destroy(udf26_inode_cache);
}

module_init(udf26_init);
module_exit(udf26_exit);
MODULE_DESCRIPTION("UDF 2.01/2.50/2.60 file system");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.5.25");
