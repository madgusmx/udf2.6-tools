/*
 * usbhost.c - a drive reached through a callback instead of a device node
 * (see udf_usbhost.h). Built only with UDF_USBHOST (the Android library).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifdef UDF_USBHOST
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "udf_usbhost.h"
#ifdef __DJGPP__
#include "../dos/udf_dos.h"
#endif

static udf_usbhost_cmd_t host_cmd;
static void *host_ctx;
static int host_fd = -1;

void udf_usbhost_set(udf_usbhost_cmd_t cmd, void *ctx)
{
    host_cmd = cmd;
    host_ctx = ctx;
}

bool udf_usbhost_path(const char *path)
{
#ifdef __DJGPP__
    if (udf_dos_drive(path))            /* MS-DOS: IDE0..IDE3, ASPIn (src/dos) */
        return true;
#endif
    return path && !strcmp(path, UDF_USBHOST_PATH);
}

int udf_usbhost_open(void)
{
    if (!host_cmd) {
        errno = ENODEV;
        return -1;
    }
    /* any descriptor will do: the device layer closes it, and only its number
     * tells this drive apart */
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (fd >= 0)
        host_fd = fd;
    return fd;
}

bool udf_usbhost_fd(int fd)
{
    return fd >= 0 && fd == host_fd;
}

int udf_usbhost_cmd(const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                    unsigned timeout_ms, uint8_t sense[3])
{
    uint8_t s[3] = { 0 };
    if (!host_cmd)
        return -ENODEV;
    int r = host_cmd(host_ctx, cdb, cdb_len, dir, buf, len, timeout_ms, s);
    if (r == -EIO && sense)
        memcpy(sense, s, 3);
    return r;
}
#endif

/* 128 KiB: what Linux's usb-storage gives most bridges is 120 (max_sectors 240), the power of
 * two above it is taken by the bridges tried (they refuse, and the size halves, if not). */
static unsigned max_kb = 128;

void udf_usbhost_set_max_kb(unsigned kb)
{
    max_kb = kb ? kb : 128;
}

unsigned udf_usbhost_max_kb(void)
{
    return max_kb;
}
