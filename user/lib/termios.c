#include <termios.h>
#include <unistd.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <sys/ioctl.h>

/* termios over ioctl, and getkey() over a raw /dev/tty. */

int tcgetattr(int fd, struct termios *t)
{
    return ioctl(fd, TCGETS, t);
}

int tcsetattr(int fd, int action, const struct termios *t)
{
    if (action < TCSANOW || action > TCSAFLUSH)
    {
        errno = EINVAL;
        return -1;
    }

    return ioctl(fd, TCSETS + action, t);
}

void cfmakeraw(struct termios *t)
{
    t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~OPOST;
    t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

speed_t cfgetispeed(const struct termios *t)
{
    return t->c_cflag & CBAUD;
}

speed_t cfgetospeed(const struct termios *t)
{
    return t->c_cflag & CBAUD;
}

int cfsetospeed(struct termios *t, speed_t speed)
{
    if (speed & ~CBAUD)
    {
        errno = EINVAL;
        return -1;
    }

    t->c_cflag = (t->c_cflag & ~CBAUD) | speed;
    return 0;
}

int cfsetispeed(struct termios *t, speed_t speed)
{
    return speed ? cfsetospeed(t, speed) : 0;
}

int cfsetspeed(struct termios *t, speed_t speed)
{
    return cfsetospeed(t, speed);
}

int tcflush(int fd, int queue)
{
    return ioctl(fd, TCFLSH, queue);
}

int tcdrain(int fd)
{
    return ioctl(fd, TCSBRK, 1);
}

int tcflow(int fd, int action)
{
    return ioctl(fd, TCXONC, action);
}

int tcsendbreak(int fd, int duration)
{
    (void)duration;
    return ioctl(fd, TCSBRK, 0);
}

/* ------------------------------------------------------------------ */
/* getkey                                                              */
/* ------------------------------------------------------------------ */

static int key_fd = -1;
static int raw_on, have_saved;
static struct termios saved;

void getkey_done(void)
{
    if (raw_on)
    {
        tcsetattr(key_fd, TCSANOW, &saved);
        raw_on = 0;
    }
}

static int raw_mode(void)
{
    struct termios t;

    if (raw_on)
        return 0;

    if (key_fd < 0 && (key_fd = open("/dev/tty", O_RDWR | O_CLOEXEC)) < 0)
        return -1;

    if (tcgetattr(key_fd, &t) < 0)
        return -1;

    /* The settings from before the first call are the ones to go back to. */
    if (!have_saved)
    {
        saved = t;
        have_saved = 1;
        atexit(getkey_done);
    }

    /* Output processing stays: programs still write "\n" for a new line. */
    t.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    t.c_iflag &= ~(ICRNL | INLCR | IGNCR | IXON);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;

    if (tcsetattr(key_fd, TCSANOW, &t) < 0)
        return -1;

    raw_on = 1;
    return 0;
}

/* The next byte; -2 if none comes within 100 ms (wait), -1 on error. */
static int next_byte(int wait)
{
    unsigned char c;

    if (wait)
    {
        struct pollfd p = { key_fd, POLLIN, 0 };

        if (poll(&p, 1, 100) <= 0)
            return -2;
    }

    int n = read(key_fd, &c, 1);

    return n == 1 ? c : n == 0 ? -2 : -1;
}

/* After ESC: [ or O, then a letter or digits and ~. Anything else is a lone Esc. */
static int escape_key(void)
{
    int c = next_byte(1);

    if (c != '[' && c != 'O')
        return 27;

    c = next_byte(1);

    switch (c)
    {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
    }

    if (c < '0' || c > '9')
        return 27;

    int num = 0;

    while (c >= '0' && c <= '9')
    {
        num = num * 10 + (c - '0');
        c = next_byte(1);
    }

    if (c != '~')
        return 27;

    switch (num)
    {
        case 1: case 7: return KEY_HOME;
        case 2: return KEY_INSERT;
        case 3: return KEY_DELETE;
        case 4: case 8: return KEY_END;
        case 5: return KEY_PGUP;
        case 6: return KEY_PGDN;
        default: return 27;
    }
}

int getkey(void)
{
    if (raw_mode() < 0)
        return -1;

    int c = next_byte(0);

    if (c < 0)
        return -1;

    switch (c)
    {
        case '\r': return '\n';
        case 0x7F: return '\b';
        case 27:   return escape_key();
        default:   return c;
    }
}
