/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core needs, for Linux 2.6 and later. */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <linux/types.h>
#include <linux/string.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 26)
#include <linux/math64.h>
#else
#include <asm/div64.h>
static inline u64 div_u64_rem(u64 a, u32 b, u32 *rem)
{
	*rem = do_div(a, b);
	return a;
}
static inline u64 div_u64(u64 a, u32 b)
{
	do_div(a, b);
	return a;
}
static inline s64 div_s64_rem(s64 a, s32 b, s32 *rem)
{
	u32 r;
	u64 q = div_u64_rem(a < 0 ? -(u64)a : (u64)a, b < 0 ? -(u32)b : (u32)b, &r);

	*rem = a < 0 ? -(s32)r : (s32)r;
	return (a < 0) != (b < 0) ? -(s64)q : (s64)q;
}
#endif

/* 64-bit division: a 32-bit kernel has no helpers for the plain operators */
static inline u64 u26_div(u64 a, u32 b) { return div_u64(a, b); }
static inline u32 u26_mod(u64 a, u32 b)
{
	u32 r;

	div_u64_rem(a, b, &r);
	return r;
}
static inline s64 u26_sdivmod(s64 a, s32 b, s32 *rem) { return div_s64_rem(a, b, rem); }
#endif
