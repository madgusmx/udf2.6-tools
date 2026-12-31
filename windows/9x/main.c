/* SPDX-License-Identifier: GPL-2.0-or-later */
/* main.c - udf26.vxd, UDF for Windows 95, 98 and ME: coming up, and what everything else uses. */
#include "udf26w9x.h"
#include "udf26ioc.h"

/* ---- memory ---- */

void *memcpy(void *d, const void *s, u32 n)
{
	u32 *a = d;
	const u32 *b = s;
	u8 *c;
	const u8 *e;

	for (; n >= 4; n -= 4)
		*a++ = *b++;
	for (c = (u8 *)a, e = (const u8 *)b; n; n--)
		*c++ = *e++;
	return d;
}

void *memmove(void *d, const void *s, u32 n)
{
	u8 *a = d;
	const u8 *b = s;

	if (a <= b || a >= b + n)
		while (n--)
			*a++ = *b++;
	else
		while (n--)
			a[n] = b[n];
	return d;
}

void *memset(void *d, int c, u32 n)
{
	u32 v = (c & 0xFF) * 0x01010101, *a = d;
	u8 *b;

	for (; n >= 4; n -= 4)
		*a++ = v;
	for (b = (u8 *)a; n; n--)
		*b++ = (u8)c;
	return d;
}

int memcmp(const void *p, const void *q, u32 n)
{
	const u8 *a = p, *b = q;

	for (; n; n--, a++, b++)
		if (*a != *b)
			return *a - *b;
	return 0;
}

void *zalloc(u32 bytes)
{
	return _HeapAllocate(bytes ? bytes : 1, HEAP_ZERO);
}

void zfree(void *p)
{
	if (p)
		_HeapFree(p, 0);
}

/* ---- one at a time ---- */

static u32 mutex, inside;

void enter(void)
{
	_EnterMutex(mutex, BLOCK_SVC_INTS | BLOCK_THREAD_IDLE);        /* (waiting, events go on: ME) */
	inside++;
	if (inside > 1) {
		u32 here;
		trace("udf26: entered again (%u deep), stack %x\n", inside, (u32)&here);
	}
}

void leave(void)
{
	inside--;
	_LeaveMutex(mutex);
}

volatile u32 transferring;                      /* reads and writes under way (fs.c) */

int try_enter(void)
{
	if (inside)
		return 0;
	enter();
	return 1;
}

/* ---- errors ---- */

int fail(struct ioreq *r, int err)
{
	r->error = (s16)err;
	return err;
}

int dos_error(struct vol *v, int core)
{
	switch (-core) {
	case 0:
		return 0;
	case U26_EIO:
		return v->err ? v->err : E_GEN_FAILURE;
	case U26_EROFS:
	case U26_EUCLEAN:
		return E_WRITE_PROTECT;
	case U26_ENOMEM:
		return E_NOT_ENOUGH_MEMORY;
	case U26_ENOSPC:
		return E_DISK_FULL;
	case U26_ENAMETOOLONG:
		return E_NAME_TOO_LONG;
	case U26_EOPNOTSUPP:
		return E_NOT_SUPPORTED;
	}
	return E_GEN_FAILURE;
}

/* ---- debugging: text to QEMU's debug console ---- */

#ifdef TRACE
#define next_arg(ap, t) (*(t *)((ap) += 4))     /* every argument is 4 bytes on the stack */

/* %u %d %x %s, and %S (a path element) */
void trace(const char *f, ...)
{
	char b[200], d[12];
	u32 n = 0, v, i;
	const char *s;
	const char *ap = (const char *)&f;

	for (; *f && n < sizeof(b) - 12; f++) {
		if (*f != '%') {
			b[n++] = *f;
			continue;
		}
		switch (*++f) {
		case 's':
			for (s = next_arg(ap, const char *); *s && n < sizeof(b) - 12; )
				b[n++] = *s++;
			break;
		case 'S': {
			const u16 *w = next_arg(ap, const u16 *);
			for (v = next_arg(ap, u32); v && n < sizeof(b) - 12; v--, w++)
				b[n++] = *w < 127 ? (char)*w : '?';
			break;
		}
		case 'x':
			v = next_arg(ap, u32);
			for (i = 28; i && !(v >> i); i -= 4)
				;
			for (; ; i -= 4) {
				b[n++] = "0123456789abcdef"[v >> i & 15];
				if (!i)
					break;
			}
			break;
		default:
			v = next_arg(ap, u32);
			if (*f == 'd' && (s32)v < 0) {
				b[n++] = '-';
				v = 0 - v;
			}
			i = 0;
			do
				d[i++] = (char)('0' + v % 10);
			while (v /= 10);
			while (i)
				b[n++] = d[--i];
		}
	}
	dbg_out(b, n);
}
#endif

/* ---- coming up ---- */

struct ilb ilb;

static struct drp drp = { "XXXXXXXX", DRP_FSD, aer, &ilb, "UDF26          ", 1, 0, 0, 0, 0, 0 };

extern u32 __cdecl VXD_DDB;

static int device_init(void)
{
	int id;

	trace("udf26: Windows %x, IFSMgr %x, IOS %x\n", vm_version(), ifs_version(), ios_version());
#ifdef TRACE
	trace("udf26: fs_mount at %x\n", (u32)fs_mount);       /* (with udf26.map: where a fault was) */
#endif
	/* Windows 95 can load this file twice: only the copy found by its name
	 * stays, the one a program's CreateFile("\\.\UDF26") reaches too */
	if (get_ddb("UDF26   ") != &VXD_DDB) {
		trace("udf26: another copy is loaded: this one goes\n");
		return 0;
	}
	if (!ifs_version() || !ios_version())
		return 0;
	IOS_Register(&drp);
	trace("udf26: IOS says %u, service %x\n", drp.result, (u32)ilb.service);
	if (!ilb.service)
		return 0;
	mutex = _CreateMutex(0, 0);
	if (!mutex || !cache_start())
		return 0;
	id = IFSMgr_RegisterMount(fs_mount, IFSMGR_VERSION, 0);
	trace("udf26: registered: %d\n", id);
	return id >= 0;
}

static void sync_all(void)
{
	struct vol *v;

	enter();
	for (v = vols; v; v = v->next)
		vol_sync(v, 1);
	leave();
}

/* DeviceIoControl's parameters, as the VMM hands them (the DDK's vwin32.h) */
struct dioc {
	u32 internal1, vm, internal2, code;
	u8 *in;
	u32 in_len;
	u8 *out;
	u32 out_len;
	u32 *returned;
	u32 overlapped, device, process;
};

/* A volume of this drive, still there. */
static struct vol *vol_of_drive(u32 drive)
{
	struct vol *v;

	for (v = vols; v; v = v->next)
		if (v->drive == drive && !v->gone)
			return v;
	return NULL;
}

/* What a program asks (udf26ioc.h); 0: done, otherwise a Win32 error. */
static u32 w32_ioctl(struct dioc *p)
{
	struct udf26_scsi *s;
	struct vol *v;
	u8 *data;

	switch (p->code) {
	case 0:                                         /* DIOC_GETVERSION: CreateFile */
	case 0xFFFFFFFF:                                /* DIOC_CLOSEHANDLE */
		return 0;
	case UDF26_IOC_VERSION:
		if (p->out_len < 4)
			return 122;                     /* ERROR_INSUFFICIENT_BUFFER */
		*(u32 *)p->out = UDF26_IOC_LEVEL;
		if (p->returned)
			*p->returned = 4;
		return 0;
	case UDF26_IOC_SCSI:
		s = (struct udf26_scsi *)p->in;
		if (p->in_len < sizeof(*s) || p->out_len < sizeof(*s) || s->cdb_len < 6 || s->cdb_len > 16 || s->dir > 2 ||
		    s->len > 0x10000 || (s->dir == 2 && p->in_len < sizeof(*s) + s->len) ||
		    (s->dir == 1 && p->out_len < sizeof(*s) + s->len))
			return 87;                      /* ERROR_INVALID_PARAMETER */
		data = s->dir == 1 ? p->out + sizeof(*s) : p->in + sizeof(*s);
		if (p->out != p->in)
			memcpy(p->out, s, sizeof(*s));
		s = (struct udf26_scsi *)p->out;
		s->sense = 0;
		enter();
		v = vol_of_drive(s->drive);
		if (!v) {
			struct vol *w;
			for (w = vols; w; w = w->next)
				trace("udf26: program asks drive %u: have drive %u, gone %u\n", s->drive, w->drive, w->gone);
			if (!vols)
				trace("udf26: program asks drive %u: no volumes\n", s->drive);
			s->status = 3;
		}
		else if (v->writable)
			s->status = 4;                  /* the volume writes it itself */
		else
			s->status = pkt_passthru(v, s->cdb, s->cdb_len, (int)s->dir, data, s->len, s->seconds, (u32 *)&s->sense);
		leave();
		if (p->returned)
			*p->returned = sizeof(*s) + (s->dir == 1 && !s->status ? s->len : 0);
		return 0;
	case UDF26_IOC_CHANGED:
		if (p->in_len < 4)
			return 87;
		enter();
		v = vol_of_drive(*(u32 *)p->in);
		if (v) {
			cache_drop(v);                  /* what it read before is old now */
			trace("udf26: drive %u: gone (program says changed)\n", v->drive);
			v->gone = 1;                    /* Windows mounts it again, with the new session */
		}
		leave();
		return v ? 0 : 15;                      /* ERROR_INVALID_DRIVE */
	}
	return 50;                                      /* ERROR_NOT_SUPPORTED */
}

/* A message from the system; 0: failure. */
int __cdecl control_c(u32 msg, u32 ebx, void *params)
{
	switch (msg) {
	case DEVICE_INIT:
		return device_init();
	case KERNEL32_SHUTDOWN:
		sync_all();
		return 1;
	case DESTROY_PROCESS:
		/* (Windows 98 and later.) A program ends: what it wrote, to the disk now. Many a Windows 98 hangs while
		 * it shuts down, before KERNEL32_SHUTDOWN, but after ending its programs. */
		if (try_enter()) {
			struct vol *v;

			for (v = vols; v; v = v->next)
				if (v->open && !wo_rests(v))
					vol_sync(v, 1);
				else if (v->open && v->changed && !vol_in_use(v))
					vol_sync(v, 0); /* (write-once: its session, the tray kept: ME may not say it shuts down) */
			leave();
		}
		return 1;
	case W32_DEVICEIOCONTROL:
		return w32_ioctl(params);
	}
	return 1;
}
