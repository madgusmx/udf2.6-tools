/*
 * pthread.h - MS-DOS (DJGPP): cooperative threads, enough for the UDF code.
 *
 * DOS runs one program on one processor and has no threads: these switch
 * only when a thread waits (a mutex held by another, a condition, a join, a
 * sleep), so the write cache's writer runs while the program waits for it,
 * as it does elsewhere. No preemption: nothing changes under a thread
 * between two waits. See src/dos/thread.c.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#pragma once
#include <time.h>

typedef struct udf_dos_thread *pthread_t;
typedef struct { int unused; } pthread_attr_t;
typedef struct { int locked; pthread_t owner; } pthread_mutex_t;
typedef struct { int unused; } pthread_mutexattr_t;
typedef struct { unsigned seq; int clock; } pthread_cond_t;
typedef struct { int clock; } pthread_condattr_t;
typedef int pthread_once_t;
typedef unsigned pthread_key_t;

#define PTHREAD_MUTEX_INITIALIZER { 0, 0 }
#define PTHREAD_COND_INITIALIZER  { 0, 0 }
#define PTHREAD_ONCE_INIT 0

int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int pthread_join(pthread_t t, void **ret);
pthread_t pthread_self(void);
int pthread_equal(pthread_t a, pthread_t b);

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a);
int pthread_mutex_destroy(pthread_mutex_t *m);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_trylock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);

int pthread_condattr_init(pthread_condattr_t *a);
int pthread_condattr_destroy(pthread_condattr_t *a);
int pthread_condattr_setclock(pthread_condattr_t *a, int clock);
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a);
int pthread_cond_destroy(pthread_cond_t *c);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until);
int pthread_cond_signal(pthread_cond_t *c);
int pthread_cond_broadcast(pthread_cond_t *c);

int pthread_once(pthread_once_t *o, void (*fn)(void));
int pthread_key_create(pthread_key_t *k, void (*destructor)(void *));
void *pthread_getspecific(pthread_key_t k);
int pthread_setspecific(pthread_key_t k, const void *v);

/* (not POSIX) let the other threads run: what a busy wait calls */
void udf_dos_yield(void);
