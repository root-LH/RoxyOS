#ifndef TYPES_H
#define TYPES_H

typedef unsigned char       uint8_t;
typedef unsigned short      uint16_t;
typedef unsigned int        uint32_t;
typedef unsigned long long  uint64_t;

typedef signed char         int8_t;
typedef signed short        int16_t;
typedef signed int          int32_t;
typedef signed long long    int64_t;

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