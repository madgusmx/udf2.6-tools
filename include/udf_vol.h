/*
 * udf_vol.h - UDF volume: mount, address translation, space management
 *
 * A udf_vol_t is a mounted UDF logical volume on top of the block cache
 * (udf_bcache.h). It reads the volume structure (anchors, volume descriptor
 * sequence, partition maps, integrity descriptor, metadata partition, file
 * set descriptor, space bitmaps) and translates (partition reference, logical
 * block) addresses to blocks on the medium.
 *
 * Supported partition maps:
 *   type 1 physical                       read/write
 *   type 2 "*UDF Metadata Partition"      read/write (UDF 2.50/2.60)
 *   type 2 "*UDF Virtual Partition" (VAT) detected; read/write in phase F5
 *   type 2 "*UDF Sparable Partition"      relocated packets followed (sparing table)
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_VOL_H
#define UDF_VOL_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "udf_bcache.h"
#include "udf_dev.h"
#include "udf_ondisk.h"

#define UDF_MAX_PMAPS   4
#define UDF_MAX_PARTS   4

typedef enum udf_pm_kind {
    PM_PHYSICAL = 1,
    PM_VIRTUAL,
    PM_SPARABLE,
    PM_METADATA,
} udf_pm_kind_t;

/* A list of expanded extents. */
typedef struct udf_extlist {
    udf_extent_t *v;
    uint32_t      n, cap;
} udf_extlist_t;

/* In-RAM space bitmap. Bit set = block free (4/14.12). */
typedef struct udf_bitmap {
    uint8_t      *bits;
    uint32_t      nbits;            /* blocks covered */
    uint32_t      nfree;
    uint8_t      *avail;            /* allocatable view: like bits, but blocks freed in an
                                       uncommitted epoch stay busy */
    uint8_t      *dirty_blk;        /* per descriptor block: changed since the last commit */
    uint32_t      head;             /* next-fit allocation cursor */
    uint8_t      *sbd;              /* whole Space Bitmap Descriptor as read (header + bits) */
    uint8_t      *fe;               /* metadata bitmap: its file entry block (else NULL) */
    uint32_t      fe_lbn, fe_off;   /* its location and the offset of embedded data */
    bool          embedded;         /* descriptor stored inside the file entry (Windows
                                       does this for small metadata bitmaps) */
    bool          fe_dirty;         /* the file entry changed (size or location) */
    uint32_t      sbd_bytes;
    uint16_t      pref;             /* where the descriptor lives ... */
    udf_extlist_t where;            /* ... and its extents (partition-relative) */
    bool          dirty;
} udf_bitmap_t;

/* Partition Descriptor */
typedef struct udf_part {
    uint16_t number;
    uint32_t access;                /* ACCESS_* */
    uint32_t start, length;         /* blocks */
    uint32_t ubm_lbn, ubm_bytes;    /* unallocated space bitmap, partition-relative (0 bytes = none) */
    uint32_t ust_bytes;             /* unallocated space table (unsupported if non-zero) */
} udf_part_t;

/* Partition map (the index in vol->pmaps[] is the partition reference number) */
#define UDF_VAT_FREE    0xFFFFFFFFu     /* VAT entry: virtual block not used */
#define UDF_VAT_NEW     0xFFFFFFFEu     /* (in RAM) allocated, not written yet: reads as zeros */
#define UDF_VAT_FREED   0xFFFFFFFDu     /* (in RAM) freed in this session: may be reused */

typedef struct udf_pmap {
    udf_pm_kind_t kind;
    uint16_t      partnum;          /* partition number it refers to */
    int           part;             /* index into vol->parts[] */

    /* metadata partition */
    uint32_t      meta_lbn, mirror_lbn, bitmap_lbn;
    uint32_t      alloc_unit;
    uint16_t      align_unit;
    bool          duplicate;        /* mirror holds a full copy of the metadata file */
    bool          dup_flag;         /* ... as the partition map says */
    udf_extlist_t meta, mirror;     /* extents of the metadata / mirror file (physical partition) */
    uint64_t      meta_size;        /* bytes */
    uint8_t      *meta_fe, *mirror_fe;  /* their file entry blocks (to grow the partition) */
    bool          fes_dirty;        /* the partition grew: rewrite both file entries */

    /* virtual partition (write-once media): virtual block -> block of the
     * physical partition, from the Virtual Allocation Table */
    uint32_t     *vat;
    uint32_t      vat_n;
    uint64_t      vat_block;        /* medium block of the VAT's file entry */
    uint8_t      *vat_fe;           /* that file entry (template for the next VAT) */
    uint8_t      *vat_hdr;          /* the VAT header (idem) */
    uint16_t      vat_hdr_len;

    /* sparable partition (CD-RW/DVD-RW as Windows formats them): packets
     * relocated to a spare area, recorded in the sparing table (UDF 2.2.12) */
    uint16_t      packet;           /* packet length, blocks */
    uint8_t       ntables;          /* copies of the sparing table */
    uint32_t      table_size;       /* bytes */
    uint32_t      table_loc[4];     /* medium blocks */
    uint8_t      *stable;           /* the table, as read (whole blocks), to rewrite it */
    uint32_t      stable_blocks;
    uint16_t      nspare;           /* entries in the table */
    bool          stable_dirty;     /* an entry changed: rewrite every copy */
    uint8_t      *stable_old[8];    /* replaced tables, freed at unmount (readers may hold them) */
    int           nstable_old;
} udf_pmap_t;

typedef struct udf_vol {
    udf_dev_t      dev;
    udf_bcache_t  *bc;
    uint32_t       bs;
    bool           rw;

    uint64_t       anchor;          /* block of the anchor used */
    uint32_t       mvds_loc, mvds_len, rvds_loc, rvds_len;   /* blocks */

    uint8_t       *pvd, *lvd, *iuvd;     /* raw descriptors (one block each) */
    uint32_t       pvd_lba;              /* where the primary volume descriptor was read */
    uint32_t       lvd_loc;
    udf_part_t     parts[UDF_MAX_PARTS];
    uint32_t       part_loc[UDF_MAX_PARTS];
    int            nparts;
    udf_pmap_t     pmaps[UDF_MAX_PMAPS];
    int            npmaps;
    int            phys_pref;       /* partition reference of the physical partition */
    int            meta_pref;       /* ... of the metadata partition, or -1 */
    int            virt_pref;       /* ... of the virtual (VAT) partition, or -1 */
    int            file_pref;       /* where file entries and directories live */
    uint16_t       domain_rev;      /* UDF revision in the LVD domain identifier */
    uint16_t       serial;          /* tag serial number of the volume's descriptors (Windows' chkdsk insists) */
    unsigned       broken;          /* opened with opt->check: UDF_BROKEN_*, made up in RAM */
#define UDF_BROKEN_MVDS     0x01    /* main volume descriptor sequence (the reserve one was used) */
#define UDF_BROKEN_LVID     0x02    /* integrity descriptor */
#define UDF_BROKEN_BITMAP   0x04    /* space bitmap of the physical partition (all blocks "free") */
#define UDF_BROKEN_MBITMAP  0x08    /* metadata bitmap (idem) */
#define UDF_BROKEN_META     0x10    /* metadata file's entry (the mirror's was used) */
#define UDF_BROKEN_MIRROR   0x20    /* metadata mirror file's entry */

    /* Logical Volume Integrity Descriptor (current = last in the sequence) */
    uint8_t       *lvid;            /* one block */
    uint32_t       lvid_loc;        /* its block */
    uint32_t       lvid_seq_loc, lvid_seq_len;
    bool           lvid_open;       /* found open at mount (not cleanly unmounted) */
    uint64_t       next_unique_id;
    uint32_t       num_files, num_dirs;

    /* Write-once (VAT) volumes, mounted read-write: everything is appended.
     * Block numbers are relative to the physical partition. */
    bool           append;
    uint32_t       nwa;             /* next block to allocate */
    uint32_t       frozen_end;      /* blocks below are committed or being committed: never rewritten */
    uint32_t       prev_vat;        /* the last VAT recorded (0xFFFFFFFF = none) */
    uint64_t         session_head;  /* write-once: open session to start with VRS + anchor (0 = none) */
    uint16_t       min_read, min_write, max_write;

    /* File Set Descriptor */
    udf_lbaddr_t   fsd_loc;
    uint8_t       *fsd;
    udf_lbaddr_t   root;
    udf_lbaddr_t   stream_root;     /* system stream directory, lbn 0 pref 0xFFFF if none */

    /* Damaged zones (zones.c): the Non-Allocatable Space Stream */
    udf_lbaddr_t   sysdir_loc;      /* system stream directory we write (pref 0xFFFF: none yet) */
    uint8_t       *sysdir_data;     /* its FIDs as read (other streams are kept) */
    uint32_t       sysdir_len;
    udf_lbaddr_t   nas_loc;         /* the stream's entry (pref 0xFFFF: none yet) */
    bool           zones_dirty;     /* zones changed since they were last recorded */
    pthread_mutex_t fail_mu;        /* failed writes reported by the cache's writer */
    struct udf_failed_run { uint64_t lba; uint32_t count; int err; } *fails;
    /* a run of damaged areas (a scratch, a sticker): a failure within
     * UDF_ZCHAIN_NEAR skip units of the run, on either side, belongs to it:
     * the run grows toward it, the gap included, by 1, 2, 4, then 8 units
     * (three of each size); a commit that succeeds starts over at 1. New
     * data is not placed within UDF_ZCHAIN_NEAR units of the run while
     * there is room elsewhere. */
#define UDF_ZCHAIN_NEAR 8
    uint64_t       zchain_start, zchain_end;    /* the run [start, end), medium blocks (end 0: none) */
    unsigned       zchain_level, zchain_count;
    /* written in order (quick-formatted DVD-RW, write-once): damage at the
     * next writable block cannot be stepped over; nothing past it can be
     * recorded (0: not blocked) */
    uint64_t       seq_blocked;
    size_t         nfails, capfails;
    /* filesystem layer: move everything in [start, start+len) out, then
     * record it as damaged (udf_vol_add_damaged); -ENOTSUP if it cannot */
    int          (*fs_relocate)(struct udf_vol *vol, void *arg, uint64_t start, uint32_t len);
    char           volume_id[128];

    udf_bitmap_t   phys_bm;         /* unallocated space of the physical partition */
    udf_bitmap_t   meta_bm;         /* metadata bitmap file (metadata partition blocks) */

    /* Write state (space.c). fs_lock serializes filesystem changes and the
     * commit snapshot; it is never held while waiting for the medium. */
    pthread_mutex_t fs_lock;
    struct udf_pending_free *pending;
    size_t         npending, cap_pending;
    bool           changed;         /* something changed since mount */
    bool           lvid_marked_open;
    uint64_t       change_gen;      /* bumped by every change (udf_vol_mark_changed) */
    uint64_t       snap_gen;        /* change_gen written out by the last snapshot */
    uint64_t       closed_gen;      /* change_gen when the volume was last marked closed while idle */
    bool           closing;
    bool           finished;        /* udf_vol_finish was done */
    bool             close_disc;    /* close the DVD-RW at unmount */
    void         (*fs_snapshot)(struct udf_vol *vol, void *arg);   /* filesystem layer hook */
    void          *fs_snapshot_arg;
} udf_vol_t;

/* Allocation spaces */
typedef enum udf_space {
    UDF_SPACE_DATA = 0,             /* file contents: the physical partition */
    UDF_SPACE_META,                 /* file entries, directories: metadata partition if any */
} udf_space_t;

typedef struct udf_vol_options {
    bool             read_only;
    bool             force;         /* mount read-write even if the volume was not closed */
    bool             check;         /* fsck.udf26: go on without the integrity descriptor or a bitmap (vol->broken) */
    bool             close_disc;    /* DVD-RW written in order: close it at unmount (readable everywhere) */
    udf_bc_config_t *cache;         /* NULL = defaults */
} udf_vol_options_t;

/* Mount / unmount. Return 0 or -errno; error details go to stderr. */
int  udf_vol_open(const char *path, const udf_vol_options_t *opt, udf_vol_t **out);
int  udf_vol_close(udf_vol_t *vol);
/* The first half of closing: the final commit and the closing of the session;
 * nothing is freed, so that a monitor can still look. udf_vol_close follows. */
int  udf_vol_finish(udf_vol_t *vol);

/*
 * Translate (pref, lbn) to a medium block. *contig receives how many
 * consecutive blocks from there are also consecutive on the medium (>= 1).
 */
/* Blocks from lbn on that are contiguous on the medium. In a metadata
 * partition a run must not cross from one extent of the metadata (or
 * mirror) file to the next: the Linux kernel maps only the start of each
 * extent and assumes the rest follows physically. Other partitions:
 * UINT32_MAX. */
uint32_t udf_vol_contig(udf_vol_t *vol, uint16_t pref, uint32_t lbn);
int  udf_vol_map(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint64_t *block, uint32_t *contig);

/* Read/write count logical blocks of a partition through the cache. */
int  udf_vol_read(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t count, void *buf);
int  udf_vol_write(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t count, const void *buf,
                   udf_bc_class_t cls);
/* Modify len bytes at offset off of one logical block (flags: UDF_BC_F_NEW). */
int  udf_vol_write_partial(udf_vol_t *vol, uint16_t pref, uint32_t lbn, uint32_t off, uint32_t len,
                           const void *buf, udf_bc_class_t cls, unsigned flags);

/* Expand the allocation descriptors of a (E)FE into extents, following AEDs. */
/* Space a partition reference allocates from: META for the metadata or
 * virtual partition (file entries, directories), DATA for the physical one. */
udf_space_t udf_vol_space_of(const udf_vol_t *vol, uint16_t pref);

/* On a write-once volume, is this block committed (to be copied, not rewritten)? */
bool udf_vol_immutable(const udf_vol_t *vol, uint16_t pref, uint32_t lbn);

int  udf_vol_fe_extents(udf_vol_t *vol, const uint8_t *fe, uint16_t fe_pref, udf_extlist_t *out);

/* Read a whole small file described by an (E)FE (metadata bitmap, VAT...). */
int  udf_vol_read_fe_data(udf_vol_t *vol, const uint8_t *fe, uint16_t fe_pref, uint8_t **data,
                          uint64_t *size);

int  udf_extlist_push(udf_extlist_t *l, udf_extent_t e);
void udf_extlist_free(udf_extlist_t *l);

/* Free blocks of the space that new file data is allocated from. */
uint64_t udf_vol_free_blocks(const udf_vol_t *vol);
/* Free blocks of the physical partition kept for moving contents out of
 * damaged areas (media rewritten in place): new file data gets "no space"
 * before it takes them, so a failed write can always be relocated. */
uint64_t udf_vol_reserve(const udf_vol_t *vol);
/* Free blocks new file data may still take in the physical partition. */
uint64_t udf_vol_data_avail(const udf_vol_t *vol);

/* A damaged zone [start, start+len) (medium blocks, whole skip units): the
 * device refuses I/O there, free blocks in it become allocated and blocks
 * freed later in it stay allocated. Recorded on the medium at the next
 * commit. Data still in the zone is the caller's to rescue. */
int udf_vol_add_damaged(udf_vol_t *vol, uint64_t start, uint64_t len);

/* Read the recorded zones at mount (zones.c); record them at a commit. */
int udf_vol_load_zones(udf_vol_t *vol);
int udf_vol_write_zones(udf_vol_t *vol);
/* An Extended File Entry with `ads` (or, AD_IN_ICB, contents) in block b; a
 * File Identifier Descriptor at f (zeroed by the caller), returns its length. */
void udf_vol_make_efe(udf_vol_t *vol, uint8_t *b, uint32_t loc, uint8_t ftype, uint16_t flags, uint64_t info,
                      uint64_t blocks, const uint8_t *ads, uint32_t adlen);
uint32_t udf_vol_make_fid(udf_vol_t *vol, uint8_t *f, uint8_t chars, udf_lbaddr_t icb, const uint8_t *fi,
                          uint8_t fil, uint32_t loc);
/* Rewrite every copy of the sparing tables that changed. */
int udf_vol_write_sparing(udf_vol_t *vol);
/* Failed writes (zones.c): the cache's on_error hook queues them; each
 * snapshot discards their skip units and moves the contents out. */
void udf_vol_write_failed_cb(void *arg, uint64_t lba, uint32_t count, int err);
void udf_vol_handle_failures(udf_vol_t *vol);
/* What in [s, s+n) cannot be moved yet (NULL: nothing). */
const char *udf_vol_unit_fixed(udf_vol_t *vol, uint64_t s, uint64_t n);

/* Write-once volume being appended to: the partition block where data
 * stops (the drive's recordable end, less room for the last VAT); free
 * space shown and ENOSPC agree on it. */
uint64_t udf_vol_append_limit(const udf_vol_t *vol);

/*
 * Space management (space.c). Call with vol->fs_lock held.
 *
 * udf_vol_alloc: allocate up to `want` contiguous blocks, preferably at
 * `goal` (UINT32_MAX = continue where the last allocation ended). On success
 * *lbn is the first block (partition-relative, partition reference
 * udf_vol_space_pref()) and *got >= 1 the number allocated.
 */
int      udf_vol_alloc(udf_vol_t *vol, udf_space_t sp, uint32_t want, uint32_t goal,
                       uint32_t *lbn, uint32_t *got);
/* Allocate exactly `count` contiguous blocks starting at a multiple of `align`. */
int      udf_vol_alloc_aligned(udf_vol_t *vol, udf_space_t sp, uint32_t count, uint32_t align,
                               uint32_t *lbn);
/* Grow the metadata partition by at least `blocks` (done by udf_vol_alloc on demand). */
int      udf_vol_grow_meta(udf_vol_t *vol, uint32_t blocks);
/* Replace a whole bitmap (fsck.udf26): bit set in `used` = block in use. The
 * metadata partition's may change its size. */
int      udf_vol_set_bitmap(udf_vol_t *vol, udf_space_t sp, const uint8_t *used, uint32_t nbits);
/* Free blocks; they become allocatable once the current epoch is committed. */
int      udf_vol_free(udf_vol_t *vol, udf_space_t sp, uint32_t lbn, uint32_t count);
uint16_t udf_vol_space_pref(const udf_vol_t *vol, udf_space_t sp);
/* A new unique ID for a file entry (4/14.9.20, UDF 3.2.1.1). */
uint64_t udf_vol_new_unique_id(udf_vol_t *vol);
/* Mark the volume changed (the first commit then records the LVID as open). */
void     udf_vol_touch(udf_vol_t *vol);

/* Internal: block cache callbacks installed by udf_vol_open(). */
void     udf_vol_snapshot_cb(udf_bcache_t *bc, void *arg);
void     udf_vol_committed_cb(void *arg, uint64_t epoch);
void     udf_vol_idle_cb(void *arg);

/* Something changed on the volume that the next commit must record. */
static inline void udf_vol_mark_changed(udf_vol_t *vol)
{
    vol->changed = true;
    vol->change_gen++;
}
int      udf_vol_space_init(udf_vol_t *vol);
void     udf_vol_space_fini(udf_vol_t *vol);
int      udf_vol_write_lvid(udf_vol_t *vol, bool close);

#endif /* UDF_VOL_H */
