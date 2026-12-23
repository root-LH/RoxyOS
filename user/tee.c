#include <signal.h>
#include "util.h"

/*
 * tee [-a] [-i] [file...]: standard input to standard output and to each
 * file. -a appends, -i ignores Ctrl+C.
 */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0)
    {
        ssize_t n = write(fd, buf, len);

        if (n <= 0)
            return -1;

        buf += n;
        len -= (size_t)n;
    }

    return 0;
}

int main(int argc, char **argv)
{
    static char buf[4096];
    int append = 0, status = 0, c;

    prog = "tee";

    while ((c = getopt(argc, argv, "ai")) != -1)
    {
        switch (c)
        {
            case 'a': append = 1; break;
            case 'i': signal(SIGINT, SIG_IGN); break;
            default:
                fprintf(stderr, "Usage: tee [-a] [-i] [file...]\n");
                return 1;
        }
    }

    char **names = argv + optind - 1;       /* names[0] is standard output */
    int count = argc - optind + 1;
    int *fds = xrealloc(NULL, (size_t)count * sizeof(int));

    names[0] = "standard output";
    fds[0] = STDOUT_FILENO;

    for (int i = 1; i < count; i++)
    {
        fds[i] = open(names[i], O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0666);

        if (fds[i] < 0)
        {
            complain(names[i]);
            status = 1;
        }
    }

    ssize_t n;

    while ((n = read(STDIN_FILENO, buf, sizeof(buf))) > 0)
    {
        for (int i = 0; i < count; i++)
        {
            /* One that fails is given up, the others go on. */
            if (fds[i] >= 0 && write_all(fds[i], buf, (size_t)n) != 0)
            {
                complain(names[i]);
                fds[i] = -1;
                status = 1;
            }
        }
    }

    if (n < 0)
    {
        complain("read error");
        status = 1;
    }

    return status;
}
