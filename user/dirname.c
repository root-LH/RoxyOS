#include "util.h"

/* dirname path...: each path without its last part ("." if there is no other). */
int main(int argc, char **argv)
{
    start("dirname");

    if (getopt(argc, argv, "") != -1 || optind >= argc)
    {
        fprintf(stderr, "Usage: dirname path...\n");
        return 1;
    }

    for (int i = optind; i < argc; i++)
    {
        const char *path = argv[i];
        size_t len = strlen(path);

        while (len > 1 && path[len - 1] == '/')
            len--;
        while (len > 0 && path[len - 1] != '/')
            len--;
        while (len > 1 && path[len - 1] == '/')
            len--;

        if (len == 0)
            puts(".");
        else
            printf("%.*s\n", (int)len, path);
    }

    return finish(0);
}
