#ifndef USER_BATCH_H
#define USER_BATCH_H

#include <sys/wait.h>
#include "util.h"

/* Command lines built from many arguments and run, for xargs and find -exec. */

typedef struct
{
    char **argv;            /* malloc'ed strings, NULL at the end */
    int count, room;
    size_t bytes;           /* of the strings with their NULs */
} args_t;

static inline void args_add(args_t *a, const char *s)
{
    if (a->count + 1 >= a->room)
    {
        a->room = a->room ? a->room * 2 : 16;
        a->argv = xrealloc(a->argv, (size_t)a->room * sizeof(char *));
    }

    a->argv[a->count++] = xstrdup(s);
    a->argv[a->count] = NULL;
    a->bytes += strlen(s) + 1;
}

/* Drops all but the first keep arguments. */
static inline void args_cut(args_t *a, int keep)
{
    while (a->count > keep)
    {
        a->bytes -= strlen(a->argv[--a->count]) + 1;
        free(a->argv[a->count]);
        a->argv[a->count] = NULL;
    }
}

/* Whether one more argument of len bytes still fits what execve takes, with the environment. */
static inline int args_fit(const args_t *a, size_t len)
{
    size_t total = a->bytes + len + 1;

    for (char **e = environ; *e; e++)
        total += strlen(*e) + 1;

    return a->count < EXEC_MAX_ARGS - 1 && total <= EXEC_MAX_ARGLEN - 1024;
}

/* s with every "{}" (or other mark) replaced by with (malloc'ed). */
static inline char *replace_all(const char *s, const char *mark, const char *with)
{
    size_t mark_len = strlen(mark), with_len = strlen(with), n = 0;

    for (const char *p = s; (p = strstr(p, mark)) != NULL; p += mark_len)
        n++;

    char *out = xrealloc(NULL, strlen(s) + n * with_len + 1), *o = out;

    for (const char *p; (p = strstr(s, mark)) != NULL; s = p + mark_len)
    {
        memcpy(o, s, (size_t)(p - s));
        o += p - s;
        memcpy(o, with, with_len);
        o += with_len;
    }

    strcpy(o, s);
    return out;
}

/*
 * Runs the command and waits for it. Returns its wait status; if it could
 * not be started it exits with 127 (not found) or 126, after a message.
 * null_input: its standard input is /dev/null.
 */
static inline int args_run(const args_t *a, int null_input)
{
    int st;

    fflush(stdout);

    pid_t pid = fork();

    if (pid < 0)
        fatal(1, "fork");

    if (pid == 0)
    {
        int fd;

        if (null_input && (fd = open("/dev/null", O_RDONLY)) >= 0)
        {
            dup2(fd, STDIN_FILENO);
            close(fd);
        }

        execvp(a->argv[0], a->argv);
        complain(a->argv[0]);
        _exit(errno == ENOENT ? 127 : 126);
    }

    while (waitpid(pid, &st, 0) < 0)
    {
        if (errno != EINTR)
            fatal(1, "waitpid");
    }

    return st;
}

#endif
