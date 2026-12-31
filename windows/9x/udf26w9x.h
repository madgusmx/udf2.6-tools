/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * udf26w9x.h - the UDF driver for Windows 95, 98 and ME.
 *
 * Windows' file system manager calls us on the thread of whoever asks; one
 * lock (enter, leave) covers everything here, disk transfers included. What
 * we use is never paged out, and the memory of whoever asks is pinned before
 * the lock is taken: a page of it may have to come from one of our files.
 */
#ifndef UDF26W9X_H
#define UDF26W9X_H

#include "vxd9x.h"
#include "udf26_core.h"

#define LINE_BITS       15                      /* the cache goes by pieces of 32 KB of the volume */
#define LINE            (1u << LINE_BITS)

struct link {
	struct link *next, *prev;
};

struct line {                                   /* a piece of a volume, in memory */
	struct link lru;
	struct vol *v;                          /* NULL: nothing in it */
	u32 no;
	u8 *data;
	u32 valid[2], dirty[2];                 /* a bit per block */
};

struct vol {
	struct vol *next;
	struct vrp *vrp;
	u8 drive;
	u8 mounted;                             /* Windows knows it */
	u8 gone;                                /* the disc is no longer there */
	u8 writable;
	u8 open;                                /* marked open on the disc */
	u8 changed;
	u8 wthrough;                            /* a program locked it: nothing stays unwritten */
	u32 sector, sbits;                      /* of the device, in bytes */
	struct u26_vol vol;
	struct u26_io io;
	struct u26_rw rw;
	u16 fe_pref, data_pref;
	u32 anchor, pvd_loc;
	u64 blocks;                             /* as far as we know: what the partitions span */
	u32 root_lbn;
	u16 root_pref;
	u64 free_blocks, total_blocks;          /* as recorded */
	u16 label[33];
	u32 serial;
	u32 last, synced;                       /* ms_now() of the last change and of the last sync */
	u32 ndirty;                             /* lines */
	int err;                                /* of the last transfer that failed: one of Windows' */
	u8 *scratch;                            /* a block, for the core */
	struct node *nodes;
	/* optical discs (pkt.c) */
	u8 plen;                                /* sectors in a packet; 0: not one of those */
	u8 held, blind, suspect, flushing, failed, committing, power_safe;
	u16 profile;
	u8 closed;                              /* a DVD-RW: to be opened again before it is written */
	u32 end;                                /* sectors from here on were never written: in order only */
	u32 wo;                                 /* a write-once disc: its end, in sectors (read through pkt.c); 0: not one */
	u8 wo_rw;                               /* that disc open for writing: appended at end, never before */
	u8 wo_gap;                              /* sectors a DVD-R's drive may skip after it stops */
	u32 wo_top;                             /* the end of its track, in sectors */
	u32 lpad, wo_skew;                      /* write-once: the cache's pieces start lpad blocks early, so that
	                                           packets of the open track (from wo_skew) begin pieces */
	u32 vat_blk;                            /* the block of the VAT's file entry, as found at mount */
	u32 pbuffer;                            /* bytes the drive keeps */
	u32 pmax;                               /* sectors in one command */
	u32 sense;                              /* of the last command that failed */
	u8 *pbuf, *pcmd;                        /* 64 KB, and a page for commands */
	u8 ident[32 + 64];                      /* what tells this disc from another */
};

struct node {                                   /* a file or directory in use */
	struct node *next;
	struct vol *v;
	struct u26_node n;
	u32 refs;                               /* handles and whoever is using it */
	u8 dir, hidden;
	u8 dirty;                               /* the entry is to be stored */
	u8 prepared;                            /* its contents are in blocks */
	u8 unlinked;
	u32 used;                               /* directories stay a while: ms_now() */
	u8 *data;                               /* directory: its contents */
	u32 cap;
	struct handle *handles;
	void *locks;                            /* IFSMgr's list */
};

struct handle {                                 /* an open file, or a search */
	struct handle *next;
	struct node *node;
	u32 pid, user;
	u16 mode;
	u8 find, commit, mtime_set;
	struct parsed_path *path;               /* a copy */
	/* searches */
	u32 attr, pos;                          /* the next entry: 0 ".", 1 "..", 2 + offset */
	u32 last;
	u16 *pattern;
};

struct entry {                                  /* what a listing says of one entry */
	u32 attr, size;
	s64 ctime, atime, mtime;                /* 100 ns since 1601 */
	u16 name[256], alias[14];
	u32 size_hi;
	u16 pref;
	u32 lbn;
};

/* main.c */
extern struct ilb ilb;
extern struct vol *vols;
int pkt_passthru(struct vol *v, const u8 *cdb, u32 n, int dir, u8 *buf, u32 len, u32 seconds, u32 *sense);
void *zalloc(u32 bytes);
void zfree(void *p);
void enter(void);
void leave(void);
int try_enter(void);
extern volatile u32 transferring;                            /* 0: somebody is in */
#ifdef TRACE
void trace(const char *f, ...);
#else
#define trace 1 ? (void)0 : (void)
#endif
int fail(struct ioreq *r, int err);             /* r->error = err, and return it */
int dos_error(struct vol *v, int core);         /* 0 or < 0 as the core gives it, to one of Windows' */

/* dev.c: transfers, and the cache */
int dev_io(struct vol *v, u32 func, u32 sector, u32 count, u8 *buf);
int dev_ioctl(struct vol *v, struct ioreq *r);   /* handed down to the drivers */
int cache_start(void);
u8 *block_get(struct vol *v, u64 blk);          /* to read it, until the next call; NULL: v->err */
u8 *block_put(struct vol *v, u64 blk, int fresh);       /* to change it; fresh: all of it */
int cache_flush(struct vol *v);
void cache_drop(struct vol *v);
void cache_forget(struct vol *v, u64 blk, u32 n);
int io_read(void *ctx, u64 block, u8 *buf);
int io_write(void *ctx, u64 block, const u8 *buf);

void free_iop(u8 *iop);
struct line *line_of(struct vol *v, u32 no);
struct line *line_need(struct vol *v, u32 no);
struct line *dirty_from(struct vol *v, u32 at);
void all_clean(struct vol *v);

/* pkt.c: optical discs */
void pkt_wo(struct vol *v);
int pkt_start(struct vol *v);
void pkt_end(struct vol *v);
void pkt_finish(struct vol *v);
void pkt_hold(struct vol *v, int hold);
int pkt_flush(struct vol *v);
int pkt_commit(struct vol *v);
int pkt_same(struct vol *v);
int pkt_read(struct vol *v, u32 first, u32 count, u8 *buf);

/* vol.c */
int __cdecl fs_mount(struct ioreq *r);
int vol_fe(struct vol *v, u16 pref, u32 lbn, struct u26_fe *fe);

/* name.c */
u32 wide_name(const struct u26_fid *f, u16 *out);       /* 256 characters, a 0 after them */
void make_alias(const struct u26_fid *f, const u16 *name, u16 *alias);
int same_name(const u16 *a, u32 na, const u16 *b, u32 nb);      /* 2 exactly, 1 but for the case, 0 no */
u16 upper(u16 c);
u32 wlen(const u16 *s);

/* node.c */
int node_get(struct vol *v, u16 pref, u32 lbn, struct node **out);
void node_put(struct node *n);
void nodes_purge(struct vol *v, int all);
int dir_data(struct node *d);
void dir_forget(struct node *d);
int dir_find(struct node *d, const u16 *name, u32 len, struct u26_fid *out, u32 *off);
int walk(struct vol *v, const struct parsed_path *p, int parent, struct node **out);
const struct path_element *last_element(const struct parsed_path *p);
int next_entry(struct node *d, u32 *pos, struct entry *e);      /* 0, E_NO_MORE_FILES */
void node_entry(struct node *n, struct entry *e);
s64 win_time(s64 sec, long nsec);

/* fs.c: what IFSMgr calls */
extern struct vol_table vol_funcs;

/* write.c */
int start_writing(struct vol *v);
u64 vol_free_blocks(struct vol *v);
int vol_begin(struct vol *v);
int vol_sync(struct vol *v, int close);
int node_store(struct node *n);
void flusher(void);
int vol_in_use(struct vol *v);
int cache_full(struct vol *v);
int wo_rests(struct vol *v);
int make_file(struct vol *v, const struct parsed_path *p, const u16 *name, int dir, u32 attr, struct node **out);
int delete_file(struct vol *v, const struct parsed_path *p, int dir);
int rename_file(struct vol *v, const struct parsed_path *from, const struct parsed_path *to, const u16 *name);
int set_size(struct node *n, u32 size);
int write_data(struct node *n, u32 pos, const u8 *data, u32 len, u32 *done);
int set_attr(struct vol *v, const struct parsed_path *p, u32 attr);
void set_time(struct node *n, int which, s64 t);

#endif
