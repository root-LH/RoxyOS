#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

/* cmp [-s] file1 file2: compares two files byte by byte.
   Exit 0 if they are the same, 1 if they differ, 2 on error.
   -s: print nothing, only the exit status. */

static int open_file(const char *path)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0)
        fprintf(stderr, "cmp: %s: %s\n", path, strerror(errno));

    return fd;
}

/* Fills buf as far as possible (pipes may return short reads). */
static int read_full(int fd, char *buf, int len)
{
    int total = 0;

    while (total < len)
    {
        int n = read(fd, buf + total, (size_t)(len - total));

        if (n < 0)
            return -1;

        if (n == 0)
            break;

        total += n;
    }

    return total;
}

int main(int argc, char **argv)
{
    int silent = 0, first = 1;

    if (argc > 1 && strcmp(argv[1], "-s") == 0)
    {
        silent = 1;
        first = 2;
    }

    if (argc - first != 2)
    {
        fprintf(stderr, "Usage: cmp [-s] <file1> <file2>\n");
        return 2;
    }

    const char *name_a = argv[first], *name_b = argv[first + 1];
    int a = open_file(name_a), b = open_file(name_b);

    if (a < 0 || b < 0)
        return 2;

    static char buf_a[4096], buf_b[4096];
    unsigned long offset = 0, line = 1;

    for (;;)
    {
        int na = read_full(a, buf_a, sizeof(buf_a));
        int nb = read_full(b, buf_b, sizeof(buf_b));

        if (na < 0 || nb < 0)
        {
            fprintf(stderr, "cmp: read error: %s\n", strerror(errno));
            return 2;
        }

        int n = na < nb ? na : nb;

        for (int i = 0; i < n; i++)
        {
            if (buf_a[i] != buf_b[i])
            {
                if (!silent)
                    printf("%s %s differ: byte %lu, line %lu\n", name_a, name_b,
                           offset + (unsigned long)i + 1, line);
                return 1;
            }

            if (buf_a[i] == '\n')
                line++;
        }

        offset += (unsigned long)n;

        if (na != nb)
        {
            if (!silent)
                fprintf(stderr, "cmp: EOF on %s after byte %lu\n",
                        na < nb ? name_a : name_b, offset);
            return 1;
        }

        if (na == 0)
            return 0;
    }
}
