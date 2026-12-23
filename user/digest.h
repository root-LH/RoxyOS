#ifndef USER_DIGEST_H
#define USER_DIGEST_H

#include <ctype.h>
#include "util.h"

/*
 * The command line of md5sum and sha256sum:
 *   sum [-b|-t] [file...]      "<digest>  <file>" for each (- or none: standard input)
 *   sum -c [-q] [-s] [file...] checks the files named in such lists; -q
 *                              prints only failures, -s nothing at all
 */

#define DIGEST_MAX 32

/* Reads f to the end; the digest goes to out. Returns 0, or -1 if reading failed. */
typedef int (*digest_fn)(FILE *f, unsigned char *out);

/* The digest of a file in hex, or 1 after a message. */
static int digest_file(const char *path, digest_fn fn, int size, char *hex)
{
    unsigned char raw[DIGEST_MAX];
    FILE *f = open_input(path);

    if (!f)
        return 1;

    fn(f, raw);

    for (int i = 0; i < size; i++)
        sprintf(hex + 2 * i, "%02x", raw[i]);

    return close_input(f, path);
}

static int digest_check(const char *list, digest_fn fn, int size, int quiet, int silent)
{
    FILE *f = open_input(list);
    char *line = NULL, hex[2 * DIGEST_MAX + 1];
    size_t room = 0;
    long n;
    unsigned long bad_lines = 0, good_lines = 0, mismatched = 0, unreadable = 0;

    if (!f)
        return 1;

    while ((n = getline(&line, &room, f)) >= 0)
    {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        int digits = 0;

        while (isxdigit((unsigned char)line[digits]))
            digits++;

        /* "<digest>  name", or " *name" for binary mode */
        if (digits != 2 * size || line[digits] != ' ' ||
            (line[digits + 1] != ' ' && line[digits + 1] != '*') || !line[digits + 2])
        {
            bad_lines++;
            continue;
        }

        const char *name = line + digits + 2;

        line[digits] = '\0';
        good_lines++;

        if (digest_file(name, fn, size, hex) != 0)
        {
            unreadable++;

            if (!silent)
                printf("%s: FAILED open or read\n", name);
        }
        else if (strcasecmp(line, hex) != 0)
        {
            mismatched++;

            if (!silent)
                printf("%s: FAILED\n", name);
        }
        else if (!quiet && !silent)
        {
            printf("%s: OK\n", name);
        }
    }

    free(line);

    int status = close_input(f, list);

    fflush(stdout);

    if (!good_lines)
    {
        fprintf(stderr, "%s: %s: no checksum lines\n", prog, list);
        return 1;
    }

    if (!silent && bad_lines)
        fprintf(stderr, "%s: WARNING: %lu line(s) not understood\n", prog, bad_lines);

    if (!silent && unreadable)
        fprintf(stderr, "%s: WARNING: %lu file(s) could not be read\n", prog, unreadable);

    if (!silent && mismatched)
        fprintf(stderr, "%s: WARNING: %lu checksum(s) did NOT match\n", prog, mismatched);

    return status || unreadable || mismatched;
}

static int digest_main(int argc, char **argv, const char *name, digest_fn fn, int size)
{
    int check = 0, quiet = 0, silent = 0, binary = 0, status = 0, c;
    char hex[2 * DIGEST_MAX + 1];

    start(name);

    while ((c = getopt(argc, argv, "bctqs")) != -1)
    {
        switch (c)
        {
            case 'b': binary = 1; break;
            case 't': binary = 0; break;
            case 'c': check = 1; break;
            case 'q': quiet = 1; break;
            case 's': silent = 1; break;
            default:
                fprintf(stderr, "Usage: %s [-b] [file...] | %s -c [-q] [-s] [file...]\n", name, name);
                return 1;
        }
    }

    static char *standard_input[] = { "-" };
    char **files = optind < argc ? argv + optind : standard_input;
    int count = optind < argc ? argc - optind : 1;

    for (int i = 0; i < count; i++)
    {
        if (check)
            status |= digest_check(files[i], fn, size, quiet, silent);
        else if (digest_file(files[i], fn, size, hex) != 0)
            status = 1;
        else
            printf("%s %c%s\n", hex, binary ? '*' : ' ', files[i]);
    }

    return finish(status);
}

#endif
