#ifndef PRINTK_H
#define PRINTK_H

#include <stdarg.h>
#include "types.h"

void printk(const char *str);

/* Writes len bytes (NULs included) to the console and COM1. */
void printk_write(const char *buf, size_t len);
void printk_hex(uint32_t value);
void printk_dec(uint32_t value);

/*
 * Formatted kernel output to the VGA console and COM1.
 * Specifiers: %s %c %d %i %u %x %X %p %%
 * Flags/width: '-', '0', width digits (e.g. %08x, %-10s).
 * Length: 'l' (long), 'll' (long long), 'z' (size_t); 'h' is accepted and ignored.
 * %p is zero-padded to the pointer width (8 or 16 digits).
 */
int kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int kvprintf(const char *fmt, va_list ap);

/*
 * Formats into buf (size bytes, always NUL-terminated when size > 0).
 * Returns the length the whole text would have, like snprintf.
 */
int ksnprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

/* Serial-only log: goes to COM1, never touches the screen. */
int klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
