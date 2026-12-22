#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "internal.h"

/* ------------------------------------------------------------------ */
/* Process exit                                                        */
/* ------------------------------------------------------------------ */

#define ATEXIT_MAX 32

static void (*atexit_fns[ATEXIT_MAX])(void);
static int atexit_count;

int atexit(void (*fn)(void))
{
    if (atexit_count == ATEXIT_MAX)
        return -1;

    atexit_fns[atexit_count++] = fn;

    return 0;
}

void exit(int code)
{
    /* Last registered first. A handler calling exit() continues the list. */
    while (atexit_count > 0)
        atexit_fns[--atexit_count]();

    __stdio_flush_all();

    _exit(code);
}

void abort(void)
{
    /* 128 + SIGABRT, like a shell reports it. Buffers are not flushed. */
    _exit(134);
}

void __assert_fail(const char *expr, const char *file, int line, const char *func)
{
    fflush(stdout);
    fprintf(stderr, "%s:%d: %s: Assertion `%s' failed.\n", file, line, func, expr);
    abort();
}

/* ------------------------------------------------------------------ */
/* Number parsing                                                      */
/* ------------------------------------------------------------------ */

static int digit_value(int c)
{
    if (isdigit(c))
        return c - '0';

    if (isalpha(c))
        return tolower(c) - 'a' + 10;

    return 99;
}

/*
 * The common part of the strto* integer functions: magnitude in *value
 * (clamped to ULLONG_MAX on overflow, *overflow set). Returns the end of
 * the number, or str if there was none.
 */
static const char *parse_integer(const char *str, int base, int *negative,
                                 unsigned long long *value, int *overflow)
{
    const char *s = str;

    *negative = 0;
    *overflow = 0;
    *value = 0;

    if (base < 0 || base == 1 || base > 36)
    {
        errno = EINVAL;
        return str;
    }

    while (isspace((unsigned char)*s))
        s++;

    if (*s == '+' || *s == '-')
        *negative = *s++ == '-';

    /* "0x" only counts when a hex digit follows ("0xg" is the number 0). */
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') &&
        digit_value((unsigned char)s[2]) < 16)
    {
        s += 2;
        base = 16;
    }
    else if (base == 0)
    {
        base = s[0] == '0' ? 8 : 10;
    }

    const char *start = s;
    unsigned long long limit = ULLONG_MAX / (unsigned)base;
    unsigned long long v = 0;

    for (;; s++)
    {
        int d = digit_value((unsigned char)*s);

        if (d >= base)
            break;

        if (v > limit || (v == limit && (unsigned)d > ULLONG_MAX % (unsigned)base))
            *overflow = 1;
        else
            v = v * (unsigned)base + (unsigned)d;
    }

    if (s == start)
        return str;

    *value = *overflow ? ULLONG_MAX : v;

    return s;
}

/* Signed result in [min, max], with ERANGE and clamping. */
static long long to_signed(const char *s, char **end, int base,
                           long long min, long long max)
{
    int negative, overflow;
    unsigned long long v;
    const char *e = parse_integer(s, base, &negative, &v, &overflow);

    if (end)
        *end = (char *)e;

    unsigned long long limit = negative ? 0ull - (unsigned long long)min
                                        : (unsigned long long)max;

    if (overflow || v > limit)
    {
        errno = ERANGE;
        return negative ? min : max;
    }

    return negative ? (long long)(0ull - v) : (long long)v;
}

/* Unsigned result up to max; a leading '-' negates it (as C says). */
static unsigned long long to_unsigned(const char *s, char **end, int base,
                                      unsigned long long max)
{
    int negative, overflow;
    unsigned long long v;
    const char *e = parse_integer(s, base, &negative, &v, &overflow);

    if (end)
        *end = (char *)e;

    if (overflow || v > max)
    {
        errno = ERANGE;
        return max;
    }

    return negative ? (0ull - v) & max : v;
}

long strtol(const char *s, char **end, int base)
{
    return (long)to_signed(s, end, base, LONG_MIN, LONG_MAX);
}

unsigned long strtoul(const char *s, char **end, int base)
{
    return (unsigned long)to_unsigned(s, end, base, ULONG_MAX);
}

long long strtoll(const char *s, char **end, int base)
{
    return to_signed(s, end, base, LLONG_MIN, LLONG_MAX);
}

unsigned long long strtoull(const char *s, char **end, int base)
{
    return to_unsigned(s, end, base, ULLONG_MAX);
}

long long strtoimax(const char *s, char **end, int base)
{
    return strtoll(s, end, base);
}

unsigned long long strtoumax(const char *s, char **end, int base)
{
    return strtoull(s, end, base);
}

int atoi(const char *s)
{
    return (int)strtol(s, NULL, 10);
}

long atol(const char *s)
{
    return strtol(s, NULL, 10);
}

long long atoll(const char *s)
{
    return strtoll(s, NULL, 10);
}

int abs(int x)
{
    return x < 0 ? -x : x;
}

long labs(long x)
{
    return x < 0 ? -x : x;
}

long long llabs(long long x)
{
    return x < 0 ? -x : x;
}

div_t div(int num, int den)
{
    div_t r = { num / den, num % den };

    return r;
}

ldiv_t ldiv(long num, long den)
{
    ldiv_t r = { num / den, num % den };

    return r;
}

/* ------------------------------------------------------------------ */
/* Sorting and searching                                               */
/* ------------------------------------------------------------------ */

static void swap_bytes(char *a, char *b, size_t size)
{
    if (a == b)
        return;

    /* Word at a time when both are aligned (the usual int/pointer case). */
    if (((unsigned long)a | (unsigned long)b | size) % sizeof(long) == 0)
    {
        for (long *x = (long *)a, *y = (long *)b; size; size -= sizeof(long))
        {
            long t = *x;
            *x++ = *y;
            *y++ = t;
        }
        return;
    }

    while (size--)
    {
        char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

typedef int (*cmp_fn)(const void *, const void *);

static void insertion_sort(char *base, size_t n, size_t size, cmp_fn cmp)
{
    for (size_t i = 1; i < n; i++)
    {
        for (size_t j = i; j > 0 && cmp(base + (j - 1) * size, base + j * size) > 0; j--)
            swap_bytes(base + (j - 1) * size, base + j * size, size);
    }
}

/*
 * Quicksort with a median-of-three pivot, insertion sort for short runs,
 * and recursion only into the smaller half (stack depth O(log n)).
 */
void qsort(void *array, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    char *base = array;

    while (n > 8)
    {
        char *lo = base;
        char *mid = base + (n / 2) * size;
        char *hi = base + (n - 1) * size;

        /* Order lo <= mid <= hi, then use mid as the pivot (moved to lo). */
        if (cmp(mid, lo) < 0)
            swap_bytes(mid, lo, size);
        if (cmp(hi, mid) < 0)
        {
            swap_bytes(hi, mid, size);
            if (cmp(mid, lo) < 0)
                swap_bytes(mid, lo, size);
        }

        swap_bytes(lo, mid, size);

        /* Hoare partition around the pivot at lo. */
        char *i = lo;
        char *j = hi + size;

        for (;;)
        {
            do
                i += size;
            while (i < hi && cmp(i, lo) < 0);

            do
                j -= size;
            while (cmp(j, lo) > 0);

            if (i >= j)
                break;

            swap_bytes(i, j, size);
        }

        swap_bytes(lo, j, size);

        size_t left = (size_t)(j - base) / size;
        size_t right = n - left - 1;

        if (left < right)
        {
            qsort(base, left, size, cmp);
            base = j + size;
            n = right;
        }
        else
        {
            qsort(j + size, right, size, cmp);
            n = left;
        }
    }

    insertion_sort(base, n, size, cmp);
}

void *bsearch(const void *key, const void *array, size_t n, size_t size,
              int (*cmp)(const void *, const void *))
{
    const char *base = array;

    while (n > 0)
    {
        const char *mid = base + (n / 2) * size;
        int c = cmp(key, mid);

        if (c == 0)
            return (void *)mid;

        if (c > 0)
        {
            base = mid + size;
            n -= n / 2 + 1;
        }
        else
        {
            n /= 2;
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Environment                                                         */
/* ------------------------------------------------------------------ */

/*
 * "NAME=value" strings, NULL-terminated. The kernel does not pass an
 * environment to new programs yet (ROADMAP 6.5 B), so it starts empty;
 * setenv() builds a malloc'ed copy.
 */
static char *empty_env[] = { NULL };
char **environ = empty_env;
static int env_owned;   /* environ (the array) was malloc'ed here */

/* Index of name in environ, or -1. len = strlen(name). */
static int env_find(const char *name, size_t len)
{
    for (int i = 0; environ[i]; i++)
    {
        if (strncmp(environ[i], name, len) == 0 && environ[i][len] == '=')
            return i;
    }

    return -1;
}

char *getenv(const char *name)
{
    size_t len = strlen(name);
    int i = env_find(name, len);

    return i < 0 ? NULL : environ[i] + len + 1;
}

static int env_count(void)
{
    int n = 0;

    while (environ[n])
        n++;

    return n;
}

/* Puts entry ("NAME=value") in place of name, or appends it. */
static int env_put(char *entry, size_t name_len)
{
    int i = env_find(entry, name_len);

    if (i >= 0)
    {
        environ[i] = entry;
        return 0;
    }

    int n = env_count();
    char **grown = env_owned ? realloc(environ, (n + 2) * sizeof(char *))
                             : malloc((n + 2) * sizeof(char *));

    if (!grown)
        return -1;

    if (!env_owned)
        memcpy(grown, environ, n * sizeof(char *));

    grown[n] = entry;
    grown[n + 1] = NULL;
    environ = grown;
    env_owned = 1;

    return 0;
}

static int valid_env_name(const char *name)
{
    if (!name || !*name || strchr(name, '='))
    {
        errno = EINVAL;
        return 0;
    }

    return 1;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!valid_env_name(name))
        return -1;

    size_t len = strlen(name);

    if (!overwrite && env_find(name, len) >= 0)
        return 0;

    char *entry = malloc(len + strlen(value) + 2);

    if (!entry)
        return -1;

    strcpy(entry, name);
    entry[len] = '=';
    strcpy(entry + len + 1, value);

    /* Replaced strings are not freed: getenv() results may still point at them. */
    if (env_put(entry, len) != 0)
    {
        free(entry);
        return -1;
    }

    return 0;
}

int putenv(char *entry)
{
    char *eq = strchr(entry, '=');

    if (!eq || eq == entry)
    {
        errno = EINVAL;
        return -1;
    }

    return env_put(entry, (size_t)(eq - entry));
}

int unsetenv(const char *name)
{
    if (!valid_env_name(name))
        return -1;

    size_t len = strlen(name);
    int i;

    while ((i = env_find(name, len)) >= 0)
    {
        for (; environ[i]; i++)
            environ[i] = environ[i + 1];
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

/*
 * Appends path's components to out (an absolute path, len bytes long),
 * folding "." and "..". Returns the new length, or -1 if it is too long.
 */
static int append_path(char *out, int len, const char *path)
{
    while (*path)
    {
        while (*path == '/')
            path++;

        if (!*path)
            break;

        const char *name = path;
        int n = 0;

        while (path[n] && path[n] != '/')
            n++;

        path += n;

        if (n == 1 && name[0] == '.')
            continue;

        if (n == 2 && name[0] == '.' && name[1] == '.')
        {
            while (len > 0 && out[len - 1] != '/')
                len--;

            if (len > 1)
                len--;      /* the '/' itself, except the root's */

            out[len] = '\0';
            continue;
        }

        if (n > NAME_MAX || len + 1 + n >= PATH_MAX)
            return -1;

        if (len > 1)
            out[len++] = '/';

        memcpy(out + len, name, n);
        len += n;
        out[len] = '\0';
    }

    return len;
}

/*
 * The absolute path with "." and ".." folded (there are no symbolic links
 * to follow). Fails with ENOENT (or another stat error) if it does not exist.
 */
char *realpath(const char *path, char *resolved)
{
    char out[PATH_MAX];
    int len;

    if (!path)
    {
        errno = EINVAL;
        return NULL;
    }

    if (!*path)
    {
        errno = ENOENT;
        return NULL;
    }

    if (path[0] == '/')
    {
        strcpy(out, "/");
    }
    else if (!getcwd(out, sizeof(out)))
    {
        return NULL;
    }

    len = append_path(out, (int)strlen(out), path);

    if (len < 0)
    {
        errno = ENAMETOOLONG;
        return NULL;
    }

    struct stat st;

    if (stat(out, &st) != 0)
        return NULL;

    if (!resolved && !(resolved = malloc(PATH_MAX)))
        return NULL;

    strcpy(resolved, out);

    return resolved;
}

/* ------------------------------------------------------------------ */
/* unistd.h / sys/wait.h helpers that are not system calls themselves  */
/* ------------------------------------------------------------------ */

unsigned int sleep(unsigned int seconds)
{
    unsigned int start = uptime_ms();

    if (sys_sleep((int)(seconds * 1000)) == 0)
        return 0;

    /*
     * Cut short by a signal handler: the seconds left, to the nearest one.
     * Rounding up (or down) would turn a millisecond more (or less) than
     * whole seconds into a second of difference.
     */
    unsigned int slept = uptime_ms() - start;
    unsigned int total = seconds * 1000;

    return slept >= total ? 0 : (total - slept + 500) / 1000;
}

int msleep(unsigned int ms)
{
    return sys_sleep((int)ms);
}

pid_t wait(int *status)
{
    return waitpid(-1, status, 0);
}

/* ------------------------------------------------------------------ */
/* Random numbers                                                      */
/* ------------------------------------------------------------------ */

static unsigned long rand_state = 1;

/* The LCG from the C standard's example. */
int rand(void)
{
    rand_state = rand_state * 1103515245 + 12345;

    return (int)((rand_state / 65536) % 32768);
}

void srand(unsigned int seed)
{
    rand_state = seed;
}
