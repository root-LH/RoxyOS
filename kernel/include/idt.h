#ifndef IDT_H
#define IDT_H

#include "types.h"

#ifdef __x86_64__

/* 16 bytes: a 64-bit handler address and an optional interrupt stack (IST). */
struct idt_entry
{
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;           /* 0 = stay on the current stack, 1~7 = tss.ist[n - 1] */
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

#else

struct idt_entry
{
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  zero;
    uint8_t  type_attr;
    uint16_t offset_high;
} __attribute__((packed));

#endif

struct idt_ptr
{
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed));

/* Gate types: interrupt gate (IF cleared on entry), ring 0 or callable from ring 3. */
#define IDT_KERNEL_GATE 0x8E
#define IDT_USER_GATE   0xEE

void idt_init(void);
void idt_set_gate(
    uint8_t num,
    uintptr_t base,
    uint16_t sel,
    uint8_t flags);

#endif
