/*
 * compat.h - the POSIX calls the UDF code uses, on MS-DOS (DJGPP, 32-bit
 * protected mode). Included before everything else when building for DOS
 * (-include), with src/dos/include and src/win/include (the Linux headers
 * the code names, as stand-ins) on the include path.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#pragma once
#ifdef __DJGPP__

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* the error numbers DJGPP lacks: past its own (they end at 40) */
#define ENOTSUP    90
#define EOPNOTSUPP ENOTSUP
#define ETIMEDOUT  91
#define ENOMEDIUM  92
#define EMEDIUMTYPE 93
#define ENODATA    94
#define ENOKEY     95
#define ESHUTDOWN  96
#define ESTALE     97
#define ENOTBLK    98
#define EREMOTEIO  99
#define ENOTCONN   100
#define ECANCELED  101
char *udf_dos_strerror(int e);
#define strerror(e) udf_dos_strerror(e)

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#ifndef O_SYNC
#define O_SYNC 0
#endif

/* time */
#ifndef CLOCK_REALTIME
struct timespec { time_t tv_sec; long tv_nsec; };
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
typedef int clockid_t;
#endif
int clock_gettime(clockid_t c, struct timespec *t);
time_t timegm(struct tm *tm);
struct tm;
struct tm *udf_dos_localtime_r(const time_t *tod, struct tm *tm);
struct tm *udf_dos_localtime(const time_t *tod);
#define localtime_r(t, tm) udf_dos_localtime_r(t, tm)
#define localtime(t)       udf_dos_localtime(t)
struct timeval;
struct timezone;
int udf_dos_gettimeofday(struct timeval *tv, struct timezone *tz);
time_t udf_dos_time(time_t *t);
#define gettimeofday(tv, tz) udf_dos_gettimeofday(tv, tz)
#define time(t)            udf_dos_time(t)
int nanosleep(const struct timespec *t, struct timespec *left);
#define usleep(us) udf_dos_usleep(us)
int udf_dos_usleep(unsigned long us);

/* files: offsets past 2 GB through llseek */
ssize_t udf_dos_pread(int fd, void *buf, size_t n, long long off);
ssize_t udf_dos_pwrite(int fd, const void *buf, size_t n, long long off);
#define pread(fd, b, n, o) udf_dos_pread(fd, b, n, o)
#define pwrite(fd, b, n, o) udf_dos_pwrite(fd, b, n, o)

#define mkostemp(t, flags) mkstemp(t)     /* (no descriptors are inherited: nothing to close on exec) */

/* POSIX file types and mode bits, as UDF stores them: DJGPP's own differ
 * (a plain file is 0), so the program uses these, and stat says these */
#include <sys/stat.h>
#undef S_IFMT
#undef S_IFSOCK
#undef S_IFLNK
#undef S_IFREG
#undef S_IFBLK
#undef S_IFDIR
#undef S_IFCHR
#undef S_IFIFO
#undef S_ISUID
#undef S_ISGID
#undef S_ISVTX
#undef S_ISLNK
#undef S_ISREG
#undef S_ISDIR
#undef S_ISCHR
#undef S_ISBLK
#undef S_ISFIFO
#undef S_ISSOCK
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
int udf_dos_stat(const char *path, struct stat *st);
int udf_dos_fstat(int fd, struct stat *st);
#define stat(p, s) udf_dos_stat(p, s)
#define lstat(p, s) udf_dos_stat(p, s)
#define fstat(fd, s) udf_dos_fstat(fd, s)

/* one user: root (DJGPP says 42) */
#define getuid() 0
#define getgid() 0

/* what the cache sizes itself by */
long udf_dos_sysconf(int name);
#define sysconf(n) udf_dos_sysconf(n)
#ifndef _SC_PHYS_PAGES
#define _SC_PHYS_PAGES 0x7701
#endif
#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 0x7702
#endif
#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN 0x7703
#endif

#endif
