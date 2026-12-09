#ifndef _TERMIOS_H
#define _TERMIOS_H

/*
 * Terminal settings (POSIX termios) of the console, /dev/tty. struct
 * termios, the flags (ICANON, ECHO, ...), c_cc[] indices (VMIN, VTIME,
 * ...) and TCSANOW & co. come from abi.h, shared with the kernel.
 *
 *   ICANON on   read() returns whole lines; VERASE / VKILL / VWERASE edit
 *               them, VEOF on an empty line is end of file
 *   ICANON off  read() waits for VMIN bytes, or VTIME tenths of a second
 *   ECHO        typed characters appear (control characters as ^X with ECHOCTL)
 *   ISIG        VINTR / VQUIT / VSUSP send SIGINT / SIGQUIT / SIGTSTP
 *               to the foreground group
 *
 * Keys arrive as the Linux console sends them: Enter CR (ICRNL makes it
 * NL), Backspace DEL, arrows ESC [ A..D, Home/End ESC [ 1~ / 4~ ...
 * The speed is stored and means nothing.
 */

#include "abi.h"

int tcgetattr(int fd, struct termios *t);
int tcsetattr(int fd, int action, const struct termios *t);   /* TCSANOW / TCSADRAIN / TCSAFLUSH */

/* No ICANON, ECHO, ISIG, IEXTEN, input or output processing; VMIN 1, VTIME 0. */
void cfmakeraw(struct termios *t);

speed_t cfgetispeed(const struct termios *t);
speed_t cfgetospeed(const struct termios *t);
int cfsetispeed(struct termios *t, speed_t speed);
int cfsetospeed(struct termios *t, speed_t speed);
int cfsetspeed(struct termios *t, speed_t speed);

int tcflush(int fd, int queue);         /* TCIFLUSH / TCOFLUSH / TCIOFLUSH */
int tcdrain(int fd);                    /* output is never held: returns at once */
int tcflow(int fd, int action);
int tcsendbreak(int fd, int duration);

#endif
