/*
 * udf_usbhost.h - a drive the program itself speaks to (Android: the app's
 * USB host connection), with no device node: the device layer opens the path
 * "usb:" as an optical drive, and every SCSI/MMC command for it goes to the
 * callback set here instead of SG_IO. Built only with UDF_USBHOST.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */
#ifndef UDF_USBHOST_H
#define UDF_USBHOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* As udf_mmc_cmd: dir 0 none, 1 from the drive, 2 to it; 0, -EIO (sense
 * filled: key, ASC, ASCQ) or another -errno (-ENODEV: the drive is gone). */
typedef int (*udf_usbhost_cmd_t)(void *ctx, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                                 size_t len, unsigned timeout_ms, uint8_t sense[3]);

#define UDF_USBHOST_PATH "usb:"

void udf_usbhost_set(udf_usbhost_cmd_t cmd, void *ctx);
bool udf_usbhost_path(const char *path);
int  udf_usbhost_open(void);         /* a stand-in descriptor for the device layer */
bool udf_usbhost_fd(int fd);
/* The most KiB one command moves (the device layer's chunk; it halves when the drive refuses). */
void     udf_usbhost_set_max_kb(unsigned kb);
unsigned udf_usbhost_max_kb(void);
int  udf_usbhost_cmd(const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                     unsigned timeout_ms, uint8_t sense[3]);

#endif
