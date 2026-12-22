#include "../../../include/idt.h"
#include "../../../include/isr.h"
#include "../../../include/tss.h"
#include "../../../include/vga.h"

/* The 32 exception stubs, in vector order (isr.asm). */
extern const uintptr_t isr_stub_table[32];

/* System call (int 0x80): kernel threads yield and exit through it, ia32 programs call it. */
extern void isr128(void);

static struct idt_entry idt[256] __attribute__((aligned(16)));
static struct idt_ptr idtr;

void idt_set_gate(uint8_t num, uintptr_t base, uint16_t sel, uint8_t flags)
{
    idt[num].offset_low  = base & 0xFFFF;
    idt[num].selector    = sel;
    idt[num].ist         = 0;
    idt[num].type_attr   = flags;
    idt[num].offset_mid  = (base >> 16) & 0xFFFF;
    idt[num].offset_high = (uint32_t)(base >> 32);
    idt[num].reserved    = 0;
}

static void idt_set_ist(uint8_t num, uint8_t ist)
{
    idt[num].ist = ist;
}

void idt_init(void)
{
    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uintptr_t)&idt;

    for (int i = 0; i < 32; i++)
        idt_set_gate((uint8_t)i, isr_stub_table[i], KERNEL_CS, IDT_KERNEL_GATE);

    /* Their own stacks (tss.c), whatever state the current stack is in. */
    idt_set_ist(2, IST_NMI);
    idt_set_ist(8, IST_DOUBLE_FAULT);
    idt_set_ist(18, IST_MACHINE_CHECK);

    idt_set_gate(128, (uintptr_t)isr128, KERNEL_CS, IDT_USER_GATE);

    __asm__ volatile("lidt %0" : : "m"(idtr));

    vga_puts("IDT Loaded\n");
}
