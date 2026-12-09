#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int __getcwd(char *buf, size_t size);

DIR *opendir(const char *path)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0)
        return NULL;

    DIR *dir = malloc(sizeof(DIR));

    if (!dir)
    {
        close(fd);
        return NULL;
    }

    dir->fd = fd;
    dir->pos = dir->len = 0;

    return dir;
}

struct dirent *readdir(DIR *dir)
{
    if (dir->pos >= dir->len)
    {
        int n = getdents64(dir->fd, dir->buf, sizeof(dir->buf));

        if (n <= 0)
            return NULL;

        dir->len = n;
        dir->pos = 0;
    }

    struct dirent *e = (struct dirent *)(dir->buf + dir->pos);

    dir->pos += e->d_reclen;

    return e;
}

int closedir(DIR *dir)
{
    int r = close(dir->fd);

    free(dir);

    return r;
}

char *getcwd(char *buf, size_t size)
{
    return __getcwd(buf, size) < 0 ? NULL : buf;
}
