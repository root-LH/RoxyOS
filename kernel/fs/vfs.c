#include "../include/vfs.h"
#include "../include/rxfs.h"
#include "../include/devfs.h"
#include "../include/rtc.h"
#include "../include/procfs.h"
#include "../include/ata.h"
#include "../include/process.h"
#include "../include/memory.h"
#include "../include/string.h"
#include "../include/printk.h"
#include "../include/panic.h"
#include "../include/cpu.h"
#include "../include/pagecache.h"

/* Sectors before the file system: boot code and kernel (boot/stage1.asm). */
#define FS_START_SECTOR 2048

/* ------------------------------------------------------------------ */
/* Inode cache                                                         */
/* ------------------------------------------------------------------ */

static inode_t inode_cache[INODE_CACHE_SIZE];

inode_t *inode_get(fs_t *fs, uint32_t ino, int *is_new)
{
    uint32_t flags = irq_save();
    inode_t *free_slot = 0;

    *is_new = 0;

    for (int i = 0; i < INODE_CACHE_SIZE; i++)
    {
        inode_t *inode = &inode_cache[i];

        if (inode->refcount == 0)
        {
            if (!free_slot && !inode->unlinked)
                free_slot = inode;
            continue;
        }

        if (inode->fs == fs && inode->ino == ino)
        {
            inode->refcount++;
            irq_restore(flags);
            return inode;
        }
    }

    if (free_slot)
    {
        pagecache_detach(free_slot);
        memset(free_slot, 0, sizeof(inode_t));
        free_slot->fs = fs;
        free_slot->ino = ino;
        free_slot->refcount = 1;
        *is_new = 1;
    }
    else
    {
        klog("[vfs] inode cache full\n");
    }

    irq_restore(flags);

    return free_slot;
}

inode_t *inode_find(fs_t *fs, uint32_t ino)
{
    for (int i = 0; i < INODE_CACHE_SIZE; i++)
    {
        inode_t *inode = &inode_cache[i];

        if (inode->refcount > 0 && inode->fs == fs && inode->ino == ino)
            return inode;
    }

    return 0;
}

inode_t *inode_dup(inode_t *inode)
{
    uint32_t flags = irq_save();
    inode->refcount++;
    irq_restore(flags);

    return inode;
}

void inode_put(inode_t *inode)
{
    if (!inode)
        return;

    uint32_t flags = irq_save();

    /* Metadata is written through on every change, so nothing to flush. */
    if (inode->refcount > 0 && --inode->refcount == 0 && inode->unlinked)
        pagecache_kick();

    irq_restore(flags);
}

void inode_evict_unlinked(void)
{
    for (int i = 0; i < INODE_CACHE_SIZE; i++)
    {
        inode_t *inode = &inode_cache[i];
        uint32_t flags = irq_save();
        int gone = inode->refcount == 0 && inode->unlinked;

        if (gone)
            inode->refcount = 1;

        irq_restore(flags);

        if (gone)
        {
            inode->fs->ops->evict(inode);
            inode->unlinked = 0;
            inode_put(inode);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Mount table                                                         */
/* ------------------------------------------------------------------ */

typedef struct
{
    char path[PATH_MAX];
    fs_t *fs;
} mount_t;

static mount_t mounts[MAX_MOUNTS];
static int mount_count = 0;

int vfs_mount(const char *path, fs_t *fs)
{
    if (mount_count == MAX_MOUNTS || strlen(path) >= PATH_MAX)
        return -1;

    strcpy(mounts[mount_count].path, path);
    mounts[mount_count].fs = fs;
    fs->dev = (uint32_t)mount_count + 1;
    mount_count++;

    klog("[vfs] %s mounted on %s\n", fs->type, path);

    return 0;
}

const char *vfs_mount_info(int i, fs_t **fs)
{
    if (i < 0 || i >= mount_count)
        return 0;

    *fs = mounts[i].fs;
    return mounts[i].path;
}

static int is_mount_point(const char *abs)
{
    for (int i = 0; i < mount_count; i++)
    {
        if (strcmp(mounts[i].path, abs) == 0)
            return 1;
    }

    return 0;
}

/*
 * The mount whose path is the longest prefix of abs (on a component
 * boundary). *rest points at what is left to look up inside it.
 */
static mount_t *find_mount(const char *abs, const char **rest)
{
    mount_t *best = 0;
    uint32_t best_len = 0;

    for (int i = 0; i < mount_count; i++)
    {
        const char *mp = mounts[i].path;
        uint32_t len = strlen(mp);

        if (strcmp(mp, "/") == 0)
            len = 0;        /* matches everything */
        else if (memcmp(abs, mp, len) != 0 || (abs[len] != '/' && abs[len] != '\0'))
            continue;

        if (!best || len > best_len)
        {
            best = &mounts[i];
            best_len = len;
        }
    }

    if (best)
        *rest = abs + best_len;

    return best;
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

const char *vfs_getcwd(void)
{
    process_t *proc = process_current();

    return (proc && G(proc)->cwd[0]) ? G(proc)->cwd : "/";
}

int vfs_abspath(const char *cwd, const char *path, char *out)
{
    /* Component start offsets in out, to pop on "..". */
    uint32_t starts[PATH_MAX / 2];
    int depth = 0;
    uint32_t len = 0;

    out[0] = '\0';

    for (int pass = 0; pass < 2; pass++)
    {
        const char *p = pass == 0 ? cwd : path;

        if (pass == 0 && path[0] == '/')
            continue;       /* absolute: ignore cwd */

        while (*p)
        {
            while (*p == '/')
                p++;

            if (*p == '\0')
                break;

            const char *name = p;
            uint32_t n = 0;

            while (p[n] && p[n] != '/')
                n++;

            p += n;

            if (n == 1 && name[0] == '.')
                continue;

            if (n == 2 && name[0] == '.' && name[1] == '.')
            {
                if (depth > 0)
                    len = starts[--depth];

                out[len] = '\0';
                continue;
            }

            if (n > NAME_MAX || len + 1 + n >= PATH_MAX)
                return -ENAMETOOLONG;

            starts[depth++] = len;
            out[len++] = '/';
            memcpy(out + len, name, n);
            len += n;
            out[len] = '\0';
        }
    }

    if (len == 0)
        strcpy(out, "/");

    return 0;
}

static int make_abs(const char *path, char *out)
{
    if (!path || path[0] == '\0')
        return -ENOENT;

    return vfs_abspath(vfs_getcwd(), path, out);
}

/* Looks up a normalized absolute path. Returns 0 or -errno. */
static int walk(const char *abs, inode_t **out)
{
    const char *rest;
    mount_t *m = find_mount(abs, &rest);

    if (!m)
        return -ENOENT;

    inode_t *cur = inode_dup(m->fs->root);
    char name[NAME_MAX + 1];

    while (*rest)
    {
        while (*rest == '/')
            rest++;

        if (*rest == '\0')
            break;

        uint32_t n = 0;

        while (rest[n] && rest[n] != '/')
        {
            name[n] = rest[n];
            n++;
        }

        name[n] = '\0';
        rest += n;

        inode_t *next;
        int r = cur->type != INODE_DIR ? -ENOTDIR : cur->fs->ops->lookup(cur, name, &next);

        if (r != 0)
        {
            inode_put(cur);
            return r < 0 ? r : -ENOENT;
        }

        inode_put(cur);
        cur = next;
    }

    *out = cur;

    return 0;
}

/*
 * Splits path into its directory (looked up, referenced) and last name.
 * Mount points themselves cannot be created, removed or renamed.
 */
static int walk_parent(const char *path, inode_t **dir, char *name)
{
    char abs[PATH_MAX];
    int r = make_abs(path, abs);

    if (r != 0)
        return r;

    if (strcmp(abs, "/") == 0 || is_mount_point(abs))
        return -EBUSY;

    char *slash = abs;

    for (char *p = abs; *p; p++)
    {
        if (*p == '/')
            slash = p;
    }

    strcpy(name, slash + 1);

    if (slash == abs)
        slash[1] = '\0';    /* parent is "/" */
    else
        *slash = '\0';

    if ((r = walk(abs, dir)) != 0)
        return r;

    if ((*dir)->type != INODE_DIR)
    {
        inode_put(*dir);
        return -ENOTDIR;
    }

    return 0;
}

int vfs_lookup(const char *path, inode_t **out)
{
    char abs[PATH_MAX];
    int r = make_abs(path, abs);

    return r != 0 ? r : walk(abs, out);
}

/* A running program: its pages come from the file, which must stay as it is. */
static int runs(const inode_t *inode)
{
    return inode->object && inode->object->deny_write > 0;
}

int vfs_resize(inode_t *inode, uint32_t size)
{
    if (inode->type == INODE_DIR)
        return -EISDIR;

    if (!pagecache_handles(inode))
        return -EINVAL;

    return runs(inode) ? -ETXTBSY : pagecache_resize(inode, size);
}

int vfs_open(const char *path, int flags, inode_t **out)
{
    int writing = (flags & O_ACCMODE) != O_RDONLY;
    inode_t *inode;
    int r = vfs_lookup(path, &inode);

    if (r != 0)
    {
        /* Only a missing last name is created, not a missing directory. */
        if (!(flags & O_CREAT) || r != -ENOENT)
            return r;

        inode_t *dir;
        char name[NAME_MAX + 1];

        if ((r = walk_parent(path, &dir, name)) != 0)
            return r;

        r = dir->fs->ops->create(dir, name, INODE_FILE, &inode);

        /* Someone else may have created it in between. */
        if (r == -EEXIST && !(flags & O_EXCL))
            r = dir->fs->ops->lookup(dir, name, &inode);

        inode_put(dir);

        if (r != 0)
            return r;
    }
    else if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
    {
        inode_put(inode);
        return -EEXIST;
    }
    else if ((flags & O_DIRECTORY) && inode->type != INODE_DIR)
    {
        inode_put(inode);
        return -ENOTDIR;
    }
    else if (inode->type == INODE_DIR && writing)
    {
        inode_put(inode);
        return -EISDIR;
    }
    else if (writing && runs(inode))
    {
        inode_put(inode);
        return -ETXTBSY;
    }
    else if ((flags & O_TRUNC) && writing && inode->type == INODE_FILE)
    {
        r = pagecache_handles(inode) ? pagecache_resize(inode, 0) : inode->fs->ops->truncate(inode);

        if (r != 0)
        {
            inode_put(inode);
            return r;
        }
    }

    *out = inode;

    return 0;
}

int vfs_mkdir(const char *path)
{
    inode_t *dir, *child;
    char name[NAME_MAX + 1];
    int r = walk_parent(path, &dir, name);

    /* "/" and mount points exist: mkdir -p walks through them. */
    if (r == -EBUSY)
        return -EEXIST;

    if (r != 0)
        return r;

    r = dir->fs->ops->create(dir, name, INODE_DIR, &child);

    inode_put(dir);

    if (r == 0)
        inode_put(child);

    return r;
}

static int vfs_remove(const char *path, int dir_only)
{
    inode_t *dir;
    char name[NAME_MAX + 1];
    int r = walk_parent(path, &dir, name);

    if (r != 0)
        return r;

    r = dir->fs->ops->remove(dir, name, dir_only);

    inode_put(dir);

    return r;
}

int vfs_unlink(const char *path)
{
    return vfs_remove(path, 0);
}

int vfs_rmdir(const char *path)
{
    return vfs_remove(path, 1);
}

int vfs_rename(const char *old_path, const char *new_path)
{
    char old_abs[PATH_MAX], new_abs[PATH_MAX];
    int r;

    if ((r = make_abs(old_path, old_abs)) != 0 || (r = make_abs(new_path, new_abs)) != 0)
        return r;

    /* A directory cannot move inside itself. */
    uint32_t len = strlen(old_abs);

    if (memcmp(new_abs, old_abs, len) == 0 && new_abs[len] == '/')
        return -EINVAL;

    inode_t *old_dir, *new_dir;
    char old_name[NAME_MAX + 1], new_name[NAME_MAX + 1];

    if ((r = walk_parent(old_abs, &old_dir, old_name)) != 0)
        return r;

    if ((r = walk_parent(new_abs, &new_dir, new_name)) != 0)
    {
        inode_put(old_dir);
        return r;
    }

    r = -EXDEV;

    if (old_dir->fs == new_dir->fs)
        r = old_dir->fs->ops->rename(old_dir, old_name, new_dir, new_name);

    inode_put(old_dir);
    inode_put(new_dir);

    return r;
}

uint32_t vfs_inode_mode(int type)
{
    switch (type)
    {
        case INODE_FILE: return S_IFREG | 0755;
        case INODE_DIR:  return S_IFDIR | 0755;
        case INODE_CHAR: return S_IFCHR | 0666;
        default:         return 0;
    }
}

int vfs_inode_dtype(int type)
{
    switch (type)
    {
        case INODE_FILE: return DT_REG;
        case INODE_DIR:  return DT_DIR;
        case INODE_CHAR: return DT_CHR;
        default:         return DT_UNKNOWN;
    }
}

void vfs_inode_stat(inode_t *inode, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = inode->fs->dev;
    st->st_ino = inode->ino;
    st->st_mode = (unsigned short)vfs_inode_mode(inode->type);
    st->st_nlink = inode->nlink;
    st->st_size = inode->size;
    st->st_blksize = 4096;
    st->st_blocks = (inode->size + 511) / 512;
    st->st_atime = inode->mtime;    /* access times are not kept */
    st->st_mtime = inode->mtime;
    st->st_ctime = inode->ctime;
}

int vfs_stat(const char *path, struct stat *st)
{
    inode_t *inode;
    int r = vfs_lookup(path, &inode);

    if (r != 0)
        return r;

    vfs_inode_stat(inode, st);
    inode_put(inode);

    return 0;
}

int vfs_set_mtime(inode_t *inode, uint32_t mtime)
{
    inode->mtime = mtime;
    inode->ctime = rtc_now();

    return inode->fs->ops->store ? inode->fs->ops->store(inode) : 0;
}

int vfs_chdir(const char *path)
{
    process_t *proc = process_current();
    char abs[PATH_MAX];
    inode_t *inode;
    int r;

    if (!proc)
        return -ESRCH;

    if ((r = make_abs(path, abs)) != 0 || (r = walk(abs, &inode)) != 0)
        return r;

    int is_dir = inode->type == INODE_DIR;

    inode_put(inode);

    if (!is_dir)
        return -ENOTDIR;

    strcpy(G(proc)->cwd, abs);

    return 0;
}

int vfs_read_all(const char *path, uint8_t **data, uint32_t *size)
{
    inode_t *inode;
    int result = vfs_lookup(path, &inode);

    if (result != 0)
        return result;

    uint8_t *buf = 0;

    result = inode->type == INODE_DIR ? -EISDIR : -EACCES;

    if (inode->type != INODE_FILE)
        goto out;

    /* +1 so an empty file still gets a valid buffer */
    result = -ENOMEM;
    buf = kmalloc(inode->size + 1);

    if (!buf)
        goto out;

    result = -EIO;

    if (inode->size > 0 &&
        pagecache_read(inode, 0, buf, inode->size) != (int)inode->size)
        goto out;

    *data = buf;
    *size = inode->size;
    buf = 0;
    result = 0;

out:
    kfree(buf);
    inode_put(inode);

    return result;
}

int vfs_statfs(const char *path, statfs_t *out)
{
    inode_t *inode;
    int r = vfs_lookup(path, &inode);

    if (r != 0)
        return r;

    r = inode->fs->ops->statfs(inode->fs, out);

    inode_put(inode);

    return r;
}

/* ------------------------------------------------------------------ */
/* Boot                                                                */
/* ------------------------------------------------------------------ */

static fs_t *root_fs;

static uint32_t fs_sectors(void)
{
    uint32_t total = ata_sector_count();

    return total > FS_START_SECTOR ? total - FS_START_SECTOR : 0;
}

/*
 * Standard directories of a fresh file system. Created directly in the
 * root file system: /dev may already be a mount point, which vfs_mkdir
 * refuses to touch.
 */
static void make_skeleton(void)
{
    static const char *const dirs[] = { "bin", "dev", "proc", "tmp" };

    for (uint32_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
    {
        inode_t *dir;

        if (root_fs->ops->create(root_fs->root, dirs[i], INODE_DIR, &dir) == 0)
            inode_put(dir);
    }
}

void vfs_init(void)
{
    uint32_t sectors = fs_sectors();

    root_fs = rxfs_mount(FS_START_SECTOR, sectors);

    if (!root_fs)
    {
        kprintf("[vfs] no valid file system on the disk, formatting %u KB\n",
                sectors / 2);

        if (rxfs_format(FS_START_SECTOR, sectors) != 0 ||
            !(root_fs = rxfs_mount(FS_START_SECTOR, sectors)))
            panic("vfs: cannot create a file system on the disk");
    }

    vfs_mount("/", root_fs);

    make_skeleton();

    vfs_mount("/dev", devfs_create());
    vfs_mount("/proc", procfs_create());
}

int vfs_format(void)
{
    pagecache_sync_all();
    inode_evict_unlinked();

    /* Open files would point at inodes that no longer exist. */
    for (int i = 0; i < INODE_CACHE_SIZE; i++)
    {
        inode_t *inode = &inode_cache[i];

        if (inode->refcount > 0 && inode->fs == root_fs && inode != root_fs->root)
            return -1;
    }

    pagecache_forget(root_fs, 0);

    if (rxfs_reformat(root_fs) != 0)
        return -1;

    make_skeleton();

    return 0;
}
