#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

/*
 * tail [-n N | -N | -n +N] [-c N | -c +N] [-f] [-q] [file...]
 *
 * The last 10 lines (or N lines / N bytes) of each file, or of standard
 * input. +N starts at line (byte) N instead. -f keeps printing what is
 * appended to the files until Ctrl+C (a truncated file starts over). With
 * several files each gets a "==> name <==" header, unless -q.
 */

#define BLOCK 4096

static long count = 10;
static int from_start;      /* +N: start at line / byte N */
static int bytes;           /* -c: count bytes, not lines */

static void out(const char *buf, long len)
{
    while (len > 0)
    {
        int n = write(STDOUT_FILENO, buf, (size_t)len);

        if (n <= 0)
            exit(1);

        buf += n;
        len -= n;
    }
}

/* Copies fd to standard output from its current offset to the end. */
static long copy_rest(int fd)
{
    char buf[BLOCK];
    long total = 0;
    int n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        out(buf, n);
        total += n;
    }

    return total;
}

/*
 * Offset in a regular file of size `size` where the output starts: the
 * last `count` lines or bytes. Reads backwards from the end.
 */
static long tail_offset(int fd, long size)
{
    if (bytes)
        return size > count ? size - count : 0;

    if (count == 0)
        return size;

    char buf[BLOCK];
    long pos = size;
    long lines = 0;
    int skip_last = 1;      /* the file's final newline ends the last line */

    while (pos > 0)
    {
        long len = pos > BLOCK ? BLOCK : pos;

        pos -= len;
        lseek(fd, pos, SEEK_SET);

        if (read(fd, buf, (size_t)len) != len)
            return 0;

        for (long i = len - 1; i >= 0; i--)
        {
            if (buf[i] != '\n')
            {
                skip_last = 0;
                continue;
            }

            if (skip_last)
            {
                skip_last = 0;
                continue;
            }

            if (++lines == count)
                return pos + i + 1;
        }
    }

    return 0;
}

/* Offset of line / byte `count` (1-based) for +N. */
static long start_offset(int fd)
{
    if (bytes)
        return count > 1 ? count - 1 : 0;

    char buf[BLOCK];
    long pos = 0;
    long line = 1;
    int n;

    lseek(fd, 0, SEEK_SET);

    while (line < count && (n = read(fd, buf, sizeof(buf))) > 0)
    {
        for (int i = 0; i < n; i++)
        {
            if (buf[i] == '\n' && ++line == count)
                return pos + i + 1;
        }

        pos += n;
    }

    return line < count ? pos : 0;
}

/* Not seekable (pipe, console): keep everything, then print the tail. */
static void tail_stream(int fd)
{
    long cap = BLOCK, len = 0;
    char *data = malloc((size_t)cap);
    int n;

    if (!data)
    {
        fprintf(stderr, "tail: out of memory\n");
        exit(1);
    }

    for (;;)
    {
        if (len == cap)
        {
            char *bigger = realloc(data, (size_t)cap * 2);

            if (!bigger)
            {
                fprintf(stderr, "tail: out of memory\n");
                exit(1);
            }

            data = bigger;
            cap *= 2;
        }

        if ((n = read(fd, data + len, (size_t)(cap - len))) <= 0)
            break;

        len += n;
    }

    long start = 0;

    if (from_start)
    {
        if (bytes)
            start = count > 1 ? count - 1 : 0;
        else
            for (long line = 1; line < count && start < len; start++)
                if (data[start] == '\n')
                    line++;
    }
    else if (bytes)
    {
        start = len > count ? len - count : 0;
    }
    else
    {
        long lines = 0;

        start = len;

        for (long i = len - 1; i >= 0; i--)
        {
            if (data[i] == '\n' && i != len - 1 && ++lines == count)
                break;

            start = i;
        }

        if (count == 0)
            start = len;
    }

    if (start < len)
        out(data + start, len - start);

    free(data);
}

static int parse_count(const char *arg)
{
    char *end;

    from_start = arg[0] == '+';

    if (arg[0] == '+' || arg[0] == '-')
        arg++;

    count = strtol(arg, &end, 10);

    return *end == '\0' && end != arg && count >= 0;
}

int main(int argc, char **argv)
{
    int follow = 0, quiet = 0;
    const char *files[32];
    int nfiles = 0;

    for (int i = 1; i < argc; i++)
    {
        const char *a = argv[i];

        if ((strcmp(a, "-n") == 0 || strcmp(a, "-c") == 0) && i + 1 < argc)
        {
            bytes = a[1] == 'c';

            if (!parse_count(argv[++i]))
            {
                fprintf(stderr, "tail: %s: invalid count\n", argv[i]);
                return 1;
            }
        }
        else if (strcmp(a, "-f") == 0)
            follow = 1;
        else if (strcmp(a, "-q") == 0)
            quiet = 1;
        else if (a[0] == '-' && a[1] >= '0' && a[1] <= '9')
            parse_count(a);                 /* -20 */
        else if (a[0] == '-' && a[1] != '\0')
        {
            fprintf(stderr, "Usage: tail [-n N|-N|-n +N] [-c N] [-f] [-q] [file...]\n");
            return 1;
        }
        else if (nfiles < (int)(sizeof(files) / sizeof(files[0])))
            files[nfiles++] = a;
    }

    if (nfiles == 0)
        files[nfiles++] = "-";

    int fds[32];
    long pos[32];
    int status = 0;
    int last = -1;          /* the file whose header was printed last */

    for (int f = 0; f < nfiles; f++)
    {
        int std = strcmp(files[f], "-") == 0;
        int fd = std ? STDIN_FILENO : open(files[f], O_RDONLY);
        struct stat st;

        fds[f] = -1;

        if (fd < 0)
        {
            fprintf(stderr, "tail: %s: cannot open\n", files[f]);
            status = 1;
            continue;
        }

        if (nfiles > 1 && !quiet)
        {
            printf("%s==> %s <==\n", f > 0 ? "\n" : "", std ? "standard input" : files[f]);
            fflush(stdout);
        }

        last = f;

        if (fstat(fd, &st) == 0 && st.st_mode == S_IFREG)
        {
            long size = (long)st.st_size;
            long start = from_start ? start_offset(fd) : tail_offset(fd, size);

            lseek(fd, start, SEEK_SET);
            pos[f] = start + copy_rest(fd);
            fds[f] = fd;    /* kept open for -f */
        }
        else
        {
            tail_stream(fd);

            if (!std)
                close(fd);
        }

        if (fds[f] >= 0 && !follow)
        {
            close(fd);
            fds[f] = -1;
        }
    }

    /* -f: poll the regular files for appended data. */
    while (follow)
    {
        int any = 0;

        for (int f = 0; f < nfiles; f++)
        {
            struct stat st;

            if (fds[f] < 0 || fstat(fds[f], &st) != 0)
                continue;

            any = 1;

            long size = (long)st.st_size;

            if (size < pos[f])
            {
                fprintf(stderr, "tail: %s: file truncated\n", files[f]);
                pos[f] = 0;
            }

            if (size == pos[f])
                continue;

            if (nfiles > 1 && !quiet && last != f)
            {
                printf("\n==> %s <==\n", files[f]);
                fflush(stdout);
                last = f;
            }

            lseek(fds[f], pos[f], SEEK_SET);
            pos[f] += copy_rest(fds[f]);
        }

        if (!any)
            break;

        msleep(250);
    }

    return status;
}
