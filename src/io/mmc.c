/*
 * mmc.c - SCSI MultiMedia Commands for optical drives (see include/udf_mmc.h)
 *
 * Written from the MMC-6 specification.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stddef.h>     /* (sg.h uses size_t, and before glibc 2.14 does not say from where) */
#include <scsi/sg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#endif
#if !defined(_WIN32) && !defined(__DJGPP__)
#include <linux/cdrom.h>
#endif

#include "udf_mmc.h"
#ifdef UDF_USBHOST
#include "udf_usbhost.h"
#endif

#define MMC_TIMEOUT 30000       /* ms, informational commands */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

#ifdef __DJGPP__          /* MS-DOS: the drives of src/dos, through the callback */
int udf_mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                size_t len, unsigned timeout_ms, uint8_t sense[3])
{
    if (udf_usbhost_fd(fd))
        return udf_usbhost_cmd(cdb, cdb_len, dir, buf, len, timeout_ms, sense);
    return -ENOTTY;             /* an image */
}
#elif !defined(_WIN32)    /* Windows: SPTI, in src/win/spti.c */
/* Linux 2.4: SG_IO is for /dev/sgN only; what a drive's own node takes is the
 * CDROM_SEND_PACKET of the cdrom layer (IDE and SCSI drives alike). */
static int packet_cmd_once(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                           unsigned timeout_ms, uint8_t sense[3]);

/* The offset of the 16-bit allocation length in the CDB of the read
 * commands whose answer has a length of its own; 0 for the others. */
static unsigned alloc_at(uint8_t op)
{
    switch (op) {
    case 0x23: case 0x43: case 0x46: case 0x4A: case 0x51: case 0x52: return 7;
    case 0xAD: return 8;
    default: return 0;
    }
}

/* Linux 2.4's usb-storage takes an answer shorter than the allocation length
 * for a failed command: it fetches the sense, which says nothing wrong (key
 * 0), the SCSI layer still marks it, and sr returns EIO and no data ("CDROM
 * (ioctl) error ... sense key None"). A BD in any drive answers short, and
 * any disc in some slim drives (the track information of a BD-R in one BD
 * writer: 40 bytes of the 48 asked for). Nor does the answer's own length tell
 * the real one: asked for less, that drive puts there what was asked for.
 * So the command goes again with the largest allocation length that the
 * drive fills: that is its whole answer. The length found is tried first
 * the next time (with one more byte, to be sure it is not cut). */
static int fitted_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, void *buf, size_t len, unsigned timeout_ms,
                      uint8_t sense[3])
{
    static unsigned last[256];  /* by opcode: the length found the last time */
    unsigned at = alloc_at(cdb[0]);
    uint8_t c[16];
    if (!at || cdb_len > sizeof(c) || len > 0xFFFF || len < 2)
        return -EIO;
    memcpy(c, cdb, cdb_len);
#define TRY(n) (c[at] = (uint8_t)((n) >> 8), c[at + 1] = (uint8_t)(n), \
                packet_cmd_once(fd, c, cdb_len, 1, buf, (n), timeout_ms, sense) == 0)
    unsigned lo = 0, hi = (unsigned)len;        /* lo: filled (0: none yet); hi: not filled */
    unsigned g = last[cdb[0]];
    if (g >= 2 && g < len && TRY(g)) {
        lo = g;
        if (TRY(g + 1))
            lo = g + 1;
        else
            hi = g + 1;
    }
    if (!lo) {
        if (!TRY(2u))
            return -EIO;                        /* not a short answer: a real failure */
        lo = 2;
    }
    while (hi - lo > 1) {
        unsigned mid = lo + (hi - lo) / 2;
        if (TRY(mid))
            lo = mid;
        else
            hi = mid;
    }
    if (!TRY(lo))                               /* (the buffer holds the last that was filled: again) */
        return -EIO;
#undef TRY
    last[cdb[0]] = lo;
    memset((uint8_t *)buf + lo, 0, len - lo);
    return 0;
}

static int packet_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len, unsigned timeout_ms,
                      uint8_t sense[3])
{
    uint8_t sk[3] = { 0 };
    int r = packet_cmd_once(fd, cdb, cdb_len, dir, buf, len, timeout_ms, sense ? sense : sk);
    const uint8_t *k = sense ? sense : sk;
    if (r == -EIO && dir == 1 && buf && alloc_at(cdb[0]) && k[0] == 0 && k[1] == 0 && k[2] == 0)
        return fitted_cmd(fd, cdb, cdb_len, buf, len, timeout_ms, sense);
    return r;
}

static int packet_cmd_once(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                           unsigned timeout_ms, uint8_t sense[3])
{
    union { struct request_sense rs; uint8_t b[64]; } sb;
    struct cdrom_generic_command c;

    memset(&c, 0, sizeof(c));
    memset(&sb, 0, sizeof(sb));
    if (cdb_len > sizeof(c.cmd))
        return -ENOTTY;
    memcpy(c.cmd, cdb, cdb_len);
    c.buffer = buf;
    c.buflen = (unsigned)len;
    c.data_direction = dir == 1 ? CGC_DATA_READ : dir == 2 ? CGC_DATA_WRITE : CGC_DATA_NONE;
    c.sense = &sb.rs;
    c.quiet = 1;
    c.timeout = (int)((uint64_t)timeout_ms * sysconf(_SC_CLK_TCK) / 1000);
    if (ioctl(fd, CDROM_SEND_PACKET, &c) >= 0)
        return 0;
    if (errno != EIO && errno != EINVAL && errno != ENOMEDIUM && errno != EBUSY)
        return -errno;
    if (sense) {
        sense[0] = sb.b[2] & 0x0F; sense[1] = sb.b[12]; sense[2] = sb.b[13];
    }
    return -EIO;
}

#ifdef __linux__
/*
 * Linux 2.2 and 2.0 know neither SG_IO nor CDROM_SEND_PACKET: a command
 * reaches a drive only through its /dev/sgN, in the sg driver's first
 * interface (as cdrecord did): write() a struct sg_header, the command and
 * the data to send; read() the header back with the data that came. The
 * sg node of a /dev/scdN is the one with its host, channel, id and lun.
 */
#ifndef SCSI_IOCTL_GET_IDLUN
#define SCSI_IOCTL_GET_IDLUN 0x5382
#endif
#ifndef SCSI_IOCTL_GET_BUS_NUMBER
#define SCSI_IOCTL_GET_BUS_NUMBER 0x5386
#endif
#ifndef SG_SET_RESERVED_SIZE
#define SG_SET_RESERVED_SIZE 0x2275
#endif

static int old_linux(void)
{
    static int old = -1;
    struct utsname u;
    if (old < 0)
        old = uname(&u) == 0 && u.release[0] == '2' && u.release[1] == '.' &&
              (u.release[2] == '0' || u.release[2] == '1' || u.release[2] == '2') && u.release[3] == '.';
    return old;
}

/* the sg node of the drive open as FD (FD itself if it is one), -1: none */
static int sg_of(int fd)
{
    static int of_fd = -1, sg = -1;
    static dev_t of_rdev;
    struct stat st;
    int idlun[2], bus = -1, my[2], mybus = -1;
    char name[32];

    if (fstat(fd, &st) || (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode)))
        return -1;
    if (S_ISCHR(st.st_mode) && major(st.st_rdev) == 21)
        return fd;
    if (fd == of_fd && st.st_rdev == of_rdev && sg >= 0)
        return sg;
    if (sg >= 0)
        close(sg);
    sg = -1;
    if (ioctl(fd, SCSI_IOCTL_GET_IDLUN, my) < 0)
        return -1;                      /* not a drive of the SCSI layer (an IDE drive without ide-scsi) */
    ioctl(fd, SCSI_IOCTL_GET_BUS_NUMBER, &mybus);
    for (int i = 0; i < 64 && sg < 0; i++) {
        if (i < 32)
            snprintf(name, sizeof(name), "/dev/sg%d", i);
        else
            snprintf(name, sizeof(name), "/dev/sg%c", 'a' + (i - 32));      /* (the names of 2.0) */
        int s = open(name, O_RDWR | O_CLOEXEC);
        if (s < 0)
            continue;
        if (ioctl(s, SCSI_IOCTL_GET_IDLUN, idlun) == 0 && idlun[0] == my[0] &&
            (ioctl(s, SCSI_IOCTL_GET_BUS_NUMBER, &bus) < 0 || bus == mybus))
            sg = s;
        else
            close(s);
    }
    if (sg < 0) {
        static int said;
        if (!said++)
            fprintf(stderr, "udf: no /dev/sgN for this drive: the sg driver is needed (modprobe sg)\n");
        return -1;
    }
    int big = 65536;
    ioctl(sg, SG_SET_RESERVED_SIZE, &big);      /* (32 KB by default; 2.0 knows no such call) */
    of_fd = fd;
    of_rdev = st.st_rdev;
    return sg;
}

static int sg_v2_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                     unsigned timeout_ms, uint8_t sense[3])
{
    static int last_timeout = -1, pack;
    int sg = sg_of(fd);
    struct sg_header h;
    size_t out = dir == 2 ? len : 0, in = dir == 1 ? len : 0;
    uint8_t *b;

    if (sg < 0)
        return -ENOTTY;
    if (cdb_len > 16 || !(b = malloc(sizeof(h) + 16 + (out > in ? out : in))))
        return -ENOMEM;
    int t = (int)((uint64_t)timeout_ms * sysconf(_SC_CLK_TCK) / 1000);
    if (t != last_timeout && ioctl(sg, SG_SET_TIMEOUT, &t) == 0)
        last_timeout = t;
    memset(&h, 0, sizeof(h));
    h.reply_len = (int)(sizeof(h) + in);
    h.pack_id = pack++;
    h.twelve_byte = cdb_len == 12 && cdb[0] >= 0xC0;    /* (groups 6 and 7 have no length of their own) */
    memcpy(b, &h, sizeof(h));
    memcpy(b + sizeof(h), cdb, cdb_len);
    if (out)
        memcpy(b + sizeof(h) + cdb_len, buf, out);
    int err = 0;
    if (write(sg, b, sizeof(h) + cdb_len + out) < 0 || read(sg, b, sizeof(h) + in) < 0)
        err = errno == ENOMEM || errno == EINVAL || errno == E2BIG ? -EINVAL : -EIO;   /* -EINVAL: too big, smaller */
    memcpy(&h, b, sizeof(h));
    if (!err && in)
        memcpy(buf, b + sizeof(h), in);
    free(b);
    if (err)
        return err;
    if ((h.sense_buffer[0] & 0x70) == 0x70) {                   /* (2.0 says nothing else of a check condition) */
        if (sense) {
            sense[0] = h.sense_buffer[2] & 0x0F; sense[1] = h.sense_buffer[12]; sense[2] = h.sense_buffer[13];
        }
        return -EIO;
    }
    if (h.result || h.target_status || h.host_status) {
        if (sense)
            sense[0] = sense[1] = sense[2] = 0;
        return h.host_status == 0x01 || h.host_status == 0x04 ? -ENODEV : -EIO;
    }
    return 0;
}
#endif

static int mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                   size_t len, unsigned timeout_ms, uint8_t sense[3]);

/* UDF_MMC_TRACE=1: every command and its outcome, to stderr (what loops, what a drive refuses) */
int udf_mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                size_t len, unsigned timeout_ms, uint8_t sense[3])
{
    static int trace = -1;
    uint8_t sk[3] = { 0 };
    if (trace < 0)
        trace = getenv("UDF_MMC_TRACE") != NULL;
    if (trace) {                /* (the command first: one that never comes back is seen too) */
        fprintf(stderr, "mmc:");
        for (unsigned i = 0; i < cdb_len; i++)
            fprintf(stderr, " %02X", cdb[i]);
        fprintf(stderr, "  len %u", (unsigned)len);
    }
    int r = mmc_cmd(fd, cdb, cdb_len, dir, buf, len, timeout_ms, trace && !sense ? sk : sense);
    if (trace) {
        const uint8_t *k = sense ? sense : sk;
        fprintf(stderr, " -> %d", r);
        if (r)
            fprintf(stderr, " sense %02X/%02X/%02X", k[0], k[1], k[2]);
        if (dir == 1 && buf && len >= 4 && !r) {
            const uint8_t *b = buf;
            fprintf(stderr, "  [%02X %02X %02X %02X ...]", b[0], b[1], b[2], b[3]);
        }
        fprintf(stderr, "\n");
    }
    return r;
}

static int mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                   size_t len, unsigned timeout_ms, uint8_t sense[3])
{
    uint8_t sb[32];
    sg_io_hdr_t io;

#ifdef UDF_USBHOST
    if (udf_usbhost_fd(fd))
        return udf_usbhost_cmd(cdb, cdb_len, dir, buf, len, timeout_ms, sense);
#endif
#ifdef __linux__
    if (old_linux())
        return sg_v2_cmd(fd, cdb, cdb_len, dir, buf, len, timeout_ms, sense);
#endif
    memset(&io, 0, sizeof(io));
    memset(sb, 0, sizeof(sb));
    io.interface_id = 'S';
    io.cmd_len = (unsigned char)cdb_len;
    io.cmdp = (unsigned char *)cdb;
    io.dxfer_direction = dir == 1 ? SG_DXFER_FROM_DEV : dir == 2 ? SG_DXFER_TO_DEV : SG_DXFER_NONE;
    io.dxferp = buf;
    io.dxfer_len = (unsigned)len;
    io.sbp = sb;
    io.mx_sb_len = sizeof(sb);
    io.timeout = timeout_ms;

    if (ioctl(fd, SG_IO, &io) < 0) {
        int err = errno;
        if (err == ENOTTY || err == EINVAL || err == ENOSYS) {
            int r = packet_cmd(fd, cdb, cdb_len, dir, buf, len, timeout_ms, sense);
            return r == -ENOTTY || r == -ENOSYS ? -err : r;
        }
        return -err;
    }
    if ((io.info & SG_INFO_OK_MASK) == SG_INFO_OK)
        return 0;
    /* the host lost the device (a USB drive unplugged): DID_NO_CONNECT,
     * DID_BAD_TARGET, DID_TRANSPORT_FAILFAST */
    if (io.host_status == 0x01 || io.host_status == 0x04 || io.host_status == 0x0F)
        return -ENODEV;
    if (sense) {
        /* fixed format (70h/71h) or descriptor format (72h/73h) */
        if ((sb[0] & 0x7E) == 0x72) {
            sense[0] = sb[1] & 0x0F; sense[1] = sb[2]; sense[2] = sb[3];
        } else {
            sense[0] = sb[2] & 0x0F; sense[1] = sb[12]; sense[2] = sb[13];
        }
    }
    return -EIO;
}
#endif

const char *udf_mmc_profile_name(uint16_t p)
{
    switch (p) {
    case MMC_PROF_NONE:         return "no medium";
    case MMC_PROF_CD_ROM:       return "CD-ROM";
    case MMC_PROF_CD_R:         return "CD-R";
    case MMC_PROF_CD_RW:        return "CD-RW";
    case MMC_PROF_DVD_ROM:      return "DVD-ROM";
    case MMC_PROF_DVD_R:        return "DVD-R";
    case MMC_PROF_DVD_RAM:      return "DVD-RAM";
    case MMC_PROF_DVD_RW_RO:    return "DVD-RW (restricted overwrite)";
    case MMC_PROF_DVD_RW_SEQ:   return "DVD-RW (sequential)";
    case MMC_PROF_DVD_R_DL:     return "DVD-R DL";
    case MMC_PROF_DVD_PLUS_RW:  return "DVD+RW";
    case MMC_PROF_DVD_PLUS_R:   return "DVD+R";
    case MMC_PROF_DVD_PLUS_R_DL: return "DVD+R DL";
    case MMC_PROF_BD_ROM:       return "BD-ROM";
    case MMC_PROF_BD_R_SRM:     return "BD-R (SRM)";
    case MMC_PROF_BD_R_RRM:     return "BD-R (RRM)";
    case MMC_PROF_BD_RE:        return "BD-RE";
    default:                    return "unknown";
    }
}

/* Printable bytes of P[0..LEN), spaces and NULs at the end trimmed, appended to OUT. */
static void id_text(char *out, size_t n, const uint8_t *p, size_t len)
{
    while (len && (p[len - 1] == ' ' || p[len - 1] == 0))
        len--;
    size_t o = strlen(out);
    for (size_t i = 0; i < len && o + 1 < n; i++)
        out[o++] = p[i] >= 0x20 && p[i] < 0x7F ? (char)p[i] : '.';
    out[o] = 0;
}

void udf_mmc_media_id(int fd, uint16_t profile, char *out, size_t n)
{
    uint8_t r[4100];
    out[0] = 0;
    if (n < 2)
        return;
    memset(r, 0, sizeof(r));
    if (profile >= MMC_PROF_BD_ROM && profile <= MMC_PROF_BD_RE) {
        /* READ DISC STRUCTURE, BD, disc information: the first DI unit holds the
         * disc manufacturer ID (6 bytes at 100) and the media type ID (3 at 106) */
        uint8_t cdb[12] = { 0xAD, 0x01, 0, 0, 0, 0, 0, 0x00, 0x10, 0x04, 0, 0 };
        if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL) || r[4] != 'D' || r[5] != 'I')
            return;
        id_text(out, n, r + 4 + 100, 6);
        if (strlen(out) + 1 < n)
            strcat(out, " ");
        id_text(out, n, r + 4 + 106, 3);
    } else if (profile == MMC_PROF_DVD_PLUS_RW || profile == MMC_PROF_DVD_PLUS_R ||
               profile == MMC_PROF_DVD_PLUS_R_DL) {
        /* READ DVD STRUCTURE, ADIP information: manufacturer (8 bytes at 19), media type (3 at 27) */
        uint8_t cdb[12] = { 0xAD, 0, 0, 0, 0, 0, 0, 0x11, 0x01, 0x04, 0, 0 };
        if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 260, MMC_TIMEOUT, NULL))
            return;
        id_text(out, n, r + 4 + 19, 8);
        if (strlen(out) + 1 < n)
            strcat(out, "/");
        id_text(out, n, r + 4 + 27, 3);
    } else if (profile == MMC_PROF_DVD_R || profile == MMC_PROF_DVD_R_DL || profile == MMC_PROF_DVD_RW_RO ||
               profile == MMC_PROF_DVD_RW_SEQ) {
        /* READ DVD STRUCTURE, pre-pit information: the manufacturer ID in two parts */
        uint8_t cdb[12] = { 0xAD, 0, 0, 0, 0, 0, 0, 0x0E, 0x01, 0x04, 0, 0 };
        if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 260, MMC_TIMEOUT, NULL))
            return;
        id_text(out, n, r + 21, 6);
        id_text(out, n, r + 29, 6);
    } else if (profile == MMC_PROF_CD_R || profile == MMC_PROF_CD_RW) {
        /* READ TOC/PMA/ATIP, ATIP: the start of the lead-in names the disc's maker */
        uint8_t cdb[10] = { 0x43, 0x02, 0x04, 0, 0, 0, 0, 0, 28, 0 };
        if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 28, MMC_TIMEOUT, NULL) || (r[0] << 8 | r[1]) < 10)
            return;
        snprintf(out, n, "ATIP %02u:%02u:%02u", r[8], r[9], r[10]);
    }
}

void udf_mmc_drive_name(int fd, char *out, size_t n)
{
    static const struct { uint8_t at, len; } f[3] = { { 8, 8 }, { 16, 16 }, { 32, 4 } };
    uint8_t cdb[6] = { 0x12, 0, 0, 0, 36, 0 }, r[36];
    size_t o = 0;
    memset(r, 0, sizeof(r));
    out[0] = 0;
    if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL))
        return;
    for (int i = 0; i < 3; i++)
        for (unsigned k = 0; k < f[i].len; k++) {
            uint8_t c = r[f[i].at + k];
            bool blank = c <= ' ' || c > '~';
            if (blank || !k) {                      /* one space between words, none at the ends */
                if (o && out[o - 1] != ' ' && o + 1 < n)
                    out[o++] = ' ';
            }
            if (!blank && o + 1 < n)
                out[o++] = (char)c;
        }
    while (o && out[o - 1] == ' ')
        o--;
    out[o] = 0;
}

/* GET CONFIGURATION, one feature (RT = 2): is it current? */
static bool feature_current(int fd, uint16_t feature)
{
    uint8_t cdb[10] = { 0x46, 0x02, (uint8_t)(feature >> 8), (uint8_t)feature, 0, 0, 0, 0, 16, 0 };
    uint8_t r[16];
    memset(r, 0, sizeof(r));
    if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL))
        return false;
    if (be32(r) < 4 + 4)                        /* header only: not supported */
        return false;
    return be16(r + 8) == feature && (r[10] & 1);
}

int udf_mmc_probe(int fd, udf_mmc_info_t *in)
{
    uint8_t r[64];
    int err;

    memset(in, 0, sizeof(*in));

    /* current profile */
    {
        uint8_t cdb[10] = { 0x46, 0x01, 0, 0, 0, 0, 0, 0, 8, 0 };
        memset(r, 0, 8);
        if ((err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 8, MMC_TIMEOUT, NULL)))
            return err;                         /* not an MMC drive */
        in->profile = be16(r + 6);
    }
    in->random_writable = feature_current(fd, 0x0020);
    in->restricted_ovw = feature_current(fd, 0x002C);

    /* READ DISC INFORMATION */
    {
        uint8_t cdb[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
        memset(r, 0, 34);
        if (!udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 34, MMC_TIMEOUT, NULL)) {
            in->erasable = r[2] & 0x10;
            in->last_session_state = (r[2] >> 2) & 3;
            in->disc_status = r[2] & 3;
            in->bg_format_status = r[7] & 3;
            in->sessions = (uint16_t)(r[4] | r[9] << 8);
            in->track = (uint16_t)(r[6] | r[11] << 8);       /* last track in the last session */
            if (r[21] || r[22] || r[23]) {                  /* last possible lead-out start, MSF */
                uint32_t l = ((uint32_t)r[21] * 60 + r[22]) * 75 + r[23];
                in->cd_leadout = l > 150 ? l - 150 : 0;
            }
        }
    }
    /* write-once media append to their last (open) track; others use track 1 */
    bool wo = in->profile == MMC_PROF_DVD_R || in->profile == MMC_PROF_DVD_R_DL ||
              in->profile == MMC_PROF_DVD_PLUS_R || in->profile == MMC_PROF_DVD_PLUS_R_DL ||
              in->profile == MMC_PROF_BD_R_SRM || in->profile == MMC_PROF_CD_R ||
              in->profile == MMC_PROF_CD_RW;
    if (!wo || in->track == 0)
        in->track = 1;

    /* READ TRACK INFORMATION */
    {
        uint8_t cdb[10] = { 0x52, 0x01, 0, 0, (uint8_t)(in->track >> 8), (uint8_t)in->track, 0, 0, 48, 0 };
        memset(r, 0, 48);
        if (!udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 48, MMC_TIMEOUT, NULL)) {
            in->packet = r[6] & 0x20;
            in->fixed_packet = r[6] & 0x10;
            in->nwa_valid = r[7] & 0x01;
            in->track_start = be32(r + 8);
            in->next_writable = be32(r + 12);
            in->free_blocks = be32(r + 16);
            in->packet_size = in->fixed_packet ? be32(r + 20) : 0;
            in->track_size = be32(r + 24);
        }
    }

    /* READ CAPACITY (10) */
    {
        uint8_t cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        memset(r, 0, 8);
        if (!udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 8, MMC_TIMEOUT, NULL) && be32(r) != 0)
            in->capacity = be32(r) + 1;
    }
    /* Nothing is readable past the last track that holds something. A drive
     * that adds the start of the last session twice (Samsung SE-506CB, a CD
     * of several sessions) says otherwise: the VAT was looked for where the
     * disc has nothing. */
    if (wo && in->track_size) {
        bool empty = in->nwa_valid && in->next_writable == in->track_start;
        bool cd = in->profile == MMC_PROF_CD_R || in->profile == MMC_PROF_CD_RW;
        if (empty && in->track > 1 && in->capacity > in->track_start) {
            uint8_t cdb[10] = { 0x52, 0x01, 0, 0, (uint8_t)((in->track - 1) >> 8), (uint8_t)(in->track - 1), 0, 0, 48, 0 };
            memset(r, 0, 48);
            if (!udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, 48, MMC_TIMEOUT, NULL) && be32(r + 24))
                in->capacity = be32(r + 8) + be32(r + 24);
        } else if (cd && !in->nwa_valid && in->disc_status == 2 && in->track_start &&
                   in->capacity > in->track_start + in->track_size)
            in->capacity = in->track_start + in->track_size;
        /* A DVD or BD whose first session is still open: READ CAPACITY gives
         * 0 (a BD writer with such a BD-R), what is written goes up to the
         * next writable address. (Not a CD: there the run-out comes first.) */
        if (!cd && !empty && in->nwa_valid && in->capacity < in->next_writable)
            in->capacity = in->next_writable;
    }

    /* READ FORMAT CAPACITIES: the current/maximum capacity descriptor, and
     * the formats offered */
    {
        uint8_t f[252];
        uint8_t cdb[10] = { 0x23, 0, 0, 0, 0, 0, 0, sizeof(f) >> 8, sizeof(f) & 0xFF, 0 };
        memset(f, 0, sizeof(f));
        if (!udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, f, sizeof(f), MMC_TIMEOUT, NULL) && f[3] >= 8) {
            in->formatted_blocks = be32(f + 4);
            in->formatted_type = f[8] & 3;
            for (unsigned i = 12; i + 8 <= 4u + f[3] && i + 8 <= sizeof(f); i += 8)
                if (f[i + 4] >> 2 == 0x13)
                    in->quick_grow = true;
                else if (f[i + 4] >> 2 == 0x10 && be32(f + i) > in->full_blocks)
                    in->full_blocks = be32(f + i);
                else if (f[i + 4] >> 2 == 0x31 && be32(f + i) > in->nospare_blocks)
                    in->nospare_blocks = be32(f + i);
        }
        if (in->profile == MMC_PROF_BD_RE && in->formatted_type == 2 && in->nospare_blocks &&
            in->formatted_blocks < in->nospare_blocks)
            in->spare_areas = true;
        /* a fully formatted DVD-RW reads over its whole size; a quick
         * formatted one only up to what was written */
        if (in->profile == MMC_PROF_DVD_RW_RO && in->disc_status == 2 && in->full_blocks &&
            in->capacity >= in->full_blocks)
            in->fully_formatted = true;
    }

    /* what can be written in place, and in which unit */
    in->writable = false;
    in->align_base = 0;
    switch (in->profile) {
    case MMC_PROF_BD_RE:
        in->write_unit = 32;                    /* one 64 KiB cluster */
        if (in->formatted_type == 2)
            in->writable = true;
        else
            in->why_not = "BD-RE is not formatted (format it quickly, e.g. type 31h, no spare)";
        break;
    case MMC_PROF_DVD_PLUS_RW:
        in->write_unit = 16;                    /* one 32 KiB ECC block */
        if (in->bg_format_status != 0 || in->formatted_type == 2)
            in->writable = true;
        else
            in->why_not = "DVD+RW is not formatted";
        break;
    case MMC_PROF_DVD_RAM:
        in->write_unit = 16;
        in->writable = true;
        break;
    case MMC_PROF_DVD_RW_RO:
        in->write_unit = in->fixed_packet && in->packet_size ? in->packet_size : 16;
        in->align_base = in->track_start;
        in->writable = true;
        break;
    case MMC_PROF_DVD_RW_SEQ:
        in->write_unit = 16;
        in->why_not = "DVD-RW is in sequential mode (quick-format it to restricted overwrite)";
        break;
    case MMC_PROF_CD_RW:
        if (in->fixed_packet && in->packet_size && in->disc_status == 2) {
            /* formatted in fixed packets (FORMAT UNIT 10h): written in place */
            in->write_unit = in->packet_size;
            in->align_base = in->track_start;
            in->writable = true;
            break;
        }
        /* blank or appendable: written once, like a CD-R */
        /* fall through */
    case MMC_PROF_CD_R:
        in->write_once = true;
        in->write_unit = in->cd_packet = 32;
        in->align_base = in->track_start;
        if (in->disc_status == 2)
            in->why_not = in->profile == MMC_PROF_CD_RW
                ? "the CD-RW is closed (blank it: udf-drive --blank, or format it in packets: --format)"
                : "the disc is finalized (closed): nothing more can be written";
        else if (!in->nwa_valid || in->last_session_state == 2)
            in->why_not = "the disc has no open track to append to";
        else if (in->packet && !in->fixed_packet && in->next_writable > in->track_start)
            in->why_not = "the open track is written in variable packets (not by this driver)";
        else
            in->writable = true;
        break;
    case MMC_PROF_DVD_R:
    case MMC_PROF_DVD_R_DL:
    case MMC_PROF_DVD_PLUS_R:
    case MMC_PROF_DVD_PLUS_R_DL:
    case MMC_PROF_BD_R_SRM:
        /* write-once: appended at the next writable address of the open
         * track, in whole ECC blocks (DVD) or clusters (BD) */
        in->write_once = true;
        in->write_unit = in->profile == MMC_PROF_BD_R_SRM ? 32 : 16;
        if (in->disc_status == 2)
            in->why_not = "the disc is finalized (closed): nothing more can be written";
        else if (!in->nwa_valid || in->last_session_state == 2)
            in->why_not = "the disc has no open track to append to";
        else
            in->writable = true;
        break;
    case MMC_PROF_NONE:
        in->write_unit = 1;
        in->why_not = "no medium in the drive";
        break;
    default:
        in->write_unit = 1;
        in->why_not = "medium not supported for writing";
        break;
    }
    return 0;
}

void (*udf_mmc_on_wait)(int done);

/* REQUEST SENSE: the progress of a format or a blanking, in 1/65536 */
static int progress(int fd)
{
    uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 }, r[18];
    memset(r, 0, sizeof(r));
    if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL))
        return -1;
    /* fixed format, not ready or no sense, with the progress field valid */
    if ((r[0] & 0x7E) != 0x70 || ((r[2] & 0x0F) != 2 && (r[2] & 0x0F) != 0) || !(r[15] & 0x80))
        return -1;
    return r[16] << 8 | r[17];
}

int udf_mmc_wait_ready(int fd, unsigned max_s, uint8_t sense[3])
{
    uint8_t sk[3] = { 0 };
    unsigned nomedium = 0;
    for (unsigned i = 0; i <= max_s * 2; i++) {
        uint8_t cdb[6] = { 0x00, 0, 0, 0, 0, 0 };     /* TEST UNIT READY */
        int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 0, NULL, 0, MMC_TIMEOUT, sk);
        if (!err)
            return 0;
        if (udf_mmc_on_wait && err == -EIO)
            udf_mmc_on_wait(progress(fd));
        /* Some drives (a USB Slimtype ES1 formatting a DVD-RW) say "medium not
         * present" while they work, and the disc comes back when done; others
         * report a unit attention (medium changed, reset) as it reloads.
         * Tolerated, "no medium" for up to 3 minutes in a row. */
        if (err == -EIO && ((sk[0] == 2 && sk[1] == 0x3A && ++nomedium <= 360) ||
                            (sk[0] == 6 && (sk[1] == 0x28 || sk[1] == 0x29)))) {
            usleep(500000);
            continue;
        }
        if (!(err == -EIO && sk[0] == 2 && sk[1] == 0x3A))
            nomedium = 0;
        if (err != -EIO || sk[0] != 2 || sk[1] != 0x04) {
            if (sense)
                memcpy(sense, sk, 3);
            return err;
        }
        usleep(500000);                                 /* 02/04/xx: still working */
    }
    if (sense)
        memcpy(sense, sk, 3);
    return -ETIMEDOUT;
}

int udf_mmc_close_session(int fd, uint8_t sense[3])
{
    /* Immed: the drive returns at once and works in the background (without
     * it, the command may be aborted after a host timeout, leaving the
     * session "damaged" until the disc is reformatted) */
    uint8_t cdb[10] = { 0x5B, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 0, NULL, 0, MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 3600, sense);
}

int udf_mmc_quick_grow(int fd, uint8_t sense[3])
{
    /* as growisofs does: Immed, number of blocks 0, type 13h, ECC block 16 */
    uint8_t par[12] = { 0, 0x02, 0, 8, 0, 0, 0, 0, 0x13 << 2, 0, 0, 16 };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 3600, sense);
}

int udf_mmc_set_incremental(int fd, uint32_t packet, uint8_t sense[3])
{
    uint8_t m[8 + 64];
    uint8_t sns[10] = { 0x5A, 0x08, 0x05, 0, 0, 0, 0, 0, sizeof(m), 0 };    /* MODE SENSE(10), DBD */
    memset(m, 0, sizeof(m));
    int err = udf_mmc_cmd(fd, sns, sizeof(sns), 1, m, sizeof(m), MMC_TIMEOUT, sense);
    if (err)
        return err;
    unsigned bd = be16(m + 6), len = be16(m) + 2u;
    if (len > sizeof(m))
        len = sizeof(m);
    uint8_t *p = m + 8 + bd;
    if (8 + bd + 14 > len || (p[0] & 0x3F) != 0x05)
        return -EIO;
    unsigned plen = 2u + p[1];
    if (8 + bd + plen > len)
        return -EIO;
    p[0] &= 0x7F;                               /* PS is reserved in MODE SELECT */
    p[2] = (uint8_t)((p[2] & 0x80) | 0x40);     /* BUFE on, no test write, LS_V off, incremental */
    /* multi-session, fixed or variable packets, track mode 5 (data, incremental) */
    p[3] = (uint8_t)(0xC0 | (packet ? 0x20 : 0) | 5);
    p[4] = 8;                                   /* data block type: Mode 1, 2048 bytes */
    p[5] = 0;                                   /* link size */
    p[8] = 0;                                   /* session format: CD-ROM */
    p[10] = (uint8_t)(packet >> 24); p[11] = (uint8_t)(packet >> 16);
    p[12] = (uint8_t)(packet >> 8);  p[13] = (uint8_t)packet;     /* packet size */
    /* parameter list: an empty header, then the page */
    uint8_t out[8 + 64];
    memset(out, 0, 8);
    memcpy(out + 8, p, plen);
    unsigned olen = 8 + plen;
    uint8_t sel[10] = { 0x55, 0x10, 0, 0, 0, 0, 0, (uint8_t)(olen >> 8), (uint8_t)olen, 0 };   /* PF */
    return udf_mmc_cmd(fd, sel, sizeof(sel), 2, out, olen, MMC_TIMEOUT, sense);
}

int udf_mmc_blank(int fd, uint8_t sense[3])
{
    uint8_t cdb[12] = { 0xA1, 0x10 | 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };  /* Immed, minimal */
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 0, NULL, 0, MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 3600, sense);
}

int udf_mmc_format_packets(int fd, uint32_t packet, uint8_t sense[3])
{
    /* the number of blocks the drive offers for format 10h */
    uint8_t f[252];
    uint8_t rf[10] = { 0x23, 0, 0, 0, 0, 0, 0, sizeof(f) >> 8, sizeof(f) & 0xFF, 0 };
    memset(f, 0, sizeof(f));
    int err = udf_mmc_cmd(fd, rf, sizeof(rf), 1, f, sizeof(f), MMC_TIMEOUT, sense);
    if (err)
        return err;
    uint32_t blocks = 0;
    for (unsigned i = 12; i + 8 <= 4u + f[3] && i + 8 <= sizeof(f); i += 8)
        if (f[i + 4] >> 2 == 0x10)
            blocks = be32(f + i);
    if (!blocks)
        return -EOPNOTSUPP;
    uint8_t par[12] = { 0, 0x02, 0, 8,                        /* Immed */
                        (uint8_t)(blocks >> 24), (uint8_t)(blocks >> 16), (uint8_t)(blocks >> 8), (uint8_t)blocks,
                        0x10 << 2, (uint8_t)(packet >> 16), (uint8_t)(packet >> 8), (uint8_t)packet };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 7200, sense);
}

int udf_mmc_format_dvdrw_quick(int fd, uint8_t sense[3])
{
    /* MMC-5 6.5.4.2.10: Immed, number of blocks 0 (the drive chooses), type
     * 15h, type dependent parameter: the ECC block, 16 blocks */
    uint8_t par[12] = { 0, 0x02, 0, 8, 0, 0, 0, 0, 0x15 << 2, 0, 0, 16 };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 3600, sense);
}

int udf_mmc_format_dvdplusrw(int fd, uint8_t sense[3])
{
    /* as dvd+rw-format does: Immed, number of blocks all ones, type 26h; the
     * drive goes on formatting in the background and takes writes meanwhile,
     * so only the start is waited for */
    uint8_t par[12] = { 0, 0x02, 0, 8, 0xFF, 0xFF, 0xFF, 0xFF, 0x26 << 2, 0, 0, 0 };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    return err ? err : udf_mmc_wait_ready(fd, 300, sense);
}

int udf_mmc_format_bd_nospare(int fd, uint32_t *blocks, uint8_t sense[3])
{
    /* MMC-5 FORMAT UNIT, format type 31h: the largest size offered */
    uint8_t f[252];
    uint8_t rf[10] = { 0x23, 0, 0, 0, 0, 0, 0, sizeof(f) >> 8, sizeof(f) & 0xFF, 0 };
    memset(f, 0, sizeof(f));
    int err = udf_mmc_cmd(fd, rf, sizeof(rf), 1, f, sizeof(f), MMC_TIMEOUT, sense);
    if (err)
        return err;
    uint32_t n = 0;
    for (unsigned i = 12; i + 8 <= 4u + f[3] && i + 8 <= sizeof(f); i += 8)
        if (f[i + 4] >> 2 == 0x31 && be32(f + i) > n)
            n = be32(f + i);
    if (!n)
        return -EOPNOTSUPP;
    /* header: FOV (the flags are valid), Immed; descriptor: blocks, type
     * 31h with subtype 0 (no certification), block length 2048 */
    uint8_t par[12] = { 0, 0x80 | 0x02, 0, 8,
                        (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n,
                        0x31 << 2, 0x00, 0x08, 0x00 };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    if (!err)
        err = udf_mmc_wait_ready(fd, 7200, sense);
    if (!err && blocks)
        *blocks = n;
    return err;
}

int udf_mmc_format_full_certified(int fd, uint32_t *blocks, uint8_t sense[3])
{
    /* the size the drive offers for format type 00h (its default spare) */
    uint8_t f[252];
    uint8_t rf[10] = { 0x23, 0, 0, 0, 0, 0, 0, sizeof(f) >> 8, sizeof(f) & 0xFF, 0 };
    memset(f, 0, sizeof(f));
    int err = udf_mmc_cmd(fd, rf, sizeof(rf), 1, f, sizeof(f), MMC_TIMEOUT, sense);
    if (err)
        return err;
    uint32_t n = 0;
    for (unsigned i = 12; i + 8 <= 4u + f[3] && i + 8 <= sizeof(f); i += 8)
        if (f[i + 4] >> 2 == 0x00) {
            n = be32(f + i);
            break;
        }
    if (!n)
        return -EOPNOTSUPP;
    /* header: FOV (the flags are valid), DCRT off (certify), Immed;
     * descriptor: blocks, type 00h, block length 2048 */
    uint8_t par[12] = { 0, 0x80 | 0x02, 0, 8,
                        (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n,
                        0x00, 0x00, 0x08, 0x00 };
    uint8_t cdb[6] = { 0x04, 0x11, 0, 0, 0, 0 };
    err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, par, sizeof(par), MMC_TIMEOUT, sense);
    if (!err)
        err = udf_mmc_wait_ready(fd, 6 * 3600, sense);      /* certification: hours on a BD-RE */
    if (!err && blocks)
        *blocks = n;
    return err;
}

int udf_mmc_format_dvdplusrw_full(int fd, unsigned max_s, uint8_t sense[3])
{
    int err = udf_mmc_format_dvdplusrw(fd, sense);
    if (err)
        return err;
    /* the background format goes on: poll READ DISC INFORMATION until it
     * reports the format complete (status 3) */
    for (unsigned s = 0; s < max_s; s += 5) {
        uint8_t di[34] = { 0 };
        uint8_t rd[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, sizeof(di), 0 };
        if (!udf_mmc_cmd(fd, rd, sizeof(rd), 1, di, sizeof(di), MMC_TIMEOUT, NULL) && (di[7] & 3) == 3)
            return 0;
        if (udf_mmc_on_wait)
            udf_mmc_on_wait(progress(fd));
        sleep(5);
    }
    return -ETIMEDOUT;
}

int udf_mmc_close_track_session(int fd, uint16_t track, uint8_t sense[3])
{
    uint8_t ct[10] = { 0x5B, 0x01, 0x01, 0, (uint8_t)(track >> 8), (uint8_t)track, 0, 0, 0, 0 };
    int err = udf_mmc_cmd(fd, ct, sizeof(ct), 0, NULL, 0, MMC_TIMEOUT, sense);
    if (!err)
        err = udf_mmc_wait_ready(fd, 3600, sense);
    return err ? err : udf_mmc_close_session(fd, sense);
}

/* The gaps between the tracks before TRACKS (run-out, lead-out, lead-in of
 * closed sessions): [start, end) pairs, at most MAX; how many */
int udf_mmc_track_gaps(int fd, uint16_t tracks, uint32_t (*gap)[2], int max)
{
    int n = 0;
    uint32_t prev_end = 0;
    for (uint16_t t = 1; t <= tracks && n < max; t++) {
        uint8_t cdb[10] = { 0x52, 0x01, 0, 0, (uint8_t)(t >> 8), (uint8_t)t, 0, 0, 48, 0 }, r[48] = { 0 };
        if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL))
            break;
        uint32_t start = be32(r + 8), size = be32(r + 24);
        if (t > 1 && start > prev_end) {
            gap[n][0] = prev_end;
            gap[n][1] = start;
            n++;
        }
        prev_end = start + size;
    }
    return n;
}

int udf_mmc_next_writable(int fd, uint16_t track, uint32_t *nwa)
{
    uint8_t cdb[10] = { 0x52, 0x01, 0, 0, (uint8_t)(track >> 8), (uint8_t)track, 0, 0, 48, 0 };
    uint8_t r[48] = { 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL);
    if (err)
        return err;
    if (!(r[7] & 0x01))
        return -ENODATA;
    *nwa = be32(r + 12);
    return 0;
}

unsigned udf_mmc_base_kbs(uint16_t profile)
{
    return profile >= 0x40 ? 4495 : profile >= 0x10 ? 1385 : 176;
}

int udf_mmc_write_speeds(int fd, unsigned *kbs, int max)
{
    uint8_t r[8 + 16 * 16];
    uint8_t cdb[12] = { 0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0x03, 0 };
    memset(r, 0, sizeof(r));
    if (udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, r, sizeof(r), MMC_TIMEOUT, NULL))
        return 0;
    uint32_t len = be32(r) + 4;
    int n = 0;
    for (uint32_t off = 8; off + 16 <= len && off + 16 <= sizeof(r) && n < max; off += 16) {
        uint32_t w = be32(r + off + 12);
        if (w)
            kbs[n++] = w;
    }
    return n;
}

int udf_mmc_set_write_speed_kbs(int fd, const udf_mmc_info_t *in, uint32_t kbs, uint8_t sense[3])
{
    return udf_mmc_set_speeds_kbs(fd, in, 0xFFFFFFFF, kbs, sense);
}

int udf_mmc_set_speeds_kbs(int fd, const udf_mmc_info_t *in, uint32_t rd, uint32_t kbs, uint8_t sense[3])
{
    uint32_t end = in->track_start + in->track_size;
    if (end < in->capacity)
        end = in->capacity;
    if (end < in->formatted_blocks)
        end = in->formatted_blocks;
    uint8_t d[28];
    memset(d, 0, sizeof(d));
    d[0] = 0;                                       /* no restore, no exact */
    d[8] = (uint8_t)(end ? (end - 1) >> 24 : 0xFF); /* end LBA */
    d[9] = (uint8_t)(end ? (end - 1) >> 16 : 0xFF);
    d[10] = (uint8_t)(end ? (end - 1) >> 8 : 0xFF);
    d[11] = (uint8_t)(end ? (end - 1) : 0xFF);
    d[12] = rd >> 24; d[13] = rd >> 16; d[14] = rd >> 8; d[15] = (uint8_t)rd;
    d[19] = 0x03; d[18] = 0xE8;                     /* read time 1000 ms */
    d[20] = kbs >> 24; d[21] = kbs >> 16; d[22] = kbs >> 8; d[23] = (uint8_t)kbs;
    d[27] = 0xE8; d[26] = 0x03;                     /* write time 1000 ms */
    uint8_t cdb[12] = { 0xB6, 0, 0, 0, 0, 0, 0, 0, 0, 0, sizeof(d), 0 };
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 2, d, sizeof(d), MMC_TIMEOUT, sense);
    if (err) {
        uint16_t r16 = rd > 0xFFFF ? 0xFFFF : (uint16_t)rd;
        uint8_t cs[12] = { 0xBB, 0, (uint8_t)(r16 >> 8), (uint8_t)r16, (uint8_t)(kbs >> 8), (uint8_t)kbs, 0, 0, 0, 0, 0, 0 };
        err = udf_mmc_cmd(fd, cs, sizeof(cs), 0, NULL, 0, MMC_TIMEOUT, sense);
    }
    return err;
}

int udf_mmc_write_speed(int fd, unsigned *kbs)
{
    /* GET PERFORMANCE, type 03h (write speed descriptors): the current one is
     * not reported directly; MODE SENSE page 2Ah has the current write speed */
    uint8_t m[8 + 64];
    uint8_t cdb[10] = { 0x5A, 0x08, 0x2A, 0, 0, 0, 0, 0, sizeof(m), 0 };
    memset(m, 0, sizeof(m));
    int err = udf_mmc_cmd(fd, cdb, sizeof(cdb), 1, m, sizeof(m), MMC_TIMEOUT, NULL);
    if (err)
        return err;
    const uint8_t *p = m + 8 + be16(m + 6);
    if ((p[0] & 0x3F) != 0x2A || p[1] < 30)
        return -EIO;
    *kbs = be16(p + 28);                            /* current write speed (selected) */
    return 0;
}

int udf_mmc_set_write_speed(int fd, const udf_mmc_info_t *in, unsigned x, uint8_t sense[3])
{
    return udf_mmc_set_write_speed_kbs(fd, in, udf_mmc_base_kbs(in->profile) * x, sense);
}
