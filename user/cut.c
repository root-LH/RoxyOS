#include <limits.h>
#include <ctype.h>
#include "util.h"

/*
 * cut -b list | -c list | -f list [-d char] [-s] [file...]: parts of each line.
 *   -b, -c  bytes (characters are bytes here)
 *   -f      fields, separated by a tab or the -d character; a line without
 *           one is printed whole, or not at all with -s
 * A list is numbers and ranges from 1: 1,3-5,8- or -2. The parts come out
 * in the order of the line, each once.
 */
typedef struct { long from, to; } range_t;

static range_t *ranges;
static int nranges;
static int delimiter = '\t', only_delimited;

static void bad_list(const char *s)
{
    fprintf(stderr, "cut: %s: bad list\n", s);
    exit(1);
}

static void parse_list(const char *s)
{
    const char *p = s;

    for (;;)
    {
        range_t r = { 1, LONG_MAX };
        char *end;
        int has_from = isdigit((unsigned char)*p);

        if (has_from)
        {
            r.from = r.to = strtol(p, &end, 10);
            p = end;
        }

        if (*p == '-')
        {
            p++;
            r.to = LONG_MAX;

            if (isdigit((unsigned char)*p))
            {
                r.to = strtol(p, &end, 10);
                p = end;
            }
            else if (!has_from)
            {
                bad_list(s);
            }
        }
        else if (!has_from)
        {
            bad_list(s);
        }

        if (r.from < 1 || r.to < r.from)
            bad_list(s);

        ranges = xrealloc(ranges, (size_t)(nranges + 1) * sizeof(*ranges));
        ranges[nranges++] = r;

        if (!*p)
            return;

        if (*p++ != ',')
            bad_list(s);
    }
}

static int selected(long n)
{
    for (int i = 0; i < nranges; i++)
    {
        if (n >= ranges[i].from && n <= ranges[i].to)
            return 1;
    }

    return 0;
}

static void cut_bytes(const char *line, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        if (selected((long)i + 1))
            putchar(line[i]);
    }

    putchar('\n');
}

static void cut_fields(const char *line, size_t len)
{
    const char *p = line, *end = line + len;
    int printed = 0;

    if (!memchr(line, delimiter, len))
    {
        if (!only_delimited)
        {
            fwrite(line, 1, len, stdout);
            putchar('\n');
        }

        return;
    }

    for (long n = 1; ; n++)
    {
        const char *stop = memchr(p, delimiter, (size_t)(end - p));

        if (!stop)
            stop = end;

        if (selected(n))
        {
            if (printed)
                putchar(delimiter);

            fwrite(p, 1, (size_t)(stop - p), stdout);
            printed = 1;
        }

        if (stop == end)
            break;

        p = stop + 1;
    }

    putchar('\n');
}

static int cut_file(const char *path, int fields)
{
    FILE *f = open_input(path);
    char *line = NULL;
    size_t size = 0;
    long n;

    if (!f)
        return 1;

    while ((n = getline(&line, &size, f)) >= 0)
    {
        size_t len = (size_t)n;

        if (len > 0 && line[len - 1] == '\n')
            len--;

        if (fields)
            cut_fields(line, len);
        else
            cut_bytes(line, len);
    }

    free(line);
    return close_input(f, path);
}

int main(int argc, char **argv)
{
    int mode = 0, delimiter_given = 0, status = 0, c;

    start("cut");

    while ((c = getopt(argc, argv, "b:c:f:d:sn")) != -1)
    {
        switch (c)
        {
            case 'b':
            case 'c':
            case 'f':
                if (mode)
                    goto usage;

                mode = c;
                parse_list(optarg);
                break;
            case 'd':
                if (strlen(optarg) != 1)
                {
                    fprintf(stderr, "cut: -d needs one character\n");
                    return 1;
                }

                delimiter = (unsigned char)*optarg;
                delimiter_given = 1;
                break;
            case 's': only_delimited = 1; break;
            case 'n': break;        /* do not split characters: they are bytes */
            default:  goto usage;
        }
    }

    if (!mode || (mode != 'f' && (delimiter_given || only_delimited)))
        goto usage;

    if (optind >= argc)
        status = cut_file("-", mode == 'f');

    for (int i = optind; i < argc; i++)
        status |= cut_file(argv[i], mode == 'f');

    return finish(status);

usage:
    fprintf(stderr, "Usage: cut -b list | -c list | -f list [-d char] [-s] [file...]\n");
    return 1;
}
