/*
 * spti.c - MMC commands on Windows: SCSI Pass Through Direct (SPTI) on a
 * handle of "\\.\X:" or "\\.\CdRomN", the counterpart of SG_IO
 * (udf_mmc_cmd in src/io/mmc.c), and what the device layer asks of a
 * Windows device: its kind, size and largest transfer.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <winioctl.h>
#include <ntddscsi.h>
#include <string.h>

#include "udf_mmc.h"
#include "udf_win.h"

typedef struct {
    SCSI_PASS_THROUGH_DIRECT sptd;
    ULONG pad;
    UCHAR sense[32];
} sptd_sense_t;

int udf_mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                size_t len, unsigned timeout_ms, uint8_t sense[3])
{
    sptd_sense_t s;
    DWORD got = 0;

    if (cdb_len > 16)
        return -EINVAL;
    memset(&s, 0, sizeof(s));
    s.sptd.Length = sizeof(s.sptd);
    s.sptd.CdbLength = (UCHAR)cdb_len;
    /* no data: "in" with length 0 (Windows refuses "unspecified" with access denied) */
    s.sptd.DataIn = dir == 2 ? SCSI_IOCTL_DATA_OUT : SCSI_IOCTL_DATA_IN;
    s.sptd.DataTransferLength = (ULONG)len;
    s.sptd.DataBuffer = len ? buf : NULL;
    s.sptd.TimeOutValue = (timeout_ms + 999) / 1000;
    s.sptd.SenseInfoLength = sizeof(s.sense);
    s.sptd.SenseInfoOffset = (ULONG)offsetof(sptd_sense_t, sense);
    memcpy(s.sptd.Cdb, cdb, cdb_len);

    if (!DeviceIoControl(udf_win_handle(fd), IOCTL_SCSI_PASS_THROUGH_DIRECT, &s, sizeof(s), &s, sizeof(s),
                         &got, NULL)) {
        DWORD e = GetLastError();
        /* the drive gone (a USB drive unplugged) */
        if (e == ERROR_DEVICE_NOT_CONNECTED || e == ERROR_DEV_NOT_EXIST || e == ERROR_NO_SUCH_DEVICE)
            return -ENODEV;
        return -udf_win_errno(e);
    }
    if (s.sptd.ScsiStatus == 0)
        return 0;
    if (sense) {
        const UCHAR *sb = s.sense;
        if ((sb[0] & 0x7E) == 0x72) {               /* descriptor format */
            sense[0] = sb[1] & 0x0F; sense[1] = sb[2]; sense[2] = sb[3];
        } else {                                    /* fixed format */
            sense[0] = sb[2] & 0x0F; sense[1] = sb[12]; sense[2] = sb[13];
        }
    }
    return -EIO;
}

int udf_win_classify(int fd, int *kind, uint64_t *bytes, unsigned *max_xfer_kb)
{
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    *bytes = 0;
    *max_xfer_kb = 0;

    if (GetFileType(h) != FILE_TYPE_DISK)
        return -ENODEV;
    BY_HANDLE_FILE_INFORMATION fi;
    if (GetFileInformationByHandle(h, &fi)) {   /* an ordinary file: an image */
        *kind = UDF_WIN_IMAGE;
        *bytes = (uint64_t)fi.nFileSizeHigh << 32 | fi.nFileSizeLow;
        return 0;
    }

    /* a device: what it is, and the largest transfer of its adapter */
    STORAGE_PROPERTY_QUERY q;
    memset(&q, 0, sizeof(q));
    q.PropertyId = StorageAdapterProperty;
    q.QueryType = PropertyStandardQuery;
    STORAGE_ADAPTER_DESCRIPTOR ad;
    memset(&ad, 0, sizeof(ad));
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &ad, sizeof(ad), &got, NULL) &&
        got >= offsetof(STORAGE_ADAPTER_DESCRIPTOR, MaximumPhysicalPages))
        *max_xfer_kb = ad.MaximumTransferLength / 1024;

    /* an optical drive: SCSI peripheral type 05h (CD/DVD/BD), or a CD-ROM
     * device number; its size comes from the drive */
    q.PropertyId = StorageDeviceProperty;
    STORAGE_DEVICE_DESCRIPTOR dd;
    memset(&dd, 0, sizeof(dd));
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &dd, sizeof(dd), &got, NULL) &&
        got >= offsetof(STORAGE_DEVICE_DESCRIPTOR, DeviceTypeModifier) && dd.DeviceType == 0x05) {
        *kind = UDF_WIN_OPTICAL;
        return 0;
    }
    STORAGE_DEVICE_NUMBER dn;
    if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &dn, sizeof(dn), &got, NULL) &&
        dn.DeviceType == FILE_DEVICE_CD_ROM) {
        *kind = UDF_WIN_OPTICAL;
        return 0;
    }
    GET_LENGTH_INFORMATION li;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof(li), &got, NULL))
        return -udf_win_errno(GetLastError());
    *kind = UDF_WIN_BLOCK;
    *bytes = (uint64_t)li.Length.QuadPart;
    return 0;
}

int udf_win_sector_size(int fd)
{
    DISK_GEOMETRY g;
    DWORD got;
    if (DeviceIoControl(udf_win_handle(fd), IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &g, sizeof(g), &got, NULL))
        return (int)g.BytesPerSector;
    return -udf_win_errno(GetLastError());
}

int udf_win_lock_volume(int fd)
{
    /* Windows' own file system (udfs.sys, cdfs.sys) lets go of the disc */
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL))
        return -udf_win_errno(GetLastError());
    DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
    return 0;
}

int udf_win_eject(int fd)
{
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    PREVENT_MEDIA_REMOVAL pmr = { FALSE };
    DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), NULL, 0, &got, NULL);
    return DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &got, NULL)
               ? 0 : -udf_win_errno(GetLastError());
}

int udf_win_reread(int fd, uint64_t *bytes)
{
    /* Windows sizes the disc anew when it is told to check it (the file
     * system was dismounted by the lock): the new size from the drive */
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    DeviceIoControl(h, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, NULL, 0, &got, NULL);
    DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got, NULL);
    GET_LENGTH_INFORMATION li;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof(li), &got, NULL))
        return -udf_win_errno(GetLastError());
    *bytes = (uint64_t)li.Length.QuadPart;
    return 0;
}
