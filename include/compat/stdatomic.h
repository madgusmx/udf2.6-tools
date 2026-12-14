/*
 * stdatomic.h - for compilers that have none (gcc before 4.9): what
 * udf2.6-tools uses of it, on the __sync built-ins of gcc 4.1 and later. Only
 * then is its directory in the include path (Makefile).
 *
 * The types are structures, so that an atomic variable used without these
 * functions does not compile. Every operation is a full barrier.
 */
#ifndef UDF_COMPAT_STDATOMIC_H
#define UDF_COMPAT_STDATOMIC_H

#include <stdint.h>

typedef struct { volatile int v; } atomic_bool;
typedef struct { volatile int v; } atomic_int;
typedef struct { volatile unsigned v; } atomic_uint;
typedef struct { volatile uint_fast32_t v; } atomic_uint_fast32_t;
typedef struct { volatile uint_fast64_t v; } atomic_uint_fast64_t;

#define memory_order_relaxed 0

/* (also from what is const here: nothing is changed) */
#define atomic_load(p) \
    __sync_val_compare_and_swap((__typeof__(&(p)->v))(uintptr_t)&(p)->v, 0, 0)
#define atomic_store(p, x) \
    do { __typeof__((p)->v) was_; \
         do was_ = atomic_load(p); \
         while (!__sync_bool_compare_and_swap(&(p)->v, was_, (x))); } while (0)
#define atomic_fetch_add(p, n) __sync_fetch_and_add(&(p)->v, (n))
#define atomic_fetch_sub(p, n) __sync_fetch_and_sub(&(p)->v, (n))
#define atomic_fetch_add_explicit(p, n, order) atomic_fetch_add(p, n)

#endif
