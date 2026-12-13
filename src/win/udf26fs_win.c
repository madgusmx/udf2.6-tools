/*
 * udf26fs_win.c - udf26fs on Windows: the UDF file system as a drive letter
 * (or a folder), through WinFsp's native API (FSP_FILE_SYSTEM_INTERFACE)
 * over the inode-based udf_fs_* API, the same core as the Linux FUSE
 * front end.
 *
 *   udf26fs [-o ro] [-o speed=N] [-o verify|noverify|verify=onerror] DEVICE|IMAGE X:
 *
 * WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
 * (https://github.com/winfsp/winfsp), used under its FLOSS exception: its
 * DLL is loaded from WinFsp's installation folder.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <assert.h>             /* static_assert, used by WinFsp's headers */
/* WinFsp's headers declare _ReadWriteBarrier as a function (MSVC's
 * intrinsic); mingw has it as a macro: a function here instead */
#pragma push_macro("_ReadWriteBarrier")
#undef _ReadWriteBarrier
#include <winfsp/winfsp.h>
void _ReadWriteBarrier(void) { __asm__ __volatile__("" ::: "memory"); }
#pragma pop_macro("_ReadWriteBarrier")

/* WinFsp's functions, taken from its DLL in its installation folder (found
 * by FspLoad) rather than imported: no copy of the DLL, nothing on PATH */
#define WINFSP_FUNCS(X) X(FspFileSystemCreate) X(FspFileSystemDelete) X(FspFileSystemSetMountPoint) \
    X(FspFileSystemStartDispatcher) X(FspFileSystemStopDispatcher) X(FspFileSystemAcquireDirectoryBuffer) \
    X(FspFileSystemReleaseDirectoryBuffer) X(FspFileSystemFillDirectoryBuffer) \
    X(FspFileSystemReadDirectoryBuffer) X(FspFileSystemDeleteDirectoryBuffer)
#define WINFSP_PTR(n) static __typeof__(&n) p_##n;
WINFSP_FUNCS(WINFSP_PTR)

static bool winfsp_load(void)
{
    PVOID m = NULL;
    if (!NT_SUCCESS(FspLoad(&m)) || !m)
        return false;
#define WINFSP_GET(n) if (!(p_##n = (__typeof__(&n))(void *)GetProcAddress((HMODULE)m, #n))) return false;
    WINFSP_FUNCS(WINFSP_GET)
    return true;
}
#define FspFileSystemCreate                 (*p_FspFileSystemCreate)
#define FspFileSystemDelete                 (*p_FspFileSystemDelete)
#define FspFileSystemSetMountPoint          (*p_FspFileSystemSetMountPoint)
#define FspFileSystemStartDispatcher        (*p_FspFileSystemStartDispatcher)
#define FspFileSystemStopDispatcher         (*p_FspFileSystemStopDispatcher)
#define FspFileSystemAcquireDirectoryBuffer (*p_FspFileSystemAcquireDirectoryBuffer)
#define FspFileSystemReleaseDirectoryBuffer (*p_FspFileSystemReleaseDirectoryBuffer)
#define FspFileSystemFillDirectoryBuffer    (*p_FspFileSystemFillDirectoryBuffer)
#define FspFileSystemReadDirectoryBuffer    (*p_FspFileSystemReadDirectoryBuffer)
#define FspFileSystemDeleteDirectoryBuffer  (*p_FspFileSystemDeleteDirectoryBuffer)
#include <sddl.h>
#include <winioctl.h>
#include <string.h>
#include <wchar.h>

#include "udf_dev.h"
#include "udf_fs.h"
#include "udf_mon.h"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

static udf_fs_t *g_fs;
static PSECURITY_DESCRIPTOR g_sd;          /* every file: full access for everyone */
static ULONG g_sd_len;
static HANDLE g_stop;
static WCHAR g_label[33] = L"UDF";
static udf_fs_ctx_t g_ctx = { 0, 0, 022 };

typedef struct {
    uint64_t ino;
    bool dir;
    PVOID dirbuf;                           /* WinFsp's directory buffer */
} ctx_t;

/* ------------------------------------------------------------------ */
/* conversions */

static NTSTATUS nt(int err)
{
    /* counted for udf26top (a name not found is an answer, not an error) */
    if (err && err != ENOENT && err != -ENOENT)
        atomic_fetch_add_explicit(&udf_mon_op_errors, 1, memory_order_relaxed);
    switch (err < 0 ? -err : err) {
    case 0: return STATUS_SUCCESS;
    case ENOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
    case EEXIST: return STATUS_OBJECT_NAME_COLLISION;
    case ENOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case ENOSPC: return STATUS_DISK_FULL;
    case EROFS: return STATUS_MEDIA_WRITE_PROTECTED;
    case EACCES: case EPERM: return STATUS_ACCESS_DENIED;
    case ENOTDIR: return STATUS_NOT_A_DIRECTORY;
    case EISDIR: return STATUS_FILE_IS_A_DIRECTORY;
    case ENAMETOOLONG: case EINVAL: return STATUS_OBJECT_NAME_INVALID;
    case ENOMEM: return STATUS_INSUFFICIENT_RESOURCES;
    case EFBIG: return STATUS_FILE_TOO_LARGE;
    case ENODEV: case ENOMEDIUM: return STATUS_NO_MEDIA_IN_DEVICE;
    case EIO: return STATUS_IO_DEVICE_ERROR;
    default: return STATUS_UNSUCCESSFUL;
    }
}

static UINT64 filetime(const struct timespec *t)
{
    return ((UINT64)t->tv_sec + 11644473600ULL) * 10000000ULL + (UINT64)t->tv_nsec / 100;
}

static struct timespec from_filetime(UINT64 ft)
{
    struct timespec t;
    t.tv_sec = (time_t)(ft / 10000000ULL - 11644473600ULL);
    t.tv_nsec = (long)(ft % 10000000ULL) * 100;
    return t;
}

static UINT32 attributes(const udf_stat_t *st)
{
    UINT32 a = S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if (!(st->st_mode & 0222))
        a |= FILE_ATTRIBUTE_READONLY;
    return a;
}

static void file_info(const udf_stat_t *st, FSP_FSCTL_FILE_INFO *fi)
{
    memset(fi, 0, sizeof(*fi));
    fi->FileAttributes = attributes(st);
    fi->FileSize = S_ISDIR(st->st_mode) ? 0 : (UINT64)st->st_size;
    fi->AllocationSize = (fi->FileSize + 2047) / 2048 * 2048;
    fi->CreationTime = filetime(&st->st_ctim);
    fi->LastAccessTime = filetime(&st->st_atim);
    fi->LastWriteTime = filetime(&st->st_mtim);
    fi->ChangeTime = filetime(&st->st_ctim);
    fi->IndexNumber = st->st_ino;
    fi->HardLinks = 0;
}

/* a UTF-16 name as UTF-8 (malloc'd) */
static char *utf8(PCWSTR w, size_t len)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, NULL, 0, NULL, NULL);
    char *s = malloc((size_t)n + 1);
    if (!s)
        return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, s, n, NULL, NULL);
    s[n] = 0;
    return s;
}

/* Walks a Windows path ("\a\b\c") from the root. With parent_only, stops at
 * the last component's directory and gives that component's name. The inode
 * it ends on keeps one lookup (forget it); the others are forgotten. */
static NTSTATUS walk(PCWSTR path, bool parent_only, uint64_t *ino, udf_stat_t *st, char **last)
{
    uint64_t cur = UDF_FS_ROOT_INO;
    bool counted = false;                   /* cur holds a lookup */
    udf_stat_t s;
    int err = udf_fs_getattr(g_fs, cur, &s);
    if (err)
        return nt(err);
    if (last)
        *last = NULL;
    PCWSTR p = path;
    while (*p == L'\\')
        p++;
    while (*p) {
        PCWSTR e = p;
        while (*e && *e != L'\\')
            e++;
        PCWSTR next = e;
        while (*next == L'\\')
            next++;
        char *name = utf8(p, (size_t)(e - p));
        if (!name)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (parent_only && !*next) {        /* the last component: its directory is cur */
            *last = name;
            break;
        }
        if (!S_ISDIR(s.st_mode)) {
            free(name);
            err = -ENOTDIR;
        } else {
            uint64_t prev = cur;
            err = udf_fs_lookup(g_fs, prev, name, &s);
            free(name);
            if (!err) {
                if (counted)
                    udf_fs_forget(g_fs, prev, 1);
                cur = s.st_ino;
                counted = true;
            }
        }
        if (err) {
            if (counted)
                udf_fs_forget(g_fs, cur, 1);
            /* a missing directory on the way: path not found */
            return err == -ENOENT && *next ? STATUS_OBJECT_PATH_NOT_FOUND : nt(err);
        }
        p = next;
    }
    /* (the root is never forgotten below one lookup: forgetting it is harmless) */
    *ino = cur;
    if (st)
        *st = s;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* the file system */

static NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM *f, FSP_FSCTL_VOLUME_INFO *vi)
{
    udf_mon_op(MON_STATFS);
    (void)f;
    struct statvfs sv;
    int err = udf_fs_statfs(g_fs, &sv);
    if (err)
        return nt(err);
    vi->TotalSize = (UINT64)sv.f_blocks * sv.f_frsize;
    vi->FreeSize = (UINT64)sv.f_bavail * sv.f_frsize;
    vi->VolumeLabelLength = (UINT16)(wcslen(g_label) * sizeof(WCHAR));
    memcpy(vi->VolumeLabel, g_label, vi->VolumeLabelLength);
    return STATUS_SUCCESS;
}

static NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM *f, PWSTR name, PUINT32 attr, PSECURITY_DESCRIPTOR sd,
                                  SIZE_T *sd_len)
{
    udf_mon_op(MON_LOOKUP);
    (void)f;
    uint64_t ino;
    udf_stat_t st;
    NTSTATUS s = walk(name, false, &ino, &st, NULL);
    if (!NT_SUCCESS(s))
        return s;
    udf_fs_forget(g_fs, ino, 1);
    if (attr)
        *attr = attributes(&st);
    if (sd_len) {
        if (*sd_len < g_sd_len) {
            *sd_len = g_sd_len;
            return STATUS_BUFFER_OVERFLOW;
        }
        *sd_len = g_sd_len;
        if (sd)
            memcpy(sd, g_sd, g_sd_len);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS opened(uint64_t ino, const udf_stat_t *st, bool truncate, PVOID *pctx, FSP_FSCTL_FILE_INFO *fi)
{
    ctx_t *c = calloc(1, sizeof(*c));
    if (!c) {
        udf_fs_forget(g_fs, ino, 1);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    c->ino = ino;
    c->dir = S_ISDIR(st->st_mode);
    if (!c->dir) {
        int err = udf_fs_open(g_fs, ino, truncate);
        if (err) {
            udf_fs_forget(g_fs, ino, 1);
            free(c);
            return nt(err);
        }
    }
    udf_stat_t now;
    file_info(udf_fs_getattr(g_fs, ino, &now) ? st : &now, fi);
    *pctx = c;
    return STATUS_SUCCESS;
}

static NTSTATUS Create(FSP_FILE_SYSTEM *f, PWSTR name, UINT32 copt, UINT32 access, UINT32 fattr,
                       PSECURITY_DESCRIPTOR sd, UINT64 alloc, PVOID *pctx, FSP_FSCTL_FILE_INFO *fi)
{
    (void)f; (void)access; (void)sd; (void)alloc;
    uint64_t parent;
    char *last;
    NTSTATUS s = walk(name, true, &parent, NULL, &last);
    if (!NT_SUCCESS(s))
        return s;
    if (!last) {
        udf_fs_forget(g_fs, parent, 1);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    udf_mon_op((copt & FILE_DIRECTORY_FILE) ? MON_MKDIR : MON_CREATE);
    mode_t mode = (fattr & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
    udf_stat_t st;
    int err = (copt & FILE_DIRECTORY_FILE) ? udf_fs_mkdir(g_fs, &g_ctx, parent, last, S_IFDIR | 0777, &st)
                                           : udf_fs_mknod(g_fs, &g_ctx, parent, last, S_IFREG | mode, &st);
    free(last);
    udf_fs_forget(g_fs, parent, 1);
    if (err)
        return nt(err);
    return opened(st.st_ino, &st, false, pctx, fi);
}

static NTSTATUS Open(FSP_FILE_SYSTEM *f, PWSTR name, UINT32 copt, UINT32 access, PVOID *pctx,
                     FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_OPEN);
    (void)f; (void)copt; (void)access;
    uint64_t ino;
    udf_stat_t st;
    NTSTATUS s = walk(name, false, &ino, &st, NULL);
    if (!NT_SUCCESS(s))
        return s;
    return opened(ino, &st, false, pctx, fi);
}

static NTSTATUS GetFileInfo(FSP_FILE_SYSTEM *f, PVOID pc, FSP_FSCTL_FILE_INFO *fi)
{
    (void)f;
    udf_stat_t st;
    int err = udf_fs_getattr(g_fs, ((ctx_t *)pc)->ino, &st);
    if (err)
        return nt(err);
    file_info(&st, fi);
    return STATUS_SUCCESS;
}

static NTSTATUS Overwrite(FSP_FILE_SYSTEM *f, PVOID pc, UINT32 fattr, BOOLEAN replace, UINT64 alloc,
                          FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_SETATTR);
    (void)fattr; (void)replace; (void)alloc;
    udf_stat_t a, out;
    memset(&a, 0, sizeof(a));
    a.st_size = 0;
    int err = udf_fs_setattr(g_fs, ((ctx_t *)pc)->ino, &a, UDF_SET_SIZE, &out);
    if (err)
        return nt(err);
    return GetFileInfo(f, pc, fi);
}

static void Cleanup(FSP_FILE_SYSTEM *f, PVOID pc, PWSTR name, ULONG flags)
{
    (void)f;
    ctx_t *c = pc;
    if (!(flags & FspCleanupDelete) || !name)
        return;
    uint64_t parent;
    char *last;
    if (!NT_SUCCESS(walk(name, true, &parent, NULL, &last)))
        return;
    if (last) {
        udf_mon_op(c->dir ? MON_RMDIR : MON_UNLINK);
        int err = c->dir ? udf_fs_rmdir(g_fs, parent, last) : udf_fs_unlink(g_fs, parent, last);
        if (err)
            fprintf(stderr, "udf26fs: cannot delete: %s\n", strerror(-err));
        free(last);
    }
    udf_fs_forget(g_fs, parent, 1);
}

static void Close(FSP_FILE_SYSTEM *f, PVOID pc)
{
    udf_mon_op(MON_RELEASE);
    (void)f;
    ctx_t *c = pc;
    if (!c->dir)
        udf_fs_release(g_fs, c->ino);
    udf_fs_forget(g_fs, c->ino, 1);
    if (c->dirbuf)
        FspFileSystemDeleteDirectoryBuffer(&c->dirbuf);
    free(c);
}

static NTSTATUS Read(FSP_FILE_SYSTEM *f, PVOID pc, PVOID buf, UINT64 off, ULONG len, PULONG done)
{
    udf_mon_op(MON_READ);
    (void)f;
    ssize_t n = udf_fs_read(g_fs, ((ctx_t *)pc)->ino, buf, len, (off_t)off);
    if (n < 0)
        return nt((int)n);
    if (n == 0 && len) {
        *done = 0;
        return STATUS_END_OF_FILE;
    }
    *done = (ULONG)n;
    atomic_fetch_add_explicit(&udf_mon_app_read, (uint64_t)n, memory_order_relaxed);
    return STATUS_SUCCESS;
}

static NTSTATUS Write(FSP_FILE_SYSTEM *f, PVOID pc, PVOID buf, UINT64 off, ULONG len, BOOLEAN at_end,
                      BOOLEAN constrained, PULONG done, FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_WRITE);
    ctx_t *c = pc;
    udf_stat_t st;
    int err = udf_fs_getattr(g_fs, c->ino, &st);
    if (err)
        return nt(err);
    if (constrained) {                      /* paging I/O: never past the end */
        if (off >= (UINT64)st.st_size) {
            *done = 0;
            return GetFileInfo(f, pc, fi);
        }
        if (off + len > (UINT64)st.st_size)
            len = (ULONG)((UINT64)st.st_size - off);
    }
    if (at_end)
        off = (UINT64)st.st_size;
    ssize_t n = udf_fs_write(g_fs, c->ino, buf, len, (off_t)off);
    if (n < 0)
        return nt((int)n);
    *done = (ULONG)n;
    atomic_fetch_add_explicit(&udf_mon_app_written, (uint64_t)n, memory_order_relaxed);
    return GetFileInfo(f, pc, fi);
}

static NTSTATUS Flush(FSP_FILE_SYSTEM *f, PVOID pc, FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_FSYNC);
    int err = udf_fs_sync(g_fs);
    if (err)
        return nt(err);
    return pc ? GetFileInfo(f, pc, fi) : STATUS_SUCCESS;
}

static NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM *f, PVOID pc, UINT32 fattr, UINT64 ctime, UINT64 atime,
                             UINT64 mtime, UINT64 chtime, FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_SETATTR);
    (void)ctime; (void)chtime;
    ctx_t *c = pc;
    udf_stat_t a, out;
    memset(&a, 0, sizeof(a));
    int set = 0;
    if (atime) {
        a.st_atim = from_filetime(atime);
        set |= UDF_SET_ATIME;
    }
    if (mtime) {
        a.st_mtim = from_filetime(mtime);
        set |= UDF_SET_MTIME;
    }
    if (fattr != INVALID_FILE_ATTRIBUTES) {
        udf_stat_t st;
        if (!udf_fs_getattr(g_fs, c->ino, &st)) {
            a.st_mode = (fattr & FILE_ATTRIBUTE_READONLY) ? (st.st_mode & ~0222u) : (st.st_mode | 0200);
            if (a.st_mode != st.st_mode)
                set |= UDF_SET_MODE;
        }
    }
    if (set) {
        int err = udf_fs_setattr(g_fs, c->ino, &a, set, &out);
        if (err)
            return nt(err);
    }
    return GetFileInfo(f, pc, fi);
}

static NTSTATUS SetFileSize(FSP_FILE_SYSTEM *f, PVOID pc, UINT64 size, BOOLEAN alloc, FSP_FSCTL_FILE_INFO *fi)
{
    udf_mon_op(MON_SETATTR);
    ctx_t *c = pc;
    udf_stat_t st, a, out;
    int err = udf_fs_getattr(g_fs, c->ino, &st);
    if (err)
        return nt(err);
    /* the allocation size only shortens the file (space is given as written) */
    if (!alloc || size < (UINT64)st.st_size) {
        memset(&a, 0, sizeof(a));
        a.st_size = (int64_t)size;
        if ((err = udf_fs_setattr(g_fs, c->ino, &a, UDF_SET_SIZE, &out)))
            return nt(err);
    }
    return GetFileInfo(f, pc, fi);
}

static int not_empty(void *ctx, const char *name, const udf_stat_t *st, off_t next)
{
    (void)st; (void)next;
    if (strcmp(name, ".") && strcmp(name, "..")) {
        *(bool *)ctx = true;
        return 1;
    }
    return 0;
}

static NTSTATUS SetDelete(FSP_FILE_SYSTEM *f, PVOID pc, PWSTR name, BOOLEAN del)
{
    (void)f; (void)name;
    ctx_t *c = pc;
    if (!del || !c->dir)
        return STATUS_SUCCESS;
    bool any = false;
    udf_fs_readdir(g_fs, c->ino, 0, not_empty, &any);
    return any ? STATUS_DIRECTORY_NOT_EMPTY : STATUS_SUCCESS;
}

static NTSTATUS Rename(FSP_FILE_SYSTEM *f, PVOID pc, PWSTR name, PWSTR newname, BOOLEAN replace)
{
    udf_mon_op(MON_RENAME);
    (void)f; (void)pc;
    uint64_t op, np;
    char *on, *nn;
    NTSTATUS s = walk(name, true, &op, NULL, &on);
    if (!NT_SUCCESS(s))
        return s;
    s = walk(newname, true, &np, NULL, &nn);
    if (!NT_SUCCESS(s)) {
        free(on);
        udf_fs_forget(g_fs, op, 1);
        return s;
    }
    int err = on && nn ? udf_fs_rename(g_fs, op, on, np, nn, replace ? 0 : RENAME_NOREPLACE) : -EINVAL;
    free(on);
    free(nn);
    udf_fs_forget(g_fs, op, 1);
    udf_fs_forget(g_fs, np, 1);
    return err == -EEXIST && !replace ? STATUS_OBJECT_NAME_COLLISION : nt(err);
}

static NTSTATUS GetSecurity(FSP_FILE_SYSTEM *f, PVOID pc, PSECURITY_DESCRIPTOR sd, SIZE_T *sd_len)
{
    (void)f; (void)pc;
    if (*sd_len < g_sd_len) {
        *sd_len = g_sd_len;
        return STATUS_BUFFER_OVERFLOW;
    }
    *sd_len = g_sd_len;
    if (sd)
        memcpy(sd, g_sd, g_sd_len);
    return STATUS_SUCCESS;
}

static NTSTATUS SetSecurity(FSP_FILE_SYSTEM *f, PVOID pc, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd)
{
    (void)f; (void)pc; (void)si; (void)sd;
    return STATUS_SUCCESS;                  /* UDF keeps POSIX permissions, not ACLs */
}

/* A listing is gathered first and completed afterwards: udf_fs_readdir holds
 * the volume's lock while it calls back, and udf_fs_getattr takes it. */
typedef struct {
    char *name;
    udf_stat_t st;
} entry_t;

typedef struct {
    entry_t *e;
    size_t n, cap;
    bool root, nomem;
} list_t;

static int gather(void *ctx, const char *name, const udf_stat_t *st, off_t next)
{
    (void)next;
    list_t *l = ctx;
    if (l->root && (!strcmp(name, ".") || !strcmp(name, "..")))
        return 0;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        entry_t *e = realloc(l->e, cap * sizeof(*e));
        if (!e) {
            l->nomem = true;
            return 1;
        }
        l->e = e;
        l->cap = cap;
    }
    if (!(l->e[l->n].name = strdup(name))) {
        l->nomem = true;
        return 1;
    }
    l->e[l->n++].st = *st;
    return 0;
}

static NTSTATUS ReadDirectory(FSP_FILE_SYSTEM *f, PVOID pc, PWSTR pattern, PWSTR marker, PVOID buf, ULONG len,
                              PULONG done)
{
    udf_mon_op(MON_READDIR);
    (void)f; (void)pattern;
    ctx_t *c = pc;
    NTSTATUS s;
    if (FspFileSystemAcquireDirectoryBuffer(&c->dirbuf, marker == NULL, &s)) {
        list_t l = { NULL, 0, 0, c->ino == UDF_FS_ROOT_INO, false };
        int err = udf_fs_readdir(g_fs, c->ino, 0, gather, &l);
        NTSTATUS fs = err ? nt(err) : l.nomem ? STATUS_INSUFFICIENT_RESOURCES : STATUS_SUCCESS;
        for (size_t k = 0; k < l.n; k++) {
            const char *name = l.e[k].name;
            if (NT_SUCCESS(fs)) {
                WCHAR wname[256];
                int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 256);
                if (n > 0) {
                    union {
                        FSP_FSCTL_DIR_INFO d;
                        UINT8 b[sizeof(FSP_FSCTL_DIR_INFO) + 256 * sizeof(WCHAR)];
                    } u;
                    memset(&u.d, 0, sizeof(u.d));
                    u.d.Size = (UINT16)(sizeof(FSP_FSCTL_DIR_INFO) + (size_t)(n - 1) * sizeof(WCHAR));
                    udf_stat_t full = l.e[k].st;
                    /* the listing gives the type; the rest from the inode, loaded
                     * if it is not in RAM yet (getattr only sees loaded ones: a
                     * file nobody had opened was listed with size 0) */
                    udf_stat_t got;
                    if (strcmp(name, ".") && strcmp(name, "..") && udf_fs_lookup(g_fs, c->ino, name, &got) == 0) {
                        full = got;
                        udf_fs_forget(g_fs, got.st_ino, 1);
                    }
                    file_info(&full, &u.d.FileInfo);
                    memcpy(u.d.FileNameBuf, wname, (size_t)(n - 1) * sizeof(WCHAR));
                    if (!FspFileSystemFillDirectoryBuffer(&c->dirbuf, &u.d, &fs) && NT_SUCCESS(fs))
                        fs = STATUS_INSUFFICIENT_RESOURCES;
                }
            }
            free(l.e[k].name);
        }
        free(l.e);
        FspFileSystemReleaseDirectoryBuffer(&c->dirbuf);
        if (!NT_SUCCESS(fs))
            return fs;
    }
    if (!NT_SUCCESS(s))
        return s;
    FspFileSystemReadDirectoryBuffer(&c->dirbuf, marker, buf, len, done);
    return STATUS_SUCCESS;
}

static FSP_FILE_SYSTEM_INTERFACE iface = {
    .GetVolumeInfo = GetVolumeInfo,
    .GetSecurityByName = GetSecurityByName,
    .Create = Create,
    .Open = Open,
    .Overwrite = Overwrite,
    .Cleanup = Cleanup,
    .Close = Close,
    .Read = Read,
    .Write = Write,
    .Flush = Flush,
    .GetFileInfo = GetFileInfo,
    .SetBasicInfo = SetBasicInfo,
    .SetFileSize = SetFileSize,
    .Rename = Rename,
    .GetSecurity = GetSecurity,
    .SetSecurity = SetSecurity,
    .ReadDirectory = ReadDirectory,
    .SetDelete = SetDelete,
};

/* ------------------------------------------------------------------ */

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    SetEvent(g_stop);
    return TRUE;
}

/* the event another udf26fs (-u) sets to unmount: one name per mount point */
static HANDLE unmount_event(const char *mnt, bool create)
{
    char name[MAX_PATH + 40];
    int n = snprintf(name, sizeof(name), "Global\\udf26fs-unmount-");
    for (const char *p = mnt; *p && n < (int)sizeof(name) - 1; p++)
        name[n++] = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : (*p == '\\' || *p == '/' || *p == ':') ? '_' : *p;
    name[n] = 0;
    HANDLE h = create ? CreateEventA(NULL, TRUE, FALSE, name) : OpenEventA(EVENT_MODIFY_STATE, FALSE, name);
    if (!h) {                               /* no right to the global namespace: this session's */
        memmove(name, "Local\\", 6);
        memmove(name + 6, name + 7, strlen(name + 7) + 1);
        h = create ? CreateEventA(NULL, TRUE, FALSE, name) : OpenEventA(EVENT_MODIFY_STATE, FALSE, name);
    }
    return h;
}

/* The drive letter of DEVICE ("D:" or "\\.\D:"), 0 for an image or a disk */
static char dev_letter(const char *dev)
{
    const char *p = !strncmp(dev, "\\\\.\\", 4) ? dev + 4 : dev;
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' &&
        (!p[2] || (p[2] == '\\' && !p[3])))
        return (char)(p[0] & ~0x20);
    return 0;
}

/* Taking the drive's own letter: Windows' volume lets go of it while udf26fs
 * has the disc, and gets it back at unmount */
static WCHAR g_vol[64];                     /* \\?\Volume{...}\ of the letter given up */
static WCHAR g_letter[4];                   /* "D:\" */

static int take_letter(char l)
{
    g_letter[0] = (WCHAR)l, g_letter[1] = L':', g_letter[2] = L'\\', g_letter[3] = 0;
    if (!GetVolumeNameForVolumeMountPointW(g_letter, g_vol, sizeof(g_vol) / sizeof(WCHAR)))
        return -udf_win_errno(GetLastError());
    if (!DeleteVolumeMountPointW(g_letter)) {
        int err = -udf_win_errno(GetLastError());
        g_vol[0] = 0;
        return err;
    }
    return 0;
}

static void give_letter_back(void)
{
    if (!g_vol[0])
        return;
    if (!SetVolumeMountPointW(g_letter, g_vol)) {
        char v[80];
        WideCharToMultiByte(CP_UTF8, 0, g_vol, -1, v, sizeof(v), NULL, NULL);
        fprintf(stderr, "udf26fs: could not give %c: back to the drive (error %lu); as administrator:\n"
                        "  mountvol %c: %s\n", (char)g_letter[0], GetLastError(), (char)g_letter[0], v);
    }
    g_vol[0] = 0;
}

/* "Slimtype ES1 1": who made the drive, its model and its firmware, for udf26top */
static void drive_name(const char *dev)
{
    HANDLE h = CreateFileA(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery, { 0 } };
    union { STORAGE_DEVICE_DESCRIPTOR d; char b[1024]; } u;
    DWORD got;
    memset(&u, 0, sizeof(u));
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &u, sizeof(u) - 1, &got, NULL)) {
        DWORD at[3] = { u.d.VendorIdOffset, u.d.ProductIdOffset, u.d.ProductRevisionOffset };
        size_t n = 0;
        for (int i = 0; i < 3; i++) {
            if (!at[i] || at[i] >= sizeof(u))
                continue;
            for (const char *p = u.b + at[i]; *p && n < sizeof(udf_mon_drive) - 2; p++)
                if (*p != ' ' || (n && udf_mon_drive[n - 1] != ' '))    /* padded with spaces */
                    udf_mon_drive[n++] = *p;
            if (n && udf_mon_drive[n - 1] != ' ')
                udf_mon_drive[n++] = ' ';
        }
        while (n && udf_mon_drive[n - 1] == ' ')
            n--;
        udf_mon_drive[n] = 0;
    }
    CloseHandle(h);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: udf26fs [-o ro] [-o speed=N] [-o verify|noverify|verify=onerror] DEVICE|IMAGE [X:]\n"
            "       udf26fs -u X:   unmount (from another console)\n"
            "  DEVICE  D: (an optical drive or a disk's partition), \\\\.\\PhysicalDriveN, or an image file\n"
            "  X:      where it appears: by default the drive's own letter (D: stays D:, given back\n"
            "          at unmount; needs an administrator); another free letter, * for any,\n"
            "          or an empty folder\n"
            "  -o noverify       do not read writes back (default: checked on optical discs)\n"
            "  -o verify=onerror read writes back only after a write fails (new, good discs)\n"
            "  Ctrl+C unmounts (everything is written first).\n"
            "udf26fs %s. WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos\n"
            "  (https://github.com/winfsp/winfsp)\n", UDF_VERSION);
}

int main(int argc, char **argv)
{
    bool ro = false;
    int verify = -1;                    /* -1 default, 0 off, 1 on, UDF_BC_VERIFY_ONERROR */
    const char *dev = NULL, *mnt = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) {
            char *o = argv[++i];
            for (char *t = strtok(o, ","); t; t = strtok(NULL, ","))
                if (!strcmp(t, "ro"))
                    ro = true;
                else if (!strcmp(t, "verify"))
                    verify = 1;
                else if (!strcmp(t, "noverify"))
                    verify = 0;
                else if (!strcmp(t, "verify=onerror"))
                    verify = UDF_BC_VERIFY_ONERROR;
                else if (!strncmp(t, "speed=", 6))
                    udf_dev_write_speed_x = (unsigned)atoi(t + 6), udf_dev_write_speed_auto = false;
                else {
                    fprintf(stderr, "udf26fs: unknown option %s\n", t);
                    return 2;
                }
        } else if (!strcmp(argv[i], "-u") && i + 1 < argc) {
            HANDLE h = unmount_event(argv[i + 1], false);
            if (!h) {
                fprintf(stderr, "udf26fs: nothing mounted on %s\n", argv[i + 1]);
                return 1;
            }
            SetEvent(h);
            CloseHandle(h);
            printf("udf26fs: unmounting %s; do NOT remove the disc until the udf26fs that mounted it ends\n"
                   "         (it is still writing and checking)\n", argv[i + 1]);
            return 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else if (!dev)
            dev = argv[i];
        else if (!mnt)
            mnt = argv[i];
        else {
            usage();
            return 2;
        }
    }
    /* "D:" means the drive: \\.\D:; without X:, its own letter */
    static char devpath[8], same[3];
    char letter = dev ? dev_letter(dev) : 0;
    if (letter) {
        snprintf(devpath, sizeof(devpath), "\\\\.\\%c:", letter);
        dev = devpath;
        if (!mnt) {
            snprintf(same, sizeof(same), "%c:", letter);
            mnt = same;
        }
    }
    if (!dev || !mnt) {
        usage();
        return 2;
    }
    bool take = letter && dev_letter(mnt) == letter;
    if (!winfsp_load()) {
        fprintf(stderr, "udf26fs: WinFsp is not installed (https://github.com/winfsp/winfsp)\n");
        return 1;
    }

    udf_fs_options_t fo;
    memset(&fo, 0, sizeof(fo));
    fo.read_only = ro;
    udf_bc_config_t cache;
    udf_bc_default_config(&cache);
    cache.verify = verify;
    fo.cache = &cache;
    if (!strncmp(dev, "\\\\.\\", 4))
        drive_name(dev);
    int err = udf_fs_mount(dev, &fo, &g_fs);
    if (err == -EROFS && !ro) {             /* a pressed or closed disc: read it */
        fprintf(stderr, "udf26fs: %s cannot be written: mounted read-only\n", dev);
        fo.read_only = ro = true;
        err = udf_fs_mount(dev, &fo, &g_fs);
    }
    if (err) {
        fprintf(stderr, "udf26fs: cannot mount %s: %s\n", dev, strerror(-err));
        return 1;
    }
    ro = !udf_fs_writable(g_fs);
    if (take && (err = take_letter(letter))) {
        fprintf(stderr, "udf26fs: cannot take %c: from the drive: %s%s\n", letter, strerror(-err),
                err == -EACCES ? " (run as administrator, or give another letter: udf26fs D: U:)" : "");
        udf_fs_unmount(g_fs);
        return 1;
    }

    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)",
                                                              SDDL_REVISION_1, &g_sd, &g_sd_len)) {
        fprintf(stderr, "udf26fs: security descriptor: error %lu\n", GetLastError());
        udf_fs_unmount(g_fs);
        return 1;
    }

    FSP_FSCTL_VOLUME_PARAMS vp;
    memset(&vp, 0, sizeof(vp));
    vp.SectorSize = (UINT16)udf_fs_block_size(g_fs);
    vp.SectorsPerAllocationUnit = 1;
    vp.MaxComponentLength = 255;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    vp.VolumeCreationTime = (UINT64)now.dwHighDateTime << 32 | now.dwLowDateTime;
    vp.VolumeSerialNumber = (UINT32)(vp.VolumeCreationTime / (10000ULL * 1000));
    vp.FileInfoTimeout = 1000;
    vp.CaseSensitiveSearch = 1;             /* UDF names are case-sensitive */
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 1;
    vp.PostCleanupWhenModifiedOnly = 1;
    vp.UmFileContextIsUserContext2 = 1;
    vp.ReadOnlyVolume = ro;
    wcscpy(vp.FileSystemName, L"UDF");

    FSP_FILE_SYSTEM *fsp;
    NTSTATUS s = FspFileSystemCreate((PWSTR)L"" FSP_FSCTL_DISK_DEVICE_NAME, &vp, &iface, &fsp);
    if (!NT_SUCCESS(s)) {
        fprintf(stderr, "udf26fs: WinFsp: cannot create the file system (0x%08lx)\n", (unsigned long)s);
        if (LOWORD(GetVersion()) == 0x0106)     /* 6.1 */
            fprintf(stderr, "  Windows 7 loads WinFsp's driver only with Microsoft's updates KB4490628 and KB4474419\n");
        udf_fs_unmount(g_fs);
        give_letter_back();
        return 1;
    }
    WCHAR wmnt[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, mnt, -1, wmnt, MAX_PATH);
    s = FspFileSystemSetMountPoint(fsp, strcmp(mnt, "*") ? wmnt : NULL);
    if (NT_SUCCESS(s))
        s = FspFileSystemStartDispatcher(fsp, 0);
    if (!NT_SUCCESS(s)) {
        fprintf(stderr, "udf26fs: cannot mount on %s (0x%08lx)\n", mnt, (unsigned long)s);
        FspFileSystemDelete(fsp);
        udf_fs_unmount(g_fs);
        give_letter_back();
        return 1;
    }
    char where[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, FspFileSystemMountPoint(fsp), -1, where, sizeof(where), NULL, NULL);
    printf("udf26fs: %s on %s%s; Ctrl+C unmounts\n", dev, where, ro ? " (read-only)" : "");
    fflush(stdout);

    if (udf_mon_start(g_fs, dev, where, 0))
        fprintf(stderr, "udf26fs: udf26top will not see this mount\n");

    g_stop = unmount_event(mnt, true);
    if (!g_stop)
        g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    WaitForSingleObject(g_stop, INFINITE);

    printf("udf26fs: unmounting (writing everything); do NOT remove the disc yet...\n");
    fflush(stdout);
    ULONGLONG t0 = GetTickCount64();
    FspFileSystemStopDispatcher(fsp);
    FspFileSystemDelete(fsp);
    ULONGLONG t1 = GetTickCount64();
    err = udf_fs_unmount(g_fs);
    ULONGLONG t2 = GetTickCount64();
    give_letter_back();                     /* after the disc is let go */
    udf_mon_stop();
    printf("udf26fs: unmount took %.1f s (Windows let go %.1f s, writing %.1f s, letter %.1f s)\n",
           (GetTickCount64() - t0) / 1e3, (t1 - t0) / 1e3, (t2 - t1) / 1e3, (GetTickCount64() - t2) / 1e3);
    LocalFree(g_sd);
    if (err) {
        fprintf(stderr, "udf26fs: unmount: %s\n", strerror(-err));
        return 1;
    }
    printf("udf26fs: unmounted; the disc can be removed now\n");
    return 0;
}
