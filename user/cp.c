#include <sys/time.h>
#include "walk.h"

/*
 * cp [-prf] from to, cp [-prf] from... directory: copies files. A target
 * that is a directory means "into that directory". -p keeps the time of
 * the last change, -r (or -R, -a, which also means -p) copies directories
 * with all that is in them. -f is accepted.
 */

static int keep_time, recursive;

/* The directory being filled: "cp -r a a/b" must not copy it into itself. */
static struct stat made;
static int have_made;

static const char *base_name(const char *path)
{
    const char *base = path;

    for (const char *p = path; *p; p++)
    {
        if (*p == '/' && p[1] && p[1] != '/')
            base = p + 1;
    }

    return base;
}

static int set_time(const char *path, const struct stat *st)
{
    struct timeval times[2];

    if (!keep_time)
        return 0;

    memset(times, 0, sizeof(times));
    times[0].tv_sec = times[1].tv_sec = st->st_mtime;

    if (utimes(path, times) == 0)
        return 0;

    complain(path);
    return 1;
}

static int copy_file(const char *from, const char *to, const struct stat *from_st)
{
    static char buf[16384];
    struct stat st;
    int n, status = 0;
    int src = open(from, O_RDONLY);

    if (src < 0)
    {
        complain(from);
        return 1;
    }

    /* Truncating the target would destroy the source. */
    if (stat(to, &st) == 0 && st.st_ino == from_st->st_ino && st.st_dev == from_st->st_dev)
    {
        fprintf(stderr, "cp: %s and %s are the same file\n", from, to);
        close(src);
        return 1;
    }

    int dst = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);

    if (dst < 0)
    {
        complain(to);
        close(src);
        return 1;
    }

    while ((n = (int)read(src, buf, sizeof(buf))) > 0)
    {
        int done = (int)write(dst, buf, (size_t)n);

        if (done != n)
        {
            if (done >= 0)
                errno = ENOSPC;

            complain(to);
            status = 1;
            break;
        }
    }

    if (n < 0)
    {
        complain(from);
        status = 1;
    }

    close(src);

    if (close(dst) != 0)
    {
        complain(to);
        status = 1;
    }

    return status ? status : set_time(to, from_st);
}

static int copy(const char *from, const char *to)
{
    struct stat st, to_st;
    int status = 0;

    if (stat(from, &st) != 0)
    {
        complain(from);
        return 1;
    }

    if (!S_ISDIR(st.st_mode))
    {
        if (S_ISREG(st.st_mode))
            return copy_file(from, to, &st);

        fprintf(stderr, "cp: %s: not a regular file\n", from);
        return 1;
    }

    if (!recursive)
    {
        fprintf(stderr, "cp: %s is a directory (use -r)\n", from);
        return 1;
    }

    if (have_made && st.st_ino == made.st_ino && st.st_dev == made.st_dev)
    {
        fprintf(stderr, "cp: %s: not copied into itself\n", from);
        return 1;
    }

    char **names = read_names(from);

    if (!names)
        return 1;

    if ((stat(to, &to_st) != 0 || !S_ISDIR(to_st.st_mode)) && mkdir(to, 0777) != 0)
    {
        complain(to);
        status = 1;
    }
    else
    {
        if (!have_made && stat(to, &made) == 0)
            have_made = 1;

        for (char **n = names; *n; n++)
        {
            char *a = join_path(from, *n), *b = join_path(to, *n);

            status |= copy(a, b);
            free(a);
            free(b);
        }

        status |= set_time(to, &st);
    }

    for (char **n = names; *n; n++)
        free(*n);

    free(names);
    return status;
}

int main(int argc, char **argv)
{
    struct stat st;
    int c, status = 0;

    start("cp");

    while ((c = getopt(argc, argv, "aprRf")) != -1)
    {
        keep_time |= c == 'p' || c == 'a';
        recursive |= c == 'r' || c == 'R' || c == 'a';

        if (c == '?')
            argc = 0;
    }

    int count = argc - optind - 1;

    if (count < 1)
    {
        fprintf(stderr, "usage: cp [-prf] from to\n       cp [-prf] from... directory\n");
        return 1;
    }

    const char *to = argv[argc - 1];
    int into = stat(to, &st) == 0 && S_ISDIR(st.st_mode);

    if (count > 1 && !into)
    {
        fprintf(stderr, "cp: %s: not a directory\n", to);
        return 1;
    }

    for (int i = optind; i < argc - 1; i++)
    {
        char *path = into ? join_path(to, base_name(argv[i])) : xstrdup(to);

        have_made = 0;
        status |= copy(argv[i], path);
        free(path);
    }

    return status;
}
