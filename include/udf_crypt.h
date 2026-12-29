/*
 * udf_crypt.h - Encryption of a whole medium, compatible with LUKS2
 *
 * A medium encrypted by mkudf26 --encrypt (or by cryptsetup luksFormat) holds
 * a LUKS2 header and, after it, an encrypted area with a UDF volume inside.
 * The device layer (udf_dev_unlock) opens it with a passphrase and then
 * shows the decrypted area as the medium: everything above it (the volume,
 * the cache, damaged zones, verification, optical drive handling) works as
 * on a plain disc, and our driver keeps talking to the drive itself.
 *
 * Without our driver, `cryptsetup open` on any Linux opens the same medium.
 *
 * The hashes and key derivation functions (SHA-256, HMAC, PBKDF2, BLAKE2b,
 * Argon2id), the LUKS2 header and the anti-forensic splitter are written
 * here, in portable C with no library, so that other drivers (Windows) can
 * use them; AES-XTS comes from the system (AF_ALG on Linux).
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#ifndef UDF_CRYPT_H
#define UDF_CRYPT_H

#include <stddef.h>
#include <stdint.h>

/* ---------- hashes and key derivation ---------- */

typedef struct udf_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    unsigned nbuf;
} udf_sha256_t;

void udf_sha256_init(udf_sha256_t *c);
void udf_sha256_update(udf_sha256_t *c, const void *p, size_t n);
void udf_sha256_final(udf_sha256_t *c, uint8_t out[32]);
void udf_sha256(const void *p, size_t n, uint8_t out[32]);
void udf_hmac_sha256(const void *key, size_t klen, const void *msg, size_t mlen, uint8_t out[32]);
void udf_pbkdf2_sha256(const void *pass, size_t plen, const void *salt, size_t slen, uint32_t iterations,
                       uint8_t *out, size_t outlen);

/* BLAKE2b with an output of 1..64 bytes, no key */
typedef struct udf_blake2b {
    uint64_t h[8], t[2];
    uint8_t  buf[128];
    unsigned nbuf, outlen;
} udf_blake2b_t;

void udf_blake2b_init(udf_blake2b_t *c, unsigned outlen);
void udf_blake2b_update(udf_blake2b_t *c, const void *p, size_t n);
void udf_blake2b_final(udf_blake2b_t *c, uint8_t *out);

/* Argon2id (RFC 9106, version 0x13). memory_kib >= 8 * lanes. 0, or -ENOMEM. */
int udf_argon2id(const void *pass, size_t plen, const void *salt, size_t slen, uint32_t time_cost,
                 uint32_t memory_kib, uint32_t lanes, uint8_t *out, size_t outlen);

/* ---------- AES-XTS (from the system) ---------- */

typedef struct udf_xts udf_xts_t;

/* the same in plain C (xts_soft.c), for udf_xts_new where the kernel gives none */
typedef struct { int rounds; uint32_t ek[60], dk[60], tk[60]; } udf_xts_soft_t;
void udf_xts_soft_key(udf_xts_soft_t *x, const uint8_t *key, size_t keylen);    /* 32 or 64 bytes */
void udf_xts_soft_unit(const udf_xts_soft_t *x, int encrypt, uint64_t sector, uint8_t *p, unsigned n);

/* key: 32 bytes (AES-128-XTS) or 64 (AES-256-XTS). NULL with *err set on failure. */
udf_xts_t *udf_xts_new(const uint8_t *key, size_t keylen, int *err);
void udf_xts_free(udf_xts_t *x);
/* En/decrypt len bytes in place, in units of unit bytes; unit k gets the
 * tweak (sector + k * unit / 512), as dm-crypt's plain64 IV counts 512-byte
 * sectors whatever the sector size. Thread-safe. 0 or -errno. */
int udf_xts_crypt(udf_xts_t *x, int encrypt, uint64_t sector, unsigned unit, uint8_t *buf, size_t len);

/* ---------- LUKS2 ---------- */

#define UDF_LUKS2_HDR_SIZE      16384u          /* binary header + JSON area, each copy */
#define UDF_LUKS2_KEYSLOTS_OFF  32768u          /* after both header copies */
#define UDF_LUKS2_DATA_OFF      (16u << 20)     /* where the encrypted area starts (as cryptsetup) */

/* the first line of a volume key file, given where a passphrase goes */
#define UDF_LUKS2_VK_MAGIC      "udf26-volume-key 1\n"

typedef struct udf_luks2 {
    uint64_t data_offset;       /* bytes */
    uint64_t data_size;         /* bytes; 0: to the end of the medium */
    uint32_t sector_size;       /* encryption unit: 512..4096 */
    uint64_t iv_tweak;          /* added to the IV sector number */
    unsigned key_size;          /* volume key: 32 or 64 bytes */
    uint8_t  key[64];           /* the volume key, once unlocked */
    char     uuid[40];
} udf_luks2_t;

/* Reads `len` bytes at byte offset `off` of the medium (no decryption). */
typedef int (*udf_luks2_read_fn)(void *arg, uint64_t off, void *buf, size_t len);
typedef int (*udf_luks2_write_fn)(void *arg, uint64_t off, const void *buf, size_t len);

/* Does the medium start with a LUKS header? (reads 4096 bytes) */
int udf_luks2_probe(udf_luks2_read_fn rd, void *arg);

/* Open with a passphrase: parses the header (either copy), tries each
 * key slot, checks the volume key against the digest. 0, -EACCES (wrong
 * passphrase), -EINVAL/-ENOTSUP (a header this code does not handle; the
 * message says why), -EIO. */
int udf_luks2_open(udf_luks2_read_fn rd, void *arg, const void *pass, size_t plen, udf_luks2_t *out,
                   char *why, size_t whylen);
/* writes the volume key file of an unlocked medium to the new file PATH (mode 600;
 * an existing file is never overwritten): given in place of the passphrase, it opens
 * that medium with no key slot. 0 or -errno */
int udf_luks2_save_volume_key(const char *path, const udf_luks2_t *l);

/* Parameters of a new header */
typedef struct udf_luks2_params {
    unsigned key_size;          /* 32 (AES-128-XTS) or 64 (AES-256-XTS, default) */
    uint32_t sector_size;       /* 512..4096, a divisor of the UDF block (default 2048 or the block) */
    uint32_t argon_time;        /* default 4 */
    uint32_t argon_memory_kib;  /* default: 1 GiB, at most half the memory */
    uint32_t argon_lanes;       /* default 4 */
    const char *label;
} udf_luks2_params_t;

/* Write a new LUKS2 header (two copies) and one key slot for `pass` with a
 * fresh random volume key; fills *out (key included). medium_size in bytes. */
int udf_luks2_format(udf_luks2_write_fn wr, void *arg, uint64_t medium_size, const udf_luks2_params_t *prm,
                     const void *pass, size_t plen, udf_luks2_t *out, char *why, size_t whylen);

/* Wipe a volume key from memory */
void udf_crypt_wipe(void *p, size_t n);

/* Fill buf with random bytes from the system. 0 or -errno. */
int udf_crypt_random(void *buf, size_t n);
/* Tests only: seconds to wait for the kernel's randomness before going on
 * without it (-1, the default: as long as it takes). */
extern int udf_crypt_random_wait_s;

/* Read a passphrase: from a key file (its whole contents, as cryptsetup
 * --key-file) when path is set, else from the terminal without echo.
 * Returns its length, or -errno. */
int udf_crypt_read_pass(const char *keyfile, const char *prompt, int confirm, char *buf, size_t size);

#endif /* UDF_CRYPT_H */
