[org 0x8000]
[bits 16]

; Stage2: 메모리 맵을 모으고 커널 ELF를 읽어 1MB 위에 올린 뒤 커널로 점프
;
;   1. E820 메모리 맵 → 물리 0x9000 (커널의 pmm_init이 읽음)
;   2. A20
;   3. 커널 ELF 파일 전체(디스크 KERNEL_LBA부터 KERNEL_MAX_SECTORS)를 KERNEL_STAGING(16MB)에 읽음.
;      BIOS는 1MB 아래에만 읽을 수 있으므로 32KB씩 READ_BUF로 읽고 unreal mode로 위로 복사
;   4. 보호 모드에서 ELF의 PT_LOAD 세그먼트를 p_paddr(1MB~)로 복사하고 BSS(memsz - filesz)를 0으로
;   5. ELFCLASS32: 보호 모드 그대로, 페이징 없이 진입점의 물리 주소로 점프 (i386 커널)
;      ELFCLASS64: CPUID로 long mode 확인 → PAE + 4단계 페이지 테이블 → EFER.LME → 페이징 →
;                  64비트 코드 세그먼트 → e_entry(가상 주소)로 점프 (x86-64 커널)
;
; long mode 페이지 테이블 (BOOT_PAGE_TABLES, 2MB 페이지로 물리 0~1GB):
;   0x0000000000000000 ~   identity (Stage2 자신이 페이징을 켠 뒤에도 계속 실행되도록)
;   0xFFFF800000000000 ~   물리 메모리 직접 매핑 (커널의 P2V)
;   0xFFFFFFFF80000000 ~   커널 이미지 (-mcmodel=kernel; 물리 1MB → 0xFFFFFFFF80100000)
; 64-1에서 커널이 자기 페이지 테이블을 만들기 전까지 이것을 그대로 씀

%include "boot/layout.inc"

start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti

    mov [boot_drive], dl        ; Stage1이 넘겨준 부팅 드라이브

    ; -------------------
    ; Get Memory Map (e820)
    ; -------------------

    mov di, E820_MAP
    xor ebx, ebx
    xor bp, bp

.e820_loop:
    mov eax, 0x0000E820     ; e820 Magic Number
    mov edx, 0x534D4150
    mov ecx, 20
    int 0x15

    jc .e820_done
    cmp eax, 0x534D4150
    jne .e820_done

    add di, 20
    inc bp

    test ebx, ebx
    jz .e820_done
    jmp .e820_loop

.e820_done:
    mov [E820_COUNT], bp

    ; -------------------
    ; A20 Enable
    ; -------------------

    in al, 0x92
    or al, 2
    out 0x92, al

    ; -------------------
    ; 커널 ELF 파일을 KERNEL_STAGING에 읽음
    ; -------------------

    mov dword [dap.lba], KERNEL_LBA
    mov word [dap.offset], 0
    mov word [dap.segment], READ_BUF_SEG
    mov word [remaining], KERNEL_MAX_SECTORS
    mov dword [dest], KERNEL_STAGING

.load_loop:
    mov ax, [remaining]
    test ax, ax
    jz .load_done

    cmp ax, CHUNK_SECTORS
    jbe .chunk_ok
    mov ax, CHUNK_SECTORS
.chunk_ok:
    mov [dap.count], ax
    call read_lba

    movzx ecx, word [dap.count] ; BIOS가 실제로 읽은 섹터 수
    test ecx, ecx
    jz disk_error
    sub [remaining], cx
    add [dap.lba], ecx

    ; BIOS 호출이 세그먼트 캐시를 바꿨을 수 있으므로 복사할 때마다 unreal mode로 다시 들어감
    shl ecx, 7                  ; 섹터 * 512 / 4 = dword 수
    mov esi, READ_BUF
    mov edi, [dest]
    call enter_unreal           ; 돌아오면 cli 상태
    a32 rep movsd
    sti
    mov [dest], edi
    jmp .load_loop

.load_done:

    ; -------------------
    ; 보호 모드
    ; -------------------

    cli
    lgdt [gdt_descriptor]

    mov eax, cr0
    or eax, 1
    mov cr0, eax

    jmp CODE_SEG:protected_mode

; ------------------------
; DS/ES의 한계를 4GB로 늘리고 리얼 모드로 돌아옴 (unreal mode). cli 상태로 돌아옴
; eax, bx 사용
; ------------------------
enter_unreal:
    cli
    push ds
    push es
    lgdt [gdt_descriptor]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    mov bx, DATA_SEG            ; 보호 모드에서 세그먼트를 읽으면 4GB 한계가 캐시에 남음
    mov ds, bx
    mov es, bx
    and al, 0xFE
    mov cr0, eax
    pop es
    pop ds
    ret

; ------------------------
; DAP에 지정된 섹터를 읽음 (실패 시 3번 재시도)
; ------------------------
read_lba:
    mov bx, [dap.count]     ; 실패 시 BIOS가 count를 바꿀 수 있으므로 보관
    mov di, 3
.retry:
    mov [dap.count], bx
    mov ah, 0x42
    mov dl, [boot_drive]
    mov si, dap
    int 0x13
    jnc .ok

    xor ah, ah              ; 드라이브 리셋 후 재시도
    mov dl, [boot_drive]
    int 0x13
    dec di
    jnz .retry
    jmp disk_error
.ok:
    ret

disk_error:
    mov si, msg_disk
.print:
    lodsb
    or al, al
    jz .halt
    mov ah, 0x0E
    int 10h
    jmp .print
.halt:
    cli
    hlt
    jmp .halt

; ======================================================================
[bits 32]

protected_mode:
    mov ax, DATA_SEG
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    mov ebx, KERNEL_STAGING

    mov esi, msg_not_elf
    cmp dword [ebx], 0x464C457F     ; "\x7FELF"
    jne fail
    cmp byte [ebx + 5], 1           ; little endian
    jne fail

    cmp byte [ebx + 4], 2
    je load_elf64
    cmp byte [ebx + 4], 1
    jne fail

; ---- ELFCLASS32: i386 커널 ----
load_elf32:
    mov esi, msg_bad_machine
    cmp word [ebx + 18], 3          ; EM_386
    jne fail

    mov eax, [ebx + 24]             ; e_entry
    mov [entry], eax
    mov ebp, [ebx + 28]             ; e_phoff
    add ebp, ebx
    movzx edx, word [ebx + 44]      ; e_phnum

.phdr:
    test edx, edx
    jz .loaded
    cmp dword [ebp], 1              ; PT_LOAD
    jne .next

    ; 진입점이 이 세그먼트 안이면 물리 주소로 바꿔 둠 (페이징 없이 점프하므로)
    mov eax, [entry]
    sub eax, [ebp + 8]              ; - p_vaddr
    cmp eax, [ebp + 20]             ; < p_memsz ?
    jae .not_entry
    add eax, [ebp + 12]             ; + p_paddr
    mov [entry_phys], eax
.not_entry:

    push edx
    mov eax, [ebp + 4]              ; p_offset
    mov edi, [ebp + 12]             ; p_paddr
    mov ecx, [ebp + 16]             ; p_filesz
    mov edx, [ebp + 20]             ; p_memsz
    call load_segment
    pop edx

.next:
    movzx eax, word [ebx + 42]      ; e_phentsize
    add ebp, eax
    dec edx
    jmp .phdr

.loaded:
    mov esi, msg_no_entry
    mov eax, [entry_phys]
    test eax, eax
    jz fail
    jmp eax                         ; CS=0x08, DS=0x10, 페이징 꺼짐 (kernel/entry.asm)

; ---- ELFCLASS64: x86-64 커널 ----
load_elf64:
    mov esi, msg_bad_machine
    cmp word [ebx + 18], 62         ; EM_X86_64
    jne fail

    call check_long_mode

    mov eax, [ebx + 24]             ; e_entry (64비트, 가상 주소)
    mov [entry], eax
    mov eax, [ebx + 28]
    mov [entry + 4], eax
    mov ebp, [ebx + 32]             ; e_phoff (하위 32비트면 충분: 파일이 1MB 안)
    add ebp, ebx
    movzx edx, word [ebx + 56]      ; e_phnum

.phdr:
    test edx, edx
    jz .loaded
    cmp dword [ebp], 1              ; PT_LOAD
    jne .next

    mov esi, msg_too_big            ; 물리 주소와 크기는 4GB 안이어야 함
    cmp dword [ebp + 28], 0         ; p_paddr 상위
    jne fail
    cmp dword [ebp + 44], 0         ; p_memsz 상위
    jne fail

    push edx
    mov eax, [ebp + 8]              ; p_offset
    mov edi, [ebp + 24]             ; p_paddr
    mov ecx, [ebp + 32]             ; p_filesz
    mov edx, [ebp + 40]             ; p_memsz
    call load_segment
    pop edx

.next:
    movzx eax, word [ebx + 54]      ; e_phentsize
    add ebp, eax
    dec edx
    jmp .phdr

.loaded:
    call build_page_tables

    mov eax, cr4
    or eax, 1 << 5                  ; PAE
    mov cr4, eax

    mov eax, BOOT_PAGE_TABLES       ; PML4
    mov cr3, eax

    mov ecx, 0xC0000080             ; IA32_EFER
    rdmsr
    or eax, 1 << 8                  ; LME
    wrmsr

    mov eax, cr0
    or eax, 1 << 31                 ; PG: 이 순간 long mode(호환 모드)가 켜짐
    mov cr0, eax

    jmp CODE64_SEG:long_mode

; ------------------------
; 세그먼트 하나를 KERNEL_STAGING + eax(파일 오프셋)에서 edi(물리 주소)로 ecx(filesz)바이트 복사하고,
; edx(memsz)까지 나머지를 0으로 채움. 1MB 아래(BIOS·Stage2·페이지 테이블)나
; KERNEL_STAGING과 겹치면 실패. ebx, ebp 보존
; ------------------------
load_segment:
    mov esi, msg_bad_segment
    cmp ecx, edx                    ; filesz <= memsz
    ja fail
    cmp edi, 0x100000
    jb fail
    push eax
    mov eax, edi
    add eax, edx
    jc fail
    cmp eax, KERNEL_STAGING         ; paddr + memsz <= KERNEL_STAGING
    ja fail
    pop eax
    push eax
    add eax, ecx
    jc fail
    cmp eax, KERNEL_MAX_SECTORS * 512   ; offset + filesz는 읽은 파일 안
    ja fail
    pop eax

    lea esi, [ebx + eax]
    sub edx, ecx                    ; BSS 크기
    rep movsb
    mov ecx, edx
    xor eax, eax
    rep stosb
    ret

; ------------------------
; CPUID로 long mode 지원 확인. 없으면 실패
; ------------------------
check_long_mode:
    mov esi, msg_no_lm

    pushfd                          ; CPUID 명령이 있는지 (EFLAGS.ID를 바꿀 수 있는지)
    pop eax
    mov ecx, eax
    xor eax, 1 << 21
    push eax
    popfd
    pushfd
    pop eax
    push ecx
    popfd
    xor eax, ecx
    jz fail

    push ebx
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb .no
    mov eax, 0x80000001
    cpuid
    test edx, 1 << 29               ; LM
    jz .no
    pop ebx
    ret
.no:
    pop ebx
    jmp fail

; ------------------------
; BOOT_PAGE_TABLES에 PML4, PDPT 2장, PD 1장(2MB 페이지 512개 = 물리 0~1GB)
; ------------------------
PML4      equ BOOT_PAGE_TABLES
PDPT_LOW  equ BOOT_PAGE_TABLES + 0x1000
PDPT_HIGH equ BOOT_PAGE_TABLES + 0x2000
PD        equ BOOT_PAGE_TABLES + 0x3000

build_page_tables:
    mov edi, BOOT_PAGE_TABLES
    mov ecx, 4 * 4096 / 4
    xor eax, eax
    rep stosd

    mov dword [PML4 + 0 * 8], PDPT_LOW | 3        ; 0x0000000000000000 identity
    mov dword [PML4 + 256 * 8], PDPT_LOW | 3      ; 0xFFFF800000000000 직접 매핑
    mov dword [PML4 + 511 * 8], PDPT_HIGH | 3     ; 0xFFFFFFFF80000000 커널
    mov dword [PDPT_LOW + 0 * 8], PD | 3
    mov dword [PDPT_HIGH + 510 * 8], PD | 3

    mov edi, PD
    mov eax, 0x83                   ; Present | Writable | PS(2MB)
    mov ecx, 512
.pd:
    mov [edi], eax
    add eax, 0x200000
    add edi, 8
    loop .pd
    ret

; ------------------------
; esi의 메시지를 화면(두 번째 줄)과 COM1에 쓰고 멈춤
; ------------------------
fail:
    mov edi, 0xB8000 + 160
.char:
    lodsb
    test al, al
    jz .halt
    mov ah, 0x4F                    ; 빨강 바탕 흰 글자
    mov [edi], ax
    add edi, 2

    mov ah, al
    mov dx, 0x3FD                   ; COM1 LSR: 송신 버퍼가 빌 때까지 (한도 있음)
    mov ecx, 100000
.wait:
    in al, dx
    test al, 0x20
    loopz .wait
    mov al, ah
    mov dx, 0x3F8
    out dx, al
    jmp .char
.halt:
    cli
    hlt
    jmp .halt

; ======================================================================
[bits 64]

long_mode:
    mov ax, DATA_SEG
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    mov rax, [rel entry]
    jmp rax                         ; 커널(kernel/arch/x86_64/entry.asm)이 스택을 잡음

; ======================================================================

%include "boot/gdt.inc"

msg_disk        db "Disk Error", 0
msg_not_elf     db "boot: kernel is not a little-endian ELF", 0
msg_bad_machine db "boot: kernel ELF is for another machine", 0
msg_bad_segment db "boot: kernel segment out of range", 0
msg_too_big     db "boot: kernel segment above 4GB", 0
msg_no_entry    db "boot: kernel entry is outside its segments", 0
msg_no_lm       db "boot: this CPU has no long mode (x86-64)", 0

align 4
boot_drive  db 0, 0, 0, 0
remaining   dw 0, 0
dest        dd 0
entry       dq 0
entry_phys  dd 0

dap:
    db 0x10                 ; DAP 크기
    db 0
.count:   dw 0
.offset:  dw 0
.segment: dw 0
.lba:     dq 0

; Stage1은 Stage2를 STAGE2_SECTORS만 읽음. 넘치면 여기서 빌드 에러
times STAGE2_SECTORS * 512 - ($ - $$) db 0
