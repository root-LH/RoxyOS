#include <stdio.h>
#include <string.h>
#include <unistd.h>

char *optarg;
int optind = 1, opterr = 1, optopt;

static int next;    /* index in argv[optind] of the letter to look at, 0 = start a new word */

int getopt(int argc, char *const argv[], const char *options)
{
    int quiet = *options == ':';

    optarg = NULL;

    if (next == 0)
    {
        const char *word = optind < argc ? argv[optind] : NULL;

        if (!word || word[0] != '-' || !word[1])
            return -1;

        if (word[1] == '-' && !word[2])
        {
            optind++;
            return -1;
        }

        next = 1;
    }

    char *word = argv[optind];
    int c = (unsigned char)word[next++];
    const char *known = c == ':' ? NULL : strchr(options, c);

    if (!word[next])
    {
        optind++;
        next = 0;
    }

    if (!known)
    {
        optopt = c;

        if (opterr && !quiet)
            fprintf(stderr, "%s: unknown option -%c\n", argv[0], c);

        return '?';
    }

    if (known[1] != ':')
        return c;

    /* The argument is the rest of this word, or the next one. */
    if (next)
    {
        optarg = word + next;
        optind++;
        next = 0;
        return c;
    }

    if (optind < argc)
    {
        optarg = argv[optind++];
        return c;
    }

    optopt = c;

    if (opterr && !quiet)
        fprintf(stderr, "%s: option -%c needs an argument\n", argv[0], c);

    return quiet ? ':' : '?';
}
