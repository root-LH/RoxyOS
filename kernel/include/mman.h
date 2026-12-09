#ifndef MMAN_H
#define MMAN_H

#include "types.h"
#include "process.h"

/*
 * mmap2(): anonymous private memory (MAP_PRIVATE | MAP_ANONYMOUS), zero
 * filled and mapped at once. Placed at addr with MAP_FIXED (replacing
 * what was there), else at the hint if it is free in the mmap area, else
 * top down in USER_MMAP_BASE..USER_MMAP_END. prot is not enforced. Returns
 * the address, or -errno (ENODEV for a file, EINVAL, ENOMEM).
 */
int32_t process_mmap(process_t *proc, uint32_t addr, uint32_t len, uint32_t prot,
                     uint32_t flags, int fd, uint32_t pgoff);

/* munmap(): unmaps [addr, addr + len) of user space below the stack (unmapped pages are skipped). */
int32_t process_munmap(process_t *proc, uint32_t addr, uint32_t len);

#endif
