/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * xts.c - AES-XTS for encrypted media on Linux 2.2 and 2.0, whose own ciphers are an
 * addition of some distributions. It is ../../src/crypt/xts_soft.c, in the
 * kernel's types: what is changed in one is changed in the other.
 */
#include "udf26l22.h"

static u8 sbox[256], inv[256];
static u32 te[256], td[256];           /* the column of one byte; the other three are rotations */
static int made;

static inline u32 ror(u32 x, int n) { return x >> n | x << (32 - n); }
static inline u8 dbl(u8 x) { return (u8)(x << 1 ^ (x & 0x80 ? 0x1b : 0)); }
static inline u32 get(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}
static inline void put(u8 *p, u32 x)
{
	p[0] = (u8)(x >> 24); p[1] = (u8)(x >> 16); p[2] = (u8)(x >> 8); p[3] = (u8)x;
}

static void tables(void)
{
	u8 p = 1, q = 1;
	int i;

	do {                                    /* p runs through the field, q is its inverse */
		u8 s;
		p = (u8)(p ^ dbl(p));
		q ^= (u8)(q << 1); q ^= (u8)(q << 2); q ^= (u8)(q << 4);
		if (q & 0x80)
			q ^= 0x09;
		s = (u8)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4) ^ 0x63);
		sbox[p] = s;
	} while (p != 1);
	sbox[0] = 0x63;
	for (i = 0; i < 256; i++)
		inv[sbox[i]] = (u8)i;
	for (i = 0; i < 256; i++) {
		u8 s = sbox[i], s2 = dbl(s), v = inv[i], v2 = dbl(v), v4 = dbl(v2), v8 = dbl(v4);
		te[i] = (u32)s2 << 24 | (u32)s << 16 | (u32)s << 8 | (u32)(s2 ^ s);
		td[i] = (u32)(v8 ^ v4 ^ v2) << 24 | (u32)(v8 ^ v) << 16 |
				(u32)(v8 ^ v4 ^ v) << 8 | (u32)(v8 ^ v2 ^ v);
	}
}

static u32 sub(u32 x)
{
	return (u32)sbox[x >> 24] << 24 | (u32)sbox[x >> 16 & 255] << 16 |
		   (u32)sbox[x >> 8 & 255] << 8 | sbox[x & 255];
}

/* the round keys to encrypt, and those of the inverse cipher in its own order */
static void expand(const u8 *key, int words, u32 *ek, u32 *dk)
{
	int rounds = words + 6, n = 4 * (rounds + 1), i, j;
	u8 rcon = 1;

	for (i = 0; i < words; i++)
		ek[i] = get(key + 4 * i);
	for (; i < n; i++) {
		u32 t = ek[i - 1];
		if (i % words == 0) {
			t = sub(ror(t, 24)) ^ (u32)rcon << 24;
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
			u32 x = ek[4 * (rounds - i) + j];
			if (i && i < rounds)            /* InvMixColumns: td of the sbox undoes td's own */
				x = td[sbox[x >> 24]] ^ ror(td[sbox[x >> 16 & 255]], 8) ^
					ror(td[sbox[x >> 8 & 255]], 16) ^ ror(td[sbox[x & 255]], 24);
			dk[4 * i + j] = x;
		}
}

/* one block; b is which column the second byte comes from: 1 to encrypt, 3 to decrypt */
static inline void block(const u32 *k, int rounds, const u32 *t, const u8 *last, int b, u32 s[4])
{
	u32 n[4];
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
		n[i] = ((u32)last[s[i] >> 24] << 24 | (u32)last[s[(i + b) & 3] >> 16 & 255] << 16 |
				(u32)last[s[(i + 2) & 3] >> 8 & 255] << 8 | last[s[(i + 4 - b) & 3] & 255]) ^ k[i];
	memcpy(s, n, sizeof(n));
}

void xts_key(struct xts *x, const u8 *key, u32 keylen)
{
	int words = (int)keylen / 8;            /* (two keys: data, tweak) */

	if (!made)
		tables();
	made = 1;
	x->rounds = words + 6;
	expand(key, words, x->ek, x->dk);
	expand(key + keylen / 2, words, x->tk, NULL);
}

void xts_unit(const struct xts *x, int encrypt, u64 sector, u8 *p, unsigned n)
{
	u8 iv[16] = { 0 };
	u32 t[4], s[4];
	u64 lo, hi;
	unsigned i;

	for (i = 0; i < 8; i++)                 /* plain64: the sector number, little endian */
		iv[i] = (u8)(sector >> (8 * i));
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
			iv[i] = (u8)(lo >> (8 * i));
			iv[8 + i] = (u8)(hi >> (8 * i));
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
