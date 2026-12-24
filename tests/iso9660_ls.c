/*
 * iso9660_ls.c - test program for src/iso/iso9660.c: lists every file of an
 * ISO 9660 image or disc as "CRC32 SIZE PATH" (sorted by the caller), and
 * the kind and label first, as "# KIND LABEL".
 *
 *   iso9660_ls IMAGE [CHARSET]      (CHARSET: a UDF_ISO_CS_* number; default 0, automatic)
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "udf_iso.h"

static uint32_t crc_table[256];

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    c = ~c;
    while (n--)
        c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

typedef struct { udf_iso_entry_t *e; size_t n, cap; } list_t;

static int keep(void *ctx, const udf_iso_entry_t *e)
{
    list_t *l = ctx;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->e = realloc(l->e, l->cap * sizeof(*l->e));
    }
    l->e[l->n++] = *e;
    return 0;
}

static int bad;

static void tree(udf_iso_t *iso, uint64_t ino, const char *path)
{
    list_t l = { 0 };
    int err = udf_iso_readdir(iso, ino, keep, &l);
    if (err) {
        printf("FAIL readdir %s: %s\n", path, strerror(-err));
        bad = 1;
        return;
    }
    static uint8_t buf[1 << 20];
    for (size_t i = 0; i < l.n; i++) {
        udf_iso_entry_t *e = &l.e[i];
        char p[4096];
        snprintf(p, sizeof(p), "%s%s%s", path, *path ? "/" : "", e->name);
        udf_iso_entry_t again;
        if (udf_iso_lookup(iso, ino, e->name, &again) || again.ino != e->ino) {
            printf("FAIL lookup %s\n", p);
            bad = 1;
        }
        if (S_ISDIR(e->mode)) {
            tree(iso, e->ino, p);
            continue;
        }
        if (S_ISLNK(e->mode)) {
            char t[4096];
            int err = udf_iso_readlink(iso, e->ino, t, sizeof(t));
            if (err) {
                printf("FAIL readlink %s: %s\n", p, strerror(-err));
                bad = 1;
            } else {
                printf("LINK %s -> %s\n", p, t);
            }
            continue;
        }
        uint32_t c = 0;
        uint64_t off = 0;
        ssize_t n;
        while ((n = udf_iso_read(iso, e->ino, buf, sizeof(buf), off)) > 0) {
            c = crc32_update(c, buf, (size_t)n);
            off += (uint64_t)n;
        }
        if (n < 0 || off != e->size) {
            printf("FAIL read %s: %s at %llu of %llu\n", p, n < 0 ? strerror((int)-n) : "short",
                   (unsigned long long)off, (unsigned long long)e->size);
            bad = 1;
        }
        printf("%08x %llu %s\n", c, (unsigned long long)e->size, p);
    }
    free(l.e);
}

int main(int argc, char **argv)
{
    if (argc != 2 && argc != 3) {
        fprintf(stderr, "usage: %s IMAGE [CHARSET]\n", argv[0]);
        return 2;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
    udf_iso_t *iso;
    int err = udf_iso_mount(argv[1], &iso);
    if (err) {
        fprintf(stderr, "cannot mount %s: %s\n", argv[1], strerror(-err));
        return 1;
    }
    if (argc == 3)
        udf_iso_set_charset(iso, atoi(argv[2]));
    printf("# %s %s\n", udf_iso_kind(iso), udf_iso_label(iso));
    tree(iso, UDF_ISO_ROOT_INO, "");
    udf_iso_unmount(iso);
    return bad;
}
