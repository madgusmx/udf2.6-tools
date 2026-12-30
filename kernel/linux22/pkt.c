/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pkt.c - rewritable optical discs on Linux 2.2 and 2.0 (built there by
 * ../linux20, U26_L20): a block device with a cache of whole packets on top
 * of the drive. The same cache as ../linux24/pkt.c.
 *
 * The CD-ROM drivers of Linux 2.2 write nothing, and its CDROM_SEND_PACKET
 * is not in every kernel of it. The drive is found in the SCSI layer from
 * its sr device, and the commands go to it there (scsi_do_cmd), through
 * pages of our own that every host adapter can use; an IDE drive is in the
 * SCSI layer too with hdX=ide-scsi. A packet is 16 sectors on a DVD, a piece
 * of the cache; 32 on a BD or a CD-RW formatted in fixed packets, two pieces.
 * A flush completes the changed packets from the disc, writes them in
 * ascending order, has the drive record them, reads them back from the disc
 * (FORCE UNIT ACCESS) and compares; what differs is written once more.
 *
 * A DVD-RW formatted quickly is written in order past what it has ever held
 * (p->end): a gap is filled with zeros, and what was never written reads as
 * zeros. In that state drives say that the disc has no capacity, and old
 * systems do not take it: it is closed at the unmount, and opened again only
 * for a write past its end.
 *
 * An encrypted medium (LUKS2, opened by udf26-unlock) is seen through here
 * too, on an optical drive or any other device: the cache holds it as it is
 * inside the encryption.
 *
 * The request function of a 2.2 block device must not sleep: it wakes a
 * thread of the module, which serves the requests one after the other and
 * writes what nobody asked to be written. Flushes are done by whoever asks
 * for them; the cache of a disc is used by one at a time (p->lock).
 */
#include "udf26l22.h"
#include <linux/blk.h>
#include <linux/blkdev.h>
#include <linux/cdrom.h>
#include <linux/smp_lock.h>
#ifndef U26_L20
#include <asm/scatterlist.h>
#endif
#include "scsi.h"                               /* (drivers/scsi of the kernel's source) */
#include "hosts.h"

#ifdef U26_L20
/* a request whose buffers were taken: free again (as end_request of 2.0's blk.h ends) */
static void end_that_request_last(struct request *rq)
{
	if (rq->sem)
		up(rq->sem);
	rq->rq_status = RQ_INACTIVE;
	wake_up(&wait_for_request);
}
#else
/* exported by ll_rw_blk.c in every 2.2, but 2.2.7's blk.h declares it only for a driver with MAJOR_NR */
void end_that_request_last(struct request *req);
#endif

#define SECT    2048
#define LINE    32768                           /* a piece of the cache */
#define PER     (LINE / SECT)
#define ALL     0xFFFF                          /* every sector of one */
#define MAX_DEV 8
#define DIRTY_AGE 5                             /* seconds until it is written by itself */
#define NONE    0xFFFFFFFF
#define IOPAGES (2 * LINE / PAGE_SIZE)              /* what one command carries at most */

#define TOO_BIG (-2)                            /* not that much in one command */

struct line {
	u32 no, used;                           /* NONE: free */
	u16 valid, dirty;                       /* one bit per sector */
	u8 *data;
};

struct pkt {
	kdev_t dev;                             /* the mounted device */
	Scsi_Device *sd;                        /* its drive, NULL: a disk */
	u8 *io[IOPAGES];                        /* what a command carries, page by page */
	struct scatterlist sg[IOPAGES];
	struct buffer_head dbh[IOPAGES * (PAGE_SIZE / 2048)];    /* a disk's I/O */
	u32 iomax;                              /* bytes in one command */
	struct super_block *sb;
	int minor;
	struct semaphore lock;
	u32 blocks;                             /* of the disc */
	u16 profile;
	u8 plen;                                /* sectors in a packet */
	u8 writable, blind, suspect, flushing, failed, gone, known, wrote;
	u8 closed;                              /* a DVD-RW: to be opened again before it is written past its end */
	u32 end;                                /* sectors from here on were never written: in order only */
	u32 pbuffer;                            /* bytes the drive keeps */
	u32 pmax;                               /* sectors in one command */
	u32 sense;                              /* key << 16 | code << 8 | qualifier of the last command that failed, or 0 */
	u32 ident_at;
	u8 ident[512];                          /* what tells this disc from another */
	u8 *pbuf;                               /* 64 KB */
	u8 disk;                                /* no optical drive: through the buffer cache */
	struct xts *xts;                        /* encrypted; from here on, the volume in the medium: */
	u32 coff, cunit;                        /* its first sector; bytes encrypted at once */
	u64 ctweak;
	struct line *lines;
	u32 nlines, ndirty, clock;
	unsigned long first_dirty;              /* jiffies */
	int err;                                /* a flush nobody asked for failed: for the next that does */
};

static int speed;
MODULE_PARM(speed, "i");
#ifdef MODULE_PARM_DESC
MODULE_PARM_DESC(speed, "Write speed for optical discs: the fastest offered up to N times (0: the slowest offered)");
#endif

static int major;
static struct pkt *devs[MAX_DEV];
static struct semaphore devs_lock = MUTEX;
static struct wait_queue *work;                 /* the thread waits here */
static struct semaphore thread_done = MUTEX_LOCKED;
static int stop_thread;
static int sizes[MAX_DEV], blksizes[MAX_DEV], hardsects[MAX_DEV];

/* ---- commands ---- */

static void nap(unsigned long ticks)
{
	current->state = TASK_UNINTERRUPTIBLE;
	schedule_timeout(ticks);
}

/* One command, once. dir: 0 no data, 1 in, 2 out. 0, TOO_BIG or -1 (p->sense) */
static int command_once(struct pkt *p, const u8 *cdb, int n, int dir, void *buf, u32 len, int seconds);

/*
 * Linux 2.4's usb-storage takes an answer shorter than the allocation length
 * for a failed command: its sense says nothing wrong (key 0), but sr returns
 * EIO and no data ("CDROM (ioctl) error ... sense key None"). A BD in any
 * drive answers short, and any disc in some slim drives; nor does the
 * answer's own length field tell the real one. Such a read goes again with
 * the largest allocation length the drive fills: its whole answer. (As
 * src/io/mmc.c does for the programs.)
 */
static int command(struct pkt *p, const u8 *cdb, int n, int dir, void *buf, u32 len, int seconds)
{
	u8 c[12];
	u32 at, lo, hi, mid;
	int r = command_once(p, cdb, n, dir, buf, len, seconds);

	if (r != -1 || p->sense || dir != 1 || !buf || n > 12 || len < 2 || len > 0xFFFF)
		return r;
	switch (cdb[0]) {
	case 0x23: case 0x43: case 0x46: case 0x4A: case 0x51: case 0x52: at = 7; break;
	case 0xAD: at = 8; break;
	default: return r;
	}
	memcpy(c, cdb, n);
#define TRY(l) (c[at] = (u8)((l) >> 8), c[at + 1] = (u8)(l), !command_once(p, c, n, 1, buf, (l), seconds))
	if (!TRY(2))
		return -1;
	for (lo = 2, hi = len; hi - lo > 1; ) {
		mid = lo + (hi - lo) / 2;
		if (TRY(mid))
			lo = mid;
		else
			hi = mid;
	}
	if (!TRY(lo))
		return -1;
#undef TRY
	memset((u8 *)buf + lo, 0, len - lo);
	return 0;
}

static void command_done(Scsi_Cmnd *c)
{
	c->request.rq_status = RQ_SCSI_DONE;
	if (c->request.sem)
		up(c->request.sem);
}

/* As the kernel's own SCSI ioctls do it (drivers/scsi/scsi_ioctl.c) */
static int command_once(struct pkt *p, const u8 *cdb, int n, int dir, void *buf, u32 len, int seconds)
{
	Scsi_Device *sd = p->sd;
	Scsi_Cmnd *c;
	unsigned long flags;
	u32 i, pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
	u8 cmd[12], sense[16];
	void *data = NULL;
	int result, sg = 0;

	if (len > p->iomax)
		return TOO_BIG;
	memset(cmd, 0, sizeof(cmd));
	memcpy(cmd, cdb, n);
	for (i = 0; i < pages; i++) {
		u32 part = len - i * PAGE_SIZE < PAGE_SIZE ? len - i * PAGE_SIZE : PAGE_SIZE;

		if (dir == 2)
			memcpy(p->io[i], (u8 *)buf + i * PAGE_SIZE, part);
		else
			memset(p->io[i], 0, part);
		p->sg[i].address = (char *)p->io[i];
		p->sg[i].alt_address = NULL;
		p->sg[i].length = part;
	}
	if (pages == 1)
		data = p->io[0];
	else if (pages > 1)
		data = p->sg, sg = (int)pages;
	p->sense = 0;
	memset(sense, 0, sizeof(sense));
#ifdef U26_L20
	/* (as 2.0's scsi_ioctl.c: allocate_device may sleep, with interrupts on) */
	c = allocate_device(NULL, sd, 1);
	if (!c)
		return -1;
	save_flags(flags);
#else
	spin_lock_irqsave(&io_request_lock, flags);
	c = scsi_allocate_device(NULL, sd, 1);
	if (!c) {
		spin_unlock_irqrestore(&io_request_lock, flags);
		return -1;
	}
#endif
	{
		struct semaphore sem = MUTEX_LOCKED;

		c->request.sem = &sem;
		memset(c->sense_buffer, 0, sizeof(c->sense_buffer));
		c->use_sg = sg;
		scsi_do_cmd(c, cmd, data, len, command_done, seconds * HZ, 1);
		spin_unlock_irqrestore(&io_request_lock, flags);
		down(&sem);
		spin_lock_irqsave(&io_request_lock, flags);
		c->request.sem = NULL;
	}
	result = c->result;
	memcpy(sense, c->sense_buffer, sizeof(sense));
#ifdef U26_L20
	c->request.rq_status = RQ_INACTIVE;
#else
	scsi_release_command(c);
#endif
	if (!sd->was_reset && sd->scsi_request_fn)
		(*sd->scsi_request_fn)();
	wake_up(&sd->device_wait);
	spin_unlock_irqrestore(&io_request_lock, flags);
	if (result) {
		if ((sense[0] & 0x70) == 0x70)
			p->sense = (u32)(sense[2] & 15) << 16 | (u32)sense[12] << 8 | sense[13];
		return -1;
	}
	for (i = 0; dir == 1 && i < pages; i++)
		memcpy((u8 *)buf + i * PAGE_SIZE, p->io[i], p->sg[i].length);
	return 0;
}

/* The same, again while the drive is only getting ready */
static int scsi(struct pkt *p, const u8 *cdb, int n, int dir, void *buf, u32 len, int seconds)
{
	unsigned long end = jiffies + 300 * HZ;
	int i = 0, err;

	for (;;) {
		err = command(p, cdb, n, dir, buf, len, seconds);
		if (!err || err == TOO_BIG || !p->sense || time_after(jiffies, end))
			return err;
		if (p->sense >> 16 == 6) {
			p->suspect = 1;         /* another disc, or the drive was reset */
			if (++i > 5 || cdb[0] == 0x2A)
				return err;
		} else if ((p->sense & 0xFFFF00) == 0x020400) {
			nap(HZ / 10);
		} else {
			return err;
		}
	}
}

/* Until a long command that went on by itself is done */
static int wait_ready(struct pkt *p, int seconds)
{
	static const u8 ready[6] = { 0 };
	unsigned long end = jiffies + seconds * HZ;

	while (command(p, ready, 6, 0, NULL, 0, 10)) {
		/* some drives say "no medium" or "medium changed" while they work */
		u32 k = p->sense & 0xFFFF00;

		if ((k != 0x020400 && k != 0x023A00 && p->sense >> 16 != 6) || time_after(jiffies, end))
			return -1;
		nap(HZ / 4);
	}
	return 0;
}

static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static void put32(u8 *p, u32 v)
{
	p[0] = (u8)(v >> 24), p[1] = (u8)(v >> 16), p[2] = (u8)(v >> 8), p[3] = (u8)v;
}

/*
 * A disk (an encrypted image through loop, a partition): through buffers of
 * our own over the io pages, each piece waited for. Not through the buffer
 * cache: its dirty blocks would be written by kupdate and sync, and waiting
 * for them (fsync_dev) from the flush, which can run in a sync or an
 * umount, waited for the superblock those hold.
 */
#define DBH (IOPAGES * (PAGE_SIZE / SECT))

#ifndef U26_L20
static void disk_end_io(struct buffer_head *bh, int uptodate)
{
	mark_buffer_uptodate(bh, uptodate);
	unlock_buffer(bh);
}
#endif

static int disk_io(struct pkt *p, int write, u32 first, u32 count, u8 *buf)
{
	struct buffer_head *b[DBH];
	u32 n, i, per = PAGE_SIZE / SECT, max = p->iomax / SECT < DBH ? p->iomax / SECT : DBH;
	int err = 0;
	U26_TR("disk_io %d %lu %lu", write, (unsigned long)first, (unsigned long)count);

	for (; !err && count; count -= n, first += n, buf += n * SECT) {
		n = count < max ? count : max;
		for (i = 0; i < n; i++) {
			struct buffer_head *bh = &p->dbh[i];

			memset(bh, 0, sizeof(*bh));
			bh->b_dev = p->dev;
			bh->b_blocknr = first + i;
			bh->b_size = SECT;
			bh->b_count = 1;
			bh->b_data = (char *)p->io[i / per] + i % per * SECT;
#ifndef U26_L20
			bh->b_end_io = disk_end_io;     /* (2.0: the driver's end_request unlocks it) */
#endif
			if (write) {
				memcpy(bh->b_data, buf + i * SECT, SECT);
				bh->b_state = 1 << BH_Uptodate | 1 << BH_Dirty;
			}
			b[i] = bh;
		}
		ll_rw_block(write ? WRITE : READ, n, b);
		U26_TR("disk_io submitted");
		for (i = 0; i < n; i++) {
			wait_on_buffer(b[i]);
			if (!buffer_uptodate(b[i]))
				err = -1;
			else if (!write)
				memcpy(buf + i * SECT, b[i]->b_data, SECT);
		}
	}
	return err;
}

/* Sectors between the medium and what the cache holds; what is written is encrypted where it is */
static void crypt(struct pkt *p, int encrypt, u32 first, u32 count, u8 *buf)
{
	u64 iv = ((u64)first - p->coff) * (SECT / 512) + p->ctweak;
	u32 at;

	for (at = 0; p->xts && at < count * SECT; at += p->cunit)
		xts_unit(p->xts, encrypt, iv + at / 512, buf + at, p->cunit);
}

/* READ(10) or WRITE(10), in as many parts as there is memory for (the driver wants each in one piece) */
static int transfer(struct pkt *p, u8 op, u8 flags, u32 first, u32 count, u8 *buf)
{
	if (op == 0x2A)
		crypt(p, 1, first, count, buf);
	if (p->disk && disk_io(p, op == 0x2A, first, count, buf))
		return -1;
	if (p->disk) {
		if (op == 0x28)
			crypt(p, 0, first, count, buf);
		return 0;
	}
	while (count) {
		u32 n = count > p->pmax ? p->pmax : count;
		u8 c[10];
		int err;

		memset(c, 0, sizeof(c));
		c[0] = op, c[1] = flags, c[8] = (u8)n;
		put32(c + 2, first);
		err = scsi(p, c, 10, op == 0x28 ? 1 : 2, buf, n * SECT, 120);
		if (err == TOO_BIG && n > 1) {
			p->pmax = n / 2;
			continue;
		}
		if (err)
			return -1;
		if (op == 0x28)
			crypt(p, 0, first, n, buf);
		first += n;
		count -= n;
		buf += n * SECT;
	}
	return 0;
}

/* The drive's buffer to the disc: started, then asked after (drivers wait no more than half a minute for a command) */
static int record(struct pkt *p)
{
	u8 c[10] = { 0x35, 2 };

	if (p->disk)
		return 0;                       /* (each write was waited for) */
	if (!scsi(p, c, 10, 0, NULL, 0, 60))
		return wait_ready(p, 600);
	if (p->sense >> 16 != 5)
		return -1;
	c[1] = 0;
	return scsi(p, c, 10, 0, NULL, 0, 180);
}

/* Is it still our disc? Asked when there is reason to doubt. */
static int same_disc(struct pkt *p)
{
	if (!p->suspect || !p->known)
		return 0;
	if (transfer(p, 0x28, 0, p->ident_at, 1, p->pbuf) || memcmp(p->pbuf, p->ident, sizeof(p->ident))) {
		printk(KERN_ERR "udf26: the disc in the drive is not the one that was mounted\n");
		p->gone = 1;
		return -1;
	}
	p->suspect = 0;
	return 0;
}

/* ---- what is in the drive ---- */

/* The write speed: some drives take a disc for faster than it is and ruin
 * it. The slowest the drive offers, whatever it is (4x on DVD and BD if
 * the drive reports no speeds). */
static int slow_down(struct pkt *p, u8 *b)
{
	static const u8 get[12] = { 0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 16, 3, 0 };
	static const u8 page[10] = { 0x5A, 8, 0x2A, 0, 0, 0, 0, 0, 72, 0 };
	static const u8 set[12] = { 0xB6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 28, 0 };
	u32 base = p->profile >= 0x40 ? 4495 : p->profile >= 0x10 ? 1385 : 176, pick = 0, len, i, w, limit, any = 0;
	u32 x = speed > 0 && speed <= 64 ? speed : 0;

	limit = base * (x ? x : 64) + base / 10;
	memset(b, 0, 8 + 16 * 16);
	if (!scsi(p, get, 12, 1, b, 8 + 16 * 16, 30)) {
		len = be32(b) + 4;
		for (i = 8; i + 16 <= len && i + 16 <= 8 + 16 * 16; i += 16) {
			w = be32(b + i + 12);
			any |= w;
			if (w && w <= limit && (!pick || (x ? w > pick : w < pick)))
				pick = w;
		}
	}
	if (any && !pick) {
		printk(KERN_WARNING "udf26: the drive offers no write speed as low as %u kB/s for this disc\n", limit);
		return -1;
	}
	if (!pick)
		pick = base * (x ? x : base == 176 ? 64 : 4);       /* no speeds reported */
	memset(b, 0, 28);
	put32(b + 8, p->blocks - 1);
	put32(b + 12, NONE);                            /* reading: as fast as it can */
	put32(b + 16, 1000);                            /* per 1000 ms */
	put32(b + 20, pick);
	put32(b + 24, 1000);
	if (scsi(p, set, 12, 2, b, 28, 30)) {
		u8 cs[12];

		memset(cs, 0, sizeof(cs));
		cs[0] = 0xBB, cs[2] = cs[3] = 0xFF, cs[4] = (u8)(pick >> 8), cs[5] = (u8)pick;
		if (scsi(p, cs, 12, 0, NULL, 0, 30))
			return -1;
	}
	memset(b, 0, 72);
	if (!scsi(p, page, 10, 1, b, 72, 30)) {
		i = 8 + ((u32)b[6] << 8 | b[7]);
		if (i + 30 <= 72 && (b[i] & 0x3F) == 0x2A && b[i + 1] >= 28) {
			w = (u32)b[i + 28] << 8 | b[i + 29];
			p->pbuffer = ((u32)b[i + 12] << 8 | b[i + 13]) << 10;
			if (w > limit) {
				printk(KERN_WARNING "udf26: the drive keeps to %u kB/s: too fast for this disc\n", w);
				return -1;
			}
		}
	}
	return 0;
}

/* A CD-RW: incremental recording in fixed packets */
static int cd_packets(struct pkt *p, u8 *b)
{
	static const u8 get[10] = { 0x5A, 8, 5, 0, 0, 0, 0, 0, 72, 0 };
	u8 set[10], *m;
	u32 bd, n;

	memset(b, 0, 72);
	if (scsi(p, get, 10, 1, b, 72, 30))
		return -1;
	bd = (u32)b[6] << 8 | b[7];
	m = b + 8 + bd;
	if (bd > 48 || (m[0] & 0x3F) != 5 || 10 + bd + m[1] > 72)
		return -1;
	n = 2 + m[1];
	m[0] &= 0x7F;
	m[2] = (m[2] & 0x80) | 0x40;                    /* buffer underrun protection, incremental */
	m[3] = 0xC0 | 0x20 | 5;                         /* more sessions, fixed packets, data */
	m[4] = 8;                                       /* mode 1, 2048 bytes */
	m[5] = m[8] = 0;
	m[10] = m[11] = m[12] = 0;
	m[13] = p->plen;
	memmove(b + 8, m, n);
	memset(b, 0, 8);
	memset(set, 0, sizeof(set));
	set[0] = 0x55, set[1] = 0x10, set[8] = (u8)(8 + n);
	return scsi(p, set, 10, 2, b, 8 + n, 30);
}

/* How far a DVD-RW in restricted overwrite is written, and whether it is closed */
static void probe_order(struct pkt *p, u8 *b)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	static const u8 track[10] = { 0x52, 1, 0, 0, 0, 1, 0, 0, 36, 0 };
	static const u8 formats[10] = { 0x23, 0, 0, 0, 0, 0, 0, 0, 252, 0 };
	u32 start, next, size, full = 0;
	int complete, grow = 0, i;

	p->end = NONE;
	p->closed = 0;
	memset(b, 0, 64);
	if (scsi(p, disc, 10, 1, b, 34, 30))
		return;
	complete = (b[2] & 3) == 2;
	memset(b, 0, 36);
	if (scsi(p, track, 10, 1, b, 36, 30))
		return;
	start = be32(b + 8);
	next = be32(b + 12);
	size = be32(b + 24);
	if (!complete) {
		if (b[7] & 1 && next < start + size) {
			p->end = next;
			p->blocks = start + size;
		}
		return;
	}
	memset(b, 0, 252);
	if (!p->blocks || scsi(p, formats, 10, 1, b, 252, 30))
		return;
	for (i = 12; i + 8 <= 4 + b[3] && i + 8 <= 252; i += 8) {
		if (b[i + 4] >> 2 == 0x13)
			grow = 1;
		else if (b[i + 4] >> 2 == 0x10 && be32(b + i) > full)
			full = be32(b + i);
	}
	if (grow && p->blocks < full) {
		p->end = p->blocks;
		p->blocks = full;
		p->closed = 1;
	}
}

/*
 * A write-once DVD or BD (DVD-R, DVD-RW sequential, DVD+R, BD-R): Linux 2.4
 * knows of it only its first track (the size it read, CDROM_LAST_WRITTEN and
 * the multi-session ioctls), and the sessions after it, with the virtual
 * allocation table at the end of the last one, lie beyond. Its end, from the
 * drive: the last recorded block of the last track that has any, plus one.
 */
static u32 wo_end(struct pkt *p, u8 *b)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u8 track[10] = { 0x52, 1, 0, 0, 0, 0, 0, 0, 36, 0 };
	u32 last, t, start, nwa;

	memset(b, 0, 34);
	if (scsi(p, disc, 10, 1, b, 34, 30))
		return 0;
	last = (u32)b[11] << 8 | b[6];                 /* the last track of the last session */
	for (t = last; t >= 1 && t + 3 > last; t--) {
		track[4] = (u8)(t >> 8), track[5] = (u8)t;
		memset(b, 0, 36);
		if (scsi(p, track, 10, 1, b, 36, 30) || b[6] & 0x40)
			continue;                       /* blank: the one before */
		start = be32(b + 8);
		nwa = be32(b + 12);
		if (b[7] & 2 && be32(b + 28) >= start)  /* the last recorded address */
			return be32(b + 28) + 1;
		if (b[7] & 1)                           /* open: written up to the next writable address */
			return nwa > start ? nwa : 0;
		return start + be32(b + 24);            /* closed: all of it */
	}
	return 0;
}

/* 0: this device is of use for the disc */
static int probe(struct pkt *p, int write)
{
	static const u8 config[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
	static const u8 track[10] = { 0x52, 1, 0, 0, 0, 1, 0, 0, 36, 0 };
	static const u8 capacity[10] = { 0x25 };
	u32 size = 0, start = 0, fixed = 0, wo = 0;
	int stale;
	u8 *b = p->pbuf;

	memset(b, 0, 8);
	if (wait_ready(p, 60) || scsi(p, config, 10, 1, b, 8, 30))
		return -1;
	p->profile = (u16)(b[6] << 8 | b[7]);
	memset(b, 0, 36);
	if (!scsi(p, track, 10, 1, b, 36, 30)) {
		fixed = (b[6] & 0x30) == 0x30;
		start = be32(b + 8);
		size = be32(b + 20);
	}
	memset(b, 0, 8);
	if (!scsi(p, capacity, 10, 1, b, 8, 30) && be32(b))
		p->blocks = be32(b) + 1;
	/*
	 * The kernel takes the size of a disc when it finds the drive or sees
	 * the disc change. One that was open then (a DVD-RW just formatted) had
	 * none, and after it is closed the kernel still reads nothing of it.
	 */
	stale = (device_size(p->dev) >> 11) + 16 < p->blocks;
	p->end = NONE;
	switch (p->profile) {
	case 0x13:                                      /* DVD-RW, restricted overwrite */
		probe_order(p, b);
		p->plen = fixed && size ? (u8)size : 16;
		break;
	case 0x0A:                                      /* CD-RW */
		if (!fixed || (size != 16 && size != 32)) {
			if (write)
				printk(KERN_NOTICE "udf26: the CD-RW is not formatted in fixed packets (mkudf26 does it)\n");
			return -1;
		}
		p->plen = (u8)size;
		break;
	case 0x12: case 0x1A: case 0x2A:                /* DVD-RAM, DVD+RW (also of two layers) */
		p->plen = 16;
		break;
	case 0x43:                                      /* BD-RE */
		p->plen = 32;
		break;
	case 0x11: case 0x14: case 0x15: case 0x16:     /* DVD-R, DVD-RW sequential, DVD-R DL */
	case 0x1B: case 0x2B: case 0x41: case 0x42:     /* DVD+R, DVD+R DL, BD-R */
		wo = wo_end(p, b);
		if (!wo)
			goto other;                     /* (nothing the drive says: as before) */
		p->blocks = wo;
		p->end = wo;                            /* read here, up to the last recorded block */
		write = 0;                              /* (udf26fs writes them) */
		p->plen = 16;
		break;
	default:
	other:
		if (!p->xts || !p->blocks)
			return -1;
		write = 0;                              /* decrypted for reading */
		p->plen = 16;
	}
	if (!p->blocks || (!p->xts && !write && !stale && !wo && (p->end == NONE || p->closed)))
		return -1;                              /* the kernel reads it by itself */
	p->writable = write && (p->plen == 16 || p->plen == 32) && !(start & (p->plen - 1)) &&
		      !(p->profile == 0x0A && cd_packets(p, b)) && !slow_down(p, b);
	return p->writable || p->end != NONE || p->xts || stale || wo ? 0 : -1;
}

/* A disk, or a file in a loop device */
static int probe_disk(struct pkt *p, int write)
{
	kdev_t dev = p->dev;
	u64 n = device_size(dev) >> 11;
	U26_TR("probe_disk %d", write);

	p->disk = p->blind = 1;
	p->plen = PER;
	p->end = NONE;
	if (!n)
		return -1;
	set_blocksize(dev, SECT);
	p->blocks = (u32)n;
	p->writable = write && !is_read_only(dev);
	return 0;
}

/* What udf26-unlock says of the encryption */
static int set_key(struct pkt *p, const struct keyblob *k)
{
	if (((u32)k->data_offset & (SECT - 1)) || k->data_offset >> 43 || (k->sector_size != 512 && k->sector_size != 1024 && k->sector_size != SECT) ||
	    (k->key_size != 32 && k->key_size != 64) || !(p->xts = kmalloc(sizeof(*p->xts), GFP_KERNEL)))
		return -1;
	xts_key(p->xts, k->key, k->key_size);
	p->coff = (u32)(k->data_offset >> 11);
	p->cunit = k->sector_size;
	p->ctweak = k->iv_tweak;
	return 0;
}

/* A DVD-RW closed after a quick format, for writing again: as growisofs does it */
static int reopen(struct pkt *p)
{
	static const u8 c[6] = { 0x04, 0x11 };
	static const u8 par[12] = { 0, 2, 0, 8, 0, 0, 0, 0, 0x13 << 2, 0, 0, 16 };
	u32 end = p->end, blocks = p->blocks;

	memcpy(p->pbuf, par, 12);
	if (!wait_ready(p, 300) && !scsi(p, c, 6, 2, p->pbuf, 12, 120) && !wait_ready(p, 600)) {
		p->blocks = 0;
		probe_order(p, p->pbuf);
		if (!p->closed && p->end != NONE) {
			printk(KERN_INFO "udf26: closed DVD-RW opened to grow past block %u; "
			       "it is closed again at the unmount\n", p->end);
			return 0;
		}
	}
	printk(KERN_ERR "udf26: the closed DVD-RW could not be opened to write past its end (sense %x)\n", p->sense);
	p->end = end;
	p->blocks = blocks;
	p->closed = 1;
	return -1;
}

/* The volume is unmounted: the disc closed, if it was being written in order */
static void finish(struct pkt *p)
{
	static const u8 c[10] = { 0x5B, 1, 2 };

	if (p->profile != 0x13 || !p->wrote || p->closed || p->end == NONE || p->gone || same_disc(p))
		return;
	if (wait_ready(p, 300) || scsi(p, c, 10, 0, NULL, 0, 120) || wait_ready(p, 3600))
		printk(KERN_WARNING "udf26: the session of the DVD-RW could not be closed (sense %x): other systems "
		       "may not read it (udf-drive --close)\n", p->sense);
}

/* ---- the cache (p->lock held) ---- */

static int get_sectors(struct pkt *p, u32 first, u32 count, u8 *buf)
{
	u32 have = first >= p->end ? 0 : p->end - first, left = first >= p->blocks ? 0 : p->blocks - first;

	if (p->gone || same_disc(p))
		return -1;
	if (have > left)
		have = left;
	if (have > count)
		have = count;
	memset(buf + have * SECT, 0, (count - have) * SECT);    /* never written: zeros */
	return have ? transfer(p, 0x28, 0, first, have, buf) : 0;
}

static struct line *line_of(struct pkt *p, u32 no)
{
	u32 i;

	for (i = 0; i < p->nlines; i++)
		if (p->lines[i].no == no) {
			p->lines[i].used = ++p->clock;
			return &p->lines[i];
		}
	return NULL;
}

/* The first changed piece from no at on */
static struct line *dirty_from(struct pkt *p, u32 at)
{
	struct line *best = NULL;
	u32 i;

	for (i = 0; i < p->nlines; i++)
		if (p->lines[i].dirty && p->lines[i].no >= at && (!best || p->lines[i].no < best->no))
			best = &p->lines[i];
	return best;
}

/* Piece no; the oldest one that is not waiting to be written makes room */
static struct line *line_get(struct pkt *p, u32 no)
{
	struct line *l = line_of(p, no);
	u32 i;

	if (l)
		return l;
	for (i = 0; i < p->nlines; i++)
		if (!p->lines[i].dirty && (!l || p->clock - p->lines[i].used > p->clock - l->used))
			l = &p->lines[i];
	if (!l)
		return NULL;
	l->no = no;
	l->valid = 0;
	l->used = ++p->clock;
	return l;
}

/* What the piece lacks, from the disc. zero: what cannot be read is zeros (its packet is written anew) */
static int complete_line(struct pkt *p, struct line *l, int zero)
{
	u32 i, bad;

	if (l->valid == ALL)
		return 0;
	bad = get_sectors(p, l->no * PER, PER, p->pbuf);
	for (i = 0; i < PER; i++) {
		if (l->valid >> i & 1)
			continue;
		if (bad && get_sectors(p, l->no * PER + i, 1, p->pbuf + i * SECT)) {
			if (p->sense >> 16 != 3)
				return -1;              /* not unreadable: gone, or worse */
			if (!zero)
				continue;
			printk(KERN_WARNING "udf26: sector %u cannot be read: zeros\n", l->no * PER + i);
			memset(p->pbuf + i * SECT, 0, SECT);
		}
		memcpy(l->data + i * SECT, p->pbuf + i * SECT, SECT);
		l->valid |= 1 << i;
	}
	return 0;
}

/* One packet to the disc, from piece no on; once more if it fails */
static int put(struct pkt *p, u32 no)
{
	struct line *a = line_of(p, no), *b = p->plen == 32 ? line_of(p, no + 1) : NULL;
	u8 *from;
	int i;

	if (!a || (p->plen == 32 && !b))
		return -1;
	if (p->closed && no * PER + p->plen > p->end && (same_disc(p) || reopen(p)))
		return -1;
	p->wrote = 1;
	while (p->end < no * PER) {                     /* (a DVD-RW: pbuf is free) */
		u32 n = no * PER - p->end;

		if (n > PER - p->end % PER)
			n = PER - p->end % PER;
		memset(p->pbuf, 0, LINE);
		if (same_disc(p) || transfer(p, 0x2A, 0, p->end, n, p->pbuf))
			return -1;
		p->end += n;
	}
	for (i = 0; i < 2; i++) {
		if (same_disc(p))
			return -1;
		from = a->data;
		if (b || p->xts) {
			from = p->pbuf;
			memcpy(from, a->data, LINE);
			if (b)
				memcpy(from + LINE, b->data, LINE);
		}
		if (!transfer(p, 0x2A, 0, no * PER, p->plen, from)) {
			if (p->end != NONE && p->end < no * PER + p->plen)
				p->end = no * PER + p->plen;
			return 0;
		}
	}
	return -1;
}

/* Are the two pieces from no on (b: none) on the disc as they should?
 * after: bytes written after them; more than the drive's buffer holds, and
 * what it answers comes from the disc also without being forced to, which is
 * twice as fast. */
static int check(struct pkt *p, u32 no, struct line *a, struct line *b, u32 after)
{
	u8 fua = p->pbuffer && after > p->pbuffer + p->pbuffer / 4 + 131072 ? 0 : 8;

	if (p->blind)
		return 1;
	if (transfer(p, 0x28, fua, no * PER, b ? 2 * PER : PER, p->pbuf)) {
		if (p->sense >> 16 != 5)
			return 0;
		printk(KERN_NOTICE "udf26: the drive does not read back from the disc: no verification\n");
		p->blind = 1;
		return 1;
	}
	return !memcmp(p->pbuf, a->data, LINE) && (!b || !memcmp(p->pbuf + LINE, b->data, LINE));
}

/* Every changed packet to the disc, and only then they are clean */
static int flush(struct pkt *p)
{
	u32 step = p->plen / PER, at, packets = 0, again = 0, seen = 0, i;
	struct line *l;
	int err = 0;
	U26_TR("flush");

	if (!p->ndirty)
		return 0;
	if (p->flushing)
		return -1;
	p->flushing = 1;
	/* first every read, then every write: turning from one to the other takes a drive seconds */
	for (at = 0; !err && (l = dirty_from(p, at)); at = (l->no & ~(step - 1)) + step) {
		err = same_disc(p) || complete_line(p, l, 1);
		if (!err && step == 2) {
			struct line *o = line_get(p, l->no ^ 1);

			if (o && !o->dirty) {
				o->dirty = 1;           /* stays until the end */
				p->ndirty++;
			}
			err = !o || complete_line(p, o, 1);
		}
	}
	for (at = 0; !err && (l = dirty_from(p, at)); at = (l->no & ~(step - 1)) + step, packets++)
		err = put(p, l->no & ~(step - 1));
	if (!err && packets)
		err = record(p);
	for (at = 0; !err && (l = dirty_from(p, at)); ) {
		u32 no = l->no & ~(step - 1);
		struct line *a = line_of(p, no), *b = line_of(p, no + 1);

		if (step == 1 && b && b->dirty && check(p, no, a, b, (packets - seen - 2) * LINE)) {
			seen += 2;
			at = no + 2;                    /* two packets in one command: twice as fast */
			continue;
		}
		if (step == 1)
			b = NULL;
		if (!check(p, no, a, b, (packets - ++seen) * p->plen * SECT)) {
			int n = 4;                      /* a worn spot often takes the data at the second or third */

			again++;
			do {
				err = put(p, no) || record(p) || !check(p, no, a, b, 0);
			} while (err && --n && !p->gone);
		}
		at = no + step;
	}
	if (again)
		printk(KERN_NOTICE "udf26: %u of %u packets were written again\n", again, packets);
	if (err) {
		printk(KERN_ERR "udf26: the disc could not be written (sense %x)\n", p->sense);
		if (p->gone || ++p->failed >= 3) {      /* not for ever: what could not be written is lost */
			printk(KERN_ERR "udf26: giving up: the disc is read-only from now on, %u packets are lost\n",
			       p->ndirty / step);
			p->writable = 0;
		}
	}
	if (!err || !p->writable) {
		for (i = 0; i < p->nlines; i++)
			p->lines[i].dirty = 0;
		p->ndirty = 0;
		if (!err)
			p->failed = 0;
	}
	p->first_dirty = jiffies;
	p->flushing = 0;
	return err ? -1 : 0;
}

/* ---- the device ---- */

/* p->lock, and no writing of other pages for want of memory while we have it */
static unsigned long enter(struct pkt *p)
{
	unsigned long was = current->flags & PF_MEMALLOC;

	down(&p->lock);
	current->flags |= PF_MEMALLOC;
	return was;
}

static void leave(struct pkt *p, unsigned long was)
{
	if (!was)
		current->flags &= ~PF_MEMALLOC;
	up(&p->lock);
}

static int one_sector(struct pkt *p, int write, u32 s, u8 *data)
{
	struct line *l;
	u32 i = s % PER;

	if (write) {
		if (!p->writable)
			return -1;
		if (p->ndirty >= p->nlines / (p->plen == 32 ? 4 : 2) && flush(p)) {
			p->err = -EIO;
			if (!p->writable || p->ndirty >= p->nlines / 2 + p->nlines / 4)
				return -1;
		}
		if (!(l = line_get(p, s / PER)))
			return -1;
		memcpy(l->data + i * SECT, data, SECT);
		if (!p->ndirty)
			p->first_dirty = jiffies;
		if (!l->dirty)
			p->ndirty++;
		l->valid |= 1 << i;
		l->dirty |= 1 << i;
		p->sb->s_dirt = 1;
		return 0;
	}
	if (!(l = line_get(p, s / PER)))
		return -1;
	if (!(l->valid >> i & 1) && (complete_line(p, l, 0) || !(l->valid >> i & 1)))
		return -1;
	memcpy(data, l->data + i * SECT, SECT);
	return 0;
}

/*
 * The requests of the block device. Linux 2.2 has one pool of requests for
 * every device: a sync can fill it with ours, and then the thread, which
 * needs requests of its own to reach an image or a disk below (loop, IDE),
 * would wait for itself. So pkt_request() takes the buffers off each
 * request and frees the request at once; the thread serves the buffers
 * from these two lists (io_request_lock), reads first.
 */
static struct buffer_head *rd_first, *rd_last, *wr_first, *wr_last;

static void queue_bh(struct buffer_head *bh, int write)
{
	struct buffer_head **first = write ? &wr_first : &rd_first, **last = write ? &wr_last : &rd_last;

	bh->b_reqnext = NULL;
	if (*first)
		(*last)->b_reqnext = bh;
	else
		*first = bh;
	*last = bh;
}

/* the next buffer to serve, NULL: none; *write: what it asks */
static struct buffer_head *take_bh(int *write)
{
	struct buffer_head *bh;

	spin_lock_irq(&io_request_lock);
	if ((bh = rd_first)) {
		rd_first = bh->b_reqnext;
		*write = 0;
	} else if ((bh = wr_first)) {
		wr_first = bh->b_reqnext;
		*write = 1;
	}
	if (bh)
		bh->b_reqnext = NULL;
	spin_unlock_irq(&io_request_lock);
	return bh;
}

static int bh_waiting(void)
{
	int any;

	spin_lock_irq(&io_request_lock);
	any = rd_first || wr_first;
	spin_unlock_irq(&io_request_lock);
	return any;
}

/* One buffer, in the thread (devs_lock held). 0: done */
static int serve(struct buffer_head *bh, int write)
{
	struct pkt *p = MINOR(bh->b_rdev) < MAX_DEV ? devs[MINOR(bh->b_rdev)] : NULL;
	u32 s, n, i;
	int err = !p || bh->b_rsector % (SECT / 512) || bh->b_size % SECT;
	unsigned long was;
	U26_TR("serve %d %lu %lu", write, bh->b_rsector, bh->b_size);

	if (err)
		return -1;
	s = bh->b_rsector / (SECT / 512) + p->coff;
	n = bh->b_size / SECT;
	was = enter(p);
	for (i = 0; !err && i < n; i++)
		err = one_sector(p, write, s + i, (u8 *)bh->b_data + i * SECT);
	leave(p, was);
	return err;
}

/* blk_dev[major].request_fn: io_request_lock held, and nothing here may sleep */
static void pkt_request(void)
{
	struct request *rq;
	struct buffer_head *bh, *next;

	while ((rq = blk_dev[major].current_request) && rq != &blk_dev[major].plug) {
		blk_dev[major].current_request = rq->next;
		for (bh = rq->bh; bh; bh = next) {
			next = bh->b_reqnext;
			U26_TR("request %d %lu", rq->cmd, bh->b_rsector);
			if (rq->cmd == READ || rq->cmd == READA || rq->cmd == WRITE)
				queue_bh(bh, rq->cmd == WRITE);
			else
				U26_BH_DONE(bh, 0);
		}
		rq->bh = rq->bhtail = NULL;
		end_that_request_last(rq);
	}
	wake_up(&work);
}

int pkt_flush(struct pkt *p)
{
	unsigned long was = enter(p);
	int err = flush(p) ? -EIO : p->err;

	p->err = 0;
	leave(p, was);
	return err;
}

/* What has waited DIRTY_AGE seconds to be written, to the disc */
static void age(void)
{
	unsigned long was;
	int i;

	down(&devs_lock);
	for (i = 0; i < MAX_DEV; i++) {
		struct pkt *p = devs[i];

		if (!p || !p->ndirty)
			continue;
		p->sb->s_dirt = 1;                      /* sync(2) has something to do */
		if (time_after(jiffies, p->first_dirty + DIRTY_AGE * HZ)) {
			was = enter(p);
			if (flush(p))
				p->err = -EIO;
			leave(p, was);
		}
	}
	up(&devs_lock);
}

/* The module's thread: the requests of the block device, one after the other, and what ages */
static int pkt_thread(void *unused)
{
	struct wait_queue wait = { current, NULL };
	unsigned long last = jiffies;
	struct buffer_head *bh;
	int err, write;

	lock_kernel();                          /* (as the kernel's own threads of 2.2; 2.0: nfsiod) */
	exit_mm(current);
	current->session = 1;
	current->pgrp = 1;
	strcpy(current->comm, "udf26");
#ifdef U26_L20
	current->blocked = ~0UL;
	current->signal = 0;
#else
	spin_lock_irq(&current->sigmask_lock);
	sigfillset(&current->blocked);
	recalc_sigpending(current);
	spin_unlock_irq(&current->sigmask_lock);
#endif
	while (!stop_thread) {
		add_wait_queue(&work, &wait);
		current->state = TASK_INTERRUPTIBLE;
		if (!bh_waiting() && !stop_thread)
			schedule_timeout(HZ);
		current->state = TASK_RUNNING;
		remove_wait_queue(&work, &wait);
		while ((bh = take_bh(&write))) {
			down(&devs_lock);
			err = serve(bh, write);
			up(&devs_lock);
			if (err)
				printk(KERN_ERR "udf26: I/O error, sector %lu\n", bh->b_rsector);
			spin_lock_irq(&io_request_lock);
			U26_BH_DONE(bh, !err);
			spin_unlock_irq(&io_request_lock);
		}
		if (time_after(jiffies, last + HZ)) {
			age();
			last = jiffies;
		}
	}
	unlock_kernel();
	up(&thread_done);
	return 0;
}

/* Is it an optical drive? */
int pkt_optical(kdev_t dev)
{
	if (MAJOR(dev) == SCSI_CDROM_MAJOR)
		return 1;
#ifdef CDROM_GET_CAPABILITY
	return dev_ioctl(dev, CDROM_GET_CAPABILITY, 0) > 0;
#elif defined(U26_L20)
	{
		/* an IDE CD-ROM (ide-cd) knows the table of contents; a disk says EINVAL */
		struct cdrom_tochdr h;
		int r = dev_ioctl(dev, CDROMREADTOCHDR, (unsigned long)&h);

		return r != -EINVAL && r != -ENOTTY && r != -ENOSYS;
	}
#else
	return 0;
#endif
}

/* The drive of an sr device in the SCSI layer */
static Scsi_Device *find_drive(kdev_t dev)
{
	struct {
		u32 dev_id, host_unique_id;
	} idlun;
	struct Scsi_Host *h;
	Scsi_Device *sd;
	int host = -1;

	if (dev_ioctl(dev, SCSI_IOCTL_GET_IDLUN, (unsigned long)&idlun) ||
	    dev_ioctl(dev, SCSI_IOCTL_GET_BUS_NUMBER, (unsigned long)&host))
		return NULL;
#ifdef U26_L20
	(void)h;
	for (sd = scsi_devices; sd; sd = sd->next)      /* (2.0: one list of every device) */
		if (sd->host->host_no == host && sd->id == (idlun.dev_id & 0xFF) &&
		    sd->lun == (idlun.dev_id >> 8 & 0xFF) && sd->channel == (idlun.dev_id >> 16 & 0xFF))
			return sd;
#else
	for (h = scsi_hostlist; h; h = h->next)
		for (sd = h->host_no == host ? h->host_queue : NULL; sd; sd = sd->next)
			if (sd->id == (idlun.dev_id & 0xFF) && sd->lun == (idlun.dev_id >> 8 & 0xFF) &&
			    sd->channel == (idlun.dev_id >> 16 & 0xFF))
				return sd;
#endif
	return NULL;
}

/* Our pages for the commands: below 16 MB if the host adapter reaches no further */
static int io_pages(struct pkt *p)
{
	int gfp = GFP_KERNEL | (p->sd && p->sd->host->unchecked_isa_dma ? GFP_DMA : 0);
	u32 n = IOPAGES, i;

	if (p->sd && p->sd->host->sg_tablesize < n)
		n = p->sd->host->sg_tablesize ? p->sd->host->sg_tablesize : 1;
	for (i = 0; i < n; i++)
		if (!(p->io[i] = (u8 *)__get_free_page(gfp)))
			return -1;
	p->iomax = n * PAGE_SIZE;
	p->pmax = p->iomax / SECT;
	return 0;
}

static void drop(struct pkt *p)
{
	u32 i;

	for (i = 0; i < IOPAGES; i++)
		if (p->io[i])
			free_page((unsigned long)p->io[i]);
	for (i = 0; i < p->nlines; i++)
		vfree(p->lines[i].data);
	big_free(p->lines);
	if (p->xts) {
		memset(p->xts, 0, sizeof(*p->xts));
		kfree(p->xts);
	}
	if (p->pbuf)
		vfree(p->pbuf);
	kfree(p);
}

struct pkt *pkt_attach(struct super_block *sb, int write, const struct keyblob *key, kdev_t *dev)
{
	struct pkt *p = NULL;
	u32 n;
	int i, m = -1, optical = pkt_optical(sb->s_dev);

	down(&devs_lock);
	for (i = 0; i < MAX_DEV; i++) {
		if (devs[i] && devs[i]->dev == sb->s_dev) {
			up(&devs_lock);
			return ERR_PTR(-EBUSY);
		}
		if (!devs[i])
			m = i;
	}
	if (m < 0 || !(p = kmalloc(sizeof(*p), GFP_KERNEL)))
		goto out;
	memset(p, 0, sizeof(*p));
	p->dev = sb->s_dev;
	p->sb = sb;
	p->minor = m;
	p->clock = 1;
	sema_init(&p->lock, 1);
	if (optical && !(p->sd = find_drive(p->dev))) {
		printk(KERN_NOTICE "udf26: the drive is not in the SCSI layer: read through its own driver, "
		       "read-only%s\n", MAJOR(p->dev) == SCSI_CDROM_MAJOR ? "" : " (an IDE drive is written with hdX=ide-scsi)");
		goto fail;
	}
	p->pbuf = vmalloc(2 * LINE);
	if (!p->pbuf || io_pages(p) || (key && set_key(p, key)) ||
	    (optical ? probe(p, write) : probe_disk(p, write)) || p->coff >= p->blocks)
		goto fail;
	if (key && key->data_size && key->data_size >> 11 < p->blocks - p->coff)
		p->blocks = p->coff + (u32)(key->data_size >> 11);
	p->suspect = 0;                                 /* (a drive always says once that the disc is new) */

	/* a sixteenth of the memory, from 512 KB (a machine of 8 MB) to 16 MB */
	{
		struct sysinfo si;              /* (2.2.7 does not export num_physpages) */

		si_meminfo(&si);                /* totalram in bytes, on 2.2 */
		n = (si.totalram >> PAGE_SHIFT) / (16 * (LINE / PAGE_SIZE));
	}
	n = n < 16 ? 16 : n > 512 ? 512 : n;
	p->lines = big_alloc(n * sizeof(*p->lines), GFP_KERNEL);
	for (; p->lines && p->nlines < n; p->nlines++) {
		p->lines[p->nlines].no = NONE;
		if (!(p->lines[p->nlines].data = vmalloc(LINE)))
			break;
	}
	if (p->nlines < 16)
		goto fail;
	n = pkt_blocks(p);
	sizes[m] = n > 0x3FFFFFFF ? 0x7FFFFFFF : n * (SECT / 1024);
	blksizes[m] = hardsects[m] = SECT;
	devs[m] = p;
	*dev = MKDEV(major, m);
	printk(KERN_INFO "udf26: disc profile %x, %u blocks%s, packets of %u, %u KB of cache%s%s\n", p->profile, n,
	       p->xts ? ", encrypted" : "", p->plen, p->nlines * (LINE >> 10), p->writable ? "" : ", read-only",
	       p->end == NONE ? "" : p->closed ? ", closed" : ", written in order");
	goto out;
fail:
	drop(p);
	p = key ? ERR_PTR(-EINVAL) : NULL;
out:
	up(&devs_lock);
	return p;
}

int pkt_writable(struct pkt *p)
{
	return p->writable;
}

int pkt_write(struct pkt *p)
{
	u32 blocks = p->blocks;
	unsigned long was;

	if (p->writable)
		return 0;
	was = enter(p);
	if (p->disk)
		p->writable = !is_read_only(p->dev);
	else if (probe(p, 1))
		p->writable = 0;
	p->blocks = blocks;
	leave(p, was);
	return p->writable ? 0 : -EROFS;
}

u32 pkt_blocks(struct pkt *p)
{
	return p->blocks - p->coff;
}

/* Block at (of 2048 bytes) tells this disc from another */
void pkt_know(struct pkt *p, u32 at)
{
	unsigned long was = enter(p);

	at += p->coff;
	if (!get_sectors(p, at, 1, p->pbuf)) {
		memcpy(p->ident, p->pbuf, sizeof(p->ident));
		p->ident_at = at;
		p->known = 1;
	}
	leave(p, was);
}

int pkt_detach(struct pkt *p)
{
	int err = pkt_flush(p);
	unsigned long was = enter(p);

	finish(p);
	leave(p, was);
	down(&devs_lock);
	devs[p->minor] = NULL;
	invalidate_buffers(MKDEV(major, p->minor));
	up(&devs_lock);
	drop(p);
	return err;
}

/* Nobody opens it: super.c reads and writes it, and asks its size */
static int pkt_ioctl(struct inode *in, struct file *f, unsigned int cmd, unsigned long arg)
{
	if (!in || MINOR(in->i_rdev) >= MAX_DEV)
		return -ENODEV;
#ifdef U26_L20
	if (cmd == BLKGETSIZE) {                /* (2.0's put_user gives nothing back) */
		put_user((long)sizes[MINOR(in->i_rdev)] * 2, (long *)arg);
		return 0;
	}
#else
	if (cmd == BLKGETSIZE)
		return put_user((long)sizes[MINOR(in->i_rdev)] * 2, (long *)arg);
#endif
	return -EINVAL;
}

static struct file_operations pkt_fops = {
	read:   block_read,
	write:  block_write,
	ioctl:  pkt_ioctl,
	fsync:  block_fsync,
};

int pkt_init(void)
{
	int err = register_blkdev(0, "udf26", &pkt_fops);

	if (err < 0)
		return err;
	major = err;
	blk_size[major] = sizes;
	blksize_size[major] = blksizes;
	hardsect_size[major] = hardsects;
	read_ahead[major] = 0;
	blk_dev[major].request_fn = pkt_request;
	stop_thread = 0;
	if (kernel_thread(pkt_thread, NULL, CLONE_FS | CLONE_FILES | CLONE_SIGHAND) < 0) {
		stop_thread = 1;                /* (no thread to wait for) */
		pkt_exit();
		return -ENOMEM;
	}
	return 0;
}

void pkt_exit(void)
{
	if (!stop_thread) {
		stop_thread = 1;
		wake_up(&work);
		down(&thread_done);
	}
	unregister_blkdev(major, "udf26");
	blk_dev[major].request_fn = NULL;
	blk_size[major] = NULL;
	blksize_size[major] = NULL;
	hardsect_size[major] = NULL;
}
