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

/*
 * Significant digits produced; the rest print as zeros. 17 identify any
 * double, and the long double arithmetic below is good to about 19.
 */
#define MAX_DIGITS 17

typedef union
{
    long double f;
    struct
    {
        unsigned long long mantissa;
        unsigned short sign_exp;
    } bits;
} ldbits_t;

/* v > 0, finite: v = w * 10^e10 with 1 <= w < 10. */
static long double normalize(long double v, int *e10)
{
    ldbits_t u;

    u.f = v;

    int e2 = (u.bits.sign_exp & 0x7FFF) - 16383;
    /* floor(e2 * log10(2)), close enough to need a step or two below. */
    int e = e2 >= 0 ? e2 * 30103 / 100000 : -((-e2 * 30103 + 99999) / 100000);

    if (e > 0)
        v /= __pow10l(e);
    else if (e < -4000)
        v = v * __pow10l(4000) * __pow10l(-e - 4000);
    else if (e < 0)
        v *= __pow10l(-e);

    while (v >= 10)
    {
        v /= 10;
        e++;
    }

    while (v < 1)
    {
        v *= 10;
        e--;
    }

    *e10 = e;

    return v;
}

/*
 * The first ndig significant digits of w * 10^*e10 (normalized), rounded
 * at the last one: an exact half goes to the even digit, as in glibc.
 * At most MAX_DIGITS are stored; the ones after print as zeros. Rounding
 * can carry into a new leading digit (*e10 + 1). Returns the digits stored.
 */
static int gen_digits(long double w, int ndig, char *d, int *e10)
{
    if (ndig < 0)
        return 0;       /* below half of the last place: rounds to zero */

    int n = ndig < MAX_DIGITS ? ndig : MAX_DIGITS;

    for (int i = 0; i < n; i++)
    {
        int digit = (int)w;

        if (digit > 9)
            digit = 9;

        d[i] = (char)('0' + digit);
        w = (w - digit) * 10;
    }

    int odd = n > 0 && (d[n - 1] - '0') % 2 == 1;

    if (w > 5 || (w == 5 && (odd || n < ndig)))
    {
        int i = n - 1;

        while (i >= 0 && d[i] == '9')
            d[i--] = '0';

        if (i >= 0)
        {
            d[i]++;
        }
        else
        {
            /* 99.9 -> 100: one more leading digit. */
            d[0] = '1';

            if (n == 0)
                n = 1;

            (*e10)++;
        }
    }

    return n;
}

/* Digit at decimal position p (10^p) of digits d[0..n) whose first one is at 10^e10. */
static char digit_at(const char *d, int n, int e10, int p)
{
    int i = e10 - p;

    return (i >= 0 && i < n) ? d[i] : '0';
}

/* Index of the last nonzero digit, or -1. */
static int last_nonzero(const char *d, int n)
{
    while (n > 0 && d[n - 1] == '0')
        n--;

    return n - 1;
}

static void print_fixed(out_t *o, const char *d, int n, int e10, int prec, int alt)
{
    int top = e10 > 0 ? e10 : 0;

    for (int p = top; p >= 0; p--)
        out(o, digit_at(d, n, e10, p));

    if (prec > 0 || alt)
        out(o, '.');

    for (int p = -1; p >= -prec; p--)
        out(o, digit_at(d, n, e10, p));
}

static int exp_digits(int e)
{
    if (e < 0)
        e = -e;

    return e >= 1000 ? 4 : e >= 100 ? 3 : 2;
}

static void print_exp(out_t *o, const char *d, int n, int e10, int prec, int alt, int upper)
{
    out(o, n > 0 ? d[0] : '0');

    if (prec > 0 || alt)
        out(o, '.');

    for (int i = 1; i <= prec; i++)
        out(o, i < n ? d[i] : '0');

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

    char d[MAX_DIGITS + 1];
    int e10 = 0;
    long double w = 0;

    if (v != 0)
        w = normalize(v, &e10);

    int style = c;      /* 'f' or 'e' */
    int n;

    if (c == 'g')
    {
        int p = prec == 0 ? 1 : prec;
        int x = e10;

        /* The exponent after rounding to p digits decides the style. */
        n = v != 0 ? gen_digits(w, p, d, &x) : 0;

        if (x < p && x >= -4)
        {
            style = 'f';
            prec = p - 1 - x;
        }
        else
        {
            style = 'e';
            prec = p - 1;
        }
    }

    if (v == 0)
    {
        n = 0;
        e10 = 0;
    }
    else if (style == 'f')
    {
        n = gen_digits(w, e10 + 1 + prec, d, &e10);
    }
    else
    {
        n = gen_digits(w, prec + 1, d, &e10);
    }

    /* %g drops trailing zeros (and a bare '.') unless '#'. */
    if (c == 'g' && !alt)
    {
        int last = last_nonzero(d, n);

        if (style == 'f')
        {
            int frac = last >= 0 ? -(e10 - last) : 0;   /* decimals used */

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
        body = (e10 > 0 ? e10 + 1 : 1) + (prec > 0 || alt ? 1 + prec : 0);
    else
        body = 1 + (prec > 0 || alt ? 1 + prec : 0) + 2 + exp_digits(e10);

    pad_before(o, sign, "", body, 0, flags, width, 1);

    if (style == 'f')
        print_fixed(o, d, n, e10, prec, alt);
    else
        print_exp(o, d, n, e10, prec, alt, upper);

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
