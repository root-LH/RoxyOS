#ifndef IO_H
#define IO_H

#include "types.h"

/* x86 port I/O (the same instructions on i386 and x86-64). */

static inline void outb(uint16_t port, uint8_t value)
{
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outw(uint16_t port, uint16_t value)
{
    asm volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t value;
    asm volatile("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outl(uint16_t port, uint32_t value)
{
    asm volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t value;
    asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/*
 * count 16-bit words from / to one port with a single instruction. Under
 * KVM each port instruction leaves the virtual machine, so a disk sector
 * read word by word costs 256 exits instead of one.
 */
static inline void insw(uint16_t port, void *buf, size_t count)
{
    asm volatile("cld; rep insw" : "+D"(buf), "+c"(count) : "d"(port) : "memory", "cc");
}

static inline void outsw(uint16_t port, const void *buf, size_t count)
{
    asm volatile("cld; rep outsw" : "+S"(buf), "+c"(count) : "d"(port) : "memory", "cc");
}

#endif
