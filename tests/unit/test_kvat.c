/*
 * test_kvat.c - The kernel module's portable core (kernel/core) writing a
 * write-once volume (virtual partition and VAT), in userspace: an image made
 * by our formatter (--write-once) is mounted with the core several times,
 * each time changed (files, a directory that outgrows its entry, deletions)
 * and committed. No block written before a commit is ever written again (a
 * DVD-R, BD-R or CD-R cannot do it). Then the userspace driver reads it all
 * back, and its checker finds nothing wrong.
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
static const char *g_work = ".";
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("    FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- block I/O on an image file; a write below floor is what a disc refuses ---- */

typedef struct { int fd; unsigned bs; u64 floor; unsigned writes, rewrites; } img_t;

static int io_read(void *ctx, u64 blk, u8 *buf)
{
    img_t *im = ctx;
    ssize_t r = pread(im->fd, buf, im->bs, (off_t)(blk * im->bs));
    if (r >= 0 && r < (ssize_t)im->bs)
        memset(buf + r, 0, im->bs - (size_t)r);     /* past the end: never written */
    return r >= 0 ? 0 : -U26_EIO;
}
static int io_write(void *ctx, u64 blk, const u8 *buf)
{
    img_t *im = ctx;
    im->writes++;
    if (blk < im->floor) {
        im->rewrites++;
        printf("    block %llu written again (recorded up to %llu)\n", (unsigned long long)blk,
               (unsigned long long)im->floor);
    }
    return pwrite(im->fd, buf, im->bs, (off_t)(blk * im->bs)) == (ssize_t)im->bs ? 0 : -U26_EIO;
}
static void *io_alloc(void *ctx, u32 n) { (void)ctx; return calloc(1, n); }
static void io_free(void *ctx, void *p) { (void)ctx; free(p); }

/* ---- a mount, as a glue does it ---- */

typedef struct {
    img_t im;
    struct u26_io io;
    struct u26_vol vol;
    struct u26_rw rw;
    u32 root_lbn;
    u16 root_pref;
    int virt, phys;
} kmnt_t;

static int kmount(kmnt_t *m, const char *img, unsigned bs, u32 unit)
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
    m->virt = m->phys = -1;
    for (int p = 0; p < m->vol.npmaps; p++) {
        if (m->vol.pmaps[p].kind == U26_PM_VIRT)
            m->virt = p;
        else if (m->vol.pmaps[p].kind == U26_PM_PHYS)
            m->phys = p;
    }
    if (m->virt < 0)
        return -EINVAL;
    /* the VAT: the image's last block (what a drive tells as last recorded) */
    struct stat st;
    fstat(m->im.fd, &st);
    u64 last = (u64)st.st_size / bs - 1;
    if (io_read(&m->im, last, b) || !u26_is_vat_fe(b, bs, (u32)(last - m->vol.pmaps[m->phys].start)))
        return -EIO;
    m->im.floor = last + 1;
    if ((err = u26_rw_setup_app(&m->rw, &m->vol, &m->io, last, 0, unit, unit > 1 ? 7 : 0, 0)))
        return err;
    u64 fsd;
    if ((err = u26_map(&m->vol, m->vol.fsd_pref, m->vol.fsd_lbn, &fsd)) || io_read(&m->im, fsd, b) ||
        (err = u26_fsd_root(b, bs, m->vol.fsd_lbn, &m->root_lbn, &m->root_pref)))
        return err ? err : -EIO;
    return 0;
}

static int kcommit(kmnt_t *m)
{
    int err = u26_rw_sync(&m->rw, &m->vol, &m->io, 1, 1798761600, 0);
    if (!err)       /* recorded: never again */
        m->im.floor = (u64)m->vol.pmaps[m->phys].start + m->rw.app->rec_end;
    return err;
}

static void kumount(kmnt_t *m)
{
    u26_rw_release(&m->rw, &m->io);
    if (m->im.fd >= 0)
        close(m->im.fd);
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
    return u26_node_load(&m->vol, &m->io, pref, lbn, &k->n, b);
}

typedef struct { u8 *d; u32 cap; } kdir_t;

static int kdir(kmnt_t *m, knode_t *dir, kdir_t *kd)
{
    kd->cap = (u32)((dir->n.f.size + 8 * 4096 + 4095) / 4096 * 4096);
    kd->d = calloc(1, kd->cap);
    return u26_dir_load(&m->vol, &m->io, &dir->n, kd->d, kd->cap);
}

static int kcreate(kmnt_t *m, knode_t *dir, const char *name, u8 ftype, knode_t *out)
{
    u8 b[4096], cs[512];
    u32 lbn, got;
    int err;
    u16 fe_pref = (u16)m->virt;                 /* entries: virtual blocks, data: physical */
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
    n->perms = ftype == U26_FT_DIR ? 0x1CA5 : 0x1884;
    n->links = 1;
    n->unique = u26_rw_unique(&m->rw);
    n->mtime = n->atime = n->ctime = 1798761599;
    n->parent_lbn = dir->n.lbn;
    n->parent_pref = dir->n.pref;
    n->f.dpref = ftype == U26_FT_DIR ? fe_pref : (u16)m->phys;
    n->f.goal = lbn;
    if (ftype == U26_FT_DIR) {
        n->inicb = 1;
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
    free(kd.d);
    if (!err && ftype == U26_FT_DIR) {
        dir->n.links++;
        err = u26_node_store(&m->vol, &m->io, &dir->n, b, 0);
    }
    return err;
}

/* append data (whole new blocks through the core's allocation; a partial last
 * block is only ever written while it is not recorded) */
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
            if ((err = u26_wmap(&m->vol, k->n.f.dpref, lbn + i, &blk)))
                return err;
            if ((in || n < bs) && io_read(&m->im, blk, b))
                return -EIO;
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
    return 0;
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

static const size_t sizes[] = { 1, 2048, 2049, 100000, 299999 };

static void vat_case(uint16_t rev, u32 unit)
{
    char img[512];
    snprintf(img, sizeof(img), "%s/kvat-%04x-%u.img", g_work, rev, unit);
    unlink(img);
    udf_mkfs_opts_t mo = { .udf_rev = rev, .block_size = 2048, .blocks = 200000, .create = true,
                           .write_once = true, .uid = UINT32_MAX, .gid = UINT32_MAX };
    int err = udf_mkfs(img, &mo, NULL);
    CHECK(err == 0, "mkfs %04x write-once: %d", rev, err);
    if (err)
        return;
    static u8 data[300000];
    char name[96];
    kmnt_t m;
    static knode_t root, sub, f;
    unsigned rewrites = 0;

    /* session 1: files in the root, a directory with 120 entries */
    CHECK((err = kmount(&m, img, 2048, unit)) == 0, "%04x: core mount %d", rev, err);
    if (err)
        return;
    CHECK(kload(&m, m.root_pref, m.root_lbn, &root) == 0 && root.n.ftype == U26_FT_DIR, "root");
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "file%d.bin", i);
        pattern(data, sizes[i], (unsigned)i);
        CHECK((err = kcreate(&m, &root, name, U26_FT_FILE, &f)) == 0, "%04x create %s: %d", rev, name, err);
        CHECK((err = kwrite(&m, &f, 0, data, sizes[i])) == 0, "%04x write %s: %d", rev, name, err);
    }
    CHECK((err = kcreate(&m, &root, "Año ñandú", U26_FT_DIR, &sub)) == 0, "%04x mkdir: %d", rev, err);
    for (int i = 0; i < 120 && !err; i++) {
        snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
        pattern(data, 100 + (size_t)i, 1000u + (unsigned)i);
        if ((err = kcreate(&m, &sub, name, U26_FT_FILE, &f)) || (err = kwrite(&m, &f, 0, data, 100 + (size_t)i)))
            CHECK(0, "%04x: entry %d: %d", rev, i, err);
    }
    CHECK(!sub.n.inicb, "%04x: directory still embedded", rev);
    CHECK((err = kcommit(&m)) == 0, "%04x: commit 1: %d", rev, err);
    u32 end1 = m.rw.app->rec_end, pstart = m.vol.pmaps[m.phys].start;
    CHECK((pstart + end1 - (unit > 1 ? 7 : 0)) % unit == 0, "%04x: the VAT does not end a unit of %u from 7 (%u)", rev, unit, pstart + end1);
    rewrites += m.im.rewrites;
    knode_done(&root); knode_done(&sub); knode_done(&f);
    kumount(&m);

    /* session 2, a new mount: more files, deletions, a file grown */
    CHECK((err = kmount(&m, img, 2048, unit)) == 0, "%04x: second mount %d", rev, err);
    if (err)
        return;
    CHECK(m.rw.app->frozen >= end1, "%04x: appends at %u, before the end %u", rev, m.rw.app->frozen, end1);
    CHECK(kload(&m, m.root_pref, m.root_lbn, &root) == 0, "root 2");
    for (int i = 0; i < 3; i++) {
        snprintf(name, sizeof(name), "second %d.dat", i);
        pattern(data, 50000 + (size_t)i, 2000u + (unsigned)i);
        CHECK((err = kcreate(&m, &root, name, U26_FT_FILE, &f)) == 0 && (err = kwrite(&m, &f, 0, data, 50000 + (size_t)i)) == 0,
              "%04x: %s: %d", rev, name, err);
    }
    CHECK((err = kunlink(&m, &root, "file1.bin")) == 0, "%04x: unlink file1: %d", rev, err);
    {
        kdir_t kd;
        u32 off;
        struct u26_fid fid;
        CHECK(kdir(&m, &root, &kd) == 0 && kfind(&root, &kd, "Año ñandú", &off, &fid), "find subdir");
        free(kd.d);
        CHECK(kload(&m, fid.pref, fid.lbn, &sub) == 0, "load subdir");
        for (int i = 0; i < 120; i += 3) {
            snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
            CHECK((err = kunlink(&m, &sub, name)) == 0, "%04x unlink %s: %d", rev, name, err);
        }
    }
    CHECK((err = kcommit(&m)) == 0, "%04x: commit 2: %d", rev, err);
    rewrites += m.im.rewrites;
    knode_done(&root); knode_done(&sub); knode_done(&f);
    kumount(&m);

    /* session 3: a commit with nothing changed records nothing; one change does */
    CHECK((err = kmount(&m, img, 2048, unit)) == 0, "%04x: third mount %d", rev, err);
    if (err)
        return;
    unsigned w0 = m.im.writes;
    CHECK(kcommit(&m) == 0 && m.im.writes == w0, "%04x: an empty commit wrote %u blocks", rev, m.im.writes - w0);
    CHECK(kload(&m, m.root_pref, m.root_lbn, &root) == 0, "root 3");
    CHECK((err = kcreate(&m, &root, "last.txt", U26_FT_FILE, &f)) == 0 && (err = kwrite(&m, &f, 0, (const u8 *)"hola\n", 5)) == 0,
          "%04x: last.txt: %d", rev, err);
    CHECK((err = kcommit(&m)) == 0, "%04x: commit 3: %d", rev, err);
    rewrites += m.im.rewrites;
    knode_done(&root); knode_done(&f);
    kumount(&m);
    CHECK(rewrites == 0, "%04x: %u blocks written again", rev, rewrites);

    /* the userspace driver reads everything back */
    udf_fs_options_t fo = { .read_only = true, .uid = 0, .gid = 0 };
    udf_fs_t *fs;
    err = udf_fs_mount(img, &fo, &fs);
    CHECK(err == 0, "%04x: userspace mount %d", rev, err);
    if (err)
        return;
    struct stat st;
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "file%d.bin", i);
        pattern(data, sizes[i], (unsigned)i);
        if (i == 1)
            CHECK(udf_fs_lookup(fs, 1, name, &st) == -ENOENT, "file1 still there");
        else
            CHECK((err = fs_check_file(fs, 1, name, data, sizes[i])) == 0, "%04x: %s reads back %d", rev, name, err);
    }
    for (int i = 0; i < 3; i++) {
        snprintf(name, sizeof(name), "second %d.dat", i);
        pattern(data, 50000 + (size_t)i, 2000u + (unsigned)i);
        CHECK((err = fs_check_file(fs, 1, name, data, 50000 + (size_t)i)) == 0, "%04x: %s reads back %d", rev, name, err);
    }
    CHECK((err = fs_check_file(fs, 1, "last.txt", (const u8 *)"hola\n", 5)) == 0, "%04x: last.txt %d", rev, err);
    struct stat sd;
    CHECK((err = udf_fs_lookup(fs, 1, "Año ñandú", &sd)) == 0 && S_ISDIR(sd.st_mode) && sd.st_nlink == 2,
          "%04x: subdirectory %d", rev, err);
    if (!err) {
        int seen = 0;
        for (int i = 0; i < 120; i++) {
            snprintf(name, sizeof(name), "entry number %03d with a longer name.txt", i);
            pattern(data, 100 + (size_t)i, 1000u + (unsigned)i);
            int r = fs_check_file(fs, sd.st_ino, name, data, 100 + (size_t)i);
            if (i % 3 == 0)
                CHECK(r == -ENOENT, "%04x: deleted %s still there (%d)", rev, name, r);
            else if (r)
                CHECK(0, "%04x: %s reads back %d", rev, name, r);
            else
                seen++;
        }
        CHECK(seen == 80, "%04x: %d entries read back", rev, seen);
    }
    CHECK(udf_fs_unmount(fs) == 0, "userspace unmount");
    printf("  %04x, unit %u: three sessions written, read back\n", rev, unit);
}

int main(int argc, char **argv)
{
    if (argc > 1)
        g_work = argv[1];
    vat_case(0x0201, 16);       /* DVD */
    vat_case(0x0250, 32);       /* BD */
    vat_case(0x0260, 32);
    vat_case(0x0201, 1);        /* CD (packets of 1 block: no padding) */
    printf("test_kvat: %s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
