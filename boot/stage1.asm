[org 0x7C00]
[bits 16]

; ------------------------
; 디스크 레이아웃 (LBA, 512B 섹터)
;   0            : Stage1 (MBR)
;   1 ~ 8        : Stage2 (boot/stage2.asm, 최대 4KB)
;   16 ~ 2047    : 커널 ELF (Stage2가 읽어서 1MB 위에 올림)
;   2048 ~       : 파일 시스템 (RXFS)
; Stage1은 Stage2만 읽고, 커널은 Stage2가 읽음
; ------------------------
%include "boot/layout.inc"

start:

    cli

    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    sti

    ; BIOS가 전달한 부팅 드라이브 번호 저장
    mov [BOOT_DRIVE], dl

    ; ------------------------
    ; INT 13h 확장(LBA) 지원 확인
    ; ------------------------

    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc no_lba
    cmp bx, 0xAA55
    jne no_lba
    test cx, 1              ; bit 0: AH=42h 지원
    jz no_lba

    ; ------------------------
    ; Load Stage2
    ; ------------------------

    mov word [dap.count], STAGE2_SECTORS
    mov word [dap.offset], STAGE2_ADDR
    mov word [dap.segment], 0
    mov dword [dap.lba], STAGE2_LBA
    call read_lba

    mov dl, [BOOT_DRIVE]
    jmp 0x0000:STAGE2_ADDR

; ------------------------
; DAP에 지정된 섹터를 읽음 (실패 시 3번 재시도)
; ------------------------
read_lba:
    mov bx, [dap.count]     ; 실패 시 BIOS가 count를 바꿀 수 있으므로 보관
    mov di, 3
.retry:
    mov [dap.count], bx
    mov ah, 0x42
    mov dl, [BOOT_DRIVE]
    mov si, dap
    int 0x13
    jnc .ok

    xor ah, ah              ; 드라이브 리셋 후 재시도
    mov dl, [BOOT_DRIVE]
    int 0x13
    dec di
    jnz .retry
    jmp disk_error
.ok:
    ret

no_lba:
    mov si, msg_lba
    jmp print_halt

disk_error:
    mov si, msg_disk

print_halt:
    lodsb
    or al, al
    jz .halt
    mov ah, 0x0E
    int 10h
    jmp print_halt
.halt:
    cli
    hlt
    jmp .halt

msg_disk db "Disk Error", 0
msg_lba  db "No LBA", 0

BOOT_DRIVE db 0

align 4
dap:
    db 0x10                 ; DAP 크기
    db 0
.count:   dw 0
.offset:  dw 0
.segment: dw 0
.lba:     dq 0

times 510-($-$$) db 0
dw 0xAA55
