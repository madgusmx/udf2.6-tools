/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core (kernel/core) needs, for Linux 2.2 and 2.0 (i386). */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <linux/types.h>
#include <linux/string.h>

/* 64-bit by 32-bit division with divl: these kernels have neither asm/div64.h nor the
 * helpers of gcc's / on 64 bits. The halves are passed as 32-bit values: gcc 2.7 (SuSE
 * 5.3, 6.0) gets the "A" (edx:eax) operands of Linux 2.4's do_div wrong, and the quotient
 * came out as garbage (a bitmap read 375 blocks long, over the memory after it). */
static inline u32 u26_divmod64(u64 *n, u32 base)
{
	u32 hi = (u32)(*n >> 32), lo = (u32)*n, qhi = 0, rem;

	if (hi >= base) {
		qhi = hi / base;
		hi %= base;
	}
	__asm__("divl %4" : "=a" (lo), "=d" (rem) : "0" (lo), "1" (hi), "r" (base));
	*n = (u64)qhi << 32 | lo;
	return rem;
}
#define u26_do_div(n, base) u26_divmod64(&(n), (base))

static inline u64 u26_div(u64 a, u32 b)
{
	(void)u26_do_div(a, b);
	return a;
}

static inline u32 u26_mod(u64 a, u32 b)
{
	return u26_do_div(a, b);
}

static inline s64 u26_sdivmod(s64 a, s32 b, s32 *rem)
{
	u64 q = a < 0 ? -(u64)a : (u64)a;
	s32 r = (s32)u26_do_div(q, (u32)b);

	*rem = a < 0 ? -r : r;
	return a < 0 ? -(s64)q : (s64)q;
}
#endif
