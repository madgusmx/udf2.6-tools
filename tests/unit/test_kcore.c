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

static int kc_add(void *ctx, const struct u26_ext *e)
{
    struct { struct u26_ext e[4]; int n; } *x = ctx;
    if (x->n < 4)
        x->e[x->n++] = *e;
    return 0;
}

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

    /* ---- K2 encoders: what they write, the K1 decoders read back ---- */

    /* tag: valid, and its CRC is the userspace one */
    u8 t2[2048];
    memset(t2, 0, sizeof(t2));
    for (int i = 16; i < 512; i++)
        t2[i] = (u8)(i * 13 + 1);
    u26_tag_set(t2, U26_FE, 3, 4242, 512);
    CHECK(u26_tag_ok(t2, 2048, U26_FE, 4242), "u26_tag_set: tag rejected");
    CHECK((t2[8] | t2[9] << 8) == udf_crc_itu(t2 + 16, 512 - 16), "u26_tag_set: CRC differs from userspace");

    /* time: round trip, before and after 1970, leap day, end of day */
    const s64 secs[] = { 0, 951782400 /* 2000-02-29 */, 1798761599 /* 2026-12-31 23:59:59 */,
                         -86401, 4102444800LL /* 2100-01-01 */ };
    for (unsigned k = 0; k < sizeof(secs) / sizeof(secs[0]); k++) {
        u8 tm[12];
        s64 back;
        long ns;
        u26_put_time(tm, secs[k], 123456000);
        u26_time(tm, &back, &ns);
        CHECK(back == secs[k] && ns == 123456000, "time %lld: back %lld.%09ld", (long long)secs[k],
              (long long)back, ns);
    }

    /* names: UTF-8 to CS0 and back (8-bit, 16-bit, a surrogate pair), errors */
    const char *names[] = { "hello.txt", "Año ñandú", "日本語", "smile \xF0\x9F\x99\x82" };
    for (unsigned k = 0; k < 4; k++) {
        u8 cs[256];
        char back[512];
        int l = u26_utf8_to_cs0(names[k], (int)strlen(names[k]), cs, sizeof(cs));
        CHECK(l > 1, "utf8_to_cs0(%s) = %d", names[k], l);
        int bl = u26_cs0_to_utf8(cs, l, back, sizeof(back));
        CHECK(bl == (int)strlen(names[k]) && !memcmp(back, names[k], (size_t)bl), "name %s came back as %.*s",
              names[k], bl, back);
        CHECK(cs[0] == (k < 2 ? 8 : 16), "name %s: compression %u", names[k], cs[0]);
    }
    {
        u8 cs[256];
        char longname[300];
        memset(longname, 'a', sizeof(longname));
        CHECK(u26_utf8_to_cs0("\xC3", 1, cs, sizeof(cs)) == -U26_EINVAL, "malformed UTF-8 accepted");
        CHECK(u26_utf8_to_cs0(longname, 300, cs, 255) == -U26_ENAMETOOLONG, "name too long accepted");
    }

    /* FID: parsed back */
    {
        u8 d[2048], cs[256];
        struct u26_fid f;
        int l = u26_utf8_to_cs0("Año", 4, cs, sizeof(cs));
        u32 fl = u26_put_fid(d, 3, 99, U26_FIDC_DIRECTORY, cs, (u8)l, 1234, 1, 77);
        CHECK(fl == u26_fid_len((u32)l) && fl % 4 == 0, "FID length %u", fl);
        CHECK(u26_tag_ok(d, 2048, U26_FID, 99), "FID tag rejected");
        CHECK(u26_fid(d, 0, fl, &f) == fl && f.lbn == 1234 && f.pref == 1 && f.chars == U26_FIDC_DIRECTORY &&
              f.name_len == l && !memcmp(f.name, cs, (size_t)l), "FID parsed back wrong");
    }

    /* file entry and extended file entry with two short ADs: parsed back */
    for (int efe = 0; efe < 2; efe++) {
        u8 fe[2048];
        struct u26_fe got;
        struct u26_fe_new nf;
        memset(&nf, 0, sizeof(nf));
        nf.efe = efe;
        nf.ftype = U26_FT_FILE;
        nf.icbflags = U26_AD_SHORT;
        nf.uid = 1000;
        nf.gid = 100;
        nf.perms = 0x14A5;
        nf.links = 1;
        nf.size = 3 * 2048 + 10;
        nf.blocks = 4;
        nf.unique = 16;
        nf.sec = 1798761599;
        u32 off = u26_put_fe(fe, 2048, &nf);
        u26_put_short_ad(fe + off, 2 * 2048, U26_EXT_RECORDED, 500);
        u26_put_short_ad(fe + off + 8, 2048 + 10, U26_EXT_RECORDED, 900);
        u26_fe_finish(fe, efe, 3, 321, 16);
        CHECK(u26_parse_fe(fe, 2048, 321, &got) == 0, "%s: rejected", efe ? "EFE" : "FE");
        CHECK(got.ftype == U26_FT_FILE && got.adtype == U26_AD_SHORT && got.uid == 1000 && got.gid == 100 &&
              got.perms == 0x14A5 && got.links == 1 && got.size == nf.size && got.blocks == 4 && got.ad_len == 16,
              "%s parsed back wrong", efe ? "EFE" : "FE");
        s64 mt;
        long mns;
        u26_time(got.mtime, &mt, &mns);
        CHECK(mt == nf.sec, "%s: mtime %lld", efe ? "EFE" : "FE", (long long)mt);
        struct { struct u26_ext e[4]; int n; } ex = { .n = 0 };
        struct u26_ext next;
        int r = u26_parse_ads(fe, got.ad_off, got.ad_len, got.adtype, 1, 2048, kc_add, &ex, &next);
        CHECK(r == 0 && ex.n == 2 && ex.e[0].lbn == 500 && ex.e[0].len == 2 && ex.e[1].lbn == 900 &&
              ex.e[1].len == 2, "%s: ADs parsed back wrong (r %d, n %d)", efe ? "EFE" : "FE", r, ex.n);
    }

    printf("test_kcore: %s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
