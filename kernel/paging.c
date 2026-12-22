#include "include/paging.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/printk.h"
#include "include/panic.h"

/*
 * The paging code below the PT_* macros (paging.h) does not care how many
 * levels there are: walk() goes from the root down to a page entry and
 * next_page() skips whole missing tables. Only paging_init knows the boot
 * layout (i386: one root of 1024 entries; x86-64: a PML4 with a direct map
 * of physical memory and the kernel image at -2GB). In both, every root
 * entry of the kernel half has its table from the start, so a new address
 * space shares the kernel half by copying those root entries.
 */

/* One level up covers this many bytes per entry. */
#define PT_SPAN(level) ((uintptr_t)1 << PT_SHIFT(level))

static pte_t kernel_directory[PT_ENTRIES] __attribute__((aligned(4096)));

static pte_t *current_directory = kernel_directory;

/* User halves (paging.h). The stack takes the top USER_STACK_MAX, a guard page is below it. */
#define USER_LAYOUT(top, mmap, dyn) \
    { .end = (top), .stack_bottom = (top) - USER_STACK_MAX, .mmap_base = (mmap), \
      .mmap_end = (top) - USER_STACK_MAX - PAGE_SIZE, .dyn_base = (dyn) }

#ifdef __x86_64__
static const user_layout_t layout_ia32 = USER_LAYOUT(0xFFFFE000UL, 0x40000000UL, USER_SPACE_START);

/* PIEs go where Linux puts them, clear of 0x400000 where fixed-address programs are linked. */
static const user_layout_t layout_native = USER_LAYOUT(0x7FFFFFFFF000UL, 0x600000000000UL,
                                                       0x555555554000UL);

/*
 * Marks the root table of a native address space: a bit the CPU ignores,
 * in the first kernel-half entry of its own copy of the root.
 */
#define ROOT_NATIVE (1UL << 52)
#else
static const user_layout_t layout_ia32 = USER_LAYOUT(KERNEL_VIRTUAL_BASE, 0x40000000, USER_SPACE_START);
#endif

const user_layout_t *vmm_layout(const pte_t *pd)
{
#ifdef __x86_64__
    if (pd[KERNEL_ROOT_FIRST] & ROOT_NATIVE)
        return &layout_native;
#else
    (void)pd;
#endif
    return &layout_ia32;
}

#ifdef __x86_64__
/*
 * Until paging_init loads kernel_directory we run on boot/stage2.asm's
 * tables, whose direct map covers only the first 1GB: new tables must
 * come from there (the PMM hands out the lowest frames first).
 */
#define BOOT_MAP_SIZE (1024UL * 1024 * 1024)
static int on_boot_tables = 1;
#else
/* Maps physical 0~4MB at KERNEL_VIRTUAL_BASE (the first higher-half table). */
static pte_t low_table[PT_ENTRIES] __attribute__((aligned(4096)));

extern void load_page_directory(pte_t *root_phys);
extern void enable_paging(void);
#endif

static pte_t *alloc_zeroed_frame(phys_addr_t *phys_out)
{
    phys_addr_t phys = (phys_addr_t)pmm_alloc_frame();

    if (!phys)
        return 0;

    if (phys >= KERNEL_PHYS_MAP_SIZE)
        panic("vmm: frame %p outside kernel physical map", (void *)phys);

#ifdef __x86_64__
    if (on_boot_tables && phys >= BOOT_MAP_SIZE)
        panic("vmm: early page table at %p is not mapped yet", (void *)phys);
#endif

    pte_t *virt = (pte_t *)P2V(phys);
    memset(virt, 0, PAGE_SIZE);

    *phys_out = phys;
    return virt;
}

static pte_t *table_of(pte_t entry)
{
    return (pte_t *)P2V(PTE_ADDR(entry));
}

static void load_cr3(pte_t *pd)
{
    asm volatile("mov %0, %%cr3" : : "r"(V2P(pd)) : "memory");
}

static void invlpg(uintptr_t virt)
{
    asm volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

static int is_kernel_half(uintptr_t virt)
{
    return PT_INDEX(virt, PT_LEVELS - 1) >= KERNEL_ROOT_FIRST;
}

/*
 * A TLB entry must be flushed when pd is active, or when virt is in the
 * kernel half: those page tables are shared, so the change is live in
 * whatever address space is loaded right now.
 */
static void flush_if_live(pte_t *pd, uintptr_t virt)
{
    if (pd == current_directory || is_kernel_half(virt))
        invlpg(virt);
}

/*
 * The page entry for virt in pd, or 0 if a table on the way is missing.
 * create: missing tables are made (0 if memory runs out), with the user
 * bit when flags has it; tables keep the widest rights, the page entry
 * decides per page. The kernel half's root entries all exist (paging_init);
 * tables below them may be added, as every address space shares them.
 */
static pte_t *walk(pte_t *pd, uintptr_t virt, int create, uint32_t flags)
{
    pte_t *table = pd;

    for (int level = PT_LEVELS - 1; level > 0; level--)
    {
        pte_t *entry = &table[PT_INDEX(virt, level)];

        if (!(*entry & PAGE_PRESENT))
        {
            if (!create)
                return 0;

            if (level == PT_LEVELS - 1 && is_kernel_half(virt))
                panic("vmm: missing kernel root entry for %p", (void *)virt);

            phys_addr_t phys;

            if (!alloc_zeroed_frame(&phys))
                return 0;

            *entry = phys | PAGE_PRESENT | PAGE_WRITABLE | (flags & PAGE_USER);
        }
        else if (create && (flags & PAGE_USER))
        {
            *entry |= PAGE_USER | PAGE_WRITABLE;
        }

        table = table_of(*entry);
    }

    return &table[PT_INDEX(virt, 0)];
}

/*
 * The first present page entry at or after *va and below end; *va is
 * moved to its address. Missing tables are skipped whole. 0 if none.
 */
static pte_t *next_page(pte_t *pd, uintptr_t *va, uintptr_t end)
{
    while (*va < end)
    {
        pte_t *table = pd;
        int level;

        for (level = PT_LEVELS - 1; level > 0; level--)
        {
            pte_t entry = table[PT_INDEX(*va, level)];

            if (!(entry & PAGE_PRESENT))
                break;

            table = table_of(entry);
        }

        uintptr_t step = PT_SPAN(level);
        pte_t *pte = level == 0 ? &table[PT_INDEX(*va, 0)] : 0;

        if (pte && (*pte & PAGE_PRESENT))
            return pte;

        uintptr_t next = (*va & ~(step - 1)) + step;

        if (next <= *va)
            break;      /* wrapped past the top */

        *va = next;
    }

    return 0;
}

#ifdef __x86_64__

extern uint8_t _kernel_end[];

static void map_kernel_range(uintptr_t virt, phys_addr_t phys, phys_addr_t end)
{
    for (; phys < end; phys += PAGE_SIZE, virt += PAGE_SIZE)
        if (vmm_map(kernel_directory, virt, phys, PAGE_WRITABLE) != 0)
            panic("paging_init: out of memory for kernel page tables");
}

void paging_init(void)
{
    /* No identity mapping: the user half (root entries 0~255) starts empty. */
    memset(kernel_directory, 0, sizeof(kernel_directory));

    for (uint32_t i = KERNEL_ROOT_FIRST; i < PT_ENTRIES; i++)
    {
        phys_addr_t table_phys;

        if (!alloc_zeroed_frame(&table_phys))
            panic("paging_init: out of memory for kernel page tables");

        kernel_directory[i] = table_phys | PAGE_PRESENT | PAGE_WRITABLE;
    }

    /* Physical memory up to the end of RAM at PHYS_MAP_BASE (P2V), 4KB pages. */
    map_kernel_range(PHYS_MAP_BASE, 0, KERNEL_PHYS_MAP_SIZE);

    /* The kernel image (and the low memory below it) at -2GB, where it is linked. */
    map_kernel_range(KERNEL_VIRTUAL_BASE, 0, PAGE_ALIGN_UP(V2P(_kernel_end)));

    load_cr3(kernel_directory);
    current_directory = kernel_directory;
    on_boot_tables = 0;

    /* WP: the kernel too faults on a read-only page (see enable_paging on i386). */
    uintptr_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %0, %%cr0" : : "r"(cr0 | 0x10000) : "memory");

    printk("Paging enabled successfully!\n");
    klog("[vmm] 4-level paging: %lu MB physical at %p, kernel at %p\n",
         (unsigned long)(KERNEL_PHYS_MAP_SIZE >> 20), (void *)PHYS_MAP_BASE,
         (void *)KERNEL_VIRTUAL_BASE);
}

#else

void paging_init(void)
{
    for (uint32_t i = 0; i < PT_ENTRIES; i++)
        low_table[i] = (i * PAGE_SIZE) | PAGE_PRESENT | PAGE_WRITABLE;

    /*
     * No identity mapping: the user half (PDE 0~767) starts empty, so a
     * NULL or low-address access faults. Everything the kernel needs from
     * low memory (E820, VGA, GDT) goes through P2V() or was copied.
     */
    for (uint32_t i = 0; i < PT_ENTRIES; i++)
        kernel_directory[i] = 0;

    /*
     * Higher half: map physical [0, KERNEL_PHYS_MAP_SIZE) at 3GB so P2V()
     * works for every frame the PMM hands out. The first table maps
     * 0~4MB. The rest are allocated from the PMM; while we are still
     * on the boot page tables only 0~4MB is reachable, which is where the
     * PMM's first free frames are (just above 1MB / the kernel image).
     */
    kernel_directory[KERNEL_ROOT_FIRST] =
        V2P(low_table) | PAGE_PRESENT | PAGE_WRITABLE;

    uint32_t phys_tables = KERNEL_PHYS_MAP_SIZE / (4 * 1024 * 1024);

    for (uint32_t t = 1; t < phys_tables; t++)
    {
        phys_addr_t table_phys;
        pte_t *table = alloc_zeroed_frame(&table_phys);

        if (!table || table_phys >= 4 * 1024 * 1024)
            panic("paging_init: cannot allocate early page table");

        for (uint32_t i = 0; i < PT_ENTRIES; i++)
        {
            phys_addr_t phys = t * 4 * 1024 * 1024 + i * PAGE_SIZE;
            table[i] = phys | PAGE_PRESENT | PAGE_WRITABLE;
        }

        kernel_directory[KERNEL_ROOT_FIRST + t] =
            table_phys | PAGE_PRESENT | PAGE_WRITABLE;
    }

    load_page_directory((pte_t *)V2P(kernel_directory));
    enable_paging();

    /*
     * Pre-create every remaining kernel page table so the kernel half of
     * all directories can be shared by copying PDEs once: a later kernel
     * mapping lands in an existing table and is seen by every process.
     */
    for (uint32_t i = KERNEL_ROOT_FIRST + phys_tables; i < PT_ENTRIES; i++)
    {
        phys_addr_t table_phys;

        if (!alloc_zeroed_frame(&table_phys))
            panic("paging_init: out of memory for kernel page tables");

        kernel_directory[i] = table_phys | PAGE_PRESENT | PAGE_WRITABLE;
    }

    current_directory = kernel_directory;

    printk("Paging enabled successfully!\n");
    klog("[vmm] kernel maps %u MB physical at %p\n",
         KERNEL_PHYS_MAP_SIZE / (1024 * 1024), (void *)KERNEL_VIRTUAL_BASE);
}

#endif

pte_t *vmm_kernel_directory(void)
{
    return kernel_directory;
}

pte_t *vmm_current_directory(void)
{
    return current_directory;
}

int vmm_map(pte_t *pd, uintptr_t virt, phys_addr_t phys, uint32_t flags)
{
    pte_t *pte = walk(pd, virt, 1, flags);

    if (!pte)
        return -1;

    *pte = PTE_ADDR(phys) | PAGE_PRESENT | flags;
    flush_if_live(pd, virt);

    return 0;
}

phys_addr_t vmm_unmap(pte_t *pd, uintptr_t virt)
{
    pte_t *pte = walk(pd, virt, 0, 0);

    if (!pte || !(*pte & PAGE_PRESENT))
        return 0;

    phys_addr_t frame = PTE_ADDR(*pte);

    *pte = 0;
    flush_if_live(pd, virt);

    /* Kernel tables are shared by every address space and never freed. */
    if (is_kernel_half(virt))
        return frame;

    pte_t *table = pte - PT_INDEX(virt, 0);

    for (uint32_t i = 0; i < PT_ENTRIES; i++)
        if (table[i] & PAGE_PRESENT)
            return frame;

    /* Last page of this user table: release the table and its entry one level up. */
    pte_t *parent = pd;

    for (int level = PT_LEVELS - 1; level > 1; level--)
        parent = table_of(parent[PT_INDEX(virt, level)]);

    parent[PT_INDEX(virt, 1)] = 0;
    pmm_free_frame((void *)V2P(table));

    if (pd == current_directory)
        load_cr3(pd);   /* drop any cached entry */

    return frame;
}

int vmm_get_physaddr(pte_t *pd, uintptr_t virt, phys_addr_t *phys)
{
    pte_t pte = vmm_get_pte(pd, virt);

    if (!pte)
        return -1;

    *phys = PTE_ADDR(pte) | (virt & 0xFFF);
    return 0;
}

void map_page(uintptr_t virt, phys_addr_t phys, uint32_t flags)
{
    if (!is_kernel_half(virt))
        panic("map_page: %p is not a kernel address", (void *)virt);

    if (vmm_map(kernel_directory, virt, phys, flags) != 0)
        panic("map_page: out of memory");
}

phys_addr_t unmap_page(uintptr_t virt)
{
    if (!is_kernel_half(virt))
        panic("unmap_page: %p is not a kernel address", (void *)virt);

    return vmm_unmap(kernel_directory, virt);
}

int get_physaddr(uintptr_t virt, phys_addr_t *phys)
{
    return vmm_get_physaddr(current_directory, virt, phys);
}

pte_t vmm_get_pte(pte_t *pd, uintptr_t virt)
{
    pte_t *pte = walk(pd, virt, 0, 0);

    return pte && (*pte & PAGE_PRESENT) ? *pte : 0;
}

uaddr_t vmm_find_free(pte_t *pd, uaddr_t lo, uaddr_t hi, size_t len)
{
    uaddr_t end = hi;

    if (len == 0 || hi < lo)
        return 0;

    /* Try [end - len, end); if pages are mapped there, retry below the highest. */
    while (end - lo >= len)
    {
        uaddr_t start = end - len;
        uaddr_t va = start, highest = 0;
        int clash = 0;

        while (next_page(pd, &va, end))
        {
            highest = va;
            clash = 1;
            va += PAGE_SIZE;
        }

        if (!clash)
            return start;

        end = highest;
    }

    return 0;
}

void vmm_unmap_range(pte_t *pd, uaddr_t start, size_t len)
{
    uaddr_t end = start + len;
    uaddr_t va = start;

    if (end < start)
        end = vmm_layout(pd)->end;

    while (next_page(pd, &va, end))
    {
        phys_addr_t frame = vmm_unmap(pd, va);

        if (frame)
            pmm_free_frame((void *)frame);

        va += PAGE_SIZE;
    }
}

pte_t *vmm_create_address_space(int native)
{
    phys_addr_t phys;
    pte_t *pd = alloc_zeroed_frame(&phys);

    if (!pd)
        return 0;

    /* The whole kernel half is shared; the user half starts empty. */
    for (uint32_t i = KERNEL_ROOT_FIRST; i < PT_ENTRIES; i++)
        pd[i] = kernel_directory[i];

#ifdef __x86_64__
    if (native)
        pd[KERNEL_ROOT_FIRST] |= ROOT_NATIVE;
#else
    (void)native;
#endif

    return pd;
}

pte_t *vmm_clone_address_space(pte_t *src)
{
    const user_layout_t *layout = vmm_layout(src);
    pte_t *pd = vmm_create_address_space(layout != &layout_ia32);
    uintptr_t va = 0;
    pte_t *pte;

    if (!pd)
        return 0;

    /* No copy-on-write yet: every user page is duplicated now. */
    while ((pte = next_page(src, &va, layout->end)) != 0)
    {
        phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

        if (!frame)
            goto fail;

        memcpy((void *)P2V(frame), (const void *)P2V(PTE_ADDR(*pte)), PAGE_SIZE);

        if (vmm_map(pd, va, frame, *pte & (PAGE_WRITABLE | PAGE_USER)) != 0)
        {
            pmm_free_frame((void *)frame);
            goto fail;
        }

        va += PAGE_SIZE;
    }

    return pd;

fail:
    vmm_destroy_address_space(pd);
    return 0;
}

/* Frees the frames of every present entry of a user table of level, and the tables below it. */
static void free_tree(pte_t *table, int level, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
    {
        if (!(table[i] & PAGE_PRESENT))
            continue;

        if (level > 0)
            free_tree(table_of(table[i]), level - 1, PT_ENTRIES);

        pmm_free_frame((void *)PTE_ADDR(table[i]));
    }
}

void vmm_destroy_address_space(pte_t *pd)
{
    if (!pd || pd == kernel_directory)
        return;

    if (pd == current_directory)
        panic("vmm_destroy_address_space: address space is active");

    /* The user half of the root: its tables, their tables ... and the pages. */
    free_tree(pd, PT_LEVELS - 1, KERNEL_ROOT_FIRST);
    pmm_free_frame((void *)V2P(pd));
}

size_t vmm_user_page_count(pte_t *pd)
{
    uintptr_t va = 0;
    uaddr_t end = vmm_layout(pd)->end;
    size_t count = 0;

    while (next_page(pd, &va, end))
    {
        count++;
        va += PAGE_SIZE;
    }

    return count;
}

int vmm_next_region(pte_t *pd, uaddr_t *start, uaddr_t *end, uint32_t *flags)
{
    const pte_t keep = PAGE_PRESENT | PAGE_USER | PAGE_WRITABLE;
    const uaddr_t limit = vmm_layout(pd)->end;
    uaddr_t va = *start & ~(uaddr_t)(PAGE_SIZE - 1);

    if (va < USER_SPACE_START)
        va = USER_SPACE_START;

    pte_t *pte = next_page(pd, &va, limit);

    if (!pte)
        return 0;

    pte_t bits = *pte & keep;
    uaddr_t first = va, next;

    /* The run goes on while the very next page is mapped the same way. */
    do
    {
        va += PAGE_SIZE;
        next = va;
        pte = next_page(pd, &next, limit);
    }
    while (pte && next == va && (*pte & keep) == bits);

    *start = first;
    *end = va;
    *flags = (uint32_t)bits;

    return 1;
}

void vmm_switch(pte_t *pd)
{
    if (!pd)
        pd = kernel_directory;

    if (pd == current_directory)
        return;

    current_directory = pd;
    load_cr3(pd);
}

int vmm_grow_stack(pte_t *pd, uaddr_t addr)
{
    const user_layout_t *layout = vmm_layout(pd);

    if (addr < layout->stack_bottom || addr >= layout->end)
        return 0;

    uaddr_t page = addr & ~(uaddr_t)0xFFF;

    if (vmm_get_pte(pd, page) & PAGE_PRESENT)
        return 0;

    phys_addr_t frame;

    if (!alloc_zeroed_frame(&frame))
        return -1;

    if (vmm_map(pd, page, frame, PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) != 0)
    {
        pmm_free_frame((void *)frame);
        return -1;
    }

    return 1;
}

/* Page entry of a user page, growing the stack first if the page is a missing stack page. */
static pte_t user_pte(pte_t *pd, uaddr_t addr)
{
    pte_t pte = vmm_get_pte(pd, addr);

    if (!(pte & PAGE_PRESENT) && vmm_grow_stack(pd, addr) > 0)
        pte = vmm_get_pte(pd, addr);

    return pte;
}

int vmm_user_range_ok(pte_t *pd, uaddr_t addr, size_t len, int write)
{
    if (len == 0)
        return 1;

    uaddr_t end = addr + len;

    if (end < addr || addr < USER_SPACE_START || end > vmm_layout(pd)->end)
        return 0;

    pte_t need = PAGE_PRESENT | PAGE_USER | (write ? PAGE_WRITABLE : 0);

    for (uaddr_t page = addr & ~(uaddr_t)0xFFF; page < end; page += PAGE_SIZE)
    {
        if ((user_pte(pd, page) & need) != need)
            return 0;
    }

    return 1;
}

/*
 * Kernel address of user byte addr in pd, if its page is user-accessible
 * (and writable when write != 0). Goes through the physical map, so pd
 * does not have to be the active address space.
 */
static uint8_t *user_byte(pte_t *pd, uaddr_t addr, int write)
{
    if (addr < USER_SPACE_START || addr >= vmm_layout(pd)->end)
        return 0;

    pte_t need = PAGE_PRESENT | PAGE_USER | (write ? PAGE_WRITABLE : 0);
    pte_t pte = user_pte(pd, addr);

    if ((pte & need) != need)
        return 0;

    return (uint8_t *)P2V(PTE_ADDR(pte)) + (addr & 0xFFF);
}

int copy_from_user(pte_t *pd, void *dst, uaddr_t src, size_t len)
{
    uint8_t *out = dst;

    while (len > 0)
    {
        uint8_t *from = user_byte(pd, src, 0);

        if (!from)
            return -1;

        size_t chunk = PAGE_SIZE - (src & 0xFFF);

        if (chunk > len)
            chunk = len;

        memcpy(out, from, chunk);

        out += chunk;
        src += chunk;
        len -= chunk;
    }

    return 0;
}

int copy_to_user(pte_t *pd, uaddr_t dst, const void *src, size_t len)
{
    const uint8_t *in = src;

    while (len > 0)
    {
        uint8_t *to = user_byte(pd, dst, 1);

        if (!to)
            return -1;

        size_t chunk = PAGE_SIZE - (dst & 0xFFF);

        if (chunk > len)
            chunk = len;

        memcpy(to, in, chunk);

        in += chunk;
        dst += chunk;
        len -= chunk;
    }

    return 0;
}

int strncpy_from_user(pte_t *pd, char *dst, uaddr_t src, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        uint8_t *from = user_byte(pd, src + i, 0);

        if (!from)
            return -1;

        dst[i] = (char)*from;

        if (dst[i] == '\0')
            return (int)i;
    }

    return -1;
}
