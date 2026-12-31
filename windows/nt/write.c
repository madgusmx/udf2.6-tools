/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * write.c - changes. v->res is held, exclusive, for everything but data.
 *
 * A file's blocks are chosen when it is written into the cache (where the
 * errors can still be told), so the lazy writer only looks them up. Its
 * extents change with f->paging held, exclusive; paging takes it shared.
 * Sizes: blocks below the valid data length hold data or are holes; from it
 * to the file's size everything reads as zeros, wherever it is.
 *
 * Metadata changes stay in the block cache (vol.c). The volume is marked
 * open on the disc before the first one, and closed again, everything
 * written, after a few seconds without any: a stick pulled out while idle
 * is as clean as one ejected.
 */
#include "udf26nt.h"

#define SECOND 10000000LL

static LONGLONG system_time(void)
{
	LARGE_INTEGER t;

	KeQuerySystemTime(&t);
	return t.QuadPart;
}

static void to_unix(LONGLONG t, s64 *sec, long *ns)
{
	s32 rem;

	*sec = u26_sdivmod(t - 116444736000000000LL, 10000000, &rem);
	if (rem < 0) {
		rem += 10000000;
		--*sec;
	}
	*ns = rem * 100;
}

void sys_time(s64 *sec, long *ns)
{
	to_unix(system_time(), sec, ns);
}

static void touch(struct fcb *f)
{
	sys_time(&f->node.mtime, &f->node.mtime_ns);
	f->node.ctime = f->node.mtime;
	f->node.ctime_ns = f->node.mtime_ns;
	f->dirty = TRUE;
}

/* A 64-bit size another processor may be reading. */
static void set64(LARGE_INTEGER *p, LONGLONG v)
{
	LONGLONG old = p->QuadPart, seen;

	while ((seen = __sync_val_compare_and_swap(&p->QuadPart, old, v)) != old)
		old = seen;
}

/* ---- the volume ---- */

/* Does the metadata mirror file lie elsewhere (a separate copy)? */
static int mirror_is_copy(struct vcb *v, struct u26_pmap *pm)
{
	u32 n = 0, max = v->vol.bs / 8, i;
	struct u26_ext *m;
	int copy = 1;
	u8 *b;

	if (pm->mirror_file == pm->meta_file)
		return 0;
	b = vol_block(v, (u64)v->vol.pmaps[pm->phys].start + pm->mirror_file);
	m = palloc(max * sizeof(*m));
	if (b && m && !u26_meta_extents(b, v->vol.bs, pm->mirror_file, m, max, &n) && n == pm->nmeta) {
		copy = 0;
		for (i = 0; i < n; i++)
			if (m[i].lbn != pm->meta[i].lbn || m[i].len != pm->meta[i].len)
				copy = 1;
	}
	pfree(m);
	return copy;
}

/*
 * A write-once disc (virtual partition, VAT): entries in the virtual
 * partition, data in the physical one, everything appended where the drive
 * says it goes on; each commit records the VAT last (kernel/core).
 */
/* Free blocks of a writable volume. Write-once: what is left of the track, less room for one more VAT. */
u64 vol_free_blocks(struct vcb *v)
{
	struct u26_app *a = v->rw.app;
	u64 at, keep;

	if (!a)
		return v->rw.bm[v->data_pref].bm.nfree;
	at = (u64)v->vol.pmaps[a->phys].start + a->nwa;
	keep = (a->hdrlen + 4ULL * v->vol.pmaps[a->virt].nvat) / v->vol.bs + 2 + 2 * a->unit + a->gap;
	return v->blocks > at + keep ? v->blocks - at - keep : 0;
}

static NTSTATUS start_write_once(struct vcb *v, int virt)
{
	NTSTATUS st;
	int err;

	if (!v->cdrom || !v->vat_blk)
		return STATUS_MEDIA_WRITE_PROTECTED;
	st = pkt_start(v);
	if (!NT_SUCCESS(st))
		return st;                              /* read-only */
	if (!v->wo) {
		pkt_end(v);
		return STATUS_MEDIA_WRITE_PROTECTED;
	}
	v->fe_pref = (u16)virt;
	err = u26_rw_setup_app(&v->rw, &v->vol, &v->io, v->vat_blk, v->seq_end, v->plen, v->pskew, v->wo_gap);
	if (err) {
		trace("udf26: write-once: read-only: %d\n", err);
		u26_rw_release(&v->rw, &v->io);
		pkt_end(v);
		return STATUS_MEDIA_WRITE_PROTECTED;
	}
	trace("udf26: write-once: appended from %u (partition block)\n", v->rw.app->nwa);
	v->writable = TRUE;
	return STATUS_SUCCESS;
}

/* At mount: can it be written? What that needs, loaded. */
NTSTATUS vol_start_writing(struct vcb *v)
{
	NTSTATUS st;
	int i, err;

	for (i = v->vol.npmaps - 1; i >= 0; i--)
		if (v->vol.pmaps[i].kind == U26_PM_PHYS)
			v->data_pref = v->fe_pref = (u16)i;
	for (i = 0; i < v->vol.npmaps; i++)
		if (v->vol.pmaps[i].kind == U26_PM_META) {
			v->fe_pref = (u16)i;
			v->vol.pmaps[i].dup = mirror_is_copy(v, &v->vol.pmaps[i]);
		}
	for (i = 0; i < v->vol.npmaps; i++)
		if (v->vol.pmaps[i].kind == U26_PM_VIRT)
			return start_write_once(v, i);
	if (!v->cdrom) {
		st = dev_ioctl(v->target, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, TRUE);
		if (!NT_SUCCESS(st) && st != STATUS_INVALID_DEVICE_REQUEST)
			return st;
	}
	err = u26_rw_setup(&v->rw, &v->vol, &v->io);
	if (err) {
		trace("udf26: read-only: %d%s\n", err, err == -U26_EUCLEAN ? " (it was not closed)" : "");
		return STATUS_MEDIA_WRITE_PROTECTED;
	}
#ifdef TRACE
	v->plain = !v->cdrom && v->label_len == 14 && !memcmp(v->label, L"PKTTEST", 14);
#endif
	if (v->cdrom || v->plain) {
		st = pkt_start(v);
		if (!NT_SUCCESS(st))
			return st;                      /* read-only */
	}
	v->writable = TRUE;
	return STATUS_SUCCESS;
}

/* Before any change: the volume is marked open, on the disc. */
NTSTATUS vol_begin(struct vcb *v)
{
	NTSTATUS st;
	long ns;
	s64 sec;

	if (!v->writable)
		return STATUS_MEDIA_WRITE_PROTECTED;
	v->last = system_time();
	v->changed = TRUE;
	if (v->open)
		return STATUS_SUCCESS;
	sys_time(&sec, &ns);
	st = vol_status(v, u26_rw_sync(&v->rw, &v->vol, &v->io, 0, sec, ns));
	if (NT_SUCCESS(st))
		st = vol_flush_meta(v);
	/* (on an optical disc it need not be there yet: it comes before the partition, so it is written first) */
	if (NT_SUCCESS(st)) {
		pkt_hold_disc(v, TRUE);
		v->open = TRUE;
		v->synced = v->last;
	}
	return st;
}

static void flush_device(struct vcb *v)
{
	IO_STATUS_BLOCK io;
	KEVENT event;
	PIRP irp;

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildSynchronousFsdRequest(IRP_MJ_FLUSH_BUFFERS, v->target, NULL, 0, NULL, &event, &io);
	if (irp && IoCallDriver(v->target, irp) == STATUS_PENDING)
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
}

/* What changed, to the disc; data: also the files' cached data; close: and marked closed. */
NTSTATUS vol_sync(struct vcb *v, BOOLEAN data, BOOLEAN close)
{
	NTSTATUS st = STATUS_SUCCESS, one;
	IO_STATUS_BLOCK io;
	PLIST_ENTRY e;
	long ns;
	s64 sec;

	if (!v->writable || (!v->open && !v->changed))
		return STATUS_SUCCESS;
	/* write-once: the files' cached data always first, so that no block is
	   recorded (as zeros) while what goes in it is still in memory */
	if (v->wo)
		data = TRUE;
	v->changed = FALSE;
	for (e = v->fcbs.Flink; e != &v->fcbs; e = e->Flink) {
		struct fcb *f = CONTAINING_RECORD(e, struct fcb, link);
		if (f->unlinked)
			continue;
		if (data && !f->dir && f->section.DataSectionObject) {
			CcFlushCache(&f->section, NULL, 0, &io);
			if (!NT_SUCCESS(io.Status))
				st = io.Status;
		}
		if (!f->dirty)
			continue;
		if (!f->dir && f->hdr.ValidDataLength.QuadPart < f->hdr.FileSize.QuadPart) {
			if (!data)
				continue;               /* being written: its turn comes */
			fcb_settle(f);
		}
		one = fcb_store(f);
		if (!NT_SUCCESS(one))
			st = one;
	}
	sys_time(&sec, &ns);
	one = vol_flush_meta(v);                        /* the entries before the mark that says all is well */
	if (NT_SUCCESS(one) && v->plen && close) {      /* everything else first, at once; the mark by itself */
		one = vol_status(v, u26_rw_sync(&v->rw, &v->vol, &v->io, 0, sec, ns));
		if (NT_SUCCESS(one))
			one = vol_flush_meta(v);
		if (NT_SUCCESS(one))
			one = pkt_sync(v);
	}
	if (NT_SUCCESS(one))
		one = vol_status(v, u26_rw_sync(&v->rw, &v->vol, &v->io, close && NT_SUCCESS(st), sec, ns));
	if (NT_SUCCESS(one))
		one = vol_flush_meta(v);
	if (NT_SUCCESS(one))
		one = pkt_sync(v);
	if (data && !v->plen)
		flush_device(v);
	if (!NT_SUCCESS(one))
		st = one;
	v->open = !(close && NT_SUCCESS(st));
	if (!v->open)
		pkt_hold_disc(v, FALSE);
	v->synced = system_time();
	trace("udf26: synced%s: %08x\n", v->open ? "" : ", closed", (u32)st);
	return st;
}

/* A system thread: changes reach the disc by themselves. */
VOID NTAPI flusher(PVOID ctx)
{
	LARGE_INTEGER t;
	PLIST_ENTRY e;

	t.QuadPart = -SECOND;
	while (!g.shutdown) {
		KeDelayExecutionThread(KernelMode, FALSE, &t);
		FsRtlEnterFileSystem();
		ExAcquireResourceSharedLite(&g.res, TRUE);
		for (e = g.vcbs.Flink; e != &g.vcbs; e = e->Flink) {
			struct vcb *v = CONTAINING_RECORD(e, struct vcb, link);
			LONGLONG now = system_time();
			if (v->dead || !v->writable || (!v->changed && !v->open))
				continue;
			ExAcquireResourceExclusiveLite(&v->res, TRUE);
			if (!v->dead) {
				/* an optical disc takes fewer rewrites, and more time */
				if (now - v->last > (v->plen ? 8 : 3) * SECOND)
					vol_sync(v, TRUE, TRUE);
				else if (now - v->synced > (v->plen ? 30 : 10) * SECOND ||
					 (v->wo && (u64)v->npkts * v->plen * v->sector > (64 << 20)))
					vol_sync(v, FALSE, FALSE);   /* (write-once: more than 64 MB waiting, too) */
			}
			ExReleaseResourceLite(&v->res);
		}
		ExReleaseResourceLite(&g.res);
		FsRtlExitFileSystem();
	}
	PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- a file's blocks ---- */

/* Room for more extents (f->paging held, exclusive, unless nobody else has the file). */
static int ext_room(struct fcb *f, u32 more)
{
	struct u26_file *u = &f->node.f;
	struct u26_ext *e;
	u32 cap;

	if (u->n + more <= u->cap)
		return 0;
	cap = 2 * u->cap + more;
	e = palloc(cap * sizeof(*e));
	if (!e)
		return -U26_ENOMEM;
	memcpy(e, u->ext, u->n * sizeof(*e));
	pfree(u->ext);
	u->ext = e;
	u->cap = cap;
	return 0;
}

static u32 covered(const struct u26_file *u)
{
	u32 i, n = 0;

	for (i = 0; i < u->n; i++)
		n += u->ext[i].len;
	return n;
}

/* Block blk of the disc: len bytes of data (or of what it has), then zeros. */
static NTSTATUS write_block(struct vcb *v, u64 blk, const u8 *data, u32 len)
{
	u32 bs = v->vol.bs;
	u8 *b = nalloc(bs);
	NTSTATUS st = STATUS_SUCCESS;
	PMDL mdl;

	if (!b)
		return STATUS_INSUFFICIENT_RESOURCES;
	if (data)
		memcpy(b, data, len);
	else if (len)
		st = vol_read_np(v, (LONGLONG)(blk << v->vol.bits), b, bs, FALSE);
	memset(b + len, 0, bs - len);
	if (NT_SUCCESS(st)) {
		mdl = IoAllocateMdl(b, bs, FALSE, FALSE, NULL);
		if (mdl) {
			MmBuildMdlForNonPagedPool(mdl);
			st = vol_write(v, (LONGLONG)(blk << v->vol.bits), mdl, 0, bs);
			IoFreeMdl(mdl);
		} else {
			st = STATUS_INSUFFICIENT_RESOURCES;
		}
	}
	pfree(b);
	return st;
}

/* What follows the valid data in its block becomes zeros, on the disc (f->paging held, exclusive). */
static NTSTATUS zero_tail(struct fcb *f)
{
	struct vcb *v = f->vcb;
	LONGLONG valid = f->hdr.ValidDataLength.QuadPart;
	u32 in = (u32)valid & (v->vol.bs - 1);
	struct u26_ext m;
	u64 blk;

	/* (write-once: a block already recorded keeps what it has) */
	if (!in || f->node.inicb || !u26_file_map(&f->node.f, (u32)(valid >> v->vol.bits), &m) ||
	    m.type != U26_EXT_RECORDED || u26_wmap(&v->vol, m.pref, m.lbn, &blk))
		return STATUS_SUCCESS;
	return write_block(v, blk, NULL, in);
}

/*
 * Blocks for [off, end) of the file. Those only partly written, where the
 * rest counts as data (below the valid length, or not through the cache),
 * start as zeros. v->res held.
 */
static NTSTATUS alloc_range(struct fcb *f, LONGLONG off, LONGLONG end, BOOLEAN direct)
{
	struct vcb *v = f->vcb;
	u32 bs = v->vol.bs, fb = (u32)(off >> v->vol.bits), first = fb, last = (u32)((end - 1) >> v->vol.bits);
	LONGLONG valid = f->hdr.ValidDataLength.QuadPart;
	NTSTATUS st = STATUS_SUCCESS;
	struct u26_ext m;
	u32 lbn, got;
	u64 blk;
	int err;

	if ((end - 1) >> v->vol.bits > 0xFFFFFFF0LL)
		return STATUS_DISK_FULL;
	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	while (fb <= last && NT_SUCCESS(st)) {
		BOOLEAN head, tail;
		if (u26_file_map(&f->node.f, fb, &m) && m.type == U26_EXT_RECORDED) {
			if (m.len > last - fb)
				break;
			fb += m.len;
			continue;
		}
		if (fb > covered(&f->node.f))
			f->holes = TRUE;
		err = ext_room(f, 6);
		if (!err) {
			got = f->node.naed;
			err = u26_node_reserve(&v->vol, &v->io, &f->node, 6);
			if (f->node.naed != got)
				f->dirty = TRUE;
		}
		if (!err)
			err = u26_file_alloc(&f->node.f, &v->rw.sp, bs, fb, last - fb + 1, &lbn, &got);
		if (!err)
			err = u26_wmap(&v->vol, f->node.f.dpref, lbn, &blk);
		if (err) {
			st = vol_status(v, err);
			break;
		}
		vol_forget(v, blk, got);
		f->dirty = TRUE;
		head = fb == first && ((u32)off & (bs - 1)) && (direct || ((LONGLONG)fb << v->vol.bits) < valid);
		tail = fb + got - 1 == last && ((u32)end & (bs - 1)) && (direct || ((LONGLONG)last << v->vol.bits) < valid);
		if (head)
			st = write_block(v, blk, (const u8 *)"", 0);
		if (tail && NT_SUCCESS(st) && !(head && got == 1))
			st = write_block(v, blk + got - 1, (const u8 *)"", 0);
		fb += got;
	}
	ExReleaseResourceLite(&f->paging);
	return st;
}

/* Extents and zeros on the disc agree with the file's size, however it was written. */
NTSTATUS fcb_settle(struct fcb *f)
{
	struct vcb *v = f->vcb;
	LONGLONG size;
	NTSTATUS st = STATUS_SUCCESS;
	int err = 0;
	u32 keep;

	if (f->dir || f->node.inicb || f->unlinked)
		return STATUS_SUCCESS;
	ExAcquireResourceExclusiveLite(&f->res, TRUE);
	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	size = f->hdr.FileSize.QuadPart;
	keep = (u32)((size + v->vol.bs - 1) >> v->vol.bits);
	if (f->hdr.ValidDataLength.QuadPart < size) {
		st = zero_tail(f);
		set64(&f->hdr.ValidDataLength, size);
	}
	if (covered(&f->node.f) != keep) {
		if (covered(&f->node.f) < keep)
			f->holes = TRUE;
		err = ext_room(f, 2);
		if (!err)
			err = u26_file_truncate(&f->node.f, &v->rw.sp, v->vol.bs, (u64)size);
	}
	f->dirty = TRUE;
	ExReleaseResourceLite(&f->paging);
	ExReleaseResourceLite(&f->res);
	return err ? vol_status(v, err) : st;
}

/* The entry, to the block cache. */
NTSTATUS fcb_store(struct fcb *f)
{
	struct vcb *v = f->vcb;
	int err;

	if (f->unlinked)
		return STATUS_SUCCESS;
	if (!f->dir && !f->node.inicb)
		f->node.f.size = (u64)f->hdr.FileSize.QuadPart;
	err = u26_node_store(&v->vol, &v->io, &f->node, v->scratch, 0);
	if (!err)
		f->dirty = FALSE;
	else
		trace("udf26: cannot store entry %u: %d\n", f->node.lbn, err);
	return vol_status(v, err);
}

/*
 * A file about to be written: its contents out of its entry, into blocks of
 * its own; space set aside but never written becomes a hole.
 */
NTSTATUS prepare_write(struct fcb *f)
{
	struct vcb *v = f->vcb;
	struct u26_file *u = &f->node.f;
	NTSTATUS st = STATUS_SUCCESS;
	u32 lbn, got, i;
	u64 blk;
	int err = 0;

	if (f->prepared || f->dir)
		return STATUS_SUCCESS;
	for (i = 0; i < u->n && u->ext[i].type != U26_EXT_ALLOCATED; i++)
		;
	if (f->node.inicb || i < u->n) {
		st = vol_begin(v);
		if (!NT_SUCCESS(st))
			return st;
	}
	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	if (f->node.inicb) {
		u->n = 0;
		if (u->size) {
			err = ext_room(f, 4);
			if (!err)
				err = u26_file_alloc(u, &v->rw.sp, v->vol.bs, 0, 1, &lbn, &got);
			if (!err)
				err = u26_wmap(&v->vol, u->dpref, lbn, &blk);
			if (!err) {
				vol_forget(v, blk, 1);
				st = write_block(v, blk, f->node.idata, (u32)u->size);
			}
		}
		if (!err && NT_SUCCESS(st)) {
			f->node.inicb = 0;
			f->dirty = TRUE;
		}
	}
	for (i = 0; i < u->n; i++) {
		if (u->ext[i].type == U26_EXT_ALLOCATED) {
			u26_space_free(&v->rw.sp, u->ext[i].pref, u->ext[i].lbn, u->ext[i].len);
			u->ext[i].type = U26_EXT_UNALLOCATED;
			u->ext[i].lbn = 0;
			f->dirty = TRUE;
		}
		if (u->ext[i].type == U26_EXT_UNALLOCATED)
			f->holes = TRUE;
	}
	if ((LONGLONG)covered(u) << v->vol.bits < f->hdr.FileSize.QuadPart)
		f->holes = TRUE;
	ExReleaseResourceLite(&f->paging);
	if (!err && NT_SUCCESS(st))
		f->prepared = TRUE;
	return err ? vol_status(v, err) : st;
}

struct sizes_args { PFILE_OBJECT fo; struct fcb *f; };

static void __cdecl tell_cache(void *p)
{
	struct sizes_args *a = p;

	CcSetFileSizes(a->fo, (PCC_FILE_SIZES)&a->f->hdr.AllocationSize);
}

/* The sizes Windows goes by (f->res held, exclusive); the cache manager is told. */
static NTSTATUS new_size(struct fcb *f, PFILE_OBJECT fo, LONGLONG size)
{
	struct sizes_args a = { fo, f };
	LONGLONG bs = f->vcb->vol.bs;

	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	set64(&f->hdr.FileSize, size);
	set64(&f->hdr.AllocationSize, (size + bs - 1) & ~(bs - 1));
	if (f->hdr.ValidDataLength.QuadPart > size)
		set64(&f->hdr.ValidDataLength, size);
	ExReleaseResourceLite(&f->paging);
	f->dirty = TRUE;
	return nt_try(tell_cache, &a);
}

/* SetEndOfFile. v->res held. */
NTSTATUS set_size(struct fcb *f, PFILE_OBJECT fo, LONGLONG size)
{
	struct vcb *v = f->vcb;
	LARGE_INTEGER n;
	LONGLONG old;
	NTSTATUS st;
	int err = 0;

	n.QuadPart = size;
	if (size < 0)
		return STATUS_INVALID_PARAMETER;
	if (!NT_SUCCESS(st = vol_begin(v)) || !NT_SUCCESS(st = prepare_write(f)))
		return st;
	ExAcquireResourceExclusiveLite(&f->res, TRUE);
	old = f->hdr.FileSize.QuadPart;
	if (size < old) {
		if (!MmCanFileBeTruncated(&f->section, &n)) {
			ExReleaseResourceLite(&f->res);
			return STATUS_USER_MAPPED_FILE;
		}
		st = new_size(f, fo, size);
		ExAcquireResourceExclusiveLite(&f->paging, TRUE);
		if ((LONGLONG)covered(&f->node.f) << v->vol.bits > size) {
			err = ext_room(f, 2);
			if (!err)
				err = u26_file_truncate(&f->node.f, &v->rw.sp, v->vol.bs, (u64)size);
		}
		ExReleaseResourceLite(&f->paging);
	} else if (size > old) {
		if ((u64)(size - old) >> v->vol.bits > vol_free_blocks(v)) {
			st = STATUS_DISK_FULL;
		} else {
			ExAcquireResourceExclusiveLite(&f->paging, TRUE);
			st = zero_tail(f);
			ExReleaseResourceLite(&f->paging);
			if (NT_SUCCESS(st))
				st = new_size(f, fo, size);
		}
	}
	if (NT_SUCCESS(st) && size != old)
		touch(f);
	ExReleaseResourceLite(&f->res);
	return err ? vol_status(v, err) : st;
}

/* ---- data ---- */

static BOOLEAN all_zeros(const u8 *p, u32 n)
{
	while (n && !*p) {
		p++;
		n--;
	}
	return !n;
}

/* The request's data to the file's blocks (f->paging held). STATUS_RETRY: *at is in a hole, and not zeros. */
static NTSTATUS write_data(struct fcb *f, PIRP irp, LONGLONG off, ULONG len, ULONG *at)
{
	struct vcb *v = f->vcb;
	u32 bs = v->vol.bs;
	NTSTATUS st = STATUS_SUCCESS;

	while (*at < len && NT_SUCCESS(st)) {
		u64 pos = (u64)off + *at, blk, b;
		u32 in = (u32)pos & (bs - 1), n = len - *at, k;
		int err;
		struct u26_ext m;

		if (!u26_file_map(&f->node.f, (u32)(pos >> v->vol.bits), &m) || m.type != U26_EXT_RECORDED) {
			u8 *p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
			if (!p)
				return STATUS_INSUFFICIENT_RESOURCES;
			if (n > bs - in)
				n = bs - in;
			if (!all_zeros(p + *at, n))
				return STATUS_RETRY;
			*at += n;
			continue;
		}
		/* (write-once: a block recorded in an earlier commit cannot be written again) */
		if ((err = u26_wmap(&v->vol, m.pref, m.lbn, &blk)) != 0)
			return err == -U26_EROFS ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_FILE_CORRUPT_ERROR;
		for (k = 1; k < m.len && k * bs - in < n && k * bs < 131072; k++)
			if (u26_wmap(&v->vol, m.pref, m.lbn + k, &b) || b != blk + k)
				break;
		if (n > k * bs - in)
			n = k * bs - in;
		st = vol_write(v, (LONGLONG)(blk << v->vol.bits) + in, irp->MdlAddress, *at, n);
		if (NT_SUCCESS(st))
			*at += n;
	}
	return st;
}

/* The lazy writer and mapped files. */
static NTSTATUS paging_write(struct fcb *f, PIRP irp, LONGLONG off, ULONG len)
{
	struct vcb *v = f->vcb;
	LONGLONG size;
	ULONG n, at = 0, tries;
	LARGE_INTEGER t;
	NTSTATUS st;

	t.QuadPart = -SECOND / 100;
	for (tries = 0; ; ) {
		ExAcquireSharedStarveExclusive(&f->paging, TRUE);
		size = f->hdr.FileSize.QuadPart;
		n = len;
		if (off >= size)
			n = 0;                          /* cut off meanwhile */
		else if (n > size - off)
			n = ((ULONG)(size - off) + v->vol.bs - 1) & ~(v->vol.bs - 1);
		if (n > len)
			n = len;
		st = write_data(f, irp, off, n, &at);
		if (NT_SUCCESS(st)) {
			LONGLONG end = off + n < size ? off + n : size;
			if (n && end > f->hdr.ValidDataLength.QuadPart)
				set64(&f->hdr.ValidDataLength, end);
		}
		ExReleaseResourceLite(&f->paging);
		if (st != STATUS_RETRY)
			break;
		/* a mapped file was written where it has no block yet */
		if (!ExAcquireResourceExclusiveLite(&v->res, FALSE)) {
			if (++tries > 100)
				return STATUS_FILE_LOCK_CONFLICT;       /* whoever asks tries again */
			KeDelayExecutionThread(KernelMode, FALSE, &t);
			continue;
		}
		st = v->dead ? STATUS_FILE_INVALID : vol_begin(v);
		if (NT_SUCCESS(st))
			st = alloc_range(f, off + at, off + at + 1, TRUE);
		ExReleaseResourceLite(&v->res);
		if (!NT_SUCCESS(st))
			break;
	}
	irp->IoStatus.Information = NT_SUCCESS(st) ? len : 0;
	return st;
}

struct cw_args { PFILE_OBJECT fo; struct fcb *f; PIRP irp; LARGE_INTEGER off; ULONG len; void *buf; };

static void __cdecl cached_write(void *p)
{
	struct cw_args *a = p;

	if (!a->fo->PrivateCacheMap)
		CcInitializeCacheMap(a->fo, (PCC_FILE_SIZES)&a->f->hdr.AllocationSize, FALSE, &g.callbacks, a->f);
	if (a->buf) {
		CcCopyWrite(a->fo, &a->off, a->len, TRUE, a->buf);
		a->irp->IoStatus.Information = a->len;
	} else {
		CcPrepareMdlWrite(a->fo, &a->off, a->len, &a->irp->MdlAddress, &a->irp->IoStatus);
	}
}

static NTSTATUS write_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);
	ULONG len = sp->Parameters.Write.Length, at = 0;
	BOOLEAN direct = (irp->Flags & IRP_NOCACHE) != 0, quick = FALSE;
	LARGE_INTEGER off = sp->Parameters.Write.ByteOffset;
	BOOLEAN append = off.LowPart == FILE_WRITE_TO_END_OF_FILE && off.HighPart == -1;
	struct cw_args a = { fo, f, irp, off, len, NULL };
	LONGLONG end, old;
	NTSTATUS st;

	if (!append && off.QuadPart < 0)
		return STATUS_INVALID_PARAMETER;
	if (!FsRtlCheckLockForWriteAccess(&f->locks, irp))
		return STATUS_FILE_LOCK_CONFLICT;
	if (!(sp->MinorFunction & IRP_MN_MDL) && !(a.buf = irp_buffer(irp, len, IoReadAccess, &st)))
		return st;
	if (!direct) {
		CcCanIWrite(fo, len, TRUE, FALSE);      /* waits while there is too much to write */
		/* over what is there: only the cache is concerned */
		ExAcquireResourceSharedLite(&f->res, TRUE);
		if (!append && v->open && f->prepared && !f->holes && !f->unlinked &&
		    off.QuadPart + len <= f->hdr.ValidDataLength.QuadPart) {
			quick = TRUE;
			st = nt_try(cached_write, &a);
			fo->Flags |= FO_FILE_MODIFIED;
			v->last = system_time();
			v->changed = TRUE;
		}
		ExReleaseResourceLite(&f->res);
		if (quick)
			goto done;
	}
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (v->dead || f->unlinked) {
		ExReleaseResourceLite(&v->res);
		return STATUS_FILE_INVALID;
	}
	st = vol_begin(v);
	if (NT_SUCCESS(st))
		st = prepare_write(f);
	ExAcquireResourceExclusiveLite(&f->res, TRUE);
	old = f->hdr.FileSize.QuadPart;
	if (append)
		off.QuadPart = old;
	a.off = off;
	end = off.QuadPart + len;
	if (NT_SUCCESS(st) && direct) {
		if ((off.QuadPart | len) & (v->sector - 1))
			st = STATUS_INVALID_PARAMETER;
		else if (f->section.DataSectionObject) {
			IO_STATUS_BLOCK io;
			CcFlushCache(&f->section, &off, len, &io);
			CcPurgeCacheSection(&f->section, &off, len, FALSE);
		}
	}
	if (NT_SUCCESS(st) && off.QuadPart > f->hdr.ValidDataLength.QuadPart) {
		ExAcquireResourceExclusiveLite(&f->paging, TRUE);
		st = zero_tail(f);
		ExReleaseResourceLite(&f->paging);
	}
	if (NT_SUCCESS(st))
		st = alloc_range(f, off.QuadPart, end, direct);
	if (NT_SUCCESS(st) && end > old)
		st = new_size(f, fo, end);
	if (NT_SUCCESS(st))
		touch(f);
	ExReleaseResourceLite(&v->res);
	if (NT_SUCCESS(st) && direct) {
		ExAcquireSharedStarveExclusive(&f->paging, TRUE);
		st = write_data(f, irp, off.QuadPart, len, &at);
		ExReleaseResourceLite(&f->paging);
		irp->IoStatus.Information = NT_SUCCESS(st) ? len : 0;
	} else if (NT_SUCCESS(st)) {
		st = nt_try(cached_write, &a);
	}
	if (NT_SUCCESS(st) && end > f->hdr.ValidDataLength.QuadPart) {
		ExAcquireResourceExclusiveLite(&f->paging, TRUE);
		set64(&f->hdr.ValidDataLength, end);
		ExReleaseResourceLite(&f->paging);
	}
	ExReleaseResourceLite(&f->res);
done:
	if (NT_SUCCESS(st) && (fo->Flags & FO_WRITE_THROUGH) && !direct) {
		IO_STATUS_BLOCK io;
		CcFlushCache(&f->section, &off, len, &io);
		st = io.Status;
	}
	if (NT_SUCCESS(st) && (fo->Flags & FO_SYNCHRONOUS_IO))
		fo->CurrentByteOffset.QuadPart = off.QuadPart + len;
	if (!NT_SUCCESS(st)) {
		irp->IoStatus.Information = 0;
		trace("udf26: write at %u+%u: %08x\n", off.LowPart, len, (u32)st);
	}
	return st;
}

NTSTATUS do_write(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);

	irp->IoStatus.Information = 0;
	if (!f)
		return !CCB(fo) ? STATUS_INVALID_DEVICE_REQUEST :
		       sp->Parameters.Write.Length ? raw_io(v, irp, sp) : STATUS_SUCCESS;
	if (sp->MinorFunction & IRP_MN_COMPLETE) {
		LARGE_INTEGER off = sp->Parameters.Write.ByteOffset;
		CcMdlWriteComplete(fo, &off, irp->MdlAddress);
		irp->MdlAddress = NULL;
		return STATUS_SUCCESS;
	}
	if (v->dead)
		return STATUS_FILE_INVALID;
	if (!v->writable)
		return STATUS_MEDIA_WRITE_PROTECTED;
	if (f->dir)
		return STATUS_INVALID_DEVICE_REQUEST;
	if (!sp->Parameters.Write.Length)
		return STATUS_SUCCESS;
	if (irp->Flags & IRP_PAGING_IO)
		return paging_write(f, irp, sp->Parameters.Write.ByteOffset.QuadPart, sp->Parameters.Write.Length);
	return write_file(v, irp, sp);
}

/* ---- names ---- */

/* "\a\b" into "\a" (or "\") and "b" */
void path_split(const UNICODE_STRING *path, UNICODE_STRING *dir, UNICODE_STRING *name)
{
	USHORT i = path->Length / 2;

	while (i && path->Buffer[i - 1] != '\\')
		i--;
	name->Buffer = path->Buffer + i;
	name->Length = name->MaximumLength = path->Length - 2 * i;
	dir->Buffer = path->Buffer;
	dir->Length = dir->MaximumLength = i > 1 ? 2 * (i - 1) : 2;
}

/* A name as the disc keeps it: its length, or 0 if it cannot be one. */
static u32 to_cs0(const UNICODE_STRING *name, u8 *out)
{
	u32 n = name->Length / 2, i;
	BOOLEAN wide = FALSE;

	for (i = 0; i < n; i++) {
		WCHAR c = name->Buffer[i];
		if (c < 32 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' ||
		    c == '\\' || c == '|')
			return 0;
		if (c > 255)
			wide = TRUE;
	}
	if (!n || 1 + (wide ? 2 * n : n) > 255)
		return 0;
	out[0] = wide ? 16 : 8;
	for (i = 0; i < n; i++)
		if (wide) {
			out[1 + 2 * i] = (u8)(name->Buffer[i] >> 8);
			out[2 + 2 * i] = (u8)name->Buffer[i];
		} else {
			out[1 + i] = (u8)name->Buffer[i];
		}
	return 1 + (wide ? 2 * n : n);
}

/* Whoever watches the directory (Explorer) hears about it. */
void report(struct vcb *v, UNICODE_STRING *path, ULONG filter, ULONG action)
{
	UNICODE_STRING d, n;

	path_split(path, &d, &n);
	FsRtlNotifyFullReportChange(v->notify_sync, &v->notify_list, (PSTRING)path,
				    (USHORT)((u8 *)n.Buffer - (u8 *)path->Buffer), NULL, NULL, filter, action, NULL);
}

static NTSTATUS dir_add(struct fcb *d, const u8 *cs, u32 len, u8 chars, struct fcb *f)
{
	struct vcb *v = d->vcb;
	u32 bs = v->vol.bs, cap;
	NTSTATUS st = dir_data(d);
	int err;
	u8 *p;

	if (!NT_SUCCESS(st))
		return st;
	cap = (((u32)d->node.f.size + u26_fid_len(len) + bs - 1) & ~(bs - 1)) + bs;
	if (cap > d->data_cap) {
		cap += cap / 4 & ~(bs - 1);
		p = palloc(cap);
		if (!p)
			return STATUS_INSUFFICIENT_RESOURCES;
		memcpy(p, d->data, (u32)d->node.f.size);
		pfree(d->data);
		d->data = p;
		d->data_cap = cap;
	}
	if ((err = ext_room(d, 6)))
		return vol_status(v, err);
	touch(d);
	err = u26_dir_insert(&v->vol, &v->io, &v->rw.sp, &d->node, d->data, d->data_cap, cs, (u8)len, chars, f->node.lbn,
			     f->node.pref, (u32)f->node.unique, v->scratch);
	if (err) {
		trace("udf26: cannot add an entry: %d\n", err);
		dir_forget(d);
	} else {
		d->dirty = FALSE;
	}
	return vol_status(v, err);
}

static NTSTATUS dir_del(struct fcb *d, u32 off)
{
	struct vcb *v = d->vcb;
	int err;

	touch(d);
	err = u26_dir_remove(&v->vol, &v->io, &d->node, d->data, d->data_cap, off, v->scratch);
	if (err)
		dir_forget(d);
	return vol_status(v, err);
}

/* A new file or directory at path, whose last name does not exist. */
NTSTATUS make_file(struct vcb *v, UNICODE_STRING *path, BOOLEAN dir, ULONG attr, struct fcb **out)
{
	UNICODE_STRING dn, name;
	u8 *cs = palloc(256);
	u32 len, lbn, got;
	struct fcb *d, *f = NULL;
	struct u26_node *n;
	NTSTATUS st;
	int err;

	path_split(path, &dn, &name);
	if (!cs)
		return STATUS_INSUFFICIENT_RESOURCES;
	len = to_cs0(&name, cs);
	st = len ? path_walk(v, &dn, &d) : STATUS_OBJECT_NAME_INVALID;
	if (!NT_SUCCESS(st)) {
		pfree(cs);
		return st == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : st;
	}
	st = !d->dir ? STATUS_OBJECT_PATH_NOT_FOUND : d->unlinked || d->doom.Buffer ? STATUS_DELETE_PENDING : vol_begin(v);
	if (NT_SUCCESS(st) && !(f = fcb_new(v)))
		st = STATUS_INSUFFICIENT_RESOURCES;
	if (!NT_SUCCESS(st))
		goto out;
	n = &f->node;
	f->unlinked = TRUE;                             /* until it has a name */
	n->lbn = 0xFFFFFFFF;
	n->idata = palloc(v->vol.bs);
	n->f.ext = palloc(8 * sizeof(*n->f.ext));
	if (!n->idata || !n->f.ext) {
		st = STATUS_INSUFFICIENT_RESOURCES;
		goto out;
	}
	n->f.cap = 8;
	err = u26_space_alloc(&v->rw.sp, v->fe_pref, d->node.lbn, 1, &lbn, &got);
	if (err) {
		st = vol_status(v, err);
		goto out;
	}
	n->pref = v->fe_pref;
	n->efe = d->node.efe;
	n->tagver = d->node.tagver;
	n->ftype = dir ? U26_FT_DIR : U26_FT_FILE;
	n->unique = u26_rw_unique(&v->rw);
	n->parent_lbn = d->node.lbn;
	n->parent_pref = d->node.pref;
	n->f.goal = lbn;
	n->links = 1;
	n->uid = n->gid = 0xFFFFFFFF;
	u26_mode_to_perms((dir ? 0777 : 0666) & (!dir && (attr & FILE_ATTRIBUTE_READONLY) ? ~0222 : ~0), &n->perms,
			  &n->icbflags);
	sys_time(&n->mtime, &n->mtime_ns);
	n->atime = n->ctime = n->mtime;
	n->atime_ns = n->ctime_ns = n->mtime_ns;
	if (dir) {
		n->inicb = 1;                           /* contents: the parent entry */
		n->f.size = u26_put_fid(n->idata, n->tagver, lbn, U26_FIDC_DIRECTORY | U26_FIDC_PARENT, NULL, 0,
					d->node.lbn, d->node.pref, (u32)d->node.unique, v->vol.bs);
	}
	n->lbn = lbn;
	fcb_ready(f);
	f->prepared = TRUE;
	f->hidden = (attr & FILE_ATTRIBUTE_HIDDEN) != 0;
	st = vol_status(v, u26_node_store(&v->vol, &v->io, n, v->scratch, 1));
	if (NT_SUCCESS(st))
		st = dir_add(d, cs, len, (dir ? U26_FIDC_DIRECTORY : 0) | (f->hidden ? U26_FIDC_HIDDEN : 0), f);
	if (!NT_SUCCESS(st)) {
		u26_space_free(&v->rw.sp, v->fe_pref, lbn, 1);
		n->lbn = 0xFFFFFFFF;
		goto out;
	}
	f->unlinked = FALSE;
	if (dir) {
		v->rw.lv.ndirs++;
		d->node.links++;
		fcb_store(d);
	} else {
		v->rw.lv.nfiles++;
	}
	report(v, path, dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED);
	*out = f;
	f = NULL;
out:
	if (f)
		fcb_put(f);
	fcb_put(d);
	pfree(cs);
	return st;
}

/* May it be deleted (or replaced)? */
NTSTATUS may_delete(struct fcb *f)
{
	struct info i;
	NTSTATUS st;

	if (!f->vcb->writable)
		return STATUS_MEDIA_WRITE_PROTECTED;
	fcb_info(f, &i);
	if ((i.attr & FILE_ATTRIBUTE_READONLY) || (f->node.lbn == f->vcb->root_lbn && f->node.pref == f->vcb->root_pref))
		return STATUS_CANNOT_DELETE;
	if (f->dir) {
		st = dir_data(f);
		return !NT_SUCCESS(st) ? st : u26_dir_empty(f->data, (u32)f->node.f.size) ? STATUS_SUCCESS :
		       STATUS_DIRECTORY_NOT_EMPTY;
	}
	return MmFlushImageSection(&f->section, MmFlushForDelete) ? STATUS_SUCCESS : STATUS_CANNOT_DELETE;
}

/* One name less for f; without any, its blocks go back. fo: the handle it is open by, if any. */
static void drop_link(struct fcb *f, PFILE_OBJECT fo)
{
	struct vcb *v = f->vcb;
	LARGE_INTEGER zero;

	if (!f->dir && f->node.links > 1) {
		f->node.links--;
		sys_time(&f->node.ctime, &f->node.ctime_ns);
		f->dirty = TRUE;
		return;
	}
	zero.QuadPart = 0;
	f->unlinked = TRUE;
	f->dirty = FALSE;
	ExAcquireResourceExclusiveLite(&f->res, TRUE);
	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	set64(&f->hdr.FileSize, 0);                     /* what is still to be written is dropped */
	set64(&f->hdr.ValidDataLength, 0);
	set64(&f->hdr.AllocationSize, 0);
	ExReleaseResourceLite(&f->paging);
	if (fo)
		CcUninitializeCacheMap(fo, &zero, NULL);
	if (f->section.DataSectionObject)
		CcPurgeCacheSection(&f->section, NULL, 0, FALSE);
	ExAcquireResourceExclusiveLite(&f->paging, TRUE);
	u26_node_free_space(&f->node, v->vol.bs);
	f->node.f.n = 0;
	f->node.f.size = 0;
	f->node.lbn = 0xFFFFFFFF;                       /* its block may be another file's from now on */
	ExReleaseResourceLite(&f->paging);
	ExReleaseResourceLite(&f->res);
	if (f->dir && v->rw.lv.ndirs)
		v->rw.lv.ndirs--;
	if (!f->dir && v->rw.lv.nfiles)
		v->rw.lv.nfiles--;
}

/* The entry at path goes away, and what it names if that was its last (fo: open by this handle, the last). */
NTSTATUS delete_path(struct vcb *v, UNICODE_STRING *path, PFILE_OBJECT fo)
{
	UNICODE_STRING dn, name;
	struct fcb *d, *t = NULL;
	struct u26_fid e;
	u32 off;
	NTSTATUS st;

	path_split(path, &dn, &name);
	st = path_walk(v, &dn, &d);
	if (!NT_SUCCESS(st))
		return st;
	st = dir_find(d, &name, &e, &off);
	if (NT_SUCCESS(st))
		st = fcb_get(v, e.pref, e.lbn, &t);
	if (NT_SUCCESS(st))
		st = vol_begin(v);
	if (NT_SUCCESS(st))
		st = dir_del(d, off);
	if (NT_SUCCESS(st)) {
		if (t->dir && d->node.links > 1)
			d->node.links--;
		fcb_store(d);
		drop_link(t, fo && FCB(fo) == t ? fo : NULL);
		report(v, path, t->dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_REMOVED);
	}
	if (t)
		fcb_put(t);
	fcb_put(d);
	return st;
}

/* Is anything open below path? */
static BOOLEAN open_below(struct vcb *v, UNICODE_STRING *path)
{
	UNICODE_STRING p;
	PLIST_ENTRY e;

	for (e = v->ccbs.Flink; e != &v->ccbs; e = e->Flink) {
		struct ccb *c = CONTAINING_RECORD(e, struct ccb, link);
		p = c->path;
		if (p.Length <= path->Length || p.Buffer[path->Length / 2] != '\\')
			continue;
		p.Length = path->Length;
		if (RtlEqualUnicodeString(&p, path, TRUE))
			return TRUE;
	}
	return FALSE;
}

static BOOLEAN copy_string(UNICODE_STRING *to, const UNICODE_STRING *from)
{
	to->Buffer = palloc(from->Length);
	if (!to->Buffer)
		return FALSE;
	memcpy(to->Buffer, from->Buffer, from->Length);
	to->Length = to->MaximumLength = from->Length;
	return TRUE;
}

/* The directory entry of c->path, again with other characteristics (the hidden flag). */
static NTSTATUS set_chars(struct vcb *v, struct ccb *c, BOOLEAN hidden)
{
	UNICODE_STRING dn, name;
	struct fcb *d, *t = NULL;
	struct u26_fid e;
	u32 off, len;
	u8 *cs = palloc(256), chars;
	NTSTATUS st;

	if (!cs)
		return STATUS_INSUFFICIENT_RESOURCES;
	path_split(&c->path, &dn, &name);
	st = path_walk(v, &dn, &d);
	if (NT_SUCCESS(st)) {
		st = dir_find(d, &name, &e, &off);
		if (NT_SUCCESS(st))
			st = fcb_get(v, e.pref, e.lbn, &t);
		if (NT_SUCCESS(st)) {
			len = e.name_len;
			memcpy(cs, e.name, len);
			chars = (e.chars & ~U26_FIDC_HIDDEN) | (hidden ? U26_FIDC_HIDDEN : 0);
			st = dir_del(d, off);
			if (NT_SUCCESS(st))
				st = dir_add(d, cs, len, chars, t);
			if (NT_SUCCESS(st))
				t->hidden = hidden;
		}
		if (t)
			fcb_put(t);
		fcb_put(d);
	}
	pfree(cs);
	return st;
}

static NTSTATUS rename_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	FILE_RENAME_INFORMATION *r = irp->AssociatedIrp.SystemBuffer;
	PFILE_OBJECT tfo = sp->Parameters.SetFile.FileObject;
	struct ccb *c = CCB(sp->FileObject);
	struct fcb *f = FCB(sp->FileObject), *od = NULL, *nd = NULL, *o = NULL, *t = NULL;
	UNICODE_STRING odn, oname, ndn, nname, path, given, np = { 0, 0, NULL };
	struct u26_fid e, te;
	u32 off, toff, len;
	BOOLEAN same = FALSE;
	PLIST_ENTRY l;
	u8 *cs = NULL;
	NTSTATUS st;

	if (sp->Parameters.SetFile.Length < sizeof(*r) ||
	    r->FileNameLength > sp->Parameters.SetFile.Length - FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName))
		return STATUS_INVALID_PARAMETER;
	if (c->path.Length <= 2 || f->doom.Buffer)
		return STATUS_ACCESS_DENIED;
	if (f->dir && open_below(v, &c->path))
		return STATUS_ACCESS_DENIED;
	given.Buffer = r->FileName;
	given.Length = given.MaximumLength = (USHORT)r->FileNameLength;
	path_split(&c->path, &odn, &oname);
	path_split(&given, &path, &nname);
	ndn = tfo ? CCB(tfo)->path : odn;
	cs = palloc(256);
	np.MaximumLength = (USHORT)(ndn.Length + 2 + nname.Length);
	np.Buffer = palloc(np.MaximumLength);
	if (!cs || !np.Buffer) {
		st = STATUS_INSUFFICIENT_RESOURCES;
		goto out;
	}
	len = to_cs0(&nname, cs);
	if (!len) {
		st = STATUS_OBJECT_NAME_INVALID;
		goto out;
	}
	RtlAppendUnicodeStringToString(&np, &ndn);
	if (ndn.Length > 2)
		RtlAppendUnicodeToString(&np, L"\\");
	RtlAppendUnicodeStringToString(&np, &nname);

	if (!NT_SUCCESS(st = path_walk(v, &odn, &od)) || !NT_SUCCESS(st = path_walk(v, &ndn, &nd)) ||
	    !NT_SUCCESS(st = dir_find(od, &oname, &e, &off)) || !NT_SUCCESS(st = fcb_get(v, e.pref, e.lbn, &o)))
		goto out;
	if (!NT_SUCCESS(st = vol_begin(v)))
		goto out;
	st = dir_find(nd, &nname, &te, &toff);
	if (NT_SUCCESS(st)) {
		same = nd == od && toff == off;
		if (!same) {
			st = STATUS_OBJECT_NAME_COLLISION;
			if (!r->ReplaceIfExists || !NT_SUCCESS(st = fcb_get(v, te.pref, te.lbn, &t)))
				goto out;
			st = t->dir || t->handles || !NT_SUCCESS(may_delete(t)) ? STATUS_ACCESS_DENIED : delete_path(v, &np, NULL);
			if (!NT_SUCCESS(st))
				goto out;
		}
	} else if (st != STATUS_OBJECT_NAME_NOT_FOUND) {
		goto out;
	}
	if (same)                                       /* only its case changes */
		st = dir_del(od, off);
	else
		st = STATUS_SUCCESS;
	if (NT_SUCCESS(st))
		st = dir_add(nd, cs, len, e.chars & (U26_FIDC_HIDDEN | U26_FIDC_DIRECTORY), o);
	if (NT_SUCCESS(st) && !same && NT_SUCCESS(st = dir_data(od)))
		st = dir_del(od, off);
	if (NT_SUCCESS(st) && o->dir && od != nd) {
		st = dir_data(o);                       /* its parent entry names the new one */
		if (NT_SUCCESS(st))
			st = vol_status(v, u26_dir_set_parent(&v->vol, &v->io, &o->node, o->data, o->data_cap, nd->node.lbn,
							      nd->node.pref, (u32)nd->node.unique, v->scratch));
		if (od->node.links > 1)
			od->node.links--;
		nd->node.links++;
	}
	if (!NT_SUCCESS(st))
		goto out;
	fcb_store(od);
	if (nd != od)
		fcb_store(nd);
	sys_time(&o->node.ctime, &o->node.ctime_ns);
	o->dirty = TRUE;
	{
		ULONG filter = o->dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
		report(v, &c->path, filter, od == nd ? FILE_ACTION_RENAMED_OLD_NAME : FILE_ACTION_REMOVED);
		report(v, &np, filter, od == nd ? FILE_ACTION_RENAMED_NEW_NAME : FILE_ACTION_ADDED);
	}
	/* every handle opened by the old path has the new one */
	given = c->path;
	for (l = v->ccbs.Flink; l != &v->ccbs; l = l->Flink) {
		struct ccb *x = CONTAINING_RECORD(l, struct ccb, link);
		if (x != c && RtlEqualUnicodeString(&x->path, &given, TRUE) && copy_string(&path, &np)) {
			pfree(x->path.Buffer);
			x->path = path;
		}
	}
	pfree(c->path.Buffer);
	c->path = np;
	np.Buffer = NULL;
out:
	if (t)
		fcb_put(t);
	if (o)
		fcb_put(o);
	if (nd)
		fcb_put(nd);
	if (od)
		fcb_put(od);
	pfree(np.Buffer);
	pfree(cs);
	return st;
}

/* ---- information ---- */

NTSTATUS set_basic(struct vcb *v, struct fcb *f, struct ccb *c, FILE_BASIC_INFORMATION *b)
{
	struct u26_node *n = &f->node;
	NTSTATUS st = vol_begin(v);

	if (!NT_SUCCESS(st))
		return st;
	if (b->LastAccessTime.QuadPart > 0)
		to_unix(b->LastAccessTime.QuadPart, &n->atime, &n->atime_ns);
	if (b->LastWriteTime.QuadPart > 0)
		to_unix(b->LastWriteTime.QuadPart, &n->mtime, &n->mtime_ns);
	if (b->LastWriteTime.QuadPart)
		c->mtime_set = TRUE;                    /* (also -1: leave it alone from now on) */
	if (b->CreationTime.QuadPart > 0)
		to_unix(b->CreationTime.QuadPart, &n->ctime, &n->ctime_ns);
	f->dirty = TRUE;
	if (b->FileAttributes) {
		BOOLEAN hidden = (b->FileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
		if (!f->dir) {
			if (b->FileAttributes & FILE_ATTRIBUTE_READONLY)
				n->perms &= ~(0x0002 | 0x0040 | 0x0800);
			else if (!(n->perms & (0x0002 | 0x0040 | 0x0800)))
				n->perms |= 0x0002 | 0x0040 | 0x0800;
		}
		if (hidden != f->hidden && c->path.Length > 2)
			st = set_chars(v, c, hidden);
	}
	report(v, &c->path, FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED);
	return st;
}

/* IRP_MJ_SET_INFORMATION (v->res held) */
NTSTATUS set_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);
	struct ccb *c = CCB(fo);
	void *b = irp->AssociatedIrp.SystemBuffer;
	ULONG len = sp->Parameters.SetFile.Length;
	NTSTATUS st;

	if (!f)
		return STATUS_INVALID_PARAMETER;
	if (sp->Parameters.SetFile.FileInformationClass == FilePositionInformation) {
		if (len < sizeof(FILE_POSITION_INFORMATION))
			return STATUS_INFO_LENGTH_MISMATCH;
		fo->CurrentByteOffset = ((FILE_POSITION_INFORMATION *)b)->CurrentByteOffset;
		return STATUS_SUCCESS;
	}
	if (!v->writable)
		return STATUS_MEDIA_WRITE_PROTECTED;
	if (f->unlinked)                                /* (the cache manager's last word on it is welcome) */
		return sp->Parameters.SetFile.AdvanceOnly ? STATUS_SUCCESS : STATUS_FILE_INVALID;
	switch ((int)sp->Parameters.SetFile.FileInformationClass) {
	case FileBasicInformation:
		return len < sizeof(FILE_BASIC_INFORMATION) ? STATUS_INFO_LENGTH_MISMATCH : set_basic(v, f, c, b);
	case FileEndOfFileInformation:
		if (len < sizeof(FILE_END_OF_FILE_INFORMATION))
			return STATUS_INFO_LENGTH_MISMATCH;
		if (f->dir)
			return STATUS_INVALID_DEVICE_REQUEST;
		if (sp->Parameters.SetFile.AdvanceOnly)
			return STATUS_SUCCESS;                  /* the cache manager's valid length: we keep our own */
		st = set_size(f, fo, ((FILE_END_OF_FILE_INFORMATION *)b)->EndOfFile.QuadPart);
		return st;
	case FileAllocationInformation:
		if (len < sizeof(FILE_ALLOCATION_INFORMATION))
			return STATUS_INFO_LENGTH_MISMATCH;
		if (f->dir)
			return STATUS_INVALID_DEVICE_REQUEST;
		if (((FILE_ALLOCATION_INFORMATION *)b)->AllocationSize.QuadPart < f->hdr.FileSize.QuadPart)
			return set_size(f, fo, ((FILE_ALLOCATION_INFORMATION *)b)->AllocationSize.QuadPart);
		return STATUS_SUCCESS;
	case FileDispositionInformation:
		if (len < sizeof(FILE_DISPOSITION_INFORMATION))
			return STATUS_INFO_LENGTH_MISMATCH;
		if (!((FILE_DISPOSITION_INFORMATION *)b)->DeleteFile) {
			pfree(f->doom.Buffer);
			f->doom.Buffer = NULL;
			fo->DeletePending = FALSE;
			return STATUS_SUCCESS;
		}
		if (f->doom.Buffer)
			return STATUS_SUCCESS;
		st = may_delete(f);
		if (NT_SUCCESS(st) && !copy_string(&f->doom, &c->path))
			st = STATUS_INSUFFICIENT_RESOURCES;
		if (NT_SUCCESS(st)) {
			fo->DeletePending = TRUE;
			if (f->dir)
				FsRtlNotifyFullChangeDirectory(v->notify_sync, &v->notify_list, c, NULL, FALSE, FALSE, 0, NULL,
							       NULL, NULL);
		}
		return st;
	case FileRenameInformation:
		return rename_file(v, irp, sp);
	}
	return STATUS_INVALID_PARAMETER;
}
