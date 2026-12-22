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
;
; x86-64 프로그램은 syscall 명령으로 들어옴(syscall64_entry). 같은 모양의 프레임을 만들므로
; 그 뒤는 int 0x80과 같은 길이고, 레지스터가 그대로면 sysret으로, 아니면 iretq로 돌아감.
; swapgs는 쓰지 않음: CPU가 하나라 커널 스택을 tss.rsp0에서 바로 읽을 수 있고, 커널은 gs를 쓰지 않음
; (유저의 FS/GS base는 문맥 전환 때만 바뀜, fsgs_load_bases)

extern isr_handler
extern irq_handler
extern syscall_handler
extern signal_deliver
extern scheduler_need_resched
extern scheduler_clear_resched
extern process_reschedule_from_trap
extern tss

; registers_t 안의 위치 (kernel/include/isr.h)
F_R11    equ 64
F_RCX    equ 128
F_INT_NO equ 152
F_RIP    equ 168
F_CS     equ 176
F_RFLAGS equ 184

USER32_CS equ 0x1B
USER_DS   equ 0x23
USER64_CS equ 0x2B

VEC_SYSCALL64 equ 0x100     ; int_no: SYSCALL64_VECTOR, SYSCALL32_VECTOR
VEC_SYSCALL32 equ 0x101

global isr_stub_table
global syscall64_entry
global syscall32_entry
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

; 셀렉터를 다시 넣음: ia32 프로세스의 TLS(gs)는 이때 GDT 6~8번에서 읽힘 (gdt_load_tls).
; fs·gs는 32비트 유저 코드로 돌아갈 때만: 셀렉터를 넣으면 base가 바뀌므로, 64비트 프로세스의
; TLS(FS base MSR)는 커널 안으로 돌아가는 프레임을 꺼낼 때에도 건드리면 안 됨
%macro POP_FRAME 0
    cmp qword [rsp + F_CS], USER32_CS
    jne %%keep_bases
    mov rax, [rsp]
    mov gs, ax
    mov rax, [rsp + 8]
    mov fs, ax
%%keep_bases:
    add rsp, 16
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

syscall_common:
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

    ; sysret은 rip을 rcx에서, rflags를 r11에서 가져옴: syscall로 들어온 64비트 프레임이고 둘이
    ; 그대로일 때만 (exec, 시그널 핸들러, rt_sigreturn, 다른 프로세스의 프레임은 iretq).
    ; 정규 주소가 아닌 rip으로 sysret하면 커널 모드에서 #GP가 나므로 그것도 확인
    cmp qword [rsp + F_INT_NO], VEC_SYSCALL64
    jne .iret
    cmp qword [rsp + F_CS], USER64_CS
    jne .iret
    mov rcx, [rsp + F_RIP]
    cmp rcx, [rsp + F_RCX]
    jne .iret
    mov r11, [rsp + F_RFLAGS]
    cmp r11, [rsp + F_R11]
    jne .iret
    test r11d, 0x10100      ; RF, TF
    jnz .iret
    shr rcx, 47
    jnz .iret

    add rsp, 32             ; gs fs es ds: 64비트 코드에서는 쓰이지 않음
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
    mov rsp, [rsp + 40]     ; int_no err_code rip cs rflags [rsp]
    o64 sysret

.iret:
    POP_FRAME

; ---- syscall 명령 (x86-64 ABI: rax = 번호, rdi rsi rdx r10 r8 r9 = 인자) ----
;
; CPU는 rcx = 돌아갈 rip, r11 = rflags만 남기고 스택은 바꾸지 않음. 인터럽트는 FMASK로 꺼져 있고
; NMI 등은 자기 스택(IST)을 쓰므로, 유저 rsp를 전역 변수에 잠깐 두어도 덮어쓰이지 않음.

%macro SYSCALL_ENTRY 2      ; 유저 CS, int_no
    mov [rel user_rsp], rsp
    mov rsp, [rel tss + 4]  ; tss.rsp0: 지금 프로세스의 커널 스택
    push qword USER_DS
    push qword [rel user_rsp]
    push r11
    push qword %1
    push rcx
    push qword 0
    push qword %2
    PUSH_FRAME
    jmp syscall_common
%endmacro

syscall64_entry:
    SYSCALL_ENTRY USER64_CS, VEC_SYSCALL64

; 32비트 코드에서 부른 syscall (AMD): i386 프로그램은 int 0x80만 쓰므로 -ENOSYS (syscall_handler)
syscall32_entry:
    SYSCALL_ENTRY USER32_CS, VEC_SYSCALL32

; ---- void process_start_asm(registers_t *frame): 첫 프로세스의 프레임으로 들어감 ----

process_start_asm:
    mov rsp, rdi
    POP_FRAME

section .bss

align 8
user_rsp:
    resq 1

section .rodata

align 8
isr_stub_table:
%assign i 0
%rep 32
    dq isr %+ i
%assign i i + 1
%endrep

section .note.GNU-stack noalloc noexec nowrite progbits
