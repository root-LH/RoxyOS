#include "include/vm.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/panic.h"
#include "include/cpu.h"
#include "include/uapi/sysnum.h"

/* A fault had to sleep: look at everything again. */
#define RETRY 1

static mm_t *all_mm;
static int nosleep;

mm_t *vm_of(const pte_t *pd)
{
    if (!pd || pd == vmm_kernel_directory())
        return 0;

    return page_of(V2P(pd))->owner;
}

/* ---- The list of mappings (interrupts off) ---- */

static vma_t *find(mm_t *mm, uaddr_t addr)
{
    vma_t *vma = mm->vmas;

    while (vma && vma->end <= addr)
        vma = vma->next;

    return vma;
}

vma_t *vm_find(pte_t *pd, uaddr_t addr)
{
    mm_t *mm = vm_of(pd);

    return mm ? find(mm, addr) : 0;
}

/* Cuts the mapping around addr in two there. Returns 0 or -ENOMEM. */
static int split_at(mm_t *mm, uaddr_t addr)
{
    vma_t *vma = find(mm, addr);

    if (!vma || vma->start >= addr)
        return 0;

    vma_t *upper = kmalloc(sizeof(*upper));

    if (!upper)
        return -ENOMEM;

    *upper = *vma;
    upper->start = addr;
    upper->pgoff += (uint32_t)((addr - vma->start) / PAGE_SIZE);

    if (upper->obj)
        object_get(upper->obj);

    vma->end = addr;
    vma->next = upper;

    return 0;
}

static void free_vma(vma_t *vma)
{
    if (vma->obj)
        object_put(vma->obj);

    kfree(vma);
}

static int continues(const vma_t *a, const vma_t *b)
{
    return a->end == b->start && a->prot == b->prot && a->flags == b->flags && a->obj == b->obj &&
           (!a->obj || a->pgoff + (a->end - a->start) / PAGE_SIZE == b->pgoff);
}

/* Neighbours that have become alike are one mapping again. */
static void merge(mm_t *mm)
{
    for (vma_t *vma = mm->vmas; vma; )
    {
        vma_t *next = vma->next;

        if (next && continues(vma, next))
        {
            vma->end = next->end;
            vma->next = next->next;
            free_vma(next);
        }
        else
        {
            vma = next;
        }
    }
}

static int remove_range(mm_t *mm, uaddr_t start, uaddr_t end)
{
    if (split_at(mm, start) != 0 || split_at(mm, end) != 0)
        return -ENOMEM;

    vma_t **link = &mm->vmas;

    while (*link && (*link)->end <= start)
        link = &(*link)->next;

    if (*link && (*link)->start < end)
        vmm_unmap_range(mm->pd, start, end - start);

    while (*link && (*link)->start < end)
    {
        vma_t *gone = *link;

        *link = gone->next;
        free_vma(gone);
    }

    return 0;
}

/* Is every page of the range mapped? */
static int covered(mm_t *mm, uaddr_t start, uaddr_t end)
{
    for (vma_t *vma = find(mm, start); vma && vma->start <= start; vma = vma->next)
    {
        if (vma->end >= end)
            return 1;

        start = vma->end;
    }

    return 0;
}

int vm_map(pte_t *pd, uaddr_t start, size_t len, uint32_t prot, uint32_t flags,
           vm_object_t *obj, uint32_t pgoff)
{
    mm_t *mm = vm_of(pd);
    vma_t *vma = kmalloc(sizeof(*vma));

    if (!vma)
        return -ENOMEM;

    uint32_t irq = irq_save();

    if (remove_range(mm, start, start + len) != 0)
    {
        irq_restore(irq);
        kfree(vma);
        return -ENOMEM;
    }

    vma_t **link = &mm->vmas;

    while (*link && (*link)->start < start)
        link = &(*link)->next;

    *vma = (vma_t){ *link, start, start + len, prot, flags, obj, pgoff };
    *link = vma;
    merge(mm);
    irq_restore(irq);

    return 0;
}

int vm_unmap(pte_t *pd, uaddr_t start, size_t len)
{
    uint32_t irq = irq_save();
    int r = remove_range(vm_of(pd), start, start + len);

    irq_restore(irq);

    return r;
}

uaddr_t vm_find_free(pte_t *pd, uaddr_t lo, uaddr_t hi, size_t len)
{
    uaddr_t best = 0, at = lo;

    if (len == 0 || hi < lo)
        return 0;

    uint32_t irq = irq_save();

    /* Gap by gap from below; the last one that fits is the highest. */
    for (vma_t *vma = find(vm_of(pd), lo); at < hi; vma = vma->next)
    {
        uaddr_t end = vma && vma->start < hi ? vma->start : hi;

        if (end > at && end - at >= len)
            best = end - len;

        if (!vma)
            break;

        at = vma->end;
    }

    irq_restore(irq);

    return best;
}

size_t vm_page_count(pte_t *pd)
{
    size_t bytes = 0;
    uint32_t irq = irq_save();

    for (vma_t *vma = vm_find(pd, 0); vma; vma = vma->next)
        bytes += vma->end - vma->start;

    irq_restore(irq);

    return bytes / PAGE_SIZE;
}

/* ---- Pages (interrupts off) ---- */

static pte_t page_bits(const vma_t *vma)
{
    /* PROT_NONE: the frame stays, out of the program's reach. */
    if (vma->prot == PROT_NONE)
        return PAGE_PRESENT;

    return PAGE_PRESENT | PAGE_USER | (vma->prot & PROT_EXEC ? 0 : PAGE_NX);
}

static uint32_t object_index(const vma_t *vma, uaddr_t page)
{
    return vma->pgoff + (uint32_t)((page - vma->start) / PAGE_SIZE);
}

static int install(mm_t *mm, const vma_t *vma, uaddr_t page, phys_addr_t frame, int writable)
{
    pte_t bits = page_bits(vma) | (writable && (vma->prot & PROT_WRITE) ? PAGE_WRITABLE : 0);

    return vmm_map(mm->pd, page, frame, bits) == 0 ? 0 : -ENOMEM;
}

/* object_page(), unless it would have to sleep where nobody may. */
static int get_object_page(const vma_t *vma, uaddr_t page, page_t **out)
{
    uint32_t index = object_index(vma, page);

    if (nosleep && !object_lookup(vma->obj, index))
        return -EFAULT;

    int r = object_page(vma->obj, index, out);

    return r == 0 ? RETRY : r > 0 ? 0 : r;
}

/*
 * Gives a private mapping its own copy of page (a zeroed one if nothing
 * is there yet). Returns 0, RETRY or -errno.
 */
static int own_page(mm_t *mm, const vma_t *vma, uaddr_t page)
{
    pte_t pte = vmm_get_pte(mm->pd, page);
    page_t *from = 0;

    if (pte)
    {
        from = page_of(PTE_ADDR(pte));

        /* Nobody else uses it (any more). */
        if (from->refs == 1 && !(from->flags & PG_CACHED))
            return install(mm, vma, page, PTE_ADDR(pte), 1);
    }
    else if (vma->obj)
    {
        int r = get_object_page(vma, page, &from);

        if (r != 0)
            return r;
    }

    /* Held, so that making room for the copy does not take the original. */
    if (from)
        page_get(from);

    phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();
    int r = frame ? 0 : -ENOMEM;

    if (frame)
    {
        if (from)
            memcpy((void *)P2V(frame), page_data(from), PAGE_SIZE);
        else
            memset((void *)P2V(frame), 0, PAGE_SIZE);

        if ((r = install(mm, vma, page, frame, 1)) != 0)
            pmm_free_frame((void *)frame);
        else if (pte)
            pmm_free_frame((void *)PTE_ADDR(pte));      /* no longer mapped here */
    }

    if (from)
        pmm_free_frame((void *)page_phys(from));

    return r;
}

static int allowed(const vma_t *vma, uint32_t access)
{
    return access == PROT_READ ? vma->prot != PROT_NONE : (vma->prot & access) != 0;
}

static int fault_once(mm_t *mm, uaddr_t page, uint32_t access)
{
    vma_t *vma = find(mm, page);

    if (!vma || vma->start > page)
        return -EFAULT;

    if (!allowed(vma, access))
        return -EACCES;

    pte_t pte = vmm_get_pte(mm->pd, page);
    int write = access == PROT_WRITE;

    /* Another thread was faster, or the TLB is behind the page table. */
    if (pte && (!write || (pte & PAGE_WRITABLE)))
    {
        vmm_flush_page(mm->pd, page);
        return 0;
    }

    int shared = vma->flags & VMA_SHARED;

    if (!vma->obj || (write && !shared))
        return own_page(mm, vma, page);

    /* A shared page of a file is read-only while it is clean, to notice the first write. */
    if (pte)
    {
        object_mark_dirty(vma->obj, page_of(PTE_ADDR(pte)));
        return install(mm, vma, page, PTE_ADDR(pte), 1);
    }

    page_t *from;
    int r = get_object_page(vma, page, &from);

    if (r != 0)
        return r;

    page_get(from);

    if ((r = install(mm, vma, page, page_phys(from), shared && (write || !vma->obj->fs))) != 0)
        pmm_free_frame((void *)page_phys(from));
    else if (write)
        object_mark_dirty(vma->obj, from);

    return r;
}

int vm_fault(pte_t *pd, uaddr_t addr, uint32_t access)
{
    mm_t *mm = vm_of(pd);
    int r;

    if (!mm)
        return -EFAULT;

    uint32_t irq = irq_save();

    do
        r = fault_once(mm, addr & ~(uaddr_t)(PAGE_SIZE - 1), access);
    while (r == RETRY);

    irq_restore(irq);

    return r;
}

uint32_t vm_nosleep_begin(void)
{
    uint32_t irq = irq_save();

    nosleep++;

    return irq;
}

void vm_nosleep_end(uint32_t flags)
{
    nosleep--;
    irq_restore(flags);
}

int vm_poke(pte_t *pd, uaddr_t addr, const void *src, size_t len)
{
    mm_t *mm = vm_of(pd);
    const uint8_t *in = src;

    while (len > 0)
    {
        uaddr_t page = addr & ~(uaddr_t)(PAGE_SIZE - 1);
        size_t chunk = PAGE_SIZE - (addr - page);

        if (chunk > len)
            chunk = len;

        uint32_t irq = irq_save();
        int r;

        do
        {
            vma_t *vma = find(mm, page);

            r = !vma || vma->start > page ? -EFAULT : own_page(mm, vma, page);
        }
        while (r == RETRY);

        if (r == 0)
        {
            uint8_t *to = (uint8_t *)P2V(PTE_ADDR(vmm_get_pte(pd, page))) + (addr - page);

            if (in)
                memcpy(to, in, chunk);
            else
                memset(to, 0, chunk);
        }

        irq_restore(irq);

        if (r != 0)
            return r;

        addr += chunk;
        len -= chunk;

        if (in)
            in += chunk;
    }

    return 0;
}

int vm_protect(pte_t *pd, uaddr_t start, size_t len, uint32_t prot)
{
    mm_t *mm = vm_of(pd);
    uaddr_t end = start + len;
    int r = -ENOMEM;
    uint32_t irq = irq_save();

    if (!covered(mm, start, end))
        goto out;

    r = -EACCES;

    for (vma_t *vma = find(mm, start); vma && vma->start < end; vma = vma->next)
        if ((vma->flags & VMA_NOWRITE) && (prot & PROT_WRITE))
            goto out;

    r = -ENOMEM;

    if (split_at(mm, start) != 0 || split_at(mm, end) != 0)
        goto out;

    for (vma_t *vma = find(mm, start); vma && vma->start < end; vma = vma->next)
    {
        uaddr_t va = vma->start;
        pte_t *pte;

        vma->prot = prot;

        /* Writable again at the next write, when the page is looked at (own_page). */
        for (; (pte = vmm_next_page(pd, &va, vma->end)) != 0; va += PAGE_SIZE)
            *pte = PTE_ADDR(*pte) | page_bits(vma);
    }

    vmm_flush(pd);
    merge(mm);
    r = 0;

out:
    irq_restore(irq);

    return r;
}

int vm_extend(pte_t *pd, uaddr_t start, size_t len, uaddr_t to, size_t new_len)
{
    mm_t *mm = vm_of(pd);
    uint32_t irq = irq_save();
    vma_t *vma = find(mm, start);
    int r = -EFAULT;

    if (!vma || vma->start > start || vma->end < start + len)
        goto out;

    vma_t old = *vma;
    uint32_t pgoff = old.obj ? object_index(&old, start) : 0;
    size_t kept = to == start ? len : 0;    /* in place: only the new part is mapped */

    if (old.obj)
        object_get(old.obj);

    if ((r = vm_map(pd, to + kept, new_len - kept, old.prot, old.flags, old.obj,
                    pgoff + (old.obj ? (uint32_t)(kept / PAGE_SIZE) : 0))) != 0)
    {
        if (old.obj)
            object_put(old.obj);

        goto out;
    }

    if (to != start)
    {
        uaddr_t va = start;
        pte_t *pte;

        for (; r == 0 && (pte = vmm_next_page(pd, &va, start + len)) != 0; va += PAGE_SIZE)
        {
            if (vmm_map(pd, to + (va - start), PTE_ADDR(*pte), *pte & ~PTE_ADDR(*pte)) != 0)
                r = -ENOMEM;
            else
                page_get(page_of(PTE_ADDR(*pte)));
        }

        /* The old place goes, or the unfinished new one. */
        if (r == 0)
            r = remove_range(mm, start, start + len);
        else
            remove_range(mm, to, to + new_len);
    }

out:
    irq_restore(irq);

    return r;
}

int vm_discard(pte_t *pd, uaddr_t start, size_t len)
{
    uint32_t irq = irq_save();
    int ok = covered(vm_of(pd), start, start + len);

    if (ok)
        vmm_unmap_range(pd, start, len);

    irq_restore(irq);

    return ok ? 0 : -ENOMEM;
}

int vm_sync(pte_t *pd, uaddr_t start, size_t len, int write)
{
    uaddr_t end = start + len;
    int result = 0;

    while (start < end)
    {
        uint32_t irq = irq_save();
        vma_t *vma = vm_find(pd, start);
        inode_t *inode = 0;

        if (!vma || vma->start > start)
        {
            irq_restore(irq);
            return -ENOMEM;
        }

        start = vma->end;

        if (write && vma->obj && vma->obj->fs && (vma->flags & VMA_SHARED))
            inode = inode_dup(vma->obj->inode);

        irq_restore(irq);

        if (inode)
        {
            int r = pagecache_sync(inode);

            inode_put(inode);

            if (r != 0)
                result = r;
        }
    }

    return result;
}

/* ---- Address spaces ---- */

pte_t *vmm_create_address_space(int native)
{
    mm_t *mm = kmalloc(sizeof(*mm));
    pte_t *pd = mm ? vmm_create_root(native) : 0;

    if (!pd)
    {
        kfree(mm);
        return 0;
    }

    memset(mm, 0, sizeof(*mm));
    mm->pd = pd;

    uint32_t irq = irq_save();
    page_t *root = page_of(V2P(pd));

    root->owner = mm;
    root->flags |= PG_ROOT;
    mm->next = all_mm;
    all_mm = mm;
    irq_restore(irq);

    return pd;
}

/* The child's mapping *vma, and the parent's pages in it: both sides then copy them on a write. */
static int clone_vma(mm_t *to, mm_t *from, const vma_t *vma, vma_t ***tail)
{
    vma_t *copy = kmalloc(sizeof(*copy));

    if (!copy)
        return -ENOMEM;

    *copy = *vma;
    copy->next = 0;

    if (copy->obj)
        object_get(copy->obj);

    **tail = copy;
    *tail = &copy->next;

    /* Shared pages are found through the object when they are touched. */
    if (vma->flags & VMA_SHARED)
        return 0;

    uaddr_t va = vma->start;
    pte_t *pte;

    for (; (pte = vmm_next_page(from->pd, &va, vma->end)) != 0; va += PAGE_SIZE)
    {
        *pte &= ~(pte_t)PAGE_WRITABLE;

        if (vmm_map(to->pd, va, PTE_ADDR(*pte), page_bits(vma)) != 0)
            return -ENOMEM;

        page_get(page_of(PTE_ADDR(*pte)));
    }

    return 0;
}

pte_t *vmm_clone_address_space(pte_t *src)
{
    mm_t *from = vm_of(src);
    pte_t *pd = vmm_create_address_space(vmm_is_native(src));

    if (!pd)
        return 0;

    mm_t *mm = vm_of(pd);
    vma_t **tail = &mm->vmas;
    int r = 0;
    uint32_t irq = irq_save();

    mm->read_implies_exec = from->read_implies_exec;
    mm->sigpage = from->sigpage;

    if ((mm->exe = from->exe) != 0)
    {
        object_get(mm->exe);
        mm->exe->deny_write++;
    }

    for (const vma_t *vma = from->vmas; vma && r == 0; vma = vma->next)
        r = clone_vma(mm, from, vma, &tail);

    vmm_flush(src);     /* its pages are read-only now */
    irq_restore(irq);

    if (r != 0)
    {
        vmm_destroy_address_space(pd);
        return 0;
    }

    return pd;
}

void vmm_destroy_address_space(pte_t *pd)
{
    mm_t *mm = vm_of(pd);

    if (!mm)
        return;

    uint32_t irq = irq_save();
    mm_t **link = &all_mm;

    while (*link != mm)
        link = &(*link)->next;

    *link = mm->next;

    vmm_free_root(pd);      /* and every page's reference */

    while (mm->vmas)
    {
        vma_t *vma = mm->vmas;

        mm->vmas = vma->next;
        free_vma(vma);
    }

    if (mm->exe)
    {
        mm->exe->deny_write--;
        object_put(mm->exe);
    }

    kfree(mm);
    irq_restore(irq);
}

int vm_map_sigpage(pte_t *pd)
{
    static vm_object_t *code;

    /* pop %eax; mov $SYS_SIGRETURN, %eax; int $0x80  and  mov $SYS_RT_SIGRETURN, %eax; int $0x80 */
    static const uint8_t ret[] = { 0x58, 0xB8, SYS_SIGRETURN, 0, 0, 0, 0xCD, 0x80 };
    static const uint8_t rt_ret[] = { 0xB8, SYS_RT_SIGRETURN, 0, 0, 0, 0xCD, 0x80 };
    const user_layout_t *layout = vmm_layout(pd);
    uint32_t irq = irq_save();
    page_t *page;
    int r = -ENOMEM;

    /* One page for everybody, made the first time and kept. */
    if (!code && (code = object_anonymous()) != 0 && object_page(code, 0, &page) < 0)
    {
        object_put(code);
        code = 0;
    }

    if (!code || object_page(code, 0, &page) < 0)
        goto out;

    memcpy((uint8_t *)page_data(page) + SIGPAGE_SIGRETURN, ret, sizeof(ret));
    memcpy((uint8_t *)page_data(page) + SIGPAGE_RT_SIGRETURN, rt_ret, sizeof(rt_ret));

    uaddr_t at = vm_find_free(pd, layout->mmap_base, layout->mmap_end, PAGE_SIZE);

    if (!at)
        goto out;

    object_get(code);

    if ((r = vm_map(pd, at, PAGE_SIZE, PROT_READ | PROT_EXEC,
                    VMA_SHARED | VMA_NOWRITE | VMA_SIGPAGE, code, 0)) != 0)
        object_put(code);
    else
        vm_of(pd)->sigpage = at;

out:
    irq_restore(irq);

    return r;
}

void vm_futex_key(pte_t *pd, uaddr_t addr, const void **space, uaddr_t *key)
{
    vma_t *vma = vm_find(pd, addr);

    if (vma && vma->start <= addr && (vma->flags & VMA_SHARED))
    {
        *space = vma->obj;
        *key = (uaddr_t)object_index(vma, addr & ~(uaddr_t)(PAGE_SIZE - 1)) * PAGE_SIZE +
               (addr & (PAGE_SIZE - 1));
        return;
    }

    *space = pd;
    *key = addr;
}

/* ---- For the page cache ---- */

void vm_unmap_object(vm_object_t *obj, uint32_t from)
{
    for (mm_t *mm = all_mm; mm; mm = mm->next)
    {
        for (vma_t *vma = mm->vmas; vma; vma = vma->next)
        {
            uaddr_t start = vma->start;

            if (vma->obj != obj)
                continue;

            if (vma->pgoff < from)
                start += (uaddr_t)(from - vma->pgoff) * PAGE_SIZE;

            if (start >= vma->start && start < vma->end)
                vmm_unmap_range(mm->pd, start, vma->end - start);
        }
    }
}

void vm_write_protect(vm_object_t *obj, uint32_t index)
{
    for (mm_t *mm = all_mm; mm; mm = mm->next)
    {
        for (vma_t *vma = mm->vmas; vma; vma = vma->next)
        {
            if (vma->obj != obj || !(vma->flags & VMA_SHARED) || index < vma->pgoff ||
                index - vma->pgoff >= (vma->end - vma->start) / PAGE_SIZE)
                continue;

            uaddr_t page = vma->start + (uaddr_t)(index - vma->pgoff) * PAGE_SIZE;
            uaddr_t va = page;
            pte_t *pte = vmm_next_page(mm->pd, &va, page + PAGE_SIZE);

            if (pte)
            {
                *pte &= ~(pte_t)PAGE_WRITABLE;
                vmm_flush_page(mm->pd, page);
            }
        }
    }
}
