#ifndef PANIC_H
#define PANIC_H

/* Prints the message (printf-style) to screen + serial, then halts forever. */
void panic(const char *fmt, ...)
    __attribute__((noreturn, format(printf, 1, 2)));

/* The x86-64 kernel has no trap frame yet (ROADMAP 64-1). */
#ifndef __x86_64__
#include "isr.h"

/* Same as panic(), but also dumps the trap frame registers. */
void panic_regs(registers_t *r, const char *fmt, ...)
    __attribute__((noreturn, format(printf, 2, 3)));

/* Dumps all registers in a trap frame (screen + serial). */
void dump_registers(registers_t *r);
#endif

#endif
