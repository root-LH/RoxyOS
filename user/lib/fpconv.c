/*
 * Floating point <-> 64-bit integer runtime for i386 (libgcc's names).
 * TCC calls all of these; gcc -m32 calls the unsigned ones. They live in
 * libc so programs from either compiler link against the same copy
 * (tcc's libtcc1.a then only holds alloca).
 *
 * Signed conversions are plain casts, which the compiler does inline with
 * the x87 (fild, fistp). Unsigned values at or above 2^63 are moved into
 * the signed range first. Out of range inputs give unspecified results,
 * as in C.
 */

typedef unsigned long long u64;
typedef long long s64;

#define TWO63 9223372036854775808.0L
#define TWO64 18446744073709551616.0L

/* Exact: long double has a 64-bit mantissa. */
long double __floatundixf(u64 a)
{
    long double r = (long double)(s64)a;

    if ((s64)a < 0)
        r += TWO64;

    return r;
}

/* One rounding, from the exact long double value. */
double __floatundidf(u64 a)
{
    return (double)__floatundixf(a);
}

float __floatundisf(u64 a)
{
    return (float)__floatundixf(a);
}

u64 __fixunsxfdi(long double a)
{
    if (a < TWO63)
        return (u64)(s64)a;

    return (u64)(s64)(a - TWO63) ^ 0x8000000000000000ULL;
}

u64 __fixunsdfdi(double a)
{
    return __fixunsxfdi(a);
}

u64 __fixunssfdi(float a)
{
    return __fixunsxfdi(a);
}

s64 __fixxfdi(long double a)
{
    return (s64)a;
}

s64 __fixdfdi(double a)
{
    return (s64)a;
}

s64 __fixsfdi(float a)
{
    return (s64)a;
}
