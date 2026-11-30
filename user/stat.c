#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>

/* stat path...: type, size, inode, link count and modification time. */
int main(int argc, char **argv)
{
    static const char *const types[] = { "?", "file", "device", "directory", "pipe" };
    int status = 0;

    if (argc < 2)
    {
        fprintf(stderr, "Usage: stat <path>...\n");
        return 1;
    }

    for (int i = 1; i < argc; i++)
    {
        struct stat st;

        if (stat(argv[i], &st) != 0)
        {
            fprintf(stderr, "stat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }

        char when[32] = "-";
        time_t mtime = st.st_mtime;

        if (mtime)
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", gmtime(&mtime));

        printf("%s: %s, %u bytes, inode %u, %u link(s), modified %s\n", argv[i],
               st.st_mode < 5 ? types[st.st_mode] : "?", st.st_size, st.st_ino,
               st.st_nlink, when);
    }

    return status;
}
