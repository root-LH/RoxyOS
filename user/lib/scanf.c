#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <ctype.h>
#include <string.h>

/*
 * sscanf over a string. Conversions: %d %i %u %o %x %X %p %c %s %[...] %n
 * %%, and %f %e %g %E %G %a (via strtold). '*' suppresses the store, a
 * width limits the characters read. Sizes: hh h l ll j z t L (q = ll).
 *
 * Returns the number of stored conversions, or EOF if the input ended
 * before the first conversion.
 */

enum { SZ_CHAR, SZ_SHORT, SZ_INT, SZ_LONG, SZ_LLONG, SZ_LDOUBLE, SZ_SIZE };

/* Longest number text taken at once (more digits than any value needs). */
#define NUM_MAX 127

static void store_int(va_list *ap, int size, unsigned long long v)
{
    switch (size)
    {
    case SZ_CHAR:   *va_arg(*ap, signed char *) = (signed char)v; break;
    case SZ_SHORT:  *va_arg(*ap, short *) = (short)v; break;
    case SZ_LONG:   *va_arg(*ap, long *) = (long)v; break;
    case SZ_LLONG:  *va_arg(*ap, long long *) = (long long)v; break;
    case SZ_SIZE:   *va_arg(*ap, size_t *) = (size_t)v; break;
    default:        *va_arg(*ap, int *) = (int)v; break;
    }
}

/* Is c in the scanset [set, set_end)? (the text between '[' or '^' and ']') */
static int in_set(const char *set, const char *set_end, int invert, unsigned char c)
{
    for (const char *p = set; p < set_end; p++)
    {
        /* a-z is a range; a '-' first or last is itself. */
        if (p + 2 < set_end && p[1] == '-')
        {
            if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2])
                return !invert;

            p += 2;
            continue;
        }

        if (c == (unsigned char)*p)
            return !invert;
    }

    return invert;
}

int vsscanf(const char *str, const char *fmt, va_list ap_in)
{
    const unsigned char *s = (const unsigned char *)str;
    const unsigned char *f = (const unsigned char *)fmt;
    int count = 0;
    va_list ap;

    va_copy(ap, ap_in);

    while (*f)
    {
        /* Whitespace in the format matches any amount, including none. */
        if (isspace(*f))
        {
            while (isspace(*f))
                f++;
            while (isspace(*s))
                s++;
            continue;
        }

        if (*f != '%' || f[1] == '%')
        {
            if (*f == '%')
            {
                f++;
                while (isspace(*s))
                    s++;
            }

            if (*s != *f)
                goto done;

            s++;
            f++;
            continue;
        }

        f++;

        int suppress = 0;

        if (*f == '*')
        {
            suppress = 1;
            f++;
        }

        int width = 0;

        while (isdigit(*f))
            width = width * 10 + (*f++ - '0');

        int size = SZ_INT;

        switch (*f)
        {
        case 'h':
            f++;
            size = SZ_SHORT;
            if (*f == 'h') { f++; size = SZ_CHAR; }
            break;
        case 'l':
            f++;
            size = SZ_LONG;
            if (*f == 'l') { f++; size = SZ_LLONG; }
            break;
        case 'q': case 'j': f++; size = SZ_LLONG; break;
        case 'z': case 't': f++; size = SZ_SIZE; break;
        case 'L': f++; size = SZ_LDOUBLE; break;
        }

        int conv = *f++;

        if (conv == 0)
            goto done;

        if (conv == 'n')
        {
            if (!suppress)
                store_int(&ap, size, (unsigned long long)(s - (const unsigned char *)str));
            continue;
        }

        /* Every conversion but %c and %[ skips leading whitespace. */
        if (conv != 'c' && conv != '[')
            while (isspace(*s))
                s++;

        if (*s == 0)
        {
            /* Input failure: EOF if nothing was converted yet. */
            if (count == 0)
                count = EOF;
            goto done;
        }

        switch (conv)
        {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p':
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
        {
            /* Copy at most width characters, then let strto* find the number. */
            char buf[NUM_MAX + 1];
            int n = width && width < NUM_MAX ? width : NUM_MAX;
            int len = 0;

            while (len < n && s[len] && !isspace(s[len]))
            {
                buf[len] = (char)s[len];
                len++;
            }

            buf[len] = 0;

            char *end;

            if (strchr("fFeEgGaA", conv))
            {
                long double v = strtold(buf, &end);

                if (end == buf)
                    goto done;

                if (!suppress)
                {
                    if (size == SZ_LDOUBLE)
                        *va_arg(ap, long double *) = v;
                    else if (size == SZ_LONG)
                        *va_arg(ap, double *) = (double)v;
                    else
                        *va_arg(ap, float *) = (float)v;
                }
            }
            else
            {
                int base = conv == 'd' || conv == 'u' ? 10 :
                           conv == 'i' ? 0 : conv == 'o' ? 8 : 16;
                unsigned long long v;

                if (conv == 'd' || conv == 'i')
                    v = (unsigned long long)strtoll(buf, &end, base);
                else
                    v = strtoull(buf, &end, base);

                if (end == buf)
                    goto done;

                if (!suppress)
                {
                    if (conv == 'p')
                        *va_arg(ap, void **) = (void *)(uintptr_t)v;
                    else
                        store_int(&ap, size, v);
                }
            }

            s += end - buf;
            break;
        }

        case 'c':
        {
            int n = width ? width : 1;
            char *out = suppress ? 0 : va_arg(ap, char *);

            for (int i = 0; i < n; i++)
            {
                if (!*s)
                    goto done;

                if (out)
                    out[i] = (char)*s;
                s++;
            }
            break;
        }

        case 's':
        case '[':
        {
            const char *set = 0, *set_end = 0;
            int invert = 0;

            if (conv == '[')
            {
                if (*f == '^')
                {
                    invert = 1;
                    f++;
                }

                set = (const char *)f;

                /* A ']' right after '[' or '[^' is part of the set. */
                if (*f == ']')
                    f++;

                while (*f && *f != ']')
                    f++;

                if (!*f)
                    goto done;

                set_end = (const char *)f++;
            }

            char *out = suppress ? 0 : va_arg(ap, char *);
            int len = 0;

            while (*s && (!width || len < width))
            {
                if (conv == 's' ? isspace(*s) : !in_set(set, set_end, invert, *s))
                    break;

                if (out)
                    out[len] = (char)*s;
                len++;
                s++;
            }

            if (len == 0)
                goto done;

            if (out)
                out[len] = 0;
            break;
        }

        default:
            goto done;
        }

        if (!suppress)
            count++;
    }

done:
    va_end(ap);

    return count;
}

int sscanf(const char *str, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int r = vsscanf(str, fmt, ap);
    va_end(ap);

    return r;
}
