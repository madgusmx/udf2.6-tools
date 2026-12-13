/*
 * udf_ondisk.h - On-disk format of UDF (ECMA-167 3rd edition + OSTA UDF 2.60)
 *
 * Descriptors are handled as raw byte buffers with explicit little-endian
 * accessors at the offsets given by the standards, instead of packed C
 * structs. Every offset below can be checked against ECMA-167 part 3/4 and
 * the OSTA UDF specification; there is no compiler layout involved.
 *
 * Section references: "3/10.5" = ECMA-167 part 3, section 10.5;
 * "UDF 2.2.10" = OSTA UDF 2.60 section 2.2.10.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_ONDISK_H
#define UDF_ONDISK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------------- */
/* little-endian accessors                                                   */
/* ------------------------------------------------------------------------- */

static inline uint16_t get16(const uint8_t *p, size_t o) { return (uint16_t)(p[o] | p[o + 1] << 8); }
static inline uint32_t get32(const uint8_t *p, size_t o)
{
    return (uint32_t)p[o] | (uint32_t)p[o + 1] << 8 | (uint32_t)p[o + 2] << 16 | (uint32_t)p[o + 3] << 24;
}
static inline uint64_t get64(const uint8_t *p, size_t o) { return get32(p, o) | (uint64_t)get32(p, o + 4) << 32; }
static inline void put16(uint8_t *p, size_t o, uint16_t v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
static inline void put32(uint8_t *p, size_t o, uint32_t v)
{
    p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); p[o + 2] = (uint8_t)(v >> 16); p[o + 3] = (uint8_t)(v >> 24);
}
static inline void put64(uint8_t *p, size_t o, uint64_t v) { put32(p, o, (uint32_t)v); put32(p, o + 4, (uint32_t)(v >> 32)); }

/* ------------------------------------------------------------------------- */
/* descriptor tag (3/7.2)                                                    */
/* ------------------------------------------------------------------------- */

#define TAG_SIZE            16
#define TAG_IDENT           0       /* u16 */
#define TAG_VERSION         2       /* u16: 2 (NSR02) or 3 (NSR03) */
#define TAG_CHECKSUM        4       /* u8  */
#define TAG_SERIAL          6       /* u16 */
#define TAG_CRC             8       /* u16 */
#define TAG_CRC_LEN         10      /* u16 */
#define TAG_LOCATION        12      /* u32: block of this descriptor (partition-relative for part 4) */

enum udf_tag_id {
    TID_PVD = 1, TID_AVDP = 2, TID_VDP = 3, TID_IUVD = 4, TID_PD = 5, TID_LVD = 6,
    TID_USD = 7, TID_TD = 8, TID_LVID = 9,
    TID_FSD = 256, TID_FID = 257, TID_AED = 258, TID_IE = 259, TID_TE = 260,
    TID_FE = 261, TID_EAHD = 262, TID_USE = 263, TID_SBD = 264, TID_PIE = 265, TID_EFE = 266,
};

/* ------------------------------------------------------------------------- */
/* volume structure (part 3)                                                 */
/* ------------------------------------------------------------------------- */

#define UDF_VRS_START       32768   /* bytes: Volume Recognition Sequence (2/8.3) */
#define UDF_ANCHOR_BLOCK    256

/* Anchor Volume Descriptor Pointer (3/10.2) */
#define DESC_SIZE           512     /* fixed-size volume descriptors (PVD, IUVD, PD, TD, AVDP, FSD) */
#define VDS_NUMBER          16      /* u32 Volume Descriptor Sequence Number (all VDS descriptors) */

#define AVDP_MAIN_VDS       16      /* extent_ad: u32 length (bytes), u32 location */
#define AVDP_RESERVE_VDS    24

/* Logical Volume Descriptor (3/10.6) */
/* Primary Volume Descriptor (3/10.1) */
#define PVD_NUMBER          20      /* u32 */
#define PVD_VOLUME_ID       24      /* dstring (32) */
#define PVD_VOL_SEQ         56      /* u16 */
#define PVD_MAX_VOL_SEQ     58      /* u16 */
#define PVD_ILEVEL          60      /* u16 interchange level */
#define PVD_MAX_ILEVEL      62
#define PVD_CHARSET_LIST    64      /* u32 */
#define PVD_MAX_CHARSET     68
#define PVD_VOLSET_ID       72      /* dstring (128) */
#define PVD_DESC_CHARSET    200     /* charspec (64) */
#define PVD_EXPL_CHARSET    264
#define PVD_REC_TIME        376     /* timestamp */
#define PVD_IMPL_ID         388     /* regid */
#define PVD_FLAGS           488     /* u16: bit 0 = volume set identification common */

/* Implementation Use Volume Descriptor (3/10.4) with UDF LV Info (UDF 2.2.7) */
#define IUVD_IMPL_ID        20      /* regid "*UDF LV Info" */
#define IUVD_LVI_CHARSET    52      /* charspec */
#define IUVD_LV_ID          116     /* dstring (128) */
#define IUVD_LV_INFO1       244     /* dstring (36) x 3 */
#define IUVD_IMPL_ID2       352     /* regid: implementation that wrote it */

/* Partition Descriptor (3/10.5): see PD_* above; implementation id at 196 */
#define PD_IMPL_ID          196

/* Unallocated Space Descriptor (3/10.8) */
#define USD_NUM_EXTENTS     20      /* u32 */
#define USD_SIZE            24      /* + 8 per extent */

#define LVD_DESC_CHARSET    20      /* charspec */
#define LVD_LV_ID           84      /* dstring (128) */
#define LVD_IMPL_ID         272     /* regid */
#define LVD_BLOCK_SIZE      212     /* u32 */
#define LVD_DOMAIN_ID       216     /* regid (32): "*OSTA UDF Compliant" */
#define LVD_CONTENTS_USE    248     /* long_ad (16): File Set Descriptor */
#define LVD_MAP_TABLE_LEN   264     /* u32 */
#define LVD_NUM_PMAPS       268     /* u32 */
#define LVD_INTEGRITY_SEQ   432     /* extent_ad: LVID sequence */
#define LVD_PMAPS           440

/* Partition maps (3/10.7, UDF 2.2.8 - 2.2.10) */
#define PMAP_TYPE           0       /* u8: 1 or 2 */
#define PMAP_LEN            1       /* u8: 6 or 64 */
#define PM1_PARTNUM         4       /* u16 */
#define PM2_TYPE_ID         4       /* regid: "*UDF Virtual Partition", "*UDF Sparable Partition", "*UDF Metadata Partition" */
#define PM2_PARTNUM         38      /* u16 */
#define PMM_META_FILE       40      /* u32: metadata file ICB, lbn in the physical partition */
#define PMM_MIRROR_FILE     44      /* u32 */
#define PMM_BITMAP_FILE     48      /* u32, or 0xFFFFFFFF if none (read-only media) */
#define PMM_ALLOC_UNIT      52      /* u32: blocks */
#define PMM_ALIGN_UNIT      56      /* u16: blocks */
#define PMM_FLAGS           58      /* u8: bit 0 = duplicate metadata (mirror holds a copy) */
#define PMS_PACKET_LEN      40      /* sparable: u16 */
#define PMS_NUM_TABLES      42      /* u8 */
#define PMS_TABLE_SIZE      44      /* u32 */
#define PMS_TABLE_LOCS      48      /* u32[] */

/* sparing table (UDF 2.2.12), tag identifier 0 */
#define ST_IDENT            16      /* regid "*UDF Sparing Table" */
#define ST_REALLOC_LEN      48      /* u16: entries */
#define ST_SEQ              52      /* u32 */
#define ST_MAP              56      /* entries: u32 original packet (partition-relative), u32 mapped (medium block) */
#define ST_AVAILABLE        0xFFFFFFF0u /* original >= this: not a relocation */
#define ST_FREE             0xFFFFFFFFu /* a spare packet available for use */
#define ID_UDF_SPARING      "*UDF Sparing Table"
#define UDF_SPARE_PACKET    32      /* sparable partitions: packet length, blocks (UDF 2.2.9) */

/* Partition Descriptor (3/10.5) and Partition Header Descriptor (4/14.3) */
#define PD_FLAGS            20      /* u16 */
#define PD_NUMBER           22      /* u16 */
#define PD_CONTENTS         24      /* regid: "+NSR02" / "+NSR03" */
#define PD_UNALLOC_TABLE    56      /* short_ad */
#define PD_UNALLOC_BITMAP   64      /* short_ad: Space Bitmap Descriptor, partition-relative */
#define PD_FREED_TABLE      80      /* short_ad */
#define PD_FREED_BITMAP     88      /* short_ad */
#define PD_ACCESS           184     /* u32 */
#define PD_START            188     /* u32: first block of the partition */
#define PD_LENGTH           192     /* u32: blocks */

enum udf_access { ACCESS_UNSPEC = 0, ACCESS_RO = 1, ACCESS_WORM = 2, ACCESS_REWRITE = 3, ACCESS_OVERWRITE = 4 };

/* Logical Volume Integrity Descriptor (3/10.10, UDF 2.2.6) */
#define LVID_TIME           16      /* timestamp */
#define LVID_TYPE           28      /* u32: 0 = open, 1 = close */
#define LVID_NEXT           32      /* extent_ad */
#define LVID_UNIQUE_ID      40      /* u64: Logical Volume Header Descriptor (4/14.15) */
#define LVID_NUM_PARTS      72      /* u32: N */
#define LVID_IU_LEN         76      /* u32 */
#define LVID_TABLES         80      /* u32 free[N], then u32 size[N], then implementation use */
#define LVIDIU_IMPL_ID      0       /* regid, offsets relative to the implementation use area */
#define LVIDIU_NUM_FILES    32      /* u32 */
#define LVIDIU_NUM_DIRS     36      /* u32 */
#define LVIDIU_MIN_READ     40      /* u16: BCD UDF revision, e.g. 0x0250 */
#define LVIDIU_MIN_WRITE    42
#define LVIDIU_MAX_WRITE    44
#define LVIDIU_SIZE         46

enum { LVID_OPEN = 0, LVID_CLOSE = 1 };

/* ------------------------------------------------------------------------- */
/* file structure (part 4)                                                   */
/* ------------------------------------------------------------------------- */

/* File Set Descriptor (4/14.1) */
#define FSD_REC_TIME        16      /* timestamp */
#define FSD_ILEVEL          28      /* u16 */
#define FSD_MAX_ILEVEL      30
#define FSD_CHARSET_LIST    32      /* u32 */
#define FSD_MAX_CHARSET     36
#define FSD_FILESET_NUM     40      /* u32 */
#define FSD_FSD_NUM         44      /* u32 */
#define FSD_LVI_CHARSET     48      /* charspec */
#define FSD_LV_ID           112     /* dstring (128) */
#define FSD_FS_CHARSET      240     /* charspec */
#define FSD_FILESET_ID      304     /* dstring (32) */
#define FSD_COPYRIGHT_ID    336     /* dstring (32) */
#define FSD_ABSTRACT_ID     368     /* dstring (32) */
#define FSD_ROOT_ICB        400     /* long_ad */
#define FSD_DOMAIN_ID       416
#define FSD_NEXT_EXTENT     448     /* long_ad */
#define FSD_STREAM_DIR_ICB  464     /* long_ad */

/* ICB tag (4/14.6), at offset 16 of a (E)FE */
#define ICB_TAG             16
#define ICB_STRATEGY        (ICB_TAG + 4)   /* u16: 4 or 4096 */
#define ICB_FILE_TYPE       (ICB_TAG + 11)  /* u8 */
#define ICB_FLAGS           (ICB_TAG + 18)  /* u16: bits 0-2 = allocation descriptor type */
#define ICB_MAX_ENTRIES     (ICB_TAG + 8)   /* u16 */
#define ICB_PARENT          (ICB_TAG + 12)  /* lb_addr (6) */

/* FID (4/14.4) */
#define FID_VERSION         16      /* u16 file version number */

enum udf_file_type {
    FT_UNSPEC = 0, FT_USE = 1, FT_PIE = 2, FT_IE = 3, FT_DIR = 4, FT_FILE = 5, FT_BLOCKDEV = 6,
    FT_CHARDEV = 7, FT_EA = 8, FT_FIFO = 9, FT_SOCKET = 10, FT_TE = 11, FT_SYMLINK = 12,
    FT_STREAMDIR = 13, FT_VAT20 = 248, FT_REALTIME = 249, FT_METADATA = 250,
    FT_METADATA_MIRROR = 251, FT_METADATA_BITMAP = 252,
};

enum udf_ad_type { AD_SHORT = 0, AD_LONG = 1, AD_EXT = 2, AD_IN_ICB = 3 };

/* Extent type in the top 2 bits of an allocation descriptor length (4/14.14.1.1) */
#define EXT_LEN_MASK        0x3FFFFFFFu
#define EXT_RECORDED        0u
#define EXT_ALLOCATED       1u      /* allocated, not recorded (reads as zeros) */
#define EXT_UNALLOCATED     2u      /* sparse hole */
#define EXT_NEXT            3u      /* continues in an Allocation Extent Descriptor */

/* File Entry (4/14.9) */
#define FE_UID              36
#define FE_GID              40
#define FE_PERMS            44
#define FE_LINKS            48      /* u16 */
#define EFE_LINKS           48      /* (E)FE share the first fields */
#define FE_INFO_LEN         56      /* u64 */
#define FE_BLOCKS           64      /* u64: logical blocks recorded */
#define FE_ATIME            72
#define FE_MTIME            84
#define FE_ATTRTIME         96
#define FE_CHECKPOINT       108
#define FE_EA_ICB           112
#define FE_IMPL_ID          128
#define FE_UNIQUE_ID        160     /* u64 */
#define FE_EA_LEN           168     /* u32 */
#define FE_AD_LEN           172     /* u32 */
#define FE_SIZE             176     /* fixed part */

/* Extended File Entry (4/14.17) */
#define EFE_INFO_LEN        56
#define EFE_OBJECT_SIZE     64
#define EFE_BLOCKS          72
#define EFE_ATIME           80
#define EFE_MTIME           92
#define EFE_CRTIME          104
#define EFE_ATTRTIME        116
#define EFE_CHECKPOINT      128
#define EFE_EA_ICB          136
#define EFE_STREAM_ICB      152
#define EFE_IMPL_ID         168
#define EFE_UNIQUE_ID       200
#define EFE_EA_LEN          208
#define EFE_AD_LEN          212
#define EFE_SIZE            216

/* Allocation Extent Descriptor (4/14.5) */
#define AED_AD_LEN          20
#define AED_SIZE            24

/* File Identifier Descriptor (4/14.4) */
#define FID_CHARS           18      /* u8 */
#define FID_NAME_LEN        19      /* u8 */
#define FID_ICB             20      /* long_ad */
#define FID_IU_LEN          36      /* u16 */
#define FID_IU              38
#define FIDC_HIDDEN         0x01
#define FIDC_DIRECTORY      0x02
#define FIDC_DELETED        0x04
#define FIDC_PARENT         0x08
#define FIDC_METADATA       0x10

static inline size_t fid_size(unsigned iu_len, unsigned name_len)
{
    return (FID_IU + iu_len + name_len + 3) & ~(size_t)3;
}

/* Space Bitmap Descriptor (4/14.12): bit set = block is free */
#define SBD_NUM_BITS        16
#define SBD_NUM_BYTES       20
#define SBD_BITMAP          24

/* VAT (UDF 2.2.11), contents of the FT_VAT20 file */
#define VAT_HDR_LEN         0       /* u16 */
#define VAT_IU_LEN          2       /* u16 */
#define VAT_PREV_VAT        132     /* u32 */
#define VAT_NUM_FILES       136
#define VAT_NUM_DIRS        140
#define VAT_MIN_READ        144
#define VAT_MIN_WRITE       146
#define VAT_MAX_WRITE       148

/* Identifiers (UDF 2.1.5) */
#define ID_OSTA_COMPLIANT   "*OSTA UDF Compliant"
#define ID_UDF_LVINFO       "*UDF LV Info"
#define ID_UDF_VIRTUAL      "*UDF Virtual Partition"
#define ID_UDF_SPARABLE     "*UDF Sparable Partition"
#define ID_UDF_METADATA     "*UDF Metadata Partition"
#define ID_NSR02            "+NSR02"
#define ID_NSR03            "+NSR03"

/* ------------------------------------------------------------------------- */
/* helpers (src/core/ondisk.c)                                               */
/* ------------------------------------------------------------------------- */

typedef struct udf_lbaddr {
    uint32_t lbn;                   /* logical block number within the partition */
    uint16_t pref;                  /* partition reference number (index of the partition map) */
} udf_lbaddr_t;

/* An expanded allocation descriptor. */
typedef struct udf_extent {
    uint32_t     len;               /* bytes */
    uint8_t      type;              /* EXT_* */
    udf_lbaddr_t loc;
} udf_extent_t;

uint16_t udf_crc_itu(const uint8_t *data, size_t len);

/* Verify a descriptor tag: identifier (or -1 for any), checksum, CRC, location. */
bool udf_tag_ok(const uint8_t *desc, size_t avail, int ident, uint32_t location);

/* Fill in a tag over desc[0 .. 16 + body_len): checksum and CRC computed. */
void udf_tag_make(uint8_t *desc, uint16_t ident, uint16_t version, uint32_t location, size_t body_len);

/* regid: compare the identifier field (offset 1, 23 bytes) with a string. */
bool udf_regid_is(const uint8_t *regid, const char *id);
void udf_regid_set(uint8_t *regid, const char *id, const uint8_t *suffix, size_t suffix_len);

/* UDF timestamps (1/7.3) <-> struct timespec (UTC). */
void udf_ts_decode(const uint8_t *p, struct timespec *out);
void udf_ts_encode(uint8_t *p, const struct timespec *t);

/* OSTA CS0 (UDF 2.1.1) <-> UTF-8. Return the output length or -1. */
int  udf_cs0_to_utf8(const uint8_t *in, size_t in_len, char *out, size_t out_size);
int  udf_utf8_to_cs0(const char *in, uint8_t *out, size_t out_size);

/* dstring (1/7.2.12): CS0 text with its length in the last byte. */
int  udf_dstring_decode(const uint8_t *p, size_t field_len, char *out, size_t out_size);
void udf_dstring_encode(uint8_t *p, size_t field_len, const char *utf8);

/*
 * Directory streams (4/14.4). udf_fid_at: length of the File Identifier
 * Descriptor at d[o], or 0 if there is none; *sound (may be NULL): its
 * checksum and CRC are right too. One that is not sound is still taken when
 * what follows it is another one or the end. udf_fid_next: the offset of the
 * next sound one after a damaged stretch, or `size`.
 */
uint32_t udf_fid_at(const uint8_t *d, uint64_t o, uint64_t size, bool *sound);
uint64_t udf_fid_next(const uint8_t *d, uint64_t o, uint64_t size);

/* Allocation descriptors */
static inline void udf_lbaddr_get(const uint8_t *p, udf_lbaddr_t *a) { a->lbn = get32(p, 0); a->pref = get16(p, 4); }
static inline void udf_lbaddr_put(uint8_t *p, udf_lbaddr_t a) { put32(p, 0, a.lbn); put16(p, 4, a.pref); }

#endif /* UDF_ONDISK_H */
