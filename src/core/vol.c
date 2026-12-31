/*
 * vol.c - UDF volume: mount, address translation (see include/udf_vol.h)
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "udf_vol.h"

#define MAX_VDS_BLOCKS  256
#define MAX_AED_CHAIN   65536
#define MAX_LVID_CHAIN  64

static void vlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("udf: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ------------------------------------------------------------------------- */
/* extent lists                                                              */
/* ------------------------------------------------------------------------- */

int udf_extlist_push(udf_extlist_t *l, udf_extent_t e)
{
    if (l->n == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 8;
        udf_extent_t *v = realloc(l->v, cap * sizeof(*v));
        if (!v)
            return -ENOMEM;
        l->v = v;
        l->cap = cap;
    }
    l->v[l->n++] = e;
    return 0;
}

void udf_extlist_free(udf_extlist_t *l)
{
    free(l->v);
    memset(l, 0, sizeof(*l));
}

/* ------------------------------------------------------------------------- */
/* address translation                                                       */
/* ------------------------------------------------------------------------- */

/* Sparable partition: block lbn of the partition, through the sparing table. */
static int map_sparable(udf_vol_t *vol, const udf_pmap_t *pm, uint32_t lbn, uint64_t *block, uint32_t *contig)
{
    const udf_part_t *p = &vol->parts[pm->part];
    if (lbn >= p->length)
        return -ERANGE;
    uint32_t c = p->length - lbn;
    if (pm->packet && pm->stable) {
        uint32_t pkt = lbn / pm->packet * pm->packet;
        for (uint32_t i = 0; i < pm->nspare; i++) {
            uint32_t orig = get32(pm->stable, ST_MAP + 8 * i);
            if (orig >= ST_AVAILABLE)
                continue;
            if (orig == pkt) {
                *block = (uint64_t)get32(pm->stable, ST_MAP + 8 * i + 4) + (lbn - pkt);
                *contig = pkt + pm->packet - lbn;
                return 0;
            }
            if (orig > lbn && orig - lbn < c)
                c = orig - lbn;
        }
    }
    *block = (uint64_t)p->start + lbn;
    *contig = c;
    return 0;
}

/* Map a byte offset inside a file described by `ext` (physical partition). */
static int map_in_extents(udf_vol_t *vol, const udf_extlist_t *ext, uint64_t off,
                          uint64_t *block, uint32_t *contig)
{
    const udf_pmap_t *ppm = &vol->pmaps[vol->phys_pref];
    const udf_part_t *pp = &vol->parts[ppm->part];
    uint64_t pos = 0;
    for (uint32_t i = 0; i < ext->n; i++) {
        const udf_extent_t *e = &ext->v[i];
        uint64_t len = (e->len + vol->bs - 1) / vol->bs * vol->bs;
        if (off < pos + len) {
            if (e->type != EXT_RECORDED && e->type != EXT_ALLOCATED)
                return -EIO;
            uint64_t rel = (off - pos) / vol->bs;
            *block = pp->start + (uint64_t)e->loc.lbn + rel;
            *contig = (uint32_t)(len / vol->bs - rel);
            if (ppm->kind == PM_SPARABLE) {
                uint32_t c;
                int err = map_sparable(vol, ppm, e->loc.lbn + (uint32_t)rel, block, &c);
                if (err)
                    return err;
                if (c < *contig)
                    *contig = c;
            }
            return 0;
        }
        pos += len;
    }
    return -ERANGE;
}

uint32_t udf_vol_contig(udf_vol_t *vol, uint16_t pref, uint32_t lbn)
{
    if (pref >= vol->npmaps || vol->pmaps[pref].kind != PM_METADATA)
        return UINT32_MAX;
    udf_pmap_t *pm = &vol->pmaps[pref];
    uint64_t block;
    uint32_t c = 0, c2;
    if (map_in_extents(vol, &pm->meta, (uint64_t)lbn * vol->bs, &block, &c))
        return 0;
    if (pm->duplicate && pm->mirror.n &&
        !map_in_extents(vol, &pm->mirror, (uint64_t)lbn * vol->bs, &block, &c2) && c2 < c)
        c = c2;
    return c;
}

int udf_vol_map(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint64_t *block, uint32_t *contig)
{
    if (pref >= vol->npmaps)
        return -EINVAL;
    udf_pmap_t *pm = &vol->pmaps[pref];

    switch (pm->kind) {
    case PM_PHYSICAL: {
        const udf_part_t *p = &vol->parts[pm->part];
        if (lbn >= p->length)
            return -ERANGE;
        *block = (uint64_t)p->start + lbn;
        *contig = p->length - lbn;
        return 0;
    }
    case PM_SPARABLE:
        return map_sparable(vol, pm, lbn, block, contig);
    case PM_METADATA: {
        int err = map_in_extents(vol, &pm->meta, (uint64_t)lbn * vol->bs, block, contig);
        if (err == -EIO && pm->mirror.n)        /* main copy unreadable: use the mirror */
            err = map_in_extents(vol, &pm->mirror, (uint64_t)lbn * vol->bs, block, contig);
        return err;
    }
    case PM_VIRTUAL: {
        const udf_part_t *p = &vol->parts[pm->part];
        if (lbn >= pm->vat_n)
            return -EIO;
        if (pm->vat[lbn] >= UDF_VAT_FREED)
            return -ENODATA;    /* never written (e.g. a directory's spare block): zeros */
        if (pm->vat[lbn] >= p->length)
            return -EIO;
        *block = (uint64_t)p->start + pm->vat[lbn];
        /* consecutive virtual blocks recorded consecutively map as one run */
        uint32_t n = 1;
        while (lbn + n < pm->vat_n && pm->vat[lbn + n] == pm->vat[lbn] + n)
            n++;
        *contig = n;
        return 0;
    }
    default:
        return -ENOTSUP;
    }
}

int udf_vol_read(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t count, void *buf)
{
    uint8_t *p = buf;
    while (count > 0) {
        uint64_t block;
        uint32_t contig;
        int err = udf_vol_map(vol, pref, lbn, &block, &contig);
        if (err == -ENODATA) {
            memset(p, 0, vol->bs);
            p += vol->bs;
            lbn++;
            count--;
            continue;
        }
        if (err)
            return err;
        uint32_t n = contig < count ? contig : count;
        if ((err = udf_bc_read(vol->bc, block, n, p)) < 0)
            return err;
        p += (size_t)n * vol->bs;
        lbn += n;
        count -= n;
    }
    return 0;
}

static int write_mapped(udf_vol_t *vol, const udf_extlist_t *ext, uint16_t pref, uint32_t lbn,
                        uint32_t count, const uint8_t *p, udf_bc_class_t cls)
{
    while (count > 0) {
        uint64_t block;
        uint32_t contig;
        int err = ext ? map_in_extents(vol, ext, (uint64_t)lbn * vol->bs, &block, &contig)
                      : udf_vol_map(vol, pref, lbn, &block, &contig);
        if (err)
            return err;
        uint32_t n = contig < count ? contig : count;
        if ((err = udf_bc_write(vol->bc, block, n, p, cls)) < 0)
            return err;
        p += (size_t)n * vol->bs;
        lbn += n;
        count -= n;
    }
    return 0;
}

/*
 * Write-once volume: where virtual block v is written. A block placed in an
 * epoch not frozen yet is rewritten where it is (it is still only in the
 * cache); otherwise it moves to the next physical block and its VAT entry
 * follows. For a partial write (!full) the moved block first gets its old
 * contents (zeros if it was never written).
 */
static int virt_target(udf_vol_t *vol, udf_pmap_t *pm, uint32_t v, bool full, udf_bc_class_t cls,
                       uint64_t *block)
{
    const udf_part_t *p = &vol->parts[pm->part];
    if (v >= pm->vat_n)
        return -EIO;
    uint32_t cur = pm->vat[v];
    if (cur >= UDF_VAT_FREED)
        cur = UDF_VAT_NEW;                      /* never written: starts as zeros */
    if (cur != UDF_VAT_NEW && cur >= vol->frozen_end) {
        *block = (uint64_t)p->start + cur;
        return 0;
    }
    if (vol->nwa >= p->length)
        return -ENOSPC;
    uint32_t np = vol->nwa++;
    udf_vol_mark_changed(vol);
    if (!full) {
        uint8_t *b = calloc(1, vol->bs);
        if (!b)
            return -ENOMEM;
        int err = cur == UDF_VAT_NEW ? 0 : udf_bc_read(vol->bc, (uint64_t)p->start + cur, 1, b);
        if (!err)
            err = udf_bc_write(vol->bc, (uint64_t)p->start + np, 1, b, cls);
        free(b);
        if (err)
            return err;
    }
    pm->vat[v] = np;
    *block = (uint64_t)p->start + np;
    return 0;
}

int udf_vol_write(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t count, const void *buf,
                  udf_bc_class_t cls)
{
    if (!vol->rw)
        return -EROFS;
    if (pref >= vol->npmaps)
        return -EINVAL;
    udf_pmap_t *pm = &vol->pmaps[pref];
    if (pm->kind == PM_VIRTUAL) {
        if (!vol->append)
            return -EROFS;
        const uint8_t *q = buf;
        for (uint32_t i = 0; i < count; i++, q += vol->bs) {
            uint64_t block;
            int err = virt_target(vol, pm, lbn + i, true, cls, &block);
            if (!err)
                err = udf_bc_write(vol->bc, block, 1, q, cls);
            if (err)
                return err;
        }
        return 0;
    }
    if (pm->kind == PM_METADATA) {
        int err = write_mapped(vol, &pm->meta, pref, lbn, count, buf, cls);
        if (!err && pm->duplicate && pm->mirror.n)
            err = write_mapped(vol, &pm->mirror, pref, lbn, count, buf, UDF_BC_MIRROR);
        return err;
    }
    return write_mapped(vol, NULL, pref, lbn, count, buf, cls);
}

/* ------------------------------------------------------------------------- */
/* file entries                                                              */
/* ------------------------------------------------------------------------- */

int udf_vol_write_partial(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t off, uint32_t len,
                          const void *buf, udf_bc_class_t cls, unsigned flags)
{
    if (!vol->rw)
        return -EROFS;
    if (pref >= vol->npmaps || off + (uint64_t)len > vol->bs)
        return -EINVAL;
    udf_pmap_t *pm = &vol->pmaps[pref];
    uint64_t block;
    uint32_t contig;
    if (pm->kind == PM_VIRTUAL) {
        if (!vol->append)
            return -EROFS;
        int err = virt_target(vol, pm, lbn, false, cls, &block);
        return err ? err : udf_bc_write_partial(vol->bc, block, off, len, buf, cls, flags);
    }
    int err = pm->kind == PM_METADATA ? map_in_extents(vol, &pm->meta, (uint64_t)lbn * vol->bs, &block, &contig)
                                      : udf_vol_map(vol, pref, lbn, &block, &contig);
    if (!err)
        err = udf_bc_write_partial(vol->bc, block, off, len, buf, cls, flags);
    if (!err && pm->kind == PM_METADATA && pm->duplicate && pm->mirror.n) {
        err = map_in_extents(vol, &pm->mirror, (uint64_t)lbn * vol->bs, &block, &contig);
        if (!err)
            err = udf_bc_write_partial(vol->bc, block, off, len, buf, UDF_BC_MIRROR, flags);
    }
    return err;
}

static int parse_ads(udf_vol_t *vol, const uint8_t *ad, uint32_t ad_len, int ad_type,
                     uint16_t pref, udf_extlist_t *out, int depth)
{
    size_t sz = ad_type == AD_SHORT ? 8 : 16;
    for (uint32_t o = 0; o + sz <= ad_len; o += (uint32_t)sz) {
        uint32_t raw = get32(ad, o);
        udf_extent_t e = { .len = raw & EXT_LEN_MASK, .type = (uint8_t)(raw >> 30) };
        if (e.len == 0)
            break;                              /* end of the descriptor list */
        if (ad_type == AD_SHORT) {
            e.loc.lbn = get32(ad, o + 4);
            e.loc.pref = pref;
        } else {
            udf_lbaddr_get(ad + o + 4, &e.loc);
        }

        if (e.type == EXT_NEXT) {               /* continue in an Allocation Extent Descriptor */
            if (depth >= MAX_AED_CHAIN)
                return -ELOOP;
            uint8_t *aed = malloc(vol->bs);
            if (!aed)
                return -ENOMEM;
            int err = udf_vol_read(vol, e.loc.pref, e.loc.lbn, 1, aed);
            if (!err && !udf_tag_ok(aed, vol->bs, TID_AED, e.loc.lbn))
                err = -EIO;
            uint32_t len = err ? 0 : get32(aed, AED_AD_LEN);
            if (!err && len > vol->bs - AED_SIZE)
                err = -EIO;
            if (!err)
                err = parse_ads(vol, aed + AED_SIZE, len, ad_type, e.loc.pref, out, depth + 1);
            free(aed);
            return err;
        }
        int err = udf_extlist_push(out, e);
        if (err)
            return err;
    }
    return 0;
}

/* Locate the allocation descriptor area of an (E)FE. */
static int fe_ad_area(const uint8_t *fe, uint32_t bs, size_t *off, uint32_t *len, int *ad_type)
{
    bool efe = get16(fe, TAG_IDENT) == TID_EFE;
    size_t base = efe ? EFE_SIZE : FE_SIZE;
    uint32_t ea = get32(fe, efe ? EFE_EA_LEN : FE_EA_LEN);
    uint32_t ad = get32(fe, efe ? EFE_AD_LEN : FE_AD_LEN);
    if (base + (uint64_t)ea + ad > bs)
        return -EIO;
    *off = base + ea;
    *len = ad;
    *ad_type = get16(fe, ICB_FLAGS) & 7;
    return 0;
}

int udf_vol_fe_extents(udf_vol_t *vol, const uint8_t *fe, uint16_t fe_pref, udf_extlist_t *out)
{
    size_t off;
    uint32_t len;
    int ad_type;
    int err = fe_ad_area(fe, vol->bs, &off, &len, &ad_type);
    if (err)
        return err;
    if (ad_type == AD_IN_ICB)
        return 0;
    if (ad_type != AD_SHORT && ad_type != AD_LONG)
        return -ENOTSUP;
    return parse_ads(vol, fe + off, len, ad_type, fe_pref, out, 0);
}

int udf_vol_read_fe_data(udf_vol_t *vol, const uint8_t *fe, uint16_t fe_pref, uint8_t **data,
                         uint64_t *size)
{
    bool efe = get16(fe, TAG_IDENT) == TID_EFE;
    uint64_t info = get64(fe, efe ? EFE_INFO_LEN : FE_INFO_LEN);
    size_t off;
    uint32_t len;
    int ad_type;
    int err = fe_ad_area(fe, vol->bs, &off, &len, &ad_type);
    if (err)
        return err;
    if (info > 64u * 1024 * 1024)
        return -EFBIG;                          /* only meant for small system files */

    uint8_t *buf = calloc(1, info ? info : 1);
    if (!buf)
        return -ENOMEM;
    if (ad_type == AD_IN_ICB) {
        memcpy(buf, fe + off, info < len ? info : len);
    } else {
        udf_extlist_t ext = { 0 };
        uint8_t *blk = malloc(vol->bs);
        err = blk ? udf_vol_fe_extents(vol, fe, fe_pref, &ext) : -ENOMEM;
        uint64_t pos = 0;
        for (uint32_t i = 0; !err && i < ext.n && pos < info; i++) {
            udf_extent_t *e = &ext.v[i];
            for (uint32_t b = 0; b * (uint64_t)vol->bs < e->len && pos < info; b++) {
                uint64_t n = info - pos < vol->bs ? info - pos : vol->bs;
                if (e->type == EXT_RECORDED) {
                    if ((err = udf_vol_read(vol, e->loc.pref, e->loc.lbn + b, 1, blk)) < 0)
                        break;
                    memcpy(buf + pos, blk, n);
                }
                pos += n;
            }
        }
        udf_extlist_free(&ext);
        free(blk);
    }
    if (err) {
        free(buf);
        return err;
    }
    *data = buf;
    *size = info;
    return 0;
}

/* Read and verify the (E)FE at (pref, lbn). */
static int read_fe(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint8_t *buf)
{
    int err = udf_vol_read(vol, pref, lbn, 1, buf);
    if (err)
        return err;
    if (!udf_tag_ok(buf, vol->bs, TID_FE, lbn) && !udf_tag_ok(buf, vol->bs, TID_EFE, lbn))
        return -EIO;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* mount                                                                     */
/* ------------------------------------------------------------------------- */

static int find_anchor(udf_vol_t *vol, uint8_t *buf)
{
    uint64_t n = vol->dev.total_blocks;
    uint64_t cand[] = { UDF_ANCHOR_BLOCK, n - 256, n - 1, 512 };
    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        if (cand[i] >= n || cand[i] < UDF_ANCHOR_BLOCK)
            continue;
        if (udf_bc_read(vol->bc, cand[i], 1, buf) == 0 &&
            udf_tag_ok(buf, vol->bs, TID_AVDP, (uint32_t)cand[i])) {
            vol->anchor = cand[i];
            vol->mvds_len = get32(buf, AVDP_MAIN_VDS) / vol->bs;
            vol->mvds_loc = get32(buf, AVDP_MAIN_VDS + 4);
            vol->rvds_len = get32(buf, AVDP_RESERVE_VDS) / vol->bs;
            vol->rvds_loc = get32(buf, AVDP_RESERVE_VDS + 4);
            return 0;
        }
    }
    return -EINVAL;
}

static uint8_t *dup_block(const uint8_t *b, uint32_t bs)
{
    uint8_t *c = malloc(bs);
    if (c)
        memcpy(c, b, bs);
    return c;
}

/* Read one Volume Descriptor Sequence, keeping the highest-numbered copy of each descriptor. */
static int read_vds(udf_vol_t *vol, uint32_t loc, uint32_t len, uint8_t *buf)
{
    uint32_t seq_pvd = 0, seq_lvd = 0, seq_iuvd = 0, seq_pd[UDF_MAX_PARTS] = { 0 };
    bool have_lvd = false;

    for (uint32_t i = 0; i < len && i < MAX_VDS_BLOCKS; i++) {
        uint32_t blk = loc + i;
        if (udf_bc_read(vol->bc, blk, 1, buf) < 0 || !udf_tag_ok(buf, vol->bs, -1, blk))
            break;
        uint16_t id = get16(buf, TAG_IDENT);
        uint32_t seq = get32(buf, 16);
        if (id == TID_TD)
            break;
        switch (id) {
        case TID_PVD:
            if (!vol->pvd || seq >= seq_pvd) {
                free(vol->pvd);
                vol->pvd = dup_block(buf, vol->bs);
                vol->pvd_lba = blk;
                seq_pvd = seq;
            }
            break;
        case TID_IUVD:
            if (!vol->iuvd || seq >= seq_iuvd) { free(vol->iuvd); vol->iuvd = dup_block(buf, vol->bs); seq_iuvd = seq; }
            break;
        case TID_LVD:
            if (!have_lvd || seq >= seq_lvd) {
                free(vol->lvd);
                vol->lvd = dup_block(buf, vol->bs);
                vol->lvd_loc = blk;
                seq_lvd = seq;
                have_lvd = true;
            }
            break;
        case TID_PD: {
            uint16_t num = get16(buf, PD_NUMBER);
            int k;
            for (k = 0; k < vol->nparts && vol->parts[k].number != num; k++) {
            }
            if (k == vol->nparts) {
                if (vol->nparts == UDF_MAX_PARTS)
                    break;
                vol->nparts++;
            } else if (seq < seq_pd[k]) {
                break;
            }
            udf_part_t *p = &vol->parts[k];
            p->number = num;
            p->access = get32(buf, PD_ACCESS);
            p->start = get32(buf, PD_START);
            p->length = get32(buf, PD_LENGTH);
            p->ust_bytes = get32(buf, PD_UNALLOC_TABLE) & EXT_LEN_MASK;
            p->ubm_bytes = get32(buf, PD_UNALLOC_BITMAP) & EXT_LEN_MASK;
            p->ubm_lbn = get32(buf, PD_UNALLOC_BITMAP + 4);
            vol->part_loc[k] = blk;
            seq_pd[k] = seq;
            break;
        }
        default:
            break;                              /* USD, VDP: not needed */
        }
    }
    return (vol->lvd && vol->pvd && vol->nparts > 0) ? 0 : -EIO;
}

static int parse_lvd(udf_vol_t *vol)
{
    const uint8_t *l = vol->lvd;
    vol->serial = get16(l, TAG_SERIAL);
    if (get32(l, LVD_BLOCK_SIZE) != vol->bs) {
        vlog("logical block size %u does not match %u", get32(l, LVD_BLOCK_SIZE), vol->bs);
        return -EINVAL;
    }
    if (!udf_regid_is(l + LVD_DOMAIN_ID, ID_OSTA_COMPLIANT))
        vlog("warning: domain identifier is not \"%s\"", ID_OSTA_COMPLIANT);
    vol->domain_rev = get16(l, LVD_DOMAIN_ID + 24);
    udf_dstring_decode(l + 84, 128, vol->volume_id, sizeof(vol->volume_id));

    uint32_t n = get32(l, LVD_NUM_PMAPS);
    uint32_t tlen = get32(l, LVD_MAP_TABLE_LEN);
    if (n > UDF_MAX_PMAPS || LVD_PMAPS + (uint64_t)tlen > vol->bs) {
        vlog("unsupported partition map table (%u maps, %u bytes)", n, tlen);
        return -ENOTSUP;
    }
    vol->phys_pref = vol->meta_pref = vol->virt_pref = -1;
    size_t o = LVD_PMAPS;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *m = l + o;
        uint8_t len = m[PMAP_LEN];
        if (len < 6 || o + len > LVD_PMAPS + tlen)
            return -EIO;
        udf_pmap_t *pm = &vol->pmaps[i];
        memset(pm, 0, sizeof(*pm));
        if (m[PMAP_TYPE] == 1) {
            pm->kind = PM_PHYSICAL;
            pm->partnum = get16(m, PM1_PARTNUM);
            if (vol->phys_pref < 0)
                vol->phys_pref = (int)i;
        } else if (m[PMAP_TYPE] == 2 && len >= 64) {
            pm->partnum = get16(m, PM2_PARTNUM);
            if (udf_regid_is(m + PM2_TYPE_ID, ID_UDF_METADATA)) {
                pm->kind = PM_METADATA;
                pm->meta_lbn = get32(m, PMM_META_FILE);
                pm->mirror_lbn = get32(m, PMM_MIRROR_FILE);
                pm->bitmap_lbn = get32(m, PMM_BITMAP_FILE);
                pm->alloc_unit = get32(m, PMM_ALLOC_UNIT);
                pm->align_unit = get16(m, PMM_ALIGN_UNIT);
                pm->duplicate = pm->dup_flag = m[PMM_FLAGS] & 1;
                vol->meta_pref = (int)i;
            } else if (udf_regid_is(m + PM2_TYPE_ID, ID_UDF_VIRTUAL)) {
                pm->kind = PM_VIRTUAL;
                vol->virt_pref = (int)i;
            } else if (udf_regid_is(m + PM2_TYPE_ID, ID_UDF_SPARABLE)) {
                pm->kind = PM_SPARABLE;
                pm->packet = get16(m, PMS_PACKET_LEN);
                pm->ntables = m[PMS_NUM_TABLES] > 4 ? 4 : m[PMS_NUM_TABLES];
                pm->table_size = get32(m, PMS_TABLE_SIZE);
                for (int t = 0; t < pm->ntables; t++)
                    pm->table_loc[t] = get32(m, PMS_TABLE_LOCS + 4 * t);
                if (vol->phys_pref < 0)         /* it is the physical partition, with spare packets */
                    vol->phys_pref = (int)i;
            } else {
                vlog("unknown type 2 partition map");
                return -ENOTSUP;
            }
        } else {
            return -EIO;
        }
        pm->part = -1;
        for (int k = 0; k < vol->nparts; k++)
            if (vol->parts[k].number == pm->partnum)
                pm->part = k;
        if (pm->part < 0) {
            vlog("partition map %u refers to missing partition %u", i, pm->partnum);
            return -EIO;
        }
        o += len;
    }
    vol->npmaps = (int)n;
    if (vol->phys_pref < 0) {
        vlog("no physical partition map");
        return -ENOTSUP;
    }
    vol->file_pref = vol->meta_pref >= 0 ? vol->meta_pref
                   : vol->virt_pref >= 0 ? vol->virt_pref : vol->phys_pref;
    return 0;
}

/* Sparable partition: the first copy of the sparing table that reads and checks. */
static int load_sparing_table(udf_vol_t *vol, udf_pmap_t *pm)
{
    if (!pm->ntables || !pm->table_size || pm->table_size > (1u << 20) || !pm->packet) {
        vlog("sparable partition map without a usable sparing table");
        return -EIO;
    }
    uint32_t nb = (pm->table_size + vol->bs - 1) / vol->bs;
    uint8_t *t = malloc((size_t)nb * vol->bs);
    if (!t)
        return -ENOMEM;
    for (int c = 0; c < pm->ntables; c++) {
        if (udf_bc_read(vol->bc, pm->table_loc[c], nb, t) < 0 ||
            !udf_tag_ok(t, (size_t)nb * vol->bs, 0, pm->table_loc[c]) ||
            !udf_regid_is(t + ST_IDENT, ID_UDF_SPARING) ||
            ST_MAP + 8u * get16(t, ST_REALLOC_LEN) > (size_t)nb * vol->bs) {
            vlog("sparing table copy %d (block %u) unusable", c + 1, pm->table_loc[c]);
            continue;
        }
        pm->stable = t;
        pm->stable_blocks = nb;
        pm->nspare = get16(t, ST_REALLOC_LEN);
        uint32_t used = 0;
        for (uint32_t i = 0; i < pm->nspare; i++)
            used += get32(t, ST_MAP + 8 * i) < ST_AVAILABLE;
        if (used)
            vlog("%u packet(s) of %u blocks relocated to spare packets (%u spare packets in all)",
                 used, pm->packet, pm->nspare);
        return 0;
    }
    free(t);
    vlog("no readable copy of the sparing table");
    return -EIO;
}

static int read_lvid(udf_vol_t *vol, uint8_t *buf)
{
    uint32_t loc = get32(vol->lvd, LVD_INTEGRITY_SEQ + 4);
    uint32_t len = get32(vol->lvd, LVD_INTEGRITY_SEQ) / vol->bs;
    vol->lvid_seq_loc = loc;
    vol->lvid_seq_len = len;

    for (int hops = 0; len > 0 && hops < MAX_LVID_CHAIN; hops++) {
        uint32_t next_loc = 0, next_len = 0;
        for (uint32_t i = 0; i < len; i++) {
            if (udf_bc_read(vol->bc, loc + i, 1, buf) < 0 || !udf_tag_ok(buf, vol->bs, TID_LVID, loc + i))
                break;
            free(vol->lvid);
            vol->lvid = dup_block(buf, vol->bs);
            vol->lvid_loc = loc + i;
            next_len = get32(buf, LVID_NEXT) / vol->bs;
            next_loc = get32(buf, LVID_NEXT + 4);
        }
        loc = next_loc;
        len = next_len;
    }
    if (!vol->lvid) {
        vlog("no Logical Volume Integrity Descriptor");
        return -EIO;
    }
    const uint8_t *d = vol->lvid;
    uint32_t np = get32(d, LVID_NUM_PARTS);
    uint32_t iu = get32(d, LVID_IU_LEN);
    size_t iu_off = LVID_TABLES + (size_t)8 * np;
    if (iu_off + LVIDIU_SIZE > vol->bs || iu < LVIDIU_SIZE) {
        vlog("malformed integrity descriptor");
        return -EIO;
    }
    vol->lvid_open = get32(d, LVID_TYPE) != LVID_CLOSE;
    vol->next_unique_id = get64(d, LVID_UNIQUE_ID);
    vol->num_files = get32(d, iu_off + LVIDIU_NUM_FILES);
    vol->num_dirs = get32(d, iu_off + LVIDIU_NUM_DIRS);
    vol->min_read = get16(d, iu_off + LVIDIU_MIN_READ);
    vol->min_write = get16(d, iu_off + LVIDIU_MIN_WRITE);
    vol->max_write = get16(d, iu_off + LVIDIU_MAX_WRITE);
    return 0;
}

/*
 * opt->check: the integrity descriptor is lost. One is made up in RAM, open,
 * with no counts (the check finds them), to be written over the first block
 * of the sequence.
 */
static int make_lvid(udf_vol_t *vol)
{
    uint32_t np = (uint32_t)vol->npmaps;
    size_t iu = LVID_TABLES + (size_t)8 * np;
    if (!vol->lvid_seq_len || iu + LVIDIU_SIZE > vol->bs)
        return -EIO;
    uint8_t *d = calloc(1, vol->bs);
    if (!d)
        return -ENOMEM;
    put16(d, TAG_VERSION, get16(vol->lvd, TAG_VERSION));
    put16(d, TAG_SERIAL, vol->serial);
    put16(d, TAG_CRC_LEN, (uint16_t)(iu + LVIDIU_SIZE - TAG_SIZE));
    put32(d, LVID_NUM_PARTS, np);
    put32(d, LVID_IU_LEN, LVIDIU_SIZE);
    for (uint32_t i = 0; i < np; i++) {
        bool phys = vol->pmaps[i].kind == PM_PHYSICAL || vol->pmaps[i].kind == PM_SPARABLE;
        put32(d, LVID_TABLES + 4 * i, 0xFFFFFFFF);
        put32(d, LVID_TABLES + 4 * (np + i), phys ? vol->parts[vol->pmaps[i].part].length : 0xFFFFFFFF);
    }
    static const uint8_t os[2] = { 4, 5 };
    udf_regid_set(d + iu + LVIDIU_IMPL_ID, "*udf-fuse", os, 2);
    uint16_t rev = vol->domain_rev;
    put16(d, iu + LVIDIU_MIN_READ, rev == 0x0260 ? 0x0250 : rev);
    put16(d, iu + LVIDIU_MIN_WRITE, rev);
    put16(d, iu + LVIDIU_MAX_WRITE, rev);
    free(vol->lvid);
    vol->lvid = d;
    vol->lvid_loc = vol->lvid_seq_loc;
    vol->lvid_open = true;
    vol->next_unique_id = 16;
    vol->num_files = vol->num_dirs = 0;
    vol->min_read = get16(d, iu + LVIDIU_MIN_READ);
    vol->min_write = vol->max_write = rev;
    vol->broken |= UDF_BROKEN_LVID;
    return 0;
}

static int load_metadata_partition(udf_vol_t *vol, uint8_t *buf)
{
    udf_pmap_t *pm = &vol->pmaps[vol->meta_pref];
    uint16_t pp = (uint16_t)vol->phys_pref;
    int err_main, err_mirror = -ENOENT;

    if ((err_main = read_fe(vol, pp, pm->meta_lbn, buf)) == 0) {
        if (buf[ICB_FILE_TYPE] != FT_METADATA)
            vlog("warning: metadata file has file type %u (expected %u)", buf[ICB_FILE_TYPE], FT_METADATA);
        bool efe = get16(buf, TAG_IDENT) == TID_EFE;
        pm->meta_size = get64(buf, efe ? EFE_INFO_LEN : FE_INFO_LEN);
        err_main = udf_vol_fe_extents(vol, buf, pp, &pm->meta);
        if (!err_main && (pm->meta_fe = dup_block(buf, vol->bs)) == NULL)
            return -ENOMEM;
    }
    if (pm->mirror_lbn != 0xFFFFFFFF && (err_mirror = read_fe(vol, pp, pm->mirror_lbn, buf)) == 0) {
        if (buf[ICB_FILE_TYPE] != FT_METADATA_MIRROR)
            vlog("warning: metadata mirror has file type %u (expected %u)", buf[ICB_FILE_TYPE], FT_METADATA_MIRROR);
        if (!pm->meta_size) {
            bool efe = get16(buf, TAG_IDENT) == TID_EFE;
            pm->meta_size = get64(buf, efe ? EFE_INFO_LEN : FE_INFO_LEN);
        }
        err_mirror = udf_vol_fe_extents(vol, buf, pp, &pm->mirror);
        if (!err_mirror && (pm->mirror_fe = dup_block(buf, vol->bs)) == NULL)
            return -ENOMEM;
    }
    if (err_main && err_mirror) {
        vlog("cannot read the metadata file or its mirror");
        return -EIO;
    }
    if (err_main) {                             /* use the mirror as the main copy */
        vlog("warning: metadata file unreadable, using the mirror");
        pm->meta = pm->mirror;
        memset(&pm->mirror, 0, sizeof(pm->mirror));
        pm->duplicate = false;
        pm->meta_fe = pm->mirror_fe;
        pm->mirror_fe = NULL;
        vol->broken |= UDF_BROKEN_META;
    } else if (err_mirror && pm->mirror_lbn != 0xFFFFFFFF) {
        vol->broken |= UDF_BROKEN_MIRROR;
    }
    return 0;
}

/*
 * The Virtual Allocation Table (UDF 2.2.11): a file of type 248 whose file
 * entry is the last block written on the medium. Its contents: a header,
 * then one 32-bit entry per virtual block, the block of the physical
 * partition holding it (0xFFFFFFFF = unused). UDF 1.50 VATs (no header,
 * trailing identifier) are not supported.
 */
#define UDF_VAT_SCAN 262144u    /* blocks looked at back from the last one written (512 MB) */

static int load_vat(udf_vol_t *vol, uint8_t *buf)
{
    udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
    const udf_part_t *pp = &vol->parts[pm->part];
    uint16_t phys = (uint16_t)vol->phys_pref;
    uint64_t last = vol->dev.last_recorded ? vol->dev.last_recorded - 1
                  : vol->dev.write_once ? atomic_load(&vol->dev.seq_end) - 1 : vol->dev.total_blocks - 1;

    /* the last written block; some writers leave a few blocks of padding after it.
     * Not there: a session that was not finished (a writer stopped, power lost)
     * left blocks after the last VAT; that one, further back, is the volume as it
     * was (what came after it is lost), and the next commit puts one at the end. */
    for (uint64_t b = last; b <= last && b + UDF_VAT_SCAN > last && b >= pp->start; b--) {
        uint32_t lbn = (uint32_t)(b - pp->start);
        if (b + 32 == last)
            vlog("no virtual allocation table near the last block (%llu): looking further back", (unsigned long long)last);
        if (udf_bc_read(vol->bc, b, 1, buf) < 0)
            continue;
        if (!udf_tag_ok(buf, vol->bs, TID_FE, lbn) && !udf_tag_ok(buf, vol->bs, TID_EFE, lbn))
            continue;
        if (buf[ICB_FILE_TYPE] != FT_VAT20) {
            if (buf[ICB_FILE_TYPE] == 0)
                vlog("UDF 1.50 virtual allocation tables are not supported");
            continue;
        }
        bool efe = get16(buf, TAG_IDENT) == TID_EFE;
        uint64_t size = get64(buf, efe ? EFE_INFO_LEN : FE_INFO_LEN);
        uint32_t ea = get32(buf, efe ? EFE_EA_LEN : FE_EA_LEN), al = get32(buf, efe ? EFE_AD_LEN : FE_AD_LEN);
        uint32_t fixed = efe ? EFE_SIZE : FE_SIZE;
        if (size < VAT_MAX_WRITE + 4 || size > 64u << 20 || fixed + (uint64_t)ea + al > vol->bs)
            return -EIO;
        uint8_t *v = malloc(size + vol->bs);
        if (!v)
            return -ENOMEM;
        if ((get16(buf, ICB_FLAGS) & 7) == 3) {                 /* embedded in the entry */
            if (size > al) {
                free(v);
                return -EIO;
            }
            memcpy(v, buf + fixed + ea, size);
        } else {
            udf_extlist_t ext = { 0 };
            int err = udf_vol_fe_extents(vol, buf, phys, &ext);
            for (uint64_t off = 0; !err && off < size;) {
                uint64_t blk;
                uint32_t contig;
                err = map_in_extents(vol, &ext, off, &blk, &contig);
                uint64_t want = (size - off + vol->bs - 1) / vol->bs;
                uint32_t nb = contig < want ? contig : (uint32_t)want;
                if (!err)
                    err = udf_bc_read(vol->bc, blk, nb, v + off);
                off += (uint64_t)nb * vol->bs;
            }
            udf_extlist_free(&ext);
            if (err) {
                free(v);
                return err;
            }
        }
        uint16_t hdr = get16(v, VAT_HDR_LEN);
        if (hdr < VAT_MAX_WRITE + 4 || hdr > size) {
            free(v);
            return -EIO;
        }
        if (!(pm->vat_fe = dup_block(buf, vol->bs)) || !(pm->vat_hdr = malloc(hdr))) {
            free(v);
            return -ENOMEM;
        }
        memcpy(pm->vat_hdr, v, hdr);
        pm->vat_hdr_len = hdr;
        pm->vat_n = (uint32_t)((size - hdr) / 4);
        pm->vat = malloc((pm->vat_n ? pm->vat_n : 1) * sizeof(uint32_t));
        if (!pm->vat) {
            free(v);
            return -ENOMEM;
        }
        for (uint32_t i = 0; i < pm->vat_n; i++)
            pm->vat[i] = get32(v, hdr + 4u * i);
        vol->num_files = get32(v, VAT_NUM_FILES);
        vol->num_dirs = get32(v, VAT_NUM_DIRS);
        pm->vat_block = b;
        if (b + 32 <= last)
            vlog("warning: the last virtual allocation table is at block %llu, %llu blocks before the last one written: "
                 "a session was not finished, what it wrote is lost", (unsigned long long)b, (unsigned long long)(last - b));
        /* on write-once media the integrity descriptor stays open; a valid
         * VAT is what makes the volume consistent (UDF 2.2.11) */
        vol->lvid_open = false;
        free(v);
        return 0;
    }
    vlog("no virtual allocation table near the last block (%llu)", (unsigned long long)last);
    return -EIO;
}

static int read_fsd(udf_vol_t *vol, uint8_t *buf)
{
    vol->fsd_loc.lbn = get32(vol->lvd, LVD_CONTENTS_USE + 4);
    vol->fsd_loc.pref = get16(vol->lvd, LVD_CONTENTS_USE + 8);
    int err = udf_vol_read(vol, vol->fsd_loc.pref, vol->fsd_loc.lbn, 1, buf);
    if (err || !udf_tag_ok(buf, vol->bs, TID_FSD, vol->fsd_loc.lbn)) {
        vlog("cannot read the File Set Descriptor (%d)", err);
        return err ? err : -EIO;
    }
    vol->fsd = dup_block(buf, vol->bs);
    udf_lbaddr_get(buf + FSD_ROOT_ICB + 4, &vol->root);
    if (get32(buf, FSD_STREAM_DIR_ICB) & EXT_LEN_MASK)
        udf_lbaddr_get(buf + FSD_STREAM_DIR_ICB + 4, &vol->stream_root);
    else
        vol->stream_root = (udf_lbaddr_t){ 0, 0xFFFF };
    return 0;
}

/* Parse a Space Bitmap Descriptor held in `sbd` into `bm`. */
static int bitmap_from_sbd(udf_vol_t *vol, udf_bitmap_t *bm, uint8_t *sbd, uint32_t bytes)
{
    if (bytes < SBD_BITMAP || get16(sbd, TAG_IDENT) != TID_SBD) {
        free(sbd);
        return -EIO;
    }
    uint32_t nbits = get32(sbd, SBD_NUM_BITS), nbytes = get32(sbd, SBD_NUM_BYTES);
    if (nbytes < (nbits + 7) / 8 || SBD_BITMAP + (uint64_t)nbytes > bytes) {
        free(sbd);
        return -EIO;
    }
    bm->sbd = sbd;
    bm->sbd_bytes = SBD_BITMAP + nbytes;
    bm->bits = sbd + SBD_BITMAP;
    bm->nbits = nbits;
    bm->nfree = 0;
    for (uint32_t i = 0; i < nbits; i++)
        bm->nfree += (bm->bits[i >> 3] >> (i & 7)) & 1;
    (void)vol;
    return 0;
}

/* opt->check: a bitmap that cannot be read: an empty descriptor, every block
 * "free", for the check to fill in from what the files use. */
static int make_bitmap(udf_vol_t *vol, udf_bitmap_t *bm, uint32_t nbits, uint32_t lbn, uint16_t pref)
{
    uint32_t nbytes = (nbits + 7) / 8, nblk = (SBD_BITMAP + nbytes + vol->bs - 1) / vol->bs;
    uint8_t *sbd = calloc(nblk, vol->bs);
    if (!sbd)
        return -ENOMEM;
    put16(sbd, TAG_IDENT, TID_SBD);
    put16(sbd, TAG_VERSION, get16(vol->lvd, TAG_VERSION));
    put16(sbd, TAG_SERIAL, vol->serial);
    put16(sbd, TAG_CRC_LEN, 8);
    put32(sbd, TAG_LOCATION, lbn);
    put32(sbd, SBD_NUM_BITS, nbits);
    put32(sbd, SBD_NUM_BYTES, nbytes);
    for (uint32_t i = 0; i < nbits; i++)
        sbd[SBD_BITMAP + i / 8] |= (uint8_t)(1u << (i & 7));
    free(bm->sbd);
    bm->sbd = NULL;
    int err = bitmap_from_sbd(vol, bm, sbd, nblk * vol->bs);
    bm->pref = pref;
    return err;
}

static int load_phys_bitmap(udf_vol_t *vol, const udf_part_t *pp)
{
    uint16_t pref = (uint16_t)vol->phys_pref;
    uint32_t nblk = (pp->ubm_bytes + vol->bs - 1) / vol->bs;
    uint8_t *sbd = malloc((size_t)nblk * vol->bs);
    if (!sbd)
        return -ENOMEM;
    int err = udf_vol_read(vol, pref, pp->ubm_lbn, nblk, sbd);
    if (err || !udf_tag_ok(sbd, vol->bs, TID_SBD, pp->ubm_lbn)) {
        free(sbd);
        vlog("cannot read the space bitmap of partition %u", pp->number);
        return err ? err : -EIO;
    }
    return bitmap_from_sbd(vol, &vol->phys_bm, sbd, nblk * vol->bs);
}

static int load_meta_bitmap(udf_vol_t *vol, udf_pmap_t *pm, uint8_t *buf)
{
    int err;
    uint16_t ppref = (uint16_t)vol->phys_pref;
    if ((err = read_fe(vol, ppref, pm->bitmap_lbn, buf)) < 0) {
        vlog("cannot read the metadata bitmap file");
        return err;
    }
    if (buf[ICB_FILE_TYPE] != FT_METADATA_BITMAP)
        vlog("warning: metadata bitmap has file type %u", buf[ICB_FILE_TYPE]);
    uint8_t *data;
    uint64_t size;
    if ((err = udf_vol_read_fe_data(vol, buf, ppref, &data, &size)) < 0)
        return err;
    /* keep the descriptor in whole blocks: it is written back block by block */
    uint64_t padded = (size + vol->bs - 1) / vol->bs * vol->bs;
    uint8_t *p = realloc(data, padded ? padded : vol->bs);
    if (!p) {
        free(data);
        return -ENOMEM;
    }
    memset(p + size, 0, padded - size);
    data = p;
    if ((err = bitmap_from_sbd(vol, &vol->meta_bm, data, (uint32_t)size)) < 0) {
        vlog("malformed metadata bitmap");
        return err;
    }
    vol->meta_bm.pref = ppref;
    size_t off;
    uint32_t alen;
    int adt;
    if (fe_ad_area(buf, vol->bs, &off, &alen, &adt) < 0)
        return -EIO;
    /* keep the entry: it is rewritten when the bitmap grows or (if the
     * bitmap is embedded in it, as Windows does) at every change */
    if (!(vol->meta_bm.fe = malloc(vol->bs)))
        return -ENOMEM;
    memcpy(vol->meta_bm.fe, buf, vol->bs);
    vol->meta_bm.fe_lbn = pm->bitmap_lbn;
    vol->meta_bm.fe_off = (uint32_t)off;
    if (adt == AD_IN_ICB) {
        vol->meta_bm.embedded = true;
        if (alen < vol->meta_bm.sbd_bytes) {
            vlog("malformed metadata bitmap (embedded data shorter than the descriptor)");
            return -EIO;
        }
    } else {
        udf_vol_fe_extents(vol, buf, ppref, &vol->meta_bm.where);
    }
    return 0;
}

static int load_bitmaps(udf_vol_t *vol, uint8_t *buf, bool check)
{
    int err;
    udf_part_t *pp = &vol->parts[vol->pmaps[vol->phys_pref].part];

    if (pp->ust_bytes)
        vlog("warning: unallocated space tables are not supported; volume is read-only");
    if (pp->ubm_bytes) {
        err = load_phys_bitmap(vol, pp);
        if (check && (err || vol->phys_bm.nbits != pp->length)) {
            if (SBD_BITMAP + (uint64_t)(pp->length + 7) / 8 > ((uint64_t)pp->ubm_bytes + vol->bs - 1) / vol->bs * vol->bs)
                return -EIO;                    /* no room for a whole one there */
            err = make_bitmap(vol, &vol->phys_bm, pp->length, pp->ubm_lbn, (uint16_t)vol->phys_pref);
            vol->broken |= UDF_BROKEN_BITMAP;
        }
        if (err)
            return err;
        vol->phys_bm.pref = (uint16_t)vol->phys_pref;
        udf_extlist_push(&vol->phys_bm.where,
                         (udf_extent_t){ pp->ubm_bytes, EXT_RECORDED, { pp->ubm_lbn, (uint16_t)vol->phys_pref } });
    }

    if (vol->meta_pref >= 0) {
        udf_pmap_t *pm = &vol->pmaps[vol->meta_pref];
        if (pm->bitmap_lbn != 0xFFFFFFFF && (err = load_meta_bitmap(vol, pm, buf)) < 0) {
            if (!check)
                return err;
            udf_bitmap_t *bm = &vol->meta_bm;
            udf_extlist_free(&bm->where);
            free(bm->fe);
            bm->fe = NULL;
            bm->embedded = false;
            if ((err = make_bitmap(vol, bm, (uint32_t)(pm->meta_size / vol->bs), 0, (uint16_t)vol->phys_pref)))
                return err;
            bm->fe_lbn = pm->bitmap_lbn;
            vol->broken |= UDF_BROKEN_MBITMAP;
        }
    }
    return 0;
}

int udf_vol_open(const char *path, const udf_vol_options_t *opt, udf_vol_t **out)
{
    udf_vol_options_t defaults = { 0 };
    if (!opt)
        opt = &defaults;

    udf_vol_t *vol = calloc(1, sizeof(*vol));
    if (!vol)
        return -ENOMEM;
    vol->rw = !opt->read_only;
    vol->close_disc = opt->close_disc;
    pthread_mutex_init(&vol->fs_lock, NULL);
    pthread_mutex_init(&vol->fail_mu, NULL);

    /* The cache calls back into the volume to snapshot metadata at each
     * commit and to release freed blocks once a commit is on the medium. */
    udf_bc_config_t cfg;
    if (opt->cache)
        cfg = *opt->cache;
    else
        udf_bc_default_config(&cfg);
    cfg.snapshot = udf_vol_snapshot_cb;
    cfg.snapshot_arg = vol;
    cfg.on_committed = udf_vol_committed_cb;
    cfg.on_committed_arg = vol;
    cfg.on_idle = udf_vol_idle_cb;
    cfg.on_idle_arg = vol;
    if (!cfg.on_error) {
        cfg.on_error = udf_vol_write_failed_cb;
        cfg.on_error_arg = vol;
    }

    /* The UDF block size is not stored anywhere before the LVD: probe the
     * anchor with each legal size (512 on USB sticks and disks, 2048 on
     * optical media). */
    static const uint32_t sizes[] = { 2048, 512, 4096, 1024 };
    int err = -EINVAL;
    uint8_t *buf = NULL;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        if ((err = udf_dev_open(&vol->dev, path, opt->read_only, sizes[i])) < 0) {
            vlog("cannot open %s: %s", path, strerror(-err));
            free(vol);
            return err;
        }
        vol->bs = vol->dev.block_size;
        if ((err = udf_bc_create(&vol->dev, &cfg, &vol->bc)) < 0) {
            udf_dev_close(&vol->dev);
            free(vol);
            return err;
        }
        free(buf);
        if (!(buf = malloc(vol->bs))) {
            err = -ENOMEM;
            break;
        }
        if ((err = find_anchor(vol, buf)) == 0)
            break;
        udf_bc_destroy(vol->bc);
        vol->bc = NULL;
        udf_dev_close(&vol->dev);
    }
    if (err) {
        vlog("no Anchor Volume Descriptor Pointer found (not a UDF volume?)");
        free(buf);
        if (vol->bc) {
            udf_bc_destroy(vol->bc);
            udf_dev_close(&vol->dev);
        }
        free(vol);
        return err;
    }
    if (!err && (err = read_vds(vol, vol->mvds_loc, vol->mvds_len, buf)) < 0) {
        vlog("main volume descriptor sequence unusable, trying the reserve copy");
        err = read_vds(vol, vol->rvds_loc, vol->rvds_len, buf);
        vol->broken |= UDF_BROKEN_MVDS;
    }
    /* the fingerprint by which this disc is known again if it goes away */
    if (!err && vol->pvd)
        udf_dev_set_identity(&vol->dev, vol->pvd_lba, vol->pvd);
    if (!err) err = parse_lvd(vol);
    for (int i = 0; !err && i < vol->npmaps; i++)
        if (vol->pmaps[i].kind == PM_SPARABLE)
            err = load_sparing_table(vol, &vol->pmaps[i]);
    if (!err && (err = read_lvid(vol, buf)) && opt->check)
        err = make_lvid(vol);
    if (!err && vol->meta_pref >= 0) err = load_metadata_partition(vol, buf);
    if (!err && vol->virt_pref >= 0) {
        err = load_vat(vol, buf);
        if (!err && vol->rw) {
            /* append from the block after the VAT, at a write-unit boundary */
            udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
            const udf_part_t *p = &vol->parts[pm->part];
            uint64_t written = pm->vat_block + 1;
            /* a disc's next writable address may lie past the VAT (padding, linking) */
            if (vol->dev.write_once && atomic_load(&vol->dev.seq_end) > written)
                written = atomic_load(&vol->dev.seq_end);
            udf_dev_set_write_once(&vol->dev, written, (uint64_t)p->start + p->length);
            vol->append = true;
            vol->nwa = vol->frozen_end = (uint32_t)(udf_dev_unit_up(&vol->dev, written) - p->start);
            vol->prev_vat = (uint32_t)(pm->vat_block - p->start);
            /* A new, empty session on a multi-session disc: other systems
             * look for the volume recognition sequence and an anchor at its
             * start (+16, +256); the first commit records them there. */
            uint64_t ss = vol->dev.session_start;
            if (vol->dev.have_mmc && ss > 0 && atomic_load(&vol->dev.seq_end) == ss &&
                ss + UDF_ANCHOR_BLOCK + 1 < (uint64_t)p->start + p->length) {
                uint64_t e = udf_dev_unit_up(&vol->dev, ss + UDF_ANCHOR_BLOCK + 1);
                vol->session_head = ss;
                vol->nwa = vol->frozen_end = (uint32_t)(e - p->start);
            }
            udf_bc_set_append(vol->bc, true);
        }
    }
    vol->sysdir_loc = vol->nas_loc = (udf_lbaddr_t){ 0, 0xFFFF };
    if (!err) err = read_fsd(vol, buf);
    if (!err) err = load_bitmaps(vol, buf, opt->check);
    free(buf);
    if (!err) err = udf_vol_load_zones(vol);

    if (!err && vol->rw) {
        udf_part_t *pp = &vol->parts[vol->pmaps[vol->phys_pref].part];
        if (!vol->append && (pp->ust_bytes || !vol->phys_bm.bits || pp->access == ACCESS_RO)) {
            vlog("volume mounted read-only (no space bitmap or read-only partition)");
            vol->rw = false;
        } else if (vol->meta_pref >= 0 && !vol->meta_bm.bits) {
            vlog("volume mounted read-only (metadata partition without a bitmap)");
            vol->rw = false;
        } else if (vol->lvid_open && !opt->force) {
            vlog("volume was not closed cleanly: mounted read-only;"
                 " repair it with fsck.udf26");
            vol->rw = false;
        }
    }
    if (!err && vol->rw)
        err = udf_vol_space_init(vol);
    if (!err && vol->rw && vol->lvid_open)
        vol->lvid_marked_open = true;       /* forced mount of an open volume: keep it open */
    if (err) {
        udf_vol_close(vol);
        return err;
    }
    *out = vol;
    return 0;
}

static void bitmap_free(udf_bitmap_t *bm)
{
    free(bm->sbd);
    udf_extlist_free(&bm->where);
    free(bm->fe);
    bm->fe = NULL;
    memset(bm, 0, sizeof(*bm));
}

int udf_vol_finish(udf_vol_t *vol)
{
    if (!vol || vol->finished)
        return 0;
    vol->finished = true;
    if (vol->bc && vol->rw && vol->lvid && vol->phys_bm.avail) {
        /* Record the volume as closed; the final commit writes it last. If
         * nothing was committed yet, the medium still says closed from before:
         * a first commit marks it open (a cut must not go unnoticed). */
        pthread_mutex_lock(&vol->fs_lock);
        bool unrecorded = vol->changed && vol->change_gen != vol->closed_gen;
        bool first = unrecorded && !vol->lvid_marked_open && !vol->append;
        pthread_mutex_unlock(&vol->fs_lock);
        if (first)
            udf_bc_sync(vol->bc);               /* (if it fails, the final commit tries again) */
        pthread_mutex_lock(&vol->fs_lock);
        vol->closing = true;
        unrecorded = vol->changed && vol->change_gen != vol->closed_gen;
        if (unrecorded || vol->lvid_marked_open)
            udf_vol_write_lvid(vol, true);
        pthread_mutex_unlock(&vol->fs_lock);
    }
    int err = vol->bc ? udf_bc_finish(vol->bc) : 0;
    if (!err && vol->close_disc && vol->rw && (vol->dev.seq_grow || (vol->dev.write_once && vol->dev.have_mmc))) {
        fprintf(stderr, "udf: closing the session so that other systems read the disc...\n");
        int e = udf_dev_close_disc(&vol->dev);
        if (e)
            fprintf(stderr, "udf: cannot close the session: %s (drive sense %02X/%02X/%02X)\n", strerror(-e),
                    vol->dev.last_sense[0], vol->dev.last_sense[1], vol->dev.last_sense[2]);
        else
            fprintf(stderr, "udf: session closed\n");
        err = e;
    }
    /* UDF_NO_STATS: not for a caller that shows our stderr to someone else (udf26d) */
    if ((vol->dev.kind != UDF_DEV_IMAGE || getenv("UDF_STATS")) && !getenv("UDF_NO_STATS")) {
        char st[400];
        udf_dev_stats(&vol->dev, st, sizeof(st));
        fprintf(stderr, "udf: I/O %s\n", st);
    }
    if (vol->rw)
        udf_dev_media_speed_done(&vol->dev);
    return err;
}

int udf_vol_close(udf_vol_t *vol)
{
    if (!vol)
        return 0;
    int err = udf_vol_finish(vol);
    if (vol->bc)
        udf_bc_destroy(vol->bc);
    udf_dev_close(&vol->dev);
    udf_vol_space_fini(vol);
    pthread_mutex_destroy(&vol->fs_lock);
    pthread_mutex_destroy(&vol->fail_mu);
    for (int i = 0; i < UDF_MAX_PMAPS; i++) {
        udf_extlist_free(&vol->pmaps[i].meta);
        udf_extlist_free(&vol->pmaps[i].mirror);
        free(vol->pmaps[i].meta_fe);
        free(vol->pmaps[i].mirror_fe);
        free(vol->pmaps[i].vat);
        free(vol->pmaps[i].vat_fe);
        free(vol->pmaps[i].vat_hdr);
        free(vol->pmaps[i].stable);
        for (int k = 0; k < vol->pmaps[i].nstable_old; k++)
            free(vol->pmaps[i].stable_old[k]);
    }
    bitmap_free(&vol->phys_bm);
    bitmap_free(&vol->meta_bm);
    free(vol->pvd);
    free(vol->lvd);
    free(vol->iuvd);
    free(vol->lvid);
    free(vol->fsd);
    free(vol->sysdir_data);
    free(vol->fails);
    free(vol);
    return err;
}

uint64_t udf_vol_reserve(const udf_vol_t *vol)
{
    if (!vol->rw || vol->append || vol->virt_pref >= 0 || vol->dev.seq_grow || vol->dev.write_once ||
        !vol->phys_bm.bits)
        return 0;
    /* 16 skip units (96 MB on DVD), at most 2% of the partition */
    uint64_t r = 16ull * udf_dev_skip_unit(&vol->dev), cap = vol->phys_bm.nbits / 50;
    return r < cap ? r : cap;
}

uint64_t udf_vol_data_avail(const udf_vol_t *vol)
{
    uint64_t f = udf_vol_free_blocks(vol), r = udf_vol_reserve(vol);
    return f > r ? f - r : 0;
}

uint64_t udf_vol_free_blocks(const udf_vol_t *vol)
{
    if (vol->virt_pref >= 0) {
        /* write-once: everything after the last block written is free */
        const udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
        const udf_part_t *p = &vol->parts[pm->part];
        uint64_t used = vol->append ? vol->nwa : pm->vat_block + 1 - p->start;
        uint64_t len = vol->append ? udf_vol_append_limit(vol) : p->length;
        return used < len ? len - used : 0;
    }
    return vol->phys_bm.bits ? vol->phys_bm.nfree : 0;
}
