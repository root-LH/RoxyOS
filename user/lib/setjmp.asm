[BITS 32]

; int setjmp(jmp_buf env) / void longjmp(jmp_buf env, int value)
;
; jmp_buf (user/include/setjmp.h) holds the callee-saved registers plus the
; stack pointer and return address of the setjmp call:
;   [0] ebx  [4] esi  [8] edi  [12] ebp  [16] esp (after return)  [20] eip

global setjmp
global longjmp

section .text

setjmp:
    mov edx, [esp + 4]          ; env
    mov [edx], ebx
    mov [edx + 4], esi
    mov [edx + 8], edi
    mov [edx + 12], ebp
    lea ecx, [esp + 4]          ; esp as the caller sees it after ret
    mov [edx + 16], ecx
    mov ecx, [esp]              ; return address
    mov [edx + 20], ecx
    xor eax, eax
    ret

longjmp:
    mov edx, [esp + 4]          ; env
    mov eax, [esp + 8]          ; value
    test eax, eax
    jnz .restore
    inc eax                     ; setjmp must not appear to return 0
.restore:
    mov ebx, [edx]
    mov esi, [edx + 4]
    mov edi, [edx + 8]
    mov ebp, [edx + 12]
    mov esp, [edx + 16]
    jmp [edx + 20]
