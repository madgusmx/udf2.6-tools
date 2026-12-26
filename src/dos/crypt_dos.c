/*
 * crypt_dos.c - MS-DOS (DJGPP): the system half of udf_crypt.h: AES-XTS in
 * plain C (src/crypt/xts_soft.c), randomness gathered here, the passphrase
 * from the keyboard.
 *
 * DOS has no source of randomness. What it has: the timer chip (8254,
 * 1.19 MHz) read at moments the program does not choose, the moments keys
 * are pressed above all. A new key is made only after enough of that has
 * been gathered from the person at the keyboard (as PGP did on DOS); the
 * pool is SHA-256, and what comes out is SHA-256 of the pool and a counter.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifdef __DJGPP__

#include <conio.h>
#include <errno.h>
#include <fcntl.h>
#include <pc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "udf_crypt.h"

struct udf_xts { udf_xts_soft_t soft; };

void udf_crypt_wipe(void *p, size_t n)
{
    volatile uint8_t *q = p;
    while (n--)
        *q++ = 0;
}

udf_xts_t *udf_xts_new(const uint8_t *key, size_t keylen, int *err)
{
    *err = 0;
    if (keylen != 32 && keylen != 64) {
        *err = -EINVAL;
        return NULL;
    }
    udf_xts_t *x = malloc(sizeof(*x));
    if (!x) {
        *err = -ENOMEM;
        return NULL;
    }
    udf_xts_soft_key(&x->soft, key, keylen);
    return x;
}

void udf_xts_free(udf_xts_t *x)
{
    if (!x)
        return;
    udf_crypt_wipe(x, sizeof(*x));
    free(x);
}

int udf_xts_crypt(udf_xts_t *x, int encrypt, uint64_t sector, unsigned unit, uint8_t *buf, size_t len)
{
    if (unit < 512 || unit % 512 || len % unit)
        return -EINVAL;
    for (size_t off = 0; off < len; off += unit)
        udf_xts_soft_unit(&x->soft, encrypt, sector + off / 512, buf + off, unit);
    return 0;
}

/* ---- randomness ---- */

static udf_sha256_t pool;
static int pool_bits;                   /* (counted low: a few bits a key) */
static uint32_t drawn;

/* the timer chip's counter 0, as it counts down now */
static unsigned pit(void)
{
    outportb(0x43, 0x00);               /* latch counter 0 */
    unsigned lo = inportb(0x40);
    return lo | inportb(0x40) << 8;
}

static void stir(void)
{
    struct { unsigned pit; uclock_t u; time_t t; } s = { pit(), uclock(), time(NULL) };
    udf_sha256_update(&pool, &s, sizeof(s));
}

/* What the person types, and when: until enough is gathered. */
static int gather(void)
{
    const int want = 256;
    if (!isatty(0) || !isatty(2)) {
        fprintf(stderr, "udf: a new key needs randomness from the keyboard (MS-DOS has no other source):\n"
                        "  run this at the console, not with its input or messages redirected\n");
        return -ENOSYS;
    }
    fprintf(stderr, "MS-DOS has no source of randomness: type at random, any keys, until the bar is full.\n[");
    for (int i = 0; i < 50; i++)
        fputc('.', stderr);
    fprintf(stderr, "]\r[");
    int shown = 0;
    while (pool_bits < want) {
        unsigned spin = 0;
        while (!kbhit())
            spin++;                     /* how long the wait was: the low bits are not anyone's choice */
        int k = getch();
        struct { unsigned pit, spin; int key; uclock_t u; } e = { pit(), spin, k, uclock() };
        udf_sha256_update(&pool, &e, sizeof(e));
        pool_bits += 2;                 /* (two bits a key: the timer's lowest, counted low) */
        for (; shown < pool_bits * 50 / want; shown++)
            fputc('#', stderr);
    }
    while (kbhit())
        (void)getch();
    fprintf(stderr, "]\nenough: thank you\n");
    return 0;
}

int udf_crypt_random(void *buf, size_t n)
{
    static int started;
    if (!started) {
        udf_sha256_init(&pool);
        started = 1;
    }
    stir();
    int err = gather();
    if (err)
        return err;
    uint8_t *p = buf;
    while (n) {
        udf_sha256_t c = pool;
        uint8_t out[32];
        drawn++;
        stir();
        udf_sha256_update(&c, &drawn, sizeof(drawn));
        udf_sha256_final(&c, out);
        size_t k = n < sizeof(out) ? n : sizeof(out);
        memcpy(p, out, k);
        udf_crypt_wipe(out, sizeof(out));
        udf_crypt_wipe(&c, sizeof(c));
        p += k;
        n -= k;
    }
    return 0;
}

/* ---- the passphrase ---- */

static int key_line(const char *prompt, char *buf, size_t size)
{
    size_t n = 0;
    fputs(prompt, stderr);
    for (;;) {
        int c = getch();
        if (c == '\r' || c == '\n')
            break;
        if (c == 0 || c == 0xE0) {      /* a function or arrow key: its second byte */
            (void)getch();
            continue;
        }
        if (c == '\b') {
            if (n)
                n--;
            continue;
        }
        if (c == 27) {                  /* Esc: start again */
            n = 0;
            continue;
        }
        stir();
        if (n < size - 1)
            buf[n++] = (char)c;
    }
    buf[n] = 0;
    fputc('\n', stderr);
    return (int)n;
}

int udf_crypt_read_pass(const char *keyfile, const char *prompt, int confirm, char *buf, size_t size)
{
    if (keyfile) {
        int fd = strcmp(keyfile, "-") ? open(keyfile, O_RDONLY | O_BINARY) : 0;
        size_t got = 0;
        ssize_t r;
        if (fd < 0)
            return -errno;
        while (got < size && (r = read(fd, buf + got, size - got)) > 0)
            got += (size_t)r;
        if (fd)
            close(fd);
        return got == size ? -E2BIG : (int)got;
    }
    int n = key_line(prompt, buf, size);
    if (n >= 0 && confirm) {
        char *again = malloc(size);
        if (!again)
            return -ENOMEM;
        int m = key_line("Same passphrase again: ", again, size);
        if (m != n || memcmp(again, buf, (size_t)n))
            n = -EAGAIN;
        udf_crypt_wipe(again, size);
        free(again);
    }
    return n;
}

#endif
