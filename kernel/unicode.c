// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * unicode.c - OSTA CS0 compressed Unicode (UDF 2.1.1) to UTF-8.
 *
 * Compression 8: one byte per character (U+0000-U+00FF); 16: big-endian
 * UCS-2, with UTF-16 surrogate pairs combined (UDF 2.60 allows them).
 */
#include <linux/nls.h>
#include "udf26.h"

/* Returns the UTF-8 length, or -EINVAL. `out` is not NUL-terminated. */
int udf26_cs0_to_utf8(const u8 *in, int len, char *out, int outlen)
{
	int o = 0, step;
	unicode_t c;

	if (len < 1)
		return 0;
	if (in[0] == 8)
		step = 1;
	else if (in[0] == 16)
		step = 2;
	else
		return -EINVAL;
	for (int i = 1; i + step <= len; i += step) {
		c = step == 1 ? in[i] : (in[i] << 8 | in[i + 1]);
		if (step == 2 && c >= 0xD800 && c < 0xDC00 && i + 4 <= len) {
			unicode_t lo = in[i + 2] << 8 | in[i + 3];
			if (lo >= 0xDC00 && lo < 0xE000) {
				c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
				i += 2;
			}
		}
		if (c == '/' || c == 0)
			c = '_';            /* not allowed in a Linux name */
		int n = utf32_to_utf8(c, out + o, outlen - o);
		if (n <= 0)
			return -ENAMETOOLONG;
		o += n;
	}
	return o;
}
