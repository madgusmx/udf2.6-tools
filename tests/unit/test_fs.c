/*
 * test_fs.c - Unit tests for the file system layer (src/fs/, udf_fs.h)
 *
 * Formats images with mkudf26's library (and mkudffs for 2.01), works on
 * them through udf_fs.h, unmounts, mounts again and checks that everything
 * reads back the same; udfinfo (udftools) independently checks the free
 * space count. Nothing is mounted through the kernel here: that is done in
 * the VM tests.
 *
 * Usage: test_fs [workdir] [test-name...]
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "udf_fs.h"
#include "udf_mkfs.h"
#include "../../src/fs/fs_internal.h"     /* white-box checks of the extents */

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
    snprintf(path, n, "%s/fs-%s-%s.img", g_workdir, test, f->name);
    unlink(path);
    udf_mkfs_opts_t mo = { .udf_rev = f->rev, .block_size = f->bs, .blocks = bytes / f->bs,
                           .create = true, .meta_blocks = f->meta, .dup_metadata = f->dup,
                           .uid = UINT32_MAX, .gid = UINT32_MAX, .label = "fs test" };
    CHECK_OK(udf_mkfs(path, &mo, NULL));
}

static udf_bc_config_t g_cache;
static unsigned g_retry_ms;                 /* != 0: short back-off after a failed commit */

static udf_fs_t *mount_fs(const char *path)
{
    udf_bc_default_config(&g_cache);
    g_cache.idle_ms = 3600000;              /* commits only when asked */
    g_cache.max_age_ms = 3600000;
    g_cache.close_idle_ms = 300;            /* idle close soon (test_idle_close) */
    if (g_retry_ms)
        g_cache.retry_min_ms = g_cache.retry_max_ms = g_retry_ms;
    udf_fs_options_t o = { .uid = 1000, .gid = 1000, .cache = &g_cache };
    udf_fs_t *fs = NULL;
    int r = udf_fs_mount(path, &o, &fs);
    CHECK(r == 0, "udf_fs_mount(%s) = %d (%s)", path, r, strerror(-r));
    if (fs)
        CHECK(udf_fs_writable(fs), "%s should mount read-write", path);
    return r == 0 ? fs : NULL;
}

static long long udfinfo_free(const char *path, char *integ, size_t n)
{
    char cmd[600], line[256];
    snprintf(cmd, sizeof(cmd), "udfinfo '%s' 2>/dev/null", path);
    FILE *f = popen(cmd, "r");
    long long fb = -1;
    if (integ)
        integ[0] = 0;
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "freeblocks=", 11))
            fb = atoll(line + 11);
        else if (integ && !strncmp(line, "integrity=", 10))
            snprintf(integ, n, "%.20s", line + 10);
    }
    return pclose(f) == 0 ? fb : -2;
}

/* Write-once volumes: statfs leaves out the room kept for the last VAT
 * (udf_vol_append_limit), which udfinfo counts as free: at most this much. */
static unsigned long long g_free_slack;

/* After unmount: udfinfo accepts the volume, it is closed, and its free count
 * matches what statfs said before unmounting. */
static void check_closed(const char *img, unsigned long long free_before)
{
    char integ[32];
    long long fb = udfinfo_free(img, integ, sizeof(integ));
    CHECK(fb >= 0, "udfinfo rejects %s", img);
    CHECK(!strcmp(integ, "closed"), "integrity '%s' after unmount", integ);
    CHECK((unsigned long long)fb >= free_before && (unsigned long long)fb - free_before <= g_free_slack,
          "udfinfo freeblocks %lld, statfs said %llu", fb, free_before);
}

static unsigned long long fs_free(udf_fs_t *fs)
{
    /* not statfs: it leaves out the relocation reserve, which the medium counts free */
    pthread_mutex_lock(&fs->vol->fs_lock);
    unsigned long long n = udf_vol_free_blocks(fs->vol);
    pthread_mutex_unlock(&fs->vol->fs_lock);
    return n;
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

typedef struct listing {
    char   **names;
    size_t   n;
} listing_t;

static int fill_cb(void *ctx, const char *name, const struct stat *st, off_t next)
{
    (void)st;
    (void)next;
    listing_t *l = ctx;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return 0;
    l->names = realloc(l->names, (l->n + 1) * sizeof(char *));
    l->names[l->n++] = strdup(name);
    return 0;
}

static void listing_free(listing_t *l)
{
    for (size_t i = 0; i < l->n; i++)
        free(l->names[i]);
    free(l->names);
    l->names = NULL;
    l->n = 0;
}

/* readdir must never call a symlink (or anything else) a regular file:
 * find -type f trusts d_type. Unknown (0) is fine. */
static int types_cb(void *ctx, const char *name, const struct stat *st, off_t next)
{
    (void)next;
    int *bad = ctx;
    mode_t t = st->st_mode & S_IFMT;
    if ((!strcmp(name, "link") || !strcmp(name, "abs")) && t != S_IFLNK && t != 0)
        (*bad)++;
    if (!strcmp(name, "sub") && t != S_IFDIR)
        (*bad)++;
    return 0;
}

static size_t count_dir(udf_fs_t *fs, const char *path)
{
    uint64_t ino;
    if (resolve(fs, path, &ino, NULL))
        return (size_t)-1;
    listing_t l = { 0 };
    udf_fs_readdir(fs, ino, 0, fill_cb, &l);
    size_t n = l.n;
    listing_free(&l);
    done_ino(fs, ino);
    return n;
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

/* Files of many sizes (embedded, one block, unaligned, multi-megabyte),
 * nested directories, a symlink; read back after remount. */
static void basic_case(const fmt_t *f)
{
    char img[512];
    make_image(img, sizeof(img), "basic", f, 64ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    static const size_t sizes[] = { 0, 1, 100, 1000, 2047, 2048, 2049, 4096, 10000, 65536, 1000003, 5u << 20 };
    enum { NS = sizeof(sizes) / sizeof(sizes[0]) };
    uint8_t *buf = malloc(6u << 20), *rb = malloc(6u << 20);
    CHECK_OK(mkdir_p(fs, "dir"));
    CHECK_OK(mkdir_p(fs, "dir/sub"));
    CHECK_OK(mkdir_p(fs, "dir/sub/deep"));
    for (int i = 0; i < NS; i++) {
        char p[64];
        snprintf(p, sizeof(p), "dir/sub/f%zu", sizes[i]);
        pattern(buf, sizes[i], (uint32_t)i);
        CHECK_OK(write_file(fs, p, buf, sizes[i]));
    }
    CHECK_OK(write_file(fs, "dir/sub/deep/ñandú — ünïcødé.txt", "hola\n", 5));
    struct stat st;
    uint64_t d;
    CHECK_OK(resolve(fs, "dir", &d, NULL));
    CHECK_OK(udf_fs_symlink(fs, &CTX, d, "link", "sub/deep/../f100", &st));
    udf_fs_forget(fs, st.st_ino, 1);
    CHECK_OK(udf_fs_symlink(fs, &CTX, d, "abs", "/etc/passwd", &st));
    udf_fs_forget(fs, st.st_ino, 1);
    done_ino(fs, d);
    /* read back before the commit (from RAM) */
    for (int i = 0; i < NS; i++) {
        char p[64];
        snprintf(p, sizeof(p), "dir/sub/f%zu", sizes[i]);
        pattern(buf, sizes[i], (uint32_t)i);
        ssize_t n = read_file(fs, p, rb, 6u << 20);
        CHECK(n == (ssize_t)sizes[i] && !memcmp(buf, rb, sizes[i]), "%s before commit: %zd", p, n);
    }
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);

    fs = mount_fs(img);
    if (!fs)
        goto out;
    for (int i = 0; i < NS; i++) {
        char p[64];
        snprintf(p, sizeof(p), "dir/sub/f%zu", sizes[i]);
        pattern(buf, sizes[i], (uint32_t)i);
        memset(rb, 0xEE, sizes[i] + 1);
        ssize_t n = read_file(fs, p, rb, 6u << 20);
        CHECK(n == (ssize_t)sizes[i] && !memcmp(buf, rb, sizes[i]), "%s after remount: %zd", p, n);
    }
    ssize_t n = read_file(fs, "dir/sub/deep/ñandú — ünïcødé.txt", rb, 100);
    CHECK(n == 5 && !memcmp(rb, "hola\n", 5), "unicode name: %zd", n);
    uint64_t ino;
    char target[256];
    CHECK_OK(resolve(fs, "dir/link", &ino, &st));
    CHECK(S_ISLNK(st.st_mode), "dir/link mode %o", st.st_mode);
    CHECK_OK(udf_fs_readlink(fs, ino, target, sizeof(target)));
    CHECK(!strcmp(target, "sub/deep/../f100"), "symlink target '%s'", target);
    done_ino(fs, ino);
    CHECK_OK(resolve(fs, "dir/abs", &ino, &st));
    CHECK_OK(udf_fs_readlink(fs, ino, target, sizeof(target)));
    CHECK(!strcmp(target, "/etc/passwd"), "symlink target '%s'", target);
    done_ino(fs, ino);
    CHECK_OK(resolve(fs, "dir", &ino, &st));
    CHECK(S_ISDIR(st.st_mode) && st.st_nlink == 3, "dir nlink %lu", (unsigned long)st.st_nlink);
    CHECK(st.st_uid == 1000 && (st.st_mode & 07777) == 0755, "dir owner %u mode %o", st.st_uid, st.st_mode);
    done_ino(fs, ino);
    CHECK(count_dir(fs, "dir/sub") == NS + 1, "dir/sub has %zu entries", count_dir(fs, "dir/sub"));
    int bad = 0;
    CHECK_OK(resolve(fs, "dir", &ino, NULL));
    CHECK_OK(udf_fs_readdir(fs, ino, 0, types_cb, &bad));
    CHECK(bad == 0, "readdir reported %d wrong entry types", bad);
    uint64_t l2;
    CHECK_OK(resolve(fs, "dir/link", &l2, &st));            /* now known: must be a symlink */
    CHECK(st.st_size == (off_t)strlen("sub/deep/../f100"), "symlink size %lld", (long long)st.st_size);
    done_ino(fs, l2);
    bad = 0;
    CHECK_OK(udf_fs_readdir(fs, ino, 0, types_cb, &bad));
    CHECK(bad == 0, "readdir reported %d wrong entry types after lookup", bad);
    done_ino(fs, ino);
    fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
out:
    free(buf);
    free(rb);
}

static void test_basic(void)
{
    for (size_t i = 0; i < NFORMATS; i++) {
        note("%s", FORMATS[i].name);
        basic_case(&FORMATS[i]);
    }
}

/* No extent in the metadata partition may cross from one extent of the
 * metadata file to the next: the Linux kernel maps only an extent's start
 * (found by vm.t03.man260: a directory read as garbage by the kernel). */
static void check_extents_contiguous(udf_fs_t *fs, const char *what)
{
    int bad = 0;
    pthread_mutex_lock(&fs->vol->fs_lock);
    for (uint32_t h = 0; h < fs->itab_size; h++)
        for (udf_inode_t *in = fs->itab[h]; in; in = in->hnext)
            for (uint32_t i = 0; i < in->ext.n; i++) {
                udf_extent_t *e = &in->ext.v[i];
                if (e->type == EXT_UNALLOCATED)
                    continue;
                uint32_t c = udf_vol_contig(fs->vol, e->loc.pref, e->loc.lbn);
                if (c < e->len / fs->bs && bad++ < 5)
                    fprintf(stderr, "    %s: inode %u:%u extent %u:%u+%u crosses after %u blocks\n", what,
                            in->icb.pref, in->icb.lbn, e->loc.pref, e->loc.lbn, e->len / fs->bs, c);
            }
    pthread_mutex_unlock(&fs->vol->fs_lock);
    CHECK(bad == 0, "%s: %d extents cross a metadata file extent", what, bad);
}

/* Thousands of entries in one directory (its FIDs leave the file entry and
 * span many blocks), then delete every other one. */
static void bigdir_case(const fmt_t *f)
{
    char img[512];
    make_image(img, sizeof(img), "bigdir", f, 128ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    enum { N = 3000 };
    CHECK_OK(mkdir_p(fs, "big"));
    for (int i = 0; i < N; i++) {
        char p[128], c[32];
        snprintf(p, sizeof(p), "big/a-rather-long-file-name-number-%05d.dat", i);
        snprintf(c, sizeof(c), "%d", i);
        int r = write_file(fs, p, c, strlen(c));
        if (r) {
            CHECK(r == 0, "%s: %d", p, r);
            break;
        }
        if (i == N / 2)
            CHECK_OK(udf_fs_sync(fs));
    }
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (!fs)
        return;
    CHECK(count_dir(fs, "big") == N, "big has %zu entries", count_dir(fs, "big"));
    check_extents_contiguous(fs, f->name);
    uint64_t d;
    CHECK_OK(resolve(fs, "big", &d, NULL));
    for (int i = 0; i < N; i += 2) {
        char nm[128];
        snprintf(nm, sizeof(nm), "a-rather-long-file-name-number-%05d.dat", i);
        CHECK_OK(udf_fs_unlink(fs, d, nm));
    }
    done_ino(fs, d);
    fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (!fs)
        return;
    CHECK(count_dir(fs, "big") == N / 2, "big has %zu entries", count_dir(fs, "big"));
    for (int i = 1; i < N; i += 98) {
        char p[128], c[32], want[32];
        snprintf(p, sizeof(p), "big/a-rather-long-file-name-number-%05d.dat", i);
        snprintf(want, sizeof(want), "%d", i);
        ssize_t n = read_file(fs, p, c, sizeof(c));
        CHECK(n == (ssize_t)strlen(want) && !memcmp(c, want, (size_t)n), "%s: %zd", p, n);
    }
    CHECK_OK(udf_fs_unmount(fs));
}

static void test_bigdir(void)
{
    for (size_t i = 0; i < NFORMATS; i++) {
        note("%s", FORMATS[i].name);
        bigdir_case(&FORMATS[i]);
    }
}

/* Many directories growing in turns while the metadata partition grows (what
 * rsync does): no directory extent may cross a metadata file extent, before
 * or after remount. */
static void test_meta_extents(void)
{
    static const fmt_t fm[] = { { "250-512", 0x0250, 512, 32, false }, { "260-512-dup", 0x0260, 512, 32, true } };
    for (size_t k = 0; k < 2; k++) {
        const fmt_t *f = &fm[k];
        note("%s", f->name);
        char img[512];
        make_image(img, sizeof(img), "metaext", f, 128ull << 20);
        udf_fs_t *fs = mount_fs(img);
        if (!fs)
            continue;
        enum { ND = 24, NF = 250 };
        for (int d = 0; d < ND; d++) {
            char p[32];
            snprintf(p, sizeof(p), "d%02d", d);
            CHECK_OK(mkdir_p(fs, p));
        }
        for (int i = 0; i < NF; i++)
            for (int d = 0; d < ND; d++) {
                char p[96];
                snprintf(p, sizeof(p), "d%02d/some-longish-file-name-%04d.txt", d, i);
                int r = write_file(fs, p, p, strlen(p));
                if (r) {
                    CHECK(r == 0, "%s: %d", p, r);
                    i = NF;
                    break;
                }
            }
        for (int d = 0; d < ND; d++) {          /* keep every directory in RAM for the check */
            char p[32];
            snprintf(p, sizeof(p), "d%02d", d);
            uint64_t ino;
            if (!resolve(fs, p, &ino, NULL)) {
                udf_fs_open(fs, ino, false);
                done_ino(fs, ino);
            }
        }
        check_extents_contiguous(fs, f->name);
        unsigned long long fr = fs_free(fs);
        CHECK_OK(udf_fs_unmount(fs));
        check_closed(img, fr);
        fs = mount_fs(img);
        if (!fs)
            continue;
        for (int d = 0; d < ND; d++) {
            char p[32];
            snprintf(p, sizeof(p), "d%02d", d);
            CHECK(count_dir(fs, p) == NF, "%s has %zu entries", p, count_dir(fs, p));
            uint64_t ino;
            if (!resolve(fs, p, &ino, NULL)) {
                udf_fs_open(fs, ino, false);
                done_ino(fs, ino);
            }
        }
        check_extents_contiguous(fs, "after remount");
        CHECK_OK(udf_fs_unmount(fs));
    }
}

/* Two files written block by block in turns: each gets hundreds of extents,
 * more than fit in the file entry (Allocation Extent Descriptors). */
static void fragment_case(const fmt_t *f)
{
    char img[512];
    make_image(img, sizeof(img), "frag", f, 64ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    struct stat a, b;
    CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, "a", S_IFREG | 0644, &a));
    CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, "b", S_IFREG | 0644, &b));
    uint32_t bs = f->bs;
    enum { NB = 1500 };
    uint8_t *blk = malloc(bs);
    for (uint32_t i = 0; i < NB; i++) {
        pattern(blk, bs, i);
        CHECK_OK(udf_fs_write(fs, a.st_ino, blk, bs, (off_t)i * bs));
        pattern(blk, bs, i + 100000);
        CHECK_OK(udf_fs_write(fs, b.st_ino, blk, bs, (off_t)i * bs));
    }
    udf_fs_forget(fs, a.st_ino, 1);
    udf_fs_forget(fs, b.st_ino, 1);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (!fs)
        goto out;
    uint8_t *all = malloc((size_t)NB * bs), *want = malloc(bs);
    ssize_t n = read_file(fs, "a", all, (size_t)NB * bs);
    CHECK(n == (ssize_t)((size_t)NB * bs), "a: %zd", n);
    for (uint32_t i = 0; n > 0 && i < NB; i++) {
        pattern(want, bs, i);
        if (memcmp(all + (size_t)i * bs, want, bs)) {
            CHECK(0, "a block %u differs", i);
            break;
        }
    }
    /* shrink b to a few blocks: its descriptor blocks are released */
    uint64_t ino;
    CHECK_OK(resolve(fs, "b", &ino, NULL));
    struct stat sa = { .st_size = 3 * bs + 5 };
    CHECK_OK(udf_fs_setattr(fs, ino, &sa, UDF_SET_SIZE, NULL));
    done_ino(fs, ino);
    fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (fs) {
        n = read_file(fs, "b", all, (size_t)NB * bs);
        CHECK(n == (ssize_t)(3 * bs + 5), "b after truncate: %zd", n);
        pattern(want, bs, 100003);
        CHECK(n > 0 && !memcmp(all + 3 * bs, want, 5), "b tail differs");
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(all);
    free(want);
out:
    free(blk);
}

static void test_fragment(void)
{
    for (size_t i = 0; i < NFORMATS; i++) {
        note("%s", FORMATS[i].name);
        fragment_case(&FORMATS[i]);
    }
}

/* Sparse files, extending truncates, overwrites in the middle. */
static void test_holes(void)
{
    const fmt_t *f = &FORMATS[2];
    char img[512];
    make_image(img, sizeof(img), "holes", f, 64ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    struct stat st;
    CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, "sparse", S_IFREG | 0644, &st));
    uint64_t ino = st.st_ino;
    unsigned long long fr0 = fs_free(fs);
    CHECK_OK(udf_fs_write(fs, ino, "start", 5, 0));
    CHECK_OK(udf_fs_write(fs, ino, "middle", 6, 5000000));
    CHECK_OK(udf_fs_write(fs, ino, "end", 3, 20000000));
    struct stat sa = { .st_size = 30000000 };
    CHECK_OK(udf_fs_setattr(fs, ino, &sa, UDF_SET_SIZE, NULL));
    CHECK_OK(udf_fs_getattr(fs, ino, &st));
    CHECK(st.st_size == 30000000, "size %lld", (long long)st.st_size);
    CHECK(fr0 - fs_free(fs) <= 4, "sparse file took %llu blocks", fr0 - fs_free(fs));
    udf_fs_forget(fs, ino, 1);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (!fs)
        return;
    uint8_t *b = malloc(30000000);
    ssize_t n = read_file(fs, "sparse", b, 30000000);
    CHECK(n == 30000000, "read %zd", n);
    bool ok = n == 30000000 && !memcmp(b, "start", 5) && !memcmp(b + 5000000, "middle", 6) &&
              !memcmp(b + 20000000, "end", 3);
    for (size_t i = 5; ok && i < 30000000; i++)
        if (b[i] && !(i >= 5000000 && i < 5000006) && !(i >= 20000000 && i < 20000003)) {
            CHECK(0, "byte %zu of a hole is %u", i, b[i]);
            ok = false;
        }
    CHECK(ok, "sparse contents wrong");
    /* fill a hole partially, cut in the middle of a block, extend again */
    CHECK_OK(resolve(fs, "sparse", &ino, NULL));
    CHECK_OK(udf_fs_write(fs, ino, "XYZ", 3, 10000001));
    sa.st_size = 5000003;
    CHECK_OK(udf_fs_setattr(fs, ino, &sa, UDF_SET_SIZE, NULL));
    sa.st_size = 5100000;
    CHECK_OK(udf_fs_setattr(fs, ino, &sa, UDF_SET_SIZE, NULL));
    done_ino(fs, ino);
    fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (fs) {
        n = read_file(fs, "sparse", b, 30000000);
        CHECK(n == 5100000, "read %zd", n);
        CHECK(n > 0 && !memcmp(b + 5000000, "mid", 3) && b[5000003] == 0 && b[5000004] == 0,
              "truncated block not zeroed");
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(b);
}

/* The size set first, then filled in order, as Windows writes: one extent, or
 * few (not one per write), and right after a remount. */
static void test_prealloc(void)
{
    const fmt_t *f = &FORMATS[2];
    enum { N = 6000000, STEP = 65536 };
    char img[512];
    make_image(img, sizeof(img), "prealloc", f, 64ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    uint8_t *d = malloc(N), *b = malloc(N);
    for (size_t i = 0; i < N; i++)
        d[i] = (uint8_t)(i * 7 + i / 4096);
    struct stat st, sa = { .st_size = N };
    CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, "pre", S_IFREG | 0644, &st));
    uint64_t ino = st.st_ino;
    CHECK_OK(udf_fs_setattr(fs, ino, &sa, UDF_SET_SIZE, NULL));
    for (size_t o = 0; o < N; o += STEP)
        CHECK_OK(udf_fs_write(fs, ino, (const char *)d + o, N - o < STEP ? N - o : STEP, o));
    udf_inode_t *in = fs_iget_ino(fs, ino);
    CHECK(in && in->ext.n <= 2, "%u extents for a file written in order", in ? in->ext.n : 0);
    udf_fs_forget(fs, ino, 1);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    if ((fs = mount_fs(img))) {
        CHECK(read_file(fs, "pre", b, N) == N && !memcmp(b, d, N), "contents differ");
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(d);
    free(b);
}

/* rename (files, directories, replacing, across directories), hard links,
 * unlink of an open file, rmdir. */
static void test_namespace(void)
{
    const fmt_t *f = &FORMATS[1];
    char img[512];
    make_image(img, sizeof(img), "names", f, 32ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    unsigned long long fr0 = fs_free(fs);
    CHECK_OK(mkdir_p(fs, "a"));
    CHECK_OK(mkdir_p(fs, "a/b"));
    CHECK_OK(mkdir_p(fs, "c"));
    CHECK_OK(write_file(fs, "a/b/x", "xxxx", 4));
    CHECK_OK(write_file(fs, "c/y", "yy", 2));
    uint64_t a, b, c, ino;
    struct stat st;
    CHECK_OK(resolve(fs, "a", &a, NULL));
    CHECK_OK(resolve(fs, "a/b", &b, NULL));
    CHECK_OK(resolve(fs, "c", &c, NULL));
    /* a directory cannot move inside itself */
    CHECK(udf_fs_rename(fs, UDF_FS_ROOT_INO, "a", b, "a2", 0) == -EINVAL, "rename into own subtree");
    /* move b from a to c; link counts follow */
    CHECK_OK(udf_fs_rename(fs, a, "b", c, "b", 0));
    CHECK_OK(udf_fs_getattr(fs, a, &st));
    CHECK(st.st_nlink == 2, "a nlink %lu", (unsigned long)st.st_nlink);
    CHECK_OK(udf_fs_getattr(fs, c, &st));
    CHECK(st.st_nlink == 3, "c nlink %lu", (unsigned long)st.st_nlink);
    /* replace y with x (file over file) and refuse with NOREPLACE */
    CHECK(udf_fs_rename(fs, b, "x", c, "y", 1) == -EEXIST, "NOREPLACE");
    CHECK_OK(udf_fs_rename(fs, b, "x", c, "y", 0));
    /* hard link and unlink while open */
    CHECK_OK(udf_fs_link(fs, (resolve(fs, "c/y", &ino, NULL), ino), a, "hard", &st));
    CHECK(st.st_nlink == 2, "nlink after link %lu", (unsigned long)st.st_nlink);
    udf_fs_forget(fs, ino, 1);
    CHECK_OK(udf_fs_open(fs, ino, false));
    CHECK_OK(udf_fs_unlink(fs, c, "y"));
    CHECK_OK(udf_fs_unlink(fs, a, "hard"));
    char buf[8];
    CHECK(udf_fs_read(fs, ino, buf, 8, 0) == 4 && !memcmp(buf, "xxxx", 4), "read after unlink");
    CHECK_OK(udf_fs_sync(fs));                  /* a commit while it is unlinked but open */
    CHECK_OK(udf_fs_release(fs, ino));
    udf_fs_forget(fs, ino, 1);
    CHECK(udf_fs_rmdir(fs, UDF_FS_ROOT_INO, "c") == -ENOTEMPTY, "rmdir non-empty");
    CHECK_OK(udf_fs_rmdir(fs, c, "b"));
    done_ino(fs, a);
    done_ino(fs, b);
    done_ino(fs, c);
    CHECK_OK(udf_fs_rmdir(fs, UDF_FS_ROOT_INO, "c"));
    CHECK_OK(udf_fs_rmdir(fs, UDF_FS_ROOT_INO, "a"));
    CHECK(count_dir(fs, "") == 0, "root not empty: %zu", count_dir(fs, ""));
    CHECK_OK(udf_fs_sync(fs));
    CHECK(fs_free(fs) == fr0, "space leak: %llu free, %llu at start", fs_free(fs), fr0);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (fs) {
        CHECK(count_dir(fs, "") == 0, "root not empty after remount");
        CHECK_OK(udf_fs_getattr(fs, UDF_FS_ROOT_INO, &st));
        CHECK(st.st_nlink == 2, "root nlink %lu", (unsigned long)st.st_nlink);
        CHECK_OK(udf_fs_unmount(fs));
    }
}

/* Fill the volume: writes stop with ENOSPC, nothing is corrupted, deleting
 * gives the space back. */
static void test_full(void)
{
    const fmt_t *f = &FORMATS[2];
    char img[512];
    make_image(img, sizeof(img), "full", f, 16ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    unsigned long long fr0 = fs_free(fs);
    uint8_t *buf = malloc(1 << 20);
    pattern(buf, 1 << 20, 7);
    int i, r = 0;
    for (i = 0; i < 100 && !r; i++) {
        char p[32];
        snprintf(p, sizeof(p), "f%d", i);
        r = write_file(fs, p, buf, 1 << 20);
    }
    CHECK(r == -ENOSPC, "filling ended with %d", r);
    note("volume full after %d files", i);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (!fs)
        goto out;
    uint8_t *rb = malloc(1 << 20);
    ssize_t n = read_file(fs, "f0", rb, 1 << 20);
    CHECK(n == 1 << 20 && !memcmp(rb, buf, 1 << 20), "f0 after full: %zd", n);
    free(rb);
    for (int k = 0; k < i; k++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "f%d", k);
        CHECK_OK(udf_fs_unlink(fs, UDF_FS_ROOT_INO, nm));
    }
    CHECK_OK(udf_fs_sync(fs));
    CHECK(fs_free(fs) == fr0, "free %llu after deleting all, %llu at start", fs_free(fs), fr0);
    fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
out:
    free(buf);
}

/* A full volume where a write then fails: the relocation reserve gives the
 * damaged unit's contents somewhere to go, the commit completes, nothing is
 * lost (a 20-year-old DVD-RW filled to the last block lost its last files). */
static void test_full_damage(void)
{
    const fmt_t *f = &FORMATS[2];
    char img[512];
    make_image(img, sizeof(img), "fulldmg", f, 128ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    uint64_t reserve = udf_vol_reserve(fs->vol);
    uint32_t unit = udf_dev_skip_unit(&fs->vol->dev);
    CHECK(reserve >= unit, "reserve %llu blocks, less than one unit (%u)", (unsigned long long)reserve, unit);
    uint8_t *buf = malloc(1 << 20), *rb = malloc(1 << 20);
    int i, r = 0;
    for (i = 0; i < 200 && !r; i++) {
        char p[32];
        snprintf(p, sizeof(p), "f%d", i);
        pattern(buf, 1 << 20, (unsigned)i);
        r = write_file(fs, p, buf, 1 << 20);
    }
    CHECK(r == -ENOSPC, "filling ended with %d", r);
    int last = i - 2;                           /* the last file written whole */
    CHECK(fs_free(fs) >= reserve, "only %llu blocks free when full, reserve %llu", fs_free(fs),
          (unsigned long long)reserve);
    char lp[32];
    snprintf(lp, sizeof(lp), "/f%d", last);
    uint64_t ino, block = 0;
    uint32_t contig;
    CHECK_OK(resolve(fs, lp, &ino, NULL));
    pthread_mutex_lock(&fs->vol->fs_lock);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in && in->ext.n)
        udf_vol_map(fs->vol, in->ext.v[0].loc.pref, in->ext.v[0].loc.lbn, &block, &contig);
    pthread_mutex_unlock(&fs->vol->fs_lock);
    done_ino(fs, ino);
    CHECK(block != 0, "no extent for %s", lp);
    /* a medium error writing the last file, reported as the writer would */
    udf_vol_write_failed_cb(fs->vol, block + 3, 1, -EIO);
    CHECK_OK(write_file(fs, "/nudge", "x", 1));
    int rr = -1;
    for (int k = 0; k < 20 && rr; k++)
        if ((rr = udf_fs_sync(fs)))
            usleep(40000);
    CHECK(rr == 0, "the commit on a full volume never went through (%d)", rr);
    CHECK(udf_dev_in_zone(&fs->vol->dev, block + 3, 1), "the failed block was not set aside");
    for (int k = 0; k <= last; k++) {
        char p[32];
        snprintf(p, sizeof(p), "f%d", k);
        pattern(buf, 1 << 20, (unsigned)k);
        ssize_t n = read_file(fs, p, rb, 1 << 20);
        CHECK(n == 1 << 20 && !memcmp(rb, buf, 1 << 20), "%s differs after the failure on a full volume", p);
    }
    unsigned long long fr = fs_free(fs);
    note("full volume: %d files, reserve %llu blocks, a failure relocated", last + 1, (unsigned long long)reserve);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    free(buf);
    free(rb);
}

/* Random operations against a model kept in RAM, with remounts. */
#define MF 40
typedef struct mfile { bool exists; size_t size; uint8_t *data; } mfile_t;

static int g_op;
static void model_check(udf_fs_t *fs, mfile_t *m, size_t cap)
{
    uint8_t *b = malloc(cap);
    for (int i = 0; i < MF; i++) {
        char p[32];
        snprintf(p, sizeof(p), "d%d/f%d", i % 4, i);
        ssize_t n = read_file(fs, p, b, cap);
        if (!m[i].exists) {
            CHECK(n == -ENOENT, "%s should not exist (%zd)", p, n);
            continue;
        }
        CHECK(n == (ssize_t)m[i].size, "%s size %zd, model %zu", p, n, m[i].size);
        if (n == (ssize_t)m[i].size && memcmp(b, m[i].data, m[i].size)) {
            size_t k = 0;
            while (b[k] == m[i].data[k])
                k++;
            CHECK(0, "%s differs at byte %zu (op %d, size %zu, got %02x want %02x)", p, k, g_op, m[i].size, b[k], m[i].data[k]);
        }
    }
    free(b);
}

/* Random operations against a model, with commits and remounts. */
static void random_run(const char *img, unsigned seed)
{
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    enum { CAP = 3 << 20 };
    mfile_t m[MF] = { { 0 } };
    for (int d = 0; d < 4; d++) {
        char p[16];
        snprintf(p, sizeof(p), "d%d", d);
        CHECK_OK(mkdir_p(fs, p));
    }
    srand(seed);
    uint8_t *buf = malloc(CAP);
    int fails0 = g_failures;
    for (int op = 0; op < 3000 && g_failures == fails0; op++) {
        int i = rand() % MF, kind = rand() % 10;
        g_op = op;
        if (getenv("UDF_TRACE")) fprintf(stderr, "op %d kind %d file %d size %zu\n", op, kind, i, m[i].size);
        char dir[16], name[16];
        snprintf(dir, sizeof(dir), "d%d", i % 4);
        snprintf(name, sizeof(name), "f%d", i);
        uint64_t d;
        resolve(fs, dir, &d, NULL);
        if (kind <= 5) {                    /* write somewhere */
            size_t off = rand() % 3 == 0 ? (size_t)rand() % (CAP / 2) : (m[i].exists ? m[i].size : 0);
            size_t len = (size_t)(rand() % 4 == 0 ? rand() % 300000 : rand() % 5000) + 1;
            if (off + len > CAP)
                len = CAP - off;
            struct stat st;
            int r = udf_fs_mknod(fs, &CTX, d, name, S_IFREG | 0644, &st);
            if (r == -EEXIST)
                r = udf_fs_lookup(fs, d, name, &st);
            CHECK_OK(r);
            if (!m[i].exists) {
                m[i].exists = true;
                m[i].size = 0;
                m[i].data = calloc(1, CAP);
            }
            pattern(buf, len, (uint32_t)op);
            if (getenv("UDF_TRACE")) fprintf(stderr, "   write %zu@%zu\n", len, off);
            ssize_t n = udf_fs_write(fs, st.st_ino, buf, len, (off_t)off);
            CHECK(n == (ssize_t)len, "write %zu@%zu = %zd", len, off, n);
            memcpy(m[i].data + off, buf, len);
            if (off + len > m[i].size)
                m[i].size = off + len;
            udf_fs_forget(fs, st.st_ino, 1);
        } else if (kind <= 7 && m[i].exists) {      /* truncate */
            size_t ns = rand() % 2 ? (size_t)rand() % (m[i].size + 1) : (size_t)rand() % CAP;
            struct stat st, sa = { .st_size = (off_t)ns };
            CHECK_OK(udf_fs_lookup(fs, d, name, &st));
            CHECK_OK(udf_fs_setattr(fs, st.st_ino, &sa, UDF_SET_SIZE, NULL));
            if (ns < m[i].size)
                memset(m[i].data + ns, 0, m[i].size - ns);
            m[i].size = ns;
            udf_fs_forget(fs, st.st_ino, 1);
        } else if (kind == 8 && m[i].exists) {      /* delete */
            CHECK_OK(udf_fs_unlink(fs, d, name));
            free(m[i].data);
            m[i] = (mfile_t){ 0 };
        } else if (kind == 9) {
            if (rand() % 3 == 0) {
                CHECK_OK(udf_fs_sync(fs));     /* on write-once media a commit uses space */
                unsigned long long fr = fs_free(fs);
                done_ino(fs, d);
                d = UDF_FS_ROOT_INO;
                CHECK_OK(udf_fs_unmount(fs));
                check_closed(img, fr);
                fs = mount_fs(img);
                if (!fs)
                    break;
                model_check(fs, m, CAP);
            } else {
                CHECK_OK(udf_fs_sync(fs));
            }
        }
        done_ino(fs, d);
    }
    if (fs) {
        model_check(fs, m, CAP);
        CHECK_OK(udf_fs_sync(fs));     /* on write-once media a commit uses space */
                unsigned long long fr = fs_free(fs);
        CHECK_OK(udf_fs_unmount(fs));
        check_closed(img, fr);
        fs = mount_fs(img);
        if (fs) {
            model_check(fs, m, CAP);
            CHECK_OK(udf_fs_unmount(fs));
        }
    }
    for (int i = 0; i < MF; i++)
        free(m[i].data);
    free(buf);
}

static void test_random(void)
{
    for (size_t fi = 0; fi < NFORMATS; fi++) {
        const fmt_t *f = &FORMATS[fi];
        note("%s", f->name);
        char img[512];
        make_image(img, sizeof(img), "random", f, 96ull << 20);
        random_run(img, 1234 + (unsigned)fi);
    }
    /* write-once (VAT) volumes, as mkudffs makes them for BD-R: the device
     * refuses any rewrite of a committed block, so a copy-on-write mistake
     * fails the test */
    g_free_slack = 64 + 262144 / 512 + 262144 / 8 / 64;     /* append_reserve, generously */
    static const char *const vat_revs[] = { "2.50", "2.60" };
    for (size_t k = 0; k < 2; k++) {
        note("vat%s", vat_revs[k]);
        char img[512], cmd[800];
        snprintf(img, sizeof(img), "%s/fs-random-vat%s.img", g_workdir, vat_revs[k]);
        unlink(img);
        snprintf(cmd, sizeof(cmd), "/usr/sbin/mkudffs --media-type=bdr --udfrev=%s --new-file '%s' 262144 "
                 ">/dev/null 2>&1", vat_revs[k], img);
        CHECK(system(cmd) == 0, "mkudffs failed");
        random_run(img, 777 + (unsigned)k);
    }
    /* and as mkudf26 --write-once makes them */
    static const uint16_t wo_revs[] = { 0x0201, 0x0250, 0x0260 };
    for (size_t k = 0; k < 3; k++) {
        note("wo%x", wo_revs[k]);
        char img[512];
        snprintf(img, sizeof(img), "%s/fs-random-wo%x.img", g_workdir, wo_revs[k]);
        unlink(img);
        udf_mkfs_opts_t mo = { .udf_rev = wo_revs[k], .block_size = 2048, .blocks = 262144, .create = true,
                               .write_once = true, .uid = UINT32_MAX, .gid = UINT32_MAX, .label = "wo test" };
        CHECK_OK(udf_mkfs(img, &mo, NULL));
        random_run(img, 999 + (unsigned)k);
    }
    /* again leaving a linking block's room after every commit (a DVD-R) */
    note("wo-link");
    {
        char img[512];
        snprintf(img, sizeof(img), "%s/fs-random-wo-link.img", g_workdir);
        unlink(img);
        udf_mkfs_opts_t mo = { .udf_rev = 0x0260, .block_size = 2048, .blocks = 262144, .create = true,
                               .write_once = true, .uid = UINT32_MAX, .gid = UINT32_MAX, .label = "wo link" };
        CHECK_OK(udf_mkfs(img, &mo, NULL));
        udf_dev_test_link_gap = 16;
        random_run(img, 1999);
        udf_dev_test_link_gap = 0;
    }
    g_free_slack = 0;
}

/* A volume made by mkudffs (2.01) and the Windows-written 2.50 reference:
 * read every file, add some, check with udfinfo. */
/* A write fails inside a file's blocks: its skip unit is discarded, the
 * file contents in it (pending in RAM, or already on the medium) move out,
 * the commit goes through, and the zone is recorded. */
static void relocate_case(const fmt_t *f, bool at_start, bool lose)
{
    char img[512];
    make_image(img, sizeof(img), "relocate", f, 64ull << 20);
    g_retry_ms = 50;
    udf_fs_t *fs = mount_fs(img);
    if (!fs) {
        g_retry_ms = 0;
        return;
    }
    size_t na = 1536 * 1024 + 4096, nb = 8u << 20;
    uint8_t *a = malloc(na), *b = malloc(nb), *r = malloc(nb);
    pattern(a, na, 11);
    pattern(b, nb, 22);
    CHECK_OK(write_file(fs, "/a", a, na));
    CHECK_OK(udf_fs_sync(fs));
    if (lose) {                             /* /a only on the medium, not in the read cache */
        CHECK_OK(udf_fs_unmount(fs));
        if (!(fs = mount_fs(img))) {
            g_retry_ms = 0;
            free(a), free(b), free(r);
            return;
        }
    }
    CHECK_OK(write_file(fs, "/b", b, nb));

    /* where b's contents went */
    uint64_t ino, block = 0;
    uint32_t contig;
    CHECK_OK(resolve(fs, "/b", &ino, NULL));
    pthread_mutex_lock(&fs->vol->fs_lock);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in && in->ext.n)
        udf_vol_map(fs->vol, in->ext.v[0].loc.pref, in->ext.v[0].loc.lbn, &block, &contig);
    pthread_mutex_unlock(&fs->vol->fs_lock);
    done_ino(fs, ino);
    CHECK(block != 0, "no extent for /b");
    uint64_t bad = block + (at_start ? 3 : (2u << 20) / f->bs);
    CHECK_OK(udf_dev_add_fault(&fs->vol->dev, bad, 1, 0, 1, UDF_FAULT_WRITE));
    /* lose: the block of /a just before /b (on the medium, same unit) no longer reads */
    size_t lost_at = na - (na % f->bs ? na % f->bs : f->bs);
    if (lose) {
        CHECK_OK(udf_dev_add_fault(&fs->vol->dev, block - 1, 1, 0, 1, UDF_FAULT_READ));
        memset(a + lost_at, 0, na - lost_at);
    }

    int rr = -1;
    for (int i = 0; i < 40 && rr; i++)
        if ((rr = udf_fs_sync(fs)))
            usleep(60000);                  /* past the back-off: the retry moves the data */
    CHECK(rr == 0, "the commit never went through around the damaged area (%d)", rr);
    CHECK(fs->vol->dev.nzones == 1, "%u zones, want 1", fs->vol->dev.nzones);
    CHECK(fs->vol->dev.nzones && udf_dev_in_zone(&fs->vol->dev, bad, 1), "the failing block is not in the zone");
    CHECK(read_file(fs, "/b", r, nb) == (ssize_t)nb && !memcmp(r, b, nb), "/b differs after moving");
    CHECK(read_file(fs, "/a", r, nb) == (ssize_t)na && !memcmp(r, a, na), "/a differs after moving");
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    g_retry_ms = 0;
    check_closed(img, fr);

    fs = mount_fs(img);
    if (fs) {
        CHECK(fs->vol->dev.nzones == 1, "%u zones after remount, want 1", fs->vol->dev.nzones);
        CHECK(read_file(fs, "/b", r, nb) == (ssize_t)nb && !memcmp(r, b, nb), "/b differs after remount");
        CHECK(read_file(fs, "/a", r, nb) == (ssize_t)na && !memcmp(r, a, na), "/a differs after remount");
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(a), free(b), free(r);
    note("%s %s: moved and recorded", f->name, lose ? "unreadable block" : at_start ? "file boundary" : "inside a file");
}

/* A scratch: writes fail in every skip unit over a long run. The areas set
 * aside grow (1, 2, 4, 8 units, three of each) so the run is passed in few
 * attempts, every failing block ends up set aside, the file reads back. */
static void scratch_case(const fmt_t *f)
{
    char img[512];
    make_image(img, sizeof(img), "scratch", f, 128ull << 20);
    g_retry_ms = 30;
    udf_fs_t *fs = mount_fs(img);
    if (!fs) {
        g_retry_ms = 0;
        return;
    }
    size_t nb = 40u << 20;
    uint8_t *b = malloc(nb), *r = malloc(nb);
    pattern(b, nb, 33);
    CHECK_OK(write_file(fs, "/big", b, nb));
    uint64_t ino, block = 0;
    uint32_t contig;
    CHECK_OK(resolve(fs, "/big", &ino, NULL));
    pthread_mutex_lock(&fs->vol->fs_lock);
    udf_inode_t *in = fs_iget_ino(fs, ino);
    if (in && in->ext.n)
        udf_vol_map(fs->vol, in->ext.v[0].loc.pref, in->ext.v[0].loc.lbn, &block, &contig);
    pthread_mutex_unlock(&fs->vol->fs_lock);
    done_ino(fs, ino);
    CHECK(block != 0, "no extent for /big");
    uint32_t unit = udf_dev_skip_unit(&fs->vol->dev), runs = 16;
    uint64_t first = udf_dev_unit_start(&fs->vol->dev, block + (4u << 20) / f->bs) + 7;
    /* one failing block in each of 16 consecutive units */
    CHECK_OK(udf_dev_add_fault(&fs->vol->dev, first, 1, unit, runs, UDF_FAULT_WRITE));

    int rr = -1, attempts = 0;
    for (int i = 0; i < 80 && rr; i++, attempts++)
        if ((rr = udf_fs_sync(fs)))
            usleep(40000);
    CHECK(rr == 0, "the commit never went through the scratch (%d)", rr);
    CHECK(attempts <= 11, "%d attempts to pass 16 damaged units (growing areas should need about 9)", attempts);
    uint64_t set = udf_dev_zone_blocks(&fs->vol->dev);
    for (uint32_t k = 0; k < runs; k++)
        CHECK(udf_dev_in_zone(&fs->vol->dev, first + (uint64_t)k * unit, 1), "failing block of unit %u not set aside", k);
    CHECK(set <= (uint64_t)(runs + 8) * unit, "%llu blocks set aside for %u damaged units", (unsigned long long)set, runs);
    uint64_t u0 = udf_dev_unit_start(&fs->vol->dev, first);
    CHECK(udf_dev_in_zone(&fs->vol->dev, u0 - unit, (uint32_t)unit) && fs->vol->zchain_start <= u0 - unit,
          "the unit before the first failure was not taken with the new run");
    CHECK(read_file(fs, "/big", r, nb) == (ssize_t)nb && !memcmp(r, b, nb), "/big differs after the scratch");

    /* the same damage extends below the run (a sticker): a failure a few
     * units before it belongs to the run, which grows down, gap included */
    uint64_t zs = fs->vol->zchain_start, ze = fs->vol->zchain_end;
    uint64_t low = zs >= 2ull * unit ? zs - 2ull * unit + 5 : 0;      /* one unit of gap */
    int back = -1;
    CHECK(low > block, "the failure below the run would land before /big: the test needs more room");
    if (low > block) {
        /* data is never rewritten in place, so the failure is reported as
         * the writer would (a block of /big below the run, its data moved) */
        udf_vol_write_failed_cb(fs->vol, low, 1, -EIO);
        CHECK_OK(write_file(fs, "/nudge", "x", 1));
        rr = -1;
        for (back = 0; back < 20 && rr; back++)
            if ((rr = udf_fs_sync(fs)))
                usleep(40000);
        CHECK(rr == 0, "the commit never went through the damage below the run (%d)", rr);
        CHECK(udf_dev_in_zone(&fs->vol->dev, low, 1), "failing block below the run not set aside");
        CHECK(fs->vol->zchain_start <= udf_dev_unit_start(&fs->vol->dev, low) && fs->vol->zchain_end == ze,
              "the run did not grow down to the failure: %llu-%llu, was %llu-%llu",
              (unsigned long long)fs->vol->zchain_start, (unsigned long long)fs->vol->zchain_end,
              (unsigned long long)zs, (unsigned long long)ze);
        for (uint64_t x = udf_dev_unit_start(&fs->vol->dev, low); x < zs; x += unit)
            CHECK(udf_dev_in_zone(&fs->vol->dev, x, 1), "gap unit at %llu between the failure and the run not set aside",
                  (unsigned long long)x);
        CHECK(read_file(fs, "/big", r, nb) == (ssize_t)nb && !memcmp(r, b, nb), "/big differs after the damage below");
        set = udf_dev_zone_blocks(&fs->vol->dev);
    }
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    g_retry_ms = 0;
    check_closed(img, fr);
    fs = mount_fs(img);
    if (fs) {
        CHECK(read_file(fs, "/big", r, nb) == (ssize_t)nb && !memcmp(r, b, nb), "/big differs after remount");
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(b), free(r);
    note("%s scratch: %d attempts, %llu units set aside for %u damaged; below the run: %d attempts", f->name,
         attempts, (unsigned long long)(set / unit), runs, back);
}

static void test_relocate(void)
{
    scratch_case(&FORMATS[2]);
    scratch_case(&FORMATS[0]);
    relocate_case(&FORMATS[0], false, false);   /* 2.01: file entries share the area, keep clear of them */
    relocate_case(&FORMATS[2], false, false);
    relocate_case(&FORMATS[2], true, false);    /* the unit also holds the end of /a, on the medium */
    relocate_case(&FORMATS[2], true, true);     /* ... and its last block cannot be read: zeros */
}

static void test_foreign(void)
{
    char img[512];
    snprintf(img, sizeof(img), "%s/fs-foreign-mkudffs.img", g_workdir);
    unlink(img);
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "/usr/sbin/mkudffs --media-type=hd --udfrev=2.01 --blocksize=2048 "
             "--new-file '%s' 16384 >/dev/null 2>&1", img);
    CHECK(system(cmd) == 0, "mkudffs failed");
    udf_fs_t *fs = mount_fs(img);
    if (fs) {
        CHECK_OK(mkdir_p(fs, "from-us"));
        CHECK_OK(write_file(fs, "from-us/hello", "hello", 5));
        unsigned long long fr = fs_free(fs);
        CHECK_OK(udf_fs_unmount(fs));
        check_closed(img, fr);
    }
    const char *win = "tests/fixtures/images/win250-populated.img";
    if (access(win, R_OK)) {
        note("skip Windows image (not present)");
        return;
    }
    snprintf(img, sizeof(img), "%s/fs-foreign-win250.img", g_workdir);
    snprintf(cmd, sizeof(cmd), "cp --sparse=always '%s' '%s'", win, img);
    CHECK(system(cmd) == 0, "copy failed");
    fs = mount_fs(img);
    if (!fs)
        return;
    note("Windows image: %zu entries in the root", count_dir(fs, ""));
    CHECK(count_dir(fs, "") > 0, "empty root");
    uint8_t *b = malloc(1 << 20);
    for (int i = 0; i < 200; i++) {
        char p[64];
        snprintf(p, sizeof(p), "added-by-linux/file-%03d", i);
        if (i == 0)
            CHECK_OK(mkdir_p(fs, "added-by-linux"));
        pattern(b, (size_t)i * 977, (uint32_t)i);
        CHECK_OK(write_file(fs, p, b, (size_t)i * 977));
    }
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
    fs = mount_fs(img);
    if (fs) {
        CHECK(count_dir(fs, "added-by-linux") == 200, "added dir has %zu", count_dir(fs, "added-by-linux"));
        uint8_t *w = malloc(1 << 20);
        ssize_t n = read_file(fs, "added-by-linux/file-150", b, 1 << 20);
        pattern(w, 150 * 977, 150);
        CHECK(n == 150 * 977 && !memcmp(b, w, (size_t)n), "file-150: %zd", n);
        free(w);
        CHECK_OK(udf_fs_unmount(fs));
    }
    free(b);
}

/* udf26top asks from its own thread at any moment, also while the volume
 * is closed and after. */
typedef struct { udf_fs_t *fs; atomic_bool stop; atomic_uint answers, empty; atomic_bool over; } mon_t;

static void *mon_main(void *arg)
{
    mon_t *m = arg;
    char b[8192];
    while (!atomic_load(&m->stop)) {
        udf_fs_monitor(m->fs, b, sizeof(b));
        atomic_fetch_add(b[0] ? &m->answers : &m->empty, 1);
        unsigned long long fz = 0, wr = 0;
        char *p = strstr(b, "\nfrozen_blocks "), *q = strstr(b, "\nfrozen_written ");
        if (p && q && sscanf(p, " frozen_blocks %llu", &fz) == 1 && sscanf(q, " frozen_written %llu", &wr) == 1 && wr > fz)
            atomic_store(&m->over, true);
    }
    return NULL;
}

static void test_monitor(void)
{
    char img[512];
    make_image(img, sizeof(img), "monitor", &FORMATS[2], 64ull << 20);
    uint8_t *d = malloc(8 << 20);
    pattern(d, 8 << 20, 5);
    for (int round = 0; round < 5; round++) {
        udf_fs_t *fs = mount_fs(img);
        if (!fs)
            break;
        mon_t m = { .fs = fs };
        pthread_t t;
        CHECK(pthread_create(&t, NULL, mon_main, &m) == 0, "thread");
        struct stat st;
        char name[16];
        snprintf(name, sizeof(name), "f%d", round);
        CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, name, S_IFREG | 0644, &st));
        CHECK(udf_fs_write(fs, st.st_ino, d, 8 << 20, 0) == 8 << 20, "write");
        udf_fs_forget(fs, st.st_ino, 1);
        CHECK_OK(udf_fs_unmount(fs));
        unsigned e0 = atomic_load(&m.empty);
        for (int i = 0; i < 2000 && atomic_load(&m.empty) < e0 + 3; i++)
            usleep(1000);                   /* it still asks: nothing to tell */
        atomic_store(&m.stop, true);
        pthread_join(t, NULL);
        CHECK(atomic_load(&m.answers) > 0, "the monitor never answered");
        CHECK(atomic_load(&m.empty) > e0, "the monitor answers about a mount that ended");
        CHECK(!atomic_load(&m.over), "more written than there was to write");
    }
    free(d);
}

/* Idle close: once nothing was written for close_idle_ms after a commit,
 * the volume on the medium says closed (a medium pulled out without
 * unmounting needs no repair), with the free count of a real unmount; the
 * next change marks it open again before anything else is written. */
static void test_idle_close(void)
{
    char img[512], integ[32];
    make_image(img, sizeof(img), "idleclose", &FORMATS[2], 64ull << 20);
    udf_fs_t *fs = mount_fs(img);
    if (!fs)
        return;
    uint8_t *d = malloc(1 << 20);
    pattern(d, 1 << 20, 7);
    for (int round = 0; round < 3; round++) {
        struct stat st;
        char name[16];
        snprintf(name, sizeof(name), "f%d", round);
        CHECK_OK(udf_fs_mknod(fs, &CTX, UDF_FS_ROOT_INO, name, S_IFREG | 0644, &st));
        CHECK(udf_fs_write(fs, st.st_ino, d, 1 << 20, 0) == 1 << 20, "write");
        udf_fs_forget(fs, st.st_ino, 1);
        CHECK_OK(udf_fs_sync(fs));
        udfinfo_free(img, integ, sizeof(integ));
        CHECK(!strcmp(integ, "opened"), "round %d: integrity '%s' right after a commit", round, integ);
        unsigned long long fr = fs_free(fs);
        long long fb = -1;
        for (int i = 0; i < 100; i++) {         /* close_idle_ms (300) and its commit */
            usleep(50000);
            fb = udfinfo_free(img, integ, sizeof(integ));
            if (!strcmp(integ, "closed"))
                break;
        }
        CHECK(!strcmp(integ, "closed"), "round %d: integrity '%s' after being idle", round, integ);
        CHECK(fb >= 0 && (unsigned long long)fb >= fr && (unsigned long long)fb - fr <= g_free_slack,
              "round %d: free blocks %lld on the medium, %llu mounted", round, fb, fr);
    }
    free(d);
    unsigned long long fr = fs_free(fs);
    CHECK_OK(udf_fs_unmount(fs));
    check_closed(img, fr);
}

/* ------------------------------------------------------------------------- */

static const struct { const char *name; void (*fn)(void); } tests[] = {
    { "basic",     test_basic },
    { "bigdir",    test_bigdir },
    { "fragment",  test_fragment },
    { "meta_extents", test_meta_extents },
    { "holes",     test_holes },
    { "prealloc",  test_prealloc },
    { "namespace", test_namespace },
    { "full",      test_full },
    { "fulldmg",   test_full_damage },
    { "random",    test_random },
    { "foreign",   test_foreign },
    { "relocate",  test_relocate },
    { "monitor",   test_monitor },
    { "idleclose", test_idle_close },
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
    printf("test_fs: %d test(s), %d failure(s)\n", ran, g_failures);
    return g_failures ? 1 : 0;
}
