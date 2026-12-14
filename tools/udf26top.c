/*
 * udf26top - what the udf26 drivers are doing, live: speed, buffers,
 * commands, errors, what is left to write and when it will be done, and
 * their messages, for every udf26fs mount and every udf26 packet device.
 *
 * Copyright (C) 2026 madgusmx
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Sources:
 *   udf26fs     the abstract Unix socket "@udf26fs.<pid>" each one opens
 *               (stats and messages; root or the mount's owner); on
 *               Windows, the named pipe "\\.\pipe\udf26fs.<pid>"
 *   the module  /sys/class/pktwrite/stats (each packet device), the udf26
 *               mounts in /proc/mounts, and its messages in /dev/kmsg
 *               (readable by root, or where dmesg is not restricted)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#endif
#include "udf_dev.h"

#ifndef UDF_VERSION
#define UDF_VERSION "0.5"
#endif

#define HIST     240                    /* samples kept for the graphs */
#define MAXKV    96
#define MAXSRC   16
#define LOGKEEP  400
#define LOGLEN   240

/* a connection to udf26fs: a socket; on Windows, a HANDLE of its pipe */
typedef intptr_t conn_t;

/* ---------- sources ---------- */

typedef struct { char k[32]; char v[192]; } kv_t;

#define RATE_N   64
#define RATE_WIN 4.0                   /* seconds the shown rates average over */

typedef struct {
    bool     fuse;                      /* udf26fs; else a packet device of the module */
    int      pid;                       /* udf26fs */
    char     name[32];                  /* pktwriteN */
    conn_t   fd;                        /* udf26fs: connected socket, or pipe */
    bool     seen, gone, denied, ever;
    kv_t     kv[MAXKV];
    int      nkv;
    double   t;                         /* when sampled (s) */
    /* the previous sample */
    double   pt;
    uint64_t pwr, prd, pappw, pappr, pops[32], pwrites, pnsw, preads, pnsr;
    bool     have_prev;
    /* rates (bytes/s) and history */
    double   wr, rd, appw, appr, wlat_ms, rlat_ms;
    double   hw[HIST], hr[HIST];
    int      nh;
    double   oprate[32];
    /* what is left to write */
    uint64_t burst_base, burst_pending0, burst_vbase;
    bool     in_burst;
    /* the last few samples, for rates averaged over RATE_WIN seconds */
    double   rt[RATE_N];
    uint64_t rwr[RATE_N], rrd[RATE_N], rver[RATE_N];
    int      rn;
    double   ver;                       /* verify read rate (bytes/s); rd - ver is the file system's */
    double   avg_w, avg_v;              /* write and verify rates while there are any, smoothed */
    /* messages */
    uint64_t log_seq;
    char     log[LOGKEEP][LOGLEN];
    double   log_t[LOGKEEP];
    int      nlog;
} src_t;

static src_t S[MAXSRC];
static int nsrc, cur;
static const char *only;                /* udf26top DEVICE|MOUNTPOINT: just that one */
static int kmsg_fd = -2;                /* -2 not tried, -1 not readable */
static char klog[LOGKEEP][LOGLEN];
static double klog_t[LOGKEEP];
static int nklog;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char *get(const src_t *s, const char *k)
{
    for (int i = 0; i < s->nkv; i++)
        if (!strcmp(s->kv[i].k, k))
            return s->kv[i].v;
    return "";
}

static uint64_t num(const src_t *s, const char *k) { return strtoull(get(s, k), NULL, 10); }

static void push_log(char (*log)[LOGLEN], double *lt, int *n, const char *text, double t)
{
    if (*n == LOGKEEP) {
        memmove(log[0], log[1], (size_t)(LOGKEEP - 1) * LOGLEN);
        memmove(lt, lt + 1, (size_t)(LOGKEEP - 1) * sizeof(*lt));
        (*n)--;
    }
    snprintf(log[*n], LOGLEN, "%s", text);
    lt[*n] = t;
    (*n)++;
}

#ifdef _WIN32
static int conn_send(conn_t c, const char *b, size_t n)
{
    DWORD w;
    return WriteFile((HANDLE)c, b, (DWORD)n, &w, NULL) && w == n ? 0 : -1;
}
/* what there is to read, waiting up to 2 s for it */
static ssize_t conn_recv(conn_t c, char *b, size_t n)
{
    DWORD t0 = GetTickCount();
    for (;;) {
        DWORD have = 0, r;
        if (!PeekNamedPipe((HANDLE)c, NULL, 0, NULL, &have, NULL))
            return -1;
        if (have)
            return ReadFile((HANDLE)c, b, (DWORD)(have < n ? have : n), &r, NULL) ? (ssize_t)r : -1;
        if (GetTickCount() - t0 > 2000)
            return -1;
        Sleep(5);
    }
}
static void conn_close(conn_t c) { CloseHandle((HANDLE)c); }
#else
static int conn_send(conn_t c, const char *b, size_t n) { return send((int)c, b, n, MSG_NOSIGNAL) < 0 ? -1 : 0; }
static ssize_t conn_recv(conn_t c, char *b, size_t n)
{
    struct pollfd p = { (int)c, POLLIN, 0 };
    if (poll(&p, 1, 2000) <= 0)
        return -1;
    return recv((int)c, b, n, 0);
}
static void conn_close(conn_t c) { close((int)c); }
#endif

/* one request to udf26fs: the answer's lines up to "end" */
static int ask(src_t *s, const char *req, void (*line)(src_t *, char *))
{
    char buf[16384];
    size_t have = 0;

    if (conn_send(s->fd, req, strlen(req)))
        return -1;
    for (;;) {
        ssize_t n = conn_recv(s->fd, buf + have, sizeof(buf) - 1 - have);
        if (n <= 0)
            return -1;
        have += (size_t)n;
        buf[have] = 0;
        char *start = buf, *nl;
        while ((nl = strchr(start, '\n'))) {
            *nl = 0;
            if (!strcmp(start, "end"))
                return 0;
            line(s, start);
            start = nl + 1;
        }
        have = strlen(start);
        memmove(buf, start, have + 1);
        if (have >= sizeof(buf) - 1)
            have = 0;                   /* a line too long: dropped */
    }
}

static void stat_line(src_t *s, char *l)
{
    char *sp = strchr(l, ' ');
    if (!sp || s->nkv >= MAXKV)
        return;
    *sp = 0;
    snprintf(s->kv[s->nkv].k, sizeof(s->kv[0].k), "%s", l);
    snprintf(s->kv[s->nkv].v, sizeof(s->kv[0].v), "%s", sp + 1);
    s->nkv++;
}

static void log_line(src_t *s, char *l)
{
    char *a = strchr(l, ' ');
    if (!a)
        return;
    char *b = strchr(a + 1, ' ');
    if (!b)
        return;
    s->log_seq = strtoull(l, NULL, 10);
    push_log(s->log, s->log_t, &s->nlog, b + 1, strtoull(a + 1, NULL, 10) / 1000.0);
}

static src_t *find_src(bool fuse, int pid, const char *name)
{
    for (int i = 0; i < nsrc; i++)
        if (S[i].fuse == fuse && (fuse ? S[i].pid == pid : !strcmp(S[i].name, name)))
            return &S[i];
    if (nsrc == MAXSRC)
        return NULL;
    src_t *s = &S[nsrc++];
    memset(s, 0, sizeof(*s));
    s->fuse = fuse;
    s->pid = pid;
    s->fd = -1;
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "");
    return s;
}

#ifdef _WIN32
static conn_t connect_fuse(int pid, bool *busy)
{
    char name[64];
    snprintf(name, sizeof(name), "\\\\.\\pipe\\udf26fs.%d", pid);
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    *busy = h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY;     /* ask again later */
    return h == INVALID_HANDLE_VALUE ? -1 : (conn_t)h;
}

/* the udf26fs mounts: their pipes */
static void scan_fuse(void)
{
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA("\\\\.\\pipe\\*", &fd);

    if (f == INVALID_HANDLE_VALUE)
        return;
    do {
        int pid = strncmp(fd.cFileName, "udf26fs.", 8) ? 0 : atoi(fd.cFileName + 8);
        src_t *s = pid > 0 ? find_src(true, pid, NULL) : NULL;
        if (!s)
            continue;
        s->seen = true;
        if (s->fd < 0 && !s->gone && !s->denied) {
            bool busy;
            s->fd = connect_fuse(pid, &busy);
            if (s->fd < 0 && !busy)
                s->denied = true;
        }
    } while (FindNextFileA(f, &fd));
    FindClose(f);
}
#else
static conn_t connect_fuse(int pid)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int n = snprintf(a.sun_path + 1, sizeof(a.sun_path) - 1, "udf26fs.%d", pid);
    if (connect(fd, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n))) {
        close(fd);
        return -1;
    }
    return fd;
}

/* the udf26fs mounts: their sockets in /proc/net/unix */
static void scan_fuse(void)
{
    FILE *f = fopen("/proc/net/unix", "r");
    char l[512];

    if (!f)
        return;
    while (fgets(l, sizeof(l), f)) {
        char *p = strstr(l, "@udf26fs.");
        if (!p)
            continue;
        int pid = atoi(p + 9);
        if (pid <= 0)
            continue;
        src_t *s = find_src(true, pid, NULL);
        if (!s)
            continue;
        s->seen = true;
        if (s->fd < 0 && !s->gone && !s->denied) {
            s->fd = connect_fuse(pid);
            if (s->fd < 0)
                s->denied = true;
        }
    }
    fclose(f);
}
#endif

static void sample_fuse(src_t *s)
{
    if (s->fd < 0)
        return;
    s->nkv = 0;
    if (ask(s, "stats\n", stat_line)) {
        conn_close(s->fd);
        s->fd = -1;
        if (s->ever)
            s->gone = true;             /* it ended */
        else
            s->denied = true;           /* never answered: not ours to see */
        s->nkv = 0;
        return;
    }
    s->ever = true;
    char req[64];
    snprintf(req, sizeof(req), "log %llu\n", (unsigned long long)s->log_seq);
    ask(s, req, log_line);
    s->t = now_s();
}

#ifdef _WIN32                           /* the module is Linux's */
static void scan_kernel(void) { }
static void read_kmsg(void) { kmsg_fd = -1; }
#else
/* the module's packet devices */
static void scan_kernel(void)
{
    FILE *f = fopen("/sys/class/pktwrite/stats", "r");
    char l[1024];

    if (!f)
        return;
    while (fgets(l, sizeof(l), f)) {
        char name[32] = "";
        if (sscanf(l, "name=%31s", name) != 1)
            continue;
        src_t *s = find_src(false, 0, name);
        if (!s)
            continue;
        s->seen = true;
        s->nkv = 0;
        for (char *tok = strtok(l, " \n"); tok && s->nkv < MAXKV; tok = strtok(NULL, " \n")) {
            char *eq = strchr(tok, '=');
            if (!eq)
                continue;
            *eq = 0;
            snprintf(s->kv[s->nkv].k, sizeof(s->kv[0].k), "%s", tok);
            snprintf(s->kv[s->nkv].v, sizeof(s->kv[0].v), "%s", eq + 1);
            s->nkv++;
        }
        s->t = now_s();
    }
    fclose(f);
}

/* the module's messages: /dev/kmsg records naming udf26 or pktwrite */
static void read_kmsg(void)
{
    char rec[2048];

    if (kmsg_fd == -2) {
        kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (kmsg_fd < 0) {
            kmsg_fd = -1;
            return;
        }
    }
    if (kmsg_fd < 0)
        return;
    for (;;) {
        ssize_t n = read(kmsg_fd, rec, sizeof(rec) - 1);
        if (n < 0 && errno == EPIPE)
            continue;                   /* overwritten records: go on */
        if (n <= 0)
            break;
        rec[n] = 0;
        char *msg = strchr(rec, ';');
        if (!msg)
            continue;
        msg++;
        char *nl = strchr(msg, '\n');
        if (nl)
            *nl = 0;
        if (!strstr(msg, "udf26") && !strstr(msg, "pktwrite") && !strstr(msg, "UDF"))
            continue;
        /* "pri,seq,usec,..." : the time since boot */
        unsigned long long usec = 0;
        sscanf(rec, "%*u,%*u,%llu", &usec);
        struct timespec up;
#ifdef CLOCK_BOOTTIME
        if (clock_gettime(CLOCK_BOOTTIME, &up) != 0)
#endif
            clock_gettime(CLOCK_MONOTONIC, &up);        /* (glibc before 2.14, Linux before 2.6.39) */
        double t = now_s() - ((double)up.tv_sec + up.tv_nsec / 1e9) + usec / 1e6;
        push_log(klog, klog_t, &nklog, msg, t);
    }
}
#endif

/* rates, history, and what is left to write */
static void derive(src_t *s)
{
    uint64_t bs = s->fuse ? num(s, "block_size") : 2048;
    uint64_t wr, rd, pend, ver = 0;
    if (!bs)
        bs = 2048;
    if (s->fuse) {
        wr = num(s, "blocks_written") * bs;
        rd = num(s, "blocks_read") * bs;
        ver = num(s, "blocks_verified") * bs;
        pend = (num(s, "dirty_blocks") + num(s, "frozen_blocks")) * bs;
    } else {
        wr = num(s, "written") * num(s, "packet") * bs;
        rd = num(s, "read") * bs;
        pend = (uint64_t)num(s, "dirty") * num(s, "packet") * bs;
    }
    if (s->have_prev && s->t > s->pt) {
        double dt = s->t - s->pt;
        /* averaged over the last RATE_WIN seconds: one sample alone swings
         * between nothing and a whole burst */
        if (s->rn == RATE_N) {
            memmove(s->rt, s->rt + 1, (RATE_N - 1) * sizeof(s->rt[0]));
            memmove(s->rwr, s->rwr + 1, (RATE_N - 1) * sizeof(s->rwr[0]));
            memmove(s->rrd, s->rrd + 1, (RATE_N - 1) * sizeof(s->rrd[0]));
            memmove(s->rver, s->rver + 1, (RATE_N - 1) * sizeof(s->rver[0]));
            s->rn--;
        }
        s->rt[s->rn] = s->t, s->rwr[s->rn] = wr, s->rrd[s->rn] = rd, s->rver[s->rn] = ver;
        s->rn++;
        int o = 0;
        while (o < s->rn - 2 && s->t - s->rt[o + 1] >= RATE_WIN)
            o++;
        double wdt = s->t - s->rt[o];
        if (o == s->rn - 1 || wdt <= 0) {     /* the first sample in the window: the previous one */
            s->wr = (double)(wr - s->pwr) / dt;
            s->rd = (double)(rd - s->prd) / dt;
            s->ver = 0;
        } else {
            s->wr = (double)(wr - s->rwr[o]) / wdt;
            s->rd = (double)(rd - s->rrd[o]) / wdt;
            s->ver = (double)(ver - s->rver[o]) / wdt;
            if (s->ver > s->rd)
                s->ver = s->rd;
        }
        if (s->fuse) {
            s->appw = (double)(num(s, "app_written") - s->pappw) / dt;
            s->appr = (double)(num(s, "app_read") - s->pappr) / dt;
            uint64_t w = num(s, "writes"), nw = num(s, "ns_write"), r = num(s, "reads"), nr = num(s, "ns_read");
            s->wlat_ms = w > s->pwrites ? (double)(nw - s->pnsw) / (double)(w - s->pwrites) / 1e6 : 0;
            s->rlat_ms = r > s->preads ? (double)(nr - s->pnsr) / (double)(r - s->preads) / 1e6 : 0;
            int k = 0;
            for (int i = 0; i < s->nkv && k < 32; i++)
                if (!strncmp(s->kv[i].k, "op_", 3) && strcmp(s->kv[i].k, "op_errors")) {
                    uint64_t v = strtoull(s->kv[i].v, NULL, 10);
                    s->oprate[k] = (double)(v - s->pops[k]) / dt;
                    s->pops[k++] = v;
                }
        }
        if (s->nh == HIST) {
            memmove(s->hw, s->hw + 1, (HIST - 1) * sizeof(double));
            memmove(s->hr, s->hr + 1, (HIST - 1) * sizeof(double));
            s->nh--;
        }
        s->hw[s->nh] = s->wr;
        s->hr[s->nh] = s->rd;
        s->nh++;
        if (s->wr > 0)
            s->avg_w = s->avg_w ? s->avg_w * 0.9 + s->wr * 0.1 : s->wr;
        if (s->ver > 0)
            s->avg_v = s->avg_v ? s->avg_v * 0.9 + s->ver * 0.1 : s->ver;
    } else if (s->fuse) {
        int k = 0;
        for (int i = 0; i < s->nkv && k < 32; i++)
            if (!strncmp(s->kv[i].k, "op_", 3) && strcmp(s->kv[i].k, "op_errors"))
                s->pops[k++] = strtoull(s->kv[i].v, NULL, 10);
    }
    /* a burst: from the first thing waiting to be written to nothing waiting */
    if (pend && !s->in_burst) {
        s->in_burst = true;
        s->burst_base = wr;
        s->burst_vbase = ver;
    } else if (!pend) {
        s->in_burst = false;
    }
    s->pt = s->t;
    s->pwr = wr;
    s->prd = rd;
    if (s->fuse) {
        s->pappw = num(s, "app_written");
        s->pappr = num(s, "app_read");
        s->pwrites = num(s, "writes");
        s->pnsw = num(s, "ns_write");
        s->preads = num(s, "reads");
        s->pnsr = num(s, "ns_read");
    }
    s->have_prev = true;
}

/* still to be written (what a commit has written already is not, though it
 * is kept until it has been verified) */
static uint64_t pending_bytes(const src_t *s)
{
    if (s->fuse)
        return (num(s, "dirty_blocks") + num(s, "frozen_blocks") - num(s, "frozen_written")) *
               (num(s, "block_size") ? num(s, "block_size") : 2048);
    return (uint64_t)num(s, "dirty") * num(s, "packet") * 2048;
}

static double burst_done(const src_t *s)
{
    if (!s->in_burst)
        return 1.0;
    double done = (double)(s->pwr - s->burst_base), left = (double)pending_bytes(s);
    return done + left > 0 ? done / (done + left) : 1.0;
}

/* How much of this burst has been read back and found right. */
static double burst_verified(const src_t *s)
{
    if (!s->in_burst)
        return 1.0;
    uint64_t bs = num(s, "block_size") ? num(s, "block_size") : 2048;
    double v = (double)(num(s, "blocks_verified") * bs - s->burst_vbase);
    double done = (double)(s->pwr - s->burst_base), left = (double)pending_bytes(s);
    return done + left > 0 ? (v < done + left ? v / (done + left) : 1.0) : 1.0;
}

/* Seconds until everything waiting is on the medium, and read back if it is
 * verified; < 0 when the speed is not known yet. */
static double burst_eta(const src_t *s)
{
    double left = (double)pending_bytes(s), t = 0;
    if (left > 0) {
        if (s->avg_w <= 1)
            return -1;
        t = left / s->avg_w;
    }
    if (s->fuse && s->in_burst && num(s, "verify")) {
        double v = s->avg_v > 1 ? s->avg_v : s->avg_w;
        double all = (double)(s->pwr - s->burst_base) + left;
        if (v <= 1)
            return -1;
        t += (1 - burst_verified(s)) * all / v;
    }
    return t;
}

/* The device under a source: /dev/srN for udf26fs, the lower device for the module. */
static const char *src_dev(const src_t *s)
{
    const char *now = get(s, "node");           /* the drive came back under another name */
    return !s->fuse ? get(s, "lower") : now && *now ? now : get(s, "device");
}

static bool same_path(const char *a, const char *b)
{
    char ra[4096], rb[4096];
    if (!a || !b || !*a || !*b)
        return false;
    if (!strcmp(a, b))
        return true;
#ifdef _WIN32
    if (!strncmp(a, "\\\\.\\", 4))          /* "\\.\D:" is D: */
        a += 4;
    if (!strncmp(b, "\\\\.\\", 4))
        b += 4;
    return realpath(a, ra) && realpath(b, rb) && !stricmp(ra, rb);
#else
    return realpath(a, ra) && realpath(b, rb) && !strcmp(ra, rb);
#endif
}

static bool wanted(const src_t *s)
{
    if (!only)
        return true;
    if (!s->nkv)
        return false;
    return same_path(only, src_dev(s)) || (s->fuse && same_path(only, get(s, "mountpoint"))) ||
           (!s->fuse && !strcmp(only, s->name));
}

/* "MATSHITA BD-MLT UJ260 1.01": the drive's INQUIRY strings, from sysfs. */
static void drive_name(const src_t *s, char *out, size_t n)
{
    char dev[4096], path[4200], v[3][64];
    static const char *f[3] = { "vendor", "model", "rev" };
    snprintf(out, n, "%s", get(s, "drive"));
    const char *d = src_dev(s);
    if (*out || !d || !*d || !realpath(d, dev) || strncmp(dev, "/dev/", 5))
        return;
    for (int i = 0; i < 3; i++) {
        v[i][0] = 0;
        snprintf(path, sizeof(path), "/sys/block/%s/device/%s", udf_dev_sr_name(dev), f[i]);
        FILE *fp = fopen(path, "r");
        if (!fp)
            return;
        if (!fgets(v[i], sizeof(v[i]), fp))
            v[i][0] = 0;
        fclose(fp);
        size_t l = strlen(v[i]);
        while (l && isspace((unsigned char)v[i][l - 1]))
            v[i][--l] = 0;
    }
    snprintf(out, n, "%s %s %s", v[0], v[1], v[2]);
}

static void collect(void)
{
    for (int i = 0; i < nsrc; i++)
        S[i].seen = false;
    scan_fuse();
    scan_kernel();
    for (int i = 0; i < nsrc; i++) {
        src_t *s = &S[i];
        if (s->fuse && s->seen)
            sample_fuse(s);
        if (!s->seen && !s->fuse)
            s->gone = true;
        if (s->nkv)
            derive(s);
    }
    /* drop what went away: a udf26fs that ended, a packet device removed */
    for (int i = 0; i < nsrc;) {
        if ((S[i].gone || !S[i].seen) && S[i].fd < 0) {
            memmove(&S[i], &S[i + 1], (size_t)(nsrc - i - 1) * sizeof(S[0]));
            nsrc--;
            if (cur >= nsrc && cur > 0)
                cur--;
        } else {
            i++;
        }
    }
    read_kmsg();
    if (only && cur < nsrc && !wanted(&S[cur]))
        for (int i = 0; i < nsrc; i++)
            if (wanted(&S[i])) {
                cur = i;
                break;
            }
}

/* ---------- formatting ---------- */

static const char *human(double b, char *out, size_t n)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    int i = 0;
    while (b >= 1000 && i < 4) {
        b /= 1000;
        i++;
    }
    snprintf(out, n, i ? "%.1f %s" : "%.0f %s", b, u[i]);
    return out;
}

static const char *dur(double s, char *out, size_t n)
{
    if (s < 0 || s > 1e7)
        snprintf(out, n, "--");
    else if (s < 60)
        snprintf(out, n, "%.0f s", s);
    else if (s < 3600)
        snprintf(out, n, "%d min %02d s", (int)s / 60, (int)s % 60);
    else
        snprintf(out, n, "%d h %02d min", (int)s / 3600, (int)s % 3600 / 60);
    return out;
}

/* ---------- once: plain text ---------- */

static void print_once(void)
{
    char a[32], b[32], c[32];

    if (!nsrc)
        printf("no udf26fs mount and no udf26 packet device\n");
    bool any = false;
    for (int i = 0; i < nsrc; i++)
        any |= wanted(&S[i]);
    if (nsrc && !any)
        printf("no udf26fs mount or udf26 packet device on %s\n", only);
    for (int i = 0; i < nsrc; i++) {
        src_t *s = &S[i];
        if (!wanted(s))
            continue;
        if (s->fuse && !s->nkv) {
            printf("udf26fs pid %d: not allowed to look (root or the mount's owner)\n", s->pid);
            continue;
        }
        char dn[200];
        drive_name(s, dn, sizeof(dn));
        if (*dn)
            printf("%s", dn);
        if (s->fuse && strtoul(get(s, "udf_rev"), NULL, 16))
            printf("%sUDF %x.%02x", *dn ? ", " : "", (unsigned)(strtoul(get(s, "udf_rev"), NULL, 16) >> 8),
                   (unsigned)(strtoul(get(s, "udf_rev"), NULL, 16) & 0xFF));
        if (*dn || (s->fuse && *get(s, "udf_rev")))
            printf("\n");
        if (s->fuse)
            printf("udf26fs pid %d: %s on %s (%s, %s) label '%s'\n", s->pid, get(s, "device"), get(s, "mountpoint"),
                   get(s, "medium"), num(s, "rw") ? "rw" : "ro", get(s, "label"));
        else
            printf("%s: on %s, %s%s, packets of %s blocks\n", s->name, get(s, "lower"), get(s, "state"),
                   num(s, "encrypted") ? ", encrypted" : "", get(s, "packet"));
        printf("  write %s/s  read %s/s  waiting %s  done %.0f%%\n", human(s->wr, a, sizeof(a)),
               human(s->rd, b, sizeof(b)), human((double)pending_bytes(s), c, sizeof(c)), burst_done(s) * 100);
        if (s->fuse)
            printf("  errors %llu  verify errors %llu  commit errors %llu  gone %llu  back %llu\n",
                   (unsigned long long)num(s, "errors"), (unsigned long long)num(s, "verify_errors"),
                   (unsigned long long)num(s, "commit_errors"), (unsigned long long)num(s, "absences"),
                   (unsigned long long)num(s, "comebacks"));
        else
            printf("  written %s packets, verified %s, written again %s, gone %s, back %s\n", get(s, "written"),
                   get(s, "verified"), get(s, "rewritten"), get(s, "absences"), get(s, "comebacks"));
    }
}

/* ---------- the screen ---------- */

static int rows = 24, cols = 80;
static char *fb;
static size_t fbn, fbcap;
static volatile sig_atomic_t resized = 1, stop;
static bool tty_raw;

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(fb + fbn, fbcap - fbn, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < fbcap - fbn) {
            fbn += (size_t)n;
            return;
        }
        fbcap = fbcap * 2 + (n > 0 ? (size_t)n : 0) + 4096;
        fb = realloc(fb, fbcap);
        if (!fb)
            exit(1);
    }
}

#define AT(r, c)   out("\033[%d;%dH", (r) + 1, (c) + 1)
#define FG(n)      out("\033[38;5;%dm", n)
#define BOLD       out("\033[1m")
#define RESET      out("\033[0m")

enum { C_BOX = 24, C_TITLE = 81, C_TEXT = 252, C_DIM = 244, C_KEY = 208, C_OK = 78, C_WARN = 220, C_BAD = 203,
       C_GONE = 170, C_W = 209, C_R = 117 };

/* text of at most w columns (UTF-8 aware) */
static void text(const char *s, int w)
{
    int col = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && col < w) {
        int len = *p < 0x80 ? 1 : *p < 0xE0 ? 2 : *p < 0xF0 ? 3 : 4;
        if (*p < 0x20) {
            p++;
            continue;
        }
        out("%.*s", len, (const char *)p);
        p += len;
        col++;
    }
}

static void box(int r, int c, int h, int w, const char *title, int color)
{
    if (h < 2 || w < 4)
        return;
    FG(C_BOX);
    AT(r, c);
    out("╭─");
    FG(color);
    BOLD;
    text(title, w - 6);
    RESET;
    FG(C_BOX);
    int tl = (int)strlen(title) + 2;
    for (int i = tl; i < w - 1; i++)
        out("─");
    out("╮");
    for (int i = 1; i < h - 1; i++) {
        AT(r + i, c);
        out("│");
        AT(r + i, c + w - 1);
        out("│");
    }
    AT(r + h - 1, c);
    out("╰");
    for (int i = 1; i < w - 1; i++)
        out("─");
    out("╯");
    RESET;
}

/* a bar of w cells, green to red along it, as btop draws them */
static void bar(int r, int c, int w, double frac)
{
    static const int grad[] = { 41, 42, 77, 113, 149, 185, 221, 215, 209, 203, 197, 196 };
    if (frac < 0)
        frac = 0;
    if (frac > 1)
        frac = 1;
    int full = (int)(frac * w + 0.5);
    AT(r, c);
    for (int i = 0; i < w; i++) {
        if (i < full) {
            FG(grad[i * 12 / (w ? w : 1)]);
            out("■");
        } else {
            FG(238);
            out("■");
        }
    }
    RESET;
}

/* a graph of the history, h rows high, newest on the right */
static void graph(int r, int c, int h, int w, const double *v, int n, double max, int color)
{
    static const char *lv[] = { " ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
    if (max <= 0)
        max = 1;
    for (int row = 0; row < h; row++) {
        AT(r + row, c);
        FG(color);
        for (int x = 0; x < w; x++) {
            int i = n - w + x;
            double val = i >= 0 ? v[i] : 0;
            double cells = val / max * h;           /* how many rows it fills */
            double here = cells - (h - 1 - row);
            int e = here >= 1 ? 8 : here <= 0 ? 0 : (int)(here * 8);
            out("%s", lv[e]);
        }
    }
    RESET;
}

static void kv_line(int r, int c, int w, const char *k, const char *v, int color)
{
    AT(r, c);
    FG(C_DIM);
    text(k, w);
    int kl = (int)strlen(k);
    if (kl < w) {
        AT(r, c + kl + 1);
        FG(color);
        text(v, w - kl - 1);
    }
    RESET;
}

static int log_color(const char *m)
{
    char low[LOGLEN];
    size_t i;
    for (i = 0; m[i] && i < sizeof(low) - 1; i++)
        low[i] = (char)tolower((unsigned char)m[i]);
    low[i] = 0;
    if (strstr(low, "error") || strstr(low, "fail") || strstr(low, "cannot") || strstr(low, "lost") ||
        strstr(low, "differ") || strstr(low, "damag"))
        return C_BAD;
    if (strstr(low, "gone") || strstr(low, "back") || strstr(low, "waiting") || strstr(low, "came back"))
        return C_GONE;
    if (strstr(low, "warn") || strstr(low, "retry") || strstr(low, "again") || strstr(low, "slow") ||
        strstr(low, "read-only"))
        return C_WARN;
    if (strstr(low, "mounted") || strstr(low, "write speed") || strstr(low, "removed"))
        return C_OK;
    return C_TEXT;
}

static void draw_log(int r, int c, int h, int w, char (*log)[LOGLEN], const double *lt, int n, const char *empty)
{
    if (!n && empty) {
        AT(r, c);
        FG(C_DIM);
        text(empty, w);
        RESET;
        return;
    }
    int first = n > h ? n - h : 0;
    for (int i = first, row = 0; i < n; i++, row++) {
        time_t t = (time_t)lt[i];
        struct tm tm;
        localtime_r(&t, &tm);
        AT(r + row, c);
        FG(C_DIM);
        out("%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
        FG(log_color(log[i]));
        text(log[i], w - 9);
        RESET;
    }
}

static void draw(void)
{
    char a[32], b[32], d[32], e[64];
    double tnow = now_s();

    fbn = 0;
    out("\033[H\033[2J");
    /* the top line: sources */
    AT(0, 0);
    FG(C_TITLE);
    BOLD;
    out("udf26top");
    RESET;
    FG(C_DIM);
    out(" %s ", UDF_VERSION);
    int tabs = 10 + (int)strlen(UDF_VERSION);
    for (int i = 0; i < nsrc; i++) {
        src_t *s = &S[i];
        if (!wanted(s))
            continue;
        tabs += 4 + (int)strlen(s->fuse ? (s->nkv ? get(s, "mountpoint") : "(not allowed)") : get(s, "lower")) +
                (s->fuse ? 8 : (int)strlen(s->name));
        if (i == cur) {
            out("\033[7m");
            FG(C_KEY);
        } else {
            FG(C_TEXT);
        }
        if (s->fuse)
            out(" %d:udf26fs %s ", i + 1, s->nkv ? get(s, "mountpoint") : "(not allowed)");
        else
            out(" %d:%s %s ", i + 1, s->name, get(s, "lower"));
        RESET;
    }
    time_t tt = (time_t)tnow;
    struct tm tm;
    localtime_r(&tt, &tm);
    /* the drive and the UDF revision of the one shown, right of the tabs */
    if (nsrc && cur < nsrc) {
        char dn[200], info[260];
        drive_name(&S[cur], dn, sizeof(dn));
        unsigned rev = S[cur].fuse ? (unsigned)strtoul(get(&S[cur], "udf_rev"), NULL, 16) : 0;
        if (rev)
            snprintf(info, sizeof(info), "%s%sUDF %x.%02x", dn, *dn ? " · " : "", rev >> 8, rev & 0xFF);
        else
            snprintf(info, sizeof(info), "%s", dn);
        int len = 0;
        for (const unsigned char *p = (const unsigned char *)info; *p; p++)
            len += (*p & 0xC0) != 0x80;
        int at = cols - 9 - 2 - len;
        if (at < tabs + 1)
            at = tabs + 1;
        if (*info && at < cols - 11) {
            AT(0, at);
            FG(C_KEY);
            text(info, cols - 11 - at);
        }
    }
    AT(0, cols - 9);
    FG(C_DIM);
    out("%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    RESET;

    if (!nsrc) {
        box(1, 0, rows - 2, cols, "nothing to watch", C_TITLE);
        AT(3, 2);
        FG(C_TEXT);
        text("No udf26fs mount and no udf26 packet device. Mount one: it appears here.", cols - 4);
        draw_log(5, 2, rows - 8, cols - 4, klog, klog_t, nklog,
                 kmsg_fd < 0 ? "(the module's messages need root, or dmesg not restricted)" : NULL);
        goto keys;
    }

    src_t *s = &S[cur];
    int top = 1, lw = cols / 2, rw = cols - lw;
    int h1 = 9;                                 /* medium | speed */
    int h2 = 10;                                /* cache | commands + errors */
    if (rows < 30)
        h2 = 8;

    /* medium */
    box(top, 0, h1, lw, "medium", C_TITLE);
    {
        int r = top + 1, c = 2, w = lw - 4;
        bool absent = s->fuse ? num(s, "absent") : !strcmp(get(s, "state"), "absent");
        bool failed = !s->fuse && !strcmp(get(s, "state"), "failed");
        if (s->fuse) {
            snprintf(e, sizeof(e), "%s", src_dev(s));
            kv_line(r++, c, w, "device", e, C_TEXT);
            kv_line(r++, c, w, "medium", get(s, "medium"), C_TEXT);
            snprintf(e, sizeof(e), "'%s' %s", get(s, "label"), num(s, "rw") ? "read-write" : "read-only");
            kv_line(r++, c, w, "volume", e, num(s, "rw") ? C_OK : C_WARN);
        } else {
            kv_line(r++, c, w, "drive", get(s, "lower"), C_TEXT);
            snprintf(e, sizeof(e), "profile %sh, packets of %s blocks%s", get(s, "profile"), get(s, "packet"),
                     num(s, "encrypted") ? ", encrypted" : "");
            kv_line(r++, c, w, "medium", e, C_TEXT);
            kv_line(r++, c, w, "access", num(s, "ro") ? "read-only" : "read-write", num(s, "ro") ? C_WARN : C_OK);
        }
        snprintf(e, sizeof(e), "%s  (gone %llu, back %llu)",
                 failed ? "DID NOT COME BACK" : absent ? ((int)tnow % 2 ? "GONE: waiting" : "") : "present",
                 (unsigned long long)num(s, "absences"), (unsigned long long)num(s, "comebacks"));
        kv_line(r++, c, w, "state", e, failed || absent ? C_GONE : C_OK);
        if (s->fuse && num(s, "total_blocks")) {
            double tot = (double)num(s, "total_blocks"), fr = (double)num(s, "free_blocks"), bs = (double)num(s, "block_size");
            snprintf(e, sizeof(e), "%s used of %s", human((tot - fr) * bs, a, sizeof(a)), human(tot * bs, b, sizeof(b)));
            kv_line(r++, c, w, "space", e, C_TEXT);
            bar(r++, c, w, (tot - fr) / tot);
        } else if (!s->fuse) {
            snprintf(e, sizeof(e), "%s", human((double)num(s, "blocks") * 2048, a, sizeof(a)));
            kv_line(r++, c, w, "size", e, C_TEXT);
        }
    }

    /* speed */
    box(top, lw, h1, rw, "speed", C_TITLE);
    {
        int c = lw + 2, w = rw - 4;
        double max = 1;
        for (int i = 0; i < s->nh; i++) {
            if (s->hw[i] > max) max = s->hw[i];
            if (s->hr[i] > max) max = s->hr[i];
        }
        /* one line each, cut at the panel's edge (never into the next panel) */
        char ln[160];
        int x = c, left = w;
        snprintf(ln, sizeof(ln), "▲ write %s/s", human(s->wr, a, sizeof(a)));
        AT(top + 1, x);
        FG(C_W);
        text(ln, left);
        left -= (int)strlen(ln) - 2;    /* ▲ is 3 bytes, 1 column */
        x = c + w - left;
        if (left > 3) {
            if (s->fuse)
                snprintf(ln, sizeof(ln), "   ▼ read %s/s (fs %s, vr %s)", human(s->rd, a, sizeof(a)),
                         human(s->rd - s->ver, b, sizeof(b)), human(s->ver, d, sizeof(d)));
            else
                snprintf(ln, sizeof(ln), "   ▼ read %s/s", human(s->rd, a, sizeof(a)));
            AT(top + 1, x);
            FG(C_R);
            text(ln, left);
        }
        if (s->fuse) {
            snprintf(ln, sizeof(ln), "apps: wr %s/s, rd %s/s (%.0f s avg)", human(s->appw, a, sizeof(a)),
                     human(s->appr, b, sizeof(b)), RATE_WIN);
            AT(top + 2, c);
            FG(C_DIM);
            text(ln, w);
        }
        RESET;
        int gh = (h1 - 4) / 2;
        graph(top + 3, c, gh, w, s->hw, s->nh, max, C_W);
        graph(top + 3 + gh, c, h1 - 4 - gh, w, s->hr, s->nh, max, C_R);
    }

    /* cache: what is waiting, how much is done, when it will be */
    int r2 = top + h1;
    box(r2, 0, h2, lw, "cache and what is left", C_TITLE);
    {
        int r = r2 + 1, c = 2, w = lw - 4;
        double pend = (double)pending_bytes(s), done = burst_done(s);
        double eta = burst_eta(s);
        snprintf(e, sizeof(e), "%s (%.0f%% BURST WR)", human(pend, a, sizeof(a)), done * 100);
        kv_line(r++, c, w, "to write", e, pend > 0 ? C_WARN : C_OK);
        bar(r++, c, w, done);
        if (s->fuse && num(s, "verify")) {
            double vd = burst_verified(s);
            snprintf(e, sizeof(e), "%.0f%% BURST VR, %s/s", vd * 100,
                     human(s->ver, a, sizeof(a)));
            kv_line(r++, c, w, "verified", e, vd < 1 ? C_WARN : C_OK);
            bar(r++, c, w, vd);
        }
        kv_line(r++, c, w, "ETA", s->in_burst ? dur(eta, d, sizeof(d)) : "nothing waiting", s->in_burst ? C_KEY : C_OK);
        if (s->fuse) {
            snprintf(e, sizeof(e), "%s dirty, %s being committed",
                     human((double)num(s, "dirty_blocks") * num(s, "block_size"), a, sizeof(a)),
                     human((double)num(s, "frozen_blocks") * num(s, "block_size"), b, sizeof(b)));
            kv_line(r++, c, w, "blocks", e, C_TEXT);
            snprintf(e, sizeof(e), "%s in RAM, %s spilled, %s read cache",
                     human((double)num(s, "ram_dirty_bytes"), a, sizeof(a)), human((double)num(s, "spill_bytes"), b, sizeof(b)),
                     human((double)num(s, "clean_bytes"), d, sizeof(d)));
            kv_line(r++, c, w, "buffers", e, C_TEXT);
            if (r < r2 + h2 - 1) {
                snprintf(e, sizeof(e), "epoch %s, on the medium up to %s, %s commits", get(s, "epoch"),
                         get(s, "committed_epoch"), get(s, "commits"));
                kv_line(r++, c, w, "commits", e, C_TEXT);
            }
        } else {
            snprintf(e, sizeof(e), "%s of %s packets gathered", get(s, "dirty"), get(s, "max_dirty"));
            kv_line(r++, c, w, "packets", e, C_TEXT);
            bar(r++, c, w, num(s, "max_dirty") ? (double)num(s, "dirty") / (double)num(s, "max_dirty") : 0);
            snprintf(e, sizeof(e), "%s written, %s verified, %s filled in", get(s, "written"), get(s, "verified"),
                     get(s, "filled"));
            kv_line(r++, c, w, "done", e, C_TEXT);
        }
    }

    /* commands and errors */
    box(r2, lw, h2, rw, "commands and errors", C_TITLE);
    {
        int r = r2 + 1, c = lw + 2, w = rw - 4;
        if (s->fuse) {
            snprintf(e, sizeof(e), "%s reads %.1f ms, %s writes %.1f ms, %s syncs", get(s, "reads"), s->rlat_ms,
                     get(s, "writes"), s->wlat_ms, get(s, "syncs"));
            kv_line(r++, c, w, "medium", e, C_TEXT);
            /* the busiest operations */
            int idx[32], k = 0;
            for (int i = 0; i < s->nkv && k < 32; i++)
                if (!strncmp(s->kv[i].k, "op_", 3) && strcmp(s->kv[i].k, "op_errors"))
                    idx[k++] = i;
            AT(r, c);
            int col = 0, shown = 0;
            for (int pass = 0; pass < k && shown < 12; pass++) {
                int best = -1;
                for (int j = 0; j < k; j++)
                    if (idx[j] >= 0 && (best < 0 || strtoull(s->kv[idx[j]].v, NULL, 10) > strtoull(s->kv[idx[best]].v, NULL, 10)))
                        best = j;
                if (best < 0 || !strtoull(s->kv[idx[best]].v, NULL, 10))
                    break;
                char cell[256];
                snprintf(cell, sizeof(cell), "%s %s", s->kv[idx[best]].k + 3, s->kv[idx[best]].v);
                int cw = (int)strlen(cell) + (s->oprate[best] >= 0.5 ? 8 : 0) + 2;
                if (col + cw > w) {
                    if (++r >= r2 + h2 - 4)
                        break;
                    col = 0;
                    AT(r, c);
                }
                FG(C_DIM);
                out("%s ", s->kv[idx[best]].k + 3);
                FG(C_TEXT);
                out("%s", s->kv[idx[best]].v);
                if (s->oprate[best] >= 0.5) {
                    FG(C_OK);
                    out(" %.0f/s", s->oprate[best]);
                }
                out("  ");
                col += cw;
                idx[best] = -1;
                shown++;
            }
            RESET;
            r = r2 + h2 - 4;
            uint64_t errs = num(s, "errors") + num(s, "verify_errors") + num(s, "commit_errors") + num(s, "op_errors");
            snprintf(e, sizeof(e), "%s medium, %s read back wrong, %s commits, %s answered", get(s, "errors"),
                     get(s, "verify_errors"), get(s, "commit_errors"), get(s, "op_errors"));
            kv_line(r++, c, w, "errors", e, errs ? C_BAD : C_OK);
            snprintf(e, sizeof(e), "%s refused in damaged zones, %s waits for room, %s verified",
                     get(s, "zone_refusals"), get(s, "throttle_waits"),
                     human((double)num(s, "blocks_verified") * num(s, "block_size"), a, sizeof(a)));
            kv_line(r++, c, w, "also", e, num(s, "zone_refusals") ? C_WARN : C_DIM);
        } else {
            snprintf(e, sizeof(e), "%s blocks read, %s packets written", get(s, "read"), get(s, "written"));
            kv_line(r++, c, w, "commands", e, C_TEXT);
            snprintf(e, sizeof(e), "%s packets verified after writing", get(s, "verified"));
            kv_line(r++, c, w, "verify", e, C_TEXT);
            snprintf(e, sizeof(e), "%s packets read to fill in", get(s, "filled"));
            kv_line(r++, c, w, "fill-in", e, C_TEXT);
            snprintf(e, sizeof(e), "%s written again, last error %s", get(s, "rewritten"), get(s, "error"));
            kv_line(r++, c, w, "errors", e, num(s, "rewritten") || num(s, "error") ? C_BAD : C_OK);
        }
    }

    /* messages */
    {
        int r3 = r2 + h2, h3 = rows - r3 - 1;
        if (h3 >= 3) {
            box(r3, 0, h3, cols, s->fuse ? "messages (udf26fs)" : "messages (kernel: udf26, pktwrite)", C_TITLE);
            if (s->fuse)
                draw_log(r3 + 1, 2, h3 - 2, cols - 4, s->log, s->log_t, s->nlog, "(no messages yet)");
            else
                draw_log(r3 + 1, 2, h3 - 2, cols - 4, klog, klog_t, nklog,
                         kmsg_fd < 0 ? "(the module's messages need root, or dmesg not restricted)" : "(no messages yet)");
        }
    }
keys:
    AT(rows - 1, 0);
    FG(C_KEY);
    out("q");
    FG(C_DIM);
    out(" quit  ");
    FG(C_KEY);
    out("tab ←→");
    FG(C_DIM);
    out(" mount  ");
    FG(C_KEY);
    out("p");
    FG(C_DIM);
    out(" pause");
    RESET;
    if (fwrite(fb, 1, fbn, stdout) != fbn)
        stop = 1;
    fflush(stdout);
}

static void on_stop(int sig) { (void)sig; stop = 1; }

#ifdef _WIN32
static HANDLE con_in, con_out;
static DWORD in0, out0;
static UINT cp0;

static bool term_raw(void)
{
    con_in = GetStdHandle(STD_INPUT_HANDLE);
    con_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(con_in, &in0) || !GetConsoleMode(con_out, &out0))
        return false;
    if (!SetConsoleMode(con_out, out0 | ENABLE_PROCESSED_OUTPUT | 0x0004 /* ..._VIRTUAL_TERMINAL_PROCESSING */))
        return false;                   /* a console older than Windows 10's */
    cp0 = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleMode(con_in, ENABLE_PROCESSED_INPUT | ENABLE_WINDOW_INPUT | 0x0080 /* ENABLE_EXTENDED_FLAGS */);
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    return true;
}

static void term_restore(void)
{
    SetConsoleMode(con_in, in0);
    SetConsoleMode(con_out, out0);
    SetConsoleOutputCP(cp0);
}

static void term_size(void)
{
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!GetConsoleScreenBufferInfo(con_out, &i))
        return;
    int r = i.srWindow.Bottom - i.srWindow.Top + 1, c = i.srWindow.Right - i.srWindow.Left + 1;
    if (r > 0 && c > 0) {
        rows = r;
        cols = c;
    }
}

/* keys pressed within 100 ms, as a terminal sends them */
static int term_keys(char *k, int n)
{
    int have = 0;
    INPUT_RECORD ev;
    DWORD got;
    if (WaitForSingleObject(con_in, 100) != WAIT_OBJECT_0)
        return 0;
    while (have + 3 <= n && PeekConsoleInputW(con_in, &ev, 1, &got) && got && ReadConsoleInputW(con_in, &ev, 1, &got)) {
        if (ev.EventType == WINDOW_BUFFER_SIZE_EVENT)
            resized = 1;
        if (ev.EventType != KEY_EVENT || !ev.Event.KeyEvent.bKeyDown)
            continue;
        WORD v = ev.Event.KeyEvent.wVirtualKeyCode;
        WCHAR ch = ev.Event.KeyEvent.uChar.UnicodeChar;
        if (v == VK_LEFT || v == VK_RIGHT) {
            k[have++] = 27;
            k[have++] = '[';
            k[have++] = v == VK_RIGHT ? 'C' : 'D';
        } else if (ch && ch < 128) {
            k[have++] = (char)ch;
        }
    }
    return have;
}
#else
static struct termios tio0;
static void on_winch(int sig) { (void)sig; resized = 1; }

static bool term_raw(void)
{
    tcgetattr(0, &tio0);
    struct termios t = tio0;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &t);
    signal(SIGWINCH, on_winch);
    return true;
}

static void term_restore(void) { tcsetattr(0, TCSANOW, &tio0); }

static void term_size(void)
{
    struct winsize ws;
    if (!ioctl(1, TIOCGWINSZ, &ws) && ws.ws_row && ws.ws_col) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    }
}

/* keys pressed within 100 ms */
static int term_keys(char *k, int n)
{
    struct pollfd p = { 0, POLLIN, 0 };
    return poll(&p, 1, 100) > 0 ? (int)read(0, k, (size_t)n) : 0;
}
#endif

static void restore(void)
{
    if (tty_raw) {
        printf("\033[0m\033[?25h\033[?1049l");
        fflush(stdout);
        term_restore();
    }
}

static void usage(void)
{
    printf("Usage: udf26top [-d SECONDS] [--once] [DEVICE|MOUNTPOINT]\n"
           "Shows what every udf26fs mount and every udf26 packet device is doing: speed,\n"
           "buffers, commands, errors, what is left to write and its ETA, and the messages.\n"
           "  -d, --delay S   refresh every S seconds (default 1)\n"
           "  -1, --once      print the state once as plain text and exit\n"
           "  -V, --version   show the version\n"
           "  DEVICE|MOUNTPOINT  watch only that one (e.g. /dev/sr1 or /mnt/dvd)\n"
           "Keys: q quit, tab or arrows another mount, p pause.\n"
           "udf26fs mounts are seen by root and by their owner; the module's messages\n"
           "need root (or dmesg not restricted).\n");
}

int main(int argc, char **argv)
{
    double delay = 1.0;
    bool once = false;
    static const struct option lo[] = {
        { "delay", required_argument, 0, 'd' }, { "once", no_argument, 0, '1' },
        { "version", no_argument, 0, 'V' }, { "help", no_argument, 0, 'h' }, { 0, 0, 0, 0 },
    };
    int ch;
    while ((ch = getopt_long(argc, argv, "d:1Vh", lo, NULL)) != -1) {
        switch (ch) {
        case 'd': delay = atof(optarg); if (delay < 0.2) delay = 0.2; break;
        case '1': once = true; break;
        case 'V': printf("udf26top %s\n", UDF_VERSION); return 0;
        case 'h': usage(); return 0;
        default: usage(); return 2;
        }
    }
    if (optind < argc)
        only = argv[optind];

    if (once || !isatty(1)) {
        collect();
        usleep(1000000);
        collect();                      /* two samples: the rates */
        print_once();
        return 0;
    }

    if (!term_raw()) {
        fprintf(stderr, "udf26top: this console cannot draw it (Windows 10 or later); udf26top --once shows it as text\n");
        return 1;
    }
    tty_raw = true;
    atexit(restore);
    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    printf("\033[?1049h\033[?25l");

    bool paused = false;
    double next = 0;
    while (!stop) {
        if (resized) {
            resized = 0;
            term_size();
            next = 0;
        }
        if (now_s() >= next) {
            if (!paused)
                collect();
            draw();
            next = now_s() + delay;
        }
        char k[8];
        int n = term_keys(k, sizeof(k));
        {
            for (int i = 0; i < n; i++) {
                if (k[i] == 'q' || (k[i] == 27 && n == 1))
                    stop = 1;
                else if (k[i] == '\t' || (k[i] == 27 && i + 2 < n && k[i + 2] == 'C')) {
                    for (int k = 0; nsrc && k < nsrc; k++) { cur = (cur + 1) % nsrc; if (wanted(&S[cur])) break; }
                    next = 0;
                    i += k[i] == 27 ? 2 : 0;
                } else if (k[i] == 27 && i + 2 < n && k[i + 2] == 'D') {
                    for (int k = 0; nsrc && k < nsrc; k++) { cur = (cur + nsrc - 1) % nsrc; if (wanted(&S[cur])) break; }
                    next = 0;
                    i += 2;
                } else if (k[i] == 'p') {
                    paused = !paused;
                } else if (k[i] >= '1' && k[i] <= '9' && k[i] - '1' < nsrc) {
                    cur = k[i] - '1';
                    next = 0;
                }
            }
        }
    }
    return 0;
}
