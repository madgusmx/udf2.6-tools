/* SPDX-License-Identifier: GPL-2.0-or-later */
/* name.c - names: of the disc, of Windows, and the short ones MS-DOS programs see. */
#include "udf26w9x.h"

u32 wlen(const u16 *s)
{
	u32 n = 0;

	while (s[n])
		n++;
	return n;
}

u16 upper(u16 c)
{
	if (c < 128)
		return c >= 'a' && c <= 'z' ? (u16)(c - 32) : c;
	UniToUpper(&c, &c, 2);
	return c;
}

/* A name as Windows may see it: what it cannot hold becomes '_'. Up to 255 characters and a 0; how many. */
u32 wide_name(const struct u26_fid *f, u16 *out)
{
	u32 n = 0, i;

	if (f->name_len >= 2)
		n = f->name[0] == 16 ? (f->name_len - 1u) / 2 : f->name_len - 1u;
	for (i = 0; i < n; i++) {
		u16 c = f->name[0] == 16 ? (u16)(f->name[1 + 2 * i] << 8 | f->name[2 + 2 * i]) : f->name[1 + i];
		if (c < 32 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' ||
		    c == '\\' || c == '|')
			c = '_';
		out[i] = c;
	}
	out[n] = 0;
	return n;
}

int same_name(const u16 *a, u32 na, const u16 *b, u32 nb)
{
	int same = 2;
	u32 i;

	if (na != nb)
		return 0;
	for (i = na; i-- > 0; ) {                       /* names in a listing often begin alike */
		if (a[i] == b[i])
			continue;
		if (upper(a[i]) != upper(b[i]))
			return 0;
		same = 1;
	}
	return same;
}

static int short_char(u16 c)
{
	static const char more[] = "!#$%&'()-@^_`{}~";
	u32 i;

	if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
		return 1;
	for (i = 0; more[i]; i++)
		if (c == (u16)more[i])
			return 1;
	return 0;
}

static u16 name_crc(const u16 *s, u32 n)
{
	u32 crc = 0, i, k;

	for (i = 0; i < 2 * n; i++) {
		crc ^= (u32)(i & 1 ? s[i / 2] & 0xFF : s[i / 2] >> 8) << 8;
		for (k = 0; k < 8; k++)
			crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1;
	}
	return (u16)crc;
}

/*
 * The 8.3 name: the name itself if it can be one; if not, as OSTA UDF
 * 4.2.2.1 makes them, with a checksum of the long one: always the same for a
 * name, whatever else is in its directory, and nothing on the disc.
 */
void make_alias(const struct u26_fid *f, const u16 *name, u16 *alias)
{
	static const char digit[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ#_~-@";
	u32 n = wlen(name), dot = n, i, o = 0, e;
	u32 crc;

	for (i = n; i-- > 1; )
		if (name[i] == '.') {
			dot = i;
			break;
		}
	if (n && dot <= 8 && dot && (dot == n || (n - dot - 1 && n - dot - 1 <= 3))) {
		for (i = 0; i < n; i++)
			if (i != dot && !short_char(name[i]))
				break;
		if (i == n) {
			for (i = 0; i < n; i++)
				alias[i] = upper(name[i]);
			alias[n] = 0;
			return;
		}
	}
	for (i = 0; i < dot && o < 4; i++)
		if (name[i] != '.' && name[i] != ' ')
			alias[o++] = short_char(name[i]) ? upper(name[i]) : '_';
	crc = name_crc(name, n);
	alias[o++] = '#';
	alias[o++] = digit[crc / 1600];
	alias[o++] = digit[crc % 1600 / 40];
	alias[o++] = digit[crc % 40];
	for (i = dot + 1, e = 0; i < n && e < 3; i++)
		if (name[i] != ' ') {
			if (!e++)
				alias[o++] = '.';
			alias[o++] = short_char(name[i]) ? upper(name[i]) : '_';
		}
	alias[o] = 0;
}
