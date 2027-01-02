/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * super.c - udf26 for Linux 2.4: mount, the volume's structures, the module.
 */
#include "udf26l24.h"
#include <linux/blkdev.h>
#include <linux/cdrom.h>
#include <linux/init.h>
#include <linux/smp_lock.h>

#define UDF26_MAGIC 0x15013346          /* the value of the in-tree udf: the same format */

void *big_alloc(u32 bytes, int gfp)
{
	void *p = bytes <= 2 * PAGE_SIZE ? kmalloc(bytes ? bytes : 1, gfp)
					 : __vmalloc(bytes, gfp | __GFP_HIGHMEM, PAGE_KERNEL);

	if (p)
		memset(p, 0, bytes);
	return p;
}

void big_free(void *p)
{
	unsigned long a = (unsigned long)p;

	if (a >= VMALLOC_START && a < VMALLOC_END)
		vfree(p);
	else if (p)
		kfree(p);
}

/* ---- blocks for the core, through the buffer cache ---- */

struct buffer_head *vol_bread(struct super_block *sb, u64 block)
{
	return block >> 32 ? NULL : bread(SBI(sb)->dev, (int)block, sb->s_blocksize);
}

static int io_read(void *ctx, u64 block, u8 *buf)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh = vol_bread(sb, block);

	if (!bh)
		return -EIO;
	memcpy(buf, bh->b_data, sb->s_blocksize);
	brelse(bh);
	return 0;
}

static int io_write(void *ctx, u64 block, const u8 *buf)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh = block >> 32 ? NULL : getblk(SBI(sb)->dev, (int)block, sb->s_blocksize);

	if (!bh)
		return -EIO;
	lock_buffer(bh);
	memcpy(bh->b_data, buf, sb->s_blocksize);
	mark_buffer_uptodate(bh, 1);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	brelse(bh);
	return 0;
}

static void *io_alloc(void *ctx, u32 bytes)
{
	return big_alloc(bytes, GFP_NOFS);
}

static void io_free(void *ctx, void *p)
{
	big_free(p);
}

int vol_map(struct super_block *sb, u16 pref, u32 lbn, u64 *block)
{
	return u26_map(&SBI(sb)->vol, pref, lbn, block);
}

/* ---- what the medium has ---- */

#define GETSIZE64 _IOR(0x12, 114, size_t)       /* (from 2.4.18 on) */

/* Bytes the device has */
u64 device_size(struct block_device *b)
{
	kdev_t dev = to_kdev_t(b->bd_dev);
	unsigned long sectors = 0;
	u64 bytes = 0;

	if (!ioctl_by_bdev(b, GETSIZE64, (unsigned long)&bytes) && bytes)
		return bytes;
	if (!ioctl_by_bdev(b, BLKGETSIZE, (unsigned long)&sectors) && sectors)
		return (u64)sectors << 9;
	/* a loop device that was open before it was given its file answers 0 */
	return blk_size[MAJOR(dev)] ? (u64)blk_size[MAJOR(dev)][MINOR(dev)] << 10 : 0;
}

static u64 device_blocks(struct super_block *sb)
{
	return SBI(sb)->pkt ? pkt_blocks(SBI(sb)->pkt) : device_size(sb->s_bdev) >> sb->s_blocksize_bits;
}

/*
 * Linux 2.4 answers CDROM_LAST_WRITTEN 7 blocks short on an open track (it
 * takes away the run-out blocks of a CD's packet): the last recorded block
 * can lie up to this many blocks above what last_block() says.
 */
#define LW_SHORT 8

/* A read command to the drive (CDROM_SEND_PACKET); 0 when it answered */
static int drive_read(struct super_block *sb, const u8 *cdb, u8 *buf, u32 len)
{
	struct cdrom_generic_command c;
	struct request_sense sense;
	int r;

	memset(&c, 0, sizeof(c));
	memset(&sense, 0, sizeof(sense));
	memset(buf, 0, len);
	memcpy(c.cmd, cdb, 10);
	c.buffer = buf;
	c.buflen = len;
	c.sense = &sense;
	c.data_direction = CGC_DATA_READ;
	c.quiet = 1;
	c.timeout = 20 * HZ;
	lock_kernel();
	r = ioctl_by_bdev(sb->s_bdev, CDROM_SEND_PACKET, (unsigned long)&c);
	unlock_kernel();
	return r;
}

/*
 * CDROM_LAST_WRITTEN of Linux 2.4 as the drive answers it when asked in full:
 * the kernel asks for the header of the disc information alone first, which
 * some drives (and USB bridges) refuse, and then falls back on the TOC, which
 * a CD-R with an open track does not have yet. Same arithmetic as the kernel,
 * so LW_SHORT still holds. 0: not known.
 */
static long last_written_asked(struct super_block *sb)
{
	u8 di[34], ti[48], cdb[10];
	u32 track, start, size, free;

	memset(cdb, 0, sizeof(cdb));
	cdb[0] = 0x51;                          /* READ DISC INFORMATION */
	cdb[8] = sizeof(di);
	if (drive_read(sb, cdb, di, sizeof(di)))
		return 0;
	track = (u32)di[11] << 8 | di[6];       /* last track in the last session */
	while (track > 0) {
		memset(cdb, 0, sizeof(cdb));
		cdb[0] = 0x52;                  /* READ TRACK INFORMATION, by track number */
		cdb[1] = 1;
		cdb[4] = (u8)(track >> 8);
		cdb[5] = (u8)track;
		cdb[8] = sizeof(ti);
		if (drive_read(sb, cdb, ti, sizeof(ti)))
			return 0;
		if (!(ti[6] & 0x40))            /* not blank */
			break;
		track--;                        /* a blank one: the one before */
	}
	if (!track)
		return 0;
	if (ti[7] & 0x02)                       /* last recorded address valid */
		return (long)((u32)ti[28] << 24 | (u32)ti[29] << 16 | (u32)ti[30] << 8 | ti[31]);
	start = (u32)ti[8] << 24 | (u32)ti[9] << 16 | (u32)ti[10] << 8 | ti[11];
	free = (u32)ti[16] << 24 | (u32)ti[17] << 16 | (u32)ti[18] << 8 | ti[19];
	size = (u32)ti[24] << 24 | (u32)ti[25] << 16 | (u32)ti[26] << 8 | ti[27];
	if (free && start + size > free + 7)
		return (long)(start + size - (free + 7));
	return free ? 0 : (long)(start + size);
}

/* The last recorded block: the drive's last written address, or the device's end */
static u64 last_block(struct super_block *sb)
{
	long lw = 0;

	if (SBI(sb)->pkt)
		return device_blocks(sb) - 1;
	if ((ioctl_by_bdev(sb->s_bdev, CDROM_LAST_WRITTEN, (unsigned long)&lw) || lw <= 0) &&
	    device_blocks(sb) <= 256 + 1)       /* the kernel took the disc for (nearly) empty */
		lw = last_written_asked(sb);
	if (lw > 0)
		return (u64)lw - 1;
	return device_blocks(sb) - 1;
}

/*
 * A write-once disc's sessions after the first lie past the size the kernel
 * took for it (its first track's): the block layer refuses to read them
 * ("attempt to access beyond end of device"). Make the device reach BLOCKS.
 */
static u64 reach(struct super_block *sb, u64 blocks)
{
	kdev_t dev = SBI(sb)->dev;
	int *size = blk_size[MAJOR(dev)];
	u64 kb = (blocks << sb->s_blocksize_bits) >> 10;

	if (size && size[MINOR(dev)] && (u64)size[MINOR(dev)] < kb && kb <= 0x7fffffff)
		size[MINOR(dev)] = (int)kb;
	return blocks;
}

/* Where the last session of a multi-session disc starts (0: none) */
static u64 last_session(struct super_block *sb)
{
	struct cdrom_multisession ms;

	memset(&ms, 0, sizeof(ms));
	ms.addr_format = CDROM_LBA;
	if (!ioctl_by_bdev(sb->s_bdev, CDROMMULTISESSION, (unsigned long)&ms) && ms.xa_flag)
		return ms.addr.lba;
	return 0;
}

/* The extents of the metadata (or mirror) file whose entry is at lbn of the physical partition */
static int load_meta_file(struct super_block *sb, struct u26_pmap *pm, u32 lbn)
{
	struct u26_vol *vol = &SBI(sb)->vol;
	struct buffer_head *bh = vol_bread(sb, (u64)vol->pmaps[pm->phys].start + lbn);
	u32 max = sb->s_blocksize / 8;
	int err;

	if (!bh)
		return -EIO;
	big_free(pm->meta);
	pm->meta = big_alloc(max * sizeof(*pm->meta), GFP_KERNEL);
	pm->meta_cap = max;
	err = pm->meta ? u26_meta_extents((u8 *)bh->b_data, sb->s_blocksize, lbn, pm->meta, max, &pm->nmeta)
		       : -ENOMEM;
	brelse(bh);
	return err;
}

struct ext_list {
	struct u26_ext e[64];
	int n;
};

static int ext_list_add(void *ctx, const struct u26_ext *e)
{
	struct ext_list *l = ctx;

	if (l->n == 64)
		return -EFBIG;
	l->e[l->n++] = *e;
	return 0;
}

/* The virtual allocation table's contents, from its entry in b */
static int read_vat(struct super_block *sb, struct u26_pmap *pm, const u8 *b, const struct u26_fe *fe, u8 *v)
{
	u32 bs = sb->s_blocksize, off = 0, k;
	struct ext_list *l;
	struct u26_ext next;
	int i, err;

	if (fe->adtype == U26_AD_IN_ICB) {
		memcpy(v, b + fe->ad_off, (size_t)fe->size);
		return 0;
	}
	l = big_alloc(sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;
	err = u26_parse_ads(b, fe->ad_off, fe->ad_len, fe->adtype, pm->phys, bs, ext_list_add, l, &next);
	err = err < 0 ? err : err == 1 ? -EOPNOTSUPP : 0;       /* a table in one entry */
	for (i = 0; !err && i < l->n && off < fe->size; i++)
		for (k = 0; !err && k < l->e[i].len && off < fe->size; k++, off += bs) {
			u64 blk;

			err = vol_map(sb, l->e[i].pref, l->e[i].lbn + k, &blk);
			if (!err)
				err = io_read(sb, blk, v + off);
		}
	if (!err && off < fe->size)
		err = -EIO;
	big_free(l);
	return err;
}

/* Write-once volume: the virtual allocation table, near the last recorded block */
static int load_vat(struct super_block *sb, struct u26_pmap *pm)
{
	const struct u26_pmap *ph = &SBI(sb)->vol.pmaps[pm->phys];
	u64 last = last_block(sb) + (SBI(sb)->pkt ? 0 : LW_SHORT), b;
	unsigned bs = sb->s_blocksize;

	for (b = last; b + 32 + LW_SHORT > last && b >= ph->start; b--) {
		struct buffer_head *bh = vol_bread(sb, b);
		u32 lbn = (u32)(b - ph->start), first, n, i;
		struct u26_fe fe;
		u8 *v;
		int err;

		if (!bh)
			continue;
		if (!u26_is_vat_fe((u8 *)bh->b_data, bs, lbn) || u26_parse_fe((u8 *)bh->b_data, bs, lbn, &fe) ||
		    fe.size > (64 << 20)) {
			brelse(bh);
			continue;
		}
		v = big_alloc((u32)fe.size + bs, GFP_KERNEL);
		err = v ? read_vat(sb, pm, (u8 *)bh->b_data, &fe, v) : -ENOMEM;
		brelse(bh);
		if (!err)
			err = u26_vat_entries(v, fe.size, &first, &n);
		if (!err && !(pm->vat = big_alloc((n ? n : 1) * sizeof(u32), GFP_KERNEL)))
			err = -ENOMEM;
		if (!err) {
			for (i = 0; i < n; i++)
				pm->vat[i] = U26_G32(v, first + 4 * i);
			pm->nvat = n;
			printk(KERN_INFO "udf26: virtual allocation table at block %lu, %u entries\n",
			       (unsigned long)b, n);
		}
		big_free(v);
		return err;
	}
	printk(KERN_ERR "udf26: no virtual allocation table near the last recorded block (%lu)\n", (unsigned long)last);
	return -EIO;
}

/* Sparable partition: the first readable copy of its sparing table */
static int load_sparing(struct super_block *sb, struct u26_pmap *pm)
{
	u32 bs = sb->s_blocksize, nb = (pm->table_size + bs - 1) / bs, max = pm->table_size / 8, i;
	u8 *buf;
	int t, err = -EIO;

	if (!pm->table_size || pm->table_size > (1 << 20) || !pm->ntables)
		return -EIO;
	pm->spare = big_alloc(2 * max * sizeof(u32), GFP_KERNEL);
	buf = big_alloc(nb * bs, GFP_KERNEL);
	if (!pm->spare || !buf) {
		big_free(buf);
		return -ENOMEM;
	}
	for (t = 0; t < pm->ntables; t++) {
		for (i = 0, err = 0; !err && i < nb; i++)
			err = io_read(sb, (u64)pm->table_loc[t] + i, buf + i * bs);
		if (!err)
			err = u26_sparing_table(buf, nb * bs, bs, pm->table_loc[t], pm->spare, max, &pm->nspare);
		if (!err)
			break;
		printk(KERN_WARNING "udf26: sparing table copy %d unreadable\n", t + 1);
	}
	big_free(buf);
	if (!err && pm->nspare)
		printk(KERN_INFO "udf26: %u packet(s) relocated by the drive's writer (sparing table)\n", pm->nspare);
	return err;
}

static int read_vds(struct super_block *sb, u32 loc, u32 bytes, struct u26_vds *v)
{
	u32 n = bytes >> sb->s_blocksize_bits, i;
	int r = 0;

	memset(v, 0, sizeof(*v));
	for (i = 0; i < n && i < 512 && r == 0; i++) {
		struct buffer_head *bh = vol_bread(sb, (u64)loc + i);

		if (!bh)
			return -EIO;
		r = u26_vds_add(v, (u8 *)bh->b_data, sb->s_blocksize, loc + i);
		if (u26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, U26_PVD, loc + i))
			SBI(sb)->pvd_loc = loc + i;
		brelse(bh);
	}
	return r < 0 ? r : v->have_lvd ? 0 : -EIO;
}

static void read_lvid(struct super_block *sb)
{
	struct sbinfo *s = SBI(sb);
	struct u26_vol *vol = &s->vol;
	u32 i;

	/* the last valid descriptor of the sequence is the current one */
	for (i = 0; i < vol->lvid_len && i < 64; i++) {
		struct buffer_head *bh = vol_bread(sb, (u64)vol->lvid_loc + i);
		int ok;

		if (!bh)
			break;
		ok = u26_tag_ok((u8 *)bh->b_data, sb->s_blocksize, U26_LVID, vol->lvid_loc + i) &&
		     !u26_lvid_space(vol, (u8 *)bh->b_data, sb->s_blocksize, &s->free_blocks, &s->total_blocks);
		brelse(bh);
		if (!ok)
			break;
	}
}

static int sector_size(kdev_t dev)
{
	return hardsect_size[MAJOR(dev)] && hardsect_size[MAJOR(dev)][MINOR(dev)] ? hardsect_size[MAJOR(dev)][MINOR(dev)] : 512;
}

static int find_anchor(struct super_block *sb, u32 *ml, u32 *mn, u32 *rl, u32 *rn)
{
	static const unsigned sizes[] = { 2048, 512, 1024, 4096 };
	static const int bits[] = { 11, 9, 10, 12 };
	struct sbinfo *s = SBI(sb);
	int i, c;

	for (i = 0; i < 4; i++) {
		u64 n, ss, lb, cand[5];

		if (sizes[i] < sector_size(s->dev) || u26_set_blocksize(s->dev, sizes[i]))
			continue;
		sb->s_blocksize = sizes[i];
		sb->s_blocksize_bits = bits[i];
		n = device_blocks(sb);
		ss = last_session(sb);
		lb = last_block(sb);
		if (!s->pkt && lb + 1 > n)       /* (a later session: past the first track) */
			n = reach(sb, lb + 1 + LW_SHORT);
		/* the last session's (multi-session discs), the first, near the recorded end, the device's end */
		cand[0] = ss ? ss + U26_ANCHOR : 0;
		cand[1] = U26_ANCHOR;
		cand[2] = lb > 256 ? lb - 256 : 0;
		cand[3] = n > 257 ? n - 1 - 256 : 0;
		cand[4] = n ? n - 1 : 0;
		for (c = 0; c < 5; c++) {
			struct buffer_head *bh;
			int ok;

			if (!cand[c] || cand[c] >= n || !(bh = vol_bread(sb, cand[c])))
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

/* ---- writing ---- */

/* Does the metadata mirror have blocks of its own (a copy to keep up to date)? */
static int mirror_is_copy(struct super_block *sb, struct u26_pmap *pm)
{
	u32 n, i, max = sb->s_blocksize / 8;
	struct buffer_head *bh;
	struct u26_ext *m;
	int copy = 1;

	if (pm->mirror_file == pm->meta_file)
		return 0;
	bh = vol_bread(sb, (u64)SBI(sb)->vol.pmaps[pm->phys].start + pm->mirror_file);
	m = big_alloc(max * sizeof(*m), GFP_KERNEL);
	if (bh && m && !u26_meta_extents((u8 *)bh->b_data, sb->s_blocksize, pm->mirror_file, m, max, &n) &&
	    n == pm->nmeta) {
		copy = 0;
		for (i = 0; i < n; i++)
			if (m[i].lbn != pm->meta[i].lbn || m[i].len != pm->meta[i].len)
				copy = 1;
	}
	big_free(m);
	if (bh)
		brelse(bh);
	return copy;
}

static int start_writing(struct super_block *sb)
{
	struct sbinfo *s = SBI(sb);
	int p, err;

	if (s->writable)
		return 0;
	if (s->pkt ? !pkt_writable(s->pkt) : pkt_optical(sb->s_bdev)) {
		printk(KERN_NOTICE "udf26: this disc cannot be written in this drive; mounting read-only\n");
		return -EROFS;
	}
	if (is_read_only(sb->s_dev) && !s->pkt)
		return -EROFS;
	for (p = 0; p < s->vol.npmaps; p++)
		if (s->vol.pmaps[p].kind == U26_PM_META)
			s->vol.pmaps[p].dup = mirror_is_copy(sb, &s->vol.pmaps[p]);
	if (!s->scratch && !(s->scratch = big_alloc(sb->s_blocksize, GFP_KERNEL)))
		return -ENOMEM;
	vol_lock(s);
	err = u26_rw_setup(&s->rw, &s->vol, &s->io);
	if (!err)
		err = u26_rw_sync(&s->rw, &s->vol, &s->io, 0, CURRENT_TIME, 0);         /* marked open */
	if (err)
		u26_rw_release(&s->rw, &s->io);
	else
		s->writable = 1;
	vol_unlock(s);
	if (err == -EUCLEAN)
		printk(KERN_NOTICE "udf26: the volume was not closed cleanly (repair it with fsck.udf26); "
		       "mounting read-only\n");
	else if (err == -EROFS)
		printk(KERN_NOTICE "udf26: this volume cannot be written yet (write-once, sparable, read-only partition "
		       "or a separate metadata mirror); mounting read-only\n");
	else if (err)
		printk(KERN_ERR "udf26: cannot prepare the volume for writing (%d); mounting read-only\n", err);
	else
		fsync_no_super(s->dev);
	return err;
}

/* The changed structures of the volume to the buffer cache */
static void sync_volume(struct super_block *sb, int close)
{
	struct sbinfo *s = SBI(sb);
	int err;

	if (!s->writable)
		return;
	vol_lock(s);
	err = u26_rw_sync(&s->rw, &s->vol, &s->io, close, CURRENT_TIME, 0);
	if (close) {
		u26_rw_release(&s->rw, &s->io);
		s->writable = 0;
	}
	vol_unlock(s);
	if (err)
		printk(KERN_ERR "udf26: cannot %s the volume (%d)\n", close ? "close" : "update", err);
}

int vol_flush(struct super_block *sb)
{
	struct sbinfo *s = SBI(sb);
	int err, e;

	sync_volume(sb, 0);
	err = fsync_no_super(s->dev);
	e = s->pkt ? pkt_flush(s->pkt) : 0;
	return err ? err : e;
}

static void stop_writing(struct super_block *sb)
{
	struct sbinfo *s = SBI(sb);

	if (!s->writable)
		return;
	fsync_no_super(s->dev);
	sync_volume(sb, 1);
	fsync_no_super(s->dev);
	if (s->pkt)
		pkt_flush(s->pkt);
}

/* From sync(2), and from kupdated every few seconds when something changed */
static void udf26_write_super(struct super_block *sb)
{
	sb->s_dirt = 0;
	sync_volume(sb, 0);
	if (SBI(sb)->pkt && strcmp(current->comm, "kupdated")) {        /* (the packet device keeps its own time) */
		fsync_no_super(SBI(sb)->dev);
		pkt_flush(SBI(sb)->pkt);
	}
	sb->s_dirt = 0;                 /* again: the packet device marks it when it is written to */
}

static int udf26_statfs(struct super_block *sb, struct statfs *st)
{
	struct sbinfo *s = SBI(sb);
	u64 free = s->free_blocks;
	int p;

	if (s->writable) {
		vol_lock(s);
		for (free = 0, p = 0; p < s->vol.npmaps; p++)
			if (s->vol.pmaps[p].kind == U26_PM_PHYS && s->rw.bm[p].loaded)
				free += s->rw.bm[p].bm.nfree;
		vol_unlock(s);
	}
	st->f_type = UDF26_MAGIC;
	st->f_bsize = sb->s_blocksize;
	st->f_blocks = s->total_blocks;
	st->f_bfree = st->f_bavail = free;
	st->f_namelen = 255 * 3;        /* 255 characters, UTF-8 */
	return 0;
}

static int udf26_remount(struct super_block *sb, int *flags, char *data)
{
	if (*flags & MS_RDONLY)
		stop_writing(sb);
	else if (SBI(sb)->pkt && pkt_write(SBI(sb)->pkt))
		return -EROFS;
	else if (start_writing(sb))
		return -EROFS;
	return 0;
}

static void free_sbi(struct super_block *sb)
{
	struct sbinfo *s = SBI(sb);
	int i;

	if (s->pkt)
		pkt_detach(s->pkt);
	for (i = 0; i < s->vol.npmaps; i++) {
		big_free(s->vol.pmaps[i].meta);
		big_free(s->vol.pmaps[i].vat);
		big_free(s->vol.pmaps[i].spare);
	}
	big_free(s->scratch);
	big_free(s);
	sb->u.generic_sbp = NULL;
}

static void udf26_put_super(struct super_block *sb)
{
	stop_writing(sb);
	free_sbi(sb);
}

static struct super_operations udf26_sops = {
	read_inode2:    node_read,
	write_inode:    node_write,
	delete_inode:   node_delete,
	clear_inode:    node_clear,
	put_super:      udf26_put_super,
	write_super:    udf26_write_super,
	statfs:         udf26_statfs,
	remount_fs:     udf26_remount,
};

/* The volume key, as udf26-unlock gives it: the bytes of a struct keyblob in hexadecimal */
static int read_key(char *hex, struct keyblob *k)
{
	u32 i, n = strlen(hex), v;
	int bad = n != 2 * sizeof(*k);

	for (i = 0; i < n; i++) {
		v = hex[i] >= '0' && hex[i] <= '9' ? hex[i] - '0' : (hex[i] | 32) >= 'a' && (hex[i] | 32) <= 'f' ? (hex[i] | 32) - 'a' + 10 : 16;
		bad |= v > 15;
		if (!bad)
			((u8 *)k)[i / 2] = (u8)(((u8 *)k)[i / 2] << 4 | v);
		hex[i] = 0;
	}
	return bad || memcmp(k->magic, "UDF26KEY", 8) || k->version != 1 ? -EINVAL : 0;
}

/* Options: "write", from the mount helper: an optical drive can only be opened
 * to read in Linux 2.4, and the mount is made read-write from here.
 * key=hex:DIGITS, from udf26-unlock: an encrypted medium. */
static int options(char *data, int *write, struct keyblob *key)
{
	char *o, *v;

	while (data && *data) {
		o = data;
		while (*data && *data != ',')
			data++;
		if (*data)
			*data++ = 0;
		v = strchr(o, '=');             /* (never in a message: it may be a secret) */
		if (v)
			*v++ = 0;
		if (!strcmp(o, "write")) {
			*write = 1;
		} else if (!strcmp(o, "key") && v && !strncmp(v, "hex:", 4)) {
			if (read_key(v + 4, key)) {
				printk(KERN_ERR "udf26: not a udf26 volume key (udf26-unlock gives it)\n");
				return -EINVAL;
			}
		} else if (*o) {
			printk(KERN_ERR "udf26: unknown option '%s'\n", o);
			return -EINVAL;
		}
	}
	return 0;
}

static struct super_block *udf26_read_super(struct super_block *sb, void *data, int silent)
{
	int write = !(sb->s_flags & MS_RDONLY), optical = pkt_optical(sb->s_bdev), i, err = -ENOMEM;
	struct u26_vds *v = big_alloc(sizeof(*v), GFP_KERNEL);
	struct sbinfo *s = big_alloc(sizeof(*s), GFP_KERNEL);
	u32 ml, mn, rl, rn;
	struct buffer_head *bh;
	struct u26_vol *vol;
	struct inode *root;
	struct keyblob key;
	u64 blk;

	memset(&key, 0, sizeof(key));
	if (!s || !v || options(data, &write, &key)) {
		big_free(v);
		big_free(s);
		return NULL;
	}
	vol = &s->vol;
	sb->u.generic_sbp = s;
	sema_init(&s->lock, 1);
	s->io.ctx = sb;
	s->io.read = io_read;
	s->io.write = io_write;
	s->io.alloc = io_alloc;
	s->io.free = io_free;
	s->dev = sb->s_dev;
	s->uid = current->fsuid;
	s->gid = current->fsgid;
	sb->s_magic = UDF26_MAGIC;
	sb->s_op = &udf26_sops;
	if (optical || key.version) {
		s->pkt = pkt_attach(sb, write, key.version ? &key : NULL, &s->dev);
		memset(&key, 0, sizeof(key));
		if (IS_ERR(s->pkt)) {
			err = PTR_ERR(s->pkt);
			printk(KERN_ERR "udf26: %s\n", err == -EBUSY ? "the drive is in use (already mounted?)"
							: "this device cannot be decrypted");
			s->pkt = NULL;
			goto fail;
		}
		sb->s_dev = s->dev;             /* what the kernel syncs, and its page buffers go to */
	}
	if (optical)
		sb->s_flags |= MS_NOATIME | MS_NODIRATIME;      /* reading should not write a disc */

	if ((err = find_anchor(sb, &ml, &mn, &rl, &rn))) {
		if (!silent)
			printk(KERN_INFO "udf26: no anchor volume descriptor pointer (not a UDF volume?)\n");
		goto fail;
	}
	sb->s_maxbytes = (unsigned long long)sb->s_blocksize << 31;
	vol->bs = sb->s_blocksize;
	vol->bits = sb->s_blocksize_bits;
	if ((err = read_vds(sb, ml, mn, v))) {
		printk(KERN_WARNING "udf26: main volume descriptor sequence unusable, trying the reserve\n");
		err = read_vds(sb, rl, rn, v);
	}
	if (!err)
		err = u26_parse_lvd(vol, v, sb->s_blocksize);
	if (err) {
		printk(KERN_ERR "udf26: unusable logical volume descriptor (%d)\n", err);
		goto fail;
	}
	if (s->pkt && s->pvd_loc)
		pkt_know(s->pkt, s->pvd_loc * (vol->bs / 2048));
	for (i = 0; i < vol->npmaps && !err; i++) {
		struct u26_pmap *pm = &vol->pmaps[i];

		if (pm->kind == U26_PM_VIRT)
			err = load_vat(sb, pm);
		else if (pm->kind == U26_PM_SPAR)
			err = load_sparing(sb, pm);
		else if (pm->kind == U26_PM_META && (err = load_meta_file(sb, pm, pm->meta_file))) {
			printk(KERN_WARNING "udf26: metadata file unreadable (%d), using its mirror\n", err);
			err = load_meta_file(sb, pm, pm->mirror_file);
		}
	}
	if (err)
		goto fail;
	read_lvid(sb);
	u26_dstring(v->volid, 32, s->volume_id, sizeof(s->volume_id));
	for (i = vol->npmaps - 1; i >= 0; i--)
		if (vol->pmaps[i].kind == U26_PM_PHYS)
			s->data_pref = s->fe_pref = i;
	for (i = 0; i < vol->npmaps; i++)
		if (vol->pmaps[i].kind == U26_PM_META)
			s->fe_pref = i;

	if ((err = vol_map(sb, vol->fsd_pref, vol->fsd_lbn, &blk)))
		goto fail;
	err = -EIO;
	if (!(bh = vol_bread(sb, blk)))
		goto fail;
	err = u26_fsd_root((u8 *)bh->b_data, sb->s_blocksize, vol->fsd_lbn, &s->root_lbn, &s->root_pref);
	brelse(bh);
	if (err) {
		printk(KERN_ERR "udf26: cannot read the file set descriptor\n");
		goto fail;
	}
	root = node_iget(sb, s->root_pref, s->root_lbn);
	if (IS_ERR(root)) {
		err = PTR_ERR(root);
		goto fail;
	}
	sb->s_root = d_alloc_root(root);
	if (!sb->s_root) {
		iput(root);
		err = -ENOMEM;
		goto fail;
	}
	big_free(v);
	if (write && !start_writing(sb))
		sb->s_flags &= ~MS_RDONLY;
	else
		sb->s_flags |= MS_RDONLY;
	printk(KERN_INFO "udf26: mounted '%s' %s (block size %lu)\n", s->volume_id,
	       sb->s_flags & MS_RDONLY ? "read-only" : "read-write", sb->s_blocksize);
	return sb;
fail:
	big_free(v);
	free_sbi(sb);
	return NULL;
}

static DECLARE_FSTYPE_DEV(udf26_type, "udf26", udf26_read_super);

static int __init udf26_init(void)
{
	int err = pkt_init();

	if (err)
		return err;
	err = register_filesystem(&udf26_type);
	if (err)
		pkt_exit();
	return err;
}

static void __exit udf26_exit(void)
{
	unregister_filesystem(&udf26_type);
	pkt_exit();
}

EXPORT_NO_SYMBOLS;
module_init(udf26_init);
module_exit(udf26_exit);
MODULE_DESCRIPTION("UDF 2.01 to 2.60, read and write (Linux 2.4)");
#ifdef MODULE_LICENSE
MODULE_LICENSE("GPL");
#endif
