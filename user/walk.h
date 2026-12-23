#ifndef USER_WALK_H
#define USER_WALK_H

#include <dirent.h>
#include <sys/stat.h>
#include "util.h"

/* Directory trees, for find and du. */

/* "dir/name" (malloc'ed). */
static inline char *join_path(const char *dir, const char *name)
{
    size_t len = strlen(dir);
    char *path = xrealloc(NULL, len + strlen(name) + 2);

    strcpy(path, dir);

    if (len == 0 || dir[len - 1] != '/')
        path[len++] = '/';

    strcpy(path + len, name);
    return path;
}

/*
 * The names in a directory, without "." and ".." (malloc'ed, NULL at the
 * end), or NULL after a message. All are read before any is visited: a
 * process has few descriptors, and find -delete changes the directory.
 */
static inline char **read_names(const char *path)
{
    DIR *dir = opendir(path);
    char **names = NULL;
    size_t count = 0, room = 0;
    struct dirent *e;

    if (!dir)
    {
        complain(path);
        return NULL;
    }

    do
    {
        do
            e = readdir(dir);
        while (e && (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0));

        if (count == room)
        {
            room = room ? room * 2 : 16;
            names = xrealloc(names, room * sizeof(*names));
        }

        names[count++] = e ? xstrdup(e->d_name) : NULL;
    }
    while (e);

    closedir(dir);
    return names;
}

/*
 * Whether path (st: its lstat) is a directory to go into. /proc/<pid>/cwd
 * looks like one, but is another place in the tree: following it could go
 * round in circles.
 */
static inline int is_real_dir(const char *path, const struct stat *st)
{
    char target[8];

    return S_ISDIR(st->st_mode) && readlink(path, target, sizeof(target)) < 0;
}

#endif
