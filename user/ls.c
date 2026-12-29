#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * ls [-al1d] [path...]: type, size, modification time and name of each entry
 * (dirs end in '/').
 *   -a  also names that begin with a dot
 *   -l  the columns of other systems' ls -l
 *   -1  only the names, for scripts
 *   -d  a directory itself, not what is in it
 */
static int all, long_format, names_only, directories;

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

/* "Jan  2 14:05", or "Jan  2  2020" if that is half a year away. There are no owners or modes. */
static void show_long(const char *name, const struct stat *st)
{
    char month[8] = "", rest[8] = "";
    time_t t = st->st_mtime, now = time(NULL);
    const struct tm *tm = gmtime(&t);
    char type = type_char(st->st_mode);

    strftime(month, sizeof(month), "%b", tm);
    strftime(rest, sizeof(rest), t > now || now - t > 182L * 86400 ? " %Y" : "%H:%M", tm);
    printf("%c%s 1 root root %8lu %s %2d %s %s\n", type, type == 'd' ? "rwxr-xr-x" : "rw-r--r--",
           (unsigned long)st->st_size, month, tm->tm_mday, rest, name);
}

static int list(const char *path, int header)
{
    struct stat st;

    if (stat(path, &st) != 0)
    {
        fprintf(stderr, "ls: %s: not found\n", path);
        return 1;
    }

    if (!S_ISDIR(st.st_mode) || directories)
    {
        if (long_format)
            show_long(path, &st);
        else if (names_only)
            printf("%s\n", path);
        else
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

        if (names_only)
        {
            printf("%s\n", e->d_name);
            continue;
        }

        unsigned int size = 0;
        long mtime = 0;

        snprintf(full, sizeof(full), "%s%s%s", path, slash ? "" : "/", e->d_name);

        if (stat(full, &st) == 0)
        {
            size = st.st_size;
            mtime = st.st_mtime;

            if (long_format)
            {
                show_long(e->d_name, &st);
                continue;
            }
        }

        printf("%c %8u  %s  %s%s\n", dtype_char(e->d_type), size, when(mtime), e->d_name,
               e->d_type == DT_DIR ? "/" : "");
    }

    closedir(dir);

    return 0;
}

int main(int argc, char **argv)
{
    int c, status = 0;

    while ((c = getopt(argc, argv, "al1d")) != -1)
    {
        switch (c)
        {
            case 'a': all = 1; break;
            case 'l': long_format = 1; break;
            case '1': names_only = 1; break;
            case 'd': directories = 1; break;
            default:  return 1;
        }
    }

    int first = optind;

    if (first >= argc)
        return list(".", 0);

    int many = argc - first > 1;

    for (int i = first; i < argc; i++)
    {
        status |= list(argv[i], many && !directories);

        if (many && !directories && i + 1 < argc)
            putchar('\n');
    }

    return status;
}
