[BITS 64]

; 예외·IRQ·시스템 콜(int 0x80) 진입점과 첫 문맥 시작 (x86-64)
;
; 트랩 프레임 = registers_t (kernel/include/isr.h). 낮은 주소부터:
;   gs fs es ds | r15 ~ r8 | rbp rdi rsi rdx rcx rbx rax | int_no err_code | rip cs rflags rsp ss
; pusha가 없으므로 레지스터를 하나씩 저장함. CPU는 프레임을 쌓기 전에 rsp를 16바이트로 맞추고
; 프레임이 208바이트(16의 배수)이므로 C 함수를 부를 때 스택이 정렬되어 있음.
;
; 처리 함수는 이어서 실행할 프레임을 돌려줌: 다른 프로세스의 것이면 rsp를 그쪽으로 바꿔
; 그 커널 스택에서 꺼내고 iretq (문맥 전환 = 프레임 전환, i386과 같은 방식)

extern isr_handler
extern irq_handler
extern syscall_handler
extern signal_deliver
extern scheduler_need_resched
extern scheduler_clear_resched
extern process_reschedule_from_trap

global isr_stub_table
global isr128
global process_start_asm

section .text

%macro PUSH_FRAME 0
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rax, ds
    push rax
    mov rax, es
    push rax
    mov rax, fs
    push rax
    mov rax, gs
    push rax
    cld
%endmacro

; 셀렉터를 다시 넣음: ia32 프로세스의 TLS(gs)는 이때 GDT 6~8번에서 읽힘 (gdt_load_tls)
%macro POP_FRAME 0
    pop rax
    mov gs, ax
    pop rax
    mov fs, ax
    pop rax
    mov es, ax
    pop rax
    mov ds, ax
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16             ; int_no, err_code
    iretq
%endmacro

; ---- CPU 예외 0~31 ----

%macro ISR_NOERR 1
isr%1:
    push qword 0            ; 오류 코드 자리
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
isr%1:
    push qword %1           ; 오류 코드는 CPU가 넣음
    jmp isr_common
%endmacro

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

isr_common:
    PUSH_FRAME
    mov rdi, rsp
    call isr_handler        ; 이어서 실행할 프레임 (사용자 프로세스가 죽었으면 다른 프로세스)
    mov rsp, rax

    ; 돌아갈 프로세스에 보류된 시그널 (kernel/signal.c)
    mov rdi, rsp
    call signal_deliver
    mov rsp, rax

    POP_FRAME

; ---- IRQ 0~15 (PIC가 벡터 32~47로 보냄, kernel/arch/x86/irq.c가 게이트를 등록) ----

%macro IRQ 2
global irq%1
irq%1:
    push qword 0
    push qword %2
    jmp irq_common
%endmacro

IRQ 0, 32
IRQ 1, 33
IRQ 2, 34
IRQ 3, 35
IRQ 4, 36
IRQ 5, 37
IRQ 6, 38
IRQ 7, 39
IRQ 8, 40
IRQ 9, 41
IRQ 10, 42
IRQ 11, 43
IRQ 12, 44
IRQ 13, 45
IRQ 14, 46
IRQ 15, 47

irq_common:
    PUSH_FRAME
    mov rdi, rsp
    call irq_handler
    mov rsp, rax

    mov rdi, rsp
    call signal_deliver
    mov rsp, rax

    POP_FRAME

; ---- 시스템 콜 int 0x80 (i386 ABI: eax = 번호, ebx~ebp = 인자) ----

isr128:
    push qword 0
    push qword 128
    PUSH_FRAME

    mov rdi, rsp
    call syscall_handler

    call scheduler_need_resched
    test eax, eax
    jz .no_resched

    mov rdi, rsp
    call process_reschedule_from_trap
    mov rsp, rax

    call scheduler_clear_resched

.no_resched:
    mov rdi, rsp
    call signal_deliver
    mov rsp, rax

    POP_FRAME

; ---- void process_start_asm(registers_t *frame): 첫 프로세스의 프레임으로 들어감 ----

process_start_asm:
    mov rsp, rdi
    POP_FRAME

section .rodata

align 8
isr_stub_table:
%assign i 0
%rep 32
    dq isr %+ i
%assign i i + 1
%endrep

section .note.GNU-stack noalloc noexec nowrite progbits
