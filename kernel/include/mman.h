#ifndef MMAN_H
#define MMAN_H

#include "types.h"
#include "process.h"

/*
 * mmap2(): private memory mapped at once: zero filled (MAP_ANONYMOUS), or
 * a copy of a regular file's bytes from page pgoff (the rest of the last
 * page zero). MAP_SHARED only without PROT_WRITE (then it is a copy as
 * well). Placed at addr with MAP_FIXED (replacing what was there), else at
 * the hint if it is free in the mmap area, else top down in
 * USER_MMAP_BASE..USER_MMAP_END. PROT_WRITE decides writable, PROT_NONE
 * makes the pages inaccessible. Returns the address, or -errno (EBADF,
 * EACCES for a write-only fd, ENODEV for a device or directory, EINVAL,
 * ENOMEM, EIO).
 */
int32_t process_mmap(process_t *proc, uint32_t addr, uint32_t len, uint32_t prot,
                     uint32_t flags, int fd, uint32_t pgoff);

/* munmap(): unmaps [addr, addr + len) of user space below the stack (unmapped pages are skipped). */
int32_t process_munmap(process_t *proc, uint32_t addr, uint32_t len);

/*
 * mprotect(): new protection for every page of [addr, addr + len);
 * -ENOMEM (and nothing changed) if any of them is not mapped.
 */
int32_t process_mprotect(process_t *proc, uint32_t addr, uint32_t len, uint32_t prot);

#endif
