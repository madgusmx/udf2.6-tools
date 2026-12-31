/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vol.c - a volume: recognising and mounting it, telling it from another
 * disc, taking it away, and reading its metadata (through a small cache).
 */
#include "udf26nt.h"

#define CLUSTER 32768u                  /* bytes of metadata read at a time */

/* What a core error means to Windows; a failed read has its own status. */
NTSTATUS vol_status(struct vcb *v, int err)
{
	if (err >= 0)
		return STATUS_SUCCESS;
	switch (-err) {
	case U26_EIO:
		return NT_SUCCESS(v->io_status) ? STATUS_FILE_CORRUPT_ERROR : v->io_status;
	case U26_EROFS:
		return STATUS_MEDIA_WRITE_PROTECTED;
	case U26_ENOMEM:
		return STATUS_INSUFFICIENT_RESOURCES;
	case U26_ENOSPC:
		return STATUS_DISK_FULL;
	case U26_ENAMETOOLONG:
		return STATUS_NAME_TOO_LONG;
	case U26_EOPNOTSUPP:
		return STATUS_NOT_SUPPORTED;
	default:
		return STATUS_DISK_CORRUPT_ERROR;
	}
}

/* ---- metadata blocks ---- */

static NTSTATUS write_out(struct vcb *v, struct bslot *s, u32 n)
{
	u64 first = s->blk - 1;
	NTSTATUS st;
	PMDL mdl;
	u32 i;

	for (i = 0; i < n; i++)
		memcpy(v->wbuf + i * v->vol.bs, s[i].data, v->vol.bs);
	mdl = IoAllocateMdl(v->wbuf, n * v->vol.bs, FALSE, FALSE, NULL);
	if (!mdl)
		return STATUS_INSUFFICIENT_RESOURCES;
	MmBuildMdlForNonPagedPool(mdl);
	st = vol_write(v, (LONGLONG)(first << v->vol.bits), mdl, 0, n * v->vol.bs);
	IoFreeMdl(mdl);
	if (NT_SUCCESS(st)) {
		for (i = 0; i < n; i++)
			s[i].dirty = FALSE;
	} else {
		trace("udf26: write of %u blocks at %u: %08x\n", n, (u32)first, (u32)st);
		v->io_status = st;
	}
	return st;
}

/* Changed blocks to the disc, those in a row together. */
NTSTATUS vol_flush_meta(struct vcb *v)
{
	u32 i, n, max = CLUSTER / v->vol.bs;
	NTSTATUS st = STATUS_SUCCESS, one;

	for (i = 0; i < CACHE_SLOTS; i += n) {
		n = 1;
		if (!v->cache[i].dirty)
			continue;
		while (n < max && i + n < CACHE_SLOTS && v->cache[i + n].dirty && v->cache[i + n].blk == v->cache[i].blk + n)
			n++;
		one = write_out(v, &v->cache[i], n);
		if (!NT_SUCCESS(one))
			st = one;
	}
	return st;
}

/* These blocks hold file data now: whatever metadata they had is no more. */
void vol_forget(struct vcb *v, u64 blk, u32 n)
{
	u32 i;

	for (i = 0; i < CACHE_SLOTS; i++) {
		struct bslot *s = &v->cache[i];
		if (s->blk > blk && s->blk <= blk + n) {
			s->blk = 0;
			s->dirty = FALSE;
		}
	}
}

static int cache_put(struct vcb *v, u64 blk, const u8 *data, BOOLEAN dirty)
{
	struct bslot *s = &v->cache[(u32)blk % CACHE_SLOTS];

	if (s->dirty && s->blk == blk + 1 && !dirty)
		return 0;                       /* what we have is newer */
	if (s->dirty && s->blk != blk + 1 && !NT_SUCCESS(write_out(v, s, 1)))
		return -U26_EIO;
	if (!s->data && !(s->data = ExAllocatePoolWithTag(PagedPool, v->vol.bs, TAG)))
		return -U26_ENOMEM;
	memcpy(s->data, data, v->vol.bs);
	s->blk = blk + 1;
	s->dirty = dirty;
	return 0;
}

/* Block blk, valid until the next call (v->res held, exclusive), or NULL. */
u8 *vol_block(struct vcb *v, u64 blk)
{
	struct bslot *s = &v->cache[(u32)blk % CACHE_SLOTS];
	u32 per = CLUSTER / v->vol.bs, n, i;
	u64 first = blk - (u32)blk % per;
	NTSTATUS st;

	if (s->blk == blk + 1)
		return s->data;
	if (blk >= v->blocks) {
		v->io_status = STATUS_SUCCESS;
		return NULL;
	}
	n = v->blocks - first < per ? (u32)(v->blocks - first) : per;
	st = vol_read_np(v, (LONGLONG)first * v->vol.bs, v->cluster, n * v->vol.bs, v->override);
	if (!NT_SUCCESS(st) && st != STATUS_VERIFY_REQUIRED) {
		first = blk;                    /* an unreadable neighbour is not our problem */
		n = 1;
		st = vol_read_np(v, (LONGLONG)first * v->vol.bs, v->cluster, v->vol.bs, v->override);
	}
	if (!NT_SUCCESS(st)) {
		trace("udf26: block %u: %08x\n", (u32)blk, (u32)st);
		v->io_status = st;
		return NULL;
	}
	for (i = 0; i < n; i++)
		if (cache_put(v, first + i, v->cluster + i * v->vol.bs, FALSE)) {
			if (NT_SUCCESS(v->io_status))
				v->io_status = STATUS_INSUFFICIENT_RESOURCES;
			return NULL;
		}
	return s->data;
}

static void cache_drop(struct vcb *v)
{
	u32 i;

	for (i = 0; v->cache && i < CACHE_SLOTS; i++) {
		pfree(v->cache[i].data);
		v->cache[i].data = NULL;
		v->cache[i].blk = 0;
		v->cache[i].dirty = FALSE;
	}
}

static int io_read(void *ctx, u64 block, u8 *buf)
{
	struct vcb *v = ctx;
	u8 *b = vol_block(v, block);

	if (!b)
		return -U26_EIO;
	memcpy(buf, b, v->vol.bs);
	return 0;
}

static int io_write(void *ctx, u64 block, const u8 *buf)
{
	struct vcb *v = ctx;

	return block >= v->blocks ? -U26_EIO : cache_put(v, block, buf, TRUE);
}

static void *io_alloc(void *ctx, u32 bytes)
{
	return palloc(bytes);
}

static void io_free(void *ctx, void *p)
{
	pfree(p);
}

/* The file entry at (pref, lbn), decoded; in v->scratch. */
int vol_fe(struct vcb *v, u16 pref, u32 lbn, struct u26_fe *fe)
{
	u64 blk;
	int err = u26_map(&v->vol, pref, lbn, &blk);

	if (!err)
		err = io_read(v, blk, v->scratch);
	return err ? err : u26_parse_fe(v->scratch, v->vol.bs, lbn, fe);
}

/* ---- reading the volume structures ---- */

struct ext_list {
	struct u26_ext e[64];
	int n;
};

static int ext_add(void *ctx, const struct u26_ext *e)
{
	struct ext_list *l = ctx;

	if (l->n == 64)
		return -U26_EOPNOTSUPP;
	l->e[l->n++] = *e;
	return 0;
}

/* The extents of the metadata (or mirror) file whose entry is at lbn of the physical partition. */
static int load_meta(struct vcb *v, struct u26_pmap *pm, u32 lbn)
{
	u8 *b = vol_block(v, (u64)v->vol.pmaps[pm->phys].start + lbn);
	u32 max = v->vol.bs / 8;

	if (!b)
		return -U26_EIO;
	pfree(pm->meta);
	pm->meta = palloc(max * sizeof(*pm->meta));
	pm->meta_cap = max;
	return pm->meta ? u26_meta_extents(b, v->vol.bs, lbn, pm->meta, max, &pm->nmeta) : -U26_ENOMEM;
}

/* Contents of the VAT file whose entry is in v->scratch, into t (room for whole blocks). */
static int read_vat(struct vcb *v, struct u26_pmap *pm, const struct u26_fe *fe, u8 *t)
{
	struct ext_list *l;
	struct u26_ext next;
	u32 off = 0, k;
	u64 blk;
	int r, i;

	if (fe->adtype == U26_AD_IN_ICB) {
		memcpy(t, v->scratch + fe->ad_off, (u32)fe->size);
		return 0;
	}
	l = palloc(sizeof(*l));
	if (!l)
		return -U26_ENOMEM;
	r = u26_parse_ads(v->scratch, fe->ad_off, fe->ad_len, fe->adtype, (u16)pm->phys, v->vol.bs, ext_add, l, &next);
	if (r == 1)
		r = -U26_EOPNOTSUPP;                    /* a VAT in one entry */
	for (i = 0; !r && i < l->n; i++)
		for (k = 0; !r && k < l->e[i].len && off < fe->size; k++, off += v->vol.bs) {
			r = u26_map(&v->vol, l->e[i].pref, l->e[i].lbn + k, &blk);
			if (!r)
				r = io_read(v, blk, t + off);
		}
	pfree(l);
	return r ? r : off < fe->size ? -U26_EIO : 0;
}

/* Write-once volume: the Virtual Allocation Table, near the last recorded block. */
static int load_vat(struct vcb *v, struct u26_pmap *pm)
{
	const struct u26_pmap *ph = &v->vol.pmaps[pm->phys];
	u64 last = v->blocks - 1, b;

	for (b = last; b + 32 > last && b > ph->start; b--) {
		u32 lbn = (u32)(b - ph->start), first, n, i;
		struct u26_fe fe;
		u8 *t;
		int err;

		if (io_read(v, b, v->scratch) || !u26_is_vat_fe(v->scratch, v->vol.bs, lbn) ||
		    u26_parse_fe(v->scratch, v->vol.bs, lbn, &fe) || fe.size > (16 << 20))
			continue;
		t = palloc((u32)fe.size + v->vol.bs);
		if (!t)
			return -U26_ENOMEM;
		err = read_vat(v, pm, &fe, t);
		if (!err)
			err = u26_vat_entries(t, fe.size, &first, &n);
		if (!err && !(pm->vat = palloc(n * sizeof(u32))))
			err = -U26_ENOMEM;
		for (i = 0; !err && i < n; i++)
			pm->vat[i] = U26_G32(t, first + 4 * i);
		if (!err) {
			pm->nvat = n;
			v->vat_blk = b;
		}
		pfree(t);
		return err;
	}
	return -U26_EIO;
}

/* Sparable partition: the first readable copy of its sparing table. */
static int load_sparing(struct vcb *v, struct u26_pmap *pm)
{
	u32 bs = v->vol.bs, nb = (pm->table_size + bs - 1) / bs, max = pm->table_size / 8, i;
	int t, err = -U26_EIO;
	u8 *buf;

	if (!pm->table_size || pm->table_size > (1 << 20) || !pm->ntables)
		return -U26_EIO;
	pm->spare = palloc(2 * max * sizeof(u32));
	buf = palloc(nb * bs);
	if (!pm->spare || !buf) {
		pfree(buf);
		return -U26_ENOMEM;
	}
	for (t = 0; err && t < pm->ntables && t < 4; t++) {
		err = 0;
		for (i = 0; !err && i < nb; i++)
			err = io_read(v, (u64)pm->table_loc[t] + i, buf + i * bs);
		if (!err)
			err = u26_sparing_table(buf, nb * bs, bs, pm->table_loc[t], pm->spare, max, &pm->nspare);
	}
	pfree(buf);
	return err;
}

static int read_vds(struct vcb *v, u32 loc, u32 bytes, struct u26_vds *d)
{
	u32 n = bytes / v->vol.bs, i;
	int r = 0;

	memset(d, 0, sizeof(*d));
	for (i = 0; i < n && i < 512 && r == 0; i++) {
		u8 *b = vol_block(v, (u64)loc + i);
		if (!b)
			return -U26_EIO;
		if (u26_tag_ok(b, v->vol.bs, U26_PVD, loc + i) && !v->pvd_loc)
			v->pvd_loc = loc + i;
		r = u26_vds_add(d, b, v->vol.bs, loc + i);
	}
	return r < 0 ? r : d->have_lvd ? 0 : -U26_EIO;
}

/* Start of the last session of a multi-session disc (0: none). */
static u32 last_session(struct vcb *v)
{
	CDROM_TOC_SESSION_DATA *t = nalloc(sizeof(*t));
	u32 a = 0;

	if (t && NT_SUCCESS(dev_ioctl(v->target, IOCTL_CDROM_GET_LAST_SESSION, NULL, 0, t, sizeof(*t), TRUE)) &&
	    t->FirstCompleteSession != t->LastCompleteSession)
		a = (u32)t->TrackData[0].Address[0] << 24 | (u32)t->TrackData[0].Address[1] << 16 |
		    (u32)t->TrackData[0].Address[2] << 8 | t->TrackData[0].Address[3];
	pfree(t);
	return a;
}

/* The anchor, for each block size the sectors allow; STATUS_UNRECOGNIZED_VOLUME if it is not UDF. */
static NTSTATUS find_anchor(struct vcb *v, u64 bytes, u32 *ml, u32 *mn, u32 *rl, u32 *rn)
{
	static const u32 sizes[] = { 2048, 512, 1024, 4096 };
	u32 ss = v->cdrom ? last_session(v) : 0;
	NTSTATUS st;
	int s, c;

	for (s = 0; s < 4; s++) {
		u32 bs = sizes[s];
		u64 n, cand[5];

		if (bs % v->sector)
			continue;
		n = u26_div(bytes, bs);
		cand[0] = ss ? (u64)ss + U26_ANCHOR : 0;
		cand[1] = U26_ANCHOR;
		cand[2] = n > 257 ? n - 1 - 256 : 0;
		cand[3] = n > 1 ? n - 1 : 0;
		cand[4] = n > 258 ? n - 2 - 256 : 0;
		for (c = 0; c < 5; c++) {
			if (!cand[c] || cand[c] >= n || cand[c] > 0xFFFFFFFFu)
				continue;
			st = vol_read_np(v, (LONGLONG)cand[c] * bs, v->cluster, bs, TRUE);
			if (!NT_SUCCESS(st)) {
				trace("udf26: anchor? block %u of %u: %08x\n", (u32)cand[c], (u32)n, (u32)st);
				if (IoIsErrorUserInduced(st))
					return st;              /* no disc: nothing to look at */
				continue;
			}
			if (u26_tag_ok(v->cluster, bs, U26_AVDP, (u32)cand[c])) {
				u26_avdp(v->cluster, ml, mn, rl, rn);
				v->anchor = (u32)cand[c];
				v->blocks = n;
				v->vol.bs = bs;
				for (v->vol.bits = 9; (1u << v->vol.bits) < bs; v->vol.bits++)
					;
				return STATUS_SUCCESS;
			}
		}
	}
	return STATUS_UNRECOGNIZED_VOLUME;
}

static int load_volume(struct vcb *v, u32 ml, u32 mn, u32 rl, u32 rn)
{
	struct u26_vol *vol = &v->vol;
	struct u26_vds *d = palloc(sizeof(*d));
	unsigned bs = vol->bs, bits = vol->bits;
	struct u26_fe fe;
	ULONG got;
	u64 blk;
	u32 i;
	u8 *b;
	int err, k;

	if (!d)
		return -U26_ENOMEM;
	err = read_vds(v, ml, mn, d);
	if (err)
		err = read_vds(v, rl, rn, d);
	if (!err)
		err = u26_parse_lvd(vol, d, bs);
	vol->bs = bs;
	vol->bits = bits;
	for (k = 0; !err && k < vol->npmaps; k++) {
		struct u26_pmap *pm = &vol->pmaps[k];
		if (pm->kind == U26_PM_VIRT)
			err = load_vat(v, pm);
		else if (pm->kind == U26_PM_SPAR)
			err = load_sparing(v, pm);
		else if (pm->kind == U26_PM_META && (err = load_meta(v, pm, pm->meta_file)))
			err = load_meta(v, pm, pm->mirror_file);
		trace("udf26: partition map %d: kind %d, start %u, length %u: %d\n", k, pm->kind, pm->start, pm->length, err);
	}
	if (!err)
		err = u26_map(vol, vol->fsd_pref, vol->fsd_lbn, &blk);
	if (!err)
		err = (b = vol_block(v, blk)) ? u26_fsd_root(b, bs, vol->fsd_lbn, &v->root_lbn, &v->root_pref) : -U26_EIO;
	if (!err)
		err = vol_fe(v, v->root_pref, v->root_lbn, &fe);
	if (!err && fe.ftype != U26_FT_DIR)
		err = -U26_EUCLEAN;
	if (err) {
		pfree(d);
		return err;
	}
	/* space: the last valid descriptor of the integrity sequence */
	for (i = 0; i < vol->lvid_len && i < 64; i++) {
		b = vol_block(v, (u64)vol->lvid_loc + i);
		if (!b || !u26_tag_ok(b, bs, U26_LVID, vol->lvid_loc + i) ||
		    u26_lvid_space(vol, b, bs, &v->free_blocks, &v->total_blocks))
			break;
	}
	if (!v->total_blocks || v->total_blocks > v->blocks)
		v->total_blocks = v->blocks;
	if (v->free_blocks > v->total_blocks)
		v->free_blocks = 0;
	/* the label, CS0 as names are */
	{
		struct u26_fid f;
		WCHAR w[256];
		memset(&f, 0, sizeof(f));
		f.name = d->lvd + 84;                   /* logical volume identifier */
		f.name_len = f.name[127] <= 127 ? f.name[127] : 0;
		got = wide_name(&f, w);
		if (got > 32)
			got = 32;
		memcpy(v->label, w, got * sizeof(WCHAR));
		v->label_len = (USHORT)(got * sizeof(WCHAR));
	}
	/* a serial number: the primary volume descriptor's CRC and recording time */
	if ((b = vol_block(v, v->pvd_loc)))
		v->serial = (U26_G32(b, 8) * 0x9E3779B1u) ^ U26_G32(b, 376) ^ U26_G32(b, 380) << 7;
	pfree(d);
	return 0;
}

/* ---- coming and going ---- */

static void vol_free(struct vcb *v)
{
	int i;

	pkt_end(v);
	if (v->cache)
		cache_drop(v);
	u26_rw_release(&v->rw, &v->io);
	for (i = 0; i < U26_MAX_PMAPS; i++) {
		pfree(v->vol.pmaps[i].meta);
		pfree(v->vol.pmaps[i].vat);
		pfree(v->vol.pmaps[i].spare);
	}
	pfree(v->cache);
	pfree(v->scratch);
	pfree(v->cluster);
	pfree(v->wbuf);
	pfree(v->ident);
	if (v->notify_sync)
		FsRtlNotifyUninitializeSync(&v->notify_sync);
	ExDeleteResourceLite(&v->res);
	IoDeleteDevice(v->self);
}

/* The size of the medium in bytes, and its sectors. */
static NTSTATUS device_size(struct vcb *v, u64 *bytes)
{
	struct { DISK_GEOMETRY g; GET_LENGTH_INFORMATION l; PARTITION_INFORMATION p; } *q = nalloc(sizeof(*q));
	NTSTATUS st;

	if (!q)
		return STATUS_INSUFFICIENT_RESOURCES;
	st = dev_ioctl(v->target, v->cdrom ? IOCTL_CDROM_GET_DRIVE_GEOMETRY : IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0,
		       &q->g, sizeof(q->g), TRUE);
	if (NT_SUCCESS(st)) {
		v->sector = q->g.BytesPerSector;
		if (v->sector < 512 || v->sector > 4096 || (v->sector & (v->sector - 1)))
			v->sector = v->cdrom ? 2048 : 512;
		*bytes = (u64)q->g.Cylinders.QuadPart * q->g.TracksPerCylinder * q->g.SectorsPerTrack * v->sector;
		if (NT_SUCCESS(dev_ioctl(v->target, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &q->l, sizeof(q->l), TRUE)))
			*bytes = (u64)q->l.Length.QuadPart;
		else if (!v->cdrom && NT_SUCCESS(dev_ioctl(v->target, IOCTL_DISK_GET_PARTITION_INFO, NULL, 0, &q->p,
							   sizeof(q->p), TRUE)))
			*bytes = (u64)q->p.PartitionLength.QuadPart;
	}
	pfree(q);
	return st;
}

/* The blocks that tell this disc from another: its anchor and its primary volume descriptor. */
static NTSTATUS read_ident(struct vcb *v, u8 *out)
{
	u32 bs = v->vol.bs;
	NTSTATUS st = vol_read_np(v, (LONGLONG)v->anchor * bs, v->cluster, bs, TRUE);

	if (NT_SUCCESS(st)) {
		memcpy(out, v->cluster, bs);
		st = vol_read_np(v, (LONGLONG)v->pvd_loc * bs, v->cluster, bs, TRUE);
		memcpy(out + bs, v->cluster, bs);
	}
	return st;
}

NTSTATUS vol_mount(PDEVICE_OBJECT target, PVPB vpb)
{
	PDEVICE_OBJECT dev, real = vpb->RealDevice;
	struct vcb *v;
	u32 ml = 0, mn = 0, rl = 0, rn = 0;
	u64 bytes = 0;
	NTSTATUS st;
	KIRQL q;
	int err;

	st = IoCreateDevice(g.driver, sizeof(*v), NULL,
			    real->DeviceType == FILE_DEVICE_CD_ROM ? FILE_DEVICE_CD_ROM_FILE_SYSTEM : FILE_DEVICE_DISK_FILE_SYSTEM,
			    0, FALSE, &dev);
	if (!NT_SUCCESS(st))
		return st;
	v = dev->DeviceExtension;
	memset(v, 0, sizeof(*v));
	v->self = dev;
	v->target = target;
	v->vpb = vpb;
	v->cdrom = real->DeviceType == FILE_DEVICE_CD_ROM;
	v->removable = v->cdrom || (real->Characteristics & FILE_REMOVABLE_MEDIA);
	v->override = TRUE;
	ExInitializeResourceLite(&v->res);
	InitializeListHead(&v->fcbs);
	InitializeListHead(&v->ccbs);
	InitializeListHead(&v->notify_list);
	v->io.ctx = v;
	v->io.read = io_read;
	v->io.write = io_write;
	v->io.alloc = io_alloc;
	v->io.free = io_free;
	v->cluster = nalloc(CLUSTER);
	v->wbuf = nalloc(CLUSTER);
	v->cache = palloc(CACHE_SLOTS * sizeof(*v->cache));
	v->scratch = palloc(4096);
	v->ident = palloc(2 * 4096);
	st = v->cluster && v->wbuf && v->cache && v->scratch && v->ident ? device_size(v, &bytes) : STATUS_INSUFFICIENT_RESOURCES;
	if (NT_SUCCESS(st) && v->cdrom) {
		u64 wo = pkt_wo_end(v) * v->sector;

		if (wo > bytes) {
			trace("udf26: the disc ends at sector %u; Windows says %u\n", (u32)u26_div(wo, v->sector),
			      (u32)u26_div(bytes, v->sector));
			v->wo_from = bytes;
			bytes = wo;
		}
	}
	if (NT_SUCCESS(st))
		st = find_anchor(v, bytes, &ml, &mn, &rl, &rn);
	if (NT_SUCCESS(st)) {
		err = load_volume(v, ml, mn, rl, rn);
		trace("udf26: anchor at %u, block size %u, %u blocks: %d, io %08x\n", v->anchor, v->vol.bs, (u32)v->blocks,
		      err, (u32)v->io_status);
		if (err)
			st = STATUS_UNRECOGNIZED_VOLUME;        /* another driver may know better */
	}
	if (NT_SUCCESS(st))
		st = read_ident(v, v->ident);
	if (NT_SUCCESS(st))
		FsRtlNotifyInitializeSync(&v->notify_sync);
	if (!NT_SUCCESS(st)) {
		trace("udf26: not mounted: %08x (%u bytes of %u)\n", (u32)st, (u32)u26_div(bytes, v->sector ? v->sector : 2048),
		      v->sector);
		vol_free(v);
		return IoIsErrorUserInduced(st) || st == STATUS_INSUFFICIENT_RESOURCES ? st : STATUS_UNRECOGNIZED_VOLUME;
	}
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (!NT_SUCCESS(vol_start_writing(v)))
		u26_rw_release(&v->rw, &v->io);
	ExReleaseResourceLite(&v->res);
	v->override = FALSE;
	dev->StackSize = target->StackSize + 1;
	dev->SectorSize = (USHORT)v->sector;
	dev->AlignmentRequirement = target->AlignmentRequirement;
	dev->Flags |= DO_DIRECT_IO;
	dev->Flags &= ~DO_DEVICE_INITIALIZING;
	real->Flags &= ~DO_VERIFY_VOLUME;
	vpb->SerialNumber = v->serial;
	vpb->VolumeLabelLength = v->label_len;
	memcpy(vpb->VolumeLabel, v->label, v->label_len);
	IoAcquireVpbSpinLock(&q);
	vpb->DeviceObject = dev;
	vpb->ReferenceCount++;                          /* ours: see vol_reap */
	IoReleaseVpbSpinLock(q);
	InsertTailList(&g.vcbs, &v->link);              /* g.res is held */
	trace("udf26: mounted %s, %u free blocks of %u\n", v->writable ? "read-write" : "read-only",
	      (u32)v->free_blocks, (u32)v->total_blocks);
	return STATUS_SUCCESS;
}

/*
 * The volume is no more (g.res and v->res held, exclusive): what is open
 * stays open but fails. swap: the drive gets a new volume parameter block,
 * so that the next open mounts what is there.
 */
void vol_kill(struct vcb *v, BOOLEAN swap)
{
	PVPB vpb = v->vpb, fresh = NULL;
	KIRQL q;

	if (v->dead)
		return;
	trace("udf26: volume gone (%d handles, %d objects)\n", v->handles, v->objects);
	v->dead = TRUE;
	v->writable = v->open = FALSE;
	fcb_purge(v);
	if (swap)
		fresh = nalloc(sizeof(*fresh));
	IoAcquireVpbSpinLock(&q);
	if (fresh && vpb->RealDevice->Vpb == vpb) {
		fresh->Type = IO_TYPE_VPB;
		fresh->Size = sizeof(*fresh);
		fresh->RealDevice = vpb->RealDevice;
		fresh->Flags = vpb->Flags & VPB_REMOVE_PENDING;
		vpb->RealDevice->Vpb = fresh;
		fresh = NULL;
	}
	IoReleaseVpbSpinLock(q);
	pfree(fresh);
	vol_reap();
}

/*
 * Dead volumes nobody refers to are freed, by a system thread: the last
 * close still uses the volume's parameter block after we complete it.
 */
static VOID NTAPI reap(PDEVICE_OBJECT d, PVOID ctx)
{
	LARGE_INTEGER t;
	PLIST_ENTRY e, next;
	BOOLEAN again = TRUE;
	int tries;

	t.QuadPart = -100 * 10000;
	InterlockedExchange(&g.reaping, 0);
	for (tries = 0; again && tries < 100; tries++) {
		again = FALSE;
		KeDelayExecutionThread(KernelMode, FALSE, &t);
		FsRtlEnterFileSystem();
		ExAcquireResourceExclusiveLite(&g.res, TRUE);
		for (e = g.vcbs.Flink; e != &g.vcbs; e = next) {
			struct vcb *v = CONTAINING_RECORD(e, struct vcb, link);
			PVPB vpb = v->vpb;
			BOOLEAN orphan = FALSE;
			KIRQL q;

			next = e->Flink;
			if (!v->dead || v->objects)
				continue;
			IoAcquireVpbSpinLock(&q);
			if (vpb->ReferenceCount == 1) {
				vpb->ReferenceCount = 0;
				vpb->DeviceObject = NULL;
				vpb->Flags &= ~(VPB_MOUNTED | VPB_LOCKED);
				orphan = vpb->RealDevice->Vpb != vpb;
			} else {
				vpb = NULL;
			}
			IoReleaseVpbSpinLock(q);
			if (!vpb) {
				again = TRUE;
				continue;
			}
			RemoveEntryList(e);
			trace("udf26: volume freed%s\n", orphan ? " with its parameter block" : "");
			if (orphan)
				ExFreePool(vpb);
			vol_free(v);
		}
		ExReleaseResourceLite(&g.res);
		FsRtlExitFileSystem();
	}
}

void vol_reap(void)
{
	if (!InterlockedExchange(&g.reaping, 1))
		IoQueueWorkItem(g.reaper, reap, DelayedWorkQueue, NULL);
}

/* IRP_MN_VERIFY_VOLUME (g.res held): is it still our disc? */
NTSTATUS vol_verify(struct vcb *v, PVPB vpb)
{
	NTSTATUS st = STATUS_WRONG_VOLUME;
	u8 *now = palloc(2 * 4096);

	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (!now)
		st = STATUS_INSUFFICIENT_RESOURCES;
	else if (!v->dead) {
		st = read_ident(v, now);
		if (NT_SUCCESS(st))
			st = memcmp(now, v->ident, 2 * v->vol.bs) ? STATUS_WRONG_VOLUME : STATUS_SUCCESS;
		else if (!IoIsErrorUserInduced(st))
			st = STATUS_WRONG_VOLUME;
	}
	trace("udf26: verify: %08x\n", (u32)st);
	if (NT_SUCCESS(st))
		vpb->RealDevice->Flags &= ~DO_VERIFY_VOLUME;
	else if (st == STATUS_WRONG_VOLUME)
		vol_kill(v, FALSE);                     /* the I/O manager replaces the parameter block */
	ExReleaseResourceLite(&v->res);
	pfree(now);
	return st;
}

/* Before using a removable volume: ask the drive whether the disc changed. No locks held. */
NTSTATUS vol_check(struct vcb *v)
{
	PDEVICE_OBJECT real = v->vpb->RealDevice;
	NTSTATUS st;

	if (v->dead)
		return STATUS_FILE_INVALID;
	if (!v->removable && !(real->Flags & DO_VERIFY_VOLUME))
		return STATUS_SUCCESS;
	/* being written, with its tray locked: a busy drive would only say that it is not ready (pkt.c keeps watch) */
	if (v->plen && v->open && !(real->Flags & DO_VERIFY_VOLUME))
		return STATUS_SUCCESS;
	st = dev_ioctl(v->target, v->cdrom ? IOCTL_CDROM_CHECK_VERIFY : IOCTL_DISK_CHECK_VERIFY, NULL, 0, NULL, 0, FALSE);
	/* the class driver also leaves a flag, and may answer this question with success even so */
	if (st == STATUS_VERIFY_REQUIRED || (NT_SUCCESS(st) && (real->Flags & DO_VERIFY_VOLUME))) {
		IoSetDeviceToVerify(PsGetCurrentThread(), NULL);
		st = IoVerifyVolume(real, FALSE);
		trace("udf26: IoVerifyVolume: %08x, %s\n", (u32)st, v->dead ? "another disc" : "the same disc");
	}
	if (v->dead)
		return STATUS_WRONG_VOLUME;
	return st;
}
