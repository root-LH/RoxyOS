#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

/*
 * L4: termios on the console through musl (TCGETS/TCSETS, TIOCGPGRP/
 * TIOCSPGRP, VMIN/VTIME, ISIG, ICANON editing, echo).
 *
 * The first part needs no typing. The rest prints a marker <<X>> and
 * waits; the test driver then types what the marker's comment says
 * (QEMU sendkey). Run by hand: type the same.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-48s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

static struct termios orig;

static void marker(const char *m)
{
    printf("<<%s>>\n", m);
    fflush(stdout);
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static void set_raw(int vmin, int vtime, int isig)
{
    struct termios t = orig;

    t.c_lflag &= ~(ICANON | ECHO | IEXTEN | ISIG);
    t.c_iflag &= ~(ICRNL | IXON);
    if (isig)
        t.c_lflag |= ISIG;
    t.c_cc[VMIN] = (cc_t)vmin;
    t.c_cc[VTIME] = (cc_t)vtime;
    tcsetattr(0, TCSANOW, &t);
}

static volatile int got_sig;

static void on_signal(int sig)
{
    got_sig = sig;
}

static void no_typing(void)
{
    struct termios t;

    check("isatty(0)", isatty(0));
    check("tcgetattr", tcgetattr(0, &t) == 0);
    check("defaults: ICANON ECHO ISIG IEXTEN",
          (t.c_lflag & (ICANON | ECHO | ISIG | IEXTEN)) == (ICANON | ECHO | ISIG | IEXTEN));
    check("defaults: ICRNL, OPOST|ONLCR", (t.c_iflag & ICRNL) && (t.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR));
    check("defaults: ^C ^\\ DEL ^U ^D ^Z, VMIN 1 VTIME 0",
          t.c_cc[VINTR] == 3 && t.c_cc[VQUIT] == 0x1C && t.c_cc[VERASE] == 0x7F &&
          t.c_cc[VKILL] == 0x15 && t.c_cc[VEOF] == 4 && t.c_cc[VSUSP] == 0x1A &&
          t.c_cc[VMIN] == 1 && t.c_cc[VTIME] == 0);

    orig = t;

    t.c_cc[VEOL] = 'x';
    t.c_lflag &= ~ECHOCTL;
    tcsetattr(0, TCSANOW, &t);

    struct termios back;

    tcgetattr(0, &back);
    check("tcsetattr then tcgetattr: same settings",
          back.c_cc[VEOL] == 'x' && !(back.c_lflag & ECHOCTL) && back.c_iflag == t.c_iflag);
    tcsetattr(0, TCSANOW, &orig);

    errno = 0;
    check("tcsetattr(bad action) -> EINVAL", tcsetattr(0, 7, &orig) == -1 && errno == EINVAL);
    check("cfgetospeed B38400", cfgetospeed(&orig) == B38400);

    check("tcgetpgrp(0) is our group", tcgetpgrp(0) == getpgrp());
    check("tcsetpgrp(0, own group)", tcsetpgrp(0, getpgrp()) == 0);
    errno = 0;
    check("tcsetpgrp(0, no such group) -> EPERM", tcsetpgrp(0, 30000) == -1 && errno == EPERM);

    struct winsize ws;

    check("TIOCGWINSZ 25 x 80", ioctl(0, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 25 && ws.ws_col == 80);

    int fds[2];

    pipe(fds);
    errno = 0;
    check("tcgetattr(pipe) -> ENOTTY", tcgetattr(fds[0], &t) == -1 && errno == ENOTTY);

    int fd = open("/dev/null", O_RDONLY);

    errno = 0;
    check("tcgetattr(/dev/null) -> ENOTTY", tcgetattr(fd, &t) == -1 && errno == ENOTTY);
    close(fd);

    int on = 1, n = -1;

    check("FIONBIO on a pipe", ioctl(fds[0], FIONBIO, &on) == 0 && (fcntl(fds[0], F_GETFL) & O_NONBLOCK));
    close(fds[0]);
    close(fds[1]);

    check("FIONREAD: nothing typed", ioctl(0, FIONREAD, &n) == 0 && n == 0);

    char c;

    set_raw(0, 0, 0);
    long t0 = now_ms();
    check("raw VMIN 0 VTIME 0: returns 0 at once", read(0, &c, 1) == 0 && now_ms() - t0 < 50);

    set_raw(0, 3, 0);
    t0 = now_ms();
    int r = (int)read(0, &c, 1);
    long took = now_ms() - t0;
    check("raw VMIN 0 VTIME 3: 0 after about 300 ms", r == 0 && took >= 280 && took < 600);

    struct pollfd p = { 0, POLLIN, 0 };

    check("poll: not readable", poll(&p, 1, 0) == 0);

    int fl = fcntl(0, F_GETFL);

    fcntl(0, F_SETFL, fl | O_NONBLOCK);
    set_raw(1, 0, 0);
    errno = 0;
    check("raw, O_NONBLOCK: EAGAIN", read(0, &c, 1) == -1 && errno == EAGAIN);
    tcsetattr(0, TCSANOW, &orig);
    errno = 0;
    check("lines, O_NONBLOCK: EAGAIN", read(0, &c, 1) == -1 && errno == EAGAIN);
    fcntl(0, F_SETFL, fl);
}

static void typing(void)
{
    char buf[64];
    int n;

    /* abX, Backspace, c, Enter */
    marker("LINE");
    n = (int)read(0, buf, sizeof(buf));
    check("line with an erase: \"abc\\n\"", n == 4 && memcmp(buf, "abc\n", 4) == 0);

    /* junk, Ctrl+U, ok, Enter */
    marker("KILL");
    n = (int)read(0, buf, sizeof(buf));
    check("Ctrl+U kills the line: \"ok\\n\"", n == 3 && memcmp(buf, "ok\n", 3) == 0);

    /* one two, Ctrl+W, three, Enter */
    marker("WERASE");
    n = (int)read(0, buf, sizeof(buf));
    check("Ctrl+W erases a word: \"one three\\n\"", n == 10 && memcmp(buf, "one three\n", 10) == 0);

    /* Ctrl+D */
    marker("EOF");
    n = (int)read(0, buf, sizeof(buf));
    check("Ctrl+D on an empty line: end of file", n == 0);

    /* hi, Ctrl+D */
    marker("PUSH");
    n = (int)read(0, buf, sizeof(buf));
    check("hi Ctrl+D: \"hi\" without a newline", n == 2 && memcmp(buf, "hi", 2) == 0);

    /* line1 Enter line2 Enter: two reads */
    marker("TWO");
    n = (int)read(0, buf, sizeof(buf));
    int m = (int)read(0, buf + 10, sizeof(buf) - 10);
    check("one line per read", n == 6 && memcmp(buf, "line1\n", 6) == 0 &&
          m == 6 && memcmp(buf + 10, "line2\n", 6) == 0);

    /* echo off: secret Enter */
    struct termios t = orig;

    t.c_lflag &= ~ECHO;
    tcsetattr(0, TCSANOW, &t);
    marker("NOECHO");
    n = (int)read(0, buf, sizeof(buf));
    check("ECHO off: the line still arrives", n == 7 && memcmp(buf, "secret\n", 7) == 0);

    /* raw: q Up Enter Ctrl+C (VMIN 6 waits for all six bytes) */
    set_raw(6, 0, 0);
    marker("RAW");
    n = 0;
    while (n < 6)
    {
        int k = (int)read(0, buf + n, sizeof(buf) - (size_t)n);
        if (k <= 0)
            break;
        n += k;
    }
    check("raw: q, ESC [ A, CR (no ICRNL), ^C as a byte",
          n == 6 && memcmp(buf, "q\033[A\r\003", 6) == 0);

    /* raw VMIN 10 VTIME 5: xyz, then nothing */
    set_raw(10, 5, 0);
    marker("INTER");
    long t0 = now_ms();
    n = (int)read(0, buf, sizeof(buf));
    check("VMIN 10 VTIME 5: 3 bytes after the pause", n == 3 && memcmp(buf, "xyz", 3) == 0);
    (void)t0;

    /* ISIG with a handler, no SA_RESTART: Ctrl+C */
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);

    set_raw(1, 0, 1);
    marker("INTR");
    errno = 0;
    n = (int)read(0, buf, 1);
    check("Ctrl+C with ISIG: SIGINT, read -> EINTR", n == -1 && errno == EINTR && got_sig == SIGINT);

    /* Ctrl+Z then Ctrl+\ (handled), then k */
    got_sig = 0;
    marker("SUSP");
    n = (int)read(0, buf, 1);
    int first = got_sig;
    if (n < 0)
        n = (int)read(0, buf, 1);
    if (n < 0)
        n = (int)read(0, buf, 1);
    check("Ctrl+Z, Ctrl+\\ send signals, not bytes", first == SIGTSTP && n == 1 && buf[0] == 'k');

    /* typed now, then thrown away by TCSAFLUSH */
    marker("FLUSH");
    sleep(2);
    n = -1;
    ioctl(0, FIONREAD, &n);
    check("FIONREAD counts typed bytes", n == 4);
    t = orig;
    tcsetattr(0, TCSAFLUSH, &t);
    ioctl(0, FIONREAD, &n);
    check("TCSAFLUSH throws them away", n == 0);

    tcsetattr(0, TCSANOW, &orig);
}

int main(void)
{
    no_typing();
    typing();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
