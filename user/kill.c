#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>

/*
 * kill [-SIG | -s SIG | -n N] pid...    send a signal (default SIGTERM)
 * kill -l [code]                        list signal names / name of a code
 *
 * SIG is a name (INT, SIGINT, int) or a number. A negative pid is a
 * process group: kill -STOP -1003. Use "--" before a group when no signal
 * is given: kill -- -1003.
 */

static void usage(void)
{
    fprintf(stderr, "Usage: kill [-SIG | -s SIG] pid...   (-pgid for a group)\n"
                    "       kill -l [exit code]\n");
}

static int list(int argc, char **argv)
{
    if (argc > 0)
    {
        /* kill -l 130 -> INT (an exit code of 128 + n, or n itself) */
        int n = atoi(argv[0]);

        if (n > 128)
            n -= 128;

        const char *name = signal_name(n);

        if (!name)
        {
            fprintf(stderr, "kill: %s: invalid signal\n", argv[0]);
            return 1;
        }

        printf("%s\n", name);
        return 0;
    }

    for (int i = 1; i < NSIG; i++)
        printf("%2d) SIG%-11s%s", i, signal_name(i), i % 4 == 0 ? "\n" : "");

    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    int sig = SIGTERM;
    int i = 1;

    if (i < argc && strcmp(argv[i], "-l") == 0)
        return list(argc - 2, argv + 2);

    if (i < argc && (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "-n") == 0))
    {
        if (i + 1 >= argc || (sig = signal_number(argv[i + 1])) < 0)
        {
            fprintf(stderr, "kill: %s: invalid signal\n", i + 1 < argc ? argv[i + 1] : "");
            return 1;
        }

        i += 2;
    }
    else if (i < argc && strcmp(argv[i], "--") == 0)
    {
        i++;
    }
    else if (i < argc && argv[i][0] == '-' && argv[i][1] != '\0' && i + 1 < argc)
    {
        /* -9, -KILL, -SIGKILL (a lone "-1003" is a group, handled below) */
        if ((sig = signal_number(argv[i] + 1)) < 0)
        {
            fprintf(stderr, "kill: %s: invalid signal\n", argv[i] + 1);
            return 1;
        }

        i++;

        if (i < argc && strcmp(argv[i], "--") == 0)
            i++;
    }

    if (i >= argc)
    {
        usage();
        return 1;
    }

    int status = 0;

    for (; i < argc; i++)
    {
        char *end;
        long pid = strtol(argv[i], &end, 10);

        if (*end != '\0' || pid == 0)
        {
            fprintf(stderr, "kill: %s: not a pid\n", argv[i]);
            status = 1;
        }
        else if (kill((pid_t)pid, sig) != 0)
        {
            fprintf(stderr, "kill: %ld: %s\n", pid,
                    errno == ESRCH ? "no such process" : strerror(errno));
            status = 1;
        }
    }

    return status;
}
