/*
 * drive.c - MS-DOS (DJGPP): the drives udf26 speaks to, with no driver of DOS.
 *
 *   IDE0 IDE1 IDE2 IDE3   an ATAPI drive on the first or second IDE channel
 *                         (master, slave): packet commands through the ports
 *                         (PIO, polled; no interrupt, no DMA)
 *   ASPI0 ASPI1 ...       a CD, DVD or BD drive of an ASPI manager (SCSI, or
 *                         USB with USBASPI.SYS): see aspi.c
 *
 * The name picks the drive and points the device layer's callback
 * (udf_usbhost.h) at it: every MMC command goes there.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifdef __DJGPP__

#include <ctype.h>
#include <errno.h>
#include <dpmi.h>
#include <pc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "udf_dos.h"
#include "udf_usbhost.h"

/* ---- ATAPI through the IDE ports ---- */

static const unsigned short io_base[2] = { 0x1F0, 0x170 }, ctl_base[2] = { 0x3F6, 0x376 };

enum { DATA = 0, ERROR_FEAT = 1, REASON = 2, BCL = 4, BCH = 5, SELECT = 6, STATUS_CMD = 7 };
#define ST_ERR  0x01
#define ST_DRQ  0x08
#define ST_BSY  0x80

struct ide { int ch, slave; };

static unsigned char alt(const struct ide *d) { return inportb(ctl_base[d->ch]); }
static unsigned char reg(const struct ide *d, int r) { return inportb(io_base[d->ch] + r); }
static void set(const struct ide *d, int r, unsigned char v) { outportb(io_base[d->ch] + r, v); }

static void pause400(const struct ide *d)
{
    for (int i = 0; i < 5; i++)
        (void)alt(d);
}

/* until BSY is clear; then the status (0xFF: none came in time) */
static int not_busy(const struct ide *d, unsigned ms)
{
    uclock_t end = uclock() + (uclock_t)ms * UCLOCKS_PER_SEC / 1000;
    for (;;) {
        unsigned char s = alt(d);
        if (s == 0xFF)
            return -1;                  /* nothing on this channel */
        if (!(s & ST_BSY))
            return s;
        if (uclock() > end)
            return -1;
    }
}

static int select_drive(const struct ide *d)
{
    if (not_busy(d, 2000) < 0)
        return -ENODEV;
    set(d, SELECT, (unsigned char)(0xA0 | d->slave << 4));
    pause400(d);
    outportb(ctl_base[d->ch], 0x02);    /* nIEN: polled, no interrupt */
    return not_busy(d, 2000) < 0 ? -ENODEV : 0;
}

/* One packet command; 0, -EIO with the sense, or -ETIMEDOUT / -ENODEV. */
static size_t last_done;
static unsigned last_drq;

static int packet(const struct ide *d, const uint8_t *cdb, unsigned cdb_len, int dir, uint8_t *buf, size_t len,
                  unsigned timeout_ms, unsigned char *error)
{
    uint16_t pkt[6] = { 0 };
    size_t done = 0;
    int s;

    *error = 0;
    last_done = 0;
    last_drq = 0;
    if (cdb_len > 12)
        return -ENOTSUP;                /* ATAPI takes 12 bytes */
    memcpy(pkt, cdb, cdb_len);
    if (select_drive(d))
        return -ENODEV;
    set(d, ERROR_FEAT, 0);              /* PIO */
    /* the most at each DRQ: all of it, so that a command is one piece (some
     * drives, and QEMU's, end a read of several pieces after the first) */
    unsigned limit = len && len <= 0xF800 ? (unsigned)len : 0xF800;
    set(d, BCL, (unsigned char)limit);
    set(d, BCH, (unsigned char)(limit >> 8));
    set(d, STATUS_CMD, 0xA0);           /* PACKET */
    pause400(d);
    if ((s = not_busy(d, 2000)) < 0)
        return -ETIMEDOUT;
    if (s & ST_ERR) {
        *error = reg(d, ERROR_FEAT);
        return -EIO;
    }
    if (!(s & ST_DRQ))
        return -EIO;
    outportsw(io_base[d->ch] + DATA, pkt, 6);
    pause400(d);
    uclock_t end = uclock() + (uclock_t)(timeout_ms ? timeout_ms : 30000) * UCLOCKS_PER_SEC / 1000;
    for (;;) {
        if ((s = not_busy(d, timeout_ms ? timeout_ms : 30000)) < 0)
            return -ETIMEDOUT;
        if (s & ST_ERR) {
            *error = reg(d, ERROR_FEAT);
            return -EIO;
        }
        if (!(s & ST_DRQ)) {
            /* done only in the status phase (C/D and I/O set): between two
             * pieces of data a drive may have neither BSY nor DRQ for a moment */
            if ((reg(d, REASON) & 3) != 3) {
                if (uclock() > end)
                    return -ETIMEDOUT;
                continue;
            }
            last_done = done;
            /* a read that brought less than asked: an error, never blocks of what was there before */
            if ((cdb[0] == 0x28 || cdb[0] == 0xA8) && done < len)
                return -EIO;
            return 0;
        }
        last_drq++;
        unsigned n = reg(d, BCL) | reg(d, BCH) << 8, words = (n + 1) / 2;
        int to_host = reg(d, REASON) & 2;
        /* what the buffer holds goes; past it, the drive's words are taken and dropped, or zeros given */
        size_t room = done < len ? len - done : 0, w_in = room / 2 < words ? room / 2 : words;
        if (to_host) {
            if (w_in)
                inportsw(io_base[d->ch] + DATA, (unsigned short *)(buf + done), w_in);
            for (size_t i = w_in; i < words; i++)
                (void)inportw(io_base[d->ch] + DATA);
        } else {
            if (dir != 2)
                return -EIO;
            if (w_in)
                outportsw(io_base[d->ch] + DATA, (unsigned short *)(buf + done), w_in);
            for (size_t i = w_in; i < words; i++)
                outportw(io_base[d->ch] + DATA, 0);
        }
        done += w_in * 2;
        pause400(d);
    }
}

/*
 * The data goes through a buffer of its own, locked in memory: a page of the
 * caller's that DPMI has not brought in yet faults in the middle of REP INSW,
 * after the word was taken from the port, and that word is lost (a port
 * cannot be read again). CWSDPMI gives pages only when they are first touched.
 */
#define BOUNCE (64 * 1024)
static uint8_t *bounce;

static int bounce_get(void)
{
    if (!bounce) {
        bounce = malloc(BOUNCE);
        if (!bounce)
            return -ENOMEM;
        memset(bounce, 0, BOUNCE);                      /* every page in */
        _go32_dpmi_lock_data(bounce, BOUNCE);           /* and kept in */
    }
    return 0;
}

static int transfer(const struct ide *d, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                    unsigned timeout_ms, unsigned char *error)
{
    if (bounce_get())
        return -ENOMEM;
    if (len > BOUNCE)
        return -EINVAL;
    if (dir == 2 && len)
        memcpy(bounce, buf, len);
    int r = packet(d, cdb, cdb_len, dir, bounce, len, timeout_ms, error);
    if (dir == 1 && len)
        memcpy(buf, bounce, len);       /* (what a short reply did not fill: what was there) */
    return r;
}

static int trace = -1;                  /* SET UDF26_TRACE=1: every command, to the messages */

static int ide_cmd(void *ctx, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                   unsigned timeout_ms, uint8_t sense[3])
{
    const struct ide *d = ctx;
    unsigned char e;
    if (trace < 0)
        trace = getenv("UDF26_TRACE") != NULL;
    int r = transfer(d, cdb, cdb_len, dir, buf, len, timeout_ms, &e);
    if (trace) {
        unsigned long lba = (unsigned long)cdb[2] << 24 | (unsigned long)cdb[3] << 16 | cdb[4] << 8 | cdb[5];
        unsigned sum = 0;
        for (size_t i = 0; dir == 1 && i < len; i++)
            sum = sum * 31 + ((uint8_t *)buf)[i];
        fprintf(stderr, "atapi %02X lba %lu len %lu: %d err %02X sum %08X got %lu in %u cdb", cdb[0], lba,
                (unsigned long)len, r, e, sum, (unsigned long)last_done, last_drq);
        for (unsigned i = 0; i < cdb_len; i++)
            fprintf(stderr, " %02X", cdb[i]);
        fprintf(stderr, "\n");
    }
    if (r != -EIO || cdb[0] == 0x03)
        return r;
    /* what went wrong: REQUEST SENSE (the error register has the key only) */
    uint8_t rs[6] = { 0x03, 0, 0, 0, 18, 0 }, sb[18] = { 0 };
    sense[0] = (uint8_t)(e >> 4);
    sense[1] = sense[2] = 0;
    if (!transfer(d, rs, sizeof(rs), 1, sb, sizeof(sb), 5000, &e) && (sb[0] & 0x7E) == 0x70) {
        sense[0] = sb[2] & 0x0F;
        sense[1] = sb[12];
        sense[2] = sb[13];
    }
    return -EIO;
}

/* an ATAPI drive answers IDENTIFY PACKET DEVICE (0A1h); 5: a CD, DVD or BD drive */
static int ide_kind(const struct ide *d, char model[41])
{
    uint16_t *id;
    int s;

    if (bounce_get())
        return -1;
    id = (uint16_t *)bounce;
    if (select_drive(d))
        return -1;
    set(d, STATUS_CMD, 0xA1);
    pause400(d);
    if ((s = not_busy(d, 3000)) < 0 || (s & ST_ERR) || !(s & ST_DRQ))
        return -1;
    inportsw(io_base[d->ch] + DATA, id, 256);
    for (int i = 0; i < 20; i++) {
        model[2 * i] = (char)(id[27 + i] >> 8);
        model[2 * i + 1] = (char)id[27 + i];
    }
    model[40] = 0;
    for (int i = 39; i >= 0 && model[i] == ' '; i--)
        model[i] = 0;
    return (id[0] & 0xC000) == 0x8000 ? (id[0] >> 8) & 0x1F : -1;
}

/* ---- the names ---- */

static struct ide ide_sel;

int udf_dos_list(void (*say)(const char *name, const char *model), char *first, size_t first_size)
{
    int n = 0;
    char model[41], name[8];
    for (int i = 0; i < 4; i++) {
        struct ide d = { i / 2, i % 2 };
        if (ide_kind(&d, model) != 5)
            continue;
        snprintf(name, sizeof(name), "IDE%d", i);
        if (say)
            say(name, model);
        if (!n && first)
            snprintf(first, first_size, "%s", name);
        n++;
    }
    return n + udf_dos_aspi_list(say, n ? NULL : first, first_size);
}

bool udf_dos_drive(const char *path)
{
    if (!path)
        return false;
    if (toupper((unsigned char)path[0]) == 'I' && toupper((unsigned char)path[1]) == 'D' &&
        toupper((unsigned char)path[2]) == 'E' && path[3] >= '0' && path[3] <= '3' && !path[4]) {
        ide_sel.ch = (path[3] - '0') / 2;
        ide_sel.slave = (path[3] - '0') % 2;
        udf_usbhost_set(ide_cmd, &ide_sel);
        udf_usbhost_set_max_kb(32);     /* one DRQ a command (see packet) */
        return true;
    }
    return udf_dos_aspi_drive(path);
}

#endif
