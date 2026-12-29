#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "internal.h"

/*
 * printf family. One formatter (format()) writes through an out_t sink:
 * a FILE for printf/fprintf, a bounded buffer for snprintf.
 */

typedef struct
{
    void (*emit)(void *ctx, char c);
    void *ctx;
    int count;
} out_t;

static void out(out_t *o, char c)
{
    o->emit(o->ctx, c);
    o->count++;
}

static void pad(out_t *o, char c, int n)
{
    while (n-- > 0)
        out(o, c);
}

static void out_str(out_t *o, const char *s)
{
    for (; *s; s++)
        out(o, *s);
}

#define F_LEFT  0x01
#define F_ZERO  0x02
#define F_PLUS  0x04
#define F_SPACE 0x08
#define F_ALT   0x10

/* The sign character for a value, or 0. */
static char sign_char(int negative, int flags)
{
    return negative ? '-' : (flags & F_PLUS) ? '+' : (flags & F_SPACE) ? ' ' : 0;
}

/*
 * Lays out [sign][prefix][zeros]body with width padding. body_len counts
 * the characters print_body will produce.
 */
static void pad_before(out_t *o, char sign, const char *prefix, int body_len,
                       int zeros, int flags, int width, int zero_pad_ok)
{
    int len = body_len + zeros + (sign ? 1 : 0) + (int)strlen(prefix);

    if ((flags & F_ZERO) && !(flags & F_LEFT) && zero_pad_ok && width > len)
    {
        zeros += width - len;
        len = width;
    }

    if (!(flags & F_LEFT))
        pad(o, ' ', width - len);

    if (sign)
        out(o, sign);

    out_str(o, prefix);
    pad(o, '0', zeros);
}

static void pad_after(out_t *o, int printed, int flags, int width)
{
    if (flags & F_LEFT)
        pad(o, ' ', width - printed);
}

/* ------------------------------------------------------------------ */
/* Integers                                                            */
/* ------------------------------------------------------------------ */

static void format_number(out_t *o, unsigned long long value, int negative,
                          unsigned base, int upper, int flags, int width,
                          int precision, const char *prefix)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[24];
    int len = 0;

    if (!(value == 0 && precision == 0))
    {
        /* 32-bit division while the value fits (no __udivdi3 call). */
        while (value > 0xFFFFFFFFULL)
        {
            buf[len++] = digits[value % base];
            value /= base;
        }

        unsigned int v = (unsigned int)value;

        do
        {
            buf[len++] = digits[v % base];
            v /= base;
        } while (v);
    }

    /* '#' with %o: the first digit must be 0. */
    if (base == 8 && (flags & F_ALT) && (len == 0 || buf[len - 1] != '0') &&
        precision <= len)
        precision = len + 1;

    int zeros = precision > len ? precision - len : 0;
    int start = o->count;

    /* A precision disables '0' padding. */
    pad_before(o, sign_char(negative, flags), prefix, len, zeros, flags, width,
               precision < 0);

    while (len > 0)
        out(o, buf[--len]);

    pad_after(o, o->count - start, flags, width);
}

/* ------------------------------------------------------------------ */
/* Floating point                                                      */
/* ------------------------------------------------------------------ */

typedef union
{
    long double f;
    struct
    {
        unsigned long long mantissa;
        unsigned short sign_exp;
    } bits;
} ldbits_t;

/*
 * All the digits of a number, so that rounding is exact: every binary
 * fraction has a finite decimal one. The smallest long double has 11514.
 */
#define DECIMAL_WORDS 1290
#define WORD_BASE     1000000000u

typedef struct
{
    unsigned int words[DECIMAL_WORDS];  /* 9 digits each, the last ones first */
    int len;
    int digits;                         /* 0: the number is 0 */
    int e10;                            /* the first digit's place: 10^e10 */
} decimal_t;

static const unsigned int small_powers[] =
    { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000 };

static void multiply(decimal_t *d, unsigned int by)
{
    unsigned long long carry = 0;

    for (int i = 0; i < d->len; i++)
    {
        carry += (unsigned long long)d->words[i] * by;
        d->words[i] = (unsigned int)(carry % WORD_BASE);
        carry /= WORD_BASE;
    }

    if (carry)
        d->words[d->len++] = (unsigned int)carry;
}

static void count_digits(decimal_t *d)
{
    while (d->len > 0 && d->words[d->len - 1] == 0)
        d->len--;

    d->digits = 9 * d->len;

    if (d->len > 0)
    {
        for (int k = 8; d->words[d->len - 1] < small_powers[k]; k--)
            d->digits--;
    }
}

/* v >= 0, finite */
static void to_decimal(long double v, decimal_t *d)
{
    ldbits_t u;

    u.f = v;

    unsigned long long m = u.bits.mantissa;
    int e2 = u.bits.sign_exp & 0x7FFF;

    /* v = m * 2^e2; subnormal numbers have the exponent of the smallest normal ones. */
    e2 = (e2 ? e2 : 1) - 16383 - 63;
    d->len = 0;
    d->e10 = 0;

    if (m)
    {
        while (!(m & 1))
        {
            m >>= 1;
            e2++;
        }
    }

    for (; m; m /= WORD_BASE)
        d->words[d->len++] = (unsigned int)(m % WORD_BASE);

    /* m / 2^n = m * 5^n / 10^n */
    int places = e2 < 0 ? -e2 : 0;

    if (d->len == 0)
    {
        d->digits = 0;
        return;
    }

    for (; e2 >= 29; e2 -= 29)
        multiply(d, 1u << 29);

    if (e2 > 0)
        multiply(d, 1u << e2);

    for (; e2 <= -12; e2 += 12)
        multiply(d, 244140625u);

    for (; e2 < 0; e2++)
        multiply(d, 5);

    count_digits(d);
    d->e10 = d->digits - 1 - places;
}

/* The digit with i others after it */
static int digit_from_end(const decimal_t *d, int i)
{
    return i / 9 < d->len ? (int)(d->words[i / 9] / small_powers[i % 9] % 10) : 0;
}

/* The digit i, 0 being the first; zeros follow the last one. */
static char digit(const decimal_t *d, int i)
{
    return i >= 0 && i < d->digits ? (char)('0' + digit_from_end(d, d->digits - 1 - i)) : '0';
}

/*
 * Keeps the first keep digits: an exact half goes to the even digit, as in
 * glibc. Rounding can carry into a new leading digit (e10 + 1). keep < 0:
 * the number is below half of the last place, 0.
 */
static void round_decimal(decimal_t *d, int keep)
{
    if (keep >= d->digits)
        return;

    if (keep < 0)
    {
        d->digits = d->len = 0;
        return;
    }

    int drop = d->digits - keep, word = drop / 9, old = d->digits;
    int half = digit_from_end(d, drop - 1);
    int more = (drop - 1) % 9 ? d->words[(drop - 1) / 9] % small_powers[(drop - 1) % 9] != 0 : 0;

    for (int i = 0; i < (drop - 1) / 9 && !more; i++)
        more = d->words[i] != 0;

    int up = half > 5 || (half == 5 && (more || (keep > 0 && digit_from_end(d, drop) % 2 == 1)));

    for (int i = 0; i < word; i++)
        d->words[i] = 0;

    if (word == d->len)
        d->words[d->len++] = 0;

    d->words[word] -= d->words[word] % small_powers[drop % 9];

    for (unsigned int add = up ? small_powers[drop % 9] : 0; add; word++)
    {
        if (word == d->len)
            d->words[d->len++] = 0;

        d->words[word] += add;
        add = d->words[word] >= WORD_BASE;

        if (add)
            d->words[word] -= WORD_BASE;
    }

    count_digits(d);

    if (d->digits)
        d->e10 += d->digits - old;
}

/* Index of the last nonzero digit, or -1. */
static int last_nonzero(const decimal_t *d)
{
    for (int i = 0; i < d->digits; i++)
    {
        if (digit_from_end(d, i))
            return d->digits - 1 - i;
    }

    return -1;
}

static void print_fixed(out_t *o, const decimal_t *d, int prec, int alt)
{
    int top = d->e10 > 0 ? d->e10 : 0;

    for (int p = top; p >= 0; p--)
        out(o, digit(d, d->e10 - p));

    if (prec > 0 || alt)
        out(o, '.');

    for (int p = -1; p >= -prec; p--)
        out(o, digit(d, d->e10 - p));
}

static int exp_digits(int e)
{
    if (e < 0)
        e = -e;

    return e >= 1000 ? 4 : e >= 100 ? 3 : 2;
}

static void print_exp(out_t *o, const decimal_t *d, int prec, int alt, int upper)
{
    int e10 = d->e10;

    out(o, digit(d, 0));

    if (prec > 0 || alt)
        out(o, '.');

    for (int i = 1; i <= prec; i++)
        out(o, digit(d, i));

    out(o, upper ? 'E' : 'e');
    out(o, e10 < 0 ? '-' : '+');

    int e = e10 < 0 ? -e10 : e10;
    char buf[6];
    int len = 0;

    do
    {
        buf[len++] = (char)('0' + e % 10);
        e /= 10;
    } while (e);

    if (len < 2)
        buf[len++] = '0';

    while (len > 0)
        out(o, buf[--len]);
}

static void format_float(out_t *o, long double v, char conv, int flags,
                         int width, int prec)
{
    ldbits_t u;
    int upper = conv >= 'A' && conv <= 'Z';
    char c = (char)(conv | 0x20);      /* lower case */

    u.f = v;

    int negative = (u.bits.sign_exp & 0x8000) != 0;
    int alt = (flags & F_ALT) != 0;
    char sign = sign_char(negative, flags);
    int start = o->count;

    if (negative)
        v = -v;

    if (v != v || v - v != v - v)
    {
        /* NaN (v != v) or infinity (inf - inf is NaN). */
        const char *s = v != v ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");

        pad_before(o, sign, "", 3, 0, flags, width, 0);
        out_str(o, s);
        pad_after(o, o->count - start, flags, width);
        return;
    }

    if (prec < 0)
        prec = 6;

    decimal_t d;
    int style = c;      /* 'f' or 'e' */

    to_decimal(v, &d);

    if (c == 'g')
    {
        int p = prec == 0 ? 1 : prec;

        /* The exponent after rounding to p digits decides the style. */
        round_decimal(&d, p);

        if (d.e10 < p && d.e10 >= -4)
        {
            style = 'f';
            prec = p - 1 - d.e10;
        }
        else
        {
            style = 'e';
            prec = p - 1;
        }
    }
    else if (d.digits)
        round_decimal(&d, style == 'f' ? d.e10 + 1 + prec : prec + 1);

    /* %g drops trailing zeros (and a bare '.') unless '#'. */
    if (c == 'g' && !alt)
    {
        int last = last_nonzero(&d);

        if (style == 'f')
        {
            int frac = last >= 0 ? -(d.e10 - last) : 0;   /* decimals used */

            if (frac < 0)
                frac = 0;

            if (frac < prec)
                prec = frac;
        }
        else if (last < prec)
        {
            prec = last > 0 ? last : 0;
        }
    }

    int body;

    if (style == 'f')
        body = (d.e10 > 0 ? d.e10 + 1 : 1) + (prec > 0 || alt ? 1 + prec : 0);
    else
        body = 1 + (prec > 0 || alt ? 1 + prec : 0) + 2 + exp_digits(d.e10);

    pad_before(o, sign, "", body, 0, flags, width, 1);

    if (style == 'f')
        print_fixed(o, &d, prec, alt);
    else
        print_exp(o, &d, prec, alt, upper);

    pad_after(o, o->count - start, flags, width);
}

/* ------------------------------------------------------------------ */
/* The formatter                                                       */
/* ------------------------------------------------------------------ */

enum { LEN_INT, LEN_CHAR, LEN_SHORT, LEN_LONG, LEN_LLONG, LEN_SIZE, LEN_LDOUBLE };

static int format(out_t *o, const char *fmt, va_list ap)
{
    for (; *fmt; fmt++)
    {
        if (*fmt != '%')
        {
            out(o, *fmt);
            continue;
        }

        fmt++;

        int flags = 0;

        for (;; fmt++)
        {
            if (*fmt == '-')      flags |= F_LEFT;
            else if (*fmt == '0') flags |= F_ZERO;
            else if (*fmt == '+') flags |= F_PLUS;
            else if (*fmt == ' ') flags |= F_SPACE;
            else if (*fmt == '#') flags |= F_ALT;
            else break;
        }

        int width = 0;

        if (*fmt == '*')
        {
            width = va_arg(ap, int);

            if (width < 0)
            {
                flags |= F_LEFT;
                width = -width;
            }
            fmt++;
        }
        else
        {
            while (*fmt >= '0' && *fmt <= '9')
                width = width * 10 + (*fmt++ - '0');
        }

        int precision = -1;

        if (*fmt == '.')
        {
            fmt++;
            precision = 0;

            if (*fmt == '*')
            {
                precision = va_arg(ap, int);
                fmt++;

                if (precision < 0)
                    precision = -1;     /* as if none was given */
            }
            else
            {
                while (*fmt >= '0' && *fmt <= '9')
                    precision = precision * 10 + (*fmt++ - '0');
            }
        }

        int size = LEN_INT;

        for (;; fmt++)
        {
            if (*fmt == 'h')
                size = size == LEN_SHORT ? LEN_CHAR : LEN_SHORT;
            else if (*fmt == 'l')
                size = size == LEN_LONG ? LEN_LLONG : LEN_LONG;
            else if (*fmt == 'L' || *fmt == 'q')
                size = LEN_LDOUBLE;     /* also long long for integers */
            else if (*fmt == 'j')
                size = LEN_LLONG;
            else if (*fmt == 'z' || *fmt == 't')
                size = LEN_SIZE;
            else
                break;
        }

        /* 64 bits: long long, and on x86-64 also long, size_t and ptrdiff_t. */
        int wide = size == LEN_LLONG || size == LEN_LDOUBLE ||
                   (sizeof(long) == 8 && (size == LEN_LONG || size == LEN_SIZE));

        switch (*fmt)
        {
            case 'd':
            case 'i':
            {
                long long v;

                if (wide)
                    v = va_arg(ap, long long);
                else
                    v = va_arg(ap, int);

                if (size == LEN_CHAR)
                    v = (signed char)v;
                else if (size == LEN_SHORT)
                    v = (short)v;

                unsigned long long uv = v < 0 ? 0ull - (unsigned long long)v
                                              : (unsigned long long)v;

                format_number(o, uv, v < 0, 10, 0, flags, width, precision, "");
                break;
            }

            case 'u':
            case 'x':
            case 'X':
            case 'o':
            {
                unsigned long long v;

                if (wide)
                    v = va_arg(ap, unsigned long long);
                else
                    v = va_arg(ap, unsigned int);

                if (size == LEN_CHAR)
                    v = (unsigned char)v;
                else if (size == LEN_SHORT)
                    v = (unsigned short)v;

                unsigned base = *fmt == 'u' ? 10 : *fmt == 'o' ? 8 : 16;
                const char *prefix = "";

                if ((flags & F_ALT) && base == 16 && v != 0)
                    prefix = *fmt == 'X' ? "0X" : "0x";

                format_number(o, v, 0, base, *fmt == 'X',
                              flags & ~(F_PLUS | F_SPACE), width, precision, prefix);
                break;
            }

            case 'p':
                format_number(o, (unsigned long)va_arg(ap, void *), 0, 16, 0,
                              flags & ~(F_PLUS | F_SPACE), width, 8, "0x");
                break;

            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            {
                long double v;

                if (size == LEN_LDOUBLE)
                    v = va_arg(ap, long double);
                else
                    v = va_arg(ap, double);

                format_float(o, v, *fmt, flags, width, precision);
                break;
            }

            case 'c':
                if (!(flags & F_LEFT))
                    pad(o, ' ', width - 1);

                out(o, (char)va_arg(ap, int));

                if (flags & F_LEFT)
                    pad(o, ' ', width - 1);
                break;

            case 's':
            {
                const char *s = va_arg(ap, const char *);

                if (!s)
                    s = "(null)";

                int len = 0;

                while (s[len] && (precision < 0 || len < precision))
                    len++;

                if (!(flags & F_LEFT))
                    pad(o, ' ', width - len);

                for (int i = 0; i < len; i++)
                    out(o, s[i]);

                if (flags & F_LEFT)
                    pad(o, ' ', width - len);
                break;
            }

            case 'n':
            {
                void *p = va_arg(ap, void *);

                if (size == LEN_CHAR)
                    *(signed char *)p = (signed char)o->count;
                else if (size == LEN_SHORT)
                    *(short *)p = (short)o->count;
                else if (wide)
                    *(long long *)p = o->count;
                else
                    *(int *)p = o->count;
                break;
            }

            case '%':
                out(o, '%');
                break;

            case '\0':
                return o->count;

            default:
                out(o, '%');
                out(o, *fmt);
                break;
        }
    }

    return o->count;
}

/* ------------------------------------------------------------------ */
/* Front ends                                                          */
/* ------------------------------------------------------------------ */

static void emit_file(void *ctx, char c)
{
    fputc(c, ctx);
}

typedef struct
{
    char *buf;
    size_t size;
    size_t len;
} strbuf_t;

static void emit_string(void *ctx, char c)
{
    strbuf_t *sb = ctx;

    if (sb->len + 1 < sb->size)
        sb->buf[sb->len] = c;

    sb->len++;
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    out_t o = { emit_file, f, 0 };

    return format(&o, fmt, ap);
}

int vprintf(const char *fmt, va_list ap)
{
    return vfprintf(stdout, fmt, ap);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    strbuf_t sb = { buf, size, 0 };
    out_t o = { emit_string, &sb, 0 };

    int n = format(&o, fmt, ap);

    if (size > 0)
        buf[sb.len < size ? sb.len : size - 1] = '\0';

    return n;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
    return vsnprintf(buf, (size_t)-1 / 2, fmt, ap);
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(stdout, fmt, ap);
    va_end(ap);

    return n;
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(f, fmt, ap);
    va_end(ap);

    return n;
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);

    return n;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(buf, fmt, ap);
    va_end(ap);

    return n;
}
