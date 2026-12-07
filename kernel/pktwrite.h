/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pktwrite: packet writing for rewritable optical discs (see pktwrite.c) */
#ifndef PKTWRITE_H
#define PKTWRITE_H
#include <linux/types.h>

int udf26_pkt_init(void);
void udf26_pkt_exit(void);
/* A packet device on top of the drive at path, if its disc needs one
 * (DVD-RW in restricted overwrite, CD-RW in fixed packets): 0 and its
 * device number, or a negative errno (-ENODEV: not a drive, -EMEDIUMTYPE:
 * a disc that does not need packets). */
int udf26_pkt_attach(const char *path, dev_t *devt);
/* Remove the device udf26_pkt_attach made; false if devt is not one. */
bool udf26_pkt_detach(dev_t devt);
#endif
