#ifndef _STDLIB_H
#define _STDLIB_H

#include <stddef.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

#define RAND_MAX 32767

typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;

/* ---- Memory: heap on top of sbrk() (user/lib/malloc.c) ---------- */

void *malloc(size_t size);
void free(void *ptr);
void *calloc(size_t count, size_t size);
void *realloc(void *ptr, size_t size);

/* ---- Process ------------------------------------------------------- */

/* Runs the atexit() functions (last first), flushes stdio, ends the process. */
void exit(int code) __attribute__((noreturn));
int atexit(void (*fn)(void));

/* Ends the process at once with exit code 134 (128 + SIGABRT). */
void abort(void) __attribute__((noreturn));

/* ---- Environment ("NAME=value"; empty at start for now) --------- */

extern char **environ;

char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
int putenv(char *entry);

/*
 * Absolute path of path with "." and ".." folded, in resolved[PATH_MAX]
 * (malloc'ed if resolved is NULL). NULL + errno if it does not exist.
 */
char *realpath(const char *path, char *resolved);

/* ---- Numbers --------------------------------------------------------- */

/*
 * Integer parsing: base 0 picks 8 ("0"), 16 ("0x") or 10. Out of range
 * values are clamped with errno = ERANGE.
 */
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);

/* Decimal ("1.5e-3"), hex ("0x1.8p3"), "inf" and "nan". */
double strtod(const char *s, char **end);
float strtof(const char *s, char **end);
long double strtold(const char *s, char **end);

int atoi(const char *s);
long atol(const char *s);
long long atoll(const char *s);
double atof(const char *s);

int abs(int x);
long labs(long x);
long long llabs(long long x);
div_t div(int num, int den);
ldiv_t ldiv(long num, long den);

/* Pseudo-random numbers (0..RAND_MAX), the same sequence for each seed. */
int rand(void);
void srand(unsigned int seed);

/* ---- Sorting and searching ------------------------------------------ */

void qsort(void *base, size_t count, size_t size,
           int (*cmp)(const void *, const void *));
void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *));

#endif
