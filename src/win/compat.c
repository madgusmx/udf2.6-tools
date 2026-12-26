/*
 * compat.c - POSIX calls on Windows (see compat.h).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <stdarg.h>
#include <winioctl.h>
#include <string.h>

#include "udf_win.h"

#undef open
#undef close

int udf_win_close(int fd)
{
#ifndef _WIN64
    udf_w9x_close(fd);
#endif
    return _close(fd);
}
int udf_win_errno(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: return ENOENT;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return EACCES;
    case ERROR_WRITE_PROTECT: return EROFS;
    case ERROR_NOT_READY: case ERROR_NO_MEDIA_IN_DRIVE: return ENOMEDIUM;
    case ERROR_DEVICE_NOT_CONNECTED: case ERROR_DEV_NOT_EXIST: case ERROR_BAD_UNIT: return ENODEV;
    case ERROR_CRC: case ERROR_SECTOR_NOT_FOUND: case ERROR_IO_DEVICE: return EIO;
    case ERROR_HANDLE_EOF: return 0;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return ENOMEM;
    case ERROR_INVALID_PARAMETER: case ERROR_INVALID_FUNCTION: return EINVAL;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_NOT_SUPPORTED: return ENOTSUP;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return EEXIST;
    default: return EIO;
    }
}

int udf_win_open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    /* "D:" or "D:\" is the drive */
    char drive[8];
    if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':' &&
        (!path[2] || (path[2] == '\\' && !path[3]))) {
        snprintf(drive, sizeof(drive), "\\\\.\\%c:", path[0]);
        path = drive;
    }
    /* Windows 95, 98 and ME: a drive is reached through udf26.vxd */
    if (udf_win_9x() && (!strncmp(path, "\\\\.\\", 4) || !strncmp(path, "//./", 4)) && path[4] && path[5] == ':' &&
        !path[6])
        return udf_w9x_open(path[4], flags);
    if (strncmp(path, "\\\\.\\", 4) && strncmp(path, "//./", 4))
        return _open(path, flags | O_BINARY | O_NOINHERIT, mode ? mode : _S_IREAD | _S_IWRITE);
    /* a device: shared with Windows (its own UDF driver may hold it too) */
    /* read and write even for O_RDONLY: SCSI pass through (MMC commands,
     * also those that only ask) needs both; the callers honour O_RDONLY */
    DWORD acc = GENERIC_READ | GENERIC_WRITE;
    HANDLE h = CreateFileA(path, acc, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    /* a drive with a read-only disc (a pressed CD, an ISO) refuses write
     * access to its volume: read access, which still sends MMC commands */
    if (h == INVALID_HANDLE_VALUE && acc != GENERIC_READ &&
        (GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_WRITE_PROTECT || GetLastError() == ERROR_MEDIA_INCOMPATIBLE)) {
        DWORD e = GetLastError();
        h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            SetLastError(e);
    }
    if (h == INVALID_HANDLE_VALUE) {
        errno = udf_win_errno(GetLastError());
        return -1;
    }
    /* a volume to its last sector: its file system (udfs.sys) refuses reads of
     * the last 64 KiB, where the last anchor is, unless told otherwise */
    DWORD got;
    DeviceIoControl(h, FSCTL_ALLOW_EXTENDED_DASD_IO, NULL, 0, NULL, 0, &got, NULL);
    int fd = _open_osfhandle((intptr_t)h, ((flags & O_ACCMODE) == O_RDONLY ? O_RDONLY : O_RDWR) | O_BINARY);
    if (fd < 0)
        CloseHandle(h);
    return fd;
}

static ssize_t rw(int fd, void *buf, size_t n, int64_t off, bool wr)
{
    HANDLE h = udf_win_handle(fd);
    size_t done = 0;
    while (done < n) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t o = (uint64_t)off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD want = n - done > 0x40000000u ? 0x40000000u : (DWORD)(n - done), got = 0;
        BOOL ok = wr ? WriteFile(h, (const char *)buf + done, want, &got, &ov)
                     : ReadFile(h, (char *)buf + done, want, &got, &ov);
        if (!ok) {
            DWORD e = GetLastError();
            if (e == ERROR_HANDLE_EOF)
                break;
            if (done)
                break;
            errno = udf_win_errno(e);
            return -1;
        }
        if (!got)
            break;
        done += got;
    }
    return (ssize_t)done;
}

ssize_t udf_win_pread(int fd, void *buf, size_t n, int64_t off) { return rw(fd, buf, n, off, false); }
ssize_t udf_win_pwrite(int fd, const void *buf, size_t n, int64_t off) { return rw(fd, (void *)buf, n, off, true); }

int udf_win_mkostemp(char *tmpl, int flags)
{
    (void)flags;
    /* in the user's temporary folder whatever the template's directory */
    char dir[MAX_PATH], name[MAX_PATH];
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "udf", 0, name)) {
        errno = udf_win_errno(GetLastError());
        return -1;
    }
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        errno = udf_win_errno(GetLastError());
        return -1;
    }
    size_t l = strlen(tmpl);
    if (l >= 6)
        memcpy(tmpl + l - 6, "WINTMP", 6);
    return _open_osfhandle((intptr_t)h, O_RDWR | O_BINARY);
}
