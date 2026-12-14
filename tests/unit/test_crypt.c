/*
 * test_crypt.c - hashes, key derivation, AES-XTS and the LUKS2 header
 *
 * Known answers (SHA-256, HMAC, PBKDF2 and BLAKE2b from Python's hashlib,
 * Argon2id from OpenSSL 3.5, AES-XTS from python-cryptography), then a
 * LUKS2 header written and opened in memory: right and wrong passphrase,
 * a damaged primary header (the secondary copy opens), a key slot that
 * cryptsetup would accept is checked in the VM test (t10).
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "udf_crypt.h"

static int fails;

static void hex(const uint8_t *p, size_t n, char *out)
{
    size_t i;
    for (i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", p[i]);
}

static void check_hex(const char *what, const uint8_t *p, size_t n, const char *want)
{
    char got[512];
    hex(p, n, got);
    if (strcmp(got, want)) {
        printf("  FAIL  %s\n        got  %s\n        want %s\n", what, got, want);
        fails++;
    } else {
        printf("  PASS  %s\n", what);
    }
}

static void check(const char *what, int ok)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        fails++;
}

/* an in-memory medium */
static uint8_t *disk;
static size_t disk_size;

static int mem_read(void *arg, uint64_t off, void *buf, size_t len)
{
    (void)arg;
    if (off + len > disk_size)
        return -EIO;
    memcpy(buf, disk + off, len);
    return 0;
}

static int mem_write(void *arg, uint64_t off, const void *buf, size_t len)
{
    (void)arg;
    if (off + len > disk_size)
        return -EIO;
    memcpy(disk + off, buf, len);
    return 0;
}

int main(void)
{
    uint8_t out[128], data[2048], *big;
    udf_blake2b_t b;
    udf_xts_t *x;
    int i, err;

    printf("== hashes\n");
    udf_sha256("abc", 3, out);
    check_hex("sha256(abc)", out, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    big = malloc(1280);
    for (i = 0; i < 1280; i++)
        big[i] = (uint8_t)i;
    udf_sha256(big, 1280, out);
    check_hex("sha256(1280 bytes)", out, 32, "d414b085826eb06778483ba35564dc849e643359f69ed9747878ba6e54985bed");
    udf_hmac_sha256("key", 3, "The quick brown fox jumps over the lazy dog", 43, out);
    check_hex("hmac-sha256", out, 32, "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8");
    udf_pbkdf2_sha256("password", 8, "salt", 4, 4096, out, 40);
    check_hex("pbkdf2-sha256 4096 iterations, 40 bytes", out, 40,
              "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134af7ad98c1b458ce3f");
    memset(data, 'k', 100);
    udf_pbkdf2_sha256(data, 100, "NaCl", 4, 3, out, 64);
    check_hex("pbkdf2-sha256 with a 100-byte key", out, 64,
              "c59d6ebf62a532411bd5d636667cdf91ccdf6ccb1049fc1e6df8601b0c8c8595"
              "e1e213e2eeabb4c31bd657ed1cab2ed9e22ce3cc2a7e2eee12c78db3a4bc67a2");
    udf_blake2b_init(&b, 64);
    udf_blake2b_update(&b, "abc", 3);
    udf_blake2b_final(&b, out);
    check_hex("blake2b-512(abc)", out, 64,
              "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
              "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923");
    udf_blake2b_init(&b, 33);
    udf_blake2b_update(&b, big, 1000);
    udf_blake2b_update(&b, big + 1000, 280);
    udf_blake2b_final(&b, out);
    check_hex("blake2b-264(1280 bytes, two pieces)", out, 33,
              "6c3b77bcd3c5f9ef4f340c33b8852f3bae5350a7c97d8c315782a13f66753552b0");

    printf("== argon2id (OpenSSL's answers)\n");
    udf_argon2id("password", 8, "somesalt0123", 12, 2, 65536, 4, out, 32);
    check_hex("argon2id t=2 m=64 MiB p=4", out, 32, "512a40d8541ca7f1c4fbbc0a8776fa563f4e3a0444d945c195e551a8a270c6de");
    udf_argon2id("pw", 2, "saltsaltsalt", 12, 3, 32, 4, out, 64);
    check_hex("argon2id t=3 m=32 KiB p=4, 64 bytes", out, 64,
              "bb25004406a6793e98922da57dbe67681de33a83e48299e764195ae3462201ff"
              "41a1caca89104ee36706509f1ba0bddf21d3251261c96011b6b959225b267123");
    udf_argon2id("hello", 5, "0123456789abcdef", 16, 1, 4096, 1, out, 100);
    check_hex("argon2id t=1 m=4 MiB p=1, 100 bytes", out, 100,
              "3261c3213684c776f6a6adf10a976a8be21e2027085277642a96c3ea1f36e3d42fe3663dfd900df36de0cbde7527a14bf"
              "7e72931f5749d8fccfdcd7be1a62717149716baf02e4e9764829ba8be187354d686dcb6caea2297ade02fe993d127ff1d41f32f");

    printf("== aes-xts (python-cryptography's answers)\n");
    for (i = 0; i < 64; i++)
        out[i] = (uint8_t)i;
    x = udf_xts_new(out, 64, &err);
    check("xts(aes) from AF_ALG", x != NULL);
    if (x) {
        for (i = 0; i < 2048; i++)
            data[i] = (uint8_t)(i * 7);
        udf_xts_crypt(x, 1, 0x123456789ULL, 2048, data, 2048);
        udf_sha256(data, 2048, out);
        check_hex("aes-256-xts, one 2048-byte unit", out, 32,
                  "89900bd963720e1cd0dc501a3e8e803024b96d242861ad5a911bbf24841e5e9b");
        udf_xts_crypt(x, 0, 0x123456789ULL, 2048, data, 2048);
        for (i = 0; i < 2048 && data[i] == (uint8_t)(i * 7); i++)
            ;
        check("decrypts back", i == 2048);
        udf_xts_free(x);
    }
    for (i = 0; i < 32; i++)
        out[i] = (uint8_t)(100 + i);
    x = udf_xts_new(out, 32, &err);
    if (x) {
        for (i = 0; i < 2048; i++)
            data[i] = (uint8_t)(i * 7);
        udf_xts_crypt(x, 1, 7, 512, data, 2048);    /* four units, tweaks 7, 8, 9, 10 */
        udf_sha256(data, 2048, out);
        check_hex("aes-128-xts, four 512-byte units", out, 32,
                  "0f7ae8cd9cd3f0025b237de1da43de6034e8246c18b67f061d60b0467d2a4983");
        udf_xts_free(x);
    }

    printf("== aes-xts in plain C\n");
    {
        static uint8_t a[4096], c[4096];
        udf_xts_soft_t soft;
        unsigned seed = 1, unit, round, differ = 0, back = 0;

        for (i = 0; i < 64; i++)
            out[i] = (uint8_t)i;
        for (i = 0; i < 2048; i++)
            data[i] = (uint8_t)(i * 7);
        udf_xts_soft_key(&soft, out, 64);
        udf_xts_soft_unit(&soft, 1, 0x123456789ULL, data, 2048);
        udf_sha256(data, 2048, out);
        check_hex("aes-256-xts, one 2048-byte unit", out, 32,
                  "89900bd963720e1cd0dc501a3e8e803024b96d242861ad5a911bbf24841e5e9b");
        /* against the other one (the kernel's, where it has AF_ALG) */
        for (round = 0; round < 2000; round++) {
            size_t keylen = round & 1 ? 64 : 32;
            uint64_t sector = 0;
            for (i = 0; i < 64; i++)
                out[i] = (uint8_t)(rand_r(&seed) >> 7);
            for (i = 0; i < 4096; i++)
                a[i] = c[i] = (uint8_t)(rand_r(&seed) >> 7);
            for (i = 0; i < 4; i++)
                sector = sector << 16 ^ (uint64_t)rand_r(&seed);
            unit = 512u << round % 4;
            x = udf_xts_new(out, keylen, &err);
            udf_xts_soft_key(&soft, out, keylen);
            if (!x || udf_xts_crypt(x, 1, sector, unit, a, unit) != 0)
                differ++;
            udf_xts_soft_unit(&soft, 1, sector, c, unit);
            differ += memcmp(a, c, 4096) != 0;
            udf_xts_soft_unit(&soft, 0, sector, c, unit);
            if (udf_xts_crypt(x, 0, sector, unit, a, unit) != 0)
                back++;
            back += memcmp(a, c, 4096) != 0;
            udf_xts_free(x);
        }
        check("2000 random keys, sectors and units: encrypts the same", differ == 0);
        check("and decrypts the same", back == 0);
    }

    printf("== luks2 header\n");
    {
        udf_luks2_params_t prm;
        udf_luks2_t made, opened;
        char why[200];

        disk_size = (17u << 20);
        disk = calloc(1, disk_size);
        memset(&prm, 0, sizeof(prm));
        prm.sector_size = 2048;
        prm.argon_memory_kib = 8192;
        prm.argon_time = 2;
        prm.label = "test";
        err = udf_luks2_format(mem_write, NULL, disk_size, &prm, "secret", 6, &made, why, sizeof(why));
        check("format", err == 0);
        if (err)
            printf("        %s\n", why);
        check("probe", udf_luks2_probe(mem_read, NULL) == 1);
        err = udf_luks2_open(mem_read, NULL, "secret", 6, &opened, why, sizeof(why));
        check("open with the passphrase", err == 0);
        if (err)
            printf("        %d %s\n", err, why);
        check("same volume key, offset, sector size",
              !err && opened.key_size == 64 && !memcmp(opened.key, made.key, 64) &&
              opened.data_offset == UDF_LUKS2_DATA_OFF && opened.sector_size == 2048 && !opened.data_size);
        err = udf_luks2_open(mem_read, NULL, "secreT", 6, &opened, why, sizeof(why));
        check("a wrong passphrase: -EACCES", err == -EACCES);
        disk[5000] ^= 1;                                  /* primary JSON damaged */
        err = udf_luks2_open(mem_read, NULL, "secret", 6, &opened, why, sizeof(why));
        check("a damaged primary header: the secondary opens", err == 0 && !memcmp(opened.key, made.key, 64));
        disk[16384 + 5000] ^= 1;
        err = udf_luks2_open(mem_read, NULL, "secret", 6, &opened, why, sizeof(why));
        check("both damaged: refused", err == -EINVAL);
        free(disk);
    }
    free(big);
    printf("== test_crypt: %s ==\n", fails ? "FAILED" : "passed");
    return fails ? 1 : 0;
}
