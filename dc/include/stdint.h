/* ge007-dreamcast: stdint.h for IDO's preprocessor stage. The SH-4 build is ILP32 like the
   N64, so the widths match; GCC compiles the preprocessed result with these as plain types. */
#ifndef DC_STDINT_H
#define DC_STDINT_H
typedef signed char int8_t;
typedef short int16_t;
typedef int int32_t;
typedef long long int64_t;
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef int intptr_t;
typedef unsigned int uintptr_t;
typedef long long intmax_t;
typedef unsigned long long uintmax_t;
#define INT8_MAX 127
#define INT16_MAX 32767
#define INT32_MAX 2147483647
#define UINT8_MAX 255
#define UINT16_MAX 65535
#define UINT32_MAX 0xFFFFFFFFU
#define UINTPTR_MAX 0xFFFFFFFFU
#endif
