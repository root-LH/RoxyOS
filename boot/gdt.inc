; Stage2가 쓰는 GDT. 커널은 시작하자마자 자기 GDT를 올림 (kernel/arch/x86/gdt.c)
; i386 커널은 CS=0x08, DS=0x10인 상태로 시작한다고 가정하므로 두 선택자의 위치는 그대로 둠

align 8
gdt_start:

gdt_null:
    dq 0

gdt_code:                  ; 0x08: 32비트 코드, base 0, limit 4GB
    dw 0xFFFF          ; Limit Low
    dw 0x0000          ; Base Low
    db 0x00            ; Base Mid
    db 10011010b       ; Access Byte: Present, DPL 0, Code, Readable
    db 11001111b       ; Flags (G=1, D=1) + Limit High
    db 0x00            ; Base High

gdt_data:                  ; 0x10: 데이터, base 0, limit 4GB (long mode에서도 그대로 씀)
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 10010010b
    db 11001111b
    db 0x00

gdt_code64:                ; 0x18: 64비트 코드 (L=1, D=0). base/limit은 long mode에서 무시됨
    dw 0x0000
    dw 0x0000
    db 0x00
    db 10011010b
    db 00100000b
    db 0x00

gdt_end:

gdt_descriptor:
    dw gdt_end - gdt_start - 1
    dd gdt_start

CODE_SEG   equ gdt_code - gdt_start
DATA_SEG   equ gdt_data - gdt_start
CODE64_SEG equ gdt_code64 - gdt_start
