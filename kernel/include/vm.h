#ifndef VM_H
#define VM_H

#include "types.h"
#include "paging.h"
#include "pagecache.h"

/*
 * User memory: what an address space contains (vma_t), as opposed to what
 * its page tables have right now (paging.h). mmap, brk and exec only add
 * mappings; a page gets its frame when it is first touched (vm_fault), by
 * the program or by the kernel copying to or from it:
 *
 *   - anonymous memory: a zeroed frame
 *   - a file: its page in the page cache, read from the disk if need be
 *   - a write to a private page others use too (the cache, or the other
 *     side of a fork): a copy of it (copy-on-write)
 *
 * Mappings change with interrupts off only. A fault that has to wait for
 * the disk starts over afterwards, since anything may have changed.
 */
typedef struct vma
{
    struct vma *next;       /* by address; they never overlap */
    uaddr_t start, end;
    uint32_t prot;          /* PROT_* */
    uint32_t flags;         /* VMA_* */
    vm_object_t *obj;       /* 0 = private anonymous memory */
    uint32_t pgoff;         /* page of obj at start */
} vma_t;

#define VMA_SHARED  0x1     /* writes go to obj */
#define VMA_NOWRITE 0x2     /* shared, of a file opened read-only: PROT_WRITE is refused */
#define VMA_STACK   0x4
#define VMA_HEAP    0x8     /* the brk heap */
#define VMA_SIGPAGE 0x10    /* the page with the i386 signal return code */

/* One address space; found from its root table (vm_of). */
typedef struct mm
{
    struct mm *next;
    pte_t *pd;
    vma_t *vmas;
    vm_object_t *exe;       /* the running program: it cannot be written meanwhile */
    int read_implies_exec;  /* an i386 program from before PT_GNU_STACK: all memory is executable */
    uaddr_t sigpage;        /* i386: code that calls sigreturn and rt_sigreturn */
} mm_t;

/* Offsets of the two in the signal page. */
#define SIGPAGE_SIGRETURN    0
#define SIGPAGE_RT_SIGRETURN 16

mm_t *vm_of(const pte_t *pd);

/*
 * Maps [start, start + len) (page-aligned, below the end of user space),
 * replacing what is there. On success the mapping takes over the caller's
 * use of obj. Returns 0 or -ENOMEM.
 */
int vm_map(pte_t *pd, uaddr_t start, size_t len, uint32_t prot, uint32_t flags,
           vm_object_t *obj, uint32_t pgoff);

/* Unmaps [start, start + len); holes are fine. Returns 0 or -ENOMEM. */
int vm_unmap(pte_t *pd, uaddr_t start, size_t len);

/* New protection. -ENOMEM if part of the range is not mapped, -EACCES (VMA_NOWRITE). */
int vm_protect(pte_t *pd, uaddr_t start, size_t len, uint32_t prot);

/*
 * mremap(): the mapping at [start, start + len), which must be one, becomes
 * new_len long; at `to`, which is start or a free place. Its pages move
 * along. Returns 0, -EFAULT or -ENOMEM.
 */
int vm_extend(pte_t *pd, uaddr_t start, size_t len, uaddr_t to, size_t new_len);

/* madvise(MADV_DONTNEED): the pages go; private memory reads as new again. -ENOMEM for a hole. */
int vm_discard(pte_t *pd, uaddr_t start, size_t len);

/* msync(): writes the files mapped shared in the range. 0, -ENOMEM for a hole, or -EIO. */
int vm_sync(pte_t *pd, uaddr_t start, size_t len, int write);

/* Highest start of len free bytes in [lo, hi), or 0. */
uaddr_t vm_find_free(pte_t *pd, uaddr_t lo, uaddr_t hi, size_t len);

/* The first mapping that ends after addr, or 0. Interrupts off. */
vma_t *vm_find(pte_t *pd, uaddr_t addr);

/* Pages mapped, touched or not. */
size_t vm_page_count(pte_t *pd);

/*
 * Makes the page at addr usable for access (PROT_READ, PROT_WRITE or
 * PROT_EXEC). Returns 0, -EFAULT (nothing mapped there), -EACCES (not
 * allowed), -ENXIO (past the end of the file), -EIO or -ENOMEM. May sleep,
 * also when called with interrupts off, except between vm_nosleep_begin
 * and _end: there a page that must be read from the disk gives -EFAULT.
 */
int vm_fault(pte_t *pd, uaddr_t addr, uint32_t access);
uint32_t vm_nosleep_begin(void);        /* turns interrupts off, returns the old flags */
void vm_nosleep_end(uint32_t flags);

/* Writes to private memory whatever its protection (src 0 = zeros), for the program loader. 0 or -errno. */
int vm_poke(pte_t *pd, uaddr_t addr, const void *src, size_t len);

/* Maps the signal page (vm.h) into a new i386 address space. Returns 0 or -ENOMEM. */
int vm_map_sigpage(pte_t *pd);

/*
 * What a futex at addr is known by: memory that is shared between
 * processes gives the same key in each. Interrupts off.
 */
void vm_futex_key(pte_t *pd, uaddr_t addr, const void **space, uaddr_t *key);

/* ---- For the page cache (interrupts off) ---- */

/* Unmaps the pages of obj from page `from` on, everywhere. */
void vm_unmap_object(vm_object_t *obj, uint32_t from);

/* Makes page index of obj read-only in every shared mapping. */
void vm_write_protect(vm_object_t *obj, uint32_t index);

#endif
