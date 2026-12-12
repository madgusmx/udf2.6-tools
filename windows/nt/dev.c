/* SPDX-License-Identifier: GPL-2.0-or-later */
/* dev.c - reads, writes and controls of the storage device below a volume. */
#include "udf26nt.h"

static NTSTATUS NTAPI done(PDEVICE_OBJECT d, PIRP irp, PVOID event)
{
	KeSetEvent(event, IO_NO_INCREMENT, FALSE);
	return STATUS_MORE_PROCESSING_REQUIRED;         /* the waiter frees it */
}

/*
 * len bytes at off of the device, from or to byte `at` of mdl (locked pages);
 * waits. Also at APC_LEVEL (a page fault), so never through an IRP that the
 * I/O manager completes with an APC.
 */
NTSTATUS dev_io(PDEVICE_OBJECT target, UCHAR major, LONGLONG off, PMDL mdl, ULONG at, ULONG len, BOOLEAN override)
{
	PIRP irp = IoAllocateIrp(target->StackSize, FALSE);
	PUCHAR va = (PUCHAR)MmGetMdlVirtualAddress(mdl) + at;
	PMDL part = IoAllocateMdl(va, len, FALSE, FALSE, NULL);
	PIO_STACK_LOCATION sp;
	KEVENT event;
	NTSTATUS st;

	if (!irp || !part) {
		if (irp)
			IoFreeIrp(irp);
		if (part)
			IoFreeMdl(part);
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	IoBuildPartialMdl(mdl, part, va, len);
	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp->MdlAddress = part;
	irp->Flags = IRP_NOCACHE;
	irp->Tail.Overlay.Thread = PsGetCurrentThread();
	irp->RequestorMode = KernelMode;
	irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
	sp = IoGetNextIrpStackLocation(irp);
	sp->MajorFunction = major;
	if (override)
		sp->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
	if (major == IRP_MJ_READ) {
		sp->Parameters.Read.Length = len;
		sp->Parameters.Read.ByteOffset.QuadPart = off;
	} else {
		sp->Parameters.Write.Length = len;
		sp->Parameters.Write.ByteOffset.QuadPart = off;
	}
	IoSetCompletionRoutine(irp, done, &event, TRUE, TRUE, TRUE);
	if (IoCallDriver(target, irp) == STATUS_PENDING)
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
	else
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
	st = irp->IoStatus.Status;
	if (NT_SUCCESS(st) && irp->IoStatus.Information != len)
		st = STATUS_END_OF_FILE;
	MmPrepareMdlForReuse(part);
	IoFreeMdl(part);
	IoFreeIrp(irp);
	return st;
}

NTSTATUS dev_read(PDEVICE_OBJECT target, LONGLONG off, void *nonpaged, ULONG len, BOOLEAN override)
{
	PMDL mdl = IoAllocateMdl(nonpaged, len, FALSE, FALSE, NULL);
	NTSTATUS st;

	if (!mdl)
		return STATUS_INSUFFICIENT_RESOURCES;
	MmBuildMdlForNonPagedPool(mdl);
	st = dev_io(target, IRP_MJ_READ, off, mdl, 0, len, override);
	IoFreeMdl(mdl);
	return st;
}

NTSTATUS dev_ioctl(PDEVICE_OBJECT target, ULONG code, void *in, ULONG inlen, void *out, ULONG outlen, BOOLEAN override)
{
	IO_STATUS_BLOCK io;
	KEVENT event;
	PIRP irp;
	NTSTATUS st;

	KeInitializeEvent(&event, NotificationEvent, FALSE);
	irp = IoBuildDeviceIoControlRequest(code, target, in, inlen, out, outlen, FALSE, &event, &io);
	if (!irp)
		return STATUS_INSUFFICIENT_RESOURCES;
	if (override)
		IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
	st = IoCallDriver(target, irp);
	if (st == STATUS_PENDING) {
		KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
		st = io.Status;
	}
	return st;
}
