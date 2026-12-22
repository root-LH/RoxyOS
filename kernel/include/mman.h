#ifndef MMAN_H
#define MMAN_H

#include "types.h"
#include "process.h"

/*
 * mmap2(): zeroed memory (MAP_ANONYMOUS) or a regular file from page pgoff,
 * private (writes stay here) or shared (writes reach the file and everyone
 * who maps or reads it; with MAP_ANONYMOUS, the children of fork). Placed
 * at addr with MAP_FIXED (replacing what was there), else at the hint if it
 * is free, else top down in the mmap area (user_layout_t). Returns the
 * address, or -errno (EBADF, EACCES if the descriptor's mode does not allow
 * it, ENODEV for a device or directory, EINVAL, EEXIST, ENOMEM).
 */
long process_mmap(process_t *proc, uaddr_t addr, size_t len, uint32_t prot,
                  uint32_t flags, int fd, uint32_t pgoff);

/* munmap(): unmaps [addr, addr + len) of user space (unmapped pages are skipped). */
long process_munmap(process_t *proc, uaddr_t addr, size_t len);

/*
 * mprotect(): new protection for every page of [addr, addr + len);
 * -ENOMEM (and nothing changed) if any of them is not mapped.
 */
long process_mprotect(process_t *proc, uaddr_t addr, size_t len, uint32_t prot);

/* madvise(): MADV_DONTNEED drops the pages; the pure hints do nothing. */
long process_madvise(process_t *proc, uaddr_t addr, size_t len, int advice);

/*
 * mremap(): resizes the mapping [addr, addr + old_len), in place or, with
 * MREMAP_MAYMOVE, somewhere else. Returns its address or -errno.
 */
long process_mremap(process_t *proc, uaddr_t addr, size_t old_len, size_t new_len, int flags);

/* msync(): MS_SYNC writes what the range's shared file mappings changed. */
long process_msync(process_t *proc, uaddr_t addr, size_t len, int flags);

#endif
