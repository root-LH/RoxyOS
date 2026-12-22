#include "include/random.h"
#include "include/elf_loader.h"
#include "include/elf.h"
#include "include/vfs.h"
#include "include/procfs.h"
#include "include/string.h"
#include "include/memory.h"
#include "include/paging.h"
#include "include/process.h"
#include "include/scheduler.h"
#include "include/printk.h"
#include "include/file.h"
#include "include/pit.h"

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
        (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN))
        return -1;

    if (ehdr->e_phentsize != sizeof(Elf32_Phdr))
        return -1;

    uint32_t ph_end = ehdr->e_phoff + (uint32_t)ehdr->e_phnum * sizeof(Elf32_Phdr);

    if (ph_end < ehdr->e_phoff || ph_end > size)
        return -1;

    return 0;
}

static int user_range_valid(uaddr_t start, size_t len, uaddr_t limit)
{
    uaddr_t end = start + len;

    return end >= start && start >= USER_SPACE_START && end <= limit;
}

/*
 * Makes sure the user page containing virt is mapped in pd and returns its
 * kernel-visible address. Pages shared by two segments are reused, and
 * their rights only ever widen.
 */
static uint8_t *ensure_user_page(pte_t *pd, uaddr_t virt, uint32_t flags)
{
    uaddr_t page = virt & PAGE_MASK;
    pte_t pte = vmm_get_pte(pd, page);

    if (pte)
    {
        if ((pte & flags) != flags)
            vmm_map(pd, page, PTE_ADDR(pte), (pte & 0xFFF) | flags);

        return (uint8_t *)P2V(PTE_ADDR(pte));
    }

    phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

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
static int copy_to_user_space(pte_t *pd, uaddr_t dst, const uint8_t *src,
                              size_t len, uint32_t flags)
{
    while (len > 0)
    {
        uint8_t *page = ensure_user_page(pd, dst, flags);

        if (!page)
            return -1;

        size_t offset = dst & (PAGE_SIZE - 1);
        size_t chunk = PAGE_SIZE - offset;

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

/*
 * The page range the PT_LOAD segments ask for: [*lo, *hi) in the file's
 * own addresses. Fails if there is none.
 */
static int load_span(const uint8_t *image, uint32_t *lo, uint32_t *hi)
{
    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;
    const Elf32_Phdr *phdr = (const Elf32_Phdr *)(image + ehdr->e_phoff);

    *lo = 0xFFFFFFFF;
    *hi = 0;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++)
    {
        const Elf32_Phdr *seg = &phdr[i];

        if (seg->p_type != PT_LOAD || seg->p_memsz == 0)
            continue;

        uint32_t end = seg->p_vaddr + seg->p_memsz;

        if (end < seg->p_vaddr)
            return -1;

        if ((seg->p_vaddr & PAGE_MASK) < *lo)
            *lo = seg->p_vaddr & PAGE_MASK;

        if (end > *hi)
            *hi = end;
    }

    if (*hi == 0)
        return -1;

    *hi = PAGE_ALIGN_UP(*hi);

    return *hi > *lo ? 0 : -1;
}

/*
 * Maps every PT_LOAD segment, moved by bias (0 for a fixed-address
 * program); *image_end is the end of the highest one.
 */
static int load_segments(pte_t *pd, const uint8_t *image, uint32_t size,
                         uaddr_t bias, uaddr_t *image_end)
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

        uaddr_t vaddr = seg->p_vaddr + bias;

        /* Segments must stay in user space, below the stack. */
        if (!user_range_valid(vaddr, seg->p_memsz, USER_STACK_BOTTOM))
        {
            kprintf("elf: segment %p+%x outside user space\n",
                    (void *)vaddr, seg->p_memsz);
            return -1;
        }

        uint32_t flags = PAGE_PRESENT | PAGE_USER;

        if (seg->p_flags & PF_W)
            flags |= PAGE_WRITABLE;

        if (copy_to_user_space(pd, vaddr, image + seg->p_offset, seg->p_filesz, flags) != 0)
            return -1;

        if (copy_to_user_space(pd, vaddr + seg->p_filesz, 0,
                               seg->p_memsz - seg->p_filesz, flags) != 0)
            return -1;

        if (vaddr + seg->p_memsz > *image_end)
            *image_end = vaddr + seg->p_memsz;

        loaded++;
    }

    return loaded > 0 ? 0 : -1;
}

static int map_user_stack(pte_t *pd)
{
    /* The rest of the stack area is mapped when it is first touched. */
    for (uaddr_t va = USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE;
         va < USER_STACK_TOP; va += PAGE_SIZE)
    {
        if (!ensure_user_page(pd, va, PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER))
            return -1;
    }

    return 0;
}

/* Copies len bytes below *sp; returns the user address of the copy, 0 on failure. */
static uaddr_t push_bytes(pte_t *pd, uaddr_t *sp, const void *data, size_t len)
{
    *sp -= len;

    return copy_to_user(pd, *sp, data, len) == 0 ? *sp : 0;
}

static uaddr_t push_string(pte_t *pd, uaddr_t *sp, const char *str)
{
    return push_bytes(pd, sp, str, strlen(str) + 1);
}

static uint32_t cpuid_edx(void)
{
    uint32_t eax = 1, ebx, ecx, edx;

    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));

    return edx;
}

/* What the new program needs to know about its image, for the auxiliary vector. */
typedef struct
{
    const char *path;           /* AT_EXECFN */
    uaddr_t entry;              /* the program's own entry point (AT_ENTRY) */
    uaddr_t base;               /* where the interpreter was loaded (AT_BASE), 0 = none */
    uaddr_t phdr;               /* user address of the program headers, 0 = not loaded */
    const void *phdr_data;      /* the headers in the file, copied to the stack if phdr is 0 */
    uint32_t phnum;
} start_info_t;

/* Most (type, value) pairs push_args puts in the auxiliary vector, AT_NULL included. */
#define AUXV_MAX 20

/*
 * Lays out the start of the new program as Linux i386 does:
 *
 *   USER_STACK_TOP -> path, argument and environment strings, "i686",
 *                     16 random bytes (and the program headers if no
 *                     loaded segment holds them)
 *                     auxv: (AT_*, value) pairs, AT_NULL
 *                     envp[0..envc-1], NULL
 *                     argv[0..argc-1], NULL
 *   esp            -> argc                 (esp is 16-byte aligned)
 *
 * crt0 finds argv at esp + 4 and envp after argv's NULL. Pages below the
 * mapped top of the stack are grown by copy_to_user as needed.
 */
static int push_args(pte_t *pd, const exec_args_t *args, const start_info_t *info,
                     uaddr_t *esp, uaddr_t *arg_start, uaddr_t *arg_end)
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

    /* argc, argv, envp and auxv are 32-bit words: the i386 ABI's (an ia32 process's) layout. */
    uint32_t nwords = 1 + (args->argc + 1) + (args->envc + 1) + 2 * AUXV_MAX;
    uint32_t *words = kmalloc(nwords * 4);

    if (!words)
        return -1;

    uaddr_t sp = USER_STACK_TOP;
    uint32_t *argv = words + 1;
    uint32_t *envp = argv + args->argc + 1;
    uint32_t *auxv = envp + args->envc + 1;
    uint8_t random[16];
    int result = -1;

    uaddr_t execfn = push_string(pd, &sp, info->path);

    /* Last first, so argv[0] "\0" argv[1] ... lie in order (/proc/<pid>/cmdline). */
    *arg_end = sp;

    for (int i = args->argc - 1; i >= 0; i--)
        if (!(argv[i] = push_string(pd, &sp, args->argv[i])))
            goto out;

    *arg_start = sp;

    for (int i = 0; i < args->envc; i++)
        if (!(envp[i] = push_string(pd, &sp, args->envp[i])))
            goto out;

    uaddr_t platform = push_string(pd, &sp, "i686");

    sp &= ~(uaddr_t)15;
    random_get(random, sizeof(random));

    uaddr_t random_at = push_bytes(pd, &sp, random, sizeof(random));
    uaddr_t phdr = info->phdr;

    if (!phdr)
        phdr = push_bytes(pd, &sp, info->phdr_data, info->phnum * sizeof(Elf32_Phdr));

    if (!execfn || !platform || !random_at || !phdr)
        goto out;

    words[0] = (uint32_t)args->argc;
    argv[args->argc] = 0;
    envp[args->envc] = 0;

    int n = 0;

#define AUX(type, value) (auxv[n++] = (type), auxv[n++] = (value))
    AUX(AT_PHDR, phdr);
    AUX(AT_PHENT, sizeof(Elf32_Phdr));
    AUX(AT_PHNUM, info->phnum);
    AUX(AT_PAGESZ, PAGE_SIZE);
    AUX(AT_BASE, info->base);
    AUX(AT_FLAGS, 0);
    AUX(AT_ENTRY, info->entry);
    AUX(AT_UID, 0);
    AUX(AT_EUID, 0);
    AUX(AT_GID, 0);
    AUX(AT_EGID, 0);
    AUX(AT_SECURE, 0);
    AUX(AT_HWCAP, cpuid_edx());
    AUX(AT_CLKTCK, 100);           /* Linux USER_HZ: what times() would count in */
    AUX(AT_PLATFORM, platform);
    AUX(AT_RANDOM, random_at);
    AUX(AT_EXECFN, execfn);
    AUX(AT_NULL, 0);
#undef AUX

    uint32_t used = (uint32_t)(auxv + n - words) * 4;

    sp = (sp - used) & ~(uaddr_t)15;

    if (copy_to_user(pd, sp, words, used) != 0)
        goto out;

    *esp = sp;
    result = 0;

out:
    kfree(words);
    return result;
}

typedef struct
{
    pte_t *pd;
    uaddr_t entry;
    uaddr_t esp;
    uaddr_t brk;    /* page-aligned end of the image: start of the heap */
    uaddr_t arg_start, arg_end;    /* the argv strings on the stack */
    char exe[PATH_MAX];     /* absolute path (/proc/self/exe) */
} elf_image_t;

/*
 * The interpreter a dynamically linked program names (PT_INTERP), copied
 * to out[PATH_MAX]. Returns 1 if there is one, 0 if not, -1 if it is bad.
 */
static int find_interp(const uint8_t *image, uint32_t size, char *out)
{
    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;
    const Elf32_Phdr *ph = (const Elf32_Phdr *)(image + ehdr->e_phoff);

    for (uint16_t i = 0; i < ehdr->e_phnum; i++)
    {
        if (ph[i].p_type != PT_INTERP)
            continue;

        uint32_t off = ph[i].p_offset, len = ph[i].p_filesz;

        if (len < 2 || len > PATH_MAX || off + len < off || off + len > size ||
            image[off + len - 1] != '\0' || strlen((const char *)image + off) != len - 1)
            return -1;

        memcpy(out, image + off, len);
        return 1;
    }

    return 0;
}

/*
 * Where the program headers are once the segments are loaded (in the
 * file's addresses): PT_PHDR, or a PT_LOAD segment whose file range
 * holds them (*phdr = 0 if none does).
 */
static void find_phdr(const uint8_t *image, uaddr_t *phdr)
{
    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;
    const Elf32_Phdr *ph = (const Elf32_Phdr *)(image + ehdr->e_phoff);
    uint32_t len = (uint32_t)ehdr->e_phnum * sizeof(Elf32_Phdr);

    *phdr = 0;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++)
        if (ph[i].p_type == PT_PHDR)
        {
            *phdr = ph[i].p_vaddr;
            return;
        }

    for (uint16_t i = 0; i < ehdr->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && ph[i].p_offset <= ehdr->e_phoff &&
            ehdr->e_phoff + len <= ph[i].p_offset + ph[i].p_filesz)
        {
            *phdr = ph[i].p_vaddr + (ehdr->e_phoff - ph[i].p_offset);
            return;
        }
}

/*
 * Loads the interpreter at path (ld.so, position independent) into pd,
 * in the mmap area. *base is where it went, *entry its entry point.
 */
static int load_interp(pte_t *pd, const char *path, uaddr_t *base, uaddr_t *entry)
{
    uint8_t *image;
    uint32_t size, lo, hi;
    uaddr_t end;
    char nested[PATH_MAX];
    int result;

    if ((result = vfs_read_all(path, &image, &size)) != 0)
    {
        kprintf("elf: interpreter %s: not found\n", path);
        return result;
    }

    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;

    result = -ENOEXEC;

    if (elf_check_header(ehdr, size) != 0 || ehdr->e_type != ET_DYN ||
        find_interp(image, size, nested) != 0 || load_span(image, &lo, &hi) != 0)
    {
        kprintf("elf: interpreter %s is not an i386 shared object\n", path);
        goto out;
    }

    result = -ENOMEM;

    uaddr_t start = vmm_find_free(pd, USER_MMAP_BASE, USER_MMAP_END, hi - lo);

    if (!start)
        goto out;

    uaddr_t bias = start - lo;

    if (load_segments(pd, image, size, bias, &end) != 0)
        goto out;

    *base = bias;
    *entry = ehdr->e_entry + bias;
    result = 0;

out:
    kfree(image);
    return result;
}

/*
 * A bare program name ("ls") that is not in the working directory is
 * looked up in /bin. Writes the path to use into out[PATH_MAX].
 */
static int resolve_program(const char *path, char *out)
{
    struct stat st;

    if (strchr(path, '/') || (vfs_stat(path, &st) == 0 && S_ISREG(st.st_mode)))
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

#ifdef __x86_64__
    /* Every program is i386 for now: it needs the ia32 compat mode (ROADMAP 64-2). */
    (void)args; (void)out; (void)image; (void)size; (void)result;
    klog("[elf] %s: user programs need the ia32 compat mode (not yet on x86-64)\n", path);
    return -ENOEXEC;
#endif

    if ((result = vfs_read_all(path, &image, &size)) != 0)
        return result;

    pte_t *pd = 0;
    uaddr_t image_end;

    result = -ENOEXEC;

    if (elf_check_header((const Elf32_Ehdr *)image, size) != 0)
    {
        kprintf("elf: %s is not an i386 ELF executable\n", path);
        goto out;
    }

    const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)image;
    char interp[PATH_MAX];
    int dynamic = find_interp(image, size, interp);
    uaddr_t bias = 0;
    uint32_t lo, hi;

    if (dynamic < 0 || load_span(image, &lo, &hi) != 0)
    {
        kprintf("elf: %s: bad program headers\n", path);
        goto out;
    }

    /* Position independent (PIE, or ld.so run as a command): placed where programs go. */
    if (ehdr->e_type == ET_DYN)
        bias = USER_SPACE_START - lo;

    uaddr_t entry = ehdr->e_entry + bias;

    if (!user_range_valid(entry, 1, USER_STACK_BOTTOM))
    {
        kprintf("elf: entry %p outside user space\n", (void *)entry);
        goto out;
    }

    start_info_t info = { path, entry, 0, 0, image + ehdr->e_phoff, ehdr->e_phnum };

    find_phdr(image, &info.phdr);

    if (info.phdr)
        info.phdr += bias;

    result = -ENOMEM;
    pd = vmm_create_address_space();

    if (!pd)
        goto out;

    /* Bad segments, or no memory for them. */
    if (load_segments(pd, image, size, bias, &image_end) != 0 || map_user_stack(pd) != 0)
        goto out;

    /* Dynamically linked: ld.so starts first and finds the program through the auxv. */
    uaddr_t start = entry;

    if (dynamic && (result = load_interp(pd, interp, &info.base, &start)) != 0)
        goto out;

    result = -E2BIG;

    if (push_args(pd, args, &info, &out->esp, &out->arg_start, &out->arg_end) != 0)
        goto out;

    if (vfs_abspath(vfs_getcwd(), path, out->exe) != 0)
        out->exe[0] = '\0';

    /*
     * Started through /proc/<pid>/exe (busybox runs its applets that way):
     * keep the program's own path, or that link would lead back to itself.
     */
    char target[PATH_MAX];
    int n = procfs_readlink(out->exe, target, PATH_MAX - 1);

    if (n > 0)
    {
        target[n] = '\0';
        strcpy(out->exe, target);
    }

    out->pd = pd;
    out->entry = start;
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
    strcpy(proc->cwd, vfs_getcwd());     /* a new process: its own group */
    strcpy(proc->exe, img.exe);
    proc->arg_start = img.arg_start;
    proc->arg_end = img.arg_end;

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

    /* The other threads go first: they run in the image being replaced. */
    if ((r = process_end_other_threads(proc)) != 0)
    {
        vmm_destroy_address_space(img.pd);
        return r;
    }

    process_t *group = G(proc);     /* may be an exited leader: it still owns the process */

    /* Robust futexes the old image holds are released in it, as on Linux. */
    process_exit_robust_list(proc);

    pte_t *old_pd = proc->page_directory;

    proc->page_directory = group->page_directory = img.pd;
    vmm_switch(img.pd);
    vmm_destroy_address_space(old_pd);

    group->heap_start = group->brk = img.brk;
    process_set_name(proc, path);
    process_set_name(group, path);
    strcpy(group->exe, img.exe);
    group->arg_start = img.arg_start;
    group->arg_end = img.arg_end;

    /* The new program starts with a clean FPU on its first use, no TLS and no signal handlers. */
    fpu_release(proc);
    process_clear_tls(proc, frame);
    process_reset_signals(proc);

    /* Return from this system call into the new program, registers cleared. */
    frame_start_user(frame, img.entry, img.esp);

    klog("[elf] pid %u exec %s, entry %p\n", proc->pid, path, (void *)img.entry);

    return 0;
}
