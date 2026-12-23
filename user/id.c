#include "util.h"

/* id [-u|-g|-G] [-n] [-r] [user]: who runs this. There is only root (0). */
int main(int argc, char **argv)
{
    int what = 0, names = 0, c;

    start("id");

    while ((c = getopt(argc, argv, "ugGnr")) != -1)
    {
        if (c == 'n')
            names = 1;
        else if (c != 'r' && (c == '?' || (what && what != c)))
            goto usage;
        else if (c != 'r')
            what = c;
    }

    if (argc - optind > 1 || (names && !what))
        goto usage;

    if (optind < argc && strcmp(argv[optind], "root") != 0 && strcmp(argv[optind], "0") != 0)
    {
        fprintf(stderr, "id: %s: no such user\n", argv[optind]);
        return 1;
    }

    unsigned uid = optind < argc ? 0 : geteuid(), gid = optind < argc ? 0 : getegid();
    unsigned n = what == 'u' ? uid : gid;

    if (what && names && n == 0)
        puts("root");
    else if (what)
        printf("%u\n", n);
    else if (uid == 0 && gid == 0)
        puts("uid=0(root) gid=0(root) groups=0(root)");
    else
        printf("uid=%u gid=%u groups=%u\n", uid, gid, gid);

    return finish(0);

usage:
    fprintf(stderr, "Usage: id [-u|-g|-G [-n]] [-r] [user]\n");
    return 1;
}
