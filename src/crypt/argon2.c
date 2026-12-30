/*
 * argon2.c - BLAKE2b (RFC 7693) and Argon2id (RFC 9106, version 0x13)
 *
 * Portable C, no library. LUKS2 derives the key of a key slot from the
 * passphrase with Argon2id. The lanes of a slice are filled on threads
 * (pthreads; build with UDF_CRYPT_NO_THREADS to fill them one by one, with
 * the same result).
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifndef UDF_CRYPT_NO_THREADS
#include <pthread.h>
#endif

#include "udf_crypt.h"

#ifdef __linux__
#include <stdio.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Argon2id cannot be computed in less memory than the key slot asks: that
 * is what it is for. A slot made on a large machine (1 GiB by default)
 * still opens on one with less RAM (an old system, a 486 with 8 MB): the
 * memory is then a file in $TMPDIR, /var/tmp or /tmp, written in full first
 * (so a full disk is an error, not a crash), wiped and removed at the end.
 * Much slower; nothing changes where the RAM is there. */
static void *mem_file(size_t n)
{
    static const char *dirs[3];
    char path[4096];
    unsigned i;
    dirs[0] = getenv("TMPDIR"); dirs[1] = "/var/tmp"; dirs[2] = "/tmp";
    for (i = 0; i < 3; i++) {
        struct statvfs st;
        static char zero[65536];
        size_t done = 0;
        void *m;
        int fd;
        if (!dirs[i] || !dirs[i][0] || statvfs(dirs[i], &st))
            continue;
        /* (Linux 2.2 leaves f_frsize unset: there it is 1 or anything) */
        unsigned long fr = st.f_frsize >= 512 && st.f_frsize <= st.f_bsize ? st.f_frsize : st.f_bsize;
        if ((unsigned long long)st.f_bavail * fr < (unsigned long long)n + (64u << 20))
            continue;
        snprintf(path, sizeof(path), "%s/udf26-argon2.XXXXXX", dirs[i]);
        if ((fd = mkstemp(path)) < 0)
            continue;
        unlink(path);
        while (done < n) {
            size_t k = n - done < sizeof(zero) ? n - done : sizeof(zero);
            ssize_t w = write(fd, zero, k);
            if (w <= 0)
                break;
            done += (size_t)w;
        }
        m = done == n ? mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);
        if (m != MAP_FAILED) {
            fprintf(stderr, "udf26: the passphrase needs %lu MB of memory, more than is free here: "
                    "it is worked out in %s instead (slow; at once with the disc's volume key file, "
                    "udf26-tools save-key on a larger machine)\n", (unsigned long)(n >> 20), dirs[i]);
            return m;
        }
    }
    return NULL;
}

static void mem_file_free(void *m, size_t n)
{
    memset(m, 0, n);
    msync(m, n, MS_SYNC);
    munmap(m, n);
}
#endif

/* ---------- BLAKE2b ---------- */

static const uint64_t B2IV[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
};

static const uint8_t SIGMA[12][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 }
};

#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24 |
           (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
}

static void put_le64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void b2_compress(udf_blake2b_t *c, const uint8_t *blk, int last)
{
    uint64_t m[16], v[16];
    int i, r;

    for (i = 0; i < 16; i++)
        m[i] = le64(blk + 8 * i);
    for (i = 0; i < 8; i++) {
        v[i] = c->h[i];
        v[i + 8] = B2IV[i];
    }
    v[12] ^= c->t[0];
    v[13] ^= c->t[1];
    if (last)
        v[14] = ~v[14];
#define B2G(a, b, cc, d, x, y)                 \
    do {                                       \
        v[a] = v[a] + v[b] + (x);              \
        v[d] = ROR64(v[d] ^ v[a], 32);         \
        v[cc] = v[cc] + v[d];                  \
        v[b] = ROR64(v[b] ^ v[cc], 24);        \
        v[a] = v[a] + v[b] + (y);              \
        v[d] = ROR64(v[d] ^ v[a], 16);         \
        v[cc] = v[cc] + v[d];                  \
        v[b] = ROR64(v[b] ^ v[cc], 63);        \
    } while (0)
    for (r = 0; r < 12; r++) {
        const uint8_t *s = SIGMA[r];
        B2G(0, 4, 8, 12, m[s[0]], m[s[1]]);
        B2G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        B2G(2, 6, 10, 14, m[s[4]], m[s[5]]);
        B2G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        B2G(0, 5, 10, 15, m[s[8]], m[s[9]]);
        B2G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        B2G(2, 7, 8, 13, m[s[12]], m[s[13]]);
        B2G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
#undef B2G
    for (i = 0; i < 8; i++)
        c->h[i] ^= v[i] ^ v[i + 8];
}

void udf_blake2b_init(udf_blake2b_t *c, unsigned outlen)
{
    int i;
    for (i = 0; i < 8; i++)
        c->h[i] = B2IV[i];
    c->h[0] ^= 0x01010000ULL ^ outlen;
    c->t[0] = c->t[1] = 0;
    c->nbuf = 0;
    c->outlen = outlen;
}

void udf_blake2b_update(udf_blake2b_t *c, const void *data, size_t n)
{
    const uint8_t *p = data;

    while (n) {
        size_t k;
        if (c->nbuf == 128) {           /* only compressed once more data follows */
            c->t[0] += 128;
            if (c->t[0] < 128)
                c->t[1]++;
            b2_compress(c, c->buf, 0);
            c->nbuf = 0;
        }
        k = 128 - c->nbuf;
        if (k > n)
            k = n;
        memcpy(c->buf + c->nbuf, p, k);
        c->nbuf += (unsigned)k;
        p += k;
        n -= k;
    }
}

void udf_blake2b_final(udf_blake2b_t *c, uint8_t *out)
{
    uint8_t h[64];
    int i;

    c->t[0] += c->nbuf;
    if (c->t[0] < c->nbuf)
        c->t[1]++;
    memset(c->buf + c->nbuf, 0, 128 - c->nbuf);
    b2_compress(c, c->buf, 1);
    for (i = 0; i < 8; i++)
        put_le64(h + 8 * i, c->h[i]);
    memcpy(out, h, c->outlen);
    udf_crypt_wipe(h, sizeof(h));
    udf_crypt_wipe(c, sizeof(*c));
}

/* H' of RFC 9106: a hash of any length */
static void hprime(uint8_t *out, uint32_t outlen, const uint8_t *in, size_t inlen)
{
    udf_blake2b_t c;
    uint8_t len[4], v[64];

    put_le32(len, outlen);
    if (outlen <= 64) {
        udf_blake2b_init(&c, outlen);
        udf_blake2b_update(&c, len, 4);
        udf_blake2b_update(&c, in, inlen);
        udf_blake2b_final(&c, out);
        return;
    }
    udf_blake2b_init(&c, 64);
    udf_blake2b_update(&c, len, 4);
    udf_blake2b_update(&c, in, inlen);
    udf_blake2b_final(&c, v);
    memcpy(out, v, 32);
    out += 32;
    outlen -= 32;
    while (outlen > 64) {
        udf_blake2b_init(&c, 64);
        udf_blake2b_update(&c, v, 64);
        udf_blake2b_final(&c, v);
        memcpy(out, v, 32);
        out += 32;
        outlen -= 32;
    }
    udf_blake2b_init(&c, outlen);
    udf_blake2b_update(&c, v, 64);
    udf_blake2b_final(&c, out);
    udf_crypt_wipe(v, sizeof(v));
}

/* ---------- Argon2id ---------- */

#define QWORDS 128                      /* 1024-byte block */
#define SLICES 4

typedef struct { uint64_t v[QWORDS]; } blk_t;

static uint64_t fBlaMka(uint64_t x, uint64_t y)
{
    return x + y + 2 * (uint64_t)(uint32_t)x * (uint32_t)y;
}

#define GB(a, b, c, d)                          \
    do {                                        \
        a = fBlaMka(a, b); d = ROR64(d ^ a, 32); \
        c = fBlaMka(c, d); b = ROR64(b ^ c, 24); \
        a = fBlaMka(a, b); d = ROR64(d ^ a, 16); \
        c = fBlaMka(c, d); b = ROR64(b ^ c, 63); \
    } while (0)

#define ROUND(v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11, v12, v13, v14, v15) \
    do {                                                                             \
        GB(v0, v4, v8, v12); GB(v1, v5, v9, v13); GB(v2, v6, v10, v14); GB(v3, v7, v11, v15); \
        GB(v0, v5, v10, v15); GB(v1, v6, v11, v12); GB(v2, v7, v8, v13); GB(v3, v4, v9, v14); \
    } while (0)

/* next = G(prev, ref) (xor the old next when with_xor) */
static void fill_block(const blk_t *prev, const blk_t *ref, blk_t *next, int with_xor)
{
    blk_t r, t;
    uint64_t *v = r.v;
    int i;

    for (i = 0; i < QWORDS; i++)
        r.v[i] = prev->v[i] ^ ref->v[i];
    t = r;
    if (with_xor)
        for (i = 0; i < QWORDS; i++)
            t.v[i] ^= next->v[i];
    for (i = 0; i < 8; i++) {
        uint64_t *q = v + 16 * i;
        ROUND(q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15]);
    }
    for (i = 0; i < 8; i++) {
        uint64_t *q = v + 2 * i;
        ROUND(q[0], q[1], q[16], q[17], q[32], q[33], q[48], q[49],
              q[64], q[65], q[80], q[81], q[96], q[97], q[112], q[113]);
    }
    for (i = 0; i < QWORDS; i++)
        next->v[i] = t.v[i] ^ r.v[i];
}

typedef struct argon {
    blk_t   *mem;
    uint32_t lanes, lane_len, seg_len, passes, mblocks;
} argon_t;

typedef struct seg_job {
    argon_t *a;
    uint32_t pass, lane, slice;
} seg_job_t;

static void next_addresses(blk_t *addr, blk_t *input, const blk_t *zero)
{
    input->v[6]++;
    fill_block(zero, input, addr, 0);
    fill_block(zero, addr, addr, 0);
}

static uint32_t index_alpha(const argon_t *a, uint32_t pass, uint32_t slice, uint32_t index,
                            uint32_t pr, int same_lane)
{
    uint32_t area, start = 0;
    uint64_t rel;

    if (pass == 0) {
        if (slice == 0)
            area = index - 1;
        else if (same_lane)
            area = slice * a->seg_len + index - 1;
        else
            area = slice * a->seg_len + (index == 0 ? (uint32_t)-1 : 0);
    } else {
        if (same_lane)
            area = a->lane_len - a->seg_len + index - 1;
        else
            area = a->lane_len - a->seg_len + (index == 0 ? (uint32_t)-1 : 0);
    }
    rel = pr;
    rel = rel * rel >> 32;
    rel = area - 1 - ((uint64_t)area * rel >> 32);
    if (pass != 0)
        start = slice == SLICES - 1 ? 0 : (slice + 1) * a->seg_len;
    return (uint32_t)((start + rel) % a->lane_len);
}

static void fill_segment(argon_t *a, uint32_t pass, uint32_t lane, uint32_t slice)
{
    blk_t addr, input, zero;
    int indep = pass == 0 && slice < SLICES / 2;      /* Argon2id: data-independent first half of pass 0 */
    uint32_t start = 0, i;
    uint64_t cur, prev;

    if (indep) {
        memset(&zero, 0, sizeof(zero));
        memset(&input, 0, sizeof(input));
        input.v[0] = pass;
        input.v[1] = lane;
        input.v[2] = slice;
        input.v[3] = a->mblocks;
        input.v[4] = a->passes;
        input.v[5] = 2;                                 /* Argon2id */
    }
    if (pass == 0 && slice == 0) {
        start = 2;
        if (indep)
            next_addresses(&addr, &input, &zero);
    }
    cur = (uint64_t)lane * a->lane_len + slice * a->seg_len + start;
    prev = cur % a->lane_len == 0 ? cur + a->lane_len - 1 : cur - 1;
    for (i = start; i < a->seg_len; i++, cur++, prev++) {
        uint64_t pr;
        uint32_t ref_lane, ref_index;

        if (cur % a->lane_len == 1)
            prev = cur - 1;
        if (indep) {
            if (i % QWORDS == 0)
                next_addresses(&addr, &input, &zero);
            pr = addr.v[i % QWORDS];
        } else {
            pr = a->mem[prev].v[0];
        }
        ref_lane = (uint32_t)((pr >> 32) % a->lanes);
        if (pass == 0 && slice == 0)
            ref_lane = lane;
        ref_index = index_alpha(a, pass, slice, i, (uint32_t)pr, ref_lane == lane);
        fill_block(&a->mem[prev], &a->mem[(uint64_t)a->lane_len * ref_lane + ref_index], &a->mem[cur], pass != 0);
    }
}

#ifndef UDF_CRYPT_NO_THREADS
static void *seg_thread(void *p)
{
    seg_job_t *j = p;
    fill_segment(j->a, j->pass, j->lane, j->slice);
    return NULL;
}
#endif

static void block_from_bytes(blk_t *b, const uint8_t *p)
{
    int i;
    for (i = 0; i < QWORDS; i++)
        b->v[i] = le64(p + 8 * i);
}

int udf_argon2id(const void *pass, size_t plen, const void *salt, size_t slen, uint32_t time_cost,
                 uint32_t memory_kib, uint32_t lanes, uint8_t *out, size_t outlen)
{
    argon_t a;
    udf_blake2b_t c;
    uint8_t h0[64 + 8], word[4], bytes[1024];
    uint32_t l, p, s;
    blk_t fin;
    int i, in_file = 0;

    if (lanes < 1 || lanes > 64 || time_cost < 1 || memory_kib < 8 * lanes || outlen < 4)
        return -EINVAL;
    a.lanes = lanes;
    a.passes = time_cost;
    a.mblocks = memory_kib / (SLICES * lanes) * (SLICES * lanes);
    a.lane_len = a.mblocks / lanes;
    a.seg_len = a.lane_len / SLICES;
    if ((uint64_t)a.mblocks * sizeof(blk_t) > (size_t)-1)
        return -ENOMEM;             /* more than this machine can address */
    a.mem = malloc((size_t)a.mblocks * sizeof(blk_t));
#ifdef __linux__
    if (!a.mem && (a.mem = mem_file((size_t)a.mblocks * sizeof(blk_t))))
        in_file = 1;
#endif
    if (!a.mem)
        return -ENOMEM;

    udf_blake2b_init(&c, 64);
#define W32(x) do { put_le32(word, (uint32_t)(x)); udf_blake2b_update(&c, word, 4); } while (0)
    W32(lanes); W32(outlen); W32(memory_kib); W32(time_cost); W32(0x13); W32(2);
    W32(plen); udf_blake2b_update(&c, pass, plen);
    W32(slen); udf_blake2b_update(&c, salt, slen);
    W32(0); W32(0);                                     /* no secret, no associated data */
#undef W32
    udf_blake2b_final(&c, h0);

    for (l = 0; l < lanes; l++) {
        put_le32(h0 + 64, 0);
        put_le32(h0 + 68, l);
        hprime(bytes, 1024, h0, 72);
        block_from_bytes(&a.mem[(uint64_t)l * a.lane_len], bytes);
        put_le32(h0 + 64, 1);
        hprime(bytes, 1024, h0, 72);
        block_from_bytes(&a.mem[(uint64_t)l * a.lane_len + 1], bytes);
    }

    for (p = 0; p < time_cost; p++)
        for (s = 0; s < SLICES; s++) {
#ifndef UDF_CRYPT_NO_THREADS
            pthread_t th[64];
            seg_job_t job[64];
            int started[64];
            for (l = 0; l < lanes; l++) {
                job[l].a = &a; job[l].pass = p; job[l].lane = l; job[l].slice = s;
                started[l] = lanes > 1 && pthread_create(&th[l], NULL, seg_thread, &job[l]) == 0;
                if (!started[l])
                    fill_segment(&a, p, l, s);
            }
            for (l = 0; l < lanes; l++)
                if (started[l])
                    pthread_join(th[l], NULL);
#else
            for (l = 0; l < lanes; l++)
                fill_segment(&a, p, l, s);
#endif
        }

    fin = a.mem[a.lane_len - 1];
    for (l = 1; l < lanes; l++)
        for (i = 0; i < QWORDS; i++)
            fin.v[i] ^= a.mem[(uint64_t)l * a.lane_len + a.lane_len - 1].v[i];
    for (i = 0; i < QWORDS; i++)
        put_le64(bytes + 8 * i, fin.v[i]);
    hprime(out, (uint32_t)outlen, bytes, 1024);

#ifdef __linux__
    if (in_file)
        mem_file_free(a.mem, (size_t)a.mblocks * sizeof(blk_t));
    else
#endif
    {
        udf_crypt_wipe(a.mem, (size_t)a.mblocks * sizeof(blk_t));
        free(a.mem);
    }
    (void)in_file;
    udf_crypt_wipe(h0, sizeof(h0));
    udf_crypt_wipe(bytes, sizeof(bytes));
    udf_crypt_wipe(&fin, sizeof(fin));
    return 0;
}
