#ifndef TYPES_H
#define TYPES_H

/*
 * The compiler's own definitions, so these agree with <stdint.h> (which
 * some headers include) on both targets: uint64_t is unsigned long long
 * on i386 but unsigned long on x86-64.
 */
typedef __UINT8_TYPE__      uint8_t;
typedef __UINT16_TYPE__     uint16_t;
typedef __UINT32_TYPE__     uint32_t;
typedef __UINT64_TYPE__     uint64_t;

typedef __INT8_TYPE__       int8_t;
typedef __INT16_TYPE__      int16_t;
typedef __INT32_TYPE__      int32_t;
typedef __INT64_TYPE__      int64_t;

/* Pointer-sized: 32 bits now, 64 bits in the x86-64 kernel (ROADMAP 64-P). */
typedef __SIZE_TYPE__       size_t;
typedef __PTRDIFF_TYPE__    ssize_t;
typedef __UINTPTR_TYPE__    uintptr_t;
typedef __INTPTR_TYPE__     intptr_t;

/*
 * A user-space virtual address: what system calls receive and what is
 * passed to copy_from_user / copy_to_user. Never dereferenced directly.
 * An ia32 process's 32-bit pointers are zero-extended into one.
 */
typedef uintptr_t           uaddr_t;

/* A physical address (frames from the PMM, DMA, page table entries). */
typedef uintptr_t           phys_addr_t;

#endif