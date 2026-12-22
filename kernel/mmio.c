#include "include/mmio.h"
#include "include/paging.h"
#include "include/cpu.h"
#include "include/printk.h"

static uintptr_t window_next = MMIO_WINDOW_START;

/* Device and firmware addresses are below 4GB (32-bit PCI BARs, ACPI tables). */
static uintptr_t map_range(uint32_t phys, uint32_t len, pte_t flags)
{
    if (len == 0 || phys + len < phys)
        return 0;

    uint32_t first = phys & ~0xFFFu;
    uint32_t last = phys + len - 1;
    uint32_t pages = ((last & ~0xFFFu) - first) / 4096 + 1;

    uint32_t irq_flags = irq_save();

    if (pages > (MMIO_WINDOW_START + MMIO_WINDOW_SIZE - window_next) / 4096)
    {
        irq_restore(irq_flags);
        klog("[mmio] window full, cannot map %p (+%u)\n", (void *)(uintptr_t)phys, len);
        return 0;
    }

    uintptr_t virt = window_next;
    window_next += pages * 4096;

    irq_restore(irq_flags);

    for (uint32_t i = 0; i < pages; i++)
        map_page(virt + i * 4096, first + i * 4096, flags);

    return virt + (phys - first);
}

volatile void *ioremap(uint32_t phys, uint32_t len)
{
    return (volatile void *)map_range(phys, len,
                                      PAGE_PRESENT | PAGE_WRITABLE | PAGE_PCD | PAGE_PWT | PAGE_NX);
}

const void *ioremap_ro(uint32_t phys, uint32_t len)
{
    return (const void *)map_range(phys, len, PAGE_PRESENT | PAGE_NX);
}

uint32_t mmio_window_used(void)
{
    return (uint32_t)(window_next - MMIO_WINDOW_START);
}
