#ifndef VFS_H
#define VFS_H

#include "types.h"
#include "uapi/abi.h"

/*
 * Virtual file system.
 *
 *  - fs_t        one mounted file system (rxfs on the disk, devfs, ...),
 *                with an operations table (fs_ops_t) the VFS calls into
 *  - inode_t     an in-memory file or directory. Inodes live in a shared
 *                cache with reference counts, so every open of the same
 *                file sees the same size and blocks
 *  - mount table path -> fs. Paths are made absolute and normalized
 *                ("." and ".." folded) first, then the longest matching
 *                mount point picks the file system and the rest is looked
 *                up component by component from its root
 *
 * Every file system does its own locking; the VFS core itself never holds
 * a lock while calling an operation, so a device read can block freely.
 * Paths are relative to the calling process's working directory.
 *
 * Errors: the vfs_* functions and the fs_ops return 0 (or a count) on
 * success and -errno (ENOENT, ENOTDIR, ...; uapi/abi.h) on failure, which
 * system calls pass straight back to user space.
 */

/*
 * Inode types. RXFS stores them on disk (tools/fsadd.py too), so they
 * keep these values; stat() turns them into S_IF* (vfs_inode_stat).
 */
#define INODE_FILE  1
#define INODE_CHAR  2
#define INODE_DIR   3

/* One directory entry, as fs_ops.readdir gives it. */
typedef struct
{
    uint32_t ino;
    int type;               /* INODE_*, 0 = unknown */
    char name[NAME_MAX + 1];
} vfs_dirent_t;

struct fs;

typedef struct inode
{
    struct fs *fs;
    uint32_t ino;
    int refcount;           /* 0 = free cache slot */

    int type;               /* INODE_* */
    uint16_t nlink;
    uint32_t size;
    uint32_t mtime;         /* seconds since 1970 (rtc_now), 0 = unknown */
    uint32_t ctime;

    /* File-system specific: rxfs block pointers, devfs device number. */
    uint32_t data[14];

    int unlinked;           /* deleted while in use: goes from the disk with the last reference */
    struct vm_object *object;   /* its pages in the page cache, 0 = not looked up yet */
} inode_t;

typedef struct
{
    uint32_t total_blocks;
    uint32_t free_blocks;
    uint32_t block_size;
    uint32_t total_inodes;
    uint32_t free_inodes;
} statfs_t;

typedef struct fs_ops
{
    /* Directory operations. The new/found inode comes back referenced. */
    int (*lookup)(inode_t *dir, const char *name, inode_t **out);
    int (*create)(inode_t *dir, const char *name, int type, inode_t **out);
    /* Removes name; dir_only selects rmdir (empty directories) vs unlink (files). */
    int (*remove)(inode_t *dir, const char *name, int dir_only);
    int (*rename)(inode_t *old_dir, const char *old_name,
                  inode_t *new_dir, const char *new_name);
    /*
     * Next entry at or after *pos: fills out, advances *pos and returns 1,
     * or returns 0 at the end (-1 on error).
     */
    int (*readdir)(inode_t *dir, uint32_t *pos, vfs_dirent_t *out);

    /* Data. read returns 0 at the end of the file. */
    int (*read)(inode_t *inode, uint32_t offset, void *buf, uint32_t len);
    int (*write)(inode_t *inode, uint32_t offset, const void *buf, uint32_t len);
    /*
     * New size: more reads as zeros, less frees the blocks. Its presence
     * means files are kept on a disk, and their data goes through the page
     * cache (pagecache.h). Others have truncate, for O_TRUNC.
     */
    int (*resize)(inode_t *inode, uint32_t size);
    int (*truncate)(inode_t *inode);
    /* Frees a file that was removed while in use (inode->unlinked). */
    void (*evict)(inode_t *inode);

    int (*statfs)(struct fs *fs, statfs_t *out);

    /* Writes the inode's fields (mtime, ctime) back; 0 = kept in memory only. */
    int (*store)(inode_t *inode);
} fs_ops_t;

typedef struct fs
{
    const char *type;       /* "rxfs", "devfs" */
    uint32_t dev;           /* st_dev: 1, 2, ... in mount order (vfs_mount) */
    const fs_ops_t *ops;
    inode_t *root;
    void *priv;
} fs_t;

/* ---- Inode cache (fs implementations) ---------------------------- */

#define INODE_CACHE_SIZE 256

/*
 * Returns the cached inode (fs, ino) with one more reference, or a fresh
 * slot (refcount 1, *is_new = 1) for the caller to fill in. 0 if full.
 */
inode_t *inode_get(fs_t *fs, uint32_t ino, int *is_new);

/* Returns the cached inode without taking a reference (0 if not cached). */
inode_t *inode_find(fs_t *fs, uint32_t ino);

inode_t *inode_dup(inode_t *inode);

/*
 * Drops a reference. Never does I/O, so it is safe anywhere (file
 * descriptors are closed from the fault path too).
 */
void inode_put(inode_t *inode);

/* Frees the files that were deleted while in use and no longer are. Sleeps. */
void inode_evict_unlinked(void);

/* ---- Mounting ----------------------------------------------------- */

#define MAX_MOUNTS 4

/* Mounts fs at an absolute, normalized path ("/" first). Returns 0 or -1. */
int vfs_mount(const char *path, fs_t *fs);

/* Mount i (0 = "/"): its path and *fs, or 0 past the last one. */
const char *vfs_mount_info(int i, fs_t **fs);

/* Mounts the disk file system on / (formatting it if it is invalid) and devfs on /dev. */
void vfs_init(void);

/* Re-creates an empty file system on the disk (shell mkfs). */
int vfs_format(void);

/* Usage of the file system holding path. */
int vfs_statfs(const char *path, statfs_t *out);

/* ---- Paths -------------------------------------------------------- */

/*
 * Turns path (absolute, or relative to cwd) into a normalized absolute
 * path in out[PATH_MAX]. Returns 0, or -ENAMETOOLONG if it is too long or
 * a component is longer than NAME_MAX.
 */
int vfs_abspath(const char *cwd, const char *path, char *out);

/* Finds path. *out is referenced (inode_put it). Returns 0 or -errno. */
int vfs_lookup(const char *path, inode_t **out);

/*
 * Opens path: O_CREAT creates a missing file, O_TRUNC empties a regular
 * file opened for writing. Directories may only be opened read-only.
 */
int vfs_open(const char *path, int flags, inode_t **out);

int vfs_mkdir(const char *path);
int vfs_unlink(const char *path);
int vfs_rmdir(const char *path);
int vfs_rename(const char *old_path, const char *new_path);
int vfs_stat(const char *path, struct stat *st);
void vfs_inode_stat(inode_t *inode, struct stat *st);

/* An INODE_* type as st_mode (S_IF* | permissions) and as a DT_* code. */
uint32_t vfs_inode_mode(int type);
int vfs_inode_dtype(int type);

/* Working directory of the calling process. */
int vfs_chdir(const char *path);

/* truncate() / ftruncate(). -ETXTBSY for a running program. */
int vfs_resize(inode_t *inode, uint32_t size);

/* Sets inode's mtime (ctime becomes now) and writes it back. Returns 0 or -errno. */
int vfs_set_mtime(inode_t *inode, uint32_t mtime);
const char *vfs_getcwd(void);

/* Reads a whole file into a kmalloc'ed buffer (*size bytes). Returns 0 or -errno. */
int vfs_read_all(const char *path, uint8_t **data, uint32_t *size);

#endif
