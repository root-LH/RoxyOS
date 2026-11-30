#include "include/elf_loader.h"
#include "include/elf.h"
#include "include/vfs.h"
#include "include/string.h"
#include "include/memory.h"
#include "include/paging.h"
#include "include/process.h"
#include "include/scheduler.h"
#include "include/printk.h"
#include "include/file.h"

#ifndef PF_W
#define PF_W 0x2
#endif

#define PAGE_MASK (~(PAGE_SIZE - 1))

static int elf_check_header(const Elf32_Ehdr *ehdr, uint32_t size)
{
    if (size < sizeof(Elf32_Ehdr))
        return -1;

    if (ehdr->e_ident[0] != ELFMAG0 ||
        ehdr->e_ident[1] != ELFMAG1 ||
        ehdr->e_ident[2] != ELFMAG2 ||
        ehdr->e_ident[3] != ELFMAG3)
        return -1;

    if (ehdr->e_ident[4] != ELFCLASS32 ||
        ehdr->e_ident[5] != ELFDATA2LSB ||
        ehdr->e_version != EV_CURRENT ||
        ehdr->e_machine != EM_386 ||
        ehdr->e_type != ET_EXEC)
        return -1;

    if (ehdr->e_phentsize != sizeof(Elf32_Phdr))
        return -1;

    uint32_t ph_end = ehdr->e_phoff + (uint32_t)ehdr->e_phnum * sizeof(Elf32_Phdr);

    if (ph_end < ehdr->e_phoff || ph_end > size)
        return -1;

    return 0;
}

static int user_range_valid(uint32_t start, uint32_t len, uint32_t limit)
{
    uint32_t end = start + len;

    return end >= start && start >= USER_SPACE_START && end <= limit;
}

/*
 * Makes sure the user page containing virt is mapped in pd and returns its
 * kernel-visible address. Pages shared by two segments are reused, and
 * their rights only ever widen.
 */
static uint8_t *ensure_user_page(uint32_t *pd, uint32_t virt, uint32_t flags)
{
    uint32_t page = virt & PAGE_MASK;
    uint32_t pte = vmm_get_pte(pd, page);

    if (pte)
    {
        if ((pte & flags) != flags)
            vmm_map(pd, page, pte & PAGE_MASK, (pte & 0xFFF) | flags);

        return (uint8_t *)P2V(pte & PAGE_MASK);
    }

    uint32_t frame = (uint32_t)pmm_alloc_frame();

    if (!frame)
        return 0;

    uint8_t *kva = (uint8_t *)P2V(frame);
    memset(kva, 0, PAGE_SIZE);

    if (vmm_map(pd, page, frame, flags) != 0)
    {
        pmm_free_frame((void *)frame);
        return 0;
    }

    return kva;
}

/* Copies (or zero-fills when src == 0) len bytes into the user address space. */
static int copy_to_user_space(uint32_t *pd, uint32_t dst, const uint8_t *src,
                              uint32_t len, uint32_t flags)
{
    while (len > 0)
    {
        uint8_t *page = ensure_user_page(pd, dst, flags);

        if (!page)
            return -1;

        uint32_t offset = dst & (PAGE_SIZE - 1);
        uint32_t chunk = PAGE_SIZE - offset;

        if (chunk > len)
            chunk = len;

        if (src)
        {
            memcpy(page + offset, src, chunk);
            src += chunk;
        }
        /* fresh frames are already zeroed; shared ones get explicit zeros */
        else
        {
            memset(page + offset, 0, chunk);
        }

        dst += chunk;
        len -= chunk;
    }

    return 0;
}

/* Maps every PT_LOAD segment; *image_end is the end of the highest one. */
static int load_segments(uint32_t *pd, const uint8_t *image, uint32_t size,
                         uint32_t *image_end)
{
    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;
    const Elf32_Phdr *phdr = (const Elf32_Phdr *)(image + ehdr->e_phoff);
    int loaded = 0;

    *image_end = USER_SPACE_START;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++)
    {
        const Elf32_Phdr *seg = &phdr[i];

        if (seg->p_type != PT_LOAD || seg->p_memsz == 0)
            continue;

        if (seg->p_filesz > seg->p_memsz)
            return -1;

        if (seg->p_offset + seg->p_filesz < seg->p_offset ||
            seg->p_offset + seg->p_filesz > size)
            return -1;

        /* Segments must stay in user space, below the stack. */
        if (!user_range_valid(seg->p_vaddr, seg->p_memsz, USER_STACK_BOTTOM))
        {
            kprintf("elf: segment %p+%x outside user space\n",
                    (void *)seg->p_vaddr, seg->p_memsz);
            return -1;
        }

        uint32_t flags = PAGE_PRESENT | PAGE_USER;

        if (seg->p_flags & PF_W)
            flags |= PAGE_WRITABLE;

        if (copy_to_user_space(pd, seg->p_vaddr,
                               image + seg->p_offset, seg->p_filesz, flags) != 0)
            return -1;

        if (copy_to_user_space(pd, seg->p_vaddr + seg->p_filesz, 0,
                               seg->p_memsz - seg->p_filesz, flags) != 0)
            return -1;

        if (seg->p_vaddr + seg->p_memsz > *image_end)
            *image_end = seg->p_vaddr + seg->p_memsz;

        loaded++;
    }

    return loaded > 0 ? 0 : -1;
}

static int map_user_stack(uint32_t *pd)
{
    /* The rest of the stack area is mapped when it is first touched. */
    for (uint32_t va = USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE;
         va < USER_STACK_TOP; va += PAGE_SIZE)
    {
        if (!ensure_user_page(pd, va, PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER))
            return -1;
    }

    return 0;
}

/*
 * Copies the strings of vec[0..count) below *sp and stores a
 * NULL-terminated array of their user addresses at array (user address).
 */
static int push_vector(uint32_t *pd, int count, char *const vec[], uint32_t *sp,
                       uint32_t array)
{
    for (int i = 0; i < count; i++)
    {
        uint32_t len = strlen(vec[i]) + 1;

        *sp -= len;

        if (copy_to_user(pd, *sp, vec[i], len) != 0 ||
            copy_to_user(pd, array + i * 4, sp, 4) != 0)
            return -1;
    }

    uint32_t null = 0;

    return copy_to_user(pd, array + count * 4, &null, 4);
}

/*
 * Lays out the arguments and environment at the top of the new stack:
 *
 *   USER_STACK_TOP -> argument and environment strings
 *                     envp[0..envc-1], NULL
 *                     argv[0..argc-1], NULL
 *   esp + 8        -> envp (pointer to the array above)
 *   esp + 4        -> argv
 *   esp            -> argc
 *
 * crt0 calls main(argc, argv, envp) and sets environ = envp. Pages below
 * the mapped top of the stack are grown by copy_to_user as needed.
 */
static int push_args(uint32_t *pd, const exec_args_t *args, uint32_t *esp)
{
    uint32_t total = 0;

    if (args->argc < 0 || args->argc > EXEC_MAX_ARGS ||
        args->envc < 0 || args->envc > EXEC_MAX_ARGS)
        return -1;

    for (int i = 0; i < args->argc; i++)
        total += strlen(args->argv[i]) + 1;

    for (int i = 0; i < args->envc; i++)
        total += strlen(args->envp[i]) + 1;

    if (total > EXEC_MAX_ARGLEN)
        return -1;

    /* Arrays below the strings, then the three words crt0 reads. */
    uint32_t arrays = (USER_STACK_TOP - total) & ~3u;
    uint32_t uenvp = arrays - (args->envc + 1) * 4;
    uint32_t uargv = uenvp - (args->argc + 1) * 4;
    uint32_t sp = USER_STACK_TOP;

    if (push_vector(pd, args->argc, args->argv, &sp, uargv) != 0 ||
        push_vector(pd, args->envc, args->envp, &sp, uenvp) != 0)
        return -1;

    uint32_t frame[3] = { (uint32_t)args->argc, uargv, uenvp };

    sp = (uargv - sizeof(frame)) & ~15u;

    if (copy_to_user(pd, sp, frame, sizeof(frame)) != 0)
        return -1;

    *esp = sp;

    return 0;
}

typedef struct
{
    uint32_t *pd;
    uint32_t entry;
    uint32_t esp;
    uint32_t brk;   /* page-aligned end of the image: start of the heap */
} elf_image_t;

/*
 * A bare program name ("ls") that is not in the working directory is
 * looked up in /bin. Writes the path to use into out[PATH_MAX].
 */
static int resolve_program(const char *path, char *out)
{
    struct stat st;

    if (strchr(path, '/') || (vfs_stat(path, &st) == 0 && st.st_mode == S_IFREG))
    {
        if (strlen(path) >= PATH_MAX)
            return -1;

        strcpy(out, path);
        return 0;
    }

    if (strlen(path) + 5 >= PATH_MAX)
        return -1;

    strcpy(out, "/bin/");
    strcat(out, path);

    return 0;
}

/* Builds a complete new address space for path. Returns 0, or -errno. */
static int elf_load(const char *name, const exec_args_t *args, elf_image_t *out)
{
    char path[PATH_MAX];
    uint8_t *image;
    uint32_t size;
    int result;

    if (resolve_program(name, path) != 0)
        return -ENAMETOOLONG;

    if ((result = vfs_read_all(path, &image, &size)) != 0)
        return result;

    uint32_t *pd = 0;
    uint32_t image_end;

    result = -ENOEXEC;

    if (elf_check_header((const Elf32_Ehdr *)image, size) != 0)
    {
        kprintf("elf: %s is not an i386 ELF executable\n", path);
        goto out;
    }

    uint32_t entry = ((const Elf32_Ehdr *)image)->e_entry;

    if (!user_range_valid(entry, 1, USER_STACK_BOTTOM))
    {
        kprintf("elf: entry %p outside user space\n", (void *)entry);
        goto out;
    }

    result = -ENOMEM;
    pd = vmm_create_address_space();

    if (!pd)
        goto out;

    /* Bad segments, or no memory for them. */
    if (load_segments(pd, image, size, &image_end) != 0 || map_user_stack(pd) != 0)
        goto out;

    result = -E2BIG;

    if (push_args(pd, args, &out->esp) != 0)
        goto out;

    out->pd = pd;
    out->entry = entry;
    out->brk = PAGE_ALIGN_UP(image_end);

    pd = 0;     /* handed to the caller */
    result = 0;

out:
    if (pd)
        vmm_destroy_address_space(pd);

    kfree(image);

    return result;
}

process_t *elf_spawn(const char *path, int argc, char *const argv[])
{
    elf_image_t img;
    exec_args_t args = { argc, argv, 0, 0 };

    if (elf_load(path, &args, &img) != 0)
        return 0;

    process_t *proc = process_create_user(img.pd, img.entry, img.esp);

    if (!proc)
    {
        vmm_destroy_address_space(img.pd);
        return 0;
    }

    process_set_name(proc, path);
    proc->heap_start = proc->brk = img.brk;
    strcpy(proc->cwd, vfs_getcwd());

    if (fd_open_stdio(proc) != 0)
    {
        kprintf("elf: out of open files\n");
        process_kill(proc, -1);     /* no parent yet: reaped right away */
        return 0;
    }

    proc->parent = process_current();

    klog("[elf] %s -> pid %u, entry %p\n", path, proc->pid, (void *)img.entry);

    scheduler_add(proc);

    return proc;
}

int elf_exec(registers_t *frame, const char *path, const exec_args_t *args)
{
    process_t *proc = process_current();
    elf_image_t img;
    int r;

    if (!proc || proc->type != PROCESS_USER)
        return -EPERM;

    /* The old image stays untouched until the new one is fully built. */
    if ((r = elf_load(path, args, &img)) != 0)
        return r;

    uint32_t *old_pd = proc->page_directory;

    proc->page_directory = img.pd;
    vmm_switch(img.pd);
    vmm_destroy_address_space(old_pd);

    proc->heap_start = proc->brk = img.brk;
    process_set_name(proc, path);

    /* The new program starts with a clean FPU on its first use. */
    fpu_release(proc);

    /* Return from this int 0x80 into the new program, registers cleared. */
    frame->edi = frame->esi = frame->ebp = frame->esp = 0;
    frame->ebx = frame->edx = frame->ecx = frame->eax = 0;

    frame->eip = img.entry;
    frame->useresp = img.esp;
    frame->eflags = 0x202;

    klog("[elf] pid %u exec %s, entry %p\n", proc->pid, path, (void *)img.entry);

    return 0;
}
