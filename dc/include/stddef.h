/* ge007-dreamcast: stddef.h for IDO's preprocessor stage (types for GCC, SH-4 ILP32) */
#ifndef DC_STDDEF_H
#define DC_STDDEF_H
typedef unsigned int size_t;
typedef int ptrdiff_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
