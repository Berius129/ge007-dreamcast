/* ge007-dreamcast: the N64 base types, for the SH-4 (ILP32 like the VR4300, so the same
   widths). Replaces the decomp's PR/ultratypes.h, whose non-N64 branch has indented
   #include lines IDO's preprocessor does not take as directives. */
#ifndef _ULTRA64_TYPES_H_
#define _ULTRA64_TYPES_H_

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed char s8;
typedef short s16;
typedef int s32;
typedef long long s64;
typedef volatile unsigned char vu8;
typedef volatile unsigned short vu16;
typedef volatile unsigned int vu32;
typedef volatile unsigned long long vu64;
typedef volatile signed char vs8;
typedef volatile short vs16;
typedef volatile int vs32;
typedef volatile long long vs64;
typedef float f32;
typedef double f64;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif

#include <stddef.h>
#include <stdint.h>
typedef int ssize_t;

#endif
