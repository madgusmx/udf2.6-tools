/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * write.c - changes. Everything goes to the cache; the volume is marked open
 * on the disc before the first one, and closed again, all written, after a
 * few seconds without any: a disk taken out while idle is as clean as after
 * shutting down.
 */
#include "udf26w9x.h"

static void now(s64 *sec, long *ns)
{
	u64 t = IFSMgr_Get_NetTime();

	*sec = (s64)(u32)t;
	*ns = (long)((u32)(t >> 32) * 1000000u);
}

static void touch(struct node *n)
{
	now(&n->n.mtime, &n->n.mtime_ns);
	n->dirty = 1;
}

void set_time(struct node *n, int which, s64 t)
{
	s32 rem;
	s64 sec;

	if (!t)
		return;
	sec = u26_sdivmod(t - 116444736000000000i64, 10000000, &rem);
	if (rem < 0) {
		rem += 10000000;
		sec--;
	}
	rem *= 100;
	switch (which) {
	case 0:
		n->n.mtime = sec;
		n->n.mtime_ns = rem;
		break;
	case 1:
		n->n.atime = sec;
		n->n.atime_ns = rem;
		break;
	default:
		n->n.ctime = sec;
		n->n.ctime_ns = rem;
	}
	n->dirty = 1;
}

/* ---- the volume ---- */

/* Does the metadata mirror file lie elsewhere (a separate copy)? */
static int mirror_is_copy(struct vol *v, struct u26_pmap *pm)
{
	u32 n = 0, max = v->vol.bs / 8, i;
	struct u26_ext *m;
	int copy = 1;
	u8 *b;

	if (pm->mirror_file == pm->meta_file)
		return 0;
	b = block_get(v, (u64)v->vol.pmaps[pm->phys].start + pm->mirror_file);
	m = zalloc(max * sizeof(*m));
	if (b && m && !u26_meta_extents(b, v->vol.bs, pm->mirror_file, m, max, &n) && n == pm->nmeta) {
		copy = 0;
		for (i = 0; i < n; i++)
			if (m[i].lbn != pm->meta[i].lbn || m[i].len != pm->meta[i].len)
				copy = 1;
	}
	zfree(m);
	return copy;
}

/*
 * A write-once disc (with a VAT): kernel/core's append mode. Every change is
 * written after what is recorded; at each sync a new VAT goes at the end.
 */
static int start_write_once(struct vol *v)
{
	u32 ratio = v->vol.bits - v->sbits;
	int i, virt = -1, err;

	for (i = 0; i < v->vol.npmaps; i++)
		if (v->vol.pmaps[i].kind == U26_PM_VIRT)
			virt = i;
	if (virt < 0 || !v->vat_blk) {
		pkt_end(v);
		return -U26_EROFS;
	}
	v->fe_pref = (u16)virt;
	err = u26_rw_setup_app(&v->rw, &v->vol, &v->io, v->vat_blk, v->end >> ratio, v->plen >> ratio, v->wo_skew >> ratio,
			       v->wo_gap >> ratio);
	if (err) {
		u26_rw_release(&v->rw, &v->io);
		memset(&v->rw, 0, sizeof(v->rw));
		pkt_end(v);
		trace("udf26: write-once: read-only: %d\n", err);
		return err;
	}
	if ((u64)(v->wo_top >> ratio) > v->blocks)
		v->blocks = v->wo_top >> ratio;         /* the whole track, not only what is recorded */
	v->total_blocks = v->blocks;
	v->writable = 1;
	trace("udf26: write-once: appended from %u\n", v->end >> ratio);
	return 0;
}

/* Free blocks of a writable volume. Write-once: what is left of the track, less room for one more VAT. */
u64 vol_free_blocks(struct vol *v)
{
	struct u26_app *a = v->rw.app;
	u64 at, keep, n = 0;
	int i;

	if (!a) {
		for (i = 0; i < v->vol.npmaps; i++)
			if (v->rw.bm[i].loaded)
				n += v->rw.bm[i].bm.nfree;
		return n;
	}
	at = (u64)v->vol.pmaps[a->phys].start + a->nwa;
	keep = ((a->hdrlen + 4ULL * v->vol.pmaps[a->virt].nvat) >> v->vol.bits) + 2 + 2 * a->unit + a->gap;
	return v->blocks > at + keep ? v->blocks - at - keep : 0;
}

/* At mount: can it be written? What that needs, loaded. */
int start_writing(struct vol *v)
{
	int i, err;

	for (i = v->vol.npmaps - 1; i >= 0; i--)
		if (v->vol.pmaps[i].kind == U26_PM_PHYS)
			v->data_pref = v->fe_pref = (u16)i;
	for (i = 0; i < v->vol.npmaps; i++)
		if (v->vol.pmaps[i].kind == U26_PM_META) {
			v->fe_pref = (u16)i;
			v->vol.pmaps[i].dup = mirror_is_copy(v, &v->vol.pmaps[i]);
		}
	if (v->sector == 512 ? v->vrp->event & VRP_EV_WRITE_PROTECTED : pkt_start(v))
		return -U26_EROFS;
	if (v->wo_rw)
		return start_write_once(v);
	err = u26_rw_setup(&v->rw, &v->vol, &v->io);
	if (err) {
		pkt_end(v);
		trace("udf26: read-only: %d%s\n", err, err == -U26_EUCLEAN ? " (it was not closed)" : "");
		return err;
	}
	v->writable = 1;
	return 0;
}

static struct ifs_event tick;
static int ticking;

static void __cdecl on_tick(struct ifs_event *e, struct ioreq *r)
{
	ticking = 0;
	flusher();
}

static void schedule(void)
{
	if (ticking)
		return;
	ticking = 1;
	memset(&tick, 0, sizeof(tick));
	tick.func = on_tick;
	tick.flags = EVENT_NOT_NESTED | EVENT_NOT_CRIT;
	IFSMgr_SchedEvent(&tick, 1000);
}

/* Before any change: the volume is marked open, on the disc. */
int vol_begin(struct vol *v)
{
	long ns;
	s64 sec;
	int err;

	if (v->gone)
		return E_WRONG_DISK;
	if (!v->writable)
		return E_WRITE_PROTECT;
	v->last = ms_now();
	v->changed = 1;
	if (v->open)
		return 0;
	now(&sec, &ns);
	pkt_hold(v, 1);
	err = 0;
	if (!v->rw.app) {                               /* (write-once: nothing is marked; the next commit records it all) */
		err = dos_error(v, u26_rw_sync(&v->rw, &v->vol, &v->io, 0, sec, ns));
		if (!err)
			err = cache_flush(v);
	}
	if (!err) {
		v->open = 1;
		v->synced = v->last;
		schedule();
	}
	return err;
}

/* What changed, to the disc; close: and marked closed. */
int vol_sync(struct vol *v, int close)
{
	struct node *n;
	int err = 0, one;
	long ns;
	s64 sec;

	if (v->gone || !v->writable || (!v->open && !v->changed))
		return 0;
	v->changed = 0;
	for (n = v->nodes; n; n = n->next)
		if (n->dirty && !n->unlinked && (one = node_store(n)))
			err = one;
	now(&sec, &ns);
	one = cache_flush(v);                           /* everything before the mark that says all is well */
	if (!one)
		one = dos_error(v, u26_rw_sync(&v->rw, &v->vol, &v->io, close && !err, sec, ns));
	v->committing = 1;                              /* (write-once: now all of it goes) */
	if (!one)
		one = cache_flush(v);
	v->committing = 0;
	if (!one)
		one = pkt_commit(v);                    /* (write-once: recorded, and where it goes on) */
	if (one)
		err = one;
	v->open = !(close && !err);
	v->synced = ms_now();
	if (!v->open) {
		pkt_finish(v);
		pkt_hold(v, 0);
	}
	trace("udf26: synced%s: %d\n", v->open ? "" : ", closed", err);
	return err;
}

/* A program has a file of it open. */
int vol_in_use(struct vol *v)
{
	struct node *n;

	for (n = v->nodes; n; n = n->next)
		if (n->handles)
			return 1;
	return 0;
}

/*
 * A write-once disc goes on to its next session only when it rests: 30 s
 * without changes and no file open (and when it is taken out, locked, or
 * Windows shuts down). Each session costs room (its VAT; on a DVD-R, 16
 * sectors more), and once one is recorded Windows 9x takes the drive for
 * another disc and mounts it again, which some of its parts do not survive
 * (Windows 98 faults at an MS-DOS rename right after). PowerSafe = 1 in the
 * registry: as on other discs (a few seconds after the last change, and when
 * a program ends), and a power cut loses less.
 */
int wo_rests(struct vol *v)
{
	return v->wo_rw && !v->power_safe;
}

/* Every second while something is open: changes reach the disc by themselves. */
void flusher(void)
{
	struct vol *v;
	int more = 0;

	/* Not while a read or a write is between two of its pieces either: it may have
	 * this event run while it locks the next piece of the program's memory, and a
	 * request to the disk from here then never ends (Windows ME stops whole). */
	if (transferring || !try_enter()) {             /* this very thread may be waiting for the disk below us */
		schedule();
		return;
	}
	for (v = vols; v; v = v->next) {
		u32 t = ms_now();
		if (v->gone || !v->open)
			continue;
		if (wo_rests(v)) {
			if (t - v->last > 30000u && !vol_in_use(v))
				vol_sync(v, 1);
		} else if (t - v->last > (v->plen ? 6000u : 3000u))
			vol_sync(v, 1);
		else if (t - v->synced > (v->plen ? 30000u : 10000u) && t - v->last > 1000u)
			vol_sync(v, 0);         /* not while a program writes: its writes do it (the cache's limit) */
		if (v->open)
			more = 1;
	}
	leave();
	if (more)
		schedule();
}

/* ---- a file's blocks ---- */

/* Room for more extents. */
static int ext_room(struct node *n, u32 more)
{
	struct u26_file *u = &n->n.f;
	struct u26_ext *e;
	u32 cap;

	if (u->n + more <= u->cap)
		return 0;
	cap = 2 * u->cap + more;
	e = zalloc(cap * sizeof(*e));
	if (!e)
		return -U26_ENOMEM;
	memcpy(e, u->ext, u->n * sizeof(*e));
	zfree(u->ext);
	u->ext = e;
	u->cap = cap;
	return 0;
}

static u32 covered(const struct u26_file *u)
{
	u32 i, n = 0;

	for (i = 0; i < u->n; i++)
		n += u->ext[i].len;
	return n;
}

/* The entry, to the cache; a file's blocks agree with its size first, however it was written. */
int node_store(struct node *n)
{
	struct vol *v = n->v;
	struct u26_file *u = &n->n.f;
	int err = 0;

	if (n->unlinked)
		return 0;
	if (!n->dir && n->prepared && covered(u) != ((u32)u->size + v->vol.bs - 1) >> v->vol.bits) {
		err = ext_room(n, 2);
		if (!err)
			err = u26_file_truncate(u, &v->rw.sp, v->vol.bs, u->size);
	}
	if (!err)
		err = u26_node_store(&v->vol, &v->io, &n->n, v->scratch, 0);
	if (!err)
		n->dirty = 0;
	else
		trace("udf26: cannot store entry %u: %d\n", n->n.lbn, err);
	return dos_error(v, err);
}

/* What follows the end of the file in its last block becomes zeros. */
static int zero_tail(struct node *n)
{
	struct vol *v = n->v;
	u32 size = (u32)n->n.f.size, in = size & (v->vol.bs - 1);
	struct u26_ext m;
	u64 blk;
	u8 *b;
	int err;

	if (!in || n->n.inicb || !u26_file_map(&n->n.f, size >> v->vol.bits, &m) || m.type != U26_EXT_RECORDED)
		return 0;
	err = u26_wmap(&v->vol, m.pref, m.lbn, &blk);
	if (err == -U26_EROFS)
		return E_WRITE_PROTECT;                 /* write-once: recorded in an earlier session */
	if (err)
		return 0;
	b = block_put(v, blk, 0);
	if (!b)
		return v->err ? v->err : E_WRITE_FAULT;
	memset(b + in, 0, v->vol.bs - in);
	return 0;
}

/*
 * A file about to be written: its contents out of its entry, into blocks of
 * its own; space set aside but never written becomes a hole.
 */
static int prepare_write(struct node *n)
{
	struct vol *v = n->v;
	struct u26_file *u = &n->n.f;
	u32 lbn, got, i;
	int err = 0;
	u64 blk;
	u8 *b;

	if (n->prepared || n->dir)
		return 0;
	if (n->n.inicb) {
		u->n = 0;
		if (u->size) {
			err = ext_room(n, 4);
			if (!err)
				err = u26_file_alloc(u, &v->rw.sp, v->vol.bs, 0, 1, &lbn, &got);
			if (!err)
				err = u26_wmap(&v->vol, u->dpref, lbn, &blk);
			if (!err && !(b = block_put(v, blk, 1)))
				err = -U26_EIO;
			if (err)
				return dos_error(v, err);
			memset(b, 0, v->vol.bs);
			memcpy(b, n->n.idata, (u32)u->size);
		}
		n->n.inicb = 0;
		n->dirty = 1;
	}
	for (i = 0; i < u->n; i++)
		if (u->ext[i].type == U26_EXT_ALLOCATED) {
			u26_space_free(&v->rw.sp, u->ext[i].pref, u->ext[i].lbn, u->ext[i].len);
			u->ext[i].type = U26_EXT_UNALLOCATED;
			u->ext[i].lbn = 0;
			n->dirty = 1;
		}
	n->prepared = 1;
	return 0;
}

int set_size(struct node *n, u32 size)
{
	struct vol *v = n->v;
	struct u26_file *u = &n->n.f;
	int err = vol_begin(v);

	if (!err)
		err = prepare_write(n);
	if (err || size == (u32)u->size)
		return err;
	if (size > (u32)u->size) {
		if ((size - (u32)u->size) >> v->vol.bits > vol_free_blocks(v))
			return E_DISK_FULL;
		err = zero_tail(n);
		if (err)
			return err;
	}
	err = ext_room(n, 2);
	if (!err)
		err = u26_file_truncate(u, &v->rw.sp, v->vol.bs, size);
	if (!err) {
		u->size = size;
		touch(n);
	}
	return dos_error(v, err);
}

/* len bytes at pos; *done: how many went. */
int write_data(struct node *n, u32 pos, const u8 *data, u32 len, u32 *done)
{
	struct vol *v = n->v;
	struct u26_file *u = &n->n.f;
	u32 bs = v->vol.bs, fresh = 0, fresh_end = 0;
	int err = vol_begin(v);

	*done = 0;
	if (!err)
		err = prepare_write(n);
	if (!err && pos > (u32)u->size)
		err = zero_tail(n);
	if (err)
		return err;
	while (len) {
		u32 fb = pos >> v->vol.bits, in = pos & (bs - 1), k = bs - in, lbn, got;
		struct u26_ext m;
		int is_new;
		u64 blk;
		u8 *b;

		if (k > len)
			k = len;
		if (!u26_file_map(u, fb, &m) || m.type != U26_EXT_RECORDED) {
			err = ext_room(n, 6);
			got = n->n.naed;
			if (!err)
				err = u26_node_reserve(&v->vol, &v->io, &n->n, 6);
			if (n->n.naed != got)
				n->dirty = 1;
			if (!err)
				err = u26_file_alloc(u, &v->rw.sp, bs, fb, ((pos + len - 1) >> v->vol.bits) - fb + 1, &lbn, &got);
			if (err)
				break;
			fresh = fb;
			fresh_end = fb + got;
			m.lbn = lbn;
			m.pref = u->dpref;
		}
		err = u26_wmap(&v->vol, m.pref, m.lbn, &blk);   /* (write-once: -EROFS for a recorded block) */
		if (err)
			break;
		is_new = fb >= fresh && fb < fresh_end;
		b = block_put(v, blk, is_new || k == bs);
		if (!b) {
			err = -U26_EIO;
			break;
		}
		if (is_new && k < bs)
			memset(b, 0, bs);
		memcpy(b + in, data, k);
		data += k;
		pos += k;
		len -= k;
		*done += k;
		if (pos > (u32)u->size)
			u->size = pos;
	}
	if (*done)
		touch(n);
	return dos_error(v, err);
}

/* ---- names ---- */

/* A name as the disc keeps it: its length, or 0 if it cannot be one. */
static u32 to_cs0(const u16 *name, u8 *out)
{
	u32 n = wlen(name), i;
	int wide = 0;

	for (i = 0; i < n; i++) {
		u16 c = name[i];
		if (c < 32 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' ||
		    c == '\\' || c == '|')
			return 0;
		if (c > 255)
			wide = 1;
	}
	if (!n || 1 + (wide ? 2 * n : n) > 255)
		return 0;
	out[0] = wide ? 16 : 8;
	for (i = 0; i < n; i++)
		if (wide) {
			out[1 + 2 * i] = (u8)(name[i] >> 8);
			out[2 + 2 * i] = (u8)name[i];
		} else {
			out[1 + i] = (u8)name[i];
		}
	return 1 + (wide ? 2 * n : n);
}

/* The last name of p, for the disc: as given (IFSMgr keeps the case apart from the path). */
static u32 last_name(const struct parsed_path *p, const u16 *given, u8 *out)
{
	const struct path_element *e = last_element(p);
	u32 n = (e->len - 2) / 2;
	u16 *w;

	if (given && (u32)given != 0xFFFFFBBB && same_name(given, wlen(given), e->chars, n))
		return to_cs0(given, out);
	if (n > 255 || !(w = zalloc(2 * n + 2)))
		return 0;
	memcpy(w, e->chars, 2 * n);
	n = to_cs0(w, out);
	zfree(w);
	return n;
}

static int dir_add(struct node *d, const u8 *cs, u32 len, u8 chars, struct node *n)
{
	struct vol *v = d->v;
	u32 bs = v->vol.bs, cap;
	int err = dir_data(d);
	u8 *p;

	if (err)
		return err;
	cap = (((u32)d->n.f.size + u26_fid_len(len) + bs - 1) & ~(bs - 1)) + bs;
	if (cap > d->cap) {
		cap += cap / 4 & ~(bs - 1);
		p = zalloc(cap);
		if (!p)
			return E_NOT_ENOUGH_MEMORY;
		memcpy(p, d->data, (u32)d->n.f.size);
		zfree(d->data);
		d->data = p;
		d->cap = cap;
	}
	if ((err = ext_room(d, 6)))
		return dos_error(v, err);
	touch(d);
	err = u26_dir_insert(&v->vol, &v->io, &v->rw.sp, &d->n, d->data, d->cap, cs, (u8)len, chars, n->n.lbn, n->n.pref,
			     (u32)n->n.unique, v->scratch);
	if (err) {
		trace("udf26: cannot add an entry: %d\n", err);
		dir_forget(d);
	} else {
		d->dirty = 0;
	}
	return dos_error(v, err);
}

static int dir_del(struct node *d, u32 off)
{
	struct vol *v = d->v;
	int err;

	touch(d);
	err = u26_dir_remove(&v->vol, &v->io, &d->n, d->data, d->cap, off, v->scratch);
	if (err)
		dir_forget(d);
	return dos_error(v, err);
}

/* A new file or directory at p, whose last name does not exist. */
int make_file(struct vol *v, const struct parsed_path *p, const u16 *name, int dir, u32 attr, struct node **out)
{
	u8 *cs = zalloc(256);
	struct node *d, *f = NULL;
	struct u26_node *n;
	u32 len, lbn, got;
	int err, hidden = (attr & ATTR_HIDDEN) != 0;

	if (!cs)
		return E_NOT_ENOUGH_MEMORY;
	len = last_name(p, name, cs);
	err = len ? walk(v, p, 1, &d) : E_INVALID_NAME;
	if (err) {
		zfree(cs);
		return err;
	}
	err = d->unlinked ? E_PATH_NOT_FOUND : vol_begin(v);
	if (!err && !(f = zalloc(sizeof(*f))))
		err = E_NOT_ENOUGH_MEMORY;
	if (err)
		goto out;
	n = &f->n;
	f->v = v;
	f->refs = 1;
	f->unlinked = 1;                                /* until it has a name */
	f->dir = (u8)dir;
	n->idata = zalloc(v->vol.bs);
	n->f.ext = zalloc(8 * sizeof(*n->f.ext));
	if (!n->idata || !n->f.ext) {
		err = E_NOT_ENOUGH_MEMORY;
		goto out;
	}
	n->f.cap = 8;
	err = dos_error(v, u26_space_alloc(&v->rw.sp, v->fe_pref, d->n.lbn, 1, &lbn, &got));
	if (err)
		goto out;
	n->pref = v->fe_pref;
	n->lbn = lbn;
	n->efe = d->n.efe;
	n->tagver = d->n.tagver;
	n->ftype = dir ? U26_FT_DIR : U26_FT_FILE;
	n->unique = u26_rw_unique(&v->rw);
	n->parent_lbn = d->n.lbn;
	n->parent_pref = d->n.pref;
	n->f.goal = lbn;
	n->f.dpref = dir ? n->pref : v->data_pref;
	n->sp = &v->rw.sp;
	n->links = 1;
	n->uid = n->gid = 0xFFFFFFFF;
	u26_mode_to_perms((dir ? 0777 : 0666) & (!dir && (attr & ATTR_READONLY) ? ~0222 : ~0), &n->perms, &n->icbflags);
	now(&n->mtime, &n->mtime_ns);
	n->atime = n->ctime = n->mtime;
	n->atime_ns = n->ctime_ns = n->mtime_ns;
	if (dir) {
		n->inicb = 1;                           /* contents: the parent entry */
		n->f.size = u26_put_fid(n->idata, n->tagver, lbn, U26_FIDC_DIRECTORY | U26_FIDC_PARENT, NULL, 0, d->n.lbn,
					d->n.pref, (u32)d->n.unique, v->vol.bs);
	}
	f->prepared = 1;
	f->hidden = (u8)hidden;
	err = dos_error(v, u26_node_store(&v->vol, &v->io, n, v->scratch, 1));
	if (!err)
		err = dir_add(d, cs, len, (u8)((dir ? U26_FIDC_DIRECTORY : 0) | (hidden ? U26_FIDC_HIDDEN : 0)), f);
	if (err) {
		u26_space_free(&v->rw.sp, v->fe_pref, lbn, 1);
		goto out;
	}
	f->unlinked = 0;
	f->next = v->nodes;
	v->nodes = f;
	if (dir) {
		v->rw.lv.ndirs++;
		d->n.links++;
		node_store(d);
	} else {
		v->rw.lv.nfiles++;
	}
	*out = f;
	f = NULL;
out:
	if (f)
		node_put(f);
	node_put(d);
	zfree(cs);
	return err;
}

static int has_handles(const struct node *n)
{
	const struct handle *h;

	for (h = n->handles; h; h = h->next)
		if (!h->find)
			return 1;
	return 0;
}

/* May it be deleted (or replaced)? */
static int may_delete(struct node *n)
{
	struct entry *e;
	int err;

	if (n->n.lbn == n->v->root_lbn && n->n.pref == n->v->root_pref)
		return E_ACCESS_DENIED;
	if (n->dir) {
		err = dir_data(n);
		return err ? err : u26_dir_empty(n->data, (u32)n->n.f.size) ? 0 : E_ACCESS_DENIED;
	}
	if (has_handles(n))
		return E_SHARING_VIOLATION;
	if (!(e = zalloc(sizeof(*e))))
		return E_NOT_ENOUGH_MEMORY;
	node_entry(n, e);
	err = e->attr & ATTR_READONLY ? E_ACCESS_DENIED : 0;
	zfree(e);
	return err;
}

/* One name less for n; without any, its blocks go back. */
static void drop_link(struct node *n)
{
	struct vol *v = n->v;
	struct u26_file *u = &n->n.f;
	u32 i;
	u64 blk;

	if (!n->dir && n->n.links > 1) {
		n->n.links--;
		now(&n->n.ctime, &n->n.ctime_ns);
		n->dirty = 1;
		return;
	}
	for (i = 0; !n->n.inicb && i < u->n; i++)       /* what is still to be written is dropped */
		if (u->ext[i].type == U26_EXT_RECORDED && v->vol.pmaps[u->ext[i].pref].kind == U26_PM_PHYS &&
		    !u26_map(&v->vol, u->ext[i].pref, u->ext[i].lbn, &blk))
			cache_forget(v, blk, u->ext[i].len);
	u26_node_free_space(&n->n, v->vol.bs);
	n->unlinked = 1;
	n->dirty = 0;
	dir_forget(n);
	u->n = 0;
	u->size = 0;
	if (n->dir && v->rw.lv.ndirs)
		v->rw.lv.ndirs--;
	if (!n->dir && v->rw.lv.nfiles)
		v->rw.lv.nfiles--;
}

/* The entry e, at off of d, goes away, and what it names if that was its last. t: what it names, in use. */
static int remove_entry(struct node *d, u32 off, struct node *t)
{
	int err = dir_del(d, off);

	if (err)
		return err;
	if (t->dir && d->n.links > 1)
		d->n.links--;
	err = node_store(d);
	drop_link(t);
	return err;
}

/* What p names: its directory, its entry there and itself. Those found are in use, errors or not. */
static int locate(struct vol *v, const struct parsed_path *p, struct node **d, struct u26_fid *e, u32 *off,
		  struct node **n)
{
	const struct path_element *last = last_element(p);
	int err = last->len > 2 ? walk(v, p, 1, d) : E_ACCESS_DENIED;

	if (!err)
		err = dir_find(*d, last->chars, (last->len - 2) / 2, e, off);
	if (!err)
		err = node_get(v, e->pref, e->lbn, n);
	if (!err)
		(*n)->hidden = (e->chars & U26_FIDC_HIDDEN) != 0;
	return err;
}

int delete_file(struct vol *v, const struct parsed_path *p, int dir)
{
	struct node *d = NULL, *t = NULL;
	struct u26_fid e;
	u32 off;
	int err = locate(v, p, &d, &e, &off, &t);

	if (dir && err == E_FILE_NOT_FOUND)
		err = E_PATH_NOT_FOUND;
	if (!err && dir != t->dir)
		err = dir ? E_PATH_NOT_FOUND : E_ACCESS_DENIED;
	if (!err)
		err = may_delete(t);
	if (!err)
		err = vol_begin(v);
	if (!err)
		err = remove_entry(d, off, t);
	if (t)
		node_put(t);
	if (d)
		node_put(d);
	return err;
}

/* Is d, or one it is in, n? (no directory goes into itself) */
static int is_below(struct node *d, struct node *n)
{
	struct vol *v = d->v;
	u32 lbn = d->n.lbn, i, o, l;
	u16 pref = d->n.pref;
	int err = 0, found = 0;

	for (i = 0; i < 128 && !err; i++) {
		struct node *k;
		struct u26_fid f;
		if (lbn == n->n.lbn && pref == n->n.pref)
			return 1;
		if (lbn == v->root_lbn && pref == v->root_pref)
			return 0;
		err = node_get(v, pref, lbn, &k);
		if (err)
			break;
		err = dir_data(k);
		for (found = 0, o = 0; !err && !found && (l = u26_fid(k->data, o, (u32)k->n.f.size, &f)); o += l)
			if (f.chars & U26_FIDC_PARENT) {
				lbn = f.lbn;
				pref = f.pref;
				found = 1;
			}
		node_put(k);
		if (!found)
			break;
	}
	return 1;                                       /* cannot tell: do not touch it */
}

int rename_file(struct vol *v, const struct parsed_path *from, const struct parsed_path *to, const u16 *name)
{
	const struct path_element *last = last_element(to);
	struct node *od = NULL, *nd = NULL, *n = NULL;
	struct u26_fid e, te;
	u32 off, toff, len = 0;
	int err, same = 0;
	u8 chars, *cs = zalloc(256);

	if (!cs)
		return E_NOT_ENOUGH_MEMORY;
	err = locate(v, from, &od, &e, &off, &n);
	if (err)
		goto out;
	chars = (u8)(e.chars & (U26_FIDC_HIDDEN | U26_FIDC_DIRECTORY));
	len = last_name(to, name, cs);
	err = !len ? E_INVALID_NAME : has_handles(n) ? E_SHARING_VIOLATION : walk(v, to, 1, &nd);
	if (err)
		goto out;
	err = dir_find(nd, last->chars, (last->len - 2) / 2, &te, &toff);
	if (!err) {
		same = nd == od && toff == off;
		if (!same)
			err = E_ACCESS_DENIED;          /* (as MS-DOS says it exists) */
	} else if (err == E_FILE_NOT_FOUND) {
		err = 0;
	}
	if (!err && n->dir && nd != od && is_below(nd, n))
		err = E_ACCESS_DENIED;
	if (!err)
		err = vol_begin(v);
	if (!err && same)                               /* only its case changes, or the form of its name */
		err = dir_del(od, off);
	if (!err)
		err = dir_add(nd, cs, len, chars, n);
	if (!err && !same && !(err = dir_data(od)))
		err = dir_del(od, off);
	if (!err && n->dir && od != nd) {
		err = dir_data(n);                      /* its parent entry names the new one */
		if (!err)
			err = dos_error(v, u26_dir_set_parent(&v->vol, &v->io, &n->n, n->data, n->cap, nd->n.lbn, nd->n.pref,
							      (u32)nd->n.unique, v->scratch));
		if (od->n.links > 1)
			od->n.links--;
		nd->n.links++;
	}
	if (!err) {
		node_store(od);
		if (nd != od)
			node_store(nd);
		now(&n->n.ctime, &n->n.ctime_ns);
		n->dirty = 1;
	}
out:
	if (n)
		node_put(n);
	if (nd)
		node_put(nd);
	if (od)
		node_put(od);
	zfree(cs);
	return err;
}

int set_attr(struct vol *v, const struct parsed_path *p, u32 attr)
{
	struct node *d = NULL, *t = NULL;
	struct u26_fid e;
	u32 off, len;
	u8 *cs = NULL, chars;
	int err = locate(v, p, &d, &e, &off, &t), hidden = (attr & ATTR_HIDDEN) != 0;

	if (!err)
		err = vol_begin(v);
	if (!err && !t->dir) {
		if (attr & ATTR_READONLY)
			t->n.perms &= ~(0x0002u | 0x0040 | 0x0800);
		else if (!(t->n.perms & (0x0002 | 0x0040 | 0x0800)))
			t->n.perms |= 0x0002 | 0x0040 | 0x0800;
		t->dirty = 1;
	}
	if (!err && hidden != t->hidden) {              /* the entry again, with other characteristics */
		len = e.name_len;
		if (!(cs = zalloc(256)))
			err = E_NOT_ENOUGH_MEMORY;
		if (!err) {
			memcpy(cs, e.name, len);
			chars = (u8)((e.chars & ~U26_FIDC_HIDDEN) | (hidden ? U26_FIDC_HIDDEN : 0));
			err = dir_del(d, off);
			if (!err)
				err = dir_add(d, cs, len, chars, t);
			if (!err)
				t->hidden = (u8)hidden;
		}
		zfree(cs);
	}
	if (t)
		node_put(t);
	if (d)
		node_put(d);
	return err;
}
