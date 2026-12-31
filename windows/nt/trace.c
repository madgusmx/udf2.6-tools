/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * trace.c - debugging builds: text to I/O port 0xE9, QEMU's debug console
 * (-device isa-debugcon,iobase=0xe9): nothing of Windows looks at it, while
 * a serial port in the VM kept XP from booting.
 */
#include <stdarg.h>
#include "udf26nt.h"

#ifdef TRACE
#define PORT ((PUCHAR)(ULONG_PTR)0xE9)
int __cdecl _vsnprintf(char *, size_t, const char *, va_list);

static KSPIN_LOCK lock;

void trace_init(void)
{
	KeInitializeSpinLock(&lock);
}

void trace(const char *fmt, ...)
{
	char b[256];
	va_list ap;
	KIRQL q;
	int n, i;

	va_start(ap, fmt);
	n = _vsnprintf(b, sizeof(b) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		n = sizeof(b) - 1;
	KeAcquireSpinLock(&lock, &q);
	for (i = 0; i < n; i++)
		WRITE_PORT_UCHAR(PORT, b[i]);
	KeReleaseSpinLock(&lock, q);
}

NTKERNELAPI NTSTATUS NTAPI PsLookupThreadByThreadId(HANDLE id, PETHREAD *thread);

/*
 * Where every thread that is inside this driver waits: what looks like our
 * return addresses in its stack (XP's KTHREAD). For deadlocks: open
 * \udf26-threads on a volume that still answers. See scripts/nt-stacks.sh.
 */
#ifdef _WIN64
void trace_threads(void)
{
	trace("udf26: threads: only on 32-bit builds (the offsets are XP's KTHREAD)\n");
}
#else
void trace_threads(void)
{
	ULONG base = (ULONG)g.driver->DriverStart, size = g.driver->DriverSize, id, *p, *top, n;
	PETHREAD t;

	trace("udf26: threads, image at %08x\n", base);
	for (id = 4; id < 8192; id += 4) {
		if (!NT_SUCCESS(PsLookupThreadByThreadId((HANDLE)id, &t)))
			continue;
		p = *(ULONG **)((u8 *)t + 0x28);
		top = *(ULONG **)((u8 *)t + 0x18);
		for (n = 0; t != PsGetCurrentThread() && p < top && n < 40; p++) {
			if (!MmIsAddressValid(p)) {
				p = (ULONG *)(((ULONG)p | 0xFFF) + 1) - 1;
				continue;
			}
			if (*p - base < size)
				trace("%s%05x", n++ ? " " : "stack: ", *p - base);
		}
		if (n)
			trace(" (thread %u)\n", id);
		ObDereferenceObject(t);
	}
}
#endif
#endif
