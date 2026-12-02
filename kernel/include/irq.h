#ifndef IRQ_H
#define IRQ_H

#include "types.h"
#include "isr.h"

typedef struct irq_switch_result
{
    uint32_t type;
    void *frame;
} irq_switch_result_t;

#define IRQ_RETURN_USER   0
#define IRQ_RETURN_KERNEL 1

/* Handlers that may share one line (PCI INTx). */
#define IRQ_MAX_HANDLERS 4

/*
 * Runs in interrupt context with interrupts disabled: must not sleep.
 * On a shared line every handler is called, so each one checks whether
 * its own device raised the interrupt.
 */
typedef void (*irq_handler_fn)(void *ctx);

void irq_install(void);
registers_t *irq_handler(registers_t *r);

/*
 * Adds handler for IRQ line irq (1~15; IRQ0 is the timer) and unmasks
 * the line. Returns 0, or -1 if irq is invalid or the line is full.
 */
int irq_register(uint8_t irq, irq_handler_fn handler, void *ctx);

/* Interrupts seen per line (spurious IRQ7/15 not counted). */
uint32_t irq_count(uint8_t irq);

#endif
