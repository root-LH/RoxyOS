#ifndef USER_OPTIONS_H
#define USER_OPTIONS_H

#include "util.h"

/* Command lines the GNU way, for diff, patch, tar and gzip. */

typedef struct
{
    const char *name;       /* "strip" for --strip=1 or --strip 1 */
    char letter;            /* the option it stands for */
    char takes_arg;
} long_option_t;

/* Puts the letters in place of the long options of argv. The table ends with a NULL name. */
static inline void shorten_options(char **argv, const long_option_t *table)
{
    for (argv++; *argv && strcmp(*argv, "--") != 0; argv++)
    {
        if (strncmp(*argv, "--", 2) != 0)
            continue;

        const char *name = *argv + 2;
        size_t len = strcspn(name, "=");

        for (const long_option_t *o = table; o->name; o++)
        {
            if (strlen(o->name) != len || strncmp(o->name, name, len) != 0 || (name[len] && !o->takes_arg))
                continue;

            char *word = xrealloc(NULL, strlen(name + len) + 3);

            sprintf(word, "-%c%s", o->letter, name[len] ? name + len + 1 : "");
            *argv = word;
            break;
        }
    }
}

/* getopt, but options may follow operands too: an operand gives 1, with the word in optarg. */
static inline int next_word(int argc, char **argv, const char *letters)
{
    static int only_operands;

    if (!only_operands)
    {
        int before = optind, c = getopt(argc, argv, letters);

        if (c != -1)
            return c;

        only_operands = optind > before;    /* went past "--" */
    }

    if (optind >= argc)
        return -1;

    optarg = argv[optind++];
    return 1;
}

#endif
