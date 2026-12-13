/*
 * test_kwrite.c - The kernel module's portable core (kernel/core) writing a
 * volume, in userspace: images made by our formatter are mounted with the
 * core, changed through its write path (files with holes, directories that
 * outgrow their entry, deletions), closed, then checked by the userspace
 * driver (every file read back) and by udfinfo (free space, integrity).
 *
 * Part of the UDF FUSE driver tests. License: GPL-3.0.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "udf26_core.h"
#include "udf_mkfs.h"
#include "udf_fs.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("    FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)
static const char *g_work;

/* ---- block I/O on an image file ---- */

typedef struct { int fd; unsigned bs; unsigned writes; } img_t;

static int io_read(void *ctx, u64 blk, u8 *buf)
{
    img_t *im = ctx;
    return pread(im->fd, buf, im->bs, (off_t)(blk * im->bs)) == (ssize_t)im->bs ? 0 : -U26_EIO;
}
static int io_write(void *ctx, u64 blk, const u8 *buf)
{
    img_t *im = ctx;
    im->writes++;
    return pwrite(im->fd, buf, im->bs, (off_t)(blk * im->bs)) == (ssize_t)im->bs ? 0 : -U26_EIO;
}
static void *io_alloc(void *ctx, u32 n) { (void)ctx; return calloc(1, n); }
static void io_free(void *ctx, void *p) { (void)ctx; free(p); }

/* ---- a mount, as the module's glue does it ---- */

typedef struct {
    img_t im;
    struct u26_io io;
    struct u26_vol vol;
    struct u26_rw rw;
    u32 root_lbn;
    u16 root_pref;
    int meta;                   /* index of the metadata map, or -1 */
    int phys;
} kmnt_t;

static int kmount(kmnt_t *m, const char *img, unsigned bs)
{
    memset(m, 0, sizeof(*m));
    m->im.fd = open(img, O_RDWR);
    m->im.bs = bs;
    m->io = (struct u26_io){ &m->im, io_read, io_write, io_alloc, io_free };
    if (m->im.fd < 0)
        return -errno;
    u8 b[4096];
    u32 ml, mn, rl, rn;
    m->vol.bs = bs;
    for (m->vol.bits = 0; (1u << m->vol.bits) < bs; m->vol.bits++)
        ;
    if (io_read(&m->im, U26_ANCHOR, b) || !u26_tag_ok(b, bs, U26_AVDP, U26_ANCHOR))
        return -EIO;
    u26_avdp(b, &ml, &mn, &rl, &rn);
    static struct u26_vds v;
    memset(&v, 0, sizeof(v));
    for (u32 i = 0; i < mn / bs; i++) {
        if (io_read(&m->im, ml + i, b))
            return -EIO;
        int r = u26_vds_add(&v, b, bs, ml + i);
        if (r < 0)
            return r;
        if (r)
            break;
    }
    int err = u26_parse_lvd(&m->vol, &v, bs);
    if (err)
        return err;
    m->meta = -1;
    for (int p = 0; p < m->vol.npmaps; p++) {
        struct u26_pmap *pm = &m->vol.pmaps[p];
        if (pm->kind == U26_PM_PHYS)
            m->phys = p;
        if (pm->kind != U26_PM_META)
            continue;
        m->meta = p;
        if (io_read(&m->im, m->vol.pmaps[pm->phys].start + pm->meta_file, b))
            return -EIO;
        pm->meta = calloc(64, sizeof(*pm->meta));
        pm->meta_cap = 64;
        if ((err = u26_meta_extents(b, bs, pm->meta_file, pm->meta, 64, &pm->nmeta)))
            return err;
        for (u32 k = 0; k < pm->nmeta; k++)
            pm->meta[k].pref = (u16)pm->phys;
    }
    u64 fsd;
    if ((err = u26_map(&m->vol, m->vol.fsd_pref, m->vol.fsd_lbn, &fsd)) || io_read(&m->im, fsd, b) ||
        (err = u26_fsd_root(b, bs, m->vol.fsd_lbn, &m->root_lbn, &m->root_pref)))
        return err ? err : -EIO;
    if ((err = u26_rw_setup(&m->rw, &m->vol, &m->io)))
        return err;
    return u26_rw_sync(&m->rw, &m->vol, &m->io, 0, 1798761599, 0);   /* open */
}

static int kumount(kmnt_t *m, int closing)
{
    int err = closing ? u26_rw_sync(&m->rw, &m->vol, &m->io, 1, 1798761600, 0) : 0;
    u26_rw_release(&m->rw, &m->io);
    for (int p = 0; p < m->vol.npmaps; p++)
        free(m->vol.pmaps[p].meta);
    if (m->im.fd >= 0)
        close(m->im.fd);
    return err;
}

/* ---- nodes ---- */

typedef struct {
    struct u26_node n;
    struct u26_ext ext[1000];
    u8 idata[4096];
    int live;
} knode_t;

static void knode_done(knode_t *k)
{
    if (k->live)
        free(k->n.aed);
    k->live = 0;
}

static void knode_init(knode_t *k)
{
    knode_done(k);
    memset(k, 0, sizeof(*k));
    k->n.f.ext = k->ext;
    k->n.f.cap = 1000;
    k->n.idata = k->idata;
    k->live = 1;
}

static int kload(kmnt_t *m, u16 pref, u32 lbn, knode_t *k)
{
    u8 b[4096];
    knode_init(k);
    k->n.sp = &m->rw.sp;
    int err = u26_node_load(&m->vol, &m->io, pref, lbn, &k->n, b);
    if (!err)
        k->n.f.dpref = k->n.ftype == U26_FT_DIR ? pref : (u16)m->phys;
    return err;
}

/* a directory's contents with room for one more entry */
typedef struct { u8 *d; u32 cap; } kdir_t;

static int kdir(kmnt_t *m, knode_t *dir, kdir_t *kd)
{
    kd->cap = (u32)((dir->n.f.size + 300 + m->vol.bs - 1) / m->vol.bs * m->vol.bs);
    kd->d = calloc(1, kd->cap);
    return u26_dir_load(&m->vol, &m->io, &dir->n, kd->d, kd->cap);
}

static int kcreate(kmnt_t *m, knode_t *dir, const char *name, u8 ftype, knode_t *out)
{
    u8 b[4096], cs[512];
    u32 lbn, got;
    int err;
    u16 fe_pref = m->meta >= 0 ? (u16)m->meta : (u16)m->phys;
    if ((err = u26_space_alloc(&m->rw.sp, fe_pref, dir->n.lbn, 1, &lbn, &got)))
        return err;
    knode_init(out);
    struct u26_node *n = &out->n;
    n->sp = &m->rw.sp;
    n->lbn = lbn;
    n->pref = fe_pref;
    n->efe = dir->n.efe;
    n->tagver = dir->n.tagver;
    n->ftype = ftype;
    n->uid = 1000;
    n->gid = 1000;
    n->perms = ftype == U26_FT_DIR ? 0x1CA5 : 0x1884;     /* 755, 644 */
    n->links = 1;
    n->unique = u26_rw_unique(&m->rw);
    n->mtime = n->atime = n->ctime = 1798761599;
    n->parent_lbn = dir->n.lbn;
    n->parent_pref = dir->n.pref;
    n->f.dpref = ftype == U26_FT_DIR ? fe_pref : (u16)m->phys;
    n->f.goal = lbn;
    if (ftype == U26_FT_DIR) {
        /* its parent entry, embedded */
        n->inicb = 1;                           /* on disk: FIDs naming it ("." is not one) */
        u32 l = u26_put_fid(n->idata, n->tagver, lbn, U26_FIDC_DIRECTORY | U26_FIDC_PARENT, NULL, 0, dir->n.lbn,
                            dir->n.pref, (u32)dir->n.unique, m->vol.bs);
        n->f.size = l;
    }
    if ((err = u26_node_store(&m->vol, &m->io, n, b, 1)))
        return err;
    int cl = u26_utf8_to_cs0(name, (int)strlen(name), cs, sizeof(cs));
    if (cl < 0)
        return cl;
    kdir_t kd;
    if ((err = kdir(m, dir, &kd)) == 0)
        err = u26_dir_insert(&m->vol, &m->io, &m->rw.sp, &dir->n, kd.d, kd.cap, cs, (u8)cl,
                             ftype == U26_FT_DIR ? U26_FIDC_DIRECTORY : 0, lbn, fe_pref, (u32)n->unique, b);
    /* the serial number every tag of the volume has, or Windows' chkdsk drops the file */
    u64 eb;
    if (!err && (u26_map(&m->vol, fe_pref, lbn, &eb) || m->io.read(m->io.ctx, eb, b) || (b[6] | b[7] << 8) != 1 ||
                 (kd.d[6] | kd.d[7] << 8) != 1)) {
        CHECK(0, "%s: tag serial number %u", name, b[6] | b[7] << 8);
        err = -U26_EIO;
    }
    free(kd.d);
    if (!err && ftype == U26_FT_DIR) {
        dir->n.links++;
        err = u26_node_store(&m->vol, &m->io, &dir->n, b, 0);
    }
    if (!err) {
        if (ftype == U26_FT_DIR)
            m->rw.lv.ndirs++;
        else
            m->rw.lv.nfiles++;
    }
    return err;
}

/* write data at a byte offset (whole blocks, through the core's allocation) */
static int kwrite(kmnt_t *m, knode_t *k, u64 off, const u8 *data, u64 len)
{
    unsigned bs = m->vol.bs;
    u8 b[4096];
    for (u64 pos = off; pos < off + len;) {
        u32 fb = (u32)(pos / bs), lbn, got;
        int err = u26_file_alloc(&k->n.f, &m->rw.sp, bs, fb, (u32)((off + len - pos + bs - 1) / bs), &lbn, &got);
        if (err)
            return err;
        for (u32 i = 0; i < got && pos < off + len; i++) {
            u64 blk;
            u32 in = (u32)(pos % bs), n = bs - in;
            if (n > off + len - pos)
                n = (u32)(off + len - pos);
            if (u26_map(&m->vol, k->n.f.dpref, lbn + i, &blk))
                return -EIO;
            if (in || n < bs) {
                if (io_read(&m->im, blk, b))
                    return -EIO;
            }
            memcpy(b + in, data + (pos - off), n);
            if (io_write(&m->im, blk, b))
                return -EIO;
            pos += n;
        }
    }
    if (off + len > k->n.f.size)
        k->n.f.size = off + len;
    return u26_node_store(&m->vol, &m->io, &k->n, b, 0);
}

/* find name in dir: its offset in kd */
static int kfind(knode_t *dir, kdir_t *kd, const char *name, u32 *off, struct u26_fid *out)
{
    u32 o = 0, l;
    struct u26_fid f;
    char nm[1024];
    while ((l = u26_fid(kd->d, o, (u32)dir->n.f.size, &f)) != 0) {
        if (!(f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))) {
            int nl = u26_cs0_to_utf8(f.name, f.name_len, nm, sizeof(nm));
            if (nl == (int)strlen(name) && !memcmp(nm, name, (size_t)nl)) {
                *off = o;
                *out = f;
                return 1;
            }
        }
        o += l;
    }
    return 0;
}

static int kunlink(kmnt_t *m, knode_t *dir, const char *name)
{
    u8 b[4096];
    kdir_t kd;
    u32 off;
    struct u26_fid f;
    int err = kdir(m, dir, &kd);
    if (err || !kfind(dir, &kd, name, &off, &f)) {
        free(kd.d);
        return err ? err : -ENOENT;
    }
    err = u26_dir_remove(&m->vol, &m->io, &dir->n, kd.d, kd.cap, off, b);
    free(kd.d);
    if (err)
        return err;
    static knode_t k;
    if ((err = kload(m, f.pref, f.lbn, &k)))
        return err;
    u26_node_free_space(&k.n, m->vol.bs);
    knode_done(&k);
    m->rw.lv.nfiles--;
    return 0;
}

/* ---- checks through the userspace driver ---- */

static int udfinfo(const char *path, long long *freeblocks, char *integrity, size_t n)
{
    char cmd[600], line[256];
    snprintf(cmd, sizeof(cmd), "udfinfo '%s' 2>/dev/null", path);
    FILE *f = popen(cmd, "r");
    if (!f)
        return -1;
    *freeblocks = -1;
    integrity[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "freeblocks=", 11))
            *freeblocks = atoll(line + 11);
        else if (!strncmp(line, "integrity=", 10))
        {
            size_t l = strnlen(line + 10, n - 1);       /* truncate quietly */
            memcpy(integrity, line + 10, l);
            integrity[l] = 0;
        }
    }
    return pclose(f) == 0 ? 0 : -1;
}

static void pattern(u8 *p, size_t n, unsigned seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        p[i] = (u8)x;
    }
}

static int fs_check_file(udf_fs_t *fs, uint64_t dir, const char *name, const u8 *want, size_t len)
{
    struct stat st;
    int err = udf_fs_lookup(fs, dir, name, &st);
    if (err)
        return err;
    if ((size_t)st.st_size != len)
        return -EFBIG;
    u8 *got = malloc(len + 1);
    ssize_t r = udf_fs_read(fs, st.st_ino, got, len + 1, 0);
    int ok = r == (ssize_t)len && !memcmp(got, want, len);
    free(got);
    udf_fs_forget(fs, st.st_ino, 1);
    return ok ? 0 : -EIO;
}

static void volume_case(uint16_t rev)
{
    char img[512];
    snprintf(img, sizeof(img), "%s/kwrite-%04x.img", g_work, rev);
    unlink(img);
    udf_mkfs_opts_t mo = { .udf_rev = rev, .block_size = 2048, .blocks = 65536, .create = true,
                           .meta_blocks = rev == 0x0250 ? 32 : 0,       /* 2.50: grows from 32, 2.60: automatic */
                           .uid = UINT32_MAX, .gid = UINT32_MAX };
    CHECK(udf_mkfs(img, &mo, NULL) == 0, "mkfs %04x", rev);
    long long free0;
    char integ[32];
    udfinfo(img, &free0, integ, sizeof(integ));

    kmnt_t m;
    int err = kmount(&m, img, 2048);
    CHECK(err == 0, "%04x: core mount %d", rev, err);
    if (err)
        return;
    static knode_t root, sub, f, fa, fbk;
    CHECK(kload(&m, m.root_pref, m.root_lbn, &root) == 0 && root.n.ftype == U26_FT_DIR, "root");

    /* files of several sizes in the root, one with a hole */
    static u8 data[300000];
    const size_t sizes[] = { 1, 2048, 2049, 100000, 299999 };
    char name[64];
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "file%d.bin", i);
        pattern(data, sizes[i], (unsigned)i);
        CHECK((err = kcreate(&m, &root, name, U26_FT_FILE, &f)) == 0, "%04x create %s: %d", rev, name, err);
        CHECK((err = kwrite(&m, &f, 0, data, sizes[i])) == 0, "%04x write %s: %d", rev, name, err);
    }
    static u8 holed[200000];
    memset(holed, 0, sizeof(holed));
    pattern(holed, 5000, 77);
    pattern(holed + 150000, 50000, 78);
    CHECK(kcreate(&m, &root, "holed.bin", U26_FT_FILE, &f) == 0, "create holed");
    CHECK(kwrite(&m, &f, 0, holed, 5000) == 0 && kwrite(&m, &f, 150000, holed + 150000, 50000) == 0, "write holed");
    CHECK(u26_file_recorded(&f.n.f) < 200000 / 2048, "holed: %llu blocks recorded",
          (unsigned long long)u26_file_recorded(&f.n.f));

    /* two files written alternately a block at a time: 400 extents each, more
     * than fit in an entry, so the list goes on in allocation extent descriptors */
    static u8 fra[400 * 2048], frb[400 * 2048];
    pattern(fra, sizeof(fra), 31);
    pattern(frb, sizeof(frb), 32);
    CHECK(kcreate(&m, &root, "frag-a.bin", U26_FT_FILE, &fa) == 0 && kcreate(&m, &root, "frag-b.bin", U26_FT_FILE, &fbk) == 0,
          "%04x: create frag files", rev);
    for (int i = 0; i < 400 && !err; i++) {
        if ((err = kwrite(&m, &fa, (u64)i * 2048, fra + (size_t)i * 2048, 2048)) ||
            (err = kwrite(&m, &fbk, (u64)i * 2048, frb + (size_t)i * 2048, 2048)))
            CHECK(0, "%04x: fragmented write %d: %d", rev, i, err);
    }
    CHECK(fa.n.f.n >= 300 && fa.n.naed >= (rev >= 0x0250 ? 2u : 1u), "%04x: frag-a: %u extents, %u descriptor blocks", rev, fa.n.f.n, fa.n.naed);
    {
        /* read back through the core: the chain is followed */
        static knode_t back;
        CHECK(kload(&m, fa.n.pref, fa.n.lbn, &back) == 0 && !back.n.readonly && back.n.f.n == fa.n.f.n &&
              back.n.naed == fa.n.naed, "%04x: frag-a reloaded: %u extents, %u AEDs", rev, back.n.f.n, back.n.naed);
        knode_done(&back);
    }
    /* frag-b shrinks to 50 blocks: its descriptor blocks go back */
    {
        u8 tb[4096];
        u32 pf = m.rw.bm[m.phys].bm.nfree;
        u26_file_truncate(&fbk.n.f, &m.rw.sp, 2048, 50 * 2048);
        CHECK(u26_node_store(&m.vol, &m.io, &fbk.n, tb, 0) == 0 && fbk.n.naed == 0, "%04x: frag-b truncated: %u AEDs left",
              rev, fbk.n.naed);
        CHECK(m.rw.bm[m.phys].bm.nfree > pf, "%04x: truncation freed nothing", rev);
    }

    /* a full volume: with u26_node_reserve before each allocation, what fails is
     * the write, never storing the entry; emptied, all the space comes back */
    {
        static knode_t w[2];
        struct u26_bitmap *bm = &m.rw.bm[m.phys].bm;
        static u32 held[2][4096];
        u8 tb[4096];
        u32 nh, lbn, got, free0, stored;
        CHECK(kcreate(&m, &root, "full-a.bin", U26_FT_FILE, &w[0]) == 0 &&
              kcreate(&m, &root, "full-b.bin", U26_FT_FILE, &w[1]) == 0, "%04x: create full files", rev);
        free0 = bm->nfree;
        /* the volume fills up at every point around the one where an entry needs another block for its extents */
        for (u32 room = 420; room < 520; room++) {
            nh = stored = 0;
            while (bm->nfree > room && nh < 4096 && !u26_space_alloc(&m.rw.sp, m.phys, 0, bm->nfree - room, &lbn, &got)) {
                held[0][nh] = lbn;
                held[1][nh++] = got;
            }
            CHECK(bm->nfree == room, "%04x: volume not filled: %u free", rev, bm->nfree);
            for (u32 i = 0; i < 600; i++) {
                knode_t *k = &w[i & 1];
                if ((err = u26_node_reserve(&m.vol, &m.io, &k->n, 4)) == 0 &&
                    (err = u26_file_alloc(&k->n.f, &m.rw.sp, 2048, i / 2, 1, &lbn, &got)) == 0)
                    k->n.f.size = (u64)(i / 2 + 1) * 2048;
                int e2 = u26_node_store(&m.vol, &m.io, &k->n, tb, 0);
                if (e2) {
                    CHECK(0, "%04x: full volume (%u), block %u: entry not stored: %d", rev, room, i, e2);
                    break;
                }
                if (err)
                    break;
                stored++;
            }
            CHECK(err == -U26_ENOSPC && stored + 4 >= room, "%04x: full volume (%u): error %d after %u blocks", rev, room,
                  err, stored);
            for (int i = 0; i < 2; i++) {
                u26_file_truncate(&w[i].n.f, &m.rw.sp, 2048, 0);
                w[i].n.f.size = 0;
                CHECK(u26_node_store(&m.vol, &m.io, &w[i].n, tb, 0) == 0 && w[i].n.naed == 0, "%04x: full file emptied", rev);
            }
            while (nh--)
                u26_space_free(&m.rw.sp, m.phys, held[0][nh], held[1][nh]);
            CHECK(bm->nfree == free0, "%04x: full volume emptied: %u free, not %u", rev, bm->nfree, free0);
        }
        err = 0;
    }

    /* a directory with 120 entries: its contents leave the entry for blocks */
    CHECK((err = kcreate(&m, &root, "Año ñandú", U26_FT_DIR, &sub)) == 0, "%04x mkdir: %d", rev, err);
    for (int i = 0; i < 120; i++) {
        snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
        pattern(data, 100 + (size_t)i, 1000u + (unsigned)i);
        if ((err = kcreate(&m, &sub, name, U26_FT_FILE, &f)) || (err = kwrite(&m, &f, 0, data, 100 + (size_t)i))) {
            CHECK(0, "%04x: entry %d: %d", rev, i, err);
            break;
        }
    }
    CHECK(!sub.n.inicb && sub.n.f.size > 2048 * 3, "%04x: directory still embedded (%llu bytes)", rev,
          (unsigned long long)sub.n.f.size);
    /* delete every third entry, then reuse slots */
    for (int i = 0; i < 120; i += 3) {
        snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
        CHECK((err = kunlink(&m, &sub, name)) == 0, "%04x unlink %s: %d", rev, name, err);
    }
    u64 before = sub.n.f.size;
    snprintf(name, sizeof(name), "entry number %03d with a longer name.TXT", 0);
    CHECK(kcreate(&m, &sub, name, U26_FT_FILE, &f) == 0 && sub.n.f.size == before, "%04x: deleted slot not reused", rev);
    CHECK(kunlink(&m, &root, "file1.bin") == 0, "unlink file1");

    if (m.meta >= 0) {
        struct u26_rw_bm *mb = &m.rw.bm[m.meta];
        printf("  %04x: metadata partition %u blocks (%s bitmap), %u extents\n", rev, mb->bm.nbits,
               mb->embedded ? "embedded" : "own-block", m.vol.pmaps[m.meta].nmeta);
        CHECK(mb->bm.nbits > (rev == 0x0250 ? 32u : 64u), "%04x: metadata partition did not grow", rev);
        if (rev == 0x0250) {
            /* past what fits in its entry: the bitmap moves to blocks of its own */
            while (mb->embedded && (err = u26_meta_grow(&m.rw, 4096)) == 0)
                ;
            CHECK(!mb->embedded, "0250: bitmap still embedded at %u blocks (%d)", mb->bm.nbits, err);
            /* Windows leaves anything past the bitmap's end */
            memset(mb->bm.sbd + mb->bm.bytes, 0xFF, mb->bufcap - mb->bm.bytes);
            CHECK(u26_meta_grow(&m.rw, 100) == 0, "0250: growing once more");
            u32 nf = 0;
            for (u32 i = 0; i < mb->bm.nbits; i++)
                nf += mb->bm.sbd[24 + i / 8] >> (i % 8) & 1;
            CHECK(nf == mb->bm.nfree, "0250: %u free blocks, %u counted", nf, mb->bm.nfree);
            for (int i = 0; i < 20; i++) {
                snprintf(name, sizeof(name), "after growth %d", i);
                pattern(data, 5000, 5000u + (unsigned)i);
                if ((err = kcreate(&m, &sub, name, U26_FT_FILE, &f)) || (err = kwrite(&m, &f, 0, data, 5000)))
                    CHECK(0, "0250: after growth %d: %d", i, err);
            }
            printf("  0250: metadata partition grown to %u blocks, bitmap in its own blocks\n", mb->bm.nbits);
        }
    }
    u32 pfree = m.rw.bm[m.phys].bm.nfree;
    CHECK((err = kumount(&m, 1)) == 0, "%04x: close %d", rev, err);

    /* udfinfo: closed, free space as the bitmap says */
    long long fb;
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0, "%04x: udfinfo rejects the volume", rev);
    CHECK(!strcmp(integ, "closed"), "%04x: integrity '%s'", rev, integ);
    CHECK(fb == pfree, "%04x: udfinfo freeblocks %lld, bitmap %u (fresh %lld)", rev, fb, pfree, free0);

    /* the userspace driver reads everything back */
    udf_fs_options_t fo = { .read_only = true, .uid = 0, .gid = 0 };
    udf_fs_t *fs;
    err = udf_fs_mount(img, &fo, &fs);
    CHECK(err == 0, "%04x: userspace mount %d", rev, err);
    if (err)
        return;
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "file%d.bin", i);
        pattern(data, sizes[i], (unsigned)i);
        struct stat st;
        if (i == 1)
            CHECK(udf_fs_lookup(fs, 1, name, &st) == -ENOENT, "file1 still there");
        else
            CHECK((err = fs_check_file(fs, 1, name, data, sizes[i])) == 0, "%04x: %s reads back %d", rev, name, err);
    }
    CHECK((err = fs_check_file(fs, 1, "holed.bin", holed, sizeof(holed))) == 0, "%04x: holed reads back %d", rev, err);
    CHECK((err = fs_check_file(fs, 1, "frag-a.bin", fra, sizeof(fra))) == 0, "%04x: frag-a reads back %d", rev, err);
    CHECK((err = fs_check_file(fs, 1, "frag-b.bin", frb, 50 * 2048)) == 0, "%04x: frag-b reads back %d", rev, err);
    struct stat sd;
    CHECK((err = udf_fs_lookup(fs, 1, "Año ñandú", &sd)) == 0 && S_ISDIR(sd.st_mode) && (sd.st_mode & 07777) == 0755 && sd.st_nlink == 2,
          "%04x: subdirectory %d: mode %o, %u links", rev, err, (unsigned)sd.st_mode, (unsigned)sd.st_nlink);
    if (!err) {
        int seen = 0;
        for (int i = 0; i < 120; i++) {
            snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
            pattern(data, 100 + (size_t)i, 1000u + (unsigned)i);
            int r = fs_check_file(fs, sd.st_ino, name, data, 100 + (size_t)i);
            if (i % 3 == 0)
                CHECK(r == -ENOENT, "%04x: deleted %s still there (%d)", rev, name, r);
            else if (r) {
                CHECK(0, "%04x: %s reads back %d", rev, name, r);
                break;
            } else
                seen++;
        }
        CHECK(seen == 80, "%04x: %d entries read back", rev, seen);
        struct stat s0;
        snprintf(name, sizeof(name), "entry number %03d with a longer name.TXT", 0);
        CHECK(udf_fs_lookup(fs, sd.st_ino, name, &s0) == 0 && s0.st_size == 0, "%04x: reused slot entry", rev);
        for (int i = 0; rev == 0x0250 && i < 20; i++) {
            snprintf(name, sizeof(name), "after growth %d", i);
            pattern(data, 5000, 5000u + (unsigned)i);
            CHECK((err = fs_check_file(fs, sd.st_ino, name, data, 5000)) == 0, "0250: %s reads back %d", name, err);
        }
    }
    CHECK(udf_fs_unmount(fs) == 0, "userspace unmount");
    knode_done(&root); knode_done(&sub); knode_done(&f); knode_done(&fa); knode_done(&fbk);
    printf("  %04x: written and read back\n", rev);
}

int main(int argc, char **argv)
{
    g_work = argc > 1 ? argv[1] : ".";
    volume_case(0x0201);
    volume_case(0x0250);
    volume_case(0x0260);
    printf("test_kwrite: %s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
