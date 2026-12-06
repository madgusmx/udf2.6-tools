/*
 * surface.c - Check a rewritable medium before formatting it: write a test
 * pattern into one skip unit out of every few, read it back, and find the
 * extent of each damaged stretch.
 *
 * A failed write on an old or worn disc can cost half a minute, a good one a
 * second or two, so a damaged stretch is measured with as few failed writes as
 * possible: from the first failure the probe strides forward, doubling, until
 * a write succeeds, then bisects each edge down to one skip unit. Each
 * stretch also takes the unit on either side: the edges of old damage are
 * marginal, a write there may pass once and fail the next time (see
 * docs/DAMAGED_ZONES.md). Damage smaller than the stride can be missed; the
 * driver sets it aside when a write fails there later.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "udf_dev.h"
#include "udf_surface.h"

#define STRIDE_UNITS    4       /* one probe every 4 skip units (24 MB on DVD, 100 MB on BD) */
#define STRIDE_MAX      64      /* largest jump over a damaged stretch, in units */

typedef struct {
    udf_dev_t *dev;
    uint64_t   unit, nunits;
    uint32_t   n;               /* blocks per probe */
    uint8_t   *pat, *back;
    unsigned   probes, failed;
} chk_t;

/* 1 damaged, 0 good, <0 the check cannot go on (the drive refused the write) */
static int probe(chk_t *c, uint64_t u)
{
    uint64_t lba = u * c->unit;
    if (u)
        lba = udf_dev_unit_start(c->dev, lba);
    uint64_t x = lba * 0x9E3779B97F4A7C15ull ^ (uint64_t)rand();
    for (size_t i = 0; i < (size_t)c->n * c->dev->block_size; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        c->pat[i] = (uint8_t)x;
    }
    c->probes++;
    for (int tries = 0;; tries++) {
        uint64_t bad;
        int err = udf_dev_write(c->dev, lba, c->n, c->pat);
        uint8_t s[3] = { 0 };
        if (err)
            udf_dev_thread_sense(s);
        if (!err && !(err = udf_dev_sync(c->dev)) &&
            !(err = udf_dev_verify(c->dev, lba, c->n, c->pat, c->back, &bad)))
            return 0;
        if ((s[0] == 2 || s[0] == 6 || err == -EAGAIN) && tries < 30) {
            sleep(2);                           /* not ready (busy): not damage */
            continue;
        }
        if (s[0] && udf_dev_failure_kind(s) == UDF_FAIL_REFUSED) {
            fprintf(stderr, "mkudf26: the drive refused a test write at block %llu (sense %02X/%02X/%02X)\n",
                    (unsigned long long)lba, s[0], s[1], s[2]);
            return -EINVAL;
        }
        c->failed++;
        return 1;
    }
}

/* first damaged unit between good unit g and damaged unit b (either order):
 * returns the damaged unit next to the edge */
static int edge(chk_t *c, int64_t g, int64_t b, int64_t *out)
{
    while (g - b > 1 || b - g > 1) {
        int64_t m = (g + b) / 2;
        int r = probe(c, (uint64_t)m);
        if (r < 0)
            return r;
        if (r)
            b = m;
        else
            g = m;
    }
    *out = b;
    return 0;
}

int udf_surface_check(udf_dev_t *dev, uint64_t blocks, udf_surface_range_t *out, size_t max, size_t *nout,
                      bool progress)
{
    chk_t c = { .dev = dev, .unit = udf_dev_skip_unit(dev) };
    c.n = dev->write_unit > 16 ? dev->write_unit : 16;
    c.nunits = blocks / c.unit;
    *nout = 0;
    if (c.nunits < 2)
        return 0;
    c.pat = malloc((size_t)c.n * dev->block_size);
    c.back = malloc((size_t)c.n * dev->block_size);
    if (!c.pat || !c.back) {
        free(c.pat);
        free(c.back);
        return -ENOMEM;
    }
    int err = 0;
    int64_t good = -1;                          /* last unit known good */
    unsigned shown = 0;
    for (uint64_t u = 0; u < c.nunits && !err;) {
        if (progress && u * 20 / c.nunits > shown) {
            shown = (unsigned)(u * 20 / c.nunits);
            fprintf(stderr, "\rmkudf26: checking the surface: %u%%", shown * 5);
            fflush(stderr);
        }
        int r = probe(&c, u);
        if (r < 0) {
            err = r;
            break;
        }
        if (!r) {
            good = (int64_t)u;
            u += STRIDE_UNITS;
            if (u >= c.nunits && good < (int64_t)c.nunits - 1)
                u = c.nunits - 1;               /* the last unit too: the end anchor lives there */
            continue;
        }
        /* damaged: find the lower edge, stride over the stretch, find the upper edge */
        int64_t lo = (int64_t)u, hi;
        if (good >= 0 && (err = edge(&c, good, (int64_t)u, &lo)) < 0)
            break;
        if (good < 0)
            lo = 0;                             /* damaged from the first unit checked */
        int64_t bad = (int64_t)u, s = STRIDE_UNITS, next = -1;
        while (bad + s < (int64_t)c.nunits) {
            r = probe(&c, (uint64_t)(bad + s));
            if (r < 0) {
                err = r;
                break;
            }
            if (!r) {
                next = bad + s;
                break;
            }
            bad += s;
            if (s < STRIDE_MAX)
                s *= 2;
        }
        if (err)
            break;
        if (next < 0)
            hi = (int64_t)c.nunits;             /* damaged to the end */
        else {
            int64_t last;
            if ((err = edge(&c, next, bad, &last)) < 0)
                break;
            hi = last + 1;
        }
        if (lo > 0)
            lo--;                               /* the unit before the first failure */
        if (hi < (int64_t)c.nunits)
            hi++;                               /* and the one after the last: old damage has marginal edges */
        uint64_t start = (uint64_t)lo * c.unit, end = hi >= (int64_t)c.nunits ? blocks : (uint64_t)hi * c.unit;
        if (lo)
            start = udf_dev_unit_start(dev, start);
        if (hi < (int64_t)c.nunits)
            end = udf_dev_unit_start(dev, end);
        if (*nout && out[*nout - 1].start + out[*nout - 1].len >= start) {
            out[*nout - 1].len = end - out[*nout - 1].start;    /* touches the previous one */
        } else if (*nout < max) {
            out[*nout].start = start;
            out[*nout].len = end - start;
            (*nout)++;
        } else {
            err = -E2BIG;
            break;
        }
        if (progress)
            fprintf(stderr, "\rmkudf26: damaged: blocks %llu-%llu (%llu MB)          \n", (unsigned long long)start,
                    (unsigned long long)(end - 1), (unsigned long long)((end - start) * dev->block_size >> 20));
        if (next < 0)
            break;
        good = next;
        u = (uint64_t)next + STRIDE_UNITS;
        if (u >= c.nunits && next < (int64_t)c.nunits - 1)
            u = c.nunits - 1;
    }
    if (progress)
        fprintf(stderr, "\rmkudf26: surface checked: %u test writes, %u failed          \n", c.probes, c.failed);
    free(c.pat);
    free(c.back);
    return err;
}
