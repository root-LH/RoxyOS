#include <stdarg.h>
#include "../include/panic.h"
#include "../include/printk.h"
#include "../include/vga.h"

static uintptr_t read_cr2(void)
{
    uintptr_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

static uintptr_t read_cr3(void)
{
    uintptr_t v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

#ifdef __x86_64__

void dump_registers(registers_t *r)
{
    kprintf("RAX=%016lx RBX=%016lx RCX=%016lx\n", r->rax, r->rbx, r->rcx);
    kprintf("RDX=%016lx RSI=%016lx RDI=%016lx\n", r->rdx, r->rsi, r->rdi);
    kprintf("RBP=%016lx RSP=%016lx R8 =%016lx\n", r->rbp, r->rsp, r->r8);
    kprintf("R9 =%016lx R10=%016lx R11=%016lx\n", r->r9, r->r10, r->r11);
    kprintf("R12=%016lx R13=%016lx R14=%016lx\n", r->r12, r->r13, r->r14);
    kprintf("R15=%016lx RIP=%016lx RFLAGS=%08lx\n", r->r15, r->rip, r->rflags);
    kprintf("CS=%04lx SS=%04lx DS=%04lx ES=%04lx FS=%04lx GS=%04lx\n",
            r->cs, r->ss, r->ds, r->es, r->fs, r->gs);
    kprintf("INT=%lu ERR=%08lx CR2=%016lx CR3=%016lx\n",
            r->int_no, r->err_code, read_cr2(), read_cr3());
}

#else

void dump_registers(registers_t *r)
{
    kprintf("EAX=%08x EBX=%08x ECX=%08x EDX=%08x\n",
            r->eax, r->ebx, r->ecx, r->edx);
    kprintf("ESI=%08x EDI=%08x EBP=%08x ESP=%08x\n",
            r->esi, r->edi, r->ebp, r->esp);
    kprintf("EIP=%08x CS=%04x EFLAGS=%08x\n",
            r->eip, r->cs, r->eflags);
    kprintf("DS=%04x ES=%04x FS=%04x GS=%04x\n",
            r->ds, r->es, r->fs, r->gs);

    /* useresp/ss are only pushed by the CPU on a privilege change */
    if ((r->cs & 3) == 3)
        kprintf("USER ESP=%08x SS=%04x\n", r->useresp, r->ss);

    kprintf("INT=%u ERR=%08x CR2=%08x CR3=%08x\n",
            r->int_no, r->err_code, read_cr2(), read_cr3());
}

#endif

static void panic_header(void)
{
    asm volatile("cli");

    vga_set_color(VGA_COLOR_WHITE, VGA_COLOR_RED);
    kprintf("\n========== KERNEL PANIC ==========\n");
}

static void __attribute__((noreturn)) halt_forever(void)
{
    kprintf("System halted.\n");

    while (1)
    {
        asm volatile("cli");
        asm volatile("hlt");
    }
}

void panic(const char *fmt, ...)
{
    panic_header();

    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);

    kprintf("\n(called from %p)\n", __builtin_return_address(0));

    halt_forever();
}

void panic_regs(registers_t *r, const char *fmt, ...)
{
    panic_header();

    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);

    kprintf("\n\n");
    dump_registers(r);

    halt_forever();
}
