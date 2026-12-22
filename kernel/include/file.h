#ifndef FILE_H
#define FILE_H

#include "types.h"
#include "uapi/abi.h"
#include "vfs.h"
#include "pipe.h"

struct process;
struct socket;

/* Open files shared by all processes (fork shares them, like dup). */
#define MAX_OPEN_FILES 64

typedef enum
{
    FILE_NONE = 0,
    FILE_INODE,     /* a file, directory or device found through the VFS */
    FILE_PIPE,      /* one end of a pipe: O_RDONLY reads, O_WRONLY writes */
    FILE_SOCKET,    /* a socket (kernel/net/socket.c), freed with the file */
    FILE_PAIR,      /* one end of a socketpair: reads one pipe, writes another */
} file_type_t;

/*
 * An open file. Descriptors in different processes may point at the same
 * file_t (after fork); they then share the offset, as in POSIX.
 */
typedef struct file
{
    file_type_t type;
    int refcount;       /* 0 = free slot */
    int flags;          /* O_* from open() */
    uint32_t offset;    /* bytes; for directories the readdir position */
    inode_t *inode;     /* FILE_INODE */
    pipe_t *pipe;       /* FILE_PIPE; FILE_PAIR: what the other end sends */
    pipe_t *pipe_out;   /* FILE_PAIR: what this end sends */
    struct socket *socket;  /* FILE_SOCKET */
    char path[PATH_MAX];    /* FILE_INODE: the absolute path it was opened by (/proc/<pid>/fd) */
} file_t;

void file_init(void);

/* Opens path relative to the caller's working directory. 0 on failure. */
file_t *file_open(const char *path, int flags);

/* Same, but returns 0 with *out set, or -errno. */
int file_open_err(const char *path, int flags, file_t **out);

/* ftruncate() and fsync(). Return 0 or -errno. */
int file_resize(file_t *file, uint32_t size);
int file_sync(file_t *file);

/* A new pipe: *read_end and *write_end. Returns 0, or -ENOMEM / -ENFILE. */
int file_pipe(file_t **read_end, file_t **write_end);

/* A connected pair of stream sockets (socketpair). Returns 0, or -ENOMEM / -ENFILE. */
int file_pair(file_t *ends[2]);

/*
 * recv and send on one end of a pair, flags MSG_PEEK and MSG_DONTWAIT.
 * Sending to a closed end gives -EPIPE without a signal, as on our TCP sockets.
 */
int file_pair_recv(file_t *file, void *buf, uint32_t len, int flags);
int file_pair_send(file_t *file, const void *buf, uint32_t len, int flags);

/* shutdown(how) of one end: SHUT_*. Returns 0 or -EINVAL. */
int file_pair_shutdown(file_t *file, int how);

/* A file for socket so (which it then owns). Returns 0, or -ENFILE. */
int file_socket(struct socket *so, file_t **out);

file_t *file_dup(file_t *file);

/* Drops one reference; the file is freed with the last one. Never sleeps. */
void file_close(file_t *file);

/*
 * Kernel-buffer I/O at the file offset, which advances. read returns 0 at
 * end of file; /dev/tty reads return one line (or len bytes), echoing it.
 * Both return -errno on error (-EINTR when the reader is killed while
 * waiting). With O_NONBLOCK, pipes, sockets and the console return
 * -EAGAIN instead of waiting.
 */
int file_read(file_t *file, void *buf, uint32_t len);
int file_write(file_t *file, const void *buf, uint32_t len);

/*
 * Same for a regular file at byte pos, leaving file->offset alone (pread,
 * pwrite). Safe while another user of file moves its offset. -ESPIPE for
 * anything but a regular file.
 */
int file_read_at(file_t *file, void *buf, uint32_t len, uint32_t pos);
int file_write_at(file_t *file, const void *buf, uint32_t len, uint32_t pos);

/*
 * What poll() would report for file now: POLLIN / POLLOUT / POLLERR /
 * POLLHUP (uapi/abi.h). Regular files and devices are always ready; the
 * console is readable when a key is waiting (a read then takes a line).
 */
int file_poll(file_t *file);

/* Returns the new offset, or -ESPIPE (devices and pipes) / -EINVAL. */
int file_seek(file_t *file, int32_t offset, int whence);

/* Next directory entry: 1, or 0 at the end, -ENOTDIR if file is not a directory. */
int file_readdir(file_t *file, vfs_dirent_t *out);

int file_stat(file_t *file, struct stat *st);

/*
 * What /proc/<pid>/fd/N links to: the path the file was opened by,
 * "pipe:[n]" or "socket:[n]". Returns the length (no NUL is counted).
 */
int file_link_text(file_t *file, char *out, uint32_t size);

/*
 * Per-process descriptor table (process_t::files). Kernel threads have
 * one too, but normally leave it empty.
 */
int fd_install(struct process *proc, file_t *file);  /* lowest free fd, or -EMFILE */
int fd_install_from(struct process *proc, file_t *file, int min);  /* lowest free fd >= min */
file_t *fd_get(struct process *proc, int fd);
int fd_close(struct process *proc, int fd);
void fd_close_all(struct process *proc);

/* execve: closes the descriptors marked FD_CLOEXEC. */
void fd_close_on_exec(struct process *proc);

/* Gives dst the same open files as src (each one gains a reference). */
void fd_copy(struct process *dst, struct process *src);

/* stdin, stdout and stderr on /dev/tty. Returns -1 if it cannot be opened. */
int fd_open_stdio(struct process *proc);

#endif
