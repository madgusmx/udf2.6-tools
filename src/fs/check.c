/*
 * check.c - Check a UDF volume and repair it (see udf_check.h)
 *
 * 1. The volume opens with opt->check: an integrity descriptor or a bitmap
 *    that cannot be read is made up in RAM (vol->broken says which).
 * 2. The tree is walked breadth first. Every entry becomes a node_t; the
 *    blocks of entries, descriptors and directories are marked in use at
 *    once, those of file contents afterwards, so that when a file and a
 *    structure claim the same block it is the file that gives way.
 * 3. Blocks the bitmap has in use and nobody claims are searched for file
 *    entries: files and directories whose directory was lost.
 * 4. The bitmaps, counts and links found are compared with the recorded ones.
 * 5. Repairs: damaged descriptor lists are cut in place; the rest goes
 *    through the file system layer (src/fs), all under fs_lock, so that the
 *    cache's writer records everything in one commit, the closing mark last.
 *
 * An entry the medium cannot read (as opposed to one that reads and is not
 * an entry) is left alone: another drive may read it. While there is one,
 * blocks nobody claims stay in use.
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs_internal.h"
#include "udf_check.h"

#define NONE            0xFFFFFFFFu
#define MAX_LINES       40              /* lines printed of each kind of problem */
#define MAX_DIR_BYTES   (256u << 20)    /* as the file system layer */
#define SCAN_RUN        256             /* blocks per read of the surface */
#define LOST_FOUND      "lost+found"

enum {
    N_IOERR    = 1 << 0,        /* the medium cannot read (part of) it: left alone */
    N_BAD      = 1 << 1,        /* not a file entry */
    N_ACCEPTED = 1 << 2,        /* in the tree; its blocks are marked */
    N_INLINE   = 1 << 3,
    N_STREAM   = 1 << 4,        /* a stream directory, a stream, an extended attribute file */
    N_STORE    = 1 << 5,        /* rewrite its entry */
    N_DIRSTORE = 1 << 6,        /* rewrite its directory contents */
    N_LINKS    = 1 << 7,        /* wrong link count */
    N_DATA     = 1 << 8,        /* file contents marked */
    N_ZONES    = 1 << 9,        /* the list of damaged zones: its blocks are nobody's contents */
    N_SERIAL   = 1 << 10,
    N_WALKED   = 1 << 11,
};

typedef struct node {
    udf_lbaddr_t  icb;
    uint32_t      next;         /* hash chain */
    uint32_t      parent;       /* node, or NONE */
    char         *name;
    uint32_t      flags;
    uint8_t       ftype;
    uint16_t      links;
    uint32_t      named, subdirs;
    uint64_t      size, uniq;
    udf_lbaddr_t  stream, eafile;       /* pref 0xFFFF: none */
    udf_extent_t *ext;
    uint32_t      next_ext;
    udf_lbaddr_t *aed;
    uint32_t      naed;
} node_t;

/* A cut in place: the descriptor list in this block ends at `off`, or (off 0)
 * the entry's length becomes `size`. */
typedef struct patch {
    uint32_t     node;
    udf_lbaddr_t loc;
    uint32_t     off;
    uint64_t     size;
} patch_t;

/* Something wrong with a name: the idx-th entry of directory `dir`. */
enum { E_DROP, E_FLAG, E_UNIQ };
typedef struct entfix {
    uint32_t dir, idx;
    uint8_t  what, chars;
    uint32_t uniq;
} entfix_t;

/* A part of a file in blocks something else uses. */
typedef struct cross {
    uint32_t node, n, lbn;
    uint64_t fblk;
    uint8_t  type;
} cross_t;

enum { K_STRUCT, K_ENTRY, K_DIR, K_SHARED, K_SPACE, K_COUNT, K_SERIAL, K_LOST, K_MEDIUM, K_MAX };

#define VEC(type, name) type *name; size_t n_##name, cap_##name

typedef struct check {
    const udf_check_opts_t *o;
    udf_check_result_t     *r;
    FILE      *out;
    udf_vol_t *vol;
    uint32_t   bs;
    int        err;             /* out of memory: everything stops */
    VEC(node_t, nodes);
    uint32_t  *hash;
    uint32_t   hcap;
    uint32_t   walked;          /* where walk() goes on */
    VEC(patch_t, patches);
    VEC(entfix_t, fixes);
    VEC(cross_t, crosses);
    VEC(uint32_t, tops);        /* lost entries to put in /lost+found */
    struct run { uint64_t lba; uint32_t n; } *bad;  /* --scan: unreadable */
    size_t     n_bad, cap_bad;
    uint8_t   *used[2];         /* [0] physical partition, [1] metadata partition */
    uint32_t   nbits[2];
    uint32_t   names;           /* names of files (a hard link counts each time) */
    uint32_t   uniqfiles, dirs;
    uint64_t   max_uniq;
    bool       incomplete;      /* something could not be read */
    bool       root_bad, anchor_end, anchor_start, rvds_bad, mirror_stale, mirror_lost;
    uint32_t   lines[K_MAX];
    uint64_t   nprogress;
    struct timespec tprogress;
} check_t;

static bool grow(check_t *c, void **v, size_t n, size_t *cap, size_t sz)
{
    if (n < *cap)
        return true;
    size_t nc = *cap ? *cap * 2 : 64;
    void *t = realloc(*v, nc * sz);
    if (!t) {
        c->err = -ENOMEM;
        return false;
    }
    *v = t;
    *cap = nc;
    return true;
}
#define PUSH(c, name, ...)                                                                        \
    do {                                                                                          \
        if (grow(c, (void **)&(c)->name, (c)->n_##name, &(c)->cap_##name, sizeof(*(c)->name)))     \
            (c)->name[(c)->n_##name++] = __VA_ARGS__;                                             \
    } while (0)

/* ------------------------------------------------------------------------- */
/* messages                                                                  */
/* ------------------------------------------------------------------------- */

static void progress(check_t *c, const char *what, uint64_t n, uint64_t of)
{
    struct timespec t;
    if (!c->o->progress)
        return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (what && (t.tv_sec - c->tprogress.tv_sec) * 1000 + (t.tv_nsec - c->tprogress.tv_nsec) / 1000000 < 300)
        return;
    c->tprogress = t;
    if (what && of)
        fprintf(stderr, "\r%s: %llu of %llu   ", what, (unsigned long long)n, (unsigned long long)of);
    else if (what)
        fprintf(stderr, "\r%s: %llu   ", what, (unsigned long long)n);
    else
        fprintf(stderr, "\r%50s\r", "");
    c->nprogress = what != NULL;
    fflush(stderr);
}

#if defined(__GNUC__)
__attribute__((format(printf, 4, 5)))
#endif
static void problem(check_t *c, int kind, bool fixable, const char *fmt, ...)
{
    va_list ap;
    c->r->problems++;
    if (!fixable)
        c->r->unfixable++;
    if (c->lines[kind]++ >= MAX_LINES)
        return;
    if (c->nprogress)
        progress(c, NULL, 0, 0);
    va_start(ap, fmt);
    vfprintf(c->out, fmt, ap);
    va_end(ap);
    fputs(fixable ? "\n" : " (cannot be repaired)\n", c->out);
}

static void rest_of_lines(check_t *c)
{
    static const char *const what[K_MAX] = { "volume structures", "entries", "directories", "shared blocks", "space",
                                             "counts", "serial numbers", "lost entries", "the medium" };
    for (int k = 0; k < K_MAX; k++)
        if (c->lines[k] > MAX_LINES)
            fprintf(c->out, "... and %u more about %s\n", c->lines[k] - MAX_LINES, what[k]);
}

/* The path of a node, in one of two rotating buffers. */
static const char *path_of(const check_t *c, uint32_t i)
{
    static char buf[2][4096];
    static int which;
    char *b = buf[which ^= 1], *p = b + sizeof(buf[0]) - 1;
    *p = 0;
    for (int hops = 0; i != NONE && c->nodes[i].parent != NONE && hops < 4096; hops++, i = c->nodes[i].parent) {
        const char *n = c->nodes[i].name ? c->nodes[i].name : "?";
        size_t l = strlen(n);
        if ((size_t)(p - b) < l + 8) {
            p -= 4;
            memcpy(p, "/...", 4);
            return p;
        }
        p -= l;
        memcpy(p, n, l);
        *--p = '/';
    }
    if (i != NONE && c->nodes[i].name) {        /* the top of a lost tree, the system streams */
        size_t l = strlen(c->nodes[i].name);
        if ((size_t)(p - b) > l) {
            p -= l;
            memcpy(p, c->nodes[i].name, l);
        }
    }
    return *p ? p : "/";
}

/* ------------------------------------------------------------------------- */
/* nodes and space                                                           */
/* ------------------------------------------------------------------------- */

static uint32_t hash_of(const check_t *c, udf_lbaddr_t a)
{
    return (uint32_t)((((uint64_t)a.pref << 32 | a.lbn) * 0x9E3779B97F4A7C15ull) >> 32) & (c->hcap - 1);
}

static uint32_t find(const check_t *c, udf_lbaddr_t a)
{
    if (!c->hcap)
        return NONE;
    uint32_t i = c->hash[hash_of(c, a)];
    while (i != NONE && (c->nodes[i].icb.lbn != a.lbn || c->nodes[i].icb.pref != a.pref))
        i = c->nodes[i].next;
    return i;
}

static uint32_t add_node(check_t *c, udf_lbaddr_t a)
{
    if (c->n_nodes >= c->hcap) {
        uint32_t cap = c->hcap ? c->hcap * 2 : 4096;
        uint32_t *h = realloc(c->hash, cap * sizeof(*h));
        if (!h) {
            c->err = -ENOMEM;
            return NONE;
        }
        c->hash = h;
        c->hcap = cap;
        for (uint32_t i = 0; i < cap; i++)
            h[i] = NONE;
        for (uint32_t i = 0; i < c->n_nodes; i++) {
            uint32_t k = hash_of(c, c->nodes[i].icb);
            c->nodes[i].next = h[k];
            h[k] = i;
        }
    }
    uint32_t i = (uint32_t)c->n_nodes;
    PUSH(c, nodes, (node_t){ .icb = a, .parent = NONE, .stream = { 0, 0xFFFF }, .eafile = { 0, 0xFFFF } });
    if (c->n_nodes == i)
        return NONE;
    uint32_t k = hash_of(c, a);
    c->nodes[i].next = c->hash[k];
    c->hash[k] = i;
    return i;
}

static int space_index(const check_t *c, uint16_t pref)
{
    if (pref == c->vol->phys_pref)
        return 0;
    return c->vol->meta_pref >= 0 && pref == c->vol->meta_pref ? 1 : -1;
}

static bool in_volume(const check_t *c, udf_lbaddr_t a, uint64_t n)
{
    const udf_vol_t *v = c->vol;
    if (a.pref >= v->npmaps)
        return false;
    if (a.pref == v->virt_pref)
        return a.lbn + n <= v->pmaps[a.pref].vat_n;
    int s = space_index(c, a.pref);
    return s >= 0 && a.lbn + n <= c->nbits[s];
}

static bool bit(const uint8_t *b, uint32_t i) { return b[i >> 3] >> (i & 7) & 1; }

/* Mark [a, a+n) in use; how many of them were already. */
static uint32_t mark(check_t *c, udf_lbaddr_t a, uint32_t n)
{
    int s = space_index(c, a.pref);
    uint32_t twice = 0;
    if (s < 0 || !c->used[s])
        return 0;
    for (uint32_t i = a.lbn; n && i < c->nbits[s]; i++, n--) {
        twice += bit(c->used[s], i);
        c->used[s][i >> 3] |= (uint8_t)(1u << (i & 7));
    }
    return twice;
}

static uint32_t blocks_of(const check_t *c, uint64_t bytes) { return (uint32_t)((bytes + c->bs - 1) / c->bs); }

/* One block: the medium, then (metadata) the mirror copy. */
static int read_block(check_t *c, udf_lbaddr_t a, uint8_t *b)
{
    if (!in_volume(c, a, 1))
        return -ERANGE;
    int err = udf_vol_read(c->vol, a.pref, a.lbn, 1, b);
    return err == -ERANGE || err == -EINVAL ? -ERANGE : err;
}

/* ------------------------------------------------------------------------- */
/* file entries                                                              */
/* ------------------------------------------------------------------------- */

/* Expand the descriptor list at b[off..off+len) (block `loc`) into the node. */
static int load_ads(check_t *c, uint32_t ni, const uint8_t *fe, uint32_t off, uint32_t len, int type)
{
    uint32_t sz = type == AD_SHORT ? 8 : 16, bs = c->bs, cap = 0, n = 0, acap = 0, naed = 0;
    udf_lbaddr_t loc = c->nodes[ni].icb, *aed = NULL;
    udf_extent_t *ext = NULL;
    uint8_t *ab = NULL;
    const uint8_t *b = fe;
    uint64_t sum = 0, size = c->nodes[ni].size;
    const char *why = NULL;
    uint32_t o = off, end = off + len;
    int err = 0;

    for (; o + sz <= end; o += sz) {
        uint32_t raw = get32(b, o), el = raw & EXT_LEN_MASK;
        udf_extent_t e = { .len = el, .type = (uint8_t)(raw >> 30) };
        if (!el)
            break;
        if (type == AD_SHORT)
            e.loc = (udf_lbaddr_t){ get32(b, o + 4), c->nodes[ni].icb.pref };
        else
            udf_lbaddr_get(b + o + 4, &e.loc);
        if (e.type == EXT_NEXT) {
            for (uint32_t k = 0; k < naed && !why; k++)
                if (aed[k].lbn == e.loc.lbn && aed[k].pref == e.loc.pref)
                    why = "its list of blocks loops";
            if (why)
                break;
            uint8_t *nb = ab ? ab : malloc(bs);
            if (!nb) {
                err = -ENOMEM;
                break;
            }
            int e2 = read_block(c, e.loc, nb);
            ab = nb;
            if (e2 && e2 != -ERANGE) {
                err = e2;
                break;
            }
            if (e2 || !udf_tag_ok(nb, bs, TID_AED, e.loc.lbn) || get32(nb, AED_AD_LEN) > bs - AED_SIZE) {
                /* (ab no longer holds the previous block, but `loc` and `o` say where the cut goes) */
                why = "its list of blocks is cut short";
                break;
            }
            if (naed == acap) {
                udf_lbaddr_t *t = realloc(aed, (acap = acap ? acap * 2 : 8) * sizeof(*t));
                if (!t) {
                    err = -ENOMEM;
                    break;
                }
                aed = t;
            }
            aed[naed++] = e.loc;
            loc = e.loc;
            b = ab;
            o = AED_SIZE - sz;
            end = AED_SIZE + get32(ab, AED_AD_LEN);
            continue;
        }
        if (e.type != EXT_UNALLOCATED && !in_volume(c, e.loc, blocks_of(c, el))) {
            why = "it points outside the volume";
            break;
        }
        if (n == cap) {
            udf_extent_t *t = realloc(ext, (cap = cap ? cap * 2 : 4) * sizeof(*t));
            if (!t) {
                err = -ENOMEM;
                break;
            }
            ext = t;
        }
        ext[n++] = e;
        sum += el;
    }
    free(ab);
    node_t *nd = &c->nodes[ni];
    nd->ext = ext;
    nd->next_ext = n;
    nd->aed = aed;
    nd->naed = naed;
    if (err)
        return err;
    if (why)
        PUSH(c, patches, (patch_t){ ni, loc, o, 0 });
    if (sum < size) {
        PUSH(c, patches, (patch_t){ ni, nd->icb, 0, sum });
        nd->size = sum;
    }
    if (why || sum < size) {
        nd->flags |= N_STORE;
        if (!why)
            why = "its list of blocks is too short";
        problem(c, K_ENTRY, !(nd->flags & N_STREAM), "%s: %s: %llu of %llu bytes remain", path_of(c, ni), why,
                (unsigned long long)(sum < size ? sum : size), (unsigned long long)size);
    }
    return 0;
}

/* Read the entry of a new node: N_BAD or N_IOERR set if there is none. The
 * name and parent are set already, for the messages. */
static void load_node(check_t *c, uint32_t ni)
{
    uint8_t *b = malloc(c->bs);
    udf_lbaddr_t a = c->nodes[ni].icb;
    if (!b) {
        c->err = -ENOMEM;
        return;
    }
    progress(c, "entries", c->n_nodes, 0);
    int err = read_block(c, a, b);
    node_t *n = &c->nodes[ni];
    uint16_t id = err ? 0 : get16(b, TAG_IDENT);
    if (err && err != -ERANGE) {
        n->flags |= N_IOERR;
        goto out;
    }
    if (err || (id != TID_FE && id != TID_EFE) || !udf_tag_ok(b, c->bs, id, a.lbn)) {
        n->flags |= N_BAD;
        goto out;
    }
    bool efe = id == TID_EFE;
    uint32_t base = efe ? EFE_SIZE : FE_SIZE;
    uint32_t ea = get32(b, efe ? EFE_EA_LEN : FE_EA_LEN), ad = get32(b, efe ? EFE_AD_LEN : FE_AD_LEN);
    int type = get16(b, ICB_FLAGS) & 7;
    if ((uint64_t)base + ea + ad > c->bs || type == AD_EXT || type > AD_IN_ICB) {
        n->flags |= N_BAD;
        goto out;
    }
    n->ftype = b[ICB_FILE_TYPE];
    n->links = get16(b, FE_LINKS);
    n->size = get64(b, FE_INFO_LEN);
    n->uniq = get64(b, efe ? EFE_UNIQUE_ID : FE_UNIQUE_ID);
    if (get16(b, TAG_SERIAL) != c->vol->serial)
        n->flags |= N_SERIAL;
    if (get32(b, efe ? EFE_EA_ICB : FE_EA_ICB) & EXT_LEN_MASK)
        udf_lbaddr_get(b + (efe ? EFE_EA_ICB : FE_EA_ICB) + 4, &n->eafile);
    if (efe && (get32(b, EFE_STREAM_ICB) & EXT_LEN_MASK))
        udf_lbaddr_get(b + EFE_STREAM_ICB + 4, &n->stream);
    if (type == AD_IN_ICB) {
        n->flags |= N_INLINE;
        if (n->size > ad) {
            problem(c, K_ENTRY, !(n->flags & N_STREAM), "%s: %u of %llu bytes remain", path_of(c, ni), ad,
                    (unsigned long long)n->size);
            PUSH(c, patches, (patch_t){ ni, a, 0, ad });
            n->size = ad;
            n->flags |= N_STORE;
        }
    } else {
        err = load_ads(c, ni, b, base + ea, ad, type);
        if (err == -ENOMEM)
            c->err = err;
        else if (err)
            c->nodes[ni].flags |= N_IOERR;
    }
out:
    free(b);
}

static void set_name(check_t *c, uint32_t ni, uint32_t parent, const char *name)
{
    c->nodes[ni].parent = parent;
    if (!(c->nodes[ni].name = strdup(name)))
        c->err = -ENOMEM;
}

/* The entry is part of the tree: its own blocks are in use. */
static void accept_node(check_t *c, uint32_t ni)
{
    node_t *n = &c->nodes[ni];
    n->flags |= N_ACCEPTED;
    if (ni < c->walked)
        c->walked = ni;                 /* a lost directory, named by another one found after it */
    if (mark(c, n->icb, 1))
        problem(c, K_SHARED, false, "%s: its entry is in a block that is used twice", path_of(c, ni));
    if (n->flags & N_IOERR)
        c->incomplete = true;
    for (uint32_t k = 0; k < n->naed; k++)
        if (mark(c, n->aed[k], 1))
            problem(c, K_SHARED, false, "%s: part of its list of blocks is in a block that is used twice",
                    path_of(c, ni));
    bool dir = n->ftype == FT_DIR || n->ftype == FT_STREAMDIR;
    if (dir && !(n->flags & N_INLINE)) {
        uint32_t twice = 0;
        for (uint32_t k = 0; k < n->next_ext; k++)
            if (n->ext[k].type != EXT_UNALLOCATED)
                twice += mark(c, n->ext[k].loc, blocks_of(c, n->ext[k].len));
        if (twice)
            problem(c, K_SHARED, false, "%s: %u blocks of this directory are used twice", path_of(c, ni), twice);
    }
    if (n->flags & N_STREAM)
        return;
    if (n->uniq > c->max_uniq)
        c->max_uniq = n->uniq;
    if (n->ftype == FT_DIR)
        c->dirs++;
    else
        c->uniqfiles++;
    if (n->flags & N_SERIAL)
        problem(c, K_SERIAL, true, "%s: its entry has another serial number than the volume", path_of(c, ni));
}

/* ------------------------------------------------------------------------- */
/* directories                                                               */
/* ------------------------------------------------------------------------- */

/* The contents of a directory. *holes: some block could not be read. */
static uint8_t *dir_data(check_t *c, uint32_t ni, bool *holes)
{
    node_t *n = &c->nodes[ni];
    uint8_t *d = calloc(1, (size_t)n->size + c->bs + 1);
    *holes = false;
    if (!d) {
        c->err = -ENOMEM;
        return NULL;
    }
    if (n->flags & N_INLINE) {
        uint8_t *b = malloc(c->bs);
        if (!b || read_block(c, n->icb, b)) {
            *holes = true;
        } else {
            bool efe = get16(b, TAG_IDENT) == TID_EFE;
            memcpy(d, b + (efe ? EFE_SIZE + get32(b, EFE_EA_LEN) : FE_SIZE + get32(b, FE_EA_LEN)), (size_t)n->size);
        }
        free(b);
        return d;
    }
    uint64_t pos = 0;
    uint8_t *t = malloc(c->bs);
    for (uint32_t k = 0; t && k < n->next_ext && pos < n->size; k++) {
        const udf_extent_t *e = &n->ext[k];
        for (uint32_t done = 0; done < e->len && pos < n->size;) {
            uint32_t l = e->len - done < c->bs ? e->len - done : c->bs;
            if (l > n->size - pos)
                l = (uint32_t)(n->size - pos);
            udf_lbaddr_t a = { e->loc.lbn + done / c->bs, e->loc.pref };
            if (e->type != EXT_UNALLOCATED) {
                if (read_block(c, a, t))
                    *holes = true;
                else
                    memcpy(d + pos, t, l);
            }
            pos += l;
            done += l;
        }
    }
    free(t);
    return d;
}

static void take_streams(check_t *c, uint32_t ni);

/* A name in directory `dir` (its idx-th) for the entry at `icb`. */
static void edge(check_t *c, uint32_t dir, uint32_t idx, const char *name, udf_lbaddr_t icb, uint8_t chars,
                 uint32_t uniq)
{
    bool stream = c->nodes[dir].flags & N_STREAM, isdir = chars & FIDC_DIRECTORY;
    uint32_t ni = find(c, icb);
    bool fresh = ni == NONE;
    if (fresh) {
        if ((ni = add_node(c, icb)) == NONE)
            return;
        set_name(c, ni, dir, name);
        if (stream)
            c->nodes[ni].flags |= N_STREAM;
        load_node(c, ni);
    }
    if (c->err)
        return;
    node_t *n = &c->nodes[ni];
    const char *where = path_of(c, dir);
    if (!strcmp(where, "/"))
        where = "";
    if (n->flags & N_BAD) {
        problem(c, K_ENTRY, !stream, "%s/%s: there is no file entry at %u:%u: the name is removed", where, name,
                icb.pref, icb.lbn);
        if (!stream)
            PUSH(c, fixes, (entfix_t){ dir, idx, E_DROP, 0, 0 });
        return;
    }
    if (n->flags & N_IOERR) {
        bool drop = c->o->drop_unreadable && !stream;
        problem(c, K_MEDIUM, drop, "%s/%s: the medium cannot read its entry (%u:%u)%s", where, name, icb.pref, icb.lbn,
                drop ? ": the name is removed" : "; another drive may");
        if (drop) {
            PUSH(c, fixes, (entfix_t){ dir, idx, E_DROP, 0, 0 });
            return;
        }
        if (!(n->flags & N_ACCEPTED)) {
            accept_node(c, ni);
            n = &c->nodes[ni];
        }
        n->named++;
        if (!stream && !isdir)
            c->names++;
        return;
    }
    if (stream) {
        if (!(n->flags & N_ACCEPTED)) {
            accept_node(c, ni);
            take_streams(c, ni);
        }
        return;
    }
    if (c->r->open && n->links <= 1 && uniq > (uint32_t)n->uniq && !(n->flags & N_ACCEPTED)) {
        /* Cut while writing: the name was recorded and its entry was not;
         * what is there is the entry of an older, deleted file. */
        problem(c, K_ENTRY, true, "%s/%s: its entry was never written (an older one is there): the name is removed",
                where, name);
        PUSH(c, fixes, (entfix_t){ dir, idx, E_DROP, 0, 0 });
        return;
    }
    if ((n->ftype == FT_DIR) != isdir) {
        bool same = uniq && uniq == (uint32_t)n->uniq;
        if (!same) {
            /* an older entry, left where a newer one was never written */
            problem(c, K_ENTRY, true, "%s/%s: the entry at %u:%u is of %s: the name is removed", where, name,
                    icb.pref, icb.lbn, isdir ? "a file, not a directory" : "a directory, not a file");
            PUSH(c, fixes, (entfix_t){ dir, idx, E_DROP, 0, 0 });
            return;
        }
        problem(c, K_DIR, true, "%s/%s: the name says it is %s", where, name, isdir ? "a directory" : "a file");
        PUSH(c, fixes, (entfix_t){ dir, idx, E_FLAG, (uint8_t)(chars ^ FIDC_DIRECTORY), 0 });
    }
    if (n->ftype == FT_DIR && (n->flags & N_ACCEPTED)) {
        problem(c, K_DIR, true, "%s/%s: a second name of the directory %s: removed", where, name, path_of(c, ni));
        PUSH(c, fixes, (entfix_t){ dir, idx, E_DROP, 0, 0 });
        return;
    }
    if (!(n->flags & N_ACCEPTED)) {
        if (!fresh) {                   /* (a lost entry, or a name refused before) */
            free(n->name);
            n->name = NULL;
            set_name(c, ni, dir, name);
        }
        accept_node(c, ni);
        take_streams(c, ni);
        n = &c->nodes[ni];
    }
    n->named++;
    if (n->ftype == FT_DIR)
        c->nodes[dir].subdirs++;
    else
        c->names++;
    if (uniq && n->links <= 1 && uniq != (uint32_t)n->uniq) {
        problem(c, K_ENTRY, true, "%s/%s: the name was given to another entry (unique ID %u, not %u): its contents may"
                " be those of an older file", where, name, uniq, (uint32_t)n->uniq);
        PUSH(c, fixes, (entfix_t){ dir, idx, E_UNIQ, 0, (uint32_t)n->uniq });
    }
}

static void walk_dir(check_t *c, uint32_t ni)
{
    bool holes, stream = c->nodes[ni].flags & N_STREAM, parent_seen = false, serial = true, badparent = false;
    uint64_t size = c->nodes[ni].size;
    uint32_t idx = 0, badloc = 0;
    if (size > MAX_DIR_BYTES) {
        problem(c, K_DIR, false, "%s: a directory of %llu bytes", path_of(c, ni), (unsigned long long)size);
        c->incomplete = true;
        return;
    }
    uint8_t *d = dir_data(c, ni, &holes);
    if (!d)
        return;
    if (holes) {
        c->nodes[ni].flags |= N_IOERR;
        c->incomplete = true;
        problem(c, K_MEDIUM, false, "%s: the medium cannot read part of this directory; another drive may",
                path_of(c, ni));
    }
    for (uint64_t o = 0; o + FID_IU <= size && !c->err;) {
        bool sound;
        uint32_t len = udf_fid_at(d, o, size, &sound);
        if (!len) {
            uint64_t next = udf_fid_next(d, o, size);
            if (!holes) {
                problem(c, K_DIR, !stream, "%s: bytes %llu-%llu of the directory are damaged: names there are lost",
                        path_of(c, ni), (unsigned long long)o, (unsigned long long)next - 1);
                c->nodes[ni].flags |= N_DIRSTORE;
            }
            o = next;
            continue;
        }
        const uint8_t *f = d + o;
        o += len;
        uint16_t iul = get16(f, FID_IU_LEN);
        uint8_t nl = f[FID_NAME_LEN], chars = f[FID_CHARS];
        udf_lbaddr_t icb;
        udf_lbaddr_get(f + FID_ICB + 4, &icb);
        badloc += !sound;
        if (get16(f, TAG_SERIAL) != c->vol->serial && !stream)
            serial = false;
        if (chars & FIDC_PARENT) {
            uint32_t up = c->nodes[ni].parent;
            udf_lbaddr_t want = up == NONE ? c->nodes[ni].icb : c->nodes[up].icb;
            parent_seen = true;
            if (!stream && (icb.lbn != want.lbn || icb.pref != want.pref))
                badparent = true;
            continue;
        }
        if ((chars & FIDC_DELETED) || !(get32(f, FID_ICB) & EXT_LEN_MASK))
            continue;
        char name[255 * 3 + 1];
        if (udf_cs0_to_utf8(f + FID_IU + iul, nl, name, sizeof(name)) < 0 || !name[0] || (!stream && strchr(name, '/'))) {
            snprintf(name, sizeof(name), "_udf_entry_%llu", (unsigned long long)(o - len));
            if (!stream) {
                problem(c, K_DIR, true, "%s: a name that cannot be used: it becomes %s", path_of(c, ni), name);
                c->nodes[ni].flags |= N_DIRSTORE;
            }
        }
        edge(c, ni, idx++, name, icb, chars, get32(f, FID_ICB + 12));
    }
    free(d);
    if (stream || holes)
        return;
    if (c->nodes[ni].parent == NONE && c->nodes[ni].name)
        badparent = false;                      /* the top of a lost tree: it gets a new one */
    if (!parent_seen || badparent) {
        problem(c, K_DIR, true, "%s: %s", path_of(c, ni), parent_seen ? "its parent is wrong" : "it names no parent");
        c->nodes[ni].flags |= N_DIRSTORE;
    }
    if (!serial || badloc) {
        problem(c, K_SERIAL, true, "%s: names with %s", path_of(c, ni),
                badloc ? "a wrong checksum" : "another serial number than the volume");
        c->nodes[ni].flags |= N_DIRSTORE;
    }
}

/* The named streams and the extended attribute file of an entry. */
static void take_streams(check_t *c, uint32_t ni)
{
    udf_lbaddr_t side[2] = { c->nodes[ni].stream, c->nodes[ni].eafile };
    for (int k = 0; k < 2 && !c->err; k++) {
        if (side[k].pref == 0xFFFF || find(c, side[k]) != NONE)
            continue;
        uint32_t s = add_node(c, side[k]);
        if (s == NONE)
            return;
        set_name(c, s, ni, k ? "(extended attributes)" : "(streams)");
        c->nodes[s].flags |= N_STREAM;
        load_node(c, s);
        if (c->nodes[s].flags & (N_BAD | N_IOERR)) {
            problem(c, K_ENTRY, false, "%s: cannot be read", path_of(c, s));
            c->incomplete = true;
            continue;
        }
        accept_node(c, s);
    }
}

static void walk(check_t *c)
{
    while (c->walked < c->n_nodes && !c->err) {
        uint32_t i = c->walked++;               /* (accept_node may set it back) */
        node_t *n = &c->nodes[i];
        if (!(n->flags & N_ACCEPTED) || (n->flags & (N_IOERR | N_WALKED)) ||
            (n->ftype != FT_DIR && n->ftype != FT_STREAMDIR))
            continue;
        n->flags |= N_WALKED;
        walk_dir(c, i);
    }
}

/* ------------------------------------------------------------------------- */
/* space                                                                     */
/* ------------------------------------------------------------------------- */

/* Blocks of the volume's own structures. */
static void mark_structures(check_t *c)
{
    udf_vol_t *v = c->vol;
    uint16_t pp = (uint16_t)v->phys_pref;
    const udf_part_t *p = &v->parts[v->pmaps[v->phys_pref].part];
    for (uint32_t i = 0; i < v->phys_bm.where.n; i++)
        mark(c, v->phys_bm.where.v[i].loc, blocks_of(c, v->phys_bm.where.v[i].len));
    if (v->broken & UDF_BROKEN_BITMAP)
        mark(c, (udf_lbaddr_t){ p->ubm_lbn, pp }, blocks_of(c, p->ubm_bytes));
    if (v->meta_pref >= 0) {
        const udf_pmap_t *m = &v->pmaps[v->meta_pref];
        const udf_extlist_t *l[2] = { &m->meta, &m->mirror };
        mark(c, (udf_lbaddr_t){ m->meta_lbn, pp }, 1);
        if (m->mirror_lbn != 0xFFFFFFFF)
            mark(c, (udf_lbaddr_t){ m->mirror_lbn, pp }, 1);
        if (m->bitmap_lbn != 0xFFFFFFFF)
            mark(c, (udf_lbaddr_t){ m->bitmap_lbn, pp }, 1);
        for (int k = 0; k < 2; k++)
            for (uint32_t i = 0; i < l[k]->n; i++)
                if (l[k]->v[i].type != EXT_UNALLOCATED && !(k && c->mirror_lost))
                    mark(c, l[k]->v[i].loc, blocks_of(c, l[k]->v[i].len));
        for (uint32_t i = 0; i < v->meta_bm.where.n; i++)
            mark(c, v->meta_bm.where.v[i].loc, blocks_of(c, v->meta_bm.where.v[i].len));
    }
    uint32_t fl = blocks_of(c, get32(v->lvd, LVD_CONTENTS_USE) & EXT_LEN_MASK);
    mark(c, v->fsd_loc, fl ? fl : 1);
    /* spare packets and their tables, should they lie inside the partition */
    const udf_pmap_t *sp = &v->pmaps[v->phys_pref];
    if (sp->kind == PM_SPARABLE) {
        for (unsigned i = 0; i < sp->ntables; i++)
            if (sp->table_loc[i] >= p->start)
                mark(c, (udf_lbaddr_t){ sp->table_loc[i] - p->start, pp }, sp->stable_blocks);
        for (uint32_t i = 0; sp->stable && i < sp->nspare; i++) {
            uint32_t at = get32(sp->stable, ST_MAP + 8 * i + 4);
            if (at >= p->start && at != 0xFFFFFFFF)
                mark(c, (udf_lbaddr_t){ at - p->start, pp }, sp->packet);
        }
    }
}

/* The contents of a file. */
static void mark_data(check_t *c, uint32_t i)
{
    node_t *n = &c->nodes[i];
    if (!(n->flags & N_ACCEPTED) || (n->flags & (N_DATA | N_INLINE | N_ZONES)) || n->ftype == FT_DIR ||
        n->ftype == FT_STREAMDIR)
        return;
    n->flags |= N_DATA;
    uint64_t fblk = 0;
    uint32_t shared = 0;
    for (uint32_t k = 0; k < n->next_ext; k++) {
        udf_extent_t e = n->ext[k];
        uint32_t nb = blocks_of(c, e.len);
        int s = space_index(c, e.loc.pref);
        if (e.type != EXT_UNALLOCATED && s >= 0 && c->used[s]) {
            for (uint32_t b = 0, from = NONE; b <= nb; b++) {
                bool tw = b < nb && bit(c->used[s], e.loc.lbn + b);
                if (tw && from == NONE)
                    from = b;
                if (!tw && from != NONE) {
                    PUSH(c, crosses, (cross_t){ i, b - from, e.loc.lbn + from, fblk + from, e.type });
                    shared += b - from;
                    from = NONE;
                }
            }
            mark(c, e.loc, nb);
        }
        fblk += nb;
    }
    if (shared) {
        bool fix = !(n->flags & N_STREAM);
        problem(c, K_SHARED, fix, "%s: %u blocks are also used by something else%s", path_of(c, i), shared,
                fix ? ": it gets a copy of its own (its contents may be wrong)" : "");
    }
}

static void mark_contents(check_t *c)
{
    for (uint32_t i = 0; i < c->n_nodes && !c->err; i++)
        mark_data(c, i);
}

/* Damaged zones stay in use, whoever had them. */
static void mark_zones(check_t *c)
{
    udf_vol_t *v = c->vol;
    const udf_part_t *p = &v->parts[v->pmaps[v->phys_pref].part];
    if (!v->dev.nzones || !c->used[0])
        return;
    for (unsigned z = 0; z < v->dev.nzones; z++) {
        uint64_t s = v->dev.zones[z].start, e = s + v->dev.zones[z].len;
        s = s > p->start ? s - p->start : 0;
        e = e > p->start ? e - p->start : 0;
        if (e > c->nbits[0])
            e = c->nbits[0];
        if (s < e)
            mark(c, (udf_lbaddr_t){ (uint32_t)s, (uint16_t)v->phys_pref }, (uint32_t)(e - s));
    }
    for (uint32_t i = 0; c->used[1] && i < c->nbits[1]; i++) {
        uint64_t block;
        uint32_t contig;
        if (!udf_vol_map(v, (uint16_t)v->meta_pref, i, &block, &contig) && udf_dev_in_zone(&v->dev, block, 1))
            mark(c, (udf_lbaddr_t){ i, (uint16_t)v->meta_pref }, 1);
    }
}

static bool recorded_used(const check_t *c, int s, uint32_t i)
{
    const udf_bitmap_t *bm = s ? &c->vol->meta_bm : &c->vol->phys_bm;
    return i < bm->nbits && !bit(bm->bits, i);
}

/*
 * Entries nobody names, in blocks the bitmap has in use: their directory was
 * lost. Deleted files do not come back: their blocks are free in the bitmap.
 * When the bitmap itself was lost, every entry left on the medium counts:
 * some may be of deleted files, as far as nothing else took their blocks.
 */
static void find_lost(check_t *c)
{
    udf_vol_t *v = c->vol;
    int s = space_index(c, (uint16_t)v->file_pref);
    bool blind = v->broken & (s == 1 ? UDF_BROKEN_MBITMAP : UDF_BROKEN_BITMAP);
    bool blind0 = v->broken & UDF_BROKEN_BITMAP, blind1 = v->broken & UDF_BROKEN_MBITMAP;
    if (s < 0 || !c->used[s])
        return;
    uint8_t *b = malloc(c->bs);
    uint32_t first = (uint32_t)c->n_nodes;
    if (!b) {
        c->err = -ENOMEM;
        return;
    }
    for (uint32_t i = 0; i < c->nbits[s] && !c->err; i++) {
        udf_lbaddr_t a = { i, (uint16_t)v->file_pref };
        if (bit(c->used[s], i) || (!blind && !recorded_used(c, s, i)) || find(c, a) != NONE)
            continue;
        progress(c, "unclaimed blocks", i, c->nbits[s]);
        uint64_t block;
        uint32_t contig;
        if (udf_vol_map(v, a.pref, a.lbn, &block, &contig) || udf_bc_rescue_read(v->bc, block, b))
            continue;
        uint16_t id = get16(b, TAG_IDENT);
        uint8_t ft = b[ICB_FILE_TYPE];
        if ((id != TID_FE && id != TID_EFE) || !udf_tag_ok(b, c->bs, id, i) || !get16(b, FE_LINKS) ||
            (get16(b, ICB_FLAGS) & 0x2000) ||           /* a stream */
            !(ft == FT_DIR || ft == FT_FILE || ft == FT_SYMLINK || (ft >= FT_BLOCKDEV && ft <= FT_SOCKET && ft != FT_EA)))
            continue;
        uint32_t before = c->r->problems, unfix = c->r->unfixable, lines = c->lines[K_ENTRY];
        size_t np = c->n_patches;
        uint32_t ni = add_node(c, a);
        if (ni == NONE)
            break;
        char name[40];
        snprintf(name, sizeof(name), "/" LOST_FOUND "/entry-%u", i);
        set_name(c, ni, NONE, name);
        c->lines[K_ENTRY] = MAX_LINES;                  /* quiet: not sure it is wanted yet */
        load_node(c, ni);
        c->lines[K_ENTRY] = lines;
        node_t *n = &c->nodes[ni];
        bool whole = !(n->flags & (N_BAD | N_IOERR)) && c->r->problems == before;
        c->r->problems = before;
        c->r->unfixable = unfix;
        c->n_patches = np;
        for (uint32_t k = 0; whole && k < n->next_ext; k++) {
            int es = space_index(c, n->ext[k].loc.pref);
            uint32_t nb = blocks_of(c, n->ext[k].len);
            if (n->ext[k].type == EXT_UNALLOCATED || es < 0)
                continue;
            for (uint32_t q = n->ext[k].loc.lbn; whole && nb; q++, nb--)
                whole = !bit(c->used[es], q) && ((es ? blind1 : blind0) || recorded_used(c, es, q));
        }
        if (!whole)
            n->flags |= N_BAD;
    }
    free(b);
    /* those named by a lost directory come with it */
    uint32_t last = (uint32_t)c->n_nodes;
    for (uint32_t i = first; i < last && !c->err; i++) {
        bool holes;
        if ((c->nodes[i].flags & N_BAD) || c->nodes[i].ftype != FT_DIR || c->nodes[i].size > MAX_DIR_BYTES)
            continue;
        uint8_t *d = dir_data(c, i, &holes);
        for (uint64_t o = 0; d && o + FID_IU <= c->nodes[i].size;) {
            uint32_t len = udf_fid_at(d, o, c->nodes[i].size, NULL);
            if (!len) {
                o = udf_fid_next(d, o, c->nodes[i].size);
                continue;
            }
            udf_lbaddr_t a;
            udf_lbaddr_get(d + o + FID_ICB + 4, &a);
            if (!(d[o + FID_CHARS] & (FIDC_PARENT | FIDC_DELETED)) && find(c, a) != NONE && find(c, a) != i)
                c->nodes[find(c, a)].named = 1;
            o += len;
        }
        free(d);
    }
    for (uint32_t i = first; i < last && !c->err; i++)
        if (!(c->nodes[i].flags & N_BAD) && !c->nodes[i].named)
            PUSH(c, tops, i);
    for (uint32_t i = first; i < last; i++)
        c->nodes[i].named = 0;
    c->walked = first;
    /* directories first, with what they name; then the files nobody has */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t k = 0; k < c->n_tops && !c->err; k++) {
            uint32_t ni = c->tops[k];
            node_t *n = &c->nodes[ni];
            bool dir = n->ftype == FT_DIR;
            if (dir == (pass == 1) || (n->flags & N_BAD))
                continue;
            for (uint32_t q = 0; q < n->next_ext && !(n->flags & N_BAD); q++) {
                int es = space_index(c, n->ext[q].loc.pref);
                for (uint32_t b2 = 0; n->ext[q].type != EXT_UNALLOCATED && es >= 0 && b2 < blocks_of(c, n->ext[q].len); b2++)
                    if (bit(c->used[es], n->ext[q].loc.lbn + b2)) {
                        n->flags |= N_BAD;              /* an older file, its blocks taken by another */
                        break;
                    }
            }
            if ((n->flags & N_BAD) || bit(c->used[s], n->icb.lbn)) {
                n->flags |= N_BAD;
                continue;
            }
            problem(c, K_LOST, true, "a %s of %llu bytes that no directory names: put in /" LOST_FOUND " as entry-%u",
                    dir ? "directory" : "file", (unsigned long long)n->size, n->icb.lbn);
            accept_node(c, ni);
            take_streams(c, ni);
            c->nodes[ni].named = 1;
            if (!dir) {
                c->names++;
                mark_data(c, ni);
            }
            c->r->rescued++;
        }
        walk(c);
        mark_contents(c);
        c->walked = (uint32_t)c->n_nodes;       /* (files have nothing to walk, but their streams do) */
    }
    if (blind && c->r->rescued)
        fprintf(c->out, "the bitmap that says what was deleted is lost: deleted files may be among those\n");
}

static void compare_space(check_t *c)
{
    static const char *const what[2] = { "space bitmap", "metadata bitmap" };
    udf_vol_t *v = c->vol;
    for (int s = 0; s < 2; s++) {
        const udf_bitmap_t *bm = s ? &v->meta_bm : &v->phys_bm;
        uint32_t wrong = 0, lost = 0, nfree = 0;
        if (!c->used[s] || !bm->bits)
            continue;
        if (v->broken & (s ? UDF_BROKEN_MBITMAP : UDF_BROKEN_BITMAP)) {
            problem(c, K_SPACE, true, "the %s cannot be read: it is made again from the files", what[s]);
            continue;
        }
        if (bm->nbits != c->nbits[s])
            problem(c, K_SPACE, true, "the %s covers %u blocks, not %u", what[s], bm->nbits, c->nbits[s]);
        for (uint32_t i = 0; i < c->nbits[s]; i++) {
            bool u = bit(c->used[s], i), r = recorded_used(c, s, i);
            wrong += u && !r;
            lost += !u && r;
            nfree += !r;
        }
        if (wrong)
            problem(c, K_SPACE, true, "the %s has %u blocks in use as free", what[s], wrong);
        if (lost && !c->incomplete)
            problem(c, K_SPACE, true, "the %s has %u blocks as used that nothing uses", what[s], lost);
        else if (lost)
            fprintf(c->out, "%u blocks of the %s that nothing seems to use stay in use (not everything could be read)\n",
                    lost, what[s]);
        c->r->lost_blocks += lost;
        /* the free count of the integrity descriptor */
        uint32_t np = get32(v->lvid, LVID_NUM_PARTS);
        int pref = s ? v->meta_pref : v->phys_pref;
        if (!v->lvid_open && (uint32_t)pref < np) {
            uint32_t rec = get32(v->lvid, LVID_TABLES + 4 * (size_t)pref);
            if (rec != 0xFFFFFFFF && rec != nfree)
                problem(c, K_COUNT, true, "%u free blocks recorded, the %s has %u", rec, what[s], nfree);
        }
    }
}

static void compare_counts(check_t *c)
{
    udf_vol_t *v = c->vol;
    for (uint32_t i = 0; i < c->n_nodes; i++) {
        node_t *n = &c->nodes[i];
        if (!(n->flags & N_ACCEPTED) || (n->flags & (N_STREAM | N_IOERR)))
            continue;
        uint32_t want = n->ftype == FT_DIR ? 1 + n->subdirs : n->named;
        if (n->links != want && !(c->incomplete && want < n->links)) {
            problem(c, K_COUNT, true, "%s: %u links recorded, %u found", path_of(c, i), n->links, want);
            n->flags |= N_LINKS;
        }
    }
    if (v->virt_pref >= 0 || v->lvid_open || c->incomplete)
        return;                 /* (an open volume: the counts are brought up to date anyway) */
    if (v->num_dirs != c->dirs || (v->num_files != c->names && v->num_files != c->uniqfiles))
        problem(c, K_COUNT, true, "%u files and %u directories recorded, %u and %u found", v->num_files, v->num_dirs,
                c->names, c->dirs);
    if (c->max_uniq >= v->next_unique_id && c->max_uniq >= 16)
        problem(c, K_COUNT, true, "the next unique ID (%llu) is in use already (up to %llu)",
                (unsigned long long)v->next_unique_id, (unsigned long long)c->max_uniq);
}

/* ------------------------------------------------------------------------- */
/* volume structures                                                         */
/* ------------------------------------------------------------------------- */

static bool anchor_at(check_t *c, uint64_t at, uint8_t *b)
{
    return at < c->vol->dev.total_blocks && !udf_dev_rescue_read(&c->vol->dev, at, b) &&
           udf_tag_ok(b, c->bs, TID_AVDP, (uint32_t)at);
}

static bool vds_sound(check_t *c, uint32_t loc, uint32_t len, uint8_t *b)
{
    unsigned seen = 0;
    for (uint32_t i = 0; i < len; i++) {
        if (loc + i >= c->vol->dev.total_blocks || udf_dev_rescue_read(&c->vol->dev, loc + i, b) ||
            !udf_tag_ok(b, c->bs, -1, loc + i))
            break;
        uint16_t id = get16(b, TAG_IDENT);
        if (id == TID_TD)
            break;
        seen |= id == TID_PVD ? 1u : id == TID_LVD ? 2u : id == TID_PD ? 4u : 0u;
    }
    return seen == 7;
}

static bool in_part(const udf_vol_t *v, uint64_t at)
{
    for (int i = 0; i < v->nparts; i++)
        if (at >= v->parts[i].start && at < (uint64_t)v->parts[i].start + v->parts[i].length)
            return true;
    return false;
}

/* Are the mirror's blocks the main copy's? (a separate copy of the metadata) */
static uint32_t mirror_differs(check_t *c, bool fix)
{
    udf_vol_t *v = c->vol;
    udf_pmap_t *m = &v->pmaps[v->meta_pref];
    uint32_t differ = 0, i = 0;
    uint8_t *a = malloc(2 * (size_t)c->bs), *b = a ? a + c->bs : NULL;
    if (!a)
        return 0;
    for (uint32_t k = 0; k < m->mirror.n; k++)
        for (uint32_t q = 0; q < blocks_of(c, m->mirror.v[k].len); q++, i++) {
            if (i >= c->nbits[1] || !bit(c->used[1], i))
                continue;
            uint64_t block = (uint64_t)v->parts[v->pmaps[v->phys_pref].part].start + m->mirror.v[k].loc.lbn + q;
            progress(c, "metadata copy", i, c->nbits[1]);
            if (udf_vol_read(v, (uint16_t)v->meta_pref, i, 1, a) ||
                (!udf_dev_rescue_read(&v->dev, block, b) && !memcmp(a, b, c->bs)))
                continue;
            differ++;
            if (fix && udf_vol_write(v, (uint16_t)v->meta_pref, i, 1, a, UDF_BC_META))
                c->err = -EIO;
        }
    free(a);
    return differ;
}

static void check_structures(check_t *c)
{
    udf_vol_t *v = c->vol;
    uint64_t n = v->dev.total_blocks;
    bool ordered = v->dev.seq_grow || v->dev.write_once || v->virt_pref >= 0;
    uint8_t *b = malloc(c->bs);
    if (!b) {
        c->err = -ENOMEM;
        return;
    }
    if (v->broken & UDF_BROKEN_MVDS)
        problem(c, K_STRUCT, !ordered, "the main volume descriptors cannot be read (the reserve copy was used)");
    else if (!ordered && !vds_sound(c, v->rvds_loc, v->rvds_len, b)) {
        c->rvds_bad = true;
        problem(c, K_STRUCT, true, "the reserve copy of the volume descriptors cannot be read");
    }
    if (!ordered) {
        if (!anchor_at(c, UDF_ANCHOR_BLOCK, b)) {
            c->anchor_start = true;
            problem(c, K_STRUCT, true, "the anchor at block %u cannot be read", UDF_ANCHOR_BLOCK);
        }
        /* At the end: only when the volume ends there (it may have been
         * copied to a larger disk, or made shorter than the disc). */
        uint64_t end = (uint64_t)v->parts[v->pmaps[v->phys_pref].part].start +
                       v->parts[v->pmaps[v->phys_pref].part].length;
        if (n > 1024 && end + 1024 > n && !in_part(v, n - 1) && !anchor_at(c, n - 1, b) &&
            !anchor_at(c, n - 257, b)) {
            c->anchor_end = true;
            problem(c, K_STRUCT, true, "there is no anchor at the end of the volume");
        }
    }
    free(b);
    if (v->broken & UDF_BROKEN_LVID)
        problem(c, K_STRUCT, true, "the integrity descriptor cannot be read: it is made again");
    else if (v->lvid_open && v->virt_pref < 0) {
        c->r->open = true;
        problem(c, K_STRUCT, true, "the volume was not closed (power cut, or taken out while it was written)");
    }
    if (v->meta_pref < 0)
        return;
    udf_pmap_t *m = &v->pmaps[v->meta_pref];
    bool rwm = v->meta_bm.bits != NULL;         /* (a read-only volume has no metadata bitmap) */
    if (v->broken & (UDF_BROKEN_META | UDF_BROKEN_MIRROR)) {
        c->mirror_lost = true;
        problem(c, K_STRUCT, rwm, "the entry of the metadata %sfile cannot be read",
                v->broken & UDF_BROKEN_META ? "" : "mirror ");
    } else if (m->mirror_fe) {
        uint64_t a = 0, d = 0;
        bool same = m->meta.n == m->mirror.n;
        for (uint32_t i = 0; i < m->meta.n; i++)
            a += blocks_of(c, m->meta.v[i].len);
        for (uint32_t i = 0; i < m->mirror.n; i++) {
            d += blocks_of(c, m->mirror.v[i].len);
            if (same && i < m->meta.n && m->meta.v[i].loc.lbn != m->mirror.v[i].loc.lbn)
                same = false;
        }
        if (!m->dup_flag && d > a) {
            /* both describe the same blocks, and only the mirror's entry was
             * written after the partition grew: it knows them all */
            udf_extlist_t t = m->meta;
            m->meta = m->mirror;
            m->mirror = t;
            m->meta_size = d * c->bs;
        }
        if (m->dup_flag ? a != d : a != d || !same) {
            c->mirror_lost = true;
            problem(c, K_STRUCT, rwm, "the metadata mirror file does not match the metadata file");
        }
    }
}

/* ------------------------------------------------------------------------- */
/* surface                                                                   */
/* ------------------------------------------------------------------------- */

static void name_files(check_t *c, uint64_t s, uint64_t n)
{
    uint32_t listed = 0;
    for (uint32_t i = 0; i < c->n_nodes; i++) {
        const node_t *nd = &c->nodes[i];
        uint64_t fblk = 0;
        if (!(nd->flags & N_ACCEPTED) || (nd->flags & N_ZONES))
            continue;
        uint64_t block;
        uint32_t contig;
        if (!udf_vol_map(c->vol, nd->icb.pref, nd->icb.lbn, &block, &contig) && block >= s && block < s + n)
            fprintf(c->out, "    %s: its entry\n", path_of(c, i)), listed++;
        for (uint32_t k = 0; k < nd->next_ext; k++) {
            uint32_t nb = blocks_of(c, nd->ext[k].len);
            if (nd->ext[k].type != EXT_UNALLOCATED)
                for (uint32_t q = 0; q < nb; q += contig) {
                    contig = 1;
                    if (udf_vol_map(c->vol, nd->ext[k].loc.pref, nd->ext[k].loc.lbn + q, &block, &contig))
                        continue;
                    if (contig > nb - q)
                        contig = nb - q;
                    uint64_t lo = block > s ? block : s, hi = block + contig < s + n ? block + contig : s + n;
                    if (lo < hi)
                        fprintf(c->out, "    %s: bytes %llu-%llu\n", path_of(c, i),
                                (unsigned long long)(fblk + q + lo - block) * c->bs,
                                (unsigned long long)(fblk + q + hi - block) * c->bs - 1), listed++;
                }
            fblk += nb;
        }
    }
    if (!listed)
        fprintf(c->out, "    no file\n");
}

static void list_zones(check_t *c)
{
    const udf_dev_t *d = &c->vol->dev;
    for (unsigned z = 0; z < d->nzones; z++) {
        fprintf(c->out, "damaged zone: blocks %llu-%llu (%llu KB), set aside\n", (unsigned long long)d->zones[z].start,
                (unsigned long long)(d->zones[z].start + d->zones[z].len - 1),
                (unsigned long long)(d->zones[z].len * c->bs >> 10));
        name_files(c, d->zones[z].start, d->zones[z].len);
    }
}

/* Read every block in use once; what fails is kept in c->bad, by write unit. */
static void scan_surface(check_t *c)
{
    udf_vol_t *v = c->vol;
    uint32_t total = 0, done = 0, unit = v->dev.write_unit ? v->dev.write_unit : 1;
    uint16_t pp = (uint16_t)v->phys_pref;
    uint8_t *b = malloc((size_t)SCAN_RUN * c->bs);
    if (!b || !c->used[0]) {
        free(b);
        if (!b)
            c->err = -ENOMEM;
        else
            fprintf(c->out, "the surface of a write-once volume is not tested\n");
        return;
    }
    for (uint32_t i = 0; i < c->nbits[0]; i++)
        total += bit(c->used[0], i);
    for (uint32_t i = 0; i < c->nbits[0] && !c->err;) {
        uint64_t block;
        uint32_t contig, n = 0;
        if (!bit(c->used[0], i)) {
            i++;
            continue;
        }
        if (udf_vol_map(v, pp, i, &block, &contig) || udf_dev_in_zone(&v->dev, block, 1)) {
            i++;
            done++;
            continue;
        }
        while (n < SCAN_RUN && n < contig && i + n < c->nbits[0] && bit(c->used[0], i + n) &&
               !udf_dev_in_zone(&v->dev, block + n, 1))
            n++;
        progress(c, "reading", done, total);
        if (udf_dev_read_once(&v->dev, block, n, b))
            for (uint32_t k = 0; k < n;) {
                uint32_t q = unit - (uint32_t)((block + k + v->dev.align_shift) % unit);
                if (q > n - k)
                    q = n - k;
                if (udf_dev_read_once(&v->dev, block + k, q, b)) {
                    struct run *l = c->n_bad ? &c->bad[c->n_bad - 1] : NULL;
                    if (l && l->lba + l->n == block + k)
                        l->n += q;
                    else
                        PUSH(c, bad, (struct run){ block + k, q });
                }
                k += q;
            }
        i += n;
        done += n;
    }
    free(b);
    if (c->nprogress)
        progress(c, NULL, 0, 0);
    c->r->damaged_units = (uint32_t)c->n_bad;
    for (size_t k = 0; k < c->n_bad; k++) {
        problem(c, K_MEDIUM, true, "blocks %llu-%llu cannot be read", (unsigned long long)c->bad[k].lba,
                (unsigned long long)(c->bad[k].lba + c->bad[k].n - 1));
        if (k < MAX_LINES)
            name_files(c, c->bad[k].lba, c->bad[k].n);
    }
    if (!c->n_bad && !c->o->quiet)
        fprintf(c->out, "every block in use was read (%llu MB)\n", (unsigned long long)total * c->bs >> 20);
}

/* ------------------------------------------------------------------------- */
/* repairs                                                                   */
/* ------------------------------------------------------------------------- */

static int copy_vds(check_t *c, uint32_t from, uint32_t flen, uint32_t to, uint32_t tlen)
{
    udf_vol_t *v = c->vol;
    uint8_t *b = calloc(1, c->bs);
    int err = b ? 0 : -ENOMEM;
    bool end = false;
    for (uint32_t i = 0; i < tlen && !err; i++) {
        if (!end && i < flen && !udf_dev_rescue_read(&v->dev, from + i, b) && udf_tag_ok(b, c->bs, -1, from + i)) {
            end = get16(b, TAG_IDENT) == TID_TD;
            udf_tag_make(b, get16(b, TAG_IDENT), get16(b, TAG_VERSION), to + i, get16(b, TAG_CRC_LEN));
        } else {
            memset(b, 0, c->bs);
            end = true;
        }
        err = udf_bc_write(v->bc, to + i, 1, b, UDF_BC_META);
    }
    free(b);
    return err;
}

static int put_anchor(check_t *c, uint64_t at)
{
    udf_vol_t *v = c->vol;
    uint8_t *b = malloc(c->bs);
    if (!b)
        return -ENOMEM;
    int err = udf_bc_read(v->bc, v->anchor, 1, b);
    if (!err) {
        udf_tag_make(b, TID_AVDP, get16(b, TAG_VERSION), (uint32_t)at, get16(b, TAG_CRC_LEN));
        err = udf_bc_write(v->bc, at, 1, b, UDF_BC_META);
    }
    free(b);
    return err;
}

/* Cut descriptor lists and lengths in place. */
static int apply_patches(check_t *c)
{
    udf_vol_t *v = c->vol;
    uint8_t *b = malloc(c->bs);
    int err = b ? 0 : -ENOMEM;
    for (size_t i = 0; i < c->n_patches && !err; i++) {
        const patch_t *p = &c->patches[i];
        if (!(c->nodes[p->node].flags & N_ACCEPTED) || (c->nodes[p->node].flags & (N_STREAM | N_IOERR)))
            continue;
        if ((err = udf_vol_read(v, p->loc.pref, p->loc.lbn, 1, b)))
            break;
        uint16_t id = get16(b, TAG_IDENT);
        uint32_t base, lenat, body;
        if (id == TID_AED) {
            base = AED_SIZE;
            lenat = AED_AD_LEN;
        } else {
            bool efe = id == TID_EFE;
            base = (efe ? EFE_SIZE : FE_SIZE) + get32(b, efe ? EFE_EA_LEN : FE_EA_LEN);
            lenat = efe ? EFE_AD_LEN : FE_AD_LEN;
        }
        if (p->off) {
            memset(b + p->off, 0, c->bs - p->off);
            put32(b, lenat, p->off - base);
        } else {
            put64(b, FE_INFO_LEN, p->size);
            if (id == TID_EFE && get64(b, EFE_OBJECT_SIZE) > p->size && v->stream_root.pref == 0xFFFF)
                put64(b, EFE_OBJECT_SIZE, p->size);
        }
        body = base + get32(b, lenat) - TAG_SIZE;
        udf_tag_make(b, id, get16(b, TAG_VERSION), p->loc.lbn, body);
        err = udf_vol_write(v, p->loc.pref, p->loc.lbn, 1, b, UDF_BC_META);
    }
    free(b);
    return err;
}

/* An empty root directory over the one that was lost. */
static int make_root(check_t *c)
{
    udf_vol_t *v = c->vol;
    uint8_t *b = malloc(c->bs), fid[64] = { 0 };
    if (!b)
        return -ENOMEM;
    uint32_t l = udf_vol_make_fid(v, fid, FIDC_DIRECTORY | FIDC_PARENT, v->root, NULL, 0, v->root.lbn);
    udf_vol_make_efe(v, b, v->root.lbn, FT_DIR, AD_IN_ICB, l, 0, fid, l);
    put32(b, FE_PERMS, fs_perms_from_mode(0755));
    udf_tag_make(b, TID_EFE, get16(b, TAG_VERSION), v->root.lbn, EFE_SIZE + l - TAG_SIZE);
    int err = udf_vol_write(v, v->root.pref, v->root.lbn, 1, b, UDF_BC_META);
    free(b);
    return err;
}

/* The metadata file's entry or its mirror's made again from the other one. */
static int redo_mirror(check_t *c)
{
    udf_vol_t *v = c->vol;
    udf_pmap_t *m = &v->pmaps[v->meta_pref];
    int err;
    if (v->broken & UDF_BROKEN_META) {          /* what was read is the mirror's entry */
        m->meta_fe[ICB_FILE_TYPE] = FT_METADATA;
        put32(m->meta_fe, TAG_LOCATION, m->meta_lbn);
    }
    if (m->mirror_lbn == 0xFFFFFFFF) {
        m->fes_dirty = true;
        return 0;
    }
    if (!m->mirror_fe && !(m->mirror_fe = malloc(c->bs)))
        return -ENOMEM;
    memcpy(m->mirror_fe, m->meta_fe, c->bs);
    m->mirror_fe[ICB_FILE_TYPE] = FT_METADATA_MIRROR;
    put32(m->mirror_fe, TAG_LOCATION, m->mirror_lbn);
    m->mirror.n = 0;
    if (!m->dup_flag) {
        for (uint32_t i = 0; i < m->meta.n; i++)
            if ((err = udf_extlist_push(&m->mirror, m->meta.v[i])))
                return err;
    } else {
        /* a copy of its own, in new blocks, extent by extent */
        uint32_t align = m->align_unit > m->alloc_unit ? m->align_unit : m->alloc_unit;
        for (uint32_t i = 0; i < m->meta.n; i++) {
            uint32_t lbn;
            if ((err = udf_vol_alloc_aligned(v, UDF_SPACE_DATA, blocks_of(c, m->meta.v[i].len), align ? align : 1, &lbn)))
                return err;
            udf_extent_t e = m->meta.v[i];
            e.loc.lbn = lbn;
            if ((err = udf_extlist_push(&m->mirror, e)))
                return err;
        }
        m->duplicate = true;
    }
    m->fes_dirty = true;
    return 0;
}

static int own_copy(check_t *c, udf_fs_t *fs, const cross_t *x)
{
    udf_vol_t *v = c->vol;
    udf_inode_t *in;
    const node_t *n = &c->nodes[x->node];
    int err = fs_iget(fs, n->icb, &in);
    uint8_t *b = malloc(c->bs);
    if (!err && !b)
        err = -ENOMEM;
    for (uint32_t done = 0; done < x->n && !err;) {
        uint32_t lbn, got;
        uint16_t pref = (uint16_t)v->phys_pref;
        if ((err = udf_vol_alloc(v, UDF_SPACE_DATA, x->n - done, UINT32_MAX, &lbn, &got)))
            break;
        for (uint32_t k = 0; k < got && !err && x->type == EXT_RECORDED; k++) {
            if (udf_vol_read(v, pref, x->lbn + done + k, 1, b))
                memset(b, 0, c->bs);
            err = udf_vol_write(v, pref, lbn + k, 1, b, UDF_BC_DATA);
        }
        if (!err)
            err = fs_remap(fs, in, x->fblk + done, got, lbn);
        done += got;
    }
    free(b);
    if (!err) {
        fs_mark_dirty(fs, in);
        err = fs_inode_reserve_ads(fs, in);
    }
    return err;
}

static int cmp_fix(const void *a, const void *b)
{
    const entfix_t *x = a, *y = b;
    if (x->dir != y->dir)
        return x->dir < y->dir ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

/* The names of one directory. f[0..n): its fixes, in order. */
static int fix_dir(check_t *c, udf_fs_t *fs, const entfix_t *f, size_t n, uint32_t dir)
{
    udf_inode_t *d;
    int err = fs_iget(fs, c->nodes[dir].icb, &d);
    if (!err)
        err = fs_dir_load(fs, d);
    if (err)
        return err;
    char **drop = calloc(n ? n : 1, sizeof(*drop));
    if (!drop)
        return -ENOMEM;
    for (size_t i = 0; i < n; i++) {
        if (f[i].idx >= d->nents)
            continue;
        udf_dirent_t *e = d->ents[f[i].idx];
        if (f[i].what == E_DROP)
            drop[i] = strdup(e->name);
        else if (f[i].what == E_FLAG)
            e->chars = f[i].chars & (FIDC_HIDDEN | FIDC_DIRECTORY | FIDC_METADATA);
        else
            e->uniq = f[i].uniq;
    }
    for (size_t i = 0; i < n; i++)
        if (drop[i]) {
            int e2 = fs_dir_remove(fs, d, drop[i]);
            if (!err)
                err = e2;
            free(drop[i]);
        }
    free(drop);
    uint32_t up = c->nodes[dir].parent;
    d->parent = up == NONE ? d->icb : c->nodes[up].icb;
    d->dir_dirty = true;
    d->raw[TAG_SERIAL] = (uint8_t)c->vol->serial;
    d->raw[TAG_SERIAL + 1] = (uint8_t)(c->vol->serial >> 8);
    fs_mark_dirty(fs, d);
    return err ? err : fs_dir_reserve(fs, d);
}

/* The lost entries, in /lost+found. */
static int put_lost(check_t *c, udf_fs_t *fs)
{
    if (!c->r->rescued)
        return 0;
    udf_inode_t *lf = NULL;
    udf_dirent_t *e = fs_dir_find(fs->root, LOST_FOUND);
    int err;
    if (e) {
        if (!(e->chars & FIDC_DIRECTORY))
            return -EEXIST;
        if ((err = fs_iget(fs, e->icb, &lf)) || (err = fs_dir_load(fs, lf)))
            return err;
    } else {
        if ((err = fs_inode_new(fs, fs->root, FT_DIR, UINT32_MAX, UINT32_MAX, fs_perms_from_mode(0755), &lf)))
            return err;
        lf->links = 1;
        if ((err = fs_dir_add(fs, fs->root, LOST_FOUND, lf)))
            return err;
        fs->root->links++;
        c->dirs++;
        fs_mark_dirty(fs, fs->root);
    }
    for (size_t i = 0; i < c->n_tops; i++) {
        udf_inode_t *in;
        char name[64];
        uint32_t lbn = c->nodes[c->tops[i]].icb.lbn;
        if (!(c->nodes[c->tops[i]].flags & N_ACCEPTED) || c->nodes[c->tops[i]].parent != NONE)
            continue;
        if ((err = fs_iget(fs, c->nodes[c->tops[i]].icb, &in)))
            return err;
        snprintf(name, sizeof(name), "entry-%u", lbn);
        for (unsigned k = 2; fs_dir_find(lf, name); k++)
            snprintf(name, sizeof(name), "entry-%u-%u", lbn, k);
        if ((err = fs_dir_add(fs, lf, name, in)))
            return err;
        if (in->ftype == FT_DIR) {
            if ((err = fs_dir_load(fs, in)))
                return err;
            in->parent = lf->icb;
            in->dir_dirty = true;
            lf->links++;
        }
        fs_mark_dirty(fs, in);
    }
    return 0;
}

/* Everything, with fs_lock held. *fs_out owns the volume once it is set. */
static int repair_locked(check_t *c, udf_fs_t **fs_out)
{
    udf_vol_t *v = c->vol;
    int err = 0;
    for (int s = 0; s < 2 && !err; s++) {
        const udf_bitmap_t *bm = s ? &v->meta_bm : &v->phys_bm;
        if (!c->used[s] || !bm->bits)
            continue;
        if (c->incomplete && !(v->broken & (s ? UDF_BROKEN_MBITMAP : UDF_BROKEN_BITMAP)))
            for (uint32_t i = 0; i < c->nbits[s]; i++)
                if (recorded_used(c, s, i))
                    c->used[s][i >> 3] |= (uint8_t)(1u << (i & 7));
        err = udf_vol_set_bitmap(v, s ? UDF_SPACE_META : UDF_SPACE_DATA, c->used[s], c->nbits[s]);
    }
    if (!err && (v->broken & UDF_BROKEN_MVDS))
        err = copy_vds(c, v->rvds_loc, v->rvds_len, v->mvds_loc, v->mvds_len);
    if (!err && c->rvds_bad)
        err = copy_vds(c, v->mvds_loc, v->mvds_len, v->rvds_loc, v->rvds_len);
    if (!err && c->anchor_end)
        err = put_anchor(c, v->dev.total_blocks - 1);
    if (!err && c->anchor_start)
        err = put_anchor(c, UDF_ANCHOR_BLOCK);
    if (!err && c->mirror_lost)
        err = redo_mirror(c);
    if (!err)
        err = apply_patches(c);
    if (!err && c->root_bad)
        err = make_root(c);
    if (c->max_uniq >= v->next_unique_id)
        v->next_unique_id = c->max_uniq + 1;
    if (v->next_unique_id < 16)
        v->next_unique_id = 16;
    if (err)
        return err;
    udf_fs_t *fs;
    err = fs_attach(v, 0, 0, &fs);
    *fs_out = fs;
    if (err)
        return err;
    for (size_t i = 0; i < c->n_crosses && !err; i++)
        if (!(c->nodes[c->crosses[i].node].flags & N_STREAM))
            err = own_copy(c, fs, &c->crosses[i]);
    /* names: the fixes of each directory together */
    if (c->n_fixes)
        qsort(c->fixes, c->n_fixes, sizeof(*c->fixes), cmp_fix);
    for (size_t i = 0, k; i < c->n_fixes && !err; i = k) {
        for (k = i; k < c->n_fixes && c->fixes[k].dir == c->fixes[i].dir; k++)
            ;
        c->nodes[c->fixes[i].dir].flags &= ~(uint32_t)N_DIRSTORE;
        if (!(c->nodes[c->fixes[i].dir].flags & N_IOERR))
            err = fix_dir(c, fs, &c->fixes[i], k - i, c->fixes[i].dir);
    }
    for (uint32_t i = 0; i < c->n_nodes && !err; i++) {
        node_t *n = &c->nodes[i];
        if (!(n->flags & N_ACCEPTED) || (n->flags & (N_STREAM | N_IOERR)))
            continue;
        if (n->flags & N_DIRSTORE)
            err = fix_dir(c, fs, NULL, 0, i);
        if (!err && (n->flags & (N_LINKS | N_STORE | N_SERIAL))) {
            udf_inode_t *in;
            if ((err = fs_iget(fs, n->icb, &in)))
                break;
            put16(in->raw, TAG_SERIAL, v->serial);
            in->links = (uint16_t)(n->ftype == FT_DIR ? 1 + n->subdirs : n->named);
            if ((err = fs_inode_reserve_ads(fs, in)))
                break;
            fs_mark_dirty(fs, in);
        }
    }
    if (!err)
        err = put_lost(c, fs);
    v->num_files = c->names;
    v->num_dirs = c->dirs;
    if (!err && v->meta_pref >= 0 && v->pmaps[v->meta_pref].dup_flag && (c->mirror_stale || c->mirror_lost))
        mirror_differs(c, true);
    udf_vol_touch(v);
    for (size_t i = 0; i < c->n_bad; i++)
        udf_vol_write_failed_cb(v, c->bad[i].lba, c->bad[i].n, -EIO);
    return err ? err : c->err;
}

static int repair(check_t *c, udf_fs_t **fs)
{
    udf_vol_t *v = c->vol;
    /* Open first, on the medium: a power cut during the repair must not
     * leave a closed volume half repaired. */
    if (!v->lvid_open || (v->broken & UDF_BROKEN_LVID)) {
        pthread_mutex_lock(&v->fs_lock);
        v->lvid_marked_open = false;
        udf_vol_touch(v);
        pthread_mutex_unlock(&v->fs_lock);
        int err = udf_bc_sync(v->bc);
        if (err)
            return err;
    }
    pthread_mutex_lock(&v->fs_lock);
    int err = repair_locked(c, fs);
    if (err)
        v->rw = false;                  /* nothing of it is recorded */
    pthread_mutex_unlock(&v->fs_lock);
    return err;
}

/* ------------------------------------------------------------------------- */

static void check_tree(check_t *c)
{
    udf_vol_t *v = c->vol;
    /* the system streams first: they say which stream is the zones' list */
    if (v->stream_root.pref != 0xFFFF) {
        uint32_t s = add_node(c, v->stream_root);
        if (s == NONE)
            return;
        set_name(c, s, NONE, "(system streams)");
        c->nodes[s].flags |= N_STREAM;
        if (v->nas_loc.pref != 0xFFFF) {
            uint32_t z = add_node(c, v->nas_loc);
            if (z == NONE)
                return;
            set_name(c, z, s, "(damaged zones)");
            c->nodes[z].flags |= N_STREAM | N_ZONES;
            load_node(c, z);
        }
        load_node(c, s);
        if (c->nodes[s].flags & (N_BAD | N_IOERR)) {
            problem(c, K_STRUCT, false, "the system stream directory cannot be read");
            c->incomplete = true;
        } else {
            accept_node(c, s);
        }
    }
    uint32_t r = find(c, v->root);
    if (r == NONE && (r = add_node(c, v->root)) == NONE)
        return;
    load_node(c, r);
    node_t *n = &c->nodes[r];
    if (!(n->flags & (N_BAD | N_IOERR)) && n->ftype != FT_DIR)
        n->flags |= N_BAD;
    if ((n->flags & N_IOERR) && !c->o->drop_unreadable) {
        problem(c, K_MEDIUM, false, "the medium cannot read the root directory; another drive may");
        c->incomplete = true;
        return;
    }
    if (n->flags & (N_BAD | N_IOERR)) {
        problem(c, K_STRUCT, true, "the root directory is lost: a new one is made, what it named goes to /" LOST_FOUND);
        c->root_bad = true;
        n->flags = 0;
        n->links = 1;
        n->ftype = FT_DIR;
        n->size = 0;
        n->uniq = 0;
        free(n->ext);
        n->ext = NULL;
        n->next_ext = 0;
        n->naed = 0;
        n->stream = n->eafile = (udf_lbaddr_t){ 0, 0xFFFF };
        n->flags |= N_INLINE;
        c->dirs++;
        mark(c, n->icb, 1);
        n->flags |= N_ACCEPTED;
        c->walked = (uint32_t)c->n_nodes;       /* nothing to read in it */
        for (uint32_t i = 0; i < r; i++)
            if ((c->nodes[i].flags & N_ACCEPTED) && c->nodes[i].ftype == FT_STREAMDIR)
                walk_dir(c, i);
    } else {
        accept_node(c, r);
        take_streams(c, r);
    }
    walk(c);
    mark_contents(c);
    if (!c->err)
        find_lost(c);
    mark_zones(c);
}

static int init_space(check_t *c)
{
    udf_vol_t *v = c->vol;
    c->nbits[0] = v->parts[v->pmaps[v->phys_pref].part].length;
    if (v->meta_pref >= 0) {
        const udf_pmap_t *m = &v->pmaps[v->meta_pref];
        uint64_t n = 0;
        for (uint32_t i = 0; i < m->meta.n; i++)
            n += blocks_of(c, m->meta.v[i].len);
        if (m->meta_size / c->bs < n)
            n = m->meta_size / c->bs;
        c->nbits[1] = (uint32_t)n;
    }
    if (v->virt_pref >= 0)
        return 0;                       /* write-once: blocks are never given back, there is nothing to add up */
    for (int s = 0; s < 2; s++)
        if (c->nbits[s] && !(c->used[s] = calloc(1, c->nbits[s] / 8 + 1)))
            return -ENOMEM;
    return 0;
}

static void free_all(check_t *c)
{
    for (size_t i = 0; i < c->n_nodes; i++) {
        free(c->nodes[i].name);
        free(c->nodes[i].ext);
        free(c->nodes[i].aed);
    }
    free(c->nodes);
    free(c->hash);
    free(c->patches);
    free(c->fixes);
    free(c->crosses);
    free(c->tops);
    free(c->bad);
    free(c->used[0]);
    free(c->used[1]);
}

int udf_check_closed(const char *path)
{
    udf_vol_options_t vo = { .read_only = true };
    udf_vol_t *v;
    int err = udf_vol_open(path, &vo, &v);
    if (err)
        return err;
    int closed = !v->lvid_open || v->virt_pref >= 0;
    udf_vol_close(v);
    return closed;
}

int udf_check(const char *path, const udf_check_opts_t *o, udf_check_result_t *r)
{
    check_t ck = { .o = o, .r = r, .out = o->out ? o->out : stdout }, *c = &ck;
    memset(r, 0, sizeof(*r));
    udf_vol_options_t vo = { .read_only = !o->repair, .force = true, .check = true };
    int err = udf_vol_open(path, &vo, &c->vol);
    if (err)
        return err;
    udf_vol_t *v = c->vol;
    c->bs = v->bs;
    v->dev.fill_unreadable = true;
    bool can = v->virt_pref < 0 && v->phys_bm.bits && (v->meta_pref < 0 || v->meta_bm.bits);
    check_structures(c);
    if (!(err = c->err) && !(err = init_space(c))) {
        mark_structures(c);
        check_tree(c);
        if (!c->err && v->meta_pref >= 0 && v->pmaps[v->meta_pref].duplicate && !c->mirror_lost && c->used[1]) {
            uint32_t d = mirror_differs(c, false);
            if (d) {
                c->mirror_stale = true;
                problem(c, K_STRUCT, true, "%u blocks of the metadata copy differ from the metadata", d);
            }
        }
        compare_space(c);
        compare_counts(c);
        if (o->scan && !c->err)
            scan_surface(c);
        if (c->nprogress)
            progress(c, NULL, 0, 0);
        rest_of_lines(c);
        if (o->list)
            list_zones(c);
        err = c->err;
    }
    r->write_once = v->virt_pref >= 0;
    r->files = c->names;
    r->dirs = c->dirs;
    for (uint32_t i = 0; c->used[0] && i < c->nbits[0]; i++)
        r->free_blocks += !bit(c->used[0], i);
    udf_fs_t *fs = NULL;
    if (!err && o->repair && r->problems > r->unfixable) {
        if (!can || !v->rw) {
            fprintf(c->out, "this volume cannot be written: nothing is repaired\n");
            err = -EROFS;
        } else if (!(err = repair(c, &fs))) {
            r->repaired = true;
            /* what cannot be read is set aside by the commit, if it can be */
            if (c->n_bad && !(err = udf_bc_sync(v->bc)))
                for (size_t i = 0; i < c->n_bad; i++)
                    if (!udf_dev_in_zone(&v->dev, c->bad[i].lba, 1) && v->pmaps[v->phys_pref].kind != PM_SPARABLE) {
                        fprintf(c->out, "blocks %llu-%llu could not be set aside\n", (unsigned long long)c->bad[i].lba,
                                (unsigned long long)(c->bad[i].lba + c->bad[i].n - 1));
                        r->left++;
                    }
        }
    }
    int e2;
    if (fs)
        e2 = udf_fs_unmount(fs);
    else
        e2 = udf_vol_close(v);
    if (!err && e2)
        err = e2;
    if (err)
        r->repaired = false;
    free_all(c);
    return err;
}
