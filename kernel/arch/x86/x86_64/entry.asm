[BITS 64]

; x86-64 커널의 시작점. boot/stage2.asm이 long mode를 켜고 여기로 점프함:
;   - 페이징 켜짐: identity / 0xFFFF800000000000 직접 매핑 / 0xFFFFFFFF80000000 커널 (각각 물리 0~1GB)
;   - CS = 0x18 (Stage2의 64비트 코드), 나머지 세그먼트 = 0x10, 인터럽트 꺼짐, IDT 없음
;   - BSS는 Stage2가 0으로 채워 둠
; kernel_main이 커널의 GDT·IDT·TSS를 올리고(gdt_init, idt_init) 자기 페이지 테이블로 옮김(paging_init)

global _start
global stack_top

extern kernel_main

section .text

_start:
    mov rsp, stack_top
    xor rbp, rbp                ; 스택 추적이 여기서 끝나도록
    call kernel_main

.hang:
    cli
    hlt
    jmp .hang

section .bss

align 16
stack_bottom:
    resb 16384          ; 16KB: 첫 커널 문맥과 인터럽트 (프로세스가 시작되기 전까지)
stack_top:

section .note.GNU-stack noalloc noexec nowrite progbits
