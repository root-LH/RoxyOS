#ifndef _LIMITS_H
#define _LIMITS_H

/* char is signed, int is 32 bits, long 32 on i386 and 64 on x86-64, long long 64. */

#define CHAR_BIT    8
#define MB_LEN_MAX  1

#define SCHAR_MIN   (-128)
#define SCHAR_MAX   127
#define UCHAR_MAX   255
#define CHAR_MIN    SCHAR_MIN
#define CHAR_MAX    SCHAR_MAX

#define SHRT_MIN    (-32767 - 1)
#define SHRT_MAX    32767
#define USHRT_MAX   65535

#define INT_MIN     (-2147483647 - 1)
#define INT_MAX     2147483647
#define UINT_MAX    4294967295U

#ifdef __x86_64__
#define LONG_MIN    (-9223372036854775807L - 1)
#define LONG_MAX    9223372036854775807L
#define ULONG_MAX   18446744073709551615UL
#else
#define LONG_MIN    (-2147483647L - 1)
#define LONG_MAX    2147483647L
#define ULONG_MAX   4294967295UL
#endif

#define LLONG_MIN   (-9223372036854775807LL - 1)
#define LLONG_MAX   9223372036854775807LL
#define ULLONG_MAX  18446744073709551615ULL

#define SSIZE_MAX   LONG_MAX

/* Same values (and spelling) as abi.h, so both headers can be included. */
#define PATH_MAX 128
#define NAME_MAX 27

#endif
