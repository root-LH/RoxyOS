#ifndef ELF_H
#define ELF_H

#include "types.h"

/* e_ident[] */
#define EI_NIDENT 16

/* Magic */
#define ELFMAG0 0x7F
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'

/* ELF Class */
#define ELFCLASS32 1
#define ELFCLASS64 2

/* Data Encoding */
#define ELFDATA2LSB 1

/* File Type */
#define ET_EXEC 2
#define ET_DYN  3       /* position independent: a shared object, PIE or ld.so */

/* Machine */
#define EM_386    3
#define EM_X86_64 62

/* Version */
#define EV_CURRENT 1

/* Program Header Type */
/* Segment rights */
#define PF_X 0x1
#define PF_W 0x2
#define PF_R 0x4

#define PT_NULL   0
#define PT_LOAD   1
#define PT_INTERP 3     /* dynamically linked: names its interpreter */
#define PT_PHDR   6     /* where the program headers are in memory */
#define PT_GNU_STACK 0x6474e551     /* flags: whether the stack is executable */
#define PT_TLS    7

typedef struct
{
    uint8_t  e_ident[EI_NIDENT];

    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;

    uint32_t e_entry;

    uint32_t e_phoff;
    uint32_t e_shoff;

    uint32_t e_flags;

    uint16_t e_ehsize;

    uint16_t e_phentsize;
    uint16_t e_phnum;

    uint16_t e_shentsize;
    uint16_t e_shnum;

    uint16_t e_shstrndx;

} Elf32_Ehdr;

typedef struct
{
    uint32_t p_type;

    uint32_t p_offset;

    uint32_t p_vaddr;

    uint32_t p_paddr;

    uint32_t p_filesz;

    uint32_t p_memsz;

    uint32_t p_flags;

    uint32_t p_align;

} Elf32_Phdr;

typedef struct
{
    uint8_t  e_ident[EI_NIDENT];

    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;

    uint64_t e_entry;

    uint64_t e_phoff;
    uint64_t e_shoff;

    uint32_t e_flags;

    uint16_t e_ehsize;

    uint16_t e_phentsize;
    uint16_t e_phnum;

    uint16_t e_shentsize;
    uint16_t e_shnum;

    uint16_t e_shstrndx;

} Elf64_Ehdr;

typedef struct
{
    uint32_t p_type;

    uint32_t p_flags;       /* not where Elf32_Phdr has it */

    uint64_t p_offset;

    uint64_t p_vaddr;

    uint64_t p_paddr;

    uint64_t p_filesz;

    uint64_t p_memsz;

    uint64_t p_align;

} Elf64_Phdr;

#endif