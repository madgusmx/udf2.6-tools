/*
 * udf_mkfs.h - Create an empty UDF file system (used by tools/mkudf26)
 *
 * Revisions 2.01, 2.50 and 2.60 on overwritable media: image files, hard
 * disks, USB sticks and memory cards (any logical sector size). 2.50 and
 * 2.60 get a metadata partition (with an optional duplicate mirror), the
 * layout Windows itself uses.
 *
 * Volume layout (block numbers; bs = logical block size):
 *   0 .. 15               reserved (system area, 32 KiB)
 *   32 KiB                Volume Recognition Sequence: BEA01, NSR03, TEA01
 *   mvds                  Main Volume Descriptor Sequence (16 blocks)
 *   lvid                  Logical Volume Integrity Descriptor sequence (16 blocks)
 *   [stable_loc[0]         sparable: sparing table, first copy]
 *   256                   Anchor Volume Descriptor Pointer
 *   [spare_start           sparable: spare packets (32 blocks each)]
 *   part_start            Partition (aligned to 32 blocks):
 *                           Space Bitmap Descriptor
 *                           2.01: File Set Descriptor, root directory
 *                           2.50+: metadata file, metadata bitmap file,
 *                                  metadata extent (FSD, root), mirror file,
 *                                  [duplicate mirror extent at the end]
 *   [stable_loc[1]         sparable: sparing table, second copy]
 *   rvds                  Reserve Volume Descriptor Sequence (16 blocks)
 *   N-1                   Anchor Volume Descriptor Pointer
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_MKFS_H
#define UDF_MKFS_H

#include <stdbool.h>
#include <stdint.h>

#define UDF_MKFS_ALIGN      32      /* partition / metadata alignment in blocks */
#define UDF_MKFS_VDS_LEN    16      /* blocks per volume descriptor sequence */

typedef struct udf_mkfs_opts {
    uint16_t    udf_rev;        /* 0x0201, 0x0250 or 0x0260 */
    uint32_t    block_size;     /* 0 = logical sector size of a device, 2048 for images */
    uint64_t    blocks;         /* 0 = whole device or image; with `create`: image size */
    bool        create;         /* create the image file (or set its size) */
    const char *label;          /* volume label; NULL = "UDF Volume" */
    bool        dup_metadata;   /* 2.50+: the mirror is a separate copy of the metadata */
    uint32_t    meta_blocks;    /* 2.50+: metadata partition size; 0 = automatic */
    uint32_t    uid, gid;       /* owner of the root directory; UINT32_MAX = unspecified */
    bool        dry_run;        /* compute the layout, write nothing */
    bool        write_once;     /* write-once medium (BD-R, DVD-R, DVD+R): virtual partition + VAT */
    bool        sparable;       /* sparable partition (CD-RW, DVD-RW in packets): spare packets */
    uint32_t    spare_blocks;   /* sparable: spare area size; 0 = 1024 blocks (32 packets) */
} udf_mkfs_opts_t;

typedef struct udf_mkfs_layout {
    uint32_t bs;
    uint64_t blocks;            /* N */
    uint32_t mvds, rvds, lvid;  /* blocks */
    uint32_t part_start, part_len;
    uint32_t sbd_blocks;        /* partition-relative lbn 0 */
    uint32_t sbd_bytes;
    /* 2.50+ (partition-relative); 0 when not used */
    uint32_t meta_fe, bitmap_fe, mirror_fe;
    uint32_t bitmap_data, bitmap_data_blocks;   /* 0 blocks = embedded in its file entry */
    uint32_t meta_start, meta_len, mirror_start;
    /* both */
    uint32_t fsd_lbn, root_lbn;
    uint16_t file_pref;         /* partition reference of FSD and root */
    uint32_t phys_free, meta_free;
    /* Medium written in order (quick-formatted DVD-RW): nothing is placed at
     * its end; anchors at 256 and 512, reserve VDS between them. */
    bool     open_end;
    uint32_t anchor2;           /* second anchor: N-1, or 512 when open_end; 0 = none yet */
    uint32_t anchor3;           /* optical discs: also N-257 (the standard N-256); 0 = none */
    /* write-once (VAT): FSD and root are virtual blocks 0 and 1, recorded at
     * partition blocks 0 and 1; the VAT at `vat_lbn` ends what is written */
    bool     write_once;
    uint32_t vat_lbn;
    uint64_t written;           /* blocks written from the start of the medium */
    /* sparable: spare packets between the first anchor and the partition, two
     * copies of the sparing table (after the integrity sequence, before the
     * reserve VDS) */
    bool     sparable;
    uint32_t spare_start, spare_blocks;
    uint32_t stable_loc[2], stable_bytes, stable_blocks;
} udf_mkfs_layout_t;

/* Format `path`. Returns 0 or -errno; messages go to stderr. *lay is filled
 * in (also on dry runs) if not NULL. */
int udf_mkfs(const char *path, const udf_mkfs_opts_t *opt, udf_mkfs_layout_t *lay);

#endif /* UDF_MKFS_H */
