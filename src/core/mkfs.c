/*
 * mkfs.c - Create an empty UDF file system (see udf_mkfs.h for the layout)
 *
 * Every descriptor is built in a zeroed block buffer with the offsets of
 * udf_ondisk.h. Field values follow OSTA UDF 2.60 and, where the standard
 * leaves a choice, what Windows writes (tag serial 1, Space Bitmap
 * Descriptor CRC over its header only, small metadata bitmap embedded in its
 * file entry), so both Linux and Windows accept the result.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#ifdef _WIN32
#include "../win/udf_win.h"
#endif
#include "udf_dev.h"
#include "udf_mkfs.h"
#include "udf_ondisk.h"

#define IMPL_ID         "*udf-fuse mkudf26"
#define TAG_VER         3           /* NSR03 descriptors (UDF 2.00 and later) */
#define PERM_ALL        0x3DEF      /* rwx + change attributes for owner, group, others */
#define CHUNK_BLOCKS_MAX (1u << 20) /* bytes per write when zero-filling, in blocks below */

static const uint8_t os_suffix[2] = { 4, 5 };   /* OS class UNIX, identifier Linux (UDF 6.3) */

struct written {
    struct written *next;
    uint64_t lba;
    uint32_t count;
    uint8_t data[];
};

typedef struct mk {
    const udf_mkfs_opts_t *o;
    udf_mkfs_layout_t      L;
    udf_dev_t              dev;
    uint32_t               bs;
    struct timespec        now;
    uint64_t               volset_uniq;
    uint16_t               min_read;
    uint32_t wo_skip;           /* write-once: blocks the drive already passed (linking) */
    struct written *written;            /* on a rewritable disc: not read back yet */
} mk_t;

/* ------------------------------------------------------------------------- */
/* field helpers                                                             */
/* ------------------------------------------------------------------------- */

static void charspec_cs0(uint8_t *p)
{
    p[0] = 0;                       /* CS0 */
    memcpy(p + 1, "OSTA Compressed Unicode", 23);
}

static void regid_impl(uint8_t *p) { udf_regid_set(p, IMPL_ID, os_suffix, 2); }

static void regid_domain(const mk_t *m, uint8_t *p)
{
    uint8_t s[3] = { (uint8_t)m->o->udf_rev, (uint8_t)(m->o->udf_rev >> 8), 0 };
    udf_regid_set(p, ID_OSTA_COMPLIANT, s, 3);
}

static void regid_udf(const mk_t *m, uint8_t *p, const char *id)
{
    uint8_t s[4] = { (uint8_t)m->o->udf_rev, (uint8_t)(m->o->udf_rev >> 8), os_suffix[0], os_suffix[1] };
    udf_regid_set(p, id, s, 4);
}

static void put_long_ad(uint8_t *p, uint32_t len, uint32_t lbn, uint16_t pref)
{
    put32(p, 0, len);
    put32(p, 4, lbn);
    put16(p, 8, pref);
}

static void put_short_ad(uint8_t *p, uint32_t len, uint32_t pos)
{
    put32(p, 0, len);
    put32(p, 4, pos);
}

static void tag(uint8_t *b, uint16_t id, uint32_t loc, size_t size)
{
    put16(b, TAG_SERIAL, 1);
    udf_tag_make(b, id, TAG_VER, loc, size - TAG_SIZE);
}

static const char *label(const mk_t *m)
{
    return m->o->label && *m->o->label ? m->o->label : "UDF Volume";
}

/* ------------------------------------------------------------------------- */
/* layout                                                                    */
/* ------------------------------------------------------------------------- */

static uint64_t align_up(uint64_t v, uint32_t a) { return (v + a - 1) / a * a; }
static uint64_t align_down(uint64_t v, uint32_t a) { return v / a * a; }
static uint32_t div_up(uint64_t v, uint32_t d) { return (uint32_t)((v + d - 1) / d); }

static int plan(mk_t *m)
{
    udf_mkfs_layout_t *L = &m->L;
    uint32_t bs = m->bs, A = UDF_MKFS_ALIGN;
    uint64_t N = L->blocks;
    bool meta = m->o->udf_rev >= 0x0250;

    uint32_t vrs_desc = bs > 2048 ? bs : 2048;
    L->mvds = div_up(UDF_VRS_START + 3ull * vrs_desc, bs);
    L->lvid = L->mvds + UDF_MKFS_VDS_LEN;
    if (L->lvid + UDF_MKFS_VDS_LEN > UDF_ANCHOR_BLOCK) {
        fprintf(stderr, "mkudf26: block size %u too small for the volume structure\n", bs);
        return -EINVAL;
    }
    uint64_t plen;
    if (m->o->sparable && (L->write_once || L->open_end)) {
        fprintf(stderr, "mkudf26: --sparable needs a medium rewritten in place (CD-RW in fixed packets,"
                " a fully formatted DVD-RW, an image); this one is %s\n",
                L->write_once ? "write-once" : "written in order (quick-formatted DVD-RW)");
        return -EINVAL;
    }
    if (L->write_once) {
        /* written in order from block 0: VDSs and integrity before the
         * anchor at 256; the partition follows and takes the rest of the
         * medium. The other anchors are written when the disc is closed. */
        L->rvds = L->lvid + UDF_MKFS_VDS_LEN;
        if (L->rvds + UDF_MKFS_VDS_LEN > UDF_ANCHOR_BLOCK) {
            fprintf(stderr, "mkudf26: block size %u too small for the volume structure\n", bs);
            return -EINVAL;
        }
        if (m->o->dup_metadata || m->o->meta_blocks) {
            fprintf(stderr, "mkudf26: a write-once medium has no metadata partition"
                    " (drop --dup-metadata/--meta-blocks)\n");
            return -EINVAL;
        }
        L->anchor2 = 0;
        L->part_start = (uint32_t)align_up(UDF_ANCHOR_BLOCK + 1, A);
        if (N < (uint64_t)L->part_start + 2 * A) {
            fprintf(stderr, "mkudf26: volume too small (%llu blocks)\n", (unsigned long long)N);
            return -EINVAL;
        }
        plen = N - L->part_start;
        if (plen > 0xFFFFFFE0ull)
            plen = 0xFFFFFFE0ull;
        L->part_len = (uint32_t)plen;
        L->file_pref = 1;
        L->fsd_lbn = 0;
        L->root_lbn = 1;
        L->vat_lbn = A - 1;                     /* the first write unit, padded */
        L->written = (uint64_t)L->part_start + A;
        L->phys_free = L->part_len - A;
        return 0;
    }
    if (L->open_end) {
        /* the second anchor at 512 is the place UDF allows on a disc not yet
         * closed; the reserve VDS sits between the two anchors */
        L->rvds = UDF_ANCHOR_BLOCK + 1;
        L->anchor2 = 512;
        L->part_start = (uint32_t)align_up(L->anchor2 + 1, A);
        if (m->o->dup_metadata) {
            fprintf(stderr, "mkudf26: this medium is written in order; a duplicate metadata mirror at"
                    " its end would mean writing the whole disc now (drop --dup-metadata)\n");
            return -EINVAL;
        }
        if (N < (uint64_t)L->part_start + 4 * A) {
            fprintf(stderr, "mkudf26: volume too small (%llu blocks)\n", (unsigned long long)N);
            return -EINVAL;
        }
        /* the last block stays outside the partition: when the disc is
         * finished (written to its end) the standard anchor goes there */
        plen = align_down(N - 1 - L->part_start, A);
    } else {
        L->part_start = (uint32_t)align_up(UDF_ANCHOR_BLOCK + 1, A);
        if (m->o->sparable) {
            L->sparable = true;
            L->spare_blocks = m->o->spare_blocks ? (uint32_t)align_up(m->o->spare_blocks, UDF_SPARE_PACKET)
                                                 : 1024;
            L->spare_start = L->part_start;
            L->part_start = (uint32_t)align_up((uint64_t)L->spare_start + L->spare_blocks, A);
            L->stable_bytes = ST_MAP + 8 * (L->spare_blocks / UDF_SPARE_PACKET);
            L->stable_blocks = div_up(L->stable_bytes, bs);
            L->stable_loc[0] = L->lvid + UDF_MKFS_VDS_LEN;
            if (L->spare_blocks / UDF_SPARE_PACKET > 0xFFFF ||
                L->stable_loc[0] + L->stable_blocks > UDF_ANCHOR_BLOCK) {
                fprintf(stderr, "mkudf26: spare area too large for the sparing table\n");
                return -EINVAL;
            }
        }
        if (N < (uint64_t)L->part_start + 4 * A + UDF_MKFS_VDS_LEN + 1 + L->stable_blocks) {
            fprintf(stderr, "mkudf26: volume too small (%llu blocks)\n", (unsigned long long)N);
            return -EINVAL;
        }
        L->rvds = (uint32_t)(N - 1 - UDF_MKFS_VDS_LEN);
        L->anchor2 = (uint32_t)(N - 1);
        /* optical discs: all three standard anchors (256, N-256, N, N the
         * last block); Windows reports one missing otherwise. The reserve
         * VDS moves below the third. */
        if (m->dev.have_mmc && N > (uint64_t)L->part_start + 4 * A + UDF_MKFS_VDS_LEN + 258) {
            L->anchor3 = (uint32_t)(N - 257);
            L->rvds = L->anchor3 - UDF_MKFS_VDS_LEN;
        }
        uint32_t pend = L->rvds;
        if (L->sparable)
            pend = L->stable_loc[1] = L->rvds - L->stable_blocks;
        plen = align_down(pend - L->part_start, A);
    }
    if (plen > 0xFFFFFFE0ull) {
        fprintf(stderr, "mkudf26: volume too large for one partition at %u-byte blocks"
                " (max %llu blocks); use a larger block size\n", bs, 0xFFFFFFE0ull);
        return -EFBIG;
    }
    L->part_len = (uint32_t)plen;
    L->sbd_bytes = SBD_BITMAP + div_up(L->part_len, 8);
    L->sbd_blocks = div_up(L->sbd_bytes, bs);
    uint32_t used;

    if (!meta) {
        L->file_pref = 0;
        L->fsd_lbn = L->sbd_blocks;
        L->root_lbn = L->fsd_lbn + 1;
        used = L->sbd_blocks + 2;
        L->meta_free = 0;
    } else {
        L->file_pref = 1;
        L->meta_fe = L->sbd_blocks;
        L->bitmap_fe = L->meta_fe + 1;
        uint64_t mlen = m->o->meta_blocks ? m->o->meta_blocks : L->part_len / 1024;
        mlen = align_up(mlen < A ? A : mlen, A);
        uint64_t max_ext = align_down(EXT_LEN_MASK / bs, A);    /* one short_ad */
        if (mlen > max_ext)
            mlen = max_ext;
        if (mlen > L->part_len / 4) {
            fprintf(stderr, "mkudf26: metadata partition (%llu blocks) too large for the volume\n",
                    (unsigned long long)mlen);
            return -EINVAL;
        }
        L->meta_len = (uint32_t)mlen;
        uint32_t mbm_bytes = SBD_BITMAP + div_up(L->meta_len, 8);
        if (mbm_bytes <= bs - EFE_SIZE) {
            L->bitmap_data = 0;
            L->bitmap_data_blocks = 0;          /* embedded in the file entry */
        } else {
            L->bitmap_data = L->bitmap_fe + 1;
            L->bitmap_data_blocks = div_up(mbm_bytes, bs);
        }
        L->meta_start = (uint32_t)align_up(L->bitmap_fe + 1 + L->bitmap_data_blocks, A);
        L->mirror_fe = L->meta_start + L->meta_len;
        used = L->sbd_blocks + 2 + L->bitmap_data_blocks + L->meta_len + 1;
        if (m->o->dup_metadata) {
            /* far from the original: a scratch or bad area rarely takes both */
            L->mirror_start = (uint32_t)align_down(L->part_len - L->meta_len, A);
            if (L->mirror_start <= L->mirror_fe) {
                fprintf(stderr, "mkudf26: volume too small for a duplicate metadata mirror\n");
                return -EINVAL;
            }
            used += L->meta_len;
        } else {
            L->mirror_start = L->meta_start;    /* mirror file describes the same extent */
        }
        L->fsd_lbn = 0;
        L->root_lbn = 1;
        L->meta_free = L->meta_len - 2;
    }
    if (used >= L->part_len) {
        fprintf(stderr, "mkudf26: volume too small\n");
        return -EINVAL;
    }
    L->phys_free = L->part_len - used;
    return 0;
}

/* Is partition block `lbn` used by the new file system? */
static bool phys_used(const udf_mkfs_layout_t *L, bool meta, bool dup, uint64_t lbn)
{
    if (lbn < L->sbd_blocks)
        return true;
    if (!meta)
        return lbn == L->fsd_lbn || lbn == L->root_lbn;
    if (lbn == L->meta_fe || lbn == L->bitmap_fe || lbn == L->mirror_fe)
        return true;
    if (L->bitmap_data_blocks && lbn >= L->bitmap_data && lbn < L->bitmap_data + L->bitmap_data_blocks)
        return true;
    if (lbn >= L->meta_start && lbn < (uint64_t)L->meta_start + L->meta_len)
        return true;
    return dup && lbn >= L->mirror_start && lbn < (uint64_t)L->mirror_start + L->meta_len;
}

/* ------------------------------------------------------------------------- */
/* writing                                                                   */
/* ------------------------------------------------------------------------- */

static int put(mk_t *m, uint64_t lba, uint32_t count, const void *buf)
{
    int err = udf_dev_write(&m->dev, lba, count, buf);
    if (err) {
        fprintf(stderr, "mkudf26: write of %u blocks at %llu failed: %s", count,
                (unsigned long long)lba, strerror(-err));
        if (m->dev.have_mmc)
            fprintf(stderr, " (drive sense %02X/%02X/%02X)", m->dev.last_sense[0],
                    m->dev.last_sense[1], m->dev.last_sense[2]);
        fprintf(stderr, "\n");
    }
    return err;
}

static int confirm(mk_t *m)
{
    int err = udf_dev_sync(&m->dev);
    if (err)
        fprintf(stderr, "mkudf26: the device did not confirm that everything is written: %s\n", strerror(-err));
    return err;
}

#define VERIFY_BLOCKS 32                /* (a multiple of every packet) */
#define REWRITES 4                      /* a worn spot often takes the data at the second or third */

/* What was written since the last time, read back from the disc: a worn one
 * takes the writes, and nothing can be read there. */
static int read_back(mk_t *m)
{
    uint8_t *scratch = m->written ? malloc((size_t)VERIFY_BLOCKS * m->bs) : NULL;
    bool ask = scratch != NULL;
    int err = 0;
    while (m->written) {
        struct written *w = m->written;
        for (uint32_t at = 0; ask && !err && at < w->count;) {
            uint32_t n = VERIFY_BLOCKS - (uint32_t)((w->lba + at) % VERIFY_BLOCKS);
            const uint8_t *data = w->data + (size_t)at * m->bs;
            uint64_t bad;
            if (n > w->count - at)
                n = w->count - at;
            for (int tries = 0; (err = udf_dev_verify_ex(&m->dev, w->lba + at, n, data, scratch, &bad, true)); tries++) {
                if (m->dev.last_sense[0] == 5) {        /* this drive does not read so: not verified */
                    ask = false;
                    err = 0;
                    break;
                }
                if (tries == REWRITES) {
                    fprintf(stderr, "mkudf26: blocks %llu to %llu cannot be read after %d writes: the disc is worn or"
                            " damaged there, where the file system needs it.%s\n",
                            (unsigned long long)(w->lba + at), (unsigned long long)(w->lba + at + n - 1), tries + 1,
                            m->dev.mmc.profile == MMC_PROF_DVD_RW_RO || m->dev.mmc.profile == MMC_PROF_DVD_RW_SEQ ?
                            "\n  A full format may recover it: udf-drive --format-full (up to an hour), and mkudf26 again."
                            " If it\n  fails then too, use another disc." : " Use another disc.");
                    break;
                }
                if ((err = put(m, w->lba + at, n, data)) || (err = confirm(m)))
                    break;
            }
            at += n;
        }
        m->written = w->next;
        free(w);
    }
    free(scratch);
    return err;
}

static int sync_dev(mk_t *m)
{
    int err = confirm(m);
    int bad = read_back(m);
    return err ? err : bad;
}

static int wr(mk_t *m, uint64_t lba, uint32_t count, const void *buf)
{
    int err = put(m, lba, count, buf);
    if (!err && m->dev.kind == UDF_DEV_OPTICAL && m->dev.have_mmc && !m->L.write_once) {
        struct written *w;
        for (w = m->written; w; w = w->next) {          /* what this replaces of an earlier write */
            uint64_t from = lba > w->lba ? lba : w->lba;
            uint64_t to = lba + count < w->lba + w->count ? lba + count : w->lba + w->count;
            if (from < to)
                memcpy(w->data + (size_t)(from - w->lba) * m->bs, (const uint8_t *)buf + (size_t)(from - lba) * m->bs,
                       (size_t)(to - from) * m->bs);
        }
        w = malloc(sizeof(*w) + (size_t)count * m->bs);
        if (w) {
            w->next = m->written;
            w->lba = lba;
            w->count = count;
            memcpy(w->data, buf, (size_t)count * m->bs);
            m->written = w;
        }
    }
    return err;
}

static int zero_fill(mk_t *m, uint64_t lba, uint64_t count)
{
    uint32_t chunk = CHUNK_BLOCKS_MAX / m->bs;
    void *z = calloc(chunk, m->bs);
    if (!z)
        return -ENOMEM;
    int err = 0;
    while (count && !err) {
        uint32_t n = count < chunk ? (uint32_t)count : chunk;
        err = wr(m, lba, n, z);
        lba += n;
        count -= n;
    }
    free(z);
    return err;
}

/* ------------------------------------------------------------------------- */
/* volume descriptors                                                        */
/* ------------------------------------------------------------------------- */

static void make_pvd(mk_t *m, uint8_t *b, uint32_t loc)
{
    char volset[160];
    put32(b, VDS_NUMBER, 1);
    put32(b, PVD_NUMBER, 0);
    udf_dstring_encode(b + PVD_VOLUME_ID, 32, label(m));
    put16(b, PVD_VOL_SEQ, 1);
    put16(b, PVD_MAX_VOL_SEQ, 1);
    put16(b, PVD_ILEVEL, 2);
    put16(b, PVD_MAX_ILEVEL, 2);
    put32(b, PVD_CHARSET_LIST, 1);
    put32(b, PVD_MAX_CHARSET, 1);
    /* UDF 2.2.2.5: the first 16 characters are a unique hexadecimal value */
    snprintf(volset, sizeof(volset), "%016llX%s", (unsigned long long)m->volset_uniq, label(m));
    udf_dstring_encode(b + PVD_VOLSET_ID, 128, volset);
    charspec_cs0(b + PVD_DESC_CHARSET);
    charspec_cs0(b + PVD_EXPL_CHARSET);
    udf_ts_encode(b + PVD_REC_TIME, &m->now);
    regid_impl(b + PVD_IMPL_ID);
    tag(b, TID_PVD, loc, DESC_SIZE);
}

static void make_iuvd(mk_t *m, uint8_t *b, uint32_t loc)
{
    put32(b, VDS_NUMBER, 5);
    regid_udf(m, b + IUVD_IMPL_ID, ID_UDF_LVINFO);
    charspec_cs0(b + IUVD_LVI_CHARSET);
    udf_dstring_encode(b + IUVD_LV_ID, 128, label(m));
    regid_impl(b + IUVD_IMPL_ID2);
    tag(b, TID_IUVD, loc, DESC_SIZE);
}

static void make_pd(mk_t *m, uint8_t *b, uint32_t loc)
{
    put32(b, VDS_NUMBER, 2);
    put16(b, PD_FLAGS, 1);                      /* space allocated */
    put16(b, PD_NUMBER, 0);
    udf_regid_set(b + PD_CONTENTS, ID_NSR03, NULL, 0);
    /* Whole blocks: Windows treats the bits in a partial last block of the
     * extent as allocated (it shows up as missing free space in chkdsk). */
    if (!m->L.write_once)
        put_short_ad(b + PD_UNALLOC_BITMAP, m->L.sbd_blocks * m->bs, 0);
    put32(b, PD_ACCESS, m->L.write_once ? ACCESS_WORM : ACCESS_OVERWRITE);
    put32(b, PD_START, m->L.part_start);
    put32(b, PD_LENGTH, m->L.part_len);
    regid_impl(b + PD_IMPL_ID);
    tag(b, TID_PD, loc, DESC_SIZE);
}

/* Sparing table (UDF 2.2.12): every spare packet free, sorted (all 0xFFFFFFFF). */
static void make_sparing_table(mk_t *m, uint8_t *b, uint32_t loc)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint32_t n = L->spare_blocks / UDF_SPARE_PACKET;
    regid_udf(m, b + ST_IDENT, ID_UDF_SPARING);
    put16(b, ST_REALLOC_LEN, (uint16_t)n);
    put32(b, ST_SEQ, 0);
    for (uint32_t i = 0; i < n; i++) {
        put32(b, ST_MAP + 8 * i, ST_FREE);
        put32(b, ST_MAP + 8 * i + 4, L->spare_start + UDF_SPARE_PACKET * i);
    }
    tag(b, 0, loc, L->stable_bytes);
}

static void make_lvd(mk_t *m, uint8_t *b, uint32_t loc)
{
    const udf_mkfs_layout_t *L = &m->L;
    put32(b, VDS_NUMBER, 3);
    charspec_cs0(b + LVD_DESC_CHARSET);
    udf_dstring_encode(b + LVD_LV_ID, 128, label(m));
    put32(b, LVD_BLOCK_SIZE, m->bs);
    regid_domain(m, b + LVD_DOMAIN_ID);
    put_long_ad(b + LVD_CONTENTS_USE, m->bs, L->fsd_lbn, L->file_pref);
    regid_impl(b + LVD_IMPL_ID);
    put32(b, LVD_INTEGRITY_SEQ, UDF_MKFS_VDS_LEN * m->bs);
    put32(b, LVD_INTEGRITY_SEQ + 4, L->lvid);

    uint8_t *p = b + LVD_PMAPS;
    uint32_t len = 6, n = 1;
    if (L->sparable) {
        /* the partition itself, with its spare packets, in place of the physical map */
        p[PMAP_TYPE] = 2;
        p[PMAP_LEN] = 64;
        regid_udf(m, p + PM2_TYPE_ID, ID_UDF_SPARABLE);
        put16(p, 36, 1);                        /* volume sequence number */
        put16(p, PM2_PARTNUM, 0);
        put16(p, PMS_PACKET_LEN, UDF_SPARE_PACKET);
        p[PMS_NUM_TABLES] = 2;
        put32(p, PMS_TABLE_SIZE, L->stable_bytes);
        put32(p, PMS_TABLE_LOCS, L->stable_loc[0]);
        put32(p, PMS_TABLE_LOCS + 4, L->stable_loc[1]);
        len = 64;
    } else {
        p[PMAP_TYPE] = 1;
        p[PMAP_LEN] = 6;
        put16(p, 2, 1);                         /* volume sequence number */
        put16(p, PM1_PARTNUM, 0);
    }
    if (L->write_once) {
        p += 6;
        p[PMAP_TYPE] = 2;
        p[PMAP_LEN] = 64;
        regid_udf(m, p + PM2_TYPE_ID, ID_UDF_VIRTUAL);
        put16(p, 36, 1);                        /* volume sequence number */
        put16(p, PM2_PARTNUM, 0);
        len += 64;
        n++;
    } else if (m->o->udf_rev >= 0x0250) {
        p += len;
        p[PMAP_TYPE] = 2;
        p[PMAP_LEN] = 64;
        regid_udf(m, p + PM2_TYPE_ID, ID_UDF_METADATA);
        put16(p, 36, 1);                        /* volume sequence number */
        put16(p, PM2_PARTNUM, 0);
        put32(p, PMM_META_FILE, L->meta_fe);
        put32(p, PMM_MIRROR_FILE, L->mirror_fe);
        put32(p, PMM_BITMAP_FILE, L->bitmap_fe);
        put32(p, PMM_ALLOC_UNIT, UDF_MKFS_ALIGN);
        put16(p, PMM_ALIGN_UNIT, UDF_MKFS_ALIGN);
        p[PMM_FLAGS] = m->o->dup_metadata ? 1 : 0;
        len += 64;
        n++;
    }
    put32(b, LVD_MAP_TABLE_LEN, len);
    put32(b, LVD_NUM_PMAPS, n);
    tag(b, TID_LVD, loc, LVD_PMAPS + len);
}

static void make_usd(uint8_t *b, uint32_t loc)
{
    put32(b, VDS_NUMBER, 4);
    put32(b, USD_NUM_EXTENTS, 0);
    tag(b, TID_USD, loc, USD_SIZE);
}

static void make_td(uint8_t *b, uint32_t loc) { tag(b, TID_TD, loc, DESC_SIZE); }

/* The order (and sequence numbers) Windows writes; its chkdsk /f rewrites
 * any other order into this one. */
static void make_vds(mk_t *m, uint8_t *area, uint32_t first)
{
    uint32_t bs = m->bs;
    make_pvd(m, area + 0 * bs, first + 0);
    make_pd(m, area + 1 * bs, first + 1);
    make_lvd(m, area + 2 * bs, first + 2);
    make_usd(area + 3 * bs, first + 3);
    make_iuvd(m, area + 4 * bs, first + 4);
    make_td(area + 5 * bs, first + 5);
}

static void make_avdp(mk_t *m, uint8_t *b, uint32_t loc)
{
    put32(b, AVDP_MAIN_VDS, UDF_MKFS_VDS_LEN * m->bs);
    put32(b, AVDP_MAIN_VDS + 4, m->L.mvds);
    put32(b, AVDP_RESERVE_VDS, UDF_MKFS_VDS_LEN * m->bs);
    put32(b, AVDP_RESERVE_VDS + 4, m->L.rvds);
    tag(b, TID_AVDP, loc, DESC_SIZE);
}

static void make_lvid(mk_t *m, uint8_t *b, uint32_t loc)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint32_t np = m->o->udf_rev >= 0x0250 || L->write_once ? 2 : 1;
    udf_ts_encode(b + LVID_TIME, &m->now);
    put32(b, LVID_TYPE, LVID_CLOSE);
    put64(b, LVID_UNIQUE_ID, 16);               /* next unique ID; 0-15 are reserved */
    put32(b, LVID_NUM_PARTS, np);
    put32(b, LVID_IU_LEN, LVIDIU_SIZE);
    put32(b, LVID_TABLES + 0, L->phys_free);
    put32(b, LVID_TABLES + 4 * np, L->part_len);
    if (np == 2) {
        put32(b, LVID_TABLES + 4, L->meta_free);
        put32(b, LVID_TABLES + 4 * np + 4, L->meta_len);
    }
    uint8_t *iu = b + LVID_TABLES + 8 * np;
    regid_impl(iu + LVIDIU_IMPL_ID);
    put32(iu, LVIDIU_NUM_FILES, 0);
    put32(iu, LVIDIU_NUM_DIRS, 1);
    put16(iu, LVIDIU_MIN_READ, m->min_read);
    put16(iu, LVIDIU_MIN_WRITE, m->o->udf_rev);
    put16(iu, LVIDIU_MAX_WRITE, m->o->udf_rev);
    tag(b, TID_LVID, loc, LVID_TABLES + 8 * np + LVIDIU_SIZE);
}

/* ------------------------------------------------------------------------- */
/* file structure                                                            */
/* ------------------------------------------------------------------------- */

/*
 * A file entry: EFE for 2.50+, FE for 2.01. `data` (len bytes) is either the
 * embedded content (ad_type AD_IN_ICB) or the allocation descriptors.
 */
static void make_fe(mk_t *m, uint8_t *b, uint32_t loc, uint8_t ftype, int ad_type, uint32_t uid,
                    uint32_t gid, uint32_t perms, uint16_t links, uint64_t info, uint64_t blocks,
                    const uint8_t *data, uint32_t len)
{
    bool efe = m->o->udf_rev >= 0x0250;
    put16(b, ICB_STRATEGY, 4);
    put16(b, ICB_MAX_ENTRIES, 1);
    b[ICB_FILE_TYPE] = ftype;
    put16(b, ICB_FLAGS, (uint16_t)ad_type);
    put32(b, FE_UID, uid);
    put32(b, FE_GID, gid);
    put32(b, FE_PERMS, perms);
    put16(b, FE_LINKS, links);
    put64(b, FE_INFO_LEN, info);
    size_t hdr;
    if (efe) {
        put64(b, EFE_OBJECT_SIZE, info);
        put64(b, EFE_BLOCKS, blocks);
        udf_ts_encode(b + EFE_ATIME, &m->now);
        udf_ts_encode(b + EFE_MTIME, &m->now);
        udf_ts_encode(b + EFE_CRTIME, &m->now);
        udf_ts_encode(b + EFE_ATTRTIME, &m->now);
        put32(b, EFE_CHECKPOINT, 1);
        regid_impl(b + EFE_IMPL_ID);
        put64(b, EFE_UNIQUE_ID, 0);
        put32(b, EFE_EA_LEN, 0);
        put32(b, EFE_AD_LEN, len);
        hdr = EFE_SIZE;
    } else {
        put64(b, FE_BLOCKS, blocks);
        udf_ts_encode(b + FE_ATIME, &m->now);
        udf_ts_encode(b + FE_MTIME, &m->now);
        udf_ts_encode(b + FE_ATTRTIME, &m->now);
        put32(b, FE_CHECKPOINT, 1);
        regid_impl(b + FE_IMPL_ID);
        put64(b, FE_UNIQUE_ID, 0);
        put32(b, FE_EA_LEN, 0);
        put32(b, FE_AD_LEN, len);
        hdr = FE_SIZE;
    }
    memcpy(b + hdr, data, len);
    tag(b, efe ? TID_EFE : TID_FE, loc, hdr + len);
}

static void make_fsd(mk_t *m, uint8_t *b, uint32_t loc)
{
    udf_ts_encode(b + FSD_REC_TIME, &m->now);
    put16(b, FSD_ILEVEL, 3);
    put16(b, FSD_MAX_ILEVEL, 3);
    put32(b, FSD_CHARSET_LIST, 1);
    put32(b, FSD_MAX_CHARSET, 1);
    put32(b, FSD_FILESET_NUM, 0);
    put32(b, FSD_FSD_NUM, 0);
    charspec_cs0(b + FSD_LVI_CHARSET);
    udf_dstring_encode(b + FSD_LV_ID, 128, label(m));
    charspec_cs0(b + FSD_FS_CHARSET);
    udf_dstring_encode(b + FSD_FILESET_ID, 32, label(m));
    put_long_ad(b + FSD_ROOT_ICB, m->bs, m->L.root_lbn, m->L.file_pref);
    regid_domain(m, b + FSD_DOMAIN_ID);
    tag(b, TID_FSD, loc, DESC_SIZE);
}

/* Root directory: a file entry with the parent FID embedded. */
static void make_root(mk_t *m, uint8_t *b)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint8_t fid[64] = { 0 };
    size_t fs = fid_size(0, 0);
    put16(fid, FID_VERSION, 1);
    fid[FID_CHARS] = FIDC_DIRECTORY | FIDC_PARENT;
    fid[FID_NAME_LEN] = 0;
    put_long_ad(fid + FID_ICB, m->bs, L->root_lbn, L->file_pref);   /* unique ID 0 in impl use */
    put16(fid, FID_IU_LEN, 0);
    tag(fid, TID_FID, L->root_lbn, fs);
    make_fe(m, b, L->root_lbn, FT_DIR, AD_IN_ICB, m->o->uid, m->o->gid, PERM_ALL, 1, fs, 0,
            fid, (uint32_t)fs);
}

/* A Space Bitmap Descriptor for `nbits` blocks, with `used` deciding which are in use. */
static void sbd_header(uint8_t *b, uint32_t loc, uint32_t nbits)
{
    put32(b, SBD_NUM_BITS, nbits);
    put32(b, SBD_NUM_BYTES, div_up(nbits, 8));
    put16(b, TAG_SERIAL, 1);
    udf_tag_make(b, TID_SBD, TAG_VER, loc, SBD_BITMAP - TAG_SIZE);   /* CRC over the header */
}

/* Write the physical partition's Space Bitmap Descriptor, streaming. */
static int write_phys_sbd(mk_t *m)
{
    const udf_mkfs_layout_t *L = &m->L;
    bool meta = m->o->udf_rev >= 0x0250, dup = m->o->dup_metadata;
    uint32_t chunk = 256, bs = m->bs;           /* blocks per write */
    uint8_t *buf = malloc((size_t)chunk * bs);
    if (!buf)
        return -ENOMEM;
    int err = 0;
    uint64_t byte_pos = 0;                      /* offset in the descriptor */
    /* used blocks are all below low_end, except a duplicate mirror at hi_start */
    uint64_t low_end = meta ? (uint64_t)L->mirror_fe + 1 : (uint64_t)L->root_lbn + 1;
    uint64_t hi_start = meta && dup ? L->mirror_start : L->part_len;
    for (uint32_t blk = 0; blk < L->sbd_blocks && !err; blk += chunk) {
        uint32_t n = L->sbd_blocks - blk < chunk ? L->sbd_blocks - blk : chunk;
        memset(buf, 0, (size_t)n * bs);
        for (size_t i = 0; i < (size_t)n * bs; i++, byte_pos++) {
            if (byte_pos < SBD_BITMAP)
                continue;
            uint64_t first = (byte_pos - SBD_BITMAP) * 8;
            if (first >= L->part_len)
                break;
            uint8_t v = 0;
            if (first >= low_end && first + 8 <= hi_start) {
                v = 0xFF;                       /* nothing used here: all free */
            } else {
                for (int k = 0; k < 8 && first + k < L->part_len; k++)
                    if (!phys_used(L, meta, dup, first + k))
                        v |= (uint8_t)(1u << k);
            }
            buf[i] = v;
        }
        if (blk == 0)
            sbd_header(buf, 0, L->part_len);
        err = wr(m, (uint64_t)L->part_start + blk, n, buf);
    }
    free(buf);
    return err;
}

static int write_partition(mk_t *m)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint32_t bs = m->bs;
    uint64_t ps = L->part_start;
    uint8_t *b = calloc(4, bs);
    if (!b)
        return -ENOMEM;
    int err = write_phys_sbd(m);

    if (!err && m->o->udf_rev < 0x0250) {
        make_fsd(m, b, L->fsd_lbn);
        make_root(m, b + bs);
        err = wr(m, ps + L->fsd_lbn, 2, b);
        free(b);
        return err;
    }

    /* metadata, mirror and bitmap files (physical partition) */
    uint8_t ad[8];
    if (!err) {
        memset(b, 0, 4 * (size_t)bs);
        put_short_ad(ad, L->meta_len * bs, L->meta_start);
        make_fe(m, b, L->meta_fe, FT_METADATA, AD_SHORT, UINT32_MAX, UINT32_MAX, PERM_ALL, 0,
                (uint64_t)L->meta_len * bs, L->meta_len, ad, 8);

        uint32_t nbits = L->meta_len, mbytes = SBD_BITMAP + div_up(nbits, 8);
        uint8_t *sbd = calloc(1, (size_t)div_up(mbytes, bs) * bs);
        if (!sbd) {
            free(b);
            return -ENOMEM;
        }
        memset(sbd + SBD_BITMAP, 0xFF, nbits / 8);
        if (nbits % 8)
            sbd[SBD_BITMAP + nbits / 8] = (uint8_t)((1u << (nbits % 8)) - 1);
        sbd[SBD_BITMAP] &= (uint8_t)~((1u << L->fsd_lbn) | (1u << L->root_lbn));
        if (!L->bitmap_data_blocks) {
            sbd_header(sbd, L->bitmap_fe, nbits);
            make_fe(m, b + bs, L->bitmap_fe, FT_METADATA_BITMAP, AD_IN_ICB, UINT32_MAX, UINT32_MAX,
                    PERM_ALL, 0, mbytes, 0, sbd, mbytes);
            err = wr(m, ps + L->meta_fe, 2, b);
        } else {
            sbd_header(sbd, L->bitmap_data, nbits);
            put_short_ad(ad, mbytes, L->bitmap_data);
            make_fe(m, b + bs, L->bitmap_fe, FT_METADATA_BITMAP, AD_SHORT, UINT32_MAX, UINT32_MAX,
                    PERM_ALL, 0, mbytes, L->bitmap_data_blocks, ad, 8);
            err = wr(m, ps + L->meta_fe, 2, b);
            if (!err)
                err = wr(m, ps + L->bitmap_data, L->bitmap_data_blocks, sbd);
        }
        free(sbd);
    }

    /* metadata extent: FSD, root, the rest zeroed */
    if (!err)
        err = zero_fill(m, ps + L->meta_start, L->meta_len);
    if (!err) {
        memset(b, 0, 4 * (size_t)bs);
        make_fsd(m, b, L->fsd_lbn);
        make_root(m, b + bs);
        err = wr(m, ps + L->meta_start + L->fsd_lbn, 2, b);
        if (!err && m->o->dup_metadata) {
            err = zero_fill(m, ps + L->mirror_start, L->meta_len);
            if (!err)
                err = wr(m, ps + L->mirror_start + L->fsd_lbn, 2, b);
        }
    }
    if (!err) {
        memset(b, 0, 4 * (size_t)bs);
        put_short_ad(ad, L->meta_len * bs, L->mirror_start);
        make_fe(m, b, L->mirror_fe, FT_METADATA_MIRROR, AD_SHORT, UINT32_MAX, UINT32_MAX, PERM_ALL,
                0, (uint64_t)L->meta_len * bs, L->meta_len, ad, 8);
        err = wr(m, ps + L->mirror_fe, 1, b);
    }
    free(b);
    return err;
}

/* Write-once medium: everything in one sequential run from block 0. */
static int write_once_volume(mk_t *m)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint32_t bs = m->bs;
    uint8_t *all = calloc(L->written, bs);
    if (!all)
        return -ENOMEM;
    uint32_t vrs_desc = bs > 2048 ? bs : 2048;
    static const char *const vrs[3] = { "BEA01", "NSR03", "TEA01" };
    for (int i = 0; i < 3; i++) {
        uint8_t *v = all + UDF_VRS_START + (size_t)i * vrs_desc;
        memcpy(v + 1, vrs[i], 5);
        v[6] = 1;
    }
    make_vds(m, all + (size_t)L->mvds * bs, L->mvds);
    make_vds(m, all + (size_t)L->rvds * bs, L->rvds);
    make_lvid(m, all + (size_t)L->lvid * bs, L->lvid);
    make_td(all + (size_t)(L->lvid + 1) * bs, L->lvid + 1);
    make_avdp(m, all + (size_t)UDF_ANCHOR_BLOCK * bs, UDF_ANCHOR_BLOCK);
    uint8_t *part = all + (size_t)L->part_start * bs;
    make_fsd(m, part + (size_t)L->fsd_lbn * bs, L->fsd_lbn);
    make_root(m, part + (size_t)L->root_lbn * bs);

    /* the VAT (UDF 2.2.11): header, then virtual block -> partition block */
    uint8_t vat[160] = { 0 };
    put16(vat, VAT_HDR_LEN, 152);
    put16(vat, VAT_IU_LEN, 0);
    udf_dstring_encode(vat + 4, 128, label(m));
    put32(vat, VAT_PREV_VAT, 0xFFFFFFFFu);
    put32(vat, VAT_NUM_FILES, 0);
    put32(vat, VAT_NUM_DIRS, 1);
    put16(vat, VAT_MIN_READ, m->min_read);
    put16(vat, VAT_MIN_WRITE, m->o->udf_rev);
    put16(vat, VAT_MAX_WRITE, m->o->udf_rev);
    put32(vat, 152, L->fsd_lbn);
    put32(vat, 156, L->root_lbn);
    make_fe(m, part + (size_t)L->vat_lbn * bs, L->vat_lbn, FT_VAT20, AD_IN_ICB, UINT32_MAX, UINT32_MAX,
            0, 1, sizeof(vat), 0, vat, sizeof(vat));
    int err = wr(m, m->wo_skip, (uint32_t)(L->written - m->wo_skip), all + (size_t)m->wo_skip * bs);
    if (!err)
        err = sync_dev(m);
    free(all);
    /* an image ends with its VAT, where a reader looks for it */
    if (!err && m->dev.kind == UDF_DEV_IMAGE && ftruncate(m->dev.fd, (off_t)((L->written + m->dev.crypt_off) * bs)) < 0)
        err = -errno;
    return err;
}

static int write_volume(mk_t *m)
{
    const udf_mkfs_layout_t *L = &m->L;
    uint32_t bs = m->bs;
    int err;

    /* Head: system area, VRS, main VDS, LVID, anchor (blocks 0 .. part_start-1) */
    uint8_t *head = calloc(L->part_start, bs);
    if (!head)
        return -ENOMEM;
    uint32_t vrs_desc = bs > 2048 ? bs : 2048;
    static const char *const vrs[3] = { "BEA01", "NSR03", "TEA01" };
    for (int i = 0; i < 3; i++) {
        uint8_t *v = head + UDF_VRS_START + (size_t)i * vrs_desc;
        v[0] = 0;
        memcpy(v + 1, vrs[i], 5);
        v[6] = 1;
    }
    make_vds(m, head + (size_t)L->mvds * bs, L->mvds);
    make_lvid(m, head + (size_t)L->lvid * bs, L->lvid);
    make_td(head + (size_t)(L->lvid + 1) * bs, L->lvid + 1);
    make_avdp(m, head + (size_t)UDF_ANCHOR_BLOCK * bs, UDF_ANCHOR_BLOCK);
    if (L->sparable)
        make_sparing_table(m, head + (size_t)L->stable_loc[0] * bs, L->stable_loc[0]);
    if (L->open_end) {
        make_vds(m, head + (size_t)L->rvds * bs, L->rvds);
        make_avdp(m, head + (size_t)L->anchor2 * bs, L->anchor2);
    }

    /* An anchor another formatter left at N-256 (Windows does) would disagree
     * with ours for chkdsk. Before the partition, which may need the place. */
    err = 0;
    if (!L->open_end && !L->anchor3 && !m->dev.have_mmc && L->blocks > 2 * UDF_ANCHOR_BLOCK + 1 &&
        L->blocks - 257 >= L->part_start) {
        uint8_t *zero = calloc(1, bs);
        err = zero ? wr(m, L->blocks - 257, 1, zero) : -ENOMEM;
        free(zero);
    }

    /* Partition first, volume structure last: an interrupted format is not
     * recognized as UDF. */
    if (!err)
        err = write_partition(m);
    if (L->open_end) {
        if (!err)
            err = sync_dev(m);
        if (!err)
            err = wr(m, 0, L->part_start, head);
        if (!err)
            err = sync_dev(m);
        free(head);
        return err;
    }

    /* Tail: zero from the partition end, reserve VDS, anchor at N-1 */
    uint64_t tail_start = (uint64_t)L->part_start + L->part_len;
    uint32_t tail_n = (uint32_t)(L->blocks - tail_start);
    uint8_t *tail = calloc(tail_n, bs);
    if (!tail) {
        free(head);
        return -ENOMEM;
    }
    make_vds(m, tail + (size_t)(L->rvds - tail_start) * bs, L->rvds);
    if (L->sparable)
        make_sparing_table(m, tail + (size_t)(L->stable_loc[1] - tail_start) * bs, L->stable_loc[1]);
    make_avdp(m, tail + (size_t)(tail_n - 1) * bs, (uint32_t)(L->blocks - 1));
    if (L->anchor3)
        make_avdp(m, tail + (size_t)(L->anchor3 - tail_start) * bs, L->anchor3);
    if (!err)
        err = wr(m, tail_start, tail_n, tail);
    if (!err)
        err = sync_dev(m);
    if (!err)
        err = wr(m, 0, L->part_start, head);
    if (!err)
        err = sync_dev(m);
    free(head);
    free(tail);
    return err;
}

/* ------------------------------------------------------------------------- */

static uint32_t default_block_size(const char *path)
{
#ifdef _WIN32
    return udf_win_default_block_size(path);
#else
    struct stat st;
    if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        int ss = 0;
        if (fd >= 0) {
            if (ioctl(fd, BLKSSZGET, &ss) < 0)
                ss = 0;
            close(fd);
        }
        if (major(st.st_rdev) == 11)    /* SCSI CD/DVD/BD */
            return 2048;
        if (ss >= 512 && ss <= 4096)
            return (uint32_t)ss;
    }
    return 2048;
#endif
}

int udf_mkfs(const char *path, const udf_mkfs_opts_t *opt, udf_mkfs_layout_t *lay)
{
    mk_t m = { .o = opt };
    int err;
    if (opt->udf_rev != 0x0201 && opt->udf_rev != 0x0250 && opt->udf_rev != 0x0260) {
        fprintf(stderr, "mkudf26: unsupported UDF revision %x.%02x\n", opt->udf_rev >> 8,
                opt->udf_rev & 0xFF);
        return -EINVAL;
    }
    m.bs = opt->block_size ? opt->block_size : default_block_size(path);
    if (m.bs < 512 || m.bs > 4096 || (m.bs & (m.bs - 1))) {
        fprintf(stderr, "mkudf26: block size must be 512, 1024, 2048 or 4096\n");
        return -EINVAL;
    }
    m.min_read = opt->udf_rev >= 0x0250 ? 0x0250 : opt->udf_rev;
    clock_gettime(CLOCK_REALTIME, &m.now);
    m.volset_uniq = ((uint64_t)m.now.tv_sec << 32) ^ (uint64_t)m.now.tv_nsec ^ ((uint64_t)getpid() << 16);
    uint8_t probe[40];
    if (udf_utf8_to_cs0(label(&m), probe, 31) < 0) {
        fprintf(stderr, "mkudf26: label too long (max 30 Latin-1 or 15 other characters)\n");
        return -EINVAL;
    }

    if (opt->create && !opt->dry_run) {
        if (!opt->blocks) {
            fprintf(stderr, "mkudf26: creating an image needs its size\n");
            return -EINVAL;
        }
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) < 0) {
            err = -errno;
            fprintf(stderr, "mkudf26: %s: %s\n", path, strerror(errno));
            if (fd >= 0)
                close(fd);
            return err;
        }
        if (!S_ISREG(st.st_mode) || ftruncate(fd, (off_t)(opt->blocks * m.bs)) < 0) {
            fprintf(stderr, "mkudf26: %s: cannot set the image size%s\n", path,
                    S_ISREG(st.st_mode) ? "" : " (not a regular file)");
            close(fd);
            return -EINVAL;
        }
        close(fd);
    }

    if (opt->dry_run && opt->create) {
        m.L.blocks = opt->blocks;
    } else {
        if ((err = udf_dev_open(&m.dev, path, opt->dry_run, m.bs)) < 0) {
            fprintf(stderr, "mkudf26: cannot open %s: %s\n", path,
                    err == -EROFS && m.dev.have_mmc && m.dev.mmc.why_not ? m.dev.mmc.why_not : strerror(-err));
            return err;
        }
        m.L.blocks = opt->blocks && opt->blocks < m.dev.total_blocks ? opt->blocks : m.dev.total_blocks;
        m.L.open_end = m.dev.seq_grow && !opt->write_once;
        /* a CD in fixed packets: each new track (session) starts at its
         * physical address, so later sessions reach past the first track's
         * capacity: the partition spans the disc up to its physical end */
        if (!opt->blocks && m.dev.mmc.cd_packet && m.dev.mmc.cd_leadout > m.L.blocks) {
            m.L.blocks = m.dev.mmc.cd_leadout;
            if (m.dev.total_blocks < m.L.blocks)
                m.dev.total_blocks = m.L.blocks;
        }
        if (opt->blocks > m.dev.total_blocks)
            fprintf(stderr, "mkudf26: warning: %s holds only %llu blocks\n", path,
                    (unsigned long long)m.dev.total_blocks);
    }
    m.L.bs = m.bs;
    m.L.write_once = opt->write_once || m.dev.write_once;
    /* An encryption header just written: a DVD-R leaves a linking block
     * (16 blocks) after it, inside the system area, which stays empty: the
     * volume starts after it */
    if (m.dev.write_once && m.dev.crypt_off && atomic_load(&m.dev.seq_end) <= UDF_VRS_START / m.bs)
        m.wo_skip = (uint32_t)atomic_load(&m.dev.seq_end);
    if (m.dev.write_once && atomic_load(&m.dev.seq_end) != m.wo_skip) {
        fprintf(stderr, "mkudf26: %s is a write-once disc that is already recorded: it cannot be formatted again\n",
                path);
        if (m.dev.fd > 0)
            udf_dev_close(&m.dev);
        return -EROFS;
    }
    err = plan(&m);
    if (!err && !opt->dry_run)
        err = m.L.write_once ? write_once_volume(&m) : write_volume(&m);
    while (m.written) {
        struct written *w = m.written;
        m.written = w->next;
        free(w);
    }
    if (lay)
        *lay = m.L;
    if (m.dev.fd > 0)
        udf_dev_close(&m.dev);
    return err;
}
