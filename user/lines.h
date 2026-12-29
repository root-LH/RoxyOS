#ifndef USER_LINES_H
#define USER_LINES_H

#include "util.h"

/* Whole files as arrays of lines, for diff and patch. */

typedef struct
{
    char *p;
    size_t len;         /* with the '\n'; only a file's last line can be without */
} line_t;

typedef struct
{
    char *data;
    size_t size;
    line_t *line;
    int count;
} text_t;

static inline void split_lines(text_t *t)
{
    size_t room = 0;
    char *end = t->data + t->size;

    t->line = NULL;
    t->count = 0;

    for (char *p = t->data; p < end; )
    {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t len = nl ? (size_t)(nl + 1 - p) : (size_t)(end - p);

        if ((size_t)t->count == room)
        {
            room = room ? room * 2 : 256;
            t->line = xrealloc(t->line, room * sizeof(line_t));
        }

        t->line[t->count++] = (line_t){ p, len };
        p += len;
    }
}

/* Reads an open file to its end. Returns 0, or -1 + errno. */
static inline int read_text(text_t *t, int fd)
{
    size_t room = 0;
    ssize_t n;

    memset(t, 0, sizeof(*t));

    do
    {
        if (room - t->size < 4096)
        {
            room = room ? room * 2 : 16384;
            t->data = xrealloc(t->data, room);
        }

        n = read(fd, t->data + t->size, room - t->size);

        if (n > 0)
            t->size += (size_t)n;
    }
    while (n > 0);

    if (n == 0)
        split_lines(t);

    return n < 0 ? -1 : 0;
}

static inline void free_text(text_t *t)
{
    free(t->data);
    free(t->line);
    memset(t, 0, sizeof(*t));
}

#endif
