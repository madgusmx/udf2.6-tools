/*
 * udf_surface.h - Check a rewritable medium for damaged stretches before
 * formatting it (src/core/surface.c).
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_SURFACE_H
#define UDF_SURFACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "udf_dev.h"

typedef struct {
    uint64_t start, len;        /* blocks, whole skip units */
} udf_surface_range_t;

/*
 * Write a test pattern into [0, blocks) one skip unit out of every few and
 * read it back; measure every damaged stretch found. DESTROYS what is
 * there. Fills out[0..*nout), in order, merged when they touch. progress:
 * a percentage and each stretch on stderr. Returns 0, -EINVAL if the drive
 * refused a test write (nothing can be concluded), -E2BIG if more than max
 * stretches, or another -errno.
 */
int udf_surface_check(udf_dev_t *dev, uint64_t blocks, udf_surface_range_t *out, size_t max, size_t *nout,
                      bool progress);

#endif /* UDF_SURFACE_H */
