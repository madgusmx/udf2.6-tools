/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pkt.c - writing to rewritable optical discs, in whole packets.
 *
 * Windows' CD-ROM drivers do not write: the commands are sent to the drive as
 * SCSI requests through the I/O supervisor, the way Windows' own ASPI layer
 * (APIX) does. A packet is 16 sectors on a DVD, a piece of the cache; 32 on a
 * BD or a CD-RW formatted in fixed packets, two pieces. A flush completes the
 * changed packets from the disc, writes them in ascending order, has the
 * drive record them (SYNCHRONIZE CACHE), reads them back from the disc (FORCE
 * UNIT ACCESS) and compares; what differs is written once more. The same
 * scheme as kernel/pktwrite.c on Linux and windows/nt/pkt.c.
 *
 * A DVD-RW formatted quickly is written in order past what it has ever held
 * (v->end): a gap is filled with zeros, and what was never written reads as
 * zeros. In that state drives answer that the disc has no capacity, and old
 * systems do not take it: it is closed (half a minute) whenever the volume is,
 * and opened again only for a write past its end: within it, a closed one is
 * written as any other.
 *
 * The tray is locked while the volume is marked open. After the drive's "unit
 * attention" nothing is written until the disc proved to be the same one.
 */
#include "udf26w9x.h"

#define SECT            2048
#define PER             (LINE / SECT)           /* sectors in a piece of the cache */
#define AT(no)          ((no) * PER - v->lpad)  /* its first sector (write-once: pieces start lpad early) */

/* Where things are in the supervisor's structures (the DDK's dcb.h, iop.h) */
#define DCB_EXPANSION   0x04                    /* what the layers add to a request */
#define DCB_UNIT        0x15
#define DCB_FLAGS       0x20
#define DCB_BUS         0x75
#define DCB_MAX_SG      0x77
#define DCB_TARGET      0x7C
#define DCB_LUN         0x7D
#define DCB_SRB_EXT     0x80
#define DCB_BDD         0xC3
#define IOP_ORIGINAL    0x08
#define IOP_SRB         0x20
#define IOP_IOR         0x64
#define IOP_SIZE        0xBC
#define D8(d, o)        (((const u8 *)(d))[o])
#define D16(d, o)       (*(const u16 *)((const u8 *)(d) + (o)))
#define D32(d, o)       (*(u32 *)((u8 *)(d) + (o)))

struct srb {                                    /* a SCSI request block */
	u16 length;
	u8 func, status, scsi, path, target, lun, tag, action, cdb_len, sense_len;
	u32 flags, len, timeout;
	void *data, *sense, *next, *original, *ext;
	u32 sort;
	u8 cdb[16];
	void *iop;                              /* (as APIX leaves it) */
	u32 more[3];
};

#define SRB_IN          0x40
#define SRB_OUT         0x80
#define SRB_NO_FREEZE   0x100
#define SRB_OK          1
#define SRB_LENGTH      0x12
#define SRB_HAS_SENSE   0x80

#define TOO_BIG         -2                      /* the adapter does not take that much at once */

/* The physical device: a volume knows the block device part of its DCB (as IOS' own criteria routine finds it) */
static void *dcb_of(struct vol *v)
{
	u8 *dcb = (u8 *)v->vrp->device - DCB_BDD;

	return D8(dcb, DCB_FLAGS + 1) & 0x20 ? dcb : *(void **)dcb;
}

/* One command, once; buf: pinned. 0, TOO_BIG, or -1: v->sense is key << 16 | code << 8 | qualifier, or 0. */
static int command(struct vol *v, const u8 *cdb, u32 n, int dir, void *buf, u32 len, u32 seconds)
{
	void *dcb = dcb_of(v);
	u32 sg = D8(dcb, DCB_MAX_SG), expansion = D32(dcb, DCB_EXPANSION), err;
	struct isp_iop c;
	struct srb *s;
	struct ior *r;
	u8 *iop;

	v->sense = 0;
	memset(v->pcmd, 0, 64);
	memset(&c, 0, sizeof(c));
	c.func = ISP_CREATE_IOP;
	c.size = (u16)(expansion + IOP_SIZE + 16 * sg + sizeof(*s) + D16(dcb, DCB_SRB_EXT));
	c.delta = expansion + IOP_IOR;
	c.flags = ISP_MUST_SUCCEED;
	ilb.service(&c);
	if (c.result || !c.iop)
		return -1;
	r = (struct ior *)(c.iop + c.delta);
	iop = (u8 *)r - IOP_IOR;
	memset(iop, 0, IOP_SIZE + 16 * sg + sizeof(*s) + D16(dcb, DCB_SRB_EXT));
	s = (struct srb *)(iop + IOP_SIZE + 16 * sg);
	r->func = IOR_SCSI;
	r->status = 0x12;
	r->flags = IORF_SRB_VALID | IORF_INHIBIT_GEOM | IORF_VERSION_002 | IORF_CHAR_COMMAND | IORF_SYNC_COMMAND;
	r->count = len;
	r->buffer = len ? buf : (u8 *)(r + 1) + 8 * sg;
	r->usage[0] = c.size;
	r->req_handle = (u32)iop;
	r->sgd = r + 1;
	r->drive = D8(dcb, DCB_UNIT);
	D32(iop, IOP_ORIGINAL) = (u32)dcb;
	D32(iop, IOP_SRB) = (u32)s;
	s->length = 0x40;
	s->path = D8(dcb, DCB_BUS);
	s->target = D8(dcb, DCB_TARGET);
	s->lun = D8(dcb, DCB_LUN);
	s->cdb_len = (u8)n;
	s->flags = (dir == 1 ? SRB_IN : dir == 2 ? SRB_OUT : 0) | SRB_NO_FREEZE;
	s->len = len;
	s->timeout = seconds;
	s->sense = v->pcmd;
	s->sense_len = 18;
	s->ext = s + 1;
	s->iop = iop;
	memcpy(s->cdb, cdb, n);
	if (ilb.int_criteria(iop)) {
		trace("udf26: command %x: no buffer for %u bytes\n", cdb[0], len);
		free_iop(c.iop);
		return len > SECT ? TOO_BIG : -1;
	}
	ios_send_scsi(r, (u8 *)dcb + DCB_BDD);
	/* the request's own status is not set for these: the SCSI block has it */
	for (n = ms_now(); !s->status && ms_now() - n < (seconds + 10) * 1000; )
		ilb.wait();
	err = (s->status & 0x3F) != SRB_OK || s->scsi;
	if ((s->status & 0x3F) == SRB_LENGTH && !s->scsi && dir == 1 && cdb[0] != 0x28)
		err = 0;                                /* a shorter answer than there was room for */
	if (err && (s->status & SRB_HAS_SENSE || v->pcmd[2]))
		v->sense = (u32)(v->pcmd[2] & 15) << 16 | (u32)v->pcmd[12] << 8 | v->pcmd[13];
	if (err && v->sense >> 8 != 0x0204)
		trace("udf26: command %x at %x: srb %x, scsi %x, sense %x\n", cdb[0], (u32)cdb[2] << 24 | (u32)cdb[3] << 16 | (u32)cdb[4] << 8 | cdb[5],
		      s->status, s->scsi, v->sense);
	n = err && !v->sense && s->scsi == 2 && cdb[0] != 0x03;
	free_iop(c.iop);
	if (n) {                                        /* the adapter did not ask what was wrong */
		static const u8 ask[6] = { 0x03, 0, 0, 0, 18, 0 };
		u8 *b = v->pcmd + 64;
		memset(b, 0, 18);
		if (!command(v, ask, 6, 1, b, 18, 10))
			v->sense = (u32)(b[2] & 15) << 16 | (u32)b[12] << 8 | b[13];
	}
	return err ? -1 : 0;
}

/*
 * One command from a program (UDF26_IOC_SCSI), for a write-once disc the
 * volume only reads: udf26-tools adds its sessions this way. 0 done, 1 failed,
 * 2 too much at once. buf: the program's, copied through a pinned one.
 */
int pkt_passthru(struct vol *v, const u8 *cdb, u32 n, int dir, u8 *buf, u32 len, u32 seconds, u32 *sense)
{
	u8 *b = NULL;
	int err;

	if (len && !(b = zalloc(len)))
		return 2;
	if (dir == 2)
		memcpy(b, buf, len);
	err = command(v, cdb, n, dir, b, len, seconds ? seconds : 60);
	*sense = v->sense;
	if (!err && dir == 1)
		memcpy(buf, b, len);
	if (b)
		zfree(b);
	return err == TOO_BIG ? 2 : err ? 1 : 0;
}

/* The same, again while the drive is only getting ready. */
static int scsi(struct vol *v, const u8 *cdb, u32 n, int dir, void *buf, u32 len, u32 seconds)
{
	u32 start = ms_now();
	int i, err;

	for (i = 0; ms_now() - start < 120000; ) {
		err = command(v, cdb, n, dir, buf, len, seconds);
		if (!err || err == TOO_BIG || !v->sense)
			break;
		if (v->sense >> 16 == 6) {
			v->suspect = 1;                 /* another disc, or the drive was reset */
			if (++i > 5 || cdb[0] == 0x2A)
				break;
		} else if ((v->sense & 0xFFFF00) == 0x020400) {
			ilb.wait();                     /* "becoming ready", or its buffer is full: a tenth of a second */
		} else {
			break;
		}
	}
	return err;
}

static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

/* READ(10) or WRITE(10), in as many parts as the adapter needs */
static int transfer(struct vol *v, u8 op, u8 flags, u32 first, u32 count, u8 *buf)
{
	while (count) {
		u32 n = count > v->pmax ? v->pmax : count;
		u8 c[10];
		int err;

		c[0] = op, c[1] = flags, c[6] = c[9] = 0;
		c[2] = (u8)(first >> 24), c[3] = (u8)(first >> 16), c[4] = (u8)(first >> 8), c[5] = (u8)first;
		c[7] = 0, c[8] = (u8)n;
		err = scsi(v, c, 10, op == 0x28 ? 1 : 2, buf, n * SECT, 120);
		if (err == TOO_BIG && n > 1) {
			v->pmax = n / 2;
			trace("udf26: the adapter takes %u sectors at once, not %u\n", v->pmax, n);
			continue;
		}
		if (err)
			return -1;
		first += n;
		count -= n;
		buf += n * SECT;
	}
	return 0;
}

static int record(struct vol *v)
{
	static const u8 c[10] = { 0x35 };

	return scsi(v, c, 10, 0, NULL, 0, 180);
}

/* Is it still our disc? Asked when there is reason to doubt. */
int pkt_same(struct vol *v)
{
	u32 n = v->vol.bs / SECT;

	if (!v->suspect)
		return 0;
	if (transfer(v, 0x28, 0, v->pvd_loc * n, n, v->pbuf) || memcmp(v->pbuf, v->ident, 32) ||
	    memcmp(v->pbuf + 72, v->ident + 32, 64)) {
		trace("udf26: not the same disc\n");
		return E_WRONG_DISK;
	}
	v->suspect = 0;
	return 0;
}

/* ---- what is in the drive ---- */

/* HKLM\System\CurrentControlSet\Services\udf26\Parameters, a DWORD: 0 if there is none */
static u32 setting(const char *name)
{
	u32 key, type = 0, x = 0, n = sizeof(x);

	if (_RegOpenKey(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Services\\udf26\\Parameters", &key))
		return 0;
	if (_RegQueryValueEx(key, name, NULL, &type, &x, &n) || n != 4)
		x = 0;
	_RegCloseKey(key);
	return x;
}

/* Speed: as for mkudf26 (at most 64) */
static u32 chosen_speed(void)
{
	u32 x = setting("Speed");

	return x <= 64 ? x : 64;
}

/*
 * The write speed, as udf26fs chooses it: some drives take a disc for faster
 * than it is and ruin it. The slowest the drive offers, whatever it is (4x
 * on DVD and BD if the drive reports no speeds); with Speed = N in the
 * registry, the fastest offered up to Nx (the slowest, if none is that slow).
 */
static int slow_down(struct vol *v, u8 *b)
{
	static const u8 get[12] = { 0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 16, 3, 0 };
	static const u8 page[10] = { 0x5A, 8, 0x2A, 0, 0, 0, 0, 0, 72, 0 };
	static const u8 set[12] = { 0xB6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 28, 0 };
	u32 base = v->profile >= 0x40 ? 4495 : v->profile >= 0x10 ? 1385 : 176, pick = 0, len, i, w, limit, any = 0, x = chosen_speed();
	u32 slowest = 0;

	limit = base * (x ? x : 64) + base / 10;
	memset(b, 0, 8 + 16 * 16);
	if (!scsi(v, get, 12, 1, b, 8 + 16 * 16, 30)) {
		len = be32(b) + 4;
		for (i = 8; i + 16 <= len && i + 16 <= 8 + 16 * 16; i += 16) {
			w = be32(b + i + 12);
			any |= w;
			if (w && (!slowest || w < slowest))
				slowest = w;
			trace("udf26: write speed offered: %u kB/s (1x: %u)\n", w, base);
			if (w && w <= limit && (!pick || (x ? w > pick : w < pick)))
				pick = w;
		}
	}
	if (any && !pick) {                             /* Speed asks for less than the drive can: its slowest */
		trace("udf26: no write speed offered within %u kB/s: the slowest, %u\n", limit, slowest);
		pick = slowest;
		limit = slowest + base / 10;
	}
	if (!pick)
		pick = base * (x ? x : base == 176 ? 64 : 4);       /* no speeds reported */
	memset(b, 0, 28);
	w = (u32)v->blocks * (v->vol.bs / SECT) - 1;
	b[8] = (u8)(w >> 24), b[9] = (u8)(w >> 16), b[10] = (u8)(w >> 8), b[11] = (u8)w;
	b[12] = b[13] = b[14] = b[15] = 0xFF;           /* reading: as fast as it can */
	b[18] = b[26] = 3, b[19] = b[27] = 0xE8;        /* per 1000 ms */
	b[20] = (u8)(pick >> 24), b[21] = (u8)(pick >> 16), b[22] = (u8)(pick >> 8), b[23] = (u8)pick;
	if (scsi(v, set, 12, 2, b, 28, 30)) {
		u8 cs[12];
		memset(cs, 0, sizeof(cs));
		cs[0] = 0xBB, cs[2] = cs[3] = 0xFF, cs[4] = (u8)(pick >> 8), cs[5] = (u8)pick;
		trace("udf26: write speed by streaming: sense %x\n", v->sense);
		if (scsi(v, cs, 12, 0, NULL, 0, 30)) {
			trace("udf26: cannot set the write speed (%u kB/s): sense %x\n", pick, v->sense);
			return -1;
		}
	}
	memset(b, 0, 72);
	if (!scsi(v, page, 10, 1, b, 72, 30)) {
		i = 8 + ((u32)b[6] << 8 | b[7]);
		if (i + 30 <= 72 && (b[i] & 0x3F) == 0x2A && b[i + 1] >= 28) {
			w = (u32)b[i + 28] << 8 | b[i + 29];
			v->pbuffer = ((u32)b[i + 12] << 8 | b[i + 13]) << 10;
			trace("udf26: write speed asked for: %u kB/s, selected: %u; the drive's buffer: %u KB\n", pick, w, v->pbuffer >> 10);
			if (w > limit)
				return -1;
		}
	}
	return 0;
}

/* Incremental recording: a CD in fixed packets of v->plen; packet 0: variable packets (a DVD-R) */
static int write_params(struct vol *v, u8 *b, int packet)
{
	static const u8 get[10] = { 0x5A, 8, 5, 0, 0, 0, 0, 0, 72, 0 };
	u8 set[10], *p;
	u32 bd, n;

	memset(b, 0, 72);
	if (scsi(v, get, 10, 1, b, 72, 30))
		return -1;
	bd = (u32)b[6] << 8 | b[7];
	p = b + 8 + bd;
	if (bd > 48 || (p[0] & 0x3F) != 5 || 10 + bd + p[1] > 72)
		return -1;
	n = 2 + p[1];
	p[0] &= 0x7F;
	p[2] = (p[2] & 0x80) | 0x40;                    /* buffer underrun protection, incremental */
	p[3] = 0xC0 | (packet ? 0x20 : 0) | 5;          /* more sessions, fixed packets (or not), data */
	p[4] = 8;                                       /* mode 1, 2048 bytes */
	p[5] = p[8] = 0;
	p[10] = p[11] = p[12] = 0;
	p[13] = packet ? (u8)v->plen : 0;
	memmove(b + 8, p, n);
	memset(b, 0, 8);
	memset(set, 0, sizeof(set));
	set[0] = 0x55, set[1] = 0x10, set[8] = (u8)(8 + n);
	return scsi(v, set, 10, 2, b, 8 + n, 30);
}

/* The track: how far it is written. */
static int track(struct vol *v, u8 *b, u32 *fixed, u32 *start, u32 *size)
{
	static const u8 c[10] = { 0x52, 1, 0, 0, 0, 1, 0, 0, 36, 0 };
	u32 left;

	v->end = 0xFFFFFFFF;                            /* all of it can be written, in any order */
	memset(b, 0, 36);
	if (scsi(v, c, 10, 1, b, 36, 30))
		return -1;
	*fixed = (b[6] & 0x30) == 0x30;
	*start = be32(b + 8);
	left = be32(b + 16);
	*size = be32(b + 20);
	if (left && b[7] & 1)
		v->end = be32(b + 12);
	trace("udf26: disc profile %x, %spackets of %u from %u, %u sectors not written yet", v->profile,
	      *fixed ? "fixed " : "", *size, *start, left);
	trace(", next %x\n", v->end);
	return left && !(b[7] & 1) ? -1 : 0;
}

static int probe(struct vol *v, u8 *b)
{
	static const u8 config[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
	u32 size = 0, start = 0, fixed = 0, capacity;

	if (scsi(v, config, 10, 1, b, 8, 30))
		return -1;
	v->profile = (u16)(b[6] << 8 | b[7]);
	if (track(v, b, &fixed, &start, &size) && v->profile == 0x13)
		return -1;
	capacity = be32(b + 24);                        /* the track's size (size: its packets') */
	switch (v->profile) {
	case 0x13:                                      /* DVD-RW, restricted overwrite */
		v->plen = 16;
		v->closed = v->end == 0xFFFFFFFF && capacity < (u32)v->blocks * (v->vol.bs / SECT);
		if (v->closed)
			v->end = capacity;
		break;
	case 0x0A:                                      /* CD-RW */
		if (!fixed || size > 32)
			return -1;
		v->plen = (u8)size;
		break;
	case 0x12: case 0x1A: case 0x2A:                /* DVD-RAM, DVD+RW (also of two layers) */
		v->plen = 16;
		break;
	case 0x43:                                      /* BD-RE */
		v->plen = 32;
		break;
	default:
		return -1;
	}
	if ((v->plen != 16 && v->plen != 32) || start & (v->plen - 1))
		return -1;
	if (v->profile == 0x0A && write_params(v, b, 1))
		return -1;
	return slow_down(v, b);
}

/* A DVD-RW closed after a quick format, for writing again: as growisofs does it */
static int reopen(struct vol *v)
{
	static const u8 c[6] = { 0x04, 0x11 }, ready[6] = { 0 };
	static const u8 par[12] = { 0, 2, 0, 8, 0, 0, 0, 0, 0x13 << 2, 0, 0, 16 };
	u32 fixed, start, size, end = v->end;

	if (!v->closed)
		return 0;
	memcpy(v->pbuf, par, 12);
	if (scsi(v, c, 6, 2, v->pbuf, 12, 120) || scsi(v, ready, 6, 0, NULL, 0, 30) ||
	    track(v, v->pbuf, &fixed, &start, &size) || v->end == 0xFFFFFFFF) {
		v->end = end;
		return E_WRITE_FAULT;
	}
	trace("udf26: the closed DVD-RW is open for writing\n");
	v->closed = 0;
	return 0;
}

/* The volume is closed: the disc too, if it was being written in order. */
void pkt_finish(struct vol *v)
{
	static const u8 c[10] = { 0x5B, 1, 2 }, ready[6] = { 0 };
	u32 fixed, start, size, t = ms_now();

	if (!v->plen || v->profile != 0x13 || v->closed || v->end == 0xFFFFFFFF || v->gone || pkt_same(v))
		return;
	if (scsi(v, c, 10, 0, NULL, 0, 120) || scsi(v, ready, 6, 0, NULL, 0, 30) || track(v, v->pbuf, &fixed, &start, &size)) {
		trace("udf26: the DVD-RW cannot be closed\n");
		return;
	}
	if (v->end == 0xFFFFFFFF) {
		v->closed = 1;
		v->end = size;
	}
	trace("udf26: the DVD-RW is closed, in %u ms\n", ms_now() - t);
}

/* Sectors for the cache; those never written are zeros. */
int pkt_read(struct vol *v, u32 first, u32 count, u8 *buf)
{
	u32 have = first >= v->end ? 0 : v->end - first;

	if (v->suspect && pkt_same(v)) {
		trace("udf26: drive %u: gone (pkt_read)\n", v->drive);
		v->gone = 1;
		return E_WRONG_DISK;
	}
	if (have > count)
		have = count;
	memset(buf + have * SECT, 0, (count - have) * SECT);
	return have && transfer(v, 0x28, 0, first, have, buf) ? E_READ_FAULT : 0;
}

/*
 * At mount, before the anchor is looked for: a write-once disc (CD-R, DVD-R,
 * DVD+R, BD-R) of several sessions. Windows gives the size of the first, and
 * the later ones, with the virtual allocation table at the end of the last,
 * lie beyond: its end, from the drive (the last recorded block of the last
 * track that has any, plus one), and its sectors are read with READ(10) of
 * our own. As pkt_wo_end of the NT driver.
 */
/* A drive just plugged, or after a bus reset: until it says it is ready (no disc: at once), up to 30 s. */
static void wait_ready(struct vol *v)
{
	static const u8 tur[6] = { 0, 0, 0, 0, 0, 0 };
	u32 t = ms_now(), w;
	int i;

	for (i = 0; ms_now() - t < 30000; i++) {
		v->sense = 0;
		if (!scsi(v, tur, 6, 0, NULL, 0, 10))
			break;
		if ((v->sense & 0xFFFF00) == 0x023A00)
			break;                          /* no disc */
		for (w = ms_now(); ms_now() - w < 500; )
			ilb.wait();
	}
	t = ms_now() - t;
	if (i)
		trace("udf26: the drive was not ready: %u tries, %u ms, sense %x\n", i, t, v->sense);
}

static u32 next_writable(struct vol *v, u8 *b, u32 *start, u32 *size, u32 *fixed);

void pkt_wo(struct vol *v)
{
	static const u8 config[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u8 c[10] = { 0x52, 1, 0, 0, 0, 0, 0, 0, 36, 0 }, *b;
	u32 last, t, start, nwa, end = 0;

	if (v->sector != SECT)
		return;
	v->pbuf = _PageAllocate(17, PG_SYS, 0, 0, 0, 0, NULL, PAGE_FIXED);
	if (!v->pbuf)
		return;
	v->pcmd = v->pbuf + 65536;
	v->pmax = 32;
	b = v->pbuf;
	wait_ready(v);
	memset(b, 0, 64);
	if (scsi(v, config, 10, 1, b, 8, 30))
		goto out;
	v->profile = (u16)(b[6] << 8 | b[7]);
	switch (v->profile) {
	case 0x09:                                      /* CD-R */
	case 0x11: case 0x14: case 0x15: case 0x16:     /* DVD-R, DVD-RW sequential, DVD-R DL */
	case 0x1B: case 0x2B: case 0x41: case 0x42:     /* DVD+R, DVD+R DL, BD-R */
		break;
	default:
		goto out;
	}
	memset(b, 0, 34);
	if (scsi(v, disc, 10, 1, b, 34, 30))
		goto out;
	last = (u32)b[11] << 8 | b[6];                 /* the last track of the last session */
	for (t = last; t >= 1 && t + 3 > last; t--) {
		c[4] = (u8)(t >> 8), c[5] = (u8)t;
		memset(b, 0, 36);
		if (scsi(v, c, 10, 1, b, 36, 30) || b[6] & 0x40)
			continue;                       /* blank: the one before */
		start = be32(b + 8);
		nwa = be32(b + 12);
		if (b[7] & 2 && be32(b + 28) >= start)  /* the last recorded address */
			end = be32(b + 28) + 1;
		else if (b[7] & 1)                      /* open: written up to the next writable address */
			end = nwa > start ? nwa : 0;
		else
			end = start + be32(b + 24);     /* closed: all of it */
		break;
	}
out:
	trace("udf26: write-once disc (profile %x)? its end: %u\n", v->profile, end);
	if (end) {
		v->wo = v->end = end;
		/* its open track's packets (32 sectors on a CD and a BD, 16 on a DVD) begin pieces of the cache: a CD's
		   second track, after a closed session, starts anywhere */
		if (next_writable(v, b, &start, NULL, NULL)) {
			u32 unit = v->profile == 0x09 || v->profile >= 0x40 ? 32 : 16;
			v->wo_skew = start;
			v->lpad = (unit - start % unit) % unit;
			if (v->lpad)
				trace("udf26: write-once: the open track starts at %u: pieces of the cache %u sectors early\n",
				      start, v->lpad);
		}
		return;
	}
	_PageFree(v->pbuf, 0);
	v->pbuf = NULL;
	v->profile = 0;
}

/* The open (invisible) track of a write-once disc: its next writable address, or 0. */
static u32 next_writable(struct vol *v, u8 *b, u32 *start, u32 *size, u32 *fixed)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u8 c[10] = { 0x52, 1, 0, 0, 0, 0xFF, 0, 0, 36, 0 };
	u32 last;

	memset(b, 0, 36);
	if (scsi(v, c, 10, 1, b, 36, 30)) {
		/* some drives refuse track 0xFF on a DVD-R: the last track of the last session, by number */
		memset(b, 0, 34);
		if (scsi(v, disc, 10, 1, b, 34, 30))
			return 0;
		last = (u32)b[11] << 8 | b[6];
		c[4] = (u8)(last >> 8), c[5] = (u8)last;
		memset(b, 0, 36);
		if (scsi(v, c, 10, 1, b, 36, 30))
			return 0;
	}
	if (!(b[7] & 1))
		return 0;
	if (start)
		*start = be32(b + 8);
	if (size)
		*size = be32(b + 24);
	if (fixed)
		*fixed = (b[6] & 0x30) == 0x30 ? be32(b + 20) : b[6] & 0x40 ? 0 : 0xFFFFFFFF;  /* ~0: variable packets */
	return be32(b + 12);
}

/*
 * A write-once disc not closed, for writing: in order from its next writable
 * address, in packets of 16 sectors (DVD), 32 (BD; a CD in fixed packets),
 * counted from the track's start; a DVD-R in incremental recording (its
 * drive may skip 16, a linking block, after it stops). As the NT driver.
 */
static int wo_start(struct vol *v, u8 *b)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u32 start = 0, size = 0, fixed = 0, nwa;

	memset(b, 0, 34);
	if (scsi(v, disc, 10, 1, b, 34, 30))
		return -1;
	if ((b[2] & 3) == 2) {
		trace("udf26: write-once disc closed: read-only\n");
		return -1;
	}
	nwa = next_writable(v, b, &start, &size, &fixed);
	if (!nwa || nwa < start || nwa >= start + size)
		return -1;
	v->wo_gap = 0;
	switch (v->profile) {
	case 0x09:                                      /* CD-R */
		if (fixed == 0xFFFFFFFF) {
			trace("udf26: CD-R track in variable packets: read-only\n");
			return -1;
		}
		v->plen = (u8)(fixed ? fixed : 32);
		if (write_params(v, b, 1))
			return -1;
		break;
	case 0x11: case 0x14: case 0x15: case 0x16:     /* DVD-R, DVD-RW sequential, DVD-R DL */
		v->plen = 16;
		v->wo_gap = 16;
		if (write_params(v, b, 0))
			return -1;
		break;
	case 0x1B: case 0x2B:                           /* DVD+R */
		v->plen = 16;
		break;
	default:                                        /* BD-R, sequential */
		v->plen = 32;
		break;
	}
	if (v->plen != 16 && v->plen != 32)
		return -1;
	v->end = nwa;
	v->wo_top = start + size;
	v->wo_rw = 1;
	v->power_safe = setting("PowerSafe") != 0;     /* (see wo_rests in write.c) */
	trace("udf26: write-once, power-safe %u\n", v->power_safe);
	trace("udf26: write-once, profile %x: next writable %u, track %u+%u, packets of %u, gap %u\n",
	      v->profile, nwa, start, size, v->plen, v->wo_gap);
	return slow_down(v, b);
}

/* At mount: can this disc be written? If so, everything for it. */
int pkt_start(struct vol *v)
{
	if (v->wo) {                                    /* (write-once: if it cannot be written, its buffer stays) */
		if (v->sector != SECT || wo_start(v, v->pbuf)) {
			v->plen = 0;
			v->wo_rw = 0;
			v->end = v->wo;
			return -1;
		}
		trace("udf26: written in packets of %u sectors\n", v->plen);
		return 0;
	}
	v->pbuf = _PageAllocate(17, PG_SYS, 0, 0, 0, 0, NULL, PAGE_FIXED);      /* 64 KB, and a page for commands */
	if (!v->pbuf)
		return -1;
	v->pcmd = v->pbuf + 65536;
	v->pmax = 32;
	if (v->sector != SECT || probe(v, v->pbuf)) {
		pkt_end(v);
		return -1;
	}
	trace("udf26: written in packets of %u sectors\n", v->plen);
	return 0;
}

void pkt_end(struct vol *v)
{
	if (v->wo) {                                    /* its reads still go through pkt.c */
		v->plen = 0;
		v->wo_rw = 0;
		v->end = v->wo;
		return;
	}
	if (v->pbuf)
		_PageFree(v->pbuf, 0);
	v->pbuf = NULL;
	v->plen = 0;
}

/* The tray (and the button of the drive) stays closed while there is something to write. */
void pkt_hold(struct vol *v, int hold)
{
	u8 c[6];

	if (!v->plen || v->held == hold)
		return;
	memset(c, 0, sizeof(c));
	c[0] = 0x1E;
	c[4] = (u8)hold;
	scsi(v, c, 6, 0, NULL, 0, 30);
	v->held = (u8)hold;
}

/* ---- the flush ---- */

/* What a piece of the cache lacks, from the disc: beyond the end of the volume too. */
static int complete(struct vol *v, struct line *l)
{
	u32 ratio = v->vol.bits - v->sbits, i, k, n = PER >> ratio, bs = v->vol.bs, bad;

	for (i = 0; i < n && l->valid[0] >> i & 1; i++)
		;
	if (i == n)
		return 0;
	bad = pkt_read(v, AT(l->no), PER, v->pbuf);
	for (i = 0; i < n; i++) {
		if (l->valid[0] >> i & 1)
			continue;
		for (k = 0; bad && k < 1u << ratio; k++) {
			u32 at = (i << ratio) + k;
			if (!pkt_read(v, AT(l->no) + at, 1, v->pbuf + at * SECT))
				continue;
			if (v->sense >> 16 != 3)
				return E_READ_FAULT;            /* not unreadable: gone, or worse */
			trace("udf26: sector %u cannot be read: zeros\n", AT(l->no) + at);
			memset(v->pbuf + at * SECT, 0, SECT);
		}
		memcpy(l->data + i * bs, v->pbuf + i * bs, bs);
		l->valid[0] |= 1u << i;
	}
	return 0;
}

/* Write-once: what is on the disc, the core does not change again (it moves what changes). */
static void wo_frozen(struct vol *v)
{
	struct u26_app *a = v->rw.app;
	u32 f, ratio = v->vol.bits - v->sbits;

	if (!a)
		return;
	f = (v->end >> ratio) - (u32)v->vol.pmaps[a->phys].start;
	if (f > a->frozen && f <= a->nwa)
		a->frozen = f;
}

/* One packet to the disc, from piece no on; once more if it fails. */
static int put(struct vol *v, u32 no)
{
	struct line *a = line_of(v, no), *b = v->plen == 32 ? line_of(v, no + 1) : NULL;
	int i, err = E_WRITE_FAULT;
	u32 sense = 0;
	u8 *from;

	if (!a || (v->plen == 32 && !b))
		return E_WRITE_FAULT;
	if (v->closed && AT(no) >= v->end && (pkt_same(v) || reopen(v)))
		return E_WRITE_FAULT;
	if (v->wo_rw && AT(no) < v->end) {
		trace("udf26: write-once: sector %u is recorded (up to %u): refused\n", AT(no), v->end);
		return E_WRITE_PROTECT;
	}
	while (v->end < AT(no)) {                     /* (a DVD-RW: pbuf is free) */
		u32 fill = v->wo_rw ? v->plen : PER;    /* (write-once: whole packets; a CD's are fixed) */
		memset(v->pbuf, 0, fill * SECT);
		if (pkt_same(v))
			return E_WRITE_FAULT;
		if (transfer(v, 0x2A, 0, v->end, fill, v->pbuf)) {
			u32 nwa = v->wo_rw ? next_writable(v, v->pcmd + 128, NULL, NULL, NULL) : 0;
			if (nwa <= v->end || nwa > AT(no))
				return E_WRITE_FAULT;
			trace("udf26: write-once: the drive skipped from %u to %u (a linking block)\n", v->end, nwa);
			v->end = nwa;                   /* (a DVD-R: what the core left for it) */
			continue;
		}
		v->end += fill;
	}
	/* a write-once disc: tried for a few seconds (behind some adapters a drive's "buffer full, wait" comes
	   without its sense), and what the drive took is not sent again */
	for (i = 0; i < (v->wo_rw ? 20 : 2); i++) {
		err = pkt_same(v);
		if (err)
			break;
		if (i && v->wo_rw) {
			u32 w, nwa = next_writable(v, v->pcmd + 128, NULL, NULL, NULL);
			if ((sense & 0xFFFF00) == 0x052100 && nwa > AT(no)) {
				/* not written: the drive went past its address (a linking block) */
				trace("udf26: write-once: the drive skipped packet %u (it goes on at %u): not written\n",
				      AT(no), nwa);
				err = E_WRITE_FAULT;
				break;
			}
			if (nwa >= AT(no) + v->plen) {
				trace("udf26: write-once: packet at %u recorded after all (the drive goes on at %u)\n", AT(no), nwa);
				v->end = nwa;
				wo_frozen(v);
				return 0;
			}
			for (w = ms_now(); ms_now() - w < 250; )
				ilb.wait();
		}
		from = a->data;
		if (b) {
			from = v->pbuf;
			memcpy(from, a->data, LINE);
			memcpy(from + LINE, b->data, LINE);
		}
		v->sense = 0;
		if (!transfer(v, 0x2A, 0, AT(no), v->plen, from)) {
			if (i)
				trace("udf26: packet at %u written at try %u\n", AT(no), i + 1);
			if (v->wo_rw) {
				if (v->end < AT(no) + v->plen)
					v->end = AT(no) + v->plen;
				wo_frozen(v);
			} else if (v->end == AT(no)) {
				v->end += PER;
			}
			return 0;
		}
		err = E_WRITE_FAULT;
		sense = v->sense;
	}
	if (v->wo_rw) {
		u32 nwa = next_writable(v, v->pcmd + 128, NULL, NULL, NULL);
		trace("udf26: write-once: packet at %u not written (sense %x); the drive goes on at %u, we at %u\n",
		      AT(no), v->sense, nwa, v->end);
		if (nwa > v->end)
			v->end = nwa;                   /* (what it took is recorded: not again) */
		wo_frozen(v);
	}
	return err;
}

/* Are the two pieces from no on (a: the first; b: the second, or none) on the disc as they should?
 * after: bytes written after them; more than the drive's buffer holds, and what it answers comes from the disc also
 * without being forced to, which is twice as fast. */
static int check(struct vol *v, u32 no, struct line *a, struct line *b, u32 after)
{
	if (v->blind)
		return 1;
	if (transfer(v, 0x28, v->pbuffer && after > v->pbuffer + v->pbuffer / 4 + 131072 ? 0 : 8, AT(no), b ? 2 * PER : PER, v->pbuf)) {
		if (v->sense >> 16 != 5)
			return 0;
		trace("udf26: the drive does not read back from the disc: no verification\n");
		v->blind = 1;
		return 1;
	}
	return !memcmp(v->pbuf, a->data, LINE) && (!b || !memcmp(v->pbuf + LINE, b->data, LINE));
}

/* A write-once disc: what was written is recorded; where it goes on (a DVD-R's drive may skip a linking block). */
int pkt_commit(struct vol *v)
{
	u32 nwa;

	if (!v->wo_rw)
		return 0;
	if (record(v))
		return E_WRITE_FAULT;
	nwa = next_writable(v, v->pbuf, NULL, NULL, NULL);
	if (nwa > v->end)
		v->end = nwa;
	if (nwa > v->wo)
		v->wo = nwa;                            /* recorded up to there: read through pkt.c */
	trace("udf26: write-once: recorded up to %u\n", nwa);
	return 0;
}

/*
 * A write-once disc between commits: up to which sector the cache may go to
 * the disc. The core may still change any block from its frozen mark on (an
 * entry, a directory), so only what lies well before its next block goes:
 * the transfer being written and a packet more stay in memory. ~0: all.
 */
static u32 wo_safe(struct vol *v)
{
	struct u26_app *a = v->rw.app;
	u32 ratio = v->vol.bits - v->sbits, nwa, keep = 65536 / SECT + 2 * v->plen;

	if (!v->wo_rw || v->committing || !a)
		return 0xFFFFFFFF;
	if (v->wo_gap)
		return 0;       /* a DVD-R: its drive skips a linking block each time it stops, so all goes at the commit */
	nwa = ((u32)v->vol.pmaps[a->phys].start + a->nwa) << ratio;
	if (nwa < keep + v->wo_skew)
		return 0;
	return ((nwa - keep - v->wo_skew) & ~(u32)(v->plen - 1)) + v->wo_skew;     /* (packets from the track's start) */
}

/* The first changed piece from at on whose packet ends by safe. */
static struct line *dirty_upto(struct vol *v, u32 at, u32 safe)
{
	struct line *l = dirty_from(v, at);

	if (l && safe != 0xFFFFFFFF && AT(l->no & ~(v->plen / PER - 1)) + v->plen > safe)
		return NULL;
	return l;
}

/* Written up to safe: those pieces are clean, and the core does not change them again (it moves what changes). */
static void wo_written(struct vol *v, u32 safe)
{
	struct u26_app *a = v->rw.app;
	u32 ratio = v->vol.bits - v->sbits, f, at = 0;
	struct line *l;

	while ((l = dirty_from(v, at)) && AT(l->no) < safe) {
		l->dirty[0] = l->dirty[1] = 0;
		v->ndirty--;
		at = l->no + 1;
	}
	f = (safe >> ratio) - (u32)v->vol.pmaps[a->phys].start;
	if (f > a->frozen)
		a->frozen = f;
	trace("udf26: write-once: on the disc up to %u, frozen at %u\n", safe, a->frozen);
}

/* Every changed piece of the volume to the disc, and only then they are clean. */
int pkt_flush(struct vol *v)
{
	u32 step = v->plen / PER, at, packets = 0, again = 0, seen = 0, t = ms_now(), t1, t2, t3, safe = wo_safe(v);
	struct line *l;
	int err = 0;

	if (v->flushing)
		return E_WRITE_FAULT;
	if (!safe)
		return 0;                               /* (write-once: nothing may go yet) */
	v->flushing = 1;
	/* first every read, then every write: turning from one to the other takes a drive seconds */
	for (at = 0; !err && (l = dirty_upto(v, at, safe)); at = (l->no & ~(step - 1)) + step) {
		err = pkt_same(v);
		if (!err)
			err = complete(v, l);
		if (!err && step == 2) {
			struct line *o = line_need(v, l->no ^ 1);       /* stays: marked as changed */
			err = o ? complete(v, o) : E_NOT_ENOUGH_MEMORY;
		}
	}
	t1 = ms_now();
	for (at = 0; !err && (l = dirty_upto(v, at, safe)); at = (l->no & ~(step - 1)) + step, packets++) {
		u32 no = l->no & ~(step - 1);
		err = put(v, no);
		if (!err && v->wo_rw) {                 /* (write-once: on the disc for good, whatever comes after) */
			struct line *o;
			for (o = line_of(v, no); o; o = step == 2 && o->no == no ? line_of(v, no + 1) : NULL)
				if (o->dirty[0] | o->dirty[1]) {
					o->dirty[0] = o->dirty[1] = 0;
					v->ndirty--;
				}
		}
	}
	t2 = ms_now();
	if (!err && packets && !v->wo_rw && record(v))
		err = E_WRITE_FAULT;
	t3 = ms_now();
	/* (write-once: recorded by pkt_commit, and not checked: a packet cannot be written twice;
	   a SYNCHRONIZE CACHE here would make a DVD-R's drive skip a linking block in the middle) */
	for (at = 0; !err && !v->wo_rw && (l = dirty_from(v, at)); ) {
		u32 no = l->no & ~(step - 1);
		struct line *a = line_of(v, no), *b = line_of(v, no + 1);
		if (step == 1 && b && b->dirty[0] && check(v, no, a, b, (packets - seen - 2) * LINE)) {
			seen += 2;
			at = no + 2;                    /* two packets in one command: twice as fast */
			continue;
		}
		if (step == 1)
			b = NULL;
		if (!check(v, no, a, b, (packets - ++seen) * v->plen * SECT)) {
			again++;
			err = put(v, no);
			if (!err && (record(v) || !check(v, no, a, b, 0)))
				err = E_WRITE_FAULT;
		}
		at = no + step;
	}
	trace("udf26: %u packets written, %u twice: %d; ms: %u completed, %u written", packets, again, err, t1 - t, t2 - t1);
	trace(", %u recorded, %u verified\n", t3 - t2, ms_now() - t3);
	if (!err && safe != 0xFFFFFFFF) {
		wo_written(v, safe);
		v->failed = 0;
	} else if (!err) {
		all_clean(v);
		v->failed = 0;
	} else if (err == E_WRONG_DISK) {
		v->gone = 1;
	} else if (++v->failed >= 3) {                  /* not for ever: what could not be written is lost */
		v->writable = 0;
		all_clean(v);
	}
	if (err)
		v->err = err;
	v->flushing = 0;
	return err;
}
