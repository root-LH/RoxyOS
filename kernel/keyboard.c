#include "include/keyboard.h"
#include "include/io.h"
#include "include/printk.h"
#include "include/vga.h"
#include "include/string.h"
#include "include/irq.h"
#include "include/tty.h"

#define KEYBOARD_DATA_PORT   0x60
#define KEYBOARD_STATUS_PORT 0x64

static const char keymap[128] =
{
    0,
    27,     // ESC
    '1','2','3','4','5','6','7','8','9','0',
    '-','=',
    '\b',   // Backspace
    '\t',   // Tab
    'q','w','e','r','t','y','u','i','o','p',
    '[',']',
    '\n',   // Enter

    0,      // Left Ctrl

    'a','s','d','f','g','h','j','k','l',
    ';','\'','`',

    0,      // Left Shift

    '\\',

    'z','x','c','v','b','n','m',
    ',','.','/',

    0,      // Right Shift

    '*',

    0,      // Left Alt

    ' '      // Space
};

static const char shift_keymap[128] =
{
    0,
    27,
    '!','@','#','$','%','^','&','*','(',')',
    '_','+',
    '\b',
    '\t',
    'Q','W','E','R','T','Y','U','I','O','P',
    '{','}',
    '\n',

    0,

    'A','S','D','F','G','H','J','K','L',
    ':','"','~',

    0,

    '|',

    'Z','X','C','V','B','N','M',
    '<','>','?',

    0,

    '*',

    0,

    ' '
};


static int shift_pressed = 0;
static int caps_lock = 0;
static int extended_scancode = 0;

/* Left and right keys are tracked separately so releasing one keeps the other. */
static int ctrl_left = 0, ctrl_right = 0;
static int alt_left = 0, alt_right = 0;

int keyboard_modifiers(void)
{
    int mods = 0;

    if (shift_pressed)
        mods |= KEYMOD_SHIFT;
    if (ctrl_left || ctrl_right)
        mods |= KEYMOD_CTRL;
    if (alt_left || alt_right)
        mods |= KEYMOD_ALT;
    if (caps_lock)
        mods |= KEYMOD_CAPS;

    return mods;
}

/* A key's bytes, as the Linux console sends them, into the terminal. */
static void send(const char *bytes)
{
    tty_receive_str(bytes);
}

static void send_key(unsigned char c)
{
    if (alt_left || alt_right)
        tty_receive(27);    /* Alt+key: ESC prefix (meta) */

    tty_receive(c);
}

void keyboard_init(void)
{
    irq_register(1, keyboard_handler, 0);

    printk("Keyboard Initialized\n");
}

/* Pulses the CPU reset line through the 8042 controller. */
void keyboard_reboot(void)
{
    asm volatile("cli");

    /* Wait until the controller's input buffer is empty, then reset. */
    for (int i = 0; i < 100000 && (inb(KEYBOARD_STATUS_PORT) & 0x02); i++)
        ;

    outb(KEYBOARD_STATUS_PORT, 0xFE);

    /* Still here: load an empty IDT and fault (triple fault resets). */
    static const struct { uint16_t limit; uintptr_t base; } __attribute__((packed))
        no_idt = { 0, 0 };

    asm volatile("lidt %0; int $3" : : "m"(no_idt));

    for (;;)
        asm volatile("hlt");
}

/* Keys after an 0xE0 prefix (make codes; breaks only matter for modifiers). */
static void extended_key(uint8_t scancode)
{
    int released = scancode & 0x80;

    switch (scancode & 0x7F)
    {
        case 0x1D: ctrl_right = !released; return;
        case 0x38: alt_right = !released;  return;
    }

    if (released)
        return;

    switch (scancode)
    {
        case 0x4B: send("\033[D");  return;   /* arrows */
        case 0x4D: send("\033[C");  return;
        case 0x48: send("\033[A");  return;
        case 0x50: send("\033[B");  return;
        case 0x47: send("\033[1~"); return;   /* Home */
        case 0x4F: send("\033[4~"); return;   /* End */
        case 0x53:
            /* Ctrl+Alt+Del */
            if ((ctrl_left || ctrl_right) && (alt_left || alt_right))
                keyboard_reboot();

            send("\033[3~");
            return;
        case 0x49: send("\033[5~"); return;   /* PgUp */
        case 0x51: send("\033[6~"); return;   /* PgDn */
        case 0x52: send("\033[2~"); return;   /* Insert */
        case 0x1C: send_key('\r');  return;   /* keypad Enter */
        case 0x35: send_key('/');   return;   /* keypad / */
        default:   return;  /* includes the fake shifts around Print Screen */
    }
}

/* Keypad keys without 0xE0 (NumLock off): the same navigation keys. */
static unsigned char keypad_key(uint8_t scancode)
{
    switch (scancode)
    {
        case 0x47: return KEY_HOME;
        case 0x48: return KEY_UP;
        case 0x49: return KEY_PGUP;
        case 0x4B: return KEY_LEFT;
        case 0x4D: return KEY_RIGHT;
        case 0x4F: return KEY_END;
        case 0x50: return KEY_DOWN;
        case 0x51: return KEY_PGDN;
        case 0x52: return KEY_INSERT;
        case 0x53: return KEY_DELETE;
        case 0x37: return '*';
        case 0x4A: return '-';
        case 0x4E: return '+';
        default:   return 0;
    }
}

void keyboard_handler(void *ctx)
{
    (void)ctx;

    uint8_t scancode = inb(KEYBOARD_DATA_PORT);

    if (scancode == 0xE0)
    {
        extended_scancode = 1;
        return;
    }

    if (extended_scancode)
    {
        extended_scancode = 0;
        extended_key(scancode);
        return;
    }

    switch (scancode)
    {
        case 0x2A: case 0x36: shift_pressed = 1; return;   /* Shift */
        case 0xAA: case 0xB6: shift_pressed = 0; return;
        case 0x1D: ctrl_left = 1; return;                   /* Left Ctrl */
        case 0x9D: ctrl_left = 0; return;
        case 0x38: alt_left = 1;  return;                   /* Left Alt */
        case 0xB8: alt_left = 0;  return;
        case 0x3A: caps_lock = !caps_lock; return;
    }

    if (scancode & 0x80)
        return;

    unsigned char c = keypad_key(scancode);

    if (c == KEY_DELETE && (ctrl_left || ctrl_right) && (alt_left || alt_right))
        keyboard_reboot();

    if (!c && scancode < sizeof(keymap))
        c = keymap[scancode];

    if (c == 0)
        return;

    if (c >= 'a' && c <= 'z')
    {
        if (shift_pressed ^ caps_lock)
            c = c - 'a' + 'A';
    }
    else if (shift_pressed && scancode < sizeof(shift_keymap) && shift_keymap[scancode])
    {
        c = shift_keymap[scancode];
    }

    if (ctrl_left || ctrl_right)
    {
        /* Ctrl+letter (and Ctrl+[ \ ]) -> control codes 1~29. */
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '[' || c == '\\' || c == ']')
            c = KEY_CTRL(c);
        else if (c > ' ' && c < 0x80)
            return;     /* nothing to send for Ctrl+digit etc. */
    }

    /* Keys above 0x7F (keypad navigation) as escape sequences. */
    switch (c)
    {
        case KEY_UP:     send("\033[A");  return;
        case KEY_DOWN:   send("\033[B");  return;
        case KEY_RIGHT:  send("\033[C");  return;
        case KEY_LEFT:   send("\033[D");  return;
        case KEY_HOME:   send("\033[1~"); return;
        case KEY_INSERT: send("\033[2~"); return;
        case KEY_DELETE: send("\033[3~"); return;
        case KEY_END:    send("\033[4~"); return;
        case KEY_PGUP:   send("\033[5~"); return;
        case KEY_PGDN:   send("\033[6~"); return;
    }

    /* Enter sends CR and Backspace DEL, like the Linux console (ICRNL, VERASE). */
    if (c == '\n')
        c = '\r';
    else if (c == '\b')
        c = 0x7F;

    send_key(c);
}
