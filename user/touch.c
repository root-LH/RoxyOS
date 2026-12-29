#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include "util.h"

/*
 * touch [-c] [-d time | -r file] file...: sets the time of the files to
 * now, to time ("2020-01-02", "2020-01-02 03:04", "2020-01-02T03:04:05" or
 * "@seconds") or to that of another file. Missing files are created, but
 * not with -c.
 */

static time_t parse_time(const char *s)
{
    struct tm tm;
    int n = 0, last = 0;
    char *end;

    if (*s == '@')
    {
        time_t t = (time_t)strtol(s + 1, &end, 10);

        if (end != s + 1 && !*end)
            return t;
    }

    memset(&tm, 0, sizeof(tm));

    if (sscanf(s, "%4d-%2d-%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &n) == 3 && n)
    {
        if ((s[n] == ' ' || s[n] == 'T') && sscanf(s + n + 1, "%2d:%2d%n", &tm.tm_hour, &tm.tm_min, &last) == 2 && last)
        {
            n += 1 + last;
            last = 0;

            if (s[n] == ':' && sscanf(s + n + 1, "%2d%n", &tm.tm_sec, &last) == 1 && last)
                n += 1 + last;
        }

        if (!s[n] && tm.tm_year >= 1970 && tm.tm_mon >= 1 && tm.tm_mon <= 12 && tm.tm_mday >= 1 && tm.tm_mday <= 31 &&
            tm.tm_hour >= 0 && tm.tm_hour <= 23 && tm.tm_min >= 0 && tm.tm_min <= 59 && tm.tm_sec >= 0 && tm.tm_sec <= 60)
        {
            tm.tm_year -= 1900;
            tm.tm_mon--;
            return mktime(&tm);
        }
    }

    fprintf(stderr, "touch: %s: not a time (2020-01-02 03:04)\n", s);
    exit(1);
}

int main(int argc, char **argv)
{
    struct timeval times[2];
    struct stat st;
    int c, status = 0, create = 1, set = 0;

    start("touch");
    memset(times, 0, sizeof(times));

    while ((c = getopt(argc, argv, "cd:r:")) != -1)
    {
        switch (c)
        {
            case 'c':
                create = 0;
                break;

            case 'd':
                times[0].tv_sec = times[1].tv_sec = parse_time(optarg);
                set = 1;
                break;

            case 'r':
                if (stat(optarg, &st) != 0)
                    fatal(1, optarg);

                times[0].tv_sec = times[1].tv_sec = st.st_mtime;
                set = 1;
                break;

            default:
                optind = argc;
                break;
        }
    }

    if (optind >= argc)
    {
        fprintf(stderr, "usage: touch [-c] [-d time | -r file] file...\n");
        return 1;
    }

    for (int i = optind; i < argc; i++)
    {
        if (stat(argv[i], &st) != 0)
        {
            if (!create)
                continue;

            int fd = open(argv[i], O_WRONLY | O_CREAT, 0666);

            if (fd < 0)
            {
                complain(argv[i]);
                status = 1;
                continue;
            }

            close(fd);

            if (!set)
                continue;
        }

        if (utimes(argv[i], set ? times : NULL) != 0)
        {
            complain(argv[i]);
            status = 1;
        }
    }

    return status;
}
