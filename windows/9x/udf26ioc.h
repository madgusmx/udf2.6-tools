/*
 * udf26ioc.h - what a Win32 program asks udf26.vxd through DeviceIoControl,
 * on a handle of CreateFile("\\\\.\\UDF26", ...): on Windows 95, 98 and ME,
 * which have no SCSI pass-through of their own, udf26-tools sends its
 * commands to the drive this way.
 */
#ifndef UDF26IOC_H
#define UDF26IOC_H

#define UDF26_IOC_VERSION  0x2600       /* out: the u32 UDF26_IOC_LEVEL */
#define UDF26_IOC_SCSI     0x2601       /* in: struct udf26_scsi (+ the data, dir 2); out: it (+ the data, dir 1) */
#define UDF26_IOC_CHANGED  0x2602       /* in: the u32 drive: what is on its disc was changed from outside */
#define UDF26_IOC_LEVEL    1

struct udf26_scsi {
	unsigned long drive;            /* 0: A:, 2: C: ... (a drive whose disc udf26.vxd knows) */
	unsigned long dir;              /* 0: no data, 1: from the drive, 2: to it */
	unsigned long len;              /* bytes of data */
	unsigned long seconds;          /* how long it may take */
	unsigned long status;           /* out: 0 done; 1 failed (sense); 2 too much at once; 3 no such drive; 4 busy */
	unsigned long sense;            /* out: key << 16 | code << 8 | qualifier, or 0 */
	unsigned char cdb_len;
	unsigned char cdb[16];
	unsigned char pad[3];
};

#endif
