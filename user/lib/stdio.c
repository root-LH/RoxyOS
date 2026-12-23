#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "internal.h"

/*
 * Buffered streams on file descriptors. Formatted output is in printf.c.
 *
 * A stream's buffer is in one of two states, marked by a flag:
 *   F_RDBUF  buf[pos..len) is read-ahead the program has not consumed yet
 *            (the descriptor's offset is past it)
 *   F_WRBUF  buf[0..pos) is output not yet written
 * Changing direction flushes pending output, or seeks back over unread
 * read-ahead, so reads and writes can be mixed freely.
 */

#define F_READ    0x01      /* opened for reading */
#define F_WRITE   0x02      /* opened for writing */
#define F_EOF     0x04
#define F_ERR     0x08
#define F_RDBUF   0x10
#define F_WRBUF   0x20
#define F_STATIC  0x40      /* stdin/stdout/stderr: the struct is not malloc'ed */
#define F_OWNBUF  0x80      /* buf was malloc'ed here */

static unsigned char stdin_buf[BUFSIZ];
static unsigned char stdout_buf[BUFSIZ];

static FILE stderr_file =
{
    STDERR_FILENO, F_WRITE | F_STATIC, _IONBF, EOF,
    &stderr_file.one, 1, 0, 0, NULL, 0
};

static FILE stdout_file =
{
    STDOUT_FILENO, F_WRITE | F_STATIC, _IOLBF, EOF,
    stdout_buf, BUFSIZ, 0, 0, &stderr_file, 0
};

static FILE stdin_file =
{
    STDIN_FILENO, F_READ | F_STATIC, _IOLBF, EOF,
    stdin_buf, BUFSIZ, 0, 0, &stdout_file, 0
};

FILE *stdin  = &stdin_file;
FILE *stdout = &stdout_file;
FILE *stderr = &stderr_file;

/* Every open stream, newest first (the standard ones at the end). */
static FILE *streams = &stdin_file;

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

/* Allocates the buffer on first use (setvbuf may have changed the size). */
static int ensure_buf(FILE *f)
{
    if (f->buf)
        return 0;

    if (f->mode == _IONBF)
    {
        f->buf = &f->one;
        f->size = 1;
        return 0;
    }

    if (f->size == 0)
        f->size = BUFSIZ;

    f->buf = malloc(f->size);

    if (!f->buf)
    {
        /* Still usable, one byte at a time. */
        f->buf = &f->one;
        f->size = 1;
        f->mode = _IONBF;
        return 0;
    }

    f->flags |= F_OWNBUF;

    return 0;
}

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0)
    {
        ssize_t n = write(fd, p, len);

        if (n <= 0)
            return -1;

        p += n;
        len -= (size_t)n;
    }

    return 0;
}

/* Writes pending output. */
static int flush_write(FILE *f)
{
    if (!(f->flags & F_WRBUF))
        return 0;

    int r = f->pos ? write_all(f->fd, f->buf, f->pos) : 0;

    f->pos = 0;
    f->flags &= ~F_WRBUF;

    if (r != 0)
    {
        f->flags |= F_ERR;
        return EOF;
    }

    return 0;
}

/*
 * Forgets read-ahead, moving the descriptor back to where the program
 * really is. Pipes and the console cannot seek; their read-ahead is lost.
 */
static void drop_read(FILE *f)
{
    if (!(f->flags & F_RDBUF))
        return;

    long unread = (long)(f->len - f->pos) + (f->ungot != EOF);

    if (unread > 0)
    {
        int saved = errno;

        lseek(f->fd, -unread, SEEK_CUR);
        errno = saved;
    }

    f->pos = f->len = 0;
    f->ungot = EOF;
    f->flags &= ~F_RDBUF;
}

/* Puts f in write mode. */
static int start_write(FILE *f)
{
    if (f->flags & F_WRBUF)
        return 0;

    if (!(f->flags & F_WRITE))
    {
        f->flags |= F_ERR;
        errno = EBADF;
        return EOF;
    }

    drop_read(f);
    ensure_buf(f);

    f->pos = 0;
    f->flags |= F_WRBUF;

    return 0;
}

/* Puts f in read mode. */
static int start_read(FILE *f)
{
    if (f->flags & F_RDBUF)
        return 0;

    if (!(f->flags & F_READ))
    {
        f->flags |= F_ERR;
        errno = EBADF;
        return EOF;
    }

    if (flush_write(f) != 0)
        return EOF;

    ensure_buf(f);

    f->pos = f->len = 0;
    f->flags |= F_RDBUF;

    return 0;
}

/* Refills an empty read buffer. Returns the byte count, 0 at EOF, -1 on error. */
static ssize_t fill(FILE *f)
{
    /* Show a pending prompt before waiting for interactive input. */
    if (f->mode != _IOFBF)
        fflush(stdout);

    ssize_t n = read(f->fd, f->buf, f->size);

    if (n <= 0)
    {
        f->flags |= n == 0 ? F_EOF : F_ERR;
        return n;
    }

    f->pos = 0;
    f->len = (size_t)n;

    return n;
}

/* ------------------------------------------------------------------ */
/* Opening and closing                                                 */
/* ------------------------------------------------------------------ */

/* "r", "w", "a" [+] [b] -> open() flags and F_READ / F_WRITE. -1 if invalid. */
static int parse_mode(const char *mode, int *oflags)
{
    int flags;

    switch (*mode)
    {
        case 'r': *oflags = O_RDONLY; flags = F_READ; break;
        case 'w': *oflags = O_WRONLY | O_CREAT | O_TRUNC; flags = F_WRITE; break;
        case 'a': *oflags = O_WRONLY | O_CREAT | O_APPEND; flags = F_WRITE; break;
        default:  return -1;
    }

    for (mode++; *mode; mode++)
    {
        if (*mode == '+')
        {
            *oflags = (*oflags & ~O_ACCMODE) | O_RDWR;
            flags = F_READ | F_WRITE;
        }
        else if (*mode != 'b' && *mode != 't')
        {
            break;      /* glibc-style extras ("e", "x", ...) are ignored */
        }
    }

    return flags;
}

static void stream_init(FILE *f, int fd, int flags)
{
    f->fd = fd;
    f->flags = flags;
    f->mode = _IOFBF;
    f->ungot = EOF;
    f->buf = NULL;
    f->size = 0;
    f->pos = f->len = 0;
}

static FILE *stream_new(int fd, int flags)
{
    FILE *f = malloc(sizeof(FILE));

    if (!f)
        return NULL;

    stream_init(f, fd, flags);

    f->next = streams;
    streams = f;

    return f;
}

FILE *fopen(const char *path, const char *mode)
{
    int oflags;
    int flags = parse_mode(mode, &oflags);

    if (flags < 0)
    {
        errno = EINVAL;
        return NULL;
    }

    int fd = open(path, oflags, 0666);

    if (fd < 0)
        return NULL;

    FILE *f = stream_new(fd, flags);

    if (!f)
        close(fd);

    return f;
}

FILE *fdopen(int fd, const char *mode)
{
    int oflags;
    int flags = parse_mode(mode, &oflags);

    if (flags < 0)
    {
        errno = EINVAL;
        return NULL;
    }

    struct stat st;

    if (fstat(fd, &st) != 0)
        return NULL;

    return stream_new(fd, flags);
}

static void release_buf(FILE *f)
{
    if (f->flags & F_OWNBUF)
        free(f->buf);

    f->buf = NULL;
    f->flags &= ~F_OWNBUF;
}

FILE *freopen(const char *path, const char *mode, FILE *f)
{
    int oflags;
    int flags = parse_mode(mode, &oflags);

    fflush(f);

    if (path)
        close(f->fd);

    if (flags < 0)
    {
        errno = EINVAL;
        return NULL;
    }

    /* Reopening stdin/stdout/stderr gets the same, just freed, descriptor. */
    int fd = path ? open(path, oflags, 0666) : f->fd;

    if (fd < 0)
        return NULL;

    int keep = f->flags & (F_STATIC | F_OWNBUF);
    unsigned char *buf = f->buf;
    size_t size = f->size;
    int vmode = f->mode;

    stream_init(f, fd, flags | keep);
    f->buf = buf;
    f->size = size;
    f->mode = vmode;

    return f;
}

int fclose(FILE *f)
{
    int r = fflush(f);

    if (close(f->fd) != 0)
        r = EOF;

    for (FILE **p = &streams; *p; p = &(*p)->next)
    {
        if (*p == f)
        {
            *p = f->next;
            break;
        }
    }

    release_buf(f);

    if (f->flags & F_STATIC)
        f->flags = 0;       /* closed; no reads or writes pass any more */
    else
        free(f);

    return r;
}

int fileno(FILE *f)
{
    return f->fd;
}

int setvbuf(FILE *f, char *buf, int mode, size_t size)
{
    if (mode != _IOFBF && mode != _IOLBF && mode != _IONBF)
    {
        errno = EINVAL;
        return -1;
    }

    fflush(f);
    drop_read(f);
    release_buf(f);

    f->mode = mode;

    if (mode == _IONBF)
    {
        f->buf = &f->one;
        f->size = 1;
    }
    else if (buf && size > 0)
    {
        f->buf = (unsigned char *)buf;
        f->size = size;
    }
    else
    {
        f->size = size ? size : BUFSIZ;     /* allocated on first use */
    }

    return 0;
}

void setbuf(FILE *f, char *buf)
{
    setvbuf(f, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}

/* ------------------------------------------------------------------ */
/* Status                                                              */
/* ------------------------------------------------------------------ */

int feof(FILE *f)
{
    return (f->flags & F_EOF) != 0;
}

int ferror(FILE *f)
{
    return (f->flags & F_ERR) != 0;
}

void clearerr(FILE *f)
{
    f->flags &= ~(F_EOF | F_ERR);
}

int fflush(FILE *f)
{
    if (!f)
    {
        int r = 0;

        for (FILE *s = streams; s; s = s->next)
        {
            if (flush_write(s) != 0)
                r = EOF;
        }

        return r;
    }

    return flush_write(f);
}

void __stdio_flush_all(void)
{
    fflush(NULL);
}

/* ------------------------------------------------------------------ */
/* Positioning                                                         */
/* ------------------------------------------------------------------ */

long ftell(FILE *f)
{
    if (flush_write(f) != 0)
        return -1;

    long pos = lseek(f->fd, 0, SEEK_CUR);

    if (pos < 0)
        return -1;

    if (f->flags & F_RDBUF)
        pos -= (long)(f->len - f->pos) + (f->ungot != EOF);

    return pos;
}

int fseek(FILE *f, long offset, int whence)
{
    if (whence == SEEK_CUR)
    {
        long here = ftell(f);

        if (here < 0)
            return -1;

        offset += here;
        whence = SEEK_SET;
    }

    if (flush_write(f) != 0)
        return -1;

    /* The read-ahead is simply forgotten: the seek is absolute. */
    f->pos = f->len = 0;
    f->ungot = EOF;
    f->flags &= ~F_RDBUF;

    if (lseek(f->fd, offset, whence) < 0)
        return -1;

    f->flags &= ~F_EOF;

    return 0;
}

void rewind(FILE *f)
{
    fseek(f, 0, SEEK_SET);
    clearerr(f);
}

int fgetpos(FILE *f, fpos_t *pos)
{
    long p = ftell(f);

    if (p < 0)
        return -1;

    *pos = p;

    return 0;
}

int fsetpos(FILE *f, const fpos_t *pos)
{
    return fseek(f, *pos, SEEK_SET);
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

int fputc(int c, FILE *f)
{
    if (start_write(f) != 0)
        return EOF;

    f->buf[f->pos++] = (unsigned char)c;

    if (f->pos == f->size || (f->mode == _IOLBF && c == '\n'))
    {
        if (flush_write(f) != 0)
            return EOF;
    }

    return (unsigned char)c;
}

int putc(int c, FILE *f)
{
    return fputc(c, f);
}

int putchar(int c)
{
    return fputc(c, stdout);
}

size_t fwrite(const void *buf, size_t size, size_t count, FILE *f)
{
    size_t total = size * count;
    const unsigned char *p = buf;

    if (total == 0)
        return 0;

    if (start_write(f) != 0)
        return 0;

    /* Line buffered: byte by byte, so every '\n' flushes. */
    if (f->mode == _IOLBF)
    {
        for (size_t i = 0; i < total; i++)
        {
            if (fputc(p[i], f) == EOF)
                return i / size;
        }

        return count;
    }

    /* Large blocks go straight to the descriptor. */
    if (f->pos + total > f->size)
    {
        if (flush_write(f) != 0)
            return 0;

        if (total >= f->size)
        {
            if (write_all(f->fd, p, total) != 0)
            {
                f->flags |= F_ERR;
                return 0;
            }

            return count;
        }

        start_write(f);
    }

    memcpy(f->buf + f->pos, p, total);
    f->pos += total;

    if (f->pos == f->size && flush_write(f) != 0)
        return 0;

    return count;
}

int fputs(const char *s, FILE *f)
{
    size_t len = strlen(s);

    return fwrite(s, 1, len, f) == len || len == 0 ? 0 : EOF;
}

int puts(const char *s)
{
    if (fputs(s, stdout) == EOF)
        return EOF;

    return putchar('\n') == EOF ? EOF : 0;
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/*
 * Note: the end-of-file flag does not stop later reads. On the console,
 * Ctrl+D ends one read and the next one waits for more input.
 */
int fgetc(FILE *f)
{
    if (f->ungot != EOF)
    {
        int c = f->ungot;

        f->ungot = EOF;
        return c;
    }

    if (start_read(f) != 0)
        return EOF;

    if (f->pos == f->len && fill(f) <= 0)
        return EOF;

    return f->buf[f->pos++];
}

int getc(FILE *f)
{
    return fgetc(f);
}

int getchar(void)
{
    return fgetc(stdin);
}

int ungetc(int c, FILE *f)
{
    if (c == EOF || start_read(f) != 0)
        return EOF;

    /* Back into the buffer if possible (several ungetc calls then work). */
    if (f->ungot == EOF && f->pos > 0)
        f->buf[--f->pos] = (unsigned char)c;
    else if (f->ungot == EOF)
        f->ungot = (unsigned char)c;
    else
        return EOF;

    f->flags &= ~F_EOF;

    return (unsigned char)c;
}

size_t fread(void *buf, size_t size, size_t count, FILE *f)
{
    size_t total = size * count;
    unsigned char *p = buf;
    size_t done = 0;

    if (total == 0)
        return 0;

    if (f->ungot != EOF)
    {
        p[done++] = (unsigned char)f->ungot;
        f->ungot = EOF;
    }

    if (start_read(f) != 0)
        return done / size;

    while (done < total)
    {
        size_t avail = f->len - f->pos;

        if (avail > 0)
        {
            size_t n = total - done < avail ? total - done : avail;

            memcpy(p + done, f->buf + f->pos, n);
            f->pos += n;
            done += n;
            continue;
        }

        /* Buffer empty: large remainders are read directly. */
        if (total - done >= f->size && f->mode == _IOFBF)
        {
            ssize_t n = read(f->fd, p + done, total - done);

            if (n <= 0)
            {
                f->flags |= n == 0 ? F_EOF : F_ERR;
                break;
            }

            done += (size_t)n;
            continue;
        }

        if (fill(f) <= 0)
            break;
    }

    return done / size;
}

char *fgets(char *buf, int size, FILE *f)
{
    int i = 0;

    if (size <= 0)
        return NULL;

    while (i < size - 1)
    {
        int c = fgetc(f);

        if (c == EOF)
            break;

        buf[i++] = (char)c;

        if (c == '\n')
            break;
    }

    if (i == 0)
        return NULL;

    buf[i] = '\0';

    return buf;
}

long getdelim(char **line, size_t *size, int delim, FILE *f)
{
    size_t len = 0;

    if (!line || !size)
    {
        errno = EINVAL;
        return -1;
    }

    for (;;)
    {
        int c = fgetc(f);

        if (c == EOF && len == 0)
            return -1;

        if (len + 2 > *size || !*line)
        {
            size_t new_size = *size < 64 ? 128 : *size * 2;
            char *grown = realloc(*line, new_size);

            if (!grown)
                return -1;

            *line = grown;
            *size = new_size;
        }

        if (c == EOF)
            break;

        (*line)[len++] = (char)c;

        if (c == delim)
            break;
    }

    (*line)[len] = '\0';

    return (long)len;
}

long getline(char **line, size_t *size, FILE *f)
{
    return getdelim(line, size, '\n', f);
}

/* ------------------------------------------------------------------ */
/* Files and errors                                                    */
/* ------------------------------------------------------------------ */

int remove(const char *path)
{
    if (unlink(path) == 0)
        return 0;

    return errno == EISDIR ? rmdir(path) : -1;
}

void perror(const char *s)
{
    const char *msg = strerror(errno);

    if (s && *s)
        fprintf(stderr, "%s: %s\n", s, msg);
    else
        fprintf(stderr, "%s\n", msg);
}
