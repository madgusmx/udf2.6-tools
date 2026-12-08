/* SPDX-License-Identifier: GPL-2.0-or-later */
/* udf26_port.h - what the portable core needs, for Linux 2.6 and later. */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <linux/types.h>
#include <linux/string.h>
#include <linux/math64.h>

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
