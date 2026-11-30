[BITS 32]

; int 0x80 wrappers (cdecl). eax = syscall number (kernel/include/uapi/abi.h),
; ebx/ecx/edx = arguments, result in eax. ebx is callee-saved in the i386
; ABI, so it is saved around the trap (the arguments are then at [esp+8]).
;
; The kernel reports failure as -errno (-4095..-1). SYSCALL turns that into
; the C convention: errno = code, return -1. SYSCALL_RAW passes eax through
; for calls that cannot fail and whose result may look negative (times).

extern errno

%macro TRAP 2               ; number, argument count
    push ebx
    mov eax, %1
%if %2 >= 1
    mov ebx, [esp+8]
%endif
%if %2 >= 2
    mov ecx, [esp+12]
%endif
%if %2 >= 3
    mov edx, [esp+16]
%endif
    int 0x80
    pop ebx
%endmacro

%macro SYSCALL 3            ; name, number, argument count
global %1
%1:
    TRAP %2, %3
    cmp eax, -4095
    jae %%error             ; unsigned: eax in [-4095, -1]
    ret
%%error:
    neg eax
    mov [errno], eax
    mov eax, -1
    ret
%endmacro

%macro SYSCALL_RAW 3
global %1
%1:
    TRAP %2, %3
    ret
%endmacro

section .text

SYSCALL write,      0, 3    ; fd, buf, len
SYSCALL getkey,     1, 0    ; raw key, no echo
SYSCALL open,       2, 2    ; path, flags
SYSCALL read,       3, 3    ; fd, buf, len
SYSCALL close,      4, 1    ; fd
SYSCALL_RAW _exit,      5, 1    ; code (does not return)
SYSCALL sys_sleep,  6, 1    ; ticks
SYSCALL fork,       7, 0
SYSCALL execve,     8, 3    ; path, argv, envp
SYSCALL waitpid,    9, 3    ; pid, &status, options
SYSCALL_RAW getpid,    10, 0
SYSCALL sbrk,      11, 1    ; increment
SYSCALL lseek,     12, 3    ; fd, offset, whence
SYSCALL stat,      13, 2    ; path, &st
SYSCALL kill,      14, 1    ; pid
SYSCALL_RAW yield,     15, 0
SYSCALL_RAW uptime_ms, 16, 0
SYSCALL mkdir,     17, 1    ; path
SYSCALL unlink,    18, 1    ; path
SYSCALL rmdir,     19, 1    ; path
SYSCALL rename,    20, 2    ; old, new
SYSCALL chdir,     21, 1    ; path
SYSCALL sys_getcwd, 22, 2   ; buf, size -> length
SYSCALL getdirent, 23, 2    ; fd, &dirent -> 1 / 0 at the end
SYSCALL fstat,     27, 2    ; fd, &st
SYSCALL dup,       24, 1    ; fd
SYSCALL dup2,      25, 2    ; fd, newfd
SYSCALL pipe,      26, 1    ; int fds[2]
SYSCALL_RAW sys_clock, 28, 0    ; -> seconds since 1970
SYSCALL setpgid,   29, 2    ; pid, pgid (0 = self / own pid)
SYSCALL getpgid,   30, 1    ; pid (0 = self)
SYSCALL tcsetpgrp, 31, 1    ; pgid that gets Ctrl+C (0 = none)
SYSCALL_RAW tcgetpgrp, 32, 0
SYSCALL procinfo,  33, 2    ; slot, &info -> 1 / 0 free / -1 past the end
SYSCALL meminfo,   34, 1    ; &info
SYSCALL statfs,    35, 2    ; path, &info
SYSCALL pciinfo,   36, 2    ; index, &info
SYSCALL reboot,    37, 1    ; REBOOT_RESTART / REBOOT_POWEROFF
SYSCALL sys_isatty, 38, 1   ; fd -> 1, or -1 (ENOTTY, EBADF)
