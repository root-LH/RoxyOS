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
#include "include/vm.h"

/* The most program headers a file may have. */
#define MAX_PHDRS 128

#define PAGE_MASK (~(uaddr_t)(PAGE_SIZE - 1))

/* An open ELF file, i386 or x86-64: what the loader needs from its header. */
typedef struct
{
    inode_t *inode;
    char path[PATH_MAX];    /* absolute */
    int native;             /* ELFCLASS64: an x86-64 program */
    uint16_t type;          /* ET_EXEC or ET_DYN */
    uaddr_t entry;
    uint64_t phoff;
    uint32_t phnum;
    uint32_t phentsize;
    uint8_t *phdrs;         /* the program headers as they are in the file (kmalloc) */
} elf_file_t;

/* One program header of either class. */
typedef struct
{
    uint32_t type, flags;
    uint64_t offset, vaddr, filesz, memsz;
} segment_t;

static void elf_close(elf_file_t *elf)
{
    kfree(elf->phdrs);
    inode_put(elf->inode);
    elf->phdrs = 0;
    elf->inode = 0;
}

/* Reads len bytes at offset, all of them. Returns 0 or -errno. */
static int elf_read(const elf_file_t *elf, uint64_t offset, void *buf, uint32_t len)
{
    if (offset > elf->inode->size)
        return -ENOEXEC;

    int n = pagecache_read(elf->inode, (uint32_t)offset, buf, len);

    return n < 0 ? n : (uint32_t)n == len ? 0 : -ENOEXEC;
}

/* Fills in *elf from the header. Returns 0 or -errno. */
static int read_header(elf_file_t *elf)
{
    union
    {
        uint8_t ident[16];
        Elf32_Ehdr e32;
#ifdef __x86_64__
        Elf64_Ehdr e64;
#endif
    } h;
    uint32_t version;
    int r;

    if ((r = elf_read(elf, 0, &h, sizeof(h.e32))) != 0)
        return r;

    if (h.ident[0] != ELFMAG0 || h.ident[1] != ELFMAG1 ||
        h.ident[2] != ELFMAG2 || h.ident[3] != ELFMAG3 || h.ident[5] != ELFDATA2LSB)
        return -ENOEXEC;

    if (h.ident[4] == ELFCLASS32 && h.e32.e_machine == EM_386)
    {
        version = h.e32.e_version;
        elf->type = h.e32.e_type;
        elf->entry = h.e32.e_entry;
        elf->phnum = h.e32.e_phnum;
        elf->phentsize = h.e32.e_phentsize;
        elf->phoff = h.e32.e_phoff;

        if (elf->phentsize != sizeof(Elf32_Phdr))
            return -ENOEXEC;
    }
#ifdef __x86_64__
    else if (h.ident[4] == ELFCLASS64 && h.e64.e_machine == EM_X86_64)
    {
        if ((r = elf_read(elf, 0, &h, sizeof(h.e64))) != 0)
            return r;

        elf->native = 1;
        version = h.e64.e_version;
        elf->type = h.e64.e_type;
        elf->entry = h.e64.e_entry;
        elf->phnum = h.e64.e_phnum;
        elf->phentsize = h.e64.e_phentsize;
        elf->phoff = h.e64.e_phoff;

        if (elf->phentsize != sizeof(Elf64_Phdr))
            return -ENOEXEC;
    }
#endif
    else
    {
        return -ENOEXEC;
    }

    if (version != EV_CURRENT || (elf->type != ET_EXEC && elf->type != ET_DYN) ||
        elf->phnum == 0 || elf->phnum > MAX_PHDRS)
        return -ENOEXEC;

    if (!(elf->phdrs = kmalloc(elf->phnum * elf->phentsize)))
        return -ENOMEM;

    return elf_read(elf, elf->phoff, elf->phdrs, elf->phnum * elf->phentsize);
}

/* Opens path; elf_close it after success. Returns 0 or -errno. */
static int elf_open(const char *path, elf_file_t *elf)
{
    int r;

    memset(elf, 0, sizeof(*elf));

    if ((r = vfs_abspath(vfs_getcwd(), path, elf->path)) != 0 || (r = vfs_lookup(path, &elf->inode)) != 0)
        return r;

    r = elf->inode->type == INODE_DIR ? -EISDIR : elf->inode->type != INODE_FILE ? -EACCES : read_header(elf);

    if (r != 0)
        elf_close(elf);

    return r;
}

static segment_t get_segment(const elf_file_t *elf, uint32_t i)
{
    const uint8_t *at = elf->phdrs + i * elf->phentsize;

    if (elf->native)
    {
        const Elf64_Phdr *p = (const Elf64_Phdr *)at;

        return (segment_t){ p->p_type, p->p_flags, p->p_offset, p->p_vaddr, p->p_filesz, p->p_memsz };
    }

    const Elf32_Phdr *p = (const Elf32_Phdr *)at;

    return (segment_t){ p->p_type, p->p_flags, p->p_offset, p->p_vaddr, p->p_filesz, p->p_memsz };
}

/* Is the segment's data inside the file? */
static int in_file(const elf_file_t *elf, const segment_t *seg)
{
    uint32_t size = elf->inode->size;

    return seg->offset <= size && seg->filesz <= size - seg->offset;
}

static int user_range_valid(uaddr_t start, size_t len, uaddr_t limit)
{
    uaddr_t end = start + len;

    return end >= start && start >= USER_SPACE_START && end <= limit;
}

/*
 * The page range the PT_LOAD segments ask for: [*lo, *hi) in the file's
 * own addresses. Fails if there is none.
 */
static int load_span(const elf_file_t *elf, uaddr_t *lo, uaddr_t *hi)
{
    *lo = ~(uaddr_t)0;
    *hi = 0;

    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type != PT_LOAD || seg.memsz == 0)
            continue;

        uaddr_t start = (uaddr_t)seg.vaddr;
        uaddr_t end = start + (uaddr_t)seg.memsz;

        if (end < start)
            return -1;

        if ((start & PAGE_MASK) < *lo)
            *lo = start & PAGE_MASK;

        if (end > *hi)
            *hi = end;
    }

    if (*hi == 0)
        return -1;

    *hi = PAGE_ALIGN_UP(*hi);

    return *hi > *lo ? 0 : -1;
}

static uint32_t segment_prot(const segment_t *seg, int all_executable)
{
    return PROT_READ | (seg->flags & PF_W ? PROT_WRITE : 0) |
           ((seg->flags & PF_X) || all_executable ? PROT_EXEC : 0);
}

/* A mapping of the file itself: its pages come from the page cache when they are touched. */
static int map_file(pte_t *pd, const elf_file_t *elf, uaddr_t start, uaddr_t end, uint32_t prot,
                    uint32_t pgoff)
{
    vm_object_t *obj = object_for_inode(elf->inode, elf->path);

    if (!obj)
        return -ENOMEM;

    int r = vm_map(pd, start, end - start, prot, 0, obj, pgoff);

    if (r != 0)
        object_put(obj);

    return r;
}

/*
 * A segment that cannot be mapped (its place in the file and in memory
 * differ within a page, or it shares a page with an earlier one): copied.
 * Shared pages end up with the rights of both segments.
 */
static int copy_segment(pte_t *pd, const elf_file_t *elf, const segment_t *seg, uaddr_t vaddr,
                        uint32_t prot)
{
    uaddr_t end = PAGE_ALIGN_UP(vaddr + (uaddr_t)seg->memsz);
    int r = 0;

    for (uaddr_t page = vaddr & PAGE_MASK; page < end && r == 0; page += PAGE_SIZE)
    {
        const vma_t *there = vm_find(pd, page);

        r = there && there->start <= page
            ? vm_protect(pd, page, PAGE_SIZE, there->prot | prot)
            : vm_map(pd, page, PAGE_SIZE, prot, 0, 0, 0);
    }

    uint8_t *buf = kmalloc(PAGE_SIZE);

    if (!buf)
        return -ENOMEM;

    for (uint32_t done = 0; r == 0 && done < seg->filesz; )
    {
        uint32_t chunk = (uint32_t)seg->filesz - done;

        if (chunk > PAGE_SIZE)
            chunk = PAGE_SIZE;

        if ((r = elf_read(elf, seg->offset + done, buf, chunk)) == 0)
            r = vm_poke(pd, vaddr + done, buf, chunk);

        done += chunk;
    }

    kfree(buf);

    return r ? r : vm_poke(pd, vaddr + (uaddr_t)seg->filesz, 0, (size_t)(seg->memsz - seg->filesz));
}

/*
 * Maps every PT_LOAD segment, moved by bias (0 for a fixed-address
 * program); *image_end is the end of the highest one. Returns 0 or -errno.
 */
static int load_segments(pte_t *pd, const elf_file_t *elf, uaddr_t bias, uaddr_t *image_end)
{
    int all_executable = vm_of(pd)->read_implies_exec;
    int loaded = 0, r;

    *image_end = USER_SPACE_START;

    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type != PT_LOAD || seg.memsz == 0)
            continue;

        if (seg.filesz > seg.memsz || !in_file(elf, &seg))
            return -ENOEXEC;

        uaddr_t vaddr = (uaddr_t)seg.vaddr + bias;
        size_t memsz = (size_t)seg.memsz;

        /* Segments must stay in user space, below the stack. */
        if (!user_range_valid(vaddr, memsz, vmm_layout(pd)->stack_bottom))
        {
            kprintf("elf: segment %p+%p outside user space\n", (void *)vaddr, (void *)memsz);
            return -ENOEXEC;
        }

        uint32_t prot = segment_prot(&seg, all_executable);
        uaddr_t start = vaddr & PAGE_MASK;
        uaddr_t file_end = vaddr + (uaddr_t)seg.filesz;
        uaddr_t file_pages = seg.filesz ? PAGE_ALIGN_UP(file_end) : start;
        uaddr_t end = PAGE_ALIGN_UP(vaddr + memsz);

        if (((vaddr ^ seg.offset) & (PAGE_SIZE - 1)) != 0 ||
            vm_find_free(pd, start, end, end - start) != start)
        {
            r = copy_segment(pd, elf, &seg, vaddr, prot);
        }
        else
        {
            r = file_pages > start
                ? map_file(pd, elf, start, file_pages, prot, (uint32_t)(seg.offset / PAGE_SIZE)) : 0;

            /* Memory past the file's part is zero, from the middle of its last page on. */
            if (r == 0 && end > file_pages)
                r = vm_map(pd, file_pages, end - file_pages, prot, 0, 0, 0);

            if (r == 0 && memsz > seg.filesz && file_pages > file_end)
                r = vm_poke(pd, file_end, 0, file_pages - file_end);
        }

        if (r != 0)
            return r;

        if (vaddr + memsz > *image_end)
            *image_end = vaddr + memsz;

        loaded++;
    }

    return loaded > 0 ? 0 : -ENOEXEC;
}

/*
 * What PT_GNU_STACK says about executable memory. An i386 file without it
 * dates from when everything readable could be executed (tcc still makes
 * them), and gets that; an x86-64 one is not expected to need it.
 */
static int map_user_stack(pte_t *pd, const elf_file_t *elf)
{
    const user_layout_t *layout = vmm_layout(pd);
    int exec = !elf->native, marked = 0;

    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type == PT_GNU_STACK)
        {
            marked = 1;
            exec = (seg.flags & PF_X) != 0;
        }
    }

    vm_of(pd)->read_implies_exec = exec && !marked;

    return vm_map(pd, layout->stack_bottom, layout->end - layout->stack_bottom,
                  PROT_READ | PROT_WRITE | (exec ? PROT_EXEC : 0), VMA_STACK, 0, 0);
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
    const elf_file_t *elf;      /* its headers are copied to the stack if phdr is 0 */
} start_info_t;

/* Most (type, value) pairs push_args puts in the auxiliary vector, AT_NULL included. */
#define AUXV_MAX 20

/*
 * Stores value as word i of the start stack: 4 bytes for an i386 program,
 * 8 for an x86-64 one.
 */
static void put_word(void *words, int native, uint32_t i, uaddr_t value)
{
    if (native)
        ((uint64_t *)words)[i] = value;
    else
        ((uint32_t *)words)[i] = (uint32_t)value;
}

/*
 * Lays out the start of the new program as Linux does, in 32-bit words for
 * i386 and 64-bit words for x86-64:
 *
 *   top of stack   -> path, argument and environment strings, "i686" or
 *                     "x86_64", 16 random bytes (and the program headers if
 *                     no loaded segment holds them)
 *                     auxv: (AT_*, value) pairs, AT_NULL
 *                     envp[0..envc-1], NULL
 *                     argv[0..argc-1], NULL
 *   esp / rsp      -> argc                 (16-byte aligned)
 *
 * crt0 finds argv in the word after argc and envp after argv's NULL.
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

    int native = info->elf->native;
    uint32_t word = native ? 8 : 4;

    /* Where each part starts, in words: argc, argv, envp, auxv. */
    uint32_t argv = 1;
    uint32_t envp = argv + args->argc + 1;
    uint32_t auxv = envp + args->envc + 1;
    uint32_t nwords = auxv + 2 * AUXV_MAX;
    void *words = kmalloc(nwords * word);

    if (!words)
        return -1;

    uaddr_t sp = vmm_layout(pd)->end;
    uaddr_t str;
    uint8_t random[16];
    int result = -1;

    memset(words, 0, nwords * word);    /* the NULLs after argv and envp */

    uaddr_t execfn = push_string(pd, &sp, info->path);

    /* Last first, so argv[0] "\0" argv[1] ... lie in order (/proc/<pid>/cmdline). */
    *arg_end = sp;

    for (int i = args->argc - 1; i >= 0; i--)
    {
        if (!(str = push_string(pd, &sp, args->argv[i])))
            goto out;

        put_word(words, native, argv + i, str);
    }

    *arg_start = sp;

    for (int i = 0; i < args->envc; i++)
    {
        if (!(str = push_string(pd, &sp, args->envp[i])))
            goto out;

        put_word(words, native, envp + i, str);
    }

    uaddr_t platform = push_string(pd, &sp, native ? "x86_64" : "i686");

    sp &= ~(uaddr_t)15;
    random_get(random, sizeof(random));

    uaddr_t random_at = push_bytes(pd, &sp, random, sizeof(random));
    uaddr_t phdr = info->phdr;

    if (!phdr)
        phdr = push_bytes(pd, &sp, info->elf->phdrs, info->elf->phnum * info->elf->phentsize);

    if (!execfn || !platform || !random_at || !phdr)
        goto out;

    put_word(words, native, 0, (uaddr_t)args->argc);

    uint32_t n = auxv;

#define AUX(type, value) (put_word(words, native, n++, (type)), \
                          put_word(words, native, n++, (value)))
    AUX(AT_PHDR, phdr);
    AUX(AT_PHENT, info->elf->phentsize);
    AUX(AT_PHNUM, info->elf->phnum);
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

    uint32_t used = n * word;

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
    int native;     /* an x86-64 program */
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
static int find_interp(const elf_file_t *elf, char *out)
{
    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type != PT_INTERP)
            continue;

        if (seg.filesz < 2 || seg.filesz > PATH_MAX || !in_file(elf, &seg))
            return -1;

        uint32_t len = (uint32_t)seg.filesz;

        if (elf_read(elf, seg.offset, out, len) != 0 || out[len - 1] != '\0' || strlen(out) != len - 1)
            return -1;

        return 1;
    }

    return 0;
}

/*
 * Where the program headers are once the segments are loaded (in the
 * file's addresses): PT_PHDR, or a PT_LOAD segment whose file range
 * holds them (0 if none does).
 */
static uaddr_t find_phdr(const elf_file_t *elf)
{
    uint32_t len = elf->phnum * elf->phentsize;

    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type == PT_PHDR)
            return (uaddr_t)seg.vaddr;
    }

    for (uint32_t i = 0; i < elf->phnum; i++)
    {
        segment_t seg = get_segment(elf, i);

        if (seg.type == PT_LOAD && in_file(elf, &seg) && seg.offset <= elf->phoff &&
            elf->phoff + len <= seg.offset + seg.filesz)
            return (uaddr_t)(seg.vaddr + (elf->phoff - seg.offset));
    }

    return 0;
}

/*
 * Loads the interpreter at path (ld.so, position independent, of the
 * program's own class) into pd, in the mmap area. *base is where it went,
 * *entry its entry point.
 */
static int load_interp(pte_t *pd, const char *path, int native, uaddr_t *base, uaddr_t *entry)
{
    const user_layout_t *layout = vmm_layout(pd);
    elf_file_t elf;
    uaddr_t lo, hi, end;
    char nested[PATH_MAX];
    int result;

    if ((result = elf_open(path, &elf)) != 0)
    {
        kprintf("elf: interpreter %s: %s\n", path, result == -ENOEXEC ? "not an ELF file" : "not found");
        return result;
    }

    result = -ENOEXEC;

    if (elf.native != native || elf.type != ET_DYN ||
        find_interp(&elf, nested) != 0 || load_span(&elf, &lo, &hi) != 0)
    {
        kprintf("elf: interpreter %s is not a shared object of the program's kind\n", path);
        goto out;
    }

    result = -ENOMEM;

    uaddr_t start = vm_find_free(pd, layout->mmap_base, layout->mmap_end, hi - lo);

    if (!start)
        goto out;

    uaddr_t bias = start - lo;

    if ((result = load_segments(pd, &elf, bias, &end)) != 0)
        goto out;

    result = -ENOEXEC;

    if (!user_range_valid(elf.entry + bias, 1, layout->stack_bottom))
        goto out;

    *base = bias;
    *entry = elf.entry + bias;
    result = 0;

out:
    elf_close(&elf);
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
    int result;

    if (resolve_program(name, path) != 0)
        return -ENAMETOOLONG;

    elf_file_t elf;
    pte_t *pd = 0;
    uaddr_t image_end;

    if ((result = elf_open(path, &elf)) != 0)
    {
        if (result == -ENOEXEC)
            kprintf("elf: %s is not an ELF executable for this machine\n", path);

        return result;
    }

    result = -ENOEXEC;

    char interp[PATH_MAX];
    int dynamic = find_interp(&elf, interp);
    uaddr_t bias = 0;
    uaddr_t lo, hi;

    if (dynamic < 0 || load_span(&elf, &lo, &hi) != 0)
    {
        kprintf("elf: %s: bad program headers\n", path);
        goto out;
    }

    result = -ENOMEM;
    pd = vmm_create_address_space(elf.native);

    if (!pd)
        goto out;

    const user_layout_t *layout = vmm_layout(pd);

    /* Position independent (PIE, or ld.so run as a command): placed where programs go. */
    if (elf.type == ET_DYN)
        bias = layout->dyn_base - lo;

    uaddr_t entry = elf.entry + bias;

    if (!user_range_valid(entry, 1, layout->stack_bottom))
    {
        kprintf("elf: entry %p outside user space\n", (void *)entry);
        result = -ENOEXEC;
        goto out;
    }

    start_info_t info = { path, entry, 0, find_phdr(&elf), &elf };

    if (info.phdr)
        info.phdr += bias;

    /* Bad segments, or no memory for them. */
    if ((result = map_user_stack(pd, &elf)) != 0 ||
        (result = load_segments(pd, &elf, bias, &image_end)) != 0 ||
        (!elf.native && (result = vm_map_sigpage(pd)) != 0))
        goto out;

    /* Nobody may write the file while it runs. */
    vm_object_t *exe = object_for_inode(elf.inode, elf.path);

    if (!exe)
    {
        result = -ENOMEM;
        goto out;
    }

    exe->deny_write++;
    vm_of(pd)->exe = exe;

    /* Dynamically linked: ld.so starts first and finds the program through the auxv. */
    uaddr_t start = entry;

    if (dynamic && (result = load_interp(pd, interp, elf.native, &info.base, &start)) != 0)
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
    out->native = elf.native;
    out->entry = start;
    out->brk = PAGE_ALIGN_UP(image_end);

    pd = 0;     /* handed to the caller */
    result = 0;

out:
    if (pd)
        vmm_destroy_address_space(pd);

    elf_close(&elf);

    return result;
}

process_t *elf_spawn(const char *path, int argc, char *const argv[])
{
    elf_image_t img;
    exec_args_t args = { argc, argv, 0, 0 };

    if (elf_load(path, &args, &img) != 0)
        return 0;

    process_t *proc = process_create_user(img.pd, img.entry, img.esp, img.native);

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

    /* A vfork child gives the memory back to its parent, any other destroys it. */
    pte_t *old_pd = proc->page_directory;
    int borrowed = process_vfork_release(proc);

    proc->page_directory = group->page_directory = img.pd;
    proc->native = group->native = img.native;
    vmm_switch(img.pd);

    if (!borrowed)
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
    frame_start_user(frame, img.entry, img.esp, img.native);

    klog("[elf] pid %u exec %s, entry %p\n", proc->pid, path, (void *)img.entry);

    return 0;
}
