/*
 * fs_internal.h - In-RAM model of the UDF file system (src/fs/)
 *
 * inode.c  file entries: load, serialize, create, free; extents and AEDs
 * dir.c    directories: FIDs, entries, name hash, serialization
 * file.c   file contents: read, write, truncate
 * fs.c     the udf_fs.h API, mount, commit snapshot
 *
 * Locking: every function here runs with fs->vol->fs_lock held, except where
 * noted (data reads drop it while waiting for the medium).
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_FS_INTERNAL_H
#define UDF_FS_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "udf_fs.h"
#include "udf_vol.h"

/* One directory entry (a File Identifier Descriptor, 4/14.4). */
typedef struct udf_dirent {
    char         *name;             /* UTF-8 */
    uint64_t      cookie;           /* stable readdir position */
    udf_lbaddr_t  icb;
    uint32_t      uniq;             /* UDF unique ID (low 32 bits) from the ICB's impl. use */
    uint16_t      ad_flags;         /* first two bytes of the ICB's implementation use */
    uint16_t      version;          /* file version number */
    uint8_t       chars;            /* FIDC_* (never PARENT or DELETED here) */
    uint8_t       ftype;            /* FT_* of the entry once known, 0 = not known yet */
    uint16_t      iu_len;           /* FID implementation use, kept as found */
    uint8_t      *iu;
} udf_dirent_t;

typedef struct udf_inode {
    uint64_t      ino;
    udf_lbaddr_t  icb;
    uint64_t      nlookup;
    uint32_t      nopen;

    uint8_t      *raw;              /* the file entry block (extended attributes kept as found) */
    bool          efe;
    uint8_t       ftype;            /* FT_* */
    uint16_t      icbflags;         /* ICB tag flags except the AD type (setuid, setgid, sticky...) */
    uint32_t      uid, gid, perms;
    uint16_t      links;
    uint64_t      size;
    uint64_t      uniq;
    struct timespec atime, mtime, ctime, crtime;
    uint32_t      ea_len;

    /* contents: embedded in the entry, or extents (lengths in whole blocks) */
    bool          inl;
    uint8_t      *idata;            /* embedded contents (size bytes) */
    udf_extlist_t ext;
    uint16_t      data_pref;        /* partition of new data extents */
    bool          long_ad;          /* extents recorded as long_ad (data in another partition) */
    udf_extlist_t aed;              /* blocks holding Allocation Extent Descriptors */

    /* directories */
    bool          loaded;
    udf_lbaddr_t  parent;
    udf_dirent_t **ents;
    uint32_t      nents, cap;
    uint32_t     *hash;             /* open addressing: index+1 into ents, 0 empty, ~0 tombstone */
    uint32_t      hcap, hused;
    uint64_t      next_cookie;

    bool          dirty;            /* file entry must be rewritten */
    bool          dir_dirty;        /* directory contents must be rewritten */
    bool          dir_moved;        /* ... for the first time outside its entry: before the entry itself, or a
                                       power cut between the two loses every name */
    bool          on_dirty;
    struct udf_inode *dnext;        /* dirty list */
    struct udf_inode *hnext;        /* inode table chain */
} udf_inode_t;

struct udf_fs {
    struct udf_fs *live_next;       /* the mounts a monitor may look at (fs.c) */
    udf_vol_t    *vol;
    bool          rw;
    uint32_t      bs;
    uid_t         uid;
    gid_t         gid;
    uint16_t      file_pref;        /* partition of file entries and directory contents */
    uint16_t      data_pref;        /* partition of file contents */
    bool          use_efe;          /* new entries are Extended File Entries (2.50+) */
    udf_inode_t **itab;             /* by inode number */
    uint32_t      itab_size, ninodes;
    udf_inode_t  *root;
    udf_inode_t  *dirty;
};

/* inode.c */
uint64_t     fs_ino_of(const udf_fs_t *fs, udf_lbaddr_t icb);
udf_inode_t *fs_iget_ino(udf_fs_t *fs, uint64_t ino);
int          fs_iget(udf_fs_t *fs, udf_lbaddr_t icb, udf_inode_t **out);
void         fs_iput_maybe(udf_fs_t *fs, udf_inode_t *in);
void         fs_mark_dirty(udf_fs_t *fs, udf_inode_t *in);
int          fs_inode_new(udf_fs_t *fs, udf_inode_t *dir, uint8_t ftype, uint32_t uid, uint32_t gid,
                          uint32_t perms, udf_inode_t **out);
int          fs_inode_store(udf_fs_t *fs, udf_inode_t *in);
int          fs_inode_reserve_ads(udf_fs_t *fs, udf_inode_t *in);
void         fs_inode_free_all(udf_fs_t *fs, udf_inode_t *in);    /* last link gone */
void         fs_inode_drop(udf_fs_t *fs, udf_inode_t *in);        /* forget the RAM copy */
void         fs_stat(const udf_fs_t *fs, const udf_inode_t *in, udf_stat_t *st);
uint32_t     fs_inline_cap(const udf_fs_t *fs, const udf_inode_t *in);
uint32_t     fs_perms_from_mode(mode_t mode);
void         fs_now(struct timespec *t);

/* dir.c */
int          fs_dir_load(udf_fs_t *fs, udf_inode_t *dir);
udf_dirent_t *fs_dir_find(udf_inode_t *dir, const char *name);
int          fs_dir_add(udf_fs_t *fs, udf_inode_t *dir, const char *name, udf_inode_t *in);
int          fs_dir_remove(udf_fs_t *fs, udf_inode_t *dir, const char *name);
int          fs_dir_reserve(udf_fs_t *fs, udf_inode_t *dir);
int          fs_dir_store(udf_fs_t *fs, udf_inode_t *dir);
uint64_t     fs_dir_size(const udf_fs_t *fs, const udf_inode_t *dir);
void         fs_dir_free_ents(udf_inode_t *dir);
int          fs_name_check(const char *name);

/* file.c */
ssize_t      fs_file_read(udf_fs_t *fs, udf_inode_t *in, void *buf, size_t size, uint64_t off);
ssize_t      fs_file_write(udf_fs_t *fs, udf_inode_t *in, const void *buf, size_t size, uint64_t off);
ssize_t      fs_file_read_unlocked(udf_fs_t *fs, udf_inode_t *in, void *buf, size_t size, uint64_t off);
int          fs_file_truncate(udf_fs_t *fs, udf_inode_t *in, uint64_t size);
void         fs_inode_free_all_data(udf_fs_t *fs, udf_inode_t *in);
int          fs_read_contents(udf_fs_t *fs, udf_inode_t *in, uint8_t **data);   /* whole, small */
int          fs_ext_insert(udf_extlist_t *l, uint32_t at, udf_extent_t e);

/* relocate.c: move contents out of a damaged skip unit (vol->fs_relocate) */
int          fs_relocate_unit(udf_vol_t *vol, void *arg, uint64_t start, uint32_t len);
int          fs_remap(udf_fs_t *fs, udf_inode_t *in, uint64_t fblk, uint32_t n, uint32_t lbn);

/* fs.c: the file system on an open volume, with fs_lock held (it owns the
 * volume from then on, also when this fails: udf_fs_unmount) */
int          fs_attach(udf_vol_t *vol, uid_t uid, gid_t gid, udf_fs_t **out);

#endif /* UDF_FS_INTERNAL_H */
