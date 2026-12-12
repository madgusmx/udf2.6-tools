/* SPDX-License-Identifier: GPL-2.0-or-later */
/* file.c - files and directories in use, names, paths, listings. v->res is held, exclusive, in all of it. */
#include "udf26nt.h"

#define IDLE_DIRS 64                    /* directories kept after their last use */
#define MAX_DIR (64u << 20)

static LONGLONG nt_time(s64 sec, long nsec)
{
	return (sec + 11644473600LL) * 10000000 + nsec / 100;
}

/* ---- names ---- */

/* A name as Windows may see it: what it cannot hold becomes '_'. Up to 255 characters; how many. */
ULONG wide_name(const struct u26_fid *f, WCHAR *out)
{
	ULONG n, i;

	if (f->name_len < 2)
		return 0;
	n = f->name[0] == 16 ? (f->name_len - 1u) / 2 : f->name_len - 1u;
	for (i = 0; i < n; i++) {
		WCHAR c = f->name[0] == 16 ? (WCHAR)(f->name[1 + 2 * i] << 8 | f->name[2 + 2 * i]) : f->name[1 + i];
		if (c < 32 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' ||
		    c == '\\' || c == '|')
			c = '_';
		out[i] = c;
	}
	return n;
}

static USHORT utf8_to_wide(const char *in, int n, WCHAR *out)
{
	const u8 *s = (const u8 *)in;
	USHORT o = 0;
	int i = 0;

	while (i < n) {
		u32 c = s[i++];
		int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
		if (more)
			c &= 0x3F >> more;
		while (more-- && i < n)
			c = c << 6 | (s[i++] & 0x3F);
		if (c >= 0x10000) {
			out[o++] = (WCHAR)(0xD800 + ((c - 0x10000) >> 10));
			c = 0xDC00 + (c & 0x3FF);
		}
		out[o++] = c == '/' ? '\\' : (WCHAR)c;
	}
	return o;
}

/* ---- fcbs ---- */

void dir_forget(struct fcb *f)
{
	pfree(f->data);
	f->data = NULL;
	f->data_cap = 0;
}

static void fcb_free(struct fcb *f)
{
	RemoveEntryList(&f->link);
	FsRtlUninitializeFileLock(&f->locks);
	ExDeleteResourceLite(&f->res);
	ExDeleteResourceLite(&f->paging);
	pfree(f->node.f.ext);
	pfree(f->node.idata);
	pfree(f->node.aed);
	pfree(f->data);
	pfree(f->doom.Buffer);
	pfree(f);
}

/* The entry's fields and extents, all of them however many. */
static NTSTATUS load_node(struct vcb *v, struct fcb *f, u16 pref, u32 lbn)
{
	u32 cap;
	int err;

	f->node.idata = palloc(v->vol.bs);
	if (!f->node.idata)
		return STATUS_INSUFFICIENT_RESOURCES;
	for (cap = 32; ; cap *= 8) {
		f->node.f.ext = palloc(cap * sizeof(struct u26_ext));
		if (!f->node.f.ext)
			return STATUS_INSUFFICIENT_RESOURCES;
		f->node.f.cap = cap;
		err = u26_node_load(&v->vol, &v->io, pref, lbn, &f->node, v->scratch);
		if (err || !f->node.readonly)
			return vol_status(v, err);
		pfree(f->node.f.ext);
		f->node.f.ext = NULL;
		if (cap > (1u << 20))
			return STATUS_FILE_CORRUPT_ERROR;
	}
}

NTSTATUS fcb_get(struct vcb *v, u16 pref, u32 lbn, struct fcb **out)
{
	PLIST_ENTRY e;
	struct fcb *f;
	NTSTATUS st;

	for (e = v->fcbs.Flink; e != &v->fcbs; e = e->Flink) {
		f = CONTAINING_RECORD(e, struct fcb, link);
		if (f->node.lbn == lbn && f->node.pref == pref) {
			if (!f->refs++ && f->dir)
				v->idle_dirs--;
			RemoveEntryList(e);
			InsertHeadList(&v->fcbs, e);
			*out = f;
			return STATUS_SUCCESS;
		}
	}
	f = fcb_new(v);
	if (!f)
		return STATUS_INSUFFICIENT_RESOURCES;
	st = load_node(v, f, pref, lbn);
	if (!NT_SUCCESS(st)) {
		fcb_free(f);
		return st;
	}
	fcb_ready(f);
	*out = f;
	return STATUS_SUCCESS;
}

/* One with nothing in it yet, referenced and listed. */
struct fcb *fcb_new(struct vcb *v)
{
	struct fcb *f = nalloc(sizeof(*f));

	if (!f)
		return NULL;
	f->vcb = v;
	f->refs = 1;
	ExInitializeResourceLite(&f->res);
	ExInitializeResourceLite(&f->paging);
	FsRtlInitializeFileLock(&f->locks, NULL, NULL);
	InsertHeadList(&v->fcbs, &f->link);
	return f;
}

/* Its node is complete: the rest of the fields, as Windows wants them. */
void fcb_ready(struct fcb *f)
{
	struct vcb *v = f->vcb;

	f->dir = f->node.ftype == U26_FT_DIR;
	f->node.f.dpref = f->dir ? f->node.pref : v->data_pref;
	f->node.sp = v->writable ? &v->rw.sp : NULL;
	f->hdr.NodeTypeCode = 0x2660;
	f->hdr.NodeByteSize = sizeof(*f);
	f->hdr.IsFastIoPossible = f->dir ? FastIoIsNotPossible : FastIoIsQuestionable;
	f->hdr.Resource = &f->res;
	/* hdr.PagingIoResource stays NULL: Windows would hold it while it flushes, and we need it for a hole then */
	f->hdr.FileSize.QuadPart = (LONGLONG)f->node.f.size;
	f->hdr.ValidDataLength = f->hdr.FileSize;
	f->hdr.AllocationSize.QuadPart = (LONGLONG)((f->node.f.size + v->vol.bs - 1) & ~(u64)(v->vol.bs - 1));
}

static void drop_idle(struct vcb *v, ULONG keep)
{
	PLIST_ENTRY e, prev;

	for (e = v->fcbs.Blink; e != &v->fcbs && v->idle_dirs > keep; e = prev) {
		struct fcb *f = CONTAINING_RECORD(e, struct fcb, link);
		prev = e->Blink;
		if (!f->refs) {
			v->idle_dirs--;
			fcb_free(f);
		}
	}
}

void fcb_put(struct fcb *f)
{
	struct vcb *v = f->vcb;

	if (--f->refs)
		return;
	if (f->dirty && !f->unlinked && v->writable && !v->dead)
		fcb_store(f);
	if (!f->dir || v->dead || f->unlinked) {
		fcb_free(f);
		return;
	}
	v->idle_dirs++;
	drop_idle(v, IDLE_DIRS);
}

/* Forget what nobody has open, and cached data of what was closed but is still mapped. */
void fcb_purge(struct vcb *v)
{
	PLIST_ENTRY e;
	struct fcb *f, *last = NULL;

	drop_idle(v, 0);
	/* (purging may close files, here and now: hold the one we stand on) */
	for (e = v->fcbs.Flink; e != &v->fcbs; e = e->Flink) {
		f = CONTAINING_RECORD(e, struct fcb, link);
		f->refs++;
		if (last)
			fcb_put(last);
		last = f;
		if (!f->dir && !f->handles) {
			if (f->section.ImageSectionObject)
				MmFlushImageSection(&f->section, MmFlushForWrite);
			if (f->section.DataSectionObject)
				CcPurgeCacheSection(&f->section, NULL, 0, FALSE);
		}
	}
	if (last)
		fcb_put(last);
	drop_idle(v, 0);
}

static ULONG attributes(BOOLEAN dir, BOOLEAN hidden, u32 perms)
{
	ULONG a = dir ? FILE_ATTRIBUTE_DIRECTORY : 0;

	if (hidden)
		a |= FILE_ATTRIBUTE_HIDDEN;
	if (!dir && !(perms & (0x0002 | 0x0040 | 0x0800)))      /* nobody may write */
		a |= FILE_ATTRIBUTE_READONLY;
	return a ? a : FILE_ATTRIBUTE_NORMAL;
}

void fcb_info(const struct fcb *f, struct info *i)
{
	i->dir = f->dir;
	i->ctime = nt_time(f->node.ctime, f->node.ctime_ns);
	i->atime = nt_time(f->node.atime, f->node.atime_ns);
	i->mtime = nt_time(f->node.mtime, f->node.mtime_ns);
	i->size = f->dir ? 0 : f->hdr.FileSize.QuadPart;
	i->alloc = f->dir ? 0 : f->hdr.AllocationSize.QuadPart;
	i->attr = attributes(f->dir, f->hidden, f->node.perms);
	i->id = (LONGLONG)((u64)f->node.pref << 32 | f->node.lbn) + 1;
}

/* ---- directories ---- */

/* The contents of a directory (or a symbolic link) into f->data. */
NTSTATUS dir_data(struct fcb *f)
{
	struct vcb *v = f->vcb;
	u32 cap;
	int err;

	if (f->data)
		return STATUS_SUCCESS;
	if (f->node.f.size > MAX_DIR)
		return STATUS_FILE_CORRUPT_ERROR;
	cap = ((u32)f->node.f.size + v->vol.bs) & ~(v->vol.bs - 1);
	f->data = palloc(cap);
	if (!f->data)
		return STATUS_INSUFFICIENT_RESOURCES;
	f->data_cap = cap;
	err = u26_dir_load(&v->vol, &v->io, &f->node, f->data, cap);
	if (err)
		dir_forget(f);
	return vol_status(v, err);
}

/* Surely not the same name? (a look at the ends, before converting anything) */
static BOOLEAN differs(const struct u26_fid *f, const UNICODE_STRING *name, u32 n)
{
	u32 i;

	for (i = n; i-- > 0; ) {
		WCHAR b = name->Buffer[i];
		u32 a = f->name[0] == 16 ? (u32)f->name[1 + 2 * i] << 8 | f->name[2 + 2 * i] : f->name[1 + i];
		if (b == '_' || a >= 128 || b >= 128)
			return FALSE;
		if (a >= 'a' && a <= 'z')
			a -= 32;
		if (b >= 'a' && b <= 'z')
			b -= 32;
		if (a != b)
			return TRUE;
	}
	return FALSE;
}

/* The entry called name: exactly, or else whatever its case; *off: where it is in d->data. */
NTSTATUS dir_find(struct fcb *d, UNICODE_STRING *name, struct u26_fid *out, u32 *off)
{
	u32 o = 0, l, n, i;
	BOOLEAN found = FALSE;
	UNICODE_STRING u;
	struct u26_fid f;
	WCHAR *w;
	NTSTATUS st = dir_data(d);

	if (!NT_SUCCESS(st))
		return st;
	if (!(w = palloc(256 * sizeof(WCHAR))))
		return STATUS_INSUFFICIENT_RESOURCES;
	n = name->Length / sizeof(WCHAR);
	for (; (l = u26_fid(d->data, o, (u32)d->node.f.size, &f)); o += l) {
		if ((f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT)) || f.name_len != (f.name[0] == 16 ? 2 * n : n) + 1 ||
		    differs(&f, name, n))
			continue;
		i = wide_name(&f, w);
		u.Buffer = w;
		u.Length = u.MaximumLength = (USHORT)(i * sizeof(WCHAR));
		if (RtlEqualUnicodeString(&u, name, FALSE)) {
			*out = f;
			*off = o;
			found = TRUE;
			break;
		}
		if (!found && RtlEqualUnicodeString(&u, name, TRUE)) {
			*out = f;
			*off = o;
			found = TRUE;
		}
	}
	pfree(w);
	return found ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

static NTSTATUS dir_parent(struct fcb *d, struct u26_fid *out)
{
	u32 o = 0, l;
	NTSTATUS st = dir_data(d);

	for (; NT_SUCCESS(st) && (l = u26_fid(d->data, o, (u32)d->node.f.size, out)); o += l)
		if (out->chars & U26_FIDC_PARENT)
			return STATUS_SUCCESS;
	return NT_SUCCESS(st) ? STATUS_OBJECT_PATH_NOT_FOUND : st;
}

/* A symbolic link's target, then the rest of the path; in a new buffer. */
static NTSTATUS link_path(struct fcb *f, UNICODE_STRING *rest, WCHAR **out, UNICODE_STRING *path)
{
	char *t = palloc(4096);
	WCHAR *w = NULL;
	NTSTATUS st = t ? dir_data(f) : STATUS_INSUFFICIENT_RESOURCES;
	int n = 0;

	if (NT_SUCCESS(st) && (n = u26_symlink(f->data, (u32)f->node.f.size, t, 4096)) <= 0)
		st = STATUS_OBJECT_PATH_NOT_FOUND;
	if (NT_SUCCESS(st) && (u32)n * 2 + rest->Length > 60000)
		st = STATUS_NAME_TOO_LONG;
	if (NT_SUCCESS(st) && !(w = palloc(n * 2 + 2 + rest->Length)))
		st = STATUS_INSUFFICIENT_RESOURCES;
	if (NT_SUCCESS(st)) {
		USHORT l = utf8_to_wide(t, n, w);
		w[l++] = '\\';
		memcpy(w + l, rest->Buffer, rest->Length);
		path->Buffer = w;
		path->Length = path->MaximumLength = (USHORT)(l * 2 + rest->Length);
		*out = w;
	}
	pfree(t);
	return st;
}

/* The file at a path from the root; symbolic links are followed. */
NTSTATUS path_walk(struct vcb *v, UNICODE_STRING *path, struct fcb **out)
{
	UNICODE_STRING rest = *path, comp;
	WCHAR *buf = NULL;
	struct fcb *cur, *next;
	struct u26_fid f;
	int links = 0;
	u32 off;
	NTSTATUS st = fcb_get(v, v->root_pref, v->root_lbn, &cur);

	if (!NT_SUCCESS(st))
		return st;
	for (;;) {
		while (rest.Length && rest.Buffer[0] == '\\') {
			rest.Buffer++;
			rest.Length -= sizeof(WCHAR);
		}
		if (!rest.Length)
			break;
		comp = rest;
		for (comp.Length = 0; comp.Length < rest.Length && comp.Buffer[comp.Length / 2] != '\\'; comp.Length += 2)
			;
		rest.Buffer += comp.Length / 2;
		rest.Length -= comp.Length;
		if (!cur->dir) {
			st = STATUS_OBJECT_PATH_NOT_FOUND;
			break;
		}
		if (comp.Length == 2 && comp.Buffer[0] == '.')
			continue;
		if (comp.Length == 4 && comp.Buffer[0] == '.' && comp.Buffer[1] == '.')
			st = dir_parent(cur, &f);
		else
			st = dir_find(cur, &comp, &f, &off);
		if (st == STATUS_OBJECT_NAME_NOT_FOUND && rest.Length > 2)
			st = STATUS_OBJECT_PATH_NOT_FOUND;
		if (NT_SUCCESS(st)) {
			BOOLEAN hidden = (f.chars & U26_FIDC_HIDDEN) != 0;
			st = fcb_get(v, f.pref, f.lbn, &next);
			if (NT_SUCCESS(st))
				next->hidden = hidden;
		}
		if (!NT_SUCCESS(st))
			break;
		if (next->node.ftype == U26_FT_SYMLINK) {
			WCHAR *nb = NULL;
			st = ++links > 16 ? STATUS_OBJECT_PATH_NOT_FOUND : link_path(next, &rest, &nb, &rest);
			fcb_put(next);
			if (!NT_SUCCESS(st))
				break;
			pfree(buf);
			buf = nb;
			if (rest.Buffer[0] != '\\')
				continue;
			st = fcb_get(v, v->root_pref, v->root_lbn, &next);
			if (!NT_SUCCESS(st))
				break;
		}
		fcb_put(cur);
		cur = next;
	}
	pfree(buf);
	if (NT_SUCCESS(st))
		*out = cur;
	else
		fcb_put(cur);
	return st;
}

/* ---- listing ---- */

/* What a listing says of entry e called name, in directory d. */
static NTSTATUS entry_info(struct vcb *v, struct ccb *c, const struct u26_fid *e, UNICODE_STRING *name, struct info *i)
{
	struct u26_fe fe;
	s64 sec;
	long ns;
	int err = vol_fe(v, e->pref, e->lbn, &fe);

	memset(i, 0, sizeof(*i));
	i->id = (LONGLONG)((u64)e->pref << 32 | e->lbn) + 1;
	i->dir = (e->chars & U26_FIDC_DIRECTORY) != 0;
	i->attr = attributes(i->dir, (e->chars & U26_FIDC_HIDDEN) != 0, ~0u);
	if (err)
		return vol_status(v, err);
	u26_time(fe.atime, &sec, &ns);
	i->atime = nt_time(sec, ns);
	u26_time(fe.mtime, &sec, &ns);
	i->mtime = nt_time(sec, ns);
	u26_time(fe.ctime, &sec, &ns);
	i->ctime = nt_time(sec, ns);
	if (fe.ftype == U26_FT_SYMLINK) {               /* as the file it leads to */
		UNICODE_STRING p;
		struct fcb *f;
		p.MaximumLength = (USHORT)(c->path.Length + 2 + name->Length);
		p.Length = 0;
		p.Buffer = palloc(p.MaximumLength);
		if (p.Buffer) {
			RtlAppendUnicodeStringToString(&p, &c->path);
			RtlAppendUnicodeToString(&p, L"\\");
			RtlAppendUnicodeStringToString(&p, name);
			if (NT_SUCCESS(path_walk(v, &p, &f))) {
				fcb_info(f, i);
				fcb_put(f);
			}
			pfree(p.Buffer);
		}
		return STATUS_SUCCESS;
	}
	if (!i->dir) {
		i->size = (LONGLONG)fe.size;
		i->alloc = (LONGLONG)((fe.size + v->vol.bs - 1) & ~(u64)(v->vol.bs - 1));
		i->attr = attributes(FALSE, (e->chars & U26_FIDC_HIDDEN) != 0, fe.perms);
	}
	return STATUS_SUCCESS;
}

static ULONG entry_head(FILE_INFORMATION_CLASS class)
{
	switch ((int)class) {
	case FileDirectoryInformation:
		return FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName);
	case FileFullDirectoryInformation:
		return FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName);
	case FileBothDirectoryInformation:
		return FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName);
	case FileIdFullDirectoryInformation:
		return FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName);
	case FileIdBothDirectoryInformation:
		return FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName);
	case FileNamesInformation:
		return FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName);
	}
	return 0;
}

static void put_entry(u8 *p, FILE_INFORMATION_CLASS class, const struct info *i, UNICODE_STRING *name)
{
	FILE_DIRECTORY_INFORMATION *d = (void *)p;

	memset(p, 0, entry_head(class));
	if (class == FileNamesInformation) {
		((FILE_NAMES_INFORMATION *)p)->FileNameLength = name->Length;
		return;
	}
	d->CreationTime.QuadPart = i->ctime;
	d->LastAccessTime.QuadPart = i->atime;
	d->LastWriteTime.QuadPart = i->mtime;
	d->ChangeTime.QuadPart = i->ctime;
	d->EndOfFile.QuadPart = i->size;
	d->AllocationSize.QuadPart = i->alloc;
	d->FileAttributes = i->attr;
	d->FileNameLength = name->Length;
	if (class == FileIdFullDirectoryInformation)
		((FILE_ID_FULL_DIR_INFORMATION *)p)->FileId.QuadPart = i->id;
	if (class == FileIdBothDirectoryInformation)
		((FILE_ID_BOTH_DIR_INFORMATION *)p)->FileId.QuadPart = i->id;
}

static NTSTATUS set_pattern(struct ccb *c, PUNICODE_STRING name)
{
	NTSTATUS st = STATUS_SUCCESS;

	c->started = TRUE;
	c->match_all = !name || !name->Length || (name->Length == 2 && name->Buffer[0] == '*');
	if (!c->match_all)
		st = RtlUpcaseUnicodeString(&c->pattern, name, TRUE);
	if (!NT_SUCCESS(st))
		c->started = FALSE;
	return st;
}

/* The next entry from c->pos that matches: name and data; c->pos moves past it. */
static NTSTATUS next_entry(struct vcb *v, struct fcb *d, struct ccb *c, UNICODE_STRING *name, struct info *i)
{
	struct u26_fid f;
	u32 l;

	for (;;) {
		if (c->pos < 2) {
			BOOLEAN root = d->node.lbn == v->root_lbn && d->node.pref == v->root_pref;
			name->Length = (USHORT)(2 * (c->pos + 1));
			name->Buffer[0] = name->Buffer[1] = '.';
			c->pos++;
			if (root || (!c->match_all && !FsRtlIsNameInExpression(&c->pattern, name, TRUE, NULL)))
				continue;
			fcb_info(d, i);
			return STATUS_SUCCESS;
		}
		l = u26_fid(d->data, c->pos - 2, (u32)d->node.f.size, &f);
		if (!l)
			return STATUS_NO_MORE_FILES;
		c->pos += l;
		if (f.chars & (U26_FIDC_DELETED | U26_FIDC_PARENT))
			continue;
		name->Length = (USHORT)(wide_name(&f, name->Buffer) * sizeof(WCHAR));
		if (!name->Length || (!c->match_all && !FsRtlIsNameInExpression(&c->pattern, name, TRUE, NULL)))
			continue;
		if (entry_info(v, c, &f, name, i) == STATUS_VERIFY_REQUIRED) {
			c->pos -= l;
			return STATUS_VERIFY_REQUIRED;
		}
		return STATUS_SUCCESS;                  /* an unreadable entry is listed, empty */
	}
}

NTSTATUS dir_query(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp)
{
	FILE_INFORMATION_CLASS class = sp->Parameters.QueryDirectory.FileInformationClass;
	ULONG len = sp->Parameters.QueryDirectory.Length, head = entry_head(class), used = 0, last = 0, pos;
	struct fcb *d = FCB(sp->FileObject);
	struct ccb *c = CCB(sp->FileObject);
	BOOLEAN first;
	UNICODE_STRING name;
	struct info i;
	NTSTATUS st;
	u8 *out;

	if (!d || !d->dir)
		return STATUS_INVALID_PARAMETER;
	if (!head)
		return STATUS_INVALID_INFO_CLASS;
	if (len < head)
		return STATUS_INFO_LENGTH_MISMATCH;
	out = irp_buffer(irp, len, IoWriteAccess, &st);
	if (!out)
		return st;
	st = dir_data(d);
	if (!NT_SUCCESS(st))
		return st;
	first = !c->started;
	if (first && !NT_SUCCESS(st = set_pattern(c, sp->Parameters.QueryDirectory.FileName)))
		return st;
	if (sp->Flags & SL_RESTART_SCAN)
		c->pos = 0;
	name.MaximumLength = 256 * sizeof(WCHAR);
	name.Buffer = palloc(name.MaximumLength);
	if (!name.Buffer)
		return STATUS_INSUFFICIENT_RESOURCES;
	for (;;) {
		ULONG at = (used + 7) & ~7u;
		pos = c->pos;
		st = next_entry(v, d, c, &name, &i);
		if (!NT_SUCCESS(st) || st == STATUS_NO_MORE_FILES)
			break;
		if (at + head + name.Length > len) {
			if (used) {
				c->pos = pos;           /* for the next call */
				break;
			}
			put_entry(out, class, &i, &name);       /* not even one fits: what does */
			memcpy(out + head, name.Buffer, len - head);
			used = len;
			st = STATUS_BUFFER_OVERFLOW;
			break;
		}
		put_entry(out + at, class, &i, &name);
		memcpy(out + at + head, name.Buffer, name.Length);
		if (used)
			*(ULONG *)(out + last) = at - last;
		last = at;
		used = at + head + name.Length;
		if (sp->Flags & SL_RETURN_SINGLE_ENTRY)
			break;
	}
	pfree(name.Buffer);
	irp->IoStatus.Information = used;
	if (used)
		return st == STATUS_BUFFER_OVERFLOW ? st : STATUS_SUCCESS;
	if (st == STATUS_NO_MORE_FILES && first)
		return STATUS_NO_SUCH_FILE;
	return st;
}
