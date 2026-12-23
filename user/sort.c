#include <ctype.h>
#include <limits.h>
#include "util.h"

/*
 * sort [-bdfinrusmcCz] [-t c] [-k key]... [-o file] [file...]
 *   -n  by the number at the start    -r  reversed
 *   -f  upper case = lower case       -b  ignore leading blanks
 *   -d  only blanks, letters, digits  -i  only printable characters
 *   -u  one line of each equal set    -s  equal lines stay in input order
 *   -c  only check the order (exit code 1 if wrong), -C without a message
 *   -m  the inputs are sorted already (nothing special is done)
 *   -z  lines end in NUL, not '\n' (find -print0)
 *   -t  fields end at c, not between a non-blank and a blank
 *   -k  field[.char][bdfinr][,field[.char][bdfinr]] sort by that part (from 1)
 *   -o  output there; it may be one of the inputs
 * Everything is sorted in memory, bytes in ASCII order.
 */

typedef struct
{
    const char *s;
    size_t len;             /* without the newline */
} line_t;

typedef struct
{
    int skip_start, skip_end;               /* b */
    int dictionary, fold, printable, numeric, reverse;
} order_t;

typedef struct key
{
    long field, chr;                        /* start, from 0 */
    long end_field, end_chr;                /* end_field fields (and end_chr characters) in; -1: to the end */
    order_t order;
    int has_order;                          /* has letters of its own: the global ones do not count */
    struct key *next;
} key_t;

static order_t global;
static key_t *keys;
static int separator = -1;
static int unique, stable;
static char newline = '\n';

/* ---- Comparing ---------------------------------------------------- */

static const char *skip_blanks(const char *p, const char *end)
{
    while (p < end && isblank((unsigned char)*p))
        p++;

    return p;
}

/* From p past n fields. Without -t a field begins with the blanks before it. */
static const char *skip_fields(const char *p, const char *end, long n, int past_last)
{
    while (p < end && n-- > 0)
    {
        if (separator >= 0)
        {
            while (p < end && (unsigned char)*p != separator)
                p++;

            if (p < end && (n > 0 || past_last))
                p++;
        }
        else
        {
            p = skip_blanks(p, end);

            while (p < end && !isblank((unsigned char)*p))
                p++;
        }
    }

    return p;
}

static const char *forward(const char *p, const char *end, long n)
{
    return end - p < n ? end : p + n;
}

static line_t key_text(const line_t *l, const key_t *k)
{
    const char *end = l->s + l->len;
    const char *from = skip_fields(l->s, end, k->field, 1);
    const char *to = end;

    if (k->order.skip_start)
        from = skip_blanks(from, end);

    from = forward(from, end, k->chr);

    if (k->end_field >= 0)
    {
        to = skip_fields(l->s, end, k->end_field, k->end_chr > 0);

        if (k->end_chr > 0)
        {
            if (k->order.skip_end)
                to = skip_blanks(to, end);

            to = forward(to, end, k->end_chr);
        }
    }

    line_t text = { from, to > from ? (size_t)(to - from) : 0 };

    return text;
}

typedef struct
{
    int negative;
    const char *digits;     /* whole part without leading zeros */
    size_t ndigits;
    const char *fraction;   /* without trailing zeros */
    size_t nfraction;
} number_t;

static number_t parse_number(const line_t *t)
{
    const char *end = t->s + t->len;
    const char *p = skip_blanks(t->s, end);
    number_t n = { 0, 0, 0, 0, 0 };

    if (p < end && *p == '-')
    {
        n.negative = 1;
        p++;
    }

    while (p < end && *p == '0')
        p++;

    n.digits = p;

    while (p < end && isdigit((unsigned char)*p))
        p++;

    n.ndigits = (size_t)(p - n.digits);

    if (p < end && *p == '.')
    {
        n.fraction = ++p;

        while (p < end && isdigit((unsigned char)*p))
            p++;

        while (p > n.fraction && p[-1] == '0')
            p--;

        n.nfraction = (size_t)(p - n.fraction);
    }

    if (!n.ndigits && !n.nfraction)
        n.negative = 0;             /* -0, or no number at all: 0 */

    return n;
}

static int compare_bytes(const char *a, size_t alen, const char *b, size_t blen)
{
    size_t n = alen < blen ? alen : blen;
    int r = n ? memcmp(a, b, n) : 0;

    return r ? r : (alen > blen) - (alen < blen);
}

/* By digits, so numbers of any length work. */
static int compare_numbers(const line_t *a, const line_t *b)
{
    number_t x = parse_number(a), y = parse_number(b);
    int r;

    if (x.negative != y.negative)
        return x.negative ? -1 : 1;

    if (x.ndigits != y.ndigits)
        r = x.ndigits < y.ndigits ? -1 : 1;
    else
        r = compare_bytes(x.digits, x.ndigits, y.digits, y.ndigits);

    if (!r)
        r = compare_bytes(x.fraction, x.nfraction, y.fraction, y.nfraction);

    return x.negative ? -r : r;
}

/* The next character that counts, or -1 at the end. */
static int next_char(const char **p, const char *end, const order_t *o)
{
    while (*p < end)
    {
        int c = (unsigned char)*(*p)++;

        if (o->dictionary && !isalnum(c) && !isblank(c))
            continue;

        if (o->printable && !isprint(c))
            continue;

        return o->fold ? toupper(c) : c;
    }

    return -1;
}

static int compare_text(const line_t *a, const line_t *b, const order_t *o)
{
    int r;

    if (o->numeric)
    {
        r = compare_numbers(a, b);
    }
    else if (!o->dictionary && !o->printable && !o->fold)
    {
        r = compare_bytes(a->s, a->len, b->s, b->len);
    }
    else
    {
        const char *p = a->s, *q = b->s;
        int x, y;

        do
        {
            x = next_char(&p, a->s + a->len, o);
            y = next_char(&q, b->s + b->len, o);
        }
        while (x == y && x >= 0);

        r = x - y;
    }

    return o->reverse ? -r : r;
}

/* 0 if the lines are the same as far as the keys go. */
static int compare_keys(const line_t *a, const line_t *b)
{
    for (const key_t *k = keys; k; k = k->next)
    {
        line_t x = key_text(a, k), y = key_text(b, k);
        int r = compare_text(&x, &y, &k->order);

        if (r)
            return r;
    }

    return 0;
}

static int compare_lines(const line_t *a, const line_t *b)
{
    int r = compare_keys(a, b);

    if (r || unique || stable)
        return r;

    /* Equal keys: by the whole line. */
    r = compare_bytes(a->s, a->len, b->s, b->len);

    return global.reverse ? -r : r;
}

/* Merge sort (stable); tmp has room for n lines. */
static void sort_lines(line_t *v, line_t *tmp, size_t n)
{
    if (n < 2)
        return;

    size_t half = n / 2;

    sort_lines(v, tmp, half);
    sort_lines(v + half, tmp, n - half);

    if (compare_lines(&v[half - 1], &v[half]) <= 0)
        return;

    memcpy(tmp, v, half * sizeof(*v));

    size_t i = 0, j = half, out = 0;

    while (i < half && j < n)
        v[out++] = compare_lines(&tmp[i], &v[j]) <= 0 ? tmp[i++] : v[j++];

    while (i < half)
        v[out++] = tmp[i++];
}

/* ---- Input -------------------------------------------------------- */

static char *text;
static size_t text_len, text_size;

/* Adds a file to text, ending in a newline. */
static void read_file(const char *path)
{
    FILE *f = open_input(path);

    if (!f)
        exit(2);

    size_t begin = text_len, n;

    do
    {
        if (text_size - text_len < 4096)
        {
            text_size = text_size ? text_size * 2 : 16384;
            text = xrealloc(text, text_size);
        }

        n = fread(text + text_len, 1, text_size - text_len - 1, f);
        text_len += n;
    }
    while (n > 0);

    if (close_input(f, path))
        exit(2);

    if (text_len > begin && text[text_len - 1] != newline)
        text[text_len++] = newline;
}

static line_t *split_lines(size_t *count)
{
    size_t n = 0;

    for (size_t i = 0; i < text_len; i++)
        n += text[i] == newline;

    line_t *v = xrealloc(NULL, (n + 1) * sizeof(*v));
    char *p = text;

    for (size_t i = 0; i < n; i++)
    {
        char *end = memchr(p, newline, text_len - (size_t)(p - text));

        v[i].s = p;
        v[i].len = (size_t)(end - p);
        p = end + 1;
    }

    *count = n;
    return v;
}

/* ---- Options ------------------------------------------------------ */

/* Sets the option letter c. at_end: it stands after the ',' of a key. Returns 0 if unknown. */
static int set_order(order_t *o, int c, int at_start, int at_end)
{
    switch (c)
    {
        case 'b':
            o->skip_start |= at_start;
            o->skip_end |= at_end;
            break;
        case 'd': o->dictionary = 1; break;
        case 'f': o->fold = 1; break;
        case 'i': o->printable = 1; break;
        case 'n': o->numeric = 1; break;
        case 'r': o->reverse = 1; break;
        default:  return 0;
    }

    return 1;
}

static void bad_key(const char *s)
{
    fprintf(stderr, "sort: %s: bad key\n", s);
    exit(2);
}

static long key_number(const char **p, const char *whole, long min)
{
    char *end;

    if (!isdigit((unsigned char)**p))
        bad_key(whole);

    long n = strtol(*p, &end, 10);

    if (n < min)
        bad_key(whole);

    *p = end;
    return n;
}

static void add_key(const char *s)
{
    key_t *k = xrealloc(NULL, sizeof(*k));
    const char *p = s;

    memset(k, 0, sizeof(*k));
    k->end_field = -1;
    k->field = key_number(&p, s, 1) - 1;

    if (*p == '.')
    {
        p++;
        k->chr = key_number(&p, s, 1) - 1;
    }

    for (; *p && *p != ','; p++)
    {
        if (!set_order(&k->order, *p, 1, 0))
            bad_key(s);

        k->has_order = 1;
    }

    if (*p == ',')
    {
        p++;
        k->end_field = key_number(&p, s, 1);

        if (*p == '.')
        {
            p++;
            k->end_chr = key_number(&p, s, 0);
        }

        /* A character count is into the last field, not after it. */
        if (k->end_chr > 0)
            k->end_field--;

        for (; *p; p++)
        {
            if (!set_order(&k->order, *p, 0, 1))
                bad_key(s);

            k->has_order = 1;
        }
    }

    key_t **last = &keys;

    while (*last)
        last = &(*last)->next;

    *last = k;
}

static int check_order(const line_t *v, size_t n, const char *path, int quiet)
{
    for (size_t i = 1; i < n; i++)
    {
        int r = compare_lines(&v[i - 1], &v[i]);

        if (r < 0 || (r == 0 && !unique))
            continue;

        if (!quiet)
        {
            fprintf(stderr, "sort: %s:%lu: disorder: ", path, (unsigned long)i + 1);
            fwrite(v[i].s, 1, v[i].len, stderr);
            fputc('\n', stderr);
        }

        return 1;
    }

    return 0;
}

int main(int argc, char **argv)
{
    const char *output = NULL;
    int check = 0, c;

    start("sort");

    while ((c = getopt(argc, argv, "bdfinrusmcCzt:k:o:")) != -1)
    {
        if (set_order(&global, c, 1, 1))
            continue;

        switch (c)
        {
            case 'u': unique = 1; break;
            case 's': stable = 1; break;
            case 'm': break;
            case 'z': newline = '\0'; break;
            case 'c':
            case 'C': check = c; break;
            case 'k': add_key(optarg); break;
            case 'o': output = optarg; break;
            case 't':
                if (strcmp(optarg, "\\0") == 0)
                {
                    separator = 0;
                }
                else if (strlen(optarg) == 1)
                {
                    separator = (unsigned char)*optarg;
                }
                else
                {
                    fprintf(stderr, "sort: -t needs one character\n");
                    return 2;
                }
                break;
            default:
                fprintf(stderr, "Usage: sort [-bdfinrusmcCz] [-t char] [-k key]... [-o file] [file...]\n");
                return 2;
        }
    }

    if (!keys)
        add_key("1");

    for (key_t *k = keys; k; k = k->next)
    {
        if (!k->has_order)
            k->order = global;
    }

    const char *first = optind < argc ? argv[optind] : "-";

    if (check && argc - optind > 1)
    {
        fprintf(stderr, "sort: -%c takes one file\n", check);
        return 2;
    }

    if (optind >= argc)
        read_file("-");

    for (int i = optind; i < argc; i++)
        read_file(argv[i]);

    size_t n;
    line_t *v = split_lines(&n);

    if (check)
        return check_order(v, n, first, check == 'C');

    sort_lines(v, xrealloc(NULL, (n / 2 + 1) * sizeof(*v)), n);

    /* Only now, when the inputs have been read. */
    if (output && !freopen(output, "w", stdout))
        fatal(2, output);

    if (output)
        setvbuf(stdout, NULL, _IOFBF, 4096);

    for (size_t i = 0; i < n; i++)
    {
        if (unique && i > 0 && compare_keys(&v[i - 1], &v[i]) == 0)
            continue;

        fwrite(v[i].s, 1, v[i].len + 1, stdout);    /* with its newline */
    }

    return finish(0) ? 2 : 0;
}
