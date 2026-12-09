#ifndef TTY_H
#define TTY_H

#include "types.h"
#include "uapi/abi.h"

/*
 * The console terminal (/dev/tty): a line discipline with termios between
 * the keyboard and read(), and output processing between write() and the
 * screen (+ COM1).
 *
 * Keys arrive from IRQ1 as bytes: the keyboard driver turns arrows and the
 * like into escape sequences (ESC [ A ...), Enter into CR, Backspace into
 * DEL, as the Linux console does. Input is processed when it arrives, as
 * Linux does: echo, ISIG (VINTR/VQUIT/VSUSP -> the foreground group) and,
 * with ICANON, line editing (VERASE, VKILL, VWERASE) and VEOF/VEOL.
 *
 * RoxyOS rule kept from before termios: with no foreground group
 * (tcsetpgrp(0)), the signal keys are ordinary input.
 */

/* Default settings: ICANON ECHO ISIG ICRNL OPOST|ONLCR, ^C ^\ DEL ^U ^D ^Z. */
void tty_init(void);

/* IRQ1: one byte from the keyboard. */
void tty_receive(unsigned char c);
void tty_receive_str(const char *s);

/*
 * read() and write() on /dev/tty. read blocks according to ICANON and
 * VMIN/VTIME (or returns -EAGAIN when nonblocking and nothing is ready);
 * -EINTR when a signal comes before any byte.
 */
int tty_read(char *buf, uint32_t len, int nonblocking);
int tty_write(const char *buf, uint32_t len);

/* poll(): would read() return without blocking? */
int tty_readable(void);

/* For ioctl(): TCGETS / TCSETS*, TCFLSH (input), FIONREAD. */
void tty_get_termios(struct termios *out);
void tty_set_termios(const struct termios *t, int flush_input);
void tty_flush_input(void);
int tty_input_count(void);

/*
 * For the kernel shell: one key as getkey() gives it (ASCII, or a KEY_*
 * code from an escape sequence). The first call puts the terminal in raw
 * mode; tty_getkey_done() puts the settings back. -1 if interrupted.
 */
int tty_getkey(void);
void tty_getkey_done(void);

#endif
