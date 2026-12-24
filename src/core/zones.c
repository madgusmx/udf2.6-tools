/*
 * zones.c - Damaged zones on the medium: the UDF Non-Allocatable Space Stream.
 *
 * Discarded skip units (see docs/DAMAGED_ZONES.md) are recorded as the
 * extents of the stream "*UDF Non-Allocatable Space" in the System Stream
 * Directory of the File Set Descriptor (UDF 2.00+), and marked allocated in
 * the space bitmap: a system stream is not part of the file tree, and other
 * implementations never allocate there although they know nothing of this
 * driver. The extents are long_ads into the physical partition (on 2.50+
 * the stream's own entry lives in the metadata partition), "allocated, not
 * recorded".
 *
 * Other streams of an existing system stream directory are kept.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "udf_ondisk.h"
#include "udf_vol.h"

#define IMPL_ID         "*udf-fuse"
#define ICBF_SYSTEM     0x0400
#define ICBF_STREAM     0x2000
#define FIDC_DIRECTORY  0x02
#define FIDC_PARENT     0x08
#define FIDC_METADATA   0x10
#define FID_FIXED       38
#define MAX_SYSDIR      (8u * 2048u)        /* largest system stream directory handled */

static const uint8_t nas_fi[] = "\x08*UDF Non-Allocatable Space";
#define NAS_FI_LEN      (sizeof(nas_fi) - 1)
static const uint8_t os_suffix[2] = { 4, 5 };

static void vlogz(const char *fmt, const char *what, int err)
{
    fprintf(stderr, fmt, what, strerror(-err));
}

/* Allocation descriptors of an (E)FE in `b`: offset, length, type. */
static int fe_ads(const uint8_t *b, uint32_t bs, uint32_t *off, uint32_t *len, int *type)
{
    uint16_t id = get16(b, TAG_IDENT);
    if (id != TID_FE && id != TID_EFE)
        return -EIO;
    bool efe = id == TID_EFE;
    uint32_t ea = get32(b, efe ? EFE_EA_LEN : FE_EA_LEN), ad = get32(b, efe ? EFE_AD_LEN : FE_AD_LEN);
    uint32_t o = (efe ? EFE_SIZE : FE_SIZE) + ea;
    if ((uint64_t)o + ad > bs)
        return -EIO;
    *off = o;
    *len = ad;
    *type = get16(b, ICB_FLAGS) & 7;
    return 0;
}

/* The data of a small (E)FE (a directory): embedded or in a few extents. */
static int fe_data(udf_vol_t *vol, const uint8_t *b, udf_lbaddr_t loc, uint8_t **out, uint32_t *outlen)
{
    uint32_t bs = vol->bs, off, len;
    int type;
    if (fe_ads(b, bs, &off, &len, &type))
        return -EIO;
    uint64_t info = get64(b, FE_INFO_LEN);
    if (info > MAX_SYSDIR)
        return -EFBIG;
    uint8_t *d = calloc(1, info ? info : 1);
    if (!d)
        return -ENOMEM;
    if (type == AD_IN_ICB) {
        if (info > len) {
            free(d);
            return -EIO;
        }
        memcpy(d, b + off, info);
    } else if (type == AD_SHORT || type == AD_LONG) {
        uint32_t sz = type == AD_SHORT ? 8 : 16, got = 0;
        uint8_t *blk = malloc(bs);
        if (!blk) {
            free(d);
            return -ENOMEM;
        }
        for (uint32_t o = 0; o + sz <= len && got < info; o += sz) {
            uint32_t el = get32(b, off + o) & EXT_LEN_MASK, lbn = get32(b, off + o + 4);
            uint16_t pref = type == AD_SHORT ? loc.pref : get16(b, off + o + 8);
            for (uint32_t k = 0; k * bs < el && got < info; k++) {
                int err = udf_vol_read(vol, pref, lbn + k, 1, blk);
                if (err) {
                    free(blk);
                    free(d);
                    return err;
                }
                uint32_t n = info - got < bs ? (uint32_t)(info - got) : bs;
                memcpy(d + got, blk, n);
                got += n;
            }
        }
        free(blk);
    } else {
        free(d);
        return -EIO;
    }
    *out = d;
    *outlen = (uint32_t)info;
    return 0;
}

/* Length of the FID at d[o], or 0 if it is not one. */
static uint32_t fid_len(const uint8_t *d, uint32_t o, uint32_t n)
{
    if (o + FID_FIXED > n || get16(d + o, TAG_IDENT) != TID_FID)
        return 0;
    uint32_t l = (FID_FIXED + get16(d + o, FID_IU_LEN) + d[o + FID_NAME_LEN] + 3) & ~3u;
    return o + l <= n ? l : 0;
}

static bool is_nas(const uint8_t *d, uint32_t o)
{
    uint16_t iu = get16(d + o, FID_IU_LEN);
    return d[o + FID_NAME_LEN] == NAS_FI_LEN && !memcmp(d + o + FID_IU + iu, nas_fi, NAS_FI_LEN);
}

int udf_vol_load_zones(udf_vol_t *vol)
{
    if (vol->stream_root.pref == 0xFFFF)
        return 0;
    uint32_t bs = vol->bs;
    uint8_t *b = malloc(bs), *d = NULL;
    uint32_t n = 0;
    if (!b)
        return -ENOMEM;
    int err = udf_vol_read(vol, vol->stream_root.pref, vol->stream_root.lbn, 1, b);
    if (!err && !udf_tag_ok(b, bs, TID_EFE, vol->stream_root.lbn) && !udf_tag_ok(b, bs, TID_FE, vol->stream_root.lbn))
        err = -EIO;
    if (!err)
        err = fe_data(vol, b, vol->stream_root, &d, &n);
    if (err) {
        vlogz("udf: cannot read the %s (%s); damaged zones on this volume are unknown\n",
              "system stream directory", err);
        free(b);
        return 0;                       /* not fatal: the volume stays usable */
    }
    vol->sysdir_loc = vol->stream_root;
    vol->sysdir_data = d;
    vol->sysdir_len = n;

    for (uint32_t o = 0, l; (l = fid_len(d, o, n)); o += l) {
        if (!is_nas(d, o) || (d[o + FID_CHARS] & 0x04))         /* deleted */
            continue;
        udf_lbaddr_t loc;
        udf_lbaddr_get(d + o + FID_ICB + 4, &loc);
        if (udf_vol_read(vol, loc.pref, loc.lbn, 1, b) ||
            (!udf_tag_ok(b, bs, TID_EFE, loc.lbn) && !udf_tag_ok(b, bs, TID_FE, loc.lbn))) {
            fprintf(stderr, "udf: cannot read the non-allocatable space stream\n");
            break;
        }
        vol->nas_loc = loc;
        uint32_t off, len;
        int type;
        if (fe_ads(b, bs, &off, &len, &type) || (type != AD_SHORT && type != AD_LONG))
            break;
        uint32_t sz = type == AD_SHORT ? 8 : 16;
        for (uint32_t a = 0; a + sz <= len; a += sz) {
            uint32_t el = get32(b, off + a) & EXT_LEN_MASK, lbn = get32(b, off + a + 4);
            uint16_t pref = type == AD_SHORT ? loc.pref : get16(b, off + a + 8);
            uint64_t block;
            uint32_t contig;
            if (!el)
                break;
            if (udf_vol_map(vol, pref, lbn, &block, &contig))
                continue;
            udf_dev_add_zone(&vol->dev, block, (el + bs - 1) / bs);
        }
        break;
    }
    free(b);
    if (vol->dev.nzones) {
        uint64_t blocks = 0;
        for (unsigned z = 0; z < vol->dev.nzones; z++)
            blocks += vol->dev.zones[z].len;
        fprintf(stderr, "udf: %u damaged zone(s) recorded on this volume, %llu MB set aside\n", vol->dev.nzones,
                (unsigned long long)(blocks * bs >> 20));
    }
    return 0;
}

void udf_vol_make_efe(udf_vol_t *vol, uint8_t *b, uint32_t loc, uint8_t ftype, uint16_t flags, uint64_t info,
                     uint64_t blocks, const uint8_t *ads, uint32_t adlen)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    memset(b, 0, vol->bs);
    put16(b, TAG_SERIAL, vol->serial);
    put16(b, ICB_STRATEGY, 4);
    put16(b, ICB_MAX_ENTRIES, 1);
    b[ICB_FILE_TYPE] = ftype;
    put16(b, ICB_FLAGS, flags);
    put32(b, FE_UID, 0xFFFFFFFF);
    put32(b, FE_GID, 0xFFFFFFFF);
    put32(b, FE_PERMS, 0x1084);                 /* read for owner, group, others */
    put16(b, EFE_LINKS, 1);
    put64(b, EFE_INFO_LEN, info);
    put64(b, EFE_OBJECT_SIZE, info);
    put64(b, EFE_BLOCKS, blocks);
    udf_ts_encode(b + EFE_ATIME, &now);
    udf_ts_encode(b + EFE_MTIME, &now);
    udf_ts_encode(b + EFE_CRTIME, &now);
    udf_ts_encode(b + EFE_ATTRTIME, &now);
    put32(b, EFE_CHECKPOINT, 1);
    udf_regid_set(b + EFE_IMPL_ID, IMPL_ID, os_suffix, 2);
    put64(b, EFE_UNIQUE_ID, 0);                 /* system streams: 0 */
    put32(b, EFE_AD_LEN, adlen);
    memcpy(b + EFE_SIZE, ads, adlen);
    udf_tag_make(b, TID_EFE, get16(vol->fsd, TAG_VERSION), loc, EFE_SIZE + adlen - TAG_SIZE);
}

/* A FID at f (zeroed by the caller); returns its length. */
uint32_t udf_vol_make_fid(udf_vol_t *vol, uint8_t *f, uint8_t chars, udf_lbaddr_t icb, const uint8_t *fi,
                          uint8_t fil, uint32_t loc)
{
    uint32_t l = (FID_FIXED + fil + 3) & ~3u;
    put16(f, TAG_SERIAL, vol->serial);
    put16(f, FID_VERSION, 1);
    f[FID_CHARS] = chars;
    f[FID_NAME_LEN] = fil;
    put32(f, FID_ICB, vol->bs);
    udf_lbaddr_put(f + FID_ICB + 4, icb);
    put16(f, FID_IU_LEN, 0);
    if (fil)
        memcpy(f + FID_IU, fi, fil);
    udf_tag_make(f, TID_FID, get16(vol->fsd, TAG_VERSION), loc, l - TAG_SIZE);
    return l;
}

int udf_vol_write_zones(udf_vol_t *vol)
{
    if (!vol->rw || vol->append || !vol->zones_dirty)
        return 0;
    uint32_t bs = vol->bs;
    udf_space_t msp = UDF_SPACE_META;
    uint16_t mpref = udf_vol_space_pref(vol, msp);
    const udf_part_t *pp = &vol->parts[vol->pmaps[vol->phys_pref].part];
    uint16_t tagver = get16(vol->fsd, TAG_VERSION);
    int err = 0;

    /* where the stream's entry and the directory go */
    if (vol->nas_loc.pref == 0xFFFF) {
        uint32_t lbn;
        if ((err = udf_vol_alloc_aligned(vol, msp, 1, 1, &lbn)))
            return err;
        vol->nas_loc = (udf_lbaddr_t){ lbn, mpref };
    }
    bool new_dir = vol->sysdir_loc.pref == 0xFFFF;
    if (new_dir) {
        uint32_t lbn;
        if ((err = udf_vol_alloc_aligned(vol, msp, 1, 1, &lbn)))
            return err;
        vol->sysdir_loc = (udf_lbaddr_t){ lbn, mpref };
    }

    /* the stream: one long_ad per zone (split at the extent length limit) */
    uint32_t max_ads = (bs - EFE_SIZE) / 16, nads = 0;
    uint8_t *ads = calloc(max_ads, 16);
    if (!ads)
        return -ENOMEM;
    uint64_t total = 0;
    uint32_t ext_max = EXT_LEN_MASK / bs;                       /* blocks per extent */
    for (unsigned z = 0; z < vol->dev.nzones; z++) {
        uint64_t s = vol->dev.zones[z].start, e = s + vol->dev.zones[z].len;
        if (s < pp->start)
            s = pp->start;
        if (e > (uint64_t)pp->start + pp->length)
            e = (uint64_t)pp->start + pp->length;
        while (s < e) {
            if (nads == max_ads) {
                fprintf(stderr, "udf: more damaged zones than one entry holds; only the first %u recorded\n", max_ads);
                s = e;
                z = vol->dev.nzones;
                break;
            }
            uint32_t n = e - s < ext_max ? (uint32_t)(e - s) : ext_max;
            put32(ads, nads * 16, (EXT_ALLOCATED << 30) | (n * bs));
            put32(ads, nads * 16 + 4, (uint32_t)(s - pp->start));
            put16(ads, nads * 16 + 8, (uint16_t)vol->phys_pref);
            nads++;
            total += n;
            s += n;
        }
    }
    uint8_t *b = calloc(1, bs);
    if (!b) {
        free(ads);
        return -ENOMEM;
    }
    udf_vol_make_efe(vol, b, vol->nas_loc.lbn, FT_FILE, AD_LONG | ICBF_SYSTEM | ICBF_STREAM, total * bs, total, ads,
             nads * 16);
    free(ads);
    err = udf_vol_write(vol, vol->nas_loc.pref, vol->nas_loc.lbn, 1, b, UDF_BC_META);

    /* the directory: its parent FID, the other streams it held, ours */
    uint8_t *d = calloc(1, bs);
    uint32_t dl = 0;
    if (!d) {
        free(b);
        return -ENOMEM;
    }
    if (!err) {
        dl += udf_vol_make_fid(vol, d, FIDC_DIRECTORY | FIDC_PARENT, vol->sysdir_loc, NULL, 0, vol->sysdir_loc.lbn);
        for (uint32_t o = 0, l; vol->sysdir_data && (l = fid_len(vol->sysdir_data, o, vol->sysdir_len)); o += l) {
            const uint8_t *f = vol->sysdir_data + o;
            if ((f[FID_CHARS] & FIDC_PARENT) || is_nas(vol->sysdir_data, o) || (f[FID_CHARS] & 0x04))
                continue;
            if (dl + l > bs - EFE_SIZE) {
                err = -EFBIG;
                break;
            }
            memcpy(d + dl, f, l);
            udf_tag_make(d + dl, TID_FID, get16(f, TAG_VERSION), vol->sysdir_loc.lbn, l - TAG_SIZE);
            dl += l;
        }
        if (!err && dl + FID_FIXED + NAS_FI_LEN + 3 <= bs - EFE_SIZE)
            dl += udf_vol_make_fid(vol, d + dl, FIDC_METADATA, vol->nas_loc, nas_fi, NAS_FI_LEN, vol->sysdir_loc.lbn);
        else if (!err)
            err = -EFBIG;
    }
    if (!err) {
        udf_vol_make_efe(vol, b, vol->sysdir_loc.lbn, FT_STREAMDIR, AD_IN_ICB | ICBF_SYSTEM, dl, 0, d, dl);
        err = udf_vol_write(vol, vol->sysdir_loc.pref, vol->sysdir_loc.lbn, 1, b, UDF_BC_META);
    }
    free(d);
    /* a new directory: the File Set Descriptor points to it */
    if (!err && new_dir) {
        put32(vol->fsd, FSD_STREAM_DIR_ICB, bs);
        udf_lbaddr_put(vol->fsd + FSD_STREAM_DIR_ICB + 4, vol->sysdir_loc);
        udf_tag_make(vol->fsd, TID_FSD, tagver, vol->fsd_loc.lbn, get16(vol->fsd, TAG_CRC_LEN));
        err = udf_vol_write(vol, vol->fsd_loc.pref, vol->fsd_loc.lbn, 1, vol->fsd, UDF_BC_META);
        if (!err)
            vol->stream_root = vol->sysdir_loc;
    }
    free(b);
    if (err)
        vlogz("udf: cannot record the %s: %s (retrying at the next commit)\n", "damaged zones", err);
    else
        vol->zones_dirty = false;
    return err;
}

/* ------------------------------------------------------------------------- */
/* Failed writes: discard the skip unit, move its contents, record the zone  */
/* ------------------------------------------------------------------------- */

/* The block cache's writer reports a run that failed to write or verify. */
void udf_vol_write_failed_cb(void *arg, uint64_t lba, uint32_t count, int err)
{
    udf_vol_t *vol = arg;
    pthread_mutex_lock(&vol->fail_mu);
    if (vol->nfails == vol->capfails) {
        size_t cap = vol->capfails ? vol->capfails * 2 : 16;
        void *n = realloc(vol->fails, cap * sizeof(*vol->fails));
        if (!n) {
            pthread_mutex_unlock(&vol->fail_mu);
            return;                     /* retried as before */
        }
        vol->fails = n;
        vol->capfails = cap;
    }
    vol->fails[vol->nfails].lba = lba;
    vol->fails[vol->nfails].count = count;
    vol->fails[vol->nfails].err = err;
    vol->nfails++;
    pthread_mutex_unlock(&vol->fail_mu);
}

static bool overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m)
{
    return a < b + m && b < a + n;
}

static bool exts_overlap(const udf_extlist_t *l, uint64_t base, uint32_t bs, uint64_t s, uint64_t n)
{
    for (uint32_t i = 0; i < l->n; i++)
        if (l->v[i].len && overlaps(s, n, base + l->v[i].loc.lbn, (l->v[i].len + bs - 1) / bs))
            return true;
    return false;
}

static bool loc_in(udf_vol_t *vol, udf_lbaddr_t a, uint64_t s, uint64_t n)
{
    uint64_t block;
    uint32_t contig;
    return a.pref != 0xFFFF && !udf_vol_map(vol, a.pref, a.lbn, &block, &contig) && block >= s && block < s + n;
}

const char *udf_vol_unit_fixed(udf_vol_t *vol, uint64_t s, uint64_t n)
{
    const udf_part_t *p = &vol->parts[vol->pmaps[vol->phys_pref].part];
    uint32_t bs = vol->bs;
    if (s < p->start || s + n > (uint64_t)p->start + p->length)
        return "volume structures outside the partition";
    if (p->ubm_bytes && overlaps(s, n, (uint64_t)p->start + p->ubm_lbn, (p->ubm_bytes + bs - 1) / bs))
        return "the space bitmap";
    if (vol->meta_pref >= 0) {
        const udf_pmap_t *m = &vol->pmaps[vol->meta_pref];
        if (exts_overlap(&m->meta, p->start, bs, s, n) || exts_overlap(&m->mirror, p->start, bs, s, n) ||
            exts_overlap(&vol->meta_bm.where, p->start, bs, s, n) ||
            overlaps(s, n, (uint64_t)p->start + m->meta_lbn, 1) ||
            overlaps(s, n, (uint64_t)p->start + m->mirror_lbn, 1) ||
            (m->bitmap_lbn != 0xFFFFFFFF && overlaps(s, n, (uint64_t)p->start + m->bitmap_lbn, 1)))
            return "the metadata partition";
    }
    if (loc_in(vol, vol->fsd_loc, s, n) || loc_in(vol, vol->sysdir_loc, s, n) || loc_in(vol, vol->nas_loc, s, n))
        return "the file set descriptor or a system stream";
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Sparable partitions: a failed packet moves to a spare packet (UDF 2.2.12) */
/* ------------------------------------------------------------------------- */

static int cmp_entry(const void *a, const void *b)
{
    uint32_t x = get32(a, 0), y = get32(b, 0);
    return x < y ? -1 : x > y;
}

/*
 * The packet holding medium block lba is moved to a free spare packet: its
 * contents (from the cache, else read once) are written there, the sparing
 * table records it (entries kept sorted by original location, as UDF
 * requires) and is rewritten at the next commit. A failing spare packet is
 * marked defective and its packet moved again. Returns 0, -ENOSPC when no
 * spare packet is left, or -EINVAL when lba is in neither the partition nor
 * a spare packet in use.
 */
static int spare_packet(udf_vol_t *vol, udf_pmap_t *pm, uint64_t lba, uint32_t *pkt_out, uint64_t *was,
                        uint64_t *to)
{
    const udf_part_t *p = &vol->parts[pm->part];
    uint32_t P = pm->packet, bs = vol->bs, pkt = 0;
    uint64_t from = UINT64_MAX;
    long defective = -1;

    for (uint32_t i = 0; i < pm->nspare; i++) {
        uint32_t orig = get32(pm->stable, ST_MAP + 8 * i), m = get32(pm->stable, ST_MAP + 8 * i + 4);
        if (orig < ST_AVAILABLE && lba >= m && lba < (uint64_t)m + P) {
            pkt = orig;
            from = m;
            defective = i;
        }
    }
    if (from == UINT64_MAX) {
        if (lba < p->start || lba >= (uint64_t)p->start + p->length)
            return -EINVAL;
        pkt = (uint32_t)((lba - p->start) / P * P);
        from = (uint64_t)p->start + pkt;
    }
    *was = from;
    long slot = -1;
    for (uint32_t i = 0; i < pm->nspare && slot < 0; i++)
        if (get32(pm->stable, ST_MAP + 8 * i) == ST_FREE)
            slot = i;
    if (slot < 0)
        return -ENOSPC;

    uint8_t *data = malloc((size_t)P * bs);
    size_t tbytes = (size_t)pm->stable_blocks * bs;
    uint8_t *t = malloc(tbytes);
    if (!data || !t) {
        free(data);
        free(t);
        return -ENOMEM;
    }
    uint32_t lost = 0;
    for (uint32_t k = 0; k < P; k++)
        if (udf_bc_rescue_read(vol->bc, from + k, data + (size_t)k * bs) < 0) {
            memset(data + (size_t)k * bs, 0, bs);
            lost++;
        }
    memcpy(t, pm->stable, tbytes);
    uint32_t dest = get32(t, ST_MAP + 8 * slot + 4);
    put32(t, ST_MAP + 8 * slot, pkt);
    if (defective >= 0)
        put32(t, ST_MAP + 8 * defective, ST_AVAILABLE);         /* 0xFFFFFFF0: defective spare */
    qsort(t + ST_MAP, pm->nspare, 8, cmp_entry);
    /* readers may be mapping through the old table: keep it until unmount */
    if (pm->nstable_old < (int)(sizeof(pm->stable_old) / sizeof(pm->stable_old[0])))
        pm->stable_old[pm->nstable_old++] = pm->stable;
    pm->stable = t;                                             /* (else the old one leaks; 8 moves is plenty) */
    pm->stable_dirty = true;
    udf_vol_mark_changed(vol);

    udf_bc_discard(vol->bc, from, P);
    int err = udf_bc_write(vol->bc, dest, P, data, UDF_BC_DATA);
    free(data);
    if (lost)
        fprintf(stderr, "udf: %u block(s) of packet %u unreadable: zeros in the spare packet\n", lost, pkt);
    *pkt_out = pkt;
    *to = dest;
    return err;
}

/* Rewrite every copy of the sparing tables that changed (at a commit). */
int udf_vol_write_sparing(udf_vol_t *vol)
{
    int ret = 0;
    for (int i = 0; i < vol->npmaps; i++) {
        udf_pmap_t *pm = &vol->pmaps[i];
        if (pm->kind != PM_SPARABLE || !pm->stable_dirty)
            continue;
        uint8_t *t = pm->stable;
        put32(t, ST_SEQ, get32(t, ST_SEQ) + 1);
        uint16_t ver = get16(t, TAG_VERSION), crclen = get16(t, TAG_CRC_LEN);
        int bad = 0;
        for (int c = 0; c < pm->ntables; c++) {
            udf_tag_make(t, 0, ver, pm->table_loc[c], crclen);
            if (udf_bc_write(vol->bc, pm->table_loc[c], pm->stable_blocks, t, UDF_BC_META) < 0)
                bad++;
        }
        if (bad == pm->ntables) {
            ret = -EIO;
            fprintf(stderr, "udf: cannot record the sparing table (retrying at the next commit)\n");
        } else {
            pm->stable_dirty = false;
        }
    }
    return ret;
}

void udf_vol_handle_failures(udf_vol_t *vol)
{
    pthread_mutex_lock(&vol->fail_mu);
    size_t n = vol->nfails;
    struct udf_failed_run *f = vol->fails;
    vol->fails = NULL;
    vol->nfails = vol->capfails = 0;
    pthread_mutex_unlock(&vol->fail_mu);
    if (!n)
        return;
    uint64_t unit = udf_dev_skip_unit(&vol->dev);
    udf_pmap_t *spm = &vol->pmaps[vol->phys_pref];
    if (vol->rw && spm->kind == PM_SPARABLE && spm->stable && spm->packet) {
        /* the medium's own mechanism first: spare packets */
        size_t keep = 0;
        for (size_t i = 0; i < n; i++) {
            bool all = true;
            for (uint64_t b = f[i].lba; b < f[i].lba + f[i].count;) {
                uint32_t pkt;
                uint64_t was = b, to;
                int err = spare_packet(vol, spm, b, &pkt, &was, &to);
                if (err == -EINVAL) {           /* volume structures: kept, retried */
                    fprintf(stderr, "udf: block %llu failed to write (outside the partition): retrying\n",
                            (unsigned long long)b);
                    b++;
                    continue;
                }
                if (err) {
                    all = false;
                    if (err == -ENOSPC)
                        fprintf(stderr, "udf: no spare packet left; falling back to damaged zones\n");
                    break;
                }
                fprintf(stderr, "udf: block %llu failed to write: packet %u moved to spare packet at %llu\n",
                        (unsigned long long)b, pkt, (unsigned long long)to);
                b = was + spm->packet;          /* past the packet just moved */
            }
            if (!all)
                f[keep++] = f[i];
        }
        n = keep;
    }
    for (size_t i = 0; i < n; i++) {
        if (f[i].err != -EIO) {
            /* refused by the drive, or the drive not ready (no disc, tray
             * open, busy): not damage, nothing set aside; the commit retries */
            fprintf(stderr, "udf: blocks %llu-%llu: %s (not a medium error): retrying\n",
                    (unsigned long long)f[i].lba, (unsigned long long)(f[i].lba + f[i].count - 1),
                    f[i].err == -EINVAL ? "the drive refused the write" : "the drive was not ready");
            continue;
        }
        if (vol->dev.seq_grow || vol->dev.write_once || vol->append) {
            /* written in order: the drive takes the next writable block only,
             * so a damaged area there cannot be stepped over */
            uint64_t at = f[i].lba < atomic_load(&vol->dev.seq_end) ? f[i].lba : atomic_load(&vol->dev.seq_end);
            if (!vol->seq_blocked || at < vol->seq_blocked) {
                vol->seq_blocked = at ? at : 1;
                fprintf(stderr, "udf: the disc is damaged at block %llu and is written in order: nothing past it"
                        " can be recorded. What is not on the disc yet stays in memory only; copy it elsewhere"
                        " before unmounting. New writes fail with \"no space\".\n", (unsigned long long)at);
            }
            continue;
        }
        for (uint64_t u = udf_dev_unit_start(&vol->dev, f[i].lba); u < f[i].lba + f[i].count; u += unit) {
            if (udf_dev_in_zone(&vol->dev, u, (uint32_t)unit))
                continue;               /* done already */
            /* a failure near the run (either side) belongs to it: the run
             * grows toward it, the gap included; elsewhere a new run starts */
            uint64_t near = UDF_ZCHAIN_NEAR * unit;
            int dir = 0;
            bool fresh = false;
            if (vol->zchain_end && u >= vol->zchain_end && u < vol->zchain_end + near)
                dir = 1;
            else if (vol->zchain_end && u + unit <= vol->zchain_start && u + unit + near > vol->zchain_start)
                dir = -1;
            if (dir) {
                if (++vol->zchain_count > 3 && vol->zchain_level < 3) {
                    vol->zchain_level++;
                    vol->zchain_count = 1;
                }
            } else {
                vol->zchain_level = 0;
                vol->zchain_count = 1;
                vol->zchain_start = vol->zchain_end = u;
                dir = 1;
                fresh = true;
            }
            uint64_t span = unit << vol->zchain_level, set = 0;
            /* forward: [end, max(u + unit, end + span)); backward: [min(u, start - span), start),
             * walked from the run outward; a unit that must stay ends it */
            uint64_t a, b;
            if (dir > 0) {
                a = vol->zchain_end;
                b = u + unit > a + span ? u + unit : a + span;
                if (b > vol->dev.total_blocks)
                    b = vol->dev.total_blocks;
            } else {
                b = vol->zchain_start;
                a = b - span < u ? b - span : u;
                if (b < span)
                    a = 0;
            }
            const char *why = NULL;
            uint64_t lo = dir > 0 ? a : b, hi = lo;     /* what was set aside: [lo, hi) */
            for (uint64_t k = 0; k < (b - a) / unit && !why; k++) {
                uint64_t s = dir > 0 ? a + k * unit : b - (k + 1) * unit;
                int err;
                if (!udf_dev_in_zone(&vol->dev, s, (uint32_t)unit)) {
                    if (!vol->rw)
                        why = "read-only";
                    else if (!vol->fs_relocate)
                        why = "no file system layer to move its contents";
                    else if ((why = udf_vol_unit_fixed(vol, s, unit)) == NULL &&
                             (err = vol->fs_relocate(vol, vol->fs_snapshot_arg, s, (uint32_t)unit)) < 0)
                        why = err == -ENOTSUP ? "it holds structures that cannot be moved yet" : strerror(-err);
                    if (why) {
                        /* a unit that must stay: the failed one is kept (retried);
                         * in the gap before it, skipped; past it, the run ends there */
                        if (s == u)
                            break;
                        bool past = dir > 0 ? s > u : s < u;
                        why = NULL;
                        if (past)
                            break;
                        continue;
                    }
                }
                set += unit;
                if (dir > 0)
                    hi = s + unit;
                else
                    lo = s;
            }
            if (dir > 0) {
                if (hi > vol->zchain_end)
                    vol->zchain_end = hi;
            } else if (lo < vol->zchain_start)
                vol->zchain_start = lo;
            if (fresh && set && !why && u >= unit && vol->rw && vol->fs_relocate &&
                !udf_dev_in_zone(&vol->dev, u - unit, (uint32_t)unit) && !udf_vol_unit_fixed(vol, u - unit, unit) &&
                vol->fs_relocate(vol, vol->fs_snapshot_arg, u - unit, (uint32_t)unit) >= 0) {
                /* a new run takes the unit before the failure too: damage seldom
                 * starts exactly where the first failed write landed */
                lo = vol->zchain_start = u - unit;
                set += unit;
            }
            if (!set && !why)
                why = "a unit next to it must stay";
            if (why)
                fprintf(stderr, "udf: blocks %llu-%llu failed to write; the area is kept (%s): retrying\n",
                        (unsigned long long)u, (unsigned long long)(u + unit - 1), why);
            else
                fprintf(stderr, "udf: blocks %llu-%llu failed to write: area %llu-%llu set aside (%llu KB%s), contents"
                        " moved; damaged run now %llu-%llu (%llu KB)\n",
                        (unsigned long long)f[i].lba, (unsigned long long)(f[i].lba + f[i].count - 1),
                        (unsigned long long)lo, (unsigned long long)(hi - 1),
                        (unsigned long long)(set * vol->bs >> 10),
                        vol->zchain_level ? ", grown: a long damaged run" : "",
                        (unsigned long long)vol->zchain_start, (unsigned long long)(vol->zchain_end - 1),
                        (unsigned long long)((vol->zchain_end - vol->zchain_start) * vol->bs >> 10));
        }
    }
    free(f);
}
