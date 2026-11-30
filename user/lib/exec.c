#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

/* exec family, isatty and access: thin layers over the system calls. */

int sys_isatty(int fd);

int exec(const char *path, char *const argv[])
{
    return execve(path, argv, environ);
}

int execv(const char *path, char *const argv[])
{
    return execve(path, argv, environ);
}

int execvp(const char *file, char *const argv[])
{
    /* A name with a '/' is a path; only bare names are searched. */
    if (strchr(file, '/'))
        return execve(file, argv, environ);

    const char *path = getenv("PATH");

    if (!path || !*path)
        path = DEFAULT_PATH;

    size_t len = strlen(file);
    int error = ENOENT;

    for (;;)
    {
        const char *end = strchr(path, ':');
        size_t entry = end ? (size_t)(end - path) : strlen(path);
        char full[PATH_MAX];

        /* An empty entry ("::", or one at either end) means the working directory. */
        const char *dir = entry ? path : ".";
        size_t dir_len = entry ? entry : 1;

        if (dir_len + 1 + len < sizeof(full))
        {
            memcpy(full, dir, dir_len);
            full[dir_len] = '/';
            memcpy(full + dir_len + 1, file, len + 1);

            execve(full, argv, environ);

            /* Not there: keep looking. Anything else (ENOEXEC, E2BIG...) is the answer. */
            if (errno != ENOENT && errno != ENOTDIR)
                error = errno;
        }

        if (!end)
            break;

        path = end + 1;
    }

    errno = error;

    return -1;
}

int isatty(int fd)
{
    return sys_isatty(fd) == 1;
}

int access(const char *path, int mode)
{
    struct stat st;

    if (stat(path, &st) != 0)
        return -1;

    /* No permissions: anything that exists can be read and written, */
    if (mode & ~(R_OK | W_OK | X_OK))
    {
        errno = EINVAL;
        return -1;
    }

    /* but only regular files and directories can be "executed". */
    if ((mode & X_OK) && st.st_mode != S_IFREG && st.st_mode != S_IFDIR)
    {
        errno = EACCES;
        return -1;
    }

    return 0;
}
