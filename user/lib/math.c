#include <math.h>
#include <stdint.h>

/*
 * Rounding and splitting work on the IEEE-754 bits (exact, no FPU state
 * involved); the rest uses single x87 instructions.
 */

typedef union
{
    double f;
    uint64_t i;
} dbits_t;

#define EXP_OF(i)   ((int)(((i) >> 52) & 0x7FF) - 0x3FF)
#define SIGN_BIT    0x8000000000000000ULL
#define FRAC_MASK   0x000FFFFFFFFFFFFFULL

int __signbit(double x)
{
    dbits_t u = { x };

    return (int)(u.i >> 63);
}

double fabs(double x)
{
    dbits_t u = { x };

    u.i &= ~SIGN_BIT;

    return u.f;
}

float fabsf(float x)
{
    return (float)fabs(x);
}

/*
 * Rounds toward zero (dir 0), toward -inf (dir -1) or +inf (dir 1) by
 * clearing the fraction bits below the binary point.
 */
static double round_bits(double x, int dir)
{
    dbits_t u = { x };
    int e = EXP_OF(u.i);
    int negative = (int)(u.i >> 63);

    if (e >= 52)
        return x;           /* already integral, or inf / NaN */

    if (e < 0)
    {
        /* |x| < 1 */
        if ((u.i & ~SIGN_BIT) == 0)
            return x;       /* +-0 */

        if (dir < 0 && negative)
            return -1.0;

        if (dir > 0 && !negative)
            return 1.0;

        return negative ? -0.0 : 0.0;
    }

    uint64_t m = FRAC_MASK >> e;

    if ((u.i & m) == 0)
        return x;

    /* Away from zero: carry into the integer part (and the exponent). */
    if ((dir < 0 && negative) || (dir > 0 && !negative))
        u.i += m;

    u.i &= ~m;

    return u.f;
}

double floor(double x)
{
    return round_bits(x, -1);
}

double ceil(double x)
{
    return round_bits(x, 1);
}

double trunc(double x)
{
    return round_bits(x, 0);
}

/* Halfway cases away from zero. */
double round(double x)
{
    double t = trunc(x);

    if (fabs(x - t) >= 0.5)
        t += x < 0 ? -1.0 : 1.0;

    return t;
}

double modf(double x, double *ip)
{
    double t = trunc(x);

    *ip = t;

    if (isinf(x))
        return x < 0 ? -0.0 : 0.0;

    return x - t;
}

double frexp(double x, int *exp)
{
    dbits_t u = { x };
    int e = (int)((u.i >> 52) & 0x7FF);

    if (e == 0)
    {
        if ((u.i & ~SIGN_BIT) == 0)
        {
            *exp = 0;
            return x;
        }

        /* Subnormal: scale into the normal range first. */
        x = frexp(x * 18446744073709551616.0, exp);  /* 2^64 */
        *exp -= 64;
        return x;
    }

    if (e == 0x7FF)
    {
        *exp = 0;
        return x;           /* inf, NaN */
    }

    *exp = e - 0x3FE;
    u.i = (u.i & ~(0x7FFULL << 52)) | (0x3FEULL << 52);

    return u.f;
}

/* ---- x87 ----------------------------------------------------------
 * Operands go through memory (fldt/fstpt) instead of gcc's "t"/"u" x87
 * stack constraints, which tcc does not have: the same file builds with
 * gcc on the host and with tcc inside RoxyOS (/usr/src/libc).
 */

long double ldexpl(long double x, int exp)
{
    long double r;
    long double n = exp;

    /* st0 = x, st1 = n -> st0 = x * 2^n */
    __asm__("fldt %2\n\t"
            "fldt %1\n\t"
            "fscale\n\t"
            "fstp %%st(1)\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(x), "m"(n));

    return r;
}

double ldexp(double x, int exp)
{
    return (double)ldexpl(x, exp);
}

double sqrt(double x)
{
    long double r, lx = x;

    __asm__("fldt %1\n\t"
            "fsqrt\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(lx));

    return (double)r;
}

double fmod(double x, double y)
{
    long double r, lx = x, ly = y;

    /* st0 = x, st1 = y. fprem reduces partially; repeat until C2
       (bit 10 of the status word) clears. */
    __asm__("fldt %2\n\t"
            "fldt %1\n\t"
            "1: fprem\n\t"
            "fnstsw %%ax\n\t"
            "testl $0x400, %%eax\n\t"
            "jnz 1b\n\t"
            "fstp %%st(1)\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(lx), "m"(ly) : "eax", "cc");

    return (double)r;
}

/* y * log2(x) */
static long double fyl2x(long double x, long double y)
{
    long double r;

    /* st0 = x, st1 = y -> y * log2(x), popped once */
    __asm__("fldt %2\n\t"
            "fldt %1\n\t"
            "fyl2x\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(x), "m"(y));

    return r;
}

static long double frndint(long double x)
{
    long double r;

    __asm__("fldt %1\n\t"
            "frndint\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(x));

    return r;
}

/* 2^x - 1 for -1 <= x <= 1 */
static long double f2xm1(long double x)
{
    long double r;

    __asm__("fldt %1\n\t"
            "f2xm1\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(x));

    return r;
}

/* 2^y */
static long double exp2l_(long double y)
{
    if (isnan(y))
        return y;

    if (y > 20000)
        return HUGE_VAL;

    if (y < -20000)
        return 0;

    long double n = frndint(y);

    return ldexpl(f2xm1(y - n) + 1.0L, (int)n);
}

double exp(double x)
{
    return (double)exp2l_((long double)x * 1.44269504088896340736L);  /* log2(e) */
}

double log(double x)
{
    if (x < 0 || isnan(x))
        return NAN;

    if (x == 0)
        return -HUGE_VAL;

    return (double)fyl2x(x, 0.693147180559945309417L);      /* ln(2) */
}

double log10(double x)
{
    if (x < 0 || isnan(x))
        return NAN;

    if (x == 0)
        return -HUGE_VAL;

    return (double)fyl2x(x, 0.301029995663981195214L);      /* log10(2) */
}

double pow(double x, double y)
{
    if (y == 0)
        return 1.0;

    if (isnan(x) || isnan(y))
        return NAN;

    /* Integer powers by squaring: exact for small results. */
    if (y == trunc(y) && fabs(y) < 2147483648.0)
    {
        long long n = (long long)y;
        int negative = n < 0;
        long double base = x, r = 1;

        if (negative)
            n = -n;

        for (; n; n >>= 1)
        {
            if (n & 1)
                r *= base;

            base *= base;
        }

        return (double)(negative ? 1 / r : r);
    }

    if (x < 0)
        return NAN;

    if (x == 0)
        return y > 0 ? 0.0 : HUGE_VAL;

    return (double)exp2l_(fyl2x(x, y));
}

/*
 * The processor's fsin and fcos take |x| < 2^63 and know pi to 66 bits, so
 * large angles lose precision: the whole turns come off here first, with
 * 2 pi as the sum of a double and what is missing from it.
 */
static long double reduce(double x)
{
    long double turns = frndint((long double)x / 6.283185307179586476925287L);

    if (fabs(x) < 3)
        return x;

    /* The first part has 33 bits: its product with turns below 2^31 is exact. */
    return ((x - turns * 6.2831853069365024566650390625L) - turns * 2.43084020260247704059e-10L);
}

double sin(double x)
{
    long double r, lx;

    if (!isfinite(x))
        return NAN;

    lx = reduce(x);

    __asm__("fldt %1\n\t"
            "fsin\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(lx));

    return (double)r;
}

double cos(double x)
{
    long double r, lx;

    if (!isfinite(x))
        return NAN;

    lx = reduce(x);

    __asm__("fldt %1\n\t"
            "fcos\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(lx));

    return (double)r;
}

double tan(double x)
{
    return sin(x) / cos(x);
}

double atan2(double y, double x)
{
    long double r, ly = y, lx = x;

    /* st0 = x, st1 = y -> the angle, popped once */
    __asm__("fldt %1\n\t"
            "fldt %2\n\t"
            "fpatan\n\t"
            "fstpt %0"
            : "=m"(r) : "m"(ly), "m"(lx));

    return (double)r;
}

double atan(double x)
{
    return atan2(x, 1);
}
