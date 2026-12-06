/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26.h - UDF 2.01/2.50/2.60 file system for Linux: shared definitions.
 *
 * On-disk layout from ECMA-167 3rd edition and OSTA UDF 2.60 (offsets in
 * bytes within each descriptor).
 */
#ifndef UDF26_H
#define UDF26_H

#include <linux/fs.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#define UDF26_MAGIC         0x15013346u     /* s_magic (the in-tree udf's value: same format) */
#define UDF26_ANCHOR        256

/* little-endian fields at a byte offset */
static inline u16 g16(const void *p, unsigned o) { return get_unaligned_le16((const u8 *)p + o); }
static inline u32 g32(const void *p, unsigned o) { return get_unaligned_le32((const u8 *)p + o); }
static inline u64 g64(const void *p, unsigned o) { return get_unaligned_le64((const u8 *)p + o); }

/* descriptor tag */
#define TAG_IDENT           0
#define TAG_CHECKSUM        4
#define TAG_CRC             8
#define TAG_CRC_LEN         10
#define TAG_LOCATION        12
#define TAG_SIZE            16

enum {
	TID_PVD = 1, TID_AVDP = 2, TID_VDP = 3, TID_IUVD = 4, TID_PD = 5, TID_LVD = 6,
	TID_USD = 7, TID_TD = 8, TID_LVID = 9,
	TID_FSD = 256, TID_FID = 257, TID_AED = 258, TID_IE = 259, TID_TE = 260,
	TID_FE = 261, TID_EAHD = 262, TID_USE = 263, TID_SBD = 264, TID_PIE = 265, TID_EFE = 266,
};

/* anchor */
#define AVDP_MAIN_VDS       16      /* extent_ad: length (bytes), location */
#define AVDP_RESERVE_VDS    24

/* primary volume descriptor */
#define PVD_NUMBER          16
#define PVD_VOLUME_ID       24      /* dstring (32) */

/* partition descriptor */
#define PD_NUMBER           22
#define PD_ACCESS           184
#define PD_START            188
#define PD_LENGTH           192

/* logical volume descriptor */
#define LVD_BLOCK_SIZE      212
#define LVD_CONTENTS_USE    248     /* long_ad: file set descriptor */
#define LVD_NUM_PMAPS       268
#define LVD_INTEGRITY_SEQ   432     /* extent_ad */
#define LVD_PMAPS           440

/* partition maps */
#define PMAP_TYPE           0
#define PMAP_LEN            1
#define PM1_PARTNUM         4
#define PM2_IDENT           5       /* regid identifier (23 bytes) */
#define PM2_PARTNUM         38
#define PMM_META_FILE       40
#define PMM_MIRROR_FILE     44
#define PMM_FLAGS           58

/* logical volume integrity descriptor */
#define LVID_TYPE           28
#define LVID_NUM_PARTS      72
#define LVID_TABLES         80

/* file set descriptor */
#define FSD_ROOT_ICB        400     /* long_ad */

/* (extended) file entry */
#define ICB_FILE_TYPE       27
#define ICB_FLAGS           34      /* bits 0-2: allocation descriptor type */
#define FE_UID              36
#define FE_GID              40
#define FE_PERMS            44
#define FE_LINKS            48
#define FE_INFO_LEN         56
#define FE_BLOCKS           64
#define FE_ATIME            72
#define FE_MTIME            84
#define FE_ATTRTIME         96
#define FE_UNIQUE_ID        160
#define FE_EA_LEN           168
#define FE_AD_LEN           172
#define FE_SIZE             176
#define EFE_BLOCKS          72
#define EFE_ATIME           80
#define EFE_MTIME           92
#define EFE_CRTIME          104
#define EFE_ATTRTIME        116
#define EFE_UNIQUE_ID       200
#define EFE_EA_LEN          208
#define EFE_AD_LEN          212
#define EFE_SIZE            216

#define ICBF_SETUID         0x0040
#define ICBF_SETGID         0x0080
#define ICBF_STICKY         0x0100

enum { AD_SHORT = 0, AD_LONG = 1, AD_EXT = 2, AD_IN_ICB = 3 };
enum { EXT_RECORDED = 0, EXT_ALLOCATED = 1, EXT_UNALLOCATED = 2, EXT_NEXT = 3 };
#define EXT_LEN_MASK        0x3FFFFFFFu

enum {
	UFT_DIR = 4, UFT_FILE = 5, UFT_BLOCKDEV = 6, UFT_CHARDEV = 7, UFT_EA = 8, UFT_FIFO = 9,
	UFT_SOCKET = 10, UFT_TE = 11, UFT_SYMLINK = 12, UFT_STREAMDIR = 13,
};

/* allocation extent descriptor */
#define AED_AD_LEN          20
#define AED_SIZE            24

/* file identifier descriptor */
#define FID_CHARS           18
#define FID_NAME_LEN        19
#define FID_ICB             20      /* long_ad */
#define FID_IU_LEN          36
#define FID_IU              38
#define FIDC_HIDDEN         0x01
#define FIDC_DIRECTORY      0x02
#define FIDC_DELETED        0x04
#define FIDC_PARENT         0x08

/* ------------------------------------------------------------------------- */
/* in RAM                                                                    */
/* ------------------------------------------------------------------------- */

#define UDF26_MAX_PMAPS     8

enum udf26_pm_kind { PM_PHYS, PM_META, PM_VIRT, PM_SPAR };

struct udf26_ext {
	u32 lbn;                    /* in partition `pref` */
	u32 len;                    /* blocks */
	u16 pref;
	u8  type;                   /* EXT_RECORDED / ALLOCATED / UNALLOCATED */
};

struct udf26_pmap {
	enum udf26_pm_kind kind;
	u16 partnum;
	u32 start, length;          /* the partition (blocks) */
	int phys;                   /* metadata: index of the physical map it lives in */
	struct udf26_ext *meta;     /* metadata: the metadata file's extents (physical partition) */
	u32 nmeta;
};

struct udf26_sb_info {
	struct udf26_pmap pmaps[UDF26_MAX_PMAPS];
	int     npmaps;
	u32     fsd_lbn;
	u16     fsd_pref;
	u32     root_lbn;
	u16     root_pref;
	u64     free_blocks, total_blocks;
	kuid_t  uid;                /* for files without an owner */
	kgid_t  gid;
	char    volume_id[64];
};

struct udf26_inode_info {
	u32  lbn;                   /* the file entry */
	u16  pref;
	u8   ftype;
	u8   adtype;
	u8  *idata;                 /* embedded contents (i_size bytes) */
	struct udf26_ext *ext;
	u32  next, cap;
	struct inode vfs_inode;
};

static inline struct udf26_sb_info *UDF26_SB(struct super_block *sb) { return sb->s_fs_info; }
static inline struct udf26_inode_info *UDF26_I(struct inode *in)
{
	return container_of(in, struct udf26_inode_info, vfs_inode);
}

/* super.c */
int  udf26_map(struct super_block *sb, u16 pref, u32 lbn, sector_t *block);
bool udf26_tag_ok(const u8 *b, unsigned bs, int ident, u32 loc);

/* inode.c */
struct inode *udf26_iget(struct super_block *sb, u16 pref, u32 lbn);
int  udf26_read_contents(struct inode *in, u8 **out);
extern const struct address_space_operations udf26_aops;
extern const struct inode_operations udf26_symlink_iops;
extern const struct file_operations udf26_file_ops;

/* dir.c */
extern const struct file_operations udf26_dir_ops;
extern const struct inode_operations udf26_dir_iops;

/* unicode.c */
int  udf26_cs0_to_utf8(const u8 *in, int len, char *out, int outlen);

/* kmem caches */
struct udf26_inode_info *udf26_alloc_info(void);

#endif /* UDF26_H */
