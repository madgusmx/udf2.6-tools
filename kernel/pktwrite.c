// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pktwrite - packet writing for rewritable optical discs, part of udf26.ko.
 *
 * A DVD-RW in restricted overwrite or a CD-RW formatted in fixed packets
 * takes writes of whole packets only (16 blocks on DVD, 32 on CD), aligned
 * to the packet; the sr driver passes 2048-byte writes through, which the
 * drive refuses. pktwrite puts a block device on top of the drive that
 * takes writes of any 2048-byte block: it gathers them into whole packets in
 * memory, reads from the disc the blocks of a packet that were not written,
 * and writes each packet in one command, in ascending order. Reads go to the
 * drive (after the packets they touch are written).
 *
 * udf26 uses it by itself: a read-write mount of a drive holding such a disc
 * (mount -t udf26 /dev/sr0 /mnt) puts a packet device on top of the drive,
 * mounts that, and removes it at unmount. By hand, for tests or another
 * file system:
 *
 *   echo /dev/sr0 > /sys/class/pktwrite/add       # -> /dev/pktwrite0
 *   mount -t udf26 /dev/pktwrite0 /mnt
 *   umount /mnt
 *   echo 0 > /sys/class/pktwrite/remove
 *
 * Writes are cached (at most PW_DIRTY_BYTES, written at the latest
 * PW_DIRTY_AGE seconds after the first change); a flush or FUA request, the
 * last close of the device and its removal write everything.
 *
 * Disc preparation (format, write speed) is done in userspace before
 * (mkudf26, udf-drive). DVD+RW, DVD-RAM and BD-RE need none of this (the
 * drive does its own read-modify-write), but pktwrite takes them too.
 *
 * Encrypted media (LUKS2, made by mkudf26 --encrypt or cryptsetup): with
 * the volume key that udf26-unlock found in userspace (passed to the mount
 * in a logon key), the device shows the encrypted area decrypted, with
 * aes-xts-plain64 from the kernel's crypto API, the same IVs as dm-crypt.
 * Packets hold encrypted data: what is written, filled in and verified is
 * what is on the disc. For that it also goes on DVD+RW and BD-RE (whole ECC
 * blocks), on disks and loop devices (no packets to speak of), and
 * read-only on discs it cannot write.
 *
 * Written for the udf26 project; the MMC behaviour follows the MMC-6
 * specification. Linux 3.2 or later (udf26_compat.h).
 */
#include <linux/module.h>
#include <linux/version.h>
#include <linux/blkdev.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 16, 0)
#include <linux/blk-mq.h>
#endif
#include <linux/bio.h>
#include <linux/kthread.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/highmem.h>
#include <linux/workqueue.h>
#include <linux/major.h>
#include <linux/wait.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/mm.h>
#else
#include <linux/sched.h>
#endif
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_device.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 18, 0) && LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <scsi/scsi_request.h>
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
#include <crypto/skcipher.h>
#else
#include <linux/crypto.h>
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 9)
#include <linux/scatterlist.h>
#else
#include <asm/scatterlist.h>
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 8, 0)
#include <linux/bvec.h>
#endif
#include <linux/delay.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif
#include "udf26_compat.h"
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 16)
#include <linux/mutex.h>
#endif

/* 4.20: ciphers that never finish later have a type of their own; before,
 * one is asked for with the mask */
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 24)
/*
 * No XTS there: made here of the AES of the kernel, block by block.
 */
#define U26_OWN_XTS
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 19)
#define u26_aes crypto_tfm
#define u26_aes_alloc() (crypto_alloc_tfm("aes", 0) ?: (struct crypto_tfm *)ERR_PTR(-ENOENT))
#define u26_aes_free(t) crypto_free_tfm(t)
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 18)
#define u26_aes_ctx(t) ((void *)&(t)[1])        /* (what the algorithm keeps, after the tfm) */
#else
#define u26_aes_ctx(t) (t)
#endif
#define u26_aes_enc(t, d, s) (t)->__crt_alg->cra_cipher.cia_encrypt(u26_aes_ctx(t), d, s)
#define u26_aes_dec(t, d, s) (t)->__crt_alg->cra_cipher.cia_decrypt(u26_aes_ctx(t), d, s)
#else
#define u26_aes crypto_cipher
#define u26_aes_alloc() crypto_alloc_cipher("aes", 0, CRYPTO_ALG_ASYNC)
#define u26_aes_free(t) crypto_free_cipher(t)
#define u26_aes_enc(t, d, s) crypto_cipher_encrypt_one(t, d, s)
#define u26_aes_dec(t, d, s) crypto_cipher_decrypt_one(t, d, s)
#endif
struct crypto_sync_skcipher { struct u26_aes *data, *tweak; };
static void crypto_free_sync_skcipher(struct crypto_sync_skcipher *x)
{
	if (!IS_ERR(x->data))
		u26_aes_free(x->data);
	if (!IS_ERR(x->tweak))
		u26_aes_free(x->tweak);
	kfree(x);
}
static struct crypto_sync_skcipher *crypto_alloc_sync_skcipher(const char *name, u32 type, u32 mask)
{
	struct crypto_sync_skcipher *x = kmalloc(sizeof(*x), GFP_KERNEL);
	int err;

	if (!x)
		return ERR_PTR(-ENOMEM);
	x->data = u26_aes_alloc();
	x->tweak = u26_aes_alloc();
	err = IS_ERR(x->data) ? PTR_ERR(x->data) : IS_ERR(x->tweak) ? PTR_ERR(x->tweak) : 0;
	if (err) {
		crypto_free_sync_skcipher(x);
		return ERR_PTR(err);
	}
	return x;
}
static int crypto_sync_skcipher_setkey(struct crypto_sync_skcipher *x, const u8 *key, unsigned int len)
{
	return crypto_cipher_setkey(x->data, key, len / 2) ?: crypto_cipher_setkey(x->tweak, key + len / 2, len / 2);
}
static void u26_xts(struct crypto_sync_skcipher *x, bool enc, u8 *p, unsigned int len, const u8 *iv)
{
	__le64 t[2] __attribute__((aligned(16))), b[2] __attribute__((aligned(16)));
	u64 lo, hi;

	u26_aes_enc(x->tweak, (u8 *)t, iv);
	for (; len; len -= 16, p += 16) {
		memcpy(b, p, 16);
		b[0] ^= t[0];
		b[1] ^= t[1];
		if (enc)
			u26_aes_enc(x->data, (u8 *)b, (u8 *)b);
		else
			u26_aes_dec(x->data, (u8 *)b, (u8 *)b);
		b[0] ^= t[0];
		b[1] ^= t[1];
		memcpy(p, b, 16);
		lo = le64_to_cpu(t[0]);         /* the next tweak: twice this one, in GF(2^128) */
		hi = le64_to_cpu(t[1]);
		t[0] = cpu_to_le64(lo << 1 ^ (hi >> 63 ? 0x87 : 0));
		t[1] = cpu_to_le64(hi << 1 | lo >> 63);
	}
	memzero_explicit(b, sizeof(b));
	memzero_explicit(t, sizeof(t));
}
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 3, 0)
/* up to 4.2 those are the blkciphers, without a request */
#define crypto_sync_skcipher crypto_blkcipher
#define crypto_alloc_sync_skcipher(name, type, mask) crypto_alloc_blkcipher(name, type, (mask) | CRYPTO_ALG_ASYNC)
#define crypto_free_sync_skcipher(t) crypto_free_blkcipher(t)
#define crypto_sync_skcipher_setkey(t, key, len) crypto_blkcipher_setkey(t, key, len)
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 20, 0)
#define crypto_sync_skcipher crypto_skcipher
#define crypto_alloc_sync_skcipher(name, type, mask) crypto_alloc_skcipher(name, type, (mask) | CRYPTO_ALG_ASYNC)
#define crypto_free_sync_skcipher(t) crypto_free_skcipher(t)
#define crypto_sync_skcipher_setkey(t, key, len) crypto_skcipher_setkey(t, key, len)
#define skcipher_request_set_sync_tfm(req, t) skcipher_request_set_tfm(req, t)
#define SYNC_SKCIPHER_REQUEST_ON_STACK(req, t) SKCIPHER_REQUEST_ON_STACK(req, t)
#endif
/* 5.10, and later ones of the stable series */
#ifndef U26_HAVE_SYSFS_EMIT
static __printf(3, 4) int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
	va_list args;
	int len;

	if (at < 0 || at >= PAGE_SIZE)
		return 0;
	va_start(args, fmt);
	len = vscnprintf(buf + at, PAGE_SIZE - at, fmt, args);
	va_end(args);
	return len;
}
#define sysfs_emit(buf, fmt, ...) sysfs_emit_at(buf, 0, fmt, ## __VA_ARGS__)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 26)
static inline u16 get_unaligned_le16(const void *p) { return le16_to_cpu(get_unaligned((const __le16 *)p)); }
static inline u32 get_unaligned_le32(const void *p) { return le32_to_cpu(get_unaligned((const __le32 *)p)); }
#endif
#include "udf26_port.h"
#include "pktwrite.h"

#define PW_MAX_DEVS     8
#define PW_BS           2048
#define PW_MAX_PACKET   64                      /* blocks */
#define PW_DIRTY_BYTES  (4u << 20)
#define PW_DIRTY_AGE    5                       /* seconds */
#define PW_READ_BLOCKS  60                      /* largest read sent on: 120 KB, all that some USB bridges take */
#define PW_READ_PIECE   16                      /* and of one that failed */

static u26_param_bool pkt_verify = true;
module_param(pkt_verify, bool, 0644);
MODULE_PARM_DESC(pkt_verify, "read written packets back from the disc and compare (default: yes)");
static unsigned int pkt_wait_medium = 3600;
module_param(pkt_wait_medium, uint, 0644);
MODULE_PARM_DESC(pkt_wait_medium, "seconds writes wait for a disc taken out or a drive unplugged (0: no limit; default 3600)");
#define PW_WAIT_READ    120                     /* seconds a read waits for the disc */
#define PW_WAIT_STOP    300                     /* ... and an unmount */
#define PW_MIN_TRIES    6                       /* looks before giving up, however long it took */

struct pw_packet {
	struct rb_node node;
	struct list_head written;               /* waiting to be verified */
	u64 lba;                                /* first block of the packet */
	u64 valid;                              /* blocks holding new data (bit per block) */
	struct page *pages[PW_MAX_PACKET * PW_BS / PAGE_SIZE];
};

struct pw_dev {
	int index;
	bool automatic;                         /* made by a udf26 mount, removed at its unmount */
	bool detaching;                         /* its unmount is done: remove once nobody holds it */
	struct gendisk *disk;
	u26_lower_t lower_file;
	blk_mode_t lower_mode;      /* what it was opened with (closed with it before 6.9) */
	struct block_device *lower;
	char lower_name[BDEVNAME_SIZE];
	u16 profile;
	unsigned int packet;                    /* blocks per packet */
	unsigned int offset;                    /* packets start at blocks = offset (mod packet) */
	unsigned int npages;                    /* pages per packet */
	unsigned int max_dirty;                 /* packets */

	spinlock_t qlock;
	struct bio_list queue;
	wait_queue_head_t wq;
	struct task_struct *thread;

	struct mutex lock;                      /* the dirty packets and everything below */
	struct rb_root dirty;
	unsigned int ndirty;
	unsigned long first_dirty;              /* jiffies */
	bool need_sync;                         /* packets written since the drive's cache was flushed */
	int error;                              /* a packet write failed: reported at the next flush */
	struct page *scratch[PW_MAX_PACKET * PW_BS / PAGE_SIZE];
	u8 *vbuf;                               /* one packet, read back to verify */
	bool no_verify;                         /* the drive refuses reads with FUA */
	bool by_command;                        /* the kernel drops writes to this drive: sent as commands */
	u8 sbuf[SCSI_SENSE_BUFFERSIZE];         /* where an old kernel leaves the sense data */
	u8 sense[3];                            /* of the last failed MMC command */

	u64 packets_written, blocks_gathered, rmw_reads;
	u64 packets_verified, rewrites;

	/* A DVD-RW formatted quickly: only its start is formatted, the rest as
	 * it is written, in order (see pw_probe_order) */
	bool in_order;
	bool open;                              /* its session: can grow at seq_end now */
	bool reopened;                          /* here: closed again at the unmount */
	u64 seq_end;                            /* blocks from here on were never written: zeros */
	u64 seq_total;                          /* as far as it can grow */

	bool ro;                                /* reads only */
	bool plain;                             /* not an optical drive: no MMC commands */
	struct crypto_sync_skcipher *tfm;       /* encrypted medium; NULL: plain */
	u64 coff;                               /* blocks before the encrypted area */
	u32 cunit;                              /* encryption unit, bytes */
	u64 ctweak;
	u8 *cbuf;                               /* one read, decrypted here */

	/* The disc taken out or the drive unplugged: the drive is released and
	 * the same disc, known by its primary volume descriptor, is waited for
	 * at the same path or in any optical drive; then work goes on. */
	char path[64];
	unsigned int want_packet;
	u8 *ident;                              /* the volume's primary volume descriptor (decrypted) */
	u64 ident_lba;                          /* where it is on the medium */
	bool failed;                            /* the disc did not come back: everything fails */
	bool stopping;                          /* unmounting: wait at most PW_WAIT_STOP */
	struct bio_list retry;                  /* reads that failed, to try again here */
	atomic_t reads;                         /* reads in flight on the drive below */
	wait_queue_head_t rwait;
	u64 absences, comebacks;
	u64 blocks_read;                        /* asked of this device (udf26top) */
};

static int pw_major;
static DEFINE_MUTEX(pw_ctl);
static struct pw_dev *pw_devs[PW_MAX_DEVS];
/* 4.18: a bio_set is not always on its own memory */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 18, 0)
static struct bio_set pw_bs_mem;
#define pw_bs (&pw_bs_mem)
static int pw_bs_init(void) { return bioset_init(pw_bs, BIO_POOL_SIZE, 0, 0); }
static void pw_bs_exit(void) { bioset_exit(pw_bs); }
#elif defined(U26_OLD_BIO)
#define pw_bs NULL                              /* (bio_clone has its own) */
static int pw_bs_init(void) { return 0; }
static void pw_bs_exit(void) { }
#else
static struct bio_set *pw_bs;
static int pw_bs_init(void)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 13, 0)
	pw_bs = bioset_create(BIO_POOL_SIZE, 0, 0);
#else
	pw_bs = bioset_create(BIO_POOL_SIZE, 0);
#endif
	return pw_bs ? 0 : -ENOMEM;
}
static void pw_bs_exit(void) { bioset_free(pw_bs); }
#endif

/* ---------- MMC commands to the drive below ---------- */

/* A request with a SCSI command, sent once; its result and sense data. Up to
 * 4.10 the command is in the request (and the sense data where it says:
 * sbuf), up to 5.17 in a struct scsi_request, then in the scsi_cmnd. */
static struct request *u26_scsi_request(struct request_queue *q, bool out, const u8 *cdb, unsigned int len, u8 *sbuf)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
	struct request *rq = blk_get_request(q, out ? WRITE : READ, U26_GFP_NOIO);

	if (!rq)                                /* up to 3.18 */
		return ERR_PTR(-ENODEV);
	if (!IS_ERR(rq)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 16, 0)
		blk_rq_set_block_pc(rq);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 19)
		rq->cmd_type = REQ_TYPE_BLOCK_PC;
#else
		rq->flags |= REQ_BLOCK_PC;
#endif
#endif
		memcpy(rq->cmd, cdb, len);
		rq->cmd_len = len;
#ifndef U26_OLD_REQUEST
		rq->retries = 1;
#endif
		rq->sense = sbuf;
	}
	return rq;
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	struct request *rq = scsi_alloc_request(q, out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN, 0);

	if (!IS_ERR(rq)) {
		struct scsi_cmnd *sc = blk_mq_rq_to_pdu(rq);

		memcpy(sc->cmnd, cdb, len);
		sc->cmd_len = len;
		sc->allowed = 1;
	}
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 16, 0)
	struct request *rq = scsi_alloc_request(q, out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN, 0);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
	struct request *rq = blk_get_request(q, out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN, 0);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(4, 18, 0)
	struct request *rq = blk_get_request(q, out ? REQ_OP_SCSI_OUT : REQ_OP_SCSI_IN, 0);
#else
	struct request *rq = blk_get_request(q, out ? REQ_OP_SCSI_OUT : REQ_OP_SCSI_IN, GFP_KERNEL);
#endif

	if (!IS_ERR(rq)) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 13, 0)
		scsi_req_init(rq);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
		scsi_req_init(scsi_req(rq));
#endif
		memcpy(scsi_req(rq)->cmd, cdb, len);
		scsi_req(rq)->cmd_len = len;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 12, 0)
		scsi_req(rq)->retries = 1;
#else
		rq->retries = 1;
#endif
	}
#endif
	return rq;
#endif
}

static void u26_scsi_free(struct request *rq)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
	blk_mq_free_request(rq);
#else
	blk_put_request(rq);                    /* the queue may not be a multi-queue one */
#endif
}

static int u26_scsi_execute(struct request *rq, const u8 **sense)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 17, 0)
	blk_execute_rq(rq, false);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	blk_execute_rq(NULL, rq, 0);
#elif defined(U26_OLD_REQUEST)
	blk_execute_rq(rq->q, rq->rq_disk, rq);
#else
	blk_execute_rq(rq->q, NULL, rq, 0);
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	*sense = ((struct scsi_cmnd *)blk_mq_rq_to_pdu(rq))->sense_buffer;
	return ((struct scsi_cmnd *)blk_mq_rq_to_pdu(rq))->result;
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
	*sense = rq->sense;
	return rq->errors;
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 12, 0)
	*sense = scsi_req(rq)->sense;
	return rq->errors;
#else
	*sense = scsi_req(rq)->sense;
	return scsi_req(rq)->result;
#endif
}

static int pw_mmc_t(struct pw_dev *pw, const u8 *cdb, unsigned int cdb_len, bool out,
		    void *buf, unsigned int len, unsigned int timeout)
{
	struct request_queue *q;
	struct request *rq;
	const u8 *s;
	int err = 0, result;

	if (!pw->lower)
		return -ENODEV;                 /* released: the disc is gone */
	q = bdev_get_queue(pw->lower);
	rq = u26_scsi_request(q, out, cdb, cdb_len, pw->sbuf);
	if (IS_ERR(rq))
		return PTR_ERR(rq);
	rq->timeout = timeout;
#ifdef U26_OLD_REQUEST
	rq->rq_disk = pw->lower->bd_disk;       /* (its driver prepares the command) */
#endif
	if (len)
		err = u26_rq_map_kern(rq, buf, len, U26_GFP_NOIO);
	if (!err) {
		result = u26_scsi_execute(rq, &s);
		memset(pw->sense, 0, sizeof(pw->sense));
		if (result) {
			pw->sense[0] = s[2] & 0x0f;
			pw->sense[1] = s[12];
			pw->sense[2] = s[13];
			pr_debug("pktwrite: command %02x: result %x sense %x/%02x/%02x\n",
				 cdb[0], result, s[2] & 0x0f, s[12], s[13]);
			err = -EIO;
		}
	}
	u26_scsi_free(rq);
	return err;
}

static int pw_mmc(struct pw_dev *pw, const u8 *cdb, unsigned int cdb_len, bool out,
		  void *buf, unsigned int len)
{
	return pw_mmc_t(pw, cdb, cdb_len, out, buf, len, 30 * HZ);
}

/* The same, for reads and writes sent as commands: a drive with its buffer
 * full, or still writing, says "in progress" (2/04/07, 2/04/08) and is asked
 * again, as the sr driver does */
static int pw_mmc_rw(struct pw_dev *pw, const u8 *cdb, unsigned int cdb_len, bool out, void *buf, unsigned int len)
{
	unsigned long end = jiffies + 300 * HZ;
	int err;

	for (;;) {
		err = pw_mmc_t(pw, cdb, cdb_len, out, buf, len, 60 * HZ);
		if (!err || pw->sense[0] != 2 || pw->sense[1] != 0x04 ||
		    (pw->sense[2] != 0x07 && pw->sense[2] != 0x08) || time_after(jiffies, end))
			return err;
		msleep(50);
	}
}

static u32 be32_at(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

/* CD: incremental recording in fixed packets, or the drive will not take
 * packet writes (DVD and BD need no write parameters) */
static int pw_cd_fixed_packets(struct pw_dev *pw, u8 *buf)
{
	u8 sense[10] = { 0x5A, 0x08, 0x05, 0, 0, 0, 0, 0, 72, 0 };   /* MODE SENSE(10), DBD, page 05h */
	u8 sel[10] = { 0x55, 0x10, 0, 0, 0, 0, 0, 0, 0, 0 };          /* MODE SELECT(10), PF */
	unsigned int bd, plen;
	u8 *p;
	int err;

	memset(buf, 0, 72);
	err = pw_mmc(pw, sense, sizeof(sense), false, buf, 72);
	if (err)
		return err;
	bd = buf[6] << 8 | buf[7];
	p = buf + 8 + bd;
	if (8 + bd + 16 > 72 || (p[0] & 0x3f) != 0x05)
		return -EIO;
	plen = 2 + p[1];
	if (8 + bd + plen > 72)
		return -EIO;
	p[0] &= 0x7f;                           /* PS: reserved in MODE SELECT */
	p[2] = (p[2] & 0x80) | 0x40;            /* BUFE, incremental */
	p[3] = 0xc0 | 0x20 | 5;                 /* multi-session, fixed packets, data track */
	p[4] = 8;                               /* Mode 1, 2048 bytes */
	p[5] = 0;
	p[8] = 0;
	p[10] = pw->packet >> 24; p[11] = pw->packet >> 16;
	p[12] = pw->packet >> 8;  p[13] = pw->packet;
	memmove(buf + 8, p, plen);
	memset(buf, 0, 8);
	sel[7] = (8 + plen) >> 8;
	sel[8] = 8 + plen;
	return pw_mmc(pw, sel, sizeof(sel), true, buf, 8 + plen);
}

/*
 * The optical drives: those of the SCSI layer (srN: SATA, USB and, since 2007
 * or so, IDE too) and, before Linux 5.14, those of the old IDE layer (hdX, by
 * ide-cd), whose numbers they share with the hard disks on those cables.
 * Both take the same commands the same way.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 14, 0)
#define PW_IDE
#define PW_IDE_UNITS 20                 /* ten cables, two drives in each */
static const u8 pw_ide_majors[PW_IDE_UNITS / 2] = {
	IDE0_MAJOR, IDE1_MAJOR, IDE2_MAJOR, IDE3_MAJOR, IDE4_MAJOR,
	IDE5_MAJOR, IDE6_MAJOR, IDE7_MAJOR, IDE8_MAJOR, IDE9_MAJOR
};
#else
#define PW_IDE_UNITS 0
#endif

/* the number may be an optical drive's: pw_optical() says, once open */
static bool pw_optical_number(dev_t d)
{
#ifdef PW_IDE
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pw_ide_majors); i++)
		if (MAJOR(d) == pw_ide_majors[i])
			return MINOR(d) % 64 == 0;      /* (not a partition) */
#endif
	return MAJOR(d) == SCSI_CDROM_MAJOR;
}

static bool pw_optical(struct block_device *bdev)
{
	if (MAJOR(bdev->bd_dev) == SCSI_CDROM_MAJOR)
		return true;
#ifdef PW_IDE
	return pw_optical_number(bdev->bd_dev) && (bdev->bd_disk->flags & GENHD_FL_CD);
#else
	return false;
#endif
}

/* every place an optical drive can be in: srN, then hdX */
#define PW_DRIVES (32 + PW_IDE_UNITS)
static dev_t pw_drive_number(int i)
{
#ifdef PW_IDE
	if (i >= 32)
		return MKDEV(pw_ide_majors[(i - 32) / 2], (i - 32) % 2 * 64);
#endif
	return MKDEV(SCSI_CDROM_MAJOR, i);
}

int udf26_pkt_profile(struct block_device *bdev)
{
	u8 cfg[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };            /* GET CONFIGURATION */
	struct pw_dev *pw;                      /* only for the drive to ask */
	u8 *buf;
	int r;

	if (!pw_optical(bdev))
		return -ENOTTY;
	pw = kzalloc(sizeof(*pw), GFP_KERNEL);
	buf = kzalloc(8, GFP_KERNEL);
	r = -ENOMEM;
	if (pw && buf) {
		pw->lower = bdev;
		r = pw_mmc(pw, cfg, sizeof(cfg), false, buf, 8);
		if (!r)
			r = buf[6] << 8 | buf[7];
	}
	kfree(buf);
	kfree(pw);
	return r;
}

#ifdef U26_OWN_THREADS
/* What this file uses of kthread.h, on kernel_thread(). A thread leaves only
 * when it is told to stop */
struct u26_thread {
	struct list_head list;
	struct task_struct *task;
	int (*fn)(void *data);
	void *data;
	int stop;
	char name[16];
	struct completion started, done;
};
static LIST_HEAD(u26_threads);
static spinlock_t u26_threads_lock = SPIN_LOCK_UNLOCKED;

static struct u26_thread *u26_thread_of(struct task_struct *task)
{
	struct u26_thread *t;

	list_for_each_entry(t, &u26_threads, list)
		if (t->task == task)
			return t;
	return NULL;
}

static int u26_thread_main(void *data)
{
	struct u26_thread *t = data;

	daemonize("%s", t->name);
	spin_lock(&u26_threads_lock);
	t->task = current;
	list_add(&t->list, &u26_threads);
	spin_unlock(&u26_threads_lock);
	complete(&t->started);
	t->fn(t->data);
	spin_lock(&u26_threads_lock);           /* (who stops it has done with it) */
	list_del(&t->list);
	spin_unlock(&u26_threads_lock);
	complete_and_exit(&t->done, 0);
	return 0;
}

static struct task_struct *u26_thread_run(int (*fn)(void *data), void *data, const char *name, int n)
{
	struct u26_thread *t = kzalloc(sizeof(*t), GFP_KERNEL);
	int pid;

	if (!t)
		return ERR_PTR(-ENOMEM);
	t->fn = fn;
	t->data = data;
	snprintf(t->name, sizeof(t->name), name, n);
	init_completion(&t->started);
	init_completion(&t->done);
	pid = kernel_thread(u26_thread_main, t, CLONE_FS | CLONE_FILES | CLONE_SIGHAND);
	if (pid < 0) {
		kfree(t);
		return ERR_PTR(pid);
	}
	wait_for_completion(&t->started);
	return t->task;
}

static int u26_thread_should_stop(void)
{
	struct u26_thread *t;
	int stop;

	spin_lock(&u26_threads_lock);
	t = u26_thread_of(current);
	stop = t && t->stop;
	spin_unlock(&u26_threads_lock);
	return stop;
}

static void u26_thread_stop(struct task_struct *task)
{
	struct u26_thread *t;

	spin_lock(&u26_threads_lock);
	t = u26_thread_of(task);
	if (t) {
		t->stop = 1;
		wake_up_process(task);
	}
	spin_unlock(&u26_threads_lock);
	if (t) {
		wait_for_completion(&t->done);
		kfree(t);
	}
}
#undef kthread_run
#define kthread_run(fn, data, name, n) u26_thread_run(fn, data, name, n)
#define kthread_should_stop() u26_thread_should_stop()
#define kthread_stop(task) u26_thread_stop(task)
#endif

static bool pw_gone(struct pw_dev *pw);
static int pw_sync_lower(struct pw_dev *pw);

/* TEST UNIT READY until a long command that went on by itself is done */
static int pw_wait_ready(struct pw_dev *pw, unsigned int seconds)
{
	static const u8 tur[6] = { 0, 0, 0, 0, 0, 0 };
	unsigned long end = jiffies + seconds * HZ, nodisc = 0;
	const u8 *s = pw->sense;

	for (;;) {
		if (!pw_mmc_t(pw, tur, sizeof(tur), false, NULL, 0, 10 * HZ))
			return 0;
		/* some drives say "no medium" or "medium changed" while they work */
		if (s[0] == 2 && s[1] == 0x3a) {
			if (!nodisc)
				nodisc = jiffies + 180 * HZ;
			else if (time_after(jiffies, nodisc))
				return -ENOMEDIUM;
		} else if (s[0] == 2 && s[1] == 0x04) {
			nodisc = 0;
		} else if (!(s[0] == 6 && (s[1] == 0x28 || s[1] == 0x29))) {
			return -EIO;
		}
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		msleep(500);
	}
}

/*
 * A DVD-RW in restricted overwrite that was formatted quickly (as mkudf26
 * does) has only its start formatted. While its session is open it can be
 * rewritten below the next writable address and extended from there on, and
 * the drive reports a capacity of nothing, so it is read and written by
 * command. Closed, it reads everywhere, as far as it was written; a "quick
 * grow" opens it again: done at the first write past that end, and undone at
 * the unmount. Fully formatted discs need none of this.
 */
static void pw_probe_order(struct pw_dev *pw, bool automatic)
{
	static const u8 rdi[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
	static const u8 rti[10] = { 0x52, 0x01, 0, 0, 0, 1, 0, 0, 36, 0 };
	static const u8 rcap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	static const u8 rfc[10] = { 0x23, 0, 0, 0, 0, 0, 0, 0, 252, 0 };
	u8 *b = kzalloc(256, U26_GFP_NOIO);
	bool complete, grow = false;
	u32 start, next, size, cap = 0, full = 0;
	unsigned int i;

	pw->in_order = pw->open = false;
	if (!b)
		return;
	if (pw_mmc(pw, rdi, sizeof(rdi), false, b, 34))
		goto out;
	complete = (b[2] & 3) == 2;
	memset(b, 0, 36);
	if (pw_mmc(pw, rti, sizeof(rti), false, b, 36))
		goto out;
	start = be32_at(b + 8);
	next = be32_at(b + 12);
	size = be32_at(b + 24);
	if (!complete) {
		if ((b[7] & 1) && next < start + size) {
			pw->seq_end = next;
			pw->seq_total = start + size;
			pw->in_order = pw->open = true;
		}
		goto out;
	}
	if (!automatic || pw->ro)
		goto out;
	memset(b, 0, 8);
	if (!pw_mmc(pw, rcap, sizeof(rcap), false, b, 8) && be32_at(b))
		cap = be32_at(b) + 1;
	memset(b, 0, 252);
	if (!cap || pw_mmc(pw, rfc, sizeof(rfc), false, b, 252))
		goto out;
	for (i = 12; i + 8 <= 4u + b[3] && i + 8 <= 252; i += 8) {
		if (b[i + 4] >> 2 == 0x13)
			grow = true;
		else if (b[i + 4] >> 2 == 0x10 && be32_at(b + i) > full)
			full = be32_at(b + i);
	}
	if (grow && cap < full) {
		pw->seq_end = cap;
		pw->seq_total = full;
		pw->in_order = true;
	}
out:
	kfree(b);
	if (pw->in_order)
		pw->by_command = true;
}

/* The session of a closed disc opened again (quick grow), to write past its end */
static int pw_order_reopen(struct pw_dev *pw)
{
	static const u8 fmt[6] = { 0x04, 0x11, 0, 0, 0, 0 };
	u8 *par = kzalloc(12, U26_GFP_NOIO);
	u64 total = pw->seq_total;
	int err;

	if (!par)
		return -ENOMEM;
	par[1] = 0x02;                          /* Immed */
	par[3] = 8;
	par[8] = 0x13 << 2;
	par[11] = 16;
	/* the drive done with what it was given: it formats nothing while it writes */
	err = pw_sync_lower(pw);
	if (!err)
		err = pw_wait_ready(pw, 300);
	if (!err)
		err = pw_mmc_rw(pw, fmt, sizeof(fmt), true, par, 12);
	kfree(par);
	if (!err)
		err = pw_wait_ready(pw, 600);
	if (!err) {
		pw_probe_order(pw, false);
		if (!pw->open)
			err = -EIO;
	}
	if (err) {
		pr_err("pktwrite: %s: the closed DVD-RW could not be opened to write past its end (sense %x/%02x/%02x)\n",
		       pw->lower_name, pw->sense[0], pw->sense[1], pw->sense[2]);
		pw->in_order = true;            /* as it was */
		pw->open = false;
		pw->seq_total = total;
		return err;
	}
	pw->reopened = true;
	pr_info("pktwrite: %s: closed DVD-RW opened to grow past block %llu; it is closed again at the unmount\n",
		pw->lower_name, pw->seq_end);
	return 0;
}

/* ... and closed, which takes the drive a minute or so */
static void pw_order_close(struct pw_dev *pw)
{
	static const u8 close[10] = { 0x5b, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0 };

	if (!pw->reopened || !pw->open || !pw->lower || pw->failed)
		return;
	if (pw_sync_lower(pw) || pw_wait_ready(pw, 300) || pw_mmc_rw(pw, close, sizeof(close), false, NULL, 0) ||
	    pw_wait_ready(pw, 3600)) {
		pr_warn("pktwrite: %s: the session of the DVD-RW could not be closed (sense %x/%02x/%02x): udf26 reads it, other systems may not (udf-drive --close)\n",
			pw->lower_name, pw->sense[0], pw->sense[1], pw->sense[2]);
		return;
	}
	pw->open = pw->reopened = false;
}

/* Blocks of a disc written in order, by command; those never written are zeros */
static int pw_order_read(struct pw_dev *pw, u64 lba, u8 *buf, unsigned int n)
{
	unsigned int have = lba >= pw->seq_end ? 0 : min_t(u64, n, pw->seq_end - lba), at, k, most = 32;

	memset(buf + have * PW_BS, 0, (n - have) * PW_BS);
	for (at = 0; at < have; at += k) {
		u32 a = lba + at;
		u8 cdb[10] = { 0x28, 0, a >> 24, a >> 16, a >> 8, a, 0, 0, 0, 0 };

		k = min(have - at, most);
		cdb[8] = k;
		if (pw_mmc_rw(pw, cdb, sizeof(cdb), false, buf + at * PW_BS, k * PW_BS)) {
			if (most == 1 || pw_gone(pw))
				return -EIO;
			most = most > PW_READ_PIECE ? PW_READ_PIECE : 1;
			k = 0;
		}
	}
	return 0;
}

/* Before a packet is written at LBA: the disc open, and written up to there */
static int pw_order_fill(struct pw_dev *pw, u64 lba)
{
	int err = 0;

	if (lba + pw->packet <= pw->seq_end)
		return 0;
	if (!pw->open && (err = pw_order_reopen(pw)))
		return err;
	if (lba > pw->seq_end)
		memset(pw->vbuf, 0, pw->packet * PW_BS);
	while (!err && pw->seq_end < lba) {
		unsigned int n = min_t(u64, lba - pw->seq_end, pw->packet -
				       (unsigned int)u26_mod(pw->seq_end - pw->offset, pw->packet));
		u32 a = pw->seq_end;
		u8 cdb[10] = { 0x2a, 0, a >> 24, a >> 16, a >> 8, a, 0, 0, n, 0 };

		err = pw_mmc_rw(pw, cdb, sizeof(cdb), true, pw->vbuf, n * PW_BS);
		if (!err)
			pw->seq_end += n;
	}
	return err;
}

/* What is in the drive: profile, packet size, alignment */
static bool pw_write_once(u16 p);
static void pw_wo_size(struct pw_dev *pw, u8 *b);

static int pw_probe_medium(struct pw_dev *pw, unsigned int want_packet, bool automatic, bool crypt)
{
	u8 cfg[10] = { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 };            /* GET CONFIGURATION */
	u8 rti[10] = { 0x52, 0x01, 0, 0, 0, 1, 0, 0, 36, 0 };        /* READ TRACK INFORMATION, track 1 */
	u8 *buf = kzalloc(72, GFP_KERNEL);
	u32 start = 0, fixed = 0;
	bool fp = false;
	int err;

	if (!buf)
		return -ENOMEM;
	err = pw_mmc(pw, cfg, sizeof(cfg), false, buf, 8);
	if (err)
		goto out;
	pw->profile = buf[6] << 8 | buf[7];
	memset(buf, 0, 36);
	if (pw_mmc(pw, rti, sizeof(rti), false, buf, 36) == 0) {
		fp = (buf[6] & 0x30) == 0x30;   /* packet, fixed */
		start = be32_at(buf + 8);
		fixed = be32_at(buf + 20);
	}

#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 12)
	/* sr of Linux 2.6.8 to 2.6.11 refuses writes to a DVD-RAM (each refused
	 * one leaves "end_request: I/O error" in the log): by command from the start */
	if (pw->profile == 0x12)
		pw->by_command = true;
#endif
	if (pw->profile == 0x13)
		pw_probe_order(pw, automatic);

	err = -EMEDIUMTYPE;
	if (!crypt && pw_write_once(pw->profile)) {
		pw->ro = true;                  /* (udf26fs writes them) */
		pw_wo_size(pw, buf);           /* past what the drive and the kernel say */
		pw->packet = 16;
		err = 0;
		goto out;
	}
	if (pw->ro && !crypt && !pw->in_order)
		goto out;                       /* the kernel reads it by itself */
	/* every rewritable disc: also those the drive writes in place (DVD+RW,
	 * DVD-RAM, BD-RE), so that writes are gathered, verified and kept until
	 * the disc has them, and a disc taken out is waited for */
	if (automatic && !crypt && pw->profile != 0x13 && pw->profile != 0x0a && pw->profile != 0x12 &&
	    pw->profile != 0x1a && pw->profile != 0x2a && pw->profile != 0x43)
		goto out;                       /* not rewritable */
	if (pw->ro && crypt) {
		pw->packet = 16;                /* reads only: packets do not matter */
		err = 0;
		goto out;
	}
	switch (pw->profile) {
	case 0x13:                              /* DVD-RW, restricted overwrite */
		pw->packet = fp && fixed ? fixed : 16;
		break;
	case 0x0a:                              /* CD-RW: formatted in fixed packets only */
		if (!fp || !fixed) {
			pr_err("pktwrite: %s: the CD-RW is not formatted in fixed packets (udf-drive --format)\n",
			       pw->lower_name);
			goto out;
		}
		pw->packet = fixed;
		break;
	case 0x12: case 0x1a: case 0x2a:        /* DVD-RAM, DVD+RW, DVD+RW DL */
		pw->packet = 16;
		break;
	case 0x43:                              /* BD-RE */
		pw->packet = 32;
		break;
	default:
		if (crypt) {                    /* write-once and others: decrypted for reading */
			pw->ro = true;
			pw->packet = 16;
			err = 0;
			goto out;
		}
		pr_err("pktwrite: %s: medium profile %04xh is not a rewritable disc pktwrite handles\n",
		       pw->lower_name, pw->profile);
		goto out;
	}
	if (want_packet)
		pw->packet = want_packet;
	if (pw->packet < 1 || pw->packet > PW_MAX_PACKET || (pw->packet * PW_BS) % PAGE_SIZE) {
		pr_err("pktwrite: %s: packet of %u blocks not supported\n", pw->lower_name, pw->packet);
		goto out;
	}
	pw->offset = start % pw->packet;
	err = 0;
	if (pw->profile == 0x0a) {
		err = pw_cd_fixed_packets(pw, buf);
		if (err)
			pr_err("pktwrite: %s: the drive refused fixed-packet recording\n", pw->lower_name);
	}
out:
	kfree(buf);
	return err;
}

/* ---------- packets ---------- */

static struct pw_packet *pw_find(struct pw_dev *pw, u64 lba)
{
	struct rb_node *n = pw->dirty.rb_node;

	while (n) {
		struct pw_packet *p = rb_entry(n, struct pw_packet, node);

		if (lba < p->lba)
			n = n->rb_left;
		else if (lba > p->lba)
			n = n->rb_right;
		else
			return p;
	}
	return NULL;
}

static void pw_free_packet(struct pw_dev *pw, struct pw_packet *p)
{
	unsigned int i;

	for (i = 0; i < pw->npages; i++)
		if (p->pages[i])
			__free_page(p->pages[i]);
	kfree(p);
}

static struct pw_packet *pw_get(struct pw_dev *pw, u64 lba)
{
	struct rb_node **link = &pw->dirty.rb_node, *parent = NULL;
	struct pw_packet *p = pw_find(pw, lba);
	unsigned int i;

	if (p)
		return p;
	p = kzalloc(sizeof(*p), GFP_NOIO);
	if (!p)
		return NULL;
	p->lba = lba;
	for (i = 0; i < pw->npages; i++) {
		p->pages[i] = alloc_page(GFP_NOIO);
		if (!p->pages[i]) {
			pw_free_packet(pw, p);
			return NULL;
		}
	}
	while (*link) {
		struct pw_packet *q = rb_entry(*link, struct pw_packet, node);

		parent = *link;
		link = lba < q->lba ? &(*link)->rb_left : &(*link)->rb_right;
	}
	rb_link_node(&p->node, parent, link);
	rb_insert_color(&p->node, &pw->dirty);
	if (!pw->ndirty++)
		pw->first_dirty = jiffies;
	return p;
}

static void *pw_block_addr(struct page **pages, unsigned int b)
{
	return page_address(pages[b / (PAGE_SIZE / PW_BS)]) + (b % (PAGE_SIZE / PW_BS)) * PW_BS;
}

static u64 pw_packet_of(struct pw_dev *pw, u64 blk)
{
	return blk < pw->offset ? blk : blk - u26_mod(blk - pw->offset, pw->packet);
}

static int pw_rw_pages(struct pw_dev *pw, blk_opf_t opf, u64 lba, struct page **pages,
		       unsigned int first, unsigned int nblocks)
{
	struct bio *bio;
	unsigned int b;
	int err;

	if (!pw->lower)
		return -ENODEV;                 /* released: the disc is gone */
	if (pw->in_order) {                     /* (reads only: pw_write_pages sends commands) */
		err = pw_order_read(pw, lba + first, pw->vbuf, nblocks);
		for (b = 0; !err && b < nblocks; b++)
			memcpy(pw_block_addr(pages, first + b), pw->vbuf + b * PW_BS, PW_BS);
		return err;
	}
	bio = u26_bio_alloc(pw->lower, nblocks, opf, GFP_NOIO);	/* one vec per block */

	u26_bio_sector(bio) = (lba + first) * (PW_BS >> SECTOR_SHIFT);
	for (b = first; b < first + nblocks; b++)
		__bio_add_page(bio, pages[b / (PAGE_SIZE / PW_BS)], PW_BS,
			       (b % (PAGE_SIZE / PW_BS)) * PW_BS);
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

/*
 * A packet to the disc. Where the sr driver could not read what the drive is
 * able to do (it answers no MODE SENSE(6), and passes for a SCSI-1 reader), it
 * drops every write without asking the drive. Found out here, at the first
 * write that fails without sense data: the same packet is sent as a WRITE(10)
 * command and, if that works, so are the ones after it.
 */
static int pw_write_pages(struct pw_dev *pw, struct pw_packet *p)
{
	u8 cdb[10] = { 0x2a, 0, p->lba >> 24, p->lba >> 16, p->lba >> 8, p->lba, 0,
		       pw->packet >> 8, pw->packet, 0 };
	unsigned int b;
	int err;

	if (!pw->by_command) {
		err = pw_rw_pages(pw, REQ_OP_WRITE, p->lba, p->pages, 0, pw->packet);
		if (!err || pw->plain || !pw->lower)
			return err;
		/* busy rather than refused: wait and send it the same way again */
		pw_wait_ready(pw, 60);
		if (!pw_rw_pages(pw, REQ_OP_WRITE, p->lba, p->pages, 0, pw->packet))
			return 0;
	}
	if (pw->in_order) {
		err = pw_order_fill(pw, p->lba);
		if (err)
			return err;
	}
	for (b = 0; b < pw->packet; b++)
		memcpy(pw->vbuf + b * PW_BS, pw_block_addr(p->pages, b), PW_BS);
	err = pw_mmc_rw(pw, cdb, sizeof(cdb), true, pw->vbuf, pw->packet * PW_BS);
	if (!err && pw->in_order && p->lba + pw->packet > pw->seq_end)
		pw->seq_end = p->lba + pw->packet;
	if (!err && !pw->by_command) {
		pr_info("pktwrite: %s: the kernel does not let writes through to this drive: they are sent as commands\n",
			pw->lower_name);
		pw->by_command = true;
	}
	return err;
}

/*
 * SYNCHRONIZE CACHE, sent as an MMC command: sr declares no write cache, so
 * the block layer completes flush requests to it without telling the drive.
 * Until it gets one after packet writes, a DVD-RW drive answers reads of its
 * table of contents with "long write in progress" (02/04/08), and the cdrom
 * layer then refuses to open the drive: "no medium".
 */
static int pw_sync_lower(struct pw_dev *pw)
{
	static const u8 sync[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	int err = 0;

	if (!pw->lower)
		return -ENODEV;
	if (pw->need_sync && pw->plain) {
		err = u26_issue_flush(pw->lower);
		pw->need_sync = false;
	} else if (pw->need_sync) {
		err = pw_mmc_t(pw, sync, sizeof(sync), false, NULL, 0, 300 * HZ);
		if (err)
			pr_warn("pktwrite: %s: SYNCHRONIZE CACHE failed\n", pw->lower_name);
		else    /* some answer at once and go on writing (a DVD-RAM, which verifies what it
			 * writes): the next write would get "long write in progress", which
			 * Linux 2.6.8 to 2.6.11 fail without a retry */
			pw_wait_ready(pw, 60);
		pw->need_sync = false;
	}
	return err;
}

/*
 * After a failed command: did the disc or the drive go away (rather than the
 * disc being bad)? The drive's own answer to TEST UNIT READY says.
 */
static bool pw_gone(struct pw_dev *pw)
{
	static const u8 tur[6] = { 0, 0, 0, 0, 0, 0 };
	const u8 *s = pw->sense;

	if (!pw->lower || !disk_live(pw->lower->bd_disk))
		return true;
	if (pw->plain)
		return false;
	if (!pw_mmc_t(pw, tur, sizeof(tur), false, NULL, 0, 10 * HZ))
		return false;
	if (s[0] == 2 && s[1] == 0x3a)          /* medium not present */
		return true;
	if (s[0] == 2 && s[1] == 0x04 && s[2] != 0x07 && s[2] != 0x08)
		return true;                    /* becoming ready: a disc just put back */
	return s[0] == 6;                       /* medium may have changed, reset */
}

static int pw_crypt(struct pw_dev *pw, bool enc, u64 blk, u8 *buf, unsigned int nblocks);

/* one block of bdev (buf: PW_BS bytes, kmalloc'd), decrypted when encrypted */
static int pw_read_block(struct pw_dev *pw, struct block_device *bdev, u64 lba, u8 *buf)
{
	struct bio *bio;
	int err;

	if (pw->in_order) {
		struct block_device *saved = pw->lower;

		pw->lower = bdev;               /* (not ours yet, when a disc came back) */
		err = pw_order_read(pw, lba, buf, 1);
		pw->lower = saved;
	} else {
		bio = u26_bio_alloc(bdev, 1, REQ_OP_READ, GFP_NOIO);
		u26_bio_sector(bio) = lba * (PW_BS >> SECTOR_SHIFT);
		__bio_add_page(bio, virt_to_page(buf), PW_BS, offset_in_page(buf));
		err = submit_bio_wait(bio);
		bio_put(bio);
	}
	if (!err && pw->tfm)
		err = pw_crypt(pw, false, lba - pw->coff, buf, 1);
	return err;
}

static bool pw_write_once(u16 p)
{
	return p == 0x09 || p == 0x11 || p == 0x14 || p == 0x15 || p == 0x16 || p == 0x1b || p == 0x2b ||
	       p == 0x41 || p == 0x42;
}

/*
 * A write-once disc of several sessions: drives tell a size (READ CAPACITY)
 * that ends early or late, and the kernel reads nothing past it. Where its
 * last track that holds something ends, from the drive, as udf26fs finds it;
 * the lower device is made that large.
 */
static void pw_wo_size(struct pw_dev *pw, u8 *b)
{
	u8 di[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 }, ti[10] = { 0x52, 1, 0, 0, 0, 0, 0, 0, 36, 0 };
	u32 last, start, size, nwa, end = 0;
	int k;

	memset(b, 0, 36);
	if (pw_mmc(pw, di, sizeof(di), false, b, 34))
		return;
	last = b[11] << 8 | b[6];
	for (k = 0; k < 2 && last >= 1 && !end; k++, last--) {
		ti[4] = last >> 8, ti[5] = last;
		memset(b, 0, 36);
		if (pw_mmc(pw, ti, sizeof(ti), false, b, 36))
			return;
		start = be32_at(b + 8), nwa = be32_at(b + 12), size = be32_at(b + 24);
		if ((b[7] & 1) && nwa == start)
			continue;               /* empty: the one before */
		end = (b[7] & 1) && nwa > start ? nwa : start + size;
	}
	if (end && (u64)end * (PW_BS >> SECTOR_SHIFT) > bdev_nr_sectors(pw->lower)) {
		pr_info("pktwrite: %s: write-once disc recorded up to block %u\n", pw->lower_name, end);
		set_capacity(pw->lower->bd_disk, (sector_t)end * (PW_BS >> SECTOR_SHIFT));
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
		/* before 5.11 the size of the device's inode is a size of its own:
		 * reads past it are refused (before 4.14 every bio is checked
		 * against it), the VAT among them */
		i_size_write(pw->lower->bd_inode, (loff_t)end * PW_BS);
#endif
	}
}

/*
 * Open the drive below (by path, or by device number when path is NULL),
 * once it is ready, with its size right: when the cdrom layer looked at a
 * disc while the drive was still becoming ready (just after a format, or
 * the tray just closed) it took 1 GB, its default; the disc is then marked
 * changed and the drive opened again, which makes it read the size anew.
 */
static u26_lower_t pw_open_lower(struct pw_dev *pw, const char *path, dev_t dev, blk_mode_t mode)
{
	static const u8 tur[6] = { 0, 0, 0, 0, 0, 0 };
	static const u8 rcap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };   /* READ CAPACITY */
	struct block_device *saved = pw->lower;
	char name[BDEVNAME_SIZE];
	u26_lower_t f;
	u8 *r;
	int again, i;

	for (again = 0; again < 2; again++) {
		f = u26_lower_open(path, dev, mode, pw);
		if (IS_ERR(f) || !pw_optical(u26_lower_bdev(f)))
			return f;
		pw->lower = u26_lower_bdev(f);
		for (i = 0; i < 60; i++) {      /* becoming ready: up to 30 s */
			if (!pw_mmc_t(pw, tur, sizeof(tur), false, NULL, 0, 10 * HZ))
				break;          /* ready */
			if (!(pw->sense[0] == 2 && pw->sense[1] == 0x04) && pw->sense[0] != 6)
				break;          /* no disc, or another answer: not waiting */
			msleep(500);
		}
		r = kzalloc(8, U26_GFP_NOIO);
		if (r && !pw_mmc_t(pw, rcap, sizeof(rcap), false, r, 8, 30 * HZ) && be32_at(r) &&
		    (u64)(be32_at(r) + 1ULL) * (PW_BS >> SECTOR_SHIFT) > bdev_nr_sectors(pw->lower) && !again) {
			pr_info("pktwrite: %s: the cdrom layer has %llu blocks, the disc %u: reading its size again\n",
				u26_bdev_name(pw->lower, name), (unsigned long long)bdev_nr_sectors(pw->lower) / (PW_BS >> SECTOR_SHIFT), be32_at(r) + 1);
#ifdef PW_IDE
			if (MAJOR(pw->lower->bd_dev) != SCSI_CDROM_MAJOR)
				set_capacity(pw->lower->bd_disk, (sector_t)(be32_at(r) + 1ULL) * (PW_BS >> SECTOR_SHIFT));
#endif
			u26_force_media_change(pw->lower->bd_disk);
			kfree(r);
			pw->lower = saved;
			u26_lower_close(f, mode, pw);
			continue;
		}
		kfree(r);
		break;
	}
	pw->lower = saved;
	return f;
}

/* The fingerprint the disc is known by when it comes back: the first
 * descriptor of its main volume descriptor sequence (the primary volume
 * descriptor, with the volume set's unique identifier). */
static void pw_take_identity(struct pw_dev *pw)
{
	u8 *b = kmalloc(PW_BS, U26_GFP_NOIO);
	u32 loc;

	if (!b)
		return;
	if (pw_read_block(pw, pw->lower, pw->coff + 256, b) || get_unaligned_le16(b) != 2)
		goto out;                       /* no anchor at 256 */
	loc = get_unaligned_le32(b + 20);
	if (pw_read_block(pw, pw->lower, pw->coff + loc, b) || get_unaligned_le16(b) != 1)
		goto out;                       /* not a primary volume descriptor */
	pw->ident = b;
	pw->ident_lba = pw->coff + loc;
	return;
out:
	kfree(b);
}

/* Let the drive go: its tray opens, a USB drive can be plugged back */
static void pw_release_lower(struct pw_dev *pw)
{
	static const u8 allow[6] = { 0x1e, 0, 0, 0, 0, 0 };     /* ALLOW MEDIUM REMOVAL */

	if (!pw->lower_file)
		return;
	if (!pw->plain && disk_live(pw->lower->bd_disk))
		pw_mmc_t(pw, allow, sizeof(allow), false, NULL, 0, 5 * HZ);
	wait_event(pw->rwait, !atomic_read(&pw->reads));        /* reads in flight below */
	u26_lower_close(pw->lower_file, pw->lower_mode, pw);
	pw->lower_file = NULL;
	pw->lower = NULL;
}

/* One look for the disc: its path, then every optical drive. 0: it is back. */
static int pw_reopen(struct pw_dev *pw)
{
	blk_mode_t mode = BLK_OPEN_READ | (pw->ro ? 0 : BLK_OPEN_WRITE) | BLK_OPEN_NDELAY | BLK_OPEN_EXCL;
	u8 *b = kmalloc(PW_BS, U26_GFP_NOIO);
	int i, err = -ENODEV;

	if (!b)
		return -ENOMEM;
	for (i = -1; i < PW_DRIVES; i++) {
		u26_lower_t f;
		struct block_device *bdev;
		unsigned int packet = pw->packet, offset = pw->offset;

		if (i >= 0 && (pw->plain || !pw->ident))
			break;                  /* another drive: optical, with a fingerprint */
		f = pw_open_lower(pw, i < 0 ? pw->path : NULL, i < 0 ? 0 : pw_drive_number(i), mode);
		if (IS_ERR(f))
			continue;
		bdev = u26_lower_bdev(f);
		if ((!pw->plain && !pw_optical(bdev)) ||
		    (pw->ident && (pw_read_block(pw, bdev, pw->ident_lba, b) || memcmp(b, pw->ident, PW_BS)))) {
			u26_lower_close(f, mode, pw);
			continue;
		}
		pw->lower_file = f;
		pw->lower_mode = mode;
		pw->lower = bdev;
		pw->by_command = false;
		u26_bdev_name(bdev, pw->lower_name);
		if (!pw->plain && (pw_probe_medium(pw, pw->want_packet, pw->automatic, pw->tfm != NULL) ||
				   pw->packet != packet || pw->offset != offset)) {
			pr_warn("pktwrite%d: %s: the disc came back laid out differently: not used\n",
				pw->index, pw->lower_name);
			pw->packet = packet;
			pw->offset = offset;
			pw_release_lower(pw);
			continue;
		}
		pw->need_sync = false;
		err = 0;
		break;
	}
	kfree(b);
	return err;
}

/*
 * The disc went away under a command: release the drive and look for the
 * same disc every 2 seconds. Given up only when both the time and a few
 * looks have passed, whichever comes last (after a suspend the time may be
 * gone with the drive not back yet); the late looks are 20 seconds apart.
 * 0: back, the work can go on; -EIO: given up, the device now fails.
 */
static int pw_wait_medium(struct pw_dev *pw, unsigned int limit, bool fatal)
{
	unsigned long t0 = jiffies;
	unsigned int tries = 0;

	if (pw->lower) {
		pw->absences++;
		pr_warn("pktwrite%d: %s is gone (sense %x/%02x/%02x): the drive is released; waiting for the same disc (%u packets kept)\n",
			pw->index, pw->lower_name, pw->sense[0], pw->sense[1], pw->sense[2], pw->ndirty);
		pw_release_lower(pw);
	}
	for (;;) {
		unsigned int lim = READ_ONCE(pw->stopping) && (!limit || limit > PW_WAIT_STOP) ? PW_WAIT_STOP : limit;
		bool overtime;

		if (!pw_reopen(pw)) {
			pw->comebacks++;
			pr_info("pktwrite%d: the same disc is back in %s (after %u s): going on\n",
				pw->index, pw->lower_name, jiffies_to_msecs(jiffies - t0) / 1000);
			return 0;
		}
		tries++;
		overtime = lim && time_after(jiffies, t0 + lim * HZ);
		if (overtime && tries >= PW_MIN_TRIES)
			break;
		msleep(overtime ? 20000 : 2000);
	}
	if (!fatal) {                           /* a read: it fails, the next request looks again */
		pr_warn("pktwrite%d: a read waited %u s for the disc: failed\n",
			pw->index, jiffies_to_msecs(jiffies - t0) / 1000);
		return -EIO;
	}
	pr_err("pktwrite%d: the disc did not come back in %u s: %u packets are lost; the device fails from now on\n",
	       pw->index, jiffies_to_msecs(jiffies - t0) / 1000, pw->ndirty);
	pw->failed = true;
	return -EIO;
}

/* Write one packet: fill in what was not written from the disc, then write it whole */
static int pw_write_packet(struct pw_dev *pw, struct pw_packet *p)
{
	u64 full = pw->packet == 64 ? ~0ULL : (1ULL << pw->packet) - 1;
	unsigned int b;
	int err;

	if ((p->valid & full) != full) {
		pw_sync_lower(pw);
		pw->rmw_reads++;
		err = pw_rw_pages(pw, REQ_OP_READ, p->lba, pw->scratch, 0, pw->packet);
		if (err && pw_gone(pw))
			return -ENOMEDIUM;      /* not unreadable: gone; never written as zeros */
		if (err) {
			/* the block layer gives no sense: read it again as a command, which says
			 * why (old kernels fail a read the drive answers with "not ready, long
			 * write in progress" while it writes its cache, and do not retry it) */
			u8 cdb[10] = { 0x28, 0, p->lba >> 24, p->lba >> 16, p->lba >> 8, p->lba, 0,
				       pw->packet >> 8, pw->packet, 0 };
			int e2 = pw_mmc_rw(pw, cdb, sizeof(cdb), false, pw->vbuf, pw->packet * PW_BS);

			pr_info("pktwrite: %s: reading the packet at block %llu to fill it in failed (%d); by command: %s (sense %x/%02x/%02x)\n",
				pw->lower_name, p->lba, err, e2 ? "failed too" : "read", pw->sense[0], pw->sense[1],
				pw->sense[2]);
			if (!e2) {
				for (b = 0; b < pw->packet; b++)
					memcpy(pw_block_addr(pw->scratch, b), pw->vbuf + b * PW_BS, PW_BS);
				err = 0;
			}
		}
		for (b = 0; b < pw->packet; b++) {
			if (p->valid & (1ULL << b))
				continue;
			if (err && pw_rw_pages(pw, REQ_OP_READ, p->lba, pw->scratch, b, 1)) {
				pr_warn("pktwrite: %s: block %llu unreadable: written as zeros with its packet\n",
					pw->lower_name, p->lba + b);
				memset(pw_block_addr(pw->scratch, b), 0, PW_BS);
			}
			memcpy(pw_block_addr(p->pages, b), pw_block_addr(pw->scratch, b), PW_BS);
		}
	}
	err = pw_write_pages(pw, p);
	if (!err)
		pw->packets_written++;
	pw->need_sync = true;
	return err;
}

/*
 * Read a written packet back from the disc (READ(10) with Force Unit Access,
 * so that the drive does not answer from its buffer) and compare. Returns 0
 * when the disc holds what was written, -EIO when not, 1 when the drive
 * cannot be asked (verification is then off for this device).
 */
static int pw_verify_packet(struct pw_dev *pw, struct pw_packet *p)
{
	u8 cdb[10] = { 0x28, 0x08, p->lba >> 24, p->lba >> 16, p->lba >> 8, p->lba, 0,
		       pw->packet >> 8, pw->packet, 0 };
	unsigned int b;

	if (pw_mmc_rw(pw, cdb, sizeof(cdb), false, pw->vbuf, pw->packet * PW_BS)) {
		if (pw->sense[0] == 5) {        /* illegal request: no FUA reads on this drive */
			pr_warn("pktwrite: %s: the drive refuses reads from the disc (sense 5/%02x/%02x): writes are not verified\n",
				pw->lower_name, pw->sense[1], pw->sense[2]);
			pw->no_verify = true;
			return 1;
		}
		pr_warn("pktwrite: %s: reading back the packet at block %llu failed (sense %x/%02x/%02x)\n",
			pw->lower_name, p->lba, pw->sense[0], pw->sense[1], pw->sense[2]);
		return -EIO;
	}
	for (b = 0; b < pw->packet; b++)
		if (memcmp(pw->vbuf + b * PW_BS, pw_block_addr(p->pages, b), PW_BS)) {
			pr_warn("pktwrite: %s: block %llu reads back different from what was written\n",
				pw->lower_name, p->lba + b);
			return -EIO;
		}
	pw->packets_verified++;
	return 0;
}

#define PW_REWRITES 4           /* a worn spot of a disc often takes the data at the second or third */

/* A packet that failed to write or to verify: written again, PW_REWRITES
 * times at most, each time verified. -ENOMEDIUM: the disc went away meanwhile (the packet is kept). */
static int pw_retry_packet(struct pw_dev *pw, struct pw_packet *p)
{
	int err, n = 0;

	do {
		pw->rewrites++;
		err = pw_write_pages(pw, p);
		pw->need_sync = true;
		if (!err && pkt_verify && !pw->no_verify) {
			err = pw_sync_lower(pw);
			if (!err)
				err = pw_verify_packet(pw, p);
			if (err > 0)
				err = 0;
		}
		if (err && pw_gone(pw))
			return -ENOMEDIUM;
	} while (err && ++n < PW_REWRITES);
	if (err) {
		pr_err("pktwrite: %s: the packet at block %llu could not be written (%d times): its data is lost\n",
		       pw->lower_name, p->lba, n + 1);
		pw->error = -EIO;
	} else {
		pr_info("pktwrite: %s: the packet at block %llu was written again and is good\n",
			pw->lower_name, p->lba);
	}
	return 0;
}

/* a packet taken out of the tree for writing goes back (the disc went away) */
static void pw_requeue(struct pw_dev *pw, struct pw_packet *p)
{
	struct rb_node **link = &pw->dirty.rb_node, *parent = NULL;

	while (*link) {
		struct pw_packet *q = rb_entry(*link, struct pw_packet, node);

		parent = *link;
		link = p->lba < q->lba ? &(*link)->rb_left : &(*link)->rb_right;
	}
	rb_link_node(&p->node, parent, link);
	rb_insert_color(&p->node, &pw->dirty);
	if (!pw->ndirty++)
		pw->first_dirty = jiffies;
}

static void pw_drop_all(struct pw_dev *pw)
{
	struct rb_node *n;

	while ((n = rb_first(&pw->dirty))) {
		rb_erase(n, &pw->dirty);
		pw->ndirty--;
		pw_free_packet(pw, rb_entry(n, struct pw_packet, node));
	}
}

/*
 * Write every dirty packet, lowest first, then make the drive record them
 * (SYNCHRONIZE CACHE) and read them back. A packet is let go only then: if
 * the disc goes away before, what the drive's own buffer held goes with it,
 * so every packet not yet confirmed is written again when the disc is back.
 * Returns a write error since the last call.
 */
static int pw_flush_all(struct pw_dev *pw)
{
	LIST_HEAD(written);
	struct pw_packet *p, *t;
	struct rb_node *n;
	int err;

	if (pw->failed) {
		pw_drop_all(pw);
		return -EIO;
	}
	if (!pw->lower && pw->ndirty && pw_wait_medium(pw, pkt_wait_medium, true))
		goto lost;
again:
	while ((n = rb_first(&pw->dirty))) {
		p = rb_entry(n, struct pw_packet, node);
		rb_erase(n, &pw->dirty);
		pw->ndirty--;
		err = pw_write_packet(pw, p);
		if (err && (err == -ENOMEDIUM || pw_gone(pw))) {
			pw_requeue(pw, p);
			goto absent;
		}
		if (err) {
			pr_warn("pktwrite: %s: writing the packet at block %llu failed (sense %x/%02x/%02x)\n",
				pw->lower_name, p->lba, pw->sense[0], pw->sense[1], pw->sense[2]);
			if (pw_retry_packet(pw, p)) {
				pw_requeue(pw, p);
				goto absent;
			}
			pw_free_packet(pw, p);
			continue;
		}
		list_add_tail(&p->written, &written);
	}
	if (pw_sync_lower(pw) && pw_gone(pw))
		goto absent;
	list_for_each_entry_safe(p, t, &written, written) {
		if (pkt_verify && !pw->no_verify && pw_verify_packet(pw, p) < 0) {
			if (pw_gone(pw) || pw_retry_packet(pw, p))
				goto absent;
		}
		list_del(&p->written);
		pw_free_packet(pw, p);
	}
	if (pw_sync_lower(pw) && pw_gone(pw))
		goto absent;
	err = pw->error;
	pw->error = 0;
	return err;

absent:
	list_for_each_entry_safe(p, t, &written, written) {
		list_del(&p->written);
		pw_requeue(pw, p);
	}
	if (!pw_wait_medium(pw, pkt_wait_medium, true))
		goto again;
lost:
	pw_drop_all(pw);
	pw->error = 0;
	return -EIO;
}

static bool pw_overlaps_dirty(struct pw_dev *pw, u64 blk, u64 nblk)
{
	u64 lba;

	if (!pw->ndirty)
		return false;
	for (lba = pw_packet_of(pw, blk); lba < blk + nblk; lba += pw->packet)
		if (pw_find(pw, lba))
			return true;
	return false;
}

/* ---------- encryption ---------- */

/* En/decrypt nblocks blocks at buf (linear, not vmalloc'd), the first
 * being block blk of the encrypted area; dm-crypt's plain64 IV: the 512-byte
 * sector number in the area, plus iv_tweak */
static int pw_crypt(struct pw_dev *pw, bool enc, u64 blk, u8 *buf, unsigned int nblocks)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
	SYNC_SKCIPHER_REQUEST_ON_STACK(req, pw->tfm);
#elif !defined(U26_OWN_XTS)
	struct blkcipher_desc desc = { .tfm = pw->tfm };
#endif
	unsigned int off, len = nblocks * PW_BS;
#ifndef U26_OWN_XTS
	struct scatterlist sg;
#endif
	int err = 0;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
	skcipher_request_set_sync_tfm(req, pw->tfm);
	skcipher_request_set_callback(req, 0, NULL, NULL);
#endif
	for (off = 0; off < len && !err; off += pw->cunit) {
		u8 iv[16] __attribute__((aligned(16))) = { 0 };
		__le64 sec = cpu_to_le64(blk * (PW_BS >> SECTOR_SHIFT) + (off >> SECTOR_SHIFT) + pw->ctweak);

		memcpy(iv, &sec, sizeof(sec));
#ifdef U26_OWN_XTS
		u26_xts(pw->tfm, enc, buf + off, pw->cunit, iv);
#else
		sg_init_one(&sg, buf + off, pw->cunit);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0)
		skcipher_request_set_crypt(req, &sg, &sg, pw->cunit, iv);
		err = enc ? crypto_skcipher_encrypt(req) : crypto_skcipher_decrypt(req);
#else
		desc.info = iv;
		err = enc ? crypto_blkcipher_encrypt_iv(&desc, &sg, &sg, pw->cunit)
			  : crypto_blkcipher_decrypt_iv(&desc, &sg, &sg, pw->cunit);
#endif
#endif
	}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 6, 0)
	skcipher_request_zero(req);
#endif
	return err;
}

/* the blocks a write put in its packets, still in clear: encrypt them there */
static blk_status_t pw_encrypt_written(struct pw_dev *pw, u64 blk, u64 nblk)
{
	u64 b;

	for (b = blk; b < blk + nblk; b++) {
		u64 at = b + pw->coff;
		struct pw_packet *p = pw_find(pw, pw_packet_of(pw, at));

		if (!p || pw_crypt(pw, true, b, pw_block_addr(p->pages, at - p->lba), 1))
			return BLK_STS_IOERR;
	}
	return BLK_STS_OK;
}

/* blocks of a read, from the disc into the bio */
#ifdef U26_OLD_BIO
/* up to 3.13 the segments of a bio say how long it is: new ones, as large as
 * the drive's queue takes */
static int pw_read_part(struct pw_dev *pw, struct bio *bio, unsigned int first, unsigned int n)
{
	unsigned int skip = first * PW_BS, left = n * PW_BS, done = 0;
	u64 from = (u64)u26_bio_sector(bio) + pw->coff * (PW_BS >> SECTOR_SHIFT) + first * (PW_BS >> SECTOR_SHIFT);
	struct bio *part = NULL;
	struct bio_vec bv;
	int i, err = 0;

	u26_bio_for_each(bv, bio, i) {
		unsigned int in = min(skip, bv.bv_len), len;

		skip -= in;
		len = min(bv.bv_len - in, left);
		while (len && !err) {
			if (!part) {
				part = u26_bio_alloc(pw->lower, bio->bi_vcnt, REQ_OP_READ, GFP_NOIO);
				if (!part)
					return -ENOMEM;
				u26_bio_sector(part) = from + (done >> SECTOR_SHIFT);
			}
			if (bio_add_page(part, bv.bv_page, len, bv.bv_offset + in) == len) {
				left -= len;
				done += len;
				break;
			}
			err = part->bi_vcnt ? submit_bio_wait(part) : -EIO;     /* full */
			bio_put(part);
			part = NULL;
		}
		if (err || !left)
			break;
	}
	if (part) {
		if (!err)
			err = submit_bio_wait(part);
		bio_put(part);
	}
	return err;
}
#else
static int pw_read_part(struct pw_dev *pw, struct bio *bio, unsigned int first, unsigned int n)
{
	struct bio *clone = u26_bio_clone(pw->lower, bio, GFP_NOIO, pw_bs);
	int err;

	if (!clone)
		return -ENOMEM;
	if (first)
		bio_advance(clone, first * PW_BS);
	clone->bi_iter.bi_size = n * PW_BS;
	clone->bi_iter.bi_sector += pw->coff * (PW_BS >> SECTOR_SHIFT);
	err = submit_bio_wait(clone);
	bio_put(clone);
	return err;
}
#endif

/* A read here, not in passing: of the encrypted area, decrypted into the bio,
 * or one that failed: in pieces, for a drive (or a USB bridge) that takes
 * less at once than the kernel believes. */
static blk_status_t pw_read_crypt(struct pw_dev *pw, struct bio *bio, u64 blk, u64 nblk)
{
	u26_bio_iter iter;
	struct bio_vec bv;
	unsigned int at = 0;
	int err;

	if (nblk > PW_READ_BLOCKS)
		return BLK_STS_IOERR;
	if (pw->in_order) {
		err = pw_order_read(pw, blk + pw->coff, pw->cbuf, (unsigned int)nblk);
		if (err)
			return errno_to_blk_status(err);
		goto here;
	}
	err = pw_read_part(pw, bio, 0, nblk);
	if (err && nblk > PW_READ_PIECE && !pw_gone(pw))
		for (at = 0, err = 0; !err && at < nblk; at += PW_READ_PIECE)
			err = pw_read_part(pw, bio, at, min_t(u64, nblk - at, PW_READ_PIECE));
	at = 0;
	if (err)
		return errno_to_blk_status(err);
	if (!pw->tfm)
		return BLK_STS_OK;
	u26_bio_for_each(bv, bio, iter) {
		u8 *p = u26_bvec_map(&bv);

		memcpy(pw->cbuf + at, p, bv.bv_len);
		u26_bvec_unmap(&bv, p);
		at += bv.bv_len;
	}
here:
	if (pw->tfm && pw_crypt(pw, false, blk, pw->cbuf, (unsigned int)nblk))
		return BLK_STS_IOERR;
	at = 0;
	u26_bio_for_each(bv, bio, iter) {
		u8 *p = u26_bvec_map(&bv);

		memcpy(p, pw->cbuf + at, bv.bv_len);
		flush_dcache_page(bv.bv_page);
		u26_bvec_unmap(&bv, p);
		at += bv.bv_len;
	}
	if (pw->tfm)
		memzero_explicit(pw->cbuf, nblk * PW_BS);
	return BLK_STS_OK;
}

/* ---------- requests ---------- */

static u26_end_io_ret pw_read_done(struct bio *clone U26_END_IO_ARG)
{
	struct bio *orig = clone->bi_private;
	struct pw_dev *pw = u26_bio_disk(orig)->private_data;
	unsigned long flags;

	U26_END_IO_PART(clone);
	if (u26_end_io_status(clone) && !READ_ONCE(pw->failed)) {
		/* the disc may have gone: tried again by the thread, which waits */
		spin_lock_irqsave(&pw->qlock, flags);
		bio_list_add(&pw->retry, orig);
		spin_unlock_irqrestore(&pw->qlock, flags);
		wake_up(&pw->wq);
	} else {
		u26_bio_end(orig, u26_end_io_status(clone));
	}
	bio_put(clone);
	if (atomic_dec_and_test(&pw->reads))
		wake_up(&pw->rwait);
	U26_END_IO_DONE;
}

/* A read done here, waiting for a disc that went away (two minutes) */
static blk_status_t pw_read_wait(struct pw_dev *pw, struct bio *bio, u64 blk, u64 nblk)
{
	blk_status_t st;

	for (;;) {
		if (!pw->lower && pw_wait_medium(pw, PW_WAIT_READ, false))
			return BLK_STS_IOERR;
		st = pw_read_crypt(pw, bio, blk, nblk);
		if (st == BLK_STS_OK || !pw_gone(pw))
			return st;
		if (pw_wait_medium(pw, PW_WAIT_READ, false))
			return BLK_STS_IOERR;
	}
}

static blk_status_t pw_write(struct pw_dev *pw, struct bio *bio)
{
	u64 pos = (u64)u26_bio_sector(bio) << SECTOR_SHIFT;
	u26_bio_iter iter;
	struct bio_vec bv;

	u26_bio_for_each(bv, bio, iter) {
		u8 *src = u26_bvec_map(&bv);
		unsigned int done = 0;

		while (done < bv.bv_len) {
			u64 blk = pos / PW_BS + pw->coff;
			unsigned int in = pos % PW_BS, n = min(bv.bv_len - done, PW_BS - in);
			struct pw_packet *p;

			if (blk < pw->offset) {
				u26_bvec_unmap(&bv, src);
				return BLK_STS_IOERR;   /* before the first packet: not writable */
			}
			p = pw_get(pw, pw_packet_of(pw, blk));
			if (!p) {
				u26_bvec_unmap(&bv, src);
				return BLK_STS_RESOURCE;
			}
			memcpy(pw_block_addr(p->pages, blk - p->lba) + in, src + done, n);
			if (!(p->valid & (1ULL << (blk - p->lba))))
				pw->blocks_gathered++;
			p->valid |= 1ULL << (blk - p->lba);
			done += n;
			pos += n;
		}
		u26_bvec_unmap(&bv, src);
	}
	return BLK_STS_OK;
}

static void pw_handle(struct pw_dev *pw, struct bio *bio)
{
	u64 blk = u26_bio_sector(bio) / (PW_BS >> SECTOR_SHIFT);
	u64 nblk = bio_sectors(bio) / (PW_BS >> SECTOR_SHIFT);
	blk_status_t st = BLK_STS_OK;

	if (pw->failed) {                       /* the disc did not come back */
		u26_bio_end(bio, BLK_STS_IOERR);
		return;
	}
	if (bio->bi_opf & REQ_PREFLUSH && pw_flush_all(pw))
		st = BLK_STS_IOERR;

	switch (bio_op(bio)) {
	case REQ_OP_READ: {
		struct bio *clone;

		pw->blocks_read += nblk;

		if (pw_overlaps_dirty(pw, blk + pw->coff, nblk) && pw_flush_all(pw)) {
			st = BLK_STS_IOERR;
			break;
		}
		if (pw->lower)
			pw_sync_lower(pw);
		if (pw->tfm || pw->coff || pw->in_order || !pw->lower) {
			st = pw_read_wait(pw, bio, blk, nblk);
			break;
		}
		clone = u26_bio_clone(pw->lower, bio, GFP_NOIO, pw_bs);
		if (!clone) {
			st = BLK_STS_RESOURCE;
			break;
		}
		clone->bi_end_io = pw_read_done;
		clone->bi_private = bio;
		atomic_inc(&pw->reads);
		submit_bio_noacct(clone);
		return;
	}
	case REQ_OP_WRITE:
		if (pw->ro)
			st = BLK_STS_IOERR;
		if (st == BLK_STS_OK)
			st = pw_write(pw, bio);
		if (st == BLK_STS_OK && pw->tfm)
			st = pw_encrypt_written(pw, blk, nblk);
		if (st == BLK_STS_OK && (bio->bi_opf & REQ_FUA || pw->ndirty >= pw->max_dirty) &&
		    pw_flush_all(pw))
			st = BLK_STS_IOERR;
		break;
	case REQ_OP_FLUSH:
		break;
	default:
		st = BLK_STS_NOTSUPP;
	}
	u26_bio_end(bio, st);
}

static int pw_thread(void *arg)
{
	struct pw_dev *pw = arg;

	memalloc_noio_save();                   /* this thread does the writeback: no reclaim I/O */

	for (;;) {
		struct bio_list list, retry;
		struct bio *bio;

		wait_event_interruptible_timeout(pw->wq, !bio_list_empty(&pw->queue) ||
						 !bio_list_empty(&pw->retry) ||
						 kthread_should_stop(), HZ);
		spin_lock_irq(&pw->qlock);
		list = pw->queue;
		bio_list_init(&pw->queue);
		retry = pw->retry;
		bio_list_init(&pw->retry);
		spin_unlock_irq(&pw->qlock);

		mutex_lock(&pw->lock);
		while ((bio = bio_list_pop(&retry))) {  /* reads that failed below */
			u64 blk = u26_bio_sector(bio) / (PW_BS >> SECTOR_SHIFT);

			u26_bio_end(bio, pw->failed ? BLK_STS_IOERR :
					 pw_read_wait(pw, bio, blk, bio_sectors(bio) / (PW_BS >> SECTOR_SHIFT)));
		}
		while ((bio = bio_list_pop(&list)))
			pw_handle(pw, bio);
		if (pw->ndirty && time_after(jiffies, pw->first_dirty + PW_DIRTY_AGE * HZ))
			pw_flush_all(pw);
		mutex_unlock(&pw->lock);

		if (kthread_should_stop() && bio_list_empty(&pw->queue))
			break;
	}
	mutex_lock(&pw->lock);
	pw_flush_all(pw);
	mutex_unlock(&pw->lock);
	return 0;
}

static u26_submit_ret pw_submit_bio(struct bio *bio)
{
	struct pw_dev *pw = u26_bio_disk(bio)->private_data;
	unsigned long flags;

	bio = bio_split_to_limits(bio);
	if (!bio)
		return U26_SUBMIT_DONE;
	spin_lock_irqsave(&pw->qlock, flags);  /* callers may run with interrupts off */
	bio_list_add(&pw->queue, bio);
	spin_unlock_irqrestore(&pw->qlock, flags);
	wake_up(&pw->wq);
	return U26_SUBMIT_DONE;
}

#ifdef U26_MAKE_REQUEST
static U26_MKREQ_RET pw_make_request(struct request_queue *q, struct bio *bio)
{
	pw_submit_bio(bio);
	return U26_MKREQ_DONE;
}
#endif

/* last close (an unmount): everything to the disc */
static u26_release_ret pw_release(U26_RELEASE_ARGS)
{
#ifdef U26_RELEASE_INODE
	struct gendisk *disk = in->i_bdev->bd_disk;
#endif
	struct pw_dev *pw = disk->private_data;

	WRITE_ONCE(pw->stopping, true);         /* a disc taken out: 5 more minutes */
	mutex_lock(&pw->lock);
	if (pw_flush_all(pw))
		pr_err("pktwrite: %s: some packets could not be written\n", pw->lower_name);
	pw_order_close(pw);
	mutex_unlock(&pw->lock);
	return U26_RELEASE_DONE;
}

static const struct block_device_operations pw_fops = {
	.owner          = THIS_MODULE,
#ifndef U26_MAKE_REQUEST
	.submit_bio     = pw_submit_bio,
#endif
	.release        = pw_release,
};

#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 24)
static u26_end_io_ret pw_flushed(struct bio *bio U26_END_IO_ARG)
{
	struct u26_bio_wait *w = bio->bi_private;

	w->err = bio_err;
	complete(&w->done);
	U26_END_IO_DONE;
}

/* The block layer sends no empty bio there, and asks the queue of a disk of
 * its own for a function: ours goes straight to the thread. */
int udf26_issue_flush(struct block_device *b)
{
	struct u26_bio_wait w;
	struct bio *bio;

	if (b->bd_disk->fops != (void *)&pw_fops)
		return blkdev_issue_flush(b, NULL);
	bio = bio_alloc(GFP_KERNEL, 1);
	if (!bio)
		return -ENOMEM;
	init_completion(&w.done);
	w.err = 0;
	bio->bi_bdev = b;
	bio->bi_rw = WRITE | REQ_FLUSH;
	bio->bi_private = &w;
	bio->bi_end_io = pw_flushed;
	pw_submit_bio(bio);
	wait_for_completion(&w.done);
	bio_put(bio);
	return w.err;
}
#endif

/* ---------- devices ---------- */

static void pw_free(struct pw_dev *pw)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pw->scratch); i++)
		if (pw->scratch[i])
			__free_page(pw->scratch[i]);
	kvfree(pw->vbuf);
	if (pw->cbuf)
		memzero_explicit(pw->cbuf, PW_READ_BLOCKS * PW_BS);
	kfree(pw->cbuf);
	kfree(pw->ident);
	if (pw->tfm)
		crypto_free_sync_skcipher(pw->tfm);
	if (pw->lower_file)
		u26_lower_close(pw->lower_file, pw->lower_mode, pw);      /* gives up the exclusive claim now, not later */
	kfree(pw);
}

static int pw_add(const char *path, unsigned int want_packet, bool automatic,
		  const struct udf26_crypt *crypt, bool ro, dev_t *devt)
{
	struct queue_limits lim = { 0 };
	struct pw_dev *pw;
	u64 blocks;
	unsigned int i;
	int idx, err;

	for (idx = 0; idx < PW_MAX_DEVS && pw_devs[idx]; idx++)
		;
	if (idx == PW_MAX_DEVS)
		return -EBUSY;
	pw = kzalloc(sizeof(*pw), GFP_KERNEL);
	if (!pw)
		return -ENOMEM;
	pw->index = idx;
	pw->automatic = automatic;
	spin_lock_init(&pw->qlock);
	bio_list_init(&pw->queue);
	init_waitqueue_head(&pw->wq);
	mutex_init(&pw->lock);
	pw->dirty = RB_ROOT;
	pw->ro = ro;
	bio_list_init(&pw->retry);
	atomic_set(&pw->reads, 0);
	init_waitqueue_head(&pw->rwait);
	strscpy(pw->path, path, sizeof(pw->path));
	pw->want_packet = want_packet;

	/* NDELAY: the cdrom layer would refuse a write open of a DVD-RW or CD-RW
	 * (it knows only discs the drive writes in place); this module is what
	 * makes them writable */
	pw->lower_mode = BLK_OPEN_READ | (ro ? 0 : BLK_OPEN_WRITE) | BLK_OPEN_NDELAY | BLK_OPEN_EXCL;
	pw->lower_file = pw_open_lower(pw, path, 0, pw->lower_mode);
	if (IS_ERR(pw->lower_file)) {
		err = PTR_ERR(pw->lower_file);
		pw->lower_file = NULL;
		goto fail;
	}
	pw->lower = u26_lower_bdev(pw->lower_file);
	u26_bdev_name(pw->lower, pw->lower_name);
	err = -ENOTTY;
	if (!pw_optical(pw->lower)) {
		if (!crypt) {
			if (!automatic)
				pr_err("pktwrite: %s is not an optical drive\n", pw->lower_name);
			goto fail;
		}
		if (bdev_logical_block_size(pw->lower) > PW_BS) {
			pr_err("pktwrite: %s: sectors larger than %u bytes\n", pw->lower_name, PW_BS);
			goto fail;
		}
		pw->plain = true;               /* a disk or loop device: written in place */
		pw->no_verify = true;
		pw->packet = PAGE_SIZE / PW_BS;
	} else {
		err = pw_probe_medium(pw, want_packet, automatic, crypt != NULL);
		if (err)
			goto fail;
	}
	blocks = pw->in_order ? pw->seq_total : bdev_nr_sectors(pw->lower) / (PW_BS >> SECTOR_SHIFT);
	/* pw_wo_size may have made the disc below larger: before 6.x set_capacity
	 * does not reach the size of the device's inode, only the disk's, and the
	 * VAT, the last recorded block, would be left out (seen on 5.10) */
	if (!pw->in_order && get_capacity(pw->lower->bd_disk) / (PW_BS >> SECTOR_SHIFT) > blocks)
		blocks = get_capacity(pw->lower->bd_disk) / (PW_BS >> SECTOR_SHIFT);
	if (crypt) {
		err = -EINVAL;
		if (crypt->data_offset % PW_BS || crypt->sector_size < 512 || crypt->sector_size > PW_BS ||
		    PW_BS % crypt->sector_size || (crypt->key_size != 32 && crypt->key_size != 64) ||
		    crypt->data_offset / PW_BS >= blocks) {
			pr_err("pktwrite: %s: an encrypted area this module cannot map (offset %llu, unit %u)\n",
			       pw->lower_name, crypt->data_offset, crypt->sector_size);
			goto fail;
		}
		pw->tfm = crypto_alloc_sync_skcipher("xts(aes)", 0, 0);
		if (IS_ERR(pw->tfm)) {
			err = PTR_ERR(pw->tfm);
			pw->tfm = NULL;
			pr_err("pktwrite: xts(aes) is not available (%d)\n", err);
			goto fail;
		}
		err = crypto_sync_skcipher_setkey(pw->tfm, crypt->key, crypt->key_size);
		if (err)
			goto fail;
		pw->coff = crypt->data_offset / PW_BS;
		pw->cunit = crypt->sector_size;
		pw->ctweak = crypt->iv_tweak;
		blocks -= pw->coff;
		if (crypt->data_size && crypt->data_size / PW_BS < blocks)
			blocks = crypt->data_size / PW_BS;
	}
	err = -ENOMEM;
	if ((crypt || pw->in_order) && !(pw->cbuf = kmalloc(PW_READ_BLOCKS * PW_BS, GFP_KERNEL)))
		goto fail;
	pw_take_identity(pw);
	pw->npages = pw->packet * PW_BS / PAGE_SIZE;
	pw->max_dirty = max(PW_DIRTY_BYTES / (pw->packet * PW_BS), 1u);
	err = -ENOMEM;
	for (i = 0; i < pw->npages; i++)
		if (!(pw->scratch[i] = alloc_page(GFP_KERNEL)))
			goto fail;
	if (!(pw->vbuf = kvmalloc(pw->packet * PW_BS, GFP_KERNEL)))
		goto fail;

	lim.logical_block_size = PW_BS;
	lim.physical_block_size = PW_BS;
	lim.io_min = pw->packet * PW_BS;
	lim.io_opt = pw->packet * PW_BS;
	lim.max_hw_sectors = min_t(unsigned int, queue_max_hw_sectors(bdev_get_queue(pw->lower)),
				   PW_READ_BLOCKS * (PW_BS >> SECTOR_SHIFT));
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
	lim.features = pw->ro ? 0 : BLK_FEAT_WRITE_CACHE | BLK_FEAT_FUA;
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
	pw->disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	if (IS_ERR(pw->disk)) {
		err = PTR_ERR(pw->disk);
		pw->disk = NULL;
		goto fail;
	}
#else
	pw->disk = u26_alloc_disk(pw_make_request);
	if (!pw->disk)
		goto fail;
	blk_queue_logical_block_size(pw->disk->queue, lim.logical_block_size);
	blk_queue_physical_block_size(pw->disk->queue, lim.physical_block_size);
	blk_queue_io_min(pw->disk->queue, lim.io_min);
	blk_queue_io_opt(pw->disk->queue, lim.io_opt);
	blk_queue_max_hw_sectors(pw->disk->queue, lim.max_hw_sectors);
	if (!pw->ro)
		blk_queue_write_cache(pw->disk->queue, true, true);
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
	if (!pw->ro)
		blk_queue_write_cache(pw->disk->queue, true, true);
#endif
	pw->disk->major = pw_major;
	pw->disk->first_minor = idx;
	pw->disk->minors = 1;
	pw->disk->fops = (void *)&pw_fops;      /* (not a const pointer before 2.6.32) */
	pw->disk->private_data = pw;
	snprintf(pw->disk->disk_name, sizeof(pw->disk->disk_name), "pktwrite%d", idx);
	set_capacity(pw->disk, blocks * (PW_BS >> SECTOR_SHIFT));
	if (pw->ro)
		set_disk_ro(pw->disk, true);

	pw->thread = kthread_run(pw_thread, pw, "pktwrite%d", idx);
	if (IS_ERR(pw->thread)) {
		err = PTR_ERR(pw->thread);
		pw->thread = NULL;
		goto fail_disk;
	}
	if (automatic)                          /* used by the mount only: no udev probing */
		dev_set_uevent_suppress(disk_to_dev(pw->disk), 1);
	err = u26_add_disk(pw->disk);
	if (err) {
		kthread_stop(pw->thread);
		goto fail_disk;
	}
	pw_devs[idx] = pw;
	if (devt)
		*devt = disk_devt(pw->disk);
	pr_info("pktwrite%d: on %s, profile %04xh, packets of %u blocks from block %u, %llu blocks%s%s%s\n",
		idx, pw->lower_name, pw->profile, pw->packet, pw->offset, (unsigned long long)blocks,
		pw->in_order ? ", written in order" : "", pw->tfm ? ", encrypted" : "", pw->ro ? ", read-only" : "");
	return 0;

fail_disk:
	u26_put_disk(pw->disk, false);
fail:
	pw_free(pw);
	return err;
}

static int pw_remove(int idx)
{
	struct pw_dev *pw;

	if (idx < 0 || idx >= PW_MAX_DEVS || !(pw = pw_devs[idx]))
		return -ENXIO;
	if (u26_disk_openers(pw->disk))
		return -EBUSY;
	WRITE_ONCE(pw->stopping, true);
	del_gendisk(pw->disk);          /* waits for requests in flight to be queued */
	kthread_stop(pw->thread);       /* the thread writes what is left */
	pr_info("pktwrite%d: removed; %llu packets written, %llu blocks gathered, %llu packets read to fill in, %llu verified, %llu written again, disc gone %llu times, back %llu\n",
		idx, pw->packets_written, pw->blocks_gathered, pw->rmw_reads, pw->packets_verified, pw->rewrites,
		pw->absences, pw->comebacks);
	u26_put_disk(pw->disk, true);
	pw_devs[idx] = NULL;
	pw_free(pw);
	return 0;
}

/* ---------- /sys/class/pktwrite ---------- */

static ssize_t add_store(U26_CLASS_CONST struct class *c U26_CLASS_ATTR_ARG,
			 const char *buf, size_t count)
{
	char path[128];
	unsigned int packet = 0;
	int n, err;

	n = sscanf(buf, "%127s %u", path, &packet);
	if (n < 1)
		return -EINVAL;
	mutex_lock(&pw_ctl);
	err = pw_add(path, packet, false, NULL, false, NULL);
	mutex_unlock(&pw_ctl);
	return err ? err : count;
}

static ssize_t remove_store(U26_CLASS_CONST struct class *c U26_CLASS_ATTR_ARG,
			    const char *buf, size_t count)
{
	int idx, err;

	if (kstrtoint(buf, 10, &idx))
		return -EINVAL;
	mutex_lock(&pw_ctl);
	err = pw_remove(idx);
	mutex_unlock(&pw_ctl);
	return err ? err : count;
}

static ssize_t devices_show(U26_CLASS_CONST struct class *c U26_CLASS_ATTR_ARG, char *buf)
{
	int i, len = 0;

	mutex_lock(&pw_ctl);
	for (i = 0; i < PW_MAX_DEVS; i++) {
		struct pw_dev *pw = pw_devs[i];

		if (pw)
			len += sysfs_emit_at(buf, len, "pktwrite%d %s profile %04x packet %u written %llu gathered %llu filled %llu verified %llu rewritten %llu\n",
					     i, pw->lower_name, pw->profile, pw->packet,
					     pw->packets_written, pw->blocks_gathered, pw->rmw_reads,
					     pw->packets_verified, pw->rewrites);
	}
	mutex_unlock(&pw_ctl);
	return len;
}

static CLASS_ATTR_WO(add);
static CLASS_ATTR_WO(remove);
/* everything udf26top shows, one line per device, as key=value */
static ssize_t stats_show(U26_CLASS_CONST struct class *c U26_CLASS_ATTR_ARG, char *buf)
{
	int i, len = 0;

	mutex_lock(&pw_ctl);
	for (i = 0; i < PW_MAX_DEVS; i++) {
		struct pw_dev *pw = pw_devs[i];

		if (!pw)
			continue;
		len += sysfs_emit_at(buf, len,
				     "name=pktwrite%d lower=%s path=%s profile=%04x packet=%u ro=%d encrypted=%d state=%s "
				     "blocks=%llu dirty=%u max_dirty=%u written=%llu gathered=%llu filled=%llu verified=%llu "
				     "rewritten=%llu read=%llu absences=%llu comebacks=%llu error=%d\n",
				     i, pw->lower_name, pw->path, pw->profile, pw->packet, pw->ro, pw->tfm != NULL,
				     READ_ONCE(pw->failed) ? "failed" : READ_ONCE(pw->lower) ? "present" : "absent",
				     pw->disk ? (unsigned long long)(get_capacity(pw->disk) / (PW_BS >> SECTOR_SHIFT)) : 0ULL,
				     READ_ONCE(pw->ndirty), pw->max_dirty, READ_ONCE(pw->packets_written),
				     READ_ONCE(pw->blocks_gathered), READ_ONCE(pw->rmw_reads), READ_ONCE(pw->packets_verified),
				     READ_ONCE(pw->rewrites), READ_ONCE(pw->blocks_read), READ_ONCE(pw->absences),
				     READ_ONCE(pw->comebacks), READ_ONCE(pw->error));
	}
	mutex_unlock(&pw_ctl);
	return len;
}

static CLASS_ATTR_RO(devices);
static CLASS_ATTR_RO(stats);

#ifndef U26_CLASS_FILES
static struct attribute *pw_class_attrs[] = {
	&class_attr_add.attr,
	&class_attr_remove.attr,
	&class_attr_devices.attr,
	&class_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pw_class);

static struct class pw_class = {
	.name = "pktwrite",
	.class_groups = pw_class_groups,
};
#define pw_class_register() class_register(&pw_class)
#else
static struct class pw_class = {
	.name = "pktwrite",
#ifndef U26_NO_CLASS_OWNER
	.owner = THIS_MODULE,
#endif
};
static int pw_class_register(void)
{
	int err = class_register(&pw_class);

	if (err)
		return err;
	if ((err = class_create_file(&pw_class, &class_attr_add)) ||
	    (err = class_create_file(&pw_class, &class_attr_remove)) ||
	    (err = class_create_file(&pw_class, &class_attr_devices)) ||
	    (err = class_create_file(&pw_class, &class_attr_stats)))
		class_unregister(&pw_class);    /* its files go with it */
	return err;
}
#endif

/* ---------- for udf26 ---------- */

/*
 * Packet devices whose mount went away are removed here, not in kill_sb:
 * the unmount's last close of the device is deferred until kill_sb returns.
 */
static void pw_reap(struct work_struct *w);
static DECLARE_DELAYED_WORK(pw_reaper, pw_reap);

static void pw_reap(struct work_struct *w)
{
	static unsigned int tries;
	bool again = false;
	int i;

	mutex_lock(&pw_ctl);
	for (i = 0; i < PW_MAX_DEVS; i++)
		if (pw_devs[i] && pw_devs[i]->detaching && pw_remove(i) == -EBUSY)
			again = true;
	mutex_unlock(&pw_ctl);
	if (!again) {
		tries = 0;
	} else if (++tries == 600) {
		pr_err("pktwrite: a packet device is still open a minute after its unmount; see /sys/class/pktwrite/devices\n");
	} else if (tries < 600) {
		schedule_delayed_work(&pw_reaper, HZ / 10);
	}
}

/* the packet devices of unmounts that are done, gone before this returns */
static void pw_reap_now(void)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 32)
	/* Here, not waiting for the work queue: removing a disk waits for that
	 * same queue there, and the two would wait for each other. */
	cancel_delayed_work(&pw_reaper);
	pw_reap(NULL);
#else
	flush_delayed_work(&pw_reaper);
#endif
}

int udf26_pkt_attach(const char *path, dev_t *devt, const struct udf26_crypt *crypt, bool ro)
{
	dev_t d = 0;
	int err;

	if (u26_lookup_bdev(path, &d) || (!crypt && !pw_optical_number(d)))
		return -ENODEV;
	pw_reap_now();
	mutex_lock(&pw_ctl);
	err = pw_add(path, 0, true, crypt, ro, devt);
	mutex_unlock(&pw_ctl);
	return err;
}

bool udf26_pkt_detach(dev_t devt)
{
	bool ours = false;
	int i;

	if (MAJOR(devt) != pw_major)
		return false;
	mutex_lock(&pw_ctl);
	for (i = 0; i < PW_MAX_DEVS; i++)
		if (pw_devs[i] && pw_devs[i]->automatic && disk_devt(pw_devs[i]->disk) == devt)
			ours = pw_devs[i]->detaching = true;
	mutex_unlock(&pw_ctl);
#if LINUX_VERSION_CODE < KERNEL_VERSION(2, 6, 32)
	/* The device is closed already there: at once, as umount(8) detaches
	 * the loop device below when this returns. */
	if (ours)
		pw_reap_now();
#else
	if (ours)
		schedule_delayed_work(&pw_reaper, 0);
#endif
	return ours;
}

int udf26_pkt_init(void)
{
	int err = pw_bs_init();

	if (err)
		return err;
	pw_major = register_blkdev(0, "pktwrite");
	if (pw_major < 0) {
		pw_bs_exit();
		return pw_major;
	}
	err = pw_class_register();
	if (err) {
		unregister_blkdev(pw_major, "pktwrite");
		pw_bs_exit();
	}
	return err;
}

void udf26_pkt_exit(void)
{
	int i;

	mutex_lock(&pw_ctl);
	for (i = 0; i < PW_MAX_DEVS; i++)
		if (pw_devs[i])
			pw_remove(i);
	mutex_unlock(&pw_ctl);
	cancel_delayed_work_sync(&pw_reaper);   /* (after: it has nothing left to remove, see pw_reap_now) */
	class_unregister(&pw_class);
	unregister_blkdev(pw_major, "pktwrite");
	pw_bs_exit();
}
