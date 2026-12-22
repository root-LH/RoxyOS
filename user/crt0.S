/*
 * User program entry. The kernel starts the program as Linux does
 * (kernel/elf_loader.c), with the stack pointer at (words of 4 bytes on
 * i386, 8 on x86-64)
 *   word 0              argc
 *   word 1 ...          argv[0], ..., argv[argc - 1], NULL
 *   after argv's NULL   envp[0], ... ("NAME=value"), NULL
 *   after envp's NULL   the auxiliary vector (AT_* pairs, AT_NULL)
 * Sets environ = envp, calls main(argc, argv, envp) and passes its return
 * value to exit(). The FPU needs no setup: the kernel hands each process a
 * clean x87/SSE state on its first floating point instruction.
 *
 * GNU as syntax (gcc on the host, tcc inside RoxyOS). The kernel starts at
 * the ELF entry point, so _start may sit anywhere in .text.
 */

    .text
    .globl _start
    .type _start, @function

_start:
#ifdef __x86_64__
    xor %ebp, %ebp              /* end of frame chain for debuggers */

    mov (%rsp), %rdi            /* argc */
    lea 8(%rsp), %rsi           /* argv */
    lea 16(%rsp,%rdi,8), %rdx   /* envp = argv + argc + 1 */
    mov %rdx, environ(%rip)

    and $-16, %rsp              /* main is called with a 16-byte aligned stack */
    call main

    mov %eax, %edi
    call exit                   /* flushes stdio, then _exit */
#else
    xor %ebp, %ebp              /* end of frame chain for debuggers */

    mov (%esp), %eax            /* argc */
    lea 4(%esp), %ecx           /* argv */
    lea 8(%esp,%eax,4), %edx    /* envp = argv + argc + 1 */
    mov %edx, environ

    and $-16, %esp              /* main is called with a 16-byte aligned stack */
    sub $4, %esp
    push %edx                   /* envp */
    push %ecx                   /* argv */
    push %eax                   /* argc */
    call main

    mov %eax, (%esp)
    call exit                   /* flushes stdio, then _exit */
#endif

1:                              /* exit never returns */
    jmp 1b
