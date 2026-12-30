/*
 * thread.c - MS-DOS (DJGPP), and Linux 2.0 (UDF_COOP_THREADS): the
 * cooperative threads of src/dos/include/pthread.h.
 *
 * Every thread has a stack of its own; one runs until it waits, then the
 * next one that can go on runs (round robin). A wait is a loop that gives
 * the processor away until what it waits for is so: there are few threads
 * (the program and the write cache's writer), and DOS has nothing else to
 * run meanwhile.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#if defined(__DJGPP__) || defined(UDF_COOP_THREADS)

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STACK_BYTES (256 * 1024)
#define KEYS 8

struct udf_dos_thread {
    uint32_t sp;                        /* while it does not run */
    struct udf_dos_thread *next;        /* the ring of threads */
    void *(*fn)(void *);
    void *arg, *ret;
    int done, joined;
    void *stack;
    const void *keys[KEYS];
};

static struct udf_dos_thread main_thread = { 0, &main_thread, 0, 0, 0, 0, 0, 0, { 0 } };
static struct udf_dos_thread *cur = &main_thread;
static void (*key_free[KEYS])(void *);
static unsigned nkeys;

/* udf_dos_swap(&from->sp, to->sp): the registers a C call keeps, then the stack */
void udf_dos_swap(uint32_t *save, uint32_t sp);
#ifdef __DJGPP__
#define SWAP_SYM "_udf_dos_swap"            /* (COFF: C names start with _) */
#else
#define SWAP_SYM "udf_dos_swap"
#endif
__asm__(".text\n"
        ".globl " SWAP_SYM "\n"
        SWAP_SYM ":\n"
        "    pushl %ebp\n"
        "    pushl %ebx\n"
        "    pushl %esi\n"
        "    pushl %edi\n"
        "    movl 20(%esp), %eax\n"
        "    movl %esp, (%eax)\n"
        "    movl 24(%esp), %esp\n"
        "    popl %edi\n"
        "    popl %esi\n"
        "    popl %ebx\n"
        "    popl %ebp\n"
        "    ret\n");

void udf_dos_yield(void)
{
    struct udf_dos_thread *from = cur, *to = cur->next;

    while (to != from && to->done)
        to = to->next;
    if (to == from)
        return;
    cur = to;
    udf_dos_swap(&from->sp, to->sp);
}

static void start(void)
{
    cur->ret = cur->fn(cur->arg);
    cur->done = 1;
    for (unsigned k = 0; k < nkeys; k++)
        if (cur->keys[k] && key_free[k])
            key_free[k]((void *)cur->keys[k]);
    for (;;)
        udf_dos_yield();                /* never comes back: it is done */
}

int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    (void)a;
    struct udf_dos_thread *n = calloc(1, sizeof(*n));
    uint8_t *s = n ? malloc(STACK_BYTES) : NULL;
    if (!s) {
        free(n);
        return EAGAIN;
    }
    n->fn = fn;
    n->arg = arg;
    n->stack = s;
    /* as udf_dos_swap leaves a stack: edi, esi, ebx, ebp, then where it returns to */
    uint32_t *sp = (uint32_t *)(((uintptr_t)(s + STACK_BYTES) & ~(uintptr_t)15) - 32);
    sp[0] = sp[1] = sp[2] = sp[3] = 0;
    sp[4] = (uint32_t)(uintptr_t)start;
    sp[5] = 0;                          /* start's own return: never taken */
    n->sp = (uint32_t)(uintptr_t)sp;
    n->next = cur->next;
    cur->next = n;
    *t = n;
    return 0;
}

int pthread_join(pthread_t t, void **ret)
{
    if (!t || t == cur || t->joined)
        return EINVAL;
    while (!t->done)
        udf_dos_yield();
    t->joined = 1;
    if (ret)
        *ret = t->ret;
    struct udf_dos_thread *p = cur;     /* out of the ring */
    while (p->next != t)
        p = p->next;
    p->next = t->next;
    free(t->stack);
    free(t);
    return 0;
}

pthread_t pthread_self(void) { return cur; }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a)
{
    (void)a;
    m->locked = 0;
    m->owner = 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m) { return m->locked ? EBUSY : 0; }

int pthread_mutex_lock(pthread_mutex_t *m)
{
    if (m->locked && m->owner == cur)
        return EDEADLK;
    while (m->locked)
        udf_dos_yield();
    m->locked = 1;
    m->owner = cur;
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *m)
{
    if (m->locked)
        return EBUSY;
    m->locked = 1;
    m->owner = cur;
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m)
{
    if (!m->locked || m->owner != cur)
        return EPERM;
    m->locked = 0;
    m->owner = 0;
    return 0;
}

int pthread_condattr_init(pthread_condattr_t *a) { a->clock = CLOCK_REALTIME; return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
int pthread_condattr_setclock(pthread_condattr_t *a, int clock) { a->clock = clock; return 0; }

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a)
{
    c->seq = 0;
    c->clock = a ? a->clock : CLOCK_REALTIME;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }

#ifdef UDF_COOP_THREADS
#include <sys/select.h>
/* Linux: the other threads wait too (all of them in a loop like this one), or
 * are in a system call that blocks: a moment for the rest of the system */
static void rest(unsigned spins)
{
    if (spins % 64 == 63) {
        struct timeval tv = { 0, 2000 };
        select(0, NULL, NULL, NULL, &tv);
    }
}
#else
#define rest(spins) ((void)(spins))
#endif

static int wait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until)
{
    unsigned seq = c->seq, spins = 0;
    int err = 0;

    pthread_mutex_unlock(m);
    for (;;) {
        udf_dos_yield();
        if (c->seq != seq)
            break;
        rest(spins++);
        if (until) {
            struct timespec now;
            clock_gettime(c->clock, &now);
            if (now.tv_sec > until->tv_sec || (now.tv_sec == until->tv_sec && now.tv_nsec >= until->tv_nsec)) {
                err = ETIMEDOUT;
                break;
            }
        }
    }
    pthread_mutex_lock(m);
    return err;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return wait(c, m, NULL); }
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until) { return wait(c, m, until); }
/* every waiter wakes; each checks its own condition again, as POSIX asks */
int pthread_cond_signal(pthread_cond_t *c) { c->seq++; return 0; }
int pthread_cond_broadcast(pthread_cond_t *c) { c->seq++; return 0; }

int pthread_once(pthread_once_t *o, void (*fn)(void))
{
    if (!*o) {
        *o = 1;
        fn();
    }
    return 0;
}

int pthread_key_create(pthread_key_t *k, void (*destructor)(void *))
{
    if (nkeys == KEYS)
        return EAGAIN;
    key_free[nkeys] = destructor;
    *k = nkeys++;
    return 0;
}

void *pthread_getspecific(pthread_key_t k) { return k < KEYS ? (void *)cur->keys[k] : NULL; }

int pthread_setspecific(pthread_key_t k, const void *v)
{
    if (k >= KEYS)
        return EINVAL;
    cur->keys[k] = v;
    return 0;
}

#endif
