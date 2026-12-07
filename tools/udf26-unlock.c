/*
 * udf26-unlock - mount an encrypted medium (LUKS2) with the udf26 kernel module
 *
 * Opens the LUKS2 header here, in userspace (passphrase from the terminal
 * or a key file, Argon2id), hands the volume key to the kernel in a logon
 * key (the kernel keeps it; no process can read it back), and mounts the
 * medium with -o key=udf26:UUID. The module decrypts below its packet
 * layer, so the drive keeps being driven by our code. The key is
 * invalidated once the mount has it.
 *
 *   udf26-unlock [--key-file FILE] [-o OPTIONS] DEVICE MOUNTPOINT
 *
 * An image file: attach it first (losetup -f --show disc.img).
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "udf_crypt.h"
#include "udf_dev.h"

#define KEY_SPEC_PROCESS_KEYRING (-2)
#define KEYCTL_INVALIDATE 21

/* what the module reads from the key (kernel/super.c, struct udf26_keyblob) */
struct keyblob {
    char     magic[8];
    uint32_t version, key_size, sector_size, reserved;
    uint64_t data_offset, data_size, iv_tweak;
    uint8_t  key[64];
};
_Static_assert(sizeof(struct keyblob) == 112, "the module's struct udf26_keyblob");

static void le32(uint32_t *d, uint32_t v)
{
    uint8_t *p = (uint8_t *)d;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void le64(uint64_t *d, uint64_t v)
{
    uint8_t *p = (uint8_t *)d;
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void usage(FILE *f)
{
    fprintf(f, "usage: udf26-unlock [--key-file FILE] [-o OPTIONS] DEVICE MOUNTPOINT\n"
               "Mount an encrypted medium (LUKS2, made by mkudf26 --encrypt or cryptsetup) with the\n"
               "udf26 kernel module. The passphrase is asked at the terminal unless --key-file\n"
               "(whole contents of FILE; - for standard input). OPTIONS: ro, and the module's.\n"
               "An image file: losetup -f --show IMAGE first, and give the loop device.\n");
}

int main(int argc, char **argv)
{
    const char *keyfile = NULL, *opts = "";
    int i;

    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--key-file") && i + 1 < argc)
            keyfile = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc)
            opts = argv[++i];
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) {
            printf("udf26-unlock %s\n", UDF_VERSION);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (argc - i != 2) {
        usage(stderr);
        return 2;
    }
    const char *dev = argv[i], *mnt = argv[i + 1];
    if (udf_dev_is_encrypted(dev) != 1) {
        fprintf(stderr, "udf26-unlock: %s is not encrypted (mount it with mount -i -t udf26)\n", dev);
        return 1;
    }
    if (udf_dev_unlock(dev, keyfile)) {
        fprintf(stderr, "udf26-unlock: %s: %s\n", dev, udf_dev_crypt_why());
        return 1;
    }
    udf_luks2_t l;
    if (udf_dev_volume_key(dev, &l)) {
        fprintf(stderr, "udf26-unlock: %s: no volume key\n", dev);
        return 1;
    }

    struct keyblob kb;
    memset(&kb, 0, sizeof(kb));
    memcpy(kb.magic, "UDF26KEY", 8);
    le32(&kb.version, 1);
    le32(&kb.key_size, l.key_size);
    le32(&kb.sector_size, l.sector_size);
    le64(&kb.data_offset, l.data_offset);
    le64(&kb.data_size, l.data_size);
    le64(&kb.iv_tweak, l.iv_tweak);
    memcpy(kb.key, l.key, l.key_size);
    char desc[64];
    snprintf(desc, sizeof(desc), "udf26:%s", l.uuid[0] ? l.uuid : "volume");
    udf_crypt_wipe(&l, sizeof(l));
    long key = syscall(SYS_add_key, "logon", desc, &kb, sizeof(kb), KEY_SPEC_PROCESS_KEYRING);
    udf_crypt_wipe(&kb, sizeof(kb));
    if (key < 0) {
        fprintf(stderr, "udf26-unlock: cannot hand the key to the kernel: %s\n", strerror(errno));
        return 1;
    }

    /* ro becomes a mount flag; the rest goes to the module */
    unsigned long flags = 0;
    char data[1024], *copy = strdup(opts), *save = NULL, *tok;
    int n = snprintf(data, sizeof(data), "key=%s", desc);
    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strcmp(tok, "ro"))
            flags |= MS_RDONLY;
        else if (!strcmp(tok, "rw"))
            flags &= ~(unsigned long)MS_RDONLY;
        else if (*tok)
            n += snprintf(data + n, sizeof(data) - (size_t)n, ",%s", tok);
    }
    free(copy);
    int err = mount(dev, mnt, "udf26", flags, data);
    int e = errno;
    syscall(SYS_keyctl, KEYCTL_INVALIDATE, key);
    if (err) {
        fprintf(stderr, "udf26-unlock: cannot mount %s on %s: %s%s\n", dev, mnt, strerror(e),
                e == ENODEV ? " (is the udf26 module loaded?)" : " (see dmesg)");
        return 1;
    }
    return 0;
}
