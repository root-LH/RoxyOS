/*
 * 64-bit integer runtime for i386 (what libgcc provides elsewhere).
 * gcc -m32 calls these for 64-bit '/' and '%', and the shift helpers are
 * here for compilers that do not inline 64-bit shifts (TCC).
 *
 * Nothing in this file may use 64-bit '/' or '%' itself. x86-64 has
 * instructions for all of this and calls none of it.
 */
#ifdef __i386__

typedef unsigned long long u64;
typedef long long s64;
typedef unsigned int u32;

/* Shifts by 0..63 (larger counts are undefined in C anyway). They come
   first: tcc calls them for the variable shifts further down, and a
   call before the definition would declare them as int f(). */

typedef union
{
    u64 all;
    struct { u32 lo, hi; } w;
} words_t;

u64 __ashldi3(u64 a, int b)
{
    words_t x = { a };

    if (b == 0)
        return a;

    if (b >= 32)
    {
        x.w.hi = x.w.lo << (b - 32);
        x.w.lo = 0;
    }
    else
    {
        x.w.hi = (x.w.hi << b) | (x.w.lo >> (32 - b));
        x.w.lo <<= b;
    }

    return x.all;
}

u64 __lshrdi3(u64 a, int b)
{
    words_t x = { a };

    if (b == 0)
        return a;

    if (b >= 32)
    {
        x.w.lo = x.w.hi >> (b - 32);
        x.w.hi = 0;
    }
    else
    {
        x.w.lo = (x.w.lo >> b) | (x.w.hi << (32 - b));
        x.w.hi >>= b;
    }

    return x.all;
}

s64 __ashrdi3(s64 a, int b)
{
    words_t x = { (u64)a };
    int hi = (int)x.w.hi;

    if (b == 0)
        return a;

    if (b >= 32)
    {
        x.w.lo = (u32)(hi >> (b - 32));
        x.w.hi = (u32)(hi >> 31);
    }
    else
    {
        x.w.lo = (x.w.lo >> b) | (x.w.hi << (32 - b));
        x.w.hi = (u32)(hi >> b);
    }

    return (s64)x.all;
}

/* (hi:lo) / d with hi < d, so the quotient fits 32 bits. */
static u32 div_64_32(u32 hi, u32 lo, u32 d, u32 *rem)
{
    u32 q, r;

    __asm__("divl %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(d));

    *rem = r;

    return q;
}

/* Leading zero bits (bsr; tcc has no __builtin_clz). Never called with 0. */
static int clz32(u32 x)
{
    u32 msb;

    __asm__("bsrl %1, %0" : "=r"(msb) : "rm"(x));

    return 31 - (int)msb;
}

u64 __udivmoddi4(u64 n, u64 d, u64 *rem)
{
    u32 n_hi = (u32)(n >> 32), n_lo = (u32)n;
    u32 d_hi = (u32)(d >> 32), d_lo = (u32)d;
    u64 q;

    if (d_hi == 0)
    {
        if (d_lo == 0)
        {
            /* Division by zero: trap like a 32-bit division would. */
            volatile u32 zero = 0;

            d_lo = 1 / zero;
        }

        /* Two 32-bit divisions: high word, then remainder:low word. */
        u32 r;
        u32 q_hi = n_hi / d_lo;
        u32 q_lo = div_64_32(n_hi % d_lo, n_lo, d_lo, &r);

        if (rem)
            *rem = r;

        return ((u64)q_hi << 32) | q_lo;
    }

    if (d > n)
    {
        if (rem)
            *rem = n;

        return 0;
    }

    /* d >= 2^32: the quotient fits 32 bits. Shift-and-subtract. */
    int shift = clz32(d_hi) - (n_hi ? clz32(n_hi) : 32);

    d <<= shift;
    q = 0;

    for (int i = 0; i <= shift; i++)
    {
        q <<= 1;

        if (n >= d)
        {
            n -= d;
            q |= 1;
        }

        d >>= 1;
    }

    if (rem)
        *rem = n;

    return q;
}

u64 __udivdi3(u64 n, u64 d)
{
    return __udivmoddi4(n, d, 0);
}

u64 __umoddi3(u64 n, u64 d)
{
    u64 r;

    __udivmoddi4(n, d, &r);

    return r;
}

/* Signed: divide magnitudes; the quotient is negative if the signs differ,
   the remainder takes the dividend's sign (C truncates toward zero). */
s64 __divdi3(s64 n, s64 d)
{
    int negative = (n < 0) != (d < 0);
    u64 q = __udivmoddi4(n < 0 ? 0 - (u64)n : (u64)n,
                         d < 0 ? 0 - (u64)d : (u64)d, 0);

    return negative ? (s64)(0 - q) : (s64)q;
}

s64 __moddi3(s64 n, s64 d)
{
    u64 r;

    __udivmoddi4(n < 0 ? 0 - (u64)n : (u64)n, d < 0 ? 0 - (u64)d : (u64)d, &r);

    return n < 0 ? (s64)(0 - r) : (s64)r;
}

s64 __divmoddi4(s64 n, s64 d, s64 *rem)
{
    s64 q = __divdi3(n, d);

    if (rem)
        *rem = n - q * d;

    return q;
}

#endif
