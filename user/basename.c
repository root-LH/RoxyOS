#include "util.h"

/*
 * basename path [suffix], basename [-a] [-s suffix] path...: the last part
 * of each path, without the suffix (unless that is all there is).
 */
static void show(const char *path, const char *suffix)
{
    size_t end = strlen(path);

    if (end == 0)
    {
        putchar('\n');
        return;
    }

    while (end > 1 && path[end - 1] == '/')
        end--;

    size_t begin = end;

    while (begin > 0 && path[begin - 1] != '/')
        begin--;

    if (begin == end)       /* "/" */
        begin--;

    size_t len = end - begin, cut = suffix ? strlen(suffix) : 0;

    if (cut < len && cut > 0 && memcmp(path + end - cut, suffix, cut) == 0)
        len -= cut;

    fwrite(path + begin, 1, len, stdout);
    putchar('\n');
}

int main(int argc, char **argv)
{
    const char *suffix = NULL;
    int many = 0, c;

    start("basename");

    while ((c = getopt(argc, argv, "as:")) != -1)
    {
        if (c == '?')
            goto usage;

        if (c == 's')
            suffix = optarg;

        many = 1;
    }

    int left = argc - optind;

    if (left < 1 || (!many && left > 2))
        goto usage;

    if (!many && left == 2)
        show(argv[optind], argv[optind + 1]);

    for (int i = optind; i < argc && (many || left == 1); i++)
        show(argv[i], suffix);

    return finish(0);

usage:
    fprintf(stderr, "Usage: basename path [suffix] | basename [-a] [-s suffix] path...\n");
    return 1;
}
