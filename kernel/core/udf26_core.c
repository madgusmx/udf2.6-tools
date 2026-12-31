/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_core.c - Portable core of the udf26 file system (see udf26_core.h).
 * C89, no kernel API.
 */
#include "udf26_core.h"

/* descriptor tag */
#define TAG_IDENT       0
#define TAG_CHECKSUM    4
#define TAG_CRC         8
#define TAG_CRC_LEN     10
#define TAG_LOCATION    12
#define TAG_SIZE        16

/* volume structures */
#define AVDP_MAIN_VDS   16
#define AVDP_RES_VDS    24
#define PVD_VDS_NUM     16
#define PVD_VOLUME_ID   24
#define PD_NUMBER       22
#define PD_START        188
#define PD_LENGTH       192
#define PD_UNALLOC_BM   64
#define PD_ACCESS       184
#define PMM_BITMAP_FILE 48
#define PMM_ALLOC_UNIT  52
#define PMM_ALIGN_UNIT  56
#define LVD_BLOCK_SIZE  212
#define LVD_FSD         248
#define LVD_NUM_PMAPS   268
#define LVD_INTEGRITY   432
#define LVD_PMAPS       440
#define PM1_PARTNUM     4
#define PM2_IDENT       5
#define PM2_PARTNUM     38
#define PMM_META_FILE   40
#define PMM_MIRROR_FILE 44
#define PMS_PACKET_LEN  40
#define PMS_NUM_TABLES  42
#define PMS_TABLE_SIZE  44
#define PMS_TABLE_LOCS  48
#define LVID_NUM_PARTS  72
#define LVID_TABLES     80
#define FSD_ROOT_ICB    400

/* file entries */
#define ICB_FILE_TYPE   27
#define ICB_FLAGS       34
#define FE_UID          36
#define FE_GID          40
#define FE_PERMS        44
#define FE_LINKS        48
#define FE_INFO_LEN     56
#define FE_BLOCKS       64
#define FE_ATIME        72
#define FE_MTIME        84
#define FE_ATTRTIME     96
#define FE_EA_LEN       168
#define FE_AD_LEN       172
#define FE_SIZE         176
#define EFE_BLOCKS      72
#define EFE_ATIME       80
#define EFE_MTIME       92
#define EFE_ATTRTIME    116
#define EFE_EA_LEN      208
#define EFE_AD_LEN      212
#define EFE_SIZE        216
#define AED_AD_LEN      20
#define AED_SIZE        24
#define EXT_LEN_MASK    0x3FFFFFFFu

/* FID */
#define FID_CHARS       18
#define FID_NAME_LEN    19
#define FID_ICB         20
#define FID_IU_LEN      36
#define FID_IU          38

/* ------------------------------------------------------------------------- */
/* CRC-ITU-T (CCITT, polynomial 0x1021, initial 0), as UDF uses it          */
/* ------------------------------------------------------------------------- */

static u16 crc_itu(const u8 *p, unsigned n)
{
	u16 crc = 0;
	unsigned i;
	int b;

	for (i = 0; i < n; i++) {
		crc ^= (u16)p[i] << 8;
		for (b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (u16)(crc << 1 ^ 0x1021) : (u16)(crc << 1);
	}
	return crc;
}

int u26_tag_ok(const u8 *b, unsigned bs, int ident, u32 loc)
{
	u8 sum = 0;
	unsigned i;
	u16 crclen;

	for (i = 0; i < TAG_SIZE; i++)
		if (i != TAG_CHECKSUM)
			sum = (u8)(sum + b[i]);
	if (sum != b[TAG_CHECKSUM])
		return 0;
	if (ident >= 0 && U26_G16(b, TAG_IDENT) != ident)
		return 0;
	if (U26_G32(b, TAG_LOCATION) != loc)
		return 0;
	crclen = U26_G16(b, TAG_CRC_LEN);
	if (TAG_SIZE + (unsigned)crclen > bs)
		return 0;
	return crc_itu(b + TAG_SIZE, crclen) == U26_G16(b, TAG_CRC);
}

int u26_avdp(const u8 *b, u32 *main_loc, u32 *main_len, u32 *res_loc, u32 *res_len)
{
	*main_len = U26_G32(b, AVDP_MAIN_VDS);
	*main_loc = U26_G32(b, AVDP_MAIN_VDS + 4);
	*res_len = U26_G32(b, AVDP_RES_VDS);
	*res_loc = U26_G32(b, AVDP_RES_VDS + 4);
	return 0;
}

int u26_vds_add(struct u26_vds *v, const u8 *b, unsigned bs, u32 loc)
{
	int id = U26_G16(b, TAG_IDENT);

	if (!u26_tag_ok(b, bs, -1, loc))
		return v->have_lvd ? 1 : -U26_EIO;
	switch (id) {
	case U26_PVD:
		if (U26_G32(b, PVD_VDS_NUM) >= v->pvd_num) {
			v->pvd_num = U26_G32(b, PVD_VDS_NUM);
			memcpy(v->volid, b + PVD_VOLUME_ID, 32);
		}
		break;
	case U26_PD:
		if (v->npd < U26_MAX_PMAPS) {
			v->pd[v->npd].num = U26_G16(b, PD_NUMBER);
			v->pd[v->npd].start = U26_G32(b, PD_START);
			v->pd[v->npd].length = U26_G32(b, PD_LENGTH);
			v->pd[v->npd].access = U26_G32(b, PD_ACCESS);
			v->pd[v->npd].bm_bytes = U26_G32(b, PD_UNALLOC_BM) & EXT_LEN_MASK;
			v->pd[v->npd].bm_lbn = U26_G32(b, PD_UNALLOC_BM + 4);
			v->npd++;
		}
		break;
	case U26_LVD:
		memcpy(v->lvd, b, bs < sizeof(v->lvd) ? bs : sizeof(v->lvd));
		v->have_lvd = 1;
		break;
	case U26_TD:
		return 1;
	}
	return 0;
}

int u26_parse_lvd(struct u26_vol *vol, const struct u26_vds *v, unsigned bs)
{
	const u8 *l = v->lvd;
	u32 nmaps = U26_G32(l, LVD_NUM_PMAPS), off = LVD_PMAPS, i;
	unsigned lim = bs < sizeof(v->lvd) ? bs : sizeof(v->lvd);
	int k, j;

	if (!v->have_lvd || U26_G32(l, LVD_BLOCK_SIZE) != bs)
		return -U26_EINVAL;
	if (nmaps > U26_MAX_PMAPS)
		nmaps = U26_MAX_PMAPS;
	for (i = 0; i < nmaps; i++) {
		const u8 *m = l + off;
		struct u26_pmap *pm = &vol->pmaps[i];
		u16 partnum;

		if (off + 2 > lim || !m[1] || off + m[1] > lim)
			return -U26_EIO;
		memset(pm, 0, sizeof(*pm));
		if (m[0] == 1) {
			pm->kind = U26_PM_PHYS;
			partnum = U26_G16(m, PM1_PARTNUM);
		} else if (m[0] == 2) {
			partnum = U26_G16(m, PM2_PARTNUM);
			if (!memcmp(m + PM2_IDENT, "*UDF Metadata Partition", 23)) {
				pm->kind = U26_PM_META;
				pm->meta_file = U26_G32(m, PMM_META_FILE);
				pm->mirror_file = U26_G32(m, PMM_MIRROR_FILE);
				pm->bitmap_file = U26_G32(m, PMM_BITMAP_FILE);
				pm->alloc_unit = U26_G32(m, PMM_ALLOC_UNIT);
				pm->align_unit = U26_G16(m, PMM_ALIGN_UNIT);
			} else if (!memcmp(m + PM2_IDENT, "*UDF Virtual Partition", 22)) {
				pm->kind = U26_PM_VIRT;
			} else if (!memcmp(m + PM2_IDENT, "*UDF Sparable Partition", 23)) {
				int t;
				pm->kind = U26_PM_SPAR;
				pm->packet = U26_G16(m, PMS_PACKET_LEN);
				pm->ntables = m[PMS_NUM_TABLES];
				pm->table_size = U26_G32(m, PMS_TABLE_SIZE);
				if (pm->ntables > 4)
					pm->ntables = 4;
				for (t = 0; t < pm->ntables; t++)
					pm->table_loc[t] = U26_G32(m, PMS_TABLE_LOCS + 4 * t);
			} else {
				return -U26_EOPNOTSUPP;
			}
		} else {
			return -U26_EIO;
		}
		pm->partnum = partnum;
		for (k = 0; k < v->npd && v->pd[k].num != partnum; k++)
			;
		if (k == v->npd)
			return -U26_EIO;
		pm->start = v->pd[k].start;
		pm->length = v->pd[k].length;
		pm->access = v->pd[k].access;
		pm->bm_bytes = v->pd[k].bm_bytes;
		pm->bm_lbn = v->pd[k].bm_lbn;
		off += m[1];
	}
	vol->npmaps = (int)nmaps;
	for (i = 0; i < nmaps; i++) {
		struct u26_pmap *pm = &vol->pmaps[i];
		if (pm->kind != U26_PM_META && pm->kind != U26_PM_VIRT)
			continue;
		for (j = 0; j < vol->npmaps; j++)
			if ((vol->pmaps[j].kind == U26_PM_PHYS || vol->pmaps[j].kind == U26_PM_SPAR) &&
			    vol->pmaps[j].partnum == pm->partnum)
				break;
		if (j == vol->npmaps)
			return -U26_EIO;
		pm->phys = j;
	}
	vol->serial = U26_G16(l, 6);
	vol->fsd_lbn = U26_G32(l, LVD_FSD + 4);
	vol->fsd_pref = U26_G16(l, LVD_FSD + 8);
	vol->lvid_len = U26_G32(l, LVD_INTEGRITY) >> vol->bits;
	vol->lvid_loc = U26_G32(l, LVD_INTEGRITY + 4);
	return 0;
}

int u26_lvid_space(const struct u26_vol *vol, const u8 *b, unsigned bs, u64 *free_blocks, u64 *total)
{
	u32 np = U26_G32(b, LVID_NUM_PARTS), p;

	if (LVID_TABLES + 8 * (u64)np > bs)
		return -U26_EIO;
	*free_blocks = *total = 0;
	for (p = 0; p < np; p++) {
		u32 f = U26_G32(b, LVID_TABLES + 4 * p), s = U26_G32(b, LVID_TABLES + 4 * (np + p));
		if ((int)p < vol->npmaps && vol->pmaps[p].kind == U26_PM_META)
			continue;           /* metadata blocks belong to the physical partition */
		if (f != 0xFFFFFFFFu)
			*free_blocks += f;
		if (s != 0xFFFFFFFFu)
			*total += s;
	}
	return 0;
}

int u26_fsd_root(const u8 *b, unsigned bs, u32 loc, u32 *root_lbn, u16 *root_pref)
{
	if (!u26_tag_ok(b, bs, U26_FSD, loc))
		return -U26_EIO;
	*root_lbn = U26_G32(b, FSD_ROOT_ICB + 4);
	*root_pref = U26_G16(b, FSD_ROOT_ICB + 8);
	return 0;
}

int u26_map(const struct u26_vol *vol, u16 pref, u32 lbn, u64 *block)
{
	const struct u26_pmap *pm;
	u32 pos = 0, i;

	if (pref >= vol->npmaps)
		return -U26_EIO;
	pm = &vol->pmaps[pref];
	switch (pm->kind) {
	case U26_PM_SPAR:
		if (lbn >= pm->length)
			return -U26_EIO;
		if (pm->packet) {
			u32 pkt = lbn / pm->packet * pm->packet;
			for (i = 0; i < pm->nspare; i++)
				if (pm->spare[2 * i] == pkt) {
					*block = (u64)pm->spare[2 * i + 1] + (lbn - pkt);
					return 0;
				}
		}
		*block = (u64)pm->start + lbn;
		return 0;
	case U26_PM_PHYS:
		if (lbn >= pm->length)
			return -U26_EIO;
		*block = (u64)pm->start + lbn;
		return 0;
	case U26_PM_VIRT:
		if (lbn >= pm->nvat || pm->vat[lbn] >= U26_VAT_NEW ||
		    pm->vat[lbn] >= vol->pmaps[pm->phys].length)
			return -U26_EIO;
		*block = (u64)vol->pmaps[pm->phys].start + pm->vat[lbn];
		return 0;
	case U26_PM_META:
		for (i = 0; i < pm->nmeta; i++) {
			if (lbn < pos + pm->meta[i].len) {
				*block = (u64)vol->pmaps[pm->phys].start + pm->meta[i].lbn + (lbn - pos);
				return 0;
			}
			pos += pm->meta[i].len;
		}
		return -U26_EIO;
	default:
		return -U26_EOPNOTSUPP;
	}
}

int u26_wmap(const struct u26_vol *vol, u16 pref, u32 lbn, u64 *block)
{
	struct u26_app *a = vol->app;
	struct u26_pmap *pm;
	const struct u26_pmap *ph;
	u32 cur;

	if (!a)
		return u26_map(vol, pref, lbn, block);
	if (pref >= vol->npmaps)
		return -U26_EIO;
	pm = (struct u26_pmap *)&vol->pmaps[pref];
	if ((int)pref == a->phys) {
		if (lbn < a->frozen)
			return -U26_EROFS;      /* on the disc already */
		return u26_map(vol, pref, lbn, block);
	}
	if ((int)pref != a->virt || lbn >= pm->nvat)
		return -U26_EROFS;
	ph = &vol->pmaps[a->phys];
	cur = pm->vat[lbn];
	if (cur >= ph->length || cur < a->frozen) {     /* unused, or on the disc: the next writable block */
		if (a->nwa >= ph->length)
			return -U26_ENOSPC;
		cur = pm->vat[lbn] = a->nwa++;
	}
	a->changed = 1;
	*block = (u64)ph->start + cur;
	return 0;
}

int u26_parse_fe(const u8 *b, unsigned bs, u32 loc, struct u26_fe *fe)
{
	int id = U26_G16(b, TAG_IDENT), efe;
	u32 ea, ad, off;

	if ((id != U26_FE && id != U26_EFE) || !u26_tag_ok(b, bs, id, loc))
		return -U26_EIO;
	efe = id == U26_EFE;
	ea = U26_G32(b, efe ? EFE_EA_LEN : FE_EA_LEN);
	ad = U26_G32(b, efe ? EFE_AD_LEN : FE_AD_LEN);
	off = (efe ? EFE_SIZE : FE_SIZE) + ea;
	if (ea > bs || ad > bs || off + ad > bs)
		return -U26_EIO;
	fe->ftype = b[ICB_FILE_TYPE];
	fe->adtype = (u8)(U26_G16(b, ICB_FLAGS) & 7);
	fe->icbflags = (u16)(U26_G16(b, ICB_FLAGS) & ~7u);
	fe->uid = U26_G32(b, FE_UID);
	fe->gid = U26_G32(b, FE_GID);
	fe->perms = U26_G32(b, FE_PERMS);
	fe->links = U26_G16(b, FE_LINKS);
	fe->size = U26_G64(b, FE_INFO_LEN);
	fe->blocks = U26_G64(b, efe ? EFE_BLOCKS : FE_BLOCKS);
	fe->atime = b + (efe ? EFE_ATIME : FE_ATIME);
	fe->mtime = b + (efe ? EFE_MTIME : FE_MTIME);
	fe->ctime = b + (efe ? EFE_ATTRTIME : FE_ATTRTIME);
	fe->ad_off = off;
	fe->ad_len = ad;
	if (fe->adtype == U26_AD_IN_ICB && fe->size > ad)
		return -U26_EIO;
	return 0;
}

int u26_parse_ads(const u8 *b, u32 off, u32 len, int adtype, u16 pref, unsigned bs,
		  int (*add)(void *ctx, const struct u26_ext *e), void *ctx, struct u26_ext *next)
{
	unsigned sz;
	u32 o;
	int err;

	if (adtype != U26_AD_SHORT && adtype != U26_AD_LONG)
		return -U26_EOPNOTSUPP;
	sz = adtype == U26_AD_SHORT ? 8 : 16;
	for (o = 0; o + sz <= len; o += sz) {
		struct u26_ext e;
		u32 l = U26_G32(b, off + o);

		e.lbn = U26_G32(b, off + o + 4);
		e.pref = adtype == U26_AD_SHORT ? pref : U26_G16(b, off + o + 8);
		e.type = (u8)(l >> 30);
		l &= EXT_LEN_MASK;
		if (!l)
			return 0;           /* end of the list */
		e.len = (l + bs - 1) / bs;
		if (e.type == U26_EXT_NEXT) {
			*next = e;
			return 1;
		}
		if ((err = add(ctx, &e)) < 0)
			return err;
	}
	return 0;
}

int u26_aed(const u8 *b, unsigned bs, u32 loc, u32 *off, u32 *len)
{
	if (!u26_tag_ok(b, bs, U26_AED, loc) || AED_SIZE + U26_G32(b, AED_AD_LEN) > bs)
		return -U26_EIO;
	*off = AED_SIZE;
	*len = U26_G32(b, AED_AD_LEN);
	return 0;
}

int u26_meta_extents(const u8 *b, unsigned bs, u32 loc, struct u26_ext *out, u32 max, u32 *n)
{
	struct u26_fe fe;
	u32 o;
	int err = u26_parse_fe(b, bs, loc, &fe);

	if (err)
		return err;
	if (fe.adtype != U26_AD_SHORT)
		return -U26_EIO;
	*n = 0;
	for (o = 0; o + 8 <= fe.ad_len && *n < max; o += 8) {
		u32 l = U26_G32(b, fe.ad_off + o);
		if (!(l & EXT_LEN_MASK) || (l >> 30) != U26_EXT_RECORDED)
			break;
		out[*n].lbn = U26_G32(b, fe.ad_off + o + 4);
		out[*n].len = ((l & EXT_LEN_MASK) + bs - 1) / bs;
		out[*n].pref = 0;
		out[*n].type = U26_EXT_RECORDED;
		(*n)++;
	}
	return 0;
}

int u26_is_vat_fe(const u8 *b, unsigned bs, u32 loc)
{
	struct u26_fe fe;
	return !u26_parse_fe(b, bs, loc, &fe) && fe.ftype == U26_FT_VAT20;
}

/* sparing table (UDF 2.2.12): tag identifier 0 */
#define ST_IDENT        16      /* regid "*UDF Sparing Table" */
#define ST_REALLOC_LEN  48      /* u16: entries */
#define ST_SEQ          52      /* u32 */
#define ST_MAP          56      /* entries: u32 original, u32 mapped */
#define ST_AVAILABLE    0xFFFFFFF0u     /* original >= this: free or defective spare packet */

int u26_sparing_table(const u8 *t, u32 size, unsigned bs, u32 loc, u32 *out, u32 max, u32 *n)
{
	u32 len, i;

	(void)bs;
	if (size < ST_MAP || !u26_tag_ok(t, size, 0, loc) ||   /* its CRC may span several blocks */
	    memcmp(t + ST_IDENT + 1, "*UDF Sparing Table", 18))
		return -U26_EIO;
	len = U26_G16(t, ST_REALLOC_LEN);
	if (ST_MAP + 8 * (u64)len > size)
		return -U26_EIO;
	*n = 0;
	for (i = 0; i < len && *n < max; i++) {
		u32 orig = U26_G32(t, ST_MAP + 8 * i), mapped = U26_G32(t, ST_MAP + 8 * i + 4);
		if (orig >= ST_AVAILABLE)
			continue;
		out[2 * *n] = orig;
		out[2 * *n + 1] = mapped;
		(*n)++;
	}
	return 0;
}

#define VAT_HDR_LEN     0       /* u16 */
#define VAT_MIN_HDR     152     /* fixed part of the UDF 2.x VAT header */

int u26_vat_entries(const u8 *v, u64 size, u32 *first, u32 *n)
{
	u16 hdr;

	if (size < VAT_MIN_HDR)
		return -U26_EIO;
	hdr = U26_G16(v, VAT_HDR_LEN);
	if (hdr < VAT_MIN_HDR || hdr > size)
		return -U26_EIO;
	*first = hdr;
	*n = (u32)((size - hdr) >> 2);
	return 0;
}

u32 u26_fid(const u8 *d, u32 o, u32 n, struct u26_fid *f)
{
	u32 l;
	u16 iu;

	if (o + FID_IU > n || U26_G16(d + o, TAG_IDENT) != U26_FID)
		return 0;
	iu = U26_G16(d + o, FID_IU_LEN);
	l = (FID_IU + iu + d[o + FID_NAME_LEN] + 3) & ~3u;
	if (o + l > n)
		return 0;
	f->chars = d[o + FID_CHARS];
	f->name = d + o + FID_IU + iu;
	f->name_len = d[o + FID_NAME_LEN];
	f->lbn = U26_G32(d + o, FID_ICB + 4);
	f->pref = U26_G16(d + o, FID_ICB + 8);
	return l;
}

/* one character to UTF-8; its length, or 0 if it does not fit */
static int utf8_put(u32 c, char *out, int room)
{
	if (c < 0x80) {
		if (room < 1)
			return 0;
		out[0] = (char)c;
		return 1;
	}
	if (c < 0x800) {
		if (room < 2)
			return 0;
		out[0] = (char)(0xC0 | c >> 6);
		out[1] = (char)(0x80 | (c & 0x3F));
		return 2;
	}
	if (c < 0x10000) {
		if (room < 3)
			return 0;
		out[0] = (char)(0xE0 | c >> 12);
		out[1] = (char)(0x80 | (c >> 6 & 0x3F));
		out[2] = (char)(0x80 | (c & 0x3F));
		return 3;
	}
	if (room < 4)
		return 0;
	out[0] = (char)(0xF0 | c >> 18);
	out[1] = (char)(0x80 | (c >> 12 & 0x3F));
	out[2] = (char)(0x80 | (c >> 6 & 0x3F));
	out[3] = (char)(0x80 | (c & 0x3F));
	return 4;
}

int u26_cs0_to_utf8(const u8 *in, int len, char *out, int outlen)
{
	int o = 0, i, step, n;
	u32 c, lo;

	if (len < 1)
		return 0;
	if (in[0] == 8)
		step = 1;
	else if (in[0] == 16)
		step = 2;
	else
		return -U26_EINVAL;
	for (i = 1; i + step <= len; i += step) {
		c = step == 1 ? in[i] : ((u32)in[i] << 8 | in[i + 1]);
		if (step == 2 && c >= 0xD800 && c < 0xDC00 && i + 4 <= len) {
			lo = (u32)in[i + 2] << 8 | in[i + 3];
			if (lo >= 0xDC00 && lo < 0xE000) {
				c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
				i += 2;
			}
		}
		if (c == '/' || c == 0)
			c = '_';            /* not allowed in a Unix name */
		n = utf8_put(c, out + o, outlen - o);
		if (!n)
			return -U26_ENAMETOOLONG;
		o += n;
	}
	return o;
}

int u26_dstring(const u8 *src, int slen, char *out, int outlen)
{
	int n = src[slen - 1], r = 0;

	if (n > 1 && n <= slen - 1)
		r = u26_cs0_to_utf8(src, n, out, outlen - 1);
	if (r < 0)
		r = 0;
	out[r] = 0;
	return r;
}

int u26_symlink(const u8 *d, u32 n, char *out, int cap)
{
	u32 i = 0;
	int o = 0, r;

	while (i + 4 <= n) {
		u8 type = d[i], len = d[i + 1];
		if (i + 4 + len > n)
			return -U26_EIO;
		if (type == 1 || type == 2) {       /* the root */
			o = 0;
			out[o++] = '/';
		} else if (type >= 3 && type <= 5) {    /* parent, itself, a name */
			if (o && out[o - 1] != '/')
				out[o++] = '/';
			if (o + 3 >= cap)
				return -U26_ENAMETOOLONG;
			if (type == 3) {
				out[o++] = '.';
				out[o++] = '.';
			} else if (type == 4) {
				out[o++] = '.';
			} else {
				r = u26_cs0_to_utf8(d + i + 4, len, out + o, cap - o - 1);
				if (r < 0)
					return r;
				o += r;
			}
		}
		i += 4 + len;
	}
	out[o] = 0;
	return o;
}

/* days since 1970-01-01 of a civil date (proleptic Gregorian) */
static long days_from_civil(long y, unsigned m, unsigned d)
{
	long era;
	unsigned yoe, doy, doe;

	y -= m <= 2;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = (unsigned)(y - era * 400);
	doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (long)doe - 719468;
}

void u26_time(const u8 *t, s64 *sec, long *nsec)
{
	u16 tz = U26_G16(t, 0), year = U26_G16(t, 2);
	int off = tz & 0x0FFF;

	if (off & 0x0800)
		off -= 0x1000;              /* signed, minutes */
	if ((tz >> 12) != 1 || off == -2047)
		off = 0;                    /* not local time, or unspecified */
	if (year < 1 || t[4] < 1 || t[4] > 12 || t[5] < 1 || t[5] > 31) {
		*sec = 0;
		*nsec = 0;
		return;
	}
	*sec = (s64)days_from_civil(year, t[4], t[5]) * 86400 + t[6] * 3600L + t[7] * 60L + t[8] -
	       off * 60L;
	*nsec = ((long)t[9] * 10000 + t[10] * 100 + t[11]) * 1000;
}

unsigned u26_mode_bits(u32 perms, u16 icbflags)
{
	unsigned m = (perms & 07) | ((perms >> 2) & 070) | ((perms >> 4) & 0700);
	if (icbflags & U26_ICBF_SETUID)
		m |= 04000;
	if (icbflags & U26_ICBF_SETGID)
		m |= 02000;
	if (icbflags & U26_ICBF_STICKY)
		m |= 01000;
	return m;
}

/* ------------------------------------------------------------------------- */
/* Writing: descriptors out (K2, see docs/KERNEL_WRITE.md)                   */
/* ------------------------------------------------------------------------- */

static void p16(u8 *p, u32 o, u16 v)
{
	p[o] = (u8)v;
	p[o + 1] = (u8)(v >> 8);
}

static void p32(u8 *p, u32 o, u32 v)
{
	p16(p, o, (u16)v);
	p16(p, o + 2, (u16)(v >> 16));
}

static void p64(u8 *p, u32 o, u64 v)
{
	p32(p, o, (u32)v);
	p32(p, o + 4, (u32)(v >> 32));
}

void u26_tag_set(u8 *b, int ident, u32 version, u32 loc, u32 len)
{
	u8 sum = 0;
	unsigned i;

	p16(b, TAG_IDENT, (u16)ident);
	p16(b, 2, (u16)version);
	b[5] = 0;
	if (version >> 16)
		p16(b, 6, (u16)(version >> 16));
	p32(b, TAG_LOCATION, loc);
	p16(b, TAG_CRC_LEN, (u16)(len - TAG_SIZE));
	p16(b, TAG_CRC, crc_itu(b + TAG_SIZE, len - TAG_SIZE));
	for (i = 0; i < TAG_SIZE; i++)
		if (i != TAG_CHECKSUM)
			sum = (u8)(sum + b[i]);
	b[TAG_CHECKSUM] = sum;
}

/* days since 1970-01-01 to a civil date (proleptic Gregorian) */
static void civil_from_days(long z, long *y, unsigned *m, unsigned *d)
{
	long era;
	unsigned doe, yoe, doy, mp;

	z += 719468;
	era = (z >= 0 ? z : z - 146096) / 146097;
	doe = (unsigned)(z - era * 146097);
	yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (long)yoe + era * 400 + (*m <= 2);
}

void u26_put_time(u8 *t, s64 sec, long nsec)
{
	s32 rem32;
	long days = (long)u26_sdivmod(sec, 86400, &rem32), rem = rem32, y, us;
	unsigned m, d;

	if (rem < 0) {
		rem += 86400;
		days--;
	}
	civil_from_days(days, &y, &m, &d);
	p16(t, 0, 0x1000);                  /* local time, offset 0: UTC */
	p16(t, 2, (u16)y);
	t[4] = (u8)m;
	t[5] = (u8)d;
	t[6] = (u8)(rem / 3600);
	t[7] = (u8)(rem / 60 % 60);
	t[8] = (u8)(rem % 60);
	us = nsec / 1000;
	t[9] = (u8)(us / 10000);
	t[10] = (u8)(us / 100 % 100);
	t[11] = (u8)(us % 100);
}

/* next UTF-8 character of in[*i, len): its code, or -1 if malformed */
static long utf8_get(const char *in, int len, int *i)
{
	const u8 *s = (const u8 *)in;
	long c = s[*i];
	int n, k;

	if (c < 0x80) {
		(*i)++;
		return c;
	}
	n = c >= 0xF8 ? -1 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
	if (n < 0 || *i + n > len - 1)
		return -1;
	c &= 0x3F >> n;
	for (k = 1; k <= n; k++) {
		if ((s[*i + k] & 0xC0) != 0x80)
			return -1;
		c = c << 6 | (s[*i + k] & 0x3F);
	}
	*i += n + 1;
	return c;
}

int u26_utf8_to_cs0(const char *in, int len, u8 *out, int outmax)
{
	int i = 0, wide = 0, n = 1;
	long c;

	while (i < len) {
		if ((c = utf8_get(in, len, &i)) < 0)
			return -U26_EINVAL;
		if (c > 0xFF)
			wide = 1;
	}
	out[0] = wide ? 16 : 8;
	i = 0;
	while (i < len) {
		c = utf8_get(in, len, &i);
		if (!wide) {
			if (n + 1 > outmax)
				return -U26_ENAMETOOLONG;
			out[n++] = (u8)c;
			continue;
		}
		if (c > 0xFFFF) {           /* a surrogate pair, as Windows writes it */
			if (n + 4 > outmax)
				return -U26_ENAMETOOLONG;
			c -= 0x10000;
			out[n++] = (u8)(0xD8 | (c >> 18));
			out[n++] = (u8)(c >> 10);
			out[n++] = (u8)(0xDC | ((c >> 8) & 3));
			out[n++] = (u8)c;
			continue;
		}
		if (n + 2 > outmax)
			return -U26_ENAMETOOLONG;
		out[n++] = (u8)(c >> 8);
		out[n++] = (u8)c;
	}
	return n;
}

u32 u26_fid_len(u32 name_len)
{
	return (FID_IU + name_len + 3) & ~3u;
}

u32 u26_put_fid(u8 *d, u32 version, u32 loc, u8 chars, const u8 *name, u8 name_len, u32 lbn, u16 pref,
		u32 unique, unsigned bs)
{
	u32 l = u26_fid_len(name_len), i;

	for (i = 0; i < l; i++)
		d[i] = 0;
	p16(d, 16, 1);                      /* file version number */
	d[FID_CHARS] = chars;
	d[FID_NAME_LEN] = name_len;
	p32(d, FID_ICB, bs);                /* the ICB: one block (0 would mean none) */
	p32(d, FID_ICB + 4, lbn);
	p16(d, FID_ICB + 8, pref);
	p32(d, FID_ICB + 12, unique);       /* UDF 2.3.4.3: the unique ID's low 32 bits */
	p16(d, FID_IU_LEN, 0);
	for (i = 0; i < name_len; i++)
		d[FID_IU + i] = name[i];
	u26_tag_set(d, U26_FID, version, loc, l);
	return l;
}

void u26_put_short_ad(u8 *p, u32 bytes, int type, u32 lbn)
{
	p32(p, 0, (bytes & EXT_LEN_MASK) | (u32)type << 30);
	p32(p, 4, lbn);
}

void u26_put_long_ad(u8 *p, u32 bytes, int type, u32 lbn, u16 pref)
{
	unsigned i;

	p32(p, 0, (bytes & EXT_LEN_MASK) | (u32)type << 30);
	p32(p, 4, lbn);
	p16(p, 8, pref);
	for (i = 10; i < 16; i++)
		p[i] = 0;
}

static void put_regid(u8 *p, const char *id)
{
	unsigned i;

	for (i = 0; i < 32; i++)
		p[i] = 0;
	for (i = 0; id[i] && i < 23; i++)
		p[1 + i] = (u8)id[i];
	p[24] = 4;                          /* OS class UNIX */
	p[25] = 5;                          /* OS identifier Linux (UDF 6.3) */
}

u32 u26_put_fe(u8 *b, unsigned bs, const struct u26_fe_new *f)
{
	unsigned i;
	int efe = f->efe;

	for (i = 0; i < bs; i++)
		b[i] = 0;
	p16(b, 20, 4);                      /* ICB strategy 4 */
	p16(b, 24, 1);                      /* one entry */
	b[ICB_FILE_TYPE] = f->ftype;
	p32(b, 28, f->parent_lbn);
	p16(b, 32, f->parent_pref);
	p16(b, ICB_FLAGS, f->icbflags);
	p32(b, FE_UID, f->uid);
	p32(b, FE_GID, f->gid);
	p32(b, FE_PERMS, f->perms);
	p16(b, FE_LINKS, f->links);
	p64(b, FE_INFO_LEN, f->size);
	if (efe) {
		p64(b, 64, f->size);            /* object size: no streams */
		p64(b, EFE_BLOCKS, f->blocks);
		u26_put_time(b + EFE_ATIME, f->sec, f->nsec);
		u26_put_time(b + EFE_MTIME, f->sec, f->nsec);
		u26_put_time(b + 104, f->sec, f->nsec);         /* creation */
		u26_put_time(b + EFE_ATTRTIME, f->sec, f->nsec);
		p32(b, 128, 1);                 /* checkpoint */
		put_regid(b + 168, "*udf26");
		p64(b, 200, f->unique);
	} else {
		p64(b, FE_BLOCKS, f->blocks);
		u26_put_time(b + FE_ATIME, f->sec, f->nsec);
		u26_put_time(b + FE_MTIME, f->sec, f->nsec);
		u26_put_time(b + FE_ATTRTIME, f->sec, f->nsec);
		p32(b, 108, 1);
		put_regid(b + 128, "*udf26");
		p64(b, 160, f->unique);
	}
	return efe ? EFE_SIZE : FE_SIZE;
}

void u26_fe_finish(u8 *b, int efe, u32 version, u32 loc, u32 ea_len, u32 ad_len)
{
	u32 hdr = efe ? EFE_SIZE : FE_SIZE;

	p32(b, efe ? EFE_AD_LEN : FE_AD_LEN, ad_len);
	u26_tag_set(b, efe ? U26_EFE : U26_FE, version, loc, hdr + ea_len + ad_len);
}

/* ------------------------------------------------------------------------- */
/* Space bitmaps (K2): a space bitmap descriptor held whole in memory        */
/* ------------------------------------------------------------------------- */

#define SBD_NUM_BITS    16
#define SBD_NUM_BYTES   20
#define SBD_BITS        24

static int bit_free(const struct u26_bitmap *bm, u32 l)
{
	return bm->sbd[SBD_BITS + (l >> 3)] >> (l & 7) & 1;
}

static void touch(struct u26_bitmap *bm, u32 byte)
{
	if (!bm->dirty_hi) {
		bm->dirty_lo = byte;
		bm->dirty_hi = byte + 1;
		return;
	}
	if (byte < bm->dirty_lo)
		bm->dirty_lo = byte;
	if (byte + 1 > bm->dirty_hi)
		bm->dirty_hi = byte + 1;
}

static void set_bits(struct u26_bitmap *bm, u32 l, u32 n, int free)
{
	u32 i;

	for (i = l; i < l + n; i++) {
		u8 *p = &bm->sbd[SBD_BITS + (i >> 3)];
		u8 m = (u8)(1u << (i & 7));
		if (!!(*p & m) == !!free)
			continue;
		*p = free ? (u8)(*p | m) : (u8)(*p & ~m);
		touch(bm, SBD_BITS + (i >> 3));
		if (free)
			bm->nfree++;
		else
			bm->nfree--;
	}
}

int u26_bm_init(struct u26_bitmap *bm, u8 *sbd, u32 bytes, unsigned bs, u32 loc)
{
	u32 i, nbits, nbytes;

	if (bytes < SBD_BITS || !u26_tag_ok(sbd, bytes < bs ? bytes : bs, U26_SBD, loc))
		return -U26_EIO;
	nbits = U26_G32(sbd, SBD_NUM_BITS);
	nbytes = U26_G32(sbd, SBD_NUM_BYTES);
	if (nbytes < (nbits + 7) / 8 || SBD_BITS + nbytes > bytes)
		return -U26_EIO;
	bm->sbd = sbd;
	bm->bytes = SBD_BITS + nbytes;
	bm->nbits = nbits;
	bm->nfree = 0;
	bm->dirty_lo = bm->dirty_hi = 0;
	for (i = 0; i < nbits; i++)
		bm->nfree += (u32)bit_free(bm, i);
	return 0;
}

int u26_bm_alloc(struct u26_bitmap *bm, u32 goal, u32 want, u32 *lbn, u32 *got)
{
	u32 start = goal < bm->nbits ? goal : 0, i, n, pass;

	if (!want)
		return -U26_EINVAL;
	for (pass = 0; pass < 2; pass++) {
		u32 from = pass ? 0 : start, to = pass ? start : bm->nbits;
		for (i = from; i < to; i++) {
			if (!(i & 7) && i + 8 <= to && bm->sbd[SBD_BITS + (i >> 3)] == 0) {
				i += 7;             /* a whole byte in use */
				continue;
			}
			if (!bit_free(bm, i))
				continue;
			for (n = 1; n < want && i + n < bm->nbits && bit_free(bm, i + n); n++)
				;
			set_bits(bm, i, n, 0);
			*lbn = i;
			*got = n;
			return 0;
		}
	}
	return -U26_ENOSPC;
}

void u26_bm_free(struct u26_bitmap *bm, u32 lbn, u32 count)
{
	if (lbn >= bm->nbits)
		return;
	if (count > bm->nbits - lbn)
		count = bm->nbits - lbn;
	set_bits(bm, lbn, count, 1);
}

int u26_bm_alloc_run(struct u26_bitmap *bm, u32 align, u32 n, u32 *lbn)
{
	u32 i, k;

	if (!align)
		align = 1;
	for (i = 0; i + n <= bm->nbits; i += align) {
		for (k = 0; k < n && bit_free(bm, i + k); k++)
			;
		if (k == n) {
			set_bits(bm, i, n, 0);
			*lbn = i;
			return 0;
		}
		/* skip past the block in use, to the next aligned start */
		i = (i + k) / align * align;
	}
	return -U26_ENOSPC;
}

void u26_bm_seal(struct u26_bitmap *bm, unsigned bs)
{
	u32 crclen = U26_G16(bm->sbd, TAG_CRC_LEN);

	/* keep what the tag's CRC covers: the header (UDF practice), or also
	 * the bits when another implementation wrote it so (the first block
	 * then changes as well) */
	if (TAG_SIZE + crclen > bm->bytes)
		crclen = bm->bytes - TAG_SIZE;
	if (TAG_SIZE + crclen > bs)
		crclen = bs - TAG_SIZE;
	u26_tag_set(bm->sbd, U26_SBD, U26_G16(bm->sbd, 2), U26_G32(bm->sbd, TAG_LOCATION), TAG_SIZE + crclen);
	if (crclen > SBD_BITS - TAG_SIZE)
		touch(bm, 0);
}

/* ------------------------------------------------------------------------- */
/* Integrity (K2): the logical volume integrity descriptor, read and updated */
/* ------------------------------------------------------------------------- */

#define LVID_TIME       16
#define LVID_TYPE       28
#define LVID_UNIQUE     40
#define LVID_IU_LEN     76
#define LVIU_FILES      32
#define LVIU_DIRS       36
#define LVIU_SIZE       46

static int lvid_iu(const u8 *b, unsigned bs, u32 *np, u32 *iu, u32 *iulen)
{
	*np = U26_G32(b, LVID_NUM_PARTS);
	*iulen = U26_G32(b, LVID_IU_LEN);
	if (*np > U26_MAX_PMAPS || *iulen > bs)
		return -U26_EIO;
	*iu = LVID_TABLES + 8 * *np;
	if (*iu + *iulen > bs)
		return -U26_EIO;
	return 0;
}

int u26_lvid_read(const u8 *b, unsigned bs, u32 loc, struct u26_lvid *l)
{
	u32 np, iu, iulen, p;

	if (!u26_tag_ok(b, bs, U26_LVID, loc) || lvid_iu(b, bs, &np, &iu, &iulen))
		return -U26_EIO;
	l->closed = U26_G32(b, LVID_TYPE) == 1;
	l->unique = U26_G64(b, LVID_UNIQUE);
	l->np = np;
	for (p = 0; p < np; p++)
		l->free[p] = U26_G32(b, LVID_TABLES + 4 * p);
	l->nfiles = iulen >= LVIU_SIZE ? U26_G32(b, iu + LVIU_FILES) : 0;
	l->ndirs = iulen >= LVIU_SIZE ? U26_G32(b, iu + LVIU_DIRS) : 0;
	return 0;
}

int u26_lvid_write(u8 *b, unsigned bs, u32 loc, const struct u26_lvid *l, s64 sec, long nsec)
{
	u32 np, iu, iulen, p;

	if (lvid_iu(b, bs, &np, &iu, &iulen) || l->np != np)
		return -U26_EIO;
	u26_put_time(b + LVID_TIME, sec, nsec);
	p32(b, LVID_TYPE, l->closed ? 1 : 0);
	p64(b, LVID_UNIQUE, l->unique);
	for (p = 0; p < np; p++)
		p32(b, LVID_TABLES + 4 * p, l->free[p]);
	if (iulen >= LVIU_SIZE) {
		u8 save[16];
		unsigned i;
		for (i = 0; i < 16; i++)
			save[i] = b[iu + 16 + i];   /* the regid's suffix: the revisions it states */
		put_regid(b + iu, "*udf26");    /* UDF 2.2.6.4: the last implementation to write */
		for (i = 0; i < 16; i++)
			b[iu + 16 + i] = save[i];
		b[iu + 24] = 4;
		b[iu + 25] = 5;
		p32(b, iu + LVIU_FILES, l->nfiles);
		p32(b, iu + LVIU_DIRS, l->ndirs);
	}
	u26_tag_set(b, U26_LVID, U26_G16(b, 2), loc, iu + iulen);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Directories (K2): entries removed, free slots found                       */
/* ------------------------------------------------------------------------- */

void u26_fid_delete(u8 *d, u32 loc)
{
	u32 l = (FID_IU + U26_G16(d, FID_IU_LEN) + d[FID_NAME_LEN] + 3) & ~3u;
	d[FID_CHARS] |= U26_FIDC_DELETED;
	u26_tag_set(d, U26_FID, U26_G16(d, 2), loc, l);
}

int u26_dir_slot(const u8 *d, u32 n, u32 need, u32 *off)
{
	u32 o = 0, l;
	struct u26_fid f;

	while ((l = u26_fid(d, o, n, &f)) != 0) {
		if ((f.chars & U26_FIDC_DELETED) && !(f.chars & U26_FIDC_PARENT) && l == need) {
			*off = o;
			return 1;
		}
		o += l;
	}
	*off = o;                           /* the end of the entries */
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Files (K2): extents mapped, grown (with holes), truncated, encoded        */
/* ------------------------------------------------------------------------- */

static int app_alloc(struct u26_app *a, struct u26_pmap *vpm, u32 plen, u16 pref, u32 want, u32 *lbn, u32 *got);

int u26_space_alloc(struct u26_space *sp, u16 pref, u32 goal, u32 want, u32 *lbn, u32 *got)
{
	int err;

	if (sp->app)
		return app_alloc(sp->app, sp->app_vpm, sp->app_plen, pref, want, lbn, got);
	if (pref >= U26_MAX_PMAPS || !sp->bm[pref])
		return -U26_EOPNOTSUPP;
	err = u26_bm_alloc(sp->bm[pref], goal, want, lbn, got);
	if (err == -U26_ENOSPC && sp->grow && sp->grow(sp->grow_ctx, pref, want) == 0)
		err = u26_bm_alloc(sp->bm[pref], goal, want, lbn, got);
	return err;
}

void u26_space_free(struct u26_space *sp, u16 pref, u32 lbn, u32 count)
{
	if (sp->app) {                  /* write-once: a virtual block goes; physical space is never reused */
		struct u26_pmap *pm = sp->app_vpm;
		u32 i;
		if ((int)pref == sp->app->virt)
			for (i = 0; i < count && lbn + i < pm->nvat; i++)
				pm->vat[lbn + i] = U26_VAT_FREE;
		sp->app->changed = 1;
		return;
	}
	if (pref < U26_MAX_PMAPS && sp->bm[pref])
		u26_bm_free(sp->bm[pref], lbn, count);
}

static u32 ext_max_blocks(unsigned bs)
{
	return (EXT_LEN_MASK + 1 - bs) / bs;   /* an extent holds less than 1 GB */
}

int u26_file_map(const struct u26_file *f, u32 fblock, struct u26_ext *out)
{
	u32 i, pos = 0;

	for (i = 0; i < f->n; i++) {
		const struct u26_ext *e = &f->ext[i];
		if (fblock < pos + e->len) {
			out->type = e->type;
			out->pref = e->pref;
			out->lbn = e->type == U26_EXT_UNALLOCATED ? 0 : e->lbn + (fblock - pos);
			out->len = e->len - (fblock - pos);
			return 1;
		}
		pos += e->len;
	}
	return 0;
}

static u32 file_blocks(const struct u26_file *f)
{
	u32 i, n = 0;

	for (i = 0; i < f->n; i++)
		n += f->ext[i].len;
	return n;
}

/* append blocks: merged with the last extent when they continue it */
static int ext_push(struct u26_file *f, u8 type, u16 pref, u32 lbn, u32 len, unsigned bs)
{
	struct u26_ext *l = f->n ? &f->ext[f->n - 1] : 0;
	u32 room;

	while (len) {
		if (l && l->type == type && l->pref == pref && l->len < ext_max_blocks(bs) &&
		    (type == U26_EXT_UNALLOCATED || l->lbn + l->len == lbn)) {
			room = ext_max_blocks(bs) - l->len;
			if (room > len)
				room = len;
			l->len += room;
			len -= room;
			lbn += room;
			continue;
		}
		if (f->n == f->cap)
			return -U26_ENOSPC;
		l = &f->ext[f->n++];
		l->type = type;
		l->pref = pref;
		l->lbn = type == U26_EXT_UNALLOCATED ? 0 : lbn;
		l->len = 0;
	}
	return 0;
}

/* one extent when the second continues the first (same type; blocks in a row) */
static int ext_join(struct u26_file *f, u32 i, unsigned bs)
{
	struct u26_ext *a, *b;

	if (i + 1 >= f->n)
		return 0;
	a = &f->ext[i];
	b = a + 1;
	if (a->type != b->type || a->pref != b->pref || a->len > ext_max_blocks(bs) ||
	    b->len > ext_max_blocks(bs) - a->len ||
	    (a->type != U26_EXT_UNALLOCATED && a->lbn + a->len != b->lbn))
		return 0;
	a->len += b->len;
	for (f->n--, i++; i < f->n; i++)
		f->ext[i] = f->ext[i + 1];
	return 1;
}

int u26_file_alloc(struct u26_file *f, struct u26_space *sp, unsigned bs, u32 fblock, u32 want, u32 *lbn,
		   u32 *got)
{
	u32 have = file_blocks(f), goal = 0, i, pos = 0;
	int err;

	if (fblock < have) {
		/* inside: only a hole can be filled (splitting it) */
		struct u26_ext m;
		struct u26_ext tail;
		u32 off;
		if (!u26_file_map(f, fblock, &m))
			return -U26_EINVAL;
		if (m.type != U26_EXT_UNALLOCATED) {
			*lbn = m.lbn;
			*got = m.len < want ? m.len : want;
			return 0;               /* already there */
		}
		for (i = 0; i < f->n; i++) {
			if (fblock < pos + f->ext[i].len)
				break;
			pos += f->ext[i].len;
		}
		if (f->n + 2 > f->cap)
			return -U26_ENOSPC;
		if (i && f->ext[i - 1].type != U26_EXT_UNALLOCATED)
			goal = f->ext[i - 1].lbn + f->ext[i - 1].len;
		off = fblock - pos;
		if (want > f->ext[i].len - off)
			want = f->ext[i].len - off;
		if (want > ext_max_blocks(bs))
			want = ext_max_blocks(bs);
		if ((err = u26_space_alloc(sp, f->dpref, goal, want ? want : 1, lbn, got)) < 0)
			return err;
		/* a file whose size was set first, filled in order: the extent
		 * before the hole grows into it */
		if (!off && *got < f->ext[i].len && i && f->ext[i - 1].type == U26_EXT_RECORDED &&
		    f->ext[i - 1].pref == f->dpref && *lbn == goal && f->ext[i - 1].len <= ext_max_blocks(bs) - *got) {
			f->ext[i - 1].len += *got;
			f->ext[i].len -= *got;
			return 0;
		}
		/* split the hole: [pos, fblock) hole, the blocks, the rest hole */
		tail = f->ext[i];
		tail.len = f->ext[i].len - off - *got;
		{
			u32 k, ins = (off ? 1 : 0) + 1 + (tail.len ? 1 : 0) - 1;
			for (k = f->n; k > i + 1; k--)
				f->ext[k - 1 + ins] = f->ext[k - 1];
			f->n += ins;
		}
		if (off) {
			f->ext[i].len = off;
			i++;
		}
		f->ext[i].type = U26_EXT_RECORDED;
		f->ext[i].pref = f->dpref;
		f->ext[i].lbn = *lbn;
		f->ext[i].len = *got;
		if (tail.len)
			f->ext[i + 1] = tail;
		ext_join(f, i, bs);
		if (i)
			ext_join(f, i - 1, bs);
		return 0;
	}
	/* past the end: a hole up to fblock, then new blocks near the last ones */
	if (fblock > have && (err = ext_push(f, U26_EXT_UNALLOCATED, f->dpref, 0, fblock - have, bs)) < 0)
		return err;
	for (i = f->n; i > 0; i--)
		if (f->ext[i - 1].type != U26_EXT_UNALLOCATED) {
			goal = f->ext[i - 1].lbn + f->ext[i - 1].len;
			break;
		}
	if (!goal)
		goal = f->goal;
	if (f->n + 2 > f->cap)
		return -U26_ENOSPC;         /* room for the new blocks, whatever merges */
	if (want > ext_max_blocks(bs))
		want = ext_max_blocks(bs);
	if ((err = u26_space_alloc(sp, f->dpref, goal, want, lbn, got)) < 0)
		return err;
	if ((err = ext_push(f, U26_EXT_RECORDED, f->dpref, *lbn, *got, bs)) < 0) {
		u26_space_free(sp, f->dpref, *lbn, *got);
		return err;
	}
	return 0;
}

int u26_file_truncate(struct u26_file *f, struct u26_space *sp, unsigned bs, u64 size)
{
	u32 keep = (u32)u26_div(size + bs - 1, bs), pos = 0, i, have = file_blocks(f);
	int err;

	if (keep > have) {
		/* grown: a hole up to the new size (the extents cover the size) */
		if ((err = ext_push(f, U26_EXT_UNALLOCATED, f->dpref, 0, keep - have, bs)) < 0)
			return err;
		f->size = size;
		return 0;
	}

	for (i = 0; i < f->n; i++) {
		struct u26_ext *e = &f->ext[i];
		if (pos + e->len <= keep) {
			pos += e->len;
			continue;
		}
		if (pos >= keep) {
			if (e->type != U26_EXT_UNALLOCATED)
				u26_space_free(sp, e->pref, e->lbn, e->len);
			e->len = 0;
		} else {
			u32 k = keep - pos;
			if (e->type != U26_EXT_UNALLOCATED)
				u26_space_free(sp, e->pref, e->lbn + k, e->len - k);
			e->len = k;
		}
		pos += e->len;
	}
	while (f->n && !f->ext[f->n - 1].len)
		f->n--;
	f->size = size;
	return 0;
}

u64 u26_file_recorded(const struct u26_file *f)
{
	u32 i;
	u64 n = 0;

	for (i = 0; i < f->n; i++)
		if (f->ext[i].type != U26_EXT_UNALLOCATED)
			n += f->ext[i].len;
	return n;
}

int u26_file_ads(const struct u26_file *f, u16 fe_pref, unsigned bs, u8 *out, u32 room, u32 *len, int *adtype)
{
	u32 i, o = 0, sz;
	u64 pos = 0;
	int lng = 0;

	for (i = 0; i < f->n; i++)
		if (f->ext[i].type != U26_EXT_UNALLOCATED && f->ext[i].pref != fe_pref)
			lng = 1;
	sz = lng ? 16 : 8;
	if ((u64)f->n * sz > room)
		return -U26_ENOSPC;
	for (i = 0; i < f->n; i++) {
		const struct u26_ext *e = &f->ext[i];
		u64 bytes = (u64)e->len * bs;
		if (pos >= f->size)
			break;
		if (pos + bytes > f->size)
			bytes = f->size - pos;  /* the last extent ends with the file */
		if (lng)
			u26_put_long_ad(out + o, (u32)bytes, e->type, e->lbn, e->pref);
		else
			u26_put_short_ad(out + o, (u32)bytes, e->type, e->lbn);
		o += sz;
		pos += (u64)e->len * bs;
	}
	*len = o;
	*adtype = lng ? U26_AD_LONG : U26_AD_SHORT;
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Nodes and directories (K2): file entries loaded and stored, directory     */
/* contents changed, through the glue's block I/O                            */
/* ------------------------------------------------------------------------- */

static int node_block(const struct u26_vol *vol, u16 pref, u32 lbn, u64 *blk)
{
	return u26_map(vol, pref, lbn, blk);
}

static int node_add(void *ctx, const struct u26_ext *e)
{
	struct u26_node *n = ctx;

	if (n->f.n == n->f.cap)
		return -U26_ENOSPC;
	n->f.ext[n->f.n++] = *e;
	return 0;
}

void u26_node_meta(const struct u26_vol *vol, struct u26_node *n, const u8 *b, const struct u26_fe *fe, u16 pref, u32 lbn)
{
	n->lbn = lbn;
	n->pref = pref;
	n->efe = U26_G16(b, TAG_IDENT) == U26_EFE;
	n->tagver = U26_G16(b, 2) | (u32)vol->serial << 16;
	n->ftype = fe->ftype;
	n->icbflags = fe->icbflags;
	n->uid = fe->uid;
	n->gid = fe->gid;
	n->perms = fe->perms;
	n->links = fe->links;
	n->unique = U26_G64(b, n->efe ? 200 : 160);
	u26_time(fe->atime, &n->atime, &n->atime_ns);
	u26_time(fe->mtime, &n->mtime, &n->mtime_ns);
	u26_time(fe->ctime, &n->ctime, &n->ctime_ns);
	n->ea_len = fe->ad_off - (n->efe ? EFE_SIZE : FE_SIZE);
	n->f.size = fe->size;
	n->f.goal = lbn;
	n->inicb = fe->adtype == U26_AD_IN_ICB;
	n->readonly = 0;
}

void u26_mode_to_perms(unsigned mode, u32 *perms, u16 *icbflags)
{
	/* rwx of other, group, owner to UDF's (X 1, W 2, R 4 per class); the
	 * owner may also change attributes and delete (UDF 3.3.3.3) */
	*perms = (mode & 07) | (mode & 070) << 2 | (mode & 0700) << 4 | 0x18u << 10;
	*icbflags = (u16)((*icbflags & ~(U26_ICBF_SETUID | U26_ICBF_SETGID | U26_ICBF_STICKY)) |
			  (mode & 04000 ? U26_ICBF_SETUID : 0) | (mode & 02000 ? U26_ICBF_SETGID : 0) |
			  (mode & 01000 ? U26_ICBF_STICKY : 0));
}

int u26_node_load(const struct u26_vol *vol, const struct u26_io *io, u16 pref, u32 lbn, struct u26_node *n, u8 *b)
{
	struct u26_fe fe;
	struct u26_ext next;
	u64 blk;
	int err;

	if ((err = node_block(vol, pref, lbn, &blk)) < 0 || (err = io->read(io->ctx, blk, b)) < 0)
		return err < 0 ? err : -U26_EIO;
	if ((err = u26_parse_fe(b, vol->bs, lbn, &fe)) < 0)
		return err;
	u26_node_meta(vol, n, b, &fe, pref, lbn);
	n->f.n = 0;
	if (n->inicb) {
		u32 i;
		for (i = 0; i < fe.size; i++)
			n->idata[i] = b[fe.ad_off + i];
		return 0;
	}
	n->naed = 0;
	{
		u32 off = fe.ad_off, len = fe.ad_len, depth = 0;
		while ((err = u26_parse_ads(b, off, len, fe.adtype, pref, vol->bs, node_add, n, &next)) == 1) {
			/* the list goes on in an allocation extent descriptor */
			if (++depth > 4096 || (err = u26_node_aed_push(io, n, next.lbn)) < 0 ||
			    (err = node_block(vol, next.pref, next.lbn, &blk)) < 0 ||
			    (err = io->read(io->ctx, blk, b)) < 0 ||
			    (err = u26_aed(b, vol->bs, next.lbn, &off, &len)) < 0)
				break;
		}
	}
	if (err == -U26_ENOSPC)
		n->readonly = 1;            /* more extents than the caller's room */
	else if (err < 0)
		return err;
	return 0;
}

int u26_node_aed_push(const struct u26_io *io, struct u26_node *n, u32 lbn)
{
	if (n->naed == n->aedcap) {
		u32 cap = n->aedcap ? n->aedcap * 2 : 4, i;
		u32 *a = io->alloc(io->ctx, cap * sizeof(u32));
		if (!a)
			return -U26_ENOMEM;
		for (i = 0; i < n->naed; i++)
			a[i] = n->aed[i];
		if (n->aed)
			io->free(io->ctx, n->aed);
		n->aed = a;
		n->aedcap = cap;
	}
	n->aed[n->naed++] = lbn;
	return 0;
}

/* one allocation descriptor for extent e, of `bytes` */
static void put_ad(u8 *p, int lng, const struct u26_ext *e, u32 bytes)
{
	if (lng)
		u26_put_long_ad(p, bytes, e->type, e->lbn, e->pref);
	else
		u26_put_short_ad(p, bytes, e->type, e->lbn);
}

static void put_next(u8 *p, int lng, u32 lbn, u16 pref, unsigned bs)
{
	if (lng)
		u26_put_long_ad(p, bs, U26_EXT_NEXT, lbn, pref);
	else
		u26_put_short_ad(p, bs, U26_EXT_NEXT, lbn);
}

/* Allocation extent descriptors for k descriptors of sz bytes, with room for some in the entry; < 0: impossible. */
static int aeds_for(u32 k, u32 room, u32 sz, unsigned bs)
{
	u32 cap0 = room / sz, capA = (bs - AED_SIZE) / sz, rem;
	int m = 0;

	if (k <= cap0)
		return 0;
	if (cap0 < 2 || capA < 2)
		return -U26_ENOSPC;
	rem = k - (cap0 - 1);
	while (rem > capA) {
		rem -= capA - 1;
		m++;
	}
	return m + 1;
}

static int aeds_get(const struct u26_io *io, struct u26_node *n, u32 m)
{
	u32 lbn, got;
	int err;

	while (n->naed < m) {
		if (!n->sp)
			return -U26_ENOSPC;
		if ((err = u26_space_alloc(n->sp, n->pref, n->lbn, 1, &lbn, &got)) < 0)
			return err;
		if ((err = u26_node_aed_push(io, n, lbn)) < 0) {
			u26_space_free(n->sp, n->pref, lbn, 1);
			return err;
		}
	}
	return 0;
}

int u26_node_reserve(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *n, u32 more)
{
	u32 i, sz = n->f.dpref != n->pref ? 16 : 8, hdr = n->efe ? EFE_SIZE : FE_SIZE;
	int m;

	if (n->inicb)
		return 0;
	for (i = 0; i < n->f.n && sz == 8; i++)
		if (n->f.ext[i].type != U26_EXT_UNALLOCATED && n->f.ext[i].pref != n->pref)
			sz = 16;
	m = aeds_for(n->f.n + more, vol->bs - hdr - n->ea_len, sz, vol->bs);
	return m < 0 ? m : aeds_get(io, n, (u32)m);
}

/* The node's extents as allocation descriptors: in the entry (out, room
 * bytes) while they fit, else continued in allocation extent descriptors
 * (blocks next to the entry, kept in n->aed and reused). */
static int node_ads(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *n, u8 *out, u32 room,
		    u32 *len, int *adtype)
{
	unsigned bs = vol->bs;
	const struct u26_file *f = &n->f;
	u32 i, k = 0, sz, cap0, capA, m, j;
	u64 pos = 0;
	int lng = 0, err;
	u8 *ab;

	for (i = 0; i < f->n; i++)
		if (f->ext[i].type != U26_EXT_UNALLOCATED && f->ext[i].pref != n->pref)
			lng = 1;
	sz = lng ? 16 : 8;
	*adtype = lng ? U26_AD_LONG : U26_AD_SHORT;
	for (i = 0; i < f->n && pos < f->size; i++, k++)
		pos += (u64)f->ext[i].len * bs;
	cap0 = room / sz;
	capA = (bs - AED_SIZE) / sz;
	err = aeds_for(k, room, sz, bs);
	if (err < 0)
		return err;
	m = (u32)err;
	/* the descriptor blocks: as many as needed, the rest given back */
	if ((err = aeds_get(io, n, m)) < 0)
		return err;
	while (n->naed > m) {
		n->naed--;
		if (n->sp)
			u26_space_free(n->sp, n->pref, n->aed[n->naed], 1);
	}
	/* emit */
	pos = 0;
	i = 0;
	{
		u32 c = m ? cap0 - 1 : k, t;
		for (t = 0; t < c; t++, i++) {
			u64 bytes = (u64)f->ext[i].len * bs;
			if (pos + bytes > f->size)
				bytes = f->size - pos;
			put_ad(out + t * sz, lng, &f->ext[i], (u32)bytes);
			pos += (u64)f->ext[i].len * bs;
		}
		if (m)
			put_next(out + c * sz, lng, n->aed[0], n->pref, bs);
		*len = (c + (m ? 1 : 0)) * sz;
	}
	if (!m)
		return 0;
	if (!(ab = io->alloc(io->ctx, bs)))
		return -U26_ENOMEM;
	err = 0;
	for (j = 0; j < m && !err; j++) {
		u32 c = j == m - 1 ? k - i : capA - 1, t, adlen;
		u64 blk;
		for (t = 0; t < bs; t++)
			ab[t] = 0;
		for (t = 0; t < c; t++, i++) {
			u64 bytes = (u64)f->ext[i].len * bs;
			if (pos + bytes > f->size)
				bytes = f->size - pos;
			put_ad(ab + AED_SIZE + t * sz, lng, &f->ext[i], (u32)bytes);
			pos += (u64)f->ext[i].len * bs;
		}
		adlen = c * sz;
		if (j < m - 1) {
			put_next(ab + AED_SIZE + adlen, lng, n->aed[j + 1], n->pref, bs);
			adlen += sz;
		}
		p32(ab, 16, 0);             /* previous allocation extent location: 0 (UDF 2.3.11) */
		p32(ab, AED_AD_LEN, adlen);
		u26_tag_set(ab, U26_AED, n->tagver, n->aed[j], AED_SIZE + adlen);
		if ((err = u26_wmap(vol, n->pref, n->aed[j], &blk)) == 0)
			err = io->write(io->ctx, blk, ab);
	}
	io->free(io->ctx, ab);
	return err;
}

void u26_node_free_space(struct u26_node *n, unsigned bs)
{
	u32 j;

	if (!n->sp)
		return;
	if (!n->inicb)
		u26_file_truncate(&n->f, n->sp, bs, 0);
	for (j = 0; j < n->naed; j++)
		u26_space_free(n->sp, n->pref, n->aed[j], 1);
	n->naed = 0;
	u26_space_free(n->sp, n->pref, n->lbn, 1);
	if (n->sp->app) {               /* write-once: the counts of the VAT's header */
		u32 *c = n->ftype == 4 ? &n->sp->app->ndirs : &n->sp->app->nfiles;
		if (*c)
			(*c)--;
	}
}

int u26_node_store(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *n, u8 *b, int fresh)
{
	unsigned bs = vol->bs;
	u32 hdr = n->efe ? EFE_SIZE : FE_SIZE, room, len, i;
	u64 blk;
	int err, adtype;

	if (n->readonly)
		return -U26_EOPNOTSUPP;
	/* (an entry not written yet may have no place: on a write-once disc, until written) */
	if (!fresh && (err = node_block(vol, n->pref, n->lbn, &blk)) < 0)
		return err;
	if (fresh) {
		struct u26_fe_new nf;
		memset(&nf, 0, sizeof(nf));
		nf.efe = n->efe;
		nf.ftype = n->ftype;
		nf.unique = n->unique;
		nf.parent_lbn = n->parent_lbn;
		nf.parent_pref = n->parent_pref;
		u26_put_fe(b, bs, &nf);
		n->ea_len = 0;
		if (vol->app) {             /* write-once: the counts of the VAT's header */
			if (n->ftype == 4)
				vol->app->ndirs++;
			else
				vol->app->nfiles++;
		}
	} else if ((err = io->read(io->ctx, blk, b)) < 0) {
		return err;
	}
	room = bs - hdr - n->ea_len;
	for (i = hdr + n->ea_len; i < bs; i++)
		b[i] = 0;
	if (n->inicb) {
		if (n->f.size > room)
			return -U26_ENOSPC;
		for (i = 0; i < n->f.size; i++)
			b[hdr + n->ea_len + i] = n->idata[i];
		len = (u32)n->f.size;
		adtype = U26_AD_IN_ICB;
	} else if ((err = node_ads(vol, io, n, b + hdr + n->ea_len, room, &len, &adtype)) < 0) {
		return err;
	}
	p16(b, ICB_FLAGS, (u16)(n->icbflags | adtype));
	b[ICB_FILE_TYPE] = n->ftype;
	p32(b, FE_UID, n->uid);
	p32(b, FE_GID, n->gid);
	p32(b, FE_PERMS, n->perms);
	p16(b, FE_LINKS, n->links);
	p64(b, FE_INFO_LEN, n->f.size);
	if (n->efe) {
		p64(b, 64, n->f.size);      /* object size (no named streams written) */
		p64(b, EFE_BLOCKS, n->inicb ? 0 : u26_file_recorded(&n->f));
		u26_put_time(b + EFE_ATIME, n->atime, n->atime_ns);
		u26_put_time(b + EFE_MTIME, n->mtime, n->mtime_ns);
		u26_put_time(b + EFE_ATTRTIME, n->ctime, n->ctime_ns);
		if (fresh)
			u26_put_time(b + 104, n->mtime, n->mtime_ns);
	} else {
		p64(b, FE_BLOCKS, n->inicb ? 0 : u26_file_recorded(&n->f));
		u26_put_time(b + FE_ATIME, n->atime, n->atime_ns);
		u26_put_time(b + FE_MTIME, n->mtime, n->mtime_ns);
		u26_put_time(b + FE_ATTRTIME, n->ctime, n->ctime_ns);
	}
	p32(b, n->efe ? EFE_EA_LEN : FE_EA_LEN, n->ea_len);
	u26_fe_finish(b, n->efe, n->tagver, n->lbn, n->ea_len, len);
	if ((err = u26_wmap(vol, n->pref, n->lbn, &blk)) < 0)     /* (write-once: read where it was, written anew) */
		return err;
	return io->write(io->ctx, blk, b);
}

int u26_dir_load(const struct u26_vol *vol, const struct u26_io *io, const struct u26_node *dir, u8 *d, u32 cap)
{
	u32 fb, nb = (u32)u26_div(dir->f.size + vol->bs - 1, vol->bs), i;
	int err;

	if (dir->f.size > cap)
		return -U26_ENOSPC;
	if (dir->inicb) {
		for (i = 0; i < dir->f.size; i++)
			d[i] = dir->idata[i];
		return 0;
	}
	for (fb = 0; fb < nb; fb++) {
		struct u26_ext m;
		u64 blk;
		if (!u26_file_map(&dir->f, fb, &m) || m.type == U26_EXT_UNALLOCATED)
			return -U26_EIO;
		if ((err = node_block(vol, m.pref, m.lbn, &blk)) < 0)
			return err;
		if ((u64)(fb + 1) * vol->bs > cap)
			return -U26_ENOSPC;     /* the caller sizes d in whole blocks */
		if ((err = io->read(io->ctx, blk, d + (u64)fb * vol->bs)) < 0)
			return err;
	}
	return 0;
}

/* re-tag the FIDs that start in blocks [b0, b1] of the directory and write
 * those blocks */
static int dir_flush(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *dir, u8 *d, u32 cap,
		     u32 b0, u32 b1)
{
	unsigned bs = vol->bs;
	u32 o = 0, l, fb;
	struct u26_fid f;
	int err;

	while ((l = u26_fid(d, o, (u32)dir->f.size, &f)) != 0) {
		fb = o / bs;
		if (fb >= b0 && fb <= b1) {
			struct u26_ext m;
			if (!u26_file_map(&dir->f, fb, &m))
				return -U26_EIO;
			u26_tag_set(d + o, U26_FID, U26_G16(d + o, 2), m.lbn, l);
			if ((o + l - 1) / bs > b1)
				b1 = (o + l - 1) / bs;      /* it runs into the next block */
		}
		o += l;
	}
	for (fb = b0; fb <= b1 && (u64)fb * bs < dir->f.size; fb++) {
		struct u26_ext m;
		u64 blk;
		if (!u26_file_map(&dir->f, fb, &m) || m.type == U26_EXT_UNALLOCATED)
			return -U26_EIO;
		if ((err = u26_wmap(vol, m.pref, m.lbn, &blk)) < 0)
			return err;
		if ((u64)(fb + 1) * bs > cap)
			return -U26_ENOSPC;
		/* bytes past the directory's end in its last block are zero */
		if ((u64)(fb + 1) * bs > dir->f.size) {
			u32 i;
			for (i = (u32)dir->f.size; i < (fb + 1) * bs; i++)
				d[i] = 0;
		}
		if ((err = io->write(io->ctx, blk, d + (u64)fb * bs)) < 0)
			return err;
	}
	return 0;
}

int u26_dir_insert(const struct u26_vol *vol, const struct u26_io *io, struct u26_space *sp, struct u26_node *dir,
		   u8 *d, u32 cap, const u8 *name, u8 name_len, u8 chars, u32 lbn, u16 pref, u32 unique, u8 *b)
{
	unsigned bs = vol->bs;
	u32 need = u26_fid_len(name_len), off, end, room, nb, have, fb, got, l;
	int reuse, err, moved = 0;

	reuse = u26_dir_slot(d, (u32)dir->f.size, need, &off);
	end = reuse ? (u32)dir->f.size : off + need;
	if (end > cap || u26_div((u64)end + bs - 1, bs) * bs > cap)
		return -U26_ENOSPC;
	u26_put_fid(d + off, dir->tagver, 0, chars, name, name_len, lbn, pref, unique, bs);
	if (dir->inicb) {
		room = bs - (dir->efe ? EFE_SIZE : FE_SIZE) - dir->ea_len;
		if (end <= room) {
			u32 i;
			dir->f.size = end;
			u26_tag_set(d + off, U26_FID, dir->tagver, dir->lbn, need);
			for (i = 0; i < end; i++)
				dir->idata[i] = d[i];
			return u26_node_store(vol, io, dir, b, 0);
		}
		/* outgrown its entry: the contents move to blocks of their own */
		dir->inicb = 0;
		dir->f.n = 0;
		moved = 1;
	}
	nb = (end + bs - 1) / bs;
	have = 0;
	for (l = 0; l < dir->f.n; l++)
		have += dir->f.ext[l].len;
	for (fb = have; fb < nb; fb += got) {
		u32 at;
		if ((err = u26_file_alloc(&dir->f, sp, bs, fb, nb - fb, &at, &got)) < 0)
			return err;
	}
	dir->f.size = end;
	if ((err = dir_flush(vol, io, dir, d, cap, moved ? 0 : off / bs, moved ? nb - 1 : (end - 1) / bs)) < 0)
		return err;
	return u26_node_store(vol, io, dir, b, 0);
}

int u26_dir_remove(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *dir, u8 *d, u32 cap, u32 off,
		   u8 *b)
{
	struct u26_fid f;
	u32 l = u26_fid(d, off, (u32)dir->f.size, &f);

	if (!l)
		return -U26_EIO;
	if (dir->inicb) {
		u32 i;
		u26_fid_delete(d + off, dir->lbn);
		for (i = 0; i < dir->f.size; i++)
			dir->idata[i] = d[i];
		return u26_node_store(vol, io, dir, b, 0);
	}
	d[off + FID_CHARS] |= U26_FIDC_DELETED;
	return dir_flush(vol, io, dir, d, cap, off / vol->bs, (off + l - 1) / vol->bs);
}

/* ------------------------------------------------------------------------- */
/* Writable mount (K2): bitmaps and integrity loaded, written back           */
/* ------------------------------------------------------------------------- */

static int read_run(const struct u26_io *io, u64 blk, u32 n, unsigned bs, u8 *out)
{
	u32 i;
	int err;

	for (i = 0; i < n; i++)
		if ((err = io->read(io->ctx, blk + i, out + (u64)i * bs)) < 0)
			return err;
	return 0;
}

static int node_add_ext(void *ctx, const struct u26_ext *e)
{
	struct { struct u26_ext *e; u32 n, cap; } *l = ctx;

	if (l->n == l->cap)
		return -U26_ENOSPC;
	l->e[l->n++] = *e;
	return 0;
}

static int load_bitmap_file(struct u26_rw *rw, const struct u26_vol *vol, const struct u26_io *io, int p)
{
	const struct u26_pmap *pm = &vol->pmaps[p];
	struct u26_rw_bm *x = &rw->bm[p];
	unsigned bs = vol->bs;
	struct u26_fe fe;
	struct u26_ext next;
	u64 blk;
	u32 i, pos;
	int err;

	x->fe = io->alloc(io->ctx, bs);
	if (!x->fe)
		return -U26_ENOMEM;
	x->fe_blk = vol->pmaps[pm->phys].start + (u64)pm->bitmap_file;
	x->fe_lbn = pm->bitmap_file;
	if ((err = io->read(io->ctx, x->fe_blk, x->fe)) < 0)
		return err;
	if ((err = u26_parse_fe(x->fe, bs, pm->bitmap_file, &fe)) < 0)
		return err;
	if (fe.adtype == U26_AD_IN_ICB) {
		x->embedded = 1;
		x->fe_off = fe.ad_off;
		return u26_bm_init(&x->bm, x->fe + fe.ad_off, fe.ad_len, bs, U26_G32(x->fe, fe.ad_off + TAG_LOCATION));
	}
	{
		struct { struct u26_ext *e; u32 n, cap; } l;
		l.e = x->ext;
		l.n = 0;
		l.cap = U26_RW_BM_EXTS;
		x->nbytes = (u32)fe.size;
		err = u26_parse_ads(x->fe, fe.ad_off, fe.ad_len, fe.adtype, (u16)pm->phys, bs, node_add_ext, &l, &next);
		if (err)
			return err < 0 ? err : -U26_EOPNOTSUPP;
		x->next = l.n;
	}
	x->buf = io->alloc(io->ctx, (u32)(u26_div(fe.size + bs - 1, bs) * bs));
	if (!x->buf)
		return -U26_ENOMEM;
	x->bufcap = (u32)(u26_div(fe.size + bs - 1, bs) * bs);
	for (i = 0, pos = 0; i < x->next; i++) {
		blk = vol->pmaps[pm->phys].start + (u64)x->ext[i].lbn;
		if ((u64)(pos + x->ext[i].len) * bs > u26_div(fe.size + bs - 1, bs) * bs)
			return -U26_EIO;
		if ((err = read_run(io, blk, x->ext[i].len, bs, x->buf + (u64)pos * bs)) < 0)
			return err;
		pos += x->ext[i].len;
	}
	return u26_bm_init(&x->bm, x->buf, (u32)fe.size, bs, U26_G32(x->buf, TAG_LOCATION));
}

/* append a run to an extent list, merged with the last extent when it continues it */
static int ext_merge(struct u26_ext *e, u32 *n, u32 cap, u16 pref, u32 lbn, u32 len, unsigned bs)
{
	if (*n && e[*n - 1].lbn + e[*n - 1].len == lbn && e[*n - 1].len + len <= ext_max_blocks(bs)) {
		e[*n - 1].len += len;
		return 0;
	}
	if (*n == cap)
		return -U26_ENOSPC;
	e[*n].lbn = lbn;
	e[*n].len = len;
	e[*n].pref = pref;
	e[*n].type = U26_EXT_RECORDED;
	(*n)++;
	return 0;
}

/* rewrite an entry's allocation descriptors as short ones, with its sizes */
static int fe_short_ads(u8 *b, unsigned bs, u32 loc, const struct u26_ext *e, u32 n, u64 info, u64 blocks)
{
	int efe = U26_G16(b, TAG_IDENT) == U26_EFE;
	u32 hdr = efe ? EFE_SIZE : FE_SIZE, ea = U26_G32(b, efe ? EFE_EA_LEN : FE_EA_LEN), i;

	if (hdr + ea + 8 * n > bs)
		return -U26_ENOSPC;
	for (i = hdr + ea; i < bs; i++)
		b[i] = 0;
	for (i = 0; i < n; i++)
		u26_put_short_ad(b + hdr + ea + 8 * i, e[i].len * bs, U26_EXT_RECORDED, e[i].lbn);
	p32(b, efe ? EFE_AD_LEN : FE_AD_LEN, 8 * n);
	p64(b, FE_INFO_LEN, info);
	if (efe) {
		p64(b, 64, info);
		p64(b, EFE_BLOCKS, blocks);
	} else {
		p64(b, FE_BLOCKS, blocks);
	}
	p16(b, ICB_FLAGS, (u16)((U26_G16(b, ICB_FLAGS) & ~7u) | U26_AD_SHORT));
	u26_tag_set(b, efe ? U26_EFE : U26_FE, U26_G16(b, 2), loc, hdr + ea + 8 * n);
	return 0;
}

/* the metadata bitmap descriptor gets g more bits, all free */
static void bm_extend(struct u26_bitmap *bm, u32 g)
{
	u32 cur = bm->nbits, nbits = cur + g, i;

	p32(bm->sbd, SBD_NUM_BITS, nbits);
	p32(bm->sbd, SBD_NUM_BYTES, (nbits + 7) / 8);
	bm->nbits = nbits;
	bm->bytes = SBD_BITS + (nbits + 7) / 8;
	for (i = cur; i < nbits; i++)       /* whatever was past the end does not count */
		bm->sbd[SBD_BITS + (i >> 3)] &= (u8)~(1u << (i & 7));
	set_bits(bm, cur, g, 1);
	bm->dirty_lo = 0;
	bm->dirty_hi = bm->bytes;
}

int u26_meta_grow(struct u26_rw *rw, u32 want)
{
	struct u26_vol *vol = rw->vol;
	const struct u26_io *io = rw->io;
	unsigned bs = vol->bs;
	struct u26_pmap *pm;
	struct u26_rw_bm *x;
	struct u26_bitmap *pb;
	u32 unit, align, g, lbn, nbytes, nblk, i, files[2], f;
	u64 maxext;
	int err;
	u8 *b;

	if (rw->meta < 0)
		return -U26_ENOSPC;
	pm = &vol->pmaps[rw->meta];
	x = &rw->bm[rw->meta];
	if (!rw->bm[pm->phys].loaded)
		return -U26_ENOSPC;
	pb = &rw->bm[pm->phys].bm;
	unit = pm->alloc_unit > 1 ? pm->alloc_unit : 1;
	align = pm->align_unit > unit ? pm->align_unit : unit;
	/* by half the current size, at least what was asked, in whole units */
	g = x->bm.nbits / 2 > want ? x->bm.nbits / 2 : want;
	g = (g + align - 1) / align * align;
	maxext = ext_max_blocks(bs) / align * align;
	if (g > maxext)
		g = (u32)maxext;
	while ((err = u26_bm_alloc_run(pb, align, g, &lbn)) == -U26_ENOSPC && g > align && g / 2 >= want)
		g = (g / 2 + align - 1) / align * align;
	if (err)
		return err;
	if (pm->nmeta == pm->meta_cap && !(pm->meta[pm->nmeta - 1].lbn + pm->meta[pm->nmeta - 1].len == lbn)) {
		u26_bm_free(pb, lbn, g);
		return -U26_ENOSPC;
	}

	/* the bitmap descriptor: in its entry while it fits, else in blocks */
	nbytes = SBD_BITS + (x->bm.nbits + g + 7) / 8;
	nblk = (nbytes + bs - 1) / bs;
	if (x->embedded && x->fe_off + nbytes <= bs) {
		int efe = U26_G16(x->fe, TAG_IDENT) == U26_EFE;
		bm_extend(&x->bm, g);
		p32(x->fe, efe ? EFE_AD_LEN : FE_AD_LEN, nbytes);
		p64(x->fe, FE_INFO_LEN, nbytes);
		if (efe)
			p64(x->fe, 64, nbytes);
	} else {
		u32 have = 0, blbn, room;
		for (i = 0; !x->embedded && i < x->next; i++)
			have += x->ext[i].len;
		if (x->embedded || have < nblk) {
			/* a new run, twice what is needed (room to grow again) */
			u8 *nb;
			room = nblk * 2;
			if ((err = u26_bm_alloc_run(pb, 1, room, &blbn)) < 0)
				return err;
			if (!(nb = io->alloc(io->ctx, room * bs))) {
				u26_bm_free(pb, blbn, room);
				return -U26_ENOMEM;
			}
			for (i = 0; i < room * bs; i++)
				nb[i] = 0;
			for (i = 0; i < x->bm.bytes; i++)
				nb[i] = x->bm.sbd[i];
			for (i = 0; !x->embedded && i < x->next; i++)
				u26_bm_free(pb, x->ext[i].lbn, x->ext[i].len);
			if (x->buf)
				io->free(io->ctx, x->buf);
			x->buf = nb;
			x->bufcap = room * bs;
			x->bm.sbd = nb;
			x->embedded = 0;
			x->ext[0].lbn = blbn;
			x->ext[0].len = room;
			x->ext[0].pref = (u16)pm->phys;
			x->ext[0].type = U26_EXT_RECORDED;
			x->next = 1;
			p32(nb, TAG_LOCATION, blbn);
			/* the file covers its whole extent (Windows chkdsk wants it so);
			 * readers take the bitmap's size from the descriptor */
			if ((err = fe_short_ads(x->fe, bs, x->fe_lbn, x->ext, 1, (u64)room * bs, room)) < 0 ||
			    (err = io->write(io->ctx, x->fe_blk, x->fe)) < 0)
				return err;
		} else if (nbytes > x->bufcap) {
			u8 *nb = io->alloc(io->ctx, have * bs);
			if (!nb)
				return -U26_ENOMEM;
			for (i = 0; i < have * bs; i++)
				nb[i] = i < x->bm.bytes ? x->bm.sbd[i] : 0;
			io->free(io->ctx, x->buf);
			x->buf = x->bm.sbd = nb;
			x->bufcap = have * bs;
		}
		bm_extend(&x->bm, g);
	}

	/* the metadata file (and its mirror entry, sharing the blocks) */
	if ((err = ext_merge(pm->meta, &pm->nmeta, pm->meta_cap, (u16)pm->phys, lbn, g, bs)) < 0)
		return err;
	if (!(b = io->alloc(io->ctx, bs)))
		return -U26_ENOMEM;
	files[0] = pm->meta_file;
	files[1] = pm->mirror_file;
	for (f = 0; f < 2 && !err; f++) {
		u64 blk = vol->pmaps[pm->phys].start + (u64)files[f], info, nbl;
		int efe;
		if (f && files[1] == files[0])
			break;
		if ((err = io->read(io->ctx, blk, b)) < 0)
			break;
		if (!u26_tag_ok(b, bs, -1, files[f])) {
			err = -U26_EIO;
			break;
		}
		efe = U26_G16(b, TAG_IDENT) == U26_EFE;
		info = U26_G64(b, FE_INFO_LEN) + (u64)g * bs;
		nbl = U26_G64(b, efe ? EFE_BLOCKS : FE_BLOCKS) + g;
		if ((err = fe_short_ads(b, bs, files[f], pm->meta, pm->nmeta, info, nbl)) == 0)
			err = io->write(io->ctx, blk, b);
	}
	io->free(io->ctx, b);
	return err;
}

static int meta_grow_cb(void *ctx, u16 pref, u32 want)
{
	struct u26_rw *rw = ctx;

	if ((int)pref != rw->meta)
		return -U26_ENOSPC;
	return u26_meta_grow(rw, want);
}

/* ------------------------------------------------------------------------- */
/* Write-once volumes: everything appended, the VAT recorded at each commit  */
/* ------------------------------------------------------------------------- */

#define VAT_PREV_VAT    132
#define VAT_NUM_FILES   136
#define VAT_NUM_DIRS    140

/* x (partition block) up to the start of a write unit; units count from a->skew (medium blocks) */
static u32 unit_up(const struct u26_app *a, u32 start, u32 x)
{
	u32 u = a->unit ? a->unit : 1, abs = start + x - a->skew % u;
	return (abs + u - 1) / u * u + a->skew % u - start;
}

static int app_alloc(struct u26_app *a, struct u26_pmap *vpm, u32 plen, u16 pref, u32 want, u32 *lbn, u32 *got)
{
	u32 i;

	if (!want)
		return -U26_EINVAL;
	if ((int)pref == a->phys) {
		if (a->nwa >= plen)
			return -U26_ENOSPC;
		*lbn = a->nwa;
		*got = want < plen - a->nwa ? want : plen - a->nwa;
		a->nwa += *got;
		a->changed = 1;
		return 0;
	}
	if ((int)pref != a->virt)
		return -U26_EROFS;
	/* new virtual blocks: a place on the disc when they are written (u26_wmap),
	 * so nothing taken waits unwritten among what is (a disc is written in order) */
	if (vpm->nvat + want > a->vatcap || a->nwa + want > plen)
		return -U26_ENOSPC;
	*lbn = vpm->nvat;
	for (i = 0; i < want; i++)
		vpm->vat[vpm->nvat++] = U26_VAT_NEW;
	*got = want;
	a->changed = 1;
	return 0;
}

/* The VAT's contents (header and entries) from its file entry fe. */
static int app_read_vat(const struct u26_io *io, const struct u26_vol *vol, const struct u26_app *a, const u8 *fe,
			u32 loc, u8 *out, u64 size)
{
	struct u26_fe f;
	unsigned bs = vol->bs;
	u32 i, pos = 0;
	int err = 0;
	u8 *b;

	if ((err = u26_parse_fe(fe, bs, loc, &f)) < 0)
		return err;
	if (f.adtype == U26_AD_IN_ICB) {
		for (i = 0; i < size; i++)
			out[i] = fe[f.ad_off + i];
		return 0;
	}
	if (f.adtype != U26_AD_SHORT || !(b = io->alloc(io->ctx, bs)))
		return f.adtype != U26_AD_SHORT ? -U26_EOPNOTSUPP : -U26_ENOMEM;
	for (i = 0; i + 8 <= f.ad_len && pos < size && !err; i += 8) {
		u32 len = U26_G32(fe, f.ad_off + i) & 0x3FFFFFFFu, lbn = U26_G32(fe, f.ad_off + i + 4), k;
		for (k = 0; k * bs < len && pos < size && !err; k++) {
			u32 n = size - pos < bs ? (u32)(size - pos) : bs, j;
			if ((err = io->read(io->ctx, (u64)vol->pmaps[a->phys].start + lbn + k, b)) < 0)
				break;
			for (j = 0; j < n; j++)
				out[pos + j] = b[j];
			pos += n;
		}
	}
	io->free(io->ctx, b);
	return err < 0 ? err : pos < size ? -U26_EIO : 0;
}

int u26_rw_setup_app(struct u26_rw *rw, struct u26_vol *vol, const struct u26_io *io, u64 vat_blk, u64 next,
		     u32 unit, u32 skew, u32 gap)
{
	struct u26_app *a;
	struct u26_pmap *vpm;
	const struct u26_pmap *ph;
	struct u26_fe f;
	unsigned bs = vol->bs;
	u32 first, n, i, written;
	int p, err;
	u8 *t;

	memset(rw, 0, sizeof(*rw));
	rw->vol = vol;
	rw->io = io;
	a = &rw->app_s;
	a->virt = a->phys = -1;
	for (p = 0; p < vol->npmaps; p++) {
		if (vol->pmaps[p].kind == U26_PM_VIRT) {
			if (a->virt >= 0)
				return -U26_EROFS;
			a->virt = p;
		} else if (vol->pmaps[p].kind != U26_PM_PHYS) {
			return -U26_EROFS;      /* metadata, sparable maps with a VAT: not written */
		}
	}
	if (a->virt < 0)
		return -U26_EINVAL;
	vpm = &vol->pmaps[a->virt];
	a->phys = vpm->phys;
	ph = &vol->pmaps[a->phys];
	if (vat_blk < ph->start || vat_blk >= (u64)ph->start + ph->length)
		return -U26_EIO;
	a->unit = unit ? unit : 1;
	a->skew = skew;
	a->gap = gap;
	/* the VAT: its entry, its header (kept for the next ones) */
	if (!(a->fe = io->alloc(io->ctx, bs)))
		return -U26_ENOMEM;
	rw->app = a;                    /* (u26_rw_release frees what follows) */
	if ((err = io->read(io->ctx, vat_blk, a->fe)) < 0)
		return err;
	if ((err = u26_parse_fe(a->fe, bs, (u32)(vat_blk - ph->start), &f)) < 0)
		return err;
	if (f.ftype != U26_FT_VAT20 || f.size < 152 || f.size > (64u << 20))
		return -U26_EROFS;          /* a UDF 1.50 VAT: not written */
	if (!(t = io->alloc(io->ctx, (u32)f.size)))
		return -U26_ENOMEM;
	err = app_read_vat(io, vol, a, a->fe, (u32)(vat_blk - ph->start), t, f.size);
	if (!err)
		err = u26_vat_entries(t, f.size, &first, &n);
	if (!err && (a->hdr = io->alloc(io->ctx, first))) {
		for (i = 0; i < first; i++)
			a->hdr[i] = t[i];
		a->hdrlen = first;
		a->nfiles = U26_G32(t, VAT_NUM_FILES);
		a->ndirs = U26_G32(t, VAT_NUM_DIRS);
	} else if (!err) {
		err = -U26_ENOMEM;
	}
	/* the entries, as this VAT has them: ours, with room to grow (the glue's
	 * array goes back at release) */
	if (!err) {
		a->vatcap = n + 4096;
		a->orig_vat = vpm->vat;
		a->orig_n = vpm->nvat;
		a->own_vat = 1;
		if (!(vpm->vat = io->alloc(io->ctx, a->vatcap * 4)))
			err = -U26_ENOMEM;
		for (i = 0; !err && i < n; i++)
			vpm->vat[i] = U26_G32(t, first + 4 * i);
		vpm->nvat = n;
	}
	io->free(io->ctx, t);
	if (err)
		return err;
	/* appended from the block after the VAT (or the disc's next writable one), at a unit */
	written = (u32)(vat_blk - ph->start) + 1;
	if (next > (u64)ph->start + written && next <= (u64)ph->start + ph->length)
		written = (u32)(next - ph->start);
	a->nwa = a->frozen = unit_up(a, ph->start, written);
	a->prev_vat = (u32)(vat_blk - ph->start);
	/* unique IDs: from the integrity descriptor (open on write-once discs, never rewritten) */
	if (vol->lvid_len && (rw->lvid = io->alloc(io->ctx, bs))) {
		rw->lvid_blk = vol->lvid_loc;
		if (io->read(io->ctx, rw->lvid_blk, rw->lvid) < 0 || u26_lvid_read(rw->lvid, bs, vol->lvid_loc, &rw->lv) < 0)
			rw->lv.unique = 16;
	}
	rw->sp.app = a;
	rw->sp.app_vpm = vpm;
	rw->sp.app_plen = ph->length;
	vol->app = a;
	return 0;
}

/* The VAT, after everything written: its contents at nwa when they do not
 * fit in its entry, the entry in the last block of a write unit. */
static int app_commit(struct u26_rw *rw, const struct u26_vol *vol, const struct u26_io *io)
{
	struct u26_app *a = rw->app;
	const struct u26_pmap *vpm = &vol->pmaps[a->virt], *ph = &vol->pmaps[a->phys];
	unsigned bs = vol->bs;
	u32 size = a->hdrlen + 4 * vpm->nvat, i, efe, fixed, ea, room, al = 0, nb = 0, loc, flags;
	u8 *v, *fe = a->fe;
	int err = 0;

	if (!a->changed)
		return 0;
	if (!(v = io->alloc(io->ctx, (size + bs - 1) / bs * bs)))
		return -U26_ENOMEM;
	for (i = 0; i < (size + bs - 1) / bs * bs; i++)
		v[i] = i < a->hdrlen ? a->hdr[i] : 0;
	p32(v, VAT_PREV_VAT, a->prev_vat);
	p32(v, VAT_NUM_FILES, a->nfiles);
	p32(v, VAT_NUM_DIRS, a->ndirs);
	for (i = 0; i < vpm->nvat; i++)
		p32(v, a->hdrlen + 4 * i, vpm->vat[i] >= ph->length ? U26_VAT_FREE : vpm->vat[i]);
	efe = U26_G16(fe, TAG_IDENT) == U26_EFE;
	fixed = efe ? EFE_SIZE : FE_SIZE;
	ea = U26_G32(fe, efe ? EFE_EA_LEN : FE_EA_LEN);
	room = bs - fixed - ea;
	for (i = fixed + ea; i < bs; i++)
		fe[i] = 0;
	flags = U26_G16(fe, ICB_FLAGS) & ~7u;
	if (size <= room) {
		for (i = 0; i < size; i++)
			fe[fixed + ea + i] = v[i];
		al = size;
		flags |= U26_AD_IN_ICB;
	} else {
		nb = (size + bs - 1) / bs;
		if (a->nwa + nb + 1 > ph->length)
			err = -U26_ENOSPC;
		for (i = 0; i < nb && !err; i++)
			err = io->write(io->ctx, (u64)ph->start + a->nwa + i, v + (u64)i * bs);
		p32(fe, fixed + ea, size);  /* short_ad, recorded */
		p32(fe, fixed + ea + 4, a->nwa);
		al = 8;
		flags |= U26_AD_SHORT;
		a->nwa += nb;
	}
	io->free(io->ctx, v);
	if (err)
		return err;
	/* the entry ends the recorded area, in the last block of its unit: readers
	 * (Linux looks 3 blocks back) find it in the disc's last recorded block */
	loc = unit_up(a, ph->start, a->nwa + 1) - 1;
	if (loc >= ph->length)
		return -U26_ENOSPC;
	p16(fe, ICB_FLAGS, (u16)flags);
	p64(fe, FE_INFO_LEN, size);
	if (efe) {
		p64(fe, 64, size);          /* object size */
		p64(fe, EFE_BLOCKS, nb);
	} else {
		p64(fe, FE_BLOCKS, nb);
	}
	p32(fe, efe ? EFE_AD_LEN : FE_AD_LEN, al);
	u26_tag_set(fe, U26_G16(fe, TAG_IDENT), U26_G16(fe, 2), loc, fixed + ea + al);
	if ((err = io->write(io->ctx, (u64)ph->start + loc, fe)) < 0)
		return err;
	a->prev_vat = loc;
	a->rec_end = loc + 1;
	/* what follows starts at a unit, past the blocks a drive may skip */
	a->nwa = a->rec_end;
	if (a->gap && a->nwa + a->gap < ph->length)
		a->nwa += a->gap;
	a->frozen = a->nwa;
	a->changed = 0;
	return 0;
}

int u26_rw_setup(struct u26_rw *rw, struct u26_vol *vol, const struct u26_io *io)
{
	unsigned bs = vol->bs;
	int p, err;
	u8 *b;

	memset(rw, 0, sizeof(*rw));
	rw->vol = vol;
	rw->io = io;
	rw->sp.grow = meta_grow_cb;
	rw->sp.grow_ctx = rw;
	rw->meta = -1;
	for (p = 0; p < vol->npmaps; p++) {
		const struct u26_pmap *pm = &vol->pmaps[p];
		struct u26_rw_bm *x = &rw->bm[p];
		if (pm->kind == U26_PM_VIRT || pm->kind == U26_PM_SPAR)
			return -U26_EROFS;      /* write-once and sparable media: not yet */
		if (pm->kind == U26_PM_PHYS) {
			u32 nb;
			if (pm->access != 0 && pm->access != 3 && pm->access != 4)
				return -U26_EROFS;
			if (!pm->bm_bytes)
				continue;           /* no bitmap (partition of another map) */
			nb = (u32)u26_div(pm->bm_bytes + bs - 1, bs);
			if (!(x->buf = io->alloc(io->ctx, nb * bs)))
				return -U26_ENOMEM;
			x->bufcap = nb * bs;
			x->ext[0].lbn = pm->bm_lbn;
			x->ext[0].len = nb;
			x->next = 1;
			x->nbytes = pm->bm_bytes;
			if ((err = read_run(io, pm->start + (u64)pm->bm_lbn, nb, bs, x->buf)) < 0 ||
			    (err = u26_bm_init(&x->bm, x->buf, pm->bm_bytes, bs, pm->bm_lbn)) < 0)
				return err;
			x->phys = p;
		} else if (pm->kind == U26_PM_META) {
			if (pm->bitmap_file == 0xFFFFFFFFu)
				return -U26_EROFS;
			if (pm->dup)
				return -U26_EROFS;  /* a separate mirror copy to keep: not yet */
			x->phys = pm->phys;
			if ((err = load_bitmap_file(rw, vol, io, p)) < 0)
				return err;
			rw->meta = p;
		} else {
			continue;
		}
		x->loaded = 1;
		rw->sp.bm[p] = &x->bm;
	}
	/* the integrity descriptor: the last valid one of the sequence */
	if (!vol->lvid_len)
		return -U26_EROFS;
	if (!(b = io->alloc(io->ctx, bs)))
		return -U26_ENOMEM;
	rw->lvid = b;
	rw->lvid_blk = vol->lvid_loc;
	if ((err = io->read(io->ctx, rw->lvid_blk, b)) < 0)
		return err;
	if ((err = u26_lvid_read(b, bs, vol->lvid_loc, &rw->lv)) < 0)
		return err;
	if (U26_G32(b, 32) != 0)
		return -U26_EROFS;          /* the sequence goes on elsewhere: not followed yet */
	if (!rw->lv.closed)
		return -U26_EUCLEAN;        /* left open: check it before writing */
	return 0;
}

void u26_rw_release(struct u26_rw *rw, const struct u26_io *io)
{
	int p;

	for (p = 0; p < U26_MAX_PMAPS; p++) {
		if (rw->bm[p].buf)
			io->free(io->ctx, rw->bm[p].buf);
		if (rw->bm[p].fe)
			io->free(io->ctx, rw->bm[p].fe);
	}
	if (rw->lvid)
		io->free(io->ctx, rw->lvid);
	if (rw->app) {
		struct u26_app *a = rw->app;
		struct u26_vol *vol = rw->vol;
		if (a->own_vat) {           /* the glue's array back, as long as it was */
			struct u26_pmap *vpm = &vol->pmaps[a->virt];
			if (vpm->vat)
				io->free(io->ctx, vpm->vat);
			vpm->vat = a->orig_vat;
			vpm->nvat = a->orig_n;
		}
		if (a->fe)
			io->free(io->ctx, a->fe);
		if (a->hdr)
			io->free(io->ctx, a->hdr);
		vol->app = 0;
	}
	memset(rw, 0, sizeof(*rw));
}

static int write_bitmap(struct u26_rw_bm *x, const struct u26_vol *vol, const struct u26_io *io)
{
	unsigned bs = vol->bs;
	u32 b0, b1, fb, i, pos;
	int err;

	if (!x->loaded || !x->bm.dirty_hi)
		return 0;
	u26_bm_seal(&x->bm, bs);
	if (x->embedded) {
		u32 adlen = U26_G32(x->fe, U26_G16(x->fe, TAG_IDENT) == U26_EFE ? EFE_AD_LEN : FE_AD_LEN);
		u26_tag_set(x->fe, U26_G16(x->fe, TAG_IDENT), U26_G16(x->fe, 2), x->fe_lbn, x->fe_off + adlen);
		if ((err = io->write(io->ctx, x->fe_blk, x->fe)) < 0)
			return err;
		x->bm.dirty_hi = 0;
		return 0;
	}
	b0 = x->bm.dirty_lo / bs;
	b1 = (x->bm.dirty_hi - 1) / bs;
	for (fb = b0; fb <= b1; fb++) {
		for (i = 0, pos = 0; i < x->next; i++) {
			if (fb < pos + x->ext[i].len)
				break;
			pos += x->ext[i].len;
		}
		if (i == x->next)
			return -U26_EIO;
		err = io->write(io->ctx, vol->pmaps[x->phys].start + (u64)x->ext[i].lbn + (fb - pos),
				x->buf + (u64)fb * bs);
		if (err < 0)
			return err;
	}
	x->bm.dirty_hi = 0;
	return 0;
}

int u26_rw_sync(struct u26_rw *rw, const struct u26_vol *vol, const struct u26_io *io, int close, s64 sec, long nsec)
{
	int p, err;

	if (rw->app)
		return app_commit(rw, vol, io);     /* the integrity descriptor stays as it is (UDF 2.2.11) */

	for (p = 0; p < vol->npmaps; p++)
		if ((err = write_bitmap(&rw->bm[p], vol, io)) < 0)
			return err;
	for (p = 0; p < vol->npmaps && (u32)p < rw->lv.np; p++)
		if (rw->bm[p].loaded)
			rw->lv.free[p] = rw->bm[p].bm.nfree;
	rw->lv.closed = close;
	if ((err = u26_lvid_write(rw->lvid, vol->bs, vol->lvid_loc, &rw->lv, sec, nsec)) < 0)
		return err;
	return io->write(io->ctx, rw->lvid_blk, rw->lvid);
}

u64 u26_rw_unique(struct u26_rw *rw)
{
	u64 u = rw->lv.unique;

	if (u < 16)
		u = 16;                     /* 0-15 are reserved (UDF 3.2.1.1) */
	rw->lv.unique = u + 1;
	if ((u32)rw->lv.unique < 16)
		rw->lv.unique = (rw->lv.unique & ~(u64)0xFFFFFFFFu) + 16;   /* low 32 bits wrap: skip 0-15 */
	return u;
}

int u26_symlink_encode(const char *path, int len, u8 *out, u32 cap)
{
	u32 o = 0;
	int i = 0, s, r;

	if (len > 0 && path[0] == '/') {
		if (o + 4 > cap)
			return -U26_ENAMETOOLONG;
		out[o] = 2;                 /* the root */
		out[o + 1] = 0;
		out[o + 2] = out[o + 3] = 0;
		o += 4;
	}
	while (i < len) {
		while (i < len && path[i] == '/')
			i++;
		if (i >= len)
			break;
		s = i;
		while (i < len && path[i] != '/')
			i++;
		if (o + 4 > cap)
			return -U26_ENAMETOOLONG;
		out[o + 1] = 0;
		out[o + 2] = out[o + 3] = 0;
		if (i - s == 2 && path[s] == '.' && path[s + 1] == '.') {
			out[o] = 3;
		} else if (i - s == 1 && path[s] == '.') {
			out[o] = 4;
		} else {
			out[o] = 5;
			r = u26_utf8_to_cs0(path + s, i - s, out + o + 4, (int)(cap - o - 4) < 255 ? (int)(cap - o - 4) : 255);
			if (r < 0)
				return r;
			out[o + 1] = (u8)r;
		}
		o += 4 + out[o + 1];
	}
	return (int)o;
}

int u26_dir_set_parent(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *dir, u8 *d, u32 cap,
		       u32 lbn, u16 pref, u32 unique, u8 *b)
{
	u32 o = 0, l;
	struct u26_fid f;

	while ((l = u26_fid(d, o, (u32)dir->f.size, &f)) != 0) {
		if ((f.chars & U26_FIDC_PARENT) && !(f.chars & U26_FIDC_DELETED)) {
			p32(d + o, FID_ICB + 4, lbn);
			p16(d + o, FID_ICB + 8, pref);
			p32(d + o, FID_ICB + 12, unique);
			if (dir->inicb) {
				u32 i;
				u26_tag_set(d + o, U26_FID, U26_G16(d + o, 2), dir->lbn, l);
				for (i = 0; i < dir->f.size; i++)
					dir->idata[i] = d[i];
				return u26_node_store(vol, io, dir, b, 0);
			}
			return dir_flush(vol, io, dir, d, cap, o / vol->bs, (o + l - 1) / vol->bs);
		}
		o += l;
	}
	return -U26_EIO;
}

int u26_dir_empty(const u8 *d, u32 n)
{
	u32 o = 0, l;
	struct u26_fid f;

	while ((l = u26_fid(d, o, n, &f)) != 0) {
		if (!(f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT)))
			return 0;
		o += l;
	}
	return 1;
}
