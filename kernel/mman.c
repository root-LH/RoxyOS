#include "include/mman.h"
#include "include/vm.h"
#include "include/memory.h"
#include "include/file.h"
#include "include/vfs.h"

/*
 * mmap and its relatives: what the caller may ask for, turned into
 * operations on the address space (vm.h).
 */

#define PROT_ALL (PROT_READ | PROT_WRITE | PROT_EXEC)

static int user_range(const user_layout_t *layout, uaddr_t start, size_t len)
{
    uaddr_t end = start + len;

    return end > start && start >= USER_SPACE_START && end <= layout->end;
}

/* Programs from before PT_GNU_STACK take readable memory to be executable. */
static uint32_t implied(pte_t *pd, uint32_t prot)
{
    return (prot & PROT_READ) && vm_of(pd)->read_implies_exec ? prot | PROT_EXEC : prot;
}

/*
 * The object of a file mapping: *obj (used once more), or an error.
 * *flags gets VMA_NOWRITE for a shared mapping of a file that is only
 * open for reading.
 */
static int file_mapping(process_t *proc, int fd, uint32_t prot, uint32_t *flags, vm_object_t **obj)
{
    file_t *file = fd_get(proc, fd);

    if (!file)
        return -EBADF;

    if ((file->flags & O_ACCMODE) == O_WRONLY)
        return -EACCES;

    if (file->type != FILE_INODE || !pagecache_handles(file->inode))
        return -ENODEV;

    if ((*flags & VMA_SHARED) && (file->flags & O_ACCMODE) != O_RDWR)
    {
        if (prot & PROT_WRITE)
            return -EACCES;

        *flags |= VMA_NOWRITE;
    }

    *obj = object_for_inode(file->inode, file->path);

    return *obj ? 0 : -ENOMEM;
}

long process_mmap(process_t *proc, uaddr_t addr, size_t len, uint32_t prot,
                  uint32_t flags, int fd, uint32_t pgoff)
{
    pte_t *pd = proc->page_directory;
    const user_layout_t *layout = vmm_layout(pd);
    uint32_t type = flags & MAP_TYPE;

    if (len == 0 || (prot & ~PROT_ALL) || (type != MAP_SHARED && type != MAP_PRIVATE))
        return -EINVAL;

    len = PAGE_ALIGN_UP(len);

    if (len == 0)
        return -ENOMEM;     /* rounded past the top */

    uint32_t vma_flags = type == MAP_SHARED ? VMA_SHARED : 0;
    vm_object_t *obj = 0;
    int err = 0;

    if (!(flags & MAP_ANONYMOUS))
    {
        if (pgoff > 0xFFFFFu)
            return -EINVAL;     /* offsets past 4 GB */

        err = file_mapping(proc, fd, prot, &vma_flags, &obj);
    }
    else
    {
        pgoff = 0;

        if (type == MAP_SHARED && !(obj = object_anonymous()))
            err = -ENOMEM;
    }

    if (err != 0)
        return err;

    /*
     * Memory is only taken when it is touched, but a request that cannot
     * be met at all fails now, where the program can handle it.
     */
    err = -ENOMEM;

    int own_memory = (flags & MAP_ANONYMOUS) || (type == MAP_PRIVATE && (prot & PROT_WRITE));

    if (own_memory && prot != PROT_NONE && !(flags & MAP_NORESERVE) &&
        len / PAGE_SIZE > pmm_available_frame_count())
        goto fail;

    uaddr_t start;

    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
    {
        err = -EINVAL;

        if ((addr & (PAGE_SIZE - 1)) || !user_range(layout, addr, len))
            goto fail;

        err = -EEXIST;

        if ((flags & MAP_FIXED_NOREPLACE) && vm_find_free(pd, addr, addr + len, len) != addr)
            goto fail;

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
            vm_find_free(pd, addr, addr + len, len) == addr)
            start = addr;
        else
            start = vm_find_free(pd, layout->mmap_base, layout->mmap_end, len);

        if (!start)
            goto fail;
    }

    if ((err = vm_map(pd, start, len, implied(pd, prot), vma_flags, obj, pgoff)) == 0)
        return (long)start;

fail:
    if (obj)
        object_put(obj);

    return err;
}

/* The page range of a call on existing memory: its rounded length, 0, or -errno. */
static long page_range(process_t *proc, uaddr_t addr, size_t len, int outside)
{
    if (addr & (PAGE_SIZE - 1))
        return -EINVAL;

    if (len == 0)
        return 0;

    len = PAGE_ALIGN_UP(len);

    return len && user_range(vmm_layout(proc->page_directory), addr, len) ? (long)len : outside;
}

long process_mprotect(process_t *proc, uaddr_t addr, size_t len, uint32_t prot)
{
    pte_t *pd = proc->page_directory;

    if (prot & ~PROT_ALL)
        return -EINVAL;

    long size = page_range(proc, addr, len, -ENOMEM);

    /* A long may be negative for more than 2GB of an i386 program's memory. */
    if (size == 0 || (size < 0 && size >= -4095))
        return size;

    return vm_protect(pd, addr, (size_t)size, implied(pd, prot));
}

long process_munmap(process_t *proc, uaddr_t addr, size_t len)
{
    long size = len ? page_range(proc, addr, len, -EINVAL) : -EINVAL;

    if (size < 0 && size >= -4095)
        return size;

    return vm_unmap(proc->page_directory, addr, (size_t)size);
}

long process_madvise(process_t *proc, uaddr_t addr, size_t len, int advice)
{
    long size = page_range(proc, addr, len, -ENOMEM);

    if (size == 0 || (size < 0 && size >= -4095))
        return size;

    switch (advice)
    {
        case MADV_DONTNEED:
            return vm_discard(proc->page_directory, addr, (size_t)size);

        /* Hints about future use: nothing to do for them. */
        case MADV_NORMAL:
        case MADV_RANDOM:
        case MADV_SEQUENTIAL:
        case MADV_WILLNEED:
        case MADV_HUGEPAGE:
        case MADV_NOHUGEPAGE:
        case MADV_DONTDUMP:
        case MADV_DODUMP:
            return 0;

        /* MADV_FREE too: callers fall back to MADV_DONTNEED. */
        default:
            return -EINVAL;
    }
}

long process_mremap(process_t *proc, uaddr_t addr, size_t old_len, size_t new_len, int flags)
{
    pte_t *pd = proc->page_directory;
    const user_layout_t *layout = vmm_layout(pd);

    old_len = PAGE_ALIGN_UP(old_len);
    new_len = PAGE_ALIGN_UP(new_len);

    if ((addr & (PAGE_SIZE - 1)) || !old_len || !new_len || (flags & ~MREMAP_MAYMOVE))
        return -EINVAL;

    if (!user_range(layout, addr, old_len))
        return -EFAULT;

    if (new_len <= old_len)
    {
        int err = new_len < old_len ? vm_unmap(pd, addr + new_len, old_len - new_len) : 0;

        return err ? err : (long)addr;
    }

    size_t more = new_len - old_len;

    if (more / PAGE_SIZE > pmm_available_frame_count())
        return -ENOMEM;

    uaddr_t to = addr;

    if (!user_range(layout, addr, new_len) ||
        vm_find_free(pd, addr + old_len, addr + new_len, more) != addr + old_len)
    {
        if (!(flags & MREMAP_MAYMOVE) ||
            !(to = vm_find_free(pd, layout->mmap_base, layout->mmap_end, new_len)))
            return -ENOMEM;
    }

    int err = vm_extend(pd, addr, old_len, to, new_len);

    return err ? err : (long)to;
}

long process_msync(process_t *proc, uaddr_t addr, size_t len, int flags)
{
    if ((flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) || (flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC))
        return -EINVAL;

    long size = page_range(proc, addr, len, -ENOMEM);

    if (size == 0 || (size < 0 && size >= -4095))
        return size;

    /* MS_ASYNC: the flusher thread writes it soon anyway. */
    return vm_sync(proc->page_directory, addr, (size_t)size, flags & MS_SYNC);
}
