#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/wait.h>

/*
 * L5c: a dynamically linked program. The kernel loads it and its
 * interpreter (/lib/ld-musl-i386.so.1, which is also libc), ld.so maps
 * libtwice.so (DT_NEEDED), relocates everything and runs main. Also:
 * dlopen, TLS in shared objects, PIE, static PIE, ld.so run as a
 * command (and as ldd), pread.
 */

extern int twice_calls;
int twice(int x);
int twice_ctor_ran(void);
int *twice_tls_addr(void);
int (*twice_fn(void))(int);

extern char _start[];
extern char **environ;

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

/* Runs path with argv; returns its wait status, its output in out. */
static int run(const char *path, char *const argv[], char *out, size_t size)
{
    int fds[2];
    pid_t pid;
    posix_spawn_file_actions_t fa;

    pipe(fds);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addclose(&fa, fds[0]);

    if (posix_spawn(&pid, path, &fa, NULL, argv, environ) != 0)
        return -1;

    close(fds[1]);

    size_t got = 0;
    ssize_t n;

    while (got + 1 < size && (n = read(fds[0], out + got, size - 1 - got)) > 0)
        got += (size_t)n;
    out[got] = '\0';
    close(fds[0]);

    int st = -1;

    waitpid(pid, &st, 0);
    return st;
}

static int objects;
static int saw_ldso, saw_twice, saw_plugin;

static int each_object(struct dl_phdr_info *info, size_t size, void *arg)
{
    (void)size;
    (void)arg;
    objects++;
    saw_ldso |= strstr(info->dlpi_name, "ld-musl") != NULL;
    saw_twice |= strstr(info->dlpi_name, "libtwice.so") != NULL;
    saw_plugin |= strstr(info->dlpi_name, "plugin.so") != NULL;
    return 0;
}

static int *(*plugin_tls_addr)(void);
static int thread_twice_tls, thread_plugin_tls;
static int *thread_twice_addr;

static void *in_thread(void *arg)
{
    (void)arg;
    thread_twice_addr = twice_tls_addr();
    thread_twice_tls = *thread_twice_addr;
    *thread_twice_addr = 100;
    thread_plugin_tls = plugin_tls_addr ? *plugin_tls_addr() : -1;
    return NULL;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    unsigned long base = getauxval(AT_BASE);
    int on_stack;

    /* The mmap area runs from 1GB up to below the stack (its top: 3GB on i386, near 4GB on x86-64). */
    check("AT_BASE: ld.so in the mmap area", base >= 0x40000000 && base < (unsigned long)&on_stack);
    check("AT_ENTRY is the program's _start", getauxval(AT_ENTRY) == (unsigned long)_start);

    Elf32_Phdr *ph = (Elf32_Phdr *)getauxval(AT_PHDR);

    check("AT_PHDR points at the program headers",
          ph && getauxval(AT_PHNUM) > 0 && ph[0].p_type == PT_PHDR);

    check("call into libtwice.so (DT_NEEDED)", twice(21) == 42);
    check("its data by copy relocation", twice_calls == 1);
    check("function pointers are the same everywhere", twice_fn() == twice);
    check("its constructor ran", twice_ctor_ran());
    check("its TLS starts at 7", *twice_tls_addr() == 7);

    void *h = dlopen("plugin.so", RTLD_NOW);

    check("dlopen(plugin.so) from /usr/lib", h != NULL);
    if (!h)
        printf("  dlerror: %s\n", dlerror());

    int (*add)(int, int) = h ? (int (*)(int, int))dlsym(h, "plugin_add") : NULL;
    int *value = h ? (int *)dlsym(h, "plugin_value") : NULL;

    plugin_tls_addr = h ? (int *(*)(void))dlsym(h, "plugin_tls_addr") : NULL;
    check("dlsym: a function", add && add(2, 3) == 5);
    check("dlsym: data", value && *value == 42);
    check("dynamic TLS of a dlopen'ed library", plugin_tls_addr && *plugin_tls_addr() == 11);
    check("dlsym of a missing symbol fails", h && dlsym(h, "no_such_symbol") == NULL);
    check("dlopen of a missing library fails with dlerror",
          dlopen("no-such-lib.so", RTLD_NOW) == NULL && dlerror() != NULL);

    dl_iterate_phdr(each_object, NULL);
    check("dl_iterate_phdr: program, libtwice, ld.so, plugin",
          objects >= 4 && saw_ldso && saw_twice && saw_plugin);

    Dl_info di;

    /* (twice itself is the program's PLT entry: a non-PIE program's canonical address.) */
    check("dladdr: plugin_add is in /usr/lib/plugin.so",
          add && dladdr((void *)add, &di) && di.dli_fname && strstr(di.dli_fname, "/usr/lib/plugin.so") &&
          di.dli_sname && strcmp(di.dli_sname, "plugin_add") == 0);

    pthread_t t;

    *twice_tls_addr() = 50;
    pthread_create(&t, NULL, in_thread, NULL);
    pthread_join(t, NULL);
    check("thread: own copy of libtwice's TLS",
          thread_twice_tls == 7 && thread_twice_addr != twice_tls_addr() && *twice_tls_addr() == 50);
    check("thread: own copy of the plugin's TLS", thread_plugin_tls == 11);

    if (h)
        check("dlclose", dlclose(h) == 0);

    char buf[512];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);

    buf[n > 0 ? n : 0] = '\0';
    check("/proc/self/exe is the program, not ld.so", strcmp(buf, "/linux/dyn/dyntest") == 0);

    int fd = open("/linux/dyn/dyntest", O_RDONLY);
    char a[4] = { 0 }, b[4] = { 0 };

    lseek(fd, 100, SEEK_SET);
    check("pread at an offset", pread(fd, a, 4, 1) == 4 && memcmp(a, "ELF", 3) == 0);
    check("... leaves the file offset alone", lseek(fd, 0, SEEK_CUR) == 100);
    lseek(fd, 1, SEEK_SET);
    read(fd, b, 4);
    check("... same bytes as lseek + read", memcmp(a, b, 4) == 0);
    check("pread on a pipe: ESPIPE", syscall(SYS_pread64, 0, a, 1, 0, 0) == -1);
    close(fd);

    int p2[2];

    check("pipe2(O_CLOEXEC | O_NONBLOCK)",
          pipe2(p2, O_CLOEXEC | O_NONBLOCK) == 0 && (fcntl(p2[0], F_GETFD) & FD_CLOEXEC) &&
          (fcntl(p2[1], F_GETFL) & O_NONBLOCK) && read(p2[0], a, 1) == -1);
    close(p2[0]);
    close(p2[1]);

    char out[2048];
    int st;

    st = run("/linux/dyn/dynhello", (char *[]){ "dynhello", "a", "b", NULL }, out, sizeof(out));
    check("spawn a dynamic program", WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                                     strstr(out, "dynamically linked"));

    st = run("/linux/dyn/piehello", (char *[]){ "piehello", NULL }, out, sizeof(out));
    check("PIE (ET_DYN + ld.so)", WIFEXITED(st) && WEXITSTATUS(st) == 0 && strstr(out, "PIE"));

    st = run("/linux/dyn/spiehello", (char *[]){ "spiehello", NULL }, out, sizeof(out));
    check("static PIE (ET_DYN, no interpreter)", WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                                                 strstr(out, "static PIE"));

    st = run("/lib/ld-musl-i386.so.1",
             (char *[]){ "ld-musl-i386.so.1", "/linux/dyn/dynhello", "a", "b", NULL }, out, sizeof(out));
    check("ld.so run as a command loads the program", WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                                                       strstr(out, "dynamically linked"));

    st = run("/lib/ld-musl-i386.so.1", (char *[]){ "ldd", "/linux/dyn/dynhello", NULL }, out, sizeof(out));
    check("ldd lists libtwice.so and libc", WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                                            strstr(out, "libtwice.so => /usr/lib/libtwice.so") &&
                                            strstr(out, "ld-musl"));

    st = run("/linux/hello", (char *[]){ "hello", NULL }, out, sizeof(out));
    check("static programs still run", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    printf("%d failure(s)\n", failures);
    return failures != 0;
}
