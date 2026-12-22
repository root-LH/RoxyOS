#ifndef MMIO_H
#define MMIO_H

#include "types.h"

/*
 * Physical addresses outside the kernel's physical map (device BARs,
 * firmware tables above 128MB) are mapped into the MMIO window, a range
 * of the shared kernel half. Mappings are permanent: drivers map their
 * registers once at init.
 */
#ifdef __x86_64__
#define MMIO_WINDOW_START 0xFFFFC80000000000UL  /* root entry 400 */
#else
#define MMIO_WINDOW_START 0xF0000000
#endif
#define MMIO_WINDOW_SIZE  (64 * 1024 * 1024)

/* Device registers: uncached, writable. Returns a kernel pointer to phys, or 0. */
volatile void *ioremap(uint32_t phys, uint32_t len);

/* Read-only, cached (firmware tables). Returns a kernel pointer to phys, or 0. */
const void *ioremap_ro(uint32_t phys, uint32_t len);

/* Bytes of the window in use. */
uint32_t mmio_window_used(void);

static inline uint32_t mmio_read32(volatile void *base, uint32_t offset)
{
    return *(volatile uint32_t *)((volatile uint8_t *)base + offset);
}

static inline void mmio_write32(volatile void *base, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)((volatile uint8_t *)base + offset) = value;
}

static inline uint16_t mmio_read16(volatile void *base, uint32_t offset)
{
    return *(volatile uint16_t *)((volatile uint8_t *)base + offset);
}

static inline void mmio_write16(volatile void *base, uint32_t offset, uint16_t value)
{
    *(volatile uint16_t *)((volatile uint8_t *)base + offset) = value;
}

#endif
