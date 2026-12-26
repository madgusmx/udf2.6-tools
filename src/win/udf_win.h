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
/* Windows 95, 98 and ME (src/win/w9x.c, 32-bit only): drives through udf26.vxd */
#ifndef _WIN64
bool udf_win_9x(void);
int udf_w9x_drive(int fd);
int udf_w9x_open(char letter, int flags);
void udf_w9x_close(int fd);
int udf_w9x_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                unsigned timeout_ms, uint8_t sense[3]);
void udf_w9x_changed(int fd);
#else
static inline bool udf_win_9x(void) { return false; }
static inline int udf_w9x_drive(int fd) { (void)fd; return -1; }
static inline int udf_w9x_open(char letter, int flags) { (void)letter; (void)flags; return -1; }
static inline void udf_w9x_close(int fd) { (void)fd; }
static inline int udf_w9x_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                              unsigned timeout_ms, uint8_t sense[3])
{
    (void)fd, (void)cdb, (void)cdb_len, (void)dir, (void)buf, (void)len, (void)timeout_ms, (void)sense;
    return -1;
}
static inline void udf_w9x_changed(int fd) { (void)fd; }
#endif

#endif
