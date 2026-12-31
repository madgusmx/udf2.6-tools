/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26_core.h - Portable core of the udf26 file system: UDF 2.01/2.50/2.60
 * on-disk structures, parsed from blocks in memory.
 *
 * Conservative C (C89: declarations at the top of blocks, no // comments,
 * no kernel API) so that the same core builds for every kernel generation,
 * down to 2.2/2.4 with gcc 2.95. The glue layer provides udf26_port.h:
 * the types u8, u16, u32, u64, s64 and memcpy, memset, memcmp.
 *
 * Offsets in bytes within each descriptor (ECMA-167 3rd edition, OSTA UDF 2.60).
 */
#ifndef UDF26_CORE_H
#define UDF26_CORE_H

#include "udf26_port.h"

/* little-endian fields at a byte offset (any alignment) */
#define U26_G16(p, o) ((u16)(((const u8 *)(p))[(o)] | ((const u8 *)(p))[(o) + 1] << 8))
#define U26_G32(p, o) ((u32)U26_G16(p, o) | (u32)U26_G16(p, (o) + 2) << 16)
#define U26_G64(p, o) ((u64)U26_G32(p, o) | (u64)U26_G32(p, (o) + 4) << 32)

#define U26_ANCHOR          256
#define U26_MAX_PMAPS       8

/* tag identifiers */
enum {
	U26_PVD = 1, U26_AVDP = 2, U26_VDP = 3, U26_IUVD = 4, U26_PD = 5, U26_LVD = 6,
	U26_USD = 7, U26_TD = 8, U26_LVID = 9,
	U26_SBD = 264, U26_FSD = 256, U26_FID = 257, U26_AED = 258, U26_FE = 261, U26_EFE = 266
};

/* file types (ICB tag) */
enum {
	U26_FT_DIR = 4, U26_FT_FILE = 5, U26_FT_BLOCKDEV = 6, U26_FT_CHARDEV = 7, U26_FT_FIFO = 9,
	U26_FT_SOCKET = 10, U26_FT_SYMLINK = 12, U26_FT_STREAMDIR = 13
};

/* allocation descriptor and extent types */
enum { U26_AD_SHORT = 0, U26_AD_LONG = 1, U26_AD_EXT = 2, U26_AD_IN_ICB = 3 };
enum { U26_EXT_RECORDED = 0, U26_EXT_ALLOCATED = 1, U26_EXT_UNALLOCATED = 2, U26_EXT_NEXT = 3 };

/* ICB tag flags (beyond the AD type) */
#define U26_ICBF_SETUID     0x0040
#define U26_ICBF_SETGID     0x0080
#define U26_ICBF_STICKY     0x0100

/* FID characteristics */
#define U26_FIDC_HIDDEN     0x01
#define U26_FIDC_DIRECTORY  0x02
#define U26_FIDC_DELETED    0x04
#define U26_FIDC_PARENT     0x08

enum u26_pm_kind { U26_PM_PHYS, U26_PM_META, U26_PM_VIRT, U26_PM_SPAR };

struct u26_ext {
	u32 lbn;                    /* in partition `pref` */
	u32 len;                    /* blocks */
	u16 pref;
	u8  type;                   /* U26_EXT_* */
};

struct u26_pmap {
	enum u26_pm_kind kind;
	u16 partnum;
	u32 start, length;          /* the partition, in blocks */
	u32 access;                 /* partition access type: 1 read-only, 2 write-once, 3 rewritable, 4 overwritable */
	u32 bm_bytes, bm_lbn;       /* unallocated space bitmap (bm_bytes 0: none) */
	u32 bitmap_file;            /* metadata: the bitmap file's entry, or 0xFFFFFFFF */
	int dup;                    /* metadata: the mirror is a separate copy (set by the glue) */
	int phys;                   /* metadata: index of the physical map it lives in */
	u32 meta_file, mirror_file; /* metadata: the files' entries (physical partition) */
	struct u26_ext *meta;       /* metadata: the metadata file's extents (filled by the glue) */
	u32 nmeta, meta_cap;        /* meta_cap: room in meta[] (the partition grows into it) */
	u32 alloc_unit, align_unit; /* metadata: allocation and alignment units (blocks) */
	u32 *vat;                   /* virtual: VAT entries, virtual block -> physical partition block */
	u32 nvat;
	u16 packet;                 /* sparable: packet length (blocks) */
	u8  ntables;                /* sparable: copies of the sparing table */
	u32 table_size;             /* sparable: bytes */
	u32 table_loc[4];           /* sparable: medium blocks */
	u32 *spare;                 /* sparable: pairs (original packet, partition-relative; spare, medium block) */
	u32 nspare;
};

/* What the volume descriptor sequence tells (filled by u26_vds_add). */
struct u26_vds {
	u8  lvd[2048];              /* logical volume descriptor (its first block) */
	int have_lvd;
	struct { u16 num; u32 start, length, access, bm_bytes, bm_lbn; } pd[U26_MAX_PMAPS];
	int npd;
	u32 pvd_num;
	u8  volid[32];              /* PVD volume identifier (dstring) */
};

/* The volume, as far as the core is concerned. */
struct u26_app;
struct u26_vol {
	unsigned bs, bits;          /* block size, log2 */
	struct u26_app *app;        /* write-once, mounted to write: every change appended (else NULL) */
	struct u26_pmap pmaps[U26_MAX_PMAPS];
	int npmaps;
	u32 fsd_lbn;
	u16 fsd_pref;
	u32 lvid_loc, lvid_len;     /* integrity sequence (blocks) */
	u16 serial;                 /* tag serial number: of every descriptor (Windows' chkdsk insists) */
};

/* A file entry, decoded. */
struct u26_fe {
	u8  ftype, adtype;
	u16 icbflags;               /* without the AD type */
	u32 uid, gid, perms;        /* uid/gid 0xFFFFFFFF: not recorded */
	u16 links;
	u64 size, blocks;
	const u8 *atime, *mtime, *ctime;    /* raw timestamps (12 bytes) */
	u32 ad_off, ad_len;         /* allocation descriptors, or embedded data */
};

/* A directory entry, decoded. */
struct u26_fid {
	u8  chars;
	const u8 *name;             /* CS0 */
	u8  name_len;
	u32 lbn;                    /* its file entry */
	u16 pref;
};

/* descriptors */
int  u26_tag_ok(const u8 *b, unsigned bs, int ident, u32 loc);
int  u26_avdp(const u8 *b, u32 *main_loc, u32 *main_len, u32 *res_loc, u32 *res_len);
/* One block of the volume descriptor sequence: 1 = end of sequence, 0 = go on, < 0 bad. */
int  u26_vds_add(struct u26_vds *v, const u8 *b, unsigned bs, u32 loc);
int  u26_parse_lvd(struct u26_vol *vol, const struct u26_vds *v, unsigned bs);
/* Free and total blocks from an integrity descriptor block. */
int  u26_lvid_space(const struct u26_vol *vol, const u8 *b, unsigned bs, u64 *free_blocks, u64 *total);
int  u26_fsd_root(const u8 *b, unsigned bs, u32 loc, u32 *root_lbn, u16 *root_pref);

/* mapping a partition block to a medium block */
int  u26_map(const struct u26_vol *vol, u16 pref, u32 lbn, u64 *block);

/* file entries */
int  u26_parse_fe(const u8 *b, unsigned bs, u32 loc, struct u26_fe *fe);
/*
 * Allocation descriptors b[off, off+len) of type adtype (short ones belong
 * to partition pref): calls add(ctx, ext) for each; returns 0, or 1 with
 * *next set when the list continues in an allocation extent descriptor.
 */
int  u26_parse_ads(const u8 *b, u32 off, u32 len, int adtype, u16 pref, unsigned bs,
		   int (*add)(void *ctx, const struct u26_ext *e), void *ctx, struct u26_ext *next);
/* An allocation extent descriptor at loc: where its descriptors are. */
int  u26_aed(const u8 *b, unsigned bs, u32 loc, u32 *off, u32 *len);
/* Metadata file entry: its extents (short ADs, recorded) into out[max]. */
int  u26_meta_extents(const u8 *b, unsigned bs, u32 loc, struct u26_ext *out, u32 max, u32 *n);

/* write-once volumes: the Virtual Allocation Table (UDF 2.2.11) */
#define U26_FT_VAT20        248
#define U26_VAT_FREE        0xFFFFFFFFu     /* VAT entry: virtual block not used */
#define U26_VAT_NEW         0xFFFFFFFEu     /* (in memory) taken, not written yet: no place on the disc */
/* An entry at loc (physical partition) that holds a UDF 2.x VAT: 1, else 0. */
int  u26_is_vat_fe(const u8 *b, unsigned bs, u32 loc);
/* The VAT's contents v[0, size): where its entries start, how many. */
int  u26_vat_entries(const u8 *v, u64 size, u32 *first, u32 *n);

/* sparable partitions (UDF 2.2.9, 2.2.12): one copy of the sparing table,
 * in t[0, size) as read from table_loc: the remapped packets into out[2*max] */
int  u26_sparing_table(const u8 *t, u32 size, unsigned bs, u32 loc, u32 *out, u32 max, u32 *n);

/* directories and names */
/* The FID at d[o]: its length (0: none there). */
u32  u26_fid(const u8 *d, u32 o, u32 n, struct u26_fid *f);
int  u26_cs0_to_utf8(const u8 *in, int len, char *out, int outlen);
int  u26_dstring(const u8 *src, int slen, char *out, int outlen);
/* Symbolic link contents (path components) to a path; its length or < 0. */
int  u26_symlink(const u8 *d, u32 n, char *out, int cap);

/* time */
void u26_time(const u8 *t, s64 *sec, long *nsec);

/* mode bits (S_I* values are the same on every Unix) */
unsigned u26_mode_bits(u32 perms, u16 icbflags);

/* ---- writing (K2) ---- */

/* A file entry to write (all times set to sec/nsec). */
struct u26_fe_new {
	int efe;                    /* extended file entry (UDF 2.50+) */
	u8  ftype;
	u16 icbflags;               /* with the AD type */
	u32 uid, gid, perms;
	u16 links;
	u64 size, blocks, unique;
	s64 sec;
	long nsec;
	u32 parent_lbn;
	u16 parent_pref;
};

/* The tag of descriptor b[0, len): identifier, version (2: UDF 2.01, 3: 2.50+),
 * location, CRC over len - 16 bytes, checksum. The version's high 16 bits:
 * the tag serial number (0: the one in b stays). */
void u26_tag_set(u8 *b, int ident, u32 version, u32 loc, u32 len);
/* A timestamp in UTC. */
void u26_put_time(u8 *t, s64 sec, long nsec);
/* A UTF-8 name to OSTA CS0 (8-bit when it fits, else 16-bit): its length,
 * -U26_EINVAL (malformed UTF-8) or -U26_ENAMETOOLONG. */
int  u26_utf8_to_cs0(const char *in, int len, u8 *out, int outmax);
/* File identifier descriptors: the length of one with a CS0 name of
 * name_len bytes; writing one at d (its block loc): its length. */
u32  u26_fid_len(u32 name_len);
u32  u26_put_fid(u8 *d, u32 version, u32 loc, u8 chars, const u8 *name, u8 name_len, u32 lbn, u16 pref,
		 u32 unique, unsigned bs);
/* Allocation descriptors (len in bytes, type U26_EXT_*). */
void u26_put_short_ad(u8 *p, u32 bytes, int type, u32 lbn);
void u26_put_long_ad(u8 *p, u32 bytes, int type, u32 lbn, u16 pref);
/* A file entry in block b (zeroed first): returns where its allocation
 * descriptors (or embedded data) go; then u26_fe_finish with their length. */
u32  u26_put_fe(u8 *b, unsigned bs, const struct u26_fe_new *f);
void u26_fe_finish(u8 *b, int efe, u32 version, u32 loc, u32 ea_len, u32 ad_len);

/* A space bitmap descriptor, held whole in memory (sbd[0, bytes): its
 * 24-byte header, then one bit per block, 1 = free). Changes are tracked as
 * the byte range [dirty_lo, dirty_hi) of sbd: the glue writes back the
 * blocks it covers (after u26_bm_seal) and clears dirty_hi. */
struct u26_bitmap {
	u8  *sbd;
	u32 bytes, nbits, nfree;
	u32 dirty_lo, dirty_hi;
};
int  u26_bm_init(struct u26_bitmap *bm, u8 *sbd, u32 bytes, unsigned bs, u32 loc);
/* First free run at or after goal (then from the start), up to want blocks. */
int  u26_bm_alloc(struct u26_bitmap *bm, u32 goal, u32 want, u32 *lbn, u32 *got);
void u26_bm_free(struct u26_bitmap *bm, u32 lbn, u32 count);
/* Exactly n free blocks in a row starting at a multiple of align. */
int  u26_bm_alloc_run(struct u26_bitmap *bm, u32 align, u32 n, u32 *lbn);
/* Rebuild the descriptor's tag before it is written back. */
void u26_bm_seal(struct u26_bitmap *bm, unsigned bs);

/* The integrity descriptor's changing parts. */
struct u26_lvid {
	int closed;
	u64 unique;                 /* next unique ID */
	u32 free[U26_MAX_PMAPS];    /* per partition map; 0xFFFFFFFF: not kept */
	u32 np;
	u32 nfiles, ndirs;
};
int  u26_lvid_read(const u8 *b, unsigned bs, u32 loc, struct u26_lvid *l);
/* Update block b in place (sizes, revisions and the rest are kept). */
int  u26_lvid_write(u8 *b, unsigned bs, u32 loc, const struct u26_lvid *l, s64 sec, long nsec);

/* Mark the FID at d (its block loc) deleted. */
void u26_fid_delete(u8 *d, u32 loc);
/* In directory data d[0, n): a deleted entry exactly need bytes long to
 * reuse (1, *off set), else 0 with *off at the end of the entries. */
int  u26_dir_slot(const u8 *d, u32 n, u32 need, u32 *off);

/* Space per partition map (index = pref): bitmaps the glue loaded; NULL
 * where the partition is not writable. */
struct u26_space {
	struct u26_bitmap *bm[U26_MAX_PMAPS];
	struct u26_app *app;        /* write-once: blocks come from the next writable one */
	struct u26_pmap *app_vpm;   /* write-once: the virtual map */
	u32 app_plen;               /* write-once: the physical partition's length */
	int (*grow)(void *ctx, u16 pref, u32 want);     /* a full partition grows (metadata) */
	void *grow_ctx;
};
int  u26_space_alloc(struct u26_space *sp, u16 pref, u32 goal, u32 want, u32 *lbn, u32 *got);
/* The medium block where (pref, lbn) is to be written. As u26_map, except on
 * a write-once volume (vol->app): a virtual block already on the disc moves
 * to the next writable block (its VAT entry follows); a physical block on
 * the disc is -U26_EROFS (it cannot be written again). Every write goes
 * through it. */
int  u26_wmap(const struct u26_vol *vol, u16 pref, u32 lbn, u64 *block);
void u26_space_free(struct u26_space *sp, u16 pref, u32 lbn, u32 count);

/* A file's extents (lengths in blocks, as parsed), in ext[0, n) of an array
 * of cap the glue owns; data goes to partition dpref; goal: where a file
 * without blocks starts looking (its entry). */
struct u26_file {
	struct u26_ext *ext;
	u32 n, cap;
	u64 size;
	u16 dpref;
	u32 goal;
};
/* The extent holding file block fblock, from it on: 1, or 0 past the end. */
int  u26_file_map(const struct u26_file *f, u32 fblock, struct u26_ext *out);
/* Blocks for file block fblock on: inside the file an existing block or a
 * hole filled with one block; past the end a hole up to fblock, then up to
 * want new blocks near the previous ones. *lbn, *got: what fblock maps to. */
int  u26_file_alloc(struct u26_file *f, struct u26_space *sp, unsigned bs, u32 fblock, u32 want, u32 *lbn,
		    u32 *got);
/* Set the size: blocks past it freed, or a hole up to it when it grows. */
int  u26_file_truncate(struct u26_file *f, struct u26_space *sp, unsigned bs, u64 size);
/* Recorded blocks (the entry's "logical blocks recorded"). */
u64  u26_file_recorded(const struct u26_file *f);
/* The extents as allocation descriptors into out[0, room): short when all
 * are in the entry's partition, else long. -U26_ENOSPC if they do not fit. */
int  u26_file_ads(const struct u26_file *f, u16 fe_pref, unsigned bs, u8 *out, u32 room, u32 *len, int *adtype);

/* Block I/O the glue provides: one block of vol->bs bytes, medium block number. */
struct u26_io {
	void *ctx;
	int (*read)(void *ctx, u64 block, u8 *buf);
	int (*write)(void *ctx, u64 block, const u8 *buf);
	void *(*alloc)(void *ctx, u32 bytes);
	void (*free)(void *ctx, void *p);
};

/* A file entry, loaded to be changed (f.ext and idata: arrays of the
 * glue, f.cap extents and vol->bs bytes). */
struct u26_node {
	u32 lbn;
	u16 pref;
	u32 tagver;                 /* for u26_tag_set: the entry's version, the volume's serial */
	int efe, inicb, readonly;   /* readonly: more extents than this code rewrites */
	u8  ftype;
	u16 icbflags;               /* without the AD type */
	u32 uid, gid, perms, ea_len;
	u16 links;
	u64 unique;
	s64 atime, mtime, ctime;
	long atime_ns, mtime_ns, ctime_ns;
	u32 parent_lbn;             /* new entries: the ICB tag's parent */
	u16 parent_pref;
	struct u26_file f;
	u8 *idata;                  /* in-ICB contents */
	u32 *aed;                   /* allocation extent descriptor blocks (node's partition), via io->alloc */
	u32 naed, aedcap;
	struct u26_space *sp;       /* where blocks come from and go back (NULL: read-only) */
};
/* Fill a node's fields (not its extents or contents) from an entry already
 * parsed: b its block, fe what u26_parse_fe gave. */
void u26_node_meta(const struct u26_vol *vol, struct u26_node *n, const u8 *b, const struct u26_fe *fe, u16 pref, u32 lbn);
/* Record an allocation extent descriptor block of the node (as its list is read). */
int  u26_node_aed_push(const struct u26_io *io, struct u26_node *n, u32 lbn);
/* The node's blocks, descriptor blocks and entry go back to n->sp. */
void u26_node_free_space(struct u26_node *n, unsigned bs);
/* Unix mode bits to UDF permissions and ICB flags (setuid, setgid, sticky). */
void u26_mode_to_perms(unsigned mode, u32 *perms, u16 *icbflags);
/* b: a block buffer of the caller (scratch). */
int  u26_node_load(const struct u26_vol *vol, const struct u26_io *io, u16 pref, u32 lbn, struct u26_node *n, u8 *b);
/* Write the entry (allocation descriptors continued in allocation extent
 * descriptors when they do not fit): fresh = a new one (else the block is read and patched,
 * keeping its extended attributes and what this code does not know). */
int  u26_node_store(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *n, u8 *b, int fresh);
/* Before a file takes blocks for data: the allocation extent descriptors its
 * entry would need with more extents than now, so that storing it cannot
 * fail on a full volume. (What is left over goes back when it is stored:
 * a change of n->naed makes the node dirty.) */
int  u26_node_reserve(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *n, u32 more);
/* A directory's contents into d[0, cap) (cap a whole number of blocks). */
int  u26_dir_load(const struct u26_vol *vol, const struct u26_io *io, const struct u26_node *dir, u8 *d, u32 cap);
/* Add an entry for (pref, lbn) named name (CS0): reuses a deleted slot of
 * the same length or appends, moves embedded contents out to blocks when
 * they outgrow the entry, allocates blocks in the directory's own
 * partition (dir->f.dpref), writes what changed and the directory's entry.
 * d: its contents as u26_dir_load gave them, with room (cap) for one more
 * entry rounded up to a block. */
int  u26_dir_insert(const struct u26_vol *vol, const struct u26_io *io, struct u26_space *sp, struct u26_node *dir,
		    u8 *d, u32 cap, const u8 *name, u8 name_len, u8 chars, u32 lbn, u16 pref, u32 unique, u8 *b);
/* Mark the entry at d[off] deleted and write it. */
int  u26_dir_remove(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *dir, u8 *d, u32 cap, u32 off,
		    u8 *b);

/* What a writable mount keeps: the bitmaps (index = partition map), where
 * they go back, and the integrity descriptor. */
#define U26_RW_BM_EXTS 16
struct u26_rw_bm {
	struct u26_bitmap bm;
	int loaded, embedded, phys;     /* phys: the partition map its blocks are in */
	u8 *buf;                        /* the descriptor, whole (not embedded) */
	u32 nbytes, bufcap;
	struct u26_ext ext[U26_RW_BM_EXTS];
	u32 next;
	u8 *fe;                         /* bitmap file entry (metadata) */
	u64 fe_blk;
	u32 fe_lbn, fe_off;
};
/* Write-once (DVD-R, DVD+R, BD-R, CD-R: a virtual partition and its VAT):
 * blocks are taken at nwa onward, in the physical partition, and nothing
 * before frozen is written again. A commit (u26_rw_sync) appends the VAT,
 * in the last block of a write unit, and freezes what was written: the glue
 * then records [its frozen before the commit, rec_end) on the disc, in order
 * (blocks it was not given: zeros), and goes on at nwa. */
struct u26_app {
	int virt, phys;             /* the maps: virtual, and the physical one it is in */
	u32 nwa, frozen;            /* physical partition blocks */
	u32 rec_end;                /* after a commit: the block after the VAT's entry */
	u32 unit, skew, gap;        /* write unit (blocks), counted from skew (a medium block: a CD's track start);
	                               blocks a drive may skip after a commit */
	u32 prev_vat;               /* the VAT's entry on the disc (partition block) */
	u32 nfiles, ndirs;          /* as the VAT header tells them */
	u32 vatcap, *orig_vat, orig_n; int own_vat;  /* room in the map's vat[] (ours); the glue's array, given back */
	u8 *fe, *hdr;               /* the VAT's file entry (a block), its header */
	u32 hdrlen;
	int changed;
};
struct u26_rw {
	struct u26_rw_bm bm[U26_MAX_PMAPS];
	struct u26_app app_s, *app; /* write-once (u26_rw_setup_app), or NULL */
	struct u26_space sp;
	struct u26_vol *vol;
	const struct u26_io *io;
	int meta;                       /* the metadata map, or -1 */
	u8 *lvid;
	u64 lvid_blk;
	struct u26_lvid lv;
};
/* Load what writing needs (vol parsed, metadata extents loaded): refuses
 * (-U26_EROFS) write-once, sparable, read-only partitions and a separate
 * metadata mirror; -U26_EUCLEAN if the volume was left open. */
int  u26_rw_setup(struct u26_rw *rw, struct u26_vol *vol, const struct u26_io *io);
/* The same for a write-once volume (one virtual map, VAT loaded): vat_blk,
 * the medium block of the VAT's entry; next, the disc's next writable block
 * (0: unknown, after the VAT); unit, the write unit (16 DVD, 32 BD, a CD's
 * packet), its units counted from medium block skew (a CD's track start); gap, link blocks a drive may skip after a commit (DVD-R: 0 to 16). */
int  u26_rw_setup_app(struct u26_rw *rw, struct u26_vol *vol, const struct u26_io *io, u64 vat_blk, u64 next,
		      u32 unit, u32 skew, u32 gap);
/* The metadata partition grows by at least want blocks (u26_space_alloc
 * does it by itself when the metadata partition is full): a run of the
 * physical partition, aligned to its units, added to the metadata file and
 * its mirror entry, and as free bits to the metadata bitmap (moved out of
 * its entry into blocks of its own when it no longer fits). */
int  u26_meta_grow(struct u26_rw *rw, u32 want);
void u26_rw_release(struct u26_rw *rw, const struct u26_io *io);
/* Write back the changed bitmap blocks and the integrity descriptor, open
 * (close = 0: at the first change, so a crash leaves it marked) or closed. */
int  u26_rw_sync(struct u26_rw *rw, const struct u26_vol *vol, const struct u26_io *io, int close, s64 sec, long nsec);
/* The next unique ID (skipping 0-15 in the low 32 bits, as FIDs keep those). */
u64  u26_rw_unique(struct u26_rw *rw);

/* A path to symbolic link contents (ECMA-167 4/14.16 components): its length. */
int  u26_symlink_encode(const char *path, int len, u8 *out, u32 cap);
/* A moved directory's parent entry now names (pref, lbn). */
int  u26_dir_set_parent(const struct u26_vol *vol, const struct u26_io *io, struct u26_node *dir, u8 *d, u32 cap,
			u32 lbn, u16 pref, u32 unique, u8 *b);
/* 1 if directory contents d[0, n) hold no live entries but the parent. */
int  u26_dir_empty(const u8 *d, u32 n);

/* error codes returned by the core (negated by the glue's errno values) */
#define U26_EIO        5
#define U26_EROFS      30
#define U26_EUCLEAN    117
#define U26_ENOMEM     12
#define U26_EINVAL     22
#define U26_ENOSPC     28
#define U26_ENAMETOOLONG 36
#define U26_EOPNOTSUPP 95

#endif /* UDF26_CORE_H */
