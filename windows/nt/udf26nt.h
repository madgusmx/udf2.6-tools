/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26nt.h - the UDF file system driver for 32-bit Windows NT (XP, 7):
 * volumes, files, handles. The format on disc is the portable core's
 * (kernel/core/udf26_core.c), the same that the Linux module uses.
 */
#ifndef UDF26NT_H
#define UDF26NT_H

typedef unsigned long SYSTEM_POWER_STATE_CONTEXT;       /* mingw-w64's wdm.h wants it before Vista */
#include <ntifs.h>
#include <ntdddisk.h>
#include <ntddcdrm.h>
#include "udf26_core.h"

#define TAG 0x32464455                  /* "UDF2" in pool listings */

NTSTATUS __cdecl nt_try(void (__cdecl *fn)(void *), void *arg);     /* seh.S */

/* trace.c: to the debug console of a VM, in builds with TRACE */
#ifdef TRACE
void trace_init(void);
void trace(const char *fmt, ...);
void trace_threads(void);
#else
#define trace_init() do { } while (0)
#define trace(...) do { } while (0)
#endif

/* A block cache for the metadata (file entries, directories, maps). */
#define CACHE_SLOTS 1024
struct bslot {
	u64 blk;                        /* block + 1; 0: empty */
	u8 *data;
	BOOLEAN dirty;
};

struct fcb;

/* a mounted volume: the extension of its device object */
struct vcb {
	PDEVICE_OBJECT self, target;    /* ours; the storage device's */
	PVPB vpb;                       /* we hold a reference, so it outlives its users */
	LIST_ENTRY link;                /* in g.vcbs */
	ERESOURCE res;                  /* everything below, and every metadata access */
	ULONG sector;
	BOOLEAN removable, cdrom;
	BOOLEAN override;               /* mounting or verifying: read whatever is there */
	BOOLEAN dead;                   /* dismounted, or another disc: only closes work */
	PFILE_OBJECT locked;            /* FSCTL_LOCK_VOLUME: by this handle */
	LONG handles;                   /* not yet cleaned up */
	LONG objects;                   /* file objects not yet closed */

	struct u26_vol vol;
	struct u26_io io;
	u64 blocks;                     /* of the device */
	u64 wo_from;                    /* a disc longer than Windows thinks: where Windows thinks it ends
	                                   (bytes); 0: not one. What lies beyond (the later sessions of a
	                                   write-once disc, a DVD-RW short of its end): read with READ(10) */
	u64 free_blocks, total_blocks;
	u32 root_lbn;
	u16 root_pref;
	u32 serial;
	WCHAR label[33];
	USHORT label_len;               /* bytes */

	u32 anchor, pvd_loc;            /* what tells this disc from another */
	u8 *ident;                      /* the two blocks */

	struct bslot *cache;
	u8 *scratch;                    /* one block, for the core */
	u8 *cluster;                    /* nonpaged: what one read of metadata brings */
	u8 *wbuf;                       /* the same for writing it */
	NTSTATUS io_status;             /* of the last read that failed */

	/* writing */
	BOOLEAN writable;
	BOOLEAN open;                   /* marked open on the disc: there may be changes */
	BOOLEAN changed;                /* since it was last marked closed */
	BOOLEAN raw_written;            /* as a disk, while locked: what we know is stale */
	LONGLONG last, synced;          /* system times: of the last change, of the last sync */
	struct u26_rw rw;
	u16 fe_pref, data_pref;         /* where entries and data go */
	LIST_ENTRY ccbs;

	/* a rewritable optical disc: pkt.c */
	ULONG plen;                     /* sectors in a packet; 0: written as a disk */
	u32 pskew;                      /* the first packet starts here */
	u64 seq_end;                    /* a quick-formatted DVD-RW short of its end: recorded in order up
					   to here (reads past it are zeros, writes past it fill the gap
					   first); 0: not one */
	u16 profile;
	BOOLEAN wo;                     /* write-once (DVD-R, DVD+R, BD-R, CD-R): written in order from
	                                   seq_end, only when everything is committed (the VAT last) */
	u32 wo_gap;                     /* blocks the drive may skip after it stops (DVD-R) */
	u64 vat_blk;                    /* write-once volume: the VAT's entry, as mounted */
	BOOLEAN plain;                  /* a disk treated as one (tests) */
	BOOLEAN pstop, phurry;
	BOOLEAN pblind;                 /* the drive does not read back from the disc */
	BOOLEAN psuspect;               /* the disc may be another one */
	ERESOURCE pdisc;                /* reads: shared; the thread writing: exclusive */
	ERESOURCE pres;                 /* what follows */
	LIST_ENTRY pkts, pidle;
	ULONG npkts, pmax;
	ULONG pasked, pdone;            /* syncs */
	LONGLONG poldest;
	NTSTATUS pfail;
	KEVENT pwork, pmoved;
	PVOID pthread;
	u8 *pbuf;
	u32 pbuffer;                    /* bytes the drive buffers; 0: not known */
	u32 sense;

	LIST_ENTRY fcbs;
	ULONG idle_dirs;                /* fcbs of directories nobody has open */
	LIST_ENTRY notify_list;
	PNOTIFY_SYNC notify_sync;
};

/* a file or directory in use, by its entry on the disc */
struct fcb {
	FSRTL_COMMON_FCB_HEADER hdr;    /* first: the cache manager's and FsRtl's */
	ERESOURCE res, paging;
	SECTION_OBJECT_POINTERS section;
	SHARE_ACCESS share;
	FILE_LOCK locks;
	struct vcb *vcb;
	LIST_ENTRY link;
	LONG refs;                      /* file objects, and whoever is using it */
	LONG handles;
	BOOLEAN dir, hidden;
	BOOLEAN dirty;                  /* the entry is to be stored */
	BOOLEAN prepared;               /* for writing: not embedded, see prepare_write */
	BOOLEAN holes;                  /* not every block below the valid length has a place */
	BOOLEAN unlinked;               /* its last name is gone */
	UNICODE_STRING doom;            /* to delete when the last handle closes: by this path */
	struct u26_node node;
	u8 *data;                       /* directory: its contents, once read */
	u32 data_cap;
};

/* a handle */
struct ccb {
	LIST_ENTRY link;                /* in vcb->ccbs */
	BOOLEAN delete_on_close, mtime_set;
	UNICODE_STRING path;            /* from the root: "\a\b" */
	UNICODE_STRING pattern;         /* directory being listed, upper case */
	BOOLEAN started, match_all;
	u32 pos;                        /* 0 ".", 1 "..", then 2 + offset of the next entry */
};

struct globals {
	PDRIVER_OBJECT driver;
	PDEVICE_OBJECT cd, disk;        /* what is registered as file systems */
	ERESOURCE res;                  /* mounts */
	LIST_ENTRY vcbs;
	CACHE_MANAGER_CALLBACKS callbacks;
	FAST_IO_DISPATCH fast;
	PIO_WORKITEM reaper;
	BOOLEAN shutdown;
	LONG reaping;
};
extern struct globals g;

/* dev.c: the storage device */
NTSTATUS dev_io(PDEVICE_OBJECT target, UCHAR major, LONGLONG off, PMDL mdl, ULONG at, ULONG len, BOOLEAN override);
NTSTATUS dev_read(PDEVICE_OBJECT target, LONGLONG off, void *nonpaged, ULONG len, BOOLEAN override);
NTSTATUS dev_ioctl(PDEVICE_OBJECT target, ULONG code, void *in, ULONG inlen, void *out, ULONG outlen, BOOLEAN override);

/* pkt.c: the same for a volume, whatever it is on */
NTSTATUS vol_read(struct vcb *v, LONGLONG off, PMDL mdl, ULONG at, ULONG len, BOOLEAN override);
NTSTATUS vol_write(struct vcb *v, LONGLONG off, PMDL mdl, ULONG at, ULONG len);
NTSTATUS vol_read_np(struct vcb *v, LONGLONG off, void *nonpaged, ULONG len, BOOLEAN override);
NTSTATUS pkt_start(struct vcb *v);
u64 pkt_wo_end(struct vcb *v);
NTSTATUS pkt_sync(struct vcb *v);
void pkt_hold_disc(struct vcb *v, BOOLEAN hold);
void pkt_end(struct vcb *v);

/* vol.c: mount, verify, dismount, metadata */
NTSTATUS vol_mount(PDEVICE_OBJECT target, PVPB vpb);
NTSTATUS vol_verify(struct vcb *v, PVPB vpb);
NTSTATUS vol_check(struct vcb *v);
void vol_kill(struct vcb *v, BOOLEAN swap);
void vol_reap(void);
NTSTATUS vol_status(struct vcb *v, int err);
u8 *vol_block(struct vcb *v, u64 blk);
NTSTATUS vol_flush_meta(struct vcb *v);
void vol_forget(struct vcb *v, u64 blk, u32 n);
int vol_fe(struct vcb *v, u16 pref, u32 lbn, struct u26_fe *fe);

/* file.c: fcbs, names, directories */
NTSTATUS fcb_get(struct vcb *v, u16 pref, u32 lbn, struct fcb **out);
void fcb_put(struct fcb *f);
struct fcb *fcb_new(struct vcb *v);
void fcb_ready(struct fcb *f);
void dir_forget(struct fcb *f);
void fcb_purge(struct vcb *v);
NTSTATUS dir_data(struct fcb *f);
NTSTATUS path_walk(struct vcb *v, UNICODE_STRING *path, struct fcb **out);
NTSTATUS dir_find(struct fcb *d, UNICODE_STRING *name, struct u26_fid *out, u32 *off);
ULONG wide_name(const struct u26_fid *f, WCHAR *out);
NTSTATUS dir_query(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp);
/* what Windows asks about a file */
struct info {
	LONGLONG ctime, atime, mtime;
	LONGLONG size, alloc;
	ULONG attr;
	LONGLONG id;
	BOOLEAN dir;
};
void fcb_info(const struct fcb *f, struct info *i);

/* write.c: changes */
void sys_time(s64 *sec, long *ns);
NTSTATUS vol_start_writing(struct vcb *v);
NTSTATUS vol_begin(struct vcb *v);
u64 vol_free_blocks(struct vcb *v);
NTSTATUS vol_sync(struct vcb *v, BOOLEAN data, BOOLEAN close);
NTSTATUS fcb_store(struct fcb *f);
NTSTATUS fcb_settle(struct fcb *f);
NTSTATUS prepare_write(struct fcb *f);
NTSTATUS set_size(struct fcb *f, PFILE_OBJECT fo, LONGLONG size);
void path_split(const UNICODE_STRING *path, UNICODE_STRING *dir, UNICODE_STRING *name);
NTSTATUS make_file(struct vcb *v, UNICODE_STRING *path, BOOLEAN dir, ULONG attr, struct fcb **out);
NTSTATUS delete_path(struct vcb *v, UNICODE_STRING *path, PFILE_OBJECT fo);
NTSTATUS may_delete(struct fcb *f);
NTSTATUS do_write(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp);
NTSTATUS set_basic(struct vcb *v, struct fcb *f, struct ccb *c, FILE_BASIC_INFORMATION *b);
NTSTATUS set_file(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp);
void report(struct vcb *v, UNICODE_STRING *path, ULONG filter, ULONG action);
VOID NTAPI flusher(PVOID ctx);

/* main.c */
NTSTATUS raw_io(struct vcb *v, PIRP irp, PIO_STACK_LOCATION sp);
void *irp_buffer(PIRP irp, ULONG len, LOCK_OPERATION op, NTSTATUS *st);

#define CCB(fo) ((struct ccb *)(fo)->FsContext2)
#define FCB(fo) ((struct fcb *)(fo)->FsContext)
static __inline__ void *palloc(ULONG n)
{
	void *p = ExAllocatePoolWithTag(PagedPool, n ? n : 1, TAG);

	if (p)
		memset(p, 0, n);
	return p;
}
static __inline__ void *nalloc(ULONG n)
{
	void *p = ExAllocatePoolWithTag(NonPagedPool, n ? n : 1, TAG);

	if (p)
		memset(p, 0, n);
	return p;
}
static __inline__ void pfree(void *p)
{
	if (p)
		ExFreePoolWithTag(p, TAG);
}
#endif
