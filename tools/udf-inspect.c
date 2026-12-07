/*
 * udf-inspect.c - Print what the volume layer reads from a UDF image/device.
 *
 * Output is key=value lines; the keys shared with udfinfo (udftools) use the
 * same names and formats so tests can compare both tools line by line.
 *
 * Usage: udf-inspect DEVICE|IMAGE
 *
 * Part of the UDF FUSE driver. License: GPL-3.0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "udf_vol.h"

static const char *rev(uint16_t r, char *buf)
{
    snprintf(buf, 8, "%x.%02x", r >> 8, r & 0xFF);
    return buf;
}

static const char *access_name(uint32_t a)
{
    switch (a) {
    case ACCESS_RO: return "readonly";
    case ACCESS_WORM: return "writeonce";
    case ACCESS_REWRITE: return "rewritable";
    case ACCESS_OVERWRITE: return "overwritable";
    default: return "unknown";
    }
}

int main(int argc, char **argv)
{
    /* --rw: open read-write (changing nothing) to report whether the volume
     * layer would accept writes; x-writable then says yes or why not. */
    /* --key-file FILE: an encrypted medium's passphrase (else asked at the terminal) */
    const char *keyfile = NULL;
    if (argc >= 4 && !strcmp(argv[1], "--key-file")) {
        keyfile = argv[2];
        argv += 2;
        argc -= 2;
    }
    bool rw = argc == 3 && !strcmp(argv[1], "--rw");
    if (argc != 2 && !rw) {
        fprintf(stderr, "usage: %s [--key-file FILE] [--rw] DEVICE|IMAGE\n", argv[0]);
        return 2;
    }
    const char *path = argv[argc - 1];
    if (udf_dev_unlock(path, keyfile)) {
        fprintf(stderr, "udf-inspect: %s: %s\n", path, udf_dev_crypt_why());
        return 1;
    }
    if (udf_dev_is_encrypted(path) == 1)
        printf("encrypted=luks2\n");
    udf_vol_options_t opt = { .read_only = !rw };
    udf_vol_t *v;
    int err = udf_vol_open(path, &opt, &v);
    if (err) {
        fprintf(stderr, "udf-inspect: cannot mount %s: %s\n", path, strerror(-err));
        return 1;
    }

    char r1[8], r2[8], r3[8];
    const udf_part_t *pp = &v->parts[v->pmaps[v->phys_pref].part];
    printf("blocksize=%u\n", v->bs);
    printf("blocks=%lu\n", (unsigned long)v->dev.total_blocks);
    printf("usedblocks=%lu\n", (unsigned long)(pp->length - udf_vol_free_blocks(v)));
    printf("freeblocks=%lu\n", (unsigned long)udf_vol_free_blocks(v));
    printf("numfiles=%u\n", v->num_files);
    printf("numdirs=%u\n", v->num_dirs);
    printf("udfrev=%s\n", rev(v->min_read, r1));
    printf("udfwriterev=%s\n", rev(v->min_write, r2));
    printf("integrity=%s\n", v->lvid_open ? "opened" : "closed");
    printf("accesstype=%s\n", access_name(pp->access));
    printf("lvid=%s\n", v->volume_id);

    /* Details not printed by udfinfo */
    printf("x-maxwriterev=%s\n", rev(v->max_write, r3));
    printf("x-domainrev=%s\n", rev(v->domain_rev, r1));
    printf("x-anchor=%lu\n", (unsigned long)v->anchor);
    printf("x-mvds=%u+%u\n", v->mvds_loc, v->mvds_len);
    printf("x-rvds=%u+%u\n", v->rvds_loc, v->rvds_len);
    printf("x-lvid-block=%u\n", v->lvid_loc);
    printf("x-next-unique-id=%lu\n", (unsigned long)v->next_unique_id);
    for (int i = 0; i < v->nparts; i++)
        printf("x-partition%d=number:%u start:%u length:%u access:%s bitmap:%u+%uB\n", i,
               v->parts[i].number, v->parts[i].start, v->parts[i].length,
               access_name(v->parts[i].access), v->parts[i].ubm_lbn, v->parts[i].ubm_bytes);
    static const char *kinds[] = { "?", "physical", "virtual", "sparable", "metadata" };
    for (int i = 0; i < v->npmaps; i++) {
        const udf_pmap_t *pm = &v->pmaps[i];
        printf("x-pmap%d=%s partition:%u", i, kinds[pm->kind], pm->partnum);
        if (pm->kind == PM_METADATA)
            printf(" file:%u mirror:%u bitmap:%u alloc:%u align:%u duplicate:%d size:%lu extents:%u",
                   pm->meta_lbn, pm->mirror_lbn, pm->bitmap_lbn, pm->alloc_unit, pm->align_unit,
                   pm->duplicate, (unsigned long)pm->meta_size, pm->meta.n);
        if (pm->kind == PM_SPARABLE && pm->stable) {
            unsigned used = 0, free_ = 0, bad = 0;
            for (unsigned k = 0; k < pm->nspare; k++) {
                uint32_t o = get32(pm->stable, ST_MAP + 8 * k);
                used += o < ST_AVAILABLE;
                free_ += o == ST_FREE;
                bad += o >= ST_AVAILABLE && o != ST_FREE;
            }
            printf(" packet:%u tables:%u spares:%u relocated:%u free:%u defective:%u",
                   pm->packet, pm->ntables, pm->nspare, used, free_, bad);
            for (unsigned k = 0; k < pm->nspare; k++)
                if (get32(pm->stable, ST_MAP + 8 * k) < ST_AVAILABLE)
                    printf(" %u->%u", get32(pm->stable, ST_MAP + 8 * k), get32(pm->stable, ST_MAP + 8 * k + 4));
        }
        printf("\n");
    }
    if (v->meta_bm.bits)
        printf("x-meta-bitmap=bits:%u free:%u\n", v->meta_bm.nbits, v->meta_bm.nfree);
    printf("x-fsd=%u@%u\n", v->fsd_loc.lbn, v->fsd_loc.pref);
    printf("x-root=%u@%u\n", v->root.lbn, v->root.pref);
    printf("x-writable=%s\n", v->rw ? "yes" : "no");

    udf_vol_close(v);
    return 0;
}
