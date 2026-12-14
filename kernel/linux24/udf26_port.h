/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core (kernel/core) needs, for Linux 2.4. */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <linux/types.h>
#include <linux/string.h>
#include <asm/div64.h>

/* 64-bit division: a 32-bit kernel has no helpers for the plain operators */
static inline u64 u26_div(u64 a, u32 b)
{
	(void)do_div(a, b);
	return a;
}

static inline u32 u26_mod(u64 a, u32 b)
{
	return do_div(a, b);
}

static inline s64 u26_sdivmod(s64 a, s32 b, s32 *rem)
{
	u64 q = a < 0 ? -(u64)a : (u64)a;
	s32 r = (s32)do_div(q, (u32)b);

	*rem = a < 0 ? -r : r;
	return a < 0 ? -(s64)q : (s64)q;
}
#endif
