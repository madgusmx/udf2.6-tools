/*
 * dos.c - MS-DOS (DJGPP): the POSIX calls of src/dos/compat.h.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifdef __DJGPP__

#include <dpmi.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <io.h>
#include <dir.h>
#include <dos.h>
#include <stdlib.h>
#include <sys/stat.h>

/* (before compat.h's names: DJGPP's own) */
static int dos_mode_type(int m)
{
    switch (m & 0xF000) {               /* DJGPP's S_IF* */
    case 0x3000: return 0040000;
    case 0x2000: return 0020000;
    case 0x1000: return 0060000;
    case 0x4000: return 0010000;
    case 0x8000: return 0120000;
    }
    return 0100000;
}

#undef stat
#undef lstat
#undef fstat

/* a DOS file time (local, 2-second steps) as UTC by TZ: DJGPP's own stat
 * goes through its zone code (minutes off, or years once that went wrong) */
static long tz_west(void);
time_t timegm(struct tm *tm);

static time_t dos_file_time(unsigned date, unsigned time)
{
    struct tm tm = { 0 };
    tm.tm_year = (int)(date >> 9) + 80;
    tm.tm_mon = (int)((date >> 5) & 15) - 1;
    tm.tm_mday = (int)(date & 31);
    tm.tm_hour = (int)(time >> 11);
    tm.tm_min = (int)((time >> 5) & 63);
    tm.tm_sec = (int)(time & 31) * 2;
    return timegm(&tm) + tz_west();
}

static void set_times(struct stat *st, unsigned date, unsigned time)
{
    if (!date)
        return;
    st->st_mtime = st->st_atime = st->st_ctime = dos_file_time(date, time);
}

int udf_dos_stat(const char *path, struct stat *st)
{
    int r = stat(path, st);
    if (!r) {
        st->st_mode = (mode_t)(dos_mode_type(st->st_mode) | (st->st_mode & 0777));
        struct ffblk ff;                /* (a root directory has no entry: DJGPP's time stays) */
        if (!findfirst(path, &ff, FA_RDONLY | FA_HIDDEN | FA_SYSTEM | FA_DIREC | FA_ARCH))
            set_times(st, ff.ff_fdate, ff.ff_ftime);
    }
    return r;
}

int udf_dos_fstat(int fd, struct stat *st)
{
    int r = fstat(fd, st);
    if (!r) {
        st->st_mode = (mode_t)(dos_mode_type(st->st_mode) | (st->st_mode & 0777));
        unsigned date, time;
        if ((st->st_mode & 0170000) == 0100000 && !_dos_getftime(fd, &date, &time))
            set_times(st, date, time);
    }
    return r;
}

/* files are bytes: no CR LF made of LF, no end at ^Z (the console stays text) */
__attribute__((constructor)) static void binary_files(void)
{
    _fmode = O_BINARY;
    if (!isatty(1))
        setmode(1, O_BINARY);
    setmode(0, O_BINARY);
    /* COMMAND.COM sends only the output to a file: SET UDF26_ERR2OUT=1 sends the messages with it */
    if (getenv("UDF26_ERR2OUT"))
        dup2(1, 2);
}

#undef strerror
#undef sysconf
#undef pread
#undef pwrite
#undef usleep

char *udf_dos_strerror(int e)
{
    static const struct { int e; const char *s; } more[] = {
        { ENOTSUP, "Not supported" },
        { ETIMEDOUT, "Timed out" },
        { ENOMEDIUM, "No disc in the drive" },
        { EMEDIUMTYPE, "Wrong kind of disc" },
        { ENODATA, "No data" },
        { ENOKEY, "Key not available" },
        { ESHUTDOWN, "The drive was let go" },
        { ESTALE, "Stale handle" },
        { ENOTBLK, "Not a block device" },
        { EREMOTEIO, "Remote I/O error" },
        { ENOTCONN, "Not connected" },
        { ECANCELED, "Canceled" },
    };
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++)
        if (more[i].e == e)
            return (char *)more[i].s;
    return strerror(e);
}

/* CLOCK_MONOTONIC: uclock (the timer chip, 1.19 MHz, from the program's start);
 * CLOCK_REALTIME: the date, to the hundredth of DOS */
int clock_gettime(clockid_t c, struct timespec *t)
{
    if (c == CLOCK_MONOTONIC) {
        uclock_t u = uclock();
        t->tv_sec = (time_t)(u / UCLOCKS_PER_SEC);
        t->tv_nsec = (long)((u % UCLOCKS_PER_SEC) * 1000000000LL / UCLOCKS_PER_SEC);
        return 0;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    t->tv_sec = tv.tv_sec;
    t->tv_nsec = tv.tv_usec * 1000L;
    return 0;
}

/* a sleep lets the other threads run (the write cache) */
int udf_dos_usleep(unsigned long us)
{
    uclock_t end = uclock() + (uclock_t)us * UCLOCKS_PER_SEC / 1000000;
    do
        udf_dos_yield();
    while (uclock() < end);
    return 0;
}

int nanosleep(const struct timespec *t, struct timespec *left)
{
    if (left)
        left->tv_sec = left->tv_nsec = 0;
    return udf_dos_usleep((unsigned long)t->tv_sec * 1000000UL + (unsigned long)(t->tv_nsec / 1000));
}

/* DOS keeps local time and knows no zone: what the UDF code asks is UTC from broken-down UTC */
time_t timegm(struct tm *tm)
{
    static const int days[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    long long y = tm->tm_year + 1900LL, m = tm->tm_mon;
    y += m / 12;
    m %= 12;
    if (m < 0)
        m += 12, y--;
    long long d = (y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400 + days[m] + tm->tm_mday - 1;
    if (m > 1 && (y % 4 == 0 && (y % 100 || y % 400 == 0)))
        d++;
    return (time_t)(((d * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60 + tm->tm_sec);
}

ssize_t udf_dos_pread(int fd, void *buf, size_t n, long long off)
{
    if (llseek(fd, off, SEEK_SET) != off)
        return -1;
    return read(fd, buf, n);
}

ssize_t udf_dos_pwrite(int fd, const void *buf, size_t n, long long off)
{
    if (llseek(fd, off, SEEK_SET) != off)
        return -1;
    return write(fd, buf, n);
}

long udf_dos_sysconf(int name)
{
    switch (name) {
    case _SC_PAGESIZE:
        return 4096;
    case _SC_PHYS_PAGES:                /* what DPMI can still give: the cache takes a share of it */
        return (long)(_go32_dpmi_remaining_physical_memory() / 4096);
    case _SC_NPROCESSORS_ONLN:
        return 1;
    }
    return sysconf(name);
}

/* 64-bit atomics without cmpxchg8b (a 486 has none): one processor and
 * threads that switch only when they wait, so plain reads and writes are whole */
uint64_t __atomic_load_8(const volatile void *p, int m) { (void)m; return *(const volatile uint64_t *)p; }
void __atomic_store_8(volatile void *p, uint64_t v, int m) { (void)m; *(volatile uint64_t *)p = v; }
uint64_t __atomic_fetch_add_8(volatile void *p, uint64_t v, int m)
{
    (void)m;
    uint64_t o = *(volatile uint64_t *)p;
    *(volatile uint64_t *)p = o + v;
    return o;
}
uint64_t __atomic_fetch_sub_8(volatile void *p, uint64_t v, int m)
{
    (void)m;
    uint64_t o = *(volatile uint64_t *)p;
    *(volatile uint64_t *)p = o - v;
    return o;
}
uint64_t __atomic_exchange_8(volatile void *p, uint64_t v, int m)
{
    (void)m;
    uint64_t o = *(volatile uint64_t *)p;
    *(volatile uint64_t *)p = v;
    return o;
}
_Bool __atomic_compare_exchange_8(volatile void *p, void *expected, uint64_t v, _Bool weak, int s, int f)
{
    (void)weak, (void)s, (void)f;
    if (*(volatile uint64_t *)p == *(uint64_t *)expected) {
        *(volatile uint64_t *)p = v;
        return 1;
    }
    *(uint64_t *)expected = *(volatile uint64_t *)p;
    return 0;
}

#endif

/*
 * localtime_r: DJGPP's reads zoneinfo files and gave wrong times once the
 * drive code had run (a year of 1973). DOS keeps local time and knows no
 * zone, so: UTC, moved by the offset of a POSIX TZ ("CST6", "EST5EDT",
 * "UTC-1") when one is set; summer time is not applied.
 */
static long tz_west(void)              /* seconds west of Greenwich, by TZ */
{
    const char *tz = getenv("TZ");
    if (!tz)
        return 0;
    while (*tz && !(*tz == '+' || *tz == '-' || (*tz >= '0' && *tz <= '9')))
        tz++;
    int sign = 1;
    if (*tz == '+' || *tz == '-')
        sign = *tz++ == '-' ? -1 : 1;
    long h = 0, m = 0;
    while (*tz >= '0' && *tz <= '9')
        h = h * 10 + *tz++ - '0';
    if (*tz == ':') {
        tz++;
        while (*tz >= '0' && *tz <= '9')
            m = m * 10 + *tz++ - '0';
    }
    return sign * (h * 3600 + m * 60);
}

struct tm *udf_dos_localtime_r(const time_t *tod, struct tm *tm)
{
    long long t = (long long)*tod - tz_west();
    long long days = t / 86400, secs = t % 86400;
    if (secs < 0)
        secs += 86400, days--;
    memset(tm, 0, sizeof(*tm));
    tm->tm_hour = (int)(secs / 3600);
    tm->tm_min = (int)(secs / 60 % 60);
    tm->tm_sec = (int)(secs % 60);
    tm->tm_wday = (int)((days % 7 + 11) % 7);   /* 1 Jan 1970: a Thursday */
    /* civil from days (H. Hinnant) */
    long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    long long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), mo = (int)(mp < 10 ? mp + 3 : mp - 9);
    if (mo <= 2)
        y++;
    tm->tm_year = (int)(y - 1900);
    tm->tm_mon = mo - 1;
    tm->tm_mday = d;
    static const int before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    tm->tm_yday = before[mo - 1] + d - 1 + (mo > 2 && (y % 4 == 0 && (y % 100 || y % 400 == 0)));
    return tm;
}

/*
 * The clock: DOS's date and time (local), made UTC by TZ. DJGPP's own
 * time() and gettimeofday() go through its zone code, which read a wrong
 * offset once the drive code had run (a clock 54 years ahead).
 */
int udf_dos_gettimeofday(struct timeval *tv, struct timezone *tz)
{
    (void)tz;
    __dpmi_regs r;
    unsigned short year;
    unsigned char mon, day, hour, min, sec, cs;
    do {
        memset(&r, 0, sizeof(r));
        r.h.ah = 0x2A;                  /* get date */
        __dpmi_int(0x21, &r);
        year = r.x.cx, mon = r.h.dh, day = r.h.dl;
        memset(&r, 0, sizeof(r));
        r.h.ah = 0x2C;                  /* get time */
        __dpmi_int(0x21, &r);
        hour = r.h.ch, min = r.h.cl, sec = r.h.dh, cs = r.h.dl;
        memset(&r, 0, sizeof(r));
        r.h.ah = 0x2A;                  /* (midnight between the two: again) */
        __dpmi_int(0x21, &r);
    } while (r.h.dl != day);
    struct tm tm = { 0 };
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    tv->tv_sec = timegm(&tm) + tz_west();
    tv->tv_usec = cs * 10000L;
    return 0;
}

time_t udf_dos_time(time_t *t)
{
    struct timeval tv;
    udf_dos_gettimeofday(&tv, NULL);
    if (t)
        *t = tv.tv_sec;
    return tv.tv_sec;
}

struct tm *udf_dos_localtime(const time_t *tod)
{
    static struct tm tm;
    return udf_dos_localtime_r(tod, &tm);
}
