/*
 * test_kcore.c - The kernel module's portable core (kernel/core), built in
 * userspace: checked against the userspace driver's own routines.
 *
 * Part of the UDF FUSE driver tests. License: GPL-3.0.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "udf26_core.h"

uint16_t udf_crc_itu(const uint8_t *data, size_t len);     /* src/core/ondisk.c */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("    FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)

static void put16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

int main(void)
{
    /* tag: a descriptor checked by the core is the one the userspace code made */
    u8 b[2048];
    memset(b, 0, sizeof(b));
    for (int i = 16; i < 2048; i++)
        b[i] = (u8)(i * 7 + 3);
    put16(b, U26_FE);
    put16(b + 2, 3);
    put16(b + 10, 2048 - 16);
    put16(b + 8, udf_crc_itu(b + 16, 2048 - 16));
    b[12] = 77;
    u8 sum = 0;
    for (int i = 0; i < 16; i++)
        if (i != 4)
            sum += b[i];
    b[4] = sum;
    CHECK(u26_tag_ok(b, 2048, U26_FE, 77), "valid tag rejected");
    CHECK(!u26_tag_ok(b, 2048, U26_FE, 78), "wrong location accepted");
    b[100] ^= 1;
    CHECK(!u26_tag_ok(b, 2048, U26_FE, 77), "corrupt contents accepted");

    /* time: against timegm, with a time zone offset */
    for (int k = 0; k < 2000; k++) {
        time_t t = (time_t)(k * 7919LL * 86400 / 7 + k * 3607LL);
        struct tm tm;
        gmtime_r(&t, &tm);
        u8 ts[12];
        int tz = (k % 25 - 12) * 60;            /* minutes east */
        time_t local = t + tz * 60;
        struct tm lt;
        gmtime_r(&local, &lt);
        put16(ts, (u16)(1 << 12 | (tz & 0x0FFF)));
        put16(ts + 2, (u16)(lt.tm_year + 1900));
        ts[4] = (u8)(lt.tm_mon + 1); ts[5] = (u8)lt.tm_mday; ts[6] = (u8)lt.tm_hour;
        ts[7] = (u8)lt.tm_min; ts[8] = (u8)lt.tm_sec; ts[9] = 12; ts[10] = 34; ts[11] = 56;
        s64 s;
        long ns;
        u26_time(ts, &s, &ns);
        CHECK(s == (long long)t && ns == 123456000, "time %lld: got %lld.%09ld", (long long)t, s, ns);
        if (s != (long long)t)
            break;
    }

    /* names: CS0 8 and 16, a surrogate pair, '/' replaced */
    char out[64];
    const u8 n8[] = { 8, 'a', 0xF1, '/', 'b' };
    int n = u26_cs0_to_utf8(n8, sizeof(n8), out, sizeof(out));
    CHECK(n == 5 && !memcmp(out, "a\xC3\xB1_b", 5), "CS0 8: %d '%.*s'", n, n > 0 ? n : 0, out);
    const u8 n16[] = { 16, 0x65, 0xE5, 0xD8, 0x3D, 0xDE, 0x42 };   /* 日 U+1F642 */
    n = u26_cs0_to_utf8(n16, sizeof(n16), out, sizeof(out));
    CHECK(n == 7 && !memcmp(out, "\xE6\x97\xA5\xF0\x9F\x99\x82", 7), "CS0 16: %d", n);

    /* symlink: /etc/x, ../y/./z */
    const u8 sl[] = { 2, 0, 0, 0, 5, 4, 0, 0, 8, 'e', 't', 'c', 5, 2, 0, 0, 8, 'x' };
    n = u26_symlink(sl, sizeof(sl), out, sizeof(out));
    CHECK(n == 6 && !strcmp(out, "/etc/x"), "symlink abs: '%s'", out);
    const u8 sr[] = { 3, 0, 0, 0, 5, 2, 0, 0, 8, 'y', 4, 0, 0, 0, 5, 2, 0, 0, 8, 'z' };
    n = u26_symlink(sr, sizeof(sr), out, sizeof(out));
    CHECK(!strcmp(out, "../y/./z"), "symlink rel: '%s'", out);

    printf("test_kcore: %s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
