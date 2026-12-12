/*
 * crypt_win.c - AES-XTS, random bytes and passphrases on Windows (the
 * counterpart of src/crypt/xts_linux.c). AES in ECB mode from Windows' own
 * CNG (bcrypt.dll, Windows Vista and later, looked for at run time) or, in
 * Windows XP, from the CryptoAPI (advapi32.dll); XTS around it here, the same
 * as the Linux kernel's xts(aes) with plain64 tweaks (IEEE 1619).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <bcrypt.h>
#include <wincrypt.h>
#include <ntsecapi.h>
#include <string.h>
#include <pthread.h>

#include "udf_crypt.h"

/* ---- AES in ECB mode ---- */

static struct {
    NTSTATUS (WINAPI *p_open)(BCRYPT_ALG_HANDLE *, LPCWSTR, LPCWSTR, ULONG);
    NTSTATUS (WINAPI *p_close)(BCRYPT_ALG_HANDLE, ULONG);
    NTSTATUS (WINAPI *p_set)(BCRYPT_HANDLE, LPCWSTR, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *p_key)(BCRYPT_ALG_HANDLE, BCRYPT_KEY_HANDLE *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *p_destroy)(BCRYPT_KEY_HANDLE);
    NTSTATUS (WINAPI *p_encrypt)(BCRYPT_KEY_HANDLE, PUCHAR, ULONG, VOID *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG *, ULONG);
    NTSTATUS (WINAPI *p_decrypt)(BCRYPT_KEY_HANDLE, PUCHAR, ULONG, VOID *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG *, ULONG);
    int have;
} cng;
static pthread_once_t cng_once = PTHREAD_ONCE_INIT;

static void cng_load(void)
{
    /* UDF_NO_CNG: the CryptoAPI also where CNG is (tests) */
    HMODULE m = getenv("UDF_NO_CNG") ? NULL : LoadLibraryA("bcrypt.dll");
    if (!m)
        return;
    cng.p_open = (void *)GetProcAddress(m, "BCryptOpenAlgorithmProvider");
    cng.p_close = (void *)GetProcAddress(m, "BCryptCloseAlgorithmProvider");
    cng.p_set = (void *)GetProcAddress(m, "BCryptSetProperty");
    cng.p_key = (void *)GetProcAddress(m, "BCryptGenerateSymmetricKey");
    cng.p_destroy = (void *)GetProcAddress(m, "BCryptDestroyKey");
    cng.p_encrypt = (void *)GetProcAddress(m, "BCryptEncrypt");
    cng.p_decrypt = (void *)GetProcAddress(m, "BCryptDecrypt");
    cng.have = cng.p_open && cng.p_close && cng.p_set && cng.p_key && cng.p_destroy && cng.p_encrypt && cng.p_decrypt;
}

struct aes {
    BCRYPT_ALG_HANDLE alg;          /* CNG */
    BCRYPT_KEY_HANDLE key;
    HCRYPTPROV prov;                /* CryptoAPI */
    HCRYPTKEY ckey;
};

static int aes_open(struct aes *a, const uint8_t *key, ULONG len)
{
    pthread_once(&cng_once, cng_load);
    if (cng.have)
        return cng.p_open(&a->alg, BCRYPT_AES_ALGORITHM, NULL, 0) ||
               cng.p_set(a->alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) ||
               cng.p_key(a->alg, &a->key, NULL, 0, (PUCHAR)key, len, 0) ? -ENOTSUP : 0;
    struct {
        BLOBHEADER h;
        DWORD len;
        BYTE key[32];
    } blob = { { PLAINTEXTKEYBLOB, CUR_BLOB_VERSION, 0, len == 16 ? CALG_AES_128 : CALG_AES_256 }, len, { 0 } };
    DWORD mode = CRYPT_MODE_ECB;
    memcpy(blob.key, key, len);
    BOOL ok = CryptAcquireContextA(&a->prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
              CryptImportKey(a->prov, (BYTE *)&blob, (DWORD)(offsetof(typeof(blob), key) + len), 0, 0, &a->ckey) &&
              CryptSetKeyParam(a->ckey, KP_MODE, (BYTE *)&mode, 0);
    SecureZeroMemory(&blob, sizeof(blob));
    return ok ? 0 : -ENOTSUP;
}

static void aes_close(struct aes *a)
{
    if (a->key)
        cng.p_destroy(a->key);
    if (a->alg)
        cng.p_close(a->alg, 0);
    if (a->ckey)
        CryptDestroyKey(a->ckey);
    if (a->prov)
        CryptReleaseContext(a->prov, 0);
}

static int aes_ecb(struct aes *a, int encrypt, uint8_t *p, ULONG n)
{
    ULONG got = n;
    if (a->key)
        return (encrypt ? cng.p_encrypt : cng.p_decrypt)(a->key, p, n, NULL, NULL, 0, p, n, &got, 0) || got != n ? -EIO : 0;
    return (encrypt ? CryptEncrypt(a->ckey, 0, FALSE, 0, p, &got, n) : CryptDecrypt(a->ckey, 0, FALSE, 0, p, &got)) &&
           got == n ? 0 : -EIO;
}

/* ---- XTS ---- */

struct udf_xts {
    struct aes k1, k2;              /* data key, tweak key */
    pthread_mutex_t lock;
    uint8_t *tw;                    /* tweaks of one unit */
    size_t tw_len;
};

void udf_crypt_wipe(void *p, size_t n)
{
    SecureZeroMemory(p, n);
}

udf_xts_t *udf_xts_new(const uint8_t *key, size_t keylen, int *err)
{
    *err = 0;
    if (keylen != 32 && keylen != 64) {
        *err = -EINVAL;
        return NULL;
    }
    udf_xts_t *x = calloc(1, sizeof(*x));
    if (!x) {
        *err = -ENOMEM;
        return NULL;
    }
    ULONG half = (ULONG)(keylen / 2);
    if (aes_open(&x->k1, key, half) || aes_open(&x->k2, key + half, half)) {
        *err = -ENOTSUP;
        udf_xts_free(x);
        return NULL;
    }
    pthread_mutex_init(&x->lock, NULL);
    return x;
}

void udf_xts_free(udf_xts_t *x)
{
    if (!x)
        return;
    aes_close(&x->k1);
    aes_close(&x->k2);
    if (x->tw) {
        udf_crypt_wipe(x->tw, x->tw_len);
        free(x->tw);
    }
    pthread_mutex_destroy(&x->lock);
    free(x);
}

/* T * alpha in GF(2^128), little endian (IEEE 1619) */
static void mul_alpha(uint8_t t[16])
{
    uint8_t carry = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t c = t[i] >> 7;
        t[i] = (uint8_t)(t[i] << 1 | carry);
        carry = c;
    }
    if (carry)
        t[0] ^= 0x87;
}

static int one_unit(udf_xts_t *x, int encrypt, uint64_t sector, uint8_t *p, unsigned n)
{
    uint8_t t[16];
    for (int i = 0; i < 16; i++)                /* plain64: the sector number, little endian */
        t[i] = i < 8 ? (uint8_t)(sector >> (8 * i)) : 0;
    if (aes_ecb(&x->k2, 1, t, 16))
        return -EIO;
    for (unsigned j = 0; j < n; j += 16) {
        memcpy(x->tw + j, t, 16);
        mul_alpha(t);
    }
    for (unsigned j = 0; j < n; j++)
        p[j] ^= x->tw[j];
    if (aes_ecb(&x->k1, encrypt, p, n))
        return -EIO;
    for (unsigned j = 0; j < n; j++)
        p[j] ^= x->tw[j];
    udf_crypt_wipe(t, sizeof(t));
    return 0;
}

int udf_xts_crypt(udf_xts_t *x, int encrypt, uint64_t sector, unsigned unit, uint8_t *buf, size_t len)
{
    int err = 0;
    if (unit < 512 || unit % 512 || len % unit)
        return -EINVAL;
    pthread_mutex_lock(&x->lock);
    if (x->tw_len < unit) {
        free(x->tw);
        x->tw = malloc(unit);
        x->tw_len = x->tw ? unit : 0;
    }
    if (!x->tw)
        err = -ENOMEM;
    for (size_t off = 0; off < len && !err; off += unit)
        err = one_unit(x, encrypt, sector + off / 512, buf + off, unit);
    pthread_mutex_unlock(&x->lock);
    return err;
}

int udf_crypt_random(void *buf, size_t n)
{
    return RtlGenRandom(buf, (ULONG)n) ? 0 : -EIO;
}

/* a line from the console, not echoed */
static int console_line(const char *prompt, char *buf, size_t size)
{
    HANDLE in = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE out = CreateFileA("CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (in == INVALID_HANDLE_VALUE) {
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        return -ENOTTY;
    }
    DWORD w, mode = 0, r;
    if (out != INVALID_HANDLE_VALUE)
        WriteFile(out, prompt, (DWORD)strlen(prompt), &w, NULL);
    BOOL quiet = GetConsoleMode(in, &mode) && SetConsoleMode(in, mode & ~(DWORD)ENABLE_ECHO_INPUT);
    int n = 0;
    char ch;
    while (ReadFile(in, &ch, 1, &r, NULL) && r == 1 && ch != '\n' && ch != '\r')
        if ((size_t)n < size - 1)
            buf[n++] = ch;
    buf[n] = 0;
    if (ch == '\r')                             /* the '\n' after it */
        ReadFile(in, &ch, 1, &r, NULL);
    if (quiet)
        SetConsoleMode(in, mode);
    if (out != INVALID_HANDLE_VALUE) {
        WriteFile(out, "\r\n", 2, &w, NULL);
        CloseHandle(out);
    }
    CloseHandle(in);
    return n;
}

int udf_crypt_read_pass(const char *keyfile, const char *prompt, int confirm, char *buf, size_t size)
{
    int n;
    if (keyfile) {
        int fd = strcmp(keyfile, "-") ? open(keyfile, O_RDONLY) : 0;
        ssize_t r;
        size_t got = 0;
        if (fd < 0)
            return -errno;
        if (!fd)
            _setmode(0, O_BINARY);
        while (got < size && (r = read(fd, buf + got, (unsigned)(size - got))) > 0)
            got += (size_t)r;
        if (fd)
            close(fd);
        if (got == size)
            return -E2BIG;
        return (int)got;
    }
    n = console_line(prompt, buf, size);
    if (n >= 0 && confirm) {
        char *again = malloc(size);
        if (!again)
            return -ENOMEM;
        int m = console_line("Same passphrase again: ", again, size);
        if (m != n || memcmp(again, buf, (size_t)n))
            n = -EAGAIN;
        udf_crypt_wipe(again, size);
        free(again);
    }
    return n;
}
