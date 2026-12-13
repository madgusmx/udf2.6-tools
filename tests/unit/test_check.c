/*
 * test_check.c - Unit tests for the checker (src/fs/check.c, fsck.udf26)
 *
 * Volumes with known contents are damaged on purpose (entries, directories,
 * descriptor lists, bitmaps, counts, volume structures), cut in the middle of
 * writing as a power failure does, and damaged at random. After each, the
 * check must see it, repair it, find nothing left to repair, and the files
 * the damage did not touch must read back the same.
 *
 * Usage: test_check [workdir] [test-name...]
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "udf_check.h"
#include "udf_fs.h"
#include "udf_mkfs.h"
#include "../../src/fs/fs_internal.h"

static const char *g_workdir = "build/test-work";
static int g_failures;

#define CHECK(cond, ...) do {                                               \
        if (!(cond)) {                                                      \
            g_failures++;                                                   \
            fprintf(stderr, "    FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

#define CHECK_OK(expr) do {                                                 \
        int r_ = (int)(expr);                                               \
        CHECK(r_ >= 0, "%s returned %d (%s)", #expr, r_, strerror(-r_));    \
    } while (0)

static void note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("    ", stdout);
    vprintf(fmt, ap);
    fputc('\n', stdout);
    va_end(ap);
}

/* ------------------------------------------------------------------------- */
/* images                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct fmt {
    const char *name;
    uint16_t    rev;
    uint32_t    bs;
    uint32_t    meta;               /* initial metadata partition size (2.50+) */
    bool        dup;
} fmt_t;

static const fmt_t FORMATS[] = {
    { "201-2k",   0x0201, 2048, 0,  false },
    { "250-512",  0x0250, 512,  32, false },
    { "260-2k",   0x0260, 2048, 32, true  },
    { "260-4k",   0x0260, 4096, 0,  false },
};
#define NFORMATS (sizeof(FORMATS) / sizeof(FORMATS[0]))

static void make_image(char *path, size_t n, const char *test, const fmt_t *f, uint64_t bytes)
{
    snprintf(path, n, "%s/check-%s-%s.img", g_workdir, test, f->name);
    unlink(path);
    udf_mkfs_opts_t mo = { .udf_rev = f->rev, .block_size = f->bs, .blocks = bytes / f->bs,
                           .create = true, .meta_blocks = f->meta, .dup_metadata = f->dup,
                           .uid = UINT32_MAX, .gid = UINT32_MAX, .label = "check test" };
    CHECK_OK(udf_mkfs(path, &mo, NULL));
}

static udf_bc_config_t g_cache;

static udf_fs_t *mount_fs(const char *path)
{
    udf_bc_default_config(&g_cache);
    g_cache.idle_ms = 3600000;              /* commits only when asked */
    g_cache.max_age_ms = 3600000;
    udf_fs_options_t o = { .uid = 1000, .gid = 1000, .cache = &g_cache };
    udf_fs_t *fs = NULL;
    int r = udf_fs_mount(path, &o, &fs);
    CHECK(r == 0, "udf_fs_mount(%s) = %d (%s)", path, r, strerror(-r));
    if (fs)
        CHECK(udf_fs_writable(fs), "%s should mount read-write", path);
    return r == 0 ? fs : NULL;
}

/* ------------------------------------------------------------------------- */
/* path helpers                                                              */
/* ------------------------------------------------------------------------- */

static const udf_fs_ctx_t CTX = { 1000, 1000, 022 };

/* Resolve "a/b/c" (lookups are balanced with forget). */
static int resolve(udf_fs_t *fs, const char *path, uint64_t *ino, struct stat *st)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", path);
    uint64_t cur = UDF_FS_ROOT_INO;
    struct stat s;
    int r = udf_fs_getattr(fs, cur, &s);
    char *save = NULL;
    for (char *t = strtok_r(buf, "/", &save); t && !r; t = strtok_r(NULL, "/", &save)) {
        r = udf_fs_lookup(fs, cur, t, &s);
        if (!r) {
            if (cur != UDF_FS_ROOT_INO)
                udf_fs_forget(fs, cur, 1);
            cur = s.st_ino;
        }
    }
    if (!r) {
        *ino = cur;
        if (st)
            *st = s;
    } else if (cur != UDF_FS_ROOT_INO) {
        udf_fs_forget(fs, cur, 1);
    }
    return r;
}

static void done_ino(udf_fs_t *fs, uint64_t ino)
{
    if (ino != UDF_FS_ROOT_INO)
        udf_fs_forget(fs, ino, 1);
}

static void split(const char *path, char *dir, char *name)
{
    const char *s = strrchr(path, '/');
    if (s) {
        memcpy(dir, path, (size_t)(s - path));
        dir[s - path] = 0;
        strcpy(name, s + 1);
    } else {
        dir[0] = 0;
        strcpy(name, path);
    }
}

static int mkdir_p(udf_fs_t *fs, const char *path)
{
    char dir[1024], name[256];
    split(path, dir, name);
    uint64_t d;
    struct stat st;
    int r = resolve(fs, dir, &d, NULL);
    if (r)
        return r;
    r = udf_fs_mkdir(fs, &CTX, d, name, 0755, &st);
    if (!r)
        udf_fs_forget(fs, st.st_ino, 1);
    done_ino(fs, d);
    return r;
}

static int write_file(udf_fs_t *fs, const char *path, const void *data, size_t len)
{
    char dir[1024], name[256];
    split(path, dir, name);
    uint64_t d;
    struct stat st;
    int r = resolve(fs, dir, &d, NULL);
    if (r)
        return r;
    r = udf_fs_mknod(fs, &CTX, d, name, S_IFREG | 0644, &st);
    if (r == -EEXIST)
        r = udf_fs_lookup(fs, d, name, &st);
    done_ino(fs, d);
    if (r)
        return r;
    r = udf_fs_open(fs, st.st_ino, true);
    size_t off = 0;
    while (!r && off < len) {
        size_t chunk = len - off > 131072 ? 131072 : len - off;
        ssize_t n = udf_fs_write(fs, st.st_ino, (const char *)data + off, chunk, (off_t)off);
        if (n < 0)
            r = (int)n;
        else
            off += (size_t)n;
    }
    udf_fs_release(fs, st.st_ino);
    udf_fs_forget(fs, st.st_ino, 1);
    return r;
}

/* Read a whole file; returns its length or -errno. */
static ssize_t read_file(udf_fs_t *fs, const char *path, void *buf, size_t cap)
{
    uint64_t ino;
    struct stat st;
    int r = resolve(fs, path, &ino, &st);
    if (r)
        return r;
    if ((size_t)st.st_size > cap) {
        done_ino(fs, ino);
        return -EFBIG;
    }
    ssize_t n = udf_fs_read(fs, ino, buf, cap, 0);
    done_ino(fs, ino);
    return n;
}

static void pattern(uint8_t *b, size_t n, uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b[i] = (uint8_t)x;
    }
}


/* ------------------------------------------------------------------------- */
/* the known tree                                                            */
/* ------------------------------------------------------------------------- */

#define IMG_BYTES (24u << 20)
#define NFILES    60

static size_t file_len(unsigned i) { return i % 7 == 0 ? i * 3 : (size_t)i * 1733 + (i % 5 ? 0 : 60000); }
static void file_name(char *b, size_t n, unsigned i)
{
    snprintf(b, n, "%s/file with a name %02u", i % 3 == 0 ? "a" : i % 3 == 1 ? "a/b" : "c", i);
}

static void populate(const char *img)
{
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    CHECK_OK(mkdir_p(fs, "a"));
    CHECK_OK(mkdir_p(fs, "a/b"));
    CHECK_OK(mkdir_p(fs, "c"));
    uint8_t *d = malloc(400000);
    for (unsigned i = 0; i < NFILES; i++) {
        char name[64];
        file_name(name, sizeof(name), i);
        pattern(d, file_len(i), i + 1);
        CHECK_OK(write_file(fs, name, d, file_len(i)));
    }
    /* a second name for one of them */
    uint64_t ino, dir;
    struct stat st;
    CHECK_OK(resolve(fs, "a/file with a name 03", &ino, NULL));
    CHECK_OK(resolve(fs, "c", &dir, NULL));
    CHECK_OK(udf_fs_link(fs, ino, dir, "hard link", &st));
    udf_fs_forget(fs, ino, 1);
    done_ino(fs, ino);
    done_ino(fs, dir);
    free(d);
    CHECK_OK(udf_fs_unmount(fs));
}

/* How many of the files are there and right; -1: one has other contents. */
static int count_good(const char *img, int *wrong)
{
    int good = 0;
    udf_fs_t *fs = mount_fs(img);
    *wrong = 0;
    if (!fs)
        return 0;
    uint8_t *d = malloc(400000), *e = malloc(400000);
    for (unsigned i = 0; i < NFILES; i++) {
        char name[64];
        file_name(name, sizeof(name), i);
        pattern(d, file_len(i), i + 1);
        ssize_t n = read_file(fs, name, e, 400000);
        if (n < 0)
            continue;
        if ((size_t)n == file_len(i) && !memcmp(d, e, (size_t)n))
            good++;
        else
            (*wrong)++;
    }
    free(d);
    free(e);
    CHECK_OK(udf_fs_unmount(fs));
    return good;
}

static void copy_image(const char *from, const char *to)
{
    char cmd[800];
    snprintf(cmd, sizeof(cmd), "cp --sparse=always '%s' '%s'", from, to);
    CHECK(system(cmd) == 0, "%s", cmd);
}

static FILE *g_sink;                        /* the checker's messages */

static udf_check_result_t run_check(const char *img, bool repair, int *err)
{
    udf_check_opts_t o = { .repair = repair, .out = g_sink };
    udf_check_result_t r;
    *err = udf_check(img, &o, &r);
    fflush(g_sink);
    return r;
}

/* Found, repaired, nothing left. Returns what the first check found. */
static uint32_t repaired(const char *img, const char *what)
{
    int err;
    fprintf(g_sink, "== %s (%s)\n", what, img);
    udf_check_result_t r = run_check(img, false, &err), q;
    CHECK(err == 0, "%s: check: %s", what, strerror(-err));
    CHECK(r.problems > 0, "%s: not seen", what);
    q = run_check(img, true, &err);
    CHECK(err == 0 && q.repaired, "%s: repair: %s, repaired %d", what, strerror(-err), q.repaired);
    q = run_check(img, false, &err);
    CHECK(err == 0 && q.problems == 0, "%s: %u problems left (%s)", what, q.problems, strerror(-err));
    return r.problems;
}

/* ------------------------------------------------------------------------- */
/* raw access                                                                */
/* ------------------------------------------------------------------------- */

static void raw(const char *img, bool wr, uint64_t block, uint32_t bs, void *b)
{
    int fd = open(img, wr ? O_WRONLY : O_RDONLY);
    ssize_t n = wr ? pwrite(fd, b, bs, (off_t)(block * bs)) : pread(fd, b, bs, (off_t)(block * bs));
    CHECK(n == (ssize_t)bs, "raw access to block %llu", (unsigned long long)block);
    close(fd);
}

typedef struct where {
    uint32_t bs;
    udf_lbaddr_t icb;
    uint64_t fe, mirror;                /* medium blocks (mirror 0: none) */
    uint64_t data;                      /* first block of its contents */
    uint32_t data_lbn;
} where_t;

static uint64_t medium(udf_vol_t *v, udf_lbaddr_t a)
{
    uint64_t b = 0;
    uint32_t c;
    CHECK_OK(udf_vol_map(v, a.pref, a.lbn, &b, &c));
    return b;
}

static where_t locate(const char *img, const char *path)
{
    where_t w = { 0 };
    udf_fs_options_t o = { .read_only = true };
    udf_fs_t *fs;
    uint64_t ino;
    CHECK_OK(udf_fs_mount(img, &o, &fs));
    CHECK_OK(resolve(fs, path, &ino, NULL));
    udf_inode_t *in = fs_iget_ino(fs, ino);
    udf_vol_t *v = fs->vol;
    w.bs = fs->bs;
    w.icb = in->icb;
    w.fe = medium(v, in->icb);
    if (v->meta_pref >= 0 && v->pmaps[v->meta_pref].duplicate)
        w.mirror = (uint64_t)v->parts[0].start + v->pmaps[v->meta_pref].mirror.v[0].loc.lbn + in->icb.lbn;
    if (in->ext.n) {
        w.data = medium(v, in->ext.v[0].loc);
        w.data_lbn = in->ext.v[0].loc.lbn;
    }
    done_ino(fs, ino);
    CHECK_OK(udf_fs_unmount(fs));
    return w;
}

static void retag(uint8_t *b, const where_t *w)
{
    bool efe = get16(b, TAG_IDENT) == TID_EFE;
    uint32_t l = efe ? EFE_SIZE + get32(b, EFE_EA_LEN) + get32(b, EFE_AD_LEN)
                     : FE_SIZE + get32(b, FE_EA_LEN) + get32(b, FE_AD_LEN);
    udf_tag_make(b, get16(b, TAG_IDENT), get16(b, TAG_VERSION), w->icb.lbn, l - TAG_SIZE);
}

static void put_fe(const char *img, const where_t *w, uint8_t *b)
{
    raw(img, true, w->fe, w->bs, b);
    if (w->mirror)
        raw(img, true, w->mirror, w->bs, b);
}

/* ------------------------------------------------------------------------- */
/* damage on purpose                                                         */
/* ------------------------------------------------------------------------- */

static void expect(const char *img, const char *what, int good_min)
{
    int wrong;
    repaired(img, what);
    int g = count_good(img, &wrong);
    CHECK(g >= good_min, "%s: %d of %d files left, at least %d expected", what, g, NFILES, good_min);
    CHECK(wrong <= NFILES - good_min, "%s: %d files with other contents", what, wrong);
}

static void damage_case(const fmt_t *f)
{
    char base[512], img[600];
    uint8_t b[4096], z[4096] = { 0 }, g[4096];
    int err, wrong;
    make_image(base, sizeof(base), "damage", f, IMG_BYTES);
    populate(base);
    snprintf(img, sizeof(img), "%s.x", base);
    memset(g, 0xA7, sizeof(g));
    udf_check_result_t r = run_check(base, false, &err);
    CHECK(!err && !r.problems, "a sound volume: %u problems, %s", r.problems, strerror(-err));
    CHECK(r.files == NFILES + 1 && r.dirs == 4, "%u files, %u directories", r.files, r.dirs);

    udf_vol_options_t ro = { .read_only = true };
    udf_vol_t *v;
    CHECK_OK(udf_vol_open(base, &ro, &v));
    uint64_t lvid = v->lvid_loc, mvds = v->mvds_loc, rvds = v->rvds_loc, last = v->dev.total_blocks - 1;
    uint64_t sbd = (uint64_t)v->parts[0].start + v->parts[0].ubm_lbn;
    uint64_t meta = 0, mirror = 0, mbm = 0;
    if (v->meta_pref >= 0) {
        meta = (uint64_t)v->parts[0].start + v->pmaps[v->meta_pref].meta_lbn;
        mirror = (uint64_t)v->parts[0].start + v->pmaps[v->meta_pref].mirror_lbn;
        mbm = (uint64_t)v->parts[0].start + v->pmaps[v->meta_pref].bitmap_lbn;
    }
    uint32_t bs = v->bs;
    udf_vol_close(v);

#define START copy_image(base, img)
    /* left open, with old bitmaps */
    START;
    raw(img, false, lvid, bs, b);
    put32(b, LVID_TYPE, LVID_OPEN);
    udf_tag_make(b, TID_LVID, get16(b, TAG_VERSION), (uint32_t)lvid, get16(b, TAG_CRC_LEN));
    raw(img, true, lvid, bs, b);
    raw(img, false, sbd, bs, b);
    memset(b + 200, 0xFF, 100);
    udf_tag_make(b, TID_SBD, get16(b, TAG_VERSION), get32(b, TAG_LOCATION), get16(b, TAG_CRC_LEN));
    raw(img, true, sbd, bs, b);
    expect(img, "open, blocks in use marked free", NFILES);

    static const char *const names[] = { "integrity descriptor", "space bitmap", "main descriptors",
                                         "reserve descriptors", "first anchor", "last anchor", "metadata file",
                                         "mirror file", "metadata bitmap" };
    uint64_t at[] = { lvid, sbd, mvds, rvds, 256, last, meta, mirror, mbm };
    for (int k = 0; k < 9; k++)
        if (at[k]) {
            START;
            raw(img, true, at[k], bs, k & 1 ? z : g);
            expect(img, names[k], NFILES);
        }
    /* all of them at once */
    START;
    for (int k = 0; k < 9; k++)
        if (at[k] && k != 3 && k != 5 && k != 7)
            raw(img, true, at[k], bs, g);
    expect(img, "every main structure", NFILES);

    /* a file's entry gone: only its name goes */
    where_t w = locate(base, "c/file with a name 05");
    START;
    put_fe(img, &w, g);
    expect(img, "file entry overwritten", NFILES - 1);

    /* serial number, link count */
    START;
    raw(img, false, w.fe, bs, b);
    put16(b, TAG_SERIAL, 0);
    put16(b, FE_LINKS, 9);
    retag(b, &w);
    put_fe(img, &w, b);
    expect(img, "serial number and links", NFILES);

    /* a list of blocks that leaves the volume; a length nothing holds */
    START;
    raw(img, false, w.fe, bs, b);
    bool efe = get16(b, TAG_IDENT) == TID_EFE;
    uint32_t ad = efe ? EFE_SIZE + get32(b, EFE_EA_LEN) : FE_SIZE + get32(b, FE_EA_LEN);
    put32(b, ad + 4, 0x7FFFFFF0);
    retag(b, &w);
    put_fe(img, &w, b);
    expect(img, "blocks outside the volume", NFILES - 1);
    START;
    raw(img, false, w.fe, bs, b);
    put64(b, FE_INFO_LEN, 1ull << 40);
    retag(b, &w);
    put_fe(img, &w, b);
    expect(img, "length larger than the contents", NFILES - 1);

    /* two files in the same blocks: both end up with blocks of their own */
    where_t w2 = locate(base, "a/file with a name 15");
    START;
    raw(img, false, w.fe, bs, b);
    put32(b, ad + 4, w2.data_lbn);
    retag(b, &w);
    put_fe(img, &w, b);
    expect(img, "two files in the same blocks", NFILES - 1);

    /* a directory: its entry, its contents */
    where_t d = locate(base, "a/b");
    START;
    put_fe(img, &d, g);
    repaired(img, "directory entry overwritten");
    udf_fs_t *fs = mount_fs(img);
    if (fs) {
        /* its files are in /lost+found, whole */
        uint64_t lf;
        int n = 0;
        uint8_t *x = malloc(400000), *y = malloc(400000);
        CHECK(resolve(fs, "lost+found", &lf, NULL) == 0, "no lost+found");
        done_ino(fs, lf);
        for (unsigned i = 1; i < NFILES; i += 3) {
            pattern(y, file_len(i), i + 1);
            for (uint32_t e = 0; e < 1200; e++) {
                char p[64];
                snprintf(p, sizeof(p), "lost+found/entry-%u", e);
                ssize_t l = read_file(fs, p, x, 400000);
                if (l == (ssize_t)file_len(i) && !memcmp(x, y, (size_t)l)) {
                    n++;
                    break;
                }
            }
        }
        CHECK(n == 20 || f->meta == 0, "%d of 20 files rescued", n);
        free(x);
        free(y);
        CHECK_OK(udf_fs_unmount(fs));
    }
    if (d.data) {
        START;
        raw(img, false, d.data, bs, b);
        memset(b + 100, 0x55, 60);
        raw(img, true, d.data, bs, b);
        if (w.mirror) {                 /* (the copy of the contents: next to the copy of the entry) */
            raw(img, true, d.mirror + (d.data - d.fe), bs, b);
        }
        expect(img, "directory contents damaged", NFILES - 5);
    }

    /* the root */
    where_t root = locate(base, "");
    START;
    put_fe(img, &root, g);
    repaired(img, "root directory overwritten");
    fs = mount_fs(img);
    if (fs) {
        char p[64];
        struct stat st;
        uint64_t ino;
        where_t a = locate(base, "a");
        snprintf(p, sizeof(p), "lost+found/entry-%u/b", a.icb.lbn);
        CHECK(resolve(fs, p, &ino, &st) == 0 && S_ISDIR(st.st_mode), "%s: the tree under the old root", p);
        done_ino(fs, ino);
        CHECK_OK(udf_fs_unmount(fs));
    }
    (void)wrong;
    unlink(img);
}

static void test_damage(void)
{
    for (size_t i = 0; i < NFORMATS; i++) {
        note("%s", FORMATS[i].name);
        damage_case(&FORMATS[i]);
    }
}

/* ------------------------------------------------------------------------- */
/* power cuts                                                                */
/* ------------------------------------------------------------------------- */

typedef struct wlog {
    struct wrec { int op; uint64_t lba; uint32_t n; uint8_t *d; } *v;
    size_t   n, cap;
    uint32_t bs;
} wlog_t;

static void log_op(void *arg, int op, uint64_t lba, uint32_t count, const void *buf)
{
    wlog_t *l = arg;
    if (op == UDF_DEV_OP_READ)
        return;
    if (l->n == l->cap)
        l->v = realloc(l->v, (l->cap = l->cap ? l->cap * 2 : 256) * sizeof(*l->v));
    l->v[l->n] = (struct wrec){ op, lba, count, NULL };
    if (op == UDF_DEV_OP_WRITE) {
        l->v[l->n].d = malloc((size_t)count * l->bs);
        memcpy(l->v[l->n].d, buf, (size_t)count * l->bs);
    }
    l->n++;
}

static void powercut_case(const fmt_t *f)
{
    char base[512], img[600], what[80];
    make_image(base, sizeof(base), "cut", f, IMG_BYTES);
    populate(base);
    snprintf(img, sizeof(img), "%s.x", base);
    char work[600];
    snprintf(work, sizeof(work), "%s.w", base);
    copy_image(base, work);
    wlog_t l = { .bs = f->bs };
    udf_fs_t *fs = mount_fs(work);
    if (!fs)
        return;
    fs->vol->dev.trace = log_op;
    fs->vol->dev.trace_arg = &l;
    /* new files and directories, others gone, metadata partition growing */
    uint8_t *d = malloc(400000);
    for (unsigned k = 0; k < 6; k++) {
        char p[64];
        uint64_t dir;
        snprintf(p, sizeof(p), "new%u", k);
        CHECK_OK(mkdir_p(fs, p));
        for (unsigned i = 0; i < 40; i++) {
            snprintf(p, sizeof(p), "new%u/n%u", k, i);
            pattern(d, 100 + i * 700, 1000 + k * 100 + i);
            CHECK_OK(write_file(fs, p, d, 100 + i * 700));
        }
        if (k >= 2) {
            snprintf(p, sizeof(p), "new%u", k - 2);
            CHECK_OK(resolve(fs, p, &dir, NULL));
            for (unsigned i = 0; i < 40; i += 2) {
                snprintf(p, sizeof(p), "n%u", i);
                CHECK_OK(udf_fs_unlink(fs, dir, p));
            }
            CHECK_OK(udf_fs_rename(fs, dir, "n1", UDF_FS_ROOT_INO, "moved", 0));
            done_ino(fs, dir);
        }
        CHECK_OK(udf_fs_sync(fs));
    }
    free(d);
    CHECK_OK(udf_fs_unmount(fs));

    size_t step = l.n / 45 + 1;
    unsigned cuts = 0, dirty = 0, rescued = 0, problems = 0;
    uint32_t seed = 12345;
    for (size_t cut = 0; cut <= l.n; cut += cut < 12 ? 1 : step, cuts++) {
        copy_image(base, img);
        /* since the last barrier the drive may have written in any order */
        size_t barrier = 0;
        for (size_t i = 0; i < cut; i++)
            if (l.v[i].op == UDF_DEV_OP_SYNC)
                barrier = i;
        int fd = open(img, O_WRONLY);
        for (size_t i = 0; i < cut; i++) {
            if (l.v[i].op != UDF_DEV_OP_WRITE)
                continue;
            uint32_t n = l.v[i].n;
            seed = seed * 1103515245u + 12345;
            if (i > barrier && (cuts & 1))
                n = (seed >> 16) % 3 == 0 ? 0 : (seed >> 16) % 3 == 1 ? (seed >> 18) % (n + 1) : n;
            if (n && pwrite(fd, l.v[i].d, (size_t)n * f->bs, (off_t)(l.v[i].lba * f->bs)) < 0)
                CHECK(0, "pwrite");
        }
        close(fd);
        int err, wrong;
        snprintf(what, sizeof(what), "cut after %zu of %zu operations", cut, l.n);
        fprintf(g_sink, "== %s\n", what);
        udf_check_result_t r = run_check(img, true, &err), q;
        CHECK(!err, "%s: %s", what, strerror(-err));
        CHECK(!r.problems || r.repaired, "%s: not repaired", what);
        dirty += r.open;
        rescued += r.rescued;
        problems += r.problems;
        q = run_check(img, false, &err);
        CHECK(!err && !q.problems, "%s: %u problems left", what, q.problems);
        int g = count_good(img, &wrong);
        CHECK(g == NFILES && !wrong, "%s: %d of %d earlier files, %d wrong", what, g, NFILES, wrong);
    }
    note("%s: %zu operations, cut in %u places: %u open volumes, %u problems, %u entries rescued", f->name, l.n, cuts,
         dirty, problems, rescued);
    CHECK(dirty > 0, "no cut left the volume open");
    for (size_t i = 0; i < l.n; i++)
        free(l.v[i].d);
    free(l.v);
    unlink(img);
    unlink(work);
}

static void test_powercut(void)
{
    for (size_t i = 0; i < NFORMATS; i++)
        powercut_case(&FORMATS[i]);
}

/* ------------------------------------------------------------------------- */
/* random damage: never a crash, and nothing left to repair after a repair   */
/* ------------------------------------------------------------------------- */

static uint32_t RND(uint32_t n)
{
    static uint32_t x = 2463534242u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x % n;
}

static void test_random(void)
{
    for (size_t i = 0; i < NFORMATS; i++) {
        const fmt_t *f = &FORMATS[i];
        char base[512], img[600], what[64];
        unsigned refused = 0, unfix = 0, lost = 0;
        make_image(base, sizeof(base), "fuzz", f, IMG_BYTES);
        populate(base);
        snprintf(img, sizeof(img), "%s.x", base);
        uint64_t nfe = 0, *fes = calloc(IMG_BYTES / f->bs, sizeof(*fes));
        uint8_t b[4096];
        /* every block that holds a descriptor, but the file set's (there is one copy) */
        for (uint64_t k = 0; k < IMG_BYTES / f->bs; k++) {
            raw(base, false, k, f->bs, b);
            uint16_t id = get16(b, TAG_IDENT);
            if (id && id != TID_FSD && udf_tag_ok(b, f->bs, id, get32(b, TAG_LOCATION)))
                fes[nfe++] = k;
        }
        for (unsigned run = 0; run < 40; run++) {
            copy_image(base, img);
            unsigned hits = 1 + RND(6);
            for (unsigned h = 0; h < hits; h++) {
                uint64_t k = fes[RND(nfe)];
                raw(img, false, k, f->bs, b);
                unsigned kind = RND(4), o = RND(f->bs);
                if (kind == 0)
                    memset(b, (int)RND(256), f->bs);
                else if (kind == 1)
                    b[o] ^= (uint8_t)(1 + RND(255));
                else {
                    /* wrong values under a right checksum */
                    uint16_t id = get16(b, TAG_IDENT);
                    if (id == TID_FE || id == TID_EFE || id == TID_AED || id == TID_FID || id == TID_LVID) {
                        unsigned l = get16(b, TAG_CRC_LEN);
                        for (unsigned q = 0; q < 1 + RND(3); q++)
{
                            unsigned at = TAG_SIZE + RND(l ? l : 1);
                            b[at] = (uint8_t)RND(256);
                        }
                        udf_tag_make(b, id, get16(b, TAG_VERSION), get32(b, TAG_LOCATION), l);
                    } else {
                        b[o] ^= 1;
                    }
                }
                raw(img, true, k, f->bs, b);
            }
            int err;
            snprintf(what, sizeof(what), "%s random %u", f->name, run);
            fprintf(g_sink, "== %s\n", what);
            udf_check_result_t r = run_check(img, true, &err), q;
            if (err) {
                refused++;
                fprintf(g_sink, "refused: %s\n", strerror(-err));
                continue;
            }
            q = run_check(img, false, &err);
            CHECK(!err, "%s: check after the repair: %s", what, strerror(-err));
            CHECK(q.problems <= r.unfixable, "%s: %u problems left, %u could not be repaired", what, q.problems,
                  r.unfixable);
            unfix += r.unfixable;
            if (!q.problems) {
                int wrong, g = count_good(img, &wrong);
                lost += (unsigned)(NFILES - g);
            }
        }
        note("%s: 40 runs, %u refused, %u problems beyond repair, %.1f files lost per run", f->name, refused, unfix,
             lost / 40.0);
        CHECK(refused <= 4, "%s: %u of 40 volumes refused", f->name, refused);
        free(fes);
        unlink(img);
    }
}

/* ------------------------------------------------------------------------- */
/* blocks the medium cannot read                                             */
/* ------------------------------------------------------------------------- */

static void test_unreadable(void)
{
    const fmt_t *f = &FORMATS[0];
    char base[512], img[600], env[200];
    int err, wrong;
    make_image(base, sizeof(base), "unread", f, IMG_BYTES);
    populate(base);
    snprintf(img, sizeof(img), "%s.x", base);

    /* an entry: its name stays, unless asked to remove it */
    where_t w = locate(base, "c/file with a name 05");
    copy_image(base, img);
    snprintf(env, sizeof(env), "t:%llu+1", (unsigned long long)w.fe);
    setenv("UDF_FAULTS", env, 1);
    udf_check_result_t r = run_check(img, true, &err);
    CHECK(!err && r.problems && r.unfixable == r.problems, "%u problems, %u beyond repair", r.problems, r.unfixable);
    udf_check_opts_t o = { .repair = true, .drop_unreadable = true, .out = g_sink };
    err = udf_check(img, &o, &r);
    CHECK(!err && r.repaired, "drop_unreadable: %s", strerror(-err));
    unsetenv("UDF_FAULTS");
    r = run_check(img, false, &err);
    CHECK(!err && !r.problems, "%u problems left", r.problems);
    CHECK(count_good(img, &wrong) == NFILES - 1, "one file less");

    /* the surface: a block of a file's contents fails; the file is moved */
    f = &FORMATS[2];
    make_image(base, sizeof(base), "unread", f, IMG_BYTES);
    populate(base);
    snprintf(img, sizeof(img), "%s.x", base);
    udf_vol_options_t ro = { .read_only = true };
    udf_vol_t *v;
    CHECK_OK(udf_vol_open(base, &ro, &v));
    bool found = false;
    for (unsigned i = NFILES - 1; i > 0 && !found; i--) {
        char name[64];
        file_name(name, sizeof(name), i);
        w = locate(base, name);         /* one in an area free of volume structures */
        found = w.data && !udf_vol_unit_fixed(v, udf_dev_unit_start(&v->dev, w.data), udf_dev_skip_unit(&v->dev));
    }
    udf_vol_close(v);
    CHECK(found, "no file in an area that can be set aside");
    copy_image(base, img);
    snprintf(env, sizeof(env), "r:%llu+1", (unsigned long long)w.data);
    setenv("UDF_FAULTS", env, 1);
    o = (udf_check_opts_t){ .scan = true, .out = g_sink };
    err = udf_check(img, &o, &r);
    CHECK(!err && r.damaged_units == 1, "scan: %u stretches, %s", r.damaged_units, strerror(-err));
    o.repair = true;
    err = udf_check(img, &o, &r);
    CHECK(!err && r.repaired, "scan and repair: %s", strerror(-err));
    o.repair = false;
    err = udf_check(img, &o, &r);
    CHECK(!err && !r.damaged_units && !r.problems, "after it: %u stretches, %u problems", r.damaged_units, r.problems);
    unsetenv("UDF_FAULTS");
    CHECK(count_good(img, &wrong) == NFILES - 1 && wrong == 1, "the file is there, with a gap");
    unlink(img);
}

/* ------------------------------------------------------------------------- */

static const struct { const char *name; void (*fn)(void); } tests[] = {
    { "damage",     test_damage },
    { "powercut",   test_powercut },
    { "unreadable", test_unreadable },
    { "random",     test_random },
};

int main(int argc, char **argv)
{
    int first = 1;
    if (argc > 1 && strchr(argv[1], '/')) {
        g_workdir = argv[1];
        first = 2;
    }
    mkdir(g_workdir, 0755);
    int ran = 0;
    char log[512];
    snprintf(log, sizeof(log), "%s/check-messages.txt", g_workdir);
    if (!(g_sink = fopen(log, "w")))
        return 1;
    for (size_t t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
        bool want = argc <= first;
        for (int a = first; a < argc; a++)
            if (!strcmp(argv[a], tests[t].name))
                want = true;
        if (!want)
            continue;
        int before = g_failures;
        printf("  %s\n", tests[t].name);
        fflush(stdout);
        tests[t].fn();
        printf("  %s: %s\n", tests[t].name, g_failures == before ? "ok" : "FAILED");
        fflush(stdout);
        ran++;
    }
    fclose(g_sink);
    printf("test_check: %d test(s), %d failure(s)\n", ran, g_failures);
    return g_failures ? 1 : 0;
}
