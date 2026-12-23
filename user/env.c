#include "util.h"

/*
 * env [-i] [-0] [-u name]... [name=value]... [command [args...]]: runs the
 * command with a changed environment, or prints the environment.
 *   -i  start with an empty one   -u  without name   -0  print with NULs, not lines
 */
int main(int argc, char **argv)
{
    static char *none[] = { NULL };
    int end = '\n', c;

    start("env");

    while ((c = getopt(argc, argv, "i0u:")) != -1)
    {
        switch (c)
        {
            case 'i': environ = none; break;
            case '0': end = '\0'; break;
            case 'u':
                if (unsetenv(optarg) != 0)
                    fatal(125, optarg);
                break;
            default:
                fprintf(stderr, "Usage: env [-i] [-0] [-u name]... [name=value]... [command [args...]]\n");
                return 125;
        }
    }

    /* A lone "-" is an old way to say -i. */
    if (optind < argc && strcmp(argv[optind], "-") == 0)
    {
        environ = none;
        optind++;
    }

    for (; optind < argc && strchr(argv[optind], '='); optind++)
    {
        if (putenv(argv[optind]) != 0)
            fatal(125, argv[optind]);
    }

    if (optind < argc)
    {
        execvp(argv[optind], argv + optind);
        fatal(errno == ENOENT ? 127 : 126, argv[optind]);
    }

    for (char **e = environ; *e; e++)
    {
        fputs(*e, stdout);
        putchar(end);
    }

    return finish(0);
}
