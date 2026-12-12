/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core (kernel/core) needs, for the NT kernel. */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H

#include <stddef.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef int s32;
typedef long long s64;

/* ntoskrnl.exe has them */
void *__cdecl memcpy(void *, const void *, size_t);
void *__cdecl memmove(void *, const void *, size_t);
void *__cdecl memset(void *, int, size_t);
int __cdecl memcmp(const void *, const void *, size_t);

static __inline__ u64 u26_div(u64 a, u32 b) { return a / b; }
static __inline__ u32 u26_mod(u64 a, u32 b) { return (u32)(a % b); }
static __inline__ s64 u26_sdivmod(s64 a, s32 b, s32 *rem)
{
	s64 q = a / b;

	*rem = (s32)(a - q * b);
	return q;
}
#endif
