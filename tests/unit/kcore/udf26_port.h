/* udf26_port.h for building the kernel module's portable core in userspace (tests). */
#ifndef UDF26_PORT_H
#define UDF26_PORT_H
#include <string.h>
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long s64;
typedef int s32;
static inline u64 u26_div(u64 a, u32 b) { return a / b; }
static inline u32 u26_mod(u64 a, u32 b) { return (u32)(a % b); }
static inline s64 u26_sdivmod(s64 a, s32 b, s32 *rem) { *rem = (s32)(a % b); return a / b; }
#endif
