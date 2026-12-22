#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/wait.h>
#include "arch.h"

#define SELF LINUX_DIR "/l6test"

/*
 * L6: what busybox needed beyond L5. File times (utimensat, utimes),
 * mkdir of an existing mount point, chmod/chown (accepted), sendfile,
 * sysinfo, statfs, getgroups, prctl names, the direct socket calls, and
 * /proc: meminfo, mounts, uptime, <pid>/stat, status, cmdline, comm.
 * Then a few busybox applets, if busybox is there.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

/* The whole of a (small) file into buf, NUL-terminated. Returns its length or -1. */
static int slurp(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY);
    int len = 0, n;

    if (fd < 0)
        return -1;

    while (len < size - 1 && (n = (int)read(fd, buf + len, (size_t)(size - 1 - len))) > 0)
        len += n;

    close(fd);
    buf[len] = '\0';
    return len;
}

#define TMP "/tmp/l6"

static void files(void)
{
    struct stat st;
    struct timespec ts[2] = { { 0, UTIME_OMIT }, { 1577934245, 0 } };     /* 2020-01-02 03:04:05 */

    errno = 0;
    check("mkdir / -> EEXIST", mkdir("/", 0755) == -1 && errno == EEXIST);
    errno = 0;
    check("mkdir /proc (a mount point) -> EEXIST", mkdir("/proc", 0755) == -1 && errno == EEXIST);

    mkdir(TMP, 0755);
    int fd = open(TMP "/f", O_RDWR | O_CREAT | O_TRUNC, 0644);

    check("create a file", fd >= 0 && write(fd, "hello sendfile\n", 15) == 15);

    check("utimensat sets the mtime", utimensat(AT_FDCWD, TMP "/f", ts, 0) == 0 &&
          stat(TMP "/f", &st) == 0 && st.st_mtime == 1577934245);

    struct timeval tv[2] = { { 0, 0 }, { 1000000000, 0 } };

    check("utimes", utimes(TMP "/f", tv) == 0 && stat(TMP "/f", &st) == 0 && st.st_mtime == 1000000000);
    check("futimens(NULL): now", futimens(fd, NULL) == 0 && fstat(fd, &st) == 0 &&
          st.st_mtime > 1700000000);
    errno = 0;
    check("utimensat of nothing -> ENOENT", utimensat(AT_FDCWD, TMP "/none", NULL, 0) == -1 && errno == ENOENT);
    ts[1].tv_nsec = 2000000000;
    errno = 0;
    check("utimensat bad nsec -> EINVAL", utimensat(AT_FDCWD, TMP "/f", ts, 0) == -1 && errno == EINVAL);

    check("chmod, chown, fchmod accepted", chmod(TMP "/f", 0600) == 0 && chown(TMP "/f", 0, 0) == 0 &&
          fchmod(fd, 0644) == 0 && fchown(fd, 0, 0) == 0 && lchown(TMP "/f", 0, 0) == 0);
    errno = 0;
    check("chmod of nothing -> ENOENT", chmod(TMP "/none", 0600) == -1 && errno == ENOENT);

    /* sendfile: to a pipe, from an offset (the file offset stays), then from the file offset. */
    int p[2];
    char buf[64];
    off_t off = 6;

    pipe(p);
    lseek(fd, 0, SEEK_SET);
    ssize_t n = sendfile(p[1], fd, &off, 100);

    check("sendfile from an offset", n == 9 && off == 15 && read(p[0], buf, sizeof(buf)) == 9 &&
          memcmp(buf, "sendfile\n", 9) == 0);
    check("... the file offset did not move", lseek(fd, 0, SEEK_CUR) == 0);
    n = sendfile(p[1], fd, NULL, 5);
    check("sendfile from the file offset", n == 5 && read(p[0], buf, sizeof(buf)) == 5 &&
          memcmp(buf, "hello", 5) == 0 && lseek(fd, 0, SEEK_CUR) == 5);
    close(p[0]);
    close(p[1]);
    close(fd);

    struct statfs sf;

    check("statfs /: block counts", statfs("/", &sf) == 0 && sf.f_blocks > 0 &&
          sf.f_bfree <= sf.f_blocks && sf.f_bsize > 0);
    check("statfs /proc: PROC_SUPER_MAGIC", statfs("/proc", &sf) == 0 && sf.f_type == 0x9fa0);

    unlink(TMP "/f");
    rmdir(TMP);
}

static void system_info(void)
{
    struct sysinfo si;

    check("sysinfo", sysinfo(&si) == 0 && si.totalram > 0 && si.freeram <= si.totalram &&
          si.mem_unit > 0 && si.procs > 0);

    gid_t groups[4];

    check("getgroups: none", getgroups(4, groups) == 0);

    char name[16];

    check("prctl PR_SET_NAME / PR_GET_NAME", prctl(PR_SET_NAME, "renamed-l6") == 0 &&
          prctl(PR_GET_NAME, name) == 0 && strcmp(name, "renamed-l6") == 0);

    char comm[64];

    check("... /proc/self/comm follows", slurp("/proc/self/comm", comm, sizeof(comm)) > 0 &&
          strcmp(comm, "renamed-l6\n") == 0);
    prctl(PR_SET_NAME, "a-very-long-name-cut-at-fifteen");
    prctl(PR_GET_NAME, name);
    check("... long names are cut to 15", strcmp(name, "a-very-long-nam") == 0);
    prctl(PR_SET_NAME, "l6test");
    errno = 0;
    check("prctl other options -> EINVAL", prctl(PR_GET_DUMPABLE) == -1 && errno == EINVAL);
}

static void sockets(void)
{
    /* The direct calls (socket=359 ...), as glibc and newer musl use them. */
    int s = (int)syscall(SYS_socket, AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7777),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };

    check("socket (direct call)", s >= 0);
    check("bind, listen (direct)", syscall(SYS_bind, s, &a, sizeof(a)) == 0 && syscall(SYS_listen, s, 4) == 0);

    int c = (int)syscall(SYS_socket, AF_INET, SOCK_STREAM, 0);

    check("connect (direct)", syscall(SYS_connect, c, &a, sizeof(a)) == 0);

    int t = (int)syscall(SYS_accept4, s, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

    check("accept4 SOCK_CLOEXEC | SOCK_NONBLOCK", t >= 0 && (fcntl(t, F_GETFD) & FD_CLOEXEC) &&
          (fcntl(t, F_GETFL) & O_NONBLOCK));

    char buf[8];

    errno = 0;
    check("... nonblocking: EAGAIN with nothing sent", recv(t, buf, sizeof(buf), 0) == -1 && errno == EAGAIN);
    check("sendto / recvfrom (direct)", syscall(SYS_sendto, c, "ping", 4, 0, NULL, 0) == 4 &&
          (usleep(20000), syscall(SYS_recvfrom, t, buf, sizeof(buf), 0, NULL, NULL)) == 4 &&
          memcmp(buf, "ping", 4) == 0);
    check("shutdown (direct)", syscall(SYS_shutdown, c, SHUT_RDWR) == 0);
    errno = 0;
    check("accept4 bad flags -> EINVAL", syscall(SYS_accept4, s, NULL, NULL, 0x1) == -1 && errno == EINVAL);
    close(t);
    close(c);
    close(s);
}

static void proc_files(void)
{
    static char buf[4096];
    char path[64];

    check("/proc/meminfo: MemTotal", slurp("/proc/meminfo", buf, sizeof(buf)) > 0 &&
          strncmp(buf, "MemTotal:", 9) == 0 && strstr(buf, "MemFree:"));
    check("/proc/mounts: / and /proc", slurp("/proc/mounts", buf, sizeof(buf)) > 0 &&
          strstr(buf, " / ") && strstr(buf, " /proc proc "));
    check("/proc/uptime", slurp("/proc/uptime", buf, sizeof(buf)) > 0 && strchr(buf, '.'));
    check("/proc/stat: cpu and btime", slurp("/proc/stat", buf, sizeof(buf)) > 0 &&
          strncmp(buf, "cpu ", 4) == 0 && strstr(buf, "btime "));

    snprintf(path, sizeof(path), "/proc/%d/stat", getpid());

    int pid = 0, ppid = 0;
    char comm[32] = "", state = 0;

    check("/proc/<pid>/stat: pid (comm) state ppid", slurp(path, buf, sizeof(buf)) > 0 &&
          sscanf(buf, "%d (%31[^)]) %c %d", &pid, comm, &state, &ppid) == 4 &&
          pid == getpid() && strcmp(comm, "l6test") == 0 && state == 'R' && ppid == getppid());

    int fields = 1;

    for (char *p = buf; *p; p++)
        fields += *p == ' ';

    check("... 52 fields", fields == 52);

    snprintf(path, sizeof(path), "/proc/%d/status", getppid());
    check("/proc/<parent>/status: sleeping", slurp(path, buf, sizeof(buf)) > 0 &&
          strstr(buf, "State:\tS (sleeping)"));

    int n = slurp("/proc/self/cmdline", buf, sizeof(buf));

    check("/proc/self/cmdline: argv with NULs", n == sizeof(SELF) + 11 && strcmp(buf, SELF) == 0 &&
          strcmp(buf + sizeof(SELF), "arg1") == 0 && strcmp(buf + sizeof(SELF) + 5, "x y z") == 0);

    snprintf(path, sizeof(path), "/proc/%d", getpid());

    struct stat st;

    check("/proc/<pid> is a directory", stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    errno = 0;
    check("/proc/999999 -> ENOENT", stat("/proc/999999", &st) == -1 && errno == ENOENT);

    char link[64];

    snprintf(path, sizeof(path), "/proc/%d/exe", getpid());
    n = (int)readlink(path, link, sizeof(link) - 1);
    check("readlink /proc/<pid>/exe", n > 0 && (link[n] = 0, strcmp(link, SELF) == 0));

    /* A program started through /proc/self/exe keeps its real path. */
    fflush(stdout);
    pid_t child = fork();

    if (child == 0)
    {
        execl("/proc/self/exe", "l6test", "--exe-check", (char *)0);
        _exit(99);
    }

    int status = -1;

    waitpid(child, &status, 0);
    check("exec /proc/self/exe: its exe is the real path", WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Runs cmd with busybox sh; its output (up to size) in out. Returns the exit status. */
static int busybox(const char *cmd, char *out, int size)
{
    int p[2];

    pipe(p);
    fflush(stdout);

    pid_t pid = fork();

    if (pid == 0)
    {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        execl(BUSYBOX, "sh", "-c", cmd, (char *)0);
        _exit(127);
    }

    close(p[1]);

    int len = 0, n;

    while (len < size - 1 && (n = (int)read(p[0], out + len, (size_t)(size - 1 - len))) > 0)
        len += n;

    out[len] = '\0';
    close(p[0]);

    int status;

    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void applets(void)
{
    static char out[2048];

    if (access(BUSYBOX, X_OK) != 0)
    {
        printf("(no " BUSYBOX ": applets skipped)\n");
        return;
    }

    check("busybox echo", busybox("echo hello", out, sizeof(out)) == 0 && strcmp(out, "hello\n") == 0);
    check("sh: pipes, $(), arithmetic",
          busybox("x=$(seq 4 | sort -r | head -1); echo $((x * 10))", out, sizeof(out)) == 0 &&
          strcmp(out, "40\n") == 0);
    check("awk, sed, tr", busybox("echo a-b-c | awk -F- '{print $2}' | sed s/b/B/ | tr B b", out, sizeof(out)) == 0 &&
          strcmp(out, "b\n") == 0);
    check("mkdir -p, touch -d, ls -l, rm -r",
          busybox("mkdir -p /tmp/l6b/a/b && touch -d '2020-01-02 03:04' /tmp/l6b/a/f && "
                  "ls -l /tmp/l6b/a/f | awk '{print $6, $7, $8}' && rm -r /tmp/l6b && echo gone",
                  out, sizeof(out)) == 0 && strcmp(out, "Jan 2 2020\ngone\n") == 0);
    check("cp -p, diff", busybox("cp -p /etc/hosts /tmp/l6h && diff /etc/hosts /tmp/l6h && rm /tmp/l6h && echo same",
                                 out, sizeof(out)) == 0 && strcmp(out, "same\n") == 0);
    /* Through a pipe: tar z runs an external gzip from PATH, and there is no /bin/gzip link. */
    check("tar and gzip round trip",
          busybox("tar cf - /etc/hosts 2>/dev/null | gzip > /tmp/l6.tgz && zcat /tmp/l6.tgz | tar xOf - etc/hosts | "
                  "md5sum && md5sum < /etc/hosts && rm /tmp/l6.tgz", out, sizeof(out)) == 0 &&
          strlen(out) > 40 && strncmp(out, strchr(out, '\n') + 1, 32) == 0);
    check("ps lists this program", busybox("ps", out, sizeof(out)) == 0 && strstr(out, "l6test"));
    check("free, df, uptime", busybox("free >/dev/null && df / >/dev/null && uptime >/dev/null && echo ok",
                                      out, sizeof(out)) == 0 && strcmp(out, "ok\n") == 0);
    /* tail runs as /proc/self/exe: comm is "exe" (as on Linux), its arguments are its own. */
    check("ps shows an applet's own arguments",
          busybox("ps | tail -1", out, sizeof(out)) == 0 && strstr(out, "tail -1"));
}

int main(int argc, char **argv)
{
    /* Started again through /proc/self/exe: is our exe the real file? */
    if (argc == 2 && strcmp(argv[1], "--exe-check") == 0)
    {
        char link[64];
        int n = (int)readlink("/proc/self/exe", link, sizeof(link) - 1);

        return n > 0 && (link[n] = 0, strcmp(link, SELF) == 0) ? 0 : 1;
    }

    /* The cmdline test wants these arguments: run ourselves with them. */
    if (argc == 1)
    {
        execl(SELF, SELF, "arg1", "x y z", (char *)0);
        return 1;
    }

    files();
    system_info();
    sockets();
    proc_files();
    applets();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
