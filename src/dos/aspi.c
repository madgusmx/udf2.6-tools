/*
 * aspi.c - MS-DOS (DJGPP): drives of an ASPI manager (Adaptec's ASPI for
 * DOS: SCSI adapters' managers, USBASPI.SYS for USB drives).
 *
 * The manager is a real-mode driver: its entry point, from the device
 * SCSIMGR$, is called with a far pointer to a request block (SRB), and the
 * block and the data stay in conventional memory (below 1 MB) until the
 * request is done (polled: its status turns nonzero).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifdef __DJGPP__

#include <ctype.h>
#include <dpmi.h>
#include <errno.h>
#include <go32.h>
#include <stdio.h>
#include <string.h>
#include <sys/farptr.h>
#include <sys/movedata.h>
#include <time.h>

#include "udf_dos.h"
#include "udf_usbhost.h"

#define SRB_BYTES   128                 /* a request block, its CDB and sense after it */
#define DATA_BYTES  65536               /* one command moves at most 64 KiB here */

enum { SC_INQUIRY = 0, SC_GET_DEV_TYPE = 1, SC_EXEC = 2 };
enum { SS_PENDING = 0, SS_COMP = 1, SS_ERR = 4 };

static int ready = -1;                  /* -1 not yet looked for, 0 none, 1 found */
static unsigned short entry_seg, entry_off;
static int dos_sel;                     /* the conventional memory block: SRB, then data */
static unsigned dos_seg;

/* the manager's entry: IOCTL read of 4 bytes from SCSIMGR$ */
static int find_manager(void)
{
    __dpmi_regs r;
    if (ready >= 0)
        return ready;
    ready = 0;
    memset(&r, 0, sizeof(r));
    dosmemput("SCSIMGR$", 9, __tb);
    r.x.ax = 0x3D00;                    /* open, read */
    r.x.ds = (unsigned short)(__tb >> 4);
    r.x.dx = (unsigned short)(__tb & 15);
    __dpmi_int(0x21, &r);
    if (r.x.flags & 1)
        return 0;
    unsigned short h = r.x.ax;
    memset(&r, 0, sizeof(r));
    r.x.ax = 0x4402;                    /* IOCTL read */
    r.x.bx = h;
    r.x.cx = 4;
    r.x.ds = (unsigned short)(__tb >> 4);
    r.x.dx = (unsigned short)((__tb & 15) + 16);
    __dpmi_int(0x21, &r);
    int ok = !(r.x.flags & 1) && r.x.ax == 4;
    unsigned char p[4];
    dosmemget(__tb + 16, 4, p);
    memset(&r, 0, sizeof(r));
    r.x.ax = 0x3E00;
    r.x.bx = h;
    __dpmi_int(0x21, &r);
    if (!ok)
        return 0;
    entry_off = (unsigned short)(p[0] | p[1] << 8);
    entry_seg = (unsigned short)(p[2] | p[3] << 8);
    int seg = __dpmi_allocate_dos_memory((SRB_BYTES + DATA_BYTES + 15) / 16, &dos_sel);
    if (seg == -1)
        return 0;
    dos_seg = (unsigned)seg;
    return ready = 1;
}

static unsigned long srb_lin(void) { return (unsigned long)dos_seg << 4; }
static unsigned long data_lin(void) { return srb_lin() + SRB_BYTES; }

/* hand the block to the manager, then wait for its status */
static int post(unsigned ms)
{
    __dpmi_regs r;
    unsigned short stack[2] = { 0, (unsigned short)dos_seg };   /* the far pointer: offset 0, segment */
    memset(&r, 0, sizeof(r));
    r.x.cs = entry_seg;
    r.x.ip = entry_off;
    __dpmi_simulate_real_mode_procedure_retf_stack(&r, 2, stack);
    uclock_t end = uclock() + (uclock_t)(ms ? ms : 30000) * UCLOCKS_PER_SEC / 1000;
    unsigned char st;
    while ((st = _farpeekb(_dos_ds, srb_lin() + 1)) == SS_PENDING)
        if (uclock() > end)
            return -1;
    return st;
}

static void srb_clear(unsigned char cmd, unsigned char ha)
{
    unsigned char z[SRB_BYTES] = { 0 };
    z[0] = cmd;
    z[2] = ha;
    dosmemput(z, sizeof(z), srb_lin());
}

struct aspi { unsigned char ha, target, lun; };

static int aspi_cmd(void *ctx, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                    unsigned timeout_ms, uint8_t sense[3])
{
    const struct aspi *a = ctx;
    if (cdb_len > 16 || len > DATA_BYTES)
        return -EINVAL;
    srb_clear(SC_EXEC, a->ha);
    unsigned char h[64] = { 0 };
    h[0] = SC_EXEC;
    h[2] = a->ha;
    h[3] = dir == 1 ? 0x08 : dir == 2 ? 0x10 : 0x18;    /* to the host, to the drive, nothing */
    h[8] = a->target;
    h[9] = a->lun;
    h[10] = (unsigned char)len;
    h[11] = (unsigned char)(len >> 8);
    h[12] = (unsigned char)(len >> 16);
    h[13] = (unsigned char)(len >> 24);
    h[14] = 18;                         /* sense bytes, after the CDB */
    h[15] = SRB_BYTES & 0xFF;           /* the data: right after the block, same segment */
    h[16] = 0;
    h[17] = (unsigned char)dos_seg;
    h[18] = (unsigned char)(dos_seg >> 8);
    h[23] = (unsigned char)cdb_len;
    dosmemput(h, sizeof(h), srb_lin());
    dosmemput(cdb, cdb_len, srb_lin() + 64);
    if (dir == 2 && len)
        dosmemput(buf, len, data_lin());
    int st = post(timeout_ms);
    if (st < 0)
        return -ETIMEDOUT;
    if (st == SS_COMP) {
        if (dir == 1 && len)
            dosmemget(data_lin(), len, buf);
        return 0;
    }
    unsigned char hs = _farpeekb(_dos_ds, srb_lin() + 24), ts = _farpeekb(_dos_ds, srb_lin() + 25);
    if (ts == 2) {                      /* CHECK CONDITION: the sense, after the CDB */
        unsigned char sb[18];
        dosmemget(srb_lin() + 64 + cdb_len, sizeof(sb), sb);
        sense[0] = sb[2] & 0x0F;
        sense[1] = sb[12];
        sense[2] = sb[13];
        if (dir == 1 && len)
            dosmemget(data_lin(), len, buf);
        return -EIO;
    }
    return hs == 0x11 ? -ENODEV : -EIO;     /* 11h: selection timeout, the drive is gone */
}

/* the CD, DVD and BD drives (device type 5), in the manager's order */
static int scan(int want, struct aspi *found, void (*say)(const char *, const char *), char *first, size_t first_size)
{
    if (!find_manager())
        return 0;
    srb_clear(SC_INQUIRY, 0);
    if (post(5000) != SS_COMP)
        return 0;
    int adapters = _farpeekb(_dos_ds, srb_lin() + 8), n = 0;
    for (int ha = 0; ha < adapters; ha++)
        for (int t = 0; t < 16; t++) {
            srb_clear(SC_GET_DEV_TYPE, (unsigned char)ha);
            _farpokeb(_dos_ds, srb_lin() + 8, (unsigned char)t);
            if (post(2000) != SS_COMP || _farpeekb(_dos_ds, srb_lin() + 10) != 5)
                continue;
            if (!n && first)
                snprintf(first, first_size, "ASPI0");
            if (say) {
                struct aspi a = { (unsigned char)ha, (unsigned char)t, 0 };
                uint8_t inq[36] = { 0 }, c[6] = { 0x12, 0, 0, 0, 36, 0 }, s[3];
                char name[16], model[41] = "";
                if (!aspi_cmd(&a, c, 6, 1, inq, sizeof(inq), 5000, s)) {
                    memcpy(model, inq + 8, 24);
                    model[24] = 0;
                }
                snprintf(name, sizeof(name), "ASPI%d", n);
                say(name, model);
            }
            if (n == want && found) {
                found->ha = (unsigned char)ha;
                found->target = (unsigned char)t;
                found->lun = 0;
                return 1;
            }
            n++;
        }
    return found ? 0 : n;
}

int udf_dos_aspi_list(void (*say)(const char *name, const char *model), char *first, size_t first_size)
{
    return scan(-1, NULL, say, first, first_size);
}

static struct aspi aspi_sel;

bool udf_dos_aspi_drive(const char *path)
{
    if (strncasecmp(path, "ASPI", 4) || !isdigit((unsigned char)path[4]))
        return false;
    int k = 0;
    for (const char *p = path + 4; *p; p++) {
        if (!isdigit((unsigned char)*p))
            return false;
        k = k * 10 + (*p - '0');
    }
    if (!scan(k, &aspi_sel, NULL, NULL, 0))
        return false;
    udf_usbhost_set(aspi_cmd, &aspi_sel);
    udf_usbhost_set_max_kb(64);
    return true;
}

#endif
