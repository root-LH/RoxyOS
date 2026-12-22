#include <stdarg.h>
#include "../include/vm.h"
#include "../include/procfs.h"
#include "../include/process.h"
#include "../include/string.h"
#include "../include/rtc.h"
#include "../include/pit.h"
#include "../include/memory.h"
#include "../include/paging.h"
#include "../include/printk.h"
#include "../include/cpu.h"
#include "../include/file.h"

/*
 * Inode numbers. The root is permanent; everything else is made on
 * lookup in the VFS inode cache and goes when the last reference does.
 * A process's directory and files encode its pid:
 *   PID_BASE + pid * PID_STRIDE + PID_DIR / PID_STAT / ...
 * and the entries of its fd directory the descriptor too:
 *   FD_BASE + pid * PROCESS_MAX_FD + fd
 */
enum
{
    PROC_ROOT = 1,
    PROC_MEMINFO,
    PROC_MOUNTS,
    PROC_UPTIME,
    PROC_STAT,
    PROC_LOADAVG,
};

enum
{
    PID_DIR = 0,
    PID_STAT,
    PID_STATUS,
    PID_CMDLINE,
    PID_COMM,
    PID_EXE,
    PID_CWD,
    PID_MAPS,
    PID_FD,
    PID_STRIDE = 16,
};

#define PID_BASE 0x10000u
#define FD_BASE  0x40000000u

#define TEXT_MAX 16384  /* the most one file's text holds */

static fs_t procfs;
static inode_t root_inode;

static const struct
{
    const char *name;
    uint32_t ino;
} root_files[] =
{
    { "self",    0 },   /* the caller's own directory */
    { "meminfo", PROC_MEMINFO },
    { "mounts",  PROC_MOUNTS },
    { "uptime",  PROC_UPTIME },
    { "stat",    PROC_STAT },
    { "loadavg", PROC_LOADAVG },
};

#define ROOT_FILES (sizeof(root_files) / sizeof(root_files[0]))

/* In PID_* order from PID_STAT. exe and cwd lead to the file itself (there are no symbolic links). */
static const char *const pid_files[] = { "stat", "status", "cmdline", "comm", "exe", "cwd", "maps", "fd" };

#define PID_FILES (sizeof(pid_files) / sizeof(pid_files[0]))

static uint32_t pid_ino(uint32_t pid, int kind)
{
    return PID_BASE + pid * PID_STRIDE + (uint32_t)kind;
}

static int is_pid_ino(uint32_t ino)
{
    return ino >= PID_BASE && ino < FD_BASE;
}

static uint32_t fd_ino(uint32_t pid, int fd)
{
    return FD_BASE + pid * PROCESS_MAX_FD + (uint32_t)fd;
}

static int is_fd_ino(uint32_t ino)
{
    return ino >= FD_BASE;
}

static int pid_kind_type(int kind)
{
    return kind == PID_DIR || kind == PID_CWD || kind == PID_FD ? INODE_DIR : INODE_FILE;
}

static uint32_t ino_pid(uint32_t ino)
{
    return (ino - PID_BASE) / PID_STRIDE;
}

static int ino_kind(uint32_t ino)
{
    return (int)((ino - PID_BASE) % PID_STRIDE);
}

/* A process /proc shows: a live group leader (threads are part of it). */
static process_t *shown_process(uint32_t pid)
{
    process_t *proc = process_find(pid);

    if (!proc || proc->state == PROCESS_UNUSED || G(proc) != proc)
        return 0;

    return proc;
}

/* The referenced inode for ino, made if it is not cached. */
static int make_inode(uint32_t ino, int type, inode_t **out)
{
    int is_new;
    inode_t *inode = inode_get(&procfs, ino, &is_new);

    if (!inode)
        return -ENFILE;

    if (is_new)
    {
        inode->type = type;
        inode->nlink = type == INODE_DIR ? 2 : 1;
        inode->size = 0;    /* the text is made when read, as on Linux */
        inode->mtime = inode->ctime = rtc_boot_time();
    }

    *out = inode;
    return 0;
}

/* Parses a pid (decimal digits only). 0 if name is not one. */
static uint32_t parse_pid(const char *name)
{
    uint32_t pid = 0;

    if (!*name)
        return 0;

    for (; *name; name++)
    {
        if (*name < '0' || *name > '9' || pid > 100000000)
            return 0;

        pid = pid * 10 + (uint32_t)(*name - '0');
    }

    return pid;
}

/* The program (exe) or working directory (cwd) of pid: its path, 0 or -ENOENT. */
static int pid_path(uint32_t pid, int kind, char *out)
{
    uint32_t flags = irq_save();
    process_t *proc = shown_process(pid);
    const char *path = !proc || proc->type != PROCESS_USER ? "" : kind == PID_EXE ? proc->exe : proc->cwd;
    int ok = path[0] != '\0';

    if (ok)
        strcpy(out, path);

    irq_restore(flags);

    return ok ? 0 : -ENOENT;
}

/* The file of exe or cwd, looked up through the VFS each time. */
static int lookup_path(uint32_t pid, int kind, inode_t **out)
{
    char path[PATH_MAX];
    int err = pid_path(pid, kind, path);

    return err ? err : vfs_lookup(path, out);
}

/* Parses a descriptor number; -1 if name is not one below PROCESS_MAX_FD. */
static int parse_fd(const char *name)
{
    int fd = 0;

    if (!*name || (name[0] == '0' && name[1]))
        return -1;

    for (; *name; name++)
    {
        if (*name < '0' || *name > '9' || fd >= PROCESS_MAX_FD)
            return -1;

        fd = fd * 10 + (*name - '0');
    }

    return fd < PROCESS_MAX_FD ? fd : -1;
}

/* Open file fd of pid (not referenced: interrupts must stay off), or 0. */
static file_t *pid_file(uint32_t pid, int fd)
{
    process_t *proc = shown_process(pid);

    if (!proc || proc->state == PROCESS_EXITED || fd < 0 || fd >= PROCESS_MAX_FD)
        return 0;

    return proc->files[fd];
}

/*
 * /proc/<pid>/fd/N: the open file's own inode, so stat and open reach the
 * file (Linux follows the link); a pipe or socket gets a placeholder.
 */
static int lookup_fd(uint32_t pid, const char *name, inode_t **out)
{
    int fd = parse_fd(name);
    uint32_t flags = irq_save();
    file_t *file = pid_file(pid, fd);
    inode_t *inode = file && file->type == FILE_INODE ? inode_dup(file->inode) : 0;
    int found = file != 0;

    irq_restore(flags);

    if (inode)
    {
        *out = inode;
        return 0;
    }

    return found ? make_inode(fd_ino(pid, fd), INODE_FILE, out) : -ENOENT;
}

static int proc_lookup(inode_t *dir, const char *name, inode_t **out)
{
    if (dir->ino == PROC_ROOT)
    {
        uint32_t pid;

        if (strcmp(name, "self") == 0)
        {
            process_t *self = process_current();

            if (!self)
                return -ENOENT;

            pid = G(self)->pid;
        }
        else
        {
            for (uint32_t i = 1; i < ROOT_FILES; i++)
                if (strcmp(name, root_files[i].name) == 0)
                    return make_inode(root_files[i].ino, INODE_FILE, out);

            pid = parse_pid(name);

            uint32_t flags = irq_save();
            int found = pid && shown_process(pid);

            irq_restore(flags);

            if (!found)
                return -ENOENT;
        }

        return make_inode(pid_ino(pid, PID_DIR), INODE_DIR, out);
    }

    if (is_pid_ino(dir->ino) && ino_kind(dir->ino) == PID_DIR)
    {
        uint32_t pid = ino_pid(dir->ino);

        for (uint32_t i = 0; i < PID_FILES; i++)
        {
            int kind = (int)i + 1;

            if (strcmp(name, pid_files[i]) != 0)
                continue;

            if (kind == PID_EXE || kind == PID_CWD)
                return lookup_path(pid, kind, out);

            return make_inode(pid_ino(pid, kind), pid_kind_type(kind), out);
        }
    }

    if (is_pid_ino(dir->ino) && ino_kind(dir->ino) == PID_FD)
        return lookup_fd(ino_pid(dir->ino), name, out);

    return -ENOENT;
}

static void dirent(vfs_dirent_t *out, uint32_t ino, int type, const char *name)
{
    out->ino = ino;
    out->type = type;
    strcpy(out->name, name);
}

/*
 * The root lists ".", "..", the fixed files, then one directory per
 * process: position 2 + ROOT_FILES + slot, so a reader that stops and
 * goes on later carries on after the last process it saw.
 */
static int proc_readdir(inode_t *dir, uint32_t *pos, vfs_dirent_t *out)
{
    uint32_t i = *pos;

    if (i < 2)
    {
        dirent(out, dir->ino, INODE_DIR, i == 0 ? "." : "..");
        (*pos)++;
        return 1;
    }

    i -= 2;

    if (dir->ino != PROC_ROOT && ino_kind(dir->ino) == PID_FD)
    {
        /* One entry per open descriptor: position 2 + fd. */
        uint32_t pid = ino_pid(dir->ino);

        for (int fd = (int)i; fd < PROCESS_MAX_FD; fd++)
        {
            uint32_t flags = irq_save();
            int open = pid_file(pid, fd) != 0;

            irq_restore(flags);

            if (!open)
                continue;

            char name[12];

            ksnprintf(name, sizeof(name), "%d", fd);
            dirent(out, fd_ino(pid, fd), INODE_FILE, name);
            *pos = 2 + (uint32_t)fd + 1;
            return 1;
        }

        return 0;
    }

    if (dir->ino != PROC_ROOT)
    {
        if (i >= PID_FILES)
            return 0;

        int kind = (int)i + 1;

        dirent(out, pid_ino(ino_pid(dir->ino), kind), pid_kind_type(kind), pid_files[i]);
        (*pos)++;
        return 1;
    }

    if (i < ROOT_FILES)
    {
        process_t *self = process_current();
        uint32_t ino = root_files[i].ino;

        if (i == 0)
            ino = pid_ino(self ? G(self)->pid : 0, PID_DIR);

        dirent(out, ino, i == 0 ? INODE_DIR : INODE_FILE, root_files[i].name);
        (*pos)++;
        return 1;
    }

    for (int slot = (int)(i - ROOT_FILES); slot < MAX_PROCESS; slot++)
    {
        uint32_t flags = irq_save();
        process_t *proc = process_get_slot(slot);
        uint32_t pid = proc->pid;
        int shown = proc->state != PROCESS_UNUSED && G(proc) == proc;

        irq_restore(flags);

        if (!shown)
            continue;

        char name[12];

        ksnprintf(name, sizeof(name), "%u", pid);
        dirent(out, pid_ino(pid, PID_DIR), INODE_DIR, name);
        *pos = 2 + ROOT_FILES + (uint32_t)slot + 1;
        return 1;
    }

    return 0;
}

/* ---- The text of each file ---- */

static char state_char(const process_t *proc)
{
    if (proc->state == PROCESS_EXITED)
        return 'Z';

    if (proc->stopped)
        return 'T';

    if (proc->state == PROCESS_WAITING && !proc->wait_interruptible)
        return 'D';

    return proc->state == PROCESS_BLOCKED || proc->state == PROCESS_WAITING ? 'S' : 'R';
}

static const char *state_name(char c)
{
    switch (c)
    {
        case 'R': return "running";
        case 'S': return "sleeping";
        case 'T': return "stopped";
        case 'D': return "disk sleep";
        default:  return "zombie";
    }
}

/* Appends to text[*len] (TEXT_MAX), dropping what does not fit. */
static void add(char *text, uint32_t *len, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void add(char *text, uint32_t *len, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = kvsnprintf(text + *len, TEXT_MAX - *len, fmt, ap);
    va_end(ap);

    *len += (uint32_t)n < TEXT_MAX - *len ? (uint32_t)n : TEXT_MAX - *len - 1;
}

/* /proc/<pid>/maps: the address space's mappings, as Linux prints them. */
static void maps_text(process_t *proc, char *text, uint32_t *len)
{
    uint32_t irq = irq_save();

    for (const vma_t *vma = vm_find(proc->page_directory, 0); vma && *len < TEXT_MAX - 1; vma = vma->next)
    {
        const vm_object_t *file = vma->obj && vma->obj->fs ? vma->obj : 0;
        const char *name = file ? file->path :
                           vma->flags & VMA_STACK ? "[stack]" :
                           vma->flags & VMA_HEAP ? "[heap]" :
                           vma->flags & VMA_SIGPAGE ? "[sigpage]" :
                           vma->obj ? "/dev/zero (deleted)" : "";
        uint32_t start = *len;

        add(text, len, "%08lx-%08lx %c%c%c%c %08x 00:%02x %u", (unsigned long)vma->start,
            (unsigned long)vma->end, vma->prot & PROT_READ ? 'r' : '-', vma->prot & PROT_WRITE ? 'w' : '-',
            vma->prot & PROT_EXEC ? 'x' : '-', vma->flags & VMA_SHARED ? 's' : 'p',
            vma->obj ? vma->pgoff * PAGE_SIZE : 0, file ? file->fs->dev : 0, file ? file->ino : 0);

        if (name[0])
        {
            /* The name column, as Linux pads it on 32-bit. */
            while (*len - start < 48 && *len < TEXT_MAX - 1)
                add(text, len, " ");

            add(text, len, " %s", name);

            if (file && file->inode && file->inode->unlinked)
                add(text, len, " (deleted)");
        }

        add(text, len, "\n");
    }

    irq_restore(irq);
}

static int process_text(uint32_t pid, int kind, char *text, uint32_t *len)
{
    process_t *proc = shown_process(pid);

    if (!proc)
        return -ESRCH;

    char state = state_char(proc);
    uint32_t ppid = proc->parent ? proc->parent->pid : 0;
    int has_memory = proc->type == PROCESS_USER && proc->state != PROCESS_EXITED && proc->page_directory;
    size_t pages = has_memory ? vmm_user_page_count(proc->page_directory) : 0;     /* in memory */
    size_t mapped = has_memory ? vm_page_count(proc->page_directory) : 0;

    switch (kind)
    {
        case PID_STAT:
            /* The 52 fields of Linux's /proc/<pid>/stat; what is not kept is 0. */
            add(text, len, "%u (%s) %c %u %u %u 0 -1 0 0 0 0 0 0 0 0 0 20 0 %d 0 0 %zu %zu "
                "4294967295 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 %d\n",
                pid, proc->name, state, ppid, proc->pgid, proc->pgid,
                proc->nr_threads > 0 ? proc->nr_threads : 1, mapped * PAGE_SIZE, pages,
                proc->state == PROCESS_EXITED ? proc->exit_code : 0);
            return 0;

        case PID_STATUS:
            add(text, len, "Name:\t%s\nUmask:\t0%u%u%u\nState:\t%c (%s)\nTgid:\t%u\nPid:\t%u\n"
                "PPid:\t%u\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nVmSize:\t%zu kB\nVmRSS:\t%zu kB\n"
                "Threads:\t%d\n",
                proc->name, (proc->umask >> 6) & 7, (proc->umask >> 3) & 7, proc->umask & 7,
                state, state_name(state), pid, pid, ppid, mapped * 4, pages * 4,
                proc->nr_threads > 0 ? proc->nr_threads : 1);
            return 0;

        case PID_COMM:
            add(text, len, "%s\n", proc->name);
            return 0;

        case PID_CMDLINE:
        {
            /* The argv strings, each with its NUL, read from the process's stack. */
            size_t n = proc->arg_end - proc->arg_start;

            if (proc->type != PROCESS_USER || proc->state == PROCESS_EXITED ||
                !proc->page_directory || proc->arg_end <= proc->arg_start)
                return 0;

            if (n > TEXT_MAX)
                n = TEXT_MAX;

            uint32_t irq = vm_nosleep_begin();

            if (copy_from_user(proc->page_directory, text, proc->arg_start, n) == 0)
                *len = n;

            vm_nosleep_end(irq);

            return 0;
        }

        case PID_MAPS:
            if (proc->type == PROCESS_USER && proc->state != PROCESS_EXITED && proc->page_directory)
                maps_text(proc, text, len);

            return 0;
    }

    return -ENOENT;
}

static void meminfo_text(char *text, uint32_t *len)
{
    uint32_t total = pmm_total_frame_count() * (PAGE_SIZE / 1024);
    uint32_t free = pmm_free_frame_count() * (PAGE_SIZE / 1024);

    uint32_t cached = pagecache_page_count() * (PAGE_SIZE / 1024);

    add(text, len, "MemTotal:       %u kB\nMemFree:        %u kB\nMemAvailable:   %u kB\n"
        "Buffers:        0 kB\nCached:         %u kB\nShmem:          0 kB\n"
        "SwapTotal:      0 kB\nSwapFree:       0 kB\n", total, free, free + cached, cached);
}

static void mounts_text(char *text, uint32_t *len)
{
    fs_t *fs;
    const char *path;

    for (int i = 0; (path = vfs_mount_info(i, &fs)) != 0; i++)
        add(text, len, "%s %s %s rw 0 0\n", fs->type, path, fs->type);
}

static uint32_t process_count(uint32_t *running)
{
    uint32_t n = 0;

    *running = 0;

    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *proc = process_get_slot(i);

        if (proc->state == PROCESS_UNUSED)
            continue;

        n++;
        *running += proc->state == PROCESS_RUNNING || proc->state == PROCESS_READY;
    }

    return n;
}

/* The whole text of file ino into text (TEXT_MAX bytes); its length in *len. */
static int file_text(uint32_t ino, char *text, uint32_t *len)
{
    uint32_t sec, ms, running, count;

    *len = 0;

    /* A pipe or socket in /proc/<pid>/fd: cannot be opened again through it. */
    if (is_fd_ino(ino))
        return -ENXIO;

    if (is_pid_ino(ino))
        return process_text(ino_pid(ino), ino_kind(ino), text, len);

    switch (ino)
    {
        case PROC_MEMINFO:
            meminfo_text(text, len);
            return 0;

        case PROC_MOUNTS:
            mounts_text(text, len);
            return 0;

        case PROC_UPTIME:
            pit_uptime_split(&sec, &ms);
            add(text, len, "%u.%02u 0.00\n", sec, ms / 10);
            return 0;

        case PROC_STAT:
            /* No CPU accounting: all of the uptime counts as idle, in 1/100 s. */
            pit_uptime_split(&sec, &ms);
            count = process_count(&running);
            add(text, len, "cpu  0 0 0 %u 0 0 0 0 0 0\ncpu0 0 0 0 %u 0 0 0 0 0 0\n"
                "btime %u\nprocesses %u\nprocs_running %u\nprocs_blocked 0\n",
                sec * 100 + ms / 10, sec * 100 + ms / 10, rtc_boot_time(), count, running);
            return 0;

        case PROC_LOADAVG:
            count = process_count(&running);
            add(text, len, "0.00 0.00 0.00 %u/%u 0\n", running, count);
            return 0;
    }

    return -ENOENT;
}

static int proc_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    if (inode->type == INODE_DIR)
        return -EISDIR;

    char *text = kmalloc(TEXT_MAX);

    if (!text)
        return -ENOMEM;

    uint32_t size;
    uint32_t flags = irq_save();
    int err = file_text(inode->ino, text, &size);

    irq_restore(flags);

    int n = 0;

    if (err)
        n = err;
    else if (offset < size)
    {
        n = (int)(size - offset < len ? size - offset : len);
        memcpy(buf, text + offset, (uint32_t)n);
    }

    kfree(text);
    return n;
}

static int proc_create(inode_t *dir, const char *name, int type, inode_t **out)
{
    (void)dir; (void)name; (void)type; (void)out;
    return -EROFS;
}

static int proc_remove(inode_t *dir, const char *name, int dir_only)
{
    (void)dir; (void)name; (void)dir_only;
    return -EROFS;
}

static int proc_rename(inode_t *a, const char *an, inode_t *b, const char *bn)
{
    (void)a; (void)an; (void)b; (void)bn;
    return -EROFS;
}

static int proc_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len)
{
    (void)offset; (void)buf; (void)len;
    return inode->type == INODE_DIR ? -EISDIR : -EACCES;
}

static int proc_truncate(inode_t *inode)
{
    return inode->type == INODE_DIR ? -EISDIR : -EACCES;
}

static int proc_statfs(fs_t *fs, statfs_t *out)
{
    (void)fs;
    memset(out, 0, sizeof(*out));
    return 0;
}

static const fs_ops_t procfs_ops =
{
    .lookup   = proc_lookup,
    .create   = proc_create,
    .remove   = proc_remove,
    .rename   = proc_rename,
    .readdir  = proc_readdir,
    .read     = proc_read,
    .write    = proc_write,
    .truncate = proc_truncate,
    .statfs   = proc_statfs,
};

/*
 * readlink of /proc/<pid>/exe, cwd or fd/N (or through /proc/self): the
 * program's path, the working directory, or what the descriptor is.
 */
int procfs_readlink(const char *abs, char *out, uint32_t size)
{
    static const char prefix[] = "/proc/";
    char name[16];
    const char *p = abs + sizeof(prefix) - 1;
    uint32_t i = 0;

    if (memcmp(abs, prefix, sizeof(prefix) - 1) != 0)
        return -EINVAL;

    while (*p && *p != '/' && i < sizeof(name) - 1)
        name[i++] = *p++;

    name[i] = '\0';

    process_t *self = process_current();
    uint32_t pid = strcmp(name, "self") == 0 ? (self ? G(self)->pid : 0) : parse_pid(name);
    char target[PATH_MAX];
    int n;

    if (!pid)
        return -ENOENT;

    if (strcmp(p, "/exe") == 0 || strcmp(p, "/cwd") == 0)
    {
        int err = pid_path(pid, p[1] == 'e' ? PID_EXE : PID_CWD, target);

        if (err)
            return err;

        n = (int)strlen(target);
    }
    else if (memcmp(p, "/fd/", 4) == 0)
    {
        uint32_t flags = irq_save();
        file_t *file = pid_file(pid, parse_fd(p + 4));

        n = file ? file_link_text(file, target, sizeof(target)) : -ENOENT;
        irq_restore(flags);

        if (n < 0)
            return n;
    }
    else
    {
        return -EINVAL;
    }

    if ((uint32_t)n > size)
        n = (int)size;

    memcpy(out, target, (uint32_t)n);

    return n;
}

fs_t *procfs_create(void)
{
    procfs.type = "proc";
    procfs.ops = &procfs_ops;

    root_inode.fs = &procfs;
    root_inode.ino = PROC_ROOT;
    root_inode.refcount = 1;
    root_inode.type = INODE_DIR;
    root_inode.nlink = 2;
    root_inode.mtime = root_inode.ctime = rtc_boot_time();

    procfs.root = &root_inode;

    return &procfs;
}
