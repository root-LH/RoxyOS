#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/wait.h>

/*
 * The text and file commands (ROADMAP E1a): each case is a shell line with
 * the output it must give. The host's GNU tools give the same.
 */
static int failures;

static void check(const char *what, int ok)
{
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

/* Runs line with sh -c (its output, standard error too, in out). Returns the exit status. */
static int run(const char *line, char *out, int size)
{
    int p[2], status, len = 0, n;

    if (pipe(p) != 0)
        return -1;

    fflush(stdout);

    pid_t pid = fork();

    if (pid == 0)
    {
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);
        close(p[0]);
        close(p[1]);
        execv("/bin/sh", (char *[]){ "sh", "-c", (char *)line, NULL });
        _exit(127);
    }

    close(p[1]);

    while (len < size - 1 && (n = (int)read(p[0], out + len, (size_t)(size - 1 - len))) > 0)
        len += n;

    out[len] = '\0';
    close(p[0]);

    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        return -1;

    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

typedef struct
{
    const char *line, *want;
    int status;
} case_t;

static const case_t cases[] =
{
    { "seq 4 | sort -r | head -1", "4\n", 0 },
    { "sort f1", "apple 10\nbanana 9\ncherry 2\nfig 10\n", 0 },
    { "sort -k2,2n f1", "cherry 2\nbanana 9\napple 10\nfig 10\n", 0 },
    { "sort -k2,2nr -k1,1r f1", "fig 10\napple 10\nbanana 9\ncherry 2\n", 0 },
    { "sort -u -k2,2 f1", "apple 10\ncherry 2\nbanana 9\n", 0 },
    { "sort -t: -k2.2,2 f2", "b:2a\na:1b\nc:9c\n", 0 },
    { "sort -c f1", "sort: f1:3: disorder: apple 10\n", 1 },
    { "sort -o f1 f1; sort -c f1", "", 0 },
    { "sort nope", "sort: nope: No such file or directory\n", 2 },
    { "echo 'a b a c b a' | tr ' ' '\\n' | sort | uniq -c | sort -rn", "      3 a\n      2 b\n      1 c\n", 0 },
    { "echo 'a b a c b a' | tr ' ' '\\n' | sort | uniq -u", "c\n", 0 },
    { "echo one:two:three:four | cut -d: -f2-3,1", "one:two:three\n", 0 },
    { "echo abcdef | cut -c 2,4-", "bdef\n", 0 },
    { "echo no tabs | cut -s -f1", "", 0 },
    { "echo 'Hello World' | tr '[:upper:]' '[:lower:]' | tr -d l | tr -s o", "heo word\n", 0 },
    { "echo a1b22 | tr -cd '0-9\\n'", "122\n", 0 },
    { "echo x | tee t1 t2 | cat - t1 t2; echo y | tee -a t1; cat t1", "x\nx\nx\ny\nx\ny\n", 0 },
    { "basename /usr/lib/libc.a .a; dirname /usr/lib/libc.a; basename /; dirname x", "libc\n/usr/lib\n/\n.\n", 0 },
    { "seq -w 8 10; seq -s, 1 .5 2.5; seq 3 -2 -1", "08\n09\n10\n1.0,1.5,2.0,2.5\n3\n1\n-1\n", 0 },
    { "env -i A=1 B=2 env -u A", "B=2\n", 0 },
    { "env A=5 sh -c 'echo $A'", "5\n", 0 },
    { "env nosuch", "env: nosuch: No such file or directory\n", 127 },
    { "id; id -u; id -un", "uid=0(root) gid=0(root) groups=0(root)\n0\nroot\n", 0 },
    { "uname; uname -sn", "RoxyOS\nRoxyOS roxy\n", 0 },
    { "printf-is-missing", "sh: printf-is-missing: command not found\n", 127 },
    { "find d | sort", "d\nd/a.c\nd/e\nd/s\nd/s/b.c\nd/s/n.h\n", 0 },
    { "find d -name '*.c' -size +0 | sort", "d/a.c\nd/s/b.c\n", 0 },
    { "find d ! -type d ! '(' -name '*.h' -o -name a.c ')'", "d/s/b.c\n", 0 },
    { "find d -name s -prune -o -type f -print", "d/a.c\n", 0 },
    { "find d -maxdepth 1 -type d -empty", "d/e\n", 0 },
    { "find d -name '*.c' -exec basename {} .c ';' | sort", "a\nb\n", 0 },
    { "find d -type f -print0 | sort -z | xargs -0 echo", "d/a.c d/s/b.c d/s/n.h\n", 0 },
    { "find d -name b.c -exec cat {} +", "int b;\n", 0 },
    { "find /proc -maxdepth 1 -name uptime", "/proc/uptime\n", 0 },
    { "seq 7 | xargs -n3 echo -", "- 1 2 3\n- 4 5 6\n- 7\n", 0 },
    { "seq 2 | xargs -I{} echo '<{}>'", "<1>\n<2>\n", 0 },
    { "seq 3000 | xargs | tr ' ' '\\n' | tail -n 1", "3000\n", 0 },
    { "echo x | xargs nosuch", "xargs: nosuch: No such file or directory\n", 127 },
    { "du -b d/s d/a.c; du -sb d", "7\td/s\n7\td/a.c\n14\td\n", 0 },
    { "echo abc | md5sum", "0bee89b07a248e27c83fc3d5951213c1  -\n", 0 },
    { "echo abc | sha256sum", "edeaaff3f1774ad2888673770c6d64097e391bc362d7d6fb34982ddf0efd18cb  -\n", 0 },
    { "sha256sum d/a.c d/s/b.c > sums; sha256sum -c sums", "d/a.c: OK\nd/s/b.c: OK\n", 0 },
    { "md5sum /bin/sh > sums; md5sum -c sums", "/bin/sh: OK\n", 0 },
    { "echo more >> d/a.c; sha256sum -c -s sums2", "", 1 },
    { "find d -delete; find d", "find: d: No such file or directory\n", 1 },
};

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (f)
    {
        fputs(text, f);
        fclose(f);
    }
}

static void test_libc(void)
{
    check("fnmatch: * ? [..] and classes",
          fnmatch("*.[ch]", "a.b.c", 0) == 0 && fnmatch("a?c", "abc", 0) == 0 &&
          fnmatch("[!a-c]*", "bx", 0) == FNM_NOMATCH && fnmatch("[[:digit:]]*z", "1yz", 0) == 0 &&
          fnmatch("*ab*ab", "abxabab", 0) == 0 && fnmatch("\\*", "*", 0) == 0 && fnmatch("\\*", "a", 0) != 0);
    check("fnmatch: FNM_PATHNAME, PERIOD, CASEFOLD",
          fnmatch("*/b", "a/x/b", FNM_PATHNAME) != 0 && fnmatch("a/*", "a/b", FNM_PATHNAME) == 0 &&
          fnmatch("*", ".x", FNM_PERIOD) != 0 && fnmatch("A[B-D]*", "abC", FNM_CASEFOLD) == 0);

    char *argv[] = { "t", "-ab", "x", "-cy", "-z", "--", "-a", NULL };

    opterr = 0;

    int ok = getopt(7, argv, "ab:c:") == 'a' && getopt(7, argv, "ab:c:") == 'b' && strcmp(optarg, "x") == 0 &&
             getopt(7, argv, "ab:c:") == 'c' && strcmp(optarg, "y") == 0 &&
             getopt(7, argv, "ab:c:") == '?' && optopt == 'z' && getopt(7, argv, "ab:c:") == -1 && optind == 6;

    check("getopt", ok);
}

int main(void)
{
    static char out[4096];

    test_libc();

    run("find /tmp/cmdtest -delete", out, sizeof(out));
    mkdir("/tmp/cmdtest", 0755);

    if (chdir("/tmp/cmdtest") != 0)
    {
        perror("cmdtest: /tmp/cmdtest");
        return 1;
    }

    mkdir("d", 0755);
    mkdir("d/e", 0755);
    mkdir("d/s", 0755);
    put("d/a.c", "int a;\n");
    put("d/s/b.c", "int b;\n");
    put("d/s/n.h", "");
    put("f1", "banana 9\ncherry 2\napple 10\nfig 10\n");
    put("f2", "a:1b\nb:2a\nc:9c\n");
    run("sha256sum d/a.c > sums2", out, sizeof(out));

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        const case_t *c = &cases[i];
        int status = run(c->line, out, sizeof(out));
        int same = strcmp(out, c->want) == 0;

        check(c->line, status == c->status && same);

        if (status != c->status || !same)
            printf("  status %d, want %d; output:\n%s", status, c->status, out);
    }

    chdir("/");
    run("find /tmp/cmdtest -delete", out, sizeof(out));
    check("cleaned up", access("/tmp/cmdtest", F_OK) != 0);

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
