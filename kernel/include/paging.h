#ifndef PAGING_H
#define PAGING_H

#include "types.h"

#define PAGE_PRESENT    0x1
#define PAGE_WRITABLE   0x2
#define PAGE_USER       0x4
#define PAGE_PWT        0x8     /* write-through */
#define PAGE_PCD        0x10    /* cache disabled (device registers) */
#define PAGE_LARGE      0x80    /* in a table one level up: a 2MB page (x86-64's direct map) */

/*
 * Page tables are walked level by level (PT_LEVELS, PT_ENTRIES per table,
 * 4 KB pages): 2 levels of 1024 32-bit entries on i386, 4 of 512 64-bit
 * ones on x86-64. Level 0 holds the page entries, level PT_LEVELS - 1 is
 * the root. Code outside paging.c sees only the root (pte_t *, "the
 * address space") and the PAGE_* bits of a page entry.
 */
#ifdef __x86_64__

typedef uint64_t pte_t;

/* Not executable: bit 63, or 0 on a CPU without it. */
extern pte_t vmm_nx;
#define PAGE_NX vmm_nx

#define PT_LEVELS   4
#define PT_ENTRIES  512
#define PT_SHIFT(level)     (12 + 9 * (level))
#define PT_INDEX(v, level)  (((uintptr_t)(v) >> PT_SHIFT(level)) & (PT_ENTRIES - 1))
#define PTE_ADDR(e)         ((phys_addr_t)(e) & 0x000FFFFFFFFFF000UL)

/*
 * Two kernel mappings (paging_init; boot/stage2.asm maps the same two for
 * the first 1GB until then):
 *   KERNEL_VIRTUAL_BASE  the kernel image, linked at -2GB (-mcmodel=kernel)
 *   PHYS_MAP_BASE        all physical memory, for P2V (frames, devices)
 * V2P accepts an address in either.
 */
#define KERNEL_VIRTUAL_BASE 0xFFFFFFFF80000000UL
#define PHYS_MAP_BASE       0xFFFF800000000000UL
#define V2P(virt) ((uintptr_t)(virt) >= KERNEL_VIRTUAL_BASE \
                   ? (uintptr_t)(virt) - KERNEL_VIRTUAL_BASE \
                   : (uintptr_t)(virt) - PHYS_MAP_BASE)
#define P2V(phys) ((uintptr_t)(phys) + PHYS_MAP_BASE)

/* The kernel half: root entries 256~511, shared by every address space. */
#define KERNEL_SPACE_START  PHYS_MAP_BASE

/*
 * The PMM manages physical memory below this: 64GB, whose page_t array
 * still fits behind the kernel in the 1GB that boot/stage2.asm maps.
 */
#define PHYS_MEMORY_LIMIT   0x1000000000UL

/* How much the direct map covers: up to the end of RAM below the limit (pmm_init). */
extern phys_addr_t kernel_phys_map_size;
#define KERNEL_PHYS_MAP_SIZE kernel_phys_map_size

#else

typedef uint32_t pte_t;

/* Two-level tables have no such bit: what is readable is executable. */
#define PAGE_NX 0

#define PT_LEVELS   2
#define PT_ENTRIES  1024
#define PT_SHIFT(level)     (12 + 10 * (level))     /* log2 of what one entry of level covers */
#define PT_INDEX(v, level)  (((uintptr_t)(v) >> PT_SHIFT(level)) & (PT_ENTRIES - 1))
#define PTE_ADDR(e)         ((phys_addr_t)(e) & ~(phys_addr_t)0xFFF)

#define KERNEL_VIRTUAL_BASE 0xC0000000
#define V2P(virt) ((uintptr_t)(virt) - KERNEL_VIRTUAL_BASE)
#define P2V(phys) ((uintptr_t)(phys) + KERNEL_VIRTUAL_BASE)

/* Physical memory [0, KERNEL_PHYS_MAP_SIZE) is mapped at KERNEL_VIRTUAL_BASE. */
#define KERNEL_PHYS_MAP_SIZE (128 * 1024 * 1024)

#define KERNEL_SPACE_START  KERNEL_VIRTUAL_BASE
#define PHYS_MEMORY_LIMIT   KERNEL_PHYS_MAP_SIZE

#endif

/* First root entry of the kernel half, which every address space shares (768 / 256). */
#define KERNEL_ROOT_FIRST PT_INDEX(KERNEL_SPACE_START, PT_LEVELS - 1)

/*
 * User address space layout (per process, user_layout_t):
 *   [USER_SPACE_START, ...)     ELF segments, then the sbrk heap (up to mmap_base)
 *   [mmap_base, mmap_end)       mmap area, filled top down
 *   [stack_bottom, end)         user stack area (USER_STACK_MAX)
 * 0~4MB is left unmapped so NULL pointer accesses fault.
 * Kernel half: KERNEL_SPACE_START~ physical map, KERNEL_HEAP_START (memory.h) heap.
 *
 * Pages get their memory when they are first touched, by the program or by
 * the kernel copying to or from them (vm.h).
 */
#define USER_SPACE_START   0x00400000
#define USER_STACK_MAX     (8 * 1024 * 1024)

/*
 * The rest depends on the ABI of the program: an i386 one ends at 3GB on
 * the i386 kernel and, as on Linux, two pages short of 4GB on the x86-64
 * kernel (so no user address is near the -4095..-1 range of system call
 * errors); an x86-64 one has the whole lower half but its last page (a
 * syscall instruction at the very end would return to a non-canonical
 * address).
 */
typedef struct
{
    uaddr_t end;            /* first address past user space = top of the stack */
    uaddr_t stack_bottom;   /* end - USER_STACK_MAX */
    uaddr_t mmap_base;      /* also where the heap (brk) must stop */
    uaddr_t mmap_end;       /* a guard page below the stack */
    uaddr_t dyn_base;       /* where a position-independent program is loaded */
} user_layout_t;

#define PAGE_ALIGN_UP(x)   (((uintptr_t)(x) + 4095) & ~(uintptr_t)4095)

void paging_init(void);

/* Whether the kernel runs on its own page tables yet (P2V then reaches every frame). */
int paging_ready(void);

/*
 * Kernel-half helpers (shared by every process). map_page panics on failure.
 * unmap_page returns the frame that was mapped (0 if none); it does not free it.
 */
void map_page(uintptr_t virt, phys_addr_t phys, pte_t flags);
phys_addr_t unmap_page(uintptr_t virt);

/* Translates virt in the active address space. Returns 0 and sets *phys, or -1. */
int get_physaddr(uintptr_t virt, phys_addr_t *phys);

/* Address spaces are referenced by the kernel virtual address of their root table. */
pte_t *vmm_kernel_directory(void);
pte_t *vmm_current_directory(void);

/*
 * New address space (vm.c): kernel half shared with the kernel's, user half
 * empty. native: laid out for an x86-64 program (x86-64 kernel only).
 */
pte_t *vmm_create_address_space(int native);

/* Only its root table, and freeing that with all user page tables and the pages' references. */
pte_t *vmm_create_root(int native);
void vmm_free_root(pte_t *pd);

/* The user half's layout, set when pd was created. */
const user_layout_t *vmm_layout(const pte_t *pd);
int vmm_is_native(const pte_t *pd);

/* New address space with src's mappings, for fork: private pages are copied when either side writes. */
pte_t *vmm_clone_address_space(pte_t *src);

/* Drops every mapping, user page table and the root itself. */
void vmm_destroy_address_space(pte_t *pd);

/* Maps virt -> phys in pd. Returns 0 on success, -1 if out of memory. */
int vmm_map(pte_t *pd, uintptr_t virt, phys_addr_t phys, pte_t flags);

/*
 * Removes the mapping for virt and returns the frame it pointed to (0 if it
 * was not mapped). The frame is not freed. An empty user page table is freed.
 */
phys_addr_t vmm_unmap(pte_t *pd, uintptr_t virt);

/* Translates virt in pd. Returns 0 and sets *phys (with page offset), or -1. */
int vmm_get_physaddr(pte_t *pd, uintptr_t virt, phys_addr_t *phys);

/* Returns the page entry for virt (0 if no page table / not present). */
pte_t vmm_get_pte(pte_t *pd, uintptr_t virt);

/*
 * The first present page entry at or after *va and below end; *va is
 * moved to its address. Missing tables are skipped whole. 0 if none.
 */
pte_t *vmm_next_page(pte_t *pd, uintptr_t *va, uintptr_t end);

/* After changing entries directly: forgets what the TLB holds of pd, or of one page. */
void vmm_flush(pte_t *pd);
void vmm_flush_page(pte_t *pd, uintptr_t virt);

/*
 * Unmaps every page of [start, start + len) (page-aligned) in pd and
 * drops their references to the frames. Unmapped pages are skipped.
 */
void vmm_unmap_range(pte_t *pd, uaddr_t start, size_t len);

/* Pages of the user half of pd that are in memory now. */
size_t vmm_user_page_count(pte_t *pd);

/* Loads pd into CR3 if it is not already active. */
void vmm_switch(pte_t *pd);

/*
 * Checks that a user program could read (or write) all of [addr, addr+len),
 * bringing its pages in. Returns 1 if OK.
 */
int vmm_user_range_ok(pte_t *pd, uaddr_t addr, size_t len, int write);

/*
 * Copy between the kernel and the user half of pd (which need not be the
 * active address space), with the program's own rights; missing pages are
 * brought in on the way, which may sleep. Return 0, or -1 if a page is not
 * accessible (some bytes may have been copied).
 */
int copy_from_user(pte_t *pd, void *dst, uaddr_t src, size_t len);
int copy_to_user(pte_t *pd, uaddr_t dst, const void *src, size_t len);

/*
 * Copies a NUL-terminated user string into dst (size bytes). Returns its
 * length, or -1 if a page is not accessible or no NUL fits in size.
 */
int strncpy_from_user(pte_t *pd, char *dst, uaddr_t src, size_t size);

#endif
