#ifndef _STDIO_H
#define _STDIO_H

#include <stdarg.h>
#include <stddef.h>

#define EOF (-1)
#define BUFSIZ 1024
#define FILENAME_MAX 128
#define FOPEN_MAX 32

/* Same values as abi.h (lseek), so both headers can be included. */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* setvbuf() modes */
#define _IOFBF 0    /* full buffering (opened files) */
#define _IOLBF 1    /* flush at each '\n' (stdout) */
#define _IONBF 2    /* unbuffered (stderr) */

typedef long fpos_t;

/*
 * A buffered file descriptor (user/lib/stdio.c). The buffer holds either
 * read-ahead data or pending output, never both: switching direction
 * flushes or drops it, so mixing reads, writes and seeks on one FILE
 * works without the fflush/fseek in between that C requires.
 */
typedef struct FILE
{
    int fd;
    int flags;              /* _F_* in stdio.c */
    int mode;               /* _IOFBF, _IOLBF, _IONBF */
    int ungot;              /* ungetc() character, or EOF */
    unsigned char *buf;
    size_t size;            /* buffer size */
    size_t pos;             /* read: next byte in buf; write: bytes pending */
    size_t len;             /* read: bytes in buf */
    struct FILE *next;      /* all open streams, flushed by exit() */
    unsigned char one;      /* the buffer of an unbuffered stream */
} FILE;

extern FILE *stdin;     /* line by line from the console */
extern FILE *stdout;    /* line buffered */
extern FILE *stderr;    /* unbuffered */

/* ---- Opening and closing ----------------------------------------- */

/*
 * mode: "r", "w" (create / truncate), "a" (create, append), each with an
 * optional '+' (read and write) and 'b' (ignored). NULL + errno on failure.
 */
FILE *fopen(const char *path, const char *mode);
FILE *fdopen(int fd, const char *mode);
FILE *freopen(const char *path, const char *mode, FILE *f);

/* Flushes, closes the descriptor and frees f (not stdin/stdout/stderr's struct). */
int fclose(FILE *f);

int fileno(FILE *f);

/* buf (size bytes) replaces the stream's buffer; NULL allocates one. Before any I/O. */
int setvbuf(FILE *f, char *buf, int mode, size_t size);
void setbuf(FILE *f, char *buf);

/* ---- Status -------------------------------------------------------- */

int feof(FILE *f);
int ferror(FILE *f);
void clearerr(FILE *f);

/* Writes pending output (NULL: of every stream). */
int fflush(FILE *f);

/* ---- Positioning --------------------------------------------------- */

int fseek(FILE *f, long offset, int whence);
long ftell(FILE *f);
void rewind(FILE *f);
int fgetpos(FILE *f, fpos_t *pos);
int fsetpos(FILE *f, const fpos_t *pos);

/* ---- Character and block I/O ------------------------------------- */

int fgetc(FILE *f);
int getc(FILE *f);
int getchar(void);
int ungetc(int c, FILE *f);
char *fgets(char *buf, int size, FILE *f);

/*
 * Reads a line (with its '\n') into *line, growing it with realloc.
 * Returns its length, or -1 at the end of the file.
 */
long getline(char **line, size_t *size, FILE *f);
long getdelim(char **line, size_t *size, int delim, FILE *f);

int fputc(int c, FILE *f);
int putc(int c, FILE *f);
int putchar(int c);
int fputs(const char *s, FILE *f);
int puts(const char *s);

size_t fread(void *buf, size_t size, size_t count, FILE *f);
size_t fwrite(const void *buf, size_t size, size_t count, FILE *f);

/* ---- Formatted output -------------------------------------------- */

/*
 * Conversions: %d %i %u %x %X %o %c %s %p %%, %f %F %e %E %g %G, and %n.
 * Flags '-' '0' '+' ' ' '#', width and precision (also '*').
 * Sizes: hh h l ll j z t (and L for long double).
 */
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int fprintf(FILE *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int sprintf(char *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int vprintf(const char *fmt, va_list ap);
int vfprintf(FILE *f, const char *fmt, va_list ap);
int vsprintf(char *buf, const char *fmt, va_list ap);
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

/* ---- Formatted input (strings only) ------------------------------ */

/*
 * Conversions: %d %i %u %o %x %X %p %c %s %[...] %n %%, %f %e %g %a.
 * '*' skips the store, a width limits the characters read.
 * Sizes: hh h l ll j z t L. Returns the number of stored values, or
 * EOF if the input ended before the first conversion.
 */
int sscanf(const char *str, const char *fmt, ...);
int vsscanf(const char *str, const char *fmt, va_list ap);

/* ---- Files and errors -------------------------------------------- */

int remove(const char *path);
int rename(const char *old_path, const char *new_path);

/* Prints "s: <strerror(errno)>" (or just the message if s is NULL or "") to stderr. */
void perror(const char *s);

#endif
