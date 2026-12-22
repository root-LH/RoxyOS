#ifndef PAGE_H
#define PAGE_H

#include "types.h"
#include "paging.h"

/*
 * One descriptor per physical frame. refs counts who uses the frame: each
 * page table entry that maps it, the page cache, or the one owner of a
 * kernel allocation. pmm_alloc_frame gives it out with refs = 1,
 * page_get adds a user and pmm_free_frame drops one; the frame is free
 * at 0. A private page with more than one user is copied before a write
 * (kernel/vm.c).
 */
typedef struct page
{
    uint32_t refs;
    uint32_t next;      /* free: next free frame. Cached: next in the hash chain (0 = end) */
    uint32_t index;     /* free: previous free frame. Cached: page number in the object */
    uint32_t flags;     /* PG_* */
    void *owner;        /* PG_CACHED: its vm_object_t. PG_ROOT: the mm_t */
} page_t;

#define PG_RESERVED 0x1     /* not the PMM's: the kernel image, devices, holes */
#define PG_CACHED   0x2     /* in an object (page cache or shared memory) */
#define PG_DIRTY    0x4     /* cached file page: newer than the disk */
#define PG_ROOT     0x8     /* the root table of an address space */
#define PG_USED     0x10    /* cached: looked up since the last reclaim pass */

extern page_t *pmm_pages;

/* Descriptors in pmm_pages. */
uint32_t pmm_frame_limit(void);

static inline page_t *page_of(phys_addr_t phys)
{
    return &pmm_pages[phys / 4096];
}

static inline uint32_t page_frame(const page_t *page)
{
    return (uint32_t)(page - pmm_pages);
}

static inline phys_addr_t page_phys(const page_t *page)
{
    return (phys_addr_t)page_frame(page) * 4096;
}

static inline void *page_data(const page_t *page)
{
    return (void *)P2V(page_phys(page));
}

/* One more user. Interrupts off. */
static inline void page_get(page_t *page)
{
    page->refs++;
}

#endif
