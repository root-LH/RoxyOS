#ifndef USER_UTIL_H
#define USER_UTIL_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* What the small text and file commands (user/<name>.c) have in common. */

/* The command's name, for messages. */
static const char *prog;

/* "prog: what: <errno message>" */
static inline void complain(const char *what)
{
    fprintf(stderr, "%s: %s: %s\n", prog, what, strerror(errno));
}

static inline void fatal(int status, const char *what)
{
    fflush(stdout);
    complain(what);
    exit(status);
}

static inline void *xrealloc(void *p, size_t size)
{
    p = realloc(p, size);

    if (!p)
        fatal(2, "memory");

    return p;
}

static inline char *xstrdup(const char *s)
{
    return strcpy(xrealloc(NULL, strlen(s) + 1), s);
}

/* Call first. Output that no one is watching is written in blocks, not line by line. */
static inline void start(const char *name)
{
    prog = name;

    if (!isatty(STDOUT_FILENO))
        setvbuf(stdout, NULL, _IOFBF, 4096);
}

/* The exit status: a failed write (disk full) is an error too. */
static inline int finish(int status)
{
    if (fflush(stdout) != 0 || ferror(stdout))
    {
        complain("write error");
        return status ? status : 1;
    }

    return status;
}

/* "-" is standard input. NULL after a message if the file cannot be opened. */
static inline FILE *open_input(const char *path)
{
    if (strcmp(path, "-") == 0)
        return stdin;

    FILE *f = fopen(path, "r");

    if (!f)
        complain(path);

    return f;
}

/* Returns 1 after a message if reading f failed (a directory, for one), else 0. */
static inline int close_input(FILE *f, const char *path)
{
    int bad = ferror(f);

    if (bad)
        complain(path);

    if (f != stdin)
        fclose(f);

    return bad;
}

/* A whole decimal number (0..max) or a message and exit 1. */
static inline long number_arg(const char *s, long max)
{
    char *end;

    errno = 0;

    long n = strtol(s, &end, 10);

    if (end == s || *end || errno || n < 0 || n > max)
    {
        fprintf(stderr, "%s: %s: bad number\n", prog, s);
        exit(1);
    }

    return n;
}

#endif
