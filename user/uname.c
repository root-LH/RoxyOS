#include <sys/utsname.h>
#include "util.h"

/*
 * uname [-asnrvmpo]: the system's name (-s, the default), host name (-n),
 * release (-r), version (-v), machine (-m, -p) and operating system (-o);
 * -a all of them.
 */
int main(int argc, char **argv)
{
    static const char order[] = "snrvmpo";
    char wanted[sizeof(order)] = { 0 };
    struct utsname u;
    int any = 0, c;

    start("uname");

    while ((c = getopt(argc, argv, "asnrvmpo")) != -1)
    {
        if (c == '?')
            goto usage;

        any = 1;

        if (c != 'a')
            wanted[strchr(order, c) - order] = 1;

        /* -p says the same as -m and is left out of -a. */
        for (int i = 0; c == 'a' && order[i]; i++)
            wanted[i] |= order[i] != 'p';
    }

    if (optind < argc)
        goto usage;

    if (!any)
        wanted[0] = 1;

    if (uname(&u) != 0)
        fatal(1, "uname");

    const char *text[] = { u.sysname, u.nodename, u.release, u.version, u.machine, u.machine, u.sysname };
    const char *before = "";

    for (int i = 0; order[i]; i++)
    {
        if (wanted[i])
        {
            printf("%s%s", before, text[i]);
            before = " ";
        }
    }

    putchar('\n');
    return finish(0);

usage:
    fprintf(stderr, "Usage: uname [-asnrvmpo]\n");
    return 1;
}
