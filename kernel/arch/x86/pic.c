#include "../../include/io.h"
#include "../../include/pic.h"

#define PIC1        0x20
#define PIC2        0xA0

#define PIC1_COMMAND PIC1
#define PIC1_DATA    (PIC1 + 1)

#define PIC2_COMMAND PIC2
#define PIC2_DATA    (PIC2 + 1)

#define ICW1_INIT    0x10
#define ICW1_ICW4    0x01
#define ICW4_8086    0x01

void pic_remap(void)
{
    uint8_t a1 = inb(PIC1_DATA);
    uint8_t a2 = inb(PIC2_DATA);

    outb(PIC1_COMMAND, ICW1_INIT | ICW1_ICW4);
    outb(PIC2_COMMAND, ICW1_INIT | ICW1_ICW4);

    outb(PIC1_DATA, 0x20);
    outb(PIC2_DATA, 0x28);

    outb(PIC1_DATA, 0x04);
    outb(PIC2_DATA, 0x02);

    outb(PIC1_DATA, ICW4_8086);
    outb(PIC2_DATA, ICW4_8086);

    outb(PIC1_DATA, a1);
    outb(PIC2_DATA, a2);
}
#define PIC_EOI      0x20
#define OCW3_READ_ISR 0x0B

void pic_unmask(uint8_t irq)
{
    if (irq < 8)
    {
        outb(PIC1_DATA, inb(PIC1_DATA) & ~(1 << irq));
        return;
    }

    outb(PIC2_DATA, inb(PIC2_DATA) & ~(1 << (irq - 8)));
    outb(PIC1_DATA, inb(PIC1_DATA) & ~(1 << 2));
}

void pic_mask(uint8_t irq)
{
    if (irq < 8)
        outb(PIC1_DATA, inb(PIC1_DATA) | (1 << irq));
    else
        outb(PIC2_DATA, inb(PIC2_DATA) | (1 << (irq - 8)));
}

void pic_eoi(uint8_t irq)
{
    if (irq >= 8)
        outb(PIC2_COMMAND, PIC_EOI);

    outb(PIC1_COMMAND, PIC_EOI);
}

int pic_is_spurious(uint8_t irq)
{
    if (irq == 7)
    {
        outb(PIC1_COMMAND, OCW3_READ_ISR);
        return !(inb(PIC1_COMMAND) & 0x80);
    }

    if (irq == 15)
    {
        outb(PIC2_COMMAND, OCW3_READ_ISR);
        return !(inb(PIC2_COMMAND) & 0x80);
    }

    return 0;
}
