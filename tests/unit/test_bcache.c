/*
 * test_bcache.c - Unit tests for the device layer and the epoch block cache
 *
 * Self-contained (no test framework needed). Runs on the host against image
 * files only: nothing is mounted. Build and run with `make test-unit`, which
 * also runs the suite under AddressSanitizer and ThreadSanitizer.
 *
 * Usage: test_bcache [workdir] [test-name...]
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "udf_bcache.h"
#include "udf_dev.h"

#define BS      2048u
#define MiB     (1024u * 1024u)

/* ------------------------------------------------------------------------- */
/* mini test framework                                                       */
/* ------------------------------------------------------------------------- */

static const char *g_workdir = "build/test-work";
static int g_failures;          /* failures in the current test */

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

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

/* ------------------------------------------------------------------------- */
/* block patterns and images                                                 */
/* ------------------------------------------------------------------------- */

/* A block's contents are a pure function of (lba, version); version 0 = image. */
static void fill_block(uint8_t *b, uint64_t lba, uint32_t version)
{
    uint64_t x = lba * 0x9E3779B97F4A7C15ull ^ ((uint64_t)version << 32 | version);
    for (unsigned i = 0; i < BS; i += 8) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        memcpy(b + i, &x, 8);
    }
    memcpy(b, &lba, 8);
    memcpy(b + 8, &version, 4);
}

static uint32_t block_version(const uint8_t *b) { uint32_t v; memcpy(&v, b + 8, 4); return v; }
static uint64_t block_lba(const uint8_t *b)     { uint64_t l; memcpy(&l, b, 8); return l; }

static bool block_is(const uint8_t *b, uint64_t lba, uint32_t version)
{
    uint8_t want[BS];
    fill_block(want, lba, version);
    return memcmp(b, want, BS) == 0;
}

static char *image_path(const char *name)
{
    static char path[4096];
    snprintf(path, sizeof(path), "%s/%s.img", g_workdir, name);
    return path;
}

/* Create an image of `blocks` blocks, block i holding version 0. */
static void make_image(const char *path, uint64_t blocks)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror(path); exit(2); }
    uint8_t *buf = malloc(256 * BS);
    for (uint64_t i = 0; i < blocks; i += 256) {
        uint64_t n = blocks - i < 256 ? blocks - i : 256;
        for (uint64_t k = 0; k < n; k++)
            fill_block(buf + k * BS, i + k, 0);
        if (pwrite(fd, buf, n * BS, (off_t)(i * BS)) != (ssize_t)(n * BS)) { perror("pwrite"); exit(2); }
    }
    free(buf);
    close(fd);
}

/* Read a block straight from the image file, bypassing every cache. */
static void raw_read(const char *path, uint64_t lba, uint8_t *b)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0 || pread(fd, b, BS, (off_t)(lba * BS)) != BS)
        memset(b, 0xEE, BS);
    if (fd >= 0) close(fd);
}

/* ------------------------------------------------------------------------- */
/* device trace recorder                                                     */
/* ------------------------------------------------------------------------- */

typedef struct { int op; uint64_t lba; uint32_t count; uint32_t watch_version; uint64_t t; } trace_rec_t;

typedef struct {
    pthread_mutex_t mu;
    trace_rec_t    *v;
    size_t          n, cap;
    int64_t         watch_lba;      /* record the version of this block in each write */
} trace_t;

static void trace_cb(void *arg, int op, uint64_t lba, uint32_t count, const void *buf)
{
    trace_t *t = arg;
    pthread_mutex_lock(&t->mu);
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 256;
        t->v = realloc(t->v, t->cap * sizeof(*t->v));
    }
    trace_rec_t *r = &t->v[t->n++];
    r->op = op; r->lba = lba; r->count = count; r->t = now_ns(); r->watch_version = UINT32_MAX;
    if (op == UDF_DEV_OP_WRITE && t->watch_lba >= 0 &&
        (uint64_t)t->watch_lba >= lba && (uint64_t)t->watch_lba < lba + count)
        r->watch_version = block_version((const uint8_t *)buf + ((uint64_t)t->watch_lba - lba) * BS);
    pthread_mutex_unlock(&t->mu);
}

static void trace_init(trace_t *t) { memset(t, 0, sizeof(*t)); pthread_mutex_init(&t->mu, NULL); t->watch_lba = -1; }
static void trace_free(trace_t *t) { free(t->v); pthread_mutex_destroy(&t->mu); }
static void trace_reset(trace_t *t) { pthread_mutex_lock(&t->mu); t->n = 0; pthread_mutex_unlock(&t->mu); }

/* ------------------------------------------------------------------------- */
/* fixtures                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char     *path;
    udf_dev_t       dev;
    udf_bcache_t   *bc;
    udf_bc_config_t cfg;
    trace_t         trace;
} fixture_t;

/* Long timers by default so tests decide when commits happen. */
static void fx_config(fixture_t *f)
{
    udf_bc_default_config(&f->cfg);
    f->cfg.idle_ms = 3600000;
    f->cfg.max_age_ms = 3600000;
    f->cfg.dirty_trigger = 1024 * MiB;
    f->cfg.retry_min_ms = 100;
    f->cfg.retry_max_ms = 400;
}

static void fx_open(fixture_t *f, const char *name, uint64_t blocks, uint32_t write_unit)
{
    f->path = strdup(image_path(name));
    make_image(f->path, blocks);
    int r = udf_dev_open(&f->dev, f->path, false, BS);
    if (r) { fprintf(stderr, "dev_open: %s\n", strerror(-r)); exit(2); }
    f->dev.write_unit = write_unit;
    trace_init(&f->trace);
    f->dev.trace = trace_cb;
    f->dev.trace_arg = &f->trace;
}

static void fx_start(fixture_t *f)
{
    int r = udf_bc_create(&f->dev, &f->cfg, &f->bc);
    if (r) { fprintf(stderr, "bc_create: %s\n", strerror(-r)); exit(2); }
}

static int fx_close(fixture_t *f)
{
    int r = f->bc ? udf_bc_destroy(f->bc) : 0;
    f->bc = NULL;
    udf_dev_close(&f->dev);
    trace_free(&f->trace);
    unlink(f->path);
    free((void *)f->path);
    return r;
}

static int write_version(udf_bcache_t *bc, uint64_t lba, uint32_t version, udf_bc_class_t cls)
{
    uint8_t b[BS];
    fill_block(b, lba, version);
    return udf_bc_write(bc, lba, 1, b, cls);
}

static void wait_for(udf_bcache_t *bc, uint64_t epoch, unsigned timeout_ms)
{
    udf_bc_stats_t st;
    for (unsigned t = 0; t < timeout_ms; t += 10) {
        udf_bc_get_stats(bc, &st);
        if (st.committed_epoch >= epoch)
            return;
        sleep_ms(10);
    }
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

/* Writes are visible immediately, reach the medium on sync, and only then. */
static void test_basic_roundtrip(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "basic", 4096, 1); fx_start(&f);
    uint8_t b[BS];

    for (uint64_t l = 100; l < 200; l++)
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));

    raw_read(f.path, 150, b);
    CHECK(block_is(b, 150, 0), "medium changed before any commit (version %u)", block_version(b));

    CHECK_OK(udf_bc_read(f.bc, 150, 1, b));
    CHECK(block_is(b, 150, 1), "cache does not return the new data");
    CHECK_OK(udf_bc_read(f.bc, 50, 1, b));
    CHECK(block_is(b, 50, 0), "uncached block read wrong");

    CHECK_OK(udf_bc_sync(f.bc));
    for (uint64_t l = 90; l < 210; l++) {
        raw_read(f.path, l, b);
        uint32_t want = (l >= 100 && l < 200) ? 1 : 0;
        CHECK(block_is(b, l, want), "lba %" PRIu64 " has version %u, want %u", l, block_version(b), want);
    }
    CHECK_OK(fx_close(&f));
}

/* Read-ahead stops at a damaged zone and never fails the blocks asked for:
 * the last block before a zone reads, the zone is not touched. */
static void test_readahead_zone(void)
{
    fixture_t f; fx_config(&f);
    f.cfg.readahead = 128;
    fx_open(&f, "ra-zone", 4096, 1);
    CHECK_OK(udf_dev_add_zone(&f.dev, 2048, 512));
    fx_start(&f);
    uint8_t b[BS];
    uint64_t ref0 = atomic_load(&f.dev.zone_refusals);
    CHECK_OK(udf_bc_read(f.bc, 2047, 1, b));
    CHECK(block_is(b, 2047, 0), "block before the zone read wrong");
    uint8_t b4[4 * BS];
    CHECK_OK(udf_bc_read(f.bc, 1990, 4, b4));
    CHECK(atomic_load(&f.dev.zone_refusals) == ref0, "read-ahead went into the zone (%lu refusals)",
          (unsigned long)(atomic_load(&f.dev.zone_refusals) - ref0));
    CHECK(udf_bc_read(f.bc, 2048, 1, b) == -EIO, "a block inside the zone read");
    CHECK_OK(fx_close(&f));
}

/* Several readers of one sequential stream at once (FUSE sends a file's
 * reads in parallel), on a medium with latency: they wait for each other's
 * reads instead of reading the same blocks again (an optical drive then
 * read much of the data twice and its laser went back and forth). */
#define PR_THREADS 4
#define PR_PIECE   64
#define PR_PIECES  48
typedef struct { fixture_t *f; int t; int bad; } pr_arg_t;
static void *pr_reader(void *p)
{
    pr_arg_t *a = p;
    uint8_t *b = malloc((size_t)PR_PIECE * BS);
    for (int k = a->t; k < PR_PIECES; k += PR_THREADS) {
        uint64_t lba = 1024 + (uint64_t)k * PR_PIECE;
        if (udf_bc_read(a->f->bc, lba, PR_PIECE, b)) {
            a->bad++;
            continue;
        }
        for (int i = 0; i < PR_PIECE; i++)
            if (!block_is(b + (size_t)i * BS, lba + i, 0))
                a->bad++;
    }
    free(b);
    return NULL;
}

static void test_parallel_reads(void)
{
    fixture_t f; fx_config(&f);
    f.cfg.readahead = 128;
    fx_open(&f, "par-read", 8192, 1);
    f.dev.read_delay_us = 3000;
    fx_start(&f);
    uint64_t b0 = atomic_load(&f.dev.blocks_read);
    pthread_t th[PR_THREADS];
    pr_arg_t a[PR_THREADS];
    for (int t = 0; t < PR_THREADS; t++) {
        a[t] = (pr_arg_t){ &f, t, 0 };
        pthread_create(&th[t], NULL, pr_reader, &a[t]);
    }
    int bad = 0;
    for (int t = 0; t < PR_THREADS; t++) {
        pthread_join(th[t], NULL);
        bad += a[t].bad;
    }
    uint64_t got = atomic_load(&f.dev.blocks_read) - b0, want = (uint64_t)PR_PIECES * PR_PIECE;
    printf("    parallel reads: %llu blocks read from the medium for %llu asked\n", (unsigned long long)got,
         (unsigned long long)want);
    CHECK(bad == 0, "%d wrong blocks or failed reads", bad);
    CHECK(got <= want + want / 8 + 128, "%llu blocks read from the medium for %llu asked (overlapping reads)",
          (unsigned long long)got, (unsigned long long)want);
    CHECK_OK(fx_close(&f));
}

/* Two files read at once, each by two threads (as FUSE does): with read
 * turns one stream holds the drive while the other waits, so the "laser"
 * jumps between them far less often than without (counted in the trace). */
#define RT_PIECES 48
typedef struct { fixture_t *f; uint64_t base; int t; int bad; unsigned pause_us; } rt_arg_t;
static void *rt_reader(void *p)
{
    rt_arg_t *a = p;
    uint8_t *b = malloc((size_t)PR_PIECE * BS);
    for (int k = a->t; k < RT_PIECES; k += 2) {
        uint64_t lba = a->base + (uint64_t)k * PR_PIECE;
        if (udf_bc_read(a->f->bc, lba, PR_PIECE, b)) {
            a->bad++;
            continue;
        }
        for (int i = 0; i < PR_PIECE; i++)
            if (!block_is(b + (size_t)i * BS, lba + i, 0))
                a->bad++;
        if (a->pause_us)
            usleep(a->pause_us);                /* the program using the data */
    }
    if (a->t == 1)
        udf_bc_stream_end(a->f->bc, a->base + RT_PIECES * PR_PIECE);    /* the end of the file */
    free(b);
    return NULL;
}

static unsigned rt_run(int turns, unsigned pause_us, int *bad)
{
    fixture_t f; fx_config(&f);
    f.cfg.readahead = 128;
    f.cfg.read_turns = turns;
    fx_open(&f, turns ? "turns-on" : "turns-off", 16384, 1);
    f.dev.read_delay_us = 2000;
    fx_start(&f);
    pthread_t th[4];
    rt_arg_t a[4];
    for (int t = 0; t < 4; t++) {
        a[t] = (rt_arg_t){ &f, t < 2 ? 1024 : 9216, t % 2, 0, pause_us };
        pthread_create(&th[t], NULL, rt_reader, &a[t]);
    }
    for (int t = 0; t < 4; t++) {
        pthread_join(th[t], NULL);
        *bad += a[t].bad;
    }
    unsigned jumps = 0;
    uint64_t end = UINT64_MAX;
    pthread_mutex_lock(&f.trace.mu);
    for (size_t i = 0; i < f.trace.n; i++) {
        trace_rec_t *r = &f.trace.v[i];
        if (r->op != UDF_DEV_OP_READ)
            continue;
        if (end != UINT64_MAX && (r->lba + 1024 < end || r->lba > end + 1024))
            jumps++;
        end = r->lba + r->count;
    }
    pthread_mutex_unlock(&f.trace.mu);
    CHECK_OK(fx_close(&f));
    return jumps;
}

static void test_read_turns(void)
{
    int bad = 0;
    unsigned off = rt_run(0, 0, &bad), on = rt_run(1, 0, &bad);
    printf("    two streams read at once: %u jumps between them without turns, %u with\n", off, on);
    CHECK(bad == 0, "%d wrong blocks or failed reads", bad);
    CHECK(on <= 4 && on < off, "%u jumps with read turns (%u without)", on, off);
    /* programs that pause between reads: the holder's turn goes on while it
     * reads its read-ahead from the cache */
    unsigned slow = rt_run(1, 30000, &bad);
    printf("    readers pausing 30 ms between reads: %u jumps with turns\n", slow);
    CHECK(bad == 0, "%d wrong blocks or failed reads", bad);
    CHECK(slow <= 4, "%u jumps with slow readers: the turn was lost while reading ahead from the cache", slow);
}

/* Small files read at once by two programs: each file read to its end gives
 * the drive back at once (udf_bc_stream_end), nobody waits read_idle_ms. */
typedef struct { fixture_t *f; uint64_t base; int bad; } sf_arg_t;
static void *sf_reader(void *p)
{
    sf_arg_t *a = p;
    uint8_t *b = malloc((size_t)PR_PIECE * BS);
    for (int k = 0; k < 10; k++) {
        uint64_t lba = a->base + (uint64_t)k * 512;     /* 10 files of 64 blocks, apart */
        if (udf_bc_read(a->f->bc, lba, PR_PIECE, b))
            a->bad++;
        udf_bc_stream_end(a->f->bc, lba + PR_PIECE);
    }
    free(b);
    return NULL;
}

static void test_turn_small_files(void)
{
    fixture_t f; fx_config(&f);
    f.cfg.read_turns = 1;
    fx_open(&f, "turn-small", 16384, 1);
    f.dev.read_delay_us = 2000;
    fx_start(&f);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_t th[2];
    sf_arg_t a[2] = { { &f, 1024, 0 }, { &f, 9216, 0 } };
    for (int t = 0; t < 2; t++)
        pthread_create(&th[t], NULL, sf_reader, &a[t]);
    for (int t = 0; t < 2; t++)
        pthread_join(th[t], NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("    20 small files, two programs, read turns on: %.2f s\n", s);
    CHECK(a[0].bad + a[1].bad == 0, "failed reads");
    CHECK(s < 2.0, "%.2f s: small files waited for read_idle instead of giving the drive back", s);
    CHECK_OK(fx_close(&f));
}

/* The blocks that complete a write unit cannot be read (a weak spot of an
 * old disc): the commit still goes through, zeros are written there and the
 * area is reported as damage (it used to stop every commit at that block). */
static uint64_t g_fill_err_lba;
static uint32_t g_fill_err_n;
static void on_fill_error(void *arg, uint64_t lba, uint32_t count, int err)
{
    (void)arg;
    if (err == -EIO) {
        g_fill_err_lba = lba;
        g_fill_err_n = count;
    }
}

static void test_fill_unreadable(void)
{
    fixture_t f; fx_config(&f); f.cfg.on_error = on_fill_error;
    fx_open(&f, "fill-bad", 4096, 16);
    CHECK_OK(udf_dev_add_fault(&f.dev, 1606, 10, 0, 1, UDF_FAULT_READ));   /* the end of packet 1600-1615 */
    fx_start(&f);
    uint8_t b[BS];
    for (uint64_t l = 1600; l < 1606; l++) {
        fill_block(b, l, 1);
        CHECK_OK(udf_bc_write(f.bc, l, 1, b, UDF_BC_DATA));
    }
    CHECK_OK(udf_bc_sync(f.bc));
    CHECK(g_fill_err_lba == 1606 && g_fill_err_n == 10, "damage reported at %llu+%u, want 1606+10",
          (unsigned long long)g_fill_err_lba, g_fill_err_n);
    for (uint64_t l = 1600; l < 1606; l++) {
        raw_read(f.path, l, b);
        CHECK(block_is(b, l, 1), "block %llu written wrong", (unsigned long long)l);
    }
    CHECK_OK(fx_close(&f));
}

/* Partial writes read the old contents once; UDF_BC_F_NEW never reads. */
static void test_partial_writes(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "partial", 1024, 1); fx_start(&f);
    uint8_t b[BS], want[BS];
    char msg[48] = "hello UDF";   /* 48 bytes: fits exactly at offset 2000 */

    CHECK_OK(udf_bc_write_partial(f.bc, 10, 100, sizeof(msg), msg, UDF_BC_META, 0));
    CHECK_OK(udf_bc_write_partial(f.bc, 11, 0, sizeof(msg), msg, UDF_BC_DATA, UDF_BC_F_NEW));
    CHECK_OK(udf_bc_write_partial(f.bc, 10, 2000, sizeof(msg), msg, UDF_BC_META, 0));
    CHECK(udf_bc_write_partial(f.bc, 10, 2040, sizeof(msg), msg, UDF_BC_META, 0) == -EINVAL,
          "write crossing the block end accepted");
    CHECK_OK(udf_bc_sync(f.bc));

    raw_read(f.path, 10, b);
    fill_block(want, 10, 0);
    memcpy(want + 100, msg, sizeof(msg));
    memcpy(want + 2000, msg, sizeof(msg));
    CHECK(memcmp(b, want, BS) == 0, "partial writes lost the old contents");

    raw_read(f.path, 11, b);
    memset(want, 0, BS);
    memcpy(want, msg, sizeof(msg));
    CHECK(memcmp(b, want, BS) == 0, "UDF_BC_F_NEW block is not zero-filled");

    /* A block still cached with an old owner's data (clean after a commit,
     * or dirty in this epoch): F_NEW must not keep any of it. */
    uint8_t old[BS];
    fill_block(old, 12, 7);
    CHECK_OK(udf_bc_write(f.bc, 12, 1, old, UDF_BC_DATA));
    CHECK_OK(udf_bc_write(f.bc, 13, 1, old, UDF_BC_DATA));
    CHECK_OK(udf_bc_sync(f.bc));                /* 12 and 13 now cached clean */
    CHECK_OK(udf_bc_write(f.bc, 13, 1, old, UDF_BC_DATA));      /* 13 dirty again */
    CHECK_OK(udf_bc_write_partial(f.bc, 12, 500, sizeof(msg), msg, UDF_BC_DATA, UDF_BC_F_NEW));
    CHECK_OK(udf_bc_write_partial(f.bc, 13, 500, sizeof(msg), msg, UDF_BC_DATA, UDF_BC_F_NEW));
    memset(want, 0, BS);
    memcpy(want + 500, msg, sizeof(msg));
    CHECK_OK(udf_bc_read(f.bc, 12, 1, b));
    CHECK(memcmp(b, want, BS) == 0, "F_NEW over a clean cached block kept old data");
    CHECK_OK(udf_bc_read(f.bc, 13, 1, b));
    CHECK(memcmp(b, want, BS) == 0, "F_NEW over a dirty cached block kept old data");
    CHECK_OK(udf_bc_sync(f.bc));
    raw_read(f.path, 12, b);
    CHECK(memcmp(b, want, BS) == 0, "F_NEW block 12 on the medium has old data");
    raw_read(f.path, 13, b);
    CHECK(memcmp(b, want, BS) == 0, "F_NEW block 13 on the medium has old data");
    CHECK_OK(fx_close(&f));
}

/* Commit order: data first, a barrier, then metadata classes; sorted and merged. */
static void test_commit_order(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "order", 8192, 1); fx_start(&f);

    /* Written deliberately out of order and interleaved. */
    CHECK_OK(write_version(f.bc, 7000, 1, UDF_BC_LVID));
    for (int l = 3999; l >= 3000; l--)
        CHECK_OK(write_version(f.bc, (uint64_t)l, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 500, 1, UDF_BC_META));
    CHECK_OK(write_version(f.bc, 501, 1, UDF_BC_META));
    CHECK_OK(write_version(f.bc, 6000, 1, UDF_BC_BITMAP));
    CHECK_OK(write_version(f.bc, 100, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 400, 1, UDF_BC_MIRROR));
    trace_reset(&f.trace);
    CHECK_OK(udf_bc_sync(f.bc));

    /* Expected: DATA 100, DATA 3000..3999 (merged), SYNC, META 500-501, MIRROR 400,
     * BITMAP 6000, SYNC, LVID 7000, SYNC.  Reads (none expected) are ignored. */
    struct { int op; uint64_t lba; uint32_t count; } want[] = {
        { UDF_DEV_OP_WRITE, 100, 1 },  { UDF_DEV_OP_WRITE, 3000, 1000 }, { UDF_DEV_OP_SYNC, 0, 0 },
        { UDF_DEV_OP_WRITE, 500, 2 },  { UDF_DEV_OP_WRITE, 400, 1 },     { UDF_DEV_OP_WRITE, 6000, 1 },
        { UDF_DEV_OP_SYNC, 0, 0 },     { UDF_DEV_OP_WRITE, 7000, 1 },    { UDF_DEV_OP_SYNC, 0, 0 },
    };
    size_t nw = sizeof(want) / sizeof(want[0]), k = 0;
    for (size_t i = 0; i < f.trace.n; i++) {
        trace_rec_t *r = &f.trace.v[i];
        if (r->op == UDF_DEV_OP_READ)
            continue;
        CHECK(k < nw, "unexpected extra device op %d lba %" PRIu64 "", r->op, r->lba);
        if (k < nw)
            CHECK(r->op == want[k].op && r->lba == want[k].lba && r->count == want[k].count,
                  "op #%zu: got (%d, %" PRIu64 ", %u), want (%d, %" PRIu64 ", %u)", k, r->op, r->lba, r->count,
                  want[k].op, want[k].lba, want[k].count);
        k++;
    }
    CHECK(k == nw, "got %zu device ops, want %zu", k, nw);
    CHECK_OK(fx_close(&f));
}

/* On a medium with a 16-block write unit, every write is aligned and padding
 * preserves what was already on the medium. */
static void test_alignment(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "align", 4096, 16); fx_start(&f);
    uint8_t b[BS];

    CHECK_OK(write_version(f.bc, 5, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 7, 1, UDF_BC_DATA));       /* same unit as 5 */
    CHECK_OK(write_version(f.bc, 40, 1, UDF_BC_DATA));
    for (uint64_t l = 60; l < 100; l++)                      /* spans 4 units */
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 9, 1, UDF_BC_META));       /* shares a unit with data */
    trace_reset(&f.trace);
    CHECK_OK(udf_bc_sync(f.bc));

    for (size_t i = 0; i < f.trace.n; i++) {
        trace_rec_t *r = &f.trace.v[i];
        if (r->op == UDF_DEV_OP_WRITE)
            CHECK(r->lba % 16 == 0 && r->count % 16 == 0, "unaligned write lba %" PRIu64 " count %u",
                  r->lba, r->count);
    }
    for (uint64_t l = 0; l < 128; l++) {
        raw_read(f.path, l, b);
        uint32_t want = (l == 5 || l == 7 || l == 9 || l == 40 || (l >= 60 && l < 100)) ? 1 : 0;
        CHECK(block_is(b, l, want), "lba %" PRIu64 " has version %u, want %u", l, block_version(b), want);
    }
    CHECK_OK(fx_close(&f));
}

/*
 * Units shared by groups of different classes keep the data-before-metadata
 * order: the data group's write carries the metadata block's OLD contents,
 * the metadata group's write carries the data just written. And every
 * medium read a commit needs (to complete partial units) happens before its
 * first write: on DVD-RW each switch between reading and writing costs
 * about half a second.
 */
static void test_fill_order(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "fillorder", 4096, 16); fx_start(&f);
    uint8_t b[BS];

    CHECK_OK(write_version(f.bc, 5, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 9, 1, UDF_BC_META));       /* same unit as data 5 */
    for (uint64_t l = 100; l < 3000; l += 37)                /* many partial units */
        CHECK_OK(write_version(f.bc, l, 1, l % 2 ? UDF_BC_DATA : UDF_BC_META));
    trace_reset(&f.trace);
    f.trace.watch_lba = 9;
    CHECK_OK(udf_bc_sync(f.bc));

    int writes_with_9 = 0;
    bool wrote = false, read_after_write = false;
    for (size_t i = 0; i < f.trace.n; i++) {
        trace_rec_t *r = &f.trace.v[i];
        if (r->op == UDF_DEV_OP_WRITE) {
            wrote = true;
            if (r->watch_version != UINT32_MAX) {
                writes_with_9++;
                CHECK(r->watch_version == (writes_with_9 == 1 ? 0u : 1u),
                      "write #%d of block 9 carries version %u", writes_with_9, r->watch_version);
            }
        } else if (r->op == UDF_DEV_OP_READ && wrote) {
            read_after_write = true;
        }
    }
    CHECK(writes_with_9 == 2, "block 9's unit written %d times, want 2 (data, then metadata)", writes_with_9);
    CHECK(!read_after_write, "the commit read the medium after it started writing");
    for (uint64_t l = 0; l < 3100; l++) {
        raw_read(f.path, l, b);
        uint32_t want = (l == 5 || l == 9 || (l >= 100 && l < 3000 && (l - 100) % 37 == 0)) ? 1 : 0;
        CHECK(block_is(b, l, want), "lba %" PRIu64 " has version %u, want %u", l, block_version(b), want);
    }
    CHECK_OK(fx_close(&f));
}

/*
 * The key requirement: while a commit is writing to a slow medium, new writes
 * (including to blocks being committed) never wait. Each committed epoch
 * carries the versions frozen at its start.
 */
static void test_nonblocking(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "nonblock", 16384, 1);
    f.dev.sim_write_bps = 4 * MiB;              /* a slow drive */
    f.trace.watch_lba = 1234;
    fx_start(&f);

    for (uint64_t l = 0; l < 8192; l++)         /* 16 MiB -> about 4 s to write */
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    udf_bc_kick(f.bc);

    udf_bc_stats_t st;
    for (int i = 0; i < 200; i++) {             /* wait until the commit is under way */
        udf_bc_get_stats(f.bc, &st);
        if (st.frozen_blocks > 0) break;
        sleep_ms(5);
    }
    CHECK(st.frozen_blocks > 0, "commit did not start");

    uint64_t t0 = now_ns(), worst = 0;
    unsigned n = 0, overlapped = 0;
    srand(42);
    while (now_ns() - t0 < 1500000000ull) {    /* 1.5 s of writes during the commit */
        uint64_t l = (n % 3 == 0) ? 1234 : (uint64_t)(rand() % 16384);  /* often a frozen block */
        uint64_t s = now_ns();
        CHECK_OK(write_version(f.bc, l, 2, UDF_BC_DATA));
        uint64_t d = now_ns() - s;
        if (d > worst) worst = d;
        n++;
        udf_bc_get_stats(f.bc, &st);
        if (st.frozen_blocks > 0) overlapped++;
    }
    note("%u writes during the commit (%u overlapped it), worst latency %.3f ms",
         n, overlapped, worst / 1e6);
    CHECK(overlapped > 1000, "too few writes overlapped the commit (%u)", overlapped);
    CHECK(worst < 50000000ull, "a write waited %.1f ms during a commit", worst / 1e6);

    CHECK_OK(udf_bc_sync(f.bc));

    /* Block 1234 must reach the medium first as version 1 (frozen), then as 2. */
    uint32_t seen[8]; size_t ns = 0;
    for (size_t i = 0; i < f.trace.n && ns < 8; i++)
        if (f.trace.v[i].watch_version != UINT32_MAX)
            seen[ns++] = f.trace.v[i].watch_version;
    CHECK(ns >= 2 && seen[0] == 1 && seen[ns - 1] == 2,
          "block 1234 versions written: first %u last %u (n=%zu)", ns ? seen[0] : 0,
          ns ? seen[ns - 1] : 0, ns);

    uint8_t b[BS];
    raw_read(f.path, 1234, b);
    CHECK(block_is(b, 1234, 2), "final version of block 1234 is %u", block_version(b));
    CHECK_OK(fx_close(&f));
}

/* The writer starts on its own: idle time, maximum age and dirty volume. */
static void test_triggers(void)
{
    udf_bc_stats_t st;

    {   /* idle */
        fixture_t f; fx_config(&f); f.cfg.idle_ms = 200; fx_open(&f, "trig-idle", 1024, 1); fx_start(&f);
        uint64_t t0 = now_ns();
        CHECK_OK(write_version(f.bc, 1, 1, UDF_BC_DATA));
        wait_for(f.bc, 1, 3000);
        double ms = (now_ns() - t0) / 1e6;
        udf_bc_get_stats(f.bc, &st);
        note("idle trigger: committed after %.0f ms (idle_ms=200)", ms);
        CHECK(st.committed_epoch >= 1 && ms >= 150 && ms < 1500, "idle commit at %.0f ms", ms);
        CHECK_OK(fx_close(&f));
    }
    {   /* max age, with writes that never leave the medium idle */
        fixture_t f; fx_config(&f); f.cfg.idle_ms = 500; f.cfg.max_age_ms = 1000;
        fx_open(&f, "trig-age", 1024, 1); fx_start(&f);
        uint64_t t0 = now_ns(), t_commit = 0;
        for (int i = 0; i < 60; i++) {          /* a write every 50 ms for 3 s */
            CHECK_OK(write_version(f.bc, (uint64_t)i, 1, UDF_BC_DATA));
            udf_bc_get_stats(f.bc, &st);
            if (st.commits > 0 && !t_commit) t_commit = now_ns();
            sleep_ms(50);
        }
        double ms = t_commit ? (t_commit - t0) / 1e6 : -1;
        note("max-age trigger: first commit after %.0f ms of continuous writes (max_age_ms=1000)", ms);
        CHECK(t_commit && ms >= 900 && ms < 1800, "first commit at %.0f ms", ms);
        CHECK_OK(fx_close(&f));
    }
    {   /* dirty volume */
        fixture_t f; fx_config(&f); f.cfg.dirty_trigger = 64 * BS; fx_open(&f, "trig-vol", 1024, 1); fx_start(&f);
        for (uint64_t l = 0; l < 64; l++)
            CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
        wait_for(f.bc, 1, 2000);
        udf_bc_get_stats(f.bc, &st);
        CHECK(st.committed_epoch >= 1, "64 dirty blocks did not trigger a commit");
        CHECK_OK(fx_close(&f));
    }
}

/* File data beyond the RAM limit spills to the staging file and comes back intact. */
static void test_spill(void)
{
    fixture_t f; fx_config(&f); f.cfg.ram_limit = 1 * MiB; f.cfg.spill_dir = g_workdir;
    fx_open(&f, "spill", 8192, 1); fx_start(&f);
    uint8_t b[BS];

    for (uint64_t l = 0; l < 4096; l++)         /* 8 MiB of data, 1 MiB of RAM */
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    for (uint64_t l = 0; l < 4096; l += 3)      /* rewrite some spilled blocks in place */
        CHECK_OK(write_version(f.bc, l, 2, UDF_BC_DATA));

    udf_bc_stats_t st;
    udf_bc_get_stats(f.bc, &st);
    note("RAM %lu KiB, spilled %lu KiB", st.ram_dirty_bytes / 1024, st.spill_bytes / 1024);
    CHECK(st.ram_dirty_bytes <= 1 * MiB, "RAM limit exceeded: %" PRIu64 "", st.ram_dirty_bytes);
    CHECK(st.spill_bytes >= 7 * MiB, "data did not spill: %" PRIu64 "", st.spill_bytes);

    for (uint64_t l = 0; l < 4096; l += 7) {
        CHECK_OK(udf_bc_read(f.bc, l, 1, b));
        CHECK(block_is(b, l, l % 3 ? 1 : 2), "cached lba %" PRIu64 " wrong", l);
    }
    CHECK_OK(udf_bc_sync(f.bc));
    udf_bc_get_stats(f.bc, &st);
    CHECK(st.spill_bytes == 0, "spill not released after commit: %" PRIu64 "", st.spill_bytes);
    for (uint64_t l = 0; l < 4096; l++) {
        raw_read(f.path, l, b);
        if (!block_is(b, l, l % 3 ? 1 : 2)) {
            CHECK(0, "medium lba %" PRIu64 " has version %u", l, block_version(b));
            break;
        }
    }
    CHECK_OK(fx_close(&f));
}

/* With a full staging area, writers are throttled (never failed) until the medium drains it. */
typedef struct { fixture_t *f; uint64_t from, to; uint32_t version; int err; } writer_arg_t;

static void *throttled_writer(void *p)
{
    writer_arg_t *a = p;
    for (uint64_t l = a->from; l < a->to && !a->err; l++) {
        a->err = udf_bc_throttle(a->f->bc, BS);
        if (!a->err)
            a->err = write_version(a->f->bc, l, a->version, UDF_BC_DATA);
    }
    return NULL;
}

static void test_throttle(void)
{
    fixture_t f; fx_config(&f); f.cfg.ram_limit = 1 * MiB;  /* no spill directory */
    fx_open(&f, "throttle", 8192, 1);
    f.dev.sim_write_bps = 8 * MiB;
    fx_start(&f);

    writer_arg_t a = { &f, 0, 2048, 1, 0 };     /* 4 MiB through 1 MiB of staging */
    pthread_t th;
    pthread_create(&th, NULL, throttled_writer, &a);
    pthread_join(th, NULL);
    CHECK_OK(a.err);

    udf_bc_stats_t st;
    udf_bc_get_stats(f.bc, &st);
    note("throttle waits: %lu, commits: %lu, RAM in use %lu KiB", st.throttle_waits, st.commits,
         st.ram_dirty_bytes / 1024);
    CHECK(st.throttle_waits > 0, "writer was never throttled");
    CHECK(st.ram_dirty_bytes <= 1 * MiB + BS, "RAM limit exceeded: %" PRIu64 "", st.ram_dirty_bytes);
    CHECK_OK(udf_bc_sync(f.bc));
    uint8_t b[BS];
    for (uint64_t l = 0; l < 2048; l += 13) {
        raw_read(f.path, l, b);
        CHECK(block_is(b, l, 1), "lba %" PRIu64 " has version %u", l, block_version(b));
    }
    CHECK_OK(fx_close(&f));
}

/* Commits failing (a damaged area): writers are still throttled, RAM stays
 * bounded, and a medium that keeps failing gives the writer its error
 * instead of RAM without end (a damaged DVD+RW filled 4 GB of RAM). */
static void test_throttle_failing(void)
{
    fixture_t f; fx_config(&f); f.cfg.ram_limit = 1 * MiB; f.cfg.throttle_fail_ms = 400;
    f.cfg.retry_min_ms = 50; f.cfg.retry_max_ms = 100;
    fx_open(&f, "throttle-failing", 8192, 1);
    f.dev.max_retries = 1;
    f.dev.fault_start = 0;
    f.dev.fault_end = 8192;                     /* every write fails */
    fx_start(&f);

    writer_arg_t a = { &f, 0, 4096, 1, 0 };     /* 8 MiB through 1 MiB of staging */
    uint64_t t0 = now_ns();
    pthread_t th;
    pthread_create(&th, NULL, throttled_writer, &a);
    pthread_join(th, NULL);
    double s = (now_ns() - t0) / 1e9;
    udf_bc_stats_t st;
    udf_bc_get_stats(f.bc, &st);
    note("writer stopped after %.2f s with %d, RAM %lu KiB", s, a.err, st.ram_dirty_bytes / 1024);
    CHECK(a.err == -EIO, "the writer got %d, not the medium's error", a.err);
    CHECK(st.ram_dirty_bytes <= 1 * MiB + BS, "RAM limit exceeded while failing: %" PRIu64 "", st.ram_dirty_bytes);
    CHECK(s >= 0.3, "the writer did not wait for the medium (%.2f s)", s);
    f.dev.fault_start = f.dev.fault_end = 0;    /* recovers: what was accepted lands */
    for (int i = 0; i < 300; i++) {             /* the background retry, after its back-off */
        udf_bc_get_stats(f.bc, &st);
        if (st.dirty_blocks == 0 && st.frozen_blocks == 0) break;
        sleep_ms(10);
    }
    CHECK_OK(udf_bc_sync(f.bc));
    uint8_t b[BS];
    raw_read(f.path, 0, b);
    CHECK(block_is(b, 0, 1), "accepted data not written after recovery");
    CHECK_OK(fx_close(&f));
}

/* The time alone does not give up: a writer gets the error only after a few
 * real attempts too (after a suspend the time may pass with none made). */
static void test_throttle_min_tries(void)
{
    fixture_t f; fx_config(&f); f.cfg.ram_limit = 1 * MiB; f.cfg.throttle_fail_ms = 1;
    f.cfg.retry_min_ms = 150; f.cfg.retry_max_ms = 150;
    fx_open(&f, "throttle-min-tries", 8192, 1);
    f.dev.max_retries = 0;
    f.dev.fault_start = 0;
    f.dev.fault_end = 8192;
    fx_start(&f);

    writer_arg_t a = { &f, 0, 4096, 1, 0 };
    uint64_t t0 = now_ns();
    pthread_t th;
    pthread_create(&th, NULL, throttled_writer, &a);
    pthread_join(th, NULL);
    double s = (now_ns() - t0) / 1e9;
    udf_bc_stats_t st;
    udf_bc_get_stats(f.bc, &st);
    note("writer stopped after %.2f s with %d, %lu commit errors", s, a.err, (unsigned long)st.commit_errors);
    CHECK(a.err == -EIO, "the writer got %d, not the medium's error", a.err);
    CHECK(st.commit_errors >= 6, "gave up after %lu attempts, not 6", (unsigned long)st.commit_errors);
    CHECK(s >= 0.7, "gave up after %.2f s: the attempts were not spaced", s);
    f.dev.fault_start = f.dev.fault_end = 0;
    for (int i = 0; i < 300; i++) {
        udf_bc_get_stats(f.bc, &st);
        if (st.dirty_blocks == 0 && st.frozen_blocks == 0) break;
        sleep_ms(10);
    }
    CHECK_OK(udf_bc_sync(f.bc));
    CHECK_OK(fx_close(&f));
}

/* A failing medium: data stays safe in RAM, metadata is held back, retries back off,
 * and everything lands once the medium recovers. */
static int g_error_calls;
static void on_error(void *arg, uint64_t lba, uint32_t count, int err)
{
    (void)arg; (void)lba; (void)count; (void)err;
    __atomic_add_fetch(&g_error_calls, 1, __ATOMIC_SEQ_CST);
}

static void test_write_errors(void)
{
    fixture_t f; fx_config(&f); f.cfg.on_error = on_error; fx_open(&f, "errors", 4096, 1);
    f.dev.max_retries = 1;
    f.dev.fault_start = 1000;
    f.dev.fault_end = 1010;
    fx_start(&f);
    uint8_t b[BS];

    for (uint64_t l = 995; l < 1005; l++)
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    CHECK_OK(write_version(f.bc, 3000, 1, UDF_BC_META));
    g_error_calls = 0;
    trace_reset(&f.trace);

    int r = udf_bc_sync(f.bc);
    CHECK(r == -EIO, "sync on a failing medium returned %d", r);
    CHECK(g_error_calls >= 1, "on_error not called");
    for (size_t i = 0; i < f.trace.n; i++)
        CHECK(!(f.trace.v[i].op == UDF_DEV_OP_WRITE && f.trace.v[i].lba == 3000),
              "metadata written although its data failed");
    CHECK_OK(udf_bc_read(f.bc, 1001, 1, b));
    CHECK(block_is(b, 1001, 1), "data lost from the cache after a failed commit");
    r = udf_bc_sync(f.bc);
    CHECK(r == -EIO, "second sync while failing returned %d (should not hammer the drive)", r);

    /* The medium recovers: the background retry must succeed on its own. */
    f.dev.fault_start = f.dev.fault_end = 0;
    udf_bc_stats_t st;
    for (int i = 0; i < 300; i++) {
        udf_bc_get_stats(f.bc, &st);
        if (st.dirty_blocks == 0 && st.frozen_blocks == 0 && st.commit_errors < st.commits) break;
        sleep_ms(10);
    }
    sleep_ms(50);
    CHECK_OK(udf_bc_sync(f.bc));
    udf_bc_get_stats(f.bc, &st);
    note("commits %lu, failed %lu, on_error calls %d", st.commits, st.commit_errors, g_error_calls);
    raw_read(f.path, 1001, b);
    CHECK(block_is(b, 1001, 1), "data not written after recovery");
    raw_read(f.path, 3000, b);
    CHECK(block_is(b, 3000, 1), "metadata not written after recovery");
    CHECK_OK(fx_close(&f));
}

/* The snapshot callback runs at freeze time: metadata it writes matches that moment. */
typedef struct { int counter; } snap_state_t;
static void snapshot_cb(udf_bcache_t *bc, void *arg)
{
    snap_state_t *s = arg;
    uint8_t b[BS];
    fill_block(b, 50, (uint32_t)__atomic_load_n(&s->counter, __ATOMIC_SEQ_CST));
    udf_bc_write(bc, 50, 1, b, UDF_BC_META);
    udf_bc_freeze(bc);
}

static void test_snapshot_callback(void)
{
    snap_state_t s = { 7 };
    fixture_t f; fx_config(&f); f.cfg.snapshot = snapshot_cb; f.cfg.snapshot_arg = &s;
    fx_open(&f, "snapshot", 1024, 1); fx_start(&f);
    uint8_t b[BS];

    CHECK_OK(write_version(f.bc, 600, 1, UDF_BC_DATA));
    CHECK_OK(udf_bc_sync(f.bc));
    raw_read(f.path, 50, b);
    CHECK(block_is(b, 50, 7), "metadata from snapshot is version %u", block_version(b));
    __atomic_store_n(&s.counter, 8, __ATOMIC_SEQ_CST);
    CHECK_OK(write_version(f.bc, 601, 1, UDF_BC_DATA));
    CHECK_OK(udf_bc_sync(f.bc));
    raw_read(f.path, 50, b);
    CHECK(block_is(b, 50, 8), "second snapshot metadata is version %u", block_version(b));
    CHECK_OK(fx_close(&f));
}

/* Destroy without sync must still commit everything. */
static void test_destroy_commits(void)
{
    fixture_t f; fx_config(&f); fx_open(&f, "destroy", 2048, 1); fx_start(&f);
    for (uint64_t l = 0; l < 500; l++)
        CHECK_OK(write_version(f.bc, l, 3, l % 2 ? UDF_BC_DATA : UDF_BC_META));
    CHECK_OK(udf_bc_destroy(f.bc));
    f.bc = NULL;
    uint8_t b[BS];
    for (uint64_t l = 0; l < 500; l++) {
        raw_read(f.path, l, b);
        if (!block_is(b, l, 3)) { CHECK(0, "lba %" PRIu64 " not committed at destroy", l); break; }
    }
    CHECK_OK(fx_close(&f));
}

/*
 * Concurrency stress: several threads write and read-verify their own block
 * ranges while another thread syncs at random and the medium is slow. At the
 * end the medium must hold exactly each block's last version.
 */
#define STRESS_THREADS 4
#define STRESS_BLOCKS  1024             /* per thread */

typedef struct {
    fixture_t *f; int id; unsigned seed; uint32_t version[STRESS_BLOCKS]; int errors;
    int *stop;
} stress_arg_t;

static void *stress_worker(void *p)
{
    stress_arg_t *a = p;
    uint8_t b[BS];
    uint64_t base = (uint64_t)a->id * STRESS_BLOCKS;
    for (int i = 0; i < 20000; i++) {
        unsigned k = (unsigned)rand_r(&a->seed) % STRESS_BLOCKS;
        uint64_t l = base + k;
        if (rand_r(&a->seed) % 3) {
            a->version[k]++;
            udf_bc_throttle(a->f->bc, BS);
            if (write_version(a->f->bc, l, a->version[k], k % 5 ? UDF_BC_DATA : UDF_BC_META))
                a->errors++;
        } else {
            if (udf_bc_read(a->f->bc, l, 1, b) || block_version(b) != a->version[k] ||
                block_lba(b) != l)
                a->errors++;
        }
    }
    return NULL;
}

static void *stress_syncer(void *p)
{
    stress_arg_t *a = p;
    while (!__atomic_load_n(a->stop, __ATOMIC_ACQUIRE)) {
        if (rand_r(&a->seed) % 2) udf_bc_sync(a->f->bc); else udf_bc_kick(a->f->bc);
        sleep_ms(20 + (unsigned)rand_r(&a->seed) % 50);
    }
    return NULL;
}

static void test_stress(void)
{
    fixture_t f; fx_config(&f); f.cfg.idle_ms = 30; f.cfg.max_age_ms = 100;
    f.cfg.ram_limit = 2 * MiB; f.cfg.spill_dir = g_workdir; f.cfg.spill_limit = 4 * MiB;
    f.cfg.clean_limit = 256 * 1024; f.cfg.max_run = 64 * 1024;
    fx_open(&f, "stress", STRESS_THREADS * STRESS_BLOCKS, 4);
    f.dev.sim_write_bps = 32 * MiB;
    fx_start(&f);

    static stress_arg_t args[STRESS_THREADS + 1];
    int stop = 0;
    pthread_t th[STRESS_THREADS + 1];
    for (int i = 0; i <= STRESS_THREADS; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].f = &f; args[i].id = i; args[i].seed = 1000u + (unsigned)i; args[i].stop = &stop;
        pthread_create(&th[i], NULL, i < STRESS_THREADS ? stress_worker : stress_syncer, &args[i]);
    }
    for (int i = 0; i < STRESS_THREADS; i++)
        pthread_join(th[i], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(th[STRESS_THREADS], NULL);

    for (int i = 0; i < STRESS_THREADS; i++)
        CHECK(args[i].errors == 0, "thread %d saw %d wrong reads/writes", i, args[i].errors);
    CHECK_OK(udf_bc_sync(f.bc));

    udf_bc_stats_t st;
    udf_bc_get_stats(f.bc, &st);
    note("%lu commits, %lu blocks committed, %lu throttle waits", st.commits, st.blocks_committed,
         st.throttle_waits);

    uint8_t b[BS];
    int bad = 0;
    for (int i = 0; i < STRESS_THREADS; i++)
        for (int k = 0; k < STRESS_BLOCKS; k++) {
            uint64_t l = (uint64_t)i * STRESS_BLOCKS + (uint64_t)k;
            raw_read(f.path, l, b);
            if (!block_is(b, l, args[i].version[k]) && bad++ < 5)
                CHECK(0, "medium lba %" PRIu64 " has version %u, want %u", l, block_version(b), args[i].version[k]);
        }
    CHECK(bad == 0, "%d blocks wrong on the medium", bad);
    CHECK_OK(fx_close(&f));
}

/* Device layer: bounds, read-only and short image handling. */
static void test_dev_layer(void)
{
    const char *path = image_path("dev");
    make_image(path, 100);
    udf_dev_t d;
    uint8_t b[BS * 2];

    CHECK_OK(udf_dev_open(&d, path, false, BS));
    CHECK(d.kind == UDF_DEV_IMAGE && d.total_blocks == 100, "kind %d blocks %" PRIu64 "", d.kind, d.total_blocks);
    CHECK(udf_dev_read(&d, 99, 2, b) == -ENOSPC, "read past the end accepted");
    CHECK_OK(udf_dev_read(&d, 98, 2, b));
    CHECK(block_is(b, 98, 0) && block_is(b + BS, 99, 0), "read wrong data");
    fill_block(b, 3, 9);
    CHECK_OK(udf_dev_write(&d, 3, 1, b));
    CHECK_OK(udf_dev_sync(&d));
    udf_dev_close(&d);

    CHECK_OK(udf_dev_open(&d, path, true, BS));
    CHECK(udf_dev_write(&d, 3, 1, b) == -EROFS, "write on read-only device accepted");
    CHECK_OK(udf_dev_read(&d, 3, 1, b));
    CHECK(block_is(b, 3, 9), "written block not persisted");
    udf_dev_close(&d);
    CHECK(udf_dev_open(&d, path, false, 1000) == -EINVAL, "bad block size accepted");
    unlink(path);
}

/* Write-once media (and images of them): written blocks are never written
 * again, gaps are filled with zeros, unwritten blocks read as zeros, and the
 * image may grow up to the medium's size. */
/* Injected faults: ranges, a radial-scratch pattern, silently corrupt
 * writes; and the hit counter that tells how often the drive was touched. */
static void test_dev_faults(void)
{
    const char *path = image_path("faults");
    make_image(path, 2000);
    udf_dev_t d;
    uint8_t b[BS], c[BS];

    CHECK_OK(udf_dev_open(&d, path, false, BS));
    d.max_retries = 0;
    CHECK_OK(udf_dev_add_fault(&d, 100, 8, 0, 1, UDF_FAULT_READ));
    CHECK_OK(udf_dev_add_fault(&d, 500, 2, 50, 10, UDF_FAULT_READ | UDF_FAULT_WRITE));   /* 500,550,..,950 */
    CHECK_OK(udf_dev_add_fault(&d, 1500, 4, 0, 1, UDF_FAULT_CORRUPT));

    uint8_t big[16 * BS];
    CHECK_OK(udf_dev_read(&d, 90, 10, big));                /* up to the fault */
    CHECK(udf_dev_read(&d, 95, 8, big) == -EIO, "read across a read fault succeeded");
    CHECK(d.last_sense[0] == 3 && d.last_sense[1] == 0x11, "sense %02X/%02X, want 03/11", d.last_sense[0], d.last_sense[1]);
    fill_block(b, 104, 1);
    CHECK_OK(udf_dev_write(&d, 104, 1, b));                 /* read-only fault: writes work */
    CHECK_OK(udf_dev_read(&d, 108, 1, b));                  /* just past it */

    /* the scratch: every 50 blocks from 500, 2 blocks, 10 turns */
    CHECK(udf_dev_read(&d, 551, 1, b) == -EIO, "scratch turn 2 readable");
    CHECK_OK(udf_dev_read(&d, 552, 1, b));
    CHECK(udf_dev_read(&d, 940, 16, big) == -EIO, "scratch turn 10 readable");
    CHECK_OK(udf_dev_read(&d, 952, 16, big));               /* past the last turn */
    CHECK_OK(udf_dev_read(&d, 1000, 16, big));
    fill_block(b, 600, 1);
    CHECK(udf_dev_write(&d, 600, 1, b) == -EIO, "write into the scratch succeeded");
    CHECK(d.last_sense[1] == 0x0C, "write fault sense ASC %02X, want 0C", d.last_sense[1]);

    /* corrupt writes: success reported, other data stored */
    fill_block(b, 1501, 3);
    CHECK_OK(udf_dev_write(&d, 1501, 1, b));
    CHECK_OK(udf_dev_read(&d, 1501, 1, c));
    CHECK(memcmp(b, c, BS) != 0, "a corrupting fault stored the right data");
    fill_block(b, 1504, 3);
    CHECK_OK(udf_dev_write(&d, 1504, 1, b));
    CHECK_OK(udf_dev_read(&d, 1504, 1, c));
    CHECK(!memcmp(b, c, BS), "data next to a corrupting fault damaged");

    unsigned long hits = (unsigned long)atomic_load(&d.fault_hits);
    CHECK(hits == 5, "fault hits %lu, want 5", hits);
    udf_dev_close(&d);

    /* the same from the environment */
    setenv("UDF_FAULTS", "r:100+8,rw:500+2/50x10,c:1500+4", 1);
    CHECK_OK(udf_dev_open(&d, path, false, BS));
    unsetenv("UDF_FAULTS");
    CHECK(d.nfaults == 3, "%u faults from UDF_FAULTS, want 3", d.nfaults);
    CHECK(d.faults[1].start == 500 && d.faults[1].len == 2 && d.faults[1].period == 50 && d.faults[1].count == 10 &&
          d.faults[1].ops == (UDF_FAULT_READ | UDF_FAULT_WRITE), "scratch parsed wrong");
    CHECK(d.faults[2].ops == UDF_FAULT_CORRUPT, "corrupt fault parsed wrong");
    udf_dev_close(&d);
}

/* Verification after writing: a silently corrupted block fails the commit. */
static void test_verify(void)
{
    fixture_t f; fx_config(&f); f.cfg.on_error = on_error; f.cfg.verify = 1; fx_open(&f, "verify", 4096, 1);
    f.dev.max_retries = 0;
    fx_start(&f);
    uint8_t b[BS];

    for (uint64_t l = 100; l < 110; l++)
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    CHECK_OK(udf_bc_sync(f.bc));
    unsigned long ok = (unsigned long)atomic_load(&f.dev.blocks_verified);
    CHECK(ok >= 10, "%lu blocks verified, want at least 10", ok);

    CHECK_OK(udf_dev_add_fault(&f.dev, 2003, 1, 0, 1, UDF_FAULT_CORRUPT));
    for (uint64_t l = 2000; l < 2008; l++)
        CHECK_OK(write_version(f.bc, l, 2, UDF_BC_DATA));
    g_error_calls = 0;
    int r = udf_bc_sync(f.bc);
    CHECK(r == -EIO, "sync with a corrupting medium returned %d", r);
    CHECK(g_error_calls >= 1, "on_error not called for a bad read-back");
    CHECK(atomic_load(&f.dev.verify_errors) >= 1, "no verify error counted");
    CHECK_OK(udf_bc_read(f.bc, 2003, 1, b));
    CHECK(block_is(b, 2003, 2), "the right data left the cache after a bad read-back");
    f.dev.nfaults = 0;                          /* the medium recovers: written at unmount */
    CHECK_OK(fx_close(&f));
}

/* verify=onerror: nothing read back until a write fails, then everything. */
static void test_verify_onerror(void)
{
    fixture_t f; fx_config(&f); f.cfg.on_error = on_error; f.cfg.verify = UDF_BC_VERIFY_ONERROR;
    fx_open(&f, "verify-onerror", 4096, 1);
    f.dev.max_retries = 0;
    fx_start(&f);
    udf_bc_stats_t st;

    for (uint64_t l = 100; l < 110; l++)
        CHECK_OK(write_version(f.bc, l, 1, UDF_BC_DATA));
    CHECK_OK(udf_bc_sync(f.bc));
    CHECK(atomic_load(&f.dev.blocks_verified) == 0, "%lu blocks verified before any failure",
          (unsigned long)atomic_load(&f.dev.blocks_verified));
    udf_bc_get_stats(f.bc, &st);
    CHECK(!st.verify, "verify reported on before any failure");

    CHECK_OK(udf_dev_add_fault(&f.dev, 2003, 1, 0, 1, UDF_FAULT_WRITE));
    for (uint64_t l = 2000; l < 2008; l++)
        CHECK_OK(write_version(f.bc, l, 2, UDF_BC_DATA));
    (void)udf_bc_sync(f.bc);                    /* fails once */
    f.dev.nfaults = 0;
    for (int i = 0; i < 300; i++) {             /* the background retry, now verified */
        udf_bc_get_stats(f.bc, &st);
        if (st.dirty_blocks == 0 && st.frozen_blocks == 0 && st.commit_errors < st.commits) break;
        sleep_ms(10);
    }
    sleep_ms(50);
    CHECK_OK(udf_bc_sync(f.bc));
    CHECK(atomic_load(&f.dev.blocks_verified) >= 8, "%lu blocks verified after a failure, want at least 8",
          (unsigned long)atomic_load(&f.dev.blocks_verified));
    udf_bc_get_stats(f.bc, &st);
    CHECK(st.verify, "verify not reported on after a failure");
    CHECK_OK(fx_close(&f));
}

/* Damaged zones: merged, looked up, refused without touching the drive. */
static void test_dev_zones(void)
{
    const char *path = image_path("zones");
    make_image(path, 4000);
    udf_dev_t d;
    uint8_t b[BS];
    CHECK_OK(udf_dev_open(&d, path, false, BS));
    CHECK(udf_dev_skip_unit(&d) == 512, "skip unit of an image %u, want 512 (1 MiB)", udf_dev_skip_unit(&d));
    CHECK(udf_dev_unit_start(&d, 1300) == 1024, "unit of 1300 starts at %lu", (unsigned long)udf_dev_unit_start(&d, 1300));

    CHECK_OK(udf_dev_add_zone(&d, 1024, 512));
    CHECK_OK(udf_dev_add_zone(&d, 3072, 512));
    CHECK_OK(udf_dev_add_zone(&d, 2048, 512));
    CHECK(d.nzones == 3, "%u zones, want 3", d.nzones);
    CHECK_OK(udf_dev_add_zone(&d, 1536, 512));          /* bridges 1024.. and 2048.. */
    CHECK(d.nzones == 2 && d.zones[0].start == 1024 && d.zones[0].len == 1536,
          "merge: %u zones, first %lu+%lu", d.nzones, (unsigned long)d.zones[0].start, (unsigned long)d.zones[0].len);
    CHECK(udf_dev_in_zone(&d, 3071, 2), "range touching a zone start not seen");
    CHECK(!udf_dev_in_zone(&d, 3584, 100), "range past the last zone seen as damaged");
    CHECK(!udf_dev_in_zone(&d, 0, 1024), "range ending at a zone seen as damaged");

    uint64_t reads0 = atomic_load(&d.reads), errs0 = atomic_load(&d.errors);
    CHECK(udf_dev_read(&d, 2000, 1, b) == -EIO, "read inside a zone succeeded");
    fill_block(b, 3100, 1);
    CHECK(udf_dev_write(&d, 3100, 1, b) == -EIO, "write inside a zone succeeded");
    CHECK(atomic_load(&d.zone_refusals) == 2, "zone refusals %lu, want 2", (unsigned long)atomic_load(&d.zone_refusals));
    CHECK(atomic_load(&d.reads) == reads0 && atomic_load(&d.errors) == errs0, "the medium was touched for a zone");
    CHECK_OK(udf_dev_read(&d, 1023, 1, b));
    udf_dev_close(&d);
}

static void test_dev_write_once(void)
{
    const char *path = image_path("wonce");
    make_image(path, 40);                   /* 40 blocks written so far */
    udf_dev_t d;
    uint8_t b[BS], z[BS];
    memset(z, 0, sizeof(z));

    CHECK_OK(udf_dev_open(&d, path, false, BS));
    udf_dev_set_write_once(&d, 40, 200);
    CHECK(d.total_blocks == 200, "medium did not grow: %" PRIu64 " blocks", d.total_blocks);
    fill_block(b, 10, 5);
    CHECK(udf_dev_write(&d, 10, 1, b) == -EPERM, "rewrite of a written block accepted");
    CHECK(udf_dev_write(&d, 39, 1, b) == -EPERM, "rewrite of the last written block accepted");
    CHECK_OK(udf_dev_read(&d, 150, 1, b));
    CHECK(!memcmp(b, z, BS), "unwritten block does not read as zeros");
    fill_block(b, 60, 7);
    CHECK_OK(udf_dev_write(&d, 60, 1, b));  /* past a gap 40..59 */
    CHECK(atomic_load(&d.seq_end) == 61, "written area ends at %lu, want 61", (unsigned long)atomic_load(&d.seq_end));
    CHECK(d.blocks_filled == 20, "gap fill %lu blocks, want 20", (unsigned long)d.blocks_filled);
    CHECK(udf_dev_write(&d, 50, 1, b) == -EPERM, "rewrite of a filled block accepted");
    fill_block(b, 61, 8);
    CHECK_OK(udf_dev_write(&d, 61, 1, b));  /* right at the end */
    CHECK_OK(udf_dev_sync(&d));
    udf_dev_close(&d);

    CHECK_OK(udf_dev_open(&d, path, true, BS));
    CHECK(d.total_blocks == 62, "image holds %" PRIu64 " blocks, want 62", d.total_blocks);
    CHECK_OK(udf_dev_read(&d, 50, 1, b));
    CHECK(!memcmp(b, z, BS), "gap not zero-filled");
    CHECK_OK(udf_dev_read(&d, 60, 1, b));
    CHECK(block_is(b, 60, 7), "block 60 wrong");
    CHECK_OK(udf_dev_read(&d, 61, 1, b));
    CHECK(block_is(b, 61, 8), "block 61 wrong");
    udf_dev_close(&d);
    unlink(path);
}

/* A write-once disc back after it went away in the middle of a write: the
 * drive had recorded part of it. Blocks that hold what is being written
 * count as written; blocks that hold something else are damage, each time. */
static void test_dev_write_once_back(void)
{
    const char *path = image_path("wonce-back");
    make_image(path, 40);
    udf_dev_t d;
    uint8_t buf[6 * BS], b[BS];

    CHECK_OK(udf_dev_open(&d, path, false, BS));
    udf_dev_set_write_once(&d, 40, 200);
    for (int i = 0; i < 6; i++)
        fill_block(buf + i * BS, 40 + i, 3);
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0 && pwrite(fd, buf, 4 * BS, 40 * BS) == 4 * BS, "simulating the recorded part");
    atomic_store(&d.nwa_jump, 44);          /* the drive got to block 44 */
    CHECK_OK(udf_dev_write(&d, 40, 6, buf));
    CHECK(atomic_load(&d.seq_end) == 46, "written area ends at %lu, want 46", (unsigned long)atomic_load(&d.seq_end));
    CHECK(atomic_load(&d.nwa_jump) == 0, "the jump is not done");

    fill_block(b, 46, 9);                   /* the drive recorded something else at 46-47 */
    CHECK(pwrite(fd, b, BS, 46 * BS) == BS && pwrite(fd, b, BS, 47 * BS) == BS, "simulating a bad record");
    close(fd);
    atomic_store(&d.nwa_jump, 48);
    fill_block(b, 46, 4);
    CHECK(udf_dev_write(&d, 46, 1, b) == -EIO, "a recorded block holding other data was taken as written");
    CHECK(udf_dev_write(&d, 46, 1, b) == -EIO, "the second attempt wrote over the recorded block");
    udf_dev_close(&d);
    raw_read(path, 46, b);                  /* the medium itself */
    CHECK(block_is(b, 46, 9), "the recorded block was overwritten");
    unlink(path);
}

/* ------------------------------------------------------------------------- */

static const struct { const char *name; void (*fn)(void); } tests[] = {
    { "dev_layer",         test_dev_layer },
    { "dev_write_once",    test_dev_write_once },
    { "dev_write_once_back", test_dev_write_once_back },
    { "dev_faults",        test_dev_faults },
    { "dev_zones",         test_dev_zones },
    { "readahead_zone",    test_readahead_zone },
    { "parallel_reads",    test_parallel_reads },
    { "fill_unreadable",   test_fill_unreadable },
    { "read_turns",        test_read_turns },
    { "turn_small_files",  test_turn_small_files },
    { "verify",            test_verify },
    { "verify_onerror",    test_verify_onerror },
    { "basic_roundtrip",   test_basic_roundtrip },
    { "partial_writes",    test_partial_writes },
    { "commit_order",      test_commit_order },
    { "alignment",         test_alignment },
    { "fill_order",        test_fill_order },
    { "nonblocking",       test_nonblocking },
    { "triggers",          test_triggers },
    { "spill",             test_spill },
    { "throttle",          test_throttle },
    { "throttle-failing",  test_throttle_failing },
    { "throttle-min-tries", test_throttle_min_tries },
    { "write_errors",      test_write_errors },
    { "snapshot_callback", test_snapshot_callback },
    { "destroy_commits",   test_destroy_commits },
    { "stress",            test_stress },
};

int main(int argc, char **argv)
{
    if (argc > 1)
        g_workdir = argv[1];
    mkdir(g_workdir, 0755);
    setvbuf(stdout, NULL, _IOLBF, 0);

    int failed = 0, run = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        bool selected = argc <= 2;
        for (int a = 2; a < argc; a++)
            if (strcmp(argv[a], tests[i].name) == 0) selected = true;
        if (!selected)
            continue;
        g_failures = 0;
        uint64_t t0 = now_ns();
        printf("  RUN   %s\n", tests[i].name);
        tests[i].fn();
        fflush(stderr);
        printf("  %s  %s (%.2f s)\n", g_failures ? "FAIL" : "PASS", tests[i].name, (now_ns() - t0) / 1e9);
        failed += g_failures > 0;
        run++;
    }
    printf("== %d/%d tests passed ==\n", run - failed, run);
    return failed ? 1 : 0;
}
