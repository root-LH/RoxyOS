#include "include/file.h"
#include "include/process.h"
#include "include/pagecache.h"
#include "include/vfs.h"
#include "include/string.h"
#include "include/cpu.h"
#include "include/rtc.h"
#include "include/net/socket.h"
#include "include/tty.h"
#include "include/devfs.h"
#include "include/printk.h"
#include "include/memory.h"

static file_t file_table[MAX_OPEN_FILES];

void file_init(void)
{
    memset(file_table, 0, sizeof(file_table));
}

static file_t *file_alloc(file_type_t type, int flags)
{
    uint32_t irq = irq_save();

    for (int i = 0; i < MAX_OPEN_FILES; i++)
    {
        file_t *file = &file_table[i];

        if (file->refcount != 0)
            continue;

        memset(file, 0, sizeof(file_t));
        file->type = type;
        file->flags = flags;
        file->refcount = 1;

        irq_restore(irq);
        return file;
    }

    irq_restore(irq);
    return 0;
}

int file_open_err(const char *path, int flags, file_t **out)
{
    inode_t *inode;
    int r = vfs_open(path, flags, &inode);

    if (r != 0)
        return r;

    file_t *file = file_alloc(FILE_INODE, flags);

    if (!file)
    {
        inode_put(inode);
        return -ENFILE;
    }

    file->inode = inode;

    if (vfs_abspath(vfs_getcwd(), path, file->path) != 0)
        file->path[0] = '\0';

    *out = file;

    return 0;
}

file_t *file_open(const char *path, int flags)
{
    file_t *file;

    return file_open_err(path, flags, &file) == 0 ? file : 0;
}

int file_pipe(file_t **read_end, file_t **write_end)
{
    pipe_t *pipe = pipe_create();

    if (!pipe)
        return -ENOMEM;

    file_t *r = file_alloc(FILE_PIPE, O_RDONLY);
    file_t *w = file_alloc(FILE_PIPE, O_WRONLY);

    if (!r || !w)
    {
        if (r)
            r->refcount = 0;

        if (w)
            w->refcount = 0;

        pipe_close(pipe, 0);
        pipe_close(pipe, 1);
        return -ENFILE;
    }

    r->pipe = w->pipe = pipe;
    *read_end = r;
    *write_end = w;

    return 0;
}

int file_pair(file_t *ends[2])
{
    pipe_t *ab = pipe_create();
    pipe_t *ba = pipe_create();

    if (!ab || !ba)
    {
        kfree(ab);
        kfree(ba);
        return -ENOMEM;
    }

    ends[0] = file_alloc(FILE_PAIR, O_RDWR);
    ends[1] = file_alloc(FILE_PAIR, O_RDWR);

    if (!ends[0] || !ends[1])
    {
        for (int i = 0; i < 2; i++)
        {
            if (ends[i])
                ends[i]->refcount = 0;
        }

        kfree(ab);
        kfree(ba);
        return -ENFILE;
    }

    ends[0]->pipe_out = ends[1]->pipe = ab;
    ends[1]->pipe_out = ends[0]->pipe = ba;

    return 0;
}

int file_pair_recv(file_t *file, void *buf, uint32_t len, int flags)
{
    if (len == 0)
        return 0;

    return pipe_read(file->pipe, buf, len,
                     (flags & MSG_DONTWAIT ? PIPE_NONBLOCK : 0) | (flags & MSG_PEEK ? PIPE_PEEK : 0));
}

int file_pair_send(file_t *file, const void *buf, uint32_t len, int flags)
{
    if (len == 0)
        return 0;

    return pipe_write(file->pipe_out, buf, len,
                      PIPE_NOSIGNAL | (flags & MSG_DONTWAIT ? PIPE_NONBLOCK : 0));
}

int file_pair_shutdown(file_t *file, int how)
{
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR)
        return -EINVAL;

    if (how != SHUT_WR)
        pipe_shutdown(file->pipe);

    if (how != SHUT_RD)
        pipe_shutdown(file->pipe_out);

    return 0;
}

int file_socket(socket_t *so, file_t **out)
{
    file_t *file = file_alloc(FILE_SOCKET, O_RDWR);

    if (!file)
        return -ENFILE;

    file->socket = so;
    *out = file;

    return 0;
}

file_t *file_dup(file_t *file)
{
    uint32_t irq = irq_save();

    file->refcount++;

    irq_restore(irq);

    return file;
}

void file_close(file_t *file)
{
    uint32_t irq = irq_save();
    inode_t *inode = 0;
    pipe_t *pipe = 0, *pipe_out = 0;
    socket_t *so = 0;
    int write_end = (file->flags & O_ACCMODE) != O_RDONLY;

    if (file->refcount > 0 && --file->refcount == 0)
    {
        inode = file->inode;
        pipe = file->pipe;
        pipe_out = file->pipe_out;
        so = file->socket;
        file->inode = 0;
        file->pipe = 0;
        file->pipe_out = 0;
        file->socket = 0;
        file->type = FILE_NONE;
    }

    irq_restore(irq);

    inode_put(inode);

    if (pipe_out)                       /* a pair: reads pipe, writes pipe_out */
    {
        pipe_close(pipe, 0);
        pipe_close(pipe_out, 1);
    }
    else if (pipe)
    {
        pipe_close(pipe, write_end);
    }

    if (so)
        sock_close(so);
}

static int readable(file_t *file)
{
    return (file->flags & O_ACCMODE) != O_WRONLY;
}

static int writable(file_t *file)
{
    return (file->flags & O_ACCMODE) != O_RDONLY;
}

static int nonblocking(const file_t *file)
{
    return (file->flags & O_NONBLOCK) != 0;
}

int file_read(file_t *file, void *buf, uint32_t len)
{
    if (!readable(file))
        return -EBADF;

    if (len == 0)
        return 0;

    if (file->type == FILE_PIPE)
        return pipe_read(file->pipe, buf, len, nonblocking(file) ? PIPE_NONBLOCK : 0);

    if (file->type == FILE_PAIR)
        return file_pair_recv(file, buf, len, nonblocking(file) ? MSG_DONTWAIT : 0);

    if (file->type == FILE_SOCKET)
        return sock_recvfrom(file->socket, buf, len, nonblocking(file) ? MSG_DONTWAIT : 0, 0, 0);

    inode_t *inode = file->inode;

    if (inode->type == INODE_DIR)
        return -EISDIR;

    if (devfs_is_tty(inode))
        return tty_read(buf, len, nonblocking(file));

    int n = pagecache_read(inode, file->offset, buf, len);

    if (n > 0 && inode->type == INODE_FILE)
        file->offset += n;

    return n;
}

int file_read_at(file_t *file, void *buf, uint32_t len, uint32_t pos)
{
    if (!readable(file))
        return -EBADF;

    if (file->type != FILE_INODE || file->inode->type != INODE_FILE)
        return -ESPIPE;

    if (len == 0)
        return 0;

    return pagecache_read(file->inode, pos, buf, len);
}

int file_write(file_t *file, const void *buf, uint32_t len)
{
    if (!writable(file))
        return -EBADF;

    if (len == 0)
        return 0;

    if (file->type == FILE_PIPE)
        return pipe_write(file->pipe, buf, len, nonblocking(file) ? PIPE_NONBLOCK : 0);

    if (file->type == FILE_PAIR)
        return file_pair_send(file, buf, len, nonblocking(file) ? MSG_DONTWAIT : 0);

    if (file->type == FILE_SOCKET)
        return sock_sendto(file->socket, buf, len, nonblocking(file) ? MSG_DONTWAIT : 0, 0, 0);

    inode_t *inode = file->inode;

    if (inode->type == INODE_FILE && (file->flags & O_APPEND))
        file->offset = inode->size;

    int n = pagecache_write(inode, file->offset, buf, len);

    if (n > 0 && inode->type == INODE_FILE)
        file->offset += n;

    return n;
}

int file_write_at(file_t *file, const void *buf, uint32_t len, uint32_t pos)
{
    if (!writable(file))
        return -EBADF;

    if (file->type != FILE_INODE || file->inode->type != INODE_FILE)
        return -ESPIPE;

    if (len == 0)
        return 0;

    inode_t *inode = file->inode;

    /* Like Linux: O_APPEND appends whatever offset pwrite was given. */
    if (file->flags & O_APPEND)
        pos = inode->size;

    return pagecache_write(inode, pos, buf, len);
}

int file_resize(file_t *file, uint32_t size)
{
    if (!writable(file) || file->type != FILE_INODE)
        return -EINVAL;

    return vfs_resize(file->inode, size);
}

int file_sync(file_t *file)
{
    /* Everything but what shared mappings changed is on the disk already. */
    return file->type == FILE_INODE ? pagecache_sync(file->inode) : -EINVAL;
}

int file_poll(file_t *file)
{
    switch (file->type)
    {
        case FILE_PIPE:
            return pipe_poll(file->pipe, (file->flags & O_ACCMODE) != O_RDONLY);

        case FILE_PAIR:
        {
            int in = pipe_poll(file->pipe, 0), out = pipe_poll(file->pipe_out, 1);

            /* Like Linux: a write that would fail is "ready"; POLLHUP only once both ways ended. */
            if (out & POLLERR)
                return in | POLLOUT;

            return (in & ~POLLHUP) | out;
        }

        case FILE_SOCKET:
            return sock_poll(file->socket);

        case FILE_INODE:
            if (devfs_is_tty(file->inode))
                return (tty_readable() ? POLLIN : 0) | POLLOUT;

            return POLLIN | POLLOUT;    /* files and the other devices never wait */

        default:
            return POLLNVAL;
    }
}

int file_seek(file_t *file, int32_t offset, int whence)
{
    inode_t *inode = file->inode;

    if (file->type != FILE_INODE ||
        (inode->type != INODE_FILE && inode->type != INODE_DIR))
        return -ESPIPE;

    int32_t base;

    switch (whence)
    {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (int32_t)file->offset; break;
        case SEEK_END: base = (int32_t)inode->size; break;
        default:       return -EINVAL;
    }

    int32_t pos = base + offset;

    /*
     * Seeking past the end is allowed; the gap reads as zeros. Offsets
     * stay below 2 GB so the result can never look like -errno.
     */
    if (pos < 0 || (offset > 0 && pos < base))
        return -EINVAL;

    file->offset = (uint32_t)pos;

    return pos;
}

int file_readdir(file_t *file, vfs_dirent_t *out)
{
    inode_t *inode = file->inode;

    if (file->type != FILE_INODE || inode->type != INODE_DIR)
        return -ENOTDIR;

    return inode->fs->ops->readdir(inode, &file->offset, out);
}

int file_stat(file_t *file, struct stat *st)
{
    if (file->type == FILE_PIPE)
    {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFIFO | 0600;
        st->st_size = file->pipe->count;    /* bytes waiting to be read */
        st->st_nlink = 1;
        st->st_atime = st->st_mtime = st->st_ctime = (long)rtc_now();
        return 0;
    }

    if (file->type == FILE_SOCKET || file->type == FILE_PAIR)
    {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFSOCK | 0600;
        st->st_size = file->type == FILE_PAIR ? (long)file->pipe->count : (long)sock_pending(file->socket);
        st->st_nlink = 1;
        st->st_atime = st->st_mtime = st->st_ctime = (long)rtc_now();
        return 0;
    }

    vfs_inode_stat(file->inode, st);

    return 0;
}

int file_link_text(file_t *file, char *out, uint32_t size)
{
    int n;

    /* Pipes and sockets are named by their kernel object, as Linux names them by inode. */
    if (file->type == FILE_PIPE)
        n = ksnprintf(out, size, "pipe:[%u]", (uint32_t)(((uintptr_t)file->pipe >> 4) & 0xFFFFFF));
    else if (file->type == FILE_PAIR)
        n = ksnprintf(out, size, "socket:[%u]", (uint32_t)(((uintptr_t)file->pipe >> 4) & 0xFFFFFF));
    else if (file->type == FILE_SOCKET)
        n = ksnprintf(out, size, "socket:[%u]", (uint32_t)(((uintptr_t)file->socket >> 4) & 0xFFFFFF));
    else
        n = ksnprintf(out, size, "%s", file->path[0] ? file->path : "/");

    return n < (int)size ? n : (int)size - 1;
}

int fd_install_from(process_t *proc, file_t *file, int min)
{
    for (int fd = min < 0 ? 0 : min; fd < PROCESS_MAX_FD; fd++)
    {
        if (!G(proc)->files[fd])
        {
            G(proc)->files[fd] = file;
            G(proc)->fd_flags[fd] = 0;
            return fd;
        }
    }

    return -EMFILE;
}

int fd_install(process_t *proc, file_t *file)
{
    return fd_install_from(proc, file, 0);
}

file_t *fd_get(process_t *proc, int fd)
{
    if (!proc || fd < 0 || fd >= PROCESS_MAX_FD)
        return 0;

    return G(proc)->files[fd];
}

int fd_close(process_t *proc, int fd)
{
    file_t *file = fd_get(proc, fd);

    if (!file)
        return -EBADF;

    G(proc)->files[fd] = 0;
    G(proc)->fd_flags[fd] = 0;
    file_close(file);

    return 0;
}

void fd_close_on_exec(process_t *proc)
{
    for (int fd = 0; fd < PROCESS_MAX_FD; fd++)
    {
        if (G(proc)->files[fd] && (G(proc)->fd_flags[fd] & FD_CLOEXEC))
            fd_close(proc, fd);
    }
}

void fd_close_all(process_t *proc)
{
    for (int fd = 0; fd < PROCESS_MAX_FD; fd++)
        fd_close(proc, fd);
}

void fd_copy(process_t *dst, process_t *src)
{
    for (int fd = 0; fd < PROCESS_MAX_FD; fd++)
    {
        dst->files[fd] = src->files[fd] ? file_dup(src->files[fd]) : 0;
        dst->fd_flags[fd] = src->fd_flags[fd];
    }
}

int fd_open_stdio(process_t *proc)
{
    file_t *tty = file_open("/dev/tty", O_RDWR);

    if (!tty)
        return -1;

    /* One open file behind 0, 1 and 2, like a terminal. */
    G(proc)->files[STDIN_FILENO]  = tty;
    G(proc)->files[STDOUT_FILENO] = file_dup(tty);
    G(proc)->files[STDERR_FILENO] = file_dup(tty);

    return 0;
}
