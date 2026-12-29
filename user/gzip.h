#ifndef USER_GZIP_H
#define USER_GZIP_H

#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "gz.h"
#include "options.h"
#include "walk.h"

/*
 * gzip, gunzip and zcat: gzip [-cdfklnqrtv] [-1 ... -9] [file...]
 * Each file is replaced with file.gz, or with -d the other way round. No
 * file, or "-": standard input to standard output.
 *   -c  to standard output, leaving the files alone; -k only keeps them
 *   -t  checks compressed files, -l lists their sizes
 *   -f  overwrites files, reads or writes compressed data on the terminal
 *   -r  the files in directories
 *   -n  without name and time in the header
 *   -1  fast ... -9 small (6)
 * Exit status: 1 after an error, 2 after a warning.
 */

static int decompress, to_stdout, force, keep, list, quiet, recursive, no_name, test_only, verbose;
static int level = 6;
static int status;

/* What is being written, removed if it is not completed. */
static const char *volatile unfinished;

static union
{
    gz_reader_t reader;
    gz_writer_t writer;
} state;

/* All of the input and output; for the ratio, what is not compressed data in the gzip file */
static unsigned long long bytes_in, bytes_out;
static unsigned long overhead;

static void fail(const char *name, const char *why)
{
    fflush(stdout);
    fprintf(stderr, "%s: %s: %s\n", prog, name, why);
    status = 1;
}

static void warn(const char *name, const char *why)
{
    if (!quiet)
    {
        fflush(stdout);
        fprintf(stderr, "%s: %s: %s\n", prog, name, why);
    }

    if (!status)
        status = 2;
}

static void interrupted(int sig)
{
    if (unfinished)
        unlink(unfinished);

    _exit(128 + sig);
}

static long read_input(void *arg, void *buf, size_t size)
{
    long n = read(*(int *)arg, buf, size);

    if (n > 0)
        bytes_in += (unsigned long long)n;

    return n;
}

static int write_output(void *arg, const void *buf, size_t size)
{
    const char *p = buf;

    bytes_out += size;

    while (size > 0)
    {
        ssize_t n = write(*(int *)arg, p, size);

        if (n <= 0)
            return -1;

        p += n;
        size -= (size_t)n;
    }

    return 0;
}

/* Compresses in to out. Returns 0, or -1 after a message. */
static int pack(int in, int out, const char *name, const char *stored_name, uint32_t mtime)
{
    static unsigned char buf[16384];
    gz_writer_t *w = &state.writer;
    long n;
    overhead = 18 + (stored_name ? strlen(stored_name) + 1 : 0);

    int bad = gz_begin(w, level, stored_name, mtime, write_output, &out);

    while (!bad && (n = read_input(&in, buf, sizeof(buf))) != 0)
    {
        if (n < 0)
        {
            fail(name, strerror(errno));
            return -1;
        }

        bad = gz_write(w, buf, (size_t)n);
    }

    if (bad || gz_end(w) != 0)
    {
        fail("write error", strerror(errno));
        return -1;
    }

    return 0;
}

/* Decompresses in to out (-1: nowhere). Returns 0, or -1 after a message. */
static int unpack(int in, int out, const char *name)
{
    static unsigned char buf[16384];
    gz_reader_t *r = &state.reader;
    long n;

    gz_open(r, read_input, &in);
    errno = 0;

    while ((n = gz_read(r, buf, sizeof(buf))) > 0)
    {
        if (out < 0)
            bytes_out += (unsigned long long)n;
        else if (write_output(&out, buf, (size_t)n) != 0)
        {
            fail("write error", strerror(errno));
            return -1;
        }
    }

    if (n < 0)
    {
        fail(name, errno ? strerror(errno) : r->error);
        return -1;
    }

    overhead = r->overhead;

    if (r->garbage)
        warn(name, "decompression OK, trailing garbage ignored");

    return 0;
}

/* How much smaller the file is compressed, in percent */
static double ratio(void)
{
    double packed = (double)(decompress ? bytes_in : bytes_out) - (double)overhead;
    double original = (double)(decompress ? bytes_out : bytes_in);

    return original ? 100.0 * (original - packed) / original : 0.0;
}

static int ends_with(const char *s, const char *end)
{
    size_t a = strlen(s), b = strlen(end);

    return a > b && strcmp(s + a - b, end) == 0;
}

/* The name of the output for path (malloc'ed), NULL if path should be left alone. */
static char *output_name(const char *path)
{
    char *name = xrealloc(NULL, strlen(path) + 4);

    strcpy(name, path);

    if (!decompress)
        return strcat(name, ".gz");

    if (ends_with(name, ".tgz"))
        strcpy(name + strlen(name) - 3, "tar");
    else if (ends_with(name, ".gz") && !ends_with(name, "/.gz"))
        name[strlen(name) - 3] = '\0';
    else
    {
        free(name);
        return NULL;
    }

    return name;
}

static void show_sizes(const char *path)
{
    static int titled;
    char *name = output_name(path);

    if (!titled++ && !quiet)
        printf("         compressed        uncompressed  ratio uncompressed_name\n");

    printf("%19llu %19llu %5.1f%% %s\n", bytes_in, bytes_out, ratio(),
           strcmp(path, "-") == 0 ? "stdout" : name ? name : path);
    free(name);
}

/* The name to store for path */
static const char *stored(const char *path)
{
    const char *base = strrchr(path, '/');

    return no_name ? NULL : base ? base + 1 : path;
}

/* One open file (st NULL: standard input), to standard output or nowhere. */
static void stream(int in, const char *path, const struct stat *st)
{
    int out = test_only || list ? -1 : STDOUT_FILENO;
    int bad;

    bytes_in = bytes_out = 0;
    bad = decompress ? unpack(in, out, path)
                     : pack(in, out, path, st ? stored(path) : NULL, st && !no_name ? (uint32_t)st->st_mtime : 0);

    if (bad)
        return;

    if (list)
        show_sizes(path);
    else if (verbose && test_only)
        fprintf(stderr, "%s:\t OK\n", path);
    else if (verbose)
        fprintf(stderr, "%s:\t%5.1f%%\n", path, ratio());
}

static void replace(int in, const char *path, const struct stat *st)
{
    char *target = output_name(path);

    if (!decompress && (ends_with(path, ".gz") || ends_with(path, ".tgz")))
    {
        if (!quiet)
            fprintf(stderr, "%s: %s: already has a .gz suffix -- unchanged\n", prog, path);
        goto done;
    }

    if (!target)
    {
        warn(path, "unknown suffix -- ignored");
        goto done;
    }

    if (force)
        unlink(target);

    int out = open(target, O_WRONLY | O_CREAT | O_EXCL, st->st_mode & 0777);

    if (out < 0)
    {
        if (errno == EEXIST)
            warn(target, "already exists; not overwritten");
        else
            fail(target, strerror(errno));

        goto done;
    }

    unfinished = target;
    bytes_in = bytes_out = 0;

    int bad = decompress ? unpack(in, out, path)
                         : pack(in, out, path, stored(path), no_name ? 0 : (uint32_t)st->st_mtime);

    if (close(out) != 0 && !bad)
    {
        fail(target, strerror(errno));
        bad = 1;
    }

    if (bad)
    {
        unlink(target);
        unfinished = NULL;
        goto done;
    }

    struct timeval times[2] = { { st->st_mtime, 0 }, { st->st_mtime, 0 } };

    utimes(target, times);
    unfinished = NULL;

    if (!keep && unlink(path) != 0)
        fail(path, strerror(errno));

    if (verbose)
        fprintf(stderr, "%s:\t%5.1f%% -- %s %s\n", path, ratio(),
                keep ? "created" : "replaced with", target);

done:
    free(target);
}

static void do_file(const char *path)
{
    struct stat st;

    if (strcmp(path, "-") == 0)
    {
        if (!force && !list && !test_only && isatty(decompress ? STDIN_FILENO : STDOUT_FILENO))
            fail(path, "compressed data is not for a terminal (-f does it anyway)");
        else
            stream(STDIN_FILENO, path, NULL);

        return;
    }

    if (stat(path, &st) != 0)
    {
        int error = errno;
        char *longer = xrealloc(NULL, strlen(path) + 4);

        /* gunzip file: file.gz is meant */
        strcat(strcpy(longer, path), ".gz");

        if (decompress && error == ENOENT && !ends_with(path, ".gz") && stat(longer, &st) == 0)
            do_file(longer);
        else
            fail(path, strerror(error));

        free(longer);
        return;
    }

    if (S_ISDIR(st.st_mode))
    {
        if (!recursive)
        {
            warn(path, "is a directory -- ignored");
            return;
        }

        char **names = is_real_dir(path, &st) ? read_names(path) : NULL;

        for (int i = 0; names && names[i]; i++)
        {
            char *name = join_path(path, names[i]);

            /* Only what there is something to do for, without a warning about the rest. */
            if (ends_with(name, ".gz") == decompress || (stat(name, &st) == 0 && S_ISDIR(st.st_mode)))
                do_file(name);

            free(name);
            free(names[i]);
        }

        free(names);
        return;
    }

    if (!to_stdout && !S_ISREG(st.st_mode))
    {
        warn(path, "is not a regular file -- ignored");
        return;
    }

    if (to_stdout && !force && !decompress && isatty(STDOUT_FILENO))
    {
        fail(path, "compressed data is not for a terminal (-f does it anyway)");
        return;
    }

    int in = open(path, O_RDONLY);

    if (in < 0)
    {
        fail(path, strerror(errno));
        return;
    }

    if (to_stdout)
        stream(in, path, &st);
    else
        replace(in, path, &st);

    close(in);
}

static int gzip_main(int argc, char **argv, const char *name)
{
    static const long_option_t long_options[] =
    {
        { "stdout", 'c', 0 }, { "to-stdout", 'c', 0 }, { "decompress", 'd', 0 }, { "uncompress", 'd', 0 },
        { "force", 'f', 0 }, { "keep", 'k', 0 }, { "list", 'l', 0 }, { "no-name", 'n', 0 },
        { "quiet", 'q', 0 }, { "recursive", 'r', 0 }, { "test", 't', 0 }, { "verbose", 'v', 0 },
        { "fast", '1', 0 }, { "best", '9', 0 }, { NULL, 0, 0 },
    };
    int c, files = 0;

    start(name);
    shorten_options(argv, long_options);
    signal(SIGINT, interrupted);
    signal(SIGTERM, interrupted);

    char **file = xrealloc(NULL, (size_t)argc * sizeof(char *));

    while ((c = next_word(argc, argv, "cdfklnqrtv123456789")) != -1)
    {
        switch (c)
        {
            case 1:   file[files++] = optarg; break;
            case 'c': to_stdout = 1; break;
            case 'd': decompress = 1; break;
            case 'f': force = 1; break;
            case 'k': keep = 1; break;
            case 'l': list = decompress = to_stdout = 1; break;
            case 'n': no_name = 1; break;
            case 'q': quiet = 1; break;
            case 'r': recursive = 1; break;
            case 't': test_only = decompress = to_stdout = 1; break;
            case 'v': verbose = 1; break;
            case '?':
                fprintf(stderr, "Usage: %s [-cdfklnqrtv] [-1 ... -9] [file...]\n", name);
                return 1;
            default:  level = c - '0'; break;
        }
    }

    if (files == 0)
        do_file("-");

    for (int i = 0; i < files; i++)
        do_file(file[i]);

    return finish(status);
}

#endif
