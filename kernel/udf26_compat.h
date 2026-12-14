/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_compat.h - one source for the kernels udf26 is built on: what moved
 * in the VFS and the block layer between Linux 2.6.8 (Debian 3.1) and the
 * current kernels is named once here; of 2.6, in udf26_compat26.h.
 *
 * Supported: 2.6.8 or later. Run on 2.6.8, 2.6.18, 2.6.26, 2.6.32, 3.2, 3.16
 * (Debian 3.1 to 8) and later ones; scripts/check-kernels.sh builds it against every
 * version since 4.9.
 */
#ifndef UDF26_COMPAT_H
#define UDF26_COMPAT_H

#include <linux/version.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/completion.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#include <linux/filelock.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 8)
#error "udf26: Linux 2.6.8 or later is needed"
#endif

/* 2.6 (up to 2.6.36): what came after it */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 37)
#include "udf26_compat26.h"
#endif

/* ---- the VFS ---- */

#ifndef U26_OPS
#define U26_OPS(p) (p)
#endif
#ifndef U26_FOPS
#define U26_FOPS(p) (p)
#endif

/* 3.17: times good after 2038 on 32 bits too */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 17, 0)
#define timespec64 timespec
#define timespec64_to_timespec(t) (t)
#define timespec_to_timespec64(t) (t)
#define ktime_get_real_ts64(t) getnstimeofday(t)
#endif

/* 4.9: the time of now, as precise as the file system keeps it */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
#define u26_current_time(in) current_fs_time((in)->i_sb)
#else
#define u26_current_time(in) current_time(in)
#endif

/* 3.19, and the stable series */
#ifndef READ_ONCE
#define READ_ONCE(x) ACCESS_ONCE(x)
#define WRITE_ONCE(x, v) (ACCESS_ONCE(x) = (v))
#endif

/* 3.8 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 8, 0)
#define PTR_ERR_OR_ZERO(p) (IS_ERR(p) ? PTR_ERR(p) : 0)
#endif

/* 3.9 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 9, 0)
#define MODULE_ALIAS_FS(name) MODULE_ALIAS(name)
static inline struct inode *file_inode(struct file *f) { return f->f_dentry->d_inode; }
#define memalloc_noio_save() do { } while (0)                  /* its allocations say it themselves (U26_GFP_NOIO) */
#define U26_GFP_NOIO GFP_NOIO
#else
#define U26_GFP_NOIO GFP_KERNEL
#endif

/* 3.5: owners have types, and user namespaces */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 5, 0)
typedef uid_t kuid_t;
typedef gid_t kgid_t;
#define make_kuid(ns, uid) (uid)
#define make_kgid(ns, gid) (gid)
#define i_uid_read(in) ((in)->i_uid)
#define i_gid_read(in) ((in)->i_gid)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 36)
#define clear_inode(in) end_writeback(in)
#endif
#endif

/* 3.4 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 4, 0)
static inline struct dentry *u26_make_root(struct inode *root)
{
	struct dentry *d = root ? d_alloc_root(root) : NULL;

	if (!d && root)
		iput(root);
	return d;
}
#define d_make_root(root) u26_make_root(root)
/* no keys that cannot be read back: one of the user's, that udf26-unlock
 * leaves without the right to read it */
#define key_type_logon key_type_user
#endif

/* 3.3: what a mount shows is asked with its root */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 3, 0)
#define U26_SHOW_ARG struct vfsmount *mnt
#define U26_SHOW_ROOT() (mnt->mnt_root)
typedef int u26_umode;
#else
#define U26_SHOW_ARG struct dentry *root
#define U26_SHOW_ROOT() (root)
typedef umode_t u26_umode;
#endif

/* 3.6: no nameidata in lookup and create */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 6, 0)
#define U26_LOOKUP_ARG struct nameidata *nd
#else
#define U26_LOOKUP_ARG unsigned int flags
#endif

/* 3.7: the flags of a mount go to sget */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 7, 0)
#define u26_sget_flags(type, test, set, flags, data) sget(type, test, set, data)
#define U26_SGET_NO_FLAGS
#else
#define u26_sget_flags(type, test, set, flags, data) sget(type, test, set, flags, data)
#endif

/* 3.11: a directory is read into a context, that knows the position */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 11, 0)
#define U26_READDIR
struct dir_context {
	filldir_t actor;
	void *to;
	loff_t pos;
};
static inline bool dir_emit(struct dir_context *ctx, const char *name, int len, u64 ino, unsigned type)
{
	return ctx->actor(ctx->to, name, len, ctx->pos, ino, type) == 0;
}
static inline bool dir_emit_dots(struct file *f, struct dir_context *ctx)
{
	struct dentry *de = f->f_dentry;

	if (ctx->pos == 0) {
		if (!dir_emit(ctx, ".", 1, de->d_inode->i_ino, DT_DIR))
			return false;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		if (!dir_emit(ctx, "..", 2, parent_ino(de), DT_DIR))
			return false;
		ctx->pos = 2;
	}
	return true;
}
#endif

/* 3.12: what is cut says only where */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 12, 0) && LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 32)
#define truncate_pagecache(in, size) truncate_pagecache(in, (loff_t)-1, size)
#endif

/* 3.15 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 15, 0)
#define truncate_inode_pages_final(m) truncate_inode_pages(m, 0)
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
static inline void u26_kvfree(const void *p)
{
	if (is_vmalloc_addr(p))
		vfree((void *)p);               /* (not const before 2.6.27) */
	else
		kfree(p);
}
#define kvfree(p) u26_kvfree(p)
#endif

/* 4.9: one rename, with flags; rename2 before (from 3.15 on) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 15, 0)
#define U26_RENAME_ALONE
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
#define U26_RENAME rename2
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 18, 0)
#define U26_RENAME_ALONE                        /* asked for even so, without flags */
#endif
#else
#define U26_RENAME rename
#endif

/* 4.9, and the stable series (Kbuild looks) */
#ifndef U26_HAVE_SETATTR_PREPARE
#define setattr_prepare(de, attr) inode_change_ok(d_inode(de), attr)
#endif

/* 4.7: a directory read by several at once */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 7, 0)
#define U26_ITERATE iterate
#else
#define U26_ITERATE iterate_shared
#endif

/* 4.5: get_link, where the target in i_link (4.2) is enough */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 5, 0)
#define U26_FOLLOW_LINK
#define SLAB_ACCOUNT 0
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 2, 0)
#define U26_NO_I_LINK                           /* kept in our part of the inode */
#endif

/* 4.1: a file operation only with iov_iter; before, read and write that make one */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 1, 0)
#define U26_SYNC_READ_WRITE
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 16, 0)
#define U26_AIO_READ_WRITE                      /* with lists of user buffers */
#endif

/* 4.0, and some stable ones */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 0, 0) && !defined(U26_HAVE_D_INODE)
static inline struct inode *d_inode(const struct dentry *de) { return de->d_inode; }
#endif

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

/* 4.18: the times of an inode are timespec64 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 18, 0)
#define U26_TS(t) (t)
#define U26_TS64(t) (t)
#else
#define U26_TS(t) timespec64_to_timespec(t)
#define U26_TS64(t) timespec_to_timespec64(t)
#endif

/* 6.3: the id mapping of the mount is a struct mnt_idmap; 7.4: a const one */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
typedef const struct mnt_idmap u26_idmap;
#define U26_NOP_IDMAP (&nop_mnt_idmap)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
typedef struct mnt_idmap u26_idmap;
#define U26_NOP_IDMAP (&nop_mnt_idmap)
#else
typedef struct user_namespace u26_idmap;
#define U26_NOP_IDMAP (&init_user_ns)
#endif

/* ... a user namespace from 5.12 on, and before that no argument at all */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
#define U26_IDMAP_ARG u26_idmap *idmap,
#define u26_setattr_prepare(map, de, attr) setattr_prepare(map, de, attr)
#define u26_setattr_copy(map, in, attr) setattr_copy(map, in, attr)
#define u26_init_owner(in, dir, mode) inode_init_owner(U26_NOP_IDMAP, in, dir, mode)
#else
#define U26_IDMAP_ARG
#define u26_setattr_prepare(map, de, attr) setattr_prepare(de, attr)
#define u26_setattr_copy(map, in, attr) setattr_copy(in, attr)
#define u26_init_owner(in, dir, mode) inode_init_owner(in, dir, mode)
#endif

/* 5.19: write_begin lost its flags */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
#define U26_WB_FLAGS
#define u26_block_write_begin(m, pos, len, flags, p, gb) block_write_begin(m, pos, len, p, gb)
#else
#define U26_WB_FLAGS unsigned int flags,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 37)
#define u26_block_write_begin(m, pos, len, flags, p, gb) block_write_begin(m, pos, len, flags, p, gb)
#endif
#endif

/* 4.3, and the stable series (Kbuild looks); what does not fit is cut */
#ifndef U26_HAVE_STRSCPY
#include <linux/string.h>
#define strscpy(to, from, size) strlcpy(to, from, size)
#endif

/* 4.14: the flags of a super block are not those of mount(2) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#ifndef SB_RDONLY
#define SB_RDONLY MS_RDONLY
#define SB_SILENT MS_SILENT
#define SB_NOSEC  MS_NOSEC
#define SB_ACTIVE MS_ACTIVE
#endif
#define sb_rdonly(sb) (((sb)->s_flags & MS_RDONLY) != 0)
#endif

/* 4.12: memory from kmalloc or else from vmalloc */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 12, 0)
#include <linux/slab.h>
#include <linux/vmalloc.h>
static inline void *kvmalloc(size_t size, gfp_t gfp)
{
	void *p = kmalloc(size, gfp | __GFP_NOWARN | __GFP_NORETRY);

	return p ? p : __vmalloc(size, gfp | __GFP_HIGHMEM, PAGE_KERNEL);
}
static inline void *kvmalloc_array(size_t n, size_t size, gfp_t gfp)
{
	return size && n > SIZE_MAX / size ? NULL : kvmalloc(n * size, gfp);
}
static inline void *kvzalloc(size_t size, gfp_t gfp)     /* (2.6.18 knows no __GFP_ZERO for kmalloc) */
{
	void *p = kvmalloc(size, gfp);

	if (p)
		memset(p, 0, size);
	return p;
}
#endif

/* 4.19: an inode being made that will not be */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 19, 0)
#ifndef U26_NEW_UNLOCKED
#define u26_unlock_made(in) unlock_new_inode(in)
#else
#define u26_unlock_made(in) do { } while (0)
#endif
static inline void u26_discard_new_inode(struct inode *in)
{
	u26_unlock_made(in);
	iput(in);
}
#define discard_new_inode(in) u26_discard_new_inode(in)
#endif

/* 4.17, and the stable series (Kbuild looks): its name and the end of its making at once */
#ifndef U26_HAVE_D_INSTANTIATE_NEW
static inline void d_instantiate_new(struct dentry *de, struct inode *in)
{
	u26_unlock_made(in);
	d_instantiate(de, in);
}
#endif

/* 4.13: errors of the writeback seen by each open file */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 13, 0)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 32)
#define file_write_and_wait_range(f, from, to) filemap_write_and_wait_range((f)->f_mapping, from, to)
#else
#define file_write_and_wait_range(f, from, to) filemap_write_and_wait((f)->f_mapping)
#endif
#endif

/* 4.11: the key's contents by this name, with its semaphore held */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 4, 0)
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 38)
#define user_key_payload_locked(key) ((const struct user_key_payload *)(key)->payload.data)
#else
#define user_key_payload_locked(key) \
	((const struct user_key_payload *)rcu_dereference_protected((key)->payload.rcudata, rwsem_is_locked(&(key)->sem)))
#endif
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
#define user_key_payload_locked(key) \
	((const struct user_key_payload *)rcu_dereference_protected((key)->payload.rcu_data0, rwsem_is_locked(&(key)->sem)))
#endif

/* 5.18: inodes come from the super block's own lists */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 18, 0)
#define alloc_inode_sb(sb, cache, gfp) kmem_cache_alloc(cache, gfp)
#endif

/* the ctime accessors: 6.6, and whatever stable kernel took them (Kbuild looks) */
#ifndef U26_HAVE_CTIME
static inline struct timespec64 inode_get_ctime(const struct inode *in) { return U26_TS64(in->i_ctime); }
static inline struct timespec64 inode_set_ctime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_ctime = U26_TS(ts);
	return ts;
}
static inline struct timespec64 inode_set_ctime_current(struct inode *in)
{
	return inode_set_ctime_to_ts(in, U26_TS64(u26_current_time(in)));
}
#endif

/* the same for atime and mtime: 6.7, and 6.6.y */
#ifndef U26_HAVE_AMTIME
static inline struct timespec64 inode_get_atime(const struct inode *in) { return U26_TS64(in->i_atime); }
static inline struct timespec64 inode_get_mtime(const struct inode *in) { return U26_TS64(in->i_mtime); }
static inline struct timespec64 inode_set_atime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_atime = U26_TS(ts);
	return ts;
}
static inline struct timespec64 inode_set_mtime_to_ts(struct inode *in, struct timespec64 ts)
{
	in->i_mtime = U26_TS(ts);
	return ts;
}
static inline struct timespec64 simple_inode_init_ts(struct inode *in)
{
	struct timespec64 ts = inode_set_ctime_current(in);

	in->i_atime = U26_TS(ts);
	in->i_mtime = U26_TS(ts);
	return ts;
}
#endif

/* 6.12: write_begin hands over a folio */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
typedef struct folio u26_wbpage;
#else
typedef struct page u26_wbpage;
#endif

/* 6.15: mkdir returns a dentry (NULL: the one it was given) or an error */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
typedef struct dentry *u26_mkdir_ret;
#define U26_MKDIR_RET(err) ERR_PTR(err)
#else
typedef int u26_mkdir_ret;
#define U26_MKDIR_RET(err) (err)
#endif

/* 7.3: create lost its "must be new" argument */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
#define U26_CREATE_EXCL
#else
#define U26_CREATE_EXCL , bool excl
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 6, 0)
#undef U26_CREATE_EXCL
#define U26_CREATE_EXCL , struct nameidata *nd
#endif

/* 6.17: write_begin takes the kiocb in place of the file */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
typedef const struct kiocb u26_wbfile;
#else
typedef struct file u26_wbfile;
#endif

/* 6.19: i_state only through accessors */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
#define u26_inode_is_new(in) (inode_state_read_once(in) & I_NEW)
#else
#define u26_inode_is_new(in) ((in)->i_state & I_NEW)
#endif

/* 6.5: filemap_splice_read */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0)
#define filemap_splice_read generic_file_splice_read
#endif

/* 5.8: the pages to read ahead come in a structure, not in a list */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#define U26_READAHEAD
#endif

/* 5.2: the inode's memory is given back after the RCU grace period by itself */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 2, 0)
#define U26_FREE_INODE
#endif

/* ---- the block layer ---- */

#ifndef SECTOR_SHIFT                            /* 4.17 */
#define SECTOR_SHIFT 9
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
#define submit_bio_noacct(bio) generic_make_request(bio)
#endif

/* 5.16: sizes of block devices (the sectors: 5.11) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 16, 0)
static inline loff_t u26_bdev_bytes(struct block_device *b) { return i_size_read(b->bd_inode); }
#define bdev_nr_bytes(b) u26_bdev_bytes(b)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
#define bdev_nr_sectors(b) ((sector_t)(bdev_nr_bytes(b) >> SECTOR_SHIFT))
#endif

/* 5.15: the backing device is the disk's; 4.12: counted by who uses it */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
#define u26_bdev_bdi(b) bdi_get((b)->bd_disk->bdi)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(4, 12, 0)
#define u26_bdev_bdi(b) bdi_get((b)->bd_bdi)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#define u26_bdev_bdi(b) (bdev_get_queue(b)->backing_dev_info)
#else
#define u26_bdev_bdi(b) (&bdev_get_queue(b)->backing_dev_info)
#endif

/* 4.10: what the cache of the device has of blocks that get a new use */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 10, 0)
#define clean_bdev_aliases(b, block, n) unmap_underlying_metadata(b, block)     /* n is 1 here */
#endif

/* the end of a bio: up to 4.2 its result is an argument; before 2.6.24 it may
 * be told of a part of it, and bi_size is what is missing */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 24)
typedef void u26_end_io_ret;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
#define U26_END_IO_ARG
#else
#define U26_END_IO_ARG , int bio_err
#endif
#define U26_END_IO_PART(bio) do { } while (0)
#define U26_END_IO_DONE return
#else
typedef int u26_end_io_ret;
#define U26_END_IO_ARG , unsigned int bio_part, int bio_err
#define U26_END_IO_PART(bio) do { if ((bio)->bi_size) return 1; } while (0)
#define U26_END_IO_DONE return 0
#endif

/* 4.8: the operation of a bio apart from its flags; before, reading or
 * writing is one of them, and given again when sent */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
#define bi_opf bi_rw
#define REQ_OP_READ  READ
#define REQ_OP_WRITE WRITE
#define REQ_OP_FLUSH (WRITE | REQ_FLUSH)        /* (an empty write with a flag) */
#define REQ_PREFLUSH REQ_FLUSH
#define bio_op(bio) ((bio)->bi_rw & REQ_WRITE ? REQ_OP_WRITE : REQ_OP_READ)
#define bio_set_op_attrs(bio, op, flags) ((bio)->bi_rw |= (op) | (flags))
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 14, 0)
#define submit_bio_wait(bio) submit_bio_wait((int)(bio)->bi_rw, bio)
#else
struct u26_bio_wait {
	struct completion done;
	int err;
};
static inline u26_end_io_ret u26_bio_waited(struct bio *bio U26_END_IO_ARG)
{
	struct u26_bio_wait *w = bio->bi_private;

	U26_END_IO_PART(bio);
	w->err = bio_err;
	complete(&w->done);
	U26_END_IO_DONE;
}
static inline int submit_bio_wait(struct bio *bio)
{
	struct u26_bio_wait w;

	init_completion(&w.done);
	w.err = 0;
	bio->bi_private = &w;
	bio->bi_end_io = u26_bio_waited;
	submit_bio((int)bio->bi_rw, bio);
	wait_for_completion(&w.done);
	return w.err;
}
#endif
#endif

/* 3.14: what is left of a bio apart from its segments, which are not touched */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 14, 0)
#define u26_bio_sector(bio) ((bio)->bi_iter.bi_sector)
typedef struct bvec_iter u26_bio_iter;
#define u26_bio_for_each(bv, bio, iter) bio_for_each_segment(bv, bio, iter)
#else
#define U26_OLD_BIO
#define u26_bio_sector(bio) ((bio)->bi_sector)
typedef int u26_bio_iter;
#define u26_bio_for_each(bv, bio, iter) \
	for (iter = (bio)->bi_idx; iter < (bio)->bi_vcnt && ((bv) = (bio)->bi_io_vec[iter], true); iter++)
#endif

/* 4.7: what its queue says of a write cache */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 7, 0)
#define blk_queue_write_cache(q, wc, fua) \
	blk_queue_flush(q, ((wc) ? REQ_FLUSH : 0) | ((fua) ? REQ_FUA : 0))
#endif

/* the name of a block device: %pg later */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
#define u26_bdev_name(b, buf) bdevname(b, buf)
#else
#define u26_bdev_name(b, buf) ({ snprintf(buf, BDEVNAME_SIZE, "%pg", b); (buf); })
#endif

/* 4.14: a bio names disk and partition (until 5.12) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define bio_set_dev(bio, b) ((bio)->bi_bdev = (b))
#endif

/* 4.13: the result of a bio has a type of its own; before, an errno; up to
 * 4.2 it is not in the bio: an argument of its end */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 13, 0)
typedef int blk_status_t;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
#define bi_status bi_error
#endif
#define BLK_STS_OK       0
#define BLK_STS_IOERR    (-EIO)
#define BLK_STS_RESOURCE (-ENOMEM)
#define BLK_STS_NOTSUPP  (-EOPNOTSUPP)
#define errno_to_blk_status(err) (err)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
#define u26_end_io_status(bio) ((bio)->bi_status)
static inline void u26_bio_end(struct bio *bio, blk_status_t st)
{
	bio->bi_status = st;
	bio_endio(bio);
}
#else
#define u26_end_io_status(bio) (bio_err)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 24)
static inline void u26_bio_end(struct bio *bio, blk_status_t st) { bio_endio(bio, st); }
#else
static inline void u26_bio_end(struct bio *bio, blk_status_t st) { bio_endio(bio, bio->bi_size, st); }
#endif
#endif

/* 4.18: pages put in a bio that was made with room for them */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 18, 0)
#define __bio_add_page(bio, page, len, off) ((void)bio_add_page(bio, page, len, off))
#endif

/* 4.12: files of a class in groups, with short names for their kinds */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 12, 0)
#define U26_CLASS_FILES                         /* made one by one */
#ifndef __ATTR_WO
#define __ATTR_WO(name) __ATTR(name, S_IWUSR, NULL, name##_store)
#endif
#ifndef CLASS_ATTR_WO
#define CLASS_ATTR_WO(name) struct class_attribute class_attr_##name = __ATTR_WO(name)
#endif
#ifndef CLASS_ATTR_RO
#define CLASS_ATTR_RO(name) struct class_attribute class_attr_##name = __ATTR_RO(name)
#endif
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
/* asked of the backing device at each write, not kept in the super block */
#define U26_NO_SB_STABLE_WRITES
#elif LINUX_VERSION_CODE < KERNEL_VERSION(5, 19, 0)
#define bdev_stable_writes(b) blk_queue_stable_writes(bdev_get_queue(b))
#endif

/* 5.12: a flush always waits with GFP_KERNEL */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
#define u26_issue_flush(b) blkdev_issue_flush(b)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#define u26_issue_flush(b) blkdev_issue_flush(b, GFP_KERNEL)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 37)
#define u26_issue_flush(b) blkdev_issue_flush(b, GFP_KERNEL, NULL)
#endif

/* 2.6.31: a parameter of type bool may be a bool (before, the kernel writes an int) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 31)
typedef bool u26_param_bool;
#else
typedef int u26_param_bool;
#endif

/* 5.11: lookup_bdev gives the number, not the device */
static inline int u26_lookup_bdev(const char *path, dev_t *dev)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	return lookup_bdev(path, dev);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 27)
	struct nameidata nd;            /* (lookup_bdev is there, but not for modules) */
	int err = path_lookup(path, LOOKUP_FOLLOW, &nd);

	if (err)
		return err;
	if (S_ISBLK(U26_ND_DENTRY(nd)->d_inode->i_mode))
		*dev = U26_ND_DENTRY(nd)->d_inode->i_rdev;
	else
		err = -ENOTBLK;
	U26_ND_PUT(nd);
	return err;
#else
	struct block_device *b = lookup_bdev(path);

	if (IS_ERR(b))
		return PTR_ERR(b);
	*dev = b->bd_dev;
	bdput(b);
	return 0;
#endif
}

/* 6.0: the operation of a request has a type of its own */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
typedef unsigned int blk_opf_t;
#endif

/* 5.18: a bio is made for its device and operation */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
#define u26_bio_alloc(bdev, n, opf, gfp) bio_alloc(bdev, n, opf, gfp)
#define u26_bio_clone(bdev, bio, gfp, bs) bio_alloc_clone(bdev, bio, gfp, bs)
#else
static inline struct bio *u26_bio_alloc(struct block_device *bdev, unsigned short n, blk_opf_t opf, gfp_t gfp)
{
	struct bio *bio = bio_alloc(gfp, n);

	if (bio) {
		bio_set_dev(bio, bdev);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 10, 0)
		bio->bi_opf = opf;
#else
		/* the operation is in the high bits there; the low ones, flags not used here */
		bio_set_op_attrs(bio, opf & 7, opf & ~7u);
#endif
	}
	return bio;
}
struct bio_set;
static inline struct bio *u26_bio_clone(struct block_device *bdev, struct bio *bio, gfp_t gfp, struct bio_set *bs)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 14, 0)
	struct bio *c = bio_clone_fast(bio, gfp, bs);
#else
	struct bio *c = bio_clone(bio, gfp);    /* from a pool of the kernel's */
#endif

	if (c)
		bio_set_dev(c, bdev);
	return c;
}
#endif

/* 5.12: a bio names its block device, not disk and partition */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0) || LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define u26_bio_disk(bio) ((bio)->bi_bdev->bd_disk)
#else
#define u26_bio_disk(bio) ((bio)->bi_disk)
#endif

/* 6.0: splitting returns the bio to go on with; up to 4.2 nothing to split:
 * who makes a bio asks the queue how large it can be */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 3, 0)
#define bio_split_to_limits(bio) (bio)
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
static inline struct bio *bio_split_to_limits(struct bio *bio)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
	blk_queue_split(&bio);
#else
	struct request_queue *q = u26_bio_disk(bio)->queue;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 13, 0)
	blk_queue_split(q, &bio);
#else
	blk_queue_split(q, &bio, q->bio_split);
#endif
#endif
	return bio;
}
#endif

/* 5.16: submit_bio of a driver returns nothing (nor up to 4.3) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 16, 0) || LINUX_VERSION_CODE < KERNEL_VERSION(4, 4, 0)
typedef void u26_submit_ret;
#define U26_SUBMIT_DONE
#else
typedef blk_qc_t u26_submit_ret;
#define U26_SUBMIT_DONE BLK_QC_T_NONE
#endif

/*
 * 5.15: segments of a bio mapped by name. Mapped here in a way that may
 * sleep: kmap_local from 5.11 on, kmap before.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
#define u26_bvec_map(bv) ((u8 *)kmap_local_page((bv)->bv_page) + (bv)->bv_offset)
#define u26_bvec_unmap(bv, p) kunmap_local(p)
#else
#define u26_bvec_map(bv) ((u8 *)kmap((bv)->bv_page) + (bv)->bv_offset)
#define u26_bvec_unmap(bv, p) kunmap((bv)->bv_page)
#endif

/* 5.15: is the disk still there */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
#define disk_live(disk) (((disk)->flags & GENHD_FL_UP) != 0)
#endif

/*
 * A disk of our own with its queue: one call from 5.14 on. Freed with
 * u26_put_disk(disk, added): the queue had to be shut down by hand up to 5.19.
 * Up to 5.8 the bios go to a function of the queue (mkreq), not of the disk.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
#define U26_MAKE_REQUEST
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
#define u26_alloc_disk(mkreq) blk_alloc_disk(NUMA_NO_NODE)
#else
#ifdef U26_MAKE_REQUEST
static inline struct request_queue *u26_alloc_queue(make_request_fn *mkreq)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
	return blk_alloc_queue(mkreq, NUMA_NO_NODE);
#else
	struct request_queue *q = blk_alloc_queue(GFP_KERNEL);

	if (q)
		blk_queue_make_request(q, mkreq);
	return q;
#endif
}
#else
#define u26_alloc_queue(mkreq) blk_alloc_queue(NUMA_NO_NODE)
#endif
#define u26_alloc_disk(mkreq) u26_disk_with(u26_alloc_queue(mkreq))
static inline struct gendisk *u26_disk_with(struct request_queue *q)
{
	struct gendisk *d = q ? alloc_disk(1) : NULL;

	if (d)
		d->queue = q;
	else if (q)
		blk_cleanup_queue(q);
	return d;
}
#endif
static inline void u26_put_disk(struct gendisk *d, bool added)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0)
	put_disk(d);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
	blk_cleanup_disk(d);
#else
	blk_cleanup_queue(d->queue);
	if (!added)                     /* add_disk took the reference put_disk gives back */
		d->queue = NULL;
	put_disk(d);
#endif
}

/* 5.15: add_disk can fail */
static inline int u26_add_disk(struct gendisk *d)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
	return add_disk(d);
#else
	add_disk(d);
	return 0;
#endif
}

/* how many have the disk open */
static inline int u26_disk_openers(struct gendisk *d)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
	return atomic_read(&d->part0->bd_openers);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	return d->part0->bd_openers;
#else
	struct block_device *b = bdget_disk(d, 0);
	int n = b ? b->bd_openers : 0;

	if (b)
		bdput(b);
	return n;
#endif
}

/* 6.5: blk_mode_t and BLK_OPEN_* in place of fmode_t and FMODE_* */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0)
typedef fmode_t blk_mode_t;
#define BLK_OPEN_READ   FMODE_READ
#define BLK_OPEN_WRITE  FMODE_WRITE
#define BLK_OPEN_NDELAY FMODE_NDELAY
#define BLK_OPEN_EXCL   FMODE_EXCL
#endif

/*
 * The drive below the packet device, held exclusively: a struct file from
 * 6.9 on, a bdev_handle in 6.7 and 6.8, the block device itself before
 * (closed with its holder in 6.5 and 6.6, with the mode it was opened with
 * up to 6.4).
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
typedef struct file *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return file_bdev(h); }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? bdev_file_open_by_path(path, mode, holder, NULL) : bdev_file_open_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { bdev_fput(h); }
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
typedef struct bdev_handle *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h->bdev; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? bdev_open_by_path(path, mode, holder, NULL) : bdev_open_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { bdev_release(h); }
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
typedef struct block_device *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? blkdev_get_by_path(path, mode, holder, NULL) : blkdev_get_by_dev(dev, mode, holder, NULL);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { blkdev_put(h, holder); }
#else
typedef struct block_device *u26_lower_t;
static inline struct block_device *u26_lower_bdev(u26_lower_t h) { return h; }
static inline u26_lower_t u26_lower_open(const char *path, dev_t dev, blk_mode_t mode, void *holder)
{
	return path ? blkdev_get_by_path(path, mode, holder) : blkdev_get_by_dev(dev, mode, holder);
}
static inline void u26_lower_close(u26_lower_t h, blk_mode_t mode, void *holder) { blkdev_put(h, mode); }
#endif

/* 6.6: disk_force_media_change takes only the disk; before 5.15 there is none:
 * the SCSI device says so at the next look (sr_check_events) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
#include <linux/major.h>
#define u26_force_media_change(disk) do { \
	if ((disk)->major == SCSI_CDROM_MAJOR) \
		((struct scsi_device *)(disk)->queue->queuedata)->changed = 1; \
} while (0)
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
#define u26_force_media_change(disk) disk_force_media_change(disk, DISK_EVENT_MEDIA_CHANGE)
#else
#define u26_force_media_change(disk) disk_force_media_change(disk)
#endif

/* 6.16: the request says which queue */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define u26_rq_map_kern(rq, buf, len, gfp) blk_rq_map_kern(rq, buf, len, gfp)
#else
#define u26_rq_map_kern(rq, buf, len, gfp) blk_rq_map_kern((rq)->q, rq, buf, len, gfp)
#endif

/* 6.5: release lost its mode argument */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
#define U26_RELEASE_ARGS struct gendisk *disk
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 28)
#define U26_RELEASE_ARGS struct gendisk *disk, fmode_t mode_unused
#else
#define U26_RELEASE_ARGS struct inode *in, struct file *file_unused
#define U26_RELEASE_INODE
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 10, 0)
typedef void u26_release_ret;
#define U26_RELEASE_DONE
#else
typedef int u26_release_ret;
#define U26_RELEASE_DONE 0
#endif

/* 6.4: class attributes take const pointers */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define U26_CLASS_CONST const
#else
#define U26_CLASS_CONST
#endif

/* 3.2: the function that takes the bios of a disk returns nothing */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 4, 0)
#define U26_MKREQ_RET blk_qc_t
#define U26_MKREQ_DONE BLK_QC_T_NONE
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(3, 2, 0)
#define U26_MKREQ_RET void
#define U26_MKREQ_DONE
#else
#define U26_MKREQ_RET int
#define U26_MKREQ_DONE 0
#endif

/* 2.6.34: the functions of a class's file are told which file */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 34)
#define U26_CLASS_ATTR_ARG , U26_CLASS_CONST struct class_attribute *a
#else
#define U26_CLASS_ATTR_ARG
#endif

#endif /* UDF26_COMPAT_H */
