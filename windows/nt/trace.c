/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * trace.c - debugging builds: text to I/O port 0xE9, QEMU's debug console
 * (-device isa-debugcon,iobase=0xe9): nothing of Windows looks at it, while
 * a serial port in the VM kept XP from booting.
 */
#include <stdarg.h>
#include "udf26nt.h"

#ifdef TRACE
#define PORT ((PUCHAR)0xE9)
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
#endif
