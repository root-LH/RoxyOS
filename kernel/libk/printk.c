#include <stdarg.h>
#include "../include/console.h"
#include "../include/serial.h"
#include "../include/printk.h"
#include "../include/types.h"

#define OUT_CONSOLE 0x1
#define OUT_SERIAL  0x2

/* Where formatted text goes: the console and/or COM1, or a buffer (ksnprintf). */
typedef struct
{
    int targets;
    char *buf;          /* OUT_BUFFER: holds up to size - 1 characters + NUL */
    size_t size;
    size_t len;
} sink_t;

#define OUT_BUFFER  0x4

static void out_char(sink_t *sink, char c)
{
    if (sink->targets & OUT_CONSOLE)
        console_putchar(c);

    if (sink->targets & OUT_SERIAL)
        serial_putchar(c);

    if ((sink->targets & OUT_BUFFER) && sink->len + 1 < sink->size)
        sink->buf[sink->len++] = c;
}

static void out_str(sink_t *sink, const char *s)
{
    while (*s)
        out_char(sink, *s++);
}

static sink_t sink_console = { OUT_CONSOLE | OUT_SERIAL, 0, 0, 0 };
static sink_t sink_serial = { OUT_SERIAL, 0, 0, 0 };

void printk(const char *str)
{
    out_str(&sink_console, str);
}

void printk_write(const char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        out_char(&sink_console, buf[i]);
}

void printk_hex(uint32_t value)
{
    kprintf("%08X", value);
}

void printk_dec(uint32_t value)
{
    kprintf("%u", value);
}

/*
 * *value /= base, returns the remainder (base <= 16). Only 32-bit divisions,
 * because the i386 kernel is not linked with libgcc (__udivdi3).
 */
static unsigned divmod_small(uint64_t *value, unsigned base)
{
    uint32_t hi = (uint32_t)(*value >> 32);
    uint32_t lo = (uint32_t)*value;

    if (hi == 0)
    {
        *value = lo / base;
        return lo % base;
    }

    /* long division in 16-bit steps: each partial dividend fits in 32 bits */
    uint32_t q_hi = hi / base;
    uint32_t r = hi % base;
    uint32_t part = (r << 16) | (lo >> 16);
    uint32_t q_mid = part / base;
    r = part % base;
    part = (r << 16) | (lo & 0xFFFF);
    uint32_t q_lo = part / base;
    r = part % base;

    *value = ((uint64_t)q_hi << 32) | (q_mid << 16) | q_lo;
    return r;
}

/* Writes the digits of value into buf in reverse order and returns the count. */
static int utoa_rev(uint64_t value, unsigned base, int upper, char *buf)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;

    do
    {
        buf[n++] = digits[divmod_small(&value, base)];
    } while (value);

    return n;
}

static int vformat(sink_t *sink, const char *fmt, va_list ap)
{
    int count = 0;

    for (; *fmt; fmt++)
    {
        if (*fmt != '%')
        {
            out_char(sink, *fmt);
            count++;
            continue;
        }

        fmt++;

        int left = 0;
        char pad = ' ';
        int width = 0;

        for (;; fmt++)
        {
            if (*fmt == '-')
                left = 1;
            else if (*fmt == '0')
                pad = '0';
            else
                break;
        }

        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        /* length: 0 int, 1 long, 2 long long, 3 size_t ('h' is promoted to int anyway) */
        int length = 0;

        for (;; fmt++)
        {
            if (*fmt == 'l')
                length = length ? 2 : 1;
            else if (*fmt == 'z')
                length = 3;
            else if (*fmt != 'h')
                break;
        }

        char tmp[24];
        const char *s = tmp;
        int len = 0;
        int neg = 0;
        int reversed = 0;

        switch (*fmt)
        {
            case 's':
                s = va_arg(ap, const char *);
                if (!s)
                    s = "(null)";
                while (s[len])
                    len++;
                pad = ' ';
                break;

            case 'c':
                tmp[0] = (char)va_arg(ap, int);
                len = 1;
                pad = ' ';
                break;

            case 'd':
            case 'i':
            {
                int64_t v;

                if (length == 2)
                    v = va_arg(ap, long long);
                else if (length == 1)
                    v = va_arg(ap, long);
                else if (length == 3)
                    v = va_arg(ap, ssize_t);
                else
                    v = va_arg(ap, int);

                uint64_t u = (uint64_t)v;
                if (v < 0)
                {
                    neg = 1;
                    u = 0 - u;
                }
                len = utoa_rev(u, 10, 0, tmp);
                reversed = 1;
                break;
            }

            case 'u':
            case 'x':
            case 'X':
            {
                uint64_t u;

                if (length == 2)
                    u = va_arg(ap, unsigned long long);
                else if (length == 1)
                    u = va_arg(ap, unsigned long);
                else if (length == 3)
                    u = va_arg(ap, size_t);
                else
                    u = va_arg(ap, unsigned int);

                len = utoa_rev(u, *fmt == 'u' ? 10 : 16, *fmt == 'X', tmp);
                reversed = 1;
                break;
            }

            case 'p':
                out_str(sink, "0x");
                count += 2;
                len = utoa_rev((uintptr_t)va_arg(ap, void *), 16, 0, tmp);
                reversed = 1;
                if (width < (int)sizeof(void *) * 2)
                    width = (int)sizeof(void *) * 2;
                pad = '0';
                left = 0;
                break;

            case '%':
                tmp[0] = '%';
                len = 1;
                break;

            case '\0':
                return count;

            default:
                /* unknown specifier: print it literally */
                out_char(sink, '%');
                out_char(sink, *fmt);
                count += 2;
                continue;
        }

        int total = len + neg;
        int padding = width > total ? width - total : 0;

        if (neg && pad == '0')
            out_char(sink, '-');

        if (!left)
            for (int i = 0; i < padding; i++)
                out_char(sink, pad);

        if (neg && pad != '0')
            out_char(sink, '-');

        if (reversed)
            for (int i = len - 1; i >= 0; i--)
                out_char(sink, s[i]);
        else
            for (int i = 0; i < len; i++)
                out_char(sink, s[i]);

        if (left)
            for (int i = 0; i < padding; i++)
                out_char(sink, ' ');

        count += total + padding;
    }

    return count;
}

int kvprintf(const char *fmt, va_list ap)
{
    return vformat(&sink_console, fmt, ap);
}

int kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vformat(&sink_console, fmt, ap);
    va_end(ap);
    return n;
}

int klog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vformat(&sink_serial, fmt, ap);
    va_end(ap);
    return n;
}

int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    sink_t sink = { OUT_BUFFER, buf, size, 0 };
    int n = vformat(&sink, fmt, ap);

    if (size > 0)
        buf[sink.len] = '\0';

    return n;
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
