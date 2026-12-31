/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vol.c - a volume: recognising and mounting it, telling it from another
 * disc, taking it away.
 */
#include "udf26w9x.h"

struct vol *vols;

/* The file entry at (pref, lbn), decoded; in v->scratch. */
int vol_fe(struct vol *v, u16 pref, u32 lbn, struct u26_fe *fe)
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
static int load_meta(struct vol *v, struct u26_pmap *pm, u32 lbn)
{
	u8 *b = block_get(v, (u64)v->vol.pmaps[pm->phys].start + lbn);
	u32 max = v->vol.bs / 8;

	if (!b)
		return -U26_EIO;
	zfree(pm->meta);
	pm->meta = zalloc(max * sizeof(*pm->meta));
	pm->meta_cap = max;
	return pm->meta ? u26_meta_extents(b, v->vol.bs, lbn, pm->meta, max, &pm->nmeta) : -U26_ENOMEM;
}

/* Contents of the VAT file whose entry is in v->scratch, into t (room for whole blocks). */
static int read_vat(struct vol *v, struct u26_pmap *pm, const struct u26_fe *fe, u8 *t)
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
	l = zalloc(sizeof(*l));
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
	zfree(l);
	return r ? r : off < fe->size ? -U26_EIO : 0;
}

/* Write-once volume: the Virtual Allocation Table, near the last recorded block. */
static int load_vat(struct vol *v, struct u26_pmap *pm)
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
		t = zalloc((u32)fe.size + v->vol.bs);
		if (!t)
			return -U26_ENOMEM;
		err = read_vat(v, pm, &fe, t);
		if (!err)
			err = u26_vat_entries(t, fe.size, &first, &n);
		if (!err && !(pm->vat = zalloc(n * sizeof(u32))))
			err = -U26_ENOMEM;
		for (i = 0; !err && i < n; i++)
			pm->vat[i] = U26_G32(t, first + 4 * i);
		if (!err) {
			pm->nvat = n;
			v->vat_blk = (u32)b;
		}
		zfree(t);
		return err;
	}
	return -U26_EIO;
}

/* Sparable partition: the first readable copy of its sparing table. */
static int load_sparing(struct vol *v, struct u26_pmap *pm)
{
	u32 bs = v->vol.bs, nb = (pm->table_size + bs - 1) / bs, max = pm->table_size / 8, i;
	int t, err = -U26_EIO;
	u8 *buf;

	if (!pm->table_size || pm->table_size > (1 << 20) || !pm->ntables)
		return -U26_EIO;
	pm->spare = zalloc(2 * max * sizeof(u32));
	buf = zalloc(nb * bs);
	if (!pm->spare || !buf) {
		zfree(buf);
		return -U26_ENOMEM;
	}
	for (t = 0; err && t < pm->ntables && t < 4; t++) {
		err = 0;
		for (i = 0; !err && i < nb; i++)
			err = io_read(v, (u64)pm->table_loc[t] + i, buf + i * bs);
		if (!err)
			err = u26_sparing_table(buf, nb * bs, bs, pm->table_loc[t], pm->spare, max, &pm->nspare);
	}
	zfree(buf);
	return err;
}

static int read_vds(struct vol *v, u32 loc, u32 bytes, struct u26_vds *d)
{
	u32 n = bytes / v->vol.bs, i;
	int r = 0;

	memset(d, 0, sizeof(*d));
	for (i = 0; i < n && i < 512 && r == 0; i++) {
		u8 *b = block_get(v, (u64)loc + i);
		if (!b)
			return -U26_EIO;
		if (u26_tag_ok(b, v->vol.bs, U26_PVD, loc + i) && !v->pvd_loc)
			v->pvd_loc = loc + i;
		r = u26_vds_add(d, b, v->vol.bs, loc + i);
	}
	return r < 0 ? r : d->have_lvd ? 0 : -U26_EIO;
}

static int load_volume(struct vol *v, u32 ml, u32 mn, u32 rl, u32 rn)
{
	struct u26_vol *vol = &v->vol;
	struct u26_vds *d = zalloc(sizeof(*d));
	unsigned bs = vol->bs, bits = vol->bits;
	struct u26_fe fe;
	u64 blk, top = 0;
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
	for (k = 0; !err && k < vol->npmaps; k++)       /* (nobody tells us the size of the medium) */
		if ((u64)vol->pmaps[k].start + vol->pmaps[k].length > top)
			top = (u64)vol->pmaps[k].start + vol->pmaps[k].length;
	if (!err && top < v->blocks)
		v->blocks = top;
	if (!err && v->wo && v->wo >> (vol->bits - v->sbits) < v->blocks)
		v->blocks = v->wo >> (vol->bits - v->sbits);   /* a write-once disc: as far as it is recorded */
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
		err = (b = block_get(v, blk)) ? u26_fsd_root(b, bs, vol->fsd_lbn, &v->root_lbn, &v->root_pref) : -U26_EIO;
	if (!err)
		err = vol_fe(v, v->root_pref, v->root_lbn, &fe);
	if (!err && fe.ftype != U26_FT_DIR)
		err = -U26_EUCLEAN;
	if (err) {
		zfree(d);
		return err;
	}
	/* space: the last valid descriptor of the integrity sequence */
	for (i = 0; i < vol->lvid_len && i < 64; i++) {
		b = block_get(v, (u64)vol->lvid_loc + i);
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
		u16 *w = zalloc(256 * sizeof(u16));
		memset(&f, 0, sizeof(f));
		f.name = d->lvd + 84;                   /* logical volume identifier */
		f.name_len = f.name[127] <= 127 ? f.name[127] : 0;
		if (w) {
			wide_name(&f, w);
			memcpy(v->label, w, 32 * sizeof(u16));
		}
		zfree(w);
	}
	/* a serial number: the primary volume descriptor's CRC and recording time */
	if ((b = block_get(v, v->pvd_loc)))
		v->serial = (U26_G32(b, 8) * 0x9E3779B1u) ^ U26_G32(b, 376) ^ U26_G32(b, 380) << 7;
	zfree(d);
	return 0;
}

/* ---- coming and going ---- */

/* The anchor, for each block size the sectors allow; 0 if it is not UDF. */
static int find_anchor(struct vol *v, u32 *ml, u32 *mn, u32 *rl, u32 *rn)
{
	static const u32 sizes[] = { 2048, 512, 1024, 4096 };
	int s;

	for (s = 0; s < 4; s++) {
		u32 bs = sizes[s];
		u8 *b;
		if (bs < v->sector)
			continue;
		v->vol.bs = bs;
		for (v->vol.bits = 9; (1u << v->vol.bits) < bs; v->vol.bits++)
			;
		cache_drop(v);                          /* (blocks of another size) */
		v->blocks = 0x100000000i64 >> (v->vol.bits - v->sbits);
		b = block_get(v, U26_ANCHOR);
		if (!b && (v->err == E_NOT_READY || v->err == E_WRONG_DISK))
			return 0;
		if (b && u26_tag_ok(b, bs, U26_AVDP, U26_ANCHOR)) {
			u26_avdp(b, ml, mn, rl, rn);
			v->anchor = U26_ANCHOR;
			return 1;
		}
	}
	return 0;
}

static void vol_free(struct vol *v)
{
	struct vol **p;
	int i;

	for (p = &vols; *p && *p != v; p = &(*p)->next)
		;
	if (*p)
		*p = v->next;
	nodes_purge(v, 1);
	cache_drop(v);
	u26_rw_release(&v->rw, &v->io);
	pkt_hold(v, 0);
	pkt_end(v);
	for (i = 0; i < U26_MAX_PMAPS; i++) {
		zfree(v->vol.pmaps[i].meta);
		zfree(v->vol.pmaps[i].vat);
		zfree(v->vol.pmaps[i].spare);
	}
	zfree(v->scratch);
	zfree(v);
}

static void *io_alloc(void *ctx, u32 bytes)
{
	return zalloc(bytes);
}

static void io_free(void *ctx, void *p)
{
	zfree(p);
}

/* What tells this disc from another: of its primary volume descriptor, the tag and the volume set identifier. */
static int read_ident(struct vol *v, u8 *out)
{
	u8 *b = block_get(v, v->pvd_loc);

	if (!b)
		return -1;
	memcpy(out, b, 32);
	memcpy(out + 32, b + 72, 64);
	return 0;
}

static int vol_open(struct vrp *p, u8 drive, struct vol **out)
{
	struct vol *v = zalloc(sizeof(*v));
	u32 ml, mn, rl, rn;
	int err = 0;

	if (!v)
		return E_NOT_ENOUGH_MEMORY;
	v->vrp = p;
	v->drive = drive;
	v->sector = p->block_size >= 512 && p->block_size <= 4096 ? p->block_size : 512;
	for (v->sbits = 9; (1u << v->sbits) < v->sector; v->sbits++)
		;
	v->io.ctx = v;
	v->io.read = io_read;
	v->io.write = io_write;
	v->io.alloc = io_alloc;
	v->io.free = io_free;
	v->scratch = zalloc(4096);
	if (v->scratch)
		pkt_wo(v);                              /* (a write-once disc: its sessions) */
	if (!v->scratch)
		err = E_NOT_ENOUGH_MEMORY;
	else if (!find_anchor(v, &ml, &mn, &rl, &rn))
		err = v->err == E_NOT_READY || v->err == E_WRONG_DISK ? v->err : E_NOT_DOS_DISK;
	else {
		err = load_volume(v, ml, mn, rl, rn);
		trace("udf26: drive %u: block size %u, %u blocks: %d, %d\n", drive, v->vol.bs, (u32)v->blocks, err, v->err);
		if (err || read_ident(v, v->ident))
			err = E_NOT_DOS_DISK;
	}
	if (err) {
		vol_free(v);
		return err;
	}
	*out = v;
	return 0;
}

/* IFSMgr has a volume of drive a2 nobody knows yet. */
static int mount(struct ioreq *r)
{
	struct vrp *p = (struct vrp *)r->a1.volh;
	struct vol *v, *old;
	int err;

	for (old = vols; old; old = old->next)
		if (old->drive == (u8)r->a2.ul && old->held && !old->gone) {
			/* its tray is locked by us: the same disc, and on a write-once one what is
			   not committed yet is not on it (read anew, it would not be found) */
			trace("udf26: drive %u: locked: the same disc\n", old->drive);
			r->rh = old->vrp;
			return E_VOLUME_EXISTS;
		}
	err = vol_open(p, (u8)r->a2.ul, &v);
	if (err)
		return err;
	for (old = vols; old; old = old->next)          /* back again, with files open? */
		if (old->drive == v->drive && !memcmp(old->ident, v->ident, sizeof(v->ident))) {
			trace("udf26: drive %u: the same disc\n", v->drive);
			vol_free(v);
			old->gone = 0;
			r->rh = old->vrp;
			return E_VOLUME_EXISTS;
		}
	if (start_writing(v)) {
		u26_rw_release(&v->rw, &v->io);
		memset(&v->rw, 0, sizeof(v->rw));
	}
	v->next = vols;
	vols = v;
	p->fsd_entry = (u32)fs_mount;
	p->fsd_hvol = (u32)v;
	v->mounted = 1;
	r->rh = v;
	r->a1.vfunc = &vol_funcs;
	r->sfn = 1;                                     /* IFSMgr keeps the names of files that programs replace */
	trace("udf26: drive %u: mounted %s, %u free blocks of %u\n", v->drive, v->writable ? "read-write" : "read-only",
	      (u32)v->free_blocks, (u32)v->total_blocks);
	return 0;
}

static struct vol *by_vrp(struct vrp *p)
{
	struct vol *v;

	for (v = vols; v && v->vrp != p; v = v->next)
		;
	return v;
}

/*
 * The volume tracker asks whether the disc in the drive is the one it was:
 * through its record, or through our own handle of it.
 */
static int verify(struct ioreq *r)
{
	struct vol *v = by_vrp((struct vrp *)r->a1.volh), *now;
	int err, same;

	if (!v)
		for (v = vols; v && (u32)v != r->a2.ul; v = v->next)
			;
	if (!v)
		return E_WRONG_DISK;
	if (v->held) {
		/* The tray is locked, and the drive only said that it is busy writing. No command can be sent from
		 * here: IOS waits for the answer. The disc is looked at before anything else is read or written. */
		trace("udf26: drive %u: verify: locked\n", v->drive);
		v->suspect = 1;
		return 0;
	}
	err = vol_open(v->vrp, v->drive, &now);
	if (err)
		return err == E_NOT_READY ? err : E_WRONG_DISK;
	same = !memcmp(now->ident, v->ident, sizeof(v->ident));
	vol_free(now);
	trace("udf26: drive %u: verify: %s\n", v->drive, same ? "the same" : "another disc");
	return same ? 0 : E_WRONG_DISK;
}

/* FS_MountVolume, and what the volume tracker calls by itself */
int __cdecl fs_mount(struct ioreq *r)
{
	struct vol *v;
	int err = E_INVALID_FUNCTION;

	enter();
	trace("udf26: mount request %u, drive %u, volume %x\n", r->flags, r->a2.ul, r->a1.volh);
	switch (r->flags) {
	case MOUNT:
		err = mount(r);
		break;
	case MOUNT_VERIFY:
		err = verify(r);
		break;
	case MOUNT_UNLOAD:
		v = by_vrp((struct vrp *)r->a1.volh);
		if (v) {
			v->gone = 1;
			vol_free(v);
		}
		err = 0;
		break;
	case MOUNT_MAP:
	case MOUNT_UNMAP:
		err = 0;
		break;
	}
	leave();
	return fail(r, err);
}
