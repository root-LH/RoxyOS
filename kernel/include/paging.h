#ifndef PAGING_H
#define PAGING_H

#include "types.h"

#define PAGE_PRESENT    0x1
#define PAGE_WRITABLE   0x2
#define PAGE_USER       0x4
#define PAGE_PWT        0x8     /* write-through */
#define PAGE_PCD        0x10    /* cache disabled (device registers) */

#define KERNEL_VIRTUAL_BASE 0xC0000000
#define V2P(virt) ((uint32_t)(virt) - KERNEL_VIRTUAL_BASE)
#define P2V(phys) ((uint32_t)(phys) + KERNEL_VIRTUAL_BASE)

/* Physical memory [0, KERNEL_PHYS_MAP_SIZE) is mapped at KERNEL_VIRTUAL_BASE. */
#define KERNEL_PHYS_MAP_SIZE (128 * 1024 * 1024)

#define KERNEL_PDE_START  (KERNEL_VIRTUAL_BASE >> 22)   /* 768 */

/*
 * User address space layout (per process):
 *   [USER_SPACE_START, ...)                ELF segments, then the sbrk heap
 *   [USER_STACK_BOTTOM, USER_SPACE_END)    user stack area (USER_STACK_MAX)
 * 0~4MB is left unmapped so NULL pointer accesses fault.
 * Kernel half: 0xC0000000~ physical map, KERNEL_HEAP_START (memory.h) heap.
 *
 * Only the top USER_STACK_PAGES of the stack are mapped by exec. The rest
 * of the area is mapped a zeroed page at a time when first touched: by a
 * page fault in user mode, or by the kernel copying to/from it.
 */
#define USER_SPACE_START   0x00400000
#define USER_SPACE_END     KERNEL_VIRTUAL_BASE
#define USER_STACK_MAX     (8 * 1024 * 1024)
#define USER_STACK_PAGES   4
#define USER_STACK_TOP     USER_SPACE_END
#define USER_STACK_BOTTOM  (USER_STACK_TOP - USER_STACK_MAX)

/*
 * mmap() area: anonymous mappings are placed top down from a guard page
 * below the stack to USER_MMAP_BASE (Linux i386 uses the same base).
 */
#define USER_MMAP_BASE     0x40000000
#define USER_MMAP_END      (USER_STACK_BOTTOM - 4096)

/* The heap (brk) starts after the ELF image and stops where the mmap area begins. */
#define USER_HEAP_LIMIT    USER_MMAP_BASE

#define PAGE_ALIGN_UP(x)   (((uint32_t)(x) + 4095) & ~4095u)

void paging_init(void);

/*
 * Kernel-half helpers (shared by every process). map_page panics on failure.
 * unmap_page returns the frame that was mapped (0 if none); it does not free it.
 */
void map_page(uint32_t virt_addr, uint32_t phys_addr, uint32_t flags);
uint32_t unmap_page(uint32_t virt_addr);

/* Translates virt in the active directory. Returns 0 and sets *phys, or -1. */
int get_physaddr(uint32_t virt_addr, uint32_t *phys);

/* Page directories are referenced by their kernel virtual address. */
uint32_t *vmm_kernel_directory(void);
uint32_t *vmm_current_directory(void);

/* New directory: kernel half shared with the kernel directory, user half empty. */
uint32_t *vmm_create_address_space(void);

/* New directory whose user half is a private copy of src's (for fork). */
uint32_t *vmm_clone_address_space(uint32_t *src);

/* Frees every user page, user page table and the directory itself. */
void vmm_destroy_address_space(uint32_t *pd);

/* Maps virt -> phys in pd. Returns 0 on success, -1 if out of memory. */
int vmm_map(uint32_t *pd, uint32_t virt, uint32_t phys, uint32_t flags);

/*
 * Removes the mapping for virt and returns the frame it pointed to (0 if it
 * was not mapped). The frame is not freed. An empty user page table is freed.
 */
uint32_t vmm_unmap(uint32_t *pd, uint32_t virt);

/* Translates virt in pd. Returns 0 and sets *phys (with page offset), or -1. */
int vmm_get_physaddr(uint32_t *pd, uint32_t virt, uint32_t *phys);

/* Returns the PTE for virt (0 if no page table / not present). */
uint32_t vmm_get_pte(uint32_t *pd, uint32_t virt);

/*
 * Highest start address of len (page-aligned) unmapped bytes inside
 * [lo, hi) of pd, or 0 if there is no such gap. Page tables that are
 * not there are skipped whole, so a mostly empty area is quick.
 */
uint32_t vmm_find_free(uint32_t *pd, uint32_t lo, uint32_t hi, uint32_t len);

/*
 * Unmaps every page of [start, start + len) (page-aligned) in pd and
 * frees the frames. Unmapped pages are skipped.
 */
void vmm_unmap_range(uint32_t *pd, uint32_t start, uint32_t len);

/* Pages mapped in the user half of pd (all of them are in memory: no swap). */
uint32_t vmm_user_page_count(uint32_t *pd);

/*
 * /proc/<pid>/maps: the first run of mapped user pages at or after
 * *start with the same PAGE_USER / PAGE_WRITABLE bits: [*start, *end)
 * and those bits (with PAGE_PRESENT) in *flags. Returns 0 if none.
 */
int vmm_next_region(uint32_t *pd, uint32_t *start, uint32_t *end, uint32_t *flags);

/* Loads pd into CR3 if it is not already active. */
void vmm_switch(uint32_t *pd);

/*
 * Checks that [addr, addr+len) lies in user space and every page is mapped
 * user-accessible (and writable when write != 0). Returns 1 if OK.
 */
int vmm_user_range_ok(uint32_t *pd, uint32_t addr, uint32_t len, int write);

/*
 * Grows the user stack of pd to cover addr: maps a zeroed, writable page
 * there if addr is in the stack area and not mapped yet. Returns 1 if a
 * page was mapped, 0 if addr is not a missing stack page, -1 if out of memory.
 */
int vmm_grow_stack(uint32_t *pd, uint32_t addr);

/* Returns the length of a NUL-terminated user string (< max), or -1 if invalid. */
int vmm_user_strlen(uint32_t *pd, const char *str, uint32_t max);

/*
 * Copy between the kernel and the user half of pd (which need not be the
 * active directory). Every user page must be mapped user-accessible, and
 * writable for copy_to_user (missing stack pages are grown on the way).
 * Return 0, or -1 if any page is not.
 */
int copy_from_user(uint32_t *pd, void *dst, uint32_t src, uint32_t len);
int copy_to_user(uint32_t *pd, uint32_t dst, const void *src, uint32_t len);

/*
 * Copies a NUL-terminated user string into dst (size bytes). Returns its
 * length, or -1 if a page is not accessible or no NUL fits in size.
 */
int strncpy_from_user(uint32_t *pd, char *dst, uint32_t src, uint32_t size);

#endif
