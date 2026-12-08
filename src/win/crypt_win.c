/*
 * crypt_win.c - AES-XTS, random bytes and passphrases on Windows (the
 * counterpart of src/crypt/xts_linux.c). AES from Windows' own CNG
 * (bcrypt.dll, Windows Vista and later) in ECB mode; XTS around it here, the
 * same as the Linux kernel's xts(aes) with plain64 tweaks (IEEE 1619).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <bcrypt.h>
#include <string.h>
#include <pthread.h>

#include "udf_crypt.h"

struct udf_xts {
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_KEY_HANDLE k1, k2;       /* data key, tweak key */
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
    if (BCryptOpenAlgorithmProvider(&x->alg, BCRYPT_AES_ALGORITHM, NULL, 0) ||
        BCryptSetProperty(x->alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                          sizeof(BCRYPT_CHAIN_MODE_ECB), 0) ||
        BCryptGenerateSymmetricKey(x->alg, &x->k1, NULL, 0, (PUCHAR)key, half, 0) ||
        BCryptGenerateSymmetricKey(x->alg, &x->k2, NULL, 0, (PUCHAR)key + half, half, 0)) {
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
    if (x->k1)
        BCryptDestroyKey(x->k1);
    if (x->k2)
        BCryptDestroyKey(x->k2);
    if (x->alg)
        BCryptCloseAlgorithmProvider(x->alg, 0);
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
    ULONG got;
    for (int i = 0; i < 16; i++)                /* plain64: the sector number, little endian */
        t[i] = i < 8 ? (uint8_t)(sector >> (8 * i)) : 0;
    if (BCryptEncrypt(x->k2, t, 16, NULL, NULL, 0, t, 16, &got, 0))
        return -EIO;
    for (unsigned j = 0; j < n; j += 16) {
        memcpy(x->tw + j, t, 16);
        mul_alpha(t);
    }
    for (unsigned j = 0; j < n; j++)
        p[j] ^= x->tw[j];
    NTSTATUS st = encrypt ? BCryptEncrypt(x->k1, p, n, NULL, NULL, 0, p, n, &got, 0)
                          : BCryptDecrypt(x->k1, p, n, NULL, NULL, 0, p, n, &got, 0);
    if (st || got != n)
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
    return BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) ? -EIO : 0;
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
