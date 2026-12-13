/*
 * file.c - File contents: read, write, truncate
 *
 * Small files live inside their file entry; larger ones are a list of
 * extents (lengths in whole blocks in RAM). Writes allocate blocks next to
 * the previous extent so files stay contiguous, fill holes where they land,
 * and go straight into the block cache: a block written for the first time
 * is never read from the medium. Reads collect the block runs under the
 * file system lock and drop it while waiting for the medium.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "fs_internal.h"

#define READ_CHUNK (1u << 20)

static udf_space_t space_of(const udf_fs_t *fs, uint16_t pref)
{
    return udf_vol_space_of(fs->vol, pref);
}

static uint32_t max_ext_blocks(const udf_fs_t *fs) { return EXT_LEN_MASK / fs->bs; }

static uint64_t total_blocks(const udf_fs_t *fs, const udf_inode_t *in)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < in->ext.n; i++)
        n += in->ext.v[i].len / fs->bs;
    return n;
}

int fs_ext_insert(udf_extlist_t *l, uint32_t at, udf_extent_t e)
{
    int err = udf_extlist_push(l, e);
    if (err)
        return err;
    memmove(&l->v[at + 1], &l->v[at], (l->n - 1 - at) * sizeof(*l->v));
    l->v[at] = e;
    return 0;
}

/* Append a run of blocks (or a hole when type is EXT_UNALLOCATED). */
static int ext_append(udf_fs_t *fs, udf_inode_t *in, uint8_t type, uint32_t lbn, uint64_t count)
{
    uint32_t bs = fs->bs;
    while (count) {
        udf_extent_t *last = in->ext.n ? &in->ext.v[in->ext.n - 1] : NULL;
        uint32_t room = last ? max_ext_blocks(fs) - last->len / bs : 0;
        if (last && type != EXT_UNALLOCATED) {
            /* an extent must stay contiguous on the medium (metadata partition) */
            uint32_t c = udf_vol_contig(fs->vol, last->loc.pref, last->loc.lbn);
            uint32_t have = last->len / bs;
            if (c != UINT32_MAX)
                room = c > have ? (c - have < room ? c - have : room) : 0;
        }
        if (last && last->type == type && room &&
            (type == EXT_UNALLOCATED || last->loc.lbn + last->len / bs == lbn)) {
            uint32_t n = count < room ? (uint32_t)count : room;
            last->len += n * bs;
            count -= n;
            if (type != EXT_UNALLOCATED)
                lbn += n;
            continue;
        }
        uint32_t n = count < max_ext_blocks(fs) ? (uint32_t)count : max_ext_blocks(fs);
        udf_extent_t e = { n * bs, type, { type == EXT_UNALLOCATED ? 0 : lbn, in->data_pref } };
        int err = udf_extlist_push(&in->ext, e);
        if (err)
            return err;
        count -= n;
        if (type != EXT_UNALLOCATED)
            lbn += n;
    }
    return 0;
}

/* One extent of ext.v[i] and the next one when that continues it: a file whose
 * size was set first (what Windows does) is filled piece by piece. */
static void ext_join(udf_fs_t *fs, udf_inode_t *in, uint32_t i)
{
    if (i + 1 >= in->ext.n)
        return;
    udf_extent_t *a = &in->ext.v[i], *b = a + 1;
    uint32_t na = a->len / fs->bs, nb = b->len / fs->bs;
    if (a->type != b->type || nb > max_ext_blocks(fs) || na > max_ext_blocks(fs) - nb)
        return;
    if (a->type != EXT_UNALLOCATED) {
        if (a->loc.pref != b->loc.pref || a->loc.lbn + na != b->loc.lbn)
            return;
        /* an extent must stay contiguous on the medium (metadata partition) */
        uint32_t c = udf_vol_contig(fs->vol, a->loc.pref, a->loc.lbn);
        if (c != UINT32_MAX && c < na + nb)
            return;
    }
    a->len += b->len;
    memmove(b, b + 1, (in->ext.n - i - 2) * sizeof(*b));
    in->ext.n--;
}

/* Where block `idx` of the file is: extent index and block offset inside it. */
static int find_block(const udf_fs_t *fs, const udf_inode_t *in, uint64_t idx, uint32_t *ei, uint32_t *bo)
{
    uint64_t pos = 0;
    for (uint32_t i = 0; i < in->ext.n; i++) {
        uint64_t nb = in->ext.v[i].len / fs->bs;
        if (idx < pos + nb) {
            *ei = i;
            *bo = (uint32_t)(idx - pos);
            return 0;
        }
        pos += nb;
    }
    return -ERANGE;
}

/* File block ranges allocated by the current write: their old contents are
 * undefined, so partial writes into them start from zeros, not the medium. */
typedef struct fresh {
    uint64_t (*r)[2];               /* [from, to) block ranges */
    unsigned n, cap;
    bool     nomem;
} fresh_t;

static void fresh_add(fresh_t *f, uint64_t from, uint64_t to)
{
    if (f->n && f->r[f->n - 1][1] == from) {
        f->r[f->n - 1][1] = to;
        return;
    }
    if (f->n == f->cap) {
        unsigned cap = f->cap ? f->cap * 2 : 8;
        uint64_t (*nr)[2] = realloc(f->r, cap * sizeof(*nr));
        if (!nr) {
            f->nomem = true;
            return;
        }
        f->r = nr;
        f->cap = cap;
    }
    f->r[f->n][0] = from;
    f->r[f->n++][1] = to;
}

static bool fresh_has(const fresh_t *f, uint64_t idx)
{
    for (unsigned i = 0; i < f->n; i++)
        if (idx >= f->r[i][0] && idx < f->r[i][1])
            return true;
    return false;
}

/* Make sure blocks [first, first+count) of the file are allocated. */
static int alloc_range(udf_fs_t *fs, udf_inode_t *in, uint64_t first, uint64_t count, fresh_t *fr)
{
    uint32_t bs = fs->bs;
    uint64_t T = total_blocks(fs, in);
    udf_space_t sp = space_of(fs, in->data_pref);
    if (first > T) {
        int err = ext_append(fs, in, EXT_UNALLOCATED, 0, first - T);
        if (err)
            return err;
        T = first;
    }
    uint64_t idx = first, end = first + count;
    while (idx < end) {
        if (idx >= T) {
            /* append at the end, contiguous with the last run if possible */
            uint32_t goal = UINT32_MAX;
            for (uint32_t i = in->ext.n; i-- > 0;)
                if (in->ext.v[i].type != EXT_UNALLOCATED) {
                    goal = in->ext.v[i].loc.lbn + in->ext.v[i].len / bs;
                    break;
                }
            uint64_t want = end - idx;
            if (sp == UDF_SPACE_DATA) {
                /* the relocation reserve stays free (udf_vol_reserve) */
                uint64_t room = udf_vol_data_avail(fs->vol);
                if (!room)
                    return -ENOSPC;
                if (want > room)
                    want = room;
            }
            uint32_t lbn, got;
            int err = udf_vol_alloc(fs->vol, sp, want > 0x40000000u ? 0x40000000u : (uint32_t)want,
                                    goal, &lbn, &got);
            if (err)
                return err;
            if ((err = ext_append(fs, in, EXT_RECORDED, lbn, got))) {
                udf_vol_free(fs->vol, sp, lbn, got);
                return err;
            }
            fresh_add(fr, idx, idx + got);
            idx += got;
            T += got;
            continue;
        }
        uint32_t ei, bo;
        if (find_block(fs, in, idx, &ei, &bo))
            return -EIO;
        udf_extent_t *e = &in->ext.v[ei];
        uint32_t nb = e->len / bs;
        if (e->type != EXT_UNALLOCATED && udf_vol_immutable(fs->vol, e->loc.pref, e->loc.lbn + bo)) {
            /* write-once medium, block already committed: the written part
             * moves to new blocks (copy on write) */
            uint32_t n = (uint32_t)(end - idx < nb - bo ? end - idx : nb - bo);
            uint32_t imm = fs->vol->frozen_end - (e->loc.lbn + bo);
            if (n > imm)
                n = imm;
            uint32_t lbn, got;
            int err = udf_vol_alloc(fs->vol, sp, n, UINT32_MAX, &lbn, &got);
            if (err)
                return err;
            uint16_t pref = e->loc.pref;
            uint32_t old = e->loc.lbn + bo;
            if (e->type == EXT_RECORDED) {
                /* the first and last block may be written only in part */
                uint8_t *b = malloc(bs);
                if (!b)
                    return -ENOMEM;
                err = udf_vol_read(fs->vol, pref, old, 1, b);
                if (!err)
                    err = udf_vol_write(fs->vol, pref, lbn, 1, b, UDF_BC_DATA);
                if (!err && got > 1) {
                    err = udf_vol_read(fs->vol, pref, old + got - 1, 1, b);
                    if (!err)
                        err = udf_vol_write(fs->vol, pref, lbn + got - 1, 1, b, UDF_BC_DATA);
                }
                free(b);
                if (err)
                    return err;
            } else {
                fresh_add(fr, idx, idx + got);  /* allocated, never recorded: zeros */
            }
            udf_extent_t before = *e, mid = *e, after = *e;
            before.len = bo * bs;
            mid.loc.lbn = lbn;
            mid.len = got * bs;
            mid.type = EXT_RECORDED;
            after.loc.lbn += bo + got;
            after.len = (nb - bo - got) * bs;
            uint32_t at = ei;
            if (before.len) {
                in->ext.v[at] = before;
                err = fs_ext_insert(&in->ext, ++at, mid);
            } else {
                in->ext.v[at] = mid;
            }
            if (!err && after.len)
                err = fs_ext_insert(&in->ext, at + 1, after);
            if (err)
                return err;
            idx += got;
            continue;
        }
        if (e->type != EXT_UNALLOCATED) {
            if (e->type == EXT_ALLOCATED) {
                /* allocated but never recorded: reads as zeros until written */
                uint32_t n0 = (uint32_t)(end - idx < nb - bo ? end - idx : nb - bo);
                fresh_add(fr, idx, idx + n0);
                if (bo == 0 && nb <= end - idx) {
                    e->type = EXT_RECORDED;     /* will be written entirely below */
                    if (ei)
                        ext_join(fs, in, ei - 1);
                } else {
                    /* split so only the written blocks become recorded */
                    uint32_t n = (uint32_t)(end - idx < nb - bo ? end - idx : nb - bo);
                    udf_extent_t before = *e, mid = *e, after = *e;
                    before.len = bo * bs;
                    mid.loc.lbn += bo;
                    mid.len = n * bs;
                    mid.type = EXT_RECORDED;
                    after.loc.lbn += bo + n;
                    after.len = (nb - bo - n) * bs;
                    int err = 0;
                    uint32_t at = ei;
                    if (before.len) {
                        in->ext.v[at] = before;
                        err = fs_ext_insert(&in->ext, ++at, mid);
                    } else {
                        in->ext.v[at] = mid;
                    }
                    if (!err && after.len)
                        err = fs_ext_insert(&in->ext, at + 1, after);
                    if (err)
                        return err;
                    if (at)
                        ext_join(fs, in, at - 1);
                }
            }
            idx += nb - bo;
            continue;
        }
        /* inside a hole: allocate the part being written, split the hole */
        uint32_t n = (uint32_t)(end - idx < nb - bo ? end - idx : nb - bo);
        if (sp == UDF_SPACE_DATA) {
            uint64_t room = udf_vol_data_avail(fs->vol);
            if (!room)
                return -ENOSPC;
            if (n > room)
                n = (uint32_t)room;
        }
        uint32_t lbn, got;
        uint32_t goal = UINT32_MAX;
        if (ei > 0 && in->ext.v[ei - 1].type != EXT_UNALLOCATED && bo == 0)
            goal = in->ext.v[ei - 1].loc.lbn + in->ext.v[ei - 1].len / bs;
        int err = udf_vol_alloc(fs->vol, sp, n, goal, &lbn, &got);
        if (err)
            return err;
        udf_extent_t before = { bo * bs, EXT_UNALLOCATED, { 0, in->data_pref } };
        udf_extent_t mid = { got * bs, EXT_RECORDED, { lbn, in->data_pref } };
        udf_extent_t after = { (nb - bo - got) * bs, EXT_UNALLOCATED, { 0, in->data_pref } };
        uint32_t at = ei;
        if (before.len) {
            in->ext.v[at] = before;
            err = fs_ext_insert(&in->ext, ++at, mid);
        } else {
            in->ext.v[at] = mid;
        }
        if (!err && after.len)
            err = fs_ext_insert(&in->ext, at + 1, after);
        if (err) {
            udf_vol_free(fs->vol, sp, lbn, got);
            return err;
        }
        ext_join(fs, in, at);
        if (at)
            ext_join(fs, in, at - 1);
        fresh_add(fr, idx, idx + got);
        idx += got;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* read                                                                      */
/* ------------------------------------------------------------------------- */

typedef struct seg {
    uint64_t boff;                  /* offset in the caller's buffer */
    uint32_t len, inoff;            /* bytes; offset inside the first block */
    uint32_t lbn;
    uint16_t pref;
    bool     zero;
} seg_t;

static ssize_t do_read(udf_fs_t *fs, udf_inode_t *in, uint8_t *buf, size_t size, uint64_t off, bool unlock)
{
    if (off >= in->size)
        return 0;
    if (size > in->size - off)
        size = (size_t)(in->size - off);
    if (in->inl) {
        memcpy(buf, in->idata + off, size);
        return (ssize_t)size;
    }
    uint32_t bs = fs->bs;
    seg_t *segs = NULL;
    size_t nseg = 0, cap = 0;
    uint64_t pos = 0, done = 0;
    for (uint32_t i = 0; i < in->ext.n && done < size; i++) {
        const udf_extent_t *e = &in->ext.v[i];
        uint64_t estart = pos, eend = pos + e->len;
        pos = eend;
        if (off + done >= eend)
            continue;
        uint64_t from = off + done, take = eend - from;
        if (take > size - done)
            take = size - done;
        if (nseg == cap) {
            cap = cap ? cap * 2 : 16;
            seg_t *ns = realloc(segs, cap * sizeof(*ns));
            if (!ns) {
                free(segs);
                return -ENOMEM;
            }
            segs = ns;
        }
        uint64_t rel = from - estart;
        segs[nseg++] = (seg_t){ done, (uint32_t)take, (uint32_t)(rel % bs), e->loc.lbn + (uint32_t)(rel / bs),
                                e->loc.pref, e->type != EXT_RECORDED };
        done += take;
    }
    if (done < size)
        memset(buf + done, 0, size - done);     /* extents shorter than the size: zeros */
    /* the read reaches the end of the file: its stream of reads is done
     * (read turns: the drive is free for others at once) */
    uint64_t file_end = 0;
    if (off + size >= in->size && nseg && !segs[nseg - 1].zero) {
        const seg_t *g = &segs[nseg - 1];
        uint64_t block;
        uint32_t contig;
        if (!udf_vol_map(fs->vol, g->pref, g->lbn + (g->inoff + g->len - 1) / bs, &block, &contig))
            file_end = block + 1;
    }

    if (unlock)
        pthread_mutex_unlock(&fs->vol->fs_lock);
    int err = 0;
    uint8_t *tmp = NULL;
    for (size_t s = 0; s < nseg && !err; s++) {
        seg_t *g = &segs[s];
        if (g->zero) {
            memset(buf + g->boff, 0, g->len);
            continue;
        }
        uint32_t lbn = g->lbn, inoff = g->inoff;
        uint64_t left = g->len, bo = g->boff;
        while (left && !err) {
            if (inoff == 0 && left >= bs) {
                uint64_t nb = left / bs;
                if (nb > READ_CHUNK / bs)
                    nb = READ_CHUNK / bs;
                err = udf_vol_read(fs->vol, g->pref, lbn, (uint32_t)nb, buf + bo);
                lbn += (uint32_t)nb;
                bo += nb * bs;
                left -= nb * bs;
            } else {
                if (!tmp && !(tmp = malloc(bs))) {
                    err = -ENOMEM;
                    break;
                }
                err = udf_vol_read(fs->vol, g->pref, lbn, 1, tmp);
                uint32_t n = bs - inoff < left ? bs - inoff : (uint32_t)left;
                memcpy(buf + bo, tmp + inoff, n);
                lbn++;
                bo += n;
                left -= n;
                inoff = 0;
            }
        }
    }
    free(tmp);
    if (!err && file_end && fs->vol->bc)
        udf_bc_stream_end(fs->vol->bc, file_end);
    if (unlock)
        pthread_mutex_lock(&fs->vol->fs_lock);
    free(segs);
    return err ? err : (ssize_t)size;
}

ssize_t fs_file_read(udf_fs_t *fs, udf_inode_t *in, void *buf, size_t size, uint64_t off)
{
    return do_read(fs, in, buf, size, off, false);
}

/* Used by udf_fs_read: drops the lock while reading the medium. The inode
 * must be pinned (open) by the caller. */
ssize_t fs_file_read_unlocked(udf_fs_t *fs, udf_inode_t *in, void *buf, size_t size, uint64_t off)
{
    return do_read(fs, in, buf, size, off, true);
}

/* ------------------------------------------------------------------------- */
/* write                                                                     */
/* ------------------------------------------------------------------------- */

static int to_extents(udf_fs_t *fs, udf_inode_t *in);

static void touch_data(udf_inode_t *in)
{
    fs_now(&in->mtime);
    in->ctime = in->mtime;
}

/* Write into blocks already mapped; partial writes to fresh blocks start
 * from zeros (UDF_BC_F_NEW) instead of reading the medium. */
static int write_mapped(udf_fs_t *fs, udf_inode_t *in, const uint8_t *buf, size_t size, uint64_t off,
                        const fresh_t *fr)
{
    uint32_t bs = fs->bs;
    uint64_t done = 0;
    while (done < size) {
        uint64_t pos = off + done, idx = pos / bs;
        uint32_t ei, bo;
        if (find_block(fs, in, idx, &ei, &bo))
            return -EIO;
        const udf_extent_t *e = &in->ext.v[ei];
        uint32_t nb = e->len / bs - bo;
        uint32_t inoff = (uint32_t)(pos % bs);
        uint64_t span = (uint64_t)nb * bs - inoff;
        if (span > size - done)
            span = size - done;
        uint32_t lbn = e->loc.lbn + bo;
        int err = 0;
        /* head partial block */
        if (inoff || span < bs) {
            uint32_t n = bs - inoff < span ? bs - inoff : (uint32_t)span;
            unsigned flags = fresh_has(fr, idx) ? UDF_BC_F_NEW : 0;
            err = udf_vol_write_partial(fs->vol, e->loc.pref, lbn, inoff, n, buf + done, UDF_BC_DATA, flags);
            done += n;
            span -= n;
            lbn++;
            idx++;
        }
        /* whole blocks */
        if (!err && span >= bs) {
            uint32_t n = (uint32_t)(span / bs);
            err = udf_vol_write(fs->vol, e->loc.pref, lbn, n, buf + done, UDF_BC_DATA);
            done += (uint64_t)n * bs;
            span -= (uint64_t)n * bs;
            lbn += n;
            idx += n;
        }
        /* tail partial block */
        if (!err && span) {
            unsigned flags = fresh_has(fr, idx) ? UDF_BC_F_NEW : 0;
            err = udf_vol_write_partial(fs->vol, e->loc.pref, lbn, 0, (uint32_t)span, buf + done,
                                        UDF_BC_DATA, flags);
            done += span;
        }
        if (err)
            return err;
    }
    return 0;
}

ssize_t fs_file_write(udf_fs_t *fs, udf_inode_t *in, const void *vbuf, size_t size, uint64_t off)
{
    const uint8_t *buf = vbuf;
    uint32_t bs = fs->bs;
    if (size == 0)
        return 0;
    if (off + size < off || off + size > (1ull << 50))
        return -EFBIG;
    int err;
    if (in->inl) {
        if (off + size <= fs_inline_cap(fs, in)) {
            uint64_t end = off + size;
            if (end > in->size) {
                uint8_t *n = realloc(in->idata, end);
                if (!n)
                    return -ENOMEM;
                memset(n + in->size, 0, end - in->size);
                in->idata = n;
                in->size = end;
            }
            memcpy(in->idata + off, buf, size);
            touch_data(in);
            fs_mark_dirty(fs, in);
            return (ssize_t)size;
        }
        if ((err = to_extents(fs, in)))
            return err;
    }

    uint64_t first = off / bs, last = (off + size - 1) / bs;
    fresh_t fr = { 0 };
    size_t can = 0;
    err = alloc_range(fs, in, first, last - first + 1, &fr);
    if (fr.nomem)
        err = -ENOMEM;
    if (!err) {
        can = size;
    } else if (err == -ENOSPC) {
        /* write what fits: up to the first block that could not be allocated */
        uint64_t have = total_blocks(fs, in);
        uint64_t limit = have > first ? have * bs : off;
        can = (size_t)(limit - off < size ? limit - off : size);
        for (uint64_t b = first; b * bs < off + can; b++) {
            uint32_t ei, bo;
            if (find_block(fs, in, b, &ei, &bo) || in->ext.v[ei].type == EXT_UNALLOCATED) {
                can = (size_t)(b * bs > off ? b * bs - off : 0);
                break;
            }
        }
        if (can)
            err = 0;
    }
    if (!err && (err = write_mapped(fs, in, buf, can, off, &fr)))
        can = 0;
    free(fr.r);
    if (can && off + can > in->size)
        in->size = off + can;
    if (can)
        touch_data(in);
    /* the extent list may have changed even on failure: keep descriptors in step */
    int e2 = fs_inode_reserve_ads(fs, in);
    fs_mark_dirty(fs, in);
    if (err)
        return err;
    if (e2)
        return e2;
    return (ssize_t)can;
}

/* Move embedded contents out to blocks. */
static int to_extents(udf_fs_t *fs, udf_inode_t *in)
{
    uint8_t *old = in->idata;
    uint64_t osize = in->size;
    in->idata = NULL;
    in->inl = false;
    in->size = 0;
    in->ext.n = 0;
    if (osize) {
        ssize_t n = fs_file_write(fs, in, old, osize, 0);
        if (n < 0 || (uint64_t)n != osize) {
            fs_inode_free_all_data(fs, in);
            in->inl = true;
            in->idata = old;
            in->size = osize;
            return n < 0 ? (int)n : -ENOSPC;
        }
    }
    free(old);
    return 0;
}

/* Free every data block (used when undoing a failed conversion). */
void fs_inode_free_all_data(udf_fs_t *fs, udf_inode_t *in)
{
    for (uint32_t i = 0; i < in->ext.n; i++) {
        udf_extent_t *e = &in->ext.v[i];
        if (e->type != EXT_UNALLOCATED)
            udf_vol_free(fs->vol, space_of(fs, e->loc.pref), e->loc.lbn, e->len / fs->bs);
    }
    in->ext.n = 0;
}

/* ------------------------------------------------------------------------- */
/* truncate                                                                  */
/* ------------------------------------------------------------------------- */

int fs_file_truncate(udf_fs_t *fs, udf_inode_t *in, uint64_t size)
{
    uint32_t bs = fs->bs;
    int err;
    if (size == in->size)
        return 0;
    if (size > (1ull << 50))
        return -EFBIG;
    if (in->inl) {
        if (size <= fs_inline_cap(fs, in)) {
            uint8_t *n = realloc(in->idata, size ? size : 1);
            if (!n)
                return -ENOMEM;
            if (size > in->size)
                memset(n + in->size, 0, size - in->size);
            in->idata = n;
            in->size = size;
            touch_data(in);
            fs_mark_dirty(fs, in);
            return 0;
        }
        if ((err = to_extents(fs, in)))
            return err;
    }
    uint64_t keep = (size + bs - 1) / bs, T = total_blocks(fs, in);
    if (size < in->size) {
        /* free whole blocks past the end */
        uint64_t pos = 0;
        uint32_t i = 0;
        for (; i < in->ext.n; i++) {
            udf_extent_t *e = &in->ext.v[i];
            uint64_t nb = e->len / bs;
            if (pos + nb <= keep) {
                pos += nb;
                continue;
            }
            uint32_t k = (uint32_t)(keep > pos ? keep - pos : 0);
            if (e->type != EXT_UNALLOCATED)
                udf_vol_free(fs->vol, space_of(fs, e->loc.pref), e->loc.lbn + k, (uint32_t)nb - k);
            e->len = k * bs;
            pos += nb;
        }
        uint32_t n = 0;
        for (i = 0; i < in->ext.n; i++)
            if (in->ext.v[i].len)
                in->ext.v[n++] = in->ext.v[i];
        in->ext.n = n;
        /* zero the rest of the last block so a later extension reads zeros */
        if (size % bs && keep) {
            uint32_t ei, bo;
            if (!find_block(fs, in, keep - 1, &ei, &bo) && in->ext.v[ei].type == EXT_RECORDED &&
                udf_vol_immutable(fs->vol, in->ext.v[ei].loc.pref, in->ext.v[ei].loc.lbn + bo)) {
                /* write-once medium: move the last block first (copy on write) */
                fresh_t fr = { 0 };
                err = alloc_range(fs, in, keep - 1, 1, &fr);
                free(fr.r);
                if (err)
                    return err;
            }
            if (!find_block(fs, in, keep - 1, &ei, &bo) && in->ext.v[ei].type == EXT_RECORDED) {
                uint32_t from = (uint32_t)(size % bs);
                uint8_t *z = calloc(1, bs);
                if (!z)
                    return -ENOMEM;
                err = udf_vol_write_partial(fs->vol, in->ext.v[ei].loc.pref, in->ext.v[ei].loc.lbn + bo,
                                            from, bs - from, z, UDF_BC_DATA, 0);
                free(z);
                if (err)
                    return err;
            }
        }
    } else if (keep > T) {
        if ((err = ext_append(fs, in, EXT_UNALLOCATED, 0, keep - T)))
            return err;
    }
    in->size = size;
    touch_data(in);
    if ((err = fs_inode_reserve_ads(fs, in)))
        return err;
    fs_mark_dirty(fs, in);
    return 0;
}
