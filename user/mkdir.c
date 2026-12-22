#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

/* mkdir [-p] dir...: creates directories; -p also missing parents, and existing ones are fine. */

static int make(const char *path, int parents)
{
    struct stat st;

    if (mkdir(path, 0755) == 0)
        return 0;

    int error = errno;

    if (parents && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        return 0;

    errno = error;

    return -1;
}

int main(int argc, char **argv)
{
    int status = 0;
    int parents = argc > 1 && strcmp(argv[1], "-p") == 0;

    if (argc < 2 + parents)
    {
        fprintf(stderr, "Usage: mkdir [-p] <dir>...\n");
        return 1;
    }

    for (int i = 1 + parents; i < argc; i++)
    {
        /* Each parent first: the path up to every '/' inside it. */
        for (char *p = argv[i] + 1; parents && argv[i][0] && *p; p++)
        {
            if (*p == '/')
            {
                *p = '\0';
                make(argv[i], 1);       /* a failure shows up below */
                *p = '/';
            }
        }

        if (make(argv[i], parents) != 0)
        {
            fprintf(stderr, "mkdir: cannot create %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }

    return status;
}
