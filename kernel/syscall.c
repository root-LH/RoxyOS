#include "include/syscall.h"
#include "include/isr.h"
#include "include/printk.h"
#include "include/keyboard.h"
#include "include/tty.h"
#include "include/random.h"
#include "include/procfs.h"
#include "include/futex.h"
#include "include/vfs.h"
#include "include/file.h"
#include "include/process.h"
#include "include/pit.h"
#include "include/scheduler.h"
#include "include/paging.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/elf_loader.h"
#include "include/rtc.h"
#include "include/bcache.h"
#include "include/pci.h"
#include "include/acpi.h"
#include "include/cpu.h"
#include "include/devfs.h"
#include "include/net/netdev.h"
#include "include/net/arp.h"
#include "include/net/byteorder.h"
#include "include/net/socket.h"
#include "include/net/dhcp.h"
#include "include/poll.h"
#include "include/mman.h"
#include "include/vga.h"
#include "include/signal.h"

/* Largest transfer of one read/write call; callers loop for more. */
#define IO_CHUNK 4096

/*
 * A system call's number and arguments, taken out of the trap frame once
 * by syscall_handler, so the handlers do not depend on which register
 * carries what (i386 int 0x80: eax; ebx, ecx, edx, esi, edi, ebp).
 * A handler returns its result, or -errno; frame is for the few that
 * work on the caller's registers (fork, clone, exec, sigreturn, TLS).
 */
typedef struct
{
    uintptr_t nr;
    uintptr_t a0, a1, a2, a3, a4, a5;
    registers_t *frame;
} syscall_args_t;

typedef long (*syscall_fn)(syscall_args_t *a);

static int is_user(process_t *proc)
{
    return proc && proc->type == PROCESS_USER;
}

/*
 * Every handler returns its result, or -errno (uapi/abi.h) on failure.
 *
 * User processes may pass any pointer, so their memory is only touched
 * through copy_from_user/copy_to_user (checked against their page tables).
 * Kernel threads are trusted and pass kernel pointers.
 */
static int from_caller(void *dst, uaddr_t src, size_t len)
{
    process_t *proc = process_current();

    if (!is_user(proc))
    {
        memcpy(dst, (const void *)src, len);
        return 0;
    }

    return copy_from_user(proc->page_directory, dst, src, len) == 0 ? 0 : -EFAULT;
}

static int to_caller(uaddr_t dst, const void *src, size_t len)
{
    process_t *proc = process_current();

    if (!is_user(proc))
    {
        memcpy((void *)dst, src, len);
        return 0;
    }

    return copy_to_user(proc->page_directory, dst, src, len) == 0 ? 0 : -EFAULT;
}

/* Copies a path argument into buf[PATH_MAX]. Returns 0 or -errno. */
static int path_from_caller(char *buf, uaddr_t src)
{
    process_t *proc = process_current();

    if (!is_user(proc))
    {
        if (strlen((const char *)src) >= PATH_MAX)
            return -ENAMETOOLONG;

        strcpy(buf, (const char *)src);
        return 0;
    }

    if (!vmm_user_range_ok(proc->page_directory, src, 1, 0))
        return -EFAULT;

    /* Fails on a bad pointer or a string that does not fit. */
    return strncpy_from_user(proc->page_directory, buf, src, PATH_MAX) < 0 ? -ENAMETOOLONG : 0;
}

/*
 * read/write move IO_CHUNK bytes at a time through a kernel buffer.
 *
 * A regular file is transferred in full (up to the end of the file, or
 * until the disk is full), like other systems do: programs such as tcc
 * read a whole section with one read() and do not check for less. A tty
 * or a pipe returns what one transfer gives, so a reader gets a line or
 * whatever the pipe holds and is not kept waiting for more.
 */
static int transfers_in_full(const file_t *file)
{
    return file->type == FILE_INODE && file->inode && file->inode->type == INODE_FILE;
}

static uint32_t chunk_size(uint32_t left)
{
    return left < IO_CHUNK ? left : IO_CHUNK;
}

/*
 * write(fd, ubuf, len) and each buffer of writev. With pos, writes there
 * (pwrite) and advances *pos instead of the file offset.
 */
static int32_t do_write(int fd, uaddr_t ubuf, uint32_t len, uint32_t *pos)
{
    file_t *file = fd_get(process_current(), fd);
    uint32_t done = 0;
    int32_t error = 0;

    if (!file)
        return -EBADF;

    if (len == 0)
        return 0;

    char *buf = kmalloc(chunk_size(len));

    if (!buf)
        return -ENOMEM;

    /* A stream socket takes all of a write, waiting for room as it goes, like a pipe would. */
    int whole = transfers_in_full(file) ||
                (file->type == FILE_SOCKET && file->socket->type == SOCK_STREAM);

    while (done < len)
    {
        uint32_t chunk = chunk_size(len - done);
        int32_t n = from_caller(buf, ubuf + done, chunk);

        if (n == 0)
            n = pos ? file_write_at(file, buf, chunk, *pos) : file_write(file, buf, chunk);

        if (n > 0 && pos)
            *pos += (uint32_t)n;

        if (n < 0)
        {
            error = n;
            break;
        }

        done += (uint32_t)n;

        if (!whole || (uint32_t)n < chunk)
            break;
    }

    kfree(buf);

    /* What was written counts, even if a later chunk failed. */
    return done > 0 ? (int32_t)done : error;
}

/* read(fd, ubuf, len) and each buffer of readv; pos as for do_write (pread). */
static int32_t do_read(int fd, uaddr_t ubuf, uint32_t len, uint32_t *pos)
{
    process_t *proc = process_current();
    file_t *file = fd_get(proc, fd);
    uint32_t done = 0;
    int32_t error = 0;

    if (!file)
        return -EBADF;

    if (len == 0)
        return 0;

    char *buf = kmalloc(chunk_size(len));

    if (!buf)
        return -ENOMEM;

    int whole = transfers_in_full(file);

    while (done < len)
    {
        uint32_t chunk = chunk_size(len - done);
        uint32_t dst = ubuf + done;

        /* Fail before consuming any input if the result could not be stored. */
        if (is_user(proc) &&
            !vmm_user_range_ok(proc->page_directory, dst, chunk, 1))
        {
            error = -EFAULT;
            break;
        }

        int32_t n = pos ? file_read_at(file, buf, chunk, *pos) : file_read(file, buf, chunk);

        if (n > 0 && pos)
            *pos += (uint32_t)n;

        if (n > 0 && to_caller(dst, buf, (uint32_t)n) != 0)
            n = -EFAULT;

        if (n < 0)
        {
            error = n;
            break;
        }

        done += (uint32_t)n;

        if (!whole || (uint32_t)n < chunk)
            break;
    }

    kfree(buf);

    return done > 0 ? (int32_t)done : error;
}

static long sys_write(syscall_args_t *a)
{
    return do_write((int)a->a0, a->a1, a->a2, 0);
}

static long sys_read(syscall_args_t *a)
{
    return do_read((int)a->a0, a->a1, a->a2, 0);
}

/*
 * pread64/pwrite64(fd, buf, len, offset low, offset high): at offset,
 * leaving the file offset where it was. Only regular files seek.
 */
static long do_pio(syscall_args_t *a, int write)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    if (!file)
        return -EBADF;

    if (file->type != FILE_INODE || file->inode->type != INODE_FILE)
        return file->type == FILE_INODE && file->inode->type == INODE_DIR ? -EISDIR : -ESPIPE;

    /* A negative offset is invalid; past 2 GB is out of reach (file_seek's limit). */
    if (a->a4 != 0 || (int32_t)a->a3 < 0)
        return (int32_t)a->a4 < 0 ? -EINVAL : -EFBIG;

    /*
     * The position is our own, never file->offset: the transfer may sleep
     * on the disk while another thread or process sharing file reads.
     */
    uint32_t pos = a->a3;

    return write ? do_write((int)a->a0, a->a1, a->a2, &pos)
                 : do_read((int)a->a0, a->a1, a->a2, &pos);
}

static long sys_pread64(syscall_args_t *a)
{
    return do_pio(a, 0);
}

static long sys_pwrite64(syscall_args_t *a)
{
    return do_pio(a, 1);
}

/*
 * readv/writev(fd, iov, iovcnt): the buffers in order, as one call would
 * do them. Stops at the first short transfer; an error after some bytes
 * moved returns the count.
 */
static long vector_io(syscall_args_t *a, int writing)
{
    uint32_t count = a->a2;
    int32_t total = 0;

    if (count > IOV_MAX)
        return -EINVAL;

    for (uint32_t i = 0; i < count; i++)
    {
        struct iovec iov;

        if (from_caller(&iov, a->a1 + i * sizeof(iov), sizeof(iov)) != 0)
            return total ? total : -EFAULT;

        if (iov.iov_len == 0)
            continue;

        if (iov.iov_len > 0x7FFFFFFFu - (uint32_t)total)
            return total ? total : -EINVAL;

        int32_t n = writing ? do_write((int)a->a0, (uaddr_t)iov.iov_base, iov.iov_len, 0)
                            : do_read((int)a->a0, (uaddr_t)iov.iov_base, iov.iov_len, 0);

        if (n < 0)
            return total ? total : n;

        total += n;

        if ((uint32_t)n < iov.iov_len)
            break;
    }

    return total;
}

static long sys_readv(syscall_args_t *a)
{
    return vector_io(a, 0);
}

static long sys_writev(syscall_args_t *a)
{
    return vector_io(a, 1);
}

/*
 * ioctl(fd, request, arg): FIONBIO on any descriptor; termios, the
 * foreground group, the window size and FIONREAD on the console (abi.h).
 */
static long sys_ioctl(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    uint32_t request = a->a1, arg = a->a2;
    int err;

    if (!file)
        return -EBADF;

    if (request == FIONBIO)
    {
        int on;

        if ((err = from_caller(&on, arg, sizeof(on))) != 0)
            return err;

        file->flags = on ? file->flags | O_NONBLOCK : file->flags & ~O_NONBLOCK;
        return 0;
    }

    if (file->type != FILE_INODE || !devfs_is_tty(file->inode))
        return -ENOTTY;

    switch (request)
    {
        case TCGETS:
        {
            struct termios t;

            tty_get_termios(&t);
            return to_caller(arg, &t, sizeof(t));
        }

        case TCSETS:
        case TCSETSW:
        case TCSETSF:
        {
            struct termios t;

            if ((err = from_caller(&t, arg, sizeof(t))) != 0)
                return err;

            tty_set_termios(&t, request == TCSETSF);
            return 0;
        }

        case TCFLSH:
            if (arg > TCIOFLUSH)
                return -EINVAL;
            if (arg != TCOFLUSH)
                tty_flush_input();
            return 0;

        case TIOCGPGRP:
        {
            int32_t pgid = (int32_t)process_get_foreground();

            return to_caller(arg, &pgid, sizeof(pgid));
        }

        case TIOCSPGRP:
        {
            int32_t pgid;

            if ((err = from_caller(&pgid, arg, sizeof(pgid))) != 0)
                return err;

            if (pgid <= 0)
                return -EINVAL;

            if (!process_group_exists((uint32_t)pgid))
                return -EPERM;

            process_set_foreground((uint32_t)pgid);
            return 0;
        }

        case TIOCGWINSZ:
        {
            struct winsize ws = { VGA_HEIGHT, VGA_WIDTH, 0, 0 };

            return to_caller(arg, &ws, sizeof(ws));
        }

        case FIONREAD:
        {
            int n = tty_input_count();

            return to_caller(arg, &n, sizeof(n));
        }

        case TIOCSWINSZ:        /* the screen is what it is */
        case TCSBRK:
        case TCXONC:
        case TIOCSCTTY:
        case TIOCNOTTY:
            return 0;

        default:
            klog("[ioctl] pid %u: tty request 0x%x not supported\n", process_current()->pid, request);
            return -ENOTTY;
    }
}

/* mmap2(addr, len, prot, flags, fd, pgoff): arguments in ebx, ecx, edx, esi, edi, ebp. */
static long sys_mmap2(syscall_args_t *a)
{
    process_t *proc = process_current();

    if (!is_user(proc))
        return -EPERM;

    return process_mmap(proc, a->a0, a->a1, a->a2, a->a3, (int)a->a4, a->a5);
}

static long sys_munmap(syscall_args_t *a)
{
    process_t *proc = process_current();

    if (!is_user(proc))
        return -EPERM;

    return process_munmap(proc, a->a0, a->a1);
}

/* mprotect(addr, len, prot) */
static long sys_mprotect(syscall_args_t *a)
{
    process_t *proc = process_current();

    if (!is_user(proc))
        return -EPERM;

    return process_mprotect(proc, a->a0, a->a1, a->a2);
}

/* getrandom(buf, len, flags): never blocks (GRND_NONBLOCK / GRND_RANDOM change nothing). */
static long sys_getrandom(syscall_args_t *a)
{
    uint8_t chunk[256];
    uint32_t len = a->a1;

    if (a->a2 & ~(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE))
        return -EINVAL;

    if (len > 0x1FFFFFF)
        len = 0x1FFFFFF;    /* Linux's cap per call */

    for (uint32_t done = 0; done < len; )
    {
        uint32_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
        int err;

        random_get(chunk, n);

        if ((err = to_caller(a->a0 + done, chunk, n)) != 0)
            return done ? (int32_t)done : err;

        done += n;
    }

    return (int32_t)len;
}

/* set_thread_area(&user_desc): entry_number is written back when it was -1. */
static long sys_set_thread_area(syscall_args_t *a)
{
    process_t *proc = process_current();
    struct user_desc desc;

    if (!is_user(proc))
        return -EPERM;

    if (from_caller(&desc, a->a0, sizeof(desc)) != 0)
        return -EFAULT;

    unsigned int asked = desc.entry_number;
    int err = process_set_thread_area(proc, a->frame, &desc);

    if (err == 0 && asked != desc.entry_number &&
        to_caller(a->a0, &desc.entry_number, sizeof(desc.entry_number)) != 0)
        return -EFAULT;

    return err;
}

/* get_thread_area(&user_desc): fills in the entry named by entry_number. */
static long sys_get_thread_area(syscall_args_t *a)
{
    process_t *proc = process_current();
    struct user_desc desc;
    int err;

    if (!is_user(proc))
        return -EPERM;

    if (from_caller(&desc.entry_number, a->a0, sizeof(desc.entry_number)) != 0)
        return -EFAULT;

    if ((err = process_get_thread_area(proc, &desc)) != 0)
        return err;

    return to_caller(a->a0, &desc, sizeof(desc));
}

/* set_tid_address(&tid) -> the caller's thread id; tid is cleared (and woken) at its exit. */
static long sys_set_tid_address(syscall_args_t *a)
{
    process_t *proc = process_current();

    proc->clear_child_tid = a->a0;

    return (int32_t)proc->pid;
}

static long sys_open(syscall_args_t *a)
{
    char path[PATH_MAX];
    file_t *file;
    int err;

    if ((err = path_from_caller(path, a->a0)) != 0 ||
        (err = file_open_err(path, (int)a->a1, &file)) != 0)
        return err;

    process_t *proc = process_current();
    int fd = fd_install(proc, file);

    if (fd < 0)
        file_close(file);
    else if (a->a1 & O_CLOEXEC)
        G(proc)->fd_flags[fd] = FD_CLOEXEC;

    return fd;
}

static long sys_close(syscall_args_t *a)
{
    return fd_close(process_current(), (int)a->a0);
}

static long sys_lseek(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    if (!file)
        return -EBADF;

    return file_seek(file, (int32_t)a->a1, (int)a->a2);
}

static long sys_stat(syscall_args_t *a)
{
    char path[PATH_MAX];
    struct stat st;
    int err;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_stat(path, &st)) != 0)
        return err;

    return to_caller(a->a1, &st, sizeof(st));
}

static long sys_fstat(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    struct stat st;

    if (!file)
        return -EBADF;

    int err = file_stat(file, &st);

    return err != 0 ? err : to_caller(a->a1, &st, sizeof(st));
}

/* Calls op on the path in ebx. */
static long path_call(syscall_args_t *a, int (*op)(const char *))
{
    char path[PATH_MAX];
    int err = path_from_caller(path, a->a0);

    return err != 0 ? err : op(path);
}

static long sys_mkdir(syscall_args_t *a)
{
    return path_call(a, vfs_mkdir);
}

static long sys_unlink(syscall_args_t *a)
{
    return path_call(a, vfs_unlink);
}

static long sys_rmdir(syscall_args_t *a)
{
    return path_call(a, vfs_rmdir);
}

static long sys_chdir(syscall_args_t *a)
{
    return path_call(a, vfs_chdir);
}

static long sys_rename(syscall_args_t *a)
{
    char old_path[PATH_MAX], new_path[PATH_MAX];
    int err;

    if ((err = path_from_caller(old_path, a->a0)) != 0 ||
        (err = path_from_caller(new_path, a->a1)) != 0)
        return err;

    return vfs_rename(old_path, new_path);
}

/* getcwd(buf, size): copies the NUL-terminated path, returns its length with the NUL (Linux). */
static long sys_getcwd(syscall_args_t *a)
{
    const char *cwd = vfs_getcwd();
    uint32_t len = strlen(cwd);

    if (a->a1 < len + 1)
        return -ERANGE;

    int err = to_caller(a->a0, cwd, len + 1);

    return err != 0 ? err : (int32_t)(len + 1);
}

/*
 * getdents64(fd, buf, size): as many entries as fit in buf, as struct
 * linux_dirent64 records. Returns the bytes filled, 0 at the end of the
 * directory, -EINVAL if not even the next entry fits.
 */
static long sys_getdents64(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    uint32_t size = a->a2;
    uint32_t used = 0;
    int32_t err = 0;

    if (!file)
        return -EBADF;

    /* Room for the largest record. */
    uint8_t rec[(DIRENT64_NAME_OFFSET + NAME_MAX + 1 + 7) & ~7u];

    for (;;)
    {
        vfs_dirent_t entry;
        uint32_t pos = file->offset;
        int n = file_readdir(file, &entry);

        if (n <= 0)
        {
            err = n;
            break;
        }

        uint32_t name_len = strlen(entry.name) + 1;
        uint32_t reclen = (DIRENT64_NAME_OFFSET + name_len + 7) & ~7u;

        /* Does not fit: give it back for the next call. */
        if (used + reclen > size)
        {
            file->offset = pos;
            err = used ? 0 : -EINVAL;
            break;
        }

        struct linux_dirent64 *d = (struct linux_dirent64 *)rec;

        memset(rec, 0, reclen);
        d->d_ino = entry.ino;
        d->d_off = file->offset;
        d->d_reclen = (unsigned short)reclen;
        d->d_type = (unsigned char)vfs_inode_dtype(entry.type);
        memcpy(rec + DIRENT64_NAME_OFFSET, entry.name, name_len);

        if (to_caller(a->a1 + used, rec, reclen) != 0)
        {
            file->offset = pos;
            err = -EFAULT;
            break;
        }

        used += reclen;
    }

    return used ? (int32_t)used : err;
}

/* exit(code): ends the calling thread (the process, if it was the last one). */
static long sys_exit(syscall_args_t *a)
{
    /* isr128 sees the resched request and switches away for good. */
    process_kill(process_current(), (int)a->a0 & 0xFF);

    return 0;
}

/* exit_group(code): ends every thread of the process. */
static long sys_exit_group(syscall_args_t *a)
{
    process_exit_group(process_current(), (int)a->a0);

    return 0;
}

static int nap(uint32_t sec, uint32_t nsec, uint32_t *left_sec, uint32_t *left_ms);

/* sleep(milliseconds): -EINTR if a caught signal cuts it short. */
static long sys_sleep(syscall_args_t *a)
{
    uint32_t left_sec, left_ms;

    return nap(a->a0 / 1000, a->a0 % 1000 * 1000000, &left_sec, &left_ms);
}

/* getpid(): the process id, which is the first thread's id. */
static long sys_getpid(syscall_args_t *a)
{
    (void)a;

    return (int32_t)G(process_current())->pid;
}

/* gettid(): this thread's id. */
static long sys_gettid(syscall_args_t *a)
{
    (void)a;

    return (int32_t)process_current()->pid;
}

static long sys_yield(syscall_args_t *a)
{
    (void)a;

    scheduler_request_resched();

    return 0;
}

static long sys_uptime(syscall_args_t *a)
{
    (void)a;

    return (int32_t)pit_uptime_ms();
}

/* time(&t): seconds since 1970, also stored in t unless it is 0. */
static long sys_time(syscall_args_t *a)
{
    uint32_t now = rtc_now();

    if (a->a0 && to_caller(a->a0, &now, sizeof(now)) != 0)
        return -EFAULT;

    return (int32_t)now;
}

static long sys_fork(syscall_args_t *a)
{
    return process_fork(a->frame);
}

/*
 * Copies the NULL-terminated user array of strings at uvec into vec[]
 * (at most EXEC_MAX_ARGS), the strings into strings[*used..EXEC_MAX_ARGLEN).
 * Returns the count, or -errno. uvec == 0 is an empty array.
 */
static int copy_string_vector(process_t *proc, uaddr_t uvec, char **vec,
                              char *strings, uint32_t *used)
{
    int count = 0;

    for (; uvec; count++)
    {
        uint32_t arg;
        int err = from_caller(&arg, uvec + count * sizeof(uint32_t), sizeof(arg));

        if (err != 0)
            return err;

        if (!arg)
            break;

        if (count == EXEC_MAX_ARGS)
            return -E2BIG;

        if (!vmm_user_range_ok(proc->page_directory, arg, 1, 0))
            return -EFAULT;

        int len = strncpy_from_user(proc->page_directory, strings + *used, arg,
                                    EXEC_MAX_ARGLEN - *used);

        /* The strings did not fit (or a bad pointer inside one). */
        if (len < 0)
            return -E2BIG;

        vec[count] = strings + *used;
        *used += len + 1;
    }

    return count;
}

/*
 * execve(path, argv, envp): both arrays NULL-terminated; argv NULL means
 * { path }, envp NULL an empty environment.
 */
static long sys_exec(syscall_args_t *a)
{
    process_t *proc = process_current();
    char path[PATH_MAX];
    int32_t result;

    if (!is_user(proc))
        return -EPERM;

    if ((result = path_from_caller(path, a->a0)) != 0)
        return result;

    /* Too big for the kernel stack: argv[], envp[] and the strings. */
    char **vecs = kmalloc(2 * EXEC_MAX_ARGS * sizeof(char *));
    char *strings = kmalloc(EXEC_MAX_ARGLEN);
    uint32_t used = 0;
    exec_args_t args;

    result = -ENOMEM;

    if (!vecs || !strings)
        goto out;

    char **argv = vecs, **envp = vecs + EXEC_MAX_ARGS;

    if ((result = copy_string_vector(proc, a->a1, argv, strings, &used)) < 0)
        goto out;

    args.argc = result;

    if ((result = copy_string_vector(proc, a->a2, envp, strings, &used)) < 0)
        goto out;

    args.envc = result;

    if (args.argc == 0)
        argv[args.argc++] = path;

    args.argv = argv;
    args.envp = envp;

    result = elf_exec(a->frame, path, &args);

    /* The new image runs: descriptors marked close-on-exec go. */
    if (result == 0)
        fd_close_on_exec(proc);

out:
    kfree(strings);
    kfree(vecs);

    return result;
}

/* brk(addr): moves the heap end to addr; returns the end after the call (Linux: never -errno). */
static long sys_brk(syscall_args_t *a)
{
    process_t *proc = process_current();

    if (!is_user(proc))
        return -EPERM;

    return (int32_t)process_brk(proc, a->a0);
}

static long sys_kill(syscall_args_t *a)
{
    return process_send_signal((int)a->a0, (int)a->a1);
}

static long sys_dup(syscall_args_t *a)
{
    process_t *proc = process_current();
    file_t *file = fd_get(proc, (int)a->a0);

    if (!file)
        return -EBADF;

    int fd = fd_install(proc, file_dup(file));

    if (fd < 0)
        file_close(file);

    return fd;
}

/* dup2(fd, newfd): newfd (closed first if open) becomes a copy of fd. */
static long sys_dup2(syscall_args_t *a)
{
    process_t *proc = process_current();
    file_t *file = fd_get(proc, (int)a->a0);
    int newfd = (int)a->a1;

    if (!file || newfd < 0 || newfd >= PROCESS_MAX_FD)
        return -EBADF;

    if (newfd == (int)a->a0)
        return newfd;

    fd_close(proc, newfd);
    G(proc)->files[newfd] = file_dup(file);
    G(proc)->fd_flags[newfd] = 0;

    return newfd;
}

/* fcntl(fd, cmd, arg) */
static long sys_fcntl(syscall_args_t *a)
{
    process_t *proc = process_current();
    int fd = (int)a->a0;
    file_t *file = fd_get(proc, fd);
    int arg = (int)a->a2;

    if (!file)
        return -EBADF;

    switch ((int)a->a1)
    {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC:
        {
            if (arg < 0 || arg >= PROCESS_MAX_FD)
                return -EINVAL;

            int nfd = fd_install_from(proc, file_dup(file), arg);

            if (nfd < 0)
                file_close(file);
            else if ((int)a->a1 == F_DUPFD_CLOEXEC)
                G(proc)->fd_flags[nfd] = FD_CLOEXEC;

            return nfd;
        }

        case F_GETFD:
            return G(proc)->fd_flags[fd] & FD_CLOEXEC;

        case F_SETFD:
            G(proc)->fd_flags[fd] = (uint8_t)(arg & FD_CLOEXEC);
            return 0;

        case F_GETFL:
            return file->flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);

        case F_SETFL:
        {
            /* Shared by every descriptor of this open file, as in POSIX. */
            uint32_t flags = irq_save();
            file->flags = (file->flags & ~(O_APPEND | O_NONBLOCK)) | (arg & (O_APPEND | O_NONBLOCK));
            irq_restore(flags);
            return 0;
        }

        default:
            return -EINVAL;
    }
}

/*
 * poll(fds, nfds, timeout_ms): waits until one of the descriptors is
 * ready, timeout_ms passes (< 0: no limit, 0: just look), or the process
 * is killed (-EINTR). Returns how many entries have revents set.
 */
static long sys_poll(syscall_args_t *a)
{
    process_t *proc = process_current();
    uint32_t nfds = a->a1;
    int32_t timeout = (int32_t)a->a2;

    if (nfds > POLL_MAX_FDS)
        return -EINVAL;

    struct pollfd *fds = kmalloc(nfds ? nfds * sizeof(struct pollfd) : 1);

    if (!fds)
        return -ENOMEM;

    if (nfds && from_caller(fds, a->a0, nfds * sizeof(struct pollfd)) != 0)
    {
        kfree(fds);
        return -EFAULT;
    }

    uint32_t deadline = 0;

    if (timeout > 0)
    {
        deadline = pit_get_ticks() + ms_to_ticks((uint32_t)timeout);

        if (deadline == 0)
            deadline = 1;
    }

    int32_t ready;

    for (;;)
    {
        uint32_t seen = poll_generation();

        ready = 0;

        for (uint32_t i = 0; i < nfds; i++)
        {
            fds[i].revents = 0;

            if (fds[i].fd < 0)
                continue;

            file_t *file = fd_get(proc, fds[i].fd);
            int ev = file ? file_poll(file) : POLLNVAL;

            /* Errors and hang-ups are reported whether asked for or not. */
            fds[i].revents = (short)(ev & (fds[i].events | POLLERR | POLLHUP | POLLNVAL));

            if (fds[i].revents)
                ready++;
        }

        if (ready || timeout == 0)
            break;

        int err = poll_sleep(seen, deadline);

        if (err == -EAGAIN)
            break;                      /* timed out: 0 ready */

        if (err < 0)
        {
            ready = err;
            break;
        }
    }

    if (ready >= 0 && nfds && to_caller(a->a0, fds, nfds * sizeof(struct pollfd)) != 0)
        ready = -EFAULT;

    kfree(fds);
    return ready;
}

/* pipe(int fds[2]): fds[0] is the read end, fds[1] the write end. */
/* pipe(fds) and pipe2(fds, flags): O_CLOEXEC, O_NONBLOCK on both ends. */
static int32_t do_pipe(uaddr_t ufds, uint32_t flags)
{
    process_t *proc = process_current();
    file_t *read_end, *write_end;

    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return -EINVAL;

    int err = file_pipe(&read_end, &write_end);

    if (err != 0)
        return err;

    read_end->flags |= flags & O_NONBLOCK;
    write_end->flags |= flags & O_NONBLOCK;

    int fds[2] = { fd_install(proc, read_end), -1 };

    if (fds[0] >= 0)
        fds[1] = fd_install(proc, write_end);

    err = fds[1] < 0 ? -EMFILE : to_caller(ufds, fds, sizeof(fds));

    if (err != 0)
    {
        if (fds[0] >= 0)
            fd_close(proc, fds[0]);
        else
            file_close(read_end);

        if (fds[1] >= 0)
            fd_close(proc, fds[1]);
        else
            file_close(write_end);

        return err;
    }

    if (flags & O_CLOEXEC)
        G(proc)->fd_flags[fds[0]] = G(proc)->fd_flags[fds[1]] = FD_CLOEXEC;

    return 0;
}

static long sys_pipe(syscall_args_t *a)
{
    return do_pipe(a->a0, 0);
}

static long sys_pipe2(syscall_args_t *a)
{
    return do_pipe(a->a0, a->a1);
}

/*
 * membarrier(cmd, flags): with one CPU every thread already sees the
 * others' writes in order, so the barriers are no-ops.
 */
static long sys_membarrier(syscall_args_t *a)
{
    const uint32_t supported = MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_PRIVATE_EXPEDITED |
                               MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED;

    if (a->a1 != 0)
        return -EINVAL;

    if (a->a0 == MEMBARRIER_CMD_QUERY)
        return (int32_t)supported;

    return (a->a0 & supported) && !(a->a0 & (a->a0 - 1)) ? 0 : -EINVAL;
}

static long sys_setpgid(syscall_args_t *a)
{
    return process_setpgid(a->a0, a->a1);
}

static long sys_getpgid(syscall_args_t *a)
{
    process_t *proc = a->a0 ? process_find(a->a0) : process_current();

    if (!proc || proc->type != PROCESS_USER)
        return -ESRCH;

    return (int32_t)G(proc)->pgid;
}

static long sys_tcsetpgrp(syscall_args_t *a)
{
    process_set_foreground(a->a0);

    return 0;
}

static long sys_tcgetpgrp(syscall_args_t *a)
{
    (void)a;

    return (int32_t)process_get_foreground();
}

/* Copies at most size - 1 bytes of src and always terminates dst. */
static void copy_name(char *dst, const char *src, uint32_t size)
{
    uint32_t i = 0;

    for (; src && src[i] && i < size - 1; i++)
        dst[i] = src[i];

    dst[i] = '\0';
}

static long sys_procinfo(syscall_args_t *a)
{
    int slot = (int)a->a0;

    if (slot < 0 || slot >= MAX_PROCESS)
        return -EINVAL;

    struct procinfo info;
    uint32_t flags = irq_save();
    process_t *proc = process_get_slot(slot);

    memset(&info, 0, sizeof(info));

    int used = proc->state != PROCESS_UNUSED;

    if (used)
    {
        info.pid = proc->pid;
        info.ppid = G(proc)->parent ? G(proc)->parent->pid : 0;
        info.pgid = G(proc)->pgid;
        info.user = proc->type == PROCESS_USER;
        copy_name(info.state, proc->stopped && proc->state != PROCESS_EXITED ? "STOPPED"
                              : process_state_name(proc->state), sizeof(info.state));
        copy_name(info.name, proc->name, sizeof(info.name));
    }

    irq_restore(flags);

    if (used && to_caller(a->a1, &info, sizeof(info)) != 0)
        return -EFAULT;

    return used;
}

static long sys_meminfo(syscall_args_t *a)
{
    struct meminfo info;
    heap_stats_t heap;
    bcache_stats_t cache;

    heap_get_stats(&heap);
    bcache_get_stats(&cache);

    info.page_size = PAGE_SIZE;
    info.total_frames = pmm_total_frame_count();
    info.free_frames = pmm_free_frame_count();
    info.heap_mapped = heap.mapped;
    info.heap_used = heap.used;
    info.heap_free = heap.free;
    info.cache_sectors = BCACHE_ENTRIES;
    info.cache_hits = cache.hits;
    info.cache_misses = cache.misses;
    info.cache_writes = cache.writes;
    info.cache_bulk = cache.bulk;

    return to_caller(a->a0, &info, sizeof(info));
}

/* Fills Linux's statfs64 for the file system holding inode. */
static int linux_statfs(inode_t *inode, struct linux_statfs64 *st)
{
    statfs_t fs;
    int err = inode->fs->ops->statfs(inode->fs, &fs);

    if (err != 0)
        return err;

    memset(st, 0, sizeof(*st));

    const char *type = inode->fs->type;

    st->f_type = strcmp(type, "proc") == 0  ? PROC_SUPER_MAGIC
               : strcmp(type, "devfs") == 0 ? DEVFS_SUPER_MAGIC : RXFS_SUPER_MAGIC;
    st->f_bsize = st->f_frsize = fs.block_size ? fs.block_size : PAGE_SIZE;
    st->f_blocks = fs.total_blocks;
    st->f_bfree = st->f_bavail = fs.free_blocks;
    st->f_files = fs.total_inodes;
    st->f_ffree = fs.free_inodes;
    st->f_fsid[0] = (int)inode->fs->dev;
    st->f_namelen = NAME_MAX;

    return 0;
}

/* statfs64(path, size, &buf) and fstatfs64(fd, size, &buf). */
static long sys_statfs64(syscall_args_t *a)
{
    char path[PATH_MAX];
    inode_t *inode;
    struct linux_statfs64 st;
    int err;

    if (a->a1 != sizeof(st))
        return -EINVAL;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_lookup(path, &inode)) != 0)
        return err;

    err = linux_statfs(inode, &st);
    inode_put(inode);

    return err ? err : to_caller(a->a2, &st, sizeof(st));
}

static long sys_fstatfs64(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    struct linux_statfs64 st;

    if (!file)
        return -EBADF;

    if (a->a1 != sizeof(st))
        return -EINVAL;

    if (file->type != FILE_INODE)
        return -ENOSYS;     /* pipefs / sockfs have nothing to report */

    int err = linux_statfs(file->inode, &st);

    return err ? err : to_caller(a->a2, &st, sizeof(st));
}

static long sys_statfs(syscall_args_t *a)
{
    char path[PATH_MAX];
    inode_t *inode;
    statfs_t fs;
    int err;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_lookup(path, &inode)) != 0)
        return err;

    struct statfs info;

    memset(&info, 0, sizeof(info));
    copy_name(info.f_type, inode->fs->type, sizeof(info.f_type));

    err = inode->fs->ops->statfs(inode->fs, &fs);

    inode_put(inode);

    if (err != 0)
        return err;

    info.f_bsize = fs.block_size;
    info.f_blocks = fs.total_blocks;
    info.f_bfree = fs.free_blocks;
    info.f_files = fs.total_inodes;
    info.f_ffree = fs.free_inodes;

    return to_caller(a->a1, &info, sizeof(info));
}

static long sys_pciinfo(syscall_args_t *a)
{
    const pci_device_t *d = pci_get_device((int)a->a0);

    if ((int)a->a0 < 0 || !d)
        return -ENODEV;

    struct pciinfo info;

    memset(&info, 0, sizeof(info));

    info.bus = d->bus;
    info.slot = d->slot;
    info.func = d->func;
    info.header_type = d->header_type;
    info.vendor_id = d->vendor_id;
    info.device_id = d->device_id;
    info.class_code = d->class_code;
    info.subclass = d->subclass;
    info.prog_if = d->prog_if;
    info.revision = d->revision;
    info.irq_line = d->irq_line;
    info.irq_pin = d->irq_pin;
    memcpy(info.bar, d->bar, sizeof(info.bar));
    copy_name(info.class_name, pci_class_name(d), sizeof(info.class_name));
    copy_name(info.vendor_name, pci_vendor_name(d->vendor_id), sizeof(info.vendor_name));

    return to_caller(a->a1, &info, sizeof(info));
}

static long sys_reboot(syscall_args_t *a)
{
    switch (a->a0)
    {
        case REBOOT_RESTART:
            kprintf("Rebooting...\n");
            keyboard_reboot();

        case REBOOT_POWEROFF:
            kprintf("Powering off...\n");
            acpi_poweroff();
            kprintf("shutdown: the machine did not power off\n");
            return -EIO;

        default:
            return -EINVAL;
    }
}

static long sys_isatty(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    if (!file)
        return -EBADF;

    return file->type == FILE_INODE && devfs_is_tty(file->inode) ? 1 : -ENOTTY;
}

_Static_assert(NETDEV_LOOPBACK == NETIF_LOOPBACK && NETDEV_ETHERNET == NETIF_ETHERNET &&
               NETDEV_UP == NETIF_UP && NETDEV_RUNNING == NETIF_RUNNING,
               "netdev constants must match the netinfo ABI");

static long sys_netinfo(syscall_args_t *a)
{
    netdev_t *d = netdev_get((int)a->a0);

    if (!d)
        return -ENODEV;

    struct netinfo info;

    memset(&info, 0, sizeof(info));

    copy_name(info.name, d->name, sizeof(info.name));
    copy_name(info.driver, d->driver, sizeof(info.driver));

    /* Snapshot: the counters move under the IRQ handler. */
    uint32_t flags = irq_save();

    info.type = d->type;
    info.flags = d->flags;
    memcpy(info.mac, d->mac, sizeof(info.mac));
    info.mtu = d->mtu;
    info.speed = d->speed;
    info.rx_packets = d->stats.rx_packets;
    info.rx_bytes = d->stats.rx_bytes;
    info.rx_dropped = d->stats.rx_dropped;
    info.rx_errors = d->stats.rx_errors;
    info.tx_packets = d->stats.tx_packets;
    info.tx_bytes = d->stats.tx_bytes;
    info.tx_dropped = d->stats.tx_dropped;
    info.tx_errors = d->stats.tx_errors;

    irq_restore(flags);

    put_be32(info.inet, d->ipv4_addr);
    put_be32(info.netmask, d->ipv4_netmask);
    put_be32(info.gateway, d->ipv4_gateway);
    info.dhcp_lease = dhcp_lease_left(d);

    return to_caller(a->a1, &info, sizeof(info));
}

static int netmask_ok(uint32_t mask)
{
    /* Ones then zeros: inverting gives 0...01...1, and adding one makes a power of two. */
    uint32_t inv = ~mask;

    return (inv & (inv + 1)) == 0;
}

static long sys_netconfig(syscall_args_t *a)
{
    char name[PATH_MAX];
    int err = path_from_caller(name, a->a0);

    if (err)
        return err;

    netdev_t *dev = netdev_find(name);

    if (!dev)
        return -ENODEV;

    struct netconfig cfg;

    if (from_caller(&cfg, a->a1, sizeof(cfg)) != 0)
        return -EFAULT;

    if ((cfg.set & NETCONF_UP) && (cfg.set & NETCONF_DOWN))
        return -EINVAL;

    /* DHCP picks the address itself: it cannot be given one too. */
    if ((cfg.set & NETCONF_DHCP) && (cfg.set & (NETCONF_INET | NETCONF_NETMASK | NETCONF_GATEWAY)))
        return -EINVAL;

    if ((cfg.set & NETCONF_DHCP) && dev->type != NETDEV_ETHERNET)
        return -EOPNOTSUPP;

    uint32_t addr = (cfg.set & NETCONF_INET) ? get_be32(cfg.inet) : dev->ipv4_addr;
    uint32_t mask = (cfg.set & NETCONF_NETMASK) ? get_be32(cfg.netmask) : dev->ipv4_netmask;
    uint32_t gw = (cfg.set & NETCONF_GATEWAY) ? get_be32(cfg.gateway) : dev->ipv4_gateway;

    if (cfg.set & (NETCONF_INET | NETCONF_NETMASK | NETCONF_GATEWAY))
    {
        if (!netmask_ok(mask) || (addr && !mask))
            return -EINVAL;

        /* The gateway must be reachable directly. */
        if (gw && (!addr || (gw & mask) != (addr & mask) || gw == addr))
            return -EINVAL;

        /* Set by hand: DHCP must not change it back at the next renewal. */
        dhcp_stop(dev);

        if (addr != dev->ipv4_addr || mask != dev->ipv4_netmask || gw != dev->ipv4_gateway)
            netdev_set_ipv4(dev, addr, mask, gw);
    }

    if (cfg.set & NETCONF_UP)
        netdev_set_up(dev, 1);
    else if (cfg.set & NETCONF_DOWN)
        netdev_set_up(dev, 0);

    if (cfg.set & NETCONF_DHCP)
        dhcp_start(dev);

    return 0;
}

/* ---- Sockets: socketcall(op, args) ---- */

/* Largest buffer one sendto/recvfrom moves (a UDP datagram is at most 65507 bytes anyway). */
#define SOCK_IO_MAX 65536

/* The socket behind fd; *nonblock = whether its open file has O_NONBLOCK. */
static int socket_of(int fd, socket_t **out, int *nonblock)
{
    file_t *file = fd_get(process_current(), fd);

    if (!file)
        return -EBADF;

    if (file->type != FILE_SOCKET)
        return -ENOTSOCK;

    *out = file->socket;
    *nonblock = (file->flags & O_NONBLOCK) != 0;
    return 0;
}

static int sockaddr_from_caller(uaddr_t src, uint32_t len, uint32_t *addr, uint16_t *port)
{
    struct sockaddr_in sin;

    if (len < sizeof(sin))
        return -EINVAL;

    if (from_caller(&sin, src, sizeof(sin)) != 0)
        return -EFAULT;

    if (sin.sin_family != AF_INET)
        return -EAFNOSUPPORT;

    *addr = ntohl(sin.sin_addr.s_addr);
    *port = ntohs(sin.sin_port);
    return 0;
}

/* Writes addr:port to dst (at most *len_ptr bytes) and stores the full size in *len_ptr. */
static int sockaddr_to_caller(uaddr_t dst, uaddr_t len_ptr, uint32_t addr, uint16_t port)
{
    struct sockaddr_in sin;
    uint32_t len;

    if (from_caller(&len, len_ptr, sizeof(len)) != 0)
        return -EFAULT;

    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr.s_addr = htonl(addr);

    if (to_caller(dst, &sin, len < sizeof(sin) ? len : sizeof(sin)) != 0)
        return -EFAULT;

    len = sizeof(sin);

    return to_caller(len_ptr, &len, sizeof(len)) != 0 ? -EFAULT : 0;
}

/* socket(domain, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol) */
static int32_t sock_new(const uintptr_t *a)
{
    socket_t *so;
    file_t *file;
    int type = (int)a[1] & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    int err = sock_create((int)a[0], type, (int)a[2], &so);

    if (err)
        return err;

    err = file_socket(so, &file);

    if (err)
    {
        sock_close(so);
        return err;
    }

    if (a[1] & SOCK_NONBLOCK)
        file->flags |= O_NONBLOCK;

    process_t *proc = process_current();
    int fd = fd_install(proc, file);

    if (fd < 0)
        file_close(file);
    else if (a[1] & SOCK_CLOEXEC)
        G(proc)->fd_flags[fd] = FD_CLOEXEC;

    return fd;
}

/* accept(fd, &addr, &addrlen): a new descriptor for the next connection. */
static int32_t sock_accept_call(socket_t *so, const uintptr_t *a, int nonblock)
{
    socket_t *nso;
    file_t *file;
    int err = sock_accept(so, &nso, nonblock);

    if (err)
        return err;

    err = file_socket(nso, &file);

    if (err)
    {
        sock_close(nso);
        return err;
    }

    int fd = fd_install(process_current(), file);

    if (fd < 0)
    {
        file_close(file);
        return fd;
    }

    if (a[1])
    {
        err = sockaddr_to_caller(a[1], a[2], nso->remote_addr, nso->remote_port);

        if (err)
            return err;                 /* like Linux, the connection is still on fd */
    }

    return fd;
}

static int32_t sock_send_call(socket_t *so, const uintptr_t *a, int nonblock)
{
    uint32_t len = a[2];
    int flags = (int)a[3] | (nonblock ? MSG_DONTWAIT : 0);
    uint32_t addr;
    uint16_t port;

    /* A stream takes what it can in one call; the caller sends the rest. */
    if (so->type == SOCK_STREAM && len > SOCK_IO_MAX)
        len = SOCK_IO_MAX;

    if (len > SOCK_IO_MAX)
        return -EMSGSIZE;

    if (a[4])
    {
        int err = sockaddr_from_caller(a[4], a[5], &addr, &port);

        if (err)
            return err;
    }

    char *buf = kmalloc(len ? len : 1);

    if (!buf)
        return -ENOMEM;

    int32_t r = from_caller(buf, a[1], len) != 0 ? -EFAULT
              : sock_sendto(so, buf, len, flags, a[4] ? &addr : 0, a[4] ? &port : 0);

    kfree(buf);
    return r;
}

static int32_t sock_recv_call(socket_t *so, const uintptr_t *a, int nonblock)
{
    uint32_t len = a[2] < SOCK_IO_MAX ? a[2] : SOCK_IO_MAX;
    process_t *proc = process_current();

    /* Fail before taking a datagram if it could not be stored. */
    if (is_user(proc) && len && !vmm_user_range_ok(proc->page_directory, a[1], len, 1))
        return -EFAULT;

    char *buf = kmalloc(len ? len : 1);

    if (!buf)
        return -ENOMEM;

    uint32_t addr;
    uint16_t port;
    int32_t n = sock_recvfrom(so, buf, len, (int)a[3] | (nonblock ? MSG_DONTWAIT : 0), &addr, &port);

    if (n > 0 && to_caller(a[1], buf, (uint32_t)n) != 0)
        n = -EFAULT;

    kfree(buf);

    if (n >= 0 && a[4])
    {
        int err = sockaddr_to_caller(a[4], a[5], addr, port);

        if (err)
            return err;
    }

    return n;
}

/*
 * One socket operation, its arguments in a[] (as socketcall passes them
 * or, for the direct calls such as socket(359), from the registers).
 */
static int32_t socket_op(uint32_t op, const uintptr_t *a)
{
    if (op == SOCKOP_SOCKET)
        return sock_new(a);

    socket_t *so;
    int nonblock;
    int err = socket_of((int)a[0], &so, &nonblock);

    if (err)
        return err;

    uint32_t addr;
    uint16_t port;

    switch (op)
    {
        case SOCKOP_BIND:
        case SOCKOP_CONNECT:
            err = sockaddr_from_caller(a[1], a[2], &addr, &port);

            if (err)
                return err;

            return op == SOCKOP_BIND ? sock_bind(so, addr, port)
                                     : sock_connect(so, addr, port, nonblock);

        case SOCKOP_GETSOCKNAME:
        case SOCKOP_GETPEERNAME:
            err = sock_getname(so, op == SOCKOP_GETPEERNAME, &addr, &port);
            return err ? err : sockaddr_to_caller(a[1], a[2], addr, port);

        case SOCKOP_LISTEN:
            return sock_listen(so, (int)a[1]);

        case SOCKOP_ACCEPT:
            return sock_accept_call(so, a, nonblock);

        case SOCKOP_ACCEPT4:
        {
            if (a[3] & ~(uint32_t)(SOCK_NONBLOCK | SOCK_CLOEXEC))
                return -EINVAL;

            int fd = sock_accept_call(so, a, nonblock);
            process_t *proc = process_current();

            if (fd >= 0 && (a[3] & SOCK_NONBLOCK))
                fd_get(proc, fd)->flags |= O_NONBLOCK;

            if (fd >= 0 && (a[3] & SOCK_CLOEXEC))
                G(proc)->fd_flags[fd] = FD_CLOEXEC;

            return fd;
        }

        case SOCKOP_SHUTDOWN:
            return sock_shutdown(so, (int)a[1]);

        case SOCKOP_SENDTO:
            return sock_send_call(so, a, nonblock);

        case SOCKOP_RECVFROM:
            return sock_recv_call(so, a, nonblock);

        case SOCKOP_SETSOCKOPT:
        {
            uint8_t value[16];

            if (a[4] > sizeof(value))
                return -EINVAL;

            if (from_caller(value, a[3], a[4]) != 0)
                return -EFAULT;

            return sock_setsockopt(so, (int)a[1], (int)a[2], value, a[4]);
        }

        case SOCKOP_GETSOCKOPT:
        {
            uint8_t value[16];
            uint32_t len;

            if (from_caller(&len, a[4], sizeof(len)) != 0)
                return -EFAULT;

            if (len > sizeof(value))
                len = sizeof(value);

            err = sock_getsockopt(so, (int)a[1], (int)a[2], value, &len);

            if (err)
                return err;

            if (to_caller(a[3], value, len) != 0 || to_caller(a[4], &len, sizeof(len)) != 0)
                return -EFAULT;

            return 0;
        }
    }

    return -EINVAL;
}

static long sys_socketcall(syscall_args_t *a)
{
    /* Argument words each call takes. */
    static const uint8_t nargs[] =
    {
        [SOCKOP_SOCKET] = 3, [SOCKOP_BIND] = 3, [SOCKOP_CONNECT] = 3,
        [SOCKOP_LISTEN] = 2, [SOCKOP_ACCEPT] = 3,
        [SOCKOP_GETSOCKNAME] = 3, [SOCKOP_GETPEERNAME] = 3,
        [SOCKOP_SENDTO] = 6, [SOCKOP_RECVFROM] = 6, [SOCKOP_SHUTDOWN] = 2,
        [SOCKOP_SETSOCKOPT] = 5, [SOCKOP_GETSOCKOPT] = 5, [SOCKOP_ACCEPT4] = 4,
    };

    uint32_t op = a->a0;
    uint32_t words[6];      /* an ia32 caller's array of 32-bit arguments */
    uintptr_t args[6] = { 0 };

    if (op >= sizeof(nargs) || nargs[op] == 0)
        return -EINVAL;

    if (from_caller(words, a->a1, nargs[op] * sizeof(uint32_t)) != 0)
        return -EFAULT;

    for (int i = 0; i < nargs[op]; i++)
        args[i] = words[i];

    return socket_op(op, args);
}

/* The direct socket calls (Linux 4.3): the same operations, arguments in registers. */
static long socket_direct(syscall_args_t *a, uint32_t op)
{
    uintptr_t args[6] = { a->a0, a->a1, a->a2, a->a3, a->a4, a->a5 };

    return socket_op(op, args);
}

static long sys_socket(syscall_args_t *a)      { return socket_direct(a, SOCKOP_SOCKET); }
static long sys_bind(syscall_args_t *a)        { return socket_direct(a, SOCKOP_BIND); }
static long sys_connect(syscall_args_t *a)     { return socket_direct(a, SOCKOP_CONNECT); }
static long sys_listen(syscall_args_t *a)      { return socket_direct(a, SOCKOP_LISTEN); }
static long sys_accept4(syscall_args_t *a)     { return socket_direct(a, SOCKOP_ACCEPT4); }
static long sys_getsockopt(syscall_args_t *a)  { return socket_direct(a, SOCKOP_GETSOCKOPT); }
static long sys_setsockopt(syscall_args_t *a)  { return socket_direct(a, SOCKOP_SETSOCKOPT); }
static long sys_getsockname(syscall_args_t *a) { return socket_direct(a, SOCKOP_GETSOCKNAME); }
static long sys_getpeername(syscall_args_t *a) { return socket_direct(a, SOCKOP_GETPEERNAME); }
static long sys_sendto(syscall_args_t *a)      { return socket_direct(a, SOCKOP_SENDTO); }
static long sys_recvfrom(syscall_args_t *a)    { return socket_direct(a, SOCKOP_RECVFROM); }
static long sys_shutdown(syscall_args_t *a)    { return socket_direct(a, SOCKOP_SHUTDOWN); }

_Static_assert(ARP_STATE_INCOMPLETE == ARPINFO_INCOMPLETE &&
               ARP_STATE_REACHABLE == ARPINFO_REACHABLE,
               "ARP states must match the arpinfo ABI");

static long sys_arpinfo(syscall_args_t *a)
{
    arp_entry_info_t e;
    int used = arp_get_entry((int)a->a0, &e);

    if (used < 0)
        return -ENOENT;

    if (!used)
        return 0;

    struct arpinfo info;

    memset(&info, 0, sizeof(info));
    put_be32(info.ip, e.ip);
    memcpy(info.mac, e.mac, sizeof(info.mac));
    info.state = e.state;
    copy_name(info.ifname, e.ifname, sizeof(info.ifname));
    info.expires = e.seconds_left;
    info.pending = e.pending;

    return to_caller(a->a1, &info, sizeof(info)) == 0 ? 1 : -EFAULT;
}

/* A process that has socket so open (the first found), 0 if none. */
static uint32_t socket_owner(const void *so)
{
    uint32_t pid = 0;
    uint32_t flags = irq_save();

    for (int i = 0; i < MAX_PROCESS && !pid && so; i++)
    {
        process_t *proc = process_get_slot(i);

        if (proc->state == PROCESS_UNUSED || proc->state == PROCESS_EXITED)
            continue;

        for (int fd = 0; fd < PROCESS_MAX_FD; fd++)
        {
            file_t *f = G(proc)->files[fd];

            if (f && f->type == FILE_SOCKET && f->socket == so)
            {
                pid = proc->pid;
                break;
            }
        }
    }

    irq_restore(flags);
    return pid;
}

/* sockinfo(index, &info): one socket or TCP connection (netstat). */
static long sys_sockinfo(syscall_args_t *a)
{
    sock_info_t s;

    if (!sock_get_info((int)a->a0, &s))
        return -ENOENT;

    struct sockinfo info;

    memset(&info, 0, sizeof(info));
    info.type = (uint32_t)s.type;
    info.protocol = (uint32_t)s.protocol;
    put_be32(info.local_addr, s.local_addr);
    put_be32(info.remote_addr, s.remote_addr);
    info.local_port = s.local_port;
    info.remote_port = s.remote_port;
    copy_name(info.state, s.state, sizeof(info.state));
    info.recv_queued = s.recv_queued;
    info.send_queued = s.send_queued;
    info.pid = socket_owner(s.so);

    return to_caller(a->a1, &info, sizeof(info)) == 0 ? 0 : -EFAULT;
}

/* ---- Linux compatibility (ROADMAP 10 L2): what static busybox / musl programs call ---- */

/* i386 layouts; the x86-64 kernel gets ia32 compat versions in ROADMAP 64-2. */
#ifndef __x86_64__
_Static_assert(sizeof(struct stat64) == 96, "struct stat64 must match Linux i386");
_Static_assert(__builtin_offsetof(struct stat64, st_size) == 44 &&
               __builtin_offsetof(struct stat64, st_ino) == 88,
               "struct stat64 must match Linux i386");
_Static_assert(sizeof(struct linux_rusage) == 72, "struct rusage must match Linux i386");
_Static_assert(sizeof(struct k_sigaction) == 20, "struct k_sigaction must match Linux i386");
#endif
_Static_assert(sizeof(struct statx) == 256 &&
               __builtin_offsetof(struct statx, stx_mtime) == 112 &&
               __builtin_offsetof(struct statx, stx_dev_minor) == 140,
               "struct statx must match Linux");

static void stat_to_stat64(const struct stat *st, struct stat64 *out)
{
    memset(out, 0, sizeof(*out));
    out->st_dev = st->st_dev;
    out->__st_ino = st->st_ino;
    out->st_ino = st->st_ino;
    out->st_mode = st->st_mode;
    out->st_nlink = st->st_nlink;
    out->st_uid = st->st_uid;
    out->st_gid = st->st_gid;
    out->st_rdev = st->st_rdev;
    out->st_size = st->st_size;
    out->st_blksize = st->st_blksize;
    out->st_blocks = st->st_blocks;
    out->st_atime = (unsigned long)st->st_atime;
    out->st_mtime = (unsigned long)st->st_mtime;
    out->st_ctime = (unsigned long)st->st_ctime;
}

static void stat_to_statx(const struct stat *st, struct statx *out)
{
    memset(out, 0, sizeof(*out));
    out->stx_mask = STATX_BASIC_STATS;
    out->stx_blksize = st->st_blksize;
    out->stx_nlink = st->st_nlink;
    out->stx_uid = st->st_uid;
    out->stx_gid = st->st_gid;
    out->stx_mode = st->st_mode;
    out->stx_ino = st->st_ino;
    out->stx_size = st->st_size;
    out->stx_blocks = st->st_blocks;
    out->stx_atime.tv_sec = st->st_atime;
    out->stx_mtime.tv_sec = st->st_mtime;
    out->stx_ctime.tv_sec = st->st_ctime;
    out->stx_rdev_minor = st->st_rdev;
    out->stx_dev_minor = st->st_dev;
}

/*
 * Resolves the (dirfd, path) pair of an *at() call into *path_out (an
 * absolute path, or one relative to the working directory). Only
 * AT_FDCWD and absolute paths can be resolved: an open directory does not
 * remember its path. With AT_EMPTY_PATH, an empty path means dirfd itself:
 * *file_out is set and the path left empty. Returns 0 or -errno.
 */
static int at_path(int dirfd, uaddr_t upath, int flags, char *path_out, file_t **file_out)
{
    int err = path_from_caller(path_out, upath);

    *file_out = 0;

    if (err != 0)
        return err;

    if (path_out[0] == '\0')
    {
        if (!(flags & AT_EMPTY_PATH))
            return -ENOENT;

        if (dirfd == AT_FDCWD)
        {
            strcpy(path_out, ".");
            return 0;
        }

        *file_out = fd_get(process_current(), dirfd);
        return *file_out ? 0 : -EBADF;
    }

    if (path_out[0] == '/' || dirfd == AT_FDCWD)
        return 0;

    file_t *dir = fd_get(process_current(), dirfd);

    if (!dir)
        return -EBADF;

    if (dir->type != FILE_INODE || dir->inode->type != INODE_DIR)
        return -ENOTDIR;

    klog("[syscall] pid %u: a path relative to an open directory (fd %d) is not supported\n",
         process_current()->pid, dirfd);

    return -EOPNOTSUPP;
}

/* The stat of (dirfd, path) for the *at() calls. */
static int at_stat(int dirfd, uaddr_t upath, int flags, struct stat *st)
{
    char path[PATH_MAX];
    file_t *file;
    int err = at_path(dirfd, upath, flags, path, &file);

    if (err != 0)
        return err;

    return file ? file_stat(file, st) : vfs_stat(path, st);
}

/* ---- File times: utimensat, utimes, futimesat ---- */

/*
 * Sets the mtime of (dirfd, upath), or of dirfd itself when upath is 0
 * (futimens). now: use the current time; omit: change nothing. Only the
 * mtime is kept (there is no atime); ctime becomes now.
 */
static int32_t set_mtime_at(int dirfd, uaddr_t upath, int flags, uint32_t mtime, int now, int omit)
{
    char path[PATH_MAX];
    file_t *file = 0;
    inode_t *inode;
    int err;

    if (now)
        mtime = rtc_now();

    if (upath == 0)
    {
        file = fd_get(process_current(), dirfd);

        if (!file)
            return -EBADF;
    }
    else if ((err = at_path(dirfd, upath, flags & AT_EMPTY_PATH, path, &file)) != 0)
        return err;

    if (file)
    {
        /* Pipes and sockets have no stored times to change. */
        if (omit || file->type != FILE_INODE)
            return 0;

        return vfs_set_mtime(file->inode, mtime);
    }

    if ((err = vfs_lookup(path, &inode)) != 0)
        return err;

    if (!omit)
        err = vfs_set_mtime(inode, mtime);

    inode_put(inode);
    return err;
}

/* utimensat(dirfd, path, times[2], flags), times as 32-bit (time64 = 0) or 64-bit timespecs. */
static long utimensat_call(syscall_args_t *a, int time64)
{
    uint32_t sec = 0;
    long nsec = UTIME_NOW;

    if (a->a2)
    {
        if (time64)
        {
            struct linux_timespec64 ts[2];

            if (from_caller(ts, a->a2, sizeof(ts)) != 0)
                return -EFAULT;

            sec = (uint32_t)ts[1].tv_sec;
            nsec = (long)ts[1].tv_nsec;
        }
        else
        {
            struct linux_timespec ts[2];

            if (from_caller(ts, a->a2, sizeof(ts)) != 0)
                return -EFAULT;

            sec = (uint32_t)ts[1].tv_sec;
            nsec = ts[1].tv_nsec;
        }

        if (nsec != UTIME_NOW && nsec != UTIME_OMIT && (nsec < 0 || nsec >= 1000000000))
            return -EINVAL;
    }

    if (a->a3 & ~(uint32_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return -EINVAL;

    return set_mtime_at((int)a->a0, a->a1, (int)a->a3, sec, nsec == UTIME_NOW, nsec == UTIME_OMIT);
}

static long sys_utimensat(syscall_args_t *a)
{
    return utimensat_call(a, 0);
}

static long sys_utimensat_time64(syscall_args_t *a)
{
    return utimensat_call(a, 1);
}

/* futimesat(dirfd, path, tv[2]) and utimes(path, tv[2]): timevals, 0 = now. */
static int32_t futimesat_call(int dirfd, uaddr_t upath, uaddr_t utv)
{
    struct linux_timeval tv[2];

    if (!upath)
        return -EFAULT;

    if (utv)
    {
        if (from_caller(tv, utv, sizeof(tv)) != 0)
            return -EFAULT;

        if (tv[1].tv_usec < 0 || tv[1].tv_usec >= 1000000)
            return -EINVAL;
    }

    return set_mtime_at(dirfd, upath, 0, utv ? (uint32_t)tv[1].tv_sec : 0, !utv, 0);
}

static long sys_futimesat(syscall_args_t *a)
{
    return futimesat_call((int)a->a0, a->a1, a->a2);
}

static long sys_utimes(syscall_args_t *a)
{
    return futimesat_call(AT_FDCWD, a->a0, a->a1);
}

/* ---- sendfile ---- */

/*
 * sendfile(out, in, &offset, count): copies from in to out through a
 * kernel buffer. With an offset, reads from there and stores where it
 * stopped, leaving in's own offset alone. A regular file is copied up to
 * count or its end; a pipe or socket gives what one read returns.
 */
static long sendfile_call(syscall_args_t *a, int off64)
{
    process_t *proc = process_current();
    file_t *out = fd_get(proc, (int)a->a0);
    file_t *in = fd_get(proc, (int)a->a1);
    uint32_t count = a->a3;

    if (!out || !in)
        return -EBADF;

    int regular = in->type == FILE_INODE && in->inode->type == INODE_FILE;
    uint32_t pos;

    if (a->a2)
    {
        if (!regular)
            return -ESPIPE;

        if (off64)
        {
            long long off;

            if (from_caller(&off, a->a2, sizeof(off)) != 0)
                return -EFAULT;

            if (off < 0)
                return -EINVAL;

            if (off > 0x7FFFFFFF)
                return 0;

            pos = (uint32_t)off;
        }
        else
        {
            int32_t off;

            if (from_caller(&off, a->a2, sizeof(off)) != 0)
                return -EFAULT;

            if (off < 0)
                return -EINVAL;

            pos = (uint32_t)off;
        }
    }
    else
        pos = regular ? in->offset : 0;

    if (count > 0x7FFFF000)
        count = 0x7FFFF000;

    if (count == 0)
        return 0;

    char *buf = kmalloc(chunk_size(count));

    if (!buf)
        return -ENOMEM;

    uint32_t done = 0;
    int32_t error = 0;

    while (done < count)
    {
        uint32_t chunk = chunk_size(count - done);
        int n = regular ? file_read_at(in, buf, chunk, pos) : file_read(in, buf, chunk);

        if (n <= 0)
        {
            error = n;
            break;
        }

        int w = file_write(out, buf, (uint32_t)n);

        if (w < 0)
        {
            error = w;
            break;
        }

        done += (uint32_t)w;
        pos += (uint32_t)w;

        if (!regular || w < n || (uint32_t)n < chunk)
            break;
    }

    kfree(buf);

    if (a->a2)
    {
        long long off = pos;

        /* The low word first: an off_t is its first four bytes. */
        if (to_caller(a->a2, &off, off64 ? sizeof(off) : sizeof(int32_t)) != 0)
            return -EFAULT;
    }
    else if (regular)
        in->offset = pos;

    return done > 0 ? (int32_t)done : error;
}

static long sys_sendfile(syscall_args_t *a)
{
    return sendfile_call(a, 0);
}

static long sys_sendfile64(syscall_args_t *a)
{
    return sendfile_call(a, 1);
}

/* ---- sysinfo, getgroups ---- */

static long sys_sysinfo(syscall_args_t *a)
{
    struct linux_sysinfo info;
    uint32_t flags = irq_save();
    unsigned short procs = 0;

    for (int i = 0; i < MAX_PROCESS; i++)
        procs += process_get_slot(i)->state != PROCESS_UNUSED;

    irq_restore(flags);

    memset(&info, 0, sizeof(info));
    info.uptime = (long)pit_uptime_seconds();
    info.totalram = pmm_total_frame_count();
    info.freeram = pmm_free_frame_count();
    info.procs = procs;
    info.mem_unit = PAGE_SIZE;

    return to_caller(a->a0, &info, sizeof(info));
}

/* getgroups(size, list): every process is root with no supplementary groups. */
static long sys_getgroups(syscall_args_t *a)
{
    (void)a;
    return 0;
}

static int32_t stat64_to_caller(uaddr_t dst, const struct stat *st)
{
    struct stat64 st64;

    stat_to_stat64(st, &st64);

    return to_caller(dst, &st64, sizeof(st64));
}

/* stat64(path, &st64) and lstat64: there are no symbolic links, so they are the same. */
static long sys_stat64(syscall_args_t *a)
{
    char path[PATH_MAX];
    struct stat st;
    int err;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_stat(path, &st)) != 0)
        return err;

    return stat64_to_caller(a->a1, &st);
}

static long sys_fstat64(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    struct stat st;

    if (!file)
        return -EBADF;

    int err = file_stat(file, &st);

    return err != 0 ? err : stat64_to_caller(a->a1, &st);
}

/* fstatat64(dirfd, path, &st64, flags) */
static long sys_fstatat64(syscall_args_t *a)
{
    struct stat st;
    int err = at_stat((int)a->a0, a->a1, (int)a->a3, &st);

    return err != 0 ? err : stat64_to_caller(a->a2, &st);
}

/* statx(dirfd, path, flags, mask, &statx): the basic fields, whatever mask asks for. */
static long sys_statx(syscall_args_t *a)
{
    struct stat st;
    struct statx stx;
    int err = at_stat((int)a->a0, a->a1, (int)a->a2, &st);

    if (err != 0)
        return err;

    stat_to_statx(&st, &stx);

    return to_caller(a->a4, &stx, sizeof(stx));
}

/* access(path, mode) and faccessat: no permissions, only whether it exists (X_OK: a file or directory). */
static int32_t check_access(const struct stat *st, uint32_t mode)
{
    if ((mode & X_OK) && !S_ISREG(st->st_mode) && !S_ISDIR(st->st_mode))
        return -EACCES;

    return 0;
}

static long sys_access(syscall_args_t *a)
{
    char path[PATH_MAX];
    struct stat st;
    int err;

    if (a->a1 & ~(uint32_t)(R_OK | W_OK | X_OK))
        return -EINVAL;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_stat(path, &st)) != 0)
        return err;

    return check_access(&st, a->a1);
}

/* faccessat(dirfd, path, mode, flags) */
static long sys_faccessat(syscall_args_t *a)
{
    struct stat st;
    int err;

    if (a->a2 & ~(uint32_t)(R_OK | W_OK | X_OK))
        return -EINVAL;

    if ((err = at_stat((int)a->a0, a->a1, (int)a->a3, &st)) != 0)
        return err;

    return check_access(&st, a->a2);
}

/*
 * chmod / chown and their f-, l- and -at forms. Files have fixed
 * permissions and every process is root, so these only check that the
 * file is there and succeed, as cp -p and tar expect.
 */
static long sys_chmod(syscall_args_t *a)    /* chmod, chown, lchown (path first) */
{
    char path[PATH_MAX];
    struct stat st;
    int err = path_from_caller(path, a->a0);

    return err ? err : vfs_stat(path, &st);
}

static long sys_fchmod(syscall_args_t *a)   /* fchmod, fchown */
{
    return fd_get(process_current(), (int)a->a0) ? 0 : -EBADF;
}

static long sys_fchmodat(syscall_args_t *a) /* fchmodat(dirfd, path, mode) */
{
    struct stat st;

    return at_stat((int)a->a0, a->a1, 0, &st);
}

static long sys_fchownat(syscall_args_t *a) /* fchownat(dirfd, path, uid, gid, flags) */
{
    struct stat st;

    return at_stat((int)a->a0, a->a1, (int)a->a4, &st);
}

/*
 * readlink: the only links are procfs's (/proc/<pid>/exe, cwd, fd/N);
 * anything else that exists is -EINVAL, as for a file that is not a link.
 */
static int32_t do_readlink(const char *path, uaddr_t ubuf, uint32_t size)
{
    char abs[PATH_MAX], target[PATH_MAX];
    struct stat st;
    int err;

    if (vfs_abspath(vfs_getcwd(), path, abs) != 0)
        return -ENAMETOOLONG;

    int n = procfs_readlink(abs, target, size < sizeof(target) ? size : sizeof(target));

    if (n >= 0)
        return (err = to_caller(ubuf, target, (uint32_t)n)) != 0 ? err : n;

    if ((err = vfs_stat(abs, &st)) != 0)
        return err;

    return -EINVAL;
}

static long sys_readlink(syscall_args_t *a)
{
    char path[PATH_MAX];
    int err;

    if ((int32_t)a->a2 <= 0)
        return -EINVAL;

    if ((err = path_from_caller(path, a->a0)) != 0)
        return err;

    return do_readlink(path, a->a1, a->a2);
}

/* readlinkat(dirfd, path, buf, size) */
static long sys_readlinkat(syscall_args_t *a)
{
    char path[PATH_MAX];
    file_t *file;
    int err;

    if ((int32_t)a->a3 <= 0)
        return -EINVAL;

    if ((err = at_path((int)a->a0, a->a1, 0, path, &file)) != 0)
        return err;

    return file ? -EINVAL : do_readlink(path, a->a2, a->a3);
}

/* _llseek(fd, offset_high, offset_low, &result, whence): the 64-bit lseek musl uses. */
static long sys_llseek(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    if (!file)
        return -EBADF;

    /* Files are below 8 MB: the offset must fit in 32 bits (signed). */
    if (a->a1 != ((int32_t)a->a2 < 0 ? 0xFFFFFFFFu : 0))
        return -EINVAL;

    int32_t pos = file_seek(file, (int32_t)a->a2, (int)a->a4);

    if (pos < 0)
        return pos;

    long long result = pos;

    return to_caller(a->a3, &result, sizeof(result));
}

/* wait4(pid, &status, options, &rusage) and waitpid(pid, &status, options). */
static int32_t do_wait(int pid, uaddr_t ustatus, uint32_t options, uaddr_t urusage)
{
    int status;

    /* The thread flags (__WALL, __WCLONE) are accepted and change nothing. */
    int got = process_waitpid(pid, &status, (int)(options & (WNOHANG | WUNTRACED | WCONTINUED)));

    if (got > 0 && ustatus && to_caller(ustatus, &status, sizeof(status)) != 0)
        return -EFAULT;

    if (got >= 0 && urusage)
    {
        struct linux_rusage ru;

        memset(&ru, 0, sizeof(ru));

        if (to_caller(urusage, &ru, sizeof(ru)) != 0)
            return -EFAULT;
    }

    return got;
}

static long sys_waitpid(syscall_args_t *a)
{
    return do_wait((int)a->a0, a->a1, a->a2, 0);
}

static long sys_wait4(syscall_args_t *a)
{
    return do_wait((int)a->a0, a->a1, a->a2, a->a3);
}

static void copy_field(char *dst, const char *src)
{
    copy_name(dst, src, UTSNAME_LEN);
}

/*
 * prctl(option, arg2, ...): only the thread's name (PR_SET_NAME /
 * PR_GET_NAME, 16 bytes with the NUL), which ps and /proc/<pid>/comm
 * show. busybox renames itself after running an applet via
 * /proc/self/exe. Anything else is -EINVAL.
 */
static long sys_prctl(syscall_args_t *a)
{
    process_t *proc = process_current();
    char name[PROCESS_NAME_LEN];

    switch (a->a0)
    {
        case PR_SET_NAME:
            memset(name, 0, sizeof(name));

            /* Longer names are cut, not refused: read byte by byte up to the limit. */
            for (uint32_t i = 0; i < sizeof(name) - 1; i++)
            {
                if (from_caller(&name[i], a->a1 + i, 1) != 0)
                    return -EFAULT;

                if (!name[i])
                    break;
            }

            memcpy(proc->name, name, sizeof(name));
            return 0;

        case PR_GET_NAME:
            memcpy(name, proc->name, sizeof(name));
            name[sizeof(name) - 1] = '\0';
            return to_caller(a->a1, name, sizeof(name));

        default:
            return -EINVAL;
    }
}

static long sys_uname(syscall_args_t *a)
{
    struct utsname u;

    memset(&u, 0, sizeof(u));
    copy_field(u.sysname, "RoxyOS");
    copy_field(u.nodename, "roxy");
    copy_field(u.release, "0.10");
    copy_field(u.version, __DATE__ " " __TIME__);
    copy_field(u.machine, "i686");
    copy_field(u.domainname, "(none)");

    return to_caller(a->a0, &u, sizeof(u));
}

/* getuid, geteuid, getgid, getegid (16- and 32-bit): there is only root. */
static long sys_getid(syscall_args_t *a)
{
    (void)a;

    return 0;
}

static long sys_getppid(syscall_args_t *a)
{
    (void)a;

    process_t *parent = G(process_current())->parent;

    return parent ? (int32_t)parent->pid : 0;
}

static long sys_getpgrp(syscall_args_t *a)
{
    (void)a;

    return (int32_t)G(process_current())->pgid;
}

static long sys_umask(syscall_args_t *a)
{
    process_t *proc = process_current();
    uint32_t old = G(proc)->umask;

    G(proc)->umask = a->a0 & 0777;

    return (int32_t)old;
}

/* tkill(tid, sig): to one thread. */
static long sys_tkill(syscall_args_t *a)
{
    if ((int32_t)a->a0 <= 0)
        return -EINVAL;

    return process_send_thread_signal(0, (int)a->a0, (int)a->a1);
}

/* tgkill(tgid, tid, sig): to thread tid, which must be in process tgid. */
static long sys_tgkill(syscall_args_t *a)
{
    if ((int32_t)a->a0 <= 0 || (int32_t)a->a1 <= 0)
        return -EINVAL;

    return process_send_thread_signal((int)a->a0, (int)a->a1, (int)a->a2);
}

/*
 * pause(): sleeps until a signal is caught (-EINTR, after the handler) or
 * ends the process. A stop ends the sleep too, and the call starts again
 * on SIGCONT (process_syscall_exit).
 */
static long sys_pause(syscall_args_t *a)
{
    (void)a;

    wait_queue_t wq = WAIT_QUEUE_INIT;
    uint32_t flags = irq_save();

    while (wait_queue_sleep(&wq, 1) == 0)
        ;

    irq_restore(flags);

    return -EINTR;
}

/* ---- Clocks ---- */

/* The time of clock clk now: seconds and milliseconds. Returns 0 or -EINVAL. */
static int clock_read(uint32_t clk, uint32_t *sec, uint32_t *ms)
{
    switch (clk)
    {
        case CLOCK_REALTIME:
        case CLOCK_REALTIME_COARSE:
            rtc_now_split(sec, ms);
            return 0;

        case CLOCK_MONOTONIC:
        case CLOCK_MONOTONIC_RAW:
        case CLOCK_MONOTONIC_COARSE:
        case CLOCK_BOOTTIME:
            pit_uptime_split(sec, ms);
            return 0;

        default:
            return -EINVAL;
    }
}

/* clock_gettime(clk, &ts) with a 32-bit (time64 = 0) or 64-bit timespec. */
static int32_t clock_gettime_to(uint32_t clk, uaddr_t dst, int time64)
{
    uint32_t sec, ms;
    int err = clock_read(clk, &sec, &ms);

    if (err != 0)
        return err;

    if (time64)
    {
        struct linux_timespec64 ts = { sec, ms * 1000000 };

        return to_caller(dst, &ts, sizeof(ts));
    }

    struct linux_timespec ts = { (long)sec, (long)(ms * 1000000) };

    return to_caller(dst, &ts, sizeof(ts));
}

static long sys_clock_gettime(syscall_args_t *a)
{
    return clock_gettime_to(a->a0, a->a1, 0);
}

static long sys_clock_gettime64(syscall_args_t *a)
{
    return clock_gettime_to(a->a0, a->a1, 1);
}

/* clock_getres(clk, &ts): the clocks step in milliseconds. */
static int32_t clock_getres_to(uint32_t clk, uaddr_t dst, int time64)
{
    uint32_t sec, ms;
    int err = clock_read(clk, &sec, &ms);

    if (err != 0 || !dst)
        return err;

    if (time64)
    {
        struct linux_timespec64 ts = { 0, 1000000 };

        return to_caller(dst, &ts, sizeof(ts));
    }

    struct linux_timespec ts = { 0, 1000000 };

    return to_caller(dst, &ts, sizeof(ts));
}

static long sys_clock_getres(syscall_args_t *a)
{
    return clock_getres_to(a->a0, a->a1, 0);
}

static long sys_clock_getres_time64(syscall_args_t *a)
{
    return clock_getres_to(a->a0, a->a1, 1);
}

/* gettimeofday(&tv, &tz): tz (struct timezone, two ints) is zeros. */
static long sys_gettimeofday(syscall_args_t *a)
{
    uint32_t sec, ms;

    rtc_now_split(&sec, &ms);

    if (a->a0)
    {
        struct linux_timeval tv = { (long)sec, (long)(ms * 1000) };

        if (to_caller(a->a0, &tv, sizeof(tv)) != 0)
            return -EFAULT;
    }

    if (a->a1)
    {
        int tz[2] = { 0, 0 };

        if (to_caller(a->a1, tz, sizeof(tz)) != 0)
            return -EFAULT;
    }

    return 0;
}

/*
 * Sleeps for sec seconds + nsec nanoseconds (rounded up to milliseconds).
 * Returns 0, or -EINTR if the process is killed or stopped, with the
 * time left in *left_sec / *left_ms. (A stop restarts the call from the
 * start when the process continues: process_syscall_exit.)
 */
static int nap(uint32_t sec, uint32_t nsec, uint32_t *left_sec, uint32_t *left_ms)
{
    uint32_t extra_ms = nsec / 1000000 + (nsec % 1000000 != 0);

    while (sec > 0 || extra_ms > 0)
    {
        /* In pieces of at most 1000 s so the milliseconds fit in 32 bits. */
        uint32_t part = sec > 1000 ? 1000 : sec;
        uint32_t ms = part * 1000 + extra_ms;
        uint32_t start = pit_get_ticks();
        wait_queue_t wq = WAIT_QUEUE_INIT;

        sec -= part;
        extra_ms = 0;

        uint32_t flags = irq_save();
        int r = wait_queue_sleep_timeout(&wq, 1, ms_to_ticks(ms));
        irq_restore(flags);

        if (r < 0)
        {
            uint32_t slept = ticks_to_ms(pit_get_ticks() - start);
            uint32_t rest = slept < ms ? ms - slept : 0;

            *left_sec = sec + rest / 1000;
            *left_ms = rest % 1000;
            return -EINTR;
        }
    }

    return 0;
}

/*
 * clock_nanosleep(clk, flags, &req, &rem) and nanosleep(&req, &rem), with
 * 32-bit or 64-bit timespecs. TIMER_ABSTIME: req is a time of clock clk.
 */
static int32_t do_nanosleep(uint32_t clk, uint32_t flags, uaddr_t ureq, uaddr_t urem, int time64)
{
    long long sec;
    long nsec;

    if (time64)
    {
        struct linux_timespec64 ts;

        if (from_caller(&ts, ureq, sizeof(ts)) != 0)
            return -EFAULT;

        sec = ts.tv_sec;
        nsec = (long)ts.tv_nsec;

        if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
            return -EINVAL;
    }
    else
    {
        struct linux_timespec ts;

        if (from_caller(&ts, ureq, sizeof(ts)) != 0)
            return -EFAULT;

        sec = ts.tv_sec;
        nsec = ts.tv_nsec;
    }

    if (sec < 0 || nsec < 0 || nsec >= 1000000000)
        return -EINVAL;

    uint32_t now_sec, now_ms;
    int err = clock_read(clk, &now_sec, &now_ms);

    if (err != 0)
        return err;

    if (flags & TIMER_ABSTIME)
    {
        /* Turn the deadline into a duration (0 if it has passed). */
        long long d_ns = (long long)nsec - (long long)now_ms * 1000000;

        sec -= now_sec;

        if (d_ns < 0)
        {
            d_ns += 1000000000;
            sec--;
        }

        nsec = (long)d_ns;

        if (sec < 0)
            return 0;

        urem = 0;               /* not written for an absolute sleep */
    }

    if (sec > 0x7FFFFFFF)
        sec = 0x7FFFFFFF;

    uint32_t left_sec, left_ms;

    err = nap((uint32_t)sec, (uint32_t)nsec, &left_sec, &left_ms);

    if (err == -EINTR && urem)
    {
        int put;

        if (time64)
        {
            struct linux_timespec64 rem = { left_sec, left_ms * 1000000 };

            put = to_caller(urem, &rem, sizeof(rem));
        }
        else
        {
            struct linux_timespec rem = { (long)left_sec, (long)(left_ms * 1000000) };

            put = to_caller(urem, &rem, sizeof(rem));
        }

        if (put != 0)
            return -EFAULT;
    }

    return err;
}

static long sys_nanosleep(syscall_args_t *a)
{
    return do_nanosleep(CLOCK_MONOTONIC, 0, a->a0, a->a1, 0);
}

static long sys_clock_nanosleep(syscall_args_t *a)
{
    return do_nanosleep(a->a0, a->a1, a->a2, a->a3, 0);
}

static long sys_clock_nanosleep_time64(syscall_args_t *a)
{
    return do_nanosleep(a->a0, a->a1, a->a2, a->a3, 1);
}

/* ---- Signals (abi.h, kernel/signal.c) ---- */

/* Whether sig's default action is to do nothing. */
static int ignored_by_default(int sig)
{
    return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT;
}

/* rt_sigaction(sig, &act, &oldact, sigsetsize) */
static long sys_rt_sigaction(syscall_args_t *a)
{
    process_t *proc = process_current();
    int sig = (int)a->a0;
    struct k_sigaction act, old;

    if (a->a3 != KSIGSET_SIZE || sig < 1 || sig > 64)
        return -EINVAL;

    if (a->a1 && (sig == SIGKILL || sig == SIGSTOP))
        return -EINVAL;

    if (a->a1 && from_caller(&act, a->a1, sizeof(act)) != 0)
        return -EFAULT;

    old = G(proc)->sig_actions[sig];

    if (a->a2 && to_caller(a->a2, &old, sizeof(old)) != 0)
        return -EFAULT;

    if (a->a1)
    {
        uint32_t flags = irq_save();

        G(proc)->sig_actions[sig] = act;

        /* Now ignored: a pending one is dropped, in every thread (POSIX). */
        if (act.handler == SIG_IGN || (act.handler == SIG_DFL && ignored_by_default(sig)))
            process_discard_signal(proc, sig);

        irq_restore(flags);
    }

    return 0;
}

/* rt_sigpending(&set, sigsetsize): blocked signals that are waiting. */
static long sys_rt_sigpending(syscall_args_t *a)
{
    process_t *proc = process_current();
    ksigset_t set = proc->sig_pending & proc->sig_mask;

    if (a->a1 != KSIGSET_SIZE)
        return -EINVAL;

    return to_caller(a->a0, &set, sizeof(set));
}

/*
 * rt_sigsuspend(&mask, sigsetsize): sets the mask and sleeps until a
 * signal is caught (or ends the process). Always -EINTR; the old mask
 * comes back when the handler returns (signal_deliver keeps it).
 */
static long sys_rt_sigsuspend(syscall_args_t *a)
{
    process_t *proc = process_current();
    ksigset_t set;

    if (a->a1 != KSIGSET_SIZE)
        return -EINVAL;

    if (from_caller(&set, a->a0, sizeof(set)) != 0)
        return -EFAULT;

    uint32_t flags = irq_save();

    /* Restarted after a stop: the mask to go back to is already saved. */
    if (!proc->sig_restore_mask)
    {
        proc->sig_saved_mask = proc->sig_mask;
        proc->sig_restore_mask = 1;
    }

    proc->sig_mask = set & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));

    wait_queue_t wq = WAIT_QUEUE_INIT;

    while (wait_queue_sleep(&wq, 1) == 0)
        ;

    irq_restore(flags);

    return -EINTR;
}

static long sys_sigreturn(syscall_args_t *a)
{
    return signal_sigreturn(a->frame, 0);
}

static long sys_rt_sigreturn(syscall_args_t *a)
{
    return signal_sigreturn(a->frame, 1);
}

/* sigaltstack(&ss, &old): per thread; see abi.h. */
static long sys_sigaltstack(syscall_args_t *a)
{
    process_t *proc = process_current();
    stack_t ss, old;
    int err;

    if (!is_user(proc))
        return -EPERM;

    signal_get_altstack(proc, frame_user_sp(a->frame), &old);

    if (a->a0)
    {
        if (from_caller(&ss, a->a0, sizeof(ss)) != 0)
            return -EFAULT;

        if ((err = signal_set_altstack(proc, frame_user_sp(a->frame), &ss)) != 0)
            return err;
    }

    return a->a1 ? to_caller(a->a1, &old, sizeof(old)) : 0;
}

/*
 * rt_sigqueueinfo(tgid, sig, &info) / rt_tgsigqueueinfo(tgid, tid, sig,
 * &info): sig with the caller's siginfo. To another process the code must
 * be negative (SI_QUEUE ...): a program cannot pose as the kernel or kill().
 */
static int32_t do_sigqueueinfo(int tgid, int tid, int sig, uaddr_t uinfo)
{
    process_t *proc = process_current();
    siginfo_t info;

    if (from_caller(&info, uinfo, sizeof(info)) != 0)
        return -EFAULT;

    if ((info.si_code >= 0 || info.si_code == SI_TKILL) && (uint32_t)tgid != G(proc)->pid)
        return -EPERM;

    if (tgid <= 0 || tid < 0)
        return -EINVAL;

    sig_source_t src = { info.si_code, (uint32_t)info.si_pid, 0, 0, (uint32_t)info.si_value.sival_int };

    return process_queue_signal(tgid, tid, sig, &src);
}

static long sys_rt_sigqueueinfo(syscall_args_t *a)
{
    return do_sigqueueinfo((int)a->a0, 0, (int)a->a1, a->a2);
}

static long sys_rt_tgsigqueueinfo(syscall_args_t *a)
{
    if ((int)a->a1 <= 0)
        return -EINVAL;

    return do_sigqueueinfo((int)a->a0, (int)a->a1, (int)a->a2, a->a3);
}

/* ---- ITIMER_REAL: setitimer, getitimer, alarm ---- */

/* A timeval -> timer ticks, rounded up; at most about 24 days. */
static uint32_t timeval_ticks(const struct linux_timeval *tv)
{
    uint32_t sec = tv->tv_sec > 2000000 ? 2000000 : (uint32_t)tv->tv_sec;
    uint32_t usec = (uint32_t)tv->tv_usec;

    return ms_to_ticks(sec * 1000 + usec / 1000 + (usec % 1000 != 0));
}

static void ticks_timeval(uint32_t ticks, struct linux_timeval *tv)
{
    uint32_t ms = ticks_to_ms(ticks);

    tv->tv_sec = (long)(ms / 1000);
    tv->tv_usec = (long)(ms % 1000 * 1000);
}

/* The process's ITIMER_REAL now: time left and period. */
static void itimer_get(process_t *proc, struct linux_itimerval *out)
{
    proc = G(proc);     /* one timer per process */

    uint32_t now = pit_get_ticks();
    uint32_t left = 0;

    if (proc->itimer_deadline && (int32_t)(proc->itimer_deadline - now) > 0)
        left = proc->itimer_deadline - now;
    else if (proc->itimer_deadline)
        left = 1;               /* due: fires on the next tick */

    ticks_timeval(left, &out->it_value);
    ticks_timeval(proc->itimer_interval, &out->it_interval);
}

static void itimer_set(process_t *proc, uint32_t value, uint32_t interval)
{
    proc = G(proc);

    uint32_t flags = irq_save();

    proc->itimer_interval = interval;
    proc->itimer_deadline = value ? pit_get_ticks() + value : 0;

    if (value && proc->itimer_deadline == 0)
        proc->itimer_deadline = 1;

    irq_restore(flags);
}

/* setitimer(which, &new, &old) */
static long sys_setitimer(syscall_args_t *a)
{
    process_t *proc = process_current();
    struct linux_itimerval nv, old;

    if (a->a0 != ITIMER_REAL)
        return -EINVAL;

    if (a->a1 && from_caller(&nv, a->a1, sizeof(nv)) != 0)
        return -EFAULT;

    if (a->a1 && (nv.it_value.tv_sec < 0 || nv.it_value.tv_usec < 0 || nv.it_value.tv_usec >= 1000000 ||
                   nv.it_interval.tv_sec < 0 || nv.it_interval.tv_usec < 0 ||
                   nv.it_interval.tv_usec >= 1000000))
        return -EINVAL;

    itimer_get(proc, &old);

    if (a->a2 && to_caller(a->a2, &old, sizeof(old)) != 0)
        return -EFAULT;

    if (a->a1)
        itimer_set(proc, timeval_ticks(&nv.it_value), timeval_ticks(&nv.it_interval));

    return 0;
}

/* getitimer(which, &value) */
static long sys_getitimer(syscall_args_t *a)
{
    struct linux_itimerval cur;

    if (a->a0 != ITIMER_REAL)
        return -EINVAL;

    itimer_get(process_current(), &cur);

    return to_caller(a->a1, &cur, sizeof(cur));
}

/* alarm(seconds): SIGALRM after that long (0 cancels); returns the seconds left on the old one. */
static long sys_alarm(syscall_args_t *a)
{
    process_t *proc = process_current();
    struct linux_itimerval old;

    itimer_get(proc, &old);

    uint32_t sec = a->a0 > 2000000 ? 2000000 : a->a0;

    itimer_set(proc, ms_to_ticks(sec * 1000), 0);

    return (int32_t)(old.it_value.tv_sec + (old.it_value.tv_usec != 0));
}

/* rt_sigprocmask(how, &set, &oldset, sigsetsize) */
static long sys_rt_sigprocmask(syscall_args_t *a)
{
    process_t *proc = process_current();
    ksigset_t set, old = proc->sig_mask;

    if (a->a3 != KSIGSET_SIZE)
        return -EINVAL;

    if (a->a1)
    {
        if (from_caller(&set, a->a1, sizeof(set)) != 0)
            return -EFAULT;

        switch (a->a0)
        {
            case SIG_BLOCK:
                set |= old;
                break;

            case SIG_UNBLOCK:
                set = old & ~set;
                break;

            case SIG_SETMASK:
                break;

            default:
                return -EINVAL;
        }
    }

    if (a->a2 && to_caller(a->a2, &old, sizeof(old)) != 0)
        return -EFAULT;

    /* SIGKILL and SIGSTOP cannot be blocked. */
    if (a->a1)
        proc->sig_mask = set & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));

    return 0;
}

/* Linux i386 numbers. */
/* ---- Threads ---- */

/* clone(flags, stack, &ptid, &user_desc, &ctid) */
static long sys_clone(syscall_args_t *a)
{
    uint32_t flags = a->a0;
    struct user_desc tls;
    const uint32_t known = 0xFF | CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                           CLONE_VFORK | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS |
                           CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED |
                           CLONE_CHILD_SETTID;

    if (flags & ~known)
    {
        klog("[clone] pid %u: flags 0x%x not supported\n", process_current()->pid, flags & ~known);
        return -EINVAL;
    }

    if ((flags & CLONE_SETTLS) && from_caller(&tls, a->a3, sizeof(tls)) != 0)
        return -EFAULT;

    return process_clone(a->frame, flags, a->a1, a->a2, &tls, a->a4);
}

/* A futex timeout as ticks to wait (at least 1); -EINVAL, -EFAULT, -ETIMEDOUT if it has passed. */
static int futex_ticks(uaddr_t uts, int time64, int absolute, uint32_t clk, uint32_t *ticks)
{
    long long sec;
    long long nsec;

    if (time64)
    {
        struct linux_timespec64 ts;

        if (from_caller(&ts, uts, sizeof(ts)) != 0)
            return -EFAULT;
        sec = ts.tv_sec;
        nsec = ts.tv_nsec;
    }
    else
    {
        struct linux_timespec ts;

        if (from_caller(&ts, uts, sizeof(ts)) != 0)
            return -EFAULT;
        sec = ts.tv_sec;
        nsec = ts.tv_nsec;
    }

    if (sec < 0 || nsec < 0 || nsec >= 1000000000)
        return -EINVAL;

    /* No 64-bit division in the kernel: seconds clamp to 32 bits first. */
    if (sec > 0x7FFFFFFF)
        sec = 0x7FFFFFFF;

    long long ms = sec * 1000 + ((uint32_t)nsec + 999999) / 1000000;

    if (absolute)
    {
        uint32_t now_sec, now_ms;

        clock_read(clk, &now_sec, &now_ms);
        ms -= (long long)now_sec * 1000 + now_ms;

        if (ms <= 0)
            return -ETIMEDOUT;
    }

    if (ms > 0x7FFFFFFF)
        ms = 0x7FFFFFFF;

    *ticks = ms_to_ticks((uint32_t)ms);

    if (*ticks == 0)
        *ticks = 1;

    return 0;
}

/*
 * rt_sigtimedwait(&set, &info, &timeout, sigsetsize): takes a pending
 * signal of set (as if delivered, without its handler), waiting for one
 * up to timeout (NULL: forever). Returns the signal; -EAGAIN when the
 * time is up, -EINTR if another signal's handler runs. The set's signals
 * should be blocked; they wake the thread while it waits.
 */
static long do_sigtimedwait(syscall_args_t *a, int time64)
{
    process_t *proc = process_current();
    ksigset_t set;
    siginfo_t info;
    uint32_t ticks = 0;
    int poll_only = 0;
    int err;

    if (!is_user(proc))
        return -EPERM;

    if (a->a3 != KSIGSET_SIZE)
        return -EINVAL;

    if (from_caller(&set, a->a0, sizeof(set)) != 0)
        return -EFAULT;

    set &= ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));

    if (a->a2)
    {
        long long sec, nsec;

        if (time64)
        {
            struct linux_timespec64 ts;

            if (from_caller(&ts, a->a2, sizeof(ts)) != 0)
                return -EFAULT;
            sec = ts.tv_sec;
            nsec = ts.tv_nsec;
        }
        else
        {
            struct linux_timespec ts;

            if (from_caller(&ts, a->a2, sizeof(ts)) != 0)
                return -EFAULT;
            sec = ts.tv_sec;
            nsec = ts.tv_nsec;
        }

        /* A zero timeout only looks; futex_ticks would round it up to a tick. */
        if (sec == 0 && nsec == 0)
            poll_only = 1;
        else if ((err = futex_ticks(a->a2, time64, 0, CLOCK_MONOTONIC, &ticks)) != 0)
            return err;
    }

    uint32_t flags = irq_save();
    uint32_t deadline = pit_get_ticks() + ticks;
    int sig;

    proc->sig_waitset = set;

    while (!(sig = process_take_signal_in(proc, set, &info)))
    {
        int32_t left = (int32_t)(deadline - pit_get_ticks());

        if (poll_only || (a->a2 && left <= 0))
        {
            sig = -EAGAIN;
            break;
        }

        wait_queue_t wq = WAIT_QUEUE_INIT;
        int w = a->a2 ? wait_queue_sleep_timeout(&wq, 1, (uint32_t)left)
                       : wait_queue_sleep(&wq, 1);

        /* Woken by a signal: one of set is taken above; another one runs its handler. */
        if (w < 0 && !(proc->sig_pending & set))
        {
            sig = -EINTR;
            break;
        }
    }

    proc->sig_waitset = 0;
    irq_restore(flags);

    if (sig > 0 && a->a1 && to_caller(a->a1, &info, sizeof(info)) != 0)
        return -EFAULT;

    return sig;
}

static long sys_rt_sigtimedwait(syscall_args_t *a)
{
    return do_sigtimedwait(a, 0);
}

static long sys_rt_sigtimedwait_time64(syscall_args_t *a)
{
    return do_sigtimedwait(a, 1);
}

/*
 * futex(addr, op, val, &timeout | val2, addr2, val3): WAIT, WAKE,
 * REQUEUE, CMP_REQUEUE, WAKE_OP, WAIT_BITSET, WAKE_BITSET. Private and
 * shared futexes are the same here; there are no PI futexes.
 */
static long do_futex(syscall_args_t *a, int time64)
{
    process_t *proc = process_current();
    uint32_t addr = a->a0, op = a->a1, val = a->a2;
    uint32_t cmd = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    uint32_t ticks = 0;
    int err;

    if (!is_user(proc))
        return -EPERM;

    switch (cmd)
    {
        case FUTEX_WAIT:
        case FUTEX_WAIT_BITSET:
            if (cmd == FUTEX_WAIT_BITSET && a->a5 == 0)
                return -EINVAL;

            if (a->a3 && (err = futex_ticks(a->a3, time64, cmd == FUTEX_WAIT_BITSET,
                                             op & FUTEX_CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC,
                                             &ticks)) != 0)
                return err;

            return futex_wait(proc->page_directory, addr, val, ticks,
                              cmd == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : a->a5);

        case FUTEX_WAKE:
        case FUTEX_WAKE_BITSET:
            if (cmd == FUTEX_WAKE_BITSET && a->a5 == 0)
                return -EINVAL;

            return futex_wake_bitset(proc->page_directory, addr, (int)val,
                                     cmd == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : a->a5);

        case FUTEX_WAKE_OP:
            /* The timeout argument is the second count. */
            return futex_wake_op(proc->page_directory, addr, (int)val, a->a4, (int)a->a3, a->a5);

        case FUTEX_REQUEUE:
        case FUTEX_CMP_REQUEUE:
            return futex_requeue(proc->page_directory, addr, (int)val, a->a4, (int)a->a3,
                                 cmd == FUTEX_CMP_REQUEUE, a->a5);

        default:
            klog("[futex] pid %u: op %u not supported\n", proc->pid, op);
            return -ENOSYS;
    }
}

static long sys_futex(syscall_args_t *a)
{
    return do_futex(a, 0);
}

static long sys_futex_time64(syscall_args_t *a)
{
    return do_futex(a, 1);
}

/* set_robust_list(head, len): the caller's list, walked when it exits or execs. */
static long sys_set_robust_list(syscall_args_t *a)
{
    if (a->a1 != sizeof(struct robust_list_head))
        return -EINVAL;

    process_current()->robust_list = a->a0;

    return 0;
}

/* get_robust_list(tid, &head, &len): of the caller (tid 0) or a thread of its process. */
static long sys_get_robust_list(syscall_args_t *a)
{
    process_t *proc = process_current();
    uint32_t len = sizeof(struct robust_list_head);
    uint32_t head;

    if ((int)a->a0 < 0)
        return -EINVAL;

    if (a->a0)
    {
        uint32_t flags = irq_save();
        process_t *t = process_find(a->a0);
        int ok = t && t->state != PROCESS_UNUSED && t->state != PROCESS_EXITED && G(t) == G(proc);

        head = ok ? t->robust_list : 0;
        irq_restore(flags);

        if (!ok)
            return -ESRCH;
    }
    else
    {
        head = proc->robust_list;
    }

    if (to_caller(a->a1, &head, sizeof(head)) != 0 || to_caller(a->a2, &len, sizeof(len)) != 0)
        return -EFAULT;

    return 0;
}

static const syscall_fn syscall_table[SYSCALL_LINUX_COUNT] =
{
    [SYS_EXIT]        = sys_exit,
    [SYS_FORK]        = sys_fork,
    [SYS_READ]        = sys_read,
    [SYS_WRITE]       = sys_write,
    [SYS_OPEN]        = sys_open,
    [SYS_CLOSE]       = sys_close,
    [SYS_WAITPID]     = sys_waitpid,
    [SYS_UNLINK]      = sys_unlink,
    [SYS_EXECVE]      = sys_exec,
    [SYS_CHDIR]       = sys_chdir,
    [SYS_TIME]        = sys_time,
    [SYS_LSEEK]       = sys_lseek,
    [SYS_GETPID]      = sys_getpid,
    [SYS_GETUID]      = sys_getid,
    [SYS_ALARM]       = sys_alarm,
    [SYS_PAUSE]       = sys_pause,
    [SYS_ACCESS]      = sys_access,
    [SYS_KILL]        = sys_kill,
    [SYS_RENAME]      = sys_rename,
    [SYS_MKDIR]       = sys_mkdir,
    [SYS_RMDIR]       = sys_rmdir,
    [SYS_DUP]         = sys_dup,
    [SYS_PIPE]        = sys_pipe,
    [SYS_BRK]         = sys_brk,
    [SYS_GETGID]      = sys_getid,
    [SYS_GETEUID]     = sys_getid,
    [SYS_GETEGID]     = sys_getid,
    [SYS_IOCTL]       = sys_ioctl,
    [SYS_FCNTL]       = sys_fcntl,
    [SYS_SETPGID]     = sys_setpgid,
    [SYS_UMASK]       = sys_umask,
    [SYS_DUP2]        = sys_dup2,
    [SYS_GETPPID]     = sys_getppid,
    [SYS_GETPGRP]     = sys_getpgrp,
    [SYS_GETTIMEOFDAY] = sys_gettimeofday,
    [SYS_READLINK]    = sys_readlink,
    [SYS_MUNMAP]      = sys_munmap,
    [SYS_MPROTECT]    = sys_mprotect,
    [SYS_GETRANDOM]   = sys_getrandom,
    [SYS_SOCKETCALL]  = sys_socketcall,
    [SYS_SETITIMER]   = sys_setitimer,
    [SYS_GETITIMER]   = sys_getitimer,
    [SYS_STAT]        = sys_stat,
    [SYS_FSTAT]       = sys_fstat,
    [SYS_WAIT4]       = sys_wait4,
    [SYS_SIGRETURN]   = sys_sigreturn,
    [SYS_UNAME]       = sys_uname,
    [SYS_GETPGID]     = sys_getpgid,
    [SYS__LLSEEK]     = sys_llseek,
    [SYS_READV]       = sys_readv,
    [SYS_WRITEV]      = sys_writev,
    [SYS_SCHED_YIELD] = sys_yield,
    [SYS_NANOSLEEP]   = sys_nanosleep,
    [SYS_POLL]        = sys_poll,
    [SYS_RT_SIGRETURN] = sys_rt_sigreturn,
    [SYS_RT_SIGACTION] = sys_rt_sigaction,
    [SYS_RT_SIGPROCMASK] = sys_rt_sigprocmask,
    [SYS_RT_SIGPENDING] = sys_rt_sigpending,
    [SYS_RT_SIGSUSPEND] = sys_rt_sigsuspend,
    [SYS_GETCWD]      = sys_getcwd,
    [SYS_VFORK]       = sys_fork,
    [SYS_MMAP2]       = sys_mmap2,
    [SYS_STAT64]      = sys_stat64,
    [SYS_LSTAT64]     = sys_stat64,
    [SYS_FSTAT64]     = sys_fstat64,
    [SYS_GETUID32]    = sys_getid,
    [SYS_GETGID32]    = sys_getid,
    [SYS_GETEUID32]   = sys_getid,
    [SYS_GETEGID32]   = sys_getid,
    [SYS_GETDENTS64]  = sys_getdents64,
    [SYS_FCNTL64]     = sys_fcntl,
    [SYS_GETTID]      = sys_gettid,
    [SYS_TKILL]       = sys_tkill,
    [SYS_SET_THREAD_AREA] = sys_set_thread_area,
    [SYS_EXIT_GROUP]  = sys_exit_group,
    [SYS_CLONE]       = sys_clone,
    [SYS_PREAD64]     = sys_pread64,
    [SYS_PIPE2]       = sys_pipe2,
    [SYS_MEMBARRIER]  = sys_membarrier,
    [SYS_PWRITE64]    = sys_pwrite64,
    [SYS_FUTEX]       = sys_futex,
    [SYS_FUTEX_TIME64] = sys_futex_time64,
    [SYS_SET_ROBUST_LIST] = sys_set_robust_list,
    [SYS_GET_ROBUST_LIST] = sys_get_robust_list,
    [SYS_GET_THREAD_AREA] = sys_get_thread_area,
    [SYS_SIGALTSTACK] = sys_sigaltstack,
    [SYS_RT_SIGTIMEDWAIT] = sys_rt_sigtimedwait,
    [SYS_RT_SIGTIMEDWAIT_TIME64] = sys_rt_sigtimedwait_time64,
    [SYS_RT_SIGQUEUEINFO] = sys_rt_sigqueueinfo,
    [SYS_RT_TGSIGQUEUEINFO] = sys_rt_tgsigqueueinfo,
    [SYS_SET_TID_ADDRESS] = sys_set_tid_address,
    [SYS_CLOCK_GETTIME] = sys_clock_gettime,
    [SYS_CLOCK_GETRES] = sys_clock_getres,
    [SYS_CLOCK_NANOSLEEP] = sys_clock_nanosleep,
    [SYS_TGKILL]      = sys_tgkill,
    [SYS_FSTATAT64]   = sys_fstatat64,
    [SYS_READLINKAT]  = sys_readlinkat,
    [SYS_FACCESSAT]   = sys_faccessat,
    [SYS_STATX]       = sys_statx,
    [SYS_CLOCK_GETTIME64] = sys_clock_gettime64,
    [SYS_CLOCK_GETRES_TIME64] = sys_clock_getres_time64,
    [SYS_CLOCK_NANOSLEEP_TIME64] = sys_clock_nanosleep_time64,
    [SYS_CHMOD]       = sys_chmod,
    [SYS_LCHOWN]      = sys_chmod,
    [SYS_CHOWN]       = sys_chmod,
    [SYS_LCHOWN32]    = sys_chmod,
    [SYS_CHOWN32]     = sys_chmod,
    [SYS_FCHMOD]      = sys_fchmod,
    [SYS_FCHOWN]      = sys_fchmod,
    [SYS_FCHOWN32]    = sys_fchmod,
    [SYS_FCHMODAT]    = sys_fchmodat,
    [SYS_FCHOWNAT]    = sys_fchownat,
    [SYS_STATFS64]    = sys_statfs64,
    [SYS_FSTATFS64]   = sys_fstatfs64,
    [SYS_PRCTL]       = sys_prctl,
    [SYS_GETGROUPS]   = sys_getgroups,
    [SYS_GETGROUPS32] = sys_getgroups,
    [SYS_SYSINFO]     = sys_sysinfo,
    [SYS_SENDFILE]    = sys_sendfile,
    [SYS_SENDFILE64]  = sys_sendfile64,
    [SYS_UTIMES]      = sys_utimes,
    [SYS_FUTIMESAT]   = sys_futimesat,
    [SYS_UTIMENSAT]   = sys_utimensat,
    [SYS_UTIMENSAT_TIME64] = sys_utimensat_time64,
    [SYS_SOCKET]      = sys_socket,
    [SYS_BIND]        = sys_bind,
    [SYS_CONNECT]     = sys_connect,
    [SYS_LISTEN]      = sys_listen,
    [SYS_ACCEPT4]     = sys_accept4,
    [SYS_GETSOCKOPT]  = sys_getsockopt,
    [SYS_SETSOCKOPT]  = sys_setsockopt,
    [SYS_GETSOCKNAME] = sys_getsockname,
    [SYS_GETPEERNAME] = sys_getpeername,
    [SYS_SENDTO]      = sys_sendto,
    [SYS_RECVFROM]    = sys_recvfrom,
    [SYS_SHUTDOWN]    = sys_shutdown,
};

/* RoxyOS-only calls, from SYS_ROXY_BASE. */
static const syscall_fn roxy_syscall_table[SYSCALL_ROXY_COUNT] =
{
    [SYS_ROXY_SLEEP - SYS_ROXY_BASE]     = sys_sleep,
    [SYS_ROXY_UPTIME - SYS_ROXY_BASE]    = sys_uptime,
    [SYS_ROXY_TCSETPGRP - SYS_ROXY_BASE] = sys_tcsetpgrp,
    [SYS_ROXY_TCGETPGRP - SYS_ROXY_BASE] = sys_tcgetpgrp,
    [SYS_ROXY_PROCINFO - SYS_ROXY_BASE]  = sys_procinfo,
    [SYS_ROXY_MEMINFO - SYS_ROXY_BASE]   = sys_meminfo,
    [SYS_ROXY_STATFS - SYS_ROXY_BASE]    = sys_statfs,
    [SYS_ROXY_PCIINFO - SYS_ROXY_BASE]   = sys_pciinfo,
    [SYS_ROXY_REBOOT - SYS_ROXY_BASE]    = sys_reboot,
    [SYS_ROXY_ISATTY - SYS_ROXY_BASE]    = sys_isatty,
    [SYS_ROXY_NETINFO - SYS_ROXY_BASE]   = sys_netinfo,
    [SYS_ROXY_ARPINFO - SYS_ROXY_BASE]   = sys_arpinfo,
    [SYS_ROXY_NETCONFIG - SYS_ROXY_BASE] = sys_netconfig,
    [SYS_ROXY_SOCKINFO - SYS_ROXY_BASE]  = sys_sockinfo,
};

static syscall_fn syscall_lookup(uint32_t nr)
{
    if (nr < SYSCALL_LINUX_COUNT)
        return syscall_table[nr];

    if (nr - SYS_ROXY_BASE < SYSCALL_ROXY_COUNT)
        return roxy_syscall_table[nr - SYS_ROXY_BASE];

    return 0;
}

/* Calls that end with EINTR after a handler even with SA_RESTART (as on Linux). */
static int restartable(uint32_t nr)
{
    switch (nr)
    {
        case SYS_PAUSE:
        case SYS_NANOSLEEP:
        case SYS_CLOCK_NANOSLEEP:
        case SYS_CLOCK_NANOSLEEP_TIME64:
        case SYS_POLL:
        case SYS_RT_SIGSUSPEND:
        case SYS_RT_SIGTIMEDWAIT:
        case SYS_RT_SIGTIMEDWAIT_TIME64:
        case SYS_ROXY_SLEEP:
            return 0;
        default:
            return 1;
    }
}

/*
 * A call failed with -EINTR because a signal came. If that signal is
 * caught, the handler runs and the call fails with EINTR, unless the
 * handler has SA_RESTART and the call may restart: it then starts again
 * after the handler (back to the int 0x80, call number in eax). A signal
 * with its default action (ignored now that it is unblocked, or one that
 * ends the process) restarts the call. A stop is handled by
 * process_syscall_exit.
 */
static void restart_after_signal(process_t *proc, registers_t *r, uint32_t nr)
{
    int sig = process_next_signal(proc);

    if (!sig)
        return;

    const struct k_sigaction *act = &G(proc)->sig_actions[sig];
    int caught = act->handler != SIG_DFL && act->handler != SIG_IGN;

    if (caught && !((act->flags & SA_RESTART) && restartable(nr)))
        return;

    frame_restart_syscall(r, nr);
}

void syscall_handler(registers_t *r)
{
    process_t *proc = process_current();

    if (is_user(proc))
        proc->trapframe = r;

    syscall_args_t args = {
        .nr = r->eax,
        .a0 = r->ebx, .a1 = r->ecx, .a2 = r->edx,
        .a3 = r->esi, .a4 = r->edi, .a5 = r->ebp,
        .frame = r,
    };
    uint32_t nr = args.nr;
    syscall_fn fn = syscall_lookup(nr);

    /* Not implemented (yet): logged, so the list of what to add next is in the serial log. */
    if (!fn)
    {
        klog("[syscall] pid %u (%s): unknown syscall %u (0x%x)\n",
             proc ? proc->pid : 0, proc ? proc->name : "?", nr, nr);
        frame_set_syscall_result(r, -ENOSYS);
        return;
    }

    frame_set_syscall_result(r, fn(&args));

    if (is_user(proc) && frame_from_user(r) && frame_syscall_result(r) == -EINTR &&
        nr != SYS_SIGRETURN && nr != SYS_RT_SIGRETURN)
        restart_after_signal(proc, r, nr);

    /*
     * On the way back to user mode, holding no kernel state: a process
     * killed meanwhile exits, one told to stop stops.
     */
    if (is_user(proc) && frame_from_user(r) && (proc->killed || proc->sig_stop))
        process_syscall_exit(proc, r, nr);
}
