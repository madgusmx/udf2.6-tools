/*
 * udf_iso.h - ISO 9660 read only: the file system of most pressed CDs and
 * DVDs and of discs written by other programs, with Joliet (Windows) and
 * Rock Ridge (Unix) names, files of several extents (over 4 GB) and the last
 * session of a multisession disc. On the device layer (udf_dev.h): an
 * optical drive, a disk or an image file.
 *
 * Inode numbers: 1 is the root; the others are given as entries are seen
 * and stay valid until unmount. Functions return 0 (or a byte count) on
 * success and -errno on failure.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */
#ifndef UDF_ISO_H
#define UDF_ISO_H

#include <stdint.h>
#include <sys/types.h>

#define UDF_ISO_ROOT_INO 1
#define UDF_ISO_NAME_MAX 1024

typedef struct udf_iso udf_iso_t;

typedef struct udf_iso_entry {
    uint64_t ino;
    uint32_t mode;              /* S_IFDIR or S_IFREG (S_IFLNK with Rock Ridge), permissions */
    uint64_t size;
    int64_t  mtime;             /* seconds since 1970, UTC */
    char     name[UDF_ISO_NAME_MAX];
} udf_iso_entry_t;

/* return non-zero to stop */
typedef int (*udf_iso_fill_t)(void *ctx, const udf_iso_entry_t *e);

/* What the bytes of a Rock Ridge or plain name are (Joliet is always UTF-16):
 * AUTO takes a name that is valid UTF-8 as UTF-8, any other as Windows-1252
 * (a superset of ISO-8859-1, what older systems wrote). */
enum {
    UDF_ISO_CS_AUTO, UDF_ISO_CS_UTF8, UDF_ISO_CS_UTF16BE, UDF_ISO_CS_UTF16LE, UDF_ISO_CS_CP1252,
    UDF_ISO_CS_ISO8859_1, UDF_ISO_CS_ISO8859_15, UDF_ISO_CS_CP437, UDF_ISO_CS_CP850,
};

int     udf_iso_mount(const char *path, udf_iso_t **out);
void    udf_iso_set_charset(udf_iso_t *iso, int charset);   /* from the next listing on */
void    udf_iso_unmount(udf_iso_t *iso);
/* "ISO 9660", "ISO 9660, Joliet" or "ISO 9660, Rock Ridge" */
const char *udf_iso_kind(const udf_iso_t *iso);
const char *udf_iso_label(const udf_iso_t *iso);
uint64_t udf_iso_blocks(const udf_iso_t *iso);   /* of 2048 bytes */
int     udf_iso_getattr(udf_iso_t *iso, uint64_t ino, udf_iso_entry_t *e);
int     udf_iso_readdir(udf_iso_t *iso, uint64_t ino, udf_iso_fill_t fill, void *ctx);
int     udf_iso_lookup(udf_iso_t *iso, uint64_t parent, const char *name, udf_iso_entry_t *e);
int     udf_iso_readlink(udf_iso_t *iso, uint64_t ino, char *buf, size_t size);   /* -EINVAL: not a link */
ssize_t udf_iso_read(udf_iso_t *iso, uint64_t ino, void *buf, size_t size, uint64_t off);

#endif
