#include <ctype.h>
#include <limits.h>
#include "util.h"

/*
 * uniq [-c] [-d] [-u] [-i] [-f fields] [-s chars] [-w chars] [input [output]]:
 * one of each run of equal lines (sort first to get all duplicates).
 *   -c  with the number of times before it
 *   -d  only the repeated ones, -u only those that are not
 *   -i  upper case = lower case
 *   -f, -s  compare after so many fields, then characters; -w at most so many
 */
static int counts, repeated, single, ignore_case;
static long skip_fields, skip_chars, width = -1;

/* The part of the line that is compared. */
static const char *part(const char *s, size_t len, size_t *out_len)
{
    const char *end = s + len;

    for (long n = skip_fields; n > 0 && s < end; n--)
    {
        while (s < end && isblank((unsigned char)*s))
            s++;
        while (s < end && !isblank((unsigned char)*s))
            s++;
    }

    s = end - s < skip_chars ? end : s + skip_chars;
    *out_len = width >= 0 && end - s > width ? (size_t)width : (size_t)(end - s);

    return s;
}

static int same(const char *a, size_t alen, const char *b, size_t blen)
{
    a = part(a, alen, &alen);
    b = part(b, blen, &blen);

    if (alen != blen)
        return 0;

    if (!ignore_case)
        return memcmp(a, b, alen) == 0;

    for (size_t i = 0; i < alen; i++)
    {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    }

    return 1;
}

static void show(const char *line, size_t len, unsigned long count)
{
    if (count == 0 || (repeated && count == 1) || (single && count > 1))
        return;

    if (counts)
        printf("%7lu ", count);

    fwrite(line, 1, len, stdout);
    putchar('\n');
}

int main(int argc, char **argv)
{
    int c;

    start("uniq");

    while ((c = getopt(argc, argv, "cduif:s:w:")) != -1)
    {
        switch (c)
        {
            case 'c': counts = 1; break;
            case 'd': repeated = 1; break;
            case 'u': single = 1; break;
            case 'i': ignore_case = 1; break;
            case 'f': skip_fields = number_arg(optarg, LONG_MAX); break;
            case 's': skip_chars = number_arg(optarg, LONG_MAX); break;
            case 'w': width = number_arg(optarg, LONG_MAX); break;
            default:  goto usage;
        }
    }

    if (argc - optind > 2)
        goto usage;

    const char *path = optind < argc ? argv[optind] : "-";
    FILE *in = open_input(path);

    if (!in)
        return 1;

    if (argc - optind == 2 && strcmp(argv[optind + 1], "-") != 0)
    {
        if (!freopen(argv[optind + 1], "w", stdout))
            fatal(1, argv[optind + 1]);

        setvbuf(stdout, NULL, _IOFBF, 4096);
    }

    char *line = NULL, *kept = NULL;
    size_t size = 0, kept_size = 0, kept_len = 0;
    unsigned long count = 0;
    long n;

    while ((n = getline(&line, &size, in)) >= 0)
    {
        size_t len = (size_t)n;

        if (len > 0 && line[len - 1] == '\n')
            len--;

        if (count && same(kept, kept_len, line, len))
        {
            count++;
            continue;
        }

        show(kept, kept_len, count);

        /* The new line is kept, the old buffer takes the next one. */
        char *t = kept;
        size_t ts = kept_size;

        kept = line;
        kept_size = size;
        kept_len = len;
        line = t;
        size = ts;
        count = 1;
    }

    show(kept, kept_len, count);

    return finish(close_input(in, path));

usage:
    fprintf(stderr, "Usage: uniq [-cdui] [-f fields] [-s chars] [-w chars] [input [output]]\n");
    return 1;
}
