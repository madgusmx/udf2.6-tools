/*
 * iso9660.c - ISO 9660 read only, with Joliet and Rock Ridge (see udf_iso.h).
 *
 * Written from ECMA-119, the Joliet specification (Microsoft, 1995) and
 * IEEE P1281/P1282 (SUSP and RRIP 1.12).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "udf_dev.h"
#include "udf_iso.h"
#include "udf_mmc.h"
#include "charsets.h"

#define SECT 2048u

typedef struct { uint32_t lba, len; } extent_t;

typedef struct node {
    uint64_t key;               /* where it was seen: a directory's extent, a file's record */
    uint32_t mode;
    uint64_t size;
    int64_t  mtime;
    extent_t *ext;              /* in order; one, or several for a file over 4 GB */
    unsigned  next;
    char     *link;             /* a Rock Ridge symbolic link: where it points */
} node_t;

struct udf_iso {
    udf_dev_t dev;
    bool      joliet, rock;
    int       charset;          /* UDF_ISO_CS_*: the bytes of Rock Ridge and plain names */
    unsigned  susp_skip;        /* SUSP "SP": bytes to skip at the start of each system use area */
    uint32_t  session;          /* the first block of the last session (0: not a multisession disc) */
    uint64_t  blocks;
    char      label[128];
    char      kind[32];
    node_t   *nodes;
    unsigned  n, cap;
    unsigned *hash;             /* key -> node index + 1 */
    unsigned  hcap;
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* --- the node table --- */

static unsigned slot(const udf_iso_t *iso, uint64_t key)
{
    return (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 40) & (iso->hcap - 1);
}

static int grow_hash(udf_iso_t *iso)
{
    unsigned cap = iso->hcap ? iso->hcap * 2 : 1024;
    unsigned *h = calloc(cap, sizeof(*h));
    if (!h)
        return -ENOMEM;
    free(iso->hash);
    iso->hash = h;
    iso->hcap = cap;
    for (unsigned i = 0; i < iso->n; i++) {
        unsigned s = slot(iso, iso->nodes[i].key);
        while (h[s])
            s = (s + 1) & (cap - 1);
        h[s] = i + 1;
    }
    return 0;
}

/* The node of KEY, made if new; *index its index (inode: index + 1). */
static int node_of(udf_iso_t *iso, uint64_t key, unsigned *index, bool *made)
{
    *made = false;
    if (iso->hcap) {
        unsigned s = slot(iso, key);
        for (; iso->hash[s]; s = (s + 1) & (iso->hcap - 1))
            if (iso->nodes[iso->hash[s] - 1].key == key) {
                *index = iso->hash[s] - 1;
                return 0;
            }
    }
    if (iso->n == iso->cap) {
        unsigned cap = iso->cap ? iso->cap * 2 : 256;
        node_t *n = realloc(iso->nodes, cap * sizeof(*n));
        if (!n)
            return -ENOMEM;
        iso->nodes = n;
        iso->cap = cap;
    }
    if ((iso->n + 1) * 2 > iso->hcap && grow_hash(iso))
        return -ENOMEM;
    memset(&iso->nodes[iso->n], 0, sizeof(node_t));
    iso->nodes[iso->n].key = key;
    unsigned s = slot(iso, key);
    while (iso->hash[s])
        s = (s + 1) & (iso->hcap - 1);
    iso->hash[s] = iso->n + 1;
    *index = iso->n++;
    *made = true;
    return 0;
}

static int add_extent(node_t *nd, uint32_t lba, uint32_t len)
{
    extent_t *e = realloc(nd->ext, (nd->next + 1) * sizeof(*e));
    if (!e)
        return -ENOMEM;
    nd->ext = e;
    e[nd->next].lba = lba;
    e[nd->next].len = len;
    nd->next++;
    nd->size += len;
    return 0;
}

/* --- reading the medium --- */

static int read_blocks(udf_iso_t *iso, uint64_t lba, uint32_t count, void *buf)
{
    if (lba + count > iso->dev.total_blocks && iso->dev.total_blocks)
        return -EIO;
    return udf_dev_read(&iso->dev, lba, count, buf);
}

/* An ISO 9660 date of 7 bytes (a directory record) as seconds since 1970, UTC. */
static int64_t date7(const uint8_t *d)
{
    int y = 1900 + d[0], m = d[1], day = d[2];
    if (m < 1 || m > 12 || day < 1 || day > 31)
        return 0;
    /* days from 1970-01-01 (proleptic Gregorian), then the time and the offset (quarter hours) */
    int a = (14 - m) / 12, yy = y + 4800 - a, mm = m + 12 * a - 3;
    int64_t jdn = day + (153 * mm + 2) / 5 + 365LL * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
    int64_t t = (jdn - 2440588) * 86400 + d[3] * 3600 + d[4] * 60 + d[5];
    return t - (int64_t)(int8_t)d[6] * 15 * 60;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[1] << 8 | p[0]); }

/* One code point as UTF-8 at OUT + *O (room permitting). */
static void put_utf8(uint32_t c, char *out, size_t size, size_t *o)
{
    if (*o + 5 > size)
        return;
    if (c < 0x80) {
        out[(*o)++] = (char)c;
    } else if (c < 0x800) {
        out[(*o)++] = (char)(0xC0 | c >> 6);
        out[(*o)++] = (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out[(*o)++] = (char)(0xE0 | c >> 12);
        out[(*o)++] = (char)(0x80 | (c >> 6 & 0x3F));
        out[(*o)++] = (char)(0x80 | (c & 0x3F));
    } else {
        out[(*o)++] = (char)(0xF0 | c >> 18);
        out[(*o)++] = (char)(0x80 | (c >> 12 & 0x3F));
        out[(*o)++] = (char)(0x80 | (c >> 6 & 0x3F));
        out[(*o)++] = (char)(0x80 | (c & 0x3F));
    }
}

/* Length of the valid UTF-8 sequence at P (N bytes left), 0: not valid. */
static unsigned utf8_seq(const uint8_t *p, unsigned n)
{
    unsigned l = p[0] < 0x80 ? 1 : (p[0] & 0xE0) == 0xC0 ? 2 : (p[0] & 0xF0) == 0xE0 ? 3 : (p[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!l || l > n || (l == 2 && p[0] < 0xC2) || (l == 4 && p[0] > 0xF4))
        return 0;
    for (unsigned i = 1; i < l; i++)
        if ((p[i] & 0xC0) != 0x80)
            return 0;
    if (l == 3 && ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] >= 0xA0)))
        return 0;                                               /* overlong, or a surrogate */
    if (l == 4 && ((p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] >= 0x90)))
        return 0;
    return l;
}

static bool valid_utf8(const uint8_t *p, unsigned len)
{
    for (unsigned i = 0, l; i < len; i += l)
        if (!(l = utf8_seq(p + i, len - i)))
            return false;
    return true;
}

static void utf16_name(const uint8_t *p, unsigned len, bool little, char *out, size_t size);

/* The bytes of a Rock Ridge or plain name, in CHARSET, as UTF-8 (always valid: U+FFFD for what is not). */
static void bytes_name(int charset, const uint8_t *p, unsigned len, char *out, size_t size)
{
    size_t o = 0;
    if (charset == UDF_ISO_CS_AUTO)
        charset = valid_utf8(p, len) ? UDF_ISO_CS_UTF8 : UDF_ISO_CS_CP1252;
    if (charset == UDF_ISO_CS_UTF16BE || charset == UDF_ISO_CS_UTF16LE) {
        utf16_name(p, len, charset == UDF_ISO_CS_UTF16LE, out, size);
        return;
    }
    for (unsigned i = 0; i < len && o + 5 <= size;) {
        uint32_t c = p[i];
        if (charset == UDF_ISO_CS_UTF8) {
            unsigned l = utf8_seq(p + i, len - i);
            if (!l) {
                put_utf8(0xFFFD, out, size, &o);
                i++;
                continue;
            }
            memcpy(out + o, p + i, l);
            o += l;
            i += l;
            continue;
        }
        if (c >= 0x80) {
            switch (charset) {
            case UDF_ISO_CS_CP1252:     c = cp1252_high[c - 0x80]; break;
            case UDF_ISO_CS_ISO8859_15: c = iso8859_15_high[c - 0x80]; break;
            case UDF_ISO_CS_CP437:      c = cp437_high[c - 0x80]; break;
            case UDF_ISO_CS_CP850:      c = cp850_high[c - 0x80]; break;
            default:                    break;          /* ISO-8859-1: the byte is the code point */
            }
            if (!c)
                c = p[i] < 0xA0 && charset == UDF_ISO_CS_CP1252 ? p[i] : 0xFFFD;
        }
        put_utf8(c, out, size, &o);
        i++;
    }
    out[o] = 0;
}

/* UTF-16 (Joliet: big endian) to UTF-8. */
static void ucs2_name(const uint8_t *p, unsigned len, char *out, size_t size)
{
    utf16_name(p, len, false, out, size);
}

static void utf16_name(const uint8_t *p, unsigned len, bool little, char *out, size_t size)
{
    size_t o = 0;
    uint16_t (*get)(const uint8_t *) = little ? le16 : be16;
    for (unsigned i = 0; i + 1 < len && o + 4 < size; i += 2) {
        uint32_t c = get(p + i);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {            /* a surrogate pair */
            uint32_t lo = get(p + i + 2);
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        if (c >= 0xD800 && c < 0xE000)
            c = 0xFFFD;                                             /* a lone surrogate */
        put_utf8(c, out, size, &o);
    }
    out[o] = 0;
}

/* ";1" and a lone trailing dot off a plain or Joliet name */
static void strip_version(char *n)
{
    char *v = strrchr(n, ';');
    if (v && v != n)
        *v = 0;
    size_t l = strlen(n);
    if (l > 1 && n[l - 1] == '.')
        n[l - 1] = 0;
}

/* --- Rock Ridge --- */

typedef struct {
    char     name[UDF_ISO_NAME_MAX];
    bool     have_name, have_mode, relocated;
    uint32_t mode;
    int64_t  mtime;
    uint32_t child;             /* CL: the directory moved there */
    char     link[UDF_ISO_NAME_MAX];   /* SL: a symbolic link's target, raw bytes */
    bool     have_link, link_open;     /* link_open: its last component continues */
} rr_t;

/* The SUSP entries of a system use area (and its continuations). */
static void rock_ridge(udf_iso_t *iso, const uint8_t *su, unsigned len, rr_t *rr, int depth)
{
    unsigned i = 0;
    uint32_t ce_lba = 0, ce_off = 0, ce_len = 0;
    while (i + 4 <= len) {
        const uint8_t *e = su + i;
        unsigned el = e[2];
        if (el < 4 || i + el > len)
            break;
        if (e[0] == 'N' && e[1] == 'M' && el >= 5 && !(e[4] & 6)) {         /* the name (not . or ..) */
            size_t have = rr->have_name ? strlen(rr->name) : 0, add = el - 5;
            if (have + add >= sizeof(rr->name))
                add = sizeof(rr->name) - 1 - have;
            memcpy(rr->name + have, e + 5, add);
            rr->name[have + add] = 0;
            rr->have_name = true;
        } else if (e[0] == 'P' && e[1] == 'X' && el >= 12) {
            rr->mode = le32(e + 4);
            rr->have_mode = true;
        } else if (e[0] == 'T' && e[1] == 'F' && el >= 5) {
            unsigned f = e[4], sz = f & 0x80 ? 17 : 7, at = 5;
            if (f & 1)                                                        /* creation */
                at += sz;
            if (f & 2 && sz == 7 && at + 7 <= el)                             /* modify */
                rr->mtime = date7(e + at);
        } else if (e[0] == 'S' && e[1] == 'L' && el >= 5) {               /* a symbolic link's target */
            size_t at = rr->have_link ? strlen(rr->link) : 0;
            rr->have_link = true;
            for (unsigned c = 5; c + 2 <= el;) {
                unsigned cf = e[c], cl = e[c + 1];
                if (c + 2 + cl > el)
                    break;
                const char *add = cf & 8 ? "/" : cf & 4 ? ".." : cf & 2 ? "." : NULL;
                /* a separator before a new component (not after the root, not inside a continued one) */
                if (at && !rr->link_open && rr->link[at - 1] != '/' && at + 1 < sizeof(rr->link))
                    rr->link[at++] = '/';
                if (add) {
                    size_t l = strlen(add);
                    if (at + l < sizeof(rr->link)) {
                        memcpy(rr->link + at, add, l);
                        at += l;
                    }
                } else if (at + cl < sizeof(rr->link)) {
                    memcpy(rr->link + at, e + c + 2, cl);
                    at += cl;
                }
                rr->link[at] = 0;
                rr->link_open = cf & 1;
                c += 2 + cl;
            }
        } else if (e[0] == 'C' && e[1] == 'E' && el >= 28) {
            ce_lba = le32(e + 4);
            ce_off = le32(e + 12);
            ce_len = le32(e + 20);
        } else if (e[0] == 'C' && e[1] == 'L' && el >= 12) {
            rr->child = le32(e + 4);
        } else if (e[0] == 'R' && e[1] == 'E') {
            rr->relocated = true;
        } else if (e[0] == 'S' && e[1] == 'T') {
            break;
        }
        i += el;
    }
    if (ce_len && depth < 8 && ce_off + ce_len <= 4 * SECT) {
        uint8_t *b = malloc(4 * SECT);
        if (b && read_blocks(iso, ce_lba, (ce_off + ce_len + SECT - 1) / SECT, b) == 0)
            rock_ridge(iso, b + ce_off, ce_len, rr, depth + 1);
        free(b);
    }
}

/* --- directories --- */

typedef struct {
    uint32_t lba, len;          /* extent */
    uint8_t  flags;
    int64_t  mtime;
    char     name[UDF_ISO_NAME_MAX];
    rr_t     rr;
    uint64_t key;
} record_t;

/* The record at P (LEN bytes in all), of directory block BLOCK at offset OFF. */
static void parse_record(udf_iso_t *iso, const uint8_t *p, uint64_t block, unsigned off, record_t *r)
{
    unsigned nl = p[32], su = 33 + nl + !(nl & 1);
    r->lba = le32(p + 2);
    r->len = le32(p + 10);
    r->flags = p[25];
    r->mtime = date7(p + 18);
    r->key = block * SECT + off;
    if (iso->joliet) {
        ucs2_name(p + 33, nl, r->name, sizeof(r->name));
    } else {
        bytes_name(iso->charset, p + 33, nl, r->name, sizeof(r->name));
    }
    memset(&r->rr, 0, sizeof(r->rr));
    if (iso->rock && p[0] > su + iso->susp_skip)
        rock_ridge(iso, p + su + iso->susp_skip, p[0] - su - iso->susp_skip, &r->rr, 0);
    if (r->rr.have_name)
        bytes_name(iso->charset, (const uint8_t *)r->rr.name, (unsigned)strlen(r->rr.name), r->name, sizeof(r->name));
    else
        strip_version(r->name);
}

/* Every record of directory node DIR, in order (".", ".." left out); WANT: stop at that name. */
static int walk(udf_iso_t *iso, unsigned dir, const char *want, udf_iso_fill_t fill, void *ctx,
                udf_iso_entry_t *found)
{
    node_t *d = &iso->nodes[dir];
    if (!S_ISDIR(d->mode) || !d->next)
        return -ENOTDIR;
    uint32_t lba = d->ext[0].lba, blocks = (d->ext[0].len + SECT - 1) / SECT;
    uint8_t *b = malloc((size_t)(blocks ? blocks : 1) * SECT);
    if (!b)
        return -ENOMEM;
    int err = read_blocks(iso, lba, blocks, b);
    if (err) {
        free(b);
        return err;
    }
    record_t *r = malloc(sizeof(*r));
    udf_iso_entry_t *e = malloc(sizeof(*e));
    unsigned cur = 0;                    /* a file of several extents: its node, while they come */
    bool multi = false, adding = false;  /* adding: its node is new (its extents are added) */
    int ret = want ? -ENOENT : 0;
    if (!r || !e) {
        ret = -ENOMEM;
        goto out;
    }
    for (uint32_t blk = 0; blk < blocks; blk++) {
        const uint8_t *s = b + (size_t)blk * SECT;
        for (unsigned off = 0; off + 34 <= SECT && s[off];) {
            const uint8_t *p = s + off;
            if (p[0] < 34 || off + p[0] > SECT)
                break;
            unsigned rec_off = off;
            off += p[0];
            if (p[32] == 1 && (p[33] == 0 || p[33] == 1))
                continue;                                        /* . and .. */
            parse_record(iso, p, lba + blk, rec_off, r);
            if (r->rr.relocated)
                continue;                                        /* shown where its CL points */
            bool isdir = r->flags & 2 || r->rr.child;
            if (multi) {                                         /* the next extent of the file before */
                if (adding && (err = add_extent(&iso->nodes[cur], r->lba, r->len))) {
                    ret = err;
                    goto out;
                }
            } else {
                uint32_t dl = r->lba, dlen = r->len;
                if (r->rr.child) {                               /* a relocated directory: its own "." */
                    uint8_t *c = malloc(SECT);
                    if (c && read_blocks(iso, r->rr.child, 1, c) == 0) {
                        dl = le32(c + 2);
                        dlen = le32(c + 10);
                    }
                    free(c);
                }
                uint64_t key = isdir ? (uint64_t)dl << 1 | 1 : r->key << 1;
                if ((err = node_of(iso, key, &cur, &adding))) {
                    ret = err;
                    goto out;
                }
                if (adding) {                                    /* first seen: what it is */
                    node_t *nd = &iso->nodes[cur];
                    nd->mode = isdir ? S_IFDIR | 0555 : S_IFREG | 0444;
                    if (r->rr.have_mode)
                        nd->mode = r->rr.mode;
                    nd->mtime = r->rr.mtime ? r->rr.mtime : r->mtime;
                    if (r->rr.have_link) {
                        char *t = malloc(UDF_ISO_NAME_MAX);
                        if (t)
                            bytes_name(iso->charset, (const uint8_t *)r->rr.link, (unsigned)strlen(r->rr.link), t,
                                       UDF_ISO_NAME_MAX);
                        nd->link = t;
                        if (!r->rr.have_mode)
                            nd->mode = S_IFLNK | 0777;
                    }
                    if ((err = add_extent(nd, dl, dlen))) {
                        ret = err;
                        goto out;
                    }
                }
            }
            multi = !isdir && (r->flags & 0x80);                 /* more extents of this file follow */
            if (multi)
                continue;
            node_t *nd = &iso->nodes[cur];
            e->ino = cur + 1;
            e->mode = S_ISDIR(nd->mode) || !isdir ? nd->mode : S_IFDIR | 0555;
            e->size = S_ISDIR(e->mode) ? 0 : nd->link ? strlen(nd->link) : nd->size;
            e->mtime = nd->mtime;
            snprintf(e->name, sizeof(e->name), "%s", r->name);
            if (want) {
                if (!strcmp(want, e->name)) {
                    *found = *e;
                    ret = 0;
                    goto out;
                }
            } else if (fill(ctx, e)) {
                goto out;
            }
        }
    }
out:
    free(r);
    free(e);
    free(b);
    return ret;
}

/* --- the volume --- */

static uint32_t last_session(udf_dev_t *dev)
{
    if (!dev->have_mmc)
        return 0;
    /* READ TOC/PMA/ATIP format 1: the first track of the last session */
    uint8_t cdb[10] = { 0x43, 0, 1, 0, 0, 0, 0, 0, 12, 0 }, r[12], s[3];
    memset(r, 0, sizeof(r));
    if (udf_mmc_cmd(dev->fd, cdb, sizeof(cdb), 1, r, sizeof(r), 10000, s))
        return 0;
    return (uint32_t)r[8] << 24 | r[9] << 16 | r[10] << 8 | r[11];
}

int udf_iso_mount(const char *path, udf_iso_t **out)
{
    udf_iso_t *iso = calloc(1, sizeof(*iso));
    if (!iso)
        return -ENOMEM;
    int err = udf_dev_open(&iso->dev, path, true, SECT);
    if (err) {
        free(iso);
        return err;
    }
    uint8_t *b = malloc(SECT), pvd_root[34], svd_root[34];
    bool pvd = false, svd = false;
    if (!b) {
        err = -ENOMEM;
        goto fail;
    }
    /* the volume descriptors of the last session, else of the first */
    uint32_t starts[2] = { last_session(&iso->dev), 0 };
    for (int k = 0; k < 2 && !pvd; k++) {
        if (k == 1 && starts[0] == 0)
            break;
        iso->session = starts[k];
        for (uint32_t i = 16; i < 64; i++) {
            if (read_blocks(iso, starts[k] + i, 1, b))
                break;
            if (memcmp(b + 1, "CD001", 5))
                break;
            if (b[0] == 255)
                break;
            if (b[0] == 1 && !pvd) {
                pvd = true;
                memcpy(pvd_root, b + 156, 34);
                iso->blocks = le32(b + 80);
                bytes_name(UDF_ISO_CS_AUTO, b + 40, 32, iso->label, sizeof(iso->label));
                for (int j = (int)strlen(iso->label) - 1; j >= 0 && iso->label[j] == ' '; j--)
                    iso->label[j] = 0;
            } else if (b[0] == 2 && b[88] == '%' && b[89] == '/' && (b[90] == '@' || b[90] == 'C' || b[90] == 'E')) {
                svd = true;
                memcpy(svd_root, b + 156, 34);
                ucs2_name(b + 40, 32, iso->label, sizeof(iso->label));
                for (int j = (int)strlen(iso->label) - 1; j >= 0 && iso->label[j] == ' '; j--)
                    iso->label[j] = 0;
            }
        }
    }
    if (!pvd) {
        err = -EINVAL;                                  /* not ISO 9660 */
        goto fail;
    }
    /* Rock Ridge: a SUSP "SP" entry in the root's "." (read first, it decides over Joliet) */
    uint32_t root = le32(pvd_root + 2), root_len = le32(pvd_root + 10);
    if (read_blocks(iso, root, 1, b) == 0 && b[0] >= 34) {
        unsigned nl = b[32], su = 33 + nl + !(nl & 1);
        if (b[0] >= su + 7 && b[su] == 'S' && b[su + 1] == 'P' && b[su + 4] == 0xBE && b[su + 5] == 0xEF) {
            iso->rock = true;
            iso->susp_skip = b[su + 6];
        }
    }
    if (!iso->rock && svd) {
        iso->joliet = true;
        root = le32(svd_root + 2);
        root_len = le32(svd_root + 10);
    }
    snprintf(iso->kind, sizeof(iso->kind), "ISO 9660%s", iso->rock ? ", Rock Ridge" : iso->joliet ? ", Joliet" : "");
    unsigned idx;
    bool made;
    if ((err = node_of(iso, (uint64_t)root << 1 | 1, &idx, &made)) ||
        (err = add_extent(&iso->nodes[idx], root, root_len)))
        goto fail;
    iso->nodes[idx].mode = S_IFDIR | 0555;
    iso->nodes[idx].mtime = date7(pvd_root + 18);
    free(b);
    *out = iso;
    return 0;
fail:
    free(b);
    udf_iso_unmount(iso);
    return err;
}

void udf_iso_unmount(udf_iso_t *iso)
{
    if (!iso)
        return;
    udf_dev_close(&iso->dev);
    for (unsigned i = 0; i < iso->n; i++) {
        free(iso->nodes[i].ext);
        free(iso->nodes[i].link);
    }
    free(iso->nodes);
    free(iso->hash);
    free(iso);
}

void udf_iso_set_charset(udf_iso_t *iso, int charset) { iso->charset = charset; }
const char *udf_iso_kind(const udf_iso_t *iso) { return iso->kind; }
const char *udf_iso_label(const udf_iso_t *iso) { return iso->label; }
uint64_t udf_iso_blocks(const udf_iso_t *iso) { return iso->blocks; }

static node_t *node(udf_iso_t *iso, uint64_t ino)
{
    return ino >= 1 && ino <= iso->n ? &iso->nodes[ino - 1] : NULL;
}

int udf_iso_getattr(udf_iso_t *iso, uint64_t ino, udf_iso_entry_t *e)
{
    node_t *nd = node(iso, ino);
    if (!nd)
        return -ENOENT;
    e->ino = ino;
    e->mode = nd->mode;
    e->size = S_ISDIR(nd->mode) ? 0 : nd->link ? strlen(nd->link) : nd->size;
    e->mtime = nd->mtime;
    e->name[0] = 0;
    return 0;
}

int udf_iso_readdir(udf_iso_t *iso, uint64_t ino, udf_iso_fill_t fill, void *ctx)
{
    if (!node(iso, ino))
        return -ENOENT;
    return walk(iso, (unsigned)(ino - 1), NULL, fill, ctx, NULL);
}

int udf_iso_lookup(udf_iso_t *iso, uint64_t parent, const char *name, udf_iso_entry_t *e)
{
    if (!node(iso, parent))
        return -ENOENT;
    return walk(iso, (unsigned)(parent - 1), name, NULL, NULL, e);
}

int udf_iso_readlink(udf_iso_t *iso, uint64_t ino, char *buf, size_t size)
{
    node_t *nd = node(iso, ino);
    if (!nd)
        return -ENOENT;
    if (!nd->link)
        return -EINVAL;
    snprintf(buf, size, "%s", nd->link);
    return 0;
}

ssize_t udf_iso_read(udf_iso_t *iso, uint64_t ino, void *buf, size_t size, uint64_t off)
{
    node_t *nd = node(iso, ino);
    if (!nd)
        return -ENOENT;
    if (S_ISDIR(nd->mode))
        return -EISDIR;
    uint8_t *out = buf, *bounce = NULL;
    size_t done = 0;
    uint64_t base = 0;                                  /* the file offset where this extent starts */
    for (unsigned i = 0; i < nd->next && done < size; base += nd->ext[i].len, i++) {
        extent_t *x = &nd->ext[i];
        while (done < size && off + done < base + x->len) {
            uint64_t rel = off + done - base;
            uint64_t blk = x->lba + rel / SECT;
            unsigned in = (unsigned)(rel % SECT);
            size_t want = size - done;
            if (want > base + x->len - (off + done))
                want = (size_t)(base + x->len - (off + done));
            if (in == 0 && want >= SECT) {              /* whole blocks: straight into the caller's buffer */
                uint32_t n = (uint32_t)(want / SECT);
                if (n > 256)
                    n = 256;
                int err = read_blocks(iso, blk, n, out + done);
                if (err) {
                    free(bounce);
                    return done ? (ssize_t)done : err;
                }
                done += (size_t)n * SECT;
            } else {
                if (!bounce && !(bounce = malloc(SECT)))
                    return done ? (ssize_t)done : -ENOMEM;
                int err = read_blocks(iso, blk, 1, bounce);
                if (err) {
                    free(bounce);
                    return done ? (ssize_t)done : err;
                }
                size_t n = SECT - in < want ? SECT - in : want;
                memcpy(out + done, bounce + in, n);
                done += n;
            }
        }
    }
    free(bounce);
    return (ssize_t)done;
}
