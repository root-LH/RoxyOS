#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "arch.h"

/*
 * L5b: threads through musl's pthreads: clone(CLONE_THREAD), futexes
 * (mutex, condition variable, semaphore, join), TLS per thread, shared
 * memory and descriptors, signals to a process and to one thread, and
 * how a process with threads ends (exit, exit_group, a fatal signal,
 * exec, pthread_exit in main).
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

static pid_t gettid_(void)
{
    return (pid_t)syscall(SYS_gettid);
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* Runs fn in a child process; returns its wait status. */
static int in_child(void (*fn)(void))
{
    fflush(stdout);
    pid_t pid = fork();

    if (pid == 0)
    {
        fn();
        _exit(99);
    }

    int st = -1;

    waitpid(pid, &st, 0);
    return st;
}

/* ------------------------------------------------------------------ */

static __thread int tls_value = 5;
static pid_t thread_tid, thread_pid;

static void *ids(void *arg)
{
    thread_tid = gettid_();
    thread_pid = getpid();
    tls_value += (int)(long)arg;
    return (void *)(long)(tls_value * 2);
}

static void basics(void)
{
    pthread_t t;
    void *ret;

    check("pthread_create", pthread_create(&t, NULL, ids, (void *)10L) == 0);
    check("pthread_join gets the return value", pthread_join(t, &ret) == 0 && (long)ret == 30);
    check("same pid, own tid", thread_pid == getpid() && thread_tid != getpid() && thread_tid > 0);
    check("main's gettid == getpid", gettid_() == getpid());
    check("__thread is per thread (main still 5)", tls_value == 5);
}

/* ------------------------------------------------------------------ */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;

static void *add(void *arg)
{
    (void)arg;

    for (int i = 0; i < 20000; i++)
    {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
    }

    return NULL;
}

/* Long enough to be preempted inside: the mutex must sleep on the futex. */
static void *add_slowly(void *arg)
{
    (void)arg;

    for (int i = 0; i < 40; i++)
    {
        pthread_mutex_lock(&lock);
        long c = counter;
        for (volatile int k = 0; k < 200000; k++)
            ;
        counter = c + 1;
        pthread_mutex_unlock(&lock);
    }

    return NULL;
}

static void mutexes(void)
{
    pthread_t t[4];

    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, add, NULL);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    check("4 threads x 20000 increments under a mutex", counter == 80000);

    counter = 0;
    for (int i = 0; i < 3; i++)
        pthread_create(&t[i], NULL, add_slowly, NULL);
    for (int i = 0; i < 3; i++)
        pthread_join(t[i], NULL);
    check("slow critical sections (contended, preempted)", counter == 120);
}

/* ------------------------------------------------------------------ */

static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int queue[16], q_head, q_tail, done;

static void *producer(void *arg)
{
    (void)arg;

    for (int i = 1; i <= 200; i++)
    {
        pthread_mutex_lock(&lock);
        while (q_tail - q_head == 16)
            pthread_cond_wait(&cond, &lock);
        queue[q_tail++ % 16] = i;
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&lock);
    }

    return NULL;
}

static void *consumer(void *arg)
{
    long sum = 0;

    (void)arg;

    for (;;)
    {
        pthread_mutex_lock(&lock);
        while (q_head == q_tail && !done)
            pthread_cond_wait(&cond, &lock);
        if (q_head == q_tail && done)
        {
            pthread_mutex_unlock(&lock);
            break;
        }
        sum += queue[q_head++ % 16];
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&lock);
    }

    return (void *)sum;
}

static void conditions(void)
{
    pthread_t p, c1, c2;
    void *s1, *s2;

    pthread_create(&c1, NULL, consumer, NULL);
    pthread_create(&c2, NULL, consumer, NULL);
    pthread_create(&p, NULL, producer, NULL);
    pthread_join(p, NULL);

    pthread_mutex_lock(&lock);
    done = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);

    pthread_join(c1, &s1);
    pthread_join(c2, &s2);
    check("producer / 2 consumers over a condition variable",
          (long)s1 + (long)s2 == 200 * 201 / 2);

    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 300 * 1000000L;
    if (ts.tv_nsec >= 1000000000L)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    long t0 = now_ms();

    pthread_mutex_lock(&lock);
    int r = pthread_cond_timedwait(&cond, &lock, &ts);
    pthread_mutex_unlock(&lock);

    long took = now_ms() - t0;

    check("pthread_cond_timedwait: ETIMEDOUT after ~300 ms", r == ETIMEDOUT && took >= 250 && took < 1500);
}

/* ------------------------------------------------------------------ */

static sem_t sem;
static int fd_from_thread = -1;

static void *opener(void *arg)
{
    (void)arg;
    fd_from_thread = open("/etc/hosts", O_RDONLY);
    sem_post(&sem);
    return NULL;
}

static void *detached(void *arg)
{
    (void)arg;
    usleep(50000);
    sem_post(&sem);
    return NULL;
}

static void sharing(void)
{
    pthread_t t;
    char buf[2];

    sem_init(&sem, 0, 0);
    pthread_create(&t, NULL, opener, NULL);
    sem_wait(&sem);
    check("a descriptor opened by a thread works in main",
          fd_from_thread >= 0 && read(fd_from_thread, buf, 1) == 1 && buf[0] == '#');
    close(fd_from_thread);
    pthread_join(t, NULL);

    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    check("detached thread", pthread_create(&t, &attr, detached, NULL) == 0);

    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    check("... sem_timedwait sees its post", sem_timedwait(&sem, &ts) == 0);

    pthread_t many[16];
    int made = 0;

    for (int i = 0; i < 16; i++)
        made += pthread_create(&many[i], NULL, ids, (void *)1L) == 0;
    for (int i = 0; i < made; i++)
        pthread_join(many[i], NULL);
    check("16 threads at once", made == 16);
}

/* ------------------------------------------------------------------ */

static volatile pid_t handled_by;
static volatile int handled;

static void on_usr1(int sig)
{
    (void)sig;
    handled_by = gettid_();
    handled++;
}

static volatile int stop_spin;

static void *spinner(void *arg)
{
    sigset_t set;

    /* arg != 0: block SIGUSR1 here. */
    if (arg)
    {
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        pthread_sigmask(SIG_BLOCK, &set, NULL);
    }

    thread_tid = gettid_();
    while (!stop_spin)
        usleep(1000);
    return NULL;
}

static void signals(void)
{
    pthread_t t;

    signal(SIGUSR1, on_usr1);

    stop_spin = 0;
    thread_tid = 0;
    pthread_create(&t, NULL, spinner, NULL);
    while (!thread_tid)
        usleep(1000);

    handled = 0;
    pthread_kill(t, SIGUSR1);
    for (int i = 0; i < 200 && !handled; i++)
        usleep(1000);
    check("pthread_kill: the handler runs in that thread", handled == 1 && handled_by == thread_tid);
    stop_spin = 1;
    pthread_join(t, NULL);

    /* Main blocks SIGUSR1 (after the thread starts: it would inherit the mask). */
    sigset_t set, old;

    stop_spin = 0;
    thread_tid = 0;
    pthread_create(&t, NULL, spinner, NULL);
    while (!thread_tid)
        usleep(1000);

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, &old);

    handled = 0;
    kill(getpid(), SIGUSR1);
    for (int i = 0; i < 200 && !handled; i++)
        usleep(1000);
    check("kill(getpid()): a thread not blocking it takes it", handled == 1 && handled_by == thread_tid);
    stop_spin = 1;
    pthread_join(t, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);

    /* The thread blocks it: main takes it. */
    stop_spin = 0;
    thread_tid = 0;
    pthread_create(&t, NULL, spinner, (void *)1L);
    while (!thread_tid)
        usleep(1000);

    handled = 0;
    kill(getpid(), SIGUSR1);
    for (int i = 0; i < 200 && !handled; i++)
        usleep(1000);
    check("... and main when the thread blocks it", handled == 1 && handled_by == getpid());
    stop_spin = 1;
    pthread_join(t, NULL);

    signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------------------------ */

static int pipe_fds[2];

static void *exit_7(void *arg)
{
    (void)arg;
    usleep(20000);
    exit(7);                    /* exit_group */
}

static void child_exit_group(void)
{
    pthread_t t;

    pthread_create(&t, NULL, exit_7, NULL);
    for (;;)
        pause();
}

static volatile unsigned long bad_address = 16;

static void *crash(void *arg)
{
    (void)arg;
    usleep(20000);
    *(volatile int *)bad_address = 1;
    return NULL;
}

static void child_crash(void)
{
    pthread_t t;

    pthread_create(&t, NULL, crash, NULL);
    for (;;)
        pause();
}

static void *late_writer(void *arg)
{
    (void)arg;
    usleep(100000);
    /* main has exited: the descriptors are still the process's. */
    write(pipe_fds[1], "late", 4);
    return NULL;
}

static void child_main_exits(void)
{
    pthread_t t;

    pthread_create(&t, NULL, late_writer, NULL);
    pthread_exit(NULL);         /* only main ends */
}

static void *execer(void *arg)
{
    (void)arg;
    execl(LINUX_DIR "/hello", "hello", (char *)NULL);
    return NULL;
}

static void child_exec(void)
{
    pthread_t t;

    pthread_create(&t, NULL, execer, NULL);
    for (;;)
        pause();
}

static void *forker(void *arg)
{
    (void)arg;
    pid_t pid = fork();

    if (pid == 0)
        _exit(getpid() == gettid_() ? 3 : 4);  /* the child has one thread */

    int st;

    waitpid(pid, &st, 0);
    return (void *)(long)st;
}

static void *sleeper(void *arg)
{
    (void)arg;
    for (int i = 0; i < 30; i++)
        usleep(10000);
    return NULL;
}

static void child_stoppable(void)
{
    pthread_t t1, t2;

    pthread_create(&t1, NULL, sleeper, NULL);
    pthread_create(&t2, NULL, sleeper, NULL);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    _exit(5);
}

static void endings(void)
{
    int st = in_child(child_exit_group);

    check("exit() in a thread ends the process (exit_group 7)", WIFEXITED(st) && WEXITSTATUS(st) == 7);

    st = in_child(child_crash);
    check("a fault in a thread kills the whole process", WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);

    pipe(pipe_fds);
    st = in_child(child_main_exits);

    char buf[8] = { 0 };

    close(pipe_fds[1]);
    int n = (int)read(pipe_fds[0], buf, sizeof(buf));
    close(pipe_fds[0]);
    check("main pthread_exit: the thread goes on, fds still open",
          n == 4 && memcmp(buf, "late", 4) == 0);
    check("... the process ends with status 0", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    st = in_child(child_exec);
    check("exec from a thread: the other threads go, hello runs", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    pthread_t t;
    void *ret;

    pthread_create(&t, NULL, forker, NULL);
    pthread_join(t, &ret);
    check("fork in a thread: a one-thread child", WIFEXITED((long)ret) && WEXITSTATUS((long)ret) == 3);

    fflush(stdout);
    pid_t pid = fork();

    if (pid == 0)
        child_stoppable();

    usleep(50000);
    kill(pid, SIGSTOP);
    waitpid(pid, &st, WUNTRACED);
    check("SIGSTOP stops a process with threads", WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    kill(pid, SIGCONT);
    waitpid(pid, &st, 0);
    check("... SIGCONT: it finishes", WIFEXITED(st) && WEXITSTATUS(st) == 5);
}

/*
 * pread in one thread while another reads the same descriptor in order:
 * pread must not borrow the shared offset, even while it sleeps on the
 * disk. The file is bigger than the block cache, so both go to the disk.
 */
#define PR_FILE  "/prtest.dat"
#define PR_SIZE  (256 * 1024)

static int pr_fd;
static volatile int pr_done;

static void *preader(void *arg)
{
    (void)arg;
    unsigned seed = 12345;
    long bad = 0;

    for (int i = 0; i < 300; i++)
    {
        seed = seed * 1103515245u + 12345u;
        unsigned off = (seed >> 4) % (PR_SIZE / 4 - 16) * 4;
        unsigned words[16];

        if (pread(pr_fd, words, sizeof(words), off) != (ssize_t)sizeof(words))
            bad++;
        else
            for (int w = 0; w < 16; w++)
                bad += words[w] != off + w * 4u;
    }

    pr_done = 1;
    return (void *)bad;
}

static void pread_race(void)
{
    pr_fd = open(PR_FILE, O_RDWR | O_CREAT | O_TRUNC, 0644);

    static unsigned words[PR_SIZE / 4];

    for (unsigned i = 0; i < PR_SIZE / 4; i++)
        words[i] = i * 4;

    int made = pr_fd >= 0 && write(pr_fd, words, PR_SIZE) == PR_SIZE;

    check("pread race: test file written", made);
    if (!made)
        return;

    pthread_t t;
    void *pbad;
    long bad = 0, rounds = 0;

    pr_done = 0;
    pthread_create(&t, NULL, preader, NULL);

    while (!pr_done)
    {
        unsigned pos = 0, chunk[128];
        ssize_t n;

        lseek(pr_fd, 0, SEEK_SET);
        while (!pr_done && (n = read(pr_fd, chunk, sizeof(chunk))) > 0)
        {
            bad += chunk[0] != pos;
            pos += (unsigned)n;
            bad += lseek(pr_fd, 0, SEEK_CUR) != (off_t)pos;
        }
        rounds++;
    }

    pthread_join(t, &pbad);
    check("pread from a thread reads its own offset", (long)pbad == 0);
    check("... read() in another thread keeps the shared offset", bad == 0 && rounds > 0);

    close(pr_fd);
    unlink(PR_FILE);
}

int main(void)
{
    basics();
    mutexes();
    conditions();
    sharing();
    signals();
    endings();
    pread_race();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
