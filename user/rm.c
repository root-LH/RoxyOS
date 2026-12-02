#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* rm [-f] file...: removes files (not directories, not files still open).
   -f: missing files are not an error. */
int main(int argc, char **argv)
{
    int status = 0, force = 0, first = 1;

    if (argc > 1 && strcmp(argv[1], "-f") == 0)
    {
        force = 1;
        first = 2;
    }

    if (argc <= first && !force)
    {
        fprintf(stderr, "Usage: rm [-f] <file>...\n");
        return 1;
    }

    for (int i = first; i < argc; i++)
    {
        if (unlink(argv[i]) != 0)
        {
            if (force && access(argv[i], F_OK) != 0)
                continue;

            fprintf(stderr, "rm: cannot remove %s (missing, a directory, or open)\n", argv[i]);
            status = 1;
        }
    }

    return status;
}
