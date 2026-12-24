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
#endif
