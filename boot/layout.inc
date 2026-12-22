; 부팅 디스크와 메모리 배치 (stage1.asm, stage2.asm 공용)

; ---- 디스크 (LBA, 512B 섹터) ----
STAGE2_LBA          equ 1
STAGE2_SECTORS      equ 8           ; Stage2 최대 4KB (0x8000 ~ 0x9000, 그 위는 E820 표)
KERNEL_LBA          equ 16
KERNEL_MAX_SECTORS  equ 2048 - KERNEL_LBA   ; 파일 시스템(섹터 2048~) 앞까지, 약 1MB

; ---- 메모리 (물리) ----
STAGE2_ADDR         equ 0x8000
E820_COUNT          equ 0x9000      ; kernel/include/memory.h E820_COUNT_ADDR
E820_MAP            equ 0x9004
READ_BUF_SEG        equ 0x1000      ; 디스크를 한 번에 32KB씩 여기(0x10000)로 읽고 위로 복사
READ_BUF            equ 0x10000
CHUNK_SECTORS       equ 64          ; 32KB, offset 0이라 64KB 경계를 넘지 않음
KERNEL_STAGING      equ 0x1000000   ; 커널 ELF 파일 전체를 일단 여기(16MB)에 읽음
BOOT_PAGE_TABLES    equ 0x70000     ; long mode용 페이지 테이블 4장 (0x70000 ~ 0x74000)
