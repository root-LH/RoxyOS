#include "include/mman.h"
#include "include/paging.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/printk.h"

/*
 * Anonymous memory for mmap2/munmap. There is no list of mappings: the
 * page tables are the record, which is enough while every mapping is
 * private, zero-filled and mapped up front (fork copies the pages like
 * any others, exec drops the whole address space).
 */

static int user_range(uint32_t start, uint32_t len)
{
    uint32_t end = start + len;

    return end > start && start >= USER_SPACE_START && end <= USER_STACK_BOTTOM;
}

/* Maps zeroed, writable pages over [start, start + len). On failure none stay mapped. */
static int map_zeroed(uint32_t *pd, uint32_t start, uint32_t len)
{
    for (uint32_t off = 0; off < len; off += PAGE_SIZE)
    {
        uint32_t frame = (uint32_t)pmm_alloc_frame();

        if (frame)
        {
            memset((void *)P2V(frame), 0, PAGE_SIZE);

            if (vmm_map(pd, start + off, frame, PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) == 0)
                continue;

            pmm_free_frame((void *)frame);
        }

        vmm_unmap_range(pd, start, off);
        return -ENOMEM;
    }

    return 0;
}

int32_t process_mmap(process_t *proc, uint32_t addr, uint32_t len, uint32_t prot,
                     uint32_t flags, int fd, uint32_t pgoff)
{
    uint32_t *pd = proc->page_directory;

    (void)prot;     /* not enforced: every page is readable and writable */
    (void)pgoff;

    if (len == 0)
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (len == 0)
        return -ENOMEM;     /* rounded past 4 GB */

    if ((flags & (MAP_SHARED | MAP_PRIVATE)) != MAP_PRIVATE)
    {
        klog("[mmap] pid %u: only MAP_PRIVATE is supported (flags 0x%x)\n", proc->pid, flags);
        return -EINVAL;
    }

    if (!(flags & MAP_ANONYMOUS))
    {
        klog("[mmap] pid %u: file mapping of fd %d is not supported\n", proc->pid, fd);
        return -ENODEV;
    }

    if (len / PAGE_SIZE > pmm_free_frame_count())
        return -ENOMEM;

    uint32_t start;

    if (flags & MAP_FIXED)
    {
        if ((addr & (PAGE_SIZE - 1)) || !user_range(addr, len))
            return -EINVAL;

        /* Whatever was there goes, as on Linux. */
        vmm_unmap_range(pd, addr, len);
        start = addr;
    }
    else
    {
        addr &= ~(PAGE_SIZE - 1);

        /* A hint is taken if the place is in the mmap area and free. */
        if (addr >= USER_MMAP_BASE && addr <= USER_MMAP_END && USER_MMAP_END - addr >= len &&
            vmm_find_free(pd, addr, addr + len, len) == addr)
            start = addr;
        else
            start = vmm_find_free(pd, USER_MMAP_BASE, USER_MMAP_END, len);

        if (!start)
            return -ENOMEM;
    }

    int err = map_zeroed(pd, start, len);

    return err ? err : (int32_t)start;
}

int32_t process_munmap(process_t *proc, uint32_t addr, uint32_t len)
{
    if ((addr & (PAGE_SIZE - 1)) || len == 0)
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (!user_range(addr, len))
        return -EINVAL;

    vmm_unmap_range(proc->page_directory, addr, len);

    return 0;
}
