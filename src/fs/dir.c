/*
 * dir.c - Directories in RAM
 *
 * A directory's contents (File Identifier Descriptors, 4/14.4) are parsed
 * once into an array of entries with a name hash. Changes edit the array;
 * the FID stream is rebuilt at commit time (fs_dir_store) into space that
 * fs_dir_reserve() set aside when the change was made. Deleted FIDs found
 * on the medium are dropped. Each entry has a stable cookie so readdir can
 * resume correctly while entries are added or removed.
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

#define HASH_TOMB 0xFFFFFFFFu
#define NAME_MAX_CS0 255

static uint32_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;                   /* FNV-1a */
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

/* ------------------------------------------------------------------------- */
/* entry array + hash                                                        */
/* ------------------------------------------------------------------------- */

static int hash_rebuild(udf_inode_t *d, uint32_t cap)
{
    uint32_t *h = calloc(cap, sizeof(*h));
    if (!h)
        return -ENOMEM;
    free(d->hash);
    d->hash = h;
    d->hcap = cap;
    d->hused = 0;
    for (uint32_t i = 0; i < d->nents; i++) {
        uint32_t k = name_hash(d->ents[i]->name) & (cap - 1);
        while (h[k])
            k = (k + 1) & (cap - 1);
        h[k] = i + 1;
        d->hused++;
    }
    return 0;
}

static int hash_find_slot(const udf_inode_t *d, const char *name, uint32_t *slot)
{
    if (!d->hcap)
        return -ENOENT;
    uint32_t k = name_hash(name) & (d->hcap - 1);
    for (uint32_t n = 0; n < d->hcap; n++, k = (k + 1) & (d->hcap - 1)) {
        uint32_t v = d->hash[k];
        if (v == 0)
            return -ENOENT;
        if (v != HASH_TOMB && !strcmp(d->ents[v - 1]->name, name)) {
            *slot = k;
            return 0;
        }
    }
    return -ENOENT;
}

udf_dirent_t *fs_dir_find(udf_inode_t *d, const char *name)
{
    uint32_t k;
    return hash_find_slot(d, name, &k) ? NULL : d->ents[d->hash[k] - 1];
}

static void dirent_free(udf_dirent_t *e)
{
    if (e) {
        free(e->name);
        free(e->iu);
        free(e);
    }
}

void fs_dir_free_ents(udf_inode_t *d)
{
    for (uint32_t i = 0; i < d->nents; i++)
        dirent_free(d->ents[i]);
    free(d->ents);
    free(d->hash);
    d->ents = NULL;
    d->hash = NULL;
    d->nents = d->cap = d->hcap = d->hused = 0;
}

/* Append an entry (takes ownership). */
static int ents_push(udf_inode_t *d, udf_dirent_t *e)
{
    if (d->nents == d->cap) {
        uint32_t cap = d->cap ? d->cap * 2 : 16;
        udf_dirent_t **n = realloc(d->ents, cap * sizeof(*n));
        if (!n)
            return -ENOMEM;
        d->ents = n;
        d->cap = cap;
    }
    if ((d->hused + 1) * 4 >= d->hcap * 3) {     /* keep load (with tombstones) under 3/4 */
        uint32_t cap = d->hcap ? d->hcap : 16;
        while ((d->nents + 1) * 2 >= cap)
            cap *= 2;
        int err = hash_rebuild(d, cap);
        if (err)
            return err;
    }
    e->cookie = d->next_cookie++;
    d->ents[d->nents++] = e;
    uint32_t k = name_hash(e->name) & (d->hcap - 1);
    while (d->hash[k] && d->hash[k] != HASH_TOMB)
        k = (k + 1) & (d->hcap - 1);
    if (!d->hash[k])
        d->hused++;
    d->hash[k] = d->nents;
    return 0;
}

int fs_name_check(const char *name)
{
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, ".."))
        return -EINVAL;
    uint8_t tmp[NAME_MAX_CS0 + 1];
    if (udf_utf8_to_cs0(name, tmp, NAME_MAX_CS0) < 0)
        return -ENAMETOOLONG;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* load                                                                      */
/* ------------------------------------------------------------------------- */

int fs_read_contents(udf_fs_t *fs, udf_inode_t *in, uint8_t **data)
{
    if (in->size > 256u * 1024 * 1024)
        return -EFBIG;
    uint8_t *buf = malloc(in->size ? in->size : 1);
    if (!buf)
        return -ENOMEM;
    ssize_t n = fs_file_read(fs, in, buf, in->size, 0);
    if (n < 0 || (uint64_t)n != in->size) {
        free(buf);
        return n < 0 ? (int)n : -EIO;
    }
    *data = buf;
    return 0;
}

int fs_dir_load(udf_fs_t *fs, udf_inode_t *d)
{
    if (d->loaded)
        return 0;
    if (d->ftype != FT_DIR)
        return -ENOTDIR;
    uint8_t *data;
    int err = fs_read_contents(fs, d, &data);
    if (err)
        return err;
    /* Spare blocks past the end were recorded as "allocated, not recorded";
     * in RAM every block of a directory is ours to write (the stream is
     * rebuilt whole), and serialization marks the unused tail again. */
    for (uint32_t i = 0; i < d->ext.n; i++)
        if (d->ext.v[i].type == EXT_ALLOCATED)
            d->ext.v[i].type = EXT_RECORDED;
    d->next_cookie = 3;
    d->parent = d->icb;
    uint64_t o = 0;
    while (o + FID_IU <= d->size) {
        uint8_t *f = data + o;
        uint32_t len = udf_fid_at(data, o, d->size, NULL);
        if (!len) {
            uint64_t n = udf_fid_next(data, o, d->size);
            fprintf(stderr, "udf: directory %u:%u is damaged at bytes %llu-%llu (fsck.udf26 repairs it)\n",
                    d->icb.pref, d->icb.lbn, (unsigned long long)o, (unsigned long long)n - 1);
            o = n;
            continue;
        }
        uint16_t iul = get16(f, FID_IU_LEN);
        uint8_t nl = f[FID_NAME_LEN], ch = f[FID_CHARS];
        udf_lbaddr_t icb;
        udf_lbaddr_get(f + FID_ICB + 4, &icb);
        if (ch & FIDC_PARENT) {
            d->parent = icb;
        } else if (!(ch & FIDC_DELETED) && (get32(f, FID_ICB) & EXT_LEN_MASK)) {
            udf_dirent_t *e = calloc(1, sizeof(*e));
            char name[NAME_MAX_CS0 * 3 + 1];
            if (!e) {
                err = -ENOMEM;
                break;
            }
            if (udf_cs0_to_utf8(f + FID_IU + iul, nl, name, sizeof(name)) < 0 || !name[0] ||
                strchr(name, '/') || fs_dir_find(d, name)) {
                /* unusable or duplicate name: keep it reachable under a unique one */
                snprintf(name, sizeof(name), "_udf_entry_%llu", (unsigned long long)o);
            }
            e->name = strdup(name);
            e->icb = icb;
            e->ad_flags = get16(f, FID_ICB + 10);
            e->uniq = get32(f, FID_ICB + 12);
            e->version = get16(f, FID_VERSION);
            e->chars = ch & (FIDC_HIDDEN | FIDC_DIRECTORY | FIDC_METADATA);
            e->iu_len = iul;
            if (iul && (e->iu = malloc(iul)))
                memcpy(e->iu, f + FID_IU, iul);
            if (!e->name || (iul && !e->iu) || (err = ents_push(d, e))) {
                dirent_free(e);
                err = err ? err : -ENOMEM;
                break;
            }
        }
        o += len;
    }
    free(data);
    if (err) {
        fs_dir_free_ents(d);
        return err;
    }
    d->loaded = true;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* changes                                                                   */
/* ------------------------------------------------------------------------- */

static size_t ent_fid_size(const udf_dirent_t *e)
{
    uint8_t tmp[NAME_MAX_CS0 + 1];
    int n = udf_utf8_to_cs0(e->name, tmp, NAME_MAX_CS0);
    return fid_size(e->iu_len, n < 0 ? 0 : (unsigned)n);
}

uint64_t fs_dir_size(const udf_fs_t *fs, const udf_inode_t *d)
{
    (void)fs;
    uint64_t s = fid_size(0, 0);                /* parent entry */
    for (uint32_t i = 0; i < d->nents; i++)
        s += ent_fid_size(d->ents[i]);
    return s;
}

int fs_dir_add(udf_fs_t *fs, udf_inode_t *d, const char *name, udf_inode_t *in)
{
    udf_dirent_t *e = calloc(1, sizeof(*e));
    if (!e || !(e->name = strdup(name))) {
        free(e);
        return -ENOMEM;
    }
    e->icb = in->icb;
    e->uniq = (uint32_t)in->uniq;
    e->version = 1;
    e->chars = in->ftype == FT_DIR ? FIDC_DIRECTORY : 0;
    e->ftype = in->ftype;
    int err = ents_push(d, e);
    if (err) {
        dirent_free(e);
        return err;
    }
    if ((err = fs_dir_reserve(fs, d))) {
        /* undo */
        uint32_t k;
        if (!hash_find_slot(d, name, &k))
            d->hash[k] = HASH_TOMB;
        d->nents--;
        dirent_free(e);
        return err;
    }
    /* the integrity descriptor counts files by name, as Windows does
     * (a file with two hard links counts twice) */
    if (in->ftype != FT_DIR)
        fs->vol->num_files++;
    d->dir_dirty = true;
    fs_now(&d->mtime);
    d->ctime = d->mtime;
    fs_mark_dirty(fs, d);
    return 0;
}

int fs_dir_remove(udf_fs_t *fs, udf_inode_t *d, const char *name)
{
    uint32_t k;
    if (hash_find_slot(d, name, &k))
        return -ENOENT;
    uint32_t idx = d->hash[k] - 1;
    if (!(d->ents[idx]->chars & FIDC_DIRECTORY) && fs->vol->num_files)
        fs->vol->num_files--;
    dirent_free(d->ents[idx]);
    memmove(&d->ents[idx], &d->ents[idx + 1], (d->nents - idx - 1) * sizeof(*d->ents));
    d->nents--;
    /* indices after idx moved down by one: fix the hash */
    d->hash[k] = HASH_TOMB;
    for (uint32_t i = 0; i < d->hcap; i++)
        if (d->hash[i] && d->hash[i] != HASH_TOMB && d->hash[i] - 1 > idx)
            d->hash[i]--;
    if (d->hcap > 64 && d->hused > d->nents * 2 + 16)
        hash_rebuild(d, d->hcap);               /* clear tombstones */
    d->dir_dirty = true;
    fs_now(&d->mtime);
    d->ctime = d->mtime;
    fs_mark_dirty(fs, d);
    return fs_dir_reserve(fs, d);               /* may release blocks; cannot fail then */
}

/* Make the allocated space match the size of the FID stream. */
int fs_dir_reserve(udf_fs_t *fs, udf_inode_t *d)
{
    uint64_t size = fs_dir_size(fs, d);
    uint32_t bs = fs->bs;
    if (size <= fs_inline_cap(fs, d) && (d->inl || d->ext.n == 0)) {
        d->inl = true;
        return 0;
    }
    uint64_t want = (size + bs - 1) / bs, have = 0;
    for (uint32_t i = 0; i < d->ext.n; i++)
        have += d->ext.v[i].len / bs;
    udf_space_t sp = udf_vol_space_of(fs->vol, d->data_pref);
    /* grow with some slack so a directory filling up is not reallocated at every entry */
    if (want > have) {
        uint64_t target = want + want / 4 + 1;
        while (have < target) {
            uint32_t goal = d->ext.n ? d->ext.v[d->ext.n - 1].loc.lbn + d->ext.v[d->ext.n - 1].len / bs
                                     : d->icb.lbn + 1;
            uint32_t lbn, got;
            int err = udf_vol_alloc(fs->vol, sp, (uint32_t)(target - have), goal, &lbn, &got);
            if (err) {
                if (have >= want)
                    break;
                return err;
            }
            udf_extent_t *last = d->ext.n ? &d->ext.v[d->ext.n - 1] : NULL;
            if (last && last->loc.lbn + last->len / bs == lbn &&
                (uint64_t)last->len + (uint64_t)got * bs <= (EXT_LEN_MASK / bs) * bs &&
                udf_vol_contig(fs->vol, last->loc.pref, last->loc.lbn) >= last->len / bs + got)
                last->len += got * bs;
            else if ((err = udf_extlist_push(&d->ext, (udf_extent_t){ got * bs, EXT_RECORDED,
                                                                       { lbn, d->data_pref } }))) {
                udf_vol_free(fs->vol, sp, lbn, got);
                return err;
            }
            have += got;
        }
    } else if (have > want + want / 2 + 2) {
        /* shrank a lot: give back the tail */
        uint64_t keep = want + want / 4 + 1;
        while (have > keep && d->ext.n) {
            udf_extent_t *last = &d->ext.v[d->ext.n - 1];
            uint32_t nb = last->len / bs;
            uint32_t drop = (uint32_t)(have - keep < nb ? have - keep : nb);
            udf_vol_free(fs->vol, sp, last->loc.lbn + nb - drop, drop);
            last->len -= drop * bs;
            have -= drop;
            if (!last->len)
                d->ext.n--;
        }
    }
    if (d->inl && get16(d->raw, TAG_IDENT))     /* (an entry never recorded has nothing to lose) */
        d->dir_moved = true;
    d->inl = false;
    return fs_inode_reserve_ads(fs, d);
}

/* ------------------------------------------------------------------------- */
/* serialize                                                                 */
/* ------------------------------------------------------------------------- */

static size_t put_fid(uint8_t *f, uint8_t chars, udf_lbaddr_t icb, uint16_t ad_flags, uint32_t uniq,
                      uint16_t version, const uint8_t *iu, uint16_t iul, const uint8_t *name,
                      uint8_t nl, uint32_t loc, uint32_t bs, uint16_t tagver, uint16_t serial)
{
    size_t len = fid_size(iul, nl);
    memset(f, 0, len);
    put16(f, TAG_VERSION, tagver);
    put16(f, TAG_SERIAL, serial);
    put16(f, FID_VERSION, version ? version : 1);
    f[FID_CHARS] = chars;
    f[FID_NAME_LEN] = nl;
    put32(f, FID_ICB, bs);
    put32(f, FID_ICB + 4, icb.lbn);
    put16(f, FID_ICB + 8, icb.pref);
    put16(f, FID_ICB + 10, ad_flags);
    put32(f, FID_ICB + 12, uniq);
    put16(f, FID_IU_LEN, iul);
    if (iul)
        memcpy(f + FID_IU, iu, iul);
    if (nl)
        memcpy(f + FID_IU + iul, name, nl);
    udf_tag_make(f, TID_FID, tagver, loc, len - TAG_SIZE);
    return len;
}

/* Block (partition-relative) holding byte `off` of the directory stream. */
static uint32_t stream_lbn(const udf_fs_t *fs, const udf_inode_t *d, uint64_t off)
{
    if (d->inl)
        return d->icb.lbn;
    uint64_t pos = 0;
    for (uint32_t i = 0; i < d->ext.n; i++) {
        if (off < pos + d->ext.v[i].len)
            return d->ext.v[i].loc.lbn + (uint32_t)((off - pos) / fs->bs);
        pos += d->ext.v[i].len;
    }
    return 0;
}

int fs_dir_store(udf_fs_t *fs, udf_inode_t *d)
{
    uint64_t size = fs_dir_size(fs, d);
    uint32_t bs = fs->bs;
    uint64_t alloc = 0;
    for (uint32_t i = 0; i < d->ext.n; i++)
        alloc += d->ext.v[i].len;
    if (!d->inl && size > alloc)
        return -EINVAL;                         /* fs_dir_reserve was not called */
    uint8_t *buf = calloc(1, (d->inl ? size : alloc) + 1);
    if (!buf)
        return -ENOMEM;
    uint16_t tv = get16(d->raw, TAG_VERSION) ? get16(d->raw, TAG_VERSION) : 3;
    uint64_t o = 0;
    udf_inode_t *par = fs_iget_ino(fs, fs_ino_of(fs, d->parent));
    uint32_t puniq = par ? (uint32_t)par->uniq : 0;
    o += put_fid(buf + o, FIDC_DIRECTORY | FIDC_PARENT, d->parent, 0, puniq, 1, NULL, 0, NULL, 0,
                 stream_lbn(fs, d, o), bs, tv, fs->vol->serial);
    for (uint32_t i = 0; i < d->nents; i++) {
        udf_dirent_t *e = d->ents[i];
        uint8_t name[NAME_MAX_CS0 + 1];
        int nl = udf_utf8_to_cs0(e->name, name, NAME_MAX_CS0);
        if (nl < 0)
            nl = 0;
        o += put_fid(buf + o, e->chars, e->icb, e->ad_flags, e->uniq, e->version, e->iu, e->iu_len,
                     name, (uint8_t)nl, stream_lbn(fs, d, o), bs, tv, fs->vol->serial);
    }
    int err = 0;
    if (d->inl) {
        free(d->idata);
        d->idata = buf;
        d->size = size;
    } else {
        /* write only the blocks that hold the stream */
        uint64_t pos = 0;
        for (uint32_t i = 0; i < d->ext.n && pos < size && !err; i++) {
            uint32_t nb = d->ext.v[i].len / bs;
            uint64_t left = (size - pos + bs - 1) / bs;
            uint32_t n = left < nb ? (uint32_t)left : nb;
            err = udf_vol_write(fs->vol, d->ext.v[i].loc.pref, d->ext.v[i].loc.lbn, n, buf + pos,
                                d->dir_moved ? UDF_BC_DATA : UDF_BC_META);
            pos += (uint64_t)nb * bs;
        }
        free(buf);
        d->size = size;
    }
    if (!err)
        d->dir_dirty = d->dir_moved = false;
    return err;
}
