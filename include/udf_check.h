/*
 * udf_check.h - Check a UDF volume and repair it (fsck.udf26)
 *
 * The volume is walked from its root with a tolerant reader; what every
 * entry, directory and file uses is added up and compared with what the
 * volume says about itself (bitmaps, counts, links, the closing mark).
 * Repairs are made in RAM through the same file system layer udf26fs uses
 * and recorded in one commit, so they follow the medium's rules (whole
 * packets, read back after writing, spare packets, encryption).
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_CHECK_H
#define UDF_CHECK_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct udf_check_opts {
    bool  repair;           /* write the repairs */
    bool  drop_unreadable;  /* names of entries the medium cannot read are removed (else they stay) */
    bool  scan;             /* read every block in use; with repair, move contents out of what fails */
    bool  list;             /* name the files with blocks in damaged zones */
    bool  quiet;            /* only the problems */
    bool  progress;         /* a line on stderr that counts */
    FILE *out;              /* NULL: stdout */
} udf_check_opts_t;

typedef struct udf_check_result {
    bool     open;          /* the volume was not closed */
    uint32_t problems;      /* found (an open volume counts as one) */
    uint32_t unfixable;     /* of those, the ones this program cannot repair */
    uint32_t files, dirs;
    uint64_t free_blocks, lost_blocks;
    uint32_t rescued;       /* entries put in /lost+found (or that would be) */
    uint32_t damaged_units; /* --scan: stretches that cannot be read */
    uint32_t left;          /* ... that could not be moved out of and set aside */
    bool     write_once;    /* free_blocks is not known */
    bool     repaired;      /* everything recorded */
} udf_check_result_t;

/* 0 (see the result), or -errno when the volume cannot be checked at all or
 * the repairs could not be recorded. */
int udf_check(const char *path, const udf_check_opts_t *opt, udf_check_result_t *res);

/* Is the volume closed? 1 yes, 0 no, -errno. Reads only its descriptors. */
int udf_check_closed(const char *path);

#endif /* UDF_CHECK_H */
