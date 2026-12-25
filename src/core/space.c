/*
 * space.c - Space allocation, space bitmaps and integrity descriptor updates
 *
 * Two views of every space bitmap are kept:
 *   bits   what the medium should say after the next commit (written back)
 *   avail  what may be allocated now
 * Allocation clears both. Freeing sets `bits` at once (the same commit that
 * stops referencing the blocks also marks them free on the medium) but
 * `avail` only after that commit is on the medium (on_committed callback),
 * so new data can never overwrite blocks the medium still references.
 *
 * Integrity descriptor: the first commit that carries changes records the
 * LVID as open; unmount records it closed with exact counts. A volume found
 * open at mount time was not unmounted cleanly and is mounted read-only
 * unless forced.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "udf_vol.h"

struct udf_pending_free {
    uint64_t epoch;                 /* epoch that freed the blocks */
    uint8_t  sp;
    uint32_t lbn, count;
};

static inline bool bit_get(const uint8_t *b, uint32_t i) { return (b[i >> 3] >> (i & 7)) & 1; }
static inline void bit_set(uint8_t *b, uint32_t i) { b[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static inline void bit_clr(uint8_t *b, uint32_t i) { b[i >> 3] &= (uint8_t)~(1u << (i & 7)); }

static udf_bitmap_t *space_bm(udf_vol_t *vol, udf_space_t sp)
{
    if (sp == UDF_SPACE_META && vol->meta_bm.bits)
        return &vol->meta_bm;
    return &vol->phys_bm;
}

uint16_t udf_vol_space_pref(const udf_vol_t *vol, udf_space_t sp)
{
    if (sp == UDF_SPACE_META && vol->meta_pref >= 0)
        return (uint16_t)vol->meta_pref;
    return (uint16_t)vol->phys_pref;
}

static uint32_t sbd_blocks(const udf_vol_t *vol, const udf_bitmap_t *bm)
{
    return (bm->sbd_bytes + vol->bs - 1) / vol->bs;
}

static void mark_dirty(udf_vol_t *vol, udf_bitmap_t *bm, uint32_t bit)
{
    bm->dirty_blk[(SBD_BITMAP + bit / 8) / vol->bs] = 1;
    bm->dirty = true;
}

static int bitmap_space_init(udf_vol_t *vol, udf_bitmap_t *bm)
{
    if (!bm->bits)
        return 0;
    uint32_t nbytes = (bm->nbits + 7) / 8;
    bm->avail = malloc(nbytes ? nbytes : 1);
    bm->dirty_blk = calloc(sbd_blocks(vol, bm), 1);
    if (!bm->avail || !bm->dirty_blk)
        return -ENOMEM;
    memcpy(bm->avail, bm->bits, nbytes);
    bm->head = 0;
    return 0;
}

int udf_vol_space_init(udf_vol_t *vol)
{
    int err = bitmap_space_init(vol, &vol->phys_bm);
    if (!err)
        err = bitmap_space_init(vol, &vol->meta_bm);
    return err;
}

void udf_vol_space_fini(udf_vol_t *vol)
{
    free(vol->phys_bm.avail);
    free(vol->phys_bm.dirty_blk);
    free(vol->meta_bm.avail);
    free(vol->meta_bm.dirty_blk);
    vol->phys_bm.avail = vol->meta_bm.avail = NULL;
    vol->phys_bm.dirty_blk = vol->meta_bm.dirty_blk = NULL;
    free(vol->pending);
    vol->pending = NULL;
    vol->npending = vol->cap_pending = 0;
}

/* Something changed that only the snapshot callback writes out. */
static void changed(udf_vol_t *vol)
{
    udf_vol_mark_changed(vol);
    udf_bc_note_pending(vol->bc);
}

void udf_vol_touch(udf_vol_t *vol)
{
    changed(vol);
}

/* First allocatable block at or after `from`, below `to`; `to` if none. */
static uint32_t find_free(const uint8_t *avail, uint32_t from, uint32_t to)
{
    uint32_t i = from;
    while (i < to && (i & 7)) {
        if (bit_get(avail, i))
            return i;
        i++;
    }
    while (i + 8 <= to && avail[i >> 3] == 0)
        i += 8;                             /* skip fully allocated bytes */
    for (; i < to; i++)
        if (bit_get(avail, i))
            return i;
    return to;
}

static void take(udf_vol_t *vol, udf_bitmap_t *bm, uint32_t p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        bit_clr(bm->avail, p + i);
        bit_clr(bm->bits, p + i);
        mark_dirty(vol, bm, p + i);
    }
    bm->nfree -= n;
    changed(vol);
}

int udf_vol_alloc_aligned(udf_vol_t *vol, udf_space_t sp, uint32_t count, uint32_t align,
                          uint32_t *lbn)
{
    udf_bitmap_t *bm = space_bm(vol, sp);
    if (!vol->rw)
        return -EROFS;
    if (vol->seq_blocked)
        return -ENOSPC;                 /* written in order and damaged: nothing more fits */
    if (!bm->avail || count == 0 || count > bm->nbits)
        return -EINVAL;
    if (align == 0)
        align = 1;
    uint32_t p = 0;
    while ((uint64_t)p + count <= bm->nbits) {
        p = find_free(bm->avail, p, bm->nbits);
        p = (uint32_t)(((uint64_t)p + align - 1) / align * align);
        if ((uint64_t)p + count > bm->nbits)
            break;
        uint32_t q = p;
        while (q < p + count && bit_get(bm->avail, q))
            q++;
        if (q == p + count) {
            take(vol, bm, p, count);
            *lbn = p;
            return 0;
        }
        p = q + 1;
    }
    return -ENOSPC;
}

/*
 * Near a damaged run (see zchain in udf_vol.h): the first block of space sp
 * past the window around it when lbn falls inside, else lbn; *stop (when
 * lbn is before the window) the first block of space sp inside it.
 */
static uint32_t past_damage(udf_vol_t *vol, udf_space_t sp, uint32_t lbn, uint32_t *stop)
{
    *stop = UINT32_MAX;
    if (!vol->zchain_end || sp != UDF_SPACE_DATA)
        return lbn;
    uint64_t near = (uint64_t)UDF_ZCHAIN_NEAR * udf_dev_skip_unit(&vol->dev);
    uint64_t ws = vol->zchain_start > near ? vol->zchain_start - near : 0, we = vol->zchain_end + near;
    uint64_t block;
    uint32_t contig;
    if (udf_vol_map(vol, udf_vol_space_pref(vol, sp), lbn, &block, &contig))
        return lbn;
    if (block >= ws && block < we)
        return we - block > UINT32_MAX - lbn ? UINT32_MAX : lbn + (uint32_t)(we - block);
    if (block < ws && ws - block < UINT32_MAX - lbn)
        *stop = lbn + (uint32_t)(ws - block);
    return lbn;
}

static int alloc_once(udf_vol_t *vol, udf_space_t sp, uint32_t want, uint32_t goal,
                      uint32_t *lbn, uint32_t *got)
{
    udf_bitmap_t *bm = space_bm(vol, sp);
    if (!vol->rw)
        return -EROFS;
    if (!bm->avail || want == 0)
        return -EINVAL;

    uint32_t start = goal < bm->nbits ? goal : bm->head;
    if (start >= bm->nbits)
        start = 0;
    uint32_t p = find_free(bm->avail, start, bm->nbits);
    if (p == bm->nbits)
        p = find_free(bm->avail, 0, start);
    if (p == start && !bit_get(bm->avail, p))
        p = bm->nbits;
    if (p >= bm->nbits)
        return -ENOSPC;

    /* keep away from a damaged run while there is free room elsewhere */
    uint32_t stop = UINT32_MAX;
    if (vol->zchain_end) {
        uint32_t first = p;
        for (int tries = 0; tries < 4; tries++) {
            uint32_t q = past_damage(vol, sp, p, &stop);
            if (q == p)
                break;
            p = q < bm->nbits ? find_free(bm->avail, q, bm->nbits) : bm->nbits;
            if (p >= bm->nbits)
                p = find_free(bm->avail, 0, bm->nbits);
            if (p >= bm->nbits || p == first) {
                p = first;              /* nowhere else: near the damage then */
                stop = UINT32_MAX;
                break;
            }
        }
        if (stop <= p)
            stop = UINT32_MAX;
    }

    if (sp == UDF_SPACE_META) {
        /* never across two extents of the metadata (or mirror) file */
        uint32_t c = udf_vol_contig(vol, (uint16_t)vol->meta_pref, p);
        if (c && c < want)
            want = c;
    }
    uint32_t n = 0;
    while (n < want && p + n < bm->nbits && p + n < stop && bit_get(bm->avail, p + n))
        n++;
    take(vol, bm, p, n);
    bm->head = p + n;
    *lbn = p;
    *got = n;
    return 0;
}

udf_space_t udf_vol_space_of(const udf_vol_t *vol, uint16_t pref)
{
    return ((int)pref == vol->meta_pref || (int)pref == vol->virt_pref) ? UDF_SPACE_META : UDF_SPACE_DATA;
}

bool udf_vol_immutable(const udf_vol_t *vol, uint16_t pref, uint32_t lbn)
{
    return vol->append && (int)pref == vol->phys_pref && lbn < vol->frozen_end;
}

/* blocks kept free at the end of a write-once partition for the commit's
 * file entries, directories and VAT */
static uint32_t append_reserve(const udf_vol_t *vol)
{
    const udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
    return 64 + pm->vat_n / (vol->bs / 4) + pm->vat_n / 8;
}

uint64_t udf_vol_append_limit(const udf_vol_t *vol)
{
    const udf_part_t *p = &vol->parts[vol->pmaps[vol->phys_pref].part];
    uint64_t len = p->length;
    /* a disc: what the drive says can still be recorded (the partition
     * spans the whole disc; closed sessions and link blocks take room) */
    if (vol->dev.write_end && vol->dev.write_end > p->start && vol->dev.write_end - p->start < len)
        len = vol->dev.write_end - p->start;
    /* room kept for the VAT and the directories written at the last commit */
    return len > append_reserve(vol) ? len - append_reserve(vol) : 0;
}

/*
 * Write-once volumes: file data is appended at the next block of the
 * physical partition; file entries and directories get new virtual blocks
 * (VAT entries, placed physically when written). Nothing physical is ever
 * freed; freed virtual blocks are reused.
 */
static int append_alloc(udf_vol_t *vol, udf_space_t sp, uint32_t want, uint32_t *lbn, uint32_t *got)
{
    udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
    if (sp == UDF_SPACE_DATA) {
        uint64_t limit = udf_vol_append_limit(vol);
        const udf_part_t *pp = &vol->parts[vol->pmaps[vol->phys_pref].part];
        /* step over damaged zones: the next block after them */
        while (vol->dev.nzones && vol->nwa < limit && udf_dev_in_zone(&vol->dev, (uint64_t)pp->start + vol->nwa, 1)) {
            uint64_t s = (uint64_t)pp->start + vol->nwa;
            for (unsigned z = 0; z < vol->dev.nzones; z++)
                if (vol->dev.zones[z].start <= s && s < vol->dev.zones[z].start + vol->dev.zones[z].len) {
                    vol->nwa = (uint32_t)(vol->dev.zones[z].start + vol->dev.zones[z].len - pp->start);
                    break;
                }
        }
        if (vol->nwa >= limit)
            return -ENOSPC;
        *lbn = vol->nwa;
        uint64_t stop = limit;
        for (unsigned z = 0; z < vol->dev.nzones; z++) {      /* ... and stop before the next one */
            uint64_t zs = vol->dev.zones[z].start;
            if (zs >= (uint64_t)pp->start + vol->nwa && zs - pp->start < stop) {
                stop = zs - pp->start;
                break;                              /* zones are sorted */
            }
        }
        *got = (uint32_t)(stop - vol->nwa < want ? stop - vol->nwa : want);
        vol->nwa += *got;
        udf_vol_mark_changed(vol);
        return 0;
    }
    /* virtual: a run of entries freed in this session (not those found unused
     * on the medium: a directory's unwritten spare blocks look the same),
     * else new entries at the end of the table */
    for (uint32_t i = 0, run = 0; i < pm->vat_n; i++) {
        run = pm->vat[i] == UDF_VAT_FREED ? run + 1 : 0;
        if (run == want) {
            for (uint32_t k = i + 1 - want; k <= i; k++)
                pm->vat[k] = UDF_VAT_NEW;
            *lbn = i + 1 - want;
            *got = want;
            udf_vol_mark_changed(vol);
            return 0;
        }
    }
    uint32_t *nv = realloc(pm->vat, ((size_t)pm->vat_n + want) * sizeof(uint32_t));
    if (!nv)
        return -ENOMEM;
    pm->vat = nv;
    for (uint32_t k = 0; k < want; k++)
        pm->vat[pm->vat_n + k] = UDF_VAT_NEW;
    *lbn = pm->vat_n;
    *got = want;
    pm->vat_n += want;
    udf_vol_mark_changed(vol);
    return 0;
}

int udf_vol_alloc(udf_vol_t *vol, udf_space_t sp, uint32_t want, uint32_t goal,
                  uint32_t *lbn, uint32_t *got)
{
    if (vol->seq_blocked)
        return vol->rw ? -ENOSPC : -EROFS;
    if (vol->append)
        return vol->rw ? append_alloc(vol, sp, want, lbn, got) : -EROFS;
    int err = alloc_once(vol, sp, want, goal, lbn, got);
    if (err == -ENOSPC && sp == UDF_SPACE_META && vol->meta_bm.avail &&
        udf_vol_grow_meta(vol, want) == 0)
        err = alloc_once(vol, sp, want, goal, lbn, got);
    return err;
}

/* ------------------------------------------------------------------------- */
/* metadata partition growth                                                 */
/* ------------------------------------------------------------------------- */

/* Rewrite the allocation descriptors (short_ad) and sizes of a (E)FE. */
static int fe_set_short_ads(udf_vol_t *vol, uint8_t *fe, const udf_extlist_t *l, uint64_t info,
                            uint64_t blocks)
{
    bool efe = get16(fe, TAG_IDENT) == TID_EFE;
    size_t base = efe ? EFE_SIZE : FE_SIZE;
    uint32_t ea = get32(fe, efe ? EFE_EA_LEN : FE_EA_LEN);
    size_t need = (size_t)l->n * 8;
    if (base + ea + need > vol->bs)
        return -ENOSPC;
    memset(fe + base + ea, 0, vol->bs - base - ea);
    for (uint32_t i = 0; i < l->n; i++) {
        put32(fe, base + ea + 8 * i, l->v[i].len | (uint32_t)l->v[i].type << 30);
        put32(fe, base + ea + 8 * i + 4, l->v[i].loc.lbn);
    }
    put32(fe, efe ? EFE_AD_LEN : FE_AD_LEN, (uint32_t)need);
    put64(fe, FE_INFO_LEN, info);
    if (efe) {
        put64(fe, EFE_OBJECT_SIZE, info);
        put64(fe, EFE_BLOCKS, blocks);
    } else {
        put64(fe, FE_BLOCKS, blocks);
    }
    put16(fe, ICB_FLAGS, (uint16_t)((get16(fe, ICB_FLAGS) & ~7u) | AD_SHORT));
    udf_tag_make(fe, get16(fe, TAG_IDENT), get16(fe, TAG_VERSION), get32(fe, TAG_LOCATION),
                 base + ea + need - TAG_SIZE);
    return 0;
}

/* Append a block run to an extent list, merging with the last extent. */
static int ext_append(udf_vol_t *vol, udf_extlist_t *l, uint32_t lbn, uint32_t count)
{
    uint16_t pref = (uint16_t)vol->phys_pref;
    if (l->n) {
        udf_extent_t *e = &l->v[l->n - 1];
        uint64_t len = (uint64_t)e->len + (uint64_t)count * vol->bs;
        if (e->type == EXT_RECORDED && e->loc.lbn + e->len / vol->bs == lbn &&
            len <= (EXT_LEN_MASK / vol->bs) * vol->bs) {
            e->len = (uint32_t)len;
            return 0;
        }
    }
    return udf_extlist_push(l, (udf_extent_t){ count * vol->bs, EXT_RECORDED, { lbn, pref } });
}

static uint64_t ext_blocks(const udf_vol_t *vol, const udf_extlist_t *l)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < l->n; i++)
        n += (l->v[i].len + vol->bs - 1) / vol->bs;
    return n;
}

/* The metadata bitmap has sbd_bytes now: where its descriptor lives (in its
 * file entry while it fits, else in blocks of its own). */
static int place_meta_bitmap(udf_vol_t *vol, udf_bitmap_t *bm)
{
    uint32_t sbd_bytes = bm->sbd_bytes, nblk = sbd_blocks(vol, bm);
    int err;
    if (bm->embedded) {
        bool efe = get16(bm->fe, TAG_IDENT) == TID_EFE;
        if (bm->fe_off + sbd_bytes > vol->bs) {
            bm->embedded = false;           /* no longer fits in its file entry */
            bm->where.n = 0;
        } else {
            put32(bm->fe, efe ? EFE_AD_LEN : FE_AD_LEN, sbd_bytes);
            put64(bm->fe, FE_INFO_LEN, sbd_bytes);
            if (efe)
                put64(bm->fe, EFE_OBJECT_SIZE, sbd_bytes);
        }
    }
    if (!bm->embedded && ext_blocks(vol, &bm->where) < nblk) {
        uint32_t blbn, want = nblk * 2;      /* room to grow again */
        if ((err = udf_vol_alloc_aligned(vol, UDF_SPACE_DATA, want, 1, &blbn)))
            return err;
        for (uint32_t i = 0; i < bm->where.n; i++)
            udf_vol_free(vol, UDF_SPACE_DATA, bm->where.v[i].loc.lbn,
                         (bm->where.v[i].len + vol->bs - 1) / vol->bs);
        bm->where.n = 0;
        if ((err = ext_append(vol, &bm->where, blbn, want)))
            return err;
        put32(bm->sbd, TAG_LOCATION, blbn);
    }
    if (!bm->embedded) {
        /* The extent is longer than needed (room to grow); the file's length
         * must cover all of it, in whole blocks, or Windows chkdsk calls the
         * bitmap file corrupt. Readers take the bitmap size from the SBD. */
        udf_extlist_t one = bm->where;
        uint64_t nb = ext_blocks(vol, &bm->where);
        if ((err = fe_set_short_ads(vol, bm->fe, &one, nb * vol->bs, nb)))
            return err;
        bm->fe_dirty = true;
        bm->fe_off = 0;
    }
    return 0;
}

int udf_vol_grow_meta(udf_vol_t *vol, uint32_t blocks)
{
    if (vol->meta_pref < 0 || !vol->meta_bm.avail)
        return -ENOSPC;
    udf_pmap_t *pm = &vol->pmaps[vol->meta_pref];
    udf_bitmap_t *bm = &vol->meta_bm;
    if (!pm->meta_fe || (pm->duplicate && !pm->mirror_fe))
        return -ENOSPC;
    uint32_t unit = pm->alloc_unit > 1 ? pm->alloc_unit : 1;
    uint32_t align = pm->align_unit > unit ? pm->align_unit : unit;
    uint32_t cur = bm->nbits;

    /* Grow by half the current size (at least what was asked), in whole
     * allocation units, so the number of extents stays small. */
    uint64_t g = cur / 2 > blocks ? cur / 2 : blocks;
    uint64_t max_ext = (EXT_LEN_MASK / vol->bs) / align * align;
    g = (g + align - 1) / align * align;
    if (g > max_ext)
        g = max_ext;
    if ((uint64_t)cur + g > 0xFFFFFFFFull)
        return -ENOSPC;
    uint32_t lbn, mlbn = 0;
    int err;
    while ((err = udf_vol_alloc_aligned(vol, UDF_SPACE_DATA, (uint32_t)g, align, &lbn)) == -ENOSPC &&
           g > align && g / 2 >= blocks)
        g = (g / 2 + align - 1) / align * align;
    if (err)
        return err;
    if (pm->duplicate && (err = udf_vol_alloc_aligned(vol, UDF_SPACE_DATA, (uint32_t)g, align, &mlbn))) {
        udf_vol_free(vol, UDF_SPACE_DATA, lbn, (uint32_t)g);
        return err;
    }

    /* bitmap: g more bits, all free */
    uint32_t nbits = cur + (uint32_t)g;
    uint32_t sbd_bytes = SBD_BITMAP + (nbits + 7) / 8;
    uint32_t nblk = (sbd_bytes + vol->bs - 1) / vol->bs, oblk = sbd_blocks(vol, bm);
    uint8_t *sbd = realloc(bm->sbd, (size_t)nblk * vol->bs);
    uint8_t *avail = sbd ? realloc(bm->avail, (nbits + 7) / 8) : NULL;
    uint8_t *dirty = avail ? realloc(bm->dirty_blk, nblk) : NULL;
    if (sbd)
        bm->sbd = sbd;
    if (avail)
        bm->avail = avail;
    if (!dirty) {
        udf_vol_free(vol, UDF_SPACE_DATA, lbn, (uint32_t)g);
        if (mlbn)
            udf_vol_free(vol, UDF_SPACE_DATA, mlbn, (uint32_t)g);
        return -ENOMEM;
    }
    bm->dirty_blk = dirty;
    memset(bm->sbd + (size_t)oblk * vol->bs, 0, (size_t)(nblk - oblk) * vol->bs);
    bm->bits = bm->sbd + SBD_BITMAP;
    for (uint32_t i = cur; i < nbits; i++) {
        bit_set(bm->bits, i);
        bit_set(bm->avail, i);
    }
    put32(bm->sbd, SBD_NUM_BITS, nbits);
    put32(bm->sbd, SBD_NUM_BYTES, (nbits + 7) / 8);
    bm->nbits = nbits;
    bm->nfree += (uint32_t)g;
    bm->sbd_bytes = sbd_bytes;
    memset(bm->dirty_blk, 1, nblk);
    bm->dirty = true;

    if ((err = place_meta_bitmap(vol, bm)))
        return err;

    /* metadata and mirror files */
    if ((err = ext_append(vol, &pm->meta, lbn, (uint32_t)g)))
        return err;
    if ((err = ext_append(vol, &pm->mirror, pm->duplicate ? mlbn : lbn, (uint32_t)g)))
        return err;
    pm->meta_size += g * vol->bs;
    pm->fes_dirty = true;
    changed(vol);
    fprintf(stderr, "udf: metadata partition grown by %llu blocks to %u\n",
            (unsigned long long)g, nbits);
    return 0;
}

int udf_vol_set_bitmap(udf_vol_t *vol, udf_space_t sp, const uint8_t *used, uint32_t nbits)
{
    udf_bitmap_t *bm = space_bm(vol, sp);
    bool meta = bm == &vol->meta_bm;
    if (!bm->bits || !bm->avail || (!meta && nbits != bm->nbits))
        return -EINVAL;
    uint32_t nbytes = (nbits + 7) / 8, nblk = (SBD_BITMAP + nbytes + vol->bs - 1) / vol->bs;
    bool resized = nbits != bm->nbits;
    if (resized) {
        uint8_t *sbd = calloc(nblk, vol->bs), *avail = malloc(nbytes ? nbytes : 1), *dirty = malloc(nblk);
        if (!sbd || !avail || !dirty) {
            free(sbd);
            free(avail);
            free(dirty);
            return -ENOMEM;
        }
        memcpy(sbd, bm->sbd, SBD_BITMAP);
        free(bm->sbd);
        free(bm->avail);
        free(bm->dirty_blk);
        bm->sbd = sbd;
        bm->bits = sbd + SBD_BITMAP;
        bm->avail = avail;
        bm->dirty_blk = dirty;
        bm->nbits = nbits;
        bm->sbd_bytes = SBD_BITMAP + nbytes;
        bm->head = 0;
        put32(sbd, SBD_NUM_BITS, nbits);
        put32(sbd, SBD_NUM_BYTES, nbytes);
    }
    bm->nfree = 0;
    memset(bm->bits, 0, nbytes);
    for (uint32_t i = 0; i < nbits; i++)
        if (!bit_get(used, i)) {
            bit_set(bm->bits, i);
            bm->nfree++;
        }
    memcpy(bm->avail, bm->bits, nbytes);
    memset(bm->dirty_blk, 1, nblk);
    bm->dirty = true;
    changed(vol);
    if (!meta || (!resized && bm->fe))
        return 0;
    if (!bm->fe) {                              /* its file entry was lost too */
        if (!(bm->fe = malloc(vol->bs)))
            return -ENOMEM;
        udf_vol_make_efe(vol, bm->fe, bm->fe_lbn, FT_METADATA_BITMAP, AD_IN_ICB, 0, 0, bm->fe, 0);
        bm->fe_off = EFE_SIZE;
        bm->where.n = 0;
        bm->embedded = true;                    /* until it is seen not to fit */
        put32(bm->sbd, TAG_LOCATION, 0);
    }
    return place_meta_bitmap(vol, bm);
}

static int write_meta_fes(udf_vol_t *vol)
{
    if (vol->meta_pref < 0)
        return 0;
    udf_pmap_t *pm = &vol->pmaps[vol->meta_pref];
    udf_bitmap_t *bm = &vol->meta_bm;
    uint16_t pp = (uint16_t)vol->phys_pref;
    int err = 0;
    if (pm->fes_dirty) {
        uint64_t nb = pm->meta_size / vol->bs;
        err = fe_set_short_ads(vol, pm->meta_fe, &pm->meta, pm->meta_size, nb);
        if (!err)
            err = udf_vol_write(vol, pp, pm->meta_lbn, 1, pm->meta_fe, UDF_BC_META);
        if (!err && pm->mirror_fe) {
            err = fe_set_short_ads(vol, pm->mirror_fe, &pm->mirror, pm->meta_size, nb);
            if (!err)
                err = udf_vol_write(vol, pp, pm->mirror_lbn, 1, pm->mirror_fe, UDF_BC_MIRROR);
        }
        if (!err)
            pm->fes_dirty = false;
    }
    if (!err && bm->fe && bm->fe_dirty && !bm->embedded) {
        err = udf_vol_write(vol, bm->pref, bm->fe_lbn, 1, bm->fe, UDF_BC_BITMAP);
        if (!err)
            bm->fe_dirty = false;
    }
    if (err)
        fprintf(stderr, "udf: cannot write the metadata partition file entries: %s\n", strerror(-err));
    return err;
}

/* Is block lbn of space sp in a damaged zone? */
static bool lbn_damaged(udf_vol_t *vol, udf_space_t sp, uint32_t lbn)
{
    if (!vol->dev.nzones)
        return false;
    uint64_t block;
    uint32_t contig;
    if (udf_vol_map(vol, udf_vol_space_pref(vol, sp), lbn, &block, &contig))
        return false;
    return udf_dev_in_zone(&vol->dev, block, 1);
}

int udf_vol_add_damaged(udf_vol_t *vol, uint64_t start, uint64_t len)
{
    int err = udf_dev_add_zone(&vol->dev, start, len);
    if (err || vol->append)
        return err;                 /* write-once: the append allocator skips zones */
    vol->zones_dirty = true;
    /* free blocks in the zone become allocated, in both spaces */
    for (int s = 0; s < 2; s++) {
        udf_space_t sp = s ? UDF_SPACE_META : UDF_SPACE_DATA;
        udf_bitmap_t *bm = space_bm(vol, sp);
        if (!bm->bits || (s && !vol->meta_bm.bits))
            continue;
        if (sp == UDF_SPACE_DATA) {
            const udf_part_t *p = &vol->parts[vol->pmaps[vol->phys_pref].part];
            uint64_t a = start > p->start ? start - p->start : 0, e = start + len - p->start;
            if (start + len <= p->start)
                continue;
            for (uint64_t l = a; l < e && l < bm->nbits; l++)
                if (bit_get(bm->bits, (uint32_t)l))
                    take(vol, bm, (uint32_t)l, 1);
        } else {
            for (uint32_t l = 0; l < bm->nbits; l++)
                if (bit_get(bm->bits, l) && lbn_damaged(vol, sp, l))
                    take(vol, bm, l, 1);
        }
    }
    changed(vol);
    return 0;
}

int udf_vol_free(udf_vol_t *vol, udf_space_t sp, uint32_t lbn, uint32_t count)
{
    udf_bitmap_t *bm = space_bm(vol, sp);
    if (!vol->rw)
        return -EROFS;
    if (vol->append) {
        /* physical blocks of write-once media are never freed; virtual ones
         * are (the next VAT no longer lists them) */
        udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
        if (sp == UDF_SPACE_META)
            for (uint32_t i = 0; i < count && lbn + i < pm->vat_n; i++)
                pm->vat[lbn + i] = UDF_VAT_FREED;
        udf_vol_mark_changed(vol);
        return 0;
    }
    if (!bm->bits || (uint64_t)lbn + count > bm->nbits)
        return -EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        if (bit_get(bm->bits, lbn + i)) {
            fprintf(stderr, "udf: double free of block %u (space %d)\n", lbn + i, sp);
            return -EINVAL;
        }
    }
    if (vol->npending == vol->cap_pending) {
        size_t cap = vol->cap_pending ? vol->cap_pending * 2 : 64;
        struct udf_pending_free *np = realloc(vol->pending, cap * sizeof(*np));
        if (!np)
            return -ENOMEM;
        vol->pending = np;
        vol->cap_pending = cap;
    }
    uint32_t freed = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (lbn_damaged(vol, sp, lbn + i))
            continue;               /* a damaged block stays allocated for good */
        bit_set(bm->bits, lbn + i);
        mark_dirty(vol, bm, lbn + i);
        freed++;
    }
    bm->nfree += freed;
    vol->pending[vol->npending++] = (struct udf_pending_free){
        udf_bc_current_epoch(vol->bc), (uint8_t)sp, lbn, count };
    changed(vol);
    return 0;
}

void udf_vol_committed_cb(void *arg, uint64_t epoch)
{
    udf_vol_t *vol = arg;
    pthread_mutex_lock(&vol->fs_lock);
    /* written and verified: the next failure starts over at one unit (the
     * run is kept: new data still keeps away from it) */
    vol->zchain_level = vol->zchain_count = 0;
    size_t k = 0;
    for (size_t i = 0; i < vol->npending; i++) {
        struct udf_pending_free *p = &vol->pending[i];
        if (p->epoch <= epoch) {
            udf_bitmap_t *bm = space_bm(vol, (udf_space_t)p->sp);
            for (uint32_t b = 0; b < p->count; b++)
                if (bit_get(bm->bits, p->lbn + b))     /* not a damaged block kept allocated */
                    bit_set(bm->avail, p->lbn + b);
        } else {
            vol->pending[k++] = *p;
        }
    }
    vol->npending = k;
    pthread_mutex_unlock(&vol->fs_lock);
}

uint64_t udf_vol_new_unique_id(udf_vol_t *vol)
{
    uint64_t id = vol->next_unique_id;
    if ((id & 0xFFFFFFFFu) < 16)            /* 0-15 are reserved (UDF 3.2.1.1) */
        id = (id & ~(uint64_t)0xFFFFFFFFu) + 16;
    vol->next_unique_id = id + 1;
    changed(vol);
    return id;
}

/* Map block k of a bitmap descriptor to its partition-relative location. */
static int bitmap_block_loc(const udf_vol_t *vol, const udf_bitmap_t *bm, uint32_t k,
                            uint16_t *pref, uint32_t *lbn)
{
    uint64_t pos = 0;
    for (uint32_t i = 0; i < bm->where.n; i++) {
        const udf_extent_t *e = &bm->where.v[i];
        uint64_t nblk = (e->len + vol->bs - 1) / vol->bs;
        if (k < pos + nblk) {
            *pref = e->loc.pref;
            *lbn = e->loc.lbn + (uint32_t)(k - pos);
            return 0;
        }
        pos += nblk;
    }
    return -ERANGE;
}

static int write_bitmap(udf_vol_t *vol, udf_bitmap_t *bm)
{
    if (!bm->bits || !bm->dirty)
        return 0;
    /* If the tag CRC covers bitmap bytes, the first block changes too. */
    uint16_t crc_len = get16(bm->sbd, TAG_CRC_LEN);
    if (TAG_SIZE + (uint32_t)crc_len > bm->sbd_bytes)
        crc_len = (uint16_t)(bm->sbd_bytes - TAG_SIZE);
    /* The header may have changed too (the partition grew), so always
     * rebuild the tag; the first block changes when the CRC covers bits. */
    udf_tag_make(bm->sbd, TID_SBD, get16(bm->sbd, TAG_VERSION), get32(bm->sbd, TAG_LOCATION), crc_len);
    if (crc_len > SBD_BITMAP - TAG_SIZE)
        bm->dirty_blk[0] = 1;
    if (bm->embedded) {
        /* Embedded in its file entry: rewrite the whole entry. */
        memcpy(bm->fe + bm->fe_off, bm->sbd, bm->sbd_bytes);
        udf_tag_make(bm->fe, get16(bm->fe, TAG_IDENT), get16(bm->fe, TAG_VERSION),
                     get32(bm->fe, TAG_LOCATION), bm->fe_off + bm->sbd_bytes - TAG_SIZE);
        int err = udf_vol_write(vol, bm->pref, bm->fe_lbn, 1, bm->fe, UDF_BC_BITMAP);
        if (err) {
            fprintf(stderr, "udf: cannot write the metadata bitmap entry: %s\n", strerror(-err));
            return err;
        }
        memset(bm->dirty_blk, 0, sbd_blocks(vol, bm));
        bm->dirty = false;
        return 0;
    }
    uint32_t n = sbd_blocks(vol, bm);
    for (uint32_t k = 0; k < n; k++) {
        if (!bm->dirty_blk[k])
            continue;
        uint16_t pref;
        uint32_t lbn;
        int err = bitmap_block_loc(vol, bm, k, &pref, &lbn);
        if (!err)
            err = udf_vol_write(vol, pref, lbn, 1, bm->sbd + (size_t)k * vol->bs, UDF_BC_BITMAP);
        if (err) {
            fprintf(stderr, "udf: cannot write space bitmap block %u: %s\n", k, strerror(-err));
            return err;
        }
        bm->dirty_blk[k] = 0;
    }
    bm->dirty = false;
    return 0;
}

int udf_vol_write_lvid(udf_vol_t *vol, bool close)
{
    uint8_t *d = malloc(vol->bs);
    if (!d)
        return -ENOMEM;
    memcpy(d, vol->lvid, vol->bs);

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    udf_ts_encode(d + LVID_TIME, &now);
    put32(d, LVID_TYPE, close ? LVID_CLOSE : LVID_OPEN);
    put64(d, LVID_UNIQUE_ID, vol->next_unique_id);

    uint32_t np = get32(d, LVID_NUM_PARTS);
    for (uint32_t i = 0; i < np && i < (uint32_t)vol->npmaps; i++) {
        if ((vol->pmaps[i].kind == PM_PHYSICAL || vol->pmaps[i].kind == PM_SPARABLE) && vol->phys_bm.bits)
            put32(d, LVID_TABLES + 4 * i, vol->phys_bm.nfree);
        else if (vol->pmaps[i].kind == PM_METADATA && vol->meta_bm.bits) {
            put32(d, LVID_TABLES + 4 * i, vol->meta_bm.nfree);
            put32(d, LVID_TABLES + 4 * (np + i), vol->meta_bm.nbits);    /* size table */
        }
    }
    size_t iu = LVID_TABLES + (size_t)8 * np;
    put32(d, iu + LVIDIU_NUM_FILES, vol->num_files);
    put32(d, iu + LVIDIU_NUM_DIRS, vol->num_dirs);

    udf_tag_make(d, TID_LVID, get16(d, TAG_VERSION), vol->lvid_loc, get16(d, TAG_CRC_LEN));
    /* The open mark goes before the barrier that precedes the metadata: cut
     * in the middle of the first commit, the volume must say it is open. */
    int err = udf_bc_write(vol->bc, vol->lvid_loc, 1, d, close ? UDF_BC_LVID : UDF_BC_DATA);
    if (!err)
        memcpy(vol->lvid, d, vol->bs);
    free(d);
    return err;
}

/*
 * Write-once volume: record a new VAT as the last block of this commit. Its
 * file entry is the previous VAT's with new contents: embedded when it fits,
 * else in blocks just before the entry. Everything up to it becomes frozen
 * (never rewritten); the next allocation starts at a write-unit boundary.
 */
/* The start of a new session: the volume recognition sequence and the
 * anchor (pointing at the same descriptor sequences), as at the disc start. */
static int write_session_head(udf_vol_t *vol)
{
    uint64_t ss = vol->session_head;
    uint32_t bs = vol->bs, vrs_blocks = (3 * (bs > 2048 ? bs : 2048) + bs - 1) / bs;
    uint64_t vrs = UDF_VRS_START / bs;
    uint8_t *b = malloc((size_t)vrs_blocks * bs);
    if (!b)
        return -ENOMEM;
    int err = udf_bc_read(vol->bc, vrs, vrs_blocks, b);
    if (!err)
        err = udf_bc_write(vol->bc, ss + vrs, vrs_blocks, b, UDF_BC_META);
    if (!err)
        err = udf_bc_read(vol->bc, UDF_ANCHOR_BLOCK, 1, b);
    if (!err) {
        udf_tag_make(b, TID_AVDP, get16(b, TAG_VERSION), (uint32_t)(ss + UDF_ANCHOR_BLOCK), DESC_SIZE - TAG_SIZE);
        err = udf_bc_write(vol->bc, ss + UDF_ANCHOR_BLOCK, 1, b, UDF_BC_META);
    }
    free(b);
    if (!err)
        vol->session_head = 0;
    return err;
}

static int write_vat(udf_vol_t *vol)
{
    udf_pmap_t *pm = &vol->pmaps[vol->virt_pref];
    const udf_part_t *p = &vol->parts[pm->part];
    uint32_t bs = vol->bs, hl = pm->vat_hdr_len;
    uint64_t size = hl + 4ull * pm->vat_n;
    uint8_t *v = malloc(size);
    uint8_t *fe = malloc(bs);
    int err = 0;
    if (!v || !fe) {
        free(v), free(fe);
        return -ENOMEM;
    }
    memcpy(v, pm->vat_hdr, hl);
    put32(v, VAT_PREV_VAT, vol->prev_vat);
    put32(v, VAT_NUM_FILES, vol->num_files);
    put32(v, VAT_NUM_DIRS, vol->num_dirs);
    for (uint32_t i = 0; i < pm->vat_n; i++)
        put32(v, hl + 4u * i, pm->vat[i] >= UDF_VAT_FREED ? UDF_VAT_FREE : pm->vat[i]);

    memcpy(fe, pm->vat_fe, bs);
    bool efe = get16(fe, TAG_IDENT) == TID_EFE;
    uint32_t fixed = efe ? EFE_SIZE : FE_SIZE, ea = get32(fe, efe ? EFE_EA_LEN : FE_EA_LEN);
    uint32_t room = bs - fixed - ea, al;
    uint64_t nb = 0;
    memset(fe + fixed + ea, 0, room);
    uint16_t flags = get16(fe, ICB_FLAGS) & ~7u;
    if (size <= room) {
        memcpy(fe + fixed + ea, v, size);
        al = (uint32_t)size;
        flags |= 3;                                         /* embedded */
    } else {
        nb = (size + bs - 1) / bs;
        if (vol->nwa + nb + 1 > p->length) {
            free(v), free(fe);
            return -ENOSPC;
        }
        uint8_t *blk = calloc(nb, bs);
        if (!blk) {
            free(v), free(fe);
            return -ENOMEM;
        }
        memcpy(blk, v, size);
        err = udf_bc_write(vol->bc, (uint64_t)p->start + vol->nwa, (uint32_t)nb, blk, UDF_BC_META);
        free(blk);
        put32(fe, fixed + ea, (uint32_t)size);              /* short_ad, recorded */
        put32(fe, fixed + ea + 4, vol->nwa);
        al = 8;
        vol->nwa += (uint32_t)nb;
    }
    free(v);
    if (!err && vol->nwa >= p->length)
        err = -ENOSPC;
    if (err) {
        free(fe);
        return err;
    }
    put16(fe, ICB_FLAGS, flags);
    put64(fe, FE_INFO_LEN, size);
    if (efe) {
        put64(fe, EFE_OBJECT_SIZE, size);
        put64(fe, EFE_BLOCKS, nb);
    } else {
        put64(fe, FE_BLOCKS, nb);
    }
    put32(fe, efe ? EFE_AD_LEN : FE_AD_LEN, al);
    /* The VAT ends the recorded area, in the last block of its write unit:
     * readers (the Linux kernel looks only 3 blocks back) find it in the
     * last recorded block; the blocks before it in the unit stay unused,
     * they would be padding anyway. */
    uint64_t at = udf_dev_unit_up(&vol->dev, (uint64_t)p->start + vol->nwa + 1) - 1;    /* last block of its unit */
    if (at - p->start >= p->length) {
        free(fe);
        return -ENOSPC;
    }
    vol->nwa = (uint32_t)(at - p->start);
    uint32_t loc = vol->nwa++;
    udf_tag_make(fe, get16(fe, TAG_IDENT), get16(fe, TAG_VERSION), loc, fixed + ea + al - TAG_SIZE);
    err = udf_bc_write(vol->bc, (uint64_t)p->start + loc, 1, fe, UDF_BC_VAT);
    if (!err) {
        memcpy(pm->vat_fe, fe, bs);
        pm->vat_block = (uint64_t)p->start + loc;
        vol->prev_vat = loc;
        vol->changed = false;
    }
    free(fe);
    return err;
}

/* Everything allocated so far is written by the commit being frozen: never
 * rewrite it; continue at a write-unit boundary. */
static void freeze_appended(udf_vol_t *vol, bool recorded)
{
    const udf_part_t *p = &vol->parts[vol->pmaps[vol->phys_pref].part];
    vol->nwa = (uint32_t)(udf_dev_unit_up(&vol->dev, (uint64_t)p->start + vol->nwa) - p->start);
    /* the drive may skip a linking block once it stops after this commit
     * (DVD-R): nothing is put there; unused, it is filled with zeros */
    if (recorded && vol->dev.link_gap && vol->nwa + vol->dev.link_gap < p->length)
        vol->nwa += vol->dev.link_gap;
    vol->frozen_end = vol->nwa;
}

void udf_vol_snapshot_cb(udf_bcache_t *bc, void *arg)
{
    udf_vol_t *vol = arg;
    pthread_mutex_lock(&vol->fs_lock);
    if (vol->rw)
        udf_vol_handle_failures(vol);       /* takes the queue under its own lock */
    if (vol->fs_snapshot)
        vol->fs_snapshot(vol, vol->fs_snapshot_arg);
    if (vol->rw && vol->append) {
        bool recorded = false;
        if (vol->changed) {
            int err = vol->session_head ? write_session_head(vol) : 0;
            if (!err)
                err = write_vat(vol);
            if (err)
                fprintf(stderr, "udf: cannot record the VAT: %s (retrying at the next commit)\n", strerror(-err));
            recorded = !err;
        }
        freeze_appended(vol, recorded);
    } else if (vol->rw) {
        udf_vol_write_zones(vol);
        udf_vol_write_sparing(vol);
        write_meta_fes(vol);
        write_bitmap(vol, &vol->phys_bm);
        write_bitmap(vol, &vol->meta_bm);
        bool unrecorded = vol->changed && vol->change_gen != vol->closed_gen;
        if (vol->closing) {
            if (unrecorded || vol->lvid_marked_open)
                udf_vol_write_lvid(vol, true);
        } else if (unrecorded && !vol->lvid_marked_open) {
            if (udf_vol_write_lvid(vol, false) == 0)
                vol->lvid_marked_open = true;
        }
        vol->snap_gen = vol->change_gen;
    }
    udf_bc_freeze(bc);
    pthread_mutex_unlock(&vol->fs_lock);
}

/*
 * The cache has had nothing to write for a while after a commit: mark the
 * volume closed now, as an unmount would. A medium pulled out without
 * unmounting (a USB drive, a phone) then needs no repair. The next change
 * marks it open again before its metadata is written. Only when nothing
 * changed since the last snapshot: what is on the medium is then the whole
 * volume. A volume found open at mount stays open until it is repaired.
 */
void udf_vol_idle_cb(void *arg)
{
    udf_vol_t *vol = arg;
    bool wrote = false;
    pthread_mutex_lock(&vol->fs_lock);
    if (vol->rw && !vol->append && !vol->closing && !vol->lvid_open && vol->lvid_marked_open &&
        vol->change_gen == vol->snap_gen && udf_vol_write_lvid(vol, true) == 0) {
        vol->lvid_marked_open = false;
        vol->closed_gen = vol->change_gen;
        wrote = true;
    }
    pthread_mutex_unlock(&vol->fs_lock);
    if (wrote)
        udf_bc_kick(vol->bc);           /* one small commit, now */
}
