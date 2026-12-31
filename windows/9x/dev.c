/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev.c - the disk, through the I/O supervisor, and the cache: pieces of
 * LINE bytes shared by every volume, for metadata and data alike, written
 * back later. Its memory grows as it is used, up to a part of the machine's.
 */
#include "udf26w9x.h"

static struct link lru;                         /* next: the most recently used */
static u32 nlines, max_lines;
static u8 *bounce;                              /* LINE bytes, for what is not whole */

/* What went wrong, for a program. */
static int ior_error(u32 status, u32 func)
{
	switch (status) {
	case 0x1F:
		return E_WRITE_PROTECT;
	case 0x18: case 0x20: case 0x17:
		return E_NOT_READY;
	case 0x19: case 0x2A:
		return E_WRONG_DISK;
	case 0x14: case 0x10: case 0x1A: case 0x1C:
		return E_CRC;
	}
	return func == IOR_WRITE ? E_WRITE_FAULT : E_READ_FAULT;
}

/* An I/O packet for the volume; *iop: what io_free_packet takes. */
static struct ior *new_ior(struct vol *v, u32 func, u8 **iop)
{
	struct vrp *p = v->vrp;
	struct isp_iop c;
	struct ior *r;

	memset(&c, 0, sizeof(c));
	c.func = ISP_CREATE_IOP;
	c.size = (u16)(p->max_req + 8 * p->max_sgd);
	c.delta = p->delta_to_ior;
	c.flags = ISP_MUST_SUCCEED;
	ilb.service(&c);
	if (c.result || !c.iop)
		return NULL;
	*iop = c.iop;
	r = (struct ior *)(c.iop + p->delta_to_ior);
	memset(r, 0, sizeof(*r));
	r->func = (u16)func;
	r->client = p->delta_to_ior;
	r->vol = p;
	r->sgd = r + 1;
	r->drive = v->drive;
	return r;
}

void free_iop(u8 *iop)
{
	struct isp_free f;

	f.func = ISP_DEALLOC_MEM;
	f.result = 0;
	f.p = iop;
	ilb.service(&f);
}

/* A request of MS-DOS (INT 21h, AX 44xx) about the drive, for its drivers. */
int dev_ioctl(struct vol *v, struct ioreq *q)
{
	u32 *c = (u32 *)q->a2.ul;                       /* the registers: EDI ESI EBP - EBX EDX ECX EAX */
	struct ior *r;
	u8 *iop;
	int err;

	r = new_ior(v, IOR_GEN_IOCTL, &iop);
	if (!r)
		return E_NOT_ENOUGH_MEMORY;
	r->flags = IORF_SYNC_COMMAND | IORF_VERSION_002 | ((q->options & 1) ? 0 : IORF_16BIT_IOCTL);
	r->usage[0] = (c[4] & 0xFFFF) | c[7] << 16;     /* drive; function */
	r->usage[1] = c[6] & 0xFFFF;
	r->usage[2] = (q->options & 1) ? (u32)q->data : (u32)client_ds_dx(c);
	r->usage[3] = (u32)c;
	ios_send(r, v->vrp->device);
	err = r->status >= 0x10 ? (int)(r->usage[4] & 0xFFFF) : 0;
	c[7] = (c[7] & 0xFFFF0000) | (r->usage[4] & 0xFFFF);
	if (r->status >= 0x10 && !err)
		err = E_INVALID_FUNCTION;
	free_iop(iop);
	return err;
}

static int transfer(struct vol *v, u32 func, u32 sector, u32 count, u8 *buf)
{
	struct vrp *p = v->vrp;
	struct ior *r;
	u32 status;
	u8 *iop;

	r = new_ior(v, func, &iop);
	if (!r)
		return 0x1D;
	r->flags = IORF_VERSION_002 | IORF_HIGH_PRIORITY | IORF_SYNC_COMMAND;
	r->start = sector;
	r->count = count;
	r->buffer = buf;
	if (!v->mounted || !(p->demand & VRP_REMOVABLE))
		r->flags |= IORF_BYPASS_VOLTRK;         /* the volume tracker would ask who mounted it before us */
	if (p->demand & VRP_REMOVABLE) {
		r->start += p->partition;
	} else {
		r->flags |= IORF_LOGICAL_START;
	}
	if (ilb.criteria(r))
		r->flags |= IORF_DOUBLE_BUFFER;
	trace("udf26: ior %x %u at %u flags %x buf %x\n", func, count, r->start, r->flags, (u32)buf);
	if (!(irq_on() & 0x200))                        /* a synchronous request ends on an interrupt */
		trace("udf26: request with interrupts off\n");
	ios_send(r, p->device);
	status = r->status;
	trace("udf26: ior done %x\n", status);
	free_iop(iop);
	return status;
}

/*
 * count sectors, from the volume's first; buf: pinned. 0 or an error.
 * (Disks that Windows reaches through MS-DOS, in its "compatibility mode",
 * answer 1Ch, not formatted, whenever a partition has no FAT.)
 */
int dev_io(struct vol *v, u32 func, u32 sector, u32 count, u8 *buf)
{
	u32 status;

	status = transfer(v, func, sector, count, buf);

	if (status >= 0x10) {
		trace("udf26: %s of %u at %u: status %x\n", func == IOR_WRITE ? "write" : "read", count, sector, status);
		return ior_error(status, func);
	}
	return 0;
}

int cache_start(void)
{
	u32 pages = _GetFreePageCount(0);

	lru.next = lru.prev = &lru;
	/* a tenth of what is free, between 256 KB and 32 MB */
	max_lines = pages / (10 * (LINE >> 12));
	if (max_lines < 8)
		max_lines = 8;
	if (max_lines > 1024)
		max_lines = 1024;
	bounce = _PageAllocate(LINE >> 12, PG_SYS, 0, 0, 0, 0, NULL, PAGE_FIXED);
	trace("udf26: %u free pages, up to %u KB of cache\n", pages, max_lines * (LINE >> 10));
	return bounce != NULL;
}

static void lru_out(struct line *l)
{
	l->lru.prev->next = l->lru.next;
	l->lru.next->prev = l->lru.prev;
}

static void lru_first(struct line *l)
{
	l->lru.next = lru.next;
	l->lru.prev = &lru;
	lru.next->prev = &l->lru;
	lru.next = &l->lru;
}

#define BIT(m, i) ((m)[(i) >> 5] >> ((i) & 31) & 1)
#define SET(m, i) ((m)[(i) >> 5] |= 1u << ((i) & 31))

/* A line's changed blocks to the disc, those in a row together. */
static int line_write(struct line *l)
{
	struct vol *v = l->v;
	u32 n = LINE >> v->vol.bits, i, k, ratio = v->vol.bits - v->sbits;
	int err = 0, one;

	for (i = 0; i < n; i = k) {
		k = i + 1;
		if (!BIT(l->dirty, i))
			continue;
		while (k < n && BIT(l->dirty, k))
			k++;
		one = dev_io(v, IOR_WRITE, (l->no * n + i) << ratio, (k - i) << ratio, l->data + (i << v->vol.bits));
		if (one)
			err = one;
	}
	if (err) {
		v->err = err;
		return err;
	}
	l->dirty[0] = l->dirty[1] = 0;
	v->ndirty--;
	return 0;
}

/* Everything changed, in the order of the disc. */
int cache_flush(struct vol *v)
{
	u32 at = 0;
	int err = 0, one;

	if (v->plen)
		return v->ndirty ? pkt_flush(v) : 0;
	while (v->ndirty) {
		struct line *best = NULL;
		struct link *k;
		for (k = lru.next; k != &lru; k = k->next) {
			struct line *l = (struct line *)k;
			if (l->v == v && (l->dirty[0] | l->dirty[1]) && l->no >= at && (!best || l->no < best->no))
				best = l;
		}
		if (!best)
			break;
		one = line_write(best);
		if (one)
			err = one;
		at = best->no + 1;
	}
	return err;
}

/* Nothing of this volume any more, written or not. */
void cache_drop(struct vol *v)
{
	struct link *k;

	for (k = lru.next; k != &lru; k = k->next) {
		struct line *l = (struct line *)k;
		if (l->v == v)
			l->v = NULL;
	}
	v->ndirty = 0;
}

/* These blocks belong to nobody now: no use in writing them. */
void cache_forget(struct vol *v, u64 blk, u32 n)
{
	u32 per = LINE >> v->vol.bits;
	struct link *k;

	for (k = lru.next; k != &lru; k = k->next) {
		struct line *l = (struct line *)k;
		u32 i, was;
		if (l->v != v || (u64)(l->no + 1) * per <= blk || (u64)l->no * per >= blk + n)
			continue;
		was = l->dirty[0] | l->dirty[1];
		for (i = 0; i < per; i++)
			if ((u64)l->no * per + i - blk < n)
				l->dirty[i >> 5] &= ~(1u << (i & 31));
		if (was && !(l->dirty[0] | l->dirty[1]))
			v->ndirty--;
	}
}

/* The line no of v; a used one makes room if there must be. */
static struct line *line_get(struct vol *v, u32 no)
{
	struct link *k;
	struct line *l = NULL;

	for (k = lru.next; k != &lru; k = k->next) {
		l = (struct line *)k;
		if (l->v == v && l->no == no) {
			lru_out(l);
			lru_first(l);
			return l;
		}
	}
	if (nlines < max_lines && (l = zalloc(sizeof(*l)))) {
		l->data = _PageAllocate(LINE >> 12, PG_SYS, 0, 0, 0, 0, NULL, PAGE_FIXED);
		if (l->data) {
			nlines++;
			lru_first(l);
		} else {
			zfree(l);
			l = NULL;
			max_lines = nlines;
		}
	} else {
		l = NULL;
	}
	if (!l) {
		for (k = lru.prev; k != &lru; k = k->prev) {
			l = (struct line *)k;
			if (!l->v || !(l->dirty[0] | l->dirty[1]))
				break;
		}
		if (k == &lru) {                        /* everything is waiting to be written */
			if (k->prev == &lru) {
				v->err = E_NOT_ENOUGH_MEMORY;
				return NULL;
			}
			l = (struct line *)lru.prev;
			cache_flush(l->v);
			if (l->dirty[0] | l->dirty[1]) {
				v->err = E_WRITE_FAULT;
				return NULL;
			}
		}
		lru_out(l);
		lru_first(l);
	}
	l->v = v;
	l->no = no;
	l->valid[0] = l->valid[1] = l->dirty[0] = l->dirty[1] = 0;
	return l;
}

static int read_in(struct vol *v, u32 sector, u32 count, u8 *buf)
{
	return v->plen || v->wo ? pkt_read(v, sector, count, buf) : dev_io(v, IOR_READ, sector, count, buf);
}

/* What the line lacks, from the disc; block i is the one that matters. */
static int line_read(struct line *l, u32 i)
{
	struct vol *v = l->v;
	u32 n = LINE >> v->vol.bits, ratio = v->vol.bits - v->sbits, k, bs = v->vol.bs;
	s64 first = (s64)l->no * n - v->lpad;          /* (write-once: pieces start lpad blocks early) */
	u64 left;
	u8 *to = (l->valid[0] | l->valid[1]) ? bounce : l->data;
	int err;

	if (first < 0) {                                /* before the disc's first block: zeros */
		for (k = 0; k < (u32)-first; k++) {
			memset(l->data + k * bs, 0, bs);
			SET(l->valid, k);
		}
		if (i < k)
			return 0;
	}
	left = v->blocks - (u64)first;
	if (left < n)
		n = (u32)left;
	if (first < 0) {
		err = 0;
		for (k = (u32)-first; k < n && !err; k++)
			if (!BIT(l->valid, k) && !(err = read_in(v, (u32)(first + k) << ratio, 1u << ratio, l->data + k * bs)))
				SET(l->valid, k);
		return err;
	}
	err = read_in(v, (u32)first << ratio, n << ratio, to);
	if (err && err != E_NOT_READY && err != E_WRONG_DISK) {         /* a bad neighbour is not our problem */
		err = read_in(v, ((u32)first + i) << ratio, 1u << ratio, l->data + i * bs);
		if (!err)
			SET(l->valid, i);
	} else if (!err) {
		for (k = 0; k < n; k++)
			if (!BIT(l->valid, k)) {
				if (to == bounce)
					memcpy(l->data + k * bs, bounce + k * bs, bs);
				SET(l->valid, k);
			}
	}
	if (err)
		v->err = err;
	return err;
}

/* ---- for pkt.c ---- */

struct line *line_of(struct vol *v, u32 no)
{
	struct link *k;

	for (k = lru.next; k != &lru; k = k->next)
		if (((struct line *)k)->v == v && ((struct line *)k)->no == no)
			return (struct line *)k;
	return NULL;
}

/* The first changed piece from no at on */
struct line *dirty_from(struct vol *v, u32 at)
{
	struct line *best = NULL;
	struct link *k;

	for (k = lru.next; k != &lru; k = k->next) {
		struct line *l = (struct line *)k;
		if (l->v == v && l->dirty[0] && l->no >= at && (!best || l->no < best->no))
			best = l;
	}
	return best;
}

/* Piece no, in memory until the next flush ends (what is in it: the caller's business) */
struct line *line_need(struct vol *v, u32 no)
{
	struct line *l = line_get(v, no);

	if (l && !l->dirty[0]) {
		l->dirty[0] = 1;
		v->ndirty++;
	}
	return l;
}

void all_clean(struct vol *v)
{
	struct link *k;

	for (k = lru.next; k != &lru; k = k->next)
		if (((struct line *)k)->v == v)
			((struct line *)k)->dirty[0] = ((struct line *)k)->dirty[1] = 0;
	v->ndirty = 0;
}

u8 *block_get(struct vol *v, u64 blk)
{
	u32 shift = LINE_BITS - v->vol.bits, i = (u32)(blk + v->lpad) & ((1u << shift) - 1);
	struct line *l;

	if (v->gone || blk >= v->blocks) {
		v->err = v->gone ? E_WRONG_DISK : 0;
		return NULL;
	}
	l = line_get(v, (u32)((blk + v->lpad) >> shift));
	if (!l || (!BIT(l->valid, i) && line_read(l, i)))
		return NULL;
	return l->data + (i << v->vol.bits);
}

/* So many changed pieces are written. An optical drive takes seconds to turn from reading to writing and back, for
 * one packet or for a thousand; a disk takes 4 MB at once as well as more. */
static u32 dirty_limit(struct vol *v)
{
	u32 n = max_lines / (v->plen == 32 ? 4 : 2) + 1;

	return v->plen || n < 129 ? n : 129;
}

/* The cache holds as much changed as it should: a write-once disc whose changes wait for the commit (a DVD-R) commits. */
int cache_full(struct vol *v)
{
	return v->ndirty >= dirty_limit(v);
}

u8 *block_put(struct vol *v, u64 blk, int fresh)
{
	u32 shift = LINE_BITS - v->vol.bits, i = (u32)(blk + v->lpad) & ((1u << shift) - 1);
	struct line *l;

	if (v->gone || blk >= v->blocks) {
		v->err = v->gone ? E_WRONG_DISK : 0;
		return NULL;
	}
	if (v->ndirty >= dirty_limit(v) && cache_flush(v))
		return NULL;
	l = line_get(v, (u32)((blk + v->lpad) >> shift));
	if (!l || (!fresh && !BIT(l->valid, i) && line_read(l, i)))
		return NULL;
	if (!(l->dirty[0] | l->dirty[1]))
		v->ndirty++;
	SET(l->valid, i);
	SET(l->dirty, i);
	return l->data + (i << v->vol.bits);
}

int io_read(void *ctx, u64 block, u8 *buf)
{
	struct vol *v = ctx;
	u8 *b = block_get(v, block);

	if (!b) {
		trace("udf26: io_read %lu of %lu: no\n", (u32)block, v->blocks);
		return -U26_EIO;
	}
	memcpy(buf, b, v->vol.bs);
	return 0;
}

int io_write(void *ctx, u64 block, const u8 *buf)
{
	struct vol *v = ctx;
	u8 *b = block_put(v, block, 1);

	if (!b)
		return -U26_EIO;
	memcpy(b, buf, v->vol.bs);
	return 0;
}
