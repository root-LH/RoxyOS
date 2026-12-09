#ifndef KEYBOARD_H
#define KEYBOARD_H

#define INPUT_BUFFER_SIZE 256

/*
 * KEY_* codes (0x81~) and KEY_CTRL() come from uapi/abi.h: they are ints,
 * so compare them with keys read as unsigned (keyboard_read).
 */
#include "uapi/abi.h"

/* keyboard_modifiers() bits */
#define KEYMOD_SHIFT 0x01
#define KEYMOD_CTRL  0x02
#define KEYMOD_ALT   0x04
#define KEYMOD_CAPS  0x08

void keyboard_init(void);
/*
 * IRQ1 (registered by keyboard_init): each key goes to the terminal
 * (tty_receive) as the bytes the Linux console sends: Enter CR, Backspace
 * DEL, arrows ESC [ A..D, Home/Insert/Delete/End/PgUp/PgDn ESC [ 1..6 ~,
 * Alt+key ESC key. Ctrl+Alt+Del reboots.
 */
void keyboard_handler(void *ctx);

/* Shift/Ctrl/Alt/CapsLock state right now (KEYMOD_*). */
int keyboard_modifiers(void);

/* Resets the machine through the keyboard controller. */
void keyboard_reboot(void) __attribute__((noreturn));
#endif