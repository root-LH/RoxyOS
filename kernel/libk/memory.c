#include "../include/memory.h"
#include "../include/paging.h"
#include "../include/panic.h"
#include "../include/printk.h"
#include "../include/cpu.h"
#include "../include/string.h"
#include "../include/page.h"
#include "../include/pagecache.h"

/* ------------------------------------------------------------------ */
/* Physical Memory Manager                                             */
/* ------------------------------------------------------------------ */

/*
 * Every frame up to the end of RAM has a page_t (page.h) in pmm_pages,
 * and P2V() reaches all of them: up to 128MB on i386, PHYS_MEMORY_LIMIT on
 * x86-64 (where the direct map is sized from the E820 map). Free frames are
 * on one of two lists: the ones below 4GB, which devices can reach by DMA,
 * and those above. Ordinary allocations take the high ones first.
 */
#ifdef __x86_64__
phys_addr_t kernel_phys_map_size;
#endif

/* Low memory (BIOS data, boot code, E820, kernel image, VGA, EBDA). */
#define LOW_RESERVED_END 0x100000

/* What the boot page tables map: pmm_pages is used before paging_init. */
#ifdef __x86_64__
#define BOOT_MAPPED (1024UL * 1024 * 1024)
#else
#define BOOT_MAPPED (4UL * 1024 * 1024)
#endif

#define DMA_FRAMES 0x100000u        /* frames below 4GB */

enum { ZONE_LOW, ZONE_HIGH, ZONES };

extern uint8_t _kernel_end[];

page_t *pmm_pages;

static uint32_t frame_limit;        /* descriptors in pmm_pages */
static uint32_t managed_frames;     /* frames of usable RAM */
static uint32_t free_frames;
static uint32_t free_head[ZONES];

static struct e820_entry e820_map[E820_MAX_ENTRIES];
static uint32_t e820_count = 0;

static int zone_of(uint32_t frame)
{
    return frame < DMA_FRAMES ? ZONE_LOW : ZONE_HIGH;
}

static void list_add(uint32_t frame)
{
    uint32_t *head = &free_head[zone_of(frame)];
    page_t *page = &pmm_pages[frame];

    page->refs = 0;
    page->flags = 0;
    page->owner = 0;
    page->index = 0;
    page->next = *head;

    if (*head)
        pmm_pages[*head].index = frame;

    *head = frame;
    free_frames++;
}

static void list_remove(uint32_t frame)
{
    page_t *page = &pmm_pages[frame];

    if (page->index)
        pmm_pages[page->index].next = page->next;
    else
        free_head[zone_of(frame)] = page->next;

    if (page->next)
        pmm_pages[page->next].index = page->index;

    page->next = page->index = 0;
    page->refs = 1;
    free_frames--;
}

static int is_free(uint32_t frame)
{
    return pmm_pages[frame].refs == 0 && !(pmm_pages[frame].flags & PG_RESERVED);
}

/* Usable RAM of entry i as whole frames [*first, *last) below limit. Returns 0 if none. */
static int usable_frames(uint32_t i, uint64_t limit, uint32_t *first, uint32_t *last)
{
    uint64_t base = e820_map[i].base_addr;
    uint64_t end = base + e820_map[i].length;

    if (e820_map[i].type != E820_USABLE)
        return 0;

    if (end > limit)
        end = limit;

    if (base >= end)
        return 0;

    *first = (uint32_t)((base + PAGE_SIZE - 1) >> 12);
    *last = (uint32_t)(end >> 12);

    return *first < *last;
}

void pmm_init(void)
{
    /*
     * Stage2 left the E820 map at physical 0x9000. Copy it into the kernel
     * through the higher-half mapping so nothing depends on low addresses.
     */
    uint16_t count = *(volatile uint16_t *)P2V(E820_COUNT_ADDR);
    const struct e820_entry *src = (const struct e820_entry *)P2V(E820_MAP_ADDR);

    if (count == 0)
        panic("pmm: BIOS returned no E820 memory map");

    if (count > E820_MAX_ENTRIES)
        count = E820_MAX_ENTRIES;

    for (uint32_t i = 0; i < count; i++)
        e820_map[i] = src[i];

    e820_count = count;

    uint32_t first, last;
    uint32_t image_end = (uint32_t)PAGE_ALIGN_UP(V2P(_kernel_end));
    uint64_t room = 0;      /* after the kernel image, in the same region and mapped */

    if (image_end < LOW_RESERVED_END)
        image_end = LOW_RESERVED_END;

    for (uint32_t i = 0; i < e820_count; i++)
    {
        if (!usable_frames(i, PHYS_MEMORY_LIMIT, &first, &last))
            continue;

        if (last > frame_limit)
            frame_limit = last;

        if (first <= image_end / PAGE_SIZE && last > image_end / PAGE_SIZE)
        {
            uint64_t end = (uint64_t)last * PAGE_SIZE;

            room = (end < BOOT_MAPPED ? end : BOOT_MAPPED) - image_end;
        }
    }

    /* The descriptors go right behind the kernel; leave half the room for the first page tables. */
    if ((uint64_t)frame_limit * sizeof(page_t) > room / 2)
        frame_limit = (uint32_t)(room / 2) / (uint32_t)sizeof(page_t);

    if (!frame_limit)
        panic("pmm: no memory behind the kernel image");

    pmm_pages = (page_t *)P2V((uintptr_t)image_end);

    uint32_t reserved = (uint32_t)(PAGE_ALIGN_UP(image_end + (uintptr_t)frame_limit * sizeof(page_t)) / PAGE_SIZE);

    memset(pmm_pages, 0, (size_t)frame_limit * sizeof(page_t));

    for (uint32_t f = 0; f < frame_limit; f++)
        pmm_pages[f].flags = PG_RESERVED;

    /*
     * Every whole frame inside a usable region, last first: allocations
     * then start at the lowest ones, which the boot page tables map.
     */
    for (uint32_t i = 0; i < e820_count; i++)
    {
        if (!usable_frames(i, (uint64_t)frame_limit * PAGE_SIZE, &first, &last))
            continue;

        managed_frames += last - first;

        for (uint32_t f = first; f < last; f++)
            pmm_pages[f].flags = 0;
    }

    for (uint32_t f = frame_limit; f-- > 0; )
    {
        if (f < reserved)
            pmm_pages[f].flags = PG_RESERVED;
        else if (!(pmm_pages[f].flags & PG_RESERVED))
            list_add(f);
    }

#ifdef __x86_64__
    /* paging_init maps physical memory up to the last frame (2MB pages). */
    kernel_phys_map_size = ((phys_addr_t)frame_limit * PAGE_SIZE + 0x1FFFFF) & ~(phys_addr_t)0x1FFFFF;
#endif

    klog("[pmm] %u E820 entries, %u MB managed, %u KB free\n",
         e820_count, managed_frames / 256, free_frames * 4);
}

/* The next free frame, a low one if low is set (or none is left above). 0 if there is none. */
static uint32_t take_frame(int low)
{
    uint32_t frame = !low && free_head[ZONE_HIGH] ? free_head[ZONE_HIGH] : free_head[ZONE_LOW];

    if (frame)
        list_remove(frame);

    return frame;
}

/*
 * The PMM and the heap are used from preemptible kernel threads, from
 * system calls and from the IRQ path (process reaping), so every entry
 * point runs with interrupts disabled. When nothing is free, clean pages
 * of the page cache are given up.
 */
void *pmm_alloc_frame(void)
{
    uint32_t flags = irq_save();
    int low = !paging_ready();      /* early page tables: only low memory is mapped */
    uint32_t frame = take_frame(low);

    if (!frame && pagecache_reclaim(64) > 0)
        frame = take_frame(low);

    irq_restore(flags);

    return (void *)((uintptr_t)frame * PAGE_SIZE);
}

void pmm_free_frame(void *frame_addr)
{
    uint32_t frame = (uint32_t)((uintptr_t)frame_addr / PAGE_SIZE);
    uint32_t flags = irq_save();

    if (frame && frame < frame_limit && !(pmm_pages[frame].flags & PG_RESERVED))
    {
        if (pmm_pages[frame].refs == 0)
            panic("pmm: frame %p freed twice", frame_addr);

        if (--pmm_pages[frame].refs == 0)
            list_add(frame);
    }

    irq_restore(flags);
}

static uint32_t find_contig(uint32_t count)
{
    uint32_t end = frame_limit < DMA_FRAMES ? frame_limit : DMA_FRAMES;
    uint32_t run = 0;

    for (uint32_t f = 1; f < end; f++)
    {
        run = is_free(f) ? run + 1 : 0;

        if (run == count)
            return f + 1 - count;
    }

    return 0;
}

void *pmm_alloc_contig(uint32_t count)
{
    if (count == 0)
        return 0;

    uint32_t flags = irq_save();
    uint32_t first = find_contig(count);

    if (!first && pagecache_reclaim(~0u) > 0)
        first = find_contig(count);

    for (uint32_t i = 0; first && i < count; i++)
        list_remove(first + i);

    irq_restore(flags);

    return (void *)((uintptr_t)first * PAGE_SIZE);
}

void pmm_free_contig(void *first_frame, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        pmm_free_frame((uint8_t *)first_frame + i * PAGE_SIZE);
}

void *dma_alloc(uint32_t size, uint32_t *phys)
{
    uint32_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    phys_addr_t first = (phys_addr_t)pmm_alloc_contig(pages);

    if (!first)
        return 0;

    void *virt = (void *)P2V(first);

    memset(virt, 0, pages * PAGE_SIZE);

    /* Devices get 32-bit DMA addresses: contiguous frames come from below 4GB. */
    *phys = (uint32_t)first;

    return virt;
}

void dma_free(void *virt, uint32_t size)
{
    if (!virt)
        return;

    pmm_free_contig((void *)V2P(virt), (size + PAGE_SIZE - 1) / PAGE_SIZE);
}

uint32_t pmm_frame_limit(void)
{
    return frame_limit;
}

uint32_t pmm_total_frame_count(void)
{
    return managed_frames;
}

uint32_t pmm_free_frame_count(void)
{
    return free_frames;
}

uint32_t pmm_available_frame_count(void)
{
    return free_frames + pagecache_page_count();
}

const struct e820_entry *pmm_memory_map(uint32_t *count)
{
    *count = e820_count;
    return e820_map;
}

/* ------------------------------------------------------------------ */
/* Kernel heap                                                         */
/* ------------------------------------------------------------------ */

/*
 * The heap lives at KERNEL_HEAP_START in the kernel half, so every address
 * space sees it. heap_ptr is the end of the last block; heap_brk is the end
 * of the mapped area. kbrk() maps more frames when a block does not fit.
 */
static uint8_t *const heap_start = (uint8_t *)KERNEL_HEAP_START;
static uint8_t *heap_ptr = (uint8_t *)KERNEL_HEAP_START;
static uint8_t *heap_brk = (uint8_t *)KERNEL_HEAP_START;
static int heap_ready = 0;

/* Block sizes are rounded to this; with the header, blocks stay aligned to it. */
#ifdef __x86_64__
#define HEAP_ALIGN 16
#else
#define HEAP_ALIGN 4
#endif

_Static_assert(sizeof(block_header_t) % HEAP_ALIGN == 0, "heap header breaks alignment");

static size_t heap_align(size_t size)
{
    return (size + HEAP_ALIGN - 1) & ~(size_t)(HEAP_ALIGN - 1);
}

void heap_init(void)
{
    heap_ptr = heap_start;
    heap_brk = heap_start;
    heap_ready = 1;

    if (!kbrk(KERNEL_HEAP_INITIAL))
        panic("heap_init: cannot map initial heap");

    klog("[heap] %p, %u KB mapped, max %u MB\n", heap_start,
         KERNEL_HEAP_INITIAL / 1024, KERNEL_HEAP_MAX / (1024 * 1024));
}

void *kbrk(size_t increment)
{
    if (!heap_ready)
        panic("kbrk: heap used before heap_init");

    uint8_t *old = heap_brk;
    uint32_t size = (increment + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    if (size == 0)
        return old;

    if (size > KERNEL_HEAP_MAX - (uint32_t)(heap_brk - heap_start))
        return NULL;

    for (uint32_t off = 0; off < size; off += PAGE_SIZE)
    {
        phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

        if (!frame)
        {
            /* Roll back the pages mapped by this call. */
            while (off > 0)
            {
                off -= PAGE_SIZE;
                pmm_free_frame((void *)unmap_page((uintptr_t)old + off));
            }
            return NULL;
        }

        map_page((uintptr_t)old + off, frame, PAGE_WRITABLE | PAGE_NX);
    }

    heap_brk = old + size;
    return old;
}

static block_header_t *find_free_block(size_t size)
{
    uint8_t *current = heap_start;

    while (current < heap_ptr)
    {
        block_header_t *header = (block_header_t *)current;

        if (header->free && header->size >= size)
            return header;

        current += sizeof(block_header_t);
        current += header->size;
    }

    return NULL;
}

static void split_block(block_header_t *header, size_t size)
{
    size_t remaining = header->size - size;

    if (remaining <= sizeof(block_header_t) + HEAP_ALIGN)
        return;

    block_header_t *new_block =
        (block_header_t *)((uint8_t *)(header + 1) + size);

    new_block->size = remaining - sizeof(block_header_t);
    new_block->free = 1;

    header->size = size;
}

static void coalesce_blocks(void)
{
    uint8_t *current = heap_start;

    while (current < heap_ptr)
    {
        block_header_t *header = (block_header_t *)current;

        uint8_t *next_addr =
            current + sizeof(block_header_t) + header->size;

        if (next_addr >= heap_ptr)
            break;

        block_header_t *next =
            (block_header_t *)next_addr;

        if (header->free && next->free)
        {
            header->size +=
                sizeof(block_header_t) + next->size;

            continue;
        }

        current = next_addr;
    }
}

static void *kmalloc_unlocked(size_t size)
{
    if (size == 0 || size > KERNEL_HEAP_MAX)
        return NULL;

    size = heap_align(size);

    block_header_t *header = find_free_block(size);

    if (header != NULL)
    {
        split_block(header, size);
        header->free = 0;
        return (void *)(header + 1);
    }

    uint32_t need = sizeof(block_header_t) + size;

    if ((uint32_t)(heap_brk - heap_ptr) < need)
    {
        if (!kbrk(need - (uint32_t)(heap_brk - heap_ptr)))
            return NULL;
    }

    header = (block_header_t *)heap_ptr;

    header->size = size;
    header->free = 0;

    heap_ptr += need;

    return (void *)(header + 1);
}

static void kfree_unlocked(void *ptr)
{
    if (ptr == NULL)
        return;

    if ((uint8_t *)ptr < heap_start + sizeof(block_header_t) ||
        (uint8_t *)ptr >= heap_ptr)
    {
        klog("[heap] kfree: %p is not a heap pointer\n", ptr);
        return;
    }

    block_header_t *header =
        (block_header_t *)ptr - 1;

    header->free = 1;
    coalesce_blocks();
}

void *kmalloc(size_t size)
{
    uint32_t flags = irq_save();
    void *ptr = kmalloc_unlocked(size);
    irq_restore(flags);

    return ptr;
}

void kfree(void *ptr)
{
    uint32_t flags = irq_save();
    kfree_unlocked(ptr);
    irq_restore(flags);
}

void heap_get_stats(heap_stats_t *stats)
{
    stats->mapped = (uint32_t)(heap_brk - heap_start);
    stats->used = 0;
    stats->free = 0;
    stats->blocks = 0;

    for (uint8_t *cur = heap_start; cur < heap_ptr; )
    {
        block_header_t *header = (block_header_t *)cur;

        if (header->free)
            stats->free += header->size;
        else
            stats->used += header->size;

        stats->blocks++;
        cur += sizeof(block_header_t) + header->size;
    }

    /* Mapped but never handed out yet. */
    stats->free += (uint32_t)(heap_brk - heap_ptr);
}
