/*
 * udf_dev.h - Block device layer
 *
 * Thin, thread-safe access to the underlying medium (image file, block
 * device such as a USB stick, or optical drive) in units of UDF logical
 * blocks. All I/O uses pread/pwrite, so any number of threads may read
 * while the commit thread writes, without sharing a file offset.
 *
 * Design notes:
 *  - Retries are deliberately bounded (default 2). Scratched discs and
 *    unreliable drives tend to lock up when pushed with many retries, and
 *    a disc can be lost for good after 10-15 attempts.
 *  - The simulated-throughput and fault-injection fields exist for tests
 *    and benchmarks; they are inert when left at zero.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_DEV_H
#define UDF_DEV_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "udf_mmc.h"
#include "udf_crypt.h"

typedef enum udf_dev_kind {
    UDF_DEV_IMAGE = 0,      /* regular file */
    UDF_DEV_BLOCK,          /* block device (USB stick, disk, partition) */
    UDF_DEV_OPTICAL         /* CD/DVD/BD drive (SCSI/MMC, e.g. /dev/sr0) */
} udf_dev_kind_t;

enum udf_dev_op { UDF_DEV_OP_READ = 0, UDF_DEV_OP_WRITE, UDF_DEV_OP_SYNC };

/* Injected faults (tests): blocks [start + k*period, start + k*period + len)
 * for k = 0 .. count-1 (count 1: one range). A radial scratch is a few
 * blocks failing every turn: len = blocks hit per turn, period = blocks per
 * turn, count = turns crossed. */
enum { UDF_FAULT_READ = 1, UDF_FAULT_WRITE = 2, UDF_FAULT_CORRUPT = 4,    /* CORRUPT: writes "succeed", data stored wrong */
       UDF_FAULT_TORN = 8 };    /* a write cut short by a power failure: unreadable until written again whole */
typedef struct udf_fault {
    uint64_t start;
    uint32_t len, period, count;
    uint8_t  ops;
} udf_fault_t;
#define UDF_DEV_MAX_FAULTS 16

typedef struct udf_dev {
    int             fd;
    udf_dev_kind_t  kind;
    bool            read_only;
    uint32_t        block_size;     /* UDF logical block size in bytes */
    uint64_t        total_blocks;   /* medium size in blocks */
    uint64_t        write_end;      /* write-once disc: end of what can still be recorded (0: unknown) */
    uint32_t        write_unit;     /* physical write unit in blocks (1, 16 for DVD, 32 for BD) */
    uint32_t        align_shift;    /* write units start at LBAs = -align_shift (mod write_unit) */
    unsigned        max_retries;    /* extra attempts after a failed I/O (default 2) */

    /* Optical drives: what the drive reported when opened */
    bool            have_mmc;       /* I/O goes through SG_IO READ/WRITE (10) */
    udf_mmc_info_t  mmc;
    atomic_uint_fast32_t max_xfer;      /* blocks per SCSI command (halved when the drive refuses more) */
    uint8_t         last_sense[3];  /* key, ASC, ASCQ of the last failed command */
    bool            seq_grow;       /* written in order: quick-formatted DVD-RW */
    bool            write_once;     /* written in order, never rewritten: DVD-R, DVD+R, BD-R (or an image of one) */
    uint64_t        last_recorded;  /* write-once disc: last readable recorded block + 1; 0 = unknown */
    uint64_t        session_start;  /* write-once disc: first block of the open session */
    uint32_t        gaps[99][2];    /* write-once disc: gaps between sessions [start, end), never read */
    unsigned        ngaps;
    uint32_t        link_gap;       /* write-once disc: blocks left free after each commit, where the
                                       drive may put a linking block when it stops writing (DVD-R: 16) */
    bool            link_said;
    atomic_uint_fast64_t seq_end;   /* first block never written (seq_grow) */
    atomic_uint_fast64_t blocks_filled; /* zeros written to close gaps (seq_grow) */

    /* Test/benchmark hooks (0 = disabled) */
    uint64_t        sim_write_bps;  /* simulate a medium that writes this many bytes/s */
    uint64_t        fault_start;    /* writes touching [fault_start, fault_end) fail with EIO */
    uint64_t        fault_end;
    /* Damaged zones: discarded skip units (sorted, merged). The drive is
     * never asked for a block in them: reads and writes fail at once. */
    struct udf_zone { uint64_t start, len; } *zones;
    unsigned        nzones, zones_cap;
    atomic_uint_fast64_t zone_refusals; /* I/O refused without asking the drive */

    udf_fault_t     faults[UDF_DEV_MAX_FAULTS];
    unsigned        nfaults;
    atomic_uint_fast64_t fault_hits;    /* commands that touched an injected fault */
    bool            fill_unreadable;    /* fsck.udf26: part of a write unit is written and the rest cannot be read
                                           (a write cut short by a power failure): what is unreadable becomes zeros */
    uint32_t        read_delay_us;      /* tests: each read of a file or block device takes this long (a drive's latency) */
    uint64_t        unreadable[32];     /* blocks a slow rescue pass gave up on (this mount): not tried again */
    unsigned        nunreadable;
    atomic_uint_fast64_t blocks_verified; /* blocks read back after a write and found right */
    atomic_uint_fast64_t verify_errors;   /* blocks read back different from what was written */
    void          (*trace)(void *arg, int op, uint64_t lba, uint32_t count, const void *buf);
    void           *trace_arg;

    /* Encrypted medium (LUKS2): the device shows the decrypted area, from
     * crypt_off on, as blocks 0..total_blocks-1; NULL xts: a plain medium */
    udf_xts_t      *xts;
    uint64_t        crypt_off;      /* blocks of the medium before the encrypted area */
    uint32_t        crypt_unit;     /* encryption unit (LUKS2 sector size), bytes */
    uint64_t        crypt_tweak;    /* the segment's iv_tweak */

    /* The medium or the drive gone (disc taken out, USB drive unplugged):
     * the drive is released (its tray can be opened) and the same disc is
     * waited for, at its path or in another drive, recognized by the
     * fingerprint of its primary volume descriptor; then work goes on. */
    char           *path;           /* as opened */
    char            node[24];       /* where the disc is now, when it came back elsewhere ("": at path) */
    char            drive[48];      /* optical: the drive, as it names itself */
    char            media_id[40];   /* optical: the disc's media ID (udf_mmc_media_id), or empty */
    /* the write speed rule this disc is written with: the global one, or
     * the one saved for its media ID (udf_dev_save_speed) */
    unsigned        spd_x, spd_improve;
    bool            spd_auto, spd_saved;    /* spd_saved: it came from the media speeds file */
    pthread_mutex_t absent_mu;
    bool            absent_mu_ok;
    atomic_bool     absent;         /* released, waiting for the medium */
    atomic_bool     stop_waiting;   /* unmounting: wait no more */
    atomic_bool     abandoned;      /* unmounting, and it did not come back: every command fails at once */
    bool            other_said;     /* told that its drive holds another disc */
    atomic_uint     generation;     /* +1 each time the medium comes back */
    unsigned        wait_medium_s;  /* writes wait this long for the medium (0: no limit; default 3600) */
    unsigned        wait_read_s;    /* an application's read waits this long (default 120) */
    bool            have_ident;
    uint64_t        ident_lba;      /* block of the primary volume descriptor */
    uint8_t         ident[32];      /* its SHA-256 */
    atomic_uint_fast64_t absences, comebacks;
    uint64_t        sim_gone_after; /* tests: after this many writes the medium goes away ... */
    unsigned        sim_gone_s;     /* ... for this long (UDF_TEST_GONE=WRITES:SECONDS) */
    uint64_t        sim_gone_until; /* monotonic ns */
    bool            sim_gone_other; /* ... and comes back as another disc (UDF_TEST_GONE=W:S:other) */
    atomic_uint_fast64_t nwa_jump;      /* write-once disc back: the drive recorded up to here before it went */

    /* Statistics */
    atomic_uint_fast64_t reads, writes, blocks_read, blocks_written, errors, syncs;
    atomic_uint_fast64_t ns_read, ns_write, ns_sync;    /* time spent in the medium */
} udf_dev_t;

/* The first write unit that starts at `lba` or after it. Units are not always
 * counted from block 0: a CD counts its packets from the start of the track,
 * and a later session starts anywhere. */
static inline uint64_t udf_dev_unit_up(const udf_dev_t *dev, uint64_t lba)
{
    uint64_t wu = dev->write_unit ? dev->write_unit : 1, sh = dev->align_shift;
    return (lba + sh + wu - 1) / wu * wu - sh;
}

/*
 * Open a medium. block_size is the UDF logical block size (normally 2048).
 * Returns 0 or a negative errno.
 */
/* Optical write speed, in multiples of the medium's base speed, set when a
 * drive is opened for writing. By default (udf_dev_write_speed_auto) the
 * slowest speed the drive offers for the disc, whatever it is; set
 * udf_dev_write_speed_x (and clear _auto) to write at the fastest offered
 * speed up to it; 0 leaves the choice to the drive. */
extern unsigned udf_dev_write_speed_x;
/* Tests: a write-once image leaves this many blocks free after each commit,
 * as a DVD-R in a drive does for its linking block (0: none) */
extern unsigned udf_dev_test_link_gap;

extern bool     udf_dev_write_speed_auto;
/* N > 0: N steps above the slowest speed offered (the 4x cap of DVD and BD
 * then does not apply; a chosen speed still does) */
extern unsigned udf_dev_write_speed_improve;

/* Write speeds by media ID (Linux): a disc whose media ID has a line in
 * ~/.config/udf26/media-speeds (or $XDG_CONFIG_HOME/udf26/, then
 * /etc/udf26/media-speeds) is written at that speed when no speed was
 * chosen for this run. With udf_dev_save_speed, the speed used is saved for
 * the disc's media ID when it unmounts with no failed or wrong write. A
 * saved speed under which a write fails or reads back wrong is taken out
 * of the file (each faster speed is on trial until a clean unmount). */
extern bool     udf_dev_save_speed;
/* At the end of a mount that wrote to an optical disc: save, keep or drop
 * the speed of its media ID, as said above (called by udf_vol_close) */
void udf_dev_media_speed_done(const udf_dev_t *dev);

/* Apply that rule to an open drive (done by udf_dev_open for writing).
 * Returns 0, or -EROFS (m->why_not set) when the drive offers no speed
 * within the limit. */
int udf_dev_limit_write_speed(int fd, udf_mmc_info_t *m, unsigned x);

/* The block of the volume's primary volume descriptor and its contents: the
 * fingerprint by which a disc that went away is recognized when it comes back. */
void udf_dev_set_identity(udf_dev_t *dev, uint64_t lba, const void *block);
/* Unmounting: a medium that is gone is waited for at most 5 more minutes. */
void udf_dev_stop_waiting(udf_dev_t *dev);
/* This thread writes (the cache's writer): a medium that went away is waited
 * for the long time (wait_medium_s), not an application read's wait_read_s. */
void udf_dev_thread_patient(bool on);
int  udf_dev_open(udf_dev_t *dev, const char *path, bool read_only, uint32_t block_size);
/* DVD-RW written in order: close the session so that any system reads it
 * (see udf_mmc_close_session). 0 if there is nothing to close. */
int  udf_dev_close_disc(udf_dev_t *dev);

void udf_dev_close(udf_dev_t *dev);

/* Read/write count blocks starting at lba. Return 0 or a negative errno. */
int  udf_dev_read(udf_dev_t *dev, uint64_t lba, uint32_t count, void *buf);
/* One block, one attempt, no retries, even inside a damaged zone (rescue). */
int  udf_dev_rescue_read(udf_dev_t *dev, uint64_t lba, void *buf);
/* count blocks with one command and no retries: 0 or the error. */
int  udf_dev_read_once(udf_dev_t *dev, uint64_t lba, uint32_t count, void *buf);
/* The block that failed this thread's last command, if known (else ~0). */
uint64_t udf_dev_bad_lba(void);
int  udf_dev_write(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *buf);

/*
 * Make everything written so far durable: fsync, plus SCSI SYNCHRONIZE
 * CACHE on optical drives (flushes the drive's own write buffer).
 */
int  udf_dev_sync(udf_dev_t *dev);
/* Read [lba, lba+count) back from the medium itself (FUA on optical drives;
 * call after udf_dev_sync) and compare with `expect`; `scratch` holds count
 * blocks. -EIO on a difference, *bad = the first wrong block. */
int  udf_dev_verify_ex(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *expect, uint8_t *scratch,
                       uint64_t *bad, bool fua);
int  udf_dev_verify(udf_dev_t *dev, uint64_t lba, uint32_t count, const void *expect, uint8_t *scratch,
                    uint64_t *bad);

/*
 * Treat the medium as write-once: blocks below `written` exist and can never
 * be written again (-EPERM); writes past the written area fill the gap with zeros
 * first; reads past it give zeros. total_blocks may grow the medium (an
 * image file of a write-once disc holds only what is written).
 */
void udf_dev_set_write_once(udf_dev_t *dev, uint64_t written, uint64_t total_blocks);

/* Tests: add an injected fault (see udf_fault_t). Returns 0, or -ENOSPC
 * when the table is full. udf_dev_open also reads them from the
 * environment: UDF_FAULTS="r:START+LEN,w:START+LEN/PERIODxCOUNT,rw:...,c:..."
 * (r read, w write, rw both, c corrupt writes). */
int udf_dev_add_fault(udf_dev_t *dev, uint64_t start, uint32_t len, uint32_t period, uint32_t count, uint8_t ops);

/* Size of a skip unit in blocks: the area discarded around a failure, of
 * about the same physical size on every medium (CD 1 MiB, DVD 6 MiB, BD
 * 25 MiB; 1 MiB elsewhere), a multiple of the write unit. */
/* What a failed command means (from its sense data). */
enum { UDF_FAIL_OTHER, UDF_FAIL_MEDIUM, UDF_FAIL_REFUSED };
int  udf_dev_failure_kind(const uint8_t sense[3]);
/* Sense (key, ASC, ASCQ) of the last failed command on the calling thread. */
void udf_dev_thread_sense(uint8_t out[3]);

/* Blocks in damaged zones, in all. */
uint64_t udf_dev_zone_blocks(const udf_dev_t *dev);
uint32_t udf_dev_skip_unit(const udf_dev_t *dev);

/* The skip unit holding `lba`: its first block. */
uint64_t udf_dev_unit_start(const udf_dev_t *dev, uint64_t lba);

/* Damaged zones: add [start, start+len) (merged with its neighbours), and
 * whether [lba, lba+count) touches one. */
int  udf_dev_add_zone(udf_dev_t *dev, uint64_t start, uint64_t len);
bool udf_dev_in_zone(const udf_dev_t *dev, uint64_t lba, uint64_t count);

/*
 * Encrypted media (LUKS2, see udf_crypt.h). udf_dev_open finds a LUKS2
 * header at the start of the medium and opens it with the passphrase set
 * here, or with a volume key it already found for the same medium in this
 * process; without either it fails with -ENOKEY, with a wrong passphrase
 * -EACCES (udf_dev_crypt_why() says more).
 */
void udf_dev_set_passphrase(const char *pass, size_t len);
const char *udf_dev_crypt_why(void);
/* udf_dev_open with the passphrase asked for when the medium needs one:
 * from keyfile (whole contents; "-" standard input) or the terminal, three
 * tries at the terminal. */
int udf_dev_open_ask(udf_dev_t *dev, const char *path, bool read_only, uint32_t block_size, const char *keyfile);
/* Opens on this thread show the medium as it is, header and all (no unlocking). */
void udf_dev_set_raw(bool raw);
/* Find the volume key of the encrypted medium at path (asking for the
 * passphrase as udf_dev_open_ask) and keep it for later opens in this
 * process. 0 (also for a plain medium), or -errno with udf_dev_crypt_why(). */
int udf_dev_unlock(const char *path, const char *keyfile);
/* After udf_dev_unlock: the volume key and layout found for path (for
 * handing them to the kernel module). 0, or -ENOKEY. Wipe *out after use. */
int udf_dev_volume_key(const char *path, udf_luks2_t *out);
/* Is the medium at path encrypted (LUKS)? 1, 0, or -errno. */
int udf_dev_is_encrypted(const char *path);
/* Write a new LUKS2 header on the medium at path (erasing it) with the
 * passphrase set by udf_dev_set_passphrase; later opens in this process use
 * the new volume key. *data_off gets the blocks before the encrypted area. */
int udf_dev_encrypt(const char *path, uint32_t block_size, const udf_luks2_params_t *prm, uint64_t *data_off);

/* One line of I/O statistics (counts, blocks, time) into buf. */
void udf_dev_stats(const udf_dev_t *dev, char *buf, size_t len);

/*
 * Make the kernel read an optical disc anew (its size and its blocks)
 * after it changed under it: removes the SCSI device and scans its host
 * again (root). No eject. *bytes (if given) receives the size the kernel
 * sees now. Returns 0, -EACCES without permission (*host is set to say
 * what to run), -ENOTSUP for a device that is not /dev/srN.
 */
int udf_dev_kernel_reread(const char *path, uint64_t *bytes, unsigned *host);

/*
 * Where is this device (or a partition of it), or this image file, mounted?
 * Writes "DIRECTORY (DEVICE)" to where and returns 1; 0: nowhere we can see.
 * An automounter that keeps every disc "mounted" while nobody uses it (subfs
 * of SuSE 9 and 10, supermount of Mandrake) does not count; with release it
 * is unmounted, for who is going to write the medium by itself, and counts
 * only if it cannot be: somebody is in there.
 */
int udf_dev_mounted_on(const char *path, int release, char *where, size_t size);
/* Number of the module's packet device (/dev/pktwriteN) on this drive, -1 if none. */
int udf_dev_packet_device(const char *path);

/* "srN" of a path to an optical drive (symlinks followed). */
const char *udf_dev_sr_name(const char *path);

/* Eject the disc (unlocks the tray first). */
int udf_dev_eject(const char *path);

/*
 * Prepare an optical disc for being written in place, saying so: a BD-RE
 * with spare areas (the drive's defect table) is formatted without them
 * (31h: the driver verifies every write and sets damaged zones aside
 * itself, at twice the speed); a DVD-RW in sequential mode is
 * quick-formatted to restricted overwrite (15h); a DVD+RW never formatted gets
 * its first format (26h, finished by the drive in the background). ERASES the disc. Returns 1 when
 * it formatted, 0 when there was nothing to do, a negative errno on
 * failure. Afterwards udf_dev_spare_done() must run once the disc is no
 * longer used.
 */
int udf_dev_remove_spare(const char *path, const char *who);

/*
 * The full format of a rewritable disc (mkudf26 --full-format, udf26-tools
 * format --full-format): the drive writes the whole surface once, which can
 * bring a worn disc back. BD-RE: certified (00h), then without spare areas
 * (31h), hours; DVD-RAM: certified (00h), hours; DVD+RW: 26h, waiting until
 * the drive has written it all; DVD-RW: restricted overwrite in packets of
 * 16 blocks, the whole disc (15-30 min); CD-RW: fixed packets of 32 blocks
 * (~20 min). ERASES the disc. Returns 1 when it formatted (then
 * udf_dev_spare_done() as after udf_dev_remove_spare), 0 when the disc is
 * not one of those, a negative errno on failure.
 */
int udf_dev_format_full(const char *path, const char *who);

/*
 * After the spare areas were removed the kernel still has the old size and
 * the old place of every block: it is made to read the disc anew (root);
 * when that cannot be done, the disc is ejected and the user asked to put
 * it back, unless noeject (drives that throw the tray, tests): then only
 * what to do is said. Returns 0, or -1 when the user must still act.
 */
int udf_dev_spare_done(const char *path, const char *who, bool noeject);

#endif /* UDF_DEV_H */
