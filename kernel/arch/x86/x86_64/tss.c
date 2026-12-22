#include "../../../include/tss.h"
#include "../../../include/string.h"

tss_entry_t tss;

/*
 * Stacks the CPU always switches to for these exceptions (IDT gates with
 * an IST index), so they are handled even when the kernel stack is the
 * problem: a double fault after a stack overflow, an NMI or a machine
 * check arriving at any instruction.
 */
#define IST_STACK_SIZE 4096

static uint8_t ist_stacks[3][IST_STACK_SIZE] __attribute__((aligned(16)));

void tss_set_kernel_stack(uintptr_t stack)
{
    tss.rsp0 = stack;
}

void tss_init(void)
{
    memset(&tss, 0, sizeof(tss));

    tss.ist[IST_DOUBLE_FAULT - 1]  = (uintptr_t)(ist_stacks[0] + IST_STACK_SIZE);
    tss.ist[IST_NMI - 1]           = (uintptr_t)(ist_stacks[1] + IST_STACK_SIZE);
    tss.ist[IST_MACHINE_CHECK - 1] = (uintptr_t)(ist_stacks[2] + IST_STACK_SIZE);

    /* No I/O permission bitmap: ring 3 never gets port access. */
    tss.iomap_base = sizeof(tss);
}
