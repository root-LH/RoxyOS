#include "../include/devfs.h"
#include "../include/tty.h"
#include "../include/printk.h"
#include "../include/string.h"
#include "../include/rtc.h"
#include "../include/random.h"

enum
{
    DEV_ROOT = 1,
    DEV_TTY,
    DEV_NULL,
    DEV_ZERO,
    DEV_RANDOM,
    DEV_URANDOM,
    DEV_COUNT
};

static const char *const dev_names[DEV_COUNT] =
{
    [DEV_TTY]  = "tty",
    [DEV_NULL] = "null",
    [DEV_ZERO] = "zero",
    [DEV_RANDOM]  = "random",       /* both: kernel ChaCha20 (random.h), never block */
    [DEV_URANDOM] = "urandom",
};

static fs_t devfs;

/* Not in the inode cache: these live as long as the kernel. */
static inode_t dev_inodes[DEV_COUNT];

int devfs_is_tty(const inode_t *inode)
{
    return inode == &dev_inodes[DEV_TTY];
}

static int dev_lookup(inode_t *dir, const char *name, inode_t **out)
{
    (void)dir;

    for (int i = DEV_TTY; i < DEV_COUNT; i++)
    {
        if (strcmp(dev_names[i], name) == 0)
        {
            *out = inode_dup(&dev_inodes[i]);
            return 0;
        }
    }

    return -ENOENT;
}

/* The device list is fixed. */
static int dev_create(inode_t *dir, const char *name, int type, inode_t **out)
{
    (void)dir; (void)name; (void)type; (void)out;

    return -EROFS;
}

static int dev_remove(inode_t *dir, const char *name, int dir_only)
{
    (void)dir; (void)name; (void)dir_only;

    return -EROFS;
}

static int dev_rename(inode_t *a, const char *an, inode_t *b, const char *bn)
{
    (void)a; (void)an; (void)b; (void)bn;

    return -EROFS;
}

static int dev_readdir(inode_t *dir, uint32_t *pos, vfs_dirent_t *out)
{
    (void)dir;

    /* *pos counts entries: ".", "..", then the devices. */
    uint32_t i = *pos;

    if (i >= 2 + DEV_COUNT - DEV_TTY)
        return 0;

    if (i < 2)
    {
        out->ino = DEV_ROOT;
        out->type = INODE_DIR;
        strcpy(out->name, i == 0 ? "." : "..");
    }
    else
    {
        uint32_t dev = DEV_TTY + (i - 2);

        out->ino = dev;
        out->type = INODE_CHAR;
        strcpy(out->name, dev_names[dev]);
    }

    (*pos)++;

    return 1;
}

static int dev_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    (void)offset;

    switch (inode->ino)
    {
        case DEV_TTY:  return tty_read(buf, len, 0);  /* file_read calls tty_read itself */
        case DEV_NULL: return 0;
        case DEV_ZERO: memset(buf, 0, len); return (int)len;
        case DEV_RANDOM:
        case DEV_URANDOM: random_get(buf, len); return (int)len;
        default:       return -EISDIR;
    }
}

static int dev_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len)
{
    (void)offset;

    switch (inode->ino)
    {
        case DEV_TTY:
            return tty_write(buf, len);

        case DEV_RANDOM:
        case DEV_URANDOM:
        {
            /* Written bytes stir the pool (no credit, as on Linux). */
            const uint8_t *p = buf;

            for (uint32_t i = 0; i + 4 <= len; i += 4)
                random_add((uint32_t)p[i] | (uint32_t)p[i + 1] << 8 |
                           (uint32_t)p[i + 2] << 16 | (uint32_t)p[i + 3] << 24);

            random_add(len);
            return (int)len;
        }

        case DEV_NULL:
        case DEV_ZERO:
            return (int)len;

        default:
            return -EISDIR;
    }
}

static int dev_truncate(inode_t *inode)
{
    (void)inode;

    return 0;
}

static int dev_statfs(fs_t *fs, statfs_t *out)
{
    (void)fs;

    memset(out, 0, sizeof(*out));

    return 0;
}

static const fs_ops_t devfs_ops =
{
    .lookup   = dev_lookup,
    .create   = dev_create,
    .remove   = dev_remove,
    .rename   = dev_rename,
    .readdir  = dev_readdir,
    .read     = dev_read,
    .write    = dev_write,
    .truncate = dev_truncate,
    .statfs   = dev_statfs,
};

fs_t *devfs_create(void)
{
    devfs.type = "devfs";
    devfs.ops = &devfs_ops;

    for (int i = DEV_ROOT; i < DEV_COUNT; i++)
    {
        inode_t *inode = &dev_inodes[i];

        inode->fs = &devfs;
        inode->ino = (uint32_t)i;
        inode->refcount = 1;        /* permanent */
        inode->type = i == DEV_ROOT ? INODE_DIR : INODE_CHAR;
        inode->nlink = 1;
        inode->mtime = inode->ctime = rtc_boot_time();
    }

    devfs.root = &dev_inodes[DEV_ROOT];

    return &devfs;
}
