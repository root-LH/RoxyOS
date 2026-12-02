#ifndef PIC_H
#define PIC_H

#include "types.h"

void pic_remap(void);

/* Lets IRQ line irq (0~15) through; a slave line also opens the cascade (IRQ2). */
void pic_unmask(uint8_t irq);
void pic_mask(uint8_t irq);

/* End of interrupt for irq (both PICs for 8~15). */
void pic_eoi(uint8_t irq);

/*
 * IRQ7/IRQ15 can be spurious: the line dropped before the PIC delivered
 * it, and its in-service bit is not set. Returns 1 if so. A spurious
 * IRQ15 still needs an EOI on the master (the cascade was real).
 */
int pic_is_spurious(uint8_t irq);

#endif
