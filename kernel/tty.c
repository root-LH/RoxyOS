#include "include/tty.h"
#include "include/console.h"
#include "include/serial.h"
#include "include/vga.h"
#include "include/string.h"
#include "include/process.h"
#include "include/cpu.h"
#include "include/wait.h"
#include "include/poll.h"
#include "include/pit.h"

/*
 * Input: a ring of bytes, counters only grow (index = counter % TTY_BUF).
 *
 *   head ......... canon_head ......... tail
 *   [ ready to read ][ line being typed ]
 *
 * With ICANON, read() takes bytes up to canon_head, which moves to tail
 * when a line ends (NL, VEOL, VEOF). Without it everything up to tail is
 * readable (canon_head follows tail). mark[] flags the byte that ends a
 * line: MARK_EOL is read like any other byte and ends the read, MARK_EOF
 * (the VEOF character) ends it without being returned.
 */
#define TTY_BUF 1024
_Static_assert((TTY_BUF & (TTY_BUF - 1)) == 0, "TTY_BUF must be a power of two");

enum { MARK_NONE, MARK_EOL, MARK_EOF };

static char buf[TTY_BUF];
static uint8_t mark[TTY_BUF];
static uint32_t head, canon_head, tail;

/* Screen column where the line being typed started (for erasing tabs). */
static int canon_column;

static struct termios tio;
static wait_queue_t tty_wq = WAIT_QUEUE_INIT;

/*
 * Echo goes out from IRQ1, possibly while a program's write() is half
 * way through an escape sequence. Writers run with interrupts off for a
 * chunk at a time, and echo waits here while the console is inside a
 * sequence; the next write flushes it.
 */
#define ECHO_BUF 256
static char echo_buf[ECHO_BUF];
static uint32_t echo_head, echo_tail;

#define WRITE_CHUNK 128

#define L(flag) (tio.c_lflag & (flag))
#define I(flag) (tio.c_iflag & (flag))

static inline uint32_t idx(uint32_t n)
{
    return n & (TTY_BUF - 1);
}

void tty_init(void)
{
    memset(&tio, 0, sizeof(tio));

    tio.c_iflag = ICRNL | IXON;
    tio.c_oflag = OPOST | ONLCR;
    tio.c_cflag = B38400 | CS8 | CREAD | HUPCL;
    tio.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;

    tio.c_cc[VINTR]    = KEY_CTRL('C');
    tio.c_cc[VQUIT]    = KEY_CTRL('\\');
    tio.c_cc[VERASE]   = 0x7F;
    tio.c_cc[VKILL]    = KEY_CTRL('U');
    tio.c_cc[VEOF]     = KEY_CTRL('D');
    tio.c_cc[VTIME]    = 0;
    tio.c_cc[VMIN]     = 1;
    tio.c_cc[VSTART]   = KEY_CTRL('Q');
    tio.c_cc[VSTOP]    = KEY_CTRL('S');
    tio.c_cc[VSUSP]    = KEY_CTRL('Z');
    tio.c_cc[VREPRINT] = KEY_CTRL('R');
    tio.c_cc[VDISCARD] = KEY_CTRL('O');
    tio.c_cc[VWERASE]  = KEY_CTRL('W');
    tio.c_cc[VLNEXT]   = KEY_CTRL('V');
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

/* One byte to the screen and COM1, with OPOST processing. Interrupts off. */
static void out_byte(char c)
{
    if ((tio.c_oflag & OPOST) && c == '\n')
    {
        if (tio.c_oflag & ONLCR)
        {
            console_putchar('\n');      /* the console's NL returns too */
            serial_putchar('\r');
            serial_putchar('\n');
            return;
        }
    }
    else if ((tio.c_oflag & OPOST) && c == '\r' && (tio.c_oflag & OCRNL))
    {
        c = '\n';
    }

    if (c == '\n')
        console_linefeed();             /* NL alone: down, same column */
    else
        console_putchar(c);

    serial_putchar(c);
}

static void echo_flush(void)
{
    while (echo_head != echo_tail && console_idle())
        out_byte(echo_buf[echo_head++ % ECHO_BUF]);
}

static void echo_byte(char c)
{
    if (echo_tail - echo_head < ECHO_BUF)
        echo_buf[echo_tail++ % ECHO_BUF] = c;
}

static void echo_str(const char *s)
{
    while (*s)
        echo_byte(*s++);
}

/* A received character as echo shows it: ^X for control characters with ECHOCTL. */
static void echo_char(unsigned char c)
{
    if (L(ECHOCTL) && (c < ' ' || c == 0x7F) && c != '\t' && c != '\n')
    {
        echo_byte('^');
        echo_byte(c == 0x7F ? '?' : (char)(c ^ 0x40));
    }
    else
    {
        echo_byte((char)c);
    }
}

int tty_write(const char *data, uint32_t len)
{
    uint32_t done = 0;

    while (done < len)
    {
        uint32_t n = len - done < WRITE_CHUNK ? len - done : WRITE_CHUNK;
        uint32_t flags = irq_save();

        for (uint32_t i = 0; i < n; i++)
            out_byte(data[done + i]);

        echo_flush();
        irq_restore(flags);

        done += n;
    }

    return (int)len;
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

static void wake_readers(void)
{
    wait_queue_wake_all(&tty_wq);
    poll_wake();
}

/* Screen width of the typed line's characters from..to, starting at column col. */
static int line_column(uint32_t to)
{
    int col = canon_column;

    for (uint32_t i = canon_head; i < to; i++)
    {
        unsigned char c = (unsigned char)buf[idx(i)];

        if (c == '\t')
            col = (col + 8) & ~7;
        else if (c < ' ' || c == 0x7F)
            col += L(ECHOCTL) ? 2 : 0;
        else
            col++;
    }

    return col;
}

/* Takes back the last typed character of the line; 0 if there is none. */
static int erase_one(void)
{
    if (tail == canon_head)
        return 0;

    tail--;

    if (L(ECHO))
    {
        unsigned char c = (unsigned char)buf[idx(tail)];
        int width;

        if (c == '\t')
            width = line_column(tail + 1) - line_column(tail);
        else
            width = (c < ' ' || c == 0x7F) ? (L(ECHOCTL) ? 2 : 0) : 1;

        for (int i = 0; i < width; i++)
            echo_str(L(ECHOE) ? "\b \b" : "\b");
    }

    return 1;
}

static void store(unsigned char c, int m)
{
    /* Full: drop it, but in a line always leave room for its end. */
    uint32_t used = tail - head;

    if (used >= TTY_BUF - 1 || (L(ICANON) && m == MARK_NONE && used >= TTY_BUF - 2))
        return;

    if (L(ICANON) && tail == canon_head)
        canon_column = vga_get_cursor_x();

    buf[idx(tail)] = (char)c;
    mark[idx(tail)] = (uint8_t)m;
    tail++;

    if (!L(ICANON) || m != MARK_NONE)
    {
        canon_head = tail;
        wake_readers();
    }
}

static int is_cc(unsigned char c, int which)
{
    return tio.c_cc[which] != 0 && c == tio.c_cc[which];
}

static int signal_key(unsigned char c)
{
    if (is_cc(c, VINTR))
        return SIGINT;
    if (is_cc(c, VQUIT))
        return SIGQUIT;
    if (is_cc(c, VSUSP))
        return SIGTSTP;
    return 0;
}

static void receive(unsigned char c)
{
    if (I(ISTRIP))
        c &= 0x7F;

    if (c == '\r')
    {
        if (I(IGNCR))
            return;
        if (I(ICRNL))
            c = '\n';
    }
    else if (c == '\n' && I(INLCR))
    {
        c = '\r';
    }

    if (L(ISIG))
    {
        int sig = signal_key(c);

        if (sig && process_signal_foreground(sig))
        {
            if (!L(NOFLSH))
                canon_head = tail = head;

            if (L(ECHO))
                echo_char(c);
            return;
        }
    }

    if (L(ICANON))
    {
        if (is_cc(c, VERASE) || c == '\b')
        {
            erase_one();
            return;
        }

        if (is_cc(c, VKILL))
        {
            /* ECHOKE: erase it from the screen; else show ^U (and NL with ECHOK). */
            if (L(ECHO) && L(ECHOKE))
            {
                while (erase_one())
                    ;
                return;
            }

            if (L(ECHO))
            {
                echo_char(c);
                if (L(ECHOK))
                    echo_byte('\n');
            }

            tail = canon_head;
            return;
        }

        if (L(IEXTEN) && is_cc(c, VWERASE))
        {
            while (tail != canon_head && (buf[idx(tail - 1)] == ' ' || buf[idx(tail - 1)] == '\t'))
                erase_one();
            while (tail != canon_head && buf[idx(tail - 1)] != ' ' && buf[idx(tail - 1)] != '\t')
                erase_one();
            return;
        }

        if (L(IEXTEN) && is_cc(c, VREPRINT))
        {
            if (L(ECHO))
            {
                echo_char(c);
                echo_byte('\n');

                for (uint32_t i = canon_head; i < tail; i++)
                    echo_char((unsigned char)buf[idx(i)]);
            }
            return;
        }

        if (is_cc(c, VEOF))
        {
            store(c, MARK_EOF);
            return;
        }

        if (c == '\n' || is_cc(c, VEOL) || (L(IEXTEN) && is_cc(c, VEOL2)))
        {
            if (L(ECHO) || (c == '\n' && L(ECHONL)))
                echo_char(c);

            store(c, MARK_EOL);
            return;
        }
    }

    if (L(ECHO))
        echo_char(c);

    store(c, MARK_NONE);
}

void tty_receive(unsigned char c)
{
    uint32_t flags = irq_save();

    receive(c);
    echo_flush();

    irq_restore(flags);
}

void tty_receive_str(const char *s)
{
    uint32_t flags = irq_save();

    while (*s)
        receive((unsigned char)*s++);

    echo_flush();
    irq_restore(flags);
}

/* Bytes read() may take now. Interrupts off. */
static uint32_t ready(void)
{
    return (L(ICANON) ? canon_head : tail) - head;
}

int tty_readable(void)
{
    uint32_t flags = irq_save();
    uint32_t n = ready();
    int ok;

    /* Raw with VMIN > 1 and no VTIME: poll says ready only for VMIN bytes, as Linux. */
    if (!L(ICANON) && tio.c_cc[VTIME] == 0 && tio.c_cc[VMIN] > 1)
        ok = n >= tio.c_cc[VMIN];
    else
        ok = n > 0;

    irq_restore(flags);

    return ok;
}

int tty_input_count(void)
{
    uint32_t flags = irq_save();
    int n = (int)ready();

    irq_restore(flags);

    return n;
}

void tty_flush_input(void)
{
    uint32_t flags = irq_save();

    head = canon_head = tail;

    irq_restore(flags);
}

void tty_get_termios(struct termios *out)
{
    uint32_t flags = irq_save();

    *out = tio;

    irq_restore(flags);
}

void tty_set_termios(const struct termios *t, int flush_input)
{
    uint32_t flags = irq_save();

    tio = *t;

    /* Whatever was typed is readable now, a line or not (and stays so going back to lines). */
    canon_head = tail;

    if (flush_input)
        head = canon_head = tail;

    irq_restore(flags);

    wake_readers();
}

/* Lines: up to and including the line's end; VEOF ends without being returned. */
static int read_canonical(char *out, uint32_t len)
{
    uint32_t n = 0;

    while (n < len && head != canon_head)
    {
        uint32_t i = idx(head++);

        if (mark[i] == MARK_EOF)
            break;

        out[n++] = buf[i];

        if (mark[i] == MARK_EOL)
            break;
    }

    return (int)n;
}

static uint32_t read_raw(char *out, uint32_t len)
{
    uint32_t n = 0;

    while (n < len && head != tail)
        out[n++] = buf[idx(head++)];

    return n;
}

int tty_read(char *out, uint32_t len, int nonblocking)
{
    if (len == 0)
        return 0;

    uint32_t flags = irq_save();

    if (L(ICANON))
    {
        while (head == canon_head)
        {
            if (nonblocking || wait_queue_sleep(&tty_wq, 1) < 0)
            {
                irq_restore(flags);
                return nonblocking ? -EAGAIN : -EINTR;
            }
        }

        /*
         * A setting change while asleep may have left raw input; it still
         * reads as lines here.
         */
        int n = read_canonical(out, len);

        irq_restore(flags);
        return n;
    }

    /*
     * VMIN/VTIME:  MIN > 0, TIME 0  blocks for MIN bytes (or len)
     *              MIN 0, TIME 0    whatever is there, maybe nothing
     *              MIN 0, TIME > 0  waits up to TIME for the first byte
     *              MIN > 0, TIME > 0  MIN bytes, giving up TIME after the last one
     */
    uint32_t min = tio.c_cc[VMIN];
    uint32_t time = tio.c_cc[VTIME];
    uint32_t want = min < len ? min : len;
    uint32_t ticks = ms_to_ticks(time * 100);
    uint32_t deadline = timer_ticks + ticks;   /* MIN 0: for the whole read */
    uint32_t n = 0;

    for (;;)
    {
        /* Settings changed while asleep: lines again. */
        if (L(ICANON))
        {
            if (n == 0)
            {
                irq_restore(flags);
                return tty_read(out, len, nonblocking);
            }
            break;
        }

        uint32_t got = read_raw(out + n, len - n);

        n += got;

        /* MIN > 0: the timer restarts with each byte. */
        if (min > 0 && got)
            deadline = timer_ticks + ticks;

        if (min == 0 ? (n > 0 || time == 0) : n >= want)
            break;

        if (nonblocking)
        {
            if (n == 0)
            {
                irq_restore(flags);
                return -EAGAIN;
            }
            break;
        }

        int r;

        /* The timer runs from the start (MIN 0) or from the last byte (MIN > 0, one read). */
        if (time && (min == 0 || n > 0))
        {
            int32_t left = (int32_t)(deadline - timer_ticks);

            if (left <= 0)
                break;

            r = wait_queue_sleep_timeout(&tty_wq, 1, (uint32_t)left);
        }
        else
        {
            r = wait_queue_sleep(&tty_wq, 1);
        }

        if (r < 0)
        {
            if (n == 0)
            {
                irq_restore(flags);
                return -EINTR;
            }
            break;
        }

        if (r == WAIT_TIMEOUT && head == tail)
            break;
    }

    irq_restore(flags);

    return (int)n;
}

/* ------------------------------------------------------------------ */
/* Keys for the kernel shell                                           */
/* ------------------------------------------------------------------ */

static struct termios saved_tio;
static int in_key_mode;

static int read_byte(int min, int time)
{
    uint32_t flags = irq_save();
    cc_t old_min = tio.c_cc[VMIN], old_time = tio.c_cc[VTIME];
    char c;

    tio.c_cc[VMIN] = (cc_t)min;
    tio.c_cc[VTIME] = (cc_t)time;
    irq_restore(flags);

    int n = tty_read(&c, 1, 0);

    flags = irq_save();
    tio.c_cc[VMIN] = old_min;
    tio.c_cc[VTIME] = old_time;
    irq_restore(flags);

    return n == 1 ? (unsigned char)c : n == 0 ? -2 : -1;
}

int tty_getkey(void)
{
    if (!in_key_mode)
    {
        struct termios raw;

        tty_get_termios(&saved_tio);
        raw = saved_tio;
        raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | IXON);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tty_set_termios(&raw, 0);
        in_key_mode = 1;
    }

    int c = read_byte(1, 0);

    if (c < 0)
        return -1;

    if (c == '\r')
        return '\n';

    if (c == 0x7F)
        return '\b';

    if (c != 27)
        return c;

    /* ESC [ x  or  ESC [ n ~  (or ESC O x); a lone ESC if nothing follows soon. */
    int c1 = read_byte(0, 1);

    if (c1 != '[' && c1 != 'O')
        return 27;

    int c2 = read_byte(0, 1);

    switch (c2)
    {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
    }

    if (c2 < '0' || c2 > '9')
        return 27;

    int num = c2 - '0', c3;

    while ((c3 = read_byte(0, 1)) >= '0' && c3 <= '9')
        num = num * 10 + (c3 - '0');

    if (c3 != '~')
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

void tty_getkey_done(void)
{
    if (in_key_mode)
    {
        tty_set_termios(&saved_tio, 0);
        in_key_mode = 0;
    }
}
