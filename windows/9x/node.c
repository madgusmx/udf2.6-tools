/* SPDX-License-Identifier: GPL-2.0-or-later */
/* node.c - files and directories in use, paths, listings. */
#include "udf26w9x.h"

#define IDLE_DIRS 32                            /* directories kept after their last use */
#define MAX_DIR (16u << 20)
#define MAX_LINKS 8

s64 win_time(s64 sec, long nsec)
{
	return (sec + 11644473600i64) * 10000000 + nsec / 100;
}

/* ---- nodes ---- */

void dir_forget(struct node *d)
{
	zfree(d->data);
	d->data = NULL;
	d->cap = 0;
}

static void node_free(struct node *n)
{
	struct node **p;

	for (p = &n->v->nodes; *p && *p != n; p = &(*p)->next)
		;
	if (*p)
		*p = n->next;
	if (n->locks)
		IFSMgr_RemoveLocks(&n->locks, 0, NULL);
	zfree(n->n.f.ext);
	zfree(n->n.idata);
	zfree(n->n.aed);
	zfree(n->data);
	zfree(n);
}

int node_get(struct vol *v, u16 pref, u32 lbn, struct node **out)
{
	struct node *n;
	u32 cap;
	int err;

	for (n = v->nodes; n; n = n->next)
		if (n->n.lbn == lbn && n->n.pref == pref && !n->unlinked) {
			n->refs++;
			*out = n;
			return 0;
		}
	n = zalloc(sizeof(*n));
	if (!n)
		return E_NOT_ENOUGH_MEMORY;
	n->v = v;
	n->refs = 1;
	n->n.idata = zalloc(v->vol.bs);
	err = n->n.idata ? 0 : -U26_ENOMEM;
	for (cap = 16; !err; cap *= 8) {                /* all of its extents, however many */
		n->n.f.ext = zalloc(cap * sizeof(struct u26_ext));
		if (!n->n.f.ext) {
			err = -U26_ENOMEM;
			break;
		}
		n->n.f.cap = cap;
		err = u26_node_load(&v->vol, &v->io, pref, lbn, &n->n, v->scratch);
		if (err || !n->n.readonly)
			break;
		zfree(n->n.f.ext);
		n->n.f.ext = NULL;
		if (cap > (1u << 18))
			err = -U26_EOPNOTSUPP;
	}
	if (err) {
		trace("udf26: entry %u: %d\n", lbn, err);
		err = dos_error(v, err);
		node_free(n);
		return err;
	}
	n->next = v->nodes;
	v->nodes = n;
	n->dir = n->n.ftype == U26_FT_DIR;
	n->n.f.dpref = n->dir ? n->n.pref : v->data_pref;
	n->n.sp = v->writable ? &v->rw.sp : NULL;
	*out = n;
	return 0;
}

void node_put(struct node *n)
{
	struct vol *v = n->v;
	struct node *k, *old = NULL;
	u32 idle = 0;

	if (--n->refs)
		return;
	if (n->dirty && !n->unlinked && v->writable && !v->gone)
		node_store(n);
	if (!n->dir || n->unlinked || v->gone) {
		node_free(n);
		return;
	}
	n->used = ms_now();
	for (k = v->nodes; k; k = k->next)
		if (!k->refs) {
			idle++;
			if (!old || (s32)(k->used - old->used) < 0)
				old = k;
		}
	if (idle > IDLE_DIRS)
		node_free(old);
}

/* Directories nobody uses go; all: and everything else (the volume is no more). */
void nodes_purge(struct vol *v, int all)
{
	struct node *n, *next;

	for (n = v->nodes; n; n = next) {
		next = n->next;
		if (!n->refs || all)
			node_free(n);
	}
}

/* ---- directories ---- */

int dir_data(struct node *d)
{
	struct vol *v = d->v;
	u32 cap;
	int err;

	if (d->data)
		return 0;
	if (d->n.f.size > MAX_DIR)
		return E_GEN_FAILURE;
	cap = ((u32)d->n.f.size + v->vol.bs) & ~(v->vol.bs - 1);
	d->data = zalloc(cap);
	if (!d->data)
		return E_NOT_ENOUGH_MEMORY;
	d->cap = cap;
	err = u26_dir_load(&v->vol, &v->io, &d->n, d->data, cap);
	if (err)
		dir_forget(d);
	return dos_error(v, err);
}

/* The entry called name: exactly, or else whatever its case, or else by its 8.3 name; *off: where in d->data. */
int dir_find(struct node *d, const u16 *name, u32 len, struct u26_fid *out, u32 *off)
{
	int err = dir_data(d), best = 0, is, tail = 0;
	struct u26_fid f;
	u16 *w, *alias;
	u32 o, l, n, i;

	if (err)
		return err;
	if (!(w = zalloc((256 + 14) * sizeof(u16))))
		return E_NOT_ENOUGH_MEMORY;
	alias = w + 256;
	for (i = 0; i < len && i < 5; i++)              /* see make_alias */
		if (name[i] == '#' && len <= 12)
			tail = 1;
	for (o = 0; best < 3 && (l = u26_fid(d->data, o, (u32)d->n.f.size, &f)); o += l) {
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		n = f.name_len ? (f.name[0] == 16 ? (f.name_len - 1u) / 2 : f.name_len - 1u) : 0;
		if (!tail && n != len)
			continue;
		n = wide_name(&f, w);
		is = same_name(w, n, name, len);
		if (is)
			is++;
		else if (tail) {
			make_alias(&f, w, alias);
			is = same_name(alias, wlen(alias), name, len) != 0;
		}
		if (is > best) {
			best = is;
			*out = f;
			*off = o;
		}
	}
	zfree(w);
	return best ? 0 : E_FILE_NOT_FOUND;
}

static int dir_parent(struct node *d, struct u26_fid *out)
{
	int err = dir_data(d);
	u32 o, l;

	for (o = 0; !err && (l = u26_fid(d->data, o, (u32)d->n.f.size, out)); o += l)
		if (out->chars & U26_FIDC_PARENT)
			return 0;
	return err ? err : E_PATH_NOT_FOUND;
}

static int follow(struct node **cur, struct node *from, int depth);

/* *cur, a directory, becomes what name is in it (a symbolic link: where it leads). On errors it stays. */
static int step(struct node **cur, const u16 *name, u32 len, int depth)
{
	struct node *d = *cur, *next;
	struct u26_fid f;
	u32 off;
	int err;

	if (!d->dir)
		return E_PATH_NOT_FOUND;
	if (len == 1 && name[0] == '.')
		return 0;
	if (len == 2 && name[0] == '.' && name[1] == '.')
		err = dir_parent(d, &f);
	else
		err = dir_find(d, name, len, &f, &off);
	if (err)
		return err;
	off = f.chars & U26_FIDC_HIDDEN;
	err = node_get(d->v, f.pref, f.lbn, &next);
	if (err)
		return err;
	next->hidden = off != 0;
	if (next->n.ftype == U26_FT_SYMLINK) {
		d->refs++;                              /* where the link is */
		err = follow(&next, d, depth);
		node_put(d);
		if (err) {
			node_put(next);
			return err;
		}
	}
	node_put(d);
	*cur = next;
	return 0;
}

/* *cur, a symbolic link in directory from, becomes its target. */
static int follow(struct node **cur, struct node *from, int depth)
{
	struct vol *v = from->v;
	struct node *at = from;
	u8 *t = zalloc(1024 + 512);
	u16 *w = (u16 *)(t + 1024);
	int n, i = 0, err = t ? dir_data(*cur) : E_NOT_ENOUGH_MEMORY;

	from->refs++;
	if (!err && depth > MAX_LINKS)
		err = E_PATH_NOT_FOUND;
	if (!err && (n = u26_symlink((*cur)->data, (u32)(*cur)->n.f.size, (char *)t, 1024)) <= 0)
		err = E_FILE_NOT_FOUND;
	if (!err && t[0] == '/') {
		node_put(at);
		err = node_get(v, v->root_pref, v->root_lbn, &at);
		if (err) {
			zfree(t);
			return err;
		}
	}
	while (!err && i < n) {
		u32 o = 0;
		while (i < n && t[i] == '/')
			i++;
		while (i < n && t[i] != '/' && o < 255) {       /* UTF-8 */
			u32 c = t[i++];
			int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
			if (more)
				c &= 0x3F >> more;
			while (more-- && i < n)
				c = c << 6 | (t[i++] & 0x3F);
			w[o++] = (u16)(c < 0x10000 ? c : '_');
		}
		if (o)
			err = step(&at, w, o, depth + 1);
	}
	zfree(t);
	if (err) {
		node_put(at);
		return err;
	}
	node_put(*cur);
	*cur = at;
	return 0;
}

const struct path_element *last_element(const struct parsed_path *p)
{
	return (const struct path_element *)((const u8 *)p + p->prefix);
}

/* The node a path names; parent: the directory it is in. */
int walk(struct vol *v, const struct parsed_path *p, int parent, struct node **out)
{
	const struct path_element *e = p->el;
	const u8 *end = (const u8 *)p + (parent ? p->prefix : p->total);
	struct node *cur;
	int err = v->gone ? E_WRONG_DISK : node_get(v, v->root_pref, v->root_lbn, &cur);

	if (err)
		return err;
	while ((const u8 *)e < end && e->len > 2) {
		const struct path_element *next = (const struct path_element *)((const u8 *)e + e->len);
		err = step(&cur, e->chars, (e->len - 2) / 2, 0);
		if (err == E_FILE_NOT_FOUND && (parent || (const u8 *)next < end))
			err = E_PATH_NOT_FOUND;
		if (err)
			break;
		e = next;
	}
	if (!err && parent && !cur->dir)
		err = E_PATH_NOT_FOUND;
	if (err)
		node_put(cur);
	else
		*out = cur;
	return err;
}

/* ---- listings ---- */

static u32 attributes(int dir, int hidden, u32 perms)
{
	u32 a = dir ? ATTR_DIR : 0;

	if (hidden)
		a |= ATTR_HIDDEN;
	if (!dir && !(perms & (0x0002 | 0x0040 | 0x0800)))      /* nobody may write */
		a |= ATTR_READONLY;
	return a;
}

/* What a listing says of a node (but its name). */
void node_entry(struct node *n, struct entry *e)
{
	e->attr = attributes(n->dir, n->hidden, n->n.perms);
	e->size = n->dir ? 0 : (u32)n->n.f.size;
	e->size_hi = n->dir ? 0 : (u32)(n->n.f.size >> 32);
	e->atime = win_time(n->n.atime, n->n.atime_ns);
	e->mtime = win_time(n->n.mtime, n->n.mtime_ns);
	e->ctime = win_time(n->n.ctime, n->n.ctime_ns);
	e->pref = n->n.pref;
	e->lbn = n->n.lbn;
}

/* The entry at *pos of d (0 ".", 1 "..", then 2 + offset), and *pos goes past it. */
int next_entry(struct node *d, u32 *pos, struct entry *e)
{
	struct vol *v = d->v;
	struct u26_fid f;
	struct u26_fe fe;
	struct node *n;
	s64 sec;
	long ns;
	u32 l;
	int err = dir_data(d);

	if (err)
		return err;
	if (*pos < 2 && d->n.lbn == v->root_lbn && d->n.pref == v->root_pref)
		*pos = 2;
	if (*pos < 2) {
		node_entry(d, e);
		e->name[0] = e->name[1] = '.';
		e->name[++*pos] = 0;
		memcpy(e->alias, e->name, 6);
		return 0;
	}
	for (;;) {
		l = u26_fid(d->data, *pos - 2, (u32)d->n.f.size, &f);
		if (!l)
			return E_NO_MORE_FILES;
		*pos += l;
		if (!(f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT)) && wide_name(&f, e->name))
			break;
	}
	make_alias(&f, e->name, e->alias);
	e->pref = f.pref;
	e->lbn = f.lbn;
	e->size = e->size_hi = 0;
	e->atime = e->mtime = e->ctime = win_time(0, 0);
	e->attr = attributes((f.chars & U26_FIDC_DIRECTORY) != 0, (f.chars & U26_FIDC_HIDDEN) != 0, ~0u);
	for (n = v->nodes; n; n = n->next)              /* in use: what is on the disc may be old */
		if (n->n.lbn == f.lbn && n->n.pref == f.pref && !n->unlinked && n->n.ftype != U26_FT_SYMLINK) {
			node_entry(n, e);
			return 0;
		}
	if (vol_fe(v, f.pref, f.lbn, &fe))
		return v->gone ? E_WRONG_DISK : 0;      /* an unreadable one is listed, empty */
	if (fe.ftype == U26_FT_SYMLINK) {               /* as the file it leads to */
		n = d;
		d->refs++;
		if (!step(&n, e->name, wlen(e->name), 0))
			node_entry(n, e);
		node_put(n);
		return 0;
	}
	u26_time(fe.atime, &sec, &ns);
	e->atime = win_time(sec, ns);
	u26_time(fe.mtime, &sec, &ns);
	e->mtime = win_time(sec, ns);
	u26_time(fe.ctime, &sec, &ns);
	e->ctime = win_time(sec, ns);
	if (!(e->attr & ATTR_DIR)) {
		e->size = (u32)fe.size;
		e->size_hi = (u32)(fe.size >> 32);
		e->attr = attributes(0, (f.chars & U26_FIDC_HIDDEN) != 0, fe.perms);
	}
	return 0;
}
