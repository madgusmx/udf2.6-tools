/*
 * oldlibc.h - for glibc before 2.10 (Linux before 2.6.28): what udf2.6-tools
 * uses that is not there. Only then is it included (Makefile).
 */
#ifndef UDF_COMPAT_OLDLIBC_H
#define UDF_COMPAT_OLDLIBC_H

#include "gcc3.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define SOCK_CLOEXEC 0          /* (what socket() opens stays open in a program started later) */

static inline int udf_cloexec(int fd)
{
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
#define accept4(s, addr, len, flags) udf_cloexec(accept(s, addr, len))
static inline int udf_pipe2(int p[2])
{
    if (pipe(p) < 0)
        return -1;
    udf_cloexec(p[0]);
    udf_cloexec(p[1]);
    return 0;
}
#define pipe2(p, flags) udf_pipe2(p)

/* glibc before 2.7 (Debian 4) */
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#define mkostemp(name, flags) udf_cloexec(mkstemp(name))
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC F_DUPFD
#endif

/* glibc before 2.4: errors of the kernel's keys */
#include <errno.h>
#ifndef ENOKEY
#define ENOKEY 126
#endif

/* Linux 2.4 has only the clock of the day, and glibc before 2.3.3 names no other */
#include <time.h>
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
static inline int udf_clock_gettime(int clock, struct timespec *t)
{
    return clock_gettime(clock, t) && clock != CLOCK_REALTIME ? clock_gettime(CLOCK_REALTIME, t) : 0;
}
#define clock_gettime(clock, t) udf_clock_gettime(clock, t)

/* glibc before 2.3 (SuSE 8.1): no realpath() into memory of its own */
#if __GLIBC__ * 100 + __GLIBC_MINOR__ < 203
#include <limits.h>
static inline char *udf_realpath(const char *path, char *to)
{
    char *mine = to ? to : malloc(PATH_MAX), *r = mine ? realpath(path, mine) : NULL;
    if (!r && !to)
        free(mine);
    return r;
}
#define realpath(path, to) udf_realpath(path, to)
#endif

#endif
