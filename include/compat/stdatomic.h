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

#if defined(__i386__) && !defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_8)
/* compiled for a 486, which has no atomic operation of 8 bytes: one lock for all of them */
#include <sched.h>
__attribute__((weak)) volatile int udf_atomic8_lock = 0;    /* (without the 0, an error in gcc 3.2) */
static inline uint64_t udf_atomic8(volatile void *vp, int store, uint64_t add, uint64_t x)
{
    volatile uint64_t *p = (volatile uint64_t *)vp;
    uint64_t was;
    while (__sync_lock_test_and_set(&udf_atomic8_lock, 1))
        sched_yield();
    was = *p;
    if (store)
        *p = x;
    else if (add)
        *p = was + add;
    __sync_lock_release(&udf_atomic8_lock);
    return was;
}
#if __GNUC__ == 3 && __GNUC_MINOR__ < 1                          /* (SuSE 8.0) */
#define UDF_A8V(p, yes, no) (sizeof((p)->v) == 8 ? yes : no)
#define UDF_A8(p, yes, no) ((__typeof__((p)->v))UDF_A8V(p, yes, no))
#else
#define UDF_A8(p, yes, no) __builtin_choose_expr(sizeof((p)->v) == 8, yes, no)
#endif
#else
#define UDF_A8(p, yes, no) (no)
#define udf_atomic8(p, store, add, x) 0
#endif
#ifndef UDF_A8V
#define UDF_A8V UDF_A8
#endif
#define UDF_AP(p) ((volatile void *)(uintptr_t)&(p)->v)         /* (also from what is const here) */
#define UDF_AT(p) __typeof__(&(p)->v)

#define atomic_load(p) \
    UDF_A8(p, udf_atomic8(UDF_AP(p), 0, 0, 0), __sync_val_compare_and_swap((UDF_AT(p))UDF_AP(p), 0, 0))
#define atomic_fetch_add(p, n) \
    UDF_A8(p, udf_atomic8(UDF_AP(p), 0, (uint64_t)(n), 0), __sync_fetch_and_add(&(p)->v, (n)))
#define atomic_fetch_sub(p, n) \
    UDF_A8(p, udf_atomic8(UDF_AP(p), 0, -(uint64_t)(n), 0), __sync_fetch_and_sub(&(p)->v, (n)))
#define atomic_store(p, x) \
    UDF_A8V(p, (void)udf_atomic8(UDF_AP(p), 1, 0, (uint64_t)(x)), (void)udf_xchg(p, x))
/* (__sync_lock_test_and_set is an exchange on x86; a barrier before it makes it one everywhere) */
#define udf_xchg(p, x) (__sync_synchronize(), __sync_lock_test_and_set(&(p)->v, (x)))
#define atomic_fetch_add_explicit(p, n, order) atomic_fetch_add(p, n)

#endif
