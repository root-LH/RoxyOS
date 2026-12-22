#include "include/mman.h"
#include "include/paging.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/printk.h"
#include "include/file.h"
#include "include/vfs.h"

/*
 * mmap2/munmap/mprotect. There is no list of mappings: the page tables
 * are the record, which is enough while every mapping is private and
 * filled up front: zeros, or a copy of the file's bytes (fork copies the
 * pages like any others, exec drops the whole address space).
 *
 * Protection maps to the page bits: PROT_WRITE -> writable, PROT_NONE ->
 * present but not user-accessible (so the range stays taken and faults).
 * Without NX, PROT_READ and PROT_EXEC mean the same.
 */

static int user_range(const user_layout_t *layout, uaddr_t start, size_t len)
{
    uaddr_t end = start + len;

    return end > start && start >= USER_SPACE_START && end <= layout->stack_bottom;
}

static uint32_t prot_flags(uint32_t prot)
{
    if (prot == PROT_NONE)
        return PAGE_PRESENT;

    return PAGE_PRESENT | PAGE_USER | (prot & PROT_WRITE ? PAGE_WRITABLE : 0);
}

/*
 * Maps fresh pages over [start, start + len): zeros, then (inode != 0)
 * the file's bytes from offset on; past its end stays zero. On failure
 * none stay mapped.
 */
static int map_pages(pte_t *pd, uaddr_t start, size_t len, uint32_t flags,
                     inode_t *inode, uint32_t offset)
{
    for (size_t off = 0; off < len; off += PAGE_SIZE)
    {
        phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

        if (frame)
        {
            memset((void *)P2V(frame), 0, PAGE_SIZE);

            if (inode && offset + off < inode->size &&
                inode->fs->ops->read(inode, offset + off, (void *)P2V(frame), PAGE_SIZE) < 0)
            {
                pmm_free_frame((void *)frame);
                vmm_unmap_range(pd, start, off);
                return -EIO;
            }

            if (vmm_map(pd, start + off, frame, flags) == 0)
                continue;

            pmm_free_frame((void *)frame);
        }

        vmm_unmap_range(pd, start, off);
        return -ENOMEM;
    }

    return 0;
}

long process_mmap(process_t *proc, uaddr_t addr, size_t len, uint32_t prot,
                  uint32_t flags, int fd, uint32_t pgoff)
{
    pte_t *pd = proc->page_directory;
    const user_layout_t *layout = vmm_layout(pd);
    inode_t *inode = 0;

    if (len == 0 || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)))
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (len == 0)
        return -ENOMEM;     /* rounded past the top */

    uint32_t type = flags & (MAP_SHARED | MAP_PRIVATE);

    if (type != MAP_SHARED && type != MAP_PRIVATE)
        return -EINVAL;

    /*
     * Shared and writable would need writes to reach the file (or the
     * other process): not possible with copied pages. Shared read-only is
     * a copy too, and only misses later changes to the file.
     */
    if (type == MAP_SHARED && (prot & PROT_WRITE))
    {
        klog("[mmap] pid %u: MAP_SHARED with PROT_WRITE is not supported\n", proc->pid);
        return -EINVAL;
    }

    if (!(flags & MAP_ANONYMOUS))
    {
        file_t *file = fd_get(proc, fd);

        if (!file)
            return -EBADF;

        if ((file->flags & O_ACCMODE) == O_WRONLY)
            return -EACCES;

        if (file->type != FILE_INODE || file->inode->type != INODE_FILE)
            return -ENODEV;

        if (pgoff > 0xFFFFFu)
            return -EINVAL;     /* offsets past 4 GB */

        inode = file->inode;
    }

    if (len / PAGE_SIZE > pmm_free_frame_count())
        return -ENOMEM;

    uaddr_t start;

    if (flags & MAP_FIXED)
    {
        if ((addr & (PAGE_SIZE - 1)) || !user_range(layout, addr, len))
            return -EINVAL;

        /* Whatever was there goes, as on Linux. */
        vmm_unmap_range(pd, addr, len);
        start = addr;
    }
    else
    {
        addr &= ~(uaddr_t)(PAGE_SIZE - 1);

        /*
         * A hint is taken if the place is free, anywhere below the mmap
         * area's end (ld.so asks for a program's fixed address this way).
         */
        if (addr >= USER_SPACE_START && addr <= layout->mmap_end && layout->mmap_end - addr >= len &&
            vmm_find_free(pd, addr, addr + len, len) == addr)
            start = addr;
        else
            start = vmm_find_free(pd, layout->mmap_base, layout->mmap_end, len);

        if (!start)
            return -ENOMEM;
    }

    int err = map_pages(pd, start, len, prot_flags(prot), inode, pgoff * PAGE_SIZE);

    return err ? err : (long)start;
}

long process_mprotect(process_t *proc, uaddr_t addr, size_t len, uint32_t prot)
{
    pte_t *pd = proc->page_directory;

    if ((addr & (PAGE_SIZE - 1)) || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)))
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (len == 0)
        return 0;

    if (!user_range(vmm_layout(pd), addr, len))
        return -ENOMEM;

    /* All or nothing: every page must be mapped. */
    for (size_t off = 0; off < len; off += PAGE_SIZE)
        if (!vmm_get_pte(pd, addr + off))
            return -ENOMEM;

    for (size_t off = 0; off < len; off += PAGE_SIZE)
    {
        pte_t pte = vmm_get_pte(pd, addr + off);

        vmm_map(pd, addr + off, PTE_ADDR(pte), prot_flags(prot));
    }

    return 0;
}

long process_munmap(process_t *proc, uaddr_t addr, size_t len)
{
    if ((addr & (PAGE_SIZE - 1)) || len == 0)
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (!user_range(vmm_layout(proc->page_directory), addr, len))
        return -EINVAL;

    vmm_unmap_range(proc->page_directory, addr, len);

    return 0;
}
