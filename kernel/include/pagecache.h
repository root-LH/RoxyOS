#ifndef PAGECACHE_H
#define PAGECACHE_H

#include "types.h"
#include "page.h"
#include "vfs.h"
#include "wait.h"

/*
 * Memory that more than one user can see, as pages of an object: a file on
 * a disk file system (the page cache), or shared anonymous memory.
 *
 * All data of such a file goes through its object, so read(), write(),
 * mappings and exec see the same bytes. write() goes through to the disk
 * at once (and to the cached page); a page changed through a shared
 * mapping is dirty until the flusher thread, msync, fsync or sync writes
 * it. Clean pages nobody maps stay cached until memory is needed.
 *
 * Fields are changed with interrupts off. lock is held while pages are
 * read or written, so a page read from the disk is never older than a
 * write that ran meanwhile; it may sleep and is taken before the file
 * system's own.
 */
typedef struct vm_object
{
    struct vm_object *next;
    int users;              /* mappings (vma_t) */
    uint32_t pages;         /* pages cached */
    uint32_t dirty;         /* of them PG_DIRTY */
    uint32_t end;           /* past the highest page ever cached */

    struct fs *fs;          /* 0 = shared anonymous memory */
    uint32_t ino;
    inode_t *inode;         /* referenced while there are users or dirty pages */
    inode_t *slot;          /* the live inode whose `object` points here, or 0 */
    int deny_write;         /* running programs: opening it for writing gives ETXTBSY */

    kmutex_t lock;
    char path[PATH_MAX];    /* as last mapped (/proc/<pid>/maps) */
} vm_object_t;

/* Does inode's data go through the page cache? (regular files of a disk file system) */
int pagecache_handles(const inode_t *inode);

/*
 * File data. For an inode the cache does not handle these are just the
 * file system's operations. Same results as fs_ops_t's.
 */
int pagecache_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len);
int pagecache_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len);
/* New size: more reads as zeros, less drops the data (mappings of it then raise SIGBUS). */
int pagecache_resize(inode_t *inode, uint32_t size);

/* Writes what shared mappings changed: one file, or every one. Returns 0 or -errno. */
int pagecache_sync(inode_t *inode);
void pagecache_sync_all(void);

/* An object for mapping inode (one more user), or new shared anonymous memory. 0 if no memory. */
vm_object_t *object_for_inode(inode_t *inode, const char *path);
vm_object_t *object_anonymous(void);
void object_get(vm_object_t *obj);
void object_put(vm_object_t *obj);

/*
 * Page index of obj for a page fault. *out is the cached page, without a
 * reference of its own: use it before interrupts are turned on. Returns 1,
 * or 0 if it had to be read first (*out unset; the caller slept, so it
 * checks everything again), or -errno (-ENXIO: past the end of the file).
 * Interrupts off.
 */
int object_page(vm_object_t *obj, uint32_t index, page_t **out);

/* The cached page, or 0. Interrupts off. */
page_t *object_lookup(vm_object_t *obj, uint32_t index);

/* page of a file is about to be written through a mapping. Interrupts off. */
void object_mark_dirty(vm_object_t *obj, page_t *page);

/* Gives up to `want` clean pages that nobody maps back to the PMM. Returns how many. Interrupts off. */
uint32_t pagecache_reclaim(uint32_t want);

/* File pages cached. */
uint32_t pagecache_page_count(void);

/* The file (fs, ino) is gone from the disk; ino 0 = every file of fs. */
void pagecache_forget(struct fs *fs, uint32_t ino);

/* The inode slot is about to be used for another file. Interrupts off. */
void pagecache_detach(inode_t *inode);

/* Starts the flusher thread (needs the scheduler). */
void pagecache_init(void);

/* Has the flusher look around now (a deleted file was closed). */
void pagecache_kick(void);

#endif
