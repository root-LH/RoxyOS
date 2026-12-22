#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>

/* stat path...: type, size, inode, link count and modification time. */
int main(int argc, char **argv)
{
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

        const char *type = S_ISREG(st.st_mode) ? "file" : S_ISDIR(st.st_mode) ? "directory"
                         : S_ISCHR(st.st_mode) ? "device" : S_ISFIFO(st.st_mode) ? "pipe"
                         : S_ISSOCK(st.st_mode) ? "socket" : "?";

        printf("%s: %s, %lu bytes, inode %lu, %lu link(s), mode %o, modified %s\n", argv[i],
               type, st.st_size, st.st_ino, (unsigned long)st.st_nlink, st.st_mode & 07777u, when);
    }

    return status;
}
