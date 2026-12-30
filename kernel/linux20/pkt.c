/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pkt.c - the packet device of ../linux22 on Linux 2.0 (kernel_thread() is in asm/unistd.h there) */
#define __KERNEL_SYSCALLS__
#include "udf26l20.h"
#include <linux/unistd.h>
#include "../linux22/pkt.c"

/* gcc 2.7 calls memset for an array partly initialized ({ 0x35, 2 }), and
 * Linux 2.0 exports none (its own is an inline of asm/string.h) */
#undef memset
void *memset(void *s, int c, size_t n)
{
	char *p = s;

	while (n--)
		*p++ = (char)c;
	return s;
}
