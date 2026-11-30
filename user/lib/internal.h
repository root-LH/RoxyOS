#ifndef _LIBC_INTERNAL_H
#define _LIBC_INTERNAL_H

/* Shared between libc source files only (not installed). */

/* 10^n for n >= 0, as exact as long double allows (user/lib/strtod.c). */
long double __pow10l(int n);

/* Writes every stream's pending output (user/lib/stdio.c, called by exit). */
void __stdio_flush_all(void);

#endif
