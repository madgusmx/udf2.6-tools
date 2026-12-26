/*
 * fs.c - The udf_fs.h API on top of the in-RAM model
 *
 * Every entry point takes the volume's fs_lock (the same lock the commit
 * snapshot takes), except writes, which first wait for room in the block
 * cache without holding it, and reads, which drop it while the medium works.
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

#define LOCK(fs)   pthread_mutex_lock(&(fs)->vol->fs_lock)
#define UNLOCK(fs) pthread_mutex_unlock(&(fs)->vol->fs_lock)

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

/* ------------------------------------------------------------------------- */
/* commit snapshot                                                           */
/* ------------------------------------------------------------------------- */

/* Called by the block cache's writer, with fs_lock held, before each commit. */
static void fs_snapshot(udf_vol_t *vol, void *arg)
{
    udf_fs_t *fs = arg;
    (void)vol;
    udf_inode_t *list = fs->dirty, *keep = NULL;
    fs->dirty = NULL;
    while (list) {
        udf_inode_t *in = list;
        list = in->dnext;
        in->on_dirty = false;
        int err = 0;
        if (in->links == 0 && in != fs->root) {
            /* unlinked but still open: nothing to record, freed on release */
        } else if (in->dirty || in->dir_dirty) {
            err = fs_inode_store(fs, in);
        }
        if (err) {
            fprintf(stderr, "udf: cannot record file entry %u:%u: %s (retrying at the next commit)\n",
                    in->icb.pref, in->icb.lbn, strerror(-err));
            in->on_dirty = true;
            in->dnext = keep;
            keep = in;
        }
    }
    /* re-queue failures and anything dirtied meanwhile */
    while (keep) {
        udf_inode_t *in = keep;
        keep = in->dnext;
        in->dnext = fs->dirty;
        fs->dirty = in;
    }
    /* drop clean, unreferenced inodes from RAM */
    for (uint32_t i = 0; i < fs->itab_size; i++)
        for (udf_inode_t *in = fs->itab[i], *n; in; in = n) {
            n = in->hnext;
            if (!in->on_dirty)
                fs_iput_maybe(fs, in);
        }
}

/* ------------------------------------------------------------------------- */
/* mount                                                                     */
/* ------------------------------------------------------------------------- */

/* The mounts udf_fs_monitor may look at: another thread asks at any moment,
 * also while the last commit and the closing of the session run. */
static pthread_mutex_t live_mu = PTHREAD_MUTEX_INITIALIZER;
static udf_fs_t *live;

static void live_add(udf_fs_t *fs)
{
    pthread_mutex_lock(&live_mu);
    fs->live_next = live;
    live = fs;
    pthread_mutex_unlock(&live_mu);
}

static void live_remove(udf_fs_t *fs)
{
    pthread_mutex_lock(&live_mu);
    for (udf_fs_t **p = &live; *p; p = &(*p)->live_next)
        if (*p == fs) {
            *p = fs->live_next;
            break;
        }
    pthread_mutex_unlock(&live_mu);
}

int fs_attach(udf_vol_t *vol, uid_t uid, gid_t gid, udf_fs_t **out)
{
    udf_fs_t *fs = calloc(1, sizeof(*fs));
    if (!fs || !(fs->itab = calloc(1024, sizeof(*fs->itab)))) {
        free(fs);
        *out = NULL;
        return -ENOMEM;
    }
    fs->vol = vol;
    fs->itab_size = 1024;
    fs->rw = vol->rw;
    fs->bs = vol->bs;
    fs->uid = uid;
    fs->gid = gid;
    fs->file_pref = (uint16_t)vol->file_pref;
    fs->data_pref = (uint16_t)vol->phys_pref;
    fs->use_efe = vol->domain_rev >= 0x0250;
    *out = fs;

    int err = fs_iget(fs, vol->root, &fs->root);
    if (!err && fs->root->ftype != FT_DIR)
        err = -ENOTDIR;
    if (!err)
        err = fs_dir_load(fs, fs->root);
    if (!err) {
        fs->root->nlookup = 1;                  /* pinned */
        vol->fs_snapshot = fs_snapshot;
        vol->fs_snapshot_arg = fs;
        vol->fs_relocate = fs_relocate_unit;
    } else {
        fprintf(stderr, "udf: cannot read the root directory: %s\n", strerror(-err));
    }
    live_add(fs);
    return err;
}

int udf_fs_mount(const char *path, const udf_fs_options_t *opt, udf_fs_t **out)
{
    udf_fs_options_t defaults = { .uid = 0, .gid = 0 };
    if (!opt)
        opt = &defaults;
    udf_vol_options_t vo = { .read_only = opt->read_only, .force = opt->force, .close_disc = opt->close_disc,
                            .cache = opt->cache };
    udf_vol_t *vol;
    int err = udf_vol_open(path, &vo, &vol);
    if (err)
        return err;
    udf_fs_t *fs;
    pthread_mutex_lock(&vol->fs_lock);
    err = fs_attach(vol, opt->uid, opt->gid, &fs);
    pthread_mutex_unlock(&vol->fs_lock);
    if (err) {
        if (fs)
            udf_fs_unmount(fs);
        else
            udf_vol_close(vol);
        return err;
    }
    *out = fs;
    return 0;
}

void udf_fs_set_wait_medium(udf_fs_t *fs, unsigned seconds)
{
    fs->vol->dev.wait_medium_s = seconds;
}

void udf_fs_stop_waiting(udf_fs_t *fs)
{
    udf_dev_stop_waiting(&fs->vol->dev);
}

int udf_fs_unmount(udf_fs_t *fs)
{
    if (!fs)
        return 0;
    int err = udf_vol_finish(fs->vol);          /* final commit runs fs_snapshot */
    live_remove(fs);                            /* udf26top watched until here */
    udf_vol_close(fs->vol);
    for (uint32_t i = 0; i < fs->itab_size; i++)
        for (udf_inode_t *in = fs->itab[i], *n; in; in = n) {
            n = in->hnext;
            free(in->raw);
            free(in->idata);
            udf_extlist_free(&in->ext);
            udf_extlist_free(&in->aed);
            fs_dir_free_ents(in);
            free(in);
        }
    free(fs->itab);
    free(fs);
    return err;
}

bool udf_fs_writable(const udf_fs_t *fs) { return fs->rw; }

bool udf_fs_can_close(const udf_fs_t *fs)
{
    const udf_vol_t *v = fs->vol;
    return fs->rw && v->dev.have_mmc && (v->dev.seq_grow || v->dev.write_once);
}

bool udf_fs_unclean(const udf_fs_t *fs)
{
    return !fs->rw && fs->vol->lvid_open;
}

void udf_fs_close_at_unmount(udf_fs_t *fs, bool on)
{
    fs->vol->close_disc = on;
}
uint32_t udf_fs_block_size(const udf_fs_t *fs) { return fs->bs; }

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static int get_dir(udf_fs_t *fs, uint64_t ino, udf_inode_t **out)
{
    udf_inode_t *d = fs_iget_ino(fs, ino);
    if (!d)
        return -ESTALE;
    if (d->ftype != FT_DIR)
        return -ENOTDIR;
    int err = fs_dir_load(fs, d);
    if (!err)
        *out = d;
    return err;
}

static int lookup_child(udf_fs_t *fs, udf_inode_t *d, const char *name, udf_inode_t **out)
{
    udf_dirent_t *e = fs_dir_find(d, name);
    if (!e)
        return -ENOENT;
    int err = fs_iget(fs, e->icb, out);
    if (!err)
        e->ftype = (*out)->ftype;               /* remembered for readdir */
    return err;
}

static void touch_meta(udf_inode_t *in) { fs_now(&in->ctime); }

static int symlink_decode(const uint8_t *p, size_t len, char *out, size_t cap);

/*
 * fs_stat plus what needs more than the file entry: a directory with
 * pending changes reports the size its FID stream will have, and a symbolic
 * link the length of its target (as POSIX expects), not of its components.
 */
static void stat_of(udf_fs_t *fs, udf_inode_t *in, udf_stat_t *st)
{
    fs_stat(fs, in, st);
    if (in->ftype == FT_DIR && in->loaded && in->dir_dirty) {
        st->st_size = (off_t)fs_dir_size(fs, in);
    } else if (in->ftype == FT_SYMLINK && in->size <= 65536) {
        uint8_t *data;
        char *buf = malloc(65536 * 3 + 1);
        if (buf && !fs_read_contents(fs, in, &data)) {
            int n = symlink_decode(data, in->size, buf, 65536 * 3 + 1);
            if (n >= 0)
                st->st_size = n;
            free(data);
        }
        free(buf);
    }
}

/* ------------------------------------------------------------------------- */
/* lookup / attributes                                                       */
/* ------------------------------------------------------------------------- */

int udf_fs_lookup(udf_fs_t *fs, uint64_t parent, const char *name, udf_stat_t *st)
{
    LOCK(fs);
    udf_inode_t *d, *in;
    int err = get_dir(fs, parent, &d);
    if (!err) {
        if (!strcmp(name, "."))
            in = d;
        else if (!strcmp(name, ".."))
            err = fs_iget(fs, d->parent, &in);
        else
            err = lookup_child(fs, d, name, &in);
    }
    if (!err) {
        in->nlookup++;
        stat_of(fs, in, st);
    }
    UNLOCK(fs);
    return err;
}

void udf_fs_forget(udf_fs_t *fs, uint64_t ino, uint64_t n)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in) {
        in->nlookup = in->nlookup > n ? in->nlookup - n : 0;
        if (in == fs->root && !in->nlookup)
            in->nlookup = 1;
        fs_iput_maybe(fs, in);
    }
    UNLOCK(fs);
}

int udf_fs_getattr(udf_fs_t *fs, uint64_t ino, udf_stat_t *st)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in)
        stat_of(fs, in, st);
    UNLOCK(fs);
    return in ? 0 : -ESTALE;
}

int udf_fs_setattr(udf_fs_t *fs, uint64_t ino, const udf_stat_t *a, int set, udf_stat_t *out)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    int err = 0;
    if (!in)
        err = -ESTALE;
    else if (!fs->rw)
        err = -EROFS;
    if (!err && (set & UDF_SET_SIZE)) {
        if (in->ftype == FT_DIR)
            err = -EISDIR;
        else if (in->ftype != FT_FILE)
            err = -EINVAL;
        else
            err = fs_file_truncate(fs, in, (uint64_t)a->st_size);
    }
    if (!err && (set & UDF_SET_MODE)) {
        in->perms = fs_perms_from_mode(a->st_mode);
        in->icbflags &= (uint16_t)~(0x40 | 0x80 | 0x100);
        if (a->st_mode & S_ISUID) in->icbflags |= 0x40;
        if (a->st_mode & S_ISGID) in->icbflags |= 0x80;
        if (a->st_mode & S_ISVTX) in->icbflags |= 0x100;
    }
    if (!err && (set & UDF_SET_UID))
        in->uid = a->st_uid;
    if (!err && (set & UDF_SET_GID))
        in->gid = a->st_gid;
    if (!err && (set & UDF_SET_ATIME))
        in->atime = UDF_ST_TIME(a, a);
    if (!err && (set & UDF_SET_ATIME_NOW))
        fs_now(&in->atime);
    if (!err && (set & UDF_SET_MTIME))
        in->mtime = UDF_ST_TIME(a, m);
    if (!err && (set & UDF_SET_MTIME_NOW))
        fs_now(&in->mtime);
    if (!err) {
        touch_meta(in);
        fs_mark_dirty(fs, in);
        if (out)
            stat_of(fs, in, out);
    }
    UNLOCK(fs);
    return err;
}

/* ------------------------------------------------------------------------- */
/* symbolic links: path components (4/14.16)                                 */
/* ------------------------------------------------------------------------- */

enum { PC_ROOT = 2, PC_PARENT = 3, PC_CURRENT = 4, PC_NAME = 5 };

static int symlink_encode(const char *target, uint8_t *out, size_t cap, size_t *len)
{
    size_t o = 0;
    if (target[0] == '/') {
        if (o + 4 > cap)
            return -ENAMETOOLONG;
        memset(out + o, 0, 4);
        out[o] = PC_ROOT;
        o += 4;
    }
    char *dup = strdup(target), *save = NULL;
    if (!dup)
        return -ENOMEM;
    for (char *t = strtok_r(dup, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
        if (o + 4 > cap) {
            free(dup);
            return -ENAMETOOLONG;
        }
        memset(out + o, 0, 4);
        if (!strcmp(t, ".")) {
            out[o] = PC_CURRENT;
        } else if (!strcmp(t, "..")) {
            out[o] = PC_PARENT;
        } else {
            uint8_t name[256];
            int n = udf_utf8_to_cs0(t, name, 255);
            if (n < 0 || o + 4 + (size_t)n > cap) {
                free(dup);
                return -ENAMETOOLONG;
            }
            out[o] = PC_NAME;
            out[o + 1] = (uint8_t)n;
            memcpy(out + o + 4, name, (size_t)n);
            o += (size_t)n;
        }
        o += 4;
    }
    free(dup);
    *len = o;
    return 0;
}

static int symlink_decode(const uint8_t *p, size_t len, char *out, size_t cap)
{
    size_t o = 0, i = 0;
    out[0] = 0;
    while (i + 4 <= len) {
        uint8_t type = p[i], l = p[i + 1];
        if (i + 4 + l > len)
            return -EIO;
        char comp[256 * 3 + 1];
        comp[0] = 0;
        switch (type) {
        case 1:                                 /* agreed-upon root: treat as "/" when empty */
            if (l)
                break;
            /* fall through */
        case PC_ROOT:
            if (cap < 2)
                return -ENAMETOOLONG;
            strcpy(out, "/");
            o = 1;
            i += 4 + l;
            continue;
        case PC_PARENT: strcpy(comp, ".."); break;
        case PC_CURRENT: strcpy(comp, "."); break;
        case PC_NAME:
            if (udf_cs0_to_utf8(p + i + 4, l, comp, sizeof(comp)) < 0)
                return -EIO;
            break;
        default:
            break;
        }
        i += 4 + l;
        if (!comp[0])
            continue;
        size_t cl = strlen(comp);
        if (o && out[o - 1] != '/') {
            if (o + 1 >= cap)
                return -ENAMETOOLONG;
            out[o++] = '/';
        }
        if (o + cl >= cap)
            return -ENAMETOOLONG;
        memcpy(out + o, comp, cl + 1);
        o += cl;
    }
    return (int)o;
}

int udf_fs_readlink(udf_fs_t *fs, uint64_t ino, char *buf, size_t size)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    int err = 0;
    uint8_t *data = NULL;
    if (!in)
        err = -ESTALE;
    else if (in->ftype != FT_SYMLINK)
        err = -EINVAL;
    else
        err = fs_read_contents(fs, in, &data);
    if (!err) {
        int n = symlink_decode(data, in->size, buf, size);
        err = n < 0 ? n : 0;
    }
    free(data);
    UNLOCK(fs);
    return err;
}

/* ------------------------------------------------------------------------- */
/* creating entries                                                          */
/* ------------------------------------------------------------------------- */

static int make_node(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                     uint8_t ftype, mode_t mode, udf_inode_t **out)
{
    if (!fs->rw)
        return -EROFS;
    udf_inode_t *d, *in;
    int err = get_dir(fs, parent, &d);
    if (err)
        return err;
    if (d->links == 0)
        return -ENOENT;                         /* directory being removed */
    if ((err = fs_name_check(name)))
        return err;
    if (fs_dir_find(d, name))
        return -EEXIST;
    if ((err = fs_inode_new(fs, d, ftype, ctx ? (uint32_t)ctx->uid : UINT32_MAX, ctx ? (uint32_t)ctx->gid : UINT32_MAX,
                            fs_perms_from_mode(mode), &in)))
        return err;
    if (mode & S_ISUID) in->icbflags |= 0x40;
    if (mode & S_ISGID) in->icbflags |= 0x80;
    if (mode & S_ISVTX) in->icbflags |= 0x100;
    in->links = 1;
    if ((err = fs_dir_add(fs, d, name, in))) {
        in->links = 0;
        fs_inode_free_all(fs, in);
        fs_inode_drop(fs, in);
        return err;
    }
    if (ftype == FT_DIR) {
        d->links++;                             /* the new directory's parent entry */
        fs_mark_dirty(fs, d);
    }
    in->nlookup = 1;
    *out = in;
    return 0;
}

int udf_fs_mknod(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                 mode_t mode, udf_stat_t *st)
{
    uint8_t ft;
    switch (mode & S_IFMT) {
    case 0:
    case S_IFREG:  ft = FT_FILE; break;
    case S_IFIFO:  ft = FT_FIFO; break;
    case S_IFSOCK: ft = FT_SOCKET; break;
    case S_IFDIR:  return udf_fs_mkdir(fs, ctx, parent, name, mode, st);
    default:       return -EPERM;               /* device nodes need EAs: not supported */
    }
    LOCK(fs);
    udf_inode_t *in;
    int err = make_node(fs, ctx, parent, name, ft, mode, &in);
    if (!err)
        stat_of(fs, in, st);
    UNLOCK(fs);
    return err;
}

int udf_fs_mkdir(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                 mode_t mode, udf_stat_t *st)
{
    LOCK(fs);
    udf_inode_t *in;
    int err = make_node(fs, ctx, parent, name, FT_DIR, mode, &in);
    if (!err)
        stat_of(fs, in, st);
    UNLOCK(fs);
    return err;
}

int udf_fs_symlink(udf_fs_t *fs, const udf_fs_ctx_t *ctx, uint64_t parent, const char *name,
                   const char *target, udf_stat_t *st)
{
    size_t cap = strlen(target) * 3 + 64, len;
    uint8_t *pc = malloc(cap);
    if (!pc)
        return -ENOMEM;
    int err = symlink_encode(target, pc, cap, &len);
    if (err) {
        free(pc);
        return err;
    }
    LOCK(fs);
    udf_inode_t *in;
    err = make_node(fs, ctx, parent, name, FT_SYMLINK, 0777, &in);
    if (!err && len) {
        ssize_t n = fs_file_write(fs, in, pc, len, 0);
        if (n < 0 || (size_t)n != len) {
            udf_inode_t *d = fs_iget_ino(fs, parent);
            fs_dir_remove(fs, d, name);
            in->links = 0;
            in->nlookup = 0;
            fs_iput_maybe(fs, in);
            err = n < 0 ? (int)n : -ENOSPC;
        }
    }
    if (!err)
        stat_of(fs, in, st);
    UNLOCK(fs);
    free(pc);
    return err;
}

int udf_fs_link(udf_fs_t *fs, uint64_t ino, uint64_t newparent, const char *newname, udf_stat_t *st)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino), *d;
    int err = !in ? -ESTALE : !fs->rw ? -EROFS : 0;
    if (!err && in->ftype == FT_DIR)
        err = -EPERM;
    if (!err && in->links >= 0xFFFF)
        err = -EMLINK;
    if (!err)
        err = get_dir(fs, newparent, &d);
    if (!err)
        err = fs_name_check(newname);
    if (!err && fs_dir_find(d, newname))
        err = -EEXIST;
    if (!err)
        err = fs_dir_add(fs, d, newname, in);
    if (!err) {
        in->links++;
        in->nlookup++;
        touch_meta(in);
        fs_mark_dirty(fs, in);
        stat_of(fs, in, st);
    }
    UNLOCK(fs);
    return err;
}

/* ------------------------------------------------------------------------- */
/* removing entries                                                          */
/* ------------------------------------------------------------------------- */

static int remove_entry(udf_fs_t *fs, udf_inode_t *d, const char *name, bool want_dir)
{
    udf_inode_t *in;
    int err = lookup_child(fs, d, name, &in);
    if (err)
        return err;
    if (want_dir) {
        if (in->ftype != FT_DIR)
            return -ENOTDIR;
        if ((err = fs_dir_load(fs, in)))
            return err;
        if (in->nents)
            return -ENOTEMPTY;
    } else if (in->ftype == FT_DIR) {
        return -EISDIR;
    }
    if ((err = fs_dir_remove(fs, d, name)))
        return err;
    if (want_dir) {
        in->links = 0;
        if (d->links > 1)
            d->links--;
        fs_mark_dirty(fs, d);
    } else if (in->links) {
        in->links--;
    }
    touch_meta(in);
    fs_mark_dirty(fs, in);
    fs_iput_maybe(fs, in);
    return 0;
}

int udf_fs_unlink(udf_fs_t *fs, uint64_t parent, const char *name)
{
    LOCK(fs);
    udf_inode_t *d;
    int err = !fs->rw ? -EROFS : get_dir(fs, parent, &d);
    if (!err)
        err = remove_entry(fs, d, name, false);
    UNLOCK(fs);
    return err;
}

int udf_fs_rmdir(udf_fs_t *fs, uint64_t parent, const char *name)
{
    LOCK(fs);
    udf_inode_t *d;
    int err = !fs->rw ? -EROFS : get_dir(fs, parent, &d);
    if (!err && (!strcmp(name, ".") || !strcmp(name, "..")))
        err = -EINVAL;
    if (!err)
        err = remove_entry(fs, d, name, true);
    UNLOCK(fs);
    return err;
}

/* Is `d` (a directory) inside `dir` or `dir` itself? */
static int is_inside(udf_fs_t *fs, udf_inode_t *d, udf_inode_t *dir, bool *inside)
{
    *inside = false;
    for (int depth = 0; depth < 4096; depth++) {
        if (d == dir) {
            *inside = true;
            return 0;
        }
        if (d == fs->root)
            return 0;
        int err = fs_dir_load(fs, d);
        if (err)
            return err;
        udf_inode_t *p;
        if ((err = fs_iget(fs, d->parent, &p)))
            return err;
        if (p == d)
            return 0;
        d = p;
    }
    return -ELOOP;
}

int udf_fs_rename(udf_fs_t *fs, uint64_t parent, const char *name, uint64_t newparent,
                  const char *newname, unsigned flags)
{
    if (flags & ~(unsigned)RENAME_NOREPLACE)
        return -EINVAL;
    LOCK(fs);
    udf_inode_t *d1, *d2, *in, *t = NULL;
    int err = !fs->rw ? -EROFS : get_dir(fs, parent, &d1);
    if (!err)
        err = get_dir(fs, newparent, &d2);
    if (!err)
        err = fs_name_check(newname);
    if (!err)
        err = lookup_child(fs, d1, name, &in);
    if (err)
        goto out;
    if (d1 == d2 && !strcmp(name, newname))
        goto out;
    if (fs_dir_find(d2, newname)) {
        if (flags & RENAME_NOREPLACE) {
            err = -EEXIST;
            goto out;
        }
        if ((err = lookup_child(fs, d2, newname, &t)))
            goto out;
        if (t == in)
            goto out;                           /* hard links to the same file: nothing to do */
        if (in->ftype == FT_DIR) {
            if (t->ftype != FT_DIR) {
                err = -ENOTDIR;
                goto out;
            }
            if ((err = fs_dir_load(fs, t)))
                goto out;
            if (t->nents) {
                err = -ENOTEMPTY;
                goto out;
            }
        } else if (t->ftype == FT_DIR) {
            err = -EISDIR;
            goto out;
        }
    }
    if (in->ftype == FT_DIR && d1 != d2) {
        bool inside;
        if ((err = is_inside(fs, d2, in, &inside)))
            goto out;
        if (inside) {
            err = -EINVAL;
            goto out;
        }
    }
    t && (t->nlookup++, 0);                     /* keep t in RAM while we work */
    if (t) {
        if ((err = fs_dir_remove(fs, d2, newname))) {
            t->nlookup--;
            goto out;
        }
    }
    if ((err = fs_dir_add(fs, d2, newname, in))) {
        if (t) {                                /* put the target back */
            fs_dir_add(fs, d2, newname, t);
            t->nlookup--;
        }
        goto out;
    }
    fs_dir_remove(fs, d1, name);
    if (t) {
        if (t->ftype == FT_DIR) {
            t->links = 0;
            if (d2->links > 1)
                d2->links--;
        } else if (t->links) {
            t->links--;
        }
        touch_meta(t);
        fs_mark_dirty(fs, t);
        t->nlookup--;
        fs_iput_maybe(fs, t);
    }
    if (in->ftype == FT_DIR && d1 != d2) {
        in->parent = d2->icb;
        in->dir_dirty = true;
        if (d1->links > 1)
            d1->links--;
        d2->links++;
        fs_mark_dirty(fs, d1);
        fs_mark_dirty(fs, d2);
    }
    touch_meta(in);
    fs_mark_dirty(fs, in);
out:
    UNLOCK(fs);
    return err;
}

/* ------------------------------------------------------------------------- */
/* directories                                                               */
/* ------------------------------------------------------------------------- */

int udf_fs_readdir(udf_fs_t *fs, uint64_t ino, off_t off, udf_fs_filldir_t fill, void *ctx)
{
    LOCK(fs);
    udf_inode_t *d;
    int err = get_dir(fs, ino, &d);
    if (err)
        goto out;
    udf_stat_t st;
    memset(&st, 0, sizeof(st));
    if (off < 1) {
        st.st_ino = d->ino;
        st.st_mode = S_IFDIR;
        if (fill(ctx, ".", &st, 1))
            goto out;
    }
    if (off < 2) {
        st.st_ino = fs_ino_of(fs, d->parent);
        st.st_mode = S_IFDIR;
        if (fill(ctx, "..", &st, 2))
            goto out;
    }
    /* first entry with cookie >= off (entries are in cookie order) */
    uint32_t lo = 0, hi = d->nents;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (d->ents[mid]->cookie < (uint64_t)off)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (uint32_t i = lo; i < d->nents; i++) {
        udf_dirent_t *e = d->ents[i];
        st.st_ino = fs_ino_of(fs, e->icb);
        if (!e->ftype) {
            udf_inode_t *in = fs_iget_ino(fs, st.st_ino);
            if (in)
                e->ftype = in->ftype;
        }
        /* the type only when known: otherwise DT_UNKNOWN makes the caller stat it */
        switch (e->ftype) {
        case FT_DIR:     st.st_mode = S_IFDIR; break;
        case FT_SYMLINK: st.st_mode = S_IFLNK; break;
        case FT_FIFO:    st.st_mode = S_IFIFO; break;
        case FT_SOCKET:  st.st_mode = S_IFSOCK; break;
        case 0:          st.st_mode = (e->chars & FIDC_DIRECTORY) ? S_IFDIR : 0; break;
        default:         st.st_mode = S_IFREG; break;
        }
        if (fill(ctx, e->name, &st, (off_t)e->cookie + 1))
            break;
    }
out:
    UNLOCK(fs);
    return err;
}

/* ------------------------------------------------------------------------- */
/* file contents                                                             */
/* ------------------------------------------------------------------------- */

int udf_fs_open(udf_fs_t *fs, uint64_t ino, bool truncate)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    int err = in ? 0 : -ESTALE;
    if (!err && truncate) {
        if (!fs->rw)
            err = -EROFS;
        else if (in->ftype == FT_FILE)
            err = fs_file_truncate(fs, in, 0);
    }
    if (!err)
        in->nopen++;
    UNLOCK(fs);
    return err;
}

int udf_fs_release(udf_fs_t *fs, uint64_t ino)
{
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in) {
        if (in->nopen)
            in->nopen--;
        fs_iput_maybe(fs, in);
    }
    UNLOCK(fs);
    return in ? 0 : -ESTALE;
}

ssize_t udf_fs_read(udf_fs_t *fs, uint64_t ino, void *buf, size_t size, off_t off)
{
    if (off < 0)
        return -EINVAL;
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    ssize_t n;
    if (!in) {
        n = -ESTALE;
    } else if (in->ftype == FT_DIR) {
        n = -EISDIR;
    } else {
        in->nopen++;                            /* pinned while the lock is dropped */
        n = fs_file_read_unlocked(fs, in, buf, size, (uint64_t)off);
        in->nopen--;
        fs_iput_maybe(fs, in);
    }
    UNLOCK(fs);
    return n;
}

ssize_t udf_fs_write(udf_fs_t *fs, uint64_t ino, const void *buf, size_t size, off_t off)
{
    if (off < 0)
        return -EINVAL;
    int terr = udf_bc_throttle(fs->vol->bc, size);  /* may wait: never with the lock held */
    if (terr)
        return terr;
    LOCK(fs);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    ssize_t n;
    if (!in)
        n = -ESTALE;
    else if (!fs->rw)
        n = -EROFS;
    else if (in->ftype == FT_DIR)
        n = -EISDIR;
    else
        n = fs_file_write(fs, in, buf, size, (uint64_t)off);
    UNLOCK(fs);
    return n;
}

int udf_fs_sync(udf_fs_t *fs)
{
    return fs->rw ? udf_bc_sync(fs->vol->bc) : 0;
}

void udf_fs_monitor(udf_fs_t *fs, char *buf, size_t len)
{
    static atomic_uint_fast64_t total, avail;
    if (len)
        buf[0] = 0;
    pthread_mutex_lock(&live_mu);
    const udf_fs_t *l = live;
    while (l && l != fs)
        l = l->live_next;
    if (!l) {                               /* unmounted already */
        pthread_mutex_unlock(&live_mu);
        return;
    }
    udf_vol_t *v = fs->vol;
    udf_dev_t *d = &v->dev;
    size_t o = 0;
#define KV(...) do { if (o < len) { int n_ = snprintf(buf + o, len - o, __VA_ARGS__); o += n_ > 0 ? (size_t)n_ : 0; } } while (0)
#define U(x) ((unsigned long long)(x))

    if (pthread_mutex_trylock(&v->fs_lock) == 0) {
        atomic_store(&total, v->phys_bm.nbits ? v->phys_bm.nbits : v->parts[v->pmaps[v->phys_pref].part].length);
        atomic_store(&avail, udf_vol_data_avail(v));
        pthread_mutex_unlock(&v->fs_lock);
    }
    KV("label %s\nrw %d\nblock_size %u\ntotal_blocks %llu\nfree_blocks %llu\n", v->volume_id, fs->rw ? 1 : 0,
       fs->bs, U(atomic_load(&total)), U(atomic_load(&avail)));
    KV("udf_rev %x\n", (unsigned)v->domain_rev);
    KV("medium %s\nwrite_once %d\nmedium_blocks %llu\n",
       d->have_mmc ? udf_mmc_profile_name(d->mmc.profile) : "image or disk", d->write_once ? 1 : 0, U(d->total_blocks));
    int vat = 0;                            /* a write-once volume, on any medium (an image too) */
    for (int i = 0; i < v->npmaps; i++)
        vat |= v->pmaps[i].kind == PM_VIRTUAL;
    KV("vat %d\n", vat);
    if (d->drive[0])
        KV("drive %s\n", d->drive);
    if (d->node[0])
        KV("node %s\n", d->node);
    KV("absent %d\nabsences %llu\ncomebacks %llu\n", atomic_load(&d->absent) ? 1 : 0, U(atomic_load(&d->absences)),
       U(atomic_load(&d->comebacks)));
    KV("reads %llu\nwrites %llu\nblocks_read %llu\nblocks_written %llu\nns_read %llu\nns_write %llu\n",
       U(atomic_load(&d->reads)), U(atomic_load(&d->writes)), U(atomic_load(&d->blocks_read)), U(atomic_load(&d->blocks_written)), U(atomic_load(&d->ns_read)), U(atomic_load(&d->ns_write)));
    KV("syncs %llu\nns_sync %llu\nerrors %llu\nblocks_verified %llu\nverify_errors %llu\nblocks_filled %llu\n",
       U(atomic_load(&d->syncs)), U(atomic_load(&d->ns_sync)), U(atomic_load(&d->errors)), U(atomic_load(&d->blocks_verified)), U(atomic_load(&d->verify_errors)), U(atomic_load(&d->blocks_filled)));
    KV("zone_refusals %llu\nmax_xfer %u\n", U(atomic_load(&d->zone_refusals)), (unsigned)atomic_load(&d->max_xfer));
    if (v->bc) {
        udf_bc_stats_t s;
        udf_bc_get_stats(v->bc, &s);
        KV("dirty_blocks %llu\nfrozen_blocks %llu\nfrozen_written %llu\nram_dirty_bytes %llu\nspill_bytes %llu\nclean_bytes %llu\n",
           U(s.dirty_blocks), U(s.frozen_blocks), U(s.frozen_written), U(s.ram_dirty_bytes), U(s.spill_bytes), U(s.clean_bytes));
        KV("verify %d\n", s.verify);
        KV("epoch %llu\ncommitted_epoch %llu\ncommits %llu\ncommit_errors %llu\nblocks_committed %llu\n"
           "throttle_waits %llu\n", U(s.current_epoch), U(s.committed_epoch), U(s.commits), U(s.commit_errors),
           U(s.blocks_committed), U(s.throttle_waits));
    }
    pthread_mutex_unlock(&live_mu);
#undef KV
#undef U
}

int udf_fs_statfs(udf_fs_t *fs, struct statvfs *st)
{
    LOCK(fs);
    memset(st, 0, sizeof(*st));
    udf_vol_t *v = fs->vol;
    st->f_bsize = st->f_frsize = fs->bs;
    st->f_blocks = v->phys_bm.nbits ? v->phys_bm.nbits : v->parts[v->pmaps[v->phys_pref].part].length;
    st->f_bfree = st->f_bavail = udf_vol_data_avail(v);     /* the relocation reserve is not offered */
    /* new entries need a block each, in the metadata partition (which grows) */
    st->f_files = (fsfilcnt_t)v->num_files + v->num_dirs + st->f_bfree;
    st->f_ffree = st->f_favail = st->f_bfree + (v->meta_bm.bits ? v->meta_bm.nfree : 0);
    st->f_namemax = 255;
    st->f_flag = fs->rw ? 0 : ST_RDONLY;
    UNLOCK(fs);
    return 0;
}
