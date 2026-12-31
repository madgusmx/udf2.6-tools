/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * main.c - the driver: requests from the I/O manager.
 *
 * Everything is answered in the caller's thread. Locks, in this order:
 * g.res (volumes coming and going), v->res (a volume's metadata and its
 * files), f->res (a file's size and cached data), f->paging (where its
 * blocks are: shared, by whoever reads or writes them on the disc).
 */
#include "udf26nt.h"

struct globals g;

/* ---- buffers of the caller ---- */

struct lock_pages { PMDL mdl; KPROCESSOR_MODE mode; LOCK_OPERATION op; };

static void __cdecl lock_pages(void *p)
{
	struct lock_pages *l = p;

	MmProbeAndLockPages(l->mdl, l->mode, l->op);
}

/* The request's buffer, locked, at an address good in any thread. */
void *irp_buffer(PIRP irp, ULONG len, LOCK_OPERATION op, NTSTATUS *st)
{
	struct lock_pages l;
	void *p;

	*st = STATUS_INSUFFICIENT_RESOURCES;
	if (!irp->MdlAddress) {
		l.mdl = IoAllocateMdl(irp->UserBuffer, len, FALSE, FALSE, NULL);
		l.mode = irp->RequestorMode;
		l.op = op;
		if (!l.mdl)
			return NULL;
		*st = nt_try(lock_pages, &l);
		if (!NT_SUCCESS(*st)) {
			IoFreeMdl(l.mdl);
			return NULL;
		}
		irp->MdlAddress = l.mdl;                /* the I/O manager unlocks it */
		*st = STATUS_INSUFFICIENT_RESOURCES;
	}
	p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
	if (p)
		*st = STATUS_SUCCESS;
	return p;
}

/* ---- open ---- */

#define DATA_ACCESS  (FILE_WRITE_DATA | FILE_APPEND_DATA)
#define WRITE_ACCESS (DATA_ACCESS | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER)

/* The whole path, "\a\b", of what is opened. */
static NTSTATUS full_path(PFILE_OBJECT fo, UNICODE_STRING *out)
{
	UNICODE_STRING *base = NULL, *n = &fo->FileName;
	ULONG len = n->Length + 2 * sizeof(WCHAR);
	USHORT i, o = 0;

	if (fo->RelatedFileObject) {
		if (n->Length && n->Buffer[0] == '\\')
			return STATUS_INVALID_PARAMETER;
		base = &CCB(fo->RelatedFileObject)->path;
		len += base->Length;
	} else if (n->Length && n->Buffer[0] != '\\') {
		return STATUS_INVALID_PARAMETER;
	}
	if (len > 0xFFFE)
		return STATUS_NAME_TOO_LONG;
	out->Buffer = palloc(len);
	if (!out->Buffer)
		return STATUS_INSUFFICIENT_RESOURCES;
	if (base) {
		memcpy(out->Buffer, base->Buffer, base->Length);
		o = base->Length / 2;
	}
	if (!o || out->Buffer[o - 1] != '\\')
		out->Buffer[o++] = '\\';
	for (i = 0; i < n->Length / 2; i++)
		if (n->Buffer[i] != '\\' || out->Buffer[o - 1] != '\\')
			out->Buffer[o++] = n->Buffer[i];
	if (o > 1 && out->Buffer[o - 1] == '\\')
		o--;
	out->Length = o * sizeof(WCHAR);
	out->MaximumLength = (USHORT)len;
	return STATUS_SUCCESS;
}

static void ccb_free(struct ccb *c)
{
	if (c) {
		RemoveEntryList(&c->link);
		pfree(c->path.Buffer);
		if (c->pattern.Buffer)
			RtlFreeUnicodeString(&c->pattern);
		pfree(c);
	}
}

/* The directory of a rename's target: opened, and whether the name is taken. */
static NTSTATUS open_target(struct vcb *v, PIRP irp, PFILE_OBJECT fo, struct ccb *c, struct fcb **out)
{
	UNICODE_STRING dir, name;
	struct fcb *f;
	NTSTATUS st = path_walk(v, &c->path, &f);

	if (NT_SUCCESS(st))
		fcb_put(f);
	irp->IoStatus.Information = NT_SUCCESS(st) ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
	path_split(&c->path, &dir, &name);
	st = path_walk(v, &dir, out);
	if (!NT_SUCCESS(st))
		return st == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : st;
	memmove(fo->FileName.Buffer, name.Buffer, name.Length);
	fo->FileName.Length = name.Length;
	c->path.Length = dir.Length;
	return STATUS_SUCCESS;
}

static NTSTATUS open_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp, struct ccb *c)
{
	PFILE_OBJECT fo = sp->FileObject;
	ULONG opt = sp->Parameters.Create.Options, disp = opt >> 24, attr = sp->Parameters.Create.FileAttributes;
	ACCESS_MASK access = sp->Parameters.Create.SecurityContext->DesiredAccess;
	BOOLEAN over = disp == FILE_SUPERSEDE || disp == FILE_OVERWRITE || disp == FILE_OVERWRITE_IF, created = FALSE;
	USHORT share = sp->Parameters.Create.ShareAccess;
	struct info i;
	struct fcb *f;
	NTSTATUS st = full_path(fo, &c->path);

	if (!NT_SUCCESS(st))
		return st;
	if (FsRtlDoesNameContainWildCards(&fo->FileName))
		return STATUS_OBJECT_NAME_INVALID;
	if (sp->Flags & SL_OPEN_TARGET_DIRECTORY) {
		st = open_target(v, irp, fo, c, &f);
		if (!NT_SUCCESS(st))
			return st;
		over = FALSE;
		disp = FILE_OPEN;
		opt &= ~(FILE_DELETE_ON_CLOSE | FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE);
	} else {
		irp->IoStatus.Information = FILE_OPENED;
		st = path_walk(v, &c->path, &f);
		if (st == STATUS_OBJECT_NAME_NOT_FOUND && disp != FILE_OPEN && disp != FILE_OVERWRITE) {
			if (!v->writable)
				return STATUS_MEDIA_WRITE_PROTECTED;
			st = make_file(v, &c->path, (opt & FILE_DIRECTORY_FILE) != 0, attr, &f);
			created = TRUE;
			irp->IoStatus.Information = FILE_CREATED;
		}
		if (!NT_SUCCESS(st))
			return st;
	}
	fcb_info(f, &i);
	if (created)
		st = STATUS_SUCCESS;
	else if (f->unlinked || f->doom.Buffer)
		st = STATUS_DELETE_PENDING;
	else if (disp == FILE_CREATE || (f->dir && over))
		st = STATUS_OBJECT_NAME_COLLISION;
	else if (f->dir && (opt & FILE_NON_DIRECTORY_FILE))
		st = STATUS_FILE_IS_A_DIRECTORY;
	else if (!f->dir && (opt & FILE_DIRECTORY_FILE))
		st = STATUS_NOT_A_DIRECTORY;
	else if ((over || (opt & FILE_DELETE_ON_CLOSE) || (access & WRITE_ACCESS)) && !v->writable)
		st = STATUS_MEDIA_WRITE_PROTECTED;
	else if ((i.attr & FILE_ATTRIBUTE_READONLY) && (over || (access & DATA_ACCESS)))
		st = STATUS_ACCESS_DENIED;
	else if (!f->dir && (over || (access & DATA_ACCESS)) && !MmFlushImageSection(&f->section, MmFlushForWrite))
		st = STATUS_SHARING_VIOLATION;          /* a program, running */
	if (NT_SUCCESS(st) && (opt & FILE_DELETE_ON_CLOSE))
		st = may_delete(f);
	if (NT_SUCCESS(st)) {
		if (f->handles)
			st = IoCheckShareAccess(access, share, fo, &f->share, TRUE);
		else
			IoSetShareAccess(access, share, fo, &f->share);
	}
	if (!NT_SUCCESS(st)) {
		fcb_put(f);
		return st;
	}
	fo->FsContext = f;
	fo->FsContext2 = c;
	fo->SectionObjectPointer = &f->section;
	if (over && !created) {
		FILE_BASIC_INFORMATION b;
		st = set_size(f, fo, 0);
		if (NT_SUCCESS(st)) {
			memset(&b, 0, sizeof(b));
			b.FileAttributes = (attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN)) | FILE_ATTRIBUTE_ARCHIVE;
			st = set_basic(v, f, c, &b);
		}
		irp->IoStatus.Information = disp == FILE_SUPERSEDE ? FILE_SUPERSEDED : FILE_OVERWRITTEN;
	}
	if (NT_SUCCESS(st) && (access & DATA_ACCESS) && v->writable)
		st = prepare_write(f);
	if (!NT_SUCCESS(st)) {
		IoRemoveShareAccess(fo, &f->share);
		fo->FsContext = fo->FsContext2 = NULL;
		fo->SectionObjectPointer = NULL;
		fcb_put(f);
		return st;
	}
	f->handles++;
	c->delete_on_close = (opt & FILE_DELETE_ON_CLOSE) != 0;
	InsertTailList(&v->ccbs, &c->link);
	return STATUS_SUCCESS;
}

static NTSTATUS do_create(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject, rel = fo->RelatedFileObject;
	ULONG opt = sp->Parameters.Create.Options;
	struct ccb *c;
	NTSTATUS st;

	if (!(sp->Flags & SL_OPEN_PAGING_FILE)) {
		st = vol_check(v);
		if (v->dead && v->vpb->RealDevice->Vpb != v->vpb) {
			irp->IoStatus.Information = IO_REMOUNT;         /* try again on what is there now */
			return STATUS_REPARSE;
		}
		if (!NT_SUCCESS(st))
			return st;
	}
	if (opt & FILE_OPEN_BY_FILE_ID)
		return STATUS_NOT_SUPPORTED;
	c = palloc(sizeof(*c));
	if (!c)
		return STATUS_INSUFFICIENT_RESOURCES;
	InitializeListHead(&c->link);
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (v->dead)
		st = STATUS_FILE_INVALID;
	else if (v->locked)
		st = STATUS_ACCESS_DENIED;
	else if (!fo->FileName.Length && (!rel || !rel->FsContext)) {
		/* the volume itself: FsContext stays NULL */
		st = STATUS_SUCCESS;
		irp->IoStatus.Information = FILE_OPENED;
		if (opt & FILE_DIRECTORY_FILE)
			st = STATUS_NOT_A_DIRECTORY;
		else if ((opt >> 24) != FILE_OPEN && (opt >> 24) != FILE_OPEN_IF)
			st = STATUS_ACCESS_DENIED;
		else
			fo->FsContext2 = c;
	} else if (rel && !CCB(rel)) {
		st = STATUS_INVALID_PARAMETER;
	} else {
		st = open_file(v, irp, sp, c);
	}
	if (NT_SUCCESS(st)) {
		fo->Vpb = v->vpb;
		v->handles++;
		v->objects++;
	} else {
		irp->IoStatus.Information = 0;
		ccb_free(c);
	}
	ExReleaseResourceLite(&v->res);
	return st;
}

/* ---- the last handle, the last reference ---- */

static void dismount(struct vcb *v, BOOLEAN save)
{
	ExAcquireResourceExclusiveLite(&g.res, TRUE);
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (save && !v->dead)
		vol_sync(v, TRUE, TRUE);
	vol_kill(v, TRUE);
	ExReleaseResourceLite(&v->res);
	ExReleaseResourceLite(&g.res);
}

static void unlock(struct vcb *v)
{
	KIRQL q;

	v->locked = NULL;
	IoAcquireVpbSpinLock(&q);
	v->vpb->Flags &= ~VPB_LOCKED;
	IoReleaseVpbSpinLock(q);
}

static NTSTATUS do_cleanup(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);
	struct ccb *c = CCB(fo);
	BOOLEAN stale = FALSE;

	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (f) {
		if (v->notify_sync && f->dir)
			FsRtlNotifyCleanup(v->notify_sync, &v->notify_list, c);
		if (!f->dir)
			FsRtlFastUnlockAll(&f->locks, fo, IoGetRequestorProcess(irp), NULL);
		IoRemoveShareAccess(fo, &f->share);
		f->handles--;
		RemoveEntryList(&c->link);
		InitializeListHead(&c->link);
		if (v->writable && !v->dead && !f->unlinked) {
			if (c->delete_on_close && !f->doom.Buffer && NT_SUCCESS(may_delete(f))) {
				f->doom = c->path;              /* taken over */
				c->path.Buffer = NULL;
				c->path.Length = 0;
			}
			if (!f->dir && (fo->Flags & FO_FILE_MODIFIED)) {
				if (!c->mtime_set)
					sys_time(&f->node.mtime, &f->node.mtime_ns);
				f->dirty = TRUE;
				if (c->path.Length)
					report(v, &c->path, FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE,
					       FILE_ACTION_MODIFIED);
			}
			if (!f->handles && f->doom.Buffer) {
				delete_path(v, &f->doom, fo);
			} else if (!f->handles && f->dirty && NT_SUCCESS(vol_begin(v))) {
				fcb_settle(f);
				fcb_store(f);
			}
		}
	}
	v->handles--;
	if (v->locked == fo) {
		unlock(v);
		stale = v->raw_written && !v->dead;
	}
	fo->Flags |= FO_CLEANUP_COMPLETE;
	ExReleaseResourceLite(&v->res);
	if (f && !f->dir)
		CcUninitializeCacheMap(fo, NULL, NULL);
	if (stale)
		dismount(v, FALSE);
	return STATUS_SUCCESS;
}

static NTSTATUS do_close(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	BOOLEAN gone;

	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (CCB(fo)) {
		if (FCB(fo))
			fcb_put(FCB(fo));
		ccb_free(CCB(fo));
		fo->FsContext = fo->FsContext2 = NULL;
		v->objects--;
	}
	gone = v->dead && !v->objects;
	ExReleaseResourceLite(&v->res);
	if (gone)
		vol_reap();
	return STATUS_SUCCESS;
}

/* ---- reading ---- */

/* Zeroes in the request's buffer. */
static NTSTATUS zero_at(PIRP irp, ULONG at, ULONG len)
{
	u8 *p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);

	if (!p)
		return STATUS_INSUFFICIENT_RESOURCES;
	memset(p + at, 0, len);
	return STATUS_SUCCESS;
}

/*
 * Less than whole sectors, through a buffer of ours: programs are paged in
 * at offsets aligned to 512 bytes, also from discs with sectors of 2048.
 */
static NTSTATUS read_piece(struct vcb *v, PIRP irp, u64 pos, u32 at, u32 *n)
{
	u32 skew = (u32)pos & (v->sector - 1), len;
	u8 *p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority), *b;
	NTSTATUS st;

	if (*n > 65536 - skew)
		*n = 65536 - skew;
	len = (skew + *n + v->sector - 1) & ~(v->sector - 1);
	b = p ? ExAllocatePoolWithTag(NonPagedPool, len, TAG) : NULL;
	if (!b)
		return STATUS_INSUFFICIENT_RESOURCES;
	st = vol_read_np(v, (LONGLONG)(pos - skew), b, len, FALSE);
	if (NT_SUCCESS(st))
		memcpy(p + at, b + skew, *n);
	pfree(b);
	return st;
}

/* A file's data from the disc, into the request's (locked) buffer. */
static NTSTATUS read_data(struct fcb *f, PIRP irp, LONGLONG off, ULONG len)
{
	struct vcb *v = f->vcb;
	u32 bs = v->vol.bs, at = 0;
	LONGLONG size = f->hdr.FileSize.QuadPart, valid = f->hdr.ValidDataLength.QuadPart;
	NTSTATUS st = STATUS_SUCCESS;

	if (valid < size)                                       /* zeros follow what was written */
		size = valid;
	while (at < len && NT_SUCCESS(st)) {
		u64 pos = (u64)off + at, blk, b;
		u32 fb = (u32)(pos >> v->vol.bits), in = (u32)pos & (bs - 1), n = len - at, k;
		struct u26_ext m;

		if ((LONGLONG)pos >= size) {
			st = zero_at(irp, at, n);
			break;
		}
		if (f->node.inicb) {                            /* within its file entry */
			u8 *p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
			u32 have = (u32)size - (u32)pos;
			if (!p)
				return STATUS_INSUFFICIENT_RESOURCES;
			if (n > have)
				n = have;
			memcpy(p + at, f->node.idata + (u32)pos, n);
			at += n;
			continue;
		}
		if (!u26_file_map(&f->node.f, fb, &m) || m.type != U26_EXT_RECORDED) {
			if (n > bs - in)
				n = bs - in;
			st = zero_at(irp, at, n);
			at += n;
			continue;
		}
		if (u26_map(&v->vol, m.pref, m.lbn, &blk))
			return STATUS_FILE_CORRUPT_ERROR;
		if (valid < f->hdr.FileSize.QuadPart && n > valid - (LONGLONG)pos)
			n = (u32)(valid - (LONGLONG)pos);
		/* as many blocks as follow on the disc, up to 128 KiB a time */
		for (k = 1; k < m.len && k * bs - in < n && k * bs < 131072; k++)
			if (u26_map(&v->vol, m.pref, m.lbn + k, &b) || b != blk + k)
				break;
		if (n > k * bs - in)
			n = k * bs - in;
		pos = (blk << v->vol.bits) + in;
		if (!((u32)pos & (v->sector - 1)) && n >= v->sector) {
			n &= ~(v->sector - 1);
			st = vol_read(v, (LONGLONG)pos, irp->MdlAddress, at, n, FALSE);
		} else {
			st = read_piece(v, irp, pos, at, &n);
		}
		at += n;
	}
	return st;
}

struct cc_args { PFILE_OBJECT fo; struct fcb *f; PIRP irp; LARGE_INTEGER off; ULONG len; void *buf; };

static void __cdecl cached_read(void *p)
{
	struct cc_args *a = p;

	if (!a->fo->PrivateCacheMap)
		CcInitializeCacheMap(a->fo, (PCC_FILE_SIZES)&a->f->hdr.AllocationSize, FALSE, &g.callbacks, a->f);
	if (a->buf)
		CcCopyRead(a->fo, &a->off, a->len, TRUE, a->buf, &a->irp->IoStatus);
	else
		CcMdlRead(a->fo, &a->off, a->len, &a->irp->MdlAddress, &a->irp->IoStatus);
}

/* A volume opened as a disk: its sectors. */
NTSTATUS raw_io(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	LONGLONG off = sp->Parameters.Read.ByteOffset.QuadPart, end = (LONGLONG)(v->blocks << v->vol.bits);
	ULONG len = sp->Parameters.Read.Length, at, n;
	BOOLEAN rd = sp->MajorFunction == IRP_MJ_READ;
	NTSTATUS st = STATUS_SUCCESS;

	if (!rd && !v->dead && v->locked != sp->FileObject)
		return STATUS_ACCESS_DENIED;                    /* lock it or dismount it first */
	if (!rd)
		v->raw_written = TRUE;
	if ((off | len) & (v->sector - 1))
		return STATUS_INVALID_PARAMETER;
	if (!v->dead) {
		if (off >= end)
			return STATUS_END_OF_FILE;
		if (len > end - off)
			len = (ULONG)(end - off);
	}
	if (!irp_buffer(irp, len, rd ? IoWriteAccess : IoReadAccess, &st))
		return st;
	for (at = 0; at < len && NT_SUCCESS(st); at += n) {
		n = len - at < 65536 ? len - at : 65536;
		st = rd && !v->dead ? vol_read(v, off + at, irp->MdlAddress, at, n, FALSE) :
		     dev_io(v->target, sp->MajorFunction, off + at, irp->MdlAddress, at, n, v->dead);
	}
	irp->IoStatus.Information = NT_SUCCESS(st) ? len : 0;
	if (NT_SUCCESS(st) && (sp->FileObject->Flags & FO_SYNCHRONOUS_IO))
		sp->FileObject->CurrentByteOffset.QuadPart = off + len;
	return st;
}

static NTSTATUS do_read(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);
	LONGLONG off = sp->Parameters.Read.ByteOffset.QuadPart, size;
	ULONG len = sp->Parameters.Read.Length, want;
	BOOLEAN paging = (irp->Flags & IRP_PAGING_IO) != 0;
	NTSTATUS st;

	irp->IoStatus.Information = 0;
	if (sp->MinorFunction & IRP_MN_COMPLETE) {
		CcMdlReadComplete(fo, irp->MdlAddress);
		irp->MdlAddress = NULL;
		return STATUS_SUCCESS;
	}
	if (!len)
		return STATUS_SUCCESS;
	if (!f)
		return CCB(fo) ? raw_io(v, irp, sp) : STATUS_INVALID_DEVICE_REQUEST;
	if (f->dir)
		return STATUS_INVALID_DEVICE_REQUEST;
	if (v->dead)
		return STATUS_FILE_INVALID;
	if (off < 0)
		return STATUS_INVALID_PARAMETER;
	if (!paging && !FsRtlCheckLockForReadAccess(&f->locks, irp))
		return STATUS_FILE_LOCK_CONFLICT;
	size = f->hdr.FileSize.QuadPart;
	if (off >= size)
		return STATUS_END_OF_FILE;
	want = len > size - off ? (ULONG)(size - off) : len;
	if (paging || (irp->Flags & IRP_NOCACHE)) {
		ULONG whole = (want + v->sector - 1) & ~(v->sector - 1);
		if (!paging && ((off | len) & (v->sector - 1)))
			return STATUS_INVALID_PARAMETER;
		if (whole > len)
			whole = len;
		if (!irp_buffer(irp, len, IoWriteAccess, &st))
			return st;
		if (!paging && f->section.DataSectionObject) {  /* what the cache has and the disc does not yet */
			IO_STATUS_BLOCK io;
			LARGE_INTEGER o;
			o.QuadPart = off;
			CcFlushCache(&f->section, &o, len, &io);
		}
		ExAcquireSharedStarveExclusive(&f->paging, TRUE);
		st = read_data(f, irp, off, whole);
		ExReleaseResourceLite(&f->paging);
		if (NT_SUCCESS(st))
			irp->IoStatus.Information = want;
	} else {
		struct cc_args a = { fo, f, irp, { { 0, 0 } }, want, NULL };
		a.off.QuadPart = off;
		if (!(sp->MinorFunction & IRP_MN_MDL) && !(a.buf = irp_buffer(irp, len, IoWriteAccess, &st)))
			return st;
		ExAcquireResourceSharedLite(&f->res, TRUE);
		st = nt_try(cached_read, &a);
		ExReleaseResourceLite(&f->res);
		if (NT_SUCCESS(st))
			st = irp->IoStatus.Status;
	}
	if (!paging) {
		if (NT_SUCCESS(st)) {
			fo->Flags |= FO_FILE_FAST_IO_READ;
			if (fo->Flags & FO_SYNCHRONOUS_IO)
				fo->CurrentByteOffset.QuadPart = off + irp->IoStatus.Information;
		} else {
			irp->IoStatus.Information = 0;
		}
	}
	return st;
}

/* ---- information ---- */

static NTSTATUS query_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;
	struct fcb *f = FCB(fo);
	struct ccb *c = CCB(fo);
	ULONG len = sp->Parameters.QueryFile.Length, n = 0, name_at = 0;
	struct info i;
	union {
		FILE_BASIC_INFORMATION *basic;
		FILE_STANDARD_INFORMATION *std;
		FILE_INTERNAL_INFORMATION *id;
		FILE_EA_INFORMATION *ea;
		FILE_POSITION_INFORMATION *pos;
		FILE_NAME_INFORMATION *name;
		FILE_NETWORK_OPEN_INFORMATION *net;
		FILE_ATTRIBUTE_TAG_INFORMATION *tag;
		FILE_STREAM_INFORMATION *stream;
		FILE_ALL_INFORMATION *all;
		u8 *b;
	} o;

	o.b = irp->AssociatedIrp.SystemBuffer;
	if (!f || !c)
		return STATUS_INVALID_PARAMETER;
	fcb_info(f, &i);
#define NEED(t) do { if (len < (n = sizeof(t))) return STATUS_INFO_LENGTH_MISMATCH; memset(o.b, 0, n); } while (0)
#define BASIC(p) do { (p)->CreationTime.QuadPart = i.ctime; (p)->LastAccessTime.QuadPart = i.atime; \
	(p)->LastWriteTime.QuadPart = i.mtime; (p)->ChangeTime.QuadPart = i.ctime; (p)->FileAttributes = i.attr; } while (0)
#define STD(p) do { (p)->AllocationSize.QuadPart = i.alloc; (p)->EndOfFile.QuadPart = i.size; \
	(p)->NumberOfLinks = f->node.links ? f->node.links : 1; (p)->Directory = i.dir; } while (0)
	switch ((int)sp->Parameters.QueryFile.FileInformationClass) {
	case FileBasicInformation:
		NEED(*o.basic);
		BASIC(o.basic);
		break;
	case FileStandardInformation:
		NEED(*o.std);
		STD(o.std);
		break;
	case FileInternalInformation:
		NEED(*o.id);
		o.id->IndexNumber.QuadPart = i.id;
		break;
	case FileEaInformation:
		NEED(*o.ea);
		break;
	case FilePositionInformation:
		NEED(*o.pos);
		o.pos->CurrentByteOffset = fo->CurrentByteOffset;
		break;
	case FileNetworkOpenInformation:
		NEED(*o.net);
		BASIC(o.net);
		o.net->AllocationSize.QuadPart = i.alloc;
		o.net->EndOfFile.QuadPart = i.size;
		break;
	case FileAttributeTagInformation:
		NEED(*o.tag);
		o.tag->FileAttributes = i.attr;
		break;
	case FileStreamInformation:
		if (i.dir)
			return STATUS_SUCCESS;
		n = FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + 14;
		if (len < n)
			return STATUS_BUFFER_OVERFLOW;
		memset(o.b, 0, n);
		o.stream->StreamNameLength = 14;
		o.stream->StreamSize.QuadPart = i.size;
		o.stream->StreamAllocationSize.QuadPart = i.alloc;
		memcpy(o.stream->StreamName, L"::$DATA", 14);
		break;
	case FileAlternateNameInformation:
		return STATUS_OBJECT_NAME_NOT_FOUND;            /* no short names */
	case FileAllInformation:
		NEED(*o.all);
		BASIC(&o.all->BasicInformation);
		STD(&o.all->StandardInformation);
		o.all->InternalInformation.IndexNumber.QuadPart = i.id;
		o.all->PositionInformation.CurrentByteOffset = fo->CurrentByteOffset;
		name_at = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation);
		/* fall through */
	case FileNameInformation:
		n = name_at + FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
		if (len < n)
			return STATUS_INFO_LENGTH_MISMATCH;
		((FILE_NAME_INFORMATION *)(o.b + name_at))->FileNameLength = c->path.Length;
		len -= n;
		memcpy(o.b + n, c->path.Buffer, len < c->path.Length ? len : c->path.Length);
		irp->IoStatus.Information = n + (len < c->path.Length ? len : c->path.Length);
		return len < c->path.Length ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
	default:
		return STATUS_INVALID_PARAMETER;
	}
	irp->IoStatus.Information = n;
	return STATUS_SUCCESS;
}

static NTSTATUS query_volume(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	static const WCHAR fs[] = L"UDF";
	ULONG len = sp->Parameters.QueryVolume.Length, n, have;
	ULONG spb = v->vol.bs / v->sector;
	void *b = irp->AssociatedIrp.SystemBuffer;

	if (v->writable && v->rw.app) {
		/* write-once: what is left of the track, less room for one more VAT */
		struct u26_app *a = v->rw.app;
		u64 at = (u64)v->vol.pmaps[a->phys].start + a->nwa;
		u64 keep = (a->hdrlen + 4ULL * v->vol.pmaps[a->virt].nvat) / v->vol.bs + 2 + 2 * a->unit + a->gap;
		v->free_blocks = v->blocks > at + keep ? v->blocks - at - keep : 0;
	} else if (v->writable) {
		v->free_blocks = v->rw.bm[v->data_pref].bm.nfree;
	}
	switch ((int)sp->Parameters.QueryVolume.FsInformationClass) {
	case FileFsVolumeInformation: {
		FILE_FS_VOLUME_INFORMATION *o = b;
		n = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
		if (len < n)
			return STATUS_INFO_LENGTH_MISMATCH;
		memset(o, 0, n);
		o->VolumeSerialNumber = v->serial;
		o->VolumeLabelLength = v->label_len;
		have = len - n < v->label_len ? len - n : v->label_len;
		memcpy(o->VolumeLabel, v->label, have);
		irp->IoStatus.Information = n + have;
		return have < v->label_len ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
	}
	case FileFsSizeInformation: {
		FILE_FS_SIZE_INFORMATION *o = b;
		if (len < (n = sizeof(*o)))
			return STATUS_INFO_LENGTH_MISMATCH;
		o->TotalAllocationUnits.QuadPart = (LONGLONG)v->total_blocks;
		o->AvailableAllocationUnits.QuadPart = (LONGLONG)v->free_blocks;
		o->SectorsPerAllocationUnit = spb;
		o->BytesPerSector = v->sector;
		break;
	}
	case FileFsFullSizeInformation: {
		FILE_FS_FULL_SIZE_INFORMATION *o = b;
		if (len < (n = sizeof(*o)))
			return STATUS_INFO_LENGTH_MISMATCH;
		o->TotalAllocationUnits.QuadPart = (LONGLONG)v->total_blocks;
		o->CallerAvailableAllocationUnits.QuadPart = (LONGLONG)v->free_blocks;
		o->ActualAvailableAllocationUnits.QuadPart = (LONGLONG)v->free_blocks;
		o->SectorsPerAllocationUnit = spb;
		o->BytesPerSector = v->sector;
		break;
	}
	case FileFsDeviceInformation: {
		FILE_FS_DEVICE_INFORMATION *o = b;
		if (len < (n = sizeof(*o)))
			return STATUS_INFO_LENGTH_MISMATCH;
		o->DeviceType = v->vpb->RealDevice->DeviceType;
		o->Characteristics = v->vpb->RealDevice->Characteristics;
		break;
	}
	case FileFsAttributeInformation: {
		FILE_FS_ATTRIBUTE_INFORMATION *o = b;
		n = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
		if (len < n)
			return STATUS_INFO_LENGTH_MISMATCH;
		o->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK |
					  (v->writable ? 0 : FILE_READ_ONLY_VOLUME);
		o->MaximumComponentNameLength = 254;
		o->FileSystemNameLength = 6;
		have = len - n < 6 ? len - n : 6;
		memcpy(o->FileSystemName, fs, have);
		irp->IoStatus.Information = n + have;
		return have < 6 ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
	}
	default:
		return STATUS_INVALID_PARAMETER;
	}
	irp->IoStatus.Information = n;
	return STATUS_SUCCESS;
}

/* ---- controls ---- */

static NTSTATUS lock_volume(struct vcb *v, PFILE_OBJECT fo)
{
	NTSTATUS st = STATUS_SUCCESS;
	KIRQL q;

	if (FCB(fo) || !CCB(fo))
		return STATUS_INVALID_PARAMETER;
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (v->dead)
		st = STATUS_VOLUME_DISMOUNTED;
	else if (v->locked)
		st = STATUS_ACCESS_DENIED;
	else {
		vol_sync(v, TRUE, TRUE);
		fcb_purge(v);
		if (v->handles > 1)
			st = STATUS_ACCESS_DENIED;
	}
	if (NT_SUCCESS(st)) {
		v->locked = fo;
		v->raw_written = FALSE;
		IoAcquireVpbSpinLock(&q);
		v->vpb->Flags |= VPB_LOCKED;
		IoReleaseVpbSpinLock(q);
	}
	ExReleaseResourceLite(&v->res);
	return st;
}

static NTSTATUS unlock_volume(struct vcb *v, PFILE_OBJECT fo)
{
	NTSTATUS st = STATUS_NOT_LOCKED;
	BOOLEAN stale = FALSE;

	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (v->locked && v->locked == fo) {
		unlock(v);
		stale = v->raw_written && !v->dead;     /* somebody else's volume by now, perhaps */
		st = STATUS_SUCCESS;
	}
	ExReleaseResourceLite(&v->res);
	if (stale)
		dismount(v, FALSE);
	return st;
}

static NTSTATUS do_flush(struct vcb *v, PFILE_OBJECT fo)
{
	struct fcb *f = FCB(fo);
	NTSTATUS st = STATUS_SUCCESS;
	IO_STATUS_BLOCK io;

	if (!v->writable || !CCB(fo))
		return STATUS_SUCCESS;
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (f && !f->dir && !f->unlinked && !v->dead) {
		CcFlushCache(&f->section, NULL, 0, &io);
		st = io.Status;
		if (f->dirty)
			fcb_settle(f);
	}
	if (!v->dead && NT_SUCCESS(st))
		st = vol_sync(v, !f, FALSE);
	ExReleaseResourceLite(&v->res);
	return st;
}

static NTSTATUS do_fsctl(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	PFILE_OBJECT fo = sp->FileObject;

	if (sp->MinorFunction == IRP_MN_VERIFY_VOLUME) {
		NTSTATUS st;
		ExAcquireResourceExclusiveLite(&g.res, TRUE);
		st = vol_verify(v, sp->Parameters.VerifyVolume.Vpb);
		ExReleaseResourceLite(&g.res);
		return st;
	}
	if (sp->MinorFunction != IRP_MN_USER_FS_REQUEST && sp->MinorFunction != IRP_MN_KERNEL_CALL)
		return STATUS_INVALID_DEVICE_REQUEST;
	switch (sp->Parameters.FileSystemControl.FsControlCode) {
	case FSCTL_LOCK_VOLUME:
		return lock_volume(v, fo);
	case FSCTL_UNLOCK_VOLUME:
		return unlock_volume(v, fo);
	case FSCTL_DISMOUNT_VOLUME:
		if (FCB(fo) || !CCB(fo))
			return STATUS_INVALID_PARAMETER;
		if (v->dead)
			return STATUS_VOLUME_DISMOUNTED;
		dismount(v, v->locked != fo);           /* (a lock already saved everything) */
		return STATUS_SUCCESS;
	case FSCTL_IS_VOLUME_MOUNTED:
		return v->dead ? STATUS_VOLUME_DISMOUNTED : vol_check(v);
	case FSCTL_IS_PATHNAME_VALID:
		return STATUS_SUCCESS;
	case FSCTL_ALLOW_EXTENDED_DASD_IO:
		return FCB(fo) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
	}
	return STATUS_INVALID_DEVICE_REQUEST;
}

/* ---- dispatch ---- */

static NTSTATUS complete(PIRP irp, NTSTATUS st)
{
	irp->IoStatus.Status = st;
	IoCompleteRequest(irp, NT_SUCCESS(st) ? IO_DISK_INCREMENT : IO_NO_INCREMENT);
	return st;
}

/* Requests on the driver's own devices: only opening them, and mounting. */
static NTSTATUS on_driver(PIRP irp, PIO_STACK_LOCATION sp)
{
	NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;

	if (sp->MajorFunction == IRP_MJ_CREATE) {
		irp->IoStatus.Information = FILE_OPENED;
		st = STATUS_SUCCESS;
	} else if (sp->MajorFunction == IRP_MJ_CLEANUP || sp->MajorFunction == IRP_MJ_CLOSE) {
		st = STATUS_SUCCESS;
	} else if (sp->MajorFunction == IRP_MJ_SHUTDOWN) {
		PLIST_ENTRY e;
		g.shutdown = TRUE;
		ExAcquireResourceExclusiveLite(&g.res, TRUE);
		for (e = g.vcbs.Flink; e != &g.vcbs; e = e->Flink) {
			struct vcb *v = CONTAINING_RECORD(e, struct vcb, link);
			ExAcquireResourceExclusiveLite(&v->res, TRUE);
			if (!v->dead)
				vol_sync(v, TRUE, TRUE);
			ExReleaseResourceLite(&v->res);
		}
		ExReleaseResourceLite(&g.res);
		st = STATUS_SUCCESS;
	} else if (sp->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL && sp->MinorFunction == IRP_MN_MOUNT_VOLUME) {
		ExAcquireResourceExclusiveLite(&g.res, TRUE);
		st = vol_mount(sp->Parameters.MountVolume.DeviceObject, sp->Parameters.MountVolume.Vpb);
		ExReleaseResourceLite(&g.res);
	}
	return complete(irp, st);
}

static NTSTATUS pass_down(struct vcb *v, PIRP irp)
{
	IoSkipCurrentIrpStackLocation(irp);
	return IoCallDriver(v->target, irp);
}

static NTSTATUS on_volume(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	NTSTATUS st;

	switch (sp->MajorFunction) {
	case IRP_MJ_CREATE:
		return do_create(v, irp, sp);
	case IRP_MJ_CLEANUP:
		return do_cleanup(v, irp, sp);
	case IRP_MJ_CLOSE:
		return do_close(v, irp, sp);
	case IRP_MJ_READ:
		return do_read(v, irp, sp);
	case IRP_MJ_WRITE:
		return do_write(v, irp, sp);
	case IRP_MJ_FILE_SYSTEM_CONTROL:
		return do_fsctl(v, irp, sp);
	case IRP_MJ_FLUSH_BUFFERS:
		return do_flush(v, sp->FileObject);
	case IRP_MJ_SHUTDOWN:
		return STATUS_SUCCESS;
	case IRP_MJ_SET_VOLUME_INFORMATION:
		return v->writable ? STATUS_INVALID_DEVICE_REQUEST : STATUS_MEDIA_WRITE_PROTECTED;
	case IRP_MJ_SET_INFORMATION:
	case IRP_MJ_QUERY_INFORMATION:
	case IRP_MJ_QUERY_VOLUME_INFORMATION:
	case IRP_MJ_DIRECTORY_CONTROL:
		ExAcquireResourceExclusiveLite(&v->res, TRUE);
		if (v->dead)
			st = STATUS_FILE_INVALID;
		else if (sp->MajorFunction == IRP_MJ_SET_INFORMATION)
			st = set_file(v, irp, sp);
		else if (sp->MajorFunction == IRP_MJ_QUERY_INFORMATION)
			st = query_file(v, irp, sp);
		else if (sp->MajorFunction == IRP_MJ_QUERY_VOLUME_INFORMATION)
			st = query_volume(v, irp, sp);
		else if (sp->MinorFunction == IRP_MN_QUERY_DIRECTORY)
			st = dir_query(v, irp, sp);
		else
			st = STATUS_INVALID_DEVICE_REQUEST;
		ExReleaseResourceLite(&v->res);
		return st;
	}
	return STATUS_INVALID_DEVICE_REQUEST;
}

/* FsRtl keeps the request until something changes (here: until the handle closes). */
static NTSTATUS notify(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	if (!FCB(sp->FileObject) || !FCB(sp->FileObject)->dir)
		return complete(irp, STATUS_INVALID_PARAMETER);
	ExAcquireResourceExclusiveLite(&v->res, TRUE);
	if (v->dead) {
		ExReleaseResourceLite(&v->res);
		return complete(irp, STATUS_FILE_INVALID);
	}
	FsRtlNotifyFullChangeDirectory(v->notify_sync, &v->notify_list, CCB(sp->FileObject),
				       (PSTRING)&CCB(sp->FileObject)->path, (sp->Flags & SL_WATCH_TREE) != 0, FALSE,
				       sp->Parameters.NotifyDirectory.CompletionFilter, irp, NULL, NULL);
	ExReleaseResourceLite(&v->res);
	return STATUS_PENDING;
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
	PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
	struct vcb *v = dev->DeviceExtension;
	NTSTATUS st;
	int tries;

	FsRtlEnterFileSystem();
#ifdef TRACE
	if (sp->MajorFunction == IRP_MJ_CREATE && sp->FileObject->FileName.Length == 28 &&
	    !memcmp(sp->FileObject->FileName.Buffer, L"\\udf26-threads", 28))
		trace_threads();
#endif
	if (dev == g.cd || dev == g.disk) {
		st = on_driver(irp, sp);
	} else if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		/* the drive's business, for whoever opened the volume */
		if (sp->FileObject && FCB(sp->FileObject))
			st = complete(irp, STATUS_INVALID_PARAMETER);
		else {
			ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
			if (v->plen && (code == IOCTL_STORAGE_EJECT_MEDIA || code == IOCTL_DISK_EJECT_MEDIA ||
					code == CTL_CODE(IOCTL_CDROM_BASE, 0x202, METHOD_BUFFERED, FILE_READ_ACCESS))) {
				ExAcquireResourceExclusiveLite(&v->res, TRUE);
				if (!v->dead)           /* everything to the disc first; that unlocks the tray */
					vol_sync(v, TRUE, TRUE);
				ExReleaseResourceLite(&v->res);
			}
			st = pass_down(v, irp);
		}
	} else if (sp->MajorFunction == IRP_MJ_PNP) {
		if (sp->MinorFunction == IRP_MN_QUERY_REMOVE_DEVICE && v->handles) {
			st = complete(irp, STATUS_ACCESS_DENIED);
		} else {
			if (sp->MinorFunction == IRP_MN_QUERY_REMOVE_DEVICE || sp->MinorFunction == IRP_MN_REMOVE_DEVICE ||
			    sp->MinorFunction == IRP_MN_SURPRISE_REMOVAL)
				dismount(v, sp->MinorFunction == IRP_MN_QUERY_REMOVE_DEVICE);
			st = pass_down(v, irp);
		}
	} else if (sp->MajorFunction == IRP_MJ_LOCK_CONTROL) {
		struct fcb *f = FCB(sp->FileObject);
		if (!f || f->dir) {
			st = complete(irp, STATUS_INVALID_PARAMETER);
		} else {
			st = FsRtlProcessFileLock(&f->locks, irp, NULL);        /* it completes the request */
		}
	} else if (sp->MajorFunction == IRP_MJ_DIRECTORY_CONTROL &&
		   sp->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY) {
		st = notify(v, irp, sp);
	} else {
		for (tries = 0; ; tries++) {
			st = on_volume(v, irp, sp);
			if (st != STATUS_VERIFY_REQUIRED || tries == 2 || (irp->Flags & IRP_PAGING_IO) ||
			    sp->MinorFunction == IRP_MN_VERIFY_VOLUME)
				break;
			vol_check(v);                   /* the drive says the disc may have changed */
		}
		if (sp->MajorFunction != IRP_MJ_READ && sp->MajorFunction != IRP_MJ_CLOSE && !NT_SUCCESS(st) &&
		    st != STATUS_BUFFER_OVERFLOW && st != STATUS_NO_MORE_FILES)
			trace("udf26: request %x/%x: %08x %wZ\n", sp->MajorFunction, sp->MinorFunction, (u32)st,
			      sp->FileObject ? &sp->FileObject->FileName : NULL);
		st = complete(irp, st);
	}
	FsRtlExitFileSystem();
	return st;
}

/* ---- the cache manager and fast I/O ---- */

static BOOLEAN NTAPI cc_acquire(PVOID ctx, BOOLEAN wait)
{
	return ExAcquireResourceSharedLite(&((struct fcb *)ctx)->res, wait);
}

static VOID NTAPI cc_release(PVOID ctx)
{
	ExReleaseResourceLite(&((struct fcb *)ctx)->res);
}

static BOOLEAN NTAPI fast_possible(PFILE_OBJECT fo, PLARGE_INTEGER off, ULONG len, BOOLEAN wait, ULONG key,
				   BOOLEAN reading, PIO_STATUS_BLOCK io, PDEVICE_OBJECT dev)
{
	struct fcb *f = FCB(fo);
	LARGE_INTEGER n;

	n.QuadPart = len;
	if (!reading) {
		struct vcb *v = f ? f->vcb : NULL;
		if (!f || f->dir || v->dead || !v->open || !f->prepared || f->holes || f->unlinked ||
		    off->QuadPart < 0 || off->QuadPart + len > f->hdr.ValidDataLength.QuadPart ||
		    !FsRtlFastCheckLockForWrite(&f->locks, off, &n, key, fo, PsGetCurrentProcess()))
			return FALSE;
		KeQuerySystemTime((PLARGE_INTEGER)&v->last);
		v->changed = TRUE;
		return TRUE;
	}
	return FCB(fo) && !FCB(fo)->dir && !FCB(fo)->vcb->dead &&
	       FsRtlFastCheckLockForRead(&FCB(fo)->locks, off, &n, key, fo, PsGetCurrentProcess());
}

/*
 * Making a section asks for the file's size, and may change it, with the
 * file held: so the volume first, as everywhere.
 */
static VOID NTAPI section_acquire(PFILE_OBJECT fo)
{
	if (FCB(fo)) {
		ExAcquireResourceExclusiveLite(&FCB(fo)->vcb->res, TRUE);
		ExAcquireResourceExclusiveLite(&FCB(fo)->res, TRUE);
	}
}

static VOID NTAPI section_release(PFILE_OBJECT fo)
{
	if (FCB(fo)) {
		ExReleaseResourceLite(&FCB(fo)->res);
		ExReleaseResourceLite(&FCB(fo)->vcb->res);
	}
}

/* Flushing a mapped file may have to give it blocks: the volume first, again. */
static NTSTATUS NTAPI flush_acquire(PFILE_OBJECT fo, PDEVICE_OBJECT dev)
{
	section_acquire(fo);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI flush_release(PFILE_OBJECT fo, PDEVICE_OBJECT dev)
{
	section_release(fo);
	return STATUS_SUCCESS;
}

/* ---- start ---- */

static PDEVICE_OBJECT register_fs(const WCHAR *name, DEVICE_TYPE type)
{
	PDEVICE_OBJECT d;
	UNICODE_STRING n;

	RtlInitUnicodeString(&n, name);
	if (!NT_SUCCESS(IoCreateDevice(g.driver, 0, &n, type, 0, FALSE, &d)))
		return NULL;
	d->Flags &= ~DO_DEVICE_INITIALIZING;
	return d;
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
	HANDLE h;
	int i;

	trace_init();
	g.driver = drv;
	ExInitializeResourceLite(&g.res);
	InitializeListHead(&g.vcbs);
	for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
		drv->MajorFunction[i] = dispatch;
	g.callbacks.AcquireForLazyWrite = cc_acquire;
	g.callbacks.ReleaseFromLazyWrite = cc_release;
	g.callbacks.AcquireForReadAhead = cc_acquire;
	g.callbacks.ReleaseFromReadAhead = cc_release;
	g.fast.SizeOfFastIoDispatch = sizeof(g.fast);
	g.fast.FastIoCheckIfPossible = fast_possible;
	g.fast.FastIoRead = FsRtlCopyRead;
	g.fast.FastIoWrite = FsRtlCopyWrite;
	g.fast.AcquireFileForNtCreateSection = section_acquire;
	g.fast.ReleaseFileForNtCreateSection = section_release;
	g.fast.AcquireForCcFlush = flush_acquire;
	g.fast.ReleaseForCcFlush = flush_release;
	drv->FastIoDispatch = &g.fast;
	g.cd = register_fs(L"\\Udf26CdRom", FILE_DEVICE_CD_ROM_FILE_SYSTEM);
	g.disk = register_fs(L"\\Udf26Disk", FILE_DEVICE_DISK_FILE_SYSTEM);
	g.reaper = g.disk ? IoAllocateWorkItem(g.disk) : NULL;
	if (!g.cd || !g.disk || !g.reaper) {
		if (g.cd)
			IoDeleteDevice(g.cd);
		if (g.disk)
			IoDeleteDevice(g.disk);
		ExDeleteResourceLite(&g.res);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, flusher, NULL)))
		ZwClose(h);
	IoRegisterFileSystem(g.cd);
	IoRegisterFileSystem(g.disk);
	trace("udf26: loaded\n");
	return STATUS_SUCCESS;
}
