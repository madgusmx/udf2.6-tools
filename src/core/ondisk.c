/*
 * ondisk.c - Helpers for the UDF on-disk format (see include/udf_ondisk.h)
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <string.h>
#include <time.h>

#include "udf_ondisk.h"

#if !defined(__ATOMIC_ACQUIRE)          /* gcc before 4.7 */
#define __atomic_load_n(p, order) __sync_fetch_and_add(p, 0)
#define __atomic_store_n(p, v, order) (__sync_synchronize(), (void)(*(p) = (v)))
#endif

/* CRC-ITU-T (CCITT), polynomial x^16 + x^12 + x^5 + 1, initial value 0 (1/7.2.6). */
uint16_t udf_crc_itu(const uint8_t *data, size_t len)
{
    static uint16_t table[256];
    static int ready;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 256; i++) {
            uint16_t c = (uint16_t)(i << 8);
            for (int b = 0; b < 8; b++)
                c = (uint16_t)((c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1);
            table[i] = c;
        }
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    uint16_t crc = 0;
    for (size_t i = 0; i < len; i++)
        crc = (uint16_t)((crc << 8) ^ table[((crc >> 8) ^ data[i]) & 0xFF]);
    return crc;
}

static uint8_t tag_checksum(const uint8_t *t)
{
    unsigned sum = 0;
    for (int i = 0; i < TAG_SIZE; i++)
        if (i != TAG_CHECKSUM)
            sum += t[i];
    return (uint8_t)sum;
}

bool udf_tag_ok(const uint8_t *desc, size_t avail, int ident, uint32_t location)
{
    if (avail < TAG_SIZE)
        return false;
    if (ident >= 0 && get16(desc, TAG_IDENT) != (uint16_t)ident)
        return false;
    if (tag_checksum(desc) != desc[TAG_CHECKSUM])
        return false;
    uint16_t crc_len = get16(desc, TAG_CRC_LEN);
    if (TAG_SIZE + (size_t)crc_len > avail)
        return false;
    if (udf_crc_itu(desc + TAG_SIZE, crc_len) != get16(desc, TAG_CRC))
        return false;
    return get32(desc, TAG_LOCATION) == location;
}

void udf_tag_make(uint8_t *desc, uint16_t ident, uint16_t version, uint32_t location, size_t body_len)
{
    put16(desc, TAG_IDENT, ident);
    put16(desc, TAG_VERSION, version);
    desc[5] = 0;
    /* serial number (TAG_SERIAL) is left as the caller set it */
    put16(desc, TAG_CRC_LEN, (uint16_t)body_len);
    put16(desc, TAG_CRC, udf_crc_itu(desc + TAG_SIZE, body_len));
    put32(desc, TAG_LOCATION, location);
    desc[TAG_CHECKSUM] = tag_checksum(desc);
}

static uint32_t fid_fits(const uint8_t *d, uint64_t o, uint64_t size)
{
    if (o + FID_IU > size || get16(d + o, TAG_IDENT) != TID_FID)
        return 0;
    uint32_t iul = get16(d + o, FID_IU_LEN), nl = d[o + FID_NAME_LEN];
    if (o + FID_IU + iul + nl > size)
        return 0;
    return (uint32_t)fid_size(iul, nl);
}

uint32_t udf_fid_at(const uint8_t *d, uint64_t o, uint64_t size, bool *sound)
{
    uint32_t len = fid_fits(d, o, size);
    if (!len)
        return 0;
    uint64_t left = size - o;
    bool ok = udf_tag_ok(d + o, left > 65536 ? 65536 : (size_t)left, TID_FID, get32(d + o, TAG_LOCATION));
    if (sound)
        *sound = ok;
    if (ok || o + len + FID_IU > size || fid_fits(d, o + len, size))
        return len;
    return 0;
}

uint64_t udf_fid_next(const uint8_t *d, uint64_t o, uint64_t size)
{
    bool ok;
    for (o = (o + 4) & ~(uint64_t)3; o + FID_IU <= size; o += 4)
        if (get16(d + o, TAG_IDENT) == TID_FID && udf_fid_at(d, o, size, &ok) && ok)
            return o;
    return size;
}

bool udf_regid_is(const uint8_t *regid, const char *id)
{
    size_t n = strlen(id);
    if (n > 23)
        return false;
    if (memcmp(regid + 1, id, n) != 0)
        return false;
    for (size_t i = n; i < 23; i++)
        if (regid[1 + i] != 0)
            return false;
    return true;
}

void udf_regid_set(uint8_t *regid, const char *id, const uint8_t *suffix, size_t suffix_len)
{
    memset(regid, 0, 32);
    size_t n = strlen(id);
    memcpy(regid + 1, id, n > 23 ? 23 : n);
    if (suffix)
        memcpy(regid + 24, suffix, suffix_len > 8 ? 8 : suffix_len);
}

/*
 * Timestamps (1/7.3): type/timezone, year, month, day, hour, minute, second,
 * centiseconds, hundreds of microseconds, microseconds. Timezone is minutes
 * east of UTC in the low 12 bits (two's complement), -2047 = unspecified.
 */
void udf_ts_decode(const uint8_t *p, struct timespec *out)
{
    uint16_t tz_field = get16(p, 0);
    int tz = tz_field & 0x0FFF;
    if (tz & 0x0800)
        tz -= 0x1000;
    if (tz == -2047 || (tz_field >> 12) != 1)
        tz = 0;

    struct tm tm = { 0 };
    tm.tm_year = (int16_t)get16(p, 2) - 1900;
    tm.tm_mon = p[4] - 1;
    tm.tm_mday = p[5];
    tm.tm_hour = p[6];
    tm.tm_min = p[7];
    tm.tm_sec = p[8];
    time_t t = timegm(&tm);
    if (t == (time_t)-1 && tm.tm_year < 70) {
        out->tv_sec = 0;
        out->tv_nsec = 0;
        return;
    }
    out->tv_sec = t - (time_t)tz * 60;
    out->tv_nsec = (long)p[9] * 10000000L + (long)p[10] * 100000L + (long)p[11] * 1000L;
}

void udf_ts_encode(uint8_t *p, const struct timespec *t)
{
    struct tm tm;
    time_t s = t->tv_sec;
    gmtime_r(&s, &tm);
    put16(p, 0, 0x1000);            /* type 1 (local time), offset 0 = UTC */
    put16(p, 2, (uint16_t)(tm.tm_year + 1900));
    p[4] = (uint8_t)(tm.tm_mon + 1);
    p[5] = (uint8_t)tm.tm_mday;
    p[6] = (uint8_t)tm.tm_hour;
    p[7] = (uint8_t)tm.tm_min;
    p[8] = (uint8_t)(tm.tm_sec > 59 ? 59 : tm.tm_sec);
    long ns = t->tv_nsec;
    p[9] = (uint8_t)(ns / 10000000L);
    p[10] = (uint8_t)(ns / 100000L % 100);
    p[11] = (uint8_t)(ns / 1000L % 100);
}

/* ------------------------------------------------------------------------- */
/* OSTA Compressed Unicode (UDF 2.1.1)                                        */
/* ------------------------------------------------------------------------- */

static int put_utf8(char *out, size_t size, size_t *pos, uint32_t cp)
{
    char buf[4];
    int n;
    if (cp < 0x80) { buf[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { buf[0] = (char)(0xC0 | cp >> 6); buf[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | cp >> 12); buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        buf[0] = (char)(0xF0 | cp >> 18); buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    if (*pos + (size_t)n >= size)
        return -1;
    memcpy(out + *pos, buf, (size_t)n);
    *pos += (size_t)n;
    return 0;
}

int udf_cs0_to_utf8(const uint8_t *in, size_t in_len, char *out, size_t out_size)
{
    size_t pos = 0;
    if (out_size == 0)
        return -1;
    out[0] = 0;
    if (in_len == 0)
        return 0;

    unsigned comp = in[0];
    if (comp != 8 && comp != 16 && comp != 254 && comp != 255)
        return -1;
    bool wide = (comp == 16 || comp == 255);
    size_t i = 1;
    while (i < in_len) {
        uint32_t cp;
        if (wide) {
            if (i + 1 >= in_len)
                break;
            cp = (uint32_t)in[i] << 8 | in[i + 1];
            i += 2;
            /* UTF-16 surrogate pair (UDF 2.60 allows them in 16-bit names) */
            if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < in_len) {
                uint32_t lo = (uint32_t)in[i] << 8 | in[i + 1];
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
            }
        } else {
            cp = in[i++];
        }
        if (put_utf8(out, out_size, &pos, cp) < 0)
            return -1;
    }
    out[pos] = 0;
    return (int)pos;
}

/* Decode one UTF-8 code point; returns bytes consumed or -1. */
static int get_utf8(const unsigned char *s, uint32_t *cp)
{
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = (uint32_t)(s[0] & 0x1F) << 6 | (s[1] & 0x3F);
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = (uint32_t)(s[0] & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F);
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12 |
              (uint32_t)(s[2] & 0x3F) << 6 | (s[3] & 0x3F);
        return 4;
    }
    return -1;
}

int udf_utf8_to_cs0(const char *in, uint8_t *out, size_t out_size)
{
    const unsigned char *s = (const unsigned char *)in;
    bool wide = false;

    /* 8-bit compression if every code point fits in one byte, else 16-bit. */
    for (const unsigned char *p = s; *p;) {
        uint32_t cp;
        int n = get_utf8(p, &cp);
        if (n < 0)
            return -1;
        if (cp > 0xFF)
            wide = true;
        p += n;
    }
    if (out_size < 1)
        return -1;
    size_t pos = 0;
    out[pos++] = wide ? 16 : 8;
    while (*s) {
        uint32_t cp;
        int n = get_utf8(s, &cp);
        s += n;
        if (!wide) {
            if (pos + 1 > out_size)
                return -1;
            out[pos++] = (uint8_t)cp;
        } else if (cp < 0x10000) {
            if (pos + 2 > out_size)
                return -1;
            out[pos++] = (uint8_t)(cp >> 8);
            out[pos++] = (uint8_t)cp;
        } else {
            if (pos + 4 > out_size)
                return -1;
            uint32_t v = cp - 0x10000, hi = 0xD800 + (v >> 10), lo = 0xDC00 + (v & 0x3FF);
            out[pos++] = (uint8_t)(hi >> 8); out[pos++] = (uint8_t)hi;
            out[pos++] = (uint8_t)(lo >> 8); out[pos++] = (uint8_t)lo;
        }
    }
    return (int)pos;
}

int udf_dstring_decode(const uint8_t *p, size_t field_len, char *out, size_t out_size)
{
    size_t used = p[field_len - 1];
    if (used == 0 || used > field_len - 1) {
        if (out_size)
            out[0] = 0;
        return 0;
    }
    return udf_cs0_to_utf8(p, used, out, out_size);
}

void udf_dstring_encode(uint8_t *p, size_t field_len, const char *utf8)
{
    memset(p, 0, field_len);
    int n = udf_utf8_to_cs0(utf8, p, field_len - 1);
    if (n <= 1) {
        memset(p, 0, field_len);    /* empty dstring: all zeros */
        return;
    }
    p[field_len - 1] = (uint8_t)n;
}
