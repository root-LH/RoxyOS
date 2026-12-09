#include "../include/procfs.h"
#include "../include/process.h"
#include "../include/string.h"
#include "../include/rtc.h"

enum
{
    PROC_ROOT = 1,
    PROC_SELF,
    PROC_COUNT
};

static fs_t procfs;
static inode_t proc_inodes[PROC_COUNT];     /* permanent, like devfs's */

/* The calling process's program, looked up through the VFS each time. */
static int lookup_exe(inode_t **out)
{
    process_t *proc = process_current();

    if (!proc || proc->type != PROCESS_USER || !G(proc)->exe[0])
        return -ENOENT;

    return vfs_lookup(G(proc)->exe, out);
}

static int proc_lookup(inode_t *dir, const char *name, inode_t **out)
{
    if (dir->ino == PROC_ROOT && strcmp(name, "self") == 0)
    {
        *out = inode_dup(&proc_inodes[PROC_SELF]);
        return 0;
    }

    if (dir->ino == PROC_SELF && strcmp(name, "exe") == 0)
        return lookup_exe(out);

    return -ENOENT;
}

static int proc_readdir(inode_t *dir, uint32_t *pos, vfs_dirent_t *out)
{
    uint32_t i = *pos;

    if (i >= 3)
        return 0;

    if (i < 2)
    {
        out->ino = dir->ino;
        out->type = INODE_DIR;
        strcpy(out->name, i == 0 ? "." : "..");
    }
    else if (dir->ino == PROC_ROOT)
    {
        out->ino = PROC_SELF;
        out->type = INODE_DIR;
        strcpy(out->name, "self");
    }
    else
    {
        out->ino = PROC_COUNT;
        out->type = INODE_FILE;     /* really a link; there is no link type */
        strcpy(out->name, "exe");
    }

    (*pos)++;

    return 1;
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

static int proc_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    (void)inode; (void)offset; (void)buf; (void)len;
    return -EISDIR;     /* only directories live here */
}

static int proc_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len)
{
    (void)inode; (void)offset; (void)buf; (void)len;
    return -EISDIR;
}

static int proc_truncate(inode_t *inode)
{
    (void)inode;
    return -EISDIR;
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

int procfs_readlink(const char *abs, char *out, uint32_t size)
{
    process_t *proc = process_current();

    if (strcmp(abs, "/proc/self/exe") != 0)
        return -EINVAL;

    if (!proc || !G(proc)->exe[0])
        return -ENOENT;

    uint32_t n = strlen(G(proc)->exe);

    if (n > size)
        n = size;

    memcpy(out, G(proc)->exe, n);

    return (int)n;
}

fs_t *procfs_create(void)
{
    procfs.type = "proc";
    procfs.ops = &procfs_ops;

    for (int i = PROC_ROOT; i < PROC_COUNT; i++)
    {
        inode_t *inode = &proc_inodes[i];

        inode->fs = &procfs;
        inode->ino = (uint32_t)i;
        inode->refcount = 1;
        inode->type = INODE_DIR;
        inode->nlink = 2;
        inode->mtime = inode->ctime = rtc_boot_time();
    }

    procfs.root = &proc_inodes[PROC_ROOT];

    return &procfs;
}
