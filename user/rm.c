#include "walk.h"

/*
 * rm [-rf] file...: removes files. -r also directories with all that is in
 * them. -f: missing files are not an error.
 */

static int force, recursive;

static int removed(int result, const char *path)
{
    if (result == 0 || (force && errno == ENOENT))
        return 0;

    complain(path);
    return 1;
}

static int remove_path(const char *path)
{
    struct stat st;
    int status = 0;

    if (lstat(path, &st) != 0)
        return removed(-1, path);

    if (!S_ISDIR(st.st_mode))
        return removed(unlink(path), path);

    if (!recursive)
    {
        errno = EISDIR;
        return removed(-1, path);
    }

    if (is_real_dir(path, &st))
    {
        char **names = read_names(path);

        if (!names)
            return 1;

        for (char **n = names; *n; n++)
        {
            char *full = join_path(path, *n);

            status |= remove_path(full);
            free(full);
            free(*n);
        }

        free(names);
    }

    return status ? status : removed(rmdir(path), path);
}

/* "/", ".", "..", "a/..": surely a mistake */
static int is_unsafe(const char *path)
{
    size_t len = strlen(path);

    while (len > 0 && path[len - 1] == '/')
        len--;

    size_t start = len;

    while (start > 0 && path[start - 1] != '/')
        start--;

    return (*path && len == 0) || (len - start == 1 && path[start] == '.') ||
           (len - start == 2 && path[start] == '.' && path[start + 1] == '.');
}

int main(int argc, char **argv)
{
    int c, status = 0;

    start("rm");

    while ((c = getopt(argc, argv, "rRf")) != -1)
    {
        force |= c == 'f';
        recursive |= c == 'r' || c == 'R';

        if (c == '?')
            return 1;
    }

    if (optind >= argc && !force)
    {
        fprintf(stderr, "usage: rm [-rf] file...\n");
        return 1;
    }

    for (int i = optind; i < argc; i++)
    {
        if (recursive && is_unsafe(argv[i]))
        {
            fprintf(stderr, "rm: %s: not removed\n", argv[i]);
            status = 1;
        }
        else
            status |= remove_path(argv[i]);
    }

    return status;
}
