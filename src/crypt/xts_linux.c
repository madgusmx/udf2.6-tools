/*
 * xts_linux.c - AES-XTS from the Linux kernel (AF_ALG) or, where it has none
 * to give, our own (xts_soft.c); random bytes, passphrase input
 *
 * The kernel's xts(aes) uses the CPU's AES instructions where there are
 * some; no library is needed. One AF_ALG operation per encryption unit:
 * each unit has its own tweak.
 *
 * Part of udf2.6-tools. License: GPL-3.0.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

#include "udf_crypt.h"

/* linux/if_alg.h, as it is since 2.6.38: older systems have no such header */
#ifndef AF_ALG
#define AF_ALG 38
#endif
#ifndef SOL_ALG
#define SOL_ALG 279
#endif
enum { ALG_SET_KEY = 1, ALG_SET_IV = 2, ALG_SET_OP = 3, ALG_OP_DECRYPT = 0, ALG_OP_ENCRYPT = 1 };
struct alg_address { uint16_t family; uint8_t type[14]; uint32_t feat, mask; uint8_t name[64]; };
struct alg_iv { uint32_t ivlen; uint8_t iv[16]; };

struct udf_xts {
    int tfm, op;
    udf_xts_soft_t *soft;       /* not NULL: no AF_ALG here */
    pthread_mutex_t lock;
};

void udf_crypt_wipe(void *p, size_t n)
{
    volatile uint8_t *q = p;
    while (n--)
        *q++ = 0;
}

udf_xts_t *udf_xts_new(const uint8_t *key, size_t keylen, int *err)
{
    struct alg_address sa;
    udf_xts_t *x;

    *err = 0;
    if (keylen != 32 && keylen != 64) {
        *err = -EINVAL;
        return NULL;
    }
    x = calloc(1, sizeof(*x));
    if (!x) {
        *err = -ENOMEM;
        return NULL;
    }
    memset(&sa, 0, sizeof(sa));
    sa.family = AF_ALG;
    strcpy((char *)sa.type, "skcipher");
    strcpy((char *)sa.name, "xts(aes)");
    x->tfm = socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (x->tfm < 0 || bind(x->tfm, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        setsockopt(x->tfm, SOL_ALG, ALG_SET_KEY, key, (socklen_t)keylen) < 0 ||
        (x->op = accept4(x->tfm, NULL, NULL, SOCK_CLOEXEC)) < 0) {
        if (x->tfm >= 0)
            close(x->tfm);
        /* no AF_ALG in this kernel, no XTS, or not for this program */
        x->soft = malloc(sizeof(*x->soft));
        if (!x->soft) {
            *err = -ENOMEM;
            free(x);
            return NULL;
        }
        udf_xts_soft_key(x->soft, key, keylen);
        return x;
    }
    pthread_mutex_init(&x->lock, NULL);
    return x;
}

void udf_xts_free(udf_xts_t *x)
{
    if (!x)
        return;
    if (x->soft) {
        udf_crypt_wipe(x->soft, sizeof(*x->soft));
        free(x->soft);
        free(x);
        return;
    }
    close(x->op);
    close(x->tfm);
    pthread_mutex_destroy(&x->lock);
    free(x);
}

static int one_unit(udf_xts_t *x, int encrypt, uint64_t tweak, uint8_t *p, unsigned n)
{
    char cbuf[CMSG_SPACE(sizeof(uint32_t)) + CMSG_SPACE(sizeof(struct alg_iv))];
    struct msghdr msg;
    struct cmsghdr *cm;
    struct alg_iv *iv;
    uint32_t op = encrypt ? ALG_OP_ENCRYPT : ALG_OP_DECRYPT;
    struct iovec io = { p, n };
    ssize_t r;
    int i;

    memset(cbuf, 0, sizeof(cbuf));
    memset(&msg, 0, sizeof(msg));
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_ALG;
    cm->cmsg_type = ALG_SET_OP;
    cm->cmsg_len = CMSG_LEN(sizeof(uint32_t));
    memcpy(CMSG_DATA(cm), &op, sizeof(op));
    cm = CMSG_NXTHDR(&msg, cm);
    cm->cmsg_level = SOL_ALG;
    cm->cmsg_type = ALG_SET_IV;
    cm->cmsg_len = CMSG_LEN(sizeof(struct alg_iv));
    iv = (struct alg_iv *)(void *)CMSG_DATA(cm);
    iv->ivlen = 16;
    for (i = 0; i < 16; i++)                /* plain64: the sector number, little endian */
        iv->iv[i] = i < 8 ? (uint8_t)(tweak >> (8 * i)) : 0;
    if (sendmsg(x->op, &msg, 0) != (ssize_t)n)
        return -errno ? -errno : -EIO;
    r = read(x->op, p, n);
    return r == (ssize_t)n ? 0 : (r < 0 ? -errno : -EIO);
}

int udf_xts_crypt(udf_xts_t *x, int encrypt, uint64_t sector, unsigned unit, uint8_t *buf, size_t len)
{
    size_t off;
    int err = 0;

    if (unit < 512 || unit % 512 || len % unit)
        return -EINVAL;
    if (x->soft) {
        for (off = 0; off < len; off += unit)
            udf_xts_soft_unit(x->soft, encrypt, sector + off / 512, buf + off, unit);
        return 0;
    }
    pthread_mutex_lock(&x->lock);
    for (off = 0; off < len && !err; off += unit)
        err = one_unit(x, encrypt, sector + off / 512, buf + off, unit);
    pthread_mutex_unlock(&x->lock);
    return err;
}

/* Wait until the kernel has gathered enough randomness (never do without it:
 * the key is made of it). An idle machine gathers it from what people and
 * disks do, so when nothing moves, say so, and how it goes. */
static int wait_random(void)
{
    static int res = 1;                 /* once: what is read from urandom later lowers the count again */
    struct pollfd p = { .fd = open("/dev/random", O_RDONLY | O_CLOEXEC), .events = POLLIN };
    int last = -1, quiet = 0, said = 0, r;

    if (p.fd < 0 || res <= 0) {
        if (p.fd >= 0)
            close(p.fd);
        return res > 0 ? 0 : res;
    }
    while ((r = poll(&p, 1, 2000)) == 0 || (r < 0 && errno == EINTR)) {
        char b[16] = "";
        int fd, now = 0;

        if (r < 0)
            continue;
        if (udf_crypt_random_wait_s >= 0 && (said + 1) * 2 > udf_crypt_random_wait_s) {
            fprintf(stderr, "going on WITHOUT enough randomness (--low-entropy): this key is for tests only\n");
            close(p.fd);
            return res = -1;
        }
        fd = open("/proc/sys/kernel/random/entropy_avail", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (read(fd, b, sizeof(b) - 1) > 0)
                now = atoi(b);
            close(fd);
        }
        quiet = now > last && last >= 0 ? 0 : quiet + 1;
        last = now;
        if (!said)
            fprintf(stderr, "waiting for randomness to make the key (the system has been quiet): type on the\n"
                            "keyboard, move the mouse or use the disk\n");
        else if (quiet >= 5 && said % 5 == 0)
            fprintf(stderr, "still waiting: nothing moves (%d bits gathered)\n", now);
        said++;
    }
    if (said)
        fprintf(stderr, "enough randomness: going on\n");
    close(p.fd);
    return res = 0;
}

/* glibc has getrandom since 2.25, Linux since 3.17. Before: /dev/urandom,
 * once /dev/random says that the kernel has gathered enough to start. */
int udf_crypt_random(void *buf, size_t n)
{
    uint8_t *p = buf;
    int fd = -1, err = 0;

    while (n && !err) {
        ssize_t r = -1;

        errno = ENOSYS;
#ifdef SYS_getrandom
        if (fd < 0) {
            r = syscall(SYS_getrandom, p, n, 1);        /* GRND_NONBLOCK */
            if (r < 0 && errno == EAGAIN) {
                if (wait_random() == 0)
                    r = syscall(SYS_getrandom, p, n, 0);
                else
                    errno = ENOSYS;                     /* /dev/urandom, below */
            }
        }
#endif
        if (r < 0 && errno == ENOSYS && fd < 0) {
            wait_random();
            fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                return -errno;
        }
        if (fd >= 0)
            r = read(fd, p, n);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
        } else if (r == 0) {
            err = -EIO;
        } else if (errno != EINTR) {
            err = -errno;
        }
    }
    if (fd >= 0)
        close(fd);
    return err;
}

static int tty_line(const char *prompt, char *buf, size_t size)
{
    struct termios old, quiet;
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC), n = 0, echo_off;
    char ch;

    if (fd < 0)
        return -ENOTTY;
    if (write(fd, prompt, strlen(prompt)) < 0) { /* best effort */ }
    echo_off = tcgetattr(fd, &old) == 0;
    if (echo_off) {
        quiet = old;
        quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
        tcsetattr(fd, TCSAFLUSH, &quiet);
    }
    while (read(fd, &ch, 1) == 1 && ch != '\n' && ch != '\r')
        if ((size_t)n < size - 1)
            buf[n++] = ch;
    buf[n] = 0;
    if (echo_off)
        tcsetattr(fd, TCSAFLUSH, &old);
    if (write(fd, "\n", 1) < 0) { /* best effort */ }
    close(fd);
    return n;
}

int udf_crypt_read_pass(const char *keyfile, const char *prompt, int confirm, char *buf, size_t size)
{
    int n;

    if (keyfile) {
        int fd = strcmp(keyfile, "-") ? open(keyfile, O_RDONLY | O_CLOEXEC) : 0;
        ssize_t r;
        size_t got = 0;
        if (fd < 0)
            return -errno;
        while (got < size && (r = read(fd, buf + got, size - got)) > 0)
            got += (size_t)r;
        if (fd)
            close(fd);
        if (got == size)
            return -E2BIG;
        return (int)got;
    }
    n = tty_line(prompt, buf, size);
    if (n >= 0 && confirm) {
        char *again = malloc(size);
        int m;
        if (!again)
            return -ENOMEM;
        m = tty_line("Same passphrase again: ", again, size);
        if (m != n || memcmp(again, buf, (size_t)n))
            n = -EAGAIN;
        udf_crypt_wipe(again, size);
        free(again);
    }
    return n;
}
