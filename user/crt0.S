/*
 * User program entry. The kernel irets here with ESP pointing at
 *   (%esp)     argc
 *   4(%esp)    argv  (NULL-terminated array of strings, see elf_loader.c)
 *   8(%esp)    envp  ("NAME=value" strings, NULL-terminated)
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
    xor %ebp, %ebp              /* end of frame chain for debuggers */

    mov 8(%esp), %eax           /* envp */
    test %eax, %eax
    jz 1f
    mov %eax, environ
1:
    push %eax                   /* envp */
    pushl 8(%esp)               /* argv (esp moved by the push above) */
    pushl 8(%esp)               /* argc (and again) */
    call main

    push %eax
    call exit                   /* flushes stdio, then _exit */

2:                              /* exit never returns */
    jmp 2b
