#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <setjmp.h>
#include <math.h>
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* libc (ROADMAP 6.5 A): errno, FILE streams, printf, strto*, qsort, setjmp, 64-bit math. */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-34s %s\n", what, ok ? "ok" : "FAIL");

    if (!ok)
        failures++;
}

/* snprintf into a buffer and compare. */
static int fmt_is(const char *expect, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static int fmt_is(const char *expect, const char *fmt, ...)
{
    char buf[128];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (strcmp(buf, expect) != 0)
    {
        printf("  \"%s\": got \"%s\", want \"%s\"\n", fmt, buf, expect);
        return 0;
    }

    return 1;
}

static void test_errno(void)
{
    struct stat st;

    errno = 0;
    check("stat missing -> ENOENT", stat("/no/such", &st) == -1 && errno == ENOENT);
    check("open missing -> ENOENT", open("nope", O_RDONLY) == -1 && errno == ENOENT);
    check("close bad fd -> EBADF", close(42) == -1 && errno == EBADF);
    check("mkdir existing -> EEXIST", mkdir("/bin", 0755) == -1 && errno == EEXIST);
    check("rmdir non-empty -> ENOTEMPTY", rmdir("/bin") == -1 && errno == ENOTEMPTY);
    check("unlink a dir -> EISDIR", unlink("/bin") == -1 && errno == EISDIR);
    check("chdir to a file -> ENOTDIR", chdir("/bin/sh") == -1 && errno == ENOTDIR);
    check("open dir for writing -> EISDIR", open("/bin", O_WRONLY) == -1 && errno == EISDIR);
    check("lseek on console -> ESPIPE", lseek(1, 0, SEEK_SET) == -1 && errno == ESPIPE);
    check("create in /dev -> EROFS", open("/dev/x", O_WRONLY | O_CREAT) == -1 && errno == EROFS);
    check("kill missing pid -> ESRCH", kill(12345, SIGKILL) == -1 && errno == ESRCH);
    check("waitpid no child -> ECHILD", waitpid(-1, NULL, 0) == -1 && errno == ECHILD);
    check("exec missing -> ENOENT", exec("/bin/nothing", NULL) == -1 && errno == ENOENT);
    check("name too long -> ENAMETOOLONG",
          mkdir("abcdefghijklmnopqrstuvwxyz0123", 0755) == -1 && errno == ENAMETOOLONG);
    check("strerror(ENOENT)", strcmp(strerror(ENOENT), "No such file or directory") == 0);
    check("strerror(unknown)", strcmp(strerror(999), "Unknown error 999") == 0);
}

static void test_stdio(void)
{
    FILE *f = fopen("/tmp/libc.txt", "w");

    check("fopen w", f != NULL);
    check("fprintf", fprintf(f, "line %d\n", 1) == 7);
    check("fputs + fputc", fputs("line 2", f) == 0 && fputc('\n', f) == '\n');
    check("fwrite", fwrite("abcdefgh", 2, 4, f) == 4);
    check("ftell (buffered) = 22", ftell(f) == 22);
    check("fclose", fclose(f) == 0);

    struct stat st;
    check("size on disk = 22", stat("/tmp/libc.txt", &st) == 0 && st.st_size == 22);

    char line[32];

    f = fopen("/tmp/libc.txt", "r");
    check("fopen r", f != NULL);
    check("fgets line 1", fgets(line, sizeof(line), f) && strcmp(line, "line 1\n") == 0);
    check("fgetc", fgetc(f) == 'l');
    check("ungetc + fgetc", ungetc('L', f) == 'L' && fgetc(f) == 'L');
    check("ftell after ungetc = 8", ftell(f) == 8);
    check("fseek SEEK_SET", fseek(f, 14, SEEK_SET) == 0);

    char data[8];
    check("fread 8", fread(data, 1, 8, f) == 8 && memcmp(data, "abcdefgh", 8) == 0);
    check("fgetc at EOF", fgetc(f) == EOF && feof(f));
    check("fseek SEEK_END -3", fseek(f, -3, SEEK_END) == 0 && fgetc(f) == 'f' && !feof(f));
    rewind(f);
    check("rewind", fgetc(f) == 'l' && ftell(f) == 1);
    check("fputc on read-only fails", fputc('x', f) == EOF && ferror(f));
    clearerr(f);
    check("clearerr", !ferror(f) && !feof(f));
    fclose(f);

    /* r+: write in the middle, read back, without explicit flushes. */
    f = fopen("/tmp/libc.txt", "r+");
    check("fopen r+", f != NULL);
    fseek(f, 5, SEEK_SET);
    fputc('X', f);
    check("read after write", fgetc(f) == '\n');
    fseek(f, 0, SEEK_SET);
    check("write visible", fgets(line, sizeof(line), f) && strcmp(line, "line X\n") == 0);
    fclose(f);

    f = fopen("/tmp/libc.txt", "a");
    fputs("Z", f);
    fclose(f);
    check("append mode", stat("/tmp/libc.txt", &st) == 0 && st.st_size == 23);

    /* getline grows its buffer. */
    char *buf = NULL;
    size_t size = 0;

    f = fopen("/tmp/libc.txt", "r");
    check("getline", getline(&buf, &size, f) == 7 && strcmp(buf, "line X\n") == 0);
    check("getline 2", getline(&buf, &size, f) == 7);
    check("getline last", getline(&buf, &size, f) == 9 && strcmp(buf, "abcdefghZ") == 0);
    check("getline EOF", getline(&buf, &size, f) == -1);
    free(buf);
    fclose(f);

    /* A large write bypasses the buffer. */
    f = fopen("/tmp/libc.big", "w+");
    static char big[5000];

    for (int i = 0; i < (int)sizeof(big); i++)
        big[i] = (char)('a' + i % 26);

    check("fwrite 5000", fwrite(big, 1, sizeof(big), f) == sizeof(big));
    rewind(f);

    static char back[5000];
    check("fread 5000", fread(back, 1, sizeof(back), f) == sizeof(back) &&
                        memcmp(big, back, sizeof(big)) == 0);
    fclose(f);

    f = fopen("/no/dir/file", "w");
    check("fopen bad path -> NULL, ENOENT", !f && errno == ENOENT);
    f = fopen("/tmp/libc.txt", "q");
    check("fopen bad mode -> EINVAL", !f && errno == EINVAL);

    int fd = open("/tmp/libc.txt", O_RDONLY);
    f = fdopen(fd, "r");
    check("fdopen", f && fileno(f) == fd && fgetc(f) == 'l');
    fclose(f);

    check("remove", remove("/tmp/libc.txt") == 0 && remove("/tmp/libc.big") == 0 &&
                    stat("/tmp/libc.txt", &st) == -1);
}

static void test_printf(void)
{
    check("%d %5d %-5d| %05d", fmt_is("-42   -42 -42  | -0042", "%d %5d %-5d| %05d", -42, -42, -42, -42));
    check("%u %x %X %o %#x %#o", fmt_is("42 2a 2A 52 0x2a 052", "%u %x %X %o %#x %#o", 42u, 42u, 42u, 42u, 42u, 42u));
    check("%lld LLONG_MIN", fmt_is("-9223372036854775808", "%lld", LLONG_MIN));
    check("%llu ULLONG_MAX", fmt_is("18446744073709551615", "%llu", ULLONG_MAX));
    check("%llx", fmt_is("123456789abcdef0", "%llx", 0x123456789abcdef0ULL));
    check("%" PRId64 " / %hhd %hd", fmt_is("-5 / -1 -1", "%" PRId64 " / %hhd %hd", (int64_t)-5, 255, 65535));
    check("%zu %ld %jd", fmt_is("7 -7 7", "%zu %ld %jd", (size_t)7, -7L, (intmax_t)7));
    check("%.3s %10s|%-4s|", fmt_is("abc      hello|hi  |", "%.3s %10s|%-4s|", "abcdef", "hello", "hi"));
    check("%f", fmt_is("3.141593", "%f", 3.14159265));
    check("%.2f %.0f %.0f", fmt_is("2.50 2 -4", "%.2f %.0f %.0f", 2.499999, 2.4, -3.5));
    check("ties to even", fmt_is("2 0.12 0.38 3", "%.0f %.2f %.2f %.0f", 2.5, 0.125, 0.375, 2.5000001));
    check("%8.3f %-8.2f| %+f", fmt_is("   1.500 -0.25   | +0.000000", "%8.3f %-8.2f| %+f", 1.5, -0.25, 0.0));
    check("%f big", fmt_is("12345678901234.000000", "%f", 12345678901234.0));
    check("%f small", fmt_is("0.000001", "%f", 0.000001));
    check("%e", fmt_is("1.234500e+03 -1.0e-05", "%e %.1e", 1234.5, -0.00001));
    check("%E %.0e", fmt_is("1.000000E+100 5e+00", "%E %.0e", 1e100, 5.0));
    check("%g", fmt_is("100000 1e+06 0.0001 1e-05", "%g %g %g %g", 100000.0, 1e6, 0.0001, 0.00001));
    check("%g trims", fmt_is("3.14159 2.5 0 1.5e+10", "%g %g %g %g", 3.14159265, 2.5, 0.0, 1.5e10));
    check("%#g %.3g", fmt_is("2.00000 1.23e+04", "%#g %.3g", 2.0, 12345.0));
    check("inf nan", fmt_is("inf -inf nan INF", "%f %f %f %F", INFINITY, -INFINITY, NAN, INFINITY));
    check("all digits, exact ties", fmt_is("1000000000000000019884624838656 156002 2.67 1.005",
          "%.0f %.6g %.2f %g", 1e30, 156001.5, 2.675, 1.005));
    check("smallest and largest", fmt_is("4.9406564584124654418e-324 1.79769313486231570815e+308",
          "%.19e %.20e", 4.9406564584124654e-324, 1.7976931348623157e308));
    check("sin cos atan2", fmt_is("0.841470984808 -0.416146836547 -0.544021110889 3.14159265359 -0.463647609001",
          "%.12g %.12g %.12g %.12g %.12g", sin(1.0), cos(2.0), sin(10.0), atan2(0.0, -1.0), atan2(-1.0, 2.0)));
    check("%Lf", fmt_is("0.100000", "%Lf", 0.1L));
    check("%010.3f", fmt_is("-00003.142", "%010.3f", -3.14159));

    int n = 0;
    char buf[8];
    check("%n", fmt_is("abc", "abc%n", &n) && n == 3);
    check("snprintf truncates", snprintf(buf, sizeof(buf), "%s", "0123456789") == 10 &&
                                strcmp(buf, "0123456") == 0);
}

static void test_strings(void)
{
    char buf[32];

    check("memmove overlap", (strcpy(buf, "abcdef"), memmove(buf + 2, buf, 4),
                              strcmp(buf, "ababcd") == 0));
    const char *hello = "hello";
    check("memchr", memchr(hello, 'l', 5) == hello + 2 && memchr(hello, 'z', 5) == NULL);
    check("strncmp", strncmp("abcx", "abcy", 3) == 0 && strncmp("abcx", "abcy", 4) < 0);
    check("strrchr", strcmp(strrchr("a/b/c", '/'), "/c") == 0);
    check("strspn/strcspn", strspn("  x", " ") == 2 && strcspn("abc;d", ";") == 3);
    check("strpbrk", strcmp(strpbrk("key=value", "=:"), "=value") == 0);

    char *dup = strndup("abcdef", 3);
    check("strndup", strcmp(dup, "abc") == 0);
    free(dup);

    char toks[] = " a, b ,,c ";
    char *save;
    char *t1 = strtok_r(toks, " ,", &save);
    char *t2 = strtok_r(NULL, " ,", &save);
    char *t3 = strtok_r(NULL, " ,", &save);
    check("strtok_r", strcmp(t1, "a") == 0 && strcmp(t2, "b") == 0 && strcmp(t3, "c") == 0 &&
                      strtok_r(NULL, " ,", &save) == NULL);
    check("strcasecmp", strcasecmp("HeLLo", "hello") == 0 && strncasecmp("ABx", "aby", 2) == 0);

    strcpy(buf, "ab");
    check("strncat", strcmp(strncat(buf, "cdef", 2), "abcd") == 0);
}

static void test_numbers(void)
{
    char *end;

    check("strtol hex/neg", strtol("  -0x1F z", &end, 0) == -31 && *end == ' ');
    check("strtol octal", strtol("0755", NULL, 0) == 0755);
    check("strtol base 36", strtol("zz", NULL, 36) == 1295);
    check("strtol \"0x\" alone", strtol("0xg", &end, 16) == 0 && *end == 'x');
    errno = 0;
    check("strtol overflow", strtol("99999999999999999999", NULL, 10) == LONG_MAX && errno == ERANGE);
    errno = 0;
    check("strtol underflow", strtol("-99999999999999999999", NULL, 10) == LONG_MIN && errno == ERANGE);
    check("strtoul -1", strtoul("-1", NULL, 10) == ULONG_MAX);
    check("strtoul 0xFFFFFFFF", strtoul("0xFFFFFFFF", NULL, 16) == 0xFFFFFFFFul);
    check("strtoll", strtoll("-9223372036854775808", NULL, 10) == LLONG_MIN);
    check("strtoull", strtoull("18446744073709551615", NULL, 10) == ULLONG_MAX);
    errno = 0;
    check("strtoull overflow", strtoull("18446744073709551616", NULL, 10) == ULLONG_MAX &&
                               errno == ERANGE);
    check("no digits: end = start", strtol("xyz", &end, 10) == 0 && strcmp(end, "xyz") == 0);

    check("strtod 1.5", strtod("1.5", &end) == 1.5 && *end == '\0');
    check("strtod 1e10", strtod("1e10", NULL) == 1e10);
    check("strtod -2.5e-3", strtod("-2.5e-3", NULL) == -2.5e-3);
    check("strtod 0.1", strtod("0.1", NULL) == 0.1);
    check("strtod 3.14159265358979", strtod("3.14159265358979", NULL) == 3.14159265358979);
    check("strtod 1.7976931348623157e308",
          strtod("1.7976931348623157e308", NULL) == 1.7976931348623157e308);
    check("strtod 2.2250738585072014e-308",
          strtod("2.2250738585072014e-308", NULL) == 2.2250738585072014e-308);
    check("strtod hex 0x1.8p3", strtod("0x1.8p3", NULL) == 12.0);
    check("strtod \"1e\" stops", strtod("1e", &end) == 1.0 && *end == 'e');
    check("strtod .5", strtod(".5", NULL) == 0.5);
    check("strtod inf/nan", isinf(strtod("-Infinity", NULL)) && isnan(strtod("nan", NULL)));
    errno = 0;
    check("strtod overflow", strtod("1e999", NULL) == HUGE_VAL && errno == ERANGE);
    check("atof", atof("  42.25xyz") == 42.25);
    check("strtold: more than 19 digits", strtold("18446744073709551616", NULL) == 4294967296.0L * 4294967296.0L &&
                                          strtold("0.12500000000000000000000", NULL) == 0.125L &&
                                          strtold("184467440737095516160000000000", NULL) ==
                                          4294967296.0L * 4294967296.0L * 1e10L);

    /* 64-bit division runtime */
    volatile unsigned long long a = 0xFFFFFFFFFFFFFFFFULL, b = 10;
    check("u64 / 10", a / b == 1844674407370955161ULL && a % b == 5);
    b = 0x100000001ULL;
    check("u64 / big divisor", a / b == 0xFFFFFFFFULL && a % b == 0);
    volatile long long c = -1000000000000LL, d = 7;
    check("s64 / and %", c / d == -142857142857LL && c % d == -1);
    d = -3;
    check("s64 neg divisor", c / d == 333333333333LL && c % d == -1);
    volatile int sh = 40;
    check("64-bit shifts", (a << sh) == 0xFFFFFF0000000000ULL && (a >> sh) == 0xFFFFFFULL &&
                           ((long long)c >> 4) == -62500000000LL);
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;

    return (x > y) - (x < y);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void test_sort(void)
{
    int v[200];

    srand(1);

    for (int i = 0; i < 200; i++)
        v[i] = rand() % 100;

    qsort(v, 200, sizeof(int), cmp_int);

    int sorted = 1;

    for (int i = 1; i < 200; i++)
        sorted &= v[i - 1] <= v[i];

    check("qsort 200 ints", sorted);

    const char *words[] = { "pear", "apple", "fig", "kiwi", "banana" };

    qsort(words, 5, sizeof(words[0]), cmp_str);
    check("qsort strings", strcmp(words[0], "apple") == 0 && strcmp(words[4], "pear") == 0);

    const char *key = "fig";
    const char **hit = bsearch(&key, words, 5, sizeof(words[0]), cmp_str);
    check("bsearch", hit && strcmp(*hit, "fig") == 0);

    key = "plum";
    check("bsearch missing", bsearch(&key, words, 5, sizeof(words[0]), cmp_str) == NULL);

    qsort(v, 0, sizeof(int), cmp_int);
    check("qsort empty", 1);
}

static jmp_buf jump;
static int depth;

/* Recurses until depth 50, then jumps straight back to test_setjmp. */
static int dive(int n)
{
    depth = n;

    if (n == 50)
        longjmp(jump, n);

    if (n > 50)
        return 0;   /* not reached */

    return dive(n + 1) + 1;
}

static void test_setjmp(void)
{
    volatile int calls = 0;
    int r = setjmp(jump);

    calls++;

    if (r == 0)
        dive(0);

    check("longjmp from deep recursion", r == 50 && depth == 50 && calls == 2);

    if (setjmp(jump) == 0)
        longjmp(jump, 0);
    else
        check("longjmp(0) returns 1", 1);
}

static int exit_order[2];
static int exit_count;

static void on_exit_a(void) { exit_order[exit_count++] = 1; }

static void test_env_misc(void)
{
    check("getenv unset", getenv("LT_VAR") == NULL);
    check("setenv", setenv("LT_VAR", "/root", 1) == 0 && strcmp(getenv("LT_VAR"), "/root") == 0);
    check("setenv no overwrite", setenv("LT_VAR", "/x", 0) == 0 && strcmp(getenv("LT_VAR"), "/root") == 0);
    check("setenv overwrite", setenv("LT_VAR", "/x", 1) == 0 && strcmp(getenv("LT_VAR"), "/x") == 0);
    check("getenv prefix", setenv("LT_VARDIR", "y", 1) == 0 && strcmp(getenv("LT_VAR"), "/x") == 0);
    check("unsetenv", unsetenv("LT_VAR") == 0 && getenv("LT_VAR") == NULL && getenv("LT_VARDIR"));
    check("setenv bad name", setenv("A=B", "c", 1) == -1 && errno == EINVAL);

    char path[PATH_MAX];

    chdir("/tmp");
    check("realpath relative", realpath("../bin/./sh", path) && strcmp(path, "/bin/sh") == 0);
    check("realpath /..", realpath("/../..", path) && strcmp(path, "/") == 0);
    check("realpath missing", realpath("nope", path) == NULL && errno == ENOENT);

    char *p = realpath(".", NULL);
    check("realpath malloc", p && strcmp(p, "/tmp") == 0);
    free(p);
    chdir("/");

    check("atexit", atexit(on_exit_a) == 0);

    bool b = true;
    check("stdbool / stdint / limits", b && sizeof(int64_t) == 8 && INT32_MAX == INT_MAX &&
                                       UINT64_MAX == ULLONG_MAX && CHAR_BIT == 8);

    assert(1 + 1 == 2);
    check("assert(true)", 1);
}

static void test_math(void)
{
    check("floor/ceil", floor(-1.5) == -2 && ceil(-1.5) == -1 && floor(2.0) == 2 && ceil(0.2) == 1);
    check("trunc/round", trunc(-2.7) == -2 && round(2.5) == 3 && round(-2.5) == -3);
    check("fabs/fmod", fabs(-3.0) == 3 && fmod(7.5, 2) == 1.5 && fmod(-7.5, 2) == -1.5);
    check("sqrt", sqrt(2.0) == 1.4142135623730951 && sqrt(144) == 12);

    int e;
    double m = frexp(48.0, &e);
    check("frexp/ldexp", m == 0.75 && e == 6 && ldexp(0.75, 6) == 48.0);

    double ip;
    check("modf", modf(-3.25, &ip) == -0.25 && ip == -3);
    check("pow", pow(2, 10) == 1024 && pow(2, -2) == 0.25 && fabs(pow(2, 0.5) - M_SQRT2) < 1e-15);
    check("exp/log", fabs(exp(1) - M_E) < 1e-15 && fabs(log(M_E) - 1) < 1e-15 &&
                     fabs(log10(1000) - 3) < 1e-15);
    check("isnan/isinf/isfinite", isnan(NAN) && isinf(-HUGE_VAL) && isfinite(1.0) && !isfinite(NAN));
}

/*
 * What differs between i386 and x86-64: the width of long and pointers, and
 * arguments in registers. Compiled by gcc on the host and by tcc inside.
 */
typedef struct { long a, b, c; } big_t;
typedef struct { double x; int n; } pair_t;

/* fmt: i int, l long, L long long, d double, D long double, p pointer, B big_t, P pair_t. */
static long double add_up(const char *fmt, ...)
{
    long double sum = 0;
    va_list ap, copy;

    va_start(ap, fmt);
    va_copy(copy, ap);

    for (int pass = 0; pass < 2; pass++)
    {
        va_list *from = pass ? &copy : &ap;

        for (const char *f = fmt; *f; f++)
        {
            switch (*f)
            {
                case 'i': sum += va_arg(*from, int); break;
                case 'l': sum += va_arg(*from, long); break;
                case 'L': sum += va_arg(*from, long long); break;
                case 'd': sum += va_arg(*from, double); break;
                case 'D': sum += va_arg(*from, long double); break;
                case 'p': sum += *va_arg(*from, int *); break;
                case 'B': { big_t b = va_arg(*from, big_t); sum += b.a + b.b + b.c; break; }
                case 'P': { pair_t p = va_arg(*from, pair_t); sum += p.x + p.n; break; }
            }
        }
    }

    va_end(copy);
    va_end(ap);

    return sum;
}

static void test_abi(void)
{
    int five = 5;
    big_t big = { 100, 200, 300 };
    pair_t pair = { 0.5, 7 };

    check("sizes", sizeof(long) == sizeof(void *) && sizeof(size_t) == sizeof(long) &&
                   sizeof(ssize_t) == sizeof(long) && sizeof(uintptr_t) == sizeof(void *) &&
                   sizeof(int64_t) == 8 && sizeof(LONG_MAX) == sizeof(long));
    check("varargs: more than fit in registers",
          add_up("iiiiiiiiii", 1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 110 &&
          add_up("dddddddddd", 1., 2., 3., 4., 5., 6., 7., 8., 9., 10.) == 110);
    check("varargs: kinds mixed",
          add_up("idlDLpidDdld", 1, 0.5, 2l, 0.25L, 3ll, &five, -1, 1.5, 2.25L, 4.0, -7l, 8.0) == 39);
    check("varargs: structs", add_up("iBdPi", 1, big, 0.25, pair, 2) == 1221.5L);

    char buf[128];

    snprintf(buf, sizeof(buf), "%d %s %ld %f %zu %Lg %c %lld %x %.1f", -1, "two", 3l, 4.5,
             (size_t)5, 6.25L, '7', 8ll, 9u, 10.5);
    check("printf: many arguments", strcmp(buf, "-1 two 3 4.500000 5 6.25 7 8 9 10.5") == 0);

    check("printf %ld at the limits", fmt_is(sizeof(long) == 8 ? "9223372036854775807" : "2147483647", "%ld", LONG_MAX) &&
                                      fmt_is(sizeof(long) == 8 ? "ffffffffffffffff" : "ffffffff", "%lx", ULONG_MAX) &&
                                      fmt_is(sizeof(long) == 8 ? "18446744073709551615" : "4294967295", "%zu", SIZE_MAX));
    check("PRId64, PRIuPTR", fmt_is("-5000000000 7", "%" PRId64 " %" PRIuPTR, (int64_t)-5000000000, (uintptr_t)7));

    long back = 0, x = LONG_MIN + 5;
    void *ptr = 0;

    snprintf(buf, sizeof(buf), "%ld %p", x, (void *)&back);
    check("long and pointer printed and read back", sscanf(buf, "%ld %p", &back, &ptr) == 2 && back == x &&
                                                    ptr == &back);
    check("strtol round trip", strtol(buf, NULL, 10) == x);

    int aligned = 1;

    for (int i = 1; i < 60; i++)
        aligned &= (uintptr_t)malloc(i) % (2 * sizeof(void *)) == 0;

    check("malloc alignment", aligned);

    /* unsigned 64-bit <-> floating point, above 2^63 */
    volatile unsigned long long u = 0xC000000000000000ull;
    volatile double d = (double)u;
    volatile float fl = (float)u;
    volatile long double ld = u;

    check("u64 to floating point", d == 13835058055282163712.0 && fl == d && ld == d);
    check("floating point to u64", (unsigned long long)d == u && (unsigned long long)fl == u &&
                                   (unsigned long long)ld == u);
}

int main(void)
{
    test_errno();
    test_stdio();
    test_printf();
    test_strings();
    test_numbers();
    test_sort();
    test_setjmp();
    test_env_misc();
    test_math();
    test_abi();

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);

    /* Buffered output still pending at exit is flushed by exit(). */
    FILE *f = fopen("/tmp/libc.exit", "w");
    fputs("flushed by exit", f);

    return failures ? 1 : 0;
}
