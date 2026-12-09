#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>

/* ls [-a] [path...]: type, size, modification time and name of each entry (dirs end in '/'). */
static char type_char(unsigned int mode)
{
    switch (mode & S_IFMT)
    {
        case S_IFDIR:  return 'd';
        case S_IFCHR:  return 'c';
        case S_IFIFO:  return 'p';
        case S_IFSOCK: return 's';
        default:       return '-';
    }
}

/* A readdir d_type as the same letter. */
static char dtype_char(unsigned int type)
{
    switch (type)
    {
        case DT_DIR:  return 'd';
        case DT_CHR:  return 'c';
        case DT_FIFO: return 'p';
        case DT_SOCK: return 's';
        default:      return '-';
    }
}

/* "2026-11-30 14:05", or blanks if the time is unknown. */
static const char *when(long mtime)
{
    static char buf[20];
    time_t t = mtime;

    if (!mtime || !strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", gmtime(&t)))
        return "                ";

    return buf;
}

static int list(const char *path, int all, int header)
{
    struct stat st;

    if (stat(path, &st) != 0)
    {
        fprintf(stderr, "ls: %s: not found\n", path);
        return 1;
    }

    if (!S_ISDIR(st.st_mode))
    {
        printf("%c %8lu  %s  %s\n", type_char(st.st_mode), st.st_size, when(st.st_mtime), path);
        return 0;
    }

    DIR *dir = opendir(path);

    if (!dir)
    {
        fprintf(stderr, "ls: %s: cannot open\n", path);
        return 1;
    }

    if (header)
        printf("%s:\n", path);

    struct dirent *e;
    char full[PATH_MAX];
    int slash = path[strlen(path) - 1] == '/';

    while ((e = readdir(dir)) != NULL)
    {
        if (!all && e->d_name[0] == '.')
            continue;

        unsigned int size = 0;
        long mtime = 0;

        snprintf(full, sizeof(full), "%s%s%s", path, slash ? "" : "/", e->d_name);

        if (stat(full, &st) == 0)
        {
            size = st.st_size;
            mtime = st.st_mtime;
        }

        printf("%c %8u  %s  %s%s\n", dtype_char(e->d_type), size, when(mtime), e->d_name,
               e->d_type == DT_DIR ? "/" : "");
    }

    closedir(dir);

    return 0;
}

int main(int argc, char **argv)
{
    int all = 0, first = 1, status = 0;

    if (argc > 1 && strcmp(argv[1], "-a") == 0)
        all = 1, first = 2;

    if (first >= argc)
        return list(".", all, 0);

    int many = argc - first > 1;

    for (int i = first; i < argc; i++)
    {
        status |= list(argv[i], all, many);

        if (many && i + 1 < argc)
            putchar('\n');
    }

    return status;
}
