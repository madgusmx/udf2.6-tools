/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pkt.c - optical discs on Linux 2.2 and 2.0. For now (step 1 of this port)
 * only what a mount needs to know: a disc in a drive is read through the
 * drive's own driver, read-only, and an encrypted medium is not opened yet.
 * The cache of whole packets over the SCSI layer (as ../linux24/pkt.c does
 * it over CDROM_SEND_PACKET) comes next.
 */
#include "udf26l22.h"
#include <linux/major.h>

int pkt_init(void)
{
	return 0;
}

void pkt_exit(void)
{
}

int pkt_optical(kdev_t dev)
{
	return MAJOR(dev) == SCSI_CDROM_MAJOR;
}

struct pkt *pkt_attach(struct super_block *sb, int write, const struct keyblob *key, kdev_t *dev)
{
	if (key) {
		printk(KERN_ERR "udf26: encrypted media are not opened by the module on Linux 2.2 yet "
		       "(udf26-tools opens them)\n");
		return ERR_PTR(-EOPNOTSUPP);
	}
	if (write)
		printk(KERN_NOTICE "udf26: discs are not written by the module on Linux 2.2 yet; "
		       "mounting read-only (udf26-tools writes them)\n");
	return NULL;
}

int pkt_writable(struct pkt *p) { return 0; }
int pkt_write(struct pkt *p) { return -EROFS; }
u32 pkt_blocks(struct pkt *p) { return 0; }
void pkt_know(struct pkt *p, u32 block) { }
int pkt_flush(struct pkt *p) { return 0; }
int pkt_detach(struct pkt *p) { return 0; }
