#include "include/paging.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/printk.h"
#include "include/panic.h"
#include "include/cpu.h"
#include "include/vm.h"

/*
 * The paging code below the PT_* macros (paging.h) does not care how many
 * levels there are: walk() goes from the root down to a page entry and
 * vmm_next_page() skips whole missing tables. Only paging_init knows the boot
 * layout (i386: one root of 1024 entries; x86-64: a PML4 with a direct map
 * of physical memory and the kernel image at -2GB). In both, every root
 * entry of the kernel half has its table from the start, so a new address
 * space shares the kernel half by copying those root entries.
 */

/* One level up covers this many bytes per entry. */
#define PT_SPAN(level) ((uintptr_t)1 << PT_SHIFT(level))

static pte_t kernel_directory[PT_ENTRIES] __attribute__((aligned(4096)));

static pte_t *current_directory = kernel_directory;

/* The kernel's own tables are loaded: P2V reaches every frame. */
static int ready;

int paging_ready(void)
{
    return ready;
}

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

int vmm_is_native(const pte_t *pd)
{
    return vmm_layout(pd) != &layout_ia32;
}

#ifdef __x86_64__

pte_t vmm_nx;

/*
 * Until paging_init loads kernel_directory we run on boot/stage2.asm's
 * tables, whose direct map covers only the first 1GB: new tables must
 * come from there (the PMM hands out the lowest frames first).
 */
#define BOOT_MAP_SIZE (1024UL * 1024 * 1024)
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
    if (!ready && phys >= BOOT_MAP_SIZE)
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

void vmm_flush(pte_t *pd)
{
    if (pd == current_directory)
        load_cr3(pd);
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

void vmm_flush_page(pte_t *pd, uintptr_t virt)
{
    flush_if_live(pd, virt);
}

/*
 * The page entry for virt in pd, or 0 if a table on the way is missing
 * (or virt is in the direct map, whose 2MB pages have no level 0).
 * create: missing tables are made (0 if memory runs out), with the user
 * bit when flags has it; tables keep the widest rights, the page entry
 * decides per page. The kernel half's root entries all exist (paging_init);
 * tables below them may be added, as every address space shares them.
 */
static pte_t *walk(pte_t *pd, uintptr_t virt, int create, pte_t flags)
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

        if (*entry & PAGE_LARGE)
            return 0;

        table = table_of(*entry);
    }

    return &table[PT_INDEX(virt, 0)];
}

pte_t *vmm_next_page(pte_t *pd, uintptr_t *va, uintptr_t end)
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

/* linker.ld: page-aligned boundaries of the kernel image. */
extern uint8_t _kernel_start[], _text_end[], _rodata_end[], _kernel_end[];

#define LARGE_PAGE 0x200000UL

static void map_image(phys_addr_t phys, phys_addr_t end, pte_t flags)
{
    for (; phys < end; phys += PAGE_SIZE)
        if (vmm_map(kernel_directory, KERNEL_VIRTUAL_BASE + phys, phys, flags) != 0)
            panic("paging_init: out of memory for kernel page tables");
}

/* All of physical memory at PHYS_MAP_BASE, in 2MB pages: only data, never code. */
static void map_physical(void)
{
    for (phys_addr_t phys = 0; phys < KERNEL_PHYS_MAP_SIZE; phys += LARGE_PAGE)
    {
        uintptr_t virt = P2V(phys);
        pte_t *table = kernel_directory;

        for (int level = PT_LEVELS - 1; level > 1; level--)
        {
            pte_t *entry = &table[PT_INDEX(virt, level)];
            phys_addr_t table_phys;

            if (!(*entry & PAGE_PRESENT))
            {
                if (!alloc_zeroed_frame(&table_phys))
                    panic("paging_init: out of memory for kernel page tables");

                *entry = table_phys | PAGE_PRESENT | PAGE_WRITABLE;
            }

            table = table_of(*entry);
        }

        table[PT_INDEX(virt, 1)] = phys | PAGE_PRESENT | PAGE_WRITABLE | PAGE_LARGE | PAGE_NX;
    }
}

/* EFER.NXE makes bit 63 of an entry mean "not executable"; without it the bit is reserved. */
static void enable_nx(void)
{
    uint32_t eax = 0x80000000, ebx, ecx = 0, edx;

    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));

    if (eax < 0x80000001)
        return;

    eax = 0x80000001;
    ecx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));

    if (!(edx & (1u << 20)))
        return;

    asm volatile("rdmsr" : "=a"(eax), "=d"(edx) : "c"(0xC0000080));
    asm volatile("wrmsr" : : "a"(eax | 0x800), "d"(edx), "c"(0xC0000080));
    vmm_nx = 1UL << 63;
}

void paging_init(void)
{
    enable_nx();

    /* No identity mapping: the user half (root entries 0~255) starts empty. */
    memset(kernel_directory, 0, sizeof(kernel_directory));

    for (uint32_t i = KERNEL_ROOT_FIRST; i < PT_ENTRIES; i++)
    {
        phys_addr_t table_phys;

        if (!alloc_zeroed_frame(&table_phys))
            panic("paging_init: out of memory for kernel page tables");

        kernel_directory[i] = table_phys | PAGE_PRESENT | PAGE_WRITABLE;
    }

    map_physical();

    /* The kernel image (and the low memory below it) at -2GB, where it is linked. */
    map_image(0, V2P(_kernel_start), PAGE_WRITABLE | PAGE_NX);
    map_image(V2P(_kernel_start), V2P(_text_end), 0);
    map_image(V2P(_text_end), V2P(_rodata_end), PAGE_NX);
    map_image(V2P(_rodata_end), PAGE_ALIGN_UP(V2P(_kernel_end)), PAGE_WRITABLE | PAGE_NX);

    load_cr3(kernel_directory);
    current_directory = kernel_directory;
    ready = 1;

    /* WP: the kernel too faults on a read-only page (see enable_paging on i386). */
    uintptr_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %0, %%cr0" : : "r"(cr0 | 0x10000) : "memory");

    printk("Paging enabled successfully!\n");
    klog("[vmm] 4-level paging%s: %lu MB physical at %p, kernel at %p\n", vmm_nx ? ", NX" : "",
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
    ready = 1;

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

int vmm_map(pte_t *pd, uintptr_t virt, phys_addr_t phys, pte_t flags)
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
#ifdef __x86_64__
    /* The direct map has no 4KB entries to look at. */
    if (virt >= PHYS_MAP_BASE && virt < PHYS_MAP_BASE + KERNEL_PHYS_MAP_SIZE)
    {
        *phys = V2P(virt);
        return 0;
    }
#endif

    pte_t pte = vmm_get_pte(pd, virt);

    if (!pte)
        return -1;

    *phys = PTE_ADDR(pte) | (virt & 0xFFF);
    return 0;
}

void map_page(uintptr_t virt, phys_addr_t phys, pte_t flags)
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

void vmm_unmap_range(pte_t *pd, uaddr_t start, size_t len)
{
    uaddr_t end = start + len;
    uaddr_t va = start;

    if (end < start)
        end = vmm_layout(pd)->end;

    while (vmm_next_page(pd, &va, end))
    {
        phys_addr_t frame = vmm_unmap(pd, va);

        if (frame)
            pmm_free_frame((void *)frame);

        va += PAGE_SIZE;
    }
}

pte_t *vmm_create_root(int native)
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

void vmm_free_root(pte_t *pd)
{
    if (pd == current_directory || pd == kernel_directory)
        panic("vmm_free_root: address space is active");

    /* The user half of the root: its tables, their tables ... and the pages. */
    free_tree(pd, PT_LEVELS - 1, KERNEL_ROOT_FIRST);
    pmm_free_frame((void *)V2P(pd));
}

size_t vmm_user_page_count(pte_t *pd)
{
    uintptr_t va = 0;
    uaddr_t end = vmm_layout(pd)->end;
    size_t count = 0;

    while (vmm_next_page(pd, &va, end))
    {
        count++;
        va += PAGE_SIZE;
    }

    return count;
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

/*
 * Kernel address of user byte addr in pd, making its page usable first if
 * it is not (vm_fault). Goes through the physical map, so pd does not have
 * to be the active address space. Interrupts off, and good only until they
 * are on again. 0 if the program itself could not access addr.
 */
static uint8_t *user_byte(pte_t *pd, uaddr_t addr, int write)
{
    if (addr < USER_SPACE_START || addr >= vmm_layout(pd)->end)
        return 0;

    const pte_t need = PAGE_PRESENT | PAGE_USER | (write ? PAGE_WRITABLE : 0);
    pte_t pte;

    /* Checked again after a fault, which may have slept. */
    while (((pte = vmm_get_pte(pd, addr)) & need) != need)
        if (vm_fault(pd, addr, write ? PROT_WRITE : PROT_READ) != 0)
            return 0;

    return (uint8_t *)P2V(PTE_ADDR(pte)) + (addr & 0xFFF);
}

int vmm_user_range_ok(pte_t *pd, uaddr_t addr, size_t len, int write)
{
    if (len == 0)
        return 1;

    uaddr_t end = addr + len;

    if (end < addr || addr < USER_SPACE_START || end > vmm_layout(pd)->end)
        return 0;

    for (uaddr_t page = addr & ~(uaddr_t)0xFFF; page < end; page += PAGE_SIZE)
    {
        uint32_t irq = irq_save();
        int ok = user_byte(pd, page, write) != 0;

        irq_restore(irq);

        if (!ok)
            return 0;
    }

    return 1;
}

/* Bytes from addr to the end of its page, at most len. */
static size_t page_chunk(uaddr_t addr, size_t len)
{
    size_t chunk = PAGE_SIZE - (addr & 0xFFF);

    return chunk < len ? chunk : len;
}

int copy_from_user(pte_t *pd, void *dst, uaddr_t src, size_t len)
{
    uint8_t *out = dst;

    while (len > 0)
    {
        size_t chunk = page_chunk(src, len);
        uint32_t irq = irq_save();
        const uint8_t *from = user_byte(pd, src, 0);

        if (from)
            memcpy(out, from, chunk);

        irq_restore(irq);

        if (!from)
            return -1;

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
        size_t chunk = page_chunk(dst, len);
        uint32_t irq = irq_save();
        uint8_t *to = user_byte(pd, dst, 1);

        if (to)
            memcpy(to, in, chunk);

        irq_restore(irq);

        if (!to)
            return -1;

        in += chunk;
        dst += chunk;
        len -= chunk;
    }

    return 0;
}

int strncpy_from_user(pte_t *pd, char *dst, uaddr_t src, size_t size)
{
    size_t done = 0;

    while (done < size)
    {
        size_t chunk = page_chunk(src + done, size - done);
        uint32_t irq = irq_save();
        const char *from = (const char *)user_byte(pd, src + done, 0);
        size_t n = 0;

        for (; from && n < chunk; n++)
            if ((dst[done + n] = from[n]) == '\0')
                break;

        irq_restore(irq);

        if (!from)
            return -1;

        if (n < chunk)
            return (int)(done + n);

        done += chunk;
    }

    return -1;
}
