#include <ctype.h>
#include "util.h"

/*
 * tr [-c] [-d] [-s] [-t] set1 [set2]: standard input to standard output,
 * the characters of set1 replaced by those at the same place in set2.
 *   -c (-C)  set1 is every character not in it
 *   -d       delete the characters of set1
 *   -s       of a run of the same character of the last set print one
 *   -t       cut set1 to the length of set2 (else set2's last one is repeated)
 * Sets: characters, a-z, \n \t \\ ... \ooo (octal), [:alpha:] and the other
 * classes, [=c=], and in set2 [c*n] and [c*] (as many as needed).
 */
#define SET_MAX 4096

typedef struct
{
    unsigned char c[SET_MAX];
    int len;
    int fill;               /* where "[c*]" stands, or -1 */
    unsigned char fill_char;
} set_t;

static void add(set_t *set, int c)
{
    if (set->len == SET_MAX)
    {
        fprintf(stderr, "tr: set too long\n");
        exit(1);
    }

    set->c[set->len++] = (unsigned char)c;
}

/* One character, with its escape, at *p. */
static int one_char(const char **p)
{
    int c = (unsigned char)*(*p)++;

    if (c != '\\' || !**p)
        return c;

    c = (unsigned char)*(*p)++;

    switch (c)
    {
        case 'a': return '\a';
        case 'b': return '\b';
        case 'f': return '\f';
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'v': return '\v';
    }

    if (c < '0' || c > '7')
        return c;

    int value = c - '0';

    for (int i = 0; i < 2 && **p >= '0' && **p <= '7' && value * 8 + **p - '0' < 256; i++)
        value = value * 8 + *(*p)++ - '0';

    return value;
}

static int add_class(set_t *set, const char *name, size_t len)
{
    static const struct { const char *name; int (*is)(int); } classes[] =
    {
        { "alnum", isalnum }, { "alpha", isalpha }, { "blank", isblank }, { "cntrl", iscntrl },
        { "digit", isdigit }, { "graph", isgraph }, { "lower", islower }, { "print", isprint },
        { "punct", ispunct }, { "space", isspace }, { "upper", isupper }, { "xdigit", isxdigit },
    };

    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
    {
        if (strlen(classes[i].name) != len || memcmp(classes[i].name, name, len) != 0)
            continue;

        for (int c = 0; c < 256; c++)
        {
            if (classes[i].is(c))
                add(set, c);
        }

        return 1;
    }

    return 0;
}

/* "[:class:]", "[=c=]", "[c*n]", "[c*]" at p: adds it and returns what follows, or NULL. */
static const char *bracket(set_t *set, const char *p, int second)
{
    if (p[1] == ':')
    {
        const char *end = strstr(p + 2, ":]");

        if (!end)
            return NULL;

        if (!add_class(set, p + 2, (size_t)(end - p - 2)))
        {
            fprintf(stderr, "tr: %s: unknown class\n", p);
            exit(1);
        }

        return end + 2;
    }

    if (p[1] == '=' && p[2] && p[3] == '=' && p[4] == ']')
    {
        add(set, (unsigned char)p[2]);
        return p + 5;
    }

    if (!second || !p[1])
        return NULL;

    const char *q = p + 1;
    int c = one_char(&q);

    if (*q != '*')
        return NULL;

    q++;

    char *end;
    long n = isdigit((unsigned char)*q) ? strtol(q, &end, *q == '0' ? 8 : 10) : (end = (char *)q, 0);

    if (*end != ']')
        return NULL;

    if (n == 0)
    {
        if (set->fill >= 0)
        {
            fprintf(stderr, "tr: only one [c*] can be used\n");
            exit(1);
        }

        set->fill = set->len;
        set->fill_char = (unsigned char)c;
    }

    while (n-- > 0)
        add(set, c);

    return end + 1;
}

static void parse_set(set_t *set, const char *p, int second)
{
    set->len = 0;
    set->fill = -1;

    while (*p)
    {
        const char *after = *p == '[' ? bracket(set, p, second) : NULL;

        if (after)
        {
            p = after;
            continue;
        }

        int from = one_char(&p), to = from;

        if (p[0] == '-' && p[1])
        {
            p++;
            to = one_char(&p);

            if (to < from)
            {
                fprintf(stderr, "tr: a range runs backwards\n");
                exit(1);
            }
        }

        for (int c = from; c <= to; c++)
            add(set, c);
    }
}

static void complement(set_t *set)
{
    char in[256] = { 0 };

    for (int i = 0; i < set->len; i++)
        in[set->c[i]] = 1;

    set->len = 0;

    for (int c = 0; c < 256; c++)
    {
        if (!in[c])
            add(set, c);
    }
}

/* Puts the characters of "[c*]" in, so that the set is len long. */
static void fill_set(set_t *set, int len)
{
    int n = len - set->len;

    if (set->fill < 0 || n <= 0 || len > SET_MAX)
        return;

    memmove(set->c + set->fill + n, set->c + set->fill, (size_t)(set->len - set->fill));
    memset(set->c + set->fill, set->fill_char, (size_t)n);
    set->len = len;
}

int main(int argc, char **argv)
{
    static set_t set1, set2;
    static unsigned char in[4096], out[4096];
    unsigned char map[256], drop[256] = { 0 }, squeeze[256] = { 0 };
    int invert = 0, delete = 0, squeezing = 0, truncate = 0, c;

    prog = "tr";

    while ((c = getopt(argc, argv, "cCdst")) != -1)
    {
        switch (c)
        {
            case 'c':
            case 'C': invert = 1; break;
            case 'd': delete = 1; break;
            case 's': squeezing = 1; break;
            case 't': truncate = 1; break;
            default:  goto usage;
        }
    }

    int sets = argc - optind;

    /* set2 is needed to translate, or for -d -s; -d alone has no use for it. */
    if (sets < 1 || sets > 2 || (sets == 1 && delete == squeezing) || (sets == 2 && delete && !squeezing))
        goto usage;

    parse_set(&set1, argv[optind], 0);

    if (invert)
        complement(&set1);

    for (c = 0; c < 256; c++)
        map[c] = (unsigned char)c;

    if (sets == 2)
    {
        parse_set(&set2, argv[optind + 1], 1);
        fill_set(&set2, set1.len);
    }

    if (sets == 2 && !delete)
    {
        if (set2.len == 0 && !truncate)
        {
            fprintf(stderr, "tr: the second set is empty\n");
            return 1;
        }

        for (int i = 0; i < set1.len; i++)
        {
            if (i < set2.len)
                map[set1.c[i]] = set2.c[i];
            else if (!truncate)
                map[set1.c[i]] = set2.c[set2.len - 1];
        }
    }

    for (int i = 0; delete && i < set1.len; i++)
        drop[set1.c[i]] = 1;

    const set_t *last = sets == 2 ? &set2 : &set1;

    for (int i = 0; squeezing && i < last->len; i++)
        squeeze[last->c[i]] = 1;

    int previous = -1;
    ssize_t n;

    while ((n = read(STDIN_FILENO, in, sizeof(in))) > 0)
    {
        size_t len = 0;

        for (ssize_t i = 0; i < n; i++)
        {
            if (drop[in[i]])
                continue;

            c = map[in[i]];

            if (squeeze[c] && c == previous)
                continue;

            out[len++] = (unsigned char)c;
            previous = c;
        }

        for (size_t done = 0; done < len; )
        {
            ssize_t w = write(STDOUT_FILENO, out + done, len - done);

            if (w <= 0)
                fatal(1, "write error");

            done += (size_t)w;
        }
    }

    if (n < 0)
        fatal(1, "read error");

    return 0;

usage:
    fprintf(stderr, "Usage: tr [-cst] set1 set2 | tr [-c] -d set1 | tr [-c] -s set1 | tr [-c] -ds set1 set2\n");
    return 1;
}
