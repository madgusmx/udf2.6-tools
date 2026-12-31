/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pkt.c - writing to rewritable optical discs, in whole packets.
 *
 * Windows' CD-ROM driver does not write: the commands are sent to the drive
 * through its SCSI pass-through. A disc is written in packets (16 blocks on
 * a DVD, 32 on a BD or a CD-RW formatted in fixed packets), so what the rest
 * of the driver writes is gathered here, in memory; what a packet lacks is
 * read from the disc. A thread per volume writes the packets in ascending
 * order, when half the room is taken, when they are some seconds old, or
 * when told to; then it has the drive record them (SYNCHRONIZE CACHE), reads
 * them back from the disc (FORCE UNIT ACCESS) and compares; only then they
 * are let go. The same scheme as kernel/pktwrite.c on Linux.
 *
 * Reads of the disc wait while the thread writes (v->pdisc): a drive that is
 * asked to read between writes stops writing each time, for seconds.
 *
 * v->pres guards the list; it is the innermost lock, v->pdisc the next one. A packet being written
 * (busy) does not change: who wants to write to it waits for the thread.
 *
 * The tray is locked while the volume is marked open. A drive pulled out, or
 * a disc changed by force, is noticed by the drive's "unit attention" or by
 * Windows' mark on the device: then nothing is written until the disc proved
 * to be the same one.
 */
#include "udf26nt.h"
#include <ntddscsi.h>

#define SECOND 10000000LL
#define PKT_AGE (20 * SECOND)            /* starting to write takes a drive seconds: not often */
#define MAX_PLEN 64                     /* sectors in a packet */
#define PBUF 65536                      /* v->pbuf: what one command reads */

struct pkt {
	LIST_ENTRY link;                /* in v->pkts, by first */
	u64 first;                      /* sector of the device */
	u64 have;                       /* a bit per sector: data to write */
	BOOLEAN busy;
	BOOLEAN extra;                  /* write-once: past v->pmax, in paged memory, freed when written */
	u8 *data;
};

/* ---- commands ---- */

struct scsi {
	SCSI_PASS_THROUGH_DIRECT s;
	ULONG align;
	UCHAR sense[32];
};

static NTSTATUS NTAPI done(PDEVICE_OBJECT d, PIRP irp, PVOID event)
{
	KeSetEvent(event, IO_NO_INCREMENT, FALSE);
	return STATUS_MORE_PROCESSING_REQUIRED;
}

/* One command, once. *sense: key << 16 | code << 8 | qualifier if the drive refused it. */
static NTSTATUS command(struct vcb *v, const u8 *cdb, ULONG n, int dir, void *buf, ULONG len, ULONG seconds, u32 *sense)
{
	PIRP irp = IoAllocateIrp(v->target->StackSize, FALSE);
	struct scsi *c = nalloc(sizeof(*c));
	PIO_STACK_LOCATION sp;
	KEVENT event;
	NTSTATUS st;

	*sense = 0;
	if (!irp || !c) {
		if (irp)
			IoFreeIrp(irp);
		pfree(c);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	c->s.Length = sizeof(c->s);
	c->s.CdbLength = (UCHAR)n;
	c->s.SenseInfoLength = sizeof(c->sense);
	c->s.SenseInfoOffset = FIELD_OFFSET(struct scsi, sense);
	c->s.DataIn = dir == 1 ? SCSI_IOCTL_DATA_IN : dir == 2 ? SCSI_IOCTL_DATA_OUT : SCSI_IOCTL_DATA_UNSPECIFIED;
	c->s.DataBuffer = buf;
	c->s.DataTransferLength = len;
	c->s.TimeOutValue = seconds;
	memcpy(c->s.Cdb, cdb, n);
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp->AssociatedIrp.SystemBuffer = c;
	irp->UserBuffer = c;
	irp->Tail.Overlay.Thread = PsGetCurrentThread();
	irp->RequestorMode = KernelMode;
	irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
	sp = IoGetNextIrpStackLocation(irp);
	sp->MajorFunction = IRP_MJ_DEVICE_CONTROL;
	sp->Flags = SL_OVERRIDE_VERIFY_VOLUME;
	sp->Parameters.DeviceIoControl.IoControlCode = IOCTL_SCSI_PASS_THROUGH_DIRECT;
	sp->Parameters.DeviceIoControl.InputBufferLength = sizeof(*c);
	sp->Parameters.DeviceIoControl.OutputBufferLength = sizeof(*c);
	IoSetCompletionRoutine(irp, done, &event, TRUE, TRUE, TRUE);
	IoCallDriver(v->target, irp);
	KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
	st = irp->IoStatus.Status;
	if (NT_SUCCESS(st) && c->s.ScsiStatus) {
		*sense = (u32)(c->sense[2] & 15) << 16 | (u32)c->sense[12] << 8 | c->sense[13];
		st = STATUS_IO_DEVICE_ERROR;
	}
	IoFreeIrp(irp);
	pfree(c);
	return st;
}

/* The same, again while the drive is only getting ready. */
static NTSTATUS scsi(struct vcb *v, const u8 *cdb, ULONG n, int dir, void *buf, ULONG len, ULONG seconds, u32 *sense)
{
	LARGE_INTEGER t;
	NTSTATUS st;
	int i, waited;                                  /* ms */

	for (i = waited = 0; waited < 120000; i++) {
		st = command(v, cdb, n, dir, buf, len, seconds, sense);
		if (NT_SUCCESS(st) || !*sense)
			break;
		if (*sense >> 16 == 6)
			v->psuspect = TRUE;             /* another disc, or the drive was reset */
		if (*sense >> 16 == 6 ? i >= 5 || cdb[0] == 0x2A : (*sense & 0xFFFF00) != 0x020400)
			break;                          /* neither an announcement nor "becoming ready" */
		if (*sense >> 16 == 6)
			continue;
		/* 02/04/08: its buffer is full; soon, or it runs empty and the drive has to start again */
		i = *sense == 0x020408 ? 10 : 500;
		t.QuadPart = -i * (SECOND / 1000);
		KeDelayExecutionThread(KernelMode, FALSE, &t);
		waited += i;
		i = 0;
	}
	if (!NT_SUCCESS(st))
		trace("udf26: command %02x: %08x, sense %06x\n", cdb[0], (u32)st, *sense);
	return st;
}

static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

/* READ(10) or WRITE(10) of one packet's worth */
static NTSTATUS transfer(struct vcb *v, u8 op, u8 flags, u64 first, ULONG count, void *buf)
{
	u8 c[10] = { op, flags, (u8)(first >> 24), (u8)(first >> 16), (u8)(first >> 8), (u8)first, 0, (u8)(count >> 8),
		     (u8)count, 0 };

	return scsi(v, c, 10, op == 0x28 ? 1 : 2, buf, count * v->sector, 120, &v->sense);
}

static NTSTATUS record(struct vcb *v)
{
	static const u8 c[10] = { 0x35 };

	return v->plain ? STATUS_SUCCESS : scsi(v, c, 10, 0, NULL, 0, 180, &v->sense);
}

/*
 * Is it still our disc? Asked when there is reason to doubt. With another one,
 * Windows is told to look, and what was to be written is lost.
 */
static NTSTATUS same_disc(struct vcb *v)
{
	u32 bs = v->vol.bs, n = bs / v->sector;
	NTSTATUS st;

	if (v->plain || (!v->psuspect && !(v->vpb->RealDevice->Flags & DO_VERIFY_VOLUME)))
		return STATUS_SUCCESS;
	st = transfer(v, 0x28, 0, (u64)v->anchor * n, n, v->pbuf);
	if (NT_SUCCESS(st) && RtlCompareMemory(v->pbuf, v->ident, bs) != bs)
		st = STATUS_WRONG_VOLUME;
	if (NT_SUCCESS(st))
		st = transfer(v, 0x28, 0, (u64)v->pvd_loc * n, n, v->pbuf);
	if (NT_SUCCESS(st) && RtlCompareMemory(v->pbuf, v->ident + bs, bs) != bs)
		st = STATUS_WRONG_VOLUME;
	trace("udf26: the same disc? %08x\n", (u32)st);
	if (NT_SUCCESS(st))
		v->psuspect = FALSE;
	else
		v->vpb->RealDevice->Flags |= DO_VERIFY_VOLUME;
	return st;
}

/* HKLM\SYSTEM\CurrentControlSet\Services\udf26\Parameters, Speed: 0 if there is none */
static ULONG chosen_speed(void)
{
	RTL_QUERY_REGISTRY_TABLE q[2];
	ULONG x = 0;

	memset(q, 0, sizeof(q));
	q[0].Flags = RTL_QUERY_REGISTRY_DIRECT;
	q[0].Name = L"Speed";
	q[0].EntryContext = &x;
	q[0].DefaultType = REG_NONE;
	if (!NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_SERVICES, L"udf26\\Parameters", q, NULL, NULL)))
		return 0;
	return x <= 64 ? x : 64;
}

/*
 * The write speed, as udf26fs chooses it: some drives take a disc for faster
 * than it is and ruin it. The slowest the drive offers, whatever it is (4x
 * on DVD and BD if the drive reports no speeds); with Speed = N in the
 * registry, the fastest offered up to Nx (the slowest, if none is that slow).
 */
static NTSTATUS slow_down(struct vcb *v, u8 *b)
{
	static const u8 get[12] = { 0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 16, 3, 0 };
	static const u8 set[12] = { 0xB6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 28, 0 };
	static const u8 page[10] = { 0x5A, 8, 0x2A, 0, 0, 0, 0, 0, 72, 0 };
	u32 base = v->profile >= 0x40 ? 4495 : v->profile >= 0x10 ? 1385 : 176, pick = 0, len, i, w, sense, limit;
	ULONG x = chosen_speed(), slowest = 0;
	BOOLEAN any = FALSE;
	NTSTATUS st;

	v->pbuffer = 0;
	limit = base * (x ? x : 64) + base / 10;
	memset(b, 0, 8 + 16 * 16);
	if (NT_SUCCESS(scsi(v, get, 12, 1, b, 8 + 16 * 16, 30, &sense))) {
		len = be32(b) + 4;
		for (i = 8; i + 16 <= len && i + 16 <= 8 + 16 * 16; i += 16) {
			w = be32(b + i + 12);
			any |= w != 0;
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
	w = (u32)v->blocks * (v->vol.bs / v->sector) - 1;
	b[8] = (u8)(w >> 24), b[9] = (u8)(w >> 16), b[10] = (u8)(w >> 8), b[11] = (u8)w;
	b[12] = b[13] = b[14] = b[15] = 0xFF;           /* reading: as fast as it can */
	b[18] = b[26] = 3, b[19] = b[27] = 0xE8;        /* per 1000 ms */
	b[20] = (u8)(pick >> 24), b[21] = (u8)(pick >> 16), b[22] = (u8)(pick >> 8), b[23] = (u8)pick;
	st = scsi(v, set, 12, 2, b, 28, 30, &sense);
	if (!NT_SUCCESS(st)) {
		u8 cs[12] = { 0xBB, 0, 0xFF, 0xFF, (u8)(pick >> 8), (u8)pick };
		st = scsi(v, cs, 12, 0, NULL, 0, 30, &sense);
		if (!NT_SUCCESS(st))
			return st;
	}
	memset(b, 0, 72);
	if (NT_SUCCESS(scsi(v, page, 10, 1, b, 72, 30, &sense))) {
		i = 8 + ((u32)b[6] << 8 | b[7]);
		if (i + 30 <= 72 && (b[i] & 0x3F) == 0x2A && b[i + 1] >= 28) {
			w = (u32)b[i + 28] << 8 | b[i + 29];
			v->pbuffer = ((u32)b[i + 12] << 8 | b[i + 13]) << 10;
			trace("udf26: write speed asked for: %u kB/s, selected: %u; the drive's buffer: %u KiB\n", pick, w,
			      v->pbuffer >> 10);
			if (w > limit)
				return STATUS_NOT_SUPPORTED;
		}
	}
	return STATUS_SUCCESS;
}

/* A CD-RW: incremental recording in fixed packets of plen blocks */
static NTSTATUS write_params(struct vcb *v, u8 *b, ULONG packet)
{
	static const u8 get[10] = { 0x5A, 8, 5, 0, 0, 0, 0, 0, 72, 0 };
	u8 set[10] = { 0x55, 0x10 };
	u32 bd, n, sense;
	NTSTATUS st;
	u8 *p;

	memset(b, 0, 72);
	st = scsi(v, get, 10, 1, b, 72, 30, &sense);
	if (!NT_SUCCESS(st))
		return st;
	bd = (u32)b[6] << 8 | b[7];
	p = b + 8 + bd;
	if (bd > 48 || (p[0] & 0x3F) != 5 || 10 + bd + p[1] > 72)
		return STATUS_NOT_SUPPORTED;
	n = 2 + p[1];
	p[0] &= 0x7F;
	p[2] = (p[2] & 0x80) | 0x40;                    /* buffer underrun protection, incremental */
	p[3] = 0xC0 | (packet ? 0x20 : 0) | 5;          /* more sessions, fixed packets (or variable), data */
	p[4] = 8;                                       /* mode 1, 2048 bytes */
	p[5] = p[8] = 0;
	p[10] = p[11] = p[12] = 0;
	p[13] = (u8)packet;
	memmove(b + 8, p, n);
	memset(b, 0, 8);
	set[8] = (u8)(8 + n);
	return scsi(v, set, 10, 2, b, 8 + n, 30, &sense);
}

/* The sector after the last one of the volume's partitions */
static u64 volume_end(struct vcb *v)
{
	u64 end = 0;
	int i;

	for (i = 0; i < v->vol.npmaps; i++)
		if ((u64)v->vol.pmaps[i].start + v->vol.pmaps[i].length > end)
			end = (u64)v->vol.pmaps[i].start + v->vol.pmaps[i].length;
	return end * (v->vol.bs / v->sector);
}

/* The open (invisible) track of a write-once disc: where it is written next. 0 if not known. */
static u64 next_writable(struct vcb *v, u8 *b, u32 *start, u32 *size, u32 *fixed)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u8 track[10] = { 0x52, 1, 0, 0, 0, 0xFF, 0, 0, 36, 0 };
	u32 sense, last;

	memset(b, 0, 36);
	if (!NT_SUCCESS(scsi(v, track, 10, 1, b, 36, 30, &sense))) {
		/* some drives refuse track 0xFF on a DVD-R (24h: invalid field): the last
		   track of the last session, by its number, is the same track */
		memset(b, 0, 34);
		if (!NT_SUCCESS(scsi(v, disc, 10, 1, b, 34, 30, &sense)))
			return 0;
		last = b[6] | (u32)b[11] << 8;
		track[4] = (u8)(last >> 8);
		track[5] = (u8)last;
		memset(b, 0, 36);
		if (!NT_SUCCESS(scsi(v, track, 10, 1, b, 36, 30, &sense)))
			return 0;
		trace("udf26: write-once: track %u asked by number (0xFF refused)\n", last);
	}
	if (!(b[7] & 1))
		return 0;
	if (start)
		*start = be32(b + 8);
	if (size)
		*size = be32(b + 24);
	if (fixed)
		*fixed = (b[6] & 0x30) == 0x30 ? be32(b + 20) : b[6] & 0x40 ? 0 : 0xFFFFFFFFu;  /* ~0: variable packets */
	return be32(b + 12);
}

/*
 * A write-once disc (DVD-R, DVD+R, BD-R, CD-R) not closed: written in order
 * from its next writable address, in packets of 16 blocks (DVD), 32 (BD, and
 * a CD in fixed packets: a CD's track has to be written in them), counted
 * from the track's start. A DVD-R in incremental recording (its drive may
 * skip a linking block, 16, after it stops).
 */
static NTSTATUS wo_probe(struct vcb *v, u8 *b)
{
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u32 sense, start = 0, size = 0, fixed = 0;
	NTSTATUS st;
	u64 nwa;

	memset(b, 0, 34);
	st = scsi(v, disc, 10, 1, b, 34, 30, &sense);
	if (!NT_SUCCESS(st))
		return st;
	if ((b[2] & 3) == 2) {
		trace("udf26: write-once disc closed: read-only\n");
		return STATUS_NOT_SUPPORTED;
	}
	nwa = next_writable(v, b, &start, &size, &fixed);
	if (!nwa || nwa < start || nwa >= (u64)start + size)
		return STATUS_NOT_SUPPORTED;
	v->wo = TRUE;
	v->wo_gap = 0;
	st = STATUS_SUCCESS;
	switch (v->profile) {
	case 0x09:                                      /* CD-R */
		if (fixed == 0xFFFFFFFFu) {
			trace("udf26: CD-R track in variable packets: read-only\n");
			return STATUS_NOT_SUPPORTED;
		}
		v->plen = fixed ? fixed : 32;
		st = write_params(v, b, v->plen);
		break;
	case 0x11: case 0x14: case 0x15: case 0x16:     /* DVD-R, DVD-RW sequential, DVD-R DL */
		v->plen = 16;
		v->wo_gap = 16;
		st = write_params(v, b, 0);
		break;
	case 0x1B: case 0x2B:                           /* DVD+R, DVD+R DL */
		v->plen = 16;
		break;
	default:                                        /* BD-R, sequential */
		v->plen = 32;
		break;
	}
	if (!NT_SUCCESS(st))
		return st;
	if (v->plen > MAX_PLEN || v->plen * v->sector > PBUF || v->plen & (v->plen - 1))
		return STATUS_NOT_SUPPORTED;
	v->pskew = start & (v->plen - 1);
	v->seq_end = nwa;
	/* Windows knows the disc up to its first session, or what it was told at mount: past that, READ(10) */
	if (!v->wo_from)
		v->wo_from = (u64)v->blocks * v->sector;
	if ((u64)start + size > v->blocks)
		v->blocks = (u64)start + size;
	trace("udf26: write-once, profile %04x: next writable %u, track %u+%u, packets of %u, skew %u, gap %u\n",
	      v->profile, (u32)nwa, start, size, v->plen, v->pskew, v->wo_gap);
	return STATUS_SUCCESS;
}

/* What is in the drive, and how it is written: v->plen, v->pskew. */
static NTSTATUS probe(struct vcb *v, u8 *b)
{
	static const u8 config[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
	static const u8 track[10] = { 0x52, 1, 0, 0, 0, 1, 0, 0, 36, 0 };
	BOOLEAN fixed = FALSE;
	u32 sense, size = 0, start = 0, left = 0, tsize = 0;
	NTSTATUS st = scsi(v, config, 10, 1, b, 8, 30, &sense);

	if (!NT_SUCCESS(st))
		return st;
	v->profile = (u16)(b[6] << 8 | b[7]);
	memset(b, 0, 36);
	if (NT_SUCCESS(scsi(v, track, 10, 1, b, 36, 30, &sense))) {
		fixed = (b[6] & 0x30) == 0x30;
		start = be32(b + 8);
		left = be32(b + 16);
		size = be32(b + 20);                    /* of a fixed packet */
		tsize = be32(b + 24);
	}
	trace("udf26: disc profile %04x, %spackets of %u from %u, %u blocks not written yet\n", v->profile,
	      fixed ? "fixed " : "", size, start, left);
	switch (v->profile) {
	case 0x13:                                      /* DVD-RW, restricted overwrite */
		/* quick format: written in order up to its end; closed, it ends where it was written. Short
		   of its end (an intermediate state), rewritten in place below the next writable address,
		   and grown in order from there */
		if (start + tsize < volume_end(v))
			return STATUS_NOT_SUPPORTED;
		if (left) {
			if (!(b[7] & 1) || be32(b + 12) < start)
				return STATUS_NOT_SUPPORTED;
			v->seq_end = be32(b + 12);
			trace("udf26: recorded up to %u: grown in order from there\n", (u32)v->seq_end);
		}
		v->plen = fixed && size ? size : 16;
		break;
	case 0x0A:                                      /* CD-RW */
		if (!fixed || !size)
			return STATUS_NOT_SUPPORTED;
		v->plen = size;
		break;
	case 0x12: case 0x1A: case 0x2A:                /* DVD-RAM, DVD+RW (also of two layers) */
		v->plen = 16;
		break;
	case 0x43:                                      /* BD-RE */
		v->plen = 32;
		break;
	case 0x09: case 0x11: case 0x14: case 0x15: case 0x16: case 0x1B: case 0x2B: case 0x41:
		st = wo_probe(v, b);                    /* write-once */
		return NT_SUCCESS(st) ? slow_down(v, b) : st;
	default:
		return STATUS_NOT_SUPPORTED;
	}
	if (v->plen > MAX_PLEN || v->plen * v->sector > PBUF || v->plen & (v->plen - 1)) {
		v->plen = 0;
		return STATUS_NOT_SUPPORTED;
	}
	v->pskew = start & (v->plen - 1);
	st = v->profile == 0x0A ? write_params(v, b, v->plen) : STATUS_SUCCESS;
	return NT_SUCCESS(st) ? slow_down(v, b) : st;
}

/* ---- the packets ---- */

static u64 packet_of(struct vcb *v, u64 sector)
{
	return ((sector - v->pskew) & ~(u64)(v->plen - 1)) + v->pskew;
}

/* The packet that starts at first, or NULL and *next the one after. */
static struct pkt *find(struct vcb *v, u64 first, PLIST_ENTRY *next)
{
	PLIST_ENTRY e;

	/* from the end: writing goes forward */
	for (e = v->pkts.Blink; e != &v->pkts; e = e->Blink) {
		struct pkt *p = CONTAINING_RECORD(e, struct pkt, link);
		if (p->first == first)
			return p;
		if (p->first < first)
			break;
	}
	*next = e->Flink;
	return NULL;
}

static void let_go(struct vcb *v, struct pkt *p)
{
	RemoveEntryList(&p->link);
	v->npkts--;
	if (p->extra) {
		pfree(p->data);
		pfree(p);
		return;
	}
	InsertHeadList(&v->pidle, &p->link);
}

/* Write-once, everything taken: one more, in paged memory (nothing is written before a commit). */
static struct pkt *extra_pkt(struct vcb *v)
{
	struct pkt *p = palloc(sizeof(*p));

	if (p && !(p->data = palloc(v->plen * v->sector))) {
		pfree(p);
		p = NULL;
	}
	if (p)
		p->extra = TRUE;
	return p;
}

/* Data to write, gathered: from kernel memory. Waits while everything is taken. */
static NTSTATUS gather(struct vcb *v, u64 sector, const u8 *data, ULONG count)
{
	NTSTATUS st = STATUS_SUCCESS;

	while (count && NT_SUCCESS(st)) {
		u64 first = packet_of(v, sector);
		u32 at = (u32)(sector - first), n = v->plen - at;
		PLIST_ENTRY next;
		struct pkt *p;

		if (n > count)
			n = count;
		ExAcquireResourceExclusiveLite(&v->pres, TRUE);
		if (v->pstop || !NT_SUCCESS(v->pfail)) {
			st = v->pstop ? STATUS_FILE_INVALID : v->pfail;
		} else if (v->wo && sector < v->seq_end) {
			/* recorded: it cannot be written again (the core never asks; if it did, nothing is spoilt) */
			trace("udf26: write-once: sector %u is recorded (up to %u): refused\n", (u32)sector, (u32)v->seq_end);
			st = STATUS_MEDIA_WRITE_PROTECTED;
		} else if ((p = find(v, first, &next)) ? p->busy : IsListEmpty(&v->pidle) && !v->wo) {
			KeClearEvent(&v->pmoved);
			if (!p) {                       /* full (else: it is being written, only wait) */
				v->phurry = TRUE;
				KeSetEvent(&v->pwork, IO_NO_INCREMENT, FALSE);
			}
			ExReleaseResourceLite(&v->pres);
			KeWaitForSingleObject(&v->pmoved, Executive, KernelMode, FALSE, NULL);
			continue;
		} else {
			if (!p) {
				if (!IsListEmpty(&v->pidle)) {
					p = CONTAINING_RECORD(RemoveHeadList(&v->pidle), struct pkt, link);
				} else if (!(p = extra_pkt(v))) {       /* write-once only: it never waits */
					ExReleaseResourceLite(&v->pres);
					return STATUS_INSUFFICIENT_RESOURCES;
				}
				p->first = first;
				p->have = 0;
				p->busy = FALSE;
				InsertTailList(next, &p->link);         /* before next */
				if (!v->npkts++)
					KeQuerySystemTime((PLARGE_INTEGER)&v->poldest);
				if (v->npkts == v->pmax / 2)
					KeSetEvent(&v->pwork, IO_NO_INCREMENT, FALSE);
			}
			memcpy(p->data + at * v->sector, data, n * v->sector);
			p->have |= (n == 64 ? ~0ULL : (1ULL << n) - 1) << at;
		}
		ExReleaseResourceLite(&v->pres);
		sector += n;
		data += n * v->sector;
		count -= n;
	}
	return st;
}

static NTSTATUS fetch(struct vcb *v, u64 first, ULONG count, u8 *to)
{
	ULONG have = count;

	if (v->seq_end) {                       /* never recorded past seq_end: zeros, without asking */
		have = first >= v->seq_end ? 0 : v->seq_end - first < count ? (ULONG)(v->seq_end - first) : count;
		memset(to + have * v->sector, 0, (count - have) * v->sector);
		if (!have)
			return STATUS_SUCCESS;
	}
	/* (Windows' own driver may never come back from a read while the drive is writing) */
	return v->plain ? dev_read(v->target, (LONGLONG)first * v->sector, to, have * v->sector, TRUE) :
	       transfer(v, 0x28, 0, first, have, to);
}

/* A disc grown in order: what lies between its recorded end and first, as zeros (in v->pbuf). */
static NTSTATUS fill_gap(struct vcb *v, u64 first)
{
	NTSTATUS st = STATUS_SUCCESS;
	ULONG n, most = PBUF / v->sector;

	if (!v->seq_end || first <= v->seq_end)
		return STATUS_SUCCESS;
	trace("udf26: zeros from %u to %u, to grow it in order\n", (u32)v->seq_end, (u32)first);
	memset(v->pbuf, 0, PBUF);
	while (v->seq_end < first && NT_SUCCESS(st)) {
		n = first - v->seq_end < most ? (ULONG)(first - v->seq_end) : most;
		st = transfer(v, 0x2A, 0, v->seq_end, n, v->pbuf);
		if (NT_SUCCESS(st))
			v->seq_end += n;
	}
	return st;
}

/* What a packet lacks, from the disc. */
static NTSTATUS complete(struct vcb *v, struct pkt *p)
{
	u64 all = v->plen == 64 ? ~0ULL : (1ULL << v->plen) - 1;
	NTSTATUS st, one;
	ULONG i;

	if ((p->have & all) == all)
		return STATUS_SUCCESS;
	st = same_disc(v);
	if (!NT_SUCCESS(st))
		return st;
	st = fetch(v, p->first, v->plen, v->pbuf);
	for (i = 0; i < v->plen; i++) {
		if (p->have >> i & 1)
			continue;
		one = NT_SUCCESS(st) ? st : fetch(v, p->first + i, 1, v->pbuf + i * v->sector);
		if (!NT_SUCCESS(one)) {
			if (!v->plain && v->sense >> 16 != 3)
				return one;                     /* not unreadable: gone, or worse */
			trace("udf26: sector %u cannot be read: zeros\n", (u32)p->first + i);
			memset(v->pbuf + i * v->sector, 0, v->sector);
		}
		memcpy(p->data + i * v->sector, v->pbuf + i * v->sector, v->sector);
	}
	p->have = all;
	return STATUS_SUCCESS;
}

static NTSTATUS put(struct vcb *v, struct pkt *p)
{
	NTSTATUS st = STATUS_SUCCESS;
	PMDL mdl;
	int i;

	for (i = 0; !v->plain && i < 2; i++) {          /* once more if it fails */
		st = same_disc(v);
		if (!NT_SUCCESS(st))
			return st;
		st = fill_gap(v, p->first);
		if (NT_SUCCESS(st))
			st = transfer(v, 0x2A, 0, p->first, v->plen, p->data);
		if (NT_SUCCESS(st)) {
			if (v->seq_end && p->first + v->plen > v->seq_end)
				v->seq_end = p->first + v->plen;
			return st;
		}
	}
	if (!v->plain)
		return st;
	mdl = IoAllocateMdl(p->data, v->plen * v->sector, FALSE, FALSE, NULL);
	if (!mdl)
		return STATUS_INSUFFICIENT_RESOURCES;
	MmBuildMdlForNonPagedPool(mdl);
	st = dev_io(v->target, IRP_MJ_WRITE, (LONGLONG)p->first * v->sector, mdl, 0, v->plen * v->sector, FALSE);
	IoFreeMdl(mdl);
	return st;
}

/*
 * The next packet being written after p (NULL: the first one). They stay in
 * the list until the end: others may only come between them.
 */
static struct pkt *next_busy(struct vcb *v, struct pkt *p)
{
	PLIST_ENTRY e;

	ExAcquireResourceSharedLite(&v->pres, TRUE);
	for (e = p ? p->link.Flink : v->pkts.Flink; e != &v->pkts; e = e->Flink)
		if (CONTAINING_RECORD(e, struct pkt, link)->busy)
			break;
	ExReleaseResourceLite(&v->pres);
	return e == &v->pkts || v->pstop || v->dead ? NULL : CONTAINING_RECORD(e, struct pkt, link);
}

/*
 * Is it on the disc as it should? Asked for this packet and, with one
 * command (each costs a turn of the disc), for those that follow it: *n is
 * how many packets v->pbuf has answers for, from *from on. after: bytes
 * written after it; once more than the drive's buffer holds, what it answers
 * comes from the disc also without being forced to (which is twice as fast).
 */
static NTSTATUS check(struct vcb *v, struct pkt *p, u64 *from, ULONG *n, ULONG after)
{
	ULONG len = v->plen * v->sector;
	NTSTATUS st = STATUS_SUCCESS;
	struct pkt *q;

	if (v->pblind)
		return STATUS_SUCCESS;
	if (p->first < *from || p->first >= *from + *n * v->plen) {
		ULONG want = 1;
		for (q = p; (want + 1) * len <= PBUF && (q = next_busy(v, q)) && q->first == p->first + want * v->plen; )
			want++;
		*from = p->first;
		*n = want;
		st = v->plain ? dev_read(v->target, (LONGLONG)p->first * v->sector, v->pbuf, want * len, FALSE) :
		     transfer(v, 0x28, v->pbuffer && after > v->pbuffer + v->pbuffer / 4 + 2 * PBUF ? 0 : 8, p->first, want * v->plen, v->pbuf);
		if (!NT_SUCCESS(st)) {
			*n = 0;
			if (v->sense >> 16 == 5) {
				trace("udf26: the drive does not read back from the disc: no verification\n");
				v->pblind = TRUE;
				return STATUS_SUCCESS;
			}
			return st;
		}
	}
	return RtlCompareMemory(v->pbuf + (u32)(p->first - *from) * v->sector, p->data, len) == len ? STATUS_SUCCESS :
	       STATUS_CRC_ERROR;
}

/* Every packet there is now, to the disc. */
static void write_all(struct vcb *v)
{
	struct pkt *p;
	PLIST_ENTRY e;
	NTSTATUS bad = STATUS_SUCCESS;
	ULONG n = 0, again = 0, have = 0, seen = 0;
	LONGLONG t[4];
	u64 from = 0;

	ExAcquireResourceExclusiveLite(&v->pdisc, TRUE);
	ExAcquireResourceExclusiveLite(&v->pres, TRUE);
	for (e = v->pkts.Flink; e != &v->pkts; e = e->Flink)
		CONTAINING_RECORD(e, struct pkt, link)->busy = TRUE;
	ExReleaseResourceLite(&v->pres);

	/* first every read, then every write: turning from one to the other takes a drive seconds */
	KeQuerySystemTime((PLARGE_INTEGER)&t[0]);
	for (p = NULL; NT_SUCCESS(bad) && (p = next_busy(v, p)); )
		bad = complete(v, p);
	KeQuerySystemTime((PLARGE_INTEGER)&t[1]);
	for (p = NULL; NT_SUCCESS(bad) && (p = next_busy(v, p)); n++)
		bad = put(v, p);
	if (NT_SUCCESS(bad))
		bad = record(v);
	if (NT_SUCCESS(bad) && v->wo && !v->plain) {
		/* where the drive goes on: past what was written, and past a linking block it may skip (DVD-R) */
		u64 nwa = next_writable(v, v->pbuf, NULL, NULL, NULL);
		if (nwa > v->seq_end)
			v->seq_end = nwa;
		trace("udf26: write-once: recorded up to %u\n", (u32)v->seq_end);
	}
	KeQuerySystemTime((PLARGE_INTEGER)&t[2]);
	for (p = NULL; NT_SUCCESS(bad) && (p = next_busy(v, p)); ) {
		if (NT_SUCCESS(check(v, p, &from, &have, (n - ++seen) * v->plen * v->sector)))
			continue;
		have = 0;
		again++;
		bad = put(v, p);
		if (NT_SUCCESS(bad))
			bad = record(v);
		if (NT_SUCCESS(bad))
			bad = check(v, p, &from, &have, 0);
	}
	if (v->dead || v->pstop)
		bad = STATUS_FILE_INVALID;
	KeQuerySystemTime((PLARGE_INTEGER)&t[3]);
	trace("udf26: %u packets written, %u twice: %08x; ms reading %u, writing %u, verifying %u\n", n, again, (u32)bad,
	      (u32)(t[1] - t[0]) / 10000, (u32)(t[2] - t[1]) / 10000, (u32)(t[3] - t[2]) / 10000);

	ExAcquireResourceExclusiveLite(&v->pres, TRUE);
	for (e = v->pkts.Flink; e != &v->pkts; ) {
		p = CONTAINING_RECORD(e, struct pkt, link);
		e = e->Flink;
		if (p->busy) {
			p->busy = FALSE;
			let_go(v, p);
		}
	}
	if (v->npkts)
		KeQuerySystemTime((PLARGE_INTEGER)&v->last);    /* whoever writes was waiting for us, not idle */
	if (!NT_SUCCESS(bad))
		v->pfail = bad;                         /* data was lost: nothing more is accepted */
	KeQuerySystemTime((PLARGE_INTEGER)&v->poldest);
	KeSetEvent(&v->pmoved, IO_NO_INCREMENT, FALSE);
	ExReleaseResourceLite(&v->pres);
	ExReleaseResourceLite(&v->pdisc);
}

static VOID NTAPI writer(PVOID ctx)
{
	struct vcb *v = ctx;
	LARGE_INTEGER t;
	LONGLONG now;

	t.QuadPart = -SECOND;
	FsRtlEnterFileSystem();
	while (!v->pstop) {
		BOOLEAN hurry;
		ULONG asked;
		KeWaitForSingleObject(&v->pwork, Executive, KernelMode, FALSE, &t);
		ExAcquireResourceExclusiveLite(&v->pres, TRUE);
		KeQuerySystemTime((PLARGE_INTEGER)&now);
		asked = v->pasked;
		/* write-once: only when asked, everything committed (a packet written cannot be again) */
		hurry = asked != v->pdone || (!v->wo && (v->phurry || v->npkts >= v->pmax / 2 ||
						     (v->npkts && now - v->poldest > PKT_AGE)));
		v->phurry = FALSE;
		ExReleaseResourceLite(&v->pres);
		if (!hurry || v->pstop)
			continue;
		if (v->npkts)
			write_all(v);
		ExAcquireResourceExclusiveLite(&v->pres, TRUE);
		v->pdone = asked;
		KeSetEvent(&v->pmoved, IO_NO_INCREMENT, FALSE);
		ExReleaseResourceLite(&v->pres);
	}
	KeSetEvent(&v->pmoved, IO_NO_INCREMENT, FALSE);
	FsRtlExitFileSystem();
	PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- for the rest of the driver ---- */

/* Everything written so far is on the disc (and was read back). */
NTSTATUS pkt_sync(struct vcb *v)
{
	NTSTATUS st = STATUS_SUCCESS;
	ULONG want;

	if (!v->plen)
		return STATUS_SUCCESS;
	ExAcquireResourceExclusiveLite(&v->pres, TRUE);
	want = v->npkts ? ++v->pasked : v->pdone;
	while (!v->pstop && (LONG)(want - v->pdone) > 0) {
		KeClearEvent(&v->pmoved);
		KeSetEvent(&v->pwork, IO_NO_INCREMENT, FALSE);
		ExReleaseResourceLite(&v->pres);
		KeWaitForSingleObject(&v->pmoved, Executive, KernelMode, FALSE, NULL);
		ExAcquireResourceExclusiveLite(&v->pres, TRUE);
	}
	st = v->pstop ? STATUS_FILE_INVALID : v->pfail;
	ExReleaseResourceLite(&v->pres);
	return st;
}

NTSTATUS vol_write(struct vcb *v, LONGLONG off, PMDL mdl, ULONG at, ULONG len)
{
	u8 *p;

	if (!v->plen)
		return dev_io(v->target, IRP_MJ_WRITE, off, mdl, at, len, FALSE);
	if (((u32)off | len) & (v->sector - 1))
		return STATUS_INVALID_PARAMETER;
	p = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
	if (!p)
		return STATUS_INSUFFICIENT_RESOURCES;
	return gather(v, u26_div((u64)off, v->sector), p + at, len / v->sector);
}

/* What memory has of these sectors, into b; returns how many it was (v->pres held). */
static ULONG from_memory(struct vcb *v, u64 from, ULONG count, u8 *b)
{
	ULONG i, n = 0;
	PLIST_ENTRY e;

	for (e = v->pkts.Flink; e != &v->pkts; e = e->Flink) {
		struct pkt *p = CONTAINING_RECORD(e, struct pkt, link);
		if (p->first + v->plen <= from)
			continue;
		if (p->first >= from + count)
			break;
		for (i = 0; i < v->plen; i++)
			if (p->have >> i & 1 && p->first + i >= from && p->first + i < from + count) {
				memcpy(b + (u32)(p->first + i - from) * v->sector, p->data + i * v->sector, v->sector);
				n++;
			}
	}
	return n;
}

/*
 * A write-once disc (DVD-R, DVD+R, BD-R, CD-R) of several sessions: Windows
 * takes the size of the first, and the later ones, with the virtual
 * allocation table at the end of the last, lie beyond. Its end, from the
 * drive: the last recorded block of the last track that has any, plus one.
 * A DVD-RW quick-formatted short of its end (Windows says one block): the end
 * of its track. 0 if it is not such a disc or the drive does not say.
 */
u64 pkt_wo_end(struct vcb *v)
{
	static const u8 config[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };
	static const u8 disc[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	u8 track[10] = { 0x52, 1, 0, 0, 0, 0, 0, 0, 36, 0 };
	u8 *b = nalloc(64);
	u32 sense, last, t, start, nwa, end = 0;

	if (!b)
		return 0;
	memset(b, 0, 64);
	if (!NT_SUCCESS(scsi(v, config, 10, 1, b, 8, 30, &sense)))
		goto out;
	switch (b[6] << 8 | b[7]) {
	case 0x09:                                      /* CD-R */
	case 0x11: case 0x14: case 0x15: case 0x16:     /* DVD-R, DVD-RW sequential, DVD-R DL */
	case 0x1B: case 0x2B: case 0x41: case 0x42:     /* DVD+R, DVD+R DL, BD-R */
		break;
	case 0x13:
		/* a DVD-RW quick-formatted short of its end: Windows says one block; the
		   track is all of it (past the next writable address it reads as zeros) */
		memset(b, 0, 36);
		track[5] = 1;
		if (NT_SUCCESS(scsi(v, track, 10, 1, b, 36, 30, &sense)))
			end = be32(b + 8) + be32(b + 24);
		goto out;
	default:
		goto out;
	}
	memset(b, 0, 34);
	if (!NT_SUCCESS(scsi(v, disc, 10, 1, b, 34, 30, &sense)))
		goto out;
	last = (u32)b[11] << 8 | b[6];                 /* the last track of the last session */
	for (t = last; t >= 1 && t + 3 > last; t--) {
		track[4] = (u8)(t >> 8), track[5] = (u8)t;
		memset(b, 0, 36);
		if (!NT_SUCCESS(scsi(v, track, 10, 1, b, 36, 30, &sense)) || b[6] & 0x40)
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
	pfree(b);
	return end;
}

/* Sectors of a write-once disc past what Windows knows of it: READ(10), at most 32 at a time,
 * in aligned pieces (the drive reads no more for it), through a buffer of our own. */
static NTSTATUS wo_read_now(struct vcb *v, u64 first, ULONG count, u8 *to)
{
	NTSTATUS st = STATUS_SUCCESS;
	u8 *b = nalloc(32 * v->sector);
	u64 a;
	ULONG n, k;

	if (!b)
		return STATUS_INSUFFICIENT_RESOURCES;
	for (; count && NT_SUCCESS(st); first += n, to += n * v->sector, count -= n) {
		a = first & ~(u64)31;
		k = (ULONG)(first - a);
		n = 32 - k < count ? 32 - k : count;
		st = transfer(v, 0x28, 0, a, 32, b);
		if (!NT_SUCCESS(st)) {                  /* the piece runs past the recording: only what was asked */
			k = 0;
			st = transfer(v, 0x28, 0, first, n, b);
		}
		if (NT_SUCCESS(st))
			memcpy(to, b + k * v->sector, n * v->sector);
	}
	pfree(b);
	return st;
}

struct wo_job {
	WORK_QUEUE_ITEM item;
	KEVENT done;
	struct vcb *v;
	u64 first;
	ULONG count;
	u8 *to;
	NTSTATUS st;
};

static VOID NTAPI wo_work(PVOID p)
{
	struct wo_job *j = p;

	j->st = wo_read_now(j->v, j->first, j->count, j->to);
	KeSetEvent(&j->done, IO_NO_INCREMENT, FALSE);
}

/* A paging read may come with kernel APCs off; on Windows XP the class driver's pass-through
 * then never ends (its inner request completes through an APC to this thread): such a read is
 * done by a worker thread. */
static NTSTATUS wo_read(struct vcb *v, u64 first, ULONG count, u8 *to)
{
	struct wo_job *j;
	NTSTATUS st;

	if (KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreApcsDisabled())
		return wo_read_now(v, first, count, to);
	trace("udf26: write-once read %u+%u by a worker (irql %u)\n", (u32)first, count, (u32)KeGetCurrentIrql());
	if (!(j = nalloc(sizeof(*j))))
		return STATUS_INSUFFICIENT_RESOURCES;
	KeInitializeEvent(&j->done, NotificationEvent, FALSE);
	j->v = v, j->first = first, j->count = count, j->to = to;
	ExInitializeWorkItem(&j->item, wo_work, j);
	ExQueueWorkItem(&j->item, CriticalWorkQueue);
	KeWaitForSingleObject(&j->done, Executive, KernelMode, FALSE, NULL);
	st = j->st;
	pfree(j);
	return st;
}

/* What is in memory is newer than what the disc has. */
NTSTATUS vol_read(struct vcb *v, LONGLONG off, PMDL mdl, ULONG at, ULONG len, BOOLEAN override)
{
	ULONG count, n;
	NTSTATUS st;
	u64 from;
	u8 *b;

	if (!v->plen && v->wo_from && (u64)off + len > v->wo_from) {
		b = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
		return b ? wo_read(v, u26_div((u64)off, v->sector), len / v->sector, b + at) :
		       STATUS_INSUFFICIENT_RESOURCES;
	}
	if (!v->plen)
		return dev_io(v->target, IRP_MJ_READ, off, mdl, at, len, override);
	from = u26_div((u64)off, v->sector);
	count = len / v->sector;
	b = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
	if (!b)
		return STATUS_INSUFFICIENT_RESOURCES;
	ExAcquireResourceSharedLite(&v->pres, TRUE);
	n = from_memory(v, from, count, b + at);
	ExReleaseResourceLite(&v->pres);
	if (n == count)
		return STATUS_SUCCESS;
	ExAcquireResourceSharedLite(&v->pdisc, TRUE);
	/* no packet leaves memory meanwhile: that takes v->pdisc */
	if (v->seq_end && from + count > v->seq_end) {
		n = from >= v->seq_end ? 0 : (ULONG)(v->seq_end - from);
		memset(b + at + n * v->sector, 0, (count - n) * v->sector);
		st = n ? wo_read(v, from, n, b + at) : STATUS_SUCCESS;
	} else if (v->wo_from && (u64)off + len > v->wo_from)
		st = wo_read(v, from, count, b + at);   /* past what Windows thinks is there */
	else
		st = dev_io(v->target, IRP_MJ_READ, off, mdl, at, len, override);
	ExAcquireResourceSharedLite(&v->pres, TRUE);
	from_memory(v, from, count, b + at);
	ExReleaseResourceLite(&v->pres);
	ExReleaseResourceLite(&v->pdisc);
	return st;
}

NTSTATUS vol_read_np(struct vcb *v, LONGLONG off, void *nonpaged, ULONG len, BOOLEAN override)
{
	PMDL mdl = IoAllocateMdl(nonpaged, len, FALSE, FALSE, NULL);
	NTSTATUS st;

	if (!mdl)
		return STATUS_INSUFFICIENT_RESOURCES;
	MmBuildMdlForNonPagedPool(mdl);
	st = vol_read(v, off, mdl, 0, len, override);
	IoFreeMdl(mdl);
	return st;
}

/* The tray (and the button of the drive) stays closed while there is something to write. */
void pkt_hold_disc(struct vcb *v, BOOLEAN hold)
{
	u8 c[6] = { 0x1E, 0, 0, 0, hold, 0 };
	u32 sense;

	if (v->plen && !v->plain)
		scsi(v, c, 6, 0, NULL, 0, 30, &sense);
}

void pkt_end(struct vcb *v)
{
	PLIST_ENTRY e;
	struct pkt *p;

	if (!v->pmax)
		return;
	v->pstop = TRUE;
	KeSetEvent(&v->pwork, IO_NO_INCREMENT, FALSE);
	KeSetEvent(&v->pmoved, IO_NO_INCREMENT, FALSE);
	if (v->pthread) {
		KeWaitForSingleObject(v->pthread, Executive, KernelMode, FALSE, NULL);
		ObDereferenceObject(v->pthread);
		v->pthread = NULL;
	}
	while (!IsListEmpty(&v->pkts))
		InsertHeadList(&v->pidle, RemoveHeadList(&v->pkts));
	while (!IsListEmpty(&v->pidle)) {
		e = RemoveHeadList(&v->pidle);
		p = CONTAINING_RECORD(e, struct pkt, link);
		pfree(p->data);
		pfree(p);
	}
	pfree(v->pbuf);
	v->pbuf = NULL;
	v->pmax = 0;
	v->plen = 0;
	v->seq_end = 0;
	v->wo = FALSE;
	ExDeleteResourceLite(&v->pres);
	ExDeleteResourceLite(&v->pdisc);
}

/* At mount: can this disc be written? If so, everything for it. */
NTSTATUS pkt_start(struct vcb *v)
{
	u8 *b = nalloc(512);
	NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
	HANDLE h;
	ULONG i, n;

	v->pskew = 0;
	v->seq_end = 0;
	v->wo = FALSE;
	v->pfail = STATUS_SUCCESS;
	v->pstop = v->pblind = v->psuspect = v->phurry = FALSE;
	if (b && v->plain) {
		v->plen = 32768 / v->sector;            /* a disk treated as a disc: for tests */
		st = STATUS_SUCCESS;
	} else if (b) {
		st = probe(v, b);
	}
	pfree(b);
	if (!NT_SUCCESS(st)) {
		v->plen = 0;
		v->seq_end = 0;
		return st;
	}
	InitializeListHead(&v->pkts);
	InitializeListHead(&v->pidle);
	ExInitializeResourceLite(&v->pres);
	ExInitializeResourceLite(&v->pdisc);
	KeInitializeEvent(&v->pwork, SynchronizationEvent, FALSE);
	KeInitializeEvent(&v->pmoved, NotificationEvent, FALSE);
	i = MmQuerySystemSize();
	n = i == MmSmallSystem ? 4 << 20 : i == MmMediumSystem ? 8 << 20 : 16 << 20;
	v->pmax = n = n / (v->plen * v->sector);
	v->pbuf = nalloc(PBUF);
	for (i = 0; i < n; i++) {
		struct pkt *p = nalloc(sizeof(*p));
		if (!p)
			break;
		p->data = nalloc(v->plen * v->sector);
		InsertHeadList(&v->pidle, &p->link);
		if (!p->data)
			break;
	}
	st = v->pbuf && i == n ? PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, writer, v) :
	     STATUS_INSUFFICIENT_RESOURCES;
	if (NT_SUCCESS(st)) {
		ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)&v->pthread, NULL);
		ZwClose(h);
		trace("udf26: written in packets of %u sectors, %u held\n", v->plen, n);
	} else {
		pkt_end(v);
	}
	return st;
}
