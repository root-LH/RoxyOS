[BITS 32]

; User program entry. The kernel irets here with ESP pointing at
;   [esp]     argc
;   [esp + 4] argv  (NULL-terminated array of strings, see elf_loader.c)
;   [esp + 8] envp  ("NAME=value" strings, NULL-terminated)
; Sets environ = envp, calls main(argc, argv, envp) and passes its return
; value to exit(). The FPU needs no setup: the kernel hands each process a
; clean x87/SSE state on its first floating point instruction.

global _start
extern main
extern exit
extern environ

; nasm makes unknown sections non-executable data; ld merges this one into
; .text anyway (user/linker.ld), but tcc keeps it as its own section.
section .text.start progbits alloc exec nowrite align=16

_start:
    xor ebp, ebp            ; end of frame chain for debuggers

    mov eax, [esp + 8]      ; envp
    test eax, eax
    jz .no_env
    mov [environ], eax
.no_env:

    push eax                ; envp
    push dword [esp + 8]    ; argv (esp moved by the push above)
    push dword [esp + 8]    ; argc (and again)
    call main

    push eax
    call exit               ; flushes stdio, then _exit

.hang:                      ; exit never returns
    jmp .hang
