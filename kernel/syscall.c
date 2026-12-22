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
#include "include/pagecache.h"
#include "include/vga.h"
#include "include/signal.h"
#include "include/abi64.h"
#include "include/uapi/sysnum64.h"

/* Largest transfer of one read/write call; callers loop for more. */
#define IO_CHUNK 4096

/* The most one call moves, whatever it asks for (Linux's MAX_RW_COUNT). */
#define IO_MAX 0x7FFFF000u

/*
 * A system call's number and arguments, taken out of the trap frame once
 * by syscall_handler, so the handlers do not depend on which register
 * carries what (i386 int 0x80: eax; ebx, ecx, edx, esi, edi, ebp; x86-64
 * syscall: rax; rdi, rsi, rdx, r10, r8, r9). native: an x86-64 call, whose
 * long and pointers are 64 bits wide, also in structures (abi64.h).
 * Arguments declared int in user space are cast before they are compared:
 * a native caller may leave anything in the upper half.
 * A handler returns its result, or -errno; frame is for the few that
 * work on the caller's registers (fork, clone, exec, sigreturn, TLS).
 */
typedef struct
{
    uintptr_t nr;
    uintptr_t a0, a1, a2, a3, a4, a5;
    int native;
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

static int is_stream_socket(const file_t *file)
{
    return file->type == FILE_PAIR ||
           (file->type == FILE_SOCKET && file->socket->type == SOCK_STREAM);
}

static uint32_t chunk_size(size_t left)
{
    return left < IO_CHUNK ? left : IO_CHUNK;
}

/*
 * write(fd, ubuf, len) and each buffer of writev. With pos, writes there
 * (pwrite) and advances *pos instead of the file offset.
 */
static int32_t do_write(int fd, uaddr_t ubuf, size_t len, uint32_t *pos)
{
    file_t *file = fd_get(process_current(), fd);
    uint32_t done = 0;
    int32_t error = 0;

    if (!file)
        return -EBADF;

    if (len == 0)
        return 0;

    if (len > IO_MAX)
        len = IO_MAX;

    char *buf = kmalloc(chunk_size(len));

    if (!buf)
        return -ENOMEM;

    /* A stream socket takes all of a write, waiting for room as it goes, like a pipe would. */
    int whole = transfers_in_full(file) ||
                is_stream_socket(file);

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
static int32_t do_read(int fd, uaddr_t ubuf, size_t len, uint32_t *pos)
{
    process_t *proc = process_current();
    file_t *file = fd_get(proc, fd);
    uint32_t done = 0;
    int32_t error = 0;

    if (!file)
        return -EBADF;

    if (len == 0)
        return 0;

    if (len > IO_MAX)
        len = IO_MAX;

    char *buf = kmalloc(chunk_size(len));

    if (!buf)
        return -ENOMEM;

    int whole = transfers_in_full(file);

    while (done < len)
    {
        uint32_t chunk = chunk_size(len - done);
        uaddr_t dst = ubuf + done;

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
 * pread64/pwrite64(fd, buf, len, offset low, offset high; x86-64: the
 * offset in one argument): at offset, leaving the file offset where it was. Only regular files seek.
 */
static long do_pio(syscall_args_t *a, int write)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    if (!file)
        return -EBADF;

    if (file->type != FILE_INODE || file->inode->type != INODE_FILE)
        return file->type == FILE_INODE && file->inode->type == INODE_DIR ? -EISDIR : -ESPIPE;

    int64_t offset = a->native ? (int64_t)a->a3
                               : (int64_t)(((uint64_t)(uint32_t)a->a4 << 32) | (uint32_t)a->a3);

    /* A negative offset is invalid; past 2 GB is out of reach (file_seek's limit). */
    if (offset < 0 || offset > 0x7FFFFFFF)
        return offset < 0 ? -EINVAL : -EFBIG;

    /*
     * The position is our own, never file->offset: the transfer may sleep
     * on the disk while another thread or process sharing file reads.
     */
    uint32_t pos = (uint32_t)offset;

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

/* Element i of the iovec array at uiov, whose layout is the caller's ABI's. */
static int iovec_from_caller(const syscall_args_t *a, uaddr_t uiov, uint32_t i, struct iovec_n64 *out)
{
    if (a->native)
        return from_caller(out, uiov + i * sizeof(*out), sizeof(*out));

    struct iovec iov;
    int err = from_caller(&iov, uiov + i * sizeof(iov), sizeof(iov));

    if (err == 0)
    {
        out->iov_base = (uaddr_t)iov.iov_base;
        out->iov_len = iov.iov_len;
    }

    return err;
}

/*
 * readv/writev(fd, iov, iovcnt): the buffers in order, as one call would
 * do them. Stops at the first short transfer; an error after some bytes
 * moved returns the count.
 */
static long vector_io(syscall_args_t *a, int writing)
{
    uintptr_t count = a->a2;
    int32_t total = 0;

    if (count > IOV_MAX)
        return -EINVAL;

    for (uint32_t i = 0; i < count; i++)
    {
        struct iovec_n64 iov;

        if (iovec_from_caller(a, a->a1, i, &iov) != 0)
            return total ? total : -EFAULT;

        if (iov.iov_len == 0)
            continue;

        if (iov.iov_len > 0x7FFFFFFFu - (uint32_t)total)
            return total ? total : -EINVAL;

        int32_t n = writing ? do_write((int)a->a0, (uaddr_t)iov.iov_base, (size_t)iov.iov_len, 0)
                            : do_read((int)a->a0, (uaddr_t)iov.iov_base, (size_t)iov.iov_len, 0);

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
    uint32_t request = a->a1;
    uaddr_t arg = a->a2;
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

        /* The same with the speeds as numbers, which is all glibc asks for since 2.42. */
        case TCGETS2:
        {
            struct termios2 t = { .c_ispeed = 38400, .c_ospeed = 38400 };

            tty_get_termios(&t.t);
            return to_caller(arg, &t, sizeof(t));
        }

        case TCSETS2:
        case TCSETSW2:
        case TCSETSF2:
        {
            struct termios2 t;

            if ((err = from_caller(&t, arg, sizeof(t))) != 0)
                return err;

            tty_set_termios(&t.t, request == TCSETSF2);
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

#ifdef __x86_64__
/* mmap(addr, len, prot, flags, fd, offset): x86-64's, with the offset in bytes. */
static long sys_mmap_native(syscall_args_t *a)
{
    process_t *proc = process_current();
    uint64_t pgoff = (uint64_t)a->a5 >> 12;

    if (!is_user(proc))
        return -EPERM;

    if (a->a5 & (PAGE_SIZE - 1))
        return -EINVAL;

    if (pgoff > 0xFFFFFFFF)
        return -EOVERFLOW;

    return process_mmap(proc, a->a0, a->a1, a->a2, a->a3, (int)a->a4, (uint32_t)pgoff);
}
#endif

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

static long sys_madvise(syscall_args_t *a)
{
    process_t *proc = process_current();

    return is_user(proc) ? process_madvise(proc, a->a0, a->a1, (int)a->a2) : -EPERM;
}

/* mremap(addr, old_len, new_len, flags) */
static long sys_mremap(syscall_args_t *a)
{
    process_t *proc = process_current();

    return is_user(proc) ? process_mremap(proc, a->a0, a->a1, a->a2, (int)a->a3) : -EPERM;
}

static long sys_msync(syscall_args_t *a)
{
    process_t *proc = process_current();

    return is_user(proc) ? process_msync(proc, a->a0, a->a1, (int)a->a2) : -EPERM;
}

/* sync(): write() already went to the disk; what shared mappings changed goes now. */
static long sys_sync(syscall_args_t *a)
{
    (void)a;
    pagecache_sync_all();

    return 0;
}

/* fsync(fd), fdatasync(fd) */
static long sys_fsync(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);

    return file ? file_sync(file) : -EBADF;
}

/* A file size argument: a long, or two halves in the i386 *64 calls. */
static int size_arg(int64_t size, uint32_t *out)
{
    if (size < 0)
        return -EINVAL;

    if (size > 0x7FFFFFFF)
        return -EFBIG;

    *out = (uint32_t)size;

    return 0;
}

static long do_truncate(syscall_args_t *a, int64_t size)
{
    char path[PATH_MAX];
    inode_t *inode;
    uint32_t to;
    int err;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = size_arg(size, &to)) != 0 ||
        (err = vfs_lookup(path, &inode)) != 0)
        return err;

    err = vfs_resize(inode, to);
    inode_put(inode);

    return err;
}

static long do_ftruncate(syscall_args_t *a, int64_t size)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    uint32_t to;
    int err;

    if (!file)
        return -EBADF;

    return (err = size_arg(size, &to)) != 0 ? err : file_resize(file, to);
}

/* truncate(path, size), ftruncate(fd, size): size is a long */
static long sys_truncate(syscall_args_t *a)
{
    return do_truncate(a, a->native ? (int64_t)a->a1 : (int32_t)a->a1);
}

static long sys_ftruncate(syscall_args_t *a)
{
    return do_ftruncate(a, a->native ? (int64_t)a->a1 : (int32_t)a->a1);
}

/* i386: truncate64(path, low, high), ftruncate64(fd, low, high) */
static long sys_truncate64(syscall_args_t *a)
{
    return do_truncate(a, (int64_t)((uint64_t)(uint32_t)a->a2 << 32 | (uint32_t)a->a1));
}

static long sys_ftruncate64(syscall_args_t *a)
{
    return do_ftruncate(a, (int64_t)((uint64_t)(uint32_t)a->a2 << 32 | (uint32_t)a->a1));
}

/* getrandom(buf, len, flags): never blocks (GRND_NONBLOCK / GRND_RANDOM change nothing). */
static long sys_getrandom(syscall_args_t *a)
{
    uint8_t chunk[256];
    size_t len = a->a1;

    if ((uint32_t)a->a2 & ~(uint32_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE))
        return -EINVAL;

    if (len > 0x1FFFFFF)
        len = 0x1FFFFFF;    /* Linux's cap per call (i386) */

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

static long do_open(const char *path, int flags)
{
    file_t *file;
    int err = file_open_err(path, flags, &file);

    if (err != 0)
        return err;

    process_t *proc = process_current();
    int fd = fd_install(proc, file);

    if (fd < 0)
        file_close(file);
    else if (flags & O_CLOEXEC)
        G(proc)->fd_flags[fd] = FD_CLOEXEC;

    return fd;
}

static long sys_open(syscall_args_t *a)
{
    char path[PATH_MAX];
    int err = path_from_caller(path, a->a0);

    return err != 0 ? err : do_open(path, (int)a->a1);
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

    /* A 64-bit offset (x86-64) that file_seek's 2 GB limit rules out. */
    if (a->native && (int64_t)a->a1 != (int32_t)a->a1)
        return -EINVAL;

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
    uint64_t wide = now;        /* little endian: an i386 time_t is its low half */

    if (a->a0 && to_caller(a->a0, &wide, a->native ? 8 : 4) != 0)
        return -EFAULT;

    return (int32_t)now;
}

static long sys_fork(syscall_args_t *a)
{
    return process_fork(a->frame);
}

static long sys_vfork(syscall_args_t *a)
{
    return process_vfork(a->frame);
}

/*
 * Copies the NULL-terminated user array of strings at uvec into vec[]
 * (at most EXEC_MAX_ARGS), the strings into strings[*used..EXEC_MAX_ARGLEN).
 * Returns the count, or -errno. uvec == 0 is an empty array. Its pointers
 * are ptr_size bytes wide.
 */
static int copy_string_vector(process_t *proc, uaddr_t uvec, size_t ptr_size, char **vec,
                              char *strings, uint32_t *used)
{
    int count = 0;

    for (; uvec; count++)
    {
        uaddr_t arg = 0;        /* little endian: 4 bytes fill the low half */
        int err = from_caller(&arg, uvec + count * ptr_size, ptr_size);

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
    size_t ptr_size = a->native ? 8 : 4;

    if ((result = copy_string_vector(proc, a->a1, ptr_size, argv, strings, &used)) < 0)
        goto out;

    args.argc = result;

    if ((result = copy_string_vector(proc, a->a2, ptr_size, envp, strings, &used)) < 0)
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

    return (long)process_brk(proc, a->a0);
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

/* dup3(fd, newfd, flags): O_CLOEXEC, and newfd must be another one */
static long sys_dup3(syscall_args_t *a)
{
    if ((int)a->a0 == (int)a->a1 || ((uint32_t)a->a2 & ~(uint32_t)O_CLOEXEC))
        return -EINVAL;

    long fd = sys_dup2(a);

    if (fd >= 0 && (a->a2 & O_CLOEXEC))
        G(process_current())->fd_flags[fd] = FD_CLOEXEC;

    return fd;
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
 * Waits until one of the descriptors is ready, timeout ms pass (< 0: no
 * limit, 0: just look), or the process is killed or signalled (-EINTR).
 * Returns how many entries have revents set.
 */
static int32_t poll_wait(struct pollfd *fds, uint32_t nfds, int32_t timeout)
{
    process_t *proc = process_current();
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

    return ready;
}

static int32_t do_poll(uaddr_t ufds, uint32_t nfds, int32_t timeout)
{
    if (nfds > POLL_MAX_FDS)
        return -EINVAL;

    struct pollfd *fds = kmalloc(nfds ? nfds * sizeof(struct pollfd) : 1);

    if (!fds)
        return -ENOMEM;

    int32_t ready = -EFAULT;

    if (!nfds || from_caller(fds, ufds, nfds * sizeof(struct pollfd)) == 0)
        ready = poll_wait(fds, nfds, timeout);

    if (ready >= 0 && nfds && to_caller(ufds, fds, nfds * sizeof(struct pollfd)) != 0)
        ready = -EFAULT;

    kfree(fds);
    return ready;
}

/* poll(fds, nfds, timeout_ms) */
static long sys_poll(syscall_args_t *a)
{
    return do_poll(a->a0, a->a1, (int32_t)a->a2);
}

/* A timeout in user memory (0 = none) as poll's milliseconds, rounded up. units: per second. */
static int timeout_from_caller(uaddr_t src, int wide, uint32_t units, int32_t *ms)
{
    int64_t t[2];
    int err = 0;

    *ms = -1;

    if (!src)
        return 0;

    if (wide)
    {
        err = from_caller(t, src, sizeof(t));
    }
    else
    {
        int32_t t32[2];

        if ((err = from_caller(t32, src, sizeof(t32))) == 0)
        {
            t[0] = t32[0];
            t[1] = t32[1];
        }
    }

    if (err != 0)
        return err;

    if (t[0] < 0 || t[1] < 0 || t[1] >= units)
        return -EINVAL;

    uint32_t per_ms = units / 1000;

    *ms = t[0] >= 0x7FFFFFFF / 1000 ? 0x7FFFFFFF
        : (int32_t)t[0] * 1000 + (int32_t)(((uint32_t)t[1] + per_ms - 1) / per_ms);

    return 0;
}

/*
 * ppoll and pselect6 run with another signal mask. If a signal ends the
 * wait, its handler still sees that mask, and signal_deliver puts the old
 * one back; otherwise mask_leave does.
 */
static int mask_enter(uaddr_t umask, size_t size)
{
    process_t *proc = process_current();
    ksigset_t set;

    if (!umask)
        return 0;

    if (size != KSIGSET_SIZE)
        return -EINVAL;

    if (from_caller(&set, umask, sizeof(set)) != 0)
        return -EFAULT;

    uint32_t irq = irq_save();

    if (!proc->sig_restore_mask)
    {
        proc->sig_saved_mask = proc->sig_mask;
        proc->sig_restore_mask = 1;
    }

    proc->sig_mask = set & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    irq_restore(irq);

    return 0;
}

static long mask_leave(uaddr_t umask, long result)
{
    process_t *proc = process_current();
    uint32_t irq = irq_save();

    if (umask && result != -EINTR && proc->sig_restore_mask)
    {
        proc->sig_restore_mask = 0;
        proc->sig_mask = proc->sig_saved_mask;
    }

    irq_restore(irq);

    return result;
}

/* ppoll(fds, nfds, &timespec, &mask, masksize) */
static long ppoll_call(syscall_args_t *a, int time64)
{
    int32_t ms;
    int err = timeout_from_caller(a->a2, time64, 1000000000, &ms);

    if (err != 0 || (err = mask_enter(a->a3, a->a4)) != 0)
        return err;

    return mask_leave(a->a3, do_poll(a->a0, a->a1, ms));
}

static long sys_ppoll(syscall_args_t *a)
{
    return ppoll_call(a, a->native);
}

static long sys_ppoll_time64(syscall_args_t *a)
{
    return ppoll_call(a, 1);
}

/* What select's three sets ask of poll, and which results answer them. */
#define SELECT_READ   (POLLIN | POLLHUP | POLLERR)
#define SELECT_WRITE  (POLLOUT | POLLERR)
#define SELECT_EXCEPT POLLPRI

/*
 * select on descriptors below n; sets[]: user addresses of the read, write
 * and except sets (0 = none). Only the descriptors there can be matter.
 */
static int32_t do_select(int n, const uaddr_t sets[3], int32_t timeout, int native)
{
    static const short ask[3] = { POLLIN, POLLOUT, POLLPRI };
    static const short answer[3] = { SELECT_READ, SELECT_WRITE, SELECT_EXCEPT };
    struct pollfd fds[PROCESS_MAX_FD];
    uint32_t in[3] = { 0, 0, 0 }, out[3] = { 0, 0, 0 };
    uint32_t nfds = 0;

    _Static_assert(PROCESS_MAX_FD <= 32, "do_select keeps a set in 32 bits");

    if (n < 0)
        return -EINVAL;

    /* A set is as many longs as n needs. */
    uint32_t word = native ? 64 : 32;
    uint32_t bytes = ((uint32_t)n + word - 1) / word * (word / 8);

    for (int s = 0; s < 3; s++)
        if (sets[s] && bytes && from_caller(&in[s], sets[s], sizeof(in[s])) != 0)
            return -EFAULT;

    for (int fd = 0; fd < n && fd < 32; fd++)
    {
        short events = 0;

        for (int s = 0; s < 3; s++)
            if (in[s] & (1u << fd))
                events |= ask[s];

        if (!events)
            continue;

        if (fd >= PROCESS_MAX_FD || !fd_get(process_current(), fd))
            return -EBADF;

        fds[nfds++] = (struct pollfd){ fd, events, 0 };
    }

    int32_t ready = poll_wait(fds, nfds, timeout);

    if (ready < 0)
        return ready;

    ready = 0;

    for (uint32_t i = 0; i < nfds; i++)
        for (int s = 0; s < 3; s++)
            if ((in[s] & (1u << fds[i].fd)) && (fds[i].revents & answer[s]))
            {
                out[s] |= 1u << fds[i].fd;
                ready++;
            }

    static const uint8_t zeros[128];

    for (int s = 0; s < 3; s++)
    {
        uint32_t len = bytes < sizeof(zeros) ? bytes : sizeof(zeros);

        if (sets[s] && len && (to_caller(sets[s], zeros, len) != 0 ||
                               to_caller(sets[s], &out[s], sizeof(out[s])) != 0))
            return -EFAULT;
    }

    return ready;
}

/* select(n, r, w, e, &timeval): _newselect on i386 */
static long sys_select(syscall_args_t *a)
{
    const uaddr_t sets[3] = { a->a1, a->a2, a->a3 };
    int32_t ms;
    int err = timeout_from_caller(a->a4, a->native, 1000000, &ms);

    return err != 0 ? err : do_select((int)a->a0, sets, ms, a->native);
}

/* pselect6(n, r, w, e, &timespec, { &mask, masksize }) */
static long pselect_call(syscall_args_t *a, int time64)
{
    const uaddr_t sets[3] = { a->a1, a->a2, a->a3 };
    uaddr_t mask[2] = { 0, 0 };
    int32_t ms;
    int err = timeout_from_caller(a->a4, time64, 1000000000, &ms);

    if (err == 0 && a->a5)
    {
        if (a->native)
        {
            err = from_caller(mask, a->a5, sizeof(mask));
        }
        else
        {
            uint32_t m32[2];

            err = from_caller(m32, a->a5, sizeof(m32));
            mask[0] = m32[0];
            mask[1] = m32[1];
        }
    }

    if (err != 0 || (err = mask_enter(mask[0], mask[1])) != 0)
        return err;

    return mask_leave(mask[0], do_select((int)a->a0, sets, ms, a->native));
}

static long sys_pselect6(syscall_args_t *a)
{
    return pselect_call(a, a->native);
}

static long sys_pselect6_time64(syscall_args_t *a)
{
    return pselect_call(a, 1);
}

/*
 * Puts two new files into the caller's table and their descriptors into
 * ufds[2]. flags: O_CLOEXEC, O_NONBLOCK on both. On failure both are closed.
 */
static int32_t install_two(uaddr_t ufds, file_t *first, file_t *second, uint32_t flags)
{
    process_t *proc = process_current();
    int err;

    first->flags |= flags & O_NONBLOCK;
    second->flags |= flags & O_NONBLOCK;

    int fds[2] = { fd_install(proc, first), -1 };

    if (fds[0] >= 0)
        fds[1] = fd_install(proc, second);

    err = fds[1] < 0 ? -EMFILE : to_caller(ufds, fds, sizeof(fds));

    if (err != 0)
    {
        if (fds[0] >= 0)
            fd_close(proc, fds[0]);
        else
            file_close(first);

        if (fds[1] >= 0)
            fd_close(proc, fds[1]);
        else
            file_close(second);

        return err;
    }

    if (flags & O_CLOEXEC)
        G(proc)->fd_flags[fds[0]] = G(proc)->fd_flags[fds[1]] = FD_CLOEXEC;

    return 0;
}

/* pipe(int fds[2]): fds[0] is the read end, fds[1] the write end. */
/* pipe(fds) and pipe2(fds, flags): O_CLOEXEC, O_NONBLOCK on both ends. */
static int32_t do_pipe(uaddr_t ufds, uint32_t flags)
{
    file_t *read_end, *write_end;

    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return -EINVAL;

    int err = file_pipe(&read_end, &write_end);

    return err ? err : install_two(ufds, read_end, write_end, flags);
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

    uint32_t cmd = a->a0;

    if ((uint32_t)a->a1 != 0)
        return -EINVAL;

    if (cmd == MEMBARRIER_CMD_QUERY)
        return (int32_t)supported;

    return (cmd & supported) && !(cmd & (cmd - 1)) ? 0 : -EINVAL;
}

static long sys_setpgid(syscall_args_t *a)
{
    return process_setpgid(a->a0, a->a1);
}

static long sys_getpgid(syscall_args_t *a)
{
    uint32_t pid = a->a0;
    process_t *proc = pid ? process_find(pid) : process_current();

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

/* Stores st at dst: as statfs64 for i386, as x86-64's struct statfs (longs) for a native caller. */
static int statfs_to_caller(const syscall_args_t *a, uaddr_t dst, const struct linux_statfs64 *st)
{
    if (!a->native)
        return to_caller(dst, st, sizeof(*st));

    struct statfs_n64 n;

    memset(&n, 0, sizeof(n));
    n.f_type = st->f_type;
    n.f_bsize = st->f_bsize;
    n.f_blocks = st->f_blocks;
    n.f_bfree = st->f_bfree;
    n.f_bavail = st->f_bavail;
    n.f_files = st->f_files;
    n.f_ffree = st->f_ffree;
    n.f_fsid[0] = st->f_fsid[0];
    n.f_fsid[1] = st->f_fsid[1];
    n.f_namelen = st->f_namelen;
    n.f_frsize = st->f_frsize;

    return to_caller(dst, &n, sizeof(n));
}

/* statfs64(path, size, &buf) and fstatfs64(fd, size, &buf); x86-64: without the size. */
static long sys_statfs64(syscall_args_t *a)
{
    char path[PATH_MAX];
    inode_t *inode;
    struct linux_statfs64 st;
    int err;

    if (!a->native && a->a1 != sizeof(st))
        return -EINVAL;

    if ((err = path_from_caller(path, a->a0)) != 0 || (err = vfs_lookup(path, &inode)) != 0)
        return err;

    err = linux_statfs(inode, &st);
    inode_put(inode);

    return err ? err : statfs_to_caller(a, a->native ? a->a1 : a->a2, &st);
}

static long sys_fstatfs64(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    struct linux_statfs64 st;

    if (!file)
        return -EBADF;

    if (!a->native && a->a1 != sizeof(st))
        return -EINVAL;

    if (file->type != FILE_INODE)
        return -ENOSYS;     /* pipefs / sockfs have nothing to report */

    int err = linux_statfs(file->inode, &st);

    return err ? err : statfs_to_caller(a, a->native ? a->a1 : a->a2, &st);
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
            pagecache_sync_all();
            keyboard_reboot();

        case REBOOT_POWEROFF:
            kprintf("Powering off...\n");
            pagecache_sync_all();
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

/* The socket (FILE_SOCKET or one end of a FILE_PAIR) behind fd. */
static int socket_of(int fd, file_t **out)
{
    file_t *file = fd_get(process_current(), fd);

    if (!file)
        return -EBADF;

    if (file->type != FILE_SOCKET && file->type != FILE_PAIR)
        return -ENOTSOCK;

    *out = file;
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

/* One transfer between a kernel buffer and a socket of either kind; O_NONBLOCK counts as MSG_DONTWAIT. */
static int32_t sock_put(file_t *file, const void *buf, uint32_t len, int flags,
                        const uint32_t *addr, const uint16_t *port)
{
    if (file->flags & O_NONBLOCK)
        flags |= MSG_DONTWAIT;

    if (file->type == FILE_PAIR)
        return addr ? -EISCONN : file_pair_send(file, buf, len, flags);

    return sock_sendto(file->socket, buf, len, flags, addr, port);
}

static int32_t sock_take(file_t *file, void *buf, uint32_t len, int flags, uint32_t *addr, uint16_t *port)
{
    if (file->flags & O_NONBLOCK)
        flags |= MSG_DONTWAIT;

    if (file->type == FILE_PAIR)
        return file_pair_recv(file, buf, len, flags);

    return sock_recvfrom(file->socket, buf, len, flags, addr, port);
}

static int32_t sock_send_call(file_t *file, const uintptr_t *a)
{
    size_t len = a[2];
    uint32_t addr;
    uint16_t port;

    /* A stream takes what it can in one call; the caller sends the rest. */
    if (is_stream_socket(file) && len > SOCK_IO_MAX)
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
              : sock_put(file, buf, len, (int)a[3], a[4] ? &addr : 0, a[4] ? &port : 0);

    kfree(buf);
    return r;
}

static int32_t sock_recv_call(file_t *file, const uintptr_t *a)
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
    int32_t n = sock_take(file, buf, len, (int)a[3], &addr, &port);

    if (n > 0 && to_caller(a[1], buf, (uint32_t)n) != 0)
        n = -EFAULT;

    kfree(buf);

    if (n >= 0 && a[4] && file->type == FILE_PAIR)
    {
        uint32_t none = 0;              /* the other end has no address */

        return to_caller(a[5], &none, sizeof(none)) != 0 ? -EFAULT : n;
    }

    if (n >= 0 && a[4])
    {
        int err = sockaddr_to_caller(a[4], a[5], addr, port);

        if (err)
            return err;
    }

    return n;
}

/* The caller's struct msghdr in one layout, its buffers copied so that they are checked only once. */
typedef struct
{
    struct msghdr_n64 hdr;
    struct iovec_n64 *iov;
    uint32_t total;             /* bytes in all buffers, at most SOCK_IO_MAX + 1 */
} message_t;

static int message_from_caller(uaddr_t umsg, int native, message_t *m)
{
    if (native)
    {
        if (from_caller(&m->hdr, umsg, sizeof(m->hdr)) != 0)
            return -EFAULT;
    }
    else
    {
        uint32_t w[7];          /* name, namelen, iov, iovlen, control, controllen, flags */

        if (from_caller(w, umsg, sizeof(w)) != 0)
            return -EFAULT;

        m->hdr = (struct msghdr_n64){
            .msg_name = w[0], .msg_namelen = w[1], .msg_iov = w[2], .msg_iovlen = w[3],
            .msg_control = w[4], .msg_controllen = w[5], .msg_flags = (int32_t)w[6],
        };
    }

    if (m->hdr.msg_iovlen > IOV_MAX)
        return -EMSGSIZE;

    uint32_t count = (uint32_t)m->hdr.msg_iovlen;
    syscall_args_t abi = { .native = native };

    m->total = 0;
    m->iov = kmalloc((count ? count : 1) * sizeof(*m->iov));

    if (!m->iov)
        return -ENOMEM;

    for (uint32_t i = 0; i < count; i++)
    {
        if (iovec_from_caller(&abi, (uaddr_t)m->hdr.msg_iov, i, &m->iov[i]) != 0)
        {
            kfree(m->iov);
            return -EFAULT;
        }

        uint32_t room = SOCK_IO_MAX + 1 - m->total;

        m->total += m->iov[i].iov_len < room ? (uint32_t)m->iov[i].iov_len : room;
    }

    return 0;
}

/* Copies n bytes between buf and the message's buffers, in order. */
static int message_copy(const message_t *m, char *buf, uint32_t n, int to_user)
{
    for (uint32_t i = 0, at = 0; at < n; i++)
    {
        uint32_t part = m->iov[i].iov_len < n - at ? (uint32_t)m->iov[i].iov_len : n - at;
        uaddr_t base = (uaddr_t)m->iov[i].iov_base;

        if (part && (to_user ? to_caller(base, buf + at, part) : from_caller(buf + at, base, part)) != 0)
            return -EFAULT;

        at += part;
    }

    return 0;
}

/* sendmsg(fd, &msghdr, flags): sendto from several buffers. Control data (passing descriptors) is refused. */
static int32_t sock_sendmsg_call(file_t *file, const uintptr_t *a, int native)
{
    message_t m;
    uint32_t addr;
    uint16_t port;
    int32_t r = message_from_caller(a[1], native, &m);

    if (r)
        return r;

    char *buf = 0;
    int named = m.hdr.msg_name != 0;

    if (m.hdr.msg_controllen)
        r = -EOPNOTSUPP;
    else if (named)
        r = sockaddr_from_caller((uaddr_t)m.hdr.msg_name, m.hdr.msg_namelen, &addr, &port);

    if (r == 0 && m.total > SOCK_IO_MAX)
    {
        if (is_stream_socket(file))
            m.total = SOCK_IO_MAX;
        else
            r = -EMSGSIZE;
    }

    if (r == 0 && !(buf = kmalloc(m.total ? m.total : 1)))
        r = -ENOMEM;

    if (r == 0 && (r = message_copy(&m, buf, m.total, 0)) == 0)
        r = sock_put(file, buf, m.total, (int)a[2], named ? &addr : 0, named ? &port : 0);

    kfree(buf);
    kfree(m.iov);
    return r;
}

/* recvmsg(fd, &msghdr, flags): recvfrom into several buffers; msg_flags says whether a datagram was cut. */
static int32_t sock_recvmsg_call(file_t *file, const uintptr_t *a, int native)
{
    process_t *proc = process_current();
    int stream = is_stream_socket(file);
    message_t m;
    int32_t n = message_from_caller(a[1], native, &m);

    if (n)
        return n;

    if (m.total > SOCK_IO_MAX)
        m.total = SOCK_IO_MAX;

    /* Fail before taking anything if it could not be stored. */
    for (uint32_t i = 0, left = m.total; is_user(proc) && left; i++)
    {
        uint32_t part = m.iov[i].iov_len < left ? (uint32_t)m.iov[i].iov_len : left;

        if (part && !vmm_user_range_ok(proc->page_directory, (uaddr_t)m.iov[i].iov_base, part, 1))
        {
            kfree(m.iov);
            return -EFAULT;
        }

        left -= part;
    }

    /* Room for one byte more than asked shows whether a datagram is longer. */
    uint32_t room = m.total + (stream ? 0 : 1);
    char *buf = kmalloc(room ? room : 1);
    uint32_t addr, namelen = 0;
    uint16_t port;
    int32_t flags = 0;

    n = buf ? sock_take(file, buf, room, (int)a[2], &addr, &port) : -ENOMEM;

    if (n > (int32_t)m.total)
    {
        n = (int32_t)m.total;
        flags = MSG_TRUNC;
    }

    if (n > 0 && message_copy(&m, buf, (uint32_t)n, 1) != 0)
        n = -EFAULT;

    kfree(buf);
    kfree(m.iov);

    if (n < 0)
        return n;

    uaddr_t len_at = a[1] + (native ? __builtin_offsetof(struct msghdr_n64, msg_namelen) : 4);
    uaddr_t control_at = a[1] + (native ? __builtin_offsetof(struct msghdr_n64, msg_controllen) : 20);
    uaddr_t flags_at = a[1] + (native ? __builtin_offsetof(struct msghdr_n64, msg_flags) : 24);
    uint64_t no_control = 0;

    if (m.hdr.msg_name)
    {
        /* A stream's peer is not reported, as on Linux. */
        int err = stream ? (to_caller(len_at, &namelen, sizeof(namelen)) != 0 ? -EFAULT : 0)
                         : sockaddr_to_caller((uaddr_t)m.hdr.msg_name, len_at, addr, port);

        if (err)
            return err;
    }

    if (to_caller(control_at, &no_control, native ? 8 : 4) != 0 ||
        to_caller(flags_at, &flags, sizeof(flags)) != 0)
        return -EFAULT;

    return n;
}

/* socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) */
static int32_t sock_pair_call(const uintptr_t *a)
{
    int type = (int)a[1] & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    file_t *ends[2];

    if ((int)a[0] != AF_UNIX)
        return (int)a[0] == AF_INET ? -EOPNOTSUPP : -EAFNOSUPPORT;

    if (type != SOCK_STREAM || ((int)a[2] != 0 && (int)a[2] != AF_UNIX))
        return -EPROTONOSUPPORT;

    int err = file_pair(ends);

    return err ? err : install_two(a[3], ends[0], ends[1],
                                   (a[1] & SOCK_NONBLOCK ? O_NONBLOCK : 0) |
                                   (a[1] & SOCK_CLOEXEC ? O_CLOEXEC : 0));
}

/* The other operations on one end of a socketpair, which is always connected and has no address. */
static int32_t pair_op(file_t *file, uint32_t op, const uintptr_t *a)
{
    switch (op)
    {
        case SOCKOP_SHUTDOWN:
            return file_pair_shutdown(file, (int)a[1]);

        case SOCKOP_CONNECT:
            return -EISCONN;

        case SOCKOP_GETSOCKNAME:
        case SOCKOP_GETPEERNAME:
        {
            uint16_t family = AF_UNIX;
            uint32_t len;

            if (from_caller(&len, a[2], sizeof(len)) != 0 ||
                to_caller(a[1], &family, len < sizeof(family) ? len : sizeof(family)) != 0)
                return -EFAULT;

            len = sizeof(family);
            return to_caller(a[2], &len, sizeof(len)) != 0 ? -EFAULT : 0;
        }

        case SOCKOP_GETSOCKOPT:
        {
            int32_t value;
            uint32_t len;

            if ((int)a[1] != SOL_SOCKET || ((int)a[2] != SO_TYPE && (int)a[2] != SO_ERROR))
                return -ENOPROTOOPT;

            value = (int)a[2] == SO_TYPE ? SOCK_STREAM : 0;

            if (from_caller(&len, a[4], sizeof(len)) != 0)
                return -EFAULT;

            if (len > sizeof(value))
                len = sizeof(value);

            return to_caller(a[3], &value, len) != 0 || to_caller(a[4], &len, sizeof(len)) != 0 ? -EFAULT : 0;
        }

        case SOCKOP_SETSOCKOPT:
            return -ENOPROTOOPT;
    }

    return -EOPNOTSUPP;
}

/* SO_RCVTIMEO and SO_SNDTIMEO take a struct timeval, wider for an x86-64 program. */
static int is_timeout_option(int level, int name)
{
    return level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO);
}

/*
 * One socket operation, its arguments in a[] (as socketcall passes them
 * or, for the direct calls such as socket(359), from the registers).
 * native: from an x86-64 program.
 */
static int32_t socket_op(uint32_t op, const uintptr_t *a, int native)
{
    if (op == SOCKOP_SOCKET)
        return sock_new(a);

    if (op == SOCKOP_SOCKETPAIR)
        return sock_pair_call(a);

    file_t *file;
    int err = socket_of((int)a[0], &file);

    if (err)
        return err;

    /* What both kinds of socket do. */
    switch (op)
    {
        case SOCKOP_SENDTO:   return sock_send_call(file, a);
        case SOCKOP_RECVFROM: return sock_recv_call(file, a);
        case SOCKOP_SENDMSG:  return sock_sendmsg_call(file, a, native);
        case SOCKOP_RECVMSG:  return sock_recvmsg_call(file, a, native);
    }

    if (file->type == FILE_PAIR)
        return pair_op(file, op, a);

    socket_t *so = file->socket;
    int nonblock = (file->flags & O_NONBLOCK) != 0;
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

        case SOCKOP_SETSOCKOPT:
        {
            uint8_t value[16];
            uint32_t len = a[4];

            if (len > sizeof(value))
                return -EINVAL;

            if (from_caller(value, a[3], len) != 0)
                return -EFAULT;

            if (native && is_timeout_option((int)a[1], (int)a[2]))
            {
                struct timeval64 tv;

                if (len < sizeof(tv))
                    return -EINVAL;

                memcpy(&tv, value, sizeof(tv));

                int32_t tv32[2] = { tv.tv_sec > 0x7FFFFFFF ? 0x7FFFFFFF : tv.tv_sec < 0 ? -1 : (int32_t)tv.tv_sec,
                                    tv.tv_usec < 0 || tv.tv_usec >= 1000000 ? -1 : (int32_t)tv.tv_usec };

                return sock_setsockopt(so, (int)a[1], (int)a[2], tv32, sizeof(tv32));
            }

            return sock_setsockopt(so, (int)a[1], (int)a[2], value, len);
        }

        case SOCKOP_GETSOCKOPT:
        {
            uint8_t value[16];
            uint32_t len;

            if (from_caller(&len, a[4], sizeof(len)) != 0)
                return -EFAULT;

            if (len > sizeof(value))
                len = sizeof(value);

            uint32_t asked = len;

            err = sock_getsockopt(so, (int)a[1], (int)a[2], value, &len);

            if (err)
                return err;

            /* The kernel's two ints -> an x86-64 timeval, cut to the caller's size. */
            if (native && len == 2 * sizeof(int32_t) && is_timeout_option((int)a[1], (int)a[2]))
            {
                int32_t tv32[2];

                memcpy(tv32, value, sizeof(tv32));

                struct timeval64 tv = { tv32[0], tv32[1] };

                memcpy(value, &tv, sizeof(tv));
                len = asked < sizeof(tv) ? asked : sizeof(tv);
            }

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
        [SOCKOP_SOCKETPAIR] = 4, [SOCKOP_SENDMSG] = 3, [SOCKOP_RECVMSG] = 3,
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

    return socket_op(op, args, 0);
}

/* The direct socket calls (Linux 4.3): the same operations, arguments in registers. */
static long socket_direct(syscall_args_t *a, uint32_t op)
{
    uintptr_t args[6] = { a->a0, a->a1, a->a2, a->a3, a->a4, a->a5 };

    return socket_op(op, args, a->native);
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
static long sys_socketpair(syscall_args_t *a)  { return socket_direct(a, SOCKOP_SOCKETPAIR); }
static long sys_sendmsg(syscall_args_t *a)     { return socket_direct(a, SOCKOP_SENDMSG); }
static long sys_recvmsg(syscall_args_t *a)     { return socket_direct(a, SOCKOP_RECVMSG); }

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

/* Linux i386 layouts, in both kernels (the x86-64 one serves ia32 processes: uapi/abi.h). */
_Static_assert(sizeof(struct stat64) == 96, "struct stat64 must match Linux i386");
_Static_assert(__builtin_offsetof(struct stat64, st_size) == 44 &&
               __builtin_offsetof(struct stat64, st_ino) == 88,
               "struct stat64 must match Linux i386");
_Static_assert(sizeof(struct linux_rusage) == 72, "struct rusage must match Linux i386");
_Static_assert(sizeof(struct k_sigaction) == 20, "struct k_sigaction must match Linux i386");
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

static void stat_to_native(const struct stat *st, struct stat_n64 *out)
{
    memset(out, 0, sizeof(*out));
    out->st_dev = st->st_dev;
    out->st_ino = st->st_ino;
    out->st_nlink = st->st_nlink;
    out->st_mode = st->st_mode;
    out->st_uid = st->st_uid;
    out->st_gid = st->st_gid;
    out->st_rdev = st->st_rdev;
    out->st_size = st->st_size;
    out->st_blksize = st->st_blksize;
    out->st_blocks = st->st_blocks;
    out->st_atime = st->st_atime;
    out->st_mtime = st->st_mtime;
    out->st_ctime = st->st_ctime;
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
 * absolute path, or one relative to the working directory). An open
 * directory is known by the path it was opened by, so one that was renamed
 * since is not found. With AT_EMPTY_PATH, an empty path means dirfd itself:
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

    char abs[PATH_MAX];

    if (!dir->path[0] || vfs_abspath(dir->path, path_out, abs) != 0)
        return -ENAMETOOLONG;

    strcpy(path_out, abs);

    return 0;
}

/* The path of an *at() call that always names something. */
static int at_name(int dirfd, uaddr_t upath, char *path)
{
    file_t *file;

    return at_path(dirfd, upath, 0, path, &file);
}

/* openat(dirfd, path, flags, mode) */
static long sys_openat(syscall_args_t *a)
{
    char path[PATH_MAX];
    int err = at_name((int)a->a0, a->a1, path);

    return err != 0 ? err : do_open(path, (int)a->a2);
}

/* mkdirat(dirfd, path, mode) */
static long sys_mkdirat(syscall_args_t *a)
{
    char path[PATH_MAX];
    int err = at_name((int)a->a0, a->a1, path);

    return err != 0 ? err : vfs_mkdir(path);
}

/* unlinkat(dirfd, path, flags) */
static long sys_unlinkat(syscall_args_t *a)
{
    char path[PATH_MAX];
    int err;

    if ((uint32_t)a->a2 & ~(uint32_t)AT_REMOVEDIR)
        return -EINVAL;

    if ((err = at_name((int)a->a0, a->a1, path)) != 0)
        return err;

    return a->a2 & AT_REMOVEDIR ? vfs_rmdir(path) : vfs_unlink(path);
}

static long do_renameat(syscall_args_t *a, uint32_t flags)
{
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    int err;

    if (flags & ~(uint32_t)RENAME_NOREPLACE)
        return -EINVAL;

    if ((err = at_name((int)a->a0, a->a1, from)) != 0 || (err = at_name((int)a->a2, a->a3, to)) != 0)
        return err;

    if ((flags & RENAME_NOREPLACE) && vfs_stat(to, &st) == 0)
        return -EEXIST;

    return vfs_rename(from, to);
}

/* renameat(dirfd, old, newdirfd, new), renameat2(..., flags) */
static long sys_renameat(syscall_args_t *a)
{
    return do_renameat(a, 0);
}

static long sys_renameat2(syscall_args_t *a)
{
    return do_renameat(a, (uint32_t)a->a4);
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

/* count (at most 2) timevals of the caller's ABI, widened. Returns 0 or -EFAULT. */
static int timevals_from_caller(const syscall_args_t *a, struct timeval64 *tv, uaddr_t src, int count)
{
    if (a->native)
        return from_caller(tv, src, count * sizeof(*tv));

    struct linux_timeval tv32[2];
    int err = from_caller(tv32, src, count * sizeof(*tv32));

    for (int i = 0; err == 0 && i < count; i++)
        tv[i] = (struct timeval64){ tv32[i].tv_sec, tv32[i].tv_usec };

    return err;
}

static int timevals_to_caller(const syscall_args_t *a, uaddr_t dst, const struct timeval64 *tv, int count)
{
    if (a->native)
        return to_caller(dst, tv, count * sizeof(*tv));

    struct linux_timeval tv32[2];

    for (int i = 0; i < count; i++)
    {
        tv32[i].tv_sec = (__abi_long)tv[i].tv_sec;
        tv32[i].tv_usec = (__abi_long)tv[i].tv_usec;
    }

    return to_caller(dst, tv32, count * sizeof(*tv32));
}

/* futimesat(dirfd, path, tv[2]) and utimes(path, tv[2]): timevals, 0 = now. */
static int32_t futimesat_call(const syscall_args_t *a, int dirfd, uaddr_t upath, uaddr_t utv)
{
    struct timeval64 tv[2];

    if (!upath)
        return -EFAULT;

    if (utv)
    {
        if (timevals_from_caller(a, tv, utv, 2) != 0)
            return -EFAULT;

        if (tv[1].tv_usec < 0 || tv[1].tv_usec >= 1000000)
            return -EINVAL;
    }

    return set_mtime_at(dirfd, upath, 0, utv ? (uint32_t)tv[1].tv_sec : 0, !utv, 0);
}

static long sys_futimesat(syscall_args_t *a)
{
    return futimesat_call(a, (int)a->a0, a->a1, a->a2);
}

static long sys_utimes(syscall_args_t *a)
{
    return futimesat_call(a, AT_FDCWD, a->a0, a->a1);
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
    size_t count = a->a3;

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

    if (count > IO_MAX)
        count = IO_MAX;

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

    if (a->native)
    {
        struct sysinfo_n64 n;

        memset(&n, 0, sizeof(n));
        n.uptime = info.uptime;
        n.totalram = info.totalram;
        n.freeram = info.freeram;
        n.procs = info.procs;
        n.mem_unit = info.mem_unit;

        return to_caller(a->a0, &n, sizeof(n));
    }

    return to_caller(a->a0, &info, sizeof(info));
}

/* getgroups(size, list): every process is root with no supplementary groups. */
static long sys_getgroups(syscall_args_t *a)
{
    (void)a;
    return 0;
}

/* Stores st at dst as i386's struct stat64 or, for a native caller, x86-64's struct stat. */
static int32_t stat64_to_caller(const syscall_args_t *a, uaddr_t dst, const struct stat *st)
{
    if (a->native)
    {
        struct stat_n64 n;

        stat_to_native(st, &n);
        return to_caller(dst, &n, sizeof(n));
    }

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

    return stat64_to_caller(a, a->a1, &st);
}

static long sys_fstat64(syscall_args_t *a)
{
    file_t *file = fd_get(process_current(), (int)a->a0);
    struct stat st;

    if (!file)
        return -EBADF;

    int err = file_stat(file, &st);

    return err != 0 ? err : stat64_to_caller(a, a->a1, &st);
}

/* fstatat64(dirfd, path, &st64, flags) */
static long sys_fstatat64(syscall_args_t *a)
{
    struct stat st;
    int err = at_stat((int)a->a0, a->a1, (int)a->a3, &st);

    return err != 0 ? err : stat64_to_caller(a, a->a2, &st);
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

    if ((uint32_t)a->a1 & ~(uint32_t)(R_OK | W_OK | X_OK))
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

    if ((uint32_t)a->a2 & ~(uint32_t)(R_OK | W_OK | X_OK))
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
static int32_t do_wait(int pid, uaddr_t ustatus, uint32_t options, uaddr_t urusage, int native)
{
    int status;

    /* The thread flags (__WALL, __WCLONE) are accepted and change nothing. */
    int got = process_waitpid(pid, &status, (int)(options & (WNOHANG | WUNTRACED | WCONTINUED)));

    if (got > 0 && ustatus && to_caller(ustatus, &status, sizeof(status)) != 0)
        return -EFAULT;

    if (got >= 0 && urusage)
    {
        static const uint8_t zeros[RUSAGE_N64_SIZE];     /* nothing is measured */

        if (to_caller(urusage, zeros, native ? RUSAGE_N64_SIZE : sizeof(struct linux_rusage)) != 0)
            return -EFAULT;
    }

    return got;
}

static long sys_getrusage(syscall_args_t *a);

/* waitid(idtype, id, &siginfo, options, &rusage) */
static long sys_waitid(syscall_args_t *a)
{
    uint32_t options = a->a3;
    int pid = (int)a->a1, status = 0;
    user_siginfo_t info;

    if ((options & ~(uint32_t)(WNOHANG | WEXITED | WSTOPPED | WCONTINUED | WNOWAIT)) ||
        !(options & (WEXITED | WSTOPPED | WCONTINUED)))
        return -EINVAL;

    switch ((uint32_t)a->a0)
    {
        case P_ALL:
            pid = -1;
            break;
        case P_PID:
            if (pid <= 0)
                return -EINVAL;
            break;
        case P_PGID:
            if (pid < 0 || pid == 1)
                return -EINVAL;     /* -1 would mean any child */
            pid = -pid;
            break;
        default:
            return -EINVAL;
    }

    int got = process_waitpid(pid, &status, (int)((options & ~(uint32_t)WEXITED) |
                                                  (options & WEXITED ? 0 : WAIT_NOT_EXITED)));

    if (got < 0)
        return got;

    memset(&info, 0, sizeof(info));

    if (got > 0)
    {
        int low = status & 0xFF;
        int code = status == WCONT_STATUS ? CLD_CONTINUED : low == 0x7F ? CLD_STOPPED :
                   low ? CLD_KILLED : CLD_EXITED;
        int value = code == CLD_CONTINUED ? SIGCONT : code == CLD_KILLED ? low & 0x7F : (status >> 8) & 0xFF;

        if (a->native)
        {
            info.native.signo = SIGCHLD;
            info.native.code = code;
            info.native.chld.pid = got;
            info.native.chld.status = value;
        }
        else
        {
            info.ia32.si_signo = SIGCHLD;
            info.ia32.si_code = code;
            info.ia32.si_pid = got;
            info.ia32.si_status = value;
        }
    }

    if (a->a2 && to_caller(a->a2, &info, sizeof(info)) != 0)
        return -EFAULT;

    if (a->a4)
    {
        syscall_args_t usage = *a;

        usage.a0 = 0;
        usage.a1 = a->a4;
        return sys_getrusage(&usage);
    }

    return 0;
}

/* getrusage(who, &rusage): not measured, all zeros */
static long sys_getrusage(syscall_args_t *a)
{
    static const uint8_t zeros[RUSAGE_N64_SIZE];
    int who = (int)a->a0;

    if (who < -1 || who > 1)
        return -EINVAL;

    return to_caller(a->a1, zeros, a->native ? RUSAGE_N64_SIZE : sizeof(struct linux_rusage));
}

/*
 * Resource limits. They are what the system has room for and cannot be
 * changed; setting one to what it is succeeds.
 */
static int rlimit_of(uint32_t resource, uint64_t *limit)
{
    if (resource >= RLIM_NLIMITS)
        return -EINVAL;

    *limit = resource == RLIMIT_STACK ? USER_STACK_MAX :
             resource == RLIMIT_NOFILE ? PROCESS_MAX_FD :
             resource == RLIMIT_CORE ? 0 : ~0ULL;

    return 0;
}

/* prlimit64(pid, resource, &new, &old): two 64-bit words, soft and hard */
static long sys_prlimit64(syscall_args_t *a)
{
    uint64_t limit, pair[2];
    int err = rlimit_of((uint32_t)a->a1, &limit);

    if (err != 0)
        return err;

    if (a->a0 && !process_find((uint32_t)a->a0))
        return -ESRCH;

    if (a->a2)
    {
        if (from_caller(pair, a->a2, sizeof(pair)) != 0)
            return -EFAULT;

        if (pair[0] != limit || pair[1] != limit)
            return -EPERM;
    }

    pair[0] = pair[1] = limit;

    return a->a3 ? to_caller(a->a3, pair, sizeof(pair)) : 0;
}

/* getrlimit(resource, &limits): two longs */
static long sys_getrlimit(syscall_args_t *a)
{
    uint64_t limit;
    int err = rlimit_of((uint32_t)a->a0, &limit);

    if (err != 0)
        return err;

    uint64_t wide[2] = { limit, limit };
    uint32_t narrow[2] = { (uint32_t)limit, (uint32_t)limit };

    return a->native ? to_caller(a->a1, wide, sizeof(wide)) : to_caller(a->a1, narrow, sizeof(narrow));
}

/*
 * Calls that programs try first and do without: answered, so that the
 * serial log's list of unknown calls stays one of things to add.
 */
static long sys_not_supported(syscall_args_t *a)    /* clone3, rseq */
{
    (void)a;

    return -ENOSYS;
}

static long sys_no_xattrs(syscall_args_t *a)        /* getxattr, listxattr ... */
{
    (void)a;

    return -EOPNOTSUPP;
}

static long sys_fadvise64(syscall_args_t *a)        /* a hint */
{
    return fd_get(process_current(), (int)a->a0) ? 0 : -EBADF;
}

/* getresuid(&r, &e, &s), getresgid: all 0 */
static long sys_getresid(syscall_args_t *a)
{
    const uint32_t zero = 0;

    return to_caller(a->a0, &zero, sizeof(zero)) != 0 || to_caller(a->a1, &zero, sizeof(zero)) != 0 ||
           to_caller(a->a2, &zero, sizeof(zero)) != 0 ? -EFAULT : 0;
}

/* sched_getaffinity(pid, size, &mask): the one CPU. Returns the bytes of the mask (a long). */
static long sys_sched_getaffinity(syscall_args_t *a)
{
    uint64_t mask = 1;
    uint32_t size = a->native ? 8 : 4;

    if (a->a1 < size || (a->a1 & (size - 1)))
        return -EINVAL;

    if (a->a0 && !process_find((uint32_t)a->a0))
        return -ESRCH;

    return to_caller(a->a2, &mask, size) != 0 ? -EFAULT : (long)size;
}

static long sys_waitpid(syscall_args_t *a)
{
    return do_wait((int)a->a0, a->a1, a->a2, 0, 0);
}

static long sys_wait4(syscall_args_t *a)
{
    return do_wait((int)a->a0, a->a1, a->a2, a->a3, a->native);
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

    switch ((int)a->a0)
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
    copy_field(u.machine, a->native ? "x86_64" : "i686");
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
        struct timeval64 tv = { sec, ms * 1000 };

        if (timevals_to_caller(a, a->a0, &tv, 1) != 0)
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
    return do_nanosleep(CLOCK_MONOTONIC, 0, a->a0, a->a1, a->native);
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

static int sigaction_from_caller(const syscall_args_t *a, sigact_t *act, uaddr_t src)
{
    if (a->native)
    {
        struct k_sigaction_n64 n;

        if (from_caller(&n, src, sizeof(n)) != 0)
            return -EFAULT;

        *act = (sigact_t){ (uaddr_t)n.handler, (uint32_t)n.flags, (uaddr_t)n.restorer, n.mask };
        return 0;
    }

    struct k_sigaction k;

    if (from_caller(&k, src, sizeof(k)) != 0)
        return -EFAULT;

    *act = (sigact_t){ (uaddr_t)k.handler, (uint32_t)k.flags, (uaddr_t)k.restorer,
                       k.mask[0] | ((ksigset_t)k.mask[1] << 32) };
    return 0;
}

static int sigaction_to_caller(const syscall_args_t *a, uaddr_t dst, const sigact_t *act)
{
    if (a->native)
    {
        struct k_sigaction_n64 n = { act->handler, act->flags, act->restorer, act->mask };

        return to_caller(dst, &n, sizeof(n));
    }

    struct k_sigaction k;

    memset(&k, 0, sizeof(k));
    k.handler = (__typeof__(k.handler))act->handler;
    k.flags = act->flags;
    k.restorer = (__typeof__(k.restorer))act->restorer;
    k.mask[0] = (uint32_t)act->mask;
    k.mask[1] = (uint32_t)(act->mask >> 32);

    return to_caller(dst, &k, sizeof(k));
}

/* rt_sigaction(sig, &act, &oldact, sigsetsize) */
static long sys_rt_sigaction(syscall_args_t *a)
{
    process_t *proc = process_current();
    int sig = (int)a->a0;
    sigact_t act, old;

    if (a->a3 != KSIGSET_SIZE || sig < 1 || sig > 64)
        return -EINVAL;

    if (a->a1 && (sig == SIGKILL || sig == SIGSTOP))
        return -EINVAL;

    if (a->a1 && sigaction_from_caller(a, &act, a->a1) != 0)
        return -EFAULT;

    old = G(proc)->sig_actions[sig];

    if (a->a2 && sigaction_to_caller(a, a->a2, &old) != 0)
        return -EFAULT;

    if (a->a1)
    {
        uint32_t flags = irq_save();

        G(proc)->sig_actions[sig] = act;

        /* Now ignored: a pending one is dropped, in every thread (POSIX). */
        if (act.handler == HANDLER_IGN || (act.handler == HANDLER_DFL && ignored_by_default(sig)))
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

static int altstack_from_caller(const syscall_args_t *a, altstack_t *ss, uaddr_t src)
{
    if (a->native)
    {
        struct stack_n64 n;

        if (from_caller(&n, src, sizeof(n)) != 0)
            return -EFAULT;

        *ss = (altstack_t){ (uaddr_t)n.ss_sp, (uint32_t)n.ss_flags, (size_t)n.ss_size };
        return 0;
    }

    stack_t st;

    if (from_caller(&st, src, sizeof(st)) != 0)
        return -EFAULT;

    *ss = (altstack_t){ (uaddr_t)st.ss_sp, (uint32_t)st.ss_flags, st.ss_size };
    return 0;
}

static int altstack_to_caller(const syscall_args_t *a, uaddr_t dst, const altstack_t *ss)
{
    if (a->native)
    {
        struct stack_n64 n = { ss->sp, (int32_t)ss->flags, 0, ss->size };

        return to_caller(dst, &n, sizeof(n));
    }

    stack_t st;

    memset(&st, 0, sizeof(st));
    st.ss_sp = (__typeof__(st.ss_sp))ss->sp;
    st.ss_flags = (int)ss->flags;
    st.ss_size = (__typeof__(st.ss_size))ss->size;

    return to_caller(dst, &st, sizeof(st));
}

/* sigaltstack(&ss, &old): per thread; see abi.h. */
static long sys_sigaltstack(syscall_args_t *a)
{
    process_t *proc = process_current();
    altstack_t ss, old;
    int err;

    if (!is_user(proc))
        return -EPERM;

    signal_get_altstack(proc, frame_user_sp(a->frame), &old);

    if (a->a0)
    {
        if (altstack_from_caller(a, &ss, a->a0) != 0)
            return -EFAULT;

        if ((err = signal_set_altstack(proc, frame_user_sp(a->frame), &ss)) != 0)
            return err;
    }

    return a->a1 ? altstack_to_caller(a, a->a1, &old) : 0;
}

/*
 * rt_sigqueueinfo(tgid, sig, &info) / rt_tgsigqueueinfo(tgid, tid, sig,
 * &info): sig with the caller's siginfo. To another process the code must
 * be negative (SI_QUEUE ...): a program cannot pose as the kernel or kill().
 */
static int32_t do_sigqueueinfo(const syscall_args_t *a, int tgid, int tid, int sig, uaddr_t uinfo)
{
    process_t *proc = process_current();
    user_siginfo_t info;

    if (from_caller(&info, uinfo, sizeof(info)) != 0)
        return -EFAULT;

    int code = a->native ? info.native.code : info.ia32.si_code;

    if ((code >= 0 || code == SI_TKILL) && (uint32_t)tgid != G(proc)->pid)
        return -EPERM;

    if (tgid <= 0 || tid < 0)
        return -EINVAL;

    sig_source_t src = { .code = code };

    if (a->native)
    {
        src.pid = (uint32_t)info.native.rt.pid;
        src.value = info.native.rt.value;
    }
    else
    {
        src.pid = (uint32_t)info.ia32.si_pid;
        src.value = (uint32_t)info.ia32.si_value.sival_int;
    }

    return process_queue_signal(tgid, tid, sig, &src);
}

static long sys_rt_sigqueueinfo(syscall_args_t *a)
{
    return do_sigqueueinfo(a, (int)a->a0, 0, (int)a->a1, a->a2);
}

static long sys_rt_tgsigqueueinfo(syscall_args_t *a)
{
    if ((int)a->a1 <= 0)
        return -EINVAL;

    return do_sigqueueinfo(a, (int)a->a0, (int)a->a1, (int)a->a2, a->a3);
}

/* ---- ITIMER_REAL: setitimer, getitimer, alarm ---- */

/* A timeval -> timer ticks, rounded up; at most about 24 days. */
static uint32_t timeval_ticks(const struct timeval64 *tv)
{
    uint32_t sec = tv->tv_sec > 2000000 ? 2000000 : (uint32_t)tv->tv_sec;
    uint32_t usec = (uint32_t)tv->tv_usec;

    return ms_to_ticks(sec * 1000 + usec / 1000 + (usec % 1000 != 0));
}

static void ticks_timeval(uint32_t ticks, struct timeval64 *tv)
{
    uint32_t ms = ticks_to_ms(ticks);

    tv->tv_sec = ms / 1000;
    tv->tv_usec = ms % 1000 * 1000;
}

/* The process's ITIMER_REAL now, as a struct itimerval: out[0] the period, out[1] the time left. */
static void itimer_get(process_t *proc, struct timeval64 out[2])
{
    proc = G(proc);     /* one timer per process */

    uint32_t now = pit_get_ticks();
    uint32_t left = 0;

    if (proc->itimer_deadline && (int32_t)(proc->itimer_deadline - now) > 0)
        left = proc->itimer_deadline - now;
    else if (proc->itimer_deadline)
        left = 1;               /* due: fires on the next tick */

    ticks_timeval(proc->itimer_interval, &out[0]);
    ticks_timeval(left, &out[1]);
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
    struct timeval64 nv[2], old[2];     /* interval, value */

    if ((int)a->a0 != ITIMER_REAL)
        return -EINVAL;

    if (a->a1 && timevals_from_caller(a, nv, a->a1, 2) != 0)
        return -EFAULT;

    for (int i = 0; a->a1 && i < 2; i++)
        if (nv[i].tv_sec < 0 || nv[i].tv_usec < 0 || nv[i].tv_usec >= 1000000)
            return -EINVAL;

    itimer_get(proc, old);

    if (a->a2 && timevals_to_caller(a, a->a2, old, 2) != 0)
        return -EFAULT;

    if (a->a1)
        itimer_set(proc, timeval_ticks(&nv[1]), timeval_ticks(&nv[0]));

    return 0;
}

/* getitimer(which, &value) */
static long sys_getitimer(syscall_args_t *a)
{
    struct timeval64 cur[2];

    if ((int)a->a0 != ITIMER_REAL)
        return -EINVAL;

    itimer_get(process_current(), cur);

    return timevals_to_caller(a, a->a1, cur, 2);
}

/* alarm(seconds): SIGALRM after that long (0 cancels); returns the seconds left on the old one. */
static long sys_alarm(syscall_args_t *a)
{
    process_t *proc = process_current();
    struct timeval64 old[2];
    uint32_t sec = a->a0;

    itimer_get(proc, old);

    if (sec > 2000000)
        sec = 2000000;

    itimer_set(proc, ms_to_ticks(sec * 1000), 0);

    return (int32_t)old[1].tv_sec + (old[1].tv_usec != 0);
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

        switch ((int)a->a0)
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

/* ---- Threads ---- */

/* clone(flags, stack, &ptid, &user_desc, &ctid); x86-64: (flags, stack, &ptid, &ctid, FS base) */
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

    if (a->native)
        return process_clone(a->frame, flags, a->a1, a->a2, 0, a->a4, a->a3);

    if ((flags & CLONE_SETTLS) && from_caller(&tls, a->a3, sizeof(tls)) != 0)
        return -EFAULT;

    return process_clone(a->frame, flags, a->a1, a->a2, &tls, 0, a->a4);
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
    user_siginfo_t info;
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
    uaddr_t addr = a->a0;
    uint32_t op = a->a1, val = a->a2, val3 = a->a5;
    uint32_t cmd = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    uint32_t ticks = 0;
    int err;

    if (!is_user(proc))
        return -EPERM;

    switch (cmd)
    {
        case FUTEX_WAIT:
        case FUTEX_WAIT_BITSET:
            if (cmd == FUTEX_WAIT_BITSET && val3 == 0)
                return -EINVAL;

            if (a->a3 && (err = futex_ticks(a->a3, time64, cmd == FUTEX_WAIT_BITSET,
                                             op & FUTEX_CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC,
                                             &ticks)) != 0)
                return err;

            return futex_wait(proc->page_directory, addr, val, ticks,
                              cmd == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : val3);

        case FUTEX_WAKE:
        case FUTEX_WAKE_BITSET:
            if (cmd == FUTEX_WAKE_BITSET && val3 == 0)
                return -EINVAL;

            return futex_wake_bitset(proc->page_directory, addr, (int)val,
                                     cmd == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : val3);

        case FUTEX_WAKE_OP:
            /* The timeout argument is the second count. */
            return futex_wake_op(proc->page_directory, addr, (int)val, a->a4, (int)a->a3, val3);

        case FUTEX_REQUEUE:
        case FUTEX_CMP_REQUEUE:
            return futex_requeue(proc->page_directory, addr, (int)val, a->a4, (int)a->a3,
                                 cmd == FUTEX_CMP_REQUEUE, val3);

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

/* sizeof(struct robust_list_head) in the caller's ABI. */
static uint32_t robust_head_size(const syscall_args_t *a)
{
    return a->native ? sizeof(struct robust_list_head_n64) : sizeof(struct robust_list_head);
}

/* set_robust_list(head, len): the caller's list, walked when it exits or execs. */
static long sys_set_robust_list(syscall_args_t *a)
{
    if (a->a1 != robust_head_size(a))
        return -EINVAL;

    process_current()->robust_list = a->a0;

    return 0;
}

/* get_robust_list(tid, &head, &len): of the caller (tid 0) or a thread of its process. */
static long sys_get_robust_list(syscall_args_t *a)
{
    process_t *proc = process_current();
    uint64_t len = robust_head_size(a);
    uint64_t head;
    size_t word = a->native ? 8 : 4;    /* of a size_t and a pointer; little endian */

    if ((int)a->a0 < 0)
        return -EINVAL;

    if ((int)a->a0)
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

    if (to_caller(a->a1, &head, word) != 0 || to_caller(a->a2, &len, word) != 0)
        return -EFAULT;

    return 0;
}

#ifdef __x86_64__

/* accept(fd, &addr, &addrlen): i386 has it only in socketcall. */
static long sys_accept(syscall_args_t *a)
{
    return socket_direct(a, SOCKOP_ACCEPT);
}

/* arch_prctl(code, addr): the caller's FS base (its TLS) and GS base. */
static long sys_arch_prctl(syscall_args_t *a)
{
    process_t *proc = process_current();

    if (!is_user(proc) || !process_is_native(proc))
        return -EPERM;

    switch ((int)a->a0)
    {
        case ARCH_SET_FS:
        case ARCH_SET_GS:
            return process_set_tls_base(proc, (int)a->a0 == ARCH_SET_GS, a->a1);

        case ARCH_GET_FS:
            return to_caller(a->a1, &proc->fs_base, sizeof(proc->fs_base));

        case ARCH_GET_GS:
            return to_caller(a->a1, &proc->gs_base, sizeof(proc->gs_base));

        default:
            return -EINVAL;
    }
}

/*
 * Linux x86-64 numbers: the syscall instruction. The functions are those of
 * the i386 table; *64 and *_time64 are the ones whose i386 form already has
 * 64-bit offsets or timespecs, as every x86-64 call does.
 */
static const syscall_fn syscall64_table[SYSCALL_LINUX64_COUNT] =
{
    [SYS64_READ]             = sys_read,
    [SYS64_WRITE]            = sys_write,
    [SYS64_OPEN]             = sys_open,
    [SYS64_CLOSE]            = sys_close,
    [SYS64_STAT]             = sys_stat64,
    [SYS64_FSTAT]            = sys_fstat64,
    [SYS64_LSTAT]            = sys_stat64,
    [SYS64_POLL]             = sys_poll,
    [SYS64_LSEEK]            = sys_lseek,
    [SYS64_MMAP]             = sys_mmap_native,
    [SYS64_MPROTECT]         = sys_mprotect,
    [SYS64_WAITID]           = sys_waitid,
    [SYS64_CLONE3]           = sys_not_supported,
    [SYS64_RSEQ]             = sys_not_supported,
    [SYS64_GETXATTR]         = sys_no_xattrs,
    [SYS64_LGETXATTR]        = sys_no_xattrs,
    [SYS64_FGETXATTR]        = sys_no_xattrs,
    [SYS64_LISTXATTR]        = sys_no_xattrs,
    [SYS64_LLISTXATTR]       = sys_no_xattrs,
    [SYS64_FLISTXATTR]       = sys_no_xattrs,
    [SYS64_FADVISE64]        = sys_fadvise64,
    [SYS64_GETRESUID]        = sys_getresid,
    [SYS64_GETRESGID]        = sys_getresid,
    [SYS64_SELECT]           = sys_select,
    [SYS64_PSELECT6]         = sys_pselect6,
    [SYS64_PPOLL]            = sys_ppoll,
    [SYS64_OPENAT]           = sys_openat,
    [SYS64_MKDIRAT]          = sys_mkdirat,
    [SYS64_UNLINKAT]         = sys_unlinkat,
    [SYS64_RENAMEAT]         = sys_renameat,
    [SYS64_RENAMEAT2]        = sys_renameat2,
    [SYS64_FACCESSAT2]       = sys_faccessat,
    [SYS64_DUP3]             = sys_dup3,
    [SYS64_GETRLIMIT]        = sys_getrlimit,
    [SYS64_PRLIMIT64]        = sys_prlimit64,
    [SYS64_GETRUSAGE]        = sys_getrusage,
    [SYS64_SCHED_GETAFFINITY] = sys_sched_getaffinity,
    [SYS64_MREMAP]           = sys_mremap,
    [SYS64_MSYNC]            = sys_msync,
    [SYS64_MADVISE]          = sys_madvise,
    [SYS64_FSYNC]            = sys_fsync,
    [SYS64_FDATASYNC]        = sys_fsync,
    [SYS64_TRUNCATE]         = sys_truncate,
    [SYS64_FTRUNCATE]        = sys_ftruncate,
    [SYS64_SYNC]             = sys_sync,
    [SYS64_MUNMAP]           = sys_munmap,
    [SYS64_BRK]              = sys_brk,
    [SYS64_RT_SIGACTION]     = sys_rt_sigaction,
    [SYS64_RT_SIGPROCMASK]   = sys_rt_sigprocmask,
    [SYS64_RT_SIGRETURN]     = sys_rt_sigreturn,
    [SYS64_IOCTL]            = sys_ioctl,
    [SYS64_PREAD64]          = sys_pread64,
    [SYS64_PWRITE64]         = sys_pwrite64,
    [SYS64_READV]            = sys_readv,
    [SYS64_WRITEV]           = sys_writev,
    [SYS64_ACCESS]           = sys_access,
    [SYS64_PIPE]             = sys_pipe,
    [SYS64_SCHED_YIELD]      = sys_yield,
    [SYS64_DUP]              = sys_dup,
    [SYS64_DUP2]             = sys_dup2,
    [SYS64_PAUSE]            = sys_pause,
    [SYS64_NANOSLEEP]        = sys_nanosleep,
    [SYS64_GETITIMER]        = sys_getitimer,
    [SYS64_ALARM]            = sys_alarm,
    [SYS64_SETITIMER]        = sys_setitimer,
    [SYS64_GETPID]           = sys_getpid,
    [SYS64_SENDFILE]         = sys_sendfile64,
    [SYS64_SOCKET]           = sys_socket,
    [SYS64_CONNECT]          = sys_connect,
    [SYS64_ACCEPT]           = sys_accept,
    [SYS64_SENDTO]           = sys_sendto,
    [SYS64_RECVFROM]         = sys_recvfrom,
    [SYS64_SENDMSG]          = sys_sendmsg,
    [SYS64_RECVMSG]          = sys_recvmsg,
    [SYS64_SOCKETPAIR]       = sys_socketpair,
    [SYS64_SHUTDOWN]         = sys_shutdown,
    [SYS64_BIND]             = sys_bind,
    [SYS64_LISTEN]           = sys_listen,
    [SYS64_GETSOCKNAME]      = sys_getsockname,
    [SYS64_GETPEERNAME]      = sys_getpeername,
    [SYS64_SETSOCKOPT]       = sys_setsockopt,
    [SYS64_GETSOCKOPT]       = sys_getsockopt,
    [SYS64_CLONE]            = sys_clone,
    [SYS64_FORK]             = sys_fork,
    [SYS64_VFORK]            = sys_vfork,
    [SYS64_EXECVE]           = sys_exec,
    [SYS64_EXIT]             = sys_exit,
    [SYS64_WAIT4]            = sys_wait4,
    [SYS64_KILL]             = sys_kill,
    [SYS64_UNAME]            = sys_uname,
    [SYS64_FCNTL]            = sys_fcntl,
    [SYS64_GETCWD]           = sys_getcwd,
    [SYS64_CHDIR]            = sys_chdir,
    [SYS64_RENAME]           = sys_rename,
    [SYS64_MKDIR]            = sys_mkdir,
    [SYS64_RMDIR]            = sys_rmdir,
    [SYS64_UNLINK]           = sys_unlink,
    [SYS64_READLINK]         = sys_readlink,
    [SYS64_CHMOD]            = sys_chmod,
    [SYS64_FCHMOD]           = sys_fchmod,
    [SYS64_CHOWN]            = sys_chmod,
    [SYS64_FCHOWN]           = sys_fchmod,
    [SYS64_LCHOWN]           = sys_chmod,
    [SYS64_UMASK]            = sys_umask,
    [SYS64_GETTIMEOFDAY]     = sys_gettimeofday,
    [SYS64_SYSINFO]          = sys_sysinfo,
    [SYS64_GETUID]           = sys_getid,
    [SYS64_GETGID]           = sys_getid,
    [SYS64_GETEUID]          = sys_getid,
    [SYS64_GETEGID]          = sys_getid,
    [SYS64_SETPGID]          = sys_setpgid,
    [SYS64_GETPPID]          = sys_getppid,
    [SYS64_GETPGRP]          = sys_getpgrp,
    [SYS64_GETGROUPS]        = sys_getgroups,
    [SYS64_GETPGID]          = sys_getpgid,
    [SYS64_RT_SIGPENDING]    = sys_rt_sigpending,
    [SYS64_RT_SIGTIMEDWAIT]  = sys_rt_sigtimedwait_time64,
    [SYS64_RT_SIGQUEUEINFO]  = sys_rt_sigqueueinfo,
    [SYS64_RT_SIGSUSPEND]    = sys_rt_sigsuspend,
    [SYS64_SIGALTSTACK]      = sys_sigaltstack,
    [SYS64_STATFS]           = sys_statfs64,
    [SYS64_FSTATFS]          = sys_fstatfs64,
    [SYS64_PRCTL]            = sys_prctl,
    [SYS64_ARCH_PRCTL]       = sys_arch_prctl,
    [SYS64_GETTID]           = sys_gettid,
    [SYS64_TKILL]            = sys_tkill,
    [SYS64_TIME]             = sys_time,
    [SYS64_FUTEX]            = sys_futex_time64,
    [SYS64_GETDENTS64]       = sys_getdents64,
    [SYS64_SET_TID_ADDRESS]  = sys_set_tid_address,
    [SYS64_CLOCK_GETTIME]    = sys_clock_gettime64,
    [SYS64_CLOCK_GETRES]     = sys_clock_getres_time64,
    [SYS64_CLOCK_NANOSLEEP]  = sys_clock_nanosleep_time64,
    [SYS64_EXIT_GROUP]       = sys_exit_group,
    [SYS64_TGKILL]           = sys_tgkill,
    [SYS64_UTIMES]           = sys_utimes,
    [SYS64_FCHOWNAT]         = sys_fchownat,
    [SYS64_FUTIMESAT]        = sys_futimesat,
    [SYS64_NEWFSTATAT]       = sys_fstatat64,
    [SYS64_READLINKAT]       = sys_readlinkat,
    [SYS64_FCHMODAT]         = sys_fchmodat,
    [SYS64_FACCESSAT]        = sys_faccessat,
    [SYS64_SET_ROBUST_LIST]  = sys_set_robust_list,
    [SYS64_GET_ROBUST_LIST]  = sys_get_robust_list,
    [SYS64_UTIMENSAT]        = sys_utimensat_time64,
    [SYS64_ACCEPT4]          = sys_accept4,
    [SYS64_PIPE2]            = sys_pipe2,
    [SYS64_RT_TGSIGQUEUEINFO] = sys_rt_tgsigqueueinfo,
    [SYS64_GETRANDOM]        = sys_getrandom,
    [SYS64_MEMBARRIER]       = sys_membarrier,
    [SYS64_STATX]            = sys_statx,
};

#endif

/* Linux i386 numbers: int 0x80. */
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
    [SYS_WAITID]      = sys_waitid,
    [SYS_CLONE3]      = sys_not_supported,
    [SYS_RSEQ]        = sys_not_supported,
    [SYS_GETXATTR]    = sys_no_xattrs,
    [SYS_LGETXATTR]   = sys_no_xattrs,
    [SYS_FGETXATTR]   = sys_no_xattrs,
    [SYS_LISTXATTR]   = sys_no_xattrs,
    [SYS_LLISTXATTR]  = sys_no_xattrs,
    [SYS_FLISTXATTR]  = sys_no_xattrs,
    [SYS_FADVISE64]   = sys_fadvise64,
    [SYS_FADVISE64_64] = sys_fadvise64,
    [SYS_GETRESUID32] = sys_getresid,
    [SYS_GETRESGID32] = sys_getresid,
    [SYS__NEWSELECT]  = sys_select,
    [SYS_PSELECT6]    = sys_pselect6,
    [SYS_PSELECT6_TIME64] = sys_pselect6_time64,
    [SYS_PPOLL]       = sys_ppoll,
    [SYS_PPOLL_TIME64] = sys_ppoll_time64,
    [SYS_OPENAT]      = sys_openat,
    [SYS_MKDIRAT]     = sys_mkdirat,
    [SYS_UNLINKAT]    = sys_unlinkat,
    [SYS_RENAMEAT]    = sys_renameat,
    [SYS_RENAMEAT2]   = sys_renameat2,
    [SYS_FACCESSAT2]  = sys_faccessat,
    [SYS_DUP3]        = sys_dup3,
    [SYS_UGETRLIMIT]  = sys_getrlimit,
    [SYS_PRLIMIT64]   = sys_prlimit64,
    [SYS_GETRUSAGE]   = sys_getrusage,
    [SYS_SCHED_GETAFFINITY] = sys_sched_getaffinity,
    [SYS_MREMAP]      = sys_mremap,
    [SYS_MSYNC]       = sys_msync,
    [SYS_MADVISE]     = sys_madvise,
    [SYS_SYNC]        = sys_sync,
    [SYS_FSYNC]       = sys_fsync,
    [SYS_FDATASYNC]   = sys_fsync,
    [SYS_TRUNCATE]    = sys_truncate,
    [SYS_FTRUNCATE]   = sys_ftruncate,
    [SYS_TRUNCATE64]  = sys_truncate64,
    [SYS_FTRUNCATE64] = sys_ftruncate64,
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
    [SYS_VFORK]       = sys_vfork,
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
    [SYS_SENDMSG]     = sys_sendmsg,
    [SYS_RECVMSG]     = sys_recvmsg,
    [SYS_SOCKETPAIR]  = sys_socketpair,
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

static syscall_fn syscall_lookup(uint32_t nr, int native)
{
#ifdef __x86_64__
    if (native && nr < SYSCALL_LINUX64_COUNT)
        return syscall64_table[nr];
#endif

    if (!native && nr < SYSCALL_LINUX_COUNT)
        return syscall_table[nr];

    /* The same numbers and structures in both ABIs (no longs or pointers in them). */

    if (nr - SYS_ROXY_BASE < SYSCALL_ROXY_COUNT)
        return roxy_syscall_table[nr - SYS_ROXY_BASE];

    return 0;
}

/* Calls that end with EINTR after a handler even with SA_RESTART (as on Linux). */
static int restartable(uint32_t nr, int native)
{
    if (native)
    {
        switch (nr)
        {
            case SYS64_PAUSE:
            case SYS64_NANOSLEEP:
            case SYS64_CLOCK_NANOSLEEP:
            case SYS64_POLL:
            case SYS64_PPOLL:
            case SYS64_SELECT:
            case SYS64_PSELECT6:
            case SYS64_RT_SIGSUSPEND:
            case SYS64_RT_SIGTIMEDWAIT:
            case SYS_ROXY_SLEEP:
                return 0;
            default:
                return 1;
        }
    }

    switch (nr)
    {
        case SYS_PAUSE:
        case SYS_NANOSLEEP:
        case SYS_CLOCK_NANOSLEEP:
        case SYS_CLOCK_NANOSLEEP_TIME64:
        case SYS_POLL:
        case SYS_PPOLL:
        case SYS_PPOLL_TIME64:
        case SYS__NEWSELECT:
        case SYS_PSELECT6:
        case SYS_PSELECT6_TIME64:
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
 * after the handler (back to the int 0x80 or syscall, call number in eax). A signal
 * with its default action (ignored now that it is unblocked, or one that
 * ends the process) restarts the call. A stop is handled by
 * process_syscall_exit.
 */
static void restart_after_signal(process_t *proc, registers_t *r, uint32_t nr, int native)
{
    int sig = process_next_signal(proc);

    if (!sig)
        return;

    const sigact_t *act = &G(proc)->sig_actions[sig];
    int caught = act->handler != HANDLER_DFL && act->handler != HANDLER_IGN;

    if (caught && !((act->flags & SA_RESTART) && restartable(nr, native)))
        return;

    frame_restart_syscall(r, nr);
}

void syscall_handler(registers_t *r)
{
    process_t *proc = process_current();

    if (is_user(proc))
        proc->trapframe = r;

    /*
     * By how the call came, not by what the process is: the kernel's own
     * int 0x80 (process_block, process_exit) nests in an x86-64 program's
     * calls, and such a program may use int 0x80 too, with the i386 ABI.
     */
    int native = frame_native_call(r);
    syscall_args_t args = {
        .nr = r->eax,
        .a0 = r->ebx, .a1 = r->ecx, .a2 = r->edx,
        .a3 = r->esi, .a4 = r->edi, .a5 = r->ebp,
        .native = native,
        .frame = r,
    };

#ifdef __x86_64__
    if (native)
    {
        args.a0 = r->rdi;
        args.a1 = r->rsi;
        args.a2 = r->rdx;
        args.a3 = r->r10;
        args.a4 = r->r8;
        args.a5 = r->r9;
    }

    /* syscall from 32-bit code: no ABI of ours. */
    if (r->int_no == SYSCALL32_VECTOR)
    {
        frame_set_syscall_result(r, -ENOSYS);
        return;
    }
#endif

    uint32_t nr = args.nr;
    syscall_fn fn = syscall_lookup(nr, native);

    /* Not implemented (yet): logged, so the list of what to add next is in the serial log. */
    if (!fn)
    {
        klog("[syscall] pid %u (%s): unknown %ssyscall %u (0x%x)\n",
             proc ? proc->pid : 0, proc ? proc->name : "?", native ? "x86-64 " : "", nr, nr);
        frame_set_syscall_result(r, -ENOSYS);
        return;
    }

    frame_set_syscall_result(r, fn(&args));

    /* sigreturn's result is the interrupted code's eax, whatever it looks like. */
    int may_restart = fn != sys_sigreturn && fn != sys_rt_sigreturn;

    if (is_user(proc) && frame_from_user(r) && frame_syscall_result(r) == -EINTR && may_restart)
        restart_after_signal(proc, r, nr, native);

    /*
     * On the way back to user mode, holding no kernel state: a process
     * killed meanwhile exits, one told to stop stops.
     */
    if (is_user(proc) && frame_from_user(r) && (proc->killed || proc->sig_stop))
        process_syscall_exit(proc, r, nr, may_restart);
}
