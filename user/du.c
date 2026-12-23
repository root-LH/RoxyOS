#include "walk.h"

/*
 * du [-a] [-s] [-c] [-h] [-k] [-b] [-d depth] [path...]: disk space used by
 * each directory with all that is in it, in KB (default: the working directory).
 *   -a  files too              -s  only a total for each path (= -d 0)
 *   -c  and a total of all     -d  only so many levels down
 *   -h  1.5K 20M ...           -b  bytes in files, not blocks used
 */
static int files_too, human, bytes, status;
static long max_depth = -1;

static void show(unsigned long long size, const char *path)
{
    if (bytes && !human)
    {
        printf("%llu\t%s\n", size, path);
    }
    else if (!human)
    {
        printf("%llu\t%s\n", (size + 1023) / 1024, path);
    }
    else
    {
        static const char units[] = "\0KMGTP";
        unsigned long long unit = 1;
        int u = 0;

        while (size > 1023 * unit && units[u + 1])
        {
            unit *= 1024;
            u++;
        }

        /* Rounded up, with one decimal below 10. */
        unsigned long long tenths = (size * 10 + unit - 1) / unit;

        if (u == 0)
            printf("%llu\t%s\n", size, path);
        else if (tenths < 100)
            printf("%llu.%llu%c\t%s\n", tenths / 10, tenths % 10, units[u], path);
        else
            printf("%llu%c\t%s\n", (size + unit - 1) / unit, units[u], path);
    }
}

static unsigned long long usage_of(const char *path, long depth)
{
    struct stat st;

    if (lstat(path, &st) != 0)
    {
        /* Listed but gone by now is no error (/proc is full of that). */
        if (depth > 0 && errno == ENOENT)
            return 0;

        fflush(stdout);
        complain(path);
        status = 1;
        return 0;
    }

    /* What a directory itself takes counts as space, not as bytes. */
    unsigned long long size = !bytes ? (unsigned long long)st.st_blocks * 512 : S_ISREG(st.st_mode) ? st.st_size : 0;
    int dir = is_real_dir(path, &st);

    if (dir)
    {
        char **names = read_names(path);

        if (!names)
            status = 1;

        for (char **n = names; n && *n; n++)
        {
            char *child = join_path(path, *n);

            size += usage_of(child, depth + 1);
            free(child);
            free(*n);
        }

        free(names);
    }

    if (depth == 0 || ((dir || files_too) && (max_depth < 0 || depth <= max_depth)))
        show(size, path);

    return size;
}

int main(int argc, char **argv)
{
    unsigned long long total = 0;
    int show_total = 0, c;

    start("du");

    while ((c = getopt(argc, argv, "aschkbd:")) != -1)
    {
        switch (c)
        {
            case 'a': files_too = 1; break;
            case 's': max_depth = 0; break;
            case 'c': show_total = 1; break;
            case 'h': human = 1; break;
            case 'k': human = bytes = 0; break;
            case 'b': bytes = 1; break;
            case 'd': max_depth = number_arg(optarg, 1000000); break;
            default:
                fprintf(stderr, "Usage: du [-a] [-s] [-c] [-h] [-k] [-b] [-d depth] [path...]\n");
                return 1;
        }
    }

    if (optind >= argc)
        total = usage_of(".", 0);

    for (int i = optind; i < argc; i++)
        total += usage_of(argv[i], 0);

    if (show_total)
        show(total, "total");

    return finish(status);
}
