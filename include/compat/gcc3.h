/*
 * gcc3.h - for gcc before 4.1 (Debian 3.1), and for gcc before 4.3 on i386,
 * which may not make them there (SuSE's, for a 386): the __sync built-ins that
 * udf2.6-tools uses. Included by oldlibc.h, before anything else.
 */
#ifndef UDF_COMPAT_GCC3_H
#define UDF_COMPAT_GCC3_H

#if __GNUC__ < 4 || (__GNUC__ == 4 && __GNUC_MINOR__ < 1) || \
    (defined(__i386__) && __GNUC__ == 4 && __GNUC_MINOR__ < 3)
/* of 4 bytes, for i386 */
#if !defined(__i386__)
#error "udf2.6-tools: on this processor it takes gcc 4.1 or later"
#endif
static inline unsigned udf_xadd4(volatile void *p, unsigned n)
{
    __asm__ __volatile__("lock; xaddl %0, %1" : "+r" (n), "+m" (*(volatile unsigned *)p) : : "memory", "cc");
    return n;
}
static inline unsigned udf_xchg4(volatile void *p, unsigned n)
{
    __asm__ __volatile__("xchgl %0, %1" : "+r" (n), "+m" (*(volatile unsigned *)p) : : "memory");
    return n;
}
#define __sync_fetch_and_add(p, n) udf_xadd4(p, (unsigned)(n))
#define __sync_fetch_and_sub(p, n) udf_xadd4(p, 0u - (unsigned)(n))
#define __sync_lock_test_and_set(p, x) udf_xchg4(p, (unsigned)(x))
#define __sync_lock_release(p) ((void)udf_xchg4(p, 0))
#define __sync_val_compare_and_swap(p, a, b) udf_xadd4((volatile void *)(p), 0)         /* (only ever to read) */
static inline void udf_barrier(void)
{
    __asm__ __volatile__("lock; addl $0, (%%esp)" : : : "memory", "cc");
}
#define __sync_synchronize() udf_barrier()
#endif

#endif
