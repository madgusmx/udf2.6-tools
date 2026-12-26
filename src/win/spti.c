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

    if (udf_w9x_drive(fd) >= 0)                 /* Windows 9x: through udf26.vxd */
        return udf_w9x_cmd(fd, cdb, cdb_len, dir, buf, len, timeout_ms, sense);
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
    if (udf_w9x_drive(fd) >= 0) {
        *kind = UDF_WIN_OPTICAL;
        *max_xfer_kb = 64;                      /* (what udf26.vxd takes at once) */
        return 0;
    }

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
    if (udf_w9x_drive(fd) >= 0)
        return 2048;
    DISK_GEOMETRY g;
    DWORD got;
    if (DeviceIoControl(udf_win_handle(fd), IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &g, sizeof(g), &got, NULL))
        return (int)g.BytesPerSector;
    return -udf_win_errno(GetLastError());
}

uint32_t udf_win_default_block_size(const char *path)
{
    int fd = open(path, O_RDONLY), kind = 0, ss = 0;
    uint64_t bytes;
    unsigned kb;
    if (fd < 0)
        return 2048;
    if (!udf_win_classify(fd, &kind, &bytes, &kb) && kind == UDF_WIN_BLOCK)
        ss = udf_win_sector_size(fd);
    close(fd);
    return ss >= 512 && ss <= 4096 ? (uint32_t)ss : 2048;
}

int udf_win_lock_volume(int fd)
{
    /* Windows' own file system (udfs.sys, cdfs.sys) lets go of the disc */
    if (udf_w9x_drive(fd) >= 0)
        return 0;                               /* (udf26.vxd only reads a write-once disc) */
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL))
        return -udf_win_errno(GetLastError());
    DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
    return 0;
}

/* the disk numbers a volume lies on; how many (0: not known) */
static unsigned volume_disks(HANDLE v, DWORD *disk, unsigned max)
{
    union { VOLUME_DISK_EXTENTS e; char b[sizeof(VOLUME_DISK_EXTENTS) + 31 * sizeof(DISK_EXTENT)]; } u;
    DWORD got;
    unsigned n = 0;
    if (DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &u, sizeof(u), &got, NULL))
        for (; n < u.e.NumberOfDiskExtents && n < max; n++)
            disk[n] = u.e.Extents[n].DiskNumber;
    return n;
}

/* The disk's own cache to the medium, asked of the disk: SYNCHRONIZE CACHE.
 * A disk that does not know the command has no such cache. 0, or a Windows
 * error. */
static DWORD disk_sync_cache(HANDLE d)
{
    sptd_sense_t s;
    DWORD got;

    memset(&s, 0, sizeof(s));
    s.sptd.Length = sizeof(s.sptd);
    s.sptd.CdbLength = 10;
    s.sptd.Cdb[0] = 0x35;
    s.sptd.DataIn = SCSI_IOCTL_DATA_IN;
    s.sptd.TimeOutValue = 120;
    s.sptd.SenseInfoLength = sizeof(s.sense);
    s.sptd.SenseInfoOffset = (ULONG)offsetof(sptd_sense_t, sense);
    if (!DeviceIoControl(d, IOCTL_SCSI_PASS_THROUGH_DIRECT, &s, sizeof(s), &s, sizeof(s), &got, NULL)) {
        DWORD e = GetLastError();
        return e == ERROR_INVALID_FUNCTION || e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED ? 0 : e;
    }
    if (s.sptd.ScsiStatus == 0)
        return 0;
    UCHAR key = (s.sense[0] & 0x7E) == 0x72 ? s.sense[1] & 0x0F : s.sense[2] & 0x0F;
    return key == 5 ? 0 : ERROR_IO_DEVICE;          /* 5: the command is not known */
}

int udf_win_fsync(int fd)
{
    HANDLE h = udf_win_handle(fd);
    if (FlushFileBuffers(h))
        return 0;
    DWORD e = GetLastError(), disk[32];
    /* a volume whose file system was dismounted refuses (ERROR_NOT_READY),
     * and Windows 7's RAW file system (a partition never formatted, a whole
     * disk) has no such request: the disks it lies on are asked. What is
     * written to a volume is not cached by Windows itself. */
    unsigned n = volume_disks(h, disk, 32);
    if (!n && e == ERROR_INVALID_FUNCTION)          /* a whole disk */
        return (e = disk_sync_cache(h)) ? (errno = udf_win_errno(e), -1) : 0;
    bool ok = n > 0;
    for (unsigned i = 0; i < n && ok; i++) {
        char name[40];
        snprintf(name, sizeof(name), "\\\\.\\PhysicalDrive%lu", (unsigned long)disk[i]);
        HANDLE d = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        e = d == INVALID_HANDLE_VALUE || !FlushFileBuffers(d) ? GetLastError() : 0;
        if (d != INVALID_HANDLE_VALUE && e == ERROR_INVALID_FUNCTION)
            e = disk_sync_cache(d);
        ok = !e;
        if (d != INVALID_HANDLE_VALUE)
            CloseHandle(d);
    }
    if (ok)
        return 0;
    errno = udf_win_errno(e);
    return -1;
}

int udf_win_claim_disk(int fd)
{
    HANDLE h = udf_win_handle(fd);
    DWORD got, on[32];
    STORAGE_DEVICE_NUMBER dn;

    if (!DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &dn, sizeof(dn), &got, NULL) ||
        volume_disks(h, on, 32) > 0 || dn.PartitionNumber != 0) {
        /* one volume ("\\.\X:") */
        /* (just after it was let go, Windows looks at it for a moment) */
        for (int t = 0; udf_win_lock_volume(fd); t++) {
            if (t == 20)
                return -EBUSY;
            Sleep(250);
        }
        /* also the last sectors, past the end of the file system that was
         * there (NTFS leaves one out): refused otherwise */
        DeviceIoControl(h, FSCTL_ALLOW_EXTENDED_DASD_IO, NULL, 0, NULL, 0, &got, NULL);
        return 0;
    }
    /* a whole disk: every volume on it, with a letter or not. They are kept
     * locked (their handles open) until the program ends: Windows refuses
     * writes to the place of a volume nobody locked. */
    HANDLE held[64];
    unsigned nheld = 0;
    WCHAR name[MAX_PATH];
    HANDLE f = FindFirstVolumeW(name, MAX_PATH);
    int err = f == INVALID_HANDLE_VALUE ? -EBUSY : 0;
    while (!err) {
        size_t l = wcslen(name);
        if (l && name[l - 1] == L'\\')
            name[l - 1] = 0;                /* without it: the volume, not its root folder */
        HANDLE v = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (v != INVALID_HANDLE_VALUE) {
            unsigned n = volume_disks(v, on, 32);
            bool here = false;
            for (unsigned i = 0; i < n; i++)
                here |= on[i] == dn.DeviceNumber;
            if (here && (nheld == 64 || !DeviceIoControl(v, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL)))
                err = -EBUSY;
            if (here && !err)
                held[nheld++] = v;
            else
                CloseHandle(v);
        }
        if (!err && !FindNextVolumeW(f, name, MAX_PATH))
            break;
    }
    if (f != INVALID_HANDLE_VALUE)
        FindVolumeClose(f);
    for (unsigned i = 0; i < nheld; i++)
        if (err)
            CloseHandle(held[i]);
        else
            DeviceIoControl(held[i], FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
    return err;
}

int udf_win_eject(int fd)
{
    if (udf_w9x_drive(fd) >= 0) {
        static const uint8_t c[6] = { 0x1B, 0, 0, 0, 2, 0 };     /* START STOP UNIT: eject */
        return udf_w9x_cmd(fd, c, 6, 0, NULL, 0, 30000, NULL);
    }
    HANDLE h = udf_win_handle(fd);
    DWORD got;
    PREVENT_MEDIA_REMOVAL pmr = { FALSE };
    DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), NULL, 0, &got, NULL);
    return DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &got, NULL)
               ? 0 : -udf_win_errno(GetLastError());
}

bool udf_win_present(int fd)
{
    if (udf_w9x_drive(fd) >= 0) {
        static const uint8_t tur[6] = { 0 };
        uint8_t s[3] = { 0 };
        return udf_w9x_cmd(fd, tur, 6, 0, NULL, 0, 10000, s) != -ENODEV && s[1] != 0x3A;
    }
    GET_LENGTH_INFORMATION li;
    DWORD got;
    return DeviceIoControl(udf_win_handle(fd), IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof(li), &got, NULL) &&
           DeviceIoControl(udf_win_handle(fd), IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, NULL, 0, &got, NULL);
}

int udf_win_reread(int fd, uint64_t *bytes)
{
    /* Windows sizes the disc anew when it is told to check it (the file
     * system was dismounted by the lock): the new size from the drive */
    if (udf_w9x_drive(fd) >= 0) {             /* udf26.vxd mounts it again; the size from the drive */
        static const uint8_t c[10] = { 0x25 };
        uint8_t r[8];
        udf_w9x_changed(fd);
        if (udf_w9x_cmd(fd, c, 10, 1, r, 8, 10000, NULL))
            return -EIO;
        *bytes = ((uint64_t)r[0] << 24 | r[1] << 16 | r[2] << 8 | r[3]) * 2048 + 2048;
        return 0;
    }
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
