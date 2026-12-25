/*
 * android_compat.h - what bionic lacks at the oldest Android the app runs on
 * (5.0, API 21); included before every source of the engine (-include).
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */
#ifndef UDF_ANDROID_COMPAT_H
#define UDF_ANDROID_COMPAT_H
#include <fcntl.h>
#include <stdlib.h>

#if __ANDROID_API__ < 23
/* mkostemp: from API 23 */
static inline int udf_mkostemp(char *tmpl, int flags)
{
    int fd = mkstemp(tmpl);
    if (fd >= 0 && (flags & O_CLOEXEC))
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
#define mkostemp udf_mkostemp
#endif

#include <stdarg.h>
#include <stdio.h>
#include <sys/types.h>

/*
 * An image the user picked (Storage Access Framework) reaches the engine as /proc/self/fd/N,
 * the descriptor the system gave the app. Opening that path again is refused for a file in
 * shared storage (Download, an SD card: it belongs to the media provider), so the engine
 * takes the descriptor itself. Every read and write of an image is pread/pwrite: sharing the
 * file offset changes nothing.
 */
static inline int udf_android_open(const char *path, int flags, ...)
{
    int n;
    char end;
    if (sscanf(path, "/proc/self/fd/%d%c", &n, &end) == 1 && n >= 0)
        return fcntl(n, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return open(path, flags, mode);
}
#define open(...) udf_android_open(__VA_ARGS__)
#endif
