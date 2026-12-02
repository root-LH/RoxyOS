/*
 * Floating point <-> 64-bit integer runtime for i386 (libgcc's names).
 * gcc -m32 calls the unsigned ones; tcc calls all of them, for every
 * float -> integer conversion (also to int). They live in libc so
 * programs from either compiler link against the same copy (tcc's
 * libtcc1.a then only holds alloca).
 *
 * float -> integer never uses a C cast here: under tcc a cast would call
 * these very functions. to_s64 does it with the x87 instead. integer ->
 * float casts from signed 64 bits are inline (fild) in both compilers.
 * Unsigned values at or above 2^63 are moved into the signed range first.
 * Out of range inputs give unspecified results, as in C.
 */

typedef unsigned long long u64;
typedef long long s64;

#define TWO63 9223372036854775808.0L
#define TWO64 18446744073709551616.0L

/* (s64)a, rounding toward zero as C requires (x87 rounding control 11). */
static s64 to_s64(long double a)
{
    unsigned short cw, trunc_cw;
    s64 r;

    __asm__ volatile("fnstcw %0" : "=m"(cw));
    trunc_cw = cw | 0x0C00;
    __asm__ volatile("fldcw %1\n\t"
                     "fldt %2\n\t"
                     "fistpll %0\n\t"
                     "fldcw %3"
                     : "=m"(r) : "m"(trunc_cw), "m"(a), "m"(cw));

    return r;
}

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
        return (u64)to_s64(a);

    return (u64)to_s64(a - TWO63) ^ 0x8000000000000000ULL;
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
    return to_s64(a);
}

s64 __fixdfdi(double a)
{
    return to_s64(a);
}

s64 __fixsfdi(float a)
{
    return to_s64(a);
}
