/*
 * bcache.c - Epoch-based block cache with non-blocking background commits
 *
 * See include/udf_bcache.h for the model. Implementation notes:
 *
 *  - One mutex (bc->mu) protects every structure here. It is held only for
 *    memory operations and, when file data spills over, for short pwrites
 *    to the local staging file. It is never held during medium I/O.
 *  - Each cached block is an entry. The hash table maps an LBA to its
 *    newest version. An entry is CLEAN (equal to the medium), DIRTY
 *    (changed in the current epoch) or FROZEN (part of the epoch being
 *    committed). FROZEN entries are immutable: a write to one creates a new
 *    DIRTY entry that replaces it in the hash ("detaching" the frozen one),
 *    so the writer thread can read frozen data without locking.
 *  - Only the writer thread frees frozen entries, after the commit.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* failed attempts before giving up, however much time has passed */
#define MIN_TRIES 6

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "udf_bcache.h"

#define MiB (1024ull * 1024ull)
#define GiB (1024ull * MiB)
/* more than any optical drive's buffer (2-8 MiB) */
#define VERIFY_FUA_TAIL (16 * MiB)
#define MAX_MISS_RUN 256            /* blocks per medium read on a cache miss */
#define MAX_INFLIGHT 16             /* medium reads in progress that others wait for */

enum { ST_CLEAN = 0, ST_DIRTY, ST_FROZEN };

typedef struct bc_entry {
    uint64_t         lba;
    struct bc_entry *hnext;         /* hash chain */
    struct bc_entry *lprev, *lnext; /* clean LRU list */
    uint8_t         *data;          /* contents in RAM, or NULL if spilled */
    int64_t          slot;          /* spill slot, or -1 */
    uint8_t          cls;
    uint8_t          state;
    bool             in_hash;
    bool             failed;        /* writer only: this block was not written */
} bc_entry_t;

typedef struct {
    bc_entry_t **v;
    size_t       n, cap;
} entvec_t;

struct udf_bcache {
    udf_dev_t       *dev;
    udf_bc_config_t  cfg;
    uint32_t         bs;

    pthread_mutex_t  mu;
    pthread_cond_t   writer_cv;     /* wakes the writer thread */
    pthread_cond_t   done_cv;       /* a commit finished (sync waiters) */
    pthread_cond_t   space_cv;      /* staging space was released (throttled writers) */
    pthread_cond_t   read_cv;       /* a medium read finished (readers waiting for its blocks) */
    /* Medium reads in progress, [s, e): a reader that needs one of these
     * blocks waits for it instead of reading it again. FUSE sends several
     * reads of a file at once; without this they overlap (each with its own
     * read-ahead), the drive reads much of the data twice and its laser goes
     * back and forth. */
    struct { uint64_t s, e; } inflight[MAX_INFLIGHT];
    unsigned         ninflight;
    /* Read turns (cfg.read_turns): the stream holding the drive */
    bool             turn_held;
    uint64_t         turn_end;      /* where the holder's last read ended */
    uint64_t         turn_start_ms, turn_last_ms;
    unsigned         turn_waiting;  /* readers waiting for the drive */
    uint64_t         turns, turn_waits;
    pthread_t        thread;
    bool             thread_started;

    /* LBA -> newest entry */
    bc_entry_t     **htab;
    size_t           hsize, hcount;

    /* clean read cache, most recently used first */
    bc_entry_t      *lru_head, *lru_tail;
    uint64_t         clean_bytes;

    entvec_t         cur;           /* DIRTY entries of the current epoch */
    entvec_t         frozen;        /* entries of the epoch being committed */
    uint64_t         cur_epoch;
    uint64_t         frozen_epoch;
    uint64_t         committed_epoch;   /* highest epoch fully on the medium */
    uint64_t         done_epoch;        /* highest epoch whose commit was attempted */
    uint64_t         sync_req;          /* highest epoch someone is waiting for */
    int              last_err;
    uint64_t         last_err_epoch;
    bool             failing;           /* the last commit attempt failed */
    unsigned         fail_streak;       /* failed commit attempts in a row */

    uint64_t         cur_bytes;         /* bytes dirty in the current epoch */
    uint64_t         ram_dirty_bytes;   /* dirty + frozen data held in RAM */
    uint64_t         first_dirty_ms, last_write_ms;
    uint64_t         retry_at_ms;
    unsigned         backoff_ms;

    /* spill-over file for file data */
    int              spill_fd;
    bool             spill_failed;
    int64_t         *spill_free;
    size_t           spill_nfree, spill_freecap;
    int64_t          spill_next;
    uint64_t         spill_used;

    uint64_t         evict_gen;     /* bumped whenever an entry leaves the hash */
    unsigned         throttled;
    bool             stop, kick, in_snapshot, writer_exited;
    bool             idle_due;      /* on_idle is owed once idle_at_ms passes quietly */
    uint64_t         idle_at_ms;
    bool             append;        /* write-once medium: commit in address order */
    bool             ext_pending;   /* filesystem changes not yet serialized */

    uint8_t         *scratch;       /* one block, used under mu */
    uint8_t         *scratch2;      /* one block, used under mu */
    uint8_t         *runbuf;        /* writer thread only */
    uint8_t         *vbuf;          /* read-back buffer for verification (NULL: no verification) */
    atomic_bool      verify_now;    /* read writes back (verify on, or onerror after a failure) */
    size_t           runbuf_blocks;

    uint64_t         commits, commit_errors, blocks_committed, throttle_waits;
    atomic_uint_fast64_t frozen_written;        /* blocks of the frozen epoch written so far */
};

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

/* the clock of the timed waits: one nobody sets, if the threads can wait by it
 * (not before glibc 2.3.3: Debian 3.1) */
#ifdef UDF_NO_CONDCLOCK
#define BC_CLOCK CLOCK_REALTIME
#else
#define BC_CLOCK CLOCK_MONOTONIC
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(BC_CLOCK, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void cond_wait_until(pthread_cond_t *cv, pthread_mutex_t *mu, uint64_t deadline_ms)
{
    struct timespec ts = { (time_t)(deadline_ms / 1000), (long)(deadline_ms % 1000) * 1000000L };
    pthread_cond_timedwait(cv, mu, &ts);
}

static int vec_push(entvec_t *v, bc_entry_t *e)
{
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 1024;
        bc_entry_t **nv = realloc(v->v, cap * sizeof(*nv));
        if (!nv)
            return -ENOMEM;
        v->v = nv;
        v->cap = cap;
    }
    v->v[v->n++] = e;
    return 0;
}

/* --- hash table --- */

static size_t hidx(const udf_bcache_t *bc, uint64_t lba)
{
    return (size_t)((lba * 0x9E3779B97F4A7C15ull) >> 17) & (bc->hsize - 1);
}

static bc_entry_t *h_find(udf_bcache_t *bc, uint64_t lba)
{
    for (bc_entry_t *e = bc->htab[hidx(bc, lba)]; e; e = e->hnext)
        if (e->lba == lba)
            return e;
    return NULL;
}

static void h_grow(udf_bcache_t *bc)
{
    size_t nsize = bc->hsize * 2;
    bc_entry_t **nt = calloc(nsize, sizeof(*nt));
    if (!nt)
        return;                     /* keep the old table; chains just get longer */
    bc_entry_t **old = bc->htab;
    size_t osize = bc->hsize;
    bc->htab = nt;
    bc->hsize = nsize;
    for (size_t i = 0; i < osize; i++) {
        for (bc_entry_t *e = old[i], *next; e; e = next) {
            next = e->hnext;
            size_t k = hidx(bc, e->lba);
            e->hnext = nt[k];
            nt[k] = e;
        }
    }
    free(old);
}

static void h_insert(udf_bcache_t *bc, bc_entry_t *e)
{
    if (bc->hcount >= bc->hsize)
        h_grow(bc);
    size_t k = hidx(bc, e->lba);
    e->hnext = bc->htab[k];
    bc->htab[k] = e;
    e->in_hash = true;
    bc->hcount++;
}

static void h_remove(udf_bcache_t *bc, bc_entry_t *e)
{
    bc_entry_t **pp = &bc->htab[hidx(bc, e->lba)];
    while (*pp && *pp != e)
        pp = &(*pp)->hnext;
    if (*pp) {
        *pp = e->hnext;
        bc->hcount--;
    }
    e->hnext = NULL;
    e->in_hash = false;
    bc->evict_gen++;
}

/* --- clean LRU --- */

static void lru_unlink(udf_bcache_t *bc, bc_entry_t *e)
{
    if (e->lprev) e->lprev->lnext = e->lnext; else bc->lru_head = e->lnext;
    if (e->lnext) e->lnext->lprev = e->lprev; else bc->lru_tail = e->lprev;
    e->lprev = e->lnext = NULL;
}

static void lru_push_head(udf_bcache_t *bc, bc_entry_t *e)
{
    e->lprev = NULL;
    e->lnext = bc->lru_head;
    if (bc->lru_head) bc->lru_head->lprev = e; else bc->lru_tail = e;
    bc->lru_head = e;
}

static void lru_trim(udf_bcache_t *bc)
{
    while (bc->clean_bytes > bc->cfg.clean_limit && bc->lru_tail) {
        bc_entry_t *e = bc->lru_tail;
        lru_unlink(bc, e);
        h_remove(bc, e);
        bc->clean_bytes -= bc->bs;
        free(e->data);
        free(e);
    }
}

/* --- spill file --- */

static int64_t spill_alloc(udf_bcache_t *bc)
{
    if (!bc->cfg.spill_dir || bc->spill_failed)
        return -1;
    if (bc->spill_used + bc->bs > bc->cfg.spill_limit)
        return -1;
    if (bc->spill_fd < 0) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/udf-fuse-spill-XXXXXX", bc->cfg.spill_dir);
        bc->spill_fd = mkostemp(path, O_CLOEXEC);
        if (bc->spill_fd < 0) {
            bc->spill_failed = true;
            return -1;
        }
        unlink(path);               /* anonymous: vanishes when we exit */
    }
    bc->spill_used += bc->bs;
    if (bc->spill_nfree > 0)
        return bc->spill_free[--bc->spill_nfree];
    return bc->spill_next++;
}

static void spill_release(udf_bcache_t *bc, int64_t slot)
{
    if (slot < 0)
        return;
    bc->spill_used -= bc->bs;
    if (bc->spill_nfree == bc->spill_freecap) {
        size_t cap = bc->spill_freecap ? bc->spill_freecap * 2 : 1024;
        int64_t *nf = realloc(bc->spill_free, cap * sizeof(*nf));
        if (!nf)
            return;                 /* leak one slot rather than fail */
        bc->spill_free = nf;
        bc->spill_freecap = cap;
    }
    bc->spill_free[bc->spill_nfree++] = slot;
}

static int spill_io(udf_bcache_t *bc, bool write, int64_t slot, void *buf)
{
    off_t off = (off_t)slot * bc->bs;
    size_t done = 0;
    while (done < bc->bs) {
        ssize_t n = write ? pwrite(bc->spill_fd, (uint8_t *)buf + done, bc->bs - done, off + done)
                          : pread(bc->spill_fd, (uint8_t *)buf + done, bc->bs - done, off + done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? -errno : -EIO;
        done += (size_t)n;
    }
    return 0;
}

/* Copy an entry's contents into buf. */
static int entry_load(udf_bcache_t *bc, const bc_entry_t *e, void *buf)
{
    if (e->data) {
        memcpy(buf, e->data, bc->bs);
        return 0;
    }
    return spill_io(bc, false, e->slot, buf);
}

/* Release an entry that is no longer referenced (dirty/frozen accounting). */
static void entry_free_dirty(udf_bcache_t *bc, bc_entry_t *e)
{
    if (e->data)
        bc->ram_dirty_bytes -= bc->bs;
    spill_release(bc, e->slot);
    free(e->data);
    free(e);
}

/*
 * Give entry e (fresh, clean or a new COW copy, not yet dirty) the full-block
 * contents src as dirty data. File data spills to the staging file when RAM
 * is over its limit.
 */
static int entry_store(udf_bcache_t *bc, bc_entry_t *e, const void *src)
{
    if (e->cls == UDF_BC_DATA && bc->ram_dirty_bytes + bc->bs > bc->cfg.ram_limit) {
        int64_t slot = spill_alloc(bc);
        if (slot >= 0) {
            if (spill_io(bc, true, slot, (void *)src) == 0) {
                free(e->data);
                e->data = NULL;
                e->slot = slot;
                return 0;
            }
            spill_release(bc, slot);
            bc->spill_failed = true;    /* staging disk trouble: keep data in RAM */
        }
    }
    if (!e->data) {
        e->data = malloc(bc->bs);
        if (!e->data)
            return -ENOMEM;
    }
    memcpy(e->data, src, bc->bs);
    bc->ram_dirty_bytes += bc->bs;
    return 0;
}

static void mark_dirty_current(udf_bcache_t *bc, bc_entry_t *e)
{
    e->state = ST_DIRTY;
    if (vec_push(&bc->cur, e) < 0) {
        /* Out of memory for the epoch list: nothing safe to do but abort. */
        fprintf(stderr, "udf-fuse: out of memory in block cache\n");
        abort();
    }
    bc->cur_bytes += bc->bs;
    if (bc->cur.n == 1) {
        bc->first_dirty_ms = now_ms();
        pthread_cond_signal(&bc->writer_cv);
    } else if (bc->cur_bytes == bc->cfg.dirty_trigger) {
        pthread_cond_signal(&bc->writer_cv);
    }
}

/*
 * Apply a write to one block. Called with mu held.
 * base: the block's current contents read from the medium, or NULL.
 * If the block is not cached, the write is partial, UDF_BC_F_NEW is not set
 * and base is NULL, sets *need_base and changes nothing.
 * is_new: the block was just allocated; whatever is cached for it belongs to
 * a previous owner, so the bytes not written become zeros.
 */
static int write_block_locked(udf_bcache_t *bc, uint64_t lba, uint32_t off, uint32_t len,
                              const void *src, udf_bc_class_t cls, bool is_new,
                              const void *base, bool *need_base)
{
    bc_entry_t *e = h_find(bc, lba);
    bool full = (off == 0 && len == bc->bs);
    int err;

    if (e && e->state == ST_DIRTY) {
        /* Already changed in this epoch: modify in place. */
        e->cls = (uint8_t)cls;
        if (e->data) {
            if (is_new && !full)
                memset(e->data, 0, bc->bs);
            memcpy(e->data + off, src, len);
            return 0;
        }
        if (full)
            return spill_io(bc, true, e->slot, (void *)src);
        if (is_new)
            memset(bc->scratch2, 0, bc->bs);
        else if ((err = spill_io(bc, false, e->slot, bc->scratch2)) < 0)
            return err;
        memcpy(bc->scratch2 + off, src, len);
        return spill_io(bc, true, e->slot, bc->scratch2);
    }

    /* Build the full new contents. */
    const void *contents = src;
    if (!full) {
        if (is_new) {
            memset(bc->scratch, 0, bc->bs);
        } else if (e) {
            if ((err = entry_load(bc, e, bc->scratch)) < 0)
                return err;
        } else if (base) {
            memcpy(bc->scratch, base, bc->bs);
        } else {
            *need_base = true;
            return 0;
        }
        memcpy(bc->scratch + off, src, len);
        contents = bc->scratch;
    }

    if (e && e->state == ST_CLEAN) {
        /* Reuse the clean entry as the dirty version. */
        lru_unlink(bc, e);
        if (e->data)
            bc->clean_bytes -= bc->bs;
        e->cls = (uint8_t)cls;
        if ((err = entry_store(bc, e, contents)) < 0) {
            h_remove(bc, e);
            free(e->data);
            free(e);
            return err;
        }
    } else {
        /* Not cached, or frozen: create a new version (copy-on-write). */
        bc_entry_t *n = calloc(1, sizeof(*n));
        if (!n)
            return -ENOMEM;
        n->lba = lba;
        n->slot = -1;
        n->cls = (uint8_t)cls;
        if ((err = entry_store(bc, n, contents)) < 0) {
            free(n);
            return err;
        }
        if (e)
            h_remove(bc, e);        /* the frozen version stays with its epoch */
        h_insert(bc, n);
        e = n;
    }
    mark_dirty_current(bc, e);
    return 0;
}

static int check_range(udf_bcache_t *bc, uint64_t lba, uint64_t count)
{
    if (bc->dev->read_only)
        return -EROFS;
    if (count == 0 || lba + count > bc->dev->total_blocks || lba + count < lba)
        return -ENOSPC;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* public API: reads and writes                                              */
/* ------------------------------------------------------------------------- */

int udf_bc_write(udf_bcache_t *bc, uint64_t lba, uint32_t count, const void *buf,
                 udf_bc_class_t cls)
{
    int err = check_range(bc, lba, count);
    if (err || cls >= UDF_BC_NCLASSES)
        return err ? err : -EINVAL;

    pthread_mutex_lock(&bc->mu);
    for (uint32_t i = 0; i < count && !err; i++)
        err = write_block_locked(bc, lba + i, 0, bc->bs, (const uint8_t *)buf + (size_t)i * bc->bs,
                                 cls, false, NULL, NULL);
    bc->last_write_ms = now_ms();
    pthread_mutex_unlock(&bc->mu);
    return err;
}

int udf_bc_write_partial(udf_bcache_t *bc, uint64_t lba, uint32_t off, uint32_t len,
                         const void *buf, udf_bc_class_t cls, unsigned flags)
{
    int err = check_range(bc, lba, 1);
    if (err)
        return err;
    if (cls >= UDF_BC_NCLASSES || off >= bc->bs || len == 0 || len > bc->bs - off)
        return -EINVAL;

    uint8_t *base = NULL;
    pthread_mutex_lock(&bc->mu);
    for (;;) {
        bool need_base = false;
        err = write_block_locked(bc, lba, off, len, buf, cls, flags & UDF_BC_F_NEW, base, &need_base);
        if (err || !need_base)
            break;

        /* Read the current contents without holding the lock, then retry.
         * If an entry left the cache meanwhile, our read may be stale: redo it. */
        uint64_t gen = bc->evict_gen;
        pthread_mutex_unlock(&bc->mu);
        if (!base && !(base = malloc(bc->bs))) {
            pthread_mutex_lock(&bc->mu);
            err = -ENOMEM;
            break;
        }
        err = udf_dev_read(bc->dev, lba, 1, base);
        pthread_mutex_lock(&bc->mu);
        if (err)
            break;
        if (gen != bc->evict_gen && !h_find(bc, lba)) {
            free(base);
            base = NULL;
        }
    }
    bc->last_write_ms = now_ms();
    pthread_mutex_unlock(&bc->mu);
    free(base);
    return err;
}

/*
 * Read turns: may a medium read of `count` blocks at lba go now? Called
 * with bc->mu held. Returns true when it may (taking the drive for its
 * stream if free); false after waiting a while: the caller looks again
 * (the blocks may be cached by then).
 */
static bool turn_take(udf_bcache_t *bc, uint64_t lba, uint32_t count, bool *seq)
{
    *seq = false;
    if (!bc->cfg.read_turns)
        return true;
    if (count <= bc->cfg.read_small)
        return true;                            /* metadata: never waits */
    uint64_t now = now_ms();
    if (bc->turn_held && (now - bc->turn_last_ms >= bc->cfg.read_idle_ms ||
                          now - bc->turn_start_ms >= bc->cfg.read_slice_ms)) {
        bc->turn_held = false;                  /* the turn is over: idle, or its time is up */
        pthread_cond_broadcast(&bc->read_cv);
    }
    uint64_t near = bc->cfg.read_near / bc->bs;
    bool mine = bc->turn_held && lba + near >= bc->turn_end && lba <= bc->turn_end + near;
    if (!bc->turn_held || mine) {
        if (!bc->turn_held) {
            bc->turn_held = true;
            bc->turn_start_ms = now;
            bc->turns++;
        }
        *seq = mine || bc->turn_waiting;        /* a stream: read ahead in large pieces */
        bc->turn_end = lba + count;
        bc->turn_last_ms = now;
        return true;
    }
    /* another stream holds the drive: wait until its turn may be over */
    uint64_t until = bc->turn_last_ms + bc->cfg.read_idle_ms;
    if (until > bc->turn_start_ms + bc->cfg.read_slice_ms)
        until = bc->turn_start_ms + bc->cfg.read_slice_ms;
    bc->turn_waiting++;
    bc->turn_waits++;
    cond_wait_until(&bc->read_cv, &bc->mu, until > now ? until : now + 1);
    bc->turn_waiting--;
    return false;
}

void udf_bc_stream_end(udf_bcache_t *bc, uint64_t end)
{
    if (!bc->cfg.read_turns)
        return;
    pthread_mutex_lock(&bc->mu);
    uint64_t near = bc->cfg.read_near / bc->bs;
    if (bc->turn_held && end + near >= bc->turn_end && end <= bc->turn_end + near) {
        bc->turn_held = false;
        pthread_cond_broadcast(&bc->read_cv);
    }
    pthread_mutex_unlock(&bc->mu);
}

static bool in_flight(const udf_bcache_t *bc, uint64_t lba)
{
    for (unsigned k = 0; k < bc->ninflight; k++)
        if (lba >= bc->inflight[k].s && lba < bc->inflight[k].e)
            return true;
    return false;
}

static void flight_done(udf_bcache_t *bc, uint64_t s, uint64_t e)
{
    for (unsigned k = 0; k < bc->ninflight; k++)
        if (bc->inflight[k].s == s && bc->inflight[k].e == e) {
            bc->inflight[k] = bc->inflight[--bc->ninflight];
            break;
        }
    pthread_cond_broadcast(&bc->read_cv);
}

int udf_bc_read(udf_bcache_t *bc, uint64_t lba, uint32_t count, void *buf)
{
    uint8_t *out = buf;
    uint32_t i = 0;
    int err = 0;

    if (count == 0 || lba + count > bc->dev->total_blocks)
        return -EINVAL;

    pthread_mutex_lock(&bc->mu);
    if (bc->turn_held) {
        /* the stream holding the drive, reading what it read ahead: still
         * busy, its turn goes on (it ends when its time is up, or once the
         * stream really stops asking) */
        uint64_t near = bc->cfg.read_near / bc->bs, ahead = bc->cfg.read_turn_ahead / bc->bs;
        if (lba + ahead + near >= bc->turn_end && lba <= bc->turn_end + near)
            bc->turn_last_ms = now_ms();
    }
    while (i < count) {
        bc_entry_t *e = h_find(bc, lba + i);
        if (e) {
            if ((err = entry_load(bc, e, out + (size_t)i * bc->bs)) < 0)
                break;
            if (e->state == ST_CLEAN) {
                lru_unlink(bc, e);
                lru_push_head(bc, e);
            }
            i++;
            continue;
        }
        if (bc->ninflight && in_flight(bc, lba + i)) {
            /* another reader is fetching it: wait, then look again */
            pthread_cond_wait(&bc->read_cv, &bc->mu);
            continue;
        }

        /* Read the run of uncached blocks from the medium, unlocked. */
        uint32_t j = i + 1;
        while (j < count && j - i < MAX_MISS_RUN && !h_find(bc, lba + j) && !in_flight(bc, lba + j))
            j++;
        bool seq;
        if (!turn_take(bc, lba + i, count - i, &seq))
            continue;                           /* waited for the drive: look again */
        size_t turn_ahead = bc->cfg.read_turn_ahead / bc->bs;
        unsigned window = seq && turn_ahead > bc->cfg.readahead ? (unsigned)turn_ahead : bc->cfg.readahead;
        /* Read ahead: extend the medium read past the request over blocks
         * not cached (they are kept as clean copies below). */
        uint32_t ra = 0;
        uint8_t *rabuf = NULL;
        if (j == count && window > j - i && bc->cfg.clean_limit > 0) {
            uint64_t stop = lba + i + window;
            if (stop > bc->dev->total_blocks)
                stop = bc->dev->total_blocks;
            /* never into a damaged zone: the drive is not sent there for
             * blocks nobody asked for */
            uint64_t k = lba + j;
            while (k < stop && !h_find(bc, k) && !in_flight(bc, k) &&
                   !(bc->dev->nzones && udf_dev_in_zone(bc->dev, k, 1)))
                k++;
            ra = (uint32_t)(k - (lba + j));
            if (ra && !(rabuf = malloc((size_t)(j - i + ra) * bc->bs)))
                ra = 0;
        }
        uint64_t gen = bc->evict_gen;
        uint64_t fs = lba + i, fe = lba + j + ra;
        /* The stream holding the drive reaches as far as it reads ahead: else, its read-ahead
         * used up, its next read starts past turn_end + read_near and is taken for another
         * stream, which waits up to read_idle_ms for it (measured: 1 s every 4.5 MB). */
        if (bc->turn_held && fs <= bc->turn_end && fe > bc->turn_end)
            bc->turn_end = fe;
        bool flying = bc->ninflight < MAX_INFLIGHT;
        if (flying) {
            bc->inflight[bc->ninflight].s = fs;
            bc->inflight[bc->ninflight++].e = fe;
        }
        pthread_mutex_unlock(&bc->mu);
        if (ra) {
            /* one try and no message: the read-ahead may run past the end of what is written
             * (into the gap between two sessions, which the drive refuses); what was asked
             * for is read again below, the usual way, if it fails */
            err = udf_dev_read_once(bc->dev, lba + i, j - i + ra, rabuf);
            if (!err)
                memcpy(out + (size_t)i * bc->bs, rabuf, (size_t)(j - i) * bc->bs);
            else {
                /* the read-ahead failed: only what was asked for decides */
                free(rabuf);
                rabuf = NULL;
                ra = 0;
                err = udf_dev_read(bc->dev, lba + i, j - i, out + (size_t)i * bc->bs);
            }
        } else {
            err = udf_dev_read(bc->dev, lba + i, j - i, out + (size_t)i * bc->bs);
        }
        pthread_mutex_lock(&bc->mu);
        if (err) {
            if (flying)
                flight_done(bc, fs, fe);
            free(rabuf);
            break;
        }

        /* Keep a clean copy, unless the cache changed meanwhile. */
        if (gen == bc->evict_gen && bc->cfg.clean_limit > 0) {
            for (uint32_t k = i; k < j + ra; k++) {
                if (h_find(bc, lba + k))
                    continue;
                bc_entry_t *n = calloc(1, sizeof(*n));
                if (!n || !(n->data = malloc(bc->bs))) {
                    free(n);
                    break;
                }
                memcpy(n->data, rabuf ? rabuf + (size_t)(k - i) * bc->bs : out + (size_t)k * bc->bs, bc->bs);
                n->lba = lba + k;
                n->slot = -1;
                n->state = ST_CLEAN;
                h_insert(bc, n);
                lru_push_head(bc, n);
                bc->clean_bytes += bc->bs;
            }
            lru_trim(bc);
        }
        if (flying)
            flight_done(bc, fs, fe);        /* after the copies: waiters find them cached */
        free(rabuf);
        i = j;
    }
    pthread_mutex_unlock(&bc->mu);
    return err;
}

/* ------------------------------------------------------------------------- */
/* public API: flow control and durability                                   */
/* ------------------------------------------------------------------------- */

static bool staging_full(udf_bcache_t *bc, size_t bytes)
{
    if (bc->ram_dirty_bytes + bytes <= bc->cfg.ram_limit)
        return false;
    if (bc->cfg.spill_dir && !bc->spill_failed && bc->spill_used + bytes <= bc->cfg.spill_limit)
        return false;
    return true;
}

/*
 * While commits fail (a damaged area being set aside, a drive that is
 * recovering) the staging area cannot drain: writers still wait, up to
 * this long, then get the medium's error. Not waiting there let a writer
 * fill RAM without bound (4 GB on a 2 GB machine, filling a damaged
 * DVD+RW), and the system thrashed.
 */
int udf_bc_throttle(udf_bcache_t *bc, size_t bytes)
{
    int err = 0;
    uint64_t since = 0;
    pthread_mutex_lock(&bc->mu);
    while (!bc->stop && !bc->writer_exited && staging_full(bc, bytes)) {
        if (bc->failing) {
            uint64_t now = now_ms();
            if (!since)
                since = now;
            /* both the time and a few real attempts (whichever comes last):
             * after a suspend the time may be gone with no attempt made */
            else if (now - since >= bc->cfg.throttle_fail_ms && bc->fail_streak >= MIN_TRIES) {
                err = bc->last_err ? bc->last_err : -EIO;
                break;
            }
        } else {
            since = 0;
        }
        bc->throttled++;
        bc->throttle_waits++;
        pthread_cond_signal(&bc->writer_cv);
        if (bc->failing)
            cond_wait_until(&bc->space_cv, &bc->mu, now_ms() + 1000);
        else
            pthread_cond_wait(&bc->space_cv, &bc->mu);
        bc->throttled--;
    }
    pthread_mutex_unlock(&bc->mu);
    return err;
}

int udf_bc_sync(udf_bcache_t *bc)
{
    int err = 0;
    pthread_mutex_lock(&bc->mu);

    uint64_t target = 0;
    if (bc->cur.n > 0 || bc->ext_pending)
        target = bc->cur_epoch;
    else if (bc->frozen.n > 0)
        target = bc->frozen_epoch;

    if (target && bc->failing && bc->cur.n > 0) {
        err = bc->last_err;         /* the medium is refusing writes right now */
    } else if (target) {
        if (bc->sync_req < target)
            bc->sync_req = target;
        pthread_cond_signal(&bc->writer_cv);
        while (bc->done_epoch < target && !bc->writer_exited)
            pthread_cond_wait(&bc->done_cv, &bc->mu);
        if (bc->done_epoch < target)
            err = -EIO;
        else if (bc->last_err_epoch >= target)
            err = bc->last_err;
    }
    pthread_mutex_unlock(&bc->mu);
    return err;
}

void udf_bc_kick(udf_bcache_t *bc)
{
    pthread_mutex_lock(&bc->mu);
    bc->kick = true;
    pthread_cond_signal(&bc->writer_cv);
    pthread_mutex_unlock(&bc->mu);
}

uint64_t udf_bc_freeze(udf_bcache_t *bc)
{
    uint64_t epoch = 0;
    pthread_mutex_lock(&bc->mu);
    if (bc->in_snapshot && bc->frozen.n == 0 && bc->cur.n > 0) {
        entvec_t t = bc->frozen;
        bc->frozen = bc->cur;
        bc->cur = t;
        bc->cur.n = 0;
        for (size_t i = 0; i < bc->frozen.n; i++)
            bc->frozen.v[i]->state = ST_FROZEN;
        epoch = bc->frozen_epoch = bc->cur_epoch++;
        bc->cur_bytes = 0;
        bc->first_dirty_ms = 0;
    }
    pthread_mutex_unlock(&bc->mu);
    return epoch;
}

/* ------------------------------------------------------------------------- */
/* writer thread                                                             */
/* ------------------------------------------------------------------------- */

static int cmp_lba(const void *a, const void *b)
{
    const bc_entry_t *x = *(bc_entry_t *const *)a, *y = *(bc_entry_t *const *)b;
    return (x->lba > y->lba) - (x->lba < y->lba);
}

static int cmp_entry(const void *a, const void *b)
{
    const bc_entry_t *x = *(bc_entry_t *const *)a, *y = *(bc_entry_t *const *)b;
    if (x->cls != y->cls)
        return x->cls < y->cls ? -1 : 1;
    return (x->lba > y->lba) - (x->lba < y->lba);
}

static void mark_failed(entvec_t *v, size_t from, size_t to)
{
    for (size_t k = from; k < to; k++)
        v->v[k]->failed = true;
}

/*
 * Committing an epoch
 *
 * The frozen entries are written in groups: contiguous blocks (up to
 * max_run), or blocks sharing a write unit, each group widened to whole
 * write units. Blocks inside a widened group that are not part of it
 * ("fill") must be written with the right contents:
 *   - a block of an earlier group of this epoch: its new contents (that is
 *     what the medium holds by then);
 *   - a block of a later group: the medium's old contents (it is written,
 *     in order, by its own group; writing it early would break the
 *     data-before-metadata order);
 *   - any other block: the medium's contents, from a clean cached copy or
 *     read from the medium.
 * Medium reads for a batch of groups are all done before the batch is
 * written: on DVD-RW every switch between reading and writing costs about
 * half a second, and reading one group's fill just before writing it made
 * a commit of 800 groups take twenty minutes.
 */
typedef struct {
    size_t   i, j;          /* frozen entries [i, j) */
    uint64_t a, b;          /* blocks written [a, b) */
    uint64_t fill_off;      /* first fill block of the group in the batch buffer */
} bc_group_t;

typedef struct { uint64_t lba; size_t k; } fz_idx_t;

static int cmp_fz_idx(const void *x, const void *y)
{
    const fz_idx_t *p = x, *q = y;
    return (p->lba > q->lba) - (p->lba < q->lba);
}

/* frozen index of block lba, or SIZE_MAX */
static size_t fz_find(const fz_idx_t *ix, size_t n, uint64_t lba)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (ix[mid].lba < lba)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n && ix[lo].lba == lba ? ix[lo].k : SIZE_MAX;
}

typedef struct { uint64_t lba; uint8_t *dst; } fill_req_t;

static int cmp_fill_req(const void *x, const void *y)
{
    const fill_req_t *p = x, *q = y;
    return (p->lba > q->lba) - (p->lba < q->lba);
}

#define FILL_BATCH_BYTES (32u << 20)

/*
 * A fill read failed with a medium error: the blocks around a write that
 * complete its write unit cannot be read. One attempt per block; what stays
 * unreadable is written as zeros and reported as damage, so that the unit is
 * set aside at the next commit and any file data there is moved (its loss
 * logged). Aborting instead stopped every commit at the same block, and the
 * final one failed: what was not yet on the disc was lost.
 */
static int fill_unreadable(udf_bcache_t *bc, uint64_t lba, uint32_t n)
{
    uint64_t from = UINT64_MAX;
    for (uint32_t k = 0; k <= n; k++) {
        bool bad = false;
        if (k < n && udf_dev_rescue_read(bc->dev, lba + k, bc->runbuf + (size_t)k * bc->bs) < 0) {
            memset(bc->runbuf + (size_t)k * bc->bs, 0, bc->bs);
            bad = true;
        }
        if (bad && from == UINT64_MAX)
            from = lba + k;
        if (!bad && from != UINT64_MAX) {
            fprintf(stderr, "udf: blocks %llu-%llu unreadable while completing a write unit: zeros written there,"
                    " the area is set aside\n", (unsigned long long)from, (unsigned long long)(lba + k - 1));
            if (bc->cfg.on_error)
                bc->cfg.on_error(bc->cfg.on_error_arg, from, (uint32_t)(lba + k - from), -EIO);
            from = UINT64_MAX;
        }
    }
    return 0;
}

/*
 * Prepare the fill blocks of groups [g0, g1) into fbuf: copies from frozen
 * entries and clean cache entries, then the rest read from the medium in
 * ascending order, adjacent blocks in one read.
 */
static int prepare_fill(udf_bcache_t *bc, bc_group_t *G, size_t g0, size_t g1, const fz_idx_t *ix,
                        const uint32_t *grp_of, uint8_t *fbuf)
{
    entvec_t *fz = &bc->frozen;
    size_t nreq = 0, cap = 0;
    fill_req_t *req = NULL;
    int err = 0;

    pthread_mutex_lock(&bc->mu);
    for (size_t g = g0; g < g1 && !err; g++) {
        uint64_t off = G[g].fill_off - G[g0].fill_off;
        size_t k = G[g].i;
        for (uint64_t l = G[g].a; l < G[g].b; l++) {
            if (k < G[g].j && fz->v[k]->lba == l) {
                k++;
                continue;                       /* part of the group */
            }
            uint8_t *dst = fbuf + off++ * bc->bs;
            size_t f = fz_find(ix, fz->n, l);
            if (f != SIZE_MAX && grp_of[f] < g) {
                if ((err = entry_load(bc, fz->v[f], dst)) < 0)
                    break;
                continue;                       /* written earlier in this epoch */
            }
            bc_entry_t *e = f == SIZE_MAX ? h_find(bc, l) : NULL;
            if (e && e->state == ST_CLEAN && e->data) {
                memcpy(dst, e->data, bc->bs);
                continue;
            }
            if (nreq == cap) {
                cap = cap ? 2 * cap : 256;
                fill_req_t *nr = realloc(req, cap * sizeof(*req));
                if (!nr) {
                    err = -ENOMEM;
                    break;
                }
                req = nr;
            }
            req[nreq++] = (fill_req_t){ l, dst };
        }
    }
    pthread_mutex_unlock(&bc->mu);

    if (!err && nreq) {
        qsort(req, nreq, sizeof(*req), cmp_fill_req);
        for (size_t r = 0; r < nreq && !err;) {
            size_t q = r + 1;
            while (q < nreq && req[q].lba <= req[q - 1].lba + 1 && req[q].lba - req[r].lba < bc->runbuf_blocks)
                q++;
            uint64_t n = req[q - 1].lba - req[r].lba + 1;
            err = udf_dev_read(bc->dev, req[r].lba, (uint32_t)n, bc->runbuf);
            uint8_t s[3];
            udf_dev_thread_sense(s);
            if (err && (udf_dev_failure_kind(s) == UDF_FAIL_MEDIUM || (err == -EIO && !s[0])))
                err = fill_unreadable(bc, req[r].lba, (uint32_t)n);
            for (size_t t = r; t < q && !err; t++)
                memcpy(req[t].dst, bc->runbuf + (req[t].lba - req[r].lba) * bc->bs, bc->bs);
            r = q;
        }
    }
    free(req);
    return err;
}

/* Lay out group g in runbuf: its entries and its prepared fill blocks. */
static int assemble_group(udf_bcache_t *bc, const bc_group_t *gr, const uint8_t *fill)
{
    entvec_t *fz = &bc->frozen;
    size_t k = gr->i;
    int err = 0;
    for (uint64_t l = gr->a; l < gr->b && !err; l++) {
        uint8_t *dst = bc->runbuf + (l - gr->a) * bc->bs;
        if (k < gr->j && fz->v[k]->lba == l)
            err = entry_load(bc, fz->v[k++], dst);
        else
            memcpy(dst, fill, bc->bs), fill += bc->bs;
    }
    return err;
}

static void group_failed(udf_bcache_t *bc, const bc_group_t *gr, int err)
{
    mark_failed(&bc->frozen, gr->i, gr->j);
    /* the failing block when the device knows it, else the whole run */
    uint64_t bad = udf_dev_bad_lba();
    uint8_t s[3];
    udf_dev_thread_sense(s);
    /* the kind travels in err: -EIO a medium error (or wrong data read back),
     * -EINVAL the drive refused the command (not damage), else as it came */
    int kind = udf_dev_failure_kind(s);
    /* -EIO: the disc there (medium error, or wrong data read back); -EINVAL:
     * the drive refused the command; -EAGAIN: the drive was not ready (no
     * disc, tray open, busy): never damage */
    int e = kind == UDF_FAIL_MEDIUM ? -EIO : kind == UDF_FAIL_REFUSED ? -EINVAL
          : s[0] == 2 || s[0] == 6 || err == -EAGAIN ? -EAGAIN : err == -EIO ? -EIO : err;
    char at[40] = "";
    if (bad >= gr->a && bad < gr->b)
        snprintf(at, sizeof(at), " at block %llu", (unsigned long long)bad);
    fprintf(stderr, "udf: write of blocks %llu-%llu failed%s (sense %02X/%02X/%02X: %s)\n",
            (unsigned long long)gr->a, (unsigned long long)(gr->b - 1), at, s[0], s[1], s[2],
            e == -EIO ? (kind == UDF_FAIL_MEDIUM ? "medium error" : "read back wrong")
            : e == -EINVAL ? "refused by the drive" : e == -EAGAIN ? "drive not ready" : strerror(-err));
    if (bc->cfg.on_error) {
        if (bad != UINT64_MAX && bad >= gr->a && bad < gr->b)
            bc->cfg.on_error(bc->cfg.on_error_arg, bad, 1, e);
        else if (bad != UINT64_MAX && bad < gr->a)       /* before the group: the gap fill of media written in order */
            bc->cfg.on_error(bc->cfg.on_error_arg, bad, 1, e);
        else
            bc->cfg.on_error(bc->cfg.on_error_arg, gr->a, (uint32_t)(gr->b - gr->a), e);
    }
}

/* Write group g: its entries and its prepared fill blocks. */
static int write_group(udf_bcache_t *bc, const bc_group_t *gr, const uint8_t *fill)
{
    int err = assemble_group(bc, gr, fill);
    if (!err)
        err = udf_dev_write(bc->dev, gr->a, (uint32_t)(gr->b - gr->a), bc->runbuf);
    if (err)
        group_failed(bc, gr, err);
    return err;
}

/*
 * Read groups [g0, g1) back from the medium (after a sync) and compare. A
 * fill block of one group may be an entry of a later group of the same batch
 * (groups of different classes share a write unit): what the disc must hold
 * there is that entry, written last.
 */
static int verify_groups(udf_bcache_t *bc, const bc_group_t *G, size_t g0, size_t g1, const uint8_t *fbuf,
                         const fz_idx_t *ix, const uint32_t *grp_of)
{
    entvec_t *fz = &bc->frozen;
    int err = 0;
    /* Only the last VERIFY_FUA_TAIL written can still be in the drive's
     * buffer: those are read with FUA, the rest with plain reads (groups are
     * written in the order g0..g1). */
    uint64_t tail = VERIFY_FUA_TAIL / bc->bs, after = 0;
    for (size_t g = g0; g < g1; g++)
        after += G[g].b - G[g].a;
    for (size_t g = g0; g < g1 && !err; g++) {
        after -= G[g].b - G[g].a;           /* blocks written after this group */
        const uint8_t *fill = fbuf ? fbuf + (G[g].fill_off - G[g0].fill_off) * bc->bs : NULL;
        size_t k = G[g].i;
        for (uint64_t l = G[g].a; l < G[g].b && !err; l++) {
            uint8_t *dst = bc->runbuf + (l - G[g].a) * bc->bs;
            if (k < G[g].j && fz->v[k]->lba == l) {
                err = entry_load(bc, fz->v[k++], dst);
                continue;
            }
            size_t f = fz_find(ix, fz->n, l);
            if (f != SIZE_MAX && grp_of[f] < g1)
                err = entry_load(bc, fz->v[f], dst);    /* written in this batch, before or after */
            else
                memcpy(dst, fill, bc->bs);
            fill += bc->bs;
        }
        uint64_t bad = G[g].a;
        if (!err)
            err = udf_dev_verify_ex(bc->dev, G[g].a, (uint32_t)(G[g].b - G[g].a), bc->runbuf, bc->vbuf, &bad,
                                    after < tail);
        if (err) {
            fprintf(stderr, "udf: block %llu reads back wrong after writing it (%s)\n", (unsigned long long)bad,
                    strerror(-err));
            group_failed(bc, &G[g], err);
        }
    }
    return err;
}

/* Write the frozen epoch to the medium. Runs without the lock. */
static int commit_frozen(udf_bcache_t *bc, uint64_t *written)
{
    entvec_t *fz = &bc->frozen;
    uint64_t wu = bc->dev->write_unit ? bc->dev->write_unit : 1;
    uint64_t sh = bc->dev->align_shift;
    uint64_t maxb = bc->cfg.max_run / bc->bs;
    bool unsynced = false;
    /* The medium going away and coming back in the middle: what the drive
     * had taken into its own buffer but not yet recorded is lost with it,
     * so the whole epoch is written again (it is still all here). */
    unsigned gen0 = bc->dev ? atomic_load(&bc->dev->generation) : 0;
    int err = 0;

    if (fz->n == 0)
        return 0;
    /* Write-once media take blocks in address order only; there the VAT,
     * written last at the highest address, is what commits the epoch, so
     * address order alone keeps everything before it durable first. */
    bool by_lba = bc->append;
    qsort(fz->v, fz->n, sizeof(fz->v[0]), by_lba ? cmp_lba : cmp_entry);

    /* plan the groups */
    bc_group_t *G = malloc(fz->n * sizeof(*G));
    uint32_t *grp_of = malloc(fz->n * sizeof(*grp_of));
    fz_idx_t *ix = malloc(fz->n * sizeof(*ix));
    if (!G || !grp_of || !ix) {
        free(G), free(grp_of), free(ix);
        mark_failed(fz, 0, fz->n);
        return -ENOMEM;
    }
    size_t ng = 0;
    uint64_t fills = 0;
    for (size_t i = 0; i < fz->n;) {
        uint8_t cls = fz->v[i]->cls;
        size_t j = i + 1;
        uint64_t start = fz->v[i]->lba, last = start;
        while (j < fz->n && (by_lba || fz->v[j]->cls == cls)) {
            uint64_t l = fz->v[j]->lba;
            bool same_unit = ((l + sh) / wu == (last + sh) / wu);
            bool contiguous = (l == last + 1) && !((l + sh) % wu == 0 && l - start >= maxb);
            if (!same_unit && !contiguous)
                break;
            last = l;
            j++;
        }
        uint64_t a = (start + sh) / wu * wu, b = ((last + sh) / wu + 1) * wu - sh;
        a = a >= sh ? a - sh : 0;
        if (b > bc->dev->total_blocks)
            b = bc->dev->total_blocks;
        G[ng] = (bc_group_t){ i, j, a, b, fills };
        fills += (b - a) - (j - i);
        for (size_t k = i; k < j; k++) {
            grp_of[k] = (uint32_t)ng;
            ix[k] = (fz_idx_t){ fz->v[k]->lba, k };
        }
        ng++;
        i = j;
    }
    qsort(ix, fz->n, sizeof(*ix), cmp_fz_idx);

    /* batches: fill prepared (reads), then the groups written in order */
    uint8_t *fbuf = NULL;
    for (size_t g0 = 0; g0 < ng && !err;) {
        size_t g1 = g0 + 1;
        while (g1 < ng && (G[g1].fill_off - G[g0].fill_off + (G[g1].b - G[g1].a)) * bc->bs <= FILL_BATCH_BYTES)
            g1++;
        uint64_t nfill = (g1 < ng ? G[g1].fill_off : fills) - G[g0].fill_off;
        free(fbuf);
        fbuf = nfill ? malloc(nfill * bc->bs) : NULL;
        if (nfill && !fbuf) {
            err = -ENOMEM;
            break;
        }
        if (nfill && (err = prepare_fill(bc, G, g0, g1, ix, grp_of, fbuf)) < 0)
            break;
        for (size_t g = g0; g < g1 && !err; g++) {
            uint8_t cls = fz->v[G[g].i]->cls;
            /* Barriers: file data must be durable before any metadata, and
             * everything else before the integrity descriptor / VAT. */
            if (!by_lba && unsynced && (cls == UDF_BC_LVID || cls == UDF_BC_VAT ||
                             (cls > UDF_BC_DATA && fz->v[G[g].i - 1]->cls == UDF_BC_DATA))) {
                if ((err = udf_dev_sync(bc->dev)) < 0)
                    break;
                unsynced = false;
            }
            if ((err = write_group(bc, &G[g], fbuf ? fbuf + (G[g].fill_off - G[g0].fill_off) * bc->bs : NULL)) == 0) {
                *written += G[g].j - G[g].i;
                atomic_store(&bc->frozen_written, *written);
                unsynced = true;
            }
        }
        /* verification: the batch on the disc itself, before anything later */
        if (!err && bc->vbuf && atomic_load(&bc->verify_now)) {
            if ((err = udf_dev_sync(bc->dev)) == 0) {
                unsynced = false;
                err = verify_groups(bc, G, g0, g1, fbuf, ix, grp_of);
            }
        }
        g0 = g1;
    }
    free(fbuf);
    free(G), free(grp_of), free(ix);

    if (!err && unsynced)
        err = udf_dev_sync(bc->dev);
    if (!err && bc->dev && atomic_load(&bc->dev->generation) != gen0) {
        fprintf(stderr, "udf: the medium came back during a commit: writing all of it again "
                "(the drive's buffer went with it)\n");
        err = -EAGAIN;
    }

    if (err)
        mark_failed(fz, 0, fz->n);  /* durability unknown: retry the whole epoch */
    if (err && err != -EAGAIN && bc->vbuf && !atomic_load(&bc->verify_now)) {
        atomic_store(&bc->verify_now, true);      /* verify=onerror: from now on, and the retry */
        fprintf(stderr, "udf: a write failed: reading every write back from now on (verify=onerror)\n");
    }
    return err;
}

/* After a commit: release, clean or re-dirty the frozen entries. With mu held. */
static void finish_commit(udf_bcache_t *bc)
{
    entvec_t *fz = &bc->frozen;
    for (size_t k = 0; k < fz->n; k++) {
        bc_entry_t *e = fz->v[k];
        if (!e->in_hash) {
            entry_free_dirty(bc, e);            /* superseded by a newer version */
        } else if (e->failed) {
            e->failed = false;
            mark_dirty_current(bc, e);          /* back to the current epoch */
        } else if (e->data && bc->cfg.clean_limit > 0) {
            e->state = ST_CLEAN;                /* keep as read cache */
            bc->ram_dirty_bytes -= bc->bs;
            bc->clean_bytes += bc->bs;
            lru_push_head(bc, e);
        } else {
            h_remove(bc, e);
            entry_free_dirty(bc, e);
        }
    }
    fz->n = 0;
    lru_trim(bc);
}

int udf_bc_rescue_read(udf_bcache_t *bc, uint64_t lba, void *buf)
{
    pthread_mutex_lock(&bc->mu);
    bc_entry_t *e = h_find(bc, lba);
    int err = e ? entry_load(bc, e, buf) : 1;
    pthread_mutex_unlock(&bc->mu);
    if (err == 1)
        err = udf_dev_rescue_read(bc->dev, lba, buf);
    return err;
}

void udf_bc_discard(udf_bcache_t *bc, uint64_t lba, uint32_t count)
{
    pthread_mutex_lock(&bc->mu);
    bool dropped_dirty = false;
    for (uint64_t l = lba; l < lba + count; l++) {
        bc_entry_t *e = h_find(bc, l);
        if (!e)
            continue;
        h_remove(bc, e);
        if (e->state == ST_CLEAN) {
            lru_unlink(bc, e);
            bc->clean_bytes -= bc->bs;
            free(e->data);
            free(e);
        } else if (e->state == ST_DIRTY) {
            dropped_dirty = true;       /* freed below, out of the epoch list */
        }                               /* frozen: freed by finish_commit */
    }
    if (dropped_dirty) {
        size_t w = 0;
        for (size_t k = 0; k < bc->cur.n; k++) {
            bc_entry_t *e = bc->cur.v[k];
            if (!e->in_hash && e->lba >= lba && e->lba < lba + count) {
                bc->cur_bytes -= bc->bs;
                entry_free_dirty(bc, e);
            } else {
                bc->cur.v[w++] = e;
            }
        }
        bc->cur.n = w;
    }
    pthread_mutex_unlock(&bc->mu);
}

static void *writer_main(void *arg)
{
    udf_bcache_t *bc = arg;
    unsigned stop_failures = 0, stop_attempts = 0;
    udf_dev_thread_patient(true);       /* a medium that went away: wait the long time */
    uint64_t zones_seen = bc->dev ? udf_dev_zone_blocks(bc->dev) : 0;

    pthread_mutex_lock(&bc->mu);
    for (;;) {
        uint64_t now = now_ms();
        bool due = false;
        uint64_t deadline = UINT64_MAX;

        if (bc->cur.n == 0 && !bc->ext_pending) {
            bc->kick = false;
            if (bc->stop)
                break;
            if (bc->idle_due && bc->cfg.on_idle) {
                if (now >= bc->idle_at_ms) {
                    bc->idle_due = false;
                    pthread_mutex_unlock(&bc->mu);
                    bc->cfg.on_idle(bc->cfg.on_idle_arg);
                    pthread_mutex_lock(&bc->mu);
                    continue;
                }
                deadline = bc->idle_at_ms;
            }
        } else if (bc->stop) {
            due = true;                 /* final commit: ignore back-off */
        } else {
            /* After a failure, unwritten blocks are retried as soon as the
             * back-off expires, whatever the normal timers say. */
            due = bc->kick || bc->throttled || bc->failing || bc->sync_req > bc->done_epoch ||
                  bc->cur_bytes >= bc->cfg.dirty_trigger;
            if (!due) {
                uint64_t idle_dl = bc->last_write_ms + bc->cfg.idle_ms;
                uint64_t age_dl = bc->first_dirty_ms + bc->cfg.max_age_ms;
                deadline = idle_dl < age_dl ? idle_dl : age_dl;
                due = now >= deadline;
            }
            if (due && bc->failing && now < bc->retry_at_ms) {
                due = false;            /* the medium failed recently: back off */
                deadline = bc->retry_at_ms;
            }
        }

        if (!due) {
            if (deadline == UINT64_MAX)
                pthread_cond_wait(&bc->writer_cv, &bc->mu);
            else
                cond_wait_until(&bc->writer_cv, &bc->mu, deadline);
            continue;
        }

        bc->kick = false;
        bc->in_snapshot = true;
        bc->ext_pending = false;        /* the snapshot serializes everything up to now */
        pthread_mutex_unlock(&bc->mu);
        if (bc->cfg.snapshot)
            bc->cfg.snapshot(bc, bc->cfg.snapshot_arg);
        else
            udf_bc_freeze(bc);
        pthread_mutex_lock(&bc->mu);
        bc->in_snapshot = false;
        if (bc->frozen.n == 0) {
            if (bc->cur.n == 0 && !bc->ext_pending && bc->sync_req > bc->done_epoch) {
                /* Nothing to write after all: this epoch is trivially done. */
                uint64_t e = bc->cur_epoch++;
                bc->done_epoch = bc->committed_epoch = e;
                pthread_cond_broadcast(&bc->done_cv);
            }
            continue;
        }

        uint64_t epoch = bc->frozen_epoch;
        pthread_mutex_unlock(&bc->mu);
        uint64_t written = 0;
        int err = commit_frozen(bc, &written);
        pthread_mutex_lock(&bc->mu);
        atomic_store(&bc->frozen_written, 0);
        bc->blocks_committed += written;

        finish_commit(bc);
        bc->done_epoch = epoch;
        bc->commits++;
        if (err) {
            bc->commit_errors++;
            bc->last_err = err;
            bc->last_err_epoch = epoch;
            bc->failing = true;
            bc->fail_streak++;
            bc->retry_at_ms = now_ms() + bc->backoff_ms;
            bc->backoff_ms = bc->backoff_ms * 2 > bc->cfg.retry_max_ms ? bc->cfg.retry_max_ms
                                                                       : bc->backoff_ms * 2;
        } else {
            bc->committed_epoch = epoch;
            bc->idle_due = true;
            bc->idle_at_ms = now_ms() + bc->cfg.close_idle_ms;
            bc->failing = false;
            bc->fail_streak = 0;
            bc->backoff_ms = bc->cfg.retry_min_ms;
        }
        if (!err && bc->cfg.on_committed) {
            pthread_mutex_unlock(&bc->mu);
            bc->cfg.on_committed(bc->cfg.on_committed_arg, epoch);
            pthread_mutex_lock(&bc->mu);
        }
        pthread_cond_broadcast(&bc->done_cv);
        pthread_cond_broadcast(&bc->space_cv);

        /* Unmounting on a failing medium: a few more attempts (each one's
         * snapshot may set a damaged area aside and move the data), then
         * give up. */
        if (err && bc->stop) {
            /* progress (a new damaged area set aside) restarts the count; a
             * long scratch takes many attempts, an endless loop is capped */
            uint64_t z = bc->dev ? udf_dev_zone_blocks(bc->dev) : 0;
            if (z != zones_seen) {
                zones_seen = z;
                stop_failures = 0;
            }
            /* a drive not ready yet (a disc just put back) is no failure of
             * the disc: wait for it, within the attempt cap */
            if (err != -EAGAIN)
                stop_failures++;
            if (stop_failures >= MIN_TRIES || ++stop_attempts >= 200 ||
                (bc->dev && atomic_load(&bc->dev->abandoned)))
                break;
        }
    }
    bc->writer_exited = true;
    pthread_cond_broadcast(&bc->done_cv);
    pthread_cond_broadcast(&bc->space_cv);
    pthread_mutex_unlock(&bc->mu);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

void udf_bc_default_config(udf_bc_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    /* RAM for pending changes: a tenth of the machine's memory, at least
     * 512 MiB and at most 4 GiB (a lost burst is simply written again). */
    cfg->ram_limit = 512 * MiB;
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) {
        unsigned long long tenth = (unsigned long long)pages * (unsigned long long)psz / 10;
        if (tenth > 4ull * GiB)
            tenth = 4ull * GiB;
        if (tenth > cfg->ram_limit && tenth <= (size_t)-1)
            cfg->ram_limit = (size_t)tenth;
    }
    cfg->clean_limit = 64 * MiB;
    cfg->spill_limit = 16 * GiB;
    cfg->idle_ms = 5000;
    cfg->max_age_ms = 30000;
    cfg->close_idle_ms = 2000;
    cfg->dirty_trigger = 256 * MiB;
    cfg->max_run = 4 * MiB;
    cfg->retry_min_ms = 5000;
    cfg->retry_max_ms = 60000;
    cfg->throttle_fail_ms = 120000;
    cfg->verify = -1;
    cfg->read_turns = -1;
    cfg->read_slice_ms = 10000;
    cfg->read_idle_ms = 1000;
    cfg->read_turn_ahead = 4 * MiB;
    cfg->read_near = 2 * MiB;
    cfg->read_small = 8;
}

int udf_bc_create(udf_dev_t *dev, const udf_bc_config_t *cfg, udf_bcache_t **out)
{
    udf_bcache_t *bc = calloc(1, sizeof(*bc));
    if (!bc)
        return -ENOMEM;

    bc->dev = dev;
    bc->bs = dev->block_size;
    if (cfg)
        bc->cfg = *cfg;
    else
        udf_bc_default_config(&bc->cfg);
    if (bc->cfg.max_run < bc->bs)
        bc->cfg.max_run = bc->bs;
    if (bc->cfg.dirty_trigger == 0)
        bc->cfg.dirty_trigger = bc->bs;
    bc->cfg.dirty_trigger = (bc->cfg.dirty_trigger + bc->bs - 1) / bc->bs * bc->bs;
    if (bc->cfg.retry_min_ms == 0)
        bc->cfg.retry_min_ms = 1;
    if (bc->cfg.retry_max_ms < bc->cfg.retry_min_ms)
        bc->cfg.retry_max_ms = bc->cfg.retry_min_ms;
    if (!bc->cfg.throttle_fail_ms)
        bc->cfg.throttle_fail_ms = 120000;
    bc->backoff_ms = bc->cfg.retry_min_ms;
    bc->cur_epoch = 1;
    bc->spill_fd = -1;

    if (bc->cfg.readahead == 0 && dev->kind == UDF_DEV_OPTICAL)
        bc->cfg.readahead = 128;
    if (bc->cfg.read_turns < 0)
        bc->cfg.read_turns = dev->kind == UDF_DEV_OPTICAL;
    uint32_t wu = dev->write_unit ? dev->write_unit : 1;
    bc->runbuf_blocks = bc->cfg.max_run / bc->bs + 2 * (size_t)wu;
    bc->hsize = 1 << 16;
    bc->htab = calloc(bc->hsize, sizeof(*bc->htab));
    bc->scratch = malloc(bc->bs);
    bc->scratch2 = malloc(bc->bs);
    bc->runbuf = malloc(bc->runbuf_blocks * bc->bs);
    if (bc->cfg.verify < 0)
        bc->cfg.verify = dev->kind == UDF_DEV_OPTICAL && !dev->read_only;
    if (bc->cfg.verify)
        bc->vbuf = malloc(bc->runbuf_blocks * bc->bs);
    atomic_store(&bc->verify_now, bc->cfg.verify && bc->cfg.verify != UDF_BC_VERIFY_ONERROR);
    if (!bc->htab || !bc->scratch || !bc->scratch2 || !bc->runbuf || (bc->cfg.verify && !bc->vbuf))
        goto fail;

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
#ifndef UDF_NO_CONDCLOCK
    pthread_condattr_setclock(&ca, BC_CLOCK);
#endif
    pthread_mutex_init(&bc->mu, NULL);
    pthread_cond_init(&bc->writer_cv, &ca);
    pthread_cond_init(&bc->done_cv, &ca);
    pthread_cond_init(&bc->space_cv, &ca);
    pthread_cond_init(&bc->read_cv, &ca);
    pthread_condattr_destroy(&ca);

    if (pthread_create(&bc->thread, NULL, writer_main, bc) != 0)
        goto fail;
    bc->thread_started = true;
    *out = bc;
    return 0;

fail:
    free(bc->htab);
    free(bc->scratch);
    free(bc->scratch2);
    free(bc->runbuf);
    free(bc->vbuf);
    free(bc);
    return -ENOMEM;
}

int udf_bc_finish(udf_bcache_t *bc)
{
    if (!bc)
        return 0;

    pthread_mutex_lock(&bc->mu);
    bc->stop = true;
    pthread_cond_broadcast(&bc->writer_cv);
    pthread_cond_broadcast(&bc->space_cv);
    pthread_mutex_unlock(&bc->mu);
    if (bc->thread_started)
        pthread_join(bc->thread, NULL);
    bc->thread_started = false;

    if (bc->cur.n > 0)
        return bc->last_err ? bc->last_err : -EIO;  /* changes that never reached the medium */
    return 0;
}

int udf_bc_destroy(udf_bcache_t *bc)
{
    if (!bc)
        return 0;

    int err = udf_bc_finish(bc);

    for (size_t i = 0; i < bc->hsize; i++) {
        for (bc_entry_t *e = bc->htab[i], *next; e; e = next) {
            next = e->hnext;
            free(e->data);
            free(e);
        }
    }
    if (bc->spill_fd >= 0)
        close(bc->spill_fd);
    pthread_mutex_destroy(&bc->mu);
    pthread_cond_destroy(&bc->writer_cv);
    pthread_cond_destroy(&bc->done_cv);
    pthread_cond_destroy(&bc->space_cv);
    pthread_cond_destroy(&bc->read_cv);
    free(bc->cur.v);
    free(bc->frozen.v);
    free(bc->spill_free);
    free(bc->htab);
    free(bc->scratch);
    free(bc->scratch2);
    free(bc->runbuf);
    free(bc->vbuf);
    free(bc);
    return err;
}

void udf_bc_get_stats(udf_bcache_t *bc, udf_bc_stats_t *st)
{
    pthread_mutex_lock(&bc->mu);
    st->dirty_blocks = bc->cur.n;
    st->frozen_blocks = bc->frozen.n;
    st->frozen_written = atomic_load(&bc->frozen_written);
    if (st->frozen_written > st->frozen_blocks)
        st->frozen_written = st->frozen_blocks;
    st->ram_dirty_bytes = bc->ram_dirty_bytes;
    st->spill_bytes = bc->spill_used;
    st->verify = bc->vbuf != NULL && atomic_load(&bc->verify_now);
    st->clean_bytes = bc->clean_bytes;
    st->current_epoch = bc->cur_epoch;
    st->committed_epoch = bc->committed_epoch;
    st->commits = bc->commits;
    st->commit_errors = bc->commit_errors;
    st->blocks_committed = bc->blocks_committed;
    st->throttle_waits = bc->throttle_waits;
    pthread_mutex_unlock(&bc->mu);
}

void udf_bc_note_pending(udf_bcache_t *bc)
{
    pthread_mutex_lock(&bc->mu);
    if (!bc->ext_pending && bc->cur.n == 0)
        bc->first_dirty_ms = now_ms();
    bc->ext_pending = true;
    bc->last_write_ms = now_ms();
    pthread_mutex_unlock(&bc->mu);
}

uint64_t udf_bc_current_epoch(udf_bcache_t *bc)
{
    pthread_mutex_lock(&bc->mu);
    uint64_t e = bc->cur_epoch;
    pthread_mutex_unlock(&bc->mu);
    return e;
}

void udf_bc_set_append(udf_bcache_t *bc, bool on)
{
    pthread_mutex_lock(&bc->mu);
    bc->append = on;
    pthread_mutex_unlock(&bc->mu);
}
