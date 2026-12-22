/*
 * Variable arguments for programs tcc compiles for x86-64: its <stdarg.h>
 * turns va_start and va_arg into calls of these two (gcc has them built
 * in, and i386 needs none). va_list is the one of the x86-64 System V
 * ABI, so a va_list can go between code of the two compilers.
 *
 * tcc begins a variadic function by storing the argument registers below
 * its frame pointer: from fp - 192 the six integer registers (48 bytes),
 * then xmm0~7 (16 bytes each), and at fp - 16 a header with the offsets of
 * the first unnamed argument: gp_offset, fp_offset and where, from fp, the
 * arguments on the stack go on.
 */
#ifdef __x86_64__

typedef struct
{
    unsigned int gp_offset;         /* next integer register in reg_save_area, 48: none left */
    unsigned int fp_offset;         /* next xmm register, 176: none left */
    char *overflow_arg_area;        /* next argument on the stack */
    char *reg_save_area;
} va_state_t;

#define GP_END 48
#define FP_END (GP_END + 8 * 16)

void __va_start(va_state_t *ap, char *fp)
{
    const unsigned int *header = (const unsigned int *)(fp - 16);

    ap->gp_offset = header[0];
    ap->fp_offset = header[1];
    ap->overflow_arg_area = fp + header[2];
    ap->reg_save_area = fp - 16 - FP_END;
}

/* Address of the next argument. kind: 0 integer registers, 1 an xmm register, else the stack. */
void *__va_arg(va_state_t *ap, int kind, int size, int align)
{
    size = (size + 7) & ~7;

    if (kind == 0 && ap->gp_offset + size <= GP_END)
    {
        ap->gp_offset += size;
        return ap->reg_save_area + ap->gp_offset - size;
    }

    if (kind == 1)
    {
        if (ap->fp_offset < FP_END)
        {
            ap->fp_offset += 16;
            return ap->reg_save_area + ap->fp_offset - 16;
        }

        size = 8;
    }

    unsigned long at = (unsigned long)ap->overflow_arg_area;

    /* Only long double and the like are aligned to more than their 8-byte slot. */
    if (align > 8)
        at = (at + align - 1) & -(unsigned long)align;

    ap->overflow_arg_area = (char *)(at + size);

    return (void *)at;
}

#endif
