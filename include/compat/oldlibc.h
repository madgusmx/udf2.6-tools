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

#endif
