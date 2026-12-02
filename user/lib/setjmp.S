/*
 * int setjmp(jmp_buf env) / void longjmp(jmp_buf env, int value)
 *
 * jmp_buf (user/include/setjmp.h) holds the callee-saved registers plus the
 * stack pointer and return address of the setjmp call:
 *   [0] ebx  [4] esi  [8] edi  [12] ebp  [16] esp (after return)  [20] eip
 *
 * GNU as syntax (gcc on the host, tcc inside RoxyOS).
 */

    .text
    .globl setjmp
    .type setjmp, @function
    .globl longjmp
    .type longjmp, @function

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
