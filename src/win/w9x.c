/*
 * w9x.c - the 32-bit Windows programs on Windows 95, 98 and ME.
 *
 * Two things:
 *
 *  - Their commands to an optical drive. Windows 9x has no SCSI pass-through
 *    of its own (SPTI is NT's): udf26.vxd, the driver of 9x, sends them for
 *    us (windows/9x/udf26ioc.h). A drive "E:" is opened as a handle of the
 *    driver, and its commands go through DeviceIoControl.
 *
 *  - The functions of Windows 2000 and later that the programs (and the
 *    static winpthreads in them) import. A program that imports a function
 *    Windows does not have is not even loaded, so each one here is found at
 *    run time, and on 9x something else does its work.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifndef _WIN64
#include <string.h>
#include <wincrypt.h>

#include "udf_win.h"
#include "../../windows/9x/udf26ioc.h"

bool udf_win_9x(void)
{
    return (GetVersion() & 0x80000000u) != 0;
}

/* ---- drives through udf26.vxd ---- */

static signed char vxd_drive[256];          /* fd -> 1 + drive (0: A:); 0: not one */
static HANDLE vxd_handle[256];              /* fd -> its handle of udf26.vxd (msvcrt takes none of a VxD) */

HANDLE udf_w9x_handle(int fd)
{
    return fd >= 0 && fd < 256 && vxd_drive[fd] ? vxd_handle[fd] : NULL;
}

int udf_w9x_drive(int fd)
{
    return fd >= 0 && fd < 256 ? vxd_drive[fd] - 1 : -1;
}

int udf_w9x_open(char letter, int flags)
{
    HANDLE h = CreateFileA("\\\\.\\UDF26", 0, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "udf: udf26.vxd is not loaded: install udf26 for Windows 95, 98 and ME, and restart\n");
        errno = ENODEV;
        return -1;
    }
    DWORD level = 0, got = 0;
    if (!DeviceIoControl(h, UDF26_IOC_VERSION, NULL, 0, &level, sizeof(level), &got, NULL) ||
        level < UDF26_IOC_LEVEL) {
        fprintf(stderr, "udf: this udf26.vxd is older than this program: install the same version of both\n");
        CloseHandle(h);
        errno = ENOTSUP;
        return -1;
    }
    (void)flags;
    /* a descriptor of its own (the null device), so that no file gets its number */
    int fd = _open("NUL", O_RDWR | O_BINARY);
    if (fd < 0 || fd >= 256) {
        if (fd >= 0)
            _close(fd);
        CloseHandle(h);
        errno = EMFILE;
        return -1;
    }
    vxd_handle[fd] = h;
    vxd_drive[fd] = (signed char)(1 + ((letter | 0x20) - 'a'));
    return fd;
}

void udf_w9x_close(int fd)
{
    if (fd >= 0 && fd < 256 && vxd_drive[fd]) {
        CloseHandle(vxd_handle[fd]);
        vxd_drive[fd] = 0;
    }
}

int udf_w9x_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                unsigned timeout_ms, uint8_t sense[3])
{
    struct udf26_scsi *s;
    size_t n = sizeof(*s) + len;
    int err = 0;

    if (cdb_len < 6 || cdb_len > 16)
        return -EINVAL;
    if (len > 0x10000)
        return -EINVAL;                     /* the device layer halves the piece */
    if (!(s = calloc(1, n))) {
        fprintf(stderr, "udf: no memory for a command of %lu bytes\n", (unsigned long)len);
        return -ENOMEM;
    }
    s->drive = (unsigned long)udf_w9x_drive(fd);
    s->dir = len ? (unsigned long)dir : 0;
    s->len = (unsigned long)len;
    s->seconds = (timeout_ms + 999) / 1000;
    s->cdb_len = (unsigned char)cdb_len;
    memcpy(s->cdb, cdb, cdb_len);
    if (dir == 2 && len)
        memcpy(s + 1, buf, len);
    DWORD got = 0;
    if (!DeviceIoControl(udf_w9x_handle(fd), UDF26_IOC_SCSI, s, (DWORD)n, s, (DWORD)n, &got, NULL)) {
        DWORD e = GetLastError();
        fprintf(stderr, "udf: udf26.vxd refused command %02Xh (%lu bytes %s): Windows error %lu\n", cdb[0],
                (unsigned long)len, dir == 1 ? "in" : dir == 2 ? "out" : "", (unsigned long)e);
        err = -udf_win_errno(e);
    }
    else
        switch (s->status) {
        case 0:
            if (dir == 1 && len)
                memcpy(buf, s + 1, len);
            break;
        case 1:
            if (sense) {
                sense[0] = (uint8_t)(s->sense >> 16 & 15);
                sense[1] = (uint8_t)(s->sense >> 8);
                sense[2] = (uint8_t)s->sense;
            }
            err = -EIO;
            break;
        case 2: err = -EINVAL; break;       /* too much at once: halved */
        case 3:
            fprintf(stderr, "udf: udf26.vxd does not know the disc in this drive (it knows UDF discs only)\n");
            err = -ENODEV;
            break;
        default:
            fprintf(stderr, "udf: udf26.vxd has the disc mounted to write it itself\n");
            err = -EBUSY;
            break;
        }
    free(s);
    return err;
}

/* Windows mounts the disc again, with what was written to it. */
void udf_w9x_changed(int fd)
{
    DWORD drive = (DWORD)udf_w9x_drive(fd), got;
    DeviceIoControl(udf_w9x_handle(fd), UDF26_IOC_CHANGED, &drive, sizeof(drive), NULL, 0, &got, NULL);
}

/* ---- functions Windows 9x lacks (32-bit import names: __imp__Name@bytes) ---- */

static FARPROC find(const char *dll, const char *name)
{
    HMODULE m = GetModuleHandleA(dll);
    if (!m)
        m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* NAME is used when Windows has it (and, with NT_ONLY, is NT); else NAME_9x. */
#define SHIM(dll, nt_only, ret, name, bytes, params, args)                                          \
    static ret WINAPI name##_9x params;                                                             \
    static ret WINAPI name##_shim params                                                            \
    {                                                                                               \
        static ret (WINAPI *real_) params;                                                          \
        static int looked_;                                                                         \
        if (!looked_) {                                                                             \
            if (!(nt_only && udf_win_9x()))                                                         \
                real_ = (ret (WINAPI *) params)(void (*)(void))find(dll, #name);                    \
            looked_ = 1;                                                                            \
        }                                                                                           \
        return real_ ? real_ args : name##_9x args;                                                 \
    }                                                                                               \
    void *name##_imp __asm__("__imp__" #name "@" #bytes) = (void *)name##_shim;

SHIM("kernel32.dll", 0, HANDLE, FindFirstVolumeW, 8, (LPWSTR n, DWORD l), (n, l))
static HANDLE WINAPI FindFirstVolumeW_9x(LPWSTR n, DWORD l)
{
    (void)n; (void)l;
    SetLastError(ERROR_NO_MORE_FILES);
    return INVALID_HANDLE_VALUE;
}
SHIM("kernel32.dll", 0, BOOL, FindNextVolumeW, 12, (HANDLE h, LPWSTR n, DWORD l), (h, n, l))
static BOOL WINAPI FindNextVolumeW_9x(HANDLE h, LPWSTR n, DWORD l)
{
    (void)h; (void)n; (void)l;
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}
SHIM("kernel32.dll", 0, BOOL, FindVolumeClose, 4, (HANDLE h), (h))
static BOOL WINAPI FindVolumeClose_9x(HANDLE h)
{
    (void)h;
    return TRUE;
}
SHIM("kernel32.dll", 0, BOOL, GlobalMemoryStatusEx, 4, (LPMEMORYSTATUSEX m), (m))
static BOOL WINAPI GlobalMemoryStatusEx_9x(LPMEMORYSTATUSEX m)
{
    MEMORYSTATUS s;
    memset(&s, 0, sizeof(s));
    s.dwLength = sizeof(s);
    GlobalMemoryStatus(&s);
    m->dwMemoryLoad = s.dwMemoryLoad;
    m->ullTotalPhys = s.dwTotalPhys;
    m->ullAvailPhys = s.dwAvailPhys;
    m->ullTotalPageFile = s.dwTotalPageFile;
    m->ullAvailPageFile = s.dwAvailPageFile;
    m->ullTotalVirtual = s.dwTotalVirtual;
    m->ullAvailVirtual = s.dwAvailVirtual;
    m->ullAvailExtendedVirtual = 0;
    return TRUE;
}
/* 9x exports it, but it only fails there: winpthreads' condition variables
 * then wait for the lock instead of trying it */
SHIM("kernel32.dll", 1, BOOL, TryEnterCriticalSection, 4, (LPCRITICAL_SECTION c), (c))
static BOOL WINAPI TryEnterCriticalSection_9x(LPCRITICAL_SECTION c)
{
    EnterCriticalSection(c);
    return TRUE;
}
SHIM("kernel32.dll", 0, BOOL, IsDebuggerPresent, 0, (void), ())
static BOOL WINAPI IsDebuggerPresent_9x(void)
{
    return FALSE;
}
SHIM("kernel32.dll", 1, BOOL, GetHandleInformation, 8, (HANDLE h, LPDWORD f), (h, f))
static BOOL WINAPI GetHandleInformation_9x(HANDLE h, LPDWORD f)
{
    (void)h;
    *f = 0;
    return TRUE;                            /* (winpthreads: is the handle still one) */
}
SHIM("kernel32.dll", 1, BOOL, SetProcessAffinityMask, 8, (HANDLE h, DWORD_PTR m), (h, m))
static BOOL WINAPI SetProcessAffinityMask_9x(HANDLE h, DWORD_PTR m)
{
    (void)h; (void)m;
    return TRUE;                            /* one processor */
}
SHIM("kernel32.dll", 1, BOOL, GetSystemTimeAdjustment, 12, (PDWORD a, PDWORD i, PBOOL d), (a, i, d))
static BOOL WINAPI GetSystemTimeAdjustment_9x(PDWORD a, PDWORD i, PBOOL d)
{
    *a = *i = 550000;                       /* 55 ms, the PC timer's tick */
    *d = TRUE;
    return TRUE;
}
/* CryptoAPI: Windows 95 has it only with Internet Explorer 3.02 or later;
 * without it there is no encryption, and the programs still start */
#define CRYPT_FAIL { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
SHIM("advapi32.dll", 0, BOOL, CryptAcquireContextA, 20, (HCRYPTPROV *a, LPCSTR b, LPCSTR c, DWORD d, DWORD e),
     (a, b, c, d, e))
static BOOL WINAPI CryptAcquireContextA_9x(HCRYPTPROV *a, LPCSTR b, LPCSTR c, DWORD d, DWORD e)
{ (void)a; (void)b; (void)c; (void)d; (void)e; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptReleaseContext, 8, (HCRYPTPROV a, DWORD b), (a, b))
static BOOL WINAPI CryptReleaseContext_9x(HCRYPTPROV a, DWORD b) { (void)a; (void)b; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptImportKey, 24, (HCRYPTPROV a, const BYTE *b, DWORD c, HCRYPTKEY d, DWORD e,
     HCRYPTKEY *f), (a, b, c, d, e, f))
static BOOL WINAPI CryptImportKey_9x(HCRYPTPROV a, const BYTE *b, DWORD c, HCRYPTKEY d, DWORD e, HCRYPTKEY *f)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptDestroyKey, 4, (HCRYPTKEY a), (a))
static BOOL WINAPI CryptDestroyKey_9x(HCRYPTKEY a) { (void)a; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptSetKeyParam, 16, (HCRYPTKEY a, DWORD b, const BYTE *c, DWORD d), (a, b, c, d))
static BOOL WINAPI CryptSetKeyParam_9x(HCRYPTKEY a, DWORD b, const BYTE *c, DWORD d)
{ (void)a; (void)b; (void)c; (void)d; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptEncrypt, 28, (HCRYPTKEY a, HCRYPTHASH b, BOOL c, DWORD d, BYTE *e, DWORD *f,
     DWORD g), (a, b, c, d, e, f, g))
static BOOL WINAPI CryptEncrypt_9x(HCRYPTKEY a, HCRYPTHASH b, BOOL c, DWORD d, BYTE *e, DWORD *f, DWORD g)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; CRYPT_FAIL }
SHIM("advapi32.dll", 0, BOOL, CryptDecrypt, 24, (HCRYPTKEY a, HCRYPTHASH b, BOOL c, DWORD d, BYTE *e, DWORD *f),
     (a, b, c, d, e, f))
static BOOL WINAPI CryptDecrypt_9x(HCRYPTKEY a, HCRYPTHASH b, BOOL c, DWORD d, BYTE *e, DWORD *f)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; CRYPT_FAIL }

/* RtlGenRandom (XP and later): CryptoAPI where there is one, else the
 * clocks and counters mixed (9x without Internet Explorer 4: no
 * encryption is offered there, only volume serials and the like) */
static BOOLEAN WINAPI SystemFunction036_9x(PVOID b, ULONG n);
/* (called directly, not through an import pointer: <ntsecapi.h> declares it without dllimport) */
BOOLEAN WINAPI SystemFunction036_entry(PVOID b, ULONG n) __asm__("_SystemFunction036@8");
BOOLEAN WINAPI SystemFunction036_entry(PVOID b, ULONG n)
{
    static BOOLEAN (WINAPI *real_)(PVOID, ULONG);
    static int looked_;
    if (!looked_) {
        real_ = (BOOLEAN (WINAPI *)(PVOID, ULONG))(void (*)(void))find("advapi32.dll", "SystemFunction036");
        looked_ = 1;
    }
    return real_ ? real_(b, n) : SystemFunction036_9x(b, n);
}
void *SystemFunction036_imp __asm__("__imp__SystemFunction036@8") = (void *)SystemFunction036_entry;

/* Windows 9x refuses a thread whose id has nowhere to go (CreateThread:
 * ERROR_INVALID_PARAMETER), and winpthreads passes no place for it: the
 * write cache's thread never started and every mount said "no memory". */
typedef uintptr_t (__cdecl *beginthreadex_fn)(void *, unsigned, unsigned (__stdcall *)(void *), void *, unsigned,
                                              unsigned *);
static uintptr_t __cdecl beginthreadex_shim(void *sec, unsigned stack, unsigned (__stdcall *start)(void *), void *arg,
                                            unsigned flags, unsigned *id)
{
    static beginthreadex_fn real_;
    unsigned spare;
    if (!real_)
        real_ = (beginthreadex_fn)(void (*)(void))find("msvcrt.dll", "_beginthreadex");
    if (!real_) {
        errno = ENOSYS;
        return 0;
    }
    return real_(sec, stack, start, arg, flags, id ? id : &spare);
}
void *beginthreadex_imp __asm__("__imp___beginthreadex") = (void *)beginthreadex_shim;

static BOOLEAN WINAPI SystemFunction036_9x(PVOID b, ULONG n)
{
    typedef BOOL (WINAPI *acq_t)(HCRYPTPROV *, LPCSTR, LPCSTR, DWORD, DWORD);
    typedef BOOL (WINAPI *gen_t)(HCRYPTPROV, DWORD, BYTE *);
    typedef BOOL (WINAPI *rel_t)(HCRYPTPROV, DWORD);
    acq_t acq = (acq_t)(void (*)(void))find("advapi32.dll", "CryptAcquireContextA");
    gen_t gen = (gen_t)(void (*)(void))find("advapi32.dll", "CryptGenRandom");
    rel_t rel = (rel_t)(void (*)(void))find("advapi32.dll", "CryptReleaseContext");
    HCRYPTPROV p;
    if (acq && gen && rel && acq(&p, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        BOOL ok = gen(p, n, b);
        rel(p, 0);
        if (ok)
            return TRUE;
    }
    static uint64_t x;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    x ^= (uint64_t)q.QuadPart ^ (uint64_t)GetTickCount() << 32 ^ GetCurrentProcessId() ^ (uintptr_t)&q;
    for (ULONG i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;    /* xorshift64 */
        ((BYTE *)b)[i] = (BYTE)(x >> 24);
    }
    return TRUE;
}
#endif
