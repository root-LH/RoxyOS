[bits 32]

global load_page_directory
global enable_paging

; void load_page_directory(pte_t *root_phys)  -- the root table's physical address
load_page_directory:
    push ebp
    mov ebp, esp
    mov eax, [ebp + 8]
    mov cr3, eax
    mov esp, ebp
    pop ebp
    ret

; void enable_paging(void)
; PG, and WP so the kernel too faults on a read-only page: user memory is
; written only through the physical map (copy_to_user), after checking
; the page is user-writable.
enable_paging:
    push ebp
    mov ebp, esp
    mov eax, cr0
    or eax, 0x80010000                      ; CR0.PG | CR0.WP
    mov cr0, eax
    mov esp, ebp
    pop ebp
    ret