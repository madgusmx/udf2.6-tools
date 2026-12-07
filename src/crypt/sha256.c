/*
 * sha256.c - SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 2104), PBKDF2 (RFC 8018)
 *
 * Portable C, no library: the LUKS2 header checksum, the anti-forensic
 * splitter and the volume key digest use them.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <string.h>

#include "udf_crypt.h"

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void block(udf_sha256_t *c, const uint8_t *p)
{
    uint32_t w[64], a, b, d, e, f, g, h, cc, t1, t2;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (i = 0; i < 64; i++) {
        t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void udf_sha256_init(udf_sha256_t *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, iv, sizeof(iv));
    c->len = 0;
    c->nbuf = 0;
}

void udf_sha256_update(udf_sha256_t *c, const void *data, size_t n)
{
    const uint8_t *p = data;

    c->len += n;
    while (n) {
        size_t k = 64 - c->nbuf;
        if (k > n)
            k = n;
        memcpy(c->buf + c->nbuf, p, k);
        c->nbuf += (unsigned)k;
        p += k;
        n -= k;
        if (c->nbuf == 64) {
            block(c, c->buf);
            c->nbuf = 0;
        }
    }
}

void udf_sha256_final(udf_sha256_t *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, z = 0, l[8];
    int i;

    udf_sha256_update(c, &pad, 1);
    while (c->nbuf != 56)
        udf_sha256_update(c, &z, 1);
    for (i = 0; i < 8; i++)
        l[i] = (uint8_t)(bits >> (56 - 8 * i));
    udf_sha256_update(c, l, 8);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
    udf_crypt_wipe(c, sizeof(*c));
}

void udf_sha256(const void *p, size_t n, uint8_t out[32])
{
    udf_sha256_t c;
    udf_sha256_init(&c);
    udf_sha256_update(&c, p, n);
    udf_sha256_final(&c, out);
}

/* HMAC with the key's inner and outer states prepared once (PBKDF2 calls it many times) */
typedef struct hmac_key {
    udf_sha256_t in, out;
} hmac_key_t;

static void hmac_prepare(hmac_key_t *hk, const void *key, size_t klen)
{
    uint8_t k[64], pad[64];
    int i;

    memset(k, 0, sizeof(k));
    if (klen > 64)
        udf_sha256(key, klen, k);
    else
        memcpy(k, key, klen);
    for (i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x36;
    udf_sha256_init(&hk->in);
    udf_sha256_update(&hk->in, pad, 64);
    for (i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x5c;
    udf_sha256_init(&hk->out);
    udf_sha256_update(&hk->out, pad, 64);
    udf_crypt_wipe(k, sizeof(k));
    udf_crypt_wipe(pad, sizeof(pad));
}

static void hmac_run(const hmac_key_t *hk, const void *m1, size_t n1, const void *m2, size_t n2, uint8_t out[32])
{
    udf_sha256_t c = hk->in;
    uint8_t ih[32];

    udf_sha256_update(&c, m1, n1);
    if (n2)
        udf_sha256_update(&c, m2, n2);
    udf_sha256_final(&c, ih);
    c = hk->out;
    udf_sha256_update(&c, ih, 32);
    udf_sha256_final(&c, out);
}

void udf_hmac_sha256(const void *key, size_t klen, const void *msg, size_t mlen, uint8_t out[32])
{
    hmac_key_t hk;
    hmac_prepare(&hk, key, klen);
    hmac_run(&hk, msg, mlen, NULL, 0, out);
    udf_crypt_wipe(&hk, sizeof(hk));
}

void udf_pbkdf2_sha256(const void *pass, size_t plen, const void *salt, size_t slen, uint32_t iterations,
                       uint8_t *out, size_t outlen)
{
    hmac_key_t hk;
    uint32_t blk = 1, it;
    uint8_t u[32], t[32], be[4];
    int i;

    hmac_prepare(&hk, pass, plen);
    while (outlen) {
        size_t n = outlen < 32 ? outlen : 32;
        be[0] = (uint8_t)(blk >> 24); be[1] = (uint8_t)(blk >> 16); be[2] = (uint8_t)(blk >> 8); be[3] = (uint8_t)blk;
        hmac_run(&hk, salt, slen, be, 4, u);
        memcpy(t, u, 32);
        for (it = 1; it < iterations; it++) {
            hmac_run(&hk, u, 32, NULL, 0, u);
            for (i = 0; i < 32; i++)
                t[i] ^= u[i];
        }
        memcpy(out, t, n);
        out += n;
        outlen -= n;
        blk++;
    }
    udf_crypt_wipe(&hk, sizeof(hk));
    udf_crypt_wipe(u, sizeof(u));
    udf_crypt_wipe(t, sizeof(t));
}
