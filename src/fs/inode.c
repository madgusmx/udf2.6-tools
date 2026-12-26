/*
 * inode.c - File entries in RAM: load, serialize, create, free
 *
 * A file entry (FE, 4/14.9, or EFE, 4/14.17) is parsed into a udf_inode_t;
 * the block as read is kept so extended attributes and unknown fields
 * survive a rewrite. Contents are either embedded in the entry or a list of
 * extents; long lists continue in Allocation Extent Descriptors (AEDs),
 * whose blocks are reserved when the list changes (fs_inode_reserve_ads) so
 * serializing at commit time never allocates.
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

#include "fs_internal.h"

#define IMPL_ID        "*udf-fuse"
#define MAX_AED_DEPTH  65536

/* ICB tag flags (4/14.6.8) */
#define ICBF_SETUID    0x0040
#define ICBF_SETGID    0x0080
#define ICBF_STICKY    0x0100

/* UDF permission bits (4/14.9.5): per class x=1 w=2 r=4 chattr=8 delete=16 */
#define P_CHATTR_DEL   0x18u

void fs_now(struct timespec *t) { clock_gettime(CLOCK_REALTIME, t); }

uint32_t fs_perms_from_mode(mode_t mode)
{
    uint32_t p = (mode & 7) | ((mode >> 3) & 7) << 5 | ((mode >> 6) & 7) << 10;
    if (mode & S_IWOTH) p |= P_CHATTR_DEL;
    if (mode & S_IWGRP) p |= P_CHATTR_DEL << 5;
    if (mode & S_IWUSR) p |= P_CHATTR_DEL << 10;
    return p;
}

static udf_space_t space_of(const udf_fs_t *fs, uint16_t pref)
{
    return udf_vol_space_of(fs->vol, pref);
}

/* ------------------------------------------------------------------------- */
/* inode table                                                               */
/* ------------------------------------------------------------------------- */

uint64_t fs_ino_of(const udf_fs_t *fs, udf_lbaddr_t icb)
{
    if (icb.lbn == fs->vol->root.lbn && icb.pref == fs->vol->root.pref)
        return UDF_FS_ROOT_INO;
#if UINTPTR_MAX == 0xFFFFFFFFu
    /* FUSE 2 on 32-bit systems has 32-bit node numbers, and old programs there fail with larger ones. A
     * volume keeps its entries in the root's partition: those count up, whatever is elsewhere, down. */
    return icb.pref == fs->vol->root.pref ? (uint64_t)icb.lbn + 2 : 0xFFFFFFFFu - icb.lbn;
#else
    return ((uint64_t)icb.pref << 32 | icb.lbn) + 2;
#endif
}

static uint32_t ihash(const udf_fs_t *fs, uint64_t ino)
{
    return (uint32_t)((ino * 0x9E3779B97F4A7C15ull) >> 32) & (fs->itab_size - 1);
}

udf_inode_t *fs_iget_ino(udf_fs_t *fs, uint64_t ino)
{
    for (udf_inode_t *in = fs->itab[ihash(fs, ino)]; in; in = in->hnext)
        if (in->ino == ino)
            return in;
    return NULL;
}

static int itab_insert(udf_fs_t *fs, udf_inode_t *in)
{
    if (fs->ninodes >= fs->itab_size) {
        uint32_t nsize = fs->itab_size * 2;
        udf_inode_t **nt = calloc(nsize, sizeof(*nt));
        if (!nt)
            return -ENOMEM;
        uint32_t osize = fs->itab_size;
        udf_inode_t **ot = fs->itab;
        fs->itab = nt;
        fs->itab_size = nsize;
        for (uint32_t i = 0; i < osize; i++)
            for (udf_inode_t *p = ot[i], *n; p; p = n) {
                n = p->hnext;
                uint32_t h = ihash(fs, p->ino);
                p->hnext = nt[h];
                nt[h] = p;
            }
        free(ot);
    }
    uint32_t h = ihash(fs, in->ino);
    in->hnext = fs->itab[h];
    fs->itab[h] = in;
    fs->ninodes++;
    return 0;
}

static void itab_remove(udf_fs_t *fs, udf_inode_t *in)
{
    for (udf_inode_t **pp = &fs->itab[ihash(fs, in->ino)]; *pp; pp = &(*pp)->hnext)
        if (*pp == in) {
            *pp = in->hnext;
            fs->ninodes--;
            return;
        }
}

void fs_mark_dirty(udf_fs_t *fs, udf_inode_t *in)
{
    in->dirty = true;
    if (!in->on_dirty) {
        in->on_dirty = true;
        in->dnext = fs->dirty;
        fs->dirty = in;
    }
    udf_vol_touch(fs->vol);
}

static void dirty_unlink(udf_fs_t *fs, udf_inode_t *in)
{
    if (!in->on_dirty)
        return;
    for (udf_inode_t **pp = &fs->dirty; *pp; pp = &(*pp)->dnext)
        if (*pp == in) {
            *pp = in->dnext;
            break;
        }
    in->on_dirty = false;
}

static void inode_free_mem(udf_inode_t *in)
{
    free(in->raw);
    free(in->idata);
    udf_extlist_free(&in->ext);
    udf_extlist_free(&in->aed);
    fs_dir_free_ents(in);
    free(in);
}

void fs_inode_drop(udf_fs_t *fs, udf_inode_t *in)
{
    itab_remove(fs, in);
    dirty_unlink(fs, in);
    inode_free_mem(in);
}

/* ------------------------------------------------------------------------- */
/* layout helpers                                                            */
/* ------------------------------------------------------------------------- */

static size_t fe_base(const udf_inode_t *in) { return in->efe ? EFE_SIZE : FE_SIZE; }

uint32_t fs_inline_cap(const udf_fs_t *fs, const udf_inode_t *in)
{
    return fs->bs - (uint32_t)fe_base(in) - in->ea_len;
}

static uint32_t ad_size(const udf_inode_t *in) { return in->long_ad ? 16 : 8; }

/*
 * The descriptors to record: data extents with the last one ending at the
 * exact file size; blocks reserved beyond the end become "allocated, not
 * recorded" extents; holes beyond the end are dropped.
 */
static int ser_list(const udf_fs_t *fs, const udf_inode_t *in, udf_extlist_t *out)
{
    uint64_t pos = 0, size = in->size, round = (size + fs->bs - 1) / fs->bs * fs->bs;
    out->n = 0;
    for (uint32_t i = 0; i < in->ext.n; i++) {
        udf_extent_t e = in->ext.v[i];
        uint64_t end = pos + e.len;
        int err = 0;
        if (end <= round) {
            if (end == round && size < round && e.type != EXT_UNALLOCATED)
                e.len -= (uint32_t)(round - size);
            err = udf_extlist_push(out, e);
        } else if (pos >= round) {
            if (e.type != EXT_UNALLOCATED) {
                e.type = EXT_ALLOCATED;
                err = udf_extlist_push(out, e);
            }
        } else {                                /* straddles the end */
            udf_extent_t a = e, b = e;
            uint32_t inblk = (uint32_t)((round - pos) / fs->bs);
            a.len = (uint32_t)(size - pos);
            b.len = e.len - inblk * fs->bs;
            b.loc.lbn += inblk;
            err = udf_extlist_push(out, a);
            if (!err && e.type != EXT_UNALLOCATED) {
                b.type = EXT_ALLOCATED;
                err = udf_extlist_push(out, b);
            }
        }
        if (err)
            return err;
        pos = end;
    }
    return 0;
}

static uint32_t ads_needed(const udf_fs_t *fs, const udf_inode_t *in)
{
    udf_extlist_t l = { 0 };
    uint32_t n = ser_list(fs, in, &l) ? in->ext.n + 1 : l.n;
    udf_extlist_free(&l);
    return n;
}

static uint32_t aeds_needed(const udf_fs_t *fs, const udf_inode_t *in)
{
    if (in->inl)
        return 0;
    uint32_t sz = ad_size(in), n = ads_needed(fs, in);
    uint32_t cap_fe = fs_inline_cap(fs, in) / sz, cap_aed = (fs->bs - AED_SIZE) / sz;
    if (n <= cap_fe)
        return 0;
    uint32_t rem = n - (cap_fe - 1), k = 1;
    while (rem > cap_aed) {
        rem -= cap_aed - 1;
        k++;
    }
    return k;
}

int fs_inode_reserve_ads(udf_fs_t *fs, udf_inode_t *in)
{
    uint32_t want = aeds_needed(fs, in);
    while (in->aed.n > want) {
        udf_extent_t *e = &in->aed.v[--in->aed.n];
        udf_vol_free(fs->vol, space_of(fs, e->loc.pref), e->loc.lbn, 1);
    }
    while (in->aed.n < want) {
        uint32_t lbn, got;
        int err = udf_vol_alloc(fs->vol, space_of(fs, fs->file_pref), 1, in->icb.lbn, &lbn, &got);
        if (err)
            return err;
        if ((err = udf_extlist_push(&in->aed, (udf_extent_t){ fs->bs, EXT_RECORDED,
                                                               { lbn, fs->file_pref } }))) {
            udf_vol_free(fs->vol, space_of(fs, fs->file_pref), lbn, 1);
            return err;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* load                                                                      */
/* ------------------------------------------------------------------------- */

static int parse_ads(udf_fs_t *fs, udf_inode_t *in, const uint8_t *ad, uint32_t len, int type,
                     int depth)
{
    uint32_t sz = type == AD_SHORT ? 8 : 16;
    for (uint32_t o = 0; o + sz <= len; o += sz) {
        uint32_t raw = get32(ad, o);
        udf_extent_t e = { .len = raw & EXT_LEN_MASK, .type = (uint8_t)(raw >> 30) };
        if (e.len == 0)
            break;
        if (type == AD_SHORT) {
            e.loc.lbn = get32(ad, o + 4);
            e.loc.pref = in->icb.pref;
        } else {
            udf_lbaddr_get(ad + o + 4, &e.loc);
        }
        if (e.type == EXT_NEXT) {
            if (depth >= MAX_AED_DEPTH)
                return -ELOOP;
            uint8_t *b = malloc(fs->bs);
            if (!b)
                return -ENOMEM;
            int err = udf_vol_read(fs->vol, e.loc.pref, e.loc.lbn, 1, b);
            if (!err && !udf_tag_ok(b, fs->bs, TID_AED, e.loc.lbn))
                err = -EIO;
            uint32_t l = err ? 0 : get32(b, AED_AD_LEN);
            if (!err && l > fs->bs - AED_SIZE)
                err = -EIO;
            if (!err)
                err = udf_extlist_push(&in->aed, (udf_extent_t){ fs->bs, EXT_RECORDED, e.loc });
            if (!err)
                err = parse_ads(fs, in, b + AED_SIZE, l, type, depth + 1);
            free(b);
            return err;
        }
        /* keep whole blocks in RAM; the exact length is recomputed from the size */
        uint64_t blen = (uint64_t)(e.len + fs->bs - 1) / fs->bs * fs->bs;
        e.len = (uint32_t)blen;
        int err = udf_extlist_push(&in->ext, e);
        if (err)
            return err;
    }
    return 0;
}

int fs_iget(udf_fs_t *fs, udf_lbaddr_t icb, udf_inode_t **out)
{
    uint64_t ino = fs_ino_of(fs, icb);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in) {
        *out = in;
        return 0;
    }
    in = calloc(1, sizeof(*in));
    if (!in || !(in->raw = malloc(fs->bs))) {
        free(in);
        return -ENOMEM;
    }
    in->ino = ino;
    in->icb = icb;
    uint8_t *b = in->raw;
    int err = udf_vol_read(fs->vol, icb.pref, icb.lbn, 1, b);
    uint16_t id = err ? 0 : get16(b, TAG_IDENT);
    if (!err && ((id != TID_FE && id != TID_EFE) || !udf_tag_ok(b, fs->bs, id, icb.lbn))) {
        fprintf(stderr, "udf: bad file entry at %u:%u\n", icb.pref, icb.lbn);
        err = -EIO;
    }
    if (err) {
        inode_free_mem(in);
        return err;
    }
    in->efe = id == TID_EFE;
    in->ftype = b[ICB_FILE_TYPE];
    in->icbflags = get16(b, ICB_FLAGS) & ~7u;
    int adt = get16(b, ICB_FLAGS) & 7;
    in->uid = get32(b, FE_UID);
    in->gid = get32(b, FE_GID);
    in->perms = get32(b, FE_PERMS);
    in->links = get16(b, FE_LINKS);
    in->size = get64(b, FE_INFO_LEN);
    size_t base = fe_base(in);
    in->ea_len = get32(b, in->efe ? EFE_EA_LEN : FE_EA_LEN);
    uint32_t ad_len = get32(b, in->efe ? EFE_AD_LEN : FE_AD_LEN);
    if (base + (uint64_t)in->ea_len + ad_len > fs->bs) {
        inode_free_mem(in);
        return -EIO;
    }
    if (in->efe) {
        udf_ts_decode(b + EFE_ATIME, &in->atime);
        udf_ts_decode(b + EFE_MTIME, &in->mtime);
        udf_ts_decode(b + EFE_CRTIME, &in->crtime);
        udf_ts_decode(b + EFE_ATTRTIME, &in->ctime);
        in->uniq = get64(b, EFE_UNIQUE_ID);
    } else {
        udf_ts_decode(b + FE_ATIME, &in->atime);
        udf_ts_decode(b + FE_MTIME, &in->mtime);
        udf_ts_decode(b + FE_ATTRTIME, &in->ctime);
        in->crtime = in->mtime;
        in->uniq = get64(b, FE_UNIQUE_ID);
    }
    const uint8_t *ad = b + base + in->ea_len;
    in->data_pref = in->ftype == FT_DIR ? fs->file_pref : fs->data_pref;
    if (adt == AD_IN_ICB) {
        in->inl = true;
        if (in->size > ad_len) {
            inode_free_mem(in);
            return -EIO;
        }
        if (in->size && !(in->idata = malloc(in->size))) {
            inode_free_mem(in);
            return -ENOMEM;
        }
        if (in->size)
            memcpy(in->idata, ad, in->size);
        in->long_ad = in->data_pref != icb.pref;
    } else if (adt == AD_SHORT || adt == AD_LONG) {
        in->long_ad = adt == AD_LONG || in->data_pref != icb.pref;
        if ((err = parse_ads(fs, in, ad, ad_len, adt, 0))) {
            inode_free_mem(in);
            return err;
        }
        if (in->ext.n)
            in->data_pref = in->ext.v[in->ext.n - 1].loc.pref;
        if (in->data_pref != icb.pref)
            in->long_ad = true;
    } else {
        fprintf(stderr, "udf: unsupported allocation descriptors (type %d) at %u:%u\n", adt,
                icb.pref, icb.lbn);
        inode_free_mem(in);
        return -ENOTSUP;
    }
    if ((err = itab_insert(fs, in))) {
        inode_free_mem(in);
        return err;
    }
    *out = in;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* serialize                                                                 */
/* ------------------------------------------------------------------------- */

static void put_ad(const udf_inode_t *in, uint8_t *p, uint32_t len, uint8_t type, udf_lbaddr_t loc)
{
    put32(p, 0, len | (uint32_t)type << 30);
    put32(p, 4, loc.lbn);
    if (in->long_ad)
        put16(p, 8, loc.pref);
}

static uint64_t recorded_blocks(const udf_fs_t *fs, const udf_inode_t *in)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < in->ext.n; i++)
        if (in->ext.v[i].type == EXT_RECORDED || in->ext.v[i].type == EXT_ALLOCATED)
            n += in->ext.v[i].len / fs->bs;
    return n;
}

/* Logical Blocks Recorded as Windows checks it: blocks of recorded extents
 * only (not "allocated, not recorded" ones, not holes). */
static uint64_t recorded_on_disk(const udf_fs_t *fs, const udf_inode_t *in)
{
    if (in->inl)
        return 0;
    udf_extlist_t l = { 0 };
    uint64_t n = 0;
    if (!ser_list(fs, in, &l))
        for (uint32_t i = 0; i < l.n; i++)
            if (l.v[i].type == EXT_RECORDED)
                n += (l.v[i].len + fs->bs - 1) / fs->bs;
    udf_extlist_free(&l);
    return n;
}

int fs_inode_store(udf_fs_t *fs, udf_inode_t *in)
{
    uint8_t *b = in->raw;
    uint32_t bs = fs->bs;
    size_t base = fe_base(in);
    if (in->ftype == FT_DIR && in->dir_dirty) {
        int err = fs_dir_store(fs, in);
        if (err)
            return err;
    }

    b[ICB_FILE_TYPE] = in->ftype;
    put32(b, FE_UID, in->uid);
    put32(b, FE_GID, in->gid);
    put32(b, FE_PERMS, in->perms);
    put16(b, FE_LINKS, in->links);
    put64(b, FE_INFO_LEN, in->size);
    uint64_t rec = recorded_on_disk(fs, in);
    if (in->efe) {
        put64(b, EFE_OBJECT_SIZE, in->size);
        put64(b, EFE_BLOCKS, rec);
        udf_ts_encode(b + EFE_ATIME, &in->atime);
        udf_ts_encode(b + EFE_MTIME, &in->mtime);
        udf_ts_encode(b + EFE_CRTIME, &in->crtime);
        udf_ts_encode(b + EFE_ATTRTIME, &in->ctime);
        put64(b, EFE_UNIQUE_ID, in->uniq);
    } else {
        put64(b, FE_BLOCKS, rec);
        udf_ts_encode(b + FE_ATIME, &in->atime);
        udf_ts_encode(b + FE_MTIME, &in->mtime);
        udf_ts_encode(b + FE_ATTRTIME, &in->ctime);
        put64(b, FE_UNIQUE_ID, in->uniq);
    }
    uint8_t *ad = b + base + in->ea_len;
    uint32_t cap = bs - (uint32_t)base - in->ea_len, ad_len = 0;
    memset(ad, 0, cap);
    int adt;
    if (in->inl) {
        adt = AD_IN_ICB;
        if (in->size > cap)
            return -EOVERFLOW;
        if (in->size)
            memcpy(ad, in->idata, in->size);
        ad_len = (uint32_t)in->size;
    } else {
        adt = in->long_ad ? AD_LONG : AD_SHORT;
        uint32_t sz = ad_size(in);
        if (aeds_needed(fs, in) != in->aed.n)
            return -EINVAL;                     /* reserve_ads was not called */
        udf_extlist_t L = { 0 };
        int lerr = ser_list(fs, in, &L);
        if (lerr) {
            udf_extlist_free(&L);
            return lerr;
        }
        uint32_t n = L.n;

        uint8_t *cur = ad, *aedbuf = NULL;
        uint32_t cur_cap = cap / sz, used = 0, a = 0;
        udf_lbaddr_t cur_loc = in->icb;
        for (uint32_t i = 0; i < n; i++) {
            if (used == cur_cap - 1 && i + 1 < n && a < in->aed.n) {
                /* continue in the next AED */
                udf_lbaddr_t nl = in->aed.v[a].loc;
                put_ad(in, cur + used * sz, bs, EXT_NEXT, nl);
                used++;
                if (aedbuf) {
                    put32(aedbuf, AED_AD_LEN, used * sz);
                    udf_tag_make(aedbuf, TID_AED, get16(b, TAG_VERSION), cur_loc.lbn,
                                 AED_SIZE + used * sz - TAG_SIZE);
                    int err = udf_vol_write(fs->vol, cur_loc.pref, cur_loc.lbn, 1, aedbuf, UDF_BC_META);
                    if (err) {
                        free(aedbuf);
                        udf_extlist_free(&L);
                        return err;
                    }
                } else {
                    ad_len = used * sz;
                }
                if (!aedbuf && !(aedbuf = malloc(bs))) {
                    udf_extlist_free(&L);
                    return -ENOMEM;
                }
                memset(aedbuf, 0, bs);
                cur_loc = nl;
                cur = aedbuf + AED_SIZE;
                cur_cap = (bs - AED_SIZE) / sz;
                used = 0;
                a++;
            }
            const udf_extent_t *e = &L.v[i];
            put_ad(in, cur + used * sz, e->len, e->type, e->loc);
            used++;
        }
        udf_extlist_free(&L);
        if (aedbuf) {
            put32(aedbuf, AED_AD_LEN, used * sz);
            udf_tag_make(aedbuf, TID_AED, get16(b, TAG_VERSION), cur_loc.lbn, AED_SIZE + used * sz - TAG_SIZE);
            int err = udf_vol_write(fs->vol, cur_loc.pref, cur_loc.lbn, 1, aedbuf, UDF_BC_META);
            free(aedbuf);
            if (err)
                return err;
        } else {
            ad_len = used * sz;
        }
    }
    put32(b, in->efe ? EFE_AD_LEN : FE_AD_LEN, ad_len);
    put16(b, ICB_FLAGS, (uint16_t)(in->icbflags | (uint16_t)adt));
    uint16_t ver = get16(b, TAG_VERSION) ? get16(b, TAG_VERSION) : 3;
    udf_tag_make(b, in->efe ? TID_EFE : TID_FE, ver, in->icb.lbn, base + in->ea_len + ad_len - TAG_SIZE);
    int err = udf_vol_write(fs->vol, in->icb.pref, in->icb.lbn, 1, b, UDF_BC_META);
    if (!err)
        in->dirty = false;
    return err;
}

/* ------------------------------------------------------------------------- */
/* create / free                                                             */
/* ------------------------------------------------------------------------- */

int fs_inode_new(udf_fs_t *fs, udf_inode_t *dir, uint8_t ftype, uint32_t uid, uint32_t gid,
                 uint32_t perms, udf_inode_t **out)
{
    uint32_t lbn, got;
    int err = udf_vol_alloc(fs->vol, space_of(fs, fs->file_pref), 1, dir ? dir->icb.lbn : UINT32_MAX,
                            &lbn, &got);
    if (err)
        return err;
    udf_inode_t *in = calloc(1, sizeof(*in));
    if (!in || !(in->raw = calloc(1, fs->bs))) {
        free(in);
        udf_vol_free(fs->vol, space_of(fs, fs->file_pref), lbn, 1);
        return -ENOMEM;
    }
    in->icb = (udf_lbaddr_t){ lbn, fs->file_pref };
    in->ino = fs_ino_of(fs, in->icb);
    in->efe = fs->use_efe;
    in->ftype = ftype;
    in->uid = uid;
    in->gid = gid;
    in->perms = perms;
    in->uniq = udf_vol_new_unique_id(fs->vol);
    fs_now(&in->mtime);
    in->atime = in->ctime = in->crtime = in->mtime;
    in->inl = true;
    in->data_pref = ftype == FT_DIR ? fs->file_pref : fs->data_pref;
    in->long_ad = in->data_pref != in->icb.pref;
    if (ftype == FT_DIR) {
        in->loaded = true;
        in->parent = dir ? dir->icb : in->icb;
        in->next_cookie = 3;
    }
    uint8_t *b = in->raw;
    put16(b, TAG_VERSION, fs->vol->domain_rev >= 0x0200 ? 3 : 2);
    put16(b, TAG_SERIAL, fs->vol->serial);
    put16(b, ICB_STRATEGY, 4);
    put16(b, ICB_MAX_ENTRIES, 1);
    put32(b, in->efe ? EFE_CHECKPOINT : FE_CHECKPOINT, 1);
    static const uint8_t os[2] = { 4, 5 };  /* UNIX, Linux */
    udf_regid_set(b + (in->efe ? EFE_IMPL_ID : FE_IMPL_ID), IMPL_ID, os, 2);
    if ((err = itab_insert(fs, in))) {
        udf_vol_free(fs->vol, space_of(fs, fs->file_pref), lbn, 1);
        inode_free_mem(in);
        return err;
    }
    if (ftype == FT_DIR)
        fs->vol->num_dirs++;             /* files are counted per name (dir.c) */
    fs_mark_dirty(fs, in);
    if (ftype == FT_DIR)
        in->dir_dirty = true;
    *out = in;
    return 0;
}

void fs_inode_free_all(udf_fs_t *fs, udf_inode_t *in)
{
    for (uint32_t i = 0; i < in->ext.n; i++) {
        udf_extent_t *e = &in->ext.v[i];
        if (e->type == EXT_RECORDED || e->type == EXT_ALLOCATED)
            udf_vol_free(fs->vol, space_of(fs, e->loc.pref), e->loc.lbn, e->len / fs->bs);
    }
    in->ext.n = 0;
    for (uint32_t i = 0; i < in->aed.n; i++)
        udf_vol_free(fs->vol, space_of(fs, in->aed.v[i].loc.pref), in->aed.v[i].loc.lbn, 1);
    in->aed.n = 0;
    udf_vol_free(fs->vol, space_of(fs, in->icb.pref), in->icb.lbn, 1);
    if (in->ftype == FT_DIR && fs->vol->num_dirs)
        fs->vol->num_dirs--;
    udf_vol_touch(fs->vol);
}

void fs_iput_maybe(udf_fs_t *fs, udf_inode_t *in)
{
    if (in == fs->root || in->nlookup || in->nopen)
        return;
    if (in->links == 0) {
        fs_inode_free_all(fs, in);
        fs_inode_drop(fs, in);
    } else if (!in->dirty && !in->dir_dirty) {
        fs_inode_drop(fs, in);
    }
}

void fs_stat(const udf_fs_t *fs, const udf_inode_t *in, udf_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino = in->ino;
    mode_t m = (in->perms & 7) | ((in->perms >> 5) & 7) << 3 | ((in->perms >> 10) & 7) << 6;
    if (in->icbflags & ICBF_SETUID) m |= S_ISUID;
    if (in->icbflags & ICBF_SETGID) m |= S_ISGID;
    if (in->icbflags & ICBF_STICKY) m |= S_ISVTX;
    switch (in->ftype) {
    case FT_DIR:     m |= S_IFDIR; break;
    case FT_SYMLINK: m |= S_IFLNK; break;
    case FT_FIFO:    m |= S_IFIFO; break;
    case FT_SOCKET:  m |= S_IFSOCK; break;
    default:         m |= S_IFREG; break;
    }
    st->st_mode = m;
    st->st_nlink = in->links + (in->ftype == FT_DIR ? 1 : 0);
    if (!st->st_nlink)
        st->st_nlink = 1;
    st->st_uid = in->uid == UINT32_MAX ? fs->uid : (uid_t)in->uid;
    st->st_gid = in->gid == UINT32_MAX ? fs->gid : (gid_t)in->gid;
    st->st_size = (off_t)in->size;
    st->st_blksize = fs->bs > 4096 ? fs->bs : 4096;
    st->st_blocks = (blkcnt_t)(recorded_blocks(fs, in) * (fs->bs / 512));
    UDF_ST_SET_TIME(st, a, in->atime);
    UDF_ST_SET_TIME(st, m, in->mtime);
    UDF_ST_SET_TIME(st, c, in->ctime);
}
