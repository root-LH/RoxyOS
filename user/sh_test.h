#ifndef USER_SH_TEST_H
#define USER_SH_TEST_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The shell's test, [ and printf. */

/* ------------------------------------------------------------------ */
/* test                                                                */
/* ------------------------------------------------------------------ */

static char **test_arg;
static int test_left;           /* arguments not used yet */
static int test_bad;            /* a message has been printed */

static int test_error(const char *what, const char *arg)
{
    if (!test_bad)
        fprintf(stderr, "test: %s: %s\n", arg, what);

    test_bad = 1;
    return 0;
}

static long long test_number(const char *s)
{
    char *end;
    long long n = strtoll(s, &end, 10);

    while (*end == ' ' || *end == '\t' || *end == '\n')
        end++;

    if (end == s || *end)
        test_error("not a number", s);

    return n;
}

static int test_unary(char op, const char *arg)
{
    struct stat st;

    switch (op)
    {
        case 'n': return *arg != '\0';
        case 'z': return *arg == '\0';
        case 't': return isatty((int)test_number(arg));
    }

    if (op == 'h' || op == 'L')
        return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);

    if (stat(arg, &st) != 0)
        return 0;

    switch (op)
    {
        case 'f': return S_ISREG(st.st_mode);
        case 'd': return S_ISDIR(st.st_mode);
        case 'c': return S_ISCHR(st.st_mode);
        case 'b': return S_ISBLK(st.st_mode);
        case 'p': return S_ISFIFO(st.st_mode);
        case 'S': return S_ISSOCK(st.st_mode);
        case 's': return st.st_size > 0;
        case 'r': return access(arg, R_OK) == 0;
        case 'w': return access(arg, W_OK) == 0;
        case 'x': return access(arg, X_OK) == 0;
        default:  return 1;     /* -e */
    }
}

/* The number of the binary operator s, -1 if it is none */
static int test_operator(const char *s)
{
    static const char *const ops[] =
        { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge", "-nt", "-ot", "-ef" };

    for (int i = 0; i < (int)(sizeof(ops) / sizeof(ops[0])); i++)
    {
        if (strcmp(s, ops[i]) == 0)
            return i;
    }

    return -1;
}

static int test_binary(int op, const char *a, const char *b)
{
    struct stat sa, sb;

    if (op < 5)
    {
        int c = strcmp(a, b);

        return op < 2 ? c == 0 : op == 2 ? c != 0 : op == 3 ? c < 0 : c > 0;
    }

    if (op < 11)
    {
        long long x = test_number(a), y = test_number(b);

        switch (op)
        {
            case 5:  return x == y;
            case 6:  return x != y;
            case 7:  return x < y;
            case 8:  return x <= y;
            case 9:  return x > y;
            default: return x >= y;
        }
    }

    int have_a = stat(a, &sa) == 0, have_b = stat(b, &sb) == 0;

    if (op == 13)
        return have_a && have_b && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;

    /* A missing file is older than any other. */
    if (!have_a || !have_b)
        return op == 11 ? have_a && !have_b : !have_a && have_b;

    return op == 11 ? sa.st_mtime > sb.st_mtime : sa.st_mtime < sb.st_mtime;
}

static int test_or(void);

static int test_primary(void)
{
    if (test_left == 0)
        return test_error("an argument is missing", "end");

    char *a = test_arg[0];

    /* "x = y" first: x may look like an operator. */
    if (test_left >= 3 && test_operator(test_arg[1]) >= 0)
    {
        int r = test_binary(test_operator(test_arg[1]), a, test_arg[2]);

        test_arg += 3;
        test_left -= 3;
        return r;
    }

    test_arg++;
    test_left--;

    if (test_left > 0 && strcmp(a, "!") == 0)
        return !test_primary();

    if (test_left > 0 && strcmp(a, "(") == 0)
    {
        int r = test_or();

        if (test_left == 0 || strcmp(test_arg[0], ")") != 0)
            return test_error("missing )", "(");

        test_arg++;
        test_left--;
        return r;
    }

    if (test_left > 0 && a[0] == '-' && a[1] && !a[2] && strchr("nzthLfdcbpSsrwxe", a[1]))
    {
        test_left--;
        return test_unary(a[1], *test_arg++);
    }

    return *a != '\0';
}

static int test_and(void)
{
    int r = test_primary();

    while (test_left > 0 && strcmp(test_arg[0], "-a") == 0)
    {
        test_arg++;
        test_left--;
        r &= test_primary();
    }

    return r;
}

static int test_or(void)
{
    int r = test_and();

    while (test_left > 0 && strcmp(test_arg[0], "-o") == 0)
    {
        test_arg++;
        test_left--;
        r |= test_and();
    }

    return r;
}

/* test expression, [ expression ]: 0 true, 1 false, 2 error */
static int builtin_test(int argc, char **argv)
{
    test_bad = 0;

    if (strcmp(argv[0], "[") == 0 && strcmp(argv[--argc], "]") != 0)
    {
        fprintf(stderr, "[: missing ]\n");
        return 2;
    }

    test_arg = argv + 1;
    test_left = argc - 1;

    if (test_left <= 0)
        return 1;

    int r = test_or();

    if (test_left > 0)
        test_error("unexpected argument", test_arg[0]);

    return test_bad ? 2 : !r;
}

/* ------------------------------------------------------------------ */
/* printf                                                              */
/* ------------------------------------------------------------------ */

/*
 * Prints the escape after the backslash at s; returns what follows it.
 * in_arg: as in %b, with \0ooo for \ooo and \c, which ends all output (NULL).
 */
static const char *print_escape(const char *s, int in_arg)
{
    static const char names[] = "abfnrtv\\\"'", values[] = "\a\b\f\n\r\t\v\\\"'";
    const char *p = *++s ? strchr(names, *s) : NULL;
    int n = 0, digits = 0;

    if (p)
    {
        putchar(values[p - names]);
        return s + 1;
    }

    if (in_arg && *s == 'c')
        return NULL;

    if (in_arg && *s == '0')
        s++, digits = -1;

    if (digits < 0 || (*s >= '0' && *s <= '7'))
    {
        for (digits = 0; digits < 3 && *s >= '0' && *s <= '7'; digits++)
            n = n * 8 + *s++ - '0';

        putchar(n & 0xFF);
        return s;
    }

    putchar('\\');
    return s;
}

static char **printf_arg;
static int printf_status;

static const char *printf_next(void)
{
    return *printf_arg ? *printf_arg++ : NULL;
}

static void printf_check(const char *s, const char *end)
{
    if (end == s || *end)
    {
        fprintf(stderr, "printf: %s: not a number\n", s);
        printf_status = 1;
    }
}

static long long printf_number(void)
{
    const char *s = printf_next();
    char *end;

    if (!s)
        return 0;

    /* 'c is the number of c. */
    if (*s == '\'' || *s == '"')
        return (unsigned char)s[1];

    long long n = *s == '-' ? strtoll(s, &end, 0) : (long long)strtoull(s, &end, 0);

    printf_check(s, end);
    return n;
}

/* Prints format once. Returns 0 if \c ended the output. */
static int printf_once(const char *f)
{
    while (*f)
    {
        char spec[32] = "%";
        size_t n = 1;
        int width[2], stars = 0;

        if (*f == '\\')
        {
            f = print_escape(f, 0);
            continue;
        }

        if (*f != '%')
        {
            putchar(*f++);
            continue;
        }

        if (*++f == '%')
        {
            putchar(*f++);
            continue;
        }

        while (*f && strchr("-+ #0123456789.*", *f) && n < sizeof(spec) - 4)
        {
            if (*f == '*' && stars < 2)
                width[stars++] = (int)printf_number();

            spec[n++] = *f++;
        }

        char c = *f;

        if (!c || !strchr("diouxXcsbeEfFgG", c))
        {
            fprintf(stderr, "printf: %%%c: bad conversion\n", c ? c : ' ');
            printf_status = 1;
            return 0;
        }

        f++;

#define PRINT(value) (stars == 0 ? printf(spec, value) : stars == 1 ? printf(spec, width[0], value) : \
                      printf(spec, width[0], width[1], value))
        if (strchr("diouxX", c))
        {
            spec[n++] = 'l';
            spec[n++] = 'l';
            spec[n] = c;

            long long value = printf_number();

            PRINT(value);
        }
        else if (strchr("eEfFgG", c))
        {
            const char *s = printf_next();
            char *end;
            double value = 0;

            if (s)
            {
                value = strtod(s, &end);
                printf_check(s, end);
            }

            spec[n] = c;
            PRINT(value);
        }
        else
        {
            const char *s = printf_next();

            if (!s)
                s = "";

            if (c == 'b')
            {
                while (*s)
                {
                    if (*s != '\\')
                        putchar(*s++);
                    else if (!(s = print_escape(s, 1)))
                        return 0;
                }
                continue;
            }

            char one[2] = { *s, '\0' };

            spec[n] = 's';
            PRINT(c == 'c' ? one : s);
        }
#undef PRINT
    }

    return 1;
}

/* printf format [argument...]: the format again as long as there are arguments */
static int builtin_printf(int argc, char **argv)
{
    int first = argc > 1 && strcmp(argv[1], "--") == 0 ? 2 : 1;

    if (argc <= first)
    {
        fprintf(stderr, "usage: printf format [argument...]\n");
        return 2;
    }

    printf_arg = argv + first + 1;
    printf_status = 0;

    char **before;

    do
        before = printf_arg;
    while (printf_once(argv[first]) && *printf_arg && printf_arg != before);

    return printf_status;
}

#endif
