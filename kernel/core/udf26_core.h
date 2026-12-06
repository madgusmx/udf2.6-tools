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
	int phys;                   /* metadata: index of the physical map it lives in */
	u32 meta_file, mirror_file; /* metadata: the files' entries (physical partition) */
	struct u26_ext *meta;       /* metadata: the metadata file's extents (filled by the glue) */
	u32 nmeta;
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
	struct { u16 num; u32 start, length; } pd[U26_MAX_PMAPS];
	int npd;
	u32 pvd_num;
	u8  volid[32];              /* PVD volume identifier (dstring) */
};

/* The volume, as far as the core is concerned. */
struct u26_vol {
	unsigned bs, bits;          /* block size, log2 */
	struct u26_pmap pmaps[U26_MAX_PMAPS];
	int npmaps;
	u32 fsd_lbn;
	u16 fsd_pref;
	u32 lvid_loc, lvid_len;     /* integrity sequence (blocks) */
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
 * location, CRC over len - 16 bytes, checksum. */
void u26_tag_set(u8 *b, int ident, u16 version, u32 loc, u32 len);
/* A timestamp in UTC. */
void u26_put_time(u8 *t, s64 sec, long nsec);
/* A UTF-8 name to OSTA CS0 (8-bit when it fits, else 16-bit): its length,
 * -U26_EINVAL (malformed UTF-8) or -U26_ENAMETOOLONG. */
int  u26_utf8_to_cs0(const char *in, int len, u8 *out, int outmax);
/* File identifier descriptors: the length of one with a CS0 name of
 * name_len bytes; writing one at d (its block loc): its length. */
u32  u26_fid_len(u32 name_len);
u32  u26_put_fid(u8 *d, u16 version, u32 loc, u8 chars, const u8 *name, u8 name_len, u32 lbn, u16 pref,
		 u32 unique);
/* Allocation descriptors (len in bytes, type U26_EXT_*). */
void u26_put_short_ad(u8 *p, u32 bytes, int type, u32 lbn);
void u26_put_long_ad(u8 *p, u32 bytes, int type, u32 lbn, u16 pref);
/* A file entry in block b (zeroed first): returns where its allocation
 * descriptors (or embedded data) go; then u26_fe_finish with their length. */
u32  u26_put_fe(u8 *b, unsigned bs, const struct u26_fe_new *f);
void u26_fe_finish(u8 *b, int efe, u16 version, u32 loc, u32 ad_len);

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
};
int  u26_space_alloc(struct u26_space *sp, u16 pref, u32 goal, u32 want, u32 *lbn, u32 *got);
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

/* error codes returned by the core (negated by the glue's errno values) */
#define U26_EIO        5
#define U26_ENOMEM     12
#define U26_EINVAL     22
#define U26_ENOSPC     28
#define U26_ENAMETOOLONG 36
#define U26_EOPNOTSUPP 95

#endif /* UDF26_CORE_H */
