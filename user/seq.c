#include <ctype.h>
#include "util.h"

/*
 * seq [-w] [-s separator] [first [step]] last: the numbers from first
 * (default 1) to last. -w pads with zeros to the width of first or last. Decimal fractions
 * are exact: the numbers are whole multiples of the smallest place used.
 */
#define DIGITS_MAX 18

typedef struct
{
    int negative;
    char digits[DIGITS_MAX + 2];    /* without the '.' */
    int ndigits, places;            /* places: digits after the '.' */
} decimal_t;

static void bad(const char *s)
{
    fprintf(stderr, "seq: %s: bad number\n", s);
    exit(1);
}

static decimal_t parse(const char *s)
{
    decimal_t d = { 0, "", 0, 0 };
    const char *p = s;
    int seen = 0, point = 0;

    if (*p == '-' || *p == '+')
        d.negative = *p++ == '-';

    for (; *p; p++)
    {
        if (*p == '.' && !point)
        {
            point = 1;
            continue;
        }

        if (!isdigit((unsigned char)*p))
            bad(s);

        seen = 1;
        d.places += point;

        if (d.ndigits == 0 && *p == '0')
            continue;               /* leading zeros */

        if (d.ndigits == DIGITS_MAX)
            bad(s);

        d.digits[d.ndigits++] = *p;
    }

    if (!seen)
        bad(s);

    return d;
}

/* The number in units of 10^-places. */
static long long scale(const decimal_t *d, int places, const char *s)
{
    long long v = 0;
    int n = d->ndigits + places - d->places;

    if (d->ndigits && n > DIGITS_MAX)
        bad(s);

    for (int i = 0; i < n && d->ndigits; i++)
        v = v * 10 + (i < d->ndigits ? d->digits[i] - '0' : 0);

    return d->negative ? -v : v;
}

/* v (in units of 10^-places) with only shown of the places; returns the length. */
static int format(char *buf, size_t size, long long v, int places, int shown, int width)
{
    long long unit = 1;

    for (int i = shown; i < places; i++)
        v /= 10;

    for (int i = 0; i < shown; i++)
        unit *= 10;

    long long a = v < 0 ? -v : v;
    int whole = width - (v < 0) - (shown ? shown + 1 : 0);
    int n = snprintf(buf, size, "%s%0*lld", v < 0 ? "-" : "", whole > 1 ? whole : 1, a / unit);

    if (shown)
        n += snprintf(buf + n, size - (size_t)n, ".%0*lld", shown, a % unit);

    return n;
}

int main(int argc, char **argv)
{
    const char *separator = "\n";
    int equal_width = 0, i = 1;

    start("seq");

    /* Not getopt: -5 is a number. */
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && !isdigit((unsigned char)argv[i][1]) &&
           argv[i][1] != '.'; i++)
    {
        if (strcmp(argv[i], "--") == 0)
        {
            i++;
            break;
        }

        if (strcmp(argv[i], "-w") == 0)
            equal_width = 1;
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
            separator = argv[++i];
        else if (strncmp(argv[i], "-s", 2) == 0 && argv[i][2])
            separator = argv[i] + 2;
        else
            goto usage;
    }

    int count = argc - i;

    if (count < 1 || count > 3)
        goto usage;

    const char *first_arg = count > 1 ? argv[i] : "1";
    const char *step_arg = count > 2 ? argv[i + 1] : "1";
    const char *last_arg = argv[argc - 1];
    decimal_t first = parse(first_arg), step = parse(step_arg), last = parse(last_arg);
    int shown = first.places > step.places ? first.places : step.places;
    int places = last.places > shown ? last.places : shown;

    if (places > DIGITS_MAX)
        bad(last_arg);

    /* All below 10^18, so v + by below cannot overflow. */
    long long v = scale(&first, places, first_arg);
    long long by = scale(&step, places, step_arg);
    long long end = scale(&last, places, last_arg);
    char buf[64];
    int width = 0;

    if (by == 0)
    {
        fprintf(stderr, "seq: the step is 0\n");
        return 1;
    }

    if (equal_width && (by > 0 ? v <= end : v >= end))
    {
        int other = format(buf, sizeof(buf), end, places, shown, 0);

        width = format(buf, sizeof(buf), v, places, shown, 0);

        if (other > width)
            width = other;
    }

    for (int any = 0; ; any = 1, v += by)
    {
        if (by > 0 ? v > end : v < end)
        {
            if (any)
                putchar('\n');

            break;
        }

        if (any)
            fputs(separator, stdout);

        format(buf, sizeof(buf), v, places, shown, width);
        fputs(buf, stdout);

        if (ferror(stdout))
            break;
    }

    return finish(0);

usage:
    fprintf(stderr, "Usage: seq [-w] [-s separator] [first [step]] last\n");
    return 1;
}
