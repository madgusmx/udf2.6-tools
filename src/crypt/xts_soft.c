/*
 * xts_soft.c - AES-XTS in plain C, for kernels that do not lend theirs to
 * programs (AF_ALG came with Linux 2.6.38, and is an option of the kernel)
 *
 * Table driven: it is for old machines, where the tables are what is fast
 * enough. The time a block takes depends on what is in the cache, so another
 * program on the same machine could measure it; the kernel's own AES, which
 * is used whenever it is there, has no such trace where the CPU has AES
 * instructions.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <pthread.h>
#include <string.h>

#include "udf_crypt.h"

static uint8_t sbox[256], inv[256];
static uint32_t te[256], td[256];           /* the column of one byte; the other three are rotations */
static pthread_once_t once = PTHREAD_ONCE_INIT;

static inline uint32_t ror(uint32_t x, int n) { return x >> n | x << (32 - n); }
static inline uint8_t dbl(uint8_t x) { return (uint8_t)(x << 1 ^ (x & 0x80 ? 0x1b : 0)); }
static inline uint32_t get(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void put(uint8_t *p, uint32_t x)
{
    p[0] = (uint8_t)(x >> 24); p[1] = (uint8_t)(x >> 16); p[2] = (uint8_t)(x >> 8); p[3] = (uint8_t)x;
}

static void tables(void)
{
    uint8_t p = 1, q = 1;
    int i;

    do {                                    /* p runs through the field, q is its inverse */
        uint8_t s;
        p = (uint8_t)(p ^ dbl(p));
        q ^= (uint8_t)(q << 1); q ^= (uint8_t)(q << 2); q ^= (uint8_t)(q << 4);
        if (q & 0x80)
            q ^= 0x09;
        s = (uint8_t)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4) ^ 0x63);
        sbox[p] = s;
    } while (p != 1);
    sbox[0] = 0x63;
    for (i = 0; i < 256; i++)
        inv[sbox[i]] = (uint8_t)i;
    for (i = 0; i < 256; i++) {
        uint8_t s = sbox[i], s2 = dbl(s), v = inv[i], v2 = dbl(v), v4 = dbl(v2), v8 = dbl(v4);
        te[i] = (uint32_t)s2 << 24 | (uint32_t)s << 16 | (uint32_t)s << 8 | (uint32_t)(s2 ^ s);
        td[i] = (uint32_t)(v8 ^ v4 ^ v2) << 24 | (uint32_t)(v8 ^ v) << 16 |
                (uint32_t)(v8 ^ v4 ^ v) << 8 | (uint32_t)(v8 ^ v2 ^ v);
    }
}

static uint32_t sub(uint32_t x)
{
    return (uint32_t)sbox[x >> 24] << 24 | (uint32_t)sbox[x >> 16 & 255] << 16 |
           (uint32_t)sbox[x >> 8 & 255] << 8 | sbox[x & 255];
}

/* the round keys to encrypt, and those of the inverse cipher in its own order */
static void expand(const uint8_t *key, int words, uint32_t *ek, uint32_t *dk)
{
    int rounds = words + 6, n = 4 * (rounds + 1), i, j;
    uint8_t rcon = 1;

    for (i = 0; i < words; i++)
        ek[i] = get(key + 4 * i);
    for (; i < n; i++) {
        uint32_t t = ek[i - 1];
        if (i % words == 0) {
            t = sub(ror(t, 24)) ^ (uint32_t)rcon << 24;
            rcon = dbl(rcon);
        } else if (words > 6 && i % words == 4) {
            t = sub(t);
        }
        ek[i] = ek[i - words] ^ t;
    }
    if (!dk)
        return;
    for (i = 0; i <= rounds; i++)
        for (j = 0; j < 4; j++) {
            uint32_t x = ek[4 * (rounds - i) + j];
            if (i && i < rounds)            /* InvMixColumns: td of the sbox undoes td's own */
                x = td[sbox[x >> 24]] ^ ror(td[sbox[x >> 16 & 255]], 8) ^
                    ror(td[sbox[x >> 8 & 255]], 16) ^ ror(td[sbox[x & 255]], 24);
            dk[4 * i + j] = x;
        }
}

/* one block; b is which column the second byte comes from: 1 to encrypt, 3 to decrypt */
static inline void block(const uint32_t *k, int rounds, const uint32_t *t, const uint8_t *last, int b, uint32_t s[4])
{
    uint32_t n[4];
    int r, i;

    for (i = 0; i < 4; i++)
        s[i] ^= k[i];
    for (r = 1; r < rounds; r++) {
        k += 4;
        for (i = 0; i < 4; i++)
            n[i] = t[s[i] >> 24] ^ ror(t[s[(i + b) & 3] >> 16 & 255], 8) ^
                   ror(t[s[(i + 2) & 3] >> 8 & 255], 16) ^ ror(t[s[(i + 4 - b) & 3] & 255], 24) ^ k[i];
        memcpy(s, n, sizeof(n));
    }
    k += 4;
    for (i = 0; i < 4; i++)
        n[i] = ((uint32_t)last[s[i] >> 24] << 24 | (uint32_t)last[s[(i + b) & 3] >> 16 & 255] << 16 |
                (uint32_t)last[s[(i + 2) & 3] >> 8 & 255] << 8 | last[s[(i + 4 - b) & 3] & 255]) ^ k[i];
    memcpy(s, n, sizeof(n));
}

void udf_xts_soft_key(udf_xts_soft_t *x, const uint8_t *key, size_t keylen)
{
    int words = (int)keylen / 8;            /* (two keys: data, tweak) */

    pthread_once(&once, tables);
    x->rounds = words + 6;
    expand(key, words, x->ek, x->dk);
    expand(key + keylen / 2, words, x->tk, NULL);
}

void udf_xts_soft_unit(const udf_xts_soft_t *x, int encrypt, uint64_t sector, uint8_t *p, unsigned n)
{
    uint8_t iv[16] = { 0 };
    uint32_t t[4], s[4];
    uint64_t lo, hi;
    unsigned i;

    for (i = 0; i < 8; i++)                 /* plain64: the sector number, little endian */
        iv[i] = (uint8_t)(sector >> (8 * i));
    for (i = 0; i < 4; i++)
        t[i] = get(iv + 4 * i);
    block(x->tk, x->rounds, te, sbox, 1, t);
    for (i = 0; i < 4; i++)
        put(iv + 4 * i, t[i]);
    for (lo = hi = 0, i = 8; i-- > 0; ) {
        lo = lo << 8 | iv[i];
        hi = hi << 8 | iv[8 + i];
    }
    for (; n >= 16; n -= 16, p += 16) {
        for (i = 0; i < 8; i++) {
            iv[i] = (uint8_t)(lo >> (8 * i));
            iv[8 + i] = (uint8_t)(hi >> (8 * i));
        }
        for (i = 0; i < 4; i++)
            s[i] = get(p + 4 * i) ^ get(iv + 4 * i);
        if (encrypt)
            block(x->ek, x->rounds, te, sbox, 1, s);
        else
            block(x->dk, x->rounds, td, inv, 3, s);
        for (i = 0; i < 4; i++)
            put(p + 4 * i, s[i] ^ get(iv + 4 * i));
        i = (unsigned)(hi >> 63);           /* the next block's tweak: times x */
        hi = hi << 1 | lo >> 63;
        lo = lo << 1 ^ (i ? 0x87 : 0);
    }
}
