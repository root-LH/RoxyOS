#include "../../include/random.h"
#include "../../include/irq.h"
#include "../../include/idt.h"
#include "../../include/pic.h"
#include "../../include/pit.h"
#include "../../include/cpu.h"
#include "../../include/ktimer.h"
#include "../../include/scheduler.h"
#include "../../include/process.h"

typedef struct
{
    irq_handler_fn fn;
    void *ctx;
} irq_slot_t;

static irq_slot_t handlers[16][IRQ_MAX_HANDLERS];
static uint32_t counts[16];

int irq_register(uint8_t irq, irq_handler_fn handler, void *ctx)
{
    if (irq == 0 || irq >= 16 || irq == 2 || !handler)
        return -1;

    uint32_t flags = irq_save();

    for (int i = 0; i < IRQ_MAX_HANDLERS; i++)
    {
        if (handlers[irq][i].fn)
            continue;

        handlers[irq][i].ctx = ctx;
        handlers[irq][i].fn = handler;
        pic_unmask(irq);

        irq_restore(flags);
        return 0;
    }

    irq_restore(flags);
    return -1;
}

uint32_t irq_count(uint8_t irq)
{
    return irq < 16 ? counts[irq] : 0;
}

registers_t *irq_handler(registers_t *r)
{
    process_t *current_proc = process_current();
    registers_t *next_frame = r;
    uint8_t irq = (uint8_t)(r->int_no - 32);

    if (current_proc)
        current_proc->trapframe = r;

    if (pic_is_spurious(irq))
    {
        /* No EOI for the line itself; a spurious IRQ15 came through the cascade. */
        if (irq == 15)
            pic_eoi(2);

        return r;
    }

    counts[irq]++;

    if (irq == 0)
    {
        pit_tick();

        ktimer_run(timer_ticks);
        scheduler_wakeup();
        process_check_itimers(timer_ticks);
        scheduler_tick();
    }
    else
    {
        random_add(irq);    /* the TSC at device interrupts */

        for (int i = 0; i < IRQ_MAX_HANDLERS; i++)
        {
            if (handlers[irq][i].fn)
                handlers[irq][i].fn(handlers[irq][i].ctx);
        }
    }

    if (scheduler_need_resched())
    {
        next_frame = process_reschedule_from_trap(r);

        scheduler_clear_resched();
    }

    pic_eoi(irq);

    return next_frame;
}

extern void irq0();
extern void irq1();
extern void irq2();
extern void irq3();
extern void irq4();
extern void irq5();
extern void irq6();
extern void irq7();
extern void irq8();
extern void irq9();
extern void irq10();
extern void irq11();
extern void irq12();
extern void irq13();
extern void irq14();
extern void irq15();

void irq_install(void)
{
    idt_set_gate(32, (uintptr_t)irq0,  0x08, 0x8E);
    idt_set_gate(33, (uintptr_t)irq1,  0x08, 0x8E);
    idt_set_gate(34, (uintptr_t)irq2,  0x08, 0x8E);
    idt_set_gate(35, (uintptr_t)irq3,  0x08, 0x8E);
    idt_set_gate(36, (uintptr_t)irq4,  0x08, 0x8E);
    idt_set_gate(37, (uintptr_t)irq5,  0x08, 0x8E);
    idt_set_gate(38, (uintptr_t)irq6,  0x08, 0x8E);
    idt_set_gate(39, (uintptr_t)irq7,  0x08, 0x8E);
    idt_set_gate(40, (uintptr_t)irq8,  0x08, 0x8E);
    idt_set_gate(41, (uintptr_t)irq9,  0x08, 0x8E);
    idt_set_gate(42, (uintptr_t)irq10, 0x08, 0x8E);
    idt_set_gate(43, (uintptr_t)irq11, 0x08, 0x8E);
    idt_set_gate(44, (uintptr_t)irq12, 0x08, 0x8E);
    idt_set_gate(45, (uintptr_t)irq13, 0x08, 0x8E);
    idt_set_gate(46, (uintptr_t)irq14, 0x08, 0x8E);
    idt_set_gate(47, (uintptr_t)irq15, 0x08, 0x8E);
}
