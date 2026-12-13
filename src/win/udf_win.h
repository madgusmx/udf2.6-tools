/*
 * udf_win.h - what the device layer asks of Windows (src/win/spti.c).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#pragma once
#ifdef _WIN32
#include <stdint.h>

enum { UDF_WIN_IMAGE = 1, UDF_WIN_BLOCK, UDF_WIN_OPTICAL };

/* what fd is: an image (its size), a disk (its size) or an optical drive
 * (size 0: ask the drive); the largest transfer of its adapter (0 unknown) */
int udf_win_classify(int fd, int *kind, uint64_t *bytes, unsigned *max_xfer_kb);
/* bytes per sector of a disk */
int udf_win_sector_size(int fd);
/* the block size for a new file system on path: a disk's sector, else 2048 */
uint32_t udf_win_default_block_size(const char *path);
/* Windows' own file system lets go of the volume (lock and dismount) */
int udf_win_lock_volume(int fd);
/* A disk (or one of its partitions) is about to be written: Windows must give
 * up every volume on it. -EBUSY when one is in use (the system's always is). */
int udf_win_claim_disk(int fd);
int udf_win_eject(int fd);
/* is the disk or stick still there (one unplugged leaves a dead handle) */
bool udf_win_present(int fd);
/* the disc sized anew after a format */
int udf_win_reread(int fd, uint64_t *bytes);
#endif
