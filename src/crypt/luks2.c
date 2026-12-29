/*
 * luks2.c - LUKS2 header: open a key slot, write a new header
 *
 * Follows the LUKS2 on-disk format (cryptsetup's docs/on-disk-format-luks2):
 * two copies of a binary header followed by a JSON area, each checked by a
 * SHA-256 checksum; key slots hold the volume key split by the anti-forensic
 * splitter (AF, luks1 kind) and encrypted with AES-XTS under a key derived
 * from the passphrase (Argon2id or PBKDF2-SHA256); a PBKDF2 digest tells
 * the right volume key. Handled: segments of aes-xts-plain64 (no
 * integrity, no reencryption in progress), digests and key slots with
 * SHA-256. A header outside that is refused with the reason.
 *
 * Portable C, no library (but AES-XTS, from udf_xts_*).
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "udf_crypt.h"

int udf_crypt_random_wait_s = -1;

#define BIN_HDR         4096u
#define AF_STRIPES      4000u

static const uint8_t MAGIC1[6] = { 'L', 'U', 'K', 'S', 0xba, 0xbe };
static const uint8_t MAGIC2[6] = { 'S', 'K', 'U', 'L', 0xba, 0xbe };

static void say(char *why, size_t len, const char *fmt, ...)
{
    va_list ap;
    if (!why || !len)
        return;
    va_start(ap, fmt);
    vsnprintf(why, len, fmt, ap);
    va_end(ap);
}

static uint64_t be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 7; i >= 0; i--, v >>= 8)
        p[i] = (uint8_t)v;
}

/* ---------- base64 ---------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_decode(const char *s, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;

    for (; *s && *s != '='; s++) {
        const char *q = strchr(B64, *s);
        if (!q || !*s)
            return -1;
        acc = acc << 6 | (uint32_t)(q - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n == cap)
                return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}

static void b64_encode(const uint8_t *p, size_t n, char *out)
{
    size_t i;
    for (i = 0; i + 2 < n; i += 3) {
        *out++ = B64[p[i] >> 2];
        *out++ = B64[(p[i] & 3) << 4 | p[i + 1] >> 4];
        *out++ = B64[(p[i + 1] & 15) << 2 | p[i + 2] >> 6];
        *out++ = B64[p[i + 2] & 63];
    }
    if (n - i == 1) {
        *out++ = B64[p[i] >> 2];
        *out++ = B64[(p[i] & 3) << 4];
        *out++ = '=';
        *out++ = '=';
    } else if (n - i == 2) {
        *out++ = B64[p[i] >> 2];
        *out++ = B64[(p[i] & 3) << 4 | p[i + 1] >> 4];
        *out++ = B64[(p[i + 1] & 15) << 2];
        *out++ = '=';
    }
    *out = 0;
}

/* ---------- a small JSON parser (enough for a LUKS2 header) ---------- */

enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

typedef struct jnode {
    int type;
    char *key;                  /* in an object */
    char *str;                  /* J_STR, and J_NUM as written */
    struct jnode *child, *next;
} jnode_t;

typedef struct jparser {
    const char *p, *end;
    int depth;
} jparser_t;

static void jfree(jnode_t *n)
{
    while (n) {
        jnode_t *nx = n->next;
        jfree(n->child);
        free(n->key);
        free(n->str);
        free(n);
        n = nx;
    }
}

static void jws(jparser_t *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r'))
        j->p++;
}

static char *jstring(jparser_t *j)
{
    const char *s;
    char *out, *o;

    if (j->p >= j->end || *j->p != '"')
        return NULL;
    s = ++j->p;
    while (j->p < j->end && *j->p != '"') {
        if (*j->p == '\\')
            j->p++;
        j->p++;
    }
    if (j->p >= j->end)
        return NULL;
    out = o = malloc((size_t)(j->p - s) + 1);
    if (!out)
        return NULL;
    while (s < j->p) {
        if (*s == '\\') {
            s++;
            switch (*s) {
            case 'n': *o++ = '\n'; break;
            case 't': *o++ = '\t'; break;
            case 'r': *o++ = '\r'; break;
            case 'b': *o++ = '\b'; break;
            case 'f': *o++ = '\f'; break;
            case 'u': *o++ = '?'; s += 4; break;   /* not used by LUKS2 headers */
            default: *o++ = *s;
            }
            s++;
        } else {
            *o++ = *s++;
        }
    }
    *o = 0;
    j->p++;
    return out;
}

static jnode_t *jvalue(jparser_t *j)
{
    jnode_t *n;

    jws(j);
    if (j->p >= j->end || ++j->depth > 32)
        return NULL;
    n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    if (*j->p == '{' || *j->p == '[') {
        int obj = *j->p == '{';
        jnode_t **tail = &n->child;
        n->type = obj ? J_OBJ : J_ARR;
        j->p++;
        jws(j);
        if (j->p < j->end && *j->p == (obj ? '}' : ']')) {
            j->p++;
            j->depth--;
            return n;
        }
        for (;;) {
            char *key = NULL;
            jnode_t *c;
            if (obj) {
                jws(j);
                if (!(key = jstring(j)))
                    goto bad;
                jws(j);
                if (j->p >= j->end || *j->p != ':') {
                    free(key);
                    goto bad;
                }
                j->p++;
            }
            if (!(c = jvalue(j))) {
                free(key);
                goto bad;
            }
            c->key = key;
            *tail = c;
            tail = &c->next;
            jws(j);
            if (j->p < j->end && *j->p == ',') {
                j->p++;
                continue;
            }
            if (j->p < j->end && *j->p == (obj ? '}' : ']')) {
                j->p++;
                break;
            }
            goto bad;
        }
    } else if (*j->p == '"') {
        n->type = J_STR;
        if (!(n->str = jstring(j)))
            goto bad;
    } else if (*j->p == '-' || (*j->p >= '0' && *j->p <= '9')) {
        const char *s = j->p;
        n->type = J_NUM;
        while (j->p < j->end && strchr("+-0123456789.eE", *j->p))
            j->p++;
        n->str = malloc((size_t)(j->p - s) + 1);
        if (!n->str)
            goto bad;
        memcpy(n->str, s, (size_t)(j->p - s));
        n->str[j->p - s] = 0;
    } else if (j->end - j->p >= 4 && !memcmp(j->p, "true", 4)) {
        n->type = J_BOOL; j->p += 4;
    } else if (j->end - j->p >= 5 && !memcmp(j->p, "false", 5)) {
        n->type = J_BOOL; j->p += 5;
    } else if (j->end - j->p >= 4 && !memcmp(j->p, "null", 4)) {
        n->type = J_NULL; j->p += 4;
    } else {
        goto bad;
    }
    j->depth--;
    return n;
bad:
    jfree(n);
    return NULL;
}

static jnode_t *jget(const jnode_t *o, const char *key)
{
    jnode_t *c;
    if (!o || o->type != J_OBJ)
        return NULL;
    for (c = o->child; c; c = c->next)
        if (!strcmp(c->key, key))
            return c;
    return NULL;
}

static const char *jstr(const jnode_t *o, const char *key)
{
    jnode_t *c = jget(o, key);
    return c && c->type == J_STR ? c->str : NULL;
}

/* a number, written as a JSON number or (uint64 in LUKS2) as a string */
static int juint(const jnode_t *o, const char *key, uint64_t *v)
{
    jnode_t *c = jget(o, key);
    char *e;
    if (!c || (c->type != J_NUM && c->type != J_STR) || !c->str[0])
        return -1;
    *v = strtoull(c->str, &e, 10);
    return *e ? -1 : 0;
}

static int jarr_has(const jnode_t *o, const char *key, const char *val)
{
    jnode_t *a = jget(o, key), *c;
    if (!a || a->type != J_ARR)
        return 0;
    for (c = a->child; c; c = c->next)
        if (c->type == J_STR && !strcmp(c->str, val))
            return 1;
    return 0;
}

/* ---------- anti-forensic splitter (LUKS1 AF, SHA-256) ---------- */

static void diffuse(uint8_t *buf, size_t size)
{
    size_t blocks = size / 32, pad = size % 32, i;
    uint8_t h[32], be[4];
    udf_sha256_t c;

    for (i = 0; i <= blocks; i++) {
        size_t n = i < blocks ? 32 : pad;
        if (!n)
            break;
        be[0] = (uint8_t)(i >> 24); be[1] = (uint8_t)(i >> 16); be[2] = (uint8_t)(i >> 8); be[3] = (uint8_t)i;
        udf_sha256_init(&c);
        udf_sha256_update(&c, be, 4);
        udf_sha256_update(&c, buf + i * 32, n);
        udf_sha256_final(&c, h);
        memcpy(buf + i * 32, h, n);
    }
    udf_crypt_wipe(h, sizeof(h));
}

static void af_merge(const uint8_t *src, size_t keylen, unsigned stripes, uint8_t *dst)
{
    uint8_t *b = calloc(1, keylen);
    unsigned i;
    size_t k;

    if (!b)
        return;
    for (i = 0; i + 1 < stripes; i++) {
        for (k = 0; k < keylen; k++)
            b[k] ^= src[i * keylen + k];
        diffuse(b, keylen);
    }
    for (k = 0; k < keylen; k++)
        dst[k] = b[k] ^ src[(size_t)(stripes - 1) * keylen + k];
    udf_crypt_wipe(b, keylen);
    free(b);
}

static int af_split(const uint8_t *key, size_t keylen, unsigned stripes, uint8_t *dst)
{
    uint8_t *b = calloc(1, keylen);
    unsigned i;
    size_t k;
    int err;

    if (!b)
        return -ENOMEM;
    if ((err = udf_crypt_random(dst, (size_t)(stripes - 1) * keylen))) {
        free(b);
        return err;
    }
    for (i = 0; i + 1 < stripes; i++) {
        for (k = 0; k < keylen; k++)
            b[k] ^= dst[i * keylen + k];
        diffuse(b, keylen);
    }
    for (k = 0; k < keylen; k++)
        dst[(size_t)(stripes - 1) * keylen + k] = b[k] ^ key[k];
    udf_crypt_wipe(b, keylen);
    free(b);
    return 0;
}

/* ---------- binary header ---------- */

/* Offsets in the binary header */
#define H_MAGIC     0
#define H_VERSION   6
#define H_HDRSIZE   8
#define H_SEQID     16
#define H_LABEL     24
#define H_CSUMALG   72
#define H_SALT      104
#define H_UUID      168
#define H_SUBSYS    208
#define H_OFFSET    256
#define H_CSUM      448

static int hdr_checksum(const uint8_t *hdr, size_t size, uint8_t out[32])
{
    udf_sha256_t c;
    uint8_t zero[64];

    memset(zero, 0, sizeof(zero));
    udf_sha256_init(&c);
    udf_sha256_update(&c, hdr, H_CSUM);
    udf_sha256_update(&c, zero, 64);
    udf_sha256_update(&c, hdr + H_CSUM + 64, size - H_CSUM - 64);
    udf_sha256_final(&c, out);
    return 0;
}

/* Read one header copy at `off`: returns its buffer (binary + JSON) or NULL */
static uint8_t *read_copy(udf_luks2_read_fn rd, void *arg, uint64_t off, const uint8_t *magic, uint64_t *seqid,
                          size_t *size)
{
    uint8_t bin[BIN_HDR], sum[32], *all;
    uint64_t hs;

    if (rd(arg, off, bin, BIN_HDR) || memcmp(bin + H_MAGIC, magic, 6) || bin[H_VERSION] != 0 ||
        bin[H_VERSION + 1] != 2)
        return NULL;
    hs = be64(bin + H_HDRSIZE);
    if (hs < 16384 || hs > (4u << 20) || hs % 4096 || be64(bin + H_OFFSET) != off ||
        strncmp((char *)bin + H_CSUMALG, "sha256", 32))
        return NULL;
    all = malloc(hs + 1);
    if (!all)
        return NULL;
    memcpy(all, bin, BIN_HDR);
    if (rd(arg, off + BIN_HDR, all + BIN_HDR, hs - BIN_HDR)) {
        free(all);
        return NULL;
    }
    hdr_checksum(all, hs, sum);
    if (memcmp(sum, all + H_CSUM, 32)) {
        free(all);
        return NULL;
    }
    all[hs] = 0;
    *seqid = be64(bin + H_SEQID);
    *size = hs;
    return all;
}

int udf_luks2_probe(udf_luks2_read_fn rd, void *arg)
{
    uint8_t bin[BIN_HDR];
    if (rd(arg, 0, bin, BIN_HDR))
        return 0;
    return !memcmp(bin, MAGIC1, 6);
}

/* ---------- open ---------- */

static int kdf(const jnode_t *k, const void *pass, size_t plen, uint8_t *out, size_t outlen, char *why, size_t wl)
{
    const char *type = jstr(k, "type"), *salt64 = jstr(k, "salt");
    uint8_t salt[256];
    int slen;

    if (!type || !salt64 || (slen = b64_decode(salt64, salt, sizeof(salt))) < 0) {
        say(why, wl, "a key slot without a usable kdf");
        return -EINVAL;
    }
    if (!strcmp(type, "argon2id")) {
        uint64_t t, m, p;
        int e;
        if (juint(k, "time", &t) || juint(k, "memory", &m) || juint(k, "cpus", &p) || p < 1 || p > 64 ||
            m > (4u << 20)) {
            say(why, wl, "a key slot with bad argon2id parameters");
            return -EINVAL;
        }
        e = udf_argon2id(pass, plen, salt, (size_t)slen, (uint32_t)t, (uint32_t)m, (uint32_t)p, out, outlen);
        if (e == -ENOMEM)
            say(why, wl, "its passphrase needs %u MB of memory, more than is free here (nor room for it "
                "in /var/tmp): open it with its volume key file, saved on a larger machine with "
                "udf26-tools save-key", (unsigned)(m >> 10));
        return e;
    }
    if (!strcmp(type, "pbkdf2")) {
        uint64_t it;
        const char *h = jstr(k, "hash");
        if (!h || strcmp(h, "sha256") || juint(k, "iterations", &it) || !it || it > 0xFFFFFFFFu) {
            say(why, wl, "a pbkdf2 key slot with a hash other than sha256 (not handled)");
            return -ENOTSUP;
        }
        udf_pbkdf2_sha256(pass, plen, salt, (size_t)slen, (uint32_t)it, out, outlen);
        return 0;
    }
    say(why, wl, "a key slot with kdf '%s' (not handled: argon2id and pbkdf2 are)", type);
    return -ENOTSUP;
}

/* slot NULL: a digest of any key slot (a volume key given as it is) */
static int digest_ok(const jnode_t *digests, const char *slot, const uint8_t *vk, size_t vklen)
{
    const jnode_t *d;

    for (d = digests ? digests->child : NULL; d; d = d->next) {
        const char *type = jstr(d, "type"), *h = jstr(d, "hash"), *s64 = jstr(d, "salt"), *d64 = jstr(d, "digest");
        uint8_t salt[256], want[64], got[64];
        uint64_t it;
        int sl, dl;

        if (!type || strcmp(type, "pbkdf2") || !h || strcmp(h, "sha256") || !s64 || !d64 ||
            (slot && !jarr_has(d, "keyslots", slot)) || juint(d, "iterations", &it) || !it || it > 0xFFFFFFFFu)
            continue;
        sl = b64_decode(s64, salt, sizeof(salt));
        dl = b64_decode(d64, want, sizeof(want));
        if (sl < 0 || dl <= 0)
            continue;
        udf_pbkdf2_sha256(vk, vklen, salt, (size_t)sl, (uint32_t)it, got, (size_t)dl);
        if (!memcmp(got, want, (size_t)dl))
            return 1;
    }
    return 0;
}

static int try_slot(udf_luks2_read_fn rd, void *arg, const jnode_t *ks, const char *name, const jnode_t *digests,
                    const void *pass, size_t plen, udf_luks2_t *out, char *why, size_t wl)
{
    const jnode_t *af = jget(ks, "af"), *area = jget(ks, "area"), *k = jget(ks, "kdf");
    uint64_t key_size, stripes, aoff, asize, akey;
    const char *t = jstr(ks, "type"), *afh, *enc;
    uint8_t dk[64], *mat = NULL;
    size_t matlen;
    udf_xts_t *x;
    int err;

    if (!t || strcmp(t, "luks2") || !af || !area || !k || juint(ks, "key_size", &key_size) ||
        (key_size != 32 && key_size != 64))
        return -ENOTSUP;
    afh = jstr(af, "hash");
    enc = jstr(area, "encryption");
    if (!jstr(af, "type") || strcmp(jstr(af, "type"), "luks1") || !afh || strcmp(afh, "sha256") ||
        juint(af, "stripes", &stripes) || stripes < 1 || stripes > 100000) {
        say(why, wl, "key slot %s: an anti-forensic splitter other than luks1/sha256 (not handled)", name);
        return -ENOTSUP;
    }
    if (!enc || strcmp(enc, "aes-xts-plain64") || juint(area, "offset", &aoff) || juint(area, "size", &asize) ||
        juint(area, "key_size", &akey) || (akey != 32 && akey != 64)) {
        say(why, wl, "key slot %s: area encryption '%s' (not handled: aes-xts-plain64 is)", name, enc ? enc : "?");
        return -ENOTSUP;
    }
    matlen = ((size_t)key_size * stripes + 511) / 512 * 512;
    if (matlen > asize)
        return -EINVAL;
    if ((err = kdf(k, pass, plen, dk, (size_t)akey, why, wl)))
        return err;
    mat = malloc(matlen);
    if (!mat) {
        err = -ENOMEM;
        goto out;
    }
    if (rd(arg, aoff, mat, matlen)) {
        err = -EIO;
        goto out;
    }
    if (!(x = udf_xts_new(dk, (size_t)akey, &err))) {
        say(why, wl, "AES-XTS is not available from the system (%s)", strerror(-err));
        goto out;
    }
    err = udf_xts_crypt(x, 0, 0, 512, mat, matlen);
    udf_xts_free(x);
    if (err)
        goto out;
    af_merge(mat, (size_t)key_size, (unsigned)stripes, out->key);
    if (digest_ok(digests, name, out->key, (size_t)key_size)) {
        out->key_size = (unsigned)key_size;
        err = 0;
    } else {
        udf_crypt_wipe(out->key, sizeof(out->key));
        err = -EACCES;
    }
out:
    udf_crypt_wipe(dk, sizeof(dk));
    if (mat) {
        udf_crypt_wipe(mat, matlen);
        free(mat);
    }
    return err;
}

static int parse_segment(const jnode_t *root, udf_luks2_t *out, char *why, size_t wl)
{
    const jnode_t *segs = jget(root, "segments"), *s, *seg = NULL;
    const char *enc, *size;
    uint64_t v;
    long best = -1;

    for (s = segs ? segs->child : NULL; s; s = s->next) {
        long id = strtol(s->key, NULL, 10);
        if (best < 0 || id < best) {
            best = id;
            seg = s;
        }
    }
    if (!seg || !segs->child) {
        say(why, wl, "no data segment in the LUKS2 header");
        return -EINVAL;
    }
    if (segs->child->next) {
        say(why, wl, "several data segments (a reencryption in progress?): open it with cryptsetup");
        return -ENOTSUP;
    }
    if (!jstr(seg, "type") || strcmp(jstr(seg, "type"), "crypt")) {
        say(why, wl, "a data segment of type '%s' (not handled)", jstr(seg, "type") ? jstr(seg, "type") : "?");
        return -ENOTSUP;
    }
    if (jget(seg, "integrity")) {
        say(why, wl, "a segment with integrity protection (not handled)");
        return -ENOTSUP;
    }
    enc = jstr(seg, "encryption");
    if (!enc || strcmp(enc, "aes-xts-plain64")) {
        say(why, wl, "data encrypted with '%s' (handled: aes-xts-plain64, the cryptsetup default)", enc ? enc : "?");
        return -ENOTSUP;
    }
    if (juint(seg, "offset", &out->data_offset) || juint(seg, "sector_size", &v) || v < 512 || v > 4096 ||
        (v & (v - 1))) {
        say(why, wl, "a data segment with a bad offset or sector size");
        return -EINVAL;
    }
    out->sector_size = (uint32_t)v;
    out->iv_tweak = 0;
    if (jget(seg, "iv_tweak") && juint(seg, "iv_tweak", &out->iv_tweak)) {
        say(why, wl, "a data segment with a bad iv_tweak");
        return -EINVAL;
    }
    size = jstr(seg, "size");
    out->data_size = 0;
    if (size && strcmp(size, "dynamic") && juint(seg, "size", &out->data_size)) {
        say(why, wl, "a data segment with a bad size");
        return -EINVAL;
    }
    if (jget(seg, "flags") && jget(seg, "flags")->child) {
        say(why, wl, "a data segment with flags (reencryption?): open it with cryptsetup");
        return -ENOTSUP;
    }
    return 0;
}

/* A volume key file (udf26-unlock --save-volume-key) instead of a passphrase:
 *   udf26-volume-key 1
 *   uuid <the LUKS2 UUID>
 *   key <the volume key, hex>
 * It opens the medium with no key slot, so with no Argon2id: in no time and
 * with no memory, on a machine too small for the slot's derivation. */
static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int open_volume_key(const jnode_t *root, const char *f, size_t flen, udf_luks2_t *out, char *why, size_t wl)
{
    const char *p = f, *end = f + flen, *uuid = NULL, *key = NULL;
    size_t ulen = 0, n = 0;
    uint8_t vk[64];

    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e)
            e = end;
        if (e - p > 5 && !memcmp(p, "uuid ", 5)) {
            uuid = p + 5;
            ulen = (size_t)(e - uuid);
        } else if (e - p > 4 && !memcmp(p, "key ", 4))
            key = p + 4;
        p = e + 1;
    }
    if (!key) {
        say(why, wl, "a volume key file without its key line");
        return -EINVAL;
    }
    if (uuid && (ulen != strlen(out->uuid) || memcmp(uuid, out->uuid, ulen))) {
        say(why, wl, "this volume key file is for another medium (UUID %.*s, this one is %s)",
            (int)(ulen < 40 ? ulen : 40), uuid, out->uuid);
        return -EACCES;
    }
    while (n < sizeof(vk) && key + 1 < end && hexval(key[0]) >= 0 && hexval(key[1]) >= 0) {
        vk[n++] = (uint8_t)(hexval(key[0]) << 4 | hexval(key[1]));
        key += 2;
    }
    if ((n != 32 && n != 64) || !digest_ok(jget(root, "digests"), NULL, vk, n)) {
        udf_crypt_wipe(vk, sizeof(vk));
        say(why, wl, "the volume key in this file does not open this medium");
        return -EACCES;
    }
    memcpy(out->key, vk, n);
    out->key_size = (unsigned)n;
    udf_crypt_wipe(vk, sizeof(vk));
    return 0;
}

int udf_luks2_save_volume_key(const char *path, const udf_luks2_t *l)
{
    char line[256];
    unsigned i;
    int fd, n, err = 0;

    if (l->key_size != 32 && l->key_size != 64)
        return -EINVAL;
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);   /* never over another file */
    if (fd < 0)
        return -errno;
    n = snprintf(line, sizeof(line), UDF_LUKS2_VK_MAGIC
                 "# The volume key of one encrypted medium: whoever has this file opens it\n"
                 "# without its passphrase. Keep it as you would the passphrase.\n"
                 "uuid %s\nkey ", l->uuid);
    if (write(fd, line, (size_t)n) != n)
        err = -errno;
    for (i = 0; i < l->key_size && !err; i++) {
        snprintf(line, sizeof(line), "%02x", l->key[i]);
        if (write(fd, line, 2) != 2)
            err = -errno;
    }
    if (!err && write(fd, "\n", 1) != 1)
        err = -errno;
#if !defined(_WIN32) && !defined(__DJGPP__)
    if (!err && fsync(fd))
        err = -errno;
#endif
    if (close(fd) && !err)
        err = -errno;
    udf_crypt_wipe(line, sizeof(line));
    if (err)
        unlink(path);
    return err ? err : 0;
}

int udf_luks2_open(udf_luks2_read_fn rd, void *arg, const void *pass, size_t plen, udf_luks2_t *out,
                   char *why, size_t whylen)
{
    static const uint64_t second[] = { 16384, 32768, 65536, 131072, 262144, 524288, 1048576, 2097152, 4194304 };
    uint8_t *h1, *h2 = NULL, *hdr;
    uint64_t s1 = 0, s2 = 0;
    size_t z1 = 0, z2 = 0, hs;
    jparser_t jp;
    jnode_t *root, *kss, *ks;
    int err = -EACCES, prio, tried = 0;
    unsigned i;

    memset(out, 0, sizeof(*out));
    say(why, whylen, "");
    h1 = read_copy(rd, arg, 0, MAGIC1, &s1, &z1);
    for (i = 0; i < sizeof(second) / sizeof(second[0]) && !h2; i++)
        if (!h1 || second[i] == z1)
            h2 = read_copy(rd, arg, second[i], MAGIC2, &s2, &z2);
    if (!h1 && !h2) {
        say(why, whylen, "no valid LUKS2 header (LUKS1 and damaged headers are not handled)");
        return -EINVAL;
    }
    if (h1 && (!h2 || s1 >= s2)) {
        hdr = h1; hs = z1;
    } else {
        hdr = h2; hs = z2;
    }
    memcpy(out->uuid, hdr + H_UUID, 39);
    out->uuid[39] = 0;
    jp.p = (const char *)hdr + BIN_HDR;
    jp.end = jp.p + strnlen(jp.p, hs - BIN_HDR);
    jp.depth = 0;
    root = jvalue(&jp);
    if (!root || root->type != J_OBJ) {
        say(why, whylen, "the LUKS2 header's JSON area does not parse");
        err = -EINVAL;
        goto out;
    }
    if (jget(root, "config") && jget(jget(root, "config"), "requirements")) {
        say(why, whylen, "the header has requirements (a reencryption in progress?): open it with cryptsetup");
        err = -ENOTSUP;
        goto out;
    }
    if ((err = parse_segment(root, out, why, whylen)))
        goto out;
    if (plen > strlen(UDF_LUKS2_VK_MAGIC) && !memcmp(pass, UDF_LUKS2_VK_MAGIC, strlen(UDF_LUKS2_VK_MAGIC))) {
        err = open_volume_key(root, pass, plen, out, why, whylen);
        goto out;
    }
    kss = jget(root, "keyslots");
    err = -EACCES;
    /* priority 2 (preferred) first, then 1 (normal); 0 is never tried unasked */
    for (prio = 2; prio >= 1 && err; prio--)
        for (ks = kss ? kss->child : NULL; ks && err; ks = ks->next) {
            uint64_t p = 1;
            int e;
            if (jget(ks, "priority"))
                juint(ks, "priority", &p);
            if ((int)p != prio)
                continue;
            tried++;
            e = try_slot(rd, arg, ks, ks->key, jget(root, "digests"), pass, plen, out, why, whylen);
            if (e == 0)
                err = 0;
            else if (e != -EACCES && e != -ENOTSUP && e != -EINVAL)
                err = e;            /* I/O, memory: stop */
            if (err != -EACCES && err != 0)
                break;
        }
    if (err == -EACCES) {
        if (!tried)
            say(why, whylen, "no usable key slot");
        else if (!why || !why[0])
            say(why, whylen, "no key slot opens with this passphrase");
    }
out:
    jfree(root);
    free(h1);
    free(h2);
    return err;
}

/* ---------- format ---------- */

static int json_append(char *buf, size_t cap, size_t *len, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *len)
        return -ENOSPC;
    *len += (size_t)n;
    return 0;
}

int udf_luks2_format(udf_luks2_write_fn wr, void *arg, uint64_t medium_size, const udf_luks2_params_t *prm,
                     const void *pass, size_t plen, udf_luks2_t *out, char *why, size_t whylen)
{
    unsigned ksz = prm->key_size ? prm->key_size : 64;
    uint32_t ss = prm->sector_size ? prm->sector_size : 512;
    uint32_t at = prm->argon_time ? prm->argon_time : 4;
    uint32_t am = prm->argon_memory_kib ? prm->argon_memory_kib : 1048576;
    uint32_t al = prm->argon_lanes ? prm->argon_lanes : 4;
    const uint32_t digest_iter = 100000;
    size_t matlen = ((size_t)ksz * AF_STRIPES + 4095) / 4096 * 4096;
    uint8_t kslt[32], dslt[32], digest[32], dk[64], *mat = NULL, *hdr = NULL, rnd[16];
    char ks64[64], ds64[64], dg64[64], uuid[40];
    size_t jl = 0;
    udf_xts_t *x;
    int err, copy;

    if ((ksz != 32 && ksz != 64) || ss < 512 || ss > 4096 || (ss & (ss - 1))) {
        say(why, whylen, "bad key size or sector size");
        return -EINVAL;
    }
    if (medium_size < UDF_LUKS2_DATA_OFF + (1u << 20)) {
        say(why, whylen, "the medium is too small for a LUKS2 header (16 MiB) and data");
        return -ENOSPC;
    }
    memset(out, 0, sizeof(*out));
    out->key_size = ksz;
    out->sector_size = ss;
    out->data_offset = UDF_LUKS2_DATA_OFF;
    if ((err = udf_crypt_random(out->key, ksz)) || (err = udf_crypt_random(kslt, 32)) ||
        (err = udf_crypt_random(dslt, 32)) || (err = udf_crypt_random(rnd, 16)))
        return err;
    rnd[6] = (uint8_t)((rnd[6] & 0x0f) | 0x40);          /* UUID version 4 */
    rnd[8] = (uint8_t)((rnd[8] & 0x3f) | 0x80);
    snprintf(uuid, sizeof(uuid), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7], rnd[8], rnd[9], rnd[10], rnd[11],
             rnd[12], rnd[13], rnd[14], rnd[15]);
    memcpy(out->uuid, uuid, sizeof(uuid));

    /* the key slot: volume key split, encrypted under the passphrase's key */
    mat = calloc(1, matlen);
    if (!mat)
        return -ENOMEM;
    if ((err = af_split(out->key, ksz, AF_STRIPES, mat)))
        goto out;
    if ((err = udf_argon2id(pass, plen, kslt, 32, at, am, al, dk, ksz))) {
        say(why, whylen, "argon2id with %u MiB failed (%s)", am / 1024, strerror(-err));
        goto out;
    }
    if (!(x = udf_xts_new(dk, ksz, &err))) {
        say(why, whylen, "AES-XTS is not available from the system (%s)", strerror(-err));
        goto out;
    }
    err = udf_xts_crypt(x, 1, 0, 512, mat, ((size_t)ksz * AF_STRIPES + 511) / 512 * 512);
    udf_xts_free(x);
    if (err)
        goto out;
    udf_pbkdf2_sha256(out->key, ksz, dslt, 32, digest_iter, digest, 32);
    b64_encode(kslt, 32, ks64);
    b64_encode(dslt, 32, ds64);
    b64_encode(digest, 32, dg64);

    hdr = calloc(1, UDF_LUKS2_HDR_SIZE);
    if (!hdr) {
        err = -ENOMEM;
        goto out;
    }
    err = json_append((char *)hdr + BIN_HDR, UDF_LUKS2_HDR_SIZE - BIN_HDR, &jl,
        "{\"keyslots\":{\"0\":{\"type\":\"luks2\",\"key_size\":%u,"
        "\"af\":{\"type\":\"luks1\",\"stripes\":%u,\"hash\":\"sha256\"},"
        "\"area\":{\"type\":\"raw\",\"offset\":\"%u\",\"size\":\"%zu\",\"encryption\":\"aes-xts-plain64\",\"key_size\":%u},"
        "\"kdf\":{\"type\":\"argon2id\",\"time\":%u,\"memory\":%u,\"cpus\":%u,\"salt\":\"%s\"}}},"
        "\"tokens\":{},"
        "\"segments\":{\"0\":{\"type\":\"crypt\",\"offset\":\"%u\",\"size\":\"dynamic\",\"iv_tweak\":\"0\","
        "\"encryption\":\"aes-xts-plain64\",\"sector_size\":%u}},"
        "\"digests\":{\"0\":{\"type\":\"pbkdf2\",\"keyslots\":[\"0\"],\"segments\":[\"0\"],\"hash\":\"sha256\","
        "\"iterations\":%u,\"salt\":\"%s\",\"digest\":\"%s\"}},"
        "\"config\":{\"json_size\":\"%u\",\"keyslots_size\":\"%u\"}}",
        ksz, AF_STRIPES, UDF_LUKS2_KEYSLOTS_OFF, matlen, ksz, at, am, al, ks64,
        UDF_LUKS2_DATA_OFF, ss, digest_iter, ds64, dg64,
        UDF_LUKS2_HDR_SIZE - BIN_HDR, UDF_LUKS2_DATA_OFF - UDF_LUKS2_KEYSLOTS_OFF);
    if (err)
        goto out;

    /* key slot area first, then the headers (secondary, then primary) */
    if ((err = wr(arg, UDF_LUKS2_KEYSLOTS_OFF, mat, matlen)))
        goto out;
    for (copy = 1; copy >= 0; copy--) {
        uint8_t sum[32];
        memset(hdr, 0, BIN_HDR);
        memcpy(hdr + H_MAGIC, copy ? MAGIC2 : MAGIC1, 6);
        hdr[H_VERSION + 1] = 2;
        put_be64(hdr + H_HDRSIZE, UDF_LUKS2_HDR_SIZE);
        put_be64(hdr + H_SEQID, 1);
        if (prm->label)
            strncpy((char *)hdr + H_LABEL, prm->label, 47);
        strcpy((char *)hdr + H_CSUMALG, "sha256");
        if ((err = udf_crypt_random(hdr + H_SALT, 64)))
            goto out;
        memcpy(hdr + H_UUID, uuid, 36);
        put_be64(hdr + H_OFFSET, copy ? UDF_LUKS2_HDR_SIZE : 0);
        hdr_checksum(hdr, UDF_LUKS2_HDR_SIZE, sum);
        memcpy(hdr + H_CSUM, sum, 32);
        if ((err = wr(arg, copy ? UDF_LUKS2_HDR_SIZE : 0, hdr, UDF_LUKS2_HDR_SIZE)))
            goto out;
    }
    err = 0;
out:
    udf_crypt_wipe(dk, sizeof(dk));
    if (mat) {
        udf_crypt_wipe(mat, matlen);
        free(mat);
    }
    free(hdr);
    if (err)
        udf_crypt_wipe(out->key, sizeof(out->key));
    (void)medium_size;
    return err;
}
