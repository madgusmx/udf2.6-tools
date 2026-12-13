/*
 * compat.h - the POSIX calls the UDF code uses, on Windows (mingw-w64).
 * Included before everything else when building for Windows (-include).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#pragma once
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <stdbool.h>
#include <string.h>
#undef near                 /* windows.h: 16-bit pointer qualifiers, empty */
#undef far

typedef unsigned uid_t;
typedef unsigned gid_t;

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#ifndef O_SYNC
#define O_SYNC 0
#endif
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#ifndef ENOMEDIUM
#define ENOMEDIUM 123
#endif
#ifndef EMEDIUMTYPE
#define EMEDIUMTYPE 124
#endif
#ifndef ENOTBLK
#define ENOTBLK 15
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
#ifndef EREMOTEIO
#define EREMOTEIO 121
#endif

#ifndef ENOKEY
#define ENOKEY 126
#endif
#ifndef ESTALE
#define ESTALE 116
#endif
#ifndef ENOTCONN
#define ENOTCONN 107
#endif
/* POSIX file types and mode bits, as UDF stores them */
#ifndef S_ISUID
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#endif
#ifndef S_IFLNK
#define S_IFLNK  0120000
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif

/* errno from a Windows error code */
int udf_win_errno(DWORD e);

/* open(): binary always; "\\.\X:", "\\.\CdRomN" and "\\.\PhysicalDriveN"
 * through CreateFile (shared, no buffering by the system cache for
 * devices), as a C descriptor */
int udf_win_open(const char *path, int flags, ...);
#define open(...) udf_win_open(__VA_ARGS__)

/* the file's handle from a descriptor */
static inline HANDLE udf_win_handle(int fd) { return (HANDLE)_get_osfhandle(fd); }

ssize_t udf_win_pread(int fd, void *buf, size_t n, int64_t off);
ssize_t udf_win_pwrite(int fd, const void *buf, size_t n, int64_t off);
#define pread(fd, b, n, o)  udf_win_pread(fd, b, n, (int64_t)(o))
#define pwrite(fd, b, n, o) udf_win_pwrite(fd, b, n, (int64_t)(o))

static inline int fsync(int fd)
{
    if (FlushFileBuffers(udf_win_handle(fd)))
        return 0;
    /* Windows 7's RAW file system (a partition never formatted) has no such
     * request; what is written to a volume is not cached by Windows anyway */
    if (GetLastError() == ERROR_INVALID_FUNCTION)
        return 0;
    errno = udf_win_errno(GetLastError());
    return -1;
}
#define fdatasync fsync

/* (msvcrt's _mkgmtime is not in Windows XP) days since 1970 of a date of the
 * Gregorian calendar, years counted from March */
static inline time_t timegm(struct tm *tm)
{
    long long y = tm->tm_year + 1900LL + (tm->tm_mon < 2 ? -1 : 0);
    int m = (tm->tm_mon + 10) % 12;                     /* March = 0 */
    long long days = 365 * y + y / 4 - y / 100 + y / 400 + (m * 306 + 5) / 10 + tm->tm_mday - 1 - 719468;
    return (time_t)(((days * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60 + tm->tm_sec);
}
static inline struct tm *gmtime_r(const time_t *t, struct tm *out) { return gmtime_s(out, t) ? NULL : out; }
static inline struct tm *localtime_r(const time_t *t, struct tm *out) { return localtime_s(out, t) ? NULL : out; }
static inline char *realpath(const char *p, char *out) { return _fullpath(out, p, out ? MAX_PATH : 0); }

/* the few sysconf() values used */
#define _SC_PHYS_PAGES       1
#define _SC_PAGESIZE         2
#define _SC_NPROCESSORS_ONLN 3
static inline long sysconf(int name)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (name == _SC_PAGESIZE)
        return (long)si.dwPageSize;
    if (name == _SC_NPROCESSORS_ONLN)
        return (long)si.dwNumberOfProcessors;
    if (name == _SC_PHYS_PAGES) {
        MEMORYSTATUSEX ms;
        memset(&ms, 0, sizeof(ms));
        ms.dwLength = sizeof(ms);
        return GlobalMemoryStatusEx(&ms) ? (long)(ms.ullTotalPhys / si.dwPageSize) : -1;
    }
    return -1;
}

/* a temporary file, removed on close */
int udf_win_mkostemp(char *tmpl, int flags);
#define mkostemp udf_win_mkostemp

/* nobody is root on Windows: an administrator is asked for where it matters */
static inline unsigned getuid(void) { return 0; }
static inline unsigned geteuid(void) { return 0; }

#endif /* _WIN32 */
