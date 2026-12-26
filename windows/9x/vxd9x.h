/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vxd9x.h - what a file system driver needs of Windows 95, 98 and ME: the
 * structures and numbers of the installable file system manager (IFSMgr),
 * of the I/O supervisor (IOS) and of the virtual machine manager (VMM).
 * Written for this project, so that it builds without any Microsoft kit.
 */
#ifndef VXD9X_H
#define VXD9X_H

#include "udf26_port.h"

/* ---- system messages ---- */
enum {
	SYS_CRITICAL_INIT = 0, DEVICE_INIT = 1, INIT_COMPLETE = 2, SYS_VM_TERMINATE = 4, SYSTEM_EXIT = 5,
	SYS_CRITICAL_EXIT = 6, DYNAMIC_DEVICE_INIT = 0x1B, DYNAMIC_DEVICE_EXIT = 0x1C, W32_DEVICEIOCONTROL = 0x23,
	KERNEL32_INITIALIZED = 0x31, KERNEL32_SHUTDOWN = 0x32, DESTROY_PROCESS = 0x34
};

/* ---- VMM ---- */
#define HEAP_ZERO       1                       /* (the heap's memory is never paged out) */
#define PAGE_ZERO       1
#define PAGE_FIXED      8
#define PG_SYS          1
#define BLOCK_SVC_INTS  1
#define BLOCK_THREAD_IDLE 0x10
#define LOCK_MAPGLOBAL  0x40000000              /* _LinPageLock: an address good in any context */
#define LOCK_DIRTY      0x80000000

void *__cdecl _HeapAllocate(u32 bytes, u32 flags);
u32 __cdecl _HeapFree(void *p, u32 flags);
#define HKEY_LOCAL_MACHINE      0x80000002
u32 __cdecl _RegOpenKey(u32 key, const char *name, u32 *out);
u32 __cdecl _RegCloseKey(u32 key);
u32 __cdecl _RegQueryValueEx(u32 key, const char *name, u32 *reserved, u32 *type, void *data, u32 *size);
void *__cdecl _PageAllocate(u32 pages, u32 type, u32 vm, u32 align, u32 min, u32 max, u32 *phys, u32 flags);
u32 __cdecl _PageFree(void *p, u32 flags);
u32 __cdecl _GetFreePageCount(u32 flags);
u32 __cdecl _LinPageLock(u32 page, u32 pages, u32 flags);
u32 __cdecl _LinPageUnLock(u32 page, u32 pages, u32 flags);
u32 __cdecl _CreateMutex(u32 boost, u32 flags);
u32 __cdecl _DestroyMutex(u32 mutex);
void __cdecl _EnterMutex(u32 mutex, u32 flags);
void __cdecl _LeaveMutex(u32 mutex);
u32 __cdecl ms_now(void);
u32 __cdecl vm_version(void);
void *__cdecl get_ddb(const char *name);
void __cdecl dbg_out(const char *s, u32 n);

/* ---- IFSMgr ---- */
struct ioreq;
typedef int (__cdecl *ifsfunc)(struct ioreq *);

struct path_element {
	u16 len;                                /* bytes, this field too */
	u16 chars[1];
};

struct parsed_path {
	u16 total;                              /* bytes, with these two fields */
	u16 prefix;                             /* where the last element begins */
	struct path_element el[1];
};

struct dos_time {
	u16 time, date;
};

struct vol_table {
	u16 version;
	u8 revision, size;
	ifsfunc fn[15];
};

struct misc_table {
	u16 version;
	u8 revision, size;
	ifsfunc fn[8];
};

struct handle_funcs {
	ifsfunc read, write;
	struct misc_table *misc;
};

struct ioreq {                                  /* every request */
	u32 length;                             /* also: attributes */
	u8 flags;
	u8 user;
	u16 sfn;
	u32 pid;
	struct parsed_path *path;
	union {
		void *data2;
		struct vol_table *vfunc;
		struct handle_funcs *hfunc;
		struct parsed_path *path2;
		u32 volh;
	} a1;
	void *data;
	u16 options;
	s16 error;
	void *rh;
	void *fh;
	u32 pos;                                /* also: size, attributes */
	union {
		u32 ul;
		struct dos_time t;
		u16 *name;
	} a2;
	union {
		u32 ul;
		u16 *upath;
	} a3;
	void *event;
	u32 fsd[16];                            /* ours while the request lasts */
};

#define IFS_VERSION     0x030A
#define IFS_REVISION    0x10
#define IFSMGR_VERSION  0x22

/* volume functions */
enum {
	VFN_DELETE, VFN_DIR, VFN_FILEATTRIB, VFN_FLUSH, VFN_GETDISKINFO, VFN_OPEN, VFN_RENAME, VFN_SEARCH, VFN_QUERY,
	VFN_DISCONNECT, VFN_UNCPIPEREQ, VFN_IOCTL16DRIVE, VFN_GETDISKPARMS, VFN_FINDOPEN, VFN_DASDIO
};

/* handle functions */
enum { HM_SEEK, HM_CLOSE, HM_COMMIT, HM_FILELOCKS, HM_FILETIMES, HM_PIPEREQUEST, HM_HANDLEINFO, HM_ENUMHANDLE };

/* FS_MountVolume */
enum { MOUNT = 0, MOUNT_VERIFY = 2, MOUNT_UNLOAD = 3, MOUNT_CHILD = 4, MOUNT_MAP = 5, MOUNT_UNMAP = 6 };

/* errors (those of MS-DOS) */
enum {
	E_INVALID_FUNCTION = 1, E_FILE_NOT_FOUND = 2, E_PATH_NOT_FOUND = 3, E_NO_HANDLES = 4, E_ACCESS_DENIED = 5,
	E_INVALID_HANDLE = 6, E_NOT_ENOUGH_MEMORY = 8, E_INVALID_DRIVE = 15, E_CURRENT_DIRECTORY = 16,
	E_NOT_SAME_DEVICE = 17, E_NO_MORE_FILES = 18, E_WRITE_PROTECT = 19, E_NOT_READY = 21, E_CRC = 23,
	E_NOT_DOS_DISK = 26, E_WRITE_FAULT = 29, E_READ_FAULT = 30, E_GEN_FAILURE = 31, E_SHARING_VIOLATION = 32,
	E_LOCK_VIOLATION = 33, E_WRONG_DISK = 34, E_NOT_SUPPORTED = 50, E_FILE_EXISTS = 80, E_CANNOT_MAKE = 82,
	E_INVALID_PARAMETER = 87, E_DISK_FULL = 112, E_INVALID_NAME = 123, E_DIR_NOT_EMPTY = 145,
	E_ALREADY_EXISTS = 183, E_NAME_TOO_LONG = 206, E_VOLUME_EXISTS = 284
};

/* request flags, per function */
enum { CLOSE_HANDLE, CLOSE_FOR_PROCESS, CLOSE_FINAL };
enum { CREATE_DIR, DELETE_DIR, CHECK_DIR, QUERY83_DIR, QUERYLONG_DIR };
enum { ENUMH_GETFILEINFO, ENUMH_GETFILENAME, ENUMH_GETFINDINFO, ENUMH_RESUMEFIND, ENUMH_RESYNCFILEDIR };
enum {
	GET_ATTRIBUTES, SET_ATTRIBUTES, GET_ATTRIB_COMP_FILESIZE, SET_ATTRIB_MODIFY, GET_ATTRIB_MODIFY, SET_ATTRIB_ACCESS,
	GET_ATTRIB_ACCESS, SET_ATTRIB_CREATION, GET_ATTRIB_CREATION
};
enum { GET_MODIFY = 0, SET_MODIFY = 1, GET_ACCESS = 4, SET_ACCESS = 5, GET_CREATION = 6, SET_CREATION = 7 };

#define ACTION_OPEN     0x01                    /* it exists: open it */
#define ACTION_TRUNCATE 0x02                    /* it exists: from nothing */
#define ACTION_CREATE   0x10                    /* it does not exist: make it */
enum { OPENED = 1, CREATED = 2, REPLACED = 3 };
#define SHARE_FCB       0x70

#define R0_NO_CACHE     0x0100                  /* options of reads and writes */
#define R0_SWAPPER      0x1000
#define R0_MM           0x8000
#define OPEN_COMMIT     0x4000
#define OPEN_ALIAS_HINT 0x0400
#define FIND_RESTART    0x40
#define CLOSE_LEVEL4    2
#define VOL_DISCARD     1
#define VOL_REMOUNT     2
#define GDF_EXTENDED    1                       /* GetDiskInfo: more than 2 GB is fine */

#define ATTR_READONLY   0x01
#define ATTR_HIDDEN     0x02
#define ATTR_SYSTEM     0x04
#define ATTR_LABEL      0x08
#define ATTR_DIR        0x10
#define ATTR_ARCHIVE    0x20
#define PATH_WILD       0x80000000
#define PATH_KEEP_CASE  0x10000000
#define PATH_IS_LFN     0x04000000

#define MATCH_META      1                       /* IFSMgr_MetaMatch */
#define MATCH_NT        2

#pragma pack(push, 4)
struct find_data {
	u32 attr;
	u64 ctime, atime, mtime;                /* 100 ns since 1601, UTC; not aligned to 8 */
	u32 size_hi, size_lo;
	u32 reserved[2];
	u16 name[260];
	u16 alias[14];
};

struct file_info {
	u32 attr;
	u64 ctime, atime, mtime;                /* 100 ns since 1601, UTC; not aligned to 8 */
	u32 serial, size_hi, size_lo, links, id_hi, id_lo;
};
#pragma pack(pop)

#pragma pack(push, 1)
struct search {                                 /* FS_SearchFile: kept by the program between calls */
	u8 drive;
	u8 pattern[11];
	u8 attr;
	u32 pos;                                /* ours */
	u8 net[2], ifsmgr[2];
	u8 fattr;
	u16 time, date;
	u32 size;
	char name[13];
};
#pragma pack(pop)

struct share_mode {
	u32 user;
	void *cookie0, *cookie1;
	u16 mode, attr;
};

struct ifs_event {
	u32 reserved, handle, vm;
	void (__cdecl *func)(struct ifs_event *, struct ioreq *);
	u32 data;
	u8 flags, pad[3];
};
#define EVENT_NOT_NESTED 0x08
#define EVENT_NOT_CRIT  0x40

int __cdecl IFSMgr_MetaMatch(const u16 *pattern, const u16 *name, u32 flags);
u32 __cdecl UniToBCS(u8 *out, const u16 *in, u32 bytes, u32 max, u32 charset);
u32 __cdecl UniToUpper(u16 *out, const u16 *in, u32 bytes);
void __cdecl FcbToShort(u16 *out, const u16 *fcb, u32 meta);
int __cdecl ShortToFcb(u16 *fcb, const u16 *name, u32 bytes);
u32 __cdecl IFSMgr_Win32ToDosTime(u64 t);       /* (struct dos_time, in local time) */
u64 __cdecl IFSMgr_DosToWin32Time(u32 t);
u64 __cdecl IFSMgr_Get_NetTime(void);           /* low: seconds since 1970, UTC; high: milliseconds */
int __cdecl IFSMgr_CheckAccessConflict(u32 no_soft, struct share_mode *m, int (__cdecl *next)(struct share_mode *, void *),
				       void *cookie);
int __cdecl IFSMgr_LockFile(void **list, u32 off, u32 len, u32 pid, void *handle, u32 how);
int __cdecl IFSMgr_UnlockFile(void **list, u32 off, u32 len, u32 pid, void *handle, u32 how);
void __cdecl IFSMgr_RemoveLocks(void **list, u32 pid, void *handle);
int __cdecl IFSMgr_CheckLocks(void *list, u32 off, u32 len, u32 pid, void *handle, u32 how);
void __cdecl IFSMgr_ReassignLockFileInst(void *list, void *was, void *now);
void __cdecl IFSMgr_UnassignLockList(void *list);
void __cdecl IFSMgr_SchedEvent(struct ifs_event *, u32 ms);

void *__cdecl client_ds_dx(void *regs);          /* the DS:DX of who asks, flat */
u32 __cdecl ifs_version(void);
int __cdecl IFSMgr_RegisterMount(ifsfunc mount, u32 version, u32 is_default);

/* ---- IOS ---- */
struct ior {                                    /* an I/O request */
	u32 next;
	u16 func, status;
	u32 flags;
	void *callback;
	u32 start, start_hi;
	u32 count;
	void *buffer;
	u32 client, ios, port;
	u32 usage[5];
	u32 req_handle;
	struct vrp *vol;
	void *sgd;
	u8 sgds, drive;
	u16 ios1;
	u32 reserved[2];
};

enum { IOR_READ = 0, IOR_WRITE = 1, IOR_MEDIA_CHECK = 5, IOR_LOCK_MEDIA = 9, IOR_UNLOCK_MEDIA = 10, IOR_GEN_IOCTL = 0x0D, IOR_SCSI = 0x0F };

#define IORF_16BIT_IOCTL        0x00000010
#define IORF_HIGH_PRIORITY      0x00000001
#define IORF_BYPASS_VOLTRK      0x00000008
#define IORF_SYNC_COMMAND       0x00000100
#define IORF_DOUBLE_BUFFER      0x00000040
#define IORF_VERSION_002        0x00000400
#define IORF_CHAR_COMMAND       0x00000200      /* counts in bytes */
#define IORF_INHIBIT_GEOM       0x00004000
#define IORF_SRB_VALID          0x00008000
#define IORF_LOGICAL_START      0x00080000

struct vrp {                                    /* a volume, for IOS */
	u32 demand, event;
	u16 max_sgd, max_req;
	u32 delta_to_ior;
	u32 block_size;
	u32 fsd_hvol, fsd_entry;
	u32 device;
	u32 partition;
	u32 next, logical, reserved;
};

#define VRP_REMOVABLE           0x4000
#define VRP_EV_WRITE_PROTECTED  0x0040

#pragma pack(push, 1)
struct isp_iop {                                /* asks for an I/O packet */
	u16 func, result;
	u16 size;
	u32 delta;
	u8 *iop;
	u8 flags, pad;
};

struct isp_free {
	u16 func, result;
	void *p;
};

struct drp {                                    /* says who we are */
	char eyecatch[8];
	u32 lgn;
	void *aer, *ilb;
	char name[16];
	u8 revision;
	u32 feature;
	u16 requirements;
	u8 bus;
	u16 result;
	u32 reference;
	u8 reserved[6];
};
#pragma pack(pop)

struct ilb {                                    /* the services IOS gives us */
	void (__cdecl *service)(void *isp);
	void *dprintf;
	void (__cdecl *wait)(void);             /* a tenth of a second */
	void *internal;
	int (__cdecl *criteria)(struct ior *);
	int (__cdecl *int_criteria)(void *iop);
	u32 dvt, mem, enqueue, dequeue, reserved[2];
	u16 flags;
	u8 number, pad;
};

enum { ISP_CREATE_IOP = 2, ISP_DEALLOC_MEM = 4, ISP_MUST_SUCCEED = 2 };
#define DRP_FSD         0x04

u32 __cdecl ios_version(void);
void __cdecl IOS_Register(struct drp *);
void __cdecl ios_send(struct ior *, u32 device);
u32 __cdecl irq_on(void);
void __cdecl ios_send_scsi(struct ior *, void *bdd);
void __cdecl aer(void *aep);

#endif
