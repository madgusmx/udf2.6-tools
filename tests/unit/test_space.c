/*
 * test_space.c - Unit tests for space allocation, bitmap write-back and the
 * integrity descriptor (src/core/space.c on top of the volume layer)
 *
 * Works on image files made by mkudffs (and, if present, the Windows UDF 2.50
 * reference image) under the work directory; nothing is mounted. Results are
 * checked by remounting and, independently, with udfinfo (udftools).
 *
 * Usage: test_space [workdir] [test-name...]
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "udf_mkfs.h"
#include "udf_vol.h"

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
        int r_ = (expr);                                                    \
        CHECK(r_ == 0, "%s returned %d (%s)", #expr, r_, strerror(-r_));    \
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

static int run(const char *fmt, ...)
{
    char cmd[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    return system(cmd);
}

/* A fresh UDF 2.01 image (2048-byte blocks) made by mkudffs. */
static void make_image(char *path, size_t n, const char *name, unsigned blocks)
{
    snprintf(path, n, "%s/space-%s.img", g_workdir, name);
    unlink(path);
    int r = run("/usr/sbin/mkudffs --media-type=hd --udfrev=2.01 --blocksize=2048 --new-file '%s' %u"
                " >/dev/null 2>&1", path, blocks);
    CHECK(r == 0, "mkudffs failed for %s", path);
}

/* Commits only happen when the test asks (sync / unmount). */
static udf_bc_config_t quiet_cache(void)
{
    udf_bc_config_t c;
    udf_bc_default_config(&c);
    c.idle_ms = 3600000;
    c.max_age_ms = 3600000;
    return c;
}

static udf_vol_t *mount_rw(const char *path, bool force)
{
    udf_bc_config_t c = quiet_cache();
    udf_vol_options_t o = { .read_only = false, .force = force, .cache = &c };
    udf_vol_t *v = NULL;
    int r = udf_vol_open(path, &o, &v);
    CHECK(r == 0, "udf_vol_open(%s) = %d (%s)", path, r, strerror(-r));
    return r == 0 ? v : NULL;
}

/* udfinfo's view of an image: freeblocks and integrity. */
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

static int alloc(udf_vol_t *v, udf_space_t sp, uint32_t want, uint32_t goal, uint32_t *lbn, uint32_t *got)
{
    pthread_mutex_lock(&v->fs_lock);
    int r = udf_vol_alloc(v, sp, want, goal, lbn, got);
    pthread_mutex_unlock(&v->fs_lock);
    return r;
}

static int vfree(udf_vol_t *v, udf_space_t sp, uint32_t lbn, uint32_t count)
{
    pthread_mutex_lock(&v->fs_lock);
    int r = udf_vol_free(v, sp, lbn, count);
    pthread_mutex_unlock(&v->fs_lock);
    return r;
}

static int file_cmp(const char *a, const char *b)
{
    return run("cmp -s '%s' '%s'", a, b);
}

/* ------------------------------------------------------------------------- */

/* Allocation takes free blocks, contiguously, and never hands one out twice. */
static void test_alloc_basic(void)
{
    char img[512];
    make_image(img, sizeof(img), "basic", 65536);
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->rw, "volume should be writable");
    uint32_t free0 = v->phys_bm.nfree, lbn, got, lbn2, got2;
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 1000, UINT32_MAX, &lbn, &got));
    CHECK(got == 1000, "got %u of 1000 contiguous blocks on an empty volume", got);
    CHECK(v->phys_bm.nfree == free0 - got, "nfree %u, expected %u", v->phys_bm.nfree, free0 - got);
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 10, lbn, &lbn2, &got2));     /* goal inside the busy run */
    CHECK(lbn2 >= lbn + got || lbn2 + got2 <= lbn, "allocated %u+%u overlaps %u+%u", lbn2, got2, lbn, got);
    CHECK(alloc(v, UDF_SPACE_DATA, 0, UINT32_MAX, &lbn2, &got2) == -EINVAL, "want=0 accepted");
    uint32_t got2_freed = got2;
    CHECK(vfree(v, UDF_SPACE_DATA, lbn2, got2) == 0, "free");
    CHECK(vfree(v, UDF_SPACE_DATA, lbn2, got2) == -EINVAL, "double free not detected");
    CHECK(vfree(v, UDF_SPACE_DATA, v->phys_bm.nbits - 1, 2) == -EINVAL, "free beyond the bitmap accepted");

    /* Exhaust the volume: allocation must end in ENOSPC, never overlap */
    uint64_t total = 0;
    int r;
    while ((r = alloc(v, UDF_SPACE_DATA, 4096, UINT32_MAX, &lbn2, &got2)) == 0)
        total += got2;
    CHECK(r == -ENOSPC, "exhaustion ended with %d", r);
    /* the 10 blocks freed above are free on the medium but not allocatable yet */
    CHECK(v->phys_bm.nfree == got2_freed, "nfree %u after exhaustion, expected %u", v->phys_bm.nfree, got2_freed);
    note("allocated %llu more blocks until ENOSPC", (unsigned long long)total);
    CHECK_OK(udf_vol_close(v));
}

/* Freed blocks are not reused until the commit that frees them is on the medium. */
static void test_reuse_after_commit(void)
{
    char img[512];
    make_image(img, sizeof(img), "reuse", 65536);
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    uint32_t lbn, got, l2, g2;
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 64, 5000, &lbn, &got));
    CHECK(lbn == 5000 && got == 64, "got %u+%u, expected 5000+64", lbn, got);
    CHECK_OK(udf_bc_sync(v->bc));                 /* the allocation is on the medium */
    CHECK_OK(vfree(v, UDF_SPACE_DATA, lbn, got));
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 64, 5000, &l2, &g2));
    CHECK(l2 >= 5064 || l2 + g2 <= 5000, "freed blocks reused before commit: %u+%u", l2, g2);
    CHECK_OK(vfree(v, UDF_SPACE_DATA, l2, g2));
    CHECK_OK(udf_bc_sync(v->bc));                 /* now both frees are committed */
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 64, 5000, &l2, &g2));
    CHECK(l2 == 5000 && g2 == 64, "after commit expected 5000+64, got %u+%u", l2, g2);
    CHECK(v->npending == 0, "%zu frees still pending", v->npending);
    CHECK_OK(udf_vol_close(v));
}

/* Changes reach the medium: remount and udfinfo both see the new free count,
 * and the volume is closed at unmount. */
static void test_persist(void)
{
    char img[512];
    make_image(img, sizeof(img), "persist", 65536);
    long long fb0, fb1;
    char integ[32];
    CHECK(udfinfo(img, &fb0, integ, sizeof(integ)) == 0, "udfinfo failed");

    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    uint32_t lbn, got, total = 0;
    for (uint32_t goal = 1000; goal < 60000; goal += 7919) {   /* scattered: many bitmap blocks */
        CHECK_OK(alloc(v, UDF_SPACE_DATA, 333, goal, &lbn, &got));
        total += got;
    }
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 50, 30000, &lbn, &got));
    CHECK_OK(vfree(v, UDF_SPACE_DATA, lbn + 10, 20));         /* free part of a run */
    total += got - 20;
    uint32_t files = v->num_files;
    CHECK_OK(udf_vol_close(v));

    CHECK(udfinfo(img, &fb1, integ, sizeof(integ)) == 0, "udfinfo failed");
    CHECK(fb1 == fb0 - total, "udfinfo freeblocks %lld, expected %lld", fb1, fb0 - (long long)total);
    CHECK(!strcmp(integ, "closed"), "udfinfo integrity=%s", integ);
    note("udfinfo: freeblocks %lld -> %lld, integrity %s", fb0, fb1, integ);

    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->phys_bm.nfree == fb1, "remount nfree %u, udfinfo %lld", v->phys_bm.nfree, fb1);
    CHECK(!v->lvid_open && v->rw, "remount: open=%d rw=%d", v->lvid_open, v->rw);
    CHECK(v->num_files == files, "file count changed %u -> %u", files, v->num_files);
    /* the freed sub-range is free on the medium, the rest of that run is not */
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 30, lbn + 10, &lbn, &got));
    CHECK(got == 20, "expected exactly the 20 freed blocks, got %u", got);
    CHECK_OK(udf_vol_close(v));
}

/* A mount that changes nothing writes nothing. */
static void test_no_change_no_write(void)
{
    char img[512], ref[600];
    make_image(img, sizeof(img), "nochange", 16384);
    snprintf(ref, sizeof(ref), "%s.orig", img);
    CHECK(run("cp '%s' '%s'", img, ref) == 0, "cp");
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    CHECK_OK(udf_bc_sync(v->bc));
    CHECK_OK(udf_vol_close(v));
    CHECK(file_cmp(img, ref) == 0, "image changed by a mount without changes");
    unlink(ref);
}

/* The LVID is open on the medium while changes are pending, closed after
 * unmount; a volume left open (crash) mounts read-only unless forced. */
static void test_crash_open_lvid(void)
{
    char img[512], crash[600];
    make_image(img, sizeof(img), "crash", 65536);
    snprintf(crash, sizeof(crash), "%s.crashed", img);
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    uint32_t lbn, got;
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 100, UINT32_MAX, &lbn, &got));
    CHECK_OK(udf_bc_sync(v->bc));
    /* "power cut": copy the medium as it is now, with the volume still mounted */
    CHECK(run("cp '%s' '%s'", img, crash) == 0, "cp");
    CHECK_OK(udf_vol_close(v));

    long long fb;
    char integ[32];
    CHECK(udfinfo(crash, &fb, integ, sizeof(integ)) == 0, "udfinfo failed");
    CHECK(!strcmp(integ, "opened"), "crashed copy integrity=%s, expected opened", integ);
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0, "udfinfo failed");
    CHECK(!strcmp(integ, "closed"), "unmounted image integrity=%s", integ);

    v = mount_rw(crash, false);
    if (v) {
        CHECK(v->lvid_open && !v->rw, "crashed copy: open=%d rw=%d (expected read-only)", v->lvid_open, v->rw);
        CHECK(alloc(v, UDF_SPACE_DATA, 1, UINT32_MAX, &lbn, &got) == -EROFS, "allocation on read-only volume");
        CHECK_OK(udf_vol_close(v));
    }
    CHECK(udfinfo(crash, &fb, integ, sizeof(integ)) == 0 && !strcmp(integ, "opened"),
          "read-only mount changed the crashed copy (integrity=%s)", integ);

    v = mount_rw(crash, true);
    if (v) {
        CHECK(v->rw, "forced mount should be writable");
        CHECK_OK(udf_vol_close(v));
    }
    CHECK(udfinfo(crash, &fb, integ, sizeof(integ)) == 0, "udfinfo failed");
    CHECK(!strcmp(integ, "closed"), "forced mount did not close the volume (integrity=%s)", integ);
    unlink(crash);
}

/* Unique IDs skip the reserved range and persist in the LVID. */
static void test_unique_id(void)
{
    char img[512];
    make_image(img, sizeof(img), "uid", 16384);
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    pthread_mutex_lock(&v->fs_lock);
    uint64_t a = udf_vol_new_unique_id(v), b = udf_vol_new_unique_id(v);
    v->next_unique_id = 0x100000000ull;               /* low 32 bits wrap: 0..15 reserved */
    uint64_t c = udf_vol_new_unique_id(v);
    pthread_mutex_unlock(&v->fs_lock);
    CHECK(a >= 16 && b == a + 1, "ids %llu %llu", (unsigned long long)a, (unsigned long long)b);
    CHECK(c == 0x100000010ull, "id after wrap %#llx", (unsigned long long)c);
    CHECK_OK(udf_vol_close(v));
    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->next_unique_id == c + 1, "next unique id %#llx after remount, expected %#llx",
          (unsigned long long)v->next_unique_id, (unsigned long long)(c + 1));
    CHECK_OK(udf_vol_close(v));
}

/* Metadata partition (UDF 2.50, Windows-formatted): allocations in the
 * metadata space go to the metadata bitmap file and persist. */
static void test_metadata_space(void)
{
    const char *src = "tests/fixtures/images/win250-empty.img";
    char img[512];
    if (access(src, R_OK) != 0) {
        note("SKIP: %s not present (tools/vm/win-make-refs.sh)", src);
        return;
    }
    snprintf(img, sizeof(img), "%s/space-win250.img", g_workdir);
    CHECK(run("cp --reflink=auto --sparse=always '%s' '%s'", src, img) == 0, "cp");
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->rw && v->meta_bm.avail, "metadata bitmap should be writable");
    uint32_t mfree = v->meta_bm.nfree, pfree = v->phys_bm.nfree, lbn, got;
    CHECK(udf_vol_space_pref(v, UDF_SPACE_META) == (uint16_t)v->meta_pref, "meta pref");
    CHECK_OK(alloc(v, UDF_SPACE_META, 40, UINT32_MAX, &lbn, &got));
    CHECK(got == 40, "got %u metadata blocks", got);
    CHECK(v->phys_bm.nfree == pfree, "metadata allocation touched the physical bitmap");
    CHECK_OK(udf_vol_close(v));
    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->meta_bm.nfree == mfree - 40, "metadata nfree %u after remount, expected %u",
          v->meta_bm.nfree, mfree - 40);
    CHECK(v->phys_bm.nfree == pfree, "physical nfree %u, expected %u", v->phys_bm.nfree, pfree);
    CHECK_OK(udf_vol_close(v));
    long long fb;
    char integ[32];
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0 && !strcmp(integ, "closed"),
          "udfinfo integrity=%s", integ);
    unlink(img);
}

/* Rewrite a populated Windows volume through our code (allocate and free in
 * both spaces across commits, new unique IDs) and keep the result as
 * space-win250-roundtrip.img: tools/vm/win-check-image.sh then has Windows
 * chkdsk it and compare every file hash. Here: the free counts come back. */
static void test_win_roundtrip(void)
{
    const char *src = "tests/fixtures/images/win250-populated.img";
    char img[512];
    if (access(src, R_OK) != 0) {
        note("SKIP: %s not present (tools/vm/win-make-refs.sh)", src);
        return;
    }
    snprintf(img, sizeof(img), "%s/space-win250-roundtrip.img", g_workdir);
    CHECK(run("cp --reflink=auto --sparse=always '%s' '%s'", src, img) == 0, "cp");
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    uint32_t pfree = v->phys_bm.nfree, mfree = v->meta_bm.nfree, dl, dg, ml, mg;
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 5000, UINT32_MAX, &dl, &dg));
    CHECK_OK(alloc(v, UDF_SPACE_META, 30, UINT32_MAX, &ml, &mg));
    pthread_mutex_lock(&v->fs_lock);
    udf_vol_new_unique_id(v);
    pthread_mutex_unlock(&v->fs_lock);
    CHECK_OK(udf_bc_sync(v->bc));
    CHECK_OK(vfree(v, UDF_SPACE_DATA, dl, dg));
    CHECK_OK(vfree(v, UDF_SPACE_META, ml, mg));
    CHECK_OK(udf_vol_close(v));
    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->phys_bm.nfree == pfree && v->meta_bm.nfree == mfree, "free counts %u/%u, expected %u/%u",
          v->phys_bm.nfree, v->meta_bm.nfree, pfree, mfree);
    CHECK_OK(udf_vol_close(v));
    note("kept %s for tools/vm/win-check-image.sh", img);
}

/* The metadata partition grows on demand: from 32 blocks with the bitmap
 * embedded in its file entry (as Windows writes it) to thousands of blocks
 * with the bitmap in its own extent; with and without a duplicate mirror. */
static void grow_case(const char *name, bool dup)
{
    char img[512];
    snprintf(img, sizeof(img), "%s/space-%s.img", g_workdir, name);
    unlink(img);
    udf_mkfs_opts_t mo = { .udf_rev = 0x0250, .block_size = 512, .blocks = 262144, .create = true,
                           .meta_blocks = 32, .dup_metadata = dup, .uid = UINT32_MAX, .gid = UINT32_MAX };
    CHECK_OK(udf_mkfs(img, &mo, NULL));
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->meta_bm.embedded, "fresh metadata bitmap should be embedded");
    uint32_t pfree0 = v->phys_bm.nfree, total = 0, lbn, got, first_ext = v->pmaps[v->meta_pref].meta.n;
    for (int i = 0; i < 6000; i++) {
        int r = alloc(v, UDF_SPACE_META, 1, UINT32_MAX, &lbn, &got);
        if (r) {
            CHECK(r == 0, "metadata allocation %d failed: %d", i, r);
            break;
        }
        total += got;
        if (i == 100)
            CHECK_OK(udf_bc_sync(v->bc));       /* a commit in the middle of growing */
    }
    uint32_t nbits = v->meta_bm.nbits, mfree = v->meta_bm.nfree, pfree = v->phys_bm.nfree;
    CHECK(nbits >= 6000 + 2, "metadata partition only %u blocks", nbits);
    CHECK(!v->meta_bm.embedded, "bitmap of %u bits should no longer be embedded", nbits);
    CHECK(pfree < pfree0 - (nbits - 32) * (dup ? 2 : 1) + 1, "physical space not taken for growth");
    note("%s: metadata partition 32 -> %u blocks in %u extents (was %u)", name, nbits,
         v->pmaps[v->meta_pref].meta.n, first_ext);
    CHECK_OK(udf_vol_close(v));

    long long fb;
    char integ[32];
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0, "udfinfo rejects the grown volume");
    CHECK(fb == pfree, "udfinfo freeblocks %lld, ours %u", fb, pfree);
    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->meta_bm.nbits == nbits && v->meta_bm.nfree == mfree && v->phys_bm.nfree == pfree,
          "after remount: meta %u/%u phys %u, expected %u/%u %u", v->meta_bm.nbits, v->meta_bm.nfree,
          v->phys_bm.nfree, nbits, mfree, pfree);
    CHECK(v->rw, "grown volume should mount read-write");
    /* every allocated metadata block must map to a physical block */
    uint64_t blk;
    uint32_t contig;
    CHECK_OK(udf_vol_map(v, (uint16_t)v->meta_pref, nbits - 1, &blk, &contig));
    CHECK_OK(udf_vol_close(v));
    unlink(img);
}

/* Damaged zones: free blocks in a zone become allocated, the allocator never
 * returns them, blocks freed in a zone stay allocated, I/O there is refused. */
static void test_damaged_zones(void)
{
    char img[512];
    make_image(img, sizeof(img), "damaged", 65536);
    udf_vol_t *v = mount_rw(img, false);
    if (!v)
        return;
    const udf_part_t *p = &v->parts[v->pmaps[v->phys_pref].part];
    const uint64_t pstart = p->start;
    uint32_t unit = udf_dev_skip_unit(&v->dev), lbn, got;
    CHECK(unit == 512, "skip unit %u, want 512", unit);

    /* a run in use, then a zone over its middle and over free space */
    CHECK_OK(alloc(v, UDF_SPACE_DATA, 2048, 8192, &lbn, &got));
    CHECK(got == 2048 && lbn == 8192, "setup run %u+%u", lbn, got);
    uint32_t free0 = v->phys_bm.nfree;
    uint64_t zs = udf_dev_unit_start(&v->dev, (uint64_t)pstart + 9000);
    CHECK_OK(udf_vol_add_damaged(v, zs, 4 * unit));     /* 2 units used, 2 free (with alignment, at least 1) */
    uint32_t zlbn = (uint32_t)(zs - pstart), zfree = 0;
    for (uint32_t l = zlbn; l < zlbn + 4 * unit; l++)
        zfree += l >= 8192 + 2048;
    CHECK(v->phys_bm.nfree == free0 - zfree, "nfree %u, want %u (zone's free blocks taken)", v->phys_bm.nfree, free0 - zfree);

    /* allocation never lands in the zone, even when asked to */
    for (int i = 0; i < 50; i++) {
        uint32_t l2, g2;
        if (alloc(v, UDF_SPACE_DATA, 700, zlbn + 10, &l2, &g2))
            break;
        CHECK(l2 + g2 <= zlbn || l2 >= zlbn + 4 * unit, "allocated %u+%u inside the zone %u+%u", l2, g2, zlbn, 4 * unit);
    }
    /* freeing the run: its blocks in the zone stay allocated */
    uint32_t nf = v->phys_bm.nfree;
    CHECK_OK(vfree(v, UDF_SPACE_DATA, lbn, got));
    uint32_t outside = (zlbn > lbn ? zlbn - lbn : 0);
    CHECK(v->phys_bm.nfree == nf + outside, "nfree %u after free, want %u", v->phys_bm.nfree, nf + outside);

    /* I/O in the zone is refused without touching the medium */
    uint8_t b[2048];
    uint64_t r0 = atomic_load(&v->dev.reads);
    CHECK(udf_vol_read(v, (uint16_t)v->phys_pref, zlbn + 5, 1, b) == -EIO, "read in a zone succeeded");
    CHECK(atomic_load(&v->dev.reads) == r0, "the medium was read for a damaged block");
    /* a second zone far away, then unmount: both are recorded */
    uint64_t z2 = udf_dev_unit_start(&v->dev, (uint64_t)pstart + 40000);
    CHECK_OK(udf_vol_add_damaged(v, z2, unit));
    CHECK_OK(udf_bc_sync(v->bc));                       /* records them (allocates the stream's entry) */
    CHECK(!v->zones_dirty, "zones still unrecorded after a commit");
    uint32_t free_before = v->phys_bm.nfree;
    CHECK_OK(udf_vol_close(v));

    long long fb;
    char integ[32];
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0, "udfinfo rejects the volume with recorded zones");
    CHECK(fb == free_before, "udfinfo free %lld, want %u", fb, free_before);

    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->dev.nzones == 2, "%u zones after remount, want 2", v->dev.nzones);
    CHECK(v->dev.nzones >= 1 && v->dev.zones[0].start == zs && v->dev.zones[0].len == 4 * unit,
          "first zone %lu+%lu, want %lu+%u", (unsigned long)v->dev.zones[0].start, (unsigned long)v->dev.zones[0].len,
          (unsigned long)zs, 4 * unit);
    CHECK(v->stream_root.pref != 0xFFFF, "no system stream directory after recording zones");
    CHECK(udf_vol_read(v, (uint16_t)v->phys_pref, (uint32_t)(z2 - pstart), 1, b) == -EIO, "second zone not refused");
    CHECK(v->phys_bm.nfree == free_before, "nfree %u after remount, want %u", v->phys_bm.nfree, free_before);
    /* one more zone: the existing stream is rewritten in place */
    uint64_t z3 = udf_dev_unit_start(&v->dev, (uint64_t)pstart + 50000);
    CHECK_OK(udf_vol_add_damaged(v, z3, unit));
    CHECK_OK(udf_vol_close(v));
    v = mount_rw(img, false);
    if (!v)
        return;
    CHECK(v->dev.nzones == 3, "%u zones after the second remount, want 3", v->dev.nzones);
    CHECK_OK(udf_vol_close(v));
    CHECK(udfinfo(img, &fb, integ, sizeof(integ)) == 0 && !strcmp(integ, "closed"), "udfinfo after zones: %s", integ);
}

static void test_meta_growth(void)
{
    grow_case("grow", false);
    grow_case("grow-dup", true);
}

/* ------------------------------------------------------------------------- */

static const struct { const char *name; void (*fn)(void); } tests[] = {
    { "alloc_basic",        test_alloc_basic },
    { "reuse_after_commit", test_reuse_after_commit },
    { "persist",            test_persist },
    { "no_change_no_write", test_no_change_no_write },
    { "crash_open_lvid",    test_crash_open_lvid },
    { "unique_id",          test_unique_id },
    { "metadata_space",     test_metadata_space },
    { "win_roundtrip",      test_win_roundtrip },
    { "meta_growth",        test_meta_growth },
    { "damaged_zones",      test_damaged_zones },
};

int main(int argc, char **argv)
{
    if (argc > 1)
        g_workdir = argv[1];
    mkdir(g_workdir, 0755);
    int failed = 0, ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 2) {
            bool want = false;
            for (int a = 2; a < argc; a++)
                want |= !strcmp(argv[a], tests[i].name);
            if (!want)
                continue;
        }
        g_failures = 0;
        printf("  %-20s\n", tests[i].name);
        fflush(stdout);
        tests[i].fn();
        printf("  %-20s %s\n", tests[i].name, g_failures ? "FAIL" : "ok");
        failed += g_failures != 0;
        ran++;
    }
    printf("test_space: %d/%d passed\n", ran - failed, ran);
    return failed ? 1 : 0;
}
