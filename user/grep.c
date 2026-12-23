#include <ctype.h>
#include <limits.h>
#include <regex.h>
#include "walk.h"

/*
 * grep [options] pattern [file...]
 * grep [options] [-e pattern]... [-f file]... [file...]
 * Prints the lines in which one of the patterns (one per line) is found.
 *   -G  basic regular expressions (default)  -E  extended  -F  plain text
 *   -i  ignore case        -w  whole words only     -x  whole lines only
 *   -v  the other lines    -m n  stop after n lines
 *   -c  only count them    -l, -L  only the names of files with, without
 *   -o  only the parts that match            -q  nothing, only the exit code
 *   -n  line numbers       -H, -h  with, without file names
 *   -A n, -B n, -C n, -n   with n lines after, before, around
 *   -r  all files in directories             -s  no messages about files
 *   -a  print lines of binary files too
 * Exit code: 0 a line was found, 1 none, 2 an error.
 */

typedef struct
{
    const char *text;           /* -F */
    size_t len;
    regex_t re;
} pattern_t;

static pattern_t *patterns;
static int npatterns;
static int kind = 'G', ignore_case, words, whole_lines, invert, quiet, silent, only_match;
static int count_only, list_with, list_without, numbers, recursive, as_text;
static int show_name = -1;
static long max_count = LONG_MAX, before, after;
static int context;             /* -A, -B or -C was given, even with 0: "--" between groups */
static size_t hidden;           /* how much of the path is not shown: the "./" of -r without files */
static int found_any, status;

/* ---- Finding ------------------------------------------------------ */

static int same_text(const char *a, const char *b, size_t len)
{
    if (!ignore_case)
        return memcmp(a, b, len) == 0;

    for (size_t i = 0; i < len; i++)
    {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    }

    return 1;
}

/*
 * The leftmost longest match of p in line[from..to). cut: the line goes on
 * after to. Without m only whether there is one.
 */
static int find(const pattern_t *p, const char *line, size_t from, size_t to, int cut, regmatch_t *m)
{
    regmatch_t whole;

    if (kind != 'F')
    {
        regmatch_t *r = m ? m : &whole;

        r->rm_so = (regoff_t)from;
        r->rm_eo = (regoff_t)to;

        int e = regexec(&p->re, line, m ? 1 : 0, r, REG_STARTEND | (from ? REG_NOTBOL : 0) | (cut ? REG_NOTEOL : 0));

        if (e != 0 && e != REG_NOMATCH)
        {
            fflush(stdout);
            fprintf(stderr, "grep: line too long for a pattern with back-references\n");
            exit(2);
        }

        return e == 0;
    }

    for (size_t at = from; at + p->len <= to; at++)
    {
        if (p->len && !ignore_case)
        {
            const char *next = memchr(line + at, p->text[0], to - at - p->len + 1);

            if (!next)
                return 0;

            at = (size_t)(next - line);
        }

        if (same_text(line + at, p->text, p->len))
        {
            if (m)
            {
                m->rm_so = (regoff_t)at;
                m->rm_eo = (regoff_t)(at + p->len);
            }

            return 1;
        }
    }

    return 0;
}

static int word_char(const char *line, size_t len, regoff_t i)
{
    return i >= 0 && (size_t)i < len && (isalnum((unsigned char)line[i]) || line[i] == '_');
}

/* find, but with -w and -x: a shorter match, or one further right, may do where the first does not. */
static int find_bounded(const pattern_t *p, const char *line, size_t len, size_t from, regmatch_t *m)
{
    while (from <= len && find(p, line, from, len, 0, m))
    {
        regoff_t start = m->rm_so;

        if (whole_lines)
            return start == 0 && (size_t)m->rm_eo == len;

        for (;;)
        {
            if (!word_char(line, len, m->rm_so - 1) && !word_char(line, len, m->rm_eo))
                return 1;

            if (m->rm_eo == start || !find(p, line, (size_t)start, (size_t)m->rm_eo - 1, 1, m) || m->rm_so != start)
                break;
        }

        from = (size_t)start + 1;
    }

    return 0;
}

/* The first match of any pattern from from on, the longest there. */
static int find_first(const char *line, size_t len, size_t from, regmatch_t *best)
{
    int found = 0;

    for (int i = 0; i < npatterns; i++)
    {
        regmatch_t m;
        int ok = words || whole_lines ? find_bounded(&patterns[i], line, len, from, &m)
                                      : find(&patterns[i], line, from, len, 0, best ? &m : NULL);

        if (ok && !best)
            return 1;

        if (ok && (!found || m.rm_so < best->rm_so || (m.rm_so == best->rm_so && m.rm_eo > best->rm_eo)))
        {
            *best = m;
            found = 1;
        }
    }

    return found;
}

/* ---- One file ----------------------------------------------------- */

static void prefix(const char *name, unsigned long number, int mark)
{
    if (show_name)
        printf("%s%c", name, mark);

    if (numbers)
        printf("%lu%c", number, mark);
}

static void print_line(const char *name, unsigned long number, const char *line, size_t len, int mark)
{
    prefix(name, number, mark);
    fwrite(line, 1, len, stdout);
    putchar('\n');
}

static void print_matches(const char *name, unsigned long number, const char *line, size_t len)
{
    regmatch_t m;

    for (size_t from = 0; from <= len && find_first(line, len, from, &m); )
    {
        from = (size_t)m.rm_eo;

        if (m.rm_eo == m.rm_so)
        {
            from++;         /* nothing to print */
            continue;
        }

        prefix(name, number, ':');
        fwrite(line + m.rm_so, 1, (size_t)(m.rm_eo - m.rm_so), stdout);
        putchar('\n');
    }
}

/* Whether there are NULs in the first part of a file (not of a pipe: that would lose it). */
static int looks_binary(FILE *f)
{
    static char buf[32768];

    if (lseek(fileno(f), 0, SEEK_CUR) != 0)
        return 0;

    ssize_t n = read(fileno(f), buf, sizeof(buf));

    lseek(fileno(f), 0, SEEK_SET);
    return n > 0 && memchr(buf, '\0', (size_t)n) != NULL;
}

typedef struct { char *line; size_t len, room; } kept_t;

static void search(FILE *f, const char *name)
{
    static kept_t *kept;            /* the last lines, for -B: a ring of before + 1 */
    char *line = NULL;
    size_t room = 0;
    unsigned long number = 0, printed = 0;      /* printed: the number of the last line printed */
    long matches = 0, trailing = 0, n;
    int binary = !as_text && looks_binary(f);
    int lines = !quiet && !count_only && !list_with && !list_without;

    if (before && !kept)
    {
        kept = xrealloc(NULL, (size_t)before * sizeof(*kept));
        memset(kept, 0, (size_t)before * sizeof(*kept));
    }

    while ((matches < max_count || trailing > 0) && (n = getline(&line, &room, f)) >= 0)
    {
        size_t len = (size_t)n;

        if (len > 0 && line[len - 1] == '\n')
            len--;

        number++;

        if (matches < max_count && find_first(line, len, 0, NULL) != invert)
        {
            matches++;

            if (quiet && !status)
                exit(0);

            if (!lines && !count_only)
                break;

            if (lines && (binary || (!as_text && memchr(line, '\0', len))))
            {
                fflush(stdout);
                fprintf(stderr, "grep: %s: binary file matches\n", name);
                break;
            }

            if (lines)
            {
                unsigned long first = number > (unsigned long)before ? number - (unsigned long)before : 1;

                if (first <= printed)
                    first = printed + 1;

                /* "--" between groups that do not touch, also those of different files. */
                if (context && found_any && (first > printed + 1 || !printed))
                    puts("--");

                for (; first < number && !only_match; first++)
                {
                    kept_t *k = &kept[first % (unsigned long)before];

                    print_line(name, first, k->line, k->len, '-');
                }

                if (!only_match)
                    print_line(name, number, line, len, ':');
                else if (!invert)
                    print_matches(name, number, line, len);

                printed = number;
                trailing = after;
            }

            found_any = 1;
        }
        else if (trailing > 0)
        {
            trailing--;

            if (!only_match)
                print_line(name, number, line, len, '-');

            printed = number;
        }

        if (before)
        {
            /* This line goes into the ring, and what it pushes out takes the next one. */
            kept_t *k = &kept[number % (unsigned long)before], old = *k;

            k->line = line;
            k->len = len;
            k->room = room;
            line = old.line;
            room = old.room;
        }
    }

    free(line);

    if (ferror(f))
    {
        if (!silent)
        {
            fflush(stdout);
            complain(name);
        }

        status = 2;
        return;
    }

    if (count_only)
    {
        if (show_name)
            printf("%s:", name);

        printf("%ld\n", matches);
    }

    if ((list_with && matches) || (list_without && !matches))
        puts(name);

    if (matches)
        found_any = 1;
}

/* given: named on the command line. */
static void search_path(const char *path, int given)
{
    struct stat st;

    if (given && strcmp(path, "-") == 0)
    {
        search(stdin, "(standard input)");
        return;
    }

    if (stat(path, &st) != 0)
        goto failed;

    if (S_ISDIR(st.st_mode))
    {
        if (!recursive)
        {
            errno = EISDIR;
            goto failed;
        }

        if (!is_real_dir(path, &st))
            return;

        char **names = read_names(path);

        if (!names)
            status = 2;

        for (char **n = names; n && *n; n++)
        {
            char *child = join_path(path, *n);

            search_path(child, 0);
            free(child);
            free(*n);
        }

        free(names);
        return;
    }

    /* Reading a device or pipe met on the way could wait forever. */
    if (!given && !S_ISREG(st.st_mode))
        return;

    FILE *f = fopen(path, "r");

    if (!f)
        goto failed;

    search(f, path + hidden);
    fclose(f);
    return;

failed:
    if (!silent)
    {
        fflush(stdout);
        complain(path);
    }

    status = 2;
}

/* ---- Options ------------------------------------------------------ */

static void add_pattern(const char *text, size_t len)
{
    patterns = xrealloc(patterns, (size_t)(npatterns + 1) * sizeof(*patterns));

    char *copy = xrealloc(NULL, len + 1);

    memcpy(copy, text, len);
    copy[len] = '\0';
    patterns[npatterns].text = copy;
    patterns[npatterns++].len = len;
}

/* Each line of text is a pattern. */
static void add_patterns(const char *text)
{
    const char *end;

    while ((end = strchr(text, '\n')) != NULL)
    {
        add_pattern(text, (size_t)(end - text));
        text = end + 1;
    }

    add_pattern(text, strlen(text));
}

static void read_patterns(const char *path)
{
    FILE *f = open_input(path);
    char *line = NULL;
    size_t room = 0;
    long n;

    if (!f)
        exit(2);

    while ((n = getline(&line, &room, f)) >= 0)
        add_pattern(line, (size_t)n - (n > 0 && line[n - 1] == '\n'));

    free(line);

    if (close_input(f, path))
        exit(2);
}

static void compile_patterns(void)
{
    int flags = (kind == 'E' ? REG_EXTENDED : 0) | (ignore_case ? REG_ICASE : 0);

    for (int i = 0; i < npatterns && kind != 'F'; i++)
    {
        int e = regcomp(&patterns[i].re, patterns[i].text, flags);

        if (e)
        {
            char message[80];

            regerror(e, &patterns[i].re, message, sizeof(message));
            fprintf(stderr, "grep: %s: %s\n", patterns[i].text, message);
            exit(2);
        }
    }
}

static long count_arg(const char *s)
{
    char *end;
    long n = strtol(s, &end, 10);

    if (end == s || *end || n < 0)
    {
        fprintf(stderr, "grep: %s: bad number\n", s);
        exit(2);
    }

    return n;
}

int main(int argc, char **argv)
{
    int have_patterns = 0, digits = 0, c;
    long around = -1, more = -1, less = -1;

    start("grep");

    while ((c = getopt(argc, argv, "GEFivwxcnlLoqshHraRA:B:C:m:e:f:0123456789")) != -1)
    {
        switch (c)
        {
            case 'G':
            case 'E':
            case 'F': kind = c; break;
            case 'i': ignore_case = 1; break;
            case 'v': invert = 1; break;
            case 'w': words = 1; break;
            case 'x': whole_lines = 1; break;
            case 'c': count_only = 1; break;
            case 'n': numbers = 1; break;
            case 'l': list_with = 1; list_without = 0; break;
            case 'L': list_without = 1; list_with = 0; break;
            case 'o': only_match = 1; break;
            case 'q': quiet = 1; break;
            case 's': silent = 1; break;
            case 'h': show_name = 0; break;
            case 'H': show_name = 1; break;
            case 'r':
            case 'R': recursive = 1; break;
            case 'a': as_text = 1; break;
            case 'A': more = count_arg(optarg); break;
            case 'B': less = count_arg(optarg); break;
            case 'C': around = count_arg(optarg); break;
            case 'm': max_count = count_arg(optarg); break;
            case 'e': add_patterns(optarg); have_patterns = 1; break;
            case 'f': read_patterns(optarg); have_patterns = 1; break;
            default:
                if (!isdigit(c) || c == '?')
                    goto usage;

                around = (digits ? around * 10 : 0) + c - '0';
                digits = 1;

                if (around > 1000000)
                    around = 1000000;
                break;
        }
    }

    context = around >= 0 || more >= 0 || less >= 0;
    after = more >= 0 ? more : around >= 0 ? around : 0;
    before = less >= 0 ? less : around >= 0 ? around : 0;

    if (list_with || list_without)
        count_only = 0;

    if (!have_patterns)
    {
        if (optind >= argc)
            goto usage;

        add_patterns(argv[optind++]);
    }

    compile_patterns();

    if (show_name < 0)
        show_name = argc - optind > 1 || recursive;

    /* A recursive search that names one file shows it no more than a plain one. */
    if (recursive && argc - optind == 1 && show_name == 1)
    {
        struct stat st;

        if (stat(argv[optind], &st) == 0 && !S_ISDIR(st.st_mode))
            show_name = 0;
    }

    if (optind >= argc)
    {
        hidden = recursive ? 2 : 0;
        search_path(recursive ? "." : "-", 1);
    }

    for (int i = optind; i < argc; i++)
        search_path(argv[i], 1);

    c = finish(0) ? 2 : status;

    return c && !(quiet && found_any) ? c : found_any ? 0 : 1;

usage:
    fprintf(stderr, "Usage: grep [-EFGivwxcnlLoqshHra] [-A n] [-B n] [-C n] [-m n] pattern [file...]\n"
                    "       grep [options] [-e pattern]... [-f file]... [file...]\n");
    return 2;
}
