#include "include/pagecache.h"
#include "include/printk.h"
#include "include/vga.h"
#include "include/idt.h"
#include "include/irq.h"
#include "include/pic.h"
#include "include/pit.h"
#include "include/timer.h"
#include "include/keyboard.h"
#include "include/tty.h"
#include "include/random.h"
#include "include/shell.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/vfs.h"
#include "include/ata.h"
#include "include/gdt.h"
#include "include/tss.h"
#include "include/syscall.h"
#include "include/file.h"
#include "include/process.h"
#include "include/scheduler.h"
#include "include/idle.h"
#include "include/paging.h"
#include "include/serial.h"
#include "include/rtc.h"
#include "include/pci.h"
#include "include/acpi.h"
#include "include/net/net.h"
#include "include/e1000.h"
#include "include/virtio_net.h"

extern uint8_t stack_top;

void kernel_main(void)
{
    vga_clear();

    /* Serial log (COM1) first, so everything after this is captured */
    if (serial_init() == 0)
        klog("\n[boot] RoxyOS serial log on COM1\n");

#ifdef __x86_64__
    klog("[boot] x86-64 kernel (long mode)\n");
#endif

    /* CPU */
    gdt_init();
    idt_init();
    irq_install();
    fpu_init();
#ifdef __x86_64__
    syscall_init();
#endif

    /* Memory Manager */
    pmm_init();
    paging_init();
    heap_init();

    /* Interrupt Controller */
    pic_remap();
    pit_init(PIT_HZ);

    /* Drivers */
    tty_init();
    keyboard_init();
    rtc_init();
    random_init();     /* seeds from the TSC and the RTC */
    pci_init();
    acpi_init();
    ata_init();

    /* Kernel Subsystem */
    file_init();
    vfs_init();

    /* TSS (x86-64: gdt_init loaded it already, so the IST stacks work from the first exception) */
#ifndef __x86_64__
    tss_init();
    gdt_install_tss();
    tss_flush();
#endif
    tss_set_kernel_stack((uintptr_t)&stack_top);

    scheduler_init();

    pagecache_init();

    /* Network: loopback + the netd thread (needs the scheduler) */
    net_init();

    /* NICs in PCI order, so eth0 is the first card on the bus whatever its kind. */
    for (int i = 0; i < pci_device_count(); i++)
    {
        const pci_device_t *pci = pci_get_device(i);

        if (!e1000_attach(pci))
            virtio_net_attach(pci);
    }

    net_setup_interfaces();

    klog("[boot] init done, starting scheduler\n");

    process_t *idle = process_create_kernel(idle_task);

    process_t *shell = process_create_kernel(shell_task);

    process_set_name(idle, "idle");
    process_set_name(shell, "shell");

    scheduler_set_idle(idle);
    scheduler_add(idle);
    scheduler_add(shell);

    process_start(shell);
}
