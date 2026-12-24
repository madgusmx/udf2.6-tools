/*
 * udf_bcache.h - Epoch-based block cache with non-blocking background commits
 *
 * Every change to the medium goes through this cache. Changes are kept in
 * RAM (file data may spill over to a local staging file) and a dedicated
 * writer thread commits them to the medium in sorted, merged, aligned,
 * sequential bursts. Optical drives stall on small or out-of-order writes;
 * this layer exists so they never see any.
 *
 * Epochs
 * ------
 * Dirty blocks belong to the current epoch. A commit "freezes" the current
 * epoch (a short, memory-only critical section) and opens the next one.
 * The writer thread then writes the frozen blocks without holding any lock.
 * Writing to a block that is frozen does not wait: the block is copied on
 * write and the new version belongs to the new epoch, while the frozen
 * version is still what reaches the medium in this commit.
 *
 * Commit order
 * ------------
 * Blocks carry a class. Classes are written in increasing order, with a
 * device barrier (fsync + SYNCHRONIZE CACHE) after file data and before the
 * integrity descriptor, so metadata never points at data that is not yet on
 * the medium. If any write of a class fails, the higher classes of that
 * epoch are not written; the unwritten blocks return to the current epoch
 * and are retried later with a growing back-off (never in a tight loop).
 *
 * Commit triggers
 * ---------------
 * The writer starts a commit when any of these holds (see udf_bc_config_t):
 * changes have been idle for idle_ms, the oldest uncommitted change is
 * max_age_ms old, dirty_trigger bytes are pending, someone called
 * udf_bc_sync()/udf_bc_kick(), a writer is throttled, or the cache is
 * being destroyed.
 *
 * Blocking rules
 * --------------
 * udf_bc_write*() never wait for the medium. The only waits are:
 *  - udf_bc_sync(), by definition;
 *  - udf_bc_throttle(), which callers invoke *before* taking their own
 *    locks, and which only waits when RAM and the spill file are both full
 *    (applications writing faster than the medium for longer than the
 *    staging area can absorb); also while commits fail, up to two
 *    minutes, then it returns the medium's error.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef UDF_BCACHE_H
#define UDF_BCACHE_H

#include <stddef.h>
#include <stdint.h>

#include "udf_dev.h"

typedef struct udf_bcache udf_bcache_t;

/* Block classes, in commit order. */
typedef enum udf_bc_class {
    UDF_BC_DATA = 0,    /* file contents */
    UDF_BC_META,        /* file entries, directories, metadata file */
    UDF_BC_MIRROR,      /* metadata mirror file */
    UDF_BC_BITMAP,      /* space bitmaps */
    UDF_BC_LVID,        /* logical volume integrity descriptor */
    UDF_BC_VAT,         /* virtual allocation table (append-only media) */
    UDF_BC_NCLASSES
} udf_bc_class_t;

/* Flags for udf_bc_write_partial() */
#define UDF_BC_F_NEW    0x1     /* block is freshly allocated: assume zeros, never read it */

typedef struct udf_bc_config {
    size_t      ram_limit;      /* dirty bytes kept in RAM before data spills (default 512 MiB) */
    size_t      clean_limit;    /* clean blocks kept as read cache (default 64 MiB) */
    unsigned    readahead;      /* on a miss, read up to this many blocks ahead (0 = automatic:
                                   128 on optical drives, where every command costs a seek; none
                                   elsewhere, where the kernel's page cache reads ahead) */
    const char *spill_dir;      /* directory for the spill file; NULL disables spilling */
    uint64_t    spill_limit;    /* max spill file size (default 16 GiB) */
    unsigned    idle_ms;        /* commit after this long without changes (default 5000) */
    unsigned    max_age_ms;     /* ... or when the oldest change is this old (default 30000) */
    size_t      dirty_trigger;  /* ... or when this many bytes are dirty (default 256 MiB) */
    size_t      max_run;        /* max bytes per device write (default 4 MiB) */
    unsigned    retry_min_ms;   /* first back-off after a failed commit (default 5000) */
    unsigned    retry_max_ms;   /* back-off ceiling (default 60000) */
    unsigned    throttle_fail_ms; /* a writer waits this long for a failing medium with the
                                     staging area full, then gets its error (default 120000) */

    /*
     * Called by the writer thread to start a commit. It must call
     * udf_bc_freeze() exactly once. A filesystem uses it to serialize its
     * in-RAM metadata into the cache (as UDF_BC_META.. blocks) and freeze,
     * all under its own lock, so the frozen epoch is a consistent snapshot.
     * NULL means: just freeze.
     */
    void      (*snapshot)(udf_bcache_t *bc, void *arg);
    void       *snapshot_arg;

    /*
     * Called by the writer thread, without any cache lock held, after an
     * epoch is fully on the medium. A filesystem uses it to make blocks it
     * freed in that epoch (or earlier) available for allocation again.
     */
    void      (*on_committed)(void *arg, uint64_t epoch);
    void       *on_committed_arg;

    /*
     * Called by the writer thread, without any cache lock held, once nothing
     * was written for close_idle_ms after a successful commit (once per such
     * quiet spell). A filesystem uses it to mark itself clean; what it writes
     * there is committed at once if it kicks the cache.
     */
    void      (*on_idle)(void *arg);
    void       *on_idle_arg;
    unsigned    close_idle_ms;  /* default 2000 */

    /* Read every write back from the medium and compare (FUA on optical
     * drives): 1 on, 0 off, -1 (default) on for optical media. A block that
     * reads back wrong counts as a failed write. UDF_BC_VERIFY_ONERROR: off
     * until a write or flush fails, then on for the rest of the mount (for
     * new media known to be good: faster, but a write the drive reports as
     * done and that cannot be read is not caught). */
    int         verify;
#define UDF_BC_VERIFY_ONERROR 2

    /*
     * Read turns (optical drives): one stream of reads (each read starting
     * near where the stream's last one ended) holds the drive while others
     * wait, so the laser is not sent back and forth between files read at
     * once. The stream reads ahead in large pieces into the cache during its
     * turn, and keeps it while it reads that from the cache. The turn ends
     * after read_slice_ms; earlier only when the stream got all it wanted
     * (udf_bc_stream_end: the end of a file) or was abandoned (nothing asked
     * for read_idle_ms). Small reads (directories, file entries) never wait.
     * read_turns: 1 on, 0 off, -1 (default) on for optical media.
     */
    int         read_turns;
    unsigned    read_slice_ms;      /* default 10000 */
    unsigned    read_idle_ms;       /* default 1000 */
    size_t      read_turn_ahead;    /* bytes read ahead by the stream holding the drive (default 4 MiB) */
    size_t      read_near;          /* bytes: a read this close to a stream's end continues it (default 2 MiB) */
    unsigned    read_small;         /* reads of at most this many blocks never wait (default 8) */

    /* Called (from the writer thread) for every run that fails to write. */
    void      (*on_error)(void *arg, uint64_t lba, uint32_t count, int err);
    void       *on_error_arg;
} udf_bc_config_t;

typedef struct udf_bc_stats {
    uint64_t dirty_blocks;      /* in the current epoch */
    uint64_t frozen_blocks;     /* being committed */
    uint64_t frozen_written;    /* of those, written already (perhaps not verified yet) */
    uint64_t ram_dirty_bytes;   /* dirty or frozen data held in RAM */
    uint64_t spill_bytes;       /* dirty or frozen data held in the spill file */
    int      verify;            /* written blocks are read back and compared */
    uint64_t clean_bytes;       /* read cache */
    uint64_t current_epoch;
    uint64_t committed_epoch;   /* highest epoch fully on the medium */
    uint64_t commits;
    uint64_t commit_errors;
    uint64_t blocks_committed;
    uint64_t throttle_waits;
} udf_bc_stats_t;

/* Fill cfg with the defaults described above. */
void udf_bc_default_config(udf_bc_config_t *cfg);

/* Create the cache and start its writer thread. Returns 0 or -errno. */
int  udf_bc_create(udf_dev_t *dev, const udf_bc_config_t *cfg, udf_bcache_t **out);

/*
 * Commit everything, stop the writer thread and free the cache.
 * Returns the result of the final commit (0 or -errno).
 */
int  udf_bc_destroy(udf_bcache_t *bc);

/* The first half of it: commit everything and stop the writer thread; only
 * the counters may be asked for afterwards, until udf_bc_destroy. */
int  udf_bc_finish(udf_bcache_t *bc);

/* Read count blocks (newest version: dirty, frozen, cached or medium). */
int  udf_bc_read(udf_bcache_t *bc, uint64_t lba, uint32_t count, void *buf);
/* Read turns: a stream of reads got all it wanted (a read reached the end of
 * a file, whose last block is end - 1). If it holds the drive, its turn ends
 * now: the others need not wait for read_idle_ms. */
void udf_bc_stream_end(udf_bcache_t *bc, uint64_t end);

/* Replace count whole blocks. Never waits for the medium. */
int  udf_bc_write(udf_bcache_t *bc, uint64_t lba, uint32_t count, const void *buf,
                  udf_bc_class_t cls);

/*
 * Modify len bytes at offset off inside one block. If the block is not in
 * the cache it is read from the medium first, unless UDF_BC_F_NEW is given.
 */
int  udf_bc_write_partial(udf_bcache_t *bc, uint64_t lba, uint32_t off, uint32_t len,
                          const void *buf, udf_bc_class_t cls, unsigned flags);

/*
 * Wait, if needed, until the staging area can take about `bytes` more data.
 * Call it before taking filesystem locks, never while holding one.
 */
/* 0, or the medium's error when commits have failed for two minutes with
 * the staging area full (the write must not be accepted into RAM) */
int udf_bc_throttle(udf_bcache_t *bc, size_t bytes);

/* Commit everything written so far and wait for it. Returns 0 or -errno. */
int  udf_bc_sync(udf_bcache_t *bc);

/* One block from the cache, or else read once from the medium (no retries,
 * even inside a damaged zone): rescuing data out of a failing area. */
int  udf_bc_rescue_read(udf_bcache_t *bc, uint64_t lba, void *buf);

/* Forget every cached and pending block in [lba, lba+count) without writing
 * it: a damaged zone whose contents were copied elsewhere. */
void udf_bc_discard(udf_bcache_t *bc, uint64_t lba, uint32_t count);

/* Write-once medium: commit blocks in address order only, no barriers but
 * the final one (the VAT, written last, commits the epoch). */
void udf_bc_set_append(udf_bcache_t *bc, bool on);

/* Ask for a commit as soon as possible, without waiting. */
void udf_bc_kick(udf_bcache_t *bc);

/*
 * Freeze the current epoch. Only valid inside the snapshot callback.
 * Returns the frozen epoch number, or 0 if nothing was dirty.
 */
uint64_t udf_bc_freeze(udf_bcache_t *bc);

void udf_bc_get_stats(udf_bcache_t *bc, udf_bc_stats_t *st);

/*
 * Tell the cache the filesystem holds changes that only its snapshot callback
 * serializes (space bitmaps, integrity descriptor...). The cache then treats
 * the current epoch as dirty: timers run, sync waits for a commit, and a
 * snapshot that ends up freezing nothing still completes the epoch.
 */
void udf_bc_note_pending(udf_bcache_t *bc);

/* The epoch that writes made now belong to. */
uint64_t udf_bc_current_epoch(udf_bcache_t *bc);

#endif /* UDF_BCACHE_H */
