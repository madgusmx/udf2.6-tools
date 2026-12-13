/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pktwrite: packet writing for rewritable optical discs (see pktwrite.c) */
#ifndef PKTWRITE_H
#define PKTWRITE_H
#include <linux/types.h>

int udf26_pkt_init(void);
void udf26_pkt_exit(void);
/* An encrypted medium (LUKS2): the volume key and where the encrypted area
 * is, as found in userspace from the header (udf26-unlock) */
struct udf26_crypt {
	u8 key[64];
	unsigned int key_size;          /* 32 or 64: AES-128/256-XTS */
	u32 sector_size;                /* encryption unit, 512..2048 */
	u64 data_offset;                /* bytes */
	u64 data_size;                  /* bytes; 0: to the end */
	u64 iv_tweak;
};

/* A packet device on top of the drive at path, if its disc needs one
 * (DVD-RW in restricted overwrite, CD-RW in fixed packets), or, with crypt,
 * a device that decrypts the medium at path (any drive, disk or loop
 * device; packets gathered where the disc writes in units; read-only with
 * ro or on a disc it cannot write): 0 and its device number, or a negative
 * errno (-ENODEV: not a drive, -EMEDIUMTYPE: a disc that does not need
 * packets). */
int udf26_pkt_attach(const char *path, dev_t *devt, const struct udf26_crypt *crypt, bool ro);
/* Remove the device udf26_pkt_attach made; false if devt is not one. */
bool udf26_pkt_detach(dev_t devt);
/* The MMC profile of the disc in an optical drive (sr); -ENOTTY: not one. */
struct block_device;
int udf26_pkt_profile(struct block_device *bdev);
#endif
