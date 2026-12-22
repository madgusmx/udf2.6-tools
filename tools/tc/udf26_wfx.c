/*
 * udf26_wfx.c - a file system plugin (WFX) for Total Commander: UDF discs in
 * the optical drives, read and written without a driver, over the same
 * engine as udf26fs and udf26-tools.
 *
 * In Total Commander: Network Neighborhood, "UDF discs"; one directory per
 * CD, DVD or BD drive (E, F...). A rewritable disc is written when a copy,
 * a move or a delete ends. On a write-once disc (BD-R, DVD-R, DVD+R, CD-R)
 * what is copied in waits, shown with the disc, until COMMAND\BURN records
 * it as one session (Enter on it), as the Midnight Commander helper does:
 *
 *   COMMAND\BURN                         record all that waits as one session
 *   COMMAND\DISCARD                      forget what waits
 *   COMMAND\README                       a line on each (F3)
 *   COMMAND\CLOSE\YES-CLOSE-THE-SESSION  close the track and the session, so
 *                                        that every system reads the disc
 *
 * What waits is kept in %APPDATA%\udf26-tc\<drive letter>.
 *
 * Built as udf26.wfx (32-bit Total Commander, Windows 95 to 11; the drive is
 * reached through SCSI pass-through: Windows XP and later) and udf26.wfx64.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "udf_fs.h"
#include "udf_mmc.h"

/* ---- the plugin interface, as Total Commander's WFX documentation gives it ---- */

#define FS_FILE_OK           0
#define FS_FILE_EXISTS       1
#define FS_FILE_NOTFOUND     2
#define FS_FILE_READERROR    3
#define FS_FILE_WRITEERROR   4
#define FS_FILE_USERABORT    5
#define FS_FILE_NOTSUPPORTED 6

#define FS_COPYFLAGS_OVERWRITE 1
#define FS_COPYFLAGS_MOVE      4

#define FS_EXEC_OK        0
#define FS_EXEC_ERROR     1
#define FS_EXEC_YOURSELF -1

#define FS_STATUS_END 1

#define MSGTYPE_DETAILS        3
#define MSGTYPE_IMPORTANTERROR 6

#define FILE_ATTRIBUTE_UNIX_MODE 0x80000000u

typedef struct {
    DWORD    SizeLow, SizeHigh;
    FILETIME LastWriteTime;
    int      Attr;
} RemoteInfoStruct;

typedef int (__stdcall *tProgressProcW)(int, WCHAR *, WCHAR *, int);
typedef void (__stdcall *tLogProcW)(int, int, WCHAR *);
typedef BOOL (__stdcall *tRequestProcW)(int, int, WCHAR *, WCHAR *, WCHAR *, int);
typedef int (__stdcall *tProgressProc)(int, char *, char *, int);
typedef void (__stdcall *tLogProc)(int, int, char *);
typedef BOOL (__stdcall *tRequestProc)(int, int, char *, char *, char *, int);

#define EXPORT __declspec(dllexport)

/* ---- state ---- */

#define CMD "COMMAND"
#define CHUNK (256 * 1024)

static int plugin_nr;
static tProgressProcW progress_w;
static tLogProcW log_w;
static tProgressProc progress_a;
static tLogProc log_a;
static CRITICAL_SECTION lock;
static bool lock_ready;

typedef struct {
    udf_fs_t *fs;
    bool      rw;
    int       wo;                   /* write-once: 1, 0, -1 not known yet */
} mnt_t;
static mnt_t mnt[26];

static void enter(void)
{
    if (!lock_ready) {
        InitializeCriticalSection(&lock);
        lock_ready = true;
    }
    EnterCriticalSection(&lock);
}
static void leave(void) { LeaveCriticalSection(&lock); }

/* ---- strings: the engine speaks UTF-8, Total Commander UTF-16 or ANSI ---- */

static void to_utf8(const WCHAR *w, char *out, int len)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, len, NULL, NULL))
        out[0] = 0;
}
static void to_wide(const char *s, WCHAR *out, int len, UINT cp)
{
    if (!MultiByteToWideChar(cp, 0, s, -1, out, len))
        out[0] = 0;
}

static void logmsg(int type, const char *fmt, ...)
{
    char s[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    if (log_w) {
        WCHAR w[1024];
        to_wide(s, w, 1024, CP_UTF8);
        log_w(plugin_nr, type, w);
    } else if (log_a) {
        WCHAR w[1024];
        char a[1024];
        to_wide(s, w, 1024, CP_UTF8);
        if (!WideCharToMultiByte(CP_ACP, 0, w, -1, a, sizeof(a), NULL, NULL))
            a[0] = 0;
        log_a(plugin_nr, type, a);
    }
}

/* 1: the user asked to stop */
static int progress(const WCHAR *from, const WCHAR *to, int pct)
{
    if (progress_w)
        return progress_w(plugin_nr, (WCHAR *)from, (WCHAR *)to, pct);
    if (progress_a) {
        char a[MAX_PATH], b[MAX_PATH];
        if (!WideCharToMultiByte(CP_ACP, 0, from, -1, a, sizeof(a), NULL, NULL))
            a[0] = 0;
        if (!WideCharToMultiByte(CP_ACP, 0, to, -1, b, sizeof(b), NULL, NULL))
            b[0] = 0;
        return progress_a(plugin_nr, a, b, pct);
    }
    return 0;
}

static void box(HWND w, const char *text, UINT kind)
{
    if (getenv("UDF26_TC_QUIET")) {         /* (tests: no window to wait on) */
        fprintf(stderr, "udf26: %s\n", text);
        return;
    }
    WCHAR t[1024];
    to_wide(text, t, 1024, CP_UTF8);
    MessageBoxW(w, t, L"udf26", kind);
}

/* ---- remote paths: \E\dir\name (UTF-8) ---- */

typedef struct {
    int  drive;                     /* 0..25, -1 the plugin's root */
    char path[MAX_PATH * 3];        /* on the disc, with /: "/" its root */
} rpath_t;

static bool split(const char *r, rpath_t *p)
{
    while (*r == '\\' || *r == '/')
        r++;
    if (!*r) {
        p->drive = -1;
        strcpy(p->path, "/");
        return true;
    }
    char c = r[0];
    if (c >= 'a' && c <= 'z')
        c -= 32;
    if (c < 'A' || c > 'Z' || (r[1] && r[1] != '\\' && r[1] != '/'))
        return false;
    p->drive = c - 'A';
    snprintf(p->path, sizeof(p->path), "/%s", r[1] ? r + 2 : "");
    for (char *t = p->path; *t; t++)
        if (*t == '\\')
            *t = '/';
    size_t n = strlen(p->path);
    while (n > 1 && p->path[n - 1] == '/')
        p->path[--n] = 0;
    return true;
}

/* The device of a drive: "E:"; for tests, UDF26_TC_IMAGES="X=C:\\a.img;Y=..." shows images as drives */
static const char *dev_name(int d)
{
    static char name[26][MAX_PATH];
    const char *e = getenv("UDF26_TC_IMAGES");
    for (; e && *e; e = strchr(e, ';') ? strchr(e, ';') + 1 : "")
        if ((e[0] & ~32) == 'A' + d && e[1] == '=') {
            size_t n = strcspn(e + 2, ";");
            snprintf(name[d], MAX_PATH, "%.*s", (int)n, e + 2);
            return name[d];
        }
    snprintf(name[d], MAX_PATH, "%c:", 'A' + d);
    return name[d];
}

static bool is_cd(int d)
{
    if (strchr(dev_name(d), '.'))
        return true;
    WCHAR root[4] = { (WCHAR)('A' + d), ':', '\\', 0 };
    return GetDriveTypeW(root) == DRIVE_CDROM;
}

/* ---- the discs ---- */

static void unmount(int d)
{
    if (!mnt[d].fs)
        return;
    int err = udf_fs_unmount(mnt[d].fs);
    if (err)
        logmsg(MSGTYPE_IMPORTANTERROR, "udf26: %c: %s", 'A' + d, strerror(-err));
    mnt[d].fs = NULL;
    mnt[d].rw = false;
}

static udf_fs_t *disc(int d, bool rw)
{
    if (mnt[d].fs && (mnt[d].rw || !rw))
        return mnt[d].fs;
    unmount(d);
    const char *dev = dev_name(d);
    udf_bc_config_t cache;
    udf_bc_default_config(&cache);
    udf_fs_options_t o = { .read_only = !rw, .cache = &cache };
    int err = udf_fs_mount(dev, &o, &mnt[d].fs);
    if (err) {
        mnt[d].fs = NULL;
        logmsg(MSGTYPE_DETAILS, "udf26: %s cannot be opened: %s", dev, strerror(-err));
        return NULL;
    }
    if (rw && !udf_fs_writable(mnt[d].fs)) {
        logmsg(MSGTYPE_IMPORTANTERROR, "udf26: %s cannot be written", dev);
        unmount(d);
        return NULL;
    }
    mnt[d].rw = rw;
    if (mnt[d].wo < 0) {
        char kv[4096];
        udf_fs_monitor(mnt[d].fs, kv, sizeof(kv));
        mnt[d].wo = strstr(kv, "write_once 1\n") || strstr(kv, "vat 1\n");
    }
    return mnt[d].fs;
}

static void put(udf_fs_t *fs, uint64_t ino)
{
    if (ino != UDF_FS_ROOT_INO)
        udf_fs_forget(fs, ino, 1);
}

/* The inode of a path (one reference: put() it back). */
static int resolve(udf_fs_t *fs, const char *path, uint64_t *ino, udf_stat_t *st)
{
    char part[256];
    uint64_t cur = UDF_FS_ROOT_INO;
    int err = udf_fs_getattr(fs, cur, st);
    while (!err) {
        while (*path == '/')
            path++;
        if (!*path)
            break;
        size_t n = strcspn(path, "/");
        if (n >= sizeof(part)) {
            err = -ENAMETOOLONG;
            break;
        }
        memcpy(part, path, n);
        part[n] = 0;
        path += n;
        if (!S_ISDIR(st->st_mode)) {
            err = -ENOTDIR;
            break;
        }
        err = udf_fs_lookup(fs, cur, part, st);
        put(fs, cur);
        if (err)
            return err;
        cur = st->st_ino;
    }
    if (err) {
        put(fs, cur);
        return err;
    }
    *ino = cur;
    return 0;
}

/* The parent of a path (a reference) and its last name. */
static int resolve_parent(udf_fs_t *fs, const char *path, uint64_t *parent, char *name)
{
    char dir[MAX_PATH * 3];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash || !slash[1] || strlen(slash + 1) > 255)
        return -EINVAL;
    strcpy(name, slash + 1);
    slash[slash == dir ? 1 : 0] = 0;
    udf_stat_t st;
    int err = resolve(fs, dir, parent, &st);
    if (!err && !S_ISDIR(st.st_mode)) {
        put(fs, *parent);
        err = -ENOTDIR;
    }
    return err;
}

static const udf_fs_ctx_t ctx = { 0, 0, 022 };

/* ---- what waits for a write-once disc: %APPDATA%\udf26-tc\E ---- */

static void stage_dir(int d, WCHAR *out, size_t len)
{
    WCHAR base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (!n || n >= MAX_PATH)
        n = GetTempPathW(MAX_PATH, base);
    _snwprintf(out, len, L"%ls\\udf26-tc\\%c", base, 'A' + d);
    out[len - 1] = 0;
}

/* The staged file for a path on the disc */
static void stage_path(int d, const char *path, WCHAR *out, size_t len)
{
    WCHAR rel[MAX_PATH];
    stage_dir(d, out, len);
    to_wide(path, rel, MAX_PATH, CP_UTF8);
    for (WCHAR *t = rel; *t; t++)
        if (*t == '/')
            *t = '\\';
    size_t n = wcslen(out);
    if (wcscmp(rel, L"\\"))
        _snwprintf(out + n, len - n, L"%ls", rel);
    out[len - 1] = 0;
}

static void mkdirs(const WCHAR *p)
{
    WCHAR b[MAX_PATH];
    wcsncpy(b, p, MAX_PATH - 1);
    b[MAX_PATH - 1] = 0;
    for (WCHAR *t = b + 3; *t; t++)
        if (*t == '\\') {
            *t = 0;
            CreateDirectoryW(b, NULL);
            *t = '\\';
        }
    CreateDirectoryW(b, NULL);
}

static bool staged_any(int d)
{
    WCHAR s[MAX_PATH], q[MAX_PATH];
    stage_dir(d, s, MAX_PATH);
    _snwprintf(q, MAX_PATH, L"%ls\\*", s);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(q, &f);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool any = false;
    do
        any = wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L"..");
    while (!any && FindNextFileW(h, &f));
    FindClose(h);
    return any;
}

static bool remove_tree(const WCHAR *p)
{
    WCHAR q[MAX_PATH];
    _snwprintf(q, MAX_PATH, L"%ls\\*", p);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(q, &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L".."))
                continue;
            WCHAR c[MAX_PATH];
            _snwprintf(c, MAX_PATH, L"%ls\\%ls", p, f.cFileName);
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(c);
            else {
                SetFileAttributesW(c, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(c);
            }
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    return RemoveDirectoryW(p);
}

static const char readme[] =
    "udf26 - write-once disc: what is copied in waits until BURN.\r\n\r\n"
    "BURN      Record all that waits as one session.\r\n"
    "DISCARD   Forget what waits. Nothing is recorded.\r\n"
    "CLOSE\\    Close the session: every system (a player too) reads the disc.\r\n"
    "          More sessions can follow; each close takes some space.\r\n"
    "          Enter on CLOSE\\YES-CLOSE-THE-SESSION. To cancel, just leave.\r\n"
    "README    This text.\r\n\r\n"
    "Enter on a command runs it.\r\n";

/* ---- listings ---- */

typedef struct {
    WIN32_FIND_DATAW *e;
    int n, cap, at;
} list_t;

static FILETIME filetime(struct timespec t)
{
    uint64_t v = ((uint64_t)t.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)t.tv_nsec / 100;
    FILETIME f = { (DWORD)v, (DWORD)(v >> 32) };
    return f;
}

static WIN32_FIND_DATAW *add(list_t *l, const WCHAR *name)
{
    for (int i = 0; i < l->n; i++)          /* (one that waits hides the disc's) */
        if (!_wcsicmp(l->e[i].cFileName, name))
            return &l->e[i];
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        WIN32_FIND_DATAW *e = realloc(l->e, (size_t)l->cap * sizeof(*e));
        if (!e)
            return NULL;
        l->e = e;
    }
    WIN32_FIND_DATAW *f = &l->e[l->n++];
    memset(f, 0, sizeof(*f));
    wcsncpy(f->cFileName, name, MAX_PATH - 1);
    return f;
}

static void add_fixed(list_t *l, const WCHAR *name, bool dir, size_t size)
{
    WIN32_FIND_DATAW *f = add(l, name);
    if (!f)
        return;
    f->dwFileAttributes = dir ? FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_READONLY;
    f->nFileSizeLow = (DWORD)size;
    GetSystemTimeAsFileTime(&f->ftLastWriteTime);
}

/* the names of a directory first (the engine takes no lookups while it lists) */
typedef struct {
    char  *buf;
    size_t len, cap;
} names_t;

static int fill(void *c, const char *name, const udf_stat_t *st0, off_t next)
{
    (void)st0;
    (void)next;
    names_t *n = c;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return 0;
    size_t k = strlen(name) + 1;
    if (n->len + k > n->cap) {
        size_t cap = (n->cap + k) * 2;
        char *b = realloc(n->buf, cap);
        if (!b)
            return 1;
        n->buf = b, n->cap = cap;
    }
    memcpy(n->buf + n->len, name, k);
    n->len += k;
    return 0;
}

static void add_entry(udf_fs_t *fs, uint64_t dir, const char *name, list_t *l)
{
    udf_stat_t st;
    if (udf_fs_lookup(fs, dir, name, &st))  /* (readdir gives the type only) */
        return;
    put(fs, st.st_ino);
    WCHAR w[MAX_PATH];
    to_wide(name, w, MAX_PATH, CP_UTF8);
    WIN32_FIND_DATAW *e = add(l, w);
    if (!e)
        return;
    e->dwFileAttributes = (S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : 0) | FILE_ATTRIBUTE_UNIX_MODE;
    e->dwReserved0 = st.st_mode;
    if (!S_ISDIR(st.st_mode)) {             /* (a directory: <DIR>) */
        e->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
        e->nFileSizeLow = (DWORD)st.st_size;
    }
    e->ftLastWriteTime = filetime(UDF_ST_TIME(&st, m));
}

static void add_staged(list_t *l, const WCHAR *dir)
{
    WCHAR q[MAX_PATH];
    _snwprintf(q, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(q, &f);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L".."))
            continue;
        WIN32_FIND_DATAW *e = add(l, f.cFileName);
        if (e)
            *e = f;
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

/* COMMAND, COMMAND\CLOSE: 1 if path is one of them (listed into l) */
static int list_command(const char *path, list_t *l)
{
    if (!strcmp(path, "/" CMD)) {
        add_fixed(l, L"BURN", false, 0);
        add_fixed(l, L"DISCARD", false, 0);
        add_fixed(l, L"README", false, sizeof(readme) - 1);
        add_fixed(l, L"CLOSE", true, 0);
        return 1;
    }
    if (!strcmp(path, "/" CMD "/CLOSE")) {
        add_fixed(l, L"YES-CLOSE-THE-SESSION", false, 0);
        return 1;
    }
    return 0;
}

static HANDLE find_first(const char *remote, WIN32_FIND_DATAW *out)
{
    rpath_t p;
    list_t *l = calloc(1, sizeof(*l));
    if (!l || !split(remote, &p)) {
        free(l);
        SetLastError(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (p.drive < 0) {
        for (int d = 0; d < 26; d++) {
            unmount(d);                     /* (a disc may have changed) */
            mnt[d].wo = -1;
            if (is_cd(d)) {
                WCHAR n[2] = { (WCHAR)('A' + d), 0 };
                WIN32_FIND_DATAW *f = add(l, n);
                if (f)
                    f->dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            }
        }
    } else {
        if (!strcmp(p.path, "/")) {         /* the disc's root: read it again */
            unmount(p.drive);
            mnt[p.drive].wo = -1;
        }
        udf_fs_t *fs = disc(p.drive, false);
        if (!fs) {
            free(l);
            SetLastError(ERROR_NOT_READY);
            return INVALID_HANDLE_VALUE;
        }
        bool wo = mnt[p.drive].wo == 1;
        if (!(wo && list_command(p.path, l))) {
            uint64_t ino;
            udf_stat_t st;
            int err = resolve(fs, p.path, &ino, &st);
            if (err == -ENOENT && wo) {
                WCHAR s[MAX_PATH];          /* a directory that only waits */
                stage_path(p.drive, p.path, s, MAX_PATH);
                DWORD a = GetFileAttributesW(s);
                if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                    free(l);
                    SetLastError(ERROR_PATH_NOT_FOUND);
                    return INVALID_HANDLE_VALUE;
                }
            } else if (err || !S_ISDIR(st.st_mode)) {
                if (!err)
                    put(fs, ino);
                free(l);
                SetLastError(ERROR_PATH_NOT_FOUND);
                return INVALID_HANDLE_VALUE;
            } else {
                names_t n = { 0 };
                udf_fs_readdir(fs, ino, 0, fill, &n);
                for (size_t i = 0; i < n.len; i += strlen(n.buf + i) + 1)
                    add_entry(fs, ino, n.buf + i, l);
                free(n.buf);
                put(fs, ino);
            }
            if (wo) {
                WCHAR s[MAX_PATH];
                stage_path(p.drive, p.path, s, MAX_PATH);
                add_staged(l, s);
                if (!strcmp(p.path, "/"))
                    add_fixed(l, L"" CMD, true, 0);
            }
        }
    }
    if (!l->n) {
        free(l->e);
        free(l);
        SetLastError(ERROR_NO_MORE_FILES);
        return INVALID_HANDLE_VALUE;
    }
    *out = l->e[0];
    l->at = 1;
    return (HANDLE)l;
}

/* ---- copies ---- */

static bool exists_local(const WCHAR *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

/* A file of the disc to a local file */
static int get_from_disc(udf_fs_t *fs, const char *path, const WCHAR *remote_w, const WCHAR *local)
{
    uint64_t ino;
    udf_stat_t st;
    if (resolve(fs, path, &ino, &st))
        return FS_FILE_NOTFOUND;
    if (S_ISDIR(st.st_mode) || udf_fs_open(fs, ino, false)) {
        put(fs, ino);
        return FS_FILE_READERROR;
    }
    HANDLE h = CreateFileW(local, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    char *buf = malloc(CHUNK);
    int rc = FS_FILE_OK;
    if (h == INVALID_HANDLE_VALUE || !buf)
        rc = FS_FILE_WRITEERROR;
    uint64_t size = (uint64_t)st.st_size, off = 0;
    if (rc == FS_FILE_OK && progress(remote_w, local, 0))
        rc = FS_FILE_USERABORT;
    while (rc == FS_FILE_OK && off < size) {
        ssize_t n = udf_fs_read(fs, ino, buf, CHUNK, (off_t)off);
        if (n <= 0) {
            rc = FS_FILE_READERROR;
            break;
        }
        DWORD w;
        if (!WriteFile(h, buf, (DWORD)n, &w, NULL) || w != (DWORD)n) {
            rc = FS_FILE_WRITEERROR;
            break;
        }
        off += (uint64_t)n;
        if (progress(remote_w, local, (int)(off * 100 / size)))
            rc = FS_FILE_USERABORT;
    }
    if (h != INVALID_HANDLE_VALUE) {
        FILETIME t = filetime(UDF_ST_TIME(&st, m));
        SetFileTime(h, NULL, NULL, &t);
        CloseHandle(h);
        if (rc != FS_FILE_OK)
            DeleteFileW(local);
    }
    free(buf);
    udf_fs_release(fs, ino);
    put(fs, ino);
    return rc;
}

/* A local file into the disc (which is mounted read-write) */
static int put_to_disc(udf_fs_t *fs, const WCHAR *local, const char *path, const WCHAR *remote_w, bool overwrite)
{
    uint64_t parent, ino;
    char name[256];
    udf_stat_t st;
    if (resolve_parent(fs, path, &parent, name))
        return FS_FILE_WRITEERROR;
    int err = udf_fs_lookup(fs, parent, name, &st);
    if (!err) {
        if (!overwrite || S_ISDIR(st.st_mode)) {
            put(fs, st.st_ino);
            put(fs, parent);
            return FS_FILE_EXISTS;
        }
        ino = st.st_ino;
        err = udf_fs_open(fs, ino, true);
        if (err)
            put(fs, ino);
    } else if (err == -ENOENT) {
        err = udf_fs_mknod(fs, &ctx, parent, name, S_IFREG | 0644, &st);
        if (!err) {
            ino = st.st_ino;
            if ((err = udf_fs_open(fs, ino, false)))
                put(fs, ino);
        }
    }
    put(fs, parent);
    if (err)
        return FS_FILE_WRITEERROR;
    HANDLE h = CreateFileW(local, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char *buf = malloc(CHUNK);
    int rc = FS_FILE_OK;
    LARGE_INTEGER sz = { 0 };
    FILETIME mt = { 0 };
    if (h == INVALID_HANDLE_VALUE || !buf || !GetFileSizeEx(h, &sz))
        rc = FS_FILE_READERROR;
    else
        GetFileTime(h, NULL, NULL, &mt);
    uint64_t size = (uint64_t)sz.QuadPart, off = 0;
    if (rc == FS_FILE_OK && progress(local, remote_w, 0))
        rc = FS_FILE_USERABORT;
    while (rc == FS_FILE_OK && off < size) {
        DWORD n;
        if (!ReadFile(h, buf, CHUNK, &n, NULL) || !n) {
            rc = FS_FILE_READERROR;
            break;
        }
        if (udf_fs_write(fs, ino, buf, n, (off_t)off) != (ssize_t)n) {
            rc = FS_FILE_WRITEERROR;
            break;
        }
        off += n;
        if (progress(local, remote_w, (int)(off * 100 / size)))
            rc = FS_FILE_USERABORT;
    }
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    free(buf);
    udf_fs_release(fs, ino);
    if (rc == FS_FILE_OK) {
        uint64_t v = ((uint64_t)mt.dwHighDateTime << 32 | mt.dwLowDateTime) - 116444736000000000ull;
        udf_stat_t a;
        memset(&a, 0, sizeof(a));
        UDF_ST_SET_TIME(&a, m, ((struct timespec){ (time_t)(v / 10000000ull), (long)(v % 10000000ull) * 100 }));
        udf_fs_setattr(fs, ino, &a, UDF_SET_MTIME, &st);
    } else
        udf_fs_unlink(fs, parent, name);    /* (parent is the disc's own, still known) */
    put(fs, ino);
    return rc;
}

static int mkdir_on_disc(udf_fs_t *fs, const char *path)
{
    uint64_t parent;
    char name[256];
    udf_stat_t st;
    int err = resolve_parent(fs, path, &parent, name);
    if (err)
        return err;
    err = udf_fs_lookup(fs, parent, name, &st);
    if (!err) {
        put(fs, st.st_ino);
        err = S_ISDIR(st.st_mode) ? 0 : -EEXIST;
    } else if (err == -ENOENT && !(err = udf_fs_mkdir(fs, &ctx, parent, name, 0755, &st)))
        put(fs, st.st_ino);
    put(fs, parent);
    return err;
}

/* What waits, into the disc (mounted read-write): one session at unmount */
static int burn_tree(udf_fs_t *fs, const WCHAR *local, const char *path)
{
    WCHAR q[MAX_PATH];
    _snwprintf(q, MAX_PATH, L"%ls\\*", local);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(q, &f);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int rc = 0;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L".."))
            continue;
        WCHAR c[MAX_PATH];
        char name[MAX_PATH * 3], p[MAX_PATH * 3];
        _snwprintf(c, MAX_PATH, L"%ls\\%ls", local, f.cFileName);
        to_utf8(f.cFileName, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/%s", strcmp(path, "/") ? path : "", name);
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (mkdir_on_disc(fs, p) || burn_tree(fs, c, p))
                rc = 1;
        } else {
            WCHAR rw[MAX_PATH];
            to_wide(p, rw, MAX_PATH, CP_UTF8);
            int r = put_to_disc(fs, c, p, rw, true);
            if (r == FS_FILE_USERABORT)
                rc = 2;
            else if (r)
                rc = 1;
        }
    } while (!rc && FindNextFileW(h, &f));
    FindClose(h);
    return rc;
}

static int burn(HWND w, int d)
{
    if (!staged_any(d)) {
        box(w, "Nothing waits to be burnt.", MB_ICONINFORMATION);
        return FS_EXEC_OK;
    }
    udf_fs_t *fs = disc(d, true);
    if (!fs) {
        box(w, "The disc cannot be written.", MB_ICONERROR);
        return FS_EXEC_ERROR;
    }
    WCHAR s[MAX_PATH];
    stage_dir(d, s, MAX_PATH);
    int rc = burn_tree(fs, s, "/");
    int err = udf_fs_unmount(fs);           /* the session is recorded here */
    mnt[d].fs = NULL;
    mnt[d].rw = false;
    if (!rc && !err) {
        remove_tree(s);
        box(w, "Burnt as one session.", MB_ICONINFORMATION);
        return FS_EXEC_OK;
    }
    char m[300];
    snprintf(m, sizeof(m), "The session was not burnt%s%s. What waits is kept.", err ? ": " : "",
             err ? strerror(-err) : "");
    box(w, m, MB_ICONERROR);
    return FS_EXEC_ERROR;
}

static int close_session(HWND w, int d)
{
    if (staged_any(d)) {
        box(w, "Something waits: BURN or DISCARD it first.", MB_ICONWARNING);
        return FS_EXEC_ERROR;
    }
    unmount(d);
    int fd = open(dev_name(d), O_RDWR);
    if (fd < 0) {
        box(w, "The drive cannot be opened.", MB_ICONERROR);
        return FS_EXEC_ERROR;
    }
    udf_mmc_info_t m;
    int err = udf_mmc_probe(fd, &m);
    if (err) {
        close(fd);
        box(w, "Not a disc in a drive: there is no session to close.", MB_ICONINFORMATION);
        return FS_EXEC_ERROR;
    }
    if (!m.write_once || !m.nwa_valid || m.next_writable == m.track_start) {
        close(fd);
        box(w, m.write_once ? "Nothing to close: the session is closed already." : "Not a write-once disc.",
            MB_ICONINFORMATION);
        return FS_EXEC_OK;
    }
    uint8_t sk[3] = { 0 };
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    err = udf_mmc_close_track_session(fd, m.track, sk);
    SetCursor(old);
    close(fd);
    if (err) {
        char t[200];
        snprintf(t, sizeof(t), "Closing failed: %s (drive sense %02X/%02X/%02X).", strerror(-err), sk[0], sk[1],
                 sk[2]);
        box(w, t, MB_ICONERROR);
        return FS_EXEC_ERROR;
    }
    box(w, "The session is closed: every system reads the disc. More sessions can follow.", MB_ICONINFORMATION);
    return FS_EXEC_OK;
}

/* ---- the functions Total Commander calls (UTF-8 inside) ---- */

static int get_file(const char *remote, const WCHAR *local, int flags)
{
    rpath_t p;
    if (!split(remote, &p) || p.drive < 0)
        return FS_FILE_NOTFOUND;
    if (!(flags & FS_COPYFLAGS_OVERWRITE) && exists_local(local))
        return FS_FILE_EXISTS;
    WCHAR rw[MAX_PATH];
    to_wide(remote, rw, MAX_PATH, CP_UTF8);
    udf_fs_t *fs = disc(p.drive, false);
    if (!fs)
        return FS_FILE_READERROR;
    if (mnt[p.drive].wo == 1) {
        if (!strcmp(p.path, "/" CMD "/README")) {
            HANDLE h = CreateFileW(local, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            DWORD n;
            if (h == INVALID_HANDLE_VALUE)
                return FS_FILE_WRITEERROR;
            WriteFile(h, readme, sizeof(readme) - 1, &n, NULL);
            CloseHandle(h);
            return FS_FILE_OK;
        }
        if (!strncmp(p.path, "/" CMD "/", sizeof(CMD) + 1)) {
            HANDLE h = CreateFileW(local, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (h == INVALID_HANDLE_VALUE)
                return FS_FILE_WRITEERROR;
            CloseHandle(h);
            return FS_FILE_OK;
        }
        WCHAR s[MAX_PATH];
        stage_path(p.drive, p.path, s, MAX_PATH);
        if (exists_local(s)) {
            if (progress(rw, local, 0))
                return FS_FILE_USERABORT;
            if (!CopyFileW(s, local, FALSE))
                return FS_FILE_WRITEERROR;
            if (flags & FS_COPYFLAGS_MOVE)
                DeleteFileW(s);
            progress(rw, local, 100);
            return FS_FILE_OK;
        }
    }
    int rc = get_from_disc(fs, p.path, rw, local);
    if (rc == FS_FILE_OK && (flags & FS_COPYFLAGS_MOVE)) {
        if (mnt[p.drive].wo == 1)
            return FS_FILE_OK;              /* (a write-once disc keeps it) */
        uint64_t parent;
        char name[256];
        if ((fs = disc(p.drive, true)) && !resolve_parent(fs, p.path, &parent, name)) {
            udf_fs_unlink(fs, parent, name);
            put(fs, parent);
        }
    }
    return rc;
}

static int put_file(const WCHAR *local, const char *remote, int flags)
{
    rpath_t p;
    if (!split(remote, &p) || p.drive < 0)
        return FS_FILE_WRITEERROR;
    if (!disc(p.drive, false))
        return FS_FILE_WRITEERROR;
    WCHAR rw[MAX_PATH];
    to_wide(remote, rw, MAX_PATH, CP_UTF8);
    int rc;
    if (mnt[p.drive].wo == 1) {
        if (!strncmp(p.path, "/" CMD, sizeof(CMD)) && (!p.path[sizeof(CMD)] || p.path[sizeof(CMD)] == '/'))
            return FS_FILE_NOTSUPPORTED;
        WCHAR s[MAX_PATH];
        stage_path(p.drive, p.path, s, MAX_PATH);
        if (!(flags & FS_COPYFLAGS_OVERWRITE) && exists_local(s))
            return FS_FILE_EXISTS;
        WCHAR dir[MAX_PATH];
        wcscpy(dir, s);
        WCHAR *b = wcsrchr(dir, '\\');
        if (b) {
            *b = 0;
            mkdirs(dir);
        }
        if (progress(local, rw, 0))
            return FS_FILE_USERABORT;
        rc = CopyFileW(local, s, FALSE) ? FS_FILE_OK : FS_FILE_WRITEERROR;
        progress(local, rw, 100);
    } else {
        udf_fs_t *fs = disc(p.drive, true);
        if (!fs)
            return FS_FILE_WRITEERROR;
        rc = put_to_disc(fs, local, p.path, rw, flags & FS_COPYFLAGS_OVERWRITE);
    }
    if (rc == FS_FILE_OK && (flags & FS_COPYFLAGS_MOVE))
        DeleteFileW(local);
    return rc;
}

static BOOL make_dir(const char *remote)
{
    rpath_t p;
    if (!split(remote, &p) || p.drive < 0 || !disc(p.drive, false))
        return FALSE;
    if (mnt[p.drive].wo == 1) {
        WCHAR s[MAX_PATH];
        stage_path(p.drive, p.path, s, MAX_PATH);
        mkdirs(s);
        return GetFileAttributesW(s) != INVALID_FILE_ATTRIBUTES;
    }
    udf_fs_t *fs = disc(p.drive, true);
    return fs && !mkdir_on_disc(fs, p.path);
}

static BOOL remove_entry(const char *remote, bool dir)
{
    rpath_t p;
    if (!split(remote, &p) || p.drive < 0 || !disc(p.drive, false))
        return FALSE;
    if (mnt[p.drive].wo == 1) {             /* only what waits: the disc keeps what it has */
        WCHAR s[MAX_PATH];
        stage_path(p.drive, p.path, s, MAX_PATH);
        return dir ? RemoveDirectoryW(s) : DeleteFileW(s);
    }
    udf_fs_t *fs = disc(p.drive, true);
    uint64_t parent;
    char name[256];
    if (!fs || resolve_parent(fs, p.path, &parent, name))
        return FALSE;
    int err = dir ? udf_fs_rmdir(fs, parent, name) : udf_fs_unlink(fs, parent, name);
    put(fs, parent);
    return !err;
}

static int rename_entry(const char *from, const char *to, BOOL move, BOOL overwrite)
{
    rpath_t a, b;
    if (!split(from, &a) || !split(to, &b) || a.drive < 0 || a.drive != b.drive || !move)
        return FS_FILE_NOTSUPPORTED;        /* (a copy within the disc: not yet) */
    if (!disc(a.drive, false))
        return FS_FILE_NOTFOUND;
    if (mnt[a.drive].wo == 1) {
        WCHAR s[MAX_PATH], t[MAX_PATH];
        stage_path(a.drive, a.path, s, MAX_PATH);
        stage_path(b.drive, b.path, t, MAX_PATH);
        if (!exists_local(s))
            return FS_FILE_NOTSUPPORTED;
        if (exists_local(t) && !overwrite)
            return FS_FILE_EXISTS;
        return MoveFileExW(s, t, MOVEFILE_REPLACE_EXISTING) ? FS_FILE_OK : FS_FILE_WRITEERROR;
    }
    udf_fs_t *fs = disc(a.drive, true);
    uint64_t pa, pb;
    char na[256], nb[256];
    if (!fs || resolve_parent(fs, a.path, &pa, na))
        return FS_FILE_NOTFOUND;
    if (resolve_parent(fs, b.path, &pb, nb)) {
        put(fs, pa);
        return FS_FILE_WRITEERROR;
    }
    udf_stat_t st;
    int err = 0;
    if (!udf_fs_lookup(fs, pb, nb, &st)) {
        put(fs, st.st_ino);
        err = overwrite ? 0 : -EEXIST;
    }
    if (!err)
        err = udf_fs_rename(fs, pa, na, pb, nb, 0);
    put(fs, pa);
    put(fs, pb);
    return !err ? FS_FILE_OK : err == -EEXIST ? FS_FILE_EXISTS : FS_FILE_WRITEERROR;
}

static int execute(HWND w, const char *remote, const char *verb)
{
    rpath_t p;
    if (strncmp(verb, "open", 4) || !split(remote, &p) || p.drive < 0)
        return strncmp(verb, "open", 4) ? FS_EXEC_ERROR : FS_EXEC_YOURSELF;
    if (!disc(p.drive, false) || mnt[p.drive].wo != 1 || strncmp(p.path, "/" CMD "/", sizeof(CMD) + 1))
        return FS_EXEC_YOURSELF;            /* Total Commander copies it out and opens it */
    const char *c = p.path + sizeof(CMD) + 1;
    if (!strcmp(c, "BURN"))
        return burn(w, p.drive);
    if (!strcmp(c, "DISCARD")) {
        WCHAR s[MAX_PATH];
        stage_dir(p.drive, s, MAX_PATH);
        if (staged_any(p.drive) && (getenv("UDF26_TC_QUIET") ||
            MessageBoxW(w, L"Forget what waits to be burnt?", L"udf26", MB_OKCANCEL | MB_ICONQUESTION) == IDOK)) {
            remove_tree(s);
            box(w, "What waited is forgotten.", MB_ICONINFORMATION);
        }
        return FS_EXEC_OK;
    }
    if (!strcmp(c, "CLOSE/YES-CLOSE-THE-SESSION"))
        return close_session(w, p.drive);
    return FS_EXEC_YOURSELF;                /* README */
}

/* the end of an operation: a rewritable disc is written now */
static void status(const char *remote, int start_end)
{
    rpath_t p;
    if (start_end == FS_STATUS_END && split(remote, &p) && p.drive >= 0 && mnt[p.drive].rw)
        unmount(p.drive);
}

/* ---- exports: the Unicode ones, and ANSI ones for older Total Commander ---- */

#define U8(w, s) char s[MAX_PATH * 3]; to_utf8(w, s, sizeof(s))
#define A2U8(a, s) char s[MAX_PATH * 3]; { WCHAR t_[MAX_PATH]; to_wide(a, t_, MAX_PATH, CP_ACP); to_utf8(t_, s, sizeof(s)); }
#define A2W(a, w) WCHAR w[MAX_PATH]; to_wide(a, w, MAX_PATH, CP_ACP)

EXPORT int __stdcall FsInitW(int nr, tProgressProcW pp, tLogProcW lp, tRequestProcW rp)
{
    (void)rp;
    plugin_nr = nr, progress_w = pp, log_w = lp;
    for (int d = 0; d < 26; d++)
        mnt[d].wo = -1;
    return 0;
}

EXPORT int __stdcall FsInit(int nr, tProgressProc pp, tLogProc lp, tRequestProc rp)
{
    (void)rp;
    plugin_nr = nr, progress_a = pp, log_a = lp;
    for (int d = 0; d < 26; d++)
        mnt[d].wo = -1;
    return 0;
}

EXPORT HANDLE __stdcall FsFindFirstW(WCHAR *path, WIN32_FIND_DATAW *fd)
{
    U8(path, s);
    enter();
    HANDLE h = find_first(s, fd);
    leave();
    return h;
}

EXPORT BOOL __stdcall FsFindNextW(HANDLE h, WIN32_FIND_DATAW *fd)
{
    list_t *l = (list_t *)h;
    if (l->at >= l->n)
        return FALSE;
    *fd = l->e[l->at++];
    return TRUE;
}

EXPORT int __stdcall FsFindClose(HANDLE h)
{
    list_t *l = (list_t *)h;
    if (l && h != INVALID_HANDLE_VALUE) {
        free(l->e);
        free(l);
    }
    return 0;
}

static void find_a(const WIN32_FIND_DATAW *w, WIN32_FIND_DATAA *a)
{
    memcpy(a, w, offsetof(WIN32_FIND_DATAA, cFileName));
    if (!WideCharToMultiByte(CP_ACP, 0, w->cFileName, -1, a->cFileName, MAX_PATH, NULL, NULL))
        a->cFileName[0] = 0;
    if (!WideCharToMultiByte(CP_ACP, 0, w->cAlternateFileName, -1, a->cAlternateFileName, 14, NULL, NULL))
        a->cAlternateFileName[0] = 0;
}

EXPORT HANDLE __stdcall FsFindFirst(char *path, WIN32_FIND_DATAA *fd)
{
    A2U8(path, s);
    WIN32_FIND_DATAW w;
    enter();
    HANDLE h = find_first(s, &w);
    leave();
    if (h != INVALID_HANDLE_VALUE)
        find_a(&w, fd);
    return h;
}

EXPORT BOOL __stdcall FsFindNext(HANDLE h, WIN32_FIND_DATAA *fd)
{
    WIN32_FIND_DATAW w;
    if (!FsFindNextW(h, &w))
        return FALSE;
    find_a(&w, fd);
    return TRUE;
}

EXPORT int __stdcall FsGetFileW(WCHAR *remote, WCHAR *local, int flags, RemoteInfoStruct *ri)
{
    (void)ri;
    U8(remote, s);
    enter();
    int rc = get_file(s, local, flags);
    leave();
    return rc;
}

EXPORT int __stdcall FsGetFile(char *remote, char *local, int flags, RemoteInfoStruct *ri)
{
    (void)ri;
    A2U8(remote, s);
    A2W(local, l);
    enter();
    int rc = get_file(s, l, flags);
    leave();
    return rc;
}

EXPORT int __stdcall FsPutFileW(WCHAR *local, WCHAR *remote, int flags)
{
    U8(remote, s);
    enter();
    int rc = put_file(local, s, flags);
    leave();
    return rc;
}

EXPORT int __stdcall FsPutFile(char *local, char *remote, int flags)
{
    A2U8(remote, s);
    A2W(local, l);
    enter();
    int rc = put_file(l, s, flags);
    leave();
    return rc;
}

EXPORT BOOL __stdcall FsMkDirW(WCHAR *path)
{
    U8(path, s);
    enter();
    BOOL r = make_dir(s);
    leave();
    return r;
}

EXPORT BOOL __stdcall FsMkDir(char *path)
{
    A2U8(path, s);
    enter();
    BOOL r = make_dir(s);
    leave();
    return r;
}

EXPORT BOOL __stdcall FsDeleteFileW(WCHAR *path)
{
    U8(path, s);
    enter();
    BOOL r = remove_entry(s, false);
    leave();
    return r;
}

EXPORT BOOL __stdcall FsDeleteFile(char *path)
{
    A2U8(path, s);
    enter();
    BOOL r = remove_entry(s, false);
    leave();
    return r;
}

EXPORT BOOL __stdcall FsRemoveDirW(WCHAR *path)
{
    U8(path, s);
    enter();
    BOOL r = remove_entry(s, true);
    leave();
    return r;
}

EXPORT BOOL __stdcall FsRemoveDir(char *path)
{
    A2U8(path, s);
    enter();
    BOOL r = remove_entry(s, true);
    leave();
    return r;
}

EXPORT int __stdcall FsRenMovFileW(WCHAR *from, WCHAR *to, BOOL move, BOOL overwrite, RemoteInfoStruct *ri)
{
    (void)ri;
    U8(from, a);
    U8(to, b);
    enter();
    int rc = rename_entry(a, b, move, overwrite);
    leave();
    return rc;
}

EXPORT int __stdcall FsRenMovFile(char *from, char *to, BOOL move, BOOL overwrite, RemoteInfoStruct *ri)
{
    (void)ri;
    A2U8(from, a);
    A2U8(to, b);
    enter();
    int rc = rename_entry(a, b, move, overwrite);
    leave();
    return rc;
}

EXPORT int __stdcall FsExecuteFileW(HWND w, WCHAR *remote, WCHAR *verb)
{
    U8(remote, s);
    U8(verb, v);
    enter();
    int rc = execute(w, s, v);
    leave();
    return rc;
}

EXPORT int __stdcall FsExecuteFile(HWND w, char *remote, char *verb)
{
    A2U8(remote, s);
    A2U8(verb, v);
    enter();
    int rc = execute(w, s, v);
    leave();
    return rc;
}

EXPORT void __stdcall FsStatusInfoW(WCHAR *remote, int start_end, int op)
{
    (void)op;
    U8(remote, s);
    enter();
    status(s, start_end);
    leave();
}

EXPORT void __stdcall FsStatusInfo(char *remote, int start_end, int op)
{
    (void)op;
    A2U8(remote, s);
    enter();
    status(s, start_end);
    leave();
}

EXPORT BOOL __stdcall FsDisconnectW(WCHAR *root)
{
    (void)root;
    enter();
    for (int d = 0; d < 26; d++)
        unmount(d);
    leave();
    return TRUE;
}

EXPORT BOOL __stdcall FsDisconnect(char *root)
{
    return FsDisconnectW((WCHAR *)root);
}

EXPORT void __stdcall FsGetDefRootName(char *name, int len)
{
    snprintf(name, (size_t)len, "UDF discs");
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
    (void)h;
    (void)r;
    if (why == DLL_PROCESS_DETACH && lock_ready) {
        for (int d = 0; d < 26; d++)        /* (anything still open is written) */
            unmount(d);
        DeleteCriticalSection(&lock);
        lock_ready = false;
    }
    return TRUE;
}
