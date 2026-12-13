/*
 * mon.c - udf26fs's side of udf26top: the counters and the last messages,
 * over the abstract Unix socket "@udf26fs.<pid>", on Windows the named pipe
 * "\\.\pipe\udf26fs.<pid>" (see udf_mon.h).
 *
 * Copyright (C) 2026 madgusmx
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <sddl.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include "udf_mon.h"

/* a client: a socket; on Windows, a HANDLE of the named pipe */
typedef intptr_t conn_t;

#ifdef _WIN32
static ssize_t conn_send(conn_t c, const char *b, size_t n)
{
    DWORD w;
    return WriteFile((HANDLE)c, b, (DWORD)n, &w, NULL) ? (ssize_t)w : -1;
}
static ssize_t conn_recv(conn_t c, char *b, size_t n)
{
    DWORD r;
    return ReadFile((HANDLE)c, b, (DWORD)n, &r, NULL) ? (ssize_t)r : -1;
}
static void conn_close(conn_t c)
{
    DisconnectNamedPipe((HANDLE)c);
    CloseHandle((HANDLE)c);
}
#else
static ssize_t conn_send(conn_t c, const char *b, size_t n) { return send((int)c, b, n, MSG_NOSIGNAL); }
static ssize_t conn_recv(conn_t c, char *b, size_t n) { return recv((int)c, b, n, 0); }
static void conn_close(conn_t c) { close((int)c); }
#endif

atomic_uint_fast64_t udf_mon_ops[MON_NOPS];
atomic_uint_fast64_t udf_mon_op_errors;
char udf_mon_drive[96];
atomic_uint_fast64_t udf_mon_app_read, udf_mon_app_written;

static const char *const op_names[MON_NOPS] = {
    "lookup", "getattr", "setattr", "readlink", "mknod", "mkdir", "symlink", "link",
    "unlink", "rmdir", "rename", "open", "create", "read", "write", "flush",
    "release", "fsync", "opendir", "readdir", "releasedir", "statfs", "forget",
};

#define LOG_LINES 512
#define LOG_LEN   240
#define MAX_CLIENTS 4

static struct {
    udf_fs_t   *fs;
    char        device[256], mountpoint[256];
    uid_t       owner;
    uint64_t    start_ms;
    int         out_fd;             /* where stderr went before */
    pthread_mutex_t mu;             /* the ring below */
    uint64_t    seq;                /* messages so far */
    struct { uint64_t ms; char text[LOG_LEN]; } ring[LOG_LINES];
    atomic_int  clients;
    pthread_t   log_thread;
    bool        logging;
} M = { .mu = PTHREAD_MUTEX_INITIALIZER, .out_fd = -1 };

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void keep_line(const char *s, size_t n)
{
    pthread_mutex_lock(&M.mu);
    unsigned i = (unsigned)(M.seq % LOG_LINES);
    if (n >= LOG_LEN)
        n = LOG_LEN - 1;
    memcpy(M.ring[i].text, s, n);
    M.ring[i].text[n] = 0;
    M.ring[i].ms = now_ms();
    M.seq++;
    pthread_mutex_unlock(&M.mu);
}

/* stderr goes through a pipe: each line kept, then passed on */
static void *log_main(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[4096], line[LOG_LEN * 2];
    size_t have = 0;

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        if (M.out_fd >= 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(M.out_fd, buf + off, (size_t)(n - off));
                if (w <= 0)
                    break;
                off += w;
            }
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {       /* a progress line ends at \r */
                if (have)
                    keep_line(line, have);
                have = 0;
            } else if (have < sizeof(line) - 1) {
                line[have++] = c;
            }
        }
    }
    return NULL;
}

static void put(conn_t fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(conn_t fd, const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(b) - 1)
        n = (int)sizeof(b) - 1;
    for (int off = 0; off < n;) {
        ssize_t w = conn_send(fd, b + off, (size_t)(n - off));
        if (w <= 0)
            return;
        off += (int)w;
    }
}

static void answer_stats(conn_t fd)
{
    char *b = malloc(8192);
    if (b) {
        udf_fs_monitor(M.fs, b, 8192);
        put(fd, "%s", b);
        free(b);
    }
    put(fd, "version %s\npid %d\ndevice %s\nmountpoint %s\nuptime_ms %llu\n", UDF_VERSION, (int)getpid(),
        M.device, M.mountpoint, (unsigned long long)(now_ms() - M.start_ms));
    if (*udf_mon_drive)
        put(fd, "drive %s\n", udf_mon_drive);
    for (int i = 0; i < MON_NOPS; i++)
        put(fd, "op_%s %llu\n", op_names[i], (unsigned long long)atomic_load(&udf_mon_ops[i]));
    put(fd, "op_errors %llu\napp_read %llu\napp_written %llu\n", (unsigned long long)atomic_load(&udf_mon_op_errors),
        (unsigned long long)atomic_load(&udf_mon_app_read), (unsigned long long)atomic_load(&udf_mon_app_written));
    pthread_mutex_lock(&M.mu);
    uint64_t seq = M.seq;
    pthread_mutex_unlock(&M.mu);
    put(fd, "log_seq %llu\nend\n", (unsigned long long)seq);
}

static void answer_log(conn_t fd, uint64_t after)
{
    pthread_mutex_lock(&M.mu);
    uint64_t first = M.seq > LOG_LINES ? M.seq - LOG_LINES : 0;
    if (after < first)
        after = first;
    uint64_t n = M.seq - after;
    char (*copy)[LOG_LEN] = n ? malloc(n * LOG_LEN) : NULL;
    uint64_t *ms = n ? malloc(n * sizeof(*ms)) : NULL;
    if (copy && ms)
        for (uint64_t s = after; s < M.seq; s++) {
            memcpy(copy[s - after], M.ring[s % LOG_LINES].text, LOG_LEN);
            ms[s - after] = M.ring[s % LOG_LINES].ms;
        }
    else
        n = 0;
    pthread_mutex_unlock(&M.mu);
    for (uint64_t i = 0; i < n; i++)
        put(fd, "%llu %llu %s\n", (unsigned long long)(after + i + 1), (unsigned long long)ms[i], copy[i]);
    free(copy);
    free(ms);
    put(fd, "end\n");
}

static void *client_main(void *arg)
{
    conn_t fd = (intptr_t)arg;
    char req[128];
    size_t have = 0;

    for (;;) {
        ssize_t n = conn_recv(fd, req + have, sizeof(req) - 1 - have);
        if (n <= 0)
            break;
        have += (size_t)n;
        req[have] = 0;
        char *nl;
        while ((nl = strchr(req, '\n'))) {
            *nl = 0;
            if (!strcmp(req, "stats"))
                answer_stats(fd);
            else if (!strncmp(req, "log ", 4))
                answer_log(fd, strtoull(req + 4, NULL, 10));
            else
                put(fd, "error unknown request\nend\n");
            size_t used = (size_t)(nl + 1 - req);
            memmove(req, nl + 1, have - used + 1);
            have -= used;
        }
        if (have >= sizeof(req) - 1)
            break;                      /* a request too long: not ours */
    }
    conn_close(fd);
    atomic_fetch_sub(&M.clients, 1);
    return NULL;
}

/* a thread; detached, unless *th is wanted to join it */
static int spawn(void *(*fn)(void *), void *arg, pthread_t *th)
{
    pthread_t t;
    int e = pthread_create(&t, NULL, fn, arg);
    if (!e && th)
        *th = t;
    else if (!e)
        pthread_detach(t);
    return -e;
}

#ifdef _WIN32
/* One more instance of the pipe. Whoever mounted may look (udf26fs often
 * runs elevated, udf26top not), administrators and the system; nobody over
 * the network. */
static HANDLE pipe_instance(bool first)
{
    char name[64];
    snprintf(name, sizeof(name), "\\\\.\\pipe\\" UDF_MON_PREFIX "%d", (int)getpid());

    HANDLE tok, h = INVALID_HANDLE_VALUE;
    union { TOKEN_USER u; char b[256]; } tu;
    DWORD n;
    char *sid = NULL, sddl[320];
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (!GetTokenInformation(tok, TokenUser, &tu, sizeof(tu), &n) || !ConvertSidToStringSidA(tu.u.User.Sid, &sid))
            sid = NULL;
        CloseHandle(tok);
    }
    if (!sid)
        return INVALID_HANDLE_VALUE;
    snprintf(sddl, sizeof(sddl), "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%s)", sid);
    LocalFree(sid);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    if (ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) {
        h = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                             MAX_CLIENTS + 1, 16384, 512, 0, &sa);
        LocalFree(sa.lpSecurityDescriptor);
    }
    return h;
}

static void *listen_main(void *arg)
{
    HANDLE h = (HANDLE)arg;

    for (;;) {
        if (h == INVALID_HANDLE_VALUE) {    /* all taken: wait for one to leave */
            Sleep(500);
            h = pipe_instance(false);
            continue;
        }
        if (!ConnectNamedPipe(h, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(h);                 /* came and went */
            h = pipe_instance(false);
            continue;
        }
        HANDLE c = h;
        bool full = atomic_fetch_add(&M.clients, 1) >= MAX_CLIENTS;
        if (full || spawn(client_main, (void *)c, NULL)) {
            conn_close((conn_t)c);
            atomic_fetch_sub(&M.clients, 1);
        }
        h = pipe_instance(false);
    }
    return NULL;
}

static int listen_start(void)
{
    HANDLE h = pipe_instance(true);
    if (h == INVALID_HANDLE_VALUE)
        return -udf_win_errno(GetLastError());
    int e = spawn(listen_main, (void *)h, NULL);
    if (e)
        CloseHandle(h);
    return e;
}
#else
static void *listen_main(void *arg)
{
    int ls = (int)(intptr_t)arg;

    for (;;) {
        int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            break;
        }
        struct ucred cr;
        socklen_t cl = sizeof(cr);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) ||
            (cr.uid != 0 && cr.uid != geteuid() && cr.uid != getuid() && cr.uid != M.owner)) {
            close(fd);                  /* not root, not the mount's owner */
            continue;
        }
        if (atomic_fetch_add(&M.clients, 1) >= MAX_CLIENTS) {
            atomic_fetch_sub(&M.clients, 1);
            close(fd);
            continue;
        }
        if (spawn(client_main, (void *)(intptr_t)fd, NULL)) {
            close(fd);
            atomic_fetch_sub(&M.clients, 1);
        }
    }
    return NULL;
}

static int listen_start(void)
{
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0)
        return -errno;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int n = snprintf(a.sun_path + 1, sizeof(a.sun_path) - 1, UDF_MON_PREFIX "%d", (int)getpid());
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
    if (bind(ls, (struct sockaddr *)&a, len) || listen(ls, 4) || spawn(listen_main, (void *)(intptr_t)ls, NULL)) {
        int e = -errno;
        close(ls);
        return e ? e : -EIO;
    }
    return 0;
}
#endif

#ifdef _WIN32
static int make_pipe(int p[2]) { return _pipe(p, 4096, _O_BINARY | _O_NOINHERIT); }
static int dup_out(int fd) { return _dup(fd); }
#else
static int make_pipe(int p[2]) { return pipe2(p, O_CLOEXEC); }
static int dup_out(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }
#endif

int udf_mon_start(udf_fs_t *fs, const char *device, const char *mountpoint, uid_t owner)
{
    M.fs = fs;
    M.owner = owner;
    M.start_ms = now_ms();
    snprintf(M.device, sizeof(M.device), "%s", device ? device : "");
#ifdef _WIN32
    char *abs = mountpoint ? realpath(mountpoint, NULL) : NULL;
    snprintf(M.mountpoint, sizeof(M.mountpoint), "%s", abs ? abs : mountpoint ? mountpoint : "");
    free(abs);
#else
    /* absolute already; never looked at here: it is mounted, and nobody
     * answers yet (realpath asks for it with a glibc older than 2.33) */
    snprintf(M.mountpoint, sizeof(M.mountpoint), "%s", mountpoint ? mountpoint : "");
#endif

    /* the messages: stderr into a pipe read by a thread of its own */
    int p[2];
    if (make_pipe(p) == 0) {
        M.out_fd = dup_out(2);
        if (dup2(p[1], 2) < 0 || spawn(log_main, (void *)(intptr_t)p[0], &M.log_thread)) {
            if (M.out_fd >= 0)
                dup2(M.out_fd, 2);
            close(p[0]);
        } else {
            M.logging = true;
        }
        close(p[1]);
#ifndef _WIN32                          /* there _IOLBF means a full buffer; stderr has none */
        setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    }

    char first[LOG_LEN + 600];
    snprintf(first, sizeof(first), "udf26fs %s: %s on %s, %s", UDF_VERSION, M.device, M.mountpoint,
             udf_fs_writable(fs) ? "read-write" : "read-only");
    keep_line(first, strlen(first));      /* cut to LOG_LEN there */

    return listen_start();
}

void udf_mon_stop(void)
{
    if (!M.logging)
        return;
    fflush(stderr);
    if (M.out_fd >= 0)                  /* the pipe's last writer goes: its reader ends */
        dup2(M.out_fd, 2);
    else
        close(2);
    pthread_join(M.log_thread, NULL);
    M.logging = false;
}
