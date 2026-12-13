/*
 * relocate.c - Move file contents out of a damaged skip unit.
 *
 * When a write (or its read-back) fails, the volume discards the whole skip
 * unit around it (docs/DAMAGED_ZONES.md) and calls fs_relocate_unit: every
 * file is visited from the root; the parts of its contents inside the unit
 * are copied elsewhere, block by block, from the cache (pending writes) or
 * from the medium with one attempt per block. A block that cannot be read
 * is replaced by zeros and reported with the file's name and byte range.
 * The unit is recorded as damaged and its pending blocks dropped, so the
 * failed commit is retried with everything in the new places.
 *
 * Not handled yet (the unit is then kept and the write retried): file
 * entries and allocation extent descriptors inside the unit (UDF 2.01),
 * named streams of files.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs_internal.h"

typedef struct move {
    udf_inode_t *in;
    uint64_t     fblk;          /* first file block */
    uint32_t     n;
    uint32_t     lbn;           /* partition-relative, physical partition */
    uint8_t      type;          /* EXT_RECORDED or EXT_ALLOCATED */
    char        *path;
} move_t;

typedef struct walk {
    udf_fs_t   *fs;
    uint64_t    s, n;           /* the unit (medium blocks) */
    uint32_t    pstart;         /* physical partition start */
    move_t     *mv;
    size_t      nmv, cap;
    uint64_t   *seen;           /* inode numbers visited (open addressing, 0 = empty) */
    size_t      seen_cap, nseen;
    const char *unmovable;
} walk_t;

static bool seen_add(walk_t *w, uint64_t ino)
{
    if (w->nseen * 2 >= w->seen_cap) {
        size_t cap = w->seen_cap ? w->seen_cap * 2 : 1024;
        uint64_t *t = calloc(cap, sizeof(*t));
        if (!t)
            return false;
        for (size_t i = 0; i < w->seen_cap; i++)
            if (w->seen[i])
                for (size_t k = w->seen[i] * 0x9E3779B97F4A7C15ull % cap;; k = (k + 1) % cap)
                    if (!t[k]) {
                        t[k] = w->seen[i];
                        break;
                    }
        free(w->seen);
        w->seen = t;
        w->seen_cap = cap;
    }
    uint64_t key = ino + 1;
    for (size_t k = key * 0x9E3779B97F4A7C15ull % w->seen_cap;; k = (k + 1) % w->seen_cap) {
        if (w->seen[k] == key)
            return false;
        if (!w->seen[k]) {
            w->seen[k] = key;
            w->nseen++;
            return true;
        }
    }
}

static bool block_in(walk_t *w, udf_lbaddr_t a)
{
    uint64_t block;
    uint32_t contig;
    return !udf_vol_map(w->fs->vol, a.pref, a.lbn, &block, &contig) && block >= w->s && block < w->s + w->n;
}

static int collect(walk_t *w, udf_inode_t *in, const char *path)
{
    udf_fs_t *fs = w->fs;
    uint32_t bs = fs->bs;
    if (block_in(w, in->icb)) {
        w->unmovable = "a file entry";
        return 0;
    }
    for (uint32_t i = 0; i < in->aed.n; i++)
        if (block_in(w, in->aed.v[i].loc)) {
            w->unmovable = "an allocation extent descriptor";
            return 0;
        }
    if (in->inl)
        return 0;
    uint64_t fblk = 0;
    for (uint32_t i = 0; i < in->ext.n; fblk += in->ext.v[i].len / bs, i++) {
        const udf_extent_t *e = &in->ext.v[i];
        uint32_t nb = e->len / bs;
        if (e->type == EXT_UNALLOCATED || !nb)
            continue;
        if (e->loc.pref != (uint16_t)fs->vol->phys_pref) {
            /* in another partition (metadata): moved with it, if ever */
            for (uint32_t k = 0; k < nb; k++)
                if (block_in(w, (udf_lbaddr_t){ e->loc.lbn + k, e->loc.pref })) {
                    w->unmovable = "contents in the metadata partition";
                    return 0;
                }
            continue;
        }
        uint64_t a = (uint64_t)w->pstart + e->loc.lbn, b = a + nb;
        uint64_t lo = a > w->s ? a : w->s, hi = b < w->s + w->n ? b : w->s + w->n;
        if (lo >= hi)
            continue;
        if (w->nmv == w->cap) {
            size_t cap = w->cap ? w->cap * 2 : 16;
            move_t *t = realloc(w->mv, cap * sizeof(*t));
            if (!t)
                return -ENOMEM;
            w->mv = t;
            w->cap = cap;
        }
        w->mv[w->nmv++] = (move_t){ in, fblk + (lo - a), (uint32_t)(hi - lo), (uint32_t)(lo - w->pstart), e->type,
                                    strdup(path) };
    }
    return 0;
}

/* Visit dir and everything under it (iteratively: deep trees, small stack). */
static int walk_tree(walk_t *w, udf_inode_t *root)
{
    typedef struct { udf_lbaddr_t icb; char *path; } item_t;
    size_t n = 0, cap = 64;
    item_t *st = malloc(cap * sizeof(*st));
    if (!st)
        return -ENOMEM;
    st[n++] = (item_t){ root->icb, strdup("") };
    int err = 0;
    while (n && !err && !w->unmovable) {
        item_t it = st[--n];
        udf_inode_t *in;
        if ((err = fs_iget(w->fs, it.icb, &in)) < 0) {
            fprintf(stderr, "udf: cannot read the file entry of /%s while moving a damaged area\n", it.path);
            free(it.path);
            break;
        }
        if (!seen_add(w, in->ino)) {
            free(it.path);
            continue;
        }
        err = collect(w, in, it.path);
        if (!err && in->ftype == FT_DIR && !w->unmovable) {
            if ((err = fs_dir_load(w->fs, in)) < 0) {
                free(it.path);
                break;
            }
            for (uint32_t i = 0; i < in->nents && !err; i++) {
                udf_dirent_t *d = in->ents[i];
                if (!d)
                    continue;
                if (n == cap) {
                    item_t *t = realloc(st, (cap *= 2) * sizeof(*st));
                    if (!t) {
                        err = -ENOMEM;
                        break;
                    }
                    st = t;
                }
                size_t l = strlen(it.path) + strlen(d->name) + 2;
                char *p = malloc(l);
                if (!p) {
                    err = -ENOMEM;
                    break;
                }
                snprintf(p, l, "%s%s%s", it.path, *it.path ? "/" : "", d->name);
                st[n++] = (item_t){ d->icb, p };
            }
        }
        free(it.path);
    }
    while (n)
        free(st[--n].path);
    free(st);
    return err;
}

/* Point file blocks [fblk, fblk+n) of `in` at lbn.. (same type), splitting extents. */
int fs_remap(udf_fs_t *fs, udf_inode_t *in, uint64_t fblk, uint32_t n, uint32_t lbn)
{
    uint32_t bs = fs->bs;
    uint64_t pos = 0;
    for (uint32_t i = 0; i < in->ext.n; i++) {
        uint32_t nb = in->ext.v[i].len / bs;
        if (fblk >= pos + nb) {
            pos += nb;
            continue;
        }
        uint32_t bo = (uint32_t)(fblk - pos);
        if (bo + n > nb)
            return -ERANGE;             /* a move never crosses extents */
        udf_extent_t before = in->ext.v[i], mid = before, after = before;
        before.len = bo * bs;
        mid.loc.lbn = lbn;
        mid.len = n * bs;
        after.loc.lbn += bo + n;
        after.len = (nb - bo - n) * bs;
        int err = 0;
        uint32_t at = i;
        if (before.len) {
            in->ext.v[at] = before;
            err = fs_ext_insert(&in->ext, ++at, mid);
        } else {
            in->ext.v[at] = mid;
        }
        if (!err && after.len)
            err = fs_ext_insert(&in->ext, at + 1, after);
        return err;
    }
    return -ERANGE;
}

static int do_move(udf_fs_t *fs, move_t *m, uint8_t *b, uint64_t *lost)
{
    udf_vol_t *vol = fs->vol;
    uint32_t bs = fs->bs, done = 0;
    uint16_t pref = (uint16_t)vol->phys_pref;
    const udf_part_t *p = &vol->parts[vol->pmaps[vol->phys_pref].part];
    while (done < m->n) {
        uint32_t lbn, got;
        int err = udf_vol_alloc(vol, UDF_SPACE_DATA, m->n - done, UINT32_MAX, &lbn, &got);
        if (err)
            return err;
        if (m->type == EXT_RECORDED) {
            uint64_t bad_from = UINT64_MAX;
            for (uint32_t k = 0; k <= got; k++) {
                bool bad = false;
                if (k < got) {
                    uint64_t old = (uint64_t)p->start + m->lbn + done + k;
                    if (udf_bc_rescue_read(vol->bc, old, b) < 0) {
                        memset(b, 0, bs);
                        bad = true;
                        (*lost)++;
                    }
                    if ((err = udf_vol_write(vol, pref, lbn + k, 1, b, UDF_BC_DATA)) < 0)
                        return err;
                }
                uint64_t off = (m->fblk + done + k) * bs;
                if (bad && bad_from == UINT64_MAX)
                    bad_from = off;
                if (!bad && bad_from != UINT64_MAX) {
                    fprintf(stderr, "udf: damaged file: /%s, bytes %llu-%llu unreadable (zeros now)\n", m->path,
                            (unsigned long long)bad_from, (unsigned long long)off - 1);
                    bad_from = UINT64_MAX;
                }
            }
        }
        if ((err = fs_remap(fs, m->in, m->fblk + done, got, lbn)) < 0)
            return err;
        done += got;
    }
    fs_mark_dirty(fs, m->in);
    return fs_inode_reserve_ads(fs, m->in);     /* an extent split in three may need another block of them */
}

int fs_relocate_unit(udf_vol_t *vol, void *arg, uint64_t start, uint32_t len)
{
    udf_fs_t *fs = arg;
    walk_t w = { .fs = fs, .s = start, .n = len,
                 .pstart = vol->parts[vol->pmaps[vol->phys_pref].part].start };
    int err = walk_tree(&w, fs->root);
    if (!err && w.unmovable) {
        fprintf(stderr, "udf: the damaged area holds %s\n", w.unmovable);
        err = -ENOTSUP;
    }
    uint64_t lost = 0;
    uint8_t *b = err ? NULL : malloc(fs->bs);
    if (!err && !b)
        err = -ENOMEM;
    /* from here the area is set aside: nothing new goes there */
    if (!err)
        err = udf_vol_add_damaged(vol, start, len);
    for (size_t i = 0; i < w.nmv && !err; i++)
        err = do_move(fs, &w.mv[i], b, &lost);
    if (!err) {
        udf_bc_discard(vol->bc, start, len);
        if (w.nmv)
            fprintf(stderr, "udf: %zu file part(s) moved out of the damaged area%s\n", w.nmv,
                    lost ? ", some blocks lost (see above)" : "");
    }
    free(b);
    for (size_t i = 0; i < w.nmv; i++)
        free(w.mv[i].path);
    free(w.mv);
    free(w.seen);
    return err;
}
