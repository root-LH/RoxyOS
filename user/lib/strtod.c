#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include "internal.h"

/*
 * Decimal and hexadecimal floating point parsing. The digits are gathered
 * into a 64-bit integer (and what does not fit into a second one) and scaled
 * once in long double (64-bit mantissa), which gets doubles right in all
 * but rare last-bit cases.
 */

long double __pow10l(int n)
{
    /* 10^(2^i); up to 1e16 these are exact. */
    static const long double powers[] =
    {
        1e1L, 1e2L, 1e4L, 1e8L, 1e16L, 1e32L, 1e64L, 1e128L,
        1e256L, 1e512L, 1e1024L, 1e2048L, 1e4096L,
    };
    long double r = 1;

    for (int i = 0; n > 0 && i < (int)(sizeof(powers) / sizeof(powers[0])); i++, n >>= 1)
    {
        if (n & 1)
            r *= powers[i];
    }

    return n > 0 ? HUGE_VAL : r;
}

/* Case-insensitive prefix match; returns the length of word, or 0. */
static int match_word(const char *s, const char *word)
{
    int i = 0;

    for (; word[i]; i++)
    {
        if (tolower((unsigned char)s[i]) != word[i])
            return 0;
    }

    return i;
}

static int hex_value(int c)
{
    if (isdigit(c))
        return c - '0';

    c = tolower(c);

    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Reads an exponent ("e-12", "p+3") at s if one is there. */
static const char *parse_exponent(const char *s, int marker, long *exp)
{
    if (tolower((unsigned char)*s) != marker)
        return s;

    const char *p = s + 1;
    int negative = 0;

    if (*p == '+' || *p == '-')
        negative = *p++ == '-';

    if (!isdigit((unsigned char)*p))
        return s;       /* "1e" is just "1" followed by "e" */

    long value = 0;

    for (; isdigit((unsigned char)*p); p++)
    {
        if (value < 100000)
            value = value * 10 + (*p - '0');
    }

    *exp = negative ? -value : value;

    return p;
}

/* 0x1.8p3: hex digits scaled by a power of two. */
static long double parse_hex(const char *s, const char **end)
{
    unsigned long long mant = 0;
    long shift = 0;     /* binary exponent from digits that did not fit or were fractional */
    int any = 0, dot = 0;

    for (;; s++)
    {
        if (*s == '.' && !dot)
        {
            dot = 1;
            continue;
        }

        int v = hex_value((unsigned char)*s);

        if (v < 0)
            break;

        any = 1;

        if (mant >> 60 == 0)
        {
            mant = mant * 16 + (unsigned)v;

            if (dot)
                shift -= 4;
        }
        else if (!dot)
        {
            shift += 4;     /* digit dropped: past 64 bits of precision */
        }
    }

    if (!any)
        return -1;

    long exp = 0;

    s = parse_exponent(s, 'p', &exp);
    *end = s;

    return ldexpl((long double)mant, (int)(shift + exp));
}

long double strtold(const char *str, char **end)
{
    const char *s = str;
    int negative = 0;
    long double value;

    while (isspace((unsigned char)*s))
        s++;

    if (*s == '+' || *s == '-')
        negative = *s++ == '-';

    int n;

    if ((n = match_word(s, "infinity")) || (n = match_word(s, "inf")))
    {
        value = HUGE_VAL;
        s += n;
        goto done;
    }

    if ((n = match_word(s, "nan")))
    {
        value = NAN;
        s += n;

        /* nan(chars) */
        if (*s == '(')
        {
            const char *p = s + 1;

            while (isalnum((unsigned char)*p) || *p == '_')
                p++;

            if (*p == ')')
                s = p + 1;
        }
        goto done;
    }

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        const char *hex_end;

        value = parse_hex(s + 2, &hex_end);

        if (value >= 0)
        {
            s = hex_end;
            goto done;
        }

        /* "0x" with no hex digits: just the "0". */
        value = 0;
        s++;
        goto done;
    }

    unsigned long long mant = 0;
    unsigned int low = 0;   /* the digits after those in mant */
    int digits = 0;         /* significant digits kept in mant and low */
    long exp10 = 0;
    int any = 0, dot = 0;

    for (;; s++)
    {
        if (*s == '.' && !dot)
        {
            dot = 1;
            continue;
        }

        if (!isdigit((unsigned char)*s))
            break;

        any = 1;

        if (mant == 0 && *s == '0')
        {
            if (dot)
                exp10--;    /* leading zeros after the point */
            continue;
        }

        if (digits < 19 + 8)
        {
            if (digits < 19)
                mant = mant * 10 + (unsigned)(*s - '0');
            else
                low = low * 10 + (unsigned)(*s - '0');

            digits++;

            if (dot)
                exp10--;
        }
        else if (!dot)
        {
            exp10++;        /* integer digit past the precision kept */
        }
    }

    if (!any)
    {
        /* No number at all. */
        if (end)
            *end = (char *)str;

        return 0;
    }

    long exp = 0;

    s = parse_exponent(s, 'e', &exp);
    exp10 += exp;

    long double m = mant;

    /* 2^64 has 20 digits: without the last ones it would not come out exact. */
    if (digits > 19)
        m = m * __pow10l(digits - 19) + low;

    if (mant == 0)
        value = 0;
    else if (exp10 > 5000)
        value = HUGE_VAL;
    else if (exp10 < -5000)
        value = 0;
    else if (exp10 >= 0)
        value = m * __pow10l((int)exp10);
    else if (exp10 >= -4900)
        value = m / __pow10l((int)-exp10);
    else
        value = m / __pow10l(4900) / __pow10l((int)(-exp10 - 4900));

    if (mant != 0 && (value == 0 || value == HUGE_VAL))
        errno = ERANGE;

done:
    if (end)
        *end = (char *)s;

    return negative ? -value : value;
}

double strtod(const char *s, char **end)
{
    long double v = strtold(s, end);
    double d = (double)v;

    /* In long double range but not in double's. */
    if ((d == 0 && v != 0) || (d - d != d - d && v - v == v - v))
        errno = ERANGE;

    return d;
}

float strtof(const char *s, char **end)
{
    long double v = strtold(s, end);
    float f = (float)v;

    if ((f == 0 && v != 0) || (f - f != f - f && v - v == v - v))
        errno = ERANGE;

    return f;
}

double atof(const char *s)
{
    return strtod(s, NULL);
}
