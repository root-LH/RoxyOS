/*
 * int setjmp(jmp_buf env) / void longjmp(jmp_buf env, int value)
 *
 * jmp_buf (user/include/setjmp.h) holds the callee-saved registers plus the
 * stack pointer and return address of the setjmp call:
 *   i386:   ebx, esi, edi, ebp, esp (after return), eip
 *   x86-64: rbx, rbp, r12, r13, r14, r15, rsp (after return), rip
 *
 * GNU as syntax (gcc on the host, tcc inside RoxyOS).
 */

    .text
    .globl setjmp
    .type setjmp, @function
    .globl longjmp
    .type longjmp, @function

#ifdef __x86_64__
setjmp:                         /* rdi = env */
    mov %rbx, (%rdi)
    mov %rbp, 8(%rdi)
    mov %r12, 16(%rdi)
    mov %r13, 24(%rdi)
    mov %r14, 32(%rdi)
    mov %r15, 40(%rdi)
    lea 8(%rsp), %rdx           /* rsp as the caller sees it after ret */
    mov %rdx, 48(%rdi)
    mov (%rsp), %rdx            /* return address */
    mov %rdx, 56(%rdi)
    xor %eax, %eax
    ret

longjmp:                        /* rdi = env, esi = value */
    mov %esi, %eax
    test %eax, %eax
    jnz 1f
    inc %eax                    /* setjmp must not appear to return 0 */
1:
    mov (%rdi), %rbx
    mov 8(%rdi), %rbp
    mov 16(%rdi), %r12
    mov 24(%rdi), %r13
    mov 32(%rdi), %r14
    mov 40(%rdi), %r15
    mov 48(%rdi), %rsp
    mov 56(%rdi), %rdx
    jmp *%rdx
#else
setjmp:
    mov 4(%esp), %edx           /* env */
    mov %ebx, (%edx)
    mov %esi, 4(%edx)
    mov %edi, 8(%edx)
    mov %ebp, 12(%edx)
    lea 4(%esp), %ecx           /* esp as the caller sees it after ret */
    mov %ecx, 16(%edx)
    mov (%esp), %ecx            /* return address */
    mov %ecx, 20(%edx)
    xor %eax, %eax
    ret

longjmp:
    mov 4(%esp), %edx           /* env */
    mov 8(%esp), %eax           /* value */
    test %eax, %eax
    jnz 1f
    inc %eax                    /* setjmp must not appear to return 0 */
1:
    mov (%edx), %ebx
    mov 4(%edx), %esi
    mov 8(%edx), %edi
    mov 12(%edx), %ebp
    mov 16(%edx), %esp
    jmp *20(%edx)
#endif
