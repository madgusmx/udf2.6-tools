/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core (kernel/core) needs, for a Windows 95/98/ME VxD built with Open Watcom. */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned __int64 u64;
typedef short s16;
typedef int s32;
typedef __int64 s64;

#ifndef NULL
#define NULL ((void *)0)
#endif

void *memcpy(void *, const void *, u32);
void *memmove(void *, const void *, u32);
void *memset(void *, int, u32);
int memcmp(const void *, const void *, u32);

/* 64 by 32 bits (the divisor is never 0): no run-time library needed (stubs.asm) */
u32 __cdecl div_step(u64 *a, u32 b);            /* *a /= b; the remainder */

static u64 u26_div(u64 a, u32 b)
{
	div_step(&a, b);
	return a;
}

static u32 u26_mod(u64 a, u32 b)
{
	return div_step(&a, b);
}

static s64 u26_sdivmod(s64 a, s32 b, s32 *rem)
{
	u64 q = a < 0 ? (u64)-a : (u64)a;
	s32 r = (s32)div_step(&q, (u32)b);

	*rem = a < 0 ? -r : r;
	return a < 0 ? -(s64)q : (s64)q;
}
#endif
