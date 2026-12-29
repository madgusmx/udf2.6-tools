/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core (kernel/core) needs, for Linux 2.2 and 2.0 (i386). */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <linux/types.h>
#include <linux/string.h>

/* 64-bit by 32-bit division with divl, as Linux 2.4's asm/div64.h does it:
 * these kernels have neither that header nor the helpers of gcc's / on 64 bits */
#define u26_do_div(n, base) ({ \
	unsigned long __upper, __low, __high, __mod; \
	asm("" : "=a" (__low), "=d" (__high) : "A" (n)); \
	__upper = __high; \
	if (__high) { \
		__upper = __high % (base); \
		__high = __high / (base); \
	} \
	asm("divl %2" : "=a" (__low), "=d" (__mod) : "rm" (base), "0" (__low), "1" (__upper)); \
	asm("" : "=A" (n) : "a" (__low), "d" (__high)); \
	__mod; \
})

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
