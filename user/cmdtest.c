#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fnmatch.h>
#include <regex.h>
#include <sys/stat.h>
#include <sys/wait.h>

/*
 * The text and file commands and the shell (ROADMAP E1): each case is a shell line with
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
    { "grep -n 'n\\{2\\}\\|^c' f3", "2:cherry\n3:sunny inn\n", 0 },
    { "grep -E '^(ba|s)[a-z]+( |$)' f3", "banana split\nsunny inn\n", 0 },
    { "grep -E '(.)\\1.*\\1' f3", "sunny inn\n", 0 },
    { "grep -ow '[a-z]*n' f3", "inn\n", 0 },
    { "grep -F . f3", "", 1 },
    { "grep -vc an f3", "3\n", 0 },
    { "grep -A1 -n cherry f3", "2:cherry\n3-sunny inn\n", 0 },
    { "grep -r 'int [ab];' d | sort", "d/a.c:int a;\nd/s/b.c:int b;\n", 0 },
    { "grep -rl int d/s; grep '[' f3", "d/s/b.c\ngrep: [: Unmatched [, [^, [:, [., or [=\n", 2 },
    { "sed -n '2,3p;$=' f3", "cherry\nsunny inn\n4\n", 0 },
    { "sed 's/\\(.\\)\\(.*\\)/\\2\\1/;3,$d' f3", "anana splitb\nherryc\n", 0 },
    { "sed -E 's/(n+)/<\\1>/g;/^c/d;3q' f3", "ba<n>a<n>a split\nsu<nn>y i<nn>\n", 0 },
    { "sed ':a;N;$!ba;s/\\n/,/g' f3", "banana split,cherry,sunny inn,date\n", 0 },
    { "sed -n '1!G;h;$p' f3", "date\nsunny inn\ncherry\nbanana split\n", 0 },
    { "sed 's/.*/\\u&/;y/ /_/;1i top' f3 | head -2", "top\nBanana_split\n", 0 },
    { "sed -i.old 's/date/fig/' f3; tail -n 1 f3; tail -n 1 f3.old", "fig\ndate\n", 0 },
    { "sed 's/a/b' f3", "sed: script line 1: s is not ended\n", 1 },
    { "gzip -k g1; gunzip -c g1.gz | diff - g1; gzip -l g1.gz | grep -c g1; gzip -t g1.gz", "1\n", 0 },
    { "gzip g1; gzip -d g1.gz; md5sum -c g1.sum", "gzip: g1.gz: already exists; not overwritten\ngzip: g1: already exists; not overwritten\ng1: OK\n", 0 },
    { "rm g1.gz; gzip -9 g1; cat g1.gz g1.gz | zcat | grep -c .; gunzip g1; md5sum -c g1.sum", "4000\ng1: OK\n", 0 },
    { "gzip -c /bin/sh | gzip -dc | diff - /bin/sh", "", 0 },
    { "echo x | gzip -dc", "gzip: -: not in gzip format\n", 1 },
    { "gzip -c g1 > q; tail -c +300 q | gunzip; echo x >> q; gunzip < q | tail -n 1", "gunzip: -: not in gzip format\ngunzip: -: decompression OK, trailing garbage ignored\n2000\n", 0 },
    { "tar cf t.tar d f1; tar tf t.tar | sort", "d/\nd/a.c\nd/e/\nd/s/\nd/s/b.c\nd/s/n.h\nf1\n", 0 },
    { "tar xOf t.tar d/s/b.c; tar tf t.tar --exclude=s | sort", "int b;\nd/\nd/a.c\nd/e/\nf1\n", 0 },
    { "mkdir x; tar czf t.tgz -C d . ; tar xzf t.tgz -C x; diff -r d x; find x -type f | sort", "x/a.c\nx/s/b.c\nx/s/n.h\n", 0 },
    { "tar tvf t.tar d/s > l1; tar xf t.tar; tar cf - d | tar tvf - d/s > l2; diff l1 l2", "", 0 },
    { "tar cf - d | tar xf - -C x --strip-components=2 d/s; cat x/b.c", "int b;\n", 0 },
    { "tar xf t.tar nope; tar tf f1", "tar: nope: not found in the archive\ntar: f1: this does not look like a tar archive\n", 2 },
    { "diff f1 f1; diff f1 p2", "2c2,3\n< banana 9\n---\n> banana 10\n> blueberry 1\n4d4\n< fig 10\n", 1 },
    { "diff -u -L a -L b f1 p2", "--- a\n+++ b\n@@ -1,4 +1,4 @@\n apple 10\n-banana 9\n+banana 10\n+blueberry 1\n cherry 2\n-fig 10\n", 1 },
    { "echo int c > x/a.c; rm x/b.c x/n.h x/s/b.c; diff -r d x", "diff -r d/a.c x/a.c\n1c1\n< int a;\n---\n> int c\nOnly in d/s: b.c\n", 1 },
    { "diff -ruN d x > p; patch -p1 -d d -i ../p; diff -r d x", "patching file a.c\npatching file s/b.c\n", 0 },
    { "patch -R -p0 -s < p; cat d/a.c d/s/b.c", "int a;\nint b;\n", 0 },
    { "diff -c f1 p2 > p; cp f1 q; patch q p; cmp q p2; patch q p", "patching file q\npatching file q\nReversed (or previously applied) patch detected!  Skipping patch.\n1 out of 1 hunk ignored -- saving rejects to file q.rej\n", 1 },
    { "echo top > q; cat f1 >> q; patch q p; tail -n +2 q | diff - p2", "patching file q\nHunk #1 succeeded at 2 (offset 1 line).\n", 0 },
    { "echo more >> d/a.c; sha256sum -c -s sums2", "", 1 },
    { "find d -delete; find d", "find: d: No such file or directory\n", 1 },

    /* awk */
    { "awk '{ s += $2 } END { print s, NR, s / NR }' f1", "31 4 7.75\n", 0 },
    { "awk -F: '$1 ~ /^[ab]$/ { print $2, NF }' f2", "1b 2\n2a 2\n", 0 },
    { "awk 'NR == 2 { $2 = \"x\"; print; print NF } /apple/, /fig/ { n++ } END { print n }' f1", "banana x\n2\n4\n", 0 },
    { "awk 'BEGIN { x[\"a\"]; x[1, 2] = 3; print length(x), (\"a\" in x), ((1, 2) in x), (3 in x) }'", "2 1 1 0\n", 0 },
    { "awk 'function f(n) { return n < 2 ? 1 : n * f(n - 1) } BEGIN { print f(10); printf \"%05.1f|%-4s|%c\\n\", 2.25, \"ab\", 65 }'",
      "3628800\n002.2|ab  |A\n", 0 },
    { "awk 'BEGIN { s = \"hello\"; gsub(/l+/, \"<&>\", s); print s, substr(s, 2, 3), index(s, \"o\"), toupper(s); print match(\"xaab\", /a+/), RLENGTH }'",
      "he<ll>o e<l 7 HE<LL>O\n2 2\n", 0 },
    { "awk 'BEGIN { while ((\"cat f1\" | getline l) > 0) n++; print n; print \"b\\na\" | \"sort\"; close(\"sort\"); exit 3 }'",
      "4\na\nb\n", 3 },
    { "awk '{ print > \"o_\" NR % 2 } END { close(\"o_0\"); while ((getline l < \"o_0\") > 0) print l }' f1; rm o_0 o_1",
      "banana 9\nfig 10\n", 0 },
    { "awk 'BEGIN { RS = \"\" } { print NR \":\" $1 \",\" NF }' v=1 - < f1", "1:apple,8\n", 0 },
    { "awk 'BEGIN { print 156001.5, 1e30, 0.1 + 0.2, 2^53, 1e6, -7 % 3, 2^3^2; print length() + sin(0) + atan2(0, 1) }'",
      "156002 1000000000000000019884624838656 0.3 9007199254740992 1000000 -1 512\n0\n", 0 },
    { "awk 'BEGIN { print 1 ) }'", "awk: line 1: syntax error near ')'\n", 2 },

    /* The shell's language */
    { "echo $(echo a; echo b) \"$(echo 'c  d')\" `echo e` $((2 + 3 * 4)) $((x = 5)) $x", "a b c  d e 14 5 5\n", 0 },
    { "if false; then echo a; elif [ 1 -lt 2 ]; then echo b; else echo c; fi", "b\n", 0 },
    { "for i in 1 2 3 4; do [ $i = 2 ] && continue; [ $i = 4 ] && break; echo $i; done; echo $i", "1\n3\n4\n", 0 },
    { "i=3; while [ $i -gt 0 ]; do echo $i; i=$((i - 1)); done; until [ $i = 2 ]; do i=$((i + 1)); done; echo $i",
      "3\n2\n1\n2\n", 0 },
    { "f() { local v=in; echo \"$1 $# $v\"; return 3; }; v=out; f 'a b' c; echo $? $v", "a b 2 in\n3 out\n", 0 },
    { "fact() { [ $1 -le 1 ] && echo 1 || echo $(($1 * $(fact $(($1 - 1))))); }; fact 6", "720\n", 0 },
    { "case f1.c in *.h) echo h ;; f?.[ch]|x) echo c ;; *) echo no ;; esac", "c\n", 0 },
    { "cat <<E | tr a-z A-Z\nsum $((1 + 2))\n\\$x $(echo y)\nE\ncat <<'E'\n$x\nE", "SUM 3\n$X Y\n$x\n", 0 },
    { "while read a b; do echo \"$b,$a\"; done < f1 | tail -n 1", "10,fig\n", 0 },
    { "set -- 'a b' c; for x in \"$@\"; do echo \"<$x>\"; done; for x in $*; do echo $x; done; shift; echo $1 $#",
      "<a b>\n<c>\na\nb\nc\nc 1\n", 0 },
    { "p=/a/b.tar.gz; echo ${p##*/} ${p%.*} ${p%%.*} ${#p} ${q:-none} ${p:+set}", "b.tar.gz /a/b.tar /a/b 11 none set\n", 0 },
    { "(cd /; v=1; pwd); { echo a; echo b >&2; } 2>/dev/null; echo \"[$v]\"", "/\na\n[]\n", 0 },
    { "set -e; false || echo go on; false; echo not here", "go on\n", 1 },
    { "IFS=:; v=1:2::3; set -- $v; echo $# $4; unset IFS; printf '%s-%03d\\n' a 7 b 8", "4 3\na-007\nb-008\n", 0 },
    { "v=1; v=2 env | grep ^v=; echo $v; export v; env | grep ^v=", "v=2\n1\nv=1\n", 0 },
    { "sleep 0 & wait $!; echo $?; (exit 7) & wait $!; echo $?", "0\n7\n", 0 },
    { "exec 3> o1; echo hi >&3; exec 3>&-; cat o1; rm o1", "hi\n", 0 },
    { "echo 'echo \"$0 $1 $#\"; exit 4' > s1; sh s1 x y; echo $?; echo '#!/bin/sh\necho run $1' > s1; ./s1 z; rm s1",
      "s1 x 2\n4\nrun z\n", 0 },
    { "x=$(seq 5000); echo ${#x}; cat <<E | md5sum | cut -c1-8\n$x\nE\nseq 5000 | md5sum | cut -c1-8", "23892\na5a208cd\na5a208cd\n", 0 },
    { "if true; then echo a", "sh: syntax error: unexpected end of input\n", 2 },
    { "i=0; while [ $i -lt 20 ]; do { { echo $i; } > o1; } 2>&1; i=$((i + 1)); done; cat o1; rm o1", "19\n", 0 },

    /* What linux/l6test.c does with busybox, with our own commands */
    { "x=$(seq 4 | sort -r | head -1); echo $((x * 10))", "40\n", 0 },
    { "echo a-b-c | awk -F- '{print $2}' | sed s/b/B/ | tr B b", "b\n", 0 },
    { "mkdir -p l6b/a/b && touch -d '2020-01-02 03:04' l6b/a/f && ls -l l6b/a/f | awk '{print $6, $7, $8}' && "
      "rm -r l6b && echo gone", "Jan 2 2020\ngone\n", 0 },
    { "cp -p /etc/hosts l6h && diff /etc/hosts l6h && [ ! l6h -nt /etc/hosts ] && rm l6h && echo same", "same\n", 0 },
    { "tar cf - /etc/hosts 2>/dev/null | gzip > l6.tgz && zcat l6.tgz | tar xOf - etc/hosts | md5sum > m1; md5sum < /etc/hosts | diff - m1 && rm l6.tgz m1 && echo ok", "ok\n", 0 },
    { "ps | awk '$NF ~ /cmdtest$/ { print \"seen\"; exit }'", "seen\n", 0 },
    { "free > /dev/null && df / > /dev/null && uptime > /dev/null && echo ok", "ok\n", 0 },
    { "sleep 7 & ps | grep -c 'sleep 7$'; kill $!", "1\n", 0 },

    { "mkdir -p d1/e; echo 1 > d1/a; cp -r d1 d2; diff -r d1 d2 && ls -1 d2 | sort; cp f1 f2 d2; ls -1 d2 | wc | awk '{ print $1 }'; "
      "cp -r d2 d2/x; ls -1 d2/x | wc | awk '{ print $1 }'; rm -r d2; ls -d d2",
      "a\ne\n4\n4\nls: d2: not found\n", 1 },
    { "touch -d @1000000000 t1; touch -r t1 t2; [ t1 -nt t2 ] || [ t1 -ot t2 ] || echo same; touch t1; [ t1 -nt t2 ] && echo new; "
      "touch -c t3; [ -e t3 ] || echo none; rm t1 t2; rm -r . ; rm d1; rm -r d1",
      "same\nnew\nnone\nrm: .: not removed\nrm: d1: Is a directory\n", 0 },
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

    regex_t re;
    regmatch_t m[4];

    int r = regcomp(&re, "(a|ab)(c|bcd)(d*)", REG_EXTENDED) == 0 && re.re_nsub == 3 &&
            regexec(&re, "xabcd", 4, m, 0) == 0 && m[0].rm_so == 1 && m[0].rm_eo == 5 &&
            m[1].rm_eo == 3 && m[2].rm_so == 3 && m[2].rm_eo == 4 && m[3].rm_eo == 5 &&
            regexec(&re, "xab", 0, NULL, 0) == REG_NOMATCH;

    check("regexec: leftmost, longest, groups", r);
    regfree(&re);

    r = regcomp(&re, "^b.*[^x]$", REG_ICASE | REG_NEWLINE) == 0 && regexec(&re, "a\nBcd\ne", 1, m, 0) == 0 &&
        m[0].rm_so == 2 && m[0].rm_eo == 5;
    check("regexec: REG_ICASE, REG_NEWLINE", r);
    regfree(&re);

    /* Exponential for a matcher that tries one way after the other. */
    r = regcomp(&re, "^(a*)*(a|aa)*b$", REG_EXTENDED) == 0 &&
        regexec(&re, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1, m, 0) == REG_NOMATCH;
    check("regexec: nested repeats are not slow", r);
    regfree(&re);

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
    put("f3", "banana split\ncherry\nsunny inn\ndate\n");
    put("p2", "apple 10\nbanana 10\nblueberry 1\ncherry 2\n");
    run("seq 2000 > g1; md5sum g1 > g1.sum", out, sizeof(out));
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
