/*
 * pthread.h - Linux 2.0 (make COOP_THREADS=1): the cooperative threads of the
 * MS-DOS build (src/dos/include/pthread.h, src/dos/thread.c) in place of the
 * system's. Its LinuxThreads loses wake-ups on that kernel: a writer and the
 * program that waits for it both wait for ever.
 *
 * glibc's <sys/types.h> has the pthread types already, and its libc.a some
 * pthread functions: these are the same under names of their own.
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#ifndef UDF_COOP_PTHREAD_H
#define UDF_COOP_PTHREAD_H
#include <sys/types.h>
#include <time.h>
#define pthread_t udf_coop_t
#define pthread_attr_t udf_coop_attr_t
#define pthread_mutex_t udf_coop_mutex_t
#define pthread_mutexattr_t udf_coop_mutexattr_t
#define pthread_cond_t udf_coop_cond_t
#define pthread_condattr_t udf_coop_condattr_t
#define pthread_once_t udf_coop_once_t
#define pthread_key_t udf_coop_key_t
#define pthread_create udf_coop_create
#define pthread_join udf_coop_join
#define pthread_self udf_coop_self
#define pthread_equal udf_coop_equal
#define pthread_mutex_init udf_coop_mutex_init
#define pthread_mutex_destroy udf_coop_mutex_destroy
#define pthread_mutex_lock udf_coop_mutex_lock
#define pthread_mutex_trylock udf_coop_mutex_trylock
#define pthread_mutex_unlock udf_coop_mutex_unlock
#define pthread_condattr_init udf_coop_condattr_init
#define pthread_condattr_destroy udf_coop_condattr_destroy
#define pthread_condattr_setclock udf_coop_condattr_setclock
#define pthread_cond_init udf_coop_cond_init
#define pthread_cond_destroy udf_coop_cond_destroy
#define pthread_cond_wait udf_coop_cond_wait
#define pthread_cond_timedwait udf_coop_cond_timedwait
#define pthread_cond_signal udf_coop_cond_signal
#define pthread_cond_broadcast udf_coop_cond_broadcast
#define pthread_once udf_coop_once
#define pthread_key_create udf_coop_key_create
#define pthread_getspecific udf_coop_getspecific
#define pthread_setspecific udf_coop_setspecific
#include "../../src/dos/include/pthread.h"
#endif
