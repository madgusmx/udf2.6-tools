/* SPDX-License-Identifier: GPL-2.0-or-later */
/* fs.c - the requests of IFSMgr. */
#include "udf26w9x.h"

#define CHUNK   65536u                          /* of one transfer, what is pinned at a time */
#define E_TOO_LARGE 223

static int __cdecl no(struct ioreq *r)
{
	return fail(r, E_INVALID_FUNCTION);
}

static struct vol *begin(struct ioreq *r)
{
	enter();
	return r->rh;
}

static int end(struct ioreq *r, int err)
{
	struct vol *v = r->rh;

	if (v->wthrough && v->changed)
		vol_sync(v, 1);
	else if (v->wo_gap && v->wo_rw && cache_full(v))
		vol_sync(v, 0);                         /* (a DVD-R: see the write above) */
	leave();
	return fail(r, err);
}

static u32 dos_time(s64 t)
{
	return t > 119600064000000000i64 ? IFSMgr_Win32ToDosTime((u64)t) : 0x00210000;        /* 1980 */
}

/* The memory of whoever asks, in place until unpin; *page 0: it could not be. An address good to use. */
static u8 *pin(void *p, u32 len, int dirty, u32 *page, u32 *pages)
{
	u32 a = (u32)p, at;

	*page = a >> 12;
	*pages = ((a + len - 1) >> 12) - *page + 1;
	at = _LinPageLock(*page, *pages, LOCK_MAPGLOBAL | (dirty ? LOCK_DIRTY : 0));
	if (!at) {
		*page = 0;
		return p;
	}
	*page = at >> 12;
	return (u8 *)(at & ~0xFFFu) + (a & 0xFFF);
}

static void unpin(u32 page, u32 pages)
{
	if (page)
		_LinPageUnLock(page, pages, LOCK_MAPGLOBAL);
}

/* ---- open files ---- */

/* Bytes [pos, pos + len) of a file, all of them below its size. */
static int read_data(struct node *n, u32 pos, u8 *to, u32 len)
{
	struct vol *v = n->v;
	u32 bs = v->vol.bs;

	if (n->n.inicb) {
		memcpy(to, n->n.idata + pos, len);
		return 0;
	}
	while (len) {
		u32 in = pos & (bs - 1), k = bs - in;
		struct u26_ext m;
		u64 blk;
		u8 *b;

		if (!u26_file_map(&n->n.f, pos >> v->vol.bits, &m) || m.type != U26_EXT_RECORDED) {
			if (k > len)
				k = len;
			memset(to, 0, k);
		} else {
			if (u26_map(&v->vol, m.pref, m.lbn, &blk))
				return E_GEN_FAILURE;
			if (!(b = block_get(v, blk)))
				return v->err ? v->err : E_GEN_FAILURE;
			if (k > len)
				k = len;
			memcpy(to, b + in, k);
		}
		to += k;
		pos += k;
		len -= k;
	}
	return 0;
}

static int __cdecl fs_read(struct ioreq *r)
{
	struct handle *h = r->fh;
	struct node *n;
	u32 want = r->length, done = 0;
	int err = 0;

	transferring++;
	while (want && !err) {
		u32 k = want < CHUNK ? want : CHUNK, page = 0, pages;
		u8 *to = (u8 *)r->data + done;
		if (!(r->options & (R0_MM | R0_SWAPPER)))
			to = pin(to, k, 1, &page, &pages);
		begin(r);
		n = h->node;
		if (n->v->gone)
			err = E_WRONG_DISK;
		if (!err && n->locks)
			err = IFSMgr_CheckLocks(n->locks, r->pos, k, r->pid, h, 1);
		if (!err) {
			if (r->pos >= (u32)n->n.f.size)
				k = want = 0;
			else if (k > (u32)n->n.f.size - r->pos)
				k = want = (u32)n->n.f.size - r->pos;
			err = read_data(n, r->pos, to, k);
		}
		leave();
		unpin(page, pages);
		if (!err) {
			r->pos += k;
			done += k;
			want -= k;
		}
	}
	transferring--;
	r->length = done;
	return fail(r, done ? 0 : err);
}

static int __cdecl fs_write(struct ioreq *r)
{
	struct handle *h = r->fh;
	struct node *n;
	u32 want = r->length, done = 0, wrote;
	int err = 0;

	trace("udf26: write pos %lx len %lx opt %x\n", r->pos, want, r->options);
	if (!want) {                                    /* the file ends here */
		begin(r);
		n = h->node;
		err = n->v->gone ? E_WRONG_DISK : !n->v->writable ? E_WRITE_PROTECT : set_size(n, r->pos);
		return end(r, err);
	}
	transferring++;
	while (want && !err) {
		u32 k = want < CHUNK ? want : CHUNK, page = 0, pages;
		u8 *from = (u8 *)r->data + done;
		if (!(r->options & (R0_MM | R0_SWAPPER)))
			from = pin(from, k, 0, &page, &pages);
		begin(r);
		n = h->node;
		wrote = 0;
		if (n->v->gone)
			err = E_WRONG_DISK;
		else if (!n->v->writable)
			err = E_WRITE_PROTECT;
		if (!err && n->locks)
			err = IFSMgr_CheckLocks(n->locks, r->pos, k, r->pid, h, 0);
		if (!err && r->pos + k < r->pos)                /* 4 GB */
			err = E_DISK_FULL;
		if (!err)
			err = write_data(n, r->pos, from, k, &wrote);
		trace("udf26: chunk %lx: %d, %lx\n", k, err, wrote);
		if (!err && want == k && (h->commit || n->v->wthrough))
			err = vol_sync(n->v, 0);
		else if (!err && n->v->wo_gap && n->v->wo_rw && cache_full(n->v))
			err = vol_sync(n->v, 0);        /* (a DVD-R: what waits for the commit fills the cache) */
		leave();
		unpin(page, pages);
		r->pos += wrote;
		done += wrote;
		want -= wrote;
	}
	transferring--;
	r->length = done;
	return fail(r, err == E_DISK_FULL && done ? 0 : err);   /* a short count is how a full disk is told */
}

static int __cdecl fs_seek(struct ioreq *r)
{
	struct handle *h = r->fh;

	if (r->flags == 2)                              /* from the end */
		r->pos += (u32)h->node->n.f.size;
	return fail(r, 0);
}

static int __cdecl fs_close(struct ioreq *r)
{
	struct handle *h = r->fh, **p;
	struct vol *v = begin(r);
	struct node *n = h->node;
	int err = 0;

	trace("udf26: close %d opt %x\n", r->flags, r->options);
	if (r->flags != CLOSE_HANDLE && n->locks && !(r->options & CLOSE_LEVEL4))
		IFSMgr_RemoveLocks(&n->locks, r->flags == CLOSE_FINAL ? 0 : r->pid, h);
	if (r->flags == CLOSE_FINAL) {
		r->pos = 0;
		if ((r->options & CLOSE_LEVEL4) && n->locks) {
			IFSMgr_UnassignLockList(n->locks);
			r->pos = (u32)n->locks;
		}
		for (p = &n->handles; *p && *p != h; p = &(*p)->next)
			;
		if (*p)
			*p = h->next;
		if (r->pos && !n->handles)
			n->locks = NULL;                /* IFSMgr keeps them until it opens the file again */
		node_put(n);
		zfree(h->path);
		zfree(h);
	}
	return end(r, err);
}

static int __cdecl fs_commit(struct ioreq *r)
{
	struct vol *v = begin(r);

	return end(r, v->gone ? E_WRONG_DISK : (r->options & 4) ? 0 : vol_sync(v, 0));
}

static int __cdecl fs_lock(struct ioreq *r)
{
	struct handle *h = r->fh;
	int err;

	begin(r);
	if (!r->flags)
		err = IFSMgr_LockFile(&h->node->locks, r->pos, r->a2.ul, r->pid, h, r->options);
	else
		err = IFSMgr_UnlockFile(&h->node->locks, r->pos, r->a2.ul, r->pid, h, r->options);
	return end(r, err);
}

/* A time as IFSMgr gives it (a2, and hundredths in options), or 0. */
static s64 given_time(struct ioreq *r, int which)
{
	u32 t = r->a2.ul;
	s64 w;

	if (!(t >> 16))
		return 0;
	w = (s64)IFSMgr_DosToWin32Time(t);
	if (which == 2)
		w += (s64)r->options * 100000;
	return w;
}

static void tell_time(struct ioreq *r, struct node *n, int which)
{
	s64 t = which == 0 ? win_time(n->n.mtime, n->n.mtime_ns) : which == 1 ? win_time(n->n.atime, n->n.atime_ns) :
		win_time(n->n.ctime, n->n.ctime_ns);

	r->a2.ul = dos_time(t);
	if (which == 2)
		r->options = (u16)(u26_mod((u64)t, 20000000) / 100000);
}

static int __cdecl fs_times(struct ioreq *r)
{
	struct handle *h = r->fh;
	struct vol *v = begin(r);
	int which = r->flags == GET_MODIFY || r->flags == SET_MODIFY ? 0 : r->flags <= SET_ACCESS ? 1 : 2, err = 0;

	if (r->flags & 1) {
		err = v->writable ? vol_begin(v) : E_WRITE_PROTECT;
		if (!err) {
			set_time(h->node, which, given_time(r, which));
			if (!which)
				h->mtime_set = 1;
		}
	} else {
		tell_time(r, h->node, which);
	}
	return end(r, err);
}

static u32 path_size(const struct parsed_path *p)
{
	return p->total + 2u;
}

static int __cdecl fs_enum(struct ioreq *r)
{
	struct handle *h = r->fh;
	struct vol *v = begin(r);
	struct file_info *f;
	struct entry *e;
	int err = 0;

	switch (r->flags) {
	case ENUMH_GETFILEINFO:
		if (!(e = zalloc(sizeof(*e)))) {
			err = E_NOT_ENOUGH_MEMORY;
			break;
		}
		f = r->data;
		node_entry(h->node, e);
		f->attr = e->attr;
		f->ctime = e->ctime;
		f->atime = e->atime;
		f->mtime = e->mtime;
		f->serial = v->serial;
		f->size_hi = e->size_hi;
		f->size_lo = e->size;
		f->links = h->node->n.links;
		f->id_hi = e->pref;
		f->id_lo = e->lbn;
		zfree(e);
		break;
	case ENUMH_GETFILENAME:
	case ENUMH_GETFINDINFO:
		if (h->path)
			memcpy(r->path, h->path, path_size(h->path));
		else
			err = E_INVALID_FUNCTION;
		break;
	case ENUMH_RESUMEFIND:
	case ENUMH_RESYNCFILEDIR:
		break;
	default:
		err = E_INVALID_FUNCTION;
	}
	return end(r, err);
}

static struct misc_table file_misc = {
	IFS_VERSION, IFS_REVISION, 8, { fs_seek, fs_close, fs_commit, fs_lock, fs_times, no, no, fs_enum }
};

/* IFSMgr_CheckAccessConflict goes through who has the file open. */
static int __cdecl next_share(struct share_mode *m, void *cookie)
{
	struct handle **at = cookie, *h;

	while ((h = *at) && h->find)
		*at = h->next;
	if (!h)
		return 0;
	*at = h->next;
	m->user = h->user;
	m->mode = h->mode;
	m->attr = (u16)(h->node->n.perms & (0x0002 | 0x0040 | 0x0800) ? 0 : ATTR_READONLY);
	return 1;
}

static int __cdecl fs_open(struct ioreq *r)
{
	struct vol *v = begin(r);
	struct node *n = NULL;
	struct handle *h = NULL, *at;
	struct share_mode m;
	struct entry *e = NULL;
	int err, done = OPENED, writes = (r->flags & 7) == 1 || (r->flags & 7) == 2;

	trace("udf26: open flags %x opt %x len %x\n", r->flags, r->options, r->length);
	if (!r->path || (r->options & R0_SWAPPER) || (r->length & ATTR_LABEL)) {
		err = E_ACCESS_DENIED;
		goto out;
	}
	h = zalloc(sizeof(*h));
	e = zalloc(sizeof(*e));
	if (h)
		h->path = zalloc(path_size(r->path));
	if (!h || !e || !h->path) {
		err = E_NOT_ENOUGH_MEMORY;
		goto out;
	}
	memcpy(h->path, r->path, r->path->total);
	err = walk(v, r->path, 0, &n);
	if (err == E_FILE_NOT_FOUND && (r->options & ACTION_CREATE)) {
		err = v->writable ? make_file(v, r->path, r->a2.name, 0, r->length, &n) : E_WRITE_PROTECT;
		done = CREATED;
	} else if (!err && !(r->options & (ACTION_OPEN | ACTION_TRUNCATE))) {
		err = E_FILE_EXISTS;
	}
	if (err)
		goto out;
	if (done == OPENED) {
		if (n->dir)
			err = E_ACCESS_DENIED;
		else if ((writes || (r->options & ACTION_TRUNCATE)) && !v->writable)
			err = E_WRITE_PROTECT;
		else if (n->n.f.size >> 32)
			err = E_TOO_LARGE;
		else {
			node_entry(n, e);
			if ((writes || (r->options & ACTION_TRUNCATE)) && (e->attr & ATTR_READONLY))
				err = (r->flags & 0x70) == 0 && !(r->options & ACTION_TRUNCATE) ? 0 : E_ACCESS_DENIED;
			if (err)
				goto out;
			m.user = r->user;
			m.cookie0 = m.cookie1 = NULL;
			m.mode = r->flags;
			m.attr = (u16)e->attr;
			at = n->handles;
			if (at)
				err = IFSMgr_CheckAccessConflict(0, &m, next_share, &at);
			if (!err && (writes) && (e->attr & ATTR_READONLY))
				err = E_ACCESS_DENIED;
			if (!err && (r->options & ACTION_TRUNCATE)) {
				err = set_size(n, 0);
				done = REPLACED;
			}
		}
		if (err)
			goto out;
	}
	h->node = n;
	h->pid = r->pid;
	h->user = r->user;
	h->mode = r->flags;
	h->commit = (r->options & (OPEN_COMMIT | R0_NO_CACHE)) != 0;
	if (r->pos && !(r->options & OPEN_ALIAS_HINT) && r->fh) {       /* open again after a lock of the volume */
		n->locks = (void *)r->pos;
		IFSMgr_ReassignLockFileInst(n->locks, r->fh, h);
	}
	h->next = n->handles;
	n->handles = h;
	node_entry(n, e);
	r->fh = h;
	r->a2.ul = dos_time(e->mtime);
	r->a1.hfunc->read = fs_read;
	r->a1.hfunc->write = fs_write;
	r->a1.hfunc->misc = &file_misc;
	r->options = (u16)done;
	r->pos = e->size;
	r->length = e->attr;
	h = NULL;
	n = NULL;
out:
	if (n)
		node_put(n);
	if (h) {
		zfree(h->path);
		zfree(h);
	}
	zfree(e);
	return end(r, err);
}

/* ---- by name ---- */

static int __cdecl fs_delete(struct ioreq *r)
{
	struct vol *v = begin(r);

	if (r->length & PATH_WILD)                      /* IFSMgr does it one by one */
		return end(r, E_INVALID_FUNCTION);
	return end(r, v->writable ? delete_file(v, r->path, 0) : E_WRITE_PROTECT);
}

static int __cdecl fs_rename(struct ioreq *r)
{
	struct vol *v = begin(r);

	if (r->length & PATH_WILD)
		return end(r, E_INVALID_FUNCTION);
	return end(r, v->writable ? rename_file(v, r->path, r->a1.path2, r->a2.name) : E_WRITE_PROTECT);
}

/* The same path, its names all short or all long, into to. */
static int other_path(struct vol *v, const struct parsed_path *p, struct parsed_path *to, int lng)
{
	struct parsed_path *part = zalloc(path_size(p));
	struct entry *e = zalloc(sizeof(*e));
	const struct path_element *el = p->el;
	struct path_element *o = to->el;
	struct node *d = NULL;
	int err = part && e ? 0 : E_NOT_ENOUGH_MEMORY;
	u32 at = 4;

	to->total = to->prefix = 4;
	while (!err && (const u8 *)el < (const u8 *)p + p->total && el->len > 2) {
		struct u26_fid f;
		const u16 *name;
		u32 off, n;
		/* the directory so far */
		memcpy(part, p, (u32)((const u8 *)el - (const u8 *)p) + el->len);
		part->prefix = (u16)((const u8 *)el - (const u8 *)p);
		part->total = (u16)(part->prefix + el->len);
		err = walk(v, part, 1, &d);
		if (err)
			break;
		err = dir_find(d, el->chars, (el->len - 2) / 2, &f, &off);
		if (!err) {
			wide_name(&f, e->name);
			make_alias(&f, e->name, e->alias);
		}
		node_put(d);
		if (err)
			break;
		name = lng ? e->name : e->alias;
		n = wlen(name);
		if (at + 2 * n + 2 > 2 * 260) {
			err = E_NAME_TOO_LONG;
			break;
		}
		memcpy(o->chars, name, 2 * n);
		o->len = (u16)(2 * n + 2);
		to->prefix = (u16)at;
		at += o->len;
		to->total = (u16)at;
		o = (struct path_element *)((u8 *)o + o->len);
		el = (const struct path_element *)((const u8 *)el + el->len);
	}
	if (!err)
		o->len = 0;
	zfree(part);
	zfree(e);
	return err;
}

static int __cdecl fs_dir(struct ioreq *r)
{
	struct vol *v = begin(r);
	struct node *n = NULL;
	int err;

	switch (r->flags) {
	case CREATE_DIR:
		err = walk(v, r->path, 0, &n);
		if (!err) {
			node_put(n);
			n = NULL;
			err = E_ACCESS_DENIED;
		} else if (err == E_FILE_NOT_FOUND) {
			err = v->writable ? make_file(v, r->path, r->a2.name, 1, 0, &n) : E_WRITE_PROTECT;
		}
		if (n)
			node_put(n);
		break;
	case DELETE_DIR:
		err = v->writable ? delete_file(v, r->path, 1) : E_WRITE_PROTECT;
		break;
	case CHECK_DIR:
		err = walk(v, r->path, 0, &n);
		if (!err) {
			if (!n->dir)
				err = E_PATH_NOT_FOUND;
			node_put(n);
		} else if (err == E_FILE_NOT_FOUND) {
			err = E_PATH_NOT_FOUND;
		}
		break;
	case QUERY83_DIR:
	case QUERYLONG_DIR:
		err = other_path(v, r->path, r->a1.path2, r->flags == QUERYLONG_DIR);
		break;
	default:
		err = E_INVALID_FUNCTION;
	}
	return end(r, err);
}

static int __cdecl fs_attrib(struct ioreq *r)
{
	struct vol *v = begin(r);
	struct node *n = NULL;
	struct entry *e = NULL;
	int err = walk(v, r->path, 0, &n), which = (r->flags - SET_ATTRIB_MODIFY) / 2;

	if (err)
		return end(r, err);
	switch (r->flags) {
	case GET_ATTRIBUTES:
		if ((e = zalloc(sizeof(*e)))) {
			node_entry(n, e);
			r->length = e->attr;
			zfree(e);
		} else {
			err = E_NOT_ENOUGH_MEMORY;
		}
		break;
	case SET_ATTRIBUTES:
		err = v->writable ? set_attr(v, r->path, r->length & 0x3F) : E_WRITE_PROTECT;
		break;
	case GET_ATTRIB_COMP_FILESIZE:
		r->pos = ((u32)n->n.f.size + v->vol.bs - 1) & ~(v->vol.bs - 1);
		break;
	case SET_ATTRIB_MODIFY:
	case SET_ATTRIB_ACCESS:
	case SET_ATTRIB_CREATION:
		err = v->writable ? vol_begin(v) : E_WRITE_PROTECT;
		if (!err)
			set_time(n, which, given_time(r, which));
		break;
	case GET_ATTRIB_MODIFY:
	case GET_ATTRIB_ACCESS:
	case GET_ATTRIB_CREATION:
		tell_time(r, n, (r->flags - GET_ATTRIB_MODIFY) / 2);
		break;
	default:
		err = E_INVALID_FUNCTION;
	}
	node_put(n);
	return end(r, err);
}

/* ---- searches ---- */

/* Do the attributes of an entry agree with those asked for (what may be there, and what must)? */
static int attr_match(u32 asked, u32 attr)
{
	if (attr & ~asked & (ATTR_HIDDEN | ATTR_SYSTEM | ATTR_DIR))
		return 0;
	return (((asked & attr << 8) ^ asked) & 0x3F00) == 0;
}

static void put_found(struct find_data *f, const struct entry *e)
{
	memset(f, 0, sizeof(*f));
	f->attr = e->attr;
	f->ctime = e->ctime;
	f->atime = e->atime;
	f->mtime = e->mtime;
	f->size_hi = e->size_hi;
	f->size_lo = e->size;
	memcpy(f->name, e->name, 2 * wlen(e->name));
	memcpy(f->alias, e->alias, sizeof(f->alias));
}

static int find_next(struct vol *v, struct handle *h, struct find_data *out)
{
	struct entry *e = zalloc(sizeof(*e));
	u16 *up = zalloc(258 * sizeof(u16));
	int err = e && up ? 0 : E_NOT_ENOUGH_MEMORY;
	u32 n;

	while (!err) {
		h->last = h->pos;
		err = next_entry(h->node, &h->pos, e);
		if (err)
			break;
		if (!attr_match(h->attr, e->attr))
			continue;
		n = wlen(e->name);
		memset(up, 0, 258 * sizeof(u16));
		UniToUpper(up, e->name, 2 * n);
		if (IFSMgr_MetaMatch(h->pattern, up, MATCH_NT | MATCH_META)) {
			put_found(out, e);
			break;
		}
		if (e->alias[0] == '.')
			continue;
		memset(up, 0, 32);
		memcpy(up, e->alias, 2 * wlen(e->alias));
		for (n = 0; up[n] && up[n] != '.'; n++)
			;
		if (!up[n])
			up[n] = '.';                    /* (what MS-DOS patterns like "*." count on) */
		if (IFSMgr_MetaMatch(h->pattern, up, MATCH_NT | MATCH_META)) {
			put_found(out, e);
			break;
		}
	}
	zfree(e);
	zfree(up);
	return err;
}

static int __cdecl fs_findnext(struct ioreq *r)
{
	struct handle *h = r->fh;
	struct vol *v = begin(r);
	int err;

	if (v->gone)
		return end(r, E_WRONG_DISK);
	if (r->options & FIND_RESTART)
		h->pos = r->pos;
	err = find_next(v, h, r->data);
	r->pos = h->pos;
	return end(r, err);
}

static void find_free(struct handle *h)
{
	struct handle **p;

	if (h->node) {
		for (p = &h->node->handles; *p && *p != h; p = &(*p)->next)
			;
		if (*p)
			*p = h->next;
		node_put(h->node);
	}
	zfree(h->pattern);
	zfree(h->path);
	zfree(h);
}

static int __cdecl fs_findclose(struct ioreq *r)
{
	begin(r);
	find_free(r->fh);
	return end(r, 0);
}

static struct misc_table find_misc = {
	IFS_VERSION, IFS_REVISION, 8, { no, fs_findclose, no, no, no, no, no, fs_enum }
};

static int __cdecl fs_findfirst(struct ioreq *r)
{
	struct vol *v = begin(r);
	const struct path_element *last = last_element(r->path);
	struct handle *h = zalloc(sizeof(*h));
	struct find_data *f = r->data;
	int err = h ? 0 : E_NOT_ENOUGH_MEMORY;

	if (!err) {
		h->find = 1;
		h->pid = r->pid;
		h->user = r->user;
		h->attr = r->length;
		h->pattern = zalloc(last->len + 2);
		h->path = zalloc(path_size(r->path));
		err = h->pattern && h->path ? walk(v, r->path, 1, &h->node) : E_NOT_ENOUGH_MEMORY;
	}
	if (!err) {
		h->next = h->node->handles;
		h->node->handles = h;
		memcpy(h->path, r->path, r->path->total);
		memcpy(h->pattern, last->chars, last->len - 2);
		if ((r->length & 0x3F) == ATTR_LABEL) {
			memset(f, 0, sizeof(*f));
			memcpy(f->name, v->label, sizeof(v->label));
			memcpy(f->alias, v->label, 11 * sizeof(u16));
			f->attr = ATTR_LABEL;
			h->pos = 0x7FFFFFF0;            /* and no more */
			if (!v->label[0])
				err = E_FILE_NOT_FOUND;
		} else {
			err = find_next(v, h, f);
			if (err == E_NO_MORE_FILES)
				err = E_FILE_NOT_FOUND;
		}
	}
	if (err) {
		if (h)
			find_free(h);
		return end(r, err);
	}
	r->fh = h;
	r->pos = h->pos;
	r->a1.hfunc->read = fs_findnext;
	r->a1.hfunc->write = no;
	r->a1.hfunc->misc = &find_misc;
	return end(r, 0);
}

/*
 * The searches of MS-DOS programs: nobody says when they end, and what they
 * remember has room for where in a directory, not for which. The last ones
 * searched are kept here, by a small number.
 */
static struct { struct vol *v; u32 lbn; u16 pref; u8 gen; } searched[64];
static u32 next_slot;

static u32 slot_of(struct node *d)
{
	u32 i;

	for (i = 0; i < 64; i++)
		if (searched[i].v == d->v && searched[i].lbn == d->n.lbn && searched[i].pref == d->n.pref)
			return i;
	i = next_slot++ & 63;
	searched[i].v = d->v;
	searched[i].lbn = d->n.lbn;
	searched[i].pref = d->n.pref;
	searched[i].gen++;
	return i;
}

/* A short name, or a pattern, as directories of MS-DOS have them: 11 characters. */
static void to_fcb(const u16 *s, u32 n, u8 *out)
{
	u32 i, o = 0;

	for (i = 0; i < 11; i++)
		out[i] = ' ';
	if (n && s[0] == '.') {                         /* "." and ".." */
		for (i = 0; i < n && i < 2; i++)
			out[i] = '.';
		return;
	}
	for (i = 0; i < n; i++) {
		if (s[i] == '.') {
			o = 8;
		} else if (s[i] == '*') {
			for (; o < 11 && o != 8; o++)
				out[o] = '?';
			if (o == 8 && i + 1 == n && out[0] != '?')
				break;
		} else if (o < 11) {
			out[o++] = s[i] < 128 ? (u8)s[i] : '_';
		}
	}
}

static int search_next(struct node *d, struct search *s)
{
	struct entry *e = zalloc(sizeof(*e));
	u32 pos = s->pos, i, t;
	u8 name[11];
	int err = e ? 0 : E_NOT_ENOUGH_MEMORY;

	while (!err) {
		err = next_entry(d, &pos, e);
		if (err)
			break;
		if (!attr_match(s->attr, e->attr))
			continue;
		to_fcb(e->alias, wlen(e->alias), name);
		for (i = 0; i < 11 && (s->pattern[i] == '?' || s->pattern[i] == name[i]); i++)
			;
		if (i < 11)
			continue;
		s->pos = pos;
		s->fattr = (u8)e->attr;
		t = dos_time(e->mtime);
		s->time = (u16)t;
		s->date = (u16)(t >> 16);
		s->size = e->size_hi ? 0xFFFFFFFF : e->size;
		for (i = 0; i < 12 && e->alias[i]; i++)
			s->name[i] = (char)e->alias[i];
		s->name[i] = 0;
		break;
	}
	zfree(e);
	return err;
}

static int __cdecl fs_search(struct ioreq *r)
{
	struct vol *v = begin(r);
	struct search *s = r->data;
	struct node *d = NULL;
	const struct path_element *last;
	u32 i;
	int err;

	if (!r->flags) {                                /* the first */
		last = last_element(r->path);
		err = walk(v, r->path, 1, &d);
		if (err)
			return end(r, err);
		to_fcb(last->chars, (last->len - 2) / 2, s->pattern);
		s->attr = (u8)r->length;
		s->pos = 0;
		i = slot_of(d);
		s->net[0] = (u8)i;
		s->net[1] = searched[i].gen;
		if ((r->length & 0x3F) == ATTR_LABEL) {
			err = v->label[0] ? 0 : E_NO_MORE_FILES;
			for (i = 0; i < 11 && v->label[i]; i++)
				s->name[i] = v->label[i] < 128 ? (char)v->label[i] : '_';
			s->name[i] = 0;
			s->fattr = ATTR_LABEL;
			s->size = 0;
			s->time = 0;
			s->date = 0x21;
			s->pos = 0x7FFFFFF0;
			node_put(d);
			return end(r, err);
		}
	} else {
		i = s->net[0] & 63;
		if (searched[i].v != v || searched[i].gen != s->net[1])
			return end(r, E_NO_MORE_FILES);
		err = node_get(v, searched[i].pref, searched[i].lbn, &d);
		if (err)
			return end(r, E_NO_MORE_FILES);
	}
	err = search_next(d, s);
	r->a2.ul = 0;                                   /* (its first cluster: none) */
	node_put(d);
	return end(r, err);
}

/* ---- the volume ---- */

static int __cdecl fs_flush(struct ioreq *r)
{
	struct vol *v = begin(r);
	int err = v->gone ? E_WRONG_DISK : vol_sync(v, 1);

	if (!err && (r->options & (VOL_DISCARD | VOL_REMOUNT))) {
		nodes_purge(v, 0);
		cache_drop(v);
	}
	return end(r, err);
}

static int __cdecl fs_diskinfo(struct ioreq *r)
{
	struct vol *v = begin(r);
	u64 total = v->total_blocks, free = v->free_blocks;
	u32 per = 1, i, limit = r->flags & GDF_EXTENDED ? 0x7FFFFFFF : 65525;

	if (v->writable)
		free = vol_free_blocks(v);
	while (total > limit && per * v->vol.bs < 32768) {
		total >>= 1;
		free >>= 1;
		per *= 2;
	}
	r->length = v->vol.bs;
	r->options = (u16)per;
	r->pos = total > limit ? limit : (u32)total;
	r->a2.ul = free > limit ? limit : (u32)free;
	r->data = NULL;
	return end(r, 0);
}

static int __cdecl fs_query(struct ioreq *r)
{
	struct vol *v = begin(r);
	static const char name[] = "UDF";

	if (r->options != 2)
		return end(r, E_INVALID_FUNCTION);
	if (r->data && r->length >= sizeof(name))
		memcpy(r->data, name, sizeof(name));
	r->length = 260u << 16 | 255;
	r->options = 0x0002 | 0x0004 | 0x4000;          /* case preserved, Unicode, long names */
	r->pos = v->vol.bs;
	return end(r, 0);
}

static int __cdecl fs_disconnect(struct ioreq *r)
{
	struct vol *v = begin(r);

	trace("udf26: drive %u: disconnected, %u\n", v->drive, r->flags);
	if (!v->gone && v->writable)
		vol_sync(v, 1);
	return end(r, 0);
}

struct client {                                 /* the registers of who asks */
	u32 edi, esi, ebp, r0, ebx, edx, ecx, eax;
};

#pragma pack(push, 1)
struct media_id {
	u16 level;
	u32 serial;
	u8 label[11];
	u8 type[8];
};
#pragma pack(pop)

/* Only what we know ourselves: the label and serial number, for GetVolumeInformation. */
static int __cdecl fs_ioctl(struct ioreq *r)
{
	struct vol *v = begin(r);
	struct client *c = (struct client *)r->a2.ul;
	struct media_id *m;
	u32 i;

	trace("udf26: ioctl %x, %x %x\n", r->flags, c->eax & 0xFFFF, c->ecx & 0xFFFF);
	if ((c->eax & 0xFF) == 0x0D && (c->ecx & 0xFF) == 0x66) {
		m = r->options & 1 ? r->data : client_ds_dx(c);
		m->level = 0;
		m->serial = v->serial;
		for (i = 0; i < 11; i++)
			m->label[i] = v->label[i] ? (v->label[i] < 128 ? (u8)v->label[i] : '_') : ' ';
		memcpy(m->type, "UDF     ", 8);
		c->eax &= 0xFFFF0000;
		return end(r, 0);
	}
	if ((c->eax & 0xFF) == 0x08) {                  /* removable? 0 */
		c->eax = (c->eax & 0xFFFF0000) | !(v->vrp->demand & VRP_REMOVABLE);
		return end(r, 0);
	}
	if ((c->eax & 0xFF) == 0x09) {                  /* of the network? no */
		c->edx &= 0xFFFF0000;
		return end(r, 0);
	}
	/* to be taken out, or unlocked: what is not on the disc yet goes now (a write-once disc: its session) */
	if ((c->eax & 0xFF) == 0x0D && ((c->ecx & 0xFF) == 0x49 || (c->ecx & 0xFF) == 0x48) && v->open && !v->gone)
		vol_sync(v, 1);
	leave();
	return fail(r, dev_ioctl(v, r));
}

static int __cdecl fs_dasd(struct ioreq *r)
{
	struct vol *v = begin(r);
	int err = E_INVALID_FUNCTION;

	if (r->flags == 2) {                            /* a program takes or leaves the volume for itself */
		trace("udf26: drive %u: cache state %x\n", v->drive, r->options);
		if (r->options & (1 | 4)) {
			err = vol_sync(v, 1);
			v->wthrough = 1;
			nodes_purge(v, 0);
			cache_drop(v);
		} else if (r->options & (2 | 8)) {
			v->wthrough = 0;
			err = 0;
		} else {
			err = 0;
		}
	}
	return end(r, err);
}

struct vol_table vol_funcs = {
	IFS_VERSION, IFS_REVISION, 15, {
		fs_delete, fs_dir, fs_attrib, fs_flush, fs_diskinfo, fs_open, fs_rename, fs_search, fs_query, fs_disconnect,
		no, fs_ioctl, no, fs_findfirst, fs_dasd
	}
};
