/*
 * udf_mmc.h - SCSI MultiMedia Commands (MMC) for optical drives
 *
 * What the driver needs to know about a rewritable optical medium before it
 * writes: the current profile (DVD-RW restricted overwrite, DVD+RW, BD-RE...),
 * how the medium is formatted, and the physical write unit (packet or
 * cluster) that every write must cover completely and be aligned to.
 *
 * Written from the MMC-6 specification. Commands go through SG_IO on the
 * open file descriptor of the drive (/dev/srN or /dev/sgN).
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_MMC_H
#define UDF_MMC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* MMC profiles we know by name (GET CONFIGURATION, current profile) */
enum {
    MMC_PROF_NONE      = 0x0000,
    MMC_PROF_CD_ROM    = 0x0008,
    MMC_PROF_CD_R      = 0x0009,
    MMC_PROF_CD_RW     = 0x000A,
    MMC_PROF_DVD_ROM   = 0x0010,
    MMC_PROF_DVD_R     = 0x0011,
    MMC_PROF_DVD_RAM   = 0x0012,
    MMC_PROF_DVD_RW_RO = 0x0013,    /* restricted overwrite */
    MMC_PROF_DVD_RW_SEQ = 0x0014,   /* sequential recording */
    MMC_PROF_DVD_R_DL  = 0x0015,
    MMC_PROF_DVD_PLUS_RW = 0x001A,
    MMC_PROF_DVD_PLUS_R  = 0x001B,
    MMC_PROF_DVD_PLUS_R_DL = 0x002B,
    MMC_PROF_BD_ROM    = 0x0040,
    MMC_PROF_BD_R_SRM  = 0x0041,
    MMC_PROF_BD_R_RRM  = 0x0042,
    MMC_PROF_BD_RE     = 0x0043,
};

typedef struct udf_mmc_info {
    uint16_t profile;           /* current profile, MMC_PROF_* */
    bool     random_writable;   /* feature 0020h current: plain WRITE anywhere */
    bool     restricted_ovw;    /* feature 002Ch current (DVD-RW restricted overwrite) */

    /* READ DISC INFORMATION */
    uint8_t  disc_status;       /* 0 empty, 1 incomplete/appendable, 2 complete, 3 other */
    uint8_t  last_session_state;/* 0 empty, 1 incomplete, 2 reserved/damaged, 3 complete */
    bool     erasable;
    uint8_t  bg_format_status;  /* DVD+RW/BD background format: 0 none, 1 started, 2 in progress, 3 done */

    /* READ TRACK INFORMATION, track 1 */
    uint16_t track;             /* the track below: 1, or on write-once media the last one (the open one) */
    uint16_t sessions;
    uint32_t track_start;       /* first LBA of that track */
    uint32_t track_size;        /* blocks */
    uint32_t free_blocks;
    uint32_t next_writable;     /* valid if nwa_valid */
    bool     nwa_valid;
    bool     packet;            /* packet/incremental track */
    bool     fixed_packet;
    uint32_t packet_size;       /* fixed packet size in blocks (0 if none) */

    /* READ CAPACITY and READ FORMAT CAPACITIES */
    uint32_t capacity;          /* readable blocks (last LBA + 1) */
    uint32_t formatted_blocks;  /* current/maximum capacity descriptor */
    uint8_t  formatted_type;    /* descriptor type: 1 unformatted, 2 formatted, 3 none */

    /* derived */
    uint32_t write_unit;        /* blocks every write must cover, aligned to align_base */
    uint32_t align_base;        /* write units are counted from this LBA */
    bool     writable;          /* a medium this driver can write in place */
    bool     write_once;        /* DVD-R, DVD+R, BD-R, CD-R: recorded in order, never rewritten (VAT) */
    uint32_t cd_packet;         /* write-once CD: written in fixed packets of this many blocks */
    uint32_t cd_leadout;        /* CD-R/RW: last possible lead-out start (the physical end), 0 unknown */
    bool     quick_grow;        /* DVD-RW RO: format 13h (quick grow) offered: a closed disc can reopen */
    uint32_t full_blocks;       /* blocks of a full format (10h) the drive offers, 0 unknown */
    uint32_t nospare_blocks;    /* BD-RE: blocks of format 31h (no spare areas) offered, 0 none */
    bool     spare_areas;       /* BD-RE formatted with spare areas (fewer blocks than 31h offers):
                                   the drive verifies every write itself, at half the speed */
    bool     fully_formatted;   /* DVD-RW RO: readable over the whole full-format size (a full
                                   format was done): never quick grown, closed or reformatted */
    const char *why_not;        /* reason when !writable */
} udf_mmc_info_t;

/*
 * Send one command. dir: 0 none, 1 from device (read), 2 to device (write).
 * On a CHECK CONDITION, *sense_key/asc/ascq (if given) receive the sense
 * data. Returns 0, -EIO for a command the drive rejected, or a negative
 * errno from the ioctl.
 */
int udf_mmc_cmd(int fd, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf,
                size_t len, unsigned timeout_ms, uint8_t sense[3]);

/* Fill *info for the medium in the drive. Returns 0 or a negative errno. */
int udf_mmc_probe(int fd, udf_mmc_info_t *info);

/* "HL-DT-ST BD-RE BP40N GP01": the drive, as it names itself ("" if it does not). */
void udf_mmc_drive_name(int fd, char *out, size_t n);
/* The disc's media ID, as its maker recorded it (the same for a whole spindle): BD "RITEK
 * BR3", DVD+R "CMC MAG/M01", DVD-R its pre-pit ID, CD-R/RW "ATIP 97:24:01". Empty when the
 * drive does not say. */
void udf_mmc_media_id(int fd, uint16_t profile, char *out, size_t n);

/* Name of a profile, e.g. "BD-RE" ("unknown" if not known). */
const char *udf_mmc_profile_name(uint16_t profile);

/* Wait while the drive reports "becoming ready"/"operation in progress",
 * up to max_s seconds. 0, or -EIO with the sense in sense[] (may be NULL). */
int udf_mmc_wait_ready(int fd, unsigned max_s, uint8_t sense[3]);

/* Called every half a second by udf_mmc_wait_ready() while the drive works:
 * how much it says it has done, in 1/65536 (-1: it does not say). */
extern void (*udf_mmc_on_wait)(int done);

/* DVD-RW in restricted overwrite, quick formatted (intermediate state):
 * CLOSE SESSION makes the drive complete the disc so that any system reads
 * what is written (it pads a short disc to its minimum size). */
int udf_mmc_close_session(int fd, uint8_t sense[3]);

/* Write-once disc: close the open track, then the session; the disc stays
 * appendable (a new session can follow) and every system reads it. */
int udf_mmc_close_track_session(int fd, uint16_t track, uint8_t sense[3]);
/* READ TRACK INFORMATION: TRACK's next writable address. 0, -ENODATA (none), or -errno. */
int udf_mmc_next_writable(int fd, uint16_t track, uint32_t *nwa);
/* the gaps between the tracks up to TRACKS (closed sessions' run-out, lead-out,
 * lead-in): [start, end) pairs, at most MAX; returns how many */
int udf_mmc_track_gaps(int fd, uint16_t tracks, uint32_t (*gap)[2], int max);

/* The reverse: FORMAT UNIT 13h (quick grow) reopens a closed DVD-RW so that
 * it can be extended again; what is written stays. */
int udf_mmc_quick_grow(int fd, uint8_t sense[3]);

/* Limit the write speed to `x` times the medium's base speed (CD 176.4,
 * DVD 1385, BD 4495 kB/s): SET STREAMING, else SET CD SPEED. Some discs
 * are misidentified by drive firmware as faster than they are and burned
 * too fast, unusable; the driver writes at 4x unless told otherwise. */
int udf_mmc_set_write_speed(int fd, const udf_mmc_info_t *in, unsigned x, uint8_t sense[3]);
int udf_mmc_set_write_speed_kbs(int fd, const udf_mmc_info_t *in, uint32_t kbs, uint8_t sense[3]);
/* Read and write speeds together, kB/s (read 0xFFFFFFFF: as fast as it goes). */
int udf_mmc_set_speeds_kbs(int fd, const udf_mmc_info_t *in, uint32_t read_kbs, uint32_t write_kbs, uint8_t sense[3]);

/* Base speed (1x) of the medium in kB/s: CD 176, DVD 1385, BD 4495. */
unsigned udf_mmc_base_kbs(uint16_t profile);

/* The write speeds the drive offers for the loaded disc, in kB/s
 * (GET PERFORMANCE, write speed descriptors). Returns how many (<= max). */
int udf_mmc_write_speeds(int fd, unsigned *kbs, int max);

/* The write speed the drive reports as selected, in kB/s (mode page 2Ah). */
int udf_mmc_write_speed(int fd, unsigned *kbs);

/* Select incremental recording in the write parameters mode page (05h)
 * before the first write: variable packets (DVD-R), or fixed packets of
 * `packet` blocks (CD-R, blank CD-RW), which the drive addresses so that
 * the link blocks between packets stay invisible ("method 2"). */
int udf_mmc_set_incremental(int fd, uint32_t packet, uint8_t sense[3]);

/* CD-RW: BLANK, minimal (erases the table of contents; seconds). */
int udf_mmc_blank(int fd, uint8_t sense[3]);

/* CD-RW: FORMAT UNIT 10h, the whole disc in fixed packets of `packet`
 * blocks (a full format: about 20 minutes at 4x); afterwards it is written
 * in place, anywhere. */
int udf_mmc_format_packets(int fd, uint32_t packet, uint8_t sense[3]);

/* DVD-RW in sequential mode: FORMAT UNIT 15h ("DVD-RW Quick"), to restricted
 * overwrite in its intermediate state (seconds; as dvd+rw-format -force does):
 * written in order from then on, extended as it fills. ERASES the disc. */
int udf_mmc_format_dvdrw_quick(int fd, uint8_t sense[3]);

/* A DVD+RW never formatted: FORMAT UNIT 26h, Immed (as dvd+rw-format does). The
 * drive formats in the background and takes writes meanwhile: this returns
 * once it has begun (seconds). ERASES the disc. */
int udf_mmc_format_dvdplusrw(int fd, uint8_t sense[3]);

/* BD-RE: FORMAT UNIT 31h, the whole capacity without spare areas and
 * without certification (quick; the drive no longer verifies each write:
 * the driver does). ERASES the disc. *blocks receives the new capacity. */
int udf_mmc_format_bd_nospare(int fd, uint32_t *blocks, uint8_t sense[3]);

/* A full, certified format (BD-RE, DVD-RAM: FORMAT UNIT type 00h, the drive's
 * default spare areas, with certification): the drive writes and verifies the
 * whole surface, which can bring a worn or failing disc back. Hours. ERASES
 * the disc. *blocks receives the new capacity. */
int udf_mmc_format_full_certified(int fd, uint32_t *blocks, uint8_t sense[3]);

/* DVD+RW full format: type 26h, then waits until the background format is
 * complete (the whole disc written once), up to MAX_S seconds. ERASES it. */
int udf_mmc_format_dvdplusrw_full(int fd, unsigned max_s, uint8_t sense[3]);

#endif /* UDF_MMC_H */
